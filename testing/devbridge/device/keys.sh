#!/bin/sh
#
# Press buttons on this device with exact timing.
#
# DevBridge's BTN sends press and release as two separate remote calls, so a
# hold is really "hold + one round trip". Over an ad hoc link reached through
# the host that is a second or more, which auto-repeats menus (Advance Wars 2
# moves two entries) or misses edge-triggered ones. Run on the device, a hold is
# what it says.
#
#   keys.sh [--bg] STEP...
#     STEP = BUTTONS:HOLD:GAP   BUTTONS joined with +, seconds (fractions ok)
#          | sleep:SECS
#          | stick-right|stick-left|stick-up|stick-down:HOLD:GAP
#            left stick at full tilt, then centred (event written straight
#            into KEYS_STICK_DEV, /dev/input/event3 by default: the pad
#            RetroArch reads on the Brick)
#     --bg   detach and return at once, so both devices can be driven together
#
#   keys.sh a+b+start+select:0.4:4 right:0.2:0.4 start:0.3:2

if [ "$1" = --bg ]; then
	shift
	# Out of the caller's session: a plain & dies with an adb shell when it
	# returns (over SSH it survives). The Brick's BusyBox has no setsid, but
	# start-stop-daemon -b detaches the same way.
	if command -v setsid >/dev/null 2>&1; then
		setsid sh "$0" "$@" </dev/null >/dev/null 2>&1 &
	elif command -v start-stop-daemon >/dev/null 2>&1; then
		# A pidfile left by an earlier call whose pid now belongs to another
		# shell would make it refuse to start, so start from none.
		rm -f "/tmp/netplay-bg.$$.pid"
		start-stop-daemon -S -b -m -p "/tmp/netplay-bg.$$.pid" -x /bin/sh -- "$0" "$@"
	else
		sh "$0" "$@" </dev/null >/dev/null 2>&1 &
	fi
	exit 0
fi

# A menu in front means the game is gone (crashed or quit): pressing on would
# walk the device through NextUI or toggle DevBridge's own settings. On spruce
# both spruce's menu and DevBridge's are PyUI (mainui.py).
in_menu() {
	# muOS: its menus exit for a game, which Pickles (muxretro) or RetroArch runs.
	if [ -d /opt/muos/script ]; then
		pidof muxretro retroarch >/dev/null 2>&1 && return 1
		return 0
	fi
	# Android: its launcher stays up behind the game. Ask which is in front.
	if [ -x /data/local/tmp/devbridge/bin/protocol ]; then
		case $(/data/local/tmp/devbridge/bin/protocol status) in
		*foreground=game*) return 1 ;;
		*) return 0 ;;
		esac
	fi
	# A game in front means keys go to the game, even where the menu
	# process stays resident during play: spruce on the A30 keeps PyUI's
	# MainUI (mainui.py) alive under the game, so its command line alone
	# proves nothing. Only a menu with no game under it refuses.
	# Brackets keep grep from finding its own command line.
	# DS games run outside RetroArch: spruce's DSperate (or a test build of
	# it) and DraStic.
	grep -qs -e 'RetroArch/ra' -e 'netplay/ra/' -e 'minarch[.]elf' \
		-e '/[d]sperate' -e '/[d]rastic' \
		${KEYS_PROC_ROOT:-/proc}/[0-9]*/cmdline && return 1
	grep -qs -e 'nextui[.]elf' -e 'DevBridge[.]pak/launch[.]sh' -e 'mainui[.]py' \
		${KEYS_PROC_ROOT:-/proc}/[0-9]*/cmdline
}

IN=${KEYS_IN:-$(ls /mnt/SDCARD/Tools/*/DevBridge.pak/bin/input /mnt/SDCARD/App/DevBridge/bin/input /mnt/mmc/MUOS/application/DevBridge/bin/muos-input /mnt/sdcard/MUOS/application/DevBridge/bin/muos-input 2>/dev/null | head -1)}
[ -x "$IN" ] || { echo "keys.sh: DevBridge input helper not found" >&2; exit 1; }

# On spruce every event is its own sendevent process, about 60 ms on an
# RG35XXH, so a tap's release lands that much after its hold: 0.12 s became
# 0.18 s and Advance Wars 2's menu moved five entries for three presses. Time
# release-all once (17 events, all no-ops) and take one event's cost off each
# tap. NextUI's helper is a single process, so nothing to correct there.
event_ms=0
case $IN in /mnt/SDCARD/App/DevBridge/*)
	cache=/tmp/netplay-devbridge/event-ms
	if ! read -r event_ms 2>/dev/null < "$cache"; then
		t0=$(cut -d' ' -f1 /proc/uptime)
		"$IN" release-all >/dev/null
		t1=$(cut -d' ' -f1 /proc/uptime)
		event_ms=$(awk -v a="$t0" -v b="$t1" 'BEGIN { printf "%d", (b - a) * 1000 / 17 }')
		mkdir -p "${cache%/*}" && echo "$event_ms" > "$cache"
	fi ;;
esac

STICK_DEV=${KEYS_STICK_DEV:-/dev/input/event3}
# One struct input_event (aarch64: 16 bytes of time, type, code, value) for
# the left stick, then a SYN_REPORT. Values are +-32767 or 0.
stick_event() { # <code 0=X 1=Y> <value: max|min|0>
	t='\000\000\000\000\000\000\000\000\000\000\000\000\000\000\000\000'
	case $2 in
	max) v='\377\177\000\000' ;;
	min) v='\001\200\377\377' ;;
	*)   v='\000\000\000\000' ;;
	esac
	printf "$t\\003\\000\\00$1\\000$v$t\\000\\000\\000\\000\\000\\000\\000\\000" > "$STICK_DEV"
}

for step in "$@"; do
	in_menu && { echo "keys.sh: a menu is in front, not pressing" >&2; exit 1; }
	case $step in
	sleep:*) sleep "${step#sleep:}"; continue ;;
	stick-*)
		dir=${step%%:*}; rest=${step#*:}; hold=${rest%%:*}; gap=${rest#*:}
		case $dir in
		stick-right) code=0 v=max ;;
		stick-left)  code=0 v=min ;;
		stick-down)  code=1 v=max ;;
		stick-up)    code=1 v=min ;;
		*) echo "keys.sh: unknown step $dir" >&2; exit 1 ;;
		esac
		# The kernel keeps the value (EVIOCGABS on the Brick). Whether a core
		# sees it depends on RetroArch's remap: spruce's ParaLLEl N64 remap
		# unbinds the stick axes and puts the D-pad on the left stick, so
		# there press up/down/left/right instead (armN64 has no remap).
		stick_event "$code" "$v"; sleep "$hold"; stick_event "$code" 0; sleep "$gap"
		continue ;;
	esac
	buttons=${step%%:*}; rest=${step#*:}; hold=${rest%%:*}; gap=${rest#*:}
	# One button: tap holds and releases inside one call. On spruce each call
	# is a shell plus sendevent, and a separate release lands late enough to
	# turn a 0.3 s hold into a menu auto-repeat.
	case $buttons in *+*) ;; *)
		"$IN" tap "$buttons" "$(awk -v s="$hold" -v e="$event_ms" \
			'BEGIN { ms = s * 1000 - e; if (ms < 20) ms = 20; printf "%d", ms }')" >/dev/null || exit 1
		sleep "$gap"
		continue ;;
	esac
	for b in $(echo "$buttons" | tr + ' '); do "$IN" press "$b" >/dev/null || exit 1; done
	sleep "$hold"
	for b in $(echo "$buttons" | tr + ' '); do "$IN" release "$b" >/dev/null; done
	sleep "$gap"
done
