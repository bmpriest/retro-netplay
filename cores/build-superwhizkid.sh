#!/bin/sh
set -eu

# build-superwhizkid.sh armv7|aarch64 SRC OUT
#
# superwhizkid (ryanmsartor): the Bit Corporation Gamate, with its link cable
# over the libretro netpacket interface. Netplay ships its own pinned build so
# both ends of a session run identical code. The emulator is three C files;
# the core links them directly instead of going through the project's CMake,
# which also builds research tools the devices never need.
usage='usage: build-superwhizkid.sh armv7|aarch64 SRC OUT'
arch=${1:?$usage}
src=${2:?$usage}
out=${3:?$usage}
case "$arch" in
	armv7)   flags='-marm -mcpu=cortex-a7 -mfpu=neon-vfpv4 -mfloat-abi=hard' ;;
	aarch64) flags='-march=armv8-a -mcpu=cortex-a53' ;;
	*) echo "$usage" >&2; exit 2 ;;
esac
mkdir -p "$(dirname "$out")"
# shellcheck disable=SC2086
"${CROSS_COMPILE}gcc" -std=gnu11 -O3 -fPIC -shared $flags -DNDEBUG \
	-I"$src/src" -I"$src/shared/libretro" \
	"$src/libretro/gamate.c" "$src/src/gamate/gamate.c" "$src/src/gamate/cpu.c" \
	-Wl,--version-script="$src/shared/libretro/link.T" -Wl,--no-undefined -lm \
	-o "$out"
"${CROSS_COMPILE}strip" --strip-unneeded "$out"
