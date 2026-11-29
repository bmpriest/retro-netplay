/*
 * rdvline - the one line of a rendezvous answer that carries data: a peer's
 * candidate, "PEER <ip> <port> [relay]". Header-only so inet.c and the
 * fuzzer (shim/test/fuzz) share the same code. The answer comes from the
 * rendezvous server over the internet, so nothing in it is trusted.
 */
#ifndef NETPLAY_RDVLINE_H
#define NETPLAY_RDVLINE_H

#include <arpa/inet.h>
#include <netinet/in.h>
#include <stdbool.h>
#include <stdio.h>
#include <string.h>

/* True, with *peer and *relay filled, for a well-formed PEER line with an
 * IPv4 address and a port 1-65535. */
static inline bool rdv_peer_line(const char* line, struct sockaddr_in* peer, bool* relay) {
	char ip[64], kind[16] = "";
	unsigned p = 0;
	if (sscanf(line, "PEER %63s %u %15s", ip, &p, kind) < 2 || !p || p >= 65536) return false;
	memset(peer, 0, sizeof(*peer));
	peer->sin_family = AF_INET;
	peer->sin_port = htons((uint16_t)p);
	*relay = !strcmp(kind, "relay");
	return inet_pton(AF_INET, ip, &peer->sin_addr) == 1;
}

#endif
