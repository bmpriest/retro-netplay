#!/bin/sh
set -eu
# build-armv7.sh: the radio for DraStic 2.5.0.4 (ARMv7: A30, Miyoo Mini family),
# run inside the my282 toolchain (build-platforms), which sets CROSS_COMPILE.
cd "$(dirname "$0")"
flags='-O2 -g -marm -mcpu=cortex-a7 -mfpu=neon-vfpv4 -mfloat-abi=hard'
make -s BUILD=build-armv7 CC="${CROSS_COMPILE}gcc" CXX="${CROSS_COMPILE}g++" \
	CFLAGS="$flags" CXXFLAGS="$flags" build-armv7/libdrastic_wifi.so
"${CROSS_COMPILE}strip" --strip-unneeded -o build-armv7/libdrastic_wifi.stripped.so \
	build-armv7/libdrastic_wifi.so
