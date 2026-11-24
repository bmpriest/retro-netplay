#!/bin/sh
set -eu
cd "$(dirname "$0")"
out=$(mktemp -d)
trap 'rm -rf "$out"' EXIT HUP INT TERM
# netlink.c reaches the internet transport (inet.c) too.
E=../vendor/enet
${CC:-cc} -Wall -Wextra -std=gnu99 -I.. -I../include -I$E/include netlink_regression.c ../sha256.c \
	../inet.c ../turn.c ../pipe.c ../enet_unix.c ../vendor/monocypher/monocypher.c $E/callbacks.c $E/compress.c \
	$E/host.c $E/list.c $E/packet.c $E/peer.c $E/protocol.c -pthread -lz -ldl -o "$out/netlink"
"$out/netlink" queue
"$out/netlink" vectors
"$out/netlink" repeat-policy
"$out/netlink" retry
