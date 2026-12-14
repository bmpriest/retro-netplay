#!/bin/sh
#
# This device's armGBA option file for a test, and putting the user's back.
#
#   armgba-setup.sh MODE [KEY=VALUE...]   MODE: together | separate | off
#   armgba-setup.sh restore
#
# Writes RetroArch's armGBA.opt with Link Mode MODE, two players and the
# player numbers off (they would sit on every reference screen), plus any
# armgba_* KEY=VALUE given. Joining a session agrees these with the other
# device (the host's win); a file written after joining needs
# `ctl.sh sync` on the guest before the game opens, then
# `check.sh armgba MODE` on both to confirm what was agreed.
#
# The user's own file is saved once, the first time, and `restore` puts it
# back (or removes the test's when there was none).
#
# spruce now ships arqGBA (armGBA renamed), whose options are the same,
# named arq_gba_*, in arqGBA.opt. A device with arqGBA gets that file too, and
# one with neither core gets armGBA's (NextUI keeps its options elsewhere).

RA=/mnt/SDCARD/RetroArch/.retroarch
SAVED=/tmp/netplay-devbridge/armgba-opt

# NAME:PREFIX for each armGBA this device has.
cores=
ls "$RA"/cores*/armgba_libretro.so >/dev/null 2>&1 && cores="$cores armGBA:armgba_"
ls "$RA"/cores*/arq_gba_libretro.so >/dev/null 2>&1 && cores="$cores arqGBA:arq_gba_"
[ -n "$cores" ] || cores=armGBA:armgba_

case $1 in
restore)
	[ -d "$SAVED" ] || { echo "armgba-setup: nothing saved"; exit 0; }
	for c in $cores; do
		NAME=${c%%:*} OPT=$RA/config/${c%%:*}/${c%%:*}.opt
		if [ -f "$SAVED/$NAME.opt" ]; then cp "$SAVED/$NAME.opt" "$OPT"; else rm -f "$OPT"; fi
	done
	sync && rm -rf "$SAVED" || exit 1
	echo "armgba-setup: restored"
	;;
together|separate|off|gamecube)
	MODE=$1; shift
	first=0
	if [ ! -d "$SAVED" ]; then mkdir -p "$SAVED" || exit 1; first=1; fi
	for c in $cores; do
		NAME=${c%%:*} PREFIX=${c#*:}
		D=$RA/config/$NAME OPT=$RA/config/$NAME/$NAME.opt
		mkdir -p "$D" || exit 1
		[ $first = 1 ] && [ -f "$OPT" ] && cp "$OPT" "$SAVED/$NAME.opt"
		{
			printf '%slink_mode = "%s"\n' "$PREFIX" "$MODE"
			printf '%slink_players = "2"\n' "$PREFIX"
			printf '%splayer_numbers = "disabled"\n' "$PREFIX"
			for kv; do
				k=${kv%%=*}
				case $k in armgba_*) k=$PREFIX${k#armgba_} ;; esac
				printf '%s = "%s"\n' "$k" "${kv#*=}"
			done
		} > "$OPT.tmp" && mv "$OPT.tmp" "$OPT" || exit 1
		echo "armgba-setup: $NAME Link Mode $MODE"
	done
	sync || exit 1
	;;
*) echo "usage: armgba-setup.sh together|separate|off [KEY=VALUE...] | restore" >&2; exit 2 ;;
esac
