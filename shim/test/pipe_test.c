/*
 * The encrypted datagram pipe (shim/pipe.c): pairing, wrong passkeys, the
 * host's attempt limit, lost and repeated handshake messages, tampering,
 * replay, and the generated room and passkey. Everything in memory; the
 * two-process run over UDP is pipecheck.c.
 */
#include <stdio.h>
#include <stdlib.h>
#include <string.h>

#include "../pipe.h"
#include "../vendor/monocypher/monocypher.h"

static int failures;
#define CHECK(cond, ...) do { if (cond) { printf("  ok   "); printf(__VA_ARGS__); printf("\n"); } \
	else { failures++; printf("  FAIL "); printf(__VA_ARGS__); printf("  (%s:%d)\n", __FILE__, __LINE__); } } while (0)

static const uint8_t SID[] = "room 4821 nonce 0123456789abcdef";
#define SIDLEN (sizeof(SID) - 1)

static void hex(uint8_t* out, const char* s) {
	for (size_t i = 0; s[2 * i]; i++) sscanf(s + 2 * i, "%2hhx", &out[i]);
}

/* Run a handshake between h and g with no loss; returns g's final np_recv. */
static int pair(NP_Pipe* h, NP_Pipe* g) {
	uint8_t a[NP_HANDSHAKE_MAX], b[NP_HANDSHAKE_MAX];
	size_t an = np_start(g, a), bn = 0;
	int r = np_recv(h, a, an, NULL, 0, b, &bn);
	if (r < 0 || !bn) return r < 0 ? r : -100;
	r = np_recv(g, b, bn, NULL, 0, a, &an);
	if (r < 0) return r;
	if (!an) return -101;
	int rh = np_recv(h, a, an, NULL, 0, b, &bn);
	return rh < 0 ? rh : r;
}

int main(void) {
	NP_Pipe h, g;
	uint8_t buf[2048], out[2048], hs[NP_HANDSHAKE_MAX];
	size_t hn;

	printf("== encrypted datagram pipe\n");

	/* The vendored X25519 against RFC 7748 section 5.2. */
	uint8_t k[32], u[32], want[32], got[32];
	hex(k, "a546e36bf0527c9d3b16154b82465edd62144c0ac1fc5a18506a2244ba449ac4");
	hex(u, "e6db6867583030db3594c1a424b15f7c726624ec26b3353b10a903a6d0ab1c4c");
	hex(want, "c3da55379de9c6908e94ea4df28d084f32eccf03491c71f754b4075577a28552");
	crypto_x25519(got, k, u);
	CHECK(!memcmp(got, want, 32), "vendored X25519 matches RFC 7748");

	/* Pairing with the same passkey. */
	np_init(&h, NP_HOST, "UDLRABXY", SID, SIDLEN, 0);
	np_init(&g, NP_GUEST, "UDLRABXY", SID, SIDLEN, 0);
	int r = pair(&h, &g);
	CHECK(r == 0 && h.state == NP_ESTABLISHED && g.state == NP_ESTABLISHED,
	      "same passkey: both established (%s)", np_strerror(r));
	char fh[3], fg[3];
	np_fingerprint(&h, fh);
	np_fingerprint(&g, fg);
	CHECK(!strcmp(fh, fg) && fh[0] != '?', "fingerprints match (%s)", fh);

	/* Data both ways, every size up to an MTU's worth. */
	int bad = 0;
	for (int i = 0; i < 1200; i++) {
		for (int j = 0; j < i; j++) buf[j] = (uint8_t)(i * 31 + j);
		NP_Pipe* from = i & 1 ? &h : &g;
		NP_Pipe* to = i & 1 ? &g : &h;
		int n = np_seal(from, buf, (size_t)i, out, sizeof(out));
		uint8_t plain[2048];
		int m = np_recv(to, out, (size_t)n, plain, sizeof(plain), NULL, NULL);
		if (n != i + NP_OVERHEAD || m != i || memcmp(plain, buf, (size_t)i)) bad++;
	}
	CHECK(!bad, "1200 datagrams of 0-1199 bytes both ways arrive intact");

	/* What travels is not the plaintext. */
	memset(buf, 'A', 64);
	int n = np_seal(&g, buf, 64, out, sizeof(out));
	CHECK(n == 64 + NP_OVERHEAD && !memmem(out, (size_t)n, "AAAAAAAA", 8), "ciphertext does not carry the plaintext");

	/* Tampering anywhere - type, counter, ciphertext, tag - is refused. */
	uint8_t plain[2048];
	int refused = 0;
	for (int pos = 1; pos < n; pos++) {
		uint8_t t[2048];
		memcpy(t, out, (size_t)n);
		t[pos] ^= 0x01;
		if (np_recv(&h, t, (size_t)n, plain, sizeof(plain), NULL, NULL) < 0) refused++;
	}
	CHECK(refused == n - 1, "a flipped bit in any of %d positions is refused (%d)", n - 1, refused);
	CHECK(np_recv(&h, out, (size_t)n, plain, sizeof(plain), NULL, NULL) == 64, "the untouched datagram still opens");

	/* Replay and reordering. */
	CHECK(np_recv(&h, out, (size_t)n, plain, sizeof(plain), NULL, NULL) == NP_E_REPLAY, "the same datagram twice: replay");
	uint8_t held[70][128];
	int held_n[70];
	for (int i = 0; i < 70; i++) held_n[i] = np_seal(&g, buf, 16, held[i], sizeof(held[i]));
	np_recv(&h, held[69], (size_t)held_n[69], plain, sizeof(plain), NULL, NULL);
	CHECK(np_recv(&h, held[30], (size_t)held_n[30], plain, sizeof(plain), NULL, NULL) == 16,
	      "39 behind the newest: accepted out of order");
	CHECK(np_recv(&h, held[3], (size_t)held_n[3], plain, sizeof(plain), NULL, NULL) == NP_E_REPLAY,
	      "66 behind the newest: outside the window");
	CHECK(np_recv(&h, held[68], (size_t)held_n[68], plain, sizeof(plain), NULL, NULL) == 16,
	      "1 behind: accepted");

	/* Keys are per direction: our own datagram does not open here. Fresh
	 * pipes, and the host's counter run ahead of what it has received, so
	 * it is the key that refuses it and not the replay window. */
	np_init(&h, NP_HOST, "UDLRABXY", SID, SIDLEN, 0);
	np_init(&g, NP_GUEST, "UDLRABXY", SID, SIDLEN, 0);
	pair(&h, &g);
	for (int i = 0; i < 100; i++) n = np_seal(&h, buf, 16, out, sizeof(out));
	CHECK(np_recv(&h, out, (size_t)n, plain, sizeof(plain), NULL, NULL) == NP_E_AUTH, "a datagram reflected back is refused");
	np_wipe(&h);
	np_wipe(&g);

	/* Wrong passkey: the guest learns at once, the host stays open. */
	np_init(&h, NP_HOST, "UDLRABXY", SID, SIDLEN, 0);
	np_init(&g, NP_GUEST, "UDLRABXX", SID, SIDLEN, 0);
	r = pair(&h, &g);
	CHECK(r == NP_E_PASSKEY && g.state == NP_FAILED && h.state != NP_ESTABLISHED,
	      "one press different: guest told the passkey is wrong (%s)", np_strerror(r));
	CHECK(np_seal(&g, buf, 4, out, sizeof(out)) == NP_E_STATE, "a failed guest cannot send");
	np_init(&g, NP_GUEST, "UDLRABXY", SID, SIDLEN, 0);
	CHECK(pair(&h, &g) == 0 && h.state == NP_ESTABLISHED, "the right passkey still pairs afterwards");
	CHECK(h.attempts == 2, "that was the host's second attempt (%d)", h.attempts);

	/* Another room: same passkey, different session id. */
	np_init(&h, NP_HOST, "UDLRABXY", SID, SIDLEN, 0);
	np_init(&g, NP_GUEST, "UDLRABXY", (const uint8_t*)"room 4822", 9, 0);
	CHECK(pair(&h, &g) == NP_E_PASSKEY, "same passkey, other room: refused");

	/* The host's attempt limit. */
	np_init(&h, NP_HOST, "AAAAAAAA", SID, SIDLEN, 0);
	int wrong = 0;
	for (int i = 0; i < NP_MAX_ATTEMPTS; i++) {
		np_init(&g, NP_GUEST, "BBBBBBBB", SID, SIDLEN, 0);
		if (pair(&h, &g) == NP_E_PASSKEY) wrong++;
	}
	CHECK(wrong == NP_MAX_ATTEMPTS, "%d wrong guesses all refused", NP_MAX_ATTEMPTS);
	np_init(&g, NP_GUEST, "AAAAAAAA", SID, SIDLEN, 0);
	hn = np_start(&g, hs);
	size_t rn = 0;
	uint8_t rep[NP_HANDSHAKE_MAX];
	r = np_recv(&h, hs, hn, NULL, 0, rep, &rn);
	CHECK(r == NP_E_LOCKED && !rn && h.state == NP_LOCKED, "then even the right passkey gets no answer: room locked");

	/* A HELLO with no CONFIRM still spends an attempt: the REPLY was the test. */
	np_init(&h, NP_HOST, "AAAAAAAA", SID, SIDLEN, 2);
	np_init(&g, NP_GUEST, "BBBBBBBB", SID, SIDLEN, 0);
	hn = np_start(&g, hs);
	np_recv(&h, hs, hn, NULL, 0, rep, &rn);
	np_init(&g, NP_GUEST, "BBBBBBBB", SID, SIDLEN, 0);
	hn = np_start(&g, hs);
	np_recv(&h, hs, hn, NULL, 0, rep, &rn);
	np_init(&g, NP_GUEST, "AAAAAAAA", SID, SIDLEN, 0);
	hn = np_start(&g, hs);
	CHECK(np_recv(&h, hs, hn, NULL, 0, rep, &rn) == NP_E_LOCKED, "abandoned handshakes count against the limit");

	/* Retransmits: a repeated HELLO is answered again without spending an
	 * attempt; a repeated REPLY gets the CONFIRM again. */
	np_init(&h, NP_HOST, "XYXYXYXY", SID, SIDLEN, 0);
	np_init(&g, NP_GUEST, "XYXYXYXY", SID, SIDLEN, 0);
	hn = np_start(&g, hs);
	uint8_t rep2[NP_HANDSHAKE_MAX];
	size_t rn2 = 0;
	np_recv(&h, hs, hn, NULL, 0, rep, &rn);
	np_recv(&h, hs, hn, NULL, 0, rep2, &rn2);
	CHECK(rn == rn2 && !memcmp(rep, rep2, rn) && h.attempts == 1, "a repeated HELLO gets the same REPLY, one attempt");
	uint8_t conf[NP_HANDSHAKE_MAX], conf2[NP_HANDSHAKE_MAX];
	size_t cn = 0, cn2 = 0;
	np_recv(&g, rep, rn, NULL, 0, conf, &cn);
	np_recv(&g, rep2, rn2, NULL, 0, conf2, &cn2);
	CHECK(cn && cn == cn2 && !memcmp(conf, conf2, cn), "a repeated REPLY gets the same CONFIRM");
	/* ...also when the caller has nowhere to send it (a NULL reply crashed
	 * relcheck's ENet guest on a 165 ms link). */
	CHECK(np_recv(&g, rep2, rn2, plain, sizeof(plain), NULL, NULL) == 0,
	      "a repeated REPLY with no reply buffer is absorbed, not written to NULL");

	/* CONFIRM lost: the guest's first DATA confirms instead. */
	CHECK(h.state == NP_REPLIED, "host still waiting (CONFIRM not delivered)");
	CHECK(np_seal(&h, buf, 4, out, sizeof(out)) == NP_E_STATE, "an unconfirmed host does not send");
	n = np_seal(&g, buf, 32, out, sizeof(out));
	CHECK(np_recv(&h, out, (size_t)n, plain, sizeof(plain), NULL, NULL) == 32 && h.state == NP_ESTABLISHED,
	      "the guest's first DATA confirms the host");
	CHECK(np_recv(&h, conf, cn, NULL, 0, rep, &rn) == 0, "the late CONFIRM is harmless");

	/* Junk. */
	CHECK(np_recv(&h, (const uint8_t*)"", 0, NULL, 0, rep, &rn) == NP_E_SHORT, "empty datagram refused");
	CHECK(np_recv(&h, (const uint8_t*)"\x7f", 1, NULL, 0, rep, &rn) == NP_E_TYPE, "unknown type refused");
	hs[1] = 9;
	CHECK(np_recv(&h, hs, 34, NULL, 0, rep, &rn) == NP_E_TYPE, "unknown version refused");
	CHECK(np_init(&g, NP_GUEST, "UDLRABX", SID, SIDLEN, 0) == NP_E_TYPE, "a 7-press passkey is refused");
	CHECK(np_init(&g, NP_GUEST, "UDLRABXZ", SID, SIDLEN, 0) == NP_E_TYPE, "a symbol outside the alphabet is refused");

	/* A degenerate key (the identity point) from a malicious guest. */
	np_init(&h, NP_HOST, "UDLRABXY", SID, SIDLEN, 0);
	uint8_t evil[34] = { 0x01, 0x01 };
	CHECK(np_recv(&h, evil, 34, NULL, 0, rep, &rn) == NP_E_PEER && !rn, "a low-order key gets no answer");

	/* ...and from someone answering in the host's place: the guest drops the
	 * REPLY (no honest host sends that key) and still pairs with the real
	 * host (fuzz_pipe found the guest failing the attempt instead). */
	np_init(&h, NP_HOST, "UDLRABXY", SID, SIDLEN, 0);
	np_init(&g, NP_GUEST, "UDLRABXY", SID, SIDLEN, 0);
	hn = np_start(&g, hs);
	uint8_t evil_reply[50] = { 0x02, 0x01 };
	NP_Pipe before = g;
	rn = 0;
	CHECK(np_recv(&g, evil_reply, 50, NULL, 0, rep, &rn) == NP_E_PEER && !rn &&
	      !memcmp(&before, &g, sizeof(g)), "a REPLY with a low-order key is dropped, guest unchanged");
	np_recv(&h, hs, hn, NULL, 0, rep, &rn);
	uint8_t fin[NP_HANDSHAKE_MAX];
	size_t fn = 0;
	CHECK(np_recv(&g, rep, rn, NULL, 0, fin, &fn) == 0 && g.state == NP_ESTABLISHED,
	      "the real host's REPLY still pairs");
	np_wipe(&h);
	np_wipe(&g);

	/* Generated room numbers and passkeys. */
	int counts[8] = {0}, digit_counts[10] = {0}, malformed = 0;
	for (int i = 0; i < 20000; i++) {
		char pk[NP_PASSKEY_LEN + 1], room[NP_ROOM_LEN + 1];
		if (np_generate_passkey(pk) || np_generate_room(room)) { malformed++; continue; }
		if (strlen(pk) != NP_PASSKEY_LEN || strlen(room) != NP_ROOM_LEN) malformed++;
		for (int j = 0; j < NP_PASSKEY_LEN; j++) {
			const char* s = strchr(NP_PASSKEY_SYMBOLS, pk[j]);
			if (!s || !pk[j]) malformed++; else counts[s - NP_PASSKEY_SYMBOLS]++;
		}
		for (int j = 0; j < NP_ROOM_LEN; j++) {
			if (room[j] < '0' || room[j] > '9') malformed++; else digit_counts[room[j] - '0']++;
		}
	}
	int even = 1;
	for (int i = 0; i < 8; i++) if (counts[i] < 19000 || counts[i] > 21000) even = 0;
	for (int i = 0; i < 10; i++) if (digit_counts[i] < 7400 || digit_counts[i] > 8600) even = 0;
	CHECK(!malformed, "20000 generated passkeys and rooms are well formed");
	CHECK(even, "every symbol and digit comes up about equally often");

	printf(failures ? "FAIL\n" : "PASS\n");
	return failures != 0;
}
