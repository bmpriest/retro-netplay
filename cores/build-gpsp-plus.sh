#!/bin/sh
set -eu

# build-gpsp-plus.sh armv7|aarch64 SRC OUT
#
# Ninoh-FOX's gpSP Plus: gpSP whose Cable Link runs every player's GBA on
# each device (2-4 players) and sends only buttons over the netpacket
# interface (the shim's link path), with the Wireless Adapter for the games
# that use one. Library name "gpSP", like stock gpSP, so Netplay ships it
# under its own file name (gpsp_plus_libretro.so).
#
# Every device in a session must run identical code; armv7 uses the flags of
# the project's own Miyoo Mini target (the A30 toolchain is the Mini's), and
# AArch64 its arm64 target. No LTO on either: the GBAs on one device must be
# the very same machine code.
usage='usage: build-gpsp-plus.sh armv7|aarch64 SRC OUT'
arch=${1:?$usage}
src=${2:?$usage}
out=${3:?$usage}
case "$arch" in
	armv7)   platform=miyoomini built=gpsp_plus_libretro.so ;;
	aarch64) platform=arm64     built=gpsp_libretro.so ;;
	*) echo "$usage" >&2; exit 2 ;;
esac
make -C "$src" platform="$platform" clean >/dev/null 2>&1 || true
# The miyoomini target names its own toolchain; the builder's replaces it.
make -C "$src" platform="$platform" \
	CC="${CROSS_COMPILE}gcc" CXX="${CROSS_COMPILE}g++" AR="${CROSS_COMPILE}ar" \
	NM="${CROSS_COMPILE}nm" OBJCOPY="${CROSS_COMPILE}objcopy" -j"${JOBS:-4}"
mkdir -p "$(dirname "$out")"
cp "$src/$built" "$out"
"${CROSS_COMPILE}strip" --strip-unneeded "$out"
