
static void present_paused_frame(unsigned frame_counter, const char* msg);

/* Time the frontend spends inside its own callbacks during one core.run -
 * MinArch scales and flips in video_refresh - so rollback can cost a frame
 * by what the core takes, not by what the screen takes. */
static uint64_t rb_frontend_us;
static uint64_t rb_now_us(void) {
	struct timespec ts;
	clock_gettime(CLOCK_MONOTONIC, &ts);
	return (uint64_t)ts.tv_sec * 1000000u + (uint64_t)ts.tv_nsec / 1000u;
}

static size_t pixel_bytes(void) {
	return pixel_format == RETRO_PIXEL_FORMAT_XRGB8888 ? 4 : 2;
}

static void shim_video_refresh(const void* data, unsigned width, unsigned height, size_t pitch) {
	if (ra_suppress_av) return;
	if (!data && session_active && !netplay_mode) link_held_frames++;
	uint64_t t = rb_active ? rb_now_us() : 0;
	if (data && session_active) {
		size_t need = pitch * height;
		if (need > last_frame_cap) {
			void* grown = realloc(last_frame, need);
			if (grown) { last_frame = grown; last_frame_cap = need; }
		}
		if (last_frame && need <= last_frame_cap && height) {
			/* The last row ends at its pixels, not at the pitch. A paired core
			 * shows one console from a buffer holding both, so the second
			 * console's frame ends a whole console short of pitch * height:
			 * reading that far left the buffer, which glibc forgave and Android
			 * crashed on, at frame 0 for every guest. */
			memcpy(last_frame, data, pitch * (height - 1) + width * pixel_bytes());
			last_frame_w = width;
			last_frame_h = height;
			last_frame_pitch = pitch;
		}
	}
	/* This is an overlay, not a loading pause: core.run() produced the frame
	 * above and continues producing audio/input normally. Start the two-second
	 * clock at the first visible frame so a slow core load cannot consume the
	 * entire notice before there is anything on screen. */
	if (startup_notice[0] && last_frame && last_frame_w && last_frame_h) {
		if (!startup_notice_started.tv_sec)
			gettimeofday(&startup_notice_started, NULL);
		if (elapsed_ms(&startup_notice_started) < STARTUP_NOTICE_MS) {
			present_paused_frame(startup_notice_frame++, startup_notice);
			if (rb_active) rb_frontend_us += rb_now_us() - t;
			return;
		}
		startup_notice[0] = '\0';
	}
	if (fe_video_refresh)
		fe_video_refresh(data, width, height, pitch);
	if (rb_active) rb_frontend_us += rb_now_us() - t;
}

// Whether the frontend has a frame of ours to hold on screen. When it does, a
// short stall can simply present nothing and let that frame stand.
static int have_last_frame(void) {
	return last_frame && last_frame_w && last_frame_h;
}

// Present a dimmed copy of the last frame with a status line and a sweeping
// bar beneath it, both anchored to the bottom so they never cover the action.
//
// A NULL msg re-presents the last frame untouched. That is not the same as
// returning without presenting: skipping fe_video_refresh entirely does not
// leave the previous frame on screen - it leaves whatever the frontend last
// had, which is how a pre-first-frame stall produced a black screen. During a
// burst of short stalls that alternation between real frames and nothing is
// visible as flicker, so a stalled frame must still hand the frontend
// something, even when there is nothing new to say.
static void present_paused_frame(unsigned frame_counter, const char* msg) {
	if (!fe_video_refresh) return;

	// Nothing to overlay: hand back the frame we already have, no copy, no dim.
	// This runs at frame rate during a stall burst, so it stays cheap.
	if (!msg && have_last_frame()) {
		fe_video_refresh(last_frame, last_frame_w, last_frame_h, last_frame_pitch);
		return;
	}

	unsigned fw    = last_frame_w;
	unsigned fh    = last_frame_h;
	size_t   fpitch = last_frame_pitch;
	int      have_last = have_last_frame();

	// Shared-screen netplay gates ahead of the first core.run(), so there is no
	// last frame precisely when the waiting message matters most. Presenting
	// nothing leaves the frontend on a black screen with no explanation - which
	// is indistinguishable from a hang, and was exactly that on device. Fall
	// back to a black frame in the core's own geometry.
	if (!have_last) {
		fw     = av_base_width;
		fh     = av_base_height;
		fpitch = (size_t)fw * pixel_bytes();
		if (!fw || !fh) return;   // av_info not seen yet; nothing sane to draw
	}

	static void*  scratch;
	static size_t scratch_cap;
	size_t need = fpitch * fh;
	if (need > scratch_cap) {
		void* grown = realloc(scratch, need);
		if (!grown) return;
		scratch = grown;
		scratch_cap = need;
	}
	if (have_last) memcpy(scratch, last_frame, need);
	else           memset(scratch, 0, need);

	OVL_Target t = {
		.pixels = scratch,
		.width  = fw,
		.height = fh,
		.pitch  = fpitch,
		.format = (OVL_Format)pixel_format,
	};
	// Dimming an already-black frame is a no-op, so this stays unconditional.
	OVL_dim(&t);

	// No message and no frame yet (a stall before the first core.run): the
	// black frame alone, rather than wrapping no text.
	if (!msg) {
		fe_video_refresh(scratch, fw, fh, fpitch);
		return;
	}

	const char* MSG = msg;

	int scale = (fw >= 480) ? 2 : 1;
	// Separate margins: the bottom one is visual breathing room, the side one
	// only decides wrapping. Keeping the sides tight lets a GBA fit the message
	// on one line - it is 233px against a 240px screen.
	int margin_y = 4 * scale;
	int margin_x = 2 * scale;
	int avail    = (int)fw - margin_x * 2;

	char lines[4][OVL_MAX_LINE];
	int  nlines = OVL_wrap(MSG, scale, avail, lines, 4);
	if (nlines <= 0) return;

	int line_h = OVL_GLYPH_H * scale;
	int leading = 2 * scale;
	int bar_h  = 2 * scale;
	int gap    = 3 * scale;

	int block_h = nlines * line_h + (nlines - 1) * leading + gap + bar_h;
	int top     = (int)fh - margin_y - block_h;
	if (top < 0) top = 0;

	// Centre on ink, not advance width, so a line ending in '.' is not pushed
	// left by the blank columns a period reserves.
	int widest = 0, widest_x = 0;
	for (int i = 0; i < nlines; i++) {
		int bearing, ink = OVL_textInk(lines[i], scale, &bearing);
		if (ink > widest) {
			widest = ink;
			widest_x = ((int)fw - ink) / 2;
		}
	}
	if (widest_x < 0) widest_x = 0;

	int y = top;
	for (int i = 0; i < nlines; i++) {
		int bearing, ink = OVL_textInk(lines[i], scale, &bearing);
		int x = ((int)fw - ink) / 2 - bearing;
		if (x < 0) x = 0;
		OVL_drawText(&t, x, y, lines[i], scale);
		y += line_h + leading;
	}

	// The sweep sits directly beneath the text and spans the same width, so the
	// two read as one element rather than unrelated marks.
	int track_x = widest_x;
	int span = widest / 4 ? widest / 4 : 1;
	int head = (int)((frame_counter * 2) % (unsigned)(widest + span));
	int from = head > span ? head - span : 0;
	int to   = head < widest ? head : widest;

	if (to > from)
		OVL_fillRect(&t, track_x + from, top + block_h - bar_h, to - from, bar_h);

	fe_video_refresh(scratch, fw, fh, fpitch);
}

// Silence for one frame. Without it the frontend's audio buffer drains and
// crackles, which sounds like a fault rather than a pause.
static void present_paused_audio(void) {
	if (!fe_audio_sample_batch || av_fps <= 0.0) return;
	size_t frames = (size_t)(av_sample_rate / av_fps);
	if (!frames || frames > 4096) return;
	static int16_t silence[4096 * 2];
	fe_audio_sample_batch(silence, frames);
}

static void shim_audio_sample(int16_t left, int16_t right) {
	if (ra_suppress_av || core_priming) return;
	if (fe_audio_sample) fe_audio_sample(left, right);
}

static size_t shim_audio_sample_batch(const int16_t* data, size_t frames) {
	if (ra_suppress_av || core_priming) return frames;
	if (!fe_audio_sample_batch) return 0;
	uint64_t t = rb_active ? rb_now_us() : 0;
	size_t done = fe_audio_sample_batch(data, frames);
	if (rb_active) rb_frontend_us += rb_now_us() - t;
	return done;
}

static void shim_input_poll(void) {
	/* A replayed frame is not a frontend frame: polling for each one would
	 * consume button edges the frontend watches for (its menu key). */
	if (ra_suppress_av) return;
	if (fe_input_poll) fe_input_poll();
}

static uint32_t sample_local_analog(void) {
	if (!analog_on || !fe_input_state) return 0;
	uint32_t packed = 0;
	for (unsigned i = 0; i < 4; i++) {
		int16_t v = fe_input_state(0, RETRO_DEVICE_ANALOG, i / 2, i % 2);
		packed |= (uint32_t)(uint8_t)(int8_t)(v >> 8) << (8 * i);
	}
	static int told;
	if (packed && !told) {
		told = 1;
		shim_log("this device's stick moved (%08x)\n", packed);
	}
	return packed;
}

static int16_t analog_axis(uint32_t packed, unsigned index, unsigned id) {
	int v = (int8_t)(uint8_t)(packed >> (8 * (index * 2 + id))) * 258;
	return (int16_t)(v < -32768 ? -32768 : v > 32767 ? 32767 : v);
}

static unsigned mirror_p2_port;   /* 0-based libretro port that also carries player 2, or 0 */

static int16_t shim_input_state(unsigned port, unsigned device, unsigned index, unsigned id) {
	/* Priming frames run before the first sync on each device alone: neutral
	 * input, so neither side's buttons reach a frame the other did not run. */
	if (core_priming) return 0;
	if (dual_link_mode && (dual_bootstrapped || solo_mode) &&
	    device == RETRO_DEVICE_JOYPAD && index == 0 && port < 2) {
		uint32_t buttons = port == dual_local_console
		                 ? dual_primary_buttons : dual_shadow_buttons;
		if (id == RETRO_DEVICE_ID_JOYPAD_MASK) return (int16_t)buttons;
		return (buttons >> id) & 1;
	}
	/* A port that also carries player 2 (the core's controller 2 when a game
	 * leaves the four-player adapter off). */
	if (mirror_p2_port && port == mirror_p2_port && netplay_mode && !dual_link_mode) port = 1;
	// Shared-screen netplay drives all active player ports from the synced buffers.
	if (netplay_mode && netplay_synced && device == RETRO_DEVICE_JOYPAD && index == 0 && port < roster.players) {
		uint32_t b = frame_buttons[port];
		if (id == RETRO_DEVICE_ID_JOYPAD_MASK) return (int16_t)b;
		return (b >> id) & 1;
	}
	/* Anything else the synced buffers do not carry - analog sticks, other
	 * ports, pointers - would be each device's own frontend talking: the
	 * host's local stick, the guest's local stick on the wrong port, whatever
	 * resting value a frontend reports. A core that reads it (PCSX-ReARMed with
	 * the DualShock in analog mode, every frame) then runs different input on
	 * each side, and CTR between a NextUI and a spruce Brick desynced at every
	 * check from identical cores and options (2026-11-14). Neutral on both
	 * sides is the same on both sides. */
	/* The sticks themselves, when the session carries them (NPF_ANALOG):
	 * each player's from the synced input, the same on all devices. */
	if (netplay_mode && netplay_synced && !dual_link_mode && port < roster.players &&
	    (device & RETRO_DEVICE_MASK) == RETRO_DEVICE_ANALOG &&
	    index <= RETRO_DEVICE_INDEX_ANALOG_RIGHT && id <= RETRO_DEVICE_ID_ANALOG_Y) {
		int16_t v = analog_axis(frame_analog[port], index, id);
		static int told[NETLINK_MAX_PLAYERS];
		if (v && !told[port]) {
			told[port] = 1;
			shim_log("core read player %u's stick moved\n", port + 1);
		}
		return v;
	}
	if (netplay_mode && netplay_synced && !dual_link_mode) return 0;
	return fe_input_state ? fe_input_state(port, device, index, id) : 0;
}

//////////////////////////////////////////////////////////////////////////////
// libretro entry points
//////////////////////////////////////////////////////////////////////////////

void retro_set_environment(retro_environment_t cb) {
	fe_environment = cb;
	ensure_loaded();
	core.set_environment(shim_environment);
}

void retro_set_video_refresh(retro_video_refresh_t cb) {
	fe_video_refresh = cb;
	ensure_loaded();
	core.set_video_refresh(shim_video_refresh);
}

void retro_set_audio_sample(retro_audio_sample_t cb) {
	fe_audio_sample = cb;
	ensure_loaded();
	core.set_audio_sample(shim_audio_sample);
}

void retro_set_audio_sample_batch(retro_audio_sample_batch_t cb) {
	fe_audio_sample_batch = cb;
	ensure_loaded();
	core.set_audio_sample_batch(shim_audio_sample_batch);
}

void retro_set_input_poll(retro_input_poll_t cb) {
	fe_input_poll = cb;
	ensure_loaded();
	core.set_input_poll(shim_input_poll);
}

void retro_set_input_state(retro_input_state_t cb) {
	fe_input_state = cb;
	ensure_loaded();
	core.set_input_state(shim_input_state);
}

void retro_init(void) {
	ensure_loaded();
	{
		const char* th = getenv("NETPLAY_TEST_HOOKS");
		test_hooks_enabled = th && th[0] && strcmp(th, "0") != 0;
	}
	// Before the core's own init, so link-capable cores see a ready transport.
	if (session_active && !ra_mode) NetLink_start();
	core.init();
}

void retro_deinit(void) {
	if (!core.handle) return;

	// Tell the core the session is over before it tears itself down, otherwise
	// it deinits holding a netpacket interface it thinks is still live.
	if (netplay_mode) {
		netplay_synced = 0;
		input_scheduled = 0;
		last_scheduled = 0;
		NetLink_resetSync();
	}

	if (netpacket_started) {
		if (core_netpacket.disconnected) core_netpacket.disconnected(NetLink_remoteClientId());
		if (core_netpacket.stop)         core_netpacket.stop();
		netpacket_started = 0;
	}
	if (session_active && !ra_mode) NetLink_stop();
	if (ra_mode) RaProto_stop();
	checkpoint_writer_stop();
	if (guest_save_dir[0]) {
		/* Core-managed saves on the guest are volatile by design; nothing
		 * reads them once the game has ended. */
		remove_tree(guest_save_dir);
		guest_save_dir[0] = '\0';
	}
	free(checkpoint_candidate);
	checkpoint_candidate = NULL;
	checkpoint_candidate_len = 0;
	free(dual_own_rom);
	dual_own_rom = NULL;
	dual_own_rom_len = 0;
	free(dual_hash_buf);
	dual_hash_buf = NULL;
	dual_hash_buf_len = 0;
	cpu_restore();
	core.deinit();
}

unsigned retro_api_version(void) {
	ensure_loaded();
	return core.api_version();
}

void retro_get_system_info(struct retro_system_info* info) {
	ensure_loaded();
	// Verbatim: minarch reads valid_extensions and need_fullpath from here.
	core.get_system_info(info);
}

void retro_get_system_av_info(struct retro_system_av_info* info) {
	ensure_loaded();
	core.get_system_av_info(info);
	if (info->timing.fps > 0.0)         av_fps = info->timing.fps;
	if (info->timing.sample_rate > 0.0) av_sample_rate = info->timing.sample_rate;
	if (info->geometry.base_width)      av_base_width  = info->geometry.base_width;
	if (info->geometry.base_height)     av_base_height = info->geometry.base_height;
}

/* Shared screen emulates one console on both devices, so the controllers
 * plugged into it must be the same too. Frontends choose them on their own:
 * NextUI's minarch plugs a DualShock into PCSX-ReARMed, spruce's RetroArch
 * leaves the standard pad, and a game that probes the pad then runs
 * differently. The synced input carries buttons only (analog reads neutral),
 * so both players get the standard pad, whatever either frontend asks for. */
static bool same_controllers(void) {
	return session_active && netplay_mode && !ra_mode && !dual_link_mode;
}

static bool controllers_fixed;

static void force_same_controllers(void) {
	if (!same_controllers() || !core.set_controller_port_device) return;
	/* Every player's port (the session's count; the roster takes it again at
	 * the handshake, after load). */
	unsigned players = NetLink_maxPlayers();
	if (players < 2) players = 2;
	if (players > NETLINK_MAX_PLAYERS) players = NETLINK_MAX_PLAYERS;
	const CoreProfile* p = core_profile();
	unsigned device_3p = p && p->device_3p ? p->device_3p : RETRO_DEVICE_JOYPAD;
	for (unsigned port = 0; port < players; port++)
		core.set_controller_port_device(port, port >= 2 ? device_3p : RETRO_DEVICE_JOYPAD);
	mirror_p2_port = 0;
	if (players > 2 && p && p->mirror_p2 > players) {
		mirror_p2_port = p->mirror_p2 - 1;
		core.set_controller_port_device(mirror_p2_port, RETRO_DEVICE_JOYPAD);
		shim_log("%s: port %u carries player 2 too (for games without the adapter)\n", p->label, p->mirror_p2);
	}
	if (players > 2 && device_3p != RETRO_DEVICE_JOYPAD)
		shim_log("%s: ports 3-%u take device %u (its four-player adapter)\n", p->label, players, device_3p);
	controllers_fixed = true;
	shim_log("all %u players use the standard pad on ports 1-%u (shared screen)\n", players, players);
}

void retro_set_controller_port_device(unsigned port, unsigned device) {
	if (!core.handle) return;
	/* Ports beyond the players (two, or the session's 3-4) are the core's own
	 * default on both sides:
	 * the synced input never reaches them, and a frontend's choice there is
	 * local. Taking it would be worse than useless - PCSX-ReARMed's load_game
	 * makes all 8 ports standard pads, and RetroArch then sets ports 3-8 on a
	 * spruce guest only. Any change calls padChanged(), whose replug timer
	 * the savestate does not carry, so the guest's first pad poll after the
	 * sync read "no controller" and CTR desynced at frame 129 of every
	 * NextUI-spruce session (2026-11-14). */
	unsigned players = NetLink_maxPlayers();
	if (players < 2) players = 2;
	if (same_controllers() && port >= players) {
		shim_log("frontend asked for device %u on port %u; kept the core's default\n",
		         device, port + 1);
		return;
	}
	if (same_controllers() && port < players) {
		/* Once the game is loaded, the pads stay as set. Even a request for
		 * the pad already plugged in makes PCSX-ReARMed reinitialise it, and
		 * a frontend sends one whenever a joypad is (re)connected - on one
		 * device only, and at any frame. */
		if (controllers_fixed) {
			shim_log("frontend asked for device %u on port %u during the session; ignored\n",
			         device, port + 1);
			return;
		}
		device = RETRO_DEVICE_JOYPAD;
	}
	core.set_controller_port_device(port, device);
}

void retro_reset(void) {
	if (!core.handle) return;
	if (dual_link_mode && !solo_mode) {
		if (!dual_bootstrapped || !core.dual_reset_console) {
			show_runtime_notice("Reset unavailable while synchronizing.");
			return;
		}
		dual_reset_pending = 1;
		show_runtime_notice("Resetting this linked console...");
		shim_log("queued reset for logical console %c\n", dual_local_console ? 'B' : 'A');
		return;
	}
	if (session_active && ra_mode && !solo_mode) {
		if (NetLink_getRole() != NETLINK_ROLE_HOST) {
			show_runtime_notice("Only the host can reset.");
			return;
		}
		/* Resetting is a new authoritative state for the client, sent at
		 * the frame-stream point like any other (see ra_host_send_state). */
		ra_reset_pending = 1;
		return;
	}
	if (session_active && netplay_mode && !solo_mode) {
		if (NetLink_getRole() != NETLINK_ROLE_HOST) {
			show_runtime_notice("Only the host can reset shared-screen play.");
			shim_log("guest reset rejected during shared-screen netplay\n");
			return;
		}
		if (!netplay_synced || recovery_phase != RECOVERY_IDLE || recovery_failed) {
			show_runtime_notice("Reset unavailable while synchronizing.");
			shim_log("host reset rejected while synchronization is active\n");
			return;
		}
		host_reset_pending = 1;
		shim_log("host reset queued for an authoritative frame-boundary transaction\n");
		return;
	}
	/* Link play represents independent consoles, and a shared-screen process
	 * that explicitly continued solo is independent for the rest of its life. */
	core.reset();
}
