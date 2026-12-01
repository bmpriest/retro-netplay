#!/bin/sh
# Analog sticks in lockstep (NPF_ANALOG). Two fake cores on a private
# loopback, each fed its own left stick by the harness; the core folds both
# players' sticks into its state, so a stick that differs between the devices
# is a desync.
#
#   ./analog.sh
#
# Checks: with both builds current, each core sees the host's stick on port 1
# and the guest's on port 2, quantized the same way on both (value >> 8, then
# * 258), and the session stays in sync. Against a build without the feature
# (NETLINK_TEST_FEATURES=legacy) both sides say so and run neutral sticks,
# still in sync.
#
# Skipped where unshare is unavailable.

set -u
cd "$(dirname "$0")"
ROOT=$(cd ../.. && pwd)

CC="${CC:-cc}"
FRAMES="${FRAMES:-1500}"
FRAME_MS="${FRAME_MS:-5}"
OUT=$(mktemp -d)
PORT=${PORT:-$((46000 + ($$ % 15000)))}
cleanup() {
	if [ -n "${KEEP_TEST_OUTPUT:-}" ]; then echo "test logs kept at $OUT"; else rm -rf "$OUT"; fi
}
trap cleanup EXIT

echo "== analog sticks in lockstep"
if ! command -v unshare >/dev/null || ! unshare -rn true 2>/dev/null; then
	echo "  SKIP unshare unavailable"
	exit 0
fi
(cd .. && make native >/dev/null 2>&1) || { echo "  FAIL shim build"; exit 1; }
$CC fake_core.c -o "$OUT/fake_libretro.so" -shared -fPIC -I../include -O0 -std=gnu99 || exit 1
$CC harness.c   -o "$OUT/harness"          -I../include -O0 -std=gnu99 -ldl || exit 1
SHIM="$ROOT/bin/native/netplay_shim.so"

cat > "$OUT/pair.sh" <<'EOF'
#!/bin/sh
ip link set lo up || exit 3
for role in host client; do
	{
		printf 'role=%s\nport=%s\nmode=netplay\ninput_delay=3\n' "$role" "$P_PORT"
		[ "$role" = client ] && printf 'peer=127.0.0.1\n'
	} > "$P_OUT/$P_LABEL-$role.session"
done
env FAKE_STATE_ANALOG=1 HARNESS_BUTTONS=17 HARNESS_ANALOG=-12000,5000 \
	NETPLAY_REAL_CORE="$P_OUT/fake_libretro.so" NETPLAY_SESSION="$P_OUT/$P_LABEL-host.session" \
	"$P_OUT/harness" "$P_SHIM" "$P_FRAMES" "$P_FRAME_MS" > "$P_OUT/$P_LABEL-host.log" 2>&1 &
h=$!
sleep 0.5
env $P_GUEST_ENV FAKE_STATE_ANALOG=1 HARNESS_BUTTONS=34 HARNESS_ANALOG=20000,-300 \
	NETPLAY_REAL_CORE="$P_OUT/fake_libretro.so" NETPLAY_SESSION="$P_OUT/$P_LABEL-client.session" \
	"$P_OUT/harness" "$P_SHIM" "$P_FRAMES" "$P_FRAME_MS" > "$P_OUT/$P_LABEL-client.log" 2>&1 &
c=$!
wait $h; wait $c
EOF

pair() { # <label> <guest env>
	P_LABEL=$1 P_GUEST_ENV=$2 P_SHIM=$SHIM P_OUT=$OUT P_PORT=$PORT P_FRAMES=$FRAMES \
	P_FRAME_MS=$FRAME_MS unshare -rn sh "$OUT/pair.sh"
	PORT=$((PORT + 2))
}

fail=0
say() { if [ "$1" -eq 0 ]; then echo "  ok   $2"; else echo "  FAIL $2"; fail=1; fi; }

checks_in() { grep 'in sync at frame' "$1" | grep -o 'frame [0-9]*' | sort -u | wc -l; }

# -12000 >> 8 = -47 -> -12126; 5000 >> 8 = 19 -> 4902;
# 20000 >> 8 = 78 -> 20124; -300 >> 8 = -2 -> -516.
pair synced ""
for side in host client; do
	grep -q 'analog sticks synced with the inputs' "$OUT/synced-$side.log"
	say $? "both current, $side: sticks synced"
	grep -q 'core:analog p0=-12126,4902 p1=20124,-516' "$OUT/synced-$side.log"
	say $? "both current, $side: host's stick on port 1, guest's on port 2"
done
n=$(checks_in "$OUT/synced-client.log")
! grep -q DESYNC "$OUT/synced-host.log" "$OUT/synced-client.log" && [ "$n" -ge 3 ]
say $? "both current: in sync with the sticks moving the state ($n checks)"

# The guest without UDP: inputs both ways go over the stream, 12 bytes each.
pair stream "NETLINK_TEST_NO_UDP=1"
grep -q 'core:analog p0=-12126,4902 p1=20124,-516' "$OUT/stream-host.log" &&
	grep -q 'core:analog p0=-12126,4902 p1=20124,-516' "$OUT/stream-client.log"
say $? "over the stream: both cores see both sticks"
n=$(checks_in "$OUT/stream-client.log")
! grep -q DESYNC "$OUT/stream-host.log" "$OUT/stream-client.log" && [ "$n" -ge 3 ]
say $? "over the stream: in sync ($n checks)"

pair legacy "NETLINK_TEST_FEATURES=legacy"
grep -q 'analog sticks neutral' "$OUT/legacy-host.log"
say $? "legacy guest: the host runs neutral sticks"
grep -q 'core:analog p0=0,0 p1=0,0' "$OUT/legacy-host.log" &&
	grep -q 'core:analog p0=0,0 p1=0,0' "$OUT/legacy-client.log"
say $? "legacy guest: both cores see neutral sticks"
n=$(checks_in "$OUT/legacy-client.log")
! grep -q DESYNC "$OUT/legacy-host.log" "$OUT/legacy-client.log" && [ "$n" -ge 3 ]
say $? "legacy guest: in sync ($n checks)"

[ "$fail" -eq 0 ] && echo PASS || echo FAIL
exit $fail
