/*
 * stunprobe - what public address does the internet see this device as, and
 * does the router keep one mapping for every destination?
 *
 *   stunprobe [-p LOCAL_PORT] [SERVER[:PORT] ...]
 *
 * Sends a STUN Binding request (RFC 5389) to each server from ONE socket and
 * prints the mapped address each reports. The same public port from every
 * server means the NAT maps by source only ("endpoint-independent"), which
 * hole punching needs; ports that differ by destination mean a symmetric
 * NAT, which needs a TURN relay instead. Default servers are the free public
 * ones internet play is tested with (docs/analysis/internet-play.md).
 *
 * Exit status: 0 every server answered and the mapping is stable, 1 no
 * answer at all, 2 the mapping varies by destination, 3 some servers silent.
 */
#define _GNU_SOURCE
#include <arpa/inet.h>
#include <netdb.h>
#include <poll.h>
#include <stdint.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <sys/socket.h>
#include <time.h>
#include <unistd.h>

#define MAGIC 0x2112A442u

static const char* DEFAULTS[] = {
	"stun.l.google.com:19302", "stun1.l.google.com:19302", "stun.cloudflare.com:3478",
};

static int resolve(const char* spec, struct sockaddr_in* out) {
	char host[256];
	const char* port = "3478";
	snprintf(host, sizeof(host), "%s", spec);
	char* colon = strrchr(host, ':');
	if (colon) { *colon = '\0'; port = colon + 1; }
	struct addrinfo hints = { .ai_family = AF_INET, .ai_socktype = SOCK_DGRAM }, *res;
	if (getaddrinfo(host, port, &hints, &res)) return -1;
	memcpy(out, res->ai_addr, sizeof(*out));
	freeaddrinfo(res);
	return 0;
}

/* XOR-MAPPED-ADDRESS (or plain MAPPED-ADDRESS) from a Binding success. */
static int parse(const uint8_t* b, size_t n, const uint8_t tid[12], struct sockaddr_in* mapped) {
	if (n < 20 || b[0] != 0x01 || b[1] != 0x01) return -1;
	if (((uint32_t)b[4] << 24 | b[5] << 16 | b[6] << 8 | b[7]) != MAGIC || memcmp(b + 8, tid, 12)) return -1;
	size_t len = (size_t)(b[2] << 8 | b[3]), off = 20;
	if (20 + len > n) return -1;
	int found = -1;
	while (off + 4 <= 20 + len) {
		unsigned type = b[off] << 8 | b[off + 1], alen = b[off + 2] << 8 | b[off + 3];
		const uint8_t* v = b + off + 4;
		if (off + 4 + alen > 20 + len) break;
		if ((type == 0x0020 || type == 0x0001) && alen >= 8 && v[1] == 0x01) {
			uint16_t port = (uint16_t)(v[2] << 8 | v[3]);
			uint32_t addr = (uint32_t)v[4] << 24 | v[5] << 16 | v[6] << 8 | v[7];
			if (type == 0x0020) { port ^= MAGIC >> 16; addr ^= MAGIC; }
			memset(mapped, 0, sizeof(*mapped));
			mapped->sin_family = AF_INET;
			mapped->sin_port = htons(port);
			mapped->sin_addr.s_addr = htonl(addr);
			found = 0;
			if (type == 0x0020) break;   /* prefer the XOR form */
		}
		off += 4 + ((alen + 3) & ~3u);
	}
	return found;
}

int main(int argc, char** argv) {
	int local_port = 0, nservers = 0;
	const char* servers[16];
	for (int i = 1; i < argc; i++) {
		if (!strcmp(argv[i], "-p") && i + 1 < argc) local_port = atoi(argv[++i]);
		else if (nservers < 16) servers[nservers++] = argv[i];
	}
	if (!nservers) for (size_t i = 0; i < sizeof(DEFAULTS) / sizeof(DEFAULTS[0]); i++) servers[nservers++] = DEFAULTS[i];

	int fd = socket(AF_INET, SOCK_DGRAM, 0);
	struct sockaddr_in me = { .sin_family = AF_INET, .sin_port = htons((uint16_t)local_port) };
	if (fd < 0 || bind(fd, (struct sockaddr*)&me, sizeof(me)) < 0) { perror("bind"); return 1; }
	socklen_t ml = sizeof(me);
	getsockname(fd, (struct sockaddr*)&me, &ml);
	printf("local port %u\n", ntohs(me.sin_port));

	int answered = 0, first_port = -1, varies = 0;
	char first_addr[INET_ADDRSTRLEN] = "";
	for (int s = 0; s < nservers; s++) {
		struct sockaddr_in to;
		if (resolve(servers[s], &to)) { printf("%-28s cannot resolve\n", servers[s]); continue; }
		uint8_t req[20] = { 0x00, 0x01, 0x00, 0x00, 0x21, 0x12, 0xA4, 0x42 };
		FILE* r = fopen("/dev/urandom", "rb");
		if (!r || fread(req + 8, 1, 12, r) != 12) { perror("urandom"); return 1; }
		fclose(r);
		struct sockaddr_in mapped;
		int ok = -1;
		struct timespec t0, t1;
		clock_gettime(CLOCK_MONOTONIC, &t0);
		for (int attempt = 0; attempt < 4 && ok; attempt++) {
			sendto(fd, req, sizeof(req), 0, (struct sockaddr*)&to, sizeof(to));
			struct pollfd pf = { fd, POLLIN, 0 };
			while (ok && poll(&pf, 1, 500) > 0) {
				uint8_t buf[1024];
				ssize_t n = recv(fd, buf, sizeof(buf), 0);
				if (n > 0) ok = parse(buf, (size_t)n, req + 8, &mapped);
			}
		}
		clock_gettime(CLOCK_MONOTONIC, &t1);
		char srv[INET_ADDRSTRLEN];
		inet_ntop(AF_INET, &to.sin_addr, srv, sizeof(srv));
		if (ok) { printf("%-28s (%s) no answer\n", servers[s], srv); continue; }
		char addr[INET_ADDRSTRLEN];
		inet_ntop(AF_INET, &mapped.sin_addr, addr, sizeof(addr));
		double ms = (t1.tv_sec - t0.tv_sec) * 1e3 + (t1.tv_nsec - t0.tv_nsec) / 1e6;
		printf("%-28s (%s) sees %s:%u in %.0f ms\n", servers[s], srv, addr, ntohs(mapped.sin_port), ms);
		answered++;
		if (first_port < 0) { first_port = ntohs(mapped.sin_port); snprintf(first_addr, sizeof(first_addr), "%s", addr); }
		else if (first_port != ntohs(mapped.sin_port) || strcmp(first_addr, addr)) varies = 1;
	}
	if (!answered) { printf("no STUN server answered\n"); return 1; }
	if (varies) { printf("mapping VARIES by destination: symmetric NAT, hole punching needs TURN\n"); return 2; }
	printf("mapping stable across %d server(s): %s:%d%s\n", answered, first_addr, first_port,
	       first_port == ntohs(me.sin_port) ? " (port preserved)" : "");
	return answered == nservers ? 0 : 3;
}
