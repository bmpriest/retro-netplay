#!/bin/sh
# Android: DevBridge's endpoint knows how.
if [ -x /data/local/tmp/devbridge/bin/protocol ]; then
	exec /data/local/tmp/devbridge/bin/protocol quit-game
fi

#
# Quit an emulator so its launcher archives the netplay log, whatever it
# takes.
#
#   quit.sh dsp|nds|minarch|retroarch
#
# First through the emulator's own menu, as a player would:
#   dsp  DSperate's pause menu: a MENU tap opens it, UP wraps to Quit
#   nds  DraStic's menu: MENU, UP (wraps to About), UP (Exit DraStic), A.
#        0.2 s holds: 0.3 s auto-repeats there (two rows a press, and A
#        landed on Restart game), and an H700 dropped 0.15 s ones.
#   minarch  MinArch's menu: MENU, UP (wraps to Quit, the last entry, so an
#        extra menu entry in a modified NextUI does not move it), A. DevBridge's QUIT_GAME
#        does the same with remote presses, which a tunnel stretches into
#        auto-repeats, and an older NextUI's menu may differ: hence the
#        fallbacks.
#   retroarch  spruce's RetroArch: its QUIT network command (DevBridge's
#        spruce-ra-command). `minarch` means this too where no MinArch runs,
#        so the same test quits a game on NextUI and on spruce.
#   onion  Onion's RetroArch: DevBridge handed back to Onion's runtime, then
#        QUIT on RetroArch's command port, as DevBridge's QUIT_GAME does.
#        `minarch` means this on Onion.
# If the emulator is still running 25 s later, SIGTERM, then SIGKILL: DraStic
# on an H700 catches SIGTERM and can hang in its own shutdown. Either way the
# launcher goes on to archive the log. Prints "quit: menu|term|kill"; exits
# non-zero only if the emulator would not die at all.

# muOS: DevBridge asks Pickles or RetroArch to quit. Never killed from here.
if [ -d /opt/muos/script ]; then
	pidof muxretro retroarch >/dev/null 2>&1 || { echo "quit: nothing running"; exit 0; }
	for db in /mnt/mmc/MUOS/application/DevBridge /mnt/sdcard/MUOS/application/DevBridge; do
		[ -f "$db/bin/protocol" ] && break
	done
	sh "$db/bin/protocol" quit-game >/dev/null || exit 1
	i=0
	while pidof muxretro retroarch >/dev/null 2>&1; do
		i=$((i + 1))
		[ "$i" -le 25 ] || { echo "quit: the game is still running 25 s after quit-game; not killing it" >&2; exit 1; }
		sleep 1
	done
	echo "quit: menu"
	exit 0
fi

HERE=$(dirname "$0")
mode=$1
# RetroArch by name (ra64.universal, ra64.h700): Netplay's hook runs the real
# binary from /tmp under the same name. Plain BusyBox regex, no alternation.
ra_pids() { pgrep 'ra[36][24]\.' 2>/dev/null; }
[ "$mode" = minarch ] && ! pidof minarch.elf >/dev/null 2>&1 && ra_pids >/dev/null && mode=retroarch
# Onion runs RetroArch as `retroarch`; DevBridge is handed back to Onion's
# runtime first (onion-next), or the device returns to Onion's menu.
ONION_NEXT=/mnt/SDCARD/App/DevBridge/bin/onion-next
# spruce has a .tmp_update too (its updater), and DevBridge installs the Onion
# helper on every card: only a card without spruce is Onion.
if [ -d /mnt/SDCARD/.tmp_update ] && [ ! -d /mnt/SDCARD/spruce ] && [ -x "$ONION_NEXT" ]; then
	case "$mode" in minarch|retroarch) mode=onion ;; esac
	if [ "$mode" = any ]; then
		if pidof retroarch >/dev/null 2>&1; then mode=onion
		elif pidof drastic >/dev/null 2>&1; then
			# Killing DraStic froze a Mini Flip once: it quits with MENU+L1.
			echo "quit: DraStic on Onion - quit it on the device (MENU+L1)" >&2
			exit 1
		else
			echo "quit: nothing running"
			exit 0
		fi
	fi
fi
if [ "$mode" = any ]; then
	if ra_pids >/dev/null; then mode=retroarch
	elif pidof minarch.elf >/dev/null 2>&1; then mode=minarch
	elif pidof dsperate >/dev/null 2>&1; then mode=dsp
	elif pidof drastic >/dev/null 2>&1; then mode=nds
	else
		for p in mupen64plus flycast PPSSPPSDL_TrimUI PPSSPPSDL_Flip PPSSPPSDL_h700 PPSSPPSDL_A30; do
			if pidof "$p" >/dev/null 2>&1; then
				killall "$p" 2>/dev/null
				sleep 2
				pidof "$p" >/dev/null 2>&1 && killall -9 "$p" 2>/dev/null
				echo "quit: term ($p)"
				exit 0
			fi
		done
		echo "quit: nothing running"
		exit 0
	fi
fi
case $mode in
dsp) proc=dsperate; keys="menu:0.12:0.8 up:0.12:0.4 a:0.12:0" ;;
nds) proc=drastic;  keys="menu:0.2:2 up:0.2:0.7 up:0.2:0.7 a:0.2:0"
	# Onion's DraStic has no quit in a Menu-button menu: MENU+L1 exits
	# (onionui.github.io/docs/emulators/nds). MENU+UP there moves the pen.
	[ -d /mnt/SDCARD/.tmp_update/onionVersion ] && keys="menu+l1:0.3:0" ;;
minarch) proc=minarch.elf; keys="menu:0.12:1.5 up:0.1:0.6 a:0.12:0" ;;
retroarch) proc=retroarch ;;
onion) proc=onion ;;
*) echo "usage: quit.sh dsp|nds|minarch|retroarch|onion|any" >&2; exit 2 ;;
esac

alive() {
	if [ "$proc" = retroarch ]; then ra_pids >/dev/null
	elif [ "$proc" = onion ]; then pidof retroarch >/dev/null 2>&1
	else pidof "$proc" >/dev/null 2>&1; fi
}

stop() {  # stop [-9]
	if [ "$proc" = retroarch ]; then
		# shellcheck disable=SC2046
		kill $1 $(ra_pids) 2>/dev/null
	elif [ "$proc" = onion ]; then
		killall $1 retroarch 2>/dev/null
	else
		killall $1 "$proc" 2>/dev/null
	fi
}

gone_within() {  # gone_within SECONDS
	_i=0
	while alive; do
		[ "$_i" -ge "$1" ] && return 1
		sleep 1; _i=$((_i + 1))
	done
	return 0
}

alive || { echo "quit: $proc was not running"; exit 0; }
if [ "$proc" = retroarch ]; then
	# RetroArch may close its command socket before replying; the exit below
	# is the acknowledgement.
	/mnt/SDCARD/App/DevBridge/bin/spruce-ra-command QUIT >/dev/null 2>&1
elif [ "$proc" = onion ]; then
	"$ONION_NEXT" devbridge >/dev/null
	printf QUIT | /mnt/SDCARD/App/DevBridge/bin/arm/udpsend 127.0.0.1 55355 >/dev/null 2>&1
else
	# shellcheck disable=SC2086
	sh "$HERE/keys.sh" $keys
fi
# MinArch: over a slow link (Tailscale on cellular, 2026-11-17) the host's
# menu opened late, the DOWNs went before it, and A opened Options instead
# of quitting. If it is still up, B out of whatever opened (a B in the game
# itself is harmless here) and try again with room for the menu to appear.
if [ "$proc" = minarch.elf ] && ! gone_within 12; then
	echo "quit: $proc still running 12 s after its menu's quit; backing out and retrying" >&2
	sh "$HERE/keys.sh" b:0.12:1 b:0.12:1 b:0.12:2
	sh "$HERE/keys.sh" menu:0.12:3 up:0.1:1 a:0.12:0
fi
gone_within 25 && { echo "quit: menu"; exit 0; }
# Onion (Mini Flip, 2026-11-23): a signalled DraStic hung on the way out and
# took the whole device with it. Leave it running; a person decides.
if [ "$proc" = drastic ] && [ -d /mnt/SDCARD/.tmp_update/onionVersion ]; then
	echo "quit: drastic still running 25 s after MENU+L1; not killing it on Onion" >&2
	exit 1
fi
# NextUI on H700: a SIGTERMed minarch, DevBridge relaunching, and the device
# powered itself off three seconds later (2026-11-15, RG35XXH). Until that is
# understood, leave the emulator running and say so; a person decides.
if [ "$proc" = minarch.elf ] && [ -d /mnt/SDCARD/.system/h700 ]; then
	echo "quit: $proc still running 25 s after its menu's quit; not killing it on NextUI H700" >&2
	exit 1
fi
# NextUI tg5040: a SIGTERMed minarch runs PLAT_powerOff - keymon, batmon and
# audiomon killed, backlight 0, /tmp/poweroff - and DevBridge relaunching over
# it left a dark Brick whose buttons stayed dead (2026-11-17). SIGKILL skips
# that path; the launcher still archives the log.
if [ "$proc" = minarch.elf ] && [ -d /mnt/SDCARD/.system/tg5040 ]; then
	echo "quit: $proc still running 25 s after its menu's quit; SIGKILL (SIGTERM powers NextUI off)" >&2
	stop -9
	gone_within 10 && { echo "quit: kill"; exit 0; }
	echo "quit: $proc survived SIGKILL" >&2
	exit 1
fi
echo "quit: $proc still running 25 s after its menu's quit; SIGTERM" >&2
stop
gone_within 15 && { echo "quit: term"; exit 0; }
echo "quit: $proc ignored SIGTERM for 15 s; SIGKILL" >&2
stop -9
gone_within 10 && { echo "quit: kill"; exit 0; }
echo "quit: $proc survived SIGKILL" >&2
exit 1
