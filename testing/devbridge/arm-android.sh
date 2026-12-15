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
# With ARM_NETWORK=adhoc the host hosts its own network and the guest moves onto it.
# Undo with `ctl.sh end` and `ctl.sh engine SYS auto` on the host,
# and `rm /data/local/tmp/devbridge/session` on the guest; after an ad hoc run,
# `cmd wifi forget-network` the netplay- network there too.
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
NETWORK=${ARM_NETWORK:-wifi}
hsh "sh $CTL host $NETWORK"
hsh "grep -q '^engine_core.$SYS=' $FILE || printf 'engine.$SYS=$ENGINE\nengine_core.$SYS=$CORE\n' >> $FILE"
if [ "$NETWORK" = adhoc ]; then
	ip=10.0.0.1
	ssid=$(hsh "sed -n 's/^adhoc_ssid=//p' $FILE")
	psk=$(hsh "sed -n 's/^adhoc_psk=//p' $FILE")
	[ -n "$ssid" ] || { echo "host has no ad hoc network" >&2; exit 1; }
	adb -s "$GUEST" shell "cmd wifi connect-network $ssid wpa2 $psk" >/dev/null
	# Android may stay on the network it knows, so wait to see it move.
	tries=0
	until adb -s "$GUEST" shell "ping -c 1 -W 1 $ip" >/dev/null 2>&1; do
		tries=$((tries + 1))
		[ "$tries" -lt 30 ] || { echo "guest did not reach $ssid" >&2; exit 1; }
		sleep 1
	done
else
	ip=$(hsh "sh $CTL status" | sed -n 's/^ip=//p')
	[ -n "$ip" ] || { echo "host has no IP" >&2; exit 1; }
fi
{
	hsh "cat $FILE" | grep -E '^(session_id|input_delay|input_delay_auto|rollback_delay|hybrid_network|verbose_logs|compatibility_cores|force_compatibility|share_cores|instanced_gambatte|instanced_mgba)='
	[ -z "$ANDROID_CORE" ] || printf 'android_core=%s\n' "$ANDROID_CORE"
	printf 'role=client\nport=55437\npeer=%s\n' "$ip"
} | adb -s "$GUEST" shell "cat > /data/local/tmp/devbridge/session"
echo "armed: host $ip, guest $GUEST"
