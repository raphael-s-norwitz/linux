# Restoring shared receive queues

## Summary

CRIU refuses to dump a process that holds an SRQ, and the kernel had
no way to restore one: `ib_device_ops` had `restore_cq` and
`restore_qp` but no `restore_srq`, and RESTORE_QP returned -EOPNOTSUPP
when given an SRQ handle. This note scopes a first version that
restores basic SRQs, with RC and UD QPs attached to them, on mlx5 and
then rxe.

v0 covers:

- `IB_SRQT_BASIC` on mlx5, which on ISSI 1 and later firmware is an
  RMP, and on rxe, which supports no other type.
- QPs that take their receives from such an SRQ.
- The SRQ's async events, through the event file work in
  `event_files.md`.

v0 refuses XRC SRQs (they need XRC domains restored first) and
tag-matching SRQs (XRQ).

The two drivers differ in where the SRQ's state lives. On mlx5 it is in
firmware and in user memory, and LOAD carries it, so the restore only
adopts the firmware object. On rxe it is a kernel ring and a kernel
`limit`, so the restore rebuilds them from a dump-side image, like
rxe's CQ and QP rings. mlx5 goes first. rxe shares the core ABI and
follows, and needed one fix for receives in progress.

The ABI below is a proposal for review.

## What already exists

- **Source tagging.** `mlx5_ib_create_srq()` calls
  `mlx5_vfmig_retag_user_srq()` after the firmware create. It promotes
  the IOVA entries of the SRQ's WQE buffer to
  `VFMIG_HUOBJ_KEY(VFMIG_HUOBJ_KIND_SRQ, srqn)`, so SAVE carries them
  and LOAD installs placeholders for them. The doorbell page is tagged
  through the doorbell path, as for CQs and QPs.
- **Binding.** `vfmig_iova_bind_user_object(dom, kind, id, sgt)` is
  generic over the kind. CQs and QPs reach it through thin wrappers
  (`mlx5_vfmig_bind_user_cq`, `mlx5_vfmig_bind_user_qp`) called from
  `mlx5_ib_umem_restore_cq` / `_qp` in `mem.c`.
- **QP on an SRQ.** RESTORE_QP declared an optional
  `UVERBS_ATTR_RESTORE_QP_SRQ_HANDLE` and set `qp->srq` from it, but
  the handler refused it before allocating the uobject.
- **Dependencies.** A basic SRQ's firmware context (the RMP) refers to
  its PD only. At create, mlx5 also fills in the device's internal CQ
  `devr->c0` and XRC domain `devr->xrcdn0`, but the RMP command does
  not use them. A restore therefore does not need those, nor the
  default XRC SRQs `devr->s0` / `s1` that a restored VF leaves
  uncreated.
- **Readback.** `mlx5_ib_query_srq()` (`ibv_query_srq()`) issues a
  firmware QUERY_RMP with uid 0 and returns the limit (`lwm`) as
  `srq_limit`. It works on any SRQ in `dev->srq_table`, regardless of
  which firmware uid owns the RMP.
- **Netlink.** `RDMA_NLDEV_CMD_RES_SRQ_GET` lists each SRQ's restrack
  id, type, PD, uobject handle and owner pid, but not its firmware
  number or limit. Its raw variant (`_GET_RAW`, CAP_NET_ADMIN) calls the
  driver's `fill_res_srq_entry_raw`, which mlx5 lacked.

## What a restore needs

### mlx5_ib dump query: VFMIG_QUERY_SRQ

A new method of the vfmig object, modelled on VFMIG_QUERY_CQ. Its HANDLE
is an `UVERBS_OBJECT_SRQ` IDR attribute with READ access.

| Out | Content |
|---|---|
| `RESP_BLOB` | `struct mlx5_ib_restore_srq_req`, byte-equal to the RESTORE_SRQ UHW tail |
| `RESP_USER_HANDLE` | `ibsrq->uobject->user_handle` |

```c
struct mlx5_ib_restore_srq_req {
	__aligned_u64 buf_addr;	/* source VA of the WQE buffer */
	__aligned_u64 db_addr;	/* source VA of the doorbell page */
	__u32	srqn;		/* RMP number to adopt */
	__u32	wqe_shift;	/* msrq.wqe_shift */
	__u32	max_wr;		/* msrq.max, a power of two */
	__u32	max_gs;		/* msrq.max_gs */
	__u32	flags;		/* MLX5_SRQ_FLAG_*, as at create */
	__u32	reserved;	/* must be 0 */
};
```

A basic SRQ has no user index (`create_srq_user()` sets one only for
XRC and tag-matching SRQs), so the blob carries none.

The SRQ's firmware context is not part of the method: CRIU does not
need it for the restore. The harness and CRIU's dump log read it from
netlink instead.

### mlx5_ib netlink: raw SRQ entry

`fill_res_srq_entry_raw` returns the SRQ's firmware context, as the
raw CQ, QP and MR entries do. Those use resource-dump segments, which
have no RMP segment, so the SRQ entry issues the query command for the
SRQ's type directly: QUERY_RMP for a basic SRQ (an RMP on ISSI 1 and
later), QUERY_SRQ on ISSI 0, QUERY_XRC_SRQ or QUERY_XRQ for XRC and
tag-matching SRQs. The command runs with uid 0, so it reads an adopted
RMP whatever its uid, and its output is the PRM context
(`struct mlx5_ifc_rmpc_bits` for an RMP) as firmware returns it.

### Core: UVERBS_METHOD_RESTORE_SRQ

This is a new method of `UVERBS_OBJECT_RESTORE`, like RESTORE_CQ. It is
restore-mode only and creates the uobject at the image's handle.

| Attribute | Content |
|---|---|
| `HANDLE` | the target IDR handle |
| `PD_HANDLE` | an already restored PD |
| `TYPE` | `IB_SRQT_BASIC` only in v0 |
| `MAX_WR`, `MAX_SGE`, `LIMIT` | the source's `ib_srq_attr` |
| `USER_HANDLE` | the source's `user_handle` |
| `EVENT_FD` | the SRQ's async file (required in restore mode, as for CQs and QPs) |
| `ASYNC_EVENTS_REPORTED` | the counter to start from |
| UHW | `struct mlx5_ib_restore_srq_req` |
| `RESP_MAX_WR`, `RESP_MAX_SGE` | out: what the driver installed, as SRQ create returns |

The handler fills in `ib_srq` like `ib_create_srq_user()`: device, PD,
type, `event_handler`, and the PD's `usecnt`. Then it calls
`ops.restore_srq(srq, handle, init_attr, udata)`, with the source's
attributes in `init_attr->attr`, and links the uevent to its file.

`LIMIT` is the limit as it stood at dump, which is 0 once the limit
event has fired. Core passes it to the driver in `ib_srq_attr`. mlx5
ignores it, because the armed state is the firmware's `lwm`, which LOAD
should carry, so no command is sent. rxe applies it, because its armed
state is `srq->limit`.

### mlx5_ib: mlx5_ib_restore_srq

This follows `mlx5_ib_restore_cq()`:

1. Validate the UHW: reserved fields zero, `srqn` within 24 bits,
   `max_wr` a power of two within the device caps, `wqe_shift`
   consistent with `max_gs`, and the core `MAX_WR` and `MAX_SGE` equal
   to `max_wr - 1` and `max_gs`.
2. Pin the WQE buffer (`ib_umem_pin`) and bind it to the
   `KIND_SRQ, srqn` placeholder (`mlx5_ib_umem_restore_srq()` in
   `mem.c`, over a new `mlx5_vfmig_bind_user_srq()`).
3. Bind the doorbell page (`mlx5_ib_db_map_user_restore`).
4. Adopt the RMP without a firmware command, through a new
   `mlx5_cmd_adopt_srq()` in `srq_cmd.c`. It sets `common.res` to
   `MLX5_RES_SRQ`, `srqn`, `uid` and the refcount and completion, and
   then registers the SRQ in `dev->srq_table.array`, as
   `mlx5_cmd_create_srq()` does after its firmware create, with
   `xa_insert_irq()` so that an RMP number restored twice is refused.
   The uid is the restored PD's, which is the destination context's.
5. Set `msrq.event = mlx5_ib_srq_event` before the adoption, since
   events reach it as soon as the SRQ is registered, and
   `ext.xrc.srq_num` after it.

Before the registration, `srq_event_notifier()` finds no SRQ and
dropped the event silently. It now warns ("Async event for bogus
SRQ"), as the CQ path ("Async event for bogus CQ") and the QP path
(`rsc_event_notifier()`) already do.

### mlx5_ib: QPs on an SRQ

- Core RESTORE_QP looks up the SRQ handle in the restore context's
  IDR, so the SRQ must have been restored into the same context, as
  at create. It refuses an SRQ of another device (-EINVAL) and any
  type but basic (-EOPNOTSUPP). `ib_qp_usecnt_inc()` takes
  `srq->usecnt` once the driver accepts the QP, so the SRQ cannot be
  destroyed under it (-EBUSY).
- An SRQ's number is unique on the device (per VHCA on mlx5, the
  `srq_pool` index on rxe), though the SRQ belongs to one context, so
  the `KIND_SRQ, srqn` placeholder key cannot collide between
  contexts of one VF.
- `mlx5_ib_restore_qp()` refuses a QP on an SRQ whose blob has a
  nonzero `rq_wqe_count` or `rq_wqe_shift`. Create's `set_rq_size()`
  zeroes both for such a QP and VFMIG_QUERY_QP emits them, so its
  buffer is the send queue only and `has_rq` stays false.
- Whether to check that the QP's firmware context names the restored
  SRQ is an open question (see below).

`IB_EVENT_QP_LAST_WQE_REACHED` already reaches the QP's handler through
the QP path. It only needs `ibqp->srq` to be set.

### rxe

On rxe an SRQ is a `QUEUE_TYPE_FROM_CLIENT` ring (`srq->rq.queue`), set
up by `rxe_srq_from_init()` and mapped into the process through
`rxe_mmap`. Userspace writes the WQEs and the producer index, and the
responder advances the consumer index. Nothing is in firmware or
pinned user memory. CRIU remaps the ring rather than writing its
contents back, as for CQ and QP rings, so the restore must rebuild it.
The rest of the SRQ's state is a few kernel fields: `limit`, `max_wr`,
`max_sge` and `error`.

Most of the machinery exists already:

- `do_mmap_info()` takes a forced mmap offset, which
  `rxe_cq_from_init()` and the QP ring setup use on restore.
  `rxe_srq_from_init()` passes 0.
- `rxe_query_emit_ring()` captures a ring's in-flight
  `[consumer, producer)` span, `queue_inflight_restore()` writes it
  back, and `rxe_qp_seed_ring()` seeds the cursors of a
  `FROM_CLIENT` ring. The QP receive queue already round-trips this
  way.
- `rxe_restore_qp()` already passes `ibqp->srq` into the QP's init
  attributes, so `rxe_qp_from_init()` skips the private receive
  queue. `RXE_IB_METHOD_QUERY_QP` already leaves the receive queue
  cursors and image at zero for a QP on an SRQ.
- An SRQ's number is its pool index, which a restore cannot keep. That
  is harmless for basic SRQs, since the number is only used by XRC.
  `rxe_restore_cq()` makes the same choice for the CQ number.

`rxe_restore_qp()` refuses a blob for a QP on an SRQ that gives it a
receive queue offset, cursors or image.

The pieces to add:

- **`RXE_IB_METHOD_QUERY_SRQ`** on `RXE_IB_OBJECT_MIGRATE`, next to
  QUERY_CQ. It emits a blob of the ring's mmap offset
  (`srq->rq.queue->ip->info.offset`), `max_wr`, `max_sge`, `limit`, the
  producer and consumer, and the image length. Optionally it also
  emits the in-flight image, plus `user_handle`. It refuses an SRQ in
  error. The cursors are read under `srq->rq.consumer_lock`.
- **`rxe_restore_srq()`** in `rxe_verbs.c`. It takes
  `struct rxe_restore_srq_req` (the blob above) as UHW, larger than
  8 bytes as the CQ's is, followed by the WQE image. The blob's
  `max_wr`, `max_sge` and `limit` must equal the core attributes. It
  adds the SRQ to `srq_pool`, and calls `rxe_srq_from_init()` with the
  forced offset, a new parameter. It checks that the ring came back at
  the source's size, writes the image back, and seeds the cursors with
  `queue_seed_from_client()`, the QP rings' seed moved to
  `rxe_queue.h`. `srq->limit` is the core `LIMIT`. The mmap info goes
  back in the UHW out buffer, as SRQ create returns it.
- **Receives in progress.** `get_srq_wqe()` advances the SRQ's
  consumer when the first packet of a message arrives, and keeps the
  WQE only in the QP's copy, `qp->resp.srq_wqe`, until the last
  packet completes it. A dump between the two loses that receive: it
  is in neither the SRQ image nor a QP image. (A QP with its own
  receive queue keeps the WQE in its ring until completion, so the RQ
  image still holds it.) QUERY_QP therefore emits the receive,
  including its DMA progress (`resid`, `cur_sge`, `sge_offset`), in
  `RXE_IB_ATTR_QUERY_QP_RESP_RESPONDER` whenever a SEND is in
  progress, and RESTORE_QP reinstates it; see question 6. The
  alternative, QUERY_QP refusing such a QP, would leave the dump
  retrying until no message is half-received, and a frozen sender can
  keep one half-received indefinitely.

The limit event on rxe is raised synchronously in `get_srq_wqe()`,
which clears `srq->limit` first. A frozen QP raises nothing, so there
is no early-event window like mlx5's.

### Event files

- CHECKPOINT_QUERY_EVENTS gains an SRQ handle, which returns
  `user_handle`, the async file ID, `events_reported` and the queued
  count, as for CQs and QPs. It is appended after `RESP`, so the
  existing attribute IDs keep their values.
- RESTORE_EVENTS accepts `obj_type == UVERBS_OBJECT_SRQ`.
- CHECKPOINT_PEEK_EVENTS already reports SRQ events generically.

### CRIU

This is for the CRIU agent:

- Capture each SRQ through netlink (`RDMA_NLDEV_CMD_RES_SRQ_GET`) and
  VFMIG_QUERY_SRQ on mlx5, or RXE_IB_METHOD_QUERY_SRQ and its image on
  rxe. On rxe, freeze the context's QPs before the query, so that the
  cursors and the in-progress receives are stable.
- Restore SRQs after PDs and before QPs, and pass the SRQ handle to
  RESTORE_QP. On rxe, map the restored ring at the image's VMA.
- Lift the dump refusal for basic SRQs. Keep refusing XRC and
  tag-matching SRQs, and WQs.

## Draining and the unbound-buffer window

An SRQ's receive WQEs are only consumed by incoming packets, and the
RX fence stops those. Unlike a send queue, there is no RNR-held state
to detect: a receive posted at dump is either still in the SRQ's linked
list (user memory, carried by CRIU) or was consumed and has a CQE.

The limit event is raised when the number of posted receives falls
below `lwm`, and firmware then disarms it (`lwm` becomes 0, checked on
ConnectX-7 by `srq_state_probe`). An event
raised between LOAD and adoption is dropped with the warning above, so
a process waiting for it is not woken. This is the same edge case as
early CQ completion events, and is out of scope for v0.

## Open questions

1. **Does LOAD carry the RMP's state?** The state, `lwm`, and the WQE
   counters must read the same after LOAD as before SAVE. This is the
   central unknown.
2. **Does the firmware uid matter?** Adopted CQs and QPs take the
   destination context's `devx_uid`, which differs from the source's.
   MODIFY_RMP (setting a limit) and DESTROY_RMP pass `srq->uid`, so it
   needs checking whether firmware accepts them on an adopted RMP, or
   whether the adopt should use uid 0.
3. **Is it safe to destroy an adopted RMP?** CQ and PD teardown on a
   restored VF needed special handling for objects firmware had already
   reclaimed (`design/teardown_reclaim_hang.md`). SRQ destroy may need
   the same.
4. **Should RESTORE_QP check the QP's SRQ?** Comparing the QP's
   firmware context against the restored SRQ costs a QUERY_QP per QP.
   Trusting the image is cheaper. CRIU builds the handles from one dump
   anyway.
5. **Can a new SRQ be created after restore?** `mlx5_ib_create_srq()`
   first runs `mlx5_ib_dev_res_cq_init()`, and nobody has tried that on
   a restored VF.
6. **Is rxe's mid-message state complete?** Settled: it is carried,
   for QPs on an SRQ and with their own receive queue alike. Before,
   RESTORE_QP took `resp_opcode` without the receive or the cursors,
   and the next packet of the message dereferenced a NULL receive in
   `copy_data()`, so any RC QP dumped mid-message, or a forged blob,
   could oops the kernel. QUERY_QP now returns a
   `struct rxe_qp_resp_image` while a SEND or WRITE is in progress:
   the write cursors (`va`, `offset`, `resid`, `length`, `rkey`),
   `drop_msg`, and for a SEND the receive with its progress. It
   returns -EAGAIN for a SEND in progress that holds no receive.
   RESTORE_QP takes the image at the end of the UHW tail, refuses a
   mid-message `resp_opcode` without one and an image without one,
   and checks the receive's progress against its SGEs and the QP's
   `max_sge`. The MR is not carried: the responder looks it up by key
   on each packet, so it only has to be restored first.
   `probes/rxe_mid_message_probe` checks the refusals, and that a
   SEND restored halfway completes with only its second half written.

## Validation plan

Firmware state on the destination can only be read once something has
adopted the SRQ. A new context's DEVX QUERY_RMP carries that context's
own uid, not the source's, and mlx5 debugfs does not cover SRQs. The
netlink raw entry reads an adopted SRQ, as root. So the harness first
checks the dump side with no migration, then RESTORE_SRQ without CRIU,
then a CRIU migration.

1. **`srq_state_probe` (no migration).** In one context, create an SRQ
   and an RC self-loop QP on it. Check VFMIG_QUERY_SRQ's blob against
   mlx5dv. Arm a limit with `ibv_modify_srq(IBV_SRQ_LIMIT)`, consume
   receives until the limit event fires, and check the limit before
   and after. It runs on a PF, with no vfmig tracking. As root it also
   reads the RMP from the netlink raw entry, checks its state,
   geometry and PD, and takes the limit from `lwm`. As a user it skips
   those checks and reads the limit through `ibv_query_srq()`.

   Result on ConnectX-7 (PF, 2026-12-04): PASS. An armed limit reads
   `lwm` 4. Firmware clears `lwm` to 0 when it raises
   SRQ_LIMIT_REACHED, and a refill leaves it at 0, so a fired limit
   reads like one never set. The RMP's `wq.hw_counter` and
   `wq.sw_counter` read 0 in every state, even with receives posted and
   consumed: a basic SRQ's progress is in its doorbell record, in user
   memory, so the only firmware state to compare across LOAD is the
   state, `lwm`, PD and geometry. The netlink raw entry, as root, reads
   the RMP RDY in every state, with the PD and geometry matching mlx5dv
   and the blob, and the same `lwm` as `ibv_query_srq()`.

   Result on rxe (`rxe0` on a veth, as a user, 2026-12-04): PASS. A
   16-WQE SRQ gets a 32-slot ring (`max_wr` 31) of 64-byte WQEs. The
   limit behaves as on mlx5. The cursors count the receives still
   posted: after 5 of 8 are consumed the consumer has moved by 5 and the
   image holds `wr_id`s 5..7, and after the refill it holds 5..7 then
   0..7, oldest first.
2. **RESTORE_SRQ without CRIU.** One process creates the SRQs and
   restores them itself, so the restore runs at the source's addresses
   without CRIU's memory restore.

   On mlx5, `srq_restore_vf.sh` tracks two VFs and binds the source.
   `srq_restore_vf_holder` creates a PD and two SRQs there, with no QP:
   A, 8 receives posted and limit 4 armed; B, empty. It records the
   ucontext snapshot, the PD and SRQ blobs and each RMP from netlink.
   The script then SAVEs the source, LOADs the destination and binds
   it, with no RECYCLE_VF or SET_VF_UUID. The holder opens a
   restore-mode context there, seeds it as the plugin does, and
   restores the PD and both SRQs at their source handles. It checks
   the refusals, the restored blob and user_handle, each RMP against
   the source's, a QUERY_SRQ and a MODIFY_SRQ (limit 2, read back as
   `lwm`) through the adopted RMP, and the events_reported that destroy
   returns. Receives cannot complete until a QP on the SRQ restores,
   which is the next milestone.

   Result on ConnectX-7 (VF 0 to VF 1, 2026-12-05): PASS. The source
   context uses dynamic UARs (one record) and its transport domain is
   adopted. Both RMPs come back RDY with the source's `lwm` (4 and 0),
   PD and geometry, and the adopted RMP takes QUERY_RMP, ARM_RQ (`lwm`
   then reads 2) and DESTROY_RMP. The first run failed every firmware
   command on the restored SRQs: the restored VF had skipped SET_ISSI
   and left `dev->issi` at 0, so mlx5_ib sent the ISSI 0 SRQ commands
   to an RMP. The SAVE stream now carries the source's ISSI.

   On rxe, `srq_restore_probe` restores three SRQs into a restore-mode
   context of the same process: A, whose cursors wrap, with limit 4
   armed; B, empty; and C, whose limit has fired. It checks the
   refusals, the restored ring's header and in-flight WQEs against the
   source's mapping, the query of each restored SRQ against the
   source's, and the events_reported that destroy returns. It needs no
   VF and no root.

   Result on rxe (`rxe0` on a veth, as a user, 2026-12-05): PASS. Each
   ring comes back at the source's offset with the source's cursors,
   A's wrapped ones (producer 2, consumer 5) included, and its in-flight
   WQEs match slot by slot. The restored query returns the source's
   blob and image byte for byte.

   With a QP on the SRQ, `srq_qp_restore_probe` on rxe has an RC QP X
   on SRQ A (receives 0..7 posted, limit 4) and a sender S in the
   source context; S's SENDs consume 0..2. With the context frozen, it
   takes A's, X's and X's CQ's blobs, destroys X to free its QP number
   and thaws. It restores the CQ, A and X into a restore-mode context,
   checks the refusals and the SRQ event queries, thaws that context
   and sends from S.

   Result on rxe (2026-12-05): PASS. RESTORE_QP refuses a CQ handle
   as the SRQ and receive queue cursors on a QP on an SRQ. The SRQ
   cannot be destroyed under the restored QP. The restored X takes
   receives 3 and 4, A's limit event arrives on the restored async
   file, and 5..7 follow, then a receive written into the restored
   ring after the restore: the receives complete oldest first, from
   the restored consumer. A limit event restored with RESTORE_EVENTS
   reads back, and destroying A returns events_reported 2.

   On mlx5 the same check needs traffic on the destination VF. With
   the source and destination on different VFs there is no QP number
   to free first: mapping the destination's UAR over the source's lets
   libmlx5's own post and poll drive the restored QP and CQ.
   `srq_qp_restore_vf.sh` gives both VFs the same MAC and IP, since the
   restored QPs keep the source's address vector, and parks the source
   with SUSPEND_VHCA before SAVE so that it takes none of that traffic.
   `srq_qp_restore_vf_holder` sets up A, X and S as on rxe, restores
   the PD, both CQs, A, X and S on the destination, remaps the UARs and
   sends from S. The source is resumed before its objects are freed.

   Result on ConnectX-7 (VF 0 to VF 1, 2026-12-06): PASS, with the
   same order as on rxe: 3 and 4, A's limit event on the restored
   async file, 5..7, then a receive posted with `ibv_post_srq_recv()`
   after the restore. The restored objects destroy cleanly, and so do
   the source's after RESUME_VHCA. A first version saved the source
   with `keep_suspended`, which left it suspended where RESUME_VHCA
   could not see it, so every source command timed out; SAVE now
   records such a VF as stopped.
3. **`srq_save_load.sh` (with RESTORE_SRQ).** A holder process keeps
   three SRQs: A, armed with a limit; B, whose limit has fired; and C,
   never armed. B and C read the same in firmware. B is there to check
   that its consumed event is not raised again. Each SRQ has receives
   posted, with increasing `wr_id`s, and an RC QP attached. Record each
   SRQ's raw netlink entry on the source, run CRIU dump and restore across
   VFs, and compare after restore and before any traffic. Then send to
   each QP until A's limit fires, and check that the receives complete
   in `wr_id` order from the first one not consumed before the dump.
   Firmware counters cannot show the SRQ's progress, so this order is
   the check that the doorbell record and the WQE list came across.
   B and C must raise no event. This answers questions 1 and 2. A final
   destroy of every object answers question 3.
4. **rxe with CRIU.** Once a QP on an SRQ restores, check that
   `ibv_post_srq_recv()` continues from the restored producer and that
   a SEND consumes the oldest restored receive. A CRIU dump and
   restore of the holder then covers the ring remap. For question 6, freeze a QP between two packets of a
   multi-packet SEND, using a sender held by a small MTU and a frozen
   QP pair, and check after restore that the receive completes once
   with the whole payload.

Functional only; no timing.
