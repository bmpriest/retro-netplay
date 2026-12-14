#!/bin/sh
#
# Not RetroArch. ra-hook.sh bind-mounts this over Onion's RetroArch/retroarch
# (on the Mini Plus and Mini Flip, Onion's retroarch_miyoo354 bound there at
# boot): Onion's game launchers run `retroarch -v -L <core.so> <rom>`, and for
# an armed session this runs the same command with the shim in the core's place.
#
# The real binary is still reachable at the stash ra-hook.sh bound it to. With
# no session armed, or a core the shim does not drive, that binary is exec'd
# with the arguments we were given, byte for byte.
#
# Onion's keymon finds RetroArch by its process name, "retroarch" - which this
# shell has too - and stops it with a UDP QUIT on RetroArch's command port, so
# a menu exit reaches the real RetroArch either way. A signal sent to this
# shell is passed on below.

SDCARD_PATH=/mnt/SDCARD
if [ -z "$NETPLAY_PAK" ] && [ -r /tmp/netplay/active-pak ]; then
	_ap="$(cat /tmp/netplay/active-pak 2>/dev/null)"
	[ -f "$_ap/launcher/firmware.sh" ] && NETPLAY_PAK="$_ap"
fi
: "${NETPLAY_PAK:=/mnt/SDCARD/App/Netplay}"
. "$NETPLAY_PAK/launcher/firmware.sh"
NP="$NETPLAY_PAK"
# The hook mounted this file as it was then: a Netplay installed since, or a
# mount the hook could not replace while it was in use, leaves the old one in
# front of Onion's RetroArch. Hand over to the pak's current copy, under the same name.
if [ -z "${NETPLAY_SHADOW_CURRENT:-}" ] && [ -f "$NP/launcher/retroarch.sh" ] &&
   command -v cmp >/dev/null 2>&1 && ! cmp -s "$0" "$NP/launcher/retroarch.sh"; then
	echo "[netplay] a newer launcher is installed; running it" >&2
	NETPLAY_SHADOW_CURRENT=1 exec sh "$NP/launcher/retroarch.sh" "$@"
fi

STASH=/tmp/netplay/ra
REAL_RA="$STASH/retroarch"
[ -x "$REAL_RA" ] || { echo "[netplay] no real RetroArch at $REAL_RA" >&2; exit 127; }

# The player's MENU actions, if a session game before this one did not get to
# put them back (keymap.sh). A session game sets its own below.
sh "$NP/launcher/keymap.sh" restore

PLATFORM="$(cat "$STASH/platform" 2>/dev/null)"
[ -n "$PLATFORM" ] || exec "$REAL_RA" "$@"
DEVICE="$(np_onion_device 2>/dev/null)"
export PLATFORM DEVICE

. "$NP/launcher/state-path.sh"
if [ -z "$NETPLAY_SESSION" ] && [ -f "$NETPLAY_STATE/session" ]; then
	NETPLAY_SESSION="$NETPLAY_STATE/session"
	export NETPLAY_SESSION
fi
if [ -z "$NETPLAY_SESSION" ] &&
   [ "$NETPLAY_FORCE_SHIM" != "1" ] &&
   [ ! -f "$NETPLAY_STATE/force-shim" ]; then
	exec "$REAL_RA" "$@"
fi

# The core and the rom: Onion passes `-L <core>` before the rom, which is last.
CORE=
prev=
for a in "$@"; do
	[ "$prev" = "-L" ] && CORE="$a"
	prev="$a"
	ROM="$a"
done
# Some launchers (GBA) pass the core relative to RetroArch's folder.
case "$CORE" in
	/*) ;;
	?*) CORE="$(pwd)/$CORE" ;;
esac

# Wi-Fi power save, and a 3-4 player guest's sync with its host
# (guest-sync.sh), as for every firmware: before the core is read below,
# which that sync can change. A session pre-launch.sh found stale and
# cleaned up plays stock.
. "$NP/launcher/pre-launch.sh"
if [ ! -f "$NETPLAY_SESSION" ] &&
   [ "$NETPLAY_FORCE_SHIM" != "1" ] && [ ! -f "$NETPLAY_STATE/force-shim" ]; then
	exec "$REAL_RA" "$@"
fi

# The core the session agreed for this system (np_engine_core). The shim is
# still staged under Onion's core's filename (ONION_CORE), so only what loads
# behind it changes.
ONION_CORE="$CORE"
. "$NP/launcher/core-route.sh"
# No core every device in the session can run for this system: offline.
np_engine_offline "$ROM" && exec "$REAL_RA" "$@"
ENGINE_CORE=$(np_engine_core "$ROM")
if [ -n "$ENGINE_CORE" ] && [ "$ENGINE_CORE" != "$CORE" ]; then
	echo "[netplay] session core $(basename "$ENGINE_CORE" _libretro.so) in place of $(basename "$CORE" _libretro.so)" >&2
	CORE="$ENGINE_CORE"
fi
# Test only, as on spruce: an experimental core named in override-core loads
# behind the shim in place of the session's.
if [ -r /tmp/netplay/override-core ]; then
	_oc="$(cat /tmp/netplay/override-core 2>/dev/null)"
	if [ -f "$_oc" ]; then
		echo "[netplay] experimental override core $_oc in place of $CORE" >&2
		CORE="$_oc"
	fi
fi

# The Mini Plus and Mini Flip run the A30's armv7 shim and cores.
SHIM_PLATFORM=my282
NETPLAY_SHIM_PLATFORM=my282
export NETPLAY_SHIM_PLATFORM
if [ "${NETPLAY_ALLOW_ANY_CORE:-0}" != "1" ] && [ ! -f /tmp/netplay/allow-any-core ]; then
	case "$(basename "$CORE")" in
		fceumm_libretro.so|snes9x_libretro.so|snes9x2005_libretro.so|\
		mednafen_supafaust_libretro.so|picodrive_libretro.so|pcsx_rearmed_libretro.so|\
		gpsp_libretro.so|gpsp_plus_libretro.so|gambatte_libretro.so|mgba_libretro.so|armgba_libretro.so|arq_gba_libretro.so|\
		genesis_plus_gx_libretro.so|gearsystem_libretro.so|\
		gearsystem_link_libretro.so|race_dual_libretro.so|\
		mednafen_wswan_dual_libretro.so|tgbdual_libretro.so|superwhizkid_libretro.so|\
		superwhizkid_dual_libretro.so|parallel_n64_libretro.so) ;;
		*) exec "$REAL_RA" "$@" ;;
	esac
fi

SHIM="$NP/bin/$SHIM_PLATFORM/netplay_shim.so"
if [ ! -f "$SHIM" ]; then
	echo "[netplay] shim missing at $SHIM, launching stock" >&2
	exec "$REAL_RA" "$@"
fi

np_route_core "$ONION_CORE" "$CORE"
np_stage_shim || exec "$REAL_RA" "$@"

# The same command line with the shim as the core.
count=$#
prev=
for a in "$@"; do
	if [ "$prev" = "-L" ]; then set -- "$@" "$SHIM_AS"; else set -- "$@" "$a"; fi
	prev="$a"
done
shift "$count"

# RetroArch's settings for the session (retroarch-session.cfg): two players,
# no save states, rewind, run-ahead or fast-forward, and nothing written back
# to Onion's config on exit. RetroArch keeps one --appendconfig, a |-separated
# list, so ours joins one Onion passed.
# Saves stay in the folder of the core the player launched (np_save_cfg).
SESSION_CFG="$NP/launcher/retroarch-session.cfg"
SAVES_CFG=$(np_save_cfg "$ONION_CORE" "$REAL_CORE" "$ROM" "$@")
[ -n "$SAVES_CFG" ] && [ -f "$SESSION_CFG" ] && SESSION_CFG="$SESSION_CFG|$SAVES_CFG"
if [ -f "${SESSION_CFG%%|*}" ]; then
	count=$#
	prev=
	appended=0
	for a in "$@"; do
		if [ "$prev" = "--appendconfig" ]; then
			set -- "$@" "$a|$SESSION_CFG"
			appended=1
		else
			set -- "$@" "$a"
		fi
		prev="$a"
	done
	shift "$count"
	[ "$appended" = 1 ] || set -- --appendconfig "$SESSION_CFG" "$@"
fi

# Pass a stop on rather than dying before RetroArch has saved and the shim has
# put the CPU back.
child=
trap '[ -n "$child" ] && kill -TERM "$child" 2>/dev/null' TERM INT HUP
np_frontend() {
	"$REAL_RA" "$@" &
	child=$!
	wait "$child"
	rc=$?
	# A trapped signal ends the wait early; RetroArch is still shutting down.
	while kill -0 "$child" 2>/dev/null; do
		wait "$child"
		rc=$?
	done
	child=
	return "$rc"
}

# MENU opens RetroArch's menu for the game, not the GameSwitcher (keymap.sh).
sh "$NP/launcher/keymap.sh" session
np_run_session "$ROM" "$@"
rc=$?
sh "$NP/launcher/keymap.sh" restore
exit "$rc"
