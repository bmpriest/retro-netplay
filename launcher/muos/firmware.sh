#!/bin/sh
#
# Where Netplay lives on muOS, and which build this device runs. Sourced by
# every muOS entry point - the app's mux_launch.sh, the frontend shadow and the
# hook - before anything from common/.
#
# muOS keeps its storage mounts in its device config, one value per file:
# storage/rom/mount (SD1, /mnt/mmc) and storage/sdcard/mount (SD2, /mnt/sdcard).
# Andromeda (2606) has no /mnt/union, so nothing here assumes one. ROMs are in
# <mount>/ROMS/<Full Name> (<TAG>), apps in <mount>/MUOS/application/<App>.

: "${MUOS_DEVICE_CONFIG:=/opt/muos/device/config}"
np_muos_var() { cat "$MUOS_DEVICE_CONFIG/$1" 2>/dev/null; }

MUOS_ROM_MOUNT=$(np_muos_var storage/rom/mount)
: "${MUOS_ROM_MOUNT:=/mnt/mmc}"
MUOS_SD_MOUNT=$(np_muos_var storage/sdcard/mount)
: "${MUOS_SD_MOUNT:=/mnt/sdcard}"
# muOS's runtime views of its storage items (save, pickles, bios, ...), bind
# mounted at boot onto whichever card holds each.
: "${MUOS_STORE:=/run/muos/storage}"

# The common scripts root their defaults at SDCARD_PATH; on muOS that is SD1.
SDCARD_PATH=$MUOS_ROM_MOUNT
NETPLAY_FIRMWARE=muos
# The pak that runs: the caller's (mux_launch.sh and the hook set it from their
# own folder), else the one whose hooks are up, else the first installed copy.
if [ -z "$NETPLAY_PAK" ] && [ -r /tmp/netplay/active-pak ]; then
	_ap="$(cat /tmp/netplay/active-pak 2>/dev/null)"
	[ -d "$_ap" ] && NETPLAY_PAK="$_ap"
fi
if [ -z "$NETPLAY_PAK" ]; then
	for _ap in "$MUOS_ROM_MOUNT/MUOS/application/Netplay" "$MUOS_SD_MOUNT/MUOS/application/Netplay"; do
		[ -f "$_ap/launcher/firmware.sh" ] && { NETPLAY_PAK="$_ap"; break; }
	done
fi
: "${NETPLAY_PAK:=$MUOS_ROM_MOUNT/MUOS/application/Netplay}"
# Outside the app folder, so an update (Archive Manager replaces the folder)
# leaves sessions, settings and logs alone.
NETPLAY_STATE="$MUOS_ROM_MOUNT/MUOS/netplay"
NETPLAY_LOGS="$NETPLAY_STATE/logs"
export SDCARD_PATH NETPLAY_FIRMWARE NETPLAY_PAK NETPLAY_STATE NETPLAY_LOGS
export MUOS_ROM_MOUNT MUOS_SD_MOUNT MUOS_STORE

# muOS's board name to Netplay's platform. Fails for a board with no build.
# The H700 Anbernics run the h700 build and the TrimUI Brick family tg5040, as
# on NextUI: same SoCs, and the NextUI shims load against muOS's glibc 2.44
# (checked on an RG35XXH, 2026-12-08).
np_muos_platform() {
	case "$(np_muos_var board/name)" in
		rg28xx-h|rg34xx-h|rg34xx-sp|rg35xx-2024|rg35xx-h|rg35xx-plus|\
		rg35xx-pro|rg35xx-sp|rg40xx-h|rg40xx-v|rgcubexx-h)
			echo h700 ;;
		tui-brick|tui-brick-pro)
			echo tg5040 ;;
		*)  return 1 ;;
	esac
}

# The DEVICE the engine names the player after: muOS's own board name.
np_muos_device() {
	np_muos_var board/name
}

# The same board as NextUI's platform code names it (its DEVICE), which picks
# the panel size and rate in Netplay's front end: rg35xx-h is rg35xxh, the
# 720-wide RG34XX and RG CubeXX differ. Nothing for a board NextUI does not
# know, which then draws as the 640x480 default.
np_muos_nextui_device() {
	case "$(np_muos_var board/name)" in
		rg28xx-h)    echo rg28xx ;;
		rg34xx-h)    echo rg34xx ;;
		rg34xx-sp)   echo rg34xxsp ;;
		rg35xx-h)    echo rg35xxh ;;
		rg35xx-plus|rg35xx-2024) echo rg35xxplus ;;
		rg35xx-pro)  echo rg35xxpro ;;
		rg35xx-sp)   echo rg35xxsp ;;
		rg40xx-h)    echo rg40xxh ;;
		rg40xx-v)    echo rg40xxv ;;
		rgcubexx-h)  echo rgcubexx ;;
	esac
}

# The two libretro frontends muOS launches content with. RetroArch is whatever
# `retroarch` the launch scripts find on PATH (muOS installs its device's build
# at /usr/bin/retroarch at boot). Pickles' path moved between releases
# (frontend/muxretro in 2606.0, frontend/module/muxretro in later source), so it
# is read from the launch script that runs it.
np_muos_retroarch_bin() {
	_b=$(command -v retroarch 2>/dev/null)
	echo "${_b:-/usr/bin/retroarch}"
}

np_muos_pickles_bin() {
	_b=$(sed -n 's#^[^#]*\(/opt/muos/[^ "]*/muxretro\)[" ].*#\1#p' \
		/opt/muos/script/launch/mu-general.sh 2>/dev/null | head -n 1)
	if [ -z "$_b" ]; then
		for _b in /opt/muos/frontend/muxretro /opt/muos/frontend/module/muxretro; do
			[ -f "$_b" ] && break
		done
	fi
	echo "$_b"
}
