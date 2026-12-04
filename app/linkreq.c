/*
 * linkreq - the client half of sessionlink.h: SL_request and the local
 * socket's name, for every program that talks to this device's session-link
 * daemon (the app, the quick menu, the cable daemon, the broker's --invite)
 * without holding a link itself, so without linking inet.c.
 */
#define _GNU_SOURCE
#include "sessionlink.h"

#include <poll.h>
#include <stdint.h>
#include <stdio.h>
#include <string.h>
#include <sys/socket.h>
#include <unistd.h>

/* An abstract socket (no file): the state directory is on the SD card,
 * whose FAT/exFAT cannot hold a socket, and its path can be longer than a
 * socket path may be. Named by a hash of that directory, so each state
 * directory - a test's, the device's - has its own. */
void SL_socketName(const char* state, struct sockaddr_un* a, socklen_t* len) {
	uint32_t h = 2166136261u;
	for (const char* p = state; *p; p++) h = (h ^ (uint8_t)*p) * 16777619u;
	memset(a, 0, sizeof(*a));
	a->sun_family = AF_UNIX;
	int n = snprintf(a->sun_path + 1, sizeof(a->sun_path) - 1, "netplay-link-%08x", h);
	*len = (socklen_t)(offsetof(struct sockaddr_un, sun_path) + 1 + (size_t)n);
}

bool SL_request(const char* state_dir, const char* request, char* reply, size_t reply_len, int timeout_ms) {
	int s = socket(AF_UNIX, SOCK_DGRAM | SOCK_CLOEXEC, 0);
	if (s < 0) return false;
	/* An abstract, kernel-named address of our own, for the answer. */
	struct sockaddr_un me = { .sun_family = AF_UNIX };
	if (bind(s, (struct sockaddr*)&me, sizeof(sa_family_t)) != 0) { close(s); return false; }
	struct sockaddr_un to;
	socklen_t tolen;
	SL_socketName(state_dir, &to, &tolen);
	if (sendto(s, request, strlen(request), 0, (struct sockaddr*)&to, tolen) < 0) { close(s); return false; }
	struct pollfd p = { s, POLLIN, 0 };
	bool ok = poll(&p, 1, timeout_ms) > 0;
	if (ok) {
		ssize_t r = recv(s, reply, reply_len - 1, 0);
		ok = r >= 0;
		if (ok) reply[r] = '\0';
	}
	close(s);
	return ok;
}

/* A program that holds no link (the quick menu, the cable daemon) is never
 * connected through one; sessionlink.c's definition replaces this wherever
 * the link is linked in. Without it, netsetup.c's session-end wait left the
 * cable daemon unlinkable. */
__attribute__((weak)) bool SL_isConnected(void) { return false; }
