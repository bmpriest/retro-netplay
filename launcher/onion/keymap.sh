#!/bin/sh
#
# Onion's in-game MENU actions during a session.
#
#   keymap.sh session    before a session game
#   keymap.sh restore    after it (and wherever a stale copy may be left)
#
# keymon reads them from .tmp_update/config/keymap.json: single, long and
# double press each run 1 GameSwitcher, 2 save and exit to the menu, 3 quick
# switch to the last game or 4 RetroArch's menu. The GameSwitcher pauses
# RetroArch and draws over it, so the peer hears nothing and drops the
# session (and on a Mini Flip it crashed, 2026-11-23); quick switch leaves for
# another game. In a session both become RetroArch's menu, which the shim
# already handles (the peer waits with a message). Save and exit stays: the
# session blocks the save state, and leaving the game is allowed.
#
# The player's file is kept in Netplay's state and put back afterwards; keymon
# rereads the keymap on its next button event after /tmp/settings_changed.

SYSDIR=/mnt/SDCARD/.tmp_update
KEYMAP=$SYSDIR/config/keymap.json
STATE=${NETPLAY_STATE:-/mnt/SDCARD/Saves/netplay}
SAVED=$STATE/onion-keymap.json
NONE=$STATE/onion-keymap.none

log() { echo "[netplay-keymap] $*" >&2; }

notify_keymon() { : > /tmp/settings_changed; }

session() {
	mkdir -p "$STATE"
	# A copy already there is the player's, from a session that did not end
	# cleanly: keep it rather than saving our own edit over it.
	if [ ! -f "$SAVED" ] && [ ! -f "$NONE" ]; then
		if [ -f "$KEYMAP" ]; then
			cp -f "$KEYMAP" "$SAVED" || { log "cannot save $KEYMAP"; return 1; }
		else
			: > "$NONE"
		fi
	fi
	if [ -f "$KEYMAP" ]; then
		sed -r 's/("ingame_(single|long|double)_press"[[:space:]]*:)[[:space:]]*[13]([[:space:]]*,?)[[:space:]]*$/\1 4\3/' \
			"$KEYMAP" > "$KEYMAP.netplay" && mv -f "$KEYMAP.netplay" "$KEYMAP"
	else
		# Onion's defaults are 1, 2, 3.
		mkdir -p "$SYSDIR/config"
		printf '{\n    "ingame_single_press": 4,\n    "ingame_long_press": 2,\n    "ingame_double_press": 4\n}\n' > "$KEYMAP"
	fi
	sync
	notify_keymon
	log "MENU opens RetroArch's menu for the session"
}

restore() {
	if [ -f "$SAVED" ]; then
		mv -f "$SAVED" "$KEYMAP" && log "player's MENU actions restored"
	elif [ -f "$NONE" ]; then
		rm -f "$KEYMAP" "$NONE" && log "player's MENU actions restored (defaults)"
	else
		return 0
	fi
	rm -f "$NONE"
	sync
	notify_keymon
}

case "$1" in
	session) session ;;
	restore) restore ;;
	*) echo "usage: $0 session|restore" >&2; exit 2 ;;
esac
