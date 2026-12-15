
/* The answer to the invitation this game sent as it opened: the session
 * link's daemon writes it to invite-result in the state directory
 * (app/sessionlink.h). Shown in place of the waiting message until the other
 * player arrives; NULL with no answer newer than this launch. Read at most
 * once a second. */
static const char* invite_wait_message(void) {
	static char msg[96];
	static struct timeval checked;
	static time_t launched;
	if (!launched) launched = time(NULL) - 20;   /* the invitation goes just before the game opens */
	if (checked.tv_sec && elapsed_ms(&checked) < 1000) return msg[0] ? msg : NULL;
	gettimeofday(&checked, NULL);
	msg[0] = '\0';
	const char* state = getenv("NETPLAY_STATE");
	if (!state || !state[0]) return NULL;
	char path[600], line[320], result[16] = "", nick[40] = "", answers[256] = "";
	long when = 0;
	snprintf(path, sizeof(path), "%s/invite-result", state);
	FILE* f = fopen(path, "r");
	if (!f) return NULL;
	while (fgets(line, sizeof(line), f)) {
		line[strcspn(line, "\r\n")] = '\0';
		if (!strncmp(line, "result=", 7)) snprintf(result, sizeof(result), "%.15s", line + 7);
		else if (!strncmp(line, "nick=", 5)) snprintf(nick, sizeof(nick), "%.39s", line + 5);
		else if (!strncmp(line, "time=", 5)) when = atol(line + 5);
		else if (!strncmp(line, "answers=", 8)) snprintf(answers, sizeof(answers), "%s", line + 8);
	}
	fclose(f);
	if (when < (long)launched) return NULL;
	/* Several players answered (3-4 players): each, briefly. */
	if (strchr(answers, ',')) {
		size_t used = 0;
		for (char* a = strtok(answers, ","); a && used < sizeof(msg); a = strtok(NULL, ",")) {
			char* colon = strrchr(a, ':');
			if (!colon) continue;
			*colon = '\0';
			const char* r = colon + 1;
			const char* says = !strcmp(r, "accepted") ? "is in" : !strcmp(r, "declined") ? "declined"
			                 : !strcmp(r, "missing") ? "has no game" : !strcmp(r, "busy") ? "is busy" : r;
			int w = snprintf(msg + used, sizeof(msg) - used, "%s%.12s %s", used ? ", " : "", a, says);
			if (w < 0 || (size_t)w >= sizeof(msg) - used) break;
			used += (size_t)w;
		}
		return msg[0] ? msg : NULL;
	}
	const char* who = nick[0] ? nick : "The other player";
	if (!strcmp(result, "accepted")) snprintf(msg, sizeof(msg), "%s accepted - waiting for them...", who);
	else if (!strcmp(result, "declined")) snprintf(msg, sizeof(msg), "%s declined the invitation", who);
	else if (!strcmp(result, "missing")) snprintf(msg, sizeof(msg), "%s doesn't have this game", who);
	else if (!strcmp(result, "busy")) snprintf(msg, sizeof(msg), "%s is busy (in a game)", who);
	return msg[0] ? msg : NULL;
}

static const char* recovery_status_message(void) {
	if (recovery_kind == NETLINK_RECOVERY_RESET)
		return NetLink_getRole() == NETLINK_ROLE_HOST
		       ? "Resetting both players..."
		       : "Host reset. Synchronizing...";
	if (!netplay_synced)
		return NetLink_getRole() == NETLINK_ROLE_HOST
		       ? "Sending starting state..."
		       : "Receiving state from host...";
	return NetLink_getRole() == NETLINK_ROLE_HOST
	       ? "Sending authoritative state..."
	       : "Resynchronizing from host...";
}

/* A dual-link failure is recoverable unless it is a statement about the two
 * builds. Everything that can be blamed on the network goes through the same
 * Wait / Continue solo / Exit overlay shared-screen sessions already use, so a
 * dropped packet costs a resynchronization rather than the session. */
static void dual_fail(const char* message) {
	dual_failed = 1;
	snprintf(dual_error, sizeof(dual_error), "%s", message);
	shim_log("instanced Gambatte failed: %s\n", dual_error);
}

static void dual_reset_bootstrap(void) {
	dual_identity_sent = dual_identity_checked = 0;
	dual_verdict_sent = dual_verdict_agreed = 0;
	dual_state_sent = dual_state_loaded = 0;
	dual_checkpoint_sent = dual_checkpoint_loaded = 0;
	dual_ready_sent = 0;
	dual_bootstrapped = 0;
	dual_peer_rom_found = dual_same_rom = 0;
	dual_peer_rom_zipped = 0;
	dual_peer_rom_path[0] = '\0';
	dual_wait_since.tv_sec = dual_wait_since.tv_usec = 0;
	memset(own_hashes, 0, sizeof(own_hashes));
	memset(pending_peer_hashes, 0, sizeof(pending_peer_hashes));
	dual_hash_skips = 0;
	dual_state_size = 0;
	dual_switch_state = 0;
	dual_switch_leave = 0;
	rb_leave_requested = 0;
	dual_gap_lo = 1;
	dual_gap_hi = 0;
	NetLink_resetSync();
}

/* The transport is gone or misbehaving. Tear the pairing down to its bootstrap
 * so the next connection generation re-establishes both consoles from scratch,
 * and hand the player the ordinary failure overlay meanwhile. Resuming an
 * instanced timeline across a reconnect is not possible: the peer's replica of
 * our console advanced under inputs we can no longer prove it received. */
static void dual_recoverable_fail(const char* message) {
	if (recovery_failed) return;
	dual_reset_bootstrap();
	recovery_fail(message);
}

/* Hand the launcher a demotion request and ask the frontend to close. The
 * paired core cannot speak Gambatte's network Game Link - it owns the cable
 * between its own two consoles - so a pairing this device cannot host has to
 * become a different process running the network-serial core. */
static void request_serial_fallback(uint32_t reason) {
	static const char* WHY[] = {
		"agreed", "cartridge not installed on both devices",
		"paired core unavailable", "core builds differ",
	};
	const char* why = reason < sizeof(WHY) / sizeof(WHY[0]) ? WHY[reason] : "unknown";
	const char* marker = getenv(SHIM_ENV_FALLBACK);
	if (marker && marker[0]) {
		FILE* f = fopen(marker, "w");
		if (f) { fprintf(f, "%u\n", reason); fclose(f); }
		else shim_log("could not write serial-fallback marker %s: %s\n",
		              marker, strerror(errno));
	} else {
		shim_log("no serial-fallback marker configured; cannot demote automatically\n");
	}
	shim_log("instanced link declined (%s); relaunching on network serial\n", why);
	dual_demoted = 1;
	exit_requested = 1;
	if (fe_environment) fe_environment(RETRO_ENVIRONMENT_SHUTDOWN, NULL);
}

/* Find the peer's cartridge in the local library.
 *
 * Linked play does not require equal ROMs, but it does require that this
 * device can run the peer's console, and no ROM ever crosses the network. Size
 * comes over with the identity precisely so this is a directory walk plus a
 * hash or two rather than hashing an entire Roms tree: distinct Game Boy
 * cartridges of the same length are common, cheap to reject, and rare enough
 * that the SHA-256 is computed only a handful of times.
 *
 * Archives are deliberately not opened. minarch hands us extracted content, so
 * a zipped copy of the peer's ROM cannot be size-matched from the outside and
 * that pairing falls back to network serial. */
static bool romscan_sha256(const void* data, size_t len, uint8_t out[32]) {
	Sha256 hash;
	sha256_init(&hash);
	sha256_update(&hash, data, len);
	sha256_final(&hash, out);
	return true;
}

/* Where the peer's cartridge might be, best bet first.
 *
 * A linked Game Boy cartridge lives in a Game Boy folder, so searching those
 * before the rest of the library is worth doing: on one device that is 2078
 * archives instead of 8489, and 1.6s instead of 6.9s on a cold cache. The whole
 * tree is still searched if that misses, because nothing enforces where a
 * player keeps a file. */
static void peer_rom_dirs(char roots[3][512], const char* dirs[4]) {
	const char* sd = getenv("SDCARD_PATH");
	if (!sd || !sd[0]) sd = "/mnt/SDCARD";
	/* A GBA cartridge (mGBA Dual) lives in a GBA folder: NextUI names it
	 * "Game Boy Advance (GBA)", spruce and Onion "GBA". */
	if (!content_game_boy) {
		snprintf(roots[0], 512, "%s/Roms/Game Boy Advance (GBA)", sd);
		snprintf(roots[1], 512, "%s/Roms/GBA", sd);
	} else {
		snprintf(roots[0], 512, "%s/Roms/Game Boy Color (GBC)", sd);
		snprintf(roots[1], 512, "%s/Roms/Game Boy (GB)", sd);
	}
	snprintf(roots[2], 512, "%s/Roms", sd);
	dirs[0] = roots[0];
	dirs[1] = roots[1];
	dirs[2] = roots[2];
	dirs[3] = NULL;
}

/* Long enough for a cold walk of a large library - a measured 2078-archive
 * Game Boy folder takes 1.6s, and the whole tree about 7s - and short enough
 * that a card which has stopped answering does not take the session with it. */
#define PEER_ROM_SEARCH_BUDGET_MS 12000

static bool locate_peer_rom(const uint8_t sha256[32], uint32_t size, uint32_t crc32) {
	char roots[3][512];
	const char* dirs[4];
	peer_rom_dirs(roots, dirs);

	/* The cache belongs beside the pak that produced it, and the pak's location
	 * is only known here through the core we were asked to wrap:
	 * <pak>/cores/override/<platform>/<core>.so. Deriving it from that beats
	 * an environment variable nothing in this process actually sets. */
	char cache_path[512];
	const char* core_path = getenv(SHIM_ENV_REAL_CORE);
	cache_path[0] = '\0';
	if (core_path && core_path[0]) {
		char pak[400];
		snprintf(pak, sizeof(pak), "%s", core_path);
		int trimmed = 0;
		for (; trimmed < 4; trimmed++) {
			char* slash = strrchr(pak, '/');
			if (!slash) break;
			*slash = '\0';
		}
		if (trimmed == 4 && pak[0]) {
			const char* state = getenv("NETPLAY_STATE");
			if (state && state[0]) snprintf(cache_path, sizeof(cache_path), "%s/romscan.cache", state);
			else snprintf(cache_path, sizeof(cache_path), "%s/state/romscan.cache", pak);
		}
	}
	/* Without a usable pak directory the cache simply does not persist; the
	 * search still works, it is only slower. */
	RomScanCache* cache = cache_path[0] ? romscan_cache_open(cache_path) : NULL;

	struct timeval started, finished;
	gettimeofday(&started, NULL);
	/* A large library can take this well past a frame. That is work, not a
	 * frontend that has gone away, and telling the peer we are stalled would
	 * only make it stop sending us the thing we are about to need. */
	NetLink_setCoreRunning(true);
	bool zipped = false;
	size_t examined = 0;
	/* Bounded, because the peer is blocked on this. A library on a slow or
	 * damaged card can take arbitrarily long to walk, and an unbounded search
	 * here freezes both devices with nothing on screen to distinguish it from a
	 * crash - which is exactly what happened. Giving up early costs a serial
	 * fallback; not giving up costs the session. */
	const RomScanResult result =
		romscan_find(cache, dirs, sha256, size, crc32,
		             dual_peer_rom_path, sizeof(dual_peer_rom_path),
		             &dual_peer_rom_zip, &zipped, PEER_ROM_SEARCH_BUDGET_MS,
		             &examined, romscan_sha256);
	const bool found = result == ROMSCAN_FOUND;
	NetLink_setCoreRunning(false);
	gettimeofday(&finished, NULL);
	dual_peer_rom_zipped = found && zipped;

	const size_t known = romscan_cache_count(cache);
	const size_t added = romscan_cache_added(cache);
	romscan_cache_close(cache);

	const unsigned took_ms = timeval_delta_us(&started, &finished) / 1000;
	if (found)
		shim_log("peer cartridge found %s%s (%ums, %zu examined, %zu archives "
		         "known, %zu newly read)\n",
		         dual_peer_rom_path, dual_peer_rom_zipped ? " (in archive)" : "",
		         took_ms, examined, known, added);
	else if (result == ROMSCAN_TIMED_OUT)
		shim_log("gave up looking for the peer cartridge (%u bytes, crc32 %08x) "
		         "after %ums and %zu entries; %zu archives known, %zu newly read\n",
		         size, crc32, took_ms, examined, known, added);
	else
		shim_log("peer cartridge (%u bytes, crc32 %08x) is not installed (%ums, "
		         "%zu examined, %zu archives known, %zu newly read)\n",
		         size, crc32, took_ms, examined, known, added);
	return found;
}

/* Reload the pair with one ROM per console. Console A is always index 0 and
 * console B index 1, so both handhelds build the same two-console machine
 * regardless of which one they present. minarch has already populated the
 * visible console's SRAM from this device's .sav, and that is the only copy of
 * the player's save in the process, so it is carried across the reload. */
static bool dual_rebuild_content(const char* peer_rom) {
	bool linked = peer_rom && peer_rom[0];
	/* Everything that can fail is checked before the running content is torn
	 * down. Past core.unload_game() there is no clean way back except loading
	 * something, and the frontend would be left with a core holding no game. */
	if (!dual_own_rom || !dual_own_rom_len || (linked && !core.load_game_special)) {
		shim_log("cannot rebuild the pair: %s\n",
		         !dual_own_rom_len ? "local cartridge was not retained"
		                           : "core has no two-content entry point");
		return false;
	}
	uint32_t sram_size = 0, rtc_size = 0;
	if (!dual_memory_sizes(dual_local_console, &sram_size, &rtc_size)) return false;
	uint8_t* sram = sram_size ? malloc(sram_size) : NULL;
	uint8_t* rtc = rtc_size ? malloc(rtc_size) : NULL;
	bool ok = (!sram_size || sram) && (!rtc_size || rtc);
	if (ok && sram_size) {
		void* p = core.dual_get_memory_data(dual_local_console, RETRO_MEMORY_SAVE_RAM);
		if (p) memcpy(sram, p, sram_size); else ok = false;
	}
	if (ok && rtc_size) {
		void* p = core.dual_get_memory_data(dual_local_console, RETRO_MEMORY_RTC);
		if (p) memcpy(rtc, p, rtc_size); else ok = false;
	}

	void* peer_data = NULL;
	size_t peer_len = 0;
	if (ok && linked) {
		ok = dual_peer_rom_zipped
		   ? romscan_zip_extract(peer_rom, &dual_peer_rom_zip, &peer_data, &peer_len)
		   : read_whole_file(peer_rom, &peer_data, &peer_len);
	}

	struct retro_game_info own;
	memset(&own, 0, sizeof(own));
	own.path = dual_local_rom_path[0] ? dual_local_rom_path : NULL;
	own.data = dual_own_rom;
	own.size = dual_own_rom_len;

	/* Whether this console holds the player's cartridge again after the reload,
	 * whichever path put it there. */
	bool own_loaded = false;
	if (ok) {
		core.unload_game();
		ok = core.dual_set_visible_console(dual_local_console);
		if (ok && linked) {
			struct retro_game_info infos[2];
			memset(infos, 0, sizeof(infos));
			/* Index is the console, not the owner: console A is always 0 on both
			 * handhelds, so each builds the same two-console machine. */
			unsigned local = dual_local_console == GAMBATTE_DUAL_CONSOLE_A ? 0 : 1;
			infos[local] = own;
			infos[!local].path = peer_rom;
			infos[!local].data = peer_data;
			infos[!local].size = peer_len;
			ok = core.load_game_special(GAMBATTE_DUAL_SUBSYSTEM_ID, infos, 2);
		} else if (ok) {
			ok = core.load_game(&own);
		}
		own_loaded = ok;
		if (!ok) {
			/* Put the player's own game back rather than leaving the frontend
			 * attached to a core with no content. The session is finished either
			 * way, but a visible game beats a black screen. */
			core.dual_set_visible_console(dual_local_console);
			own_loaded = core.load_game(&own);
			if (!own_loaded)
				shim_log("could not restore the local cartridge after a failed pair rebuild\n");
		}
	}

	/* Restore after the reload: the core reallocates both consoles' memory.
	 * This runs on the fallback reload too. minarch writes the visible console's
	 * SRAM to the player's .sav on quit, so a reloaded cartridge left blank
	 * would overwrite the real save. */
	bool restored = own_loaded;
	if (restored && sram_size) {
		void* p = core.dual_get_memory_data(dual_local_console, RETRO_MEMORY_SAVE_RAM);
		uint32_t now_size = 0, now_rtc = 0;
		if (p && dual_memory_sizes(dual_local_console, &now_size, &now_rtc) &&
		    now_size == sram_size) memcpy(p, sram, sram_size);
		else restored = false;
	}
	if (restored && rtc_size) {
		void* p = core.dual_get_memory_data(dual_local_console, RETRO_MEMORY_RTC);
		if (p) memcpy(p, rtc, rtc_size); else restored = false;
	}
	if (own_loaded && !restored)
		shim_log("could not carry the local save across the pair rebuild\n");
	ok = ok && restored;

	free(sram);
	free(rtc);
	free(peer_data);
	if (ok && linked)
		shim_log("loaded linked cartridges: console %c local, console %c from %s\n",
		         dual_local_console ? 'B' : 'A', dual_peer_console ? 'B' : 'A', peer_rom);
	else if (ok)
		shim_log("rebuilt the pair from the local cartridge alone\n");
	return ok;
}

/* Both handhelds end up running the same two consoles. Each sends its own
 * console's save memory once and loads the peer's into its replica, which is
 * what carries SRAM/RTC across without ever persisting the peer's save locally.
 * After the ready barrier only inputs and diagnostics use Wi-Fi.
 *
 * Ahead of that sits the agreement: identity, then a verdict each. Instanced
 * play needs *both* devices able to run *both* cartridges, and only this side
 * can answer that about this side's library - so the verdict is exchanged and
 * ANDed rather than inferred. A no from either demotes both to network serial,
 * which is a relaunch, not a failure. */
static bool dual_bootstrap_tick(void) {
	if (dual_failed || dual_bootstrapped) return dual_bootstrapped;
	/* Already asked the launcher for the network-serial core; the frontend is
	 * shutting down. Asking again every frame would rewrite the marker and
	 * re-issue SHUTDOWN for as long as it takes to get there. */
	if (dual_demoted) return false;

	/* The link went before the pairing was agreed. A peer that declined sent
	 * "no" and closed at once to relaunch on network serial; starting over
	 * would wait for a paired-core identity its serial core never sends, so
	 * follow it (Pokemblem + Ruby, RG35XXH and Brick, 2026-12-09). Its "no"
	 * survives the disconnect (netlink keeps an unread verdict); and once our
	 * own verdict is out, a peer leaving in that window has declined too.
	 * Reading the verdict here also drops a stale "yes" before the bootstrap
	 * starts over on the new connection. */
	if (!dual_verdict_agreed &&
	    (!NetLink_isConnected() || NetLink_connectionGeneration() != dual_generation)) {
		bool peer_can_pair = true;
		uint32_t peer_reason = NETLINK_LINK_OK;
		bool peer_said = NetLink_takeLinkVerdict(&peer_can_pair, &peer_reason);
		if ((peer_said && !peer_can_pair) || dual_verdict_sent) {
			shim_log("link lost while pairing (peer %s); following the peer to network serial\n",
			         peer_said && !peer_can_pair ? "declined" : "left after the verdicts");
			request_serial_fallback(peer_said && !peer_can_pair ? peer_reason : NETLINK_LINK_NO_PEER_ROM);
			return false;
		}
	}

	if (!NetLink_isConnected()) {
		if (!dual_wait_since.tv_sec) gettimeofday(&dual_wait_since, NULL);
		if (elapsed_ms(&dual_wait_since) > peer_wait_timeout_ms())
			dual_recoverable_fail("Peer unavailable.");
		return false;
	}

	uint32_t generation = NetLink_connectionGeneration();
	if (generation != dual_generation) {
		dual_generation = generation;
		dual_reset_bootstrap();
		shim_log("connection %u requires a fresh instanced bootstrap\n", generation);
	}
	if (!dual_wait_since.tv_sec) gettimeofday(&dual_wait_since, NULL);
	if (elapsed_ms(&dual_wait_since) > peer_wait_timeout_ms()) {
		dual_recoverable_fail("Peer stopped responding during setup.");
		return false;
	}

	if (!dual_identity_sent) {
		if (!rom_hash_ready) {
			dual_fail("Could not identify the local cartridge.");
			return false;
		}
		/* Let the probes settle before proposing - one sample is not a
		 * maximum - but never wait past that: a link that has not answered a
		 * probe in RTT_SETTLE_MS is not one whose measurement we would trust
		 * anyway, and the configured value stands. */
		if (!NetLink_peerFeaturesKnown()) return false;   /* as for shared screen */
		if (!input_delay_pinned) {
			if (!rtt_settled(&dual_wait_since)) return false;
			adopt_measured_delay(rtt_proposed_delay());
		}
		NetLinkSessionIdentity mine;
		memset(&mine, 0, sizeof(mine));
		memcpy(mine.rom_sha256, rom_sha256, sizeof(mine.rom_sha256));
		mine.mode = 2; /* instanced link */
		rb_consider_offer();
		rb_delay_from_link();
		if (rb_offer && !rb_final && rb_peer_reads_offer())
			mine.mode |= RB_MODE_OFFER | (rb_canon ? RB_MODE_CANON : 0) | ((uint32_t)rb_delay << 16);
		mine.input_delay = (uint32_t)input_delay;
		mine.core_identity = core_identity();
		mine.rom_size = dual_local_rom_size;
		/* CRC32 of the same bytes rom_sha256 covers. A zip records this for its
		 * contents, so the peer can reject almost every candidate in a library
		 * without decompressing any of it. It is a filter only - the SHA-256
		 * still decides. */
		mine.rom_crc32 = dual_local_rom_crc32;
		mine.wall_clock_utc = (uint64_t)time(NULL);
		dual_local_wall_clock = mine.wall_clock_utc;
		/* state_size and the save-memory sizes describe the *pair*, and the pair
		 * is not final until linked content is loaded below. They are checked
		 * where they are used: apply_dual_memory compares sizes against the
		 * console it is writing, and the checkpoint length must equal
		 * dual_serialize_size() exactly. */
		if (!NetLink_sendSessionIdentity(&mine)) return false;
		dual_identity_sent = 1;
		shim_log("sent instanced-link identity\n");
	}

	if (!dual_identity_checked) {
		NetLinkSessionIdentity peer;
		if (!NetLink_takeSessionIdentity(&peer)) return false;
		if ((peer.mode & 0xffu) != 2) {
			dual_fail("Peer is not set up for instanced link play.");
			return false;
		}
		adopt_peer_delay(peer.input_delay, "peer");
		rb_agree(peer.mode);
		if (peer.core_identity != core_identity()) {
			request_serial_fallback(NETLINK_LINK_CORE_MISMATCH);
			return false;
		}
		dual_same_rom = !memcmp(peer.rom_sha256, rom_sha256, sizeof(rom_sha256));
		/* The peer's cartridge is found by content: size and CRC32 only
		 * narrow the search, and the SHA-256 decides (locate_peer_rom). */
		if (dual_same_rom) {
			dual_peer_rom_found = 1;
			shim_log("both consoles run the same cartridge\n");
		} else {
			dual_peer_rom_found = locate_peer_rom(peer.rom_sha256, peer.rom_size,
			                                      peer.rom_crc32);
		}
		/* Each cartridge should show its own owner's time of day, and both
		 * devices have to install the same pair for the two replicas to agree.
		 * Console A is the host's, console B the client's, so both sides can
		 * work out the same two numbers from the two identities. */
		{
			const uint64_t host_clock = NetLink_getRole() == NETLINK_ROLE_HOST
			                          ? dual_local_wall_clock : peer.wall_clock_utc;
			const uint64_t client_clock = NetLink_getRole() == NETLINK_ROLE_HOST
			                            ? peer.wall_clock_utc : dual_local_wall_clock;
			if (!core.dual_set_clock_epochs(host_clock, client_clock)) {
				dual_fail("Could not set the linked cartridge clocks.");
				return false;
			}
			shim_log("cartridge clocks set: A=%llu B=%llu (peer is %+lld s from us)\n",
			         (unsigned long long)host_clock,
			         (unsigned long long)client_clock,
			         (long long)((int64_t)peer.wall_clock_utc -
			                     (int64_t)dual_local_wall_clock));
		}
		dual_identity_checked = 1;
		shim_log("peer identity accepted; agreed input delay %d\n", input_delay);
	}

	if (!dual_verdict_sent) {
		if (!NetLink_sendLinkVerdict(dual_peer_rom_found != 0,
		                             dual_peer_rom_found ? NETLINK_LINK_OK
		                                                 : NETLINK_LINK_NO_PEER_ROM))
			return false;
		dual_verdict_sent = 1;
		/* Without the peer's cartridge there is nothing for its verdict to
		 * change: go now, while the link still carries ours. */
		if (!dual_peer_rom_found) {
			request_serial_fallback(NETLINK_LINK_NO_PEER_ROM);
			return false;
		}
	}

	if (!dual_verdict_agreed) {
		bool peer_can_pair = false;
		uint32_t peer_reason = NETLINK_LINK_OK;
		if (!NetLink_takeLinkVerdict(&peer_can_pair, &peer_reason)) return false;
		if (!dual_peer_rom_found || !peer_can_pair) {
			request_serial_fallback(!dual_peer_rom_found ? NETLINK_LINK_NO_PEER_ROM
			                                             : peer_reason);
			return false;
		}
		dual_verdict_agreed = 1;
		shim_log("instanced link agreed by both devices\n");
	}

	/* Different cartridges need the pair rebuilt with one per console. The
	 * same-cartridge case arrives already loaded that way and must not be
	 * disturbed - a reload would discard the frontend's SRAM population for
	 * nothing - so this compares against what is loaded rather than doing it
	 * once. A peer that reconnects having relaunched a different game is the
	 * case that makes the difference. */
	{
		const char* want = dual_same_rom ? "" : dual_peer_rom_path;
		if (!dual_content_built || strcmp(dual_content_rom, want)) {
			if (!dual_rebuild_content(want)) {
				dual_fail("Could not load the linked cartridges together.");
				return false;
			}
			snprintf(dual_content_rom, sizeof(dual_content_rom), "%s", want);
			dual_content_built = 1;
		}
	}

	if (!dual_state_sent) {
		void* state = NULL;
		size_t len = 0;
		if (!capture_dual_memory(dual_local_console, &state, &len)) {
			dual_fail("Could not capture local Gambatte save memory.");
			return false;
		}
		bool sent = NetLink_sendState(NETLINK_STATE_CONSOLE_MEMORY, state, len);
		free(state);
		if (!sent) return false;
		dual_state_sent = 1;
		shim_log("sent console %c save memory to peer (%zu bytes)\n",
		         dual_local_console ? 'B' : 'A', len);
	}

	if (!dual_state_loaded) {
		void* peer_state = NULL;
		size_t peer_len = 0;
		if (!NetLink_takeState(NETLINK_STATE_CONSOLE_MEMORY, &peer_state, &peer_len))
			return false;
		bool loaded = apply_dual_memory(dual_peer_console, peer_state, peer_len);
		free(peer_state);
		if (!loaded) {
			dual_fail("Paired Gambatte could not adopt the peer save memory.");
			return false;
		}
		dual_state_loaded = 1;
		shim_log("console %c save memory adopted\n",
		         dual_peer_console ? 'B' : 'A');
	}

	/* The memory exchange makes both logical consoles equivalent. One paired
	 * checkpoint from the host then removes any residual initialization or RTC
	 * timing difference before the first synchronized input frame. */
	if (NetLink_getRole() == NETLINK_ROLE_HOST && !dual_checkpoint_sent) {
		if (!core.dual_is_checkpoint_safe()) return false;
		dual_state_size = core.dual_serialize_size();
		size_t len = dual_state_size;
		void* state = len ? malloc(len) : NULL;
		/* Zero first: the shared-screen capture does the same, and a buffer the
		 * core does not completely fill would otherwise put this device's heap
		 * into a payload both devices hash. */
		if (state) memset(state, 0, len);
		if (!state || !core.dual_serialize(state, len)) {
			free(state);
			dual_fail("Could not capture paired Gambatte checkpoint.");
			return false;
		}
		bool sent = NetLink_sendState(NETLINK_STATE_PAIRED_CHECKPOINT, state, len);
		/* Adopt our own checkpoint, so the last state-affecting operation is
		 * the identical unserialize on both devices rather than a capture here
		 * and a restore there. Costs one load at bootstrap and removes a whole
		 * class of asymmetry between the two replicas. */
		bool adopted = sent && core.dual_unserialize(state, len);
		free(state);
		if (!sent) return false;
		if (!adopted) {
			dual_fail("Host could not adopt its own paired checkpoint.");
			return false;
		}
		dual_checkpoint_sent = dual_checkpoint_loaded = 1;
		shim_log("sent authoritative paired checkpoint (%zu bytes) and adopted it\n", len);
	}
	if (NetLink_getRole() == NETLINK_ROLE_CLIENT && !dual_checkpoint_loaded) {
		void* state = NULL;
		size_t len = 0;
		if (!NetLink_takeState(NETLINK_STATE_PAIRED_CHECKPOINT, &state, &len))
			return false;
		/* Same point in the exchange as the host's, so both devices have called
		 * the mutating size query exactly once by the time play starts. */
		dual_state_size = core.dual_serialize_size();
		bool loaded = core.dual_is_checkpoint_safe() &&
		              len == dual_state_size &&
		              core.dual_unserialize(state, len);
		free(state);
		if (!loaded) {
			dual_fail("Could not adopt host paired Gambatte checkpoint.");
			return false;
		}
		dual_checkpoint_loaded = 1;
		shim_log("adopted authoritative paired checkpoint\n");
	}
	if (!dual_checkpoint_loaded) return false;

	if (!dual_ready_sent) {
		NetLink_resetTimeline();
		if (!NetLink_ackResync(DUAL_READY_EPOCH, true)) return false;
		dual_ready_sent = 1;
		shim_log("paired checkpoint ready; waiting at input barrier\n");
		return false;
	}

	uint32_t ready_epoch = 0;
	bool peer_loaded = false;
	if (!NetLink_takeResyncAck(&ready_epoch, &peer_loaded)) return false;
	if (ready_epoch != DUAL_READY_EPOCH || !peer_loaded) {
		dual_fail("Peer rejected the instanced-link bootstrap.");
		return false;
	}
	memset(local_inputs, 0, sizeof(local_inputs));
	dual_frame = 0;
	last_scheduled = 0;
	input_scheduled = 0;
	dual_bootstrapped = 1;
	dual_wait_since.tv_sec = dual_wait_since.tv_usec = 0;
	recovery_failed = 0;
	recovery_error[0] = '\0';
	if (rb_agreed && rb_dual) {
		timeline_start_frame = 0;
		rb_reset_timeline(0);
	}
	shim_log("instanced paired core ready; cable is local and Wi-Fi is input-only\n");
	return true;
}

static uint32_t timeval_delta_us(const struct timeval* from, const struct timeval* to) {
	long sec = to->tv_sec - from->tv_sec;
	long usec = to->tv_usec - from->tv_usec;
	long long total = (long long)sec * 1000000LL + usec;
	if (total <= 0) return 0;
	return total > UINT32_MAX ? UINT32_MAX : (uint32_t)total;
}

/* One paired core call advances both consoles and the cable between them. */
static bool run_dual_frame(void) {
	struct timeval started, finished;
	gettimeofday(&started, NULL);
	NetLink_setCoreRunning(true);
	core.run();
	NetLink_setCoreRunning(false);
	gettimeofday(&finished, NULL);
	uint32_t elapsed = timeval_delta_us(&started, &finished);
	dual_pair_run_us += elapsed;
	if (elapsed > dual_pair_run_max_us) dual_pair_run_max_us = elapsed;
	return true;
}

static void dual_report_pacing(void) {
	if (!stat_since.tv_sec) { gettimeofday(&stat_since, NULL); return; }
	if (!dual_frame || dual_frame % PACING_INTERVAL) return;
	struct timeval now;
	gettimeofday(&now, NULL);
	long ms = (now.tv_sec - stat_since.tv_sec) * 1000L
	        + (now.tv_usec - stat_since.tv_usec) / 1000L;
	if (ms <= 0) return;
	unsigned fps10 = (unsigned)((stat_frames * 10000UL) / (unsigned long)ms);
	unsigned total = stat_frames + stat_stalls;
	unsigned stall_pct = total ? (unsigned)((stat_stalls * 100UL) / total) : 0;
	shim_log("instanced pacing: %u paired frames in %ldms (%u.%u fps), "
	         "input stalls %u (%u%%), longest %u, waits %u, pauses %u, delay %d\n",
	         stat_frames, ms, fps10 / 10, fps10 % 10, stat_stalls,
	         stall_pct, stat_stall_max, stat_waits, stat_pauses,
	         rb_active ? rb_delay_agreed : input_delay);
	if (rb_active) rb_report();
	if (stat_frames) {
		shim_log("instanced core time: paired call avg %lluus max %uus "
		         "(both consoles and the local cable)\n",
		         (unsigned long long)(dual_pair_run_us / stat_frames), dual_pair_run_max_us);
	}
	stat_frames = stat_stalls = stat_stall_max = stat_waits = stat_pauses = 0;
	dual_pair_run_us = 0;
	dual_pair_run_max_us = 0;
	stat_since = now;
	if (delay_adapts() && !input_delay_pinned && NetLink_getRole() == NETLINK_ROLE_HOST &&
	    dual_bootstrapped && !dual_switch_state && !rb_active)
		propose_delay_switch(dual_frame);
}

/* Agree and apply a delay switch (internet). `frame` is the frame about to
 * run - dual_frame or netplay_frame. True when it must wait: the host has
 * reached the switch frame without the guest's answer, and running on could
 * leave the two on different delays. */
/* A wait at an agreed frame (a delay switch's answers or verdict, the
 * inputs before leaving rollback) is bounded like any input stall: a peer
 * gone for good brings the Wait / Solo / Exit overlay, not a frozen frame
 * (paired play has no other peer-gone check). */
typedef struct { struct timeval since, last; } AgreedWait;
static AgreedWait switch_wait, leave_wait;
static void agreed_wait_done(AgreedWait* w) { memset(w, 0, sizeof(*w)); }
static bool agreed_wait_expired(AgreedWait* w) {
	/* Only a continuous wait counts: a peer's menu in between (peer_pause_tick
	 * runs first and returns) starts it again. */
	if (w->since.tv_sec && elapsed_ms(&w->last) > 1000) agreed_wait_done(w);
	if (!w->since.tv_sec) gettimeofday(&w->since, NULL);
	gettimeofday(&w->last, NULL);
	if (elapsed_ms(&w->since) <= peer_wait_timeout_ms()) return false;
	agreed_wait_done(w);
	const char* why = NetLink_isConnected() ? "Peer stopped answering." : "Peer disconnected.";
	shim_log("waited %ld ms at an agreed frame: %s\n", peer_wait_timeout_ms(), why);
	if (dual_link_mode) dual_recoverable_fail(why);
	else recovery_fail(why);
	return true;
}

static bool delay_switch_tick(uint32_t frame) {
	/* Sessions that do not adapt switch only to leave paired rollback. */
	if (!delay_adapts() && !(rb_agreed && rb_dual)) return false;
	uint32_t f, d;
	bool ok;
	if (NetLink_getRole() == NETLINK_ROLE_CLIENT && NetLink_takeDelaySwitch(&f, &d)) {
		bool leave = (d & DUAL_SWITCH_LEAVE) != 0;
		bool verdict = (d & NETLINK_SWITCH_VERDICT) != 0;
		d &= 0xffu;
		/* Only a frame we have not reached yet can be switched at by both. */
		bool accept = !dual_switch_state && (int32_t)(f - frame) > 0 && d >= 1 && d <= 20 &&
		              (!leave || (rb_active && rb_dual));
		NetLink_sendDelaySwitchAck(f, accept);
		if (accept) {
			dual_switch_state = verdict ? 3 : 2;
			dual_switch_frame = f;
			dual_switch_delay = (int)d;
			dual_switch_leave = leave;
		}
		shim_log("%s input delay %u from frame %u (at frame %u)%s\n",
		         accept ? "accepted" : "refused, too late:", d, f, frame,
		         leave ? ", leaving rollback" : "");
	}
	bool go;
	if (NetLink_getRole() == NETLINK_ROLE_CLIENT && NetLink_takeDelayVerdict(&f, &go) &&
	    dual_switch_state == 3 && f == dual_switch_frame) {
		dual_switch_state = go ? 2 : 0;
		if (go) shim_log("host confirmed input delay %d from frame %u\n", dual_switch_delay, f);
		else shim_log("host called off the switch at frame %u (another device was past it); delay stays %d\n",
		              f, input_delay);
	}
	if (NetLink_getRole() == NETLINK_ROLE_HOST && dual_switch_state == 1 &&
	    NetLink_allDelaySwitchAcked(dual_switch_frame, &ok)) {
		dual_switch_state = ok ? 2 : 0;
		if (dual_switch_verdict) NetLink_sendDelayVerdict(dual_switch_frame, ok);
		if (!ok) {
			shim_log("a guest was past frame %u; delay stays %d\n", dual_switch_frame, input_delay);
			gettimeofday(&delay_changed_at, NULL);
			if (dual_switch_leave) { dual_switch_leave = 0; rb_leave_requested = 0; }
		}
	}
	if ((dual_switch_state == 1 || dual_switch_state == 3) && (int32_t)(frame - dual_switch_frame) >= 0) {
		if (agreed_wait_expired(&switch_wait)) dual_switch_state = 0;
		return true;
	}
	agreed_wait_done(&switch_wait);
	/* A leave is carried out by rollback itself (rb_leave_at). */
	if (dual_switch_state == 2 && frame == dual_switch_frame && !dual_switch_leave) {
		int old = input_delay;
		if (dual_switch_delay > old) {
			dual_gap_lo = dual_switch_frame + (uint32_t)old;
			dual_gap_hi = dual_switch_frame + (uint32_t)dual_switch_delay - 1;
		}
		input_delay = dual_switch_delay;
		dual_switch_state = 0;
		gettimeofday(&delay_changed_at, NULL);
		shim_log("input delay %d -> %d at frame %u\n", old, input_delay, frame);
	}
	return false;
}

/* Hash both consoles plus the link coordinator at fixed frames and compare with
 * the peer's hash of the same frame.
 *
 * Symmetric and identically timed on both devices: each hashes at the same
 * dual_frame and the comparison happens separately, whenever the peer's value
 * turns up, so a hash arriving a frame late is not itself a source of
 * divergence. Frame-keyed rings make ordering irrelevant.
 *
 * The paired checkpoint deliberately excludes presentation, diagnostics and
 * cached input, which is what lets two devices showing different consoles hash
 * the same bytes.
 *
 * Returns true if the session has been failed. */
static bool dual_check_agreement(void) {
	if (!core.dual_serialize_size || !core.dual_serialize) return false;

	if (dual_frame % HASH_INTERVAL == 0) {
		/* Not a skippable condition. A device that skipped a round would be
		 * comparing states reached by different routes from then on, and a
		 * failure there would say nothing about the emulation. The bus is idle
		 * at a frame boundary
		 * by construction - both consoles have finished and their service loops
		 * drained before core.run() returns - so this should not fire; if it
		 * does, the assumption is wrong and saying so beats poisoning the run. */
		if (!core.dual_is_checkpoint_safe()) {
			dual_hash_skips++;
			shim_log("paired state not capturable at frame %u; the serial bus was "
			         "not idle at a frame boundary\n", dual_frame);
			dual_recoverable_fail("Could not verify the linked consoles.");
			return true;
		}
		/* Asked every time, not once at bootstrap: a core's state can grow
		 * mid-session (mGBA's does once the game first writes its save), and
		 * serializing into the old size then fails. Both replicas hold the
		 * same state, so they agree on the size too. */
		size_t now = core.dual_serialize_size();
		if (now) dual_state_size = now;
		if (dual_state_size && dual_state_size != dual_hash_buf_len) {
			free(dual_hash_buf);
			dual_hash_buf = malloc(dual_state_size);
			dual_hash_buf_len = dual_hash_buf ? dual_state_size : 0;
		}
		/* A session that agreed rollback keeps comparing game memory after
		 * leaving it, as shared screen does (check_by_memory). */
		if (rb_agreed && rb_dual) {
			uint32_t mine = rb_mem_hash();
			unsigned slot = (dual_frame / HASH_INTERVAL) % HASH_HISTORY;
			own_hashes[slot] = (StateHash){ dual_frame, mine, 1 };
			NetLink_sendHash(dual_frame, mine);
		} else if (dual_hash_buf) {
			memset(dual_hash_buf, 0, dual_hash_buf_len);
			if (!core.dual_serialize(dual_hash_buf, dual_hash_buf_len)) {
				static bool reported;
				if (!reported)
					shim_log("paired state could not be serialized at frame %u (%zu bytes); "
					         "this check is skipped\n", dual_frame, dual_hash_buf_len);
				reported = true;
			} else {
				uint32_t mine = hash_bytes(dual_hash_buf, dual_hash_buf_len);
				unsigned slot = (dual_frame / HASH_INTERVAL) % HASH_HISTORY;
				own_hashes[slot] = (StateHash){ dual_frame, mine, 1 };
				NetLink_sendHash(dual_frame, mine);
				if (!dual_frame)
					shim_log("paired state at frame 0: %08x (%zu bytes)\n",
					         mine, dual_hash_buf_len);
			}
		}
	}

	return dual_compare_hashes();
}

/* The comparison half, also what paired rollback calls: each peer hash against
 * ours for the same frame, whichever arrived first. True if the session has
 * been failed. */
static bool dual_compare_hashes(void) {
	uint32_t f, h;
	while (NetLink_takeHash(&f, &h)) {
		unsigned p = (f / HASH_INTERVAL) % HASH_HISTORY;
		/* The host sends each hash up to 8 times (UDP redundancy). A frame
		 * already compared stays marked in own_hashes (valid == 2), so its
		 * repeats are dropped here rather than compared and acked again: the
		 * host keeps one ack per guest, and a late repeat for an older frame
		 * used to overwrite the ack for the checkpoint it was waiting on. */
		if (own_hashes[p].valid == 2 && own_hashes[p].frame == f) continue;
		pending_peer_hashes[p] = (StateHash){ f, h, 1 };
	}

	for (unsigned p = 0; p < HASH_HISTORY; p++) {
		if (!pending_peer_hashes[p].valid) continue;
		f = pending_peer_hashes[p].frame;
		h = pending_peer_hashes[p].hash;
		unsigned sl = (f / HASH_INTERVAL) % HASH_HISTORY;
		if (!own_hashes[sl].valid || own_hashes[sl].frame != f) continue;
		pending_peer_hashes[p].valid = 0;
		if (own_hashes[sl].valid == 2) continue;
		own_hashes[sl].valid = 2;
		if (own_hashes[sl].hash == h) {
			shim_log("paired consoles agree at frame %u (%08x)\n", f, h);
			continue;
		}
		/* Nothing can be salvaged: an in-process cable has no resync, and both
		 * replicas have been feeding their players a different game since some
		 * frame before this one. Say so and offer the usual choices. */
		shim_log("PAIRED DESYNC at frame %u (ours %08x, peer %08x) after %u skipped checks\n",
		         f, own_hashes[sl].hash, h, dual_hash_skips);
		dual_recoverable_fail("Consoles have diverged. Link play stopped.");
		return true;
	}
	return false;
}

/* Returns true when this frontend frame was fully handled (including waits). */
static bool dual_link_tick(void) {
	NetLink_markFrame();
	/* Continue solo keeps the paired core - it is the only thing that can run
	 * this content - and simply stops taking the peer's console anywhere. The
	 * abandoned console holds neutral input; it is still emulated, so the link
	 * cable stays electrically sane and the local save keeps working. */
	if (solo_mode) {
		dual_primary_buttons = fe_input_state
			? (uint16_t)fe_input_state(0, RETRO_DEVICE_JOYPAD, 0, RETRO_DEVICE_ID_JOYPAD_MASK)
			: 0;
		dual_shadow_buttons = 0;
		run_dual_frame();
		dual_frame++;
		return true;
	}
	/* A new connection replaces the one this pairing was built on: re-pair from
	 * the host's consoles now. The bootstrap's own generation check sits behind
	 * dual_bootstrapped and recovery_failed, so on its own a paired game that
	 * lost its link waited out the old connection's inputs for 30 s, then held
	 * the failure overlay over a link that was already back (Tetris on Gambatte
	 * Dual through the TURN relay, 2026-11-19). Shared-screen sessions resync
	 * on a new connection the same way (netplay_handshake). */
	if (!dual_failed && (dual_bootstrapped || recovery_failed) && NetLink_isConnected() &&
	    NetLink_connectionGeneration() != dual_generation) {
		shim_log("connection %u replaces %u: re-pairing both consoles from the host's\n",
		         NetLink_connectionGeneration(), dual_generation);
		dual_reset_bootstrap();
		recovery_failed = 0;
		recovery_error[0] = '\0';
		input_stall_since.tv_sec = input_stall_since.tv_usec = 0;
		stall_run = 0;
	}
	/* dual_failed is terminal - the two builds or the two cartridges cannot be
	 * paired at all. recovery_failed is the recoverable kind and shares the
	 * shared-screen overlay, so a dropped link offers Wait / Solo / Exit. */
	if (dual_failed) {
		if (fe_input_poll) fe_input_poll();
		present_paused_frame(dual_frame, dual_error);
		present_paused_audio();
		return true;
	}
	if (recovery_failed) {
		if (fe_input_poll) fe_input_poll();
		failure_input_tick();
		char failure_message[224];
		failure_overlay_message(failure_message, sizeof(failure_message));
		present_paused_frame(dual_frame, failure_message);
		present_paused_audio();
		return true;
	}
	if (peer_pause_tick(dual_frame)) return true;
	if (!dual_bootstrap_tick()) {
		if (fe_input_poll) fe_input_poll();
		const char* invited = NetLink_isConnected() ? NULL : invite_wait_message();
		present_paused_frame(dual_frame,
		                     exit_requested ? "Switching to link cable..."
		                     : dual_failed ? dual_error
		                     : invited ? invited
		                     : dual_verdict_agreed ? "Synchronizing linked consoles..."
		                     : "Starting instanced link...");
		present_paused_audio();
		return true;
	}
	if (rb_active && rb_dual) {
		/* A guest's request to leave reaches the host as shared screen's does. */
		uint32_t req;
		if (NetLink_getRole() == NETLINK_ROLE_HOST && NetLink_takeResyncRequest(&req) &&
		    (req & RB_RESYNC_LEAVE))
			rb_propose_leave();
		if (delay_switch_tick(dual_frame)) {
			if (fe_input_poll) fe_input_poll();
			present_paused_frame(stall_run, NULL);
			present_paused_audio();
			stat_stalls++;
			return true;
		}
		rb_frame();
		return true;
	}
	if (delay_switch_tick(dual_frame)) {
		if (fe_input_poll) fe_input_poll();
		present_paused_frame(stall_run, NULL);
		present_paused_audio();
		stat_stalls++;
		return true;
	}

	uint32_t target = dual_frame + (uint32_t)input_delay;
	if (!input_scheduled || target > last_scheduled) {
		/* uint16_t first: the callback returns int16_t, and a set bit 15 (R3)
		 * would otherwise sign-extend across the reset flag below and reset a
		 * console on both replicas. */
		uint32_t local = fe_input_state
			? (uint16_t)fe_input_state(0, RETRO_DEVICE_JOYPAD, 0, RETRO_DEVICE_ID_JOYPAD_MASK)
			: 0;
		if (dual_reset_pending) local |= DUAL_INPUT_RESET;
		local_inputs[target % 256] = local;
		if (!NetLink_sendInput(target, local)) {
			/* The transport closed the connection. Do not consume the queued
			 * reset: the next generation re-bootstraps and can still carry it. */
			dual_recoverable_fail("Lost contact with the other player.");
			return true;
		}
		last_scheduled = target;
		input_scheduled = 1;
		dual_reset_pending = 0;
	}
	/* Frames left without inputs by a delay rise play neutral on both. */
	bool gap = dual_frame >= dual_gap_lo && dual_frame <= dual_gap_hi;
	uint32_t mine = (dual_frame < (uint32_t)input_delay || gap) ? 0 : local_inputs[dual_frame % 256];
	uint32_t theirs = 0;
	if (!gap && dual_frame >= (uint32_t)input_delay &&
	    !NetLink_getRemoteInput(dual_frame, &theirs)) {
		if (fe_input_poll) fe_input_poll();
		if (!input_stall_since.tv_sec) {
			gettimeofday(&input_stall_since, NULL);
			dual_input_requested_frame = dual_frame - 1;
		}
		/* If every redundant copy was lost, ask for one retransmit instead of
		 * waiting the frame out to the 30 s failure: on a LAN at once, over
		 * the internet once it is ~4 frames late, as the shared-screen path. */
		if (dual_input_requested_frame != dual_frame &&
		    elapsed_ms(&input_stall_since) >= (NetLink_isInternet() ? INPUT_REQUEST_LATE_MS : 0)) {
			NetLink_requestInput(dual_frame);
			dual_input_requested_frame = dual_frame;
		}
		if (elapsed_ms(&input_stall_since) > peer_wait_timeout_ms()) {
			dual_recoverable_fail(NetLink_isConnected()
			                      ? "Peer stopped sending input."
			                      : "Peer disconnected.");
			return true;
		}
		bool explain = note_input_stall();
		present_paused_frame(stall_run, explain ? "Waiting for other player's input..." : NULL);
		present_paused_audio();
		return true;
	}
	input_stall_since.tv_sec = input_stall_since.tv_usec = 0;
	stall_run = 0;
	if (mine & DUAL_INPUT_RESET) {
		if (!core.dual_reset_console(dual_local_console)) {
			dual_fail("Could not reset the local logical console.");
			return true;
		}
		shim_log("applied synchronized reset to console %c at frame %u\n",
		         dual_local_console ? 'B' : 'A', dual_frame);
	}
	if (theirs & DUAL_INPUT_RESET) {
		if (!core.dual_reset_console(dual_peer_console)) {
			dual_fail("Could not mirror the peer logical-console reset.");
			return true;
		}
		shim_log("applied synchronized peer reset to console %c at frame %u\n",
		         dual_peer_console ? 'B' : 'A', dual_frame);
	}
	/* Sixteen buttons: inputs scheduled under rollback carry its lead count in
	 * bits 16-23 until those frames have passed. */
	dual_primary_buttons = mine & 0xffffu;
	dual_shadow_buttons = theirs & 0xffffu;
	/* Before the advance, so dual_frame names the state being hashed and the
	 * first check covers frame 0 - which is exactly the assertion that the
	 * bootstrap checkpoint left both devices holding the same two consoles. */
	if (dual_check_agreement()) return true;
	if (!run_dual_frame()) return true;
	dual_frame++;
	stat_frames++;
	session_frames++;
	dual_report_pacing();
	return true;
}
