# tools/testing/criu_rdma -- out-of-band vfmig validators

Kernel-level harnesses for mlx5 vfmig that drive `/dev/mlx5_vfmig/<pf-bdf>`
directly, without CRIU. They isolate kernel and firmware behaviour from
the CRIU plugin and process restore.

## Build

```
make -C tools/testing/criu_rdma
```

Builds `tools/mlx5_vfmig`, a small CLI over the vfmig ioctls (see its
header comment for the verbs).

## Harnesses

- `save_load/test_xvf_save_load.sh` -- SAVE on one VF, recreate the VF
  set, LOAD onto another VF of the same PF, and bind it. Reports four
  stages separately: `arena` (every VF reserves the same IOVA window),
  `replay` (HOST_PAGE records replay into the destination), `fw_load`
  (LOAD_VHCA_STATE lands on the destination vHCA) and `probe` (the
  restored VF binds without allocator drift and brings up its ib
  device). `SRC_VF=DST_VF` runs the same-slot case.

  ```
  sudo PF=0000:08:00.0 SRC_VF=0 DST_VF=1 \
      tools/testing/criu_rdma/save_load/test_xvf_save_load.sh
  ```

  The image holds only the driver's kernel buffers; user verbs objects
  and RDMA traffic are out of scope. The harness resets every VF on the
  PF, so keep any traffic peer on another PF or host.

- `save_load/test_vf_recycle.sh` -- reuses VF 0 and VF 1 for SAVE/LOAD
  for `ITERS` rounds (default 10) without SR-IOV teardown, checking each
  round that `sriov_numvfs` and the virtfn links are unchanged and, with
  `trace/reset_trace.sh`, that the vacated VF is reset exactly once and
  nothing resets either VF between LOAD and the end of the restored
  probe. Cycles: 1 sysfs FLR then LOAD into a used VF, 2 the same via
  RECYCLE_VF, 3 recycle and reload a restored VF, 4 save from the VF
  restored in the previous round, 5 as 4 with a UUID handed off every
  round. Cycle 3 fails while restored-VF teardown logs a fatal health
  event (`design/teardown_reclaim_hang.md`).

  ```
  sudo PF=0000:08:00.0 tools/testing/criu_rdma/save_load/test_vf_recycle.sh
  sudo CYCLES="2 5" ITERS=20 tools/testing/criu_rdma/save_load/test_vf_recycle.sh
  ```

## Tracing

- `trace/reset_trace.sh` -- records PCI resets (`pcie_flr` and the
  `pci_reset_*` entry points) and mlx5 HCA lifecycle commands
  (ENABLE/DISABLE/INIT/TEARDOWN_HCA), with SAVE/LOAD_VHCA_STATE as window
  markers, and fails if any hit a watched VF other than as allowed.

  ```
  sudo tools/testing/criu_rdma/trace/reset_trace.sh arm
  sudo tools/testing/criu_rdma/trace/reset_trace.sh mark flr
  ...
  sudo tools/testing/criu_rdma/trace/reset_trace.sh report \
      --pf 0000:08:00.0 --vf 0000:08:00.2 --vf 0000:08:00.3 \
      --from flr --to load --allow flr@0000:08:00.2=1 \
      --allow reset@0000:08:00.2=1
  sudo tools/testing/criu_rdma/trace/reset_trace.sh disarm
  ```

  It reads struct offsets from the tree's `vmlinux` and `mlx5_core.ko`
  with gdb, so run it from the tree the running kernel was built from.

## Probes

One-off experiments behind `design/restored_state_growth.md`, kept so the
findings there can be reproduced. They are functional only, with no timing.
They reset SR-IOV on `$PF`, so keep traffic off it. `make ... probes` also
builds the helpers that need libibverbs.

- `probes/test_ib_release.sh` -- checks `MLX5_VFMIG_RX_FENCE_F_IB_RELEASE`
  on VF 0 with `umr_release_probe`: the first MR creates mlx5_ib's UMR CQ,
  the fence raise with the flag removes it, the next MR creates it again,
  and a LIFT with the flag is refused.
- `probes/run_criu_gates.sh` -- runs the CRIU tree's hardware vfmig gates
  (`CRIU_TREE=...`, `GATES="..."`) and summarizes each one's exit code and
  kernel warnings.
- `probes/growth_split_probe.sh` -- chains SAVE/LOAD over restored
  generations with only some of the VF's auxiliary drivers bound, or with
  mlx5e unbound, suspended or down before SAVE. It prints the image growth
  per generation.
- `probes/eq_gen_probe.sh` -- records the EQs, CQs and QPs on a normal VF
  and on restored generations, to show leaked source EQs.
- `probes/eth_unbind_questions.sh` -- RC traffic between VF 0 and VF 1,
  with VF 1 in its own namespace, across an mlx5e unbind or suspend, the
  RX fence, and RECYCLE_VF.
- `probes/qp1_orphan_probe.sh` -- sends RDMA CM connects to a restored
  VF, which land on the source's QP1, and reports IOMMU faults, "bogus
  CQ" completion events and mlx5 errors in dmesg, with a control run
  against the source first. Needs `rping`.
- `probes/criu_dropeth_gate.sh` -- a CRIU dump and restore of a
  self-loop RC QP, with the source's mlx5e unbound or suspended
  (`CRIU_REPO=...`). It has since been ported to the CRIU tree as
  `run_vfmig_qp_traffic_cr.sh`.
- `probes/iova_track_cycle.sh` -- cycles SET_TRACKED on and off across
  VFs and `iova_bits` values (`BITS="..."`, `ITERS=`, `NUMVFS=`) and
  checks every reservation lands at [2^(bits-1), 2^bits), plus the
  out-of-range and re-track refusals. It prints the IOMMU aperture end
  and bus DMA limit the kernel logged for each window size.
- `probes/iova_leftover.sh` -- on a fresh IOMMU domain, tracks and
  untracks a VF once (`PRETRACK=0` skips this), tracks it with `FIRST=`
  bits, binds and unbinds it, then checks it re-tracks with the same window and
  with `SECOND=` bits despite the IOVAs its driver used. On a refusal it
  retries on a fresh IOMMU domain (group type identity, then DMA) to
  tell IOVAs leaked in the old domain from anything else.
  `GROUP_TYPE=DMA-FQ` runs it on a lazy domain, where unmapped IOVAs
  wait in the flush queue, and reports whether SET_TRACKED waited.
- `probes/fence_rc_timeout.sh` -- raises the RX fence on VF 0, as a
  migration destination has it until RESUME_IBDEV, and sends RC traffic
  into it from both sides and in loopback on VF 0. It reports each
  send's completion status and every async event either side gets, and
  whether loopback bypasses the fence.
- `probes/cq_arm_state.sh` -- a CRIU dump and restore of
  `probes/cq_arm_holder`, which holds CQs armed, solicited-armed, fired
  and never armed (`CRIU_REPO=...`, `DST_VF=` for the slot). It compares
  each CQ's firmware state, read from the mlx5 debugfs `state` field, on
  the source before the dump and on the destination after the restore.
- `probes/cq_early_replay.sh` -- a CRIU dump and restore of
  `probes/cq_early_holder`, whose armed CQ gets its next completion on
  the destination after LOAD and before RESTORE_CQ. It checks that
  `mlx5_core_adopt_cq()` delivers that event, through its dynamic debug
  line, and that unbinding the VF leaves no CQ unrestored
  (`CRIU_REPO=...`, `TIMEOUT=` for the QP's ACK timeout exponent).
- `probes/event_files_probe <ibdev> [sgid_index]` -- checks the event
  file interface of `design/event_files.md` without a migration: fdinfo
  identity, the checkpoint queries, the event counters and the refusals.
  On mlx5 it also checks that the fdinfo `mmap:` lines of two contexts
  on one device split the cdev's mappings between them. The completion
  event check needs a GID for a self-loop RC SEND. The restore-mode
  refusals need an rxe device.
- `probes/qp_sq_state_probe <ibdev> <sgid_index>` -- reads
  VFMIG_QUERY_QP's send queue state from self-loop RC QPs that are
  fresh, idle, held by RNR NAKs and freed again. It reports which QPC
  field tells a send held by RNR NAKs from an idle QP, where the PSNs
  show nothing outstanding. Needs an mlx5 device.
- `probes/qp_sq_state_vf.sh` -- runs `qp_sq_state_probe` on a tracked,
  migratable VF that it creates on `PF=` and removes at the end. Refuses
  if the PF already has VFs.
- `probes/srq_state_probe <ibdev> <sgid_index>` -- checks a basic
  SRQ's dump-side query, and that its limit reads as armed, then 0 once
  self-loop RC SENDs fire it, also after a refill. On mlx5 it checks
  VFMIG_QUERY_SRQ's blob against mlx5dv; as root (CAP_NET_ADMIN) it
  also reads the RMP from netlink's raw SRQ entry and checks its
  state, PD and geometry, and as a user it skips those. On rxe
  it checks RXE_IB_METHOD_QUERY_SRQ's ring offset, size and cursors,
  and that the WQE image holds the receives still posted, oldest
  first. Needs an mlx5 or rxe device with an ACTIVE port.
- `probes/srq_restore_probe <rxe ibdev> <sgid_index>` -- restores
  three basic SRQs (wrapped and armed, empty, and fired) into an rxe
  restore-mode context of the same process, without CRIU. It checks
  RESTORE_SRQ's refusals, the restored ring against the source's
  mapping, the query of each restored SRQ against the source's, and the
  events_reported that destroy returns. Runs as a user; needs an rxe
  device with an ACTIVE port.
- `probes/srq_qp_restore_probe <rxe ibdev> <sgid_index>` -- restores
  an RC QP on a restored basic SRQ, with its CQ, into an rxe
  restore-mode context of the same process, and sends to it from a
  QP of the source context. It checks RESTORE_QP's SRQ refusals, the
  SRQ forms of CHECKPOINT_QUERY_EVENTS and RESTORE_EVENTS, that the
  receives complete in `wr_id` order from the restored consumer, and
  the limit event on the restored async file. Runs as a user; needs an
  rxe device with an ACTIVE port.
- `probes/srq_netlink_probe <rxe ibdev> [qps]` -- puts 3500 QPs (or
  `qps`) at isolated numbers on one basic SRQ, more than one dump
  message can list, and 2 on another. It checks that the SRQ dump ends,
  with the big SRQ listed once without its QP list and with
  RDMA_NLDEV_ATTR_RES_SRQ_QPS_OMITTED, and the small one listed with its
  QPs; that a get of the big SRQ returns the same; and that the QP dump
  names each QP's SRQ in RDMA_NLDEV_ATTR_RES_SRQN. Runs as a user.
- `probes/rxe_mid_message_probe <rxe ibdev> <sgid_index>` -- restores
  an RC QP halfway through receiving a SEND, without CRIU. It checks
  that RESTORE_QP refuses a SEND in progress without its receive (the
  state that oopsed rxe) and receives whose progress does not fit
  them, then that a SEND restored with 1024 of its 2048 bytes received
  completes with 2048 bytes while writing only the second half. Runs
  as a user; needs an rxe device with an ACTIVE port.
- `probes/srq_restore_vf.sh` -- RESTORE_SRQ on mlx5, across SAVE and LOAD
  and without CRIU. `probes/srq_restore_vf_holder` creates two basic
  SRQs on a tracked VF; the script SAVEs it, LOADs another VF and binds
  it; the holder restores the SRQs there and checks each RMP, from
  netlink, against the source's, and that MODIFY_SRQ reaches the
  adopted RMP. Run as root with `PF=`; refuses if the PF already has
  VFs, and removes them at the end.
- `probes/srq_qp_restore_vf.sh` -- an RC QP restored on a restored
  basic SRQ on mlx5, across SAVE and LOAD and without CRIU, with traffic.
  `probes/srq_qp_restore_vf_holder` creates the SRQ, a QP on it and a
  sender QP on a tracked VF; the script suspends and SAVEs it, LOADs
  another VF with the same MAC and IP, and binds it. The holder restores
  the objects there, maps the restored UARs over the source's, and sends
  through libmlx5's own post and poll. It checks RESTORE_QP's SRQ
  refusals, that receives complete in `wr_id` order, including one posted
  after the restore, and the limit event on the restored async file.
  Run as root with `PF=`; refuses if the PF already has VFs, and removes
  them at the end unless the holder is stuck in the kernel.

Helpers: `probes/vfmig_fence` raises and lifts the RX fence, optionally
with `eth`. `probes/rc_pair` drives RC QP pairs between two ib devices
from stdin. `probes/q_counter_room <ibdev>` prints how many more queue
counters the device can allocate (as root, through DEVX); run on each
restored VF of a chain, it drops by one per hop while a counter leaks.

```
make -C tools/testing/criu_rdma probes
sudo PF=0000:08:00.0 tools/testing/criu_rdma/probes/test_ib_release.sh
```
