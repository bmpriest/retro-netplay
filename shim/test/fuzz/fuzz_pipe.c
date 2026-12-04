/* The encrypted pipe's receive side: what anyone on the internet can send a
 * host's game socket before (and after) it has proved the passkey.
 *
 * Input: one scenario byte - which side receives and how far the handshake
 * has got - then chunks of {flags, length, bytes}. A chunk goes to the
 * scenario's side as it is, or (flag 2, once keys exist) sealed by the other
 * side first, so the replay window and the opened-data path see valid DATA
 * in any order the fuzzer likes. np_recv must never read or write out of
 * bounds and never change state for a datagram it drops. */
#include "../../pipe.h"
#include "driver.h"

#include <assert.h>
#include <stdbool.h>

static const char* KEY = "UDLRABXY";
static const uint8_t SID[] = "4821:fuzz";

/* Host and guest at `stage`: 0 host waiting, 1 host replied, 2 both
 * established, 3 guest hello sent. */
static void setup(NP_Pipe* h, NP_Pipe* g, int stage) {
	np_init(h, NP_HOST, KEY, SID, sizeof(SID) - 1, 3);
	np_init(g, NP_GUEST, KEY, SID, sizeof(SID) - 1, 0);
	if (stage == 0) return;
	uint8_t m[NP_HANDSHAKE_MAX], r[NP_HANDSHAKE_MAX], plain[64];
	size_t ml = np_start(g, m), rl = 0;
	if (stage == 3) return;
	np_recv(h, m, ml, plain, sizeof(plain), r, &rl);
	if (stage == 1) return;
	size_t cl = 0;
	uint8_t c[NP_HANDSHAKE_MAX];
	np_recv(g, r, rl, plain, sizeof(plain), c, &cl);
	np_recv(h, c, cl, plain, sizeof(plain), NULL, NULL);
}

int LLVMFuzzerTestOneInput(const uint8_t* data, size_t size) {
	if (size < 1) return 0;
	int stage = data[0] % 4;
	bool to_guest = (data[0] >> 2) & 1;
	/* Each stage's pair once, then copied: NP_Pipe is plain data, and a
	 * handshake per input (X25519 twice) held the fuzzer to ~300 a second.
	 * The same keys every time also make a crash replay exactly. */
	static NP_Pipe ch[4], cg[4];
	static bool made[4];
	if (!made[stage]) { setup(&ch[stage], &cg[stage], stage); made[stage] = true; }
	NP_Pipe h = ch[stage], g = cg[stage];
	NP_Pipe* rx = to_guest ? &g : &h;
	NP_Pipe* tx = to_guest ? &h : &g;
	size_t off = 1;
	while (off + 2 <= size) {
		uint8_t flags = data[off], len = data[off + 1];
		off += 2;
		if (off + len > size) len = (uint8_t)(size - off);
		const uint8_t* bytes = data + off;
		off += len;
		uint8_t pkt[512];
		size_t n = len;
		if ((flags & 2) && tx->state == NP_ESTABLISHED) {
			int s = np_seal(tx, bytes, len, pkt, sizeof(pkt));
			if (s <= 0) continue;
			n = (size_t)s;
			if (flags & 4) pkt[1 + (flags >> 4) % 8] ^= 1;   /* a changed counter */
		} else {
			memcpy(pkt, bytes, len);
		}
		NP_Pipe before = *rx;
		uint8_t plain[512], reply[NP_HANDSHAKE_MAX];
		size_t reply_len = 0;
		int r = np_recv(rx, pkt, n, plain, (flags & 8) ? 8 : sizeof(plain), reply, &reply_len);
		assert(reply_len <= NP_HANDSHAKE_MAX);
		if (r > 0) assert((size_t)r <= sizeof(plain) && (size_t)r + NP_OVERHEAD <= n);
		/* "Nothing from a dropped datagram changes state" (pipe.h), except
		 * where it is the passkey's answer - exactly these: */
		uint8_t type = n ? pkt[0] : 0;
		bool wrong_confirm = r == NP_E_AUTH && type == 0x03 && before.state == NP_REPLIED;
		bool spent_hello = r == NP_E_PEER && type == 0x01;
		bool locked = r == NP_E_LOCKED && type == 0x01;
		/* A REPLY with a degenerate key is dropped like any bad datagram
		 * (1193169): NP_E_PEER with nothing changed. NP_E_PEER from derive()
		 * still fails the attempt, as a wrong passkey does. */
		bool dropped_reply = r == NP_E_PEER && type == 0x02 && !memcmp(&before, rx, sizeof(before));
		bool wrong_reply = !dropped_reply && (r == NP_E_PASSKEY || r == NP_E_PEER) &&
			type == 0x02 && before.state == NP_HELLO_SENT;
		if (r < 0 && !wrong_confirm && !spent_hello && !locked && !wrong_reply)
			assert(!memcmp(&before, rx, sizeof(before)));
		if (wrong_confirm) assert(rx->state == NP_WAITING && rx->attempts == before.attempts);
		if (spent_hello) assert(rx->state == NP_WAITING && rx->attempts == before.attempts + 1);
		if (locked) assert(rx->state == NP_LOCKED && rx->attempts == before.attempts);
		if (wrong_reply) assert(rx->state == NP_FAILED);
		/* A host never answers more HELLOs than it has attempts. */
		if (rx->role == NP_HOST) assert(rx->attempts <= rx->max_attempts);
	}
	np_wipe(&h);
	np_wipe(&g);
	return 0;
}

/* Seeds: each handshake message, DATA, and a sealed-data script. */
int fuzz_seed(int n, uint8_t* buf, size_t cap) {
	NP_Pipe h, g;
	uint8_t m[NP_HANDSHAKE_MAX], r[NP_HANDSHAKE_MAX], c[NP_HANDSHAKE_MAX], plain[64];
	size_t ml, rl = 0, cl = 0;
	np_init(&h, NP_HOST, KEY, SID, sizeof(SID) - 1, 3);
	np_init(&g, NP_GUEST, KEY, SID, sizeof(SID) - 1, 0);
	ml = np_start(&g, m);
	np_recv(&h, m, ml, plain, sizeof(plain), r, &rl);
	np_recv(&g, r, rl, plain, sizeof(plain), c, &cl);
	uint8_t d[64];
	int dl = np_seal(&g, (const uint8_t*)"hello", 5, d, sizeof(d));
	const uint8_t* msg[] = { m, r, c, d };
	size_t len[] = { ml, rl, cl, (size_t)dl };
	uint8_t scenario[] = { 0, 3 | 4, 1, 2 };
	if (n < 4) {
		if (3 + len[n] > cap) return -1;
		buf[0] = scenario[n]; buf[1] = 0; buf[2] = (uint8_t)len[n];
		memcpy(buf + 3, msg[n], len[n]);
		return (int)(3 + len[n]);
	}
	if (n == 4) {   /* established host: sealed DATA, a repeat, a damaged one */
		const uint8_t s[] = { 2, 2, 4, 'a', 'b', 'c', 'd', 2, 1, 'e', 6, 1, 'f', 10, 0 };
		memcpy(buf, s, sizeof(s));
		return (int)sizeof(s);
	}
	return -1;
}
