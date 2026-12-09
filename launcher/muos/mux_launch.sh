#!/bin/sh
# HELP: Multiplayer for two to four handhelds over LAN
# GRID: Netplay
#
# Netplay's entry on muOS: MUOS/application/Netplay/mux_launch.sh (the release
# puts this file at the app's root; launcher/ keeps the flattened copy). muOS
# runs it with the app's folder as $1 when it is picked in Applications.
#
#   mux_launch.sh            the menus (netplay.elf, Netplay's NextUI front end)
#   mux_launch.sh --env      netplay.elf's environment, one VAR=value per line
#   mux_launch.sh --ctl ...  netplay.elf headless (tests, DevBridge)

HERE="$(cd "$(dirname "$0")" && pwd)"
case "${1:-}" in --*) ;; ?*) [ -d "$1" ] && HERE=$(cd "$1" && pwd); shift ;; esac
if [ -f "$HERE/launcher/firmware.sh" ]; then DIR=$HERE
else DIR=$(cd "$HERE/.." && pwd); fi
NETPLAY_PAK="$DIR"   # MUOS/application/Netplay or Netplay-Beta: this copy
export NETPLAY_PAK
. "$DIR/launcher/firmware.sh"

notice() {
	message=$(muos_tool_path muxmessage)
	[ -n "$message" ] || return 0
	"$message" 0 "$1" >/dev/null 2>&1
	sleep 4
}
muos_tool_path() {
	for t in /opt/muos/frontend/"$1" /opt/muos/frontend/tool/"$1" /opt/muos/frontend/module/"$1"; do
		[ -x "$t" ] && { echo "$t"; return 0; }
	done
}

if ! PLATFORM="$(np_muos_platform)" || [ ! -x "$DIR/bin/$PLATFORM/netplay.elf" ]; then
	[ "${1:-}" = --env ] && exit 1
	notice "Netplay has no build for this device ($(np_muos_device))."
	exit 0
fi
DEVICE="$(np_muos_device)"
export PLATFORM DEVICE

# netplay.elf is headless and links only libc. HOME is where it keeps
# per-user files; it lives with Netplay's state so an app update leaves it.
HOME="$NETPLAY_STATE/home"
export HOME
NETPLAY_ENGINE_LD_LIBRARY_PATH=${LD_LIBRARY_PATH:-}
export NETPLAY_ENGINE_LD_LIBRARY_PATH
mkdir -p "$HOME" "$NETPLAY_STATE" "$NETPLAY_LOGS"
cd "$DIR" || exit 1

case "${1:-}" in
	--env)
		env | grep -E '^(PLATFORM|DEVICE|SDCARD_PATH|HOME|LD_LIBRARY_PATH|MUOS_[A-Z_]*|NETPLAY_[A-Z_]*)='
		exit 0
		;;
	--*)
		# The answer on stdout; the engine's log beside the app's own.
		echo "== $(date '+%F %T') $*" >> "$NETPLAY_LOGS/netplay-ctl.txt"
		exec "$DIR/bin/$PLATFORM/netplay.elf" "$@" 2>> "$NETPLAY_LOGS/netplay-ctl.txt"
		;;
esac

# The menus: Netplay's NextUI front end. Its fonts and button art are NextUI's
# (res/nextui), found where NextUI keeps them: SDCARD_PATH/.system/res, with
# SDCARD_PATH built in as /tmp/netplay-nextui on muOS (app/muos).
NEXTUI_ROOT=/tmp/netplay-nextui
mkdir -p "$NEXTUI_ROOT/.system" "$NEXTUI_ROOT/.userdata/shared" "$NEXTUI_ROOT/.userdata/$PLATFORM"
ln -sfn "$DIR/res/nextui" "$NEXTUI_ROOT/.system/res"
SHARED_USERDATA_PATH="$NEXTUI_ROOT/.userdata/shared"
USERDATA_PATH="$NEXTUI_ROOT/.userdata/$PLATFORM"
export SHARED_USERDATA_PATH USERDATA_PATH

# SDL as muOS sets it up for its own apps: the controller database for this
# board, the scaler, rotation and blitter.
if [ -f /opt/muos/script/var/func.sh ]; then
	. /opt/muos/script/var/func.sh
	[ -f /opt/muos/script/var/display.sh ] && . /opt/muos/script/var/display.sh
	command -v SETUP_SDL_ENVIRONMENT >/dev/null 2>&1 && SETUP_SDL_ENVIRONMENT
fi

LOG="$NETPLAY_LOGS/netplay.txt"
# Only opening the app starts a new log.
[ -f "$LOG" ] && mv -f "$LOG" "$NETPLAY_LOGS/netplay.1.txt"
echo "== $(date '+%F %T') netplay on $DEVICE ($PLATFORM)" >> "$LOG"
DEVICE="$(np_muos_nextui_device)" "$DIR/bin/$PLATFORM/netplay.elf" >> "$LOG" 2>&1
rc=$?
[ "$rc" -eq 0 ] || notice "Netplay could not start.\n\nSee MUOS/netplay/logs/netplay.txt"
exit "$rc"
