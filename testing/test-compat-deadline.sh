#!/bin/sh
set -eu
cd "$(dirname "$0")/.."
out=$(mktemp -d)
trap 'rm -rf "$out"' EXIT HUP INT TERM
${CC:-cc} -Wall -Wextra -std=gnu99 -ffunction-sections -fdata-sections -I shim \
 testing/test-compat-deadline.c -Wl,--gc-sections -ldl -o "$out/deadline"
"$out/deadline"
