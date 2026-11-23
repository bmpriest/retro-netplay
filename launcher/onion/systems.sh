#!/bin/sh
#
# What Onion runs for a system, read from the system's own launcher.
#
#   systems.sh core <TAG>    the libretro core Onion's Emu/<TAG>/launch.sh
#                            loads, as "<name>" (without _libretro.so);
#                            nothing, exit 1, if Onion has no such system
#
# TAG is Netplay's system tag, which Onion's Roms folders share; Onion's Emu
# folder differs for a few. A per-game core override (Onion's game list
# options, Roms/<TAG>/.game_config) is not followed: sessions use the system's
# core.

[ "$1" = core ] && [ -n "$2" ] || { echo "usage: systems.sh core <TAG>" >&2; exit 2; }
: "${SDCARD_PATH:=/mnt/SDCARD}"
case "$2" in
	SMS)    emu=MS ;;
	PS)     emu=PSX ;;
	32X)    emu=THIRTYTWOX ;;
	*)      emu=$2 ;;
esac
launch="$SDCARD_PATH/Emu/$emu/launch.sh"
[ -f "$launch" ] || exit 1

# -L <path>/<name>_libretro.so; the GBA launcher names it ${default_core}.
core=$(sed -n 's/.*-L [^ ]*\/\([A-Za-z0-9_.$}{-]*\)_libretro\.so.*/\1/p' "$launch" | head -n 1)
case "$core" in
	*'${default_core}'*|*'$default_core'*)
		core=$(sed -n 's/^[[:space:]]*default_core=\([A-Za-z0-9_]*\).*/\1/p' "$launch" | head -n 1)
		;;
esac
[ -n "$core" ] || exit 1
echo "$core"
