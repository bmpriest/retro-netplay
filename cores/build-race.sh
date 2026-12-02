#!/bin/sh
set -eu

# build-race.sh armv7|aarch64 SRC OUT
#
# RACE (Neo Geo Pocket) with Ninoh-FOX's dual link and Netplay's resync
# (cores/patches/race-001-dual-resync.patch): both consoles run on each
# device, the cable between them in memory, and only buttons cross the
# network over the netpacket interface (the shim's link path). Library name
# "RACE", like stock RACE, so Netplay ships it under its own file name.
#
# Both ends of a session must run identical code; its version names the
# Netplay patch set, as the core reports it. libstdc++ is static because the
# devices' runtimes differ.
usage='usage: build-race.sh armv7|aarch64 SRC OUT'
arch=${1:?$usage}
src=${2:?$usage}
out=${3:?$usage}
case "$arch" in
	armv7)   flags='-O2 -fPIC -marm -mcpu=cortex-a7 -mfpu=neon-vfpv4 -mfloat-abi=hard' ;;
	aarch64) flags='-O2 -fPIC -march=armv8-a -mcpu=cortex-a53' ;;
	*) echo "$usage" >&2; exit 2 ;;
esac
make -C "$src" platform=unix clean >/dev/null 2>&1 || true
# Flags through the environment: the makefile adds its own to them.
CFLAGS="$flags" CXXFLAGS="$flags" LDFLAGS='-static-libstdc++ -static-libgcc' \
	make -C "$src" platform=unix CC="${CROSS_COMPILE}gcc" CXX="${CROSS_COMPILE}g++" \
	AR="${CROSS_COMPILE}ar" GIT_VERSION="\" ${RACE_VERSION:-08f40c7-netplay1}\"" -j"${JOBS:-4}"
mkdir -p "$(dirname "$out")"
cp "$src/race_libretro.so" "$out"
"${CROSS_COMPILE}strip" --strip-unneeded "$out"
