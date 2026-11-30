/*
 * sessionlink - one connection between the two devices for the whole of an
 * armed session (docs/analysis/session-link.md): who the other player is,
 * whether they are still there, game invitations and their answers, and the
 * end of the session.
 *
 * The carrier is shim/inet.c: ENet over the sealed pipe for an internet
 * session, plain ENet (inet_plain=1) on LAN, ad hoc and the USB cable. The
 * daemon that holds it - the host's broker, the guest's agent - connects with
 * Inet_connect and hands the stream to SL_attach. Other processes on the
 * device reach the daemon through SL_request (an abstract unix datagram
 * socket named from the state directory).
 *
 * Messages are lines, fields separated by tabs:
 *   HELLO  <version> <host|guest> <nickname>
 *   INVITE <nonce> <system> <rom under Roms/> <core> <nickname>
 *   GOT    <nonce>
 *   RESULT <nonce> accepted|declined|missing|busy
 *   END                          (host) the session is over
 *   ENDED                        (guest) heard
 *   LEFT                         (guest) it ended its own session
 *
 * Local requests (SL_request) and their answers:
 *   INVITE <system> <rom> <core>  -> GOT <nonce> | TIMEOUT | NOLINK
 *   RESULT <nonce> <result>       -> OK | NOLINK
 *   END                           -> ENDED | TIMEOUT | NOLINK   (host)
 *   LEAVE                         -> OK | NOLINK                (guest: sends LEFT)
 *   STATUS                        -> the status file's text
 *
 * Files the daemon writes in the state directory, for the app and the shim:
 *   link.status     link=waiting|connected|lost|left, peer_nick, route=lan|direct|
 *                   relay, rtt_ms - rewritten every second
 *   invite-result   the answer to this device's last invitation: nonce,
 *                   result, nick, time (unix seconds)
 */
#ifndef NETPLAY_SESSIONLINK_H
#define NETPLAY_SESSIONLINK_H

#include <stdbool.h>
#include <stddef.h>
#include <sys/socket.h>
#include <sys/un.h>

#define SL_VERSION     1
#define SL_LAN_PORT    55442           /* UDP: the plain link on a LAN */
#define SL_LINK_MAGIC  "NETPLAY-LINK 1\n"   /* first bytes of a link (vs an arming exchange) */

typedef struct {
	/* An invitation from the peer. Called on the daemon's thread; start the
	 * prompt detached and return. The answer goes back with
	 * SL_request("RESULT\t<nonce>\t<result>"). */
	void (*invite)(const char* nonce, const char* system, const char* rom,
	               const char* core, const char* nick);
	/* The host ended the session (guest only). Called on the daemon's thread. */
	void (*end)(void);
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
