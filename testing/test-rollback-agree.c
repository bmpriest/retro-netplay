/* Rollback is decided by the host at arm time and only for a peer whose build
 * knows the agreement (a v1.1.0 shim refuses rollback's offer bits). The same
 * knowledge turns on the LAN delay switch (delay_adapt=1): a v1.1.0 shim has
 * none. */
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

int main(void) {
	char dir[] = "/tmp/rollback-agree-XXXXXX";
	assert(mkdtemp(dir));
	snprintf(ns_state, sizeof(ns_state), "%s", dir);
	char conf[600], live[600];
	snprintf(conf, sizeof(conf), "%s/session.conf", dir);
	snprintf(live, sizeof(live), "%s/session", dir);
	const char* armed = "session_id=ab\nrollback_delay=2\nrollback=1\ninput_delay=2\ndelay_adapt=1\n";

	struct { const char* name; bool host_on; const char* guest; int want; int adapt; } host_cases[] = {
		{ "host on, guest knows",        true,  "netplay_rollback=1\n", 1, 1 },
		{ "host off, guest knows",       false, "netplay_rollback=1\n", 0, 1 },
		{ "host on, guest v1.1.0",       true,  "gpsp_serial_supported=1\n", 0, 0 },
		{ "host on, guest sent no block", true, NULL, 0, 0 },
	};
	for (size_t i = 0; i < sizeof(host_cases) / sizeof(host_cases[0]); i++) {
		NS_settings()->rollback = host_cases[i].host_on;
		peer_says(host_cases[i].guest);
		decide_rollback();
		FILE* f = fopen(conf, "w"); fputs(armed, f); fclose(f);
		f = fopen(live, "w"); fputs(armed, f); fclose(f);
		assert(settle_rollback());
		assert(session_rollback(conf) == host_cases[i].want);
		assert(session_rollback(live) == host_cases[i].want);
		assert(session_value(conf, "delay_adapt") == host_cases[i].adapt);
		assert(session_value(live, "delay_adapt") == host_cases[i].adapt);
		char block[LINKOPTS_MAX + 1];
		sent_block(block, sizeof(block));
		char want[40];
		snprintf(want, sizeof(want), "rollback_chosen=%d\n", host_cases[i].want);
		assert(strstr(block, "netplay_rollback=1\n") && strstr(block, want));
		printf("PASS host: %s -> rollback=%d delay_adapt=%d\n", host_cases[i].name,
		       host_cases[i].want, host_cases[i].adapt);
	}

	/* The guest follows the host; its own setting does not count. */
	struct { const char* name; bool guest_on; const char* host; int want; int adapt; } guest_cases[] = {
		{ "host chose on, guest setting off", false, "netplay_rollback=1\nrollback_chosen=1\n", 1, 1 },
		{ "host chose off, guest setting on", true,  "netplay_rollback=1\nrollback_chosen=0\n", 0, 1 },
		{ "host v1.1.0, guest setting on",    true,  "gpsp_serial_supported=1\n", 0, 0 },
	};
	for (size_t i = 0; i < sizeof(guest_cases) / sizeof(guest_cases[0]); i++) {
		NS_settings()->rollback = guest_cases[i].guest_on;
		rollback_decided = rollback_chosen = false;
		char block[LINKOPTS_MAX + 1];
		sent_block(block, sizeof(block));
		assert(strstr(block, "netplay_rollback=1\n") && !strstr(block, "rollback_chosen="));
		peer_says(guest_cases[i].host);
		accept_host_rollback();
		FILE* f = fopen(conf, "w"); fputs(armed, f); fclose(f);
		f = fopen(live, "w"); fputs(armed, f); fclose(f);
		assert(settle_rollback());
		assert(session_rollback(conf) == guest_cases[i].want);
		assert(session_rollback(live) == guest_cases[i].want);
		assert(session_value(conf, "delay_adapt") == guest_cases[i].adapt);
		assert(session_value(live, "delay_adapt") == guest_cases[i].adapt);
		printf("PASS guest: %s -> rollback=%d delay_adapt=%d\n", guest_cases[i].name,
		       guest_cases[i].want, guest_cases[i].adapt);
	}
	remove(conf);
	remove(live);
	rmdir(dir);
	return 0;
}
