
// Bring both sides to a bit-identical starting point. The host ships its state;
// the client adopts it. Without this the two simulations differ from frame one
// and every synced input afterwards is meaningless.
// Identify the emulator, not the game. Two devices can run the same ROM under
// genuinely different cores.
static uint32_t core_identity_logged(bool log) {
	struct retro_system_info info;
	memset(&info, 0, sizeof(info));
	core.get_system_info(&info);

	uint32_t h = 2166136261u;
	const char* parts[2] = { info.library_name, info.library_version };
	/* Test only, with the relaxed identity: spruce's arqGBA counts as the
	 * armGBA it was renamed from, to measure whether the two builds keep
	 * step. A normal session never pairs them (separate engines). */
	if (relaxed_identity() && core_is_arqgba()) parts[0] = "armGBA";
	for (int i = 0; i < (relaxed_identity() ? 1 : 2); i++)
		for (const char* p = parts[i]; p && *p; p++) { h ^= (uint8_t)*p; h *= 16777619u; }

	/* Serialize size differs between builds far more often than the version
	 * string does, so fold it in.
	 *
	 * Not for instanced link. There the state covers *both* consoles, so the
	 * size depends on which two cartridges are loaded - and identity is
	 * exchanged before the pair is rebuilt with one cartridge each, when the two
	 * devices still hold their own game twice. Two handhelds carrying Red and
	 * Blue would read as different builds. The paired ABI version answers the
	 * same question without depending on content. */
	size_t sz = dual_link_mode ? (size_t)core.dual_get_abi_version()
	                           : core.serialize_size();
	h ^= (uint32_t)sz;
	h *= 16777619u;

	/* Log the inputs, not just the hash. A single number tells you two builds
	 * disagree but not which field disagrees - and "same version string, still
	 * a mismatch" is exactly the case worth telling apart, because a differing
	 * serialize_size means the two sides cannot exchange state at all, while a
	 * differing version is only a build to line up. Handshakes log it; the
	 * host's checkpoint, written every few seconds, does not. */
	if (log) shim_log("core identity: name='%s' version='%s' %s=%zu -> %08x\n",
	         info.library_name ? info.library_name : "?",
	         info.library_version ? info.library_version : "?",
	         dual_link_mode ? "paired_abi" : "serialize_size", sz, h);
	return h;
}

static uint32_t core_identity(void) { return core_identity_logged(true); }

#define AUTHORITATIVE_MAGIC 0x4E505356u /* NPSV */
#define AUTHORITATIVE_VERSION 1u

typedef struct __attribute__((packed)) {
	uint32_t magic;
	uint32_t version;
	uint32_t state_size;
	uint32_t sram_size;
	uint32_t rtc_size;
} AuthoritativeHeader;

static uint32_t hash_bytes(const void* data, size_t len);

/* The save memory the core reported right after the game loaded. PicoDrive
 * reports its whole SRAM at frame 0 and nothing later while the game has not
 * written to it, so a device joining mid-game (frame 0) and a host already
 * playing disagreed and the joiner was refused as another game. Every device
 * measures at load, so the size at load - or more, if the game grows it - is
 * the one all of them use. */
static size_t sram_at_load;

static void note_memory_at_load(void) {
	sram_at_load = core.get_memory_size(RETRO_MEMORY_SAVE_RAM);
}

static bool core_memory_sizes(Core* target, uint32_t* sram_size, uint32_t* rtc_size) {
	size_t sram = target->get_memory_size(RETRO_MEMORY_SAVE_RAM);
	if (target == &core && sram < sram_at_load && core.get_memory_data(RETRO_MEMORY_SAVE_RAM))
		sram = sram_at_load;
	size_t rtc = target->get_memory_size(RETRO_MEMORY_RTC);
	if (sram > UINT32_MAX || rtc > UINT32_MAX) return false;
	*sram_size = (uint32_t)sram;
	*rtc_size = (uint32_t)rtc;
	return true;
}

static bool persistent_memory_sizes(uint32_t* sram_size, uint32_t* rtc_size) {
	return core_memory_sizes(&core, sram_size, rtc_size);
}

#define DUAL_MEMORY_MAGIC 0x47424d45u /* GBME */
typedef struct __attribute__((packed)) {
	uint32_t magic;
	uint32_t sram_size;
	uint32_t rtc_size;
} DualMemoryHeader;

static bool dual_memory_sizes(unsigned console, uint32_t* sram_size, uint32_t* rtc_size) {
	size_t sram = core.dual_get_memory_size(console, RETRO_MEMORY_SAVE_RAM);
	size_t rtc = core.dual_get_memory_size(console, RETRO_MEMORY_RTC);
	if (sram > UINT32_MAX || rtc > UINT32_MAX) return false;
	*sram_size = (uint32_t)sram;
	*rtc_size = (uint32_t)rtc;
	return true;
}

static bool capture_dual_memory(unsigned console, void** out, size_t* out_len) {
	uint32_t sram_size = 0, rtc_size = 0;
	if (!dual_memory_sizes(console, &sram_size, &rtc_size)) return false;
	size_t total = sizeof(DualMemoryHeader) + (size_t)sram_size + rtc_size;
	if (total > NETLINK_MAX_STATE) return false;
	void* sram = sram_size ? core.dual_get_memory_data(console, RETRO_MEMORY_SAVE_RAM) : NULL;
	void* rtc = rtc_size ? core.dual_get_memory_data(console, RETRO_MEMORY_RTC) : NULL;
	if ((sram_size && !sram) || (rtc_size && !rtc)) return false;
	uint8_t* data = malloc(total);
	if (!data) return false;
	DualMemoryHeader h = { htonl(DUAL_MEMORY_MAGIC), htonl(sram_size), htonl(rtc_size) };
	memcpy(data, &h, sizeof(h));
	if (sram_size) memcpy(data + sizeof(h), sram, sram_size);
	if (rtc_size) memcpy(data + sizeof(h) + sram_size, rtc, rtc_size);
	*out = data;
	*out_len = total;
	return true;
}

static bool apply_dual_memory(unsigned console, const void* input, size_t len) {
	if (!input || len < sizeof(DualMemoryHeader)) return false;
	DualMemoryHeader wire;
	memcpy(&wire, input, sizeof(wire));
	uint32_t magic = ntohl(wire.magic);
	uint32_t sram_size = ntohl(wire.sram_size);
	uint32_t rtc_size = ntohl(wire.rtc_size);
	uint32_t local_sram = 0, local_rtc = 0;
	if (magic != DUAL_MEMORY_MAGIC ||
	    len != sizeof(wire) + (size_t)sram_size + rtc_size ||
	    !dual_memory_sizes(console, &local_sram, &local_rtc) ||
	    sram_size != local_sram || rtc_size != local_rtc)
		return false;
	void* sram = sram_size ? core.dual_get_memory_data(console, RETRO_MEMORY_SAVE_RAM) : NULL;
	void* rtc = rtc_size ? core.dual_get_memory_data(console, RETRO_MEMORY_RTC) : NULL;
	if ((sram_size && !sram) || (rtc_size && !rtc)) return false;
	const uint8_t* data = input;
	if (sram_size) memcpy(sram, data + sizeof(wire), sram_size);
	if (rtc_size) memcpy(rtc, data + sizeof(wire) + sram_size, rtc_size);
	return true;
}

static bool parse_authoritative_state(const void* data, size_t len,
		AuthoritativeHeader* parsed) {
	if (!data || len < sizeof(AuthoritativeHeader)) return false;
	AuthoritativeHeader wire;
	memcpy(&wire, data, sizeof(wire));
	AuthoritativeHeader h = {
		.magic = ntohl(wire.magic),
		.version = ntohl(wire.version),
		.state_size = ntohl(wire.state_size),
		.sram_size = ntohl(wire.sram_size),
		.rtc_size = ntohl(wire.rtc_size),
	};
	uint64_t payload64 = (uint64_t)h.state_size + h.sram_size + h.rtc_size;
	if (h.magic != AUTHORITATIVE_MAGIC || h.version != AUTHORITATIVE_VERSION ||
	    payload64 > NETLINK_MAX_STATE - sizeof(AuthoritativeHeader) ||
	    len != sizeof(AuthoritativeHeader) + (size_t)payload64)
		return false;
	if (parsed) *parsed = h;
	return true;
}

/* PCSX-ReARMed before upstream 3960ac04 mallocs its GPU freeze block, and gpulib
 * fills only ulControl[0..15] and [0xe0..0xe7]: the rest of the table is heap
 * garbage. Two devices in identical emulated state then serialize differently,
 * so every check reported a desync (Crash Team Racing on spruce, whose core is
 * febf224, 2026-11-05; load reads none of those words). Zero them, wherever the
 * core came from. The layout is checked, not assumed: header, save version and
 * the freeze version gpulib's block starts with. */
#define PCSX_SAVE_VERSION 0x8b410006u
#define PCSX_GPU_FREEZE   (32 + 4 + 1 + 128 * 96 * 3 + 0x200000 + 0x80000 + 0x10000 + 792)

static void scrub_core_state(uint8_t* state, size_t size) {
	if (size < PCSX_GPU_FREEZE + 8 + 256 * 4 || memcmp(state, "STv4 PCSX", 9)) return;
	uint32_t version, freeze_version;
	memcpy(&version, state + 32, 4);
	memcpy(&freeze_version, state + PCSX_GPU_FREEZE, 4);
	if (version != PCSX_SAVE_VERSION || freeze_version != 1) return;
	uint8_t* control = state + PCSX_GPU_FREEZE + 8;
	memset(control + 16 * 4, 0, (0xe0 - 16) * 4);
	memset(control + 0xe8 * 4, 0, (0x100 - 0xe8) * 4);
}

/* Package the core state together with the raw persistent-memory regions. The
 * files that minarch used to populate those regions (.sav, .srm, compressed or
 * otherwise) never enter the protocol. */
/* The core always gets a 16-byte-aligned state buffer. armGBA's 32-bit build
 * zeroes 64-bit fields of its state with alignment-hinted NEON stores
 * (vst1.64 [rN:64]); handed the state right after our 20-byte header, which
 * malloc leaves 4 bytes off, it took SIGBUS on the A30 - an ARMv7 kernel fixes
 * up misaligned integer accesses but not NEON/VFP ones. A frontend's own
 * save-state buffers are aligned, which is why only Netplay hit it. Measured
 * on the A30 with Mario Kart: any base that is not 8-aligned faults, in every
 * link mode. An aligned destination costs nothing; anything else goes through
 * an aligned copy. */
static bool core_serialize_aligned(Core* target, void* dst, size_t n) {
	if (!((uintptr_t)dst & 15)) return target->serialize(dst, n);
	void* tmp = NULL;
	if (posix_memalign(&tmp, 16, n)) return false;
	memset(tmp, 0, n);
	bool ok = target->serialize(tmp, n);
	if (ok) memcpy(dst, tmp, n);
	free(tmp);
	return ok;
}

static bool core_unserialize_aligned(Core* target, const void* src, size_t n) {
	if (!((uintptr_t)src & 15)) return target->unserialize(src, n);
	void* tmp = NULL;
	if (posix_memalign(&tmp, 16, n)) return false;
	memcpy(tmp, src, n);
	bool ok = target->unserialize(tmp, n);
	free(tmp);
	return ok;
}

/* Some cores cannot save a state until they have run a frame: the Mupen64Plus
 * family (Mupen64Plus-Next, ParaLLEl N64, LudicrousN64) starts its emulator
 * inside the first retro_run, and retro_serialize returns false before that.
 * The shim runs no frame before the first sync, so the host's capture failed
 * every time ("Host could not capture synchronization state", spruce Bricks,
 * 2026-11-30). When the core itself refuses - not a size limit - before the
 * session has ever synced, each side instead runs the core a frame at a time
 * on neutral input, without its sound, until it can save. Cores that save from
 * the start never come here, so they run no extra frame and no extra save. */
#define PRIME_FRAMES_MAX 120
static int serialize_refused;   /* the last capture failed in retro_serialize itself */
static int prime_pending;       /* run one priming frame on the next retro_run */
static int core_priming;        /* inside a priming frame */
static unsigned prime_frames;

static bool capture_core_state(Core* target, void** out, size_t* out_len, uint32_t* out_hash) {
	serialize_refused = 0;
	size_t state_size = target->serialize_size();
	uint32_t sram_size, rtc_size;
	if (!state_size || state_size > UINT32_MAX ||
	    !core_memory_sizes(target, &sram_size, &rtc_size)) return false;
	uint64_t payload64 = (uint64_t)state_size + sram_size + rtc_size;
	if (payload64 > NETLINK_MAX_STATE - sizeof(AuthoritativeHeader)) return false;
	size_t payload = (size_t)payload64;

	void* sram = sram_size ? target->get_memory_data(RETRO_MEMORY_SAVE_RAM) : NULL;
	void* rtc = rtc_size ? target->get_memory_data(RETRO_MEMORY_RTC) : NULL;
	if ((sram_size && !sram) || (rtc_size && !rtc)) return false;

	size_t total = sizeof(AuthoritativeHeader) + payload;
	uint8_t* buf = malloc(total);
	if (!buf) return false;
	AuthoritativeHeader wire = {
		.magic = htonl(AUTHORITATIVE_MAGIC),
		.version = htonl(AUTHORITATIVE_VERSION),
		.state_size = htonl((uint32_t)state_size),
		.sram_size = htonl(sram_size),
		.rtc_size = htonl(rtc_size),
	};
	memcpy(buf, &wire, sizeof(wire));
	uint8_t* state = buf + sizeof(wire);
	memset(state, 0, state_size);
	if (!core_serialize_aligned(target, state, state_size)) {
		free(buf);
		serialize_refused = 1;
		return false;
	}
	scrub_core_state(state, state_size);
	if (sram_size) memcpy(state + state_size, sram, sram_size);
	if (rtc_size) memcpy(state + state_size + sram_size, rtc, rtc_size);

	*out = buf;
	*out_len = total;
	if (out_hash) *out_hash = hash_bytes(buf, total);
	return true;
}

static bool capture_authoritative_state(void** out, size_t* out_len, uint32_t* out_hash) {
	return capture_core_state(&core, out, out_len, out_hash);
}

static bool apply_core_state(Core* target, const void* data, size_t len) {
	AuthoritativeHeader h;
	uint32_t local_sram = 0, local_rtc = 0;
	if (!parse_authoritative_state(data, len, &h)) {
		shim_log("state rejected: malformed header\n");
		return false;
	}
	if (h.state_size != target->serialize_size() ||
	    !core_memory_sizes(target, &local_sram, &local_rtc) ||
	    h.sram_size != local_sram || h.rtc_size != local_rtc) {
		shim_log("state rejected: sizes state %u/%zu sram %u/%u rtc %u/%u (state/local)\n",
		         h.state_size, target->serialize_size(), h.sram_size, local_sram,
		         h.rtc_size, local_rtc);
		return false;
	}

	const uint8_t* state = (const uint8_t*)data + sizeof(AuthoritativeHeader);
	if (!core_unserialize_aligned(target, state, h.state_size)) {
		shim_log("state rejected: core unserialize failed (%u bytes)\n", h.state_size);
		return false;
	}
	void* sram = h.sram_size ? target->get_memory_data(RETRO_MEMORY_SAVE_RAM) : NULL;
	void* rtc = h.rtc_size ? target->get_memory_data(RETRO_MEMORY_RTC) : NULL;
	if ((h.sram_size && !sram) || (h.rtc_size && !rtc)) return false;
	if (h.sram_size) memcpy(sram, state + h.state_size, h.sram_size);
	if (h.rtc_size) memcpy(rtc, state + h.state_size + h.sram_size, h.rtc_size);
	return true;
}

static bool apply_authoritative_state(const void* data, size_t len) {
	return apply_core_state(&core, data, len);
}

#define CHECKPOINT_MAGIC 0x4E50434Bu /* NPCK */
typedef struct {
	uint32_t magic;
	uint32_t version;
	uint32_t core_identity;
	uint32_t state_size;
	uint32_t frame;
	uint32_t state_hash;
	uint8_t rom_sha256[32];
} CheckpointHeader;

static uint32_t hash_bytes(const void* data, size_t len) {
	uint32_t h = 2166136261u;
	const uint8_t* p = data;
	for (size_t i = 0; i < len; i++) { h ^= p[i]; h *= 16777619u; }
	return h;
}

static void set_checkpoint_candidate(void* data, size_t len, uint32_t frame, uint32_t hash) {
	free(checkpoint_candidate);
	checkpoint_candidate = data;
	checkpoint_candidate_len = len;
	checkpoint_candidate_frame = frame;
	checkpoint_candidate_hash = hash;
	roster_checkpoint_reset();
}

/* A confirmed checkpoint is written off the emulation thread. Hashing and
 * writing a whole state is a few hundred KB for SNES but 4.5 MB for PCSX, and
 * on the emulation thread that came out of a 16 ms frame every few seconds.
 * The emulation thread hands over the buffer it already owns plus the core
 * identity (cores are not thread-safe, so that is read here, not in the
 * worker); the worker hashes, writes, fsyncs and renames. One job is pending at
 * most: a newer confirmed state supersedes one not yet started. */
typedef struct {
	void*    data;
	size_t   len;
	uint32_t frame;
	uint32_t identity;
} CheckpointJob;

static pthread_t       checkpoint_thread;
static bool            checkpoint_thread_started;
static pthread_mutex_t checkpoint_mutex = PTHREAD_MUTEX_INITIALIZER;
static pthread_cond_t  checkpoint_wake  = PTHREAD_COND_INITIALIZER;
static pthread_cond_t  checkpoint_idle  = PTHREAD_COND_INITIALIZER;
static CheckpointJob   checkpoint_pending;   /* data == NULL: nothing queued */
static bool            checkpoint_busy;
static bool            checkpoint_quit;

static bool write_checkpoint_file(const CheckpointJob* job) {
	struct timespec t0, t1;
	clock_gettime(CLOCK_MONOTONIC, &t0);
	char tmp[224];
	snprintf(tmp, sizeof(tmp), "%s.tmp.%ld", checkpoint_path, (long)getpid());
	int fd = open(tmp, O_WRONLY | O_CREAT | O_TRUNC, 0600);
	if (fd < 0) return false;
	CheckpointHeader h = {
		.magic = CHECKPOINT_MAGIC, .version = 2,
		.core_identity = job->identity,
		.state_size = (uint32_t)job->len,
		.frame = job->frame,
		/* Of the bytes on disk, which load_checkpoint verifies - not the
		 * comparison hash, which for some cores covers less (check_hash). */
		.state_hash = hash_bytes(job->data, job->len),
	};
	memcpy(h.rom_sha256, rom_sha256, sizeof(h.rom_sha256));
	const uint8_t* parts[2] = { (const uint8_t*)&h, job->data };
	size_t lengths[2] = { sizeof(h), job->len };
	bool ok = true;
	for (int part = 0; part < 2 && ok; part++) {
		const uint8_t* p = parts[part];
		size_t left = lengths[part];
		while (left) {
			ssize_t n = write(fd, p, left);
			if (n > 0) { p += n; left -= (size_t)n; }
			else if (n < 0 && errno == EINTR) continue;
			else { ok = false; break; }
		}
	}
	if (ok) ok = fsync(fd) == 0;
	if (close(fd) != 0) ok = false;
	if (ok) ok = rename(tmp, checkpoint_path) == 0;
	if (!ok) unlink(tmp);
	clock_gettime(CLOCK_MONOTONIC, &t1);
	long ms = (t1.tv_sec - t0.tv_sec) * 1000L + (t1.tv_nsec - t0.tv_nsec) / 1000000L;
	if (ok) shim_log("confirmed host checkpoint promoted at frame %u (%zu bytes, %ld ms off the emulation thread)\n",
	                 h.frame, job->len, ms);
	else shim_log("could not persist confirmed host checkpoint: %s\n", strerror(errno));
	return ok;
}

static void* checkpoint_worker(void* unused) {
	(void)unused;
	pthread_mutex_lock(&checkpoint_mutex);
	for (;;) {
		while (!checkpoint_pending.data && !checkpoint_quit)
			pthread_cond_wait(&checkpoint_wake, &checkpoint_mutex);
		/* A queued job is written before quitting: it is the last confirmed
		 * state, the one a relaunched host resumes from. */
		if (!checkpoint_pending.data) break;
		CheckpointJob job = checkpoint_pending;
		checkpoint_pending.data = NULL;
		checkpoint_busy = true;
		pthread_mutex_unlock(&checkpoint_mutex);
		write_checkpoint_file(&job);
		free(job.data);
		pthread_mutex_lock(&checkpoint_mutex);
		checkpoint_busy = false;
		pthread_cond_broadcast(&checkpoint_idle);
	}
	pthread_mutex_unlock(&checkpoint_mutex);
	return NULL;
}

/* Hands the confirmed candidate to the writer; the candidate is consumed. */
static bool promote_checkpoint(void) {
	if (!checkpoint_path[0] || !checkpoint_candidate || !checkpoint_candidate_len) return false;
	CheckpointJob job = {
		.data = checkpoint_candidate, .len = checkpoint_candidate_len,
		.frame = checkpoint_candidate_frame, .identity = core_identity_logged(false),
	};
	checkpoint_candidate = NULL;
	checkpoint_candidate_len = 0;
	if (!checkpoint_thread_started) {
		if (pthread_create(&checkpoint_thread, NULL, checkpoint_worker, NULL) == 0) {
			checkpoint_thread_started = true;
		} else {
			/* No thread: write it here, as before. */
			bool ok = write_checkpoint_file(&job);
			free(job.data);
			return ok;
		}
	}
	pthread_mutex_lock(&checkpoint_mutex);
	free(checkpoint_pending.data);   /* superseded before it was started */
	checkpoint_pending = job;
	pthread_cond_signal(&checkpoint_wake);
	pthread_mutex_unlock(&checkpoint_mutex);
	return true;
}

/* Waits until nothing is queued or being written: before the checkpoint file
 * is removed, so a write in flight cannot rename a stale state back. */
static void checkpoint_writer_flush(void) {
	if (!checkpoint_thread_started) return;
	pthread_mutex_lock(&checkpoint_mutex);
	while (checkpoint_pending.data || checkpoint_busy)
		pthread_cond_wait(&checkpoint_idle, &checkpoint_mutex);
	pthread_mutex_unlock(&checkpoint_mutex);
}

/* Writes what is queued, then ends the worker. */
static void checkpoint_writer_stop(void) {
	if (!checkpoint_thread_started) return;
	pthread_mutex_lock(&checkpoint_mutex);
	checkpoint_quit = true;
	pthread_cond_signal(&checkpoint_wake);
	pthread_mutex_unlock(&checkpoint_mutex);
	pthread_join(checkpoint_thread, NULL);
	checkpoint_thread_started = false;
	checkpoint_quit = false;
}

static bool load_checkpoint(void** data, size_t* len, uint32_t* frame) {
	if (!checkpoint_path[0]) return false;
	FILE* f = fopen(checkpoint_path, "rb");
	if (!f) return false;
	CheckpointHeader h;
	bool ok = fread(&h, 1, sizeof(h), f) == sizeof(h) &&
	          h.magic == CHECKPOINT_MAGIC && h.version == 2 &&
	          h.core_identity == core_identity() &&
	          h.state_size <= NETLINK_MAX_STATE &&
	          !memcmp(h.rom_sha256, rom_sha256, sizeof(h.rom_sha256));
	void* buf = ok ? malloc(h.state_size) : NULL;
	if (!buf || fread(buf, 1, h.state_size, f) != h.state_size) ok = false;
	if (ok && (!parse_authoritative_state(buf, h.state_size, NULL) ||
	           hash_bytes(buf, h.state_size) != h.state_hash)) ok = false;
	if (fgetc(f) != EOF) ok = false;
	fclose(f);
	if (!ok) { free(buf); shim_log("ignored invalid or stale host checkpoint\n"); return false; }
	*data = buf; *len = h.state_size; *frame = h.frame;
	shim_log("restored last confirmed host checkpoint from frame %u\n", h.frame);
	return true;
}

static void reset_netplay_timeline(uint32_t frame);
static void recovery_clock_start(void);

static bool identity_matches(const NetLinkSessionIdentity* peer) {
	uint32_t mine = core_identity();
	size_t state_size = core.serialize_size();
	uint32_t sram_size = 0, rtc_size = 0;
	if (!persistent_memory_sizes(&sram_size, &rtc_size)) return false;
	if (memcmp(peer->rom_sha256, rom_sha256, 32)) {
		shim_log("refusing peer: ROM content hashes differ\n");
		return false;
	}
	if ((peer->mode & 0xffu) != 1) {
		shim_log("refusing peer: mode differs (peer %u, ours 1)\n", peer->mode);
		return false;
	}
	if (peer->mode & MODE_DELAY_HELD) {
		/* Joining a game the host plays with others: their delay, as it is. */
		if (peer->input_delay >= 1 && peer->input_delay <= 20 && (int)peer->input_delay != input_delay) {
			shim_log("joining a game in play at input delay %u (ours was %d)\n",
			         peer->input_delay, input_delay);
			input_delay = (int)peer->input_delay;
		}
	} else if (delay_held) {
		if ((int)peer->input_delay != input_delay)
			shim_log("the joining device proposed input delay %u; the game in play keeps %d\n",
			         peer->input_delay, input_delay);
	} else {
		adopt_peer_delay(peer->input_delay, "peer");
	}
	/* Rollback needs both: the same discipline on both devices, or their
	 * states stop being comparable. Both adopt the higher delay, as for
	 * lockstep, so the two arrive at the same number in either order. */
	rb_agree(peer->mode);
	if (peer->core_identity != mine || peer->state_size != state_size ||
	    peer->sram_size != sram_size || peer->rtc_size != rtc_size) {
		shim_log("refusing peer: core/state/persistent-memory identity differs "
		         "(peer %08x/%u/%u/%u, ours %08x/%zu/%u/%u)\n",
		         peer->core_identity, peer->state_size, peer->sram_size, peer->rtc_size,
		         mine, state_size, sram_size, rtc_size);
		return false;
	}
	return true;
}

static void recovery_fail(const char* message) {
	recovery_failed = 1;
	snprintf(recovery_error, sizeof(recovery_error), "%s", message);
	failure_choice = FAILURE_SOLO;
	failure_buttons_previous = 0;
	shim_log("%s\n", message);
}

/* Our current state as the basis for a delta transfer of the host's: see
 * NetLink_setStateBasis. Best effort - without it the state crosses whole. */
static void offer_state_basis(void) {
	void* buf = NULL;
	size_t sz = 0;
	if (!capture_authoritative_state(&buf, &sz, NULL)) return;
	NetLink_setStateBasis(NETLINK_STATE_AUTHORITATIVE, buf, sz);
	free(buf);
}

/* After a failed capture: true when the core refused to save only because it
 * has not run yet, so the caller should run a priming frame and try again on
 * the next retro_run (see PRIME_FRAMES_MAX). */
static bool want_priming_frame(void) {
	if (!serialize_refused || netplay_ever_synced || prime_frames >= PRIME_FRAMES_MAX)
		return false;
	prime_pending = 1;
	return true;
}

static void note_priming_done(void) {
	static int noted;
	if (prime_frames && !noted) {
		noted = 1;
		shim_log("core saved its state after %u priming frame(s)\n", prime_frames);
	}
}
