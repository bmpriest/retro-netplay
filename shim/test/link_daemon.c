/*
 * A stand-in for the broker and the guest agent around app/sessionlink.c,
 * for shim/test/session-link.sh: the same Inet_connect loops they run,
 * without the rest of the app.
 *
 *   link_daemon host  plain|sealed STATE NICK PORT
 *   link_daemon guest plain|sealed STATE NICK PORT
 *   link_daemon arm   sealed       STATE NICK PORT   an arming exchange, not a link
 *   link_daemon request STATE LINE                   ask STATE's daemon; prints the answer
 *
 * An invitation is appended to STATE/invites ("nonce system rom core nick");
 * the end of the session writes STATE/ended and the guest exits.
 */
#include "../../app/sessionlink.h"
#include "../inet.h"

#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <unistd.h>

static char state[512];
static volatile bool running = true, ended;

static void on_invite(const char* nonce, const char* system, const char* rom, const char* core, const char* nick) {
	char path[600];
	snprintf(path, sizeof(path), "%s/invites", state);
	FILE* f = fopen(path, "a");
	if (f) { fprintf(f, "%s %s %s %s %s\n", nonce, system, rom, core, nick); fclose(f); }
}

static void on_end(void) {
	char path[600];
	snprintf(path, sizeof(path), "%s/ended", state);
	FILE* f = fopen(path, "w");
	if (f) fclose(f);
	ended = true;
}

int main(int argc, char* argv[]) {
	setvbuf(stderr, NULL, _IOLBF, 0);
	if (argc == 4 && !strcmp(argv[1], "request")) {
		char reply[512];
		char line[512];
		/* \t in the argument stands for a tab, for the shell's sake. */
		size_t w = 0;
		for (const char* p = argv[3]; *p && w + 1 < sizeof(line); p++) {
			if (p[0] == '\\' && p[1] == 't') { line[w++] = '\t'; p++; }
			else line[w++] = *p;
		}
		line[w] = '\0';
		if (!SL_request(argv[2], line, reply, sizeof(reply), 6000)) { puts("NODAEMON"); return 1; }
		puts(reply);
		return 0;
	}
	if (argc != 6) { fprintf(stderr, "usage: see link_daemon.c\n"); return 2; }
	const char* role = argv[1];
	bool plain = !strcmp(argv[2], "plain");
	bool host = !strcmp(role, "host");
	snprintf(state, sizeof(state), "%s", argv[3]);
	int port = atoi(argv[5]);
	char peer[64], portstr[16];
	snprintf(peer, sizeof(peer), "127.0.0.1:%d", port);
	snprintf(portstr, sizeof(portstr), "%d", port);
	setenv("NETPLAY_INET_STATE_DIR", state, 1);

	Inet_configure("transport", "enet");
	if (plain) Inet_configure("inet_plain", "1");
	else {
		Inet_configure("inet_passkey", "UDLRABXY");
		Inet_configure("inet_room", "4821");
		Inet_configure("inet_purpose", "broker");
	}
	if (host) Inet_configure("inet_port", portstr);
	else Inet_configure("inet_peer", peer);
	if (!Inet_enabled()) return 1;

	if (!strcmp(role, "arm")) {
		int fd = Inet_connect(false, 0, NULL, &running);
		if (fd < 0) return 1;
		if (write(fd, "MANIFEST 3\n", 11) != 11) return 1;
		sleep(4);
		close(fd);
		Inet_disconnect();
		return 0;
	}

	SL_Handlers h = { on_invite, on_end };
	if (!SL_start(state, host, argv[4], &h)) return 1;
	while (running && !ended) {
		int fd = Inet_connect(host, (uint16_t)port, NULL, &running);
		if (fd < 0) { if (!host) sleep(1); continue; }
		if (host) {
			if (SL_isLink(fd, 3000)) SL_attach(fd);
			else { fprintf(stderr, "[test] an arming connection, not a link\n"); close(fd); }
		} else {
			SL_sayLink(fd);
			SL_attach(fd);
		}
		Inet_disconnect();
		if (!ended && !host) sleep(1);
	}
	SL_stop();
	return 0;
}
