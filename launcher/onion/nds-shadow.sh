#!/bin/sh
#
# Entered in place of Onion's Emu/NDS/drastic (nds-hook.sh), after Onion's own
# launch.sh - stock or dsfast's - has set the screen, clock and libraries up.
# With a session armed, DraStic gets the DS radio (libdrastic_wifi.so, built
# for its 2.5.0.4 binary) in front of whatever that launcher preloads, and
# plays DS local wireless with the other device over melonDS's LAN protocol;
# otherwise the real binary runs untouched.

if [ -z "$NETPLAY_PAK" ] && [ -r /tmp/netplay/active-pak ]; then
	_ap="$(cat /tmp/netplay/active-pak 2>/dev/null)"
	[ -f "$_ap/launcher/firmware.sh" ] && NETPLAY_PAK="$_ap"
fi
: "${NETPLAY_PAK:=/mnt/SDCARD/App/Netplay}"
. "$NETPLAY_PAK/launcher/firmware.sh"
NP=$NETPLAY_PAK
# The hook mounted this file as it was then: a Netplay installed since, or a
# mount the hook could not replace while it was in use, leaves the old one in
# front of Onion's DraStic. Hand over to the pak's current copy, under the same name.
if [ -z "${NETPLAY_SHADOW_CURRENT:-}" ] && [ -f "$NP/launcher/nds-shadow.sh" ] &&
   command -v cmp >/dev/null 2>&1 && ! cmp -s "$0" "$NP/launcher/nds-shadow.sh"; then
	echo "[netplay] a newer launcher is installed; running it" >&2
	NETPLAY_SHADOW_CURRENT=1 exec sh "$NP/launcher/nds-shadow.sh" "$@"
fi
real=/tmp/netplay/nds/drastic
[ -x "$real" ] || exit 127
NETPLAY_SESSION=$NETPLAY_STATE/session
[ -f "$NETPLAY_SESSION" ] || exec "$real" "$@"
radio=$NP/bin/my282/libdrastic_wifi.so
[ -f "$radio" ] || exec "$real" "$@"

role=$(sed -n 's/^role=//p' "$NETPLAY_SESSION" | head -n 1)
peer=$(sed -n 's/^peer=//p' "$NETPLAY_SESSION" | head -n 1)
case "$role" in
	host) DRASTIC_WIFI_LAN=host ;;
	client)
		case "$peer" in ''|*[!0-9.]*) exec "$real" "$@" ;; esac
		DRASTIC_WIFI_LAN=join:$peer ;;
	*) exec "$real" "$@" ;;
esac
PLATFORM=$(np_onion_platform) || exec "$real" "$@"
export PLATFORM NETPLAY_SESSION
# Wi-Fi power save, as for every session game.
. "$NP/launcher/pre-launch.sh"
# A stale session pre-launch.sh cleaned up: no radio.
[ -f "$NETPLAY_SESSION" ] || exec "$real" "$@"

rom=$1
case "$rom" in "$SDCARD_PATH/Roms/"*|/mnt/sdcard/Roms/*)
	sh "$NP/launcher/save-backup.sh" "$rom" || : ;;
esac

DRASTIC_WIFI_LAN_NAME=Netplay
DRASTIC_WIFI_LAN_TIMEOUT_MS=100
grep -q '^adhoc_ssid=' "$NETPLAY_SESSION" && DRASTIC_WIFI_LAN_TIMEOUT_MS=50
export DRASTIC_WIFI_LAN DRASTIC_WIFI_LAN_NAME DRASTIC_WIFI_LAN_TIMEOUT_MS
# Test hook: lines of /tmp/netplay/override-drastic.env (NAME=VALUE) are
# exported for the radio, e.g. DRASTIC_WIFI_LAN_TIMEOUT_MS=400.
if [ -r /tmp/netplay/override-drastic.env ]; then
	while IFS= read -r _kv; do
		case "$_kv" in [A-Z_]*=*) export "$_kv"; echo "netplay: test override, $_kv" >&2 ;; esac
	done < /tmp/netplay/override-drastic.env
fi
LD_PRELOAD="$radio${LD_PRELOAD:+:$LD_PRELOAD}"
export LD_PRELOAD

# With verbose logs, DraStic's output (the radio's lines among it) goes to the
# per-game archive the other session games use, which check.sh reads.
if grep -q '^verbose_logs=1$' "$NETPLAY_SESSION" 2>/dev/null; then
	game=$(basename "$rom" | sed 's/[^A-Za-z0-9._-]/_/g')
	sid=$(sed -n 's/^session_id=//p' "$NETPLAY_SESSION" | head -n 1)
	case "$sid" in *[!0-9A-Fa-f]*|'') sid=unknown-session ;; esac
	logdir="$NETPLAY_LOGS/netplay-games/${game:-unknown-game}/$sid"
	if mkdir -p "$logdir" 2>/dev/null; then
		stamp=$(date +%Y%m%d-%H%M%S 2>/dev/null)
		exec "$real" "$@" > "$logdir/${stamp:-unknown-time}-$role-$$.log" 2>&1
	fi
fi
exec "$real" "$@"
