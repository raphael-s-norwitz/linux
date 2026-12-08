# Checkpoint and restore on InfiniBand ports

**Status: parked.** mlx5 firmware does not offer VF migration on
InfiniBand ports (see "What is known so far" below), so vfmig SAVE and
LOAD cannot run there. The plan is kept for when firmware supports it.

## Summary

The checkpoint and restore work so far targets RoCEv2: `rxe`, and mlx5
SR-IOV VFs moved with vfmig SAVE and LOAD. This note scopes what the
kernel needs to do the same for mlx5 VFs on InfiniBand ports.

Most of the existing work carries over. The RESTORE_* methods in RDMA
core, and vfmig's SAVE, LOAD and IOVA arena, do not depend on the link
layer. What does not carry over is the port's identity. The RoCE flow
keeps peers working by giving the destination VF the source's MAC and
IP, so its GIDs come out the same. On InfiniBand, peers address a port
by its LID, which the subnet manager (SM) assigns, and the SM knows the
port by its GUID. Nothing in either tree records or restores GUIDs,
LIDs or P_Keys, and nothing checks the link layer, so today an
InfiniBand migration is not refused but restores QPs pointed at the
wrong addresses.

`rxe` is RoCE only, so all InfiniBand coverage is on mlx5 VFs.

## Constraints

- **RoCEv2 must not regress.** InfiniBand logic is chosen at runtime
  from the port's link layer (`rdma_protocol_ib()`,
  `MLX5_CAP_GEN(mdev, port_type)`). The RoCE paths stay as they are,
  and every change is checked with the existing RoCE gates as well as
  the new InfiniBand ones.
- **Builds follow the config.** InfiniBand-only code sits behind
  `#ifdef`s. A new `CONFIG_MLX5_VFMIG_IB` (depending on `MLX5_VFMIG`
  and `MLX5_INFINIBAND`) covers the mlx5 parts, and IPoIB handling
  also depends on `CONFIG_INFINIBAND_IPOIB`. One kernel can drive
  ports of both link layers, so build-time gating only decides whether
  the code exists. The runtime link-layer check is what keeps RoCE
  ports on the RoCE path.
- **New UAPI is additive.** It is new attributes, or new flags in
  structs that already size-check their input, so current CRIU builds
  keep working.

## What changes on InfiniBand

1. **Port identity.**
   - SAVE records the VF's port GUID, node GUID, LID, LMC and P_Key
     table.
   - Before bind, the destination VF gets the source's GUIDs through
     the existing `IFLA_VF_IB_PORT_GUID` / `IFLA_VF_IB_NODE_GUID`
     path.
   - OpenSM with `virt_enabled 2` gives each VF its own LID. We rely
     on its guid-to-LID persistence to give the destination the
     source's LID again, and check that it does.
   - Two live vports must never hold the same GUID. The kernel refuses
     to give the destination the GUID while the source still has it.
   - QPs store P_Key *indexes*. LOAD checks that the destination's
     table maps each index to the same P_Key, and refuses otherwise.
2. **Link-layer and LID checks.**
   - The image records each port's link layer, and a restore across
     link layers is refused.
   - RESUME keeps the fence up until the destination port is ACTIVE
     with the recorded LID.
   - LID-change and client-reregister events during the migration
     window are expected, not fatal.
3. **A fence for InfiniBand.** The RX fence is a drop table at the root
   of the VF's `RDMA_RX` steering. It is not known whether that sees
   InfiniBand transport packets. A probe like `fence_rc_timeout.sh`
   answers it. If it does not, the fallback is disabling the vport,
   which risks the SM reclaiming the LID and the QPs getting port
   events.
4. **GSI and MADs on restored VFs.** Restored VFs refuse GSI setup
   (`restored_state_growth.md`), so they have no MAD agent. On RoCE
   that only stops new RDMA CM connections. On InfiniBand it also stops
   SA path queries and multicast joins. The fix is the open item in
   that note: SAVE records the source's GSI and MAD QPs and CQs, the
   destination destroys them, and `mlx5_ib` creates fresh ones.
5. **IPoIB.** Leaving mlx5e bound on the source grows the image every
   generation. IPoIB's kernel QPs and CQs are expected to do the same.
   The options are an IPoIB counterpart of `RX_FENCE_F_ETH_SUSPEND`, or
   requiring IPoIB to be down or unbound on the source.
6. **Restore coverage that InfiniBand workloads need.**
   - **Multicast:** QPs attached to multicast groups are not restored.
     On InfiniBand they also need an SA join on the destination.
   - **Path migration:** RESTORE_QP's checks must accept the QP's
     alternate path and path-migration state.
   - **Address handles:** there is no RESTORE_AH. libmlx5 is believed
     to build InfiniBand AHs in userspace, which would make them part of
     the process image. To be confirmed.

## Testing

- New InfiniBand runs of the existing vfmig gates, plus LID-addressed
  variants of the probes that address QPs by GID (`rc_pair`,
  `qp_gid_holder`, the `sgid_index` arguments).
- The RoCE gates run unchanged on every change.
- Builds with `CONFIG_MLX5_VFMIG_IB` on and off, and with
  `CONFIG_INFINIBAND_IPOIB` off.

## First step: measure what SAVE and LOAD carry today

Before any design work, run `save_load/test_xvf_save_load.sh` on the
InfiniBand ports as they are, with SRC_VF != DST_VF and with SRC_VF =
DST_VF. For the source before SAVE and the destination after the
probe, record the node and port GUID, LID, SM LID, port state, P_Keys
and the PF's `ip link` view of the VF, and compare them. The harness
does not record these today; it only checks that an ib device appears.

These results decide item 1: whether the GUID moves with LOAD, and
whether the LID follows the GUID.

What is known so far:

- **Firmware does not offer migration in InfiniBand mode here.** On the
  test machine (CX-7, firmware 28.51.1002, `LINK_TYPE_P1/P2 = IB`),
  `ENABLE_MIGRATABLE` fails with -EOPNOTSUPP because the PF does not
  advertise `MLX5_CAP_GEN(migration)`, although `mlxconfig` shows
  `VF_MIGRATION_MODE = MIGRATION_ENABLED` as the current value, not
  only the next-boot one. This firmware turns migration off on
  InfiniBand ports (the card's default link type is Ethernet). SAVE
  and LOAD on InfiniBand need firmware support first, and until then
  nothing in this note can be tested on hardware. SET_TRACKED and the
  IOVA arena work as on RoCE.
- **Each VF has its own LID.** `SRIOV_IB_ROUTING_MODE_P1/P2 = LID`,
  with OpenSM's `virt_enabled 2`, so keeping the source's LID (item 1)
  is required.

- **`run_vfmig_qp_traffic_cr.sh` is RoCE only.** It sets the VF's admin
  MAC through the PF netdev and fails without a RoCEv2 GID for `$IP`,
  so on InfiniBand it fails in setup. Traffic across a migration needs
  an InfiniBand variant that addresses the QP by LID, with the VF's
  GUIDs set the way the RoCE gate sets the MAC.
- **VF GUIDs are only reachable through rtnetlink.** Upstream mlx5 has
  no sysfs for them: `mlx5_ib_set_vf_guid()` writes the HCA vport
  context, and the PF keeps the admin values in
  `mdev->priv.sriov.vfs_ctx`. Whether they survive `sriov_numvfs`
  going to 0 and back, which the harness does between SAVE and LOAD,
  is to be checked.

Test machine: two ConnectX-7 ports in InfiniBand mode, ACTIVE at LIDs 1
and 2, with OpenSM running locally with `virt_enabled 2`. PF
`0000:08:00.0` has 8 VFs available.
