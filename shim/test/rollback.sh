#!/bin/sh
# Rollback for shared-screen play, on the host: two shims, the fake core, a
# loopback link shaped by netem.
#
#   ./rollback.sh
#   DELAY_MS=60 JITTER_MS=20 LOSS=2 FRAMES=1500 ./rollback.sh
#
# The fake core folds both players' inputs into its state every frame
# (FAKE_STATE_INPUTS), so a state hash that matches the peer's proves both
# devices ran every frame up to it on the same inputs - which, with one side
# guessing and replaying, is the whole claim. Inputs change every frame
# (HARNESS_VARY_INPUT): every guess is wrong, the worst case.
#
# Cases:
#   clean        no shaping: rollback is agreed and stays in sync
#   lockstep     the shaped link in lockstep, at the delay that link needs
#   short        lockstep again at rollback's delay: what that delay costs
#                without rollback
#   rollback     the same link with rollback: must replay, stay in sync, stall
#                far less than lockstep at its delay, and not much more than
#                lockstep at the long one - the same play, six frames sooner
#   one-sided    only the host asks: both play lockstep
#   inexact      a core whose load is not exact: rollback desyncs, and the
#                second mismatch ends it; lockstep then holds
#   canon        the same core, loading every frame it saves: no desync
#   too-large    a state too large to save every frame is never offered
#   stretch-rare a core whose frame (9 ms) leaves no replay inside the base
#                budget, guessing wrong a few times a minute: the stretched
#                budget keeps rollback on
#   stretch-busy the same core guessing wrong every frame: the stretch goes
#                off, and with no room left both leave for lockstep, in sync
#   stretch-none the rare case with the stretch off: it leaves at once
#   save-fails-host, save-fails-client
#                one save fails mid-game on that device: it stops and holds
#                until the resync, both leave for lockstep, and stay in sync
#   reenter      a leave for pacing is for now: after the re-entry wait the
#                host starts rollback again at a resync, both run it, in sync
#   reenter-slow the same leave on a link rollback cannot cover (100 ms each
#                way, a window of 2): lockstep's measured lateness keeps it off
#   reenter-cpu  two leaves for no time to replay: the first comes back, the
#                second is for good (frame 2800: the resyncs jump the frame
#                count by about 500 each, and re-entry lands near 2300)
#
# The inexact and save-fails cases run with a short re-entry wait too: a
# mismatch or a failed save is a leave for good, so rollback stays off.
#
# Shaped cases run in their own network namespace (unshare -rn) and are
# skipped, with a note, where that or netem is unavailable.

set -u
cd "$(dirname "$0")"

CC="${CC:-cc}"
DELAY_MS="${DELAY_MS:-40}"
JITTER_MS="${JITTER_MS:-10}"
LOSS="${LOSS:-1}"
FRAMES="${FRAMES:-1500}"
FRAME_MS="${FRAME_MS:-12}"
LOCKSTEP_DELAY="${LOCKSTEP_DELAY:-8}"
OUT=$(mktemp -d)
PORT=${PORT:-$((42000 + ($$ % 18000)))}
cleanup() {
	if [ -n "${KEEP_TEST_OUTPUT:-}" ]; then echo "test logs kept at $OUT"; else rm -rf "$OUT"; fi
}
trap cleanup EXIT

echo "== building"
(cd .. && make native >/dev/null 2>&1) || { echo "FAIL: shim did not build"; exit 1; }
$CC fake_core.c -o "$OUT/fake_libretro.so" -shared -fPIC -I../include -O0 -std=gnu99 || exit 1
$CC harness.c   -o "$OUT/harness"          -I../include -O0 -std=gnu99 -ldl || exit 1
SHIM=../../bin/native/netplay_shim.so

cat > "$OUT/pair.sh" <<'PAIR'
#!/bin/sh
if [ -n "${NETEM:-}" ]; then
	ip link set lo up || exit 3
	tc qdisc add dev lo root netem $NETEM || exit 3
fi
printf 'role=host\nport=%s\nmode=netplay\ninput_delay=%s\n%s' "$PAIR_PORT" "$PAIR_DELAY" "$PAIR_HOST_LINES" > "$PAIR_OUT/$PAIR_LABEL-host.session"
printf 'role=client\nport=%s\npeer=127.0.0.1\nmode=netplay\ninput_delay=%s\n%s' "$PAIR_PORT" "$PAIR_DELAY" "$PAIR_CLIENT_LINES" > "$PAIR_OUT/$PAIR_LABEL-client.session"
env $PAIR_ENV HARNESS_BUTTONS=16 HARNESS_VARY_INPUT=1 FAKE_STATE_INPUTS=1 \
	NETPLAY_REAL_CORE="$PAIR_OUT/fake_libretro.so" \
	NETPLAY_SESSION="$PAIR_OUT/$PAIR_LABEL-host.session" \
	"$PAIR_OUT/harness" "$PAIR_SHIM" "$PAIR_FRAMES" "$PAIR_FRAME_MS" \
	> "$PAIR_OUT/$PAIR_LABEL-host.log" 2>&1 &
H=$!
sleep 0.5
env $PAIR_ENV HARNESS_BUTTONS=32 HARNESS_VARY_INPUT=1 FAKE_STATE_INPUTS=1 \
	NETPLAY_REAL_CORE="$PAIR_OUT/fake_libretro.so" \
	NETPLAY_SESSION="$PAIR_OUT/$PAIR_LABEL-client.session" \
	"$PAIR_OUT/harness" "$PAIR_SHIM" "$PAIR_FRAMES" "$PAIR_FRAME_MS" \
	> "$PAIR_OUT/$PAIR_LABEL-client.log" 2>&1 &
C=$!
wait $H; wait $C
PAIR
chmod +x "$OUT/pair.sh"

RB='rollback=1
'
shaping=0
if command -v unshare >/dev/null && \
   unshare -rn sh -c 'ip link set lo up && tc qdisc add dev lo root netem loss 0% && tc qdisc del dev lo root' 2>/dev/null; then
	shaping=1
fi

run() { # <label> <shaped 0|1> <input_delay> <host lines> <client lines> <env>
	label=$1
	if [ "$2" = 1 ] && [ "$shaping" = 0 ]; then
		echo "  SKIP $label: unshare/netem unavailable"
		touch "$OUT/$label-skipped"
		return
	fi
	wrap=
	netem=
	if [ "$2" = 1 ]; then
		wrap="unshare -rn"
		netem="delay ${DELAY_MS}ms ${JITTER_MS}ms loss ${LOSS}%"
	fi
	PAIR_LABEL=$label PAIR_DELAY=$3 PAIR_HOST_LINES=$4 PAIR_CLIENT_LINES=$5 PAIR_ENV=$6 \
	PAIR_OUT=$OUT PAIR_SHIM=$SHIM PAIR_PORT=$PORT PAIR_FRAMES=${RUN_FRAMES:-$FRAMES} PAIR_FRAME_MS=$FRAME_MS \
	NETEM=$netem $wrap sh "$OUT/pair.sh"
	PORT=$((PORT + 2))
}

echo "== running (shaped link: ${DELAY_MS}ms +/- ${JITTER_MS}ms each way, ${LOSS}% loss)"
run clean     0 3 "$RB" "$RB" ""
run lockstep  1 "$LOCKSTEP_DELAY" "" "" ""
run short     1 2 "" "" ""
run rollback  1 "$LOCKSTEP_DELAY" "$RB" "$RB" ""
run one-sided 0 3 "$RB" "" ""
# Three times the frames: rollback ends near frame 1700 here, and the claim
# below needs a check after that; at the default length whether one landed
# before the run stopped was luck ("0 checks", three times on 2026-11-17), and
# at twice it still was when the second mismatch came late (frame 3300 of
# about 3500, twice on 2026-11-28).
REENTER_SOON="NETPLAY_ROLLBACK_REENTER_MS=2000"
RUN_FRAMES=$((FRAMES * 3)) run inexact 1 "$LOCKSTEP_DELAY" "$RB" "$RB" "FAKE_LOAD_RESETS=1 $REENTER_SOON"
RUN_FRAMES=
run canon     1 "$LOCKSTEP_DELAY" "$RB" "$RB" "FAKE_LOAD_RESETS=1 NETPLAY_ROLLBACK_CANON=1"
# A core whose save arms something the state does not carry (picodrive's idle
# loop detector, 360 frames after each save), leaving rollback mid-game: the
# devices save at different frames for that resync, and unless both save again
# on the loaded state they run differently afterwards.
run save-arms 1 "$LOCKSTEP_DELAY" "$RB" "$RB" "FAKE_SAVE_ARMS_AFTER=30 NETPLAY_ROLLBACK_CANON=1 NETPLAY_TEST_LEAVE_AT=600"
# The replay budget stretches only while late frames are rare.
# Twice the frames: leaving takes two poor pacing reports (600 frames each).
SLOW="FAKE_CORE_RUN_US=9000"
RUN_FRAMES=$((FRAMES * 2)) run stretch-rare 1 "$LOCKSTEP_DELAY" "$RB" "$RB" "$SLOW HARNESS_VARY_EVERY=300"
RUN_FRAMES=$((FRAMES * 2)) run stretch-busy 1 "$LOCKSTEP_DELAY" "$RB" "$RB" "$SLOW"
RUN_FRAMES=$((FRAMES * 2)) run stretch-none 1 "$LOCKSTEP_DELAY" "$RB" "$RB" "$SLOW HARNESS_VARY_EVERY=300 NETPLAY_ROLLBACK_STRETCH=0"
RUN_FRAMES=
run too-large 0 3 "$RB" "$RB" "FAKE_STATE_PAD=9000000"
# A save that fails mid-game: the device must stop at once and hold for the
# resync, not run on unsaved (2026-11-21). Saving before every frame, so the
# 600th save comes at the same point whatever either side guessed (a device
# saves only before frames it guesses otherwise, and the one behind rarely
# guesses).
SAVE_ALL_RB="${RB}rollback_save_all=1
"
for side in host client; do
	run save-fails-$side 1 "$LOCKSTEP_DELAY" "$SAVE_ALL_RB" "$SAVE_ALL_RB" "FAKE_SAVE_FAILS_AT=600 FAKE_SAVE_FAILS_IN=-$side. $REENTER_SOON"
done
# Leaves at frame 400 as pacing would, then rollback comes back.
RUN_FRAMES=$((FRAMES * 2)) run reenter 1 "$LOCKSTEP_DELAY" "$RB" "$RB" "NETPLAY_TEST_LEAVE_AT=400 $REENTER_SOON"
RUN_FRAMES=$((FRAMES * 2)) run reenter-cpu 1 "$LOCKSTEP_DELAY" "$RB" "$RB" "NETPLAY_TEST_LEAVE_AT=400,2800 NETPLAY_TEST_LEAVE_CPU=1 $REENTER_SOON"
RUN_FRAMES=
SLOW_RB="${RB}rollback_window=2
"
saved="$DELAY_MS $JITTER_MS $LOSS"
DELAY_MS=100 JITTER_MS=5 LOSS=0
RUN_FRAMES=$((FRAMES * 2)) run reenter-slow 1 20 "$SLOW_RB" "$SLOW_RB" "NETPLAY_TEST_LEAVE_AT=400 $REENTER_SOON"
RUN_FRAMES=
set -- $saved; DELAY_MS=$1 JITTER_MS=$2 LOSS=$3

both() { cat "$OUT/$1-host.log" "$OUT/$1-client.log" 2>/dev/null; }
count() { both "$1" | grep -c "$2"; }
sum() { both "$1" | sed -n "s/$2/\\1/p" | awk '{t+=$1} END {print t+0}'; }
frames_of() { sed -n 's/.*session totals: \([0-9]*\) frames.*/\1/p' "$OUT/$1-host.log" | tail -1; }
stalled_of() { sum "$1" '.*session totals: [0-9]* frames, stalled \([0-9]*\).*'; }
rollbacks_of() { sum "$1" '.*rollback: \([0-9]*\) rollbacks, .*'; }

fail=0
say() { if [ "$1" -eq 0 ]; then echo "  ok   $2"; else echo "  MISS $2"; fail=1; fi; }
skipped() { [ -f "$OUT/$1-skipped" ]; }

echo
printf '%-10s %7s %8s %10s %8s %8s\n' case frames stalled rollbacks in-sync desyncs
for c in clean lockstep short rollback one-sided inexact canon save-arms stretch-rare stretch-busy stretch-none too-large save-fails-host save-fails-client reenter reenter-cpu reenter-slow; do
	skipped $c && { printf '%-10s %7s\n' $c skipped; continue; }
	printf '%-10s %7s %8s %10s %8s %8s\n' $c "$(frames_of $c)" "$(stalled_of $c)" \
		"$(rollbacks_of $c)" "$(count $c 'in sync at frame')" "$(count $c 'DESYNC')"
done
echo

ran() { [ "$(frames_of "$1")" -ge $((FRAMES * 3 / 4)) ] 2>/dev/null; }

[ "$(count clean 'rollback on from frame')" -ge 2 ]; say $? "clean: both devices run rollback"
ran clean && [ "$(count clean 'in sync at frame')" -ge 3 ] && [ "$(count clean 'DESYNC')" -eq 0 ]
say $? "clean: in sync at every check"

if ! skipped rollback; then
	ran lockstep && [ "$(count lockstep 'DESYNC')" -eq 0 ]; say $? "lockstep on the shaped link completes in sync"
	ran rollback && [ "$(count rollback 'in sync at frame')" -ge 3 ] && [ "$(count rollback 'DESYNC')" -eq 0 ]
	say $? "rollback on the shaped link completes in sync"
	[ "$(rollbacks_of rollback)" -gt 0 ]; say $? "rollback replayed frames ($(rollbacks_of rollback) rollbacks)"
	[ "$(count rollback 'rollback ended')" -eq 0 ]; say $? "rollback stayed on"
	ls=$(stalled_of lockstep); ss=$(stalled_of short); rs=$(stalled_of rollback)
	[ "$((rs * 4))" -lt "$ss" ]; say $? "at delay 2, rollback stalled $rs frames and lockstep $ss"
	[ "$rs" -le "$((ls * 2 + 60))" ]; say $? "rollback at delay 2 stalls like lockstep at delay $LOCKSTEP_DELAY ($rs vs $ls)"
fi

[ "$(count one-sided 'rollback on from frame')" -eq 0 ] && \
	[ "$(count one-sided 'rollback not used')" -ge 2 ] && ran one-sided && \
	[ "$(count one-sided 'in sync at frame')" -ge 3 ] && [ "$(count one-sided 'DESYNC')" -eq 0 ]
say $? "one-sided: lockstep, in sync"

if ! skipped inexact; then
	[ "$(count inexact 'DESYNC')" -ge 2 ] && [ "$(count inexact 'rollback ended')" -eq 2 ] && \
		[ "$(count inexact 'for the rest of the session')" -eq 2 ] && [ "$(count inexact 'started again')" -eq 0 ]
	say $? "inexact load: the second mismatch ends rollback on both devices, for good"
	last=$(grep -n "rollback ended" "$OUT/inexact-client.log" | tail -1 | cut -d: -f1)
	after=$(tail -n +"${last:-1}" "$OUT/inexact-client.log" | grep -c "in sync at frame")
	late=$(tail -n +"${last:-1}" "$OUT/inexact-client.log" | grep -c "DESYNC")
	[ "$after" -ge 1 ] && [ "$late" -eq 0 ]; say $? "inexact load: lockstep afterwards stays in sync ($after checks)"
	ran canon && [ "$(count canon 'DESYNC')" -eq 0 ] && [ "$(count canon 'in sync at frame')" -ge 3 ] && \
		[ "$(rollbacks_of canon)" -gt 0 ] && [ "$(count canon 'rollback ended')" -eq 0 ]
	say $? "inexact load, loading every frame: rollback stays in sync"
	if ran save-arms; then
		last=$(grep -n "rollback ended" "$OUT/save-arms-client.log" | tail -1 | cut -d: -f1)
		after=$(tail -n +"${last:-1}" "$OUT/save-arms-client.log" | grep -c "in sync at frame")
		late=$(tail -n +"${last:-1}" "$OUT/save-arms-client.log" | grep -c "DESYNC")
		[ -n "$last" ] && [ "$after" -ge 1 ] && [ "$late" -eq 0 ]
	else false; fi
	say $? "save arms the core: after leaving rollback, lockstep stays in sync"
fi

if ! skipped stretch-rare; then
	ran stretch-rare && [ "$(count stretch-rare 'rollback ended')" -eq 0 ] && \
		[ "$(count stretch-rare 'budget back to')" -eq 0 ] && [ "$(rollbacks_of stretch-rare)" -gt 0 ] && \
		[ "$(count stretch-rare 'in sync at frame')" -ge 3 ] && [ "$(count stretch-rare 'DESYNC')" -eq 0 ]
	say $? "stretch, rare guesses wrong: rollback stays on, in sync ($(rollbacks_of stretch-rare) rollbacks)"
	ran stretch-busy && [ "$(count stretch-busy 'budget back to 80%')" -ge 1 ] && \
		[ "$(count stretch-busy 'rollback ended')" -eq 2 ] && [ "$(count stretch-busy 'DESYNC')" -eq 0 ]
	say $? "stretch, wrong every frame: budget back to 80%, both leave for lockstep, in sync"
	ran stretch-none && [ "$(count stretch-none 'no time left in a frame to replay')" -ge 1 ] && \
		[ "$(count stretch-none 'rollback ended')" -eq 2 ] && [ "$(count stretch-none 'DESYNC')" -eq 0 ]
	say $? "no stretch: the same core has no room and leaves for lockstep"
fi

[ "$(count too-large 'rollback not offered: the state is too large')" -eq 2 ] && ran too-large && \
	[ "$(count too-large 'DESYNC')" -eq 0 ]
say $? "too-large: never offered, lockstep in sync"

for side in host client; do
	c=save-fails-$side
	skipped $c && continue
	held=$(grep -c "holding until the resync" "$OUT/$c-$side.log")
	last=$(grep -n "rollback ended" "$OUT/$c-client.log" | tail -1 | cut -d: -f1)
	after=$(tail -n +"${last:-1}" "$OUT/$c-client.log" | grep -c "in sync at frame")
	[ "$(count $c 'core:save_failed')" -eq 1 ] && [ "$held" -eq 1 ] && [ "$(count $c 'rollback ended')" -eq 2 ] && \
		[ "$(count $c 'started again')" -eq 0 ] && \
		[ -n "$last" ] && [ "$after" -ge 1 ] && [ "$(count $c 'DESYNC')" -eq 0 ] && ran $c
	say $? "a save fails on the $side: it holds, both leave for lockstep and stay in sync ($after checks after)"
done

if ! skipped reenter; then
	last=$(grep -n "rollback started again" "$OUT/reenter-client.log" | tail -1 | cut -d: -f1)
	after=$(tail -n +"${last:-1}" "$OUT/reenter-client.log" | grep -c "in sync at frame")
	replayed=$(tail -n +"${last:-1}" "$OUT/reenter-client.log" | sed -n 's/.*rollback: \([0-9]*\) rollbacks, .*/\1/p' | awk '{t+=$1} END {print t+0}')
	ran reenter && [ "$(count reenter 'rollback ended')" -eq 2 ] && \
		[ "$(count reenter 'for the rest of the session')" -eq 0 ] && \
		[ "$(count reenter 'rollback started again')" -eq 2 ] && [ -n "$last" ] && \
		[ "$after" -ge 1 ] && [ "$replayed" -gt 0 ] && [ "$(count reenter 'DESYNC')" -eq 0 ]
	say $? "a leave for pacing: rollback starts again on both, replays and stays in sync ($after checks, $replayed rollbacks after)"
fi

if ! skipped reenter-cpu; then
	ran reenter-cpu && [ "$(count reenter-cpu 'rollback ended')" -eq 4 ] && \
		[ "$(count reenter-cpu 'rollback started again')" -eq 2 ] && \
		[ "$(count reenter-cpu 'for the rest of the session')" -eq 2 ] && \
		[ "$(count reenter-cpu 'no time to replay again')" -eq 1 ] && [ "$(count reenter-cpu 'DESYNC')" -eq 0 ]
	say $? "no time to replay: rollback comes back once, the second leave is for good, in sync"
fi

if ! skipped reenter-slow; then
	ran reenter-slow && [ "$(count reenter-slow 'rollback ended')" -eq 2 ] && \
		[ "$(count reenter-slow 'started again')" -eq 0 ] && \
		[ "$(count reenter-slow 'not starting again yet')" -ge 2 ] && \
		[ "$(count reenter-slow 'for the rest of the session')" -eq 0 ] && [ "$(count reenter-slow 'DESYNC')" -eq 0 ]
	say $? "a link rollback cannot cover: it stays in lockstep, in sync ($(count reenter-slow 'not starting again yet') reports said why)"
fi

[ "$fail" -eq 0 ] && echo PASS || echo FAIL
exit $fail
