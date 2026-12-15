
/* The paired core owns both consoles and the cable between them, so Gambatte's
 * ordinary network Game Link must stay switched off inside it.
 *
 * This is not cosmetic. check_variables() still runs the stock handler in a
 * NETPLAY_DUAL_INSTANCE build, and it acts on whatever this returns before the
 * wrapper reattaches its private bus: "Network Server" would bind a real
 * GameLink listener on the session's own Wi-Fi, and the "Local Server"/"Local
 * Client" values the two-copy implementation used would open a loopback
 * listener on every device plus a connect that can only ever be refused. The
 * session file always carries gambatte_gb_link_* for the serial path, so an
 * override here is required, not merely tidy. "Not Connected" takes the
 * handler's default branch: gb_net_serial.stop() and setSerialIO(NULL), which
 * the wrapper then replaces with the in-process coordinator. */
static const char* dual_core_option(const char* key) {
	if (!strcmp(key, "gambatte_gb_link_mode")) return "Not Connected";
	return NULL;
}

#if 0
/* ---------------------------------------------------------------------------
 * Disabled: the two-copy ("shadow core") instanced link.
 *
 * The first instanced implementation copied gambatte_libretro.so to a second
 * path so dlopen would give it its own file-scope globals, drove it from a
 * persistent worker thread, and linked the two copies with Gambatte's own
 * GameLink over loopback TCP. It established and sustained sessions correctly,
 * but the clock-owning console's synchronous SerialIO::send() held an A30/Brick
 * pair to 22-23fps whichever device owned the clock (docs/gbs/multi-instance.md).
 *
 * The paired core replaced it: gambatte_dual_libretro.so holds both consoles
 * and an in-memory serial coordinator, and one retro_run advances the pair.
 * These functions are kept, disabled, because the shape is what a future core
 * that cannot host two consoles itself would need again, and because the
 * measurements above are only meaningful next to the code that produced them.
 *
 * Reading this later: it was gated on `dual_link_mode && !dual_core_mode`.
 * Those two flags were always equal by the time this was retired, which is what
 * made the whole path unreachable; `dual_core_mode` is now gone and
 * `dual_link_mode` alone means "paired core in use".
 * ------------------------------------------------------------------------- */

static Core shadow_core;
static char shadow_core_path[256];
static char shadow_save_dir[256];
/* The hidden core has to run concurrently with the visible core because either
 * side of Gambatte's local serial link may block waiting for the other. Keep
 * one worker alive for the game: creating and joining a pthread for every
 * emulated frame was measurable as a larger cost than Gambatte itself on the
 * A30. */
static pthread_t shadow_worker_thread;
static pthread_mutex_t shadow_worker_mutex = PTHREAD_MUTEX_INITIALIZER;
static pthread_cond_t shadow_worker_request = PTHREAD_COND_INITIALIZER;
static pthread_cond_t shadow_worker_complete = PTHREAD_COND_INITIALIZER;
static int shadow_worker_started;
static int shadow_worker_pending;
static int shadow_worker_done;
static int shadow_worker_stop;
static uint32_t shadow_last_run_us;
static uint64_t dual_shadow_run_us;
static uint32_t dual_shadow_run_max_us;
static uint64_t dual_visible_run_us;
static uint32_t dual_visible_run_max_us;

static const char* dual_link_option(const char* key, bool shadow) {
	static const char* digits = "127000000001";
	static const char digit_values[10][2] = {
		"0", "1", "2", "3", "4", "5", "6", "7", "8", "9"
	};
	bool primary_server = NetLink_getRole() == NETLINK_ROLE_HOST;
	bool server = shadow ? !primary_server : primary_server;
	if (!strcmp(key, "gambatte_gb_link_mode"))
		return server ? "Local Server" : "Local Client";
	if (!strcmp(key, "gambatte_gb_link_network_port")) return "56401";
	const char* prefix = "gambatte_gb_link_network_server_ip_";
	if (!strncmp(key, prefix, strlen(prefix))) {
		int n = atoi(key + strlen(prefix));
		if (n >= 1 && n <= 12) return digit_values[digits[n - 1] - '0'];
	}
	return NULL;
}

static bool shadow_environment(unsigned cmd, void* data) {
	/* MinArch's environment callback is not documented as thread-safe. The
	 * hidden core runs concurrently only after startup, so do not let its
	 * per-frame option poll enter the frontend beside the visible core. Session
	 * options are immutable for this process. */
	if (cmd == RETRO_ENVIRONMENT_GET_VARIABLE_UPDATE && data) {
		*(bool*)data = false;
		return true;
	}
	if (cmd == RETRO_ENVIRONMENT_GET_VARIABLE && data) {
		struct retro_variable* var = data;
		const char* local = var->key ? dual_link_option(var->key, true) : NULL;
		if (local) { var->value = local; return true; }
		const char* forced = var->key ? find_option_override(var->key) : NULL;
		if (forced) { var->value = forced; return true; }
	}
	/* The hidden console must never open core-managed files in the visible
	 * console's save directory. Its serialized state is supplied by the peer. */
	if ((cmd == RETRO_ENVIRONMENT_GET_SAVE_DIRECTORY ||
	     cmd == RETRO_ENVIRONMENT_GET_SYSTEM_DIRECTORY) && data && shadow_save_dir[0]) {
		*(const char**)data = shadow_save_dir;
		return true;
	}
	if (cmd == RETRO_ENVIRONMENT_SET_PIXEL_FORMAT) return true;
	return fe_environment ? fe_environment(cmd, data) : false;
}

static void shadow_video_refresh(const void* data, unsigned w, unsigned h, size_t pitch) {
	(void)data; (void)w; (void)h; (void)pitch;
}
static void shadow_audio_sample(int16_t left, int16_t right) { (void)left; (void)right; }
static size_t shadow_audio_batch(const int16_t* data, size_t frames) { (void)data; return frames; }
static void shadow_input_poll(void) {}
static int16_t shadow_input_state(unsigned port, unsigned device, unsigned index, unsigned id) {
	if (port || device != RETRO_DEVICE_JOYPAD || index) return 0;
	if (id == RETRO_DEVICE_ID_JOYPAD_MASK) return (int16_t)dual_shadow_buttons;
	return (dual_shadow_buttons >> id) & 1;
}

static bool copy_core_file(const char* from, const char* to) {
	FILE* in = fopen(from, "rb");
	if (!in) return false;
	FILE* out = fopen(to, "wb");
	if (!out) { fclose(in); return false; }
	char buf[32768];
	size_t n;
	bool ok = true;
	while ((n = fread(buf, 1, sizeof(buf), in)) != 0)
		if (fwrite(buf, 1, n, out) != n) { ok = false; break; }
	if (ferror(in)) ok = false;
	if (fclose(out) != 0) ok = false;
	fclose(in);
	if (!ok) remove(to);
	return ok;
}

static bool prepare_shadow_core(void) {
	if (!dual_link_mode || shadow_core.handle) return shadow_core.handle != NULL;
	const char* source = getenv(SHIM_ENV_REAL_CORE);
	if (!source || !source[0]) return false;
	snprintf(shadow_core_path, sizeof(shadow_core_path),
	         "%s/netplay-gambatte-shadow-%ld.so", np_tmp_dir(), (long)getpid());
	if (!copy_core_file(source, shadow_core_path)) {
		snprintf(dual_error, sizeof(dual_error), "Could not stage second Gambatte instance.");
		return false;
	}
	shadow_core.handle = dlopen(shadow_core_path, RTLD_NOW | RTLD_LOCAL);
	if (!shadow_core.handle) {
		shim_log("second Gambatte dlopen failed: %s\n", dlerror());
		snprintf(dual_error, sizeof(dual_error), "Could not load second Gambatte instance.");
		remove(shadow_core_path);
		return false;
	}
	const char* missing = resolve_core(&shadow_core);
	if (missing) {
		shim_log("second Gambatte is missing %s\n", missing);
		snprintf(dual_error, sizeof(dual_error), "Second Gambatte build is incomplete.");
		dlclose(shadow_core.handle);
		memset(&shadow_core, 0, sizeof(shadow_core));
		remove(shadow_core_path);
		return false;
	}
	shadow_core.set_environment(shadow_environment);
	shadow_core.set_video_refresh(shadow_video_refresh);
	shadow_core.set_audio_sample(shadow_audio_sample);
	shadow_core.set_audio_sample_batch(shadow_audio_batch);
	shadow_core.set_input_poll(shadow_input_poll);
	shadow_core.set_input_state(shadow_input_state);
	shadow_core.init();
	shim_log("second Gambatte instance loaded from %s\n", shadow_core_path);
	return true;
}

static void* shadow_worker_main(void* unused) {
	(void)unused;
	pthread_mutex_lock(&shadow_worker_mutex);
	for (;;) {
		while (!shadow_worker_pending && !shadow_worker_stop)
			pthread_cond_wait(&shadow_worker_request, &shadow_worker_mutex);
		if (shadow_worker_stop) break;
		shadow_worker_pending = 0;
		pthread_mutex_unlock(&shadow_worker_mutex);

		struct timeval started, finished;
		gettimeofday(&started, NULL);
		shadow_core.run();
		gettimeofday(&finished, NULL);
		uint32_t elapsed = timeval_delta_us(&started, &finished);

		pthread_mutex_lock(&shadow_worker_mutex);
		shadow_last_run_us = elapsed;
		shadow_worker_done = 1;
		pthread_cond_signal(&shadow_worker_complete);
	}
	pthread_mutex_unlock(&shadow_worker_mutex);
	return NULL;
}

static bool start_shadow_worker(void) {
	if (shadow_worker_started) return true;
	pthread_mutex_lock(&shadow_worker_mutex);
	shadow_worker_pending = shadow_worker_done = shadow_worker_stop = 0;
	int rc = pthread_create(&shadow_worker_thread, NULL, shadow_worker_main, NULL);
	if (!rc) shadow_worker_started = 1;
	pthread_mutex_unlock(&shadow_worker_mutex);
	if (rc) dual_fail("Could not start the hidden Gambatte worker.");
	else shim_log("persistent hidden-core worker started\n");
	return rc == 0;
}

static void stop_shadow_worker(void) {
	if (!shadow_worker_started) return;
	pthread_mutex_lock(&shadow_worker_mutex);
	shadow_worker_stop = 1;
	pthread_cond_signal(&shadow_worker_request);
	pthread_mutex_unlock(&shadow_worker_mutex);
	pthread_join(shadow_worker_thread, NULL);
	pthread_mutex_lock(&shadow_worker_mutex);
	shadow_worker_started = 0;
	shadow_worker_pending = shadow_worker_done = shadow_worker_stop = 0;
	pthread_mutex_unlock(&shadow_worker_mutex);
}

/* Ran the visible core on this thread and the hidden core on the worker, then
 * joined. Concurrency was mandatory: whichever console owned the link clock
 * blocked inside GB::runFor() until its peer answered. */
static bool run_shadow_pair(void) {
	if (!start_shadow_worker()) return false;
	struct timeval pair_started, visible_started, visible_finished, pair_finished;
	gettimeofday(&pair_started, NULL);

	pthread_mutex_lock(&shadow_worker_mutex);
	shadow_worker_done = 0;
	shadow_worker_pending = 1;
	pthread_cond_signal(&shadow_worker_request);
	pthread_mutex_unlock(&shadow_worker_mutex);

	NetLink_setCoreRunning(true);
	gettimeofday(&visible_started, NULL);
	core.run();
	gettimeofday(&visible_finished, NULL);

	pthread_mutex_lock(&shadow_worker_mutex);
	while (!shadow_worker_done)
		pthread_cond_wait(&shadow_worker_complete, &shadow_worker_mutex);
	uint32_t shadow_us = shadow_last_run_us;
	pthread_mutex_unlock(&shadow_worker_mutex);
	gettimeofday(&pair_finished, NULL);
	NetLink_setCoreRunning(false);

	uint32_t visible_us = timeval_delta_us(&visible_started, &visible_finished);
	uint32_t pair_us = timeval_delta_us(&pair_started, &pair_finished);
	dual_visible_run_us += visible_us;
	dual_shadow_run_us += shadow_us;
	dual_pair_run_us += pair_us;
	if (visible_us > dual_visible_run_max_us) dual_visible_run_max_us = visible_us;
	if (shadow_us > dual_shadow_run_max_us) dual_shadow_run_max_us = shadow_us;
	if (pair_us > dual_pair_run_max_us) dual_pair_run_max_us = pair_us;
	return true;
}
#endif /* two-copy instanced link */
