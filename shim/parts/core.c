
//////////////////////////////////////////////////////////////////////////////
// loading
//////////////////////////////////////////////////////////////////////////////

static const char* resolve_core(Core* target) {
	const char* missing = NULL;
#define RESOLVE_TO(field, name)                                        \
	do {                                                                \
		target->field = dlsym(target->handle, name);                     \
		if (!target->field) missing = missing ? missing : name;         \
	} while (0)
	RESOLVE_TO(init,                       "retro_init");
	RESOLVE_TO(deinit,                     "retro_deinit");
	RESOLVE_TO(api_version,                "retro_api_version");
	RESOLVE_TO(get_system_info,            "retro_get_system_info");
	RESOLVE_TO(get_system_av_info,         "retro_get_system_av_info");
	RESOLVE_TO(set_environment,            "retro_set_environment");
	RESOLVE_TO(set_video_refresh,          "retro_set_video_refresh");
	RESOLVE_TO(set_audio_sample,           "retro_set_audio_sample");
	RESOLVE_TO(set_audio_sample_batch,     "retro_set_audio_sample_batch");
	RESOLVE_TO(set_input_poll,             "retro_set_input_poll");
	RESOLVE_TO(set_input_state,            "retro_set_input_state");
	RESOLVE_TO(set_controller_port_device, "retro_set_controller_port_device");
	RESOLVE_TO(reset,                      "retro_reset");
	RESOLVE_TO(run,                        "retro_run");
	RESOLVE_TO(serialize_size,             "retro_serialize_size");
	RESOLVE_TO(serialize,                  "retro_serialize");
	RESOLVE_TO(unserialize,                "retro_unserialize");
	RESOLVE_TO(cheat_reset,                "retro_cheat_reset");
	RESOLVE_TO(cheat_set,                  "retro_cheat_set");
	RESOLVE_TO(load_game,                  "retro_load_game");
	RESOLVE_TO(unload_game,                "retro_unload_game");
	RESOLVE_TO(get_region,                 "retro_get_region");
	RESOLVE_TO(get_memory_data,            "retro_get_memory_data");
	RESOLVE_TO(get_memory_size,            "retro_get_memory_size");
	target->load_game_special = dlsym(target->handle, "retro_load_game_special");
	target->dual_get_abi_version = dlsym(target->handle, "retro_dual_get_abi_version");
	target->dual_get_capabilities = dlsym(target->handle, "retro_dual_get_capabilities");
	target->dual_set_visible_console = dlsym(target->handle, "retro_dual_set_visible_console");
	target->dual_get_visible_console = dlsym(target->handle, "retro_dual_get_visible_console");
	target->dual_get_memory_data = dlsym(target->handle, "retro_dual_get_memory_data");
	target->dual_get_memory_size = dlsym(target->handle, "retro_dual_get_memory_size");
	target->dual_reset_console = dlsym(target->handle, "retro_dual_reset_console");
	target->dual_is_checkpoint_safe = dlsym(target->handle, "retro_dual_is_checkpoint_safe");
	target->dual_serialize_size = dlsym(target->handle, "retro_dual_serialize_size");
	target->dual_serialize = dlsym(target->handle, "retro_dual_serialize");
	target->dual_unserialize = dlsym(target->handle, "retro_dual_unserialize");
	target->dual_set_clock_epochs = dlsym(target->handle, "retro_dual_set_clock_epochs");
#undef RESOLVE_TO
	return missing;
}

// Resolved lazily: minarch calls retro_get_system_info before it calls any of
// the retro_set_* registration functions, so there is no single safe place to
// do this up front. Every exported entry point calls this first.
//
// Failure is fatal by design. There is no useful degraded mode - and returning
// a zeroed retro_system_info would segfault minarch, which strcpys
// valid_extensions unchecked. Stock minarch exits when a core won't load; we
// match that so the log says what happened.
static void ensure_loaded(void) {
	if (core.handle) return;

	const char* path = getenv(SHIM_ENV_REAL_CORE);
	if (!path || !path[0]) {
		shim_log("FATAL: " SHIM_ENV_REAL_CORE " is unset - nothing to wrap\n");
		exit(EXIT_FAILURE);
	}

	const char* session = getenv(SHIM_ENV_SESSION);
	// Configure only: the transport thread starts in retro_init. RetroArch
	// opens a core once just to read its system info and then dlcloses it, and
	// a worker thread started from that probe would outlive the code it runs.
	session_active = (session && session[0] && NetLink_configure(session));
	/* Four different reasons the running core is not the installed one, and the
	 * player is owed the difference. "Compatibility" means the two devices'
	 * builds disagreed and both fell back to a packaged one; the link cores are
	 * substituted because NextUI builds them without the networking this pak
	 * needs at all, which is an implementation detail rather than a fallback;
	 * and the paired core is a different implementation again. */
	const char* notice = getenv(SHIM_ENV_NOTICE);
	if (session_active && notice) {
		if (!strcmp(notice, "compatibility"))
			snprintf(startup_notice, sizeof(startup_notice),
			         "Starting with compatibility core...");
		else if (!strcmp(notice, "netlink"))
			snprintf(startup_notice, sizeof(startup_notice),
			         "Starting with net-enabled core...");
		else if (!strcmp(notice, "paired"))
			snprintf(startup_notice, sizeof(startup_notice),
			         "Starting with dual-instance core...");
		else if (!strcmp(notice, "serial-fallback"))
			snprintf(startup_notice, sizeof(startup_notice),
			         "Cartridges not paired locally. Using link cable...");
		else if (!strcmp(notice, "gba-cable"))
			snprintf(startup_notice, sizeof(startup_notice),
			         "Other game has no Wireless Adapter. Using link cable...");
		else if (!strcmp(notice, "mismatch"))
			snprintf(startup_notice, sizeof(startup_notice),
			         "Core builds differ. Desyncs may occur...");
		if (startup_notice[0]) shim_log("startup notice: %s\n", startup_notice);
	}

	// RTLD_LOCAL keeps the real core's retro_* symbols out of the global
	// namespace, where they would collide with the ones we export.
	core.handle = dlopen(path, RTLD_NOW | RTLD_LOCAL);
	if (!core.handle) {
		shim_log("FATAL: dlopen(%s) failed: %s\n", path, dlerror());
		exit(EXIT_FAILURE);
	}

	const char* missing = resolve_core(&core);

	if (missing) {
		shim_log("FATAL: %s is missing %s\n", path, missing);
		exit(EXIT_FAILURE);
	}

	if (session_active) {
		load_option_overrides(session);
		load_session_id(session);
		collect_stale_session_files();

		// get_system_info is resolved above, so the core can be asked what it is
		// before anything else happens. Both sides run the same ROM, so they
		// reach the same answer without having to negotiate it.
		int override = session_mode_override(session);
		netplay_mode = (override >= 0) ? override : !core_wants_link();
		if (core_is_armgba()) armgba_session = 1;
		if (override < 0 && armgba_session) {
			const char* lm = armgba_link_mode(session);
			netplay_mode = !strcmp(lm, "together") ? 1 : 0;
			shim_log("armGBA link mode=%s -> %s (%s)\n", lm,
			         netplay_mode ? "shared-screen (Together)" : "link-cable (Separate)",
			         armgba_mode_agreed ? "agreed with the peer at join"
			                            : "this device's own setting; not agreed at join");
		}
		ra_read_session(session);
		if (ra_mode) {
			/* RetroArch peers play shared screen; their link cores speak
			 * NETPACKET, which raproto does not carry yet. */
			if (core_wants_link())
				shim_log("WARNING: link cores are not supported with RetroArch peers yet\n");
			netplay_mode = 1;
			ra_apply_peer_options();
		} else {
			force_builtin_firmware();
			if (armgba_session && netplay_mode) armgba_together = 1;
			profile_players();
			if (netplay_mode) profile_local_view();
		}

		struct retro_system_info info;
		memset(&info, 0, sizeof(info));
		core.get_system_info(&info);
		shim_log("mode=%s%s for %s (%s)\n",
		         netplay_mode ? "shared-screen" : "link-cable",
		         ra_mode ? " with a RetroArch peer" : "",
		         info.library_name ? info.library_name : "unknown core",
		         override >= 0 ? "from session" : "from core");

		input_delay = session_input_delay(session);
		rb_read_session(session);
		/* Every fceumm session runs sound quality Low (NextUI's FC.pak sets
		 * High). High and Very High keep unsaved samples in WaveHi, so any
		 * state load mid-play (a resync, a reconnect, a rollback) leaves the
		 * filter accumulators apart and the next whole-state check fails
		 * (docs/upstream.md). They also take 5.2 and 7.5 ms a frame on a Brick
		 * against Low's 2.4, which leaves rollback no room to replay.
		 * Host-decided, so the guest follows; a RetroArch peer keeps its own. */
		if (netplay_mode && !ra_mode && core_is_fceumm()) {
			const char* q = current_option_value("fceumm_sndquality");
			if (!q || strcmp(q, "Low")) {
				set_option_override("fceumm_sndquality", "Low");
				shim_log("fceumm sound quality Low for the session (was %s)\n", q ? q : "not known yet");
			}
		}
		/* PlayStation rollback: PCSX's recompiler rounds cycles per compiled
		 * block, and a load changes where blocks start, so at the default
		 * clock (57%) a rolled-back device can drift a cycle from one that
		 * did not (Spider-Man, Tony Hawk). auto-exact runs 50%, which rounds
		 * the same everywhere, and keeps a game's own database clock.
		 * Host-decided, so the guest follows. The app sets the session key
		 * only when both cores know the value (NPF_PCSX_EXACT_CLOCK). */
		if (netplay_mode && !ra_mode && rb_requested && pcsx_exact_clock && core_is_pcsx()) {
			set_option_override("pcsx_rearmed_psxclock", "auto-exact");
			shim_log("PCSX clock auto-exact for rollback (50%%, or the game's own)\n");
		}
		/* NETPLAY_DUAL_DISABLE is set by the launcher when a previous process of
		 * this game demoted itself: the paired core is not even staged, so this
		 * is belt and braces against relaunching into the same negotiation. */
		const char* dual_disabled = ra_mode ? "1" : getenv(SHIM_ENV_NO_DUAL);
		bool dual_core_enabled =
			(core_is_gambatte() && session_instanced_core(session, "gambatte")) ||
			(core_is_mgba() && session_instanced_core(session, "mgba"));
		bool dual_requested = !netplay_mode && dual_core_enabled &&
		                      !(dual_disabled && dual_disabled[0] == '1');
		/* The paired core holds exactly two consoles: three or four players
		 * take the cable over the network instead. */
		if (dual_requested && NetLink_maxPlayers() > 2) {
			shim_log("paired core holds two consoles; %u players use the network link\n",
			         NetLink_maxPlayers());
			dual_requested = false;
		}
		dual_link_mode = dual_requested && core_has_dual_contract();
		if (dual_link_mode) {
			dual_local_console = NetLink_getRole() == NETLINK_ROLE_HOST
			                   ? GAMBATTE_DUAL_CONSOLE_A : GAMBATTE_DUAL_CONSOLE_B;
			dual_peer_console = dual_local_console == GAMBATTE_DUAL_CONSOLE_A
			                  ? GAMBATTE_DUAL_CONSOLE_B : GAMBATTE_DUAL_CONSOLE_A;
			if (!core.dual_set_visible_console(dual_local_console)) {
				dual_link_mode = 0;
				shim_log("dual contract rejected visible-console selection; using network serial\n");
			} else {
				shim_log("paired-core dual ABI v%u enabled (console %c visible); Wi-Fi carries inputs only\n",
				         core.dual_get_abi_version(), dual_local_console ? 'B' : 'A');
			}
		} else if (dual_requested) {
			shim_log("paired core/ABI unavailable; using network serial fallback\n");
		}

		// After the mode is known: only shared screen compares state, and only
		// then does a nondeterministic core matter.
		/* Not against RetroArch: its peer runs with its own options, and
		 * lockstep needs both sides to run with the same ones. */
		if (netplay_mode && !ra_mode) apply_required_options();
		if (netplay_mode && NetLink_getRole() == NETLINK_ROLE_CLIENT) {
			snprintf(guest_save_dir, sizeof(guest_save_dir),
			         "%s/netplay-guest-%s-%ld", np_tmp_dir(),
			         session_id[0] ? session_id : "process", (long)getpid());
			if (mkdir(guest_save_dir, 0700) != 0 && errno != EEXIST) {
				shim_log("WARNING: cannot create volatile guest save directory %s: %s\n",
				         guest_save_dir, strerror(errno));
				guest_save_dir[0] = '\0';
			} else {
				shim_log("guest core-managed saves redirected to %s\n", guest_save_dir);
			}
		}
	}

	shim_log("wrapping %s (session=%s)\n", path, session_active ? "armed" : "none");

	// The transport starts before the core is opened so link-capable cores see a
	// ready netpacket interface during their own initialization.
}

//////////////////////////////////////////////////////////////////////////////
// callback wrappers
//
// Pure forwards for now. These exist so the interception path is exercised
// from the first build: if a game plays identically through these, the seams
// are sound and netplay logic can be added behind them.
//////////////////////////////////////////////////////////////////////////////

// Bridges the core's send to the wire. Handed to the core in start().
static void shim_netpacket_send(int flags, const void* buf, size_t len, uint16_t client_id) {
	NetLink_send(flags, buf, len, client_id);
}

/* Packets are read off the socket by the netlink worker the moment they land,
 * but they only reach the core through here. Delivering them once per frame is
 * the wrong clock for a serial exchange: a byte that arrived 1ms into a frame
 * waits out the remaining 15ms before the core can see it, and a Gen 1 party
 * trade is hundreds of sequential transactions each paying that toll.
 *
 * The budget is per frame rather than per call, and shared with the frame-top
 * drain, so a core that polls in a tight loop cannot spend the frame delivering
 * packets and never return to the frontend. */
static int netpacket_budget;
static void link_note_delivery(void);

static void deliver_packets(void) {
	uint8_t buf[NETLINK_MAX_DATA];
	size_t len;
	uint16_t from_id = 0;
	while (netpacket_budget > 0 && NetLink_popPacketFrom(buf, sizeof(buf), &len, &from_id)) {
		netpacket_budget--;
		link_note_delivery();
		core_netpacket.receive(buf, len, from_id);
	}
}

/* The core asking to read mid-frame, which is the entire point of the libretro
 * netpacket poll_receive callback.
 *
 * Re-entrancy: a core is permitted to call this from inside its own receive
 * handler, and delivering from there would recurse through the same handler
 * with the next packet. One depth counter makes the nested call a no-op, which
 * is correct rather than merely safe - the outer loop delivers that packet as
 * soon as the handler returns. */
static void shim_netpacket_poll_receive(void) {
	static int in_delivery;
	if (!netpacket_started || in_delivery) return;
	in_delivery = 1;
	/* A core may wait mid-frame for a reply (armGBA's exact link timing
	 * polls until the other's transfer answer lands). If that answer is
	 * queued behind a burst larger than this frame's budget, a hard cap
	 * deadlocks both devices: the frame never ends, so the budget never
	 * refills. Refill a little after a short sleep instead - delivery
	 * stays rate-limited against a busy-polling core, but a waiting one
	 * always makes progress. */
	if (netpacket_budget <= 0) {
		usleep(200);
		netpacket_budget = 16;
	}
	deliver_packets();
	in_delivery = 0;
}

static const char* dual_core_option(const char* key);

static bool shim_environment_answer(unsigned cmd, void* data);

/* Diagnosis, with /tmp/netplay-dump-checks present: every option value the
 * core reads, once per key and value, so two devices' runs can be diffed. */
static bool shim_environment(unsigned cmd, void* data) {
	bool ok = shim_environment_answer(cmd, data);
	/* What the core tells the player (link cores report linking, desyncs and
	 * give-ups this way): into the log too. */
	if (session_active && data) {
		const char* msg = NULL;
		if (cmd == RETRO_ENVIRONMENT_SET_MESSAGE)
			msg = ((const struct retro_message*)data)->msg;
		else if (cmd == RETRO_ENVIRONMENT_SET_MESSAGE_EXT)
			msg = ((const struct retro_message_ext*)data)->msg;
		if (msg && *msg) shim_log("core message: %s\n", msg);
	}
	static int dump = -1;
	if (dump < 0) dump = access(np_tmp_path("netplay-dump-checks"), F_OK) == 0;
	if (dump && cmd != RETRO_ENVIRONMENT_GET_VARIABLE) {
		/* Every other query once per command and answer; for the ones that
		 * return a plain int or bool, the value too. */
		static char seen_cmd[8192];
		char line[96];
		int value = -1;
		if (ok && data && (cmd == RETRO_ENVIRONMENT_GET_AUDIO_VIDEO_ENABLE ||
		                   cmd == RETRO_ENVIRONMENT_GET_INPUT_BITMASKS ||
		                   cmd == RETRO_ENVIRONMENT_GET_FASTFORWARDING ||
		                   cmd == RETRO_ENVIRONMENT_GET_SAVESTATE_CONTEXT ||
		                   cmd == RETRO_ENVIRONMENT_GET_LANGUAGE ||
		                   cmd == RETRO_ENVIRONMENT_GET_CORE_OPTIONS_VERSION ||
		                   cmd == RETRO_ENVIRONMENT_GET_INPUT_MAX_USERS ||
		                   cmd == RETRO_ENVIRONMENT_GET_PREFERRED_HW_RENDER))
			value = *(int*)data;
		snprintf(line, sizeof(line), "|%u:%d:%d|", cmd & 0xffff, ok ? 1 : 0, value);
		if (!strstr(seen_cmd, line) && strlen(seen_cmd) + strlen(line) < sizeof(seen_cmd)) {
			strcat(seen_cmd, line);
			shim_log("env read: cmd %u%s ok=%d value=%d\n", cmd & 0xffff,
			         cmd & RETRO_ENVIRONMENT_EXPERIMENTAL ? " (experimental)" : "", ok ? 1 : 0, value);
		}
	}
	if (dump && cmd == RETRO_ENVIRONMENT_GET_VARIABLE && data) {
		const struct retro_variable* var = data;
		static char seen[16384];
		char line[192];
		snprintf(line, sizeof(line), "|%s=%s|", var->key ? var->key : "?",
		         ok && var->value ? var->value : "(none)");
		if (!strstr(seen, line) && strlen(seen) + strlen(line) < sizeof(seen)) {
			strcat(seen, line);
			shim_log("option read: %s=%s\n", var->key ? var->key : "?",
			         ok && var->value ? var->value : "(none)");
		}
	}
	return ok;
}

static bool shim_environment_answer(unsigned cmd, void* data) {
	if (cmd == RETRO_ENVIRONMENT_SET_NETPACKET_INTERFACE) {
		// Only claim to support this when we can actually back it. With no
		// session armed we forward to the frontend, which says no - so a
		// disarmed launch leaves the core in exactly the state it would be in
		// without the shim, rather than waiting on a session that never starts.
		if (!session_active) {
			return fe_environment ? fe_environment(cmd, data) : false;
		}

		// Answer this ourselves instead of forwarding. A stock minarch returns
		// false here, which makes the core disable link support entirely.
		if (!data) {
			memset(&core_netpacket, 0, sizeof(core_netpacket));
			have_netpacket = 0;
			shim_log("core withdrew its netpacket interface\n");
			return true;
		}

		const struct retro_netpacket_callback* cb = data;
		if (!cb->start || !cb->receive) {
			shim_log("core offered an unusable netpacket interface\n");
			return false;
		}

		core_netpacket = *cb;
		have_netpacket = 1;
		shim_log("core registered netpacket interface (protocol=%s)\n",
		         cb->protocol_version ? cb->protocol_version : "core version");
		return true;
	}

	// Answer forced options ourselves. This replaces the patched minarch's
	// minarch_setCoreOptionValue / forceCoreOptionUpdate: the core simply never
	// sees the frontend's value for a key we are pinning.
	// Track the format so the paused frame can be dimmed correctly.
	if (cmd == RETRO_ENVIRONMENT_SET_PIXEL_FORMAT && data) {
		pixel_format = *(const enum retro_pixel_format*)data;
	}

	if (cmd == RETRO_ENVIRONMENT_GET_VARIABLE && session_active && data) {
		struct retro_variable* var = data;
		char kb[128];
		const char* key = option_key_from_core(var->key, kb, sizeof(kb));
		if (dual_link_mode && key) {
			const char* pinned = dual_core_option(key);
			if (pinned) { var->value = pinned; return true; }
		}
		const char* forced = key ? find_option_override(key) : NULL;
		if (forced) {
			var->value = forced;
			return true;
		}
	}

	/* RetroArch's netplay serializes "specially" (core_serialize_special):
	 * the core sees the rollback-netplay savestate context and fast savestates.
	 * Cores may write different bytes for that context, so the shim answers
	 * the same way around its own serialize calls in a RetroArch session. */
	/* A replayed frame is never shown. Cores known to compute the same game
	 * without drawing are told so (rb_core_skips_video); every other core
	 * gets the frontend's own answer, replay or not - snes9x runs faster
	 * when told and then plays a different game. Audio stays declared on:
	 * for these cores it is emulated state, not output. */
	if (cmd == RETRO_ENVIRONMENT_GET_AUDIO_VIDEO_ENABLE && rb_replaying && rb_skip_video) {
		if (data) *(int*)data = 2;
		return true;
	}

	if (cmd == RETRO_ENVIRONMENT_GET_SAVESTATE_CONTEXT && shim_state_context >= 0) {
		if (data) *(int*)data = shim_state_context;
		return true;
	}
	if (ra_special_state) {
		if (cmd == RETRO_ENVIRONMENT_GET_SAVESTATE_CONTEXT) {
			if (data) *(int*)data = RETRO_SAVESTATE_CONTEXT_ROLLBACK_NETPLAY;
			return true;
		}
		if (cmd == RETRO_ENVIRONMENT_GET_AUDIO_VIDEO_ENABLE) {
			int flags = 0;
			if (!fe_environment || !fe_environment(cmd, &flags)) flags = 3;
			if (data) *(int*)data = flags | 4; /* RETRO_AV_ENABLE_FAST_SAVESTATES */
			return true;
		}
	}

	if (cmd == RETRO_ENVIRONMENT_GET_SAVE_DIRECTORY && guest_save_dir[0] && data) {
		*(const char**)data = guest_save_dir;
		return true;
	}

	if (cmd == RETRO_ENVIRONMENT_GET_TARGET_SAMPLE_RATE && data && core_is_mgba()) {
		unsigned rate = mgba_target_sample_rate();
		if (rate) {
			*(unsigned*)data = rate;
			shim_log("answering mGBA target sample rate: %u\n", rate);
			return true;
		}
	}

	/* RetroArch 1.22.3+ tells a core which netplay client this device is
	 * (0 host, then joiners). armGBA uses it to assign each device its
	 * console in Together mode and to run its netplay save handling.
	 * We are the netplay, so answer it ourselves while a session is
	 * armed; unarmed, forward so the core sees the stock answer. */
	if (cmd == RETRO_ENVIRONMENT_GET_NETPLAY_CLIENT_INDEX && session_active && data) {
		*(unsigned*)data = NetLink_localClientId();
		return true;
	}

	if (cmd == RETRO_ENVIRONMENT_GET_VARIABLE_UPDATE && session_active && data) {
		bool fe_says = fe_environment ? fe_environment(cmd, data) : false;
		if (option_update_pending) {
			option_update_pending = 0;
			*(bool*)data = true;
			return true;
		}
		return fe_says;
	}

	return fe_environment ? fe_environment(cmd, data) : false;
}
