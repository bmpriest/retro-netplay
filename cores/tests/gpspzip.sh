#!/bin/sh
# gpSP Plus's dual cable with the other console's game only in a zip.
#
#   cores/tests/gpspzip.sh [GPSP_PLUS_SRC]
#
# Two real gpSP Plus builds (host, unix) through the shim, each playing its
# own game from a folder of its own, like a frontend's unzipped copy. The
# other game is only in a zip in the library the shim names in
# GPSP_DUAL_ROM_DIRS. Both must find it there, run both GBAs ("both GBAs
# connected"), remember the zip entry in their index, and leave no unzipped
# copy behind. Without the library they fall back to the real time cable.
# The ROMs are made here: a header and an endless loop, no game.

set -eu
cd "$(dirname "$0")/../.."
ROOT=$PWD
SRC=${1:-$ROOT/.cache/cores/gpsp-plus}
OUT=$(mktemp -d)
PORT=${PORT:-$((43000 + ($$ % 17000)))}
fail=0
cleanup() {
	if [ -n "${KEEP_TEST_OUTPUT:-}" ]; then echo "test logs kept at $OUT"; else rm -rf "$OUT"; fi
}
trap cleanup EXIT
expect() {
	if grep -q "$2" "$1"; then echo "  ok   $3"; else echo "  MISS $3"; fail=1; fi
}

[ -f "$SRC/dual.c" ] || { echo "no gpSP Plus source at $SRC (make cores-gpsp-plus fetches it)"; exit 1; }
echo "== building gpSP Plus (unix, zip search on)"
mkdir -p "$OUT/src"
(cd "$SRC" && git ls-files -z | xargs -0 -I{} cp --parents {} "$OUT/src/" && cp dual.c Makefile "$OUT/src/")
make -C "$OUT/src" -j"${JOBS:-8}" platform=unix DUAL_ZIP=1 > "$OUT/build.log" 2>&1 \
	|| { tail -20 "$OUT/build.log"; exit 1; }
cp "$OUT/src/gpsp_libretro.so" "$OUT/gpsp_plus_libretro.so"
make -C shim native > /dev/null
cc shim/test/harness.c -o "$OUT/harness" -Ishim/include -O0 -std=gnu99 -ldl
SHIM=$ROOT/bin/native/netplay_shim.so

python3 - "$OUT" <<'EOF'
import os, struct, sys, zipfile
out = sys.argv[1]
def rom(code, mark):
    # 4 MB of "b .": a ROM of 1 MB or less runs in gpSP's mini mode.
    b = bytearray(struct.pack('<I', 0xEAFFFFFE) * (1 << 20))
    b[0xA0:0xAC] = b'ZIP TEST'.ljust(12, b'\0')
    b[0xAC:0xB0] = code
    b[0xB0:0xB2] = b'01'
    b[0xB2] = 0x96
    b[0xBC] = 0
    b[0xBD] = (-(sum(b[0xA0:0xBD]) + 0x19)) & 0xFF
    b[0x1000:0x1000 + len(mark)] = mark
    return bytes(b)
a, b = rom(b'ZIPA', b'console A'), rom(b'ZIPB', b'console B')
for d, name, data in (('play-h', 'Game A.gba', a), ('play-c', 'Game B.gba', b)):
    os.makedirs(os.path.join(out, d), exist_ok=True)
    open(os.path.join(out, d, name), 'wb').write(data)
lib = os.path.join(out, 'sd', 'Roms', 'Game Boy Advance (GBA)')
os.makedirs(lib)
for name, data in (('Game A', a), ('Game B', b)):
    with zipfile.ZipFile(os.path.join(lib, name + ' (USA).zip'), 'w', zipfile.ZIP_DEFLATED) as z:
        z.writestr(name + '.gba', data)
os.makedirs(os.path.join(out, 'empty', 'Roms'))
EOF

# run <name> <port> <sdcard>: host plays Game A, client Game B.
run() {
	for side in h c; do
		mkdir -p "$OUT/$1-sys-$side" "$OUT/$1-tmp-$side"
	done
	printf 'role=host\nport=%s\nmode=link\nengine.GBA=gpsp-plus\noption.gba_link_port=cable\n' "$2" > "$OUT/$1-h.session"
	printf 'role=client\nport=%s\npeer=127.0.0.1\nmode=link\nengine.GBA=gpsp-plus\noption.gba_link_port=cable\n' "$2" > "$OUT/$1-c.session"
	SDCARD_PATH="$3" HARNESS_SYSTEM_DIR="$OUT/$1-sys-h" TMPDIR="$OUT/$1-tmp-h" \
		HARNESS_ROM="$OUT/play-h/Game A.gba" NETPLAY_REAL_CORE="$OUT/gpsp_plus_libretro.so" \
		NETPLAY_SESSION="$OUT/$1-h.session" timeout 60 "$OUT/harness" "$SHIM" 900 16 > "$OUT/$1-h.log" 2>&1 &
	hp=$!
	sleep 0.5
	SDCARD_PATH="$3" HARNESS_SYSTEM_DIR="$OUT/$1-sys-c" TMPDIR="$OUT/$1-tmp-c" \
		HARNESS_ROM="$OUT/play-c/Game B.gba" NETPLAY_REAL_CORE="$OUT/gpsp_plus_libretro.so" \
		NETPLAY_SESSION="$OUT/$1-c.session" timeout 60 "$OUT/harness" "$SHIM" 900 16 > "$OUT/$1-c.log" 2>&1 &
	cp=$!
	wait "$hp" || true
	wait "$cp" || true
}

echo
echo "== the other game only in a zip in the library"
run zip "$PORT" "$OUT/sd"
expect "$OUT/zip-h.log" "gpsp_serial=mul_cable" "host on gpSP Plus's cable"
expect "$OUT/zip-h.log" "both GBAs connected" "host runs both GBAs"
expect "$OUT/zip-c.log" "both GBAs connected" "client runs both GBAs"
expect "$OUT/zip-sys-h/gpsp_plus_roms.txt" "Game B (USA).zip#Game B.gba" "host remembers the zip entry"
expect "$OUT/zip-sys-c/gpsp_plus_roms.txt" "Game A (USA).zip#Game A.gba" "client remembers the zip entry"
left=$(find "$OUT/zip-tmp-h" "$OUT/zip-tmp-c" -name 'gpsp-dual-*' | wc -l)
[ "$left" = 0 ] && echo "  ok   no unzipped copy left behind" || { echo "  MISS $left unzipped copies left"; fail=1; }

echo
echo "== again: straight from the index"
mkdir -p "$OUT/idx-sys-h" "$OUT/idx-sys-c"
cp "$OUT/zip-sys-h/gpsp_plus_roms.txt" "$OUT/idx-sys-h/"
cp "$OUT/zip-sys-c/gpsp_plus_roms.txt" "$OUT/idx-sys-c/"
# No folders to search this time: only the index can find the games.
GPSP_DUAL_ROM_DIRS=/nonexistent run idx "$((PORT + 1))" "$OUT/empty"
expect "$OUT/idx-h.log" "both GBAs connected" "host found the game from its index"
expect "$OUT/idx-c.log" "both GBAs connected" "client found the game from its index"

echo
echo "== no library: the real time cable"
run none "$((PORT + 2))" "$OUT/empty"
expect "$OUT/none-h.log" "does not have the other game" "without the zip, the real time cable"

echo
if [ "$fail" -eq 0 ]; then echo "PASS"; else
	echo "FAIL"
	for f in zip-h zip-c; do echo "--- $f ---"; grep -E "core message|netplay-shim\] (GBA|gpSP)" "$OUT/$f.log" | tail -8; done
fi
exit $fail
