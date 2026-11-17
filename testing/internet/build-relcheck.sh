#!/bin/sh
# Build shim/test/relcheck: native by default, or for the device inside the
# NextUI toolchain container:
#   make -C ../build-platforms build PLATFORM=tg5040 PROJECT="$PWD" \
#     CMD='sh testing/internet/build-relcheck.sh aarch64-nextui-linux-gnu-gcc -mcpu=cortex-a53'
# ENet (the DS radio's vendored 1.3.18) is built unmodified; its unix.c gets
# enet_socket_send/receive renamed to *_plain so relcheck can seal and open
# every datagram around them.
set -e
cd "$(dirname "$0")/../.."
CC=${1:-cc}
[ $# -gt 0 ] && shift
ARCH="$*"
E=cores/drastic-wifi/src/radio/enet
DEFS="-DHAS_FCNTL=1 -DHAS_POLL=1 -DHAS_GETADDRINFO=1 -DHAS_GETNAMEINFO=1 -DHAS_GETHOSTBYNAME_R=1
      -DHAS_GETHOSTBYADDR_R=1 -DHAS_INET_PTON=1 -DHAS_INET_NTOP=1 -DHAS_MSGHDR_FLAGS=1 -DHAS_SOCKLEN_T=1"
OUT=shim/test/relcheck
[ "$CC" = cc ] || OUT=shim/test/relcheck-aarch64
rm -f "$OUT"
TMP=$(mktemp -d)
$CC -O2 $ARCH -c $DEFS -I$E/include -Denet_socket_send=enet_socket_send_plain \
	-Denet_socket_receive=enet_socket_receive_plain -o "$TMP/enet_unix.o" $E/unix.c
$CC -O2 $ARCH -std=gnu99 -Wall $DEFS -I$E/include -o "$OUT" shim/test/relcheck.c shim/pipe.c \
	shim/vendor/monocypher/monocypher.c shim/vendor/kcp/ikcp.c \
	$E/callbacks.c $E/compress.c $E/host.c $E/list.c $E/packet.c $E/peer.c $E/protocol.c "$TMP/enet_unix.o" 2>&1 |
	grep -v 'protocol.c\|sendAttempts\|\^~\|^ *[0-9]* |' || true
rm -rf "$TMP"
[ -x "$OUT" ] || { echo "build failed" >&2; exit 1; }
echo "built $OUT"
