/* A rendezvous answer's PEER lines, from the server over the internet. */
#include "../../rdvline.h"
#include "driver.h"

#include <assert.h>

int LLVMFuzzerTestOneInput(const uint8_t* data, size_t size) {
	char line[512];
	if (size >= sizeof(line)) size = sizeof(line) - 1;
	memcpy(line, data, size);
	line[size] = '\0';
	struct sockaddr_in peer;
	bool relay = true;
	if (rdv_peer_line(line, &peer, &relay)) assert(peer.sin_port != 0 && peer.sin_family == AF_INET);
	return 0;
}

int fuzz_seed(int n, uint8_t* buf, size_t cap) {
	static const char* seeds[] = { "PEER 203.0.113.7 40000", "PEER 10.0.0.2 55437 relay",
	                               "PEER 999.1.1.1 1", "PEER 1.2.3.4 65536" };
	if (n >= 4 || strlen(seeds[n]) > cap) return -1;
	memcpy(buf, seeds[n], strlen(seeds[n]));
	return (int)strlen(seeds[n]);
}
