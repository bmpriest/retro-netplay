#!/bin/sh
# The TURN client against a scripted server (turn_test.c): the challenge, and
# which answers to a signed request it takes - only those carrying the
# login's MESSAGE-INTEGRITY - under AddressSanitizer.
set -u
cd "$(dirname "$0")"
OUT=$(mktemp -d)
trap 'rm -rf "$OUT"' EXIT
echo "== TURN answers must carry the login's MESSAGE-INTEGRITY"
${CC:-cc} -g -O1 -std=gnu99 -I.. -fsanitize=address,undefined -fno-sanitize-recover=undefined \
	-o "$OUT/turn_test" turn_test.c ../pipe.c ../vendor/monocypher/monocypher.c || { echo "  FAIL build"; exit 1; }
"$OUT/turn_test"
