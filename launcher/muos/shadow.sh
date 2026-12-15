#!/bin/sh
#
# Neither RetroArch nor Pickles. ra-hook.sh bind-mounts this over both of muOS's
# libretro frontends, and the name it was run as says which one it stands in
# for:
#
#   retroarch   lr-*.sh: retroarch -v -f [--appendconfig=<list>] -L <core> <rom>
#   muxretro    mu-*.sh: muxretro <core> <rom> [--fresh]
#
# For an armed session it runs the same command with the shim in the core's
# place. With no session, or a core the shim does not drive, the real binary
# (stashed by ra-hook.sh) is exec'd with the arguments we were given, byte for
# byte.
#
# The real binaries keep their names (/tmp/netplay/ra/retroarch, .../muxretro),
# which muOS's suspend and quit look them up by. A signal sent to this shell is
# passed on below.

RUNTIME=${NETPLAY_MUOS_RUNTIME:-}
if [ -z "$RUNTIME" ]; then
	case "${0##*/}" in
		muxretro) RUNTIME=muxretro ;;
		*)        RUNTIME=retroarch ;;
	esac
fi
export NETPLAY_MUOS_RUNTIME="$RUNTIME"

STASH=${NETPLAY_RA_STASH:-/tmp/netplay/ra}
REAL="$STASH/$RUNTIME"
[ -x "$REAL" ] || { echo "[netplay] no real $RUNTIME at $REAL" >&2; exit 127; }
# Pickles finds its libraries (libui.so, ...) at $ORIGIN/lib, which from the
# stash is /tmp/netplay/ra/lib. muOS's launch scripts already export its
# MUX_LIB (/opt/muos/frontend/lib); this covers a caller that did not, from
# the folder the hook found Pickles in.
if [ "$RUNTIME" = muxretro ] && [ -r "$STASH/muxretro.covered" ]; then
	_lib="$(dirname "$(cat "$STASH/muxretro.covered")")/lib"
	case ":${LD_LIBRARY_PATH-}:" in
		*":$_lib:"*) ;;
		*) [ -d "$_lib" ] && LD_LIBRARY_PATH="$_lib${LD_LIBRARY_PATH:+:$LD_LIBRARY_PATH}" && export LD_LIBRARY_PATH ;;
	esac
fi

if [ -z "$NETPLAY_PAK" ] && [ -r /tmp/netplay/active-pak ]; then
	_ap="$(cat /tmp/netplay/active-pak 2>/dev/null)"
	[ -f "$_ap/launcher/firmware.sh" ] && NETPLAY_PAK="$_ap"
fi
[ -n "$NETPLAY_PAK" ] && [ -f "$NETPLAY_PAK/launcher/firmware.sh" ] || exec "$REAL" "$@"
. "$NETPLAY_PAK/launcher/firmware.sh"
NP="$NETPLAY_PAK"
# The hook mounted this file as it was then: a Netplay installed since leaves
# the old one in front of the frontend. Hand over to the pak's current copy.
if [ -z "${NETPLAY_SHADOW_CURRENT:-}" ] && [ -f "$NP/launcher/shadow.sh" ] &&
   ! cmp -s "$0" "$NP/launcher/shadow.sh"; then
	echo "[netplay] a newer launcher is installed; running it" >&2
	NETPLAY_SHADOW_CURRENT=1 exec sh "$NP/launcher/shadow.sh" "$@"
fi

PLATFORM="$(cat "$STASH/platform" 2>/dev/null)"
[ -n "$PLATFORM" ] || exec "$REAL" "$@"
DEVICE="$(np_muos_device)"
export PLATFORM DEVICE

. "$NP/launcher/state-path.sh"
if [ -z "$NETPLAY_SESSION" ] && [ -f "$NETPLAY_STATE/session" ]; then
	NETPLAY_SESSION="$NETPLAY_STATE/session"
	export NETPLAY_SESSION
fi
np_armed() {
	[ -n "$NETPLAY_SESSION" ] && [ -f "$NETPLAY_SESSION" ] && return 0
	[ "$NETPLAY_FORCE_SHIM" = "1" ] || [ -f "$NETPLAY_STATE/force-shim" ]
}
np_armed || exec "$REAL" "$@"

# The core and the rom. RetroArch takes `-L <core>` and the rom last; Pickles
# takes them as its first two arguments.
CORE=
ROM=
if [ "$RUNTIME" = muxretro ]; then
	CORE="$1"
	ROM="$2"
else
	prev=
	for a in "$@"; do
		[ "$prev" = "-L" ] && CORE="$a"
		prev="$a"
		ROM="$a"
	done
fi
[ -n "$CORE" ] || exec "$REAL" "$@"

# Wi-Fi power save, and a 3-4 player guest's sync with its host
# (guest-sync.sh), as for every firmware: before the core is read below,
# which that sync can change. A session pre-launch.sh found stale and
# cleaned up plays stock.
. "$NP/launcher/pre-launch.sh"
[ -n "$NETPLAY_SESSION" ] && [ ! -f "$NETPLAY_SESSION" ] && NETPLAY_SESSION=
np_armed || exec "$REAL" "$@"

# The core the session agreed for this system (np_engine_core). The shim is
# still staged under muOS's core's filename (MUOS_CORE), so only what loads
# behind it changes: Pickles names its SRAM folder after that filename, and
# RetroArch its per-core config.
MUOS_CORE="$CORE"
. "$NP/launcher/core-route.sh"
# No core every device in the session can run for this system: offline.
np_engine_offline "$ROM" && exec "$REAL" "$@"
ENGINE_CORE=$(np_engine_core "$ROM")
if [ -n "$ENGINE_CORE" ] && [ "$ENGINE_CORE" != "$CORE" ]; then
	echo "[netplay] session core $(basename "$ENGINE_CORE" _libretro.so) in place of $(basename "$CORE" _libretro.so)" >&2
	CORE="$ENGINE_CORE"
fi
# Test only, as on spruce and Onion: an experimental core named in
# override-core loads behind the shim in place of the session's.
if [ -r /tmp/netplay/override-core ]; then
	_oc="$(cat /tmp/netplay/override-core 2>/dev/null)"
	if [ -f "$_oc" ]; then
		echo "[netplay] experimental override core $_oc in place of $CORE" >&2
		CORE="$_oc"
	fi
fi

if [ "${NETPLAY_ALLOW_ANY_CORE:-0}" != "1" ] && [ ! -f /tmp/netplay/allow-any-core ]; then
	case "$(basename "$CORE")" in
		fceumm_libretro.so|snes9x_libretro.so|snes9x2005_libretro.so|\
		mednafen_supafaust_libretro.so|picodrive_libretro.so|pcsx_rearmed_libretro.so|\
		gpsp_libretro.so|gpsp_plus_libretro.so|gambatte_libretro.so|mgba_libretro.so|armgba_libretro.so|arq_gba_libretro.so|\
		genesis_plus_gx_libretro.so|gearsystem_libretro.so|\
		gearsystem_link_libretro.so|race_dual_libretro.so|\
		mednafen_wswan_dual_libretro.so|tgbdual_libretro.so|superwhizkid_libretro.so|\
		superwhizkid_dual_libretro.so|parallel_n64_libretro.so) ;;
		*) exec "$REAL" "$@" ;;
	esac
fi

SHIM="$NP/bin/$PLATFORM/netplay_shim.so"
if [ ! -f "$SHIM" ]; then
	echo "[netplay] shim missing at $SHIM, launching stock" >&2
	exec "$REAL" "$@"
fi

np_route_core "$MUOS_CORE" "$CORE"
np_stage_shim || exec "$REAL" "$@"

if [ "$RUNTIME" = muxretro ]; then
	# Pickles: the shim as the core, and the rom. Of Pickles' options,
	# --fresh always (no state of a solo game resumes into a session) and
	# never --netplay-* (Pickles' own netplay is not this protocol, and two
	# netplays on one core cannot both pace it). Pickles refuses any option
	# it does not know, so nothing else is added.
	shift 2
	count=$#
	fresh=0
	for a in "$@"; do
		case "$a" in
			--netplay-*) ;;
			--fresh|--restart) fresh=1; set -- "$@" "$a" ;;
			*) set -- "$@" "$a" ;;
		esac
	done
	shift "$count"
	[ "$fresh" = 1 ] || set -- "$@" --fresh
	set -- "$SHIM_AS" "$ROM" "$@"
else
	# RetroArch: the same command line with the shim as the core, and its
	# session settings (retroarch-session.cfg: two players, no save states,
	# rewind, run-ahead or fast-forward, nothing written back to muOS's
	# config on exit). RetroArch keeps one --appendconfig, a |-separated
	# list; muOS passes it as --appendconfig=<list> (no-autoload and
	# achievements files), which ours joins.
	# Saves stay in the folder of the core the player launched (np_save_cfg);
	# Pickles names its own by the staged file, so it needs none of this.
	SESSION_CFG="$NP/launcher/retroarch-session.cfg"
	SAVES_CFG=$(np_save_cfg "$MUOS_CORE" "$REAL_CORE" "$ROM" "$@")
	[ -n "$SAVES_CFG" ] && [ -f "$SESSION_CFG" ] && SESSION_CFG="$SESSION_CFG|$SAVES_CFG"
	count=$#
	prev=
	appended=0
	for a in "$@"; do
		if [ "$prev" = "-L" ]; then
			set -- "$@" "$SHIM_AS"
		elif [ "$prev" = "--appendconfig" ] && [ -f "${SESSION_CFG%%|*}" ]; then
			set -- "$@" "$a|$SESSION_CFG"
			appended=1
		else
			case "$a" in
				--appendconfig=*)
					if [ -f "${SESSION_CFG%%|*}" ]; then
						set -- "$@" "$a|$SESSION_CFG"
						appended=1
					else
						set -- "$@" "$a"
					fi
					;;
				*) set -- "$@" "$a" ;;
			esac
		fi
		prev="$a"
	done
	shift "$count"
	[ "$appended" = 1 ] || [ ! -f "${SESSION_CFG%%|*}" ] || set -- "--appendconfig=$SESSION_CFG" "$@"
fi

# Pass a stop on rather than dying before the frontend has saved and the shim
# has put the CPU back.
child=
trap '[ -n "$child" ] && kill -TERM "$child" 2>/dev/null' TERM INT HUP
np_frontend() {
	"$REAL" "$@" &
	child=$!
	wait "$child"
	rc=$?
	# A trapped signal ends the wait early; the frontend is still shutting down.
	while kill -0 "$child" 2>/dev/null; do
		wait "$child"
		rc=$?
	done
	child=
	return "$rc"
}

np_run_session "$ROM" "$@"
