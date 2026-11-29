/*
 * turn - the few TURN (RFC 5766) messages a Netplay host needs to give a
 * guest it cannot reach directly a relayed address to send to. Builds and
 * parses messages only; inet.c owns the socket. Answers to signed requests
 * are checked for the same MESSAGE-INTEGRITY and dropped without it.
 *
 * The host allocates a relay address on its game socket, lets the guest's
 * addresses in (CreatePermission), and from then on the guest sends plain UDP
 * to the relay address while the host receives Data indications and answers
 * with Send indications. The guest needs no TURN at all. Long-term
 * credentials (MESSAGE-INTEGRITY, HMAC-SHA1 keyed by MD5 of
 * user:realm:password); a 401 or 438 answer supplies the realm and nonce and
 * the request is simply sent again.
 */
#ifndef NETPLAY_TURN_H
#define NETPLAY_TURN_H

#include <netinet/in.h>
#include <stdbool.h>
#include <stddef.h>
#include <stdint.h>

#define TURN_MAX 1600   /* largest message built here: a Send indication of an MTU */

typedef struct {
	char user[128], pass[128];
	char realm[128], nonce[256];
	uint8_t key[16];
	bool keyed;                  /* realm known, key derived */
	struct sockaddr_in server;
	struct sockaddr_in relayed;  /* valid once allocated */
	bool allocated;
	uint8_t tid[12];             /* the outstanding request */
	uint16_t pending;            /* its method, 0 none */
	char reason[96];             /* the last error answer, for the log */
	unsigned unsigned_answers;   /* answers dropped for a missing or wrong MESSAGE-INTEGRITY */
} Turn;

void turn_init(Turn* t, const char* user, const char* pass, const struct sockaddr_in* server);

/* Requests; each returns the message length and remembers it as pending. */
size_t turn_allocate(Turn* t, uint8_t* out);
size_t turn_refresh(Turn* t, uint32_t lifetime, uint8_t* out);
size_t turn_permit(Turn* t, const struct sockaddr_in* peers, int n, uint8_t* out);

/* An indication carrying data to `peer` through the relay. */
size_t turn_send(const Turn* t, const struct sockaddr_in* peer, const void* data, size_t len, uint8_t* out);

typedef enum {
	TURN_IGNORE = 0,   /* not ours, or a stale answer */
	TURN_DATA,         /* a Data indication: *peer sent *data */
	TURN_OK,           /* the pending request succeeded (Allocate fills t->relayed) */
	TURN_RETRY,        /* 401/438: realm/nonce taken; send the request again */
	TURN_FAILED,       /* any other error; *code holds it */
} TurnResult;

/* Anything that arrived from the TURN server. For TURN_DATA, *data points
 * into pkt. */
TurnResult turn_input(Turn* t, const uint8_t* pkt, size_t len, struct sockaddr_in* peer,
                      const uint8_t** data, size_t* data_len, int* code);

/* A STUN Binding success for transaction `tid`: its XOR-MAPPED-ADDRESS. */
bool stun_mapped(const uint8_t* b, size_t n, const uint8_t tid[12], struct sockaddr_in* mapped);

/* For tests: the MESSAGE-INTEGRITY attribute at `off` matches `key`. */
bool turn_integrity_ok(const uint8_t* pkt, size_t off, const uint8_t* key, size_t klen);

#endif
