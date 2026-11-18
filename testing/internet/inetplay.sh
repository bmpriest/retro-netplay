#!/bin/sh
#
# Play a real game over the internet transport (transport=enet) between two
# devices on USB ADB, before the app or a rendezvous server exist.
#
#   inetplay.sh setup HOST_SERIAL GUEST_SERIAL [PASSKEY [ROOM]]
#       Append the inet lines to both devices' armed session (the session
#       must already be armed, by any means - over Tailscale works while the
#       broker still speaks only LAN). Both sides STUN from the shim's socket
#       and wait for the peer's address in /tmp/inet-peer.
#   inetplay.sh rendezvous HOST_SERIAL GUEST_SERIAL [SECONDS]
#       The rendezvous server's job: watch both devices' live netplay logs for
#       "[inet] stun: mapped A P" and write each side's address into the
#       other's /tmp/inet-peer, again whenever one changes (a reconnect).
#       Run it in the background while the game starts (run.sh).
#   inetplay.sh clear HOST_SERIAL GUEST_SERIAL
#       Take the inet lines back out of both sessions.
set -eu
PEER=/tmp/inet-peer
MARK=/tmp/inet-rendezvous-start
STUN=${STUN:-stun.cloudflare.com:3478}
SESSIONS="/mnt/SDCARD/.userdata/shared/Netplay/session /mnt/SDCARD/.userdata/shared/Netplay/session.conf /mnt/SDCARD/Saves/netplay/session"

cmd=${1:-}; H=${2:-}; G=${3:-}
[ -n "$cmd" ] && [ -n "$H" ] && [ -n "$G" ] || { sed -n '3,20p' "$0" >&2; exit 2; }

strip() { # <serial>
	adb -s "$1" shell "for f in $SESSIONS; do [ -f \$f ] && sed -i '/^transport=/d;/^inet_/d' \$f; done; true"
}

case $cmd in
setup)
	KEY=${4:-UDLRABXY} ROOM=${5:-0000}
	for d in "$H" "$G"; do
		strip "$d"
		adb -s "$d" shell "rm -f $PEER; n=0; for f in $SESSIONS; do [ -f \$f ] || continue; n=1
			printf 'transport=enet\ninet_passkey=%s\ninet_room=%s\ninet_stun=%s\ninet_peer_file=%s\n' $KEY $ROOM $STUN $PEER >> \$f; done
			[ \$n = 1 ] || { echo 'no armed session'; exit 1; }; grep -h '^role=\|^inet_\|^transport=' /mnt/SDCARD/.userdata/shared/Netplay/session"
	done ;;
clear)
	strip "$H"; strip "$G" ;;
rendezvous)
	SECS=${4:-600}
	for d in "$H" "$G"; do adb -s "$d" shell "rm -f $PEER; touch $MARK"; done
	mapping() { # <serial>: the newest "stun: mapped" in a log written since we started
		adb -s "$1" shell "f=\$(ls -t \$(find /mnt/SDCARD/.userdata/*/logs/netplay-games /mnt/SDCARD/Saves/netplay/logs/netplay-games -name '*.log' -newer $MARK 2>/dev/null) 2>/dev/null | head -1)
			[ -n \"\$f\" ] && sed -n 's/.*\[inet\] stun: mapped \([0-9.]*\) \([0-9]*\).*/\1 \2/p' \"\$f\" | tail -1" 2>/dev/null | tr -d '\r'
	}
	hm= gm= end=$(( $(date +%s) + SECS ))
	while [ "$(date +%s)" -lt "$end" ]; do
		nh=$(mapping "$H") ng=$(mapping "$G")
		if [ -n "$nh" ] && [ -n "$ng" ] && { [ "$nh" != "$hm" ] || [ "$ng" != "$gm" ]; }; then
			adb -s "$H" shell "echo '$ng' > $PEER"
			adb -s "$G" shell "echo '$nh' > $PEER"
			echo "rendezvous: host is $nh, guest is $ng"
			hm=$nh gm=$ng
		fi
		sleep 1
	done ;;
*)
	sed -n '3,20p' "$0" >&2; exit 2 ;;
esac
