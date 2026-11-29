#!/bin/sh
# The input delay follows a LAN link during play when both builds have the
# delay switch (NPF_DELAY_SWITCH): two harnesses with the real shim and the
# fake core over a loopback shaped by netem, whose shaping changes
# mid-session.
#
#   ./adapt.sh
#
# Cases:
#   lower      150 ms each way, then 10 ms: the handshake sizes from the worst
#              round trip, then the host lowers it at a frame both agree
#   raise      10 ms, then 150 ms: raised the same way; the frames a rise
#              leaves unscheduled play neutral on both
#   no-adapt   the lower link with a guest that sends no features, as v1.1.0
#              (NETLINK_TEST_FEATURES=legacy): the delay stays where the
#              handshake put it (compat.sh plays the real v1.1.0)
# Each must stay in sync with no resync. Skipped where unshare or netem is
# unavailable.

set -u
cd "$(dirname "$0")"

CC="${CC:-cc}"
FRAMES="${FRAMES:-4500}"
FRAME_MS="${FRAME_MS:-5}"
OUT=$(mktemp -d)
PORT=${PORT:-$((44000 + ($$ % 15000)))}
cleanup() {
	if [ -n "${KEEP_TEST_OUTPUT:-}" ]; then echo "test logs kept at $OUT"; else rm -rf "$OUT"; fi
}
trap cleanup EXIT

echo "== the input delay follows a LAN link"
if ! command -v unshare >/dev/null || \
   ! unshare -rn sh -c 'ip link set lo up && tc qdisc add dev lo root netem loss 0% && tc qdisc del dev lo root' 2>/dev/null; then
	echo "  SKIP unshare/netem unavailable"
	exit 0
fi
(cd .. && make native >/dev/null 2>&1) || { echo "  FAIL shim build"; exit 1; }
$CC fake_core.c -o "$OUT/fake_libretro.so" -shared -fPIC -I../include -O0 -std=gnu99 || exit 1
$CC harness.c   -o "$OUT/harness"          -I../include -O0 -std=gnu99 -ldl || exit 1
SHIM=../../bin/native/netplay_shim.so

cat > "$OUT/pair.sh" <<'EOF'
#!/bin/sh
ip link set lo up || exit 3
tc qdisc add dev lo root netem $NETEM || exit 3
( sleep "$NETEM_AT"; tc qdisc change dev lo root netem $NETEM_LATER ) &
# As the app writes it: the delay measured, the session's value the floor.
for role in host client; do
	{
		printf 'role=%s\nport=%s\nmode=netplay\ninput_delay=5\ninput_delay_auto=1\n' "$role" "$P_PORT"
		[ "$role" = client ] && printf 'peer=127.0.0.1\n'
	} > "$P_OUT/$P_LABEL-$role.session"
done
env NETPLAY_DELAY_ADAPT_MS=3000 HARNESS_BUTTONS=17 FAKE_STATE_INPUTS=1 NETPLAY_REAL_CORE="$P_OUT/fake_libretro.so" \
	NETPLAY_SESSION="$P_OUT/$P_LABEL-host.session" \
	"$P_OUT/harness" "$P_SHIM" "$P_FRAMES" "$P_FRAME_MS" > "$P_OUT/$P_LABEL-host.log" 2>&1 &
h=$!
sleep 0.5
env $P_GUEST_ENV NETPLAY_DELAY_ADAPT_MS=3000 HARNESS_BUTTONS=34 FAKE_STATE_INPUTS=1 NETPLAY_REAL_CORE="$P_OUT/fake_libretro.so" \
	NETPLAY_SESSION="$P_OUT/$P_LABEL-client.session" \
	"$P_OUT/harness" "$P_SHIM" "$P_FRAMES" "$P_FRAME_MS" > "$P_OUT/$P_LABEL-client.log" 2>&1 &
c=$!
wait $h; wait $c
EOF

pair() { # <label> <first netem> <later netem> <guest env>
	P_LABEL=$1 NETEM=$2 NETEM_LATER=$3 NETEM_AT=8 P_GUEST_ENV=$4 P_OUT=$OUT P_SHIM=$SHIM P_PORT=$PORT \
	P_FRAMES=$FRAMES P_FRAME_MS=$FRAME_MS unshare -rn sh "$OUT/pair.sh"
	PORT=$((PORT + 2))
}

fail=0
say() { if [ "$1" -eq 0 ]; then echo "  ok   $2"; else echo "  FAIL $2"; fail=1; fi; }
switch_of() { sed -n 's/.*input delay \([0-9]*\) -> \([0-9]*\) at frame \([0-9]*\).*/\1 \2 \3/p' "$OUT/$1.log" | head -1; }
in_sync() {
	! grep -q DESYNC "$OUT/$1-host.log" "$OUT/$1-client.log" &&
		[ "$(grep -c 'authoritative resync [2-9]' "$OUT/$1-host.log")" -eq 0 ] &&
		[ "$(grep -c 'in sync at frame' "$OUT/$1-client.log")" -ge 3 ]
}

for dir in lower raise; do
	if [ $dir = lower ]; then first="delay 150ms" later="delay 10ms"; else first="delay 10ms" later="delay 150ms"; fi
	pair $dir "$first" "$later" ''
	hs=$(switch_of $dir-host) gs=$(switch_of $dir-client)
	from=$(echo "$hs" | cut -d' ' -f1) to=$(echo "$hs" | cut -d' ' -f2)
	moved=1
	if [ -n "$hs" ]; then
		if [ $dir = lower ]; then [ "$to" -lt "$from" ] && moved=0
		else [ "$to" -gt "$from" ] && moved=0; fi
	fi
	[ -n "$hs" ] && [ "$hs" = "$gs" ] && [ $moved -eq 0 ]
	say $? "link $dir: both switched delay at the same frame (${hs:-no switch}; guest ${gs:-none})"
	in_sync $dir && grep -q "pacing:.*delay ${to:-x}\$" "$OUT/$dir-client.log"
	say $? "and kept playing in sync at delay ${to:-?} with no resync"
done

pair no-adapt "delay 150ms" "delay 10ms" 'NETLINK_TEST_FEATURES=legacy'
start=$(sed -n 's/.*agreed input delay \([0-9]*\).*/\1/p' "$OUT/no-adapt-host.log" | head -1)
[ -z "$(switch_of no-adapt-host)" ] && [ -n "$start" ] && in_sync no-adapt &&
	grep -q "pacing:.*delay $start\$" "$OUT/no-adapt-client.log"
say $? "with a legacy guest the delay stays at the handshake's ${start:-?}, in sync"
grep -q 'peer features 00000000, a legacy build' "$OUT/no-adapt-host.log"
say $? "and the host saw a legacy build"

[ "$fail" -eq 0 ] && echo PASS || echo FAIL
exit $fail
