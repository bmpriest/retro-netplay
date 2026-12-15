
/*
 * What to answer mGBA when it asks the frontend for a target audio rate.
 *
 * Default is 0: decline, and let mGBA keep its own 65536. That is measured, not
 * assumed - see below - and this knob exists so the measurement can be redone.
 *
 * The idea was that mGBA upsamples GBA's native 32768Hz to 65536 for nothing,
 * since minarch resamples again to 48000 for the device. Answering 32768 makes
 * libretro.c take its `coreSampleRate == targetSampleRate` branch and skip its
 * resampler entirely.
 *
 * Measured on an A30 at 1344MHz, Mario Kart Super Circuit, process-wide:
 *
 *   target 65536 (declining, mGBA's default)   12.63 ms/frame
 *   target 32768                               14.64 ms/frame
 *
 * Backwards, and the reason is instructive. 32768 is the GBA's *reset* value;
 * games write SOUNDBIAS and most then run at 65536 or higher. So mGBA's default
 * already matches what a real game produces and its resampler is already being
 * skipped - answering 32768 does not remove a conversion, it *adds* one, and the
 * ~2ms delta is mGBA's resampler being switched on rather than off. minarch has
 * no same-rate short-circuit either (api.c resample_audio runs unconditionally),
 * so there was never a second pass to collapse.
 *
 * The +49% reported for `audio_out_rate = 32768` elsewhere is a RetroArch
 * number, and RetroArch's audio path is not this one.
 *
 * A game that genuinely runs at 32768 would want that answered instead, and
 * would save the ~2ms. We cannot know which at load time - the environment call
 * lands before the game writes SOUNDBIAS - and mGBA fixes the rate once. Hence
 * the knob rather than a guess.
 */
#define MGBA_TARGET_SAMPLE_RATE 0

static unsigned mgba_target_sample_rate(void) {
	const char* env = getenv("NETPLAY_MGBA_SAMPLE_RATE");
	if (env && *env) {
		long v = strtol(env, NULL, 10);
		if (v >= 0) return (unsigned) v;
	}
	return MGBA_TARGET_SAMPLE_RATE;
}

static int session_instanced_core(const char* path, const char* core_name) {
	FILE* f = fopen(path, "r");
	if (!f) return 0;
	char line[256];
	char key[64];
	snprintf(key, sizeof(key), "instanced_%s=", core_name);
	size_t key_len = strlen(key);
	int enabled = 0;
	while (fgets(line, sizeof(line), f)) {
		if (!strncmp(line, key, key_len)) enabled = atoi(line + key_len) != 0;
	}
	fclose(f);
	return enabled;
}

static bool core_has_dual_contract(void) {
	const uint64_t required = GAMBATTE_DUAL_CAP_TWO_CONTENTS |
	                          GAMBATTE_DUAL_CAP_CONSOLE_MEMORY |
	                          GAMBATTE_DUAL_CAP_VISIBLE_CONSOLE |
	                          GAMBATTE_DUAL_CAP_PAIRED_CHECKPOINT |
	                          GAMBATTE_DUAL_CAP_CLOCK_EPOCHS;
	if (!core.dual_get_abi_version || !core.dual_get_capabilities ||
	    !core.dual_set_visible_console || !core.dual_get_memory_data ||
	    !core.dual_get_memory_size || !core.dual_is_checkpoint_safe ||
	    !core.dual_serialize_size || !core.dual_serialize ||
	    !core.dual_unserialize || !core.dual_set_clock_epochs)
		return false;
	return core.dual_get_abi_version() == GAMBATTE_DUAL_ABI_VERSION &&
	       (core.dual_get_capabilities() & required) == required;
}

// Core options that a session cannot work without, applied unless the session
// file already sets them.
//
// pcsx_rearmed's drc_thread compiles recompiler blocks on a worker thread. Until
// a block is ready the emulation thread runs the interpreter instead, and the
// two paths do not agree on cycle timing - so the serialized state depends on
// when the compiler thread happened to finish. Measured: five runs of the same
// binary, same ROM, same frame count produced five different state hashes, and
// disabling this one option made all five identical. Two devices running the
// *same* build would desync, which no amount of pinning or core-shipping could
// have fixed.
//
// Only ever consulted for shared-screen sessions; link-cable cores carry their
// own traffic and never compare state.
static const struct {
	const char* core;
	const char* key;
	const char* value;
	bool session_may_override;
}
REQUIRED_OPTIONS[] = {
	{ "pcsx-rearmed", "pcsx_rearmed_drc_thread", "disabled", true },
	/* PCSX otherwise writes its second, core-managed card behind the frontend's
	 * back. Shared-screen sessions deliberately expose only card 1 through the
	 * libretro save-memory buffer, which lets the host own persistence and lets
	 * the guest use an in-memory copy without touching its filesystem. */
	{ "pcsx-rearmed", "pcsx_rearmed_memcard1", "libretro", false },
	{ "pcsx-rearmed", "pcsx_rearmed_memcard2", "none", false },
};

static void apply_required_options(void) {
	struct retro_system_info info;
	memset(&info, 0, sizeof(info));
	core.get_system_info(&info);
	if (!info.library_name) return;

	for (size_t i = 0; i < sizeof(REQUIRED_OPTIONS) / sizeof(REQUIRED_OPTIONS[0]); i++) {
		if (!contains_ci(info.library_name, REQUIRED_OPTIONS[i].core)) continue;

		// The session file wins. Someone testing a theory about this option
		// should not have it silently overwritten.
		int already = -1;
		for (int j = 0; j < option_override_count; j++) {
			if (!strcmp(option_override[j].key, REQUIRED_OPTIONS[i].key)) { already = j; break; }
		}
		if (already >= 0 && REQUIRED_OPTIONS[i].session_may_override) {
			shim_log("session already sets %s - leaving it alone\n", REQUIRED_OPTIONS[i].key);
			continue;
		}
		if (already >= 0) {
			snprintf(option_override[already].value,
			         sizeof(option_override[already].value), "%s", REQUIRED_OPTIONS[i].value);
			shim_log("forcing %s=%s (required for host-only save persistence)\n",
			         REQUIRED_OPTIONS[i].key, REQUIRED_OPTIONS[i].value);
			option_update_pending = 1;
			continue;
		}
		if (option_override_count >= MAX_OPTION_OVERRIDES) {
			shim_log("WARNING: no room to force %s - session may desync\n", REQUIRED_OPTIONS[i].key);
			return;
		}
		snprintf(option_override[option_override_count].key,
		         sizeof(option_override[0].key), "%s", REQUIRED_OPTIONS[i].key);
		snprintf(option_override[option_override_count].value,
		         sizeof(option_override[0].value), "%s", REQUIRED_OPTIONS[i].value);
		shim_log("forcing %s=%s (required for shared-screen netplay in %s)\n",
		         REQUIRED_OPTIONS[i].key, REQUIRED_OPTIONS[i].value, info.library_name);
		option_override_count++;
		option_update_pending = 1;
	}
}

/* input_delay=N pins the value; input_delay=auto (or an absent line) leaves it
 * to be derived from the measured round trip during the handshake. A pinned
 * value is still only this device's proposal - see delay negotiation below,
 * where both sides adopt the higher of the two. Agreement matters more than
 * either side's preference, and a pin that could break agreement would be a
 * desync rather than an override. */
static int input_delay_pinned;

/* Test override (session line relaxed_core_identity=1, or the environment
 * variable NETPLAY_RELAXED_CORE_IDENTITY=1): leave the core's version string
 * out of its identity, so two builds of one core that report different
 * versions - spruce's 32-bit and 64-bit cores are separate revisions - may
 * meet. Name, state size, SRAM/RTC sizes and the ROM must still agree, and
 * divergence checking is unchanged: it exists to measure whether such builds
 * really stay in step. Both devices must set it, or the identities differ.
 * It also lets spruce's arqGBA meet armGBA (core_identity_logged). */
static int relaxed_core_identity = -1;

static bool relaxed_identity(void) {
	if (relaxed_core_identity >= 0) return relaxed_core_identity;
	const char* env = getenv("NETPLAY_RELAXED_CORE_IDENTITY");
	relaxed_core_identity = env && env[0] == '1';
	const char* path = getenv(SHIM_ENV_SESSION);
	FILE* f = (!relaxed_core_identity && path && path[0]) ? fopen(path, "r") : NULL;
	if (f) {
		char line[256];
		while (fgets(line, sizeof(line), f))
			if (!strncmp(line, "relaxed_core_identity=1", 23)) relaxed_core_identity = 1;
		fclose(f);
	}
	if (relaxed_core_identity)
		shim_log("TEST: relaxed core identity - version strings are not compared\n");
	return relaxed_core_identity;
}

/* The session's own delay when auto: the app's floor for the transport. */
static int input_delay_floor;
/* The delay changes during play only when both builds have the delay switch
 * (NPF_DELAY_SWITCH): a v1.1.0 guest never answers one, and the host would
 * wait at the switch frame for it. */
static bool delay_adapts(void) { return NetLink_featureAgreed(NPF_DELAY_SWITCH); }

static int session_input_delay(const char* path) {
	FILE* f = fopen(path, "r");
	if (!f) return INPUT_DELAY_DEFAULT;
	char line[256];
	int v = INPUT_DELAY_DEFAULT;
	while (fgets(line, sizeof(line), f)) {
		int n;
		if (sscanf(line, "input_delay=%d", &n) == 1 && n >= 1 && n <= 20) {
			v = n;
			input_delay_pinned = 1;
		} else if (!strncmp(line, "input_delay_auto=1", 18)) {
			/* Negotiate, but keep the number above as the fallback for a link
			 * that never answers a probe - the app picks it from the transport
			 * actually in use, which is better than any constant here. */
			input_delay_pinned = 0;
		}
	}
	fclose(f);
	input_delay_floor = v;
	return v;
}

/* Frames of delay the measured link actually needs: one frame per frame of the
 * worst observed round trip, plus one for jitter.
 *
 * From the maximum rather than the median, because the window has to survive
 * the spikes. Checked against the measurements in app/netsetup.h, which were
 * taken on these two devices and hand-tuned into NS_INPUT_DELAY_ADHOC/WIFI:
 *
 *   ad hoc, max 21.5ms   -> 3 frames   (hand-tuned value: 3)
 *   via AP,  max 118ms   -> 9 frames   (hand-tuned value: 10)
 *   via AP,  max 300ms   -> 19 frames
 *
 * Sizing from the median would have proposed 2 and 4 for those same links, and
 * the 3-over-AP case is already recorded there as 33-47fps with 63-74% of
 * frames stalled. Returns 0 when nothing has been measured yet. */
/* Internet sessions size from the 90th percentile of at least a dozen round
 * trips instead: cellular spikes are rarer and far larger than Wi-Fi's, and
 * from the maximum of three, one 314 ms spike among 135 ms ones set 20 frames
 * (333 ms) for a whole River City Ransom session (2026-11-17). */
static int delay_for_rtt(uint32_t us) {
	long delay = ((long)us + 16700 - 1) / 16700 + 1;
	if (delay < 2) delay = 2;
	if (delay > 20) delay = 20;
	return (int)delay;
}

static bool rtt_wants_percentile(void) {
	return NetLink_isInternet() || roster.players > 2;
}

static int rtt_proposed_delay(void) {
	uint32_t max_us = 0, median_us = 0;
	unsigned samples = 0;
	if (!NetLink_rttStats(&median_us, &max_us, &samples)) return 0;
	/* Internet sessions, and 3-4 players (the host measures just after a
	 * guest joined the network, when one probe can take 200 ms): a
	 * percentile of more samples, not the worst of three. */
	if (rtt_wants_percentile()) {
		uint32_t p90 = 0;
		NetLink_rttPercentile(90, &p90, NULL);
		int d = delay_for_rtt(p90);
		shim_log("link rtt over %u samples: median %u.%ums, p90 %u.%ums, max %u.%ums -> delay %d (%s: from p90)\n",
		         samples, median_us / 1000, (median_us % 1000) / 100, p90 / 1000, (p90 % 1000) / 100,
		         max_us / 1000, (max_us % 1000) / 100, d,
		         NetLink_isInternet() ? "internet" : "3-4 players");
		return d;
	}
	long frames = ((long)max_us + 16700 - 1) / 16700;
	long delay = frames + 1;
	if (delay < 2) delay = 2;
	if (delay > 20) delay = 20;
	shim_log("link rtt over %u samples: median %u.%ums, max %u.%ums -> delay %ld\n",
	         samples, median_us / 1000, (median_us % 1000) / 100,
	         max_us / 1000, (max_us % 1000) / 100, delay);
	return (int)delay;
}

/* Propose once this many round trips have arrived. A maximum needs more than
 * one sample to mean anything; three keeps startup well under a second. */
#define RTT_MIN_SAMPLES 3
/* ...or give up after this. It was 1 s, but a lost probe holds the next for
 * netlink's RTT_LOST_MS (1.5 s), so a link that lost its first had no samples
 * yet and kept the floor; on a healthy link three arrive in ~300 ms. */
#define RTT_SETTLE_MS 4000

/* Internet sessions wait for a percentile's worth: about 1.5 s of probes. */
#define RTT_MIN_SAMPLES_INET 12
#define RTT_SETTLE_MS_INET   6000   /* 3 s settled on 2 samples of a 752 ms startup spike */

static bool rtt_settled(const struct timeval* since) {
	unsigned samples = 0;
	NetLink_rttStats(NULL, NULL, &samples);
	long ms = elapsed_ms(since);
	if (rtt_wants_percentile())
		return samples >= RTT_MIN_SAMPLES_INET || ms >= RTT_SETTLE_MS_INET;
	return samples >= RTT_MIN_SAMPLES || ms >= RTT_SETTLE_MS;
}

/* Both sides adopt the higher proposal. Order-independent and needs no extra
 * round trip, which is what preserves the exact-agreement invariant the
 * timeline priming depends on: whatever order the two identities cross in, both
 * arrive at the same number. */
static void adopt_peer_delay(uint32_t peer_delay, const char* who) {
	if (peer_delay < 1 || peer_delay > 20) return;
	if ((uint32_t)input_delay >= peer_delay) return;
	shim_log("%s proposed input delay %u; adopting it over our %d\n",
	         who, peer_delay, input_delay);
	input_delay = (int)peer_delay;
}

/* The app's transport-specific value is a measured safety floor: ordinary
 * Wi-Fi needs substantially more jitter tolerance than ad hoc. A few quiet
 * startup probes can justify raising that floor, but cannot prove that the
 * later link will never spike above it. */
static void adopt_measured_delay(int proposed) {
	if (proposed > input_delay) {
		shim_log("measured link raises input delay to %d (was %d)\n",
		         proposed, input_delay);
		input_delay = proposed;
	} else if (proposed > 0 && proposed < input_delay) {
		shim_log("measured link suggests input delay %d; keeping transport floor %d\n",
		         proposed, input_delay);
	}
}

/* rollback=1 asks for rollback in shared-screen play; the rest tune it.
 *   rollback_delay=N    frames of input delay under rollback (default 1 where
 *                       the transport floor is 3 or less - ad hoc - else 2)
 *   rollback_window=N   most frames to run ahead of the peer's input (1-8)
 *   rollback_budget=P   percent of a frame's time a replay may use
 *   rollback_stretch=P  percent it may use while late frames are rare (0: off)
 *   rollback_canon=0|1  override the per-core save discipline
 *   pcsx_exact_clock=0|1 PCSX runs psxclock auto-exact (both cores know it)
 *   rollback_save_all=0|1 save before every frame, not only guessed ones
 * Environment variables of the same names in capitals, prefixed NETPLAY_,
 * override the file: the host test suites use them. */
static void rb_read_session(const char* path) {
	int delay = 0, window = 0, budget = 0, stretch = -1;
	FILE* f = fopen(path, "r");
	if (f) {
		char line[256];
		int n;
		while (fgets(line, sizeof(line), f)) {
			if (sscanf(line, "rollback=%d", &n) == 1) rb_requested = n != 0;
			else if (sscanf(line, "rollback_delay=%d", &n) == 1) delay = n;
			else if (sscanf(line, "rollback_window=%d", &n) == 1) window = n;
			else if (sscanf(line, "rollback_budget=%d", &n) == 1) budget = n;
			else if (sscanf(line, "rollback_stretch=%d", &n) == 1) stretch = n;
			else if (sscanf(line, "rollback_canon=%d", &n) == 1) rb_canon_forced = n != 0;
			else if (sscanf(line, "pcsx_exact_clock=%d", &n) == 1) pcsx_exact_clock = n != 0;
			else if (sscanf(line, "rollback_save_all=%d", &n) == 1) rb_save_all = n != 0;
		}
		fclose(f);
	}
	const char* e;
	if ((e = getenv("NETPLAY_ROLLBACK")) && *e) rb_requested = atoi(e) != 0;
	if ((e = getenv("NETPLAY_ROLLBACK_DELAY")) && *e) delay = atoi(e);
	if ((e = getenv("NETPLAY_ROLLBACK_WINDOW")) && *e) window = atoi(e);
	if ((e = getenv("NETPLAY_ROLLBACK_BUDGET")) && *e) budget = atoi(e);
	if ((e = getenv("NETPLAY_ROLLBACK_STRETCH")) && *e) stretch = atoi(e);
	if ((e = getenv("NETPLAY_ROLLBACK_CANON")) && *e) rb_canon_forced = atoi(e) != 0;
	if ((e = getenv("NETPLAY_ROLLBACK_LIMITS")) && *e) rb_limits_off = atoi(e) == 0;
	if ((e = getenv("NETPLAY_ROLLBACK_SAVE_ALL")) && *e) rb_save_all = atoi(e) != 0;
	rb_delay = delay >= 1 && delay <= 8 ? delay : (input_delay <= 3 ? 1 : 2);
	rb_delay_floor = rb_delay;
	if (window >= 1 && window <= RB_MAX_WINDOW) rb_window_max = window;
	if (budget >= 10 && budget <= 200) rb_budget_pct = budget;
	if (stretch == 0 || (stretch >= 10 && stretch <= 200)) rb_stretch_pct = stretch;
}

static const char* find_option_override(const char* key) {
	for (int i = 0; i < option_override_count; i++) {
		if (!strcmp(option_override[i].key, key)) return option_override[i].value;
	}
	return NULL;
}
