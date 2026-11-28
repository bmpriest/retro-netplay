/* The TURN client's answers: a server's challenge, then signed and unsigned
 * answers to the signed request that follows. Only an answer carrying the
 * login's MESSAGE-INTEGRITY may change anything; the rest are dropped.
 *
 *   cc -I.. turn_test.c ../pipe.c ../vendor/monocypher/monocypher.c -o turn_test
 *
 * The digests are checked against RFC 2202's HMAC-SHA1 and RFC 1321's MD5
 * vectors first, so a sign() and a check that agree with each other are also
 * the right ones. */
#include "../turn.c"

#include <assert.h>
#include <arpa/inet.h>

static int fails;
static void check(int ok, const char* what) {
	printf("  %s %s\n", ok ? "ok  " : "FAIL", what);
	if (!ok) fails = 1;
}

static void hex(const uint8_t* p, size_t n, char* out) {
	for (size_t i = 0; i < n; i++) sprintf(out + 2 * i, "%02x", p[i]);
}

/* A server's answer to the client's pending request. */
static size_t answer(const Turn* t, uint16_t cls, uint8_t* out, Msg* m) {
	begin(m, out, (uint16_t)(t->pending | cls), t->tid);
	return m->n;
}

static size_t with_integrity(Msg* m, const uint8_t key[16]) {
	put16(m->p + 2, (uint16_t)(m->n - 20 + 24));
	uint8_t mac[20];
	hmac_sha1(key, 16, m->p, m->n, mac);
	attr(m, A_INTEGRITY, mac, 20);
	return m->n;
}

static void relayed_attr(Msg* m, const char* ip, uint16_t port) {
	struct sockaddr_in a = { .sin_family = AF_INET, .sin_port = htons(port) };
	inet_pton(AF_INET, ip, &a.sin_addr);
	attr_xaddr(m, A_RELAYED, &a);
}

int main(void) {
	char h[64];
	uint8_t d[20];

	/* RFC 2202 test case 2 and RFC 1321's "abc". */
	hmac_sha1((const uint8_t*)"Jefe", 4, (const uint8_t*)"what do ya want for nothing?", 28, d);
	hex(d, 20, h);
	check(!strcmp(h, "effcdf6ae5eb2fa2d27416d5f184df9c259a7c79"), "HMAC-SHA1 matches RFC 2202 case 2");
	md5((const uint8_t*)"abc", 3, d);
	hex(d, 16, h);
	check(!strcmp(h, "900150983cd24fb0d6963f7d28e17f72"), "MD5 matches RFC 1321 \"abc\"");

	struct sockaddr_in server = { .sin_family = AF_INET, .sin_port = htons(3478) };
	Turn t;
	turn_init(&t, "user", "pass", &server);
	uint8_t req[TURN_MAX], out[TURN_MAX];
	struct sockaddr_in peer;
	const uint8_t* data;
	size_t dl;
	int code = 0;
	Msg m;

	/* An unsigned success before any challenge: no server we use asks for no
	 * login, so it is not one of ours. */
	turn_allocate(&t, req);
	answer(&t, 0x0100, out, &m);
	relayed_attr(&m, "198.51.100.9", 50000);
	check(turn_input(&t, out, m.n, &peer, &data, &dl, &code) == TURN_IGNORE && !t.allocated,
	      "an unsigned success before the challenge is dropped");

	/* The challenge: 401 with realm and nonce, unsigned, as servers send it. */
	answer(&t, 0x0110, out, &m);
	uint8_t e401[] = { 0, 0, 4, 1, 'U', 'n', 'a', 'u', 't', 'h' };
	attr(&m, A_ERROR, e401, sizeof(e401));
	attr(&m, A_REALM, "example.org", 11);
	attr(&m, A_NONCE, "n0nce", 5);
	check(turn_input(&t, out, m.n, &peer, &data, &dl, &code) == TURN_RETRY && t.keyed,
	      "the unsigned 401 challenge is taken: realm and nonce, key derived");
	uint8_t key[16];
	md5((const uint8_t*)"user:example.org:pass", 21, key);
	check(!memcmp(key, t.key, 16), "the key is MD5(user:realm:pass)");

	/* The signed Allocate, as the client sends it, verifies with that key. */
	size_t n = turn_allocate(&t, req);
	size_t at = 0;
	for (size_t off = 20; off + 4 <= n; off += 4 + ((get16(req + off + 2) + 3u) & ~3u))
		if (get16(req + off) == A_INTEGRITY) at = off;
	check(at && turn_integrity_ok(req, at, key, 16), "the client's own signed request checks out");

	/* A success without integrity, then one signed with another key, then
	 * one whose signed bytes were changed: all dropped, nothing taken. */
	answer(&t, 0x0100, out, &m);
	relayed_attr(&m, "203.0.113.66", 40000);
	check(turn_input(&t, out, m.n, &peer, &data, &dl, &code) == TURN_IGNORE && !t.allocated && t.pending,
	      "a success without MESSAGE-INTEGRITY is dropped and the request stays pending");
	uint8_t other[16];
	md5((const uint8_t*)"user:example.org:wrong", 22, other);
	answer(&t, 0x0100, out, &m);
	relayed_attr(&m, "203.0.113.66", 40000);
	with_integrity(&m, other);
	check(turn_input(&t, out, m.n, &peer, &data, &dl, &code) == TURN_IGNORE && !t.allocated,
	      "a success signed with another key is dropped");
	answer(&t, 0x0100, out, &m);
	relayed_attr(&m, "198.51.100.9", 50000);
	size_t sn = with_integrity(&m, key);
	out[24 + 4] ^= 1;   /* inside XOR-RELAYED-ADDRESS */
	check(turn_input(&t, out, sn, &peer, &data, &dl, &code) == TURN_IGNORE && !t.allocated,
	      "a signed success changed after signing is dropped");

	/* An attribute after the integrity is not covered by it: ignored. */
	answer(&t, 0x0100, out, &m);
	with_integrity(&m, key);
	relayed_attr(&m, "203.0.113.66", 40000);
	check(turn_input(&t, out, m.n, &peer, &data, &dl, &code) == TURN_OK && !t.allocated,
	      "a relayed address after the integrity attribute is not taken");

	/* A forged error without integrity does not end the login. */
	turn_allocate(&t, req);
	answer(&t, 0x0110, out, &m);
	uint8_t e486[] = { 0, 0, 4, 86, 'q', 'u', 'o', 't', 'a' };
	attr(&m, A_ERROR, e486, sizeof(e486));
	unsigned before = t.unsigned_answers;
	check(turn_input(&t, out, m.n, &peer, &data, &dl, &code) == TURN_IGNORE && t.pending &&
	      t.unsigned_answers == before + 1 && strcmp(t.reason, "quota"),
	      "an unsigned 486 is dropped, its text not kept");

	/* The real answer, signed: taken. */
	answer(&t, 0x0100, out, &m);
	relayed_attr(&m, "198.51.100.9", 50000);
	with_integrity(&m, key);
	char ip[INET_ADDRSTRLEN];
	inet_ntop(AF_INET, &t.relayed.sin_addr, ip, sizeof(ip));
	TurnResult r = turn_input(&t, out, m.n, &peer, &data, &dl, &code);
	inet_ntop(AF_INET, &t.relayed.sin_addr, ip, sizeof(ip));
	check(r == TURN_OK && t.allocated && !strcmp(ip, "198.51.100.9") && ntohs(t.relayed.sin_port) == 50000,
	      "a signed success is taken: allocated at its relayed address");

	/* A signed error is reported. */
	turn_refresh(&t, 600, req);
	answer(&t, 0x0110, out, &m);
	uint8_t e437[] = { 0, 0, 4, 37, 'g', 'o', 'n', 'e' };
	attr(&m, A_ERROR, e437, sizeof(e437));
	with_integrity(&m, key);
	code = 0;
	check(turn_input(&t, out, m.n, &peer, &data, &dl, &code) == TURN_FAILED && code == 437 &&
	      !strcmp(t.reason, "gone"), "a signed 437 is reported with its text");

	/* Data indications are unsigned in TURN; the pipe checks their contents. */
	Msg di;
	uint8_t tid[12] = { 1 };
	begin(&di, out, M_DATA | 0x0010, tid);
	struct sockaddr_in p = { .sin_family = AF_INET, .sin_port = htons(9) };
	inet_pton(AF_INET, "192.0.2.1", &p.sin_addr);
	attr_xaddr(&di, A_PEER, &p);
	attr(&di, A_DATA, "hi", 2);
	check(turn_input(&t, out, di.n, &peer, &data, &dl, &code) == TURN_DATA && dl == 2 && !memcmp(data, "hi", 2),
	      "a Data indication is delivered as before");

	printf(fails ? "FAIL\n" : "PASS\n");
	return fails;
}
