/*
 * turn - see turn.h. MD5 and SHA-1 are here because TURN's long-term
 * credentials need them and nothing else in the shim does; they protect only
 * the relay login, never the game (the pipe does that).
 */
#include "turn.h"
#include "pipe.h"   /* np_random */

#include <stdio.h>
#include <string.h>

/* ---- MD5 (RFC 1321) ---------------------------------------------------- */

static uint32_t rol(uint32_t x, int c) { return (x << c) | (x >> (32 - c)); }

static void md5(const uint8_t* msg, size_t len, uint8_t out[16]) {
	static const uint32_t K[64] = {
		0xd76aa478, 0xe8c7b756, 0x242070db, 0xc1bdceee, 0xf57c0faf, 0x4787c62a, 0xa8304613, 0xfd469501,
		0x698098d8, 0x8b44f7af, 0xffff5bb1, 0x895cd7be, 0x6b901122, 0xfd987193, 0xa679438e, 0x49b40821,
		0xf61e2562, 0xc040b340, 0x265e5a51, 0xe9b6c7aa, 0xd62f105d, 0x02441453, 0xd8a1e681, 0xe7d3fbc8,
		0x21e1cde6, 0xc33707d6, 0xf4d50d87, 0x455a14ed, 0xa9e3e905, 0xfcefa3f8, 0x676f02d9, 0x8d2a4c8a,
		0xfffa3942, 0x8771f681, 0x6d9d6122, 0xfde5380c, 0xa4beea44, 0x4bdecfa9, 0xf6bb4b60, 0xbebfbc70,
		0x289b7ec6, 0xeaa127fa, 0xd4ef3085, 0x04881d05, 0xd9d4d039, 0xe6db99e5, 0x1fa27cf8, 0xc4ac5665,
		0xf4292244, 0x432aff97, 0xab9423a7, 0xfc93a039, 0x655b59c3, 0x8f0ccc92, 0xffeff47d, 0x85845dd1,
		0x6fa87e4f, 0xfe2ce6e0, 0xa3014314, 0x4e0811a1, 0xf7537e82, 0xbd3af235, 0x2ad7d2bb, 0xeb86d391 };
	static const int R[64] = { 7,12,17,22,7,12,17,22,7,12,17,22,7,12,17,22, 5,9,14,20,5,9,14,20,5,9,14,20,5,9,14,20,
	                           4,11,16,23,4,11,16,23,4,11,16,23,4,11,16,23, 6,10,15,21,6,10,15,21,6,10,15,21,6,10,15,21 };
	uint32_t h[4] = { 0x67452301, 0xefcdab89, 0x98badcfe, 0x10325476 };
	size_t total = ((len + 8) / 64 + 1) * 64;
	uint8_t block[64];
	for (size_t off = 0; off < total; off += 64) {
		for (size_t i = 0; i < 64; i++) {
			size_t p = off + i;
			block[i] = p < len ? msg[p] : p == len ? 0x80 : 0;
		}
		if (off + 64 == total) {
			uint64_t bits = (uint64_t)len * 8;
			for (int i = 0; i < 8; i++) block[56 + i] = (uint8_t)(bits >> (8 * i));
		}
		uint32_t w[16];
		for (int i = 0; i < 16; i++)
			w[i] = (uint32_t)block[4 * i] | (uint32_t)block[4 * i + 1] << 8 | (uint32_t)block[4 * i + 2] << 16 | (uint32_t)block[4 * i + 3] << 24;
		uint32_t a = h[0], b = h[1], c = h[2], d = h[3];
		for (int i = 0; i < 64; i++) {
			uint32_t f;
			int g;
			if (i < 16) { f = (b & c) | (~b & d); g = i; }
			else if (i < 32) { f = (d & b) | (~d & c); g = (5 * i + 1) % 16; }
			else if (i < 48) { f = b ^ c ^ d; g = (3 * i + 5) % 16; }
			else { f = c ^ (b | ~d); g = (7 * i) % 16; }
			uint32_t tmp = d;
			d = c;
			c = b;
			b = b + rol(a + f + K[i] + w[g], R[i]);
			a = tmp;
		}
		h[0] += a; h[1] += b; h[2] += c; h[3] += d;
	}
	for (int i = 0; i < 4; i++)
		for (int j = 0; j < 4; j++) out[4 * i + j] = (uint8_t)(h[i] >> (8 * j));
}

/* ---- SHA-1 and HMAC-SHA1 ----------------------------------------------- */

typedef struct { uint32_t h[5]; uint8_t buf[64]; size_t n; uint64_t total; } Sha1;

static void sha1_block(Sha1* s, const uint8_t* p) {
	uint32_t w[80];
	for (int i = 0; i < 16; i++)
		w[i] = (uint32_t)p[4 * i] << 24 | (uint32_t)p[4 * i + 1] << 16 | (uint32_t)p[4 * i + 2] << 8 | p[4 * i + 3];
	for (int i = 16; i < 80; i++) w[i] = rol(w[i - 3] ^ w[i - 8] ^ w[i - 14] ^ w[i - 16], 1);
	uint32_t a = s->h[0], b = s->h[1], c = s->h[2], d = s->h[3], e = s->h[4];
	for (int i = 0; i < 80; i++) {
		uint32_t f, k;
		if (i < 20) { f = (b & c) | (~b & d); k = 0x5A827999; }
		else if (i < 40) { f = b ^ c ^ d; k = 0x6ED9EBA1; }
		else if (i < 60) { f = (b & c) | (b & d) | (c & d); k = 0x8F1BBCDC; }
		else { f = b ^ c ^ d; k = 0xCA62C1D6; }
		uint32_t t = rol(a, 5) + f + e + k + w[i];
		e = d; d = c; c = rol(b, 30); b = a; a = t;
	}
	s->h[0] += a; s->h[1] += b; s->h[2] += c; s->h[3] += d; s->h[4] += e;
}

static void sha1_init(Sha1* s) {
	static const uint32_t init[5] = { 0x67452301, 0xEFCDAB89, 0x98BADCFE, 0x10325476, 0xC3D2E1F0 };
	memcpy(s->h, init, sizeof(init));
	s->n = 0;
	s->total = 0;
}

static void sha1_update(Sha1* s, const uint8_t* p, size_t len) {
	s->total += len;
	while (len--) {
		s->buf[s->n++] = *p++;
		if (s->n == 64) { sha1_block(s, s->buf); s->n = 0; }
	}
}

static void sha1_final(Sha1* s, uint8_t out[20]) {
	uint64_t bits = s->total * 8;
	uint8_t pad = 0x80, zero = 0;
	sha1_update(s, &pad, 1);
	while (s->n != 56) sha1_update(s, &zero, 1);
	uint8_t len[8];
	for (int i = 0; i < 8; i++) len[i] = (uint8_t)(bits >> (56 - 8 * i));
	sha1_update(s, len, 8);
	for (int i = 0; i < 5; i++)
		for (int j = 0; j < 4; j++) out[4 * i + j] = (uint8_t)(s->h[i] >> (24 - 8 * j));
}

static void hmac_sha1(const uint8_t* key, size_t klen, const uint8_t* msg, size_t len, uint8_t out[20]) {
	uint8_t k[64] = { 0 }, pad[64], inner[20];
	if (klen > 64) { Sha1 s; sha1_init(&s); sha1_update(&s, key, klen); sha1_final(&s, k); }
	else memcpy(k, key, klen);
	Sha1 s;
	for (int i = 0; i < 64; i++) pad[i] = k[i] ^ 0x36;
	sha1_init(&s); sha1_update(&s, pad, 64); sha1_update(&s, msg, len); sha1_final(&s, inner);
	for (int i = 0; i < 64; i++) pad[i] = k[i] ^ 0x5c;
	sha1_init(&s); sha1_update(&s, pad, 64); sha1_update(&s, inner, 20); sha1_final(&s, out);
}

/* ---- STUN/TURN messages ------------------------------------------------- */

#define MAGIC 0x2112A442u
enum {
	M_ALLOCATE = 0x003, M_REFRESH = 0x004, M_SEND = 0x006, M_DATA = 0x007, M_PERMISSION = 0x008,
	A_USERNAME = 0x0006, A_INTEGRITY = 0x0008, A_ERROR = 0x0009, A_LIFETIME = 0x000D,
	A_PEER = 0x0012, A_DATA = 0x0013, A_REALM = 0x0014, A_NONCE = 0x0015, A_RELAYED = 0x0016,
	A_TRANSPORT = 0x0019, A_FINGERPRINT = 0x8028,
};

typedef struct { uint8_t* p; size_t n; } Msg;

static void put16(uint8_t* p, uint16_t v) { p[0] = (uint8_t)(v >> 8); p[1] = (uint8_t)v; }
static uint16_t get16(const uint8_t* p) { return (uint16_t)(p[0] << 8 | p[1]); }

static void begin(Msg* m, uint8_t* out, uint16_t type, const uint8_t tid[12]) {
	m->p = out;
	put16(out, type);
	put16(out + 2, 0);
	out[4] = 0x21; out[5] = 0x12; out[6] = 0xA4; out[7] = 0x42;
	memcpy(out + 8, tid, 12);
	m->n = 20;
}

static void attr(Msg* m, uint16_t type, const void* v, size_t len) {
	put16(m->p + m->n, type);
	put16(m->p + m->n + 2, (uint16_t)len);
	memcpy(m->p + m->n + 4, v, len);
	size_t padded = (len + 3) & ~(size_t)3;
	memset(m->p + m->n + 4 + len, 0, padded - len);
	m->n += 4 + padded;
	put16(m->p + 2, (uint16_t)(m->n - 20));
}

static void attr_xaddr(Msg* m, uint16_t type, const struct sockaddr_in* a) {
	uint8_t v[8] = { 0, 1 };
	uint16_t port = ntohs(a->sin_port) ^ (MAGIC >> 16);
	uint32_t ip = ntohl(a->sin_addr.s_addr) ^ MAGIC;
	put16(v + 2, port);
	v[4] = (uint8_t)(ip >> 24); v[5] = (uint8_t)(ip >> 16); v[6] = (uint8_t)(ip >> 8); v[7] = (uint8_t)ip;
	attr(m, type, v, 8);
}

/* USERNAME, REALM, NONCE and MESSAGE-INTEGRITY, once the server has said
 * which realm and nonce it wants. */
static void sign(const Turn* t, Msg* m) {
	if (!t->keyed) return;
	attr(m, A_USERNAME, t->user, strlen(t->user));
	attr(m, A_REALM, t->realm, strlen(t->realm));
	attr(m, A_NONCE, t->nonce, strlen(t->nonce));
	put16(m->p + 2, (uint16_t)(m->n - 20 + 24));   /* the length counts the integrity attribute */
	uint8_t mac[20];
	hmac_sha1(t->key, 16, m->p, m->n, mac);
	attr(m, A_INTEGRITY, mac, 20);
}

static size_t request(Turn* t, uint16_t method, Msg* m) {
	sign(t, m);
	t->pending = method;
	return m->n;
}

void turn_init(Turn* t, const char* user, const char* pass, const struct sockaddr_in* server) {
	memset(t, 0, sizeof(*t));
	strncpy(t->user, user, sizeof(t->user) - 1);
	strncpy(t->pass, pass, sizeof(t->pass) - 1);
	t->server = *server;
}

size_t turn_allocate(Turn* t, uint8_t* out) {
	Msg m;
	np_random(t->tid, 12);
	begin(&m, out, M_ALLOCATE, t->tid);
	uint8_t udp[4] = { 17, 0, 0, 0 };
	attr(&m, A_TRANSPORT, udp, 4);
	return request(t, M_ALLOCATE, &m);
}

size_t turn_refresh(Turn* t, uint32_t lifetime, uint8_t* out) {
	Msg m;
	np_random(t->tid, 12);
	begin(&m, out, M_REFRESH, t->tid);
	uint8_t v[4] = { (uint8_t)(lifetime >> 24), (uint8_t)(lifetime >> 16), (uint8_t)(lifetime >> 8), (uint8_t)lifetime };
	attr(&m, A_LIFETIME, v, 4);
	return request(t, M_REFRESH, &m);
}

size_t turn_permit(Turn* t, const struct sockaddr_in* peers, int n, uint8_t* out) {
	Msg m;
	np_random(t->tid, 12);
	begin(&m, out, M_PERMISSION, t->tid);
	for (int i = 0; i < n && i < 8; i++) attr_xaddr(&m, A_PEER, &peers[i]);
	return request(t, M_PERMISSION, &m);
}

size_t turn_send(const Turn* t, const struct sockaddr_in* peer, const void* data, size_t len, uint8_t* out) {
	if (len > TURN_MAX - 48) return 0;
	Msg m;
	/* Send Indications have no response (RFC 5766 §10.1), so a monotonic counter
	 * salted with the allocation's TID avoids a per-packet getrandom/urandom
	 * syscall on the 60-120 Hz relay hot path. */
	static uint32_t seq;
	uint32_t s = __sync_add_and_fetch(&seq, 1);
	uint8_t tid[12];
	memcpy(tid, t->tid, 8);
	memcpy(tid + 8, &s, 4);
	begin(&m, out, M_SEND | 0x0010, tid);   /* indication class */
	attr_xaddr(&m, A_PEER, peer);
	attr(&m, A_DATA, data, len);
	return m.n;
}

/* MESSAGE-INTEGRITY at `off` (its attribute header) is right for this key:
 * HMAC-SHA1 over the message up to that attribute, with the header's length
 * counting through it (RFC 5389 15.4), compared in constant time. */
bool turn_integrity_ok(const uint8_t* pkt, size_t off, const uint8_t* key, size_t klen) {
	if (off < 20 || get16(pkt + off) != A_INTEGRITY || get16(pkt + off + 2) != 20) return false;
	uint8_t copy[TURN_MAX];
	if (off > sizeof(copy)) return false;
	memcpy(copy, pkt, off);
	put16(copy + 2, (uint16_t)(off - 20 + 24));
	uint8_t mac[20];
	hmac_sha1(key, klen, copy, off, mac);
	uint8_t diff = 0;
	for (int i = 0; i < 20; i++) diff |= (uint8_t)(mac[i] ^ pkt[off + 4 + i]);
	return diff == 0;
}

static bool read_xaddr(const uint8_t* v, size_t len, struct sockaddr_in* a) {
	if (len < 8 || v[1] != 1) return false;
	memset(a, 0, sizeof(*a));
	a->sin_family = AF_INET;
	a->sin_port = htons(get16(v + 2) ^ (uint16_t)(MAGIC >> 16));
	uint32_t ip = ((uint32_t)v[4] << 24 | (uint32_t)v[5] << 16 | (uint32_t)v[6] << 8 | v[7]) ^ MAGIC;
	a->sin_addr.s_addr = htonl(ip);
	return true;
}

/* A STUN Binding success answering the request with this transaction ID,
 * and its XOR-MAPPED-ADDRESS (IPv4). Anyone can send one, so it is read with
 * every length checked against the datagram. */
bool stun_mapped(const uint8_t* b, size_t n, const uint8_t tid[12], struct sockaddr_in* mapped) {
	if (n < 20 || b[0] != 0x01 || b[1] != 0x01 || get16(b + 4) != (MAGIC >> 16) ||
	    get16(b + 6) != (MAGIC & 0xFFFF) || memcmp(b + 8, tid, 12))
		return false;
	size_t end = 20 + (size_t)get16(b + 2);
	if (end > n) end = n;
	for (size_t off = 20; off + 4 <= end;) {
		uint16_t type = get16(b + off), alen = get16(b + off + 2);
		if (off + 4 + alen > end) break;
		if (type == 0x0020 && read_xaddr(b + off + 4, alen, mapped)) return true;
		off += 4 + ((alen + 3u) & ~3u);
	}
	return false;
}

TurnResult turn_input(Turn* t, const uint8_t* pkt, size_t len, struct sockaddr_in* peer,
                      const uint8_t** data, size_t* data_len, int* code) {
	if (len < 20 || (pkt[0] & 0xC0) || get16(pkt + 4) != (MAGIC >> 16) || get16(pkt + 6) != (MAGIC & 0xFFFF))
		return TURN_IGNORE;
	size_t body = get16(pkt + 2);
	if (20 + body > len) return TURN_IGNORE;
	uint16_t type = get16(pkt);
	uint16_t method = type & 0x3EEF, cls = type & 0x0110;
	bool have_peer = false, have_data = false, have_relayed = false;
	struct sockaddr_in relayed;
	int err = 0;
	char realm[128] = "", nonce[256] = "", reason[sizeof(t->reason)] = "";
	size_t integrity = 0;   /* offset of MESSAGE-INTEGRITY, 0 with none */
	for (size_t off = 20; off + 4 <= 20 + body;) {
		uint16_t at = get16(pkt + off), al = get16(pkt + off + 2);
		const uint8_t* v = pkt + off + 4;
		if (off + 4 + al > 20 + body) break;
		/* Nothing after the integrity attribute is covered by it, so
		 * nothing after it counts (FINGERPRINT, which may follow, is not
		 * needed here). */
		if (integrity) break;
		if (at == A_INTEGRITY) { integrity = off; off += 4 + ((al + 3u) & ~3u); continue; }
		if (at == A_PEER) have_peer = read_xaddr(v, al, peer);
		else if (at == A_DATA) { *data = v; *data_len = al; have_data = true; }
		else if (at == A_RELAYED) have_relayed = read_xaddr(v, al, &relayed);
		else if (at == A_ERROR && al >= 4) {
			err = (v[2] & 7) * 100 + v[3];
			size_t avail = (size_t)al - 4, rl = avail < sizeof(reason) - 1 ? avail : sizeof(reason) - 1;
			memcpy(reason, v + 4, rl);
			reason[rl] = '\0';
		}
		else if (at == A_REALM && al < sizeof(realm)) { memcpy(realm, v, al); realm[al] = '\0'; }
		else if (at == A_NONCE && al < sizeof(nonce)) { memcpy(nonce, v, al); nonce[al] = '\0'; }
		off += 4 + ((al + 3u) & ~3u);
	}
	/* Data indications carry no integrity in TURN; what they carry is the
	 * pipe's, sealed and checked there. */
	if (method == M_DATA && cls == 0x0010) return have_peer && have_data ? TURN_DATA : TURN_IGNORE;
	if (!t->pending || method != t->pending || memcmp(pkt + 8, t->tid, 12)) return TURN_IGNORE;
	/* Every answer to a signed request must be signed with the same key,
	 * except the 401 and 438 challenges that hand out a realm or nonce (the
	 * server cannot sign those with a key it has just refused). An answer
	 * that is not - forged, or meant for another login - is dropped, as if
	 * it never came (RFC 5389 10.2.3). Before the first challenge nothing is
	 * signed, and a server that asks for no login is not one we use, so a
	 * success then is dropped too. */
	bool challenge = cls == 0x0110 && (err == 401 || err == 438) && nonce[0];
	if (!challenge) {
		if (!t->keyed || !integrity || !turn_integrity_ok(pkt, integrity, t->key, 16)) {
			t->unsigned_answers++;
			return TURN_IGNORE;
		}
	}
	if (cls == 0x0110) snprintf(t->reason, sizeof(t->reason), "%s", reason);
	if (cls == 0x0100) {   /* success */
		if (method == M_ALLOCATE) {
			t->allocated = have_relayed;
			if (have_relayed) t->relayed = relayed;
		}
		t->pending = 0;
		return TURN_OK;
	}
	if (cls == 0x0110) {   /* error */
		if ((err == 401 || err == 438) && nonce[0]) {
			if (realm[0]) snprintf(t->realm, sizeof(t->realm), "%s", realm);
			snprintf(t->nonce, sizeof(t->nonce), "%s", nonce);
			char up[512];
			int n = snprintf(up, sizeof(up), "%s:%s:%s", t->user, t->realm, t->pass);
			md5((const uint8_t*)up, (size_t)n, t->key);
			bool first = !t->keyed;
			t->keyed = true;
			/* A second 401 with a key already in use is a wrong login. */
			if (err == 401 && !first) { t->pending = 0; *code = 401; return TURN_FAILED; }
			t->pending = 0;
			return TURN_RETRY;
		}
		t->pending = 0;
		*code = err ? err : -(int)type;   /* no ERROR-CODE: say what the answer was */
		return TURN_FAILED;
	}
	return TURN_IGNORE;
}
