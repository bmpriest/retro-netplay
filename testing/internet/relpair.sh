#!/bin/sh
#
# One relcheck run between two devices on USB ADB: the host on one, the guest
# on the other, the guest reaching the host at ADDRESS (its LAN address, or
# its delaylink tunnel address for a simulated internet link).
#
#   relpair.sh HOST_SERIAL GUEST_SERIAL ADDRESS kcp|enet [LABEL [SIZES...]]
#
# Environment RC_* (see shim/test/relcheck.c) is passed to both sides. The
# binary is pushed from shim/test/relcheck-aarch64 (build: see relcheck.c's
# header). Logs land in testing/results/internet/<time>-<label>-<transport>/;
# the "result" lines are printed, prefixed with the label.
set -eu
HERE=$(CDPATH= cd -- "$(dirname -- "$0")" && pwd)
ROOT=$(CDPATH= cd -- "$HERE/../.." && pwd)
[ $# -ge 4 ] || { sed -n '3,13p' "$0" >&2; exit 2; }
H=$1 G=$2 ADDR=$3 T=$4 LABEL=${5:-run}
shift 4; [ $# -gt 0 ] && shift
SIZES="$*"
BIN=$ROOT/shim/test/relcheck-aarch64
[ -x "$BIN" ] || { echo "missing $BIN" >&2; exit 2; }
OUT=$ROOT/testing/results/internet/$(date +%Y%m%d-%H%M%S)-$LABEL-$T
mkdir -p "$OUT"
ENVS=$(env | grep '^RC_' | tr '\n' ' ' || true)
PORT=$((47400 + $$ % 200))
for d in "$H" "$G"; do adb -s "$d" push "$BIN" /tmp/relcheck >/dev/null; done
adb -s "$H" shell "$ENVS /tmp/relcheck host $PORT $T $SIZES" > "$OUT/host.log" 2>&1 &
hp=$!
sleep 1
adb -s "$G" shell "$ENVS /tmp/relcheck guest $ADDR $PORT $T" > "$OUT/guest.log" 2>&1 || true
wait $hp || true
echo "$ENVS" > "$OUT/env"
grep '^result ' "$OUT/host.log" | sed "s/^result /result label=$LABEL /" || { echo "no results; see $OUT" >&2; exit 1; }
