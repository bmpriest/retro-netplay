#!/usr/bin/env bash
# Edge cases of 3-4 player and spectator sessions that the 2026-12-03
# pre-merge reviews (docs/evals) suspected and nothing else covered:
#
#   join-delay    a spectator whose session asks a higher input delay joins
#                 a two-player game: every device must keep one delay
#   rejoin-same   a 3-player guest drops and comes back (the control)
#   rejoin-delay  the same, the returning guest asking a higher delay: the
#                 guest that never left must follow
#   slow-stream   a stream that sends half a frame to a 3-player host and
#                 stops: the players must not wait on it
#   switch-3p     3 players, the host changes the delay mid-game: the switch
#                 is two-phase (each guest waits for the host's verdict) and
#                 all three switch at one frame
#
#   ./multipeer-edge.sh [case...]      (default: all)
#   KEEP_TEST_OUTPUT=1 keeps the logs

set -u
cd "$(dirname "$0")"
OUT=$(mktemp -d)
cleanup() {
	if [ -n "${KEEP_TEST_OUTPUT:-}" ]; then echo "test logs kept at $OUT"; else rm -rf "$OUT"; fi
}
trap cleanup EXIT

(cd .. && make native >/dev/null 2>&1) || { echo "FAIL shim build"; exit 1; }
cc -shared -fPIC -I../include fake_core.c -o "$OUT/fake_libretro.so" || exit 1
cc -I../include harness.c -o "$OUT/harness" -ldl || exit 1
SHIM="$(cd ../.. && pwd)/bin/native/netplay_shim.so"
export FAKE_CORE_NAME=FakeCore

FAIL=0
ok()   { echo "  ok   $1"; }
miss() { echo "  MISS $1"; FAIL=1; }
check() { if [ "$1" -eq 0 ]; then ok "$2"; else miss "$2"; fi; }
has()  { grep -qE "$2" "$OUT/$1.log"; }
# The delay a device ran last: its last agreement or switch.
last_delay() {
	sed -n -e 's/.*agreed input delay \([0-9]*\).*/\1/p' -e 's/.*input delay [0-9]* -> \([0-9]*\) at frame.*/\1/p' \
		"$OUT/$1.log" | tail -1
}
same_delay() { # <tag>...: every device's last delay, printed, and equal
	local d t first="" all=0 line=""
	for t in "$@"; do
		d=$(last_delay "$t")
		line="$line $t=${d:-?}"
		[ -n "$d" ] || all=1
		[ -z "$first" ] && first=$d
		[ "$d" = "$first" ] || all=1
	done
	echo "       delays at the end:$line"
	return $all
}
sess() { # <name> <role> <port> [lines...]
	local f="$1" role="$2" port="$3"; shift 3
	{
		printf 'role=%s\nport=%s\n' "$role" "$port"
		[ "$role" = client ] && printf 'peer=127.0.0.1\n'
		for l in "$@"; do printf '%s\n' "$l"; done
	} > "$OUT/$f.sess"
}
run() { # <log tag> <session> <frames> [env...]: in the background, pid in $!
	local tag="$1" s="$2" frames="$3"; shift 3
	env "$@" NETPLAY_REAL_CORE="$OUT/fake_libretro.so" NETPLAY_SESSION="$OUT/$s.sess" \
		timeout 120 "$OUT/harness" "$SHIM" "$frames" 5 > "$OUT/$tag.log" 2>&1 &
}
clean() { local f; for f in "$@"; do grep -q DESYNC "$OUT/$f.log" && return 1; done; return 0; }
totals_at_least() { # <tag> <frames>
	local n; n=$(sed -n 's/.*session totals: \([0-9]*\) frames.*/\1/p' "$OUT/$1.log" | tail -1)
	[ -n "$n" ] && [ "$n" -ge "$2" ]
}

CASES="${*:-join-delay rejoin-same rejoin-delay slow-stream switch-3p}"
want() { [[ " $CASES " == *" $1 "* ]]; }

if want join-delay; then
echo
echo "== join-delay: a spectator asking delay 8 joins a game played at delay 4"
sess jd-h host 55701 input_delay=4
sess jd-c client 55701 input_delay=4
sess jd-w client 55701 input_delay=8
run jd-h jd-h 2400 HARNESS_BUTTONS=3; ph=$!
sleep 0.1
run jd-g jd-c 2400 HARNESS_BUTTONS=4; pg=$!
sleep 3
run jd-w jd-w 1200; pw=$!
wait $ph $pg $pw
has jd-w "this device watches"; check $? "the spectator joined and watches"
same_delay jd-h jd-g jd-w; check $? "every device ends on one delay"
clean jd-h jd-g jd-w; check $? "no desync"
totals_at_least jd-g 2200; check $? "the players play the whole game (no stall on the join)"
fi

rejoin() { # <tag> <port> <delay the returning guest asks>
	local t="$1" P="$2" d="$3"
	echo
	echo "== $t: a 3-player guest drops and comes back asking delay $d"
	sess $t-h host $P players=3 input_delay=4
	sess $t-c client $P players=3 input_delay=4
	sess $t-r client $P players=3 input_delay=$d
	local A="FAKE_MULTI_PORTS=3 FAKE_CORE_NAME=Supafaust"
	run $t-h $t-h 3000 $A HARNESS_BUTTONS=3; local ph=$!
	sleep 0.1
	run $t-g1 $t-c 3000 $A HARNESS_BUTTONS=4; local p1=$!
	sleep 0.05
	run $t-g2 $t-c 400 $A HARNESS_BUTTONS=5 HARNESS_DIE_AT=300; local p2=$!
	wait $p2
	sleep 1
	run $t-g2b $t-r 3000 $A HARNESS_BUTTONS=6; local p3=$!
	wait $ph $p1 $p3
	has $t-g2b "in sync at frame"; check $? "the guest came back and synced"
	same_delay $t-h $t-g1 $t-g2b; check $? "every device ends on one delay"
	clean $t-h $t-g1 $t-g2b; check $? "no desync"
	totals_at_least $t-g1 2800; check $? "the guest that stayed plays the whole game"
}
want rejoin-same && rejoin rejoin-same 55707 4
want rejoin-delay && rejoin rejoin-delay 55702 8

if want slow-stream; then
echo
echo "== slow-stream: a stream sends half a frame to a 3-player host and stops"
sess sl-h host 55706 players=3 input_delay=4
sess sl-c client 55706 players=3 input_delay=4
A="FAKE_MULTI_PORTS=3 FAKE_CORE_NAME=Supafaust"
run sl-h sl-h 2400 $A HARNESS_BUTTONS=3; ph=$!
sleep 0.1
run sl-g1 sl-c 2400 $A HARNESS_BUTTONS=4; p1=$!
sleep 0.05
run sl-g2 sl-c 2400 $A HARNESS_BUTTONS=5; p2=$!
sleep 4
# Two bytes of a frame header, then nothing for 8 s.
python3 -I -c '
import socket, sys, time
s = socket.create_connection(("127.0.0.1", int(sys.argv[1])))
s.sendall(b"\x00\x00")
time.sleep(8)
' 55706 &
pr=$!
wait $ph $p1 $p2; wait $pr 2>/dev/null
grep -h "peer lost" "$OUT/sl-h.log" | head -3 | sed 's/^/       /'
! grep -q "peer lost: silence timeout (peer [12]," "$OUT/sl-h.log"
check $? "the host does not lose the players over it"
totals_at_least sl-g1 2200 && totals_at_least sl-g2 2200; check $? "the players play the whole game"
clean sl-h sl-g1 sl-g2; check $? "no desync"
fi

if want switch-3p; then
echo
echo "== switch-3p: three players, the host changes the delay mid-game"
# The host's test hook proposes delay 6 at its next pacing report, through
# the same path a slower link takes.
sess sw-h host 55708 players=3 input_delay=3 input_delay_auto=1
sess sw-c client 55708 players=3 input_delay=3 input_delay_auto=1
rm -f /tmp/netplay-test-delay-change
A="FAKE_MULTI_PORTS=3 FAKE_CORE_NAME=Supafaust FAKE_STATE_INPUTS=1"
run sw-h sw-h 3000 $A NETPLAY_TEST_HOOKS=1 HARNESS_BUTTONS=3; ph=$!
sleep 0.1
run sw-g1 sw-c 3000 $A HARNESS_BUTTONS=4; p1=$!
sleep 0.05
run sw-g2 sw-c 3000 $A HARNESS_BUTTONS=5; p2=$!
sleep 4
echo 6 > /tmp/netplay-test-delay-change
wait $ph $p1 $p2
rm -f /tmp/netplay-test-delay-change
grep -h "proposed input delay\|accepted input delay\|host confirmed\|called off\|input delay [0-9]* -> " \
	"$OUT/sw-h.log" "$OUT/sw-g1.log" "$OUT/sw-g2.log" | sed 's/^/       /' | head -9
has sw-h "proposed input delay 6"; check $? "the host proposed delay 6"
has sw-g1 "host confirmed input delay" && has sw-g2 "host confirmed input delay"
check $? "both guests waited for the host's verdict"
switched() { sed -n 's/.*input delay [0-9]* -> \([0-9]*\) at frame \([0-9]*\).*/\1@\2/p' "$OUT/$1.log" | head -1; }
sh_=$(switched sw-h) s1=$(switched sw-g1) s2=$(switched sw-g2)
echo "       switches: host ${sh_:-none} guest 1 ${s1:-none} guest 2 ${s2:-none}"
[ -n "$sh_" ] && [ "$sh_" = "$s1" ] && [ "$sh_" = "$s2" ]; check $? "all three switched at one frame"
clean sw-h sw-g1 sw-g2; check $? "no desync"
totals_at_least sw-g1 2800; check $? "the players play the whole game"
fi

echo
if [ "$FAIL" -eq 0 ]; then echo "PASS"; else echo "FAIL"; exit 1; fi
