/*
 * relcheck - the reliable channel candidates for internet play, ENet and KCP,
 * under the same workload over the encrypted datagram pipe.
 *
 *   relcheck host PORT kcp|enet [SIZES]
 *   relcheck guest ADDRESS PORT kcp|enet
 *
 * After the pipe pairs (passkey UDLRABXY, room 0000: a test), both sides send
 * 60 Hz input datagrams straight through the pipe as a session does, and the
 * host drives, over the reliable channel:
 *   - a control message every 100 ms, echoed by the guest: its round trip,
 *     idle and while a transfer is running (head-of-line blocking shows here);
 *   - state transfers, by default 14 KB (fceumm), 700 KB (picodrive) and
 *     4.4 MB (a PlayStation state), each timed until the guest's
 *     acknowledgement of an intact copy, with the bytes the host put on the
 *     wire for it.
 * Each library gets two channels, control and bulk, so a transfer need not
 * hold up control: ENet channels 0 and 1, KCP two conversations (control in
 * message mode, bulk in stream mode with length framing).
 *
 * ENet runs unmodified: its unix.c is compiled with enet_socket_send and
 * enet_socket_receive renamed to *_plain, and the versions here seal and open
 * every datagram around them, ENet's own header included.
 *
 * Tuning, from the environment: RC_KCP_NODELAY, RC_KCP_INTERVAL,
 * RC_KCP_RESEND, RC_KCP_NC, RC_KCP_WND (defaults 1 10 2 1 1024: KCP's fast
 * mode); RC_ENET_BW (bytes/s, both directions; also shrinks ENet's reliable
 * window), RC_ENET_NO_THROTTLE=1; RC_CHUNK_KB sends a state in chunks of that
 * size, each queued only once the bulk queue has drained (ENet keeps one
 * outgoing queue per peer, so a whole state queued at once holds up every
 * control message behind it). Control round trips are classed by whether a
 * transfer was running when the message was sent. Lines starting "result "
 * are for scripts.
 */
#define _GNU_SOURCE
#include <arpa/inet.h>
#include <errno.h>
#include <netdb.h>
#include <poll.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <sys/socket.h>
#include <time.h>
#include <unistd.h>

#include <enet/enet.h>
#include "../pipe.h"
#include "../vendor/kcp/ikcp.h"

#define MTU        1200                      /* UDP payload: safe on any path */
#define INNER_MTU  (MTU - NP_OVERHEAD - 1)   /* after the seal and our tag */
#define TAG_INPUT  'I'
#define TAG_KCP    'K'
#define TAG_ENET   'E'

static NP_Pipe pipe_;
static int sock = -1;
static struct sockaddr_in peer;
static int is_host, use_kcp;
static unsigned long long wire_bytes, wire_dgrams, inputs_rx, inputs_tx;

static double now_ms(void) {
	struct timespec t;
	clock_gettime(CLOCK_MONOTONIC, &t);
	return t.tv_sec * 1e3 + t.tv_nsec / 1e6;
}

static int env_int(const char* name, int def) {
	const char* v = getenv(name);
	return v && *v ? atoi(v) : def;
}

static void count_wire(int n) { if (n > 0) { wire_bytes += (unsigned)n + 28; wire_dgrams++; } }

/* A tagged datagram through the pipe, outside either library. */
static void send_sealed(uint8_t tag, const void* data, size_t n) {
	uint8_t plain[MTU], out[MTU + 64];
	if (n + 1 > sizeof(plain)) return;
	plain[0] = tag;
	memcpy(plain + 1, data, n);
	int m = np_seal(&pipe_, plain, n + 1, out, sizeof(out));
	if (m < 0) return;
	count_wire((int)sendto(sock, out, (size_t)m, 0, (struct sockaddr*)&peer, sizeof(peer)));
}

/* -------- workload, the same whichever library carries it -------- */

static void rel_send(int channel, const void* data, size_t n);

enum { M_CTL = 'c', M_CTL_ECHO = 'C', M_STATE = 't', M_STATE_ACK = 'T', M_CHUNK = 's',
       M_QUIT = 'q', M_QUIT_ACK = 'Q' };

typedef struct { double* v; int n, cap; } Samples;
static void add_sample(Samples* s, double v) {
	if (s->n == s->cap) { s->cap = s->cap ? s->cap * 2 : 256; s->v = realloc(s->v, sizeof(double) * (size_t)s->cap); }
	s->v[s->n++] = v;
}
static int cmp_d(const void* a, const void* b) { double x = *(const double*)a, y = *(const double*)b; return x < y ? -1 : x > y; }
static void print_samples(const char* what, Samples* s) {
	if (!s->n) { printf("%s: none\n", what); return; }
	qsort(s->v, (size_t)s->n, sizeof(double), cmp_d);
	printf("%s: p50 %.1f, p95 %.1f, max %.1f ms (%d)\n", what,
	       s->v[s->n / 2], s->v[(int)(s->n * 0.95)], s->v[s->n - 1], s->n);
}

static uint8_t pattern(size_t i, unsigned k) { return (uint8_t)(i * 131u + k * 7u + (i >> 9)); }

/* host */
static Samples rtt_idle, rtt_busy;
static int transfer_active, transfer_index = -1, quit_acked;
static double transfer_started;
static unsigned long long transfer_wire_start;
static size_t sizes[8];
static int nsizes;
static double transfer_ms[8];
static double transfer_wire[8];
/* guest */
static int guest_done;
static uint8_t* chunks;            /* RC_CHUNK_KB: the state being reassembled */
static size_t chunks_len, chunks_cap;

static void guest_verify(unsigned k, const uint8_t* data, size_t size) {
	size_t bad = 0;
	for (size_t i = 0; i < size; i++) if (data[i] != pattern(i, k)) { bad++; break; }
	uint8_t ack[6] = { M_STATE_ACK, (uint8_t)k, (uint8_t)!bad };
	rel_send(0, ack, sizeof(ack));
	printf("guest: state %u, %zu bytes, %s\n", k, size, bad ? "CORRUPT" : "intact");
	fflush(stdout);
}

static void on_message(int channel, const uint8_t* d, size_t n) {
	if (!n) return;
	if (is_host) {
		if (d[0] == M_CTL_ECHO && n >= 2 + sizeof(double)) {
			double t;
			memcpy(&t, d + 1, sizeof(t));
			add_sample(d[1 + sizeof(double)] ? &rtt_busy : &rtt_idle, now_ms() - t);
		} else if (d[0] == M_STATE_ACK && n >= 6) {
			unsigned k = d[1];
			if ((int)k == transfer_index && transfer_active) {
				transfer_ms[k] = now_ms() - transfer_started;
				transfer_wire[k] = (double)(wire_bytes - transfer_wire_start) / (double)sizes[k];
				transfer_active = 0;
				if (!d[2]) printf("transfer %u arrived CORRUPT\n", k);
			}
		} else if (d[0] == M_QUIT_ACK) {
			quit_acked = 1;
		}
		return;
	}
	/* guest: echo control, verify states, acknowledge */
	if (d[0] == M_CTL && n >= 2 + sizeof(double)) {
		uint8_t e[2 + sizeof(double)];
		memcpy(e, d, sizeof(e));
		e[0] = M_CTL_ECHO;
		rel_send(0, e, sizeof(e));
	} else if (d[0] == M_STATE && n >= 6) {
		guest_verify(d[1], d + 2, n - 2);
	} else if (d[0] == M_CHUNK && n >= 3) {
		/* [s][k][last][data]: appended until the last one */
		if (chunks_len + n - 3 > chunks_cap) { chunks_cap = (chunks_len + n) * 2; chunks = realloc(chunks, chunks_cap); }
		memcpy(chunks + chunks_len, d + 3, n - 3);
		chunks_len += n - 3;
		if (d[2]) { guest_verify(d[1], chunks, chunks_len); chunks_len = 0; }
	} else if (d[0] == M_QUIT) {
		uint8_t q = M_QUIT_ACK;
		rel_send(0, &q, 1);
		guest_done = 1;
	}
	(void)channel;
}

/* -------- KCP -------- */

static ikcpcb *kcp_ctl, *kcp_bulk;
static uint8_t* bulk_buf;          /* stream reassembly: [len 4][message] ... */
static size_t bulk_len, bulk_cap;

static int kcp_output(const char* buf, int len, ikcpcb* kcp, void* user) {
	(void)kcp; (void)user;
	uint8_t plain[MTU], out[MTU + 64];
	if ((size_t)len + 1 > sizeof(plain)) return -1;
	plain[0] = TAG_KCP;
	memcpy(plain + 1, buf, (size_t)len);
	int m = np_seal(&pipe_, plain, (size_t)len + 1, out, sizeof(out));
	if (m > 0) count_wire((int)sendto(sock, out, (size_t)m, 0, (struct sockaddr*)&peer, sizeof(peer)));
	return 0;
}

static ikcpcb* kcp_make(IUINT32 conv, int stream) {
	ikcpcb* k = ikcp_create(conv, NULL);
	ikcp_setoutput(k, kcp_output);
	ikcp_setmtu(k, INNER_MTU);
	ikcp_nodelay(k, env_int("RC_KCP_NODELAY", 1), env_int("RC_KCP_INTERVAL", 10),
	             env_int("RC_KCP_RESEND", 2), env_int("RC_KCP_NC", 1));
	int w = env_int("RC_KCP_WND", 1024);
	ikcp_wndsize(k, stream ? w : 128, stream ? w : 128);
	k->stream = stream;
	return k;
}

static void kcp_start(void) {
	kcp_ctl = kcp_make(1, 0);
	kcp_bulk = kcp_make(2, 1);
	printf("transport kcp: nodelay %d interval %d resend %d nc %d window %d, mtu %d\n",
	       env_int("RC_KCP_NODELAY", 1), env_int("RC_KCP_INTERVAL", 10), env_int("RC_KCP_RESEND", 2),
	       env_int("RC_KCP_NC", 1), env_int("RC_KCP_WND", 1024), INNER_MTU);
}

static void kcp_send(int channel, const void* d, size_t n) {
	if (channel == 0) { ikcp_send(kcp_ctl, d, (int)n); ikcp_flush(kcp_ctl); return; }
	uint8_t len[4] = { (uint8_t)(n >> 24), (uint8_t)(n >> 16), (uint8_t)(n >> 8), (uint8_t)n };
	ikcp_send(kcp_bulk, (const char*)len, 4);
	/* KCP refuses a send of 128 or more segments; 32 KB is about 29. */
	for (size_t off = 0; off < n; off += 32768) {
		size_t c = n - off < 32768 ? n - off : 32768;
		if (ikcp_send(kcp_bulk, (const char*)d + off, (int)c) < 0) { printf("kcp: send refused\n"); return; }
	}
	ikcp_flush(kcp_bulk);
}

static void handle_datagram(const uint8_t* in, size_t n);

static void kcp_poll(int timeout_ms) {
	IUINT32 t = (IUINT32)now_ms();
	IUINT32 next = ikcp_check(kcp_ctl, t);
	IUINT32 nb = ikcp_check(kcp_bulk, t);
	if (nb < next) next = nb;
	int wait = (int)(next - t);
	if (wait > timeout_ms) wait = timeout_ms;
	if (wait < 0) wait = 0;
	struct pollfd pf = { sock, POLLIN, 0 };
	if (poll(&pf, 1, wait) > 0) {
		uint8_t in[MTU + 64];
		ssize_t r;
		while ((r = recv(sock, in, sizeof(in), MSG_DONTWAIT)) > 0) handle_datagram(in, (size_t)r);
	}
	t = (IUINT32)now_ms();
	ikcp_update(kcp_ctl, t);
	ikcp_update(kcp_bulk, t);
	static char msg[65536];
	int m;
	while ((m = ikcp_recv(kcp_ctl, msg, sizeof(msg))) > 0) on_message(0, (uint8_t*)msg, (size_t)m);
	while ((m = ikcp_recv(kcp_bulk, msg, sizeof(msg))) > 0) {
		if (bulk_len + (size_t)m > bulk_cap) { bulk_cap = (bulk_len + (size_t)m) * 2; bulk_buf = realloc(bulk_buf, bulk_cap); }
		memcpy(bulk_buf + bulk_len, msg, (size_t)m);
		bulk_len += (size_t)m;
		for (;;) {
			if (bulk_len < 4) break;
			size_t want = (size_t)bulk_buf[0] << 24 | (size_t)bulk_buf[1] << 16 | (size_t)bulk_buf[2] << 8 | bulk_buf[3];
			if (bulk_len < 4 + want) break;
			on_message(1, bulk_buf + 4, want);
			memmove(bulk_buf, bulk_buf + 4 + want, bulk_len - 4 - want);
			bulk_len -= 4 + want;
		}
	}
}

/* -------- ENet -------- */

static ENetHost* eh;
static ENetPeer* epeer;

int enet_socket_send_plain(ENetSocket, const ENetAddress*, const ENetBuffer*, size_t);
int enet_socket_receive_plain(ENetSocket, ENetAddress*, ENetBuffer*, size_t);

int enet_socket_send(ENetSocket s, const ENetAddress* a, const ENetBuffer* b, size_t count) {
	uint8_t plain[MTU + 64], out[MTU + 128];
	size_t len = 1;
	plain[0] = TAG_ENET;
	for (size_t i = 0; i < count; i++) {
		if (len + b[i].dataLength > sizeof(plain)) return -1;
		memcpy(plain + len, b[i].data, b[i].dataLength);
		len += b[i].dataLength;
	}
	int m = np_seal(&pipe_, plain, len, out, sizeof(out));
	if (m < 0) return -1;
	ENetBuffer ob = { out, (size_t)m };
	int r = enet_socket_send_plain(s, a, &ob, 1);
	count_wire(r);
	return r > 0 ? (int)(len - 1) : r;
}

int enet_socket_receive(ENetSocket s, ENetAddress* a, ENetBuffer* b, size_t count) {
	for (;;) {
		uint8_t raw[MTU + 128], plain[MTU + 128];
		ENetBuffer rb = { raw, sizeof(raw) };
		int r = enet_socket_receive_plain(s, a, &rb, 1);
		if (r <= 0) return r;
		uint8_t reply[NP_HANDSHAKE_MAX];
		size_t rn = 0;
		int m = np_recv(&pipe_, raw, (size_t)r, plain, sizeof(plain), reply, &rn);
		if (rn) {   /* a late handshake retransmit: answer it */
			ENetBuffer ob = { reply, rn };
			enet_socket_send_plain(s, a, &ob, 1);
		}
		if (m <= 0) continue;
		if (plain[0] == TAG_INPUT) { inputs_rx++; continue; }
		if (plain[0] != TAG_ENET || count < 1 || (size_t)(m - 1) > b[0].dataLength) continue;
		memcpy(b[0].data, plain + 1, (size_t)(m - 1));
		return m - 1;
	}
}

static void enet_service(int timeout_ms) {
	ENetEvent ev;
	int r = enet_host_service(eh, &ev, (enet_uint32)timeout_ms);
	while (r > 0) {
		if (ev.type == ENET_EVENT_TYPE_CONNECT) {
			epeer = ev.peer;
			if (getenv("RC_ENET_NO_THROTTLE"))
				enet_peer_throttle_configure(epeer, 1000, ENET_PEER_PACKET_THROTTLE_SCALE, 0);
		} else if (ev.type == ENET_EVENT_TYPE_RECEIVE) {
			on_message(ev.channelID, ev.packet->data, ev.packet->dataLength);
			enet_packet_destroy(ev.packet);
		} else if (ev.type == ENET_EVENT_TYPE_DISCONNECT) {
			printf("enet: peer disconnected\n");
			epeer = NULL;
		}
		r = enet_host_service(eh, &ev, 0);
	}
}

static void enet_send_msg(int channel, const void* d, size_t n) {
	if (!epeer) return;
	enet_peer_send(epeer, (enet_uint8)channel, enet_packet_create(d, n, ENET_PACKET_FLAG_RELIABLE));
	enet_host_flush(eh);
}

static int enet_start(void) {
	if (!is_host) {
		ENetAddress a = { .host = peer.sin_addr.s_addr, .port = ntohs(peer.sin_port) };
		enet_host_connect(eh, &a, 2, 0);
	}
	double end = now_ms() + 15000;
	while (!epeer && now_ms() < end) enet_service(50);
	if (!epeer) { printf("enet: no connection\n"); return -1; }
	printf("transport enet %d.%d.%d: 2 channels, mtu %u%s\n", ENET_VERSION_MAJOR, ENET_VERSION_MINOR,
	       ENET_VERSION_PATCH, eh->mtu, getenv("RC_ENET_NO_THROTTLE") ? ", throttle off" : "");
	return 0;
}

/* -------- shared plumbing -------- */

static void rel_send(int channel, const void* data, size_t n) {
	if (use_kcp) kcp_send(channel, data, n);
	else enet_send_msg(channel, data, n);
}

static void rel_poll(int timeout_ms) {
	if (use_kcp) kcp_poll(timeout_ms);
	else enet_service(timeout_ms);
}

/* RC_CHUNK_KB: may the next chunk of a state be queued? Only once the bulk
 * channel's own queue has drained, so a state never sits in front of later
 * control messages in a library queue (ENet keeps one per peer) and the
 * library sends no faster than its acknowledgements come back. */
static int bulk_queue_low(void) {
	if (use_kcp) return ikcp_waitsnd(kcp_bulk) < 8;
	return epeer && enet_list_empty(&epeer->outgoingCommands) &&
	       enet_list_empty(&epeer->outgoingSendReliableCommands);
}

static void handle_datagram(const uint8_t* in, size_t n) {
	uint8_t plain[MTU + 64], reply[NP_HANDSHAKE_MAX];
	size_t rn = 0;
	int m = np_recv(&pipe_, in, n, plain, sizeof(plain), reply, &rn);
	if (rn) sendto(sock, reply, rn, 0, (struct sockaddr*)&peer, sizeof(peer));
	if (m <= 0) return;
	if (plain[0] == TAG_INPUT) inputs_rx++;
	else if (plain[0] == TAG_KCP && m > 1) {
		IUINT32 conv = ikcp_getconv(plain + 1);
		ikcp_input(conv == 1 ? kcp_ctl : kcp_bulk, (const char*)plain + 1, m - 1);
	}
}

/* -------- hole punching -------- */

static struct sockaddr_in stun_server;

/* Ask a STUN server (RFC 5389 Binding) what this socket looks like from the
 * internet, and print it for the test script. */
static int stun_mapped(const char* spec) {
	char host[256];
	const char* port = "3478";
	snprintf(host, sizeof(host), "%s", spec);
	char* colon = strrchr(host, ':');
	if (colon) { *colon = '\0'; port = colon + 1; }
	struct addrinfo hints = { .ai_family = AF_INET, .ai_socktype = SOCK_DGRAM }, *res;
	if (getaddrinfo(host, port, &hints, &res)) { printf("stun: cannot resolve %s\n", spec); return -1; }
	memcpy(&stun_server, res->ai_addr, sizeof(stun_server));
	freeaddrinfo(res);
	uint8_t req[20] = { 0x00, 0x01, 0x00, 0x00, 0x21, 0x12, 0xA4, 0x42 };
	np_random(req + 8, 12);
	for (int attempt = 0; attempt < 6; attempt++) {
		sendto(sock, req, sizeof(req), 0, (struct sockaddr*)&stun_server, sizeof(stun_server));
		double end = now_ms() + 500;
		while (now_ms() < end) {
			struct pollfd pf = { sock, POLLIN, 0 };
			if (poll(&pf, 1, 50) <= 0) continue;
			uint8_t b[512];
			ssize_t n = recv(sock, b, sizeof(b), 0);
			if (n < 32 || b[0] != 0x01 || b[1] != 0x01 || memcmp(b + 8, req + 8, 12)) continue;
			size_t len = (size_t)(b[2] << 8 | b[3]), off = 20;
			while (off + 12 <= 20 + len && off + 12 <= (size_t)n) {
				unsigned type = b[off] << 8 | b[off + 1], alen = b[off + 2] << 8 | b[off + 3];
				if (type == 0x0020 && alen >= 8 && b[off + 5] == 0x01) {
					unsigned p = (unsigned)(b[off + 6] << 8 | b[off + 7]) ^ 0x2112;
					uint32_t a = ((uint32_t)b[off + 8] << 24 | (uint32_t)b[off + 9] << 16 |
					              (uint32_t)b[off + 10] << 8 | b[off + 11]) ^ 0x2112A442u;
					printf("stun: mapped %u.%u.%u.%u %u\n", a >> 24, (a >> 16) & 255, (a >> 8) & 255, a & 255, p);
					return 0;
				}
				off += 4 + ((alen + 3) & ~3u);
			}
		}
	}
	printf("stun: no answer from %s\n", spec);
	return -1;
}

/* Wait for "ADDRESS PORT" in path: the peer's public address, written by the
 * test script once both sides have printed theirs. */
static int wait_peer_file(const char* path, struct sockaddr_in* out) {
	double end = now_ms() + 120000;
	while (now_ms() < end) {
		FILE* f = fopen(path, "r");
		char a[64];
		unsigned p;
		if (f) {
			int ok = fscanf(f, "%63s %u", a, &p) == 2;
			fclose(f);
			if (ok) {
				memset(out, 0, sizeof(*out));
				out->sin_family = AF_INET;
				out->sin_port = htons((uint16_t)p);
				if (inet_pton(AF_INET, a, &out->sin_addr) == 1) {
					printf("punch: peer at %s %u\n", a, p);
					return 0;
				}
			}
		}
		usleep(100000);
	}
	printf("punch: no peer address in %s\n", path);
	return -1;
}

/* The pipe's handshake on the bare socket, before either library runs. */
static int pair(void) {
	uint8_t sid[] = "room 0000";
	if (np_init(&pipe_, is_host ? NP_HOST : NP_GUEST, "UDLRABXY", sid, sizeof(sid) - 1, 0)) return -1;
	uint8_t msg[NP_HANDSHAKE_MAX], in[MTU + 64], plain[MTU + 64];

	/* Hole punching (RC_STUN, RC_PEER_FILE): learn our public address from
	 * this socket, wait for the peer's to be written to the file (the test
	 * script plays rendezvous), then both send at once so each router has
	 * an outgoing packet to match the other's against. */
	struct sockaddr_in punch;
	int punching = 0;
	if (getenv("RC_STUN") && stun_mapped(getenv("RC_STUN"))) return -1;
	if (getenv("RC_PEER_FILE")) {
		if (wait_peer_file(getenv("RC_PEER_FILE"), &punch)) return -1;
		punching = 1;
		if (!is_host) peer = punch;
	}

	double end = now_ms() + 30000, resend = 0, next_punch = 0;
	if (!is_host) np_start(&pipe_, msg);
	while (pipe_.state != NP_ESTABLISHED && now_ms() < end) {
		if (!is_host && now_ms() >= resend) {
			size_t mn = np_resend(&pipe_, msg);
			if (mn) sendto(sock, msg, mn, 0, (struct sockaddr*)&peer, sizeof(peer));
			resend = now_ms() + 250;
		}
		if (is_host && punching && pipe_.state == NP_WAITING && now_ms() >= next_punch) {
			/* Not a pipe message: the guest drops it; its job is to open our NAT. */
			static const uint8_t knock = 0xEE;
			sendto(sock, &knock, 1, 0, (struct sockaddr*)&punch, sizeof(punch));
			next_punch = now_ms() + 200;
		}
		struct pollfd pf = { sock, POLLIN, 0 };
		if (poll(&pf, 1, 50) <= 0) continue;
		struct sockaddr_in from;
		socklen_t fl = sizeof(from);
		ssize_t r = recvfrom(sock, in, sizeof(in), 0, (struct sockaddr*)&from, &fl);
		if (r <= 0) continue;
		/* A late STUN answer (type 0x0101) could pass for a HELLO's first
		 * two bytes; nothing from the STUN server is for the pipe. */
		if (from.sin_addr.s_addr == stun_server.sin_addr.s_addr && from.sin_port == stun_server.sin_port) continue;
		size_t rn = 0;
		int m = np_recv(&pipe_, in, (size_t)r, plain, sizeof(plain), msg, &rn);
		if (is_host && rn) peer = from;   /* the host learns where the guest is */
		if (rn) sendto(sock, msg, rn, 0, (struct sockaddr*)&peer, sizeof(peer));
		if (m == NP_E_PASSKEY) { printf("passkey refused\n"); return -1; }
	}
	if (pipe_.state != NP_ESTABLISHED) {
		/* The host is confirmed by the guest's first sealed datagram. */
		if (!(is_host && pipe_.state == NP_REPLIED)) { printf("pipe: no pairing\n"); return -1; }
	}
	printf("pipe: paired\n");
	return 0;
}

/* Inputs at 60 Hz both ways, as a session sends them. */
static double next_input;
static void inputs_tick(void) {
	double t = now_ms();
	if (pipe_.state != NP_ESTABLISHED || t < next_input) return;
	next_input = (next_input ? next_input : t) + 1000.0 / 60;
	uint8_t in[40] = {0};
	memcpy(in, &t, sizeof(t));
	send_sealed(TAG_INPUT, in, sizeof(in));
	inputs_tx++;
}

static int run_host(void) {
	double t = now_ms(), next_ctl = t, phase_end = t + 5000;   /* 5 s of idle control first */
	int phase = 0;   /* 0 idle, 1 transfers, 2 idle tail, 3 quitting */
	double deadline = t + 300000;
	uint8_t* blob = NULL;
	size_t chunk = (size_t)env_int("RC_CHUNK_KB", 0) * 1024, chunk_off = 0;
	if (chunk) printf("states sent in %zu KB chunks, each queued once the bulk queue drains\n", chunk / 1024);
	while (now_ms() < deadline) {
		rel_poll(5);
		inputs_tick();
		t = now_ms();
		if (pipe_.state != NP_ESTABLISHED) continue;   /* waiting for the guest's first datagram */
		if (t >= next_ctl && phase < 3) {
			/* [c][send time][a transfer was running]: echoed back whole, so
			 * a message is counted by when it was sent, not when it returned */
			uint8_t c[2 + sizeof(double)];
			c[0] = M_CTL;
			memcpy(c + 1, &t, sizeof(t));
			c[1 + sizeof(double)] = (uint8_t)transfer_active;
			rel_send(0, c, sizeof(c));
			next_ctl += 100;
		}
		if (transfer_active && chunk && chunk_off < sizes[transfer_index] && bulk_queue_low()) {
			size_t n = sizes[transfer_index], c = n - chunk_off < chunk ? n - chunk_off : chunk;
			/* blob holds [t][k][data]; a chunk goes out as [s][k][last][data] */
			uint8_t* msg = malloc(c + 3);
			msg[0] = M_CHUNK;
			msg[1] = (uint8_t)transfer_index;
			msg[2] = (uint8_t)(chunk_off + c == n);
			memcpy(msg + 3, blob + 2 + chunk_off, c);
			rel_send(1, msg, c + 3);
			free(msg);
			chunk_off += c;
		}
		if (phase == 0 && t >= phase_end) phase = 1;
		if (phase == 1 && !transfer_active && !phase_end) phase_end = t + 2000;   /* pause after each */
		if (phase == 1 && !transfer_active) {
			if (transfer_index >= 0 && t < phase_end) continue;   /* a pause between transfers */
			if (transfer_index + 1 >= nsizes) { phase = 2; phase_end = t + 3000; continue; }
			unsigned k = (unsigned)++transfer_index;
			size_t n = sizes[k];
			blob = realloc(blob, n + 2);
			blob[0] = M_STATE;
			blob[1] = (uint8_t)k;
			for (size_t i = 0; i < n; i++) blob[2 + i] = pattern(i, k);
			transfer_active = 1;
			transfer_started = now_ms();
			transfer_wire_start = wire_bytes;
			if (chunk) chunk_off = 0;   /* the loop above sends it */
			else rel_send(1, blob, n + 2);
			phase_end = 0;
		}
		if (phase == 1 && transfer_active && t - transfer_started > 120000) {
			printf("transfer %d timed out\n", transfer_index);
			transfer_ms[transfer_index] = -1;
			transfer_active = 0;
			phase_end = t;
		}
		if (phase == 2 && t >= phase_end) {
			phase = 3;
			uint8_t q = M_QUIT;
			rel_send(0, &q, 1);
			phase_end = t + 3000;
		}
		if (phase == 3 && (quit_acked || t >= phase_end)) break;
	}
	free(blob);
	const char* name = use_kcp ? "kcp" : "enet";
	print_samples("control round trip, idle", &rtt_idle);
	print_samples("control round trip, during transfers", &rtt_busy);
	for (int k = 0; k < nsizes; k++) {
		if (transfer_ms[k] < 0) { printf("state %zu bytes: TIMED OUT\n", sizes[k]); continue; }
		printf("state %zu bytes: %.0f ms, %.0f KB/s, wire %.2fx the payload\n", sizes[k], transfer_ms[k],
		       sizes[k] / 1024.0 / (transfer_ms[k] / 1000.0), transfer_wire[k]);
		printf("result transport=%s size=%zu ms=%.0f wire=%.3f\n", name, sizes[k], transfer_ms[k], transfer_wire[k]);
	}
	if (rtt_idle.n) printf("result transport=%s ctl_idle_p50=%.0f ctl_idle_p95=%.0f\n", name,
	                       rtt_idle.v[rtt_idle.n / 2], rtt_idle.v[(int)(rtt_idle.n * 0.95)]);
	if (rtt_busy.n) printf("result transport=%s ctl_busy_p50=%.0f ctl_busy_p95=%.0f ctl_busy_max=%.0f\n", name,
	                       rtt_busy.v[rtt_busy.n / 2], rtt_busy.v[(int)(rtt_busy.n * 0.95)], rtt_busy.v[rtt_busy.n - 1]);
	printf("inputs: sent %llu, received %llu; wire total %llu datagrams, %llu bytes\n",
	       inputs_tx, inputs_rx, wire_dgrams, wire_bytes);
	return quit_acked ? 0 : 1;
}

static int run_guest(void) {
	double end = now_ms() + 300000;
	while (!guest_done && now_ms() < end) { rel_poll(5); inputs_tick(); }
	double linger = now_ms() + 500;   /* let the quit acknowledgement go out */
	while (now_ms() < linger) rel_poll(5);
	printf("guest: inputs sent %llu, received %llu\n", inputs_tx, inputs_rx);
	return guest_done ? 0 : 1;
}

int main(int argc, char** argv) {
	setvbuf(stdout, NULL, _IOLBF, 0);
	const char* transport;
	int port;
	if (argc >= 4 && !strcmp(argv[1], "host")) {
		is_host = 1; port = atoi(argv[2]); transport = argv[3];
		for (int i = 4; i < argc && nsizes < 8; i++) sizes[nsizes++] = (size_t)strtoul(argv[i], NULL, 0);
	} else if (argc >= 5 && !strcmp(argv[1], "guest")) {
		port = atoi(argv[3]); transport = argv[4];
		peer.sin_family = AF_INET;
		peer.sin_port = htons((uint16_t)port);
		if (inet_pton(AF_INET, argv[2], &peer.sin_addr) != 1) { fprintf(stderr, "bad address\n"); return 2; }
	} else {
		fprintf(stderr, "usage: %s host PORT kcp|enet [SIZES...] | guest ADDRESS PORT kcp|enet\n", argv[0]);
		return 2;
	}
	if (!nsizes) { sizes[0] = 14 << 10; sizes[1] = 700 << 10; sizes[2] = 4613734; nsizes = 3; }
	use_kcp = !strcmp(transport, "kcp");
	if (!use_kcp && strcmp(transport, "enet")) { fprintf(stderr, "transport is kcp or enet\n"); return 2; }

	if (use_kcp) {
		sock = socket(AF_INET, SOCK_DGRAM, 0);
		struct sockaddr_in me = { .sin_family = AF_INET, .sin_port = htons(is_host ? (uint16_t)port : 0) };
		if (sock < 0 || bind(sock, (struct sockaddr*)&me, sizeof(me)) < 0) { perror("bind"); return 1; }
	} else {
		enet_initialize();
		ENetAddress me = { .host = ENET_HOST_ANY, .port = is_host ? (enet_uint16)port : 0 };
		eh = enet_host_create(&me, 1, 2, 0, 0);
		if (!eh) { fprintf(stderr, "enet_host_create failed\n"); return 1; }
		eh->mtu = INNER_MTU;   /* ENet's datagrams plus our seal fit in MTU */
		int bw = env_int("RC_ENET_BW", 0);   /* bytes/s; also sizes ENet's reliable window */
		if (bw > 0) { enet_host_bandwidth_limit(eh, (enet_uint32)bw, (enet_uint32)bw); printf("enet bandwidth limit %d bytes/s\n", bw); }
		sock = eh->socket;
	}
	if (pair()) return 1;
	if (use_kcp) kcp_start();
	else if (enet_start()) return 1;
	return is_host ? run_host() : run_guest();
}
