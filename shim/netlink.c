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
/* Protocol 18 is the floor (v1.1.0+). Everything added since is negotiated via
 * CMD_FEATURES (netplay_features.h), including NPF_MULTIPEER for 3-4 players. */
#define NETLINK_PROTOCOL 18

#define QUEUE_SIZE       512
#define INPUT_RING       256
#define HASH_RING          8
#define STATE_CHUNK     1024
#define STATE_HEADER      12
#define STATE_DEFLATED  0x80000000u
#define STATE_DEFLATE_MIN (64u * 1024u)
#define STATE_DELTA     0x40000000u
#define STATE_FLAGS     (STATE_DEFLATED | STATE_DELTA)
#define STATE_KIND_BASIS 0x7FFFu
#define DELTA_BLOCK     4096u
#define BASIS_HEADER      16
#define DELTA_HEADER    (16 + 32)
#define STATE_QUEUE        4
#define QUEUE_HIGH_WATER (QUEUE_SIZE - 64)
#define PEER_EVENT_QUEUE  32

#define HEARTBEAT_MS    1000
#define TIMEOUT_MS      5000
#define ACCEPT_POLL_MS   100
#define CONNECT_TIMEOUT_MS 2000
#define POLL_WAIT_MS     200
#define STALL_MS         250

#define UDP_MAGIC          0x4E505544u /* 'NPUD' */
#define UDP_REDUNDANCY     3
#define INET_REDUNDANCY    8
#define UDP_REDUNDANCY_MAX 8
#define UDP_HEADER        12
#define UDP_MAX_PACKET    (UDP_HEADER + UDP_REDUNDANCY_MAX * 12)
#define INPUT_REQUEST_REPEAT_MS 100
#define INPUT_RESEND_WINDOW 32

#define RTT_PROBE_MS     100
#define RTT_LOST_MS     1500
#define RTT_SAMPLES       64

#define NETLINK_BROADCAST_ID 0xFFFFu

enum {
	CMD_HELLO            = 0x00,
	CMD_DATA             = 0x01,
	CMD_PING             = 0x02,
	CMD_PAUSE            = 0x03,
	CMD_RESUME           = 0x04,
	CMD_INPUT            = 0x05,
	CMD_STATE            = 0x06,
	CMD_HASH             = 0x07,
	CMD_RESYNC_REQUEST   = 0x08,
	CMD_RESYNC_BEGIN     = 0x09,
	CMD_RESYNC_ACK       = 0x0A,
	CMD_RESYNC_COMMIT    = 0x0B,
	CMD_SESSION_IDENTITY = 0x0C,
	CMD_CHECKPOINT_ACK   = 0x0D,
	CMD_LINK_VERDICT     = 0x0E,
	CMD_RTT_PROBE        = 0x0F,
	CMD_RTT_ECHO         = 0x10,
	CMD_STATE_NACK       = 0x11,
	CMD_SESSION_OPTIONS  = 0x12,
	CMD_UDP_ENDPOINT     = 0x13,
	CMD_INPUT_REQUEST    = 0x14,
	CMD_DELAY_SWITCH     = 0x16,
	CMD_DELAY_SWITCH_ACK = 0x17,
	CMD_FEATURES         = 0x18,
	CMD_ASSIGN_ID        = 0x19, /* {assigned_id (u16), max_players (u16)} - NPF_MULTIPEER */
	CMD_ABSENT           = 0x1A, /* {absent mask (u16)} host -> guests, NPF_MULTIPEER: player
	                              * slots refused (another game) whose input is neutral */
	CMD_GBA_CART         = 0x1B, /* {flags (u8): NETLINK_GBA_*} - NPF_GBA_CART */
};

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
	uint16_t from_id;
} QueuedPacket;

typedef struct {
	uint32_t frame;
	uint32_t value;
	uint32_t analog;
	bool     valid;
} TxEntry;

typedef struct {
	uint32_t frame;
	uint32_t buttons;
	uint32_t analog;
	bool     valid;
} RxInput;

typedef struct {
	bool     joined;
	uint16_t client_id;
} PeerEvent;

/* Per-peer connection state.
 * On host: peers[0..NETLINK_MAX_PEERS-1] hold guests with client_id = idx + 1.
 * On client: peers[0] holds the host with client_id = 0.
 * Keeping per-peer send_lock lets writes to one peer never block another or
 * hold nl.lock across blocking socket I/O. */
typedef struct {
	bool     active;
	uint16_t client_id;
	uint32_t since_generation;   /* connection_generation this link brought */
	int      fd;
	pthread_mutex_t send_lock;

	bool     peer_features_known;
	uint32_t peer_features;
	uint32_t features;
	/* CMD_GBA_CART from this peer on this connection (NETLINK_GBA_*). */
	uint8_t  gba_cart;
	bool     gba_cart_known;

	uint32_t my_udp_token;
	uint32_t peer_udp_token;
	uint16_t peer_udp_port;
	uint32_t peer_ip;
	unsigned redundancy;

	uint32_t req_frame;
	bool     req_pending;
	struct timeval req_sent;

	/* Per-peer RTT history */
	uint32_t rtt_us[RTT_SAMPLES];
	unsigned rtt_count, rtt_next;
	uint32_t rtt_token;
	struct timeval rtt_sent_at;
	bool     rtt_outstanding;
	bool     rtt_skip_first;
	struct timeval rtt_last_probe;

	bool peer_paused;
	bool told_peer_paused;

	NetLinkSessionIdentity session_identity;
	bool session_identity_ready;

	uint32_t resync_request_frame;
	bool     resync_request_ready;
	uint32_t resync_ack_epoch;
	bool     resync_ack_loaded;
	bool     resync_ack_ready;
	uint32_t switch_ack_frame;
	bool     switch_ack_ok;
	bool     switch_ack_ready;
	uint32_t checkpoint_ack_frame;
	uint32_t checkpoint_ack_hash;
	bool     checkpoint_ack_matched;
	bool     checkpoint_ack_ready;

	/* Host-side per-peer delta state basis & NACK resend buffer */
	uint8_t* peer_basis;
	size_t   peer_basis_len;
	uint8_t* basis_rx;
	size_t   basis_rx_len, basis_rx_have;
	uint8_t* resend_buf;
	size_t   resend_len;
	uint32_t resend_kind;
	bool     resend_requested;

	struct timeval last_rx;
	struct timeval last_tx;

	/* The stream's frame being received: header, then payload. The worker
	 * takes what has arrived and goes back to polling, so one peer's frame
	 * cut short holds up nobody else. Worker thread only. */
	uint8_t  rx[sizeof(NetLinkHeader) + NETLINK_MAX_DATA];
	size_t   rx_have;
} NetLinkPeer;

static struct {
	NetLinkRole role;
	uint16_t    port;
	char        peer[64];
	bool        configured;
	bool        hybrid_network;
	bool        inet;

	unsigned    max_players;      /* 2..NETLINK_MAX_PLAYERS, default 2 */
	uint16_t    local_client_id;  /* 0 on host, 1..3 on client */
	char        status_path[512]; /* link.status: the session's player list */
	/* Spectating. seats: the players whose input the game takes (0: all);
	 * slots past it play neutral and are never waited for. absent: player
	 * slots refused for the rest of the game (another game or core) - not
	 * waited for either, until that device comes back right. refused: who,
	 * and until when (a refused device would otherwise reconnect at once). */
	unsigned    seats;
	unsigned    absent;
	struct { uint32_t ip; struct timeval until; bool told; } refused[NETLINK_MAX_PEERS];
	bool        id_assigned;      /* true on host; on client once CMD_ASSIGN_ID or legacy */

	int  listen_fd;
	int  udp_fd;
	uint16_t udp_port;
	bool running;

	NetLinkPeer peers[NETLINK_MAX_PEERS];
	unsigned    connected_count;

	/* Outgoing redundant history for our own inputs/hashes */
	TxEntry tx_inputs[UDP_REDUNDANCY_MAX];
	TxEntry tx_hashes[UDP_REDUNDANCY_MAX];
	TxEntry tx_sent[INPUT_RING];
	/* Host-only relay redundancy history per guest source (client_id 1..3).
	 * Untouched when connected_count <= 1 (2-player fast path). */
	TxEntry relay_inputs[NETLINK_MAX_PLAYERS][UDP_REDUNDANCY_MAX];

	/* Received inputs indexed by originating player slot (0..NETLINK_MAX_PLAYERS-1). */
	RxInput  player_inputs[NETLINK_MAX_PLAYERS][INPUT_RING];
	uint32_t inputs_newest[NETLINK_MAX_PLAYERS];
	bool     inputs_any[NETLINK_MAX_PLAYERS];

	/* Test hooks */
	unsigned  udp_test_drop;
	bool      test_no_udp;
	bool      test_drop_first_echo;
	bool      test_drop_first_echo_udp_done;
	bool      test_drop_first_echo_tcp_done;
	long      test_drop_at_ms;
	bool      test_drop_at_done;
	struct timeval test_drop_since;
	long long test_slow_first_rtt_ms;
	bool      test_slow_first_rtt_done;
	bool      test_no_delta;
	bool      test_stale_basis;

	pthread_t       thread;
	pthread_mutex_t lock;

	/* Inbound netpacket CMD_DATA queue */
	QueuedPacket queue[QUEUE_SIZE];
	unsigned     q_head, q_tail;
	unsigned     dropped;
	unsigned     rx_count;
	bool         backpressure;

	/* Peer join/leave event ring */
	PeerEvent peer_events[PEER_EVENT_QUEUE];
	unsigned  pe_head, pe_tail;

	/* Client-side state reassembly & completed queue */
	uint8_t* state_buf;
	size_t   state_len;
	size_t   state_have;
	uint32_t state_kind;

	struct {
		uint8_t* buf;
		size_t   len;
		uint32_t kind;
	}        state_done[STATE_QUEUE];
	unsigned state_done_head, state_done_count;

	/* Client-side delta basis */
	uint8_t* basis_buf;
	size_t   basis_len;
	uint32_t basis_id, basis_seq;

	/* Client-side hashes from host */
	struct {
		uint32_t frame;
		uint32_t hash;
	} peer_hashes[HASH_RING];
	unsigned peer_hash_head;
	unsigned peer_hash_count;

	/* Client-side control messages from host */
	uint32_t resync_begin_epoch;
	uint32_t resync_begin_frame;
	NetLinkRecoveryKind resync_begin_kind;
	uint32_t resync_begin_arg;
	bool     resync_begin_ready;
	uint32_t resync_commit_epoch;
	bool     resync_commit_ready;
	uint32_t switch_frame, switch_delay;
	bool     switch_ready;
	uint32_t verdict_frame;
	bool     verdict_go, verdict_ready;

	/* Frontend liveness */
	struct timeval last_run;
	bool           core_running;

	/* Edge-triggered 2-player compat events */
	bool     connect_event;
	bool     disconnect_event;
	uint32_t connection_generation;

	/* Options and link verdict */
	char   peer_options[NETLINK_MAX_PACKET + 1];
	size_t peer_options_len;
	bool   peer_options_ready;
	char   local_options[NETLINK_MAX_PACKET + 1];
	size_t local_options_len;
	bool   local_options_set;
	uint32_t link_verdict_reason;
	bool     link_verdict_can_pair;
	bool     link_verdict_ready;
} nl;

static void nl_now(struct timeval* out) {
	struct timespec ts;
	clock_gettime(CLOCK_MONOTONIC, &ts);
	out->tv_sec = ts.tv_sec;
	out->tv_usec = ts.tv_nsec / 1000;
}

static long ms_since(const struct timeval* then) {
	struct timeval now;
	nl_now(&now);
	long long ms = (long long)(now.tv_sec - then->tv_sec) * 1000LL +
	               (now.tv_usec - then->tv_usec) / 1000;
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

/* The guests who play: player slots 0 .. max_players-2. */
static int player_slots(void) {
	if (nl.role == NETLINK_ROLE_CLIENT) return 1;
	int n = (int)nl.max_players - 1;
	return n < 1 ? 1 : n > NETLINK_MAX_PEERS ? NETLINK_MAX_PEERS : n;
}

/* Every peer slot a host services: the players', and on a LAN the rest up
 * to NETLINK_MAX_PEERS for spectators - devices that came to a game already
 * full of players (same game and core) and only watch: their client_id is
 * past max_players, so no one waits on their input. */
static int max_peer_slots(void) {
	if (nl.role == NETLINK_ROLE_CLIENT || nl.inet) return player_slots();
	return NETLINK_MAX_PEERS;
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
	int flags = fcntl(fd, F_GETFL, 0);
	if (flags >= 0) fcntl(fd, F_SETFL, flags | O_NONBLOCK);
}

static const uint8_t* stream_classes(void) {
	static uint8_t c[256];
	c[CMD_STATE] = INET_BULK;
	static const uint8_t urgent[] = {
		CMD_PING, CMD_PAUSE, CMD_RESUME, CMD_INPUT, CMD_HASH, CMD_INPUT_REQUEST,
		CMD_RTT_PROBE, CMD_RTT_ECHO, CMD_DELAY_SWITCH, CMD_DELAY_SWITCH_ACK,
		CMD_FEATURES, CMD_ASSIGN_ID, CMD_ABSENT,
	};
	for (size_t i = 0; i < sizeof(urgent); i++) c[urgent[i]] = INET_URGENT;
	return c;
}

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

static void drop_peer(int idx, const char* reason);
static bool send_command_peer(int idx, uint8_t cmd, const void* data, size_t len, uint16_t hdr_client_id);

/* Caller holds nl.lock. Returns true if this is a newly stored frame (not a
 * duplicate from UDP redundancy). */
static bool store_player_input_locked(uint16_t src_id, uint32_t frame, uint32_t buttons, uint32_t analog) {
	if (src_id >= NETLINK_MAX_PLAYERS) return false;
	unsigned slot = frame % INPUT_RING;
	RxInput* ent = &nl.player_inputs[src_id][slot];
	bool is_new = !(ent->valid && ent->frame == frame);
	ent->frame = frame;
	ent->buttons = buttons;
	ent->analog = analog;
	ent->valid = true;
	if (!nl.inputs_any[src_id] || (int32_t)(frame - nl.inputs_newest[src_id]) > 0) {
		nl.inputs_newest[src_id] = frame;
		nl.inputs_any[src_id] = true;
	}
	if (nl.role == NETLINK_ROLE_HOST && src_id >= 1 && src_id <= NETLINK_MAX_PEERS) {
		NetLinkPeer* p = &nl.peers[src_id - 1];
		if (p->req_pending && p->req_frame == frame) p->req_pending = false;
	} else if (nl.role == NETLINK_ROLE_CLIENT) {
		if (nl.peers[0].req_pending && nl.peers[0].req_frame == frame) {
			/* Clear request once every remote player has this frame. */
			bool all = true;
			for (unsigned s = 0; s < nl.max_players; s++) {
				if (s == nl.local_client_id) continue;
				if ((nl.seats && s >= nl.seats) || (nl.absent & (1u << s))) continue;
				RxInput* e = &nl.player_inputs[s][slot];
				if (!e->valid || e->frame != frame) { all = false; break; }
			}
			if (all) nl.peers[0].req_pending = false;
		}
	}
	return is_new;
}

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
	        (uint32_t)getpid() << 16 ^ (nl.connection_generation + 1);
	return token ? token : 1;
}

static void setup_udp(void) {
	if (nl.udp_fd >= 0) return;
	if (nl.inet) {
		nl.udp_port = nl.hybrid_network ? 1 : 0;
		return;
	}
	if (!nl.hybrid_network) {
		nl_log("hybrid network traffic disabled - input/hash staying on TCP\n");
		return;
	}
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

static bool wide_inputs_peer_locked(const NetLinkPeer* p) {
	return p->peer_features_known && (p->features & NPF_ANALOG);
}

static size_t build_udp_peer_locked(const NetLinkPeer* p, uint8_t* pkt, uint8_t cmd,
                                    uint16_t src_client_id,
                                    const uint32_t (*entries)[3], unsigned count) {
	size_t stride = (cmd == CMD_INPUT && wide_inputs_peer_locked(p)) ? 12 : 8;
	uint32_t w = htonl(UDP_MAGIC);
	memcpy(pkt, &w, 4);
	w = htonl(p->peer_udp_token);
	memcpy(pkt + 4, &w, 4);
	pkt[8] = cmd;
	pkt[9] = (uint8_t)count;
	uint16_t id = htons(src_client_id);
	memcpy(pkt + 10, &id, 2);
	for (unsigned i = 0; i < count; i++) {
		uint32_t f = htonl(entries[i][0]), v = htonl(entries[i][1]), a = htonl(entries[i][2]);
		memcpy(pkt + UDP_HEADER + i * stride, &f, 4);
		memcpy(pkt + UDP_HEADER + i * stride + 4, &v, 4);
		if (stride == 12) memcpy(pkt + UDP_HEADER + i * stride + 8, &a, 4);
	}
	return UDP_HEADER + count * stride;
}

static bool send_udp_peer_locked(const NetLinkPeer* p, const uint8_t* pkt, size_t len) {
	if (!(nl.udp_fd >= 0 || nl.inet) || !p->peer_udp_port || !p->peer_ip) return false;
	if (nl.inet) return Inet_sendDatagram(pkt, len);
	struct sockaddr_in dst;
	memset(&dst, 0, sizeof(dst));
	dst.sin_family = AF_INET;
	dst.sin_addr.s_addr = p->peer_ip;
	dst.sin_port = htons(p->peer_udp_port);
	return sendto(nl.udp_fd, pkt, len, 0, (struct sockaddr*)&dst, sizeof(dst)) == (ssize_t)len;
}

/* Host-only: immediately relay a newly received guest input to all OTHER active
 * guests, preserving originating src_id in header. Zero work in 2-player mode. */
static void relay_guest_input(int src_idx, uint32_t frame, uint32_t buttons, uint32_t analog) {
	if (nl.role != NETLINK_ROLE_HOST) return;
	uint16_t src_id = (uint16_t)(src_idx + 1);
	if (src_id >= NETLINK_MAX_PLAYERS) return;

	bool need_tcp[NETLINK_MAX_PEERS] = { false };
	size_t tcp_len[NETLINK_MAX_PEERS] = { 0 };
	bool any_tcp = false;

	pthread_mutex_lock(&nl.lock);
	if (nl.connected_count <= 1) {
		pthread_mutex_unlock(&nl.lock);
		return;
	}
	TxEntry* hist = nl.relay_inputs[src_id];
	if (!hist[0].valid || (int32_t)(frame - hist[0].frame) > 0) {
		memmove(&hist[1], &hist[0], (UDP_REDUNDANCY_MAX - 1) * sizeof(hist[0]));
		hist[0].frame = frame;
		hist[0].value = buttons;
		hist[0].analog = analog;
		hist[0].valid = true;
	}
	uint32_t e[UDP_REDUNDANCY_MAX][3];
	unsigned base_count = 0;
	for (unsigned i = 0; i < UDP_REDUNDANCY_MAX; i++) {
		if (!hist[i].valid) break;
		if (i && hist[i].frame != hist[0].frame - i) break;
		e[base_count][0] = hist[i].frame;
		e[base_count][1] = hist[i].value;
		e[base_count][2] = hist[i].analog;
		base_count++;
	}
	if (!base_count) {
		e[0][0] = frame; e[0][1] = buttons; e[0][2] = analog;
		base_count = 1;
	}

	int slots = max_peer_slots();
	for (int j = 0; j < slots; j++) {
		if (j == src_idx) continue;
		NetLinkPeer* dst = &nl.peers[j];
		if (!dst->active) continue;
		bool sent = false;
		if ((nl.udp_fd >= 0 || nl.inet) && dst->peer_udp_port && dst->peer_ip) {
			unsigned c = base_count < dst->redundancy ? base_count : dst->redundancy;
			if (!c) c = 1;
			uint8_t pkt[UDP_MAX_PACKET];
			sent = send_udp_peer_locked(dst, pkt,
			                            build_udp_peer_locked(dst, pkt, CMD_INPUT, src_id, e, c));
		}
		if (!sent) {
			need_tcp[j] = true;
			tcp_len[j] = wide_inputs_peer_locked(dst) ? 12 : 8;
			any_tcp = true;
		}
	}
	pthread_mutex_unlock(&nl.lock);

	if (any_tcp) {
		uint32_t payload[3] = { htonl(frame), htonl(buttons), htonl(analog) };
		for (int j = 0; j < slots; j++) {
			if (need_tcp[j]) send_command_peer(j, CMD_INPUT, payload, tcp_len[j], src_id);
		}
	}
}

static void send_input_request_dgram_locked(NetLinkPeer* p, uint32_t frame) {
	uint32_t e[1][3] = { { frame, 0, 0 } };
	uint8_t pkt[UDP_MAX_PACKET];
	send_udp_peer_locked(p, pkt, build_udp_peer_locked(p, pkt, CMD_INPUT_REQUEST, nl.local_client_id, e, 1));
	nl_now(&p->req_sent);
}

static void answer_input_request_dgram(int idx, uint32_t f) {
	pthread_mutex_lock(&nl.lock);
	NetLinkPeer* p = &nl.peers[idx];
	if (!p->active) { pthread_mutex_unlock(&nl.lock); return; }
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
		if (n == UDP_REDUNDANCY_MAX) {
			send_udp_peer_locked(p, pkt, build_udp_peer_locked(p, pkt, CMD_INPUT, nl.local_client_id, e, n));
			n = 0;
		}
	}
	if (n) send_udp_peer_locked(p, pkt, build_udp_peer_locked(p, pkt, CMD_INPUT, nl.local_client_id, e, n));
	/* On a 3-4 player host, also resend other guests' inputs for f..f+k. */
	if (nl.role == NETLINK_ROLE_HOST && nl.connected_count > 1) {
		int slots = max_peer_slots();
		for (int s = 0; s < slots; s++) {
			if (s == idx || !nl.peers[s].active) continue;
			uint16_t src_id = nl.peers[s].client_id;
			n = 0;
			for (uint32_t k = 0; k < INPUT_RESEND_WINDOW; k++) {
				unsigned slot = (f + k) % INPUT_RING;
				RxInput* ri = &nl.player_inputs[src_id][slot];
				if (!ri->valid || ri->frame != f + k) break;
				e[n][0] = f + k; e[n][1] = ri->buttons; e[n][2] = ri->analog;
				n++; total++;
				if (n == UDP_REDUNDANCY_MAX) {
					send_udp_peer_locked(p, pkt, build_udp_peer_locked(p, pkt, CMD_INPUT, src_id, e, n));
					n = 0;
				}
			}
			if (n) send_udp_peer_locked(p, pkt, build_udp_peer_locked(p, pkt, CMD_INPUT, src_id, e, n));
		}
	}
	pthread_mutex_unlock(&nl.lock);
	if (total) nl_log("resent %u input(s) from frame %u by datagram on request\n", total, f);
}

static void note_rtt_echo(int idx, uint32_t token, bool by_datagram) {
	static bool told;
	pthread_mutex_lock(&nl.lock);
	NetLinkPeer* p = &nl.peers[idx];
	if (p->active && p->rtt_outstanding && token == p->rtt_token) {
		if (by_datagram && !told) {
			told = true;
			nl_log("rtt: probes answered by datagram, beside the stream\n");
		}
		struct timeval now;
		nl_now(&now);
		long sec = now.tv_sec - p->rtt_sent_at.tv_sec;
		long usec = now.tv_usec - p->rtt_sent_at.tv_usec;
		long long total = (long long)sec * 1000000LL + usec;
		if (__builtin_expect(nl.test_slow_first_rtt_ms && !nl.test_slow_first_rtt_done, 0)) {
			total += nl.test_slow_first_rtt_ms * 1000LL;
			nl.test_slow_first_rtt_done = true;
		}
		if (total < 0) total = 0;
		if (total > UINT32_MAX) total = UINT32_MAX;
		p->rtt_outstanding = false;
		if (p->rtt_skip_first) {
			p->rtt_skip_first = false;
		} else {
			p->rtt_us[p->rtt_next] = (uint32_t)total;
			p->rtt_next = (p->rtt_next + 1) % RTT_SAMPLES;
			if (p->rtt_count < RTT_SAMPLES) p->rtt_count++;
		}
	}
	pthread_mutex_unlock(&nl.lock);
}

static void handle_udp_payload_peer(int idx, const uint8_t* buf, size_t n) {
	if (idx < 0 || idx >= NETLINK_MAX_PEERS) return;
	if (n < UDP_HEADER || n > UDP_MAX_PACKET) return;
	uint32_t magic, token;
	memcpy(&magic, buf, 4);
	memcpy(&token, buf + 4, 4);
	if (ntohl(magic) != UDP_MAGIC) return;

	pthread_mutex_lock(&nl.lock);
	NetLinkPeer* p = &nl.peers[idx];
	if (!p->active || !p->my_udp_token || ntohl(token) != p->my_udp_token) {
		pthread_mutex_unlock(&nl.lock);
		return;
	}
	if (nl.inet) nl_now(&p->last_rx);
	uint16_t peer_id = p->client_id;
	bool multipeer = (p->features & NPF_MULTIPEER) != 0;
	pthread_mutex_unlock(&nl.lock);

	uint8_t cmd = buf[8];
	unsigned count = buf[9];
	uint16_t hdr_id_wire;
	memcpy(&hdr_id_wire, buf + 10, 2);
	uint16_t hdr_id = ntohs(hdr_id_wire);

	if ((cmd != CMD_INPUT && cmd != CMD_HASH && cmd != CMD_INPUT_REQUEST &&
	     cmd != CMD_RTT_PROBE && cmd != CMD_RTT_ECHO) ||
	    count < 1 || count > UDP_REDUNDANCY_MAX)
		return;

	size_t stride = 8;
	if (cmd == CMD_INPUT && n == (size_t)(UDP_HEADER + count * 12)) stride = 12;
	else if (n != (size_t)(UDP_HEADER + count * 8)) return;

	if (cmd == CMD_RTT_PROBE || cmd == CMD_RTT_ECHO) {
		uint32_t probe;
		memcpy(&probe, buf + UDP_HEADER, 4);
		if (count != 1) return;
		if (cmd == CMD_RTT_ECHO) { note_rtt_echo(idx, ntohl(probe), true); return; }
		if (__builtin_expect(nl.test_drop_first_echo && !nl.test_drop_first_echo_udp_done, 0)) {
			nl.test_drop_first_echo_udp_done = true;
			return;
		}
		uint32_t e[1][3] = { { ntohl(probe), 0, 0 } };
		uint8_t pkt[UDP_MAX_PACKET];
		pthread_mutex_lock(&nl.lock);
		if (p->active)
			send_udp_peer_locked(p, pkt, build_udp_peer_locked(p, pkt, CMD_RTT_ECHO, nl.local_client_id, e, 1));
		pthread_mutex_unlock(&nl.lock);
		return;
	}
	if (cmd == CMD_INPUT_REQUEST) {
		uint32_t frame;
		memcpy(&frame, buf + UDP_HEADER, 4);
		if (count == 1) answer_input_request_dgram(idx, ntohl(frame));
		return;
	}
	/* On host: sender identity always comes from the authenticated peer slot
	 * (anti-spoofing). On client: host relays carry originating client_id. */
	uint16_t src_id = (nl.role == NETLINK_ROLE_HOST) ? peer_id
	                : (multipeer && hdr_id < NETLINK_MAX_PLAYERS) ? hdr_id : 0;

	/* Process oldest-to-newest so relay_inputs[src_id] stays ordered. */
	for (int i = (int)count - 1; i >= 0; i--) {
		uint32_t frame, value, analog = 0;
		memcpy(&frame, buf + UDP_HEADER + (size_t)i * stride, 4);
		memcpy(&value, buf + UDP_HEADER + (size_t)i * stride + 4, 4);
		if (stride == 12) memcpy(&analog, buf + UDP_HEADER + (size_t)i * stride + 8, 4);
		uint32_t f = ntohl(frame), v = ntohl(value), a = ntohl(analog);
		if (cmd == CMD_INPUT) {
			pthread_mutex_lock(&nl.lock);
			bool is_new = store_player_input_locked(src_id, f, v, a);
			bool do_relay = is_new && nl.role == NETLINK_ROLE_HOST && nl.connected_count > 1;
			pthread_mutex_unlock(&nl.lock);
			if (do_relay) relay_guest_input(idx, f, v, a);
		} else {
			store_peer_hash(f, v);
		}
	}
}

/* Callback for inet.c (single-peer internet session uses slot 0). */
static void handle_udp_payload(const uint8_t* buf, size_t n) {
	handle_udp_payload_peer(0, buf, n);
}

static void drain_udp(void) {
	if (nl.udp_fd < 0) return;
	uint8_t buf[UDP_MAX_PACKET];
	for (;;) {
		struct sockaddr_in src;
		socklen_t slen = sizeof(src);
		ssize_t n = recvfrom(nl.udp_fd, buf, sizeof(buf), 0,
		                     (struct sockaddr*)&src, &slen);
		if (n < 0) return;
		if ((size_t)n < UDP_HEADER) continue;
		uint32_t token_wire;
		memcpy(&token_wire, buf + 4, 4);
		uint32_t token = ntohl(token_wire);
		int match = -1;
		pthread_mutex_lock(&nl.lock);
		int slots = max_peer_slots();
		for (int i = 0; i < slots; i++) {
			NetLinkPeer* p = &nl.peers[i];
			if (p->active && p->my_udp_token == token &&
			    p->peer_ip == src.sin_addr.s_addr &&
			    p->peer_udp_port && src.sin_port == htons(p->peer_udp_port)) {
				match = i;
				break;
			}
		}
		pthread_mutex_unlock(&nl.lock);
		if (match >= 0) handle_udp_payload_peer(match, buf, (size_t)n);
	}
}

static bool send_expiring(uint8_t cmd, uint32_t frame, uint32_t value, uint32_t analog) {
	bool need_tcp[NETLINK_MAX_PEERS] = { false };
	size_t tcp_len[NETLINK_MAX_PEERS] = { 0 };
	bool any_active = false, any_tcp = false;
	uint16_t my_id;

	pthread_mutex_lock(&nl.lock);
	if (nl.connected_count == 0) {
		pthread_mutex_unlock(&nl.lock);
		return false;
	}
	my_id = nl.local_client_id;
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

	uint32_t e[UDP_REDUNDANCY_MAX][3];
	unsigned base_count = 0;
	for (unsigned i = 0; i < UDP_REDUNDANCY_MAX; i++) {
		if (!hist[i].valid) break;
		if (cmd == CMD_INPUT && hist[i].frame != frame - i) break;
		if (cmd == CMD_HASH && i && hist[i].frame >= hist[i - 1].frame) break;
		e[base_count][0] = hist[i].frame;
		e[base_count][1] = hist[i].value;
		e[base_count][2] = hist[i].analog;
		base_count++;
	}

	int slots = max_peer_slots();
	for (int i = 0; i < slots; i++) {
		NetLinkPeer* p = &nl.peers[i];
		if (!p->active) continue;
		any_active = true;
		bool sent = false;
		if ((nl.udp_fd >= 0 || nl.inet) && p->peer_udp_port && p->peer_ip) {
			if (nl.udp_test_drop) {
				nl.udp_test_drop--;
				nl_log("test hook: dropping a UDP input/hash datagram\n");
				sent = true;
			} else {
				unsigned c = base_count < p->redundancy ? base_count : p->redundancy;
				if (!c) c = 1;
				uint8_t pkt[UDP_MAX_PACKET];
				sent = send_udp_peer_locked(p, pkt,
				                            build_udp_peer_locked(p, pkt, cmd, my_id, e, c));
			}
		}
		if (!sent) {
			need_tcp[i] = true;
			tcp_len[i] = (cmd == CMD_INPUT && wide_inputs_peer_locked(p)) ? 12 : 8;
			any_tcp = true;
		}
	}
	pthread_mutex_unlock(&nl.lock);

	if (!any_active) return false;
	bool ok = true;
	if (any_tcp) {
		uint32_t payload[3] = { htonl(frame), htonl(value), htonl(analog) };
		for (int i = 0; i < slots; i++) {
			if (need_tcp[i] && !send_command_peer(i, cmd, payload, tcp_len[i], my_id))
				ok = false;
		}
	}
	return ok;
}

//////////////////////////////////////////////////////////////////////////////
// configuration
//////////////////////////////////////////////////////////////////////////////

bool NetLink_configure(const char* session_path) {
	memset(&nl, 0, sizeof(nl));
	nl.listen_fd = -1;
	nl.udp_fd = -1;
	nl.port = NETLINK_DEFAULT_PORT;
	nl.max_players = 2;
	nl.hybrid_network = true;
	nl.test_drop_at_ms = -1;
	for (int i = 0; i < NETLINK_MAX_PEERS; i++) {
		nl.peers[i].fd = -1;
		pthread_mutex_init(&nl.peers[i].send_lock, NULL);
	}
	{
		const char* v = getenv("NETLINK_TEST_DROP_FIRST_UDP");
		if (v) nl.udp_test_drop = (unsigned)atoi(v);
		nl.test_no_udp = getenv("NETLINK_TEST_NO_UDP") != NULL;
		nl.test_drop_first_echo = getenv("NETLINK_TEST_DROP_FIRST_ECHO") != NULL;
		v = getenv("NETLINK_TEST_DROP_AT_MS");
		if (v && *v) nl.test_drop_at_ms = atol(v);
		v = getenv("NETLINK_TEST_SLOW_FIRST_RTT_MS");
		if (v && *v) nl.test_slow_first_rtt_ms = atoll(v);
		nl.test_no_delta = getenv("NETLINK_TEST_NO_DELTA") != NULL;
		nl.test_stale_basis = getenv("NETLINK_TEST_STALE_BASIS") != NULL;
	}
	pthread_mutex_init(&nl.lock, NULL);

	if (!session_path || !session_path[0]) return false;
	{
		const char* slash = strrchr(session_path, '/');
		int dir = slash ? (int)(slash - session_path) : 0;
		if (dir > 0 && dir < (int)sizeof(nl.status_path) - 13)
			snprintf(nl.status_path, sizeof(nl.status_path), "%.*s/link.status", dir, session_path);
	}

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
		} else if (!strcmp(key, "players") || !strcmp(key, "max_players")) {
			int n = atoi(val);
			if (n < 2) n = 2;
			if (n > NETLINK_MAX_PLAYERS) n = NETLINK_MAX_PLAYERS;
			nl.max_players = (unsigned)n;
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
	nl.inet = want_inet && Inet_enabled();
	if (want_inet && !nl.inet) {
		nl_log("transport=enet asked for but not usable\n");
		return false;
	}
	if (nl.role == NETLINK_ROLE_CLIENT && !nl.peer[0] && !nl.inet) {
		nl_log("client session has no peer address\n");
		return false;
	}
	nl.local_client_id = (nl.role == NETLINK_ROLE_HOST) ? 0 : 1;
	nl.id_assigned = (nl.role == NETLINK_ROLE_HOST);

	nl.configured = true;
	nl_log("session: role=%s port=%u players=%u%s%s%s\n",
	       nl.role == NETLINK_ROLE_HOST ? "host" : "client",
	       nl.port, nl.max_players,
	       nl.peer[0] ? " peer=" : "", nl.peer[0] ? nl.peer : "",
	       nl.inet ? " transport=enet" : "");
	return true;
}

bool NetLink_isConfigured(void)  { return nl.configured; }
NetLinkRole NetLink_getRole(void) { return nl.role; }

void NetLink_setSeats(unsigned seats) {
	pthread_mutex_lock(&nl.lock);
	nl.seats = seats;
	pthread_mutex_unlock(&nl.lock);
}

unsigned NetLink_seats(void) {
	pthread_mutex_lock(&nl.lock);
	unsigned s = nl.seats && nl.seats < nl.max_players ? nl.seats : nl.max_players;
	pthread_mutex_unlock(&nl.lock);
	return s;
}

static unsigned active_mask_before(uint32_t generation) {
	pthread_mutex_lock(&nl.lock);
	unsigned m = 0;
	for (int i = 0; i < NETLINK_MAX_PEERS; i++)
		if (nl.peers[i].active && nl.peers[i].client_id < 32 &&
		    (!generation || nl.peers[i].since_generation < generation))
			m |= 1u << nl.peers[i].client_id;
	pthread_mutex_unlock(&nl.lock);
	return m;
}

unsigned NetLink_activeMask(void) { return active_mask_before(0); }

unsigned NetLink_activeMaskBefore(uint32_t generation) { return active_mask_before(generation); }

unsigned NetLink_absentMask(void) {
	pthread_mutex_lock(&nl.lock);
	unsigned a = nl.absent;
	pthread_mutex_unlock(&nl.lock);
	return a;
}

/* Caller holds nl.lock. A peer that only watches (a spectator: past the
 * players, or past the game's seats): its menu or sleep pauses nobody. On a
 * guest the one peer is the host, a player. */
static bool peer_watches_locked(int idx) {
	if (nl.role != NETLINK_ROLE_HOST) return false;
	unsigned id = nl.peers[idx].client_id;
	return id >= nl.max_players || (nl.seats && id >= nl.seats);
}

bool NetLink_isSpectating(void) {
	pthread_mutex_lock(&nl.lock);
	bool w = nl.local_client_id >= nl.max_players || (nl.seats && nl.local_client_id >= nl.seats);
	pthread_mutex_unlock(&nl.lock);
	return w;
}

/* Host: tells every 3-4 player guest which players are excused (refused for
 * another game), so it plays their input neutral as the host does instead of
 * waiting for input the host never relays. */
static void send_absent_all(void) {
	if (nl.role != NETLINK_ROLE_HOST) return;
	int idx[NETLINK_MAX_PEERS], n = 0;
	pthread_mutex_lock(&nl.lock);
	if (nl.max_players <= 2) { pthread_mutex_unlock(&nl.lock); return; }
	uint16_t wire = htons((uint16_t)nl.absent);
	for (int i = 0; i < NETLINK_MAX_PEERS; i++)
		if (nl.peers[i].active && (nl.peers[i].features & NPF_MULTIPEER)) idx[n++] = i;
	pthread_mutex_unlock(&nl.lock);
	for (int i = 0; i < n; i++) send_command_peer(idx[i], CMD_ABSENT, &wire, sizeof(wire), 0);
}

void NetLink_refusePeer(uint16_t client_id, const char* why) {
	if (nl.role != NETLINK_ROLE_HOST || !client_id) return;
	int idx = (int)client_id - 1;
	if (idx < 0 || idx >= NETLINK_MAX_PEERS) return;
	pthread_mutex_lock(&nl.lock);
	uint32_t ip = nl.peers[idx].peer_ip;
	int r = 0;
	while (r < NETLINK_MAX_PEERS - 1 && nl.refused[r].ip && nl.refused[r].ip != ip) r++;
	nl.refused[r].ip = ip;
	nl_now(&nl.refused[r].until);
	nl.refused[r].until.tv_sec += 20;
	nl.refused[r].told = false;
	/* A player's place is excused, not waited for, until it comes back. */
	if (client_id < nl.max_players) nl.absent |= 1u << client_id;
	pthread_mutex_unlock(&nl.lock);
	drop_peer(idx, why);
	send_absent_all();
}

unsigned NetLink_maxPlayers(void) {
	pthread_mutex_lock(&nl.lock);
	unsigned m = nl.max_players;
	pthread_mutex_unlock(&nl.lock);
	return m;
}

unsigned NetLink_connectedCount(void) {
	pthread_mutex_lock(&nl.lock);
	unsigned c = nl.connected_count;
	pthread_mutex_unlock(&nl.lock);
	return c;
}

bool NetLink_allPeersConnected(void) {
	pthread_mutex_lock(&nl.lock);
	bool ok;
	if (nl.role == NETLINK_ROLE_HOST) {
		/* Every player slot connected or excused - refused for another game,
		 * or past the game's seats (it only watches, so the game does not
		 * wait for it to start); spectators do not count. */
		int slots = player_slots(), here = 0;
		for (int i = 0; i < slots; i++)
			if (nl.peers[i].active || (nl.absent & (1u << (i + 1))) ||
			    (nl.seats && (unsigned)(i + 1) >= nl.seats)) here++;
		ok = here >= slots;
	} else {
		ok = nl.connected_count > 0;
	}
	pthread_mutex_unlock(&nl.lock);
	return ok;
}

bool NetLink_idAssigned(void) {
	if (nl.role == NETLINK_ROLE_HOST) return true;
	pthread_mutex_lock(&nl.lock);
	NetLinkPeer* p = &nl.peers[0];
	bool ok = p->active && p->peer_features_known &&
	          (!(p->features & NPF_MULTIPEER) || nl.id_assigned);
	pthread_mutex_unlock(&nl.lock);
	return ok;
}

uint16_t NetLink_localClientId(void) {
	pthread_mutex_lock(&nl.lock);
	uint16_t id = nl.local_client_id;
	pthread_mutex_unlock(&nl.lock);
	return id;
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

static bool ensure_listener(void) {
	if (nl.listen_fd >= 0) return true;
	int fd = socket(AF_INET, SOCK_STREAM, 0);
	if (fd < 0) return false;

	int one = 1;
	setsockopt(fd, SOL_SOCKET, SO_REUSEADDR, &one, sizeof(one));

	struct sockaddr_in addr;
	memset(&addr, 0, sizeof(addr));
	addr.sin_family = AF_INET;
	addr.sin_addr.s_addr = INADDR_ANY;
	addr.sin_port = htons(nl.port);

	if (bind(fd, (struct sockaddr*)&addr, sizeof(addr)) < 0 ||
	    listen(fd, NETLINK_MAX_PEERS + 1) < 0) {
		nl_log("listen on %u failed: %s\n", nl.port, strerror(errno));
		close(fd);
		return false;
	}

	int flags = fcntl(fd, F_GETFL, 0);
	if (flags >= 0) fcntl(fd, F_SETFL, flags | O_NONBLOCK);

	nl.listen_fd = fd;
	nl_log("hosting on port %u (players=%u)\n", nl.port, nl.max_players);
	return true;
}

/* The session's player list (link.status beside the session file, written by
 * the session link): the seat a guest at this address holds, as a peer index
 * (p2 -> 0), or -1; reserved gets the indexes listed for other addresses. */
static int listed_seat(uint32_t peer_ip, unsigned* reserved) {
	*reserved = 0;
	if (!nl.status_path[0]) return -1;
	FILE* f = fopen(nl.status_path, "r");
	if (!f) return -1;
	char line[256];
	int seat = -1;
	while (fgets(line, sizeof(line), f)) {
		int n;
		char ip[64];
		if (sscanf(line, "player_%d_ip=%63s", &n, ip) != 2 || n < 2 || n > NETLINK_MAX_PEERS + 1) continue;
		struct in_addr a;
		if (inet_pton(AF_INET, ip, &a) != 1) continue;
		if (a.s_addr == peer_ip) seat = n - 2;
		else *reserved |= 1u << (n - 2);
	}
	fclose(f);
	return seat;
}

static int accept_one(uint32_t* peer_ip_out) {
	if (!ensure_listener()) return -1;
	struct sockaddr_in peer_addr;
	socklen_t peer_len = sizeof(peer_addr);
	int fd = accept(nl.listen_fd, (struct sockaddr*)&peer_addr, &peer_len);
	if (fd < 0) return -1;
	if (peer_ip_out) *peer_ip_out = peer_addr.sin_addr.s_addr;
	return fd;
}

static int do_connect(uint32_t* peer_ip_out) {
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
	if (peer_ip_out) *peer_ip_out = addr.sin_addr.s_addr;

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
// queues, state cleanup, peer events
//////////////////////////////////////////////////////////////////////////////

static void push_peer_event_locked(bool joined, uint16_t client_id) {
	unsigned next = (nl.pe_tail + 1) % PEER_EVENT_QUEUE;
	if (next == nl.pe_head) nl.pe_head = (nl.pe_head + 1) % PEER_EVENT_QUEUE;
	nl.peer_events[nl.pe_tail].joined = joined;
	nl.peer_events[nl.pe_tail].client_id = client_id;
	nl.pe_tail = next;
}

static void queue_push(const uint8_t* data, size_t len, uint16_t from_id) {
	unsigned next = (nl.q_tail + 1) % QUEUE_SIZE;
	if (next == nl.q_head) {
		nl.dropped++;
		return;
	}
	uint8_t* copy = malloc(len);
	if (!copy) { nl.dropped++; return; }
	memcpy(copy, data, len);
	nl.queue[nl.q_tail].data = copy;
	nl.queue[nl.q_tail].len = len;
	nl.queue[nl.q_tail].from_id = from_id;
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

/* A packet over NETLINK_MAX_PACKET is relayed only to a peer that takes it
 * (NPF_BIG_PACKETS); an older build would read it as lost framing. */
static bool relay_fits(int idx, size_t size) {
	if (size <= NETLINK_MAX_PACKET) return true;
	pthread_mutex_lock(&nl.lock);
	bool ok = nl.peers[idx].peer_features_known && (nl.peers[idx].features & NPF_BIG_PACKETS);
	if (!ok) nl.dropped++;
	pthread_mutex_unlock(&nl.lock);
	if (!ok) nl_log("not relaying %zu bytes to peer %d: its build takes no more than %d\n",
	                size, idx + 1, NETLINK_MAX_PACKET);
	return ok;
}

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

static void clear_peer_delta_locked(NetLinkPeer* p) {
	free(p->peer_basis); p->peer_basis = NULL; p->peer_basis_len = 0;
	free(p->basis_rx);   p->basis_rx = NULL;   p->basis_rx_len = p->basis_rx_have = 0;
	free(p->resend_buf); p->resend_buf = NULL; p->resend_len = 0;
	p->resend_requested = false;
}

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

static void drop_peer(int idx, const char* reason) {
	if (idx < 0 || idx >= NETLINK_MAX_PEERS) return;
	pthread_mutex_lock(&nl.lock);
	NetLinkPeer* p = &nl.peers[idx];
	pthread_mutex_lock(&p->send_lock);
	if (p->fd >= 0) { close(p->fd); p->fd = -1; }
	pthread_mutex_unlock(&p->send_lock);
	if (p->active) {
		uint16_t cid = p->client_id;
		p->active = false;
		if (nl.connected_count > 0) nl.connected_count--;
		push_peer_event_locked(false, cid);
		if (nl.connected_count == 0) {
			nl.disconnect_event = true;
			queue_clear();
			nl.backpressure = false;
			clear_states_locked();
			free(nl.basis_buf); nl.basis_buf = NULL; nl.basis_len = 0; nl.basis_id = 0;
			memset(nl.tx_inputs, 0, sizeof(nl.tx_inputs));
			memset(nl.tx_hashes, 0, sizeof(nl.tx_hashes));
			memset(nl.tx_sent, 0, sizeof(nl.tx_sent));
			nl.peer_options_ready = false;
			/* The link verdict is kept: a peer that declines a pairing sends
			 * "no" and closes at once to relaunch on network serial, and the
			 * "no" is the only word of why. The paired bootstrap reads it when
			 * it sees the link go, and drops a stale one when it starts over
			 * (dual_bootstrap_tick). */
			nl.resync_begin_ready = false;
			nl.resync_commit_ready = false;
			nl.switch_ready = false;
			if (nl.role == NETLINK_ROLE_CLIENT) nl.id_assigned = false;
		}
		if (cid < NETLINK_MAX_PLAYERS)
			memset(nl.relay_inputs[cid], 0, sizeof(nl.relay_inputs[cid]));
		p->req_pending = false;
		p->peer_paused = false;
		p->told_peer_paused = false;
		p->my_udp_token = p->peer_udp_token = 0;
		p->peer_udp_port = 0;
		p->peer_ip = 0;
		p->rtt_count = p->rtt_next = 0;
		p->rtt_outstanding = false;
		clear_peer_delta_locked(p);
		p->session_identity_ready = false;
		p->resync_request_ready = false;
		p->resync_ack_ready = false;
		p->switch_ack_ready = false;
		p->checkpoint_ack_ready = false;
		p->peer_features_known = false;
		p->peer_features = p->features = 0;
		p->gba_cart_known = false;
		nl_log("peer lost: %s (peer %u, rx %ldms ago, tx %ldms ago, %u pkts in, %u dropped)\n",
		       reason, cid, ms_since(&p->last_rx), ms_since(&p->last_tx),
		       nl.rx_count, nl.dropped);
	}
	pthread_mutex_unlock(&nl.lock);
}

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

static int worker_poll_wait(void) {
	pthread_mutex_lock(&nl.lock);
	bool any_req = false;
	int slots = max_peer_slots();
	for (int i = 0; i < slots; i++) {
		if (nl.peers[i].active && nl.peers[i].req_pending) { any_req = true; break; }
	}
	pthread_mutex_unlock(&nl.lock);
	return any_req ? INPUT_REQUEST_REPEAT_MS / 2 : POLL_WAIT_MS;
}

static bool repeat_input_request_peer(int idx) {
	pthread_mutex_lock(&nl.lock);
	NetLinkPeer* p = &nl.peers[idx];
	if (!p->active || !p->req_pending || ms_since(&p->req_sent) < INPUT_REQUEST_REPEAT_MS) {
		pthread_mutex_unlock(&nl.lock);
		return true;
	}
	uint32_t req_f = p->req_frame;
	if (nl.inet) {
		send_input_request_dgram_locked(p, req_f);
		pthread_mutex_unlock(&nl.lock);
		return true;
	}
	nl_now(&p->req_sent);
	uint16_t my_id = nl.local_client_id;
	pthread_mutex_unlock(&nl.lock);

	uint32_t wire = htonl(req_f);
	return send_command_peer(idx, CMD_INPUT_REQUEST, &wire, sizeof(wire), my_id);
}

/* Activate a freshly handshaked socket in peer slot `idx`. */
static void activate_peer(int idx, int fd, uint32_t peer_ip) {
	pthread_mutex_lock(&nl.lock);
	NetLinkPeer* p = &nl.peers[idx];
	p->active = true;
	p->client_id = (nl.role == NETLINK_ROLE_HOST) ? (uint16_t)(idx + 1) : 0;
	p->fd = fd;
	p->rx_have = 0;
	p->peer_ip = peer_ip;
	p->my_udp_token = make_udp_token();
	p->peer_udp_token = 0;
	p->peer_udp_port = 0;
	p->session_identity_ready = false;
	p->peer_features_known = false;
	p->peer_features = p->features = 0;
	p->gba_cart_known = false;
	p->redundancy = nl.inet ? INET_REDUNDANCY : UDP_REDUNDANCY;
	p->checkpoint_ack_ready = false;
	p->resync_request_ready = false;
	p->resync_ack_ready = false;
	p->switch_ack_ready = false;
	p->peer_paused = false;
	p->told_peer_paused = false;
	p->rtt_count = p->rtt_next = 0;
	p->rtt_outstanding = false;
	p->rtt_skip_first = true;
	p->req_pending = false;
	nl_now(&p->last_rx);
	nl_now(&p->last_tx);
	nl.connected_count++;
	if (nl.connected_count == 1) nl.connect_event = true;
	nl.absent &= ~(1u << p->client_id);   /* a refused player back with the right game */
	push_peer_event_locked(true, p->client_id);
	nl.connection_generation++;
	if (!nl.connection_generation) nl.connection_generation++;
	p->since_generation = nl.connection_generation;

	bool have_options = nl.local_options_set;
	char options[NETLINK_MAX_PACKET + 1];
	size_t options_len = nl.local_options_len;
	if (have_options) memcpy(options, nl.local_options, options_len);
	uint16_t my_id = nl.local_client_id;
	uint32_t my_token = p->my_udp_token;
	uint16_t my_udp_port = nl.udp_port;
	pthread_mutex_unlock(&nl.lock);

	nl_log("connected as %s (local_id %u, peer_id %u, peers %u/%u)\n",
	       nl.role == NETLINK_ROLE_HOST ? "host" : "client",
	       my_id, p->client_id, nl.connected_count, (unsigned)max_peer_slots());

	{
		uint32_t wire = htonl(local_features());
		if (!local_legacy) send_command_peer(idx, CMD_FEATURES, &wire, sizeof(wire), my_id);
	}
	if (have_options)
		send_command_peer(idx, CMD_SESSION_OPTIONS, options, options_len, my_id);
	if ((nl.udp_fd >= 0 || nl.inet) && my_udp_port) {
		uint32_t wire[2] = { htonl(my_udp_port), htonl(my_token) };
		send_command_peer(idx, CMD_UDP_ENDPOINT, wire, sizeof(wire), my_id);
	}
}

/* Process one inbound TCP frame from peer slot `idx`. */
static void handle_tcp_frame(int idx, const NetLinkHeader* hdr, const uint8_t* buf, uint16_t size) {
	NetLinkPeer* p = &nl.peers[idx];
	pthread_mutex_lock(&nl.lock);
	nl_now(&p->last_rx);
	bool features_known = p->peer_features_known;
	uint16_t peer_id = p->client_id;
	pthread_mutex_unlock(&nl.lock);

	if (!features_known) {
		uint32_t f = 0;
		if (hdr->cmd == CMD_FEATURES && size >= 4) {
			memcpy(&f, buf, 4);
			f = ntohl(f);
		}
		bool send_assign = false;
		bool reject_legacy = false;
		uint16_t assign_id = 0, assign_max = 2;
		pthread_mutex_lock(&nl.lock);
		p->peer_features = f;
		p->features = f & local_features();
		p->peer_features_known = true;
		if (!nl.inet && (p->features & NPF_UDP_REDUNDANCY8)) p->redundancy = UDP_REDUNDANCY_MAX;
		if (nl.role == NETLINK_ROLE_HOST) {
			/* A spectator needs its id (past the players) from ASSIGN_ID. */
			if ((nl.max_players > 2 || idx >= player_slots()) && !(p->features & NPF_MULTIPEER)) {
				reject_legacy = true;
			} else if (p->features & NPF_MULTIPEER) {
				send_assign = true;
				assign_id = p->client_id;
				assign_max = (uint16_t)nl.max_players;
			}
		} else {
			if (!(p->features & NPF_MULTIPEER)) nl.id_assigned = true;
		}
		pthread_mutex_unlock(&nl.lock);
		nl_log("peer features %08x%s (peer %u, ours %08x)\n", f,
		       hdr->cmd == CMD_FEATURES ? "" : ", a legacy build", peer_id, local_features());
		if (reject_legacy) {
			drop_peer(idx, "peer does not support >2 players");
			return;
		}
		if (send_assign) {
			uint16_t wire[2] = { htons(assign_id), htons(assign_max) };
			send_command_peer(idx, CMD_ASSIGN_ID, wire, sizeof(wire), 0);
			/* The newcomer learns who is excused; the others learn a
			 * refused player came back. */
			send_absent_all();
		}
	}
	if (hdr->cmd == CMD_FEATURES) return;

	if (hdr->cmd == CMD_ASSIGN_ID && size == 4 && nl.role == NETLINK_ROLE_CLIENT) {
		uint16_t assigned_wire, max_wire;
		memcpy(&assigned_wire, buf, 2);
		memcpy(&max_wire, buf + 2, 2);
		uint16_t assigned = ntohs(assigned_wire);
		uint16_t maxp = ntohs(max_wire);
		if (assigned >= 1 && assigned < NETLINK_MAX_PLAYERS &&
		    maxp >= 2 && maxp <= NETLINK_MAX_PLAYERS) {
			pthread_mutex_lock(&nl.lock);
			nl.local_client_id = assigned;
			nl.max_players = maxp;
			nl.id_assigned = true;
			pthread_mutex_unlock(&nl.lock);
			nl_log("assigned client_id=%u (players=%u)\n", assigned, maxp);
		}
		return;
	}

	if (hdr->cmd == CMD_ABSENT && size == 2 && nl.role == NETLINK_ROLE_CLIENT) {
		uint16_t wire;
		memcpy(&wire, buf, 2);
		pthread_mutex_lock(&nl.lock);
		unsigned before = nl.absent;
		nl.absent = (unsigned)ntohs(wire) & ~(1u << nl.local_client_id) & ~1u;
		unsigned now = nl.absent;
		pthread_mutex_unlock(&nl.lock);
		if (now != before) nl_log("players excused by the host: mask %02x\n", now);
		return;
	}

	if (hdr->cmd == CMD_PAUSE || hdr->cmd == CMD_RESUME) {
		pthread_mutex_lock(&nl.lock);
		p->peer_paused = (hdr->cmd == CMD_PAUSE);
		pthread_mutex_unlock(&nl.lock);
		if (hdr->cmd == CMD_PAUSE) {
			const char* why = (size && buf[0] == NETLINK_PAUSE_FRONTEND)
			                ? "frontend (menu/sleep)" : "unspecified";
			nl_log("peer paused: %s (peer %u)\n", why, peer_id);
		} else {
			nl_log("peer resumed (peer %u)\n", peer_id);
		}
		return;
	}

	if (hdr->cmd == CMD_INPUT && (size == 8 || size == 12)) {
		uint32_t f = ntohl(*(const uint32_t*)buf);
		uint32_t v = ntohl(*(const uint32_t*)(buf + 4));
		uint32_t a = size == 12 ? ntohl(*(const uint32_t*)(buf + 8)) : 0;
		uint16_t hdr_id = ntohs(hdr->client_id);
		pthread_mutex_lock(&nl.lock);
		uint16_t src_id = (nl.role == NETLINK_ROLE_HOST) ? p->client_id
		                : ((p->features & NPF_MULTIPEER) && hdr_id < NETLINK_MAX_PLAYERS) ? hdr_id : 0;
		bool is_new = store_player_input_locked(src_id, f, v, a);
		bool do_relay = is_new && nl.role == NETLINK_ROLE_HOST && nl.connected_count > 1;
		pthread_mutex_unlock(&nl.lock);
		if (do_relay) relay_guest_input(idx, f, v, a);
		return;
	}

	if (hdr->cmd == CMD_INPUT_REQUEST && size == 4) {
		uint32_t f = ntohl(*(const uint32_t*)buf);
		/* Snapshot entries under lock, then send without holding nl.lock. */
		struct { uint32_t f, v, a; uint16_t src; } resend[INPUT_RESEND_WINDOW * NETLINK_MAX_PLAYERS];
		unsigned rcount = 0;
		size_t stride = 8;
		pthread_mutex_lock(&nl.lock);
		if (p->active) {
			stride = wide_inputs_peer_locked(p) ? 12 : 8;
			for (uint32_t k = 0; k < INPUT_RESEND_WINDOW; k++) {
				unsigned slot = (f + k) % INPUT_RING;
				if (!nl.tx_sent[slot].valid || nl.tx_sent[slot].frame != f + k) break;
				resend[rcount].f = f + k;
				resend[rcount].v = nl.tx_sent[slot].value;
				resend[rcount].a = nl.tx_sent[slot].analog;
				resend[rcount].src = nl.local_client_id;
				rcount++;
			}
			if (nl.role == NETLINK_ROLE_HOST && nl.connected_count > 1) {
				int slots = max_peer_slots();
				for (int s = 0; s < slots; s++) {
					if (s == idx || !nl.peers[s].active) continue;
					uint16_t src_id = nl.peers[s].client_id;
					for (uint32_t k = 0; k < INPUT_RESEND_WINDOW; k++) {
						unsigned slot = (f + k) % INPUT_RING;
						RxInput* ri = &nl.player_inputs[src_id][slot];
						if (!ri->valid || ri->frame != f + k) break;
						resend[rcount].f = f + k;
						resend[rcount].v = ri->buttons;
						resend[rcount].a = ri->analog;
						resend[rcount].src = src_id;
						rcount++;
					}
				}
			}
		}
		pthread_mutex_unlock(&nl.lock);
		bool ok = true;
		for (unsigned i = 0; i < rcount && ok; i++) {
			uint32_t payload[3] = { htonl(resend[i].f), htonl(resend[i].v), htonl(resend[i].a) };
			ok = send_command_peer(idx, CMD_INPUT, payload, stride, resend[i].src);
		}
		if (rcount && ok) nl_log("resent input frame %u on request (%u entries)\n", f, rcount);
		return;
	}

	if (hdr->cmd == CMD_UDP_ENDPOINT && size == 8) {
		pthread_mutex_lock(&nl.lock);
		p->peer_udp_port = (uint16_t)ntohl(*(const uint32_t*)buf);
		p->peer_udp_token = ntohl(*(const uint32_t*)(buf + 4));
		pthread_mutex_unlock(&nl.lock);
		nl_log("peer UDP endpoint port=%u (peer %u, input/hash off TCP)\n",
		       (unsigned)ntohl(*(const uint32_t*)buf), peer_id);
		return;
	}

	if (hdr->cmd == CMD_STATE_NACK && size == 4) {
		pthread_mutex_lock(&nl.lock);
		p->resend_requested = true;
		pthread_mutex_unlock(&nl.lock);
		nl_log("peer %u could not rebuild a delta state - will resend it whole\n", peer_id);
		return;
	}

	if (hdr->cmd == CMD_STATE && size > STATE_HEADER &&
	    ntohl(*(const uint32_t*)(buf + 8)) == STATE_KIND_BASIS) {
		uint32_t total = ntohl(*(const uint32_t*)buf);
		uint32_t off   = ntohl(*(const uint32_t*)(buf + 4));
		size_t   n     = size - STATE_HEADER;
		pthread_mutex_lock(&nl.lock);
		if (total >= BASIS_HEADER && total <= NETLINK_MAX_STATE / 64 && off <= total &&
		    n <= total - off) {
			if (off == 0) {
				free(p->basis_rx);
				p->basis_rx = malloc(total);
				p->basis_rx_len = p->basis_rx ? total : 0;
				p->basis_rx_have = 0;
			}
			if (p->basis_rx && p->basis_rx_len == total && off == p->basis_rx_have) {
				memcpy(p->basis_rx + off, buf + STATE_HEADER, n);
				p->basis_rx_have += n;
				if (p->basis_rx_have >= total) {
					free(p->peer_basis);
					p->peer_basis = p->basis_rx;
					p->peer_basis_len = total;
					p->basis_rx = NULL;
					p->basis_rx_len = p->basis_rx_have = 0;
				}
			}
		}
		pthread_mutex_unlock(&nl.lock);
		return;
	}
	if (hdr->cmd == CMD_STATE && size > STATE_HEADER) {
		uint32_t total = ntohl(*(const uint32_t*)buf);
		uint32_t off   = ntohl(*(const uint32_t*)(buf + 4));
		uint32_t kind  = ntohl(*(const uint32_t*)(buf + 8));
		size_t   n     = size - STATE_HEADER;

		pthread_mutex_lock(&nl.lock);
		bool valid = total != 0 && total <= NETLINK_MAX_STATE &&
		             off <= total && n <= total - off;
		if (!valid) {
			nl_log("bad state chunk (total=%u off=%u n=%zu) - ignoring\n", total, off, n);
		} else if (off == 0) {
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
			nl_log("out-of-order state chunk (wanted=%zu/kind=%u got=%u/kind=%u) - discarding\n",
			       nl.state_have, nl.state_kind, off, kind);
			free(nl.state_buf);
			nl.state_buf = NULL;
			nl.state_len = nl.state_have = 0;
		}
		pthread_mutex_unlock(&nl.lock);
		return;
	}

	if (hdr->cmd == CMD_RTT_PROBE && size == 4) {
		if (__builtin_expect(nl.test_drop_first_echo && !nl.test_drop_first_echo_tcp_done, 0)) {
			nl.test_drop_first_echo_tcp_done = true;
			return;
		}
		send_command_peer(idx, CMD_RTT_ECHO, buf, 4, nl.local_client_id);
		return;
	}

	if (hdr->cmd == CMD_RTT_ECHO && size == 4) {
		note_rtt_echo(idx, ntohl(*(const uint32_t*)buf), false);
		return;
	}

	if (hdr->cmd == CMD_GBA_CART && size == 1) {
		pthread_mutex_lock(&nl.lock);
		p->gba_cart = buf[0];
		p->gba_cart_known = true;
		pthread_mutex_unlock(&nl.lock);
		return;
	}

	if (hdr->cmd == CMD_LINK_VERDICT && size == 8) {
		pthread_mutex_lock(&nl.lock);
		nl.link_verdict_can_pair = ntohl(*(const uint32_t*)buf) != 0;
		nl.link_verdict_reason = ntohl(*(const uint32_t*)(buf + 4));
		nl.link_verdict_ready = true;
		pthread_mutex_unlock(&nl.lock);
		return;
	}

	if (hdr->cmd == CMD_HASH && size == 8) {
		store_peer_hash(ntohl(*(const uint32_t*)buf),
		                ntohl(*(const uint32_t*)(buf + 4)));
		return;
	}

	if (hdr->cmd == CMD_RESYNC_REQUEST && size == 4) {
		pthread_mutex_lock(&nl.lock);
		p->resync_request_frame = ntohl(*(const uint32_t*)buf);
		p->resync_request_ready = true;
		pthread_mutex_unlock(&nl.lock);
		return;
	}

	if (hdr->cmd == CMD_RESYNC_BEGIN && size == 12) {
		pthread_mutex_lock(&nl.lock);
		nl.resync_begin_epoch = ntohl(*(const uint32_t*)buf);
		nl.resync_begin_frame = ntohl(*(const uint32_t*)(buf + 4));
		uint32_t word = ntohl(*(const uint32_t*)(buf + 8));
		uint32_t kind = word & 0xffu;
		nl.resync_begin_kind = kind == NETLINK_RECOVERY_RESET ? NETLINK_RECOVERY_RESET
		                     : kind == NETLINK_RECOVERY_SYNC_LOCKSTEP ? NETLINK_RECOVERY_SYNC_LOCKSTEP
		                     : kind == NETLINK_RECOVERY_SYNC_ROLLBACK ? NETLINK_RECOVERY_SYNC_ROLLBACK
		                     : NETLINK_RECOVERY_SYNC;
		nl.resync_begin_arg = word >> 8;
		nl.resync_begin_ready = true;
		clear_states_locked();
		pthread_mutex_unlock(&nl.lock);
		return;
	}

	if (hdr->cmd == CMD_RESYNC_ACK && size == 8) {
		pthread_mutex_lock(&nl.lock);
		p->resync_ack_epoch = ntohl(*(const uint32_t*)buf);
		p->resync_ack_loaded = ntohl(*(const uint32_t*)(buf + 4)) != 0;
		p->resync_ack_ready = true;
		pthread_mutex_unlock(&nl.lock);
		return;
	}

	if (hdr->cmd == CMD_DELAY_SWITCH && size == 8) {
		uint32_t f, d;
		memcpy(&f, buf, 4);
		memcpy(&d, buf + 4, 4);
		f = ntohl(f);
		d = ntohl(d);
		pthread_mutex_lock(&nl.lock);
		if (d & (NETLINK_SWITCH_GO | NETLINK_SWITCH_CANCEL)) {
			nl.verdict_frame = f;
			nl.verdict_go = (d & NETLINK_SWITCH_GO) != 0;
			nl.verdict_ready = true;
		} else {
			nl.switch_frame = f;
			nl.switch_delay = d;
			nl.switch_ready = true;
		}
		pthread_mutex_unlock(&nl.lock);
		return;
	}

	if (hdr->cmd == CMD_DELAY_SWITCH_ACK && size == 8) {
		pthread_mutex_lock(&nl.lock);
		p->switch_ack_frame = ntohl(*(const uint32_t*)buf);
		p->switch_ack_ok = ntohl(*(const uint32_t*)(buf + 4)) != 0;
		p->switch_ack_ready = true;
		pthread_mutex_unlock(&nl.lock);
		return;
	}

	if (hdr->cmd == CMD_RESYNC_COMMIT && size == 4) {
		pthread_mutex_lock(&nl.lock);
		nl.resync_commit_epoch = ntohl(*(const uint32_t*)buf);
		nl.resync_commit_ready = true;
		pthread_mutex_unlock(&nl.lock);
		return;
	}

	if (hdr->cmd == CMD_SESSION_IDENTITY && size == 72) {
		pthread_mutex_lock(&nl.lock);
		memcpy(p->session_identity.rom_sha256, buf, 32);
		p->session_identity.mode = ntohl(*(const uint32_t*)(buf + 32));
		p->session_identity.input_delay = ntohl(*(const uint32_t*)(buf + 36));
		p->session_identity.core_identity = ntohl(*(const uint32_t*)(buf + 40));
		p->session_identity.state_size = ntohl(*(const uint32_t*)(buf + 44));
		p->session_identity.sram_size = ntohl(*(const uint32_t*)(buf + 48));
		p->session_identity.rtc_size = ntohl(*(const uint32_t*)(buf + 52));
		p->session_identity.rom_size = ntohl(*(const uint32_t*)(buf + 56));
		p->session_identity.wall_clock_utc =
			((uint64_t)ntohl(*(const uint32_t*)(buf + 60)) << 32) |
			ntohl(*(const uint32_t*)(buf + 64));
		p->session_identity.rom_crc32 = ntohl(*(const uint32_t*)(buf + 68));
		p->session_identity_ready = true;
		pthread_mutex_unlock(&nl.lock);
		return;
	}

	if (hdr->cmd == CMD_SESSION_OPTIONS) {
		pthread_mutex_lock(&nl.lock);
		memcpy(nl.peer_options, buf, size);
		nl.peer_options[size] = '\0';
		nl.peer_options_len = size;
		nl.peer_options_ready = true;
		pthread_mutex_unlock(&nl.lock);
		return;
	}

	if (hdr->cmd == CMD_CHECKPOINT_ACK && size == 12) {
		uint32_t ack_frame = ntohl(*(const uint32_t*)buf);
		pthread_mutex_lock(&nl.lock);
		/* Older guests ack each check frame up to 8 times. Keep the
		 * newest unread ack: the host only promotes the latest checkpoint. */
		if (p->checkpoint_ack_ready && ack_frame < p->checkpoint_ack_frame) {
			pthread_mutex_unlock(&nl.lock);
			return;
		}
		p->checkpoint_ack_frame = ack_frame;
		p->checkpoint_ack_hash = ntohl(*(const uint32_t*)(buf + 4));
		p->checkpoint_ack_matched = ntohl(*(const uint32_t*)(buf + 8)) != 0;
		p->checkpoint_ack_ready = true;
		pthread_mutex_unlock(&nl.lock);
		return;
	}

	if (hdr->cmd == CMD_DATA && size) {
		uint16_t hdr_id = ntohs(hdr->client_id);
		if (nl.role == NETLINK_ROLE_HOST) {
			/* Host enforces sender identity = peer_id (anti-spoofing).
			 * Legacy 2-player peers stamp their own ID (1); treat them as for_host. */
			pthread_mutex_lock(&nl.lock);
			bool legacy = !(p->features & NPF_MULTIPEER);
			bool for_host = legacy || hdr_id == 0 || hdr_id == NETLINK_BROADCAST_ID;
			if (for_host) {
				nl.rx_count++;
				queue_push(buf, size, peer_id);
			}
			bool relay_bcast = !legacy && hdr_id == NETLINK_BROADCAST_ID;
			int relay_target = (!legacy && !relay_bcast && hdr_id >= 1 &&
			                    hdr_id < NETLINK_MAX_PLAYERS && hdr_id != peer_id)
			                 ? (int)(hdr_id - 1) : -1;
			pthread_mutex_unlock(&nl.lock);

			if (relay_bcast) {
				int slots = max_peer_slots();
				for (int j = 0; j < slots; j++) {
					if (j != idx && nl.peers[j].active && relay_fits(j, size))
						send_command_peer(j, CMD_DATA, buf, size, peer_id);
				}
			} else if (relay_target >= 0 && nl.peers[relay_target].active &&
			           relay_fits(relay_target, size)) {
				send_command_peer(relay_target, CMD_DATA, buf, size, peer_id);
			}
		} else {
			pthread_mutex_lock(&nl.lock);
			uint16_t from_id = (p->features & NPF_MULTIPEER) ? hdr_id : 0;
			nl.rx_count++;
			queue_push(buf, size, from_id);
			pthread_mutex_unlock(&nl.lock);
		}
	}
}

static void service_peer_timers(int idx) {
	NetLinkPeer* p = &nl.peers[idx];
	if (!repeat_input_request_peer(idx)) {
		drop_peer(idx, "input request send failed");
		return;
	}
	pthread_mutex_lock(&nl.lock);
	if (!p->active) { pthread_mutex_unlock(&nl.lock); return; }
	long rx_age = ms_since(&p->last_rx);
	long tx_age = ms_since(&p->last_tx);
	bool rtt_out = p->rtt_outstanding;
	long rtt_sent_age = ms_since(&p->rtt_sent_at);
	long rtt_last_age = ms_since(&p->rtt_last_probe);
	uint16_t my_id = nl.local_client_id;
	bool want_pause = false;
	if (nl.last_run.tv_sec)
		want_pause = !nl.core_running && ms_since(&nl.last_run) > STALL_MS;
	/* On a 3-4 player host, if another guest is paused, forward pause to this
	 * guest too so it does not time out waiting for inputs. Zero cost in 2P. */
	if (!want_pause && nl.role == NETLINK_ROLE_HOST && nl.connected_count > 1) {
		int slots = max_peer_slots();
		for (int j = 0; j < slots; j++) {
			if (j != idx && nl.peers[j].active && nl.peers[j].peer_paused &&
			    !peer_watches_locked(j)) {
				want_pause = true;
				break;
			}
		}
	}
	bool pause_changed = (want_pause != p->told_peer_paused);
	pthread_mutex_unlock(&nl.lock);

	if (rx_age > TIMEOUT_MS) {
		drop_peer(idx, "silence timeout");
		return;
	}
	if (tx_age > HEARTBEAT_MS) {
		if (!send_command_peer(idx, CMD_PING, NULL, 0, my_id)) return;
	}
	if (__builtin_expect(nl.test_drop_at_ms >= 0 && !nl.test_drop_at_done, 0)) {
		if (!nl.test_drop_since.tv_sec) nl_now(&nl.test_drop_since);
		if (ms_since(&nl.test_drop_since) > nl.test_drop_at_ms) {
			nl.test_drop_at_done = true;
			drop_peer(idx, "test hook: dropped once");
			return;
		}
	}
	if (rtt_out && rtt_sent_age > RTT_LOST_MS) {
		pthread_mutex_lock(&nl.lock);
		p->rtt_outstanding = false;
		pthread_mutex_unlock(&nl.lock);
		rtt_out = false;
	}
	if (!rtt_out && rtt_last_age > RTT_PROBE_MS) {
		pthread_mutex_lock(&nl.lock);
		uint32_t token = ++p->rtt_token;
		bool send_dgram = p->active && (nl.inet || (p->features & NPF_RTT_DATAGRAM));
		pthread_mutex_unlock(&nl.lock);

		uint32_t wire = htonl(token);
		bool sent = send_command_peer(idx, CMD_RTT_PROBE, &wire, sizeof(wire), my_id);
		if (!sent) return;

		pthread_mutex_lock(&nl.lock);
		if (p->active) {
			if (send_dgram) {
				uint32_t e[1][3] = { { token, 0, 0 } };
				uint8_t pkt[UDP_MAX_PACKET];
				send_udp_peer_locked(p, pkt, build_udp_peer_locked(p, pkt, CMD_RTT_PROBE, my_id, e, 1));
			}
			p->rtt_outstanding = true;
			nl_now(&p->rtt_sent_at);
			nl_now(&p->rtt_last_probe);
		}
		pthread_mutex_unlock(&nl.lock);
	}
	if (pause_changed) {
		uint8_t reason = NETLINK_PAUSE_FRONTEND;
		bool sent = send_command_peer(idx, want_pause ? CMD_PAUSE : CMD_RESUME,
		                              want_pause ? &reason : NULL, want_pause ? 1 : 0, my_id);
		if (sent) {
			pthread_mutex_lock(&nl.lock);
			p->told_peer_paused = want_pause;
			pthread_mutex_unlock(&nl.lock);
			nl_log("frontend %s - told peer %u\n", want_pause ? "stalled" : "resumed", p->client_id);
		}
	}
}

/* Host, LAN: accepted streams whose greeting is still arriving. Each is
 * polled with the peers and seated once its whole greeting is in, so a
 * device that connects and goes quiet holds up nobody (it is closed after
 * TIMEOUT_MS). */
typedef struct {
	int      fd;
	uint32_t ip;
	struct timeval since;
	uint8_t  buf[sizeof(NetLinkHeader) + sizeof(NetLinkHello)];
	size_t   have;
} PendingGreeting;
static PendingGreeting pending[NETLINK_MAX_PEERS];

/* The place a greeted LAN guest takes: its seat from the player list when
 * that is free, else the first free one no listed guest holds, else any
 * free player's, else a spectator's. -1: none (session full, or refused). */
static int choose_place(uint32_t peer_ip) {
	unsigned reserved;
	int want = listed_seat(peer_ip, &reserved);
	int free_idx = -1, players = player_slots(), slots = max_peer_slots();
	bool refused = false, tell = false;
	pthread_mutex_lock(&nl.lock);
	for (int i = 0; i < NETLINK_MAX_PEERS; i++)
		if (nl.refused[i].ip == peer_ip && nl.refused[i].until.tv_sec) {
			struct timeval now;
			nl_now(&now);
			if (timercmp(&now, &nl.refused[i].until, <)) {
				refused = true;
				tell = !nl.refused[i].told;
				nl.refused[i].told = true;
			} else memset(&nl.refused[i], 0, sizeof(nl.refused[i]));
		}
	if (!refused) {
		if (want >= 0 && want < players && !nl.peers[want].active) free_idx = want;
		for (int i = 0; i < players && free_idx < 0; i++)
			if (!nl.peers[i].active && !(reserved & (1u << i))) free_idx = i;
		for (int i = 0; i < players && free_idx < 0; i++)
			if (!nl.peers[i].active) free_idx = i;
		/* Every player's place taken: a spectator's. */
		for (int i = players; i < slots && free_idx < 0; i++)
			if (!nl.peers[i].active) free_idx = i;
	}
	pthread_mutex_unlock(&nl.lock);
	if (refused) {
		if (tell) nl_log("refusing a device refused moments ago (another game or core), for 20 s\n");
		return -1;
	}
	if (free_idx < 0) {
		nl_log("session full (%u players) - refusing extra peer\n", nl.max_players);
		return -1;
	}
	if (free_idx >= players)
		nl_log("every player's place is taken: the new device watches (spectator %d)\n",
		       free_idx - players + 1);
	if (want >= 0 && free_idx != want)
		nl_log("seat %d is taken or past %u players: guest seated as player %d\n",
		       want + 2, nl.max_players, free_idx + 2);
	return free_idx;
}

/* A greeting that has fully arrived: ours went out at accept. */
static bool greeting_ok(const uint8_t* buf) {
	NetLinkHeader rhdr;
	NetLinkHello theirs;
	memcpy(&rhdr, buf, sizeof(rhdr));
	memcpy(&theirs, buf + sizeof(rhdr), sizeof(theirs));
	if (rhdr.cmd != CMD_HELLO || ntohs(rhdr.size) != sizeof(NetLinkHello)) {
		nl_log("peer sent an unexpected greeting\n");
		return false;
	}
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

static void pending_close(PendingGreeting* g) {
	if (g->fd >= 0) close(g->fd);
	g->fd = -1;
}

/* Host: a stream just accepted. Our greeting goes out now; theirs is
 * collected by service_pending. */
static void pending_add(int fd, uint32_t ip) {
	configure_socket(fd);
	NetLinkHello mine = { .magic = htonl(NETLINK_MAGIC), .protocol = htonl(NETLINK_PROTOCOL) };
	NetLinkHeader hdr = { .cmd = CMD_HELLO, .size = htons(sizeof(mine)), .client_id = 0 };
	PendingGreeting* g = NULL;
	for (int i = 0; i < NETLINK_MAX_PEERS && !g; i++) if (pending[i].fd < 0) g = &pending[i];
	if (!g || !write_all(fd, &hdr, sizeof(hdr)) || !write_all(fd, &mine, sizeof(mine))) {
		if (!g) nl_log("too many devices greeting at once - refusing one\n");
		close(fd);
		return;
	}
	g->fd = fd;
	g->ip = ip;
	g->have = 0;
	nl_now(&g->since);
}

/* Host: what has arrived of each pending greeting; a complete one is seated. */
static void service_pending(const struct pollfd* pfds, const int* pos) {
	for (int k = 0; k < NETLINK_MAX_PEERS; k++) {
		PendingGreeting* g = &pending[k];
		if (g->fd < 0) continue;
		short rev = pos[k] >= 0 ? pfds[pos[k]].revents : 0;
		if (rev & (POLLIN | POLLHUP | POLLERR)) {
			ssize_t n = recv(g->fd, g->buf + g->have, sizeof(g->buf) - g->have, 0);
			if (n == 0 || (n < 0 && errno != EINTR && errno != EAGAIN && errno != EWOULDBLOCK)) {
				pending_close(g);
				continue;
			}
			if (n > 0) g->have += (size_t)n;
		}
		if (g->have == sizeof(g->buf)) {
			int fd = g->fd, idx;
			uint32_t ip = g->ip;
			g->fd = -1;
			if (!greeting_ok(g->buf) || (idx = choose_place(ip)) < 0) close(fd);
			else activate_peer(idx, fd, ip);
			continue;
		}
		if (ms_since(&g->since) > TIMEOUT_MS) {
			nl_log("a device connected but did not finish its greeting - closed\n");
			pending_close(g);
		}
	}
}

/* Peer slot i's stream: every complete frame that has arrived, handled; a
 * frame cut short stays in p->rx for the next poll. */
static void service_stream(int i, int fd) {
	NetLinkPeer* p = &nl.peers[i];
	for (int frames = 0; frames < 32 && p->active; ) {
		size_t need = sizeof(NetLinkHeader);
		uint16_t size = 0;
		NetLinkHeader hdr;
		if (p->rx_have >= need) {
			memcpy(&hdr, p->rx, sizeof(hdr));
			size = ntohs(hdr.size);
			/* Only a core's link packet may be larger, and only up to
			 * NETLINK_MAX_DATA (NPF_BIG_PACKETS; a peer without it never
			 * sends one). */
			if (size > (hdr.cmd == CMD_DATA ? NETLINK_MAX_DATA : NETLINK_MAX_PACKET)) {
				nl_log("oversized packet (%u bytes)\n", size);
				drop_peer(i, "framing lost");
				return;
			}
			need += size;
		}
		if (p->rx_have < need) {
			ssize_t n = recv(fd, p->rx + p->rx_have, need - p->rx_have, 0);
			if (n == 0) { drop_peer(i, "peer closed the socket"); return; }
			if (n < 0) {
				if (errno == EINTR) continue;
				if (errno == EAGAIN || errno == EWOULDBLOCK) return;
				drop_peer(i, strerror(errno));
				return;
			}
			p->rx_have += (size_t)n;
			/* Bytes arriving are not silence, even before a frame ends. */
			pthread_mutex_lock(&nl.lock);
			nl_now(&p->last_rx);
			pthread_mutex_unlock(&nl.lock);
			continue;
		}
		p->rx_have = 0;
		handle_tcp_frame(i, &hdr, p->rx + sizeof(hdr), size);
		frames++;
		pthread_mutex_lock(&nl.lock);
		unsigned queued = (nl.q_tail - nl.q_head + QUEUE_SIZE) % QUEUE_SIZE;
		pthread_mutex_unlock(&nl.lock);
		if (queued >= QUEUE_HIGH_WATER) return;   /* the loop's backpressure takes it */
	}
}

static void* worker(void* arg) {
	(void)arg;
	for (int k = 0; k < NETLINK_MAX_PEERS; k++) pending[k].fd = -1;

	while (nl.running) {
		int slots = max_peer_slots();

		/* --- client or internet single-peer connect --- */
		if ((nl.role == NETLINK_ROLE_CLIENT || nl.inet) && nl.connected_count == 0) {
			int fd;
			uint32_t peer_ip = 0;
			if (nl.inet) Inet_disconnect();
			if (nl.inet) {
				Inet_streamClasses(stream_classes());
				fd = Inet_connect(nl.role == NETLINK_ROLE_HOST, nl.port, handle_udp_payload, &nl.running);
				if (fd >= 0) peer_ip = 1;
			} else {
				fd = do_connect(&peer_ip);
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
			activate_peer(0, fd, peer_ip);
			continue;
		}

		/* --- LAN host: ensure listener is up while seats remain --- */
		bool want_accept = (nl.role == NETLINK_ROLE_HOST && !nl.inet &&
		                    nl.connected_count < (unsigned)slots);
		if (want_accept && !ensure_listener()) {
			usleep(ACCEPT_POLL_MS * 1000);
			continue;
		}

		/* Build pollfd array: [listen_fd (only if seats open), udp_fd, active peer fds] */
		struct pollfd pfds[2 * NETLINK_MAX_PEERS + 2];
		int nfds = 0;
		int listen_pos = -1, udp_pos = -1;
		int peer_pos[NETLINK_MAX_PEERS];
		int peer_fds[NETLINK_MAX_PEERS];
		int pend_pos[NETLINK_MAX_PEERS];
		for (int k = 0; k < NETLINK_MAX_PEERS; k++) {
			pend_pos[k] = -1;
			if (pending[k].fd < 0) continue;
			pend_pos[k] = nfds;
			pfds[nfds++] = (struct pollfd){ .fd = pending[k].fd, .events = POLLIN, .revents = 0 };
		}

		if (want_accept && nl.listen_fd >= 0) {
			listen_pos = nfds;
			pfds[nfds++] = (struct pollfd){ .fd = nl.listen_fd, .events = POLLIN, .revents = 0 };
		}
		if (nl.udp_fd >= 0) {
			udp_pos = nfds;
			pfds[nfds++] = (struct pollfd){ .fd = nl.udp_fd, .events = POLLIN, .revents = 0 };
		}
		pthread_mutex_lock(&nl.lock);
		for (int i = 0; i < slots; i++) {
			if (nl.peers[i].active && nl.peers[i].fd >= 0) {
				peer_pos[i] = nfds;
				peer_fds[i] = nl.peers[i].fd;
				pfds[nfds++] = (struct pollfd){ .fd = nl.peers[i].fd, .events = POLLIN, .revents = 0 };
			} else {
				peer_pos[i] = -1;
				peer_fds[i] = -1;
			}
		}
		pthread_mutex_unlock(&nl.lock);

		int pr = poll(pfds, (nfds_t)nfds, worker_poll_wait());
		if (pr < 0 && errno != EINTR) {
			char why[64];
			snprintf(why, sizeof(why), "poll error: %s", strerror(errno));
			for (int i = 0; i < slots; i++)
				if (nl.peers[i].active) drop_peer(i, why);
			continue;
		}

		/* Always drain UDP first so inputs/hashes never wait behind TCP. */
		if (pr > 0 && udp_pos >= 0 && (pfds[udp_pos].revents & POLLIN)) drain_udp();

		/* Accept new LAN guest if a seat is open: its greeting is collected
		 * with the peers' traffic (service_pending), never waited on here. */
		if (pr > 0 && listen_pos >= 0 && (pfds[listen_pos].revents & POLLIN)) {
			uint32_t peer_ip = 0;
			int fd = accept_one(&peer_ip);
			if (fd >= 0) pending_add(fd, peer_ip);
		}
		service_pending(pfds, pend_pos);

		/* Service each active peer: errors, timers, and inbound TCP frame. */
		for (int i = 0; i < slots; i++) {
			if (peer_pos[i] < 0) continue;
			short rev = pfds[peer_pos[i]].revents;
			/* A hang-up with data still waiting reads it first: the peer's
			 * last frames (inet.c flushes them before it shuts down). */
			if ((rev & (POLLERR | POLLNVAL)) || ((rev & POLLHUP) && !(rev & POLLIN))) {
				drop_peer(i, "socket error from poll");
				continue;
			}
			service_peer_timers(i);
			if (!nl.peers[i].active) continue;
			if (pr <= 0 || !(rev & POLLIN)) continue;

			pthread_mutex_lock(&nl.lock);
			unsigned queued = (nl.q_tail - nl.q_head + QUEUE_SIZE) % QUEUE_SIZE;
			pthread_mutex_unlock(&nl.lock);
			if (queued >= QUEUE_HIGH_WATER) {
				pthread_mutex_lock(&nl.lock);
				nl_now(&nl.peers[i].last_rx);
				pthread_mutex_unlock(&nl.lock);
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

			service_stream(i, peer_fds[i]);
		}
	}

	for (int k = 0; k < NETLINK_MAX_PEERS; k++) pending_close(&pending[k]);
	int slots = max_peer_slots();
	for (int i = 0; i < slots; i++)
		if (nl.peers[i].active) drop_peer(i, "worker stopping");
	return NULL;
}

//////////////////////////////////////////////////////////////////////////////
// public lifecycle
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
	for (int i = 0; i < NETLINK_MAX_PEERS; i++) {
		pthread_mutex_lock(&nl.peers[i].send_lock);
		if (nl.peers[i].fd >= 0) { close(nl.peers[i].fd); nl.peers[i].fd = -1; }
		pthread_mutex_unlock(&nl.peers[i].send_lock);
		nl.peers[i].active = false;
	}
	if (nl.udp_fd >= 0) { close(nl.udp_fd); nl.udp_fd = -1; }
	if (nl.inet) Inet_shutdown();
	nl.connected_count = 0;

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
	bool p = false;
	int slots = max_peer_slots();
	for (int i = 0; i < slots; i++) {
		if (nl.peers[i].active && nl.peers[i].peer_paused && !peer_watches_locked(i)) { p = true; break; }
	}
	pthread_mutex_unlock(&nl.lock);
	return p;
}

bool NetLink_isConnected(void) {
	pthread_mutex_lock(&nl.lock);
	bool c = nl.connected_count > 0;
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

bool NetLink_consumePeerEvent(bool* joined, uint16_t* client_id) {
	pthread_mutex_lock(&nl.lock);
	if (nl.pe_head == nl.pe_tail) {
		pthread_mutex_unlock(&nl.lock);
		return false;
	}
	if (joined) *joined = nl.peer_events[nl.pe_head].joined;
	if (client_id) *client_id = nl.peer_events[nl.pe_head].client_id;
	nl.pe_head = (nl.pe_head + 1) % PEER_EVENT_QUEUE;
	pthread_mutex_unlock(&nl.lock);
	return true;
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
	memset(nl.player_inputs, 0, sizeof(nl.player_inputs));
	memset(nl.inputs_newest, 0, sizeof(nl.inputs_newest));
	memset(nl.inputs_any, 0, sizeof(nl.inputs_any));
	memset(nl.tx_inputs, 0, sizeof(nl.tx_inputs));
	memset(nl.tx_hashes, 0, sizeof(nl.tx_hashes));
	memset(nl.tx_sent, 0, sizeof(nl.tx_sent));
	memset(nl.relay_inputs, 0, sizeof(nl.relay_inputs));
	nl.peer_hash_head = nl.peer_hash_count = 0;
	for (int i = 0; i < NETLINK_MAX_PEERS; i++) {
		nl.peers[i].req_pending = false;
		nl.peers[i].checkpoint_ack_ready = false;
	}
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
	nl.resync_begin_ready = false;
	nl.resync_commit_ready = false;
	for (int i = 0; i < NETLINK_MAX_PEERS; i++) {
		nl.peers[i].resync_request_ready = false;
		nl.peers[i].resync_ack_ready = false;
	}
	pthread_mutex_unlock(&nl.lock);
}

static bool send_command_peer(int idx, uint8_t cmd, const void* data, size_t len, uint16_t hdr_client_id) {
	if (idx < 0 || idx >= NETLINK_MAX_PEERS) return false;
	pthread_mutex_lock(&nl.lock);
	NetLinkPeer* p = &nl.peers[idx];
	if (!p->active || p->fd < 0) {
		pthread_mutex_unlock(&nl.lock);
		return false;
	}
	int fd = p->fd;
	pthread_mutex_lock(&p->send_lock);
	pthread_mutex_unlock(&nl.lock);

	bool ok = write_framed(fd, cmd, data, len, hdr_client_id);
	pthread_mutex_unlock(&p->send_lock);

	if (ok) {
		pthread_mutex_lock(&nl.lock);
		if (p->active && p->fd == fd) nl_now(&p->last_tx);
		pthread_mutex_unlock(&nl.lock);
	} else {
		drop_peer(idx, "protocol send failed");
	}
	return ok;
}

static bool send_command(uint8_t cmd, const void* data, size_t len) {
	uint16_t my_id = NetLink_localClientId();
	int slots = max_peer_slots();
	bool any = false, all_ok = true;
	for (int i = 0; i < slots; i++) {
		pthread_mutex_lock(&nl.lock);
		bool active = nl.peers[i].active;
		pthread_mutex_unlock(&nl.lock);
		if (!active) continue;
		any = true;
		if (!send_command_peer(i, cmd, data, len, my_id)) all_ok = false;
	}
	return any && all_ok;
}

bool NetLink_sendInput(uint32_t frame, uint32_t buttons) {
	return send_expiring(CMD_INPUT, frame, buttons, 0);
}

bool NetLink_sendInputAnalog(uint32_t frame, uint32_t buttons, uint32_t analog) {
	return send_expiring(CMD_INPUT, frame, buttons, analog);
}

bool NetLink_requestInputMask(uint32_t frame, unsigned missing_mask) {
	int slots = max_peer_slots();
	bool any = false, ok = true;
	uint32_t wire = htonl(frame);
	uint16_t my_id = NetLink_localClientId();

	for (int i = 0; i < slots; i++) {
		pthread_mutex_lock(&nl.lock);
		NetLinkPeer* p = &nl.peers[i];
		if (!p->active) { pthread_mutex_unlock(&nl.lock); continue; }
		if (nl.role == NETLINK_ROLE_HOST && missing_mask && !(missing_mask & (1u << p->client_id))) {
			pthread_mutex_unlock(&nl.lock);
			continue;
		}
		if (nl.role == NETLINK_ROLE_HOST) {
			unsigned slot = frame % INPUT_RING;
			RxInput* ri = &nl.player_inputs[p->client_id][slot];
			if (ri->valid && ri->frame == frame) {
				pthread_mutex_unlock(&nl.lock);
				any = true;
				continue;
			}
		}
		p->req_frame = frame;
		p->req_pending = true;
		nl_now(&p->req_sent);
		if (nl.inet) send_input_request_dgram_locked(p, frame);
		pthread_mutex_unlock(&nl.lock);

		any = true;
		if (!send_command_peer(i, CMD_INPUT_REQUEST, &wire, sizeof(wire), my_id)) ok = false;
	}
	if (any && ok) nl_log("requested missing input frame %u\n", frame);
	return any && ok;
}

bool NetLink_requestInput(uint32_t frame) {
	return NetLink_requestInputMask(frame, 0);
}

bool NetLink_getRemoteInput(uint32_t frame, uint32_t* buttons) {
	return NetLink_getRemoteInputAnalog(frame, buttons, NULL);
}

bool NetLink_getRemoteInputAnalog(uint32_t frame, uint32_t* buttons, uint32_t* analog) {
	uint16_t remote = NetLink_remoteClientId();
	pthread_mutex_lock(&nl.lock);
	unsigned slot = frame % INPUT_RING;
	RxInput* ri = &nl.player_inputs[remote][slot];
	bool ok = ri->valid && ri->frame == frame;
	if (ok && buttons) *buttons = ri->buttons;
	if (ok && analog) *analog = ri->analog;
	pthread_mutex_unlock(&nl.lock);
	return ok;
}

bool NetLink_getAllFrameInputs(uint32_t frame, uint32_t buttons[NETLINK_MAX_PLAYERS],
                               uint32_t analog[NETLINK_MAX_PLAYERS], unsigned* missing_mask) {
	unsigned miss = 0;
	pthread_mutex_lock(&nl.lock);
	unsigned slot = frame % INPUT_RING;
	unsigned n = nl.max_players;
	uint16_t me = nl.local_client_id;
	for (unsigned s = 0; s < n; s++) {
		if (s == me) continue;
		/* Watching: past the game's seats, or refused - neutral, not waited. */
		if ((nl.seats && s >= nl.seats) || (nl.absent & (1u << s))) {
			if (buttons) buttons[s] = 0;
			if (analog) analog[s] = 0;
			continue;
		}
		RxInput* ri = &nl.player_inputs[s][slot];
		if (ri->valid && ri->frame == frame) {
			if (buttons) buttons[s] = ri->buttons;
			if (analog) analog[s] = ri->analog;
		} else {
			miss |= (1u << s);
		}
	}
	pthread_mutex_unlock(&nl.lock);
	if (missing_mask) *missing_mask = miss;
	return miss == 0;
}

bool NetLink_remoteInputNewest(uint32_t* frame) {
	uint16_t remote = NetLink_remoteClientId();
	pthread_mutex_lock(&nl.lock);
	bool ok = nl.inputs_any[remote];
	if (ok && frame) *frame = nl.inputs_newest[remote];
	pthread_mutex_unlock(&nl.lock);
	return ok;
}

//////////////////////////////////////////////////////////////////////////////
// state transfers & delta compression
//////////////////////////////////////////////////////////////////////////////

static bool send_state_chunks_peer(int idx, uint32_t kind, const void* data, size_t len) {
	const uint8_t* p = data;
	uint16_t my_id = NetLink_localClientId();
	for (size_t off = 0; off < len; off += STATE_CHUNK) {
		size_t n = len - off;
		if (n > STATE_CHUNK) n = STATE_CHUNK;

		uint8_t pkt[STATE_HEADER + STATE_CHUNK];
		uint32_t hdr[3] = { htonl((uint32_t)len), htonl((uint32_t)off), htonl(kind) };
		memcpy(pkt, hdr, STATE_HEADER);
		memcpy(pkt + STATE_HEADER, p + off, n);

		if (!send_command_peer(idx, CMD_STATE, pkt, n + STATE_HEADER, my_id))
			return false;
	}
	return true;
}

static bool send_payload_peer(int idx, uint32_t kind, const void* data, size_t len) {
	if (len >= STATE_DEFLATE_MIN) {
		uLongf packed = compressBound(len);
		uint8_t* out = malloc(4 + packed);
		if (out && compress2(out + 4, &packed, data, len, 1) == Z_OK && packed + 4 < len) {
			uint32_t raw = htonl((uint32_t)len);
			memcpy(out, &raw, 4);
			nl_log("state kind=%u deflated %zu -> %lu bytes\n", (unsigned)(kind & ~STATE_FLAGS),
			       len, (unsigned long)packed + 4);
			bool ok = send_state_chunks_peer(idx, kind | STATE_DEFLATED, out, packed + 4);
			free(out);
			return ok;
		}
		free(out);
	}
	return send_state_chunks_peer(idx, kind, data, len);
}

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
	if (DELTA_HEADER + 4 + bytes >= len / 2) { free(changed); return NULL; }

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
	int slots = max_peer_slots();
	bool any = false, all_ok = true;

	/* Deflate whole payload lazily at most once if multiple peers need it whole. */
	uint8_t* whole_packed = NULL;
	size_t whole_packed_len = 0;
	bool tried_deflate = false;

	for (int i = 0; i < slots; i++) {
		pthread_mutex_lock(&nl.lock);
		NetLinkPeer* p = &nl.peers[i];
		if (!p->active) { pthread_mutex_unlock(&nl.lock); continue; }
		uint8_t* basis = NULL;
		size_t basis_len = 0;
		if (kind == NETLINK_STATE_AUTHORITATIVE) {
			basis = p->peer_basis;
			basis_len = p->peer_basis_len;
			p->peer_basis = NULL;
			p->peer_basis_len = 0;
		}
		pthread_mutex_unlock(&nl.lock);
		any = true;

		bool sent_delta = false;
		if (basis) {
			size_t delta_len = 0;
			uint32_t differ = 0, blocks = 0;
			uint8_t* delta = build_delta(data, len, basis, basis_len, &delta_len, &differ, &blocks);
			free(basis);
			uint8_t* copy = delta ? malloc(len) : NULL;
			if (delta && copy) {
				memcpy(copy, data, len);
				pthread_mutex_lock(&nl.lock);
				free(p->resend_buf);
				p->resend_buf = copy;
				p->resend_len = len;
				p->resend_kind = (uint32_t)kind;
				p->resend_requested = false;
				pthread_mutex_unlock(&nl.lock);
				nl_log("state kind=%u as a delta: %u of %u blocks differ, %zu of %zu bytes (peer %u)\n",
				       (unsigned)kind, differ, blocks, delta_len, len, p->client_id);
				if (!send_payload_peer(i, (uint32_t)kind | STATE_DELTA, delta, delta_len))
					all_ok = false;
				free(delta);
				sent_delta = true;
			} else {
				free(copy);
				if (blocks)
					nl_log("state kind=%u: %u of %u blocks differ from peer %u - sending it whole\n",
					       (unsigned)kind, differ, blocks, p->client_id);
				free(delta);
			}
		}
		if (!sent_delta) {
			if (!tried_deflate && len >= STATE_DEFLATE_MIN) {
				tried_deflate = true;
				uLongf packed = compressBound(len);
				uint8_t* out = malloc(4 + packed);
				if (out && compress2(out + 4, &packed, data, len, 1) == Z_OK && packed + 4 < len) {
					uint32_t raw = htonl((uint32_t)len);
					memcpy(out, &raw, 4);
					whole_packed = out;
					whole_packed_len = packed + 4;
					nl_log("state kind=%u deflated %zu -> %zu bytes\n",
					       (unsigned)kind, len, whole_packed_len);
				} else {
					free(out);
				}
			}
			bool ok = whole_packed
			        ? send_state_chunks_peer(i, (uint32_t)kind | STATE_DEFLATED, whole_packed, whole_packed_len)
			        : send_state_chunks_peer(i, (uint32_t)kind, data, len);
			if (!ok) all_ok = false;
		}
	}
	free(whole_packed);
	return any && all_ok;
}

bool NetLink_setStateBasis(NetLinkStateKind kind, const void* data, size_t len) {
	if (kind != NETLINK_STATE_AUTHORITATIVE || !len || len > NETLINK_MAX_STATE) return false;
	if (nl.test_no_delta) return false;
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
	bool ok = send_state_chunks_peer(0, STATE_KIND_BASIS, msg, msg_len);
	free(msg);
	if (ok) nl_log("sent block hashes of our state (%u blocks) for a delta transfer\n", count);
	return ok;
}

void NetLink_serviceStateResend(void) {
	int slots = max_peer_slots();
	for (int i = 0; i < slots; i++) {
		pthread_mutex_lock(&nl.lock);
		NetLinkPeer* p = &nl.peers[i];
		bool want = p->active && p->resend_requested && p->resend_buf;
		uint8_t* buf = want ? p->resend_buf : NULL;
		size_t len = p->resend_len;
		uint32_t kind = p->resend_kind;
		if (want) {
			p->resend_buf = NULL;
			p->resend_len = 0;
			p->resend_requested = false;
		}
		pthread_mutex_unlock(&nl.lock);
		if (!buf) continue;
		nl_log("resending state kind=%u whole after a failed delta (peer %u)\n",
		       (unsigned)kind, p->client_id);
		send_payload_peer(i, kind, buf, len);
		free(buf);
	}
}

static uint8_t* apply_delta(const uint8_t* d, size_t dlen, size_t* out_len) {
	if (dlen < DELTA_HEADER + 4) return NULL;
	uint32_t id    = ntohl(*(const uint32_t*)d);
	uint32_t total = ntohl(*(const uint32_t*)(d + 4));
	uint32_t block = ntohl(*(const uint32_t*)(d + 8));
	uint32_t count = ntohl(*(const uint32_t*)(d + DELTA_HEADER));

	pthread_mutex_lock(&nl.lock);
	uint8_t* out = NULL;
	if (nl.basis_buf && nl.basis_id == id && nl.basis_len == total && block == DELTA_BLOCK) {
		out = nl.basis_buf;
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

//////////////////////////////////////////////////////////////////////////////
// RTT stats (worst-case across active peers on host; single peer on client)
//////////////////////////////////////////////////////////////////////////////

static void sort_u32(uint32_t* a, unsigned n) {
	for (unsigned i = 1; i < n; i++) {
		uint32_t v = a[i];
		unsigned j = i;
		while (j && a[j - 1] > v) { a[j] = a[j - 1]; j--; }
		a[j] = v;
	}
}

bool NetLink_rttStats(uint32_t* median_us, uint32_t* max_us, unsigned* samples) {
	uint32_t best_med = 0, best_max = 0;
	unsigned min_n = UINT_MAX;
	bool any = false;
	int slots = max_peer_slots();

	pthread_mutex_lock(&nl.lock);
	for (int i = 0; i < slots; i++) {
		NetLinkPeer* p = &nl.peers[i];
		if (!p->active) continue;
		if (!p->rtt_count) { min_n = 0; continue; }
		uint32_t sorted[RTT_SAMPLES];
		unsigned n = p->rtt_count;
		memcpy(sorted, p->rtt_us, n * sizeof(uint32_t));
		sort_u32(sorted, n);
		if (!any || sorted[n / 2] > best_med) best_med = sorted[n / 2];
		if (!any || sorted[n - 1] > best_max) best_max = sorted[n - 1];
		if (n < min_n) min_n = n;
		any = true;
	}
	pthread_mutex_unlock(&nl.lock);

	if (samples) *samples = any ? min_n : 0;
	if (!any) return false;
	if (median_us) *median_us = best_med;
	if (max_us) *max_us = best_max;
	return true;
}

bool NetLink_rttPercentile(unsigned pct, uint32_t* us, unsigned* samples) {
	uint32_t best_val = 0;
	unsigned min_n = UINT_MAX;
	bool any = false;
	int slots = max_peer_slots();

	pthread_mutex_lock(&nl.lock);
	for (int i = 0; i < slots; i++) {
		NetLinkPeer* p = &nl.peers[i];
		if (!p->active) continue;
		if (!p->rtt_count) { min_n = 0; continue; }
		uint32_t sorted[RTT_SAMPLES];
		unsigned n = p->rtt_count;
		memcpy(sorted, p->rtt_us, n * sizeof(uint32_t));
		sort_u32(sorted, n);
		unsigned rank = (pct * n + 99) / 100;
		if (rank < 1) rank = 1;
		if (rank > n) rank = n;
		if (!any || sorted[rank - 1] > best_val) best_val = sorted[rank - 1];
		if (n < min_n) min_n = n;
		any = true;
	}
	pthread_mutex_unlock(&nl.lock);

	if (samples) *samples = any ? min_n : 0;
	if (!any) return false;
	if (us) *us = best_val;
	return true;
}

//////////////////////////////////////////////////////////////////////////////
// control messages & state take
//////////////////////////////////////////////////////////////////////////////

bool NetLink_sendLinkVerdict(bool can_pair, uint32_t reason) {
	uint32_t wire[2] = { htonl(can_pair ? 1u : 0u), htonl(reason) };
	return send_command(CMD_LINK_VERDICT, wire, sizeof(wire));
}

int NetLink_sendGbaCart(uint8_t flags) {
	int slots = max_peer_slots(), sent = 0;
	for (int i = 0; i < slots; i++) {
		pthread_mutex_lock(&nl.lock);
		bool to = nl.peers[i].active && nl.peers[i].peer_features_known &&
		          (nl.peers[i].features & NPF_GBA_CART);
		pthread_mutex_unlock(&nl.lock);
		if (to && send_command_peer(i, CMD_GBA_CART, &flags, 1, NetLink_localClientId())) sent++;
	}
	return sent;
}

int NetLink_peerGbaCarts(uint8_t* and_flags) {
	uint8_t all = 0xFF;
	int known = 0;
	pthread_mutex_lock(&nl.lock);
	int slots = max_peer_slots();
	for (int i = 0; i < slots; i++) {
		if (!nl.peers[i].active || !nl.peers[i].gba_cart_known) continue;
		all &= nl.peers[i].gba_cart;
		known++;
	}
	pthread_mutex_unlock(&nl.lock);
	if (and_flags) *and_flags = known ? all : 0;
	return known;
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
	v = htonl((uint32_t)(identity->wall_clock_utc >> 32)); memcpy(wire + 60, &v, 4);
	v = htonl((uint32_t)identity->wall_clock_utc); memcpy(wire + 64, &v, 4);
	v = htonl(identity->rom_crc32); memcpy(wire + 68, &v, 4);
	return send_command(CMD_SESSION_IDENTITY, wire, sizeof(wire));
}

bool NetLink_takeSessionIdentityFrom(uint16_t* from_id, NetLinkSessionIdentity* identity) {
	pthread_mutex_lock(&nl.lock);
	int slots = max_peer_slots();
	for (int i = 0; i < slots; i++) {
		NetLinkPeer* p = &nl.peers[i];
		if (p->active && p->session_identity_ready) {
			if (from_id) *from_id = p->client_id;
			if (identity) *identity = p->session_identity;
			p->session_identity_ready = false;
			pthread_mutex_unlock(&nl.lock);
			return true;
		}
	}
	pthread_mutex_unlock(&nl.lock);
	return false;
}

bool NetLink_takeSessionIdentity(NetLinkSessionIdentity* identity) {
	return NetLink_takeSessionIdentityFrom(NULL, identity);
}

bool NetLink_setSessionOptions(const char* text, size_t len) {
	if (len > NETLINK_MAX_PACKET) return false;
	pthread_mutex_lock(&nl.lock);
	memcpy(nl.local_options, text, len);
	nl.local_options[len] = '\0';
	nl.local_options_len = len;
	nl.local_options_set = true;
	bool connected = nl.connected_count > 0;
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

bool NetLink_takeCheckpointAckFrom(uint16_t* from_id, uint32_t* frame, uint32_t* hash, bool* matched) {
	pthread_mutex_lock(&nl.lock);
	int slots = max_peer_slots();
	for (int i = 0; i < slots; i++) {
		NetLinkPeer* p = &nl.peers[i];
		if (p->active && p->checkpoint_ack_ready) {
			if (from_id) *from_id = p->client_id;
			if (frame) *frame = p->checkpoint_ack_frame;
			if (hash) *hash = p->checkpoint_ack_hash;
			if (matched) *matched = p->checkpoint_ack_matched;
			p->checkpoint_ack_ready = false;
			pthread_mutex_unlock(&nl.lock);
			return true;
		}
	}
	pthread_mutex_unlock(&nl.lock);
	return false;
}

bool NetLink_takeCheckpointAck(uint32_t* frame, uint32_t* hash, bool* matched) {
	return NetLink_takeCheckpointAckFrom(NULL, frame, hash, matched);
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
	/* Clear any stale per-peer ACKs before broadcasting BEGIN. */
	pthread_mutex_lock(&nl.lock);
	for (int i = 0; i < NETLINK_MAX_PEERS; i++) nl.peers[i].resync_ack_ready = false;
	pthread_mutex_unlock(&nl.lock);
	uint32_t wire[3] = { htonl(epoch), htonl(resume_frame), htonl((uint32_t)kind | (arg << 8)) };
	return send_command(CMD_RESYNC_BEGIN, wire, sizeof(wire));
}

bool NetLink_ackResync(uint32_t epoch, bool loaded) {
	uint32_t wire[2] = { htonl(epoch), htonl(loaded ? 1u : 0u) };
	return send_command(CMD_RESYNC_ACK, wire, sizeof(wire));
}

bool NetLink_takeResyncRequestFrom(uint16_t* from_id, uint32_t* frame) {
	pthread_mutex_lock(&nl.lock);
	int slots = max_peer_slots();
	for (int i = 0; i < slots; i++) {
		NetLinkPeer* p = &nl.peers[i];
		if (p->active && p->resync_request_ready) {
			if (from_id) *from_id = p->client_id;
			if (frame) *frame = p->resync_request_frame;
			p->resync_request_ready = false;
			pthread_mutex_unlock(&nl.lock);
			return true;
		}
	}
	pthread_mutex_unlock(&nl.lock);
	return false;
}

bool NetLink_takeResyncRequest(uint32_t* frame) {
	return NetLink_takeResyncRequestFrom(NULL, frame);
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
	int slots = max_peer_slots();
	for (int i = 0; i < slots; i++) {
		NetLinkPeer* p = &nl.peers[i];
		if (p->active && p->resync_ack_ready) {
			*epoch = p->resync_ack_epoch;
			*loaded = p->resync_ack_loaded;
			p->resync_ack_ready = false;
			pthread_mutex_unlock(&nl.lock);
			return true;
		}
	}
	pthread_mutex_unlock(&nl.lock);
	return false;
}

bool NetLink_allResyncAcked(uint32_t epoch, bool* all_loaded) {
	pthread_mutex_lock(&nl.lock);
	int slots = max_peer_slots();
	bool any = false, loaded = true;
	for (int i = 0; i < slots; i++) {
		NetLinkPeer* p = &nl.peers[i];
		if (!p->active) continue;
		any = true;
		if (!p->resync_ack_ready || p->resync_ack_epoch != epoch) {
			pthread_mutex_unlock(&nl.lock);
			return false;
		}
		if (!p->resync_ack_loaded) loaded = false;
	}
	if (any) {
		for (int i = 0; i < slots; i++)
			if (nl.peers[i].active) nl.peers[i].resync_ack_ready = false;
	}
	pthread_mutex_unlock(&nl.lock);
	if (all_loaded) *all_loaded = loaded;
	return any;
}

bool NetLink_isInternet(void) { return nl.inet; }

bool NetLink_peerFeaturesKnown(void) {
	pthread_mutex_lock(&nl.lock);
	int slots = max_peer_slots();
	bool any = false;
	for (int i = 0; i < slots; i++) {
		if (!nl.peers[i].active) continue;
		any = true;
		if (!nl.peers[i].peer_features_known) {
			pthread_mutex_unlock(&nl.lock);
			return false;
		}
	}
	pthread_mutex_unlock(&nl.lock);
	return any;
}

bool NetLink_featureAgreed(uint32_t feature) {
	pthread_mutex_lock(&nl.lock);
	int slots = max_peer_slots();
	bool any = false;
	for (int i = 0; i < slots; i++) {
		if (!nl.peers[i].active) continue;
		any = true;
		if (!nl.peers[i].peer_features_known || (nl.peers[i].features & feature) != feature) {
			pthread_mutex_unlock(&nl.lock);
			return false;
		}
	}
	pthread_mutex_unlock(&nl.lock);
	return any;
}

bool NetLink_sendDelaySwitch(uint32_t frame, uint32_t delay) {
	pthread_mutex_lock(&nl.lock);
	for (int i = 0; i < NETLINK_MAX_PEERS; i++) nl.peers[i].switch_ack_ready = false;
	pthread_mutex_unlock(&nl.lock);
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

bool NetLink_sendDelayVerdict(uint32_t frame, bool go) {
	uint32_t wire[2] = { htonl(frame), htonl(go ? NETLINK_SWITCH_GO : NETLINK_SWITCH_CANCEL) };
	return send_command(CMD_DELAY_SWITCH, wire, sizeof(wire));
}

bool NetLink_takeDelayVerdict(uint32_t* frame, bool* go) {
	pthread_mutex_lock(&nl.lock);
	bool ok = nl.verdict_ready;
	if (ok) { *frame = nl.verdict_frame; *go = nl.verdict_go; nl.verdict_ready = false; }
	pthread_mutex_unlock(&nl.lock);
	return ok;
}

bool NetLink_sendDelaySwitchAck(uint32_t frame, bool accepted) {
	uint32_t wire[2] = { htonl(frame), htonl(accepted ? 1u : 0u) };
	return send_command(CMD_DELAY_SWITCH_ACK, wire, sizeof(wire));
}

bool NetLink_takeDelaySwitchAck(uint32_t* frame, bool* accepted) {
	pthread_mutex_lock(&nl.lock);
	int slots = max_peer_slots();
	for (int i = 0; i < slots; i++) {
		NetLinkPeer* p = &nl.peers[i];
		if (p->active && p->switch_ack_ready) {
			*frame = p->switch_ack_frame;
			*accepted = p->switch_ack_ok;
			p->switch_ack_ready = false;
			pthread_mutex_unlock(&nl.lock);
			return true;
		}
	}
	pthread_mutex_unlock(&nl.lock);
	return false;
}

bool NetLink_allDelaySwitchAcked(uint32_t frame, bool* all_accepted) {
	pthread_mutex_lock(&nl.lock);
	int slots = max_peer_slots();
	bool any = false, accepted = true;
	for (int i = 0; i < slots; i++) {
		NetLinkPeer* p = &nl.peers[i];
		if (!p->active) continue;
		any = true;
		if (!p->switch_ack_ready || p->switch_ack_frame != frame) {
			pthread_mutex_unlock(&nl.lock);
			return false;
		}
		if (!p->switch_ack_ok) accepted = false;
	}
	if (any) {
		for (int i = 0; i < slots; i++)
			if (nl.peers[i].active) nl.peers[i].switch_ack_ready = false;
	}
	pthread_mutex_unlock(&nl.lock);
	if (all_accepted) *all_accepted = accepted;
	return any;
}

bool NetLink_takeResyncCommit(uint32_t* epoch) {
	pthread_mutex_lock(&nl.lock);
	bool ok = nl.resync_commit_ready;
	if (ok) { *epoch = nl.resync_commit_epoch; nl.resync_commit_ready = false; }
	pthread_mutex_unlock(&nl.lock);
	return ok;
}

bool NetLink_send(int flags, const void* buf, size_t len, uint16_t client_id) {
	(void)flags;
	if (!buf || !len) return true;
	/* Every peer of a session must take big packets: a guest's broadcast is
	 * relayed by the host to the others. */
	size_t max = NetLink_featureAgreed(NPF_BIG_PACKETS) ? NETLINK_MAX_DATA : NETLINK_MAX_PACKET;
	if (len > max) {
		nl_log("refusing to send %zu bytes (max %zu%s)\n", len, max,
		       max == NETLINK_MAX_PACKET ? ", a peer's build takes no more" : "");
		return false;
	}
	if (nl.role == NETLINK_ROLE_HOST) {
		if (client_id == NETLINK_BROADCAST_ID) {
			return send_command(CMD_DATA, buf, len);
		}
		if (client_id >= 1 && client_id < NETLINK_MAX_PLAYERS) {
			return send_command_peer((int)(client_id - 1), CMD_DATA, buf, len, 0);
		}
		return send_command_peer(0, CMD_DATA, buf, len, 0);
	}
	/* Client: send target client_id (0=host, 0xFFFF=broadcast, 1..3=peer) when
	 * host supports NPF_MULTIPEER; otherwise stamp local id for legacy host. */
	pthread_mutex_lock(&nl.lock);
	uint16_t wire_id = (nl.peers[0].features & NPF_MULTIPEER) ? client_id : nl.local_client_id;
	pthread_mutex_unlock(&nl.lock);
	return send_command_peer(0, CMD_DATA, buf, len, wire_id);
}

bool NetLink_popPacketFrom(void* out, size_t out_cap, size_t* out_len, uint16_t* from_id) {
	pthread_mutex_lock(&nl.lock);
	if (nl.q_head == nl.q_tail) {
		pthread_mutex_unlock(&nl.lock);
		return false;
	}
	QueuedPacket* p = &nl.queue[nl.q_head];
	size_t n = p->len < out_cap ? p->len : out_cap;
	memcpy(out, p->data, n);
	*out_len = n;
	if (from_id) *from_id = p->from_id;
	free(p->data);
	p->data = NULL;
	nl.q_head = (nl.q_head + 1) % QUEUE_SIZE;
	pthread_mutex_unlock(&nl.lock);
	return true;
}

bool NetLink_popPacket(void* out, size_t out_cap, size_t* out_len) {
	return NetLink_popPacketFrom(out, out_cap, out_len, NULL);
}

unsigned NetLink_droppedPackets(void) { return nl.dropped; }
