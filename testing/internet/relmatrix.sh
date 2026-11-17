#!/bin/sh
#
# Run relcheck configurations between two devices and tabulate them.
#
#   relmatrix.sh HOST_SERIAL GUEST_SERIAL ADDRESS PROFILE [CONFIG...]
#
# ADDRESS is how the guest reaches the host (LAN address, or the delaylink
# tunnel's 10.99.0.1 for a simulated internet link); PROFILE labels the link.
# A CONFIG is NAME=TRANSPORT[,VAR=VALUE...], e.g.
#   kcp-cc=kcp,RC_KCP_NC=0,RC_KCP_WND=256
#   enet-chunk=enet,RC_CHUNK_KB=64
# With no CONFIG, the set below. SIZES (environment) overrides the transfer
# sizes; REPEAT=n runs each configuration n times (one row per run: single
# runs on a jittery link vary a lot). Prints rows from relpair.sh's results.
set -eu
HERE=$(CDPATH= cd -- "$(dirname -- "$0")" && pwd)
[ $# -ge 4 ] || { sed -n '3,14p' "$0" >&2; exit 2; }
H=$1 G=$2 ADDR=$3 PROFILE=$4
shift 4
[ $# -gt 0 ] || set -- \
	kcp-fast=kcp \
	kcp-cc=kcp,RC_KCP_NC=0,RC_KCP_WND=256 \
	kcp-cc-chunk=kcp,RC_KCP_NC=0,RC_KCP_WND=256,RC_CHUNK_KB=64 \
	enet=enet \
	enet-chunk=enet,RC_CHUNK_KB=64 \
	enet-chunk-bw=enet,RC_CHUNK_KB=64,RC_ENET_BW=1000000
SIZES=${SIZES:-14336 716800 4613734}
REPEAT=${REPEAT:-1}

printf '%-14s %-8s' config link
for s in $SIZES; do printf ' %10s' "${s}B ms"; done
printf ' %8s %8s %9s %9s\n' "wire" "idle p50" "busy p50" "busy max"
for c in "$@"; do
for rep in $(seq "$REPEAT"); do
	name=${c%%=*} rest=${c#*=}
	t=${rest%%,*}
	envs=
	[ "$rest" != "$t" ] && envs=$(echo "${rest#*,}" | tr ',' ' ')
	res=$(env $envs "$HERE/relpair.sh" "$H" "$G" "$ADDR" "$t" "$PROFILE-$name" $SIZES 2>&1 || true)
	printf '%-14s %-8s' "$name" "$PROFILE"
	wire=-
	for s in $SIZES; do
		ms=$(echo "$res" | sed -n "s/.* size=$s ms=\([0-9-]*\) wire=\([0-9.]*\).*/\1/p")
		w=$(echo "$res" | sed -n "s/.* size=$s ms=[0-9-]* wire=\([0-9.]*\).*/\1/p")
		[ -n "$w" ] && wire=$w
		printf ' %10s' "${ms:-fail}"
	done
	idle=$(echo "$res" | sed -n 's/.*ctl_idle_p50=\([0-9]*\).*/\1/p')
	bp=$(echo "$res" | sed -n 's/.*ctl_busy_p50=\([0-9]*\).*/\1/p')
	bm=$(echo "$res" | sed -n 's/.*ctl_busy_max=\([0-9]*\).*/\1/p')
	printf ' %8s %8s %9s %9s\n' "${wire}x" "${idle:--}" "${bp:--}" "${bm:--}"
done
done
