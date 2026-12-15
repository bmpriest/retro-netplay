#include "../shim/build_stamp.h"   /* netplay-build:<commit>, for the release check */
#include "netsetup.h"
#include "sessionlink.h"
#include "engines.h"
#include "usbnet.h"
#include "netplay_features.h"

#include <limits.h>
#include <arpa/inet.h>
#include <ctype.h>
#include <dlfcn.h>
#include <dirent.h>
#ifndef NETPLAY_ANDROID
#include <gnu/libc-version.h>
#endif
#include <errno.h>
#include <fcntl.h>
#include <netinet/in.h>
#include <poll.h>
#include <signal.h>
#include <stdarg.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <strings.h>
#include <sys/socket.h>
#include <sys/stat.h>
#include <sys/time.h>
#include <sys/wait.h>
#include <time.h>
#include <unistd.h>

#define DISCOVERY_PORT  55438
#define DISCOVERY_MAGIC 0x4E504C4BU /* 'NPLK' - same family as the link */
#define ANNOUNCE_MS     500
/* A host that has missed a dozen announcements has gone: it ended the session,
 * moved network or powered off. Long enough for broadcasts a power-saving radio
 * delays, short enough that the Join list does not offer it for long. */
#define PEER_EXPIRE_MS  6000

typedef struct __attribute__((packed)) {
	uint32_t magic;
	uint32_t version;
	uint32_t mode;
	uint32_t hotspot;
	char     platform[16];
	char     ssid[NS_SSID_LEN];
	char     psk[NS_PSK_LEN];
} NS_Announce;

/* Version 2 adds the session protocol and the host's nickname. It is sent
 * after a version 1 packet each time, because older builds accept only a
 * packet of exactly sizeof(NS_Announce). */
typedef struct __attribute__((packed)) {
	NS_Announce v1;
	uint32_t protocol;
	char     nick[NS_NICK_LEN];
} NS_Announce2;

/* Version 3 adds the host's netplay features (shim/netplay_features.h). Sent
 * as a third packet, after the other two, and it starts with a whole version
 * 2 packet: a build before it receives into a version 2 buffer, so the
 * datagram arrives cut to that size and reads as one more version 2 - the
 * same fields again. A host whose version 3 never arrives is a legacy build.
 * docs/compatibility.md. */
typedef struct __attribute__((packed)) {
	NS_Announce2 v2;
	uint32_t features;
} NS_Announce3;

static NS_Protocol arm_protocol = NS_PROTO_LINKPLAY;
static NS_Protocol announce_protocol = NS_PROTO_LINKPLAY;
static char announce_nick[NS_NICK_LEN];

static char ns_platform[16] = "tg5040";
static bool engine_own_core(const char* tag, char* core, int len);
static char ns_pak[256];
static char ns_state[256];
static char ns_sd[128] = "/mnt/SDCARD";

static int announce_fd = -1;
static int discover_fd = -1;
static struct timeval last_announce;
static NS_Mode announce_mode = NS_MODE_NETPLAY;
static char announce_ssid[NS_SSID_LEN];
static char announce_psk[NS_PSK_LEN];
static bool hotspot_running;   /* we are serving the ad hoc network */
static bool joined_hotspot;    /* we moved our client stack onto someone's */
static char ns_ap_if[64];      /* interface hostapd was given, for teardown */
static char joined_ssid[NS_SSID_LEN];  /* recorded into the session so the */
static char joined_psk[NS_PSK_LEN];    /* launch stub can rejoin per game */
static NS_ProgressFn ns_progress;      /* lets the UI animate a blocking join */
static bool file_exists(const char* p);
static void ns_log(const char* fmt, ...);
static bool hotspot_processes_alive(void);
static bool is_beta_pak(void);
static bool ap_hostapd_alive(void);
static bool foreign_hotspot(void);

/* Everything that differs per platform lives in launcher/wifi-platform.sh, and
 * this is how the app reaches it.
 *
 * A second copy of that table here would be the obvious alternative and is the
 * wrong one: the launcher scripts need identical answers on every launch, and
 * two tables in two languages drift silently - which is the class of bug this
 * whole change exists to remove. What stays inline below is only what does not
 * vary: `ip addr/link`, `killall wpa_supplicant`, and the AP-side `iw` calls,
 * which are meaningful exactly on the platforms that can host at all.
 *
 * Cost is one short-lived shell per call, against `system()` calls this code
 * already makes everywhere; the hottest caller polls once per second. */
static int wifi_plat(const char* fmt, ...) {
	char args[320];
	va_list ap;
	va_start(ap, fmt);
	vsnprintf(args, sizeof(args), fmt, ap);
	va_end(ap);

	char cmd[1024];
	snprintf(cmd, sizeof(cmd),
	         "SDCARD_PATH='%s' PLATFORM='%s' SYSTEM_PATH='%s/.system/%s' "
	         "sh '%s/launcher/wifi-platform.sh' %s",
	         ns_sd, ns_platform, ns_sd, ns_platform, ns_pak, args);
	return system(cmd);
}

/* First line of the helper's output, trimmed. Empty string when it says
 * nothing, which every caller treats as "no answer" rather than an error. */
static void wifi_plat_out(char* out, int len, const char* fmt, ...) {
	out[0] = '\0';

	char args[320];
	va_list ap;
	va_start(ap, fmt);
	vsnprintf(args, sizeof(args), fmt, ap);
	va_end(ap);

	char cmd[1024];
	snprintf(cmd, sizeof(cmd),
	         "SDCARD_PATH='%s' PLATFORM='%s' SYSTEM_PATH='%s/.system/%s' "
	         "sh '%s/launcher/wifi-platform.sh' %s 2>/dev/null",
	         ns_sd, ns_platform, ns_sd, ns_platform, ns_pak, args);
	FILE* f = popen(cmd, "r");
	if (!f) return;
	if (fgets(out, len, f)) {
		char* nl = strpbrk(out, "\r\n");
		if (nl) *nl = '\0';
	}
	pclose(f);
}

/* Ad hoc credentials arrive from Wi-Fi scans and LAN announcements, which any
 * nearby device can forge, and end up in shell commands, supplicant/hostapd
 * configs and the session file. Only the shapes Netplay itself generates are
 * accepted: "netplay-" plus letters and digits, and an alphanumeric passphrase.
 * Anything else (quotes, newlines, shell syntax) is dropped at the boundary. */
static bool alnum_run(const char* s, size_t min, size_t max) {
	size_t n = 0;
	for (; s[n]; n++)
		if (!isalnum((unsigned char)s[n])) return false;
	return n >= min && n <= max;
}

static bool valid_with_prefix(const char* ssid, const char* prefix) {
	size_t n = strlen(prefix);
	return !strncmp(ssid, prefix, n) && ssid[n] == '-' &&
	       alnum_run(ssid + n + 1, 1, NS_SSID_LEN - n - 2);
}

bool NS_validAdhocSsid(const char* ssid) {
	return ssid && (valid_with_prefix(ssid, NS_ADHOC_PREFIX) ||
	                valid_with_prefix(ssid, NS_DIRECT_PREFIX));
}

bool NS_isAdhocName(const char* ssid) {
	return ssid && (!strncmp(ssid, NS_ADHOC_PREFIX "-", sizeof(NS_ADHOC_PREFIX)) ||
	                !strncmp(ssid, NS_DIRECT_PREFIX "-", sizeof(NS_DIRECT_PREFIX)));
}

void NS_hotspotHost(const char* ssid, char* out, int len) {
	struct in_addr a;
	wifi_plat_out(out, len, "gateway");
	if (out[0] && inet_pton(AF_INET, out, &a) == 1) return;
	bool direct = ssid && !strncmp(ssid, NS_DIRECT_PREFIX "-", sizeof(NS_DIRECT_PREFIX));
	snprintf(out, len, "%s", direct ? NS_DIRECT_HOST_IP : NS_HOTSPOT_HOST_IP);
}

bool NS_validAdhocPsk(const char* psk) {
	return psk && alnum_run(psk, 8, NS_PSK_LEN - 1);
}

/* The network this device is on, from the platform helper. */
bool NS_wifiSSID(char* out, int len) {
	if (!out || len <= 0) return false;
	out[0] = '\0';
	wifi_plat_out(out, len, "assoc-ssid");
	out[strcspn(out, "\r\n")] = '\0';
	return out[0] != '\0';
}

/* Associated to this SSID, or to anything when ssid is NULL. */
static bool wifi_associated(const char* ssid) {
	if (ssid && ssid[0]) return wifi_plat("assoc '%s'", ssid) == 0;
	return wifi_plat("assoc") == 0;
}

//////////////////////////////////////////////////////////////////////////////
// environment
//////////////////////////////////////////////////////////////////////////////

void NS_init(void) {
	const char* p = getenv("PLATFORM");
	if (p && p[0]) snprintf(ns_platform, sizeof(ns_platform), "%s", p);

	const char* sd = getenv("SDCARD_PATH");
	if (sd && sd[0]) snprintf(ns_sd, sizeof(ns_sd), "%s", sd);

	snprintf(ns_pak, sizeof(ns_pak), "%s/Tools/%s/Netplay.pak", ns_sd, ns_platform);
	snprintf(ns_state, sizeof(ns_state), "%s/.userdata/shared/Netplay", ns_sd);
	/* Where another firmware keeps the app and its state (spruce: App/Netplay,
	 * Saves/netplay); its launcher says so. */
	const char* pak = getenv("NETPLAY_PAK");
	if (pak && pak[0]) snprintf(ns_pak, sizeof(ns_pak), "%s", pak);
	const char* state = getenv("NETPLAY_STATE");
	if (state && state[0]) snprintf(ns_state, sizeof(ns_state), "%s", state);

	/* Updates replace the pak directory, so no user preference or recovery
	 * record may live underneath it. Migrate files from the historical location
	 * without overwriting anything already present in the shared directory. */
	char shared[256];
	snprintf(shared, sizeof(shared), "%s/.userdata/shared", ns_sd);
	mkdir(shared, 0777);
	mkdir(ns_state, 0777);
	char legacy[320];
	snprintf(legacy, sizeof(legacy), "%s/state", ns_pak);
	DIR* dir = opendir(legacy);
	if (dir) {
		struct dirent* entry;
		while ((entry = readdir(dir))) {
			if (!strcmp(entry->d_name, ".") || !strcmp(entry->d_name, "..")) continue;
			char old_path[512], new_path[512];
			snprintf(old_path, sizeof(old_path), "%s/%s", legacy, entry->d_name);
			if (!strcmp(entry->d_name, "harness-backup")) {
				snprintf(new_path, sizeof(new_path), "%s/netplay-harness", ns_state);
				mkdir(new_path, 0777);
				snprintf(new_path, sizeof(new_path), "%s/netplay-harness/session-backups", ns_state);
			} else {
				snprintf(new_path, sizeof(new_path), "%s/%s", ns_state, entry->d_name);
			}
			if (!file_exists(new_path)) rename(old_path, new_path);
		}
		closedir(dir);
	}
	char old_conf[320], new_conf[320];
	snprintf(old_conf, sizeof(old_conf), "%s/session.conf", ns_pak);
	snprintf(new_conf, sizeof(new_conf), "%s/session.conf", ns_state);
	if (!file_exists(new_conf) && file_exists(old_conf)) rename(old_conf, new_conf);
}

const char* NS_platform(void) { return ns_platform; }
const char* NS_pakPath(void)  { return ns_pak; }
const char* NS_sdPath(void)   { return ns_sd; }
const char* NS_statePath(void) { return ns_state; }

/* The running cable daemon's pid, or 0. The pid file alone is not enough: a
 * daemon killed with SIGKILL leaves it (and a status saying "up") behind. */
static long cable_pid(void) {
	char path[512], pid_text[32];
	snprintf(path, sizeof(path), "%s/%s", ns_state, CP_PID_FILE);
	FILE* f = fopen(path, "r");
	if (!f) return 0;
	bool pid_ok = fgets(pid_text, sizeof(pid_text), f) != NULL;
	fclose(f);
	if (!pid_ok) return 0;
	char* end;
	long pid = strtol(pid_text, &end, 10);
	if (pid <= 1 || (*end && *end != '\n') || kill((pid_t)pid, 0) != 0) return 0;
	char proc[64], command[256];
	snprintf(proc, sizeof(proc), "/proc/%ld/cmdline", pid);
	f = fopen(proc, "r");
	if (!f) return 0;
	size_t cmd_len = fread(command, 1, sizeof(command) - 1, f);
	fclose(f);
	command[cmd_len] = '\0';
	return strstr(command, "netplay-cable.elf") ? pid : 0;
}

/* The live daemon's status record, parsed. */
static bool cable_status(CP_Status* s) {
	char path[512], body[CP_STATUS_MAX + 1];
	if (!cable_pid()) return false;
	snprintf(path, sizeof(path), "%s/%s", ns_state, CP_STATUS_FILE);
	FILE* f = fopen(path, "r");
	if (!f) return false;
	size_t n = fread(body, 1, sizeof(body), f);
	bool complete = feof(f) && n < sizeof(body);
	fclose(f);
	if (!complete) return false;
	body[n] = '\0';
	return cp_status_parse(body, s);
}

bool NS_cablePeer(char* out, int len) {
	if (!out || len <= 0) return false;
	out[0] = '\0';
	CP_Status s;
	struct in_addr addr;
	if (!cable_status(&s) || !cp_status_link_ready(&s) ||
	    strcmp(s.iface, CP_IFACE_NAME) ||
	    inet_pton(AF_INET, s.peer, &addr) != 1 ||
	    inet_pton(AF_INET, s.ip, &addr) != 1 ||
	    !strcmp(s.ip, s.peer) || strlen(s.peer) >= (size_t)len) return false;
	snprintf(out, len, "%s", s.peer);
	return true;
}

static void cable_executable(char* out, int len) {
	snprintf(out, len, "%s/bin/%s/netplay-cable.elf", ns_pak, ns_platform);
}

static bool dir_exists(const char* p) {
	struct stat st;
	return stat(p, &st) == 0 && S_ISDIR(st.st_mode);
}

/* The Brick, and (experimental) H700 devices with the same two controllers:
 * a host-only 5200000.ehci1 and one device port on 5100000 (the RG35XXH, its
 * "OTG"-labelled port and its main port). Other devices are probed per model
 * before they are offered (docs/analysis/usb-cable-plan.md, phase 7). */
/* Which sockets to join, said for this device. On H700 the cable must make it
 * the USB host (see usbnet.c, cp_gadget_unsafe): its "OTG" port, which is
 * host-only, to the other device's bottom socket. Its main port has power on it
 * when the cable is the wrong way round - or a charger is plugged in, so the
 * hint says "if". */
const char* NS_cablePortHint(void) {
	if (strcmp(ns_platform, "h700"))
		return "Join one device's top socket to the other's bottom socket.";
	char online[4] = "";
	FILE* f = fopen("/sys/class/power_supply/axp2202-usb/online", "r");
	if (f) { if (!fgets(online, sizeof(online), f)) online[0] = '\0'; fclose(f); }
	if (online[0] == '1')
		return "This device's main port has power on it. If that is the cable, turn it round: "
		       "this device's OTG port to the other device's bottom socket.";
	return "Join this device's OTG port to the other device's bottom socket.";
}

bool NS_canCable(void) {
	char exe[600];
	cable_executable(exe, sizeof(exe));
	if (access(exe, X_OK) != 0 || access("/dev/net/tun", R_OK | W_OK) != 0) return false;
	if (!strcmp(ns_platform, "tg5040"))
		return dir_exists("/sys/kernel/config/usb_gadget/g1/functions/ffs.adb") &&
		       dir_exists("/sys/class/udc/5100000.udc-controller");
	/* An H700 is only ever the USB host, on the host-only controller the
	 * daemon knows; a model without it has no cable to offer. */
	if (!strcmp(ns_platform, "h700"))
		return dir_exists("/sys/bus/platform/devices/5200000.ehci1-controller");
	return false;
}

bool NS_cableRunning(void) { return cable_pid() != 0; }

/* The daemon, run to completion with the session's environment: --stop and
 * --repair. */
static int cable_command(const char* arg) {
	char exe[600], cmd[1400];
	cable_executable(exe, sizeof(exe));
	if (access(exe, X_OK) != 0) return -1;
	snprintf(cmd, sizeof(cmd),
	         "SDCARD_PATH='%s' PLATFORM='%s' NETPLAY_PAK='%s' NETPLAY_STATE='%s' '%s' %s "
	         ">>'%s/%s' 2>&1",
	         ns_sd, ns_platform, ns_pak, ns_state, exe, arg, ns_state, CP_LOG_FILE);
	return system(cmd);
}

bool NS_cableStart(char* err, int errlen) {
	if (cable_pid()) return true;
	if (!NS_canCable()) {
		snprintf(err, errlen, "this device cannot use a USB cable");
		return false;
	}
	char exe[600];
	cable_executable(exe, sizeof(exe));

	pid_t pid = fork();
	if (pid < 0) {
		snprintf(err, errlen, "could not start the cable link");
		return false;
	}
	if (pid == 0) {
		/* Detached like the broker: the link outlives this app, which exits
		 * into the game. */
		setsid();
		char log_path[512];
		snprintf(log_path, sizeof(log_path), "%s/%s", ns_state, CP_LOG_FILE);
		int log_fd = open(log_path, O_WRONLY | O_CREAT | O_APPEND, 0644);
		int null_fd = open("/dev/null", O_RDONLY);
		if (null_fd >= 0) { dup2(null_fd, STDIN_FILENO); close(null_fd); }
		if (log_fd >= 0) {
			dup2(log_fd, STDOUT_FILENO);
			dup2(log_fd, STDERR_FILENO);
			if (log_fd > STDERR_FILENO) close(log_fd);
		}
		long max_fd = sysconf(_SC_OPEN_MAX);
		if (max_fd < 0 || max_fd > 4096) max_fd = 4096;
		for (int fd = STDERR_FILENO + 1; fd < max_fd; fd++) close(fd);
		setenv("SDCARD_PATH", ns_sd, 1);
		setenv("PLATFORM", ns_platform, 1);
		setenv("NETPLAY_PAK", ns_pak, 1);
		setenv("NETPLAY_STATE", ns_state, 1);
		execl(exe, exe, "--role", "auto", (char*)NULL);
		_exit(127);
	}

	/* Up once it has published a status; bringing the gadget up takes ~1 s. */
	for (int i = 0; i < 50; i++) {
		usleep(100 * 1000);
		CP_Status st;
		if (cable_status(&st)) {
			if (st.state == CP_STATE_FAILED) break;
			if (st.state == CP_STATE_WAIT || st.state == CP_STATE_UP) {
				ns_log("cable link started (pid %d)\n", (int)pid);
				return true;
			}
		}
		int status;
		if (waitpid(pid, &status, WNOHANG) == pid) break;
	}
	char detail[96] = "";
	NS_cableState(detail, sizeof(detail));
	snprintf(err, errlen, "cable link did not start%s%s", detail[0] ? ": " : "", detail);
	ns_log("%s\n", err);
	NS_cableStop();
	return false;
}

void NS_cableStop(void) {
	char record[512];
	snprintf(record, sizeof(record), "%s/%s", ns_state, CP_RESTORE_FILE);
	if (!cable_pid() && !file_exists(record)) return;
	ns_log("stopping the cable link\n");
	if (cable_command("--stop") != 0) ns_log("cable stop reported a problem; see cable.log\n");
	/* Reap our own child if this process started it. */
	while (waitpid(-1, NULL, WNOHANG) > 0) {}
}

const char* NS_cableState(char* detail, int len) {
	if (detail && len > 0) detail[0] = '\0';
	CP_Status s;
	if (!cable_status(&s)) return "off";
	switch (s.state) {
	case CP_STATE_UP:     return "linked";
	case CP_STATE_FAILED:
		if (detail && len > 0) snprintf(detail, len, "%s", s.error);
		return "failed";
	default:              return "waiting";
	}
}

bool NS_cableRecover(void) {
	char record[512];
	snprintf(record, sizeof(record), "%s/%s", ns_state, CP_RESTORE_FILE);
	if (cable_pid() || !file_exists(record)) return false;
	ns_log("a cable link ended uncleanly; repairing the USB gadget\n");
	return cable_command("--repair") == 0;
}

/* Read the first non-loopback IPv4 from `ip addr`. Cheaper and more portable
 * across these firmwares than getifaddrs, which busybox images vary on. */
bool NS_localIP(char* out, int len) {
	/* Not the cable's point-to-point address: that is not where anyone else
	 * on the network can reach this device. */
	FILE* f = popen("ip -4 addr show 2>/dev/null | grep -oE 'inet [0-9.]+' | grep -v '127\\.' "
	                "| grep -v 'inet 10\\.77\\.0\\.' | head -1 | cut -d' ' -f2", "r");
	if (!f) return false;
	bool ok = false;
	if (fgets(out, len, f)) {
		char* nl = strpbrk(out, "\r\n");
		if (nl) *nl = '\0';
		ok = out[0] != '\0';
	}
	pclose(f);
	return ok;
}

static bool file_exists(const char* p) {
	struct stat st;
	return stat(p, &st) == 0;
}

//////////////////////////////////////////////////////////////////////////////
// wifi power save
//
// The radio parks itself between beacons, which costs tens of milliseconds on
// a link that is otherwise idle - exactly the shape of traffic netplay makes,
// a few bytes per frame. On the Brick this is on by default and shows up as
// input jitter. Off while a session is armed, restored to whatever it was on
// disarm, because leaving it off costs battery.
//////////////////////////////////////////////////////////////////////////////

/* Goes to stderr, which launch.sh redirects into the pak's log. The ad hoc path
 * used to report only through on-screen status, so a failure left nothing to
 * read afterwards and every diagnosis started from scratch. */
/* Wall-clock prefix, "HH:MM:SS.mmm".
 *
 * Wall clock rather than elapsed because the hard bugs here are two-device
 * stories - a host freezing while the client sits in (waiting...), a watchdog
 * counting strikes while the app believes the session ended. Matching stamps
 * across both handhelds' logs and the watchdog's own log is worth more than
 * saving a subtraction, and these devices keep time across power-off.
 *
 * Milliseconds because the interesting gaps are sub-second: the handshake, the
 * state transfer, the dlopen probe.
 *
 * localtime_r is ~222ns against ~1425ns for the write it accompanies, and it is
 * called only when the second changes - so the common case is one gettimeofday.
 */
static void ns_stamp(char* out, int len) {
	struct timeval tv;
	gettimeofday(&tv, NULL);

	static time_t cached_sec = 0;
	static char   cached_hms[32] = "00:00:00";
	if (tv.tv_sec != cached_sec) {
		struct tm tm;
		localtime_r(&tv.tv_sec, &tm);
		strftime(cached_hms, sizeof(cached_hms), "%H:%M:%S", &tm);
		cached_sec = tv.tv_sec;
	}
	snprintf(out, len, "%s.%03d", cached_hms, (int)(tv.tv_usec / 1000));
}

static void ns_log(const char* fmt, ...) {
	char ts[48];
	ns_stamp(ts, sizeof(ts));

	va_list args;
	va_start(args, fmt);
	fprintf(stderr, "[%s] [netplay-app] ", ts);
	vfprintf(stderr, fmt, args);
	va_end(args);
	fflush(stderr);
}

/* popen with a deadline.
 *
 * `iw dev wlan0 scan` can block indefinitely on these radios - it wedged the
 * app on the Join screen with no buttons working, because the read happens on
 * the thread that draws the UI. Nothing shelled out to from a screen may be
 * unbounded. Returns the number of lines read; kills the child on timeout.
 *
 * timeout(1) is not on these images, so the bound is enforced here. popen()
 * cannot be used: pclose() waits for the child, so a hung command blocked the
 * caller after the deadline anyway. The shell runs in its own process group so
 * the kill also reaches whatever it started. */
/* Defined with the join code below; the scan helpers above need it. */
static bool platform_ctrl_dir(char* out, int len);

static int popen_bounded(const char* cmd, int timeout_ms,
                         void (*on_line)(const char*, void*), void* ctx) {
	int fds[2];
	if (pipe(fds) < 0) return -1;
	pid_t pid = fork();
	if (pid < 0) { close(fds[0]); close(fds[1]); return -1; }
	if (pid == 0) {
		setpgid(0, 0);
		dup2(fds[1], STDOUT_FILENO);
		close(fds[0]);
		close(fds[1]);
		execl("/bin/sh", "sh", "-c", cmd, (char*)NULL);
		_exit(127);
	}
	setpgid(pid, pid);  /* also here, so the kill below cannot race the child */
	close(fds[1]);
	int fd = fds[0];

	struct timeval start;
	gettimeofday(&start, NULL);

	char line[512];
	size_t used = 0;
	int lines = 0;
	bool timed_out = false;

	for (;;) {
		struct timeval now;
		gettimeofday(&now, NULL);
		long ms = (now.tv_sec - start.tv_sec) * 1000L
		        + (now.tv_usec - start.tv_usec) / 1000L;
		if (ms > timeout_ms) { timed_out = true; break; }

		struct pollfd p = { .fd = fd, .events = POLLIN };
		int r = poll(&p, 1, (int)(timeout_ms - ms) + 1);
		if (r < 0 && errno == EINTR) continue;
		if (r <= 0) continue;  /* the clock check above ends it */

		char buf[256];
		ssize_t n = read(fd, buf, sizeof(buf));
		if (n < 0 && errno == EINTR) continue;
		if (n <= 0) break;                               /* EOF or error */
		for (ssize_t i = 0; i < n; i++) {
			char c = buf[i];
			if (c == '\n' || used + 1 >= sizeof(line)) {
				line[used] = '\0';
				if (used && on_line) on_line(line, ctx);
				if (used) lines++;
				used = 0;
			} else {
				line[used++] = c;
			}
		}
	}
	if (used) {  /* a last line without a newline */
		line[used] = '\0';
		if (on_line) on_line(line, ctx);
		lines++;
	}
	close(fd);

	if (timed_out) {
		ns_log("command timed out after %dms, killed: %.60s\n", timeout_ms, cmd);
		kill(-pid, SIGKILL);
	}
	while (waitpid(pid, NULL, 0) < 0 && errno == EINTR) {}
	return lines;
}

static void ps_state_path(char* out, int len) {
	snprintf(out, len, "%s/wifi_powersave", ns_state);
}

/* "on" / "off". Empty where the platform has no power-save control at all
 * (H700 has no `iw`), in which case there is nothing to record or restore. */
static bool wifi_powerSaveGet(char* out, int len) {
	wifi_plat_out(out, len, "powersave-get");
	return out[0] != '\0';
}

/* The radio's power save as it is now: 1 saving, 0 not, -1 unknown (no way to
 * ask on this device). Asked at most every 3 s - Settings redraws every frame -
 * unless fresh. */
int NS_wifiPowerSaveState(bool fresh) {
	static time_t when;
	static int cached = -1;
	time_t now = time(NULL);
	if (!fresh && when && now >= when && now - when < 3) return cached;
	char v[16] = "";
	cached = !wifi_powerSaveGet(v, sizeof(v)) ? -1 : !strcmp(v, "on") ? 1 : !strcmp(v, "off") ? 0 : -1;
	when = now;
	return cached;
}

void NS_wifiPowerSaveDisable(void) {
	char prior[16] = "";
	char path[512];
	/* Off by choice: leave the radio as the platform configured it. pre-launch.sh
	 * reads the same key from the settings file for the per-game re-apply. */
	if (!NS_settings()->disable_powersave) return;
	ps_state_path(path, sizeof(path));

	/* Record the prior value once. Re-arming without disarming first must not
	 * overwrite it with the "off" we ourselves set. */
	if (!file_exists(path) && wifi_powerSaveGet(prior, sizeof(prior))) {
		FILE* f = fopen(path, "w");
		if (f) { fprintf(f, "%s\n", prior); fclose(f); }
	}
	wifi_plat("powersave off");
}

bool NS_wifiPowerSaveNeedsReload(void) {
	return wifi_plat("powersave-needs-reload") == 0;
}

bool NS_wifiPowerSaveReload(bool off, char* err, int errlen) {
	/* The reload takes the whole radio down, and on the H700 the AP's wlan1
	 * with it: a hosted session would lose every guest. */
	if (foreign_hotspot()) {
		snprintf(err, errlen, "Another app is hosting a network - the reload would stop it.");
		return false;
	}
	if (hotspot_processes_alive()) {
		snprintf(err, errlen, "End the hosted session first - the reload stops its network.");
		return false;
	}
	ns_log("reloading the wifi driver with power save %s\n", off ? "off" : "on");
	int rc = wifi_plat(off ? "powersave-reload off" : "powersave-reload on");
	if (rc == 0) return true;
	/* 3 is "driver back, no address yet": the supplicant usually finishes on
	 * its own, so power save is off even though WiFi is not quite back.
	 * 4 is "driver back, power save unchanged": WiFi works, the change did
	 * not take. */
	int code = WIFEXITED(rc) ? WEXITSTATUS(rc) : -1;
	bool reloaded = code == 3;
	snprintf(err, errlen, reloaded    ? "Driver reloaded - WiFi is still reconnecting."
	                      : code == 4 ? "The WiFi driver did not take the change."
	                                  : "Could not reload the WiFi driver - reboot to recover.");
	ns_log("wifi driver reload exited %d\n", code);
	return reloaded && NS_wifiPowerSaveNeedsReload() != off;
}

bool NS_wifiPowerSaveRadio(bool on) {
	return wifi_plat(on ? "powersave on" : "powersave off") == 0;
}

void NS_wifiPowerSaveRestore(void) {
	char path[512];
	ps_state_path(path, sizeof(path));

	FILE* f = fopen(path, "r");
	if (f) {
		char prior[16] = "";
		if (fgets(prior, sizeof(prior), f)) {
			char* nl = strpbrk(prior, "\r\n");
			if (nl) *nl = '\0';
			if (!strcmp(prior, "on")) wifi_plat("powersave on");
		}
		fclose(f);
		remove(path);
	}
}

//////////////////////////////////////////////////////////////////////////////
// settings
//////////////////////////////////////////////////////////////////////////////

const char* const NS_INST_CORE[NS_INST_CORES] = { "gambatte", "mgba" };

/* Executable sharing is frozen and therefore defaults off. Compatibility cores
 * are local, pinned artifacts and are the safe default fallback. */
static NS_Settings ns_set = {
	.share_cores   = false,
	.compatibility_cores = true,
	.force_compatibility = false,
	.hybrid_network = true,
	.verbose_logs = false,
	.session_save_backups = true,
	.simple_client = false,
	.add_gameswitcher = false,
	.disable_powersave = false,
	.adhoc_switch = false,
	.dsperate = false,
	.drastic = false,
	.status_icon   = NS_ICON_OFF,
	.quick_menu    = false,
	.instanced     = NS_INST_SELECTED,
#ifdef NETPLAY_SPRUCE
	.inst_core     = { true, true },
#else
	.inst_core     = { true, false },
#endif
};
static bool ns_set_loaded = false;

static void settings_path(char* out, int len) {
	snprintf(out, len, "%s/settings", ns_state);
}

/* The status icon watcher follows the setting and the session file on its own
 * once running; this starts it, or stops it and hides the icon, right away. */
void NS_statusIconSync(void) {
#ifdef NETPLAY_SPRUCE
	return;     /* the icon is Varnish's, and Varnish is NextUI's */
#endif
	char cmd[1200];
	snprintf(cmd, sizeof(cmd),
	         "SDCARD_PATH='%s' PLATFORM='%s' NETPLAY_PAK='%s' "
	         "sh '%s/launcher/status-icon.sh' sync >/dev/null 2>&1",
	         ns_sd, ns_platform, ns_pak, ns_pak);
	system(cmd);
}

/* The quick menu runs for as long as the setting is on, armed or not. */
void NS_quickMenuSync(void) {
#ifdef NETPLAY_SPRUCE
	return;
#endif
	char cmd[1200];
	snprintf(cmd, sizeof(cmd),
	         "SDCARD_PATH='%s' PLATFORM='%s' NETPLAY_PAK='%s' "
	         "sh '%s/launcher/quick-menu.sh' sync >/dev/null 2>&1",
	         ns_sd, ns_platform, ns_pak, ns_pak);
	system(cmd);
}

bool NS_varnishInstalled(void) {
#ifdef NETPLAY_SPRUCE
	return false;
#endif
	char path[512];
	snprintf(path, sizeof(path), "%s/Tools/%s/Varnish.pak/varnish", ns_sd, ns_platform);
	return access(path, X_OK) == 0;
}

bool NS_varnishBundled(void) {
	char path[512];
	snprintf(path, sizeof(path), "%s/varnish/%s/varnish", ns_pak, ns_platform);
	return access(path, X_OK) == 0;
}

NS_VarnishState NS_varnishStatus(void) {
#ifdef NETPLAY_SPRUCE
	return NS_VARNISH_UNAVAILABLE;
#endif
	char cmd[1024], line[32] = "";
	snprintf(cmd, sizeof(cmd),
	         "SDCARD_PATH='%s' PLATFORM='%s' NETPLAY_PAK='%s' "
	         "sh '%s/launcher/varnish-install.sh' status 2>/dev/null",
	         ns_sd, ns_platform, ns_pak, ns_pak);
	FILE* f = popen(cmd, "r");
	if (f) {
		if (!fgets(line, sizeof(line), f)) line[0] = '\0';
		pclose(f);
	}
	if (!strncmp(line, "current", 7))  return NS_VARNISH_CURRENT;
	if (!strncmp(line, "outdated", 8)) return NS_VARNISH_OUTDATED;
	if (!strncmp(line, "missing", 7))  return NS_VARNISH_MISSING;
	/* No answer: trust what is on disk rather than offer an install. */
	return NS_varnishInstalled() ? NS_VARNISH_CURRENT : NS_VARNISH_UNAVAILABLE;
}

bool NS_varnishInstall(char* err, int errlen) {
	char cmd[1024], line[160] = "";
	snprintf(cmd, sizeof(cmd),
	         "SDCARD_PATH='%s' PLATFORM='%s' NETPLAY_PAK='%s' "
	         "sh '%s/launcher/varnish-install.sh' install 2>&1",
	         ns_sd, ns_platform, ns_pak, ns_pak);
	FILE* f = popen(cmd, "r");
	if (!f) { snprintf(err, errlen, "Could not run the Varnish installer."); return false; }
	char buf[160];
	while (fgets(buf, sizeof(buf), f)) snprintf(line, sizeof(line), "%s", buf);
	int rc = pclose(f);
	if (rc == 0) return true;
	line[strcspn(line, "\n")] = '\0';
	ns_log("varnish install failed (%d): %s\n", rc, line);
	snprintf(err, errlen, "%s", line[0] ? line : "Varnish could not be installed.");
	return false;
}

/* The 32-bit spruce devices: the A30 (my282) and the Miyoo Mini Flip (my285),
 * which run the same armv7 builds. */
static bool platform_is_32bit(void) {
	return !strcmp(ns_platform, "my282") || !strcmp(ns_platform, "my285");
}

/* The platform whose shim and override cores this device runs. The Mini
 * Flip (my285) ships only its own app binaries and runs the A30's (my282)
 * armv7 shim and paired cores, as the game launcher does
 * (launcher/spruce/retroarch.sh sets NETPLAY_SHIM_PLATFORM). */
static const char* shared_platform(void) {
#ifdef NETPLAY_SPRUCE
	if (!strcmp(ns_platform, "my285")) return "my282";
#endif
	return ns_platform;
}

static const char* compatibility_arch(void) {
	return platform_is_32bit() ? "armv7" : "aarch64";
}

NS_Settings* NS_settings(void) {
	if (!ns_set_loaded) NS_settingsLoad();
	if (!ns_set.rendezvous[0]) snprintf(ns_set.rendezvous, sizeof(ns_set.rendezvous), "%s", NS_RENDEZVOUS_DEFAULT);
	return &ns_set;
}

static bool instanced_core_enabled(const char* core) {
	NS_Settings* settings = NS_settings();
	if (settings->instanced == NS_INST_OFF) return false;
	if (settings->instanced == NS_INST_ALL) return true;
	for (int i = 0; i < NS_INST_CORES; i++)
		if (!strcmp(core, NS_INST_CORE[i])) return settings->inst_core[i];
	return false;
}

void NS_settingsLoad(void) {
	ns_set_loaded = true;              /* set first: a missing file means defaults */

	char path[512];
	settings_path(path, sizeof(path));
	FILE* f = fopen(path, "r");
	if (!f) return;

	char line[160];
	while (fgets(line, sizeof(line), f)) {
		char* nl = strpbrk(line, "\r\n");
		if (nl) *nl = '\0';
		char* eq = strchr(line, '=');
		if (!eq) continue;
		*eq = '\0';
		const char* k = line;
		int v = atoi(eq + 1);

		/* The two text settings first; everything else is a number. */
		if (!strcmp(k, "quick_menu_keys")) {
			snprintf(ns_set.quick_keys, sizeof(ns_set.quick_keys), "%s", eq + 1);
			continue;
		}
		if (!strcmp(k, "quick_menu_label")) {
			snprintf(ns_set.quick_label, sizeof(ns_set.quick_label), "%s", eq + 1);
			continue;
		}
		if (!strcmp(k, "nickname")) {
			snprintf(ns_set.nickname, sizeof(ns_set.nickname), "%.31s", eq + 1);
			NS_sanitizeNickname(ns_set.nickname);
			continue;
		}
		if (!strcmp(k, "ds_core")) {
			const char* v2 = eq + 1;
			snprintf(ns_set.ds_core, sizeof(ns_set.ds_core), "%s",
			         !strcmp(v2, "drastic") || !strcmp(v2, "dsperate") ? v2 : "");
			continue;
		}
		if (!strcmp(k, "rendezvous") || !strcmp(k, "stun")) {
			/* host:port only - the value lands in the session file. */
			char* dst = !strcmp(k, "stun") ? ns_set.stun : ns_set.rendezvous;
			if (strspn(eq + 1, "abcdefghijklmnopqrstuvwxyzABCDEFGHIJKLMNOPQRSTUVWXYZ0123456789.-:/") == strlen(eq + 1))
				snprintf(dst, 128, "%.127s", eq + 1);
			continue;
		}

		if      (!strcmp(k, "share_cores"))   ns_set.share_cores = v != 0;
		else if (!strcmp(k, "compatibility_cores")) ns_set.compatibility_cores = v != 0;
		else if (!strcmp(k, "force_compatibility")) ns_set.force_compatibility = v != 0;
		else if (!strcmp(k, "hybrid_network")) ns_set.hybrid_network = v != 0;
		else if (!strcmp(k, "verbose_logs")) ns_set.verbose_logs = v != 0;
		else if (!strcmp(k, "session_save_backups")) ns_set.session_save_backups = v != 0;
		else if (!strcmp(k, "simple_client")) ns_set.simple_client = v != 0;
		else if (!strcmp(k, "add_gameswitcher")) ns_set.add_gameswitcher = v != 0;
		else if (!strcmp(k, "disable_powersave")) ns_set.disable_powersave = v != 0;
		else if (!strcmp(k, "adhoc_switch")) ns_set.adhoc_switch = v != 0;
		else if (!strcmp(k, "rollback")) ns_set.rollback = v != 0;
		else if (!strcmp(k, "dsperate")) ns_set.dsperate = v != 0;
		else if (!strcmp(k, "drastic")) ns_set.drastic = v != 0;
		else if (!strcmp(k, "status_icon"))
			ns_set.status_icon = (v < 0 || v > NS_ICON_PERSISTENT) ? NS_ICON_OFF : (NS_IconMode)v;
		else if (!strcmp(k, "quick_menu")) ns_set.quick_menu = v != 0;
		else if (!strcmp(k, "host_protocol"))
			ns_set.host_protocol = v == NS_PROTO_RETROARCH ? NS_PROTO_RETROARCH : NS_PROTO_LINKPLAY;
		else if (!strcmp(k, "instanced"))
			ns_set.instanced = (v < 0 || v > NS_INST_SELECTED) ? NS_INST_OFF : (NS_InstMode)v;
		else {
			for (int i = 0; i < NS_INST_CORES; i++) {
				char key[64];
				snprintf(key, sizeof(key), "inst_%s", NS_INST_CORE[i]);
				if (!strcmp(k, key)) ns_set.inst_core[i] = v != 0;
			}
		}
	}
	fclose(f);
	if (ns_set.instanced == NS_INST_OFF)
		for (int i = 0; i < NS_INST_CORES; i++) ns_set.inst_core[i] = false;
	else if (ns_set.instanced == NS_INST_ALL)
		for (int i = 0; i < NS_INST_CORES; i++) ns_set.inst_core[i] = true;
	/* The testing override is a stronger form of using packaged cores. Keep old
	 * or hand-edited settings internally coherent rather than showing an
	 * impossible Force=Yes / Use=No combination. */
	if (ns_set.force_compatibility) ns_set.compatibility_cores = true;
}

void NS_settingsSave(void) {
	char path[512], tmp[540];
	settings_path(path, sizeof(path));
	snprintf(tmp, sizeof(tmp), "%s.tmp", path);

	/* Write-then-rename: a half-written settings file read at next launch would
	 * silently reset to defaults, and losing "simple client" mid-session is the
	 * kind of thing nobody would connect back to a power cut. */
	FILE* f = fopen(tmp, "w");
	if (!f) { ns_log("cannot write settings\n"); return; }
	fprintf(f, "share_cores=%d\n",   ns_set.share_cores ? 1 : 0);
	fprintf(f, "compatibility_cores=%d\n", ns_set.compatibility_cores ? 1 : 0);
	fprintf(f, "force_compatibility=%d\n", ns_set.force_compatibility ? 1 : 0);
	fprintf(f, "hybrid_network=%d\n", ns_set.hybrid_network ? 1 : 0);
	fprintf(f, "verbose_logs=%d\n", ns_set.verbose_logs ? 1 : 0);
	fprintf(f, "session_save_backups=%d\n", ns_set.session_save_backups ? 1 : 0);
	fprintf(f, "simple_client=%d\n", ns_set.simple_client ? 1 : 0);
	fprintf(f, "add_gameswitcher=%d\n", ns_set.add_gameswitcher ? 1 : 0);
	fprintf(f, "disable_powersave=%d\n", ns_set.disable_powersave ? 1 : 0);
	fprintf(f, "rollback=%d\n", ns_set.rollback ? 1 : 0);
	fprintf(f, "adhoc_switch=%d\n", ns_set.adhoc_switch ? 1 : 0);
	fprintf(f, "dsperate=%d\n", ns_set.dsperate ? 1 : 0);
	fprintf(f, "drastic=%d\n", ns_set.drastic ? 1 : 0);
	fprintf(f, "ds_core=%s\n", ns_set.ds_core);
	fprintf(f, "status_icon=%d\n", (int)ns_set.status_icon);
	fprintf(f, "quick_menu=%d\n", ns_set.quick_menu ? 1 : 0);
	fprintf(f, "quick_menu_keys=%s\n", ns_set.quick_keys);
	fprintf(f, "quick_menu_label=%s\n", ns_set.quick_label);
	fprintf(f, "nickname=%s\n", ns_set.nickname);
	fprintf(f, "rendezvous=%s\n", ns_set.rendezvous);
	fprintf(f, "stun=%s\n", ns_set.stun);
	fprintf(f, "host_protocol=%d\n", (int)ns_set.host_protocol);
	fprintf(f, "instanced=%d\n",     (int)ns_set.instanced);
	for (int i = 0; i < NS_INST_CORES; i++)
		fprintf(f, "inst_%s=%d\n", NS_INST_CORE[i], ns_set.inst_core[i] ? 1 : 0);
	fclose(f);
	if (rename(tmp, path) != 0) remove(tmp);

#ifdef NETPLAY_SPRUCE
	return;     /* Game Switcher, the icon and the quick menu are NextUI's */
#endif
	/* The redirect and recents view are derived state. Keep them synchronized
	 * immediately so toggling the option never requires a reboot or re-arm. */
	char cmd[1200];
	snprintf(cmd, sizeof(cmd),
	         "SDCARD_PATH='%s' PLATFORM='%s' NETPLAY_PAK='%s' "
	         "sh '%s/launcher/gameswitcher.sh' %s >/dev/null 2>&1",
	         ns_sd, ns_platform, ns_pak, ns_pak,
	         ns_set.add_gameswitcher ? (NS_isArmed() ? "active" : "enable") : "disable");
	system(cmd);
	NS_statusIconSync();
	NS_quickMenuSync();
}

/* The firmware's own copy of a core: NextUI's system cores, or the
 * RetroArch cores spruce launches. 64-bit spruce devices use cores64;
 * the 32-bit A30 (my282) and Mini Flip (my285) ship the same names under
 * cores - their cores64
 * copies are aarch64 files it can never load, and advertising their ELF
 * machine would make a peer think it is talking to a 64-bit device. */
static void system_core_path(const char* core, char* out, int len) {
#if defined(NETPLAY_MUOS)
	/* muOS keeps one core directory for Pickles and RetroArch alike. The link
	 * builds Netplay needs (network Game Link gambatte, gpSP's RFU fixes) are
	 * the pak's, as on Onion, where muOS's own would not do. */
	snprintf(out, len, "/opt/muos/share/core/%s_libretro.so", core);
	if ((!strcmp(core, "mgba") || !strcmp(core, "gambatte") ||
	     !strcmp(core, "gpsp") || !strcmp(core, "tgbdual")) && !file_exists(out))
		snprintf(out, len, "%s/cores/override/%s/%s_libretro.so", ns_pak, ns_platform, core);
#elif defined(NETPLAY_SPRUCE)
	if (platform_is_32bit())
		snprintf(out, len, "%s/RetroArch/.retroarch/cores/%s_libretro.so", ns_sd, core);
	else
		snprintf(out, len, "%s/RetroArch/.retroarch/cores64/%s_libretro.so", ns_sd, core);
#ifdef NETPLAY_ONION
	/* Onion uses the shared ARMv7 builds when the firmware lacks these cores. */
	if ((!strcmp(core, "mgba") || !strcmp(core, "gambatte") ||
	     !strcmp(core, "gpsp") || !strcmp(core, "tgbdual")) && !file_exists(out))
		snprintf(out, len, "%s/cores/override/%s/%s_libretro.so", ns_pak, shared_platform(), core);
#endif
#elif defined(NETPLAY_ANDROID)
	/* The front end links the cores it has at the handhelds' pins here
	 * (Strudel: NetplayEngine.kt); its other cores are not Netplay's builds. */
	snprintf(out, len, "%s/cores/android/%s_libretro.so", ns_pak, core);
#else
	snprintf(out, len, "%s/.system/%s/cores/%s_libretro.so", ns_sd, ns_platform, core);
#endif
}

/* Three places a core can legitimately live: the platform's own directory, the
 * cores this pak ships to replace them, and an EXTRAS pak that bundles its own
 * (which is where mgba is - MGBA.pak, not the system cores dir). */
bool NS_coreInstalled(const char* core) {
	char p[640];
	/* mGBA is intentionally installable from this pak, so its picker remains
	 * available before an SD-card MGBA.pak exists. This path is platform-specific
	 * and therefore also prevents unsupported devices enabling it. */
#ifndef NETPLAY_SPRUCE
	if (!strcmp(core, "mgba")) {
		snprintf(p, sizeof(p), "%s/cores/mgba/%s/MGBA.pak/mgba_libretro.so",
		         ns_pak, ns_platform);
		return file_exists(p);
	}
#endif

	system_core_path(core, p, sizeof(p));
	if (file_exists(p)) return true;

	/* These replacements are selected whenever their ordinary core is requested. */
	if (!strcmp(core, "gambatte") || !strcmp(core, "gpsp")) {
		snprintf(p, sizeof(p), "%s/cores/override/%s/%s_libretro.so", ns_pak, ns_platform, core);
		if (file_exists(p)) return true;
	}

#ifndef NETPLAY_SPRUCE
	char cmd[768];
	snprintf(cmd, sizeof(cmd),
	         "ls '%s/Emus/%s'/*.pak/%s_libretro.so >/dev/null 2>&1", ns_sd, ns_platform, core);
	return system(cmd) == 0;
#else
	return false;
#endif
}

/* Cores the shim drives, as install-stubs.sh's NETPLAY_CORES lists them. */
static const char* const SHIM_CORES[] = {
	"fceumm", "snes9x", "snes9x2005", "mednafen_supafaust",
	"picodrive", "pcsx_rearmed", "gpsp", "gambatte", "armgba",
	"genesis_plus_gx", "gearsystem",
	"arq_gba",   /* armGBA renamed (spruce): see app/engines.c */
};

/* A launch.sh that names the system's core: Netplay's bind-mount wrapper
 * keeps the original beside it as launch.sh.old; a legacy stub (no .old)
 * delegates to NextUI's own pak, so it names nothing here. */
static bool resolve_launcher(const char* path, char* out, int len) {
	FILE* f = fopen(path, "r");
	if (!f) return false;
	char line[256];
	bool ours = false;
	for (int i = 0; i < 4 && fgets(line, sizeof(line), f); i++)
		if (strstr(line, "Installed by Netplay.pak")) ours = true;
	fclose(f);
	if (!ours) { snprintf(out, len, "%s", path); return true; }
	char old[660];
	snprintf(old, sizeof(old), "%s.old", path);
	if (!file_exists(old)) return false;
	snprintf(out, len, "%s", old);
	return true;
}

/* The launch.sh that runs a system: a pak on the card overrides NextUI's own. */
static bool system_launcher(const char* tag, char* out, int len) {
	char p[640];
	snprintf(p, sizeof(p), "%s/Emus/%s/%s.pak/launch.sh", ns_sd, ns_platform, tag);
	if (resolve_launcher(p, out, len)) return true;
	snprintf(p, sizeof(p), "%s/.system/%s/paks/Emus/%s.pak/launch.sh", ns_sd, ns_platform, tag);
	return resolve_launcher(p, out, len);
}

NS_SystemState NS_systemStatus(const char* tag, char* core, int core_len) {
	char path[700], line[256], first[32] = "";
	if (core && core_len) core[0] = '\0';
#ifdef NETPLAY_SPRUCE
	/* spruce keeps the choice in Emu/<TAG>/config.json, per device; its own
	 * resolver answers, through launcher/systems.sh. */
	(void)path;
	char cmd[700];
	snprintf(cmd, sizeof(cmd), "sh '%s/launcher/systems.sh' core '%s' 2>/dev/null", ns_pak, tag);
	FILE* p = popen(cmd, "r");
	if (!p) return NS_SYS_ABSENT;
	if (!fgets(line, sizeof(line), p)) line[0] = '\0';
	pclose(p);
	line[strcspn(line, "\r\n")] = '\0';
	if (!line[0]) return NS_SYS_ABSENT;
	/* A session runs the table's engine, not spruce's pick, where it has one. */
	if (engine_own_core(tag, line, sizeof(line))) {
		if (core && core_len) snprintf(core, core_len, "%s", line);
		return NS_SYS_READY;
	}
	if (core && core_len) snprintf(core, core_len, "%s", line);
	for (size_t i = 0; i < sizeof(SHIM_CORES) / sizeof(SHIM_CORES[0]); i++)
		if (!strcmp(line, SHIM_CORES[i])) return NS_SYS_READY;
	return NS_SYS_PRESENT;
#endif
	if (!system_launcher(tag, path, sizeof(path))) return NS_SYS_ABSENT;
	FILE* f = fopen(path, "r");
	if (!f) return NS_SYS_ABSENT;
	/* EMU_EXE=name, at the top level (arm64) or inside a case over EMU_TAG
	 * (my282), so anywhere on the line - as install-stubs.sh matches it. */
	NS_SystemState state = NS_SYS_PRESENT;
	while (state != NS_SYS_READY && fgets(line, sizeof(line), f)) {
		char* at = strstr(line, "EMU_EXE=");
		if (!at) continue;
		char name[32];
		int n = 0;
		for (at += 8; n < (int)sizeof(name) - 1 && (isalnum((unsigned char)*at) || *at == '_'); at++)
			name[n++] = *at;
		name[n] = '\0';
		if (!n) continue;
		if (!first[0]) snprintf(first, sizeof(first), "%s", name);
		for (size_t i = 0; i < sizeof(SHIM_CORES) / sizeof(SHIM_CORES[0]); i++) {
			if (strcmp(name, SHIM_CORES[i])) continue;
			snprintf(first, sizeof(first), "%s", name);
			state = NS_SYS_READY;
			break;
		}
	}
	fclose(f);
	if (core && core_len) snprintf(core, core_len, "%s", first);
	return state;
}

/* pak-manage.sh's kind argument, and how an error names the pak. */
static const char* const PAK_KIND[NS_PAK_COUNT] = { "mgba", "dsp", "nds" };
static const char* const PAK_DIR[NS_PAK_COUNT]  = { "MGBA.pak", "DSP.pak", "NDS.pak" };
static const char* const PAK_NAME[NS_PAK_COUNT] = { "mGBA", "DSP", "NDS" };

bool NS_pakAvailable(NS_ManagedPak pak) {
	if (pak < 0 || pak >= NS_PAK_COUNT) return false;
	char p[640];
	snprintf(p, sizeof(p), "%s/cores/%s/%s/%s/launch.sh", ns_pak, PAK_KIND[pak], ns_platform, PAK_DIR[pak]);
	return file_exists(p);
}

static bool pak_helper(NS_ManagedPak pak, const char* args, char* err, int errlen) {
	char cmd[1280];
	snprintf(cmd, sizeof(cmd),
	         "SDCARD_PATH='%s' PLATFORM='%s' NETPLAY_PAK='%s' NETPLAY_STATE='%s' "
	         "sh '%s/launcher/pak-manage.sh' %s %s >/tmp/netplay-pak-result 2>&1",
	         ns_sd, ns_platform, ns_pak, ns_state, ns_pak, PAK_KIND[pak], args);
	int rc = system(cmd);
	if (rc == 0) return true;
	if (err && errlen) {
		FILE* f = fopen("/tmp/netplay-pak-result", "r");
		if (f && fgets(err, errlen, f)) {
			char* nl = strpbrk(err, "\r\n"); if (nl) *nl = '\0';
		} else snprintf(err, errlen, "%s file operation failed.", PAK_NAME[pak]);
		if (f) fclose(f);
	}
	return false;
}

bool NS_pakStatus(NS_ManagedPak pak, NS_PakStatus* out) {
	if (!out) return false;
	memset(out, 0, sizeof(*out));
	if (!pak_helper(pak, "status", NULL, 0)) return false;
	FILE* f = fopen("/tmp/netplay-pak-result", "r");
	if (!f) return false;
	char line[160];
	while (fgets(line, sizeof(line), f)) {
		char* nl = strpbrk(line, "\r\n"); if (nl) *nl = '\0';
		char* eq = strchr(line, '='); if (!eq) continue;
		*eq++ = '\0';
		if (!strcmp(line, "installed")) out->installed = atoi(eq) != 0;
		else if (!strcmp(line, "managed")) out->managed = atoi(eq) != 0;
		else if (!strcmp(line, "missing")) out->missing = atoi(eq) != 0;
		else if (!strcmp(line, "mismatch")) out->mismatch = atoi(eq) != 0;
		else if (!strcmp(line, "mismatch_ignored")) out->mismatch_ignored = atoi(eq) != 0;
		else if (!strcmp(line, "base_installed")) out->base_installed = atoi(eq) != 0;
		else if (!strcmp(line, "unsupported")) out->unsupported = atoi(eq) != 0;
		else if (!strcmp(line, "base_bundled")) out->base_bundled = atoi(eq) != 0;
		else if (!strcmp(line, "present")) out->present = atoi(eq) != 0;
		else if (!strcmp(line, "backup")) out->has_backup = atoi(eq) != 0;
		else if (!strcmp(line, "upstream")) out->upstream = atoi(eq) != 0;
		else if (!strcmp(line, "backup_date")) snprintf(out->backup_date, sizeof(out->backup_date), "%s", eq);
	}
	fclose(f);
	return true;
}

bool NS_pakInstall(NS_ManagedPak pak, char* err, int errlen) { return pak_helper(pak, "install", err, errlen); }
bool NS_pakIgnoreMismatch(NS_ManagedPak pak, char* err, int errlen) { return pak_helper(pak, "ignore", err, errlen); }
bool NS_pakRemove(NS_ManagedPak pak, char* err, int errlen) { return pak_helper(pak, "remove", err, errlen); }
bool NS_pakRestore(NS_ManagedPak pak, bool restore_pak, bool saves, bool states, char* err, int errlen) {
	char args[64];
	snprintf(args, sizeof(args), "restore %d %d %d", restore_pak ? 1 : 0, saves ? 1 : 0, states ? 1 : 0);
	return pak_helper(pak, args, err, errlen);
}

//////////////////////////////////////////////////////////////////////////////
// core manifest
//////////////////////////////////////////////////////////////////////////////

/* Cores the shim can drive. Kept in step with NETPLAY_CORES in the launcher
 * scripts; a core absent here is simply never offered for sharing. */
static const char* MANIFEST_CORES[] = {
	"fceumm", "picodrive", "snes9x", "snes9x2005", "gambatte", "gpsp",
	"mgba", "mednafen_supafaust", "pcsx_rearmed", "armgba",
	"genesis_plus_gx", "gearsystem",
};

uint32_t NS_runtimeGlibc(void) {
#ifdef NETPLAY_ANDROID
	return 0;   /* Bionic: no glibc, and Android's cores need none */
#else
	const char* v = gnu_get_libc_version();
	unsigned maj = 0, min = 0;
	if (v && sscanf(v, "%u.%u", &maj, &min) == 2) return maj * 1000 + min;
	return 0;
#endif
}

/* CRC32, size, ELF machine and glibc floor in one pass - the file is a few MB
 * and reading it four times would be four times the SD card wear. */
static bool scan_core_file(const char* path, NS_CoreInfo* out) {
	FILE* f = fopen(path, "rb");
	if (!f) return false;

	static uint32_t table[256];
	static int built = 0;
	if (!built) {
		for (uint32_t i = 0; i < 256; i++) {
			uint32_t c = i;
			for (int k = 0; k < 8; k++) c = (c & 1) ? 0xEDB88320u ^ (c >> 1) : c >> 1;
			table[i] = c;
		}
		built = 1;
	}

	uint32_t crc = 0xFFFFFFFFu, best_glibc = 0;
	size_t total = 0;
	uint16_t machine = 0;
	char buf[16384];
	char tail[32];
	size_t taillen = 0;
	size_t n;

	while ((n = fread(buf, 1, sizeof(buf) - 1, f)) > 0) {
		if (total == 0 && n >= 20 && !memcmp(buf, "\177ELF", 4))
			machine = (uint16_t)((unsigned char)buf[18] | ((unsigned char)buf[19] << 8));
		for (size_t i = 0; i < n; i++) crc = table[(crc ^ (unsigned char)buf[i]) & 0xFF] ^ (crc >> 8);

		/* GLIBC_ strings, searched across the seam between reads. */
		char win[16384 + 32];
		memcpy(win, tail, taillen);
		memcpy(win + taillen, buf, n);
		size_t have = taillen + n;
		win[have] = '\0';
		for (size_t i = 0; i + 10 < have; i++) {
			if (memcmp(win + i, "GLIBC_", 6)) continue;
			unsigned maj = 0, min = 0;
			if (sscanf(win + i + 6, "%u.%u", &maj, &min) == 2) {
				uint32_t v = maj * 1000 + min;
				if (v > best_glibc) best_glibc = v;
			}
		}
		taillen = have > 32 ? 32 : have;
		memcpy(tail, win + have - taillen, taillen);
		total += n;
	}
	fclose(f);
	if (!total) return false;

	out->crc = crc ^ 0xFFFFFFFFu;
	out->size = (uint32_t)total;
	out->machine = machine;
	out->glibc = best_glibc;
	return true;
}

/* library_version without a ROM. */
static void probe_version(const char* path, char* out, int len) {
	struct core_system_info {
		const char* name;
		const char* version;
		const char* extensions;
		bool need_fullpath;
		bool block_extract;
	};
	out[0] = '\0';
	void* h = dlopen(path, RTLD_NOW | RTLD_LOCAL);
	if (!h) { ns_log("manifest: %s will not load here (%s)\n", path, dlerror()); return; }
	void (*gsi)(struct core_system_info*);
	*(void**)&gsi = dlsym(h, "retro_get_system_info");
	if (gsi) {
		struct core_system_info i;
		memset(&i, 0, sizeof(i));
		gsi(&i);
		if (i.version) snprintf(out, len, "%s", i.version);
	}
	dlclose(h);
}

/* The device's installed core is always considered first. Compatibility cores
 * are deliberately excluded here; otherwise merely bundling one would make it
 * look like the device was already using it. */
static bool installed_core_path(const char* core, char* out, int len) {
	system_core_path(core, out, len);
	if (file_exists(out)) return true;
#ifdef NETPLAY_ANDROID
	return false;   /* no Emus paks */
#endif

	/* EXTRAS paks bundle their own - mgba lives in MGBA.pak, not the cores dir. */
	char cmd[700];
	snprintf(cmd, sizeof(cmd),
	         "ls '%s/Emus/%s'/*.pak/%s_libretro.so 2>/dev/null | head -1", ns_sd, ns_platform, core);
	FILE* p = popen(cmd, "r");
	if (!p) return false;
	bool ok = false;
	if (fgets(out, len, p)) {
		char* nl = strpbrk(out, "\r\n");
		if (nl) *nl = '\0';
		ok = out[0] != '\0';
	}
	pclose(p);
	return ok;
}

static bool compatibility_core_path(const char* core, char* out, int len) {
	/* A30's stock SFC pak invokes snes9x2005_libretro.so. The shared fallback
	 * uses one canonical filename regardless of which installed Snes9x variant
	 * led to negotiation; both architecture copies contain the same pinned
	 * portable, lower-overhead Supafaust implementation. */
	if (!strcmp(core, "snes9x2005")) core = "snes9x";
	snprintf(out, len, "%s/cores/compatibility/%s/%s_libretro.so",
	         ns_pak, compatibility_arch(), core);
	return file_exists(out);
}

/* The broker answers every guest connection with a fresh manifest, and each
 * entry costs a full read of the core plus a dlopen. Cores do not change during
 * a session, so results are kept per file and reused while its size and mtime
 * are unchanged; replacing a core still invalidates its entry. */
static struct {
	char         path[256];
	off_t        size;
	time_t       mtime;
	bool         ok;
	NS_CoreInfo  scan;
	char         version[32];
} core_file_cache[2 * NS_MAX_MANIFEST];

static bool scan_core_file_cached(const char* path, NS_CoreInfo* out,
                                  char* version, int vlen) {
	struct stat st;
	if (stat(path, &st) != 0) return false;
	int slot = -1, free_slot = -1;
	for (int i = 0; i < (int)(sizeof(core_file_cache) / sizeof(core_file_cache[0])); i++) {
		if (!core_file_cache[i].path[0]) { if (free_slot < 0) free_slot = i; continue; }
		if (!strcmp(core_file_cache[i].path, path)) { slot = i; break; }
	}
	if (slot >= 0 && core_file_cache[slot].size == st.st_size &&
	    core_file_cache[slot].mtime == st.st_mtime) {
		if (!core_file_cache[slot].ok) return false;
		out->crc = core_file_cache[slot].scan.crc;
		out->size = core_file_cache[slot].scan.size;
		out->machine = core_file_cache[slot].scan.machine;
		out->glibc = core_file_cache[slot].scan.glibc;
		snprintf(version, vlen, "%s", core_file_cache[slot].version);
		return true;
	}

	bool ok = scan_core_file(path, out);
	version[0] = '\0';
	if (ok) probe_version(path, version, vlen);
	if (slot < 0) slot = free_slot;
	if (slot >= 0) {
		snprintf(core_file_cache[slot].path, sizeof(core_file_cache[slot].path), "%s", path);
		core_file_cache[slot].size = st.st_size;
		core_file_cache[slot].mtime = st.st_mtime;
		core_file_cache[slot].ok = ok;
		core_file_cache[slot].scan = *out;
		snprintf(core_file_cache[slot].version, sizeof(core_file_cache[slot].version),
		         "%s", version);
	}
	return ok;
}

int NS_coreManifest(NS_CoreInfo* out, int max) {
#ifdef NS_TEST_MANIFEST
	/* Tests that include this file supply the cores (testing/test-multi-guest.c). */
	return NS_TEST_MANIFEST(out, max);
#endif
	int n = 0;
	for (size_t i = 0; i < sizeof(MANIFEST_CORES)/sizeof(MANIFEST_CORES[0]) && n < max; i++) {
		memset(&out[n], 0, sizeof(out[n]));
		snprintf(out[n].core, sizeof(out[n].core), "%s", MANIFEST_CORES[i]);

		char path[256];
		if (installed_core_path(MANIFEST_CORES[i], path, sizeof(path))) {
			snprintf(out[n].path, sizeof(out[n].path), "%s", path);
			if (scan_core_file_cached(path, &out[n], out[n].version,
			                          sizeof(out[n].version)))
				out[n].installed = true;
		}

		if (compatibility_core_path(MANIFEST_CORES[i], path, sizeof(path))) {
			NS_CoreInfo compat;
			memset(&compat, 0, sizeof(compat));
			if (scan_core_file_cached(path, &compat, out[n].compat_version,
			                          sizeof(out[n].compat_version)))
				out[n].compat_available = out[n].compat_version[0] != '\0';
		}

		if (!out[n].installed && !out[n].compat_available) continue;
		n++;
	}
	ns_log("manifest: %d core(s), runtime glibc %u.%u\n",
	       n, NS_runtimeGlibc() / 1000, NS_runtimeGlibc() % 1000);
	return n;
}

//////////////////////////////////////////////////////////////////////////////
// core compatibility negotiation
//////////////////////////////////////////////////////////////////////////////

#define CORE_MAGIC 0x4E504333u   /* 'NPC3': metadata-only compatibility protocol */
#define CORE_BUSY  0x42555359u   /* 'BUSY': this session already admitted a peer */
/* 'OLD!': a third (or fourth) player cannot join, because a device already in
 * the session runs a build that plays two only (no NPF_MULTIPEER). Sent only
 * to a guest that would understand it; an older one is told BUSY. */
#define CORE_OLD   0x4f4c4421u
/* The features this build announces at arming; a test can stand in an
 * older build's. */
#ifndef NS_SENT_FEATURES
#define NS_SENT_FEATURES NPF_LOCAL
#endif
#define CORE_IO_MS   30000
/* The host serves this from its render loop, so its budget is a frozen UI, not
 * merely a slow transfer. The exchange is a few KB on a LAN: a healthy peer is
 * done in well under a second, and anything approaching this is already a peer
 * that is not coming back. */
#define CORE_SERVE_IO_MS 8000

typedef struct __attribute__((packed)) {
	char     core[32];
	char     version[32];
	char     compat_version[32];
	uint32_t crc;
	uint32_t size;
	uint32_t glibc;
	uint16_t machine;
	uint8_t  installed;
	uint8_t  compat_available;
} CoreWire;

static int core_listen_fd = -1;
static char core_last_peer[NS_IP_LEN];


/* One monotonic deadline covers the complete manifest exchange. Nonblocking
 * I/O plus poll keeps it enforceable even on accepted blocking sockets. */
static int64_t core_now_ms(void) {
	struct timespec now;
	clock_gettime(CLOCK_MONOTONIC, &now);
	return (int64_t)now.tv_sec * 1000 + now.tv_nsec / 1000000;
}

static bool io_all_until(int fd, void* buf, size_t len, bool writing, int64_t deadline) {
	uint8_t* p = buf;
	while (len) {
		int64_t remaining = deadline - core_now_ms();
		if (remaining <= 0) return false;
		ssize_t n = writing ? send(fd, p, len, MSG_NOSIGNAL | MSG_DONTWAIT)
		                    : recv(fd, p, len, MSG_DONTWAIT);
		if (n > 0) { p += n; len -= (size_t)n; continue; }
		if (n == 0) return false;
		if (errno == EINTR) continue;
		if (errno != EAGAIN && errno != EWOULDBLOCK) return false;
		struct pollfd wait = { .fd = fd, .events = writing ? POLLOUT : POLLIN };
		remaining = deadline - core_now_ms();
		if (remaining <= 0) return false;
		int ready = poll(&wait, 1, remaining > INT32_MAX ? INT32_MAX : (int)remaining);
		if (ready < 0 && errno == EINTR) continue;
		if (ready <= 0) return false;
	}
	return true;
}

static bool io_all_to(int fd, void* buf, size_t len, bool writing, long budget_ms) {
	return io_all_until(fd, buf, len, writing, core_now_ms() + budget_ms);
}

/* Retained for the frozen core-sharing block below, which is `#if 0` and so
 * has no live caller - keeping it means that code still compiles unchanged if
 * the setting ever returns. */
__attribute__((unused))
static bool io_all(int fd, void* buf, size_t len, bool writing) {
	return io_all_to(fd, buf, len, writing, CORE_IO_MS);
}

/* Bound blocking connect() too. Manifest I/O uses MSG_DONTWAIT and its own
 * absolute deadline, regardless of these per-syscall timeouts. */
static void core_socket_deadline(int fd, long budget_ms) {
	struct timeval tv = {
		.tv_sec  = (budget_ms / 4) / 1000,
		.tv_usec = ((budget_ms / 4) % 1000) * 1000,
	};
	if (!tv.tv_sec && !tv.tv_usec) tv.tv_usec = 250 * 1000;
	setsockopt(fd, SOL_SOCKET, SO_RCVTIMEO, &tv, sizeof(tv));
	setsockopt(fd, SOL_SOCKET, SO_SNDTIMEO, &tv, sizeof(tv));
}

#define INST_CAP_GAMBATTE (1u << 0)
#define INST_CAP_MGBA     (1u << 1)

static uint32_t instanced_available_mask(void);

/* armGBA's link options, agreed at arm time.
 *
 * armGBA reads its Link options once, when the game opens ("Applies on
 * Restart"), and Link Mode also decides the shim's path: Together shares
 * inputs and state, Separate carries the cable. Two devices that open the
 * game with different values cannot be reconciled afterwards - the guest
 * once ran Together against a host running Separate. So each side sends the
 * values in its own option file with the manifest, both work out the same
 * agreement from the two (the host's wins; see agree_link_options), and both
 * session files carry it. The shim forces those values into the core before
 * the game loads and checks them again against the host's on connection.
 *
 * Sent only when the peer can read it: the bit below rides in the instanced
 * mask, which an older build ignores (it masks the bits it knows), and a
 * block follows the manifest only from a sender that set the bit. */
#define INST_CAP_LINKOPTS (1u << 31)
/* Received link-options block. A 2-player session's block stays under 1024
 * (what older builds accept); the lines for 3-4 players only go to builds
 * with NPF_MULTIPEER, which take this much. */
#define LINKOPTS_MAX 4096
#define LINKOPTS_LEGACY_MAX 1024

static const char* const LINK_KEYS[] = {
	"armgba_link_mode", "armgba_link_players", "armgba_link_port",
	"armgba_gb_link_port", "armgba_gb_link_timing", "armgba_gb_model",
	"gpsp_serial",
	/* The session's GBA link, wireless or cable (View Cores; the host's
	 * wins). The shim maps it per game onto armgba_link_port / gpsp_serial. */
	"gba_link_port",
};
#define LINK_KEY_COUNT (sizeof(LINK_KEYS) / sizeof(LINK_KEYS[0]))

static char local_link_opts[LINKOPTS_MAX + 1];
static char peer_link_opts[LINKOPTS_MAX + 1];
static bool peer_link_opts_present;

/* Host: every guest admitted to this session (up to three: four players),
 * with what it sent, so each later guest's arrival decides again for all of
 * them. The session has 1 + host_guest_count players; a guest picks up a
 * later decision by syncing again (it does before each game). */
#define NS_MAX_GUESTS 3
typedef struct {
	char        ip[NS_IP_LEN];
	NS_CoreInfo cores[NS_MAX_MANIFEST];
	int         n;
	bool        compat_enabled, force_compat;
	uint32_t    instanced;
	char        link_opts[LINKOPTS_MAX + 1];
	bool        link_opts_present;
	int64_t     synced_ms;   /* its last sync: one just back is not pruned */
} HostGuest;
static HostGuest host_guests[NS_MAX_GUESTS];
static int host_guest_count;
static int session_players = 2;   /* host: 1 + guests; guest: as the host said */
/* Host, 3-4 players: the merged compatibility decision it sends (see
 * compat_merge_guests), worked out before its manifest goes back. */
static char host_multi_lines[LINKOPTS_MAX];

/* key = "value" lines, as RetroArch writes core options. */
static bool opt_file_value(const char* path, const char* key, char* out, size_t cap) {
	FILE* f = fopen(path, "r");
	if (!f) return false;
	char line[512];
	size_t kl = strlen(key);
	bool found = false;
	while (!found && fgets(line, sizeof(line), f)) {
		char* p = line;
		while (*p == ' ' || *p == '\t') p++;
		if (strncmp(p, key, kl)) continue;
		p += kl;
		while (*p == ' ' || *p == '\t') p++;
		if (*p++ != '=') continue;
		while (*p == ' ' || *p == '\t') p++;
		if (*p == '"') p++;
		size_t n = strcspn(p, "\"\r\n");
		if (!n || n >= cap) continue;
		memcpy(out, p, n);
		out[n] = '\0';
		found = true;
	}
	fclose(f);
	return found;
}

static bool link_option_path(const char* key, char* path, size_t cap) {
	for (size_t i = 0; i < LINK_KEY_COUNT; i++) {
		if (strcmp(key, LINK_KEYS[i])) continue;
		snprintf(path, cap, "%s/core-option.%s", ns_state, key);
		return true;
	}
	return false;
}

static bool read_link_option(const char* key, char* value, size_t cap) {
	char path[512];
	if (!link_option_path(key, path, sizeof(path))) return false;
	if (opt_file_value(path, key, value, cap)) return true;
	if (strncmp(key, "armgba_", 7)) return false;
	/* arqGBA (armGBA renamed, spruce) first: its options are the current
	 * ones on a device that has it, and an armGBA.opt beside them is left
	 * from before the rename. Same options, named arq_gba_*. */
	char arq_key[80];
	snprintf(arq_key, sizeof(arq_key), "arq_gba_%s", key + 7);
	snprintf(path, sizeof(path), "%s/RetroArch/.retroarch/config/arqGBA/arqGBA.opt", ns_sd);
	if (opt_file_value(path, arq_key, value, cap)) return true;
	snprintf(path, sizeof(path), "%s/RetroArch/.retroarch/config/armGBA/armGBA.opt", ns_sd);
	if (opt_file_value(path, key, value, cap)) return true;
	snprintf(path, sizeof(path), "%s/RetroArch/.retroarch/retroarch-core-options.cfg", ns_sd);
	return opt_file_value(path, arq_key, value, cap) || opt_file_value(path, key, value, cap);
}

bool NS_setLinkOption(const char* key, const char* value) {
	char path[512], tmp[560];
	if (!link_option_path(key, path, sizeof(path)) || !*value || strlen(value) >= 64 ||
	    strpbrk(value, "\r\n\"")) return false;
	snprintf(tmp, sizeof(tmp), "%s.tmp.XXXXXX", path);
	int fd = mkstemp(tmp);
	if (fd < 0) return false;
	FILE* file = fdopen(fd, "w");
	if (!file) {
		close(fd);
		unlink(tmp);
		return false;
	}
	bool ok = fprintf(file, "%s = \"%s\"\n", key, value) >= 0;
	if (fclose(file) != 0) ok = false;
	if (ok && rename(tmp, path) == 0) return true;
	unlink(tmp);
	return false;
}

/* Leave unset values to the core defaults. */
void NS_linkOptions(char* text, size_t cap) {
	if (!cap) return;
	size_t n = 0;
	text[0] = '\0';
	for (size_t k = 0; k < LINK_KEY_COUNT; k++) {
		char v[64];
		if (!read_link_option(LINK_KEYS[k], v, sizeof(v))) {
			/* The GBA link is the cable unless the player chose the
			 * Wireless Adapter. The cable links every game, and links two
			 * different games (Emerald with Ruby); the adapter is picked
			 * per device from its own cartridge, so a game with one and a
			 * game without would each wait on a different link. */
			if (strcmp(LINK_KEYS[k], "gba_link_port")) continue;
			snprintf(v, sizeof(v), "cable");
		}
		int w = snprintf(text + n, cap - n, "%s=%s\n", LINK_KEYS[k], v);
		if (w < 0 || (size_t)w >= cap - n) {
			text[n] = '\0';
			break;
		}
		n += (size_t)w;
	}
}

/* The armed session's agreed value of a link option (option.<key>=). */
bool NS_sessionLinkOption(const char* key, char* out, size_t cap) {
	char path[512], line[256], want[80];
	snprintf(path, sizeof(path), "%s/session", ns_state);
	snprintf(want, sizeof(want), "option.%s=", key);
	FILE* f = fopen(path, "r");
	if (!f) return false;
	bool found = false;
	while (!found && fgets(line, sizeof(line), f)) {
		if (strncmp(line, want, strlen(want))) continue;
		char* v = line + strlen(want);
		v[strcspn(v, "\r\n")] = '\0';
		snprintf(out, cap, "%s", v);
		found = true;
	}
	fclose(f);
	return found;
}

/* The host changes an agreed link option during the session: its own
 * setting, and its session files' option.<key>= line. Guests take it when
 * they sync again, before their next game. Only a value the session already
 * agreed on (every device understood the key) can change. */
bool NS_setSessionLinkOption(const char* key, const char* value) {
	char probe[64];
	if (!NS_sessionLinkOption(key, probe, sizeof(probe))) return false;
	if (!NS_setLinkOption(key, value)) return false;
	bool ok = true;
	static const char* const FILES[] = { "session", "session.conf" };
	for (int i = 0; i < 2; i++) {
		char path[512], tmp[560], line[512], want[80];
		snprintf(path, sizeof(path), "%s/%s", ns_state, FILES[i]);
		snprintf(tmp, sizeof(tmp), "%s.tmp", path);
		snprintf(want, sizeof(want), "option.%s=", key);
		FILE* in = fopen(path, "r");
		if (!in) continue;
		FILE* out = fopen(tmp, "w");
		if (!out) { fclose(in); ok = false; continue; }
		while (fgets(line, sizeof(line), in))
			if (strncmp(line, want, strlen(want))) fputs(line, out);
			else fprintf(out, "%s%s\n", want, value);
		fclose(in);
		if (fclose(out) != 0 || rename(tmp, path) != 0) { remove(tmp); ok = false; }
	}
	/* Guests sync again now (their session link agent), not only before
	 * their next game, so every View Cores agrees. */
	char reply[16] = "";
	bool told = SL_request(ns_state, "CHANGED", reply, sizeof(reply), 1500) && !strcmp(reply, "OK");
	ns_log("session link option %s -> %s (the host's choice; guests %s)\n", key, value,
	       told ? "told to sync again" : "take it at their next sync");
	return ok;
}

//////////////////////////////////////////////////////////////////////////////
// engines: which core each system runs in a session (app/engines.c holds the
// table). This part is the device's side: what it has, and the session lines.
//////////////////////////////////////////////////////////////////////////////

static bool link_opt_value(const char* text, const char* key, char* out, size_t cap);

static int engine_device_tier(void) {
	if (!strcmp(ns_platform, "my285")) return ENG_TIER_MINI;
	if (!strcmp(ns_platform, "my282")) return ENG_TIER_A30;
	return ENG_TIER_NORMAL;
}

/* Where this device would load an engine's core from; false if it cannot run
 * the engine. *installable says the player could add it (NextUI's MGBA.pak,
 * which Netplay installs from Cores). */
/* NextUI: the systems this device has an emulator pak for, the system paks
 * and any under Emus/<platform> (Extras, the Pak Store's), by the pak's tag:
 * SUPA.pak plays SFC, MGBA.pak GBA, SMS.pak MS (NS_engineSystem). A system
 * with no pak has no ROM folder to pick a game from, so Netplay offers it
 * nothing, whatever cores it carries itself. Scanned at most every 5 s. */
#ifndef NETPLAY_SPRUCE
static void pak_systems_scan(char* list, size_t cap) {
	char dirs[2][512];
	snprintf(dirs[0], sizeof(dirs[0]), "%s/.system/%s/paks/Emus", ns_sd, ns_platform);
	snprintf(dirs[1], sizeof(dirs[1]), "%s/Emus/%s", ns_sd, ns_platform);
	snprintf(list, cap, ",");
	for (int d = 0; d < 2; d++) {
		DIR* dir = opendir(dirs[d]);
		if (!dir) continue;
		struct dirent* ent;
		while ((ent = readdir(dir))) {
			size_t n = strlen(ent->d_name);
			if (n <= 4 || n > 40 || strcmp(ent->d_name + n - 4, ".pak")) continue;
			char tag[48], launch[640];
			snprintf(tag, sizeof(tag), "%.*s", (int)(n - 4), ent->d_name);
			snprintf(launch, sizeof(launch), "%s/%s/launch.sh", dirs[d], ent->d_name);
			if (!file_exists(launch)) continue;
			const char* sys = NS_engineSystem(tag);
			if (!sys) sys = tag;
			size_t used = strlen(list);
			if (used + strlen(sys) + 2 < cap) snprintf(list + used, cap - used, "%s,", sys);
		}
		closedir(dir);
	}
}
#endif

bool NS_systemPakInstalled(const char* system) {
#if defined(NETPLAY_SPRUCE) || defined(NETPLAY_ANDROID)
	(void)system;
	return true;   /* spruce, Onion and Android front ends play every system */
#else
	static char list[1024];
	static time_t when;
	time_t now = time(NULL);
	if (!when || now - when > 5 || now < when) {
		pak_systems_scan(list, sizeof(list));
		when = now;
	}
	char key[48];
	snprintf(key, sizeof(key), ",%s,", system);
	return strstr(list, key) != NULL;
#endif
}

static bool engine_local_core(const NS_Engine* e, char* out, int len, bool* installable) {
	char p[512];
	if (installable) *installable = false;
	if (!NS_systemPakInstalled(e->system)) return false;
	/* Link cores that are Netplay's own builds on every firmware: the device
	 * has one when the pak carries it for this platform, or (RACE and
	 * WonderSwan Dual, which ship in the compatibility set) when the
	 * compatibility cores for its word size are installed. */
	static const struct { const char* engine; const char* file; } SHIPPED[] = {
		{ "gearsystem-link", "gearsystem_link_libretro.so" },
		{ "race-dual",       "race_dual_libretro.so" },
		{ "wswan-dual",      "mednafen_wswan_dual_libretro.so" },
		{ "tgbdual",         "tgbdual_libretro.so" },   /* TGB Dual, Game Boy */
		{ "gpsp-plus",       "gpsp_plus_libretro.so" }, /* Ninoh-FOX gpSP Plus, GBA */
		{ "superwhizkid",    "superwhizkid_libretro.so" }, /* ryanmsartor's, Gamate */
		{ "superwhizkid-dual", "superwhizkid_dual_libretro.so" }, /* both Gamates in one */
	};
	for (size_t k = 0; k < sizeof(SHIPPED) / sizeof(SHIPPED[0]); k++) {
		if (strcmp(e->name, SHIPPED[k].engine)) continue;
		snprintf(out, len, "%s/cores/override/%s/%s", ns_pak, shared_platform(), SHIPPED[k].file);
		if (file_exists(out)) return true;
		snprintf(out, len, "%s/cores/compatibility/%s/%s", ns_pak, compatibility_arch(), SHIPPED[k].file);
		return file_exists(out);
	}
	bool dual_ok = true;
	if (!strcmp(e->name, "gambatte-dual") || !strcmp(e->name, "mgba-dual")) {
		snprintf(p, sizeof(p), "%s/cores/override/%s/%s_dual_libretro.so",
		         ns_pak, shared_platform(), e->core);
		dual_ok = file_exists(p);
#ifdef NETPLAY_ANDROID
		/* Android has the paired build alone, not the single one beside it,
		 * and loads it directly: engine_core names the paired core. */
		snprintf(out, len, "%s", p);
		return dual_ok;
#endif
	}
#ifdef NETPLAY_SPRUCE
	/* spruce's own RetroArch cores, for every engine. */
	system_core_path(e->core, out, len);
	return dual_ok && file_exists(out);
#else
	if (installed_core_path(e->core, out, len)) return dual_ok;
	/* NextUI ships no Supafaust of its own outside the SUPA pak; Netplay's
	 * packaged one is the same pinned build spruce runs. */
	if (!strcmp(e->core, "mednafen_supafaust") && compatibility_core_path("snes9x", out, len))
		return true;
	if (!strcmp(e->core, "mgba") && installable)
		*installable = dual_ok && NS_pakAvailable(NS_PAK_MGBA);
	return false;
#endif
}

/* Whether this 64-bit device can run its firmware's 32-bit RetroArch and
 * cores: spruce ships ra32 on every device, but a TrimUI Brick has no armhf
 * loader to start it with (only the H700 and the like do). */
static bool can_run_32(void) {
#if defined(NETPLAY_MUOS)
	/* muOS has an armhf loader but no 32-bit RetroArch or Pickles to run. */
	return false;
#elif defined(NETPLAY_SPRUCE)
	return file_exists("/lib/ld-linux-armhf.so.3");
#else
	return false;
#endif
}

static void engine_local_caps(NS_EngineCaps* caps) {
	memset(caps, 0, sizeof(*caps));
	caps->tier = engine_device_tier();
	caps->is32 = platform_is_32bit();
#ifdef NETPLAY_SPRUCE
	caps->has_ra32 = !caps->is32 && can_run_32();
#endif
	char path[512];
	for (int i = 0; i < NS_engineCount(); i++)
		caps->have[i] = engine_local_core(NS_engineAt(i), path, sizeof(path), &caps->installable[i]);
}

static void engine_caps_text(char* out, size_t len) {
	NS_EngineCaps caps;
	engine_local_caps(&caps);
	NS_engineCapsEncode(&caps, out, len);
}

/* The agreed engines, "GBA:armgba-together,FC:fceumm,...", and advice for the
 * players, "GBA:install-mgba:guest". Decided by the host, sent to the guest
 * with the host's manifest; empty when the peer predates engines, which
 * leaves every system to each device's own core, as before. */
static char engine_choice[512];
static char engine_hints[128];

static bool list_lookup(const char* list, const char* system, char* out, size_t cap) {
	size_t sl = strlen(system);
	for (const char* p = list; p && *p; ) {
		const char* end = strchr(p, ',');
		size_t len = end ? (size_t)(end - p) : strlen(p);
		if (len > sl && !strncmp(p, system, sl) && p[sl] == ':') {
			size_t vl = len - sl - 1;
			if (vl >= cap) return false;
			memcpy(out, p + sl + 1, vl);
			out[vl] = '\0';
			return true;
		}
		p = end ? end + 1 : NULL;
	}
	return false;
}

static const NS_Engine* chosen_engine(const char* system) {
	char name[48];
	if (!list_lookup(engine_choice, system, name, sizeof(name))) return NULL;
	return NS_engineAt(NS_engineIndex(name));
}

/* Pins (ctl engine SYS ENGINE): the host runs the named engine for a system
 * instead of the table's pick, when both devices have it. For testing a
 * particular core; one "SYS=ENGINE" line each in <state>/engine-pins. */
static void engine_pins_path(char* out, size_t len) {
	snprintf(out, len, "%s/engine-pins", ns_state);
}

static bool engine_pin(const char* sys, char* name, size_t cap) {
	char path[512], line[96];
	engine_pins_path(path, sizeof(path));
	FILE* f = fopen(path, "r");
	if (!f) return false;
	size_t sl = strlen(sys);
	bool found = false;
	while (!found && fgets(line, sizeof(line), f)) {
		line[strcspn(line, "\r\n")] = '\0';
		if (!strncmp(line, sys, sl) && line[sl] == '=' && line[sl + 1]) {
			snprintf(name, cap, "%s", line + sl + 1);
			found = true;
		}
	}
	fclose(f);
	return found;
}

bool NS_enginePinSet(const char* sys, const char* name) {
	char path[512], tmp[520], line[96];
	engine_pins_path(path, sizeof(path));
	snprintf(tmp, sizeof(tmp), "%s.tmp", path);
	FILE* out = fopen(tmp, "w");
	if (!out) return false;
	FILE* in = fopen(path, "r");
	size_t sl = strlen(sys);
	int kept = 0;
	while (in && fgets(line, sizeof(line), in)) {
		if (!strncmp(line, sys, sl) && line[sl] == '=') continue;
		fputs(line, out);
		kept++;
	}
	if (in) fclose(in);
	if (name) { fprintf(out, "%s=%s\n", sys, name); kept++; }
	if (fclose(out) != 0) { remove(tmp); return false; }
	if (!kept) { remove(tmp); remove(path); return true; }
	return rename(tmp, path) == 0;
}

void NS_enginePinsClear(void) {
	char path[512];
	engine_pins_path(path, sizeof(path));
	remove(path);
}

bool NS_enginePinGet(const char* sys, char* name, size_t cap) { return engine_pin(sys, name, cap); }

/* Host: every admitted guest's capabilities came with its manifest; the
 * session runs what all of them and the host share (a later guest that
 * lacks an engine narrows that system for everyone). */
static void decide_engines(void) {
	engine_choice[0] = engine_hints[0] = '\0';
	char text[512];
	NS_EngineCaps all[1 + NS_MAX_GUESTS];
	const NS_EngineCaps* ptr[1 + NS_MAX_GUESTS];
	engine_local_caps(&all[0]);
	ptr[0] = &all[0];
	int count = 1;
	for (int g = 0; g < host_guest_count; g++) {
		if (!host_guests[g].link_opts_present ||
		    !link_opt_value(host_guests[g].link_opts, "netplay_engines", text, sizeof(text)) ||
		    !NS_engineCapsDecode(text, &all[count])) {
			ns_log("engines: guest %s sent none (older build); each device runs its own cores\n",
			       host_guests[g].ip);
			return;
		}
		ptr[count] = &all[count];
		count++;
	}
	if (count < 2) return;
	NS_EngineCaps host = all[0], guest = all[1];
	size_t n = 0, h = 0;
	for (int s = 0; s < NS_engineSystemCount(); s++) {
		const char* sys = NS_engineSystemAt(s);
		char hint[64];
		int e = NS_engineResolveN(sys, ptr, count, hint, sizeof(hint));
		char pin[48];
		if (engine_pin(sys, pin, sizeof(pin))) {
			/* A pin must hold for every device. */
			int p = NS_enginePinned(sys, pin, &host, &guest);
			for (int d = 2; p >= 0 && d < count; d++)
				if (NS_enginePinned(sys, pin, &host, ptr[d]) < 0) p = -1;
			if (p >= 0) {
				ns_log("engines: %s pinned to %s (table: %s)\n", sys, pin, e >= 0 ? NS_engineAt(e)->name : "none");
				e = p;
			} else
				ns_log("engines: %s pinned to %s, which %s; running the table's %s\n", sys, pin,
				       NS_engineServes(sys, pin) ? "a device here lacks" : "does not serve it",
				       e >= 0 ? NS_engineAt(e)->name : "none");
		}
		if (e >= 0 && n < sizeof(engine_choice))
			n += (size_t)snprintf(engine_choice + n, sizeof(engine_choice) - n, "%s%s:%s",
			                      n ? "," : "", sys, NS_engineAt(e)->name);
		if (hint[0] && h < sizeof(engine_hints))
			h += (size_t)snprintf(engine_hints + h, sizeof(engine_hints) - h, "%s%s:%s",
			                      h ? "," : "", sys, hint);
	}
	if (n >= sizeof(engine_choice) || h >= sizeof(engine_hints)) {
		ns_log("engines: decision too long; each device runs its own cores\n");
		engine_choice[0] = engine_hints[0] = '\0';
		return;
	}
	ns_log("engines: %d players, tiers host=%d guest=%d%s -> %s%s%s\n", count, host.tier, guest.tier,
	       count > 2 ? " (and more)" : "", engine_choice, engine_hints[0] ? " | hints " : "", engine_hints);
}

/* Guest: take the host's decision, keeping only engines this device has. */
static void accept_host_engines(void) {
	engine_choice[0] = engine_hints[0] = '\0';
	char text[512];
	if (!peer_link_opts_present ||
	    !link_opt_value(peer_link_opts, "engines_chosen", text, sizeof(text))) {
		ns_log("engines: the host decided none (older build); each device runs its own cores\n");
		return;
	}
	NS_EngineCaps mine;
	engine_local_caps(&mine);
	size_t n = 0;
	for (const char* p = text; *p; ) {
		const char* end = strchr(p, ',');
		size_t len = end ? (size_t)(end - p) : strlen(p);
		char item[64] = "";
		if (len < sizeof(item)) { memcpy(item, p, len); item[len] = '\0'; }
		char* colon = strchr(item, ':');
		int e = colon ? NS_engineIndex(colon + 1) : -1;
		if (e >= 0 && mine.have[e] && n < sizeof(engine_choice))
			n += (size_t)snprintf(engine_choice + n, sizeof(engine_choice) - n, "%s%s", n ? "," : "", item);
		else if (item[0])
			ns_log("engines: host chose %s, which this device cannot run; keeping its own core\n", item);
		p = end ? end + 1 : p + len;
	}
	if (n >= sizeof(engine_choice)) engine_choice[0] = '\0';
	if (!link_opt_value(peer_link_opts, "engine_hints", engine_hints, sizeof(engine_hints)))
		engine_hints[0] = '\0';
	ns_log("engines: host chose %s%s%s\n", engine_choice, engine_hints[0] ? " | hints " : "", engine_hints);
}

/* engine.<SYS>= the agreed engine, engine_core.<SYS>= where this device loads
 * it from (the launchers read only this), engine_hint.<SYS>= the advice the
 * shim shows when gpSP cannot link the game. The paired cores follow the
 * engines: instanced_gambatte/instanced_mgba are rewritten to match. */
static bool write_engines_file(const char* path) {
	char tmp[560];
	snprintf(tmp, sizeof(tmp), "%s.tmp", path);
	FILE* in = fopen(path, "r");
	if (!in) return false;
	FILE* out = fopen(tmp, "w");
	if (!out) { fclose(in); return false; }
	const bool decided = engine_choice[0] != '\0';
	char line[700];
	while (fgets(line, sizeof(line), in)) {
		if (!strncmp(line, "engine.", 7) || !strncmp(line, "engine_core.", 12) ||
		    !strncmp(line, "engine_hint.", 12) || !strncmp(line, "engine_none.", 12)) continue;
		if (decided && (!strncmp(line, "instanced_gambatte=", 19) ||
		                !strncmp(line, "instanced_mgba=", 15))) continue;
		fputs(line, out);
	}
	bool gambatte_dual = false, mgba_dual = false;
	for (int s = 0; decided && s < NS_engineSystemCount(); s++) {
		const char* sys = NS_engineSystemAt(s);
		const NS_Engine* e = chosen_engine(sys);
		char core[512];
		if (!e || !engine_local_core(e, core, sizeof(core), NULL)) {
			/* No engine every device can run (PS between a Brick and a Mini
			 * Flip: pcsx differs between word sizes). Each device's own core
			 * would only desync, so the launchers play it offline. */
			fprintf(out, "engine_none.%s=1\n", sys);
			continue;
		}
		fprintf(out, "engine.%s=%s\nengine_core.%s=%s\n", sys, e->name, sys, core);
		if (!strcmp(e->name, "gambatte-dual")) gambatte_dual = true;
		if (!strcmp(e->name, "mgba-dual")) mgba_dual = true;
		char hint[64];
		if (list_lookup(engine_hints, sys, hint, sizeof(hint)))
			fprintf(out, "engine_hint.%s=%s\n", sys, hint);
	}
	if (decided)
		fprintf(out, "instanced_gambatte=%d\ninstanced_mgba=%d\n", gambatte_dual, mgba_dual);
	fclose(in);
	if (fclose(out) != 0 || rename(tmp, path) != 0) {
		remove(tmp);
		return false;
	}
	return true;
}

static bool settle_engines(void) {
	char path[512];
	bool ok = true;
	snprintf(path, sizeof(path), "%s/session.conf", ns_state);
	ok &= write_engines_file(path);
	snprintf(path, sizeof(path), "%s/session", ns_state);
	ok &= write_engines_file(path);
	if (!ok) ns_log("cannot write the session's engines\n");
	return ok;
}

/* The peer's netplay features (shim/netplay_features.h), from the
 * netplay_features= its manifest carries; a build that sends none is a
 * legacy one (v1.1.0) and has none. The shims agree the same bits again on
 * the connection; the app needs them earlier, to decide the session. */
static uint32_t peer_features(void) {
	char v[16];
	if (!peer_link_opts_present || !link_opt_value(peer_link_opts, "netplay_features", v, sizeof(v)))
		return 0;
	return (uint32_t)strtoul(v, NULL, 16);
}

/* Rollback is decided by the host at arm time, like the engines: the guest's
 * own setting does not count. A v1.1.0 shim refuses a session identity with
 * rollback's offer bits ("mode differs"), so rollback is only turned on for a
 * peer with NPF_ROLLBACK, and a session with an older peer on either side is
 * plain lockstep. The shim still decides per game whether it can afford
 * rollback, and leaves it when it cannot keep up. */
static bool rollback_chosen;
static bool rollback_decided;   /* the host's manifest carries rollback_chosen */
/* PlayStation rollback runs Netplay's own PCSX on both devices: its loads are
 * exact and it has the clock whose rounding a load cannot change
 * (cores/patches/rollback/pcsx-rearmed-00*). Set by compat_pair when it
 * selects that build for the reason, and only then is pcsx_exact_clock
 * written: a stock PCSX of the same revision would ignore the clock. */
static bool pcsx_rollback_compat;

static void decide_rollback(void) {
	bool peer_knows = (peer_features() & NPF_ROLLBACK) != 0;
	rollback_chosen = NS_settings()->rollback && peer_knows && host_guest_count <= 1;
	rollback_decided = true;
	if (host_guest_count > 1) {
		ns_log("rollback: off for %d players (two only)\n", host_guest_count + 1);
		return;
	}
	if (NS_settings()->rollback && !peer_knows)
		ns_log("rollback: the guest's build cannot take part (features %08x); lockstep\n",
		       peer_features());
	else
		ns_log("rollback: host chose %s\n", rollback_chosen ? "on" : "off");
}

static void accept_host_rollback(void) {
	char v[8];
	rollback_chosen = (peer_features() & NPF_ROLLBACK) && peer_link_opts_present &&
	                  link_opt_value(peer_link_opts, "rollback_chosen", v, sizeof(v)) && !strcmp(v, "1");
	ns_log("rollback: host chose %s\n", rollback_chosen ? "on" : "off");
}

static bool write_rollback_file(const char* path) {
	char tmp[560];
	snprintf(tmp, sizeof(tmp), "%s.tmp", path);
	FILE* in = fopen(path, "r");
	if (!in) return false;
	FILE* out = fopen(tmp, "w");
	if (!out) { fclose(in); return false; }
	char line[700];
	while (fgets(line, sizeof(line), in))
		if (strncmp(line, "rollback=", 9) && strncmp(line, "pcsx_exact_clock=", 17)) fputs(line, out);
	fprintf(out, "rollback=%d\n", rollback_chosen ? 1 : 0);
	/* PlayStation rollback runs the CPU at a clock whose cycle rounding a
	 * load cannot change (NPF_PCSX_EXACT_CLOCK); both cores must know it. */
	fprintf(out, "pcsx_exact_clock=%d\n", pcsx_rollback_compat ? 1 : 0);
	fclose(in);
	if (fclose(out) != 0 || rename(tmp, path) != 0) {
		remove(tmp);
		return false;
	}
	return true;
}

static bool settle_rollback(void) {
	char path[512];
	bool ok = true;
	snprintf(path, sizeof(path), "%s/session.conf", ns_state);
	ok &= write_rollback_file(path);
	snprintf(path, sizeof(path), "%s/session", ns_state);
	ok &= write_rollback_file(path);
	if (!ok) ns_log("cannot write the session's rollback choice\n");
	return ok;
}

/* The core this device would run for a system on its own (a session with a
 * device like it): what the Cores screen shows. */
static bool engine_own_core(const char* tag, char* core, int len) {
	const char* sys = NS_engineSystem(tag);
	if (!sys) return false;
	NS_EngineCaps caps;
	engine_local_caps(&caps);
	int e = NS_engineResolve(sys, &caps, &caps, NULL, 0);
	if (e < 0) return false;
	snprintf(core, len, "%s", NS_engineAt(e)->core);
	return true;
}

bool NS_engineCore(const char* tag, char* core, int len) { return engine_own_core(tag, core, len); }

/* One engine on this device, for the Cores screen: "absent" (no pak for its
 * system), "present" (the pak, not the core), "unavailable" (too slow a
 * device for it) or "ready". */
const char* NS_engineLocalState(const char* name) {
	int i = NS_engineIndex(name);
	if (i < 0) return "absent";
	const NS_Engine* e = NS_engineAt(i);
	if (!NS_systemPakInstalled(e->system)) return "absent";
	char path[512];
	if (!engine_local_core(e, path, sizeof(path), NULL)) return "present";
	return engine_device_tier() < e->min_tier ? "unavailable" : "ready";
}

static bool link_opt_value(const char* text, const char* key, char* out, size_t cap) {
	size_t kl = strlen(key);
	for (const char* p = text; p && *p; ) {
		const char* end = strchr(p, '\n');
		size_t len = end ? (size_t)(end - p) : strlen(p);
		if (len > kl && !strncmp(p, key, kl) && p[kl] == '=') {
			size_t vl = len - kl - 1;
			if (!vl || vl >= cap) return false;
			memcpy(out, p + kl + 1, vl);
			out[vl] = '\0';
			return true;
		}
		p = end ? end + 1 : NULL;
	}
	return false;
}

static bool link_mode_plays(const char* v) {
	return !strcmp(v, "together") || !strcmp(v, "separate");
}

/* The armGBA engine the session runs, if any (arqGBA's too): GBA's, else Game Boy's (a
 * four-player session runs gpSP Plus for GBA and armGBA for GB and GBC). The
 * engine table never puts Together on one of them and Separate on another
 * (Together needs the same tier everywhere), so the first one found decides
 * the one session-wide Link Mode. */
static const NS_Engine* armgba_engine(void) {
	static const char* const SYSTEMS[] = { "GBA", "GB", "GBC" };
	const NS_Engine* found = NULL;
	for (int i = 0; i < 3; i++) {
		const NS_Engine* e = chosen_engine(SYSTEMS[i]);
		if (!e || (strcmp(e->core, "armgba") && strcmp(e->core, "arq_gba"))) continue;
		if (!found) found = e;
		else if (strcmp(found->mode, e->mode))
			ns_log("armGBA: %s plays %s but the session's Link Mode is %s\n",
			       SYSTEMS[i], e->mode, found->mode);
	}
	return found;
}

/* The same answer on both devices, from the same two texts. The host's value
 * wins wherever it set one, else the guest's, else neither is written and the
 * core's default applies on both. Link Mode is the exception: Off and
 * GameCube cannot play over Netplay, so a host left on either takes the
 * guest's Together or Separate, and with neither it is Separate, which needs
 * nothing from the frontend (the shim's own default). */
static void agree_link_options(const char* host, const char* guest, char* out, size_t cap) {
	size_t n = 0;
	out[0] = '\0';
	char capability[4];
	bool gpsp = link_opt_value(host, "gpsp_serial_supported", capability, sizeof(capability)) &&
	            link_opt_value(guest, "gpsp_serial_supported", capability, sizeof(capability));
	/* The per-game GBA link needs both shims to map it the same way. */
	bool gba_port = link_opt_value(host, "gba_link_port_supported", capability, sizeof(capability)) &&
	                link_opt_value(guest, "gba_link_port_supported", capability, sizeof(capability));
	for (size_t k = 0; k < LINK_KEY_COUNT; k++) {
		const char* key = LINK_KEYS[k];
		if (!gpsp && !strcmp(key, "gpsp_serial")) continue;
		if (!gba_port && !strcmp(key, "gba_link_port")) continue;
		char hv[64] = "", gv[64] = "";
		bool hs = link_opt_value(host, key, hv, sizeof(hv));
		bool gs = link_opt_value(guest, key, gv, sizeof(gv));
		const char* v;
		const NS_Engine* gba = armgba_engine();
		if (!strcmp(key, "armgba_link_mode") && gba)
			/* The session's engine decides: Together, or Separate where
			 * the slower device cannot keep Together at speed. */
			v = gba->mode;
		else if (!strcmp(key, "armgba_link_mode"))
			v = hs && link_mode_plays(hv) ? hv : gs && link_mode_plays(gv) ? gv : "separate";
		else
			v = hs ? hv : gs ? gv : NULL;
		if (hs != gs || (hs && strcmp(hv, gv)) || (v && hs && strcmp(v, hv)))
			ns_log("Link option %s: host=%s guest=%s -> %s\n", key,
			       hs ? hv : "(unset)", gs ? gv : "(unset)", v ? v : "(core default)");
		if (!v) continue;
		int w = snprintf(out + n, cap - n, "%s=%s\n", key, v);
		if (w < 0 || (size_t)w >= cap - n) break;
		n += (size_t)w;
	}
}

/* Rewrites the agreed link options: armgba_link_mode= for the shim's path,
 * option.<key>= for the values the shim forces into the core, and
 * armgba_link_agreed= so a launch can tell an agreement from a session armed
 * by a build that had none. agreed NULL removes them. */
static bool write_link_options_file(const char* path, const char* agreed) {
	char tmp[560];
	snprintf(tmp, sizeof(tmp), "%s.tmp", path);
	FILE* in = fopen(path, "r");
	if (!in) return false;
	FILE* out = fopen(tmp, "w");
	if (!out) { fclose(in); return false; }
	char line[512];
	while (fgets(line, sizeof(line), in))
		if (strncmp(line, "option.armgba_", 14) &&
		    strncmp(line, "option.gpsp_serial=", 19) &&
		    strncmp(line, "option.gba_link_port=", 21) &&
		    strncmp(line, "armgba_link_mode=", 17) &&
		    strncmp(line, "armgba_link_agreed=", 19)) fputs(line, out);
	if (agreed) {
		char mode[64] = "separate";
		link_opt_value(agreed, "armgba_link_mode", mode, sizeof(mode));
		fprintf(out, "armgba_link_mode=%s\n", mode);
		for (const char* p = agreed; *p; ) {
			const char* end = strchr(p, '\n');
			size_t len = end ? (size_t)(end - p) : strlen(p);
			fprintf(out, "option.%.*s\n", (int)len, p);
			p = end ? end + 1 : p + len;
		}
		fprintf(out, "armgba_link_agreed=1\n");
	}
	fclose(in);
	if (fclose(out) != 0 || rename(tmp, path) != 0) {
		remove(tmp);
		return false;
	}
	return true;
}

/* Replace (or add) one key's line in a link-options text. */
static void set_link_value(char* text, size_t cap, const char* key, int value) {
	char out[LINKOPTS_MAX + 1];
	size_t n = 0, kl = strlen(key);
	out[0] = '\0';
	for (const char* p = text; *p; ) {
		const char* end = strchr(p, '\n');
		size_t len = end ? (size_t)(end - p) + 1 : strlen(p);
		if (!(len > kl && !strncmp(p, key, kl) && p[kl] == '=') && n + len < sizeof(out)) {
			memcpy(out + n, p, len);
			n += len;
			out[n] = '\0';
		}
		p += len;
	}
	int w = snprintf(out + n, sizeof(out) - n, "%s=%d\n", key, value);
	if (w > 0 && (size_t)w < sizeof(out) - n) n += (size_t)w;
	snprintf(text, cap, "%s", out);
}

static bool settle_link_options(bool we_host) {
	char agreed[LINKOPTS_MAX + 1];
	const char* use = NULL;
	if (peer_link_opts_present) {
		agree_link_options(we_host ? local_link_opts : peer_link_opts,
		                   we_host ? peer_link_opts : local_link_opts,
		                   agreed, sizeof(agreed));
		/* armGBA's player count is the session's, not either player's
		 * setting: a 3-player session must not run 2 GBAs, nor a pair 4. */
		set_link_value(agreed, sizeof(agreed), "armgba_link_players", session_players);
		use = agreed;
		char mode[64] = "separate";
		link_opt_value(agreed, "armgba_link_mode", mode, sizeof(mode));
		int values = 0;
		for (const char* q = agreed; *q; q++) values += *q == '\n';
		ns_log("armGBA link options agreed: mode=%s (%d values)\n", mode, values);
	} else {
		ns_log("armGBA link options: peer sent none (older build); each device uses its own\n");
	}
	char path[512];
	bool ok = true;
	snprintf(path, sizeof(path), "%s/session.conf", ns_state);
	ok &= write_link_options_file(path, use);
	snprintf(path, sizeof(path), "%s/session", ns_state);
	ok &= write_link_options_file(path, use);
	if (!ok) ns_log("cannot write the armGBA link options into the session\n");
	return ok;
}

static bool send_manifest_to(int fd, NS_CoreInfo* m, int n, int64_t deadline) {
	static const char gpsp_capability[] = "gpsp_serial_supported=1\ngba_link_port_supported=1\n";
	NS_linkOptions(local_link_opts, sizeof(local_link_opts) - sizeof(gpsp_capability));
	strcat(local_link_opts, gpsp_capability);
	/* Not link options: the block is this build's one free-form channel, and
	 * agree_link_options only looks up the keys it knows, so an older peer
	 * ignores these lines. Every device sends what it can run; the host also
	 * sends what it decided (see decide_engines). */
	char caps[512];
	engine_caps_text(caps, sizeof(caps));
	size_t used = strlen(local_link_opts);
	int w = snprintf(local_link_opts + used, sizeof(local_link_opts) - used, "netplay_engines=%s\n", caps);
	if (w > 0 && (size_t)w < sizeof(local_link_opts) - used) used += (size_t)w;
	else local_link_opts[used] = '\0';
	if (engine_choice[0]) {
		w = snprintf(local_link_opts + used, sizeof(local_link_opts) - used,
		             "engines_chosen=%s\nengine_hints=%s\n", engine_choice, engine_hints);
		if (w > 0 && (size_t)w < sizeof(local_link_opts) - used) used += (size_t)w;
		else local_link_opts[used] = '\0';
	}
	/* This build's features, always; the host's rollback_chosen after its
	 * decision (a guest's manifest goes first). */
	if (rollback_decided)
		w = snprintf(local_link_opts + used, sizeof(local_link_opts) - used,
		             "netplay_features=%x\nrollback_chosen=%d\n", (unsigned)NS_SENT_FEATURES,
		             rollback_chosen ? 1 : 0);
	else
		w = snprintf(local_link_opts + used, sizeof(local_link_opts) - used,
		             "netplay_features=%x\n", (unsigned)NS_SENT_FEATURES);
	if (w <= 0 || (size_t)w >= sizeof(local_link_opts) - used) local_link_opts[used] = '\0';
	else used += (size_t)w;
	/* Host of 3-4 players: the session's count and its merged decision (only
	 * NPF_MULTIPEER builds take part, and they read a block this long). */
	if (host_multi_lines[0]) {
		w = snprintf(local_link_opts + used, sizeof(local_link_opts) - used, "%s", host_multi_lines);
		if (w <= 0 || (size_t)w >= sizeof(local_link_opts) - used) local_link_opts[used] = '\0';
	}
	uint32_t hdr[5] = { htonl(CORE_MAGIC), htonl((uint32_t)n),
	                    htonl(NS_settings()->compatibility_cores ? 1u : 0u),
	                    htonl(NS_settings()->force_compatibility ? 1u : 0u),
	                    htonl(instanced_available_mask() | INST_CAP_LINKOPTS) };
	if (!io_all_until(fd, hdr, sizeof(hdr), true, deadline)) return false;
	for (int i = 0; i < n; i++) {
		CoreWire w;
		memset(&w, 0, sizeof(w));
		snprintf(w.core, sizeof(w.core), "%s", m[i].core);
		snprintf(w.version, sizeof(w.version), "%s", m[i].version);
		snprintf(w.compat_version, sizeof(w.compat_version), "%s", m[i].compat_version);
		w.crc = htonl(m[i].crc);
		w.size = htonl(m[i].size);
		w.glibc = htonl(m[i].glibc);
		w.machine = htons(m[i].machine);
		w.installed = m[i].installed ? 1 : 0;
		w.compat_available = m[i].compat_available ? 1 : 0;
		if (!io_all_until(fd, &w, sizeof(w), true, deadline)) return false;
	}
	uint32_t len = (uint32_t)strlen(local_link_opts);
	uint32_t wire_len = htonl(len);
	return io_all_until(fd, &wire_len, sizeof(wire_len), true, deadline) &&
	       (!len || io_all_until(fd, local_link_opts, len, true, deadline));
}

static int recv_manifest_to(int fd, NS_CoreInfo* out, int max, int64_t deadline,
                         bool* peer_compat_enabled, bool* peer_force_compatibility,
                         uint32_t* peer_instanced) {
	uint32_t hdr[5];
	if (!io_all_until(fd, hdr, sizeof(hdr), false, deadline)) return -1;
	if (ntohl(hdr[0]) == CORE_BUSY) return -2;
	if (ntohl(hdr[0]) == CORE_OLD) return -3;
	if (ntohl(hdr[0]) != CORE_MAGIC) return -1;
	int n = (int)ntohl(hdr[1]);
	*peer_compat_enabled = ntohl(hdr[2]) != 0;
	*peer_force_compatibility = ntohl(hdr[3]) != 0;
	*peer_instanced = ntohl(hdr[4]) & ~INST_CAP_LINKOPTS;
	bool link_block = (ntohl(hdr[4]) & INST_CAP_LINKOPTS) != 0;
	peer_link_opts_present = false;
	peer_link_opts[0] = '\0';
	if (n < 0 || n > NS_MAX_MANIFEST) return -1;

	int kept = 0;
	for (int i = 0; i < n; i++) {
		CoreWire w;
		if (!io_all_until(fd, &w, sizeof(w), false, deadline)) return -1;
		if (kept >= max) continue;
		w.core[sizeof(w.core) - 1] = '\0';
		w.version[sizeof(w.version) - 1] = '\0';
		w.compat_version[sizeof(w.compat_version) - 1] = '\0';
		memset(&out[kept], 0, sizeof(out[kept]));
		snprintf(out[kept].core, sizeof(out[kept].core), "%s", w.core);
		snprintf(out[kept].version, sizeof(out[kept].version), "%s", w.version);
		snprintf(out[kept].compat_version, sizeof(out[kept].compat_version), "%s", w.compat_version);
		out[kept].crc = ntohl(w.crc);
		out[kept].size = ntohl(w.size);
		out[kept].glibc = ntohl(w.glibc);
		out[kept].machine = ntohs(w.machine);
		out[kept].installed = w.installed != 0;
		out[kept].compat_available = w.compat_available != 0;
		kept++;
	}
	if (link_block) {
		uint32_t len = 0;
		if (!io_all_until(fd, &len, sizeof(len), false, deadline)) return -1;
		len = ntohl(len);
		if (len > LINKOPTS_MAX) return -1;
		if (len && !io_all_until(fd, peer_link_opts, len, false, deadline)) return -1;
		peer_link_opts[len] = '\0';
		peer_link_opts_present = true;
	}
	return kept;
}

static NS_CoreInfo* find_core(NS_CoreInfo* m, int n, const char* name) {
	for (int i = 0; i < n; i++) if (!strcmp(m[i].core, name)) return &m[i];
	return NULL;
}

static bool installed_builds_match(const char* core, const NS_CoreInfo* a, const NS_CoreInfo* b) {
	if (!a || !b || !a->installed || !b->installed) return false;
	/* Link cores need the pak's networking fixes, not merely the same upstream
	 * revision on both devices. A system core carrying the same marked build is
	 * fine; an unmarked stock build is not feature-compatible. */
	if (!strcmp(core, "gambatte") || !strcmp(core, "gpsp")) {
		if (!a->compat_available || !b->compat_available ||
		    strcmp(a->version, a->compat_version) || strcmp(b->version, b->compat_version))
			return false;
	}
	if (a->version[0] && b->version[0]) return !strcmp(a->version, b->version);
	return a->machine == b->machine && a->size == b->size && a->crc == b->crc;
}

static bool compatibility_builds_match(const NS_CoreInfo* a, const NS_CoreInfo* b) {
	return a && b && a->compat_available && b->compat_available &&
	       a->compat_version[0] && !strcmp(a->compat_version, b->compat_version);
}

/* Rewrite only the generated compatibility selections, preserving role,
 * transport and hand-edited options. Both copies must agree because the
 * launcher reads session while session.conf is the durable shared template. */
static bool write_compat_file(const char* path,
                              const char selected[][32], int count,
                              const char mismatched[][32], int mismatch_count,
                              uint32_t instanced_mask, bool ra32) {
	char tmp[560];
	snprintf(tmp, sizeof(tmp), "%s.tmp", path);
	FILE* in = fopen(path, "r");
	if (!in) return false;
	FILE* out = fopen(tmp, "w");
	if (!out) { fclose(in); return false; }

	char line[512];
	while (fgets(line, sizeof(line), in))
		if (strncmp(line, "compat_core.", 12) &&
		    strncmp(line, "core_mismatch.", 14) &&
		    strncmp(line, "compat_ra32=", 12) &&
		    strncmp(line, "instanced_gambatte=", 19) &&
		    strncmp(line, "instanced_mgba=", 15)) fputs(line, out);
	for (int i = 0; i < count; i++) fprintf(out, "compat_core.%s=1\n", selected[i]);
	for (int i = 0; i < mismatch_count; i++)
		fprintf(out, "core_mismatch.%s=1\n", mismatched[i]);
	/* NS_arm wrote this device's wish; the exchange replaces it with the
	 * agreement. Instanced play cannot be one-sided - a device running the
	 * paired core against a peer running the ordinary network-serial core has
	 * nothing to talk to - and both session files are rewritten here. */
	fprintf(out, "instanced_gambatte=%d\n", (instanced_mask & INST_CAP_GAMBATTE) ? 1 : 0);
	fprintf(out, "instanced_mgba=%d\n", (instanced_mask & INST_CAP_MGBA) ? 1 : 0);
	/* Written only on the 64-bit side of a mixed pair: its launcher then
	 * runs spruce's 32-bit RetroArch with the 32-bit cores, so both ends
	 * execute the same word size the 32-bit device (an A30) cannot leave. */
	fprintf(out, "compat_ra32=%d\n", ra32 ? 1 : 0);

	fclose(in);
	if (fclose(out) != 0 || rename(tmp, path) != 0) {
		remove(tmp);
		return false;
	}
	return true;
}

/* Whether this device can offer each paired core: its setting is on and its
 * paired artifact is actually staged. Each bit must be present on both devices,
 * so the masks are exchanged with the manifest and intersected. */
/* Netplay's Gearsystem link build (Gear-to-Gear), which every firmware's
 * Game Gear sessions use first (app/engines.c). */
bool NS_ggLinkAvailable(void) {
	char path[512];
	snprintf(path, sizeof(path), "%s/cores/override/%s/gearsystem_link_libretro.so", ns_pak, shared_platform());
	return file_exists(path);
}

bool NS_gambatteDualAvailable(void) {
	char path[512];
	snprintf(path, sizeof(path), "%s/cores/override/%s/gambatte_dual_libretro.so",
	         ns_pak, shared_platform());
	return file_exists(path);
}

bool NS_mgbaDualAvailable(void) {
	char path[512];
	snprintf(path, sizeof(path), "%s/cores/override/%s/mgba_dual_libretro.so",
	         ns_pak, shared_platform());
	return file_exists(path);
}

static uint32_t instanced_available_mask(void) {
	char path[512];
	uint32_t mask = 0;
	snprintf(path, sizeof(path), "%s/cores/override/%s/gambatte_dual_libretro.so",
	         ns_pak, shared_platform());
	if (instanced_core_enabled("gambatte") && file_exists(path))
		mask |= INST_CAP_GAMBATTE;
	snprintf(path, sizeof(path), "%s/cores/override/%s/mgba_dual_libretro.so",
	         ns_pak, shared_platform());
	if (instanced_core_enabled("mgba") && file_exists(path))
		mask |= INST_CAP_MGBA;
	return mask;
}

/* What one pair of devices needs, from their manifests: the packaged
 * compatibility cores both must run, the cores that differ with none to fall
 * back on, the paired cores both can run, and whether the peer runs 32-bit
 * cores only (an A30). */
typedef struct {
	char     selected[NS_MAX_MANIFEST][32];
	int      count;
	char     mismatched[NS_MAX_MANIFEST][32];
	int      mismatch_count;
	uint32_t instanced;
	bool     peer32_only;
} CompatPair;

static void compat_pair(NS_CoreInfo* mine, int mn, NS_CoreInfo* theirs, int tn,
                        bool peer_enabled, bool peer_force, uint32_t peer_instanced,
                        CompatPair* out) {
	memset(out, 0, sizeof(*out));
	bool enabled = NS_settings()->compatibility_cores && peer_enabled;
	bool forced = enabled && (NS_settings()->force_compatibility || peer_force);
	/* Both devices decide this alike: rollback is the host's choice, which the
	 * guest has accepted by now, and both builds must know the exact clock
	 * (an older one would keep its installed PCSX). */
	bool pcsx_rollback = rollback_chosen && (peer_features() & NPF_PCSX_EXACT_CLOCK);
	pcsx_rollback_compat = false;

	for (size_t i = 0; i < sizeof(MANIFEST_CORES) / sizeof(MANIFEST_CORES[0]); i++) {
		NS_CoreInfo* a = find_core(mine, mn, MANIFEST_CORES[i]);
		NS_CoreInfo* b = find_core(theirs, tn, MANIFEST_CORES[i]);
		if (forced && (a || b)) {
			if (compatibility_builds_match(a, b)) {
				snprintf(out->selected[out->count++], sizeof(out->selected[0]), "%s", MANIFEST_CORES[i]);
				ns_log("%s: testing override selected the packaged compatibility core\n",
				       MANIFEST_CORES[i]);
			} else {
				ns_log("%s: testing override requested but no common packaged core exists\n",
				       MANIFEST_CORES[i]);
			}
			continue;
		}
		if (enabled && pcsx_rollback && !strcmp(MANIFEST_CORES[i], "pcsx_rearmed") &&
		    compatibility_builds_match(a, b)) {
			snprintf(out->selected[out->count++], sizeof(out->selected[0]), "%s", MANIFEST_CORES[i]);
			pcsx_rollback_compat = true;
			ns_log("%s: rollback chosen; both will use Netplay's build\n", MANIFEST_CORES[i]);
			continue;
		}
		if (installed_builds_match(MANIFEST_CORES[i], a, b)) {
			ns_log("%s: installed builds match; keeping them\n", MANIFEST_CORES[i]);
			continue;
		}
		if (enabled && compatibility_builds_match(a, b)) {
			snprintf(out->selected[out->count++], sizeof(out->selected[0]), "%s", MANIFEST_CORES[i]);
			ns_log("%s: installed builds differ; both will use compatibility cores\n",
			       MANIFEST_CORES[i]);
		} else if (a && b && (a->installed || b->installed)) {
			snprintf(out->mismatched[out->mismatch_count++], sizeof(out->mismatched[0]), "%s",
			         MANIFEST_CORES[i]);
			ns_log("%s: installed builds differ and no common compatibility core is enabled\n",
			       MANIFEST_CORES[i]);
		}
	}
	uint32_t local_instanced = instanced_available_mask();
	out->instanced = local_instanced & peer_instanced;
	ns_log("paired cores: here=0x%x peer=0x%x agreed=0x%x (gambatte=%d mgba=%d)\n",
	       local_instanced, peer_instanced, out->instanced,
	       (out->instanced & INST_CAP_GAMBATTE) ? 1 : 0,
	       (out->instanced & INST_CAP_MGBA) ? 1 : 0);

	/* The manifest carries each core's ELF machine, so a 32-bit peer
	 * (EM_ARM, an A30 that can only run RetroArch32) is visible without new
	 * wire fields. */
	bool peer_32 = false, peer_64 = false;
	for (int i = 0; i < tn; i++) {
		if (theirs[i].machine == 40) peer_32 = true;        /* EM_ARM */
		if (theirs[i].machine == 183) peer_64 = true;       /* EM_AARCH64 */
	}
	out->peer32_only = peer_32 && !peer_64;
}

/* Word size agreement: only the 64-bit side acts, dropping to its 32-bit
 * RetroArch and cores at launch when the session holds a 32-bit-only device. */
static bool compat_ra32_for(bool session_has32) {
	bool local_32 = !strcmp(compatibility_arch(), "armv7");
	bool ra32 = !local_32 && session_has32;
	if (ra32 && !can_run_32()) {
		/* No armhf loader: stay 64-bit. The engines then hold the session
		 * to cores whose two builds play each other (cross_arch). */
		ns_log("word size: no 32-bit runtime here - staying 64-bit against the 32-bit device\n");
		ra32 = false;
	}
	/* Test override: keep this 64-bit device on its own word size against a
	 * 32-bit peer, to measure native 64<->32 play (pairs with the shim's
	 * relaxed_core_identity). A hand-written native_word_size=1 line in
	 * session.conf survives every rewrite here. */
	if (ra32) {
		char conf[512], line[128];
		snprintf(conf, sizeof(conf), "%s/session.conf", ns_state);
		FILE* f = fopen(conf, "r");
		while (f && fgets(line, sizeof(line), f))
			if (!strncmp(line, "native_word_size=1", 18)) {
				ra32 = false;
				ns_log("TEST: native_word_size=1 - staying 64-bit against a 32-bit peer\n");
				break;
			}
		if (f) fclose(f);
	}
	ns_log("word size: local=%s session32=%d -> compat_ra32=%d\n",
	       local_32 ? "armv7" : "aarch64", session_has32, ra32);
	return ra32;
}

static int write_compat_selection(const CompatPair* c, bool ra32) {
	char path[512];
	snprintf(path, sizeof(path), "%s/session.conf", ns_state);
	if (!write_compat_file(path, c->selected, c->count, c->mismatched, c->mismatch_count,
	                       c->instanced, ra32)) {
		ns_log("cannot update compatibility selections in session.conf\n");
		return -1;
	}
	snprintf(path, sizeof(path), "%s/session", ns_state);
	if (!write_compat_file(path, c->selected, c->count, c->mismatched, c->mismatch_count,
	                       c->instanced, ra32)) {
		ns_log("cannot update compatibility selections in active session\n");
		/* Do not leave a durable selection that disagrees with the active file. */
		snprintf(path, sizeof(path), "%s/session.conf", ns_state);
		write_compat_file(path, c->selected, 0, c->mismatched, 0, false, false);
		return -1;
	}
	return c->count;
}

static int select_compatibility(NS_CoreInfo* mine, int mn, NS_CoreInfo* theirs, int tn,
								bool peer_enabled, bool peer_force,
								uint32_t peer_instanced) {
	CompatPair c;
	compat_pair(mine, mn, theirs, tn, peer_enabled, peer_force, peer_instanced, &c);
	return write_compat_selection(&c, compat_ra32_for(c.peer32_only));
}

static bool name_in(char list[][32], int n, const char* name) {
	for (int i = 0; i < n; i++) if (!strcmp(list[i], name)) return true;
	return false;
}

/* Host, 3-4 players: every pair with a guest, merged. A packaged core any
 * pair needs, all run; a core that differs somewhere with nothing to fall
 * back on stays marked; paired cores only where every guest has them; the
 * 64-bit devices drop to 32-bit if any guest is 32-bit only. */
static void compat_merge_guests(NS_CoreInfo* mine, int mn, CompatPair* merged, bool* any32) {
	memset(merged, 0, sizeof(*merged));
	merged->instanced = ~0u;
	*any32 = false;
	for (int g = 0; g < host_guest_count; g++) {
		HostGuest* hg = &host_guests[g];
		CompatPair c;
		compat_pair(mine, mn, hg->cores, hg->n, hg->compat_enabled, hg->force_compat,
		            hg->instanced, &c);
		for (int i = 0; i < c.count; i++)
			if (!name_in(merged->selected, merged->count, c.selected[i]))
				snprintf(merged->selected[merged->count++], 32, "%s", c.selected[i]);
		for (int i = 0; i < c.mismatch_count; i++)
			if (!name_in(merged->mismatched, merged->mismatch_count, c.mismatched[i]))
				snprintf(merged->mismatched[merged->mismatch_count++], 32, "%s", c.mismatched[i]);
		merged->instanced &= c.instanced;
		if (c.peer32_only) *any32 = true;
	}
	if (!host_guest_count) merged->instanced = 0;
	/* A core selected for one pair is not a mismatch for the session. */
	int keep = 0;
	for (int i = 0; i < merged->mismatch_count; i++)
		if (!name_in(merged->selected, merged->count, merged->mismatched[i]))
			memmove(merged->mismatched[keep++], merged->mismatched[i], 32);
	merged->mismatch_count = keep;
}

static void list_join(char list[][32], int n, char* out, size_t cap) {
	size_t used = 0;
	out[0] = '\0';
	for (int i = 0; i < n && used < cap; i++) {
		int w = snprintf(out + used, cap - used, "%s%s", i ? "," : "", list[i]);
		if (w < 0 || (size_t)w >= cap - used) break;
		used += (size_t)w;
	}
}

static int list_split(const char* text, char out[][32], int max) {
	int n = 0;
	for (const char* p = text; p && *p && n < max; ) {
		const char* end = strchr(p, ',');
		size_t len = end ? (size_t)(end - p) : strlen(p);
		if (len && len < 32) { memcpy(out[n], p, len); out[n][len] = '\0'; n++; }
		p = end ? end + 1 : NULL;
	}
	return n;
}

/* players= in both session files: the shim's netlink waits for this many. */
static bool write_players_file(const char* path, int players) {
	char tmp[560];
	snprintf(tmp, sizeof(tmp), "%s.tmp", path);
	FILE* in = fopen(path, "r");
	if (!in) return false;
	FILE* out = fopen(tmp, "w");
	if (!out) { fclose(in); return false; }
	char line[700];
	while (fgets(line, sizeof(line), in))
		if (strncmp(line, "players=", 8)) fputs(line, out);
	/* Two is the default: a two-player session's files stay as they were. */
	if (players > 2) fprintf(out, "players=%d\n", players);
	fclose(in);
	if (fclose(out) != 0 || rename(tmp, path) != 0) {
		remove(tmp);
		return false;
	}
	return true;
}

static bool write_host_multipeer_file(const char* path, bool on) {
	char tmp[560];
	snprintf(tmp, sizeof(tmp), "%s.tmp", path);
	FILE* in = fopen(path, "r");
	if (!in) return false;
	FILE* out = fopen(tmp, "w");
	if (!out) { fclose(in); return false; }
	char line[700];
	while (fgets(line, sizeof(line), in))
		if (strncmp(line, "host_multipeer=", 15)) fputs(line, out);
	if (on) fprintf(out, "host_multipeer=1\n");
	fclose(in);
	if (fclose(out) != 0 || rename(tmp, path) != 0) {
		remove(tmp);
		return false;
	}
	return true;
}

static bool settle_host_multipeer(bool on) {
	char path[512];
	bool ok = true;
	snprintf(path, sizeof(path), "%s/session.conf", ns_state);
	ok &= write_host_multipeer_file(path, on);
	snprintf(path, sizeof(path), "%s/session", ns_state);
	ok &= write_host_multipeer_file(path, on);
	return ok;
}

static bool settle_players(int players) {
	char path[512];
	bool ok = true;
	snprintf(path, sizeof(path), "%s/session.conf", ns_state);
	ok &= write_players_file(path, players);
	snprintf(path, sizeof(path), "%s/session", ns_state);
	ok &= write_players_file(path, players);
	if (!ok) ns_log("cannot write the session's player count\n");
	return ok;
}

//////////////////////////////////////////////////////////////////////////////
// host side

bool NS_compatServeStart(void) {
	if (core_listen_fd >= 0) return true;

	int fd = socket(AF_INET, SOCK_STREAM, 0);
	if (fd < 0) {
		ns_log("core compatibility negotiation: socket failed: %s\n", strerror(errno));
		return false;
	}
	int on = 1;
	setsockopt(fd, SOL_SOCKET, SO_REUSEADDR, &on, sizeof(on));
	int fl = fcntl(fd, F_GETFL, 0);
	if (fl >= 0) fcntl(fd, F_SETFL, fl | O_NONBLOCK);

	struct sockaddr_in a;
	memset(&a, 0, sizeof(a));
	a.sin_family = AF_INET;
	a.sin_addr.s_addr = INADDR_ANY;
	a.sin_port = htons(NS_CORE_PORT);
	if (bind(fd, (struct sockaddr*)&a, sizeof(a)) != 0 || listen(fd, 2) != 0) {
		ns_log("core compatibility negotiation: listen failed: %s\n", strerror(errno));
		close(fd);
		return false;
	}
	core_listen_fd = fd;
	/* A new session has no guests yet. A handheld's broker is a new process
	 * each time; Android's is a thread, and would keep the last session's. */
	host_guest_count = 0;
	session_players = 2;
	ns_log("core compatibility negotiation listening on %d\n", NS_CORE_PORT);
	return true;
}

void NS_compatServeStop(void) {
	if (core_listen_fd >= 0) { close(core_listen_fd); core_listen_fd = -1; }
}

const char* NS_compatLastPeer(void) { return core_last_peer; }

/* Host: what the session link (this broker's own thread, through
 * link.status) says of the guest at ip: "left", "lost", "connected", or ""
 * when it lists no guest there (an internet guest, an older ENet link). */
static void link_guest_state(const char* ip, char* state, size_t n) {
	char path[512], line[160];
	int seats[8], nseats = 0;
	state[0] = '\0';
	snprintf(path, sizeof(path), "%s/link.status", ns_state);
	FILE* f = fopen(path, "r");
	if (!f) return;
	while (fgets(line, sizeof(line), f) && nseats < 8) {
		line[strcspn(line, "\r\n")] = '\0';
		int s;
		char v[96];
		if (sscanf(line, "player_%d_ip=%95s", &s, v) == 2 && !strcmp(v, ip)) seats[nseats++] = s;
	}
	/* A guest that left and came back from the same address has two
	 * records: the most present one is the guest. */
	static const char* const RANK[] = { "left", "lost", "connected" };
	int best = -1;
	rewind(f);
	while (fgets(line, sizeof(line), f)) {
		line[strcspn(line, "\r\n")] = '\0';
		int s, pos = 0;
		if (sscanf(line, "player_%d_state=%n", &s, &pos) != 1 || !pos) continue;
		bool mine = false;
		for (int i = 0; i < nseats; i++) if (seats[i] == s) mine = true;
		if (!mine) continue;
		for (int r = 0; r < 3; r++) if (!strcmp(line + pos, RANK[r]) && r > best) best = r;
	}
	fclose(f);
	if (best >= 0) snprintf(state, n, "%s", RANK[best]);
}

/* Host: forgets the guests that are gone from the session - every one that
 * left, and, when a newcomer needs the place, one whose link is lost (the
 * session link makes room the same way). True when any was forgotten. */
static bool prune_guests(bool need_room) {
	bool any = false;
	int kept = 0;
	for (int g = 0; g < host_guest_count; g++) {
		char state[16];
		link_guest_state(host_guests[g].ip, state, sizeof(state));
		if (!strcmp(state, "left") && core_now_ms() - host_guests[g].synced_ms > 10000) {
			ns_log("guest %s left the session: its place is free\n", host_guests[g].ip);
			any = true;
			continue;
		}
		if (kept != g) host_guests[kept] = host_guests[g];
		kept++;
	}
	host_guest_count = kept;
	if (need_room && host_guest_count >= NS_MAX_GUESTS) {
		for (int g = 0; g < host_guest_count; g++) {
			char state[16];
			link_guest_state(host_guests[g].ip, state, sizeof(state));
			if (strcmp(state, "lost")) continue;
			ns_log("guest %s is gone (link lost): its place goes to a newcomer\n", host_guests[g].ip);
			memmove(&host_guests[g], &host_guests[g + 1],
			        sizeof(host_guests[0]) * (size_t)(host_guest_count - g - 1));
			host_guest_count--;
			any = true;
			break;
		}
	}
	return any;
}

/* Host, once a second from the broker: a guest that left frees its place,
 * and the guests still here sync again for the smaller session. */
static void prune_left_guests_tick(void) {
	static int tick;
	if (++tick % 10 || !host_guest_count) return;
	int before = session_players;
	if (!prune_guests(false)) return;
	if (host_guest_count) session_players = 1 + host_guest_count;
	if (session_players == before) return;
	ns_log("%d players now\n", session_players);
	/* Rollback, compatibility cores and link options follow when the guests
	 * still here sync again (CHANGED): each brings what it sent. */
	decide_engines();
	settle_engines();
	settle_players(session_players);
	char reply[16] = "";
	SL_request(ns_state, "CHANGED", reply, sizeof(reply), 1500);
}

void NS_compatServeTick(void) {
	if (core_listen_fd < 0) return;
	prune_left_guests_tick();

	struct sockaddr_in peer;
	socklen_t peer_len = sizeof(peer);
	int fd = accept(core_listen_fd, (struct sockaddr*)&peer, &peer_len);
	if (fd < 0) return;                       /* nothing waiting - normal */
	/* Keep the accepted socket's blocking operations bounded too. */
	core_socket_deadline(fd, CORE_SERVE_IO_MS);
	char peer_ip[NS_IP_LEN] = "";
	inet_ntop(AF_INET, &peer.sin_addr, peer_ip, sizeof(peer_ip));
	NS_compatServeFd(fd, peer_ip);
	close(fd);
}

/* The host's half of the exchange on a connected stream - a LAN connection
 * accepted above, or an internet guest's through the encrypted path. `peer`
 * names it; a second peer while one is admitted is turned away BUSY. Does
 * not close fd. */
void NS_compatServeFd(int fd, const char* peer_ip) {
	core_socket_deadline(fd, CORE_SERVE_IO_MS);
	/* A guest already here syncs again (before each of its games); a new one
	 * takes a free place while there is one (four players at most). */
	int slot = -1;
	for (int g = 0; g < host_guest_count; g++)
		if (!strcmp(host_guests[g].ip, peer_ip)) slot = g;
	if (slot < 0 && host_guest_count >= NS_MAX_GUESTS) prune_guests(true);
	if (slot < 0 && host_guest_count >= NS_MAX_GUESTS) {
		uint32_t busy[5] = { htonl(CORE_BUSY), 0, 0, 0, 0 };
		io_all_to(fd, busy, sizeof(busy), true, CORE_SERVE_IO_MS);
		ns_log("core compatibility negotiation: %s rejected BUSY; %d guests already\n",
		       peer_ip, host_guest_count);
		return;
	}

	NS_CoreInfo mine[NS_MAX_MANIFEST];
	int n = NS_coreManifest(mine, NS_MAX_MANIFEST);

	NS_CoreInfo theirs[NS_MAX_MANIFEST];
	bool peer_compat_enabled = false;
	bool peer_force_compatibility = false;
	uint32_t peer_instanced = 0;
	int64_t deadline = core_now_ms() + CORE_SERVE_IO_MS;
	int tn = recv_manifest_to(fd, theirs, NS_MAX_MANIFEST, deadline,
	                          &peer_compat_enabled, &peer_force_compatibility,
	                          &peer_instanced);
	if (tn < 0) {
		ns_log("core compatibility negotiation: manifest failed "
		       "(peer %s went quiet or spoke nonsense)\n", peer_ip);
		return;
	}
	/* Past two players every device must be a build that plays more
	 * (NPF_MULTIPEER): an older one would show "joined" and never link. */
	if (slot < 0 && host_guest_count >= 1) {
		bool newcomer = (peer_features() & NPF_MULTIPEER) != 0;
		const char* old = NULL;
		for (int g = 0; g < host_guest_count && !old; g++) {
			char v[16];
			uint32_t f = host_guests[g].link_opts_present &&
			             link_opt_value(host_guests[g].link_opts, "netplay_features", v, sizeof(v))
			           ? (uint32_t)strtoul(v, NULL, 16) : 0;
			if (!(f & NPF_MULTIPEER)) old = host_guests[g].ip;
		}
		if (!newcomer || old) {
			uint32_t no[5] = { htonl(newcomer ? CORE_OLD : CORE_BUSY), 0, 0, 0, 0 };
			io_all_to(fd, no, sizeof(no), true, CORE_SERVE_IO_MS);
			if (!newcomer)
				ns_log("core compatibility negotiation: %s refused - its build plays two only "
				       "(features %08x) and the session has %d already\n", peer_ip, peer_features(),
				       1 + host_guest_count);
			else
				ns_log("core compatibility negotiation: %s refused - guest %s runs a build that "
				       "plays two only\n", peer_ip, old);
			return;
		}
	}
	/* What this guest sent, kept for every later decision. */
	bool added = slot < 0;
	if (added) slot = host_guest_count;
	HostGuest* hg = &host_guests[slot];
	snprintf(hg->ip, sizeof(hg->ip), "%s", peer_ip);
	memcpy(hg->cores, theirs, sizeof(theirs[0]) * (size_t)tn);
	hg->n = tn;
	hg->compat_enabled = peer_compat_enabled;
	hg->force_compat = peer_force_compatibility;
	hg->instanced = peer_instanced;
	snprintf(hg->link_opts, sizeof(hg->link_opts), "%s", peer_link_opts);
	hg->link_opts_present = peer_link_opts_present;
	hg->synced_ms = core_now_ms();
	if (added) host_guest_count++;
	session_players = 1 + host_guest_count;
	if (added)
		ns_log("guest %s admitted: %d players\n", peer_ip, session_players);

	decide_engines();
	decide_rollback();
	CompatPair merged;
	bool any32 = false;
	host_multi_lines[0] = '\0';
	if (session_players > 2) {
		compat_merge_guests(mine, n, &merged, &any32);
		bool local_32 = !strcmp(compatibility_arch(), "armv7");
		char sel[400], mis[400];
		list_join(merged.selected, merged.count, sel, sizeof(sel));
		list_join(merged.mismatched, merged.mismatch_count, mis, sizeof(mis));
		snprintf(host_multi_lines, sizeof(host_multi_lines),
		         "session_players=%d\ncompat_selected=%s\ncompat_mismatched=%s\n"
		         "compat_instanced=%x\nsession_has32=%d\n",
		         session_players, sel[0] ? sel : "-", mis[0] ? mis : "-",
		         (unsigned)merged.instanced, (any32 || local_32) ? 1 : 0);
	}
	if (!send_manifest_to(fd, mine, n, deadline)) {
		ns_log("core compatibility negotiation: manifest failed "
		       "(peer %s went quiet or spoke nonsense)\n", peer_ip);
		/* A newcomer that never heard the answer takes no place: the
		 * decisions go back to the guests already here. */
		if (added) {
			host_guest_count--;
			session_players = host_guest_count ? 1 + host_guest_count : 2;
			decide_engines();
			decide_rollback();
			ns_log("guest %s not admitted after all: %d players\n", peer_ip, session_players);
		}
		return;
	}
	if (!core_last_peer[0]) snprintf(core_last_peer, sizeof(core_last_peer), "%s", peer_ip);
	int selected = session_players > 2
	             ? write_compat_selection(&merged, compat_ra32_for(any32))
	             : select_compatibility(mine, n, theirs, tn,
	                                    peer_compat_enabled, peer_force_compatibility,
	                                    peer_instanced);
	if (selected < 0)
		ns_log("core compatibility negotiation: could not activate selections\n");
	else
		ns_log("core compatibility negotiation: %d fallback(s) selected\n", selected);
	settle_link_options(true);
	settle_engines();
	settle_rollback();
	settle_players(session_players);
}

/* Host: the guests admitted so far, first first (the broker lists them). */
int NS_compatPeers(char ips[][NS_IP_LEN], int max) {
	int n = 0;
	for (int g = 0; g < host_guest_count && n < max; g++)
		snprintf(ips[n++], NS_IP_LEN, "%s", host_guests[g].ip);
	return n;
}

//////////////////////////////////////////////////////////////////////////////
// client side

/* Compare installed builds first, then select the pak fallback on both sides
 * only when both settings and both local compatibility artifacts permit it. */
int NS_compatSync(const char* host_ip, char* err, int errlen) {
	NS_CoreInfo mine[NS_MAX_MANIFEST];
	int n = NS_coreManifest(mine, NS_MAX_MANIFEST);
	if (n <= 0) { snprintf(err, errlen, "no cores found locally"); return -1; }

	struct sockaddr_in a;
	memset(&a, 0, sizeof(a));
	a.sin_family = AF_INET;
	a.sin_port = htons(NS_CORE_PORT);
	if (inet_pton(AF_INET, host_ip, &a.sin_addr) != 1) {
		snprintf(err, errlen, "bad host address");
		return -1;
	}

	/* The first packet to a host is the one most likely lost: a Brick in
	 * power save over a busy house AP missed ARP and the join failed in 4 s
	 * with "no route to host", while the host was serving all along. Try
	 * for about 20 s before calling the host absent. */
	int fd = -1;
	for (int attempt = 1; ; attempt++) {
		fd = socket(AF_INET, SOCK_STREAM, 0);
		if (fd < 0) { snprintf(err, errlen, "no socket"); return -1; }
		core_socket_deadline(fd, CORE_IO_MS);
		if (connect(fd, (struct sockaddr*)&a, sizeof(a)) == 0) break;
		int e = errno;
		close(fd);
		ns_log("core check: connect to %s failed (%s), attempt %d\n", host_ip, strerror(e), attempt);
		if (attempt >= 5) {
			snprintf(err, errlen, "host is not serving cores");
			return -1;
		}
		sleep(2);
	}
	int selected = NS_compatSyncFd(fd, err, errlen);
	close(fd);
	return selected;
}

/* The guest's half of the exchange on a connected stream - TCP to a LAN
 * host, or the encrypted path to an internet one. Does not close fd. */
int NS_compatSyncFd(int fd, char* err, int errlen) {
	NS_CoreInfo mine[NS_MAX_MANIFEST];
	int n = NS_coreManifest(mine, NS_MAX_MANIFEST);
	if (n <= 0) { snprintf(err, errlen, "no cores found locally"); return -1; }
	core_socket_deadline(fd, CORE_IO_MS);

	NS_CoreInfo theirs[NS_MAX_MANIFEST];
	bool peer_compat_enabled = false;
	bool peer_force_compatibility = false;
	uint32_t peer_instanced = 0;
	engine_choice[0] = engine_hints[0] = '\0';   /* a guest sends no decision */
	rollback_decided = rollback_chosen = false;
	int64_t deadline = core_now_ms() + CORE_IO_MS;
	if (!send_manifest_to(fd, mine, n, deadline)) {
		snprintf(err, errlen, "manifest exchange failed");
		return -1;
	}
	int tn = recv_manifest_to(fd, theirs, NS_MAX_MANIFEST, deadline,
	                       &peer_compat_enabled, &peer_force_compatibility,
	                       &peer_instanced);
	if (tn == -2) {
		snprintf(err, errlen, "host is busy with another guest");
		return -1;
	}
	if (tn == -3) {
		snprintf(err, errlen, "a device in this session has an older Netplay that plays two only - update it to play with more");
		return -1;
	}
	if (tn < 0) {
		snprintf(err, errlen, "manifest exchange failed");
		return -1;
	}

	accept_host_engines();
	accept_host_rollback();
	/* 3-4 players: the host's merged decision for the whole session (it alone
	 * sees every guest), else this pair's, worked out here as on the host. */
	char v[400];
	session_players = 2;
	if (peer_link_opts_present && link_opt_value(peer_link_opts, "session_players", v, sizeof(v))) {
		int p = atoi(v);
		session_players = p >= 2 && p <= 1 + NS_MAX_GUESTS ? p : 2;
	}
	int selected;
	if (session_players > 2) {
		CompatPair c;
		memset(&c, 0, sizeof(c));
		if (link_opt_value(peer_link_opts, "compat_selected", v, sizeof(v)) && strcmp(v, "-"))
			c.count = list_split(v, c.selected, NS_MAX_MANIFEST);
		if (link_opt_value(peer_link_opts, "compat_mismatched", v, sizeof(v)) && strcmp(v, "-"))
			c.mismatch_count = list_split(v, c.mismatched, NS_MAX_MANIFEST);
		if (link_opt_value(peer_link_opts, "compat_instanced", v, sizeof(v)))
			c.instanced = (uint32_t)strtoul(v, NULL, 16) & instanced_available_mask();
		bool has32 = link_opt_value(peer_link_opts, "session_has32", v, sizeof(v)) && !strcmp(v, "1");
		ns_log("%d players: the host's decision - %d compatibility core(s), paired 0x%x, 32-bit %d\n",
		       session_players, c.count, (unsigned)c.instanced, has32);
		selected = write_compat_selection(&c, compat_ra32_for(has32));
	} else {
		selected = select_compatibility(mine, n, theirs, tn,
		                                peer_compat_enabled, peer_force_compatibility,
		                                peer_instanced);
	}
	if (selected >= 0 && !settle_players(session_players)) selected = -1;
	/* Whether this host takes 3-4 players: then this guest syncs again before
	 * each game (launcher/guest-sync.sh), to pick up later guests' arrival. */
	if (selected >= 0 && !settle_host_multipeer((peer_features() & NPF_MULTIPEER) != 0))
		selected = -1;
	if (selected == -2)
		snprintf(err, errlen, "forced compatibility core unavailable");
	else if (selected < 0)
		snprintf(err, errlen, "cannot activate core selection");
	else if (!settle_link_options(false)) {
		snprintf(err, errlen, "cannot write the agreed armGBA options");
		selected = -1;
	} else if (!settle_engines()) {
		snprintf(err, errlen, "cannot write the session's cores");
		selected = -1;
	} else if (!settle_rollback()) {
		snprintf(err, errlen, "cannot write the session's rollback choice");
		selected = -1;
	}

	if (selected >= 0)
		ns_log("core compatibility negotiation: %d fallback(s) selected\n", selected);
	return selected;
}

//////////////////////////////////////////////////////////////////////////////
// assumption checks
//////////////////////////////////////////////////////////////////////////////

static void add(NS_Check* out, int* n, int max, NS_CheckResult r,
                const char* label, const char* detail) {
	if (*n >= max) return;
	out[*n].result = r;
	snprintf(out[*n].label, sizeof(out[*n].label), "%s", label);
	snprintf(out[*n].detail, sizeof(out[*n].detail), "%s", detail);
	(*n)++;
}

int NS_runChecks(NS_Check* out, int max, NS_CheckResult* worst) {
	int n = 0;
	NS_CheckResult w = NS_CHECK_OK;
	char path[512], line[512];

#if defined(NETPLAY_MUOS)
	/* 1. muOS launches every libretro game through Pickles (muxretro) or
	 *    RetroArch, which the hook covers; with neither there is nothing to
	 *    cover. launcher/firmware.sh finds Pickles, which moves between
	 *    releases. */
	(void)line;
	{
		snprintf(path, sizeof(path),
		         "sh -c '. \"%s/launcher/firmware.sh\"; p=$(np_muos_pickles_bin); "
		         "[ -n \"$p\" ] && [ -f \"$p\" ] || [ -f \"$(np_muos_retroarch_bin)\" ]'", ns_pak);
		bool ok = system(path) == 0;
		add(out, &n, max, ok ? NS_CHECK_OK : NS_CHECK_FAIL, "Pickles or RetroArch",
		    ok ? "muOS's frontends found" : "neither Pickles nor RetroArch found");
	}
#elif defined(NETPLAY_ONION)
	/* 1. Onion launches every game through RetroArch/retroarch (the Mini Plus
	 *    and Mini Flip bind retroarch_miyoo354 there at boot), which the hook
	 *    covers; with no binary there is nothing to cover. */
	(void)line;
	{
		char ra[512];
		snprintf(ra, sizeof(ra), "%s/RetroArch/retroarch", ns_sd);
		bool ok = file_exists(ra);
		add(out, &n, max, ok ? NS_CHECK_OK : NS_CHECK_FAIL, "RetroArch",
		    ok ? "Onion's RetroArch found" : "no RetroArch/retroarch");
		(void)path;
	}
#elif defined(NETPLAY_SPRUCE)
	/* 1. spruce launches every game through its RetroArch binary, which the
	 *    hook covers; with no binary there is nothing to cover. */
	(void)line;
	{
		static const char* const bins[] = {
			"ra64.universal", "ra64.h700",
			"ra32.universal", "ra32.h700", "ra32.a30", "ra32.mini",
		};
		bool ok = false;
		for (size_t i = 0; i < sizeof(bins) / sizeof(bins[0]); i++) {
			snprintf(path, sizeof(path), "%s/RetroArch/%s", ns_sd, bins[i]);
			if (file_exists(path)) { ok = true; break; }
		}
		add(out, &n, max, ok ? NS_CHECK_OK : NS_CHECK_FAIL, "RetroArch",
		    ok ? "RetroArch found" : "no supported RetroArch binary");
	}
#else
	/* 1. Emu paks must invoke minarch.elf unqualified, or our PATH shim is
	 *    never consulted and netplay silently does nothing. */
	int checked = 0, unqualified = 0;
	snprintf(path, sizeof(path), "%s/.system/%s/paks/Emus", ns_sd, ns_platform);
	{
		char cmd[1200];
		snprintf(cmd, sizeof(cmd),
		         "for p in '%s'/*.pak; do "
		         "f=\"$p/launch.sh\"; "
		         "if grep -q 'Installed by Netplay.pak' \"$f\" 2>/dev/null && "
		         "[ -f \"$p/launch.sh.old\" ]; then f=\"$p/launch.sh.old\"; fi; "
		         "grep -q 'minarch.elf' \"$f\" 2>/dev/null && echo \"$f\"; "
		         "done", path);
		FILE* f = popen(cmd, "r");
		if (f) {
			while (fgets(line, sizeof(line), f)) {
				char* nl = strpbrk(line, "\r\n"); if (nl) *nl = '\0';
				checked++;
				char cmd2[700];
				/* An absolute path before minarch.elf means PATH is bypassed. */
				snprintf(cmd2, sizeof(cmd2),
				         "grep -qE '(^|[^/[:alnum:]_])minarch\\.elf' '%s' && "
				         "! grep -qE '/[A-Za-z0-9_./-]*/minarch\\.elf' '%s'", line, line);
				if (system(cmd2) == 0) unqualified++;
			}
			pclose(f);
		}
	}
	if (checked == 0)
		add(out, &n, max, NS_CHECK_FAIL, "Emulator paks", "none found where expected");
	else if (unqualified == 0)
		add(out, &n, max, NS_CHECK_FAIL, "minarch on PATH", "paks call it by absolute path");
	else if (unqualified < checked)
		add(out, &n, max, NS_CHECK_WARN, "minarch on PATH", "some paks bypass PATH");
	else
		add(out, &n, max, NS_CHECK_OK, "minarch on PATH", "resolved via PATH");

	/* 2. An SD-card Emus pak must win over the system one, or stubs are inert. */
	{
		char probe[512];
		snprintf(probe, sizeof(probe), "%s/Emus/%s", ns_sd, ns_platform);
		/* Both levels: a freshly formatted card ships Bios, Roms, Saves, Tools
		 * and nothing else, so Emus/ does not exist yet and a single mkdir fails
		 * on the missing parent. The check then reported a hard failure - which
		 * refuses to arm - for a directory the installer creates for itself
		 * without difficulty. */
		char parent[512];
		snprintf(parent, sizeof(parent), "%s/Emus", ns_sd);
		mkdir(parent, 0755);
		mkdir(probe, 0755);
		bool writable = access(probe, W_OK) == 0;
		add(out, &n, max,
		    writable ? NS_CHECK_OK : NS_CHECK_FAIL,
		    "SD pak override", writable ? "path writable" : "cannot create or write");
	}

	/* 3. core.name is basename truncated at the last underscore, and it feeds
	 *    config_dir AND states_dir. If that ever changes, a staged shim would
	 *    quietly relocate the user's save states - the only check here whose
	 *    failure costs data rather than features. */
	{
		const char* sample = "gpsp_libretro.so";
		char derived[64];
		snprintf(derived, sizeof(derived), "%s", sample);
		char* us = strrchr(derived, '_');
		if (us) *us = '\0';

		char states[512];
		snprintf(states, sizeof(states), "%s/.userdata/shared/GBA-%s", ns_sd, derived);
		bool ok = (strcmp(derived, "gpsp") == 0);
		char detail[96];
		snprintf(detail, sizeof(detail), ok && file_exists(states)
		         ? "save states resolve to GBA-gpsp"
		         : (ok ? "naming ok (no existing GBA states)" : "naming rule changed"));
		add(out, &n, max, ok ? NS_CHECK_OK : NS_CHECK_FAIL, "Save state paths", detail);
	}

#endif

	/* 4. Our own pieces are present for this platform. */
	{
		char shim[512];
		snprintf(shim, sizeof(shim), "%s/bin/%s/netplay_shim.so", ns_pak, shared_platform());
		bool ok = file_exists(shim);
		add(out, &n, max, ok ? NS_CHECK_OK : NS_CHECK_FAIL, "Shim for this device",
		    ok ? shared_platform() : "missing - unsupported platform");
	}

	/* 5. This device can tell whether it is associated, and can get an address.
	 *
	 * Both were assumed rather than checked, and on the H700 both assumptions
	 * were false: no `iw`, no `udhcpc`. Nothing said so. A missing association
	 * probe is indistinguishable from "not associated", so the join loop ran
	 * its full budget and reported that it could not find the host; a missing
	 * DHCP client meant the restore path could never produce an address and
	 * left WiFi needing a reboot after every session. Two silent absences cost
	 * two rounds of field debugging, which is what this check is for.
	 *
	 * A warning, not a failure. Shared-screen play over an existing network
	 * touches none of this - it is only ad hoc that moves the client stack -
	 * so refusing to arm would be wrong. */
	{
		/* Short tokens: "iw", "wpa_cli", "dhclient", "dhcpcd", "none". Sized
		 * so both fit in a detail line with room to spare. */
		char assoc[24] = "", dhcp[24] = "";
		wifi_plat_out(assoc, sizeof(assoc), "assoc-kind");
		wifi_plat_out(dhcp,  sizeof(dhcp),  "dhcp-kind");

		bool no_assoc = !assoc[0] || !strcmp(assoc, "none");
		bool no_dhcp  = !dhcp[0]  || !strcmp(dhcp,  "none");

		char detail[96];
		if (no_assoc && no_dhcp)
			snprintf(detail, sizeof(detail), "no association probe and no DHCP client");
		else if (no_assoc)
			snprintf(detail, sizeof(detail), "no association probe (%s for DHCP)", dhcp);
		else if (no_dhcp)
			snprintf(detail, sizeof(detail), "%s works, but no DHCP client", assoc);
		else
			snprintf(detail, sizeof(detail), "%s + %s", assoc, dhcp);

		add(out, &n, max, (no_assoc || no_dhcp) ? NS_CHECK_WARN : NS_CHECK_OK,
		    "WiFi tools for ad hoc", detail);
	}

	for (int i = 0; i < n; i++) if (out[i].result > w) w = out[i].result;
	if (worst) *worst = w;
	return n;
}

//////////////////////////////////////////////////////////////////////////////
// session
//////////////////////////////////////////////////////////////////////////////

bool NS_isArmed(void) {
	char p[512];
	snprintf(p, sizeof(p), "%s/session", ns_state);
	return file_exists(p);
}

bool NS_cleanupStaleSession(void) {
	char cmd[1024];
	snprintf(cmd, sizeof(cmd),
	         "SDCARD_PATH='%s' PLATFORM='%s' NETPLAY_PAK='%s' "
	         "sh '%s/launcher/session-cleanup.sh' >/dev/null 2>&1",
	         ns_sd, ns_platform, ns_pak, ns_pak);
	int rc = system(cmd);
	return rc != -1 && WIFEXITED(rc) && WEXITSTATUS(rc) == 10;
}

static int broker_pid(void) {
	char path[512];
	snprintf(path, sizeof(path), "%s/broker.pid", ns_state);
	FILE* f = fopen(path, "r");
	int pid = 0;
	if (f) { if (fscanf(f, "%d", &pid) != 1) pid = 0; fclose(f); }
	if (pid <= 1) return 0;

	char proc[64];
	snprintf(proc, sizeof(proc), "/proc/%d/cmdline", pid);
	f = fopen(proc, "r");
	if (!f) return 0;
	char cmdline[256] = "";
	size_t n = fread(cmdline, 1, sizeof(cmdline) - 1, f);
	fclose(f);
	cmdline[n] = '\0';
	return strstr(cmdline, "netplay-broker.elf") ? pid : 0;
}

bool NS_sessionInfo(NS_SessionInfo* out) {
	if (!out) return false;
	memset(out, 0, sizeof(*out));

	char path[512];
	snprintf(path, sizeof(path), "%s/session", ns_state);
	FILE* f = fopen(path, "r");
	if (!f) return false;
	out->armed = true;
	out->role = NS_ROLE_HOST;

	char line[192];
	while (fgets(line, sizeof(line), f)) {
		char* nl = strpbrk(line, "\r\n");
		if (nl) *nl = '\0';
		char* value = strchr(line, '=');
		if (!value) continue;
		*value++ = '\0';
		if (!strcmp(line, "role")) out->role = !strcmp(value, "client") ? NS_ROLE_CLIENT : NS_ROLE_HOST;
		else if (!strcmp(line, "peer")) snprintf(out->host, sizeof(out->host), "%s", value);
		else if (!strcmp(line, "adhoc_ssid") && NS_validAdhocSsid(value))
			snprintf(out->network, sizeof(out->network), "%s", value);
		else if (!strcmp(line, "adhoc_psk") && NS_validAdhocPsk(value))
			snprintf(out->psk, sizeof(out->psk), "%s", value);
	}
	fclose(f);
	if (out->role == NS_ROLE_HOST && !out->network[0] && ap_hostapd_alive()) {
		/* Upgrade an already-running host created before host metadata was
		 * written into the shared session record. */
		f = fopen("/tmp/netplay_hostapd.conf", "r");
		while (f && fgets(line, sizeof(line), f)) {
			char value[NS_PSK_LEN];
			if (sscanf(line, "ssid=%23s", value) == 1)
				snprintf(out->network, sizeof(out->network), "%s", value);
			else if (sscanf(line, "wpa_passphrase=%23s", value) == 1)
				snprintf(out->psk, sizeof(out->psk), "%s", value);
		}
		if (f) fclose(f);
	}

	out->broker_running = broker_pid() != 0;

	/* The session link's view (sessionlink.h), either role. */
	snprintf(path, sizeof(path), "%s/link.status", ns_state);
	f = fopen(path, "r");
	while (f && fgets(line, sizeof(line), f)) {
		char* nl = strpbrk(line, "\r\n");
		if (nl) *nl = '\0';
		char* value = strchr(line, '=');
		if (!value) continue;
		*value++ = '\0';
		if (!strcmp(line, "link")) snprintf(out->link, sizeof(out->link), "%s", value);
		else if (!strcmp(line, "peer_nick")) snprintf(out->peer_nick, sizeof(out->peer_nick), "%s", value);
		else if (!strcmp(line, "route")) snprintf(out->link_route, sizeof(out->link_route), "%s", value);
		else if (!strcmp(line, "rtt_ms")) out->link_rtt_ms = atoi(value);
		else if (!strcmp(line, "players")) out->player_count = atoi(value);
		else if (!strcmp(line, "you")) out->you = atoi(value);
		else {
			int n;
			char field[8] = "";
			if (sscanf(line, "player_%d_%7s", &n, field) != 2 || n < 1 || n > 4) continue;
			if (!strcmp(field, "nick")) snprintf(out->player[n - 1].nick, sizeof(out->player[0].nick), "%s", value);
			else if (!strcmp(field, "state")) snprintf(out->player[n - 1].state, sizeof(out->player[0].state), "%s", value);
		}
	}
	if (f) fclose(f);

	if (out->role != NS_ROLE_HOST || !out->broker_running) return true;

	snprintf(path, sizeof(path), "%s/broker.status", ns_state);
	f = fopen(path, "r");
	if (!f) return true;
	while (fgets(line, sizeof(line), f)) {
		char* nl = strpbrk(line, "\r\n");
		if (nl) *nl = '\0';
		int i;
		if (sscanf(line, "guest_count=%d", &i) == 1) {
			out->guest_count = i < 0 ? 0 : i > 4 ? 4 : i;
			continue;
		}
		char* value = strchr(line, '=');
		if (!value) continue;
		*value++ = '\0';
		/* sscanf counts conversions, not literals: "guest_%d_id" matches
		 * guest_0_ip too, so check the field name after the number. */
		char field[4] = "";
		if (sscanf(line, "guest_%d_%3s", &i, field) != 2 || i < 0 || i >= 4) continue;
		if (!strcmp(field, "id"))
			snprintf(out->guest[i].id, sizeof(out->guest[i].id), "%s", value);
		else if (!strcmp(field, "ip"))
			snprintf(out->guest[i].ip, sizeof(out->guest[i].ip), "%s", value);
	}
	fclose(f);
	return true;
}

/* Start a detached netplay-broker.elf with `mode` as its argument (NULL for
 * the host broker), logging to `log_name` in the state directory. */
static pid_t spawn_broker(const char* mode, const char* log_name) {
	char executable[512];
	snprintf(executable, sizeof(executable), "%s/bin/%s/netplay-broker.elf", ns_pak, ns_platform);
	if (access(executable, X_OK) != 0) return -1;

	pid_t pid = fork();
	if (pid != 0) return pid;
	setsid();
	char log_path[512];
	snprintf(log_path, sizeof(log_path), "%s/%s", ns_state, log_name);
	int log_fd = open(log_path, O_WRONLY | O_CREAT | O_APPEND, 0644);
	int null_fd = open("/dev/null", O_RDONLY);
	if (null_fd >= 0) { dup2(null_fd, STDIN_FILENO); close(null_fd); }
	if (log_fd >= 0) {
		dup2(log_fd, STDOUT_FILENO);
		dup2(log_fd, STDERR_FILENO);
		if (log_fd > STDERR_FILENO) close(log_fd);
	}
	long max_fd = sysconf(_SC_OPEN_MAX);
	if (max_fd < 0 || max_fd > 4096) max_fd = 4096;
	for (int fd = STDERR_FILENO + 1; fd < max_fd; fd++) close(fd);
	setenv("SDCARD_PATH", ns_sd, 1);
	setenv("PLATFORM", ns_platform, 1);
	execl(executable, executable, mode, (char*)NULL);
	_exit(127);
}

bool NS_brokerStart(char* err, int errlen) {
	if (broker_pid()) return true;
	char stale[512];
	snprintf(stale, sizeof(stale), "%s/broker.pid", ns_state); remove(stale);
	snprintf(stale, sizeof(stale), "%s/broker.status", ns_state); remove(stale);

	pid_t pid = spawn_broker(NULL, "broker.log");
	if (pid < 0) {
		snprintf(err, errlen, "persistent host broker is missing or could not start");
		return false;
	}

	for (int i = 0; i < 30; i++) {
		usleep(100 * 1000);
		snprintf(stale, sizeof(stale), "%s/broker.status", ns_state);
		if (broker_pid() && file_exists(stale)) return true;
		if (kill(pid, 0) != 0 && errno == ESRCH) break;
	}
	waitpid(pid, NULL, WNOHANG);
	snprintf(err, errlen, "host broker did not start");
	return false;
}

void NS_brokerStop(void) {
	int pid = broker_pid();
	if (pid) {
		kill(pid, SIGTERM);
		for (int i = 0; i < 20 && kill(pid, 0) == 0; i++) {
			int status;
			if (waitpid(pid, &status, WNOHANG) == pid) break;
			usleep(100 * 1000);
		}
		if (kill(pid, 0) == 0) kill(pid, SIGKILL);
		waitpid(pid, NULL, WNOHANG);
	}
	char path[512];
	snprintf(path, sizeof(path), "%s/broker.pid", ns_state); remove(path);
	snprintf(path, sizeof(path), "%s/broker.status", ns_state); remove(path);
}

/* Ending a session reaches the guests.
 *
 * A host that ended its session used to leave its guests armed: on ad hoc they
 * waited for the watchdog's three strikes to notice the network had gone, and
 * a guest whose app was reopened first got its WiFi back but kept a session to
 * a host that no longer existed (2026-10-26). Now the host says so, and the
 * guest agent (netplay-broker.elf --guest, running for a guest's session) ends
 * the guest's session and, after an ad hoc one, restores its WiFi.
 *
 * One UDP datagram, sent three times: to every guest the host knows of (the
 * broker's table, and the AP's own station list in case a guest joined since
 * the broker last looked), and as broadcasts on the AP's subnet and the LAN.
 * A guest only acts on it from its own session's host address. */
#define SESSION_END_PORT 55440
static const char session_end_magic[] = "NETPLAY-END 1";
static const char session_end_ack[] = "NETPLAY-END-ACK 1";
static const char session_end_poll[] = "NETPLAY-POLL 1";

static void send_session_end(int fd, const char* ip) {
	struct sockaddr_in to;
	memset(&to, 0, sizeof(to));
	to.sin_family = AF_INET;
	to.sin_port = htons(SESSION_END_PORT);
	if (inet_pton(AF_INET, ip, &to.sin_addr) != 1) return;
	sendto(fd, session_end_magic, sizeof(session_end_magic) - 1, 0,
	       (struct sockaddr*)&to, sizeof(to));
}

/* Host: the session link lists a guest whose link is down (lost). */
static bool link_any_lost(void) {
	char path[512], line[160];
	snprintf(path, sizeof(path), "%s/link.status", ns_state);
	FILE* f = fopen(path, "r");
	if (!f) return true;
	bool lost = false;
	int seat, pos;
	while (fgets(line, sizeof(line), f)) {
		pos = 0;
		if (sscanf(line, "player_%d_state=%n", &seat, &pos) == 1 && pos && !strncmp(line + pos, "lost", 4))
			lost = true;
	}
	fclose(f);
	return lost;
}

static void notify_guests_session_end(void) {
	NS_SessionInfo s;
	if (!NS_sessionInfo(&s) || s.role != NS_ROLE_HOST) return;
	/* The session link first (the broker holds it, so before it stops): the
	 * only way an internet guest hears it, and a LAN guest's agent answers
	 * there. The datagrams below follow for a guest from before the link;
	 * a guest acts on the end once. */
	if (s.broker_running) {
		char reply[32] = "";
		SL_request(ns_state, "END", reply, sizeof(reply), 2500);
		ns_log("session end over the link: %s\n", reply[0] ? reply : "no answer");
		/* ENDED: every linked guest heard it, so the datagrams would only
		 * spend 4 s - unless a guest's link is down just now (lost), or a
		 * two-player guest has none. */
		if (!strcmp(reply, "ENDED") && (s.guest_count <= 1 || !link_any_lost())) return;
	}
	NS_Client clients[NS_MAX_CLIENTS];
	int stations = NS_hotspotClients(clients, NS_MAX_CLIENTS);

	int fd = socket(AF_INET, SOCK_DGRAM, 0);
	if (fd < 0) return;
	int on = 1;
	setsockopt(fd, SOL_SOCKET, SO_BROADCAST, &on, sizeof(on));
	/* On the agents' port, so their polls reach us while we end: a guest in
	 * power save is awake just after it sends, and our answer to its poll
	 * gets through where a notice pushed at it while it dozed did not. */
	setsockopt(fd, SOL_SOCKET, SO_REUSEADDR, &on, sizeof(on));
	struct sockaddr_in me;
	memset(&me, 0, sizeof(me));
	me.sin_family = AF_INET;
	me.sin_port = htons(SESSION_END_PORT);
	me.sin_addr.s_addr = htonl(INADDR_ANY);
	if (bind(fd, (struct sockaddr*)&me, sizeof(me)) != 0)
		ns_log("session end: cannot listen for guests' polls (%s)\n", strerror(errno));
	/* Repeated until every known guest acknowledges, 250 ms apart, for up
	 * to 4 s. A guest in power save behind an H700's AP missed bursts - one
	 * of 180 ms, then one of 1.5 s - and came home by its watchdog a minute
	 * later. The agent's ACK is how we know it was heard. */
	bool acked[4] = { false, false, false, false };
	int want = s.guest_count < 4 ? s.guest_count : 4;
	int got = 0;
	struct timeval tv = { .tv_sec = 0, .tv_usec = 250 * 1000 };
	setsockopt(fd, SOL_SOCKET, SO_RCVTIMEO, &tv, sizeof(tv));
	int round = 0, polled = 0;
	for (; round < 16 && (got < want || round < 2); round++) {
		for (int i = 0; i < s.guest_count; i++) if (i >= 4 || !acked[i]) send_session_end(fd, s.guest[i].ip);
		for (int i = 0; i < stations; i++) send_session_end(fd, clients[i].ip);
		if (hotspot_processes_alive()) send_session_end(fd, "10.0.0.255");
		send_session_end(fd, "255.255.255.255");
		/* Collect ACKs until this round's 250 ms are up. */
		struct timeval start, now;
		gettimeofday(&start, NULL);
		for (;;) {
			char buf[64];
			struct sockaddr_in from;
			socklen_t fromlen = sizeof(from);
			ssize_t n = recvfrom(fd, buf, sizeof(buf), 0, (struct sockaddr*)&from, &fromlen);
			if (n == (ssize_t)(sizeof(session_end_poll) - 1) && !memcmp(buf, session_end_poll, (size_t)n)) {
				sendto(fd, session_end_magic, sizeof(session_end_magic) - 1, 0,
				       (struct sockaddr*)&from, fromlen);
				polled++;
			}
			if (n == (ssize_t)(sizeof(session_end_ack) - 1) && !memcmp(buf, session_end_ack, (size_t)n)) {
				char ip[NS_IP_LEN];
				inet_ntop(AF_INET, &from.sin_addr, ip, sizeof(ip));
				for (int i = 0; i < want; i++)
					if (!acked[i] && !strcmp(ip, s.guest[i].ip)) { acked[i] = true; got++; }
			}
			gettimeofday(&now, NULL);
			if ((now.tv_sec - start.tv_sec) * 1000 + (now.tv_usec - start.tv_usec) / 1000 >= 250) break;
			if (n < 0 && errno != EAGAIN && errno != EWOULDBLOCK && errno != EINTR) break;
		}
	}
	close(fd);
	ns_log("told the guests the session is over (%d known, %d on the AP; %d of %d acknowledged after %d round(s), %d poll(s) answered)\n",
	       s.guest_count, stations, got, want, round, polled);
}

bool NS_guestAgentStart(void) {
	NS_SessionInfo s;
	if (!NS_sessionInfo(&s) || s.role != NS_ROLE_CLIENT) return false;
	pid_t pid = spawn_broker("--guest", "guest.log");
	if (pid < 0) { ns_log("guest agent is missing - host session ends will not reach us\n"); return false; }
	waitpid(pid, NULL, WNOHANG);
	return true;
}

/* The guest agent: runs for a guest's session and ends it when the host says
 * the session is over. Exits on its own once the session is gone some other
 * way. A second agent for the same session finds the port taken and leaves. */
static volatile bool agent_host_ended;
void (*NS_guestAgentBeforeEnd)(void);

void NS_guestAgentHostEnded(void) { agent_host_ended = true; }

/* The host ended the session: this device's end of it. */
static void agent_end_session(void) {
	if (NS_guestAgentBeforeEnd) NS_guestAgentBeforeEnd();
	/* After an ad hoc session the host's network is going away with it:
	 * put the station network back now rather than after the watchdog's
	 * strikes, and before ending the session, whose own restore only runs
	 * while the host's network is still there. */
	char record[512];
	snprintf(record, sizeof(record), "%s/wifi_restore", ns_state);
	if (file_exists(record)) NS_wifiRestore();
	NS_endSession();
}

int NS_guestAgentRun(void) {
	NS_SessionInfo s;
	if (!NS_sessionInfo(&s) || s.role != NS_ROLE_CLIENT) return 1;
	struct in_addr host;
	if (inet_pton(AF_INET, s.host, &host) != 1) {
		/* An internet session: no address to listen to, only the session
		 * link (the broker's --guest runs it beside us). */
		ns_log("guest agent: no host address - the session link carries the end\n");
		while (NS_isArmed() && !agent_host_ended) usleep(500 * 1000);
		if (agent_host_ended) {
			ns_log("guest agent: the host ended the session (link)\n");
			agent_end_session();
		}
		return 0;
	}

	int fd = socket(AF_INET, SOCK_DGRAM, 0);
	if (fd < 0) return 1;
	struct sockaddr_in me;
	memset(&me, 0, sizeof(me));
	me.sin_family = AF_INET;
	me.sin_port = htons(SESSION_END_PORT);
	me.sin_addr.s_addr = htonl(INADDR_ANY);
	/* The previous session's agent can still hold the port for a moment
	 * while it puts WiFi back (a minute on an H700). Wait for it rather than
	 * leave this session with nobody listening for its end. */
	bool waited = false;
	while (bind(fd, (struct sockaddr*)&me, sizeof(me)) != 0) {
		if (!waited) ns_log("guest agent: port %d taken - waiting for it\n", SESSION_END_PORT);
		waited = true;
		if (!NS_isArmed()) { close(fd); return 0; }
		sleep(1);
	}
	ns_log("guest agent: watching for the end of the session with %s\n", s.host);

	struct sockaddr_in host_addr;
	memset(&host_addr, 0, sizeof(host_addr));
	host_addr.sin_family = AF_INET;
	host_addr.sin_port = htons(SESSION_END_PORT);
	host_addr.sin_addr = host;
	int invites = NS_inviteListen();
	for (;;) {
		/* Ask as well as listen: in power save we are awake just after we
		 * send, so the host's answer arrives where its pushed notice, sent
		 * while we dozed, was lost behind an H700's AP. Nobody answers until
		 * the host is ending the session. When the TCP session link is up,
		 * the host delivers END over the link instead, so skip the UDP poll. */
		if (!SL_isConnected())
			sendto(fd, session_end_poll, sizeof(session_end_poll) - 1, 0,
			       (struct sockaddr*)&host_addr, sizeof(host_addr));
		struct pollfd p[2] = { { .fd = fd, .events = POLLIN }, { .fd = invites, .events = POLLIN } };
		int ready = poll(p, invites >= 0 ? 2 : 1, 1000);
		if (!NS_isArmed()) { ns_log("guest agent: session ended here - exiting\n"); break; }
		if (agent_host_ended) {
			ns_log("guest agent: the host ended the session (link)\n");
			close(fd);
			fd = -1;
			agent_end_session();
			break;
		}
		if (invites >= 0 && (p[1].revents & POLLIN)) NS_inviteTick();
		if (ready <= 0 || !(p[0].revents & POLLIN)) continue;

		char buf[64];
		struct sockaddr_in from;
		socklen_t fromlen = sizeof(from);
		ssize_t n = recvfrom(fd, buf, sizeof(buf), 0, (struct sockaddr*)&from, &fromlen);
		if (n != (ssize_t)(sizeof(session_end_magic) - 1) || memcmp(buf, session_end_magic, (size_t)n)) continue;
		if (from.sin_addr.s_addr != host.s_addr) continue;

		ns_log("guest agent: the host ended the session\n");
		/* Tell the host it was heard, so it can stop repeating. Twice: the
		 * ACK can be lost the same way the notice was. */
		for (int i = 0; i < 2; i++)
			sendto(fd, session_end_ack, sizeof(session_end_ack) - 1, 0,
			       (struct sockaddr*)&from, fromlen);
		/* Free the port before the slow part, for the next session's agent. */
		close(fd);
		fd = -1;
		agent_end_session();
		break;
	}
	if (fd >= 0) close(fd);
	return 0;
}

/* Game invitations. Launching a game during a session offers it to the other
 * device: the launcher hook runs netplay-broker.elf --invite, which sends one
 * UDP datagram until it is acknowledged, and the receiving side - the host's
 * broker or the guest's agent - hands it to launcher/invite.sh, which asks the
 * player over spruce's menu. Either side can invite the other.
 *
 * NETPLAY-INVITE 1\n<nonce>\n<system folder>\n<rom path under Roms/>\n<core>\n<nick>
 *
 * Only the session peer is listened to: a guest takes invitations from its
 * host's address alone, and a host from the guests it knows or any address on
 * its own ad hoc subnet. The same nonce is acted on once, however often it is
 * repeated. */
#define INVITE_PORT 55441
static const char invite_magic[] = "NETPLAY-INVITE 1";
static const char invite_ack[] = "NETPLAY-INVITE-ACK 1";
static int invite_fd = -1;
static char invite_seen[8][24];
static int invite_seen_next;

int NS_inviteListen(void) {
	if (invite_fd >= 0) return invite_fd;
	int fd = socket(AF_INET, SOCK_DGRAM, 0);
	if (fd < 0) return -1;
	int on = 1;
	setsockopt(fd, SOL_SOCKET, SO_REUSEADDR, &on, sizeof(on));
	struct sockaddr_in me;
	memset(&me, 0, sizeof(me));
	me.sin_family = AF_INET;
	me.sin_port = htons(INVITE_PORT);
	me.sin_addr.s_addr = htonl(INADDR_ANY);
	if (bind(fd, (struct sockaddr*)&me, sizeof(me)) != 0) {
		ns_log("invitations: cannot listen on %d (%s)\n", INVITE_PORT, strerror(errno));
		close(fd);
		return -1;
	}
	fcntl(fd, F_SETFL, fcntl(fd, F_GETFL, 0) | O_NONBLOCK);
	invite_fd = fd;
	return fd;
}

static bool invite_from_peer(const NS_SessionInfo* s, const struct in_addr* from) {
	char ip[NS_IP_LEN];
	inet_ntop(AF_INET, from, ip, sizeof(ip));
	if (s->role == NS_ROLE_CLIENT) return !strcmp(ip, s->host);
	for (int i = 0; i < s->guest_count && i < 4; i++)
		if (!strcmp(ip, s->guest[i].ip)) return true;
	/* The host's table can be empty (over plain WiFi it only fills from the
	 * AP's station list), so a host also takes its own subnet: its ad hoc
	 * network, or the LAN both devices share. */
	char mine[NS_IP_LEN];
	if (!NS_localIP(mine, sizeof(mine))) return false;
	const char* dot = strrchr(mine, '.');
	/* Not our own broadcast coming back. */
	return dot && strcmp(ip, mine) && !strncmp(ip, mine, (size_t)(dot - mine) + 1);
}

/* fields: system, rom, core, nick, and the session link's nonce ("" from
 * the old datagrams, which take no answer back). */
static void invite_run_handler(char* const fields[5]) {
	char script[512];
	snprintf(script, sizeof(script), "%s/launcher/invite.sh", ns_pak);
	if (access(script, R_OK) != 0) { ns_log("invitations: no %s on this firmware\n", script); return; }
	pid_t pid = fork();
	if (pid != 0) { if (pid > 0) waitpid(pid, NULL, 0); return; }
	setsid();
	if (fork() != 0) _exit(0);   /* orphaned, so nobody has to reap it */
	long max_fd = sysconf(_SC_OPEN_MAX);
	if (max_fd < 0 || max_fd > 4096) max_fd = 4096;
	for (int fd = STDERR_FILENO + 1; fd < max_fd; fd++) close(fd);
	setenv("SDCARD_PATH", ns_sd, 1);
	setenv("PLATFORM", ns_platform, 1);
	execl("/bin/sh", "sh", script, "receive", fields[0], fields[1], fields[2], fields[3], fields[4], (char*)NULL);
	_exit(127);
}

void NS_inviteTick(void) {
	if (invite_fd < 0) return;
	for (;;) {
		char buf[1024];
		struct sockaddr_in from;
		socklen_t fromlen = sizeof(from);
		ssize_t n = recvfrom(invite_fd, buf, sizeof(buf) - 1, 0, (struct sockaddr*)&from, &fromlen);
		if (n <= 0) return;
		buf[n] = '\0';
		char* field[7];
		int count = 0;
		for (char *p = buf, *nl; count < 7; p = nl + 1) {
			field[count++] = p;
			if (!(nl = strchr(p, '\n'))) break;
			*nl = '\0';
		}
		if (count != 6 || strcmp(field[0], invite_magic) || strlen(field[1]) >= sizeof(invite_seen[0]) ||
		    strstr(field[3], "..")) continue;
		NS_SessionInfo s;
		if (!NS_sessionInfo(&s) || !invite_from_peer(&s, &from.sin_addr)) continue;

		char ack[64];
		int len = snprintf(ack, sizeof(ack), "%s\n%s", invite_ack, field[1]);
		sendto(invite_fd, ack, (size_t)len, 0, (struct sockaddr*)&from, fromlen);
		bool seen = false;
		for (int i = 0; i < 8; i++) if (!strcmp(invite_seen[i], field[1])) seen = true;
		if (seen) continue;
		snprintf(invite_seen[invite_seen_next], sizeof(invite_seen[0]), "%s", field[1]);
		invite_seen_next = (invite_seen_next + 1) % 8;
		ns_log("invitation from %s: %s with %s\n", field[5], field[3], field[4]);
		invite_run_handler((char* const[]){ field[2], field[3], field[4], field[5], "" });
	}
}

void NS_inviteRun(const char* system, const char* rom, const char* core, const char* nick, const char* nonce) {
	if (strstr(rom, "..")) return;
	invite_run_handler((char* const[]){ (char*)system, (char*)rom, (char*)core, (char*)nick, (char*)nonce });
}

static void invite_send_to(int fd, const char* ip, const char* msg, size_t len) {
	struct sockaddr_in to;
	memset(&to, 0, sizeof(to));
	to.sin_family = AF_INET;
	to.sin_port = htons(INVITE_PORT);
	if (inet_pton(AF_INET, ip, &to.sin_addr) != 1) return;
	sendto(fd, msg, len, 0, (struct sockaddr*)&to, sizeof(to));
}

bool NS_inviteSend(const char* system, const char* rom, const char* core) {
	NS_SessionInfo s;
	if (!NS_sessionInfo(&s)) return false;
	char nick[NS_NICK_LEN];
	NS_nickname(nick, sizeof(nick));
	struct timeval now;
	gettimeofday(&now, NULL);
	char msg[1024];
	int len = snprintf(msg, sizeof(msg), "%s\n%lx%05lx%x\n%s\n%s\n%s\n%s", invite_magic,
	                   (unsigned long)now.tv_sec, (unsigned long)now.tv_usec, (unsigned)getpid() & 0xfff,
	                   system, rom, core, nick);
	if (len <= 0 || len >= (int)sizeof(msg)) return false;
	const char* nonce_start = strchr(msg, '\n') + 1;
	char nonce[24];
	snprintf(nonce, sizeof(nonce), "%.*s", (int)(strchr(nonce_start, '\n') - nonce_start), nonce_start);

	int fd = socket(AF_INET, SOCK_DGRAM, 0);
	if (fd < 0) return false;
	int on = 1;
	setsockopt(fd, SOL_SOCKET, SO_BROADCAST, &on, sizeof(on));
	struct timeval tv = { .tv_sec = 0, .tv_usec = 250 * 1000 };
	setsockopt(fd, SOL_SOCKET, SO_RCVTIMEO, &tv, sizeof(tv));
	bool acked = false;
	/* Every 250 ms for up to 4 s, like the session end: a receiver in power
	 * save hears a repeat it missed the first time. */
	for (int round = 0; round < 16 && !acked; round++) {
		if (s.role == NS_ROLE_CLIENT) invite_send_to(fd, s.host, msg, (size_t)len);
		else {
			for (int i = 0; i < s.guest_count && i < 4; i++) invite_send_to(fd, s.guest[i].ip, msg, (size_t)len);
			if (s.network[0]) invite_send_to(fd, "10.0.0.255", msg, (size_t)len);
			invite_send_to(fd, "255.255.255.255", msg, (size_t)len);
		}
		char buf[64];
		ssize_t n;
		while ((n = recv(fd, buf, sizeof(buf) - 1, 0)) > 0) {
			buf[n] = '\0';
			char* nl = strchr(buf, '\n');
			if (nl && !strncmp(buf, invite_ack, (size_t)(nl - buf)) && !strcmp(nl + 1, nonce)) acked = true;
		}
	}
	close(fd);
	ns_log("invitation for %s %s: %s\n", system, rom, acked ? "acknowledged" : "no answer");
	return acked;
}

void NS_setArmProtocol(NS_Protocol protocol) { arm_protocol = protocol; }
NS_Protocol NS_armProtocol(void) { return arm_protocol; }

void NS_sanitizeNickname(char* nick) {
	char* w = nick;
	for (const char* r = nick; *r && w - nick < NS_NICK_LEN - 1; r++)
		if (*r >= 0x20 && *r < 0x7f && *r != '=') *w++ = *r;
	*w = '\0';
	while (w > nick && w[-1] == ' ') *--w = '\0';
}

/* True when the file contains needle; for model strings inside a binary. */
static bool file_contains(const char* path, const char* needle) {
	FILE* f = fopen(path, "rb");
	if (!f) return false;
	size_t nl = strlen(needle);
	char buf[65536 + 64];
	size_t keep = 0, n;
	bool found = false;
	while (!found && (n = fread(buf + keep, 1, sizeof(buf) - 64 - keep, f)) > 0) {
		size_t have = keep + n;
		for (size_t i = 0; i + nl <= have; i++)
			if (buf[i] == needle[0] && !memcmp(buf + i, needle, nl)) { found = true; break; }
		keep = have < nl ? have : nl - 1;
		memmove(buf, buf + have - keep, keep);
	}
	fclose(f);
	return found;
}

/* A DSperate that can play a Netplay session: the LAN flags, and
 * DS_LAN_TIMEOUT_MS, which arrived with Netplay's fixes (a guest that keeps
 * trying until its host answers, the configurable MP wait, begin() for a
 * transport attached while the radio is on, VCOUNT writes). Upstream has them
 * from v3.5.0 (bmpriest/DSperate#47), which spruce ships; NextUI's DSP.pak
 * carries them as patches 0101-0107 on v3.0.5. An older DSperate reads as
 * present but not ready. */
bool NS_dsperateLanAvailable(const char* path) {
	return file_contains(path, "--lan-host") && file_contains(path, "--lan-join") &&
	       file_contains(path, "--no-autoload") && file_contains(path, "DS_LAN_TIMEOUT_MS");
}

/* A name a person would recognise: the setting; else what NextUI calls the
 * device (its launcher exports DEVICE, and TRIMUI_MODEL on the TrimUIs, from
 * the stock MainUI's own model string, which is read here too when the app
 * runs without NextUI's environment, as under --ctl); else a device-tree
 * model that reads like a name (on the Brick it is the SoC, "sun50iw10", so
 * one without a space is not used); else the platform's family name. */
void NS_nickname(char* out, int len) {
	if (len <= 0) return;
	out[0] = '\0';
	if (NS_settings()->nickname[0]) {
		snprintf(out, len, "%s", NS_settings()->nickname);
		return;
	}
#ifdef NETPLAY_ANDROID
	/* The front end knows the model's name; the device tree names the SoC. */
	const char* name = getenv("NETPLAY_DEVICE_NAME");
	if (name && name[0]) {
		snprintf(out, len, "%.31s", name);
		NS_sanitizeNickname(out);
		if (out[0]) return;
	}
#endif
	static const struct { const char* device; const char* name; } DEVICES[] = {
		{ "brick", "TrimUI Brick" }, { "brickpro", "TrimUI Brick Pro" },
		{ "smartpro", "TrimUI Smart Pro" }, { "smartpros", "TrimUI Smart Pro S" },
		{ "my282", "Miyoo A30" }, { "my285", "Miyoo Mini Flip" }, { "my355", "Miyoo Flip" },
		{ "mmp", "Miyoo Mini Plus" },   /* Onion's launcher, from /tmp/deviceModel 354 */
	};
	const char* device = getenv("DEVICE");
	const char* trimui = getenv("TRIMUI_MODEL");
	if ((!device || !device[0]) && (!trimui || !trimui[0])) {
		/* Longest first: "Trimui Brick" is a prefix of "Trimui Brick Pro". */
		static const char* MAINUI = "/usr/trimui/bin/MainUI";
		if (file_contains(MAINUI, "Trimui Brick Pro")) device = "brickpro";
		else if (file_contains(MAINUI, "Trimui Brick")) device = "brick";
		else if (file_contains(MAINUI, "Trimui Smart Pro")) device = "smartpro";
	}
	if (trimui && !strcmp(trimui, "Trimui Brick Pro")) device = "brickpro";
	else if (trimui && !strcmp(trimui, "Trimui Brick")) device = "brick";
	for (size_t i = 0; device && i < sizeof(DEVICES) / sizeof(DEVICES[0]); i++)
		if (!strcmp(device, DEVICES[i].device)) {
			snprintf(out, len, "%s", DEVICES[i].name);
			return;
		}
	FILE* f = fopen("/proc/device-tree/model", "r");
	if (f) {
		char model[64] = "";
		size_t n = fread(model, 1, sizeof(model) - 1, f);
		fclose(f);
		model[n] = '\0';
		if (strchr(model, ' ')) {
			snprintf(out, len, "%.31s", model);
			NS_sanitizeNickname(out);
			if (out[0]) return;
		}
	}
	static const struct { const char* platform; const char* name; } FAMILIES[] = {
		{ "tg5040", "TrimUI" }, { "tg5050", "TrimUI Smart Pro S" }, { "my282", "Miyoo A30" },
		{ "my285", "Miyoo Mini Flip" },
		{ "my355", "Miyoo Flip" }, { "h700", "Anbernic H700" },
	};
	for (size_t i = 0; i < sizeof(FAMILIES) / sizeof(FAMILIES[0]); i++)
		if (!strcmp(ns_platform, FAMILIES[i].platform)) {
			snprintf(out, len, "%s", FAMILIES[i].name);
			return;
		}
	snprintf(out, len, "%s", ns_platform);
}

bool NS_probeRetroArch(const char* ip, int timeout_ms) {
	struct sockaddr_in a;
	memset(&a, 0, sizeof(a));
	a.sin_family = AF_INET;
	a.sin_port = htons(55435);
	if (!ip || inet_pton(AF_INET, ip, &a.sin_addr) != 1) return false;
	int fd = socket(AF_INET, SOCK_STREAM, 0);
	if (fd < 0) return false;
	fcntl(fd, F_SETFL, fcntl(fd, F_GETFL, 0) | O_NONBLOCK);
	bool listening = false, answered = false;
	if (connect(fd, (struct sockaddr*)&a, sizeof(a)) == 0 || errno == EINPROGRESS) {
		struct pollfd p = { fd, POLLOUT, 0 };
		int soerr = 0;
		socklen_t sl = sizeof(soerr);
		listening = poll(&p, 1, timeout_ms) == 1 &&
		            getsockopt(fd, SOL_SOCKET, SO_ERROR, &soerr, &sl) == 0 && !soerr;
		if (listening) {
			uint32_t poke = htonl(0x504F4B45u); /* POKE */
			if (send(fd, &poke, sizeof(poke), MSG_NOSIGNAL) == (ssize_t)sizeof(poke)) {
				uint32_t magic = 0;
				struct pollfd r = { fd, POLLIN, 0 };
				if (poll(&r, 1, timeout_ms) == 1 &&
				    recv(fd, &magic, sizeof(magic), MSG_WAITALL) == (ssize_t)sizeof(magic))
					answered = ntohl(magic) == 0x52414E50u; /* RANP */
			}
		}
	}
	close(fd);
	/* A RetroArch host only answers POKE from its frame loop, so one whose
	 * menu is still open accepts the connection (the kernel does) and says
	 * nothing. Nothing of Netplay's own listens on 55435 outside a RetroArch
	 * session, so an accepting port is taken as RetroArch either way. */
	ns_log("RetroArch probe of %s:55435: %s\n", ip,
	       answered ? "a RetroArch host answered" :
	       listening ? "port open but silent (RetroArch with its menu open?) - taking it as RetroArch" :
	       "nothing listening");
	return listening;
}

static struct { bool on; char room[8], passkey[16]; } inet_arm;

void NS_setInternet(const char* room, const char* passkey) {
	inet_arm.on = room && passkey;
	snprintf(inet_arm.room, sizeof(inet_arm.room), "%.4s", room ? room : "");
	snprintf(inet_arm.passkey, sizeof(inet_arm.passkey), "%.8s", passkey ? passkey : "");
}

bool NS_internetArming(char* room, int room_len, char* passkey, int passkey_len) {
	if (!inet_arm.on) return false;
	if (room) snprintf(room, room_len, "%s", inet_arm.room);
	if (passkey) snprintf(passkey, passkey_len, "%s", inet_arm.passkey);
	return true;
}

bool NS_arm(NS_Role role, const char* peer_ip, char* err, int errlen) {
	char path[512];
	NS_Protocol protocol = arm_protocol;
	arm_protocol = NS_PROTO_LINKPLAY;

	snprintf(path, sizeof(path), "%s/session.conf", ns_state);
	FILE* f = fopen(path, "w");
	if (!f) {
		snprintf(err, errlen, "cannot write session.conf");
		return false;
	}

	/* No mode= line. The shim reads the core's library_name and decides, so a
	 * single armed session covers every system. Writing one here would pin all
	 * of them to whichever mode was picked before a game was even chosen.
	 * Hand-editing mode=netplay or mode=link into this file still overrides. */

	/* A new arm must never inherit a checkpoint from an older play session of
	 * the same ROM. The identifier is local to each device; it only namespaces
	 * that device's /tmp checkpoint and therefore need not be negotiated. */
	unsigned char nonce[16];
	memset(nonce, 0, sizeof(nonce));
	FILE* random = fopen("/dev/urandom", "rb");
	size_t random_bytes = 0;
	if (random) { random_bytes = fread(nonce, 1, sizeof(nonce), random); fclose(random); }
	if (random_bytes != sizeof(nonce)) {
		struct timeval now;
		gettimeofday(&now, NULL);
		memcpy(nonce, &now, sizeof(now) < sizeof(nonce) ? sizeof(now) : sizeof(nonce));
		nonce[sizeof(nonce) - 1] ^= (unsigned char)getpid();
	}
	for (size_t i = 0; i < sizeof(nonce); i++) fprintf(f, i ? "%02x" : "session_id=%02x", nonce[i]);
	fputc('\n', f);

	/* App-process persistence is intentional; cross-boot persistence is not.
	 * A boot identity lets the launcher discard an otherwise-valid session
	 * after a crash/reboot without using guest presence as a liveness signal. */
	FILE* boot = fopen("/proc/sys/kernel/random/boot_id", "r");
	if (boot) {
		char boot_id[80] = "";
		if (fgets(boot_id, sizeof(boot_id), boot)) {
			char* nl = strpbrk(boot_id, "\r\n");
			if (nl) *nl = '\0';
			if (boot_id[0]) fprintf(f, "boot_id=%s\n", boot_id);
		}
		fclose(boot);
	}

	/* Sized for the transport actually in use. Both sides reach the same answer
	 * because a client only holds an ad hoc address when it joined this host's
	 * network, and the host only serves one when it is hosting ad hoc.
	 *
	 * This is a safety floor, not merely a startup guess. The shim can raise it
	 * when measured RTT requires more room, but a couple of quiet handshake
	 * probes cannot lower it: later jitter is what the window must survive. The
	 * transport selection is information the shim cannot infer on its own. */
	bool adhoc = hotspot_running || joined_hotspot;
	/* Over the cable: the host started the link for this session, and a
	 * guest's peer is the far end of it. */
	bool cable = role == NS_ROLE_HOST ? cable_pid() != 0
	           : peer_ip && (!strcmp(peer_ip, NS_CABLE_HOST_IP) || !strcmp(peer_ip, NS_CABLE_CLIENT_IP));
	fprintf(f, "input_delay=%d\n", cable ? NS_INPUT_DELAY_CABLE
	                             : adhoc ? NS_INPUT_DELAY_ADHOC : NS_INPUT_DELAY_WIFI);
	fprintf(f, "input_delay_auto=1\n");
	/* Rollback's floor delay, used only if the session turns rollback on.
	 * Whether it does is the host's decision, made in the core exchange
	 * (decide_rollback) and written there; nothing is written here, so a
	 * session that never exchanges (a RetroArch peer) stays lockstep. */
	fprintf(f, "rollback_delay=%d\n", adhoc ? 1 : 2);

	/* Kept in the session format while peer executable sharing is frozen. */
	fprintf(f, "share_cores=%d\n", NS_settings()->share_cores ? 1 : 0);
	fprintf(f, "compatibility_cores=%d\n", NS_settings()->compatibility_cores ? 1 : 0);
	fprintf(f, "force_compatibility=%d\n", NS_settings()->force_compatibility ? 1 : 0);
	fprintf(f, "hybrid_network=%d\n", NS_settings()->hybrid_network ? 1 : 0);
	fprintf(f, "verbose_logs=%d\n", NS_settings()->verbose_logs ? 1 : 0);
	/* These are local wishes until the manifest exchange replaces them with the
	 * intersection of artifacts/settings available on both devices. */
	fprintf(f, "instanced_gambatte=%d\n", instanced_core_enabled("gambatte") ? 1 : 0);
	fprintf(f, "instanced_mgba=%d\n", instanced_core_enabled("mgba") ? 1 : 0);
	if (protocol == NS_PROTO_LINKPLAY) {
		for (size_t k = 0; k < LINK_KEY_COUNT; k++) {
			const char* key = LINK_KEYS[k];
			char option_path[512], value[64];
			if (!link_option_path(key, option_path, sizeof(option_path)) ||
			    !opt_file_value(option_path, key, value, sizeof(value))) continue;
			if (!strcmp(key, "armgba_link_mode")) {
				if (!link_mode_plays(value)) continue;
				fprintf(f, "armgba_link_mode=%s\n", value);
			}
			fprintf(f, "option.%s=%s\n", key, value);
		}
	}

	/* Record the ad hoc network so the launch stub can put us back on it. The
	 * join done here does not survive the app exiting - the platform brings its
	 * own WiFi back up before the game ever starts. */
	/* Both sources were validated on the way in; checked again because this
	 * file is parsed line by line and its values reach shell scripts. */
	if (role == NS_ROLE_HOST && NS_validAdhocSsid(announce_ssid) &&
	    NS_validAdhocPsk(announce_psk)) {
		fprintf(f, "adhoc_ssid=%s\nadhoc_psk=%s\n", announce_ssid, announce_psk);
	} else if (joined_hotspot && NS_validAdhocSsid(joined_ssid) &&
	           NS_validAdhocPsk(joined_psk)) {
		fprintf(f, "adhoc_ssid=%s\nadhoc_psk=%s\n", joined_ssid, joined_psk);
	}

	char nick[NS_NICK_LEN];
	NS_nickname(nick, sizeof(nick));
	if (nick[0]) fprintf(f, "nick=%s\n", nick);
	if (protocol == NS_PROTO_RETROARCH) {
		/* The shim speaks RetroArch's protocol on RetroArch's port. There is
		 * no manifest exchange with a stock RetroArch, so the builds are
		 * chosen here: Netplay's compatibility cores are pinned to the
		 * revisions spruce's RetroArch ships, which is the first firmware
		 * this targets. A per-firmware set is retroarch-plan.md phase 9. */
		fprintf(f, "protocol=retroarch\nra_port=55435\n");
		/* The options the peer's RetroArch runs each core with; spruce's are
		 * the only set so far (cores/retroarch-options/README.md). */
		fprintf(f, "ra_options=%s/cores/retroarch-options/spruce\n", ns_pak);
		NS_CoreInfo cores[NS_MAX_MANIFEST];
		int n = NS_coreManifest(cores, NS_MAX_MANIFEST);
		for (int i = 0; i < n; i++)
			if (cores[i].compat_available) fprintf(f, "compat_core.%s=1\n", cores[i].core);
	}

	if (inet_arm.on) {
		/* Internet session: the game pairs through the rendezvous server and
		 * the encrypted path (shim/inet.c); the broker's join used the same
		 * room under purpose "broker". */
		fprintf(f, "transport=enet\ninet_room=%s\ninet_passkey=%s\ninet_purpose=game\n",
		        inet_arm.room, inet_arm.passkey);
		fprintf(f, "inet_rendezvous=%s\n", NS_settings()->rendezvous);
		/* One host token for the whole armed session: a game started after
		 * one that died takes the room back at once ("replaced") instead of
		 * meeting the dead process's registration ("taken") for up to a
		 * minute. Another device still cannot take it. */
		fputs("inet_token=", f);
		for (size_t i = 0; i < 8; i++) fprintf(f, "%02x", nonce[i]);
		fputc('\n', f);
		fprintf(f, "inet_stun=%s\n", NS_settings()->stun[0] ? NS_settings()->stun : "stun.cloudflare.com:3478");
	}

	if (role == NS_ROLE_HOST) {
		fprintf(f, "role=host\nport=55437\n");
		/* Host side of both link cores. Written unconditionally: an override for
		 * an option the core does not have is ignored, and the only cores that
		 * read these are the ones the shim puts in link mode anyway. */
		fprintf(f, "option.gambatte_gb_link_mode=Network Server\n");
		fprintf(f, "option.gambatte_gb_link_network_port=56400\n");
	} else if (!peer_ip) {
		/* An internet guest has no address to dial: the rendezvous finds it. */
		fprintf(f, "role=client\nport=55437\n");
	} else {
		fprintf(f, "role=client\nport=55437\npeer=%s\n", peer_ip);
		fprintf(f, "option.gambatte_gb_link_mode=Network Client\n");
		fprintf(f, "option.gambatte_gb_link_network_port=56400\n");
		/* gambatte encodes the peer address as twelve single-digit options,
		 * three per octet, each zero-padded then atoi'd. */
		unsigned o[4] = {0, 0, 0, 0};
		sscanf(peer_ip, "%u.%u.%u.%u", &o[0], &o[1], &o[2], &o[3]);
		int idx = 1;
		for (int i = 0; i < 4; i++) {
			char digits[4];
			snprintf(digits, sizeof(digits), "%03u", o[i] % 1000);
			for (int d = 0; d < 3; d++)
				fprintf(f, "option.gambatte_gb_link_network_server_ip_%d=%c\n",
				        idx++, digits[d]);
		}
	}
	fclose(f);

	/* Record which pak armed this session so shared emulator hooks (NextUI
	 * minarch.elf / launch stubs, spruce RetroArch / DS shadows) route to
	 * this pak even when Netplay.pak and Netplay-Beta.pak coexist on SD. */
	mkdir("/tmp/netplay", 0755);
	{
		FILE* ap = fopen("/tmp/netplay/active-pak", "w");
		if (ap) {
			fprintf(ap, "%s\n", ns_pak);
			fclose(ap);
		}
	}

	char cmd[1200];
	snprintf(cmd, sizeof(cmd), "cp '%s/session.conf' '%s/session'", ns_state, ns_state);
	if (system(cmd) != 0) {
		snprintf(err, errlen, "cannot activate session");
		return false;
	}

#ifdef NETPLAY_SPRUCE
	/* spruce starts every game through its RetroArch binary, so one shadow
	 * mounted over that covers every system; see launcher/ra-hook.sh. */
	snprintf(cmd, sizeof(cmd),
	         "PLATFORM='%s' sh '%s/launcher/ra-hook.sh' up 1>&2", ns_platform, ns_pak);
	if (system(cmd) != 0) {
		snprintf(err, errlen, "could not hook RetroArch");
		return false;
	}
	/* The DS emulators run outside RetroArch: spruce's DraStic and DSperate,
	 * Onion's DraStic (launcher/<firmware>/nds-hook.sh). */
	snprintf(cmd, sizeof(cmd), "sh '%s/launcher/nds-hook.sh' up 1>&2", ns_pak);
	if (system(cmd) != 0) {
		ns_log("DS wrapper unavailable; RetroArch remains armed\n");
	}
#else
	/* Bind mounts first, launch stubs only if that fails.
	 *
	 * The mount route writes nothing to the user's Emus tree - it stages a copy
	 * of each system pak and mounts it over the original in place. The stub
	 * route creates a directory per system under Emus/<PLATFORM>/ and is kept
	 * only for devices where mounting is unavailable. bind-mount.sh clears any
	 * stubs left by a previous version before mounting, so the two can never be
	 * active at once - an SD stub would shadow the mount and wrap twice.
	 * Its output goes to this log: the fallback is only worth taking knowingly. */
	snprintf(cmd, sizeof(cmd),
	         "SDCARD_PATH='%s' PLATFORM='%s' SYSTEM_PATH='%s/.system/%s' "
	         "USERDATA_PATH='%s/.userdata/%s' "
	         "sh '%s/launcher/bind-mount.sh' up 1>&2",
	         ns_sd, ns_platform, ns_sd, ns_platform, ns_sd, ns_platform, ns_pak);
	if (system(cmd) != 0) {
		ns_log("bind mounts unavailable - falling back to launch stubs\n");
		/* `up` may have covered some paks before another target failed. Never
		 * combine that partial mount set with SD launch stubs: undo the entire
		 * owned mount transaction before trying the fallback route. */
		snprintf(cmd, sizeof(cmd),
		         "SDCARD_PATH='%s' PLATFORM='%s' SYSTEM_PATH='%s/.system/%s' "
		         "USERDATA_PATH='%s/.userdata/%s' "
		         "sh '%s/launcher/bind-mount.sh' down >/dev/null 2>&1",
		         ns_sd, ns_platform, ns_sd, ns_platform, ns_sd, ns_platform, ns_pak);
		system(cmd);
		snprintf(cmd, sizeof(cmd),
		         "SDCARD_PATH='%s' PLATFORM='%s' SYSTEM_PATH='%s/.system/%s' "
		         "sh '%s/launcher/install-stubs.sh' install >/dev/null 2>&1",
		         ns_sd, ns_platform, ns_sd, ns_platform, ns_pak);
		if (system(cmd) != 0) {
			snprintf(err, errlen, "could not install launch stubs");
			return false;
		}
	}
#endif

	/* The launch stub does this again per game - power save comes back when the
	 * interface reassociates - but doing it here means discovery and the
	 * handshake are not fighting the radio either. */
	NS_wifiPowerSaveDisable();
	if (NS_settings()->add_gameswitcher) {
		snprintf(cmd, sizeof(cmd),
		         "SDCARD_PATH='%s' PLATFORM='%s' NETPLAY_PAK='%s' "
		         "sh '%s/launcher/gameswitcher.sh' active >/dev/null 2>&1",
		         ns_sd, ns_platform, ns_pak, ns_pak);
		system(cmd);
	}
	NS_statusIconSync();
	return true;
}

static bool is_beta_pak(void) {
	const char* base = strrchr(ns_pak, '/');
	base = base ? base + 1 : ns_pak;
	return !strcmp(base, "Netplay-Beta") || !strcmp(base, "Netplay-Beta.pak");
}

static void teardown_hooks(void) {
	char cmd[1200];
#ifdef NETPLAY_SPRUCE
	snprintf(cmd, sizeof(cmd), "sh '%s/launcher/ra-hook.sh' down >/dev/null 2>&1", ns_pak);
	system(cmd);
	snprintf(cmd, sizeof(cmd), "sh '%s/launcher/nds-hook.sh' down >/dev/null 2>&1", ns_pak);
	system(cmd);
#else
	/* Takes both routes down - mounts, the boot hook, and any legacy stubs -
	 * so "off" means off regardless of how this device was covered. */
	snprintf(cmd, sizeof(cmd),
	         "SDCARD_PATH='%s' PLATFORM='%s' SYSTEM_PATH='%s/.system/%s' "
	         "USERDATA_PATH='%s/.userdata/%s' "
	         "sh '%s/launcher/bind-mount.sh' down >/dev/null 2>&1",
	         ns_sd, ns_platform, ns_sd, ns_platform, ns_sd, ns_platform, ns_pak);
	system(cmd);
#endif
	unlink("/tmp/netplay/active-pak");
}

void NS_disarm(void) {
	char cmd[1200];
	notify_guests_session_end();
	NS_brokerStop();
	NS_announceStop();
	NS_compatServeStop();
	teardown_hooks();

	snprintf(cmd, sizeof(cmd), "rm -f '%s/session' '%s/force-shim'",
	         ns_state, ns_state);
	system(cmd);
	snprintf(cmd, sizeof(cmd),
	         "SDCARD_PATH='%s' PLATFORM='%s' NETPLAY_PAK='%s' "
	         "sh '%s/launcher/gameswitcher.sh' idle >/dev/null 2>&1",
	         ns_sd, ns_platform, ns_pak, ns_pak);
	system(cmd);
	NS_statusIconSync();

	NS_hotspotStop();
	NS_cableStop();
	NS_wifiPowerSaveRestore();
}

static void wifi_client_leave_adhoc(void);

/* Drop the session but leave the launch stubs installed.
 *
 * With no session file the shim loads as a pure passthrough, so games launch
 * exactly as they would without us - the difference from NS_disarm is only
 * that the stubs stay in place, so the next session is one button press away
 * instead of a full reinstall across every Emus pak.
 *
 * Side-by-side Netplay-Beta installs always tear down their hooks on session
 * end so they never leave mounts or /tmp/netplay/active-pak behind that could
 * interfere with a release Netplay install that doesn't know about Beta. */
void NS_endSession(void) {
	char cmd[1200];
	NS_SessionInfo session;
	bool was_client = NS_sessionInfo(&session) && session.role == NS_ROLE_CLIENT;
	if (!was_client) notify_guests_session_end();
	NS_brokerStop();
	NS_announceStop();
	NS_compatServeStop();
	if (is_beta_pak()) teardown_hooks();
	snprintf(cmd, sizeof(cmd), "rm -f '%s/session'", ns_state);
	system(cmd);
	snprintf(cmd, sizeof(cmd),
	         "SDCARD_PATH='%s' PLATFORM='%s' NETPLAY_PAK='%s' "
	         "sh '%s/launcher/gameswitcher.sh' idle >/dev/null 2>&1",
	         ns_sd, ns_platform, ns_pak, ns_pak);
	system(cmd);
	NS_statusIconSync();

	/* A session is a network arrangement as much as a file. Remember the role
	 * before removing that file: a guest must restore its station interface,
	 * but must never enter host teardown merely because an unrelated/stale
	 * hostapd process exists on the system. */
	if (was_client)
		wifi_client_leave_adhoc();
	else
		NS_hotspotStop();
	NS_cableStop();
	NS_wifiPowerSaveRestore();
}

/* Covered by either route: mounts (preferred) or legacy stubs. */
bool NS_stubsInstalled(void) {
#ifdef NETPLAY_SPRUCE
	{
		char cmd[600];
		snprintf(cmd, sizeof(cmd),
		         "sh '%s/launcher/ra-hook.sh' status 2>/dev/null | grep -q '^covered'", ns_pak);
		return system(cmd) == 0;
	}
#endif
	char p[512];
	snprintf(p, sizeof(p), "%s/mounts.list", ns_state);
	if (file_exists(p)) return true;
	snprintf(p, sizeof(p), "%s/stubs.list", ns_state);
	return file_exists(p);
}

//////////////////////////////////////////////////////////////////////////////
// discovery
//////////////////////////////////////////////////////////////////////////////

/* 64-bit and clamped, as netlink's: a zeroed time overflows a 32-bit long. */
static long ms_since(const struct timeval* t) {
	struct timeval now;
	gettimeofday(&now, NULL);
	long long ms = (long long)(now.tv_sec - t->tv_sec) * 1000LL + (now.tv_usec - t->tv_usec) / 1000;
	return ms > LONG_MAX ? LONG_MAX : ms < LONG_MIN ? LONG_MIN : (long)ms;
}

void NS_announceStart(NS_Mode mode) {
	announce_mode = mode;
	/* The broker announces for an armed session, so the session says which
	 * protocol and nickname to announce. */
	announce_protocol = NS_PROTO_LINKPLAY;
	NS_nickname(announce_nick, sizeof(announce_nick));
	char spath[512], line[160];
	snprintf(spath, sizeof(spath), "%s/session", ns_state);
	FILE* sf = fopen(spath, "r");
	while (sf && fgets(line, sizeof(line), sf)) {
		char* end = strpbrk(line, "\r\n");
		if (end) *end = '\0';
		if (!strcmp(line, "protocol=retroarch")) announce_protocol = NS_PROTO_RETROARCH;
		else if (!strncmp(line, "nick=", 5)) {
			snprintf(announce_nick, sizeof(announce_nick), "%.31s", line + 5);
			NS_sanitizeNickname(announce_nick);
		}
	}
	if (sf) fclose(sf);
	if (announce_fd >= 0) return;
	announce_fd = socket(AF_INET, SOCK_DGRAM, 0);
	if (announce_fd < 0) return;
	int on = 1;
	setsockopt(announce_fd, SOL_SOCKET, SO_BROADCAST, &on, sizeof(on));
	memset(&last_announce, 0, sizeof(last_announce));
}

void NS_announceTick(void) {
	if (announce_fd < 0) return;
	if (last_announce.tv_sec && ms_since(&last_announce) < ANNOUNCE_MS) return;

	NS_Announce a;
	memset(&a, 0, sizeof(a));
	a.magic = htonl(DISCOVERY_MAGIC);
	a.version = htonl(1);
	NS_Announce2 a2;
	memset(&a2, 0, sizeof(a2));
	a.mode = htonl((uint32_t)announce_mode);
	a.hotspot = htonl(announce_ssid[0] ? 1u : 0u);
	snprintf(a.ssid, sizeof(a.ssid), "%s", announce_ssid);
	snprintf(a.psk, sizeof(a.psk), "%s", announce_psk);
	snprintf(a.platform, sizeof(a.platform), "%s", ns_platform);

	struct sockaddr_in to;
	memset(&to, 0, sizeof(to));
	to.sin_family = AF_INET;
	to.sin_port = htons(DISCOVERY_PORT);
	to.sin_addr.s_addr = htonl(INADDR_BROADCAST);
	sendto(announce_fd, &a, sizeof(a), 0, (struct sockaddr*)&to, sizeof(to));
	a2.v1 = a;
	a2.v1.version = htonl(2);
	a2.protocol = htonl((uint32_t)announce_protocol);
	snprintf(a2.nick, sizeof(a2.nick), "%s", announce_nick);
	sendto(announce_fd, &a2, sizeof(a2), 0, (struct sockaddr*)&to, sizeof(to));
	NS_Announce3 a3;
	memset(&a3, 0, sizeof(a3));
	a3.v2 = a2;
	a3.v2.v1.version = htonl(3);
	a3.features = htonl(NPF_LOCAL);
	sendto(announce_fd, &a3, sizeof(a3), 0, (struct sockaddr*)&to, sizeof(to));
	/* The USB bridge is point to point; broadcast cannot reach its peer. Send
	 * the same versioned announcements directly when the cable is live. */
	char cable_ip[NS_IP_LEN];
	if (NS_cablePeer(cable_ip, sizeof(cable_ip)) &&
	    inet_pton(AF_INET, cable_ip, &to.sin_addr) == 1) {
		sendto(announce_fd, &a, sizeof(a), 0, (struct sockaddr*)&to, sizeof(to));
		sendto(announce_fd, &a2, sizeof(a2), 0, (struct sockaddr*)&to, sizeof(to));
		sendto(announce_fd, &a3, sizeof(a3), 0, (struct sockaddr*)&to, sizeof(to));
	}

	gettimeofday(&last_announce, NULL);
}

void NS_announceStop(void) {
	if (announce_fd >= 0) { close(announce_fd); announce_fd = -1; }
}

struct scan_ctx { NS_Peer* out; int max; int n; };

static void scan_line(const char* line, void* v) {
	struct scan_ctx* c = v;
	if (c->n >= c->max || !NS_validAdhocSsid(line)) return;
	memset(&c->out[c->n], 0, sizeof(c->out[c->n]));
	snprintf(c->out[c->n].ssid, sizeof(c->out[c->n].ssid), "%s", line);
	snprintf(c->out[c->n].psk,  sizeof(c->out[c->n].psk),  "%s", NS_ADHOC_PSK);
	/* A guess until we join: a handheld's address on its own network is fixed,
	 * and a Wi-Fi Direct group's, but an Android hotspot's is not, so joining
	 * asks the network (NS_hotspotHost). */
	bool direct = !strncmp(line, NS_DIRECT_PREFIX "-", sizeof(NS_DIRECT_PREFIX));
	snprintf(c->out[c->n].ip, sizeof(c->out[c->n].ip), "%s",
	         direct ? NS_DIRECT_HOST_IP : NS_HOTSPOT_HOST_IP);
	c->out[c->n].hotspot = true;
	c->out[c->n].scanned = true;
	c->n++;
}

int NS_scanAdhoc(NS_Peer* out, int max) {
	if (!out || max <= 0) return 0;

	/* Prefer the supplicant's cached results over `iw scan`.
	 *
	 * wpa_cli scan_results returns whatever the supplicant already knows and
	 * comes back immediately; `iw dev wlan0 scan` asks the radio to go and look,
	 * which takes seconds when it works and hangs outright when it does not.
	 * The frontend polls the same way, so the cache is kept warm for us. */
	char ctrl[256];
	char cmd[600];
	struct scan_ctx c = { out, max, 0 };

	if (platform_ctrl_dir(ctrl, sizeof(ctrl))) {
		/* Ask for a refresh but do not wait on it - this returns at once.
		 * Drop entries not seen for 20 s first: a host's previous network
		 * lingers in the cache after it stops, and with nothing else listed
		 * a lone stale SSID was taken for the host and joined in vain. */
		snprintf(cmd, sizeof(cmd),
		         "wpa_cli -p %s -i wlan0 bss_flush 20 >/dev/null 2>&1;"
		         " wpa_cli -p %s -i wlan0 scan >/dev/null 2>&1", ctrl, ctrl);
		system(cmd);
		snprintf(cmd, sizeof(cmd),
		         "wpa_cli -p %s -i wlan0 scan_results 2>/dev/null "
		         "| awk -F'\t' 'NR>1 && NF>=5 {print $5}' "
		         "| grep -E '^(%s|%s)-' | sort -u", ctrl, NS_ADHOC_PREFIX, NS_DIRECT_PREFIX);
		popen_bounded(cmd, 6000, scan_line, &c);
	}

	/* The control directory now resolves to the platform's own socket even when
	 * no supplicant is running, which is right for everything else that uses it
	 * but would have quietly retired this fallback: an empty cache and a dead
	 * supplicant both read as "no networks". Asking the radio directly is the
	 * slower answer and stays the second one, not the abandoned one. */
	if (c.n == 0) {
		snprintf(cmd, sizeof(cmd),
		         "iw dev wlan0 scan 2>/dev/null | sed -n 's/^[[:space:]]*SSID: //p' "
		         "| grep -E '^(%s|%s)-' | sort -u", NS_ADHOC_PREFIX, NS_DIRECT_PREFIX);
		popen_bounded(cmd, 6000, scan_line, &c);
	}

	ns_log("scan found %d ad hoc network(s)\n", c.n);
	return c.n;
}

void NS_discoverStart(void) {
	if (discover_fd >= 0) return;
	discover_fd = socket(AF_INET, SOCK_DGRAM, 0);
	if (discover_fd < 0) return;

	int on = 1;
	setsockopt(discover_fd, SOL_SOCKET, SO_REUSEADDR, &on, sizeof(on));

	struct sockaddr_in addr;
	memset(&addr, 0, sizeof(addr));
	addr.sin_family = AF_INET;
	addr.sin_addr.s_addr = INADDR_ANY;
	addr.sin_port = htons(DISCOVERY_PORT);
	if (bind(discover_fd, (struct sockaddr*)&addr, sizeof(addr)) < 0) {
		close(discover_fd); discover_fd = -1; return;
	}
	int flags = fcntl(discover_fd, F_GETFL, 0);
	if (flags >= 0) fcntl(discover_fd, F_SETFL, flags | O_NONBLOCK);
}

int NS_discoverTick(NS_Peer* peers, int max) {
	static NS_Peer list[NS_MAX_PEERS];
	static int count = 0;
	if (discover_fd < 0) {
		int out = count < max ? count : max;
		if (peers && out > 0) memcpy(peers, list, (size_t)out * sizeof(*peers));
		return out;
	}
	if (peers == NULL) { count = 0; return 0; }

	NS_Announce3 a3;
	NS_Announce2 a2;
	NS_Announce a;
	struct sockaddr_in from;
	socklen_t flen = sizeof(from);
	ssize_t got;

	while ((got = recvfrom(discover_fd, &a3, sizeof(a3), 0, (struct sockaddr*)&from, &flen)) > 0) {
		if (got != (ssize_t)sizeof(NS_Announce) && got != (ssize_t)sizeof(NS_Announce2) &&
		    got != (ssize_t)sizeof(NS_Announce3)) continue;
		a2 = a3.v2;
		a = a2.v1;
		if (ntohl(a.magic) != DISCOVERY_MAGIC) continue;
		bool v3 = got == (ssize_t)sizeof(NS_Announce3) && ntohl(a.version) >= 3;
		bool v2 = (got == (ssize_t)sizeof(NS_Announce2) && ntohl(a.version) >= 2) || v3;

		char ip[NS_IP_LEN];
		inet_ntop(AF_INET, &from.sin_addr, ip, sizeof(ip));
		char cable_ip[NS_IP_LEN];
		bool cable = NS_cablePeer(cable_ip, sizeof(cable_ip)) &&
		             !strcmp(ip, cable_ip);

		int known = -1;
		for (int i = 0; i < count; i++)
			if (!strcmp(list[i].ip, ip)) { known = i; break; }
		/* A version 2 or 3 packet completes the entry its version 1 twin made. */
		if (known >= 0) gettimeofday(&list[known].seen, NULL);
		if (known >= 0 && v3) list[known].features = ntohl(a3.features);
		if (known >= 0 && v2) {
			if (cable) {
				list[known].cable = true;
				list[known].hotspot = false;
			}
			list[known].protocol = ntohl(a2.protocol) == NS_PROTO_RETROARCH
			                     ? NS_PROTO_RETROARCH : NS_PROTO_LINKPLAY;
			a2.nick[sizeof(a2.nick) - 1] = '\0';
			snprintf(list[known].nick, sizeof(list[known].nick), "%s", a2.nick);
			NS_sanitizeNickname(list[known].nick);
		}
		if (known >= 0 || count >= NS_MAX_PEERS) continue;
		memset(&list[count], 0, sizeof(list[count]));
		if (v3) list[count].features = ntohl(a3.features);
		if (v2) {
			list[count].protocol = ntohl(a2.protocol) == NS_PROTO_RETROARCH
			                     ? NS_PROTO_RETROARCH : NS_PROTO_LINKPLAY;
			a2.nick[sizeof(a2.nick) - 1] = '\0';
			snprintf(list[count].nick, sizeof(list[count].nick), "%s", a2.nick);
			NS_sanitizeNickname(list[count].nick);
		}
		list[count].cable = cable;

		snprintf(list[count].ip, NS_IP_LEN, "%s", ip);
		a.platform[sizeof(a.platform) - 1] = '\0';
		snprintf(list[count].platform, sizeof(list[count].platform), "%s", a.platform);
		list[count].mode = (ntohl(a.mode) == NS_MODE_LINK) ? NS_MODE_LINK : NS_MODE_NETPLAY;
		list[count].hotspot = ntohl(a.hotspot) != 0;
		if (cable) list[count].hotspot = false;
		a.ssid[sizeof(a.ssid) - 1] = '\0';
		a.psk[sizeof(a.psk) - 1]   = '\0';
		/* A forged or malformed network is not offered; the peer still is. */
		if (list[count].hotspot &&
		    (!NS_validAdhocSsid(a.ssid) || !NS_validAdhocPsk(a.psk))) {
			list[count].hotspot = false;
			a.ssid[0] = a.psk[0] = '\0';
		}
		snprintf(list[count].ssid, NS_SSID_LEN, "%s", a.ssid);
		snprintf(list[count].psk,  NS_PSK_LEN,  "%s", a.psk);
		gettimeofday(&list[count].seen, NULL);
		count++;
	}
	/* Drop hosts that have stopped announcing, keeping the rest in order. */
	int kept = 0;
	for (int i = 0; i < count; i++) {
		if (ms_since(&list[i].seen) > PEER_EXPIRE_MS) {
			ns_log("discovery: %s stopped announcing; dropped\n", list[i].ip);
			continue;
		}
		if (kept != i) list[kept] = list[i];
		kept++;
	}
	count = kept;
	int out = count < max ? count : max;
	if (out > 0) memcpy(peers, list, (size_t)out * sizeof(*peers));
	return out;
}

void NS_discoverStop(void) {
	/* Reset before closing. NS_discoverTick returns early when the fd is gone,
	 * so asking it to clear the count afterwards did nothing - and the stale
	 * peers[] then reappeared on the next visit to Join, offering a host that
	 * may have gone away or moved to an address that no longer routes. */
	NS_discoverTick(NULL, 0);
	if (discover_fd >= 0) { close(discover_fd); discover_fd = -1; }
}

//////////////////////////////////////////////////////////////////////////////
// ad hoc network
//
// Both devices negotiate while still on their existing network, then move
// together. The host hands wlan0 from wpa_supplicant to hostapd - these
// handhelds have one usable radio, so hosting means leaving the old network
// rather than running both at once.
//////////////////////////////////////////////////////////////////////////////

void NS_announceHotspot(const char* ssid, const char* psk) {
	if (!NS_validAdhocSsid(ssid) || !NS_validAdhocPsk(psk)) ssid = psk = NULL;
	snprintf(announce_ssid, sizeof(announce_ssid), "%s", ssid ? ssid : "");
	snprintf(announce_psk, sizeof(announce_psk), "%s", psk ? psk : "");
}

/* Fixed rather than generated. Generated credentials had to be advertised
 * before either side moved, which coupled ad hoc to discovery working first.
 * A known SSID and passphrase decouples them: the client can join even if it
 * never saw an announcement. The trade is that two pairs in one room collide. */
void NS_hotspotCredentials(char* ssid, int ssid_len, char* psk, int psk_len) {
	/* A short code in the SSID, so two pairs in one room do not collide and the
	 * joining device can be told which network is theirs without typing
	 * anything. Kept for the life of a session: regenerating it between the
	 * announcement and the AP coming up would leave the client looking for a
	 * network that no longer exists. */
	static char cached[NS_SSID_LEN];
	/* A test rig's fixed network (Saves/netplay/adhoc-ssid, one line
	 * "netplay-XXXX"): every session this device hosts uses it, so a device
	 * that saved it in its WiFi networks (the Mini Flip on the rig) comes back
	 * to it on its own between sessions. */
	if (!cached[0]) {
		char path[512], pinned[NS_SSID_LEN] = "";
		snprintf(path, sizeof(path), "%s/adhoc-ssid", ns_state);
		FILE* f = fopen(path, "r");
		if (f) {
			if (fgets(pinned, sizeof(pinned), f)) pinned[strcspn(pinned, "\r\n ")] = '\0';
			fclose(f);
		}
		/* Only a handheld's own name: DIRECT-NP- is for Android hosts. */
		if (NS_validAdhocSsid(pinned) &&
		    !strncmp(pinned, NS_ADHOC_PREFIX "-", sizeof(NS_ADHOC_PREFIX))) {
			snprintf(cached, sizeof(cached), "%s", pinned);
			ns_log("ad hoc network pinned to %s (adhoc-ssid)\n", cached);
		}
	}
	if (!cached[0]) {
		static const char alphabet[] = "ABCDEFGHJKLMNPQRSTUVWXYZ23456789";
		unsigned seed = (unsigned)time(NULL) ^ (unsigned)getpid();
		char code[5];
		for (int i = 0; i < 4; i++) {
			seed = seed * 1103515245u + 12345u;
			code[i] = alphabet[(seed >> 16) % (sizeof(alphabet) - 1)];
		}
		code[4] = '\0';
		snprintf(cached, sizeof(cached), "%s-%s", NS_ADHOC_PREFIX, code);
	}
	snprintf(ssid, ssid_len, "%s", cached);
	snprintf(psk,  psk_len,  "%s", NS_ADHOC_PSK);
}

/* The AP interface, which is not the one carrying the client connection.
 *
 * This firmware exposes a second interface dedicated to AP mode, and the radio
 * advertises `#{ managed } <= 2, #{ AP } <= 1` - so the host can serve the ad
 * hoc network while staying associated to the existing one. Pointing hostapd at
 * wlan0, as this used to, could never work while wlan0 was an associated
 * station: the interface stayed type managed and no client could associate. */
static bool ap_interface(char* out, int len) {
	/* Name and type together. Taking the first interface that simply is not
	 * wlan0 picked up hostapd's own leftover monitor vif - iw lists mon.wlan1
	 * before wlan1 - and hostapd then failed with "Could not read interface
	 * mon.wlan1 flags", after the previous working AP had already been killed. */
	FILE* p = popen("iw dev 2>/dev/null | sed -n 's/^\\s*Interface /IF /p; s/^\\s*type /TYPE /p'", "r");
	if (!p) return false;

	char line[96];
	char name[64] = "";
	bool found = false;
	while (fgets(line, sizeof(line), p) && !found) {
		char* nl = strpbrk(line, "\r\n");
		if (nl) *nl = '\0';

		if (!strncmp(line, "IF ", 3)) {
			snprintf(name, sizeof(name), "%s", line + 3);
		} else if (!strncmp(line, "TYPE ", 5) && name[0]) {
			const char* type = line + 5;
			if (strcmp(name, "wlan0") != 0 &&
			    strncmp(name, "mon.", 4) != 0 &&
			    strcmp(type, "monitor") != 0) {
				snprintf(out, len, "%s", name);
				found = true;
			}
			name[0] = '\0';
		}
	}
	pclose(p);
	if (found) return true;

	/* No iw (the H700): every wireless interface has a phy80211 link in
	 * sysfs. Its 8821cs driver creates wlan1 for exactly this, in concurrent
	 * mode, beside the station's wlan0. */
	DIR* d = opendir("/sys/class/net");
	if (!d) return false;
	struct dirent* e;
	while (!found && (e = readdir(d))) {
		if (e->d_name[0] == '.' || !strcmp(e->d_name, "wlan0") ||
		    !strncmp(e->d_name, "mon.", 4) || !strncmp(e->d_name, "p2p", 3)) continue;
		char phy[320];
		snprintf(phy, sizeof(phy), "/sys/class/net/%s/phy80211", e->d_name);
		if (!file_exists(phy)) continue;
		snprintf(out, len, "%s", e->d_name);
		found = true;
	}
	closedir(d);
	return found;
}

/* Two ways to serve the ad hoc network. hostapd where the firmware has it
 * (TrimUI); otherwise a second wpa_supplicant in AP mode on the AP interface
 * (the H700, whose wpa_supplicant 2.10 is built with AP support and which has
 * no hostapd). That one gets its own control socket and pid file, so stopping
 * the AP never touches the station's supplicant, and is never found by name.
 * udhcpd likewise: the system's, or the one this pak ships. */
#define AP_WPA_CONF  "/tmp/netplay_apwpa.conf"
#define AP_WPA_CTRL  "/tmp/netplay_ap_ctrl"
#define AP_WPA_PID   "/tmp/netplay_apwpa.pid"
#define AP_IFACE     "/tmp/netplay_ap_iface"
#define AP_HOSTAPD_CONF "/tmp/netplay_hostapd.conf"
#define AP_UDHCPD_CONF  "/tmp/netplay_udhcpd.conf"

static bool have_command(const char* name) {
	char cmd[128];
	snprintf(cmd, sizeof(cmd), "command -v %s >/dev/null 2>&1", name);
	return system(cmd) == 0;
}

static bool ap_via_supplicant(void) { return !have_command("hostapd"); }

/* Whose access point is it? A hostapd or udhcpd is Netplay's when it was
 * started on Netplay's own config: that is in its command line, so it holds
 * after an app restart and for an AP another Netplay install started. Anyone
 * else's (DevBridge, the firmware's hotspot) runs on a config of its own.
 *
 * Side-by-side Netplay-Beta installs act only on their own. A release install
 * still finds and stops these daemons by name. */
static bool proc_uses(int pid, const char* prog, const char* conf) {
	char path[64], buf[1024];
	snprintf(path, sizeof(path), "/proc/%d/cmdline", pid);
	int fd = open(path, O_RDONLY);
	if (fd < 0) return false;
	ssize_t n = read(fd, buf, sizeof(buf) - 1);
	close(fd);
	if (n <= 0) return false;   /* gone, or a zombie */
	buf[n] = '\0';
	const char* base = strrchr(buf, '/');
	if (strcmp(base ? base + 1 : buf, prog)) return false;
	if (!conf) return true;
	for (char* arg = buf + strlen(buf) + 1; arg < buf + n; arg += strlen(arg) + 1)
		if (!strcmp(arg, conf)) return true;
	return false;
}

/* Every process running prog on conf; sends sig to each unless it is 0. */
static int procs_using(const char* prog, const char* conf, int sig) {
	DIR* d = opendir("/proc");
	if (!d) return 0;
	struct dirent* e;
	int n = 0;
	while ((e = readdir(d))) {
		int pid = atoi(e->d_name);
		if (pid <= 1 || !proc_uses(pid, prog, conf)) continue;
		if (sig) kill(pid, sig);
		n++;
	}
	closedir(d);
	return n;
}

static bool daemon_named(const char* prog) {
	char cmd[96];
	snprintf(cmd, sizeof(cmd), "pidof %s >/dev/null 2>&1", prog);
	return system(cmd) == 0;
}

static bool ap_daemon_alive(const char* prog, const char* conf) {
	return is_beta_pak() ? procs_using(prog, conf, 0) > 0 : daemon_named(prog);
}

static void ap_daemon_signal(const char* prog, const char* conf, int sig) {
	if (is_beta_pak()) {
		procs_using(prog, conf, sig);
		return;
	}
	char cmd[96];
	snprintf(cmd, sizeof(cmd), "killall -q %s%s 2>/dev/null", sig == SIGKILL ? "-9 " : "", prog);
	system(cmd);
}

static bool ap_hostapd_alive(void) { return ap_daemon_alive("hostapd", AP_HOSTAPD_CONF); }
static bool ap_udhcpd_alive(void) { return ap_daemon_alive("udhcpd", AP_UDHCPD_CONF); }

/* Beta only: a hostapd or udhcpd here that is not Netplay's. The radio serves
 * one AP and has one channel, so while one runs Netplay neither hosts ad hoc,
 * moves the station nor resets the interface. udhcpd counts on its own: an AP
 * served by wpa_supplicant has no hostapd. */
static bool foreign_daemon(const char* prog, const char* conf) {
	char cmd[96], line[512];
	snprintf(cmd, sizeof(cmd), "pidof %s 2>/dev/null", prog);
	FILE* p = popen(cmd, "r");
	if (!p) return false;
	bool got = fgets(line, sizeof(line), p) != NULL;
	pclose(p);
	char* save = NULL;
	for (char* t = got ? strtok_r(line, " \n", &save) : NULL; t; t = strtok_r(NULL, " \n", &save)) {
		int pid = atoi(t);
		/* Running as prog (one that is exiting has no command line left). */
		if (pid > 1 && proc_uses(pid, prog, NULL) && !proc_uses(pid, prog, conf)) return true;
	}
	return false;
}

static bool foreign_hotspot(void) {
	return is_beta_pak() && (foreign_daemon("hostapd", AP_HOSTAPD_CONF) ||
	                         foreign_daemon("udhcpd", AP_UDHCPD_CONF));
}

/* The AP supplicant's pid, or 0 when it is not running. */
static int ap_supplicant_pid(void) {
	FILE* f = fopen(AP_WPA_PID, "r");
	int pid = 0;
	if (f) { if (fscanf(f, "%d", &pid) != 1) pid = 0; fclose(f); }
	if (pid <= 1) return 0;
	char path[64], comm[32] = "";
	snprintf(path, sizeof(path), "/proc/%d/comm", pid);
	f = fopen(path, "r");
	if (!f) return 0;
	if (!fgets(comm, sizeof(comm), f)) comm[0] = '\0';
	fclose(f);
	if (strncmp(comm, "wpa_supplicant", 14)) return 0;
	/* A pid file left behind can name someone else's supplicant by now. */
	if (is_beta_pak() && !proc_uses(pid, "wpa_supplicant", AP_WPA_CONF)) return 0;
	return pid;
}

static void ap_supplicant_stop(const char* apif) {
	int pid = ap_supplicant_pid();
	if (pid) {
		char cmd[256];
		snprintf(cmd, sizeof(cmd), "wpa_cli -p %s -i %s terminate >/dev/null 2>&1", AP_WPA_CTRL, apif);
		system(cmd);
		for (int i = 0; i < 10 && kill(pid, 0) == 0; i++) usleep(300 * 1000);
		if (kill(pid, 0) == 0) { ns_log("AP supplicant did not exit - killing it\n"); kill(pid, SIGKILL); }
	}
	remove(AP_WPA_PID);
	remove(AP_IFACE);
}

/* Fills `out` with the udhcpd to run: the system's, else this pak's. */
static bool udhcpd_command(char* out, int len) {
	if (have_command("udhcpd")) { snprintf(out, len, "udhcpd"); return true; }
	snprintf(out, len, "%s/bin/%s/udhcpd", ns_pak, ns_platform);
	return access(out, X_OK) == 0;
}

/* hostapd leaves these behind when it is killed rather than stopped, and they
 * then shadow the real interface. */
static void drop_monitor_interfaces(void) {
	system("for i in $(iw dev 2>/dev/null | sed -n 's/^\\s*Interface //p'); do "
	       "  case \"$i\" in mon.*) iw dev \"$i\" del 2>/dev/null;; esac; "
	       "done");
}

/* Pick the least congested 2.4GHz channel.
 *
 * Only usable when we are not associated: with a station up, the single-channel
 * constraint pins the AP to its channel and there is no choice to make. A scan
 * takes about two seconds on these radios and sees ~20 networks in a busy
 * environment, so this is cheap enough to do at every independent start.
 *
 * Weighted by overlap, not just exact matches - a 20MHz AP splatters over the
 * two channels either side of it. */
struct chan_ctx { int seen[15]; };

static void chan_line(const char* line, void* v) {
	struct chan_ctx* c = v;
	int freq = atoi(line);
	if (freq < 2412 || freq > 2472) return;
	int ch = (freq - 2407) / 5;
	if (ch >= 1 && ch <= 14) c->seen[ch]++;
}

static int quiet_channel(void) {
	/* Same reasoning as NS_scanAdhoc: cached results, and bounded either way.
	 * This runs from the Host screen, so a hang here freezes the UI. */
	char ctrl[256];
	char cmd[600];
	if (platform_ctrl_dir(ctrl, sizeof(ctrl))) {
		snprintf(cmd, sizeof(cmd), "wpa_cli -p %s -i wlan0 scan >/dev/null 2>&1", ctrl);
		system(cmd);
		snprintf(cmd, sizeof(cmd),
		         "wpa_cli -p %s -i wlan0 scan_results 2>/dev/null | awk -F'\t' 'NR>1 {print $2}'",
		         ctrl);
	} else {
		snprintf(cmd, sizeof(cmd), "iw dev wlan0 scan 2>/dev/null | sed -n 's/.*freq: *//p'");
	}

	struct chan_ctx c;
	memset(&c, 0, sizeof(c));
	popen_bounded(cmd, 6000, chan_line, &c);

	int best = 0, best_cost = -1;
	for (int ch = 1; ch <= 11; ch++) {
		int cost = 0;
		for (int o = ch - 2; o <= ch + 2; o++)
			if (o >= 1 && o <= 14) cost += c.seen[o];
		if (best_cost < 0 || cost < best_cost) { best_cost = cost; best = ch; }
	}
	if (best) ns_log("channel survey: picked %d (overlap score %d)\n", best, best_cost);
	return best;
}

/* Both interfaces share one radio and the driver permits a single channel, so
 * the AP has to sit on whatever channel the station is already using. A
 * hardcoded channel is rejected outright whenever it disagrees. */
#define STATION_CHANNEL_FILE "/tmp/netplay_station_channel"

/* The station's frequency in MHz, any band; 0 when not associated. */
static int station_freq(void) {
	FILE* p = popen("iw dev wlan0 link 2>/dev/null | sed -n 's/.*freq: *//p' | head -1", "r");
	if (!p) return 0;
	char line[32] = "";
	int freq = 0;
	if (fgets(line, sizeof(line), p)) freq = atoi(line);
	pclose(p);
	if (!freq) {
		/* No iw (the H700): the station's supplicant knows its frequency. */
		char ctrl[256], cmd[400];
		if (platform_ctrl_dir(ctrl, sizeof(ctrl))) {
			snprintf(cmd, sizeof(cmd),
			         "wpa_cli -p %s -i wlan0 status 2>/dev/null | sed -n 's/^freq=//p' | head -1", ctrl);
			p = popen(cmd, "r");
			if (p) {
				if (fgets(line, sizeof(line), p)) freq = atoi(line);
				pclose(p);
			}
		}
	}
	return freq;
}

static int station_channel(void) {
	int freq = station_freq();
	if (freq < 2412 || freq > 2484) return 0;
	int ch = freq == 2484 ? 14 : (freq - 2407) / 5;
	/* Remembered for station_home_channel, for when it is between networks. */
	FILE* f = fopen(STATION_CHANNEL_FILE, "w");
	if (f) { fprintf(f, "%d\n", ch); fclose(f); }
	return ch;
}

/* Where the station's supplicant last saw one of its networks (enabled, or
 * only backing off after failures: TEMP-DISABLED): the strongest scan result
 * whose SSID it is configured for, or 0. */
static int station_scan_channel(void) {
	char ctrl[256], cmd[1024];
	if (!platform_ctrl_dir(ctrl, sizeof(ctrl))) return 0;
	snprintf(cmd, sizeof(cmd),
	         "{ wpa_cli -p %s -i wlan0 list_networks 2>/dev/null |"
	         "  awk -F'\t' 'NR>1 && !index($4, \"[DISABLED]\") {print \"N\\t\" $2}';"
	         "  wpa_cli -p %s -i wlan0 scan_results 2>/dev/null |"
	         "  awk -F'\t' 'NR>1 {print \"S\\t\" $5 \"\\t\" $2 \"\\t\" $3}'; } |"
	         " awk -F'\t' 'BEGIN {best = -1000}"
	         " $1 == \"N\" {want[$2] = 1}"
	         " $1 == \"S\" && ($2 in want) && $4 + 0 > best {best = $4 + 0; f = $3}"
	         " END {print f + 0}'",
	         ctrl, ctrl);
	FILE* p = popen(cmd, "r");
	if (!p) return 0;
	char line[32] = "";
	int freq = 0;
	if (fgets(line, sizeof(line), p)) freq = atoi(line);
	pclose(p);
	if (freq < 2412 || freq > 2484) return 0;
	return freq == 2484 ? 14 : (freq - 2407) / 5;
}

/* The channel an AP must share with the station network. A station between
 * associations (a lost beacon, a router slow to answer) reads as no channel;
 * an AP surveyed onto another channel then pinned the one-channel radio there
 * and the station could not get back to its network for the whole session
 * (a Brick, 2026-10-26). Wait a little for it, then use where the supplicant
 * last saw its network, then the channel it was last on (a supplicant just
 * reconfigured has no scan results); 0 only with no station network at all. */
#define STATION_STEERED_FILE "/tmp/netplay_station_steered"

/* An H700 on a dual-band house network roams to 5 GHz, and its driver puts a
 * concurrent AP on the station's channel: an ad hoc network there was
 * invisible to Bricks, whose radios are 2.4 GHz only (2026-10-26). For the
 * session, hold the station to the same network's 2.4 GHz band - a runtime
 * freq_list, never saved - so it keeps its LAN and the AP lands where guests
 * can see it. station_unsteer reloads the supplicant's own configuration. */
static bool station_configured(void);

static bool station_steer_24(void) {
	int freq = station_freq();
	if (freq >= 2412 && freq <= 2484) return true;   /* already on 2.4 */
	/* Between networks counts too: a station reassociating as hosting begins
	 * (the previous session's end had just reloaded the supplicant) came up
	 * on 5 GHz mid-start and took the AP there. So every configured network
	 * is pinned, not only the current one. */
	if (!station_configured()) return true;
	char ctrl[256], cmd[768];
	if (!platform_ctrl_dir(ctrl, sizeof(ctrl))) return false;
	snprintf(cmd, sizeof(cmd),
	         "ok=0; for id in $(wpa_cli -p %s -i wlan0 list_networks 2>/dev/null | awk 'NR>1 {print $1}'); do"
	         " wpa_cli -p %s -i wlan0 set_network $id freq_list"
	         " '2412 2417 2422 2427 2432 2437 2442 2447 2452 2457 2462 2467 2472' | grep -q OK && ok=1; done;"
	         " [ $ok = 1 ] && wpa_cli -p %s -i wlan0 reassociate | grep -q OK", ctrl, ctrl, ctrl);
	ns_log("station on %d MHz; holding it to 2.4 GHz for the ad hoc session\n", freq);
	if (system(cmd) != 0) { ns_log("could not steer the station to 2.4 GHz\n"); return false; }
	FILE* f = fopen(STATION_STEERED_FILE, "w");
	if (f) fclose(f);
	for (int i = 0; i < 20; i++) {
		sleep(1);
		freq = station_freq();
		if (freq >= 2412 && freq <= 2484) {
			ns_log("station moved to %d MHz after %ds\n", freq, i + 1);
			return true;
		}
	}
	ns_log("station found no 2.4 GHz network in 20s; putting it back\n");
	snprintf(cmd, sizeof(cmd), "wpa_cli -p %s -i wlan0 reconfigure >/dev/null 2>&1", ctrl);
	system(cmd);
	remove(STATION_STEERED_FILE);
	return false;
}

static void station_unsteer(void) {
	if (!file_exists(STATION_STEERED_FILE)) return;
	char ctrl[256], cmd[512];
	if (platform_ctrl_dir(ctrl, sizeof(ctrl))) {
		snprintf(cmd, sizeof(cmd), "wpa_cli -p %s -i wlan0 reconfigure >/dev/null 2>&1", ctrl);
		system(cmd);
		ns_log("station free to use any band again\n");
	}
	remove(STATION_STEERED_FILE);
}

static bool station_configured(void) {
	char ctrl[256], cmd[512];
	if (!platform_ctrl_dir(ctrl, sizeof(ctrl))) return false;
	snprintf(cmd, sizeof(cmd),
	         "wpa_cli -p %s -i wlan0 list_networks 2>/dev/null |"
	         " awk -F'\t' 'NR>1 && !index($4, \"[DISABLED]\") {n++} END {exit !n}'", ctrl);
	return system(cmd) == 0;
}

static int remembered_station_channel(void) {
	struct stat st;
	if (stat(STATION_CHANNEL_FILE, &st) != 0 || time(NULL) - st.st_mtime > 6 * 3600) return 0;
	FILE* f = fopen(STATION_CHANNEL_FILE, "r");
	int ch = 0;
	if (f) { if (fscanf(f, "%d", &ch) != 1) ch = 0; fclose(f); }
	return ch >= 1 && ch <= 14 ? ch : 0;
}

static int station_home_channel(void) {
	int ch = station_channel();
	if (ch || !station_configured()) return ch;
	for (int i = 0; !ch && i < 12; i++) {
		sleep(1);
		ch = station_channel();
	}
	if (!ch && (ch = station_scan_channel()))
		ns_log("station not associated; following its network's last scanned channel %d\n", ch);
	if (!ch && (ch = remembered_station_channel()))
		ns_log("station not associated; following its last channel %d\n", ch);
	return ch;
}

/* How the platform started its own supplicant, captured before we kill it.
 *
 * Guessing this is what broke the A30: the restore path assumed
 * /etc/wifi/wifi_init.sh, which exists on tg5040 and does not exist on my282,
 * so tearing the stack down there left the device with no network and nothing
 * to bring it back. Replaying the exact command line works on both. */
static char saved_supplicant[512];

static void wifi_client_stack_down(void) {
	saved_supplicant[0] = '\0';
	/* Match on argv[0] only. Matching anywhere in the command line also matches
	 * the shell running this very search - its own arguments contain the string
	 * - and whichever /proc entry came first would win. The supplicant serving
	 * an H700's AP is ours, not the station's, and is skipped. */
	FILE* p = popen(
		"for d in /proc/[0-9]*; do "
		"  a0=$(tr '\\0' '\\n' < $d/cmdline 2>/dev/null | head -1); "
		"  case \"$a0\" in */wpa_supplicant|wpa_supplicant) "
		"    tr '\\0' ' ' < $d/cmdline 2>/dev/null | grep -q netplay_apwpa && continue; "
		"    tr '\\0' ' ' < $d/cmdline 2>/dev/null; echo; break;; "
		"  esac; "
		"done 2>/dev/null", "r");
	if (p) {
		if (fgets(saved_supplicant, sizeof(saved_supplicant), p)) {
			char* nl = strpbrk(saved_supplicant, "\r\n");
			if (nl) *nl = '\0';
		}
		pclose(p);
	}

	/* Persist it. Held only in memory, this is lost the moment the app exits or
	 * dies - which is exactly when a device is stranded on a network that is no
	 * longer there and has nothing left that knows how to get back. */
	if (saved_supplicant[0]) {
		char path[512];
		snprintf(path, sizeof(path), "%s/wifi_restore", ns_state);
		FILE* w = fopen(path, "w");
		if (w) { fprintf(w, "%s\n", saved_supplicant); fclose(w); }
	}

	/* The supplicant command line is not the whole client stack. H700 runs a
	 * `wpa_cli -a <script>` alongside it and that action script is the only
	 * thing on the device that ever starts a DHCP client; killing the
	 * supplicant takes the hook with it. Restoring one without the other is
	 * what left that platform associating forever with no address - not just
	 * for our session, but for every reassociation until the next reboot.
	 *
	 * A no-op wherever no such process exists, which is every other platform. */
	if (wifi_plat("hook-capture '%s/wifi_restore_hook'", ns_state) == 0)
		ns_log("recorded the platform's supplicant DHCP hook\n");

	system("killall -q wpa_supplicant 2>/dev/null");
	wifi_plat("dhcp-stop");
	system("ip addr flush dev wlan0 2>/dev/null");
	system("ip route flush dev wlan0 2>/dev/null");
}

/* The persisted copy, for when this process never captured one itself. */
static bool load_saved_supplicant(void) {
	if (saved_supplicant[0]) return true;

	char path[512];
	snprintf(path, sizeof(path), "%s/wifi_restore", ns_state);
	FILE* f = fopen(path, "r");
	if (!f) return false;
	if (fgets(saved_supplicant, sizeof(saved_supplicant), f)) {
		char* nl = strpbrk(saved_supplicant, "\r\n");
		if (nl) *nl = '\0';
	}
	fclose(f);
	return saved_supplicant[0] != '\0';
}

/* How long to wait for the client stack to come back, in wall-clock seconds.
 *
 * One deadline, not one per step. Splitting it into an association budget and a
 * DHCP budget was wrong twice over: if association used its whole 8s the DHCP
 * phase then ran anyway against a link that did not exist, burning its budget to
 * reach a foregone conclusion - and a device that associated at 9s was declared
 * failed with 8 unused seconds sitting in the next phase.
 *
 * 25s because that is what this hardware needs. Measured on the my282: after a
 * supplicant restart the watchdog still saw "not associated" at its 20s check
 * and was associated by the next one. The original code appeared to work only
 * because a blocking `udhcpc -t 8` sat there for ~24s and gave association that
 * long to finish by accident; shortening it to 8s removed the accident and
 * exposed the real requirement. Spent animating, not frozen. */
#define RESTORE_TOTAL_S 25

/* Re-ask for a lease if one has not arrived this long after associating. The
 * first request can go out during the 4-way handshake and simply be dropped. */
#define RESTORE_DHCP_RETRY_S 8

/* A30 occasionally accepts the captured command but loses the first daemon
 * during the radio transition. One clean retry inside the existing deadline
 * is much faster than handing the same command to the watchdog half a minute
 * later (the failure observed in the field). */
#define RESTORE_SUPPLICANT_RETRY_S 10
#define WIFI_RESTORE_LOCK "/tmp/netplay_wifi_restore.lock"

static bool wifi_link_up(void) {
	return wifi_associated(NULL);
}

static bool wifi_has_ip(void) {
	return system("ip -4 addr show wlan0 2>/dev/null | grep -q 'inet '") == 0;
}

static bool supplicant_running(void) {
	return system("pidof wpa_supplicant >/dev/null 2>&1") == 0;
}

static bool wifi_restore_lock_acquire(void) {
	if (mkdir(WIFI_RESTORE_LOCK, 0700) == 0) {
		char path[128];
		snprintf(path, sizeof(path), "%s/pid", WIFI_RESTORE_LOCK);
		FILE* f = fopen(path, "w");
		if (f) { fprintf(f, "%d\n", getpid()); fclose(f); }
		return true;
	}

	/* Do not kill or wait behind the watchdog: the retained recovery record
	 * means this caller can safely stand down while the current owner finishes.
	 * Recover only an unmistakably stale directory left by a crashed owner. */
	char path[128];
	snprintf(path, sizeof(path), "%s/pid", WIFI_RESTORE_LOCK);
	FILE* f = fopen(path, "r");
	int pid = 0;
	bool live = f && fscanf(f, "%d", &pid) == 1 && pid > 0;
	if (f) fclose(f);
	if (live) {
		char proc[64];
		snprintf(proc, sizeof(proc), "/proc/%d", pid);
		live = file_exists(proc);
	}
	if (live) {
		ns_log("wifi restoration already owned by pid %d\n", pid);
		return false;
	}
	unlink(path);
	if (rmdir(WIFI_RESTORE_LOCK) != 0 || mkdir(WIFI_RESTORE_LOCK, 0700) != 0)
		return false;
	snprintf(path, sizeof(path), "%s/pid", WIFI_RESTORE_LOCK);
	f = fopen(path, "w");
	if (f) { fprintf(f, "%d\n", getpid()); fclose(f); }
	return true;
}

static void wifi_restore_lock_release(void) {
	char path[128];
	snprintf(path, sizeof(path), "%s/pid", WIFI_RESTORE_LOCK);
	unlink(path);
	rmdir(WIFI_RESTORE_LOCK);
}

/* Put back whatever was running before, preferring the platform's own script
 * when it has one and falling back to the captured command line.
 *
 * Returns whether wlan0 ended up with an address. Callers used to get no signal
 * at all and reported success unconditionally, so the UI could claim it was
 * connected while the radio was still associating. */
#ifdef NETPLAY_SPRUCE
static bool on_own_adhoc(void);

/* spruce's supplicant was never replaced (see wifi-platform.sh): take the ad hoc
 * network back out of it and have spruce's DHCP client start over once the
 * radio is on a network of the user's again. Until then wlan0 still holds the
 * ad hoc address, so an address alone does not mean we are back. */
/* The PIDs of the station's wpa_supplicants on wlan0 (by program name, so
 * no shell searching for them matches itself; not Netplay's own AP one). */
static int station_supplicants(int* pids, int max) {
	FILE* p = popen(
		"for d in /proc/[0-9]*; do "
		"  a0=$(tr '\\0' '\\n' < $d/cmdline 2>/dev/null | head -1); "
		"  case \"$a0\" in */wpa_supplicant|wpa_supplicant) "
		"    tr '\\0' ' ' < $d/cmdline 2>/dev/null | grep -q netplay_apwpa && continue; "
		"    tr '\\0' ' ' < $d/cmdline 2>/dev/null | grep -q 'wlan0' && echo ${d#/proc/};; "
		"  esac; "
		"done 2>/dev/null", "r");
	if (!p) return 0;
	char line[32];
	int n = 0;
	while (fgets(line, sizeof(line), p) && n < max) {
		int pid = atoi(line);
		if (pid > 1) pids[n++] = pid;
	}
	pclose(p);
	return n;
}

static bool spruce_stack_up(void) {
	if (!wifi_restore_lock_acquire()) return false;
	/* A host that took the Ad Hoc Network Switch stopped spruce's station
	 * supplicant (and kept it stopped): bring WiFi up spruce's own way
	 * before taking the ad hoc network out of it. */
	int pids[4];
	if (!station_supplicants(pids, 4)) {
		/* spruce's wifi.sh, or Onion's own supplicant (Onion has no wifi.sh). */
		ns_log("no station supplicant: the firmware's WiFi comes up first\n");
		if (wifi_plat("station-start") != 0) ns_log("could not start the firmware's WiFi\n");
	}
	wifi_plat("spruce-leave");
	int renew_at = -1;
	for (int i = 0; i < RESTORE_TOTAL_S; i++) {
		if (ns_progress)
			ns_progress(renew_at < 0 ? "Reconnecting to original WiFi"
			                         : "Getting original WiFi address",
			            i + 1, RESTORE_TOTAL_S);
		sleep(1);
		if (!wifi_link_up() || on_own_adhoc()) continue;
		if (renew_at >= 0 && wifi_has_ip()) {
			ns_log("restored wifi through spruce's supplicant after %ds\n", i + 1);
			wifi_restore_lock_release();
			return true;
		}
		if (renew_at < 0 || i - renew_at >= RESTORE_DHCP_RETRY_S) {
			wifi_plat("spruce-renew");
			renew_at = i;
		}
	}
	ns_log("wifi not back through spruce's supplicant after %ds\n", RESTORE_TOTAL_S);
	wifi_restore_lock_release();
	return false;
}
#endif

static bool wifi_client_stack_up(void) {
#ifdef NETPLAY_SPRUCE
	return spruce_stack_up();
#endif
	if (!wifi_restore_lock_acquire()) return false;

	system("killall -q wpa_supplicant 2>/dev/null");
	wifi_plat("dhcp-stop");
	/* Do not race a daemon which has accepted SIGTERM but has not released its
	 * control socket yet. The A30 log showed precisely that first-start loss. */
	for (int i = 0; i < 10 && supplicant_running(); i++) usleep(100000);
	system("ip addr flush dev wlan0 2>/dev/null");
	system("ip route flush dev wlan0 2>/dev/null");
	system("ip link set wlan0 up 2>/dev/null");

	bool can_retry_saved = false;
	bool used_saved = false;
	char cmd[600] = "";
	/* Prefer the exact daemon command captured before joining ad hoc. On the
	 * Brick, wifi_init.sh stop/start performs rfkill and service teardown after
	 * we have already stopped/flushed the client stack; that redundant path was
	 * measured blocking the UI for 10.1s before restoration even began. */
	if (load_saved_supplicant()) {
		/* Captured service command lines are not guaranteed to contain -B. A
		 * foreground wpa_supplicant here blocks the UI forever; explicitly make
		 * the replay daemonise while preserving every platform-specific option. */
		bool already_backgrounds = strstr(saved_supplicant, " -B") != NULL;
		snprintf(cmd, sizeof(cmd), "%s%s >/dev/null 2>&1", saved_supplicant,
		         already_backgrounds ? "" : " -B");
		system(cmd);
		wifi_plat("hook-replay '%s/wifi_restore_hook'", ns_state);
		can_retry_saved = true;
		used_saved = true;
		ns_log("started saved supplicant command\n");
	} else if (wifi_plat("wifi-init start") == 0) {
		/* The stack was already stopped above; start is sufficient and avoids
		 * a second service/rfkill teardown.
		 *
		 * The path is resolved per platform now. Hardcoding /etc/wifi here was
		 * correct only on tg50xx; my282, my355 and h700 all keep their script
		 * under SYSTEM_PATH, so this entire recovery route was dead code on
		 * three of the five platforms that reach it. */
		ns_log("started wifi restoration via the platform wifi_init.sh\n");
	} else {
		ns_log("WARNING: nothing recorded to restore wifi with\n");
		wifi_restore_lock_release();
		return false;
	}

	/* One loop to the deadline. What we are waiting for is an address; whether
	 * the time goes on associating or on DHCP is not something to budget for
	 * separately.
	 *
	 * DHCP runs backgrounded and is polled, because the answer is observable
	 * independently of udhcpc's exit. Blocking on `udhcpc -t 8` cost up to ~24s
	 * of frozen UI: busybox pauses -T seconds between discover packets and
	 * defaults to 3, so the retry count multiplies straight into wall clock. */
	bool assoc = false, got_ip = false;
	int dhcp_at = -1;

	for (int i = 0; i < RESTORE_TOTAL_S && !got_ip; i++) {
		if (ns_progress)
			ns_progress(assoc ? "Getting original WiFi address"
			                  : "Reconnecting to original WiFi",
			            i + 1, RESTORE_TOTAL_S);
		sleep(1);

		/* Checked every second regardless of what the association probe thinks.
		 *
		 * This used to sit behind the `continue` below, so an address could
		 * only ever be noticed on a second where we had already decided we were
		 * associated. On a platform whose DHCP is driven by the supplicant's
		 * own hook the address can arrive without this loop doing anything at
		 * all - and on one where the association probe is simply unavailable it
		 * never became observable, so a restore that had in fact succeeded was
		 * reported as a failure and the recovery breadcrumb was kept forever.
		 * The answer we actually want is "does wlan0 have an address"; asking
		 * it directly costs one `ip` call a second. */
		got_ip = wifi_has_ip();
		if (got_ip) break;

		if (!assoc) {
			assoc = wifi_link_up();
			if (!assoc) {
				if (can_retry_saved && i + 1 == RESTORE_SUPPLICANT_RETRY_S) {
					ns_log("still unassociated after %ds - restarting saved supplicant\n",
					       i + 1);
					system("killall -q wpa_supplicant 2>/dev/null");
					for (int n = 0; n < 10 && supplicant_running(); n++) usleep(100000);
					system(cmd);
					wifi_plat("hook-replay '%s/wifi_restore_hook'", ns_state);
				}
				continue;
			}
			ns_log("re-associated after %ds\n", i + 1);
		}

		/* Ask on the first second we are associated, and again if nothing has
		 * arrived - never leaving a request unretried inside the deadline.
		 * Persistent, because we are handing the radio back to the user and
		 * will not be here when the lease expires. */
		if (dhcp_at < 0 || i - dhcp_at >= RESTORE_DHCP_RETRY_S) {
			wifi_plat("dhcp-stop");
			wifi_plat("dhcp-start persistent");
			dhcp_at = i;
		}
	}

	if (got_ip) {
		ns_log("restored wifi via %s\n",
		       used_saved ? "saved supplicant command" : "platform startup script");
		wifi_restore_lock_release();
		return true;
	}

	/* Out of time, but not necessarily failed - association may still land a few
	 * seconds from now. Leave udhcpc running rather than killing the one process
	 * that would finish the job, and report honestly so the caller does not draw
	 * a connected state that is not there yet. The restore record stays put, so
	 * the watchdog and the next app launch both still know to finish this. */
	ns_log("wifi not back after %ds (associated=%d) - leaving dhcp running\n",
	       RESTORE_TOTAL_S, assoc);
	wifi_restore_lock_release();
	return false;
}

/* Is a watchdog holding this session? Its pidfile is the shared token. */
static bool watchdog_running(void) {
	FILE* f = fopen("/tmp/netplay_watchdog.pid", "r");
	if (!f) return false;
	int pid = 0;
	bool ok = fscanf(f, "%d", &pid) == 1 && pid > 0;
	fclose(f);
	if (!ok) return false;

	char proc[64];
	snprintf(proc, sizeof(proc), "/proc/%d", pid);
	return file_exists(proc);
}

/* Recover a device left on a network that is gone.
 *
 * Two ways in: a join that failed partway, and a join that worked whose host
 * then tore its AP down. Both end with the radio associated to nothing, and
 * neither used to leave anything behind that knew how to undo it. */
NS_Recovery NS_wifiRecoverIfStranded(void) {
	char path[512];
	snprintf(path, sizeof(path), "%s/wifi_restore", ns_state);
	if (!file_exists(path)) return NS_RECOVERY_NONE;   /* never moved the stack */
	/* A host serving its own AP after the Ad Hoc Network Switch is off its
	 * station network on purpose; ending the session reconnects it. */
	if (hotspot_processes_alive() || foreign_hotspot()) return NS_RECOVERY_NONE;

	bool connected = wifi_associated(NULL);
	bool has_ip    = wifi_has_ip();

	char cur_ssid[NS_SSID_LEN + 40] = "";
	wifi_plat_out(cur_ssid, sizeof(cur_ssid), "assoc-ssid");
	bool on_adhoc = NS_isAdhocName(cur_ssid);

	/* Healthy on some other network: nothing to do, and the record is stale.
	 *
	 * Unless a watchdog is mid-count. It is the record's other reader, and
	 * removing it underneath makes it stand down believing the session ended -
	 * which is exactly what happened in testing, aborting a recovery at 2 of 3
	 * strikes. Whoever finishes gets to clean up. */
	if (connected && has_ip && !on_adhoc) {
		if (!watchdog_running()) remove(path);
		return NS_RECOVERY_NONE;
	}

	/* Still usefully on the ad hoc network with a session armed - leave it. */
	if (on_adhoc && has_ip && NS_isArmed()) return NS_RECOVERY_NONE;

	ns_log("stranded (connected=%d ip=%d adhoc=%d) - restoring wifi\n",
	       connected, has_ip, on_adhoc);
	joined_hotspot = false;
	/* Only drop the breadcrumb once we are actually back. Removing it on a
	 * restore that timed out deletes the one record the watchdog and the next
	 * app launch use to know a restore is still owed - stranding the device for
	 * good, which is the exact failure this whole mechanism exists to stop. */
	bool back = wifi_client_stack_up();
	if (back) {
		remove(path);
		char hook[512];
		snprintf(hook, sizeof(hook), "%s/wifi_restore_hook", ns_state);
		remove(hook);
	}
	/* A guest whose host's network is gone has no session left to play,
	 * whatever its session file says - as the watchdog decides when it is
	 * the one to notice. Reopening the app first used to bring WiFi back and
	 * leave the guest armed for a host that no longer existed. */
	NS_SessionInfo s;
	if (NS_sessionInfo(&s) && s.role == NS_ROLE_CLIENT && s.network[0]) {
		ns_log("the host's network is gone - ending the guest session\n");
		NS_endSession();
	}
	return back ? NS_RECOVERY_DONE : NS_RECOVERY_FAILED;
}

/* Are we currently sitting on one of our own ad hoc networks?
 *
 * Observable, unlike joined_hotspot, which is process-local. The normal flow is
 * join -> leave the app to play -> come back later to end the session, and by
 * then joined_hotspot is false in a fresh process - so gating the client-side
 * restore on it meant ending a session left the device on a network that was
 * about to be torn down. */
static bool on_own_adhoc(void) {
	char ssid[NS_SSID_LEN + 40] = "";
	wifi_plat_out(ssid, sizeof(ssid), "assoc-ssid");
	return NS_isAdhocName(ssid);
}

static void wifi_client_leave_adhoc(void) {
	if (!joined_hotspot && !on_own_adhoc()) return;
	ns_log("leaving ad hoc network, restoring wifi\n");
	wifi_client_stack_up();
	joined_hotspot = false;
}

/* An in-process flag is not enough: the app can be reopened after a crash or a
 * quit that skipped teardown, and a hotspot left running still has to be
 * cleanable. */
static bool hotspot_processes_alive(void) {
	return ap_hostapd_alive() || ap_udhcpd_alive() || ap_supplicant_pid() != 0;
}

static bool active_hotspot_interface(char* out, int len) {
	out[0] = '\0';
	if (ns_ap_if[0]) {
		snprintf(out, len, "%s", ns_ap_if);
		return true;
	}
	if (!hotspot_processes_alive()) return false;

	/* An H700's AP supplicant records its interface; hostapd's config does. */
	FILE* conf = fopen(AP_IFACE, "r");
	if (conf && ap_supplicant_pid()) {
		if (fscanf(conf, "%63s", out) != 1) out[0] = '\0';
		fclose(conf);
		return out[0] != '\0';
	}
	if (conf) fclose(conf);
	conf = fopen("/tmp/netplay_hostapd.conf", "r");
	char line[128];
	while (conf && fgets(line, sizeof(line), conf)) {
		if (sscanf(line, "interface=%63s", out) == 1) break;
	}
	if (conf) fclose(conf);
	return out[0] != '\0';
}

/* A host that took the Ad Hoc Network Switch left its station network for the
 * AP and owes a reconnect. In this process that is host_switched; in an app
 * reopened mid-session it is the wifi_restore record, which a host only writes
 * when it switches (a guest's record goes with joined_hotspot / on_own_adhoc). */
static bool host_switched;

static bool host_owes_reconnect(void) {
	if (host_switched) return true;
	if (joined_hotspot || on_own_adhoc()) return false;
	char path[512];
	snprintf(path, sizeof(path), "%s/wifi_restore", ns_state);
	return file_exists(path);
}

/* The Ad Hoc Network Switch on a firmware that brings its station back on
 * its own (spruce runs wifi.sh apply after every game): while this device
 * hosts a switched ad hoc network, a station supplicant on wlan0 is the
 * firmware's, and would pull the shared radio to the house network's channel
 * mid-session - so it goes down again. By PID, never killall: an H700's AP
 * is a wpa_supplicant too. The broker calls this every two seconds. */
void NS_switchGuardTick(void) {
#ifdef NETPLAY_SPRUCE
	if (!host_owes_reconnect() || !NS_isArmed()) return;
	NS_SessionInfo info;
	if (!NS_sessionInfo(&info) || info.role != NS_ROLE_HOST || !info.network[0]) return;
	char apif[32] = "";
	FILE* f = fopen(AP_IFACE, "r");
	if (f) { if (fgets(apif, sizeof(apif), f)) apif[strcspn(apif, "\r\n")] = '\0'; fclose(f); }
	if (!apif[0] && (f = fopen("/tmp/netplay_hostapd.conf", "r"))) {
		char l[128];
		while (fgets(l, sizeof(l), f)) if (sscanf(l, "interface=%31s", apif) == 1) break;
		fclose(f);
	}
	if (strcmp(apif, "wlan0")) {
		/* The AP elsewhere (a Brick's wlan1): spruce's supplicant stays,
		 * disconnected. Something reconnected it: idle it again. */
		char state[32] = "";
		wifi_plat_out(state, sizeof(state), "station-state");
		if (!state[0] || !strcmp(state, "DISCONNECTED") || !strcmp(state, "INACTIVE") ||
		    !strcmp(state, "INTERFACE_DISABLED"))
			return;
		wifi_plat("station-idle");
		wifi_plat("dhcp-stop");
		system("ip addr flush dev wlan0 2>/dev/null; ip route flush dev wlan0 2>/dev/null");
		ns_log("ad hoc switch: the station was %s again; idle again while this device hosts\n", state);
		return;
	}
	/* A one-radio device serves the AP on wlan0 with a supplicant of its
	 * own: the station's has to go. */
	int pids[4], n = station_supplicants(pids, 4), stopped = 0;
	for (int i = 0; i < n; i++) if (kill(pids[i], SIGTERM) == 0) stopped++;
	if (!stopped) return;
	wifi_plat("dhcp-stop");
	ns_log("ad hoc switch: the firmware brought the station back (%d supplicant%s); stopped again "
	       "while this device hosts\n", stopped, stopped == 1 ? "" : "s");
#endif
}

static void host_switch_back(void) {
	if (!host_switched) return;
	ns_log("ad hoc switch: back to the station network\n");
	host_switched = false;
	if (wifi_client_stack_up()) {
		char path[512];
		snprintf(path, sizeof(path), "%s/wifi_restore", ns_state);
		remove(path);
		snprintf(path, sizeof(path), "%s/wifi_restore_hook", ns_state);
		remove(path);
	}
}

bool NS_hotspotStart(const char* ssid, const char* psk, char* err, int errlen) {
	/* Already serving this network? Leave it alone.
	 *
	 * Tearing it down and rebuilding it is what stranded a client that had
	 * already joined: the old AP was killed, the restart then failed, and the
	 * peer was left associated to a network that no longer existed with no way
	 * back. Restarting is only worth the risk if something is actually wrong. */
	if (!NS_validAdhocSsid(ssid) || !NS_validAdhocPsk(psk)) {
		snprintf(err, errlen, "invalid network name or passphrase");
		return false;
	}
	char cur[256];
	bool supplicant_ap = ap_via_supplicant();
	if (hotspot_running && ns_ap_if[0] &&
	    (supplicant_ap ? ap_supplicant_pid() != 0 : ap_hostapd_alive())) {
		if (supplicant_ap)
			snprintf(cur, sizeof(cur), "wpa_cli -p %s -i %s status 2>/dev/null | grep -qx 'ssid=%s'",
			         AP_WPA_CTRL, ns_ap_if, ssid);
		else
			snprintf(cur, sizeof(cur), "iw dev %s info 2>/dev/null | grep -q 'ssid %s'", ns_ap_if, ssid);
		if (system(cur) == 0) {
			ns_log("AP already up on %s as %s - keeping it\n", ns_ap_if, ssid);
			return true;
		}
	}

	if (foreign_hotspot()) {
		snprintf(err, errlen, "another app is hosting a network here - stop it first");
		return false;
	}
	drop_monitor_interfaces();

	char apif[64];
	if (!ap_interface(apif, sizeof(apif))) {
		snprintf(err, errlen, "no AP interface on this device - it cannot host ad hoc");
		return false;
	}
	char udhcpd[512];
	if (!udhcpd_command(udhcpd, sizeof(udhcpd))) {
		/* my282 ships no udhcpd, and neither does the H700's firmware (this
		 * pak brings one for it). Without it a client associates and then sits
		 * with no address, which used to read as a hang. Say so instead. */
		snprintf(err, errlen, "no udhcpd on this device - it cannot host ad hoc");
		return false;
	}

	/* Follow the station if there is one - the radio permits a single channel.
	 * Free of that constraint, survey and take the quietest. */
	/* (spruce brings the station back after every game; the broker's
	 * NS_switchGuardTick takes it down again while the session lasts) */
	bool adhoc_switch = ns_set.adhoc_switch;
	/* Only an H700's dual-band radio can be on 5 GHz; a Brick's is 2.4 only. */
	if (!adhoc_switch && supplicant_ap) station_steer_24();
	int ch = station_home_channel();
	/* Ad Hoc Network Switch: leave the station network so the AP can take the
	 * quietest channel instead of whatever the router is on. Surveyed now,
	 * while still associated; the client stack comes down just before hostapd
	 * starts, so a failure before then leaves WiFi as it was. */
	bool switch_station = false;
	if (ch && adhoc_switch) {
		int quiet = quiet_channel();
		if (quiet) {
			ns_log("ad hoc switch: leaving the station network on channel %d for channel %d\n",
			       ch, quiet);
			ch = quiet;
			switch_station = true;
		}
	}
	if (!ch) ch = quiet_channel();
	if (!ch) ch = 1;

	FILE* f = fopen("/tmp/netplay_hostapd.conf", "w");
	if (!f) { snprintf(err, errlen, "cannot write hostapd config"); return false; }
	fprintf(f,
		"interface=%s\ndriver=nl80211\nssid=%s\nhw_mode=g\nchannel=%d\n"
		"auth_algs=1\nwpa=2\nwpa_passphrase=%s\nwpa_key_mgmt=WPA-PSK\n"
		"rsn_pairwise=CCMP\nctrl_interface=/var/run/hostapd\n"
		/* No group key changes. hostapd before 2.10 changes it every
		 * 600 s, and the Mini Flip (RTL8188F) never answers the group
		 * key message: the AP dropped it from the network every ten
		 * minutes (2026-12-02). A session's network is private and
		 * short-lived, so one group key for its life is fine. */
		"wpa_group_rekey=0\nwpa_gmk_rekey=0\n",
		apif, ssid, ch, psk);
	fclose(f);

	f = fopen("/tmp/netplay_udhcpd.conf", "w");
	if (!f) { snprintf(err, errlen, "cannot write dhcp config"); return false; }
	fprintf(f,
		"start 10.0.0.20\nend 10.0.0.40\ninterface %s\n"
		"lease_file /tmp/netplay_udhcpd.leases\npidfile /tmp/netplay_udhcpd.pid\n"
		"option subnet 255.255.255.0\noption lease 3600\n", apif);
	fclose(f);
	system("touch /tmp/netplay_udhcpd.leases");

	/* Same graceful shutdown as the teardown path - see NS_hotspotStop. A
	 * SIGKILL here with a client still associated can wedge the radio. */
	ap_daemon_signal("hostapd", AP_HOSTAPD_CONF, SIGTERM);
	for (int i = 0; i < 10; i++) {
		if (!ap_hostapd_alive()) break;
		usleep(500 * 1000);
	}
	ap_daemon_signal("hostapd", AP_HOSTAPD_CONF, SIGKILL);
	ap_daemon_signal("udhcpd", AP_UDHCPD_CONF, SIGTERM);
	ap_daemon_signal("udhcpd", AP_UDHCPD_CONF, SIGKILL);
	if (supplicant_ap) ap_supplicant_stop(apif);
	sleep(1);

	/* Reset the interface before handing it to hostapd.
	 *
	 * Killing hostapd does not undo what it did: the interface is left type AP
	 * with the SSID still set and the channel still claimed, and a later hostapd
	 * then fails with "Could not set channel for kernel driver". This only shows
	 * up on the second session - the first works because the interface is clean
	 * - which is exactly how it looked like ad hoc had regressed.
	 *
	 * Note what is *not* here: the client stack is left alone. The host stays on
	 * the existing network, so discovery keeps working and only one device has
	 * to move. */
	char cmd[512];
	drop_monitor_interfaces();
	snprintf(cmd, sizeof(cmd), "ip link set %s down 2>/dev/null", apif);      system(cmd);
	snprintf(cmd, sizeof(cmd), "ip addr flush dev %s 2>/dev/null", apif);     system(cmd);
	if (!supplicant_ap) {
		snprintf(cmd, sizeof(cmd), "iw dev %s set type managed 2>/dev/null", apif); system(cmd);
	}
	sleep(1);

	/* Not -B. Its exit status only says it forked, which it does even when the
	 * channel is rejected - the old "hostapd would not start" branch could never
	 * fire. Run it in the background and wait for it to say AP-ENABLED. */
	/* Takes the client stack down the way a guest's join does, leaving the
	 * same wifi_restore record, so a crash or reboot mid-session still has a
	 * way back. */
	if (switch_station) {
#ifdef NETPLAY_SPRUCE
		if (strcmp(apif, "wlan0")) {
			/* The AP on its own interface (a Brick's wlan1): spruce's
			 * supplicant stays, disconnected, so spruce's wifi.sh apply after
			 * each game finds it running and leaves it be (a killed one it
			 * restarts, and that reconnected). spruce_stack_up reassociates
			 * it at the end, the same way a guest's comes back. */
			char path[512];
			snprintf(path, sizeof(path), "%s/wifi_restore", ns_state);
			FILE* w = fopen(path, "w");
			if (w) { fprintf(w, "spruce\n"); fclose(w); }
			wifi_plat("station-idle");
			wifi_plat("dhcp-stop");
			system("ip addr flush dev wlan0 2>/dev/null; ip route flush dev wlan0 2>/dev/null");
		} else
			wifi_client_stack_down();
#else
		wifi_client_stack_down();
#endif
		host_switched = true;
	}

	ns_log("starting AP on %s channel %d (station is on %d) with %s\n", apif, ch, station_channel(),
	       supplicant_ap ? "wpa_supplicant" : "hostapd");
	if (supplicant_ap) {
		/* wpa_supplicant's AP mode: mode=2 with a fixed frequency. ap_scan=2
		 * makes it use the network block as given rather than scanning for it.
		 * The same AP-ENABLED line lands in the same log as hostapd's. */
		f = fopen(AP_WPA_CONF, "w");
		if (!f) { snprintf(err, errlen, "cannot write AP config"); host_switch_back(); return false; }
		fprintf(f,
			"ctrl_interface=%s\nap_scan=2\nnetwork={\n\tssid=\"%s\"\n\tmode=2\n\tfrequency=%d\n"
			"\tkey_mgmt=WPA-PSK\n\tproto=RSN\n\tpairwise=CCMP\n\tgroup=CCMP\n\tpsk=\"%s\"\n}\n",
			AP_WPA_CTRL, ssid, ch == 14 ? 2484 : 2407 + 5 * ch, psk);
		fclose(f);
		f = fopen(AP_IFACE, "w");
		if (f) { fprintf(f, "%s\n", apif); fclose(f); }
		remove("/tmp/netplay_hostapd.log");
		snprintf(cmd, sizeof(cmd), "ip link set %s up 2>/dev/null", apif); system(cmd);
		snprintf(cmd, sizeof(cmd),
		         "wpa_supplicant -B -D nl80211 -i %s -c " AP_WPA_CONF " -P " AP_WPA_PID
		         " -f /tmp/netplay_hostapd.log >/dev/null 2>&1", apif);
		system(cmd);
	} else {
		system("hostapd /tmp/netplay_hostapd.conf > /tmp/netplay_hostapd.log 2>&1 &");
	}

	bool up = false;
	for (int i = 0; i < 12 && !up; i++) {
		sleep(1);
		if (supplicant_ap ? !ap_supplicant_pid() : !ap_hostapd_alive()) break;
		up = system("grep -q AP-ENABLED /tmp/netplay_hostapd.log 2>/dev/null") == 0;
	}
	if (!up) {
		snprintf(err, errlen, "AP would not start on %s ch%d - see netplay_hostapd.log", apif, ch);
		ns_log("%s\n", err);
		system("sed 's/^/[netplay-app]   hostapd: /' /tmp/netplay_hostapd.log 1>&2 2>/dev/null");
		if (supplicant_ap) ap_supplicant_stop(apif);
		else ap_daemon_signal("hostapd", AP_HOSTAPD_CONF, SIGTERM);
		host_switch_back();
		return false;
	}

	/* hostapd owns the interface now, so the address goes on after it is up. */
	snprintf(cmd, sizeof(cmd), "ip addr flush dev %s 2>/dev/null", apif); system(cmd);
	snprintf(cmd, sizeof(cmd), "ip addr add " NS_HOTSPOT_HOST_IP "/24 dev %s 2>/dev/null", apif);
	system(cmd);

	snprintf(cmd, sizeof(cmd), "%s /tmp/netplay_udhcpd.conf >/dev/null 2>&1", udhcpd);
	system(cmd);
	if (!ap_udhcpd_alive()) {
		snprintf(err, errlen, "AP up but udhcpd would not run - clients get no address");
		ns_log("%s\n", err);
		if (supplicant_ap) ap_supplicant_stop(apif);
		else ap_daemon_signal("hostapd", AP_HOSTAPD_CONF, SIGTERM);
		host_switch_back();
		return false;
	}
	ns_log("AP up on %s as %s, serving %s\n", apif, ssid, NS_HOTSPOT_HOST_IP);

	/* Following the station: pin it to this channel for the session, so a
	 * roam or a scan cannot pull the shared radio - and the network with it -
	 * elsewhere. NS_hotspotStop lifts it. */
	if (!switch_station && station_channel() == ch) {
		int freq = ch == 14 ? 2484 : 2407 + 5 * ch;
		if (wifi_plat("station-pin %d", freq) == 0) {
			system("touch /tmp/netplay_station_pinned");
			ns_log("station held to %d MHz while hosting\n", freq);
		}
	}

	snprintf(ns_ap_if, sizeof(ns_ap_if), "%s", apif);
	hotspot_running = true;
	return true;
}

/* Where the platform's own supplicant listens.
 *
 * The frontend's WiFi status - the signal icon, the SSID, everything
 * PLAT_wifiConnection reports - is read with `wpa_cli -p <dir>`. Replacing the
 * supplicant with one on a different control socket leaves that layer blind: it
 * reports no connection and the icon disappears, while the radio is in fact
 * associated and passing traffic. Reusing the platform's directory keeps the
 * frontend able to see us, in game as well as in this app.
 *
 * Taken from -O on the running command line if present (tg5040), otherwise from
 * ctrl_interface= in the config it was given (my282). */
static bool platform_ctrl_dir(char* out, int len) {
	wifi_plat_out(out, len, "ctrl-dir");
	return out[0] != '\0';
}

bool NS_hotspotJoin(const char* ssid, const char* psk, char* err, int errlen) {
	if (!NS_validAdhocSsid(ssid) || !NS_validAdhocPsk(psk)) {
		snprintf(err, errlen, "invalid network name or passphrase");
		return false;
	}
	if (foreign_hotspot()) {
		snprintf(err, errlen, "another app is hosting a network here - stop it first");
		return false;
	}
	char ctrl[256];
	if (!platform_ctrl_dir(ctrl, sizeof(ctrl))) {
		snprintf(ctrl, sizeof(ctrl), "/var/run/wpa_supplicant");
		ns_log("no platform ctrl_interface found - frontend wifi status will be blank\n");
	} else {
		ns_log("joining %s, reusing ctrl_interface %s\n", ssid, ctrl);
	}

	FILE* f = fopen("/tmp/netplay_wpa.conf", "w");
	if (!f) { snprintf(err, errlen, "cannot write supplicant config"); return false; }
	fprintf(f,
		"ctrl_interface=%s\nupdate_config=1\n"
		"network={\n\tssid=\"%s\"\n\tpsk=\"%s\"\n\tkey_mgmt=WPA-PSK\n"
		"\tpriority=99\n}\n", ctrl, ssid, psk);
	fclose(f);

#ifdef NETPLAY_SPRUCE
	/* spruce's supplicant stays (see wifi-platform.sh). The record is what tells
	 * the watchdog and a reopened app there is something to put back. */
	{
		char path[512];
		snprintf(path, sizeof(path), "%s/wifi_restore", ns_state);
		FILE* w = fopen(path, "w");
		if (w) { fprintf(w, "spruce\n"); fclose(w); }
	}
#else
	/* Capture how the platform runs its supplicant before killing it - that is
	 * what puts the existing network back afterwards. */
	wifi_client_stack_down();
#endif
	joined_hotspot = true;   /* set before the first failure path can return */
#ifdef NETPLAY_SPRUCE
	/* The address to see change; none when we are already on this network. */
	char old_ip[NS_IP_LEN] = "";
	struct in_addr parsed;
	if (!wifi_associated(ssid)) {
		wifi_plat_out(old_ip, sizeof(old_ip), "ip");
		if (inet_pton(AF_INET, old_ip, &parsed) != 1) old_ip[0] = '\0';
	}
#endif

	for (int attempt = 1; attempt <= NS_JOIN_ATTEMPTS; attempt++) {
#ifdef NETPLAY_SPRUCE
		if (wifi_plat("spruce-join '%s' '%s'", ssid, psk) != 0)
			ns_log("spruce's supplicant did not take %s (attempt %d)\n", ssid, attempt);
#else
		system("ip link set wlan0 up 2>/dev/null");
		system("wpa_supplicant -B -D nl80211 -i wlan0 -c /tmp/netplay_wpa.conf >/dev/null 2>&1");
#endif

		/* Bounded per attempt: five unbounded tries is minutes of black screen. */
		bool assoc = false;
		for (int i = 0; i < NS_JOIN_ASSOC_S && !assoc; i++) {
			if (ns_progress) ns_progress("Connecting", attempt, NS_JOIN_ATTEMPTS);
			sleep(1);
			assoc = wifi_associated(ssid);
		}

		if (assoc) {
			/* iw reports the SSID as soon as it associates, which is before the
			 * 4-way handshake finishes - a DHCP request sent in that gap is
			 * simply dropped. */
			if (ns_progress) ns_progress("Getting an address", attempt, NS_JOIN_ATTEMPTS);
			sleep(1);
			/* Poll for the address rather than trusting the client's exit
			 * status: a platform whose DHCP is driven by the supplicant hook
			 * has no exit status to read, and a client that is simply not
			 * installed returns 127, which is not "no lease". */
			for (int j = 0; j < 2; j++) {
#ifdef NETPLAY_SPRUCE
				/* wlan0 still holds the house address until spruce's client
				 * releases it, so an address only counts after the renew. */
				wifi_plat("spruce-renew");
				usleep(500 * 1000);
#else
				wifi_plat("dhcp-start");
#endif
				bool leased = false;
				for (int w = 0; w < NS_JOIN_DHCP_S && !leased; w++) {
					if (ns_progress)
						ns_progress("Getting an address", attempt, NS_JOIN_ATTEMPTS);
					sleep(1);
#ifdef NETPLAY_SPRUCE
					/* Not just any address: the house one would name the
					 * house router as this session's host (NS_hotspotHost). */
					leased = wifi_plat("adhoc-leased '%s' '%s'", ssid, old_ip) == 0;
#else
					leased = wifi_has_ip();
#endif
				}
				if (leased) {
					snprintf(joined_ssid, sizeof(joined_ssid), "%s", ssid);
					snprintf(joined_psk,  sizeof(joined_psk),  "%s", psk);

					/* Guard the window where stranding is possible: from here
					 * until the session ends. Detached, so it outlives this app
					 * - which is the point, since the stranding shows up while
					 * you are somewhere else entirely. */
					char wd[700];
					snprintf(wd, sizeof(wd),
					         "if command -v start-stop-daemon >/dev/null 2>&1; then "
					         "  start-stop-daemon -S -b -m -p /tmp/netplay_watchdog_ssd.pid "
					         "    -x /bin/sh -- "
					         "    '%s/launcher/wifi-watchdog.sh' '%s'; "
					         "else ( sh '%s/launcher/wifi-watchdog.sh' '%s' </dev/null & ); fi",
					         ns_pak, ns_pak, ns_pak, ns_pak);
					system(wd);
					ns_log("started wifi watchdog\n");
					return true;
				}
			}
			snprintf(err, errlen, "joined %s but no address (attempt %d)", ssid, attempt);
		} else {
			snprintf(err, errlen, "could not find %s (attempt %d)", ssid, attempt);
		}

#ifndef NETPLAY_SPRUCE
		system("killall -q wpa_supplicant 2>/dev/null");
#endif
		if (attempt < NS_JOIN_ATTEMPTS) {
			for (int i = 0; i < NS_JOIN_GAP_S; i++) {
				if (ns_progress) ns_progress("Retrying", attempt + 1, NS_JOIN_ATTEMPTS);
				sleep(1);
			}
		}
	}

	/* Never leave the radio stranded on a network that did not work. */
	NS_hotspotStop();
	return false;
}

void NS_hotspotStop(void) {
	announce_ssid[0] = '\0';
	announce_psk[0]  = '\0';
	if (file_exists("/tmp/netplay_station_pinned")) {
		wifi_plat("station-unpin");
		remove("/tmp/netplay_station_pinned");
		ns_log("station free to roam again\n");
	}
	/* Recover the AP interface before stopping its owner. A reopened app has no
	 * process-local ns_ap_if, but still must return the interface to managed
	 * mode when ending a broker-owned session. */
	char recovered_ap_if[64];
	if (!ns_ap_if[0] && active_hotspot_interface(recovered_ap_if, sizeof(recovered_ap_if)))
		snprintf(ns_ap_if, sizeof(ns_ap_if), "%s", recovered_ap_if);

	/* Host and client undo different things, and doing the wrong one is how
	 * Turn off used to take a device off WiFi with no way back. */
	if (hotspot_running || hotspot_processes_alive()) {
		/* Asked first: someone else's AP may have the interface by now. */
		bool foreign = foreign_hotspot();
		/* Let hostapd shut down properly. This is not politeness.
		 *
		 * SIGTERM makes hostapd deauthenticate its stations and hand the
		 * interface back in an orderly way. Sending SIGKILL straight after it -
		 * which is what this used to do, with no wait in between - kills it
		 * before any of that happens, leaving the driver holding an AP with a
		 * station still associated. On a single-radio device that also carries
		 * the station interface, that wedged the whole radio: the Brick froze
		 * hard mid-session and took several reboots and manual WiFi toggling to
		 * recover. Ending a session must never be able to do that.
		 *
		 * udhcpd genuinely does ignore SIGTERM on these images, so it still
		 * needs escalating - but separately, and only it. */
		ap_daemon_signal("hostapd", AP_HOSTAPD_CONF, SIGTERM);
		for (int i = 0; i < 10; i++) {          /* up to ~5s for a clean exit */
			if (!ap_hostapd_alive()) break;
			usleep(500 * 1000);
		}
		if (ap_hostapd_alive()) {
			ns_log("hostapd did not exit on SIGTERM - escalating\n");
			ap_daemon_signal("hostapd", AP_HOSTAPD_CONF, SIGKILL);
			sleep(1);
		}

		/* An H700's AP is its own wpa_supplicant: told to terminate, which
		 * deauthenticates its stations the same orderly way. */
		if (ns_ap_if[0]) ap_supplicant_stop(ns_ap_if);

		ap_daemon_signal("udhcpd", AP_UDHCPD_CONF, SIGTERM);
		ap_daemon_signal("udhcpd", AP_UDHCPD_CONF, SIGKILL);
		/* Put the interface back to a state the next hostapd can configure.
		 * Leaving it type AP with a channel claimed is what made the second
		 * session fail where the first succeeded. */
		if (!foreign) drop_monitor_interfaces();
		if (ns_ap_if[0] && !foreign) {
			char cmd[256];
			snprintf(cmd, sizeof(cmd), "ip addr flush dev %s 2>/dev/null", ns_ap_if);   system(cmd);
			snprintf(cmd, sizeof(cmd), "ip link set %s down 2>/dev/null", ns_ap_if);    system(cmd);
			snprintf(cmd, sizeof(cmd), "iw dev %s set type managed 2>/dev/null", ns_ap_if); system(cmd);
		}
		ns_log("AP stopped\n");
		station_unsteer();
		hotspot_running = false;
		ns_ap_if[0] = '\0';
		/* The host never took the client stack down, but it can still have
		 * lost the house network: the AP holds the radio's one channel, and if
		 * the router moves to another mid-session every rejoin fails until the
		 * supplicant backs off and stops trying, staying off after the AP is
		 * gone (2026-10-26, a router moving from channel 10 to 7 overnight).
		 * Ask it to start over. A host that took the Ad Hoc Network Switch
		 * gave the network up on purpose, and gets its client stack back. */
		if (host_owes_reconnect()) {
			host_switched = true;
			host_switch_back();
		} else if (!wifi_link_up()) {
			ns_log("station not associated after the AP stopped - reconfiguring the supplicant\n");
			wifi_plat("supplicant-reconfigure");
		}
	}

	/* Restore the client stack if we moved it - judged by what the radio is
	 * actually associated to, not by a flag this process may not have set. */
	wifi_client_leave_adhoc();
}

bool NS_hotspotActive(void) { return hotspot_running || joined_hotspot; }

/* Can this device serve a network at all?
 *
 * Asked before offering the choice, so a device that cannot do it never shows
 * an option that would fail. Platforms differ here and the answer is not
 * knowable in advance - probe rather than assume. */
bool NS_canHostAdhoc(void) {
	/* Cached: this is called from render, several times per frame, and the
	 * uncached version spawns a shell running `iw dev` each time. The set of
	 * wireless interfaces does not change under us during a session - hostapd
	 * adds and removes a monitor vif, which ap_interface already ignores. */
	static int cached = -1;
	if (cached < 0) {
		char apif[64];
		cached = ap_interface(apif, sizeof(apif)) ? 1 : 0;
		ns_log("ad hoc hosting: %s\n", cached ? "supported" : "no AP-capable interface");
	}
	return cached != 0;
}

void NS_setProgressCallback(NS_ProgressFn fn) { ns_progress = fn; }

void NS_wifiRestore(void) {
	char path[512];
	snprintf(path, sizeof(path), "%s/wifi_restore", ns_state);

	if (foreign_hotspot()) {
		ns_log("restore wifi: another app serves a network on this radio - left alone\n");
		return;
	}

	/* Stop serving too - on one radio, an AP left running is part of why the
	 * client stack cannot settle. */
	if (hotspot_running || hotspot_processes_alive()) NS_hotspotStop();

	joined_hotspot = false;
	if (wifi_client_stack_up()) {              /* see NS_wifiRecoverIfStranded */
		remove(path);
		char hook[512];
		snprintf(hook, sizeof(hook), "%s/wifi_restore_hook", ns_state);
		remove(hook);
	}
}

/* Who is actually on our network.
 *
 * Associated does not mean reachable - a station can hold the radio link and
 * still have no address - so this reports the address where one is known and
 * says so plainly when it is not, rather than implying a working peer. */
int NS_hotspotClients(NS_Client* out, int max) {
	if (!out || max <= 0) return 0;

	/* A broker or newly opened setup app has no process-local hotspot flags.
	 * Reconstruct the interface from the config owned by the still-live hostapd
	 * instead of making every post-launch guest table look empty. */
	char apif[64] = "";
	active_hotspot_interface(apif, sizeof(apif));
	if (!apif[0]) return 0;

	if (!have_command("iw")) {
		/* No station dump without iw (the H700): a guest is anyone holding
		 * a complete neighbour entry on the AP interface, which a guest that
		 * took a lease and talked to us does. */
		FILE* a = fopen("/proc/net/arp", "r");
		char row[256];
		int n = 0;
		while (a && n < max && fgets(row, sizeof(row), a)) {
			char ip[NS_IP_LEN], flags[16], hw[32], dev[64];
			if (sscanf(row, "%15s %*s %15s %31s %*s %63s", ip, flags, hw, dev) != 4) continue;
			if (strcmp(dev, apif) || strcmp(flags, "0x2")) continue;
			snprintf(out[n].mac, sizeof(out[n].mac), "%s", hw);
			snprintf(out[n].ip, sizeof(out[n].ip), "%s", ip);
			n++;
		}
		if (a) fclose(a);
		return n;
	}

	char cmd[256];
	snprintf(cmd, sizeof(cmd),
	         "iw dev %s station dump 2>/dev/null | sed -n 's/^Station \\([0-9a-f:]*\\).*/\\1/p'",
	         apif);
	FILE* p = popen(cmd, "r");
	if (!p) return 0;

	int n = 0;
	char mac[32];
	while (n < max && fgets(mac, sizeof(mac), p)) {
		char* nl = strpbrk(mac, "\r\n");
		if (nl) *nl = '\0';
		if (!mac[0]) continue;

		snprintf(out[n].mac, sizeof(out[n].mac), "%s", mac);
		out[n].ip[0] = '\0';

		/* The lease lands in the kernel's neighbour table once the client
		 * actually talks to us, which is the thing worth showing. Read
		 * directly: the broker refreshes this during play, and a process per
		 * station per refresh was most of its cost. */
		FILE* a = fopen("/proc/net/arp", "r");
		char row[256];
		while (a && fgets(row, sizeof(row), a)) {
			char ip[NS_IP_LEN], hw[32], dev[64];
			if (sscanf(row, "%15s %*s %*s %31s %*s %63s", ip, hw, dev) != 3) continue;
			if (strcasecmp(hw, mac) || strcmp(dev, apif)) continue;
			snprintf(out[n].ip, sizeof(out[n].ip), "%s", ip);
			break;
		}
		if (a) fclose(a);
		n++;
	}
	pclose(p);
	return n;
}
