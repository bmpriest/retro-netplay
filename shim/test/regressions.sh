#!/bin/sh
set -eu
cd "$(dirname "$0")"
out=$(mktemp -d)
trap 'rm -rf "$out"' EXIT HUP INT TERM
${CC:-cc} -Wall -Wextra -std=gnu99 netlink_regression.c ../sha256.c -pthread -lz -o "$out/netlink"
"$out/netlink" queue
"$out/netlink" vectors
"$out/netlink" repeat-policy
"$out/netlink" retry
