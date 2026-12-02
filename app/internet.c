/*
 * internet - the app's half of internet play. See internet.h.
 */
#include "internet.h"
#include "netsetup.h"
#include "sessionlink.h"
#include "../shim/inet.h"
#include "../shim/pipe.h"

#include <arpa/inet.h>
#include <errno.h>
#include <fcntl.h>
#include <netinet/in.h>
#include <netinet/tcp.h>
#include <poll.h>
#include <pthread.h>
#include <stdint.h>
#include <stdio.h>
#include <string.h>
#include <sys/socket.h>
#include <unistd.h>

static void configure(const char* room, const char* passkey, const char* port) {
	Inet_configure("transport", "enet");
	Inet_configure("inet_room", room);
	Inet_configure("inet_passkey", passkey);
	Inet_configure("inet_purpose", "broker");
	Inet_configure("inet_port", port);
	Inet_configure("inet_rendezvous", NS_settings()->rendezvous);
	Inet_configure("inet_stun", NS_settings()->stun[0] ? NS_settings()->stun : "stun.cloudflare.com:3478");
}

bool NI_generate(char room[5], char passkey[9]) {
	return np_generate_room(room) == 0 && np_generate_passkey(passkey) == 0;
}

int NI_roomCheck(const char* room) {
	if (!NS_settings()->rendezvous[0]) return -1;
	configure(room, "UDLRABXY", "0");   /* the passkey is not sent; CHECK names only the room */
	return Inet_roomCheck();
}

int NI_joinSync(const char* room, const char* passkey, char* err, int errlen) {
	if (!NS_settings()->rendezvous[0]) {
		snprintf(err, errlen, "no rendezvous server set (ctl set rendezvous HOST:PORT)");
		return -1;
	}
	configure(room, passkey, "0");
	if (!Inet_enabled()) { snprintf(err, errlen, "the passkey is 8 of UDLRABXY"); return -1; }
	volatile bool running = true;
	int fd = -1;
	/* A host re-registers its room between pairing windows; a join that
	 * lands in that gap finds no room and simply tries again. */
	for (int attempt = 0; attempt < 3 && fd < 0; attempt++) {
		fd = Inet_connect(false, 0, NULL, &running);
		const char* why = Inet_lastError();
		if (fd < 0 && why && (!strcmp(why, "passkey refused") || !strcmp(why, "room locked"))) break;
		if (fd < 0) sleep(1);
	}
	if (fd < 0) {
		const char* why = Inet_lastError();
		snprintf(err, errlen, "%s", why && *why ? why : "could not reach the host");
		Inet_shutdown();
		return -1;
	}
	int selected = NS_compatSyncFd(fd, err, errlen);
	close(fd);
	Inet_shutdown();
	return selected;
}

/* Left by the broker when its room locks, for the app to end the session
 * and say why (it may not be open then). */
static void closed_path(char* out, size_t n) { snprintf(out, n, "%s/room-closed", NS_statePath()); }

bool NI_roomClosed(void) {
	char p[600];
	closed_path(p, sizeof(p));
	return remove(p) == 0;
}

static volatile bool serving;
static pthread_t serve_thread;
static bool serve_started;

static void* serve_loop(void* arg) {
	(void)arg;
	while (serving) {
		int fd = Inet_connect(true, NI_BROKER_PORT, NULL, &serving);
		if (fd < 0 && !strcmp(Inet_lastError(), "room locked")) {
			/* Too many wrong passkeys: this room and passkey are finished. */
			fprintf(stderr, "[internet] room locked after failed passkey attempts; no longer serving it\n");
			char p[600];
			closed_path(p, sizeof(p));
			FILE* f = fopen(p, "w");
			if (f) fclose(f);
			break;
		}
		if (fd < 0) { if (serving) sleep(1); continue; }
		/* One room serves both: a guest arming (its core manifest first) and,
		 * after it, the guest's agent holding the session link. */
		if (SL_isLink(fd, 5000)) SL_attach(fd);
		else {
			NS_compatServeFd(fd, "internet guest");
			close(fd);
		}
		Inet_disconnect();
	}
	Inet_shutdown();
	return NULL;
}

bool NI_serveStart(const char* room, const char* passkey) {
	if (serve_started) return true;
	if (!NS_settings()->rendezvous[0]) return false;
	char port[8];
	snprintf(port, sizeof(port), "%d", NI_BROKER_PORT);
	configure(room, passkey, port);
	if (!Inet_enabled()) return false;
	char p[600];
	closed_path(p, sizeof(p));
	remove(p);   /* an earlier room's */
	serving = true;
	if (pthread_create(&serve_thread, NULL, serve_loop, NULL) != 0) { serving = false; return false; }
	serve_started = true;
	return true;
}

void NI_serveStop(void) {
	if (!serve_started) return;
	serving = false;
	SL_stop();   /* lets a link the loop is holding go */
	pthread_join(serve_thread, NULL);
	serve_started = false;
}

/* ---- The session link's connections (sessionlink.h) ----
 * The host's broker on a LAN waits for its guests' agents on SL_LAN_PORT -
 * over TCP, any number of them, and over plain ENet for a guest from before
 * TCP; a guest's agent calls its host - TCP on a LAN (ENet against a host that
 * refuses TCP), through the room on the internet - and calls again whenever
 * the link drops, for the whole session. (An internet host serves the link
 * from serve_loop, on its room.) */
static volatile bool linking;
static pthread_t link_thread;
static bool link_started, link_host, link_internet;
static char link_host_ip[64];

/* A peer that vanishes (no FIN: power off, out of range) is noticed in about
 * 5 + 3 x 2 = 11 s, near ENet's 15 s on the same carriers. */
static void link_keepalive(int fd) {
	int on = 1, idle = 5, intvl = 2, cnt = 3;
	setsockopt(fd, SOL_SOCKET, SO_KEEPALIVE, &on, sizeof(on));
	setsockopt(fd, IPPROTO_TCP, TCP_KEEPIDLE, &idle, sizeof(idle));
	setsockopt(fd, IPPROTO_TCP, TCP_KEEPINTVL, &intvl, sizeof(intvl));
	setsockopt(fd, IPPROTO_TCP, TCP_KEEPCNT, &cnt, sizeof(cnt));
	setsockopt(fd, IPPROTO_TCP, TCP_NODELAY, &on, sizeof(on));
}

/* Host, LAN: a guest's TCP link; each holds its own thread while attached. */
static int tcp_listen_fd = -1;
static pthread_t tcp_thread;
static volatile bool tcp_serving;

static void* tcp_link(void* arg) {
	int fd = (int)(intptr_t)arg;
	if (SL_isLink(fd, 5000)) SL_attach(fd);
	else close(fd);
	return NULL;
}

static void* tcp_accept_loop(void* arg) {
	(void)arg;
	while (tcp_serving) {
		struct pollfd p = { tcp_listen_fd, POLLIN, 0 };
		if (poll(&p, 1, 200) <= 0) continue;
		int fd = accept(tcp_listen_fd, NULL, NULL);
		if (fd < 0) continue;
		link_keepalive(fd);
		pthread_t t;
		pthread_attr_t at;
		pthread_attr_init(&at);
		pthread_attr_setdetachstate(&at, PTHREAD_CREATE_DETACHED);
		if (pthread_create(&t, &at, tcp_link, (void*)(intptr_t)fd) != 0) close(fd);
		pthread_attr_destroy(&at);
	}
	return NULL;
}

static bool tcp_serve_start(void) {
	int fd = socket(AF_INET, SOCK_STREAM | SOCK_CLOEXEC, 0);
	if (fd < 0) return false;
	int on = 1;
	setsockopt(fd, SOL_SOCKET, SO_REUSEADDR, &on, sizeof(on));
	struct sockaddr_in a = { .sin_family = AF_INET, .sin_port = htons(SL_LAN_PORT), .sin_addr.s_addr = INADDR_ANY };
	if (bind(fd, (struct sockaddr*)&a, sizeof(a)) != 0 || listen(fd, SL_MAX_LINKS + 1) != 0) {
		fprintf(stderr, "session link: no TCP listener on %d: %s\n", SL_LAN_PORT, strerror(errno));
		close(fd);
		return false;
	}
	tcp_listen_fd = fd;
	tcp_serving = true;
	if (pthread_create(&tcp_thread, NULL, tcp_accept_loop, NULL) != 0) {
		tcp_serving = false;
		close(fd);
		tcp_listen_fd = -1;
		return false;
	}
	return true;
}

static void tcp_serve_stop(void) {
	if (tcp_listen_fd < 0) return;
	tcp_serving = false;
	pthread_join(tcp_thread, NULL);
	close(tcp_listen_fd);
	tcp_listen_fd = -1;
}

/* Guest, LAN: TCP to the host. -1 and *refused when the host answered but has
 * no TCP listener (a build from before it: use ENet); -1 alone when it did
 * not answer in time. */
static int tcp_call(const char* ip, bool* refused) {
	*refused = false;
	struct sockaddr_in a = { .sin_family = AF_INET, .sin_port = htons(SL_LAN_PORT) };
	if (inet_pton(AF_INET, ip, &a.sin_addr) != 1) return -1;
	int fd = socket(AF_INET, SOCK_STREAM | SOCK_CLOEXEC, 0);
	if (fd < 0) return -1;
	fcntl(fd, F_SETFL, fcntl(fd, F_GETFL, 0) | O_NONBLOCK);
	int r = connect(fd, (struct sockaddr*)&a, sizeof(a));
	if (r != 0 && errno == EINPROGRESS) {
		struct pollfd p = { fd, POLLOUT, 0 };
		int err = 0;
		socklen_t el = sizeof(err);
		if (poll(&p, 1, 2000) == 1 && getsockopt(fd, SOL_SOCKET, SO_ERROR, &err, &el) == 0) {
			r = err ? -1 : 0;
			errno = err;
		} else {
			errno = ETIMEDOUT;
		}
	}
	if (r != 0) {
		*refused = errno == ECONNREFUSED;
		close(fd);
		return -1;
	}
	fcntl(fd, F_SETFL, fcntl(fd, F_GETFL, 0) & ~O_NONBLOCK);
	link_keepalive(fd);
	return fd;
}

static void* link_loop(void* arg) {
	(void)arg;
	while (linking) {
		/* A guest on a LAN: TCP first. */
		if (!link_host && !link_internet) {
			bool refused;
			int tfd = tcp_call(link_host_ip, &refused);
			if (tfd >= 0) {
				if (SL_sayLink(tfd)) SL_attach(tfd);
				else close(tfd);
				for (int i = 0; i < 10 && linking; i++) usleep(100 * 1000);
				continue;
			}
			if (!refused) {
				for (int i = 0; i < 20 && linking; i++) usleep(100 * 1000);
				continue;
			}
			/* refused: an older host - its ENet listener below */
		}
		int fd = Inet_connect(link_host, SL_LAN_PORT, NULL, &linking);
		if (fd < 0) {
			/* A host's wait simply ends empty; a guest calls again shortly.
			 * Over the internet each call is a rendezvous join: not too often. */
			int tenths = link_host ? 5 : link_internet ? 50 : 20;
			for (int i = 0; i < tenths && linking; i++) usleep(100 * 1000);
			continue;
		}
		if (link_host) {
			if (SL_isLink(fd, 5000)) SL_attach(fd);
			else close(fd);
		} else if (SL_sayLink(fd)) SL_attach(fd);
		else close(fd);
		Inet_disconnect();
		for (int i = 0; i < 10 && linking && !link_host; i++) usleep(100 * 1000);
	}
	Inet_shutdown();
	return NULL;
}

bool NI_linkStart(bool host, const char* host_ip, const char* room, const char* passkey) {
	if (link_started) return true;
	link_host = host;
	link_internet = !host && room && room[0] && passkey && passkey[0];
	if (link_internet) {
		if (!NS_settings()->rendezvous[0]) return false;
		configure(room, passkey, "0");
	} else {
		Inet_configure("transport", "enet");
		Inet_configure("inet_plain", "1");
		char v[64];
		if (host) {
			snprintf(v, sizeof(v), "%d", SL_LAN_PORT);
			Inet_configure("inet_port", v);
		} else {
			if (!host_ip || !host_ip[0]) return false;
			snprintf(v, sizeof(v), "%s:%d", host_ip, SL_LAN_PORT);
			Inet_configure("inet_peer", v);
			snprintf(link_host_ip, sizeof(link_host_ip), "%s", host_ip);
		}
	}
	if (!Inet_enabled()) return false;
	/* A LAN host takes its guests' links over TCP as well (the ENet listener
	 * stays for a guest from before it). */
	if (host && !tcp_serve_start())
		fprintf(stderr, "session link: guests link over ENet only\n");
	linking = true;
	if (pthread_create(&link_thread, NULL, link_loop, NULL) != 0) { linking = false; tcp_serve_stop(); return false; }
	link_started = true;
	return true;
}

void NI_linkStop(void) {
	if (!link_started) return;
	linking = false;
	SL_stop();   /* lets every attached link go, TCP threads included */
	pthread_join(link_thread, NULL);
	tcp_serve_stop();
	link_started = false;
}
