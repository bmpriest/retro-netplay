#!/bin/sh
# This build against a released one: the real shim of each release in
# COMPAT_RELEASES (v1.1.0 and v1.2.0 by default), built from its git tag, paired with the
# current shim in both roles over a loopback shaped by netem. Every feature
# the old build lacks (shim/netplay_features.h) must stay off, and the session
# must play in sync anyway.
#
#   ./compat.sh
#   COMPAT_RELEASES="v1.1.0 v1.2.0" ./compat.sh
#
# Each pair: rollback asked for on both sides, and a link that starts slow
# (150 ms each way) and turns fast (10 ms) 8 s in - the case where the
# current build would offer rollback and change its delay. Against a legacy
# release (no feature bits: v1.1.0) the current side must see a legacy build,
# offer no rollback and never switch the delay; against one with feature bits
# (v1.2.0) it must read them and rollback runs on both. Every pair must stay
# in sync with no resync after the first.
#
# Skipped where unshare or netem is unavailable, or a tag is missing.

set -u
cd "$(dirname "$0")"
ROOT=$(cd ../.. && pwd)

CC="${CC:-cc}"
FRAMES="${FRAMES:-3000}"
FRAME_MS="${FRAME_MS:-5}"
RELEASES="${COMPAT_RELEASES:-v1.1.0 v1.2.0}"
OUT=$(mktemp -d)
PORT=${PORT:-$((45000 + ($$ % 15000)))}
cleanup() {
	if [ -n "${KEEP_TEST_OUTPUT:-}" ]; then echo "test logs kept at $OUT"; else rm -rf "$OUT"; fi
}
trap cleanup EXIT

echo "== this build against released ones ($RELEASES)"
if ! command -v unshare >/dev/null || \
   ! unshare -rn sh -c 'ip link set lo up && tc qdisc add dev lo root netem loss 0% && tc qdisc del dev lo root' 2>/dev/null; then
	echo "  SKIP unshare/netem unavailable"
	exit 0
fi
(cd .. && make native >/dev/null 2>&1) || { echo "  FAIL shim build"; exit 1; }
$CC fake_core.c -o "$OUT/fake_libretro.so" -shared -fPIC -I../include -O0 -std=gnu99 || exit 1
$CC harness.c   -o "$OUT/harness"          -I../include -O0 -std=gnu99 -ldl || exit 1
NEW="$ROOT/bin/native/netplay_shim.so"

cat > "$OUT/pair.sh" <<'EOF'
#!/bin/sh
ip link set lo up || exit 3
tc qdisc add dev lo root netem delay 150ms || exit 3
( sleep 8; tc qdisc change dev lo root netem delay 10ms ) &
for role in host client; do
	{
		printf 'role=%s\nport=%s\nmode=netplay\ninput_delay=5\ninput_delay_auto=1\nrollback=1\n' "$role" "$P_PORT"
		[ "$role" = client ] && printf 'peer=127.0.0.1\n'
	} > "$P_OUT/$P_LABEL-$role.session"
done
env NETPLAY_DELAY_ADAPT_MS=3000 HARNESS_BUTTONS=17 FAKE_STATE_INPUTS=1 NETPLAY_REAL_CORE="$P_OUT/fake_libretro.so" \
	NETPLAY_SESSION="$P_OUT/$P_LABEL-host.session" \
	"$P_OUT/harness" "$P_HOST_SHIM" "$P_FRAMES" "$P_FRAME_MS" > "$P_OUT/$P_LABEL-host.log" 2>&1 &
h=$!
sleep 0.5
env NETPLAY_DELAY_ADAPT_MS=3000 HARNESS_BUTTONS=34 FAKE_STATE_INPUTS=1 NETPLAY_REAL_CORE="$P_OUT/fake_libretro.so" \
	NETPLAY_SESSION="$P_OUT/$P_LABEL-client.session" \
	"$P_OUT/harness" "$P_CLIENT_SHIM" "$P_FRAMES" "$P_FRAME_MS" > "$P_OUT/$P_LABEL-client.log" 2>&1 &
c=$!
wait $h; wait $c
EOF

pair() { # <label> <host shim> <client shim>
	P_LABEL=$1 P_HOST_SHIM=$2 P_CLIENT_SHIM=$3 P_OUT=$OUT P_PORT=$PORT P_FRAMES=$FRAMES \
	P_FRAME_MS=$FRAME_MS unshare -rn sh "$OUT/pair.sh"
	PORT=$((PORT + 2))
}

fail=0
say() { if [ "$1" -eq 0 ]; then echo "  ok   $2"; else echo "  FAIL $2"; fail=1; fi; }

for rel in $RELEASES; do
	if ! git -C "$ROOT" rev-parse -q --verify "refs/tags/$rel" >/dev/null; then
		echo "  SKIP $rel: no such tag"
		continue
	fi
	src="$OUT/$rel"
	mkdir -p "$src"
	git -C "$ROOT" archive "$rel" shim | tar -x -C "$src"
	if ! make -s -C "$src/shim" native >/dev/null 2>&1; then
		say 1 "$rel: its shim builds"
		continue
	fi
	OLD="$src/bin/native/netplay_shim.so"
	# Feature bits arrived after v1.1.0; a release that has them is no
	# legacy peer, and what it supports may run.
	featured=0
	grep -q NPF_ROLLBACK "$src/shim/netplay_features.h" 2>/dev/null && featured=1

	for order in new-host old-host; do
		label="$rel-$order"
		if [ $order = new-host ]; then pair "$label" "$NEW" "$OLD"; new=host old=client
		else pair "$label" "$OLD" "$NEW"; new=client old=host; fi
		N="$OUT/$label-$new.log" O="$OUT/$label-$old.log"
		checks=$(grep -c 'in sync at frame' "$OUT/$label-client.log")
		resyncs=$(grep -c 'authoritative resync [2-9]' "$OUT/$label-host.log")
		requests=$(grep -c 'requested missing input' "$O")
		if [ "$featured" = 1 ]; then
			# A release with feature bits (v1.2.0 on): the current build
			# reads them, and rollback, asked for on both sides, runs.
			grep 'peer features' "$N" | grep -qv 'a legacy build'
			say $? "$rel, current $new: it sees the release's features"
			grep -q 'rollback on from frame' "$N" && grep -q 'rollback on from frame' "$O"
			say $? "$rel, current $new: rollback runs on both"
		else
			grep -q 'peer features 00000000, a legacy build' "$N"
			say $? "$rel, current $new: it sees a legacy build"
			! grep -q 'rollback on from frame' "$N" "$O" && grep -q 'rollback not offered: the peer' "$N"
			say $? "$rel, current $new: no rollback offered, none run"
			! grep -q 'input delay [0-9]* -> [0-9]* at frame\|proposed input delay' "$N"
			say $? "$rel, current $new: the delay never switched"
		fi
		! grep -q DESYNC "$N" "$O" && [ "$resyncs" -eq 0 ] && [ "$checks" -ge 3 ]
		say $? "$rel, current $new: in sync ($checks checks, $resyncs resyncs after the first)"
		[ "$requests" -lt 30 ]
		say $? "$rel, current $new: the old build got its inputs by datagram ($requests asked for again)"
	done
done

[ "$fail" -eq 0 ] && echo PASS || echo FAIL
exit $fail
