#!/bin/sh
#
# One relcheck run between two devices on USB ADB: the host on one, the guest
# on the other, the guest reaching the host at ADDRESS (its LAN address, or
# its delaylink tunnel address for a simulated internet link).
#
#   relpair.sh HOST_SERIAL GUEST_SERIAL ADDRESS kcp|enet [LABEL [SIZES...]]
#
# ADDRESS "punch" is for two devices on different networks: each asks a STUN
# server ($RC_STUN, default stun.cloudflare.com:3478) from its relcheck socket
# what it looks like from the internet, this script reads both answers and
# hands each side the other's (the rendezvous a server will do), and both
# send at once to open their routers.
#
# Environment RC_* (see shim/test/relcheck.c) is passed to both sides. The
# binary is pushed from shim/test/relcheck-aarch64 (build: see relcheck.c's
# header). Logs land in testing/results/internet/<time>-<label>-<transport>/;
# the "result" lines are printed, prefixed with the label.
set -eu
HERE=$(CDPATH= cd -- "$(dirname -- "$0")" && pwd)
ROOT=$(CDPATH= cd -- "$HERE/../.." && pwd)
[ $# -ge 4 ] || { sed -n '3,18p' "$0" >&2; exit 2; }
H=$1 G=$2 ADDR=$3 T=$4 LABEL=${5:-run}
shift 4; [ $# -gt 0 ] && shift
SIZES="$*"
BIN=$ROOT/shim/test/relcheck-aarch64
[ -x "$BIN" ] || { echo "missing $BIN" >&2; exit 2; }
OUT=$ROOT/testing/results/internet/$(date +%Y%m%d-%H%M%S)-$LABEL-$T
mkdir -p "$OUT"
PEERFILE=/tmp/relcheck-peer
if [ "$ADDR" = punch ]; then
	export RC_STUN=${RC_STUN:-stun.cloudflare.com:3478} RC_PEER_FILE=$PEERFILE
fi
ENVS=$(env | grep '^RC_' | tr '\n' ' ' || true)
PORT=$((47400 + $$ % 200))
for d in "$H" "$G"; do
	adb -s "$d" push "$BIN" /tmp/relcheck >/dev/null
	adb -s "$d" shell "rm -f $PEERFILE"
done
adb -s "$H" shell "$ENVS /tmp/relcheck host $PORT $T $SIZES" > "$OUT/host.log" 2>&1 &
hp=$!
sleep 1
if [ "$ADDR" = punch ]; then
	adb -s "$G" shell "$ENVS /tmp/relcheck guest 0.0.0.0 $PORT $T" > "$OUT/guest.log" 2>&1 &
	gp=$!
	mapped() { sed -n 's/^stun: mapped \([0-9.]*\) \([0-9]*\).*/\1 \2/p' "$1" | head -1; }
	i=0
	while [ $i -lt 100 ]; do
		hm=$(mapped "$OUT/host.log") gm=$(mapped "$OUT/guest.log")
		[ -n "$hm" ] && [ -n "$gm" ] && break
		grep -q '^stun: no answer\|^stun: cannot' "$OUT/host.log" "$OUT/guest.log" && break
		sleep 0.2; i=$((i + 1))
	done
	if [ -n "${hm:-}" ] && [ -n "${gm:-}" ]; then
		echo "punch: host is $hm, guest is $gm" | tee "$OUT/punch"
		adb -s "$H" shell "echo '$gm' > $PEERFILE"
		adb -s "$G" shell "echo '$hm' > $PEERFILE"
	else
		echo "punch: no STUN mapping from both sides; see $OUT" >&2
	fi
	wait $gp || true
else
	adb -s "$G" shell "$ENVS /tmp/relcheck guest $ADDR $PORT $T" > "$OUT/guest.log" 2>&1 || true
fi
wait $hp || true
echo "$ENVS" > "$OUT/env"
grep '^result ' "$OUT/host.log" | sed "s/^result /result label=$LABEL /" || { echo "no results; see $OUT" >&2; exit 1; }
