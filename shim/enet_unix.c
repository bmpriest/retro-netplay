/*
 * ENet's unix.c, with its datagram send and receive renamed so inet.c can put
 * its own around them: every ENet datagram is sealed by the encrypted pipe on
 * the way out and opened on the way in, ENet's header included. The rest of
 * ENet calls enet_socket_send/receive and gets inet.c's.
 *
 * unix.c only defaults its feature macros on Apple, so Linux's are set here
 * (the same set the DS radio's build passes).
 */
#define HAS_FCNTL 1
#define HAS_POLL 1
#define HAS_GETADDRINFO 1
#define HAS_GETNAMEINFO 1
#define HAS_GETHOSTBYNAME_R 1
#define HAS_GETHOSTBYADDR_R 1
#define HAS_INET_PTON 1
#define HAS_INET_NTOP 1
#define HAS_MSGHDR_FLAGS 1
#define HAS_SOCKLEN_T 1
#define enet_socket_send    enet_socket_send_plain
#define enet_socket_receive enet_socket_receive_plain
#include "vendor/enet/unix.c"
