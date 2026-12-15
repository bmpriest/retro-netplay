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
	# The handhelds' SFC engine: Supafaust, also what their "snes9x" compatibility core is.
	# 64-bit only so far: its 32-bit build wants a pthread call Bionic doesn't declare.
	mednafen_supafaust) REPO=$(pin SUPAFAUST_REPO) REV=$(pin SUPAFAUST_REV) ABIS=arm64-v8a \
		PATCHES=cores/patches/android/supafaust-001-no-affinity.patch ;;
	picodrive) REPO=https://github.com/irixxxx/picodrive.git REV=$(pin PICODRIVE_REV) SUBMODULES=1 \
		PATCHES="$(pin PICODRIVE_PATCH) cores/patches/android/picodrive-001-version.patch" ;;
	# Beside Strudel's own PCSX, which isn't the build the handhelds run.
	pcsx_rearmed) REPO=$(pin PCSX_REPO) REV=$(pin PCSX_REV) OUT=pcsx_rearmed_netplay ABIS=arm64-v8a \
		PATCHES="cores/patches/pcsx-rearmed-old-arm-hwcap.patch cores/patches/pcsx-rearmed-savestate-heap-garbage.patch \
cores/patches/rollback/pcsx-rearmed-001-exact-loads.patch cores/patches/rollback/pcsx-rearmed-002-auto-exact-clock.patch \
cores/patches/rollback/pcsx-rearmed-003-fast-states.patch cores/patches/android/pcsx-rearmed-001-build-info.patch" ;;
	gearsystem) REPO=$(pin GEARSYSTEM_REPO) REV=$(pin GEARSYSTEM_REV) OUT=gearsystem_link ABIS=arm64-v8a \
		PATCHES=$(pin GEARSYSTEM_PATCH) ;;
	mgba-dual) REPO=$(pin MGBA_REPO) REV=$(pin MGBA_REV) OUT=mgba_dual ABIS=arm64-v8a \
		PATCHES="cores/patches/mgba-001-build-lockstep-drivers.patch cores/patches/mgba-002-dual-frontend.patch" ;;
esac
[ -n "$REV" ] || { echo "no pin for $NAME in the Makefile" >&2; exit 2; }

SRC=$ROOT/.cache/cores/android/$NAME
# A changed patch means a fresh clone, as the Makefile's stamps do.
EXTRA=
[ "$NAME" != mgba-dual ] || EXTRA="cores/mgba/libretro_dual.c shim/include/gambatte_dual.h"
PATCHED=$(cd "$ROOT" && cat ${PATCHES:-} $EXTRA /dev/null | cksum | cut -d' ' -f1)
STAMP=$SRC/.pinned-$REV-$PATCHED
if [ ! -f "$STAMP" ]; then
	rm -rf "$SRC"
	mkdir -p "$(dirname "$SRC")"
	git clone -q "$REPO" "$SRC"
	git -C "$SRC" checkout -q "$REV"
	[ -z "${SUBMODULES:-}" ] || git -C "$SRC" submodule update --init --recursive -q
	if [ "$NAME" = mgba-dual ]; then
		cp "$ROOT/cores/mgba/libretro_dual.c" "$ROOT/shim/include/gambatte_dual.h" "$SRC/src/platform/libretro/"
	fi
	for patch in ${PATCHES:-}; do patch -s -d "$SRC" -p1 < "$ROOT/$patch"; done
	git -C "$SRC" config core.abbrev 7
	git -C "$SRC" tag -l | xargs -r git -C "$SRC" tag -d >/dev/null
	touch "$STAMP"
fi

OUT=${OUT:-$NAME}
BIN=$ANDROID_NDK_HOME/toolchains/llvm/prebuilt/linux-x86_64/bin
for abi in ${ABIS:-arm64-v8a armeabi-v7a}; do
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
	pcsx_rearmed)
		# As cores/build-compat.sh.
		triple=aarch64-linux-android28
		make -C "$SRC" -f Makefile.libretro platform=unix clean >/dev/null 2>&1 || true
		git -C "$SRC" clean -fdxq -e ".pinned-*"
		git -C "$SRC" submodule foreach -q --recursive git clean -fdxq
		# Bionic has these in libc, and the makefile still links them.
		stubs=$SRC/.ndk-stubs
		mkdir -p "$stubs"
		"$BIN/llvm-ar" rcs "$stubs/libpthread.a"
		"$BIN/llvm-ar" rcs "$stubs/librt.a"
		LDFLAGS="-L$stubs" make -C "$SRC" -f Makefile.libretro platform=unix ARCH=arm64 DYNAREC=ari64 BUILTIN_GPU=neon NDRC_THREAD=0 \
			CC="$BIN/$triple-clang" CXX="$BIN/$triple-clang++" AR="$BIN/llvm-ar" -j"$(nproc)"
		cp "$SRC/pcsx_rearmed_libretro.so" "$ROOT/dist/cores-android/$abi/${OUT}_libretro_android.so"
		;;
	gearsystem)
		# The handhelds' makefile and version: it is what the identity check compares.
		triple=aarch64-linux-android28
		make -C "$SRC/platforms/libretro" platform=unix clean >/dev/null 2>&1 || true
		make -C "$SRC/platforms/libretro" platform=unix GIT_VERSION=3.9.25-netplay1 \
			CC="$BIN/$triple-clang" CXX="$BIN/$triple-clang++" AR="$BIN/llvm-ar" \
			LDFLAGS=-static-libstdc++ -j"$(nproc)"
		cp "$SRC/platforms/libretro/gearsystem_libretro.so" "$ROOT/dist/cores-android/$abi/${OUT}_libretro_android.so"
		;;
	mgba-dual)
		# As cores/build-mgba.sh, with the NDK's toolchain.
		common="-fomit-frame-pointer -ffast-math -fno-common -ftree-vectorize"
		build=$SRC/build-android-$abi
		rm -rf "$build"
		cmake -S "$SRC" -B "$build" -DCMAKE_BUILD_TYPE=Release \
			-DCMAKE_POLICY_VERSION_MINIMUM=3.5 \
			-DLIBMGBA_ONLY=ON -DBUILD_LIBRETRO=ON -DLIBRETRO_STATIC=OFF -DNETPLAY_DUAL_INSTANCE=ON \
			-DCMAKE_TOOLCHAIN_FILE="$ANDROID_NDK_HOME/build/cmake/android.toolchain.cmake" \
			-DANDROID_ABI="$abi" -DANDROID_PLATFORM=android-28 \
			-DCMAKE_C_FLAGS="$common" -DCMAKE_CXX_FLAGS="$common" >/dev/null
		cmake --build "$build" --target mgba_libretro -- -j"$(nproc)" >/dev/null
		cp "$build/mgba_libretro.so" "$ROOT/dist/cores-android/$abi/${OUT}_libretro_android.so"
		;;
	*)
		# Contraction rounds differently from the handhelds' builds (build-compat.sh),
		# and Supafaust's sources still use `register`.
		"$ANDROID_NDK_HOME/ndk-build" -C "$SRC/jni" -j"$(nproc)" \
			APP_ABI="$abi" APP_PLATFORM=android-28 \
			APP_CFLAGS=-ffp-contract=off APP_CPPFLAGS="-ffp-contract=off -Wno-register" ${NDK_ARGS:-}
		cp "$SRC/libs/$abi/libretro.so" "$ROOT/dist/cores-android/$abi/${OUT}_libretro_android.so"
		;;
	esac
done
ls -la "$ROOT"/dist/cores-android/*/"${OUT}_libretro_android.so"
