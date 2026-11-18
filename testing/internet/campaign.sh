#!/bin/sh
#
# The internet test campaign: every system over transport=enet, two devices on
# USB ADB, armed through the rendezvous server the way the app does it
# (ctl host internet / join internet), several passes for comparison.
#
#   campaign.sh HOST_SERIAL GUEST_SERIAL OUT_DIR [PASSES]
#
# Each pass, re-arming between phases:
#   lockstep   FC, SFC, MD, GB/GBC (Gambatte dual), PS, NDS (DSperate)
#   rollback   FC, SFC, MD with ctl set rollback 1 on both
#   armgba     GB, GBC, GBA on armGBA.pak in Together mode
#   mgba       GBA on mGBA Dual: armGBA outranks it for GBA, so the guest's
#              armGBA core is hidden while this phase arms and runs
# PHASES picks some of them ("lockstep rollback mgba armgba" by default), TESTS
# narrows a phase to the named tests, RECORD=1 runs run.sh --record.
# Before each test: both devices on their own networks (logged), no game left
# running from the last one (quit, then killed). Everything run.sh prints goes
# to OUT_DIR/campaign.log; OUT_DIR/summary.txt has one line per test.
#
# Run from the repository root. DEVBRIDGE must point at DevBridge.pak when
# run from a worktree.
set -u
H=$1 G=$2 OUT=$3 PASSES=${4:-2}
: "${PHASES:=lockstep rollback mgba armgba}" "${TESTS:=}" "${RECORD:=0}"
ARMGBA_PAK=/mnt/SDCARD/Emus/tg5040/armGBA.pak
mkdir -p "$OUT"
LOG=$OUT/campaign.log SUM=$OUT/summary.txt
T=testing/devbridge
: "${DEVBRIDGE:=$HOME/dev/sbcs/my-paks/DevBridge.pak}"
export DEVBRIDGE

say() { echo "[$(date '+%F %T')] $*" | tee -a "$LOG"; }
ctl() { adb -s "$1" shell "sh /tmp/netplay-devbridge/ctl.sh $2" </dev/null | tr -d '\r'; }
on() { adb -s "$1" shell "$2" </dev/null | tr -d '\r'; }

networks() {
	for d in "$H" "$G"; do
		ssid=$(on "$d" 'iw dev wlan0 link 2>/dev/null | sed -n "s/.*SSID: //p"')
		ip=$(on "$d" 'ip -4 addr show wlan0 | sed -n "s/.*inet \([0-9.]*\).*/\1/p"')
		say "  $d on ${ssid:-?} ${ip:-no address}"
	done
}

no_game() {
	for d in "$H" "$G"; do
		if [ -n "$(on "$d" 'pidof minarch.elf')" ]; then
			say "  $d: a game is still running; quitting it"
			on "$d" 'sh /tmp/netplay-devbridge/quit.sh minarch >/dev/null 2>&1; sleep 2; pidof minarch.elf >/dev/null && kill -9 $(pidof minarch.elf); true'
		fi
		on "$d" 'pidof netplay.elf >/dev/null && kill -9 $(pidof netplay.elf); rm -f /tmp/netplay-inet-relay-only /tmp/netplay-test-delay-change /tmp/netplay-dump-checks; true'
	done
}

# arm ROLLBACK ARMGBA_MODE: a fresh internet session.
arm() {
	for d in "$H" "$G"; do
		ctl "$d" off >/dev/null
		ctl "$d" "set rollback $1" >/dev/null
	done
	ctl "$H" "core-option armgba_link_mode $2" >/dev/null
	ctl "$H" "core-option armgba_link_players 2" >/dev/null
	out=$(ctl "$H" "host internet" | tail -1)
	room=$(echo "$out" | sed -n 's/.*room \([0-9]*\), passkey \([A-Z]*\).*/\1/p')
	key=$(echo "$out" | sed -n 's/.*room \([0-9]*\), passkey \([A-Z]*\).*/\2/p')
	if [ -z "$room" ]; then say "  host did not arm: $out"; return 1; fi
	sleep 5
	jout=$(ctl "$G" "join internet $room $key" | tail -1)
	say "  armed room $room (rollback=$1, armgba=$2): $jout"
	case $jout in ok*) return 0 ;; *) return 1 ;; esac
}

# run PASS PHASE TEST
run() {
	no_game
	networks
	name=$(basename "$3" .test)
	say "pass $1 $2 $name"
	start=$(date +%s)
	tmp=$(mktemp)
	rec=; [ "$RECORD" = 1 ] && rec=--record
	sh "$T/run.sh" $rec --keep-going "adb:$H" "adb:$G" "$3" > "$tmp" 2>&1
	cat "$tmp" >> "$LOG"
	result=$(sed -n "s/^== $name: \([A-Z]*\).*/\1/p" "$tmp" | tail -1)
	fps=$(sed -n 's/^pacing: .*, \([0-9.]* fps\) average/\1/p' "$tmp" | tr '\n' ' ')
	stalls=$(sed -n 's/^stalls: [0-9]* of [0-9]* frames (\([0-9.]*%\)).*/\1/p' "$tmp" | tr '\n' ' ')
	delay=$(sed -n 's/^input delay: .*average \([0-9.]* frames\).*/\1/p' "$tmp" | head -1)
	why=$(grep -E "^FAIL:|does not match|not found|timed out|DESYNC" "$tmp" | head -2 | cut -c1-110 | tr '\n' ' ')
	printf '%s\t%s\t%-28s %-4s %4ss  fps %-16s stalls %-12s delay %-11s %s\n' \
		"$1" "$2" "$name" "${result:-?}" "$(( $(date +%s) - start ))" "${fps:--}" "${stalls:--}" "${delay:--}" "$why" >> "$SUM"
	rm -f "$tmp"
}

# phase PASS NAME ROLLBACK ARMGBA_MODE TEST...
phase() {
	ph_pass=$1 ph_name=$2 ph_rb=$3 ph_mode=$4; shift 4   # run() owns $name
	case " $PHASES " in *" $ph_name "*) ;; *) return 0 ;; esac
	no_game
	# One retry: an arm can fall over on a dropped link like any other.
	if arm "$ph_rb" "$ph_mode" || { no_game; sleep 5; arm "$ph_rb" "$ph_mode"; }; then
		for t in "$@"; do
			[ -z "$TESTS" ] || case " $TESTS " in *" $t "*) ;; *) continue ;; esac
			run "$ph_pass" "$ph_name" "$T/$t.test"
		done
	else printf '%s\t%s\tnot armed\n' "$ph_pass" "$ph_name" >> "$SUM"; fi
}

# The whole pak, with the session off: arming stages and mounts Netplay's
# wrapper over it, so hiding only the core file does not hold.
hide_armgba() {
	ctl "$G" off >/dev/null
	on "$G" "[ -d $ARMGBA_PAK ] && mv $ARMGBA_PAK $ARMGBA_PAK.hidden; true"
}
show_armgba() {
	ctl "$G" off >/dev/null
	on "$G" "[ -d $ARMGBA_PAK.hidden ] && mv $ARMGBA_PAK.hidden $ARMGBA_PAK; true"
}
trap show_armgba EXIT INT TERM

say "campaign: host $H, guest $G, $PASSES pass(es), phases: $PHASES${TESTS:+, tests: $TESTS}$([ "$RECORD" = 1 ] && echo ", recording")"
for pass in $(seq 1 "$PASSES"); do
	phase "$pass" lockstep 0 separate rcr sf2 sor2 tetris mariodx ctr dsp-mkds
	phase "$pass" rollback 1 separate rcr sf2 sor2
	case " $PHASES " in *" mgba "*)
		hide_armgba
		phase "$pass" mgba 0 separate mkart
		show_armgba ;;
	esac
	phase "$pass" armgba 0 together armgba-tetris-together armgba-mariodx-together armgba-mkart-together
done
no_game
for d in "$H" "$G"; do ctl "$d" off >/dev/null; ctl "$d" "set rollback 0" >/dev/null; done
ctl "$H" "core-option armgba_link_mode separate" >/dev/null
say "campaign done"
cat "$SUM"
