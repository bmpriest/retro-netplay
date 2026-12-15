/*
 * Session-lifetime host services.
 *
 * This process is deliberately independent of the setup UI. It owns the
 * lightweight discovery beacon and compatibility listener until the shared session
 * disappears or it receives SIGTERM, and publishes a small status snapshot for
 * any newly opened Netplay.pak process.
 */

#include "netsetup.h"
#include "internet.h"
#include "sessionlink.h"

#include <errno.h>
#include <fcntl.h>
#include <pthread.h>
#include <signal.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <unistd.h>

static volatile sig_atomic_t stopping;

static void stop_signal(int sig) {
	(void)sig;
	stopping = 1;
}

static bool write_pid(const char* path) {
	int fd = open(path, O_WRONLY | O_CREAT | O_EXCL, 0644);
	if (fd < 0) return false;
	char pid[32];
	int n = snprintf(pid, sizeof(pid), "%d\n", getpid());
	bool ok = write(fd, pid, (size_t)n) == n;
	close(fd);
	if (!ok) remove(path);
	return ok;
}

/* What broker.status holds; cleared as each session's broker starts, which on
 * Android is in the same process as the last one's. */
static char last_status[1024];

static void publish_status(const char* status_path, const NS_SessionInfo* session) {
	NS_Client clients[NS_MAX_CLIENTS];
	/* Only ad-hoc sessions run hostapd; skip pidof/iw subprocesses on LAN/internet/cable. */
	int count = session->psk[0] ? NS_hotspotClients(clients, NS_MAX_CLIENTS) : 0;

	/* LAN hosts do not have a station table owned by hostapd. Compatibility
	 * negotiation still gives us the admitted guests' addresses. */
	if (count == 0) {
		char ips[NS_MAX_CLIENTS][NS_IP_LEN];
		int n = NS_compatPeers(ips, NS_MAX_CLIENTS);
		for (int i = 0; i < n; i++) {
			memset(&clients[i], 0, sizeof(clients[i]));
			snprintf(clients[i].ip, sizeof(clients[i].ip), "%s", ips[i]);
			snprintf(clients[i].mac, sizeof(clients[i].mac), "compatibility peer");
		}
		count = n;
	}

	char buf[1024];
	int pos = snprintf(buf, sizeof(buf), "pid=%d\nnetwork=%s\nguest_count=%d\n",
	                   getpid(), session->network, count);
	for (int i = 0; i < count && pos > 0 && (size_t)pos < sizeof(buf); i++) {
		int n = snprintf(buf + pos, sizeof(buf) - (size_t)pos,
		                 "guest_%d_id=%s\nguest_%d_ip=%s\n",
		                 i, clients[i].mac, i, clients[i].ip);
		if (n < 0) break;
		pos += n;
	}
	if (!strcmp(buf, last_status)) return;
	snprintf(last_status, sizeof(last_status), "%s", buf);

	char temporary[600];
	snprintf(temporary, sizeof(temporary), "%s.tmp.%d", status_path, getpid());
	FILE* f = fopen(temporary, "w");
	if (!f) return;
	fputs(buf, f);
	if (fclose(f) == 0) rename(temporary, status_path);
	else remove(temporary);
}

/* The session's internet room and passkey, when it is an internet session. */
static bool session_internet(char room[8], char passkey[16]) {
	char line[256], path[600];
	room[0] = passkey[0] = '\0';
	snprintf(path, sizeof(path), "%s/session", NS_statePath());
	FILE* f = fopen(path, "r");
	if (!f) return false;
	while (fgets(line, sizeof(line), f)) {
		line[strcspn(line, "\r\n")] = '\0';
		if (!strncmp(line, "inet_room=", 10)) snprintf(room, 8, "%.4s", line + 10);
		else if (!strncmp(line, "inet_passkey=", 13)) snprintf(passkey, 16, "%.8s", line + 13);
	}
	fclose(f);
	return room[0] && passkey[0];
}

/* The session link's handlers (sessionlink.h). */
static void link_invite(const char* nonce, const char* system, const char* rom, const char* core, const char* nick) {
	NS_inviteRun(system, rom, core, nick, nonce);
}

/* Guest: the host changed the session (an option, the players): agree again
 * now, off the link's thread, as `ctl sync` does. Changes that arrive during a
 * sync run it once more afterwards. */
static pthread_mutex_t resync_lock = PTHREAD_MUTEX_INITIALIZER;
static bool resync_running, resync_again;

static void* resync_thread(void* arg) {
	(void)arg;
	for (;;) {
		usleep(300 * 1000);   /* let the host finish writing its own session */
		char room[8], passkey[16], peer[64] = "", err[128] = "", line[256], path[600];
		int r = -1;
		if (session_internet(room, passkey)) {
			/* Not over the internet: a join here would take over the
			 * Inet transport this agent's own link runs on, and the host's
			 * broker holds its one room for that link, so no sync could be
			 * served anyway. An internet room is two players, decided at
			 * joining. */
			snprintf(err, sizeof(err), "internet session: kept what joining decided");
		} else {
			snprintf(path, sizeof(path), "%s/session", NS_statePath());
			FILE* f = fopen(path, "r");
			while (f && fgets(line, sizeof(line), f))
				if (!strncmp(line, "peer=", 5)) snprintf(peer, sizeof(peer), "%.*s", (int)strcspn(line + 5, "\r\n"), line + 5);
			if (f) fclose(f);
			if (peer[0]) r = NS_compatSync(peer, err, sizeof(err));
			else snprintf(err, sizeof(err), "no host address in the session");
		}
		fprintf(stderr, "netplay agent: synced again with the host: %s\n", r < 0 ? err : "ok");
		pthread_mutex_lock(&resync_lock);
		bool again = resync_again;
		resync_again = false;
		if (!again) resync_running = false;
		pthread_mutex_unlock(&resync_lock);
		if (!again) return NULL;
	}
}

static void link_changed(void) {
	pthread_mutex_lock(&resync_lock);
	if (resync_running) {
		resync_again = true;
		pthread_mutex_unlock(&resync_lock);
		return;
	}
	resync_running = true;
	pthread_mutex_unlock(&resync_lock);
	pthread_t t;
	if (pthread_create(&t, NULL, resync_thread, NULL) == 0) pthread_detach(t);
	else {
		pthread_mutex_lock(&resync_lock);
		resync_running = false;
		pthread_mutex_unlock(&resync_lock);
	}
}

static void start_link(bool host) {
	char nick[NS_NICK_LEN];
	NS_nickname(nick, sizeof(nick));
	SL_Handlers h = { link_invite, host ? NULL : NS_guestAgentHostEnded, host ? NULL : link_changed };
	if (!SL_start(NS_statePath(), host, nick, &h))
		fprintf(stderr, "netplay broker: no session link (local socket)\n");
}

/* --invite SYSTEM ROM CORE: offer a game to the session peer (the launcher
 * hook runs this, detached, as a game starts) - over the session link, or
 * the old datagrams for a peer without one. */
static int invite(const char* system, const char* rom, const char* core) {
	char req[1024], reply[64] = "";
	snprintf(req, sizeof(req), "INVITE\t%s\t%s\t%s", system, rom, core);
	if (SL_request(NS_statePath(), req, reply, sizeof(reply), 5000) && !strncmp(reply, "GOT", 3)) {
		fprintf(stderr, "invitation for %s %s: received over the session link\n", system, rom);
		return 0;
	}
	fprintf(stderr, "invitation for %s %s: link %s - trying the LAN datagrams\n", system, rom, reply[0] ? reply : "absent");
	return NS_inviteSend(system, rom, core) ? 0 : 1;
}

int main(int argc, char* argv[]) {
	NS_init();
	if (argc > 1 && !strcmp(argv[1], "--guest")) {
		/* The guest's agent: the session link to the host beside the old
		 * end-of-session listener, both until the session ends. */
		NS_SessionInfo s;
		char room[8], passkey[16];
		bool internet = session_internet(room, passkey);
		start_link(false);
		if (NS_sessionInfo(&s) && !NI_linkStart(false, s.host, internet ? room : NULL, internet ? passkey : NULL))
			fprintf(stderr, "guest agent: no session link to the host\n");
		NS_guestAgentBeforeEnd = NI_linkStop;
		int rc = NS_guestAgentRun();
		/* Still linked: this device ended the session itself. Say so, so the
		 * host shows the guest gone rather than reconnecting. */
		char reply[16];
		SL_request(NS_statePath(), "LEAVE", reply, sizeof(reply), 1000);
		NI_linkStop();
		return rc;
	}
	if (argc == 5 && !strcmp(argv[1], "--invite")) return invite(argv[2], argv[3], argv[4]);
	/* --invite-result NONCE accepted|declined|missing|busy: invite.sh's
	 * answer to an invitation that came over the session link. */
	if (argc == 4 && !strcmp(argv[1], "--invite-result")) {
		char req[128], reply[32] = "";
		snprintf(req, sizeof(req), "RESULT\t%.23s\t%.15s", argv[2], argv[3]);
		return SL_request(NS_statePath(), req, reply, sizeof(reply), 3000) && !strcmp(reply, "OK") ? 0 : 1;
	}

	char pid_path[512], status_path[512];
	snprintf(pid_path, sizeof(pid_path), "%s/broker.pid", NS_statePath());
	snprintf(status_path, sizeof(status_path), "%s/broker.status", NS_statePath());
	if (!write_pid(pid_path)) {
		fprintf(stderr, "netplay broker already owned: %s\n", strerror(errno));
		return 1;
	}

#ifndef NETPLAY_ANDROID
	/* On Android this runs on a thread of the front end's process, whose
	 * signals are not ours: the loop ends when the session file goes. */
	signal(SIGINT, stop_signal);
	signal(SIGTERM, stop_signal);
	signal(SIGHUP, stop_signal);
#endif

	NS_SessionInfo session;
	if (!NS_sessionInfo(&session) || session.role != NS_ROLE_HOST) {
		fprintf(stderr, "netplay broker started without a host session\n");
		remove(pid_path);
		return 1;
	}

	NS_announceHotspot(session.network[0] ? session.network : NULL,
	                   session.psk[0] ? session.psk : NULL);
	NS_announceStart(NS_MODE_NETPLAY);

	/* An internet session's guest arrives through the rendezvous server and
	 * the encrypted path, not on the LAN listener. */
	char room[8], passkey[16];
	bool internet = session_internet(room, passkey);
	start_link(true);
	if (internet) {
		if (!NI_serveStart(room, passkey)) {
			fprintf(stderr, "netplay broker could not serve room %s over the internet\n", room);
			remove(pid_path);
			return 1;
		}
		fprintf(stderr, "netplay broker serving internet room %s\n", room);
	} else if (!NS_compatServeStart()) {
		fprintf(stderr, "netplay broker could not open compatibility listener\n");
		remove(pid_path);
		return 1;
	} else if (!NI_linkStart(true, NULL, NULL, NULL)) {
		fprintf(stderr, "netplay broker: no session link listener (UDP %d)\n", SL_LAN_PORT);
	}

	NS_inviteListen();
	last_status[0] = '\0';
	int status_tick = 0;
	while (!stopping) {
		if (!NS_isArmed()) break;
		NS_announceTick();
		if (!internet) NS_compatServeTick();
		NS_inviteTick();
		/* Read only when someone opens Netplay.pak mid-session, so a few
		 * seconds stale is fine; each refresh shells out to iw/pidof. */
		if (status_tick % 20 == 0) NS_switchGuardTick();
		if (status_tick++ % 50 == 0) publish_status(status_path, &session);
		usleep(100 * 1000);
	}

	if (internet) NI_serveStop();
	else {
		NI_linkStop();
		NS_compatServeStop();
	}
	SL_stop();
	NS_announceStop();
	remove(status_path);
	remove(pid_path);
	return 0;
}
