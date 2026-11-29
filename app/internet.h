/*
 * internet - the app's half of internet play (docs/analysis/internet-play.md).
 *
 * Arming over the internet runs the same core manifest exchange as on a LAN
 * (netsetup.c's NS_compatServeFd/NS_compatSyncFd), carried over the encrypted
 * path that shim/inet.c sets up: rendezvous, hole punch, the passkey's key
 * exchange, ENet. The game itself pairs again on its own socket later, under
 * the same room with purpose "game".
 */
#ifndef NETPLAY_INTERNET_H
#define NETPLAY_INTERNET_H

#include <stdbool.h>

#define NI_BROKER_PORT 55439   /* UDP: the broker's encrypted endpoint */

/* Guest: reach the host's broker through the rendezvous server and agree the
 * session's cores. Returns NS_compatSync's result: fallbacks selected, or -1
 * with err set. */
/* Whether a host waits in that room, before a join (Inet_roomCheck): 1 yes,
 * 0 no, -1 unknown - join as before. */
int NI_roomCheck(const char* room);
int NI_joinSync(const char* room, const char* passkey, char* err, int errlen);

/* Broker: serve internet guests one at a time on a thread until stopped. */
bool NI_serveStart(const char* room, const char* passkey);
void NI_serveStop(void);

/* The session link's connection (sessionlink.h; SL_start first). Host on a
 * LAN: wait for the guest's agent. Guest: call the host - host_ip on a LAN,
 * or room and passkey over the internet. An internet host's link is served
 * by NI_serveStart's loop instead. */
bool NI_linkStart(bool host, const char* host_ip, const char* room, const char* passkey);
void NI_linkStop(void);

/* True once after the broker's room locked (too many wrong passkeys). */
bool NI_roomClosed(void);

/* A room and passkey for a new host, made on the device. */
bool NI_generate(char room[5], char passkey[9]);

#endif
