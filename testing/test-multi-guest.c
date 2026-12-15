/* A session that grows to three and four players: the host admits each guest
 * (up to three), decides the session's cores again for all of them, and a
 * guest that syncs again picks up what later guests changed. Each guest is a
 * forked process with its own state and pak folders, talking to the host's
 * real NS_compatServeFd over a socket pair, as joining does. */
#include <assert.h>
#include <stdio.h>
#include <string.h>
#include <sys/wait.h>
#include "../app/netsetup.h"

/* Every device here has the same one core (no compatibility core needed). */
static int test_manifest(NS_CoreInfo* out, int max) {
	if (max < 1) return 0;
	memset(&out[0], 0, sizeof(out[0]));
	snprintf(out[0].core, sizeof(out[0].core), "fceumm");
	snprintf(out[0].version, sizeof(out[0].version), "test 1");
	out[0].installed = true;
	out[0].machine = 183;
	return 1;
}
#define NS_TEST_MANIFEST test_manifest
/* What a guest announces: this build's bits, or an older build's. */
static unsigned test_features = 0x7f;
#define NS_SENT_FEATURES test_features
#include "../app/netsetup.c"

static void put(const char* path, const char* text) {
	FILE* f = fopen(path, "w");
	assert(f);
	fputs(text, f);
	fclose(f);
}

static bool has_line(const char* path, const char* line) {
	FILE* f = fopen(path, "r");
	if (!f) return false;
	char buf[700];
	bool found = false;
	while (fgets(buf, sizeof(buf), f)) {
		buf[strcspn(buf, "\r\n")] = '\0';
		if (!strcmp(buf, line)) found = true;
	}
	fclose(f);
	return found;
}

static bool has_prefix(const char* path, const char* prefix) {
	FILE* f = fopen(path, "r");
	if (!f) return false;
	char buf[700];
	bool found = false;
	while (fgets(buf, sizeof(buf), f))
		if (!strncmp(buf, prefix, strlen(prefix))) found = true;
	fclose(f);
	return found;
}

/* A pak folder carrying Netplay's own link cores (all but `without`): in the
 * pak's override folder, or with compat, RACE and WonderSwan Dual in the
 * compatibility set as releases ship them. */
static void make_pak_in(const char* dir, const char* without, bool compat) {
	static const char* const files[] = {
		"gearsystem_link_libretro.so", "race_dual_libretro.so", "mednafen_wswan_dual_libretro.so",
	};
	char path[600];
	snprintf(path, sizeof(path), "mkdir -p %s/cores/override/%s %s/cores/compatibility/%s",
	         dir, ns_platform, dir, compatibility_arch());
	assert(system(path) == 0);
	for (size_t i = 0; i < sizeof(files) / sizeof(files[0]); i++) {
		if (without && !strcmp(files[i], without)) continue;
		if (compat && i > 0)
			snprintf(path, sizeof(path), "%s/cores/compatibility/%s/%s", dir, compatibility_arch(), files[i]);
		else
			snprintf(path, sizeof(path), "%s/cores/override/%s/%s", dir, ns_platform, files[i]);
		put(path, "x");
	}
}
static void make_pak(const char* dir, const char* without) { make_pak_in(dir, without, false); }

static char root[64];

static void session_files(const char* state, const char* role) {
	char path[600], text[200];
	snprintf(text, sizeof(text), "role=%s\nsession_id=ab\ninput_delay=2\nrollback=1\n", role);
	snprintf(path, sizeof(path), "%s/session.conf", state);
	put(path, text);
	snprintf(path, sizeof(path), "%s/session", state);
	put(path, text);
}

/* Guest `k` (its own state and pak) syncs with the host; returns the guest
 * process's verdict: 0 synced, 1 refused. */
static int guest_sync(int k, const char* ip) {
	int pair[2];
	assert(socketpair(AF_UNIX, SOCK_STREAM, 0, pair) == 0);
	pid_t pid = fork();
	assert(pid >= 0);
	if (!pid) {
		close(pair[0]);
		snprintf(ns_state, sizeof(ns_state), "%s/guest%d", root, k);
		snprintf(ns_pak, sizeof(ns_pak), "%s/pak%d", root, k);
		host_guest_count = 0;
		char err[128] = "";
		int r = NS_compatSyncFd(pair[1], err, sizeof(err));
		if (r < 0) fprintf(stderr, "guest %d: %s\n", k, err);
		_exit(r < 0 ? 1 : 0);
	}
	close(pair[1]);
	NS_compatServeFd(pair[0], ip);
	close(pair[0]);
	int status;
	assert(waitpid(pid, &status, 0) == pid);
	return WIFEXITED(status) ? WEXITSTATUS(status) : 2;
}

static int failures;
#define CHECK(cond, ...) do { if (cond) { printf("  ok   "); printf(__VA_ARGS__); printf("\n"); } \
	else { printf("  FAIL "); printf(__VA_ARGS__); printf("  (%s:%d)\n", __FILE__, __LINE__); failures++; } } while (0)

int main(void) {
	snprintf(root, sizeof(root), "/tmp/multi-guest-XXXXXX");
	assert(mkdtemp(root));
	char cmd[200], host_live[600], g1[600], g2[600], g3[600];
	snprintf(cmd, sizeof(cmd), "mkdir -p %s/host %s/guest1 %s/guest2 %s/guest3 %s/guest4",
	         root, root, root, root, root);
	assert(system(cmd) == 0);
	/* An emulator pak for every system: NextUI offers a system only with
	 * its pak installed (NS_systemPakInstalled). */
	snprintf(ns_sd, sizeof(ns_sd), "%s/sd", root);
	for (int s = 0; s < NS_engineSystemCount(); s++) {
		snprintf(cmd, sizeof(cmd), "mkdir -p %s/Emus/%s/%s.pak && touch %s/Emus/%s/%s.pak/launch.sh",
		         ns_sd, ns_platform, NS_engineSystemAt(s), ns_sd, ns_platform, NS_engineSystemAt(s));
		assert(system(cmd) == 0);
	}
	snprintf(ns_state, sizeof(ns_state), "%s/host", root);
	snprintf(ns_pak, sizeof(ns_pak), "%s/pakh", root);
	char pak[300];
	make_pak(ns_pak, NULL);
	for (int k = 1; k <= 4; k++) {
		snprintf(pak, sizeof(pak), "%s/pak%d", root, k);
		/* Guest 3 has no WonderSwan Dual; guest 2 has RACE and WonderSwan
		 * Dual from the compatibility set rather than the pak. */
		make_pak_in(pak, k == 3 ? "mednafen_wswan_dual_libretro.so" : NULL, k == 2);
		char st[300];
		snprintf(st, sizeof(st), "%s/guest%d", root, k);
		session_files(st, "client");
	}
	session_files(ns_state, "host");
	NS_settings()->rollback = true;   /* so three players visibly turn it off */
	snprintf(host_live, sizeof(host_live), "%s/host/session", root);
	snprintf(g1, sizeof(g1), "%s/guest1/session", root);
	snprintf(g2, sizeof(g2), "%s/guest2/session", root);
	snprintf(g3, sizeof(g3), "%s/guest3/session", root);

	printf("== two players: as before\n");
	CHECK(guest_sync(1, "10.0.0.2") == 0, "guest 1 joins");
	CHECK(!has_prefix(host_live, "players="), "a two-player session's files carry no players= line");
	CHECK(has_line(host_live, "engine.WSC=wswan-dual") && has_line(g1, "engine.WSC=wswan-dual"),
	      "both run WonderSwan Dual");
	CHECK(has_line(host_live, "rollback=1") && has_line(g1, "rollback=1"),
	      "rollback on, the host's choice");
	CHECK(has_line(g1, "host_multipeer=1"), "the guest knows its host takes more players");
	CHECK(has_line(host_live, "option.armgba_link_players=2") && has_line(g1, "option.armgba_link_players=2"),
	      "a pair's armGBA is told 2 players");

	CHECK(has_line(host_live, "option.gba_link_port=cable") && has_line(g1, "option.gba_link_port=cable"),
	      "the GBA link is the Link Cable by default, on both");
	CHECK(NS_setSessionLinkOption("gba_link_port", "wireless") && has_line(host_live, "option.gba_link_port=wireless"),
	      "the host switches the session to the Wireless Adapter (View Cores)");
	CHECK(has_line(g1, "option.gba_link_port=cable"), "the guest keeps the old choice until it syncs");
	CHECK(guest_sync(1, "10.0.0.2") == 0 && has_line(g1, "option.gba_link_port=wireless"),
	      "the guest syncs (before its next game) and uses the adapter too");
	CHECK(NS_setSessionLinkOption("gba_link_port", "cable"), "and back to the Link Cable");
	CHECK(!NS_setSessionLinkOption("not_a_link_key", "x"), "a key the session never agreed cannot be set");

	printf("== a build that plays two only cannot be the third player\n");
	test_features = 0x0f;
	CHECK(guest_sync(4, "10.0.0.9") == 1, "an older build's guest is turned away (it would show joined and never link)");
	test_features = 0x7f;
	CHECK(host_guest_count == 1, "still one guest");

	printf("== a second guest: three players\n");
	CHECK(guest_sync(2, "10.0.0.3") == 0, "guest 2 joins");
	CHECK(has_line(host_live, "players=3") && has_line(g2, "players=3"), "host and guest 2 have 3 players");
	CHECK(has_line(g2, "engine.WSC=wswan-dual") && has_line(g2, "engine.NGPC=race-dual"),
	      "guest 2's RACE and WonderSwan Dual count from the compatibility set");
	CHECK(has_line(host_live, "option.armgba_link_players=3") && has_line(g2, "option.armgba_link_players=3"),
	      "armGBA is told 3 players, whatever either player's setting");
	CHECK(has_line(host_live, "rollback=0") && has_line(g2, "rollback=0"), "rollback off past two players");
	CHECK(!has_prefix(g1, "players="), "guest 1 has not heard yet");
	CHECK(guest_sync(1, "10.0.0.2") == 0 && has_line(g1, "players=3"),
	      "guest 1 syncs again (before a game) and has 3 players");
	CHECK(host_guest_count == 2, "a guest syncing again is not counted twice (%d guests)", host_guest_count);

	printf("== a third guest without WonderSwan Dual: four players, WonderSwan narrowed\n");
	CHECK(guest_sync(3, "10.0.0.4") == 0, "guest 3 joins");
	CHECK(has_line(host_live, "players=4") && has_line(g3, "players=4"), "host and guest 3 have 4 players");
	CHECK(!has_prefix(host_live, "engine.WSC=") && !has_prefix(g3, "engine.WSC="),
	      "nobody runs WonderSwan Dual now (each device its own core)");
	CHECK(has_line(host_live, "engine.NGPC=race-dual") && has_line(g3, "engine.NGPC=race-dual"),
	      "Neo Geo Pocket still runs RACE's dual link");
	CHECK(has_line(g1, "engine.WSC=wswan-dual"), "guest 1 still has the old choice until it syncs");
	CHECK(guest_sync(1, "10.0.0.2") == 0 && !has_prefix(g1, "engine.WSC=") && has_line(g1, "players=4"),
	      "guest 1 syncs again: WonderSwan narrowed, 4 players");

	printf("== a fifth device: the session is full\n");
	CHECK(guest_sync(4, "10.0.0.5") == 1, "guest 4 is refused (busy)");
	CHECK(host_guest_count == 3, "still three guests");

	printf("== a guest that left, or was lost a minute and dropped: three players again\n");
	/* The session link shows a dropped guest as left, as one that ended its
	 * session; the host forgets it 10 s after its last sync. */
	char link_status[600];
	snprintf(link_status, sizeof(link_status), "%s/host/link.status", root);
	put(link_status, "players=4\nyou=1\nplayer_1_state=host\n"
	                 "player_2_ip=10.0.0.2\nplayer_2_state=connected\n"
	                 "player_3_ip=10.0.0.3\nplayer_3_state=left\n"
	                 "player_4_ip=10.0.0.4\nplayer_4_state=connected\n");
	for (int g = 0; g < host_guest_count; g++) host_guests[g].synced_ms -= 20000;
	for (int t = 0; t < 10; t++) prune_left_guests_tick();
	CHECK(host_guest_count == 2 && session_players == 3, "the host forgets it (%d guests, %d players)",
	      host_guest_count, session_players);
	CHECK(has_line(host_live, "players=3"), "the host's session file says 3 players");
	CHECK(guest_sync(1, "10.0.0.2") == 0 && has_line(g1, "players=3"), "a guest still here syncs and has 3 players");
	put(link_status, "players=4\nyou=1\nplayer_1_state=host\n"
	                 "player_2_ip=10.0.0.2\nplayer_2_state=connected\n"
	                 "player_3_ip=10.0.0.3\nplayer_3_state=connected\n"
	                 "player_4_ip=10.0.0.4\nplayer_4_state=connected\n");
	CHECK(guest_sync(2, "10.0.0.3") == 0 && has_line(g2, "players=4") && host_guest_count == 3,
	      "back again, it syncs (the session link tells it to) and is counted in: 4 players");

	printf("== an older build already in: no third player\n");
	host_guest_count = 0;
	session_files(ns_state, "host");
	test_features = 0x0f;
	CHECK(guest_sync(1, "10.0.0.2") == 0 && host_guest_count == 1, "an older build joins as the only guest");
	test_features = 0x7f;
	CHECK(guest_sync(2, "10.0.0.3") == 1 && host_guest_count == 1,
	      "a third player is turned away and told why (an older Netplay in the session)");

	printf("== hosting again in the same process (Android runs the broker on a thread)\n");
	CHECK(NS_compatServeStart(), "the next session's listener opens");
	CHECK(host_guest_count == 0 && session_players == 2, "it starts with nobody joined (%d guests, %d players)",
	      host_guest_count, session_players);
	NS_compatServeStop();

	snprintf(cmd, sizeof(cmd), "rm -rf %s", root);
	system(cmd);
	printf(failures ? "FAILED (%d)\n" : "ok\n", failures);
	return failures ? 1 : 0;
}
