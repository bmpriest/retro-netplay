#!/bin/sh
set -eu

# build-wswan-dual.sh aarch64|armv7 SRC OUT
#
# Beetle WonderSwan Dual (Squirbie's handheld-link-cores): two WonderSwans
# and the serial cable inside one core, pad 1 on console 1P and pad 2 on 2P.
# Netplay runs it as a shared-screen session (the shim shows each device its
# own console). SRC is beetle-wswan-libretro with handheld-link-cores'
# patches applied (Makefile: WSWAN_DUAL_STAMP). Their recipe, from
# cores/wswan-mednafen-dual/README.md: compile the inner core once for its
# symbol list, then dual/build_dual.sh builds two prefixed copies and links
# them. Its version names the Netplay build (with "1.9-os4", at most 31
# characters; the core checks).
usage='usage: build-wswan-dual.sh aarch64|armv7 SRC OUT'
arch=${1:?$usage}
src=${2:?$usage}
out=${3:?$usage}
case "$arch" in
	aarch64) mcpu='-march=armv8-a -mcpu=cortex-a53' ;;
	armv7)   mcpu='-marm -mcpu=cortex-a7 -mfpu=neon-vfpv4 -mfloat-abi=hard' ;;
	*) echo "$usage" >&2; exit 2 ;;
esac
case "$out" in /*) ;; *) out="$PWD/$out" ;; esac
cd "$src"
B=$PWD/b
rm -rf "$B"; mkdir -p "$B"
printf '#define GIT_VERSION " %s"\n' "${WSWAN_DUAL_VERSION:-netplay1}" > "$B/ver.h"
cat > "$B/flags" <<FLAGS
-O2 -DNDEBUG -fPIC $mcpu -I. -Imednafen -Imednafen/include -Ilibretro-common/include -DSIZEOF_DOUBLE=8
-DMEDNAFEN_VERSION_NUMERIC=931 -DMPC_FIXED_POINT -DSTDC_HEADERS -D__STDC_LIMIT_MACROS -D__LIBRETRO__ -D_LOW_ACCURACY_
-DINLINE=inline -DWANT_16BPP -DWANT_STEREO_SOUND -DFRONTEND_SUPPORTS_RGB565 -include $B/ver.h -w
FLAGS
SRCS="mednafen/wswan/sound.c mednafen/wswan/interrupt.c mednafen/wswan/comm.c mednafen/wswan/rtc.c mednafen/wswan/tcache.c
mednafen/wswan/gfx.c mednafen/wswan/wswan-memory.c mednafen/wswan/v30mz.c mednafen/wswan/eeprom.c mednafen/sound/Blip_Buffer.c
mednafen/mempatcher.c mednafen/state.c mednafen/settings.c libretro.c libretro-common/compat/compat_strl.c libretro-common/compat/compat_snprintf.c"
for s in $SRCS; do "${CROSS_COMPILE}gcc" @"$B/flags" -c -o "$B/inner_$(echo $s | tr / _).o" $s; done
# The devices' glibc (< 2.34) keeps pthreads in libpthread, which their link
# line does not name (it needs nothing on newer glibc): a compiler that adds it.
printf '#!/bin/sh\nexec %sgcc "$@" -pthread\n' "${CROSS_COMPILE}" > "$B/cc"
chmod +x "$B/cc"
CC="$B/cc" NM="${CROSS_COMPILE}nm" bash dual/build_dual.sh linux "$B" "$SRCS"
mkdir -p "$(dirname "$out")"
cp "$B/mednafen_wswan_dual_libretro.so" "$out"
"${CROSS_COMPILE}strip" --strip-unneeded "$out"
