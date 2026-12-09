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

"$ANDROID_NDK_HOME/ndk-build" -C "$SRC/jni" -j"$(nproc)" \
	APP_ABI="arm64-v8a armeabi-v7a" APP_PLATFORM=android-28
for abi in arm64-v8a armeabi-v7a; do
	mkdir -p "$ROOT/dist/cores-android/$abi"
	cp "$SRC/libs/$abi/libretro.so" "$ROOT/dist/cores-android/$abi/${NAME}_libretro_android.so"
done
ls -la "$ROOT"/dist/cores-android/*/"${NAME}_libretro_android.so"
