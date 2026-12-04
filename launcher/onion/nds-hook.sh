#!/bin/sh
#
# Puts nds-shadow.sh in front of Onion's DraStic, writing nothing to Onion.
#
#   nds-hook.sh up      stash Emu/NDS/drastic, then mount the shadow over it
#   nds-hook.sh down    unmount both
#
# Onion's Emu/NDS/launch.sh (stock, or dsfast's) runs ./drastic from Emu/NDS;
# the shadow adds the DS radio when a session is armed and runs the stashed
# binary. Mounts end at reboot.

: "${NETPLAY_PAK:=$(cd "$(dirname "$0")/.." 2>/dev/null && pwd)}"
[ -f "$NETPLAY_PAK/launcher/firmware.sh" ] || NETPLAY_PAK=/mnt/SDCARD/App/Netplay
. "$NETPLAY_PAK/launcher/firmware.sh"
dir="$(cd -P "$SDCARD_PATH/Emu/NDS" 2>/dev/null && pwd)" || exit 1
target=$dir/drastic
stash=/tmp/netplay/nds
shadow=$NETPLAY_PAK/launcher/nds-shadow.sh
mounted() { awk -v p="$1" '$5 == p { f=1 } END { exit !f }' /proc/self/mountinfo; }

up() {
	[ -f "$shadow" ] && [ -x "$target" ] || return 1
	mkdir -p "$stash"
	# Already covered: by the shadow as it was when first bound. An updated app
	# replaces that file without touching the mount, so cover again.
	if mounted "$target"; then
		umount "$target" 2>/dev/null || umount -l "$target" || return 1
	fi
	if ! mounted "$stash/drastic"; then
		: > "$stash/drastic"
		mount --bind "$target" "$stash/drastic" || return 1
	fi
	if ! mount --bind "$shadow" "$target"; then
		umount "$stash/drastic" 2>/dev/null
		return 1
	fi
	echo "[netplay-nds] covered drastic"
}

down() {
	mounted "$target" && umount "$target"
	mounted "$stash/drastic" && umount "$stash/drastic"
	rm -f "$stash/drastic"
	return 0
}

case "$1" in up) up ;; down) down ;; *) echo "usage: $0 up|down" >&2; exit 2 ;; esac
