#!/bin/sh
#
# Drive the Netplay app headless, for unattended test runs.
#
#   ctl.sh status
#   ctl.sh host wifi|adhoc
#   ctl.sh join IP | adhoc | discover [SECONDS]
#   ctl.sh end
#   ctl.sh powersave on|off
#   ctl.sh pak dsperate|drastic install
#   ctl.sh set adhoc_switch|compatibility_cores 0|1
#   ctl.sh set instanced 0|1|2
#   ctl.sh sync                   guest: agree cores and armGBA link options again
#   ctl.sh set verbose_logs 0|1   per-game netplay logs, which check.sh judges:
#                                 set it on both devices before arming a test run
#
# The same environment launch.sh gives the app (NextUI's Netplay.pak,
# spruce's or Onion's App/Netplay, muOS's MUOS/application/Netplay), then
# `netplay.elf --ctl`.
# Its stdout is the answer ("ok ..." / "error ..." last); its log goes to
# netplay-ctl.txt next to the app's own.

_spruce_dir=Netplay
_nextui_pak=Netplay.pak
# A rig testing the Beta install: `touch /tmp/netplay-devbridge/beta` and the
# tests' own ctl.sh calls reach the Beta too. spruce's Beta shares the
# release's state folder, so a call to the release there would rework the
# Beta's session with the release's binary.
[ -z "${NETPLAY_BETA:-}" ] && [ -f /tmp/netplay-devbridge/beta ] && NETPLAY_BETA=1
if [ "${NETPLAY_BETA:-0}" = 1 ]; then
	_spruce_dir=Netplay-Beta
	_nextui_pak=Netplay-Beta.pak
fi

if [ -d /opt/muos/script ]; then
	# muOS: MUOS/application/Netplay on either card; its mux_launch.sh sets
	# the environment up and runs netplay.elf.
	for pak in /mnt/mmc/MUOS/application/$_spruce_dir /mnt/sdcard/MUOS/application/$_spruce_dir; do
		[ -f "$pak/launcher/firmware.sh" ] && break
	done
	[ -f "$pak/launcher/firmware.sh" ] || { echo "error no MUOS/application/$_spruce_dir"; exit 1; }
	launch=$pak/mux_launch.sh
	[ -f "$launch" ] || launch=$pak/launcher/mux_launch.sh
	sh "$launch" --ctl "$@"
	rc=$?
	# shellcheck disable=SC2046
	[ "$1" = status ] && echo "radio_powersave=$(env $(sh "$launch" --env) \
		sh "$pak/launcher/wifi-platform.sh" powersave-get 2>/dev/null)"
	exit $rc
elif [ -d /mnt/SDCARD/.tmp_update ] && [ -f "/mnt/SDCARD/App/$_spruce_dir/launcher/keymap.sh" ]; then
	# Onion: its launch.sh sets the environment up and runs netplay.elf.
	sh /mnt/SDCARD/App/$_spruce_dir/launch.sh --ctl "$@"
	rc=$?
	# In the app's environment (PLATFORM, NETPLAY_FIRMWARE): without it the
	# probe takes the generic nl80211 path, which always says off on the Flip.
	# shellcheck disable=SC2046
	[ "$1" = status ] && echo "radio_powersave=$(env $(sh /mnt/SDCARD/App/$_spruce_dir/launch.sh --env) \
		sh /mnt/SDCARD/App/$_spruce_dir/launcher/wifi-platform.sh powersave-get 2>/dev/null)"
	exit $rc
elif [ -f "/mnt/SDCARD/App/$_spruce_dir/launcher/firmware.sh" ]; then
	# spruce: as App/Netplay/launch.sh sets it up.
	. /mnt/SDCARD/spruce/scripts/helperFunctions.sh >/dev/null 2>&1
	NETPLAY_PAK="/mnt/SDCARD/App/$_spruce_dir"
	export NETPLAY_PAK
	. "$NETPLAY_PAK/launcher/firmware.sh"
	pak=$NETPLAY_PAK
	PLATFORM=$(np_spruce_platform "$PLATFORM") || { echo "error no Netplay build for this device"; exit 1; }
	LOGS_PATH=$NETPLAY_LOGS
	HOME=$NETPLAY_STATE/home
	export PLATFORM LOGS_PATH HOME
else
	# The platform NextUI is running (its daemons run from .system/<platform>/bin)
	# first: a card moved between devices keeps the other one's Tools/<platform>,
	# and Tools/h700 sorted before Tools/tg5040 on a Brick, so a test armed the
	# h700 pak, whose hooks covered .system/h700 and left the Brick's MinArch
	# playing alone (2026-12-15).
	_running=$(for _p in /proc/[0-9]*; do
		_e=$(readlink "$_p/exe" 2>/dev/null)
		case "$_e" in /mnt/[Ss][Dd][Cc][Aa][Rr][Dd]/.system/*/bin/*)
			_e=${_e#*/.system/}; echo "${_e%%/*}"; break ;; esac
	done)
	for pak in ${_running:+"/mnt/SDCARD/Tools/$_running/$_nextui_pak"} /mnt/SDCARD/Tools/*/"$_nextui_pak"; do
		[ -x "$pak/launch.sh" ] && break
	done
	[ -d "$pak" ] || { echo "error no $_nextui_pak"; exit 1; }

	: "${SDCARD_PATH:=/mnt/SDCARD}"
	PLATFORM=$(basename "$(dirname "$pak")")
	SYSTEM_PATH=$SDCARD_PATH/.system/$PLATFORM
	LOGS_PATH=$SDCARD_PATH/.userdata/$PLATFORM/logs
	NETPLAY_PAK=$pak
	HOME=$SDCARD_PATH/.userdata/$PLATFORM
	LD_LIBRARY_PATH=$pak:$pak/bin:$pak/bin/$PLATFORM:$SYSTEM_PATH/lib:/usr/trimui/lib:${LD_LIBRARY_PATH:-}
	PATH=$SYSTEM_PATH/bin:$PATH
	export SDCARD_PATH PLATFORM SYSTEM_PATH LOGS_PATH NETPLAY_PAK HOME LD_LIBRARY_PATH PATH
fi

mkdir -p "$LOGS_PATH"
cd "$pak" || exit 1
echo "== $(date '+%F %T') ctl $*" >> "$LOGS_PATH/netplay-ctl.txt"
"$pak/bin/$PLATFORM/netplay.elf" --ctl "$@" 2>> "$LOGS_PATH/netplay-ctl.txt"
rc=$?
# What the radio is really doing, which the setting only asks for.
[ "$1" = status ] && echo "radio_powersave=$(sh "$pak/launcher/wifi-platform.sh" powersave-get 2>/dev/null)"
exit $rc
