/*
 * sessionlink - the session's own connections between the devices. See
 * sessionlink.h and docs/analysis/session-link.md.
 *
 * One thread serves everything: the local socket (requests from the launcher,
 * invite.sh, the app) and every attached link's stream. A guest holds one link
 * (to its host); a host holds one per guest, up to SL_MAX_LINKS. SL_attach
 * only hands a stream over and waits for the thread to give it back.
 */
#define _GNU_SOURCE
#include "sessionlink.h"
#include "../shim/inet.h"
#include "../shim/netplay_features.h"

#include <errno.h>
#include <stdarg.h>
#include <fcntl.h>
#include <arpa/inet.h>
#include <netinet/in.h>
#include <netinet/tcp.h>
#include <poll.h>
#include <pthread.h>
#include <stdio.h>
#include <stdint.h>
#include <stdlib.h>
#include <string.h>
#include <sys/socket.h>
#include <sys/time.h>
#include <sys/un.h>
#include <time.h>
#include <unistd.h>

#define INVITE_WAIT_MS 4000
/* Host: a guest lost this long is dropped from the session, as if it had left,
 * so the others play on without it (NETPLAY_LOST_DROP_MS overrides, for tests). */
#define LOST_DROP_MS   60000
#define END_WAIT_MS    2000
#define MAX_PENDING    8
#define MAX_RELAYS     8
#define FIELD          256
#define STATUS_MAX     2048
/* A host's records: one per guest, and a spare where a new stream waits
 * until it names itself (a guest coming back takes its own record then). */
#define RECORDS        (SL_MAX_LINKS + 1)

enum { PEND_INVITE = 1, PEND_END };

/* One peer: the host, on a guest; a guest, on the host. The record outlives
 * its stream, so a guest that drops shows as lost (or left) and takes its
 * record back when it links again under the same nickname. */
typedef struct {
	bool     used;
	int      fd;                /* the stream, -1 while not linked */
	bool     tcp;               /* a TCP stream (LAN): its own round trip */
	bool     hello_sent;
	bool     left;              /* the guest ended its session (LEFT), or was dropped */
	bool     dropped;           /* host: left because it was lost for LOST_DROP_MS */
	bool     resync;            /* host: tell it CHANGED once greeted (back after a drop) */
	double   lost_at;           /* host: when its stream ended (0 while linked) */
	bool     acked_end;         /* ENDED heard for the pending END */
	char     nick[32];
	/* The peer's NPF_* bits from its HELLO's fifth field; a HELLO without
	 * one is a build from before it (none). New messages on the link are
	 * gated on these, as the shim's are (docs/compatibility.md). */
	uint32_t features;
	char     ip[48];            /* a TCP guest's address (the shim seats it by this) */
	int      seat;              /* host: this guest's player number, 2-4 (0 until named) */
	char     rbuf[4096];
	size_t   rlen;
} Link;

static struct {
	char state[512];
	bool host;
	char nick[32];
	SL_Handlers h;

	pthread_mutex_t lock;
	pthread_cond_t  cond;
	pthread_t thread;
	bool started;
	volatile bool run;

	int  sock;                 /* the local socket (SL_socketName) */
	bool ever;                 /* a link has been up this session */
	Link link[RECORDS];   /* the guests, and one for a stream not yet named */

	struct {
		int kind;
		char nonce[24];
		struct sockaddr_un from;
		socklen_t fromlen;
		double deadline;
	} pend[MAX_PENDING];
	/* Host: invitations a guest sent, passed on to the others; their answers
	 * go back to that guest. */
	struct { char nonce[24]; char origin[32]; } relay[MAX_RELAYS];
	int  relay_next;
	char seen[16][24];         /* invitations already acted on */
	int  seen_next;
	/* This device's last invitation and the answers to it so far. */
	char my_nonce[24];
	char answers[256];
	double status_at;
	char status_last[STATUS_MAX];
	/* Host: the player list changed since the guests last heard it. */
	bool players_dirty;
	/* Guest: the host's player list (PLAYERS): this device's seat, and each
	 * player as seat, state and nickname; empty from a host before it. */
	int  you;
	int  roster_n;
	struct { int seat; char state[12]; char nick[32]; } roster[4];
} sl = { .lock = PTHREAD_MUTEX_INITIALIZER, .cond = PTHREAD_COND_INITIALIZER, .sock = -1 };

static void sl_log(const char* fmt, ...) __attribute__((format(printf, 1, 2)));
static void sl_log(const char* fmt, ...) {
	va_list ap;
	va_start(ap, fmt);
	fprintf(stderr, "[link] ");
	vfprintf(stderr, fmt, ap);
	va_end(ap);
}

static double now_ms(void) {
	struct timespec ts;
	clock_gettime(CLOCK_MONOTONIC, &ts);
	return ts.tv_sec * 1e3 + ts.tv_nsec / 1e6;
}

/* Tabs and newlines would split a field: a nickname or path never has them,
 * and anything that does is refused rather than mangled. */
static bool clean(const char* s) { return !strpbrk(s, "\t\n\r"); }

static bool write_all(int fd, const char* p, size_t n) {
	while (n) {
		ssize_t w = send(fd, p, n, MSG_NOSIGNAL);
		if (w < 0 && errno == EINTR) continue;
		if (w <= 0) return false;
		p += w;
		n -= (size_t)w;
	}
	return true;
}

static bool linked(const Link* k) { return k->used && k->fd >= 0; }

/* Caller holds the lock. */
static bool link_send(Link* k, const char* line) {
	if (!linked(k)) return false;
	return write_all(k->fd, line, strlen(line));
}

/* To every linked, named peer but `except` (a guest has one); how many took it. */
static int send_all(const char* line, const Link* except) {
	int n = 0;
	for (int i = 0; i < RECORDS; i++)
		if (&sl.link[i] != except && sl.link[i].nick[0] && link_send(&sl.link[i], line)) n++;
	return n;
}

static void reply_to(const struct sockaddr_un* to, socklen_t tolen, const char* text) {
	sendto(sl.sock, text, strlen(text), MSG_DONTWAIT, (const struct sockaddr*)to, tolen);
}

static void write_file(const char* name, const char* text) {
	char path[600], tmp[620];
	snprintf(path, sizeof(path), "%s/%s", sl.state, name);
	snprintf(tmp, sizeof(tmp), "%s.tmp.%d", path, getpid());
	FILE* f = fopen(tmp, "w");
	if (!f) return;
	fputs(text, f);
	if (fclose(f) == 0) rename(tmp, path);
	else remove(tmp);
}

/* Route and round trip of one link: ENet's for a stream from Inet_connect
 * (one per process), the kernel's for a TCP one. */
static void link_route(const Link* k, const char** route, unsigned* rtt) {
	*route = "";
	*rtt = 0;
	if (!linked(k)) return;
	if (k->tcp) {
		struct tcp_info ti;
		socklen_t tl = sizeof(ti);
		*route = "lan";
		if (getsockopt(k->fd, IPPROTO_TCP, TCP_INFO, &ti, &tl) == 0) *rtt = ti.tcpi_rtt / 1000;
		return;
	}
	if (!Inet_linkInfo(rtt, route)) { *route = ""; *rtt = 0; }
}

static const char* link_state(const Link* k) {
	return k->left ? "left" : linked(k) ? "connected" : "lost";
}

/* The host's guests by seat, p2 first. Caller holds the lock. */
static int seated(const Link* out[SL_MAX_LINKS]) {
	int n = 0;
	for (int seat = 2; seat <= SL_MAX_LINKS + 1; seat++)
		for (int i = 0; i < RECORDS; i++)
			if (sl.link[i].used && sl.link[i].nick[0] && sl.link[i].seat == seat) out[n++] = &sl.link[i];
	return n;
}

/* The lowest free seat for a guest the host just learned the name of. */
static int free_seat(void) {
	for (int seat = 2; seat <= SL_MAX_LINKS + 1; seat++) {
		bool taken = false;
		for (int i = 0; i < RECORDS; i++) if (sl.link[i].used && sl.link[i].seat == seat) taken = true;
		if (!taken) return seat;
	}
	return 0;
}

/* Every player, p1 (the host) first: players=, you= (this device's seat) and
 * player_N_nick/_state (host, connected, lost, left); on the host also
 * player_N_ip for a guest linked over TCP, which the shim seats by. */
static size_t players_text(char* out, size_t n) {
	size_t w = 0;
#define PUT(...) do { if (w < n) w += (size_t)snprintf(out + w, n - w, __VA_ARGS__); } while (0)
	if (sl.host) {
		const Link* g[SL_MAX_LINKS];
		int count = seated(g);
		PUT("players=%d\nyou=1\nplayer_1_nick=%s\nplayer_1_state=host\n", count + 1, sl.nick);
		for (int i = 0; i < count; i++) {
			PUT("player_%d_nick=%s\nplayer_%d_state=%s\n", g[i]->seat, g[i]->nick, g[i]->seat, link_state(g[i]));
			if (g[i]->ip[0]) PUT("player_%d_ip=%s\n", g[i]->seat, g[i]->ip);
		}
	} else if (sl.roster_n) {
		PUT("players=%d\nyou=%d\n", sl.roster_n, sl.you);
		for (int i = 0; i < sl.roster_n; i++)
			PUT("player_%d_nick=%s\nplayer_%d_state=%s\n", sl.roster[i].seat, sl.roster[i].nick,
			    sl.roster[i].seat, sl.roster[i].state);
	} else if (sl.link[0].used && sl.link[0].nick[0]) {
		/* A host from before PLAYERS: the host and this device. */
		PUT("players=2\nyou=2\nplayer_1_nick=%s\nplayer_1_state=host\nplayer_2_nick=%s\nplayer_2_state=connected\n",
		    sl.link[0].nick, sl.nick);
	}
#undef PUT
	return w < n ? w : n;
}

/* Host: tell every linked guest the player list and its own seat:
 * PLAYERS <your seat> <seat:state:nick>... Caller holds the lock. */
static void send_players(void) {
	const Link* g[SL_MAX_LINKS];
	int count = seated(g);
	char list[512];
	size_t w = (size_t)snprintf(list, sizeof(list), "\t1:host:%s", sl.nick);
	for (int i = 0; i < count && w < sizeof(list); i++)
		w += (size_t)snprintf(list + w, sizeof(list) - w, "\t%d:%s:%s", g[i]->seat, link_state(g[i]), g[i]->nick);
	for (int i = 0; i < count; i++) {
		if (!linked(g[i])) continue;
		char line[600];
		snprintf(line, sizeof(line), "PLAYERS\t%d%s\n", g[i]->seat, list);
		link_send((Link*)g[i], line);
	}
}

/* Caller holds the lock. The first fields describe the peer (a guest's host,
 * or the host's first linked guest) as they always have; on the host,
 * guest_* list every guest. */
static void status_text(char* out, size_t n) {
	const Link* first = NULL;
	int known = 0;
	bool any_up = false, all_left = false;
	for (int i = 0; i < RECORDS; i++) {
		const Link* k = &sl.link[i];
		if (!k->used) continue;
		if (!first || (linked(k) && !linked(first))) first = k;
		if (!k->nick[0]) continue;
		if (!known) all_left = true;
		known++;
		if (linked(k)) any_up = true;
		if (!k->left) all_left = false;
	}
	const char* route = "";
	unsigned rtt = 0;
	if (first) link_route(first, &route, &rtt);
	bool up = first && linked(first);
	size_t w = (size_t)snprintf(out, n, "link=%s\npeer_nick=%s\nroute=%s\nrtt_ms=%u\npeer_features=%x\n",
	         all_left ? "left" : any_up ? "connected" : sl.ever ? "lost" : "waiting",
	         first ? first->nick : "", up ? route : "", up ? rtt : 0,
	         up ? (unsigned)first->features : 0u);
	if (w < n) w += players_text(out + w, n - w);
	if (!sl.host || w >= n) return;
	w += (size_t)snprintf(out + w, n - w, "guest_count=%d\n", known);
	int g = 0;
	for (int i = 0; i < RECORDS && w < n; i++) {
		const Link* k = &sl.link[i];
		if (!k->used || !k->nick[0]) continue;
		link_route(k, &route, &rtt);
		w += (size_t)snprintf(out + w, n - w, "guest_%d_nick=%s\nguest_%d_link=%s\nguest_%d_route=%s\nguest_%d_rtt_ms=%u\n",
		                      g, k->nick, g, link_state(k), g, route, g, rtt);
		g++;
	}
}

/* The text with every rtt_ms value blanked: what a rewrite is judged by. */
static void without_rtt(const char* in, char* out, size_t n) {
	size_t o = 0;
	for (const char* p = in; *p && o + 1 < n; p++) {
		out[o++] = *p;
		if (*p == '=' && p - in >= 6 && !strncmp(p - 6, "rtt_ms", 6))
			while (p[1] && p[1] != '\n') p++;
	}
	out[o] = '\0';
}

static void write_status(bool force) {
	double t = now_ms();
	if (!force && t < sl.status_at) return;
	sl.status_at = t + 1000;
	char text[STATUS_MAX];
	status_text(text, sizeof(text));
	if (!force && !strcmp(text, sl.status_last)) return;
	/* Avoid rewriting link.status on the SD card every second when only the
	 * round trips jitter: RTT-only changes are written every 10 s. */
	static double rtt_write_at;
	if (!force && sl.status_last[0]) {
		char a[STATUS_MAX], b[STATUS_MAX];
		without_rtt(text, a, sizeof(a));
		without_rtt(sl.status_last, b, sizeof(b));
		if (!strcmp(a, b) && t < rtt_write_at) return;
	}
	rtt_write_at = t + 10000;
	snprintf(sl.status_last, sizeof(sl.status_last), "%s", text);
	write_file("link.status", text);
}

static int pend_add(int kind, const char* nonce, const struct sockaddr_un* from, socklen_t fromlen, int wait_ms) {
	for (int i = 0; i < MAX_PENDING; i++) {
		if (sl.pend[i].kind) continue;
		sl.pend[i].kind = kind;
		snprintf(sl.pend[i].nonce, sizeof(sl.pend[i].nonce), "%s", nonce);
		sl.pend[i].from = *from;
		sl.pend[i].fromlen = fromlen;
		sl.pend[i].deadline = now_ms() + wait_ms;
		return i;
	}
	return -1;
}

static void pend_answer(int kind, const char* nonce, const char* text) {
	for (int i = 0; i < MAX_PENDING; i++) {
		if (sl.pend[i].kind != kind || (nonce && strcmp(sl.pend[i].nonce, nonce))) continue;
		reply_to(&sl.pend[i].from, sl.pend[i].fromlen, text);
		sl.pend[i].kind = 0;
	}
}

static void pend_expire(void) {
	double t = now_ms();
	for (int i = 0; i < MAX_PENDING; i++)
		if (sl.pend[i].kind && t > sl.pend[i].deadline) {
			reply_to(&sl.pend[i].from, sl.pend[i].fromlen, "TIMEOUT");
			sl.pend[i].kind = 0;
		}
}

/* The END the host sent is answered once every linked guest said ENDED. */
static void end_check(void) {
	for (int i = 0; i < RECORDS; i++)
		if (linked(&sl.link[i]) && sl.link[i].nick[0] && !sl.link[i].acked_end) return;
	pend_answer(PEND_END, NULL, "ENDED");
}

static int split(char* line, char* f[], int max) {
	int n = 0;
	for (char* p = line; n < max; ) {
		f[n++] = p;
		char* t = strchr(p, '\t');
		if (!t) break;
		*t = '\0';
		p = t + 1;
	}
	return n;
}

static void detach(Link* k, const char* why);

/* An answer to this device's own invitation: the latest in nonce/result/
 * nick/time, as before, and every answer so far in answers=. */
static void note_answer(const char* nonce, const char* result, const char* nick) {
	if (strcmp(sl.my_nonce, nonce)) {
		snprintf(sl.my_nonce, sizeof(sl.my_nonce), "%s", nonce);
		sl.answers[0] = '\0';
	}
	size_t used = strlen(sl.answers);
	snprintf(sl.answers + used, sizeof(sl.answers) - used, "%s%s:%s", used ? "," : "", nick, result);
	char text[512];
	snprintf(text, sizeof(text), "nonce=%.23s\nresult=%.15s\nnick=%s\ntime=%ld\nanswers=%s\n",
	         nonce, result, nick, (long)time(NULL), sl.answers);
	write_file("invite-result", text);
}

static const char* relay_origin(const char* nonce) {
	for (int i = 0; i < MAX_RELAYS; i++)
		if (sl.relay[i].nonce[0] && !strcmp(sl.relay[i].nonce, nonce)) return sl.relay[i].origin;
	return NULL;
}

static Link* link_by_nick(const char* nick) {
	for (int i = 0; i < RECORDS; i++)
		if (linked(&sl.link[i]) && !strcmp(sl.link[i].nick, nick)) return &sl.link[i];
	return NULL;
}

/* Host: a guest named itself. If an earlier record of the same name is not
 * linked, this is that guest again - the new stream takes the old record. So
 * does a record still linked from the same address: the guest came back
 * before its old stream was found dead (keepalive takes ~11 s), and that
 * stream goes. (Two devices may share a nickname; their addresses differ.) */
static Link* adopt_record(Link* k) {
	for (int i = 0; i < RECORDS; i++) {
		Link* o = &sl.link[i];
		if (o == k || !o->used || strcmp(o->nick, k->nick)) continue;
		if (linked(o)) {
			if (!o->ip[0] || strcmp(o->ip, k->ip)) continue;
			sl_log("%s came back from %s before its old link was found dead: replacing it\n", o->nick, o->ip);
			close(o->fd);
		}
		o->fd = k->fd;
		o->tcp = k->tcp;
		o->hello_sent = k->hello_sent;
		o->features = k->features;
		snprintf(o->ip, sizeof(o->ip), "%s", k->ip);
		/* Back after being dropped: it syncs again, so the host counts it in. */
		if (o->dropped) o->resync = true;
		o->left = o->dropped = false;
		o->lost_at = 0;
		o->acked_end = false;
		memcpy(o->rbuf, k->rbuf, k->rlen);
		o->rlen = k->rlen;
		memset(k, 0, sizeof(*k));
		k->fd = -1;
		sl_log("%s linked again%s\n", o->nick, o->resync ? " after being dropped: it syncs again" : "");
		return o;
	}
	return k;
}

/* One line from a peer. Caller holds the lock. */
static void peer_line(Link* k, char* line) {
	char* f[8];
	int n = split(line, f, 8);
	if (!strcmp(f[0], "HELLO") && n >= 4) {
		snprintf(k->nick, sizeof(k->nick), "%s", f[3]);
		k->features = n >= 5 ? (uint32_t)strtoul(f[4], NULL, 16) : 0;
		sl_log("peer %s (version %s, %s, features %08x)\n", f[3], f[1], f[2], k->features);
		if (sl.host && !k->seat) k->seat = free_seat();
		sl.players_dirty = true;
		write_status(true);
	} else if (!strcmp(f[0], "INVITE") && n >= 6) {
		char got[64];
		snprintf(got, sizeof(got), "GOT\t%.23s\n", f[1]);
		link_send(k, got);
		if (strlen(f[1]) >= sizeof(sl.seen[0]) || strstr(f[3], "..")) return;
		for (int i = 0; i < 16; i++) if (!strcmp(sl.seen[i], f[1])) return;
		snprintf(sl.seen[sl.seen_next], sizeof(sl.seen[0]), "%s", f[1]);
		sl.seen_next = (sl.seen_next + 1) % 16;
		sl_log("invitation %s from %s: %s with %s\n", f[1], f[5], f[3], f[4]);
		/* Host: a guest's invitation goes to the other guests too, and
		 * their answers back to that guest. */
		if (sl.host) {
			snprintf(sl.relay[sl.relay_next].nonce, sizeof(sl.relay[0].nonce), "%s", f[1]);
			snprintf(sl.relay[sl.relay_next].origin, sizeof(sl.relay[0].origin), "%s", k->nick);
			sl.relay_next = (sl.relay_next + 1) % MAX_RELAYS;
			char line2[1024];
			int w = snprintf(line2, sizeof(line2), "INVITE\t%s\t%s\t%s\t%s\t%s\n", f[1], f[2], f[3], f[4], f[5]);
			if (w > 0 && w < (int)sizeof(line2)) {
				int sent = send_all(line2, k);
				if (sent) sl_log("invitation %s passed on to %d other guest(s)\n", f[1], sent);
			}
		}
		if (sl.h.invite) sl.h.invite(f[1], f[2], f[3], f[4], f[5]);
	} else if (!strcmp(f[0], "GOT") && n >= 2) {
		char text[64];
		snprintf(text, sizeof(text), "GOT\t%.23s", f[1]);
		pend_answer(PEND_INVITE, f[1], text);
	} else if (!strcmp(f[0], "RESULT") && n >= 3) {
		/* Who answered: named in the fourth field (a host passing a guest's
		 * answer on names that guest), else the peer that sent it. */
		const char* who = n >= 4 && f[3][0] ? f[3] : k->nick;
		const char* origin = sl.host ? relay_origin(f[1]) : NULL;
		if (origin) {
			Link* o = link_by_nick(origin);
			char line2[128];
			snprintf(line2, sizeof(line2), "RESULT\t%.23s\t%.15s\t%s\n", f[1], f[2], who);
			if (o && o != k) link_send(o, line2);
			sl_log("invitation %s: %s %s (passed on to %s)\n", f[1], who, f[2], origin);
			return;
		}
		note_answer(f[1], f[2], who);
		sl_log("invitation %s: %s %s\n", f[1], who, f[2]);
	} else if (!strcmp(f[0], "END") && !sl.host) {
		link_send(k, "ENDED\n");
		sl_log("the host ended the session\n");
		if (sl.h.end) sl.h.end();
		/* Nothing more to say. Closing still delivers ENDED: the bridge
		 * sends what the stream holds before it disconnects. */
		detach(k, "the session is over");
	} else if (!strcmp(f[0], "CHANGED") && !sl.host) {
		sl_log("the host changed the session: syncing again\n");
		if (sl.h.changed) sl.h.changed();
	} else if (!strcmp(f[0], "PLAYERS") && !sl.host && n >= 3) {
		int before = sl.roster_n;
		sl.you = atoi(f[1]);
		sl.roster_n = 0;
		for (int i = 2; i < n && sl.roster_n < 4; i++) {
			char* a = strchr(f[i], ':');
			char* b = a ? strchr(a + 1, ':') : NULL;
			if (!b) continue;
			*a = *b = '\0';
			int seat = atoi(f[i]);
			if (seat < 1 || seat > 4) continue;
			sl.roster[sl.roster_n].seat = seat;
			snprintf(sl.roster[sl.roster_n].state, sizeof(sl.roster[0].state), "%s", a + 1);
			snprintf(sl.roster[sl.roster_n].nick, sizeof(sl.roster[0].nick), "%s", b + 1);
			sl.roster_n++;
		}
		write_status(true);
		/* Players came or went: the host decided the cores again for all. */
		if (before && before != sl.roster_n && sl.h.changed) {
			sl_log("%d players now (was %d): syncing again\n", sl.roster_n, before);
			sl.h.changed();
		}
	} else if (!strcmp(f[0], "LEFT") && sl.host) {
		k->left = true;
		sl.players_dirty = true;
		sl_log("%s ended their session\n", k->nick[0] ? k->nick : "a guest");
		write_status(true);
	} else if (!strcmp(f[0], "ENDED")) {
		k->acked_end = true;
		end_check();
	}
}

/* Caller holds the lock: the stream is finished with. */
static void detach(Link* k, const char* why) {
	sl_log("link%s%s ends: %s\n", k->nick[0] ? " to " : "", k->nick, why);
	if (k->fd >= 0) close(k->fd);
	k->fd = -1;
	k->rlen = 0;
	/* A record never named holds nothing worth keeping. */
	if (!k->nick[0]) k->used = false;
	else if (sl.host && !k->left) k->lost_at = now_ms();
	sl.players_dirty = true;
	bool any = false;
	for (int i = 0; i < RECORDS; i++) if (linked(&sl.link[i])) any = true;
	if (!any) {
		pend_answer(PEND_INVITE, NULL, "NOLINK");
		pend_answer(PEND_END, NULL, "NOLINK");
	} else {
		end_check();
	}
	write_status(true);
	pthread_cond_broadcast(&sl.cond);
}

/* Host: a guest lost for LOST_DROP_MS, while another guest is still here, is
 * dropped - shown as left, which frees its place: the app forgets it and the
 * others sync again without it. It keeps its record, so if it links again it
 * takes its seat back if still free, and syncs again to be counted in.
 * Caller holds the lock. */
static void drop_lost(void) {
	static double after = -1;
	if (after < 0) {
		const char* e = getenv("NETPLAY_LOST_DROP_MS");
		after = e && *e ? atof(e) : LOST_DROP_MS;
	}
	/* Only while another guest is here to play on: dropping a pair's only
	 * guest would change nothing but leave the host deciding for no one. */
	int here = 0;
	for (int i = 0; i < RECORDS; i++) if (linked(&sl.link[i]) && sl.link[i].nick[0]) here++;
	if (!here) return;
	double now = now_ms();
	for (int i = 0; i < RECORDS; i++) {
		Link* k = &sl.link[i];
		if (!k->used || !k->nick[0] || linked(k) || k->left || !k->lost_at || now - k->lost_at < after) continue;
		k->left = k->dropped = true;
		sl_log("%s was lost for %.0f s: dropped from the session\n", k->nick, (now - k->lost_at) / 1000);
		sl.players_dirty = true;
		write_status(true);
	}
}

/* Host: a new guest named itself and is not one coming back. Past
 * SL_MAX_LINKS guests, the record of one that left, then of one that is
 * lost, makes room (its seat with it); else the newcomer is turned away.
 * False when k was detached. */
static bool room_for(Link* k) {
	int named = 0;
	for (int i = 0; i < RECORDS; i++) if (sl.link[i].used && sl.link[i].nick[0]) named++;
	if (named <= SL_MAX_LINKS) return true;
	Link* gone = NULL;
	for (int i = 0; i < RECORDS && !gone; i++)
		if (&sl.link[i] != k && sl.link[i].used && !linked(&sl.link[i]) && sl.link[i].left) gone = &sl.link[i];
	for (int i = 0; i < RECORDS && !gone; i++)
		if (&sl.link[i] != k && sl.link[i].used && !linked(&sl.link[i])) gone = &sl.link[i];
	if (!gone) {
		sl_log("no room for another link (%d guests linked)\n", SL_MAX_LINKS);
		k->nick[0] = '\0';   /* a newcomer turned away leaves no record behind */
		detach(k, "the session is full");
		return false;
	}
	sl_log("%s takes the place of %s, who %s\n", k->nick, gone->nick, gone->left ? "left" : "is gone");
	int seat = gone->seat;
	memset(gone, 0, sizeof(*gone));
	gone->fd = -1;
	if (!k->seat) k->seat = seat ? seat : free_seat();
	sl.players_dirty = true;
	write_status(true);
	return true;
}

/* The whole lines in a link's buffer. A host's guest that names itself may
 * move to its earlier record, and its lines with it. */
static void drain_lines(Link* k) {
	for (;;) {
		char* nl = memchr(k->rbuf, '\n', k->rlen);
		if (!nl) return;
		*nl = '\0';
		size_t used = (size_t)(nl + 1 - k->rbuf);
		char line[sizeof(k->rbuf)];
		memcpy(line, k->rbuf, used);
		memmove(k->rbuf, nl + 1, k->rlen - used);
		k->rlen -= used;
		bool named = k->nick[0] != '\0';
		peer_line(k, line);
		if (!linked(k)) return;
		if (!named && k->nick[0] && sl.host) {
			Link* o = adopt_record(k);
			if (o != k) { k = o; pthread_cond_broadcast(&sl.cond); }
			else if (!room_for(k)) return;
		}
	}
}

static void read_link(Link* k) {
	ssize_t r = recv(k->fd, k->rbuf + k->rlen, sizeof(k->rbuf) - 1 - k->rlen, MSG_DONTWAIT);
	if (r < 0 && (errno == EAGAIN || errno == EWOULDBLOCK || errno == EINTR)) return;
	if (r <= 0) { detach(k, r == 0 ? "the peer went away" : strerror(errno)); return; }
	k->rlen += (size_t)r;
	drain_lines(k);
	/* (drain_lines may have moved the stream to another record; this one's
	 * buffer then is empty) */
	if (linked(k) && k->rlen == sizeof(k->rbuf) - 1) detach(k, "a line too long");
}

static void make_nonce(char* out, size_t n) {
	struct timeval t;
	gettimeofday(&t, NULL);
	snprintf(out, n, "%lx%05lx%x", (unsigned long)t.tv_sec, (unsigned long)t.tv_usec, (unsigned)getpid() & 0xfff);
}

static bool anyone_named(void) {
	for (int i = 0; i < RECORDS; i++) if (linked(&sl.link[i]) && sl.link[i].nick[0]) return true;
	return false;
}

/* One local request. Caller holds the lock. */
static void local_request(char* req, const struct sockaddr_un* from, socklen_t fromlen) {
	char* f[6];
	int n = split(req, f, 6);
	char line[1024];
	if (!strcmp(f[0], "STATUS")) {
		char text[STATUS_MAX];
		status_text(text, sizeof(text));
		reply_to(from, fromlen, text);
	} else if (!strcmp(f[0], "INVITE") && n >= 4) {
		if (!anyone_named()) { reply_to(from, fromlen, "NOLINK"); return; }
		char nonce[24];
		make_nonce(nonce, sizeof(nonce));
		int w = snprintf(line, sizeof(line), "INVITE\t%s\t%s\t%s\t%s\t%s\n", nonce, f[1], f[2], f[3], sl.nick);
		if (w <= 0 || w >= (int)sizeof(line) || !send_all(line, NULL)) { reply_to(from, fromlen, "NOLINK"); return; }
		if (pend_add(PEND_INVITE, nonce, from, fromlen, INVITE_WAIT_MS) < 0) reply_to(from, fromlen, "TIMEOUT");
		/* So the inviter's game shows this invitation's answers, not an older one's. */
		snprintf(sl.my_nonce, sizeof(sl.my_nonce), "%s", nonce);
		sl.answers[0] = '\0';
		char path[600];
		snprintf(path, sizeof(path), "%s/invite-result", sl.state);
		remove(path);
	} else if (!strcmp(f[0], "RESULT") && n >= 3) {
		/* This device's answer, to whoever sent the invitation: on a host,
		 * the guest it came from; on a guest, the host (which passes an
		 * answer to a relayed invitation on). */
		snprintf(line, sizeof(line), "RESULT\t%.23s\t%.15s\t%s\n", f[1], f[2], sl.nick);
		const char* origin = sl.host ? relay_origin(f[1]) : NULL;
		Link* o = origin ? link_by_nick(origin) : NULL;
		bool sent = o ? link_send(o, line) : send_all(line, NULL) > 0;
		reply_to(from, fromlen, sent ? "OK" : "NOLINK");
	} else if (!strcmp(f[0], "CHANGED")) {
		reply_to(from, fromlen, sl.host && send_all("CHANGED\n", NULL) ? "OK" : "NOLINK");
	} else if (!strcmp(f[0], "SEAT") && n >= 3) {
		/* Host: swap the guests in two seats (2-4), or move one to a free seat. */
		int a = atoi(f[1]), b = atoi(f[2]);
		if (!sl.host || a < 2 || b < 2 || a > SL_MAX_LINKS + 1 || b > SL_MAX_LINKS + 1 || a == b) {
			reply_to(from, fromlen, "BAD");
			return;
		}
		for (int i = 0; i < RECORDS; i++) {
			Link* k = &sl.link[i];
			if (!k->used) continue;
			if (k->seat == a) k->seat = -b;
			else if (k->seat == b) k->seat = -a;
		}
		for (int i = 0; i < RECORDS; i++) if (sl.link[i].seat < 0) sl.link[i].seat = -sl.link[i].seat;
		sl_log("seats %d and %d swapped\n", a, b);
		sl.players_dirty = true;
		write_status(true);
		reply_to(from, fromlen, "OK");
	} else if (!strcmp(f[0], "LEAVE")) {
		reply_to(from, fromlen, !sl.host && send_all("LEFT\n", NULL) ? "OK" : "NOLINK");
	} else if (!strcmp(f[0], "END")) {
		if (!sl.host) { reply_to(from, fromlen, "NOLINK"); return; }
		for (int i = 0; i < RECORDS; i++) sl.link[i].acked_end = false;
		if (!send_all("END\n", NULL)) { reply_to(from, fromlen, "NOLINK"); return; }
		if (pend_add(PEND_END, "", from, fromlen, END_WAIT_MS) < 0) reply_to(from, fromlen, "TIMEOUT");
	} else {
		reply_to(from, fromlen, "BAD");
	}
}

static void* serve(void* arg) {
	(void)arg;
	while (sl.run) {
		struct pollfd p[1 + RECORDS];
		Link* who[1 + RECORDS];
		int np = 1;
		pthread_mutex_lock(&sl.lock);
		for (int i = 0; i < RECORDS; i++) {
			Link* k = &sl.link[i];
			if (!linked(k)) continue;
			if (!k->hello_sent) {
				char hello[96];
				snprintf(hello, sizeof(hello), "HELLO\t%d\t%s\t%s\t%x\n", SL_VERSION, sl.host ? "host" : "guest",
				         sl.nick, (unsigned)NPF_LOCAL);
				k->hello_sent = true;
				if (!link_send(k, hello)) { detach(k, "could not greet the peer"); continue; }
			}
			if (k->resync && k->nick[0]) {
				k->resync = false;
				if (!link_send(k, "CHANGED\n")) { detach(k, "could not reach the peer"); continue; }
			}
			p[np] = (struct pollfd){ k->fd, POLLIN, 0 };
			who[np++] = k;
		}
		if (sl.host) drop_lost();
		if (sl.host && sl.players_dirty) {
			sl.players_dirty = false;
			send_players();
			write_status(true);
		}
		write_status(false);
		pthread_mutex_unlock(&sl.lock);

		p[0] = (struct pollfd){ sl.sock, POLLIN, 0 };
		poll(p, (nfds_t)np, 200);

		pthread_mutex_lock(&sl.lock);
		if (p[0].revents & POLLIN) {
			char req[1100];
			struct sockaddr_un from;
			socklen_t fromlen = sizeof(from);
			ssize_t r = recvfrom(sl.sock, req, sizeof(req) - 1, MSG_DONTWAIT, (struct sockaddr*)&from, &fromlen);
			if (r > 0) {
				req[r] = '\0';
				local_request(req, &from, fromlen);
			}
		}
		for (int i = 1; i < np; i++) {
			if (!(p[i].revents & (POLLIN | POLLHUP | POLLERR))) continue;
			/* (an earlier line may have moved this stream to another record) */
			Link* k = NULL;
			for (int j = 0; j < RECORDS; j++) if (linked(&sl.link[j]) && sl.link[j].fd == p[i].fd) k = &sl.link[j];
			if (k) read_link(k);
		}
		pend_expire();
		pthread_mutex_unlock(&sl.lock);
	}
	return NULL;
}

bool SL_start(const char* state_dir, bool host, const char* nick, const SL_Handlers* handlers) {
	if (sl.started) return true;
	snprintf(sl.state, sizeof(sl.state), "%s", state_dir);
	sl.host = host;
	snprintf(sl.nick, sizeof(sl.nick), "%s", nick && *nick && clean(nick) ? nick : "Player");
	if (handlers) sl.h = *handlers;
	sl.ever = false;
	for (int i = 0; i < RECORDS; i++) { memset(&sl.link[i], 0, sizeof(sl.link[i])); sl.link[i].fd = -1; }
	sl.status_last[0] = '\0';
	sl.players_dirty = false;
	sl.you = sl.roster_n = 0;

	struct sockaddr_un a;
	socklen_t al;
	SL_socketName(state_dir, &a, &al);
	sl.sock = socket(AF_UNIX, SOCK_DGRAM | SOCK_CLOEXEC, 0);
	if (sl.sock < 0) return false;
	if (bind(sl.sock, (struct sockaddr*)&a, al) != 0) {
		sl_log("cannot open the local socket %s: %s\n", a.sun_path + 1, strerror(errno));
		close(sl.sock);
		sl.sock = -1;
		return false;
	}
	pthread_mutex_lock(&sl.lock);
	write_status(true);
	pthread_mutex_unlock(&sl.lock);
	sl.run = true;
	if (pthread_create(&sl.thread, NULL, serve, NULL) != 0) {
		sl.run = false;
		close(sl.sock);
		sl.sock = -1;
		return false;
	}
	sl.started = true;
	return true;
}

void SL_stop(void) {
	if (!sl.started) return;
	sl.run = false;
	pthread_join(sl.thread, NULL);
	pthread_mutex_lock(&sl.lock);
	for (int i = 0; i < RECORDS; i++) if (linked(&sl.link[i])) detach(&sl.link[i], "stopped");
	pthread_cond_broadcast(&sl.cond);
	pthread_mutex_unlock(&sl.lock);
	close(sl.sock);
	sl.sock = -1;
	char path[600];
	snprintf(path, sizeof(path), "%s/link.status", sl.state);
	remove(path);
	sl.started = false;
}

static bool is_tcp(int fd) {
	struct sockaddr_storage a;
	socklen_t al = sizeof(a);
	return getsockname(fd, (struct sockaddr*)&a, &al) == 0 && (a.ss_family == AF_INET || a.ss_family == AF_INET6);
}

void SL_attach(int fd) {
	pthread_mutex_lock(&sl.lock);
	if (!sl.started || !sl.run) { pthread_mutex_unlock(&sl.lock); close(fd); return; }
	/* A guest has one link: a new stream replaces it. A host takes one per
	 * guest while it has room. */
	Link* k = NULL;
	if (!sl.host) {
		k = &sl.link[0];
		if (linked(k)) detach(k, "replaced");
	} else {
		/* A free record (there is always the spare unless a stream is
		 * already waiting there); whether it may stay is decided when it
		 * names itself (room_for). */
		for (int i = 0; i < RECORDS && !k; i++) if (!sl.link[i].used) k = &sl.link[i];
		if (!k) {
			sl_log("no room for another link (%d guests linked)\n", SL_MAX_LINKS);
			pthread_mutex_unlock(&sl.lock);
			close(fd);
			return;
		}
	}
	/* A guest's one record keeps its host's name and features across
	 * reconnects; a host's new record is named by the guest's HELLO. */
	bool keep = !sl.host && k->used;
	char nick[32];
	uint32_t features = k->features;
	snprintf(nick, sizeof(nick), "%s", keep ? k->nick : "");
	memset(k, 0, sizeof(*k));
	k->used = true;
	k->fd = fd;
	/* Sends happen under sl.lock: one guest that stops reading must not
	 * hold up END, PLAYERS and invitations for the others. */
	struct timeval send_limit = { 2, 0 };
	setsockopt(fd, SOL_SOCKET, SO_SNDTIMEO, &send_limit, sizeof(send_limit));
	k->tcp = is_tcp(fd);
	if (k->tcp) {
		struct sockaddr_storage pa;
		socklen_t pl = sizeof(pa);
		if (getpeername(fd, (struct sockaddr*)&pa, &pl) == 0) {
			if (pa.ss_family == AF_INET)
				inet_ntop(AF_INET, &((struct sockaddr_in*)&pa)->sin_addr, k->ip, sizeof(k->ip));
			else if (pa.ss_family == AF_INET6)
				inet_ntop(AF_INET6, &((struct sockaddr_in6*)&pa)->sin6_addr, k->ip, sizeof(k->ip));
			if (!strncmp(k->ip, "::ffff:", 7)) memmove(k->ip, k->ip + 7, strlen(k->ip + 7) + 1);
		}
	}
	if (keep) { snprintf(k->nick, sizeof(k->nick), "%s", nick); k->features = features; }
	sl.ever = true;
	sl_log("link up (%s)\n", k->tcp ? "TCP" : "ENet");
	/* Back when this stream is done with, whichever record holds it then. */
	for (;;) {
		bool held = false;
		for (int i = 0; i < RECORDS; i++) if (sl.link[i].used && sl.link[i].fd == fd) held = true;
		if (!held || !sl.run) break;
		pthread_cond_wait(&sl.cond, &sl.lock);
	}
	pthread_mutex_unlock(&sl.lock);
}

bool SL_isConnected(void) {
	pthread_mutex_lock(&sl.lock);
	bool up = false;
	for (int i = 0; sl.started && sl.run && i < RECORDS; i++) if (linked(&sl.link[i])) up = true;
	pthread_mutex_unlock(&sl.lock);
	return up;
}

bool SL_sayLink(int fd) { return write_all(fd, SL_LINK_MAGIC, sizeof(SL_LINK_MAGIC) - 1); }

bool SL_isLink(int fd, int timeout_ms) {
	const size_t n = sizeof(SL_LINK_MAGIC) - 1;
	char buf[sizeof(SL_LINK_MAGIC)];
	double end = now_ms() + timeout_ms;
	for (;;) {
		ssize_t r = recv(fd, buf, n, MSG_PEEK | MSG_DONTWAIT);
		if (r > 0 && memcmp(buf, SL_LINK_MAGIC, (size_t)r)) return false;   /* already differs */
		if (r == (ssize_t)n) return recv(fd, buf, n, 0) == (ssize_t)n;
		if (r == 0 || (r < 0 && errno != EAGAIN && errno != EWOULDBLOCK && errno != EINTR)) return false;
		double left = end - now_ms();
		if (left <= 0) return false;
		struct pollfd p = { fd, POLLIN, 0 };
		poll(&p, 1, left > 50 ? 50 : (int)left);
	}
}
