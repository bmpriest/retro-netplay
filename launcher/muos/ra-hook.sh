#!/bin/sh
#
# Puts shadow.sh in front of muOS's two libretro frontends, writing nothing to
# muOS:
#
#   ra-hook.sh up       stash each frontend binary, then mount the shadow over it
#   ra-hook.sh down     unmount both, leaving muOS's binaries as they were
#   ra-hook.sh status
#
# muOS runs every libretro game through one of them: RetroArch
# (/opt/muos/script/launch/lr-*.sh runs `retroarch ... -L <core> <rom>`) or its
# own Pickles (mu-*.sh runs `muxretro <core> <rom> [--fresh]`). Each binary is
# stashed with a bind mount in /tmp before the shadow covers it, so the shadow
# can still run it - under its own name, which muOS's suspend and quit find it
# by (pidof retroarch / muxretro). Mounts end at reboot.
#
# muOS installs /usr/bin/retroarch at boot only (S05device.sh), by writing a
# temporary file and renaming it into place: a rename onto a mount point fails
# rather than writing through into the shadow on the card.

# The pak this hook belongs to.
: "${NETPLAY_PAK:=$(cd "$(dirname "$0")/.." 2>/dev/null && pwd)}"
. "$NETPLAY_PAK/launcher/firmware.sh"
NP="$NETPLAY_PAK"
STASH=${NETPLAY_RA_STASH:-/tmp/netplay/ra}
SHADOW="$NP/launcher/shadow.sh"

log() { echo "[netplay-ra] $*"; }

# How many mounts sit on a path.
mounts_on() {
	awk -v p="$1" '$5 == p { n++ } END { print n + 0 }' /proc/self/mountinfo
}

# The frontends as "<name> <path>" lines, symlinks resolved: a bind mount
# lands on the file a symlink points at, and mountinfo records that path.
targets() {
	for _t in "retroarch $(np_muos_retroarch_bin)" "muxretro $(np_muos_pickles_bin)"; do
		_name=${_t%% *}
		_path=${_t#* }
		[ -n "$_path" ] && [ -f "$_path" ] || continue
		echo "$_name $(readlink -f "$_path" 2>/dev/null || echo "$_path")"
	done
}

cover() {
	_name=$1
	_path=$2
	_mark="$STASH/$_name.covered"
	if [ -f "$_mark" ]; then
		# Already covered - by the shadow as it was when first bound. An
		# updated app replaces that file without touching this mount, so
		# take the shadow off and cover again with the current one.
		umount "$_path" 2>/dev/null || umount -l "$_path" 2>/dev/null ||
			{ log "cannot uncover $_path"; return 1; }
		rm -f "$_mark"
	fi
	[ -f "$STASH/$_name" ] || : > "$STASH/$_name"
	if [ "$(mounts_on "$STASH/$_name")" = 0 ]; then
		mount --bind "$_path" "$STASH/$_name" || { log "cannot stash $_path"; return 1; }
	fi
	if ! mount --bind "$SHADOW" "$_path"; then
		umount "$STASH/$_name" 2>/dev/null
		log "cannot cover $_path"
		return 1
	fi
	echo "$_path" > "$_mark"
	log "covered $_path"
}

uncover() {
	_name=$1
	_mark="$STASH/$_name.covered"
	if [ -f "$_mark" ]; then
		_path=$(cat "$_mark")
		umount "$_path" 2>/dev/null || umount -l "$_path" 2>/dev/null || log "cannot uncover $_path"
		rm -f "$_mark"
	fi
	while [ "$(mounts_on "$STASH/$_name")" != 0 ]; do
		umount "$STASH/$_name" 2>/dev/null || break
	done
	rm -f "$STASH/$_name"
}

do_up() {
	PLATFORM=$(np_muos_platform) || { log "no Netplay build for board $(np_muos_device)"; return 1; }
	[ -f "$SHADOW" ] || { log "missing $SHADOW"; return 1; }
	mkdir -p "$STASH"
	echo "$PLATFORM" > "$STASH/platform"
	echo "$NP" > /tmp/netplay/active-pak   # the shadow follows this copy
	_rc=1
	_list=$(targets)
	[ -n "$_list" ] || { log "no RetroArch or Pickles found"; return 1; }
	while read -r _name _path; do
		cover "$_name" "$_path" && _rc=0
	done <<EOF
$_list
EOF
	return "$_rc"
}

do_down() {
	for _name in retroarch muxretro; do uncover "$_name"; done
	rm -f "$STASH/platform" /tmp/netplay/active-pak
	return 0
}

do_status() {
	for _name in retroarch muxretro; do
		if [ -f "$STASH/$_name.covered" ]; then
			echo "covered  $_name $(cat "$STASH/$_name.covered")"
		else
			echo "stock    $_name"
		fi
	done
}

case "$1" in
	up)     do_up ;;
	down)   do_down ;;
	status) do_status ;;
	*) echo "usage: ra-hook.sh up|down|status" >&2; exit 2 ;;
esac
