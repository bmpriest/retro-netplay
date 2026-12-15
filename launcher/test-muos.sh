#!/bin/sh
# The muOS launcher against a fake muOS tree: what the frontend shadow runs in
# place of RetroArch and Pickles, systems.sh's core lookup, and session save
# backups. Host-only, no device needed; the bind mounts themselves are not
# exercised (ra-hook.sh needs root and a device).
#
#   ./test-muos.sh

set -e
HERE="$(cd "$(dirname "$0")" && pwd)"
ROOT=$(mktemp -d)
trap 'rm -rf "$ROOT"' EXIT
fail=0
ok()   { echo "  ok   $1"; }
bad()  { echo "  FAIL $1"; fail=1; }
check(){ if [ "$2" = "$3" ]; then ok "$1"; else bad "$1 (got '$2', want '$3')"; fi; }

# --- fake muOS ------------------------------------------------------------
MMC="$ROOT/mmc"
export MUOS_DEVICE_CONFIG="$ROOT/device"
export MUOS_SHARE="$ROOT/share"
export MUOS_STORE="$ROOT/store"
export NETPLAY_RA_STASH="$ROOT/stash"
mkdir -p "$MUOS_DEVICE_CONFIG/board" "$MUOS_DEVICE_CONFIG/storage/rom" "$MUOS_DEVICE_CONFIG/storage/sdcard"
echo rg35xx-h > "$MUOS_DEVICE_CONFIG/board/name"
echo "$MMC" > "$MUOS_DEVICE_CONFIG/storage/rom/mount"
echo "$ROOT/sd2" > "$MUOS_DEVICE_CONFIG/storage/sdcard/mount"

NP="$MMC/MUOS/application/Netplay"
STATE="$MMC/MUOS/netplay"
mkdir -p "$NP/bin/h700" "$STATE"
"$HERE/flatten.sh" muos "$NP/launcher"
chmod 755 "$NP/launcher"/*
printf 'shim\n' > "$NP/bin/h700/netplay_shim.so"

# The real frontends, stashed: each records the arguments it was given.
mkdir -p "$NETPLAY_RA_STASH"
echo h700 > "$NETPLAY_RA_STASH/platform"
for f in retroarch muxretro; do
	cat > "$NETPLAY_RA_STASH/$f" <<EOF
#!/bin/sh
: > "$ROOT/$f.args"
for a in "\$@"; do printf '%s\n' "\$a" >> "$ROOT/$f.args"; done
exit 0
EOF
	chmod 755 "$NETPLAY_RA_STASH/$f"
done
# The shadow as the hook mounts it, under each frontend's name.
mkdir -p "$ROOT/bin"
ln -s "$NP/launcher/shadow.sh" "$ROOT/bin/retroarch"
ln -s "$NP/launcher/shadow.sh" "$ROOT/bin/muxretro"
mkdir -p /tmp/netplay
CORES="$MUOS_SHARE/core"
mkdir -p "$CORES"
: > "$CORES/fceumm_libretro.so"
: > "$CORES/mame2003_plus_libretro.so"
ROMDIR="$MMC/ROMS/Nintendo Entertainment System (FC)"
mkdir -p "$ROMDIR"
ROM="$ROMDIR/River City Ransom (USA).zip"
: > "$ROM"

# Runs the shadow as <name> with the pak given, the way the hook leaves it.
run() {
	_name=$1; shift
	rm -f "$ROOT/$_name.args"
	NETPLAY_PAK="$NP" NETPLAY_SESSION= "$ROOT/bin/$_name" "$@" >"$ROOT/$_name.out" 2>&1
}
args() { tr '\n' ' ' < "$ROOT/$1.args" | sed 's/ $//'; }

echo "== unarmed: the real frontend, byte for byte"
run muxretro "$CORES/fceumm_libretro.so" "$ROM" --netplay-host
check "Pickles unchanged" "$(args muxretro)" "$CORES/fceumm_libretro.so $ROM --netplay-host"
run retroarch -v -f "--appendconfig=/x/a.cfg|/x/b.cfg" -L "$CORES/fceumm_libretro.so" "$ROM"
check "RetroArch unchanged" "$(args retroarch)" \
	"-v -f --appendconfig=/x/a.cfg|/x/b.cfg -L $CORES/fceumm_libretro.so $ROM"

echo "== armed (force-shim)"
: > "$STATE/force-shim"
SHIM_AS="$NP/cores/fceumm_libretro.so"
run muxretro "$CORES/fceumm_libretro.so" "$ROM"
check "Pickles: shim as the core, --fresh added" "$(args muxretro)" "$SHIM_AS $ROM --fresh"
check "shim staged under the core's filename" "$(cat "$SHIM_AS" 2>/dev/null)" shim
run muxretro "$CORES/fceumm_libretro.so" "$ROM" --fresh --netplay-join=10.0.0.1
check "Pickles: its own netplay dropped, --fresh kept once" "$(args muxretro)" "$SHIM_AS $ROM --fresh"
run muxretro "$CORES/fceumm_libretro.so" "$ROM" --restart
check "Pickles: --restart is already fresh" "$(args muxretro)" "$SHIM_AS $ROM --restart"
CFG="$NP/launcher/retroarch-session.cfg"
run retroarch -v -f "--appendconfig=/x/a.cfg|/x/b.cfg" -L "$CORES/fceumm_libretro.so" "$ROM"
check "RetroArch: shim as the core, session config joins muOS's list" "$(args retroarch)" \
	"-v -f --appendconfig=/x/a.cfg|/x/b.cfg|$CFG -L $SHIM_AS $ROM"
run retroarch -v -f -L "$CORES/fceumm_libretro.so" "$ROM"
check "RetroArch: session config added when muOS passes none" "$(args retroarch)" \
	"--appendconfig=$CFG -v -f -L $SHIM_AS $ROM"
run retroarch -v --appendconfig /x/a.cfg -L "$CORES/fceumm_libretro.so" "$ROM"
check "RetroArch: the two-argument form joins too" "$(args retroarch)" \
	"-v --appendconfig /x/a.cfg|$CFG -L $SHIM_AS $ROM"
run muxretro "$CORES/mame2003_plus_libretro.so" "$ROM"
check "a core the shim does not drive runs stock" "$(args muxretro)" "$CORES/mame2003_plus_libretro.so $ROM"
rm -f "$NP/bin/h700/netplay_shim.so"
run muxretro "$CORES/fceumm_libretro.so" "$ROM"
check "no shim for the platform runs stock" "$(args muxretro)" "$CORES/fceumm_libretro.so $ROM"
printf 'shim\n' > "$NP/bin/h700/netplay_shim.so"
rm -f "$STATE/force-shim"

echo "== session: the agreed engine core loads behind the shim"
mkdir -p "$NP/cores/compatibility/aarch64"
cat > "$STATE/session" <<EOF
role=client
session_id=00ff
engine.FC=fceumm
engine_core.FC=$CORES/fceumm_libretro.so
engine_none.SFC=1
EOF
run muxretro "$CORES/fceumm_libretro.so" "$ROM"
check "armed session runs the shim" "$(args muxretro)" "$SHIM_AS $ROM --fresh"
SFCDIR="$MMC/ROMS/Super Nintendo Entertainment System (SFC)"
mkdir -p "$SFCDIR"
: > "$SFCDIR/Game.sfc"
: > "$CORES/snes9x_libretro.so"
run muxretro "$CORES/snes9x_libretro.so" "$SFCDIR/Game.sfc"
check "a system with no common engine plays offline" "$(args muxretro)" "$CORES/snes9x_libretro.so $SFCDIR/Game.sfc"
rm -f "$STATE/session"

echo "== what main's RetroArch shadows do, muOS's does too"
check "a paired core's shutdown exits RetroArch, for the relaunch" \
	"$(grep -c '^load_dummy_on_core_shutdown = "false"' "$CFG")" 1
GBADIR="$MMC/ROMS/Nintendo Game Boy Advance (GBA)"
mkdir -p "$GBADIR" "$MUOS_SHARE/info/config" "$MUOS_STORE/save/file/gpSP"
: > "$GBADIR/Ruby.gba"
: > "$CORES/arq_gba_libretro.so"
: > "$STATE/force-shim"
run muxretro "$CORES/arq_gba_libretro.so" "$GBADIR/Ruby.gba"
check "arqGBA runs behind the shim" "$(args muxretro)" "$NP/cores/arq_gba_libretro.so $GBADIR/Ruby.gba --fresh"
rm -f "$STATE/force-shim"
: > "$CORES/gpsp_libretro.so"
: > "$CORES/gpsp_plus_libretro.so"
printf 'savefile_directory = "%s/save/file"\nsort_savefiles_enable = "true"\n' "$MUOS_STORE" \
	> "$MUOS_SHARE/info/config/retroarch.cfg"
printf 'role=host\nsession_id=00ff\nengine.GBA=gpsp-plus\nengine_core.GBA=%s\n' "$CORES/gpsp_plus_libretro.so" > "$STATE/session"
export NETPLAY_RA_SAVES_CFG="$ROOT/ra-saves.cfg"
run retroarch -v -f -L "$CORES/gpsp_libretro.so" "$GBADIR/Ruby.gba"
check "another session core keeps the player's save folder" \
	"$(sed -n 's/^savefile_directory = "\(.*\)"$/\1/p' "$NETPLAY_RA_SAVES_CFG" 2>/dev/null)" "$MUOS_STORE/save/file/gpSP"
check "the save config joins RetroArch's list" "$(head -n 1 "$ROOT/retroarch.args")" "--appendconfig=$CFG|$NETPLAY_RA_SAVES_CFG"
run muxretro "$CORES/gpsp_libretro.so" "$GBADIR/Ruby.gba"
check "Pickles takes no RetroArch config" "$(args muxretro)" "$NP/cores/gpsp_libretro.so $GBADIR/Ruby.gba --fresh"
rm -f "$STATE/session"

echo "== systems.sh"
mkdir -p "$MUOS_SHARE/info/content/Nintendo Entertainment System (FC)" "$MUOS_STORE/info/manifest" "$MUOS_SHARE/info/manifest"
printf 'fceumm_libretro.so\nNintendo NES - Famicom\nNintendo NES - Famicom\n0\nmu-fceumm\n' \
	> "$MUOS_SHARE/info/content/Nintendo Entertainment System (FC)/core.cfg"
check "the folder's assignment" "$(sh "$NP/launcher/systems.sh" core FC)" fceumm
if command -v jq >/dev/null 2>&1; then
	printf '{"sfc":"Nintendo SNES - SFC"}\n' > "$MUOS_STORE/info/manifest/assign.json"
	printf '{"Nintendo SNES - SFC":{"default":"snes9x","libretro":{"snes9x":{"core":"snes9x_libretro.so"}}}}\n' \
		> "$MUOS_SHARE/info/manifest/core.json"
	check "an unassigned folder takes muOS's default" "$(sh "$NP/launcher/systems.sh" core SFC)" snes9x
else
	echo "  skip muOS default lookup (no jq on this host)"
fi
sh "$NP/launcher/systems.sh" core WS >/dev/null 2>&1 && bad "an unknown system answers nothing" || ok "an unknown system answers nothing"

echo "== session save backups"
mkdir -p "$MUOS_STORE/pickles/sram/fceumm" "$MUOS_STORE/save/file"
printf 'pickles\n' > "$MUOS_STORE/pickles/sram/fceumm/River City Ransom (USA).srm"
printf 'ra\n' > "$MUOS_STORE/save/file/River City Ransom (USA).srm"
printf 'role=host\n' > "$STATE/session"
NETPLAY_FIRMWARE=muos SDCARD_PATH="$MMC" NETPLAY_STATE="$STATE" NETPLAY_PAK="$NP" \
	NETPLAY_SESSION="$STATE/session" sh "$NP/launcher/save-backup.sh" "$ROM"
check "Pickles SRAM backed up" \
	"$(cat "$STATE/backup/latest/pickles/sram/fceumm/River City Ransom (USA).srm" 2>/dev/null)" pickles
check "RetroArch save backed up" \
	"$(cat "$STATE/backup/latest/save/file/River City Ransom (USA).srm" 2>/dev/null)" ra
rm -f "$STATE/session"

[ "$fail" = 0 ] && echo "muOS launcher: all passed" || echo "muOS launcher: FAILED"
exit "$fail"
