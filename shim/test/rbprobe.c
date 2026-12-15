/*
 * rbprobe - can this core do rollback netplay, and what does it cost here?
 *
 * Rollback runs a frame on a guess of the other player's input, and when the
 * guess was wrong loads an earlier state and replays. Two devices guess wrong
 * at different times, so they load at different times. That is only sound if
 * a device that loaded and replayed ends up exactly where one that never did
 * ends up - and it has to be cheap enough to do inside one 16 ms frame.
 *
 *   rbprobe <core.so> <rom> [--frames N] [--warm N] [--window W] [--every K]
 *           [--save-every S]
 *
 * Headless, stub callbacks, like statecheck. Core options come from
 * $STATECHECK_VARS ("key=value;..."), the system folder from $SYSDIR.
 *
 * It runs the same N frames, with the same pseudo-random two-player input,
 * down four paths from one loaded state, hashing the saved state every
 * CHECK frames:
 *
 *   plain0   save every frame, never load        (a peer that always guessed right)
 *   plain1   save every frame, and every K frames go back 1..W frames: the
 *            frames first ran with a wrong player-2 input, then the state from
 *            before them is loaded and they run again with the right one
 *   canon0   save and load every frame           ("every frame starts from a
 *   canon1   the same, with plain1's rollbacks    loaded state")
 *
 * Two things are compared at each checkpoint: the saved state, and the game's
 * own memory (system RAM and save RAM), which is what the shim compares under
 * rollback - a state also holds the emulator's audio output path, which a load
 * does not always put back and which the game never sees.
 *
 * plain1 == plain0 at every checkpoint: the core can roll back as it is.
 * canon1 == canon0 but plain1 != plain0: it can, if every frame is loaded
 * after it is saved - loading is not exact, but it is a function of the bytes.
 * Neither: it cannot.
 *
 * Timing is printed per path: one shown frame's run, one replayed frame's run
 * (with --avskip, video and audio declared off through
 * GET_AUDIO_VIDEO_ENABLE), save, load and hash in microseconds (mean/worst), and the
 * whole tick. The tick's worst case here is twice a real one: the probe runs
 * the undone frames wrong and then right inside one tick.
 *
 * --save-every S keeps a state only every S frames (canon loads only those).
 * A rollback then loads the last kept state at or before the first wrong
 * frame and replays from there: up to S-1 frames more, but S-1 saves fewer
 * per S frames. The "ticks" line splits a real frame's cost three ways - an
 * ordinary frame, one that keeps a state, and one that rolls back (the
 * corrected replay and the shown frame only, as a device would spend it) -
 * and counts rollback frames longer than a whole 60 Hz frame (late).
 */

#define _GNU_SOURCE
#include <dlfcn.h>
#include <stdint.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <time.h>

#include "libretro.h"

static void* handle;
#define SYM(t, n) ((t)dlsym(handle, n))

static char sysdir[512] = ".";
static char vars_buf[2048];
static struct { const char* key; const char* value; } vars[48];
static int var_count = -1;

static void vars_init(void) {
	var_count = 0;
	const char* src = getenv("STATECHECK_VARS");
	if (!src) return;
	snprintf(vars_buf, sizeof(vars_buf), "%s", src);
	char* p = vars_buf;
	while (p && *p && var_count < 48) {
		char* semi = strchr(p, ';');
		if (semi) *semi++ = '\0';
		char* eq = strchr(p, '=');
		if (eq) {
			*eq = '\0';
			vars[var_count].key = p;
			vars[var_count].value = eq + 1;
			var_count++;
		}
		p = semi;
	}
}

/* What the shim's frontend answers: stock MinArch gives no savestate context
 * and no audio/video flags, so neither does this unless asked to. */
static int savestate_context = -1;
/* GET_AUDIO_VIDEO_ENABLE: bit 0 video, 1 audio, 2 fast savestates, 3 hard
 * audio disable. A replayed frame is never shown or heard, and a core that
 * asks is told so; whether that changes what it computes is part of what
 * this measures. -1: the frontend does not answer (stock MinArch). */
static int av_skip = 0;
static int av_replaying;

static bool env_cb(unsigned cmd, void* data) {
	switch (cmd) {
	case RETRO_ENVIRONMENT_SET_PIXEL_FORMAT:  return true;
	case RETRO_ENVIRONMENT_SET_VARIABLES:     return true;
	case RETRO_ENVIRONMENT_GET_VARIABLE: {
		struct retro_variable* v = (struct retro_variable*)data;
		if (!v || !v->key) return false;
		if (var_count < 0) vars_init();
		for (int i = 0; i < var_count; i++)
			if (!strcmp(vars[i].key, v->key)) { v->value = vars[i].value; return true; }
		return false;
	}
	case RETRO_ENVIRONMENT_GET_VARIABLE_UPDATE:
		if (data) *(bool*)data = false;
		return true;
	case RETRO_ENVIRONMENT_GET_SYSTEM_DIRECTORY:
	case RETRO_ENVIRONMENT_GET_SAVE_DIRECTORY:
		if (data) *(const char**)data = sysdir;
		return true;
	case RETRO_ENVIRONMENT_GET_CAN_DUPE:
		if (data) *(bool*)data = true;
		return true;
	case RETRO_ENVIRONMENT_GET_AUDIO_VIDEO_ENABLE:
		if (!av_skip) return false;
		if (data) *(int*)data = av_replaying ? (4 | 8) : (1 | 2 | 4);
		return true;
	case RETRO_ENVIRONMENT_GET_SAVESTATE_CONTEXT:
		if (savestate_context < 0) return false;
		if (data) *(int*)data = savestate_context;
		return true;
	default: return false;
	}
}

static uint32_t pad[2];
static void  video_cb(const void* d, unsigned w, unsigned h, size_t p) { (void)d;(void)w;(void)h;(void)p; }
static void  audio_cb(int16_t l, int16_t r) { (void)l;(void)r; }
static size_t batch_cb(const int16_t* d, size_t f) { (void)d; return f; }
static void  poll_cb(void) {}
static int16_t input_cb(unsigned port, unsigned device, unsigned index, unsigned id) {
	(void)index;
	if (port > 1 || device != RETRO_DEVICE_JOYPAD) return 0;
	if (id == RETRO_DEVICE_ID_JOYPAD_MASK) return (int16_t)pad[port];
	return (pad[port] >> id) & 1;
}

static uint32_t fnv(const void* p, size_t n) {
	const uint8_t* b = p;
	uint32_t h = 2166136261u;
	for (size_t i = 0; i < n; i++) { h ^= b[i]; h *= 16777619u; }
	return h;
}

static uint32_t mix(uint32_t x) {
	x ^= x >> 16; x *= 0x7feb352du; x ^= x >> 15; x *= 0x846ca68bu; x ^= x >> 16;
	return x;
}

/* Input held for 4..19 frames at a time, as a player holds buttons: Start
 * early on to get past title screens, then directions and face buttons. */
static int no_y;   /* --no-y: Y is turbo B on Gambatte, a counter its state leaves out */
static uint32_t input_for(unsigned frame, unsigned player) {
	unsigned slot = frame / (4 + (mix(frame / 64 + player * 977u) & 15));
	uint32_t r = mix(slot * 2654435761u + player * 40503u);
	uint32_t b = 0;
	if (r & 1)  b |= 1u << RETRO_DEVICE_ID_JOYPAD_A;
	if (r & 2)  b |= 1u << RETRO_DEVICE_ID_JOYPAD_B;
	if (r & 4)  b |= 1u << ((r & 8) ? RETRO_DEVICE_ID_JOYPAD_LEFT : RETRO_DEVICE_ID_JOYPAD_RIGHT);
	if (r & 16) b |= 1u << ((r & 32) ? RETRO_DEVICE_ID_JOYPAD_UP : RETRO_DEVICE_ID_JOYPAD_DOWN);
	if ((r & 0x3c0) == 0x3c0) b |= 1u << RETRO_DEVICE_ID_JOYPAD_START;
	if ((r & 0x3c00) == 0x3c00 && !no_y) b |= 1u << RETRO_DEVICE_ID_JOYPAD_Y;
	if (frame % 300 < 4) b |= 1u << RETRO_DEVICE_ID_JOYPAD_START;
	return b;
}

/* RBPROBE_SCRIPT="FRAME:PLAYER:BUTTONS:LENGTH;..." scripts the warm-up, so a
 * game can be walked into a mode random input never reaches (two consoles in a
 * link game). BUTTONS is a list of a,b,x,y,l,r,up,down,left,right,start,select
 * joined by '+'. Within the warm-up only; the paths still play randomly. */
static struct { unsigned frame, player, length; uint32_t buttons; } script[128];
static unsigned script_n;
static void script_load(void) {
	const char* e = getenv("RBPROBE_SCRIPT");
	if (!e) return;
	static const struct { const char* name; unsigned id; } names[] = {
		{"a",RETRO_DEVICE_ID_JOYPAD_A},{"b",RETRO_DEVICE_ID_JOYPAD_B},{"x",RETRO_DEVICE_ID_JOYPAD_X},
		{"y",RETRO_DEVICE_ID_JOYPAD_Y},{"l",RETRO_DEVICE_ID_JOYPAD_L},{"r",RETRO_DEVICE_ID_JOYPAD_R},
		{"up",RETRO_DEVICE_ID_JOYPAD_UP},{"down",RETRO_DEVICE_ID_JOYPAD_DOWN},
		{"left",RETRO_DEVICE_ID_JOYPAD_LEFT},{"right",RETRO_DEVICE_ID_JOYPAD_RIGHT},
		{"start",RETRO_DEVICE_ID_JOYPAD_START},{"select",RETRO_DEVICE_ID_JOYPAD_SELECT},
	};
	char buf[4096];
	snprintf(buf, sizeof(buf), "%s", e);
	for (char* item = strtok(buf, ";"); item && script_n < 128; item = strtok(NULL, ";")) {
		unsigned f, p, len; char btns[128];
		if (sscanf(item, "%u:%u:%127[^:]:%u", &f, &p, btns, &len) != 4 || p > 1) continue;
		uint32_t b = 0;
		for (char* t = btns; *t; ) {
			char* plus = strchr(t, '+');
			size_t n = plus ? (size_t)(plus - t) : strlen(t);
			for (size_t k = 0; k < sizeof(names) / sizeof(names[0]); k++)
				if (strlen(names[k].name) == n && !strncmp(t, names[k].name, n)) b |= 1u << names[k].id;
			t += n + (plus ? 1 : 0);
		}
		script[script_n].frame = f; script[script_n].player = p;
		script[script_n].length = len; script[script_n].buttons = b; script_n++;
	}
}
static uint32_t script_input(unsigned frame, unsigned player) {
	uint32_t b = 0;
	for (unsigned i = 0; i < script_n; i++)
		if (script[i].player == player && frame >= script[i].frame && frame < script[i].frame + script[i].length)
			b |= script[i].buttons;
	return b;
}

static uint64_t now_us(void) {
	struct timespec ts;
	clock_gettime(CLOCK_MONOTONIC, &ts);
	return (uint64_t)ts.tv_sec * 1000000u + (uint64_t)ts.tv_nsec / 1000u;
}

typedef struct { uint64_t sum, max, n; } Stat;
static void stat_add(Stat* s, uint64_t v) { s->sum += v; s->n++; if (v > s->max) s->max = v; }
static unsigned stat_mean(const Stat* s) { return s->n ? (unsigned)(s->sum / s->n) : 0; }

static void (*core_run)(void);
static bool (*core_ser)(void*, size_t);
static bool (*core_unser)(const void*, size_t);
static size_t state_size;
static void* (*core_mem_data)(unsigned);
static size_t (*core_mem_size)(unsigned);
/* --dual: Netplay's paired cores (Gambatte Dual, mGBA Dual) run both consoles
 * in one core and refuse the one-console retro_serialize; their own
 * retro_dual_* entry points save, load and expose memory for the pair. */
static int dual_mode;
static void* (*dual_mem_data)(unsigned, unsigned);
static size_t (*dual_mem_size)(unsigned, unsigned);

/* The game's own memory, as the shim compares it under rollback: what the
 * console holds, without the emulator's audio output path. 0 if not exposed. */
static uint32_t ram_hash(void) {
	static const unsigned ids[] = { RETRO_MEMORY_SYSTEM_RAM, RETRO_MEMORY_SAVE_RAM };
	uint32_t h = 2166136261u;
	if (dual_mode) {
		for (unsigned c = 0; c < 2; c++)
			for (int r = 0; r < 2; r++) {
				size_t n = dual_mem_size ? dual_mem_size(c, ids[r]) : 0;
				const uint8_t* p = n ? dual_mem_data(c, ids[r]) : NULL;
				for (size_t i = 0; p && i < n; i++) { h ^= p[i]; h *= 16777619u; }
			}
		return h ? h : 1;
	}
	if (!core_mem_data || !core_mem_size || !core_mem_size(RETRO_MEMORY_SYSTEM_RAM)) return 0;
	for (int r = 0; r < 2; r++) {
		size_t n = core_mem_size(ids[r]);
		const uint8_t* p = n ? core_mem_data(ids[r]) : NULL;
		for (size_t i = 0; p && i < n; i++) { h ^= p[i]; h *= 16777619u; }
	}
	return h ? h : 1;
}
static uint32_t ram_hashes_now[4096];

#define MAX_CHECKS 4096
#define MAX_WINDOW 32
#define MAX_SAVE_EVERY 8
#define RING (MAX_WINDOW + MAX_SAVE_EVERY + 1)
static uint8_t* ring[RING];
static unsigned ring_n;           /* slots in use: window + save_every + 1 */
static unsigned save_every = 1;
static Stat st_run, st_replay, st_save, st_load, st_hash, st_tick;
static Stat st_tick_plain, st_tick_kept, st_tick_rb;
static unsigned rb_late, rb_count, rb_replayed;

static void run_frame(unsigned frame, uint32_t p2_xor, bool replay) {
	pad[0] = input_for(frame, 0);
	pad[1] = input_for(frame, 1) ^ p2_xor;
	av_replaying = replay;
	uint64_t t = now_us();
	core_run();
	stat_add(replay ? &st_replay : &st_run, now_us() - t);
	av_replaying = 0;
}

static bool save_frame(unsigned frame, unsigned window) {
	(void)window;
	uint8_t* slot = ring[frame % ring_n];
	uint64_t t = now_us();
	bool ok = core_ser(slot, state_size);
	stat_add(&st_save, now_us() - t);
	return ok;
}

static bool load_frame(unsigned frame, unsigned window) {
	(void)window;
	uint64_t t = now_us();
	bool ok = core_unser(ring[frame % ring_n], state_size);
	stat_add(&st_load, now_us() - t);
	return ok;
}

/* One path. Every frame F: save the state before F, (canon: load it back,)
 * run F. With rollbacks, every `every` frames the last d frames are run wrong
 * first and then replayed from the state saved before them. */
static bool run_path(const uint8_t* start, unsigned frames, unsigned window,
                     unsigned every, bool canon, bool rollbacks, unsigned check,
                     uint32_t* hashes, unsigned* nhashes, uint8_t** first_bad, unsigned bad_at) {
	memset(&st_run, 0, sizeof(st_run)); memset(&st_save, 0, sizeof(st_save));
	memset(&st_load, 0, sizeof(st_load)); memset(&st_hash, 0, sizeof(st_hash));
	memset(&st_tick, 0, sizeof(st_tick)); memset(&st_replay, 0, sizeof(st_replay));
	memset(&st_tick_plain, 0, sizeof(Stat)); memset(&st_tick_kept, 0, sizeof(Stat));
	memset(&st_tick_rb, 0, sizeof(Stat));
	rb_late = rb_count = rb_replayed = 0;
	const unsigned K = save_every;
	if (!core_unser(start, state_size)) return false;
	*nhashes = 0;
	unsigned next_rb = every;
	for (unsigned f = 0; f < frames; f++) {
		uint64_t tick = now_us();
		unsigned depth = 0;
		if (rollbacks && f >= next_rb) {
			depth = 1 + mix(f * 31u + 7u) % window;
			next_rb = f + every;
		}
		/* The frames about to be undone ran on a wrong guess for player 2;
		 * here they are already saved and run, in order, at f-depth..f-1, so
		 * to model that the wrong run happens now: go back, run them wrong,
		 * go back again, run them right. Both passes save as they go, as the
		 * real loop does. */
		uint64_t rb_start = 0;
		if (depth && depth <= f) {
			unsigned from = f - depth;
			/* The last kept state at or before the first wrong frame. */
			unsigned base = from - from % K;
			if (!load_frame(base, window)) return false;
			for (unsigned r = base; r < f; r++) {
				if (r != base && r % K == 0) {
					if (!save_frame(r, window)) return false;
					if (canon && !load_frame(r, window)) return false;
				}
				run_frame(r, r >= from ? (1u << RETRO_DEVICE_ID_JOYPAD_B | 1u << RETRO_DEVICE_ID_JOYPAD_LEFT) : 0, true);
			}
			rb_start = now_us();
			if (!load_frame(base, window)) return false;
			for (unsigned r = base; r < f; r++) {
				if (r != base && r % K == 0) {
					if (!save_frame(r, window)) return false;
					if (canon && !load_frame(r, window)) return false;
				}
				run_frame(r, 0, true);
			}
			rb_count++;
			rb_replayed += f - base;
		}
		const bool kept = f % K == 0;
		if (kept && !save_frame(f, window)) return false;
		if (f % check == 0 && *nhashes < MAX_CHECKS) {
			uint64_t t = now_us();
			hashes[*nhashes] = fnv(ring[f % ring_n], state_size);
			ram_hashes_now[*nhashes] = ram_hash();
			stat_add(&st_hash, now_us() - t);
			if (first_bad && *nhashes == bad_at) {
				*first_bad = malloc(state_size);
				if (*first_bad) memcpy(*first_bad, ring[f % ring_n], state_size);
			}
			(*nhashes)++;
		}
		if (canon && kept && !load_frame(f, window)) return false;
		run_frame(f, 0, false);
		uint64_t end = now_us();
		stat_add(&st_tick, end - tick);
		if (rb_start) {
			stat_add(&st_tick_rb, end - rb_start);
			if (end - rb_start > 16667) rb_late++;
		}
		else stat_add(kept ? &st_tick_kept : &st_tick_plain, end - tick);
	}
	return true;
}

static void print_ticks(const char* name) {
	printf("%-7s: ticks: ordinary %5u/%-6u keeps a state %5u/%-6u rolls back %5u/%-6u us; "
	       "%u rollbacks, %.1f frames replayed each, %u late (%.0f%%)\n",
	       name, stat_mean(&st_tick_plain), (unsigned)st_tick_plain.max,
	       stat_mean(&st_tick_kept), (unsigned)st_tick_kept.max,
	       stat_mean(&st_tick_rb), (unsigned)st_tick_rb.max,
	       rb_count, rb_count ? (double)rb_replayed / rb_count : 0.0,
	       rb_late, rb_count ? 100.0 * rb_late / rb_count : 0.0);
}

static void print_timing(const char* name) {
	printf("%-7s: run %5u/%-6u replay %5u/%-6u save %5u/%-6u load %5u/%-6u hash %5u  tick %5u/%-6u us (mean/worst)\n",
	       name, stat_mean(&st_run), (unsigned)st_run.max,
	       stat_mean(&st_replay), (unsigned)st_replay.max,
	       stat_mean(&st_save), (unsigned)st_save.max,
	       stat_mean(&st_load), (unsigned)st_load.max,
	       stat_mean(&st_hash), stat_mean(&st_tick), (unsigned)st_tick.max);
}

int main(int argc, char** argv) {
	if (argc < 3) {
		fprintf(stderr, "usage: %s <core.so> <rom> [--frames N] [--warm N] [--window W] "
		                "[--every K] [--check N] [--save-every S] [--ra-context|--same-instance] [--avskip] [--dual] [--dump prefix]\n", argv[0]);
		return 2;
	}
	unsigned frames = 1800, warm = 600, window = 8, every = 7, check = 60;
	const char* dump = NULL;
	for (int i = 3; i < argc; i++) {
		if (!strcmp(argv[i], "--frames") && i + 1 < argc) frames = (unsigned)atoi(argv[++i]);
		else if (!strcmp(argv[i], "--warm") && i + 1 < argc) warm = (unsigned)atoi(argv[++i]);
		else if (!strcmp(argv[i], "--window") && i + 1 < argc) window = (unsigned)atoi(argv[++i]);
		else if (!strcmp(argv[i], "--every") && i + 1 < argc) every = (unsigned)atoi(argv[++i]);
		else if (!strcmp(argv[i], "--check") && i + 1 < argc) check = (unsigned)atoi(argv[++i]);
		else if (!strcmp(argv[i], "--save-every") && i + 1 < argc) save_every = (unsigned)atoi(argv[++i]);
		else if (!strcmp(argv[i], "--dump") && i + 1 < argc) dump = argv[++i];
		else if (!strcmp(argv[i], "--ra-context")) savestate_context = RETRO_SAVESTATE_CONTEXT_ROLLBACK_NETPLAY;
		else if (!strcmp(argv[i], "--same-instance")) savestate_context = RETRO_SAVESTATE_CONTEXT_RUNAHEAD_SAME_INSTANCE;
		else if (!strcmp(argv[i], "--avskip")) av_skip = 1;
		else if (!strcmp(argv[i], "--dual")) dual_mode = 1;
		else if (!strcmp(argv[i], "--no-y")) no_y = 1;
		else if (!strcmp(argv[i], "--no-context") || !strcmp(argv[i], "--no-avskip")) {}
	}
	if (window < 1) window = 1;
	if (window > MAX_WINDOW) window = MAX_WINDOW;
	if (every <= window) every = window + 1;
	if (!check) check = 60;
	if (save_every < 1) save_every = 1;
	if (save_every > MAX_SAVE_EVERY) save_every = MAX_SAVE_EVERY;
	/* A checked frame has to be a kept one. */
	if (check % save_every) check += save_every - check % save_every;
	ring_n = window + save_every + 1;
	snprintf(sysdir, sizeof(sysdir), "%s", getenv("SYSDIR") ? getenv("SYSDIR") : "/tmp");

	handle = dlopen(argv[1], RTLD_NOW | RTLD_LOCAL);
	if (!handle) { fprintf(stderr, "dlopen: %s\n", dlerror()); return 1; }
	void (*set_env)(retro_environment_t)        = SYM(void(*)(retro_environment_t), "retro_set_environment");
	void (*set_video)(retro_video_refresh_t)    = SYM(void(*)(retro_video_refresh_t), "retro_set_video_refresh");
	void (*set_audio)(retro_audio_sample_t)     = SYM(void(*)(retro_audio_sample_t), "retro_set_audio_sample");
	void (*set_batch)(retro_audio_sample_batch_t) = SYM(void(*)(retro_audio_sample_batch_t), "retro_set_audio_sample_batch");
	void (*set_poll)(retro_input_poll_t)        = SYM(void(*)(retro_input_poll_t), "retro_set_input_poll");
	void (*set_input)(retro_input_state_t)      = SYM(void(*)(retro_input_state_t), "retro_set_input_state");
	void (*set_port)(unsigned, unsigned)        = SYM(void(*)(unsigned, unsigned), "retro_set_controller_port_device");
	void (*init)(void)                          = SYM(void(*)(void), "retro_init");
	bool (*load_game)(const struct retro_game_info*) = SYM(bool(*)(const struct retro_game_info*), "retro_load_game");
	size_t (*ser_size)(void)                    = SYM(size_t(*)(void), "retro_serialize_size");
	void (*get_info)(struct retro_system_info*) = SYM(void(*)(struct retro_system_info*), "retro_get_system_info");
	core_run   = SYM(void(*)(void), "retro_run");
	core_ser   = SYM(bool(*)(void*, size_t), "retro_serialize");
	core_unser = SYM(bool(*)(const void*, size_t), "retro_unserialize");
	core_mem_data = SYM(void*(*)(unsigned), "retro_get_memory_data");
	core_mem_size = SYM(size_t(*)(unsigned), "retro_get_memory_size");
	if (dual_mode) {
		ser_size   = SYM(size_t(*)(void), "retro_dual_serialize_size");
		core_ser   = SYM(bool(*)(void*, size_t), "retro_dual_serialize");
		core_unser = SYM(bool(*)(const void*, size_t), "retro_dual_unserialize");
		dual_mem_data = SYM(void*(*)(unsigned, unsigned), "retro_dual_get_memory_data");
		dual_mem_size = SYM(size_t(*)(unsigned, unsigned), "retro_dual_get_memory_size");
		if (!ser_size || !core_ser || !core_unser) {
			fprintf(stderr, "--dual: core has no retro_dual_serialize\n");
			return 1;
		}
	}
	if (!set_env || !init || !load_game || !core_run || !ser_size || !core_ser || !core_unser) {
		fprintf(stderr, "core is missing required entry points\n");
		return 1;
	}

	struct retro_system_info info;
	memset(&info, 0, sizeof(info));
	if (get_info) get_info(&info);
	printf("core   : %s %s\n", info.library_name ? info.library_name : "?",
	       info.library_version ? info.library_version : "?");

	set_env(env_cb);
	init();
	if (set_video) set_video(video_cb);
	if (set_audio) set_audio(audio_cb);
	if (set_batch) set_batch(batch_cb);
	if (set_poll)  set_poll(poll_cb);
	if (set_input) set_input(input_cb);

	struct retro_game_info game;
	memset(&game, 0, sizeof(game));
	game.path = argv[2];
	if (!info.need_fullpath) {
		FILE* rom = fopen(argv[2], "rb");
		if (!rom) { fprintf(stderr, "cannot read %s\n", argv[2]); return 1; }
		fseek(rom, 0, SEEK_END);
		long length = ftell(rom);
		fseek(rom, 0, SEEK_SET);
		void* data = length > 0 ? malloc((size_t)length) : NULL;
		if (!data || fread(data, 1, (size_t)length, rom) != (size_t)length) {
			fprintf(stderr, "cannot load %s\n", argv[2]);
			return 1;
		}
		fclose(rom);
		game.data = data;
		game.size = (size_t)length;
	}
	if (!load_game(&game)) { fprintf(stderr, "retro_load_game failed\n"); return 1; }
	if (set_port) { set_port(0, RETRO_DEVICE_JOYPAD); set_port(1, RETRO_DEVICE_JOYPAD); }

	script_load();
	for (unsigned i = 0; i < warm; i++) {
		if (script_n) { pad[0] = script_input(i, 0); pad[1] = script_input(i, 1); }
		else { pad[0] = input_for(i, 0); pad[1] = 0; }
		core_run();
	}
	state_size = ser_size();
	if (core_mem_size) {
		/* What a game-memory check sees: the system's RAM and save RAM, and
		 * a linked second console's (0x200 | id, Netplay's builds). */
		static const unsigned mids[] = { RETRO_MEMORY_SAVE_RAM, RETRO_MEMORY_SYSTEM_RAM, RETRO_MEMORY_VIDEO_RAM,
		                                 0x200 | RETRO_MEMORY_SAVE_RAM, 0x200 | RETRO_MEMORY_SYSTEM_RAM };
		printf("memory :");
		for (size_t i = 0; i < sizeof(mids) / sizeof(mids[0]); i++)
			printf(" %#x=%zu", mids[i], core_mem_size(mids[i]));
		printf("\n");
	}
	printf("state  : %zu bytes; %u frames after %u warm-up, window %u, a rollback every %u, check every %u, a state kept every %u\n",
	       state_size, frames, warm, window, every, check, save_every);
	if (!state_size) return 1;

	for (unsigned i = 0; i < ring_n; i++) {
		if (posix_memalign((void**)&ring[i], 16, state_size)) return 1;
		memset(ring[i], 0, state_size);
	}
	uint8_t* start = NULL;
	if (posix_memalign((void**)&start, 16, state_size)) return 1;
	memset(start, 0, state_size);
	if (!core_ser(start, state_size)) { fprintf(stderr, "retro_serialize failed\n"); return 1; }

	static uint32_t h[4][MAX_CHECKS];
	static uint32_t ram[4][MAX_CHECKS];
	unsigned n[4] = { 0, 0, 0, 0 };
	static const char* names[4] = { "plain0", "plain1", "canon0", "canon1" };
	for (int p = 0; p < 4; p++) {
		if (!run_path(start, frames, window, every, p >= 2, p & 1, check, h[p], &n[p], NULL, 0)) {
			printf("%s: save or load FAILED\n", names[p]);
			return 1;
		}
		print_timing(names[p]);
		print_ticks(names[p]);
		memcpy(ram[p], ram_hashes_now, sizeof(ram[p]));
	}

	int verdict[2], ram_verdict[2];
	for (int pair = 0; pair < 2; pair++) {
		const uint32_t* a = h[pair * 2];
		const uint32_t* b = h[pair * 2 + 1];
		unsigned bad = 0, first = 0;
		for (unsigned i = 0; i < n[pair * 2]; i++)
			if (a[i] != b[i]) { if (!bad) first = i; bad++; }
		verdict[pair] = !bad;
		unsigned ram_bad = 0, ram_first = 0;
		for (unsigned i = 0; i < n[pair * 2]; i++)
			if (ram[pair * 2][i] != ram[pair * 2 + 1][i]) { if (!ram_bad) ram_first = i; ram_bad++; }
		ram_verdict[pair] = ram[pair * 2][0] && !ram_bad;
		if (!ram[pair * 2][0]) printf("%s ram: not exposed by this core\n", pair ? "canon" : "plain");
		else if (ram_bad) printf("%s ram: DIFFERS at %u of %u checks, first at frame %u\n",
		                         pair ? "canon" : "plain", ram_bad, n[pair * 2], ram_first * check);
		else printf("%s ram: identical at all %u checks\n", pair ? "canon" : "plain", n[pair * 2]);
		if (bad) printf("%s : DIFFERS at %u of %u checks, first at frame %u\n",
		                pair ? "canon " : "plain ", bad, n[pair * 2], first * check);
		else     printf("%s : identical at all %u checks (final %08x)\n",
		                pair ? "canon " : "plain ", n[pair * 2], a[n[pair * 2] - 1]);
		if (bad && dump) {
			for (int side = 0; side < 2; side++) {
				uint8_t* blob = NULL;
				unsigned dummy = 0;
				static uint32_t scratch[MAX_CHECKS];
				run_path(start, first * check + 1, window, every, pair, side, check,
				         scratch, &dummy, &blob, first);
				char path[600];
				snprintf(path, sizeof(path), "%s.%s%d", dump, pair ? "canon" : "plain", side);
				FILE* f = blob ? fopen(path, "wb") : NULL;
				if (f) { fwrite(blob, 1, state_size, f); fclose(f); printf("dumped : %s\n", path); }
				free(blob);
			}
		}
	}
	/* Do the two disciplines even describe the same game? Informational: a
	 * core whose load is exact gives the same hashes down all four. */
	unsigned same = 0;
	for (unsigned i = 0; i < n[0]; i++) if (h[0][i] == h[2][i]) same++;
	printf("load   : %s (plain0 and canon0 agree at %u of %u checks)\n",
	       same == n[0] ? "exact" : "not exact", same, n[0]);
	/* STATE: whole saved states agree. RAM: the game's memory agrees and the
	 * states differ only outside it (audio output residue, as a rule). */
	printf("verdict: %s\n", verdict[0] ? "ROLLBACK-OK" : ram_verdict[0] ? "ROLLBACK-OK-RAM"
	       : verdict[1] ? "ROLLBACK-CANON" : ram_verdict[1] ? "ROLLBACK-CANON-RAM" : "ROLLBACK-NO");
	return 0;
}
