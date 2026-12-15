static struct timeval stat_since;

// No session file -> pure passthrough. Read once at load; the launcher decides
// whether a session is armed before minarch ever starts.
static int session_active = 0;
/* Opt-in /tmp/netplay-test-* trigger files (NETPLAY_TEST_HOOKS=1). Off by
 * default so live play never polls the filesystem from the frame loop. */
static int test_hooks_enabled = 0;
/* Core-managed auxiliary saves (memory cards, high scores, etc.) bypass
 * RETRO_MEMORY_SAVE_RAM. A shared-screen guest sees a fresh process-local
 * directory in /tmp so those files can function during play but never touch
 * the user's persistent save tree. */
static char guest_save_dir[256];
static char startup_notice[96];
static struct timeval startup_notice_started;
static unsigned startup_notice_frame;

//////////////////////////////////////////////////////////////////////////////
// CPU frequency
//
// A paired session emulates two consoles per device, and on the A30 that was
// being done at 648MHz of an available 1344MHz. NextUI's default CPU Speed is
// "Auto", which on my282 means the conservative governor with up_threshold=80
// over a 10ms window - and a frame-paced emulator never looks busy to that. It
// computes for two or three milliseconds and then waits for the next frame, so
// measured load sits near 12-20% and the governor stays at its floor
// indefinitely. Under four full-load spinners the same device ramps to 1344MHz
// in about two seconds, so the headroom is real; nothing in a well-behaved
// emulator ever asks for it.
//
// So the frequency is pinned here rather than left to a heuristic that is
// measuring the wrong thing. Doing it through the frontend's own core option
// would not work: minarch applies minarch_cpu_speed after the core is loaded,
// so anything set earlier is overwritten. This runs from the frame loop, after
// that has happened, and re-asserts periodically in case a menu round trip
// puts it back.
//
// Only for an armed session, and restored at teardown - a device left pinned
// after play would quietly cost battery for the rest of the day.
//////////////////////////////////////////////////////////////////////////////

#define CPU_MAX_POLICIES 8

static struct {
	char path[160];
	char governor[32];
	char min_freq[32];
} cpu_saved[CPU_MAX_POLICIES];
static int cpu_saved_count;
static int cpu_pin_failed;

static const char* cpufreq_root(void) {
	const char* root = getenv("NETPLAY_CPUFREQ_ROOT");
	return root && root[0] ? root : "/sys/devices/system/cpu";
}

/* The saved settings, also on disk. cpu_restore() only runs on a clean
 * retro_deinit; if minarch crashes, the launcher wrapper replays this file
 * after the process exits so the device is not left pinned. */
static const char* cpu_record_path(void) {
	const char* path = getenv("NETPLAY_CPU_RECORD");
	return path && path[0] ? path : "/tmp/netplay-cpu-restore";
}

static void cpu_write_record(void) {
	char tmp[256];
	snprintf(tmp, sizeof(tmp), "%s.tmp", cpu_record_path());
	FILE* f = fopen(tmp, "w");
	if (!f) return;
	for (int i = 0; i < cpu_saved_count && i < CPU_MAX_POLICIES; i++)
		fprintf(f, "%s %s %s\n", cpu_saved[i].path, cpu_saved[i].governor,
		        cpu_saved[i].min_freq);
	if (fclose(f) == 0) rename(tmp, cpu_record_path());
	else remove(tmp);
}

static bool cpu_policy_path(char* out, size_t out_size,
                            const char* policy, const char* leaf) {
	size_t base_len = strnlen(policy, sizeof(cpu_saved[0].path));
	size_t leaf_len = strlen(leaf);
	if (base_len == sizeof(cpu_saved[0].path) || base_len + 1 + leaf_len + 1 > out_size)
		return false;
	memcpy(out, policy, base_len);
	out[base_len] = '/';
	memcpy(out + base_len + 1, leaf, leaf_len + 1);
	return true;
}

static bool read_line_file(const char* path, char* out, size_t len) {
	FILE* f = fopen(path, "r");
	if (!f) return false;
	bool ok = fgets(out, (int)len, f) != NULL;
	fclose(f);
	if (!ok) return false;
	char* nl = strpbrk(out, "\r\n");
	if (nl) *nl = '\0';
	return out[0] != '\0';
}

static bool write_line_file(const char* path, const char* value) {
	/* These are commonly 0444 even for root, which is why NextUI's own
	 * PLAT_setCPUSpeed widens them before writing. */
	struct stat info;
	if (stat(path, &info) == 0 && !(info.st_mode & S_IWUSR))
		chmod(path, (info.st_mode & 0777) | S_IWUSR);
	FILE* f = fopen(path, "w");
	if (!f) return false;
	bool ok = fputs(value, f) >= 0;
	if (fclose(f) != 0) ok = false;
	return ok;
}

/* Pin every policy to its own maximum. Idempotent: safe to call repeatedly,
 * and only reports once. */
static void cpu_pin_performance(void) {
	if (cpu_pin_failed) return;

	const bool first = cpu_saved_count == 0;
	int pinned = 0;
	for (int i = 0; i < CPU_MAX_POLICIES; i++) {
		char dir[128], path[192], value[32], maxfreq[32];
		snprintf(dir, sizeof(dir), "%s/cpu%d/cpufreq", cpufreq_root(), i);
		snprintf(path, sizeof(path), "%s/scaling_governor", dir);
		if (!read_line_file(path, value, sizeof(value))) continue;

		/* cpuN/cpufreq is a link to the policy that drives it, and CPUs in
		 * one cluster share one (spruce's Brick: cpu0-3 are policy0). Pin
		 * and record each policy once: recording an alias after the first
		 * write saved "performance" as its original, and restoring it
		 * afterwards left the device pinned. */
		char real[PATH_MAX];
		if (realpath(dir, real) && strlen(real) < sizeof(dir)) {
			bool seen = false;
			for (int j = 0; j < i && !seen; j++) {
				char other[128], other_real[PATH_MAX];
				snprintf(other, sizeof(other), "%s/cpu%d/cpufreq", cpufreq_root(), j);
				seen = realpath(other, other_real) && !strcmp(real, other_real);
			}
			if (seen) continue;
			memcpy(dir, real, strlen(real) + 1);   /* length checked above */
			snprintf(path, sizeof(path), "%s/scaling_governor", dir);
		}

		if (first) {
			snprintf(cpu_saved[cpu_saved_count].path, sizeof(cpu_saved[0].path), "%s", dir);
			snprintf(cpu_saved[cpu_saved_count].governor,
			         sizeof(cpu_saved[0].governor), "%s", value);
			char minpath[192];
			snprintf(minpath, sizeof(minpath), "%s/scaling_min_freq", dir);
			if (!read_line_file(minpath, cpu_saved[cpu_saved_count].min_freq,
			                    sizeof(cpu_saved[0].min_freq)))
				cpu_saved[cpu_saved_count].min_freq[0] = '\0';
			cpu_saved_count++;
		}

		if (!strcmp(value, "performance")) { pinned++; continue; }

		/* Raise the floor as well as the governor. On a kernel that refuses an
		 * unknown governor the floor alone still buys most of the difference. */
		char maxpath[192], minpath[192];
		snprintf(maxpath, sizeof(maxpath), "%s/scaling_max_freq", dir);
		snprintf(minpath, sizeof(minpath), "%s/scaling_min_freq", dir);
		if (read_line_file(maxpath, maxfreq, sizeof(maxfreq)))
			write_line_file(minpath, maxfreq);
		if (write_line_file(path, "performance")) pinned++;
	}

	if (first) {
		if (!cpu_saved_count) {
			cpu_pin_failed = 1;
			shim_log("no cpufreq policies under %s; leaving CPU scaling alone\n",
			         cpufreq_root());
			return;
		}
		cpu_write_record();
		char now[32] = "?";
		char path[192];
		snprintf(path, sizeof(path), "%s/scaling_governor", cpu_saved[0].path);
		read_line_file(path, now, sizeof(now));
		shim_log("pinned %d of %d CPU policies to performance (was '%s', now '%s')\n",
		         pinned, cpu_saved_count, cpu_saved[0].governor, now);
	}
}

static void cpu_restore(void) {
	/* Keep the array bound explicit here. cpu_saved_count is populated by the
	 * bounded discovery loop, but stating that invariant in this consumer also
	 * prevents a corrupted count from walking adjacent saved paths. */
	int restore_count = cpu_saved_count;
	if (restore_count > CPU_MAX_POLICIES) restore_count = CPU_MAX_POLICIES;
	for (int i = 0; i < restore_count; i++) {
		char path[192];
		if (cpu_policy_path(path, sizeof(path), cpu_saved[i].path, "scaling_governor"))
			write_line_file(path, cpu_saved[i].governor);
		if (cpu_saved[i].min_freq[0]) {
			if (cpu_policy_path(path, sizeof(path), cpu_saved[i].path, "scaling_min_freq"))
				write_line_file(path, cpu_saved[i].min_freq);
		}
	}
	if (restore_count) {
		shim_log("restored CPU scaling to '%s'\n", cpu_saved[0].governor);
		remove(cpu_record_path());
	}
	cpu_saved_count = 0;
}

static void show_runtime_notice(const char* message) {
	snprintf(startup_notice, sizeof(startup_notice), "%s", message ? message : "");
	startup_notice_started.tv_sec = startup_notice_started.tv_usec = 0;
	startup_notice_frame = 0;
}

// Core options forced by the session, as `option.<key>=<value>` lines. gpSP's
// link emulation is per-game (gpsp_serial: mul_poke, mul_aw1, mul_aw2, rfu) and
// gambatte encodes a peer IP as twelve single-digit options, so the cap is not
// merely generous - it has to hold a whole address plus mode and port.
// does nothing on "auto" for a game it does not recognise, so a link session has
// to be able to pin it - and both peers must agree.
/* A RetroArch peer's .opt file sets every option a core has: fceumm has 31. */
#define MAX_OPTION_OVERRIDES 96
static struct { char key[64]; char value[64]; } option_override[MAX_OPTION_OVERRIDES];
static int option_override_count = 0;
static int option_update_pending = 0;
/* The guest's core changed options on a frame the host ran without that change:
 * see request_options_resync. */
static int options_resync_pending;

/* Core options that change emulated state. Both devices run the same core
 * build, but each firmware starts it with its own defaults (NextUI's paks set
 * fceumm's sound quality High, spruce's .opt files Low) and players change
 * them, so a session runs the host's value of each of these on both devices.
 * This is a starting list: every difference measured between NextUI's and
 * spruce's defaults (docs/analysis/core-options.md), plus options that plainly
 * change emulation - region, clocks, hardware model, controller types, memory
 * fill. Options left off (video, palettes, threading, frameskip) stay each
 * device's own. Add to it as testing finds more. */
static const char* const host_decided_options[] = {
	"fceumm_region", "fceumm_ramstate", "fceumm_overclocking",
	"fceumm_sndquality", "fceumm_sndvolume", "fceumm_sndlowpass",
	"fceumm_sndstereodelay", "fceumm_swapduty",
	"fceumm_apu_1", "fceumm_apu_2", "fceumm_apu_3", "fceumm_apu_4", "fceumm_apu_5",
	"fceumm_turbo_enable", "fceumm_turbo_delay", "fceumm_zapper_mode",
	"fceumm_arkanoid_mode", "fceumm_up_down_allowed",
	"picodrive_region", "picodrive_smstype", "picodrive_smsmapper",
	"picodrive_smsfm", "picodrive_ramcart", "picodrive_overclk68k",
	"picodrive_input1", "picodrive_input2",
	"snes9x_region", "snes9x_overclock_superfx", "snes9x_overclock_cycles",
	"snes9x_randomize_memory", "snes9x_block_invalid_vram_access",
	"snes9x_echo_buffer_hack", "snes9x_up_down_allowed",
	"supafaust_region", "supafaust_frame_begin_vblank", "supafaust_run_ahead",
	"supafaust_multitap", "supafaust_cx4_clock_rate",
	"supafaust_superfx_clock_rate", "supafaust_superfx_icache",
	"pcsx_rearmed_region", "pcsx_rearmed_psxclock", "pcsx_rearmed_drc",
	"pcsx_rearmed_icache_emulation", "pcsx_rearmed_exception_emulation",
	"pcsx_rearmed_nocompathacks", "pcsx_rearmed_nosmccheck",
	"pcsx_rearmed_gteregsunneeded", "pcsx_rearmed_nogteflags",
	"pcsx_rearmed_nostalls", "pcsx_rearmed_cd_readahead", "pcsx_rearmed_cd_turbo",
	"pcsx_rearmed_memcard2", "pcsx_rearmed_multitap",
	"pcsx_rearmed_analog_axis_modifier", "pcsx_rearmed_analog_combo",
	"pcsx_rearmed_input_sensitivity",
	/* The SPU writes its voice output back into SPU RAM (the capture
	 * buffers), so this is emulation, not just sound: NextUI's simple
	 * against spruce's gaussian desynced Crash Team Racing at every check. */
	"pcsx_rearmed_spu_interpolation",
	/* Reverb's work area is SPU RAM too, and dithering changes what the GPU
	 * writes to VRAM: a Mini Flip (reverb off, dithering off) against spruce's
	 * RG35XXH (both on) desynced CTR every 900 frames. */
	"pcsx_rearmed_spu_reverb", "pcsx_rearmed_dithering",
	"gambatte_gb_hwmode", "gambatte_up_down_allowed", "gambatte_turbo_period",
	"gpsp_boot_mode", "gpsp_rtc", "gpsp_rtc_time_source", "gpsp_turbo_period",
	"mgba_gb_model", "mgba_idle_optimization", "mgba_allow_opposing_directions",
	"mgba_solar_sensor_level", "mgba_force_gbp",
	"armgba_link_mode", "armgba_link_players", "armgba_link_port",
	"armgba_gb_link_port", "armgba_gb_link_timing", "armgba_gb_model",
	"armgba_cpu_clock", "armgba_clock_source", "armgba_clock_speed",
	"genesis_plus_gx_system_hw", "genesis_plus_gx_region_detect",
	"genesis_plus_gx_vdp_mode", "genesis_plus_gx_force_dtack",
	"genesis_plus_gx_addr_error", "genesis_plus_gx_overclock",
	"genesis_plus_gx_no_sprite_limit", "genesis_plus_gx_enhanced_vscroll",
	"genesis_plus_gx_enhanced_vscroll_limit", "genesis_plus_gx_ym2413",
	"genesis_plus_gx_ym2413_core", "genesis_plus_gx_ym2612",
	"genesis_plus_gx_lock_on", "genesis_plus_gx_add_on", "genesis_plus_gx_cart_size",
	"genesis_plus_gx_gg_extra", "genesis_plus_gx_cd_latency",
	"genesis_plus_gx_cart_bram", "genesis_plus_gx_system_bram",
	"gearsystem_system", "gearsystem_region", "gearsystem_mapper",
	"gearsystem_timing", "gearsystem_ym2413", "gearsystem_glasses",
	"gearsystem_up_down_allowed",
	/* armN64 1.5. Emulation: memory size, CPU/RSP timing and the graphics
	 * microcode. Expansion Pak alone changed the state size (5.8 against 14.3
	 * MB on two spruce Bricks, 2026-11-30). */
	"armn64_accuracy", "armn64_expansion", "armn64_hle_timing", "armn64_overclock",
	"armn64_gfx_rsp", "armn64_rsp_thread", "armn64_frameskip",
	/* Its renderers draw into RDRAM, which the game reads back (screen
	 * copies, blurs), so what they draw is emulation here, not just video.
	 * GL is "not exact" by the core's own description. Renderer Threads stay
	 * each device's own: 1.5 keeps them exact. */
	"armn64_renderer", "armn64_gl_fb_effects", "armn64_resolution",
	"armn64_gl_scaling", "armn64_gl_seal", "armn64_gl_shaders", "armn64_widescreen",
	/* Each device runs both players' synced buttons through the core's own
	 * mapping, so the mapping has to be the same on both. */
	"armn64_control_swap", "armn64_face_c", "armn64_dual_controller",
	"armn64_stick_deadzone", "armn64_stick_gate", "armn64_stick_sensitivity",
	"armn64_cheat_button", "armn64_cheat_game",
	"armn64_pak1", "armn64_pak2", "armn64_pak3", "armn64_pak4",
	"armn64_pak1_card", "armn64_pak2_card", "armn64_pak3_card", "armn64_pak4_card",
	/* ParaLLEl N64: the CPU core, RSP and graphics plugins and their timing
	 * are emulation (its renderers draw into RDRAM, which games read back,
	 * as armN64's do), and so are the 64DD, the paks and the stick mapping.
	 * Filtering, aspect, overscan and buffering stay each device's own. */
	"parallel-n64-cpucore", "parallel-n64-rspplugin", "parallel-n64-gfxplugin",
	"parallel-n64-gfxplugin-accuracy", "parallel-n64-angrylion-sync",
	"parallel-n64-screensize", "parallel-n64-virefresh", "parallel-n64-framerate",
	"parallel-n64-bufferswap", "parallel-n64-dithering",
	"parallel-n64-64dd-hardware", "parallel-n64-boot-device",
	"parallel-n64-pak1", "parallel-n64-pak2", "parallel-n64-pak3", "parallel-n64-pak4",
	"parallel-n64-alt-map", "parallel-n64-astick-deadzone", "parallel-n64-astick-sensitivity",
};

static bool option_is_host_decided(const char* key) {
	for (size_t i = 0; i < sizeof(host_decided_options) / sizeof(host_decided_options[0]); i++)
		if (!strcmp(host_decided_options[i], key)) return true;
	return false;
}

/* Options that make a core load a file one device may not have - a console
 * BIOS, a boot ROM, the Game Genie ROM. Nothing guarantees both devices hold
 * the same files, and a core that finds one runs different code from one that
 * does not, so every Netplay session runs the built-in alternative on both
 * sides. A RetroArch peer is the exception: it cannot be told, so those
 * sessions keep running its values (ra_apply_peer_options). */
static const struct { const char* key; const char* value; } builtin_firmware_options[] = {
	{ "gpsp_bios",              "builtin"  },
	{ "armgba_bios",            "open-source" },
	{ "mgba_use_bios",          "OFF"      },
	{ "gambatte_gb_bootloader", "disabled" },
	{ "pcsx_rearmed_bios",      "HLE"      },
	{ "fceumm_game_genie",      "disabled" },
	{ "genesis_plus_gx_bios",   "disabled" },
	{ "gearsystem_bios_sms",    "Disabled" },
	{ "gearsystem_bios_gg",     "Disabled" },
};

/* Replaces an existing override rather than adding a second one, which
 * find_option_override would never reach. */
static bool set_option_override(const char* key, const char* value) {
	int i;
	for (i = 0; i < option_override_count; i++)
		if (!strcmp(option_override[i].key, key)) break;
	if (i == option_override_count) {
		if (option_override_count >= MAX_OPTION_OVERRIDES) return false;
		option_override_count++;
	}
	snprintf(option_override[i].key, sizeof(option_override[0].key), "%s", key);
	snprintf(option_override[i].value, sizeof(option_override[0].value), "%s", value);
	option_update_pending = 1;
	return true;
}

/* Options a Netplay session sets for speed rather than agreement. armN64 on
 * the GL renderer runs a 2P Mario Kart 64 race at ~33 fps on a Brick and on
 * Vulkan at ~55-59 (2026-12-01), and spruce's .opt ships GL. A core without
 * the key never asks for it, so the override is harmless elsewhere. */
static const struct { const char* key; const char* value; } builtin_session_options[] = {
	{ "armn64_renderer", "vulkan" },
};

static void force_builtin_firmware(void) {
	for (size_t i = 0; i < sizeof(builtin_firmware_options) / sizeof(builtin_firmware_options[0]); i++)
		set_option_override(builtin_firmware_options[i].key, builtin_firmware_options[i].value);
	for (size_t i = 0; i < sizeof(builtin_session_options) / sizeof(builtin_session_options[0]); i++)
		set_option_override(builtin_session_options[i].key, builtin_session_options[i].value);
	shim_log("session runs built-in firmware: gpSP BIOS, armGBA BIOS, mGBA BIOS, Gambatte boot ROM, "
	         "PCSX HLE BIOS, no Game Genie; armN64 on Vulkan\n");
}

// The core's netpacket interface, if it registered one. This is the whole point
// of the shim for link play: the frontend never sees the request, so GB/GBA
// link works on a completely stock minarch.
// Last frame the core produced, kept so a paused session has something to show.
// Skipping core.run() means video_refresh is never called, and minarch simply
// re-presents whatever was on screen - a freeze indistinguishable from a crash.
static void*    last_frame;
static size_t   last_frame_cap;
static unsigned last_frame_w, last_frame_h;
static size_t   last_frame_pitch;
static unsigned pixel_format = RETRO_PIXEL_FORMAT_RGB565;

// Audio geometry, for feeding silence while paused rather than letting the
// frontend's buffer run dry and crackle.
static double av_fps = 60.0, av_sample_rate = 44100.0;

// Video geometry from the same call. Needed because a pause can happen before
// the core has ever produced a frame, which is the normal case at the start of
// a shared-screen session - there is no last frame to copy, so the status
// message has to be drawn into a buffer we make ourselves.
static unsigned av_base_width, av_base_height;

static struct retro_netpacket_callback core_netpacket;
static int  have_netpacket = 0;   // core registered an interface
static int  netpacket_started = 0; // we have called its start()
static int contains_ci(const char* hay, const char* needle);
static int core_is_armgba(void);

// The session file is read twice on purpose: netlink takes the transport keys,
// this takes the option overrides. Keeping them separate beats threading core
// option concerns through the network layer.
static void load_option_overrides(const char* session_path) {
	FILE* f = fopen(session_path, "r");
	if (!f) return;
	struct retro_system_info info;
	memset(&info, 0, sizeof(info));
	core.get_system_info(&info);
	bool gambatte = info.library_name && contains_ci(info.library_name, "gambatte");
	bool armgba = core_is_armgba();   /* arqGBA too */

	char line[256];
	while (fgets(line, sizeof(line), f) && option_override_count < MAX_OPTION_OVERRIDES) {
		char* nl = strpbrk(line, "\r\n");
		if (nl) *nl = '\0';
		if (strncmp(line, "option.", 7) != 0) continue;

		char* eq = strchr(line, '=');
		if (!eq) continue;
		*eq = '\0';

		const char* k = line + 7;
		const char* v = eq + 1;
		/* The app arms one generic session before a game is selected. Preserve its
		 * Gambatte fields for GB, but do not apply or log them for every unrelated
		 * shared-screen core launched under that session. */
		if (!strncmp(k, "gambatte_", 9) && !gambatte) continue;
		if (!strncmp(k, "armgba_", 7) && !armgba) continue;
		if (strlen(k) >= sizeof(option_override[0].key) ||
		    strlen(v) >= sizeof(option_override[0].value)) {
			shim_log("ignoring over-long option override '%s'\n", k);
			continue;
		}
		strcpy(option_override[option_override_count].key, k);
		strcpy(option_override[option_override_count].value, v);
		shim_log("forcing core option %s=%s\n",
		         option_override[option_override_count].key,
		         option_override[option_override_count].value);
		option_override_count++;
	}
	fclose(f);

	if (option_override_count) option_update_pending = 1;
}

static bool pid_alive(long pid) {
	return pid > 0 && (kill((pid_t)pid, 0) == 0 || errno == EPERM);
}

/* Depth-first; these directories hold a core's save files, nothing deep. */
static void remove_tree(const char* path) {
	DIR* d = opendir(path);
	if (d) {
		struct dirent* e;
		while ((e = readdir(d))) {
			if (!strcmp(e->d_name, ".") || !strcmp(e->d_name, "..")) continue;
			char child[512];
			if (snprintf(child, sizeof(child), "%s/%s", path, e->d_name) >= (int)sizeof(child)) continue;
			struct stat st;
			if (lstat(child, &st) == 0 && S_ISDIR(st.st_mode)) remove_tree(child);
			else unlink(child);
		}
		closedir(d);
	}
	rmdir(path);
}

/* The process id at the end of a guest save directory's name: "<session>-<pid>"
 * or "process-<pid>", and before 2026-11-15 "<32 hex session><pid>". */
static long guest_dir_pid(const char* rest) {
	const char* dash = strrchr(rest, '-');
	const char* digits = dash ? dash + 1 : (strlen(rest) > 32 ? rest + 32 : NULL);
	if (!digits || !*digits) return 0;
	for (const char* p = digits; *p; p++) if (*p < '0' || *p > '9') return 0;
	return atol(digits);
}

/* /tmp is RAM on these devices. A host checkpoint outlives a clean exit on
 * purpose, so a relaunched host resumes its session - but only for that
 * session; and a guest's save directory is only for its process. Clear what
 * belongs to other sessions or to processes that are gone. */
static void collect_stale_session_files(void) {
	DIR* d = opendir(np_tmp_dir());
	if (!d) return;
	int removed = 0;
	struct dirent* e;
	while ((e = readdir(d))) {
		char path[512];
		const char* name = e->d_name;
		if (!strncmp(name, "netplay-host-", 13)) {
			const char* rest = name + 13;
			const char* tmp = strstr(rest, ".state.tmp.");
			bool stale;
			if (tmp) stale = !pid_alive(atol(tmp + 11));
			else {
				size_t n = strlen(rest);
				if (n <= 6 || strcmp(rest + n - 6, ".state")) continue;
				stale = !session_id[0] || n - 6 != strlen(session_id) ||
				        strncmp(rest, session_id, n - 6);
			}
			if (!stale || snprintf(path, sizeof(path), "%s/%s", np_tmp_dir(), name) >= (int)sizeof(path)) continue;
			if (unlink(path) == 0) removed++;
		} else if (!strncmp(name, "netplay-guest-", 14)) {
			long pid = guest_dir_pid(name + 14);
			if (!pid || pid_alive(pid)) continue;
			if (snprintf(path, sizeof(path), "%s/%s", np_tmp_dir(), name) >= (int)sizeof(path)) continue;
			remove_tree(path);
			removed++;
		}
	}
	closedir(d);
	if (removed) shim_log("cleared %d stale checkpoint or guest save file(s) from %s\n", removed, np_tmp_dir());
}

static void load_session_id(const char* path) {
	session_id[0] = checkpoint_path[0] = '\0';
	FILE* f = fopen(path, "r");
	if (!f) return;
	char line[256];
	while (fgets(line, sizeof(line), f)) {
		char* end = strpbrk(line, "\r\n");
		if (end) *end = '\0';
		if (strncmp(line, "session_id=", 11)) continue;
		const char* value = line + 11;
		size_t n = strlen(value);
		if (!n || n >= sizeof(session_id)) break;
		bool safe = true;
		for (size_t i = 0; i < n; i++)
			if (!((value[i] >= '0' && value[i] <= '9') ||
			      (value[i] >= 'a' && value[i] <= 'f') ||
			      (value[i] >= 'A' && value[i] <= 'F'))) safe = false;
		if (safe) snprintf(session_id, sizeof(session_id), "%s", value);
		break;
	}
	fclose(f);
	if (session_id[0])
		snprintf(checkpoint_path, sizeof(checkpoint_path),
		         "%s/netplay-host-%s.state", np_tmp_dir(), session_id);
}

// Mode is normally derived from the core (see core_wants_link). An explicit
// mode= line still wins, which keeps the session file authoritative for testing
// and leaves a way out if the core list is ever wrong.
//
// Returns 1 for shared screen, 0 for link cable, -1 when the session says
// nothing and the core should decide.
static int session_mode_override(const char* path) {
	FILE* f = fopen(path, "r");
	if (!f) return -1;
	char line[256];
	int v = -1;
	while (fgets(line, sizeof(line), f)) {
		char* nl = strpbrk(line, "\r\n");
		if (nl) *nl = '\0';
		if (!strcmp(line, "mode=netplay"))    v = 1;
		else if (!strcmp(line, "mode=link"))  v = 0;
	}
	fclose(f);
	return v;
}
