#!/bin/sh
set -eu

# build-superwhizkid.sh armv7|aarch64 SRC OUT [DUAL_OUT]
#
# superwhizkid (ryanmsartor): the Bit Corporation Gamate. OUT is the link
# build (its cable over the libretro netpacket interface, one Gamate per
# device); DUAL_OUT the paired build (-DSWK_DUAL, Netplay's patch: both
# Gamates and the cable in one core). Netplay ships its own pinned builds so
# both ends of a session run identical code. The emulator is three C files;
# the cores link them directly instead of going through the project's CMake,
# which also builds research tools the devices never need.
usage='usage: build-superwhizkid.sh armv7|aarch64 SRC OUT [DUAL_OUT]'
arch=${1:?$usage}
src=${2:?$usage}
out=${3:?$usage}
dual=${4:-}
case "$arch" in
	armv7)   flags='-marm -mcpu=cortex-a7 -mfpu=neon-vfpv4 -mfloat-abi=hard' ;;
	aarch64) flags='-march=armv8-a -mcpu=cortex-a53' ;;
	*) echo "$usage" >&2; exit 2 ;;
esac
build() { # OUT [DEFINES...]
	o=$1; shift
	mkdir -p "$(dirname "$o")"
	# shellcheck disable=SC2086
	"${CROSS_COMPILE}gcc" -std=gnu11 -O3 -fPIC -shared $flags -DNDEBUG "$@" \
		-I"$src/src" -I"$src/shared/libretro" \
		"$src/libretro/gamate.c" "$src/src/gamate/gamate.c" "$src/src/gamate/cpu.c" \
		-Wl,--version-script="$src/shared/libretro/link.T" -Wl,--no-undefined -lm \
		-o "$o"
	"${CROSS_COMPILE}strip" --strip-unneeded "$o"
}
build "$out"
[ -z "$dual" ] || build "$dual" -DSWK_DUAL
