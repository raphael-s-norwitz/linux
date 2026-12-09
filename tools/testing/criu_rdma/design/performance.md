# Performance of a migration

## Summary

Notes on where a migration spends its time, and on what to count when
measuring it. Each section covers one cost: what causes it, whether it
is part of the downtime, and what was done or decided about it.

## What to measure

The downtime is from the freeze of the dumped tasks to the first
instruction they run on the destination. `criu dump`'s wall time is not
the same thing:

- With the tasks killed (no `--leave-running`), `criu dump` returns
  only after every killed task has exited, and that includes tearing
  down all of its RDMA objects (see "Source teardown after a dump").
- The images are complete before that. CRIU flushes them before it runs
  the post-dump script, and kills the tasks only after the script.

A measurement that starts the restore when `criu dump` exits therefore
counts the source's teardown as downtime. To measure the migration
itself, start the restore from the post-dump script.

## IOVA registry lookups

The per-VF IOVA registry kept its entries on a list sorted by IOVA and
searched it from the head. Every user-object create, every umem unmap
at teardown, and every HOST_USER_PAGE record at LOAD looked up an entry
at or near the tail, so all three were O(n^2) in the number of pinned
umem segments. That number depends on memory fragmentation, so the same
workload could take very different times from run to run.

Fixed by the series ending in "net/mlx5: vfmig: walk only the relevant
IOVA window": the registry is a maple tree keyed by IOVA range, and the
key lookups and SAVE walks visit only the window they can match. The
saved image and the uAPI are unchanged.

## Source teardown after a dump

### What happens

After a dump that kills its tasks, `fini(DUMP)` resumes the source VF
(it stays fenced, with mlx5e suspended), and CRIU kills the tasks. Each
task's uverbs files are released before it can exit, and ib_core
destroys every object the context still owns. In mlx5_ib that is the
standard destroy path, with firmware commands for each object: for a
user QP, a modify to RESET and a DESTROY_QP (`destroy_qp_common()`),
then one each for CQs, MRs, SRQs, PDs and the ucontext. Each pinned
umem segment is also unlinked from the IOMMU and unpinned. The
orchestrator then unbinds the VF and recycles it, and the FLR would
have cleared the firmware state anyway.

CRIU waits for this: `pstree_switch_state()` kills the tasks and
`pstree_wait()` (`criu/seize.c`) waits for each one, so `criu dump`
returns only once the teardown is done. On a source that was itself
restored, the command interface runs in polling mode, so each command
takes longer.

### Decision

This is a measurement issue, not a cost on the migration path: a
restore onto another VF does not need the source's teardown, and can
start from the post-dump script while it runs. The standard QP destroy path stays as it
is; vfmig work does not change it.

Two cases still wait on the teardown, and are known costs:

- **Restoring onto the same VF**: the VF must be unbound and recycled
  first, and the unbind waits for the teardown.
- **Reusing the VF** from a pool of migration targets: same reason.

### Considered and not taken

- **Dropping the modify to RESET before DESTROY_QP for user QPs.** It
  would halve the per-QP commands, but it changes the standard destroy
  path, and needs firmware to confirm that DESTROY_QP from any state
  stops the QP before its buffers are unpinned.
- **An "abandoned" source VF** whose destroy commands are answered
  without reaching firmware until RECYCLE_VF, as mlx5 already does after
  a fatal error. It needs the plugin to tell the kernel the tasks will
  be killed, leaves the VF's firmware objects live until the FLR, and
  needs firmware answers on what a running VF with live QPs does once
  their buffers are gone.
- **Skipping the destroys alone.** Firmware would still hold the QPs, so
  the CQ, MR, PD and ucontext destroys after them would fail, and the
  live QPs could keep reading buffers being unpinned.

Revisit if same-VF restore becomes the common case.
