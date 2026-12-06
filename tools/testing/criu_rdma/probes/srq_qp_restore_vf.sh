#!/usr/bin/env bash
# SPDX-License-Identifier: GPL-2.0
#
# Restores an RC QP on a basic SRQ across SAVE_VHCA_STATE /
# LOAD_VHCA_STATE in one process, without CRIU, and sends through it:
# srq_qp_restore_vf_holder creates the objects on VF $SRC_VF, this
# script SAVEs that VF, LOADs the image onto VF $DST_VF and binds it,
# and the same holder restores them there and drives traffic through
# them. See the holder for the checks.
#
# The restored QPs keep the source's address vector, so both VFs get the
# same MAC (set from the PF before they bind) and the same IP, whose
# RoCE v2 GID must land at the same index on both. The source is parked
# with SUSPEND_VHCA before SAVE, as the CRIU plugin does, so that it takes
# none of the destination's traffic for that MAC, and RESUME_VHCA revives
# it before the holder frees its objects. (SAVE's keep_suspended would
# leave it parked where RESUME_VHCA cannot see it, and every command to
# it would then time out.) No RECYCLE_VF or SET_VF_UUID is issued.
#
# Usage (as root):
#   PF=0000:08:00.0 tools/testing/criu_rdma/probes/srq_qp_restore_vf.sh
#
# Environment:
#   PF            PF BDF (default 0000:08:00.0); refuses if it has VFs
#   SRC_VF        VF the objects are created on (default 0)
#   DST_VF        VF they are restored on (default 1)
#   IP            address given to both VF netdevs (default 192.168.252.10)
#   MAC           MAC given to both VFs (default 02:00:00:fc:00:10)
#   TOOL          mlx5_vfmig CLI (default ../tools/mlx5_vfmig)
#   HOLDER        default ./srq_qp_restore_vf_holder
#   BIND_TIMEOUT  seconds to wait for a VF probe (default 90)
#   KEEP          1: leave the VFs and the work dir in place on exit
#
# Exit 0 on PASS, 1 on FAIL, 2 on setup errors. Functional only; no
# timing.

set -uo pipefail

HERE="$(cd "$(dirname "${BASH_SOURCE[0]}")" && pwd)"
PF="${PF:-0000:08:00.0}"
SRC_VF="${SRC_VF:-0}"
DST_VF="${DST_VF:-1}"
IP="${IP:-192.168.252.10}"
MAC="${MAC:-02:00:00:fc:00:10}"
TOOL="${TOOL:-$HERE/../tools/mlx5_vfmig}"
HOLDER_BIN="${HOLDER:-$HERE/srq_qp_restore_vf_holder}"
BIND_TIMEOUT="${BIND_TIMEOUT:-90}"
KEEP="${KEEP:-0}"

PF_DEV="/sys/bus/pci/devices/$PF"
PF_NET="$(ls "$PF_DEV/net" 2>/dev/null | head -1)"
NUM_VFS=$(( (SRC_VF > DST_VF ? SRC_VF : DST_VF) + 1 ))
W=""
SRIOV_TOUCHED=0
SRC_SUSPENDED=0
HOLDER_STUCK=0
HOLDER_CHILD=""		# bash unsets HOLDER_PID once the coproc exits
MARK="srq_qp_restore_vf.$$"

note() { printf '  %s\n' "$*"; }
sect() { printf '\n== %s ==\n' "$*"; }
setup_fail() { echo "SETUP: $*" >&2; exit 2; }

cleanup() {
	[[ -n "${HOLDER_CHILD:-}" ]] && kill -KILL "$HOLDER_CHILD" 2>/dev/null &&
		! holder_exits && HOLDER_STUCK=1
	[[ "$SRC_SUSPENDED" == 1 ]] && "$TOOL" "$PF" resume_vhca "$SRC_VF" >/dev/null 2>&1
	if [[ "$HOLDER_STUCK" == 1 ]]; then
		echo "  holder stuck in the kernel: VFs left provisioned; work dir $W"
		return
	fi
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

# 0 once the holder has exited (a zombie counts). Otherwise its kernel stack
# and a blocked-task dump go to $W/hung.txt and this returns 1, so that the
# cleanup does not remove VFs a wedged task still holds.
holder_exits() {
	local st
	for _ in $(seq 1 300); do
		st="$(awk '{ print $3 }' "/proc/$HOLDER_CHILD/stat" 2>/dev/null)"
		[[ -z "$st" || "$st" == Z ]] && return 0
		sleep 0.1
	done
	{
		echo "holder $HOLDER_CHILD state $st wchan $(cat "/proc/$HOLDER_CHILD/wchan")"
		cat "/proc/$HOLDER_CHILD/stack"
		echo w >/proc/sysrq-trigger
		sleep 1
		klog | tail -400
	} >"$W/hung.txt" 2>&1
	echo "  holder did not exit; stacks in $W/hung.txt:"
	sed -n '1,30p' "$W/hung.txt" | sed 's/^/    /'
	return 1
}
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

wait_netdev() {
	for _ in $(seq 1 100); do
		ls "/sys/bus/pci/devices/$1/net" 2>/dev/null | head -1 | grep . && return 0
		sleep 0.1
	done
	return 1
}

wait_active() {
	for _ in $(seq 1 100); do
		[[ "$(cat "/sys/class/infiniband/$1/ports/1/state" 2>/dev/null)" == *ACTIVE* ]] &&
			return 0
		sleep 0.1
	done
	return 1
}

# The RoCE v2 GID index of $IP on <ibdev>.
gid_index() {
	local IFS=. p="/sys/class/infiniband/$1/ports/1" want g i
	set -- $IP
	want="$(printf '0000:0000:0000:0000:0000:ffff:%02x%02x:%02x%02x' "$1" "$2" "$3" "$4")"
	for _ in $(seq 1 100); do
		for g in "$p"/gids/*; do
			i="${g##*/}"
			[[ "$(cat "$g" 2>/dev/null)" == "$want" &&
			   "$(cat "$p/gid_attrs/types/$i" 2>/dev/null)" == "RoCE v2" ]] &&
				{ echo "$i"; return 0; }
		done
		sleep 0.1
	done
	return 1
}

# Give <bdf>'s netdev $IP and wait for <ibdev>'s port and GID; prints the index.
net_up() {
	local net
	net="$(wait_netdev "$1")" || setup_fail "no netdev for $1"
	ip link set "$net" up || setup_fail "link up $net"
	ip addr add "$IP/24" dev "$net" || setup_fail "ip $IP on $net"
	wait_active "$2" || setup_fail "$2's port not ACTIVE"
	gid_index "$2" || setup_fail "no RoCE v2 GID for $IP on $2"
}

# Relay the holder's output until a line equal to <stop>; 1 if it ended first.
relay_until() {
	local line
	while IFS= read -r line <&"${HOLDER[0]}"; do
		echo "$line"
		[[ "$line" == "$1" ]] && return 0
	done
	return 1
}

[[ "$EUID" -eq 0 ]] || setup_fail "must run as root"
[[ -x "$TOOL" ]] || setup_fail "missing $TOOL -- make -C $HERE/.."
[[ -x "$HOLDER_BIN" ]] || setup_fail "missing $HOLDER_BIN -- make -C $HERE/.. probes"
[[ -e "/dev/mlx5_vfmig/$PF" ]] ||
	setup_fail "missing /dev/mlx5_vfmig/$PF (mlx5_core without vfmig?)"
[[ -n "$PF_NET" ]] || setup_fail "PF $PF has no netdev (needed to set the VF MAC)"
[[ "$SRC_VF" != "$DST_VF" ]] || setup_fail "SRC_VF and DST_VF must differ"
[[ "$(cat "$PF_DEV/sriov_numvfs")" == 0 ]] || setup_fail "PF $PF already has VFs"
W="$(mktemp -d /var/tmp/srq_qp_restore_vf.XXXXXX)"
echo "$MARK" >/dev/kmsg

sect "VFs: provision, MAC $MAC on $SRC_VF and $DST_VF, track both, bind $SRC_VF"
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
	ip link set "$PF_NET" vf "$vf" mac "$MAC" || setup_fail "MAC of VF $vf"
	"$TOOL" "$PF" set_tracked "$vf" 1 >/dev/null || setup_fail "set_tracked $vf"
	"$TOOL" "$PF" enable_migratable "$vf" >/dev/null || setup_fail "enable_migratable $vf"
done
bind_vf "$SRC_BDF" || setup_fail "source VF $SRC_BDF did not bind"
SRC_IB="$(wait_ibdev "$SRC_BDF")" || setup_fail "no ibdev for $SRC_BDF"
IDX="$(net_up "$SRC_BDF" "$SRC_IB")" || exit 2
note "source $SRC_BDF ($SRC_IB), GID index $IDX for $IP; destination $DST_BDF"

sect "holder on $SRC_IB"
coproc HOLDER { exec "$HOLDER_BIN" "$SRC_IB" "$IDX" 2>&1; }
HOLDER_CHILD="$HOLDER_PID"
relay_until READY || setup_fail "holder did not get ready"

sect "SUSPEND and SAVE VF $SRC_VF, LOAD VF $DST_VF, bind it"
"$TOOL" "$PF" suspend_vhca "$SRC_VF" >/dev/null || setup_fail "suspend_vhca $SRC_VF"
SRC_SUSPENDED=1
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
DST_IDX="$(net_up "$DST_BDF" "$DST_IB")" || exit 2
[[ "$DST_IDX" == "$IDX" ]] ||
	setup_fail "$IP is GID $DST_IDX on $DST_IB but $IDX on the source"
note "saved $(stat -c %s "$W/vf.blob") bytes; destination $DST_BDF is $DST_IB, GID $DST_IDX"

echo "$DST_IB" >&"${HOLDER[1]}"
if relay_until RESUME; then
	"$TOOL" "$PF" resume_vhca "$SRC_VF" | sed 's/^/  /' || echo "  resume_vhca $SRC_VF failed"
	SRC_SUSPENDED=0
	echo go >&"${HOLDER[1]}"
	relay_until "(the holder's end)"
fi
holder_exits || { HOLDER_STUCK=1; exit 1; }
wait "$HOLDER_CHILD"
rc=$?
HOLDER_CHILD=""
if (( rc == 1 )); then
	klog | grep -E "$DST_BDF|$SRC_BDF" | grep -iE 'srq|rmp|qp|cq|vfmig' | tail -20 |
		sed 's/^/  dmesg: /'
fi
exit "$rc"
