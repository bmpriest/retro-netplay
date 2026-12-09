#!/bin/sh
# Builds a pinned core for Android with the NDK, at the revision the handheld
# builds use, into dist/cores-android/<abi>/<name>_libretro_android.so.
#
#   ANDROID_NDK_HOME=... cores/build-android.sh fceumm
#
# Like the compatibility cores, the clone looks like libretro's buildbot (no
# tags, 7-digit hashes), because the core's version string comes from git and
# sessions compare it.
set -eu
ROOT=$(cd "$(dirname "$0")/.." && pwd)
: "${ANDROID_NDK_HOME:?set ANDROID_NDK_HOME}"
pin() { sed -n "s/^$1 *:= *//p" "$ROOT/Makefile" | head -1; }

NAME=${1:?core name}
case "$NAME" in
	fceumm) REPO=https://github.com/libretro/libretro-fceumm.git REV=$(pin FCEUMM_REV) ;;
	gambatte-dual) REPO=$(pin GAMBATTE_REPO) REV=$(pin GAMBATTE_REV) OUT=gambatte_dual ;;
	*) echo "no Android recipe for core: $NAME" >&2; exit 2 ;;
esac
[ -n "$REV" ] || { echo "no pin for $NAME in the Makefile" >&2; exit 2; }

SRC=$ROOT/.cache/cores/android/$NAME
STAMP=$SRC/.pinned-$REV
if [ ! -f "$STAMP" ]; then
	rm -rf "$SRC"
	mkdir -p "$(dirname "$SRC")"
	git clone -q "$REPO" "$SRC"
	git -C "$SRC" checkout -q "$REV"
	git -C "$SRC" config core.abbrev 7
	git -C "$SRC" tag -l | xargs -r git -C "$SRC" tag -d >/dev/null
	touch "$STAMP"
fi

OUT=${OUT:-$NAME}
BIN=$ANDROID_NDK_HOME/toolchains/llvm/prebuilt/linux-x86_64/bin
for abi in arm64-v8a armeabi-v7a; do
	mkdir -p "$ROOT/dist/cores-android/$abi"
	case $NAME in
	gambatte-dual)
		# No jni/: the makefile the handhelds use, with the NDK's compilers.
		case $abi in
		arm64-v8a) triple=aarch64-linux-android28 ;;
		*) triple=armv7a-linux-androideabi28 ;;
		esac
		# Its clean leaves some objects, and each ABI needs its own.
		git -C "$SRC" clean -fdxq -e ".pinned-*"
		make -C "$SRC" -f Makefile.libretro platform=unix HAVE_NETWORK=1 NETPLAY_DUAL_INSTANCE=1 \
			CC="$BIN/$triple-clang" CXX="$BIN/$triple-clang++" LD="$BIN/$triple-clang++" -j"$(nproc)"
		cp "$SRC/gambatte_libretro.so" "$ROOT/dist/cores-android/$abi/${OUT}_libretro_android.so"
		;;
	*)
		"$ANDROID_NDK_HOME/ndk-build" -C "$SRC/jni" -j"$(nproc)" \
			APP_ABI="$abi" APP_PLATFORM=android-28
		cp "$SRC/libs/$abi/libretro.so" "$ROOT/dist/cores-android/$abi/${OUT}_libretro_android.so"
		;;
	esac
done
ls -la "$ROOT"/dist/cores-android/*/"${OUT}_libretro_android.so"
