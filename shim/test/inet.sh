#!/bin/sh
# netlink over the internet transport (transport=enet, shim/inet.c): two
# harnesses loading the real shim and the fake core, paired through the
# encrypted pipe on loopback, netlink's stream bridged over ENet and its
# input datagrams sealed beside it.
#
#   ./inet.sh
#
# Checks: a shared-screen session completes in sync with each side's buttons
# reaching the other; inputs crossed as sealed datagrams, not the stream; and
# a guest with a wrong passkey is refused and never connects.

set -u
cd "$(dirname "$0")"

CC="${CC:-cc}"
FRAMES="${FRAMES:-1200}"
FRAME_MS="${FRAME_MS:-5}"
OUT=$(mktemp -d)
PORT=${PORT:-$((43000 + ($$ % 15000)))}
cleanup() {
	if [ -n "${KEEP_TEST_OUTPUT:-}" ]; then echo "test logs kept at $OUT"; else rm -rf "$OUT"; fi
}
trap cleanup EXIT

echo "== netlink over ENet through the encrypted pipe"
(cd .. && make native >/dev/null 2>&1) || { echo "  FAIL shim build"; exit 1; }
$CC fake_core.c -o "$OUT/fake_libretro.so" -shared -fPIC -I../include -O0 -std=gnu99
$CC harness.c   -o "$OUT/harness"          -I../include -O0 -std=gnu99 -ldl
SHIM=../../bin/native/netplay_shim.so

pair() { # <label> <guest passkey> <frames>
	label=$1 guest_key=$2 frames=$3
	printf 'role=host\nport=%s\nmode=netplay\ninput_delay=8\ntransport=enet\ninet_passkey=UDLRABXY\ninet_room=4821\n' \
		"$PORT" > "$OUT/$label-host.session"
	printf 'role=client\nport=%s\nmode=netplay\ninput_delay=8\ntransport=enet\ninet_passkey=%s\ninet_room=4821\ninet_peer=127.0.0.1:%s\n' \
		"$PORT" "$guest_key" "$PORT" > "$OUT/$label-client.session"
	HARNESS_BUTTONS=17 NETPLAY_REAL_CORE="$OUT/fake_libretro.so" NETPLAY_SESSION="$OUT/$label-host.session" \
		"$OUT/harness" "$SHIM" "$frames" "$FRAME_MS" > "$OUT/$label-host.log" 2>&1 &
	h=$!
	sleep 0.5
	HARNESS_BUTTONS=34 NETPLAY_REAL_CORE="$OUT/fake_libretro.so" NETPLAY_SESSION="$OUT/$label-client.session" \
		"$OUT/harness" "$SHIM" "$frames" "$FRAME_MS" > "$OUT/$label-client.log" 2>&1 &
	c=$!
	wait $h; wait $c
	PORT=$((PORT + 2))
}

fail=0
say() { if [ "$1" -eq 0 ]; then echo "  ok   $2"; else echo "  FAIL $2"; fail=1; fi; }

pair good UDLRABXY "$FRAMES"
grep -q '\[inet\] connected over ENet' "$OUT/good-host.log" && grep -q '\[inet\] connected over ENet' "$OUT/good-client.log"
say $? "both sides pair through the pipe and connect over ENet"
grep -q 'transport=enet' "$OUT/good-client.log"; say $? "the session asked for transport=enet"
ports=$(grep -l "core:ports p0=17 p1=34" "$OUT/good-host.log" "$OUT/good-client.log" | wc -l)
[ "$ports" -eq 2 ]; say $? "each side's buttons reach the other (p0=17 p1=34 on both)"
frames=$(sed -n 's/.*session totals: \([0-9]*\) frames.*/\1/p' "$OUT/good-host.log" | tail -1)
[ "${frames:-0}" -ge $((FRAMES * 3 / 4)) ]; say $? "the session ran ${frames:-0} of $FRAMES frames"
! grep -q DESYNC "$OUT/good-host.log" "$OUT/good-client.log"; say $? "no desync"
grep -q 'in sync at frame\|consoles agree\|checkpoint promoted' "$OUT/good-client.log"; say $? "the state checks agreed"
dg=$(sed -n 's/.*datagrams \([0-9]*\) out, \([0-9]*\) in.*/\1 \2/p' "$OUT/good-client.log" | head -1)
[ -n "$dg" ] && [ "${dg% *}" -gt 100 ] && [ "${dg#* }" -gt 100 ]
say $? "inputs crossed as sealed datagrams outside ENet ($dg out/in on the guest)"

pair wrong UDLRABXX 300
grep -q 'passkey refused' "$OUT/wrong-client.log"; say $? "a wrong passkey is refused"
! grep -q 'connected over ENet' "$OUT/wrong-host.log" "$OUT/wrong-client.log"; say $? "and nothing connects"

if [ $fail -ne 0 ]; then
	for f in "$OUT"/good-*.log; do echo "--- $f"; grep -E '\[inet\]|netlink|DESYNC' "$f" | head -20; done
fi
[ $fail -eq 0 ] && echo PASS || echo FAIL
exit $fail
