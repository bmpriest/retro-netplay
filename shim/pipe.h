/*
 * pipe - the encrypted datagram pipe under internet play.
 *
 * Two devices that share a short passkey agree a session key with CPace (a
 * password-authenticated key exchange over X25519), then seal every datagram
 * with XChaCha20-Poly1305. Anyone without the passkey - the rendezvous server
 * included - gets one guess per handshake the host answers and learns nothing
 * from watching, so an 8-press passkey is enough; the host stops answering
 * after a few failed attempts. A datagram that fails its tag, repeats, or is
 * too old is dropped here, before any Netplay code parses it.
 *
 * No sockets: the caller moves datagrams. np_recv() takes whatever arrived
 * and says what to send back; np_seal() wraps outgoing data; np_resend()
 * gives the last handshake message for a retransmit timer. The same code
 * then sits under ENet, KCP, or a test.
 *
 * LAN sessions do not use it; see docs/analysis/internet-play.md.
 *
 * Wire format, version 1 (first byte is the type):
 *   HELLO    guest->host  01 ver Yg[32]                  34 bytes
 *   REPLY    host->guest  02 ver Yh[32] confirm_h[16]    50 bytes
 *   CONFIRM  guest->host  03 ver confirm_g[16]           18 bytes
 *   DATA     either       10 counter[8 LE] cipher mac[16] payload + 25
 * DATA's first 9 bytes are authenticated too. A host that misses CONFIRM is
 * confirmed by the guest's first DATA that opens.
 */
#ifndef NETPLAY_PIPE_H
#define NETPLAY_PIPE_H

#include <stddef.h>
#include <stdint.h>

#define NP_OVERHEAD      25   /* type + counter + tag on every DATA */
#define NP_HANDSHAKE_MAX 50   /* largest handshake message */
#define NP_ROOM_LEN      4    /* room number digits */
#define NP_PASSKEY_LEN   8    /* passkey presses */
#define NP_MAX_ATTEMPTS  5    /* host default: answered handshakes per room */
#define NP_SID_MAX       64

/* The passkey alphabet: D-pad and face buttons, three bits a press. */
#define NP_PASSKEY_SYMBOLS "UDLRABXY"

typedef enum { NP_HOST, NP_GUEST } NP_Role;

typedef enum {
	NP_IDLE,         /* guest before np_start */
	NP_WAITING,      /* host: no attempt in progress */
	NP_HELLO_SENT,   /* guest: waiting for REPLY */
	NP_REPLIED,      /* host: answered a HELLO, waiting for CONFIRM or DATA */
	NP_ESTABLISHED,  /* keys agreed; DATA flows */
	NP_FAILED,       /* guest: the host's proof did not match - wrong passkey */
	NP_LOCKED        /* host: attempts used up; this room is finished */
} NP_State;

enum {
	NP_E_SHORT   = -1,  /* too short for its type */
	NP_E_TYPE    = -2,  /* unknown type or version */
	NP_E_AUTH    = -3,  /* tag did not verify: forged, damaged, or not for us */
	NP_E_REPLAY  = -4,  /* counter already seen or older than the window */
	NP_E_STATE   = -5,  /* not expected now (DATA before keys, HELLO to a guest) */
	NP_E_PASSKEY = -6,  /* guest: host's proof failed - passkeys (or rooms) differ */
	NP_E_LOCKED  = -7,  /* host: no attempts left */
	NP_E_SPACE   = -8,  /* output buffer too small */
	NP_E_PEER    = -9   /* peer's key is degenerate (low order) */
};

typedef struct {
	NP_Role  role;
	NP_State state;
	int      attempts, max_attempts;
	uint8_t  gen[32];            /* passkey and sid mapped onto the curve */
	uint8_t  sid[NP_SID_MAX];
	size_t   sid_len;
	uint8_t  secret[32], pub[32], peer[32];
	uint8_t  key_tx[32], key_rx[32], confirm_mine[16], confirm_peer[16];
	uint8_t  fingerprint[4];
	uint64_t tx_counter;         /* last counter sent */
	uint64_t rx_top;             /* highest counter accepted */
	uint64_t rx_window;          /* bit i: rx_top - i accepted */
	uint8_t  last[NP_HANDSHAKE_MAX];
	size_t   last_len;
} NP_Pipe;

/* passkey: NP_PASSKEY_LEN symbols from NP_PASSKEY_SYMBOLS. sid: what both
 * devices already share that names this session (the room number and the
 * host's nonce from the rendezvous). max_attempts: host only; 0 means
 * NP_MAX_ATTEMPTS. Returns 0, or NP_E_TYPE for a malformed passkey or sid. */
int np_init(NP_Pipe* p, NP_Role role, const char* passkey,
            const uint8_t* sid, size_t sid_len, int max_attempts);

/* Guest: the HELLO to send (and resend until a REPLY comes). */
size_t np_start(NP_Pipe* p, uint8_t out[NP_HANDSHAKE_MAX]);

/* Take one received datagram. DATA that opens is written to plain (cap
 * bytes) and its length returned. A handshake message returns 0 and may set
 * *reply_len to a message for the peer (reply must hold NP_HANDSHAKE_MAX).
 * reply and reply_len may be NULL; a reply is then dropped and the peer's
 * retransmit recovers it. Negative: dropped, NP_E_*. Nothing from a dropped
 * datagram changes state, except where it is the passkey's answer:
 *   - a host's CONFIRM that does not verify is a wrong passkey and ends that
 *     attempt (NP_E_AUTH, back to NP_WAITING);
 *   - a HELLO the host answers spends an attempt even if its key proves
 *     degenerate (NP_E_PEER, back to NP_WAITING), and one past the last
 *     attempt locks the room (NP_E_LOCKED, NP_LOCKED);
 *   - a guest's REPLY whose proof fails is a wrong passkey (NP_E_PASSKEY,
 *     NP_FAILED). A REPLY with a degenerate key is only dropped (NP_E_PEER):
 *     no honest host sends one, whatever the passkey.
 * shim/test/fuzz/fuzz_pipe.c holds np_recv to exactly these. */
int np_recv(NP_Pipe* p, const uint8_t* in, size_t n, uint8_t* plain, size_t cap,
            uint8_t* reply, size_t* reply_len);

/* Seal plain for the peer into out; returns n + NP_OVERHEAD, or NP_E_*. */
int np_seal(NP_Pipe* p, const uint8_t* plain, size_t n, uint8_t* out, size_t cap);

/* The last handshake message this side sent, for a retransmit timer; 0 when
 * there is nothing to resend. */
size_t np_resend(const NP_Pipe* p, uint8_t out[NP_HANDSHAKE_MAX]);

/* Two passkey symbols both screens can show once established: they match
 * unless something sits between the devices. */
void np_fingerprint(const NP_Pipe* p, char out[3]);

/* Forget every key; the struct can be np_init'ed again. */
void np_wipe(NP_Pipe* p);

/* What the host shows: generated on the device, never chosen by a player.
 * Return 0, or -1 if the system has no randomness to give. */
int np_generate_room(char out[NP_ROOM_LEN + 1]);
int np_generate_passkey(char out[NP_PASSKEY_LEN + 1]);

/* A name for one room and passkey that does not show the passkey: 16 hex
 * digits. The host keeps its failed-attempt count under it, so the count
 * outlives each pairing and each process (shim/inet.c). */
void np_room_id(const char* room, const char* passkey, char out[17]);

/* Cryptographic randomness (getrandom, else /dev/urandom). 0 or -1. */
int np_random(void* buf, size_t n);

const char* np_strerror(int code);

#endif
