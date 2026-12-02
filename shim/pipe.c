/*
 * pipe - the encrypted datagram pipe under internet play. See pipe.h.
 *
 * The key exchange follows CPace (draft-irtf-cfrg-cpace): the passkey and the
 * session id are hashed and mapped onto Curve25519 with Elligator 2 to make a
 * generator only holders of the passkey can compute; each side sends an
 * ephemeral multiple of it; the shared point and the transcript give the
 * session key. It uses BLAKE2b where the draft's X25519 suite uses SHA-512
 * and its own domain strings, so it is the draft's construction, not its test
 * vectors - both ends are this file. Explicit key confirmation is added
 * (REPLY carries the host's proof, CONFIRM the guest's) so the host can count
 * failed attempts and the guest can say "wrong passkey" at once.
 *
 * Why a wrong guess is worth exactly one attempt: the generator depends on
 * the passkey, so an attacker's HELLO commits to one guess; the host's proof
 * lets them check that guess and no other, because testing another would need
 * the host's ephemeral secret. Every HELLO the host answers is therefore
 * counted, whether or not a CONFIRM follows.
 */
#include "pipe.h"

#include <errno.h>
#include <fcntl.h>
#include <string.h>
#include <unistd.h>
#include <sys/syscall.h>

#include "vendor/monocypher/monocypher.h"

#define NP_VERSION 1
enum { T_HELLO = 0x01, T_REPLY = 0x02, T_CONFIRM = 0x03, T_DATA = 0x10 };

static const char DS_GEN[] = "Netplay CPace v1 generator";
static const char DS_ISK[] = "Netplay CPace v1 session key";

/* length-prefixed field (every field here is under 256 bytes) */
static void lv(crypto_blake2b_ctx* ctx, const void* data, size_t n) {
	uint8_t len = (uint8_t)n;
	crypto_blake2b_update(ctx, &len, 1);
	crypto_blake2b_update(ctx, data, n);
}

static void derive_label(uint8_t* out, size_t out_len, const uint8_t isk[64], const char* label) {
	crypto_blake2b_keyed(out, out_len, isk, 64, (const uint8_t*)label, strlen(label));
}

int np_random(void* buf, size_t n) {
	uint8_t* b = buf;
#ifdef SYS_getrandom
	while (n) {
		long got = syscall(SYS_getrandom, b, n, 0);
		if (got < 0) {
			if (errno == EINTR) continue;
			break;   /* ENOSYS on an old kernel: fall back */
		}
		b += got;
		n -= (size_t)got;
	}
	if (!n) return 0;
#endif
	int fd = open("/dev/urandom", O_RDONLY | O_CLOEXEC);
	if (fd < 0) return -1;
	while (n) {
		ssize_t got = read(fd, b, n);
		if (got < 0 && errno == EINTR) continue;
		if (got <= 0) { close(fd); return -1; }
		b += got;
		n -= (size_t)got;
	}
	close(fd);
	return 0;
}

void np_room_id(const char* room, const char* passkey, char out[17]) {
	static const char ds[] = "Netplay room attempts";
	uint8_t h[8];
	crypto_blake2b_ctx ctx;
	crypto_blake2b_init(&ctx, sizeof(h));
	lv(&ctx, ds, sizeof(ds) - 1);
	lv(&ctx, room, strlen(room));
	lv(&ctx, passkey, strlen(passkey));
	crypto_blake2b_final(&ctx, h);
	for (int i = 0; i < 8; i++) {
		out[2 * i] = "0123456789abcdef"[h[i] >> 4];
		out[2 * i + 1] = "0123456789abcdef"[h[i] & 15];
	}
	out[16] = '\0';
}

int np_generate_room(char out[NP_ROOM_LEN + 1]) {
	for (int i = 0; i < NP_ROOM_LEN; ) {
		uint8_t r;
		if (np_random(&r, 1)) return -1;
		if (r >= 250) continue;            /* 250 = 25 * 10: no digit favoured */
		out[i++] = (char)('0' + r % 10);
	}
	out[NP_ROOM_LEN] = '\0';
	return 0;
}

int np_generate_passkey(char out[NP_PASSKEY_LEN + 1]) {
	uint8_t r[NP_PASSKEY_LEN];
	if (np_random(r, sizeof(r))) return -1;
	for (int i = 0; i < NP_PASSKEY_LEN; i++)
		out[i] = NP_PASSKEY_SYMBOLS[r[i] & 7];
	out[NP_PASSKEY_LEN] = '\0';
	crypto_wipe(r, sizeof(r));
	return 0;
}

static void forget_attempt(NP_Pipe* p) {
	crypto_wipe(p->secret, sizeof(p->secret));
	crypto_wipe(p->key_tx, sizeof(p->key_tx));
	crypto_wipe(p->key_rx, sizeof(p->key_rx));
	crypto_wipe(p->confirm_mine, sizeof(p->confirm_mine));
	crypto_wipe(p->confirm_peer, sizeof(p->confirm_peer));
	memset(p->pub, 0, sizeof(p->pub));
	memset(p->peer, 0, sizeof(p->peer));
	memset(p->fingerprint, 0, sizeof(p->fingerprint));
	p->tx_counter = p->rx_top = p->rx_window = 0;
	p->last_len = 0;
}

int np_init(NP_Pipe* p, NP_Role role, const char* passkey,
            const uint8_t* sid, size_t sid_len, int max_attempts) {
	memset(p, 0, sizeof(*p));
	if (!passkey || strlen(passkey) != NP_PASSKEY_LEN) return NP_E_TYPE;
	for (int i = 0; i < NP_PASSKEY_LEN; i++)
		if (!strchr(NP_PASSKEY_SYMBOLS, passkey[i]) || !passkey[i]) return NP_E_TYPE;
	if (!sid || !sid_len || sid_len > NP_SID_MAX) return NP_E_TYPE;

	p->role = role;
	p->state = role == NP_HOST ? NP_WAITING : NP_IDLE;
	p->max_attempts = max_attempts > 0 ? max_attempts : NP_MAX_ATTEMPTS;
	memcpy(p->sid, sid, sid_len);
	p->sid_len = sid_len;

	uint8_t hidden[32];
	crypto_blake2b_ctx ctx;
	crypto_blake2b_init(&ctx, sizeof(hidden));
	lv(&ctx, DS_GEN, sizeof(DS_GEN) - 1);
	lv(&ctx, passkey, NP_PASSKEY_LEN);
	lv(&ctx, sid, sid_len);
	crypto_blake2b_final(&ctx, hidden);
	crypto_elligator_map(p->gen, hidden);
	crypto_wipe(hidden, sizeof(hidden));
	return 0;
}

static int new_ephemeral(NP_Pipe* p) {
	if (np_random(p->secret, sizeof(p->secret))) return NP_E_STATE;
	crypto_x25519(p->pub, p->secret, p->gen);   /* clamps: cofactor cleared */
	return 0;
}

/* Shared point -> session key -> per-direction keys and both proofs. */
/* Whether our secret with this peer key gives the all-zero point (a
 * low-order key). Leaves the pipe as it was. */
static int degenerate_peer(const NP_Pipe* p, const uint8_t peer[32]) {
	uint8_t k[32];
	static const uint8_t zero[32];
	crypto_x25519(k, p->secret, peer);
	int bad = !crypto_verify32(k, zero);
	crypto_wipe(k, sizeof(k));
	return bad;
}

static int derive(NP_Pipe* p) {
	uint8_t k[32], isk[64];
	static const uint8_t zero[32];
	crypto_x25519(k, p->secret, p->peer);
	crypto_wipe(p->secret, sizeof(p->secret));   /* one use only */
	if (!crypto_verify32(k, zero)) { crypto_wipe(k, sizeof(k)); return NP_E_PEER; }

	const uint8_t* yg = p->role == NP_GUEST ? p->pub : p->peer;
	const uint8_t* yh = p->role == NP_HOST ? p->pub : p->peer;
	crypto_blake2b_ctx ctx;
	crypto_blake2b_init(&ctx, sizeof(isk));
	lv(&ctx, DS_ISK, sizeof(DS_ISK) - 1);
	lv(&ctx, p->sid, p->sid_len);
	lv(&ctx, k, sizeof(k));
	lv(&ctx, yg, 32);
	lv(&ctx, yh, 32);
	crypto_blake2b_final(&ctx, isk);
	crypto_wipe(k, sizeof(k));

	uint8_t g2h[32], h2g[32], cg[16], ch[16];
	derive_label(g2h, 32, isk, "guest to host");
	derive_label(h2g, 32, isk, "host to guest");
	derive_label(cg, 16, isk, "guest confirms");
	derive_label(ch, 16, isk, "host confirms");
	derive_label(p->fingerprint, sizeof(p->fingerprint), isk, "fingerprint");
	crypto_wipe(isk, sizeof(isk));

	int host = p->role == NP_HOST;
	memcpy(p->key_tx, host ? h2g : g2h, 32);
	memcpy(p->key_rx, host ? g2h : h2g, 32);
	memcpy(p->confirm_mine, host ? ch : cg, 16);
	memcpy(p->confirm_peer, host ? cg : ch, 16);
	crypto_wipe(g2h, 32); crypto_wipe(h2g, 32); crypto_wipe(cg, 16); crypto_wipe(ch, 16);
	p->tx_counter = p->rx_top = p->rx_window = 0;
	return 0;
}

size_t np_start(NP_Pipe* p, uint8_t out[NP_HANDSHAKE_MAX]) {
	if (p->role != NP_GUEST || p->state == NP_ESTABLISHED) return 0;
	forget_attempt(p);
	if (new_ephemeral(p)) return 0;
	p->last[0] = T_HELLO;
	p->last[1] = NP_VERSION;
	memcpy(p->last + 2, p->pub, 32);
	p->last_len = 34;
	p->state = NP_HELLO_SENT;
	memcpy(out, p->last, p->last_len);
	return p->last_len;
}

size_t np_resend(const NP_Pipe* p, uint8_t out[NP_HANDSHAKE_MAX]) {
	if (!p->last_len) return 0;
	memcpy(out, p->last, p->last_len);
	return p->last_len;
}

static void put_counter(uint8_t* b, uint64_t c) {
	for (int i = 0; i < 8; i++) b[i] = (uint8_t)(c >> (8 * i));
}

static uint64_t get_counter(const uint8_t* b) {
	uint64_t c = 0;
	for (int i = 0; i < 8; i++) c |= (uint64_t)b[i] << (8 * i);
	return c;
}

int np_seal(NP_Pipe* p, const uint8_t* plain, size_t n, uint8_t* out, size_t cap) {
	if (p->state != NP_ESTABLISHED) return NP_E_STATE;
	if (cap < n + NP_OVERHEAD || n > (size_t)0x7fffffff - NP_OVERHEAD) return NP_E_SPACE;
	uint64_t c = ++p->tx_counter;
	uint8_t nonce[24] = {0};
	put_counter(nonce, c);
	out[0] = T_DATA;
	put_counter(out + 1, c);
	crypto_aead_lock(out + 9, out + 9 + n, p->key_tx, nonce, out, 9, plain, n);
	return (int)(n + NP_OVERHEAD);
}

/* Replay window: the newest counter and the 63 before it. */
static int replay_check(const NP_Pipe* p, uint64_t c) {
	if (!c) return NP_E_REPLAY;
	if (c > p->rx_top) return 0;
	uint64_t d = p->rx_top - c;
	if (d >= 64 || (p->rx_window >> d) & 1) return NP_E_REPLAY;
	return 0;
}

static void replay_mark(NP_Pipe* p, uint64_t c) {
	if (c > p->rx_top) {
		uint64_t shift = c - p->rx_top;
		p->rx_window = shift >= 64 ? 0 : p->rx_window << shift;
		p->rx_window |= 1;
		p->rx_top = c;
	} else {
		p->rx_window |= (uint64_t)1 << (p->rx_top - c);
	}
}

static int open_data(NP_Pipe* p, const uint8_t* in, size_t n, uint8_t* plain, size_t cap) {
	if (n < NP_OVERHEAD) return NP_E_SHORT;
	size_t len = n - NP_OVERHEAD;
	uint64_t c = get_counter(in + 1);
	int r = replay_check(p, c);
	if (r) return r;
	if (cap < len) return NP_E_SPACE;
	uint8_t nonce[24] = {0};
	put_counter(nonce, c);
	if (crypto_aead_unlock(plain, in + 9 + len, p->key_rx, nonce, in, 9, in + 9, len))
		return NP_E_AUTH;
	replay_mark(p, c);
	return (int)len;
}

static int host_hello(NP_Pipe* p, const uint8_t* in, uint8_t* reply, size_t* reply_len) {
	const uint8_t* yg = in + 2;
	if (p->state == NP_ESTABLISHED) return NP_E_STATE;
	if (p->state == NP_REPLIED && !crypto_verify32(yg, p->peer)) {
		/* The guest's retransmit: the same answer, not another attempt. */
		memcpy(reply, p->last, p->last_len);
		*reply_len = p->last_len;
		return 0;
	}
	if (p->state == NP_LOCKED) return NP_E_LOCKED;
	if (p->attempts >= p->max_attempts) {
		forget_attempt(p);
		p->state = NP_LOCKED;
		return NP_E_LOCKED;
	}
	forget_attempt(p);
	p->attempts++;   /* answering is what spends a guess, CONFIRM or not */
	memcpy(p->peer, yg, 32);
	int r = new_ephemeral(p);
	if (!r) r = derive(p);
	if (r) { forget_attempt(p); p->state = NP_WAITING; return r; }
	p->last[0] = T_REPLY;
	p->last[1] = NP_VERSION;
	memcpy(p->last + 2, p->pub, 32);
	memcpy(p->last + 34, p->confirm_mine, 16);
	p->last_len = 50;
	p->state = NP_REPLIED;
	memcpy(reply, p->last, p->last_len);
	*reply_len = p->last_len;
	return 0;
}

static int guest_reply(NP_Pipe* p, const uint8_t* in, uint8_t* reply, size_t* reply_len) {
	const uint8_t* yh = in + 2;
	if (p->state == NP_ESTABLISHED) {
		/* Our CONFIRM was lost and the host answered our HELLO again. */
		if (crypto_verify32(yh, p->peer)) return NP_E_STATE;
		memcpy(reply, p->last, p->last_len);
		*reply_len = p->last_len;
		return 0;
	}
	if (p->state != NP_HELLO_SENT) return NP_E_STATE;
	/* A degenerate key cannot come from an honest host, wrong passkey or not:
	 * drop it like any other bad datagram and keep waiting for the real
	 * REPLY, rather than failing the attempt (derive() spends the secret). */
	if (degenerate_peer(p, yh)) return NP_E_PEER;
	memcpy(p->peer, yh, 32);
	int r = derive(p);
	if (!r && crypto_verify16(in + 34, p->confirm_peer)) r = NP_E_PASSKEY;
	if (r) {
		forget_attempt(p);
		p->state = NP_FAILED;
		return r;
	}
	p->last[0] = T_CONFIRM;
	p->last[1] = NP_VERSION;
	memcpy(p->last + 2, p->confirm_mine, 16);
	p->last_len = 18;
	p->state = NP_ESTABLISHED;
	memcpy(reply, p->last, p->last_len);
	*reply_len = p->last_len;
	return 0;
}

int np_recv(NP_Pipe* p, const uint8_t* in, size_t n, uint8_t* plain, size_t cap,
            uint8_t* reply, size_t* reply_len) {
	/* A caller with nowhere to send a reply passes NULL: any reply is then
	 * dropped, and the peer's retransmit timer recovers. A guest that is
	 * already paired answers a repeated REPLY, so this happens - a late
	 * HELLO retransmit on a 165 ms link crashed relcheck's guest when the
	 * reply went to NULL (2026-11-17). */
	size_t dummy;
	uint8_t scratch[NP_HANDSHAKE_MAX];
	if (!reply || !reply_len) { reply = scratch; reply_len = &dummy; }
	*reply_len = 0;
	if (n < 1) return NP_E_SHORT;
	switch (in[0]) {
	case T_DATA:
		if (p->state == NP_ESTABLISHED) return open_data(p, in, n, plain, cap);
		if (p->state == NP_REPLIED) {
			/* The guest's CONFIRM was lost; DATA under the guest's key
			 * proves the same thing. */
			int r = open_data(p, in, n, plain, cap);
			if (r >= 0) { p->state = NP_ESTABLISHED; p->last_len = 0; }
			return r;
		}
		return NP_E_STATE;
	case T_HELLO:
		if (n != 34) return NP_E_SHORT;
		if (in[1] != NP_VERSION) return NP_E_TYPE;
		if (p->role != NP_HOST) return NP_E_STATE;
		return host_hello(p, in, reply, reply_len);
	case T_REPLY:
		if (n != 50) return NP_E_SHORT;
		if (in[1] != NP_VERSION) return NP_E_TYPE;
		if (p->role != NP_GUEST) return NP_E_STATE;
		return guest_reply(p, in, reply, reply_len);
	case T_CONFIRM:
		if (n != 18) return NP_E_SHORT;
		if (in[1] != NP_VERSION) return NP_E_TYPE;
		if (p->role != NP_HOST) return NP_E_STATE;
		if (p->state == NP_ESTABLISHED) return 0;   /* a duplicate */
		if (p->state != NP_REPLIED) return NP_E_STATE;
		if (crypto_verify16(in + 2, p->confirm_peer)) {
			/* Wrong passkey: the attempt was counted when we answered. */
			forget_attempt(p);
			p->state = NP_WAITING;
			return NP_E_AUTH;
		}
		p->state = NP_ESTABLISHED;
		p->last_len = 0;
		return 0;
	default:
		return NP_E_TYPE;
	}
}

void np_fingerprint(const NP_Pipe* p, char out[3]) {
	if (p->state != NP_ESTABLISHED) { out[0] = out[1] = '?'; out[2] = '\0'; return; }
	out[0] = NP_PASSKEY_SYMBOLS[p->fingerprint[0] & 7];
	out[1] = NP_PASSKEY_SYMBOLS[p->fingerprint[1] & 7];
	out[2] = '\0';
}

void np_wipe(NP_Pipe* p) {
	crypto_wipe(p, sizeof(*p));
}

const char* np_strerror(int code) {
	switch (code) {
	case NP_E_SHORT:   return "datagram too short";
	case NP_E_TYPE:    return "unknown type or version";
	case NP_E_AUTH:    return "failed authentication";
	case NP_E_REPLAY:  return "replayed or too old";
	case NP_E_STATE:   return "not expected now";
	case NP_E_PASSKEY: return "passkey does not match the host's";
	case NP_E_LOCKED:  return "room locked after too many attempts";
	case NP_E_SPACE:   return "buffer too small";
	case NP_E_PEER:    return "peer key is degenerate";
	default:           return code >= 0 ? "ok" : "unknown error";
	}
}
