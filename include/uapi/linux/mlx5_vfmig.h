/* SPDX-License-Identifier: GPL-2.0 WITH Linux-syscall-note */
/*
 * Copyright (c) 2026 NVIDIA CORPORATION & AFFILIATES. All rights reserved.
 *
 * UAPI for mlx5 host-driven VF migration / CRIU restore.
 *
 * One char device per mlx5_core PF, exposed as /dev/mlx5_vfmig/<bdf>,
 * lets the host PF introspect and migrate the firmware state of its
 * SR-IOV VFs without going through a guest VM. This header grows one
 * command at a time as the kernel side lands each piece of
 * functionality; it currently covers only PF-side introspection.
 *
 * All commands address a VF by its @vf_id, the SR-IOV VF index in
 * 0..num_vfs-1 (i.e. the virtfn<vf_id> under the PF).
 */

#ifndef _UAPI_LINUX_MLX5_VFMIG_H
#define _UAPI_LINUX_MLX5_VFMIG_H

#include <linux/types.h>
#include <linux/ioctl.h>

#define MLX5_VFMIG_IOC_MAGIC	0xB5

/*
 * MLX5_VFMIG_IOC_MARK_RESTORED:
 *   Latch VF @vf_id as having had its firmware state restored. A later
 *   mlx5_core probe of that VF consumes the bit to skip re-init of state
 *   that was loaded out of band. Returns 0 on success, -EINVAL if @vf_id
 *   is out of range or @flags carries unknown bits, -EALREADY if the bit
 *   was already set and no @flags were requested.
 *
 *   @flags:
 *     MLX5_VFMIG_MARK_RESTORED_DEFER_RESUME -- snapshot-ordering restore
 *       mirror: the next probe applies LOAD_VHCA_STATE but leaves the
 *       VHCA parked (STOP) instead of resuming it, so CRIU can bring the
 *       datapath live with an explicit MLX5_VFMIG_IOC_RESUME_VHCA at
 *       RESUME_DEVICES_LATE, once every MR/ring VMA has been restored.
 *       Honored even when the restored bit is already set (e.g. installed
 *       by the LOAD ioctl's close()), in which case the call is a no-op
 *       success rather than -EALREADY.
 */
#define MLX5_VFMIG_MARK_RESTORED_DEFER_RESUME	(1u << 0)
#define MLX5_VFMIG_MARK_RESTORED_FLAG_ALL \
	(MLX5_VFMIG_MARK_RESTORED_DEFER_RESUME)

struct mlx5_vfmig_mark_restored {
	__u32 vf_id;	/* in */
	__u32 flags;	/* in: subset of MLX5_VFMIG_MARK_RESTORED_FLAG_* */
};

#define MLX5_VFMIG_IOC_MARK_RESTORED \
	_IOW(MLX5_VFMIG_IOC_MAGIC, 0x01, struct mlx5_vfmig_mark_restored)

/*
 * MLX5_VFMIG_IOC_GET_VHCA_ID:
 *   PF-side query of the VF's vhca_id via QUERY_HCA_CAP(other_function=1).
 *   Lets userspace confirm the PF can address the VF without binding any
 *   driver to it. Returns 0 on success, -EINVAL if @vf_id is out of range
 *   or @reserved is non-zero.
 */
struct mlx5_vfmig_get_vhca_id {
	__u32 vf_id;	/* in  */
	__u16 vhca_id;	/* out */
	__u16 reserved;
};

#define MLX5_VFMIG_IOC_GET_VHCA_ID \
	_IOWR(MLX5_VFMIG_IOC_MAGIC, 0x02, struct mlx5_vfmig_get_vhca_id)

/*
 * MLX5_VFMIG_IOC_QUERY_VF:
 *   Diagnostic snapshot of one VF on the owning PF: its live vhca_id
 *   (queried via QUERY_HCA_CAP(other_function=1)), the "restored" bit
 *   latched on the PF, the "tracked" state, the orchestrator-stamped
 *   @vf_uuid (if any), and the total number of VFs provisioned.
 *   Userspace iterates @vf_id 0..num_vfs-1 to enumerate. Returns 0 on
 *   success, or -ERANGE if @vf_id >= num_vfs (with @num_vfs still filled
 *   in so callers can size their iteration; @vhca_id / @restored /
 *   @tracked / @vf_uuid / @iova_bits are zeroed).
 *
 *   Output fields:
 *     vhca_id:   live VHCA identifier.
 *     restored:  1 if MARK_RESTORED was issued (or a LOAD blob staged)
 *                for this VF, i.e. its next probe should skip INIT_HCA.
 *     tracked:   1 if MLX5_VFMIG_IOC_SET_TRACKED{enable=1} attached a
 *                per-VF deterministic IOVA domain to this VF (see that
 *                command). Cleared on SR-IOV teardown (sriov_numvfs=0).
 *     vf_uuid:   16-byte orchestrator-stamped per-VF identity tag set
 *                via MLX5_VFMIG_IOC_SET_VF_UUID. All-zeros means unset.
 *                Cleared on SR-IOV teardown (sriov_numvfs=0).
 *     vf_state:  MLX5_VFMIG_VF_STATE_* flags, read from the VF itself at
 *                the time of the call:
 *       BOUND      the VF is bound to a driver.
 *       FROM_LOAD  the VF is bound to mlx5_core and came up from
 *                  LOAD_VHCA_STATE. Unlike @restored, which is consumed
 *                  by the probe, this holds until the VF is unbound, so
 *                  it tells a restored VF apart from one probed normally
 *                  (including a restored VF unbound and bound again).
 *       CLAIMED    with FROM_LOAD: a restore-mode ucontext has been
 *                  created on the VF since it came up, so a restore
 *                  already used this LOAD. Holds until the VF is
 *                  unbound, even after that restore's process exits. A
 *                  restore should skip the LOAD on a bound VF only if
 *                  it is FROM_LOAD and not CLAIMED.
 *       UNKNOWN    a probe or remove of the VF is in progress; the other
 *                  bits are 0 and mean nothing. Query again later.
 *                A kernel without this field reports 0 for a bound VF, so
 *                check BOUND against sysfs before trusting a clear
 *                FROM_LOAD.
 *     iova_bits: with @tracked, the DMA mask bits the VF's IOVA window
 *                was reserved under (SET_TRACKED's @iova_bits after
 *                defaulting); 0 if untracked. A kernel without this
 *                field reports 0 for a tracked VF; its window is then
 *                MLX5_VFMIG_IOVA_BITS_DEFAULT.
 *
 *   ABI note: this struct grew to add @vf_uuid + @reserved_out. The
 *   encoded ioctl number changes with the struct size (sizeof in the
 *   _IOWR macro), so old userspace built against the smaller struct gets
 *   -ENOTTY from a new kernel rather than a partial read.
 */
struct mlx5_vfmig_query_vf {
	__u32 vf_id;		/* in  */
	__u32 num_vfs;		/* out: total VFs provisioned on this PF */
	__u16 vhca_id;		/* out */
	__u8  restored;		/* out: 1 if MARK_RESTORED was issued */
	__u8  tracked;		/* out: 1 if a vfmig IOVA domain is attached */
	__u8  vf_uuid[16];	/* out: orchestrator-stamped UUID,
				 *      all-zeros if unset
				 */
	__u8  vf_state;		/* out: MLX5_VFMIG_VF_STATE_* */
	__u8  iova_bits;	/* out: tracked window bits, 0 if untracked */
	__u8  reserved_out[6];	/* out: zeroed */
};

#define MLX5_VFMIG_VF_STATE_BOUND	(1u << 0)
#define MLX5_VFMIG_VF_STATE_FROM_LOAD	(1u << 1)
#define MLX5_VFMIG_VF_STATE_UNKNOWN	(1u << 2)
#define MLX5_VFMIG_VF_STATE_CLAIMED	(1u << 3)

#define MLX5_VFMIG_IOC_QUERY_VF \
	_IOWR(MLX5_VFMIG_IOC_MAGIC, 0x03, struct mlx5_vfmig_query_vf)

/*
 * MLX5_VFMIG_IOC_ENABLE_MIGRATABLE:
 *   Set the per-VF cmd_hca_cap_2.migratable bit, the firmware gate for
 *   SUSPEND/SAVE/LOAD/RESUME. This MUST be called while the VF is
 *   unbound (no driver attached): firmware accepts the modify-cap on a
 *   VHCA in pre-ENABLE_HCA state but rejects it on one mlx5_core has
 *   already probed.
 *
 *   Idempotent: returns 0 with no firmware traffic if the bit is
 *   already set. Returns -EOPNOTSUPP if the PF firmware does not
 *   advertise migration / vhca_resource_manager, -EINVAL if @vf_id is
 *   out of range or @reserved is non-zero. The bit is intentionally
 *   left set across mlx5_core probes.
 */
struct mlx5_vfmig_enable_migratable {
	__u32 vf_id;	/* in */
	__u32 reserved;
};

#define MLX5_VFMIG_IOC_ENABLE_MIGRATABLE \
	_IOW(MLX5_VFMIG_IOC_MAGIC, 0x06, struct mlx5_vfmig_enable_migratable)

/*
 * MLX5_VFMIG_IOC_SET_TRACKED:
 *   Toggle "vfmig owns this VF's address space" for VF @vf_id. With
 *   @enable=1 the driver allocates an unmanaged paging iommu_domain and
 *   attaches it to the VF in place of its default DMA domain, staking out
 *   a deterministic per-VF IOVA window; @enable=0 detaches and frees it,
 *   restoring the default DMA domain. QUERY_VF reports the resulting
 *   state in @tracked.
 *
 *   This is the foundation for reproducing, on a restore host, the exact
 *   IOVAs a SAVE captured inside the firmware blob. The deterministic
 *   allocator and the SAVE/LOAD page replay that populate the domain land
 *   in later kernels; on its own this command only creates/destroys the
 *   domain.
 *
 *   The VF MUST be unbound (no driver attached) -- both because a bound
 *   driver's DMA mappings live in the domain being replaced, and because
 *   while our unmanaged domain is attached the VF has no working
 *   dma_alloc_coherent() until the allocator routing lands. Enable it
 *   before binding the workload; the state is cleared on SR-IOV teardown
 *   (sriov_numvfs=0) and PF unload.
 *
 *   @iova_bits selects the VF's IOVA window on enable: the VF's DMA mask
 *   is set to @iova_bits bits and the window is the top half of what
 *   that mask reaches, [2^(iova_bits-1), 2^iova_bits). A non-zero
 *   value must be in [MLX5_VFMIG_IOVA_BITS_MIN,
 *   MLX5_VFMIG_IOVA_BITS_DEFAULT] (34: [8 GiB, 16 GiB) is the smallest
 *   window the kernel's fixed slots fit in). 0 asks for no particular
 *   window: MLX5_VFMIG_IOVA_BITS_DEFAULT (39: [256 GiB, 512 GiB)) on an
 *   untracked VF, the window it already has on a tracked one. Ignored
 *   on disable. QUERY_VF reports the window in @iova_bits. A SAVE
 *   replays only onto a VF tracked with the same @iova_bits.
 *
 *   /sys/class/mlx5_vfmig/mlx5_vfmig!<PF BDF>/iova_bits lists, space
 *   separated, the values whose window that PF's VFs can take once in
 *   a DMA domain: the IOMMU aperture and bus DMA limit reach the window
 *   and no PCI host-bridge window or IOMMU reserved region of the PF
 *   overlaps it. It is worked out when the PF is probed, so it can be
 *   read before SR-IOV is enabled. A VF whose IOMMU group defaults to
 *   identity (iommu=pt) needs its group type set to DMA or DMA-FQ
 *   first. Not visible from the PF: reserved regions firmware scopes
 *   to a VF alone (an RMRR or IORT entry naming it, rare for VFs), and
 *   IOVAs still mapped in a VF's DMA domain, which an unbound VF has
 *   only if a driver leaked them. SET_TRACKED is the final word.
 *
 *   IOVAs a driver unmapped do not count: they are dropped from the
 *   VF domain's IOVA caches when the window needs their space. In a
 *   DMA-FQ (lazy) domain they first wait in the IOMMU flush queue, up
 *   to a second when the IOMMU shadows its page tables, as a virtual
 *   IOMMU in caching mode does; an enable whose window is blocked
 *   there waits for the queue to drain and tries once more, so it can
 *   take a second or so longer.
 *
 *   Idempotent: a toggle to the state the VF is already in is a no-op
 *   (returns 0, no iommu traffic), as long as an enable with a non-zero
 *   @iova_bits asks for the window the VF already has.
 *
 *   Errors:
 *     -EFAULT     copy_from_user.
 *     -EINVAL     @vf_id out of range, @enable > 1, @flags non-zero, or
 *                 @iova_bits out of range.
 *     -ENODEV     the VF pci_dev could not be found.
 *     -EBUSY      the VF is bound to a driver (must be unbound first), or
 *                 is already tracked with a different non-zero
 *                 @iova_bits (untrack it first).
 *     -EOPNOTSUPP the VF is not in a managed DMA-IOMMU domain or is not
 *                 DMA-coherent, or its IOMMU aperture or bus DMA limit
 *                 does not reach the top of the window.
 *     -EIO        the VF cannot take the @iova_bits DMA mask the
 *                 reservation needs.
 *     -ENOSPC     the window could not be reserved: a platform
 *                 reservation, such as a PCI host-bridge window, is
 *                 inside it.
 *     -ERANGE     the window was reserved somewhere else; it is released.
 */
#define MLX5_VFMIG_IOVA_BITS_DEFAULT	39
#define MLX5_VFMIG_IOVA_BITS_MIN	34

struct mlx5_vfmig_set_tracked {
	__u32 vf_id;		/* in  */
	__u32 enable;		/* in: 0 = untrack, 1 = track */
	__u32 flags;		/* in: reserved, must be 0 */
	__u32 iova_bits;	/* in: window DMA mask bits, 0 = any */
};

#define MLX5_VFMIG_IOC_SET_TRACKED \
	_IOW(MLX5_VFMIG_IOC_MAGIC, 0x07, struct mlx5_vfmig_set_tracked)

/*
 * Direction selector for SUSPEND_VHCA / RESUME_VHCA @flags. The firmware
 * migration FSM has a RUNNING <-> RUNNING_P2P <-> STOP ladder driven by
 * per-direction SUSPEND/RESUME:
 *   RUNNING       both directions live
 *   RUNNING_P2P   responder answers peers; initiator quiesced
 *   STOP          fully parked
 *
 * @flags picks which direction(s) an ioctl drives:
 *   0 (== INITIATOR | RESPONDER)  the full fused ladder in one call
 *   INITIATOR                     SUSPEND: RUNNING->P2P;  RESUME: P2P->RUNNING
 *   RESPONDER                     SUSPEND: P2P->STOP;     RESUME: STOP->P2P
 *
 * A directional request out of order for the current state (e.g.
 * SUSPEND(RESPONDER) while still RUNNING) is rejected with -EINVAL; a
 * request already satisfied is a no-op (returns 0, no firmware traffic).
 */
#define MLX5_VFMIG_DIR_FLAG_INITIATOR	(1u << 0)
#define MLX5_VFMIG_DIR_FLAG_RESPONDER	(1u << 1)
#define MLX5_VFMIG_DIR_FLAG_ALL \
	(MLX5_VFMIG_DIR_FLAG_INITIATOR | MLX5_VFMIG_DIR_FLAG_RESPONDER)

/*
 * MLX5_VFMIG_IOC_SUSPEND_VHCA:
 *   Quiesce VF @vf_id's datapath toward STOP (PF-issued SUSPEND_VHCA on
 *   the VF's vhca_id, other_function=1) so no peer RDMA and no VF self-DMA
 *   lands mid-migration. With @flags == 0 this issues SUSPEND(INITIATOR)
 *   then SUSPEND(RESPONDER), walking RUNNING -> RUNNING_P2P -> STOP in one
 *   call; @flags may instead select a single ladder step (see
 *   MLX5_VFMIG_DIR_FLAG_*). The VF may be bound or unbound but must be
 *   migration-enabled (see ENABLE_MIGRATABLE).
 *
 *   Idempotent: returns 0 with no firmware traffic if the requested depth
 *   is already reached. On a partial failure the reached depth is latched
 *   (truthfully) and the error returned; recover with RESUME_VHCA.
 *
 *   Returns 0 on success; -EINVAL if @vf_id is out of range, @flags has
 *   unknown bits or is out of order for the current state, or @reserved is
 *   non-zero; -EOPNOTSUPP if the VF is not migration-enabled; or a negative
 *   firmware error if a SUSPEND step fails.
 */
struct mlx5_vfmig_suspend_vhca {
	__u32 vf_id;		/* in  */
	__u32 flags;		/* in: 0 or a subset of MLX5_VFMIG_DIR_FLAG_* */
	__u32 reserved[2];
};

#define MLX5_VFMIG_IOC_SUSPEND_VHCA \
	_IOW(MLX5_VFMIG_IOC_MAGIC, 0x13, struct mlx5_vfmig_suspend_vhca)

/*
 * MLX5_VFMIG_IOC_RESUME_VHCA:
 *   Un-quiesce VF @vf_id's datapath, the inverse of SUSPEND_VHCA. With
 *   @flags == 0 this issues RESUME(RESPONDER) then RESUME(INITIATOR),
 *   walking STOP -> RUNNING_P2P -> RUNNING in one call; @flags may instead
 *   select a single ladder step (see MLX5_VFMIG_DIR_FLAG_*). Use it on the
 *   source to recover a VF after an aborted migration.
 *
 *   Idempotent: returns 0 with no firmware traffic if the requested depth
 *   is already reached. On a partial failure the reached depth is latched
 *   (truthfully) and the error returned.
 *
 *   Returns 0 on success; -EINVAL if @vf_id is out of range, @flags has
 *   unknown bits or is out of order for the current state, or @reserved is
 *   non-zero; or a negative firmware error if a RESUME step fails.
 */
struct mlx5_vfmig_resume_vhca {
	__u32 vf_id;		/* in  */
	__u32 flags;		/* in: 0 or a subset of MLX5_VFMIG_DIR_FLAG_* */
	__u32 reserved[2];
};

#define MLX5_VFMIG_IOC_RESUME_VHCA \
	_IOW(MLX5_VFMIG_IOC_MAGIC, 0x14, struct mlx5_vfmig_resume_vhca)

/*
 * MLX5_VFMIG_IOC_RX_FENCE:
 *   Raise or lift a RoCE RX fence on VF @vf_id: a table that drops every
 *   packet, made the root of the VF's RDMA_RX steering, so no RoCE packet
 *   reaches its QPs. Raising returns the fence's @table_id and @group_id;
 *   lifting takes them back.
 *
 *   The fence is firmware state, and the kernel keeps no record of it
 *   beyond holding mlx5_core's own RDMA_RX steering off the root while it
 *   is up: SAVE_VHCA_STATE carries it, a VF LOADed from that state comes
 *   up fenced, and the handles from the raise lift it there too.
 *
 *   A restored VF comes up with its steering held off either way, since
 *   the kernel cannot tell a fenced source from an unfenced one. Lift it
 *   with MLX5_VFMIG_RX_FENCE_F_NO_TABLE when there is no fence table to
 *   take down, which releases only the steering.
 *
 *   MLX5_VFMIG_RX_FENCE_F_ETH_SUSPEND on RAISE also suspends the VF's
 *   mlx5e once the fence is up: mlx5e destroys every firmware object it
 *   owns, so SAVE_VHCA_STATE does not carry them, but keeps its netdev
 *   registered, so the netdev's addresses and RoCE GIDs stay as they
 *   are. If mlx5e is not bound to the VF, there is nothing to suspend and
 *   the flag is cleared in the returned @flags. On LIFT, the flag resumes
 *   mlx5e before the fence comes down; resuming an mlx5e that is not
 *   suspended does nothing. If the resume fails, the fence stays up and
 *   the LIFT can be retried, with or without the flag.
 *
 *   MLX5_VFMIG_RX_FENCE_F_IB_RELEASE, RAISE only, also has the VF's
 *   mlx5_ib destroy its idle cached mkeys and its UMR QP and CQ, once no
 *   UMR is in flight, so SAVE_VHCA_STATE does not carry them. mlx5_ib
 *   creates them again on its next MR operation, so nothing is undone on
 *   LIFT. If mlx5_ib is not bound, or holds an ODP or dma-buf MR, nothing
 *   is released and the flag is cleared in the returned @flags.
 *
 *   The VF must be bound to mlx5_core and RUNNING.
 *
 *   Returns 0 on success; -EINVAL if @vf_id is out of range, @op or
 *   @flags is unknown, or @reserved is non-zero; -ENODEV if the VF is not
 *   bound; -EBUSY if it is suspended; or a negative firmware or mlx5e
 *   error. A RAISE that fails leaves neither the fence nor the suspend
 *   behind.
 */
#define MLX5_VFMIG_RX_FENCE_LIFT	0
#define MLX5_VFMIG_RX_FENCE_RAISE	1

#define MLX5_VFMIG_RX_FENCE_F_NO_TABLE	(1u << 0)	/* LIFT only */
#define MLX5_VFMIG_RX_FENCE_F_ETH_SUSPEND (1u << 1)
#define MLX5_VFMIG_RX_FENCE_F_IB_RELEASE (1u << 2)	/* RAISE only */

struct mlx5_vfmig_rx_fence {
	__u32 vf_id;		/* in  */
	__u32 op;		/* in: MLX5_VFMIG_RX_FENCE_* */
	__u32 table_id;		/* out on RAISE, in on LIFT */
	__u32 group_id;		/* out on RAISE, in on LIFT */
	__u32 flags;		/* in: MLX5_VFMIG_RX_FENCE_F_*; out on RAISE */
	__u32 reserved;
};

#define MLX5_VFMIG_IOC_RX_FENCE \
	_IOWR(MLX5_VFMIG_IOC_MAGIC, 0x15, struct mlx5_vfmig_rx_fence)

/*
 * KEEP_SUSPENDED: when SAVE self-suspended the VF (it was not already
 * parked via SUSPEND_VHCA), leave it parked on close instead of resuming
 * it, recorded as stopped so that RESUME_VHCA resumes it. Ignored when
 * the VF was pre-parked by the caller (that suspend is the caller's to
 * resume).
 */
#define MLX5_VFMIG_SAVE_FLAG_KEEP_SUSPENDED	(1u << 0)
#define MLX5_VFMIG_SAVE_FLAG_ALL \
	(MLX5_VFMIG_SAVE_FLAG_KEEP_SUSPENDED)

/*
 * MLX5_VFMIG_IOC_SAVE_VHCA_STATE:
 *   Open a read-only data session that captures VF @vf_id's current
 *   firmware state into a blob. The VF must be migration-enabled (see
 *   ENABLE_MIGRATABLE).
 *
 *   SAVE needs the VHCA quiesced to STOP. If the caller already parked it
 *   via MLX5_VFMIG_IOC_SUSPEND_VHCA, SAVE captures it as-is and leaves the
 *   resume to the caller's RESUME_VHCA. Otherwise SAVE transiently
 *   suspends the VF itself and, on close, resumes exactly the ladder steps
 *   it issued -- unless @flags carries MLX5_VFMIG_SAVE_FLAG_KEEP_SUSPENDED,
 *   in which case a self-suspended VF is left parked and its persistent
 *   SUSPEND/RESUME_VHCA datapath state becomes STOP on close, so that
 *   RESUME_VHCA resumes it. Otherwise SAVE never changes that state.
 *
 *   On the ioctl call the driver synchronously queries the VF's vhca_id,
 *   sizes the snapshot via QUERY_VHCA_MIGRATION_STATE, allocates a PD +
 *   image pages + MKEY (DMA_FROM_DEVICE), runs SAVE_VHCA_STATE to populate
 *   the pages, and returns @save_fd, an anon-inode fd. Userspace read()s
 *   the blob from it (any chunk size) until EOF. The stream begins with a
 *   16-byte FW_DATA record header (record_size, flags=0, tag=0) followed by
 *   the firmware payload, so it can later be fed verbatim into
 *   LOAD_VHCA_STATE. Closing @save_fd frees the firmware resources.
 *
 *   Returns 0 with @save_fd populated on success; -EINVAL if @vf_id is out
 *   of range or @flags / @reserved carry unknown bits; -EOPNOTSUPP if the
 *   VF is not migration-enabled; -EBUSY if a save session already exists
 *   for this vf_id; -ENODEV if the PF is gone; or a negative firmware error
 *   if a QUERY/SUSPEND/SAVE step fails.
 */
struct mlx5_vfmig_save_state {
	__u32 vf_id;	/* in  */
	__u32 flags;	/* in: 0 or MLX5_VFMIG_SAVE_FLAG_* */
	__s32 save_fd;	/* out */
	__u32 reserved;
};

#define MLX5_VFMIG_IOC_SAVE_VHCA_STATE \
	_IOWR(MLX5_VFMIG_IOC_MAGIC, 0x05, struct mlx5_vfmig_save_state)

/*
 * MLX5_VFMIG_IOC_LOAD_VHCA_STATE:
 *   Open a write-only data session that stages a previously-saved state
 *   blob for VF @vf_id. It is the inverse of SAVE_VHCA_STATE and consumes
 *   the exact byte stream SAVE produced.
 *
 *   The VF must be migration-enabled (see ENABLE_MIGRATABLE). Unlike a
 *   direct LOAD_VHCA_STATE, no VHCA suspend is required (or performed) at
 *   ioctl time: the blob is only *staged* here. The actual
 *   LOAD_VHCA_STATE runs from the VF's next mlx5_core probe, which
 *   suspends the freshly-enabled VHCA (RUNNING -> STOP), issues the load
 *   and resumes it. The VF must therefore be unbound from its driver
 *   while a blob is staged and then (re-)bound to apply it.
 *
 *   The ioctl returns @load_fd, a write-only anon-inode fd. Userspace
 *   write()s the blob to it (any chunk size; partial writes are fine).
 *   The stream is a 16-byte FW_DATA record header (record_size, flags=0,
 *   tag=0) followed by that many payload bytes; once the full payload is
 *   received the driver stages it into DMA pages + MKEY. Exactly one
 *   FW_DATA record is supported; trailing bytes are rejected. Closing
 *   @load_fd after a complete blob hands the staged pages to the VF's
 *   pending-load slot (and latches "restored"); closing it early frees
 *   everything with no lasting effect.
 *
 *   Returns 0 with @load_fd populated on success; -EINVAL if @vf_id is out
 *   of range or @flags / @reserved are non-zero; -EOPNOTSUPP if the VF is
 *   not migration-enabled; -EBUSY if a save or load session already exists
 *   for this vf_id; -ENODEV if the PF is gone. write() errors surface
 *   -EPROTO/-EINVAL for a malformed stream, and -ERANGE for a stream
 *   saved from a VF tracked with a different SET_TRACKED @iova_bits
 *   than this one. Any firmware error from the deferred LOAD_VHCA_STATE
 *   surfaces in the VF probe (dmesg), not here.
 */
struct mlx5_vfmig_load_state {
	__u32 vf_id;	/* in  */
	__u32 flags;	/* in: reserved, must be 0 */
	__s32 load_fd;	/* out */
	__u32 reserved;
};

#define MLX5_VFMIG_IOC_LOAD_VHCA_STATE \
	_IOWR(MLX5_VFMIG_IOC_MAGIC, 0x04, struct mlx5_vfmig_load_state)

/*
 * MLX5_VFMIG_IOC_SET_VF_UUID:
 *   Stamp the orchestrator's 16-byte UUID onto VF @vf_id's per-VF slot.
 *   Read back via MLX5_VFMIG_IOC_QUERY_VF on either the source or the
 *   destination host. This is the orchestrator's handle on "this VF
 *   carries this workload's identity"; it is the only identity tag CRIU's
 *   dump and restore paths consult when binding a saved-state image to a
 *   destination VF, because neither @vhca_id (per-PF allocator, unstable
 *   across SAVE/LOAD) nor @vf_id (per-PF slot, may differ source vs
 *   destination) is a workload-stable identifier.
 *
 *   The orchestrator (the SR-IOV provisioning layer) is the intended
 *   caller, on both hosts, before the workload binds the VF and before
 *   any LOAD_VHCA_STATE. CRIU never writes a UUID -- both dump and
 *   restore only READ @vf_uuid via QUERY_VF.
 *
 *   A UUID identifies at most one VF per PF, so the VF that reports it is
 *   unambiguous. Uniqueness across PFs or hosts is not enforced: the
 *   source and destination of a migration carry the same UUID.
 *
 *   Lifecycle:
 *     - Initial state on sriov_numvfs=N: all-zeros (unset).
 *     - SET_VF_UUID(vf_id, U) first call:      @vf_uuid := U.
 *     - SET_VF_UUID(vf_id, U) repeat (same U): no-op, returns 0.
 *     - SET_VF_UUID(vf_id, V), V != U, U != 0: -EBUSY, unchanged. Guards
 *         against re-tagging a slot that already carries an identity.
 *     - SET_VF_UUID(vf_id, U), U on another VF of the PF: -EEXIST,
 *         unchanged.
 *     - SET_VF_UUID(vf_id, U, F_CLEAR), slot == U: all-zeros.
 *     - sriov_numvfs=0 / PF unload:            all-zeros (torn down).
 *
 *   To hand a UUID from one VF to another on the same PF, clear it from
 *   the holder with F_CLEAR and then stamp it on the new VF. Clearing is
 *   allowed while the VF is bound to a driver; the UUID is only a tag and
 *   no VF state depends on it. Otherwise the slot is set once until
 *   sriov_numvfs=0.
 *
 *   @flags:
 *     MLX5_VFMIG_SET_VF_UUID_F_CLEAR -- compare-and-clear: @vf_uuid
 *       carries the UUID the caller expects @vf_id to hold, and the slot
 *       is zeroed only if it matches. A mismatch leaves the slot as is.
 *
 *   Errors:
 *     -EFAULT  copy_from_user.
 *     -EINVAL  @vf_id out of range, @flags has unknown bits, or @vf_uuid
 *              all-zeros (all-zeros is the "unset" sentinel and is
 *              rejected both as a write and as an expected value).
 *     -EBUSY   set: a different non-zero UUID is already set on @vf_id.
 *              F_CLEAR: @vf_id holds a different UUID.
 *     -EEXIST  set: another VF of this PF already holds @vf_uuid.
 *     -ENOENT  F_CLEAR: @vf_id holds no UUID.
 *     -ENODEV  PF is gone.
 *
 *   Kernels without F_CLEAR required @flags to be 0 and fail it -EINVAL.
 */
#define MLX5_VFMIG_SET_VF_UUID_F_CLEAR	(1u << 0)
#define MLX5_VFMIG_SET_VF_UUID_FLAG_ALL \
	(MLX5_VFMIG_SET_VF_UUID_F_CLEAR)

struct mlx5_vfmig_set_vf_uuid {
	__u32 vf_id;		/* in  */
	__u32 flags;		/* in: subset of MLX5_VFMIG_SET_VF_UUID_FLAG_* */
	__u8  vf_uuid[16];	/* in: UUID to stamp, or with F_CLEAR the
				 *     UUID expected on @vf_id; must not be
				 *     all-zeros.
				 */
};

#define MLX5_VFMIG_IOC_SET_VF_UUID \
	_IOW(MLX5_VFMIG_IOC_MAGIC, 0x12, struct mlx5_vfmig_set_vf_uuid)

/*
 * MLX5_VFMIG_IOC_RECYCLE_VF:
 *   Return a used VF @vf_id to a loadable state without changing
 *   sriov_numvfs, so it can be the destination of a later LOAD. Works on
 *   a VF that ran normally and on one that came up from a LOAD.
 *
 *   Preconditions:
 *     - The VF is not bound to any driver.
 *     - No UUID is stamped on it. Move the UUID off with
 *       SET_VF_UUID(F_CLEAR) first; recycle never clears it, so a VF
 *       still carrying a workload identity is refused.
 *     - No SAVE_VHCA_STATE or LOAD_VHCA_STATE fd is open for it.
 *
 *   Effect, in order:
 *     1. FLR the VF (pci_reset_function_locked()). If this fails nothing
 *        else is changed.
 *     2. Drop any staged LOAD and the "restored" latch, along with a
 *        MARK_RESTORED DEFER_RESUME request, and reset the VF's datapath
 *        state to RUNNING.
 *     3. If the VF is tracked, destroy its IOVA arena. Pages left in it
 *        are freed and counted in dmesg.
 *
 *   Postconditions: the VF is in the state right after SR-IOV enable.
 *   QUERY_VF reports restored=0, tracked=0 and an unset UUID. Run the
 *   usual bootstrap (SET_TRACKED, ENABLE_MIGRATABLE) before it is bound
 *   or loaded again. The migratable cap may survive the FLR; that is
 *   harmless, since ENABLE_MIGRATABLE on a VF that already has it is a
 *   no-op.
 *
 *   Errors:
 *     -EFAULT  copy_from_user.
 *     -EINVAL  @vf_id out of range or @flags non-zero.
 *     -ENODEV  the VF pci_dev is missing, or the PF is gone.
 *     -EBUSY   the VF is bound, or a SAVE/LOAD fd is open for it.
 *     -EEXIST  a UUID is stamped on the VF.
 *     other    from the FLR (e.g. -ENOTTY: no reset method), with no
 *              state changed.
 */
struct mlx5_vfmig_recycle_vf {
	__u32 vf_id;		/* in  */
	__u32 flags;		/* in: must be 0 */
};

#define MLX5_VFMIG_IOC_RECYCLE_VF \
	_IOW(MLX5_VFMIG_IOC_MAGIC, 0x16, struct mlx5_vfmig_recycle_vf)

#endif /* _UAPI_LINUX_MLX5_VFMIG_H */
