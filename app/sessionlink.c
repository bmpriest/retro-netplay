/*
 * sessionlink - the session's own connection between the two devices. See
 * sessionlink.h and docs/analysis/session-link.md.
 *
 * One thread serves everything: the local socket (requests from the launcher,
 * invite.sh, the app) and the link's stream when one is attached. SL_attach
 * only hands the stream over and waits for the thread to give it back.
 */
#define _GNU_SOURCE
#include "sessionlink.h"
#include "../shim/inet.h"
#include "../shim/netplay_features.h"

#include <errno.h>
#include <stdarg.h>
#include <fcntl.h>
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
#define END_WAIT_MS    2000
#define MAX_PENDING    8
#define FIELD          256

enum { PEND_INVITE = 1, PEND_END };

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
	int  fd;                   /* the link's stream, -1 with none */
	bool hello_sent;
	bool ever;                 /* a link has been up this session */
	bool peer_left;            /* the guest ended its session (LEFT) */
	char peer_nick[32];
	/* The peer's NPF_* bits from its HELLO's fifth field; a HELLO without
	 * one is a build from before it (none). New messages on the link are
	 * gated on these, as the shim's are (docs/compatibility.md). */
	uint32_t peer_features;
	char rbuf[4096];
	size_t rlen;

	struct {
		int kind;
		char nonce[24];
		struct sockaddr_un from;
		socklen_t fromlen;
		double deadline;
	} pend[MAX_PENDING];
	char seen[16][24];         /* invitations already acted on */
	int  seen_next;
	double status_at;
	char status_last[256];
} sl = { .lock = PTHREAD_MUTEX_INITIALIZER, .cond = PTHREAD_COND_INITIALIZER, .sock = -1, .fd = -1 };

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

/* Caller holds the lock. */
static bool link_send(const char* line) {
	if (sl.fd < 0) return false;
	return write_all(sl.fd, line, strlen(line));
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

/* Caller holds the lock. */
static void status_text(char* out, size_t n) {
	unsigned rtt = 0;
	const char* route = "";
	bool up = sl.fd >= 0 && Inet_linkInfo(&rtt, &route);
	snprintf(out, n, "link=%s\npeer_nick=%s\nroute=%s\nrtt_ms=%u\npeer_features=%x\n",
	         sl.peer_left ? "left" : up ? "connected" : sl.ever ? "lost" : "waiting",
	         sl.peer_nick, up ? route : "", up ? rtt : 0, up ? (unsigned)sl.peer_features : 0u);
}

static void write_status(bool force) {
	double t = now_ms();
	if (!force && t < sl.status_at) return;
	sl.status_at = t + 1000;
	char text[256];
	status_text(text, sizeof(text));
	if (!force && !strcmp(text, sl.status_last)) return;
	/* Avoid rewriting link.status on the SD card every second when only rtt_ms
	 * jitters: compare the non-RTT prefix and throttle RTT-only updates to 10s. */
	static double rtt_write_at;
	if (!force && sl.status_last[0]) {
		const char* r1 = strstr(text, "rtt_ms=");
		const char* r2 = strstr(sl.status_last, "rtt_ms=");
		if (r1 && r2 && (size_t)(r1 - text) == (size_t)(r2 - sl.status_last) &&
		    !memcmp(text, sl.status_last, (size_t)(r1 - text))) {
			const char* e1 = strchr(r1, '\n');
			const char* e2 = strchr(r2, '\n');
			if (e1 && e2 && !strcmp(e1, e2) && t < rtt_write_at) return;
		}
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

static void detach(const char* why);

/* One line from the peer. Caller holds the lock. */
static void peer_line(char* line) {
	char* f[8];
	int n = split(line, f, 8);
	if (!strcmp(f[0], "HELLO") && n >= 4) {
		snprintf(sl.peer_nick, sizeof(sl.peer_nick), "%s", f[3]);
		sl.peer_features = n >= 5 ? (uint32_t)strtoul(f[4], NULL, 16) : 0;
		sl_log("peer %s (version %s, %s, features %08x)\n", f[3], f[1], f[2], sl.peer_features);
		write_status(true);
	} else if (!strcmp(f[0], "INVITE") && n >= 6) {
		char got[64];
		snprintf(got, sizeof(got), "GOT\t%.23s\n", f[1]);
		link_send(got);
		if (strlen(f[1]) >= sizeof(sl.seen[0]) || strstr(f[3], "..")) return;
		for (int i = 0; i < 16; i++) if (!strcmp(sl.seen[i], f[1])) return;
		snprintf(sl.seen[sl.seen_next], sizeof(sl.seen[0]), "%s", f[1]);
		sl.seen_next = (sl.seen_next + 1) % 16;
		sl_log("invitation %s from %s: %s with %s\n", f[1], f[5], f[3], f[4]);
		if (sl.h.invite) sl.h.invite(f[1], f[2], f[3], f[4], f[5]);
	} else if (!strcmp(f[0], "GOT") && n >= 2) {
		char text[64];
		snprintf(text, sizeof(text), "GOT\t%.23s", f[1]);
		pend_answer(PEND_INVITE, f[1], text);
	} else if (!strcmp(f[0], "RESULT") && n >= 3) {
		char text[256];
		snprintf(text, sizeof(text), "nonce=%.23s\nresult=%.15s\nnick=%s\ntime=%ld\n",
		         f[1], f[2], sl.peer_nick, (long)time(NULL));
		write_file("invite-result", text);
		sl_log("invitation %s: %s\n", f[1], f[2]);
	} else if (!strcmp(f[0], "END") && !sl.host) {
		link_send("ENDED\n");
		sl_log("the host ended the session\n");
		if (sl.h.end) sl.h.end();
		/* Nothing more to say. Closing still delivers ENDED: the bridge
		 * sends what the stream holds before it disconnects. */
		detach("the session is over");
	} else if (!strcmp(f[0], "LEFT") && sl.host) {
		sl.peer_left = true;
		sl_log("%s ended their session\n", sl.peer_nick[0] ? sl.peer_nick : "the guest");
		write_status(true);
	} else if (!strcmp(f[0], "ENDED")) {
		pend_answer(PEND_END, NULL, "ENDED");
	}
}

/* Caller holds the lock: the stream is finished with. */
static void detach(const char* why) {
	sl_log("link ends: %s\n", why);
	close(sl.fd);
	sl.fd = -1;
	sl.rlen = 0;
	pend_answer(PEND_INVITE, NULL, "NOLINK");
	pend_answer(PEND_END, NULL, "NOLINK");
	write_status(true);
	pthread_cond_broadcast(&sl.cond);
}

static void read_link(void) {
	ssize_t r = recv(sl.fd, sl.rbuf + sl.rlen, sizeof(sl.rbuf) - 1 - sl.rlen, MSG_DONTWAIT);
	if (r < 0 && (errno == EAGAIN || errno == EWOULDBLOCK || errno == EINTR)) return;
	if (r <= 0) { detach(r == 0 ? "the peer went away" : strerror(errno)); return; }
	sl.rlen += (size_t)r;
	sl.rbuf[sl.rlen] = '\0';
	char* start = sl.rbuf;
	for (char* nl; (nl = strchr(start, '\n')); start = nl + 1) {
		*nl = '\0';
		peer_line(start);
		if (sl.fd < 0) return;
	}
	size_t left = sl.rlen - (size_t)(start - sl.rbuf);
	if (left == sizeof(sl.rbuf) - 1) { detach("a line too long"); return; }
	memmove(sl.rbuf, start, left);
	sl.rlen = left;
}

static void make_nonce(char* out, size_t n) {
	struct timeval t;
	gettimeofday(&t, NULL);
	snprintf(out, n, "%lx%05lx%x", (unsigned long)t.tv_sec, (unsigned long)t.tv_usec, (unsigned)getpid() & 0xfff);
}

/* One local request. Caller holds the lock. */
static void local_request(char* req, const struct sockaddr_un* from, socklen_t fromlen) {
	char* f[6];
	int n = split(req, f, 6);
	char line[1024];
	if (!strcmp(f[0], "STATUS")) {
		char text[256];
		status_text(text, sizeof(text));
		reply_to(from, fromlen, text);
	} else if (!strcmp(f[0], "INVITE") && n >= 4) {
		if (sl.fd < 0 || !sl.peer_nick[0]) { reply_to(from, fromlen, "NOLINK"); return; }
		char nonce[24];
		make_nonce(nonce, sizeof(nonce));
		int w = snprintf(line, sizeof(line), "INVITE\t%s\t%s\t%s\t%s\t%s\n", nonce, f[1], f[2], f[3], sl.nick);
		if (w <= 0 || w >= (int)sizeof(line) || !link_send(line)) { reply_to(from, fromlen, "NOLINK"); return; }
		if (pend_add(PEND_INVITE, nonce, from, fromlen, INVITE_WAIT_MS) < 0) reply_to(from, fromlen, "TIMEOUT");
		/* So the inviter's game shows this invitation's answer, not an older one. */
		char path[600];
		snprintf(path, sizeof(path), "%s/invite-result", sl.state);
		remove(path);
	} else if (!strcmp(f[0], "RESULT") && n >= 3) {
		snprintf(line, sizeof(line), "RESULT\t%.23s\t%.15s\n", f[1], f[2]);
		reply_to(from, fromlen, link_send(line) ? "OK" : "NOLINK");
	} else if (!strcmp(f[0], "LEAVE")) {
		reply_to(from, fromlen, !sl.host && link_send("LEFT\n") ? "OK" : "NOLINK");
	} else if (!strcmp(f[0], "END")) {
		if (!sl.host || !link_send("END\n")) { reply_to(from, fromlen, "NOLINK"); return; }
		if (pend_add(PEND_END, "", from, fromlen, END_WAIT_MS) < 0) reply_to(from, fromlen, "TIMEOUT");
	} else {
		reply_to(from, fromlen, "BAD");
	}
}

static void* serve(void* arg) {
	(void)arg;
	while (sl.run) {
		pthread_mutex_lock(&sl.lock);
		int fd = sl.fd;
		if (fd >= 0 && !sl.hello_sent) {
			char hello[96];
			snprintf(hello, sizeof(hello), "HELLO\t%d\t%s\t%s\t%x\n", SL_VERSION, sl.host ? "host" : "guest",
			         sl.nick, (unsigned)NPF_LOCAL);
			sl.hello_sent = true;
			if (!link_send(hello)) { detach("could not greet the peer"); fd = -1; }
		}
		write_status(false);
		pthread_mutex_unlock(&sl.lock);

		struct pollfd p[2] = { { sl.sock, POLLIN, 0 }, { fd, POLLIN, 0 } };
		poll(p, fd >= 0 ? 2 : 1, 200);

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
		if (fd >= 0 && sl.fd == fd && (p[1].revents & (POLLIN | POLLHUP | POLLERR))) read_link();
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
	sl.ever = sl.peer_left = false;
	sl.peer_nick[0] = '\0';
	sl.status_last[0] = '\0';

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
	if (sl.fd >= 0) detach("stopped");
	pthread_cond_broadcast(&sl.cond);
	pthread_mutex_unlock(&sl.lock);
	close(sl.sock);
	sl.sock = -1;
	char path[600];
	snprintf(path, sizeof(path), "%s/link.status", sl.state);
	remove(path);
	sl.started = false;
}

void SL_attach(int fd) {
	pthread_mutex_lock(&sl.lock);
	if (!sl.started || !sl.run) { pthread_mutex_unlock(&sl.lock); close(fd); return; }
	if (sl.fd >= 0) detach("replaced");
	sl.fd = fd;
	sl.rlen = 0;
	sl.hello_sent = false;
	sl.peer_features = 0;
	sl.ever = true;
	sl.peer_left = false;
	sl_log("link up\n");
	while (sl.fd == fd && sl.run) pthread_cond_wait(&sl.cond, &sl.lock);
	pthread_mutex_unlock(&sl.lock);
}

bool SL_isConnected(void) {
	pthread_mutex_lock(&sl.lock);
	bool up = sl.started && sl.run && sl.fd >= 0;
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
