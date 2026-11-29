#!/bin/sh
set -eu
cd "$(dirname "$0")/.."
out=$(mktemp -d)
trap 'rm -rf "$out"' EXIT HUP INT TERM
${CC:-cc} -Wall -Wextra -std=gnu99 -ffunction-sections -fdata-sections -I app -I shim \
 testing/test-announce-features.c app/engines.c app/cableproto.c -Wl,--gc-sections -ldl -o "$out/announce" 2>/dev/null
"$out/announce" 2>"$out/log" || { cat "$out/log"; exit 1; }
