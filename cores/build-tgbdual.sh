#!/bin/sh
set -eu

# build-tgbdual.sh armv7|aarch64 SRC OUT
#
# TGB Dual: two Game Boys and the link cable between them inside one core.
# Like Gearsystem's Gear-to-Gear, Netplay runs it as a shared-screen lockstep
# session in which each device shows and hears its own Game Boy (pad 1 plays
# Game Boy #1, pad 2 Game Boy #2), so the cable never leaves the process and
# only inputs cross the network.
#
# One build per word size serves every device: both ends of a session must
# run identical code. Its version names the Netplay build, as the core reports
# it to the identity check. libstdc++ is static because the devices' runtimes
# differ.
usage='usage: build-tgbdual.sh armv7|aarch64 SRC OUT'
arch=${1:?$usage}
src=${2:?$usage}
out=${3:?$usage}
case "$arch" in
	armv7)   flags='-O2 -fPIC -marm -mcpu=cortex-a7 -mfpu=neon-vfpv4 -mfloat-abi=hard' ;;
	aarch64) flags='-O2 -fPIC -march=armv8-a -mcpu=cortex-a53' ;;
	*) echo "$usage" >&2; exit 2 ;;
esac
make -C "$src" platform=unix clean >/dev/null 2>&1 || true
CFLAGS="$flags" CXXFLAGS="$flags" LDFLAGS='-static-libstdc++ -static-libgcc' \
	make -C "$src" platform=unix CC="${CROSS_COMPILE}gcc" CXX="${CROSS_COMPILE}g++" \
	AR="${CROSS_COMPILE}ar" GIT_VERSION=" ${TGBDUAL_VERSION:-netplay1}" -j"${JOBS:-4}"
mkdir -p "$(dirname "$out")"
cp "$src/tgbdual_libretro.so" "$out"
"${CROSS_COMPILE}strip" --strip-unneeded "$out"
