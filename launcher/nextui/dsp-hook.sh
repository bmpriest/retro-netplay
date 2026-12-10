#!/bin/sh
#
# Puts Netplay's session wrapper (dsp-shadow.sh) in front of an upstream
# DSP.pak's DSperate, without writing to the pak. The way spruce's nds-hook.sh
# shadows spruce's DS emulators:
#
#   dsp-hook.sh up       bind the real binary at $STASH/dsperate, then mount the
#                        wrapper over Emus/<platform>/DSP.pak/<platform>/dsperate
#   dsp-hook.sh down     unmount both
#   dsp-hook.sh targets  the binaries `up` would cover, one per line
#
# Only a DSP.pak that is not Netplay's own build and whose DSperate can hold a
# session (v3.5.0 or later) is covered. Netplay's own DSP.pak (.netplay-installed,
# with the binary it records) has the session in its launch.sh already, and an
# older DSperate plays offline.
# bind-mount.sh runs up and down with the rest of Netplay's hooks.

: "${SDCARD_PATH:=/mnt/SDCARD}"
: "${PLATFORM:=tg5040}"
NP="${NETPLAY_PAK:-$(cd "$(dirname "$0")/.." 2>/dev/null && pwd)}"
STASH=${NETPLAY_DSP_STASH:-/tmp/netplay/dsp}
SHADOW=$NP/launcher/dsp-shadow.sh
MARKER="netplay-dsp-v1"

log() { echo "[netplay-dsp] $*"; }

. "$NP/launcher/mount-common.sh"

lan_capable() {
	grep -q DS_LAN_TIMEOUT_MS "$1" 2>/dev/null && grep -q -e '--lan-join' "$1" 2>/dev/null
}

# The binary as it is under the mount, if one is up: the stash holds it then.
real_binary() {
	if mount_is_mounted "$1" && [ -x "$STASH/dsperate" ]; then
		echo "$STASH/dsperate"
	else
		echo "$1"
	fi
}

targets() {
	_pak="$SDCARD_PATH/Emus/$PLATFORM/DSP.pak"
	_bin="$_pak/$PLATFORM/dsperate"
	[ -f "$_bin" ] || return 0
	_real=$(real_binary "$_bin")
	# Netplay's own build, as installed, has the session in its launch.sh. An
	# update unzipped over it keeps the marker but not the binary it records.
	if [ -f "$_pak/.netplay-installed" ] && grep -qx "$MARKER" "$_pak/.netplay-installed" &&
	   grep -qx "core_sha256=$(sha256sum "$_real" 2>/dev/null | awk '{print $1}')" "$_pak/.netplay-installed"; then
		return 0
	fi
	lan_capable "$_real" || return 0
	echo "$_bin"
}

down() {
	_bin="$SDCARD_PATH/Emus/$PLATFORM/DSP.pak/$PLATFORM/dsperate"
	if mount_is_mounted "$_bin"; then
		umount "$_bin" 2>/dev/null || umount -l "$_bin" 2>/dev/null || log "could not unmount $_bin"
	fi
	if mount_is_mounted "$STASH/dsperate"; then
		umount "$STASH/dsperate" 2>/dev/null || umount -l "$STASH/dsperate" 2>/dev/null
	fi
	rm -f "$STASH/dsperate" "$STASH/active-pak"
}

up() {
	[ -f "$SHADOW" ] || { log "missing $SHADOW"; return 1; }
	_bin=$(targets)
	if [ -z "$_bin" ]; then
		# Nothing to cover now: lift what an earlier up left, such as a mount
		# over a pak since replaced by Netplay's own.
		down
		return 0
	fi
	mkdir -p "$STASH" || return 1
	if mount_is_mounted "$_bin" && mount_is_mounted "$STASH/dsperate" &&
	   [ "$(cat "$STASH/active-pak" 2>/dev/null)" = "$NP" ]; then
		log "already up: $_bin"
		return 0
	fi
	if mount_is_mounted "$_bin"; then
		# Ours from a sibling install (Netplay.pak <-> Netplay-Beta.pak), or from
		# before a DSP.pak update: uncover it and mount this pak's wrapper.
		umount "$_bin" 2>/dev/null || umount -l "$_bin" 2>/dev/null || {
			log "$_bin is mounted and could not be uncovered"
			return 1
		}
	fi
	if mount_is_mounted "$STASH/dsperate"; then
		umount "$STASH/dsperate" 2>/dev/null || umount -l "$STASH/dsperate" 2>/dev/null
	fi
	: >"$STASH/dsperate" || return 1
	mount --bind "$_bin" "$STASH/dsperate" || { rm -f "$STASH/dsperate"; return 1; }
	if ! mount --bind "$SHADOW" "$_bin"; then
		umount "$STASH/dsperate" 2>/dev/null
		rm -f "$STASH/dsperate"
		return 1
	fi
	echo "$NP" >"$STASH/active-pak"
	log "up: $_bin"
}

case "$1" in
up) up ;;
down) down ;;
targets) targets ;;
*) echo "usage: $0 up|down|targets" >&2; exit 2 ;;
esac
