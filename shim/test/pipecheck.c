/*
 * pipecheck - the encrypted datagram pipe between two processes over UDP,
 * and what it costs.
 *
 *   pipecheck host PORT PASSKEY ROOM [SECONDS]
 *   pipecheck guest ADDRESS PORT PASSKEY ROOM [PINGS]
 *   pipecheck bench
 *
 * The guest pairs (HELLO resent every 250 ms), sends PINGS sealed 64-byte
 * pings that the host echoes, and reports round trips; "bye" ends both. A
 * wrong passkey ends the guest with status 3 ("passkey refused"); a host that
 * ran out of attempts exits 4. bench times a handshake and seal+open at input,
 * state-chunk and MTU sizes, the numbers that decide whether the pipe costs a
 * frame anything.
 */
#define _GNU_SOURCE
#include <arpa/inet.h>
#include <poll.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <sys/socket.h>
#include <time.h>
#include <unistd.h>

#include "../pipe.h"

static double now_ms(void) {
	struct timespec t;
	clock_gettime(CLOCK_MONOTONIC, &t);
	return t.tv_sec * 1e3 + t.tv_nsec / 1e6;
}

static void sid_for(const char* room, uint8_t* sid, size_t* len) {
	*len = (size_t)snprintf((char*)sid, NP_SID_MAX, "room %s", room);
}

static int udp_socket(int port) {
	int fd = socket(AF_INET, SOCK_DGRAM, 0);
	struct sockaddr_in a = { .sin_family = AF_INET, .sin_port = htons((uint16_t)port) };
	if (fd < 0 || bind(fd, (struct sockaddr*)&a, sizeof(a)) < 0) { perror("bind"); exit(1); }
	return fd;
}

static int run_host(int port, const char* passkey, const char* room, int seconds) {
	uint8_t sid[NP_SID_MAX];
	size_t sid_len;
	sid_for(room, sid, &sid_len);
	NP_Pipe p;
	if (np_init(&p, NP_HOST, passkey, sid, sid_len, 0)) { fprintf(stderr, "bad passkey\n"); return 1; }
	int fd = udp_socket(port);
	struct sockaddr_in peer;
	socklen_t pl = sizeof(peer);
	double end = now_ms() + seconds * 1000.0;
	unsigned long echoed = 0, dropped = 0;
	printf("host: room %s waiting on port %d\n", room, port);
	fflush(stdout);
	while (now_ms() < end) {
		struct pollfd pf = { fd, POLLIN, 0 };
		if (poll(&pf, 1, 100) <= 0) continue;
		uint8_t in[2048], plain[2048], reply[NP_HANDSHAKE_MAX], out[2048];
		pl = sizeof(peer);
		ssize_t n = recvfrom(fd, in, sizeof(in), 0, (struct sockaddr*)&peer, &pl);
		if (n <= 0) continue;
		size_t rn = 0;
		NP_State before = p.state;
		int r = np_recv(&p, in, (size_t)n, plain, sizeof(plain), reply, &rn);
		if (rn) sendto(fd, reply, rn, 0, (struct sockaddr*)&peer, pl);
		if (r == NP_E_LOCKED) { printf("host: room locked after %d attempts\n", p.attempts); np_wipe(&p); return 4; }
		if (r < 0) { dropped++; if (r != NP_E_AUTH && r != NP_E_REPLAY) printf("host: dropped (%s)\n", np_strerror(r)); continue; }
		if (before != NP_ESTABLISHED && p.state == NP_ESTABLISHED) {
			char fp[3];
			np_fingerprint(&p, fp);
			printf("host: paired on attempt %d, fingerprint %s\n", p.attempts, fp);
			fflush(stdout);
		}
		if (r > 0) {
			if (r == 3 && !memcmp(plain, "bye", 3)) {
				printf("host: guest said bye after %lu echoes, %lu dropped\n", echoed, dropped);
				np_wipe(&p);
				return 0;
			}
			int m = np_seal(&p, plain, (size_t)r, out, sizeof(out));
			if (m > 0) { sendto(fd, out, (size_t)m, 0, (struct sockaddr*)&peer, pl); echoed++; }
		}
	}
	printf("host: timed out (state %d, %d attempts)\n", p.state, p.attempts);
	np_wipe(&p);
	return 2;
}

static int run_guest(const char* addr, int port, const char* passkey, const char* room, int pings) {
	uint8_t sid[NP_SID_MAX];
	size_t sid_len;
	sid_for(room, sid, &sid_len);
	NP_Pipe p;
	if (np_init(&p, NP_GUEST, passkey, sid, sid_len, 0)) { fprintf(stderr, "bad passkey\n"); return 1; }
	int fd = udp_socket(0);
	struct sockaddr_in to = { .sin_family = AF_INET, .sin_port = htons((uint16_t)port) };
	inet_pton(AF_INET, addr, &to.sin_addr);
	uint8_t msg[NP_HANDSHAKE_MAX], in[2048], plain[2048], out[2048];
	size_t mn = np_start(&p, msg);
	double started = now_ms(), resend_at = 0, deadline = started + 10000;
	while (p.state != NP_ESTABLISHED) {
		if (now_ms() > deadline) { printf("guest: no answer\n"); return 2; }
		if (now_ms() >= resend_at) {
			mn = np_resend(&p, msg);
			if (mn) sendto(fd, msg, mn, 0, (struct sockaddr*)&to, sizeof(to));
			resend_at = now_ms() + 250;
		}
		struct pollfd pf = { fd, POLLIN, 0 };
		if (poll(&pf, 1, 50) <= 0) continue;
		ssize_t n = recv(fd, in, sizeof(in), 0);
		if (n <= 0) continue;
		size_t rn = 0;
		int r = np_recv(&p, in, (size_t)n, plain, sizeof(plain), msg, &rn);
		if (rn) sendto(fd, msg, rn, 0, (struct sockaddr*)&to, sizeof(to));
		if (r == NP_E_PASSKEY) { printf("guest: passkey refused\n"); np_wipe(&p); return 3; }
	}
	char fp[3];
	np_fingerprint(&p, fp);
	printf("guest: paired in %.1f ms, fingerprint %s\n", now_ms() - started, fp);

	double sum = 0, worst = 0, best = 1e9;
	int got = 0;
	for (int i = 0; i < pings; i++) {
		uint8_t ping[64] = {0};
		double t0 = now_ms();
		memcpy(ping, &t0, sizeof(t0));
		ping[8] = (uint8_t)i;
		int m = np_seal(&p, ping, sizeof(ping), out, sizeof(out));
		sendto(fd, out, (size_t)m, 0, (struct sockaddr*)&to, sizeof(to));
		double wait_end = t0 + 1000;
		while (now_ms() < wait_end) {
			struct pollfd pf = { fd, POLLIN, 0 };
			if (poll(&pf, 1, 20) <= 0) continue;
			ssize_t n = recv(fd, in, sizeof(in), 0);
			int r = n > 0 ? np_recv(&p, in, (size_t)n, plain, sizeof(plain), NULL, NULL) : -1;
			if (r == 64 && plain[8] == (uint8_t)i) {
				double rtt = now_ms() - t0;
				sum += rtt; got++;
				if (rtt > worst) worst = rtt;
				if (rtt < best) best = rtt;
				break;
			}
		}
	}
	int m = np_seal(&p, (const uint8_t*)"bye", 3, out, sizeof(out));
	for (int i = 0; i < 3; i++) sendto(fd, out, (size_t)m, 0, (struct sockaddr*)&to, sizeof(to));
	if (got) printf("guest: %d/%d echoes, round trip %.2f / %.2f / %.2f ms\n", got, pings, best, sum / got, worst);
	np_wipe(&p);
	return got == pings ? 0 : 5;
}

static double per_op_us(const uint8_t* data, size_t n, int iters, NP_Pipe* a, NP_Pipe* b) {
	static uint8_t sealed[8 << 10], plain[8 << 10];
	double t0 = now_ms();
	for (int i = 0; i < iters; i++) {
		int m = np_seal(a, data, n, sealed, sizeof(sealed));
		if (np_recv(b, sealed, (size_t)m, plain, sizeof(plain), NULL, NULL) != (int)n) { fprintf(stderr, "bench: open failed\n"); exit(1); }
	}
	return (now_ms() - t0) * 1000.0 / iters;
}

static int run_bench(void) {
	static const uint8_t sid[] = "room 0000";
	NP_Pipe h, g;
	uint8_t a[NP_HANDSHAKE_MAX], b[NP_HANDSHAKE_MAX];
	size_t an, bn;
	int rounds = 20;
	double t0 = now_ms();
	for (int i = 0; i < rounds; i++) {
		np_init(&h, NP_HOST, "UDLRABXY", sid, sizeof(sid) - 1, 0);
		np_init(&g, NP_GUEST, "UDLRABXY", sid, sizeof(sid) - 1, 0);
		an = np_start(&g, a);
		np_recv(&h, a, an, NULL, 0, b, &bn);
		np_recv(&g, b, bn, NULL, 0, a, &an);
		np_recv(&h, a, an, NULL, 0, b, &bn);
	}
	double hs = (now_ms() - t0) / rounds;
	printf("handshake, both sides in one process: %.2f ms\n", hs);

	static uint8_t data[8 << 10];
	for (size_t i = 0; i < sizeof(data); i++) data[i] = (uint8_t)i;
	struct { size_t n; const char* what; } sizes[] = {
		{ 12, "an input datagram (12 bytes)" },
		{ 40, "an input datagram with 3 redundant entries (40 bytes)" },
		{ 1200, "an MTU-sized state chunk (1200 bytes)" },
		{ 4096, "a 4 KB state chunk" },
	};
	for (size_t i = 0; i < sizeof(sizes) / sizeof(sizes[0]); i++) {
		int iters = sizes[i].n < 100 ? 200000 : 20000;
		double us = per_op_us(data, sizes[i].n, iters, &g, &h);
		printf("seal + open %s: %.2f us\n", sizes[i].what, us);
	}
	double us = per_op_us(data, 1200, 20000, &g, &h);
	double ps_state = 4.4 * 1024 * 1024 / 1200 * us / 1000;
	printf("a 4.4 MB PlayStation state in 1200-byte chunks: %.0f ms of seal + open\n", ps_state);
	/* Each frame a device seals its input datagram and opens the peer's;
	 * hashes go every 300 frames. */
	printf("per frame at 60 fps (seal one 40-byte input, open one): %.4f ms of a 16.7 ms frame\n",
	       per_op_us(data, 40, 200000, &g, &h) / 1000);
	np_wipe(&h);
	np_wipe(&g);
	return 0;
}

int main(int argc, char** argv) {
	if (argc >= 2 && !strcmp(argv[1], "bench")) return run_bench();
	if (argc >= 5 && !strcmp(argv[1], "host"))
		return run_host(atoi(argv[2]), argv[3], argv[4], argc > 5 ? atoi(argv[5]) : 30);
	if (argc >= 6 && !strcmp(argv[1], "guest"))
		return run_guest(argv[2], atoi(argv[3]), argv[4], argv[5], argc > 6 ? atoi(argv[6]) : 100);
	fprintf(stderr, "usage: %s host PORT PASSKEY ROOM [SECONDS] | guest ADDRESS PORT PASSKEY ROOM [PINGS] | bench\n", argv[0]);
	return 2;
}
