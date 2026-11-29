#!/bin/sh
#
# The test campaign: every system, two devices (NextUI or spruce) on USB ADB
# or SSH, several passes for comparison. TRANSPORT=internet (the default) arms
# through the rendezvous server the way the app does it (ctl host internet /
# join internet) and plays over transport=enet; TRANSPORT=lan arms Host over
# WiFi and joins the host's address; TRANSPORT=adhoc has the host create its
# ad hoc network (it must keep its house WiFi: ctl set adhoc_switch 0) and the
# guest join it. The guest then has no house address, so it is reached
# through an SSH tunnel via the host (a local port, ADHOC_PORT, 2222 by
# default), and its join and session end run detached on it, since its
# connection drops as it changes network. RELAY_ONLY=1 makes an internet guest
# reach the host only through its TURN relay.
#
#   campaign.sh HOST GUEST OUT_DIR [PASSES]
#
# HOST and GUEST as run.sh takes them: adb:SERIAL for USB ADB, [USER@]ADDRESS
# for SSH (root by default) by key, or by password with $DEVBRIDGE_PASSWORD
# (or $DEVBRIDGE_PASSWORD_<USER>) set. A bare ADB serial still works.
#
# Each pass, re-arming between phases:
#   lockstep   FC, SFC, MD, GB/GBC (Gambatte dual), PS, NDS (DSperate)
#   rollback   FC, SFC, MD with ctl set rollback 1 (the host decides; set on both)
#   armgba     GB, GBC, GBA on armGBA in Together mode (all three pinned to
#              it: the table runs Gambatte for GB and GBC)
#   armgba-sep the same in Separate mode (one console per device)
#   mgba       GBA on mGBA Dual, pinned (the table ranks armGBA first)
# Pins are the host's ctl engine SYS ENGINE, cleared at every arm; a pin both
# devices cannot run falls back to the table, and the host's broker.log says so.
# PHASES picks some of them ("lockstep rollback mgba armgba" by default), TESTS
# narrows a phase to the named tests, LOCKSTEP_TESTS, ROLLBACK_TESTS,
# MGBA_TESTS and ARMGBA_TESTS replace a phase's list, RECORD=1 runs run.sh
# --record. A device whose DevBridge presses buttons straight into the input
# device (no uinput: the Miyoo Mini family) has spruce's power-button
# watchdog paused for the run, which otherwise grabs that device for itself;
# it resumes at the end. Battery levels are logged with the networks, and
# the run stops (games quit, sessions off) before a test when a device is
# under MIN_BATTERY percent (20) or has lost MAX_BATTERY_DROP points (10)
# since the run began: a device that dies mid-test proves nothing, and an
# A30 "charging" on a weak supply lost 17 points in 40 minutes of play.
# Before each test: both devices on their own networks (logged), Wi-Fi power
# save off where iw can turn it off (spruce turns it back on when a game
# exits), no game left running from the last one (quit, then killed). Everything run.sh prints goes
# to OUT_DIR/campaign.log; OUT_DIR/summary.txt has one line per test.
#
# STOP_ON_FAIL=1 ends the run (game quit, sessions off) at the first test that
# fails for a reason that leaves nothing to compare - a desync, a disconnect,
# a harness error. A slow test, or one whose game showed a screen its script
# did not expect, still measured the session's pacing and sync; and TEST_TIMEOUT (seconds, 480 by default; 0 for none) stops
# a test that runs longer - a game left on a screen its script no longer
# expects would otherwise hold both devices until run.sh gave up.
#
# Run from the repository root. DEVBRIDGE must point at DevBridge.pak when
# run from a worktree.
set -u
# A bare serial (no dot, no colon) is ADB.
dev() { case $1 in *:*|*.*) echo "$1" ;; *) echo "adb:$1" ;; esac; }
H=$(dev "$1") G=$(dev "$2") OUT=$3 PASSES=${4:-2}
: "${PHASES:=lockstep rollback mgba armgba}" "${TESTS:=}" "${RECORD:=0}"
: "${TRANSPORT:=internet}" "${RELAY_ONLY:=0}" "${ADHOC_PORT:=2222}"
: "${STOP_ON_FAIL:=0}" "${TEST_TIMEOUT:=480}" "${MIN_BATTERY:=20}" "${MAX_BATTERY_DROP:=10}"
: "${LOCKSTEP_TESTS:=rcr sf2 sor2 tetris mariodx ctr dsp-mkds}" "${ROLLBACK_TESTS:=rcr sf2 sor2}"
: "${MGBA_TESTS:=mkart}" "${ARMGBA_TESTS:=armgba-tetris-together armgba-mariodx-together armgba-mkart-together}"
: "${ARMGBA_SEP_TESTS:=armgba-tetris-separate armgba-mariodx-separate armgba-mkart-separate}"
mkdir -p "$OUT"
LOG=$OUT/campaign.log SUM=$OUT/summary.txt
T=testing/devbridge
: "${DEVBRIDGE:=$HOME/dev/sbcs/my-paks/DevBridge.pak}"
export DEVBRIDGE

say() { echo "[$(date '+%F %T')] $*" | tee -a "$LOG"; }
: "${IDENTITY:=$HOME/.ssh/id_ed25519}"
ASKPASS=
if [ -n "${DEVBRIDGE_PASSWORD:-}${DEVBRIDGE_PASSWORD_root:-}${DEVBRIDGE_PASSWORD_spruce:-}" ]; then
	ASKPASS=$(mktemp "${TMPDIR:-/tmp}/campaign-askpass.XXXXXX")
	# ssh asks "USER@HOST's password: ": a per-user password wins.
	cat > "$ASKPASS" <<'EOF2'
#!/bin/sh
u=${1%%@*}
case $u in *[!A-Za-z0-9_]*|'') u= ;; esac
[ -n "$u" ] && eval "p=\${DEVBRIDGE_PASSWORD_$u:-}" && [ -n "$p" ] && { printf '%s\n' "$p"; exit 0; }
printf '%s\n' "${DEVBRIDGE_PASSWORD:-}"
EOF2
	chmod 700 "$ASKPASS"
fi
# sshx DEVICE COMMAND, stdin passed through. Key first, then the password.
sshx() {
	case $1 in
	adb:*) adb -s "${1#adb:}" shell "$2" | tr -d '\r'; return ;;
	esac
	a=$1 u=root sp=22
	case $a in *@*) u=${a%@*}; a=${a##*@} ;; esac
	case $a in *:*) sp=${a##*:}; a=${a%:*} ;; esac   # ADDRESS:PORT (the ad hoc tunnel)
	set -- "$a" "$2" -o ConnectTimeout=10 -o StrictHostKeyChecking=no -o UserKnownHostsFile=/dev/null -o LogLevel=ERROR
	if [ -n "$ASKPASS" ]; then
		ssh -p "$sp" -i "$IDENTITY" -o BatchMode=yes "$3" "$4" "$5" "$6" "$7" "$8" "$9" "${10}" "$u@$1" "$2" 2>/dev/null && return
		[ $? = 255 ] || return 1
		SSH_ASKPASS=$ASKPASS SSH_ASKPASS_REQUIRE=force setsid -w ssh -p "$sp" "$3" "$4" "$5" "$6" "$7" "$8" "$9" "${10}" \
			-o PubkeyAuthentication=no "$u@$1" "$2"
	else
		ssh -p "$sp" -i "$IDENTITY" -o BatchMode=yes "$3" "$4" "$5" "$6" "$7" "$8" "$9" "${10}" "$u@$1" "$2"
	fi
}
on() { sshx "$1" "$2" </dev/null; }
ctl() { on "$1" "sh /tmp/netplay-devbridge/ctl.sh $2"; }
# ctl.sh before run.sh has ever pushed it (/tmp empties on reboot).
push_helpers() {
	for d in "$H" "$G"; do
		case $d in
		adb:*) on "$d" "mkdir -p /tmp/netplay-devbridge"
		       for f in "$T"/device/*; do adb -s "${d#adb:}" push "$f" /tmp/netplay-devbridge/ >/dev/null; done ;;
		*) tar -C "$T/device" -cf - . | sshx "$d" \
			"mkdir -p /tmp/netplay-devbridge && tar -C /tmp/netplay-devbridge -xf -" ;;
		esac
	done
}

networks() {
	for d in "$H" "$G"; do
		# The H700 has no iw: wpa_cli there, and its driver's own power save.
		ssid=$(on "$d" '{ iw dev wlan0 link 2>/dev/null | sed -n "s/.*SSID: //p"; wpa_cli -i wlan0 status 2>/dev/null | sed -n "s/^ssid=//p"; } | head -1')
		ip=$(on "$d" 'ip -4 addr show wlan0 | sed -n "s/.*inet \([0-9.]*\).*/\1/p"')
		ps=$(on "$d" 'iw dev wlan0 set power_save off 2>/dev/null; iw dev wlan0 get power_save 2>/dev/null | sed "s/.*: //"; sed -n "s/.*LPS mode: //p" /proc/net/rtl*/wlan0/ps_info 2>/dev/null' | head -1)
		bat=$(battery "$d")
		say "  $d on ${ssid:-?} ${ip:-no address}, power save ${ps:-?}, battery ${bat:-?}%"
	done
}

# The battery percentage: sysfs, or the Miyoo Mini family's axp_test JSON.
battery() {
	on "$1" 'for b in /sys/class/power_supply/*battery*/capacity /sys/class/power_supply/battery/capacity; do
		[ -r "$b" ] && { cat "$b"; exit 0; }; done
		[ -x /customer/app/axp_test ] && /customer/app/axp_test 2>/dev/null | sed -n "s/.*\"battery\": *\([0-9]*\).*/\1/p"' 2>/dev/null | head -1 | tr -dc 0-9
}
BAT_START=
battery_start() {
	for d in "$H" "$G"; do BAT_START="$BAT_START $d=$(battery "$d")"; done
	say "  batteries at the start:$BAT_START"
}
# Exits the run when a device is too low or draining too fast.
battery_guard() {
	for d in "$H" "$G"; do
		now=$(battery "$d")
		if [ -z "$now" ]; then
			# A device that has gone quiet is the worst case: stop.
			on "$d" true >/dev/null 2>&1 || { say "STOP: $d does not answer (battery?)"; stop_run; }
			continue
		fi
		was=$(echo "$BAT_START" | tr ' ' '\n' | sed -n "s|^$d=||p")
		if [ "$now" -lt "$MIN_BATTERY" ] || { [ -n "$was" ] && [ $((was - now)) -ge "$MAX_BATTERY_DROP" ]; }; then
			say "STOP: $d battery ${now}% (was ${was:-?}%; limits ${MIN_BATTERY}% and a ${MAX_BATTERY_DROP}-point drop)"
			stop_run
		fi
	done
}
stop_run() {
	no_game
	for d in "$H" "$G"; do ctl "$d" off >/dev/null; done
	cat "$SUM" 2>/dev/null
	exit 3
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
	[ "$RELAY_ONLY" = 1 ] && on "$G" 'touch /tmp/netplay-inet-relay-only'
	true
}

# spruce's power-button watchdog holds `getevent -exclusive` on the Mini
# family's only input device, so presses DevBridge writes there never reach
# the game. Paused (and its grab dropped) where there is no uinput.
inputs_free() {
	for d in "$H" "$G"; do
		on "$d" '[ -e /dev/uinput ] && exit 0
			for p in $(ps | awk "/[p]ower_button_watchdog.sh/{print \$1}"); do kill -STOP $p; done
			for p in $(ps | awk "/[g]etevent -exclusive/{print \$1}"); do kill $p; done
			echo paused' | grep -q paused && say "  $d: power-button watchdog paused for the run"
	done
}
inputs_back() {
	for d in "$H" "$G"; do
		on "$d" 'for p in $(ps | awk "/[p]ower_button_watchdog.sh/{print \$1}"); do kill -CONT $p; done' 2>/dev/null
	done
}

# The guest's house-WiFi address, and the ad hoc tunnel while one is up.
G0=$G TUNNEL=
# Back on the house WiFi: the guest's session ended detached (its link to us
# drops as it leaves the ad hoc network), then its house address answers.
adhoc_down() {
	[ -n "$TUNNEL" ] || return 0
	on "$G" '(trap "" HUP; exec sh /tmp/netplay-devbridge/ctl.sh off) </dev/null >/tmp/np-off.out 2>&1 &'
	sleep 3
	kill "$TUNNEL" 2>/dev/null; TUNNEL= G=$G0
	for i in $(seq 40); do on "$G" true 2>/dev/null && return 0; sleep 3; done
	say "  guest $G0 did not come back to the house WiFi"
	return 1
}
# Host's ad hoc network, the guest joined to it, and the tunnel to the guest.
adhoc_arm() {
	out=$(ctl "$H" "host adhoc" | tail -1)
	case $out in ok*) ;; *) say "  host did not arm ad hoc: $out"; return 1 ;; esac
	on "$G" 'rm -f /tmp/np-join.out; (trap "" HUP; exec sh /tmp/netplay-devbridge/ctl.sh join adhoc 40) </dev/null >/tmp/np-join.out 2>&1 &'
	gip=
	for i in $(seq 40); do
		gip=$(ctl "$H" status | sed -n 's/^guest0=\(10\.[0-9.]*\)$/\1/p' | head -1)
		[ -n "$gip" ] && break
		sleep 3
	done
	[ -n "$gip" ] || { say "  no guest appeared on the host's ad hoc network"; return 1; }
	hu=root ha=$H
	case $ha in *@*) hu=${ha%@*}; ha=${ha##*@} ;; esac
	# A host that takes the key; else, with DEVBRIDGE_PASSWORD, the password
	# (a spruce Brick hosting the ad hoc network, 2026-11-29).
	if [ -n "$ASKPASS" ] && ! ssh -i "$IDENTITY" -o BatchMode=yes -o ConnectTimeout=10 -o StrictHostKeyChecking=no \
		-o UserKnownHostsFile=/dev/null -o LogLevel=ERROR "$hu@$ha" true 2>/dev/null; then
		SSH_ASKPASS=$ASKPASS SSH_ASKPASS_REQUIRE=force setsid ssh -o PubkeyAuthentication=no \
			-o StrictHostKeyChecking=no -o UserKnownHostsFile=/dev/null -o LogLevel=ERROR \
			-o ExitOnForwardFailure=yes -N -L "$ADHOC_PORT:$gip:22" "$hu@$ha" </dev/null &
	else
		ssh -i "$IDENTITY" -o BatchMode=yes -o StrictHostKeyChecking=no -o UserKnownHostsFile=/dev/null \
			-o LogLevel=ERROR -o ExitOnForwardFailure=yes -N -L "$ADHOC_PORT:$gip:22" "$hu@$ha" &
	fi
	TUNNEL=$!
	G=127.0.0.1:$ADHOC_PORT
	jout=
	for i in $(seq 40); do
		sleep 3
		jout=$(on "$G" 'cat /tmp/np-join.out 2>/dev/null' 2>/dev/null | tail -1)
		case $jout in ok*|error*) break ;; esac
	done
	say "  armed ad hoc, guest $gip via $G: $out / $jout"
	case $jout in ok*) return 0 ;; *) return 1 ;; esac
}

# arm ROLLBACK ARMGBA_MODE [SYS=ENGINE...]: a fresh internet session.
arm() {
	rb=$1 mode=$2; shift 2
	[ "$TRANSPORT" = adhoc ] && { adhoc_down || return 1; }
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
	if [ "$TRANSPORT" = adhoc ]; then
		adhoc_arm || return 1
		say "  (rollback=$rb, armgba=$mode${1:+, pins $*})"
		return 0
	fi
	if [ "$TRANSPORT" = lan ]; then
		hip=$(on "$H" 'ip -4 addr show wlan0 | sed -n "s/.*inet \([0-9.]*\).*/\1/p"' | head -1)
		out=$(ctl "$H" "host wifi" | tail -1)
		case $out in ok*) ;; *) say "  host did not arm: $out"; return 1 ;; esac
		sleep 3
		jout=$(ctl "$G" "join-peer $hip linkplay" | tail -1)
		say "  armed over WiFi, host $hip (rollback=$rb, armgba=$mode${1:+, pins $*}): $jout"
		case $jout in ok*) return 0 ;; *) return 1 ;; esac
	fi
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
	battery_guard
	no_game
	networks
	name=$(basename "$3" .test)
	say "pass $1 $2 $name"
	start=$(date +%s)
	tmp=$(mktemp)
	rec=; [ "$RECORD" = 1 ] && rec=--record
	sh "$T/run.sh" $rec --keep-going --identity "$IDENTITY" "$H" "$G" "$3" > "$tmp" 2>&1 &
	rpid=$!
	timed_out=0
	while kill -0 "$rpid" 2>/dev/null; do
		if [ "$TEST_TIMEOUT" -gt 0 ] && [ $(( $(date +%s) - start )) -ge "$TEST_TIMEOUT" ]; then
			# run.sh and what it started (devbridge.py, ssh); the game itself is
			# quit by no_game, never signalled.
			for c in $(ps -eo pid,ppid | awk -v p=$rpid '$2==p {print $1}'); do
				for g in $(ps -eo pid,ppid | awk -v p=$c '$2==p {print $1}'); do kill "$g" 2>/dev/null; done
				kill "$c" 2>/dev/null
			done
			kill "$rpid" 2>/dev/null
			timed_out=1
			echo "== $name: TIMEOUT after ${TEST_TIMEOUT}s" >> "$tmp"
			break
		fi
		sleep 5
	done
	wait "$rpid" 2>/dev/null
	# networks() turned power save off before the test; read it again, without
	# setting it, since a spruce Brick's came back on during play (2026-11-28)
	# and every power save period stalls lockstep.
	ps_after=
	for d in "$H" "$G"; do
		ps_after="$ps_after$(on "$d" 'iw dev wlan0 get power_save 2>/dev/null | sed "s/.*: //"; sed -n "s/.*LPS mode: //p" /proc/net/rtl*/wlan0/ps_info 2>/dev/null' | head -1 | tr ' ' _)/"
	done
	say "  power save after the test (host/guest): ${ps_after%/}"
	cat "$tmp" >> "$LOG"
	result=$(sed -n "s/^== $name: \([A-Z]*\).*/\1/p" "$tmp" | tail -1)
	[ "$timed_out" = 1 ] && result=TIMEOUT
	fps=$(sed -n 's/^pacing: .*, \([0-9.]* fps\) average/\1/p' "$tmp" | tr '\n' ' ')
	stalls=$(sed -n 's/^stalls: [0-9]* of [0-9]* frames (\([0-9.]*%\)).*/\1/p' "$tmp" | tr '\n' ' ')
	delay=$(sed -n 's/^input delay: .*average \([0-9.]* frames\).*/\1/p' "$tmp" | head -1)
	why=$(grep -E "^FAIL:|does not match|not found|timed out|DESYNC" "$tmp" | head -2 | cut -c1-110 | tr '\n' ' ')
	cp "$tmp" "$tmp.why"
	printf '%s\t%s\t%-28s %-4s %4ss  fps %-16s stalls %-12s delay %-11s ps %-12s %s\n' \
		"$1" "$2" "$name" "${result:-?}" "$(( $(date +%s) - start ))" "${fps:--}" "${stalls:--}" "${delay:--}" "${ps_after%/}" "$why" >> "$SUM"
	rm -f "$tmp"
	full=$(grep -E "^FAIL:|does not match|not found|timed out|DESYNC|disconnect|returned [1-9]|TIMEOUT" "$tmp.why" 2>/dev/null)
	if [ "$STOP_ON_FAIL" = 1 ] && [ "$result" != PASS ] && { [ "$result" = TIMEOUT ] ||
	   printf '%s\n' "$full" | grep -v "below [0-9]* fps" | grep -v "screen does not match" | grep -q .; }; then
		say "stopping: $name ${result:-?} (STOP_ON_FAIL)"
		no_game
		[ "$TRANSPORT" = adhoc ] && adhoc_down
		for d in "$H" "$G"; do ctl "$d" off >/dev/null; ctl "$d" "set rollback 0" >/dev/null; done
		cat "$SUM"
		rm -f "$tmp.why"
		exit 1
	fi
	rm -f "$tmp.why"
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

# Cleanup on the way out; INT and TERM exit (a trap alone would carry on).
trap 'adhoc_down; ctl "$H" "engine clear" >/dev/null; inputs_back; [ -n "$ASKPASS" ] && rm -f "$ASKPASS"' EXIT
trap 'exit 130' INT TERM

push_helpers
battery_start
battery_guard
inputs_free
say "campaign ($TRANSPORT$([ "$RELAY_ONLY" = 1 ] && echo ", relay only")): host $H, guest $G, $PASSES pass(es), phases: $PHASES${TESTS:+, tests: $TESTS}$([ "$RECORD" = 1 ] && echo ", recording")"
for pass in $(seq 1 "$PASSES"); do
	# shellcheck disable=SC2086 # the lists split on spaces
	{
	phase "$pass" lockstep 0 separate "" $LOCKSTEP_TESTS
	phase "$pass" rollback 1 separate "" $ROLLBACK_TESTS
	phase "$pass" mgba     0 separate "GBA=mgba-dual" $MGBA_TESTS
	phase "$pass" armgba   0 together "GB=armgba-together GBC=armgba-together GBA=armgba-together" $ARMGBA_TESTS
	phase "$pass" armgba-sep 0 separate "GB=armgba-separate GBC=armgba-separate GBA=armgba-separate" $ARMGBA_SEP_TESTS
	}
done
no_game
[ "$TRANSPORT" = adhoc ] && adhoc_down
for d in "$H" "$G"; do ctl "$d" off >/dev/null; ctl "$d" "set rollback 0" >/dev/null; done
ctl "$H" "engine clear" >/dev/null
ctl "$H" "core-option armgba_link_mode separate" >/dev/null
say "campaign done"
cat "$SUM"
