#!/usr/bin/env bash
# SPDX-License-Identifier: GPL-2.0
#
# Runs qp_sq_state_probe on a migratable VF, the kind of function a dump
# queries, instead of on the PF. Creates one VF on $PF, tracked and
# migratable in a DMA IOMMU domain as the migration probes set it up,
# binds mlx5_core, and runs the probe on the VF's default GID (index 0).
# The self-loop QPs need no link and no IP address.
#
#   sudo tools/testing/criu_rdma/probes/qp_sq_state_vf.sh
#
# Exit status is the probe's: 0 if some rule separates an RNR-held send
# from an idle QP, 1 if none does, 2 on setup errors. Functional only; no
# timing. SR-IOV on $PF is reset at the end.

set -uo pipefail

PF="${PF:-0000:08:00.0}"
HERE="$(cd "$(dirname "${BASH_SOURCE[0]}")" && pwd)"
VFMIG_TOOL="${VFMIG_TOOL:-$HERE/../tools/mlx5_vfmig}"
PROBE="$HERE/qp_sq_state_probe"
MAC=02:00:00:fb:00:20

PF_DEV="/sys/bus/pci/devices/$PF"
PF_NET="$(ls "$PF_DEV/net" | head -1)"

cleanup() {
	echo 0 >"$PF_DEV/sriov_numvfs" 2>/dev/null
	echo 1 >"$PF_DEV/sriov_drivers_autoprobe" 2>/dev/null
}

[[ "$EUID" -eq 0 ]] || { echo "run as root"; exit 2; }
for f in "$PROBE" "$VFMIG_TOOL"; do [[ -x "$f" ]] || { echo "missing $f"; exit 2; }; done
[[ "$(cat "$PF_DEV/sriov_numvfs")" == 0 ]] ||
	{ echo "$PF already has VFs; not touching them"; exit 2; }
trap cleanup EXIT
echo 1 >/sys/bus/auxiliary/drivers_autoprobe

wait_ibdev() {
	local ib
	for _ in $(seq 1 100); do
		for ib in /sys/class/infiniband/*; do
			[[ "$(basename "$(readlink -f "$ib/device")")" == "$1" ]] &&
				{ basename "$ib"; return 0; }
		done
		sleep 0.1
	done
	return 1
}
wait_gid0() {
	local g="/sys/class/infiniband/$1/ports/1/gids/0"
	for _ in $(seq 1 100); do
		[[ "$(cat "$g" 2>/dev/null)" != 0000:0000:0000:0000:* ]] && return 0
		sleep 0.1
	done
	return 1
}

echo 0 >"$PF_DEV/sriov_drivers_autoprobe"
echo 1 >"$PF_DEV/sriov_numvfs" || { echo "cannot create a VF on $PF"; exit 2; }
BDF="$(readlink "$PF_DEV/virtfn0" | xargs basename)"
t="/sys/bus/pci/devices/$BDF/iommu_group/type"
case "$(cat "$t")" in DMA|DMA-FQ) ;; *) echo DMA >"$t" ;; esac
ip link set "$PF_NET" vf 0 mac "$MAC"
"$VFMIG_TOOL" "$PF" set_tracked 0 1 >/dev/null || { echo "set_tracked failed"; exit 2; }
"$VFMIG_TOOL" "$PF" enable_migratable 0 >/dev/null || { echo "enable_migratable failed"; exit 2; }
echo mlx5_core >"/sys/bus/pci/devices/$BDF/driver_override"
echo "$BDF" >/sys/bus/pci/drivers/mlx5_core/bind
IB="$(wait_ibdev "$BDF")" || { echo "no ib device for VF $BDF"; exit 2; }
wait_gid0 "$IB" || { echo "$IB has no GID 0"; exit 2; }
echo "== VF 0 of $PF: $BDF $IB, GID 0 $(cat "/sys/class/infiniband/$IB/ports/1/gids/0")"

"$PROBE" "$IB" 0
rc=$?
echo "probe exit $rc; SR-IOV on $PF is reset on exit"
exit "$rc"
