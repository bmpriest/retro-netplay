#!/bin/sh
#
# Arm a session between a handheld host and an Android guest, until Android has
# Netplay's real engine to join with: arms the host, and writes the guest's
# session from the host's. The handheld must be on USB ADB.
#
#   arm-android.sh HOST_SERIAL ANDROID_SERIAL SYS ENGINE CORE_PATH_ON_HOST [ANDROID_CORE]
#   arm-android.sh 2c000c... ROTATE... FC fceumm /mnt/SDCARD/Tools/tg5040/Netplay.pak/cores/compatibility/aarch64/fceumm_libretro.so
#
# CORE_PATH_ON_HOST is written as the session's engine core, as a negotiation
# would have, and ANDROID_CORE (gambatte_dual) names the guest's in its build.
# Undo with `ctl.sh end` and `ctl.sh engine SYS auto` on the host,
# and `rm /data/local/tmp/devbridge/session` on the guest.
set -eu
HERE=$(CDPATH= cd -- "$(dirname -- "$0")" && pwd)
HOST=$1 GUEST=$2 SYS=$3 ENGINE=$4 CORE=$5 ANDROID_CORE=${6:-}
FILE=/mnt/SDCARD/.userdata/shared/Netplay/session
CTL=/tmp/netplay-devbridge/ctl.sh

adb -s "$HOST" shell "mkdir -p ${CTL%/*}"
adb -s "$HOST" push "$HERE/device/ctl.sh" "$CTL" >/dev/null
hsh() { adb -s "$HOST" shell "$@" | tr -d '\r'; }
hsh "sh $CTL set verbose_logs 1" >/dev/null
hsh "sh $CTL engine $SYS $ENGINE" >/dev/null
# A new session each time: a reused id would resume the host's last checkpoint.
hsh "sh $CTL end" >/dev/null
hsh "sh $CTL host wifi"
hsh "grep -q '^engine_core.$SYS=' $FILE || printf 'engine.$SYS=$ENGINE\nengine_core.$SYS=$CORE\n' >> $FILE"
ip=$(hsh "sh $CTL status" | sed -n 's/^ip=//p')
[ -n "$ip" ] || { echo "host has no IP" >&2; exit 1; }
{
	hsh "cat $FILE" | grep -E '^(session_id|input_delay|input_delay_auto|rollback_delay|hybrid_network|verbose_logs|compatibility_cores|force_compatibility|share_cores|instanced_gambatte|instanced_mgba)='
	[ -z "$ANDROID_CORE" ] || printf 'android_core=%s\n' "$ANDROID_CORE"
	printf 'role=client\nport=55437\npeer=%s\n' "$ip"
} | adb -s "$GUEST" shell "cat > /data/local/tmp/devbridge/session"
echo "armed: host $ip, guest $GUEST"
