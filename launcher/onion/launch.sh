#!/bin/sh
#
# Netplay's entry in Onion's Apps menu (App/Netplay/launch.sh). Onion's runtime
# runs it after MainUI exits and starts MainUI again when it returns, so the
# screen and the pad are ours until then.
#
#   launch.sh            the menus (netplay-ui, drawn with Miyoo-UI)
#   launch.sh --env      netplay.elf's environment, one VAR=value per line
#   launch.sh --ctl ...  netplay.elf headless (tests, DevBridge)

DIR="$(cd "$(dirname "$0")" && pwd)"
NETPLAY_PAK="$DIR"   # App/Netplay or App/Netplay-Beta: this copy
export NETPLAY_PAK
. "$DIR/launcher/firmware.sh"

if ! PLATFORM="$(np_onion_platform)" || [ ! -x "$DIR/bin/$PLATFORM/netplay.elf" ]; then
	[ "$1" = --env ] && exit 1
	model=$(cat /tmp/deviceModel 2>/dev/null)
	"$SDCARD_PATH/.tmp_update/bin/infoPanel" -t "Netplay" \
		-m "Netplay needs Wi-Fi: a Mini Plus or a Mini Flip.\n \n(device model ${model:-unknown})" --auto
	exit 0
fi
DEVICE="$(np_onion_device)"
export PLATFORM DEVICE

# netplay.elf is headless and links only libc. HOME is where it keeps
# per-user files; it lives with Netplay's state so an app update leaves it.
HOME="$NETPLAY_STATE/home"
export HOME
NETPLAY_ENGINE_LD_LIBRARY_PATH=${LD_LIBRARY_PATH:-}
export NETPLAY_ENGINE_LD_LIBRARY_PATH
mkdir -p "$HOME" "$NETPLAY_STATE" "$NETPLAY_LOGS"

cd "$DIR" || exit 1
LOG="$NETPLAY_LOGS/netplay.txt"

case "$1" in
	--env)
		env | grep -E '^(PLATFORM|DEVICE|SDCARD_PATH|HOME|LD_LIBRARY_PATH|NETPLAY_[A-Z_]*)='
		exit 0
		;;
	--*)
		# The answer on stdout; the engine's log beside the app's own.
		echo "== $(date '+%F %T') $*" >> "$NETPLAY_LOGS/netplay-ctl.txt"
		exec "$DIR/bin/$PLATFORM/netplay.elf" "$@" 2>> "$NETPLAY_LOGS/netplay-ctl.txt"
		;;
esac

# No game runs while the app is open: put back the player's MENU actions if
# a session game could not (keymap.sh).
sh "$DIR/launcher/keymap.sh" restore >> "$NETPLAY_LOGS/netplay-ctl.txt" 2>&1

# Only opening the app starts a new log.
[ -f "$LOG" ] && mv -f "$LOG" "$NETPLAY_LOGS/netplay.1.txt"
# Onion's SDL 1.2 and its keyboard (libkbinput.so) live in .tmp_update/lib;
# libpadsp is the audio preload every Onion app runs with.
LD_LIBRARY_PATH="$SDCARD_PATH/.tmp_update/lib:$SDCARD_PATH/miyoo/lib:/config/lib:/lib:${LD_LIBRARY_PATH:-}"
export LD_LIBRARY_PATH
echo "== $(date '+%F %T') netplay-ui on $DEVICE ($PLATFORM)" >> "$LOG"
LD_PRELOAD=$SDCARD_PATH/miyoo/lib/libpadsp.so "$DIR/bin/$PLATFORM/netplay-ui" >> "$LOG" 2>&1
rc=$?
if [ "$rc" -ne 0 ]; then
	"$SDCARD_PATH/.tmp_update/bin/infoPanel" -t "Netplay" \
		-m "Netplay could not start.\n \nSee Saves/netplay/logs/netplay.txt" --auto
fi
exit "$rc"
