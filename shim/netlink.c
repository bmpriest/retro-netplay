#include "build_stamp.h"   /* netplay-build:<commit>, for the release check */
#include "netlink.h"
#include "netplay_features.h"

#include <limits.h>
#include <arpa/inet.h>
#include <errno.h>
#include <fcntl.h>
#include <netinet/in.h>
#include <netinet/tcp.h>
#include <poll.h>
#include <pthread.h>
#include <stdarg.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <sys/socket.h>
#include <sys/time.h>
#include <sys/uio.h>
#include <time.h>
#include <unistd.h>
#include <zlib.h>

#include "inet.h"
#include "sha256.h"

#define NETLINK_MAGIC    0x4E504C4BU /* 'NPLK' */
/* 10: CMD_STATE carries a transfer kind and completed transfers are queued
 *     rather than overwritten; CMD_SESSION_IDENTITY carries rom_size;
 *     CMD_LINK_VERDICT added.
 * 11: CMD_RTT_PROBE/CMD_RTT_ECHO added; input delay is negotiated from the
 *     measured round trip above the session's transport-specific floor.
 * 14: large CMD_STATE transfers may be deflated (STATE_DEFLATED in the kind).
 * 15: an authoritative state may cross as a delta against block hashes of the
 *     receiver's own state (STATE_KIND_BASIS, STATE_DELTA, CMD_STATE_NACK).
 * 16: CMD_SESSION_OPTIONS: the host's values for the core options that change
 *     emulated state, first thing on each connection.
 * 17: hybrid transport (R1): CMD_INPUT and CMD_HASH move to UDP with
 *     preemptive redundancy, advertised by CMD_UDP_ENDPOINT; everything
 *     else stays on TCP.
 * 18: CMD_INPUT_REQUEST: ask the peer, over TCP, to resend one input
 *     whose redundant UDP copies were all lost.
 *
 * v1.1.0 speaks 18. Since then nothing raises it: what a newer build adds is
 * a feature (netplay_features.h), offered by CMD_FEATURES and used only when
 * both sides have it, so a newer build still plays a v1.1.0 one. */
#define NETLINK_PROTOCOL 18

#define QUEUE_SIZE    512
/* Inputs are indexed by frame; the ring only has to outlast the input delay
 * plus any burst of catch-up packets. */
#define INPUT_RING    256
#define HASH_RING       8
#define STATE_CHUNK   1024
/* {total, offset, kind} ahead of every chunk's bytes. */
#define STATE_HEADER    12
/* A deflated transfer: the kind carries this bit and the payload is the
 * inflated length (network order) followed by the zlib stream. A PlayStation
 * state is 4.4MB, mostly empty RAM and VRAM, and took ~9s to cross WiFi raw;
 * small states are sent as they are. */
#define STATE_DEFLATED  0x80000000u
#define STATE_DEFLATE_MIN (64u * 1024u)
/* A delta transfer: the receiver first sends a 64-bit hash of each
 * DELTA_BLOCK-byte block of its own current state (a STATE_KIND_BASIS
 * transfer); the sender then ships only the blocks that differ, with a SHA-256
 * of the whole result. The receiver rebuilds the sender's exact bytes from its
 * own copy and checks them; any doubt costs a CMD_STATE_NACK and a full resend,
 * never a wrong state. Two devices that booted the same game with the same
 * saves send almost nothing; differing saves cost about the save. */
#define STATE_DELTA     0x40000000u
#define STATE_FLAGS     (STATE_DEFLATED | STATE_DELTA)
#define STATE_KIND_BASIS 0x7FFFu   /* internal kind; never queued for the caller */
#define DELTA_BLOCK     4096u
/* {basis id, total, block size, count} ahead of the hashes, and
 * {basis id, total, block size, sha256[32], count} ahead of the blocks. */
#define BASIS_HEADER    16
#define DELTA_HEADER    (16 + 32)
/* Completed state transfers waiting for the emulator thread. One transfer is
 * reassembled at a time, but a finished one is queued rather than overwritten:
 * the instanced-link bootstrap sends two payloads back to back (peer save
 * memory, then the paired checkpoint) while the consumer reads at most one per
 * frontend frame. Four is far more than any exchange needs and bounds the
 * memory a peer can pin here. */
#define STATE_QUEUE     4
/* Stop reading the socket above this; TCP holds the rest for us. */
#define QUEUE_HIGH_WATER (QUEUE_SIZE - 64)
#define HEARTBEAT_MS  1000
#define TIMEOUT_MS    5000
#define ACCEPT_POLL_MS 100
/* Long enough for a peer that is present, short enough that shutdown does not
 * wait on a peer that is not. */
#define CONNECT_TIMEOUT_MS 2000
/* Long enough to sleep properly, short enough to keep the heartbeat on time. */
#define POLL_WAIT_MS   200
/* Long enough not to trip on a frame hitch, short enough that a menu does not
 * overrun the peer's queue first. A frame is ~16ms. */
#define STALL_MS       250

/* Hybrid transport (docs/analysis/net-traffic-analysis.md R1). Only traffic
 * whose value expires moves to UDP: CMD_INPUT and CMD_HASH. Every datagram
 * carries the newest UDP_REDUNDANCY entries ({frame, value} pairs, newest
 * first), so one lost datagram is covered by the next, ~17 ms later, with
 * no retransmit. CMD_STATE, CMD_DATA, CMD_PAUSE/CMD_RESUME and CMD_HELLO
 * stay on TCP: they need reliable, ordered, exactly-once delivery, and TCP
 * flow control is the backpressure the worker relies on below. */
#define UDP_MAGIC      0x4E505544u /* 'NPUD' */
#define UDP_REDUNDANCY 3
/* Internet sessions (transport=enet) carry 8: cellular loss comes in bursts
 * longer than 3 frames, and every input a burst kills outright costs a
 * request and a stall (2026-11-17: 295 requests in one River City Ransom
 * session over cellular). Receivers accept up to the maximum from anyone;
 * LAN senders still send 3. */
#define INET_REDUNDANCY    8
#define UDP_REDUNDANCY_MAX 8
/* {magic, token, cmd, count, client_id} then count x {frame, value}. */
#define UDP_HEADER     12
/* Input entries are 12 bytes with NPF_ANALOG ({frame, buttons, analog}). */
#define UDP_MAX_PACKET (UDP_HEADER + UDP_REDUNDANCY_MAX * 12)
/* Internet sessions ask for a lost input by datagram as well as over the
 * stream, again every INPUT_REQUEST_REPEAT_MS until it arrives, and are
 * answered by datagram: the stream's retransmission backs off far longer
 * than one frame can wait. */
#define INPUT_REQUEST_REPEAT_MS 100
/* Frames answered per request (the stream answer has always sent 32). */
#define INPUT_RESEND_WINDOW 32

enum {
	CMD_HELLO = 0x00,
	CMD_DATA  = 0x01,
	CMD_PING  = 0x02,
	CMD_PAUSE = 0x03, /* our frontend stalled; hold off */
	CMD_RESUME = 0x04,
	CMD_INPUT  = 0x05, /* {frame, buttons} */
	CMD_STATE  = 0x06, /* {total, offset, kind, bytes} */
	CMD_HASH   = 0x07, /* {frame, hash} */
	CMD_RESYNC_REQUEST = 0x08, /* {mismatched frame} */
	CMD_RESYNC_BEGIN   = 0x09, /* {epoch, resume_frame, kind}; CMD_STATE follows */
	CMD_RESYNC_ACK     = 0x0A, /* {epoch, loaded} */
	CMD_RESYNC_COMMIT  = 0x0B, /* {epoch} */
	CMD_SESSION_IDENTITY = 0x0C, /* {rom sha256, mode, delay, core/state/save identity, wall clock} */
	CMD_CHECKPOINT_ACK = 0x0D, /* {frame, hash, matched} */
	CMD_LINK_VERDICT   = 0x0E, /* {can_pair, reason} - instanced-link agreement */
	CMD_RTT_PROBE      = 0x0F, /* {token} - echoed straight back as CMD_RTT_ECHO */
	CMD_RTT_ECHO       = 0x10, /* {token} */
	CMD_STATE_NACK     = 0x11, /* {kind} - a delta did not rebuild; send it whole */
	CMD_SESSION_OPTIONS = 0x12, /* "key=value\n"... - host-decided core options */
	CMD_UDP_ENDPOINT   = 0x13, /* {udp port, per-connection token} - over TCP */
	CMD_INPUT_REQUEST  = 0x14, /* {frame} - resend this input over TCP */
	/* 0x15 was {epoch, delay}: a delay change carried by a resync. Retired -
	 * the load cost PicoDrive sessions their agreement - for the switch below. */
	CMD_DELAY_SWITCH   = 0x16, /* {frame, delay} - internet: from this frame on,
	                            * this input delay (no resync, no state load) */
	CMD_DELAY_SWITCH_ACK = 0x17, /* {frame, accepted} - the guest's answer */
	CMD_FEATURES       = 0x18, /* {NPF_* bits} - first frame after the hello;
	                            * a peer whose first frame is anything else
	                            * has none (v1.1.0, which ignores this one) */
};

/* Round-trip probes, for sizing input delay from what the link actually does
 * rather than from a compile-time guess.
 *
 * A separate message rather than timing CMD_PING: that heartbeat is only sent
 * when the link is otherwise idle (`ms_since(&nl.last_tx) > HEARTBEAT_MS`), so
 * during a session carrying per-frame input it never fires, and nothing echoes
 * it in any case. Probes are cheap - 5 header bytes and 4 payload, a few times
 * a second - and are what the delay negotiation is derived from. */
#define RTT_PROBE_MS   100
/* A probe still unanswered after this is lost, and the next one goes out. A
 * peer can miss one while it is still connecting (it echoes only once it
 * counts itself connected); without this the prober waited on that echo for
 * the whole connection, and spruce sessions on the Mini Flip and RG35XXH
 * never measured the link, running at the floor (2026-11-18). */
#define RTT_LOST_MS    1500
/* 64 at one probe per 100 ms is ~6 s of history: long enough for an internet
 * session to judge its delay during play, not just at the handshake. */
#define RTT_SAMPLES    64

typedef struct __attribute__((packed)) {
	uint8_t  cmd;
	uint16_t size;      /* network order */
	uint16_t client_id; /* network order */
} NetLinkHeader;

typedef struct __attribute__((packed)) {
	uint32_t magic;
	uint32_t protocol;
} NetLinkHello;

/* Allocated to size: most link packets are a few bytes, a few are 16 KB. */
typedef struct {
	uint8_t* data;
	size_t   len;
} QueuedPacket;

typedef struct {
	uint32_t frame;
	uint32_t value;
	uint32_t analog;   /* inputs with NPF_ANALOG */
	bool     valid;
} TxEntry;

static struct {
	NetLinkRole role;
	uint16_t    port;
	char        peer[64];
	bool        configured;
	bool        hybrid_network;
	/* transport=enet (inet.c): the stream below is a socketpair bridged
	 * over ENet, and the datagrams go through inet instead of udp_fd. */
	bool        inet;
	/* The peer's NPF_* bits, this connection: known at its first frame.
	 * features: the ones both sides have, the only ones either uses. */
	bool        peer_features_known;
	uint32_t    peer_features;
	uint32_t    features;

	int  listen_fd;
	int  fd;
	bool connected;
	bool running;

	/* UDP side of the hybrid transport. udp_fd lives for the whole
	 * NetLink_start; the endpoint and tokens below live for one TCP
	 * connection. The peer learns our port and token from
	 * CMD_UDP_ENDPOINT over TCP, and we learn theirs the same way, so a
	 * datagram is accepted only from the TCP peer's address and port and
	 * only with the token this connection advertised. A stale datagram
	 * from a dead connection therefore cannot collide with a new one. */
	int      udp_fd;
	uint16_t udp_port;       /* our bound port, host order */
	uint32_t my_udp_token;   /* token the peer must present to us */
	uint32_t peer_udp_token; /* token we present to the peer */
	uint16_t peer_udp_port;  /* host order; 0 until CMD_UDP_ENDPOINT */
	uint32_t peer_ip;        /* TCP peer's IPv4, network order */
	TxEntry tx_inputs[UDP_REDUNDANCY_MAX], tx_hashes[UDP_REDUNDANCY_MAX];
	unsigned redundancy;     /* entries per datagram: UDP_REDUNDANCY, INET_REDUNDANCY over inet */
	/* A request for a lost input, repeated until it arrives: over the
	 * stream on LAN, by datagram over inet. */
	uint32_t req_frame;
	bool     req_pending;
	struct timeval req_sent;
	/* Every input we sent, kept so a peer whose redundant copies were
	 * all lost can ask for one again. Frame-indexed like the receive
	 * ring; 256 frames is ~4 s of history at 60 fps. */
	TxEntry tx_sent[INPUT_RING];
	unsigned udp_test_drop; /* NETLINK_TEST_DROP_FIRST_UDP countdown */
	bool     test_no_udp;
	bool     test_drop_first_echo;
	bool     test_drop_first_echo_udp_done;
	bool     test_drop_first_echo_tcp_done;
	long     test_drop_at_ms;
	bool     test_drop_at_done;
	struct timeval test_drop_since;
	long long test_slow_first_rtt_ms;
	bool     test_slow_first_rtt_done;
	bool     test_no_delta;
	bool     test_stale_basis;

	pthread_t       thread;
	pthread_mutex_t lock;
	/* Acquire after lock when both are needed. A repeat releases lock before
	 * writing, but keeps send_lock so framing and fd lifetime stay intact. */
	pthread_mutex_t send_lock;

	QueuedPacket queue[QUEUE_SIZE];
	unsigned     q_head, q_tail;
	unsigned     dropped;
	unsigned     rx_count;

	bool backpressure;

	/* netplay */
	struct {
		uint32_t frame;
		uint32_t buttons;
		uint32_t analog;
		bool     valid;
	} inputs[INPUT_RING];
	/* Highest peer input frame stored on this timeline. */
	uint32_t inputs_newest;
	bool     inputs_any;

	/* In-progress reassembly. */
	uint8_t* state_buf;
	size_t   state_len;
	size_t   state_have;
	uint32_t state_kind;

	/* Completed transfers, oldest first. */
	struct {
		uint8_t* buf;
		size_t   len;
		uint32_t kind;
	}        state_done[STATE_QUEUE];
	unsigned state_done_head, state_done_count;

	struct {
		uint32_t frame;
		uint32_t hash;
	} peer_hashes[HASH_RING];
	unsigned peer_hash_head;
	unsigned peer_hash_count;

	uint32_t resync_request_frame;
	bool     resync_request_ready;
	uint32_t resync_begin_epoch;
	uint32_t resync_begin_frame;
	NetLinkRecoveryKind resync_begin_kind;
	uint32_t resync_begin_arg;
	bool     resync_begin_ready;
	uint32_t resync_ack_epoch;
	bool     resync_ack_loaded;
	bool     resync_ack_ready;
	uint32_t resync_commit_epoch;
	bool     resync_commit_ready;
	uint32_t switch_frame, switch_delay, switch_ack_frame;
	bool     switch_ready, switch_ack_ready, switch_ack_ok;

	/* Recent round trips. Kept as a small ring so the median can describe the
	 * normal link while the maximum sizes the jitter-tolerance window. */
	uint32_t rtt_us[RTT_SAMPLES];
	unsigned rtt_count, rtt_next;
	uint32_t rtt_token;
	struct timeval rtt_sent_at;
	bool     rtt_outstanding;
	bool     rtt_skip_first;  /* first echo of a connection - see the echo handler */
	struct timeval rtt_last_probe;

	struct timeval last_run;      /* last retro_run, per NetLink_markFrame */
	bool           told_peer_paused;
	bool           core_running;
	bool           peer_paused;

	bool connect_event;
	bool disconnect_event;
	uint32_t connection_generation;

	NetLinkSessionIdentity peer_session_identity;
	bool peer_session_identity_ready;
	char   peer_options[NETLINK_MAX_PACKET + 1];
	size_t peer_options_len;
	bool   peer_options_ready;
	char   local_options[NETLINK_MAX_PACKET + 1];
	size_t local_options_len;
	bool   local_options_set;
	uint32_t link_verdict_reason;
	bool link_verdict_can_pair;
	bool link_verdict_ready;
	/* Delta transfers. Ours: the state our hashes described, kept until a
	 * delta against it arrives. The peer's: its block hashes, used once by
	 * the next authoritative send. A full copy of the last delta-sent state
	 * waits for a NACK. All three live until the connection drops, not a
	 * resetSync: the peers notice a new connection at different moments. */
	uint8_t*  basis_buf;
	size_t    basis_len;
	uint32_t  basis_id, basis_seq;
	uint8_t*  peer_basis;      /* the BASIS payload as received */
	size_t    peer_basis_len;
	uint8_t*  basis_rx;        /* its own reassembly, safe from resetSync */
	size_t    basis_rx_len, basis_rx_have;
	uint8_t*  resend_buf;
	size_t    resend_len;
	uint32_t  resend_kind;
	bool      resend_requested;
	uint32_t checkpoint_ack_frame;
	uint32_t checkpoint_ack_hash;
	bool checkpoint_ack_matched;
	bool checkpoint_ack_ready;

	struct timeval last_rx;
	struct timeval last_tx;
} nl;

/* Every line carries milliseconds since the link started. Without it a log
 * shows only ordering, which is not enough to tell a prompt failure from one
 * that happened half a minute in. */
/* In 64 bits, clamped: from a zeroed "never" (the first RTT probe's
 * rtt_last_probe) the seconds are ~1.8e9, and times 1000 overflowed a 32-bit
 * long. On the A30, the Mini Flip and an H700 running 32-bit cores the result
 * was garbage, often negative, so the first probe was never sent and no
 * session measured its link (2026-11-18). */
/* Monotonic clock stored in a timeval so every deadline, heartbeat, stall check
 * and RTT sample is immune to NTP/RTC wall-clock jumps. */
static void nl_now(struct timeval* out) {
	struct timespec ts;
	clock_gettime(CLOCK_MONOTONIC, &ts);
	out->tv_sec = ts.tv_sec;
	out->tv_usec = ts.tv_nsec / 1000;
}

static long ms_since(const struct timeval* then) {
	struct timeval now;
	nl_now(&now);
	long long ms = (long long)(now.tv_sec - then->tv_sec) * 1000LL + (now.tv_usec - then->tv_usec) / 1000;
	return ms > LONG_MAX ? LONG_MAX : ms < LONG_MIN ? LONG_MIN : (long)ms;
}

static struct timeval nl_log_epoch;

static void nl_log(const char* fmt, ...) {
	if (!nl_log_epoch.tv_sec) nl_now(&nl_log_epoch);

	va_list args;
	va_start(args, fmt);
	fprintf(stderr, "[netlink +%ldms] ", ms_since(&nl_log_epoch));
	vfprintf(stderr, fmt, args);
	va_end(args);
	fflush(stderr);
}


/* Advance both vectors after short writes; never resend a partial header. */
static bool write_vectors(int fd, struct iovec* vec, int count) {
	struct timeval start;
	nl_now(&start);
	while (count) {
		struct msghdr msg = { .msg_iov = vec, .msg_iovlen = (size_t)count };
		ssize_t n = sendmsg(fd, &msg, MSG_NOSIGNAL);
		if (n > 0) {
			while (count && (size_t)n >= vec->iov_len) {
				n -= (ssize_t)vec->iov_len;
				vec++; count--;
			}
			if (count && n) {
				vec->iov_base = (uint8_t*)vec->iov_base + n;
				vec->iov_len -= (size_t)n;
			}
			continue;
		}
		if (n < 0 && errno == EINTR) continue;
		if (n < 0 && (errno == EAGAIN || errno == EWOULDBLOCK)) {
			long elapsed = ms_since(&start);
			if (elapsed > TIMEOUT_MS) return false;
			int wait_ms = (int)(TIMEOUT_MS - elapsed);
			if (wait_ms < 1) wait_ms = 1;
			struct pollfd pfd = { .fd = fd, .events = POLLOUT, .revents = 0 };
			int pr = poll(&pfd, 1, wait_ms);
			if (pr < 0 && errno != EINTR) return false;
			if (pr > 0 && (pfd.revents & (POLLERR | POLLHUP | POLLNVAL))) return false;
			continue;
		}
		return false;
	}
	return true;
}

static bool write_all(int fd, const void* buf, size_t len) {
	if (!len) return true;
	struct iovec vec = { .iov_base = (void*)buf, .iov_len = len };
	return write_vectors(fd, &vec, 1);
}

/* Blocking read of exactly len bytes, with a deadline so a half-open peer
 * cannot wedge the worker thread. */
static bool read_all_why(int fd, void* buf, size_t len, int timeout_ms, const char** why) {
	uint8_t* p = buf;
	struct timeval start;
	nl_now(&start);

	while (len) {
		ssize_t n = recv(fd, p, len, 0);
		if (n > 0) { p += n; len -= (size_t)n; continue; }
		if (n == 0) { if (why) *why = "peer closed the socket"; return false; }
		if (errno == EINTR) continue;
		if (errno == EAGAIN || errno == EWOULDBLOCK) {
			int wait_ms = -1;
			if (timeout_ms >= 0) {
				long elapsed = ms_since(&start);
				if (elapsed > timeout_ms) {
					if (why) *why = "read timed out mid-frame";
					return false;
				}
				wait_ms = (int)(timeout_ms - elapsed);
				if (wait_ms < 1) wait_ms = 1;
			}
			struct pollfd pfd = { .fd = fd, .events = POLLIN, .revents = 0 };
			int pr = poll(&pfd, 1, wait_ms);
			if (pr < 0 && errno != EINTR) {
				if (why) *why = strerror(errno);
				return false;
			}
			continue;
		}
		if (why) *why = strerror(errno);
		return false;
	}
	return true;
}

static bool read_all(int fd, void* buf, size_t len, int timeout_ms) {
	return read_all_why(fd, buf, len, timeout_ms, NULL);
}

static void configure_socket(int fd) {
	int one = 1;
	setsockopt(fd, IPPROTO_TCP, TCP_NODELAY, &one, sizeof(one));
	setsockopt(fd, SOL_SOCKET, SO_KEEPALIVE, &one, sizeof(one));

	/* Non-blocking so reads can time out and notice a dead peer, which is what
	 * turns into the core's disconnect callback. */
	int flags = fcntl(fd, F_GETFL, 0);
	if (flags >= 0) fcntl(fd, F_SETFL, flags | O_NONBLOCK);
}

/* For inet's bridge, which schedules this stream (see inet.c): state chunks
 * are bulk; urgent frames may overtake them because they act as flags read
 * at the next frame or are frame-numbered and also sent as datagrams; the
 * rest - the resync's steps above all - stays in order behind them. */
static const uint8_t* stream_classes(void) {
	static uint8_t c[256];
	c[CMD_STATE] = INET_BULK;
	static const uint8_t urgent[] = {
		CMD_PING, CMD_PAUSE, CMD_RESUME, CMD_INPUT, CMD_HASH, CMD_INPUT_REQUEST,
		CMD_RTT_PROBE, CMD_RTT_ECHO, CMD_DELAY_SWITCH, CMD_DELAY_SWITCH_ACK,
		CMD_FEATURES,   /* must be the first frame the peer reads */
	};
	for (size_t i = 0; i < sizeof(urgent); i++) c[urgent[i]] = INET_URGENT;
	return c;
}

/* Caller holds send_lock, which also prevents closing fd mid-frame. */
static bool write_framed(int fd, uint8_t cmd, const void* data, size_t len, uint16_t client_id) {
	if (fd < 0) return false;

	NetLinkHeader hdr = {
		.cmd       = cmd,
		.size      = htons((uint16_t)len),
		.client_id = htons(client_id),
	};

	struct iovec vec[2] = {
		{ .iov_base = &hdr, .iov_len = sizeof(hdr) },
		{ .iov_base = (void*)data, .iov_len = len },
	};
	return write_vectors(fd, vec, len && data ? 2 : 1);
}

/* Existing callers hold lock. Only the repeat below writes without it. */
static bool send_framed(uint8_t cmd, const void* data, size_t len, uint16_t client_id) {
	pthread_mutex_lock(&nl.send_lock);
	bool ok = write_framed(nl.fd, cmd, data, len, client_id);
	pthread_mutex_unlock(&nl.send_lock);
	if (ok) nl_now(&nl.last_tx);
	return ok;
}

static void drop_connection(const char* reason);

/* Store one peer input. Frame-indexed, so duplicates and reordering -
 * both normal once UDP redundancy sends each frame three times - are
 * harmless: the same slot is simply rewritten with the same value. */
static void store_peer_input(uint32_t frame, uint32_t buttons, uint32_t analog) {
	pthread_mutex_lock(&nl.lock);
	unsigned slot = frame % INPUT_RING;
	nl.inputs[slot].frame = frame;
	nl.inputs[slot].buttons = buttons;
	nl.inputs[slot].analog = analog;
	nl.inputs[slot].valid = true;
	if (!nl.inputs_any || (int32_t)(frame - nl.inputs_newest) > 0) {
		nl.inputs_newest = frame;
		nl.inputs_any = true;
	}
	if (nl.req_pending && nl.req_frame == frame) nl.req_pending = false;
	pthread_mutex_unlock(&nl.lock);
}

/* Store one peer hash, at most once per frame. Without the dedup, UDP
 * redundancy would queue three copies of every checkpoint. */
static void store_peer_hash(uint32_t frame, uint32_t hash) {
	pthread_mutex_lock(&nl.lock);
	for (unsigned i = 0; i < nl.peer_hash_count; i++) {
		unsigned slot = (nl.peer_hash_head + i) % HASH_RING;
		if (nl.peer_hashes[slot].frame == frame) {
			pthread_mutex_unlock(&nl.lock);
			return;
		}
	}
	if (nl.peer_hash_count == HASH_RING) {
		nl.peer_hash_head = (nl.peer_hash_head + 1) % HASH_RING;
		nl.peer_hash_count--;
		nl_log("state-hash queue full - dropped oldest checkpoint\n");
	}
	unsigned slot = (nl.peer_hash_head + nl.peer_hash_count) % HASH_RING;
	nl.peer_hashes[slot].frame = frame;
	nl.peer_hashes[slot].hash = hash;
	nl.peer_hash_count++;
	pthread_mutex_unlock(&nl.lock);
}

static uint32_t make_udp_token(void) {
	uint32_t token = 0;
	int fd = open("/dev/urandom", O_RDONLY);
	if (fd >= 0) {
		ssize_t n = read(fd, &token, sizeof(token));
		close(fd);
		if (n == (ssize_t)sizeof(token) && token) return token;
	}
	struct timeval now;
	nl_now(&now);
	token = (uint32_t)now.tv_sec ^ (uint32_t)now.tv_usec * 2654435761u ^
	        (uint32_t)getpid() << 16 ^ nl.connection_generation;
	return token ? token : 1;
}

/* The host binds the session port; the client binds an ephemeral port so
 * two peers on one loopback (and later, behind one NAT) never collide.
 * The client still sends to the host's session port, which it knows from
 * the session file; the host learns the client's port from
 * CMD_UDP_ENDPOINT. Failure is not fatal: sends fall back to TCP. */
static void setup_udp(void) {
	if (nl.udp_fd >= 0) return;
	if (nl.inet) {
		/* inet carries the datagrams on its own socket. The port is never
		 * dialled; it only has to be nonzero for CMD_UDP_ENDPOINT, which
		 * still delivers this connection's token. */
		nl.udp_port = nl.hybrid_network ? 1 : 0;
		return;
	}
	if (!nl.hybrid_network) {
		nl_log("hybrid network traffic disabled - input/hash staying on TCP\n");
		return;
	}
	/* Test hook: the pre-R1 transport, for A/B loss simulations. */
	if (nl.test_no_udp) {
		nl_log("test hook: UDP disabled - input/hash staying on TCP\n");
		return;
	}
	int fd = socket(AF_INET, SOCK_DGRAM, 0);
	if (fd < 0) return;
	struct sockaddr_in addr;
	memset(&addr, 0, sizeof(addr));
	addr.sin_family = AF_INET;
	addr.sin_addr.s_addr = INADDR_ANY;
	addr.sin_port = htons(nl.role == NETLINK_ROLE_HOST ? nl.port : 0);
	if (bind(fd, (struct sockaddr*)&addr, sizeof(addr)) < 0) {
		nl_log("UDP input/hash transport unavailable (%s) - using TCP\n",
		       strerror(errno));
		close(fd);
		return;
	}
	int flags = fcntl(fd, F_GETFL, 0);
	if (flags >= 0) fcntl(fd, F_SETFL, flags | O_NONBLOCK);
	socklen_t len = sizeof(addr);
	if (getsockname(fd, (struct sockaddr*)&addr, &len) < 0) {
		close(fd);
		return;
	}
	nl.udp_fd = fd;
	nl.udp_port = ntohs(addr.sin_port);
}

/* Caller holds the lock. Inputs go out as {frame, buttons, analog} once both
 * sides have NPF_ANALOG; everything else, and inputs to an older peer, as
 * {frame, value}. */
static bool wide_inputs_locked(void) {
	return nl.peer_features_known && (nl.features & NPF_ANALOG);
}

/* Caller holds the lock. One datagram of count {frame, value[, analog]}
 * entries: the third word only for wide inputs. */
static size_t build_udp_locked(uint8_t* pkt, uint8_t cmd, const uint32_t (*entries)[3], unsigned count) {
	size_t stride = (cmd == CMD_INPUT && wide_inputs_locked()) ? 12 : 8;
	uint32_t w = htonl(UDP_MAGIC);
	memcpy(pkt, &w, 4);
	w = htonl(nl.peer_udp_token);
	memcpy(pkt + 4, &w, 4);
	pkt[8] = cmd;
	pkt[9] = (uint8_t)count;
	uint16_t id = htons(NetLink_localClientId());
	memcpy(pkt + 10, &id, 2);
	for (unsigned i = 0; i < count; i++) {
		uint32_t f = htonl(entries[i][0]), v = htonl(entries[i][1]), a = htonl(entries[i][2]);
		memcpy(pkt + UDP_HEADER + i * stride, &f, 4);
		memcpy(pkt + UDP_HEADER + i * stride + 4, &v, 4);
		if (stride == 12) memcpy(pkt + UDP_HEADER + i * stride + 8, &a, 4);
	}
	return UDP_HEADER + count * stride;
}

/* Caller holds the lock. False when there is no datagram path (yet). */
static bool send_udp_locked(const uint8_t* pkt, size_t len) {
	if (!(nl.udp_fd >= 0 || nl.inet) || !nl.peer_udp_port || !nl.peer_ip) return false;
	if (nl.inet) return Inet_sendDatagram(pkt, len);
	struct sockaddr_in dst;
	memset(&dst, 0, sizeof(dst));
	dst.sin_family = AF_INET;
	dst.sin_addr.s_addr = nl.peer_ip;
	dst.sin_port = htons(nl.peer_udp_port);
	return sendto(nl.udp_fd, pkt, len, 0, (struct sockaddr*)&dst, sizeof(dst)) == (ssize_t)len;
}

/* Caller holds the lock. */
static void send_input_request_dgram_locked(uint32_t frame) {
	uint32_t e[1][3] = { { frame, 0, 0 } };
	uint8_t pkt[UDP_MAX_PACKET];
	send_udp_locked(pkt, build_udp_locked(pkt, CMD_INPUT_REQUEST, e, 1));
	nl_now(&nl.req_sent);
}

/* The peer lost every copy of frame f: send it, and the frames after it we
 * still hold, as ordinary input datagrams. Loss that kills one frame is
 * usually a burst that killed its neighbours too. */
static void answer_input_request_dgram(uint32_t f) {
	pthread_mutex_lock(&nl.lock);
	uint32_t e[UDP_REDUNDANCY_MAX][3];
	uint8_t pkt[UDP_MAX_PACKET];
	unsigned n = 0, total = 0;
	for (uint32_t k = 0; k < INPUT_RESEND_WINDOW; k++) {
		unsigned slot = (f + k) % INPUT_RING;
		if (!nl.tx_sent[slot].valid || nl.tx_sent[slot].frame != f + k) break;
		e[n][0] = f + k;
		e[n][1] = nl.tx_sent[slot].value;
		e[n][2] = nl.tx_sent[slot].analog;
		n++; total++;
		if (n == UDP_REDUNDANCY_MAX) { send_udp_locked(pkt, build_udp_locked(pkt, CMD_INPUT, e, n)); n = 0; }
	}
	if (n) send_udp_locked(pkt, build_udp_locked(pkt, CMD_INPUT, e, n));
	pthread_mutex_unlock(&nl.lock);
	if (total) nl_log("resent %u input(s) from frame %u by datagram on request\n", total, f);
}

/* An echo of our RTT probe, from the stream or (over inet) a datagram; the
 * first to arrive for the outstanding token is the sample, the other copy
 * finds nothing outstanding and is ignored. */
static void note_rtt_echo(uint32_t token, bool by_datagram) {
	static bool told;
	pthread_mutex_lock(&nl.lock);
	if (nl.rtt_outstanding && token == nl.rtt_token) {
		if (by_datagram && !told) {
			told = true;
			nl_log("rtt: probes answered by datagram, beside the stream\n");
		}
		struct timeval now;
		nl_now(&now);
		long sec = now.tv_sec - nl.rtt_sent_at.tv_sec;
		long usec = now.tv_usec - nl.rtt_sent_at.tv_usec;
		long long total = (long long)sec * 1000000LL + usec;
		/* Test hook: the first round trip of each process arrives this
		 * much late, as from a peer still loading its game. */
		if (__builtin_expect(nl.test_slow_first_rtt_ms && !nl.test_slow_first_rtt_done, 0)) {
			total += nl.test_slow_first_rtt_ms * 1000LL;
			nl.test_slow_first_rtt_done = true;
		}
		if (total < 0) total = 0;
		if (total > UINT32_MAX) total = UINT32_MAX;
		nl.rtt_outstanding = false;
		/* The first probe of a connection goes out while the peer may
		 * still be loading its game, and its echo then measures that
		 * rather than the link: 280-800 ms on H700/Brick pairs whose link
		 * answered in 10-30 ms. Sized from the maximum, that one sample
		 * alone set a 20-frame delay. Drop it; later probes describe the
		 * link. */
		if (nl.rtt_skip_first) {
			nl.rtt_skip_first = false;
		} else {
			nl.rtt_us[nl.rtt_next] = (uint32_t)total;
			nl.rtt_next = (nl.rtt_next + 1) % RTT_SAMPLES;
			if (nl.rtt_count < RTT_SAMPLES) nl.rtt_count++;
		}
	}
	pthread_mutex_unlock(&nl.lock);
}

/* One datagram's payload, once its source is known to be the session peer:
 * drain_udp() checks address and port; over inet the encrypted pipe has
 * already proven it. The magic and this connection's token are checked here
 * either way, so a datagram from a dead connection cannot fill the rings. */
static void handle_udp_payload(const uint8_t* buf, size_t n) {
	if (!nl.my_udp_token || n < UDP_HEADER || n > UDP_MAX_PACKET) return;
	uint32_t magic, token;
	memcpy(&magic, buf, 4);
	memcpy(&token, buf + 4, 4);
	if (ntohl(magic) != UDP_MAGIC || ntohl(token) != nl.my_udp_token)
		return;
	if (nl.inet) {
		/* Over inet the pipe has authenticated this datagram, so the peer is
		 * alive even while ENet is still retrying something on the stream;
		 * a stream that is really gone ends with ENet's own timeout, which
		 * closes it. Without this, one reliable packet in retransmission
		 * backoff silenced the stream past TIMEOUT_MS and dropped a session
		 * whose inputs were flowing fine. */
		pthread_mutex_lock(&nl.lock);
		nl_now(&nl.last_rx);
		pthread_mutex_unlock(&nl.lock);
	}
	uint8_t cmd = buf[8];
	unsigned count = buf[9];
	if ((cmd != CMD_INPUT && cmd != CMD_HASH && cmd != CMD_INPUT_REQUEST &&
	     cmd != CMD_RTT_PROBE && cmd != CMD_RTT_ECHO) ||
	    count < 1 || count > UDP_REDUNDANCY_MAX)
		return;
	/* Input entries say their own size: 12 bytes carry the sticks
	 * (NPF_ANALOG), 8 do not. Everything else is 8. */
	size_t stride = 8;
	if (cmd == CMD_INPUT && n == (size_t)(UDP_HEADER + count * 12)) stride = 12;
	else if (n != (size_t)(UDP_HEADER + count * 8)) return;
	if (cmd == CMD_RTT_PROBE || cmd == CMD_RTT_ECHO) {
		/* Over inet a probe also goes out as a datagram, so the round trip
		 * measured is the link's and not the time a state transfer ahead
		 * of it on the stream takes to drain - which inflated the samples
		 * the delay rule sizes from (2026-11-21). The stream copy stays,
		 * for a peer that only echoes that one. */
		uint32_t probe;
		memcpy(&probe, buf + UDP_HEADER, 4);
		if (count != 1) return;
		if (cmd == CMD_RTT_ECHO) { note_rtt_echo(ntohl(probe), true); return; }
		if (__builtin_expect(nl.test_drop_first_echo && !nl.test_drop_first_echo_udp_done, 0)) {
			nl.test_drop_first_echo_udp_done = true;
			return;
		}
		uint32_t e[1][3] = { { ntohl(probe), 0, 0 } };
		uint8_t pkt[UDP_MAX_PACKET];
		pthread_mutex_lock(&nl.lock);
		if (nl.connected) send_udp_locked(pkt, build_udp_locked(pkt, CMD_RTT_ECHO, e, 1));
		pthread_mutex_unlock(&nl.lock);
		return;
	}
	if (cmd == CMD_INPUT_REQUEST) {
		uint32_t frame;
		memcpy(&frame, buf + UDP_HEADER, 4);
		if (count == 1) answer_input_request_dgram(ntohl(frame));
		return;
	}
	for (unsigned i = 0; i < count; i++) {
		uint32_t frame, value, analog = 0;
		memcpy(&frame, buf + UDP_HEADER + i * stride, 4);
		memcpy(&value, buf + UDP_HEADER + i * stride + 4, 4);
		if (stride == 12) memcpy(&analog, buf + UDP_HEADER + i * stride + 8, 4);
		if (cmd == CMD_INPUT) store_peer_input(ntohl(frame), ntohl(value), ntohl(analog));
		else                  store_peer_hash(ntohl(frame), ntohl(value));
	}
}

/* Drain every waiting datagram. Runs on the worker thread; each datagram
 * must come from the TCP peer's address and advertised UDP port and
 * carry this connection's token, so only the session peer can fill the
 * input ring or the hash queue. */
static void drain_udp(void) {
	if (nl.udp_fd < 0) return;
	uint8_t buf[UDP_MAX_PACKET];
	for (;;) {
		struct sockaddr_in src;
		socklen_t slen = sizeof(src);
		ssize_t n = recvfrom(nl.udp_fd, buf, sizeof(buf), 0,
		                     (struct sockaddr*)&src, &slen);
		if (n < 0) return;
		if (!nl.my_udp_token || src.sin_addr.s_addr != nl.peer_ip ||
		    !nl.peer_udp_port || src.sin_port != htons(nl.peer_udp_port))
			continue;
		handle_udp_payload(buf, (size_t)n);
	}
}

/* Send one expiring message (CMD_INPUT or CMD_HASH) with preemptive
 * redundancy: the datagram carries this entry plus the previous two, so
 * a single loss is covered ~17 ms later with no retransmit. Before the
 * peer's endpoint arrives - or if UDP is unavailable - the message goes
 * over TCP exactly as it did before R1, so priming traffic is never
 * held up waiting for the UDP handshake. */
static bool send_expiring(uint8_t cmd, uint32_t frame, uint32_t value, uint32_t analog) {
	pthread_mutex_lock(&nl.lock);
	bool connected = nl.connected;
	if (!connected) {
		pthread_mutex_unlock(&nl.lock);
		return false;
	}
	TxEntry* hist = cmd == CMD_INPUT ? nl.tx_inputs : nl.tx_hashes;
	memmove(&hist[1], &hist[0], (UDP_REDUNDANCY_MAX - 1) * sizeof(hist[0]));
	hist[0].frame = frame;
	hist[0].value = value;
	hist[0].analog = analog;
	hist[0].valid = true;
	if (cmd == CMD_INPUT) {
		unsigned slot = frame % INPUT_RING;
		nl.tx_sent[slot].frame = frame;
		nl.tx_sent[slot].value = value;
		nl.tx_sent[slot].analog = analog;
		nl.tx_sent[slot].valid = true;
	}

	bool sent = false;
	if ((nl.udp_fd >= 0 || nl.inet) && nl.peer_udp_port && nl.peer_ip) {
		if (nl.udp_test_drop) {
			nl.udp_test_drop--;
			nl_log("test hook: dropping a UDP input/hash datagram\n");
			pthread_mutex_unlock(&nl.lock);
			return true;
		}
		uint32_t e[UDP_REDUNDANCY_MAX][3];
		unsigned count = 0;
		for (unsigned i = 0; i < nl.redundancy && i < UDP_REDUNDANCY_MAX; i++) {
			/* Inputs: only frame, frame-1, frame-2... - after a timeline
			 * jump the older entries belong to an abandoned timeline.
			 * Hashes are 300 frames apart, so for them the previous
			 * entries are simply the previous hashes sent. The sender
			 * history is cleared on every timeline reset either way. */
			if (!hist[i].valid) break;
			if (cmd == CMD_INPUT && hist[i].frame != frame - i) break;
			if (cmd == CMD_HASH && i && hist[i].frame >= hist[i - 1].frame) break;
			e[count][0] = hist[i].frame;
			e[count][1] = hist[i].value;
			e[count][2] = hist[i].analog;
			count++;
		}
		uint8_t pkt[UDP_MAX_PACKET];
		sent = send_udp_locked(pkt, build_udp_locked(pkt, cmd, e, count));
	}
	if (!sent) {
		uint32_t payload[3] = { htonl(frame), htonl(value), htonl(analog) };
		size_t len = (cmd == CMD_INPUT && wide_inputs_locked()) ? 12 : 8;
		sent = send_framed(cmd, payload, len, NetLink_localClientId());
	}
	pthread_mutex_unlock(&nl.lock);
	if (!sent) drop_connection("protocol send failed");
	return sent;
}

//////////////////////////////////////////////////////////////////////////////
// configuration
//////////////////////////////////////////////////////////////////////////////

bool NetLink_configure(const char* session_path) {
	memset(&nl, 0, sizeof(nl));
	nl.listen_fd = -1;
	nl.fd = -1;
	nl.udp_fd = -1;
	nl.port = NETLINK_DEFAULT_PORT;
	nl.hybrid_network = true;
	nl.redundancy = UDP_REDUNDANCY;
	nl.test_drop_at_ms = -1;
	{ const char* v = getenv("NETLINK_TEST_DROP_FIRST_UDP");
	  if (v) nl.udp_test_drop = (unsigned)atoi(v);
	  nl.test_no_udp = getenv("NETLINK_TEST_NO_UDP") != NULL;
	  nl.test_drop_first_echo = getenv("NETLINK_TEST_DROP_FIRST_ECHO") != NULL;
	  v = getenv("NETLINK_TEST_DROP_AT_MS");
	  if (v && *v) nl.test_drop_at_ms = atol(v);
	  v = getenv("NETLINK_TEST_SLOW_FIRST_RTT_MS");
	  if (v && *v) nl.test_slow_first_rtt_ms = atoll(v);
	  nl.test_no_delta = getenv("NETLINK_TEST_NO_DELTA") != NULL;
	  nl.test_stale_basis = getenv("NETLINK_TEST_STALE_BASIS") != NULL; }
	pthread_mutex_init(&nl.lock, NULL);
	pthread_mutex_init(&nl.send_lock, NULL);

	if (!session_path || !session_path[0]) return false;

	FILE* f = fopen(session_path, "r");
	if (!f) {
		nl_log("no session at %s\n", session_path);
		return false;
	}

	char line[256];
	bool want_inet = false;
	while (fgets(line, sizeof(line), f)) {
		char* nlch = strpbrk(line, "\r\n");
		if (nlch) *nlch = '\0';
		if (!line[0] || line[0] == '#') continue;

		char* eq = strchr(line, '=');
		if (!eq) continue;
		*eq = '\0';
		const char* key = line;
		const char* val = eq + 1;

		if (!strcmp(key, "role")) {
			if (!strcmp(val, "host"))        nl.role = NETLINK_ROLE_HOST;
			else if (!strcmp(val, "client")) nl.role = NETLINK_ROLE_CLIENT;
		} else if (!strcmp(key, "hybrid_network")) {
			nl.hybrid_network = atoi(val) != 0;
		} else if (!strcmp(key, "port")) {
			int p = atoi(val);
			if (p > 0 && p < 65536) nl.port = (uint16_t)p;
		} else if (!strcmp(key, "peer")) {
			snprintf(nl.peer, sizeof(nl.peer), "%s", val);
		} else if (Inet_configure(key, val)) {
			if (!strcmp(key, "transport")) want_inet = !strcmp(val, "enet");
		}
	}
	fclose(f);

	if (nl.role == NETLINK_ROLE_NONE) {
		nl_log("session has no usable role\n");
		return false;
	}
	/* An internet session that cannot be set up must not quietly become a
	 * LAN one: it would wait for a peer that can never reach it. */
	nl.inet = want_inet && Inet_enabled();
	if (nl.inet) nl.redundancy = INET_REDUNDANCY;
	if (want_inet && !nl.inet) {
		nl_log("transport=enet asked for but not usable\n");
		return false;
	}
	if (nl.role == NETLINK_ROLE_CLIENT && !nl.peer[0] && !nl.inet) {
		nl_log("client session has no peer address\n");
		return false;
	}

	nl.configured = true;
	nl_log("session: role=%s port=%u%s%s%s\n",
	       nl.role == NETLINK_ROLE_HOST ? "host" : "client",
	       nl.port, nl.peer[0] ? " peer=" : "", nl.peer[0] ? nl.peer : "",
	       nl.inet ? " transport=enet" : "");
	return true;
}

bool NetLink_isConfigured(void)  { return nl.configured; }
NetLinkRole NetLink_getRole(void) { return nl.role; }

uint16_t NetLink_localClientId(void) {
	return nl.role == NETLINK_ROLE_HOST ? 0 : 1;
}
uint16_t NetLink_remoteClientId(void) {
	return nl.role == NETLINK_ROLE_HOST ? 1 : 0;
}

//////////////////////////////////////////////////////////////////////////////
// connection setup, on the worker thread
//////////////////////////////////////////////////////////////////////////////

static bool exchange_hello(int fd) {
	NetLinkHello mine = {
		.magic = htonl(NETLINK_MAGIC), .protocol = htonl(NETLINK_PROTOCOL),
	};
	NetLinkHeader hdr = { .cmd = CMD_HELLO, .size = htons(sizeof(mine)), .client_id = 0 };

	if (!write_all(fd, &hdr, sizeof(hdr)) || !write_all(fd, &mine, sizeof(mine))) return false;

	NetLinkHeader rhdr;
	if (!read_all(fd, &rhdr, sizeof(rhdr), TIMEOUT_MS)) return false;
	if (rhdr.cmd != CMD_HELLO || ntohs(rhdr.size) != sizeof(NetLinkHello)) {
		nl_log("peer sent an unexpected greeting\n");
		return false;
	}

	NetLinkHello theirs;
	if (!read_all(fd, &theirs, sizeof(theirs), TIMEOUT_MS)) return false;
	if (ntohl(theirs.magic) != NETLINK_MAGIC) {
		nl_log("peer is not speaking netlink\n");
		return false;
	}
	if (ntohl(theirs.protocol) != NETLINK_PROTOCOL) {
		nl_log("protocol mismatch: peer=%u ours=%u\n", ntohl(theirs.protocol), NETLINK_PROTOCOL);
		return false;
	}

	return true;
}

static int do_listen_accept(void) {
	if (nl.listen_fd < 0) {
		int fd = socket(AF_INET, SOCK_STREAM, 0);
		if (fd < 0) return -1;

		int one = 1;
		setsockopt(fd, SOL_SOCKET, SO_REUSEADDR, &one, sizeof(one));

		struct sockaddr_in addr;
		memset(&addr, 0, sizeof(addr));
		addr.sin_family = AF_INET;
		addr.sin_addr.s_addr = INADDR_ANY;
		addr.sin_port = htons(nl.port);

		if (bind(fd, (struct sockaddr*)&addr, sizeof(addr)) < 0 || listen(fd, 1) < 0) {
			nl_log("listen on %u failed: %s\n", nl.port, strerror(errno));
			close(fd);
			return -1;
		}

		int flags = fcntl(fd, F_GETFL, 0);
		if (flags >= 0) fcntl(fd, F_SETFL, flags | O_NONBLOCK);

		nl.listen_fd = fd;
		nl_log("hosting on port %u\n", nl.port);
	}

	struct sockaddr_in peer_addr;
	socklen_t peer_len = sizeof(peer_addr);
	int fd = accept(nl.listen_fd, (struct sockaddr*)&peer_addr, &peer_len);
	if (fd < 0) return -1;
	/* The UDP side is accepted only from this address. */
	nl.peer_ip = peer_addr.sin_addr.s_addr;
	return fd;
}

static int do_connect(void) {
	int fd = socket(AF_INET, SOCK_STREAM, 0);
	if (fd < 0) return -1;

	struct sockaddr_in addr;
	memset(&addr, 0, sizeof(addr));
	addr.sin_family = AF_INET;
	addr.sin_port = htons(nl.port);
	if (inet_pton(AF_INET, nl.peer, &addr.sin_addr) != 1) {
		nl_log("bad peer address '%s'\n", nl.peer);
		close(fd);
		return -1;
	}
	/* The UDP side is accepted only from this address. */
	nl.peer_ip = addr.sin_addr.s_addr;

	/* Non-blocking, with a deadline.
	 *
	 * A blocking connect() to a peer whose network has gone away does not fail
	 * for the kernel's whole SYN timeout - about two minutes. Setting
	 * nl.running = false does not interrupt a syscall, so NetLink_stop's
	 * pthread_join sat behind it, retro_deinit could not return, and minarch
	 * could not exit: quitting the game left a black screen that only cleared
	 * when something else changed the routing state and the connect finally
	 * failed. Everything else in this file already has a deadline; this was the
	 * one place that did not. */
	int flags = fcntl(fd, F_GETFL, 0);
	if (flags >= 0) fcntl(fd, F_SETFL, flags | O_NONBLOCK);

	if (connect(fd, (struct sockaddr*)&addr, sizeof(addr)) == 0) return fd;
	if (errno != EINPROGRESS) { close(fd); return -1; }

	struct pollfd pfd = { .fd = fd, .events = POLLOUT, .revents = 0 };
	if (poll(&pfd, 1, CONNECT_TIMEOUT_MS) <= 0) { close(fd); return -1; }

	int err = 0;
	socklen_t elen = sizeof(err);
	if (getsockopt(fd, SOL_SOCKET, SO_ERROR, &err, &elen) < 0 || err) {
		close(fd);
		return -1;
	}
	return fd;
}

//////////////////////////////////////////////////////////////////////////////
// worker thread
//////////////////////////////////////////////////////////////////////////////

static void queue_push(const uint8_t* data, size_t len) {
	unsigned next = (nl.q_tail + 1) % QUEUE_SIZE;
	if (next == nl.q_head) {
		/* Full. Dropping is better than blocking the reader, but it means the
		 * core missed data, so make it visible. */
		nl.dropped++;
		return;
	}
	uint8_t* copy = malloc(len);
	if (!copy) { nl.dropped++; return; }
	memcpy(copy, data, len);
	nl.queue[nl.q_tail].data = copy;
	nl.queue[nl.q_tail].len = len;
	nl.q_tail = next;
}

/* Caller holds nl.lock. */
static void queue_clear(void) {
	while (nl.q_head != nl.q_tail) {
		free(nl.queue[nl.q_head].data);
		nl.queue[nl.q_head].data = NULL;
		nl.q_head = (nl.q_head + 1) % QUEUE_SIZE;
	}
	nl.q_head = nl.q_tail = 0;
}

/* Hand a finished transfer to the emulator thread. Takes ownership of buf on
 * success. Caller holds nl.lock. */
static bool push_state_locked(uint8_t* buf, size_t len, uint32_t kind) {
	if (nl.state_done_count >= STATE_QUEUE) return false;
	unsigned slot = (nl.state_done_head + nl.state_done_count) % STATE_QUEUE;
	nl.state_done[slot].buf = buf;
	nl.state_done[slot].len = len;
	nl.state_done[slot].kind = kind;
	nl.state_done_count++;
	return true;
}

static void clear_states_locked(void) {
	while (nl.state_done_count) {
		free(nl.state_done[nl.state_done_head].buf);
		nl.state_done[nl.state_done_head].buf = NULL;
		nl.state_done_head = (nl.state_done_head + 1) % STATE_QUEUE;
		nl.state_done_count--;
	}
	free(nl.state_buf);
	nl.state_buf = NULL;
	nl.state_len = nl.state_have = 0;
	nl.state_kind = 0;
}

static void clear_delta_locked(void) {
	free(nl.basis_buf);   nl.basis_buf = NULL;   nl.basis_len = 0; nl.basis_id = 0;
	free(nl.peer_basis);  nl.peer_basis = NULL;  nl.peer_basis_len = 0;
	free(nl.basis_rx);    nl.basis_rx = NULL;    nl.basis_rx_len = nl.basis_rx_have = 0;
	free(nl.resend_buf);  nl.resend_buf = NULL;  nl.resend_len = 0;
	nl.resend_requested = false;
}

/* 64 bits per block: a collision is not a wrong state, only a NACK, because
 * the whole rebuilt state is checked with SHA-256 before anyone loads it. */
static uint64_t block_hash(const uint8_t* p, size_t n) {
	uint64_t h = 0x9E3779B97F4A7C15ull ^ (uint64_t)n;
	size_t i = 0;
	for (; i + 8 <= n; i += 8) {
		uint64_t w;
		memcpy(&w, p + i, 8);
		h = (h ^ w) * 0xFF51AFD7ED558CCDull;
		h ^= h >> 32;
	}
	for (; i < n; i++) h = (h ^ p[i]) * 0x100000001B3ull;
	h ^= h >> 29;
	h *= 0xC4CEB9FE1A85EC53ull;
	h ^= h >> 32;
	return h;
}

// Always say why. "peer lost" alone is not diagnosable after the fact, and the
// interesting failures here are all distinguishable at the point of detection.
static void drop_connection(const char* reason) {
	pthread_mutex_lock(&nl.lock);
	pthread_mutex_lock(&nl.send_lock);
	if (nl.fd >= 0) { close(nl.fd); nl.fd = -1; }
	pthread_mutex_unlock(&nl.send_lock);
	if (nl.connected) {
		nl.connected = false;
		nl.disconnect_event = true;
		queue_clear();
		nl.backpressure = false;
		nl.req_pending = false;
		/* Whatever the peer's last state was, it is gone now. Leaving this set
		 * strands us waiting for a CMD_RESUME that can never arrive. */
		nl.peer_paused = false;
		nl.told_peer_paused = false;
		/* The UDP endpoint and both tokens die with the TCP connection;
		 * the next connection advertises fresh ones. */
		nl.my_udp_token = nl.peer_udp_token = 0;
		nl.peer_udp_port = 0;
		nl.peer_ip = 0;
		memset(nl.tx_inputs, 0, sizeof(nl.tx_inputs));
		memset(nl.tx_hashes, 0, sizeof(nl.tx_hashes));
		memset(nl.tx_sent, 0, sizeof(nl.tx_sent));
		nl.req_pending = false;
		nl.rtt_count = nl.rtt_next = 0;
		nl.rtt_outstanding = false;
		/* Everything the departed peer told us dies with it, so a reconnecting
		 * process cannot be accepted on the strength of its predecessor's
		 * handshake. This runs on the worker thread, ahead of any byte of the
		 * next connection. */
		clear_states_locked();
		clear_delta_locked();
		nl.peer_session_identity_ready = false;
		nl.peer_options_ready = false;
		nl.link_verdict_ready = false;
		nl.resync_request_ready = nl.resync_begin_ready = false;
		nl.resync_ack_ready = nl.resync_commit_ready = false;
		nl.switch_ready = nl.switch_ack_ready = false;
		nl_log("peer lost: %s (rx %ldms ago, tx %ldms ago, %u pkts in, %u dropped)\n",
		       reason, ms_since(&nl.last_rx), ms_since(&nl.last_tx),
		       nl.rx_count, nl.dropped);
	}
	pthread_mutex_unlock(&nl.lock);
}

static bool send_command(uint8_t cmd, const void* data, size_t len);

/* NPF_LOCAL, or for tests NETLINK_TEST_FEATURES: hex bits to stand in for
 * a build with fewer, or "legacy" to send no CMD_FEATURES at all, as v1.1.0
 * (shim/test/compat.sh plays the real one). */
static bool local_legacy;
static uint32_t local_features(void) {
	static uint32_t f;
	static bool read;
	if (!read) {
		const char* e = getenv("NETLINK_TEST_FEATURES");
		local_legacy = e && !strcmp(e, "legacy");
		f = local_legacy ? 0 : e && *e ? (uint32_t)strtoul(e, NULL, 16) : NPF_LOCAL;
		read = true;
	}
	return f;
}

/* Idle sessions retain the heartbeat poll interval. Only a missing input
 * needs the shorter wake-up cadence. */
static int worker_poll_wait(void) {
	pthread_mutex_lock(&nl.lock);
	int wait_ms = nl.req_pending ? INPUT_REQUEST_REPEAT_MS / 2 : POLL_WAIT_MS;
	pthread_mutex_unlock(&nl.lock);
	return wait_ms;
}

static bool repeat_input_request(void) {
	pthread_mutex_lock(&nl.lock);
	if (!nl.connected || !nl.req_pending || ms_since(&nl.req_sent) < INPUT_REQUEST_REPEAT_MS) {
		pthread_mutex_unlock(&nl.lock);
		return true;
	}
	if (nl.inet) {
		/* Internet sessions repeat by datagram, answered by datagram; the
		 * stream's one request is the backstop, already queued. */
		send_input_request_dgram_locked(nl.req_frame);
		pthread_mutex_unlock(&nl.lock);
		return true;
	}
	uint32_t wire = htonl(nl.req_frame);
	int fd = nl.fd;
	uint16_t client_id = NetLink_localClientId();
	pthread_mutex_lock(&nl.send_lock);
	nl_now(&nl.req_sent);
	pthread_mutex_unlock(&nl.lock);

	bool ok = write_framed(fd, CMD_INPUT_REQUEST, &wire, sizeof(wire), client_id);
	pthread_mutex_unlock(&nl.send_lock);

	pthread_mutex_lock(&nl.lock);
	if (ok && nl.connected && nl.fd == fd) nl_now(&nl.last_tx);
	pthread_mutex_unlock(&nl.lock);
	return ok;
}

static void* worker(void* arg) {
	(void)arg;

	while (nl.running) {
		/* --- not connected: keep trying --- */
		if (!nl.connected) {
			int fd;
			/* Whatever dropped the last connection - here or on the emulator
			 * thread - closed the stream and the bridge ended on it; inet's
			 * teardown and setup both stay on this thread. */
			if (nl.inet) Inet_disconnect();
			if (nl.inet) {
				/* Paired and connected over ENet; fd is netlink's end of the
				 * bridged stream. The pipe has proven the peer, so peer_ip
				 * only needs to say there is one. */
				Inet_streamClasses(stream_classes());
				fd = Inet_connect(nl.role == NETLINK_ROLE_HOST, nl.port, handle_udp_payload, &nl.running);
				if (fd >= 0) nl.peer_ip = 1;
			} else {
				fd = (nl.role == NETLINK_ROLE_HOST) ? do_listen_accept() : do_connect();
			}
			if (fd < 0) {
				usleep(ACCEPT_POLL_MS * 1000);
				continue;
			}

			configure_socket(fd);
			if (!exchange_hello(fd)) {
				close(fd);
				usleep(ACCEPT_POLL_MS * 1000);
				continue;
			}

			pthread_mutex_lock(&nl.lock);
			nl.fd = fd;
			nl.my_udp_token = make_udp_token();
			nl.peer_udp_token = 0;
			nl.peer_udp_port = 0;
			nl.peer_session_identity_ready = false;
			nl.peer_options_ready = false;
			nl.peer_features_known = false;
			nl.peer_features = nl.features = 0;
			nl.redundancy = nl.inet ? INET_REDUNDANCY : UDP_REDUNDANCY;
			nl.checkpoint_ack_ready = false;
			nl.connected = true;
			nl.rtt_skip_first = true;
			nl.connect_event = true;
			nl.connection_generation++;
			if (!nl.connection_generation) nl.connection_generation++;
			nl_now(&nl.last_rx);
			nl_now(&nl.last_tx);
			pthread_mutex_unlock(&nl.lock);

			nl_log("connected as %s (client_id %u)\n",
			       nl.role == NETLINK_ROLE_HOST ? "host" : "client",
			       NetLink_localClientId());
			/* What this build can do, before anything else: the peer decides
			 * at our first frame whether we have any features at all. */
			{
				uint32_t wire = htonl(local_features());
				if (!local_legacy) send_command(CMD_FEATURES, &wire, sizeof(wire));
			}
			/* From here rather than the emulator thread: a guest waits for these
			 * before it loads its game, and our game may be stalled or not yet
			 * running when the peer connects. */
			pthread_mutex_lock(&nl.lock);
			bool have_options = nl.local_options_set;
			char options[NETLINK_MAX_PACKET + 1];
			size_t options_len = nl.local_options_len;
			if (have_options) memcpy(options, nl.local_options, options_len);
			pthread_mutex_unlock(&nl.lock);
			if (have_options) send_command(CMD_SESSION_OPTIONS, options, options_len);
			/* Advertise the UDP side over TCP: the peer sends inputs and
			 * hashes there, stamped with our per-connection token. */
			if ((nl.udp_fd >= 0 || nl.inet) && nl.udp_port) {
				uint32_t wire[2] = { htonl(nl.udp_port), htonl(nl.my_udp_token) };
				send_command(CMD_UDP_ENDPOINT, wire, sizeof(wire));
			}
			continue;
		}

		/* --- connected: wait for a frame, or wake to heartbeat --- */
		struct pollfd pfd[2] = {
			{ .fd = nl.fd,     .events = POLLIN, .revents = 0 },
			{ .fd = nl.udp_fd, .events = POLLIN, .revents = 0 },
		};
		int pr = poll(pfd, nl.udp_fd >= 0 ? 2 : 1, worker_poll_wait());

		if (pr < 0 && errno != EINTR) {
			char why[64];
			snprintf(why, sizeof(why), "poll error: %s", strerror(errno));
			drop_connection(why);
			continue;
		}

		if (pfd[0].revents & (POLLERR | POLLHUP | POLLNVAL)) {
			drop_connection("socket error from poll");
			continue;
		}

		if (!repeat_input_request()) { drop_connection("input request send failed"); continue; }

		/* Liveness is checked every iteration, not only when the socket is idle.
		 * Putting the heartbeat in the idle branch starves it exactly when the
		 * peer is sending steadily: poll() always reports POLLIN, the idle
		 * branch never runs, and the peer times us out mid-session. */
		if (ms_since(&nl.last_rx) > TIMEOUT_MS) {
			drop_connection("silence timeout");
			continue;
		}
		if (ms_since(&nl.last_tx) > HEARTBEAT_MS) {
			pthread_mutex_lock(&nl.lock);
			bool sent = send_framed(CMD_PING, NULL, 0, NetLink_localClientId());
			pthread_mutex_unlock(&nl.lock);
			if (!sent) { drop_connection("heartbeat send failed"); continue; }
		}

		/* Test hook: drop this process's connection once, this long after it
		 * came up, as a link loss mid-game does. */
		if (__builtin_expect(nl.test_drop_at_ms >= 0 && !nl.test_drop_at_done, 0)) {
			if (!nl.test_drop_since.tv_sec) nl_now(&nl.test_drop_since);
			if (ms_since(&nl.test_drop_since) > nl.test_drop_at_ms) {
				nl.test_drop_at_done = true;
				drop_connection("test hook: dropped once");
				continue;
			}
		}

		/* One probe in flight at a time: a lost echo costs one sample rather
		 * than corrupting the estimate with a mismatched pair. */
		if (nl.rtt_outstanding && ms_since(&nl.rtt_sent_at) > RTT_LOST_MS) {
			/* A late echo then carries an old token and is ignored. */
			pthread_mutex_lock(&nl.lock);
			nl.rtt_outstanding = false;
			pthread_mutex_unlock(&nl.lock);
		}
		if (!nl.rtt_outstanding && ms_since(&nl.rtt_last_probe) > RTT_PROBE_MS) {
			pthread_mutex_lock(&nl.lock);
			uint32_t token = ++nl.rtt_token;
			uint32_t wire = htonl(token);
			bool sent = send_framed(CMD_RTT_PROBE, &wire, sizeof(wire),
			                        NetLink_localClientId());
			if (sent && (nl.inet || (nl.features & NPF_RTT_DATAGRAM))) {
				/* The same probe as a datagram: see handle_udp_payload. */
				uint32_t e[1][3] = { { token, 0, 0 } };
				uint8_t pkt[UDP_MAX_PACKET];
				send_udp_locked(pkt, build_udp_locked(pkt, CMD_RTT_PROBE, e, 1));
			}
			if (sent) {
				nl.rtt_outstanding = true;
				nl_now(&nl.rtt_sent_at);
			}
			nl_now(&nl.rtt_last_probe);
			pthread_mutex_unlock(&nl.lock);
			if (!sent) { drop_connection("rtt probe send failed"); continue; }
		}

		/* Tell the peer when our frontend stalls, and when it comes back. The
		 * worker thread is the only part of us still running at that point. */
		if (nl.last_run.tv_sec) {
			/* Inside the core is not stalled, no matter how long it takes. */
			bool stalled = !nl.core_running && ms_since(&nl.last_run) > STALL_MS;
			if (stalled != nl.told_peer_paused) {
				pthread_mutex_lock(&nl.lock);
				uint8_t reason = NETLINK_PAUSE_FRONTEND;
				bool sent = send_framed(stalled ? CMD_PAUSE : CMD_RESUME,
				                        stalled ? &reason : NULL, stalled ? 1 : 0,
				                        NetLink_localClientId());
				pthread_mutex_unlock(&nl.lock);
				if (sent) {
					nl.told_peer_paused = stalled;
					nl_log("frontend %s - told peer\n", stalled ? "stalled" : "resumed");
				}
			}
		}

		/* UDP is drained even when TCP is backpressured below: inputs and
		 * hashes are exactly the traffic that must not wait behind a
		 * stalled reliable stream. */
		if (pr > 0 && nl.udp_fd >= 0 && (pfd[1].revents & POLLIN)) drain_udp();

		if (pr <= 0 || !(pfd[0].revents & POLLIN)) continue;

		/* Backpressure instead of discarding. When the frontend stalls - a menu,
		 * a sleep - nothing drains the queue, so stop taking data off the socket
		 * and let TCP throttle the peer. The bytes wait in the kernel and the
		 * session resumes intact rather than with a hole in it. */
		pthread_mutex_lock(&nl.lock);
		unsigned queued = (nl.q_tail - nl.q_head + QUEUE_SIZE) % QUEUE_SIZE;
		pthread_mutex_unlock(&nl.lock);
		if (queued >= QUEUE_HIGH_WATER) {
			/* POLLIN says the peer is still sending; we are the side not reading.
			 * Without this the silence timeout above dropped a healthy
			 * connection whenever a long menu filled the queue. */
			nl_now(&nl.last_rx);
			if (!nl.backpressure) {
				nl.backpressure = true;
				nl_log("queue at %u/%u - applying backpressure\n", queued, QUEUE_SIZE);
			}
			usleep(2000);
			continue;
		}
		if (nl.backpressure) {
			nl.backpressure = false;
			nl_log("queue drained to %u - resuming\n", queued);
		}

		NetLinkHeader hdr;
		const char* why = "header read failed";
		if (!read_all_why(nl.fd, &hdr, sizeof(hdr), TIMEOUT_MS, &why)) {
			drop_connection(why);
			continue;
		}

		uint16_t size = ntohs(hdr.size);
		/* Only a core's link packet may be larger, and only up to
		 * NETLINK_MAX_DATA (NPF_BIG_PACKETS; a peer without it never sends
		 * one). */
		if (size > (hdr.cmd == CMD_DATA ? NETLINK_MAX_DATA : NETLINK_MAX_PACKET)) {
			nl_log("oversized packet (%u bytes)\n", size);
			drop_connection("framing lost");
			continue;
		}

		uint8_t buf[NETLINK_MAX_DATA];
		if (size && !read_all(nl.fd, buf, size, TIMEOUT_MS)) { drop_connection("payload read failed"); continue; }

		nl_now(&nl.last_rx);

		if (!nl.peer_features_known) {
			/* A build with features sends them first; any other first frame
			 * is a legacy peer's. */
			uint32_t f = 0;
			if (hdr.cmd == CMD_FEATURES && size >= 4) {
				memcpy(&f, buf, 4);
				f = ntohl(f);
			}
			pthread_mutex_lock(&nl.lock);
			nl.peer_features = f;
			nl.features = f & local_features();
			nl.peer_features_known = true;
			if (!nl.inet && (nl.features & NPF_UDP_REDUNDANCY8)) nl.redundancy = UDP_REDUNDANCY_MAX;
			pthread_mutex_unlock(&nl.lock);
			nl_log("peer features %08x%s (ours %08x)\n", f,
			       hdr.cmd == CMD_FEATURES ? "" : ", a legacy build", local_features());
		}
		if (hdr.cmd == CMD_FEATURES) continue;

		if (hdr.cmd == CMD_PAUSE || hdr.cmd == CMD_RESUME) {
			pthread_mutex_lock(&nl.lock);
			nl.peer_paused = (hdr.cmd == CMD_PAUSE);
			pthread_mutex_unlock(&nl.lock);
			if (hdr.cmd == CMD_PAUSE) {
				const char* why = (size && buf[0] == NETLINK_PAUSE_FRONTEND)
				                ? "frontend (menu/sleep)" : "unspecified";
				nl_log("peer paused: %s\n", why);
			} else {
				nl_log("peer resumed\n");
			}
		}

		/* Inputs normally arrive by UDP; TCP still carries them until
		 * the peer's endpoint is known, and the store is shared. */
		if (hdr.cmd == CMD_INPUT && (size == 8 || size == 12)) {
			store_peer_input(ntohl(*(uint32_t*)buf),
			                 ntohl(*(uint32_t*)(buf + 4)),
			                 size == 12 ? ntohl(*(uint32_t*)(buf + 8)) : 0);
		}

		if (hdr.cmd == CMD_INPUT_REQUEST && size == 4) {
			/* The peer lost every redundant copy of this frame. Resend
			 * it over TCP, where one copy is enough - and the frames
			 * after it too, up to a small window: loss that kills one
			 * frame outright is usually a burst that killed its
			 * neighbours, and recovering them one request per frame
			 * would cost a round trip each. Inputs this old that we
			 * no longer hold are simply not answered. */
			uint32_t f = ntohl(*(uint32_t*)buf);
			pthread_mutex_lock(&nl.lock);
			bool sent = true, any = false;
			for (uint32_t k = 0; k < 32 && sent; k++) {
				unsigned slot = (f + k) % INPUT_RING;
				if (!nl.tx_sent[slot].valid || nl.tx_sent[slot].frame != f + k)
					break;
				uint32_t payload[3] = { htonl(f + k), htonl(nl.tx_sent[slot].value),
				                        htonl(nl.tx_sent[slot].analog) };
				sent = nl.connected &&
				       send_framed(CMD_INPUT, payload, wide_inputs_locked() ? 12 : 8,
				                   NetLink_localClientId());
				any = any || sent;
			}
			pthread_mutex_unlock(&nl.lock);
			if (any && sent) nl_log("resent input frame %u on request\n", f);
			if (any && !sent && nl.connected) drop_connection("input resend failed");
		}

		if (hdr.cmd == CMD_UDP_ENDPOINT && size == 8) {
			pthread_mutex_lock(&nl.lock);
			nl.peer_udp_port = (uint16_t)ntohl(*(uint32_t*)buf);
			nl.peer_udp_token = ntohl(*(uint32_t*)(buf + 4));
			pthread_mutex_unlock(&nl.lock);
			nl_log("peer UDP endpoint port=%u (input/hash off TCP)\n",
			       (unsigned)ntohl(*(uint32_t*)buf));
		}

		if (hdr.cmd == CMD_STATE_NACK && size == 4) {
			pthread_mutex_lock(&nl.lock);
			nl.resend_requested = true;
			pthread_mutex_unlock(&nl.lock);
			nl_log("peer could not rebuild a delta state - will resend it whole\n");
		}

		if (hdr.cmd == CMD_STATE && size > STATE_HEADER &&
		    ntohl(*(uint32_t*)(buf + 8)) == STATE_KIND_BASIS) {
			uint32_t total = ntohl(*(uint32_t*)buf);
			uint32_t off   = ntohl(*(uint32_t*)(buf + 4));
			size_t   n     = size - STATE_HEADER;
			pthread_mutex_lock(&nl.lock);
			if (total >= BASIS_HEADER && total <= NETLINK_MAX_STATE / 64 && off <= total &&
			    n <= total - off) {
				if (off == 0) {
					free(nl.basis_rx);
					nl.basis_rx = malloc(total);
					nl.basis_rx_len = nl.basis_rx ? total : 0;
					nl.basis_rx_have = 0;
				}
				if (nl.basis_rx && nl.basis_rx_len == total && off == nl.basis_rx_have) {
					memcpy(nl.basis_rx + off, buf + STATE_HEADER, n);
					nl.basis_rx_have += n;
					if (nl.basis_rx_have >= total) {
						free(nl.peer_basis);
						nl.peer_basis = nl.basis_rx;
						nl.peer_basis_len = total;
						nl.basis_rx = NULL;
						nl.basis_rx_len = nl.basis_rx_have = 0;
					}
				}
			}
			pthread_mutex_unlock(&nl.lock);
		} else if (hdr.cmd == CMD_STATE && size > STATE_HEADER) {
			uint32_t total = ntohl(*(uint32_t*)buf);
			uint32_t off   = ntohl(*(uint32_t*)(buf + 4));
			uint32_t kind  = ntohl(*(uint32_t*)(buf + 8));
			size_t   n     = size - STATE_HEADER;

			pthread_mutex_lock(&nl.lock);
			bool valid = total != 0 && total <= NETLINK_MAX_STATE &&
			             off <= total && n <= total - off;
			if (!valid) {
				nl_log("bad state chunk (total=%u off=%u n=%zu) - ignoring\n", total, off, n);
			} else if (off == 0) {
				/* A new transfer starts. Anything half-received is abandoned; a
				 * transfer that already completed is safe on the done queue. */
				free(nl.state_buf);
				nl.state_buf = malloc(total);
				nl.state_len = nl.state_buf ? total : 0;
				nl.state_have = 0;
				nl.state_kind = kind;
			}
			if (valid && nl.state_buf && nl.state_len == total &&
			    nl.state_kind == kind && off == nl.state_have) {
				memcpy(nl.state_buf + off, buf + STATE_HEADER, n);
				nl.state_have += n;
				if (nl.state_have >= total) {
					if (total >= 65536) nl_log("state in: %u bytes (kind=%u)\n", total, kind);
					if (!push_state_locked(nl.state_buf, total, kind)) {
						nl_log("state queue full - dropping a %u-byte kind=%u transfer\n",
						       total, kind);
						free(nl.state_buf);
					}
					nl.state_buf = NULL;
					nl.state_len = nl.state_have = 0;
				}
			} else if (valid && nl.state_buf) {
				nl_log("out-of-order state chunk (wanted=%zu/kind=%u got=%u/kind=%u)"
				       " - discarding\n", nl.state_have, nl.state_kind, off, kind);
				free(nl.state_buf);
				nl.state_buf = NULL;
				nl.state_len = nl.state_have = 0;
			}
			pthread_mutex_unlock(&nl.lock);
		}

		if (hdr.cmd == CMD_RTT_PROBE && size == 4) {
			/* Test hook: this process never answers its first probe, as a
			 * peer can miss one while it is still connecting. */
			if (__builtin_expect(nl.test_drop_first_echo && !nl.test_drop_first_echo_tcp_done, 0)) {
				nl.test_drop_first_echo_tcp_done = true;
				goto rtt_probe_done;
			}
			/* Echo verbatim and immediately - this runs on the worker thread, so
			 * the turnaround does not wait on the frontend and the number stays
			 * a measure of the link rather than of the peer's frame loop. */
			pthread_mutex_lock(&nl.lock);
			bool sent = nl.connected &&
			            send_framed(CMD_RTT_ECHO, buf, 4, NetLink_localClientId());
			pthread_mutex_unlock(&nl.lock);
			if (!sent && nl.connected) drop_connection("rtt echo send failed");
		}
		rtt_probe_done:

		if (hdr.cmd == CMD_RTT_ECHO && size == 4) note_rtt_echo(ntohl(*(uint32_t*)buf), false);

		if (hdr.cmd == CMD_LINK_VERDICT && size == 8) {
			pthread_mutex_lock(&nl.lock);
			nl.link_verdict_can_pair = ntohl(*(uint32_t*)buf) != 0;
			nl.link_verdict_reason = ntohl(*(uint32_t*)(buf + 4));
			nl.link_verdict_ready = true;
			pthread_mutex_unlock(&nl.lock);
		}

		/* Hashes normally arrive by UDP; TCP still carries them until
		 * the peer's endpoint is known, and the store is shared. */
		if (hdr.cmd == CMD_HASH && size == 8) {
			store_peer_hash(ntohl(*(uint32_t*)buf),
			                ntohl(*(uint32_t*)(buf + 4)));
		}

		if (hdr.cmd == CMD_RESYNC_REQUEST && size == 4) {
			pthread_mutex_lock(&nl.lock);
			nl.resync_request_frame = ntohl(*(uint32_t*)buf);
			nl.resync_request_ready = true;
			pthread_mutex_unlock(&nl.lock);
		}

		if (hdr.cmd == CMD_RESYNC_BEGIN && size == 12) {
			pthread_mutex_lock(&nl.lock);
			nl.resync_begin_epoch = ntohl(*(uint32_t*)buf);
			nl.resync_begin_frame = ntohl(*(uint32_t*)(buf + 4));
			uint32_t word = ntohl(*(uint32_t*)(buf + 8));
			uint32_t kind = word & 0xffu;
			nl.resync_begin_kind = kind == NETLINK_RECOVERY_RESET ? NETLINK_RECOVERY_RESET
			                     : kind == NETLINK_RECOVERY_SYNC_LOCKSTEP ? NETLINK_RECOVERY_SYNC_LOCKSTEP
			                     : kind == NETLINK_RECOVERY_SYNC_ROLLBACK ? NETLINK_RECOVERY_SYNC_ROLLBACK
			                     : NETLINK_RECOVERY_SYNC;
			nl.resync_begin_arg = word >> 8;
			nl.resync_begin_ready = true;
			/* BEGIN owns the state stream which follows it: anything still
			 * queued or half-received belongs to an abandoned attempt. */
			clear_states_locked();
			pthread_mutex_unlock(&nl.lock);
		}

		if (hdr.cmd == CMD_RESYNC_ACK && size == 8) {
			pthread_mutex_lock(&nl.lock);
			nl.resync_ack_epoch = ntohl(*(uint32_t*)buf);
			nl.resync_ack_loaded = ntohl(*(uint32_t*)(buf + 4)) != 0;
			nl.resync_ack_ready = true;
			pthread_mutex_unlock(&nl.lock);
		}

		if (hdr.cmd == CMD_DELAY_SWITCH && size == 8) {
			pthread_mutex_lock(&nl.lock);
			nl.switch_frame = ntohl(*(uint32_t*)buf);
			nl.switch_delay = ntohl(*(uint32_t*)(buf + 4));
			nl.switch_ready = true;
			pthread_mutex_unlock(&nl.lock);
		}

		if (hdr.cmd == CMD_DELAY_SWITCH_ACK && size == 8) {
			pthread_mutex_lock(&nl.lock);
			nl.switch_ack_frame = ntohl(*(uint32_t*)buf);
			nl.switch_ack_ok = ntohl(*(uint32_t*)(buf + 4)) != 0;
			nl.switch_ack_ready = true;
			pthread_mutex_unlock(&nl.lock);
		}

		if (hdr.cmd == CMD_RESYNC_COMMIT && size == 4) {
			pthread_mutex_lock(&nl.lock);
			nl.resync_commit_epoch = ntohl(*(uint32_t*)buf);
			nl.resync_commit_ready = true;
			pthread_mutex_unlock(&nl.lock);
		}

		if (hdr.cmd == CMD_SESSION_IDENTITY && size == 72) {
			pthread_mutex_lock(&nl.lock);
			memcpy(nl.peer_session_identity.rom_sha256, buf, 32);
			nl.peer_session_identity.mode = ntohl(*(uint32_t*)(buf + 32));
			nl.peer_session_identity.input_delay = ntohl(*(uint32_t*)(buf + 36));
			nl.peer_session_identity.core_identity = ntohl(*(uint32_t*)(buf + 40));
			nl.peer_session_identity.state_size = ntohl(*(uint32_t*)(buf + 44));
			nl.peer_session_identity.sram_size = ntohl(*(uint32_t*)(buf + 48));
			nl.peer_session_identity.rtc_size = ntohl(*(uint32_t*)(buf + 52));
			nl.peer_session_identity.rom_size = ntohl(*(uint32_t*)(buf + 56));
			nl.peer_session_identity.wall_clock_utc =
				((uint64_t)ntohl(*(uint32_t*)(buf + 60)) << 32) |
				ntohl(*(uint32_t*)(buf + 64));
			nl.peer_session_identity.rom_crc32 = ntohl(*(uint32_t*)(buf + 68));
			nl.peer_session_identity_ready = true;
			pthread_mutex_unlock(&nl.lock);
		}

		if (hdr.cmd == CMD_SESSION_OPTIONS) {
			pthread_mutex_lock(&nl.lock);
			memcpy(nl.peer_options, buf, size);
			nl.peer_options[size] = '\0';
			nl.peer_options_len = size;
			nl.peer_options_ready = true;
			pthread_mutex_unlock(&nl.lock);
		}

		if (hdr.cmd == CMD_CHECKPOINT_ACK && size == 12) {
			pthread_mutex_lock(&nl.lock);
			nl.checkpoint_ack_frame = ntohl(*(uint32_t*)buf);
			nl.checkpoint_ack_hash = ntohl(*(uint32_t*)(buf + 4));
			nl.checkpoint_ack_matched = ntohl(*(uint32_t*)(buf + 8)) != 0;
			nl.checkpoint_ack_ready = true;
			pthread_mutex_unlock(&nl.lock);
		}

		if (hdr.cmd == CMD_DATA && size) {
			pthread_mutex_lock(&nl.lock);
			nl.rx_count++;
			queue_push(buf, size);
			pthread_mutex_unlock(&nl.lock);
		}
		/* CMD_PING needs no handling beyond refreshing last_rx above. */
	}

	drop_connection("worker stopping");
	return NULL;
}

//////////////////////////////////////////////////////////////////////////////
// public
//////////////////////////////////////////////////////////////////////////////

bool NetLink_start(void) {
	if (!nl.configured || nl.running) return false;

	setup_udp();
	nl.running = true;
	if (pthread_create(&nl.thread, NULL, worker, NULL) != 0) {
		nl_log("could not start worker thread\n");
		nl.running = false;
		return false;
	}
	return true;
}

void NetLink_stop(void) {
	if (!nl.running) return;

	nl.running = false;
	pthread_join(nl.thread, NULL);

	if (nl.listen_fd >= 0) { close(nl.listen_fd); nl.listen_fd = -1; }
	pthread_mutex_lock(&nl.send_lock);
	if (nl.fd >= 0)        { close(nl.fd);        nl.fd = -1; }
	pthread_mutex_unlock(&nl.send_lock);
	if (nl.udp_fd >= 0)    { close(nl.udp_fd);    nl.udp_fd = -1; }
	if (nl.inet) Inet_shutdown();   /* the worker has joined; nothing else uses inet */
	nl.connected = false;

	if (nl.dropped) nl_log("%u packet(s) were dropped this session\n", nl.dropped);
}

void NetLink_markFrame(void) {
	nl_now(&nl.last_run);
}

void NetLink_setCoreRunning(bool running) {
	nl.core_running = running;
	if (!running) nl_now(&nl.last_run);
}

bool NetLink_isPeerPaused(void) {
	pthread_mutex_lock(&nl.lock);
	bool p = nl.peer_paused;
	/* A live peer may legitimately remain in its menu indefinitely. The worker
	 * keeps exchanging heartbeats while both frontends are paused, and
	 * drop_connection() clears this flag if the process/device actually dies.
	 * A time-based forced resume ran a link core alone after 30 seconds, broke
	 * Gambatte's separate serial socket, and made two-menu resume unrecoverable. */
	pthread_mutex_unlock(&nl.lock);
	return p;
}

bool NetLink_isConnected(void) {
	pthread_mutex_lock(&nl.lock);
	bool c = nl.connected;
	pthread_mutex_unlock(&nl.lock);
	return c;
}

bool NetLink_consumeConnectEvent(void) {
	pthread_mutex_lock(&nl.lock);
	bool e = nl.connect_event;
	nl.connect_event = false;
	pthread_mutex_unlock(&nl.lock);
	return e;
}

bool NetLink_consumeDisconnectEvent(void) {
	pthread_mutex_lock(&nl.lock);
	bool e = nl.disconnect_event;
	nl.disconnect_event = false;
	pthread_mutex_unlock(&nl.lock);
	return e;
}

uint32_t NetLink_connectionGeneration(void) {
	pthread_mutex_lock(&nl.lock);
	uint32_t generation = nl.connection_generation;
	pthread_mutex_unlock(&nl.lock);
	return generation;
}

//////////////////////////////////////////////////////////////////////////////
// shared-screen netplay
//////////////////////////////////////////////////////////////////////////////

static void reset_timeline_locked(void) {
	memset(nl.inputs, 0, sizeof(nl.inputs));
	nl.inputs_newest = 0;
	nl.inputs_any = false;
	nl.req_pending = false;
	/* A new timeline must not re-send the old one's redundant entries. */
	memset(nl.tx_inputs, 0, sizeof(nl.tx_inputs));
	memset(nl.tx_hashes, 0, sizeof(nl.tx_hashes));
	memset(nl.tx_sent, 0, sizeof(nl.tx_sent));
	nl.req_pending = false;
	nl.peer_hash_head = nl.peer_hash_count = 0;
	nl.checkpoint_ack_ready = false;
}

void NetLink_resetTimeline(void) {
	pthread_mutex_lock(&nl.lock);
	reset_timeline_locked();
	pthread_mutex_unlock(&nl.lock);
}

void NetLink_resetSync(void) {
	pthread_mutex_lock(&nl.lock);
	reset_timeline_locked();
	clear_states_locked();
	nl.resync_request_ready = nl.resync_begin_ready = false;
	nl.resync_ack_ready = nl.resync_commit_ready = false;
	/* Deliberately not the peer identity or the link verdict. Both peers detect
	 * a new connection at different moments - the client is connected as soon as
	 * connect() returns, the host only once its greeting completes - so the peer
	 * can legitimately have sent its identity before this side gets here.
	 * Discarding it strands both. Staleness is handled where it belongs, at
	 * drop_connection(): anything from the connection that just died is cleared
	 * before the next one can deliver anything. */
	pthread_mutex_unlock(&nl.lock);
}

/* Every framed send has the same failure semantics. A partial control/state
 * transaction cannot be repaired on the same byte stream; close it and let the
 * next connection generation start from a clean identity/state handshake.
 *
 * Release nl.lock before writing so a slow/congested TCP send (e.g. a multi-MB
 * state transfer) never blocks the worker thread from draining UDP inputs or
 * echoing RTT probes. send_lock still serializes framing and fd lifetime. */
static bool send_command(uint8_t cmd, const void* data, size_t len) {
	pthread_mutex_lock(&nl.lock);
	bool connected = nl.connected;
	int fd = nl.fd;
	uint16_t client_id = NetLink_localClientId();
	if (!connected || fd < 0) {
		pthread_mutex_unlock(&nl.lock);
		return false;
	}
	pthread_mutex_lock(&nl.send_lock);
	pthread_mutex_unlock(&nl.lock);

	bool ok = write_framed(fd, cmd, data, len, client_id);
	pthread_mutex_unlock(&nl.send_lock);

	if (ok) {
		pthread_mutex_lock(&nl.lock);
		if (nl.connected && nl.fd == fd) nl_now(&nl.last_tx);
		pthread_mutex_unlock(&nl.lock);
	} else {
		drop_connection("protocol send failed");
	}
	return ok;
}

bool NetLink_sendInput(uint32_t frame, uint32_t buttons) {
	return send_expiring(CMD_INPUT, frame, buttons, 0);
}

bool NetLink_sendInputAnalog(uint32_t frame, uint32_t buttons, uint32_t analog) {
	return send_expiring(CMD_INPUT, frame, buttons, analog);
}

/* A request may reach a slower peer before it produces the input. Keep
 * repeating until that exact frame arrives, as internet sessions do. */
bool NetLink_requestInput(uint32_t frame) {
	pthread_mutex_lock(&nl.lock);
	if (!nl.connected) { pthread_mutex_unlock(&nl.lock); return false; }
	unsigned slot = frame % INPUT_RING;
	if (nl.inputs[slot].valid && nl.inputs[slot].frame == frame) {
		pthread_mutex_unlock(&nl.lock);
		return true;
	}
	nl.req_frame = frame;
	nl.req_pending = true;
	nl_now(&nl.req_sent);
	/* Internet: by datagram first, repeated by the worker until it arrives;
	 * the stream request below stays as the backstop. */
	if (nl.inet) send_input_request_dgram_locked(frame);
	pthread_mutex_unlock(&nl.lock);
	uint32_t wire = htonl(frame);
	if (!send_command(CMD_INPUT_REQUEST, &wire, sizeof(wire))) return false;
	nl_log("requested missing input frame %u\n", frame);
	return true;
}

bool NetLink_getRemoteInput(uint32_t frame, uint32_t* buttons) {
	return NetLink_getRemoteInputAnalog(frame, buttons, NULL);
}

bool NetLink_getRemoteInputAnalog(uint32_t frame, uint32_t* buttons, uint32_t* analog) {
	pthread_mutex_lock(&nl.lock);
	unsigned slot = frame % INPUT_RING;
	bool ok = nl.inputs[slot].valid && nl.inputs[slot].frame == frame;
	if (ok && buttons) *buttons = nl.inputs[slot].buttons;
	if (ok && analog) *analog = nl.inputs[slot].analog;
	pthread_mutex_unlock(&nl.lock);
	return ok;
}

bool NetLink_remoteInputNewest(uint32_t* frame) {
	pthread_mutex_lock(&nl.lock);
	bool ok = nl.inputs_any;
	if (ok && frame) *frame = nl.inputs_newest;
	pthread_mutex_unlock(&nl.lock);
	return ok;
}

static bool send_state_chunks(uint32_t kind, const void* data, size_t len);

/* Send a payload whole, deflated when that is worth it. `kind` may carry
 * STATE_DELTA; the deflate flag is ours to add. */
static bool send_payload(uint32_t kind, const void* data, size_t len) {
	if (len >= STATE_DEFLATE_MIN) {
		uLongf packed = compressBound(len);
		uint8_t* out = malloc(4 + packed);
		if (out && compress2(out + 4, &packed, data, len, 1) == Z_OK && packed + 4 < len) {
			uint32_t raw = htonl((uint32_t)len);
			memcpy(out, &raw, 4);
			nl_log("state kind=%u deflated %zu -> %lu bytes\n", (unsigned)(kind & ~STATE_FLAGS),
			       len, (unsigned long)packed + 4);
			bool ok = send_state_chunks(kind | STATE_DEFLATED, out, packed + 4);
			free(out);
			return ok;
		}
		free(out);
	}
	return send_state_chunks(kind, data, len);
}

/* The delta of `data` against the peer's hashed basis, or NULL when there is
 * no usable basis or the delta would not be much smaller than the whole. */
static uint8_t* build_delta(const uint8_t* data, size_t len, const uint8_t* basis,
                            size_t basis_payload, size_t* out_len,
                            uint32_t* out_blocks, uint32_t* out_total_blocks) {
	if (basis_payload < BASIS_HEADER) return NULL;
	uint32_t id    = ntohl(*(const uint32_t*)basis);
	uint32_t total = ntohl(*(const uint32_t*)(basis + 4));
	uint32_t block = ntohl(*(const uint32_t*)(basis + 8));
	uint32_t count = ntohl(*(const uint32_t*)(basis + 12));
	if (total != len || block != DELTA_BLOCK || !count ||
	    count != (len + DELTA_BLOCK - 1) / DELTA_BLOCK ||
	    basis_payload != BASIS_HEADER + (size_t)count * 8) return NULL;

	uint8_t* changed = calloc(count, 1);
	if (!changed) return NULL;
	uint32_t differ = 0;
	size_t bytes = 0;
	for (uint32_t i = 0; i < count; i++) {
		size_t at = (size_t)i * DELTA_BLOCK, n = len - at < DELTA_BLOCK ? len - at : DELTA_BLOCK;
		uint64_t theirs;
		memcpy(&theirs, basis + BASIS_HEADER + (size_t)i * 8, 8);
		if (block_hash(data + at, n) != theirs) {
			changed[i] = 1;
			differ++;
			bytes += 4 + n;
		}
	}
	*out_blocks = differ;
	*out_total_blocks = count;
	if (DELTA_HEADER + 4 + bytes >= len / 2) { free(changed); return NULL; }   /* mostly changed: send it whole */

	uint8_t* out = malloc(DELTA_HEADER + 4 + bytes);
	if (!out) { free(changed); return NULL; }
	uint32_t hdr[3] = { htonl(id), htonl((uint32_t)len), htonl(DELTA_BLOCK) };
	memcpy(out, hdr, 12);
	memset(out + 12, 0, 4);
	Sha256 sha;
	sha256_init(&sha);
	sha256_update(&sha, data, len);
	sha256_final(&sha, out + 16);
	uint32_t wire = htonl(differ);
	memcpy(out + DELTA_HEADER, &wire, 4);
	uint8_t* w = out + DELTA_HEADER + 4;
	for (uint32_t i = 0; i < count; i++) {
		if (!changed[i]) continue;
		size_t at = (size_t)i * DELTA_BLOCK, n = len - at < DELTA_BLOCK ? len - at : DELTA_BLOCK;
		uint32_t index = htonl(i);
		memcpy(w, &index, 4);
		memcpy(w + 4, data + at, n);
		w += 4 + n;
	}
	free(changed);
	*out_len = (size_t)(w - out);
	return out;
}

bool NetLink_sendState(NetLinkStateKind kind, const void* data, size_t len) {
	if (!len || len > NETLINK_MAX_STATE) return false;
	if (kind == NETLINK_STATE_AUTHORITATIVE) {
		/* The peer's basis describes the state it held when it asked; it is
		 * good for this one transfer only. */
		pthread_mutex_lock(&nl.lock);
		uint8_t* basis = nl.peer_basis;
		size_t basis_len = nl.peer_basis_len;
		nl.peer_basis = NULL;
		nl.peer_basis_len = 0;
		pthread_mutex_unlock(&nl.lock);
		if (basis) {
			size_t delta_len = 0;
			uint32_t differ = 0, blocks = 0;
			uint8_t* delta = build_delta(data, len, basis, basis_len, &delta_len, &differ, &blocks);
			free(basis);
			uint8_t* copy = delta ? malloc(len) : NULL;
			if (delta && copy) {
				memcpy(copy, data, len);
				pthread_mutex_lock(&nl.lock);
				free(nl.resend_buf);
				nl.resend_buf = copy;
				nl.resend_len = len;
				nl.resend_kind = (uint32_t)kind;
				nl.resend_requested = false;
				pthread_mutex_unlock(&nl.lock);
				nl_log("state kind=%u as a delta: %u of %u blocks differ, %zu of %zu bytes\n",
				       (unsigned)kind, differ, blocks, delta_len, len);
				bool ok = send_payload((uint32_t)kind | STATE_DELTA, delta, delta_len);
				free(delta);
				return ok;
			}
			free(copy);
			if (blocks)
				nl_log("state kind=%u: %u of %u blocks differ from the peer's - sending it whole\n",
				       (unsigned)kind, differ, blocks);
			free(delta);
		}
	}
	return send_payload((uint32_t)kind, data, len);
}

bool NetLink_setStateBasis(NetLinkStateKind kind, const void* data, size_t len) {
	if (kind != NETLINK_STATE_AUTHORITATIVE || !len || len > NETLINK_MAX_STATE) return false;
	if (nl.test_no_delta) return false;   /* test hook: the whole-state path */
	uint32_t count = (uint32_t)((len + DELTA_BLOCK - 1) / DELTA_BLOCK);
	size_t msg_len = BASIS_HEADER + (size_t)count * 8;
	uint8_t* msg = malloc(msg_len);
	uint8_t* copy = malloc(len);
	if (!msg || !copy) { free(msg); free(copy); return false; }
	memcpy(copy, data, len);
	for (uint32_t i = 0; i < count; i++) {
		size_t at = (size_t)i * DELTA_BLOCK, n = len - at < DELTA_BLOCK ? len - at : DELTA_BLOCK;
		uint64_t h = block_hash((const uint8_t*)data + at, n);
		memcpy(msg + BASIS_HEADER + (size_t)i * 8, &h, 8);
	}
	/* Test hook: keep bytes the hashes do not describe, so the rebuilt state
	 * fails its check and the full-resend path runs. */
	if (nl.test_stale_basis) copy[len / 2] ^= 0xFF;

	pthread_mutex_lock(&nl.lock);
	uint32_t id = ++nl.basis_seq;
	if (!id) id = ++nl.basis_seq;
	free(nl.basis_buf);
	nl.basis_buf = copy;
	nl.basis_len = len;
	nl.basis_id = id;
	pthread_mutex_unlock(&nl.lock);

	uint32_t hdr[4] = { htonl(id), htonl((uint32_t)len), htonl(DELTA_BLOCK), htonl(count) };
	memcpy(msg, hdr, BASIS_HEADER);
	bool ok = send_state_chunks(STATE_KIND_BASIS, msg, msg_len);
	free(msg);
	if (ok) nl_log("sent block hashes of our state (%u blocks) for a delta transfer\n", count);
	return ok;
}

void NetLink_serviceStateResend(void) {
	pthread_mutex_lock(&nl.lock);
	bool want = nl.resend_requested && nl.resend_buf;
	uint8_t* buf = want ? nl.resend_buf : NULL;
	size_t len = nl.resend_len;
	uint32_t kind = nl.resend_kind;
	if (want) {
		nl.resend_buf = NULL;
		nl.resend_len = 0;
		nl.resend_requested = false;
	}
	pthread_mutex_unlock(&nl.lock);
	if (!buf) return;
	nl_log("resending state kind=%u whole after a failed delta\n", (unsigned)kind);
	send_payload(kind, buf, len);
	free(buf);
}

/* Rebuild the sender's state from our basis and a delta. NULL on any
 * mismatch; the caller asks for the whole state. */
static uint8_t* apply_delta(const uint8_t* d, size_t dlen, size_t* out_len) {
	if (dlen < DELTA_HEADER + 4) return NULL;
	uint32_t id    = ntohl(*(const uint32_t*)d);
	uint32_t total = ntohl(*(const uint32_t*)(d + 4));
	uint32_t block = ntohl(*(const uint32_t*)(d + 8));
	uint32_t count = ntohl(*(const uint32_t*)(d + DELTA_HEADER));

	pthread_mutex_lock(&nl.lock);
	uint8_t* out = NULL;
	if (nl.basis_buf && nl.basis_id == id && nl.basis_len == total && block == DELTA_BLOCK) {
		out = nl.basis_buf;           /* rebuilt in place: the basis is spent */
		nl.basis_buf = NULL;
		nl.basis_len = 0;
		nl.basis_id = 0;
	}
	pthread_mutex_unlock(&nl.lock);
	if (!out) {
		nl_log("delta state is against a basis we no longer hold\n");
		return NULL;
	}

	const uint8_t* p = d + DELTA_HEADER + 4;
	const uint8_t* end = d + dlen;
	uint32_t blocks = (total + DELTA_BLOCK - 1) / DELTA_BLOCK;
	for (uint32_t k = 0; k < count; k++) {
		if (end - p < 4) { free(out); return NULL; }
		uint32_t i = ntohl(*(const uint32_t*)p);
		if (i >= blocks) { free(out); return NULL; }
		size_t at = (size_t)i * DELTA_BLOCK, n = total - at < DELTA_BLOCK ? total - at : DELTA_BLOCK;
		if ((size_t)(end - p) < 4 + n) { free(out); return NULL; }
		memcpy(out + at, p + 4, n);
		p += 4 + n;
	}
	uint8_t got[32];
	Sha256 sha;
	sha256_init(&sha);
	sha256_update(&sha, out, total);
	sha256_final(&sha, got);
	if (p != end || memcmp(got, d + 16, 32)) {
		nl_log("delta state did not rebuild exactly (%u blocks applied)\n", count);
		free(out);
		return NULL;
	}
	nl_log("rebuilt state from our basis and %u changed blocks\n", count);
	*out_len = total;
	return out;
}

static bool send_state_chunks(uint32_t kind, const void* data, size_t len) {
	const uint8_t* p = data;
	for (size_t off = 0; off < len; off += STATE_CHUNK) {
		size_t n = len - off;
		if (n > STATE_CHUNK) n = STATE_CHUNK;

		uint8_t pkt[STATE_HEADER + STATE_CHUNK];
		uint32_t hdr[3] = { htonl((uint32_t)len), htonl((uint32_t)off), htonl(kind) };
		memcpy(pkt, hdr, STATE_HEADER);
		memcpy(pkt + STATE_HEADER, p + off, n);

		bool ok = send_command(CMD_STATE, pkt, n + STATE_HEADER);
		if (!ok) return false;
	}
	return true;
}

/* Both figures, because they answer different questions. The median describes
 * what the link usually does and is the honest thing to log. The maximum is
 * what an input-delay window has to survive: a budget sized to the median of an
 * access-point link is blown by every spike, which is measurable as a stall
 * share rather than as latency. */
bool NetLink_rttStats(uint32_t* median_us, uint32_t* max_us, unsigned* samples) {
	uint32_t sorted[RTT_SAMPLES];
	unsigned n;
	pthread_mutex_lock(&nl.lock);
	n = nl.rtt_count;
	memcpy(sorted, nl.rtt_us, sizeof(sorted));
	pthread_mutex_unlock(&nl.lock);
	if (samples) *samples = n;
	if (!n) return false;
	for (unsigned i = 1; i < n; i++) {
		uint32_t v = sorted[i];
		unsigned j = i;
		while (j && sorted[j - 1] > v) { sorted[j] = sorted[j - 1]; j--; }
		sorted[j] = v;
	}
	if (median_us) *median_us = sorted[n / 2];
	if (max_us) *max_us = sorted[n - 1];
	return true;
}

bool NetLink_rttPercentile(unsigned pct, uint32_t* us, unsigned* samples) {
	uint32_t sorted[RTT_SAMPLES];
	unsigned n;
	pthread_mutex_lock(&nl.lock);
	n = nl.rtt_count;
	memcpy(sorted, nl.rtt_us, sizeof(sorted));
	pthread_mutex_unlock(&nl.lock);
	if (samples) *samples = n;
	if (!n) return false;
	for (unsigned i = 1; i < n; i++) {
		uint32_t v = sorted[i];
		unsigned j = i;
		while (j && sorted[j - 1] > v) { sorted[j] = sorted[j - 1]; j--; }
		sorted[j] = v;
	}
	unsigned rank = (pct * n + 99) / 100;   /* nearest rank */
	if (rank < 1) rank = 1;
	if (rank > n) rank = n;
	if (us) *us = sorted[rank - 1];
	return true;
}

bool NetLink_sendLinkVerdict(bool can_pair, uint32_t reason) {
	uint32_t wire[2] = { htonl(can_pair ? 1u : 0u), htonl(reason) };
	return send_command(CMD_LINK_VERDICT, wire, sizeof(wire));
}

bool NetLink_takeLinkVerdict(bool* can_pair, uint32_t* reason) {
	pthread_mutex_lock(&nl.lock);
	bool ok = nl.link_verdict_ready;
	if (ok) {
		if (can_pair) *can_pair = nl.link_verdict_can_pair;
		if (reason) *reason = nl.link_verdict_reason;
		nl.link_verdict_ready = false;
	}
	pthread_mutex_unlock(&nl.lock);
	return ok;
}

/* Kinds keep the two bootstrap transfers apart even if they arrive back to
 * back: a payload of the wrong kind stays queued rather than being handed to a
 * caller that would reject it and fail the session. */
bool NetLink_takeState(NetLinkStateKind kind, void** data, size_t* len) {
	uint32_t stored = 0;
	pthread_mutex_lock(&nl.lock);
	bool ok = nl.state_done_count &&
	          (nl.state_done[nl.state_done_head].kind & ~STATE_FLAGS) == (uint32_t)kind;
	if (ok) {
		stored = nl.state_done[nl.state_done_head].kind;
		*data = nl.state_done[nl.state_done_head].buf;
		*len  = nl.state_done[nl.state_done_head].len;
		nl.state_done[nl.state_done_head].buf = NULL;
		nl.state_done_head = (nl.state_done_head + 1) % STATE_QUEUE;
		nl.state_done_count--;
	}
	pthread_mutex_unlock(&nl.lock);
	if (!ok) return false;

	if (stored & STATE_DEFLATED) {
		/* Inflated here, on the emulator thread, so the receive thread never
		 * holds the lock through it. A stream that does not inflate to exactly
		 * the size it announced is dropped like any other bad transfer. */
		uint8_t* packed = *data;
		uint32_t raw = 0;
		uint8_t* out = NULL;
		if (*len > 4) {
			memcpy(&raw, packed, 4);
			raw = ntohl(raw);
		}
		uLongf got = raw;
		if (raw && raw <= NETLINK_MAX_STATE && (out = malloc(raw)) &&
		    uncompress(out, &got, packed + 4, *len - 4) == Z_OK && got == raw) {
			free(packed);
			*data = out;
			*len = raw;
		} else {
			nl_log("deflated state kind=%u did not inflate - dropping\n", (unsigned)kind);
			free(out);
			free(packed);
			*data = NULL;
			*len = 0;
			if (stored & STATE_DELTA) goto ask_whole;
			return false;
		}
	}
	if (!(stored & STATE_DELTA)) return true;

	size_t whole = 0;
	uint8_t* rebuilt = apply_delta(*data, *len, &whole);
	free(*data);
	*data = NULL;
	*len = 0;
	if (rebuilt) {
		*data = rebuilt;
		*len = whole;
		return true;
	}
ask_whole:;
	uint32_t wire = htonl((uint32_t)kind);
	send_command(CMD_STATE_NACK, &wire, sizeof(wire));
	return false;
}

bool NetLink_sendHash(uint32_t frame, uint32_t hash) {
	return send_expiring(CMD_HASH, frame, hash, 0);
}

bool NetLink_sendSessionIdentity(const NetLinkSessionIdentity* identity) {
	uint8_t wire[72];
	memcpy(wire, identity->rom_sha256, 32);
	uint32_t v = htonl(identity->mode); memcpy(wire + 32, &v, 4);
	v = htonl(identity->input_delay); memcpy(wire + 36, &v, 4);
	v = htonl(identity->core_identity); memcpy(wire + 40, &v, 4);
	v = htonl(identity->state_size); memcpy(wire + 44, &v, 4);
	v = htonl(identity->sram_size); memcpy(wire + 48, &v, 4);
	v = htonl(identity->rtc_size); memcpy(wire + 52, &v, 4);
	v = htonl(identity->rom_size); memcpy(wire + 56, &v, 4);
	/* Split rather than sent as a 64-bit field: everything else on this wire is
	 * a pair of 32-bit halves in network order, and a clock is not worth being
	 * the one place that needs a htonll. */
	v = htonl((uint32_t)(identity->wall_clock_utc >> 32)); memcpy(wire + 60, &v, 4);
	v = htonl((uint32_t)identity->wall_clock_utc); memcpy(wire + 64, &v, 4);
	v = htonl(identity->rom_crc32); memcpy(wire + 68, &v, 4);
	return send_command(CMD_SESSION_IDENTITY, wire, sizeof(wire));
}

bool NetLink_takeSessionIdentity(NetLinkSessionIdentity* identity) {
	pthread_mutex_lock(&nl.lock);
	bool ok = nl.peer_session_identity_ready;
	if (ok) { *identity = nl.peer_session_identity; nl.peer_session_identity_ready = false; }
	pthread_mutex_unlock(&nl.lock);
	return ok;
}

bool NetLink_setSessionOptions(const char* text, size_t len) {
	if (len > NETLINK_MAX_PACKET) return false;
	pthread_mutex_lock(&nl.lock);
	memcpy(nl.local_options, text, len);
	nl.local_options[len] = '\0';
	nl.local_options_len = len;
	nl.local_options_set = true;
	bool connected = nl.connected;
	pthread_mutex_unlock(&nl.lock);
	return !connected || send_command(CMD_SESSION_OPTIONS, text, len);
}

bool NetLink_takeSessionOptions(char* out, size_t cap) {
	pthread_mutex_lock(&nl.lock);
	bool ok = nl.peer_options_ready && cap > nl.peer_options_len;
	if (ok) {
		memcpy(out, nl.peer_options, nl.peer_options_len + 1);
		nl.peer_options_ready = false;
	}
	pthread_mutex_unlock(&nl.lock);
	return ok;
}

bool NetLink_ackCheckpoint(uint32_t frame, uint32_t hash, bool matched) {
	uint32_t wire[3] = { htonl(frame), htonl(hash), htonl(matched ? 1u : 0u) };
	return send_command(CMD_CHECKPOINT_ACK, wire, sizeof(wire));
}

bool NetLink_takeCheckpointAck(uint32_t* frame, uint32_t* hash, bool* matched) {
	pthread_mutex_lock(&nl.lock);
	bool ok = nl.checkpoint_ack_ready;
	if (ok) {
		*frame = nl.checkpoint_ack_frame;
		*hash = nl.checkpoint_ack_hash;
		*matched = nl.checkpoint_ack_matched;
		nl.checkpoint_ack_ready = false;
	}
	pthread_mutex_unlock(&nl.lock);
	return ok;
}

bool NetLink_takeHash(uint32_t* frame, uint32_t* hash) {
	pthread_mutex_lock(&nl.lock);
	bool ok = nl.peer_hash_count != 0;
	if (ok) {
		*frame = nl.peer_hashes[nl.peer_hash_head].frame;
		*hash  = nl.peer_hashes[nl.peer_hash_head].hash;
		nl.peer_hash_head = (nl.peer_hash_head + 1) % HASH_RING;
		nl.peer_hash_count--;
	}
	pthread_mutex_unlock(&nl.lock);
	return ok;
}

static bool send_u32_control(uint8_t cmd, uint32_t value) {
	uint32_t wire = htonl(value);
	return send_command(cmd, &wire, sizeof(wire));
}

bool NetLink_requestResync(uint32_t frame) { return send_u32_control(CMD_RESYNC_REQUEST, frame); }
bool NetLink_commitResync(uint32_t epoch)  { return send_u32_control(CMD_RESYNC_COMMIT, epoch); }

bool NetLink_beginResync(uint32_t epoch, uint32_t resume_frame, NetLinkRecoveryKind kind, uint32_t arg) {
	uint32_t wire[3] = { htonl(epoch), htonl(resume_frame), htonl((uint32_t)kind | (arg << 8)) };
	return send_command(CMD_RESYNC_BEGIN, wire, sizeof(wire));
}

bool NetLink_ackResync(uint32_t epoch, bool loaded) {
	uint32_t wire[2] = { htonl(epoch), htonl(loaded ? 1u : 0u) };
	return send_command(CMD_RESYNC_ACK, wire, sizeof(wire));
}

bool NetLink_takeResyncRequest(uint32_t* frame) {
	pthread_mutex_lock(&nl.lock);
	bool ok = nl.resync_request_ready;
	if (ok) { *frame = nl.resync_request_frame; nl.resync_request_ready = false; }
	pthread_mutex_unlock(&nl.lock);
	return ok;
}

bool NetLink_takeResyncBegin(uint32_t* epoch, uint32_t* resume_frame, NetLinkRecoveryKind* kind, uint32_t* arg) {
	pthread_mutex_lock(&nl.lock);
	bool ok = nl.resync_begin_ready;
	if (ok) {
		*epoch = nl.resync_begin_epoch;
		*resume_frame = nl.resync_begin_frame;
		*kind = nl.resync_begin_kind;
		*arg = nl.resync_begin_arg;
		nl.resync_begin_ready = false;
	}
	pthread_mutex_unlock(&nl.lock);
	return ok;
}

bool NetLink_takeResyncAck(uint32_t* epoch, bool* loaded) {
	pthread_mutex_lock(&nl.lock);
	bool ok = nl.resync_ack_ready;
	if (ok) {
		*epoch = nl.resync_ack_epoch;
		*loaded = nl.resync_ack_loaded;
		nl.resync_ack_ready = false;
	}
	pthread_mutex_unlock(&nl.lock);
	return ok;
}

bool NetLink_isInternet(void) { return nl.inet; }

bool NetLink_peerFeaturesKnown(void) {
	pthread_mutex_lock(&nl.lock);
	bool known = nl.connected && nl.peer_features_known;
	pthread_mutex_unlock(&nl.lock);
	return known;
}

bool NetLink_featureAgreed(uint32_t feature) {
	pthread_mutex_lock(&nl.lock);
	bool has = nl.connected && nl.peer_features_known && (nl.features & feature) == feature;
	pthread_mutex_unlock(&nl.lock);
	return has;
}

bool NetLink_sendDelaySwitch(uint32_t frame, uint32_t delay) {
	uint32_t wire[2] = { htonl(frame), htonl(delay) };
	return send_command(CMD_DELAY_SWITCH, wire, sizeof(wire));
}

bool NetLink_takeDelaySwitch(uint32_t* frame, uint32_t* delay) {
	pthread_mutex_lock(&nl.lock);
	bool ok = nl.switch_ready;
	if (ok) { *frame = nl.switch_frame; *delay = nl.switch_delay; nl.switch_ready = false; }
	pthread_mutex_unlock(&nl.lock);
	return ok;
}

bool NetLink_sendDelaySwitchAck(uint32_t frame, bool accepted) {
	uint32_t wire[2] = { htonl(frame), htonl(accepted ? 1u : 0u) };
	return send_command(CMD_DELAY_SWITCH_ACK, wire, sizeof(wire));
}

bool NetLink_takeDelaySwitchAck(uint32_t* frame, bool* accepted) {
	pthread_mutex_lock(&nl.lock);
	bool ok = nl.switch_ack_ready;
	if (ok) { *frame = nl.switch_ack_frame; *accepted = nl.switch_ack_ok; nl.switch_ack_ready = false; }
	pthread_mutex_unlock(&nl.lock);
	return ok;
}

bool NetLink_takeResyncCommit(uint32_t* epoch) {
	pthread_mutex_lock(&nl.lock);
	bool ok = nl.resync_commit_ready;
	if (ok) { *epoch = nl.resync_commit_epoch; nl.resync_commit_ready = false; }
	pthread_mutex_unlock(&nl.lock);
	return ok;
}

bool NetLink_send(int flags, const void* buf, size_t len, uint16_t client_id) {
	(void)flags;     /* TCP_NODELAY means every packet is already flushed. */
	(void)client_id; /* Two players: the only destination is the peer. */

	if (!buf || !len) return true; /* flush-only request */
	size_t max = NetLink_featureAgreed(NPF_BIG_PACKETS) ? NETLINK_MAX_DATA : NETLINK_MAX_PACKET;
	if (len > max) {
		nl_log("refusing to send %zu bytes (max %zu%s)\n", len, max,
		       max == NETLINK_MAX_PACKET ? ", the peer's build takes no more" : "");
		return false;
	}

	return send_command(CMD_DATA, buf, len);
}

bool NetLink_popPacket(void* out, size_t out_cap, size_t* out_len) {
	pthread_mutex_lock(&nl.lock);
	if (nl.q_head == nl.q_tail) {
		pthread_mutex_unlock(&nl.lock);
		return false;
	}

	QueuedPacket* p = &nl.queue[nl.q_head];
	size_t n = p->len < out_cap ? p->len : out_cap;
	memcpy(out, p->data, n);
	*out_len = n;
	free(p->data);
	p->data = NULL;
	nl.q_head = (nl.q_head + 1) % QUEUE_SIZE;
	pthread_mutex_unlock(&nl.lock);
	return true;
}

unsigned NetLink_droppedPackets(void) { return nl.dropped; }
