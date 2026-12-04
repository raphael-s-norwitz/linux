#!/usr/bin/env bash
# SPDX-License-Identifier: GPL-2.0
#
# Restores basic SRQs across SAVE_VHCA_STATE / LOAD_VHCA_STATE in one
# process, without CRIU: srq_restore_vf_holder creates them on VF
# $SRC_VF, this script SAVEs that VF, LOADs the image onto VF $DST_VF and
# binds it, and the same holder restores them there. See the holder for
# the checks.
#
# Both VFs are tracked with the same IOVA window before the source binds,
# so they need separate IOMMU groups. The source stays bound and running
# throughout; no RECYCLE_VF or SET_VF_UUID is issued.
#
# Usage (as root):
#   PF=0000:08:00.0 tools/testing/criu_rdma/probes/srq_restore_vf.sh
#
# Environment:
#   PF            PF BDF (default 0000:08:00.0); refuses if it has VFs
#   SRC_VF        VF the SRQs are created on (default 0)
#   DST_VF        VF they are restored on (default 1)
#   TOOL          mlx5_vfmig CLI (default ../tools/mlx5_vfmig)
#   HOLDER        default ./srq_restore_vf_holder
#   BIND_TIMEOUT  seconds to wait for a VF probe (default 90)
#   KEEP          1: leave the VFs and the work dir in place on exit
#
# Exit 0 on PASS, 1 on FAIL, 2 on setup errors.

set -uo pipefail

HERE="$(cd "$(dirname "${BASH_SOURCE[0]}")" && pwd)"
PF="${PF:-0000:08:00.0}"
SRC_VF="${SRC_VF:-0}"
DST_VF="${DST_VF:-1}"
TOOL="${TOOL:-$HERE/../tools/mlx5_vfmig}"
HOLDER_BIN="${HOLDER:-$HERE/srq_restore_vf_holder}"
BIND_TIMEOUT="${BIND_TIMEOUT:-90}"
KEEP="${KEEP:-0}"

PF_DEV="/sys/bus/pci/devices/$PF"
NUM_VFS=$(( (SRC_VF > DST_VF ? SRC_VF : DST_VF) + 1 ))
W=""
HOLDER_PID=""
SRIOV_TOUCHED=0
MARK="srq_restore_vf.$$"

note() { printf '  %s\n' "$*"; }
sect() { printf '\n== %s ==\n' "$*"; }
setup_fail() { echo "SETUP: $*" >&2; exit 2; }

cleanup() {
	[[ -n "$HOLDER_PID" ]] && kill -KILL "$HOLDER_PID" 2>/dev/null
	if [[ "$KEEP" == 1 ]]; then
		echo "  [keep] VFs left provisioned; work dir $W"
		return
	fi
	if [[ "$SRIOV_TOUCHED" == 1 ]]; then
		echo 0 >"$PF_DEV/sriov_numvfs" 2>/dev/null
		echo 1 >"$PF_DEV/sriov_drivers_autoprobe" 2>/dev/null
	fi
	[[ -n "$W" ]] && rm -rf "$W"
}
trap cleanup EXIT

klog() { dmesg | sed -n "/$MARK/,\$p"; }
vf_bdf() { basename "$(readlink "$PF_DEV/virtfn$1")"; }
iommu_group_of() { basename "$(readlink "/sys/bus/pci/devices/$1/iommu_group")"; }

ensure_dma_domain() {
	local t="/sys/bus/pci/devices/$1/iommu_group/type"
	[[ -e "$t" ]] || setup_fail "$1 has no IOMMU group (IOMMU disabled?)"
	case "$(cat "$t")" in
	DMA|DMA-FQ) ;;
	identity) echo DMA >"$t" || setup_fail "could not switch $1's IOMMU group to DMA" ;;
	*) setup_fail "$1's IOMMU group type '$(cat "$t")' is not a DMA domain" ;;
	esac
}

# Bind with a bounded wait: a wedged probe holds the device lock and never
# returns, so the bind write runs in the background.
bind_vf() {
	local bdf="$1" started bg
	echo mlx5_core >"/sys/bus/pci/devices/$bdf/driver_override"
	( echo "$bdf" >/sys/bus/pci/drivers/mlx5_core/bind ) >/dev/null 2>&1 &
	bg=$!
	started=$(date +%s)
	while :; do
		[[ -e "/sys/bus/pci/devices/$bdf/driver" ]] && { wait "$bg" 2>/dev/null; return 0; }
		if ! kill -0 "$bg" 2>/dev/null; then
			sleep 0.2
			[[ -e "/sys/bus/pci/devices/$bdf/driver" ]]
			return
		fi
		(( $(date +%s) - started >= BIND_TIMEOUT )) && return 2
		sleep 0.5
	done
}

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

[[ "$EUID" -eq 0 ]] || setup_fail "must run as root"
[[ -x "$TOOL" ]] || setup_fail "missing $TOOL -- make -C $HERE/.."
[[ -x "$HOLDER_BIN" ]] || setup_fail "missing $HOLDER_BIN -- make -C $HERE/.. probes"
[[ -e "/dev/mlx5_vfmig/$PF" ]] ||
	setup_fail "missing /dev/mlx5_vfmig/$PF (mlx5_core without vfmig?)"
[[ "$SRC_VF" != "$DST_VF" ]] || setup_fail "SRC_VF and DST_VF must differ"
[[ "$(cat "$PF_DEV/sriov_numvfs")" == 0 ]] || setup_fail "PF $PF already has VFs"
W="$(mktemp -d /var/tmp/srq_restore_vf.XXXXXX)"
echo "$MARK" >/dev/kmsg

sect "VFs: provision, track $SRC_VF and $DST_VF, bind $SRC_VF"
SRIOV_TOUCHED=1
echo 0 >"$PF_DEV/sriov_drivers_autoprobe"
echo "$NUM_VFS" >"$PF_DEV/sriov_numvfs" || setup_fail "sriov_numvfs $NUM_VFS"
for _ in $(seq 1 100); do [[ -e "$PF_DEV/virtfn$((NUM_VFS - 1))" ]] && break; sleep 0.1; done
SRC_BDF="$(vf_bdf "$SRC_VF")"
DST_BDF="$(vf_bdf "$DST_VF")"
[[ "$(iommu_group_of "$SRC_BDF")" != "$(iommu_group_of "$DST_BDF")" ]] ||
	setup_fail "$SRC_BDF and $DST_BDF share an IOMMU group"
for vf in "$SRC_VF" "$DST_VF"; do
	ensure_dma_domain "$(vf_bdf "$vf")"
	"$TOOL" "$PF" set_tracked "$vf" 1 >/dev/null || setup_fail "set_tracked $vf"
	"$TOOL" "$PF" enable_migratable "$vf" >/dev/null || setup_fail "enable_migratable $vf"
done
bind_vf "$SRC_BDF" || setup_fail "source VF $SRC_BDF did not bind"
SRC_IB="$(wait_ibdev "$SRC_BDF")" || setup_fail "no ibdev for $SRC_BDF"
note "source $SRC_BDF ($SRC_IB), destination $DST_BDF"

sect "holder on $SRC_IB"
coproc HOLDER { exec "$HOLDER_BIN" "$SRC_IB" 2>&1; }
ready=0
while IFS= read -r -t 60 line <&"${HOLDER[0]}"; do
	echo "$line"
	[[ "$line" == READY ]] && { ready=1; break; }
done
[[ "$ready" == 1 ]] || setup_fail "holder did not get ready"

sect "SAVE VF $SRC_VF, LOAD VF $DST_VF, bind it"
"$TOOL" "$PF" save_vhca_state "$SRC_VF" "$W/vf.blob" >/dev/null ||
	setup_fail "save_vhca_state $SRC_VF"
"$TOOL" "$PF" load_vhca_state "$DST_VF" "$W/vf.blob" >/dev/null ||
	{ klog | grep vfmig | tail -20 >&2; setup_fail "load_vhca_state $DST_VF"; }
"$TOOL" "$PF" mark_restored "$DST_VF" >/dev/null 2>&1
"$TOOL" "$PF" query_vf "$DST_VF" | grep -q 'restored=1 ' ||
	setup_fail "VF $DST_VF not latched restored after the LOAD"
rc=0; bind_vf "$DST_BDF" || rc=$?
if (( rc != 0 )); then
	klog | grep vfmig | tail -20 >&2
	setup_fail "VF $DST_BDF did not bind (rc=$rc)"
fi
DST_IB="$(wait_ibdev "$DST_BDF")" || setup_fail "no ibdev for $DST_BDF"
note "saved $(stat -c %s "$W/vf.blob") bytes; destination $DST_BDF is $DST_IB"

echo "$DST_IB" >&"${HOLDER[1]}"
while IFS= read -r line <&"${HOLDER[0]}"; do
	echo "$line"
done
wait "$HOLDER_PID"
rc=$?
HOLDER_PID=""
if (( rc == 1 )); then
	klog | grep -E "$DST_BDF|$SRC_BDF" | grep -iE 'srq|rmp|vfmig' | tail -20 |
		sed 's/^/  dmesg: /'
fi
exit "$rc"
