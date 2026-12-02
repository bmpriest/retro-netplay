/*
 * sessionlink - the connections between the devices for the whole of an
 * armed session (docs/analysis/session-link.md): who the other players are,
 * whether they are still there, game invitations and their answers, and the
 * end of the session. A guest holds one link, to its host; the host one per
 * guest (up to SL_MAX_LINKS: four players).
 *
 * Carriers: on LAN, ad hoc and the USB cable, plain TCP to SL_LAN_PORT (any
 * number of guests; a host also keeps plain ENet, inet_plain=1, on the same
 * port number for a guest from before TCP, and a guest falls back to it
 * against such a host); over the internet, ENet over the sealed pipe
 * (shim/inet.c, one guest). The daemon that holds the links - the host's
 * broker, the guest's agent - hands each connected stream to SL_attach.
 * Other processes on the device reach the daemon through SL_request (an
 * abstract unix datagram socket named from the state directory).
 *
 * Messages are lines, fields separated by tabs:
 *   HELLO  <version> <host|guest> <nickname>
 *   INVITE <nonce> <system> <rom under Roms/> <core> <nickname>
 *   GOT    <nonce>
 *   RESULT <nonce> accepted|declined|missing|busy [<nickname>]
 *                                who answered: a host passing on a guest's
 *                                answer names that guest (older builds send
 *                                three fields, and the sender answered)
 *   PLAYERS <your seat> <seat:state:nick>...
 *                                (host) every player, p1 the host, and the
 *                                receiving guest's own seat; sent whenever
 *                                it changes (older guests ignore it)
 *   CHANGED                      (host) the session's decisions changed
 *                                (an option in View Cores): sync again
 *   END                          (host) the session is over
 *   ENDED                        (guest) heard
 *   LEFT                         (guest) it ended its own session
 *
 * Local requests (SL_request) and their answers:
 *   INVITE <system> <rom> <core>  -> GOT <nonce> | TIMEOUT | NOLINK
 *                                    (to every peer; a host also passes a
 *                                    guest's invitation on to its other
 *                                    guests, and their answers back)
 *   RESULT <nonce> <result>       -> OK | NOLINK
 *   END                           -> ENDED | TIMEOUT | NOLINK   (host; ENDED once
 *                                    every linked guest acknowledged)
 *   LEAVE                         -> OK | NOLINK                (guest: sends LEFT)
 *   CHANGED                       -> OK | NOLINK                (host: tell the
 *                                    guests to sync again)
 *   SEAT <a> <b>                  -> OK | BAD                   (host: swap the
 *                                    guests in seats a and b, 2-4)
 *   STATUS                        -> the status file's text
 *
 * Files the daemon writes in the state directory, for the app and the shim:
 *   link.status     link=waiting|connected|lost|left, peer_nick, route=lan|direct|
 *                   relay, rtt_ms - the peer (a host's first linked guest);
 *                   on a host also guest_count and guest_N_nick/_link/_route/
 *                   _rtt_ms for every guest - rewritten every second;
 *                   on both, players=, you= (this device's seat) and
 *                   player_N_nick/_state (host, connected, lost, left) for
 *                   seats 1-4, p1 the host and guests in the order they
 *                   joined unless the host reseated them; on the host also
 *                   player_N_ip (TCP guests), which the shim seats by
 *   invite-result   the answers to this device's last invitation: the latest
 *                   as nonce, result, nick, time (unix seconds), and all of
 *                   them as answers=Nick:result,...
 */
#ifndef NETPLAY_SESSIONLINK_H
#define NETPLAY_SESSIONLINK_H

#include <stdbool.h>
#include <stddef.h>
#include <sys/socket.h>
#include <sys/un.h>

#define SL_VERSION     1
#define SL_MAX_LINKS   3               /* a host's guests: four players */
#define SL_LAN_PORT    55442           /* TCP and UDP (plain ENet): the link on a LAN */
#define SL_LINK_MAGIC  "NETPLAY-LINK 1\n"   /* first bytes of a link (vs an arming exchange) */

typedef struct {
	/* An invitation from the peer. Called on the daemon's thread; start the
	 * prompt detached and return. The answer goes back with
	 * SL_request("RESULT\t<nonce>\t<result>"). */
	void (*invite)(const char* nonce, const char* system, const char* rom,
	               const char* core, const char* nick);
	/* The host ended the session (guest only). Called on the daemon's thread. */
	void (*end)(void);
	/* Guest: the host changed the session (CHANGED, or the number of players
	 * in PLAYERS): sync again. Called on the daemon's thread; start the sync
	 * detached and return. */
	void (*changed)(void);
} SL_Handlers;

/* Start the daemon's side: the local socket and the thread that serves it
 * and the link. host: this device hosts the session. */
bool SL_start(const char* state_dir, bool host, const char* nick, const SL_Handlers* handlers);
void SL_stop(void);

/* A connected stream (from Inet_connect): the link until it drops or
 * SL_stop. Blocks; the stream is closed when it returns, and the caller
 * then calls Inet_disconnect. */
void SL_attach(int fd);

/* True while the session link stream is attached and up. */
bool SL_isConnected(void);

/* Guest: announce a link on a freshly connected stream. Host: true when the
 * stream is a link (its magic is consumed), false for an arming exchange
 * (nothing consumed). */
bool SL_sayLink(int fd);
bool SL_isLink(int fd, int timeout_ms);

/* The local socket's address for a state directory (linkreq.c). */
void SL_socketName(const char* state_dir, struct sockaddr_un* addr, socklen_t* len);

/* From any process (linkreq.c): ask this device's daemon. False when no daemon answers
 * in timeout_ms; otherwise reply holds its answer. */
bool SL_request(const char* state_dir, const char* request, char* reply, size_t reply_len, int timeout_ms);

#endif
