
/* Every TCP generation is a new synchronization barrier. This covers both a
 * guest relaunch (the live host donates its current state) and a host relaunch
 * (the new host first loads its last peer-confirmed checkpoint). */
/* Host-decided options: see host_decided_options. Once its game is loaded the
 * host publishes the values its core runs - netlink sends them first thing on
 * every connection - and both sides then hold them for the whole session: the
 * host forces its own, the guest the host's, so a change in either frontend's
 * menu reaches neither core until the session is over. Changing one mid-game
 * would part the two devices for good (see guest_options_before_load). A guest
 * waits for them before loading its own game. */
static int host_options_published;
static char armgba_mismatch[128];
/* Set when the session's GBA engine is gpSP's link and gpSP cannot link this
 * game (gpsp_engine_gate): the game shows why instead of playing. */
static char engine_refusal[200];

static const char* current_option_value(const char* key) {
	const char* v = find_option_override(key);
	if (v) return v;
	char kb[128];
	struct retro_variable var = { option_key_to_core(key, kb, sizeof(kb)), NULL };
	if (fe_environment && fe_environment(RETRO_ENVIRONMENT_GET_VARIABLE, &var)) return var.value;
	return NULL;
}

static void host_options_publish(void) {
	if (NetLink_getRole() != NETLINK_ROLE_HOST || host_options_published) return;
	char text[NETLINK_MAX_PACKET + 1];
	size_t n = 0;
	int count = 0;
	text[0] = '\0';
	for (size_t i = 0; i < sizeof(host_decided_options) / sizeof(host_decided_options[0]); i++) {
		/* A key this core does not have comes back unset. */
		const char* key = host_decided_options[i];
		const char* v = current_option_value(key);
		if (!v || !v[0]) continue;
		int w = snprintf(text + n, sizeof(text) - n, "%s=%s\n", key, v);
		if (w < 0 || (size_t)w >= sizeof(text) - n) {
			text[n] = '\0';
			shim_log("WARNING: host options do not fit one packet; sent the first %d\n", count);
			break;
		}
		char value[64];
		snprintf(value, sizeof(value), "%s", v);   /* v may point into the table */
		set_option_override(key, value);
		n += (size_t)w;
		count++;
	}
	if (!NetLink_setSessionOptions(text, n)) return;
	host_options_published = 1;
	shim_log("publishing %d host-decided core options, held for the session\n", count);
}

/* How many values it changed, or -1 if nothing has arrived. */
static int guest_options_service(void) {
	if (NetLink_getRole() != NETLINK_ROLE_CLIENT) return -1;
	char text[NETLINK_MAX_PACKET + 1];
	if (!NetLink_takeSessionOptions(text, sizeof(text))) return -1;
	int applied = 0, changed = 0;
	char* save = NULL;
	for (char* line = strtok_r(text, "\n", &save); line; line = strtok_r(NULL, "\n", &save)) {
		char* eq = strchr(line, '=');
		if (!eq) continue;
		*eq = '\0';
		const char* key = line;
		const char* value = eq + 1;
		/* Only what this build agrees is host-decided: the host does not get to
		 * set anything else on this device, a firmware option least of all. */
		if (!option_is_host_decided(key)) {
			shim_log("ignoring host option %s: not host-decided in this build\n", key);
			continue;
		}
		/* Reopened on the Link Cable because another player's game cannot
		 * use the adapter (gba_cart_tick): the host's "wireless" would put
		 * this device back where it cannot link. */
		if (!strcmp(key, "armgba_link_port") && !strcmp(value, "wireless") && gba_cable_forced()) {
			shim_log("keeping armgba_link_port=cable over the host's wireless: reopened on the cable\n");
			continue;
		}
		/* Before the game loads a frontend may not have answered for the core
		 * yet (RetroArch has not), so "ours" can be unknown. */
		const char* ours = current_option_value(key);
		if (!ours) {
			shim_log("host decides %s=%s\n", key, value);
			changed++;
		} else if (strcmp(ours, value)) {
			shim_log("host decides %s=%s (ours was %s)\n", key, value, ours);
			changed++;
		}
		if (set_option_override(key, value)) applied++;
		else shim_log("WARNING: no room for host option %s - session may desync\n", key);
		/* Link Mode also picked this side's path when the core loaded, which
		 * the host's value cannot change now. Joining agrees it, so this only
		 * catches a session armed without that (or edited since). */
		if (armgba_session && !strcmp(key, "armgba_link_mode") &&
		    (!strcmp(value, "together") ? 1 : 0) != netplay_mode && !armgba_mismatch[0]) {
			snprintf(armgba_mismatch, sizeof(armgba_mismatch),
			         "Link Mode differs: host %s, this device %s. Exit and join again.",
			         value, netplay_mode ? "together" : "separate");
			shim_log("ARMGBA LINK MODE MISMATCH: host runs %s, this device %s - refusing to play\n",
			         value, netplay_mode ? "together" : "separate");
		}
	}
	shim_log("running the host's %d core options, %d changed or not known before\n", applied, changed);
	return changed;
}

/* The host's options have to be in place before the core loads the game. A
 * change once it is running cannot be fully undone by any state: fceumm keeps
 * sound bookkeeping outside its savestate, and River City Ransom between a
 * NextUI host and a spruce guest desynced at every check whether the guest took
 * the host's sound quality on an extra frame before the host's state or on the
 * first frame after it - and passed cleanly once both started with the same
 * values. So a guest waits here, bounded: a host whose game is not running yet
 * sends them on connection later, and they are applied then with a resync
 * (request_options_resync), which is the best that case allows. */
#define HOST_OPTIONS_WAIT_MS 10000
static void guest_options_before_load(void) {
	struct timeval since;
	gettimeofday(&since, NULL);
	bool got_opts = false;
	while (elapsed_ms(&since) < HOST_OPTIONS_WAIT_MS) {
		if (!got_opts && guest_options_service() >= 0) got_opts = true;
		if (got_opts && NetLink_idAssigned()) {
			if (netplay_mode) profile_local_view();
			shim_log("loading the game with the host's core options (%ldms wait)\n",
			         elapsed_ms(&since));
			return;
		}
		usleep(20 * 1000);
	}
	shim_log("host's core options not here after %dms; loading with ours until they arrive\n",
	         HOST_OPTIONS_WAIT_MS);
}

/* Fast forward cannot make a session faster - every frame waits for the other
 * device's input - but a frontend fast-forwarding calls retro_run as fast as it
 * can. In shared-screen play each extra call is a stall, enough of them in a
 * row put up "Waiting for other player", and in link-cable play, where each
 * device keeps its own clock, it runs this console ahead of its partner. So a
 * session caps the call rate a little above the core's own frame rate: normal
 * pacing never reaches the cap, and a short burst after a slow frame passes.
 * Rewind needs nothing here: no frontend can capture a state while
 * retro_serialize_size reports 0. */
static void pace_session_frames(void) {
	static uint64_t deadline_us;
	static int told;
	struct timespec ts;
	clock_gettime(CLOCK_MONOTONIC, &ts);
	uint64_t now = (uint64_t)ts.tv_sec * 1000000u + (uint64_t)ts.tv_nsec / 1000u;
	double fps = av_fps > 1.0 ? av_fps : 60.0;
	uint64_t interval = (uint64_t)(1e6 / (fps * 1.10));
	uint64_t earliest = now - 3 * interval;
	deadline_us += interval;
	if (deadline_us < earliest) deadline_us = earliest;
	if (deadline_us <= now) return;
	if (!told) {
		shim_log("frontend is running frames faster than the game: held to %.1f fps "
		         "for the session (fast forward)\n", fps * 1.10);
		told = 1;
	}
	usleep((useconds_t)(deadline_us - now));
}

/* Rollback was agreed before this connection came: a spectator joining a
 * rollback game ends rollback for good (a spectator follows confirmed
 * inputs, which rollback's input words and predictions are not). */
static int rb_before_connection;

static void netplay_handshake(void) {
	if (!roster_ready() || !rom_hash_ready) return;
	uint32_t generation = NetLink_connectionGeneration();
	if (generation != connection_generation) {
		connection_generation = generation;
		rb_before_connection = rb_agreed && !rb_final;
		connection_identity_sent = connection_identity_checked = 0;
		roster_begin_connection();
		delay_held = roster_is_host() && netplay_ever_synced &&
		             NetLink_activeMaskBefore(generation) != 0;
		if (delay_held)
			shim_log("a device joins a game in play: input delay stays %d\n", input_delay);
		connection_sync_pending = 1;
		netplay_synced = 0;
		recovery_failed = 0;
		recovery_error[0] = '\0';
		recovery_kind = NETLINK_RECOVERY_SYNC;
		recovery_promote_checkpoint = 0;
		host_reset_pending = 0;
		recovery_clock_start();
		recovery_phase = NetLink_getRole() == NETLINK_ROLE_CLIENT
		               ? RECOVERY_CLIENT_WAIT_BEGIN : RECOVERY_IDLE;
		NetLink_resetSync();
		shim_log("connection %u requires an authoritative sync (%u players)\n",
		         generation, roster.players);
	}
	/* A failed barrier stays failed until the next connection; retrying it
	 * every frame only repeats the same failure. */
	if (recovery_failed) return;

	bool is_host = roster_is_host();
	/* For 3-4 players, host checks all guests' identities first so it can
	 * adopt the worst-case input_delay and broadcast the final agreed delay
	 * to every guest. For 2 players, both sides send immediately (unchanged). */
	bool host_waits_identities = is_host && roster.players > 2;

	if (!connection_identity_sent && (!host_waits_identities || connection_identity_checked)) {
		if (!NetLink_peerFeaturesKnown()) return;
		if (!input_delay_pinned && !host_waits_identities && !delay_held) {
			if (!rtt_settled(&recovery_started)) return;
			input_delay = input_delay_floor;
			delay_changed_at.tv_sec = delay_changed_at.tv_usec = 0;
			adopt_measured_delay(rtt_proposed_delay());
		}
		NetLinkSessionIdentity mine;
		memset(&mine, 0, sizeof(mine));
		memcpy(mine.rom_sha256, rom_sha256, 32);
		mine.mode = 1;
		if (roster_allows(2)) {
			rb_consider_offer();
			rb_delay_from_link();
			if (rb_offer && !rb_final && rb_peer_reads_offer())
				mine.mode |= RB_MODE_OFFER | RB_MODE_REENTER | (rb_canon ? RB_MODE_CANON : 0) |
				             ((uint32_t)rb_delay << 16);
		}
		if (delay_held) mine.mode |= MODE_DELAY_HELD;
		mine.input_delay = (uint32_t)input_delay;
		mine.core_identity = core_identity();
		mine.state_size = (uint32_t)core.serialize_size();
		mine.wall_clock_utc = (uint64_t)time(NULL);
		if (!persistent_memory_sizes(&mine.sram_size, &mine.rtc_size)) {
			recovery_fail("Could not inspect local save memory. Exit the game.");
			return;
		}
		if (!is_host) {
			offer_state_basis();
			if (want_priming_frame()) return;
			note_priming_done();
		}
		connection_identity_sent = NetLink_sendSessionIdentity(&mine);
	}

	if (!connection_identity_checked) {
		if (host_waits_identities && !input_delay_pinned && !roster.identities && !delay_held) {
			if (!NetLink_peerFeaturesKnown() || !rtt_settled(&recovery_started)) return;
			input_delay = input_delay_floor;
			delay_changed_at.tv_sec = delay_changed_at.tv_usec = 0;
			adopt_measured_delay(rtt_proposed_delay());
		}
		uint16_t from_id = 0;
		NetLinkSessionIdentity peer;
		while (NetLink_takeSessionIdentityFrom(&from_id, &peer)) {
			if (!identity_matches(&peer)) {
				/* A spectator, or past two players any guest, with another
				 * game or core is refused alone; the others play on. */
				if (is_host && (from_id >= roster.players || roster.players > 2)) {
					shim_log("device %u has another game or core: refused\n", from_id + 1);
					NetLink_refusePeer(from_id, "another game or core");
					continue;
				}
				recovery_fail("Peer game or core is incompatible. Exit the game.");
				return;
			}
			roster_note_identity(from_id);
		}
		if (!roster_identities_complete()) return;
		connection_identity_checked = 1;
		recovery_clock_start();
		analog_on = NetLink_featureAgreed(NPF_ANALOG);
		shim_log("analog sticks %s\n", analog_on
		         ? "synced with the inputs"
		         : "neutral (the peer's build does not carry them)");
		shim_log("ROM and core identity match peer(s); agreed input delay %d\n",
		         input_delay);
		/* A device that only watches says so for a moment: its buttons do
		 * nothing in this game. */
		if (NetLink_isSpectating()) {
			snprintf(startup_notice, sizeof(startup_notice), "Watching: this game takes %u players",
			         NetLink_seats());
			startup_notice_started.tv_sec = startup_notice_started.tv_usec = 0;
			shim_log("this device watches (%s)\n", startup_notice);
		}
		/* If host waited for all guests' identities, send host's agreed
		 * identity now before proceeding to state sync. */
		if (host_waits_identities && !connection_identity_sent) {
			NetLinkSessionIdentity mine;
			memset(&mine, 0, sizeof(mine));
			memcpy(mine.rom_sha256, rom_sha256, 32);
			mine.mode = 1 | (delay_held ? MODE_DELAY_HELD : 0);
			mine.input_delay = (uint32_t)input_delay;
			mine.core_identity = core_identity();
			mine.state_size = (uint32_t)core.serialize_size();
			mine.wall_clock_utc = (uint64_t)time(NULL);
			if (!persistent_memory_sizes(&mine.sram_size, &mine.rtc_size)) {
				recovery_fail("Could not inspect local save memory. Exit the game.");
				return;
			}
			connection_identity_sent = NetLink_sendSessionIdentity(&mine);
			if (!connection_identity_sent) return;
		}
	}

	if (!connection_sync_pending || NetLink_getRole() != NETLINK_ROLE_HOST ||
	    recovery_phase != RECOVERY_IDLE) return;

	size_t sz = 0;
	void* buf = NULL;
	uint32_t source_frame = 0;
	bool restored = false;
	if (!netplay_ever_synced)
		restored = load_checkpoint(&buf, &sz, &source_frame);
	if (!restored) {
		if (!capture_authoritative_state(&buf, &sz, NULL)) {
			if (want_priming_frame()) return;
			recovery_fail("Host could not capture synchronization state.");
			return;
		}
		note_priming_done();
		source_frame = netplay_ever_synced ? netplay_frame : 0;
	}
	if (restored && !apply_authoritative_state(buf, sz)) {
		/* The checkpoint only resumes a relaunched host where it left off.
		 * One this core cannot load must not cost the session: drop it and
		 * synchronize from the state the host is actually running. */
		free(buf);
		buf = NULL;
		restored = false;
		checkpoint_writer_flush();
		unlink(checkpoint_path);
		shim_log("discarded unusable host checkpoint; syncing live state\n");
		if (!capture_authoritative_state(&buf, &sz, NULL)) {
			if (want_priming_frame()) return;
			recovery_fail("Host could not capture synchronization state.");
			return;
		}
		source_frame = netplay_ever_synced ? netplay_frame : 0;
	}
	if (!restored && !apply_authoritative_state(buf, sz)) {
		free(buf);
		recovery_fail("Host could not adopt synchronization state.");
		return;
	}

	recovery_epoch++;
	if (!recovery_epoch) recovery_epoch++;
	recovery_resume_frame = (restored || netplay_ever_synced)
	                      ? source_frame + RECOVERY_FRAME_JUMP : 0;
	recovery_kind = NETLINK_RECOVERY_SYNC;
	uint32_t recovery_arg = 0;
	bool spectators = (NetLink_activeMask() & ~((1u << roster.players) - 1u)) != 0;
	if (spectators && rb_before_connection) {
		/* The players leave rollback with this sync, for the rest of the game. */
		recovery_kind = NETLINK_RECOVERY_SYNC_LOCKSTEP;
		recovery_arg = 1;
		rb_before_connection = 0;
		rb_agreed = 0;
		rb_leave("host", 1);
		shim_log("a spectator joined a rollback game: lockstep for the rest of it\n");
	}
	if (!NetLink_beginResync(recovery_epoch, recovery_resume_frame, recovery_kind, recovery_arg)) {
		shim_log("could not begin resync %u; retrying\n", recovery_epoch);
		free(buf); return;
	}
	if (!NetLink_sendState(NETLINK_STATE_AUTHORITATIVE, buf, sz)) {
		shim_log("could not send the %zu-byte state; retrying\n", sz);
		free(buf); return;
	}
	set_checkpoint_candidate(buf, sz, recovery_resume_frame, hash_bytes(buf, sz));
	reset_netplay_timeline(recovery_resume_frame);
	recovery_phase = RECOVERY_HOST_WAIT_ACK;
	recovery_clock_start();
	shim_log("authoritative %s state sent for connection %u; resume frame %u\n",
	         restored ? "checkpoint" : (netplay_ever_synced ? "live" : "initial"),
	         generation, recovery_resume_frame);
}

static void reset_netplay_timeline(uint32_t frame) {
	netplay_frame = frame;
	timeline_start_frame = frame;
	hash_quiet_until = frame ? frame + HASH_INTERVAL : 0;
	memset(local_inputs, 0, sizeof(local_inputs));
	memset(frame_buttons, 0, sizeof(frame_buttons));
	memset(local_analog, 0, sizeof(local_analog));
	memset(frame_analog, 0, sizeof(frame_analog));
	last_scheduled = 0;
	input_scheduled = 0;
	stall_run = 0;
	input_stall_since.tv_sec = input_stall_since.tv_usec = 0;
	stat_frames = stat_stalls = stat_stall_max = stat_waits = stat_pauses = 0;
	memset(&stat_since, 0, sizeof(stat_since));
	memset(own_hashes, 0, sizeof(own_hashes));
	memset(pending_peer_hashes, 0, sizeof(pending_peer_hashes));
	NetLink_resetTimeline();
	rb_reset_timeline(frame);
	/* A switch agreed on the old timeline names a frame this one skipped. */
	dual_switch_state = 0;
	dual_gap_lo = 1;
	dual_gap_hi = 0;
}

static void recovery_clock_start(void) {
	gettimeofday(&recovery_started, NULL);
}

static long elapsed_ms(const struct timeval* since) {
	if (!since->tv_sec) return 0;
	struct timeval now;
	gettimeofday(&now, NULL);
	return (now.tv_sec - since->tv_sec) * 1000L
	     + (now.tv_usec - since->tv_usec) / 1000L;
}

static long peer_wait_timeout_ms(void) {
	static long timeout = -1;
	if (timeout >= 0) return timeout;
	timeout = PEER_WAIT_TIMEOUT_MS;
	const char* value = getenv("NETPLAY_PEER_TIMEOUT_MS");
	if (value) {
		long requested = strtol(value, NULL, 10);
		if (requested >= 100 && requested <= 300000) timeout = requested;
	}
	return timeout;
}

static bool recovery_timed_out(void) {
	if (!recovery_started.tv_sec) return false;
	return elapsed_ms(&recovery_started) > RECOVERY_TIMEOUT_MS;
}

static bool desync_recovery_allowed(void) {
	if (!desync_window_started.tv_sec || elapsed_ms(&desync_window_started) > DESYNC_WINDOW_MS) {
		gettimeofday(&desync_window_started, NULL);
		desync_recoveries = 0;
	}
	if (desync_recoveries >= MAX_DESYNC_RECOVERIES) return false;
	desync_recoveries++;
	return true;
}

/* Failed shared-screen sessions remain interactive through the ordinary
 * libretro joypad callback. Continuing solo changes only this emulator process:
 * the durable session and save/persistence restrictions remain in force. */
static void dual_reset_bootstrap(void);
static void ra_retry_session(void);

static void retry_failed_session(void) {
	if (ra_mode) {
		ra_retry_session();
		return;
	}
	NetLink_stop();
	NetLink_resetSync();
	if (dual_link_mode) {
		/* The peer's replica of our console cannot be trusted across a break, so
		 * a retry is a fresh pairing rather than a resumed timeline. */
		dual_reset_bootstrap();
		dual_generation = 0;
	}
	connection_generation = 0;
	connection_identity_sent = connection_identity_checked = 0;
	connection_sync_pending = 1;
	netplay_synced = 0;
	recovery_phase = NetLink_getRole() == NETLINK_ROLE_CLIENT
	               ? RECOVERY_CLIENT_WAIT_BEGIN : RECOVERY_IDLE;
	peer_missing_since.tv_sec = peer_missing_since.tv_usec = 0;
	input_stall_since.tv_sec = input_stall_since.tv_usec = 0;
	recovery_failed = 0;
	recovery_error[0] = '\0';
	recovery_clock_start();
	if (!NetLink_start()) recovery_fail("Could not restart the network session.");
	else shim_log("user chose to wait and retry the peer connection\n");
}

/* Left/Right move the highlight, A confirms it, B picks Wait. Returns true and
 * sets *out when a choice was made this frame. */
static bool failure_choice_input(FailureChoice* out) {
	uint32_t buttons = fe_input_state
	                 ? (uint16_t)fe_input_state(0, RETRO_DEVICE_JOYPAD, 0,
	                                            RETRO_DEVICE_ID_JOYPAD_MASK)
	                 : 0;
	uint32_t a = 1u << RETRO_DEVICE_ID_JOYPAD_A;
	uint32_t b = 1u << RETRO_DEVICE_ID_JOYPAD_B;
	uint32_t left = 1u << RETRO_DEVICE_ID_JOYPAD_LEFT;
	uint32_t right = 1u << RETRO_DEVICE_ID_JOYPAD_RIGHT;
	uint32_t pressed = buttons & ~failure_buttons_previous;
	failure_buttons_previous = buttons;

	if (pressed & left)
		failure_choice = (FailureChoice)((failure_choice + FAILURE_CHOICE_COUNT - 1) % FAILURE_CHOICE_COUNT);
	if (pressed & right)
		failure_choice = (FailureChoice)((failure_choice + 1) % FAILURE_CHOICE_COUNT);
	if (!(pressed & (a | b))) return false;

	/* B is the quick, conservative action: keep waiting. A confirms the
	 * highlighted choice. */
	*out = (pressed & b) ? FAILURE_WAIT : failure_choice;
	return true;
}

/* Exit and Solo mean the same thing from every overlay; only Wait differs. */
static void failure_choose_exit_or_solo(FailureChoice choice) {
	if (choice == FAILURE_EXIT) {
		NetLink_stop();
		if (ra_mode) RaProto_stop();
		exit_requested = 1;
		shim_log("user requested exit from the netplay failure overlay\n");
		if (fe_environment) fe_environment(RETRO_ENVIRONMENT_SHUTDOWN, NULL);
		return;
	}

	NetLink_stop();
	if (ra_mode) RaProto_stop();
	solo_mode = 1;
	netplay_synced = 0;
	recovery_failed = 0;
	recovery_error[0] = '\0';
	recovery_phase = RECOVERY_IDLE;
	shim_log("user continued this game solo; durable session remains armed\n");
}

static bool failure_input_tick(void) {
	if (exit_requested) return false;
	FailureChoice choice;
	if (!failure_choice_input(&choice)) return false;
	if (choice == FAILURE_WAIT) retry_failed_session();
	else failure_choose_exit_or_solo(choice);
	return true;
}

static void failure_overlay_message(char* out, size_t len) {
	if (exit_requested) {
		snprintf(out, len, "Exiting game...");
		return;
	}
	/* Two lines: what happened, then the choice between < > (left/right
	 * change it, A takes it, B waits). */
	const char* choice = failure_choice == FAILURE_WAIT ? "Wait and Retry"
	                   : failure_choice == FAILURE_EXIT ? "Exit Game"
	                   : "Continue Solo";
	snprintf(out, len, "%s (B waits)\n< %s >",
	         recovery_error[0] ? recovery_error : "Synchronization failed.", choice);
}

/* The peer's frontend has stopped calling its core: MinArch's menu is open, or
 * the frontend is stuck. Its network thread still heartbeats and has told us so
 * with CMD_PAUSE; a device that sleeps or dies goes silent instead and is
 * handled as a disconnect. A menu is a normal thing to sit in, so there is no
 * deadline - but after PEER_WAIT_TIMEOUT_MS this side is offered the failure
 * overlay's choices. Wait keeps the connection and restarts the clock; nothing
 * is torn down unless the player picks Solo or Exit. Sessions are in person,
 * so the two players can simply talk about which it should be.
 *
 * Returns true while the peer is paused, with the frame presented. */
static struct timeval peer_paused_since;
static bool peer_pause_prompt;

static bool peer_pause_tick(unsigned frame) {
	if (!NetLink_isPeerPaused()) {
		peer_paused_since.tv_sec = peer_paused_since.tv_usec = 0;
		peer_pause_prompt = false;
		return false;
	}
	/* Input is polled only from inside core.run(); skip it without this and
	 * no button - including MENU - is ever seen on this side either. */
	if (fe_input_poll) fe_input_poll();
	/* Waiting on a paused peer is not an input stall. */
	input_stall_since.tv_sec = input_stall_since.tv_usec = 0;
	if (!peer_paused_since.tv_sec) {
		gettimeofday(&peer_paused_since, NULL);
		stat_pauses++;
		session_pauses++;
	}

	if (!peer_pause_prompt && elapsed_ms(&peer_paused_since) > peer_wait_timeout_ms()) {
		peer_pause_prompt = true;
		failure_choice = FAILURE_WAIT;
		/* A button already held must not pick something the moment it appears. */
		failure_buttons_previous = ~0u;
		shim_log("peer paused for %ldms - offering wait/solo/exit\n",
		         elapsed_ms(&peer_paused_since));
	}
	if (!peer_pause_prompt) {
		present_paused_frame(frame, "Waiting for other player (menu open)...");
		present_paused_audio();
		return true;
	}

	FailureChoice choice;
	if (!exit_requested && failure_choice_input(&choice)) {
		if (choice == FAILURE_WAIT) {
			gettimeofday(&peer_paused_since, NULL);
			peer_pause_prompt = false;
			shim_log("user chose to keep waiting for the paused peer\n");
		} else {
			failure_choose_exit_or_solo(choice);
		}
	}
	char message[224];
	if (exit_requested) {
		snprintf(message, sizeof(message), "Exiting game...");
	} else {
		const char* label = failure_choice == FAILURE_WAIT ? "Keep Waiting"
		                  : failure_choice == FAILURE_EXIT ? "Exit Game"
		                  : "Continue Solo";
		snprintf(message, sizeof(message),
		         "Connected device may be stalled. (B waits)\n< %s >", label);
	}
	present_paused_frame(frame, message);
	present_paused_audio();
	return true;
}

/* Advance an authoritative-state recovery transaction at a frame boundary.
 * True means the core must remain paused for this retro_run call. */
static bool netplay_recovery_tick(void) {
	if (recovery_failed) return true;

	/* Each side sends its identity once its own ROM hash is done, and a disc
	 * image hashes in seconds on one device and well over ten on another, so
	 * the identity gets the peer wait. The sync itself gets a fresh window once
	 * both sides are known to be ready. */
	if (connection_sync_pending && !connection_identity_checked) {
		if (elapsed_ms(&recovery_started) > peer_wait_timeout_ms()) {
			recovery_fail("Peer identity handshake timed out.");
			return true;
		}
	} else if (recovery_phase != RECOVERY_IDLE && recovery_timed_out()) {
		recovery_fail("Authoritative synchronization timed out.");
		return true;
	}

	if (NetLink_getRole() == NETLINK_ROLE_HOST) {
		if (recovery_phase == RECOVERY_IDLE && host_reset_pending) {
			host_reset_pending = 0;
			/* Reset only the authority, then serialize that exact post-reset
			 * machine state. The guest never calls core.reset(); adopting this
			 * bundle is the reset, and ACK/COMMIT keeps both timelines paused
			 * until it has succeeded. */
			core.reset();
			size_t sz = 0;
			void* buf = NULL;
			if (!capture_authoritative_state(&buf, &sz, NULL)) {
				recovery_fail("Host could not capture reset state.");
				return true;
			}

			recovery_epoch++;
			if (!recovery_epoch) recovery_epoch++;
			recovery_resume_frame = netplay_frame + RECOVERY_FRAME_JUMP;
			recovery_kind = NETLINK_RECOVERY_RESET;
			recovery_clock_start();

			bool sent = NetLink_beginResync(recovery_epoch, recovery_resume_frame,
			                                recovery_kind, 0) &&
			            NetLink_sendState(NETLINK_STATE_AUTHORITATIVE, buf, sz);
			bool adopted = apply_authoritative_state(buf, sz);
			if (!sent || !adopted) {
				free(buf);
				recovery_fail("Host could not send or adopt reset state.");
				return true;
			}

			set_checkpoint_candidate(buf, sz, recovery_resume_frame, hash_bytes(buf, sz));
			recovery_promote_checkpoint = 1;
			reset_netplay_timeline(recovery_resume_frame);
			recovery_phase = RECOVERY_HOST_WAIT_ACK;
			shim_log("authoritative reset %u sent; resume frame %u\n",
			         recovery_epoch, recovery_resume_frame);
			return true;
		}

		uint32_t mismatch_frame = netplay_frame;
		if (recovery_phase == RECOVERY_IDLE &&
		    (NetLink_takeResyncRequest(&mismatch_frame) ||
		     ((rb_host_leave_pending || rb_host_enter_pending) && netplay_synced))) {
			/* Either side may end rollback, and it ends at a barrier like
			 * any other change of timeline: the guest by flagging its
			 * request, the host by starting one unasked. Only the host
			 * starts it again, the same way (rb_consider_reentry). */
			bool leave = rb_host_leave_pending || (mismatch_frame & RB_RESYNC_LEAVE);
			bool final = rb_host_leave_final || (mismatch_frame & RB_RESYNC_FINAL);
			bool cpu = rb_host_leave_cpu || (mismatch_frame & RB_RESYNC_CPU);
			mismatch_frame &= ~(RB_RESYNC_LEAVE | RB_RESYNC_FINAL | RB_RESYNC_CPU);
			rb_host_leave_pending = rb_host_leave_final = rb_host_leave_cpu = 0;
			if (leave && !rb_active) leave = false;
			/* No time to replay is the game's cost on one of the devices,
			 * which lockstep cannot measure: one more try, then for good. */
			if (leave && cpu && ++rb_cpu_leaves >= RB_CPU_LEAVES_FINAL && !final) {
				final = true;
				shim_log("rollback: no time to replay again (%u times); not starting it again\n",
				         rb_cpu_leaves);
			}
			bool enter = rb_host_enter_pending && !leave && !rb_active && rb_demoted;
			rb_host_enter_pending = 0;
			int enter_delay = enter ? rb_reentry_delay() : 0;
			size_t sz = 0;
			void* buf = NULL;
			if (!capture_authoritative_state(&buf, &sz, NULL)) {
				recovery_fail("Host could not create authoritative recovery state.");
				return true;
			}

			recovery_epoch++;
			if (!recovery_epoch) recovery_epoch++;
			recovery_resume_frame = netplay_frame + RECOVERY_FRAME_JUMP;
			recovery_clock_start();

			recovery_kind = leave ? NETLINK_RECOVERY_SYNC_LOCKSTEP
			              : enter ? NETLINK_RECOVERY_SYNC_ROLLBACK : NETLINK_RECOVERY_SYNC;
			bool sent = NetLink_beginResync(recovery_epoch, recovery_resume_frame,
			                                recovery_kind, leave ? (uint32_t)final : (uint32_t)enter_delay) &&
			            NetLink_sendState(NETLINK_STATE_AUTHORITATIVE, buf, sz);
			bool adopted = apply_authoritative_state(buf, sz);
			free(buf);
			if (leave) rb_leave("host", final);
			if (enter) rb_enter("host", enter_delay);

			if (!sent || !adopted) {
				recovery_fail("Host could not send or adopt recovery state.");
				return true;
			}
			reset_netplay_timeline(recovery_resume_frame);
			recovery_phase = RECOVERY_HOST_WAIT_ACK;
			if (leave || enter)
				shim_log("authoritative resync %u sent to %s rollback; resume frame %u\n",
				         recovery_epoch, leave ? "leave" : "start", recovery_resume_frame);
			else
				shim_log("authoritative resync %u sent after mismatch at frame %u; "
				         "resume frame %u\n", recovery_epoch, mismatch_frame,
				         recovery_resume_frame);
			return true;
		}

		if (recovery_phase == RECOVERY_HOST_WAIT_ACK) {
			NetLink_serviceStateResend();
			bool loaded = false;
			if (NetLink_allResyncAcked(recovery_epoch, &loaded)) {
				uint32_t epoch = recovery_epoch;
				if (!loaded || !NetLink_commitResync(epoch)) {
					recovery_fail("Guest could not commit authoritative recovery.");
					return true;
				}
				if (connection_sync_pending) {
					promote_checkpoint();
					netplay_synced = netplay_ever_synced = 1;
					connection_sync_pending = 0;
				}
				if (recovery_promote_checkpoint) {
					promote_checkpoint();
					recovery_promote_checkpoint = 0;
				}
				recovery_phase = RECOVERY_IDLE;
				recovery_started.tv_sec = recovery_started.tv_usec = 0;
				recovery_count++;
				shim_log("authoritative %s %u committed (%u %s this session)\n",
				         recovery_kind == NETLINK_RECOVERY_RESET ? "reset" : "resync",
				         epoch, recovery_count, recovery_count == 1 ? "recovery" : "recoveries");
				recovery_kind = NETLINK_RECOVERY_SYNC;
				equalise_after_resync();
			}
			return true;
		}
		return false;
	}

	/* A normal desync puts the guest in WAIT_BEGIN after it asks for help. A
	 * host reset is deliberately unsolicited, so an idle guest must also honor
	 * the authority's BEGIN and pause before advancing another core frame. */
	if (recovery_phase == RECOVERY_CLIENT_WAIT_BEGIN ||
	    recovery_phase == RECOVERY_IDLE) {
		uint32_t epoch, frame, arg;
		NetLinkRecoveryKind kind;
		if (NetLink_takeResyncBegin(&epoch, &frame, &kind, &arg)) {
			recovery_epoch = epoch;
			recovery_resume_frame = frame;
			recovery_kind = kind;
			if (kind == NETLINK_RECOVERY_SYNC_LOCKSTEP && rb_agreed)
				rb_leave("guest", arg != 0 || !rb_peer_reenter);
			if (kind == NETLINK_RECOVERY_SYNC_ROLLBACK) rb_enter("guest", (int)arg);
			recovery_phase = RECOVERY_CLIENT_WAIT_STATE;
			shim_log("authoritative %s %u beginning; resume frame %u\n",
			         kind == NETLINK_RECOVERY_RESET ? "reset" : "resync", epoch, frame);
		}
	}

	if (recovery_phase == RECOVERY_CLIENT_WAIT_STATE) {
		void* buf = NULL;
		size_t len = 0;
		if (NetLink_takeState(NETLINK_STATE_AUTHORITATIVE, &buf, &len)) {
			bool loaded = apply_authoritative_state(buf, len);
			free(buf);

			if (loaded) reset_netplay_timeline(recovery_resume_frame);
			if (!NetLink_ackResync(recovery_epoch, loaded) || !loaded) {
				recovery_fail("Guest could not adopt authoritative recovery state.");
				return true;
			}
			recovery_phase = RECOVERY_CLIENT_WAIT_COMMIT;
			shim_log("authoritative %s %u adopted; waiting for commit\n",
			         recovery_kind == NETLINK_RECOVERY_RESET ? "reset" : "resync",
			         recovery_epoch);
		}
	}

	if (recovery_phase == RECOVERY_CLIENT_WAIT_COMMIT) {
		uint32_t epoch;
		if (NetLink_takeResyncCommit(&epoch) && epoch == recovery_epoch) {
			if (connection_sync_pending) {
				netplay_synced = netplay_ever_synced = 1;
				connection_sync_pending = 0;
			}
			recovery_phase = RECOVERY_IDLE;
			recovery_started.tv_sec = recovery_started.tv_usec = 0;
			recovery_count++;
			shim_log("authoritative %s %u committed (%u %s this session)\n",
			         recovery_kind == NETLINK_RECOVERY_RESET ? "reset" : "resync",
			         epoch, recovery_count, recovery_count == 1 ? "recovery" : "recoveries");
			recovery_kind = NETLINK_RECOVERY_SYNC;
			equalise_after_resync();
			return true;
		}
	}

	return recovery_phase != RECOVERY_IDLE;
}

// Report how the session is actually pacing. Attribution is the whole point:
// fps well under the core's own rate means this device cannot keep up, while a
// high stall share with healthy fps means we are waiting on the peer. Both feel
// like "lag" and the fixes are opposite.
/* The host re-judges the delay during play and changes it at a frame both
 * agree in advance when the link has moved by enough to be worth the hitch -
 * down 2 frames or more, or up 3 - at most every DELAY_ADAPT_MIN_MS, from
 * the 90th percentile of ~6 s of round trips (the 95th on LAN). Internet sessions since
 * 2026-11-17; LAN since 2026-11-28 (delay_adapts), where the handshake still
 * sizes from the worst round trip and one spike while a guest loaded a
 * PlayStation disc set delay 11 for a whole game (median 8.4 ms). */
#define DELAY_ADAPT_MIN_MS  20000
#define DELAY_ADAPT_SAMPLES 30
/* The host's judgement of the delay during an internet session, shared by
 * the shared-screen path (which changes it at a resync barrier) and the
 * paired-core path (at an agreed switch frame). Returns the new delay, or 0
 * for no change. `how` names where the change will land, for the log. */
static int link_delay_proposal(const char* how) {
	/* Test hook: /tmp/netplay-test-delay-change holding a delay forces one
	 * change through the same path, then is removed. */
	if (__builtin_expect(test_hooks_enabled, 0)) {
		FILE* tf = fopen("/tmp/netplay-test-delay-change", "r");
		if (tf) {
			int d = 0;
			bool ok = fscanf(tf, "%d", &d) == 1 && d >= 1 && d <= 20 && d != input_delay;
			fclose(tf);
			remove("/tmp/netplay-test-delay-change");
			if (ok) {
				shim_log("test hook: changing input delay from %d to %d %s\n", input_delay, d, how);
				return d;
			}
		}
	}
	static long min_ms = -1;   /* NETPLAY_DELAY_ADAPT_MS: tests shorten it */
	if (min_ms < 0) {
		const char* e = getenv("NETPLAY_DELAY_ADAPT_MS");
		min_ms = e && *e ? atol(e) : DELAY_ADAPT_MIN_MS;
	}
	if (!delay_changed_at.tv_sec) { gettimeofday(&delay_changed_at, NULL); return 0; }
	if (elapsed_ms(&delay_changed_at) < min_ms) return 0;
	/* LAN sizes from the 95th percentile, favouring smoothness: at the 90th
	 * CTR between two Bricks over house Wi-Fi sat at delay 5 with 6-12% of
	 * frames stalled a report (2026-11-28). Internet keeps the 90th; its
	 * spikes are rarer and far larger, and the 95th would follow them. */
	unsigned pct = NetLink_isInternet() ? 90 : 95;
	uint32_t p90 = 0;
	unsigned n = 0;
	if (!NetLink_rttPercentile(pct, &p90, &n) || n < DELAY_ADAPT_SAMPLES) return 0;
	int proposed = delay_for_rtt(p90);
	if (proposed < input_delay_floor) proposed = input_delay_floor;   /* as at the handshake */
	/* Two reports in a row (~20 s of evidence) must agree on the direction:
	 * one alone flipped Street Fighter II 12 -> 10 -> 13 -> 10 on cellular,
	 * each change a hitch. */
	static int leaning;   /* -1 lower, +1 higher, over consecutive reports */
	int dir = proposed <= input_delay - 2 ? -1 : proposed >= input_delay + 3 ? 1 : 0;
	if (!dir || dir != leaning) { leaning = dir; return 0; }
	leaning = 0;
	shim_log("link p%u %u.%ums over %u round trips -> delay %d; changing from %d %s\n",
	         pct, p90 / 1000, (p90 % 1000) / 100, n, proposed, input_delay, how);
	return proposed;
}

/* Host: offer the guest a new delay from `frame` + DUAL_SWITCH_LEAD. */
static void propose_delay_switch(uint32_t frame) {
	int d = link_delay_proposal("at an agreed frame");
	/* More than one guest: none switches until all have answered (one past
	 * the frame refuses, and the rest must not switch alone). */
	bool verdict = NetLink_connectedCount() > 1;
	if (d && NetLink_sendDelaySwitch(frame + DUAL_SWITCH_LEAD,
	                                 (uint32_t)d | (verdict ? NETLINK_SWITCH_VERDICT : 0))) {
		dual_switch_state = 1;
		dual_switch_verdict = verdict;
		dual_switch_frame = frame + DUAL_SWITCH_LEAD;
		dual_switch_delay = d;
		shim_log("proposed input delay %d from frame %u\n", d, dual_switch_frame);
	}
}

static void consider_delay_change(void) {
	if (!delay_adapts() || input_delay_pinned || rb_active || !netplay_synced ||
	    NetLink_getRole() != NETLINK_ROLE_HOST || recovery_phase != RECOVERY_IDLE || dual_switch_state)
		return;
	propose_delay_switch(netplay_frame);
}

static void netplay_reportPacing(void) {
	if (!stat_since.tv_sec) { gettimeofday(&stat_since, NULL); return; }
	if (netplay_frame % PACING_INTERVAL) return;

	struct timeval now;
	gettimeofday(&now, NULL);
	long ms = (now.tv_sec - stat_since.tv_sec) * 1000L
	        + (now.tv_usec - stat_since.tv_usec) / 1000L;
	if (ms <= 0) return;

	// Integer tenths throughout - no float formatting in a core .so.
	unsigned fps10   = (unsigned)((stat_frames * 10000UL) / (unsigned long)ms);
	unsigned total   = stat_frames + stat_stalls;
	unsigned stall_pct = total ? (unsigned)((stat_stalls * 100UL) / total) : 0;

	shim_log("pacing: %u frames in %ldms (%u.%u fps), stalled %u frames (%u%%), "
	         "longest %u, waits %u, pauses %u, delay %d\n",
	         stat_frames, ms, fps10 / 10, fps10 % 10,
	         stat_stalls, stall_pct, stat_stall_max, stat_waits, stat_pauses,
	         rb_active ? rb_delay_agreed : input_delay);
	if (rb_active) rb_report();
	else rb_consider_reentry(stall_pct);
	consider_delay_change();

	stat_frames = stat_stalls = stat_stall_max = stat_waits = stat_pauses = 0;
	stat_since = now;
}

/* The link path carries real GB/GBA serial traffic over Wi-Fi and, alone of the
 * three session paths, reported nothing at all about how it was pacing. It is
 * the one whose timing is most fragile, so it was also the one we could not see
 * into: "trading feels slow" had no number attached to it.
 *
 * The histogram is the useful part. Attribution here is not fps - the cores
 * keep their own timing on this path - it is whether serial data is flowing
 * between frames or arriving frame-locked, which is exactly the before/after
 * signal for delivering packets mid-frame. */
/* Tunable so the threshold can be chosen from the telemetry above rather than
 * from taste, and so a device test can force it without a rebuild. */
static long link_starve_timeout_ms(void) {
	static long timeout = -1;
	if (timeout >= 0) return timeout;
	timeout = LINK_STARVE_TIMEOUT_MS;
	const char* value = getenv("NETPLAY_LINK_STARVE_MS");
	if (value) {
		long requested = strtol(value, NULL, 10);
		if (requested >= 500 && requested <= 300000) timeout = requested;
	}
	return timeout;
}

static uint32_t link_frames;
static uint32_t link_delivered;
static uint32_t link_paused_frames;
/* Frames the core itself held (video_refresh with no data): link cores that
 * run their own input lockstep (gpSP Plus, RACE, Gearsystem's dual link)
 * repeat a frame while the peer's buttons are late, so the pacing above
 * counts calls, not game frames. */
static uint32_t link_held_frames;
static uint32_t link_gap_buckets[4];   /* <1 frame, 1-2, 2-4, >4 */
static struct timeval link_last_delivery;
static struct timeval link_since;

static void link_note_delivery(void) {
	struct timeval now;
	gettimeofday(&now, NULL);
	link_delivered++;
	if (link_last_delivery.tv_sec) {
		uint32_t us = timeval_delta_us(&link_last_delivery, &now);
		unsigned frames16 = us / 16700;
		unsigned bucket = frames16 == 0 ? 0 : frames16 == 1 ? 1 : frames16 < 4 ? 2 : 3;
		link_gap_buckets[bucket]++;
	}
	link_last_delivery = now;
}

static void link_report_pacing(void) {
	if (!link_since.tv_sec) { gettimeofday(&link_since, NULL); return; }
	if (link_frames % PACING_INTERVAL) return;

	struct timeval now;
	gettimeofday(&now, NULL);
	long ms = (now.tv_sec - link_since.tv_sec) * 1000L
	        + (now.tv_usec - link_since.tv_usec) / 1000L;
	if (ms <= 0) return;

	unsigned fps10 = (unsigned)((link_frames * 10000UL) / (unsigned long)ms);
	shim_log("link pacing: %u frames in %ldms (%u.%u fps), %u packets, "
	         "%u dropped, %u frames peer-paused, %u held by the core\n",
	         link_frames, ms, fps10 / 10, fps10 % 10, link_delivered,
	         NetLink_droppedPackets(), link_paused_frames, link_held_frames);
	shim_log("link delivery gaps: sub-frame %u, 1-2 frames %u, 2-4 %u, over 4 %u\n",
	         link_gap_buckets[0], link_gap_buckets[1],
	         link_gap_buckets[2], link_gap_buckets[3]);

	link_frames = link_delivered = link_paused_frames = link_held_frames = 0;
	memset(link_gap_buckets, 0, sizeof(link_gap_buckets));
	link_since = now;
}

// Cheap rolling checksum; we only need to notice divergence, not locate it.
/* Cores whose serialized state holds bytes local to the process, so two
 * devices in the same emulated state never serialize alike:
 *   Genesis Plus GX saves its Z80 struct with the IRQ callback pointer in it,
 *     and its YM2612/YM2413 contexts with their table pointers - ASLR puts
 *     them somewhere else in every process (two runs of one build on one
 *     device already differ, corecmp 2026-11-09/10; RAM and video identical).
 *   Gearsystem's 32-bit build differs run to run the same way (A30,
 *     2026-11-10); its audio buffers go into the state whole.
 * For them the periodic check hashes what the game computes - system RAM and
 * cartridge RAM - instead of the whole state. The state itself still crosses
 * whole whenever the guest needs it. */
static int state_check_by_memory = -1;
static int rb_hash_memory;   /* rollback's checks compare game memory */
/* The content is a Game Boy or Game Boy Color cartridge (retro_load_game). */
static int content_game_boy;

static bool check_by_memory(void) {
	/* A session that agreed rollback with game-memory checks keeps them in
	 * lockstep too. Those are the cores whose loads leave state outside the
	 * save behind (fceumm's and picodrive's sound filters): after replays it
	 * differs between the devices, feeds the saved state's sound fields, and
	 * no resync can carry it. Comparing whole states after rollback ended
	 * mismatched at every check (River City Ransom, Streets of Rage 2 over a
	 * 165 ms link, 2026-11-17). Both devices agree rollback and run the same
	 * core, so both switch. */
	if (rb_agreed && rb_hash_memory) return true;
	if (state_check_by_memory < 0) {
		struct retro_system_info info;
		memset(&info, 0, sizeof(info));
		core.get_system_info(&info);
		state_check_by_memory = info.library_name &&
		                        (contains_ci(info.library_name, "genesis plus gx") ||
		                         contains_ci(info.library_name, "gearsystem"));
		/* armGBA 2.1 runs GB and GBC on its own armGB core, whose state is
		 * not the same bytes after a load though the game is (rbprobe on
		 * Tetris and Super Mario Bros. Deluxe: game memory identical at every
		 * check, the state at none), so a guest that loaded the host's state
		 * at frame 0 already disagreed with it (RG35XXH and spruce Brick,
		 * Together, 2026-11-28). Its GBA states load exactly and keep whole-
		 * state checks. In Together mode armGBA exposes only the first
		 * console's memory, so the second is checked only through the link:
		 * docs/upcoming.md, "armGBA 2.1 Game Boy checks see one console". */
		if (!state_check_by_memory && info.library_name && content_game_boy &&
		    contains_ci(info.library_name, "armgba"))
			state_check_by_memory = 1;
		/* Internet sessions resync mid-play (input delay changes,
		 * reconnects), and after a load FCEUmm's and PicoDrive's sound-filter
		 * accumulators drift apart between the devices while the game stays
		 * identical: River City Ransom's check dumps differed in FAC1/FAC2
		 * and nothing else, at every check after a delay change
		 * (2026-11-17). Both devices see the same core and transport, so
		 * both switch. LAN sessions keep whole-state checks. */
		if (!state_check_by_memory && info.library_name && NetLink_isInternet() &&
		    (contains_ci(info.library_name, "fceumm") || contains_ci(info.library_name, "picodrive")))
			state_check_by_memory = 1;
		if (state_check_by_memory)
			shim_log("%s: state checks compare system and cartridge RAM\n", info.library_name);
	}
	return state_check_by_memory;
}

static uint32_t memory_check_hash(void) {
	/* 0x200 | id: the second console of a linked pair (Gearsystem's
	 * Gear-to-Gear; Netplay's build exposes its work RAM too). Cores with one
	 * console report size 0 there, the same on both devices. */
	static const unsigned ids[] = { RETRO_MEMORY_SYSTEM_RAM, RETRO_MEMORY_SAVE_RAM,
	                                0x200 | RETRO_MEMORY_SYSTEM_RAM, 0x200 | RETRO_MEMORY_SAVE_RAM };
	uint32_t h = 2166136261u;
	for (size_t r = 0; r < sizeof(ids) / sizeof(ids[0]); r++) {
		size_t n = core.get_memory_size(ids[r]);
		const uint8_t* p = n ? core.get_memory_data(ids[r]) : NULL;
		if (!p) n = 0;
		/* The size goes in too, so a region that one device lacks counts. */
		for (int b = 0; b < 4; b++) { h ^= (uint8_t)(n >> (8 * b)); h *= 16777619u; }
		for (size_t i = 0; i < n; i++) { h ^= p[i]; h *= 16777619u; }
	}
	return h;
}

static bool capture_state(void** out, size_t* out_len, uint32_t* out_hash) {
	if (!capture_authoritative_state(out, out_len, out_hash)) return false;
	if (out_hash && check_by_memory()) *out_hash = memory_check_hash();
	return true;
}

/* A core takes changed options inside retro_run, so a guest that received the
 * host's options picks them up on its first frame after the host's state - a
 * frame the host ran without that change. fceumm, for one, resets its sound
 * accumulators when the quality changes. Running a frame early instead, before
 * the state loads, is worse: what it leaves in buffers no state carries stays
 * different through every later resync (River City Ransom, NextUI host and
 * spruce guest, desynced at every check). So the core applies them in step
 * with play, and the guest fetches the host's state again straight after,
 * instead of finding out at the first checkpoint. Not counted against
 * desync_recovery_allowed: nothing went wrong. */
static void request_options_resync(void) {
	if (NetLink_getRole() != NETLINK_ROLE_CLIENT || !netplay_synced ||
	    recovery_phase != RECOVERY_IDLE) return;
	options_resync_pending = 0;
	offer_state_basis();   /* replaced by the host's state anyway */
	if (!NetLink_requestResync(netplay_frame)) return;
	recovery_phase = RECOVERY_CLIENT_WAIT_BEGIN;
	recovery_clock_start();
	shim_log("requested the host's state again now its core options are in effect\n");
}

/* One save, its bytes discarded, by both devices as they commit a resync.
 *
 * A core's save can arm things that are not in the state and that a load
 * leaves alone. picodrive's re-arms its 68000 idle-loop detector to start
 * patching 360 frames after the save (SekInitIdleDet), counted on the frame
 * counter the state carries. Before a resync each device saves at its own
 * frame - the host what it sends, the guest the basis for a delta - so after
 * loading the same state the two detectors start at different frames, the
 * 68000's timing parts, and the game with it: Streets of Rage 2 desynced at
 * every check after leaving rollback, where the devices stand furthest apart
 * (RG35XXH and Mini Flip over the TURN relay, 2026-11-19). Lockstep's checks
 * save on both at the same frames and canon rollback saves every frame,
 * which is why neither drifted. Saving once more here, on the same loaded
 * state, re-arms both alike. It costs one serialize per resync, and nothing
 * for a core whose save has no side effects. */
static void equalise_after_resync(void) {
	size_t n = core.serialize_size();
	void* scratch = n ? malloc(n) : NULL;
	if (!scratch) return;
	if (!core.serialize(scratch, n))
		shim_log("resync: the core would not save to equalise; a picodrive game may drift\n");
	free(scratch);
}

/* Test hook: /tmp/netplay-test-resync on the guest asks for one authoritative
 * resync mid-play, as a desync's recovery or leaving rollback would, then is
 * removed. */
static void test_resync_tick(void) {
	if (!__builtin_expect(test_hooks_enabled, 0)) return;
	if (NetLink_getRole() != NETLINK_ROLE_CLIENT || !netplay_synced ||
	    recovery_phase != RECOVERY_IDLE || access("/tmp/netplay-test-resync", F_OK) != 0) return;
	remove("/tmp/netplay-test-resync");
	offer_state_basis();
	if (!NetLink_requestResync(netplay_frame)) return;
	recovery_phase = RECOVERY_CLIENT_WAIT_BEGIN;
	recovery_clock_start();
	shim_log("test hook: requested an authoritative resync at frame %u\n", netplay_frame);
}

/* Diagnosis: /tmp/netplay-trace holding "LAST [DUMP_FROM]" hashes the state
 * before every synced frame below LAST and logs it with that frame's input, so
 * two logs show the first frame two sides parted. Frames from DUMP_FROM on are
 * also dumped. Check frames are skipped: the check serializes those itself. */
static void trace_frame(void) {
	static long limit = -2, dump_from = -1;
	if (limit == -2) {
		limit = -1;
		FILE* f = fopen(np_tmp_path("netplay-trace"), "r");
		if (f) {
			long a = -1, b = -1;
			if (fscanf(f, "%ld %ld", &a, &b) >= 1) { limit = a; dump_from = b; }
			fclose(f);
		}
	}
	if (limit < 0 || netplay_frame >= (unsigned long)limit ||
	    netplay_frame % HASH_INTERVAL == 0) return;
	void* snap = NULL;
	size_t len = 0;
	uint32_t h = 0;
	if (!capture_state(&snap, &len, &h)) return;
	shim_log("trace f=%u hash=%08x in=%04x/%04x\n", netplay_frame, h,
	         frame_buttons[0], frame_buttons[1]);
	if (dump_from >= 0 && netplay_frame >= (unsigned long)dump_from) {
		char dump[512];
		snprintf(dump, sizeof(dump), "%s/netplay-trace-%s-%u.state", np_tmp_dir(),
		         NetLink_getRole() == NETLINK_ROLE_HOST ? "host" : "guest", netplay_frame);
		FILE* df = fopen(dump, "wb");
		if (df) { fwrite(snap, 1, len, df); fclose(df); }
	}
	free(snap);
}

static bool divergence_client_compare(void);

static void divergence_host_acks(void) {
	if (NetLink_getRole() != NETLINK_ROLE_HOST) return;
	uint16_t from_id;
	uint32_t frame, hash;
	bool matched;
	while (NetLink_takeCheckpointAckFrom(&from_id, &frame, &hash, &matched)) {
		if (matched && checkpoint_candidate &&
		    frame == checkpoint_candidate_frame && hash == checkpoint_candidate_hash) {
			if (roster_note_checkpoint_ack(from_id))
				promote_checkpoint();
		} else if (!matched) {
			shim_log("guest %u rejected checkpoint at frame %u\n", from_id, frame);
		}
	}
}

static bool netplay_checkDivergence(void) {
	divergence_host_acks();

	// Both sides hash at exactly the same frames.
	//
	// retro_serialize is not guaranteed to be side-effect free, and picodrive's
	// is not: an extra call costs 25 bytes of divergence within 900 frames
	// (shim/test/statecheck.c --serprobe). The client used to hash only when it
	// reached the frame a host hash described, so a hash that arrived late meant
	// the host had serialized and the client had not - and the check that exists
	// to detect divergence became a cause of it. The observed signature was a
	// session in sync until the first missed check and desynced from then on.
	//
	// So hashing is unconditional and identically timed on both sides, and the
	// comparison is done separately, whenever the peer's hash turns up.
	if (netplay_frame % HASH_INTERVAL == 0 && netplay_frame >= hash_quiet_until) {
		void* snapshot = NULL;
		size_t snapshot_len = 0;
		uint32_t mine = 0;
		if (!capture_state(&snapshot, &snapshot_len, &mine)) return false;
		/* Diagnosis: with /tmp/netplay-dump-checks present at startup, keep the
		 * exact bytes each side hashed, to diff a desync down to the field. */
		static int dump_checks = -1;
		if (__builtin_expect(dump_checks < 0, 0))
			dump_checks = access(np_tmp_path("netplay-dump-checks"), F_OK) == 0;
		if (__builtin_expect(dump_checks, 0)) {
			char dump[512];
			snprintf(dump, sizeof(dump), "%s/netplay-check-%s-%u.state", np_tmp_dir(),
			         NetLink_getRole() == NETLINK_ROLE_HOST ? "host" : "guest", netplay_frame);
			FILE* df = fopen(dump, "wb");
			if (df) { fwrite(snapshot, 1, snapshot_len, df); fclose(df); }
		}
		if (NetLink_getRole() == NETLINK_ROLE_HOST) {
			if (netplay_frame == 0) shim_log("state at frame 0: %08x\n", mine);
			set_checkpoint_candidate(snapshot, snapshot_len, netplay_frame, mine);
			NetLink_sendHash(netplay_frame, mine);
			return false;
		}
		free(snapshot);
		unsigned slot = (netplay_frame / HASH_INTERVAL) % HASH_HISTORY;
		own_hashes[slot] = (StateHash){ netplay_frame, mine, 1 };
	}

	return divergence_client_compare();
}

/* The guest's half: compare each host hash with ours for the same frame,
 * whichever arrived first. Returns true when this frame must not run. */
static bool divergence_client_compare(void) {
	if (NetLink_getRole() == NETLINK_ROLE_HOST) return false;

	/* The host can reach a checkpoint slightly before this device. Keep those
	 * hashes instead of popping and discarding them merely because our matching
	 * serialize has not happened yet. Keying both rings by frame makes ordering
	 * irrelevant and a later comparison uses exactly the symmetric snapshots. */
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
		unsigned s = (f / HASH_INTERVAL) % HASH_HISTORY;
		if (!own_hashes[s].valid || own_hashes[s].frame != f) continue;
		pending_peer_hashes[p].valid = 0;
		if (own_hashes[s].valid == 2) continue;
		own_hashes[s].valid = 2;
		if (f == 0)
			shim_log("state at frame 0: ours %08x, host %08x - handshake %s\n",
			         own_hashes[s].hash, h,
			         own_hashes[s].hash == h ? "equalised both sides" : "did NOT equalise");
		if (own_hashes[s].hash != h) {
			if (!NetLink_ackCheckpoint(f, h, false)) return true;
			shim_log("DESYNC at frame %u (host %08x, ours %08x)\n",
			         f, h, own_hashes[s].hash);
			if (recovery_phase == RECOVERY_IDLE) {
				if (!desync_recovery_allowed()) {
					recovery_fail("Repeated desyncs. Press A to continue solo.");
					return true;
				}
				offer_state_basis();   /* replaced by the host's state anyway */
				if (!NetLink_requestResync(rb_resync_frame(f))) return true;
				recovery_phase = RECOVERY_CLIENT_WAIT_BEGIN;
				recovery_clock_start();
				shim_log("requested authoritative state from host\n");
				return true;
			}
		} else {
			if (!NetLink_ackCheckpoint(f, h, true)) return true;
			shim_log("in sync at frame %u (%08x)\n", f, own_hashes[s].hash);
		}
	}
	return false;
}
