Vendored from https://github.com/lsalzman/enet -- ENet v1.3.18, commit
2662c0de09e36f2a2030ccc2c528a3e4c9e8138a: the same unmodified copy as
cores/drastic-wifi/src/radio/enet (only the Unix sources; no win32.c, docs
or build files). MIT licensed (see LICENSE).

The shim's internet transport (../../inet.c) carries netlink's stream over
it. unix.c is not compiled directly: ../../enet_unix.c includes it with
enet_socket_send/receive renamed, so inet.c can seal and open every datagram
through the encrypted pipe around them. Do not hand-edit; re-copy from a
newer upstream tag and update the commit recorded above.
