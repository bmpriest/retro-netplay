#!/bin/sh
# A session that grows to 3-4 players: testing/test-multi-guest.c.
set -eu
cd "$(dirname "$0")/.."
out=$(mktemp -d)
trap 'rm -rf "$out"' EXIT HUP INT TERM
${CC:-cc} -Wall -Wextra -std=gnu99 -ffunction-sections -fdata-sections -I app -I shim \
 testing/test-multi-guest.c app/engines.c app/linkreq.c -Wl,--gc-sections -ldl -o "$out/multi" 2>"$out/build" ||
	{ cat "$out/build"; exit 1; }
"$out/multi" 2>"$out/log" || { cat "$out/log"; exit 1; }
