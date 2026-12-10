#!/bin/sh
#
# Arm a session with an Android host and a handheld guest: arm-android.sh's roles
# swapped, until Android has Netplay's real engine. Android hosts over the
# handheld's ad hoc network, the same radio conditions as a run the handheld
# hosts, so the handheld arms as a host to raise it and then becomes the guest.
# Strudel chooses its own core (NetplayHook.sessionCore).
#
#   arm-android-host.sh ANDROID_SERIAL HANDHELD_SERIAL SYS ENGINE CORE_PATH_ON_HANDHELD
#
# Undo as for arm-android.sh.
set -eu
HERE=$(CDPATH= cd -- "$(dirname -- "$0")" && pwd)
HOST=$1 GUEST=$2 SYS=$3 ENGINE=$4 CORE=$5
FILE=/mnt/SDCARD/.userdata/shared/Netplay/session
CTL=/tmp/netplay-devbridge/ctl.sh

adb -s "$GUEST" shell "mkdir -p ${CTL%/*}"
adb -s "$GUEST" push "$HERE/device/ctl.sh" "$CTL" >/dev/null
gsh() { adb -s "$GUEST" shell "$@" | tr -d '\r'; }
gsh "sh $CTL set verbose_logs 1" >/dev/null
gsh "sh $CTL engine $SYS $ENGINE" >/dev/null
gsh "sh $CTL end" >/dev/null
gsh "sh $CTL host adhoc"
ssid=$(gsh "sed -n 's/^adhoc_ssid=//p' $FILE")
psk=$(gsh "sed -n 's/^adhoc_psk=//p' $FILE")
[ -n "$ssid" ] || { echo "handheld has no ad hoc network" >&2; exit 1; }

adb -s "$HOST" shell "cmd wifi connect-network $ssid wpa2 $psk" >/dev/null
ip=
tries=0
while :; do
	ip=$(adb -s "$HOST" shell "ip -4 addr show wlan0" | tr -d '\r' | sed -n 's/.*inet \(10\.0\.0\.[0-9]*\).*/\1/p')
	[ -z "$ip" ] || adb -s "$HOST" shell "ping -c 1 -W 1 10.0.0.1" >/dev/null 2>&1 && [ -n "$ip" ] && break
	tries=$((tries + 1))
	[ "$tries" -lt 30 ] || { echo "Android did not reach $ssid" >&2; exit 1; }
	sleep 1
done

keys='^(session_id|input_delay|input_delay_auto|rollback_delay|hybrid_network|verbose_logs|compatibility_cores|force_compatibility|share_cores|instanced_gambatte|instanced_mgba)='
{
	gsh "cat $FILE" | grep -E "$keys"
	printf 'role=host\nport=55437\n'
} | adb -s "$HOST" shell "cat > /data/local/tmp/devbridge/session"

# The handheld stops hosting and joins, keeping its network up. Without the
# network's name too, or adhoc-join.sh has it try to join its own network.
gsh "sed -i -e 's/^role=host/role=client/' -e '/^peer=/d' -e '/^adhoc_ssid=/d' -e '/^adhoc_psk=/d' $FILE; echo peer=$ip >> $FILE"
gsh "grep -q '^engine_core.$SYS=' $FILE || printf 'engine.$SYS=$ENGINE\nengine_core.$SYS=$CORE\n' >> $FILE"
echo "armed: Android host $ip on $ssid, handheld guest $GUEST"
