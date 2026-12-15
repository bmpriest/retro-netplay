
//////////////////////////////////////////////////////////////////////////////
// rollback (shared screen)
//
// Lockstep holds a frame until the other player's input for it has arrived,
// so it needs an input delay as long as the link's worst moment and still
// stalls on every spike past it. Rollback runs the frame anyway, on a guess:
// the other player is still holding what they held last. When their real
// input arrives and differs, the state saved before that frame is loaded and
// the frames since are run again, unseen, inside the same frontend frame.
// The delay can then be one or two frames, and a late packet costs nothing
// unless a button actually changed in it.
//
// The method is GGPO's (save every frame, predict by repeating, replay from
// the first wrong frame, hold the device that runs ahead), written here
// rather than linked: GGPO brings its own transport and its own session
// handshake, and this shim already has both, plus the state transfer and
// the resync barrier a libretro core needs and GGPO has no notion of.
//
// What the devices and cores impose (docs/analysis/rollback.md):
//
//  - A replay of N frames costs N frames of emulation. The window - how far
//    this device will run ahead of confirmed input - is sized each frame from
//    what a frame, a save and a load have measured to cost here, so a replay
//    always fits in what is left of the frame. A window of 0 is lockstep.
//  - Two devices load at different moments, so a load has to be exact. Where
//    it is not but is still a function of the bytes (picodrive), every frame
//    loads the state it just saved ("canon"), which makes each frame start
//    from a loaded state on both devices whether or not either rolled back.
//  - Whether a load is exact varies by game, not only by core (a mapper or a
//    cartridge chip with unsaved state), so nothing here trusts a list. States
//    are compared as in lockstep, on confirmed frames; a second mismatch ends
//    rollback for the session at a resync barrier and both continue in
//    lockstep. A device that cannot afford replays, or waits too much, ends
//    it the same way but for now: the host starts it again later
//    (rb_consider_reentry).
//////////////////////////////////////////////////////////////////////////////

/* A state is saved before each frame run on a guess (rb_needs_state), and a
 * canon core saves and loads before every frame, so its save has to be small
 * beside a frame. Other cores pay a save only while they guess, and the
 * window (rb_window) then decides how far they may: PlayStation's 4.4 MB
 * saves in about 3.6 ms on a Brick with Netplay's PCSX. The state limit is
 * memory: RB_RING slots of it. */
#define RB_SAVE_LIMIT_CANON_US 2500
#define RB_SAVE_LIMIT_US       6000
#define RB_STATE_LIMIT   (8u * 1024u * 1024u)
/* Mismatches on confirmed frames before rollback is given up. One happens in
 * lockstep too; a second says this game's loads are not exact. */
#define RB_DESYNC_LIMIT 2
/* Frames over which the lead on the peer is averaged before holding one. */
#define RB_SYNC_WINDOW 60
/* Pacing reports in a row with no room to replay, or mostly waiting. */
#define RB_POOR_REPORTS 2
#define RB_POOR_STALL_PCT 15
/* Internet sessions tolerate more before leaving: lockstep there stalls 8-11%
 * of frames at about twice rollback's input delay (cellular, 2026-11-17), so
 * rollback at 15% is still the better trade. */
#define RB_POOR_STALL_PCT_INET 25
/* Frames in one pacing report (10 s) that may run a rollback past a whole
 * frame's time before the stretch is turned off - one every second and a
 * half or so - and the reports in a row with no more rollbacks than that
 * before it is turned back on. A rollback that runs past the base budget but
 * still inside the frame is not late: on a Mini Flip one frame of Contra III
 * replayed takes 15-16.5 ms. */
#define RB_STRETCH_LATE  6
#define RB_STRETCH_QUIET 3

static uint8_t* rb_slot[RB_RING];       /* state | save RAM | RTC, before that frame ran */
static uint32_t rb_slot_frame[RB_RING];
static uint8_t  rb_slot_valid[RB_RING];
static uint32_t rb_slot_hash[RB_RING];  /* checkpoint frames only */
static size_t   rb_state_size, rb_slot_size;
static uint32_t rb_sram_size, rb_rtc_size;
static uint32_t rb_confirmed;           /* every frame below ran on the peer's real input */
static uint32_t rb_used[256];           /* the peer input each frame ran on */
static uint32_t rb_predicted;           /* the peer's newest real input */
static uint32_t rb_predicted_frame;
static int      rb_predicted_valid;
static uint32_t rb_next_hash;
static unsigned rb_desyncs;
static uint32_t rb_us_run, rb_us_replay, rb_us_save, rb_us_load; /* moving averages */
static long     rb_sync_sum, rb_sync_peer_sum;
static int      rb_lead_now;            /* sent with each input, bits 24-31 */
static int      rb_peer_lead;           /* the peer's, from its newest input */
static unsigned rb_hold_frames;
#define RB_HOLD_MAX 4
static unsigned rb_sync_ticks;
static int      rb_lead_x10;            /* the last second's lead, tenths of a frame */
static int      rb_lead_x10_max = -1000; /* this report's largest */
static unsigned rb_poor_reports;
static int      rb_probed;
static uint32_t rb_stat_rollbacks, rb_stat_replayed, rb_stat_deepest, rb_stat_predicted;
static uint32_t rb_stat_holds, rb_stat_tick_max;
static uint32_t rb_stat_saves, rb_stat_ran;  /* states saved, frames run (replays included) */
static uint32_t rb_stat_late;           /* frames a rollback made longer than a frame */
static uint32_t rb_total_late;
static unsigned rb_stretch_quiet;
static uint32_t rb_total_rollbacks, rb_total_replayed, rb_total_predicted;

static void rb_average(uint32_t* avg, uint64_t sample) {
	if (sample > 1000000u) sample = 1000000u;
	*avg = *avg ? (uint32_t)(((uint64_t)*avg * 7u + sample) / 8u) : (uint32_t)sample;
}

/* Eight bytes at a time: FNV-1a a byte at a time takes 3 ms over snes9x's
 * 825 KB on a Brick. Both peers are little-endian ARM; compared only between
 * two devices that agreed to rollback. */
static uint32_t rb_hash(const uint8_t* p, size_t n) {
	uint64_t h = 0x9E3779B97F4A7C15ull ^ (uint64_t)n;
	size_t i = 0;
	for (; i + 8 <= n; i += 8) {
		uint64_t w;
		memcpy(&w, p + i, 8);
		h = (h ^ w) * 0x100000001B3ull;
		h ^= h >> 29;
	}
	for (; i < n; i++) h = (h ^ p[i]) * 0x100000001B3ull;
	return (uint32_t)(h ^ (h >> 32));
}

static void rb_free(void) {
	for (int i = 0; i < RB_RING; i++) { free(rb_slot[i]); rb_slot[i] = NULL; }
	rb_slot_size = rb_state_size = 0;
}

/* The core's whole state for the timeline rollback runs: a paired core's
 * holds both consoles, save memory included, so it has no separate SRAM. */
static size_t rb_core_size(void) {
	return rb_dual ? (core.dual_serialize_size ? core.dual_serialize_size() : 0) : core.serialize_size();
}
/* local: the state never leaves this process (a ring slot that is not a
 * checkpoint), so a core that asks may save in its own faster layout
 * (PCSX-ReARMed with Netplay's patch). */
static bool rb_core_save(void* p, size_t n, int local) {
	if (rb_dual) return core.dual_serialize(p, n);
	shim_state_context = local ? RETRO_SAVESTATE_CONTEXT_RUNAHEAD_SAME_INSTANCE : -1;
	bool ok = core.serialize(p, n);
	shim_state_context = -1;
	return ok;
}
static bool rb_core_load(const void* p, size_t n) {
	return rb_dual ? core.dual_unserialize(p, n) : core.unserialize(p, n);
}

/* The game's memory, what rollback's checks compare: for a paired core both
 * consoles' system and cartridge RAM. */
static uint32_t rb_mem_hash(void) {
	if (!rb_dual) return memory_check_hash();
	static const unsigned ids[] = { RETRO_MEMORY_SYSTEM_RAM, RETRO_MEMORY_SAVE_RAM };
	uint32_t h = 2166136261u;
	for (unsigned c = 0; c < 2; c++)
		for (int r = 0; r < 2; r++) {
			size_t n = core.dual_get_memory_size(c, ids[r]);
			const uint8_t* m = n ? core.dual_get_memory_data(c, ids[r]) : NULL;
			for (size_t i = 0; m && i < n; i++) { h ^= m[i]; h *= 16777619u; }
		}
	return h ? h : 1;
}

/* Both identities carry the offer; both devices reach the same verdict. */
static void rb_agree(uint32_t peer_mode) {
	bool live = rb_offer && !rb_final && NetLink_featureAgreed(NPF_ROLLBACK);
	bool peer_offers = (peer_mode & RB_MODE_OFFER) != 0;
	bool peer_canon = (peer_mode & RB_MODE_CANON) != 0;
	rb_agreed = live && peer_offers && peer_canon == (rb_canon != 0);
	/* Paired consoles leave by a delay switch, not a resync: no way back. */
	rb_peer_reenter = rb_agreed && !rb_dual && (peer_mode & RB_MODE_REENTER) != 0;
	if (rb_agreed) {
		int theirs = (int)((peer_mode >> 16) & 0xffu);
		rb_delay_agreed = theirs > rb_delay ? theirs : rb_delay;
		if (rb_delay_agreed < 1) rb_delay_agreed = 1;
		shim_log("rollback agreed with the peer: delay %d, window up to %d, budget %d%% "
		         "(%d%% while late frames are rare)%s%s\n",
		         rb_delay_agreed, rb_window_max, rb_budget_pct,
		         rb_stretch_pct > rb_budget_pct ? rb_stretch_pct : rb_budget_pct,
		         rb_canon ? ", loading every frame" : "",
		         rb_dual ? ", paired consoles" : "");
	} else if (live || peer_offers) {
		shim_log("rollback not used: %s\n",
		         !live ? "this device does not offer it"
		         : !peer_offers ? "the peer does not offer it"
		         : "the two devices disagree on how states are saved");
	}
}

static bool rb_alloc(void) {
	size_t state = rb_core_size();
	uint32_t sram = 0, rtc = 0;
	if (!state || (state > RB_STATE_LIMIT && !rb_limits_off) || (!rb_dual && !persistent_memory_sizes(&sram, &rtc))) return false;
	size_t total = state + sram + rtc;
	if (rb_slot[0] && total == rb_slot_size && state == rb_state_size) return true;
	rb_free();
	for (int i = 0; i < RB_RING; i++) {
		void* p = NULL;
		if (posix_memalign(&p, 16, total)) { rb_free(); return false; }
		memset(p, 0, total);
		rb_slot[i] = p;
	}
	rb_state_size = state;
	rb_sram_size = sram;
	rb_rtc_size = rtc;
	rb_slot_size = total;
	return true;
}

/* Save the state before `frame` runs. The buffers are reused, and a core that
 * leaves bytes of its state unwritten would leave whatever an earlier frame
 * put there, different on each device; only a state that is going to be
 * compared needs them cleared. */
static bool rb_save(uint32_t frame) {
	unsigned s = frame % RB_RING;
	uint8_t* slot = rb_slot[s];
	uint64_t t = rb_now_us();
	if (frame % HASH_INTERVAL == 0) memset(slot, 0, rb_state_size);
	rb_slot_valid[s] = 0;
	/* A checkpoint frame's slot is hashed and kept for a relaunch: the core's
	 * standard layout. */
	if (!rb_core_save(slot, rb_state_size, frame % HASH_INTERVAL != 0)) return false;
	if (!rb_dual) scrub_core_state(slot, rb_state_size);
	if (rb_sram_size) {
		void* sram = core.get_memory_data(RETRO_MEMORY_SAVE_RAM);
		if (!sram) return false;
		memcpy(slot + rb_state_size, sram, rb_sram_size);
	}
	if (rb_rtc_size) {
		void* rtc = core.get_memory_data(RETRO_MEMORY_RTC);
		if (!rtc) return false;
		memcpy(slot + rb_state_size + rb_sram_size, rtc, rb_rtc_size);
	}
	rb_slot_frame[s] = frame;
	rb_slot_valid[s] = 1;
	rb_average(&rb_us_save, rb_now_us() - t);
	/* Outside the average: once in HASH_INTERVAL frames. */
	if (frame % HASH_INTERVAL == 0)
		rb_slot_hash[s] = rb_hash_memory ? rb_mem_hash() : rb_hash(slot, rb_slot_size);
	return true;
}

static bool rb_load(uint32_t frame) {
	unsigned s = frame % RB_RING;
	if (!rb_slot_valid[s] || rb_slot_frame[s] != frame) return false;
	const uint8_t* slot = rb_slot[s];
	uint64_t t = rb_now_us();
	if (!rb_core_load(slot, rb_state_size)) return false;
	if (rb_sram_size) {
		void* sram = core.get_memory_data(RETRO_MEMORY_SAVE_RAM);
		if (sram) memcpy(sram, slot + rb_state_size, rb_sram_size);
	}
	if (rb_rtc_size) {
		void* rtc = core.get_memory_data(RETRO_MEMORY_RTC);
		if (rtc) memcpy(rtc, slot + rb_state_size + rb_sram_size, rb_rtc_size);
	}
	rb_average(&rb_us_load, rb_now_us() - t);
	return true;
}

/* Cores whose load is not exact but is a function of the bytes loaded, as
 * shim/test/rbprobe.c measures it: these load every frame they save. */
static bool rb_core_wants_canon(void) {
	struct retro_system_info info;
	memset(&info, 0, sizeof(info));
	core.get_system_info(&info);
	return info.library_name && (contains_ci(info.library_name, "picodrive") ||
	                             contains_ci(info.library_name, "genesis plus gx") ||
	                             /* Gambatte Dual: canon replays identical in RAM and
	                              * state across a versus game (rbprobe --dual,
	                              * 2026-11-19); plain ones are not. */
	                             contains_ci(info.library_name, "gambatte"));
}

/* Cores whose emulation does not depend on drawing, measured with
 * rbprobe --avskip: Supafaust renders on its own thread from a copy of the
 * PPU's registers. Its stock build ignores the answer; the rollback build
 * (cores/patches/rollback) skips the drawing. */
static bool rb_core_skips_video(void) {
	struct retro_system_info info;
	memset(&info, 0, sizeof(info));
	core.get_system_info(&info);
	return info.library_name && contains_ci(info.library_name, "supafaust");
}

/* Decide, once, whether this device offers rollback for this core. Called as
 * the identity is built: the guest is held until the host's state replaces
 * its own, and the host loads the state it sends, so the saves timed here
 * leave nothing behind on either. */
/* Internet sessions: rollback's delay from the link, about one way of the
 * median round trip plus a frame, so prediction covers the jitter rather than
 * the whole trip; the session's rollback_delay (the app writes 2 for Wi-Fi)
 * is the floor. Every connection, from that connection's measurement. */
static void rb_delay_from_link(void) {
	if (!NetLink_isInternet()) return;
	rb_delay = rb_delay_floor;
	uint32_t median = 0;
	if (!NetLink_rttStats(&median, NULL, NULL)) return;
	int link = (int)((median / 2 + 16700 - 1) / 16700) + 1;
	if (link > RB_MAX_WINDOW) link = RB_MAX_WINDOW;
	if (link > rb_delay) {
		shim_log("rollback delay %d from the link (median round trip %u.%ums)\n",
		         link, median / 1000, (median % 1000) / 100);
		rb_delay = link;
	}
}

/* A legacy shim refuses an identity with rollback's offer bits ("mode
 * differs"), so they go only to a peer that has NPF_ROLLBACK. The app's
 * agreement normally keeps rollback off for such a session already. */
static bool rb_peer_reads_offer(void) {
	if (NetLink_featureAgreed(NPF_ROLLBACK)) return true;
	static uint32_t told;
	if (rb_requested && told != NetLink_connectionGeneration()) {
		told = NetLink_connectionGeneration();
		shim_log("rollback not offered: the peer's build cannot read the offer\n");
	}
	return false;
}

static void rb_consider_offer(void) {
	if (rb_probed) return;
	rb_probed = 1;
	rb_offer = 0;
	if (!rb_requested) return;
	const char* why = NULL;
	/* Paired: both consoles run here, so the pair rolls back as a shared
	 * screen does. Only Gambatte Dual is measured (mGBA Dual is not). */
	rb_dual = dual_link_mode && core.dual_serialize && core_is_gambatte();
	rb_fp = rb_dual ? &dual_frame : &netplay_frame;
	if (ra_mode || armgba_together || (dual_link_mode && !rb_dual))
		why = dual_link_mode ? "rollback is not measured for this paired core" : "not a plain shared-screen session";
	else if (core_is_pcsx() && !(pcsx_exact_clock && pcsx_netplay_build()))
		why = "PlayStation rollback runs only on Netplay's PCSX at the exact clock";
	else if (!rb_alloc()) why = "the state is too large to save every frame";
	if (!why) {
		uint64_t best = UINT64_MAX;
		for (int i = 0; i < 3; i++) {
			uint64_t t = rb_now_us();
			if (!rb_core_save(rb_slot[0], rb_state_size, 1)) { why = "the core could not save"; break; }
			t = rb_now_us() - t;
			if (t < best) best = t;
		}
		bool canon = rb_canon_forced >= 0 ? rb_canon_forced : rb_core_wants_canon();
		if (!why && best > (canon ? RB_SAVE_LIMIT_CANON_US : RB_SAVE_LIMIT_US) && !rb_limits_off)
			why = "a save takes too long on this device";
		if (!why) {
			rb_canon = canon;
			rb_skip_video = rb_core_skips_video();
			rb_offer = 1;
			rb_hash_memory = rb_dual || (core.get_memory_size(RETRO_MEMORY_SYSTEM_RAM) > 0 &&
			                 core.get_memory_data(RETRO_MEMORY_SYSTEM_RAM) != NULL);
			shim_log("rollback offered: state %zu bytes, save %u us, delay %d, window up to %d, "
			         "checks compare %s%s\n",
			         rb_slot_size, (unsigned)best, rb_delay, rb_window_max,
			         rb_hash_memory ? "game memory" : "saved states",
			         rb_canon ? ", loading every frame" : "");
			return;
		}
	}
	rb_free();
	shim_log("rollback not offered: %s\n", why);
}

static void rb_reset_timeline(uint32_t frame) {
	rb_active = rb_agreed && !rb_demoted && rb_alloc();
	rb_confirmed = frame;
	memset(rb_slot_valid, 0, sizeof(rb_slot_valid));
	memset(rb_used, 0, sizeof(rb_used));
	rb_predicted = 0;
	rb_predicted_valid = 0;
	rb_next_hash = frame + (HASH_INTERVAL - frame % HASH_INTERVAL) % HASH_INTERVAL;
	rb_sync_ticks = 0;
	rb_lead_now = rb_peer_lead = 0;
	rb_hold_frames = 0;
	rb_poor_reports = 0;
	rb_leave_requested = 0;
	rb_broken = 0;
	rb_stat_rollbacks = rb_stat_replayed = rb_stat_deepest = rb_stat_predicted = 0;
	rb_stat_holds = rb_stat_tick_max = 0;
	if (rb_active)
		shim_log("rollback on from frame %u: delay %d\n", frame, rb_delay_agreed);
}

/* Both sides call this at the same barrier: the timeline that follows is
 * lockstep. A leave for pacing - waiting on the peer, or no time to replay -
 * is for now: the host may start rollback again later (rb_consider_reentry).
 * A final one - a second mismatch, a failed save, paired consoles, or a peer
 * that cannot re-enter - is for the rest of the session. */
static void rb_leave(const char* who, int final) {
	if (!rb_peer_reenter) final = 1;
	if (rb_demoted) { if (final) rb_final = 1; return; }
	rb_demoted = 1;
	if (final) rb_final = 1;
	rb_leaves++;
	gettimeofday(&rb_left_at, NULL);
	rb_host_leave_pending = rb_host_leave_final = rb_host_leave_cpu = 0;
	rb_broken = 0;
	shim_log("rollback ended on the %s; continuing in lockstep, delay %d%s "
	         "(%u rollbacks, %u frames replayed, %u predicted, %u late)\n",
	         who, input_delay, final ? ", for the rest of the session" : "",
	         rb_total_rollbacks, rb_total_replayed, rb_total_predicted, rb_total_late);
	show_runtime_notice(final ? "Rollback off for this game." : "Rollback off for now.");
}

/* Re-entry. RB_REENTER_MS after the first leave, doubling with each one to
 * RB_REENTER_MAX_MS, the host starts rollback again at a resync barrier if
 * the last pacing report says rollback would have kept up with the link.
 *
 * Lockstep's own stall share does not say that: it runs at the higher delay,
 * and on house Wi-Fi it stalls 6-17% of every report at delay 5 where
 * rollback at 2 stalls 4-7% (two Bricks, 2026-11-28). What rollback needs is
 * each input of the peer's within its delay plus its window, so lockstep
 * measures that (rb_note_lockstep_lateness): how late each frame's input came
 * against the frame it is for. One that arrived m frames before it was
 * needed was input_delay - m frames in transit; one lockstep waited w frames
 * for, input_delay + w. Rollback at delay d with window W would have held
 * for each frame past d + W, so those excess frames over the report's frames
 * is the share rollback would have stalled. It starts again when that is
 * under half the share that makes it leave (RB_POOR_STALL_PCT, or _INET) -
 * half, so a link that only just passes is not one it leaves again at once.
 * The estimate is the host's side of the link; the guest's is the same
 * link the other way. A lockstep wait also stops the peer, whose next
 * inputs then come later still, so the estimate errs high, not low.
 *
 * A leave for no time to replay is the device's cost, which no link measure
 * sees: the window is floored at 1 for the estimate, the doubling wait spaces
 * the tries, and the second such leave is final (RB_CPU_LEAVES_FINAL).
 * NETPLAY_ROLLBACK_REENTER_MS sets the first wait; 0 turns re-entry off. */
#define RB_REENTER_MS        30000
#define RB_REENTER_MAX_MS   300000
#define RB_REENTER_MIN_FRAMES 300

static long rb_reenter_wait_ms(void) {
	static long base = -2;
	if (base == -2) {
		const char* e = getenv("NETPLAY_ROLLBACK_REENTER_MS");
		base = e && *e ? atol(e) : RB_REENTER_MS;
	}
	if (base <= 0) return -1;
	long wait = base;
	for (unsigned i = 1; i < rb_leaves && wait < RB_REENTER_MAX_MS; i++) wait *= 2;
	return wait < RB_REENTER_MAX_MS ? wait : RB_REENTER_MAX_MS;
}

/* This report's lockstep frames, as rollback would have seen them. */
static unsigned rb_ls_frames, rb_ls_excess, rb_ls_worst;
static int rb_ls_early = -1;   /* the current frame's lateness when it was first tried */
static uint32_t rb_ls_frame;

/* Lockstep, at a frame's first try: how far the peer's newest input is
 * behind the one we just sent for frame + input_delay. */
static void rb_note_lockstep_lateness(uint32_t frame) {
	if (!rb_demoted || rb_final || rb_active) return;
	uint32_t newest;
	if (!NetLink_remoteInputNewest(&newest)) return;
	int late = (int)(frame + (uint32_t)input_delay - newest);
	rb_ls_early = late < 0 ? 0 : late;
	rb_ls_frame = frame;
}

/* ...and when it ran, after `waited` frames held for that input. */
static void rb_note_lockstep_ran(uint32_t frame, unsigned waited) {
	if (!rb_demoted || rb_final || rb_active) return;
	int late = waited ? input_delay + (int)waited
	         : (rb_ls_early >= 0 && rb_ls_frame == frame) ? rb_ls_early : -1;
	rb_ls_early = -1;
	if (late < 0) return;
	int window = rb_window();
	if (window < 1) window = 1;
	int over = late - (rb_delay_agreed + window);
	rb_ls_frames++;
	if (over > 0) rb_ls_excess += (unsigned)over;
	if ((unsigned)late > rb_ls_worst) rb_ls_worst = (unsigned)late;
}

/* Host, at a lockstep pacing report. */
static void rb_consider_reentry(unsigned stall_pct) {
	unsigned frames = rb_ls_frames, excess = rb_ls_excess, worst = rb_ls_worst;
	rb_ls_frames = rb_ls_excess = rb_ls_worst = 0;
	if (NetLink_getRole() != NETLINK_ROLE_HOST || !rb_agreed || !rb_demoted || rb_final ||
	    !rb_peer_reenter || rb_active || rb_host_enter_pending || !netplay_synced ||
	    recovery_phase != RECOVERY_IDLE)
		return;
	long wait = rb_reenter_wait_ms();
	if (wait < 0 || elapsed_ms(&rb_left_at) < wait) return;
	if (frames < RB_REENTER_MIN_FRAMES) return;   /* a short report says little */
	unsigned would = excess >= frames ? 100u : excess * 100u / frames;
	unsigned poor = NetLink_isInternet() ? RB_POOR_STALL_PCT_INET : RB_POOR_STALL_PCT;
	if (would * 2 >= poor) {
		shim_log("rollback: not starting again yet (it would have stalled %u%%; "
		         "lockstep %u%%, latest input %u frames)\n", would, stall_pct, worst);
		return;
	}
	rb_host_enter_pending = 1;
	shim_log("rollback: starting again after %ld s in lockstep (leave %u; it would have "
	         "stalled %u%%, lockstep %u%%, latest input %u frames)\n",
	         elapsed_ms(&rb_left_at) / 1000, rb_leaves, would, stall_pct, worst);
}

/* The delay a re-entry runs at: the agreed one, or more if the link has
 * grown since (internet; rb_delay_from_link). */
static int rb_reentry_delay(void) {
	rb_delay_from_link();
	int d = rb_delay > rb_delay_agreed ? rb_delay : rb_delay_agreed;
	return d < 1 ? 1 : d > RB_MAX_WINDOW ? RB_MAX_WINDOW : d;
}

/* Both sides call this at the same barrier, before the timeline restarts
 * (rb_reset_timeline then turns rollback on). */
static void rb_enter(const char* who, int delay) {
	if (!rb_agreed || rb_final || !rb_demoted) {
		/* Cannot happen between two builds that offered re-entry; a guest that
		 * stayed in lockstep here would part from its host at once. */
		shim_log("rollback: the %s started it again, but this device %s\n", who,
		         !rb_agreed ? "never agreed to it" : rb_final ? "left it for good" : "never left it");
		return;
	}
	rb_demoted = 0;
	if (delay >= 1) rb_delay_agreed = delay;
	rb_leave_requested = rb_host_leave_pending = rb_host_leave_final = 0;
	rb_poor_reports = 0;
	shim_log("rollback started again on the %s: delay %d\n", who, rb_delay_agreed);
	show_runtime_notice("Rollback on again.");
}

/* The guest found a mismatch on a confirmed frame. */
static uint32_t rb_resync_frame(uint32_t frame) {
	if (!rb_active) return frame;
	if (++rb_desyncs < RB_DESYNC_LIMIT) return frame;
	shim_log("rollback: second mismatch on a confirmed frame; asking to continue in lockstep\n");
	rb_leave_requested = 1;
	return frame | RB_RESYNC_LEAVE | (rb_peer_reenter ? RB_RESYNC_FINAL : 0);
}

static void rb_request_leave(const char* why, int final, int cpu) {
	if (!rb_active || rb_leave_requested || rb_host_leave_pending) return;
	if (rb_dual) {
		/* No state crosses: the host names a frame (rb_propose_leave), and a
		 * guest asks it to by the same flagged request shared screen uses. */
		if (NetLink_getRole() == NETLINK_ROLE_HOST) rb_propose_leave();
		else if (!NetLink_requestResync(RB_NOW | RB_RESYNC_LEAVE)) return;
		rb_leave_requested = 1;
		shim_log("rollback: asking to continue in lockstep (%s)\n", why);
		return;
	}
	if (NetLink_getRole() == NETLINK_ROLE_HOST) {
		rb_host_leave_pending = 1;
		rb_host_leave_final = final;
		rb_host_leave_cpu = cpu;
	} else {
		if (recovery_phase != RECOVERY_IDLE) return;
		offer_state_basis();
		uint32_t req = RB_NOW | RB_RESYNC_LEAVE | (final && rb_peer_reenter ? RB_RESYNC_FINAL : 0) |
		               (cpu && rb_peer_reenter ? RB_RESYNC_CPU : 0);
		if (!NetLink_requestResync(req)) return;
		recovery_phase = RECOVERY_CLIENT_WAIT_BEGIN;
		recovery_clock_start();
	}
	rb_leave_requested = 1;
	shim_log("rollback: asking to continue in lockstep (%s)\n", why);
}

/* A save, load or replay failed. The core may now sit at another frame than
 * RB_NOW (a replay that stopped partway) or behind a slot that was never
 * written, so running on would build on a timeline nothing can repair:
 * this device stops and holds until a resync replaces it. Shared screen
 * leaves for lockstep at that resync - the host's own state is then sent as
 * it stands, a consistent game even if it lost a few frames. Paired consoles
 * have no state to resync from and their leave needs frames to run, so
 * they take the paired recovery instead. Before 2026-11-21 it asked to leave
 * and ran the frame anyway. */
static void rb_break(const char* why) {
	if (rb_dual) {
		shim_log("rollback: %s at frame %u; paired recovery\n", why, RB_NOW);
		dual_recoverable_fail("Rollback could not restore a saved state.");
		return;
	}
	if (!rb_broken) {
		shim_log("rollback: %s at frame %u; holding until the resync\n", why, RB_NOW);
		gettimeofday(&rb_broken_since, NULL);
	}
	rb_broken = 1;
	rb_request_leave(why, 1, 0);
}

/* How many frames this device may run ahead of the peer's confirmed input:
 * as many as it could replay, with this frame, inside the budgeted share of
 * one frame's time. A replay of N frames loads once and saves N - 1 times:
 * its first frame is the state just loaded. Every replayed and shown frame
 * is charged a save, though only frames run on a guess save (rb_needs_state):
 * at the edge of the window they all are. */
static long rb_interval_us(void) {
	double fps = av_fps > 1.0 ? av_fps : 60.0;
	return (long)(1e6 / fps);
}

static int rb_stretching(void) {
	return rb_stretch_on && rb_stretch_pct > rb_budget_pct;
}

static int rb_window_at(int budget_pct) {
	if (!rb_us_run) return rb_window_max < 2 ? rb_window_max : 2;
	long interval = rb_interval_us();
	long canon = rb_canon ? (long)rb_us_load : 0;
	long frame_cost = (long)rb_us_run + (long)rb_us_save + canon;
	long replay_cost = (long)(rb_us_replay ? rb_us_replay : rb_us_run) + (long)rb_us_save + canon;
	long left = interval * budget_pct / 100 - frame_cost - (long)rb_us_load
	          + (long)rb_us_save + canon;
	if (left <= 0 || replay_cost <= 0) return 0;
	long w = left / replay_cost;
	return w > rb_window_max ? rb_window_max : (int)w;
}

static int rb_window(void) {
	return rb_window_at(rb_stretching() ? rb_stretch_pct : rb_budget_pct);
}

/* After each frame: a frame that ran a rollback and took longer than a whole
 * frame was shown late, which only the stretch allows. More than RB_STRETCH_LATE of them
 * in one report and the stretch goes off at once, not at the report: late
 * frames put this device behind, and being behind means more guessing. */
static void rb_note_tick(uint64_t tick, int rolled_back) {
	if (!rolled_back || !rb_stretching()) return;
	if ((long)tick <= rb_interval_us()) return;
	rb_stat_late++;
	rb_total_late++;
	if (rb_stat_late > RB_STRETCH_LATE) {
		rb_stretch_on = 0;
		rb_stretch_quiet = 0;
		shim_log("rollback: budget back to %d%% (%u late frames this report; window %d)\n",
		         rb_budget_pct, rb_stat_late, rb_window());
	}
}

static bool rb_remote_input(uint32_t frame, uint32_t* out) {
	if (frame - timeline_start_frame < (uint32_t)rb_delay_agreed) { *out = 0; return true; }
	uint32_t v;
	if (!NetLink_getRemoteInput(frame, &v)) return false;
	/* Shared screen sends its lead in the top byte; the paired path keeps bit
	 * 31 for its console reset, so its lead rides in bits 16-23. */
	int lead = rb_dual ? (int8_t)(uint8_t)(v >> 16) : (int8_t)(v >> 24);
	v &= rb_dual ? (0xffffu | DUAL_INPUT_RESET) : 0xffffu;
	if (!rb_predicted_valid || (int32_t)(frame - rb_predicted_frame) >= 0) {
		rb_peer_lead = lead;
		rb_predicted = v & 0xffffu;   /* a reset is never predicted */
		rb_predicted_frame = frame;
		rb_predicted_valid = 1;
	}
	*out = v;
	return true;
}

static void rb_run(uint32_t frame, uint32_t theirs, bool replay) {
	uint32_t mine = frame - timeline_start_frame < (uint32_t)rb_delay_agreed
	              ? 0 : local_inputs[frame % 256];
	if (rb_dual) {
		/* Each player's input goes to their own console, and a console reset
		 * is part of the frame: a replay applies it again. */
		if ((mine & DUAL_INPUT_RESET) && core.dual_reset_console(dual_local_console) && !replay)
			shim_log("applied synchronized reset to console %c at frame %u\n",
			         dual_local_console ? 'B' : 'A', frame);
		if ((theirs & DUAL_INPUT_RESET) && core.dual_reset_console(dual_peer_console) && !replay)
			shim_log("applied synchronized peer reset to console %c at frame %u\n",
			         dual_peer_console ? 'B' : 'A', frame);
		dual_primary_buttons = mine & 0xffffu;
		dual_shadow_buttons = theirs & 0xffffu;
	}
	int host = NetLink_getRole() == NETLINK_ROLE_HOST;
	frame_buttons[0] = host ? mine : theirs;
	frame_buttons[1] = host ? theirs : mine;
	frame_analog[0] = frame_analog[1] = 0;
	rb_used[frame % 256] = theirs;
	ra_suppress_av = replay;
	rb_replaying = replay;
	rb_frontend_us = 0;
	uint64_t t = rb_now_us();
	if (rb_dual) {
		run_dual_frame();
	} else {
		NetLink_setCoreRunning(true);
		core.run();
		NetLink_setCoreRunning(false);
	}
	t = rb_now_us() - t;
	ra_suppress_av = 0;
	rb_replaying = 0;
	rb_average(replay ? &rb_us_replay : &rb_us_run, t > rb_frontend_us ? t - rb_frontend_us : 0);
}

/* Does the state before `frame` have to be kept? A rollback goes back to the
 * first frame that ran on a wrong guess, so only a frame run on a guess can
 * be loaded again; one run on the peer's real input never is. Checkpoint
 * frames are kept for their hash and a relaunch. Canon cores load every
 * state they save, and both devices must do that at the same frames, so
 * they save every one; so does rollback_save_all. On a link whose input
 * delay covers the transit, most frames are run on real input and cost no
 * save at all. */
static bool rb_needs_state(uint32_t frame, bool known) {
	return !known || rb_canon || rb_save_all || frame % HASH_INTERVAL == 0;
}

/* The peer's real input for `from` differs from what that frame ran on. */
static bool rb_replay(uint32_t from) {
	uint32_t depth = RB_NOW - from;
	if (!rb_load(from)) return false;
	for (uint32_t r = from; r != RB_NOW; r++) {
		uint32_t theirs;
		bool known = rb_remote_input(r, &theirs);
		if (r != from && rb_needs_state(r, known)) {
			if (!rb_save(r)) return false;
			rb_stat_saves++;
			if (rb_canon && !rb_load(r)) return false;
		} else if (r != from && rb_slot_frame[r % RB_RING] == r) {
			/* What it ran on the first time is gone now. */
			rb_slot_valid[r % RB_RING] = 0;
		}
		if (!known) theirs = rb_predicted_valid ? rb_predicted : 0;
		rb_run(r, theirs, true);
		rb_stat_ran++;
	}
	rb_stat_rollbacks++;
	rb_total_rollbacks++;
	rb_stat_replayed += depth;
	rb_total_replayed += depth;
	if (depth > rb_stat_deepest) rb_stat_deepest = depth;
	return true;
}

/* Report each checkpoint frame once everything before it is confirmed. Its
 * hash was taken when the state before that frame was last saved, so
 * comparing costs no extra serialize and both devices compare the same thing
 * whatever either guessed along the way.
 *
 * What is hashed is the game's memory - system RAM and save RAM - where the
 * core exposes it, and the saved state only where it does not. A state also
 * carries the emulator's audio output path (fceumm's filter accumulators and
 * DMC buffer, Supafaust's resampler), which a load does not always put back:
 * Super Mario Bros. 3 and Super Mario Kart replay to the same game with a
 * few different bytes there, and comparing states would call that a desync. */
static void rb_check_hashes(void) {
	while ((int32_t)(rb_confirmed - rb_next_hash) >= 0 && rb_next_hash != RB_NOW) {
		uint32_t f = rb_next_hash;
		rb_next_hash += HASH_INTERVAL;
		if (f < hash_quiet_until) continue;
		unsigned s = f % RB_RING;
		if (!rb_slot_valid[s] || rb_slot_frame[s] != f) {
			shim_log("rollback: no saved state for checkpoint frame %u\n", f);
			continue;
		}
		uint32_t mine = rb_slot_hash[s];
		if (rb_dual) {
			/* Paired checks are symmetric: both report and compare. The
			 * paired checkpoint has its own format, so none is kept here. */
			own_hashes[(f / HASH_INTERVAL) % HASH_HISTORY] = (StateHash){ f, mine, 1 };
			NetLink_sendHash(f, mine);
			if (!f) shim_log("paired state at frame 0: %08x (game memory)\n", mine);
			continue;
		}
		if (NetLink_getRole() != NETLINK_ROLE_HOST) {
			own_hashes[(f / HASH_INTERVAL) % HASH_HISTORY] = (StateHash){ f, mine, 1 };
			continue;
		}
		if (f == 0) shim_log("state at frame 0: %08x\n", mine);
		/* The checkpoint a relaunched host resumes from, in the same layout
		 * capture_core_state writes. */
		size_t total = sizeof(AuthoritativeHeader) + rb_slot_size;
		uint8_t* buf = malloc(total);
		if (buf) {
			AuthoritativeHeader wire = {
				.magic = htonl(AUTHORITATIVE_MAGIC),
				.version = htonl(AUTHORITATIVE_VERSION),
				.state_size = htonl((uint32_t)rb_state_size),
				.sram_size = htonl(rb_sram_size),
				.rtc_size = htonl(rb_rtc_size),
			};
			memcpy(buf, &wire, sizeof(wire));
			memcpy(buf + sizeof(wire), rb_slot[s], rb_slot_size);
			set_checkpoint_candidate(buf, total, f, mine);
		}
		NetLink_sendHash(f, mine);
	}
}

/* The device whose clock runs ahead does all the guessing: its peer's input
 * is always late for it, and its own is always early for the peer. Our newest
 * input is for frame + delay and so is the peer's when it sends, so the
 * difference between ours and the newest we hold of theirs is our lead on
 * the peer plus the transit time. The peer measures the same thing the other
 * way round and sends it with every input; half the difference between the
 * two is the lead with the transit time gone, however uneven the link (GGPO's
 * frame advantage). Averaged over a second; a full frame of it is given back
 * by holding that many frames. Only one device can be ahead, so only one
 * ever holds. */
static bool rb_hold_for_peer(void) {
	if (rb_hold_frames) { rb_hold_frames--; return true; }
	uint32_t newest;
	if (!NetLink_remoteInputNewest(&newest)) return false;
	int lead = (int)(RB_NOW + (uint32_t)rb_delay_agreed) - (int)newest;
	rb_lead_now = lead > 100 ? 100 : lead < -100 ? -100 : lead;
	if (!rb_sync_ticks) rb_sync_sum = rb_sync_peer_sum = 0;
	rb_sync_sum += rb_lead_now;
	rb_sync_peer_sum += rb_peer_lead;
	if (++rb_sync_ticks < RB_SYNC_WINDOW) return false;
	rb_sync_ticks = 0;
	rb_lead_x10 = (int)((rb_sync_sum - rb_sync_peer_sum) * 10 / (2 * RB_SYNC_WINDOW));
	if (rb_lead_x10 > rb_lead_x10_max) rb_lead_x10_max = rb_lead_x10;
	long frames = rb_lead_x10 / 10;
	if (frames < 1) return false;
	rb_hold_frames = (unsigned)(frames > RB_HOLD_MAX ? RB_HOLD_MAX : frames) - 1;
	return true;
}

static void rb_report(void) {
	unsigned total = stat_frames + stat_stalls;
	int window = rb_window();
	shim_log("rollback: %u rollbacks, %u frames replayed (deepest %u), %u predicted, "
	         "%u held, window %d, run %u replay %u save %u load %u us, worst tick %u us, "
	         "budget %d%%, %u late, saved %u of %u frames run, lead %s%d.%d max %s%d.%d\n",
	         rb_stat_rollbacks, rb_stat_replayed, rb_stat_deepest, rb_stat_predicted,
	         rb_stat_holds, window, rb_us_run, rb_us_replay, rb_us_save, rb_us_load,
	         rb_stat_tick_max, rb_stretching() ? rb_stretch_pct : rb_budget_pct, rb_stat_late,
	         rb_stat_saves, rb_stat_ran,
	         rb_lead_x10 < 0 ? "-" : "", abs(rb_lead_x10) / 10, abs(rb_lead_x10) % 10,
	         rb_lead_x10_max < 0 ? "-" : "", abs(rb_lead_x10_max) / 10, abs(rb_lead_x10_max) % 10);
	/* Off: rollbacks this report at the base budget stand for the late frames
	 * the stretch would have made. Quiet long enough and it comes back. */
	if (!rb_stretch_on && rb_stretch_pct > rb_budget_pct) {
		rb_stretch_quiet = rb_stat_rollbacks <= RB_STRETCH_LATE ? rb_stretch_quiet + 1 : 0;
		if (rb_stretch_quiet >= RB_STRETCH_QUIET) {
			rb_stretch_on = 1;
			rb_stretch_quiet = 0;
			window = rb_window();
			shim_log("rollback: budget %d%% again (rollbacks rare for %d reports; window %d)\n",
			         rb_stretch_pct, RB_STRETCH_QUIET, window);
		}
	}
	unsigned poor = NetLink_isInternet() ? RB_POOR_STALL_PCT_INET : RB_POOR_STALL_PCT;
	bool waiting = total && stat_stalls * 100u / total >= poor;
	if (window == 0 || waiting) {
		if (++rb_poor_reports >= RB_POOR_REPORTS)
			rb_request_leave(window == 0 ? "no time left in a frame to replay"
			                             : "mostly waiting for the other player", 0, window == 0);
	} else {
		rb_poor_reports = 0;
	}
	rb_stat_rollbacks = rb_stat_replayed = rb_stat_deepest = rb_stat_predicted = 0;
	rb_stat_holds = rb_stat_tick_max = rb_stat_late = 0;
	rb_stat_saves = rb_stat_ran = 0;
	rb_lead_x10_max = -1000;
}

/* One frontend frame of a rollback session, from input sampling to the core
 * run. Everything before it in retro_run (connection, handshake, recovery,
 * the peer's menu) is shared with lockstep. */
/* Host: end paired rollback DUAL_SWITCH_LEAD frames from now, going on in
 * lockstep at the session's lockstep delay. */
static void rb_propose_leave(void) {
	if (dual_switch_state || NetLink_getRole() != NETLINK_ROLE_HOST) return;
	uint32_t at = RB_NOW + DUAL_SWITCH_LEAD;
	if (!NetLink_sendDelaySwitch(at, (uint32_t)input_delay | DUAL_SWITCH_LEAVE)) return;
	dual_switch_state = 1;
	dual_switch_verdict = 0;
	dual_switch_frame = at;
	dual_switch_delay = input_delay;
	dual_switch_leave = 1;
	shim_log("rollback: proposed leaving at frame %u, lockstep delay %d\n", at, input_delay);
}

/* At the agreed frame: once every input before it is confirmed both devices
 * hold the same two consoles, loaded at that frame. Rollback ends there and
 * lockstep goes on at the agreed delay; frames the rise leaves without inputs
 * play neutral on both. True while this frame must wait (or was the switch). */
static bool rb_leave_at(uint32_t frame) {
	if (dual_switch_state != 2 || !dual_switch_leave || frame != dual_switch_frame) return false;
	if (rb_confirmed != frame) {
		/* The inputs before the frame: asked for, as any stall does, and
		 * waited for no longer than one. */
		if (!leave_wait.since.tv_sec) NetLink_requestInput(rb_confirmed);
		if (agreed_wait_expired(&leave_wait)) return true;
		if (fe_input_poll) fe_input_poll();
		present_paused_frame(stall_run, NULL);
		present_paused_audio();
		stat_stalls++;
		return true;
	}
	agreed_wait_done(&leave_wait);
	int old = rb_delay_agreed;
	if (dual_switch_delay > old) {
		dual_gap_lo = frame + (uint32_t)old;
		dual_gap_hi = frame + (uint32_t)dual_switch_delay - 1;
	}
	input_delay = dual_switch_delay;
	dual_switch_state = 0;
	dual_switch_leave = 0;
	rb_active = 0;
	rb_leave(NetLink_getRole() == NETLINK_ROLE_HOST ? "host" : "guest", 1);
	shim_log("rollback ended at frame %u; lockstep from here at delay %d (was %d)\n",
	         frame, input_delay, old);
	return true;
}

static void rb_frame(void) {
	/* Test hook: /tmp/netplay-test-leave-rollback makes this device ask to
	 * continue in lockstep, as it does when it waits too much, then is
	 * removed. */
	static int leave_env_read;
	static const char* leave_next;
	static int leave_cpu;
	if (__builtin_expect(!leave_env_read, 0)) {
		leave_next = getenv("NETPLAY_TEST_LEAVE_AT");
		leave_cpu = getenv("NETPLAY_TEST_LEAVE_CPU") != NULL;
		leave_env_read = 1;
	}
	if (__builtin_expect(test_hooks_enabled, 0) && rb_active &&
	    access("/tmp/netplay-test-leave-rollback", F_OK) == 0) {
		remove("/tmp/netplay-test-leave-rollback");
		rb_request_leave("test hook", 0, leave_cpu);
	}
	/* ...or NETPLAY_TEST_LEAVE_AT=FRAME[,FRAME...], for the host suites:
	 * each frame once, so a re-entry after it stays. NETPLAY_TEST_LEAVE_CPU
	 * makes them leaves for no time to replay. */
	if (__builtin_expect(leave_next != NULL && *leave_next != '\0', 0) &&
	    rb_active && RB_NOW >= (uint32_t)atol(leave_next)) {
		const char* comma = strchr(leave_next, ',');
		leave_next = comma ? comma + 1 : "";
		rb_request_leave("test hook", 0, leave_cpu);
	}
	if (rb_broken) {
		/* rb_break: the leave request may not have gone out yet (a guest
		 * mid-recovery), so keep asking; no frame runs meanwhile. */
		rb_request_leave("a saved state failed", 1, 0);
		if (fe_input_poll) fe_input_poll();
		if (elapsed_ms(&rb_broken_since) > peer_wait_timeout_ms()) {
			recovery_fail("Rollback could not restore a saved state.");
			failure_input_tick();
			char failure_message[224];
			failure_overlay_message(failure_message, sizeof(failure_message));
			present_paused_frame(0, failure_message);
		} else {
			present_paused_frame(0, "Resynchronizing...");
		}
		present_paused_audio();
		return;
	}
	uint64_t tick_started = rb_now_us();
	uint32_t rollbacks_before = rb_stat_rollbacks;
	uint64_t frontend_us = 0;

	uint32_t target = RB_NOW + (uint32_t)rb_delay_agreed;
	if (!input_scheduled || target > last_scheduled) {
		uint32_t local = fe_input_state
			? (uint32_t)fe_input_state(0, RETRO_DEVICE_JOYPAD, 0, RETRO_DEVICE_ID_JOYPAD_MASK)
			: 0;
		/* Sixteen buttons; the top byte tells the peer how far ahead of its
		 * input we are running (rb_hold_for_peer). */
		local &= 0xffffu;
		uint32_t lead = (uint32_t)(uint8_t)(int8_t)rb_lead_now;
		if (rb_dual) {
			/* Gambatte's turbo A and B count presses in a counter its state
			 * leaves out, so a replay across one diverges: not under rollback. */
			local &= ~((1u << RETRO_DEVICE_ID_JOYPAD_X) | (1u << RETRO_DEVICE_ID_JOYPAD_Y));
			if (dual_reset_pending) local |= DUAL_INPUT_RESET;
		}
		local_inputs[target % 256] = local;
		bool sent = NetLink_sendInput(target, local | (rb_dual ? lead << 16 : lead << 24));
		if (rb_dual && !sent) {
			dual_recoverable_fail("Lost contact with the other player.");
			return;
		}
		if (rb_dual) dual_reset_pending = 0;
		last_scheduled = target;
		input_scheduled = 1;
	}

	/* What has arrived since the last frame: the first frame that ran on a
	 * wrong guess, if any, and how far the confirmed frames now reach. */
	if (!rb_dual) divergence_host_acks();
	for (uint32_t f = rb_confirmed; f != RB_NOW; f++) {
		uint32_t real;
		if (!rb_remote_input(f, &real) || real == rb_used[f % 256]) continue;
		if (!rb_replay(f)) {
			shim_log("rollback: could not replay from frame %u\n", f);
			rb_break("a replay failed");
			if (rb_dual) return;
			present_paused_frame(0, "Resynchronizing...");
			present_paused_audio();
			return;
		}
		break;
	}
	while (rb_confirmed != RB_NOW) {
		uint32_t real;
		if (!rb_remote_input(rb_confirmed, &real) || real != rb_used[rb_confirmed % 256]) break;
		rb_confirmed++;
	}

	rb_check_hashes();
	if (rb_dual ? dual_compare_hashes() : divergence_client_compare()) {
		if (fe_input_poll) fe_input_poll();
		present_paused_frame(0, rb_dual ? NULL : "Desync detected - resynchronizing...");
		present_paused_audio();
		return;
	}
	/* Paired: leave at the agreed frame, once every input before it is in -
	 * both devices then hold the same two consoles and go on in lockstep with
	 * no state crossing (rb_leave_at). */
	if (rb_dual && rb_leave_at(RB_NOW)) return;

	uint32_t theirs = 0;
	bool known = rb_remote_input(RB_NOW, &theirs);
	int ahead = (int)(RB_NOW - rb_confirmed) + (known ? 0 : 1);
	if (ahead > rb_window()) {
		/* The window is full: this is lockstep's stall, with the same limits. */
		if (fe_input_poll) fe_input_poll();
		if (!input_stall_since.tv_sec) {
			gettimeofday(&input_stall_since, NULL);
			NetLink_requestInput(rb_confirmed);
		}
		if (elapsed_ms(&input_stall_since) > peer_wait_timeout_ms()) {
			if (rb_dual) {
				dual_recoverable_fail(NetLink_isConnected()
				                      ? "Peer stopped sending input."
				                      : "Peer disconnected.");
				return;
			}
			recovery_fail(NetLink_isConnected()
			              ? "Peer stopped sending input."
			              : "Peer disconnected.");
			failure_input_tick();
			char failure_message[224];
			failure_overlay_message(failure_message, sizeof(failure_message));
			present_paused_frame(stall_run, failure_message);
			present_paused_audio();
			return;
		}
		bool explain = note_input_stall();
		present_paused_frame(stall_run, (explain || !have_last_frame())
		                         ? "Waiting for other player..." : NULL);
		present_paused_audio();
		return;
	}
	input_stall_since.tv_sec = input_stall_since.tv_usec = 0;
	stall_run = 0;

	if (rb_hold_for_peer()) {
		rb_stat_holds++;
		if (fe_input_poll) fe_input_poll();
		present_paused_frame(0, NULL);
		present_paused_audio();
		return;
	}

	bool keep = rb_needs_state(RB_NOW, known);
	if (keep) rb_stat_saves++;
	else if (rb_slot_frame[RB_NOW % RB_RING] == RB_NOW) rb_slot_valid[RB_NOW % RB_RING] = 0;
	if (keep && (!rb_save(RB_NOW) || (rb_canon && !rb_load(RB_NOW)))) {
		shim_log("rollback: could not save frame %u\n", RB_NOW);
		rb_break(rb_canon ? "a save or its load failed" : "the core would not save");
		if (rb_dual) return;
		present_paused_frame(0, "Resynchronizing...");
		present_paused_audio();
		return;
	}
	if (!known) {
		theirs = rb_predicted_valid ? rb_predicted : 0;
		rb_stat_predicted++;
		rb_total_predicted++;
	}
	rb_run(RB_NOW, theirs, false);
	rb_stat_ran++;
	frontend_us = rb_frontend_us;
	if (known && rb_confirmed == RB_NOW) rb_confirmed++;

	RB_NOW++;
	stat_frames++;
	session_frames++;

	uint64_t tick = rb_now_us() - tick_started;
	tick = tick > frontend_us ? tick - frontend_us : 0;
	if (tick > rb_stat_tick_max) rb_stat_tick_max = (uint32_t)tick;
	rb_note_tick(tick, rb_stat_rollbacks != rollbacks_before);

	if (rb_dual) { dual_report_pacing(); return; }
	netplay_reportPacing();
	if (options_resync_pending) request_options_resync();
}
