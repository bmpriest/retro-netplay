#!/bin/sh
#
# Where Netplay lives on Onion (RedOnion and upstream Onion), and which build
# this device runs. Sourced by every Onion entry point - the app's launch.sh,
# the RetroArch shadow and the mount hook - before anything from common/.
#
# Onion runs on the Miyoo Mini family, told apart by /tmp/deviceModel, which
# Onion's runtime writes at boot: 283 the Mini (v2-v4, no Wi-Fi), 354 the Mini
# Plus, 285 the Mini Flip. The Plus and the Flip share the SoC, the 8188fu radio
# and Onion's retroarch_miyoo354, so both run the my285 build (the A30's
# toolchain and armv7 shim, as on spruce's Mini Flip).

: "${SDCARD_PATH:=/mnt/SDCARD}"
NETPLAY_FIRMWARE=onion
# The pak that runs: the caller's (launch.sh, the hooks set it from their own
# folder), else the one whose hooks are up (App/Netplay or App/Netplay-Beta),
# else App/Netplay.
if [ -z "$NETPLAY_PAK" ] && [ -r /tmp/netplay/active-pak ]; then
	_ap="$(cat /tmp/netplay/active-pak 2>/dev/null)"
	[ -d "$_ap" ] && NETPLAY_PAK="$_ap"
fi
: "${NETPLAY_PAK:=$SDCARD_PATH/App/Netplay}"
# Outside the app folder so an update leaves it, and outside Saves/CurrentProfile
# so Onion's Guest Mode (which swaps that folder) does not hide a session.
NETPLAY_STATE="$SDCARD_PATH/Saves/netplay"
NETPLAY_LOGS="$NETPLAY_STATE/logs"
export SDCARD_PATH NETPLAY_FIRMWARE NETPLAY_PAK NETPLAY_STATE NETPLAY_LOGS

# Onion's device model to Netplay's platform, and to the DEVICE the engine
# names the player after. Fails for a model with no build (no Wi-Fi).
np_onion_device() {
	case "$(cat /tmp/deviceModel 2>/dev/null)" in
		285) echo my285 ;;
		354) echo mmp ;;
		*)   return 1 ;;
	esac
}

np_onion_platform() {
	np_onion_device >/dev/null && echo my285
}
