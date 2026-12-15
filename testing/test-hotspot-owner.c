/* Whose access point Netplay stops (gap H3). Netplay-Beta acts only on an AP
 * started on Netplay's own config; a release install stops one by name.
 * testing/test-hotspot-owner.sh runs this in its own PID, mount and network
 * namespace, so the kills it provokes reach nothing else. */
#include <stdio.h>
#include <string.h>
#include <sys/wait.h>
#include "../app/netsetup.h"
#include "../app/netsetup.c"

static const char* dir;
static int failed;

#define CHECK(ok, what) do { \
	if (!(ok)) { printf("FAIL %s: %s (line %d)\n", tag, what, __LINE__); failed++; } } while (0)

static pid_t daemon_up(const char* prog, const char* conf) {
	char path[512];
	snprintf(path, sizeof(path), "%s/daemons/%s", dir, prog);
	pid_t pid = fork();
	if (!pid) {
		execl(path, prog, "-c", conf, (char*)NULL);
		_exit(127);
	}
	usleep(150 * 1000);
	return pid;
}

static bool alive(pid_t pid) {
	if (pid <= 0) return false;
	usleep(50 * 1000);
	return waitpid(pid, NULL, WNOHANG) == 0;
}

static void down(pid_t pid) {
	if (pid > 0 && waitpid(pid, NULL, WNOHANG) == 0) {
		kill(pid, SIGKILL);
		waitpid(pid, NULL, 0);
	}
}

static void pak(const char* name) {
	snprintf(ns_pak, sizeof(ns_pak), "%s/%s", dir, name);
	snprintf(ns_state, sizeof(ns_state), "%s/state", dir);
	hotspot_running = false;
	joined_hotspot = false;
	ns_ap_if[0] = '\0';
}

static void calls_clear(void) {
	char path[512];
	snprintf(path, sizeof(path), "%s/calls", dir);
	remove(path);
}

/* Nothing that changes an interface or the station was run. */
static bool radio_untouched(void) {
	char path[512], line[256];
	snprintf(path, sizeof(path), "%s/calls", dir);
	FILE* f = fopen(path, "r");
	bool ok = true;
	while (f && fgets(line, sizeof(line), f)) {
		if (strstr(line, " down") || strstr(line, "flush") || strstr(line, "set type") ||
		    strstr(line, "terminate") || strstr(line, " del"))
			ok = false;
	}
	if (f) fclose(f);
	return ok;
}

#define THEIR_AP   "/tmp/DevBridge-hotspot/ap.conf"
#define THEIR_DHCP "/tmp/DevBridge-hotspot/dhcp.conf"
#define OUR_AP     "/tmp/netplay_hostapd.conf"
#define OUR_DHCP   "/tmp/netplay_udhcpd.conf"
#define OUR_WPA    "/tmp/netplay_apwpa.conf"
#define OUR_PID    "/tmp/netplay_apwpa.pid"

static void their_ap_survives(const char* tag, int op) {
	char err[160] = "";
	pid_t ap = daemon_up("hostapd", THEIR_AP), dhcp = daemon_up("udhcpd", THEIR_DHCP);
	/* Left by an earlier ad hoc session, naming the interface they now use. */
	FILE* f = fopen(OUR_AP, "w");
	if (f) { fputs("interface=devbridge-ap\n", f); fclose(f); }
	pak("Netplay-Beta");
	calls_clear();
	switch (op) {
	case 0: NS_hotspotStop(); break;              /* host wifi, a failed arm */
	case 1: NS_endSession(); break;
	case 2: NS_disarm(); break;
	case 3: NS_wifiRestore(); break;
	case 4: CHECK(!NS_hotspotStart("netplay-TEST", NS_ADHOC_PSK, err, sizeof(err)), "hosted over it");
	        CHECK(err[0], "no reason given"); break;
	case 5: CHECK(!NS_hotspotJoin("netplay-TEST", NS_ADHOC_PSK, err, sizeof(err)), "joined over it");
	        CHECK(err[0], "no reason given"); break;
	case 6: CHECK(!NS_wifiPowerSaveReload(true, err, sizeof(err)), "reloaded the driver under it"); break;
	case 7: hotspot_running = true;               /* our AP died, theirs took the interface */
	        snprintf(ns_ap_if, sizeof(ns_ap_if), "devbridge-ap");
	        NS_hotspotStop(); break;
	}
	CHECK(alive(ap), "their hostapd was stopped");
	CHECK(alive(dhcp), "their udhcpd was stopped");
	CHECK(radio_untouched(), "the radio was changed");
	down(ap);
	down(dhcp);
	remove(OUR_AP);
}

static void ours_stops(const char* tag, const char* install) {
	pid_t ap = daemon_up("hostapd", OUR_AP), dhcp = daemon_up("udhcpd", OUR_DHCP);
	pak(install);
	CHECK(hotspot_processes_alive(), "our AP was not found");
	NS_hotspotStop();
	CHECK(!alive(ap), "our hostapd kept running");
	CHECK(!alive(dhcp), "our udhcpd kept running");
	down(ap);
	down(dhcp);
}

static void ours_resets_interface(void) {
	const char* tag = "beta, reset";
	pid_t ap = daemon_up("hostapd", OUR_AP), dhcp = daemon_up("udhcpd", OUR_DHCP);
	pak("Netplay-Beta");
	snprintf(ns_ap_if, sizeof(ns_ap_if), "wlan1");
	calls_clear();
	NS_hotspotStop();
	CHECK(!radio_untouched(), "our own interface was not reset");
	down(ap);
	down(dhcp);
}

static void ours_beside_theirs(void) {
	const char* tag = "beta, both";
	pid_t ours = daemon_up("hostapd", OUR_AP);
	pid_t theirs = daemon_up("udhcpd", THEIR_DHCP);
	pak("Netplay-Beta");
	NS_hotspotStop();
	CHECK(!alive(ours), "our hostapd kept running");
	CHECK(alive(theirs), "their udhcpd was stopped");
	down(ours);
	down(theirs);
}

static void stale_supplicant_pid(void) {
	const char* tag = "beta, stale pid";
	pid_t wpa = daemon_up("wpa_supplicant", THEIR_AP);
	FILE* f = fopen(OUR_PID, "w");
	if (f) { fprintf(f, "%d\n", (int)wpa); fclose(f); }
	pak("Netplay-Beta");
	CHECK(!ap_supplicant_pid(), "took their supplicant for ours");
	down(wpa);
	wpa = daemon_up("wpa_supplicant", OUR_WPA);
	f = fopen(OUR_PID, "w");
	if (f) { fprintf(f, "%d\n", (int)wpa); fclose(f); }
	CHECK(ap_supplicant_pid() == wpa, "did not find our supplicant");
	down(wpa);
	remove(OUR_PID);
}

static void release_unchanged(void) {
	const char* tag = "release";
	pid_t ap = daemon_up("hostapd", THEIR_AP);
	pak("Netplay");
	CHECK(hotspot_processes_alive(), "no longer goes by name");
	NS_hotspotStop();
	CHECK(!alive(ap), "the Beta rule leaked into a release install");
	down(ap);
}

/* Process 1 is the test's own script only inside its namespace. */
static bool isolated(void) {
	char buf[256] = "";
	FILE* f = fopen("/proc/1/cmdline", "r");
	if (!f) return false;
	size_t n = fread(buf, 1, sizeof(buf) - 1, f);
	fclose(f);
	for (size_t i = 0; i < n; i++) if (!buf[i]) buf[i] = ' ';
	return strstr(buf, "test-hotspot-owner.sh") != NULL;
}

int main(int argc, char** argv) {
	if (argc != 2 || !isolated()) {
		fprintf(stderr, "run through testing/test-hotspot-owner.sh\n");
		return 2;
	}
	dir = argv[1];
	setvbuf(stdout, NULL, _IONBF, 0);
	static const char* const op[] = {
		"beta, host wifi", "beta, end", "beta, off", "beta, restore",
		"beta, host adhoc", "beta, join adhoc", "beta, reload", "beta, stale interface",
	};
	for (int i = 0; i < (int)(sizeof(op) / sizeof(op[0])); i++) their_ap_survives(op[i], i);
	ours_stops("beta, own AP", "Netplay-Beta");
	ours_stops("beta .pak, own AP", "Netplay-Beta.pak");
	ours_stops("release, own AP", "Netplay");
	ours_resets_interface();
	ours_beside_theirs();
	stale_supplicant_pid();
	release_unchanged();
	printf(failed ? "hotspot owner: %d failed\n" : "hotspot owner: passed\n", failed);
	return failed != 0;
}
