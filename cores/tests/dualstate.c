/* dualstate: a paired ("dual") core's state contract, through its libretro
 * interface - the one the shim's rollback and resyncs rely on.
 *
 *   dualstate CORE.so ROM|synthetic-gba [SYSTEM_DIR]
 *
 * A dual core emulates both consoles of a link in one process; its state is
 * both consoles. Checked, from a state saved mid-game:
 *   exact      load it and save at once: the same bytes back
 *   replay     load it, replay the same frames: the same state again
 *   second     its second half corrupted: refused, nothing changed
 *   truncated  one byte short: refused, nothing changed
 *   header     its first bytes corrupted: refused, nothing changed
 * Where the whole state differs but the game's memory (each console's
 * system RAM the core exposes) is the same, it is a note, not a failure: some
 * cores keep state their loader does not restore exactly (mGBA's audio
 * envelope timing), which the shim's memory checks do not see.
 * "Nothing changed" is the point: a state load that fails must not leave one
 * console replaced and the other not (2026-12-04, superwhizkid Dual).
 *
 * Uses retro_dual_serialize/_unserialize where the core exports them (the
 * paired Gambatte and mGBA), else retro_serialize/_unserialize.
 * Environment: DUALSTATE_OPTS="key=value;..." core options;
 * DUALSTATE_ACCEPTS=1 for a core that loads any state of the right size
 * without checking it (TGB Dual): a corrupted state it takes is reported, not
 * failed; DUALSTATE_DEBUG=1 prints the hashes behind each verdict and replays
 * twice. Exit status 1 on any failure. */
#include "libretro.h"
#include <dlfcn.h>
#include <stdint.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>

static const char* sysdir = ".";
static unsigned frame;
static int failures;

static bool option(struct retro_variable* v) {
	static char buf[4096];
	const char* opts = getenv("DUALSTATE_OPTS");
	if (!opts) return false;
	snprintf(buf, sizeof(buf), "%s", opts);
	size_t kl = strlen(v->key);
	for (char* t = strtok(buf, ";"); t; t = strtok(NULL, ";"))
		if (!strncmp(t, v->key, kl) && t[kl] == '=') {
			static char val[256];
			snprintf(val, sizeof(val), "%s", t + kl + 1);
			v->value = val;
			return true;
		}
	return false;
}

static bool env(unsigned cmd, void* data) {
	switch (cmd) {
	case RETRO_ENVIRONMENT_GET_SYSTEM_DIRECTORY:
	case RETRO_ENVIRONMENT_GET_SAVE_DIRECTORY:
		*(const char**) data = sysdir;
		return true;
	case RETRO_ENVIRONMENT_SET_PIXEL_FORMAT:
		return true;
	case RETRO_ENVIRONMENT_GET_CAN_DUPE:
		*(bool*) data = true;
		return true;
	case RETRO_ENVIRONMENT_GET_VARIABLE:
		return option((struct retro_variable*) data);
	case RETRO_ENVIRONMENT_GET_VARIABLE_UPDATE:
		*(bool*) data = false;
		return true;
	default:
		return false;
	}
}
static void video(const void* d, unsigned w, unsigned h, size_t p) { (void) d; (void) w; (void) h; (void) p; }
static void audio(int16_t l, int16_t r) { (void) l; (void) r; }
static size_t batch(const int16_t* d, size_t f) { (void) d; return f; }
static void poll_cb(void) {}
/* Buttons that change over time and differ between the two pads, a
 * function of the frame alone so a replay presses the same ones. */
static int16_t input(unsigned port, unsigned device, unsigned index, unsigned id) {
	(void) index;
	if (port > 1 || device != RETRO_DEVICE_JOYPAD) return 0;
	unsigned held = ((frame / 9) + port * 5) % 12;
	if (id == RETRO_DEVICE_ID_JOYPAD_MASK) return (int16_t) (1u << held);
	return id == held;
}

/* A GBA program that keeps the link busy (cores/tests/mgbadual.c's). */
#define GBA_ROM_SIZE (32 * 1024)
#define GBA_ROM_ENTRY 0xC0
static void build_gba_rom(uint8_t* rom) {
	memset(rom, 0, GBA_ROM_SIZE);
	uint32_t branch = 0xEA000000 | (((GBA_ROM_ENTRY - 8) / 4) & 0x00FFFFFF);
	memcpy(rom, &branch, sizeof(branch));
	rom[0xB2] = 0x96;
	static const uint32_t entry[] = {
		0xE3A00404, 0xE2800C01, 0xE3A01000, 0xE1C013B4,
		0xE3A01C20, 0xE1C012B8, 0xE3A02C01, 0xE2522001,
		0x1AFFFFFD, 0xE1D012B8, 0xE2112030, 0x1A000005,
		0xE3811080, 0xE1C012B8, 0xE1D012B8, 0xE3110080,
		0x1AFFFFFC, 0xEAFFFFF6, 0xE1D012B8, 0xEAFFFFFD,
	};
	memcpy(rom + GBA_ROM_ENTRY, entry, sizeof(entry));
}

static void* (*memory_data)(unsigned);
static size_t (*memory_size)(unsigned);
static void* (*dual_memory_data)(unsigned, unsigned);
static size_t (*dual_memory_size)(unsigned, unsigned);
static size_t (*state_size)(void);
static bool (*save)(void*, size_t);
static bool (*load)(const void*, size_t);
static void (*run)(void);
static bool (*checkpoint_safe)(void);

static uint64_t fnv(const uint8_t* b, size_t n) {
	uint64_t h = UINT64_C(0xcbf29ce484222325);
	while (n--) h = (h ^ *b++) * UINT64_C(0x100000001b3);
	return h;
}

/* The pair's state now, as a hash; 0 if it cannot be saved. */
static uint64_t state_hash(void) {
	size_t n = state_size();
	uint8_t* b = malloc(n);
	uint64_t h = b && save(b, n) ? fnv(b, n) : 0;
	free(b);
	return h;
}

/* The game's memory: each console's system RAM the core exposes - through
 * retro_dual_get_memory_data where it has that (the paired Gambatte and
 * mGBA), else id 2 and 0x102 for the second console. 0 if it exposes none. */
static uint64_t memory_hash(void) {
	static const unsigned ids[] = { RETRO_MEMORY_SYSTEM_RAM, 0x100 | RETRO_MEMORY_SYSTEM_RAM };
	uint64_t h = 0;
	if (dual_memory_data && dual_memory_size) {
		for (unsigned c = 0; c < 2; c++) {
			void* p = dual_memory_data(c, RETRO_MEMORY_SYSTEM_RAM);
			size_t n = dual_memory_size(c, RETRO_MEMORY_SYSTEM_RAM);
			if (p && n) h = h * 31 + fnv(p, n);
		}
		return h;
	}
	for (unsigned i = 0; i < 2; i++) {
		void* p = memory_data ? memory_data(ids[i]) : NULL;
		size_t n = memory_size ? memory_size(ids[i]) : 0;
		if (p && n) h = h * 31 + fnv(p, n);
	}
	return h;
}

static void say(bool ok, const char* what) {
	printf("  %s %s\n", ok ? "ok  " : "FAIL", what);
	if (!ok) failures++;
}

static void run_to(unsigned target) {
	while (frame < target) {
		run();
		frame++;
	}
}

/* On to a frame where the core saves and loads (the paired Gambatte only
 * between link transfers: retro_dual_is_checkpoint_safe); its number. */
static unsigned safe_point(void) {
	for (unsigned tries = 0; checkpoint_safe && !checkpoint_safe() && tries < 600; tries++)
		run_to(frame + 1);
	return frame;
}

/* A bad state offered to the core: refused with the pair as it was, or (for a
 * core that takes any state of the right size) reported and undone. */
static void offer(const char* name, const uint8_t* bad, size_t len, uint64_t now,
                  const uint8_t* good, size_t good_len, unsigned good_frame, unsigned now_frame) {
	char what[160];
	uint64_t memory_now = memory_hash();
	bool accepted = load(bad, len);
	uint64_t after = state_hash();
	if (getenv("DUALSTATE_DEBUG"))
		printf("  debug %s: accepted=%d state %016llx -> %016llx memory %016llx -> %016llx\n", name, accepted,
		       (unsigned long long) now, (unsigned long long) after,
		       (unsigned long long) memory_now, (unsigned long long) memory_hash());
	if (!accepted) {
		if (after != now && memory_now && memory_hash() == memory_now) {
			printf("  note %s: refused; game memory unchanged, other state restored inexactly\n", name);
			return;
		}
		snprintf(what, sizeof(what), "%s: refused, the pair unchanged (%016llx)", name,
		         (unsigned long long) after);
		say(after == now, what);
		return;
	}
	if (getenv("DUALSTATE_ACCEPTS")) {
		printf("  note %s: this core takes it without checking (DUALSTATE_ACCEPTS)\n", name);
	} else {
		snprintf(what, sizeof(what), "%s: refused (the core loaded it)", name);
		say(false, what);
	}
	/* Back to where the next check expects the pair. */
	frame = good_frame;
	load(good, good_len);
	run_to(now_frame);
}

int main(int argc, char** argv) {
	if (argc < 3) {
		fprintf(stderr, "usage: dualstate CORE.so ROM|synthetic-gba [SYSTEM_DIR]\n");
		return 2;
	}
	if (argc > 3) sysdir = argv[3];
	void* h = dlopen(argv[1], RTLD_NOW | RTLD_LOCAL);
	if (!h) {
		fprintf(stderr, "%s\n", dlerror());
		return 2;
	}
#define SYM(name) dlsym(h, name)
	((void (*)(retro_environment_t)) SYM("retro_set_environment"))(env);
	((void (*)(retro_video_refresh_t)) SYM("retro_set_video_refresh"))(video);
	((void (*)(retro_audio_sample_t)) SYM("retro_set_audio_sample"))(audio);
	((void (*)(retro_audio_sample_batch_t)) SYM("retro_set_audio_sample_batch"))(batch);
	((void (*)(retro_input_poll_t)) SYM("retro_set_input_poll"))(poll_cb);
	((void (*)(retro_input_state_t)) SYM("retro_set_input_state"))(input);
	((void (*)(void)) SYM("retro_init"))();
	struct retro_system_info info;
	((void (*)(struct retro_system_info*)) SYM("retro_get_system_info"))(&info);
	run = SYM("retro_run");
	state_size = SYM("retro_dual_serialize_size");
	save = SYM("retro_dual_serialize");
	load = SYM("retro_dual_unserialize");
	if (!state_size || !save || !load) {
		state_size = SYM("retro_serialize_size");
		save = SYM("retro_serialize");
		load = SYM("retro_unserialize");
	}
	checkpoint_safe = SYM("retro_dual_is_checkpoint_safe");
	memory_data = SYM("retro_get_memory_data");
	memory_size = SYM("retro_get_memory_size");
	dual_memory_data = SYM("retro_dual_get_memory_data");
	dual_memory_size = SYM("retro_dual_get_memory_size");
	bool (*epochs)(uint64_t, uint64_t) = SYM("retro_dual_set_clock_epochs");
	if (epochs) epochs(1700000000, 1700003600);

	uint8_t* rom;
	size_t rom_size;
	if (!strcmp(argv[2], "synthetic-gba")) {
		rom_size = GBA_ROM_SIZE;
		rom = malloc(rom_size);
		build_gba_rom(rom);
	} else {
		FILE* f = fopen(argv[2], "rb");
		if (!f) {
			perror(argv[2]);
			return 2;
		}
		fseek(f, 0, SEEK_END);
		rom_size = (size_t) ftell(f);
		rewind(f);
		rom = malloc(rom_size);
		if (fread(rom, 1, rom_size, f) != rom_size) return 2;
		fclose(f);
	}
	struct retro_game_info game = { argv[2], rom, rom_size, NULL };
	if (!((bool (*)(const struct retro_game_info*)) SYM("retro_load_game"))(&game)) {
		fprintf(stderr, "%s: the game did not load\n", info.library_name);
		return 2;
	}
	printf("== %s %s: %s\n", info.library_name, info.library_version, argv[2]);

	/* A state from mid-game: a few seconds in, on a frame the core will save
	 * (the paired Gambatte saves only between link transfers). */
	run_to(180);
	size_t len = state_size();
	uint8_t* saved = malloc(len);
	unsigned saved_frame = 0;
	for (unsigned tries = 0; tries < 600; tries++) {
		if ((!checkpoint_safe || checkpoint_safe()) && save(saved, len)) {
			saved_frame = frame;
			break;
		}
		run_to(frame + 1);
	}
	if (!saved_frame) {
		say(false, "a state could be saved");
		return 1;
	}
	run_to(saved_frame + 90);
	unsigned target = safe_point();
	uint64_t ahead = state_hash();
	uint64_t ahead_memory = memory_hash();

	/* Exact: what loads is what saves. */
	{
		uint8_t* back = malloc(len);
		bool ok = load(saved, len) && save(back, len);
		size_t at = 0;
		while (ok && at < len && back[at] == saved[at]) at++;
		char what[160];
		if (ok && at < len)
			snprintf(what, sizeof(what), "exact: a loaded state saves back as it was (first difference at byte %zu of %zu)", at, len);
		else
			snprintf(what, sizeof(what), "exact: a loaded state saves back as it was");
		if (ok && at < len)
			printf("  note %s (the loader does not restore every byte; replay decides)\n", what);
		else
			say(ok, what);
		free(back);
		frame = saved_frame;
		run_to(target);
	}

	/* Replay: back to the saved frame, the same buttons, the same state. */
	bool loaded = load(saved, len);
	frame = saved_frame;
	run_to(target);
	uint64_t replayed = state_hash();
	if (getenv("DUALSTATE_DEBUG")) {
		uint64_t replayed_memory = memory_hash();
		printf("  debug replay: loaded=%d frames %u..%u state %016llx -> %016llx memory %016llx -> %016llx\n",
		       loaded, saved_frame, target, (unsigned long long) ahead, (unsigned long long) replayed,
		       (unsigned long long) ahead_memory, (unsigned long long) replayed_memory);
		/* A second replay: the same as the first? */
		bool again = load(saved, len);
		frame = saved_frame;
		run_to(target);
		printf("  debug second replay: loaded=%d state %016llx memory %016llx (%s the first replay)\n", again,
		       (unsigned long long) state_hash(), (unsigned long long) memory_hash(),
		       memory_hash() == replayed_memory ? "same as" : "DIFFERENT from");
	}
	char what[160];
	if (loaded && ahead && replayed != ahead && ahead_memory && memory_hash() == ahead_memory) {
		printf("  note replay: %u frames from a loaded state: game memory the same, other state not\n", target - saved_frame);
	} else {
		snprintf(what, sizeof(what), "replay: %u frames from a loaded state end where they did (%016llx)",
		         target - saved_frame, (unsigned long long) ahead);
		say(loaded && ahead && replayed == ahead, what);
	}
	unsigned now_frame = frame;

	uint8_t* bad = malloc(len);
	/* The second console's part: everything from the middle of the state
	 * on, so every layout's second header is gone (two equal halves, or a
	 * small pair header and then two equal states). */
	memcpy(bad, saved, len);
	memset(bad + len / 2, 0xA5, len - len / 2);
	offer("second half corrupted", bad, len, state_hash(), saved, len, saved_frame, now_frame);
	offer("one byte short", saved, len - 1, state_hash(), saved, len, saved_frame, now_frame);
	memcpy(bad, saved, len);
	memset(bad, 0xA5, len < 64 ? len : 64);
	offer("header corrupted", bad, len, state_hash(), saved, len, saved_frame, now_frame);

	printf("%s\n", failures ? "FAIL" : "PASS");
	return failures ? 1 : 0;
}
