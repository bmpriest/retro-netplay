#!/bin/sh
#
# NextUI's platform layer, as Netplay's front end runs it on muOS.
#
#   stage-platform.sh <NextUI workspace/<platform>/platform> <dest>
#
# Netplay's NextUI front end compiles NextUI's own platform.c and common code.
# On muOS the same hardware is behind muOS, not NextUI, and three things differ:
#
#   input   NextUI reads the built-in pad's evdev codes (ANBERNIC-keys on
#           H700). muOS hides that device behind muinput's one virtual pad,
#           muOS-Keys, which sends standard gamepad codes: A, B, X and the
#           d-pad hat are the same, the rest are not. muOS-Keys is also an SDL
#           joystick; read through both, every press would count twice.
#   paths   NextUI's fonts and button art are under SDCARD_PATH/.system/res,
#           a compile-time /mnt/SDCARD that muOS does not have. mux_launch.sh
#           builds a small tree at /tmp/netplay-nextui instead.
#
# Each change is checked: a NextUI tree that no longer has the line changed
# fails the build here rather than running with NextUI's codes on muOS.

set -e
src=$1
dest=$2
[ -f "$src/platform.h" ] && [ -f "$src/platform.c" ] || { echo "stage-platform: no platform in $src" >&2; exit 2; }
[ -n "$dest" ] || { echo "usage: stage-platform.sh <src> <dest>" >&2; exit 2; }
mkdir -p "$dest"
cp -R "$src/." "$dest/"

# sub FILE PATTERN REPLACEMENT: sed -E on FILE, which must change exactly once.
sub() {
	before=$(grep -cE "$2" "$1" || true)
	[ "$before" = 1 ] || { echo "stage-platform: '$2' matches $before lines in $(basename "$1"), not 1" >&2; exit 1; }
	sed -E -i "s|$2|$3|" "$1"
}

h="$dest/platform.h"
# muOS-Keys (muinput) codes: BTN_WEST, BTN_TL/TR, BTN_TL2/TR2, BTN_SELECT,
# BTN_START, BTN_MODE, BTN_THUMBL/THUMBR.
sub "$h" '^(#define[[:space:]]+CODE_Y[[:space:]]+)306$'      '\1308'
sub "$h" '^(#define[[:space:]]+CODE_L1[[:space:]]+)308$'     '\1310'
sub "$h" '^(#define[[:space:]]+CODE_R1[[:space:]]+)309$'     '\1311'
sub "$h" '^(#define[[:space:]]+CODE_L2[[:space:]]+)314$'     '\1312'
sub "$h" '^(#define[[:space:]]+CODE_R2[[:space:]]+)315$'     '\1313'
sub "$h" '^(#define[[:space:]]+CODE_SELECT[[:space:]]+)310$' '\1314'
sub "$h" '^(#define[[:space:]]+CODE_START[[:space:]]+)311$'  '\1315'
sub "$h" '^(#define[[:space:]]+CODE_MENU[[:space:]]+)312$'   '\1316'
sub "$h" '^(#define[[:space:]]+CODE_L3[[:space:]]+\(dev_has_lstick \? )313( : CODE_NA\))$' '\1317\2'
sub "$h" '^(#define[[:space:]]+CODE_R3[[:space:]]+\(dev_has_rstick \? )316( : CODE_NA\))$' '\1318\2'
sub "$h" '^(#define[[:space:]]+SDCARD_PATH[[:space:]]+)"/mnt/SDCARD"$' '\1"/tmp/netplay-nextui"'

c="$dest/platform.c"
# muOS-Keys' sticks: ABS_X/ABS_Y and ABS_RX/ABS_RY.
sub "$c" '^(#define RAW_LSX[[:space:]]+)2$' '\10'
sub "$c" '^(#define RAW_LSY[[:space:]]+)3$' '\11'
sub "$c" '^(#define RAW_RSX[[:space:]]+)4$' '\13'
sub "$c" '^(#define RAW_RSY[[:space:]]+)5$' '\14'
# muOS-Keys is read through evdev like the built-in pad; not as a joystick too.
sub "$c" 'return name \&\& strcmp\(name, "ANBERNIC-keys"\) == 0;' \
	'return name \&\& (strcmp(name, "ANBERNIC-keys") == 0 \|\| strcmp(name, "muOS-Keys") == 0);'

echo "staged $(basename "$(dirname "$src")") platform for muOS in $dest"
