#!/bin/sh
#
# The internet test campaign: every system over transport=enet, two devices
# (NextUI or spruce) on USB ADB or SSH, armed through the rendezvous server the way the app does it
# (ctl host internet / join internet), several passes for comparison.
#
#   campaign.sh HOST GUEST OUT_DIR [PASSES]
#
# HOST and GUEST as run.sh takes them: adb:SERIAL for USB ADB, an address for
# root SSH by key. A bare ADB serial still works.
#
# Each pass, re-arming between phases:
#   lockstep   FC, SFC, MD, GB/GBC (Gambatte dual), PS, NDS (DSperate)
#   rollback   FC, SFC, MD with ctl set rollback 1 on both
#   armgba     GB, GBC, GBA on armGBA in Together mode (GB and GBC pinned to
#              it: the table runs Gambatte there)
#   mgba       GBA on mGBA Dual, pinned (the table ranks armGBA first)
# Pins are the host's ctl engine SYS ENGINE, cleared at every arm; a pin both
# devices cannot run falls back to the table, and the host's broker.log says so.
# PHASES picks some of them ("lockstep rollback mgba armgba" by default), TESTS
# narrows a phase to the named tests, RECORD=1 runs run.sh --record.
# Before each test: both devices on their own networks (logged), Wi-Fi power
# save off where iw can turn it off (spruce turns it back on when a game
# exits), no game left running from the last one (quit, then killed). Everything run.sh prints goes
# to OUT_DIR/campaign.log; OUT_DIR/summary.txt has one line per test.
#
# Run from the repository root. DEVBRIDGE must point at DevBridge.pak when
# run from a worktree.
set -u
# A bare serial (no dot, no colon) is ADB.
dev() { case $1 in *:*|*.*) echo "$1" ;; *) echo "adb:$1" ;; esac; }
H=$(dev "$1") G=$(dev "$2") OUT=$3 PASSES=${4:-2}
: "${PHASES:=lockstep rollback mgba armgba}" "${TESTS:=}" "${RECORD:=0}"
mkdir -p "$OUT"
LOG=$OUT/campaign.log SUM=$OUT/summary.txt
T=testing/devbridge
: "${DEVBRIDGE:=$HOME/dev/sbcs/my-paks/DevBridge.pak}"
export DEVBRIDGE

say() { echo "[$(date '+%F %T')] $*" | tee -a "$LOG"; }
: "${IDENTITY:=$HOME/.ssh/id_ed25519}"
on() {
	case $1 in
	adb:*) adb -s "${1#adb:}" shell "$2" </dev/null | tr -d '\r' ;;
	*) ssh -i "$IDENTITY" -o BatchMode=yes -o ConnectTimeout=10 -o StrictHostKeyChecking=accept-new \
		"root@$1" "$2" </dev/null ;;
	esac
}
ctl() { on "$1" "sh /tmp/netplay-devbridge/ctl.sh $2"; }
# ctl.sh before run.sh has ever pushed it (/tmp empties on reboot).
push_helpers() {
	for d in "$H" "$G"; do
		case $d in
		adb:*) on "$d" "mkdir -p /tmp/netplay-devbridge"
		       for f in "$T"/device/*; do adb -s "${d#adb:}" push "$f" /tmp/netplay-devbridge/ >/dev/null; done ;;
		*) tar -C "$T/device" -cf - . | ssh -i "$IDENTITY" -o BatchMode=yes "root@$d" \
			"mkdir -p /tmp/netplay-devbridge && tar -C /tmp/netplay-devbridge -xf -" ;;
		esac
	done
}

networks() {
	for d in "$H" "$G"; do
		# The H700 has no iw: wpa_cli there, and its driver's own power save.
		ssid=$(on "$d" '{ iw dev wlan0 link 2>/dev/null | sed -n "s/.*SSID: //p"; wpa_cli -i wlan0 status 2>/dev/null | sed -n "s/^ssid=//p"; } | head -1')
		ip=$(on "$d" 'ip -4 addr show wlan0 | sed -n "s/.*inet \([0-9.]*\).*/\1/p"')
		ps=$(on "$d" 'iw dev wlan0 set power_save off 2>/dev/null; iw dev wlan0 get power_save 2>/dev/null | sed "s/.*: //"; sed -n "s/.*LPS mode: //p" /proc/net/rtl8821cs/wlan0/ps_info 2>/dev/null' | head -1)
		say "  $d on ${ssid:-?} ${ip:-no address}, power save ${ps:-?}"
	done
}

no_game() {
	for d in "$H" "$G"; do
		# MinArch on NextUI, RetroArch (ra64.*) on spruce; quit.sh knows both.
		if [ -n "$(on "$d" 'pidof minarch.elf; pgrep "ra[36][24]\." 2>/dev/null')" ]; then
			say "  $d: a game is still running; quitting it"
			on "$d" 'sh /tmp/netplay-devbridge/quit.sh minarch >/dev/null 2>&1; sleep 2; for p in $(pidof minarch.elf) $(pgrep "ra[36][24]\." 2>/dev/null); do kill -9 $p; done; true'
		fi
		on "$d" 'pidof netplay.elf >/dev/null && kill -9 $(pidof netplay.elf); rm -f /tmp/netplay-inet-relay-only /tmp/netplay-test-delay-change /tmp/netplay-dump-checks; true'
	done
}

# arm ROLLBACK ARMGBA_MODE [SYS=ENGINE...]: a fresh internet session.
arm() {
	rb=$1 mode=$2; shift 2
	for d in "$H" "$G"; do
		ctl "$d" off >/dev/null
		ctl "$d" "set rollback $rb" >/dev/null
	done
	ctl "$H" "engine clear" >/dev/null
	for p in "$@"; do
		r=$(ctl "$H" "engine ${p%%=*} ${p#*=}" | tail -1)
		case $r in ok*) ;; *) say "  pin $p refused: $r"; return 1 ;; esac
	done
	ctl "$H" "core-option armgba_link_mode $mode" >/dev/null
	ctl "$H" "core-option armgba_link_players 2" >/dev/null
	out=$(ctl "$H" "host internet" | tail -1)
	room=$(echo "$out" | sed -n 's/.*room \([0-9]*\), passkey \([A-Z]*\).*/\1/p')
	key=$(echo "$out" | sed -n 's/.*room \([0-9]*\), passkey \([A-Z]*\).*/\2/p')
	if [ -z "$room" ]; then say "  host did not arm: $out"; return 1; fi
	sleep 5
	jout=$(ctl "$G" "join internet $room $key" | tail -1)
	say "  armed room $room (rollback=$rb, armgba=$mode${1:+, pins $*}): $jout"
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
	sh "$T/run.sh" $rec --keep-going --identity "$IDENTITY" "$H" "$G" "$3" > "$tmp" 2>&1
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

# phase PASS NAME ROLLBACK ARMGBA_MODE "SYS=ENGINE ..." TEST...
phase() {
	ph_pass=$1 ph_name=$2 ph_rb=$3 ph_mode=$4 ph_pins=$5; shift 5   # run() owns $name
	case " $PHASES " in *" $ph_name "*) ;; *) return 0 ;; esac
	no_game
	# One retry: an arm can fall over on a dropped link like any other.
	# shellcheck disable=SC2086 # the pins split on spaces
	if arm "$ph_rb" "$ph_mode" $ph_pins || { no_game; sleep 5; arm "$ph_rb" "$ph_mode" $ph_pins; }; then
		for t in "$@"; do
			[ -z "$TESTS" ] || case " $TESTS " in *" $t "*) ;; *) continue ;; esac
			run "$ph_pass" "$ph_name" "$T/$t.test"
		done
	else printf '%s\t%s\tnot armed\n' "$ph_pass" "$ph_name" >> "$SUM"; fi
}

trap 'ctl "$H" "engine clear" >/dev/null' EXIT INT TERM

push_helpers
say "campaign: host $H, guest $G, $PASSES pass(es), phases: $PHASES${TESTS:+, tests: $TESTS}$([ "$RECORD" = 1 ] && echo ", recording")"
for pass in $(seq 1 "$PASSES"); do
	phase "$pass" lockstep 0 separate "" rcr sf2 sor2 tetris mariodx ctr dsp-mkds
	phase "$pass" rollback 1 separate "" rcr sf2 sor2
	phase "$pass" mgba     0 separate "GBA=mgba-dual" mkart
	phase "$pass" armgba   0 together "GB=armgba-together GBC=armgba-together" \
		armgba-tetris-together armgba-mariodx-together armgba-mkart-together
done
no_game
for d in "$H" "$G"; do ctl "$d" off >/dev/null; ctl "$d" "set rollback 0" >/dev/null; done
ctl "$H" "engine clear" >/dev/null
ctl "$H" "core-option armgba_link_mode separate" >/dev/null
say "campaign done"
cat "$SUM"
