/*
 * inet - netlink's transport for internet sessions (transport=enet).
 *
 * netlink keeps its protocol: Inet_connect() hands it a stream socket that
 * behaves like the TCP connection it uses on a LAN, and a bridge thread
 * carries that stream over ENet's reliable channel. Inputs and hashes keep
 * their own path: netlink's redundant datagrams go through Inet_sendDatagram()
 * and arrive through the on_datagram callback, outside ENet, so a state
 * transfer never queues ahead of them. Everything - ENet's datagrams, netlink's
 * datagrams - crosses one UDP socket sealed by the encrypted pipe (pipe.h),
 * keyed from the session's passkey, so a NAT mapping punched for it serves the
 * whole session.
 *
 * Session lines (read through Inet_configure):
 *   transport=enet       use this; anything else leaves netlink on TCP
 *   inet_passkey=XXXXXXXX  8 of UDLRABXY (required)
 *   inet_room=NNNN       part of the session id both sides must agree
 *   inet_rendezvous=HOST:PORT  find the peer through tools/rendezvous: offer
 *                        this device's candidates (STUN mapping, interface
 *                        addresses), get the peer's, punch to all of them
 *   inet_purpose=WORD    which pairing of the room ("game", the default, or
 *                        "broker" for the app's arming exchange)
 *   inet_token=HEX       lets a host take its own room back (default: random)
 *   inet_peer=A.B.C.D:P  or a fixed peer address (a host with one knocks on
 *                        it so its NAT lets the guest in)
 *   inet_peer_file=PATH  or wait for "A.B.C.D P" to appear there (tests)
 *   inet_stun=HOST:PORT  ask a STUN server what this socket looks like from
 *                        the internet ("inet: stun mapped A P")
 *   inet_port=P          local port (default: netlink's port for a host, any
 *                        for a guest)
 *   inet_plain=1         a LAN session link (app/sessionlink.c): ENet as it
 *                        is, no rendezvous and no pipe; the host waits for a
 *                        caller, the guest calls inet_peer. No passkey needed.
 */
#ifndef NETPLAY_INET_H
#define NETPLAY_INET_H

#include <stdbool.h>
#include <stddef.h>
#include <stdint.h>

/* One session line; true if it was ours. */
bool Inet_configure(const char* key, const char* value);

/* transport=enet was asked for and the settings it needs are present.
 * Logs what is missing. */
bool Inet_enabled(void);

/* Pair with the peer and connect. Blocks up to ~30 s, returning early when
 * *running goes false. Returns the stream end for netlink, or -1. */
/* Whether a host is waiting in the configured room (Inet_configure): 1 yes,
 * 0 no such room, -1 unknown (unreachable, or a server without CHECK). */
int Inet_roomCheck(void);

int Inet_connect(bool host, uint16_t default_port,
                 void (*on_datagram)(const uint8_t* data, size_t len),
                 volatile bool* running);

/* How the bridge schedules a stream it can read as frames: a 5-byte header
 * {cmd, size (16 bits, network order), client id} and size bytes. Bulk frames
 * (state transfers) are held and fed to ENet only as fast as it sends them;
 * urgent ones go out at once, ahead of any held bulk; in-order ones keep
 * their place behind it. Set before Inet_connect; without it (the app's
 * arming exchange) the stream passes through as it comes. */
enum { INET_IN_ORDER = 0, INET_BULK, INET_URGENT };
void Inet_streamClasses(const uint8_t classes[256]);

/* Seal and send one of netlink's datagrams to the connected peer. */
bool Inet_sendDatagram(const void* data, size_t len);

/* After netlink drops the connection: stop the bridge and forget the
 * session keys. The socket (and its NAT mapping) stays for the next
 * Inet_connect. */
void Inet_disconnect(void);

/* The connected link's round trip (ENet's mean) and its route: "lan" (plain
 * mode), "direct", or "relay". False with no peer connected. */
bool Inet_linkInfo(unsigned* rtt_ms, const char** route);

/* Why the last Inet_connect failed, for the player ("passkey refused", "no
 * host is waiting in that room", ...); empty when it did not say. */
const char* Inet_lastError(void);

/* At NetLink_stop: everything, socket included. */
void Inet_shutdown(void);

#endif
