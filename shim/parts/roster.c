/* ---------------------------------------------------------------------------
 * Roster: who is in this session.
 *
 * Players take slots: the host 0, guests 1-3, in the order the host assigned
 * them (NetLink, CMD_ASSIGN_ID; a two-player session never assigns and the
 * guest is 1). The player count is the session's (players=, default 2) and is
 * taken again at every connection, before the handshake.
 *
 * The barriers of a connection - every identity checked, every guest's
 * acknowledgement of a checkpoint - are a mask of the slots that have
 * answered against the slots that must: on the host every guest, on a guest
 * only the host (guests do not talk to each other; the host relays).
 *
 * Mechanisms with a fixed pair: rollback, paired (instanced) link and
 * sessions with a RetroArch peer play two players only; roster_allows() says
 * whether this session's count fits one.
 * ------------------------------------------------------------------------- */

typedef struct {
	unsigned players;          /* 2-4, this connection's */
	unsigned identities;       /* slots whose identity matched ours */
	unsigned checkpoint_acks;  /* guests that hold the host's checkpoint */
	unsigned verified;         /* host: guests whose identity matched, kept
	                            * while they stay connected (a device joining
	                            * mid-game does not make the others prove it
	                            * again - they never resend) */
} Roster;

static Roster roster = { 2, 0, 0, 0 };

/* This device's slot (0-3). */
static unsigned roster_slot(void) {
	unsigned slot = NetLink_localClientId();
	return slot < NETLINK_MAX_PLAYERS ? slot : 0;
}

static int roster_is_host(void) {
	return NetLink_getRole() == NETLINK_ROLE_HOST;
}

/* A new connection: the count again, every barrier open. */
static void roster_begin_connection(void) {
	unsigned n = NetLink_maxPlayers();
	roster.players = n < 2 ? 2 : n > NETLINK_MAX_PLAYERS ? NETLINK_MAX_PLAYERS : n;
	roster.verified &= NetLink_activeMaskBefore(NetLink_connectionGeneration());
	roster.identities = roster_is_host() ? roster.verified : 0;
	roster.checkpoint_acks = 0;
}

/* Everyone is connected and this device knows its slot. */
static int roster_ready(void) {
	return NetLink_allPeersConnected() && NetLink_idAssigned();
}

/* The slots that must answer this device: the host hears every guest, a guest
 * only the host. */
static unsigned roster_must_answer(void) {
	if (!roster_is_host()) return 1u;
	/* Every player (one refused for another game is excused until it comes
	 * back), and every connected spectator: its identity is what refuses
	 * another game, and it must hold the state before the game resumes. It
	 * never holds up a frame's input. */
	unsigned all = (1u << roster.players) - 1u;
	unsigned players = all & ~1u & ~NetLink_absentMask();
	unsigned active = NetLink_activeMask();
	/* Players past the game's seats only watch: answer if connected. */
	unsigned seats = NetLink_seats();
	unsigned watching = seats < roster.players ? all & ~((1u << seats) - 1u) : 0;
	players = (players & ~watching) | (players & watching & active);
	unsigned spectators = active & ~all;
	return players | spectators;
}

static int roster_complete(unsigned answered) {
	unsigned need = roster_must_answer();
	return (answered & need) == need;
}

static void roster_note_identity(uint16_t from) {
	if (from < NETLINK_MAX_PLAYERS) roster.identities |= 1u << from;
	if (from < NETLINK_MAX_PLAYERS) roster.verified |= 1u << from;
}

static int roster_identities_complete(void) { return roster_complete(roster.identities); }

/* A new checkpoint candidate: no guest holds it yet. */
static void roster_checkpoint_reset(void) { roster.checkpoint_acks = 0; }

/* A guest holds the candidate; true once every guest does. */
static int roster_note_checkpoint_ack(uint16_t from) {
	if (from < NETLINK_MAX_PLAYERS) roster.checkpoint_acks |= 1u << from;
	return roster_complete(roster.checkpoint_acks);
}

/* Whether a mechanism with this many players' room takes this session. */
static int roster_allows(unsigned max_players) {
	return roster.players <= max_players;
}
