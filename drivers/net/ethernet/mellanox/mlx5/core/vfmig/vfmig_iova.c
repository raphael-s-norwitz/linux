// SPDX-License-Identifier: GPL-2.0 OR Linux-OpenIB
/* Copyright (c) 2026 NVIDIA CORPORATION & AFFILIATES. All rights reserved. */

/*
 * vfmig_iova: per-VF fixed-IOVA arena + deterministic slot allocator.
 * See vfmig_iova.h for the high-level rationale; this file is the
 * implementation. The VF stays on its normal managed DMA-IOMMU domain;
 * we reserve a fixed IOVA carveout in it (dma_iova_try_alloc) and
 * populate it with dma_iova_link(). All entry points serialize on
 * dom->lock; the DMA-IOVA API is reentrant under link/unlink, so no
 * extra serialization of the underlying layer is needed.
 */

#include <linux/align.h>
#include <linux/atomic.h>
#include <linux/delay.h>
#include <linux/dma-map-ops.h>
#include <linux/dma-mapping.h>
#include <linux/gfp.h>
#include <linux/iommu.h>
#include <linux/iommu-dma.h>
#include <linux/list.h>
#include <linux/maple_tree.h>
#include <linux/mm.h>
#include <linux/mutex.h>
#include <linux/pci.h>
#include <linux/rbtree.h>
#include <linux/scatterlist.h>
#include <linux/slab.h>
#include <linux/types.h>

#include "vfmig_iova.h"

/*
 * Byte offset of a hardware IOVA within the per-VF arena reservation.
 * dma_iova_link()/_unlink()/_sync() all address the arena by offset
 * from its base (dom->arena.addr == dom->base).
 */
#define vfmig_arena_off(dom, iova)	((size_t)((iova) - (dom)->arena.addr))
#define vfmig_dom_dev(dom)		(&(dom)->vf_pdev->dev)

/*
 * One backing page (or higher-order compound page) registered in a
 * domain. @iova/@len identify the IOMMU mapping; @page/@vaddr are the
 * host-side handles. @len is always a multiple of PAGE_SIZE.
 *
 * The entry is indexed in dom->pages over [@iova, @iova + @len).
 *
 * @slot tags which IOVA sub-window the entry belongs to; @instance_key
 * is the per-slot identifier described in the vfmig_iova.h header doc.
 * Both are stamped by alloc_slot() at create time.
 */
struct vfmig_iova_page {
	u64		 iova;
	size_t		 len;
	struct page	*page;
	void		*vaddr;
	enum vfmig_iova_slot slot;
	u64		 instance_key;

	/*
	 * @external: the backing page is owned by the caller, not by the
	 * registry. Set on entries created by the
	 * vfmig_iova_user_page_map_phys() path (umem-pinned MR / CQ / QP /
	 * SRQ buffers + doorbell records flowing through the ib_core
	 * umem-placement hook). For these entries the registry tracks the
	 * (iova, len) bookkeeping and owns the arena link, but @page and
	 * @vaddr are NULL: it
	 * does not alloc_pages() at install nor __free_pages() at destroy,
	 * and vfmig_iova_for_each() skips them (its callback dereferences
	 * @vaddr, which is meaningless here).
	 */
	bool		 external;

	/*
	 * @awaiting_bind: LOAD/destination-side placeholder flag. Set on
	 * external entries pre-installed by vfmig_iova_replay_external()
	 * from a HOST_USER_PAGE wire record, before any destination-side
	 * umem has been pinned: the (iova, len) window is reserved and the
	 * (kind, fw_id) identity recorded in @instance_key, but there is no
	 * arena link yet (@page / @vaddr stay NULL, as for any external
	 * entry). A later slice's restore path consumes the placeholder,
	 * maps the freshly-pinned umem at @iova, and clears this flag. Only
	 * ever true when @external is; always false on a fresh / SAVE-side
	 * external entry.
	 */
	bool		 awaiting_bind;

	/*
	 * @claimed: a kernel-slot entry the destination's driver owns, either
	 * handed out by alloc_slot() or taken over by
	 * vfmig_iova_claim_range(). Replayed entries start unclaimed until
	 * one of those reaches them. alloc_slot() steps over claimed entries
	 * at its cursor, and vfmig_iova_find_key() ignores them.
	 */
	bool		 claimed;

	/*
	 * @user_index_node: link in dom->user_index, the (instance_key,
	 * iova) secondary index. Populated only for external entries whose
	 * @instance_key has a non-NONE kind byte (source-side retagged or
	 * LOAD-side placeholders); RB_CLEAR_NODE for every other entry so
	 * destroy_page_locked can tell membership via RB_EMPTY_NODE. The
	 * index lets the destination RESTORE_X bind path resolve a verb-
	 * supplied (kind, fw_id) to its placeholder sibling chain in
	 * O(log n) instead of walking the whole IOVA-ordered dom->pages.
	 */
	struct rb_node	 user_index_node;
};

/* One kernel-object entry; see "Kernel objects" in vfmig_iova.h. */
struct vfmig_iova_kobj {
	struct list_head node;	/* dom->kobjs */
	u8		 kind;
	bool		 replayed;
	u32		 key;
	u32		 id;
};

/*
 * A per-VF fixed-IOVA arena reserved inside the VF's managed DMA-IOMMU
 * domain. The VF keeps its default (dma-iommu-managed) domain, so its
 * ordinary DMA-API traffic still works; we only reserve a fixed IOVA
 * carveout in it and populate it with dma_iova_link(). @arena is the
 * reservation returned by dma_iova_try_alloc(); @arena.addr == @base.
 * @vf_pdev is pinned for the domain's lifetime; @vf_id labels log lines
 * and plays no part in the IOVA layout. @dma_bits picks the window
 * [@base, @base + @size), both 2^(dma_bits-1), which is partitioned
 * across the slot windows.
 */
struct vfmig_iova_domain {
	struct dma_iova_state arena;	/* reserved [base, base+size) */
	struct dma_iova_state park;	/* see vfmig_iova_park() */
	struct iommu_domain *arena_dom;	/* VF domain @arena was reserved in */
	struct pci_dev	    *vf_pdev;	/* held via pci_dev_get() */
	u32		     vf_id;
	unsigned int	     dma_bits;

	u64		     base;
	u64		     size;

	struct mutex	     lock;
	/*
	 * Per-slot bump cursor. cursor[N] is the next fresh IOVA in
	 * slot N's window, valid in [slot_base(N), slot_base(N+1)).
	 * Initialized to slot_base(N) at domain create.
	 */
	u64		     cursor[VFMIG_IOVA_NR_SLOTS];
	/*
	 * Per-slot auto-key counter, incremented on each alloc_slot
	 * call that passes instance_key == 0. Skipped when the caller
	 * passes a non-zero (caller-pinned) key.
	 */
	u64		     next_auto_key[VFMIG_IOVA_NR_SLOTS];

	/*
	 * Every vfmig_iova_page, indexed by the IOVA range it covers. A
	 * VF with many user objects holds one entry per pinned umem
	 * segment (hundreds of thousands), and each map, unmap, retag and
	 * replay looks one up by IOVA, so this must not be a linear search.
	 * Ranges never overlap; iteration is in ascending IOVA order, which
	 * SAVE relies on. Guarded by @lock (the tree's own lock nests inside
	 * it and is never contended).
	 */
	struct maple_tree    pages;
	unsigned int	     n_pages;

	/*
	 * @user_index: (instance_key, iova) secondary index over the
	 * subset of @pages carrying a non-NONE kind byte. Lets the
	 * destination-side RESTORE_X bind path map a verb-supplied
	 * (kind, fw_id) to its awaiting_bind placeholder sibling chain
	 * without walking the whole IOVA-ordered @pages index.
	 *
	 * @awaiting_bind_hits: incremented once per successful
	 * vfmig_iova_bind_user_object() (one bind == one uobject). A
	 * diagnostic residency counter surfaced later to the SAVE/LOAD
	 * tooling; only written here in this slice.
	 */
	struct rb_root	     user_index;
	atomic_long_t	     awaiting_bind_hits;

	/*
	 * Host-page replay accounting (LOAD/destination side).
	 *
	 * @expected_count[s] is the number of HOST_PAGE records replayed
	 * into slot s by vfmig_iova_replay_page(); it records the source
	 * VF's footprint in that slot at SAVE time.
	 *
	 * @drift_armed is flipped once by vfmig_iova_arm_drift_detection()
	 * after a LOAD has replayed every promised record. While armed,
	 * alloc_slot() diagnoses (logs) a mismatch between the caller's
	 * resolved instance_key and the replayed entry it re-claims, so a
	 * destination-side allocation-sequence drift from the source is
	 * visible in dmesg. Both are zero on a fresh / SET_TRACKED-but-not-
	 * LOADed domain, where alloc_slot behaves exactly as before slice 8.
	 */
	u32		     expected_count[VFMIG_IOVA_NR_SLOTS];
	bool		     drift_armed;

	struct list_head     kobjs;	/* of vfmig_iova_kobj */
	unsigned int	     n_kobjs;
};

static inline u64
vfmig_iova_slot_base(const struct vfmig_iova_domain *dom,
		     enum vfmig_iova_slot slot)
{
	return dom->base + (u64)slot * VFMIG_IOVA_SLOT_BYTES;
}

/*
 * USER_PAGE's effective starting IOVA after the kcoherent carve. The
 * bottom VFMIG_IOVA_KCOHERENT_BYTES of slot USER_PAGE's window are
 * reserved for the (future) non-migrated kcoherent sub-arena, so the
 * user-MR IOVA range proper begins here. Range checks and cursor
 * initialization for USER_PAGE MUST use this rather than
 * vfmig_iova_slot_base(dom, VFMIG_SLOT_USER_PAGE) directly.
 */
static inline u64
vfmig_iova_user_page_start(const struct vfmig_iova_domain *dom)
{
	return vfmig_iova_slot_base(dom, VFMIG_SLOT_USER_PAGE) +
	       VFMIG_IOVA_KCOHERENT_BYTES;
}

/*
 * End (exclusive) of @slot's window. Kernel slots are uniform 510-MiB
 * windows; VFMIG_SLOT_USER_PAGE is expand-to-fill and ends at the top of
 * the per-VF window.
 */
static inline u64
vfmig_iova_slot_end(const struct vfmig_iova_domain *dom,
		    enum vfmig_iova_slot slot)
{
	if (slot == VFMIG_SLOT_USER_PAGE)
		return dom->base + dom->size;
	return dom->base + (u64)(slot + 1) * VFMIG_IOVA_SLOT_BYTES;
}

/*
 * Inverse of vfmig_iova_slot_base(): which slot does @iova fall into, or
 * VFMIG_SLOT_INVALID if it is outside the deterministic slot range (below
 * dom->base, or at/above the top of the per-VF window). Used by replay to
 * cross-check that a wire record's claimed slot agrees with the
 * destination's own IOVA partitioning.
 */
static enum vfmig_iova_slot
vfmig_iova_slot_from_iova(const struct vfmig_iova_domain *dom, u64 iova)
{
	u64 idx;

	if (iova < dom->base || iova >= dom->base + dom->size)
		return VFMIG_SLOT_INVALID;
	idx = (iova - dom->base) / VFMIG_IOVA_SLOT_BYTES;
	if (idx <= VFMIG_SLOT_INVALID)
		return VFMIG_SLOT_INVALID;
	/*
	 * Asymmetric layout: everything at or above slot_base(USER_PAGE)
	 * is either the reserved kcoherent carve (not a deterministic slot
	 * -> INVALID, so replay can never install there) or the USER_PAGE
	 * expand-to-fill window.
	 */
	if (idx >= VFMIG_SLOT_USER_PAGE) {
		if (iova < vfmig_iova_user_page_start(dom))
			return VFMIG_SLOT_INVALID;	/* kcoherent range */
		return VFMIG_SLOT_USER_PAGE;
	}
	return (enum vfmig_iova_slot)idx;
}

/* dom->lock held. Returns the entry mapped at exactly @iova, or NULL. */
static struct vfmig_iova_page *
vfmig_iova_find_locked(struct vfmig_iova_domain *dom, u64 iova)
{
	struct vfmig_iova_page *p;

	/* The tree returns the entry covering @iova; we want an exact start. */
	p = mtree_load(&dom->pages, iova);
	if (p && p->iova != iova)
		return NULL;
	return p;
}

/*
 * dom->lock held. Registers @new over [iova, iova + len). Returns -EEXIST
 * if any part of that range is already registered, -ENOMEM if the index
 * could not grow, else 0. On error @new is not in the registry.
 */
static int
vfmig_iova_insert_locked(struct vfmig_iova_domain *dom,
			 struct vfmig_iova_page *new, gfp_t gfp)
{
	int err;

	err = mtree_insert_range(&dom->pages, new->iova,
				 new->iova + new->len - 1, new, gfp);
	if (err)
		return err;
	dom->n_pages++;
	return 0;
}

/*
 * dom->lock held. Drops @p from the registry without tearing it down;
 * the caller still owns the entry (see vfmig_iova_destroy_page_locked).
 */
static void
vfmig_iova_remove_locked(struct vfmig_iova_domain *dom,
			 struct vfmig_iova_page *p)
{
	WARN_ON_ONCE(mtree_erase(&dom->pages, p->iova) != p);
	dom->n_pages--;
}

/*
 * dom->lock held. Returns the lowest-IOVA entry that ends above @start
 * (i.e. the entry covering @start, else the first one after it), or NULL.
 */
static struct vfmig_iova_page *
vfmig_iova_first_from_locked(struct vfmig_iova_domain *dom, u64 start)
{
	unsigned long index = start;

	return mt_find(&dom->pages, &index, ULONG_MAX);
}

/* dom->lock held. Returns the entry following @p in IOVA order, or NULL. */
static struct vfmig_iova_page *
vfmig_iova_next_locked(struct vfmig_iova_domain *dom,
		       struct vfmig_iova_page *p)
{
	unsigned long index = p->iova + p->len;

	return mt_find(&dom->pages, &index, ULONG_MAX);
}

/*
 * dom->lock held. Iterate, in ascending IOVA order, over every entry that
 * ends above @start. The body must not remove entries from the registry.
 */
#define vfmig_iova_for_each_from_locked(dom, p, start)			\
	for ((p) = vfmig_iova_first_from_locked(dom, start); (p);	\
	     (p) = vfmig_iova_next_locked(dom, p))

/*
 * dom->lock held. As vfmig_iova_for_each_from_locked(), but stops at the
 * first entry starting at or above @end.
 */
#define vfmig_iova_for_each_in_locked(dom, p, start, end)		\
	for ((p) = vfmig_iova_first_from_locked(dom, start);		\
	     (p) && (p)->iova < (end);					\
	     (p) = vfmig_iova_next_locked(dom, p))

/*
 * dom->lock held. Allocate a backing page or higher-order compound,
 * link it at @iova for @len bytes into the arena, and append the
 * registry entry. Does NOT advance the cursor; callers do that
 * themselves.
 *
 * @slot is used to validate that @iova falls inside that slot's window;
 * a callsite passing the wrong slot for an IOVA returns -ERANGE.
 *
 * Returns 0 with *out_p set on success, negative errno otherwise.
 */
static int
vfmig_iova_install_page_locked(struct vfmig_iova_domain *dom,
			       enum vfmig_iova_slot slot, u64 instance_key,
			       u64 iova, size_t len, gfp_t gfp,
			       struct vfmig_iova_page **out_p)
{
	struct vfmig_iova_page *p;
	unsigned int order;
	int err;

	if (!IS_ALIGNED(iova, VFMIG_IOVA_GRANULE) ||
	    !IS_ALIGNED(len, VFMIG_IOVA_GRANULE) ||
	    len == 0)
		return -EINVAL;
	if (slot <= VFMIG_SLOT_INVALID || slot >= VFMIG_SLOT_NR)
		return -EINVAL;
	if (iova < vfmig_iova_slot_base(dom, slot) ||
	    iova + len > vfmig_iova_slot_end(dom, slot))
		return -ERANGE;

	/*
	 * The backing page must be lowmem so page_address() works and the
	 * DMA-IOVA layer can link its physical address; reject the
	 * offending flags here with a clear errno rather than deep in the
	 * link path.
	 */
	if (gfp & (__GFP_COMP | __GFP_DMA | __GFP_DMA32 | __GFP_HIGHMEM)) {
		dev_warn_ratelimited(&dom->vf_pdev->dev,
				     "vfmig_iova: install_page: rejected gfp 0x%x (must not include __GFP_HIGHMEM/COMP/DMA/DMA32)\n",
				     gfp);
		return -EINVAL;
	}

	p = kzalloc(sizeof(*p), gfp);
	if (!p)
		return -ENOMEM;
	RB_CLEAR_NODE(&p->user_index_node);

	order = get_order(len);
	p->page = alloc_pages(gfp | __GFP_ZERO, order);
	if (!p->page) {
		err = -ENOMEM;
		goto err_free_p;
	}
	p->vaddr	= page_address(p->page);
	p->iova		= iova;
	p->len		= len;
	p->slot		= slot;
	p->instance_key	= instance_key;

	/*
	 * Register before linking: the insert fails with -EEXIST if the
	 * range overlaps an existing entry, or with -ENOMEM, and failing
	 * here leaves no arena mapping to unwind.
	 */
	err = vfmig_iova_insert_locked(dom, p, gfp);
	if (err)
		goto err_free_page;

	err = dma_iova_link(vfmig_dom_dev(dom), &dom->arena,
			    page_to_phys(p->page), vfmig_arena_off(dom, iova),
			    len, DMA_BIDIRECTIONAL, 0);
	if (err)
		goto err_remove;
	err = dma_iova_sync(vfmig_dom_dev(dom), &dom->arena,
			    vfmig_arena_off(dom, iova), len);
	if (err) {
		dma_iova_unlink(vfmig_dom_dev(dom), &dom->arena,
				vfmig_arena_off(dom, iova), len,
				DMA_BIDIRECTIONAL, 0);
		goto err_remove;
	}

	*out_p = p;
	return 0;

err_remove:
	vfmig_iova_remove_locked(dom, p);
err_free_page:
	__free_pages(p->page, order);
err_free_p:
	kfree(p);
	return err;
}

/*
 * dom->lock held. Install one external (caller-owned-page) registry
 * entry at @iova, linking @phys for @len bytes into the arena. Used by
 * the ib_core umem-placement hook to plumb umem-pinned pages into the
 * per-VF carveout.
 *
 * Differs from vfmig_iova_install_page_locked in that it does not
 * alloc_pages(): the caller supplies @phys directly (from sg_phys()).
 * The entry is flagged @external = true so destroy_page_locked skips
 * __free_pages, and @page / @vaddr are left NULL (the registry has no
 * kernel-virtual handle to caller-owned memory). Same window/alignment
 * validation, same -EEXIST on duplicate IOVA, same -ERANGE on
 * slot/IOVA mismatch.
 */
static int
vfmig_iova_install_external_phys_locked(struct vfmig_iova_domain *dom,
					enum vfmig_iova_slot slot,
					u64 instance_key, u64 iova,
					phys_addr_t phys, size_t len,
					gfp_t gfp,
					struct vfmig_iova_page **out_p)
{
	struct vfmig_iova_page *p;
	int err;

	if (!IS_ALIGNED(iova, VFMIG_IOVA_GRANULE) ||
	    !IS_ALIGNED(len, VFMIG_IOVA_GRANULE) ||
	    !IS_ALIGNED(phys, VFMIG_IOVA_GRANULE) ||
	    len == 0)
		return -EINVAL;
	if (slot <= VFMIG_SLOT_INVALID || slot >= VFMIG_SLOT_NR)
		return -EINVAL;
	{
		u64 lo = (slot == VFMIG_SLOT_USER_PAGE)
			? vfmig_iova_user_page_start(dom)
			: vfmig_iova_slot_base(dom, slot);
		if (iova < lo || iova + len > vfmig_iova_slot_end(dom, slot))
			return -ERANGE;
	}

	p = kzalloc(sizeof(*p), gfp);
	if (!p)
		return -ENOMEM;
	RB_CLEAR_NODE(&p->user_index_node);

	p->page		= NULL;
	p->vaddr	= NULL;
	p->iova		= iova;
	p->len		= len;
	p->slot		= slot;
	p->instance_key	= instance_key;
	p->external	= true;

	/* Register before linking; see vfmig_iova_install_page_locked(). */
	err = vfmig_iova_insert_locked(dom, p, gfp);
	if (err)
		goto err_free_p;

	err = dma_iova_link(vfmig_dom_dev(dom), &dom->arena, phys,
			    vfmig_arena_off(dom, iova), len,
			    DMA_BIDIRECTIONAL, 0);
	if (err)
		goto err_remove;
	err = dma_iova_sync(vfmig_dom_dev(dom), &dom->arena,
			    vfmig_arena_off(dom, iova), len);
	if (err) {
		dma_iova_unlink(vfmig_dom_dev(dom), &dom->arena,
				vfmig_arena_off(dom, iova), len,
				DMA_BIDIRECTIONAL, 0);
		goto err_remove;
	}

	*out_p = p;
	return 0;

err_remove:
	vfmig_iova_remove_locked(dom, p);
err_free_p:
	kfree(p);
	return err;
}

/*
 * dom->lock held. Tear down a single registry entry: dma_iova_unlink,
 * release backing pages, free the bookkeeping struct. Removing the entry
 * from the registry (vfmig_iova_remove_locked) is the caller's
 * responsibility.
 *
 * @unmap governs the arena side only: pass false when the VF's managed
 * DMA domain has already been torn down (device removal reclaimed the
 * iovad, its mappings and the reservation), so dma_iova_unlink() would
 * dereference a NULL iommu_group. The backing pages and bookkeeping are
 * ours and are always freed.
 */
static void
vfmig_iova_destroy_page_locked(struct vfmig_iova_domain *dom,
			       struct vfmig_iova_page *p, bool unmap)
{
	if (!RB_EMPTY_NODE(&p->user_index_node))
		rb_erase(&p->user_index_node, &dom->user_index);
	if (unmap)
		dma_iova_unlink(vfmig_dom_dev(dom), &dom->arena,
				vfmig_arena_off(dom, p->iova), p->len,
				DMA_BIDIRECTIONAL, 0);
	if (p->page)
		__free_pages(p->page, get_order(p->len));
	kfree(p);
}

/*
 * Whether [@lo, @hi] lies in the union of @bridge's DMA ranges. Outside
 * them is reserved; adjacent ranges leave no gap.
 */
static bool vfmig_iova_in_dma_ranges(struct pci_host_bridge *bridge,
				     u64 lo, u64 hi)
{
	struct resource_entry *win;
	bool advanced;

	do {
		advanced = false;
		resource_list_for_each_entry(win, &bridge->dma_ranges) {
			u64 start = win->res->start - win->offset;
			u64 end = win->res->end - win->offset;

			if (start > lo || end < lo)
				continue;
			if (end >= hi)
				return true;
			lo = end + 1;
			advanced = true;
		}
	} while (advanced);
	return false;
}

/*
 * Find what a dma-iommu domain for @pdev reserves inside [@base,
 * @base + @size): the same host-bridge memory windows, gaps between the
 * host bridge's DMA ranges and IOMMU reserved regions that
 * iova_reserve_iommu_regions() reserves in every such domain. Describe
 * the first one in @why and return true, or return false if none of
 * them overlaps.
 */
static bool vfmig_iova_window_blocked(struct pci_dev *pdev, u64 base,
				      u64 size, char *why, size_t len)
{
	struct pci_host_bridge *bridge = pci_find_host_bridge(pdev->bus);
	struct iommu_resv_region *region;
	struct resource_entry *win;
	u64 last = base + size - 1;
	LIST_HEAD(resv);
	bool found = false;

	resource_list_for_each_entry(win, &bridge->windows) {
		u64 lo = win->res->start - win->offset;
		u64 hi = win->res->end - win->offset;

		if (resource_type(win->res) != IORESOURCE_MEM ||
		    lo > last || hi < base)
			continue;
		snprintf(why, len, "PCI host-bridge window [0x%llx, 0x%llx]",
			 lo, hi);
		return true;
	}

	if (!list_empty(&bridge->dma_ranges) &&
	    !vfmig_iova_in_dma_ranges(bridge, base, last)) {
		snprintf(why, len, "a gap between PCI host-bridge DMA ranges");
		return true;
	}

	iommu_get_resv_regions(&pdev->dev, &resv);
	list_for_each_entry(region, &resv, list) {
		u64 hi = region->start + region->length - 1;

		if (region->type == IOMMU_RESV_SW_MSI ||
		    region->start > last || hi < base)
			continue;
		snprintf(why, len, "IOMMU reserved region [0x%llx, 0x%llx]",
			 (u64)region->start, hi);
		found = true;
		break;
	}
	iommu_put_resv_regions(&pdev->dev, &resv);
	return found;
}

/* Say why the window [@base, @base + @size) could not be reserved. */
static void vfmig_iova_explain_window(struct pci_dev *vf_pdev, u32 vf_id,
				      u64 base, u64 size)
{
	char why[80];

	if (vfmig_iova_window_blocked(vf_pdev, base, size, why, sizeof(why)))
		dev_warn(&vf_pdev->dev,
			 "vfmig_iova: vf %u IOVA window [0x%llx, 0x%llx) overlaps %s\n",
			 vf_id, base, base + size, why);
	else
		dev_warn(&vf_pdev->dev,
			 "vfmig_iova: vf %u IOVA window [0x%llx, 0x%llx) overlaps no platform reservation, so IOVAs still mapped in the VF's DMA domain are in it\n",
			 vf_id, base, base + size);
}

/*
 * dma-iommu frees a DMA-FQ domain's unmapped IOVAs from a timer that
 * fires at most IOVA_SINGLE_FQ_TIMEOUT (1 s, used when the IOMMU
 * shadows its page tables) after it was armed; wait a little past it.
 */
#define VFMIG_IOVA_FQ_DRAIN_MS	1100

/*
 * Reserve exactly [@base, @base + @size) as @arena under the DMA mask
 * already set for @dma_bits. Returns -ENOSPC if nothing was reserved,
 * -ERANGE if something else was (and is released again); with @report,
 * says why.
 */
static int vfmig_iova_reserve_window(struct pci_dev *vf_pdev, u32 vf_id,
				     struct dma_iova_state *arena, u64 base,
				     u64 size, unsigned int dma_bits,
				     bool report)
{
	u64 got;

	if (!dma_iova_try_alloc(&vf_pdev->dev, arena, 0, size)) {
		if (report) {
			dev_warn(&vf_pdev->dev,
				 "vfmig_iova: vf %u could not reserve IOVA window [0x%llx, 0x%llx) under a %u-bit DMA mask\n",
				 vf_id, base, base + size, dma_bits);
			vfmig_iova_explain_window(vf_pdev, vf_id, base, size);
		}
		return -ENOSPC;
	}
	if (arena->addr == base && dma_iova_size(arena) == size)
		return 0;

	got = arena->addr;
	if (report)
		dev_warn(&vf_pdev->dev,
			 "vfmig_iova: vf %u IOVA window reserved at [0x%llx, 0x%llx), not [0x%llx, 0x%llx)\n",
			 vf_id, got, got + dma_iova_size(arena), base,
			 base + size);
	dma_iova_free(&vf_pdev->dev, arena);
	if (report)
		vfmig_iova_explain_window(vf_pdev, vf_id, base, size);
	return -ERANGE;
}

/*
 * The IOVA allocator starts each search below the IOVA it inserted
 * last, which after the reservation is the window: whatever @dma_bits
 * is, the bound driver's own mappings would land just under
 * 2^(dma_bits-1), inside the (dma_bits - 1) window. Unbind unmaps
 * those, but an MSI doorbell page (ARM ITS behind an SMMU) stays mapped
 * for the life of the domain and would keep that window from being
 * reserved again. Insert a park IOVA under 2^VFMIG_IOVA_PARK_BITS,
 * below the smallest window and so below all of them, right after the
 * window, so later allocations start there for any @dma_bits. Best
 * effort: the doorbell is mapped once per domain, so without the park
 * a VF loses at most the one window below the first it was bound with.
 *
 * The park must be larger than iova_rcache_range() (32 IOVA pages, not
 * exported): smaller IOVAs are freed into and served from the per-CPU
 * IOVA caches without touching the tree, so a re-track's park would
 * come from the cache and insert nothing.
 */
#define VFMIG_IOVA_PARK_BITS	(VFMIG_IOVA_MIN_DMA_MASK_BITS - 1)
#define VFMIG_IOVA_PARK_BYTES	(64 * VFMIG_IOVA_GRANULE)

static void vfmig_iova_park(struct vfmig_iova_domain *dom,
			    unsigned int dma_bits)
{
	struct device *dev = &dom->vf_pdev->dev;

	if (dma_set_mask(dev, DMA_BIT_MASK(VFMIG_IOVA_PARK_BITS)) ||
	    !dma_iova_try_alloc(dev, &dom->park, 0, VFMIG_IOVA_PARK_BYTES))
		dev_info(dev,
			 "vfmig_iova: vf %u could not park an IOVA below its window; mappings that outlive the driver may block a smaller window later\n",
			 dom->vf_id);
	dma_set_mask(dev, DMA_BIT_MASK(dma_bits));
}

/* -------- exported API -------------------------------------------------- */

int vfmig_iova_domain_create(struct pci_dev *vf_pdev, u32 vf_id,
			     unsigned int dma_bits,
			     struct vfmig_iova_domain **out)
{
	u64 base, size, limit, aperture_end;
	bool fq;
	struct iommu_domain *dma_dom;
	struct vfmig_iova_domain *dom;
	unsigned int s;
	int err;

	if (!vf_pdev || !out)
		return -EINVAL;
	if (dma_bits < VFMIG_IOVA_MIN_DMA_MASK_BITS ||
	    dma_bits > VFMIG_IOVA_DEFAULT_DMA_MASK_BITS)
		return -EINVAL;

	/*
	 * Every VF tracked with the same @dma_bits reserves the same
	 * window: each VF is its own IOMMU group with its own managed
	 * domain, so identical ranges do not collide, and a saved image's
	 * IOVAs replay onto any VF of the PF rather than only the VF index
	 * it was saved from. VFs that do share a domain fail the
	 * reservation below instead of overlapping.
	 */
	size = VFMIG_IOVA_WINDOW_BYTES(dma_bits);
	base = size;

	/*
	 * The arena lives inside the VF's managed dma-iommu domain: its IOVA
	 * allocator is what dma_iova_try_alloc() reserves from and its page
	 * tables are what dma_iova_link() programs. A VF in IOMMU passthrough
	 * (an identity default domain, e.g. from iommu=pt) has neither -- the
	 * device emits physical addresses, which are neither reservable nor
	 * reproducible across a migration. Refuse tracking with an actionable
	 * message instead of the opaque -EOPNOTSUPP the reservation call
	 * would otherwise return.
	 */
	if (!use_dma_iommu(&vf_pdev->dev)) {
		dev_warn(&vf_pdev->dev,
			 "vfmig_iova: vf %u is in IOMMU passthrough (identity domain); migratable VFs require a managed DMA-IOMMU domain -- disable iommu=pt or set this VF's iommu_group type to DMA\n",
			 vf_id);
		return -EOPNOTSUPP;
	}

	/*
	 * The arena keeps the VF on its managed DMA-IOMMU domain and backs
	 * every migratable buffer with dma_iova_link(IOMMU_CACHE). That is
	 * a valid substitute for dma_alloc_coherent() only on a coherent
	 * device -- exactly the envelope user RDMA already requires (MR
	 * pages are mapped once and accessed by HCA + CPU with no
	 * dma_sync). Refuse tracking on a non-coherent device rather than
	 * silently handing the firmware uncached memory.
	 */
	if (!dev_is_dma_coherent(&vf_pdev->dev)) {
		dev_warn(&vf_pdev->dev,
			 "vfmig_iova: vf %u device is not DMA-coherent; migration unsupported\n",
			 vf_id);
		return -EOPNOTSUPP;
	}

	dom = kzalloc(sizeof(*dom), GFP_KERNEL);
	if (!dom)
		return -ENOMEM;

	mutex_init(&dom->lock);
	mt_init(&dom->pages);
	INIT_LIST_HEAD(&dom->kobjs);
	dom->user_index = RB_ROOT;
	atomic_long_set(&dom->awaiting_bind_hits, 0);
	dom->vf_id = vf_id;
	dom->dma_bits = dma_bits;
	dom->base  = base;
	dom->size  = size;

	/*
	 * Per-slot bump cursors: each starts at its slot's window base.
	 * Slot 0 (VFMIG_SLOT_INVALID) gets a cursor too, to keep the
	 * indexing trivial -- alloc_slot rejects SLOT_INVALID before it
	 * ever touches cursor[0]. next_auto_key[] is zero-initialized by
	 * kzalloc above; first auto-assignment yields key 1.
	 */
	for (s = 0; s < VFMIG_IOVA_NR_SLOTS; s++)
		dom->cursor[s] = vfmig_iova_slot_base(dom,
						      (enum vfmig_iova_slot)s);
	/*
	 * USER_PAGE is expand-to-fill with a kcoherent carve at its base,
	 * so its cursor starts past the carve, not at slot_base.
	 */
	dom->cursor[VFMIG_SLOT_USER_PAGE] = vfmig_iova_user_page_start(dom);

	dom->vf_pdev = pci_dev_get(vf_pdev);

	/*
	 * The window's placement follows from the DMA mask at reservation
	 * time (see "IOVA window layout" in vfmig_iova.h), and an unbound
	 * VF carries whatever mask it last had: PCI's 32-bit default on a
	 * fresh VF, or the 64 bits mlx5 set on one bound before. Set it
	 * for every reservation and leave it: the mask only bounds future
	 * allocations, and the driver that binds next raising it keeps the
	 * window within reach.
	 */
	err = dma_set_mask(&vf_pdev->dev, DMA_BIT_MASK(dma_bits));
	if (!err && dma_get_mask(&vf_pdev->dev) != DMA_BIT_MASK(dma_bits))
		err = -EIO;
	if (err) {
		dev_warn(&vf_pdev->dev,
			 "vfmig_iova: vf %u cannot take a %u-bit DMA mask (mask now 0x%llx): %d\n",
			 vf_id, dma_bits, dma_get_mask(&vf_pdev->dev), err);
		goto err_pci_put;
	}

	/*
	 * The allocator also stops at the IOMMU aperture and the bus DMA
	 * limit. Either one below the window's top would make the
	 * reservation below fail or land lower; say which.
	 */
	limit = base + size - 1;
	dma_dom = iommu_get_domain_for_dev(&vf_pdev->dev);
	aperture_end = dma_dom->geometry.force_aperture ?
		       (u64)dma_dom->geometry.aperture_end : U64_MAX;
	if (aperture_end < limit ||
	    (vf_pdev->dev.bus_dma_limit && vf_pdev->dev.bus_dma_limit < limit)) {
		dev_warn(&vf_pdev->dev,
			 "vfmig_iova: vf %u IOVA window [0x%llx, 0x%llx) is out of reach: IOMMU aperture ends at 0x%llx, bus DMA limit 0x%llx\n",
			 vf_id, base, base + size, aperture_end,
			 (u64)vf_pdev->dev.bus_dma_limit);
		err = -EOPNOTSUPP;
		goto err_pci_put;
	}

	/*
	 * Reserve before any other DMA traffic on this VF. With the mask,
	 * aperture and bus limit all reaching the window's top, a failure
	 * is a platform reservation or a live mapping inside the window;
	 * SET_TRACKED fails here with a printed reason rather than deep
	 * inside a later cmd-ring DMA.
	 *
	 * IOVAs a driver unmapped from a DMA-FQ domain sit in its flush
	 * queue, where the allocator's flush-and-retry on failure does not
	 * reach, until a timer frees them; give that one chance to run.
	 */
	fq = dma_dom->type == IOMMU_DOMAIN_DMA_FQ;
	err = vfmig_iova_reserve_window(vf_pdev, vf_id, &dom->arena, base,
					size, dma_bits, !fq);
	if (err && fq) {
		dev_info(&vf_pdev->dev,
			 "vfmig_iova: vf %u IOVA window [0x%llx, 0x%llx) is in use; retrying once the DMA-FQ domain's flush queue has drained\n",
			 vf_id, base, base + size);
		msleep(VFMIG_IOVA_FQ_DRAIN_MS);
		err = vfmig_iova_reserve_window(vf_pdev, vf_id, &dom->arena,
						base, size, dma_bits, true);
	}
	if (err)
		goto err_pci_put;
	dom->arena_dom = dma_dom;
	vfmig_iova_park(dom, dma_bits);

	dev_info(&vf_pdev->dev,
		 "vfmig_iova: vf %u IOVA window [0x%llx, 0x%llx) reserved under a %u-bit DMA mask (IOMMU aperture ends at 0x%llx, bus DMA limit 0x%llx)\n",
		 vf_id, base, base + size, dma_bits, aperture_end,
		 (u64)vf_pdev->dev.bus_dma_limit);

	dev_info(&vf_pdev->dev,
		 "vfmig_iova: vf %u arena reserved on managed domain: kernel slots [0x%llx, 0x%llx) (%u x 0x%llx) + kcoherent carve 0x%llx + USER_PAGE [0x%llx, 0x%llx)\n",
		 vf_id, dom->base,
		 vfmig_iova_slot_base(dom, VFMIG_SLOT_USER_PAGE),
		 VFMIG_IOVA_KERNEL_NR_SLOTS, (u64)VFMIG_IOVA_SLOT_BYTES,
		 (u64)VFMIG_IOVA_KCOHERENT_BYTES,
		 vfmig_iova_user_page_start(dom), base + size);

	*out = dom;
	return 0;

err_pci_put:
	pci_dev_put(dom->vf_pdev);
	dom->vf_pdev = NULL;
	mutex_destroy(&dom->lock);
	kfree(dom);
	return err;
}

unsigned int vfmig_iova_domain_dma_bits(const struct vfmig_iova_domain *dom)
{
	return dom->dma_bits;
}

u64 vfmig_iova_window_bits(struct pci_dev *pf_pdev)
{
	u64 aperture_end = U64_MAX, limit = pf_pdev->dev.bus_dma_limit;
	struct iommu_domain *probe;
	unsigned int bits;
	char why[80];
	u64 mask = 0;

	/*
	 * An unattached paging domain from the PF's IOMMU has the geometry
	 * its VFs' DMA domains get; a PF without an IOMMU has VFs that
	 * cannot be tracked at all.
	 */
	probe = iommu_paging_domain_alloc(&pf_pdev->dev);
	if (IS_ERR(probe))
		return 0;
	if (probe->geometry.force_aperture)
		aperture_end = probe->geometry.aperture_end;
	iommu_domain_free(probe);

	for (bits = VFMIG_IOVA_MIN_DMA_MASK_BITS;
	     bits <= VFMIG_IOVA_DEFAULT_DMA_MASK_BITS; bits++) {
		u64 size = VFMIG_IOVA_WINDOW_BYTES(bits);

		if (aperture_end < DMA_BIT_MASK(bits) ||
		    (limit && limit < DMA_BIT_MASK(bits)) ||
		    vfmig_iova_window_blocked(pf_pdev, size, size, why,
					      sizeof(why)))
			continue;
		mask |= BIT_ULL(bits);
	}
	return mask;
}

unsigned int vfmig_iova_nr_pages(struct vfmig_iova_domain *dom)
{
	unsigned int n;

	if (!dom)
		return 0;
	mutex_lock(&dom->lock);
	n = dom->n_pages;
	mutex_unlock(&dom->lock);
	return n;
}

void vfmig_iova_domain_destroy(struct vfmig_iova_domain *dom)
{
	struct vfmig_iova_kobj *k, *ktmp;
	struct vfmig_iova_page *p;
	struct pci_dev *vf_pdev;
	bool arena_live;

	if (!dom)
		return;
	vf_pdev = dom->vf_pdev;

	/*
	 * The arena lives in the VF's managed DMA-IOMMU domain. On the
	 * SET_TRACKED{disable} path the VF (and that domain) are still
	 * present, so we must dma_iova_unlink() every mapping and release
	 * the reservation. On the teardown path this runs from
	 * mlx5_sriov_disable() *after* pci_disable_sriov() has removed the
	 * VF pci_dev: the device's iommu_group -- and with it the iovad,
	 * its page tables and our reservation -- are already gone, so any
	 * dma_iova_*() call here would dereference a NULL iommu_group. Skip
	 * the arena side in that case and only free memory we own.
	 *
	 * The same holds if the VF's default domain was replaced while it
	 * was tracked (a write to its iommu_group/type): the old domain took
	 * the reservation and mappings with it, and dma_iova_*() would act
	 * on the new one -- an identity domain has no DMA cookie at all.
	 */
	arena_live = vf_pdev && use_dma_iommu(&vf_pdev->dev) &&
		     iommu_get_domain_for_dev(&vf_pdev->dev) == dom->arena_dom;
	if (vf_pdev && !arena_live && vf_pdev->dev.iommu_group)
		dev_warn(&vf_pdev->dev,
			 "vfmig_iova: vf %u DMA domain changed while tracked; arena went with the old domain\n",
			 dom->vf_id);

	mutex_lock(&dom->lock);
	while ((p = vfmig_iova_first_from_locked(dom, 0))) {
		vfmig_iova_remove_locked(dom, p);
		vfmig_iova_destroy_page_locked(dom, p, arena_live);
	}
	mtree_destroy(&dom->pages);
	list_for_each_entry_safe(k, ktmp, &dom->kobjs, node) {
		list_del(&k->node);
		kfree(k);
	}
	dom->n_kobjs = 0;
	if (arena_live) {
		dma_iova_free(&vf_pdev->dev, &dom->arena);
		if (dma_use_iova(&dom->park))
			dma_iova_free(&vf_pdev->dev, &dom->park);
	}
	mutex_unlock(&dom->lock);

	if (vf_pdev) {
		dev_info(&vf_pdev->dev,
			 "vfmig_iova: vf %u arena %s\n", dom->vf_id,
			 arena_live ? "released" :
				      "reclaimed with VF domain");
		pci_dev_put(vf_pdev);
	}

	mutex_destroy(&dom->lock);
	kfree(dom);
}

int vfmig_iova_alloc_slot(struct vfmig_iova_domain *dom,
			  enum vfmig_iova_slot slot, u64 instance_key,
			  size_t size, gfp_t gfp,
			  dma_addr_t *iova_out, void **vaddr_out)
{
	struct vfmig_iova_page *p;
	size_t aligned;
	u64 iova, slot_end;
	u64 caller_key;
	int err;

	if (!dom || !iova_out || !vaddr_out || size == 0)
		return -EINVAL;
	if (slot <= VFMIG_SLOT_INVALID || slot >= VFMIG_SLOT_USER_PAGE)
		return -EINVAL;

	aligned = ALIGN(size, VFMIG_IOVA_GRANULE);

	mutex_lock(&dom->lock);

	/*
	 * Auto-assign instance_key if the caller passed 0. Per-slot
	 * counter, so adding allocations in another slot doesn't perturb
	 * this slot's keys. Caller-pinned (non-zero) keys are recorded
	 * as-is and don't bump the counter. @caller_key remembers the
	 * pre-resolution value so the drift diagnostic can tell a 0/auto
	 * caller from a pinned one.
	 */
	caller_key = instance_key;
	if (instance_key == 0)
		instance_key = ++dom->next_auto_key[slot];

	iova = dom->cursor[slot];
	for (p = vfmig_iova_find_locked(dom, iova); p && p->claimed;
	     p = vfmig_iova_find_locked(dom, iova))
		iova = p->iova + p->len;
	slot_end = vfmig_iova_slot_end(dom, slot);
	if (iova + aligned > slot_end) {
		dev_warn_ratelimited(&dom->vf_pdev->dev,
				     "vfmig_iova: vf %u slot %u exhausted at cursor 0x%llx (slot_end 0x%llx, asked %zu)\n",
				     dom->vf_id, slot, iova, slot_end,
				     aligned);
		err = -ENOSPC;
		goto out_unlock;
	}

	/*
	 * Lookup-or-alloc at the per-slot cursor. An entry already mapped
	 * at @iova came from a prior vfmig_iova_replay_page(): the
	 * destination's probe is re-claiming a page the source snapshotted,
	 * so hand back the replayed page (which carries the source's
	 * contents) instead of installing a fresh zeroed one -- this is
	 * what makes a *migrated* VF's cmd ring / FW pages / EQ buffers
	 * functional after LOAD. The size must match the source's
	 * allocation at this slot position; a mismatch is a determinism
	 * break, not a page we can safely hand back.
	 */
	p = vfmig_iova_find_locked(dom, iova);
	if (p) {
		if (p->len != aligned) {
			dev_warn(&dom->vf_pdev->dev,
				 "vfmig_iova: vf %u slot %u replay/alloc size mismatch at IOVA 0x%llx: replayed %zu, requested %zu\n",
				 dom->vf_id, slot, iova, p->len, aligned);
			err = -EINVAL;
			goto out_unlock;
		}
		/*
		 * Diagnostic only: once drift detection is armed (LOAD
		 * finished replaying), a resolved-key mismatch means the
		 * destination's pinned/auto allocation sequence in this
		 * slot diverged from the source's. Log it but still
		 * re-claim the page -- strict -EPROTO enforcement (and the
		 * kcoherent fallback for legitimate post-restore growth)
		 * arrives with the USER_PAGE work. An EQ key was set after
		 * the source's alloc, so it never matches an alloc-time key.
		 */
		if (dom->drift_armed && p->instance_key != instance_key &&
		    !VFMIG_EQ_KEY_IS_EQ(p->instance_key))
			dev_warn_ratelimited(&dom->vf_pdev->dev,
				"vfmig_iova: vf %u slot %u DRIFT: caller key %s (resolved 0x%llx) but replayed entry at IOVA 0x%llx carries key 0x%llx\n",
				dom->vf_id, slot,
				caller_key == 0 ? "0/auto" : "pinned",
				(unsigned long long)instance_key,
				(unsigned long long)iova,
				(unsigned long long)p->instance_key);
		p->slot		= slot;
		p->instance_key	= instance_key;
		p->claimed	= true;
		dom->cursor[slot] = iova + aligned;
		*iova_out  = p->iova;
		*vaddr_out = p->vaddr;
		err = 0;
		goto out_unlock;
	}

	err = vfmig_iova_install_page_locked(dom, slot, instance_key,
					     iova, aligned, gfp, &p);
	if (err)
		goto out_unlock;

	p->claimed = true;
	dom->cursor[slot] = iova + aligned;
	*iova_out  = p->iova;
	*vaddr_out = p->vaddr;
	err = 0;

out_unlock:
	mutex_unlock(&dom->lock);
	return err;
}

void vfmig_iova_free_slot(struct vfmig_iova_domain *dom,
			  enum vfmig_iova_slot slot,
			  dma_addr_t iova, size_t size)
{
	struct vfmig_iova_page *p;
	size_t aligned;

	if (!dom)
		return;
	if (slot <= VFMIG_SLOT_INVALID || slot >= VFMIG_SLOT_NR) {
		dev_warn(&dom->vf_pdev->dev,
			 "vfmig_iova: free_slot: bad slot %u for IOVA 0x%llx\n",
			 slot, (u64)iova);
		return;
	}
	aligned = ALIGN(size, VFMIG_IOVA_GRANULE);

	mutex_lock(&dom->lock);
	p = vfmig_iova_find_locked(dom, iova);
	if (!p) {
		dev_warn(&dom->vf_pdev->dev,
			 "vfmig_iova: vf %u free of unknown IOVA 0x%llx (slot %u)\n",
			 dom->vf_id, (u64)iova, slot);
		goto out_unlock;
	}
	WARN_ON_ONCE(p->slot != slot);
	if (p->len != aligned) {
		dev_warn(&dom->vf_pdev->dev,
			 "vfmig_iova: vf %u free size mismatch at IOVA 0x%llx (slot %u): have %zu, asked %zu\n",
			 dom->vf_id, (u64)iova, slot, p->len, aligned);
		/* still proceed: the entry is what it is */
	}
	vfmig_iova_remove_locked(dom, p);
	vfmig_iova_destroy_page_locked(dom, p, true);

out_unlock:
	mutex_unlock(&dom->lock);
}

int vfmig_iova_set_key(struct vfmig_iova_domain *dom,
		       enum vfmig_iova_slot slot, dma_addr_t iova,
		       u64 instance_key)
{
	struct vfmig_iova_page *p;
	int err = 0;

	if (!dom || slot <= VFMIG_SLOT_INVALID || slot >= VFMIG_SLOT_USER_PAGE)
		return -EINVAL;

	mutex_lock(&dom->lock);
	p = vfmig_iova_find_locked(dom, (u64)iova);
	if (!p || p->slot != slot || p->external)
		err = -ENOENT;
	else
		p->instance_key = instance_key;
	mutex_unlock(&dom->lock);
	return err;
}

int vfmig_iova_find_key(struct vfmig_iova_domain *dom,
			enum vfmig_iova_slot slot, u64 match, u64 mask,
			dma_addr_t *iova_out, u64 *key_out)
{
	struct vfmig_iova_page *p;
	int err = -ENOENT;

	if (!dom || !iova_out || !key_out)
		return -EINVAL;

	mutex_lock(&dom->lock);
	vfmig_iova_for_each_in_locked(dom, p, vfmig_iova_slot_base(dom, slot),
				      vfmig_iova_slot_end(dom, slot)) {
		if (p->slot != slot || p->external || p->claimed ||
		    (p->instance_key & mask) != match)
			continue;
		*iova_out = p->iova;
		*key_out = p->instance_key;
		err = 0;
		break;
	}
	mutex_unlock(&dom->lock);
	return err;
}

int vfmig_iova_claim_range(struct vfmig_iova_domain *dom,
			   enum vfmig_iova_slot slot, dma_addr_t iova,
			   unsigned int n, size_t len, void **vaddrs)
{
	struct vfmig_iova_page *p;
	size_t aligned;
	unsigned int i;
	u64 want;
	int err = 0;

	if (!dom || !vaddrs || !n || !len ||
	    slot <= VFMIG_SLOT_INVALID || slot >= VFMIG_SLOT_USER_PAGE)
		return -EINVAL;
	aligned = ALIGN(len, VFMIG_IOVA_GRANULE);

	mutex_lock(&dom->lock);
	want = (u64)iova;
	for (i = 0; i < n; i++) {
		p = vfmig_iova_find_locked(dom, want);
		if (!p || p->len != aligned ||
		    p->slot != slot || p->external) {
			err = -ENOENT;
			goto out_unlock;
		}
		if (p->claimed) {
			err = -EBUSY;
			goto out_unlock;
		}
		vaddrs[i] = p->vaddr;
		want += aligned;
	}

	want = (u64)iova;
	for (i = 0; i < n; i++) {
		p = vfmig_iova_find_locked(dom, want);
		p->claimed = true;
		want += aligned;
	}

out_unlock:
	mutex_unlock(&dom->lock);
	return err;
}

int vfmig_iova_user_page_map_phys(struct vfmig_iova_domain *dom,
				  phys_addr_t phys, size_t len, gfp_t gfp,
				  dma_addr_t *iova_out)
{
	struct vfmig_iova_page *p;
	size_t aligned;
	u64 iova, slot_end;
	int err;

	if (!dom || !iova_out || len == 0)
		return -EINVAL;
	if (!IS_ALIGNED(phys, VFMIG_IOVA_GRANULE))
		return -EINVAL;

	aligned = ALIGN(len, VFMIG_IOVA_GRANULE);

	mutex_lock(&dom->lock);

	iova = dom->cursor[VFMIG_SLOT_USER_PAGE];
	slot_end = vfmig_iova_slot_end(dom, VFMIG_SLOT_USER_PAGE);
	if (iova + aligned > slot_end) {
		dev_warn_ratelimited(&dom->vf_pdev->dev,
				     "vfmig_iova: vf %u USER_PAGE slot exhausted at cursor 0x%llx (slot_end 0x%llx, asked %zu)\n",
				     dom->vf_id, iova, slot_end, aligned);
		err = -ENOSPC;
		goto out_unlock;
	}

	/*
	 * The cursor tracks the next fresh USER_PAGE IOVA, so a registry
	 * hit here means another allocator (kernel slot or a leaked prior
	 * map) already sits on it -- a kernel bug. Fail
	 * cleanly rather than silently overwrite. (Stage 2's LOAD-side
	 * placeholder replay will introduce a legitimate hit path here.)
	 */
	p = vfmig_iova_find_locked(dom, iova);
	if (p) {
		dev_err_ratelimited(&dom->vf_pdev->dev,
				    "vfmig_iova: vf %u USER_PAGE cursor 0x%llx already mapped (slot %u key 0x%llx len %zu); refusing to overwrite\n",
				    dom->vf_id, iova, p->slot,
				    (unsigned long long)p->instance_key,
				    p->len);
		err = -EEXIST;
		goto out_unlock;
	}

	err = vfmig_iova_install_external_phys_locked(dom,
						      VFMIG_SLOT_USER_PAGE,
						      ++dom->next_auto_key[VFMIG_SLOT_USER_PAGE],
						      iova, phys, aligned, gfp, &p);
	if (err)
		goto out_unlock;

	dom->cursor[VFMIG_SLOT_USER_PAGE] = iova + aligned;
	*iova_out = iova;
	err = 0;

out_unlock:
	mutex_unlock(&dom->lock);
	return err;
}

int vfmig_iova_user_page_unmap_phys(struct vfmig_iova_domain *dom,
				    dma_addr_t iova, size_t len)
{
	struct vfmig_iova_page *p;
	size_t aligned;
	int err;

	if (!dom)
		return -EINVAL;

	aligned = ALIGN(len, VFMIG_IOVA_GRANULE);

	mutex_lock(&dom->lock);

	p = vfmig_iova_find_locked(dom, (u64)iova);
	if (!p) {
		dev_warn_ratelimited(&dom->vf_pdev->dev,
				     "vfmig_iova: vf %u USER_PAGE unmap: no registry entry at IOVA 0x%llx (asked %zu)\n",
				     dom->vf_id, (u64)iova, aligned);
		err = -ENOENT;
		goto out_unlock;
	}
	if (p->slot != VFMIG_SLOT_USER_PAGE || !p->external) {
		dev_warn_ratelimited(&dom->vf_pdev->dev,
				     "vfmig_iova: vf %u USER_PAGE unmap: IOVA 0x%llx is slot %u external=%d (expected USER_PAGE external)\n",
				     dom->vf_id, (u64)iova, p->slot,
				     p->external);
		err = -EINVAL;
		goto out_unlock;
	}
	if (p->len != aligned)
		dev_warn_ratelimited(&dom->vf_pdev->dev,
				     "vfmig_iova: vf %u USER_PAGE unmap size mismatch at IOVA 0x%llx: have %zu, asked %zu\n",
				     dom->vf_id, (u64)iova, p->len, aligned);

	vfmig_iova_remove_locked(dom, p);
	vfmig_iova_destroy_page_locked(dom, p, true);
	err = 0;

out_unlock:
	mutex_unlock(&dom->lock);
	return err;
}

int vfmig_iova_replay_page(struct vfmig_iova_domain *dom,
			   enum vfmig_iova_slot slot, u64 instance_key,
			   dma_addr_t iova, const void *contents, size_t len)
{
	struct vfmig_iova_page *p;
	enum vfmig_iova_slot iova_slot;
	int err;

	if (!dom || !contents)
		return -EINVAL;
	if (slot <= VFMIG_SLOT_INVALID || slot >= VFMIG_SLOT_NR) {
		dev_warn(&dom->vf_pdev->dev,
			 "vfmig_iova: vf %u replay: slot %u out of range\n",
			 dom->vf_id, slot);
		return -EINVAL;
	}
	if (slot == VFMIG_SLOT_USER_PAGE) {
		/*
		 * USER_PAGE uses a separate replay path: its wire records
		 * (added in a later patch) carry identity only, not
		 * contents, and install as awaiting-bind placeholders. A
		 * HOST_PAGE record, which does carry contents, must never
		 * target the USER_PAGE slot.
		 */
		dev_warn(&dom->vf_pdev->dev,
			 "vfmig_iova: vf %u replay_page: USER_PAGE slot is not content-replayable\n",
			 dom->vf_id);
		return -EOPNOTSUPP;
	}

	/*
	 * Cross-check that the wire-claimed slot agrees with the slot the
	 * destination's own IOVA partitioning assigns to @iova. A mismatch
	 * means source and destination disagree about the slot layout
	 * (a wire-incompatible window or slot set):
	 * the determinism guarantee is broken, so refuse rather than
	 * install at an unexpected slot.
	 */
	iova_slot = vfmig_iova_slot_from_iova(dom, (u64)iova);
	if (iova_slot != slot) {
		dev_warn(&dom->vf_pdev->dev,
			 "vfmig_iova: vf %u replay: wire claims slot %u for IOVA 0x%llx but destination maps it to slot %u\n",
			 dom->vf_id, slot, (u64)iova, iova_slot);
		return -ERANGE;
	}

	mutex_lock(&dom->lock);

	/*
	 * Replay after arming is anomalous: the LOAD path arms exactly
	 * once, after every promised HOST_PAGE record has been replayed. A
	 * late replay would grow expected_count[] after the footprint was
	 * declared frozen. Refuse it.
	 */
	if (WARN_ON_ONCE(dom->drift_armed)) {
		err = -EBUSY;
		goto out_unlock;
	}

	err = vfmig_iova_install_page_locked(dom, slot, instance_key,
					     (u64)iova, len, GFP_KERNEL, &p);
	if (err)
		goto out_unlock;

	memcpy(p->vaddr, contents, len);
	dom->expected_count[slot]++;

	/*
	 * Push the slot cursor past the highest replayed IOVA so a later
	 * vfmig_iova_reset_cursor() rewinds to the slot base, and so that
	 * absent a reset fresh allocs still don't collide with replays.
	 */
	if ((u64)iova + len > dom->cursor[slot])
		dom->cursor[slot] = (u64)iova + len;

out_unlock:
	mutex_unlock(&dom->lock);
	return err;
}

/* -------- (instance_key, iova) secondary index ------------------------- */

/*
 * dom->lock held. Insert @new into dom->user_index, keyed by the
 * composite (instance_key, iova). A multi-page user object installs one
 * sibling entry per source-side sg -- all sharing @instance_key but at
 * distinct iovas -- so the iova tie-breaker keeps them from colliding.
 * Returns -EEXIST on a truly-duplicate (instance_key, iova) pair (a
 * kernel-state bug), else 0.
 *
 * Pre-condition: VFMIG_HUOBJ_KIND(@new->instance_key) != KIND_NONE
 * (auto-numbered entries don't go in the tree). The caller is
 * responsible for also linking @new in dom->pages.
 */
static int
vfmig_iova_user_index_insert_locked(struct vfmig_iova_domain *dom,
				    struct vfmig_iova_page *new)
{
	struct rb_node **link = &dom->user_index.rb_node;
	struct rb_node *parent = NULL;
	struct vfmig_iova_page *p;

	while (*link) {
		parent = *link;
		p = rb_entry(parent, struct vfmig_iova_page,
			     user_index_node);
		if (new->instance_key < p->instance_key)
			link = &parent->rb_left;
		else if (new->instance_key > p->instance_key)
			link = &parent->rb_right;
		else if (new->iova < p->iova)
			link = &parent->rb_left;
		else if (new->iova > p->iova)
			link = &parent->rb_right;
		else
			return -EEXIST;
	}
	rb_link_node(&new->user_index_node, parent, link);
	rb_insert_color(&new->user_index_node, &dom->user_index);
	return 0;
}

/*
 * dom->lock held. Look up the LEFTMOST (lowest-iova) external registry
 * entry whose @instance_key equals @key, or NULL if none. For a single-
 * page uobject the leftmost match is the only match; for a multi-page
 * uobject it is the head of the iova-ascending sibling chain, walked by
 * vfmig_iova_user_index_next_sibling_locked().
 */
static struct vfmig_iova_page *
vfmig_iova_user_index_lookup_locked(struct vfmig_iova_domain *dom, u64 key)
{
	struct rb_node *n = dom->user_index.rb_node;
	struct vfmig_iova_page *found = NULL;
	struct vfmig_iova_page *p;

	while (n) {
		p = rb_entry(n, struct vfmig_iova_page, user_index_node);
		if (key < p->instance_key) {
			n = n->rb_left;
		} else if (key > p->instance_key) {
			n = n->rb_right;
		} else {
			found = p;
			n = n->rb_left;
		}
	}
	return found;
}

/*
 * dom->lock held. Return the next sibling of @p sharing @p's
 * instance_key, or NULL if @p is the trailing sibling. Sibling order is
 * iova-ascending, mirroring the dom->pages primary index.
 */
static struct vfmig_iova_page *
vfmig_iova_user_index_next_sibling_locked(struct vfmig_iova_page *p)
{
	struct rb_node *next = rb_next(&p->user_index_node);
	struct vfmig_iova_page *q;

	if (!next)
		return NULL;
	q = rb_entry(next, struct vfmig_iova_page, user_index_node);
	if (q->instance_key != p->instance_key)
		return NULL;
	return q;
}

/*
 * Install a LOAD-side awaiting-bind placeholder: an external USER_PAGE
 * registry entry that reserves the wire-provided [iova, iova+len) window
 * and records the (kind, fw_id) identity in @instance_key, but installs
 * no arena link (there is no umem to point at yet -- @page / @vaddr stay
 * NULL). @instance_key must already be retagged (kind byte != NONE); the
 * placeholder is what a later slice's restore path looks up and binds.
 * Same window/alignment/duplicate validation as the phys installer.
 * Caller holds @dom->lock.
 */
static int
vfmig_iova_install_external_placeholder_locked(struct vfmig_iova_domain *dom,
					       enum vfmig_iova_slot slot,
					       u64 instance_key, u64 iova,
					       size_t len, gfp_t gfp,
					       struct vfmig_iova_page **out_p)
{
	struct vfmig_iova_page *p;
	int err;

	if (!IS_ALIGNED(iova, VFMIG_IOVA_GRANULE) ||
	    !IS_ALIGNED(len, VFMIG_IOVA_GRANULE) ||
	    len == 0)
		return -EINVAL;
	if (slot != VFMIG_SLOT_USER_PAGE)
		return -EINVAL;
	if (VFMIG_HUOBJ_KIND(instance_key) == VFMIG_HUOBJ_KIND_NONE)
		return -EINVAL;
	if (iova < vfmig_iova_user_page_start(dom) ||
	    iova + len > vfmig_iova_slot_end(dom, slot))
		return -ERANGE;

	p = kzalloc(sizeof(*p), gfp);
	if (!p)
		return -ENOMEM;

	p->page		 = NULL;
	p->vaddr	 = NULL;
	p->iova		 = iova;
	p->len		 = len;
	p->slot		 = slot;
	p->instance_key	 = instance_key;
	p->external	 = true;
	p->awaiting_bind = true;
	RB_CLEAR_NODE(&p->user_index_node);

	err = vfmig_iova_user_index_insert_locked(dom, p);
	if (err) {
		kfree(p);
		return err;
	}

	err = vfmig_iova_insert_locked(dom, p, gfp);
	if (err) {
		rb_erase(&p->user_index_node, &dom->user_index);
		kfree(p);
		return err;
	}

	*out_p = p;
	return 0;
}

/*
 * Replay one HOST_USER_PAGE record into @dom on the LOAD/destination
 * side: install an awaiting-bind placeholder at the wire-provided @iova
 * for the (kind, fw_id) packed into @instance_key. Unlike
 * vfmig_iova_replay_page() this carries no contents -- the umem pages are
 * the migration tool's to restore -- so it only reserves the IOVA window
 * and records the identity. Bumps the USER_PAGE expected-count and pushes
 * the slot cursor past the placeholder, mirroring replay_page. Must run
 * before the domain is drift-armed. Returns 0 or a negative errno.
 */
int vfmig_iova_replay_external(struct vfmig_iova_domain *dom,
			       enum vfmig_iova_slot slot, u64 instance_key,
			       dma_addr_t iova, size_t len)
{
	struct vfmig_iova_page *p;
	int err;

	if (!dom)
		return -EINVAL;

	mutex_lock(&dom->lock);

	if (WARN_ON_ONCE(dom->drift_armed)) {
		err = -EBUSY;
		goto out_unlock;
	}

	err = vfmig_iova_install_external_placeholder_locked(dom, slot,
							     instance_key,
							     (u64)iova, len,
							     GFP_KERNEL, &p);
	if (err)
		goto out_unlock;

	dom->expected_count[slot]++;
	if ((u64)iova + len > dom->cursor[slot])
		dom->cursor[slot] = (u64)iova + len;

out_unlock:
	mutex_unlock(&dom->lock);
	return err;
}

int vfmig_iova_retag_external_range(struct vfmig_iova_domain *dom,
				    dma_addr_t iova_base, size_t length,
				    u64 new_instance_key)
{
	u8 new_kind = VFMIG_HUOBJ_KIND(new_instance_key);
	struct vfmig_iova_page *p;
	u64 base = (u64)iova_base;
	unsigned int retagged = 0;
	int err = 0;
	u64 limit;

	if (!dom || length == 0)
		return -EINVAL;
	limit = base + length;
	if (!IS_ALIGNED(base, VFMIG_IOVA_GRANULE) ||
	    !IS_ALIGNED(length, VFMIG_IOVA_GRANULE))
		return -EINVAL;
	if (new_kind == VFMIG_HUOBJ_KIND_NONE)
		return -EINVAL;

	mutex_lock(&dom->lock);

	/*
	 * The registry iterates in IOVA order, so a single forward walk from
	 * @base covers every entry overlapping [base, limit). A multi-page
	 * user object (umem spanning >1 page) yields multiple entries in
	 * the range, one per source-side sg, all retagged with the same key.
	 */
	vfmig_iova_for_each_from_locked(dom, p, base) {
		if (p->iova >= limit)
			break;		/* sorted: past the range */
		if (!p->external)
			continue;	/* kernel slot; skip silently */

		if (p->instance_key == new_instance_key) {
			retagged++;	/* idempotent re-retag: no-op */
			continue;
		}
		if (VFMIG_HUOBJ_KIND(p->instance_key) !=
		    VFMIG_HUOBJ_KIND_NONE) {
			/*
			 * Already claimed by a different (kind, fw_id):
			 * overlapping umem ranges from two uobject
			 * creations. Source-side bug; roll back below.
			 */
			err = -EEXIST;
			break;
		}
		/*
		 * Auto-numbered (kind == NONE) entry: claim the key and
		 * add it to the (instance_key, iova) secondary index. With
		 * the composite ordering this only fails on a duplicate
		 * (key, iova) pair (a kernel-state bug); either way the
		 * key write is reverted and the whole call rolls back.
		 */
		p->instance_key = new_instance_key;
		err = vfmig_iova_user_index_insert_locked(dom, p);
		if (err) {
			p->instance_key = 0;
			break;
		}
		retagged++;
	}

	if (err) {
		/*
		 * Revert every entry we retagged in this call -- the only
		 * entries in [base, limit) whose key now equals
		 * @new_instance_key -- back to the auto-numbered sentinel,
		 * removing each from the secondary index as we go.
		 */
		vfmig_iova_for_each_from_locked(dom, p, base) {
			if (p->iova >= limit)
				break;
			if (!p->external)
				continue;
			if (p->instance_key != new_instance_key)
				continue;
			if (!RB_EMPTY_NODE(&p->user_index_node)) {
				rb_erase(&p->user_index_node,
					 &dom->user_index);
				RB_CLEAR_NODE(&p->user_index_node);
			}
			p->instance_key = 0;
		}
		goto out_unlock;
	}

	if (retagged == 0) {
		/*
		 * No external entries on the range: the umem was mapped
		 * through a non-vfmig DMA path, or the callsite ran before
		 * the dma_map that plants the entries.
		 */
		err = -ENOENT;
	}

out_unlock:
	mutex_unlock(&dom->lock);
	return err;
}

int vfmig_iova_bind_user_object(struct vfmig_iova_domain *dom,
				u8 kind, u64 fw_id,
				struct sg_table *sgt)
{
	struct vfmig_iova_page *head, *sib;
	u64 instance_key;
	u64 iova_cur, iova_start, sib_walk;
	size_t reg_total = 0;
	size_t sgt_total = 0;
	unsigned int n_siblings = 0;
	struct scatterlist *sg;
	unsigned int i;
	int err;

	if (!dom || !sgt || sgt->orig_nents == 0)
		return -EINVAL;
	if (kind == VFMIG_HUOBJ_KIND_NONE || kind >= VFMIG_HUOBJ_KIND_NR)
		return -EINVAL;

	instance_key = VFMIG_HUOBJ_KEY(kind, fw_id);

	mutex_lock(&dom->lock);

	head = vfmig_iova_user_index_lookup_locked(dom, instance_key);
	if (!head) {
		err = -ENOENT;
		goto out_unlock;
	}

	/*
	 * Walk every sibling under @instance_key (a multi-page user
	 * object produces one registry entry per source-side sg, all
	 * sharing the key at distinct iovas) and validate in one pass:
	 * each is an external USER_PAGE entry, still awaiting bind
	 * (all-or-nothing: a partial-bound chain is a kernel-state
	 * bug), and its iova is tightly contiguous with the previous
	 * sibling's end (replay_external re-installs the exact source
	 * layout, so contiguity always holds). Accumulate reg_total so
	 * the destination umem's byte coverage can be cross-checked.
	 */
	sib_walk = head->iova;
	for (sib = head; sib;
	     sib = vfmig_iova_user_index_next_sibling_locked(sib)) {
		if (!sib->external || sib->slot != VFMIG_SLOT_USER_PAGE) {
			dev_err_ratelimited(&dom->vf_pdev->dev,
					    "vfmig_iova: vf %u bind: kind=%u fw_id=0x%llx sibling %u not a USER_PAGE entry (slot=%u external=%d)\n",
					    dom->vf_id, kind,
					    (unsigned long long)fw_id,
					    n_siblings, sib->slot,
					    sib->external);
			err = -EINVAL;
			goto out_unlock;
		}
		if (!sib->awaiting_bind) {
			err = -EBUSY;
			goto out_unlock;
		}
		if (sib->iova != sib_walk) {
			dev_err_ratelimited(&dom->vf_pdev->dev,
					    "vfmig_iova: vf %u bind: kind=%u fw_id=0x%llx sibling %u iova 0x%llx not contiguous with 0x%llx\n",
					    dom->vf_id, kind,
					    (unsigned long long)fw_id,
					    n_siblings,
					    (unsigned long long)sib->iova,
					    (unsigned long long)sib_walk);
			err = -EINVAL;
			goto out_unlock;
		}
		sib_walk = sib->iova + sib->len;
		reg_total += sib->len;
		n_siblings++;
	}

	/*
	 * The destination's ib_umem_pin sg_table must cover the same
	 * byte length the source SAVE'd (summed across siblings); a
	 * mismatch means the verb is binding the wrong umem. The dst sg
	 * split need not match the source sibling split -- we map the
	 * dst sgs sequentially at consecutive iovas from head->iova.
	 */
	for_each_sgtable_sg(sgt, sg, i)
		sgt_total += sg->length;
	if (sgt_total != reg_total) {
		dev_warn_ratelimited(&dom->vf_pdev->dev,
				     "vfmig_iova: vf %u bind: kind=%u fw_id=0x%llx sgt total %zu != registry total %zu (%u sibling(s))\n",
				     dom->vf_id, kind,
				     (unsigned long long)fw_id, sgt_total,
				     reg_total, n_siblings);
		err = -EINVAL;
		goto out_unlock;
	}

	/*
	 * One dma_iova_link per dst sg. sg->offset is 0 and sg->length is
	 * PAGE_SIZE-aligned for umem-pinned sg_tables; validate per sg
	 * so a future non-umem caller fails loudly rather than tripping
	 * the link path's internal alignment WARN.
	 */
	iova_start = head->iova;
	iova_cur   = iova_start;
	for_each_sgtable_sg(sgt, sg, i) {
		phys_addr_t phys = page_to_phys(sg_page(sg)) + sg->offset;

		if (!IS_ALIGNED(phys, VFMIG_IOVA_GRANULE) ||
		    !IS_ALIGNED((size_t)sg->length, VFMIG_IOVA_GRANULE) ||
		    sg->length == 0) {
			dev_err_ratelimited(&dom->vf_pdev->dev,
					    "vfmig_iova: vf %u bind: sg[%u] not page-aligned (phys 0x%llx len %u offset %u)\n",
					    dom->vf_id, i,
					    (unsigned long long)phys,
					    sg->length, sg->offset);
			err = -EINVAL;
			goto out_rollback;
		}
		err = dma_iova_link(vfmig_dom_dev(dom), &dom->arena, phys,
				    vfmig_arena_off(dom, iova_cur),
				    sg->length, DMA_BIDIRECTIONAL, 0);
		if (err)
			goto out_rollback;

		sg_dma_address(sg) = iova_cur;
		sg_dma_len(sg)	   = sg->length;
		iova_cur += sg->length;
	}

	err = dma_iova_sync(vfmig_dom_dev(dom), &dom->arena,
			    vfmig_arena_off(dom, iova_start),
			    iova_cur - iova_start);
	if (err)
		goto out_rollback;

	/*
	 * All-or-nothing: every sibling flips together so a partial
	 * bind is never observable. @awaiting_bind_hits counts binds
	 * (one per uobject), not pages.
	 */
	for (sib = head; sib;
	     sib = vfmig_iova_user_index_next_sibling_locked(sib))
		sib->awaiting_bind = false;
	atomic_long_inc(&dom->awaiting_bind_hits);
	err = 0;

out_unlock:
	mutex_unlock(&dom->lock);
	return err;

out_rollback:
	/*
	 * Undo the dma_iova_links issued in this call. The caller treats
	 * the umem as opaque on error and drops pins via
	 * ib_umem_release(); every sibling stays awaiting_bind=true for
	 * retry.
	 */
	if (iova_cur > iova_start)
		dma_iova_unlink(vfmig_dom_dev(dom), &dom->arena,
				vfmig_arena_off(dom, iova_start),
				iova_cur - iova_start, DMA_BIDIRECTIONAL, 0);
	goto out_unlock;
}
EXPORT_SYMBOL(vfmig_iova_bind_user_object);

void vfmig_iova_reset_cursor(struct vfmig_iova_domain *dom)
{
	unsigned int s;
	u64 user_page_hwm;

	if (!dom)
		return;
	mutex_lock(&dom->lock);
	/*
	 * Snapshot the USER_PAGE cursor BEFORE the per-slot reset.
	 * Stage-2 replay (vfmig_iova_replay_external) bumps this cursor
	 * monotonically to (highest_replayed_iova + length) so fresh
	 * post-restore user_page_map_phys() calls land above source-side
	 * replayed placeholders. The loop below would otherwise clobber
	 * that high-water mark with slot_base, and the post-loop adjust
	 * only lifts to user_page_start -- the bottom of the replay
	 * region, where the lowest-IOVA placeholder lives. The first
	 * fresh post-restore user_page allocation would then collide at
	 * user_page_start with the replayed placeholder there and return
	 * -EEXIST. max_t() with user_page_start preserves the replayed
	 * high-water mark on LOAD probe arcs and still ratchets up to
	 * user_page_start on first-time / non-replay arcs (where the
	 * pre-loop value is slot_base, below user_page_start).
	 */
	user_page_hwm = dom->cursor[VFMIG_SLOT_USER_PAGE];

	for (s = 0; s < VFMIG_IOVA_NR_SLOTS; s++) {
		dom->cursor[s] = vfmig_iova_slot_base(dom,
						      (enum vfmig_iova_slot)s);
		dom->next_auto_key[s] = 0;
	}
	/* USER_PAGE floors at user_page_start but preserves the HWM. */
	dom->cursor[VFMIG_SLOT_USER_PAGE] =
		max_t(u64, user_page_hwm, vfmig_iova_user_page_start(dom));
	mutex_unlock(&dom->lock);
}

void vfmig_iova_arm_drift_detection(struct vfmig_iova_domain *dom)
{
	unsigned int s;
	u32 total = 0;

	if (!dom)
		return;
	mutex_lock(&dom->lock);
	if (!dom->drift_armed) {
		dom->drift_armed = true;
		for (s = 0; s < VFMIG_IOVA_NR_SLOTS; s++)
			total += dom->expected_count[s];
		dev_info(&dom->vf_pdev->dev,
			 "vfmig_iova: vf %u drift detection armed (replays: cmd_ring=%u fw_page=%u eq_buf=%u frag_buf=%u db_page=%u dma_coherent=%u, total=%u)\n",
			 dom->vf_id,
			 dom->expected_count[VFMIG_SLOT_CMD_RING],
			 dom->expected_count[VFMIG_SLOT_FW_PAGE],
			 dom->expected_count[VFMIG_SLOT_EQ_BUF],
			 dom->expected_count[VFMIG_SLOT_FRAG_BUF],
			 dom->expected_count[VFMIG_SLOT_DB_PAGE],
			 dom->expected_count[VFMIG_SLOT_DMA_COHERENT],
			 total);
	}
	mutex_unlock(&dom->lock);
}

int vfmig_iova_for_each(struct vfmig_iova_domain *dom,
			vfmig_iova_for_each_fn cb, void *ctx)
{
	struct vfmig_iova_page *p;
	int ret = 0;

	if (!dom || !cb)
		return -EINVAL;

	mutex_lock(&dom->lock);
	vfmig_iova_for_each_in_locked(dom, p, 0,
				      vfmig_iova_user_page_start(dom)) {
		/*
		 * External (USER_PAGE, caller-owned) entries have no
		 * kernel-virtual @vaddr for the callback to read; SAVE's
		 * HOST_PAGE memcpy would dereference NULL. They are emitted
		 * separately via the external-iteration path, so skip them
		 * here.
		 */
		if (p->external)
			continue;
		ret = cb(p->slot, p->instance_key, p->iova, p->vaddr,
			 p->len, ctx);
		if (ret)
			break;
	}
	mutex_unlock(&dom->lock);
	return ret;
}

int vfmig_iova_for_each_external(struct vfmig_iova_domain *dom,
				 vfmig_iova_for_each_external_fn cb,
				 void *ctx)
{
	struct vfmig_iova_page *p;
	int ret = 0;

	if (!dom || !cb)
		return -EINVAL;

	mutex_lock(&dom->lock);
	vfmig_iova_for_each_from_locked(dom, p,
					vfmig_iova_user_page_start(dom)) {
		if (!p->external)
			continue;
		ret = cb(VFMIG_HUOBJ_KIND(p->instance_key),
			 VFMIG_HUOBJ_FWID(p->instance_key),
			 p->iova, p->len, ctx);
		if (ret)
			break;
	}
	mutex_unlock(&dom->lock);
	return ret;
}

/* Caller holds @dom->lock. */
static struct vfmig_iova_kobj *
vfmig_iova_kobj_find_locked(struct vfmig_iova_domain *dom, u8 kind, u32 key,
			    bool replayed)
{
	struct vfmig_iova_kobj *k;

	list_for_each_entry(k, &dom->kobjs, node)
		if (k->kind == kind && k->key == key && k->replayed == replayed)
			return k;
	return NULL;
}

/* Caller holds @dom->lock. */
static int vfmig_iova_kobj_add_locked(struct vfmig_iova_domain *dom, u8 kind,
				      u32 key, u32 id, bool replayed)
{
	struct vfmig_iova_kobj *k;

	if (dom->n_kobjs >= VFMIG_IOVA_MAX_KOBJS)
		return -ENOSPC;
	k = kzalloc(sizeof(*k), GFP_KERNEL);
	if (!k)
		return -ENOMEM;
	k->kind = kind;
	k->key = key;
	k->id = id;
	k->replayed = replayed;
	list_add_tail(&k->node, &dom->kobjs);
	dom->n_kobjs++;
	return 0;
}

int vfmig_iova_kobj_set(struct vfmig_iova_domain *dom, u8 kind, u32 key,
			u32 id)
{
	struct vfmig_iova_kobj *k;
	int err = 0;

	if (!dom || !kind || !id)
		return -EINVAL;

	mutex_lock(&dom->lock);
	k = vfmig_iova_kobj_find_locked(dom, kind, key, false);
	if (k)
		k->id = id;
	else
		err = vfmig_iova_kobj_add_locked(dom, kind, key, id, false);
	mutex_unlock(&dom->lock);
	return err;
}

void vfmig_iova_kobj_clear(struct vfmig_iova_domain *dom, u8 kind, u32 key,
			   u32 id)
{
	struct vfmig_iova_kobj *k;

	if (!dom)
		return;

	mutex_lock(&dom->lock);
	k = vfmig_iova_kobj_find_locked(dom, kind, key, false);
	if (k && k->id == id) {
		list_del(&k->node);
		dom->n_kobjs--;
		kfree(k);
	}
	mutex_unlock(&dom->lock);
}

int vfmig_iova_kobj_replay(struct vfmig_iova_domain *dom, u8 kind, u32 key,
			   u32 id)
{
	int err;

	if (!dom || !kind || !id)
		return -EINVAL;

	mutex_lock(&dom->lock);
	if (vfmig_iova_kobj_find_locked(dom, kind, key, true) ||
	    vfmig_iova_kobj_find_locked(dom, kind, key, false))
		err = -EEXIST;
	else
		err = vfmig_iova_kobj_add_locked(dom, kind, key, id, true);
	mutex_unlock(&dom->lock);
	return err;
}

int vfmig_iova_kobj_take(struct vfmig_iova_domain *dom, u8 kind, u32 key,
			 u32 *id)
{
	struct vfmig_iova_kobj *k;
	int err = -ENOENT;

	if (!dom || !id)
		return -EINVAL;

	mutex_lock(&dom->lock);
	k = vfmig_iova_kobj_find_locked(dom, kind, key, true);
	if (k) {
		*id = k->id;
		list_del(&k->node);
		dom->n_kobjs--;
		kfree(k);
		err = 0;
	}
	mutex_unlock(&dom->lock);
	return err;
}

int vfmig_iova_kobj_for_each(struct vfmig_iova_domain *dom,
			     vfmig_iova_kobj_fn cb, void *ctx)
{
	struct vfmig_iova_kobj *k;
	int ret = 0;

	if (!dom || !cb)
		return -EINVAL;

	mutex_lock(&dom->lock);
	list_for_each_entry(k, &dom->kobjs, node) {
		if (k->replayed)
			continue;
		ret = cb(k->kind, k->key, k->id, ctx);
		if (ret)
			break;
	}
	mutex_unlock(&dom->lock);
	return ret;
}
