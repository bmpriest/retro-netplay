#!/usr/bin/env bash
# Multi-peer backend test suite (3 and 4 players):
#   1. 3-player shared-screen lockstep (buttons + analog + checkpoints)
#   2. 4-player shared-screen lockstep (all 4 ports synced + checkpoints)
#   3. 3-player desync and authoritative resync across all guests
#   4. 3-player netpacket link routing (broadcast + directed + no echo)
#   5. Legacy (2-player-only) peer cleanly rejected on 3-player host
set -euo pipefail

ROOT="$(cd "$(dirname "$0")/.." && pwd)"
OUT="$(mktemp -d)"
trap 'rm -rf "$OUT"' EXIT

echo "== building"
make -C "$ROOT" native >/dev/null
cc -shared -fPIC -I"$ROOT/include" "$ROOT/test/fake_core.c" -o "$OUT/fake_libretro.so"
cc -I"$ROOT/include" "$ROOT/test/harness.c" -o "$OUT/harness" -ldl

SHIM="$ROOT/../bin/native/netplay_shim.so"
FAIL=0

ok()   { echo "  ok   $1"; }
miss() { echo "  MISS $1"; FAIL=1; }

expect() {
	local file="$1" pat="$2" label="$3"
	if grep -qE "$pat" "$file"; then ok "$label"; else miss "$label"; fi
}

forbid() {
	local file="$1" pat="$2" label="$3"
	if grep -qE "$pat" "$file"; then miss "$label"; else ok "$label"; fi
}

# The shared-screen runs play a core that seats every player (a multitap):
# with a two-seat core the third and fourth players only watch.
export FAKE_CORE_NAME=Supafaust

echo
echo "== 3-player shared-screen lockstep (buttons + analog + checkpoints)"
PORT=55601
printf 'role=host\nport=%d\nplayers=3\ninput_delay=4\n' "$PORT" > "$OUT/h3.sess"
printf 'role=client\npeer=127.0.0.1\nport=%d\nplayers=3\ninput_delay=4\n' "$PORT" > "$OUT/c3.sess"

FAKE_MULTI_PORTS=3 HARNESS_BUTTONS=11 HARNESS_ANALOG=4096,0 \
	NETPLAY_REAL_CORE="$OUT/fake_libretro.so" NETPLAY_SESSION="$OUT/h3.sess" \
	"$OUT/harness" "$SHIM" 360 5 > "$OUT/h3.log" 2>&1 &
P_H=$!
sleep 0.1
FAKE_MULTI_PORTS=3 HARNESS_BUTTONS=22 HARNESS_ANALOG=-4096,0 \
	NETPLAY_REAL_CORE="$OUT/fake_libretro.so" NETPLAY_SESSION="$OUT/c3.sess" \
	"$OUT/harness" "$SHIM" 360 5 > "$OUT/g1.log" 2>&1 &
P_G1=$!
sleep 0.05
FAKE_MULTI_PORTS=3 HARNESS_BUTTONS=33 HARNESS_ANALOG=8192,0 \
	NETPLAY_REAL_CORE="$OUT/fake_libretro.so" NETPLAY_SESSION="$OUT/c3.sess" \
	"$OUT/harness" "$SHIM" 360 5 > "$OUT/g2.log" 2>&1 &
P_G2=$!
wait "$P_H" "$P_G1" "$P_G2" || true

expect "$OUT/h3.log" "p0=11 p1=22 p2=33 p3=0 a=4128,-4128,8256,0" "host saw all 3 players' buttons and sticks"
expect "$OUT/g1.log" "p0=11 p1=22 p2=33 p3=0 a=4128,-4128,8256,0" "guest 1 saw all 3 players' buttons and sticks"
expect "$OUT/g2.log" "p0=11 p1=22 p2=33 p3=0 a=4128,-4128,8256,0" "guest 2 saw all 3 players' buttons and sticks"
expect "$OUT/g1.log" "in sync at frame 300" "guest 1 checkpoint agreed at frame 300"
expect "$OUT/g2.log" "in sync at frame 300" "guest 2 checkpoint agreed at frame 300"
forbid "$OUT/g1.log" "DESYNC" "guest 1 had no desync"
forbid "$OUT/g2.log" "DESYNC" "guest 2 had no desync"

echo
echo "== 4-player shared-screen lockstep"
PORT=55602
printf 'role=host\nport=%d\nplayers=4\ninput_delay=4\n' "$PORT" > "$OUT/h4.sess"
printf 'role=client\npeer=127.0.0.1\nport=%d\nplayers=4\ninput_delay=4\n' "$PORT" > "$OUT/c4.sess"

FAKE_MULTI_PORTS=4 HARNESS_BUTTONS=10 \
	NETPLAY_REAL_CORE="$OUT/fake_libretro.so" NETPLAY_SESSION="$OUT/h4.sess" \
	"$OUT/harness" "$SHIM" 360 5 > "$OUT/h4.log" 2>&1 &
P_H=$!
sleep 0.1
FAKE_MULTI_PORTS=4 HARNESS_BUTTONS=20 \
	NETPLAY_REAL_CORE="$OUT/fake_libretro.so" NETPLAY_SESSION="$OUT/c4.sess" \
	"$OUT/harness" "$SHIM" 360 5 > "$OUT/c4_1.log" 2>&1 &
P_1=$!
sleep 0.05
FAKE_MULTI_PORTS=4 HARNESS_BUTTONS=30 \
	NETPLAY_REAL_CORE="$OUT/fake_libretro.so" NETPLAY_SESSION="$OUT/c4.sess" \
	"$OUT/harness" "$SHIM" 360 5 > "$OUT/c4_2.log" 2>&1 &
P_2=$!
sleep 0.05
FAKE_MULTI_PORTS=4 HARNESS_BUTTONS=40 \
	NETPLAY_REAL_CORE="$OUT/fake_libretro.so" NETPLAY_SESSION="$OUT/c4.sess" \
	"$OUT/harness" "$SHIM" 360 5 > "$OUT/c4_3.log" 2>&1 &
P_3=$!
wait "$P_H" "$P_1" "$P_2" "$P_3" || true

expect "$OUT/h4.log"   "p0=10 p1=20 p2=30 p3=40" "host saw all 4 players"
expect "$OUT/c4_1.log" "p0=10 p1=20 p2=30 p3=40" "guest 1 saw all 4 players"
expect "$OUT/c4_2.log" "p0=10 p1=20 p2=30 p3=40" "guest 2 saw all 4 players"
expect "$OUT/c4_3.log" "p0=10 p1=20 p2=30 p3=40" "guest 3 saw all 4 players"
expect "$OUT/c4_1.log" "in sync at frame 300" "guest 1 checkpoint agreed at frame 300"
expect "$OUT/c4_2.log" "in sync at frame 300" "guest 2 checkpoint agreed at frame 300"
expect "$OUT/c4_3.log" "in sync at frame 300" "guest 3 checkpoint agreed at frame 300"

echo
echo "== 3-player desync triggers authoritative resync across all guests"
PORT=55603
printf 'role=host\nport=%d\nplayers=3\ninput_delay=4\n' "$PORT" > "$OUT/hd.sess"
printf 'role=client\npeer=127.0.0.1\nport=%d\nplayers=3\ninput_delay=4\n' "$PORT" > "$OUT/cd.sess"

FAKE_MULTI_PORTS=3 HARNESS_BUTTONS=5 \
	NETPLAY_REAL_CORE="$OUT/fake_libretro.so" NETPLAY_SESSION="$OUT/hd.sess" \
	"$OUT/harness" "$SHIM" 900 5 > "$OUT/hd.log" 2>&1 &
P_H=$!
sleep 0.1
FAKE_MULTI_PORTS=3 HARNESS_BUTTONS=6 \
	NETPLAY_REAL_CORE="$OUT/fake_libretro.so" NETPLAY_SESSION="$OUT/cd.sess" \
	"$OUT/harness" "$SHIM" 900 5 > "$OUT/gd1.log" 2>&1 &
P_1=$!
sleep 0.05
FAKE_MULTI_PORTS=3 HARNESS_BUTTONS=7 FAKE_CORE_CORRUPT_AT=150 \
	NETPLAY_REAL_CORE="$OUT/fake_libretro.so" NETPLAY_SESSION="$OUT/cd.sess" \
	"$OUT/harness" "$SHIM" 900 5 > "$OUT/gd2.log" 2>&1 &
P_2=$!
wait "$P_H" "$P_1" "$P_2" || true

expect "$OUT/gd2.log" "DESYNC at frame 300" "corrupted guest detected desync at frame 300"
expect "$OUT/hd.log"  "authoritative resync .* committed" "host committed resync for all guests"
expect "$OUT/gd1.log" "authoritative resync .* committed" "guest 1 committed resync"
expect "$OUT/gd2.log" "authoritative resync .* committed" "guest 2 committed resync"
expect "$OUT/gd1.log" "in sync at frame 1200" "guest 1 back in sync after resync"
expect "$OUT/gd2.log" "in sync at frame 1200" "guest 2 back in sync after resync"

echo
echo "== 3-player netpacket link routing (broadcast + directed + no echo)"
PORT=55604
printf 'role=host\nport=%d\nplayers=3\nmode=link\n' "$PORT" > "$OUT/hl.sess"
printf 'role=client\npeer=127.0.0.1\nport=%d\nplayers=3\nmode=link\n' "$PORT" > "$OUT/cl.sess"

# Host broadcasts (default), Guest 1 sends directed ONLY to Guest 2 (id=2), Guest 2 broadcasts.
NETPLAY_REAL_CORE="$OUT/fake_libretro.so" NETPLAY_SESSION="$OUT/hl.sess" \
	"$OUT/harness" "$SHIM" 120 10 > "$OUT/hl.log" 2>&1 &
P_H=$!
sleep 0.1
FAKE_CORE_DIRECTED_TO=2 \
	NETPLAY_REAL_CORE="$OUT/fake_libretro.so" NETPLAY_SESSION="$OUT/cl.sess" \
	"$OUT/harness" "$SHIM" 120 10 > "$OUT/gl1.log" 2>&1 &
P_1=$!
sleep 0.05
NETPLAY_REAL_CORE="$OUT/fake_libretro.so" NETPLAY_SESSION="$OUT/cl.sess" \
	"$OUT/harness" "$SHIM" 120 10 > "$OUT/gl2.log" 2>&1 &
P_2=$!
wait "$P_H" "$P_1" "$P_2" || true

expect "$OUT/hl.log"  "core:np_connected id=1" "host saw guest 1 connect"
expect "$OUT/hl.log"  "core:np_connected id=2" "host saw guest 2 connect"
expect "$OUT/gl1.log" "core:np_start id=1"     "guest 1 assigned id=1"
expect "$OUT/gl2.log" "core:np_start id=2"     "guest 2 assigned id=2"
expect "$OUT/gl1.log" "core:np_recv from=0 .*data=P0-" "guest 1 received host broadcast"
expect "$OUT/gl2.log" "core:np_recv from=0 .*data=P0-" "guest 2 received host broadcast"
expect "$OUT/gl1.log" "core:np_recv from=2 .*data=P2-" "guest 1 received guest 2 broadcast via host relay"
expect "$OUT/hl.log"  "core:np_recv from=2 .*data=P2-" "host received guest 2 broadcast"
expect "$OUT/gl2.log" "core:np_recv from=1 .*data=P1-" "guest 2 received guest 1 directed packet"
forbid "$OUT/hl.log"  "core:np_recv from=1 .*data=P1-" "host did NOT receive packet directed only to guest 2"
forbid "$OUT/gl2.log" "core:np_recv from=2 .*data=P2-" "guest 2 did NOT receive its own broadcast echo"

echo
echo "== 3-player views: each device shows its own console, by slot"
three() { # <port> <core name> <tag> [env...]
	local port="$1" name="$2" tag="$3"; shift 3
	printf 'role=host\nport=%d\nplayers=3\ninput_delay=4\n' "$port" > "$OUT/$tag-h.sess"
	printf 'role=client\npeer=127.0.0.1\nport=%d\nplayers=3\ninput_delay=4\n' "$port" > "$OUT/$tag-c.sess"
	env "$@" FAKE_MULTI_PORTS=3 FAKE_CORE_NAME="$name" HARNESS_EXPECT_CORE_NAME="$name" \
		NETPLAY_REAL_CORE="$OUT/fake_libretro.so" NETPLAY_SESSION="$OUT/$tag-h.sess" \
		"$OUT/harness" "$SHIM" 200 5 > "$OUT/$tag-h.log" 2>&1 &
	local ph=$!
	sleep 0.1
	env "$@" FAKE_MULTI_PORTS=3 FAKE_CORE_NAME="$name" HARNESS_EXPECT_CORE_NAME="$name" \
		NETPLAY_REAL_CORE="$OUT/fake_libretro.so" NETPLAY_SESSION="$OUT/$tag-c.sess" \
		"$OUT/harness" "$SHIM" 200 5 > "$OUT/$tag-g1.log" 2>&1 &
	local p1=$!
	sleep 0.3
	env "$@" FAKE_MULTI_PORTS=3 FAKE_CORE_NAME="$name" HARNESS_EXPECT_CORE_NAME="$name" \
		NETPLAY_REAL_CORE="$OUT/fake_libretro.so" NETPLAY_SESSION="$OUT/$tag-c.sess" \
		"$OUT/harness" "$SHIM" 200 5 > "$OUT/$tag-g2.log" 2>&1 &
	local p2=$!
	wait "$ph" "$p1" "$p2" || true
}
three 55606 armGBA arm NETPLAY_ARMGBA_LINK_MODE=together
expect "$OUT/arm-h.log"  "armGBA Together: this device shows and plays player 1" "armGBA Together host plays player 1"
expect "$OUT/arm-g1.log" "armGBA Together: this device shows and plays player 2" "first guest plays player 2"
expect "$OUT/arm-g2.log" "armGBA Together: this device shows and plays player 3" "second guest plays player 3 (its assigned slot)"
three 55607 "Beetle WonderSwan Dual" ws
expect "$OUT/ws-g2.log" "has 2 consoles and this device is player 3" "a 2-console core says the third player has no console"
three 55609 Supafaust snes FAKE_CORE_REPORT_OPTIONS=supafaust_multitap
expect "$OUT/snes-h.log" "Supafaust: supafaust_multitap=port2 for 3 players" "SNES with 3 players plugs the multitap"
expect "$OUT/snes-h.log" "all 3 players use the standard pad on ports 1-3" "every player's port gets the standard pad"
three 55608 gpSP gpsp
expect "$OUT/gpsp-h.log" "mode=link-cable for gpSP" "gpSP takes the link path with 3 players"
expect "$OUT/gpsp-h.log" "gpSP: 3 players" "gpSP Plus's dual cable is told 3 players (gpsp_cable_players)"

echo
echo "== spectating: a game that takes two players, three in the session"
three 55610 FakeCore seats HARNESS_BUTTONS=7
expect "$OUT/seats-h.log" "this game takes 2 players; players 3-3 watch" "a two-seat game: player 3 watches"
expect "$OUT/seats-g2.log" "this device watches" "the third device is told it watches"
expect "$OUT/seats-h.log" "p0=7 p1=7 p2=0" "its input is neutral on the host"
forbid "$OUT/seats-g1.log" "DESYNC" "no desync"

echo
echo "== spectating: a two-seat game starts without the player who only watches"
PORT=55613
printf 'role=host\nport=%d\nplayers=3\ninput_delay=4\n' "$PORT" > "$OUT/ns-h.sess"
printf 'role=client\npeer=127.0.0.1\nport=%d\nplayers=3\ninput_delay=4\n' "$PORT" > "$OUT/ns-c.sess"
FAKE_CORE_NAME=FakeCore HARNESS_BUTTONS=3 NETPLAY_REAL_CORE="$OUT/fake_libretro.so" NETPLAY_SESSION="$OUT/ns-h.sess" \
	"$OUT/harness" "$SHIM" 1500 5 > "$OUT/ns-h.log" 2>&1 &
P_H=$!
sleep 0.1
FAKE_CORE_NAME=FakeCore HARNESS_BUTTONS=4 NETPLAY_REAL_CORE="$OUT/fake_libretro.so" NETPLAY_SESSION="$OUT/ns-c.sess" \
	"$OUT/harness" "$SHIM" 1500 5 > "$OUT/ns-g.log" 2>&1 &
P_G=$!
sleep 3
FAKE_CORE_NAME=FakeCore NETPLAY_REAL_CORE="$OUT/fake_libretro.so" NETPLAY_SESSION="$OUT/ns-c.sess" \
	"$OUT/harness" "$SHIM" 850 5 > "$OUT/ns-w.log" 2>&1 &
P_W=$!
wait "$P_H" "$P_G" "$P_W" || true
expect "$OUT/ns-g.log" "session totals: 1[0-9]{3} frames" "the two players play from the start"
expect "$OUT/ns-w.log" "this device watches" "the third joins later and watches"
expect "$OUT/ns-w.log" "in sync at frame" "in sync"
forbid "$OUT/ns-g.log" "timed out" "nobody times out waiting for it"

echo
echo "== spectating: a third device comes to a two-player game"
PORT=55611
printf 'role=host\nport=%d\ninput_delay=4\n' "$PORT" > "$OUT/sp-h.sess"
printf 'role=client\npeer=127.0.0.1\nport=%d\ninput_delay=4\n' "$PORT" > "$OUT/sp-c.sess"
FAKE_CORE_NAME=FakeCore HARNESS_BUTTONS=3 NETPLAY_REAL_CORE="$OUT/fake_libretro.so" NETPLAY_SESSION="$OUT/sp-h.sess" \
	"$OUT/harness" "$SHIM" 1500 5 > "$OUT/sp-h.log" 2>&1 &
P_H=$!
sleep 0.1
FAKE_CORE_NAME=FakeCore HARNESS_BUTTONS=4 NETPLAY_REAL_CORE="$OUT/fake_libretro.so" NETPLAY_SESSION="$OUT/sp-c.sess" \
	"$OUT/harness" "$SHIM" 1500 5 > "$OUT/sp-g.log" 2>&1 &
P_G=$!
sleep 2
FAKE_CORE_NAME=FakeCore HARNESS_BUTTONS=9 NETPLAY_REAL_CORE="$OUT/fake_libretro.so" NETPLAY_SESSION="$OUT/sp-c.sess" \
	"$OUT/harness" "$SHIM" 700 5 > "$OUT/sp-w.log" 2>&1 &
P_W=$!
sleep 3
# and one with another game: refused, the others play on
FAKE_CORE_NAME=FakeCore HARNESS_ROM_ID=another-game NETPLAY_REAL_CORE="$OUT/fake_libretro.so" \
	NETPLAY_SESSION="$OUT/sp-c.sess" "$OUT/harness" "$SHIM" 200 5 > "$OUT/sp-x.log" 2>&1 &
P_X=$!
wait "$P_H" "$P_G" "$P_W" || true
kill "$P_X" 2>/dev/null || true; wait "$P_X" 2>/dev/null || true
expect "$OUT/sp-h.log" "the new device watches" "the host takes the third device as a spectator"
expect "$OUT/sp-w.log" "assigned client_id=2 \\(players=2\\)" "it is told it is past the two players"
expect "$OUT/sp-w.log" "this device watches" "and that it watches"
expect "$OUT/sp-w.log" "in sync at frame" "the spectator follows the game in sync"
expect "$OUT/sp-h.log" "has another game or core: refused" "a device with another game is refused"
forbid "$OUT/sp-h.log" "incompatible" "and the players' game is not ended"
expect "$OUT/sp-g.log" "p0=3 p1=4 " "the players' inputs are theirs alone"
expect "$OUT/sp-g.log" "session totals: 1[0-9]{3} frames" "the players play the whole game"
forbid "$OUT/sp-g.log" "DESYNC" "no desync for the players"

echo
echo "== spectating: a spectator comes to a rollback game"
PORT=55612
printf 'role=host\nport=%d\ninput_delay=2\nrollback=1\n' "$PORT" > "$OUT/rb-h.sess"
printf 'role=client\npeer=127.0.0.1\nport=%d\ninput_delay=2\nrollback=1\n' "$PORT" > "$OUT/rb-c.sess"
FAKE_CORE_NAME=FakeCore HARNESS_BUTTONS=3 NETPLAY_REAL_CORE="$OUT/fake_libretro.so" NETPLAY_SESSION="$OUT/rb-h.sess" \
	"$OUT/harness" "$SHIM" 1500 5 > "$OUT/rb-h.log" 2>&1 &
P_H=$!
sleep 0.1
FAKE_CORE_NAME=FakeCore HARNESS_BUTTONS=4 NETPLAY_REAL_CORE="$OUT/fake_libretro.so" NETPLAY_SESSION="$OUT/rb-c.sess" \
	"$OUT/harness" "$SHIM" 1500 5 > "$OUT/rb-g.log" 2>&1 &
P_G=$!
sleep 2.5
FAKE_CORE_NAME=FakeCore NETPLAY_REAL_CORE="$OUT/fake_libretro.so" NETPLAY_SESSION="$OUT/rb-c.sess" \
	"$OUT/harness" "$SHIM" 600 5 > "$OUT/rb-w.log" 2>&1 &
P_W=$!
wait "$P_H" "$P_G" "$P_W" || true
expect "$OUT/rb-h.log" "rollback agreed with the peer" "the two players agreed rollback"
expect "$OUT/rb-h.log" "a spectator joined a rollback game: lockstep" "a spectator turns the game to lockstep"
expect "$OUT/rb-g.log" "rollback ended on the guest" "the guest leaves rollback with it"
expect "$OUT/rb-g.log" "session totals: 1[0-9]{3} frames" "the players play on"
expect "$OUT/rb-w.log" "in sync at frame" "the spectator follows in sync"
forbid "$OUT/rb-g.log" "DESYNC" "no desync"

echo
echo "== legacy (2-player-only) peer rejected on 3-player host"
PORT=55605
printf 'role=host\nport=%d\nplayers=3\nmode=link\n' "$PORT" > "$OUT/hleg.sess"
printf 'role=client\npeer=127.0.0.1\nport=%d\nmode=link\n' "$PORT" > "$OUT/cleg.sess"

NETPLAY_REAL_CORE="$OUT/fake_libretro.so" NETPLAY_SESSION="$OUT/hleg.sess" \
	"$OUT/harness" "$SHIM" 60 15 > "$OUT/hleg.log" 2>&1 &
P_H=$!
sleep 0.1
NETLINK_TEST_FEATURES=legacy \
	NETPLAY_REAL_CORE="$OUT/fake_libretro.so" NETPLAY_SESSION="$OUT/cleg.sess" \
	"$OUT/harness" "$SHIM" 60 15 > "$OUT/cleg.log" 2>&1 &
P_C=$!
wait "$P_H" "$P_C" || true

expect "$OUT/hleg.log" "peer does not support >2 players" "3-player host rejected legacy peer"

echo
if [ "$FAIL" -eq 0 ]; then
	echo "PASS"
else
	echo "FAIL"
	exit 1
fi
