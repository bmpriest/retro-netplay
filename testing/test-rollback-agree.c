/* Rollback is decided by the host at arm time and only for a peer whose build
 * has NPF_ROLLBACK (a v1.1.0 shim refuses rollback's offer bits), which its
 * manifest's netplay_features= says. */
#include <assert.h>
#include "../app/netsetup.c"

static void peer_says(const char* text) {
	snprintf(peer_link_opts, sizeof(peer_link_opts), "%s", text);
	peer_link_opts_present = text != NULL;
}

static int session_value(const char* path, const char* key) {
	FILE* f = fopen(path, "r");
	assert(f);
	char line[128], fmt[40];
	snprintf(fmt, sizeof(fmt), "%s=%%d", key);
	int value = -1, count = 0;
	while (fgets(line, sizeof(line), f))
		if (sscanf(line, fmt, &value) == 1) count++;
	fclose(f);
	assert(count <= 1);
	return value;
}
static int session_rollback(const char* path) { return session_value(path, "rollback"); }

/* What the manifest's free-form block carries, as the peer reads it. */
static void sent_block(char* out, size_t len) {
	int pair[2];
	assert(socketpair(AF_UNIX, SOCK_STREAM, 0, pair) == 0);
	NS_CoreInfo none[1];
	memset(none, 0, sizeof(none));
	assert(send_manifest_to(pair[0], none, 0, core_now_ms() + 1000));
	uint32_t hdr[5];
	assert(read(pair[1], hdr, sizeof(hdr)) == sizeof(hdr));
	uint32_t n;
	assert(read(pair[1], &n, sizeof(n)) == sizeof(n));
	n = ntohl(n);
	assert(n < len);
	assert(read(pair[1], out, n) == (ssize_t)n);
	out[n] = '\0';
	close(pair[0]);
	close(pair[1]);
}

/* The session's pcsx_exact_clock= value, -1 if absent; fails on a second line. */
static int session_exact_clock(const char* path) {
	FILE* f = fopen(path, "r");
	assert(f);
	char line[256];
	int v = -1, n;
	while (fgets(line, sizeof(line), f))
		if (sscanf(line, "pcsx_exact_clock=%d", &n) == 1) { assert(v < 0); v = n; }
	fclose(f);
	return v;
}

/* The pair's core selection, which the app makes after deciding rollback:
 * both devices have the same PCSX installed, and Netplay's own build where
 * peer_compat says. True if it selected Netplay's build. */
static bool pair_selects_pcsx(bool peer_compat) {
	NS_CoreInfo mine[1], theirs[1];
	memset(mine, 0, sizeof(mine));
	snprintf(mine[0].core, sizeof(mine[0].core), "pcsx_rearmed");
	snprintf(mine[0].version, sizeof(mine[0].version), "r25 febf224");
	snprintf(mine[0].compat_version, sizeof(mine[0].compat_version), "r25 febf224");
	mine[0].installed = mine[0].compat_available = true;
	mine[0].machine = 183;
	theirs[0] = mine[0];
	if (!peer_compat) {
		theirs[0].compat_available = false;
		theirs[0].compat_version[0] = '\0';
	}
	CompatPair c;
	compat_pair(mine, 1, theirs, 1, true, false, 0, &c);
	return name_in(c.selected, c.count, "pcsx_rearmed");
}

int main(void) {
	char dir[] = "/tmp/rollback-agree-XXXXXX";
	assert(mkdtemp(dir));
	snprintf(ns_state, sizeof(ns_state), "%s", dir);
	char conf[600], live[600];
	snprintf(conf, sizeof(conf), "%s/session.conf", dir);
	snprintf(live, sizeof(live), "%s/session", dir);
	const char* armed = "session_id=ab\nrollback_delay=2\nrollback=1\ninput_delay=2\n";
	char want_features[40];
	snprintf(want_features, sizeof(want_features), "netplay_features=%x\n", (unsigned)NPF_LOCAL);

	/* exact: PCSX's auto-exact clock, only with rollback, a guest whose build
	 * knows it (NPF_PCSX_EXACT_CLOCK, 0x100) and Netplay's PCSX on both, which
	 * the pair then runs even though their installed PCSX match. */
	NS_settings()->compatibility_cores = true;
	struct { const char* name; bool host_on; const char* guest; bool compat; int want, exact; } host_cases[] = {
		{ "host on, guest knows",        true,  "netplay_features=f\n", true, 1, 0 },
		{ "host on, guest has the exact clock", true, "netplay_features=1ff\n", true, 1, 1 },
		{ "host on, exact clock, guest lacks Netplay's PCSX", true, "netplay_features=1ff\n", false, 1, 0 },
		{ "host off, guest has the exact clock", false, "netplay_features=1ff\n", true, 0, 0 },
		{ "host off, guest knows",       false, "netplay_features=f\n", true, 0, 0 },
		{ "host on, guest v1.1.0",       true,  "gpsp_serial_supported=1\n", true, 0, 0 },
		{ "host on, guest without NPF_ROLLBACK", true, "netplay_features=1\n", true, 0, 0 },
		{ "host on, guest sent no block", true, NULL, true, 0, 0 },
	};
	for (size_t i = 0; i < sizeof(host_cases) / sizeof(host_cases[0]); i++) {
		NS_settings()->rollback = host_cases[i].host_on;
		peer_says(host_cases[i].guest);
		decide_rollback();
		assert(pair_selects_pcsx(host_cases[i].compat) == (host_cases[i].exact == 1));
		FILE* f = fopen(conf, "w"); fputs(armed, f); fclose(f);
		f = fopen(live, "w"); fputs(armed, f); fclose(f);
		assert(settle_rollback());
		assert(settle_rollback());   /* settling again keeps one line of each */
		assert(session_rollback(conf) == host_cases[i].want);
		assert(session_rollback(live) == host_cases[i].want);
		assert(session_exact_clock(conf) == host_cases[i].exact);
		assert(session_exact_clock(live) == host_cases[i].exact);
		char block[LINKOPTS_MAX + 1];
		sent_block(block, sizeof(block));
		char want[40];
		snprintf(want, sizeof(want), "rollback_chosen=%d\n", host_cases[i].want);
		assert(strstr(block, want_features) && strstr(block, want));
		printf("PASS host: %s -> rollback=%d pcsx_exact_clock=%d\n", host_cases[i].name,
		       host_cases[i].want, host_cases[i].exact);
	}

	/* The guest follows the host; its own setting does not count. */
	struct { const char* name; bool guest_on; const char* host; int want, exact; } guest_cases[] = {
		{ "host chose on, guest setting off", false, "netplay_features=f\nrollback_chosen=1\n", 1, 0 },
		{ "host chose on with the exact clock", false, "netplay_features=1ff\nrollback_chosen=1\n", 1, 1 },
		{ "host chose off, guest setting on", true,  "netplay_features=f\nrollback_chosen=0\n", 0, 0 },
		{ "host v1.1.0, guest setting on",    true,  "gpsp_serial_supported=1\n", 0, 0 },
	};
	for (size_t i = 0; i < sizeof(guest_cases) / sizeof(guest_cases[0]); i++) {
		NS_settings()->rollback = guest_cases[i].guest_on;
		rollback_decided = rollback_chosen = false;
		char block[LINKOPTS_MAX + 1];
		sent_block(block, sizeof(block));
		assert(strstr(block, want_features) && !strstr(block, "rollback_chosen="));
		peer_says(guest_cases[i].host);
		accept_host_rollback();
		assert(pair_selects_pcsx(true) == (guest_cases[i].exact == 1));
		FILE* f = fopen(conf, "w"); fputs(armed, f); fclose(f);
		f = fopen(live, "w"); fputs(armed, f); fclose(f);
		assert(settle_rollback());
		assert(session_rollback(conf) == guest_cases[i].want);
		assert(session_rollback(live) == guest_cases[i].want);
		assert(session_exact_clock(live) == guest_cases[i].exact);
		printf("PASS guest: %s -> rollback=%d pcsx_exact_clock=%d\n", guest_cases[i].name,
		       guest_cases[i].want, guest_cases[i].exact);
	}
	remove(conf);
	remove(live);
	rmdir(dir);
	return 0;
}
