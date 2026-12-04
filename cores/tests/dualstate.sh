#!/bin/sh
# The paired cores' state contract (cores/tests/dualstate.c) on the host:
# a state that fails to load changes nothing, and a loaded one replays.
#
#   cores/tests/dualstate.sh
#
# Built here: superwhizkid Dual (needs a Gamate BIOS and a cartridge:
# SWK_TESTING=dir holding gamate_bios_*.bin and ROMs/*.zip, by default
# ~/dev/sbcs/cores/superwhizkid/testing; skipped without) and mGBA Dual
# (mgbadual.sh's host build, its synthetic link ROM). The other paired cores
# (Gambatte Dual, Gearsystem Gear-to-Gear, WonderSwan Dual, TGB Dual) run the
# same program on a device against their shipped builds:
#
#   DUALSTATE_CASES="core.so|rom|sysdir|options|accepts;..." cores/tests/dualstate.sh
#
# runs those cases too (accepts=1 for a core that takes any state of the right
# size unchecked).
set -e
cd "$(dirname "$0")/../.."
echo "== paired cores: state loads are all or nothing"
OUT=$(mktemp -d)
trap 'rm -rf "$OUT"' EXIT
${CC:-cc} -std=gnu99 -O2 -Wall -Wextra -I.cache/cores/superwhizkid/shared/libretro \
	-o "$OUT/dualstate" cores/tests/dualstate.c -ldl 2>"$OUT/cc.log" ||
	${CC:-cc} -std=gnu99 -O2 -Wall -Wextra -I.cache/cores/mgba/src/platform/libretro \
		-o "$OUT/dualstate" cores/tests/dualstate.c -ldl
fail=0
one() { # CORE ROM SYSDIR [OPTIONS] [ACCEPTS]
	if DUALSTATE_OPTS="${4:-}" DUALSTATE_ACCEPTS="${5:-}" "$OUT/dualstate" "$1" "$2" "$3" > "$OUT/run.log" 2>&1; then
		sed 's/^/  /' "$OUT/run.log"
	else
		sed 's/^/  /' "$OUT/run.log"; fail=1
	fi
}

# superwhizkid Dual, built as cores/build-superwhizkid.sh builds it.
S=.cache/cores/superwhizkid
T=${SWK_TESTING:-$HOME/dev/sbcs/cores/superwhizkid/testing}
rom=$(ls "$T"/ROMs/*.zip 2>/dev/null | grep -m1 'World Cup Soccer' || ls "$T"/ROMs/*.zip 2>/dev/null | head -1)
if [ ! -f "$S/libretro/gamate.c" ]; then
	echo "  SKIP superwhizkid Dual: source not fetched (make cores-superwhizkid)"
elif [ -z "$rom" ] || ! ls "$T"/gamate_bios_*.bin >/dev/null 2>&1; then
	echo "  SKIP superwhizkid Dual: no Gamate BIOS and cartridge in $T"
else
	${CC:-cc} -std=gnu11 -O2 -fPIC -shared -DSWK_DUAL -DNDEBUG -I"$S/src" -I"$S/shared/libretro" \
		"$S/libretro/gamate.c" "$S/src/gamate/gamate.c" "$S/src/gamate/cpu.c" -lm -o "$OUT/swk_dual.so"
	unzip -p "$rom" > "$OUT/gamate.bin"
	one "$OUT/swk_dual.so" "$OUT/gamate.bin" "$T"
fi

# mGBA Dual: mgbadual.sh's host build of the paired core.
M=.cache/cores/.mgba-host-dual/build/mgba_libretro.so
if [ ! -f "$M" ]; then
	echo "  SKIP mGBA Dual: no host build (cores/tests/mgbadual.sh makes it)"
else
	one "$M" synthetic-gba "$OUT"
fi

# Cases named by the caller (a device run against shipped builds).
if [ -n "${DUALSTATE_CASES:-}" ]; then
	echo "$DUALSTATE_CASES" | tr ';' '\n' | while IFS='|' read -r core rom sys opts accepts; do
		[ -n "$core" ] || continue
		one "$core" "$rom" "${sys:-$OUT}" "$opts" "$accepts"
		[ $fail = 0 ] || exit 1
	done || fail=1
fi
[ $fail = 0 ] && echo PASS || { echo FAIL; exit 1; }
