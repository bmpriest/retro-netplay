#!/bin/sh
# Legacy generations migrate once, including when snapshot creation is disabled.
set -eu
cd "$(dirname "$0")/.."
root=$(mktemp -d)
trap 'rm -rf "$root"' EXIT HUP INT TERM
export SDCARD_PATH="$root/card" NETPLAY_PAK="$root/pak" NETPLAY_STATE="$root/card/Saves/netplay"
export NETPLAY_SESSION="$NETPLAY_STATE/session"
mkdir -p "$NETPLAY_STATE" "$NETPLAY_PAK/backup" "$SDCARD_PATH/Saves/GBA"
printf 'role=host\n' > "$NETPLAY_SESSION"
printf 'session_save_backups=0\n' > "$NETPLAY_STATE/settings"
for gen in latest previous-1 previous-2; do
 mkdir -p "$NETPLAY_PAK/backup/$gen/GBA"
 printf '%s\n' "$gen" > "$NETPLAY_PAK/backup/$gen/GBA/Game.srm"
done
rom="$SDCARD_PATH/Roms/GBA/Game.gba"
sh launcher/common/save-backup.sh "$rom"
for gen in latest previous-1 previous-2; do
 test "$(cat "$NETPLAY_STATE/backup/$gen/GBA/Game.srm")" = "$gen"
done
test ! -e "$NETPLAY_PAK/backup"
# A second old copy must not replace newer generations at the durable path.
mkdir -p "$NETPLAY_PAK/backup/latest/GBA"
printf 'stale\n' > "$NETPLAY_PAK/backup/latest/GBA/Game.srm"
sh launcher/common/save-backup.sh "$rom"
test "$(cat "$NETPLAY_STATE/backup/latest/GBA/Game.srm")" = latest
printf 'session_save_backups=1\n' > "$NETPLAY_STATE/settings"
printf 'new\n' > "$SDCARD_PATH/Saves/GBA/Game.srm"
sh launcher/common/save-backup.sh "$rom"
test "$(cat "$NETPLAY_STATE/backup/latest/GBA/Game.srm")" = new
test "$(cat "$NETPLAY_STATE/backup/previous-1/GBA/Game.srm")" = latest
test "$(cat "$NETPLAY_STATE/backup/previous-2/GBA/Game.srm")" = previous-1
# Simulate replacing the whole application directory.
mv "$NETPLAY_PAK" "$root/replaced-pak"
test "$(cat "$NETPLAY_STATE/backup/latest/GBA/Game.srm")" = new
echo 'PASS backups migrate once, preserve all generations, rotate, and survive pak replacement'
