#!/bin/sh
#
# Netplay's session wrapper for an upstream DSP.pak (NextUI).
#
# DSperate has carried Netplay's LAN fixes since v3.5.0, so an upstream DSP.pak
# (josegonzalez/minui-nintendo-dsperate-pak 0.3.0 and later) can play a Netplay
# session as it is. What its launcher lacks is the session itself: it never
# reads Netplay's session file. dsp-hook.sh binds the real binary at
# $NETPLAY_DSP_STASH/dsperate and mounts this script over
# Emus/<platform>/DSP.pak/<platform>/dsperate, so the pak's own launch.sh runs
# this in its place, with the same arguments, from the same directory.
#
# Without a session this runs the real DSperate unchanged. With one it does
# what Netplay's own DSP.pak launcher does (cores/dsperate/launch.sh):
#   - re-joins the session's network (pre-launch.sh)
#   - adds --lan-host Netplay on the host, --lan-join <host> on the guest
#   - sets DS_LAN_TIMEOUT_MS: 50 ms over ad hoc, 100 ms through an access point
#   - boots fresh (--no-autoload) unless the player picked a state
#   - pins the performance governor until DSperate exits
#   - puts the H700 framebuffer geometry back afterwards
#   - with verbose logs, archives the pak's log per game and session
#
# The process keeps the name dsperate (the kernel names a script after its
# file), so the pak's own `killall dsperate` reaches this and DSperate alike.
# A TERM is passed on and waited for: DSperate writes its battery save on TERM.

STASH=${NETPLAY_DSP_STASH:-/tmp/netplay/dsp}
real=$STASH/dsperate
[ -x "$real" ] || { echo "netplay: the DSperate this wraps is missing ($real)" >&2; exit 127; }

NP=$(cat "$STASH/active-pak" 2>/dev/null)
[ -n "$NP" ] && [ -f "$NP/launcher/state-path.sh" ] || exec "$real" "$@"
: "${SDCARD_PATH:=/mnt/SDCARD}"
NETPLAY_PAK=$NP
export NETPLAY_PAK
. "$NP/launcher/state-path.sh"
[ -f "$NETPLAY_STATE/session" ] || exec "$real" "$@"

# Netplay > Cores > DSP > "Remove from Netplay" keeps the pak.
if grep -q '^dsperate=0$' "$NETPLAY_STATE/settings" 2>/dev/null; then
	echo "netplay: DSperate is off in Netplay; playing offline"
	exec "$real" "$@"
fi
# One older than v3.5.0 cannot hold a session; Netplay's Cores screen shows it
# as present, not ready.
if ! grep -q DS_LAN_TIMEOUT_MS "$real" 2>/dev/null || ! grep -q -e '--lan-join' "$real" 2>/dev/null; then
	echo "netplay: this DSperate predates v3.5.0; playing offline"
	exec "$real" "$@"
fi

# Re-joins an ad hoc host and applies the session's power-save policy; drops a
# session left over from before a reboot.
. "$NP/launcher/pre-launch.sh"
[ -f "$NETPLAY_STATE/session" ] || exec "$real" "$@"
session=$NETPLAY_STATE/session

role=$(sed -n 's/^role=//p' "$session" | head -n 1)
peer=$(sed -n 's/^peer=//p' "$session" | head -n 1)
case "$role" in
host) set -- "$@" --lan-host Netplay ;;
client)
	# The app wrote it; checked again because it reaches a command line.
	case "$peer" in
	*[!0-9.]* | "")
		echo "netplay: session has no usable host address ($peer); playing offline"
		exec "$real" "$@"
		;;
	esac
	set -- "$@" --lan-join "$peer"
	;;
*)
	echo "netplay: unknown session role '$role'; playing offline"
	exec "$real" "$@"
	;;
esac

# How long one MP exchange may hold a frame before it is dropped (see
# cores/dsperate/launch.sh for the measurements). The session may carry its own.
timeout=$(sed -n 's/^dsp_lan_timeout_ms=//p' "$session" | head -n 1)
if [ -z "$timeout" ]; then
	if grep -q '^adhoc_ssid=' "$session"; then timeout=50; else timeout=100; fi
fi
case "$timeout" in "" | *[!0-9]*) ;; *) export DS_LAN_TIMEOUT_MS="$timeout" ;; esac
verbose=0
if grep -q '^verbose_logs=1$' "$session" 2>/dev/null; then
	verbose=1
	export DS_VERBOSE=1 DS_LAN_LOG=1
fi

# The auto state is where this console was when it last quit, not where the
# other one is: a session boots fresh unless the player picked a slot.
fresh=1
for a in "$@"; do
	case "$a" in --load-state | --no-autoload) fresh=0 ;; esac
done
[ "$fresh" = 1 ] && set -- "$@" --no-autoload
echo "netplay: $role session, DSperate $*"

# Local wireless blocks the emulation thread on every MP exchange, and
# schedutil reads those waits as idle and clocks down (~60% speed on Mario Kart
# DS). The record is the one Netplay's DSP.pak keeps, so either restores it.
CPU_RECORD=/tmp/dsp-cpu-restore
cpu_restore() {
	[ -f "$CPU_RECORD" ] || return 0
	while read -r f g; do
		case "$f" in */scaling_governor) [ -n "$g" ] && echo "$g" >"$f" 2>/dev/null ;; esac
	done <"$CPU_RECORD"
	rm -f "$CPU_RECORD"
}
cpu_restore
for f in ${NETPLAY_DSP_CPUFREQ:-/sys/devices/system/cpu/cpufreq}/policy*/scaling_governor; do
	[ -w "$f" ] || continue
	echo "$f $(cat "$f")" >>"$CPU_RECORD"
	echo performance >"$f" 2>/dev/null || :
done

# DSperate's fbdev tier triple-buffers /dev/fb0 on H700 and leaves it so; the
# next DraStic launch could crash on the pan. Put the geometry back afterwards.
FB=${NETPLAY_DSP_FB:-/sys/class/graphics/fb0}
FB_RECORD=/tmp/dsp-fb-restore
fb_restore() {
	[ -f "$FB_RECORD" ] || return 0
	read -r size pan <"$FB_RECORD"
	[ -n "$size" ] && echo "$size" >"$FB/virtual_size" 2>/dev/null
	[ -n "$pan" ] && echo "$pan" >"$FB/pan" 2>/dev/null
	rm -f "$FB_RECORD"
}
fb_restore
if [ -w "$FB/virtual_size" ] && [ -w "$FB/pan" ]; then
	echo "$(cat "$FB/virtual_size") $(cat "$FB/pan")" >"$FB_RECORD"
fi

"$real" "$@" &
child=$!
trap 'kill -TERM "$child" 2>/dev/null' TERM INT HUP QUIT
# wait returns early when a trapped signal arrives; keep waiting for DSperate.
while :; do
	wait "$child"
	rc=$?
	kill -0 "$child" 2>/dev/null || break
done
trap - TERM INT HUP QUIT

cpu_restore
fb_restore

# NextUI truncates the pak's log on every launch, so keep a copy per game and
# session, where Netplay's own launchers put theirs.
if [ "$verbose" = 1 ]; then
	logs=${LOGS_PATH:-${USERDATA_PATH:-$SDCARD_PATH/.userdata/${PLATFORM:-tg5040}}/logs}
	game=$(basename "$1" | sed 's/[^A-Za-z0-9._-]/_/g')
	sid=$(sed -n 's/^session_id=//p' "$session" | head -n 1)
	case "$sid" in *[!0-9A-Fa-f]* | "") sid=unknown-session ;; esac
	dir="$logs/netplay-games/${game:-unknown-game}/$sid"
	if [ -f "$logs/DSP.txt" ] && mkdir -p "$dir" 2>/dev/null; then
		cp "$logs/DSP.txt" "$dir/$(date +%Y%m%d-%H%M%S)-$role-$$.log" 2>/dev/null || :
	fi
fi
exit "$rc"
