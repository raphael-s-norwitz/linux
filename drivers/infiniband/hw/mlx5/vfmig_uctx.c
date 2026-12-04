// SPDX-License-Identifier: GPL-2.0 OR Linux-OpenIB
/*
 * VFMIG (CRIU SR-IOV migration) per-ucontext vendor verbs for mlx5_ib.
 *
 * These run on the uverbs fd (per-process) and snapshot/restore the
 * minimum kernel-side state needed to reconstitute a process's UAR
 * mmap()s after the ucontext is recreated on a destination VHCA whose
 * firmware state was imported via LOAD_VHCA_STATE.
 *
 *   QUERY_UCONTEXT   snapshot bfregi->sys_pages[], bfregi->count[], and
 *                    meta into userspace.
 */

#include <rdma/uverbs_ioctl.h>
#include <rdma/uverbs_std_types.h>
#include <rdma/uverbs_types.h>
#include <rdma/mlx5_user_ioctl_cmds.h>
#include <rdma/mlx5_user_ioctl_verbs.h>
#include <linux/mlx5/driver.h>

#include "mlx5_ib.h"
#include "qp.h"

#define UVERBS_MODULE_NAME mlx5_ib
#include <rdma/uverbs_named_ioctl.h>

/* The meta fields both QUERY_UCONTEXT and QUERY_DYN_UARS report. */
static void vfmig_fill_uctx_meta_common(struct mlx5_ib_ucontext *c,
					struct mlx5_ib_vfmig_ucontext_meta *meta)
{
	struct mlx5_ib_dev *dev = to_mdev(c->ibucontext.device);

	meta->lib_caps    = c->lib_caps;
	meta->lib_uar_4k  = c->bfregi.lib_uar_4k ? 1 : 0;
	meta->lib_uar_dyn = c->bfregi.lib_uar_dyn ? 1 : 0;
	meta->cqe_version = c->cqe_version;
	meta->devx_uid    = c->devx_uid;
	if (MLX5_CAP_GEN(dev->mdev, log_max_transport_domain)) {
		meta->tdn    = c->tdn;
		meta->td_uid = c->td_uid;
		meta->flags |= MLX5_IB_VFMIG_UCTX_META_F_TDN;
	}
}

static int UVERBS_HANDLER(MLX5_IB_METHOD_VFMIG_QUERY_UCONTEXT)(struct uverbs_attr_bundle *attrs)
{
	struct mlx5_ib_vfmig_ucontext_meta meta = {};
	struct mlx5_bfreg_info *bfregi;
	struct mlx5_ib_ucontext *c;
	bool want_uar_table;
	bool want_count;
	size_t want_len;
	size_t arr_len;
	int err = 0;

	c = to_mucontext(ib_uverbs_get_ucontext(attrs));
	if (IS_ERR(c))
		return PTR_ERR(c);

	mlx5_ib_dbg(to_mdev(c->ibucontext.device),
		    "VFMIG_QUERY_UCONTEXT: total_bfregs=%u num_sys_pages=%u num_static=%u\n",
		    c->bfregi.total_num_bfregs, c->bfregi.num_sys_pages,
		    c->bfregi.num_static_sys_pages);

	bfregi = &c->bfregi;

	/*
	 * lib_uar_dyn=true bypasses bfregi->sys_pages[] / count[] entirely
	 * (UARs are MLX5_IB_OBJECT_UAR uobjects with their own table). v0
	 * of the restore path doesn't cover that mode, so reject the QUERY
	 * here too -- mirror the alloc-path reject in mlx5_ib_alloc_ucontext.
	 */
	if (bfregi->lib_uar_dyn)
		return -EOPNOTSUPP;

	want_uar_table = uverbs_attr_is_valid(attrs,
					      MLX5_IB_ATTR_VFMIG_QUERY_UCONTEXT_UAR_TABLE);
	want_count = uverbs_attr_is_valid(attrs,
					  MLX5_IB_ATTR_VFMIG_QUERY_UCONTEXT_BFREG_COUNT);

	mutex_lock(&bfregi->lock);

	if (want_uar_table) {
		want_len = (size_t)bfregi->num_sys_pages *
			   sizeof(*bfregi->sys_pages);
		arr_len = uverbs_attr_get_len(attrs,
					      MLX5_IB_ATTR_VFMIG_QUERY_UCONTEXT_UAR_TABLE);
		if (arr_len != want_len) {
			err = -EINVAL;
			goto out;
		}
		err = uverbs_copy_to(attrs,
				     MLX5_IB_ATTR_VFMIG_QUERY_UCONTEXT_UAR_TABLE,
			bfregi->sys_pages, want_len);
		if (err)
			goto out;
	}

	if (want_count) {
		want_len = (size_t)bfregi->total_num_bfregs *
			   sizeof(*bfregi->count);
		arr_len = uverbs_attr_get_len(attrs,
					      MLX5_IB_ATTR_VFMIG_QUERY_UCONTEXT_BFREG_COUNT);
		if (arr_len != want_len) {
			err = -EINVAL;
			goto out;
		}
		err = uverbs_copy_to(attrs,
				     MLX5_IB_ATTR_VFMIG_QUERY_UCONTEXT_BFREG_COUNT,
			bfregi->count, want_len);
		if (err)
			goto out;
	}

	meta.num_static_sys_pages   = bfregi->num_static_sys_pages;
	meta.num_sys_pages          = bfregi->num_sys_pages;
	meta.num_dyn_bfregs         = bfregi->num_dyn_bfregs;
	meta.num_low_latency_bfregs = bfregi->num_low_latency_bfregs;
	meta.total_num_bfregs       = bfregi->total_num_bfregs;
	/*
	 * devx_uid is the source ucontext's FW owner-id, exposed across the
	 * SAVE/LOAD seam as image-only metadata / diagnostics (0 = non-DEVX).
	 * RESTORE_UCONTEXT logs a mismatch and continues rather than
	 * rejecting (the restore path opens the dest ucontext without DEVX,
	 * so dest.devx_uid is 0 by construction).
	 */
	vfmig_fill_uctx_meta_common(c, &meta);

	err = uverbs_copy_to(attrs,
			     MLX5_IB_ATTR_VFMIG_QUERY_UCONTEXT_META,
		&meta, sizeof(meta));

out:
	mutex_unlock(&bfregi->lock);
	return err;
}

DECLARE_UVERBS_NAMED_METHOD(
	MLX5_IB_METHOD_VFMIG_QUERY_UCONTEXT,
	UVERBS_ATTR_PTR_OUT(MLX5_IB_ATTR_VFMIG_QUERY_UCONTEXT_UAR_TABLE,
			    UVERBS_ATTR_MIN_SIZE(0),
			    UA_OPTIONAL),
	UVERBS_ATTR_PTR_OUT(MLX5_IB_ATTR_VFMIG_QUERY_UCONTEXT_BFREG_COUNT,
			    UVERBS_ATTR_MIN_SIZE(0),
			    UA_OPTIONAL),
	UVERBS_ATTR_PTR_OUT(MLX5_IB_ATTR_VFMIG_QUERY_UCONTEXT_META,
			    UVERBS_ATTR_TYPE(struct mlx5_ib_vfmig_ucontext_meta),
			    UA_MANDATORY));

static int UVERBS_HANDLER(MLX5_IB_METHOD_VFMIG_RESTORE_UCONTEXT)(struct uverbs_attr_bundle *attrs)
{
	struct mlx5_ib_vfmig_ucontext_meta meta;
	struct mlx5_bfreg_info *bfregi;
	struct mlx5_ib_ucontext *c;
	const u32 *uar_table;
	const u32 *bfreg_count;
	struct mlx5_ib_dev *dev;
	size_t want_uar_len;
	size_t want_count_len;
	size_t arr_len;
	bool have_count;
	size_t i;
	int err;
	u16 cnt_attr = MLX5_IB_ATTR_VFMIG_RESTORE_UCONTEXT_BFREG_COUNT;

	c = to_mucontext(ib_uverbs_get_ucontext(attrs));
	if (IS_ERR(c))
		return PTR_ERR(c);

	dev = to_mdev(c->ibucontext.device);
	bfregi = &c->bfregi;

	if (bfregi->lib_uar_dyn)
		return -EOPNOTSUPP;

	/*
	 * Precondition #1: ucontext must be in restore-pending state, i.e.
	 * opened with MLX5_IB_ALLOC_UCTX_VFMIG_RESTORE so allocate_uars()
	 * left sys_pages[] sentinel-filled. Without it, sys_pages[] holds
	 * live FW UAR ids from real ALLOC_UAR commands and overwriting them
	 * would leak the allocations. Cleared below, so a second RESTORE
	 * on the same ucontext fails here.
	 */
	if (!c->vfmig_restore_pending) {
		mlx5_ib_dbg(dev,
			    "VFMIG_RESTORE_UCONTEXT: not in restore-pending state (missing MLX5_IB_ALLOC_UCTX_VFMIG_RESTORE on open, or RESTORE already applied)\n");
		return -EINVAL;
	}

	err = uverbs_copy_from(&meta, attrs,
			       MLX5_IB_ATTR_VFMIG_RESTORE_UCONTEXT_META);
	if (err)
		return err;

	/*
	 * Precondition #2: strict bitwise equality on every UAR-shape-
	 * defining field. v0 targets a homogeneous fleet (same kernel, same
	 * libmlx5, same FW caps); any drift means the snapshot came from a
	 * structurally different ucontext and a verbatim UAR-id replay would
	 * land at the wrong bfregi indices.
	 *
	 * devx_uid is intentionally NOT in this strict-equality bag -- see
	 * the log-and-continue handling below.
	 */
	if (meta.num_static_sys_pages   != bfregi->num_static_sys_pages   ||
	    meta.num_sys_pages          != bfregi->num_sys_pages          ||
	    meta.num_dyn_bfregs         != bfregi->num_dyn_bfregs         ||
	    meta.num_low_latency_bfregs != bfregi->num_low_latency_bfregs ||
	    meta.total_num_bfregs       != bfregi->total_num_bfregs       ||
	    meta.lib_caps               != c->lib_caps                    ||
	    meta.lib_uar_4k             != (bfregi->lib_uar_4k ? 1 : 0)   ||
	    meta.lib_uar_dyn            != (bfregi->lib_uar_dyn ? 1 : 0)  ||
	    meta.cqe_version            != c->cqe_version) {
		mlx5_ib_dbg(dev,
			    "VFMIG_RESTORE_UCONTEXT: META mismatch (snapshot vs dst)\n");
		return -EINVAL;
	}

	/*
	 * Precondition #3b: devx_uid mismatch is LOG-AND-CONTINUE, not a
	 * hard reject. The default libmlx5 ucontext auto-allocates a fresh
	 * DEVX uid on every ibv_open_device, so source.devx_uid !=
	 * dest.devx_uid by construction for the v0 critical path -- rejecting
	 * it would reject the common case. The DEALLOC_PD "unknown PDN"
	 * failure is mitigated by the mlx5_ib_dealloc_pd vfmig_restored gate
	 * (independent of devx_uid match), cross-uid QP/CQ/MR destroys honor
	 * uid, and the standard-verbs data path (HW doorbells/CQEs) is
	 * uid-blind. DEVX-direct manipulation of restored objects remains out
	 * of scope for v0.
	 */
	if (meta.devx_uid != c->devx_uid)
		mlx5_ib_dbg(dev,
			    "VFMIG_RESTORE_UCONTEXT: devx_uid mismatch tolerated: snapshot=%u dest=%u\n",
			    (unsigned int)meta.devx_uid, c->devx_uid);

	want_uar_len = (size_t)bfregi->num_sys_pages *
		       sizeof(*bfregi->sys_pages);
	arr_len = uverbs_attr_get_len(attrs,
				      MLX5_IB_ATTR_VFMIG_RESTORE_UCONTEXT_UAR_TABLE);
	if (arr_len != want_uar_len) {
		mlx5_ib_dbg(dev,
			    "VFMIG_RESTORE_UCONTEXT: UAR_TABLE length %zu != expected %zu\n",
			    arr_len, want_uar_len);
		return -EINVAL;
	}
	uar_table = uverbs_attr_get_alloced_ptr(attrs,
						MLX5_IB_ATTR_VFMIG_RESTORE_UCONTEXT_UAR_TABLE);
	if (IS_ERR(uar_table))
		return PTR_ERR(uar_table);

	/*
	 * Precondition #3: static slots must all be valid FW UAR ids.
	 * Dynamic slots [num_static..num_sys_pages) MAY be INVALID (unclaimed
	 * on the source) -- those replay through uar_mmap()'s lazy-alloc.
	 */
	for (i = 0; i < bfregi->num_static_sys_pages; i++) {
		if (uar_table[i] == MLX5_IB_INVALID_UAR_INDEX) {
			mlx5_ib_dbg(dev,
				    "VFMIG_RESTORE_UCONTEXT: static slot %zu is INVALID in snapshot\n",
				    i);
			return -EINVAL;
		}
	}

	have_count = uverbs_attr_is_valid(attrs, cnt_attr);
	if (have_count) {
		want_count_len = (size_t)bfregi->total_num_bfregs *
				 sizeof(*bfregi->count);
		arr_len = uverbs_attr_get_len(attrs, cnt_attr);
		if (arr_len != want_count_len) {
			mlx5_ib_dbg(dev,
				    "VFMIG_RESTORE_UCONTEXT: BFREG_COUNT length %zu != expected %zu\n",
				    arr_len, want_count_len);
			return -EINVAL;
		}
		bfreg_count = uverbs_attr_get_alloced_ptr(attrs, cnt_attr);
		if (IS_ERR(bfreg_count))
			return PTR_ERR(bfreg_count);

		/*
		 * Precondition #4: v0 only restores "no live QPs / no claimed
		 * dyn UARs" snapshots. Non-zero count means the source had
		 * refs we don't yet rebuild. The wire shape is locked; a
		 * future MR/QP-restore step relaxes this without an ABI bump.
		 */
		for (i = 0; i < bfregi->total_num_bfregs; i++) {
			if (bfreg_count[i] != 0) {
				mlx5_ib_dbg(dev,
					    "VFMIG_RESTORE_UCONTEXT: BFREG_COUNT[%zu]=%u, v0 requires all-zero\n",
					    i, bfreg_count[i]);
				return -EINVAL;
			}
		}
	}

	/*
	 * All preconditions held. Apply under bfregi->lock; the lock also
	 * serializes against uar_mmap()'s lazy-alloc so a concurrent mmap
	 * cannot observe a half-seeded sys_pages[]. count[] is already zero
	 * from allocate_uars()'s kcalloc and v0 enforces all-zero on the
	 * wire, so there is nothing to copy for it yet.
	 */
	mutex_lock(&bfregi->lock);
	memcpy(bfregi->sys_pages, uar_table, want_uar_len);
	c->vfmig_restore_pending = false;
	mutex_unlock(&bfregi->lock);

	mlx5_ib_dbg(dev,
		    "VFMIG_RESTORE_UCONTEXT: seeded %u sys_pages, cleared restore-pending\n",
		    bfregi->num_sys_pages);
	return 0;
}

DECLARE_UVERBS_NAMED_METHOD(
	MLX5_IB_METHOD_VFMIG_RESTORE_UCONTEXT,
	UVERBS_ATTR_PTR_IN(MLX5_IB_ATTR_VFMIG_RESTORE_UCONTEXT_UAR_TABLE,
			   UVERBS_ATTR_MIN_SIZE(0),
			   UA_MANDATORY,
			   UA_ALLOC_AND_COPY),
	UVERBS_ATTR_PTR_IN(MLX5_IB_ATTR_VFMIG_RESTORE_UCONTEXT_BFREG_COUNT,
			   UVERBS_ATTR_MIN_SIZE(0),
			   UA_OPTIONAL,
			   UA_ALLOC_AND_COPY),
	UVERBS_ATTR_PTR_IN(MLX5_IB_ATTR_VFMIG_RESTORE_UCONTEXT_META,
			   UVERBS_ATTR_TYPE(struct mlx5_ib_vfmig_ucontext_meta),
			   UA_MANDATORY));

/*
 * QUERY_DYN_UARS: snapshot every outstanding MLX5_IB_OBJECT_UAR uobject
 * in this (lib_uar_dyn) ucontext. Two-pass: pass 1 (no RECORDS) reports
 * COUNT; pass 2 fills a COUNT-sized RECORDS array. We walk
 * ufile->uobjects (the per-fd committed-uobject list, the only place with
 * a well-defined iteration order) under ufile->uobjects_lock, filter by
 * object id, and copy {handle, uar_index, mmap_offset, alloc_type}.
 */
static int UVERBS_HANDLER(MLX5_IB_METHOD_VFMIG_QUERY_DYN_UARS)(struct uverbs_attr_bundle *attrs)
{
	struct mlx5_ib_vfmig_dyn_uar_record *records = NULL;
	struct mlx5_ib_ucontext *c;
	struct ib_uverbs_file *ufile;
	struct ib_uobject *uobj;
	struct mlx5_ib_dev *dev;
	bool want_records;
	size_t want_len;
	size_t arr_len;
	u32 nrecords;
	u32 count;
	int err;
	u16 rec_attr = MLX5_IB_ATTR_VFMIG_QUERY_DYN_UARS_RECORDS;

	c = to_mucontext(ib_uverbs_get_ucontext(attrs));
	if (IS_ERR(c))
		return PTR_ERR(c);

	dev = to_mdev(c->ibucontext.device);
	ufile = attrs->ufile;

	if (!c->bfregi.lib_uar_dyn) {
		mlx5_ib_dbg(dev,
			    "VFMIG_QUERY_DYN_UARS: ucontext is not lib_uar_dyn=true; use VFMIG_QUERY_UCONTEXT\n");
		return -EINVAL;
	}

	want_records = uverbs_attr_is_valid(attrs, rec_attr);
	if (want_records) {
		records = uverbs_zalloc(attrs,
					uverbs_attr_get_len(attrs, rec_attr));
		if (IS_ERR(records))
			return PTR_ERR(records);
	}

	count = 0;
	spin_lock_irq(&ufile->uobjects_lock);
	list_for_each_entry(uobj, &ufile->uobjects, list) {
		struct mlx5_user_mmap_entry *entry;

		if (uobj_get_object_id(uobj) != MLX5_IB_OBJECT_UAR)
			continue;
		entry = uobj->object;
		if (!entry)
			continue;

		if (!want_records) {
			count++;
			continue;
		}

		/*
		 * Bail out cleanly if RECORDS is shorter than what we would
		 * emit (also cross-checked against the final count below).
		 */
		nrecords = uverbs_attr_get_len(attrs, rec_attr) /
			sizeof(*records);
		if (count >= nrecords) {
			spin_unlock_irq(&ufile->uobjects_lock);
			return -EINVAL;
		}

		records[count].handle = uobj->id;
		records[count].uar_index = entry->page_idx;
		/*
		 * Emit the libmlx5-wire-format mmap_offset (what UAR_OBJ_ALLOC
		 * reports and userspace mmap()s), so captured values round-trip
		 * byte-for-byte and are directly usable with mmap() after
		 * restore.
		 */
		records[count].mmap_offset = mlx5_entry_to_mmap_offset(entry);
		switch (entry->mmap_flag) {
		case MLX5_IB_MMAP_TYPE_UAR_WC:
			records[count].alloc_type =
				MLX5_IB_UAPI_UAR_ALLOC_TYPE_BF;
			break;
		case MLX5_IB_MMAP_TYPE_UAR_NC:
			records[count].alloc_type =
				MLX5_IB_UAPI_UAR_ALLOC_TYPE_NC;
			break;
		default:
			/*
			 * MLX5_IB_OBJECT_UAR uobjects only ever carry
			 * UAR_WC / UAR_NC mmap_flags; anything else is a bug.
			 */
			spin_unlock_irq(&ufile->uobjects_lock);
			mlx5_ib_dbg(dev,
				    "VFMIG_QUERY_DYN_UARS: unexpected mmap_flag=%u on UAR handle=%u\n",
				    entry->mmap_flag, uobj->id);
			return -EIO;
		}
		count++;
	}
	spin_unlock_irq(&ufile->uobjects_lock);

	if (want_records) {
		want_len = (size_t)count * sizeof(*records);
		arr_len = uverbs_attr_get_len(attrs, rec_attr);
		if (arr_len != want_len) {
			mlx5_ib_dbg(dev,
				    "VFMIG_QUERY_DYN_UARS: RECORDS length %zu != expected %zu (count=%u)\n",
				    arr_len, want_len, count);
			return -EINVAL;
		}
		err = uverbs_copy_to(attrs, rec_attr, records, want_len);
		if (err)
			return err;
	}

	err = uverbs_copy_to(attrs, MLX5_IB_ATTR_VFMIG_QUERY_DYN_UARS_COUNT,
			     &count, sizeof(count));
	if (err)
		return err;

	if (uverbs_attr_is_valid(attrs, MLX5_IB_ATTR_VFMIG_QUERY_DYN_UARS_META)) {
		struct mlx5_ib_vfmig_ucontext_meta meta = {};

		vfmig_fill_uctx_meta_common(c, &meta);
		err = uverbs_copy_to(attrs,
				     MLX5_IB_ATTR_VFMIG_QUERY_DYN_UARS_META,
				     &meta, sizeof(meta));
		if (err)
			return err;
	}

	mlx5_ib_dbg(dev, "VFMIG_QUERY_DYN_UARS: %s pass, %u dyn UAR(s)\n",
		    want_records ? "snapshot" : "sizing", count);
	return 0;
}

DECLARE_UVERBS_NAMED_METHOD(
	MLX5_IB_METHOD_VFMIG_QUERY_DYN_UARS,
	UVERBS_ATTR_PTR_OUT(MLX5_IB_ATTR_VFMIG_QUERY_DYN_UARS_RECORDS,
			    UVERBS_ATTR_MIN_SIZE(0),
			    UA_OPTIONAL),
	UVERBS_ATTR_PTR_OUT(MLX5_IB_ATTR_VFMIG_QUERY_DYN_UARS_COUNT,
			    UVERBS_ATTR_TYPE(__u32),
			    UA_MANDATORY),
	UVERBS_ATTR_PTR_OUT(MLX5_IB_ATTR_VFMIG_QUERY_DYN_UARS_META,
			    UVERBS_ATTR_TYPE(struct mlx5_ib_vfmig_ucontext_meta),
			    UA_OPTIONAL));

/*
 * Single-record dyn-UAR restore worker. Allocates and pins the
 * MLX5_IB_OBJECT_UAR uobject at @rec->handle, then attaches an
 * mlx5_user_mmap_entry whose start_pgoff matches @rec->mmap_offset.
 *
 * Failure modes:
 *   - rdma_alloc_begin_uobject_at_handle() returning -EBUSY: handle
 *     already in use by something else in this ucontext (concurrent
 *     UAR_OBJ_ALLOC, or duplicate handle in the snapshot). Surface as
 *     -EBUSY; the snapshot is malformed and the caller should fail.
 *   - restore_uar_entry() returning -EBUSY: mmap pgoff already in use
 *     (range collision with another mmap_entry in this ucontext). v0
 *     does not attempt to relocate.
 *
 * On error before commit: rdma_alloc_abort_uobject() drops the pinned
 * idr slot and the rdmacg charge. After commit, the uobject is owned
 * by the ufile and will be torn down on ucontext close.
 */
static int vfmig_restore_one_dyn_uar(struct uverbs_attr_bundle *attrs,
				     struct mlx5_ib_ucontext *c,
				     const struct mlx5_ib_vfmig_dyn_uar_record *rec)
{
	struct mlx5_ib_dev *dev = to_mdev(c->ibucontext.device);
	struct mlx5_user_mmap_entry *entry;
	struct ib_uobject *uobj;
	u32 mmap_pgoff;
	int err;

	if (rec->alloc_type != MLX5_IB_UAPI_UAR_ALLOC_TYPE_BF &&
	    rec->alloc_type != MLX5_IB_UAPI_UAR_ALLOC_TYPE_NC) {
		mlx5_ib_dbg(dev,
			    "VFMIG_RESTORE_DYN_UARS: unsupported alloc_type=%u for handle=%u\n",
			    rec->alloc_type, rec->handle);
		return -EINVAL;
	}

	if (rec->mmap_offset & ~PAGE_MASK) {
		mlx5_ib_dbg(dev,
			    "VFMIG_RESTORE_DYN_UARS: unaligned mmap_offset=0x%llx for handle=%u\n",
			    (unsigned long long)rec->mmap_offset, rec->handle);
		return -EINVAL;
	}
	/*
	 * QUERY_DYN_UARS emits the libmlx5-wire-format mmap_offset (what
	 * userspace mmap()s); rdma_user_mmap_entry_insert_exact() needs
	 * the rdma_user_mmap_entry start_pgoff. Run the inverse codec.
	 */
	mmap_pgoff = mlx5_mmap_offset_to_pgoff(rec->mmap_offset);
	if (mmap_pgoff == U32_MAX) {
		mlx5_ib_dbg(dev,
			    "VFMIG_RESTORE_DYN_UARS: out-of-range mmap_offset=0x%llx for handle=%u\n",
			    (unsigned long long)rec->mmap_offset, rec->handle);
		return -EINVAL;
	}

	uobj = rdma_alloc_begin_uobject_at_handle(attrs,
						  MLX5_IB_OBJECT_UAR,
						  rec->handle);
	if (IS_ERR(uobj)) {
		err = PTR_ERR(uobj);
		mlx5_ib_dbg(dev,
			    "VFMIG_RESTORE_DYN_UARS: alloc_at_handle(%u) failed: %d\n",
			    rec->handle, err);
		return err;
	}

	entry = restore_uar_entry(c, rec->alloc_type, rec->uar_index,
				  mmap_pgoff);
	if (IS_ERR(entry)) {
		err = PTR_ERR(entry);
		mlx5_ib_dbg(dev,
			    "VFMIG_RESTORE_DYN_UARS: restore_uar_entry(handle=%u uar=%u pgoff=%u) failed: %d\n",
			    rec->handle, rec->uar_index, mmap_pgoff, err);
		/*
		 * No HW object yet (mmap_entry not inserted, no
		 * mlx5_cmd_uar_alloc was issued -- restore path skips it).
		 */
		rdma_alloc_abort_uobject(uobj, attrs, /* hw_obj_valid */ false);
		return err;
	}

	uobj->object = entry;
	rdma_alloc_commit_uobject(uobj, attrs);

	mlx5_ib_dbg(dev,
		    "VFMIG_RESTORE_DYN_UARS: restored handle=%u uar=%u pgoff=%u alloc_type=%u\n",
		    rec->handle, rec->uar_index, mmap_pgoff, rec->alloc_type);
	return 0;
}

/*
 * RESTORE_DYN_UARS -- replay a QUERY_DYN_UARS snapshot onto a destination
 * lib_uar_dyn=true ucontext, recreating each MLX5_IB_OBJECT_UAR uobject at
 * its source handle/offset. Single-shot: consumes vfmig_restore_pending.
 */
static int UVERBS_HANDLER(MLX5_IB_METHOD_VFMIG_RESTORE_DYN_UARS)(struct uverbs_attr_bundle *attrs)
{
	const struct mlx5_ib_vfmig_dyn_uar_record *records;
	struct mlx5_ib_ucontext *c;
	struct mlx5_ib_dev *dev;
	size_t arr_len;
	u32 nrecords;
	u32 i;
	int err;
	u16 rec_attr = MLX5_IB_ATTR_VFMIG_RESTORE_DYN_UARS_RECORDS;

	c = to_mucontext(ib_uverbs_get_ucontext(attrs));
	if (IS_ERR(c))
		return PTR_ERR(c);

	dev = to_mdev(c->ibucontext.device);

	/*
	 * Mirrors the precondition set in RESTORE_UCONTEXT:
	 *  - vfmig_restore_pending must be set (ucontext was opened with
	 *    MLX5_IB_ALLOC_UCTX_VFMIG_RESTORE; this is the single-shot
	 *    flag that prevents repeated restores from double-creating
	 *    uobjects);
	 *  - lib_uar_dyn must be true (a static-UAR ucontext uses
	 *    RESTORE_UCONTEXT instead).
	 */
	if (!c->vfmig_restore_pending) {
		mlx5_ib_dbg(dev,
			    "VFMIG_RESTORE_DYN_UARS: ucontext not in restore-pending state\n");
		return -EINVAL;
	}
	if (!c->bfregi.lib_uar_dyn) {
		mlx5_ib_dbg(dev,
			    "VFMIG_RESTORE_DYN_UARS: ucontext is not lib_uar_dyn=true; use VFMIG_RESTORE_UCONTEXT\n");
		return -EINVAL;
	}

	arr_len = uverbs_attr_get_len(attrs, rec_attr);
	if (!arr_len || arr_len % sizeof(*records)) {
		mlx5_ib_dbg(dev,
			    "VFMIG_RESTORE_DYN_UARS: bad RECORDS length %zu (record size %zu)\n",
			    arr_len, sizeof(*records));
		return -EINVAL;
	}
	nrecords = arr_len / sizeof(*records);

	records = uverbs_attr_get_alloced_ptr(attrs, rec_attr);
	if (IS_ERR(records))
		return PTR_ERR(records);

	/*
	 * Bail-on-first-error semantics. We could attempt to roll back
	 * already-committed uobjects on a partial failure, but in
	 * practice a partial RESTORE_DYN_UARS failure means the
	 * destination ucontext is unusable for the migrated workload --
	 * the userspace caller will close the fd and start over. We log
	 * loudly so the leftover uobjects (which will be torn down on
	 * fd close anyway) are easy to diagnose.
	 */
	for (i = 0; i < nrecords; i++) {
		err = vfmig_restore_one_dyn_uar(attrs, c, &records[i]);
		if (err) {
			mlx5_ib_dbg(dev,
				    "VFMIG_RESTORE_DYN_UARS: failed at record %u/%u: %d (close ucontext to retry)\n",
				    i, nrecords, err);
			return err;
		}
	}

	c->vfmig_restore_pending = false;
	mlx5_ib_dbg(dev,
		    "VFMIG_RESTORE_DYN_UARS: restored %u dyn UAR(s), cleared restore-pending\n",
		    nrecords);
	return 0;
}

DECLARE_UVERBS_NAMED_METHOD(
	MLX5_IB_METHOD_VFMIG_RESTORE_DYN_UARS,
	UVERBS_ATTR_PTR_IN(MLX5_IB_ATTR_VFMIG_RESTORE_DYN_UARS_RECORDS,
			   UVERBS_ATTR_MIN_SIZE(0),
			   UA_MANDATORY,
			   UA_ALLOC_AND_COPY));

/*
 * MLX5_IB_METHOD_VFMIG_QUERY_PD -- emit, for the PD resolved through
 * UVERBS_OBJECT_PD on the calling fd's ufile, the bytes a CRIU plugin
 * needs to drive UVERBS_METHOD_RESTORE_PD on the destination side.
 *
 * Two-part output:
 *   RESP_BLOB  struct mlx5_ib_restore_pd_req, byte-equal to what
 *              RESTORE_PD's UHW consumes. The handler leaves
 *              req.reserved / req.reserved2 zero so the restore path's
 *              "must be 0" checks pass round-trip.
 *   RESP_UID   mpd->uid, the source PD's owning FW uid. Dump-side
 *              cross-check only -- RESTORE_PD takes uid from the
 *              adopted ucontext's devx_uid, not from this value.
 *
 * A PD has no umem and no source userspace VAs, and the IDR lookup came
 * through a user ufile by construction, so there is no kernel-mode
 * rejection; mpd->pdn is the 24-bit FW resource id, non-zero for any
 * live PD. The IDR lookup grabs UVERBS_ACCESS_READ on the PD uobject
 * for the duration of the call, so a concurrent DEALLOC_PD on the same
 * fd cannot race.
 */
static int UVERBS_HANDLER(MLX5_IB_METHOD_VFMIG_QUERY_PD)(struct uverbs_attr_bundle *attrs)
{
	struct ib_pd *ibpd = uverbs_attr_get_obj(attrs,
		MLX5_IB_ATTR_VFMIG_QUERY_PD_HANDLE);
	struct mlx5_ib_restore_pd_req blob = {};
	struct mlx5_ib_pd *mpd;
	u32 uid;
	int err;

	if (IS_ERR(ibpd))
		return PTR_ERR(ibpd);

	mpd = to_mpd(ibpd);
	blob.pdn = mpd->pdn;
	uid = mpd->uid;

	err = uverbs_copy_to(attrs, MLX5_IB_ATTR_VFMIG_QUERY_PD_RESP_BLOB,
			     &blob, sizeof(blob));
	if (err)
		return err;
	return uverbs_copy_to(attrs, MLX5_IB_ATTR_VFMIG_QUERY_PD_RESP_UID,
			      &uid, sizeof(uid));
}

DECLARE_UVERBS_NAMED_METHOD(
	MLX5_IB_METHOD_VFMIG_QUERY_PD,
	UVERBS_ATTR_IDR(MLX5_IB_ATTR_VFMIG_QUERY_PD_HANDLE,
			UVERBS_OBJECT_PD,
			UVERBS_ACCESS_READ,
			UA_MANDATORY),
	UVERBS_ATTR_PTR_OUT(MLX5_IB_ATTR_VFMIG_QUERY_PD_RESP_BLOB,
			    UVERBS_ATTR_TYPE(struct mlx5_ib_restore_pd_req),
			    UA_MANDATORY),
	UVERBS_ATTR_PTR_OUT(MLX5_IB_ATTR_VFMIG_QUERY_PD_RESP_UID,
			    UVERBS_ATTR_TYPE(u32),
			    UA_MANDATORY));

/*
 * MLX5_IB_METHOD_VFMIG_QUERY_CQ -- emit, for the CQ resolved through
 * UVERBS_OBJECT_CQ on the calling fd's ufile, the bytes a CRIU plugin
 * needs to drive UVERBS_METHOD_RESTORE_CQ on the destination side.
 *
 * Four-part output:
 *   RESP_BLOB         struct mlx5_ib_restore_cq_req, byte-equal to
 *                     what RESTORE_CQ's UHW will consume. The handler
 *                     leaves req.reserved / req.reserved2 zero so the
 *                     restore path's "must be 0" checks pass round-trip.
 *   RESP_CQE          ibcq->cqe, the ring-size-minus-one in verbs
 *                     convention. Goes into UVERBS_ATTR_RESTORE_CQ_CQE.
 *   RESP_COMP_VECTOR  mcq->mcq.vector, the source's comp_vector index.
 *   RESP_FLAGS        cq->create_flags (the IB_UVERBS_CQ_FLAGS_* bits
 *                     the source-side CREATE_CQ recorded).
 *
 * Precondition: the CQ must be a user-mode CQ. Kernel-mode CQs
 * (mcq->buf.umem == NULL, mcq->db.u.pgdir != NULL) reject with -ENXIO --
 * there are no source userspace VAs to emit.
 *
 * The IDR lookup for HANDLE goes through the calling fd's ufile and
 * grabs UVERBS_ACCESS_READ on the CQ uobject for the duration of the
 * call, so a concurrent DESTROY_CQ on the same fd cannot race.
 */
static int UVERBS_HANDLER(MLX5_IB_METHOD_VFMIG_QUERY_CQ)(struct uverbs_attr_bundle *attrs)
{
	struct ib_cq *ibcq = uverbs_attr_get_obj(attrs,
		MLX5_IB_ATTR_VFMIG_QUERY_CQ_HANDLE);
	struct mlx5_ib_restore_cq_req blob = {};
	struct mlx5_ib_cq *mcq;
	u32 cqe;
	u32 comp_vector;
	u32 flags;
	int err;

	if (IS_ERR(ibcq))
		return PTR_ERR(ibcq);

	mcq = to_mcq(ibcq);

	/*
	 * Reject kernel-mode CQs: no source userspace state to emit.
	 * mcq->buf.umem is NULL iff the CQ took the create_cq_kernel path;
	 * mlx5_ib_db_user_virt returns 0 iff db->u is the pgdir (kernel)
	 * branch of the union.
	 */
	if (!mcq->buf.umem || mlx5_ib_db_user_virt(&mcq->db) == 0)
		return -ENXIO;

	/*
	 * Fields that round-trip into mlx5_ib_restore_cq_req: cqn is the
	 * 24-bit FW resource id; cqe_size (64 or 128) is what RESTORE_CQ
	 * gates on; buf_addr is the source CQE-ring userspace VA set by
	 * ib_umem_get at create time; db_addr is the page-aligned doorbell
	 * user-virt mlx5_ib_db_map_user dedup-keyed on (the in-page offset
	 * survives via FW cqc.dbr_addr).
	 */
	blob.cqn = mcq->mcq.cqn;
	blob.cqe_size = mcq->cqe_size;
	blob.buf_addr = mcq->buf.umem->address;
	blob.db_addr = mlx5_ib_db_user_virt(&mcq->db);

	cqe = ibcq->cqe;
	comp_vector = mcq->mcq.vector;
	/*
	 * This kernel has no mlx5_ib_cq.create_flags; the raw IB create
	 * flags are folded into mcq->private_flags. Reconstruct the subset
	 * RESTORE_CQ consumes. Only TIMESTAMP_COMPLETION is a software bit
	 * held here; IGNORE_OVERRUN lives in the FW cqc and is inherited by
	 * the adopted cqn across LOAD, so it need not round-trip.
	 */
	flags = 0;
	if (mcq->private_flags & MLX5_IB_CQ_PR_TIMESTAMP_COMPLETION)
		flags |= IB_UVERBS_CQ_FLAGS_TIMESTAMP_COMPLETION;

	err = uverbs_copy_to(attrs, MLX5_IB_ATTR_VFMIG_QUERY_CQ_RESP_BLOB,
			     &blob, sizeof(blob));
	if (err)
		return err;
	err = uverbs_copy_to(attrs, MLX5_IB_ATTR_VFMIG_QUERY_CQ_RESP_CQE,
			     &cqe, sizeof(cqe));
	if (err)
		return err;
	err = uverbs_copy_to(attrs,
			     MLX5_IB_ATTR_VFMIG_QUERY_CQ_RESP_COMP_VECTOR,
			     &comp_vector, sizeof(comp_vector));
	if (err)
		return err;
	return uverbs_copy_to(attrs, MLX5_IB_ATTR_VFMIG_QUERY_CQ_RESP_FLAGS,
			      &flags, sizeof(flags));
}

DECLARE_UVERBS_NAMED_METHOD(
	MLX5_IB_METHOD_VFMIG_QUERY_CQ,
	UVERBS_ATTR_IDR(MLX5_IB_ATTR_VFMIG_QUERY_CQ_HANDLE,
			UVERBS_OBJECT_CQ,
			UVERBS_ACCESS_READ,
			UA_MANDATORY),
	UVERBS_ATTR_PTR_OUT(MLX5_IB_ATTR_VFMIG_QUERY_CQ_RESP_BLOB,
			    UVERBS_ATTR_TYPE(struct mlx5_ib_restore_cq_req),
			    UA_MANDATORY),
	UVERBS_ATTR_PTR_OUT(MLX5_IB_ATTR_VFMIG_QUERY_CQ_RESP_CQE,
			    UVERBS_ATTR_TYPE(u32),
			    UA_MANDATORY),
	UVERBS_ATTR_PTR_OUT(MLX5_IB_ATTR_VFMIG_QUERY_CQ_RESP_COMP_VECTOR,
			    UVERBS_ATTR_TYPE(u32),
			    UA_MANDATORY),
	UVERBS_ATTR_PTR_OUT(MLX5_IB_ATTR_VFMIG_QUERY_CQ_RESP_FLAGS,
			    UVERBS_ATTR_TYPE(u32),
			    UA_MANDATORY));

/*
 * MLX5_IB_METHOD_VFMIG_QUERY_QP -- emit, for the user QP resolved through
 * UVERBS_OBJECT_QP on the calling fd's ufile, the bytes a CRIU plugin
 * needs to drive UVERBS_METHOD_RESTORE_QP on the destination side.
 *
 * Three RESP_* outs, only the QP state with no standard / NLDEV surface
 * (cap / qp_type / qp_state come from the standard query_qp verb + NLDEV):
 *   RESP_BLOB          struct mlx5_ib_restore_qp_req (64 bytes), byte-
 *                      equal to what RESTORE_QP's UHW consumes. uidx /
 *                      bfreg_index / ece_options are emitted as sentinels
 *                      (0 / MLX5_IB_INVALID_BFREG / 0); the corresponding
 *                      QPC fields round-trip across LOAD_VHCA_STATE and
 *                      RESTORE_QP validates-and-discards them.
 *   RESP_USER_HANDLE   ibqp->uobject->user_handle, the userspace tag
 *                      ib_uverbs_create_qp recorded at create.
 *   RESP_CREATE_FLAGS  mqp->flags (the IB_QP_CREATE_* mask at create).
 *
 * Two optional outs, read from one firmware QUERY_QP issued only when
 * either is asked for:
 *   RESP_SQ_PSN        struct mlx5_ib_vfmig_qp_sq_psn, next_send_psn and
 *                      last_acked_psn from the live QPC, so a dump can wait
 *                      until everything the QP sent has been acknowledged.
 *   RESP_SQ_STATE      struct mlx5_ib_vfmig_qp_sq_state, the other
 *                      requester fields of the same QPC.
 *
 * Only RC/UD user QPs are supported, matching mlx5_ib_restore_qp's v0
 * type set. UC's mlx5_ib representation also lives in trans_qp but
 * RESTORE_QP rejects it; raw_packet, XRC, GSI, DCT and DCI have no
 * trans_qp.base to emit. All reject with -EOPNOTSUPP. Kernel-mode
 * QPs (no umem) reject with -ENXIO. The IDR lookup grabs
 * UVERBS_ACCESS_READ on the QP for the call, so a concurrent DESTROY_QP
 * on the same fd cannot race.
 */
static int UVERBS_HANDLER(MLX5_IB_METHOD_VFMIG_QUERY_QP)(struct uverbs_attr_bundle *attrs)
{
	struct ib_qp *ibqp = uverbs_attr_get_obj(attrs,
		MLX5_IB_ATTR_VFMIG_QUERY_QP_HANDLE);
	struct mlx5_ib_restore_qp_req blob = {};
	struct mlx5_ib_qp_base *base;
	struct mlx5_ib_qp *mqp;
	bool want_psn, want_state;
	u64 user_handle;
	u32 create_flags;
	int err;

	if (IS_ERR(ibqp))
		return PTR_ERR(ibqp);

	/*
	 * v0 type gate: RC + UD only, matching RESTORE_QP. UC's mlx5_ib
	 * representation also lives in mlx5_ib_qp.trans_qp, but RESTORE_QP
	 * rejects it, so emitting it here would only produce an
	 * unrestorable image. Other types have no trans_qp.base to emit.
	 */
	switch (ibqp->qp_type) {
	case IB_QPT_RC:
	case IB_QPT_UD:
		break;
	default:
		return -EOPNOTSUPP;
	}

	mqp = to_mqp(ibqp);
	base = &mqp->trans_qp.base;

	/*
	 * Reject kernel-mode QPs: no source userspace state to emit.
	 * base->ubuffer.umem is NULL iff the QP took the create_kernel_qp
	 * path; mlx5_ib_db_user_virt returns 0 iff db->u is the pgdir
	 * (kernel) branch of the union.
	 */
	if (!base->ubuffer.umem || mlx5_ib_db_user_virt(&mqp->db) == 0)
		return -ENXIO;
	if (!ibqp->uobject)
		return -ENXIO;

	blob.buf_addr = base->ubuffer.umem->address;
	blob.db_addr = mlx5_ib_db_user_virt(&mqp->db);
	blob.sq_buf_addr = 0;
	blob.qpn = base->mqp.qpn;
	blob.sq_wqe_count = mqp->sq.wqe_cnt;
	blob.rq_wqe_count = mqp->rq.wqe_cnt;
	blob.rq_wqe_shift = mqp->rq.wqe_shift;
	blob.flags = mqp->flags_en;
	blob.uidx = 0;
	blob.bfreg_index = MLX5_IB_INVALID_BFREG;
	blob.ece_options = 0;

	user_handle = ib_qp_user_handle(ibqp);
	create_flags = mqp->flags;

	err = uverbs_copy_to(attrs, MLX5_IB_ATTR_VFMIG_QUERY_QP_RESP_BLOB,
			     &blob, sizeof(blob));
	if (err)
		return err;
	err = uverbs_copy_to(attrs,
			     MLX5_IB_ATTR_VFMIG_QUERY_QP_RESP_USER_HANDLE,
			     &user_handle, sizeof(user_handle));
	if (err)
		return err;
	err = uverbs_copy_to(attrs,
			     MLX5_IB_ATTR_VFMIG_QUERY_QP_RESP_CREATE_FLAGS,
			     &create_flags, sizeof(create_flags));
	if (err)
		return err;

	want_psn = uverbs_attr_is_valid(attrs,
					MLX5_IB_ATTR_VFMIG_QUERY_QP_RESP_SQ_PSN);
	want_state = uverbs_attr_is_valid(attrs,
					  MLX5_IB_ATTR_VFMIG_QUERY_QP_RESP_SQ_STATE);
	if (want_psn || want_state) {
		int outlen = MLX5_ST_SZ_BYTES(query_qp_out);
		struct mlx5_ib_vfmig_qp_sq_state state = {};
		struct mlx5_ib_vfmig_qp_sq_psn psn;
		void *qpc;
		u32 *out;

		out = kzalloc(outlen, GFP_KERNEL);
		if (!out)
			return -ENOMEM;
		err = mlx5_core_qp_query(to_mdev(ibqp->device), &base->mqp, out,
					 outlen, false);
		if (!err) {
			qpc = MLX5_ADDR_OF(query_qp_out, out, qpc);
			psn.next_send_psn = MLX5_GET(qpc, qpc, next_send_psn);
			psn.last_acked_psn = MLX5_GET(qpc, qpc, last_acked_psn);
			state.ssn = MLX5_GET(qpc, qpc, ssn);
			state.hw_sq_wqebb_counter =
				MLX5_GET(qpc, qpc, hw_sq_wqebb_counter);
			state.sw_sq_wqebb_counter =
				MLX5_GET(qpc, qpc, sw_sq_wqebb_counter);
			state.retry_count = MLX5_GET(qpc, qpc, retry_count);
			state.cur_retry_count = MLX5_GET(qpc, qpc, cur_retry_count);
			state.rnr_retry = MLX5_GET(qpc, qpc, rnr_retry);
			state.cur_rnr_retry = MLX5_GET(qpc, qpc, cur_rnr_retry);
		}
		kfree(out);
		if (err)
			return err;
		if (want_psn) {
			err = uverbs_copy_to(attrs,
					     MLX5_IB_ATTR_VFMIG_QUERY_QP_RESP_SQ_PSN,
					     &psn, sizeof(psn));
			if (err)
				return err;
		}
		if (want_state)
			err = uverbs_copy_to(attrs,
					     MLX5_IB_ATTR_VFMIG_QUERY_QP_RESP_SQ_STATE,
					     &state, sizeof(state));
	}
	return err;
}

DECLARE_UVERBS_NAMED_METHOD(
	MLX5_IB_METHOD_VFMIG_QUERY_QP,
	UVERBS_ATTR_IDR(MLX5_IB_ATTR_VFMIG_QUERY_QP_HANDLE,
			UVERBS_OBJECT_QP,
			UVERBS_ACCESS_READ,
			UA_MANDATORY),
	UVERBS_ATTR_PTR_OUT(MLX5_IB_ATTR_VFMIG_QUERY_QP_RESP_BLOB,
			    UVERBS_ATTR_TYPE(struct mlx5_ib_restore_qp_req),
			    UA_MANDATORY),
	UVERBS_ATTR_PTR_OUT(MLX5_IB_ATTR_VFMIG_QUERY_QP_RESP_USER_HANDLE,
			    UVERBS_ATTR_TYPE(u64),
			    UA_MANDATORY),
	UVERBS_ATTR_PTR_OUT(MLX5_IB_ATTR_VFMIG_QUERY_QP_RESP_CREATE_FLAGS,
			    UVERBS_ATTR_TYPE(u32),
			    UA_MANDATORY),
	UVERBS_ATTR_PTR_OUT(MLX5_IB_ATTR_VFMIG_QUERY_QP_RESP_SQ_PSN,
			    UVERBS_ATTR_TYPE(struct mlx5_ib_vfmig_qp_sq_psn),
			    UA_OPTIONAL),
	UVERBS_ATTR_PTR_OUT(MLX5_IB_ATTR_VFMIG_QUERY_QP_RESP_SQ_STATE,
			    UVERBS_ATTR_TYPE(struct mlx5_ib_vfmig_qp_sq_state),
			    UA_OPTIONAL));

/*
 * MLX5_IB_METHOD_VFMIG_QUERY_SRQ -- emit, for the basic user SRQ resolved
 * through UVERBS_OBJECT_SRQ on the calling fd's ufile, the restore blob and
 * user_handle. The SRQ's firmware context is on netlink
 * (RDMA_NLDEV_CMD_RES_SRQ_GET_RAW). The IDR lookup holds
 * UVERBS_ACCESS_READ on the SRQ for the call.
 */
static int UVERBS_HANDLER(MLX5_IB_METHOD_VFMIG_QUERY_SRQ)(struct uverbs_attr_bundle *attrs)
{
	struct ib_srq *ibsrq = uverbs_attr_get_obj(attrs,
		MLX5_IB_ATTR_VFMIG_QUERY_SRQ_HANDLE);
	struct mlx5_ib_restore_srq_req blob = {};
	struct mlx5_ib_srq *srq;
	u64 user_handle;
	int err;

	if (IS_ERR(ibsrq))
		return PTR_ERR(ibsrq);
	if (ibsrq->srq_type != IB_SRQT_BASIC)
		return -EOPNOTSUPP;

	srq = to_msrq(ibsrq);
	if (!srq->umem || mlx5_ib_db_user_virt(&srq->db) == 0 ||
	    !ibsrq->uobject)
		return -ENXIO;

	blob.buf_addr = srq->umem->address;
	blob.db_addr = mlx5_ib_db_user_virt(&srq->db);
	blob.srqn = srq->msrq.srqn;
	blob.wqe_shift = srq->msrq.wqe_shift;
	blob.max_wr = srq->msrq.max;
	blob.max_gs = srq->msrq.max_gs;
	blob.flags = srq->wq_sig ? MLX5_SRQ_FLAG_SIGNATURE : 0;
	user_handle = ib_srq_user_handle(ibsrq);

	err = uverbs_copy_to(attrs, MLX5_IB_ATTR_VFMIG_QUERY_SRQ_RESP_BLOB,
			     &blob, sizeof(blob));
	if (err)
		return err;
	return uverbs_copy_to(attrs,
			      MLX5_IB_ATTR_VFMIG_QUERY_SRQ_RESP_USER_HANDLE,
			      &user_handle, sizeof(user_handle));
}

DECLARE_UVERBS_NAMED_METHOD(
	MLX5_IB_METHOD_VFMIG_QUERY_SRQ,
	UVERBS_ATTR_IDR(MLX5_IB_ATTR_VFMIG_QUERY_SRQ_HANDLE,
			UVERBS_OBJECT_SRQ,
			UVERBS_ACCESS_READ,
			UA_MANDATORY),
	UVERBS_ATTR_PTR_OUT(MLX5_IB_ATTR_VFMIG_QUERY_SRQ_RESP_BLOB,
			    UVERBS_ATTR_TYPE(struct mlx5_ib_restore_srq_req),
			    UA_MANDATORY),
	UVERBS_ATTR_PTR_OUT(MLX5_IB_ATTR_VFMIG_QUERY_SRQ_RESP_USER_HANDLE,
			    UVERBS_ATTR_TYPE(u64),
			    UA_MANDATORY));

DECLARE_UVERBS_GLOBAL_METHODS(
	MLX5_IB_OBJECT_VFMIG,
	&UVERBS_METHOD(MLX5_IB_METHOD_VFMIG_QUERY_UCONTEXT),
	&UVERBS_METHOD(MLX5_IB_METHOD_VFMIG_RESTORE_UCONTEXT),
	&UVERBS_METHOD(MLX5_IB_METHOD_VFMIG_QUERY_DYN_UARS),
	&UVERBS_METHOD(MLX5_IB_METHOD_VFMIG_RESTORE_DYN_UARS),
	&UVERBS_METHOD(MLX5_IB_METHOD_VFMIG_QUERY_PD),
	&UVERBS_METHOD(MLX5_IB_METHOD_VFMIG_QUERY_CQ),
	&UVERBS_METHOD(MLX5_IB_METHOD_VFMIG_QUERY_QP),
	&UVERBS_METHOD(MLX5_IB_METHOD_VFMIG_QUERY_SRQ));

const struct uapi_definition mlx5_ib_vfmig_defs[] = {
	UAPI_DEF_CHAIN_OBJ_TREE_NAMED(MLX5_IB_OBJECT_VFMIG),
	{},
};
