/*
 * rendezvous - introduces two Netplay devices that want to play over the
 * internet. It never carries game traffic and never learns the passkey: it
 * holds a room for a host and swaps the two devices' address candidates, then
 * they punch through to each other themselves (shim/inet.c).
 *
 *   rendezvous [-p PORT] [-v] [-d]     (default port 55440, TCP; -d detaches)
 *
 * Protocol, text lines over TCP, one exchange per connection:
 *   client: NETPLAY-RDV 1
 *           HOST <room> <purpose> <token>    or    JOIN <room> <purpose>
 *           CAND <ipv4> <port> [relay]       1 to 5 of them; "relay" marks a
 *                                            TURN relay address, tried last
 *           END
 *   host:   <- OK waiting        then, when a guest joins:
 *           <- PEER <ipv4> <port> ... <- END     (the guest's candidates)
 *   guest:  <- PEER <ipv4> <port> ... <- END     (the host's), at once
 *   errors: <- ERR noroom | taken | full | bad
 * A room is the 4 digits the host showed; purpose separates the pairings one
 * session needs ("broker" to arm, "game" to play). A host holds its
 * registration open until a guest arrives or ROOM_TTL passes; the same token
 * may take its own room back (a reconnect), another may not. Each
 * registration serves one guest; the host registers again for the next, and
 * the room stays its own for LEASE_S after an introduction, so a guest that
 * only knows the number cannot free the room for someone else to take
 * before the passkey has been tried (2026-11-21).
 *
 * Candidates are what each device found for itself - its STUN-mapped public
 * address and its LAN address - so this server needs only to be reachable; it
 * does not observe anyone's UDP mapping.
 */
#define _GNU_SOURCE
#include <arpa/inet.h>
#include <errno.h>
#include <fcntl.h>
#include <netinet/tcp.h>
#include <poll.h>
#include <signal.h>
#include <stdarg.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <sys/socket.h>
#include <time.h>
#include <unistd.h>

#define MAX_CONN   256
#define MAX_CANDS  5
#define LINE_MAX_  128
#define HELLO_S    10      /* to send the whole registration */
#define ROOM_TTL_S 600     /* a host waits this long for its guest */
#define LEASE_S    35      /* an introduced room stays its host's: a pairing window and some */
#define MAX_LEASES 256

typedef struct {
	int fd;
	char in[1024];
	size_t in_len;
	time_t opened;
	int host;              /* 1 host, 0 guest, -1 not yet known */
	char room[8], purpose[16], token[24];
	int ncand;
	char cand[MAX_CANDS][48];
	int done;              /* registration complete */
	char peer[48];
} Conn;

static Conn conns[MAX_CONN];

/* Rooms whose host was introduced to a guest and has not registered again. */
typedef struct { char room[8], purpose[16], token[24]; time_t until; } Lease;
static Lease leases[MAX_LEASES];

static Lease* find_lease(const char* room, const char* purpose) {
	time_t now = time(NULL);
	for (int i = 0; i < MAX_LEASES; i++) {
		Lease* l = &leases[i];
		if (l->room[0] && l->until > now && !strcmp(l->room, room) && !strcmp(l->purpose, purpose)) return l;
	}
	return NULL;
}

static void keep_lease(const Conn* h) {
	time_t now = time(NULL);
	Lease* slot = find_lease(h->room, h->purpose);
	for (int i = 0; !slot && i < MAX_LEASES; i++)
		if (!leases[i].room[0] || leases[i].until <= now) slot = &leases[i];
	if (!slot) return;   /* full: the room is simply free, as before leases */
	snprintf(slot->room, sizeof(slot->room), "%s", h->room);
	snprintf(slot->purpose, sizeof(slot->purpose), "%s", h->purpose);
	snprintf(slot->token, sizeof(slot->token), "%s", h->token);
	slot->until = now + LEASE_S;
}
static int verbose;

static void logf_(const char* fmt, ...) {
	char ts[32];
	time_t t = time(NULL);
	strftime(ts, sizeof(ts), "%F %T", localtime(&t));
	va_list ap;
	va_start(ap, fmt);
	fprintf(stderr, "%s ", ts);
	vfprintf(stderr, fmt, ap);
	va_end(ap);
	fflush(stderr);
}

static void say(Conn* c, const char* fmt, ...) {
	char buf[512];
	va_list ap;
	va_start(ap, fmt);
	int n = vsnprintf(buf, sizeof(buf), fmt, ap);
	va_end(ap);
	if (n > 0) (void)!write(c->fd, buf, (size_t)n);   /* small; a full buffer is the client's loss */
}

static void drop(Conn* c, const char* why) {
	if (verbose && why) logf_("%s: closing (%s)\n", c->peer, why);
	close(c->fd);
	memset(c, 0, sizeof(*c));
	c->fd = -1;
}

static int valid_room(const char* r) {
	if (strlen(r) != 4) return 0;
	for (int i = 0; i < 4; i++) if (r[i] < '0' || r[i] > '9') return 0;
	return 1;
}

static int valid_word(const char* w, size_t max) {
	size_t n = strlen(w);
	if (!n || n >= max) return 0;
	for (size_t i = 0; i < n; i++)
		if (!(w[i] >= 'a' && w[i] <= 'z') && !(w[i] >= 'A' && w[i] <= 'Z') && !(w[i] >= '0' && w[i] <= '9'))
			return 0;
	return 1;
}

static Conn* waiting_host(const char* room, const char* purpose) {
	for (int i = 0; i < MAX_CONN; i++) {
		Conn* c = &conns[i];
		if (c->fd >= 0 && c->done && c->host == 1 &&
		    !strcmp(c->room, room) && !strcmp(c->purpose, purpose))
			return c;
	}
	return NULL;
}

static void send_cands(Conn* to, const Conn* from) {
	for (int i = 0; i < from->ncand; i++) say(to, "PEER %s\n", from->cand[i]);
	say(to, "END\n");
}

static void registered(Conn* c) {
	Conn* h = waiting_host(c->room, c->purpose);
	if (c->host == 1) {
		Lease* l = find_lease(c->room, c->purpose);
		if (l && strcmp(l->token, c->token)) { say(c, "ERR taken\n"); drop(c, "room leased to its host"); return; }
		if (l) l->room[0] = '\0';   /* its host is back */
		if (h && h != c) {
			if (strcmp(h->token, c->token)) { say(c, "ERR taken\n"); drop(c, "room taken"); return; }
			say(h, "ERR replaced\n");
			drop(h, "replaced by its own reconnect");
		}
		c->done = 1;
		say(c, "OK waiting\n");
		logf_("room %s/%s held by %s (%d candidate(s))\n", c->room, c->purpose, c->peer, c->ncand);
		return;
	}
	if (!h) { say(c, "ERR noroom\n"); drop(c, "no such room"); return; }
	send_cands(c, h);
	send_cands(h, c);
	logf_("room %s/%s: %s introduced to %s\n", c->room, c->purpose, c->peer, h->peer);
	keep_lease(h);
	drop(c, NULL);
	drop(h, NULL);
}

static void line(Conn* c, char* l) {
	char a[LINE_MAX_], b[LINE_MAX_], d[LINE_MAX_], e[LINE_MAX_];
	int n = sscanf(l, "%127s %127s %127s %127s", a, b, d, e);
	if (n < 1) return;
	if (!strcmp(a, "NETPLAY-RDV")) return;
	if (c->host < 0 && !strcmp(a, "HOST") && n == 4 && valid_room(b) &&
	    valid_word(d, sizeof(c->purpose)) && valid_word(e, sizeof(c->token))) {
		c->host = 1;
		snprintf(c->room, sizeof(c->room), "%.7s", b);
		snprintf(c->purpose, sizeof(c->purpose), "%.15s", d);
		snprintf(c->token, sizeof(c->token), "%.23s", e);
		return;
	}
	if (c->host < 0 && !strcmp(a, "JOIN") && n == 3 && valid_room(b) && valid_word(d, sizeof(c->purpose))) {
		c->host = 0;
		snprintf(c->room, sizeof(c->room), "%.7s", b);
		snprintf(c->purpose, sizeof(c->purpose), "%.15s", d);
		return;
	}
	/* CHECK: is a host waiting in this room? Answers and changes nothing
	 * (the Worker's CHECK, which a guest asks before it joins). */
	if (c->host < 0 && !strcmp(a, "CHECK") && n == 3 && valid_room(b) && valid_word(d, sizeof(c->purpose))) {
		c->host = 2;
		snprintf(c->room, sizeof(c->room), "%.7s", b);
		snprintf(c->purpose, sizeof(c->purpose), "%.15s", d);
		return;
	}
	if (c->host == 2 && !strcmp(a, "END")) {
		say(c, waiting_host(c->room, c->purpose) ? "OK\n" : "ERR noroom\n");
		drop(c, NULL);
		return;
	}
	if (c->host >= 0 && c->host != 2 && !strcmp(a, "CAND") && (n == 3 || (n == 4 && !strcmp(e, "relay"))) && c->ncand < MAX_CANDS) {
		struct in_addr ia;
		int port = atoi(d);
		if (inet_pton(AF_INET, b, &ia) == 1 && port > 0 && port < 65536) {
			snprintf(c->cand[c->ncand++], sizeof(c->cand[0]), "%.15s %d%s", b, port, n == 4 ? " relay" : "");
			return;
		}
	}
	if (c->host >= 0 && !strcmp(a, "END") && c->ncand > 0) { registered(c); return; }
	say(c, "ERR bad\n");
	drop(c, "malformed");
}

int main(int argc, char** argv) {
	int port = 55440, detach = 0;
	for (int i = 1; i < argc; i++) {
		if (!strcmp(argv[i], "-p") && i + 1 < argc) port = atoi(argv[++i]);
		else if (!strcmp(argv[i], "-v")) verbose = 1;
		else if (!strcmp(argv[i], "-d")) detach = 1;
		else { fprintf(stderr, "usage: %s [-p PORT] [-v] [-d]\n", argv[0]); return 2; }
	}
	if (detach) {
		/* Its own session, so the shell that started it can go. */
		pid_t pid = fork();
		if (pid < 0) { perror("fork"); return 1; }
		if (pid > 0) return 0;
		setsid();
		signal(SIGHUP, SIG_IGN);
	}
	signal(SIGPIPE, SIG_IGN);
	int ls = socket(AF_INET, SOCK_STREAM, 0);
	int on = 1;
	setsockopt(ls, SOL_SOCKET, SO_REUSEADDR, &on, sizeof(on));
	struct sockaddr_in a = { .sin_family = AF_INET, .sin_port = htons((uint16_t)port) };
	if (ls < 0 || bind(ls, (struct sockaddr*)&a, sizeof(a)) < 0 || listen(ls, 64) < 0) {
		perror("listen");
		return 1;
	}
	for (int i = 0; i < MAX_CONN; i++) conns[i].fd = -1;
	logf_("rendezvous listening on TCP %d\n", port);

	for (;;) {
		struct pollfd pf[MAX_CONN + 1];
		int map[MAX_CONN + 1], n = 0;
		pf[n] = (struct pollfd){ ls, POLLIN, 0 }; map[n++] = -1;
		for (int i = 0; i < MAX_CONN; i++)
			if (conns[i].fd >= 0) { pf[n] = (struct pollfd){ conns[i].fd, POLLIN, 0 }; map[n++] = i; }
		poll(pf, (nfds_t)n, 1000);
		time_t now = time(NULL);
		for (int k = 0; k < n; k++) {
			if (!pf[k].revents) continue;
			if (map[k] < 0) {
				struct sockaddr_in from;
				socklen_t fl = sizeof(from);
				int fd = accept(ls, (struct sockaddr*)&from, &fl);
				if (fd < 0) continue;
				int slot = -1;
				for (int i = 0; i < MAX_CONN; i++) if (conns[i].fd < 0) { slot = i; break; }
				if (slot < 0) { (void)!write(fd, "ERR full\n", 9); close(fd); continue; }
				int nd = 1;
				setsockopt(fd, IPPROTO_TCP, TCP_NODELAY, &nd, sizeof(nd));
				fcntl(fd, F_SETFL, fcntl(fd, F_GETFL, 0) | O_NONBLOCK);
				Conn* c = &conns[slot];
				memset(c, 0, sizeof(*c));
				c->fd = fd;
				c->host = -1;
				c->opened = now;
				char ip[INET_ADDRSTRLEN];
				inet_ntop(AF_INET, &from.sin_addr, ip, sizeof(ip));
				snprintf(c->peer, sizeof(c->peer), "%s:%u", ip, ntohs(from.sin_port));
				continue;
			}
			Conn* c = &conns[map[k]];
			if (c->fd < 0) continue;   /* introduced and closed earlier in this pass */
			ssize_t r = read(c->fd, c->in + c->in_len, sizeof(c->in) - 1 - c->in_len);
			if (r <= 0) { drop(c, "client left"); continue; }
			c->in_len += (size_t)r;
			c->in[c->in_len] = '\0';
			char* nl;
			while (c->fd >= 0 && (nl = strchr(c->in, '\n'))) {
				*nl = '\0';
				char l[LINE_MAX_ + 1];
				snprintf(l, sizeof(l), "%s", c->in);
				size_t used = (size_t)(nl - c->in) + 1;
				memmove(c->in, c->in + used, c->in_len - used + 1);
				c->in_len -= used;
				if (!c->done) line(c, l);
			}
			if (c->fd >= 0 && c->in_len >= sizeof(c->in) - 1) drop(c, "line too long");
		}
		for (int i = 0; i < MAX_CONN; i++) {
			Conn* c = &conns[i];
			if (c->fd < 0) continue;
			if (!c->done && now - c->opened > HELLO_S) drop(c, "registration too slow");
			else if (c->done && now - c->opened > ROOM_TTL_S) { say(c, "ERR expired\n"); drop(c, "room expired"); }
		}
	}
}
