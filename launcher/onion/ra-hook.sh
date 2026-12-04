#!/bin/sh
#
# Puts retroarch.sh in front of Onion's RetroArch, writing nothing to Onion.
#
#   ra-hook.sh up       stash RetroArch/retroarch, then mount the shadow over it
#   ra-hook.sh down     unmount both, leaving Onion's own mount as it was
#   ra-hook.sh status
#
# Every Onion game launcher runs RetroArch/retroarch. On the Mini Plus and
# Mini Flip, Onion's boot binds retroarch_miyoo354 there (once, at boot), so
# what is stashed is whatever that path shows now - the miyoo354 build on those
# devices. The stash is a bind mount in /tmp made before the shadow covers the
# path, so the shadow can still run it; `down` unmounts only the shadow and the
# stash, so Onion's own bind underneath is back. Mounts end at reboot.

# The pak this hook belongs to (App/Netplay or App/Netplay-Beta).
: "${NETPLAY_PAK:=$(cd "$(dirname "$0")/.." 2>/dev/null && pwd)}"
[ -f "$NETPLAY_PAK/launcher/firmware.sh" ] || NETPLAY_PAK=/mnt/SDCARD/App/Netplay
. "$NETPLAY_PAK/launcher/firmware.sh"
NP="$NETPLAY_PAK"
RA="$(cd -P "$SDCARD_PATH/RetroArch" 2>/dev/null && pwd)/retroarch" || RA="$SDCARD_PATH/RetroArch/retroarch"
STASH=/tmp/netplay/ra
SHADOW="$NP/launcher/retroarch.sh"
MARK="$STASH/retroarch.onion"

log() { echo "[netplay-ra] $*"; }

# How many mounts sit on a path (Onion's bind, then ours).
mounts_on() {
	awk -v p="$1" '$5 == p { n++ } END { print n + 0 }' /proc/self/mountinfo
}

do_up() {
	[ -n "$PLATFORM" ] || { log "PLATFORM not set"; return 1; }
	[ -f "$SHADOW" ] || { log "missing $SHADOW"; return 1; }
	[ -f "$RA" ] || { log "no RetroArch at $RA"; return 1; }
	restore_keymap
	mkdir -p "$STASH"
	echo "$PLATFORM" > "$STASH/platform"
	echo "$NP" > /tmp/netplay/active-pak   # the shadows follow this copy
	if [ -f "$MARK" ]; then
		# Already covered - by the shadow as it was when first bound. An
		# updated app replaces that file without touching this mount, so
		# take the shadow off and cover again with the current one.
		umount "$RA" 2>/dev/null || umount -l "$RA" 2>/dev/null || { log "cannot uncover retroarch"; return 1; }
		rm -f "$MARK"
	fi
	[ -f "$STASH/retroarch" ] || : > "$STASH/retroarch"
	if [ "$(mounts_on "$STASH/retroarch")" = 0 ]; then
		mount --bind "$RA" "$STASH/retroarch" || { log "cannot stash retroarch"; return 1; }
	fi
	if ! mount --bind "$SHADOW" "$RA"; then
		umount "$STASH/retroarch" 2>/dev/null
		log "cannot cover retroarch"
		return 1
	fi
	: > "$MARK"
	log "covered retroarch"
}

# The player's MENU actions, if a session game could not put them back
# (keymap.sh): on every change of the hook, since a hook going down or up
# means no game is running.
restore_keymap() {
	[ -f "$(dirname "$SHADOW")/keymap.sh" ] && sh "$(dirname "$SHADOW")/keymap.sh" restore
	return 0
}

do_down() {
	restore_keymap
	if [ -f "$MARK" ]; then
		umount "$RA" 2>/dev/null || log "cannot uncover retroarch"
		rm -f "$MARK"
	fi
	while [ "$(mounts_on "$STASH/retroarch")" != 0 ]; do
		umount "$STASH/retroarch" 2>/dev/null || break
	done
	rm -f "$STASH/retroarch" "$STASH/platform" /tmp/netplay/active-pak
	return 0
}

do_status() {
	if [ -f "$MARK" ]; then echo "covered  retroarch"; else echo "stock    retroarch"; fi
}

case "$1" in
	up)     do_up ;;
	down)   do_down ;;
	status) do_status ;;
	*) echo "usage: ra-hook.sh up|down|status" >&2; exit 2 ;;
esac
