/*
 * netlink - the two-player hybrid transport under the shim's netpacket
 * interface.
 *
 * The frontend knows nothing about any of this. The core asks for a netpacket
 * interface, the shim answers, and this is what sits underneath: host listens,
 * client connects, reliable traffic is framed over TCP, and the expiring
 * traffic (per-frame inputs, periodic hashes) crosses on UDP with preemptive
 * redundancy - each datagram carries the newest three entries, so one loss
 * is covered by the next datagram with no retransmit. Reliable, ordered,
 * exactly-once traffic (state, link-cable data, pause/resume, the greeting)
 * stays on TCP, whose flow control is also the link's backpressure.
 *
 * Receiving happens on its own thread, which is what lets a link survive the
 * frontend blocking - a menu, a sleep, a long save. That is the reason the
 * patched minarch needed hooks in Menu_loop and the sleep path; here it costs
 * nothing.
 */

#ifndef NETLINK_H
#define NETLINK_H

#include <stdbool.h>
#include <stddef.h>
#include <stdint.h>

#define NETLINK_DEFAULT_PORT 55437
#define NETLINK_MAX_PACKET   2048
/* A core's link packet (CMD_DATA) when both sides have NPF_BIG_PACKETS:
 * gpSP Plus's dual cable sends 16 KB chunks plus a header. The frame size
 * field is 16 bits, so this can grow to 65535. */
#define NETLINK_MAX_DATA     20480
#define NETLINK_MAX_PLAYERS  4
#define NETLINK_MAX_PEERS    (NETLINK_MAX_PLAYERS - 1)

/* Upper bound on a peer-declared state size. Generous - picodrive's is 678KB -
 * but finite, so a malformed or hostile header cannot ask for a 4GB malloc. */
#define NETLINK_MAX_STATE    (64u * 1024u * 1024u)

typedef enum {
	NETLINK_ROLE_NONE = 0,
	NETLINK_ROLE_HOST,
	NETLINK_ROLE_CLIENT,
} NetLinkRole;

/* Read a session description. Returns false when no session is configured,
 * which is the normal passthrough case and not an error.
 *
 * Format is one key=value per line:
 *   role=host|client
 *   port=55437        (optional)
 *   peer=192.168.1.42 (clients only)
 */
bool NetLink_configure(const char* session_path);

bool NetLink_isConfigured(void);
NetLinkRole NetLink_getRole(void);

/* Bring the link up. Non-blocking: connecting happens on the worker thread, so
 * the first frames run before a peer is present. */
bool NetLink_start(void);
void NetLink_stop(void);

bool NetLink_isConnected(void);

/* Multi-peer session roster helpers. Default max_players is 2 so 2-player
 * sessions keep identical semantics and zero extra overhead. */
unsigned NetLink_maxPlayers(void);
/* Spectating. setSeats: the players the game takes input from (the rest play
 * neutral and are not waited for); 0 = all. seats: that, or the player count.
 * isSpectating: this device only watches (a spectator past the players, or a
 * player past the game's seats). refusePeer (host): drop a device with
 * another game or core; it cannot reconnect for 20 s, and a player's place is
 * excused until it comes back. */
void NetLink_setSeats(unsigned seats);
unsigned NetLink_seats(void);
bool NetLink_isSpectating(void);
void NetLink_refusePeer(uint16_t client_id, const char* why);
unsigned NetLink_absentMask(void);   /* bit per refused player's client_id */
unsigned NetLink_activeMask(void);   /* bit per connected peer's client_id */
/* The same for links already up before connection `generation` (a guest
 * that came back since is a new link, whatever its client_id). */
unsigned NetLink_activeMaskBefore(uint32_t generation);
unsigned NetLink_connectedCount(void);
bool NetLink_allPeersConnected(void);
bool NetLink_idAssigned(void);

/* libretro netpacket assigns the host client_id 0 and clients ids 1..3.
 * With two players, remote is simply the other one. */
uint16_t NetLink_localClientId(void);
uint16_t NetLink_remoteClientId(void);

/* Edge-triggered: each transition is reported exactly once, so the caller can
 * drive the core's start/connected and stop/disconnected callbacks. */
bool NetLink_consumeConnectEvent(void);
bool NetLink_consumeDisconnectEvent(void);
bool NetLink_consumePeerEvent(bool* joined, uint16_t* client_id);

/* Increments after every successful TCP greeting. The emulator thread uses it
 * to distinguish a replacement process from the peer it originally synced. */
uint32_t NetLink_connectionGeneration(void);

bool NetLink_send(int flags, const void* buf, size_t len, uint16_t client_id);

/* Called once per frame from retro_run. When the frontend stops calling it -
 * a menu, a sleep, a long save - we tell the peer, so it can stall its own core
 * instead of running ahead and filling a buffer that nobody is draining.
 *
 * Deliberately not inferred from "no game data received": a turn-based game
 * legitimately goes quiet while a player thinks, and pausing then would be
 * wrong. Frontend liveness is the honest signal, and only we can observe it. */
void NetLink_markFrame(void);

/* Bracket the call into the core. Time spent inside it is not a frontend stall,
 * however long it lasts: a link-capable core may legitimately block there
 * waiting on its peer. Reporting that as a stall makes the peer pause, which
 * removes the very data the blocked core is waiting for - a deadlock. */
void NetLink_setCoreRunning(bool running);

/* Round-trip time over the last few seconds, in microseconds; false until a
 * probe has completed. Measured continuously on the transport thread, so it
 * reflects the link rather than either side's frame loop.
 *
 * Size an input-delay window from the maximum, not the median: the median says
 * what the link usually does, and it is the spikes that a lockstep timeline
 * actually has to survive. */
bool NetLink_rttStats(uint32_t* median_us, uint32_t* max_us, unsigned* samples);
/* The pct-th percentile (nearest rank) of the recent round trips. */
bool NetLink_rttPercentile(unsigned pct, uint32_t* us, unsigned* samples);
/* This session runs over the internet transport (transport=enet). */
bool NetLink_isInternet(void);
/* Netplay features (netplay_features.h) on this connection: known from the
 * peer's first frame; a feature is agreed when both builds have it, and until
 * the peer's are known, or with a legacy peer, none is. */
bool NetLink_peerFeaturesKnown(void);
bool NetLink_featureAgreed(uint32_t feature);
/* Internet sessions change their input delay at an agreed frame, with no
 * state load: the host proposes {frame, delay} ahead of time, the guest
 * accepts only if it has not reached that frame, and the host does not run
 * past it unanswered. */
bool NetLink_sendDelaySwitch(uint32_t frame, uint32_t delay);
bool NetLink_takeDelaySwitch(uint32_t* frame, uint32_t* delay);
/* With more than one guest a switch is two-phase: the proposal's delay word
 * carries NETLINK_SWITCH_VERDICT, a guest that accepts waits at the frame for
 * the host's verdict (GO or CANCEL, sent once every answer is in) rather than
 * switching on its own answer. A verdict travels as CMD_DELAY_SWITCH too, in
 * a slot of its own so a proposal and its verdict in one frame both land. */
#define NETLINK_SWITCH_VERDICT 0x200u
#define NETLINK_SWITCH_GO      0x400u
#define NETLINK_SWITCH_CANCEL  0x800u
bool NetLink_sendDelayVerdict(uint32_t frame, bool go);
bool NetLink_takeDelayVerdict(uint32_t* frame, bool* go);
bool NetLink_sendDelaySwitchAck(uint32_t frame, bool accepted);
bool NetLink_takeDelaySwitchAck(uint32_t* frame, bool* accepted);

/* Why we are asking the peer to hold. Only a frontend that has stopped calling
 * retro_run counts: a core blocked *inside* retro_run is working, not absent,
 * and pausing its peer would starve it of what it is waiting for. */
typedef enum {
	NETLINK_PAUSE_FRONTEND = 0, /* menu, sleep, long save */
} NetLinkPauseReason;

/* True while the peer has told us it is stalled. The caller should skip running
 * the core; returning from retro_run without advancing is a legal frame skip
 * and keeps the frontend responsive. */
bool NetLink_isPeerPaused(void);

/* --- shared-screen netplay ---------------------------------------------
 *
 * One instance per device running the same game in lockstep, each player
 * owning a controller port. Only inputs cross the wire, buffered a few frames
 * ahead so the peer's arrive before they are needed - which is what makes this
 * tolerate latency that a synchronous link cable cannot.
 */

/* Inputs are addressed by frame number, so a late packet is still usable and a
 * duplicate is harmless. */
bool NetLink_sendInput(uint32_t frame, uint32_t buttons);
/* With NPF_ANALOG agreed the analog word travels with the buttons; to an
 * older peer only the buttons go, so the caller must send 0 then. */
bool NetLink_sendInputAnalog(uint32_t frame, uint32_t buttons, uint32_t analog);
bool NetLink_getRemoteInput(uint32_t frame, uint32_t* buttons);
/* analog is 0 for an input that came without one (an older peer). */
bool NetLink_getRemoteInputAnalog(uint32_t frame, uint32_t* buttons, uint32_t* analog);
/* Single-lock batch fetch of all remote players' inputs for `frame`.
 * Fills buttons[slot] and analog[slot] for every slot != localClientId in
 * [0, maxPlayers). Sets bit (1u << slot) in *missing_mask for any slot whose
 * input has not arrived. Returns true iff every remote slot is present. */
bool NetLink_getAllFrameInputs(uint32_t frame, uint32_t buttons[NETLINK_MAX_PLAYERS],
                               uint32_t analog[NETLINK_MAX_PLAYERS], unsigned* missing_mask);
/* Every redundant UDP copy of this frame was lost: ask the peer, over
 * TCP, to resend the input it still holds. The stall that follows is
 * one round trip instead of a dead session. */
bool NetLink_requestInput(uint32_t frame);
/* Request missing input only from peers whose bit is set in missing_mask. */
bool NetLink_requestInputMask(uint32_t frame, unsigned missing_mask);
/* The highest frame the peer's input has arrived for on this timeline; false
 * before the first. The peer sends its input for (its frame + delay), so this
 * is also where the peer was when it last spoke - what rollback paces by. */
bool NetLink_remoteInputNewest(uint32_t* frame);
/* A new connection needs the full reset. Moving to a committed authoritative
 * timeline must retain ACK/COMMIT controls which may already be in flight. */
void NetLink_resetSync(void);
void NetLink_resetTimeline(void);

/* Both sides must start from bit-identical state, so the host ships one.
 * Chunked: a save state is far larger than a packet.
 *
 * Every transfer is tagged. The instanced-link bootstrap sends two payloads
 * back to back and the consumer reads at most one per frontend frame, so a
 * finished transfer is queued rather than overwritten and a take of the wrong
 * kind returns false instead of handing over a payload that would be rejected
 * and fail the session. */
typedef enum {
	NETLINK_STATE_AUTHORITATIVE = 0, /* shared-screen core state + raw SRAM/RTC */
	NETLINK_STATE_CONSOLE_MEMORY = 1, /* one logical console's raw SRAM/RTC */
	NETLINK_STATE_PAIRED_CHECKPOINT = 2, /* both emulators + link coordinator */
} NetLinkStateKind;

bool NetLink_sendState(NetLinkStateKind kind, const void* data, size_t len);
bool NetLink_takeState(NetLinkStateKind kind, void** data, size_t* len); /* caller frees */
/* Offer our own current state as the basis for the next authoritative state
 * the peer sends: its block hashes go over now, and the peer then sends only
 * the blocks that differ. Takes a copy. Call before whatever makes the peer
 * send (the identity, a resync request): same stream, so the hashes arrive
 * first. NetLink_takeState returns the peer's exact bytes either way. */
bool NetLink_setStateBasis(NetLinkStateKind kind, const void* data, size_t len);
/* The sender's side of a failed delta: resend the last delta-sent state whole
 * if the peer asked. Call every frame while waiting for the peer's ACK. */
void NetLink_serviceStateResend(void);

/* Instanced-link agreement. Each side reports whether it can host both logical
 * consoles locally; pairing proceeds only when both say yes. Reason codes are
 * NetLinkLinkReason and exist so the peer's overlay can explain the demotion. */
typedef enum {
	NETLINK_LINK_OK = 0,
	NETLINK_LINK_NO_PEER_ROM = 1,   /* peer's cartridge is not installed here */
	NETLINK_LINK_NO_PAIRED_CORE = 2,/* paired core or ABI unavailable here */
	NETLINK_LINK_CORE_MISMATCH = 3, /* builds differ */
} NetLinkLinkReason;

bool NetLink_sendLinkVerdict(bool can_pair, uint32_t reason);
/* GBA link port (NPF_GBA_CART): each device tells the others whether its
 * cartridge uses the Wireless Adapter and whether its game opened on it.
 * sendGbaCart reaches only peers with the feature and returns how many;
 * peerGbaCarts returns how many peers have told on this connection, with
 * their flags ANDed. */
#define NETLINK_GBA_USES_ADAPTER 0x01
#define NETLINK_GBA_ON_ADAPTER   0x02
int NetLink_sendGbaCart(uint8_t flags);
int NetLink_peerGbaCarts(uint8_t* and_flags);
bool NetLink_takeLinkVerdict(bool* can_pair, uint32_t* reason);

/* Periodic agreement check. Without it a divergence is silent and the two
 * games quietly tell different stories. */
bool NetLink_sendHash(uint32_t frame, uint32_t hash);
bool NetLink_takeHash(uint32_t* frame, uint32_t* hash);

typedef struct {
	uint8_t  rom_sha256[32];
	uint32_t mode;          /* 1 = shared-screen, 2 = instanced link */
	uint32_t input_delay;   /* timeline priming must agree exactly */
	uint32_t core_identity;
	uint32_t state_size;
	uint32_t sram_size;
	uint32_t rtc_size;
	/* Instanced link only. Linked cartridges may legitimately differ (Red/Blue,
	 * Seasons/Ages), so the peer's ROM has to be findable locally rather than
	 * merely equal to ours - and a size narrows that search to a hash or two. */
	uint32_t rom_size;
	/* CRC32 of the same uncompressed bytes rom_sha256 covers. A zipped library
	 * records this for its contents, so a peer can reject nearly every
	 * cartridge it holds without decompressing any of them; only a candidate
	 * matching both size and CRC32 is inflated, and rom_sha256 still decides. */
	uint32_t rom_crc32;
	/* This device's time of day, seconds since the Unix epoch. Two handhelds
	 * are rarely set to the same second - nine seconds apart on the pair this
	 * was found on - and a cartridge with an RTC turns that difference into
	 * emulated state as soon as a game latches it. Exchanging both clocks lets
	 * each device hand the paired core the same pair of epochs, so each
	 * cartridge shows its own owner's time while both replicas agree. */
	uint64_t wall_clock_utc;
} NetLinkSessionIdentity;

/* Sent afresh on each TCP connection, before any serialized state is accepted. */
bool NetLink_sendSessionIdentity(const NetLinkSessionIdentity* identity);
bool NetLink_takeSessionIdentity(NetLinkSessionIdentity* identity);
bool NetLink_takeSessionIdentityFrom(uint16_t* from_id, NetLinkSessionIdentity* identity);

/* The host's values for the core options that change emulated state, as
 * "key=value\n" lines (possibly none). set keeps them and sends them now if
 * connected; every later connection gets them first thing. take returns the
 * latest received, NUL-terminated. */
bool NetLink_setSessionOptions(const char* text, size_t len);
bool NetLink_takeSessionOptions(char* out, size_t cap);

/* The guest confirms the result of each periodic comparison. The host only
 * promotes the candidate snapshot after a matching acknowledgement. */
bool NetLink_ackCheckpoint(uint32_t frame, uint32_t hash, bool matched);
bool NetLink_takeCheckpointAck(uint32_t* frame, uint32_t* hash, bool* matched);

/* Authoritative-state recovery. The client requests it after a confirmed hash
 * mismatch. The host brackets a state transfer with BEGIN, waits for the
 * client's load ACK, then releases both timelines with COMMIT. Epochs make a
 * delayed control packet from an abandoned attempt harmless. */
bool NetLink_requestResync(uint32_t frame);
bool NetLink_takeResyncRequest(uint32_t* frame);
typedef enum {
	NETLINK_RECOVERY_SYNC = 0,
	NETLINK_RECOVERY_RESET = 1,
	/* A resync that also ends rollback: both sides run the new timeline in
	 * lockstep. Only sent between peers that agreed to rollback. */
	NETLINK_RECOVERY_SYNC_LOCKSTEP = 2,
	/* A resync that starts rollback again after a leave, at the delay in
	 * `arg`. Only sent to a peer that offered re-entry (RB_MODE_REENTER). */
	NETLINK_RECOVERY_SYNC_ROLLBACK = 3,
} NetLinkRecoveryKind;
/* `arg` rides in the kind word's upper 24 bits; 0 for every kind but
 * SYNC_ROLLBACK. An older peer reads such a kind as a plain resync. */
bool NetLink_beginResync(uint32_t epoch, uint32_t resume_frame, NetLinkRecoveryKind kind, uint32_t arg);
bool NetLink_takeResyncBegin(uint32_t* epoch, uint32_t* resume_frame, NetLinkRecoveryKind* kind, uint32_t* arg);
bool NetLink_ackResync(uint32_t epoch, bool loaded);
bool NetLink_takeResyncAck(uint32_t* epoch, bool* loaded);
bool NetLink_commitResync(uint32_t epoch);
bool NetLink_takeResyncCommit(uint32_t* epoch);

/* Copy the oldest queued packet out. False when the queue is empty. */
bool NetLink_popPacket(void* out, size_t out_cap, size_t* out_len);
bool NetLink_popPacketFrom(void* out, size_t out_cap, size_t* out_len, uint16_t* from_id);

/* Multi-peer barrier helpers (on a 2-player session, equivalent to single-peer). */
bool NetLink_takeCheckpointAckFrom(uint16_t* from_id, uint32_t* frame, uint32_t* hash, bool* matched);
bool NetLink_takeResyncRequestFrom(uint16_t* from_id, uint32_t* frame);
bool NetLink_allResyncAcked(uint32_t epoch, bool* all_loaded);
bool NetLink_allDelaySwitchAcked(uint32_t frame, bool* all_accepted);

/* Number of packets dropped because the queue was full - a desync warning
 * sign worth logging rather than hiding. */
unsigned NetLink_droppedPackets(void);

#endif
