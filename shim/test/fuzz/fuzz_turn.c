/* What a TURN or STUN server - or anyone spoofing one - can send: answers to
 * a pending signed request, Data indications, Binding answers. The
 * transaction ID is taken from the input so the fuzzer gets past it. */
#include "../../turn.h"
#include "driver.h"

#include <arpa/inet.h>
#include <assert.h>

int LLVMFuzzerTestOneInput(const uint8_t* data, size_t size) {
	if (size > TURN_MAX) return 0;
	struct sockaddr_in server = { .sin_family = AF_INET, .sin_port = htons(3478) };
	Turn t;
	turn_init(&t, "user", "pass", &server);
	uint8_t req[TURN_MAX];
	turn_allocate(&t, req);
	if (size >= 1 && (data[0] & 1)) {   /* as after the challenge */
		t.keyed = true;
		snprintf(t.realm, sizeof(t.realm), "example.org");
		snprintf(t.nonce, sizeof(t.nonce), "n");
	}
	if (size >= 20) memcpy(t.tid, data + 8, 12);
	struct sockaddr_in peer;
	const uint8_t* d = NULL;
	size_t dl = 0;
	int code = 0;
	TurnResult r = turn_input(&t, data, size, &peer, &d, &dl, &code);
	if (r == TURN_DATA) assert(d >= data && d + dl <= data + size);
	assert(memchr(t.reason, 0, sizeof(t.reason)) && memchr(t.realm, 0, sizeof(t.realm)) &&
	       memchr(t.nonce, 0, sizeof(t.nonce)));
	struct sockaddr_in mapped;
	if (size >= 20) stun_mapped(data, size, data + 8, &mapped);
	return 0;
}

/* Seeds: a Binding success, a 401 challenge, a signed-looking success, a
 * Data indication. */
int fuzz_seed(int n, uint8_t* buf, size_t cap) {
	static const uint8_t seeds[][64] = {
		{ 0x01, 0x01, 0x00, 0x0c, 0x21, 0x12, 0xa4, 0x42, 1,2,3,4,5,6,7,8,9,10,11,12,
		  0x00, 0x20, 0x00, 0x08, 0x00, 0x01, 0xa1, 0x47, 0xe1, 0x12, 0xa6, 0x43 },
		{ 0x01, 0x13, 0x00, 0x1c, 0x21, 0x12, 0xa4, 0x42, 1,2,3,4,5,6,7,8,9,10,11,12,
		  0x00, 0x09, 0x00, 0x04, 0x00, 0x00, 0x04, 0x01,
		  0x00, 0x14, 0x00, 0x03, 'e', 'x', 'a', 0,
		  0x00, 0x15, 0x00, 0x05, 'n', 'o', 'n', 'c', 'e', 0, 0, 0 },
		{ 0x01, 0x03, 0x00, 0x24, 0x21, 0x12, 0xa4, 0x42, 1,2,3,4,5,6,7,8,9,10,11,12,
		  0x00, 0x16, 0x00, 0x08, 0x00, 0x01, 0xa1, 0x47, 0xe1, 0x12, 0xa6, 0x43,
		  0x00, 0x08, 0x00, 0x14, 1,2,3,4,5,6,7,8,9,10,11,12,13,14,15,16,17,18,19,20 },
		{ 0x00, 0x17, 0x00, 0x14, 0x21, 0x12, 0xa4, 0x42, 1,2,3,4,5,6,7,8,9,10,11,12,
		  0x00, 0x12, 0x00, 0x08, 0x00, 0x01, 0xa1, 0x47, 0xe1, 0x12, 0xa6, 0x43,
		  0x00, 0x13, 0x00, 0x02, 'h', 'i', 0, 0 },
	};
	static const size_t lens[] = { 32, 48, 60, 40 };
	if (n >= 4 || lens[n] > cap) return -1;
	memcpy(buf, seeds[n], lens[n]);
	if (n == 0) buf[0] = 0x01;
	return (int)lens[n];
}
