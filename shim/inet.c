/*
 * inet - netlink's transport for internet sessions. See inet.h.
 *
 * Plaintext inside every sealed datagram starts with a tag:
 *   'E'  an ENet datagram (netlink's stream, reliable, in order)
 *   'D'  one of netlink's own datagrams (inputs and hashes, redundant)
 * ENet runs unmodified; enet_unix.c renames its socket send and receive and
 * the versions here seal and open around them.
 *
 * Threads: Inet_connect runs on netlink's worker; the bridge thread then owns
 * ENet; Inet_sendDatagram comes from the emulator thread. The pipe is shared
 * by all three, so sealing and opening hold pipe_lock.
 */
#define _GNU_SOURCE
#include "inet.h"
#include "pipe.h"
#include "turn.h"
#include "rdvline.h"

#include <arpa/inet.h>
#include <dlfcn.h>
#include <enet/enet.h>
#include <errno.h>
#include <fcntl.h>
#include <ifaddrs.h>
#include <netdb.h>
#include <poll.h>
#include <pthread.h>
#include <stdarg.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <sys/socket.h>
#include <sys/time.h>
#include <unistd.h>

#define INET_MTU    1200                       /* sealed UDP payload: safe on any path */
#define ENET_MTU    (INET_MTU - NP_OVERHEAD - 1)
#define TAG_ENET    'E'
#define TAG_DGRAM   'D'
#define PAIR_MS     30000
#define CONNECT_MS  10000
#define RESEND_MS   250
#define KNOCK_MS    200
#define RELAY_AFTER_MS  2000     /* a guest tries the host's relay once direct paths stay quiet this long */
#define TURN_TICK_MS    30000    /* in play over the relay: refresh the allocation, then the permission */
#define TURN_KEEP_MS    240000   /* a waiting host refreshes its allocation (lifetime 600 s) */

static struct {
	bool requested, enet_ready;
	bool plain;                  /* inet_plain=1: a LAN link - no rendezvous, no pipe */
	char passkey[NP_PASSKEY_LEN + 1];
	char room[16];
	char peer_spec[64], peer_file[256], stun[128];
	char rendezvous[128], purpose[16], token[24];
	int  port;

	ENetHost* host;
	ENetPeer* peer;
	NP_Pipe   pipe;
	pthread_mutex_t pipe_lock;
	bool      paired;
	struct sockaddr_in peer_addr;
	struct sockaddr_in stun_addr;

	/* TURN (host only): a relay address offered as a last candidate. */
	Turn   turn;
	bool   turn_have;            /* a login from the rendezvous server */
	double turn_fetched, turn_kept, turn_next;
	bool   turn_permit_next;     /* in play: which request the next tick sends */
	bool   via_relay;            /* the paired peer is reached through our relay */
	struct sockaddr_in permitted[4];
	int    npermitted;
	bool   target_relay[5];      /* find_peers: which targets are a relay address */

	int stream;                    /* the bridge's end of netlink's stream */
	pthread_t bridge;
	volatile bool bridge_run;
	bool bridge_started;
	void (*on_datagram)(const uint8_t*, size_t);
	unsigned long dgram_tx, dgram_rx, enet_tx, enet_rx, dropped;
	unsigned long send_errors;   /* datagrams the OS would not send, counted as lost */
	int last_send_errno;

	/* Host: passkey attempts in this process (see attempts_failed). */
	int answered, proved;
	bool lock_logged;
} in = { .room = "0000", .purpose = "game", .stream = -1, .pipe_lock = PTHREAD_MUTEX_INITIALIZER };

static char last_error[64];
static void set_error(const char* e) { snprintf(last_error, sizeof(last_error), "%s", e); }
const char* Inet_lastError(void) { return last_error; }

bool Inet_linkInfo(unsigned* rtt_ms, const char** route) {
	ENetPeer* p = in.peer;
	if (!p || p->state != ENET_PEER_STATE_CONNECTED) return false;
	if (rtt_ms) *rtt_ms = p->roundTripTime;
	if (route) *route = in.plain ? "lan" : in.via_relay ? "relay" : "direct";
	return true;
}

static void inet_log(const char* fmt, ...) {
	va_list ap;
	va_start(ap, fmt);
	fprintf(stderr, "[inet] ");
	vfprintf(stderr, fmt, ap);
	va_end(ap);
	fflush(stderr);
}

static double now_ms(void) {
	struct timespec ts;
	clock_gettime(CLOCK_MONOTONIC, &ts);
	return ts.tv_sec * 1e3 + ts.tv_nsec / 1e6;
}

//////////////////////////////////////////////////////////////////////////////
// the host's passkey attempts
//////////////////////////////////////////////////////////////////////////////

/* Every HELLO the host answers lets that guest test one passkey, so the limit
 * holds for the room and passkey over the whole armed session: not per
 * pairing (np_init starts each pipe at zero, and a failed connect pairs
 * again) and not per process (the broker and every game pair the same room).
 * The count lives in a file named by np_room_id, one byte appended per event:
 * 'a' a HELLO answered, 'e' a guest that proved the passkey. Failures are the
 * difference, so a real guest's reconnects cost nothing. Before this the
 * counter restarted with every pairing and a wrong guest could guess forever,
 * one pairing at a time (2026-11-21). */
static void attempts_path(char* out, size_t n) {
	const char* dir = getenv("NETPLAY_INET_STATE_DIR");
	char id[17];
	np_room_id(in.room, in.passkey, id);
	snprintf(out, n, "%s/netplay-inet-attempts-%s", dir && *dir ? dir : "/tmp", id);
}

static int attempts_failed(void) {
	int a = 0, e = 0, c;
	char path[320];
	attempts_path(path, sizeof(path));
	FILE* f = fopen(path, "r");
	if (f) {
		while ((c = fgetc(f)) != EOF) {
			if (c == 'a') a++;
			else if (c == 'e') e++;
		}
		fclose(f);
	}
	int file = a > e ? a - e : 0, here = in.answered - in.proved;
	return file > here ? file : here;   /* an unwritable file still limits this process */
}

static void attempts_note(char what) {
	char path[320];
	attempts_path(path, sizeof(path));
	int fd = open(path, O_WRONLY | O_CREAT | O_APPEND | O_CLOEXEC, 0600);
	if (fd < 0) { inet_log("cannot record a passkey attempt in %s: %s\n", path, strerror(errno)); return; }
	(void)!write(fd, &what, 1);
	close(fd);
}

static bool same_addr(const struct sockaddr_in* a, const struct sockaddr_in* b);

/* A CONFIRM settles the attempt the host answered, so it counts only from
 * the address that HELLO came from (in.peer_addr, set when the REPLY went
 * out). A wrong CONFIRM ends that attempt, and fuzzing found that anyone who
 * knew the host's address could end a real guest's pairing that way
 * (2026-11-28). Dropped like any stray datagram; the guest's own CONFIRM, or
 * its first DATA, still completes the pairing. */
static bool confirm_from_stranger(const uint8_t* buf, size_t n, const struct sockaddr_in* from) {
	if (n < 1 || buf[0] != 0x03 /* T_CONFIRM */) return false;
	pthread_mutex_lock(&in.pipe_lock);
	bool waiting = in.pipe.role == NP_HOST && in.pipe.state == NP_REPLIED;
	pthread_mutex_unlock(&in.pipe_lock);
	if (!waiting || same_addr(from, &in.peer_addr)) return false;
	inet_log("dropped a CONFIRM from a stranger\n");
	return true;
}

/* np_recv under the pipe lock, counting what the host answered. */
static int pipe_recv(const uint8_t* buf, size_t n, uint8_t* plain, size_t cap, uint8_t* reply, size_t* reply_len) {
	pthread_mutex_lock(&in.pipe_lock);
	int attempts = in.pipe.attempts;
	NP_State before = in.pipe.state;
	int m = np_recv(&in.pipe, buf, n, plain, cap, reply, reply_len);
	int answered = in.pipe.attempts - attempts;
	bool proved = before != NP_ESTABLISHED && in.pipe.state == NP_ESTABLISHED;
	bool host = in.pipe.role == NP_HOST;
	pthread_mutex_unlock(&in.pipe_lock);
	if (host) {
		for (; answered > 0; answered--) { in.answered++; attempts_note('a'); }
		if (proved) { in.proved++; attempts_note('e'); }
	}
	return m;
}

//////////////////////////////////////////////////////////////////////////////
// configuration
//////////////////////////////////////////////////////////////////////////////

bool Inet_configure(const char* key, const char* value) {
	if (!strcmp(key, "transport")) { in.requested = !strcmp(value, "enet"); return true; }
	if (!strcmp(key, "inet_passkey")) { snprintf(in.passkey, sizeof(in.passkey), "%s", value); return true; }
	if (!strcmp(key, "inet_room")) { snprintf(in.room, sizeof(in.room), "%s", value); return true; }
	if (!strcmp(key, "inet_plain")) { in.plain = !strcmp(value, "1"); return true; }
	if (!strcmp(key, "inet_peer")) { snprintf(in.peer_spec, sizeof(in.peer_spec), "%s", value); return true; }
	if (!strcmp(key, "inet_peer_file")) { snprintf(in.peer_file, sizeof(in.peer_file), "%s", value); return true; }
	if (!strcmp(key, "inet_stun")) { snprintf(in.stun, sizeof(in.stun), "%s", value); return true; }
	if (!strcmp(key, "inet_port")) { in.port = atoi(value); return true; }
	if (!strcmp(key, "inet_rendezvous")) { snprintf(in.rendezvous, sizeof(in.rendezvous), "%s", value); return true; }
	if (!strcmp(key, "inet_purpose")) { snprintf(in.purpose, sizeof(in.purpose), "%.15s", value); return true; }
	if (!strcmp(key, "inet_token")) { snprintf(in.token, sizeof(in.token), "%.23s", value); return true; }
	return false;
}

bool Inet_enabled(void) {
	if (!in.requested) return false;
	if (in.plain) return true;
	if (strlen(in.passkey) != NP_PASSKEY_LEN || strspn(in.passkey, NP_PASSKEY_SYMBOLS) != NP_PASSKEY_LEN) {
		inet_log("transport=enet needs inet_passkey: %d of %s\n", NP_PASSKEY_LEN, NP_PASSKEY_SYMBOLS);
		return false;
	}
	return true;
}

static bool parse_addr(const char* text, struct sockaddr_in* out) {
	char host[64];
	snprintf(host, sizeof(host), "%s", text);
	char* sep = strrchr(host, ':');
	if (!sep) sep = strrchr(host, ' ');
	if (!sep) return false;
	*sep = '\0';
	int port = atoi(sep + 1);
	memset(out, 0, sizeof(*out));
	out->sin_family = AF_INET;
	out->sin_port = htons((uint16_t)port);
	return port > 0 && port < 65536 && inet_pton(AF_INET, host, &out->sin_addr) == 1;
}

//////////////////////////////////////////////////////////////////////////////
// sealed datagrams: ENet's socket functions, and netlink's datagrams
//////////////////////////////////////////////////////////////////////////////

int enet_socket_send_plain(ENetSocket, const ENetAddress*, const ENetBuffer*, size_t);
int enet_socket_receive_plain(ENetSocket, ENetAddress*, ENetBuffer*, size_t);

static bool same_addr(const struct sockaddr_in* a, const struct sockaddr_in* b) {
	return a->sin_addr.s_addr == b->sin_addr.s_addr && a->sin_port == b->sin_port;
}

/* To the peer, through our relay when that is how it reaches us. */
static ssize_t send_to(int fd, const void* buf, size_t len, const struct sockaddr_in* to, bool relay) {
	if (!relay) return sendto(fd, buf, len, MSG_NOSIGNAL, (const struct sockaddr*)to, sizeof(*to));
	uint8_t wrapped[TURN_MAX];
	size_t n = turn_send(&in.turn, to, buf, len, wrapped);
	if (!n) return -1;
	ssize_t r = sendto(fd, wrapped, n, MSG_NOSIGNAL, (const struct sockaddr*)&in.turn.server, sizeof(in.turn.server));
	return r < 0 ? r : (ssize_t)len;
}

/* Something from our TURN server: a relayed datagram is unwrapped in place
 * (*from becomes the peer, *relayed true); anything else is consumed here.
 * Returns false when there is nothing left for the caller. */
static bool turn_unwrap(uint8_t* buf, size_t* len, struct sockaddr_in* from, bool* relayed) {
	*relayed = false;
	if (!in.turn_have || !same_addr(from, &in.turn.server)) return true;
	struct sockaddr_in peer;
	const uint8_t* data = NULL;
	size_t dl = 0;
	int code = 0;
	unsigned dropped = in.turn.unsigned_answers;
	TurnResult r = turn_input(&in.turn, buf, *len, &peer, &data, &dl, &code);
	if (in.turn.unsigned_answers != dropped)
		inet_log("turn: dropped an answer without our login's MESSAGE-INTEGRITY (%u so far)\n",
		         in.turn.unsigned_answers);
	if (r == TURN_DATA) {
		memmove(buf, data, dl);
		*len = dl;
		*from = peer;
		*relayed = true;
		return true;
	}
	if (r == TURN_RETRY) {   /* in play: send that same request again, signed, now */
		in.turn_permit_next = !in.turn_permit_next;
		in.turn_next = 0;
	}
	if (r == TURN_FAILED) {
		/* In play, a refused refresh or permission: the allocation is gone
		 * (a login expires at once when its time is up). The next pairing
		 * allocates again, and fetches a fresh login if that is refused. */
		inet_log("turn: request refused (%d %s)\n", code, in.turn.reason);
		in.turn.allocated = false;
		if (code == 401 || code == 437) in.turn_have = false;
	}
	return false;
}

static int seal_and_send(int fd, const struct sockaddr_in* to, uint8_t tag,
                         const ENetBuffer* parts, size_t count) {
	uint8_t plain[INET_MTU], out[INET_MTU + 64];
	size_t len = 1;
	plain[0] = tag;
	for (size_t i = 0; i < count; i++) {
		if (len + parts[i].dataLength > sizeof(plain)) return -1;
		memcpy(plain + len, parts[i].data, parts[i].dataLength);
		len += parts[i].dataLength;
	}
	pthread_mutex_lock(&in.pipe_lock);
	int m = np_seal(&in.pipe, plain, len, out, sizeof(out));
	pthread_mutex_unlock(&in.pipe_lock);
	if (m < 0) return -1;
	ssize_t r = send_to(fd, out, (size_t)m, to, in.via_relay && same_addr(to, &in.peer_addr));
	if (r < 0) {
		if (errno == EAGAIN || errno == EWOULDBLOCK) return 0;
		/* Anything else the OS refuses for one datagram - a full driver queue
		 * (ENOBUFS), a moment with no route while the radio re-associates -
		 * is a lost packet on a lossy path, and ENet retransmits what was
		 * reliable. Passing -1 up made enet_host_service fail and ended the
		 * whole link (the Mini Flip, on the TURN relay, 2026-11-19); a path
		 * that stays down is ENet's timeout to judge. */
		int e = errno;
		if (!in.send_errors || e != in.last_send_errno)
			inet_log("send failed (%s); counting the datagram as lost\n", strerror(e));
		in.send_errors++;
		in.last_send_errno = e;
	}
	return (int)(len - 1);
}

int enet_socket_send(ENetSocket s, const ENetAddress* a, const ENetBuffer* b, size_t count) {
	if (in.plain) {
		int r = enet_socket_send_plain(s, a, b, count);
		if (r > 0) in.enet_tx++;
		return r < 0 && (errno == ENOBUFS || errno == ENETUNREACH || errno == EHOSTUNREACH) ? 0 : r;
	}
	struct sockaddr_in to = { .sin_family = AF_INET, .sin_port = htons(a->port) };
	to.sin_addr.s_addr = a->host;
	int r = seal_and_send(s, &to, TAG_ENET, b, count);
	if (r > 0) in.enet_tx++;
	return r;
}

int enet_socket_receive(ENetSocket s, ENetAddress* a, ENetBuffer* b, size_t count) {
	if (in.plain) {
		int r = enet_socket_receive_plain(s, a, b, count);
		if (r > 0) in.enet_rx++;
		return r;
	}
	for (;;) {
		uint8_t raw[INET_MTU + 128], plain[INET_MTU + 128], reply[NP_HANDSHAKE_MAX];
		ENetBuffer rb = { raw, sizeof(raw) };
		int r = enet_socket_receive_plain(s, a, &rb, 1);
		if (r <= 0) return r;
		if (a->host == in.stun_addr.sin_addr.s_addr && htons(a->port) == in.stun_addr.sin_port) continue;
		struct sockaddr_in src = { .sin_family = AF_INET, .sin_port = htons(a->port) };
		src.sin_addr.s_addr = a->host;
		size_t rl = (size_t)r;
		bool relayed;
		if (!turn_unwrap(raw, &rl, &src, &relayed)) continue;
		r = (int)rl;
		a->host = src.sin_addr.s_addr;
		a->port = ntohs(src.sin_port);
		size_t rn = 0;
		if (confirm_from_stranger(raw, (size_t)r, &src)) { in.dropped++; continue; }
		int m = pipe_recv(raw, (size_t)r, plain, sizeof(plain), reply, &rn);
		if (rn) send_to(s, reply, rn, &src, relayed);   /* a late handshake retransmit: answer it */
		if (m <= 0) { if (m < 0) in.dropped++; continue; }
		if (plain[0] == TAG_DGRAM) {
			in.dgram_rx++;
			if (in.on_datagram) in.on_datagram(plain + 1, (size_t)(m - 1));
			continue;
		}
		if (plain[0] != TAG_ENET || count < 1 || (size_t)(m - 1) > b[0].dataLength) continue;
		memcpy(b[0].data, plain + 1, (size_t)(m - 1));
		in.enet_rx++;
		return m - 1;
	}
}

bool Inet_sendDatagram(const void* data, size_t len) {
	if (!in.paired || !in.host) return false;
	ENetBuffer part = { (void*)data, len };
	int r = seal_and_send(in.host->socket, &in.peer_addr, TAG_DGRAM, &part, 1);
	if (r > 0) in.dgram_tx++;
	return r > 0;
}

//////////////////////////////////////////////////////////////////////////////
// connecting: STUN, rendezvous stand-in, pipe pairing, ENet
//////////////////////////////////////////////////////////////////////////////

/* RFC 5389 Binding request from our socket: what the internet sees it as.
 * Logged, and kept as this device's public candidate. */
static bool stun_probe(int fd, struct sockaddr_in* mapped) {
	char host[128];
	const char* port = "3478";
	snprintf(host, sizeof(host), "%s", in.stun);
	char* colon = strrchr(host, ':');
	if (colon) { *colon = '\0'; port = colon + 1; }
	struct addrinfo hints = { .ai_family = AF_INET, .ai_socktype = SOCK_DGRAM }, *res;
	if (getaddrinfo(host, port, &hints, &res)) { inet_log("stun: cannot resolve %s\n", in.stun); return false; }
	memcpy(&in.stun_addr, res->ai_addr, sizeof(in.stun_addr));
	freeaddrinfo(res);
	uint8_t req[20] = { 0x00, 0x01, 0x00, 0x00, 0x21, 0x12, 0xA4, 0x42 };
	np_random(req + 8, 12);
	for (int attempt = 0; attempt < 6; attempt++) {
		sendto(fd, req, sizeof(req), 0, (struct sockaddr*)&in.stun_addr, sizeof(in.stun_addr));
		double end = now_ms() + 500;
		while (now_ms() < end) {
			struct pollfd pf = { fd, POLLIN, 0 };
			if (poll(&pf, 1, 50) <= 0) continue;
			uint8_t b[512];
			ssize_t n = recv(fd, b, sizeof(b), 0);
			if (n > 0 && stun_mapped(b, (size_t)n, req + 8, mapped)) {
				uint32_t a = ntohl(mapped->sin_addr.s_addr);
				inet_log("stun: mapped %u.%u.%u.%u %u\n", a >> 24, (a >> 16) & 255, (a >> 8) & 255, a & 255,
				         ntohs(mapped->sin_port));
				return true;
			}
		}
	}
	inet_log("stun: no answer from %s\n", in.stun);
	return false;
}

/* This device's own candidates: the STUN mapping first, then each interface
 * address with our UDP port - the one that works when both devices sit
 * behind the same router, which will not loop UDP back to itself. */
static int own_candidates(int fd, struct sockaddr_in* out, int max) {
	int n = 0;
	struct sockaddr_in me;
	socklen_t ml = sizeof(me);
	getsockname(fd, (struct sockaddr*)&me, &ml);
	if (in.stun[0] && n < max && stun_probe(fd, &out[n])) n++;
	struct ifaddrs* ifs = NULL;
	if (getifaddrs(&ifs) == 0) {
		for (struct ifaddrs* i = ifs; i && n < max; i = i->ifa_next) {
			if (!i->ifa_addr || i->ifa_addr->sa_family != AF_INET) continue;
			struct sockaddr_in* sa = (struct sockaddr_in*)i->ifa_addr;
			if ((ntohl(sa->sin_addr.s_addr) >> 24) == 127) continue;
			/* Not VPN tunnels: nothing outside the VPN reaches them, and a
			 * peer on the same VPN would pair through it instead of the path
			 * this is for (both test Bricks run Tailscale). */
			if (!strncmp(i->ifa_name, "tailscale", 9) || !strncmp(i->ifa_name, "tun", 3) ||
			    !strncmp(i->ifa_name, "wg", 2) || !strncmp(i->ifa_name, "zt", 2)) continue;
			out[n] = *sa;
			out[n].sin_port = me.sin_port;
			n++;
		}
		freeifaddrs(ifs);
	}
	return n;
}

static bool read_line(int fd, char* line, size_t cap, double deadline, volatile bool* running) {
	size_t n = 0;
	while (*running && now_ms() < deadline) {
		struct pollfd pf = { fd, POLLIN, 0 };
		if (poll(&pf, 1, 100) <= 0) continue;
		char c;
		ssize_t r = recv(fd, &c, 1, 0);
		if (r <= 0) return false;
		if (c == '\n') { line[n] = '\0'; return true; }
		if (n + 1 < cap) line[n++] = c;
	}
	return false;
}

/* The registration a device sends: who it is and its candidates, asked
 * afresh each time - a host's refresh also keeps its NAT mapping alive and
 * notices if it moved. Returns its length, 0 with no candidate. */
static int rdv_message(bool host, int fd, char* msg, size_t cap) {
	struct sockaddr_in mine[4];
	int nm = own_candidates(fd, mine, 4);
	if (!nm) return 0;
	int len = host ? snprintf(msg, cap, "NETPLAY-RDV 1\nHOST %s %s %s\n", in.room, in.purpose, in.token)
	               : snprintf(msg, cap, "NETPLAY-RDV 1\nJOIN %s %s\n", in.room, in.purpose);
	for (int i = 0; i < nm; i++) {
		char a[INET_ADDRSTRLEN];
		inet_ntop(AF_INET, &mine[i].sin_addr, a, sizeof(a));
		len += snprintf(msg + len, cap - (size_t)len, "CAND %s %u\n", a, ntohs(mine[i].sin_port));
	}
	if (host && in.turn.allocated) {
		char a[INET_ADDRSTRLEN];
		inet_ntop(AF_INET, &in.turn.relayed.sin_addr, a, sizeof(a));
		len += snprintf(msg + len, cap - (size_t)len, "CAND %s %u relay\n", a, ntohs(in.turn.relayed.sin_port));
	}
	len += snprintf(msg + len, cap - (size_t)len, "END\n");
	return len;
}

/* --- The rendezvous over HTTP (tools/rendezvous/worker) ------------------
 * https:// goes through the system's libcurl when there is one (loaded at
 * run time: not every firmware ships it); http:// through the few lines
 * below. Either way: POST the registration, the answer is the body. */

typedef void CURL;
#define CURLOPT_WRITEDATA        10001
#define CURLOPT_URL              10002
#define CURLOPT_POSTFIELDS       10015
#define CURLOPT_HTTPHEADER       10023
#define CURLOPT_CAINFO           10065
#define CURLOPT_POSTFIELDSIZE       60
#define CURLOPT_NOPROGRESS          43
#define CURLOPT_NOSIGNAL            99
#define CURLOPT_TIMEOUT_MS         155
#define CURLOPT_WRITEFUNCTION    20011
#define CURLOPT_XFERINFOFUNCTION 20219
#define CURLOPT_XFERINFODATA     10057
struct curl_slist;
static struct {
	bool tried;
	CURL* (*init)(void);
	int (*setopt)(CURL*, int, ...);
	int (*perform)(CURL*);
	void (*cleanup)(CURL*);
	struct curl_slist* (*slist_append)(struct curl_slist*, const char*);
	void (*slist_free)(struct curl_slist*);
} curl;

static bool curl_load(void) {
	if (curl.tried) return curl.perform != NULL;
	curl.tried = true;
	void* h = dlopen("libcurl.so.4", RTLD_NOW);
	if (!h) h = dlopen("libcurl.so", RTLD_NOW);
	if (!h) return false;
	curl.init = (CURL* (*)(void))dlsym(h, "curl_easy_init");
	curl.setopt = (int (*)(CURL*, int, ...))dlsym(h, "curl_easy_setopt");
	curl.cleanup = (void (*)(CURL*))dlsym(h, "curl_easy_cleanup");
	curl.slist_append = (struct curl_slist* (*)(struct curl_slist*, const char*))dlsym(h, "curl_slist_append");
	curl.slist_free = (void (*)(struct curl_slist*))dlsym(h, "curl_slist_free_all");
	curl.perform = (int (*)(CURL*))dlsym(h, "curl_easy_perform");
	if (!curl.init || !curl.setopt || !curl.cleanup || !curl.slist_append || !curl.slist_free) curl.perform = NULL;
	return curl.perform != NULL;
}

typedef struct { char* buf; size_t cap, len; volatile bool* running; } HttpOut;

static size_t curl_write(char* p, size_t size, size_t n, void* user) {
	HttpOut* o = user;
	size_t total = size * n, room = o->cap - 1 - o->len;
	memcpy(o->buf + o->len, p, total < room ? total : room);
	o->len += total < room ? total : room;
	o->buf[o->len] = '\0';
	return total;
}

static int curl_progress(void* user, long long a, long long b, long long c, long long d) {
	(void)a; (void)b; (void)c; (void)d;
	return *((HttpOut*)user)->running ? 0 : 1;   /* nonzero aborts */
}

/* POST body to url; the response body lands in out. Returns its length, -1
 * when the server could not be reached. */
static int http_post(const char* url, const char* body, int len, char* out, size_t cap,
                     int timeout_ms, volatile bool* running) {
	HttpOut o = { out, cap, 0, running };
	out[0] = '\0';
	if (!strncmp(url, "https://", 8)) {
		if (!curl_load()) { inet_log("rendezvous: https needs libcurl, which this device lacks\n"); return -1; }
		CURL* c = curl.init();
		if (!c) return -1;
		struct curl_slist* hdr = curl.slist_append(NULL, "Content-Type: text/plain");
		curl.setopt(c, CURLOPT_URL, url);
		curl.setopt(c, CURLOPT_POSTFIELDS, body);
		curl.setopt(c, CURLOPT_POSTFIELDSIZE, (long)len);
		curl.setopt(c, CURLOPT_HTTPHEADER, hdr);
		curl.setopt(c, CURLOPT_WRITEFUNCTION, curl_write);
		curl.setopt(c, CURLOPT_WRITEDATA, &o);
		curl.setopt(c, CURLOPT_NOSIGNAL, 1L);
		curl.setopt(c, CURLOPT_TIMEOUT_MS, (long)timeout_ms);
		curl.setopt(c, CURLOPT_NOPROGRESS, 0L);
		curl.setopt(c, CURLOPT_XFERINFOFUNCTION, curl_progress);
		curl.setopt(c, CURLOPT_XFERINFODATA, &o);
		/* Firmwares keep their CA bundle in different places. */
		static const char* bundles[] = { "/etc/ssl/certs/ca-certificates.crt", "/etc/ssl/cert.pem",
		                                 "/etc/pki/tls/certs/ca-bundle.crt", NULL };
		for (int i = 0; bundles[i]; i++)
			if (access(bundles[i], R_OK) == 0) { curl.setopt(c, CURLOPT_CAINFO, bundles[i]); break; }
		int rc = curl.perform(c);
		curl.cleanup(c);
		curl.slist_free(hdr);
		if (rc != 0) { inet_log("rendezvous: %s: curl error %d\n", url, rc); return -1; }
		return (int)o.len;
	}

	/* http://HOST[:PORT]/PATH, HTTP/1.0 so the answer is never chunked. */
	if (strncmp(url, "http://", 7)) return -1;
	char hostport[128], host[128], path[128] = "/";
	const char* slash = strchr(url + 7, '/');
	snprintf(hostport, sizeof(hostport), "%.*s", slash ? (int)(slash - url - 7) : (int)strlen(url + 7), url + 7);
	if (slash) snprintf(path, sizeof(path), "%s", slash);
	snprintf(host, sizeof(host), "%s", hostport);
	const char* port = "80";
	char* colon = strrchr(host, ':');
	if (colon) { *colon = '\0'; port = colon + 1; }
	struct addrinfo hints = { .ai_family = AF_INET, .ai_socktype = SOCK_STREAM }, *res;
	if (getaddrinfo(host, port, &hints, &res)) { inet_log("rendezvous: cannot resolve %s\n", host); return -1; }
	int s = socket(AF_INET, SOCK_STREAM, 0);
	struct timeval tv = { 5, 0 };
	if (s >= 0) setsockopt(s, SOL_SOCKET, SO_SNDTIMEO, &tv, sizeof(tv));
	if (s < 0 || connect(s, res->ai_addr, res->ai_addrlen) != 0) {
		freeaddrinfo(res);
		if (s >= 0) close(s);
		return -1;
	}
	freeaddrinfo(res);
	char req[1024];
	int n = snprintf(req, sizeof(req), "POST %s HTTP/1.0\r\nHost: %s\r\nContent-Type: text/plain\r\n"
	                 "Content-Length: %d\r\nUser-Agent: netplay\r\n\r\n%.*s", path, hostport, len, len, body);
	if (n <= 0 || n >= (int)sizeof(req) || send(s, req, (size_t)n, MSG_NOSIGNAL) != n) { close(s); return -1; }
	char raw[2048];
	size_t got = 0;
	double deadline = now_ms() + timeout_ms;
	while (*running && now_ms() < deadline && got < sizeof(raw) - 1) {
		struct pollfd pf = { s, POLLIN, 0 };
		if (poll(&pf, 1, 100) <= 0) continue;
		ssize_t r = recv(s, raw + got, sizeof(raw) - 1 - got, 0);
		if (r <= 0) break;
		got += (size_t)r;
	}
	close(s);
	raw[got] = '\0';
	char* b = strstr(raw, "\r\n\r\n");
	if (!b) return -1;
	snprintf(out, cap, "%s", b + 4);
	return (int)strlen(out);
}

static void turn_keep(int fd);

/* The rendezvous over HTTP: a host's request is held until a guest comes
 * or the server says WAIT, and it asks again at once; a guest retries a
 * missing room for RDV_JOIN_MS. Same results as rendezvous(). */
static int rendezvous_http(bool host, int fd, struct sockaddr_in* peers, int max, volatile bool* running) {
	double join_end = now_ms() + 15000;
	bool held = false, registered = false;
	char url[160];
	snprintf(url, sizeof(url), "%s%s", in.rendezvous, strstr(in.rendezvous + 8, "/") ? "" : "/v1/rdv");
	while (*running) {
		char msg[512], out[1024];
		/* A relay login is given only to a registered room: the server
		 * answers a new registration WAIT at once for this. */
		if (host && registered) turn_keep(fd);
		int len = rdv_message(host, fd, msg, sizeof(msg));
		if (len <= 0) return -1;
		int got = http_post(url, msg, len, out, sizeof(out), host ? 40000 : 10000, running);
		if (got < 0) {
			if (!*running) return -1;
			inet_log("rendezvous: cannot reach %s\n", in.rendezvous);
			set_error("cannot reach the rendezvous server");
			return -1;
		}
		int n = 0;
		bool again = false;
		char* save = NULL;
		registered = true;
		for (char* line = strtok_r(out, "\n", &save); line; line = strtok_r(NULL, "\n", &save)) {
			if (!strcmp(line, "WAIT")) {
				if (!held) inet_log("rendezvous: room %s/%s held\n", in.room, in.purpose);
				held = again = true;
				break;
			}
			if (!strncmp(line, "ERR", 3)) {
				bool noroom = strstr(line, "noroom") != NULL;
				/* Not there yet, or asked too often: wait and ask again,
				 * every 3 s - well inside the server's join limit. */
				if (!host && (noroom || strstr(line, "busy")) && now_ms() < join_end) {
					again = true;
					for (int i = 0; i < 30 && *running; i++) usleep(100 * 1000);
					break;
				}
				inet_log("rendezvous: %s (room %s/%s)\n", line, in.room, in.purpose);
				set_error(noroom ? "no host is waiting in that room"
				          : strstr(line, "taken") ? "that room is taken"
				          : strstr(line, "busy") ? "too many tries; wait a minute" : "the rendezvous server refused");
				return strstr(line, "taken") ? -2 : -1;
			}
			bool relay = false;
			if (!strncmp(line, "PEER ", 5)) {
				if (n < max && rdv_peer_line(line, &peers[n], &relay)) in.target_relay[n++] = relay;
				continue;
			}
			if (!strcmp(line, "END")) return n;
		}
		if (!again) return -1;
	}
	return -1;
}

/* ---- TURN: a relay address for a host the guest cannot reach directly ----
 * The login comes from the rendezvous Worker (POST /v1/turn), which keeps the
 * Metered key; a waiting host keeps one allocation alive and offers its
 * address as a last candidate. See turn.h. */

static bool turn_fetch(void) {
	if (strncmp(in.rendezvous, "http://", 7) && strncmp(in.rendezvous, "https://", 8)) return false;
	double now = now_ms();
	if (in.turn_have) return true;
	if (in.turn_fetched && now - in.turn_fetched < 300000) return false;   /* failed lately */
	in.turn_fetched = now;
	char url[160], out[512];
	const char* scheme_end = strstr(in.rendezvous, "://") + 3;
	const char* path = strchr(scheme_end, '/');
	snprintf(url, sizeof(url), "%.*s/v1/turn", path ? (int)(path - in.rendezvous) : (int)strlen(in.rendezvous), in.rendezvous);
	volatile bool go = true;
	char body[96];
	int bl = snprintf(body, sizeof(body), "TURN %s %s %s\n", in.room, in.purpose, in.token);
	if (http_post(url, body, bl, out, sizeof(out), 8000, &go) < 0) { inet_log("turn: no login (rendezvous unreachable)\n"); return false; }
	char host[128], user[128], pass[128];
	unsigned port;
	if (sscanf(out, "TURN %127s %u %127s %127s", host, &port, user, pass) != 4 || !port || port > 65535) {
		inet_log("turn: no relay offered (%.40s)\n", out);
		if (!strncmp(out, "ERR noroom", 10)) in.turn_fetched = 0;   /* registered too late: ask next time */
		return false;
	}
	char ps[8];
	snprintf(ps, sizeof(ps), "%u", port);
	struct addrinfo hints = { .ai_family = AF_INET, .ai_socktype = SOCK_DGRAM }, *res;
	if (getaddrinfo(host, ps, &hints, &res)) { inet_log("turn: cannot resolve %s\n", host); return false; }
	struct sockaddr_in server;
	memcpy(&server, res->ai_addr, sizeof(server));
	freeaddrinfo(res);
	turn_init(&in.turn, user, pass, &server);
	in.turn_have = true;
	return true;
}

enum { TX_ALLOCATE, TX_REFRESH, TX_PERMIT };

/* One request, waiting for its answer (up to ~4 s); a 401/438 is answered by
 * sending it again signed. Packets from anyone else meanwhile are dropped:
 * this runs before pairing, and the pipe's handshake resends. */
static bool turn_transact(int fd, int kind, const struct sockaddr_in* peers, int n, uint32_t lifetime) {
	for (int attempt = 0; attempt < 4; attempt++) {
		uint8_t m[TURN_MAX];
		size_t len = kind == TX_ALLOCATE ? turn_allocate(&in.turn, m)
		           : kind == TX_REFRESH ? turn_refresh(&in.turn, lifetime, m)
		           : turn_permit(&in.turn, peers, n, m);
		sendto(fd, m, len, 0, (struct sockaddr*)&in.turn.server, sizeof(in.turn.server));
		double end = now_ms() + 1000;
		bool again = false;
		while (!again && now_ms() < end) {
			struct pollfd pf = { fd, POLLIN, 0 };
			if (poll(&pf, 1, 50) <= 0) continue;
			uint8_t b[1500];
			struct sockaddr_in from;
			socklen_t fl = sizeof(from);
			ssize_t r = recvfrom(fd, b, sizeof(b), 0, (struct sockaddr*)&from, &fl);
			if (r <= 0 || !same_addr(&from, &in.turn.server)) continue;
			struct sockaddr_in peer;
			const uint8_t* data;
			size_t dl;
			int code = 0;
			unsigned dropped = in.turn.unsigned_answers;
			TurnResult t = turn_input(&in.turn, b, (size_t)r, &peer, &data, &dl, &code);
			if (in.turn.unsigned_answers != dropped)
				inet_log("turn: dropped an answer without our login's MESSAGE-INTEGRITY (%u so far)\n",
				         in.turn.unsigned_answers);
			if (t == TURN_OK) return true;
			if (t == TURN_RETRY) again = true;
			if (t == TURN_FAILED) { inet_log("turn: request refused (%d %s)\n", code, in.turn.reason); return false; }
		}
	}
	inet_log("turn: no answer from the relay\n");
	return false;
}

/* A waiting host: hold one allocation, refreshed as the registration is. */
static void turn_keep(int fd) {
	if (!turn_fetch()) return;
	double now = now_ms();
	if (!in.turn.allocated) {
		if (turn_transact(fd, TX_ALLOCATE, NULL, 0, 0)) {
			char a[INET_ADDRSTRLEN];
			inet_ntop(AF_INET, &in.turn.relayed.sin_addr, a, sizeof(a));
			inet_log("turn: relay address %s:%u\n", a, ntohs(in.turn.relayed.sin_port));
			in.turn_kept = now;
		} else {
			in.turn_have = false;   /* fetch a fresh login next time */
		}
		return;
	}
	if (now - in.turn_kept > TURN_KEEP_MS) {
		if (turn_transact(fd, TX_REFRESH, NULL, 0, 600)) in.turn_kept = now;
		else in.turn.allocated = false;
	}
}

/* Give the allocation back (paired directly, or done). No answer awaited. */
static void turn_release(int fd) {
	if (!in.turn.allocated) return;
	uint8_t m[TURN_MAX];
	size_t len = turn_refresh(&in.turn, 0, m);
	sendto(fd, m, len, 0, (struct sockaddr*)&in.turn.server, sizeof(in.turn.server));
	in.turn.allocated = false;
}

/* In play over the relay: keep the allocation and the permission alive. */
static void turn_tick(int fd) {
	if (!in.via_relay || !in.turn.allocated || now_ms() < in.turn_next) return;
	uint8_t m[TURN_MAX];
	size_t len = in.turn_permit_next ? turn_permit(&in.turn, in.permitted, in.npermitted, m)
	                                 : turn_refresh(&in.turn, 600, m);
	sendto(fd, m, len, 0, (struct sockaddr*)&in.turn.server, sizeof(in.turn.server));
	in.turn_permit_next = !in.turn_permit_next;
	in.turn_next = now_ms() + TURN_TICK_MS;
}

/* One registration with the rendezvous server: connect, send who we are and
 * our candidates. Returns the connected socket, or -1. */
static int rdv_register(bool host, int fd) {
	char server[128];
	const char* port = "55440";
	snprintf(server, sizeof(server), "%s", in.rendezvous);
	char* colon = strrchr(server, ':');
	if (colon) { *colon = '\0'; port = colon + 1; }
	struct addrinfo hints = { .ai_family = AF_INET, .ai_socktype = SOCK_STREAM }, *res;
	if (getaddrinfo(server, port, &hints, &res)) {
		inet_log("rendezvous: cannot resolve %s\n", in.rendezvous);
		set_error("cannot reach the rendezvous server");
		return -1;
	}
	int s = socket(AF_INET, SOCK_STREAM, 0);
	struct timeval tv = { 5, 0 };
	if (s >= 0) setsockopt(s, SOL_SOCKET, SO_SNDTIMEO, &tv, sizeof(tv));
	if (s < 0 || connect(s, res->ai_addr, res->ai_addrlen) != 0) {
		inet_log("rendezvous: cannot reach %s\n", in.rendezvous);
		set_error("cannot reach the rendezvous server");
		freeaddrinfo(res);
		if (s >= 0) close(s);
		return -1;
	}
	freeaddrinfo(res);

	char msg[512];
	int len = rdv_message(host, fd, msg, sizeof(msg));
	if (len <= 0 || send(s, msg, (size_t)len, MSG_NOSIGNAL) != len) { close(s); return -1; }
	return s;
}

/* Ask the rendezvous server for the peer's candidates (tools/rendezvous).
 * A host keeps its room held for as long as *running stays true, registering
 * again every RDV_REFRESH_MS - the new registration replaces the old before
 * the old connection closes, so a guest never finds the room missing. A guest
 * retries a missing room for a little while (the host may be a moment late).
 * Returns how many candidates came back; -1 nothing, -2 the room is taken. */
#define RDV_REFRESH_MS 25000
#define RDV_JOIN_MS    15000
static int rendezvous(bool host, int fd, struct sockaddr_in* peers, int max, volatile bool* running) {
	if (!strncmp(in.rendezvous, "http://", 7) || !strncmp(in.rendezvous, "https://", 8))
		return rendezvous_http(host, fd, peers, max, running);
	int s = -1, n = 0;
	double join_end = now_ms() + RDV_JOIN_MS;
	bool held = false;
	while (*running) {
		if (host) turn_keep(fd);
		int fresh = rdv_register(host, fd);
		if (fresh < 0) {
			if (s >= 0) { usleep(1000 * 1000); continue; }   /* the old one still holds the room */
			return -1;
		}
		if (s >= 0) close(s);
		s = fresh;
		char line[160];
		double deadline = now_ms() + (host ? RDV_REFRESH_MS : 10000);
		bool retry = false;
		while (read_line(s, line, sizeof(line), deadline, running)) {
			if (!strncmp(line, "OK", 2)) {
				if (!held) inet_log("rendezvous: room %s/%s held\n", in.room, in.purpose);
				held = true;
				continue;
			}
			if (!strncmp(line, "ERR", 3)) {
				bool noroom = strstr(line, "noroom") != NULL;
				if (!host && noroom && now_ms() < join_end) { retry = true; break; }
				if (host && strstr(line, "expired")) { retry = true; break; }
				inet_log("rendezvous: %s (room %s/%s)\n", line, in.room, in.purpose);
				set_error(noroom ? "no host is waiting in that room"
				          : strstr(line, "taken") ? "that room is taken" : "the rendezvous server refused");
				close(s);
				return strstr(line, "taken") ? -2 : -1;
			}
			bool relay = false;
			if (!strncmp(line, "PEER ", 5)) {
				if (n < max && rdv_peer_line(line, &peers[n], &relay)) in.target_relay[n++] = relay;
				continue;
			}
			if (!strcmp(line, "END")) { close(s); return n; }
		}
		if (retry) {
			close(s);
			s = -1;
			usleep(1000 * 1000);
			continue;
		}
		/* Silence until the deadline: a host refreshes (keeping s open until
		 * the new registration replaces it); a guest got no answer. */
		if (!host || !*running) break;
		if (now_ms() < deadline - 100) {   /* the server hung up: pause, register anew */
			close(s);
			s = -1;
			usleep(1000 * 1000);
		}
	}
	if (s >= 0) close(s);
	return n ? n : -1;
}

/* Is a host waiting in the configured room for a guest? The rendezvous
 * server's CHECK (2026-11-28), which changes nothing there - a JOIN would
 * spend the room's one introduction. 1 yes, 0 no such room, -1 unknown: the
 * server cannot be reached or does not know CHECK (an older one answers ERR
 * bad), and the guest then joins as it always has. */
int Inet_roomCheck(void) {
	if (!in.rendezvous[0] || !in.room[0] || !in.purpose[0]) return -1;
	char msg[96], out[256];
	int len = snprintf(msg, sizeof(msg), "NETPLAY-RDV 1\nCHECK %s %s\nEND\n", in.room, in.purpose);
	out[0] = '\0';
	if (!strncmp(in.rendezvous, "http://", 7) || !strncmp(in.rendezvous, "https://", 8)) {
		char url[160];
		snprintf(url, sizeof(url), "%s%s", in.rendezvous, strstr(in.rendezvous + 8, "/") ? "" : "/v1/rdv");
		volatile bool go = true;
		if (http_post(url, msg, len, out, sizeof(out), 8000, &go) < 0) return -1;
	} else {
		char server[128];
		const char* port = "55440";
		snprintf(server, sizeof(server), "%s", in.rendezvous);
		char* colon = strrchr(server, ':');
		if (colon) { *colon = '\0'; port = colon + 1; }
		struct addrinfo hints = { .ai_family = AF_INET, .ai_socktype = SOCK_STREAM }, *res;
		if (getaddrinfo(server, port, &hints, &res)) return -1;
		int s = socket(AF_INET, SOCK_STREAM, 0);
		struct timeval tv = { 5, 0 };
		if (s >= 0) setsockopt(s, SOL_SOCKET, SO_SNDTIMEO, &tv, sizeof(tv));
		bool ok = s >= 0 && connect(s, res->ai_addr, res->ai_addrlen) == 0 &&
		          send(s, msg, (size_t)len, MSG_NOSIGNAL) == len;
		freeaddrinfo(res);
		volatile bool go = true;
		if (!ok || !read_line(s, out, sizeof(out), now_ms() + 5000, &go)) { if (s >= 0) close(s); return -1; }
		close(s);
	}
	if (!strncmp(out, "OK", 2)) return 1;
	if (!strncmp(out, "ERR noroom", 10)) return 0;
	inet_log("rendezvous: no room check here (%.40s); joining as before\n", out);
	return -1;
}

/* Where to send: the rendezvous server's candidates, a fixed inet_peer, or
 * the stand-in's file (tests). Fills targets; returns how many. */
static int find_peers(bool host, struct sockaddr_in* targets, int max, volatile bool* running) {
	memset(in.target_relay, 0, sizeof(in.target_relay));
	if (in.rendezvous[0]) {
		int n = rendezvous(host, in.host->socket, targets, max, running);
		return n < 0 ? 0 : n;
	}
	if (in.stun[0]) { struct sockaddr_in m; stun_probe(in.host->socket, &m); }
	if (in.peer_spec[0]) {
		if (parse_addr(in.peer_spec, &targets[0])) return 1;
		inet_log("bad inet_peer '%s'\n", in.peer_spec);
		return 0;
	}
	if (!in.peer_file[0]) return 0;
	double end = now_ms() + PAIR_MS;
	while (*running && now_ms() < end) {
		FILE* f = fopen(in.peer_file, "r");
		if (f) {
			char line[96] = "";
			bool got = fgets(line, sizeof(line), f) != NULL;
			fclose(f);
			char* nl = strpbrk(line, "\r\n");
			if (nl) *nl = '\0';
			if (got && parse_addr(line, &targets[0])) return 1;
		}
		usleep(100000);
	}
	return 0;
}

static void forget_session(void) {
	pthread_mutex_lock(&in.pipe_lock);
	np_wipe(&in.pipe);
	in.paired = false;
	pthread_mutex_unlock(&in.pipe_lock);
	/* Every slot, not just a connected peer: a connect that timed out
	 * still holds the host's one slot, and the next would get none. */
	if (in.host)
		for (size_t i = 0; i < in.host->peerCount; i++)
			if (in.host->peers[i].state != ENET_PEER_STATE_DISCONNECTED) enet_peer_reset(&in.host->peers[i]);
	in.peer = NULL;
	in.via_relay = false;
}

static bool pair(bool host, volatile bool* running) {
	int fd = in.host->socket;
	uint8_t sid[NP_SID_MAX];
	size_t sid_len = (size_t)snprintf((char*)sid, sizeof(sid), "room %s", in.room);
	int left = 0;   /* np_init: 0 is the default, for a guest */
	if (host) {
		int failed = attempts_failed();
		left = NP_MAX_ATTEMPTS - failed;
		if (left <= 0) {
			/* Closed: not registered with the rendezvous again, so a guest
			 * finds no room. A new room and passkey is a new budget. */
			if (!in.lock_logged) inet_log("room %s is locked: %d passkey attempts failed\n", in.room, failed);
			in.lock_logged = true;
			set_error("room locked");
			return false;
		}
	}
	pthread_mutex_lock(&in.pipe_lock);
	np_init(&in.pipe, host ? NP_HOST : NP_GUEST, in.passkey, sid, sid_len, left);
	pthread_mutex_unlock(&in.pipe_lock);

	/* Every candidate at once: the guest sends its HELLO to each, the host
	 * knocks on each, and whichever path answers is the one kept. */
	struct sockaddr_in targets[5];
	int nt = find_peers(host, targets, 5, running);
	/* A host's rendezvous already waited out the pairing window. */
	if (host && !nt && in.rendezvous[0]) return false;
	if (!host && !nt) {
		inet_log("no peer address to reach\n");
		if (!last_error[0]) set_error("no peer address to reach");
		return false;
	}
	for (int i = 0; i < nt; i++) {
		char a[INET_ADDRSTRLEN];
		inet_ntop(AF_INET, &targets[i].sin_addr, a, sizeof(a));
		inet_log("%s %s:%u\n", host ? "knocking on" : "pairing with", a, ntohs(targets[i].sin_port));
	}
	memset(&in.peer_addr, 0, sizeof(in.peer_addr));
	in.via_relay = false;
	/* Our relay lets in only addresses we name: the guest's public ones. A
	 * relay will not serve private addresses (and refuses the whole request
	 * if one is named), and a guest on our own LAN never needs it. */
	if (host && in.turn.allocated && nt) {
		in.npermitted = 0;
		for (int i = 0; i < nt && in.npermitted < 4; i++) {
			uint32_t a = ntohl(targets[i].sin_addr.s_addr);
			bool private_ = (a >> 24) == 10 || (a >> 20) == (172u << 4 | 1) || (a >> 16) == (192u << 8 | 168) ||
			                (a >> 22) == (100u << 2 | 1) || (a >> 16) == (169u << 8 | 254) || (a >> 24) == 127;
			if (!private_) in.permitted[in.npermitted++] = targets[i];
		}
		if (!in.npermitted || !turn_transact(fd, TX_PERMIT, in.permitted, in.npermitted, 0)) turn_release(fd);
	}

	uint8_t msg[NP_HANDSHAKE_MAX], buf[INET_MTU + 256], plain[INET_MTU + 128];
	double started = now_ms();
	bool relay_tried = false;
	/* Test switch: a guest that reaches the host only through its relay, as
	 * if no direct path existed (NETPLAY_INET_RELAY_ONLY=1, or the file
	 * /tmp/netplay-inet-relay-only on a device). */
	const char* ro = getenv("NETPLAY_INET_RELAY_ONLY");
	bool relay_only = !host && ((ro && *ro == '1') || access("/tmp/netplay-inet-relay-only", F_OK) == 0);
	if (!host) np_start(&in.pipe, msg);
	double end = now_ms() + PAIR_MS, resend = 0, knock = 0;
	while (*running && now_ms() < end) {
		if (in.pipe.state == NP_ESTABLISHED || (host && in.pipe.state == NP_REPLIED)) break;
		if (!host && in.pipe.state == NP_HELLO_SENT && now_ms() >= resend) {
			size_t mn = np_resend(&in.pipe, msg);
			/* The host's relay only once the direct paths have had their
			 * chance: it costs relay traffic and a longer path. */
			bool relay_now = now_ms() - started >= RELAY_AFTER_MS || relay_only;
			for (int i = 0; mn && i < nt; i++) {
				if (in.target_relay[i] && !relay_now) continue;
				if (!in.target_relay[i] && relay_only) continue;
				if (in.target_relay[i] && !relay_tried) { inet_log("no direct answer yet: trying the host's relay\n"); relay_tried = true; }
				sendto(fd, msg, mn, 0, (struct sockaddr*)&targets[i], sizeof(targets[i]));
			}
			resend = now_ms() + RESEND_MS;
		}
		if (host && nt && in.pipe.state == NP_WAITING && now_ms() >= knock) {
			static const uint8_t knock_byte = 0xEE;   /* not a pipe message; it opens our NAT */
			for (int i = 0; i < nt; i++)
				sendto(fd, &knock_byte, 1, 0, (struct sockaddr*)&targets[i], sizeof(targets[i]));
			knock = now_ms() + KNOCK_MS;
		}
		struct pollfd pf = { fd, POLLIN, 0 };
		if (poll(&pf, 1, 50) <= 0) continue;
		struct sockaddr_in from;
		socklen_t fl = sizeof(from);
		ssize_t r = recvfrom(fd, buf, sizeof(buf), 0, (struct sockaddr*)&from, &fl);
		if (r <= 0) continue;
		if (from.sin_addr.s_addr == in.stun_addr.sin_addr.s_addr && from.sin_port == in.stun_addr.sin_port) continue;
		size_t rl = (size_t)r;
		bool relayed;
		if (!turn_unwrap(buf, &rl, &from, &relayed)) continue;
		size_t rn = 0;
		if (confirm_from_stranger(buf, rl, &from)) continue;
		NP_State before = in.pipe.state;
		int m = pipe_recv(buf, rl, plain, sizeof(plain), msg, &rn);
		/* The peer is wherever its handshake came from - for the guest, the
		 * candidate whose REPLY arrived first; for the host, through its
		 * relay if that is how the guest got in. */
		if (rn || in.pipe.state != before) { in.peer_addr = from; in.via_relay = relayed; }
		if (rn) send_to(fd, msg, rn, &from, relayed);
		if (m == NP_E_PASSKEY) { inet_log("passkey refused by the host\n"); set_error("passkey refused"); return false; }
		if (m == NP_E_LOCKED) { inet_log("too many wrong passkeys: this room is locked\n"); set_error("room locked"); return false; }
	}
	bool ok = in.pipe.state == NP_ESTABLISHED || (host && in.pipe.state == NP_REPLIED);
	if (ok) {
		char a[INET_ADDRSTRLEN];
		inet_ntop(AF_INET, &in.peer_addr.sin_addr, a, sizeof(a));
		bool through = in.via_relay;
		for (int i = 0; !host && i < nt; i++)
			if (in.target_relay[i] && same_addr(&targets[i], &in.peer_addr)) through = true;
		if (host) inet_log("paired with %s:%u%s (%d of %d passkey attempts failed before)\n", a,
		                   ntohs(in.peer_addr.sin_port), through ? " through our relay" : "",
		                   NP_MAX_ATTEMPTS - left, NP_MAX_ATTEMPTS);
		else inet_log("paired with %s:%u%s\n", a, ntohs(in.peer_addr.sin_port), through ? " (the host's relay)" : "");
		in.paired = true;
		/* Reached directly: the relay is not needed this time. */
		if (host && !in.via_relay) turn_release(fd);
		in.turn_next = now_ms() + TURN_TICK_MS;
	}
	return ok;
}

static bool enet_connect(bool host, volatile bool* running) {
	if (!host) {
		ENetAddress a = { .host = in.peer_addr.sin_addr.s_addr, .port = ntohs(in.peer_addr.sin_port) };
		if (!enet_host_connect(in.host, &a, 1, 0)) return false;
	}
	double end = now_ms() + CONNECT_MS;
	while (*running && now_ms() < end) {
		ENetEvent ev;
		int r = enet_host_service(in.host, &ev, 50);
		if (r > 0 && ev.type == ENET_EVENT_TYPE_CONNECT) {
			in.peer = ev.peer;
			/* netlink counts the peer alive while its datagrams arrive, so a
			 * reliable packet ENet is still retrying does not end the session;
			 * a link that is really gone is ENet's to notice. 15 s, not ENet's
			 * default 30, so a dead peer frees the device in reasonable time. */
			enet_peer_timeout(in.peer, 0, 5000, 15000);
			if (in.plain) {
				in.peer_addr.sin_family = AF_INET;
				in.peer_addr.sin_addr.s_addr = ev.peer->address.host;
				in.peer_addr.sin_port = htons(ev.peer->address.port);
				char a[INET_ADDRSTRLEN];
				inet_ntop(AF_INET, &in.peer_addr.sin_addr, a, sizeof(a));
				inet_log("connected over ENet (plain) with %s:%u\n", a, ev.peer->address.port);
				return true;
			}
			char fp[3];
			np_fingerprint(&in.pipe, fp);
			inet_log("connected over ENet, fingerprint %s\n", fp);
			return true;
		}
		if (r > 0 && ev.type == ENET_EVENT_TYPE_RECEIVE) enet_packet_destroy(ev.packet);
	}
	if (!in.plain || !host) inet_log("ENet did not connect\n");   /* a plain host simply had no caller yet */
	return false;
}

/* What ENet delivered and netlink has not read yet. The bridge never blocks
 * writing into the stream: netlink's worker also blocks writing into it, and
 * reads only between writes, so a bridge that waited for it to read while it
 * waited for the bridge to read deadlocked until one write gave up. Small
 * frames fill a unix socket's buffer fast (each costs ~1 KB of it), and on
 * cellular this was a 5 s stall that dropped the session (2026-11-17). */
typedef struct { uint8_t* buf; size_t len, cap, max; } Buf;

static bool buf_add(Buf* q, const void* p, size_t n) {
	if (q->len + n > q->max) return false;
	if (q->len + n > q->cap) {
		size_t cap = q->cap ? q->cap : 65536;
		while (cap < q->len + n) cap *= 2;
		uint8_t* b = realloc(q->buf, cap);
		if (!b) return false;
		q->buf = b;
		q->cap = cap;
	}
	memcpy(q->buf + q->len, p, n);
	q->len += n;
	return true;
}

static Buf toward_netlink = { .max = 16u << 20 };   /* more: netlink has stopped reading */
static size_t toward_head;

static size_t toward_pending(void) { return toward_netlink.len - toward_head; }

static bool queue_toward_netlink(const uint8_t* p, size_t n) {
	if (toward_head && toward_netlink.len + n > toward_netlink.cap) {
		size_t rem = toward_netlink.len - toward_head;
		memmove(toward_netlink.buf, toward_netlink.buf + toward_head, rem);
		toward_netlink.len = rem;
		toward_head = 0;
	}
	return buf_add(&toward_netlink, p, n);
}

/* Write as much as the stream takes now, without waiting. */
static bool flush_toward_netlink(void) {
	while (toward_head < toward_netlink.len) {
		ssize_t w = send(in.stream, toward_netlink.buf + toward_head,
		                 toward_netlink.len - toward_head,
		                 MSG_NOSIGNAL | MSG_DONTWAIT);
		if (w > 0) { toward_head += (size_t)w; continue; }
		if (w < 0 && errno == EINTR) continue;
		if (w < 0 && (errno == EAGAIN || errno == EWOULDBLOCK)) break;
		return false;
	}
	if (toward_head == toward_netlink.len) {
		toward_head = toward_netlink.len = 0;
	} else if (toward_head > toward_netlink.len / 2) {
		size_t rem = toward_netlink.len - toward_head;
		memmove(toward_netlink.buf, toward_netlink.buf + toward_head, rem);
		toward_netlink.len = rem;
		toward_head = 0;
	}
	return true;
}

/* Part of netlink's stream onto ENet's reliable channel. ENet copies the
 * bytes and fragments them; it refuses only when it cannot allocate or the
 * peer is not connected - and a refused piece would be a hole in an ordered
 * stream that netlink cannot see, so the caller ends the link instead
 * (before 2026-11-21 the result was ignored). */
static bool stream_to_enet(const uint8_t* buf, size_t n) {
	ENetPacket* pk = enet_packet_create(buf, n, ENET_PACKET_FLAG_RELIABLE);
	if (!pk) return false;
	if (!in.peer || enet_peer_send(in.peer, 0, pk) < 0) {
		if (!pk->referenceCount) enet_packet_destroy(pk);   /* not queued: still ours (ENet's rule) */
		return false;
	}
	return true;
}

/* ---- Scheduling netlink's stream (2026-11-22) ----
 * ENet sends what it was given in order, so a state transfer handed over
 * whole made a pause, a resume or a delay switch written after it wait until
 * all of it had gone - seconds for a big state over cellular. Instead the
 * bridge reads the stream as netlink's frames: state chunks wait here and go
 * to ENet only while it has few commands unsent, and urgent frames go at
 * once, so they wait behind at most what ENet is already sending. Urgent are
 * the frames whose effect does not depend on arriving after a state: flags
 * read at the next frame (pause/resume, the delay switch and its answer) and
 * frame-numbered ones that also travel as unordered datagrams (inputs,
 * hashes, input requests, round-trip probes, pings). Everything else keeps
 * its place behind the held state, so a resync's begin, state, ack and commit
 * stay in order. One ENet channel: what is on the wire still arrives in the
 * order sent. */
static uint8_t stream_class[256];
static bool stream_framed;
/* Whole frames: behind the state (a few of netlink's largest states - ENet
 * queued them without limit before); going out now. */
static Buf held = { .max = 64u << 20 }, direct = { .max = 1u << 20 };
static size_t held_head;           /* held.buf[held_head..len) is still waiting */
static uint8_t part[5 + 65535];   /* the frame being read */
static size_t part_len;
#define UNSENT_MAX 16              /* ENet commands (~1 KB each) queued unsent */

void Inet_streamClasses(const uint8_t classes[256]) {
	if (classes) memcpy(stream_class, classes, sizeof(stream_class));
	stream_framed = classes != NULL;
}

static size_t frame_len(const uint8_t* h) { return 5 + ((size_t)h[1] << 8 | h[2]); }

/* Commands ENet has not sent yet (resends included): reliable data waits on
 * outgoingSendReliableCommands in ENet 1.3.18, the rest on outgoingCommands. */
static size_t enet_unsent(void) {
	size_t n = 0;
	if (!in.peer) return 0;
	ENetList* lists[] = { &in.peer->outgoingSendReliableCommands, &in.peer->outgoingCommands };
	for (int l = 0; l < 2; l++)
		for (ENetListIterator it = enet_list_begin(lists[l]); it != enet_list_end(lists[l]); it = enet_list_next(it)) n++;
	return n;
}

/* Held frames into ENet while it keeps up (all of them with force), a few
 * KB per packet. */
static bool held_release(bool force) {
	while (held_head < held.len && (force || enet_unsent() < UNSENT_MAX)) {
		size_t end = held_head;
		while (end < held.len && end - held_head < 4096) end += frame_len(held.buf + end);
		if (!stream_to_enet(held.buf + held_head, end - held_head)) return false;
		held_head = end;
	}
	if (held_head == held.len) held.len = held_head = 0;
	else if (held_head > held.len / 2) {
		memmove(held.buf, held.buf + held_head, held.len - held_head);
		held.len -= held_head;
		held_head = 0;
	}
	return true;
}

/* Bytes read from netlink's stream. */
static bool stream_in(const uint8_t* p, size_t n) {
	if (!stream_framed) return stream_to_enet(p, n);
	while (n) {
		size_t need = (part_len < 5 ? 5 : frame_len(part)) - part_len;
		size_t take = n < need ? n : need;
		memcpy(part + part_len, p, take);
		part_len += take; p += take; n -= take;
		if (part_len < 5 || part_len < frame_len(part)) continue;
		uint8_t c = stream_class[part[0]];
		bool now = c == INET_URGENT || (c == INET_IN_ORDER && held_head == held.len);
		if (!buf_add(now ? &direct : &held, part, part_len)) return false;
		part_len = 0;
	}
	bool ok = !direct.len || stream_to_enet(direct.buf, direct.len);
	direct.len = 0;
	return ok && held_release(false);
}

/* This side is done: what netlink wrote last still reaches the peer. ENet's
 * disconnect_now drops every queued and unacknowledged reliable packet, and
 * the last thing a stream carries is often the one the other side waits for -
 * the host's core manifest answer, sent just before it closes. Over cellular
 * (100+ ms round trips) that answer was lost on half the joins ("manifest
 * exchange failed"). So forward what is left in the stream, held state
 * included, then disconnect_later, which goes once everything is
 * acknowledged, and serve ENet until the peer confirms or 2 s pass. */
static void end_gracefully(void) {
	uint8_t buf[16384];
	ssize_t n;
	while ((n = recv(in.stream, buf, sizeof(buf), MSG_DONTWAIT)) > 0)
		if (!stream_in(buf, (size_t)n)) break;
	held_release(true);
	if (part_len) stream_to_enet(part, part_len);   /* netlink ended mid-frame: as it was */
	enet_peer_disconnect_later(in.peer, 0);
	enet_uint32 until = enet_time_get() + 2000;
	while (in.peer && (int32_t)(until - enet_time_get()) > 0) {
		ENetEvent ev;
		int r = enet_host_service(in.host, &ev, 20);
		if (r < 0) break;
		if (r > 0 && ev.type == ENET_EVENT_TYPE_RECEIVE) enet_packet_destroy(ev.packet);
		else if (r > 0 && ev.type == ENET_EVENT_TYPE_DISCONNECT) in.peer = NULL;
		turn_tick(in.host->socket);
	}
}

/* netlink's stream <-> ENet's reliable channel, until either side ends. */
static void* bridge(void* arg) {
	(void)arg;
	const char* why = "stopped";
	bool drain = true;   /* this side ended it: deliver what is queued first */
	toward_netlink.len = toward_head = 0;
	held.len = held_head = direct.len = part_len = 0;
	while (in.bridge_run) {
		struct pollfd pf[2] = {
			{ in.stream, (short)(POLLIN | (toward_pending() ? POLLOUT : 0)), 0 },
			{ in.host->socket, POLLIN, 0 },
		};
		poll(pf, 2, 10);
		if (toward_pending() && !flush_toward_netlink()) { why = "netlink's end of the stream failed"; break; }
		if (pf[0].revents & (POLLIN | POLLHUP | POLLERR)) {
			uint8_t buf[16384];
			ssize_t n = recv(in.stream, buf, sizeof(buf), MSG_DONTWAIT);
			if (n > 0) {
				if (!stream_in(buf, (size_t)n)) { why = "ENet would not take the stream"; break; }
			} else if (n == 0 || (errno != EAGAIN && errno != EWOULDBLOCK && errno != EINTR)) {
				why = "netlink closed the stream";
				break;
			}
		}
		ENetEvent ev;
		int r;
		bool gone = false;
		while ((r = enet_host_service(in.host, &ev, 0)) > 0) {
			if (ev.type == ENET_EVENT_TYPE_RECEIVE) {
				bool ok = queue_toward_netlink(ev.packet->data, ev.packet->dataLength);
				enet_packet_destroy(ev.packet);
				if (!ok) { why = "netlink stopped reading (16 MB waiting)"; gone = true; break; }
			} else if (ev.type == ENET_EVENT_TYPE_DISCONNECT) {
				why = "the peer disconnected (or ENet timed it out)";
				in.peer = NULL;
				gone = true;
				break;
			}
		}
		if (r < 0) { why = in.send_errors ? "ENet service failed (after send errors)" : "ENet service failed"; gone = true; }
		if (gone) { drain = false; break; }
		if (toward_pending() && !flush_toward_netlink()) { why = "netlink's end of the stream failed"; break; }
		if (!held_release(false)) { why = "ENet would not take the stream"; break; }
		turn_tick(in.host->socket);
		enet_host_flush(in.host);
	}
	if (in.peer && drain) end_gracefully();
	if (in.peer) {
		enet_peer_disconnect_now(in.peer, 0);
		in.peer = NULL;
	}
	inet_log("bridge ends: %s (ENet %lu out, %lu in; datagrams %lu out, %lu in; %lu refused; %lu not sent)\n",
	         why, in.enet_tx, in.enet_rx, in.dgram_tx, in.dgram_rx, in.dropped, in.send_errors);
	/* What the peer sent before it left - often in the same service pass as
	 * its disconnect - goes to netlink before the end-of-stream does. */
	for (int waited = 0; toward_pending() && waited < 1000; waited += 10) {
		struct pollfd pf = { in.stream, POLLOUT, 0 };
		poll(&pf, 1, 10);
		if (!flush_toward_netlink()) break;
	}
	shutdown(in.stream, SHUT_RDWR);   /* netlink reads end-of-stream and drops */
	in.bridge_run = false;
	return NULL;
}

int Inet_connect(bool host, uint16_t default_port,
                 void (*on_datagram)(const uint8_t*, size_t), volatile bool* running) {
	last_error[0] = '\0';
	if (!in.enet_ready) {
		if (enet_initialize()) { inet_log("enet_initialize failed\n"); return -1; }
		in.enet_ready = true;
	}
	if (!in.host) {
		ENetAddress me = { .host = ENET_HOST_ANY,
		                   .port = (enet_uint16)(in.port ? in.port : host ? default_port : 0) };
		in.host = enet_host_create(&me, 1, 1, 0, 0);
		if (!in.host) { inet_log("cannot open UDP port %u\n", me.port); return -1; }
		in.host->mtu = ENET_MTU;
		struct sockaddr_in a;
		socklen_t al = sizeof(a);
		getsockname(in.host->socket, (struct sockaddr*)&a, &al);
		if (in.plain) inet_log("%s a LAN link on UDP port %u\n", host ? "hosting" : "joining", ntohs(a.sin_port));
		else inet_log("%s on UDP port %u, room %s\n", host ? "hosting" : "joining", ntohs(a.sin_port), in.room);
	}
	in.on_datagram = on_datagram;
	if (host && !in.token[0]) {
		/* Lets this host take its own room back after a reconnect; another
		 * device cannot. Random per process unless the session gives one. */
		uint8_t t[8];
		np_random(t, sizeof(t));
		for (int i = 0; i < 8; i++) snprintf(in.token + 2 * i, 3, "%02x", t[i]);
	}
	if (in.plain) {
		/* A LAN link: the host waits for a caller, the guest calls inet_peer. */
		if (!host && !parse_addr(in.peer_spec, &in.peer_addr)) { inet_log("bad inet_peer '%s'\n", in.peer_spec); return -1; }
		if (!enet_connect(host, running)) { forget_session(); return -1; }
	} else if (!pair(host, running) || !enet_connect(host, running)) { forget_session(); return -1; }

	int sv[2];
	if (socketpair(AF_UNIX, SOCK_STREAM, 0, sv) < 0) { forget_session(); return -1; }
	fcntl(sv[1], F_SETFL, fcntl(sv[1], F_GETFL, 0) | O_NONBLOCK);
	in.stream = sv[1];
	in.enet_tx = in.enet_rx = in.dgram_tx = in.dgram_rx = in.dropped = 0;
	in.bridge_run = true;
	if (pthread_create(&in.bridge, NULL, bridge, NULL) != 0) {
		close(sv[0]); close(sv[1]); in.stream = -1;
		in.bridge_run = false;
		forget_session();
		return -1;
	}
	in.bridge_started = true;
	return sv[0];
}

void Inet_disconnect(void) {
	if (in.bridge_started) {
		in.bridge_run = false;
		pthread_join(in.bridge, NULL);
		in.bridge_started = false;
	}
	if (in.stream >= 0) { close(in.stream); in.stream = -1; }
	forget_session();
}

void Inet_shutdown(void) {
	Inet_disconnect();
	if (in.host) turn_release(in.host->socket);
	if (in.host) { enet_host_destroy(in.host); in.host = NULL; }
	if (in.enet_ready) { enet_deinitialize(); in.enet_ready = false; }
	free(toward_netlink.buf); toward_netlink.buf = NULL; toward_netlink.len = toward_netlink.cap = toward_head = 0;
	free(held.buf);           held.buf = NULL;           held.len = held.cap = held_head = 0;
	free(direct.buf);         direct.buf = NULL;         direct.len = direct.cap = 0;
}
