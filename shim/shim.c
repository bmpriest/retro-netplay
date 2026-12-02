/*
 * netplay shim - a libretro core that wraps another libretro core.
 *
 * minarch loads this instead of the real core; we dlopen the real one and
 * forward every entry point to it. Sitting between the frontend and the core
 * gives us the seams netplay needs without patching minarch:
 *
 *   - retro_set_environment  we answer SET_NETPACKET_INTERFACE ourselves, so
 *                            GB/GBA link works on a stock frontend
 *   - retro_set_input_state  port 1 can be served from the network
 *   - retro_run              frame advance can be gated on the peer
 *   - retro_(un)serialize    hide frontend save states during sessions while
 *                            retaining protocol-owned state synchronization
 *
 * With no session armed this is a pure passthrough and the game behaves
 * exactly as it would without us.
 *
 * IMPORTANT: this .so must be installed under the real core's filename.
 * minarch derives core.name from basename(core_path) truncated at the last
 * underscore (ma_core.c Core_getName), and core.name feeds both config_dir
 * and states_dir. Loading us as "netplay_shim_libretro.so" would relocate the
 * user's save states. The launcher copies us to <realcore>_libretro.so.
 */

#include <dlfcn.h>
#include <arpa/inet.h>
#include <dirent.h>
#include <errno.h>
#include <fcntl.h>
#include <gnu/libc-version.h>
#include <pthread.h>
#include <signal.h>
#include <stdbool.h>
#include <stdarg.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <strings.h>
#include <unistd.h>
#include <sys/stat.h>
#include <sys/time.h>
#include <time.h>

#include "libretro.h"
#include "gambatte_dual.h"
#include "romscan.h"
#include "gpsp_games.h"
#include <zlib.h>
#include "netlink.h"
#include "netplay_features.h"
#include "raproto.h"
#include "overlay.h"
#include "sha256.h"

#define SHIM_ENV_REAL_CORE "NETPLAY_REAL_CORE"
#define SHIM_ENV_SESSION   "NETPLAY_SESSION"
#define SHIM_ENV_NOTICE    "NETPLAY_CORE_NOTICE"
#define SHIM_ENV_NO_DUAL   "NETPLAY_DUAL_DISABLE"
/* Written when instanced link cannot be used for this pairing; the launcher
 * relaunches once with the network-serial core. See request_serial_fallback. */
#define SHIM_ENV_FALLBACK  "NETPLAY_SERIAL_FALLBACK"
#define STARTUP_NOTICE_MS  2000

/* Bound on packets handed to the core per frame. Without a cap, a peer that
 * has raced ahead can starve the frame. Sized for armGBA's exact link
 * timing, whose leader grants progress many times per frame: at 64 the
 * receiving core drained slower than the grants arrived, the transport
 * queue filled, and both sides stalled. A frame's worth of receives is
 * still bounded work - each is one small core callback. */
#define MAX_PACKETS_PER_FRAME 512

/* Frames of input delay for shared-screen netplay. Each frame buys ~16ms of
 * tolerance at the cost of the same in input lag. Measured RTT here averages
 * ~35ms but spikes past 200ms, and every spike that outruns the window becomes
 * a visible stall - so this is tunable per session via `input_delay=N`. */
#define INPUT_DELAY_DEFAULT 6

/* How often the two sides compare state. A divergence is otherwise silent. */
#define HASH_INTERVAL 300

/* How often to report pacing, in advanced frames (~10s of game time). */
#define PACING_INTERVAL 600

/* Consecutive stalled frames before the "waiting" overlay appears. A lockstep
 * session misses its deadline by a frame or two constantly, and drawing the
 * message for each of those turns a barely-perceptible hitch into flashing
 * text across the whole screen. Below this the previous frame simply stays up,
 * which is what a dropped frame should look like. ~200ms at 60fps. */
#define STALL_OVERLAY_FRAMES 12

/* Recovery is a bounded transaction. The frame counter jumps beyond every
 * input that could have been queued before the barrier, so a delayed pre-reset
 * packet cannot be mistaken for input on the recovered timeline. The bound
 * covers sending the state: PlayStation's is 330KB deflated, and over a
 * poor house AP link (a Brick, 1 s round trips) that took 10 s, so a 10 s
 * window counted from the guest's start expired mid-transfer. */
#define RECOVERY_TIMEOUT_MS 30000
#define RECOVERY_FRAME_JUMP 512
#define PEER_WAIT_TIMEOUT_MS 30000
/* How long one call into a link core may take before the session identifies it
 * as blocked. Queue silence is deliberately irrelevant: a Gen 3 trade can be
 * quiet while a player reads a menu, and an empty receive queue says nothing
 * about whether retro_run returned. Tunable while the threshold is still a
 * judgement call rather than a measurement. */
#define LINK_STARVE_TIMEOUT_MS 5000
#define MAX_DESYNC_RECOVERIES 3
#define DESYNC_WINDOW_MS 60000

//////////////////////////////////////////////////////////////////////////////
// logging - minarch redirects the emulator's stderr to $LOGS_PATH/<TAG>.txt
//////////////////////////////////////////////////////////////////////////////

/* Wall-clock prefix, "HH:MM:SS.mmm".
 *
 * Wall clock rather than elapsed because the hard bugs here are two-device
 * stories - a host freezing while the client sits in (waiting...), a watchdog
 * counting strikes while the app believes the session ended. Matching stamps
 * across both handhelds' logs and the watchdog's own log is worth more than
 * saving a subtraction, and these devices keep time across power-off.
 *
 * Milliseconds because the interesting gaps are sub-second: the handshake, the
 * state transfer, the dlopen probe.
 *
 * localtime_r is ~222ns against ~1425ns for the write it accompanies, and it is
 * called only when the second changes - so the common case is one gettimeofday.
 */
static void log_stamp(char* out, int len) {
	struct timeval tv;
	gettimeofday(&tv, NULL);

	static time_t cached_sec = 0;
	static char   cached_hms[32] = "00:00:00";
	if (tv.tv_sec != cached_sec) {
		struct tm tm;
		localtime_r(&tv.tv_sec, &tm);
		strftime(cached_hms, sizeof(cached_hms), "%H:%M:%S", &tm);
		cached_sec = tv.tv_sec;
	}
	snprintf(out, len, "%s.%03d", cached_hms, (int)(tv.tv_usec / 1000));
}

static void shim_log(const char* fmt, ...) {
	char ts[48];
	log_stamp(ts, sizeof(ts));

	va_list args;
	va_start(args, fmt);
	fprintf(stderr, "[%s] [netplay-shim] ", ts);
	vfprintf(stderr, fmt, args);
	va_end(args);
	fflush(stderr);
}

//////////////////////////////////////////////////////////////////////////////
// the wrapped core
//////////////////////////////////////////////////////////////////////////////

typedef struct {
	void* handle;

	void     (*init)(void);
	void     (*deinit)(void);
	unsigned (*api_version)(void);
	void     (*get_system_info)(struct retro_system_info*);
	void     (*get_system_av_info)(struct retro_system_av_info*);
	void     (*set_environment)(retro_environment_t);
	void     (*set_video_refresh)(retro_video_refresh_t);
	void     (*set_audio_sample)(retro_audio_sample_t);
	void     (*set_audio_sample_batch)(retro_audio_sample_batch_t);
	void     (*set_input_poll)(retro_input_poll_t);
	void     (*set_input_state)(retro_input_state_t);
	void     (*set_controller_port_device)(unsigned, unsigned);
	void     (*reset)(void);
	void     (*run)(void);
	size_t   (*serialize_size)(void);
	bool     (*serialize)(void*, size_t);
	bool     (*unserialize)(const void*, size_t);
	void     (*cheat_reset)(void);
	void     (*cheat_set)(unsigned, bool, const char*);
	bool     (*load_game)(const struct retro_game_info*);
	bool     (*load_game_special)(unsigned, const struct retro_game_info*, size_t);
	void     (*unload_game)(void);
	unsigned (*get_region)(void);
	void*    (*get_memory_data)(unsigned);
	size_t   (*get_memory_size)(unsigned);

	/* Optional bmpriest/gambatte-libretro dual-instance ABI. */
	unsigned (*dual_get_abi_version)(void);
	uint64_t (*dual_get_capabilities)(void);
	bool     (*dual_set_visible_console)(unsigned);
	unsigned (*dual_get_visible_console)(void);
	void*    (*dual_get_memory_data)(unsigned, unsigned);
	size_t   (*dual_get_memory_size)(unsigned, unsigned);
	bool     (*dual_reset_console)(unsigned);
	bool     (*dual_is_checkpoint_safe)(void);
	size_t   (*dual_serialize_size)(void);
	bool     (*dual_serialize)(void*, size_t);
	bool     (*dual_unserialize)(const void*, size_t);
	bool     (*dual_set_clock_epochs)(uint64_t, uint64_t);
} Core;

static Core core;

/* Gambatte instanced link: one paired core (gambatte_dual_libretro.so, dual ABI
 * v1) holds both logical consoles and an in-process serial coordinator. Only
 * delayed, frame-indexed controller inputs cross Wi-Fi. */
static int dual_link_mode;
static unsigned dual_local_console;
static unsigned dual_peer_console;
static int dual_bootstrapped;
static int dual_identity_sent;
static int dual_identity_checked;
static int dual_verdict_sent;
static int dual_verdict_agreed;
/* Which peer cartridge the pair is currently built from, "" meaning our own
 * loaded into both consoles. Compared rather than assumed, because a peer that
 * reconnects may have relaunched a different game. */
static char dual_content_rom[512];
static int dual_content_built;
static int dual_state_sent;
static int dual_state_loaded;
static int dual_checkpoint_sent;
static int dual_checkpoint_loaded;
static int dual_ready_sent;
static int dual_failed;
static char dual_error[128];
static uint32_t dual_frame;
static uint32_t dual_generation;
#define DUAL_READY_EPOCH 0x4455414Cu /* DUAL */
static uint32_t dual_primary_buttons;
static uint32_t dual_shadow_buttons;
#define DUAL_INPUT_RESET 0x80000000u
/* In a delay switch's delay field: the switch also ends paired rollback, at
 * that frame, with every input before it confirmed. */
#define DUAL_SWITCH_LEAVE 0x100u
static int dual_reset_pending;
/* Over the internet the input delay changes at a frame both sides agreed in
 * advance - on paired cores and on a shared screen alike, so a change never
 * costs a state load (PicoDrive and FCEUmm do not come back from one quite
 * as they went in, and the two sides then drift). 0: none; 1: host, proposed
 * and waiting for the guest's answer; 2: agreed, switching at
 * dual_switch_frame. A rise leaves frames no input was ever scheduled for
 * (dual_gap_lo..hi); both sides play them neutral for both players. */
#define DUAL_SWITCH_LEAD 120   /* frames ahead the host proposes: ~2 s to answer */
static int      dual_switch_state;
static int      dual_switch_leave;   /* this switch also ends paired rollback */
static uint32_t dual_switch_frame;
static int      dual_switch_delay;
static uint32_t dual_gap_lo = 1, dual_gap_hi = 0;
static uint32_t dual_input_requested_frame;
static struct timeval dual_wait_since;
/* Paired-state agreement. Both replicas hold the same two consoles, so both can
 * hash them - there is no authority here the way there is in shared screen, and
 * nothing to recover from either: an in-process cable has no resync protocol.
 * The value is telling the players immediately instead of leaving them to
 * discover it by watching each other's console do something it never did. */
/* Taken once and reused, at the same protocol point on both devices.
 *
 * The paired state is the only thing the two replicas can be compared by, so
 * everything here is arranged so both devices perform the same operations in
 * the same order. That discipline was worth keeping even after the reason for
 * needing it turned out to be a core bug: gambatte serialized uninitialised
 * SaveState members for any non-Sachen cartridge, which made saveState() vary
 * per call and per process. Fixed upstream; this stays because a protocol that
 * only works when state operations are free is one bad assumption from
 * silently diverging again. */
static size_t dual_state_size;
static void* dual_hash_buf;
static size_t dual_hash_buf_len;
static uint32_t dual_hash_skips;
static uint64_t dual_pair_run_us;
static uint32_t dual_pair_run_max_us;

/* Linked cartridges do not have to match: Red links to Blue, Seasons to Ages.
 * What instanced play does require is that each handheld can run *both*
 * consoles locally, because neither ROM ever crosses the network. When the
 * peer's cartridge is not installed here, the session is demoted to ordinary
 * network serial - see request_serial_fallback(). */
static char dual_local_rom_path[512];
static uint32_t dual_local_rom_size;
/* CRC32 of the same bytes, so a peer with a zipped library can find this
 * cartridge without decompressing every candidate it holds. */
static uint32_t dual_local_rom_crc32;
/* This device's clock as declared to the peer. Kept rather than re-read, so
 * that the epochs both devices install are the ones they exchanged and not two
 * later readings that would no longer be the same pair. */
static uint64_t dual_local_wall_clock;
static char dual_peer_rom_path[512];
/* Set when the peer's cartridge was found inside an archive: the reload has to
 * inflate it rather than read the file, and the frontend must not be handed the
 * .zip path as if it were a ROM. */
static RomScanEntry dual_peer_rom_zip;
static int dual_peer_rom_zipped;
static int dual_peer_rom_found;
static int dual_same_rom;
static int dual_demoted;
/* Our own cartridge, kept because retro_game_info.data belongs to the frontend
 * and a linked pair has to be handed to the core again as two contents. */
static void* dual_own_rom;
static size_t dual_own_rom_len;

static bool hash_content_path(Sha256* hash, const char* path, unsigned depth);
static uint32_t timeval_delta_us(const struct timeval* from, const struct timeval* to);
static long elapsed_ms(const struct timeval* since);
static long peer_wait_timeout_ms(void);
static void recovery_fail(const char* why);
static bool failure_input_tick(void);
static void failure_overlay_message(char* out, size_t len);
static bool peer_pause_tick(unsigned frame);
static void present_paused_frame(unsigned frame_counter, const char* msg);
static void present_paused_audio(void);
static int ra_mode;
static int ra_special_state;
static int ra_suppress_av;
static int ra_reset_pending;
static uint32_t ra_content_crc;
static void ra_read_session(const char* path);
static void ra_apply_peer_options(void);

static bool read_whole_file(const char* path, void** out, size_t* out_len) {
	FILE* f = fopen(path, "rb");
	if (!f) return false;
	bool ok = fseek(f, 0, SEEK_END) == 0;
	long len = ok ? ftell(f) : -1;
	ok = ok && len > 0 && len <= 8L * 1024L * 1024L && fseek(f, 0, SEEK_SET) == 0;
	void* buf = ok ? malloc((size_t)len) : NULL;
	ok = buf && fread(buf, 1, (size_t)len, f) == (size_t)len;
	fclose(f);
	if (!ok) { free(buf); return false; }
	*out = buf;
	*out_len = (size_t)len;
	return true;
}

// Callbacks the frontend handed us. We pass our own wrappers to the real core
// and forward through these, so we can intercept in either direction.
static retro_environment_t        fe_environment;
static retro_video_refresh_t      fe_video_refresh;
static retro_audio_sample_t       fe_audio_sample;
static retro_audio_sample_batch_t fe_audio_sample_batch;
static retro_input_poll_t         fe_input_poll;
static retro_input_state_t        fe_input_state;

// Shared-screen netplay: one instance each, same game, inputs synced. Distinct
// from link play, where the cores exchange their own serial/RFU traffic.
static int      netplay_mode = 0;
static int      input_delay = INPUT_DELAY_DEFAULT;
/* Internet sessions ask for a missing input once it is this late. */
#define INPUT_REQUEST_LATE_MS 67
static uint32_t input_requested_frame;      /* the stalled frame already asked for */
static struct timeval delay_changed_at;    /* when it last changed, or play began */
static int      netplay_synced = 0;
static uint32_t netplay_frame = 0;
static uint32_t timeline_start_frame = 0;
/* Rollback runs one timeline: shared screen's (netplay_frame) or, for a paired
 * core, the pair's (dual_frame). RB_NOW is that timeline's frame. */
static int rb_dual;
static uint32_t* rb_fp = &netplay_frame;
#define RB_NOW (*rb_fp)
static uint32_t frame_buttons[NETLINK_MAX_PLAYERS]; // [0] = host, [1..3] = guests
static unsigned active_players = 2;    // cached max_players for hot-path shim_input_state
static uint32_t local_inputs[256];     // our own, kept for the delay window
/* The analog sticks, beside the buttons, when both sides have NPF_ANALOG:
 * one byte per axis - left X, left Y, right X, right Y - each the frontend's
 * value >> 8. That is the N64 and DualShock sticks' own resolution, and both
 * devices expand the same byte the same way (analog_axis). Lockstep only:
 * rollback and the linked-console modes keep neutral sticks, as before. */
static uint32_t frame_analog[NETLINK_MAX_PLAYERS];
static uint32_t local_analog[256];
static int analog_on;
static uint32_t last_scheduled;        // highest frame we have already sent
static int      input_scheduled;

/* Rollback for shared screen: see the section above retro_run. Declared here
 * because the handshake and the recovery barrier decide whether it is on. */
#define RB_MAX_WINDOW 8
#define RB_RING (RB_MAX_WINDOW + 2)
/* Carried in the session identity's mode word, above the mode itself: the
 * offer, the save discipline, and this device's proposed rollback delay in
 * bits 16-23. A peer that offers nothing sends a bare 1, as every earlier
 * build does. */
#define RB_MODE_OFFER 0x100u
#define RB_MODE_CANON 0x200u
/* This build can start shared-screen rollback again after a leave
 * (NETLINK_RECOVERY_SYNC_ROLLBACK). Both must offer it. */
#define RB_MODE_REENTER 0x400u
/* In a resync request's frame: this guest is leaving rollback, and with
 * FINAL for good (a second mismatch or a failed save, not pacing). FINAL is
 * only sent to a host that offered re-entry. */
#define RB_RESYNC_LEAVE 0x80000000u
#define RB_RESYNC_FINAL 0x40000000u
/* ...because it had no time left in a frame to replay (the device's cost,
 * not the link's): the host makes the second such leave final. */
#define RB_RESYNC_CPU   0x20000000u
#define RB_CPU_LEAVES_FINAL 2     /* leaves for no time to replay before they are final */
static int rb_requested;      /* session asked for it */
static int rb_offer;          /* this device can do it for this core */
static int rb_agreed;         /* and so can the peer, the same way */
static int rb_active;         /* the current timeline is running it */
static int rb_demoted;        /* the session left it; lockstep until it is started again */
static int rb_final;          /* ...and it will not be: a mismatch, a failed save, or no re-entry */
static int rb_peer_reenter;   /* the peer offered RB_MODE_REENTER */
static int rb_canon;          /* every frame loads the state it just saved */
static int rb_canon_forced = -1;
static int rb_delay = 2;      /* our proposal; both adopt the higher */
static int rb_delay_floor = 2;  /* the session's rollback_delay */
static int rb_delay_agreed;
static int rb_window_max = 6;
static int rb_budget_pct = 80;
/* The budget a frame may stretch to while that is rare: a rollback beyond the
 * base budget makes that one frame late, which a player does not notice a few
 * times a minute but does many times a second. rb_window() uses it while
 * rb_stretch_on; rb_note_tick() turns it off once frames that ran a rollback
 * past the base budget pass RB_STRETCH_LATE in one pacing report, and
 * rb_report() turns it back on after RB_STRETCH_QUIET quiet reports.
 * rollback_stretch=0 (or anything at or below the base) leaves it off. */
static int rb_stretch_pct = 150;
static int rb_stretch_on = 1;
static int rb_replaying;      /* inside a replayed frame's core.run */
static int rb_skip_video;     /* this core may skip drawing replayed frames */
static int rb_host_leave_pending;
static int rb_host_leave_final;
static int rb_host_leave_cpu;
static unsigned rb_cpu_leaves;        /* leaves for no time to replay, either device's */
static int rb_host_enter_pending;
static unsigned rb_leaves;            /* this session's leaves, for the re-entry backoff */
static struct timeval rb_left_at;
static int rb_broken;            /* a save, load or replay failed: hold until a resync (rb_break) */
static struct timeval rb_broken_since;
static int rb_leave_requested;
static void rb_reset_timeline(uint32_t frame);
static void rb_consider_offer(void);
static bool rb_peer_reads_offer(void);
static void rb_delay_from_link(void);
static void rb_leave(const char* who, int final);
static void rb_enter(const char* who, int delay);
static int rb_reentry_delay(void);
static void rb_consider_reentry(unsigned stall_pct);
static void rb_note_lockstep_lateness(uint32_t frame);
static void rb_note_lockstep_ran(uint32_t frame, unsigned waited);
static int rb_window(void);
static uint32_t rb_resync_frame(uint32_t frame);
static void rb_report(void);
static void rb_read_session(const char* path);
static const char* current_option_value(const char* key);
static bool dual_compare_hashes(void);
static uint32_t rb_mem_hash(void);
static void rb_propose_leave(void);
static bool rb_leave_at(uint32_t frame);
static void rb_agree(uint32_t peer_mode);
static void equalise_after_resync(void);
static void rb_frame(void);
static uint64_t rb_now_us(void);

typedef enum {
	RECOVERY_IDLE = 0,
	RECOVERY_CLIENT_WAIT_BEGIN,
	RECOVERY_CLIENT_WAIT_STATE,
	RECOVERY_CLIENT_WAIT_COMMIT,
	RECOVERY_HOST_WAIT_ACK,
} RecoveryPhase;

static RecoveryPhase recovery_phase;
static uint32_t recovery_epoch;
static uint32_t recovery_resume_frame;
/* A resync renumbers both sides RECOVERY_FRAME_JUMP ahead, which can land just
 * before a multiple of HASH_INTERVAL: Crash Team Racing on spruce was checked
 * again after 84 frames, failed, resynced, and spent half its time doing that.
 * Both sides skip checks until a full interval after the resume frame. */
static uint32_t hash_quiet_until;
static unsigned recovery_count;
static int recovery_failed;
static char recovery_error[96];
static struct timeval recovery_started;
static uint32_t connection_generation;
static int connection_identity_sent;
static int connection_identity_checked;
static unsigned identity_checked_mask;
static int connection_sync_pending;
static int netplay_ever_synced;
static int solo_mode;
static struct timeval peer_missing_since;
static struct timeval input_stall_since;
static struct timeval desync_window_started;
static unsigned desync_recoveries;
static uint32_t failure_buttons_previous;
typedef enum {
	FAILURE_WAIT = 0,
	FAILURE_SOLO,
	FAILURE_EXIT,
	FAILURE_CHOICE_COUNT,
} FailureChoice;
static FailureChoice failure_choice = FAILURE_SOLO;
static int exit_requested;
static int host_reset_pending;
static int recovery_promote_checkpoint;
static NetLinkRecoveryKind recovery_kind = NETLINK_RECOVERY_SYNC;

static uint8_t rom_sha256[32];
static int rom_hash_ready;
static char session_id[65];
static char checkpoint_path[192];

static void* checkpoint_candidate;
static size_t checkpoint_candidate_len;
static uint32_t checkpoint_candidate_frame;
static uint32_t checkpoint_candidate_hash;
static unsigned checkpoint_ack_mask;

#define HASH_HISTORY 8
typedef struct {
	uint32_t frame;
	uint32_t hash;
	int valid;
} StateHash;
static StateHash own_hashes[HASH_HISTORY];
static StateHash pending_peer_hashes[HASH_HISTORY];

// Pacing stats. Without these a "laggy" session is unattributable: from the
// outside a core that cannot hit 60fps and a peer whose inputs arrive late look
// identical - both just advance slowly. Frames-per-second answers the first,
// stall share answers the second.
static uint32_t stat_frames;      // advanced since the last report
static uint32_t stat_stalls;      // frames spent waiting for peer input
static uint32_t stat_stall_max;   // longest single wait, in frames
static uint32_t stall_run;        // current consecutive stall length
/* Waits long enough to put up "Waiting for other player" (STALL_OVERLAY_FRAMES):
 * what a player actually sees, which the stall share can hide - half a percent
 * of frames stalled is ten messages if each stall is just over the threshold. */
static uint32_t stat_waits;       // since the last report
static uint32_t session_waits;    // since the game loaded
static uint32_t session_frames, session_stalls;
/* Times the peer paused - its menu, or its frontend held for longer than
 * netlink's STALL_MS - which shows "Waiting for other player (menu open)". */
static uint32_t stat_pauses, session_pauses;

/* One frame held waiting for the peer's input. Returns true once the wait is
 * long enough to explain on screen. */
static bool note_input_stall(void) {
	stat_stalls++;
	session_stalls++;
	stall_run++;
	if (stall_run > stat_stall_max) stat_stall_max = stall_run;
	if (stall_run == STALL_OVERLAY_FRAMES + 1) {
		stat_waits++;
		session_waits++;
	}
	return stall_run > STALL_OVERLAY_FRAMES;
}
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
	bool armgba = info.library_name && contains_ci(info.library_name, "armgba");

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
	DIR* d = opendir("/tmp");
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
			if (!stale || snprintf(path, sizeof(path), "/tmp/%s", name) >= (int)sizeof(path)) continue;
			if (unlink(path) == 0) removed++;
		} else if (!strncmp(name, "netplay-guest-", 14)) {
			long pid = guest_dir_pid(name + 14);
			if (!pid || pid_alive(pid)) continue;
			if (snprintf(path, sizeof(path), "/tmp/%s", name) >= (int)sizeof(path)) continue;
			remove_tree(path);
			removed++;
		}
	}
	closedir(d);
	if (removed) shim_log("cleared %d stale checkpoint or guest save file(s) from /tmp\n", removed);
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
		         "/tmp/netplay-host-%s.state", session_id);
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

// Case-insensitive substring, ASCII only. strcasestr is a GNU extension and
// these cores get built against several libcs.
static int contains_ci(const char* hay, const char* needle) {
	if (!hay || !needle || !*needle) return 0;
	for (; *hay; hay++) {
		const char* h = hay;
		const char* n = needle;
		while (*h && *n) {
			int a = (*h >= 'A' && *h <= 'Z') ? *h + 32 : *h;
			int b = (*n >= 'A' && *n <= 'Z') ? *n + 32 : *n;
			if (a != b) break;
			h++; n++;
		}
		if (!*n) return 1;
	}
	return 0;
}

// Cores that emulate a real cable carry their own serial/RFU traffic over the
// netpacket interface, so they get the link path; everything else gets
// shared-screen netplay, which needs only serialize/unserialize and therefore
// works for any core.
//
// Matched on library_name rather than the file name: the pak stages cores under
// cores/override/<platform>/, and the name the core reports is the thing that
// actually identifies it.
static int core_wants_link(void) {
	static const char* LINK_CORES[] = { "gambatte", "gpsp", "mgba dual" };

	struct retro_system_info info;
	memset(&info, 0, sizeof(info));
	core.get_system_info(&info);
	if (!info.library_name) return 0;

	for (size_t i = 0; i < sizeof(LINK_CORES) / sizeof(LINK_CORES[0]); i++) {
		if (contains_ci(info.library_name, LINK_CORES[i])) return 1;
	}
	/* RACE (Neo Geo Pocket): its Ninoh-FOX dual-link build runs both
	 * consoles on each device and sends only buttons over netpacket, like
	 * gpSP Plus. Whole name only: "race" is inside too many words. A RACE
	 * without the dual link has no netpacket interface and plays alone
	 * here, so it is left to the session to pick shared screen for it. */
	if (!strcmp(info.library_name, "RACE")) return 1;
	return 0;
}

static int core_is_gambatte(void) {
	struct retro_system_info info;
	memset(&info, 0, sizeof(info));
	core.get_system_info(&info);
	return info.library_name && contains_ci(info.library_name, "gambatte");
}

static int core_is_mgba(void) {
	struct retro_system_info info;
	memset(&info, 0, sizeof(info));
	core.get_system_info(&info);
	return info.library_name && contains_ci(info.library_name, "mgba");
}

static int core_is_fceumm(void) {
	struct retro_system_info info;
	memset(&info, 0, sizeof(info));
	core.get_system_info(&info);
	return info.library_name && contains_ci(info.library_name, "fceumm");
}

static int core_is_armgba(void) {
	struct retro_system_info info;
	memset(&info, 0, sizeof(info));
	core.get_system_info(&info);
	return info.library_name && contains_ci(info.library_name, "armgba");
}

/* armGBA carries its own link modes (core option armgba_link_mode):
 * "separate" runs one console per device and carries the cable over the
 * netpacket interface (our link path); "together" runs every console on
 * every device and expects the frontend to exchange controller inputs
 * (our shared-screen path). "off"/"gamecube" need no input exchange, so
 * they take the link path and simply never link. The user's core option
 * is the source of truth, but both devices must open the game with the same
 * one, so joining agrees a value from the two devices' option files and
 * writes it to both sessions (app/netsetup.c, agree_link_options): that
 * armgba_link_mode= line wins. A session armed by a build without the
 * agreement falls back to this device's own: the launcher's
 * NETPLAY_ARMGBA_LINK_MODE (read from the frontend's option file, settled
 * before the core loads), then the frontend variable. The default is
 * separate: it is the mode that works with no input sync. */
static int armgba_mode_agreed;
static const char* armgba_link_mode(const char* session_path) {
	static char mode[32];
	if (session_path) {
		FILE* f = fopen(session_path, "r");
		if (f) {
			char line[256];
			while (fgets(line, sizeof(line), f)) {
				if (!strncmp(line, "armgba_link_mode=", 17)) {
					char* v = line + 17;
					v[strcspn(v, "\r\n")] = '\0';
					if (*v) {
						snprintf(mode, sizeof(mode), "%s", v);
						fclose(f);
						armgba_mode_agreed = 1;
						return mode;
					}
				}
			}
			fclose(f);
		}
	}
	const char* env = getenv("NETPLAY_ARMGBA_LINK_MODE");
	if (env && *env) {
		snprintf(mode, sizeof(mode), "%s", env);
		return mode;
	}
	if (fe_environment) {
		struct retro_variable var = { "armgba_link_mode", NULL };
		if (fe_environment(RETRO_ENVIRONMENT_GET_VARIABLE, &var) && var.value && *var.value) {
			snprintf(mode, sizeof(mode), "%s", var.value);
			return mode;
		}
	}
	return "separate";
}

/* armGBA Together runs every console on every device; the client index
 * (GET_NETPLAY_CLIENT_INDEX: host 0, guest 1) tells it which is this
 * device's. Show only that console, and keep it that way: R2 and L2 change
 * the layout mid-game, so they never leave this device (GBA and Game Boy
 * have no such buttons), and the controller-switch combo is off on both.
 * Screens are this device's own business - nothing here is host-decided -
 * but the switch combo moves inputs between consoles, so both run it off. */
static int armgba_session;
static int armgba_together;
static void armgba_together_local_view(void) {
	armgba_together = 1;
	static const char* const screens[NETLINK_MAX_PLAYERS] = {
		"player 1", "player 2", "player 3", "player 4"
	};
	unsigned slot = NetLink_localClientId();
	if (slot >= NETLINK_MAX_PLAYERS) slot = 0;
	const char* screen = screens[slot];
	set_option_override("armgba_link_screens", screen);
	if (NetLink_maxPlayers() > 2) {
		static const char* const counts[NETLINK_MAX_PLAYERS + 1] = { "2", "2", "2", "3", "4" };
		set_option_override("armgba_link_players", counts[NetLink_maxPlayers()]);
	}
	set_option_override("armgba_r2_follows", "auto");
	set_option_override("armgba_switch_controller", "off");
	shim_log("armGBA Together: this device shows and plays %s only; L2/R2 layout "
	         "changes and controller switching are off\n", screen);
}

static int core_is_gearsystem(void) {
	struct retro_system_info info;
	memset(&info, 0, sizeof(info));
	core.get_system_info(&info);
	return info.library_name && contains_ci(info.library_name, "gearsystem");
}

/* Gear-to-Gear. Gearsystem 3.9.20+ runs two Game Gears and the cable between
 * them inside one core: pad 1 plays console 1, pad 2 console 2, and one state
 * holds both. So a shared-screen session already carries a real link game -
 * both devices run both consoles in lockstep - and all that differs per
 * device is which console it shows and hears: the host console 1, the guest
 * console 2. The link switch itself is the same on both (the core only links
 * native Game Gear games; a Master System game runs as one console). Older
 * Gearsystems have none of these options and never ask. */
static void gearsystem_link_local_view(void) {
	const char* screen = NetLink_getRole() == NETLINK_ROLE_CLIENT ? "Screen 2" : "Screen 1";
	set_option_override("gearsystem_link_enable", "Enabled");
	set_option_override("gearsystem_link_screen", screen);
	set_option_override("gearsystem_link_audio", screen);
	set_option_override("gearsystem_link_switch", "Disabled");
	shim_log("Gearsystem Gear-to-Gear: both consoles run here; this device shows and hears %s\n",
	         screen);
}

/* Squirbie's handheld-link-cores dual cores (Beetle WonderSwan Dual, Beetle
 * NeoPop Dual): like Gearsystem's, two consoles and the cable in one core, pad
 * 1 on console 1P and pad 2 on 2P, so shared screen carries the link game and
 * only the console shown and heard differs: host 1P, guest 2P. The link is
 * forced on: a device with it off runs one console and a different game. */
static const char* hlc_dual_prefix(void) {
	struct retro_system_info info;
	memset(&info, 0, sizeof(info));
	core.get_system_info(&info);
	if (!info.library_name) return NULL;
	if (!strcmp(info.library_name, "Beetle WonderSwan Dual")) return "wswan";
	if (!strcmp(info.library_name, "Beetle NeoPop Dual"))     return "ngp";
	return NULL;
}

static void hlc_dual_local_view(const char* prefix) {
	const char* screen = NetLink_getRole() == NETLINK_ROLE_CLIENT ? "2P" : "1P";
	char key[48];
	snprintf(key, sizeof(key), "%s_dual_screen", prefix);
	set_option_override(key, screen);
	snprintf(key, sizeof(key), "%s_dual_link", prefix);
	set_option_override(key, "on");
	shim_log("%s dual: both consoles run here; this device shows and hears %s\n",
	         prefix, screen);
}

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
 * really stay in step. Both devices must set it, or the identities differ. */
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

static int rtt_proposed_delay(void) {
	uint32_t max_us = 0, median_us = 0;
	unsigned samples = 0;
	if (!NetLink_rttStats(&median_us, &max_us, &samples)) return 0;
	if (NetLink_isInternet()) {
		uint32_t p90 = 0;
		NetLink_rttPercentile(90, &p90, NULL);
		int d = delay_for_rtt(p90);
		shim_log("link rtt over %u samples: median %u.%ums, p90 %u.%ums, max %u.%ums -> delay %d (internet: from p90)\n",
		         samples, median_us / 1000, (median_us % 1000) / 100, p90 / 1000, (p90 % 1000) / 100,
		         max_us / 1000, (max_us % 1000) / 100, d);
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
	if (NetLink_isInternet())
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
			if (armgba_session && netplay_mode) armgba_together_local_view();
			if (netplay_mode && core_is_gearsystem()) gearsystem_link_local_view();
			const char* hlc = netplay_mode ? hlc_dual_prefix() : NULL;
			if (hlc) hlc_dual_local_view(hlc);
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
		/* NETPLAY_DUAL_DISABLE is set by the launcher when a previous process of
		 * this game demoted itself: the paired core is not even staged, so this
		 * is belt and braces against relaunching into the same negotiation. */
		const char* dual_disabled = ra_mode ? "1" : getenv(SHIM_ENV_NO_DUAL);
		bool dual_core_enabled =
			(core_is_gambatte() && session_instanced_core(session, "gambatte")) ||
			(core_is_mgba() && session_instanced_core(session, "mgba"));
		bool dual_requested = !netplay_mode && dual_core_enabled &&
		                      !(dual_disabled && dual_disabled[0] == '1');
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
			         "/tmp/netplay-guest-%s-%ld",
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
	if (dump < 0) dump = access("/tmp/netplay-dump-checks", F_OK) == 0;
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
		if (dual_link_mode && var->key) {
			const char* pinned = dual_core_option(var->key);
			if (pinned) { var->value = pinned; return true; }
		}
		const char* forced = var->key ? find_option_override(var->key) : NULL;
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
	         "/tmp/netplay-gambatte-shadow-%ld.so", (long)getpid());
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

static bool core_memory_sizes(Core* target, uint32_t* sram_size, uint32_t* rtc_size) {
	size_t sram = target->get_memory_size(RETRO_MEMORY_SAVE_RAM);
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
	checkpoint_ack_mask = 0;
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
	adopt_peer_delay(peer->input_delay, "peer");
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
	struct retro_variable var = { key, NULL };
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
			if (armgba_together) armgba_together_local_view();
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

static void netplay_handshake(void) {
	if (!NetLink_allPeersConnected() || !rom_hash_ready) return;
	if (!NetLink_idAssigned()) return;
	uint32_t generation = NetLink_connectionGeneration();
	if (generation != connection_generation) {
		connection_generation = generation;
		connection_identity_sent = connection_identity_checked = 0;
		identity_checked_mask = 0;
		active_players = NetLink_maxPlayers();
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
		         generation, active_players);
	}
	/* A failed barrier stays failed until the next connection; retrying it
	 * every frame only repeats the same failure. */
	if (recovery_failed) return;

	bool is_host = (NetLink_getRole() == NETLINK_ROLE_HOST);
	unsigned max_p = NetLink_maxPlayers();
	/* For 3-4 players, host checks all guests' identities first so it can
	 * adopt the worst-case input_delay and broadcast the final agreed delay
	 * to every guest. For 2 players, both sides send immediately (unchanged). */
	bool host_waits_identities = is_host && max_p > 2;

	if (!connection_identity_sent && (!host_waits_identities || connection_identity_checked)) {
		if (!NetLink_peerFeaturesKnown()) return;
		if (!input_delay_pinned && !host_waits_identities) {
			if (!rtt_settled(&recovery_started)) return;
			input_delay = input_delay_floor;
			delay_changed_at.tv_sec = delay_changed_at.tv_usec = 0;
			adopt_measured_delay(rtt_proposed_delay());
		}
		NetLinkSessionIdentity mine;
		memset(&mine, 0, sizeof(mine));
		memcpy(mine.rom_sha256, rom_sha256, 32);
		mine.mode = 1;
		if (max_p == 2) {
			rb_consider_offer();
			rb_delay_from_link();
			if (rb_offer && !rb_final && rb_peer_reads_offer())
				mine.mode |= RB_MODE_OFFER | RB_MODE_REENTER | (rb_canon ? RB_MODE_CANON : 0) |
				             ((uint32_t)rb_delay << 16);
		}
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
		if (host_waits_identities && !input_delay_pinned && !identity_checked_mask) {
			if (!NetLink_peerFeaturesKnown() || !rtt_settled(&recovery_started)) return;
			input_delay = input_delay_floor;
			delay_changed_at.tv_sec = delay_changed_at.tv_usec = 0;
			adopt_measured_delay(rtt_proposed_delay());
		}
		uint16_t from_id = 0;
		NetLinkSessionIdentity peer;
		while (NetLink_takeSessionIdentityFrom(&from_id, &peer)) {
			if (!identity_matches(&peer)) {
				recovery_fail("Peer game or core is incompatible. Exit the game.");
				return;
			}
			identity_checked_mask |= (1u << from_id);
		}
		unsigned need_mask = is_host ? (((1u << max_p) - 1u) & ~1u) : 1u;
		if ((identity_checked_mask & need_mask) != need_mask) return;
		connection_identity_checked = 1;
		active_players = max_p;
		recovery_clock_start();
		analog_on = NetLink_featureAgreed(NPF_ANALOG);
		shim_log("analog sticks %s\n", analog_on
		         ? "synced with the inputs"
		         : "neutral (the peer's build does not carry them)");
		shim_log("ROM and core identity match peer(s); agreed input delay %d\n",
		         input_delay);
		/* If host waited for all guests' identities, send host's agreed
		 * identity now before proceeding to state sync. */
		if (host_waits_identities && !connection_identity_sent) {
			NetLinkSessionIdentity mine;
			memset(&mine, 0, sizeof(mine));
			memcpy(mine.rom_sha256, rom_sha256, 32);
			mine.mode = 1;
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
	if (!NetLink_beginResync(recovery_epoch, recovery_resume_frame, recovery_kind, 0)) {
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
	const char* choice = failure_choice == FAILURE_WAIT ? "Wait and retry"
	                   : failure_choice == FAILURE_EXIT ? "Exit game"
	                   : "Continue solo";
	snprintf(out, len, "%s Choice: %s. Left Right, A select. B waits.",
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
		const char* label = failure_choice == FAILURE_WAIT ? "Keep waiting"
		                  : failure_choice == FAILURE_EXIT ? "Exit game"
		                  : "Continue solo";
		snprintf(message, sizeof(message),
		         "Connected device may be stalled. Choice: %s. "
		         "Left Right, A select. B waits.", label);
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
			if (kind == NETLINK_RECOVERY_SYNC_LOCKSTEP) rb_leave("guest", arg != 0 || !rb_peer_reenter);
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
	if (d && NetLink_sendDelaySwitch(frame + DUAL_SWITCH_LEAD, (uint32_t)d)) {
		dual_switch_state = 1;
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
		FILE* f = fopen("/tmp/netplay-trace", "r");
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
		char dump[96];
		snprintf(dump, sizeof(dump), "/tmp/netplay-trace-%s-%u.state",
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
	unsigned need_mask = ((1u << NetLink_maxPlayers()) - 1u) & ~1u;
	while (NetLink_takeCheckpointAckFrom(&from_id, &frame, &hash, &matched)) {
		if (matched && checkpoint_candidate &&
		    frame == checkpoint_candidate_frame && hash == checkpoint_candidate_hash) {
			checkpoint_ack_mask |= (1u << from_id);
			if ((checkpoint_ack_mask & need_mask) == need_mask)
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
			dump_checks = access("/tmp/netplay-dump-checks", F_OK) == 0;
		if (__builtin_expect(dump_checks, 0)) {
			char dump[96];
			snprintf(dump, sizeof(dump), "/tmp/netplay-check-%s-%u.state",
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
		pending_peer_hashes[p] = (StateHash){ f, h, 1 };
	}

	for (unsigned p = 0; p < HASH_HISTORY; p++) {
		if (!pending_peer_hashes[p].valid) continue;
		f = pending_peer_hashes[p].frame;
		h = pending_peer_hashes[p].hash;
		unsigned s = (f / HASH_INTERVAL) % HASH_HISTORY;
		if (!own_hashes[s].valid || own_hashes[s].frame != f) continue;
		pending_peer_hashes[p].valid = 0;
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

// Drive the core's netpacket callbacks to match the link state. Called once per
// frame from retro_run, before the core runs.
static void pump_netpacket(void) {
	if (!have_netpacket || !session_active) return;

	/* On a client, wait until host assigns our client_id (instant for legacy
	 * or right after CMD_FEATURES) before starting the core's netpacket API. */
	if (NetLink_getRole() == NETLINK_ROLE_CLIENT && NetLink_isConnected() && !NetLink_idAssigned())
		return;

	bool joined;
	uint16_t peer_id;
	while (NetLink_consumePeerEvent(&joined, &peer_id)) {
		if (!joined) {
			if (netpacket_started) {
				if (core_netpacket.disconnected)
					core_netpacket.disconnected(peer_id);
				if (NetLink_connectedCount() == 0) {
					if (core_netpacket.stop) core_netpacket.stop();
					netpacket_started = 0;
					shim_log("netpacket session stopped\n");
				}
			}
			continue;
		}
		if (!netpacket_started) {
			core_netpacket.start(NetLink_localClientId(),
			                     shim_netpacket_send,
			                     shim_netpacket_poll_receive);
			netpacket_started = 1;
			shim_log("netpacket session started (local_id=%u)\n", NetLink_localClientId());
		}
		if (core_netpacket.connected) {
			core_netpacket.connected(peer_id);
		}
	}

	if (!netpacket_started) return;

	/* One budget per frontend frame, refilled here and spent by both this drain
	 * and any poll_receive the core makes before the frame ends. */
	netpacket_budget = MAX_PACKETS_PER_FRAME;
	deliver_packets();

	if (core_netpacket.poll) core_netpacket.poll();
}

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
		if (last_frame && need <= last_frame_cap) {
			memcpy(last_frame, data, need);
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

static size_t pixel_bytes(void) {
	return pixel_format == RETRO_PIXEL_FORMAT_XRGB8888 ? 4 : 2;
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
	// Shared-screen netplay drives all active player ports from the synced buffers.
	if (netplay_mode && netplay_synced && device == RETRO_DEVICE_JOYPAD && index == 0 && port < active_players) {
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
	if (netplay_mode && netplay_synced && !dual_link_mode && port < active_players &&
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
	for (unsigned port = 0; port < 2; port++)
		core.set_controller_port_device(port, RETRO_DEVICE_JOYPAD);
	controllers_fixed = true;
	shim_log("both players use the standard pad on ports 1-2 (shared screen)\n");
}

void retro_set_controller_port_device(unsigned port, unsigned device) {
	if (!core.handle) return;
	/* Ports beyond the two players are the core's own default on both sides:
	 * the synced input never reaches them, and a frontend's choice there is
	 * local. Taking it would be worse than useless - PCSX-ReARMed's load_game
	 * makes all 8 ports standard pads, and RetroArch then sets ports 3-8 on a
	 * spruce guest only. Any change calls padChanged(), whose replug timer
	 * the savestate does not carry, so the guest's first pad poll after the
	 * sync read "no controller" and CTR desynced at frame 129 of every
	 * NextUI-spruce session (2026-11-14). */
	if (same_controllers() && port >= 2) {
		shim_log("frontend asked for device %u on port %u; kept the core's default\n",
		         device, port + 1);
		return;
	}
	if (same_controllers() && port < 2) {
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

/* The answer to the invitation this game sent as it opened: the session
 * link's daemon writes it to invite-result in the state directory
 * (app/sessionlink.h). Shown in place of the waiting message until the other
 * player arrives; NULL with no answer newer than this launch. Read at most
 * once a second. */
static const char* invite_wait_message(void) {
	static char msg[96];
	static struct timeval checked;
	static time_t launched;
	if (!launched) launched = time(NULL) - 20;   /* the invitation goes just before the game opens */
	if (checked.tv_sec && elapsed_ms(&checked) < 1000) return msg[0] ? msg : NULL;
	gettimeofday(&checked, NULL);
	msg[0] = '\0';
	const char* state = getenv("NETPLAY_STATE");
	if (!state || !state[0]) return NULL;
	char path[600], line[96], result[16] = "", nick[40] = "";
	long when = 0;
	snprintf(path, sizeof(path), "%s/invite-result", state);
	FILE* f = fopen(path, "r");
	if (!f) return NULL;
	while (fgets(line, sizeof(line), f)) {
		line[strcspn(line, "\r\n")] = '\0';
		if (!strncmp(line, "result=", 7)) snprintf(result, sizeof(result), "%.15s", line + 7);
		else if (!strncmp(line, "nick=", 5)) snprintf(nick, sizeof(nick), "%.39s", line + 5);
		else if (!strncmp(line, "time=", 5)) when = atol(line + 5);
	}
	fclose(f);
	if (when < (long)launched) return NULL;
	const char* who = nick[0] ? nick : "The other player";
	if (!strcmp(result, "accepted")) snprintf(msg, sizeof(msg), "%s accepted - waiting for them...", who);
	else if (!strcmp(result, "declined")) snprintf(msg, sizeof(msg), "%s declined the invitation", who);
	else if (!strcmp(result, "missing")) snprintf(msg, sizeof(msg), "%s doesn't have this game", who);
	else if (!strcmp(result, "busy")) snprintf(msg, sizeof(msg), "%s is busy (in a game)", who);
	return msg[0] ? msg : NULL;
}

static const char* recovery_status_message(void) {
	if (recovery_kind == NETLINK_RECOVERY_RESET)
		return NetLink_getRole() == NETLINK_ROLE_HOST
		       ? "Resetting both players..."
		       : "Host reset. Synchronizing...";
	if (!netplay_synced)
		return NetLink_getRole() == NETLINK_ROLE_HOST
		       ? "Sending starting state..."
		       : "Receiving state from host...";
	return NetLink_getRole() == NETLINK_ROLE_HOST
	       ? "Sending authoritative state..."
	       : "Resynchronizing from host...";
}

/* A dual-link failure is recoverable unless it is a statement about the two
 * builds. Everything that can be blamed on the network goes through the same
 * Wait / Continue solo / Exit overlay shared-screen sessions already use, so a
 * dropped packet costs a resynchronization rather than the session. */
static void dual_fail(const char* message) {
	dual_failed = 1;
	snprintf(dual_error, sizeof(dual_error), "%s", message);
	shim_log("instanced Gambatte failed: %s\n", dual_error);
}

static void dual_reset_bootstrap(void) {
	dual_identity_sent = dual_identity_checked = 0;
	dual_verdict_sent = dual_verdict_agreed = 0;
	dual_state_sent = dual_state_loaded = 0;
	dual_checkpoint_sent = dual_checkpoint_loaded = 0;
	dual_ready_sent = 0;
	dual_bootstrapped = 0;
	dual_peer_rom_found = dual_same_rom = 0;
	dual_peer_rom_zipped = 0;
	dual_peer_rom_path[0] = '\0';
	dual_wait_since.tv_sec = dual_wait_since.tv_usec = 0;
	memset(own_hashes, 0, sizeof(own_hashes));
	memset(pending_peer_hashes, 0, sizeof(pending_peer_hashes));
	dual_hash_skips = 0;
	dual_state_size = 0;
	dual_switch_state = 0;
	dual_switch_leave = 0;
	rb_leave_requested = 0;
	dual_gap_lo = 1;
	dual_gap_hi = 0;
	NetLink_resetSync();
}

/* The transport is gone or misbehaving. Tear the pairing down to its bootstrap
 * so the next connection generation re-establishes both consoles from scratch,
 * and hand the player the ordinary failure overlay meanwhile. Resuming an
 * instanced timeline across a reconnect is not possible: the peer's replica of
 * our console advanced under inputs we can no longer prove it received. */
static void dual_recoverable_fail(const char* message) {
	if (recovery_failed) return;
	dual_reset_bootstrap();
	recovery_fail(message);
}

/* Hand the launcher a demotion request and ask the frontend to close. The
 * paired core cannot speak Gambatte's network Game Link - it owns the cable
 * between its own two consoles - so a pairing this device cannot host has to
 * become a different process running the network-serial core. */
static void request_serial_fallback(uint32_t reason) {
	static const char* WHY[] = {
		"agreed", "cartridge not installed on both devices",
		"paired core unavailable", "core builds differ",
	};
	const char* why = reason < sizeof(WHY) / sizeof(WHY[0]) ? WHY[reason] : "unknown";
	const char* marker = getenv(SHIM_ENV_FALLBACK);
	if (marker && marker[0]) {
		FILE* f = fopen(marker, "w");
		if (f) { fprintf(f, "%u\n", reason); fclose(f); }
		else shim_log("could not write serial-fallback marker %s: %s\n",
		              marker, strerror(errno));
	} else {
		shim_log("no serial-fallback marker configured; cannot demote automatically\n");
	}
	shim_log("instanced link declined (%s); relaunching on network serial\n", why);
	dual_demoted = 1;
	exit_requested = 1;
	if (fe_environment) fe_environment(RETRO_ENVIRONMENT_SHUTDOWN, NULL);
}

/* Find the peer's cartridge in the local library.
 *
 * Linked play does not require equal ROMs, but it does require that this
 * device can run the peer's console, and no ROM ever crosses the network. Size
 * comes over with the identity precisely so this is a directory walk plus a
 * hash or two rather than hashing an entire Roms tree: distinct Game Boy
 * cartridges of the same length are common, cheap to reject, and rare enough
 * that the SHA-256 is computed only a handful of times.
 *
 * Archives are deliberately not opened. minarch hands us extracted content, so
 * a zipped copy of the peer's ROM cannot be size-matched from the outside and
 * that pairing falls back to network serial. */
static bool romscan_sha256(const void* data, size_t len, uint8_t out[32]) {
	Sha256 hash;
	sha256_init(&hash);
	sha256_update(&hash, data, len);
	sha256_final(&hash, out);
	return true;
}

/* Where the peer's cartridge might be, best bet first.
 *
 * A linked Game Boy cartridge lives in a Game Boy folder, so searching those
 * before the rest of the library is worth doing: on one device that is 2078
 * archives instead of 8489, and 1.6s instead of 6.9s on a cold cache. The whole
 * tree is still searched if that misses, because nothing enforces where a
 * player keeps a file. */
static void peer_rom_dirs(char roots[3][512], const char* dirs[4]) {
	const char* sd = getenv("SDCARD_PATH");
	if (!sd || !sd[0]) sd = "/mnt/SDCARD";
	snprintf(roots[0], 512, "%s/Roms/Game Boy Color (GBC)", sd);
	snprintf(roots[1], 512, "%s/Roms/Game Boy (GB)", sd);
	snprintf(roots[2], 512, "%s/Roms", sd);
	dirs[0] = roots[0];
	dirs[1] = roots[1];
	dirs[2] = roots[2];
	dirs[3] = NULL;
}

/* Long enough for a cold walk of a large library - a measured 2078-archive
 * Game Boy folder takes 1.6s, and the whole tree about 7s - and short enough
 * that a card which has stopped answering does not take the session with it. */
#define PEER_ROM_SEARCH_BUDGET_MS 12000

static bool locate_peer_rom(const uint8_t sha256[32], uint32_t size, uint32_t crc32) {
	char roots[3][512];
	const char* dirs[4];
	peer_rom_dirs(roots, dirs);

	/* The cache belongs beside the pak that produced it, and the pak's location
	 * is only known here through the core we were asked to wrap:
	 * <pak>/cores/override/<platform>/<core>.so. Deriving it from that beats
	 * an environment variable nothing in this process actually sets. */
	char cache_path[512];
	const char* core_path = getenv(SHIM_ENV_REAL_CORE);
	cache_path[0] = '\0';
	if (core_path && core_path[0]) {
		char pak[400];
		snprintf(pak, sizeof(pak), "%s", core_path);
		int trimmed = 0;
		for (; trimmed < 4; trimmed++) {
			char* slash = strrchr(pak, '/');
			if (!slash) break;
			*slash = '\0';
		}
		if (trimmed == 4 && pak[0]) {
			const char* state = getenv("NETPLAY_STATE");
			if (state && state[0]) snprintf(cache_path, sizeof(cache_path), "%s/romscan.cache", state);
			else snprintf(cache_path, sizeof(cache_path), "%s/state/romscan.cache", pak);
		}
	}
	/* Without a usable pak directory the cache simply does not persist; the
	 * search still works, it is only slower. */
	RomScanCache* cache = cache_path[0] ? romscan_cache_open(cache_path) : NULL;

	struct timeval started, finished;
	gettimeofday(&started, NULL);
	/* A large library can take this well past a frame. That is work, not a
	 * frontend that has gone away, and telling the peer we are stalled would
	 * only make it stop sending us the thing we are about to need. */
	NetLink_setCoreRunning(true);
	bool zipped = false;
	size_t examined = 0;
	/* Bounded, because the peer is blocked on this. A library on a slow or
	 * damaged card can take arbitrarily long to walk, and an unbounded search
	 * here freezes both devices with nothing on screen to distinguish it from a
	 * crash - which is exactly what happened. Giving up early costs a serial
	 * fallback; not giving up costs the session. */
	const RomScanResult result =
		romscan_find(cache, dirs, sha256, size, crc32,
		             dual_peer_rom_path, sizeof(dual_peer_rom_path),
		             &dual_peer_rom_zip, &zipped, PEER_ROM_SEARCH_BUDGET_MS,
		             &examined, romscan_sha256);
	const bool found = result == ROMSCAN_FOUND;
	NetLink_setCoreRunning(false);
	gettimeofday(&finished, NULL);
	dual_peer_rom_zipped = found && zipped;

	const size_t known = romscan_cache_count(cache);
	const size_t added = romscan_cache_added(cache);
	romscan_cache_close(cache);

	const unsigned took_ms = timeval_delta_us(&started, &finished) / 1000;
	if (found)
		shim_log("peer cartridge found %s%s (%ums, %zu examined, %zu archives "
		         "known, %zu newly read)\n",
		         dual_peer_rom_path, dual_peer_rom_zipped ? " (in archive)" : "",
		         took_ms, examined, known, added);
	else if (result == ROMSCAN_TIMED_OUT)
		shim_log("gave up looking for the peer cartridge (%u bytes, crc32 %08x) "
		         "after %ums and %zu entries; %zu archives known, %zu newly read\n",
		         size, crc32, took_ms, examined, known, added);
	else
		shim_log("peer cartridge (%u bytes, crc32 %08x) is not installed (%ums, "
		         "%zu examined, %zu archives known, %zu newly read)\n",
		         size, crc32, took_ms, examined, known, added);
	return found;
}

/* Reload the pair with one ROM per console. Console A is always index 0 and
 * console B index 1, so both handhelds build the same two-console machine
 * regardless of which one they present. minarch has already populated the
 * visible console's SRAM from this device's .sav, and that is the only copy of
 * the player's save in the process, so it is carried across the reload. */
static bool dual_rebuild_content(const char* peer_rom) {
	bool linked = peer_rom && peer_rom[0];
	/* Everything that can fail is checked before the running content is torn
	 * down. Past core.unload_game() there is no clean way back except loading
	 * something, and the frontend would be left with a core holding no game. */
	if (!dual_own_rom || !dual_own_rom_len || (linked && !core.load_game_special)) {
		shim_log("cannot rebuild the pair: %s\n",
		         !dual_own_rom_len ? "local cartridge was not retained"
		                           : "core has no two-content entry point");
		return false;
	}
	uint32_t sram_size = 0, rtc_size = 0;
	if (!dual_memory_sizes(dual_local_console, &sram_size, &rtc_size)) return false;
	uint8_t* sram = sram_size ? malloc(sram_size) : NULL;
	uint8_t* rtc = rtc_size ? malloc(rtc_size) : NULL;
	bool ok = (!sram_size || sram) && (!rtc_size || rtc);
	if (ok && sram_size) {
		void* p = core.dual_get_memory_data(dual_local_console, RETRO_MEMORY_SAVE_RAM);
		if (p) memcpy(sram, p, sram_size); else ok = false;
	}
	if (ok && rtc_size) {
		void* p = core.dual_get_memory_data(dual_local_console, RETRO_MEMORY_RTC);
		if (p) memcpy(rtc, p, rtc_size); else ok = false;
	}

	void* peer_data = NULL;
	size_t peer_len = 0;
	if (ok && linked) {
		ok = dual_peer_rom_zipped
		   ? romscan_zip_extract(peer_rom, &dual_peer_rom_zip, &peer_data, &peer_len)
		   : read_whole_file(peer_rom, &peer_data, &peer_len);
	}

	struct retro_game_info own;
	memset(&own, 0, sizeof(own));
	own.path = dual_local_rom_path[0] ? dual_local_rom_path : NULL;
	own.data = dual_own_rom;
	own.size = dual_own_rom_len;

	/* Whether this console holds the player's cartridge again after the reload,
	 * whichever path put it there. */
	bool own_loaded = false;
	if (ok) {
		core.unload_game();
		ok = core.dual_set_visible_console(dual_local_console);
		if (ok && linked) {
			struct retro_game_info infos[2];
			memset(infos, 0, sizeof(infos));
			/* Index is the console, not the owner: console A is always 0 on both
			 * handhelds, so each builds the same two-console machine. */
			unsigned local = dual_local_console == GAMBATTE_DUAL_CONSOLE_A ? 0 : 1;
			infos[local] = own;
			infos[!local].path = peer_rom;
			infos[!local].data = peer_data;
			infos[!local].size = peer_len;
			ok = core.load_game_special(GAMBATTE_DUAL_SUBSYSTEM_ID, infos, 2);
		} else if (ok) {
			ok = core.load_game(&own);
		}
		own_loaded = ok;
		if (!ok) {
			/* Put the player's own game back rather than leaving the frontend
			 * attached to a core with no content. The session is finished either
			 * way, but a visible game beats a black screen. */
			core.dual_set_visible_console(dual_local_console);
			own_loaded = core.load_game(&own);
			if (!own_loaded)
				shim_log("could not restore the local cartridge after a failed pair rebuild\n");
		}
	}

	/* Restore after the reload: the core reallocates both consoles' memory.
	 * This runs on the fallback reload too. minarch writes the visible console's
	 * SRAM to the player's .sav on quit, so a reloaded cartridge left blank
	 * would overwrite the real save. */
	bool restored = own_loaded;
	if (restored && sram_size) {
		void* p = core.dual_get_memory_data(dual_local_console, RETRO_MEMORY_SAVE_RAM);
		uint32_t now_size = 0, now_rtc = 0;
		if (p && dual_memory_sizes(dual_local_console, &now_size, &now_rtc) &&
		    now_size == sram_size) memcpy(p, sram, sram_size);
		else restored = false;
	}
	if (restored && rtc_size) {
		void* p = core.dual_get_memory_data(dual_local_console, RETRO_MEMORY_RTC);
		if (p) memcpy(p, rtc, rtc_size); else restored = false;
	}
	if (own_loaded && !restored)
		shim_log("could not carry the local save across the pair rebuild\n");
	ok = ok && restored;

	free(sram);
	free(rtc);
	free(peer_data);
	if (ok && linked)
		shim_log("loaded linked cartridges: console %c local, console %c from %s\n",
		         dual_local_console ? 'B' : 'A', dual_peer_console ? 'B' : 'A', peer_rom);
	else if (ok)
		shim_log("rebuilt the pair from the local cartridge alone\n");
	return ok;
}

/* Both handhelds end up running the same two consoles. Each sends its own
 * console's save memory once and loads the peer's into its replica, which is
 * what carries SRAM/RTC across without ever persisting the peer's save locally.
 * After the ready barrier only inputs and diagnostics use Wi-Fi.
 *
 * Ahead of that sits the agreement: identity, then a verdict each. Instanced
 * play needs *both* devices able to run *both* cartridges, and only this side
 * can answer that about this side's library - so the verdict is exchanged and
 * ANDed rather than inferred. A no from either demotes both to network serial,
 * which is a relaunch, not a failure. */
static bool dual_bootstrap_tick(void) {
	if (dual_failed || dual_bootstrapped) return dual_bootstrapped;
	/* Already asked the launcher for the network-serial core; the frontend is
	 * shutting down. Asking again every frame would rewrite the marker and
	 * re-issue SHUTDOWN for as long as it takes to get there. */
	if (dual_demoted) return false;

	if (!NetLink_isConnected()) {
		if (!dual_wait_since.tv_sec) gettimeofday(&dual_wait_since, NULL);
		if (elapsed_ms(&dual_wait_since) > peer_wait_timeout_ms())
			dual_recoverable_fail("Peer unavailable.");
		return false;
	}

	uint32_t generation = NetLink_connectionGeneration();
	if (generation != dual_generation) {
		dual_generation = generation;
		dual_reset_bootstrap();
		shim_log("connection %u requires a fresh instanced bootstrap\n", generation);
	}
	if (!dual_wait_since.tv_sec) gettimeofday(&dual_wait_since, NULL);
	if (elapsed_ms(&dual_wait_since) > peer_wait_timeout_ms()) {
		dual_recoverable_fail("Peer stopped responding during setup.");
		return false;
	}

	if (!dual_identity_sent) {
		if (!rom_hash_ready) {
			dual_fail("Could not identify the local cartridge.");
			return false;
		}
		/* Let the probes settle before proposing - one sample is not a
		 * maximum - but never wait past that: a link that has not answered a
		 * probe in RTT_SETTLE_MS is not one whose measurement we would trust
		 * anyway, and the configured value stands. */
		if (!NetLink_peerFeaturesKnown()) return false;   /* as for shared screen */
		if (!input_delay_pinned) {
			if (!rtt_settled(&dual_wait_since)) return false;
			adopt_measured_delay(rtt_proposed_delay());
		}
		NetLinkSessionIdentity mine;
		memset(&mine, 0, sizeof(mine));
		memcpy(mine.rom_sha256, rom_sha256, sizeof(mine.rom_sha256));
		mine.mode = 2; /* instanced link */
		rb_consider_offer();
		rb_delay_from_link();
		if (rb_offer && !rb_final && rb_peer_reads_offer())
			mine.mode |= RB_MODE_OFFER | (rb_canon ? RB_MODE_CANON : 0) | ((uint32_t)rb_delay << 16);
		mine.input_delay = (uint32_t)input_delay;
		mine.core_identity = core_identity();
		mine.rom_size = dual_local_rom_size;
		/* CRC32 of the same bytes rom_sha256 covers. A zip records this for its
		 * contents, so the peer can reject almost every candidate in a library
		 * without decompressing any of it. It is a filter only - the SHA-256
		 * still decides. */
		mine.rom_crc32 = dual_local_rom_crc32;
		mine.wall_clock_utc = (uint64_t)time(NULL);
		dual_local_wall_clock = mine.wall_clock_utc;
		/* state_size and the save-memory sizes describe the *pair*, and the pair
		 * is not final until linked content is loaded below. They are checked
		 * where they are used: apply_dual_memory compares sizes against the
		 * console it is writing, and the checkpoint length must equal
		 * dual_serialize_size() exactly. */
		if (!NetLink_sendSessionIdentity(&mine)) return false;
		dual_identity_sent = 1;
		shim_log("sent instanced-link identity\n");
	}

	if (!dual_identity_checked) {
		NetLinkSessionIdentity peer;
		if (!NetLink_takeSessionIdentity(&peer)) return false;
		if ((peer.mode & 0xffu) != 2) {
			dual_fail("Peer is not set up for instanced link play.");
			return false;
		}
		adopt_peer_delay(peer.input_delay, "peer");
		rb_agree(peer.mode);
		if (peer.core_identity != core_identity()) {
			request_serial_fallback(NETLINK_LINK_CORE_MISMATCH);
			return false;
		}
		dual_same_rom = !memcmp(peer.rom_sha256, rom_sha256, sizeof(rom_sha256));
		/* A GB cartridge is at most 8MB; anything else is not one, and hunting
		 * for it would only waste the player's time. */
		if (dual_same_rom) {
			dual_peer_rom_found = 1;
			shim_log("both consoles run the same cartridge\n");
		} else if (peer.rom_size && peer.rom_size <= 8u * 1024u * 1024u) {
			dual_peer_rom_found = locate_peer_rom(peer.rom_sha256, peer.rom_size,
			                                      peer.rom_crc32);
		} else {
			dual_peer_rom_found = 0;
			shim_log("peer declared an implausible cartridge size %u\n", peer.rom_size);
		}
		/* Each cartridge should show its own owner's time of day, and both
		 * devices have to install the same pair for the two replicas to agree.
		 * Console A is the host's, console B the client's, so both sides can
		 * work out the same two numbers from the two identities. */
		{
			const uint64_t host_clock = NetLink_getRole() == NETLINK_ROLE_HOST
			                          ? dual_local_wall_clock : peer.wall_clock_utc;
			const uint64_t client_clock = NetLink_getRole() == NETLINK_ROLE_HOST
			                            ? peer.wall_clock_utc : dual_local_wall_clock;
			if (!core.dual_set_clock_epochs(host_clock, client_clock)) {
				dual_fail("Could not set the linked cartridge clocks.");
				return false;
			}
			shim_log("cartridge clocks set: A=%llu B=%llu (peer is %+lld s from us)\n",
			         (unsigned long long)host_clock,
			         (unsigned long long)client_clock,
			         (long long)((int64_t)peer.wall_clock_utc -
			                     (int64_t)dual_local_wall_clock));
		}
		dual_identity_checked = 1;
		shim_log("peer identity accepted; agreed input delay %d\n", input_delay);
	}

	if (!dual_verdict_sent) {
		if (!NetLink_sendLinkVerdict(dual_peer_rom_found != 0,
		                             dual_peer_rom_found ? NETLINK_LINK_OK
		                                                 : NETLINK_LINK_NO_PEER_ROM))
			return false;
		dual_verdict_sent = 1;
	}

	if (!dual_verdict_agreed) {
		bool peer_can_pair = false;
		uint32_t peer_reason = NETLINK_LINK_OK;
		if (!NetLink_takeLinkVerdict(&peer_can_pair, &peer_reason)) return false;
		if (!dual_peer_rom_found || !peer_can_pair) {
			request_serial_fallback(!dual_peer_rom_found ? NETLINK_LINK_NO_PEER_ROM
			                                             : peer_reason);
			return false;
		}
		dual_verdict_agreed = 1;
		shim_log("instanced link agreed by both devices\n");
	}

	/* Different cartridges need the pair rebuilt with one per console. The
	 * same-cartridge case arrives already loaded that way and must not be
	 * disturbed - a reload would discard the frontend's SRAM population for
	 * nothing - so this compares against what is loaded rather than doing it
	 * once. A peer that reconnects having relaunched a different game is the
	 * case that makes the difference. */
	{
		const char* want = dual_same_rom ? "" : dual_peer_rom_path;
		if (!dual_content_built || strcmp(dual_content_rom, want)) {
			if (!dual_rebuild_content(want)) {
				dual_fail("Could not load the linked cartridges together.");
				return false;
			}
			snprintf(dual_content_rom, sizeof(dual_content_rom), "%s", want);
			dual_content_built = 1;
		}
	}

	if (!dual_state_sent) {
		void* state = NULL;
		size_t len = 0;
		if (!capture_dual_memory(dual_local_console, &state, &len)) {
			dual_fail("Could not capture local Gambatte save memory.");
			return false;
		}
		bool sent = NetLink_sendState(NETLINK_STATE_CONSOLE_MEMORY, state, len);
		free(state);
		if (!sent) return false;
		dual_state_sent = 1;
		shim_log("sent console %c save memory to peer (%zu bytes)\n",
		         dual_local_console ? 'B' : 'A', len);
	}

	if (!dual_state_loaded) {
		void* peer_state = NULL;
		size_t peer_len = 0;
		if (!NetLink_takeState(NETLINK_STATE_CONSOLE_MEMORY, &peer_state, &peer_len))
			return false;
		bool loaded = apply_dual_memory(dual_peer_console, peer_state, peer_len);
		free(peer_state);
		if (!loaded) {
			dual_fail("Paired Gambatte could not adopt the peer save memory.");
			return false;
		}
		dual_state_loaded = 1;
		shim_log("console %c save memory adopted\n",
		         dual_peer_console ? 'B' : 'A');
	}

	/* The memory exchange makes both logical consoles equivalent. One paired
	 * checkpoint from the host then removes any residual initialization or RTC
	 * timing difference before the first synchronized input frame. */
	if (NetLink_getRole() == NETLINK_ROLE_HOST && !dual_checkpoint_sent) {
		if (!core.dual_is_checkpoint_safe()) return false;
		dual_state_size = core.dual_serialize_size();
		size_t len = dual_state_size;
		void* state = len ? malloc(len) : NULL;
		/* Zero first: the shared-screen capture does the same, and a buffer the
		 * core does not completely fill would otherwise put this device's heap
		 * into a payload both devices hash. */
		if (state) memset(state, 0, len);
		if (!state || !core.dual_serialize(state, len)) {
			free(state);
			dual_fail("Could not capture paired Gambatte checkpoint.");
			return false;
		}
		bool sent = NetLink_sendState(NETLINK_STATE_PAIRED_CHECKPOINT, state, len);
		/* Adopt our own checkpoint, so the last state-affecting operation is
		 * the identical unserialize on both devices rather than a capture here
		 * and a restore there. Costs one load at bootstrap and removes a whole
		 * class of asymmetry between the two replicas. */
		bool adopted = sent && core.dual_unserialize(state, len);
		free(state);
		if (!sent) return false;
		if (!adopted) {
			dual_fail("Host could not adopt its own paired checkpoint.");
			return false;
		}
		dual_checkpoint_sent = dual_checkpoint_loaded = 1;
		shim_log("sent authoritative paired checkpoint (%zu bytes) and adopted it\n", len);
	}
	if (NetLink_getRole() == NETLINK_ROLE_CLIENT && !dual_checkpoint_loaded) {
		void* state = NULL;
		size_t len = 0;
		if (!NetLink_takeState(NETLINK_STATE_PAIRED_CHECKPOINT, &state, &len))
			return false;
		/* Same point in the exchange as the host's, so both devices have called
		 * the mutating size query exactly once by the time play starts. */
		dual_state_size = core.dual_serialize_size();
		bool loaded = core.dual_is_checkpoint_safe() &&
		              len == dual_state_size &&
		              core.dual_unserialize(state, len);
		free(state);
		if (!loaded) {
			dual_fail("Could not adopt host paired Gambatte checkpoint.");
			return false;
		}
		dual_checkpoint_loaded = 1;
		shim_log("adopted authoritative paired checkpoint\n");
	}
	if (!dual_checkpoint_loaded) return false;

	if (!dual_ready_sent) {
		NetLink_resetTimeline();
		if (!NetLink_ackResync(DUAL_READY_EPOCH, true)) return false;
		dual_ready_sent = 1;
		shim_log("paired checkpoint ready; waiting at input barrier\n");
		return false;
	}

	uint32_t ready_epoch = 0;
	bool peer_loaded = false;
	if (!NetLink_takeResyncAck(&ready_epoch, &peer_loaded)) return false;
	if (ready_epoch != DUAL_READY_EPOCH || !peer_loaded) {
		dual_fail("Peer rejected the instanced-link bootstrap.");
		return false;
	}
	memset(local_inputs, 0, sizeof(local_inputs));
	dual_frame = 0;
	last_scheduled = 0;
	input_scheduled = 0;
	dual_bootstrapped = 1;
	dual_wait_since.tv_sec = dual_wait_since.tv_usec = 0;
	recovery_failed = 0;
	recovery_error[0] = '\0';
	if (rb_agreed && rb_dual) {
		timeline_start_frame = 0;
		rb_reset_timeline(0);
	}
	shim_log("instanced paired core ready; cable is local and Wi-Fi is input-only\n");
	return true;
}

static uint32_t timeval_delta_us(const struct timeval* from, const struct timeval* to) {
	long sec = to->tv_sec - from->tv_sec;
	long usec = to->tv_usec - from->tv_usec;
	long long total = (long long)sec * 1000000LL + usec;
	if (total <= 0) return 0;
	return total > UINT32_MAX ? UINT32_MAX : (uint32_t)total;
}

/* One paired core call advances both consoles and the cable between them. */
static bool run_dual_frame(void) {
	struct timeval started, finished;
	gettimeofday(&started, NULL);
	NetLink_setCoreRunning(true);
	core.run();
	NetLink_setCoreRunning(false);
	gettimeofday(&finished, NULL);
	uint32_t elapsed = timeval_delta_us(&started, &finished);
	dual_pair_run_us += elapsed;
	if (elapsed > dual_pair_run_max_us) dual_pair_run_max_us = elapsed;
	return true;
}

static void dual_report_pacing(void) {
	if (!stat_since.tv_sec) { gettimeofday(&stat_since, NULL); return; }
	if (!dual_frame || dual_frame % PACING_INTERVAL) return;
	struct timeval now;
	gettimeofday(&now, NULL);
	long ms = (now.tv_sec - stat_since.tv_sec) * 1000L
	        + (now.tv_usec - stat_since.tv_usec) / 1000L;
	if (ms <= 0) return;
	unsigned fps10 = (unsigned)((stat_frames * 10000UL) / (unsigned long)ms);
	unsigned total = stat_frames + stat_stalls;
	unsigned stall_pct = total ? (unsigned)((stat_stalls * 100UL) / total) : 0;
	shim_log("instanced pacing: %u paired frames in %ldms (%u.%u fps), "
	         "input stalls %u (%u%%), longest %u, waits %u, pauses %u, delay %d\n",
	         stat_frames, ms, fps10 / 10, fps10 % 10, stat_stalls,
	         stall_pct, stat_stall_max, stat_waits, stat_pauses,
	         rb_active ? rb_delay_agreed : input_delay);
	if (rb_active) rb_report();
	if (stat_frames) {
		shim_log("instanced core time: paired call avg %lluus max %uus "
		         "(both consoles and the local cable)\n",
		         (unsigned long long)(dual_pair_run_us / stat_frames), dual_pair_run_max_us);
	}
	stat_frames = stat_stalls = stat_stall_max = stat_waits = stat_pauses = 0;
	dual_pair_run_us = 0;
	dual_pair_run_max_us = 0;
	stat_since = now;
	if (delay_adapts() && !input_delay_pinned && NetLink_getRole() == NETLINK_ROLE_HOST &&
	    dual_bootstrapped && !dual_switch_state && !rb_active)
		propose_delay_switch(dual_frame);
}

/* Agree and apply a delay switch (internet). `frame` is the frame about to
 * run - dual_frame or netplay_frame. True when it must wait: the host has
 * reached the switch frame without the guest's answer, and running on could
 * leave the two on different delays. */
static bool delay_switch_tick(uint32_t frame) {
	/* Sessions that do not adapt switch only to leave paired rollback. */
	if (!delay_adapts() && !(rb_agreed && rb_dual)) return false;
	uint32_t f, d;
	bool ok;
	if (NetLink_getRole() == NETLINK_ROLE_CLIENT && NetLink_takeDelaySwitch(&f, &d)) {
		bool leave = (d & DUAL_SWITCH_LEAVE) != 0;
		d &= 0xffu;
		/* Only a frame we have not reached yet can be switched at by both. */
		bool accept = !dual_switch_state && (int32_t)(f - frame) > 0 && d >= 1 && d <= 20 &&
		              (!leave || (rb_active && rb_dual));
		NetLink_sendDelaySwitchAck(f, accept);
		if (accept) {
			dual_switch_state = 2;
			dual_switch_frame = f;
			dual_switch_delay = (int)d;
			dual_switch_leave = leave;
		}
		shim_log("%s input delay %u from frame %u (at frame %u)%s\n",
		         accept ? "accepted" : "refused, too late:", d, f, frame,
		         leave ? ", leaving rollback" : "");
	}
	if (NetLink_getRole() == NETLINK_ROLE_HOST && dual_switch_state == 1 &&
	    NetLink_allDelaySwitchAcked(dual_switch_frame, &ok)) {
		dual_switch_state = ok ? 2 : 0;
		if (!ok) {
			shim_log("a guest was past frame %u; delay stays %d\n", dual_switch_frame, input_delay);
			gettimeofday(&delay_changed_at, NULL);
			if (dual_switch_leave) { dual_switch_leave = 0; rb_leave_requested = 0; }
		}
	}
	if (dual_switch_state == 1 && (int32_t)(frame - dual_switch_frame) >= 0) return true;
	/* A leave is carried out by rollback itself (rb_leave_at). */
	if (dual_switch_state == 2 && frame == dual_switch_frame && !dual_switch_leave) {
		int old = input_delay;
		if (dual_switch_delay > old) {
			dual_gap_lo = dual_switch_frame + (uint32_t)old;
			dual_gap_hi = dual_switch_frame + (uint32_t)dual_switch_delay - 1;
		}
		input_delay = dual_switch_delay;
		dual_switch_state = 0;
		gettimeofday(&delay_changed_at, NULL);
		shim_log("input delay %d -> %d at frame %u\n", old, input_delay, frame);
	}
	return false;
}

/* Hash both consoles plus the link coordinator at fixed frames and compare with
 * the peer's hash of the same frame.
 *
 * Symmetric and identically timed on both devices: each hashes at the same
 * dual_frame and the comparison happens separately, whenever the peer's value
 * turns up, so a hash arriving a frame late is not itself a source of
 * divergence. Frame-keyed rings make ordering irrelevant.
 *
 * The paired checkpoint deliberately excludes presentation, diagnostics and
 * cached input, which is what lets two devices showing different consoles hash
 * the same bytes.
 *
 * Returns true if the session has been failed. */
static bool dual_check_agreement(void) {
	if (!core.dual_serialize_size || !core.dual_serialize) return false;

	if (dual_frame % HASH_INTERVAL == 0) {
		/* Not a skippable condition. A device that skipped a round would be
		 * comparing states reached by different routes from then on, and a
		 * failure there would say nothing about the emulation. The bus is idle
		 * at a frame boundary
		 * by construction - both consoles have finished and their service loops
		 * drained before core.run() returns - so this should not fire; if it
		 * does, the assumption is wrong and saying so beats poisoning the run. */
		if (!core.dual_is_checkpoint_safe()) {
			dual_hash_skips++;
			shim_log("paired state not capturable at frame %u; the serial bus was "
			         "not idle at a frame boundary\n", dual_frame);
			dual_recoverable_fail("Could not verify the linked consoles.");
			return true;
		}
		/* Asked every time, not once at bootstrap: a core's state can grow
		 * mid-session (mGBA's does once the game first writes its save), and
		 * serializing into the old size then fails. Both replicas hold the
		 * same state, so they agree on the size too. */
		size_t now = core.dual_serialize_size();
		if (now) dual_state_size = now;
		if (dual_state_size && dual_state_size != dual_hash_buf_len) {
			free(dual_hash_buf);
			dual_hash_buf = malloc(dual_state_size);
			dual_hash_buf_len = dual_hash_buf ? dual_state_size : 0;
		}
		/* A session that agreed rollback keeps comparing game memory after
		 * leaving it, as shared screen does (check_by_memory). */
		if (rb_agreed && rb_dual) {
			uint32_t mine = rb_mem_hash();
			unsigned slot = (dual_frame / HASH_INTERVAL) % HASH_HISTORY;
			own_hashes[slot] = (StateHash){ dual_frame, mine, 1 };
			NetLink_sendHash(dual_frame, mine);
		} else if (dual_hash_buf) {
			memset(dual_hash_buf, 0, dual_hash_buf_len);
			if (!core.dual_serialize(dual_hash_buf, dual_hash_buf_len)) {
				static bool reported;
				if (!reported)
					shim_log("paired state could not be serialized at frame %u (%zu bytes); "
					         "this check is skipped\n", dual_frame, dual_hash_buf_len);
				reported = true;
			} else {
				uint32_t mine = hash_bytes(dual_hash_buf, dual_hash_buf_len);
				unsigned slot = (dual_frame / HASH_INTERVAL) % HASH_HISTORY;
				own_hashes[slot] = (StateHash){ dual_frame, mine, 1 };
				NetLink_sendHash(dual_frame, mine);
				if (!dual_frame)
					shim_log("paired state at frame 0: %08x (%zu bytes)\n",
					         mine, dual_hash_buf_len);
			}
		}
	}

	return dual_compare_hashes();
}

/* The comparison half, also what paired rollback calls: each peer hash against
 * ours for the same frame, whichever arrived first. True if the session has
 * been failed. */
static bool dual_compare_hashes(void) {
	uint32_t f, h;
	while (NetLink_takeHash(&f, &h)) {
		unsigned p = (f / HASH_INTERVAL) % HASH_HISTORY;
		pending_peer_hashes[p] = (StateHash){ f, h, 1 };
	}

	for (unsigned p = 0; p < HASH_HISTORY; p++) {
		if (!pending_peer_hashes[p].valid) continue;
		f = pending_peer_hashes[p].frame;
		h = pending_peer_hashes[p].hash;
		unsigned sl = (f / HASH_INTERVAL) % HASH_HISTORY;
		if (!own_hashes[sl].valid || own_hashes[sl].frame != f) continue;
		pending_peer_hashes[p].valid = 0;
		if (own_hashes[sl].hash == h) {
			shim_log("paired consoles agree at frame %u (%08x)\n", f, h);
			continue;
		}
		/* Nothing can be salvaged: an in-process cable has no resync, and both
		 * replicas have been feeding their players a different game since some
		 * frame before this one. Say so and offer the usual choices. */
		shim_log("PAIRED DESYNC at frame %u (ours %08x, peer %08x) after %u skipped checks\n",
		         f, own_hashes[sl].hash, h, dual_hash_skips);
		dual_recoverable_fail("Consoles have diverged. Link play stopped.");
		return true;
	}
	return false;
}

/* Returns true when this frontend frame was fully handled (including waits). */
static bool dual_link_tick(void) {
	NetLink_markFrame();
	/* Continue solo keeps the paired core - it is the only thing that can run
	 * this content - and simply stops taking the peer's console anywhere. The
	 * abandoned console holds neutral input; it is still emulated, so the link
	 * cable stays electrically sane and the local save keeps working. */
	if (solo_mode) {
		dual_primary_buttons = fe_input_state
			? (uint16_t)fe_input_state(0, RETRO_DEVICE_JOYPAD, 0, RETRO_DEVICE_ID_JOYPAD_MASK)
			: 0;
		dual_shadow_buttons = 0;
		run_dual_frame();
		dual_frame++;
		return true;
	}
	/* A new connection replaces the one this pairing was built on: re-pair from
	 * the host's consoles now. The bootstrap's own generation check sits behind
	 * dual_bootstrapped and recovery_failed, so on its own a paired game that
	 * lost its link waited out the old connection's inputs for 30 s, then held
	 * the failure overlay over a link that was already back (Tetris on Gambatte
	 * Dual through the TURN relay, 2026-11-19). Shared-screen sessions resync
	 * on a new connection the same way (netplay_handshake). */
	if (!dual_failed && (dual_bootstrapped || recovery_failed) && NetLink_isConnected() &&
	    NetLink_connectionGeneration() != dual_generation) {
		shim_log("connection %u replaces %u: re-pairing both consoles from the host's\n",
		         NetLink_connectionGeneration(), dual_generation);
		dual_reset_bootstrap();
		recovery_failed = 0;
		recovery_error[0] = '\0';
		input_stall_since.tv_sec = input_stall_since.tv_usec = 0;
		stall_run = 0;
	}
	/* dual_failed is terminal - the two builds or the two cartridges cannot be
	 * paired at all. recovery_failed is the recoverable kind and shares the
	 * shared-screen overlay, so a dropped link offers Wait / Solo / Exit. */
	if (dual_failed) {
		if (fe_input_poll) fe_input_poll();
		present_paused_frame(dual_frame, dual_error);
		present_paused_audio();
		return true;
	}
	if (recovery_failed) {
		if (fe_input_poll) fe_input_poll();
		failure_input_tick();
		char failure_message[224];
		failure_overlay_message(failure_message, sizeof(failure_message));
		present_paused_frame(dual_frame, failure_message);
		present_paused_audio();
		return true;
	}
	if (peer_pause_tick(dual_frame)) return true;
	if (!dual_bootstrap_tick()) {
		if (fe_input_poll) fe_input_poll();
		const char* invited = NetLink_isConnected() ? NULL : invite_wait_message();
		present_paused_frame(dual_frame,
		                     exit_requested ? "Switching to link cable..."
		                     : dual_failed ? dual_error
		                     : invited ? invited
		                     : dual_verdict_agreed ? "Synchronizing linked consoles..."
		                     : "Starting instanced link...");
		present_paused_audio();
		return true;
	}
	if (rb_active && rb_dual) {
		/* A guest's request to leave reaches the host as shared screen's does. */
		uint32_t req;
		if (NetLink_getRole() == NETLINK_ROLE_HOST && NetLink_takeResyncRequest(&req) &&
		    (req & RB_RESYNC_LEAVE))
			rb_propose_leave();
		if (delay_switch_tick(dual_frame)) {
			if (fe_input_poll) fe_input_poll();
			present_paused_frame(stall_run, NULL);
			present_paused_audio();
			stat_stalls++;
			return true;
		}
		rb_frame();
		return true;
	}
	if (delay_switch_tick(dual_frame)) {
		if (fe_input_poll) fe_input_poll();
		present_paused_frame(stall_run, NULL);
		present_paused_audio();
		stat_stalls++;
		return true;
	}

	uint32_t target = dual_frame + (uint32_t)input_delay;
	if (!input_scheduled || target > last_scheduled) {
		/* uint16_t first: the callback returns int16_t, and a set bit 15 (R3)
		 * would otherwise sign-extend across the reset flag below and reset a
		 * console on both replicas. */
		uint32_t local = fe_input_state
			? (uint16_t)fe_input_state(0, RETRO_DEVICE_JOYPAD, 0, RETRO_DEVICE_ID_JOYPAD_MASK)
			: 0;
		if (dual_reset_pending) local |= DUAL_INPUT_RESET;
		local_inputs[target % 256] = local;
		if (!NetLink_sendInput(target, local)) {
			/* The transport closed the connection. Do not consume the queued
			 * reset: the next generation re-bootstraps and can still carry it. */
			dual_recoverable_fail("Lost contact with the other player.");
			return true;
		}
		last_scheduled = target;
		input_scheduled = 1;
		dual_reset_pending = 0;
	}
	/* Frames left without inputs by a delay rise play neutral on both. */
	bool gap = dual_frame >= dual_gap_lo && dual_frame <= dual_gap_hi;
	uint32_t mine = (dual_frame < (uint32_t)input_delay || gap) ? 0 : local_inputs[dual_frame % 256];
	uint32_t theirs = 0;
	if (!gap && dual_frame >= (uint32_t)input_delay &&
	    !NetLink_getRemoteInput(dual_frame, &theirs)) {
		if (fe_input_poll) fe_input_poll();
		if (!input_stall_since.tv_sec) {
			gettimeofday(&input_stall_since, NULL);
			dual_input_requested_frame = dual_frame - 1;
		}
		/* If every redundant copy was lost, ask for one retransmit instead of
		 * waiting the frame out to the 30 s failure: on a LAN at once, over
		 * the internet once it is ~4 frames late, as the shared-screen path. */
		if (dual_input_requested_frame != dual_frame &&
		    elapsed_ms(&input_stall_since) >= (NetLink_isInternet() ? INPUT_REQUEST_LATE_MS : 0)) {
			NetLink_requestInput(dual_frame);
			dual_input_requested_frame = dual_frame;
		}
		if (elapsed_ms(&input_stall_since) > peer_wait_timeout_ms()) {
			dual_recoverable_fail(NetLink_isConnected()
			                      ? "Peer stopped sending input."
			                      : "Peer disconnected.");
			return true;
		}
		bool explain = note_input_stall();
		present_paused_frame(stall_run, explain ? "Waiting for other player's input..." : NULL);
		present_paused_audio();
		return true;
	}
	input_stall_since.tv_sec = input_stall_since.tv_usec = 0;
	stall_run = 0;
	if (mine & DUAL_INPUT_RESET) {
		if (!core.dual_reset_console(dual_local_console)) {
			dual_fail("Could not reset the local logical console.");
			return true;
		}
		shim_log("applied synchronized reset to console %c at frame %u\n",
		         dual_local_console ? 'B' : 'A', dual_frame);
	}
	if (theirs & DUAL_INPUT_RESET) {
		if (!core.dual_reset_console(dual_peer_console)) {
			dual_fail("Could not mirror the peer logical-console reset.");
			return true;
		}
		shim_log("applied synchronized peer reset to console %c at frame %u\n",
		         dual_peer_console ? 'B' : 'A', dual_frame);
	}
	/* Sixteen buttons: inputs scheduled under rollback carry its lead count in
	 * bits 16-23 until those frames have passed. */
	dual_primary_buttons = mine & 0xffffu;
	dual_shadow_buttons = theirs & 0xffffu;
	/* Before the advance, so dual_frame names the state being hashed and the
	 * first check covers frame 0 - which is exactly the assertion that the
	 * bootstrap checkpoint left both devices holding the same two consoles. */
	if (dual_check_agreement()) return true;
	if (!run_dual_frame()) return true;
	dual_frame++;
	stat_frames++;
	session_frames++;
	dual_report_pacing();
	return true;
}

//////////////////////////////////////////////////////////////////////////////
// RetroArch peer (session protocol=retroarch)
//
// Shared-screen lockstep against stock RetroArch netplay, over raproto.c. The
// frame numbers are RetroArch's: a client adopts the host's, a host starts at
// 0 when the first client syncs. What RetroArch requires of a peer, and why
// each piece below is shaped the way it is, is in
// docs/analysis/retroarch-protocol.md.
//////////////////////////////////////////////////////////////////////////////

#define RA_CRC_INTERVAL      300 /* host: CRC cadence (RetroArch's own is 600) */
#define RA_CRC_SAMPLE        60  /* client: own CRCs kept at these frames */
#define RA_CRC_RING          32
#define RA_CATCHUP_MARGIN    4   /* client: frames beyond the delay before catching up */
#define RA_CATCHUP_TICKS     30
/* Host: the input latency asked of a RetroArch client, and how often it may
 * be told to STALL. See ra_tick: together they keep the client running on our
 * real input instead of predicting it. */
#define RA_CLIENT_LATENCY    3
#define RA_STALL_EVERY       30
#define RA_HELD_EVENTS       8

/* ra_mode: session protocol=retroarch (declared above) */
static int ra_started;
/* ra_special_state: answering GET_SAVESTATE_CONTEXT as RetroArch's netplay does */
static char ra_nick[RAPROTO_NICK_LEN];
static char ra_options_dir[256];
static uint16_t ra_port;
static int ra_timeline;          /* a shared frame timeline exists */
static int ra_link_ready;        /* host: the current client has had its SYNC */
static uint32_t ra_next_send;    /* next frame of our input the stream has not carried */
static int ra_send_started;
/* Us as a player: devices (RetroArch ports, bitmask) and the first frame. */
static int ra_playing;
static uint32_t ra_devices;
static uint32_t ra_player_from;
/* The peer as a player. */
static int ra_peer_playing;
static uint32_t ra_peer_from;
static uint32_t ra_peer_until = UINT32_MAX; /* a client that left: frames from here are 0 */
static unsigned ra_local_port = 1, ra_remote_port = 0;
static int ra_peer_paused;
static uint32_t ra_stall_ticks;
static int ra_need_sync;         /* host: a client is waiting for SYNC */
static int ra_state_pending;     /* host: send an authoritative state at the next input frame */
/* ra_reset_pending: host, a state after a core reset */
static int ra_request_outstanding; /* client: REQUEST_SAVESTATE sent, no state yet */
static uint32_t ra_last_stall_frame;
static unsigned ra_behind_ticks;
static int ra_catching_up;
static unsigned ra_crc_checks, ra_crc_mismatches, ra_states_loaded, ra_states_sent;
static struct { uint32_t frame, crc; int valid; } ra_own_crc[RA_CRC_RING], ra_peer_crc[RA_CRC_RING];
static RaProtoEvent ra_held[RA_HELD_EVENTS];
static int ra_held_count;
static char ra_notice[96];

static void ra_read_session(const char* path) {
	ra_port = RAPROTO_DEFAULT_PORT;
	snprintf(ra_nick, sizeof(ra_nick), "Netplay");
	FILE* f = path ? fopen(path, "r") : NULL;
	if (!f) return;
	char line[256];
	while (fgets(line, sizeof(line), f)) {
		char* end = strpbrk(line, "\r\n");
		if (end) *end = '\0';
		if (!strcmp(line, "protocol=retroarch")) ra_mode = 1;
		else if (!strncmp(line, "ra_port=", 8)) {
			int p = atoi(line + 8);
			if (p > 0 && p < 65536) ra_port = (uint16_t)p;
		} else if (!strncmp(line, "nick=", 5) && line[5]) {
			snprintf(ra_nick, sizeof(ra_nick), "%.31s", line + 5);
		} else if (!strncmp(line, "ra_options=", 11) && line[11]) {
			snprintf(ra_options_dir, sizeof(ra_options_dir), "%.255s", line + 11);
		}
	}
	fclose(f);
}

/* Lockstep needs both sides to run the core with the same options, and a
 * RetroArch peer runs with its own <library_name>.opt. Some options are part
 * of the serialized state as well as the emulation: fceumm's sound quality and
 * volume change the state's CRC, and at "High" its unserialize also keeps
 * filter state from before the load, so the result depends on history. With
 * NextUI's FC.pak defaults (High, 10) against spruce's (Low, 7), River City
 * Ransom asked for a savestate at every check (2026-11-04); replayed offline
 * with the host's options and history, the host's CRCs reproduce exactly.
 * Every key in the peer's file is forced, as RetroArch would read it; session
 * option. lines already loaded keep precedence. */
static void ra_apply_peer_options(void) {
	if (!ra_options_dir[0]) return;
	struct retro_system_info info;
	memset(&info, 0, sizeof(info));
	core.get_system_info(&info);
	if (!info.library_name) return;
	char path[512];
	snprintf(path, sizeof(path), "%s/%s.opt", ra_options_dir, info.library_name);
	FILE* f = fopen(path, "r");
	if (!f) {
		shim_log("no RetroArch options for %s at %s: the core runs with this device's\n",
		         info.library_name, path);
		return;
	}
	char line[256];
	int applied = 0;
	while (fgets(line, sizeof(line), f)) {
		char key[64], value[64];
		if (sscanf(line, " %63[^ =] = \"%63[^\"]\"", key, value) != 2) continue;
		int have = 0;
		for (int i = 0; i < option_override_count; i++)
			if (!strcmp(option_override[i].key, key)) { have = 1; break; }
		if (have) continue;
		if (option_override_count >= MAX_OPTION_OVERRIDES) {
			shim_log("WARNING: no room for RetroArch option %s - session may desync\n", key);
			break;
		}
		snprintf(option_override[option_override_count].key, sizeof(option_override[0].key), "%s", key);
		snprintf(option_override[option_override_count].value, sizeof(option_override[0].value), "%s", value);
		option_override_count++;
		applied++;
	}
	fclose(f);
	if (applied) option_update_pending = 1;
	shim_log("running %s with the RetroArch peer's %d options from %s\n",
	         info.library_name, applied, path);
}

static size_t ra_state_size(void) {
	ra_special_state = 1;
	size_t n = core.serialize_size();
	ra_special_state = 0;
	return n;
}

static void* ra_capture(size_t* len) {
	size_t n = ra_state_size();
	if (!n) return NULL;
	void* buf = calloc(1, n);
	if (!buf) return NULL;
	ra_special_state = 1;
	bool ok = core.serialize(buf, n);
	ra_special_state = 0;
	if (!ok) { free(buf); return NULL; }
	scrub_core_state(buf, n);
	*len = n;
	return buf;
}

static bool ra_load(const void* data, size_t len) {
	size_t ours = ra_state_size();
	if (len != ours)
		shim_log("RetroArch state is %zu bytes, this core serializes %zu: the builds differ\n",
		         len, ours);
	ra_special_state = 1;
	bool ok = core_unserialize_aligned(&core, data, len);
	ra_special_state = 0;
	return ok;
}

/* netplay_delta_frame_crc: zlib's CRC-32 over the core's own bytes. */
static uint32_t ra_state_crc(const void* data, size_t len) {
	return (uint32_t)crc32(0L, (const Bytef*)data, (uInt)len);
}

static void ra_note_own_crc(uint32_t frame, uint32_t crc) {
	unsigned i = frame / RA_CRC_SAMPLE % RA_CRC_RING;
	ra_own_crc[i].frame = frame;
	ra_own_crc[i].crc = crc;
	ra_own_crc[i].valid = 1;
}

static void ra_compare_crc(uint32_t frame, uint32_t theirs, uint32_t ours) {
	ra_crc_checks++;
	if (theirs == ours) {
		if (ra_crc_checks <= 3) shim_log("RetroArch CRC agrees at frame %u (%08x)\n", frame, ours);
		return;
	}
	ra_crc_mismatches++;
	shim_log("RetroArch CRC mismatch at frame %u: host %08x, ours %08x\n", frame, theirs, ours);
	if (!ra_request_outstanding && RaProto_requestState()) {
		ra_request_outstanding = 1;
		shim_log("requested the host's savestate\n");
	}
}

static void ra_lowest_device(uint32_t devices, unsigned* port) {
	for (unsigned i = 0; i < RAPROTO_MAX_DEVICES; i++)
		if (devices & (1u << i)) { *port = i; return; }
}

static bool ra_stream_open(void) {
	return NetLink_getRole() == NETLINK_ROLE_HOST ? ra_link_ready : RaProto_isConnected();
}

/* Our sampled input for every frame up to netplay_frame + delay that has not
 * been decided yet, sent when a stream is open. A gap (the first frames after
 * MODE, or after a state) takes the current sample: it is the input the
 * player is most likely holding. */
static void ra_send_inputs(void) {
	if (!ra_playing) return;
	if (ra_state_pending || ra_need_sync || ra_reset_pending)
		return; /* host: draining toward a state */
	uint32_t target = netplay_frame + (uint32_t)input_delay;
	if (!ra_send_started) {
		ra_next_send = ra_player_from > netplay_frame ? ra_player_from : netplay_frame;
		ra_send_started = 1;
	}
	if (ra_next_send > target) return;
	uint32_t local = fe_input_state
		? (uint16_t)fe_input_state(0, RETRO_DEVICE_JOYPAD, 0, RETRO_DEVICE_ID_JOYPAD_MASK)
		: 0;
	bool open = ra_stream_open();
	for (; ra_next_send <= target; ra_next_send++) {
		local_inputs[ra_next_send % 256] = local;
		if (open) RaProto_sendInput(ra_next_send, ra_devices, local);
	}
}

/* Host: SYNC, LOAD_SAVESTATE and MODE all name the client's next expected
 * host input frame (RetroArch NAKs anything else), which is ra_next_send. A
 * state for that frame exists only once netplay_frame reaches it, so new
 * input stops while the frames already decided are run. */
static bool ra_host_at_stream_point(void) {
	return !ra_send_started || netplay_frame == ra_next_send;
}

static bool ra_host_send_state(void) {
	if (ra_reset_pending) {
		core.reset();
		ra_reset_pending = 0;
		shim_log("host reset at frame %u\n", netplay_frame);
	}
	size_t len = 0;
	void* state = ra_capture(&len);
	if (!state) {
		recovery_fail("Core cannot save state: RetroArch netplay needs it.");
		return false;
	}
	bool ok = RaProto_sendState(netplay_frame, state, len);
	/* Both sides hold unserialize(S): state-sync.md invariant 2. RetroArch's
	 * own host skips this; it costs one load per state sent. */
	if (ok && !ra_load(state, len)) shim_log("WARNING: host could not reload its own state\n");
	free(state);
	ra_states_sent++;
	return ok;
}

static void ra_host_sync(void) {
	uint32_t device_clients[RAPROTO_MAX_DEVICES] = { 1u }; /* device 0: us, client 0 */
	size_t sram_len = core.get_memory_size(RETRO_MEMORY_SAVE_RAM);
	void* sram = sram_len ? core.get_memory_data(RETRO_MEMORY_SAVE_RAM) : NULL;
	if (!sram) sram_len = 0;
	if (!ra_send_started) {
		ra_send_started = 1;
		ra_next_send = netplay_frame;
		timeline_start_frame = netplay_frame;
	}
	RaProto_sendSync(ra_next_send, device_clients, sram, sram_len);
	ra_need_sync = 0;
	ra_link_ready = 1;
	ra_timeline = 1;
	ra_playing = 1;
	ra_devices = 1u;
	ra_local_port = 0;
	ra_remote_port = 1;
	ra_peer_playing = 0;
	ra_host_send_state();
	shim_log("synced RetroArch client '%s' at frame %u\n", RaProto_peerNick(), netplay_frame);
}

/* Applied at the frame it names; held until then. */
static void ra_apply_timed(const RaProtoEvent* ev) {
	if (ev->type == RAPROTO_EV_STATE) {
		if (!ra_load(ev->data, ev->len)) {
			recovery_fail("Could not load the RetroArch host's state.");
			return;
		}
		if (ra_timeline && ev->frame < netplay_frame)
			shim_log("host state for frame %u arrived at %u; rewound\n", ev->frame, netplay_frame);
		netplay_frame = ev->frame;
		if (!ra_timeline) timeline_start_frame = ev->frame;
		ra_timeline = 1;
		ra_request_outstanding = 0;
		ra_states_loaded++;
		/* RetroArch's host ignores our input for frames before a state it
		 * sent (netplay_load_savestate / netplay_force_future). */
		if (ra_send_started && ra_next_send < ev->frame) ra_next_send = ev->frame;
		shim_log("loaded the host's state for frame %u (%zu bytes)\n", ev->frame, ev->len);
	} else if (ev->type == RAPROTO_EV_RESET) {
		core.reset();
		shim_log("host reset at frame %u\n", ev->frame);
	}
}

static void ra_hold(const RaProtoEvent* ev) {
	if (ra_held_count < RA_HELD_EVENTS) {
		ra_held[ra_held_count++] = *ev;
		return;
	}
	RaProtoEvent copy = *ev;
	RaProto_freeEvent(&copy);
	shim_log("WARNING: too many future-dated RetroArch events; one dropped\n");
}

static void ra_release_held(void) {
	int kept = 0;
	for (int i = 0; i < ra_held_count; i++) {
		if (ra_held[i].frame <= netplay_frame || !ra_timeline) {
			ra_apply_timed(&ra_held[i]);
			RaProto_freeEvent(&ra_held[i]);
		} else {
			ra_held[kept++] = ra_held[i];
		}
	}
	ra_held_count = kept;
}

static void ra_handle_event(RaProtoEvent* ev) {
	bool host = NetLink_getRole() == NETLINK_ROLE_HOST;
	switch (ev->type) {
	case RAPROTO_EV_CLIENT_READY:
		ra_need_sync = 1;
		snprintf(ra_notice, sizeof(ra_notice), "%s joined from RetroArch", ev->text);
		show_runtime_notice(ra_notice);
		break;
	case RAPROTO_EV_SYNC: {
		/* netplay_handshake_pre_sync: adopt the host's port devices and its
		 * SRAM. The state that follows sets everything else. */
		for (unsigned i = 0; i < RAPROTO_MAX_DEVICES; i++)
			core.set_controller_port_device(i, RaProto_configDevice(i));
		size_t local = core.get_memory_size(RETRO_MEMORY_SAVE_RAM);
		void* sram = local ? core.get_memory_data(RETRO_MEMORY_SAVE_RAM) : NULL;
		if (sram && ev->len == local) memcpy(sram, ev->data, local);
		else if (ev->len) shim_log("host SRAM is %zu bytes, ours %zu: not loaded\n", ev->len, local);
		ra_peer_playing = 1;
		ra_peer_from = ev->frame;
		ra_remote_port = 0;
		ra_lowest_device(ev->b, &ra_remote_port);
		break;
	}
	case RAPROTO_EV_MODE: {
		uint32_t mode = ev->a;
		if (mode & RAPROTO_MODE_YOU) {
			if (mode & RAPROTO_MODE_PLAYING) {
				ra_playing = 1;
				ra_devices = ev->b;
				ra_player_from = ev->frame;
				ra_send_started = 0;
				ra_lowest_device(ev->b, &ra_local_port);
				shim_log("playing as RetroArch port %u from frame %u\n", ra_local_port + 1, ev->frame);
				if (ra_local_port > 1)
					shim_log("WARNING: only ports 1 and 2 reach the core through the shim\n");
			} else {
				ra_playing = 0;
				shim_log("now spectating\n");
			}
		} else if ((mode & 0xFFFF) == 0) {
			ra_peer_playing = (mode & RAPROTO_MODE_PLAYING) != 0; /* the host itself */
		}
		break;
	}
	case RAPROTO_EV_MODE_REFUSED:
		shim_log("host refused us a player slot (reason %u)\n", ev->a);
		recovery_fail("RetroArch host has no free player slot.");
		break;
	case RAPROTO_EV_PLAY:
		if (!host || ra_peer_playing || !ra_link_ready) break;
		/* netplay_handle_play_spectate: the second device, from the client's
		 * next expected host input. */
		ra_peer_playing = 1;
		ra_peer_from = ra_next_send;
		ra_peer_until = UINT32_MAX;
		RaProto_expectRemoteFrom(ra_peer_from);
		RaProto_sendMode(ra_peer_from, RAPROTO_MODE_YOU | RAPROTO_MODE_PLAYING | 1u, 1u << 1, ev->text);
		shim_log("RetroArch client plays port 2 from frame %u\n", ra_peer_from);
		break;
	case RAPROTO_EV_SPECTATE:
		if (!host || !ra_peer_playing) break;
		ra_peer_until = RaProto_remoteHorizon();
		ra_peer_playing = 0;
		RaProto_sendMode(ra_peer_until, RAPROTO_MODE_YOU | 1u, 0, ev->text);
		break;
	case RAPROTO_EV_STATE:
	case RAPROTO_EV_RESET:
		if (!ra_timeline ? ev->type == RAPROTO_EV_RESET : ev->frame > netplay_frame) {
			ra_hold(ev);
			return; /* ownership moved to the hold list */
		}
		ra_apply_timed(ev);
		break;
	case RAPROTO_EV_CRC:
		if (host) break;
		if (!ra_timeline || ev->frame >= netplay_frame) {
			unsigned j = ev->frame % RA_CRC_RING;
			ra_peer_crc[j].frame = ev->frame;
			ra_peer_crc[j].crc = ev->a;
			ra_peer_crc[j].valid = 1;
		} else {
			unsigned i = ev->frame / RA_CRC_SAMPLE % RA_CRC_RING;
			if (ra_own_crc[i].valid && ra_own_crc[i].frame == ev->frame)
				ra_compare_crc(ev->frame, ev->a, ra_own_crc[i].crc);
		}
		break;
	case RAPROTO_EV_REQUEST_STATE:
		if (host && ra_link_ready) {
			ra_state_pending = 1;
			shim_log("RetroArch client asked for a savestate\n");
		}
		break;
	case RAPROTO_EV_PAUSE:
		ra_peer_paused = 1;
		break;
	case RAPROTO_EV_RESUME:
		ra_peer_paused = 0;
		break;
	case RAPROTO_EV_STALL:
		ra_stall_ticks = ev->a > 60 ? 60 : ev->a; /* NETPLAY_MAX_REQ_STALL_TIME */
		break;
	case RAPROTO_EV_DISCONNECT:
		ra_peer_paused = 0;
		if (host && ra_timeline) {
			if (ra_peer_playing) ra_peer_until = ev->frame;
			ra_peer_playing = 0;
			ra_link_ready = 0;
			ra_need_sync = 0;
			snprintf(ra_notice, sizeof(ra_notice), "RetroArch player left");
			show_runtime_notice(ra_notice);
			shim_log("RetroArch client left (%s); playing on alone\n", ev->text);
		} else if (host) {
			ra_link_ready = 0;
			ra_need_sync = 0;
			if (!strncmp(ev->text, "Cannot", 6)) recovery_fail(ev->text);
		} else {
			recovery_fail(ev->text[0] && strncmp(ev->text, "peer", 4)
			              ? ev->text : "RetroArch host disconnected.");
		}
		break;
	default:
		break;
	}
	RaProto_freeEvent(ev);
}

static void ra_start(void) {
	if (ra_started) return;
	struct retro_system_info info;
	memset(&info, 0, sizeof(info));
	core.get_system_info(&info);
	RaProtoConfig cfg;
	memset(&cfg, 0, sizeof(cfg));
	cfg.role = NetLink_getRole() == NETLINK_ROLE_HOST ? RAPROTO_ROLE_HOST : RAPROTO_ROLE_CLIENT;
	if (cfg.role == RAPROTO_ROLE_CLIENT) {
		const char* session = getenv(SHIM_ENV_SESSION);
		FILE* f = session ? fopen(session, "r") : NULL;
		char line[256];
		while (f && fgets(line, sizeof(line), f)) {
			char* end = strpbrk(line, "\r\n");
			if (end) *end = '\0';
			if (!strncmp(line, "peer=", 5)) snprintf(cfg.peer, sizeof(cfg.peer), "%.63s", line + 5);
		}
		if (f) fclose(f);
	}
	cfg.port = ra_port;
	snprintf(cfg.nick, sizeof(cfg.nick), "%s", ra_nick);
	snprintf(cfg.core_name, sizeof(cfg.core_name), "%s", info.library_name ? info.library_name : "");
	snprintf(cfg.core_version, sizeof(cfg.core_version), "%s",
	         info.library_version ? info.library_version : "");
	cfg.content_crc = ra_content_crc;
	cfg.allow_pausing = true;
	cfg.latency_min = cfg.latency_max = RA_CLIENT_LATENCY;
	const char* maxp = getenv("NETPLAY_RA_MAX_PROTOCOL");
	if (maxp) cfg.max_protocol = (uint32_t)atoi(maxp);
	if (!RaProto_start(&cfg)) recovery_fail("Could not start RetroArch netplay.");
	else ra_started = 1;
}

/* A finished client worker cannot reconnect itself. Discard all state from
 * its handshake before starting another one, including future-dated events. */
static void ra_retry_session(void) {
	RaProto_stop();
	for (int i = 0; i < ra_held_count; i++) RaProto_freeEvent(&ra_held[i]);
	ra_held_count = 0;
	ra_started = ra_timeline = ra_link_ready = 0;
	ra_send_started = ra_playing = ra_peer_playing = 0;
	ra_peer_paused = ra_need_sync = ra_state_pending = ra_request_outstanding = 0;
	ra_reset_pending = 0;
	ra_stall_ticks = ra_behind_ticks = ra_catching_up = 0;
	ra_next_send = ra_player_from = ra_peer_from = ra_last_stall_frame = 0;
	ra_devices = 0;
	ra_peer_until = UINT32_MAX;
	ra_local_port = 1; ra_remote_port = 0;
	memset(ra_own_crc, 0, sizeof(ra_own_crc));
	memset(ra_peer_crc, 0, sizeof(ra_peer_crc));
	memset(local_inputs, 0, sizeof(local_inputs));
	recovery_failed = 0;
	recovery_error[0] = '\0';
	input_stall_since.tv_sec = input_stall_since.tv_usec = 0;
	ra_start();
	shim_log("user chose to retry the RetroArch connection\n");
}

static void ra_report(void) {
	if (stat_frames < PACING_INTERVAL) return;
	shim_log("ra: frame %u, %u run, %u stalled (max %u), waits %u, peer horizon %u, "
	         "sent to %u, crc %u bad of %u, states %u loaded %u sent, ping %dms%s\n",
	         netplay_frame, stat_frames, stat_stalls, stat_stall_max, stat_waits,
	         RaProto_remoteHorizon(),
	         ra_next_send, ra_crc_mismatches, ra_crc_checks, ra_states_loaded, ra_states_sent,
	         RaProto_pingMs(), ra_catching_up ? ", catching up" : "");
	stat_frames = stat_stalls = stat_stall_max = stat_waits = stat_pauses = 0;
}

/* One emulated frame if every input for it is here. present=false runs it
 * with video and audio withheld (catch-up). Returns true if the core ran. */
static bool ra_step(bool present) {
	bool host = NetLink_getRole() == NETLINK_ROLE_HOST;
	ra_release_held();
	if (recovery_failed) return false;

	if (host && ra_reset_pending && !ra_link_ready) {
		core.reset(); /* nobody to tell */
		ra_reset_pending = 0;
	}
	if (host && (ra_need_sync || ra_state_pending || ra_reset_pending) &&
	    ra_host_at_stream_point()) {
		if (ra_need_sync) ra_host_sync();
		else {
			ra_state_pending = 0;
			ra_host_send_state();
		}
	}
	ra_send_inputs();

	uint32_t f = netplay_frame;
	uint32_t mine = (ra_playing && f >= ra_player_from) ? local_inputs[f % 256] : 0;
	uint32_t theirs = 0;
	bool need_peer = host ? (f >= ra_peer_from && (ra_peer_playing || f < ra_peer_until))
	                      : true; /* the host's INPUT or NOINPUT, every frame */
	if (host && !ra_peer_playing && ra_peer_until == UINT32_MAX) need_peer = false;
	if (need_peer && !RaProto_getRemoteInput(f, &theirs)) return false;

	/* CRCs over the state before the frame runs (netplay_handle_frame_hash). */
	unsigned pj = f % RA_CRC_RING;
	bool peer_crc_here = !host && ra_peer_crc[pj].valid && ra_peer_crc[pj].frame == f;
	if ((host && ra_link_ready && ra_peer_playing && f % RA_CRC_INTERVAL == 0 &&
	     f != timeline_start_frame) ||
	    (!host && (f % RA_CRC_SAMPLE == 0 || peer_crc_here))) {
		size_t len = 0;
		void* state = ra_capture(&len);
		if (state) {
			uint32_t crc = ra_state_crc(state, len);
			free(state);
			if (host) RaProto_sendCrc(f, crc);
			else {
				if (f % RA_CRC_SAMPLE == 0) ra_note_own_crc(f, crc);
				if (peer_crc_here) {
					ra_compare_crc(f, ra_peer_crc[pj].crc, crc);
					ra_peer_crc[pj].valid = 0;
				}
			}
		}
	}

	frame_buttons[0] = frame_buttons[1] = 0;
	frame_analog[0] = frame_analog[1] = 0;
	if (ra_local_port < 2) frame_buttons[ra_local_port] = mine;
	if (ra_remote_port < 2) frame_buttons[ra_remote_port] = theirs;
	netplay_synced = 1;

	ra_suppress_av = !present;
	NetLink_setCoreRunning(true);
	core.run();
	NetLink_setCoreRunning(false);
	ra_suppress_av = 0;
	netplay_frame++;
	stat_frames++;
	session_frames++;
	return true;
}

static void ra_tick(void) {
	bool host = NetLink_getRole() == NETLINK_ROLE_HOST;
	if (!ra_started && !recovery_failed) ra_start();
	if (ra_started) RaProto_markFrame();

	RaProtoEvent ev;
	while (ra_started && RaProto_pollEvent(&ev)) ra_handle_event(&ev);

	if (recovery_failed) {
		if (fe_input_poll) fe_input_poll();
		failure_input_tick();
		char failure_message[224];
		failure_overlay_message(failure_message, sizeof(failure_message));
		present_paused_frame(stall_run++, failure_message);
		present_paused_audio();
		return;
	}

	/* The first client: nothing has run, so frame 0 is the stream point. */
	if (host && ra_need_sync && !ra_timeline) ra_host_sync();
	if (!ra_timeline) {
		if (fe_input_poll) fe_input_poll();
		static unsigned waiting;
		present_paused_frame(waiting++, host ? "Waiting for a RetroArch player..."
		                                     : "Joining RetroArch host...");
		present_paused_audio();
		return;
	}

	if (ra_peer_paused || ra_stall_ticks) {
		if (ra_stall_ticks) ra_stall_ticks--;
		if (fe_input_poll) fe_input_poll();
		present_paused_frame(stall_run++, ra_peer_paused ? "Other player paused..." : NULL);
		present_paused_audio();
		return;
	}

	/* Host: keep the client from predicting our input.
	 *
	 * A RetroArch client that runs a frame before our input for it arrives
	 * predicts, and when the prediction is wrong it loads its own state from
	 * a few frames back and replays. For a core whose load is not exact
	 * (fceumm's mappers, picodrive) every such load moves the client away
	 * from a host that never loads, and the next CRC disagrees: on 2026-11-04
	 * River City Ransom asked for a savestate at every check, while Supafaust,
	 * whose load is exact, asked once. RetroArch's own catch-up holds the
	 * client's input frame (horizon - 1) at most 3 behind ours, so on its own
	 * it runs right at the edge of our input.
	 *
	 * Two things move it back. The client is asked for RA_CLIENT_LATENCY
	 * frames of input latency (SETTING_INPUT_LATENCY_FRAMES), which puts its
	 * emulated frame that far behind its input frame, inside our input. And a
	 * client whose emulated frame (horizon - 1 - latency) still reaches the
	 * frame before our next unsent one is told to STALL the difference. */
	if (host && ra_peer_playing && ra_link_ready) {
		uint32_t horizon = RaProto_remoteHorizon();
		uint32_t limit = ra_next_send + RA_CLIENT_LATENCY - 1;
		if (horizon > limit && netplay_frame >= ra_last_stall_frame + RA_STALL_EVERY) {
			RaProto_sendStall(horizon - limit);
			ra_last_stall_frame = netplay_frame;
		}
	}

	if (fe_input_poll) fe_input_poll();
	if (!ra_step(true)) {
		if (recovery_failed) return;
		if (!input_stall_since.tv_sec) gettimeofday(&input_stall_since, NULL);
		if (elapsed_ms(&input_stall_since) > peer_wait_timeout_ms()) {
			recovery_fail("Other player stopped sending input.");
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

	/* Client: a host far ahead of us is caught up with one extra, unshown frame
	 * per tick, as RetroArch itself catches up by running unthrottled. */
	if (!host) {
		uint32_t horizon = RaProto_remoteHorizon();
		uint32_t ahead = horizon > netplay_frame ? horizon - netplay_frame : 0;
		if (ahead > (uint32_t)input_delay + RA_CATCHUP_MARGIN) {
			if (++ra_behind_ticks >= RA_CATCHUP_TICKS) ra_catching_up = 1;
		} else {
			ra_behind_ticks = 0;
			if (ahead <= (uint32_t)input_delay + 1) ra_catching_up = 0;
		}
		if (ra_catching_up) ra_step(false);
	}
	ra_report();
}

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

/* A save every frame has to be small beside the frame: PlayStation's 4.4 MB
 * takes 4.4 ms on a Brick, and is not offered. */
#define RB_SAVE_LIMIT_US 2500
#define RB_STATE_LIMIT   (2u * 1024u * 1024u)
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
static unsigned rb_poor_reports;
static int      rb_probed;
static uint32_t rb_stat_rollbacks, rb_stat_replayed, rb_stat_deepest, rb_stat_predicted;
static uint32_t rb_stat_holds, rb_stat_tick_max;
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
static bool rb_core_save(void* p, size_t n) {
	return rb_dual ? core.dual_serialize(p, n) : core.serialize(p, n);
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
	if (!state || state > RB_STATE_LIMIT || (!rb_dual && !persistent_memory_sizes(&sram, &rtc))) return false;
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
	if (!rb_core_save(slot, rb_state_size)) return false;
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
	else if (!rb_alloc()) why = "the state is too large to save every frame";
	if (!why) {
		uint64_t best = UINT64_MAX;
		for (int i = 0; i < 3; i++) {
			uint64_t t = rb_now_us();
			if (!rb_core_save(rb_slot[0], rb_state_size)) { why = "the core could not save"; break; }
			t = rb_now_us() - t;
			if (t < best) best = t;
		}
		if (!why && best > RB_SAVE_LIMIT_US) why = "a save takes too long on this device";
		if (!why) {
			rb_canon = rb_canon_forced >= 0 ? rb_canon_forced : rb_core_wants_canon();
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
 * one frame's time. */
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
	long left = interval * budget_pct / 100 - frame_cost - (long)rb_us_load;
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

/* The peer's real input for `from` differs from what that frame ran on. */
static bool rb_replay(uint32_t from) {
	uint32_t depth = RB_NOW - from;
	if (!rb_load(from)) return false;
	for (uint32_t r = from; r != RB_NOW; r++) {
		if (r != from) {
			if (!rb_save(r)) return false;
			if (rb_canon && !rb_load(r)) return false;
		}
		uint32_t theirs;
		if (!rb_remote_input(r, &theirs)) theirs = rb_predicted_valid ? rb_predicted : 0;
		rb_run(r, theirs, true);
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
	long frames = (rb_sync_sum - rb_sync_peer_sum) / (2 * RB_SYNC_WINDOW);
	if (frames < 1) return false;
	rb_hold_frames = (unsigned)(frames > RB_HOLD_MAX ? RB_HOLD_MAX : frames) - 1;
	return true;
}

static void rb_report(void) {
	unsigned total = stat_frames + stat_stalls;
	int window = rb_window();
	shim_log("rollback: %u rollbacks, %u frames replayed (deepest %u), %u predicted, "
	         "%u held, window %d, run %u replay %u save %u load %u us, worst tick %u us, "
	         "budget %d%%, %u late\n",
	         rb_stat_rollbacks, rb_stat_replayed, rb_stat_deepest, rb_stat_predicted,
	         rb_stat_holds, window, rb_us_run, rb_us_replay, rb_us_save, rb_us_load,
	         rb_stat_tick_max, rb_stretching() ? rb_stretch_pct : rb_budget_pct, rb_stat_late);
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
		if (fe_input_poll) fe_input_poll();
		present_paused_frame(stall_run, NULL);
		present_paused_audio();
		stat_stalls++;
		return true;
	}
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

	if (!rb_save(RB_NOW) || (rb_canon && !rb_load(RB_NOW))) {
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

void retro_run(void) {
	if (!core.handle) return;

	/* From the frame loop, so it lands after minarch has applied its own CPU
	 * Speed option, and re-asserted occasionally so a menu round trip cannot
	 * quietly hand the device back to the conservative governor mid-session. */
	if (session_active) {
		static unsigned cpu_pin_countdown;
		if (!cpu_pin_countdown--) {
			cpu_pin_performance();
			cpu_pin_countdown = PACING_INTERVAL;
		}
	}

	if (session_active && !solo_mode) pace_session_frames();

	/* Late only: a guest normally has them before it loads the game. */
	if (session_active && !ra_mode && !solo_mode && (netplay_mode || dual_link_mode || armgba_session)) {
		if (guest_options_service() > 0 && netplay_mode && !dual_link_mode)
			options_resync_pending = 1;
	}
	if (armgba_mismatch[0] || engine_refusal[0]) {
		/* Nothing this session can do: the two consoles were set up for
		 * different link modes when the games opened, or the agreed core
		 * cannot link this game. */
		if (fe_input_poll) fe_input_poll();
		static unsigned mismatch_frames;
		present_paused_frame(mismatch_frames++, armgba_mismatch[0] ? armgba_mismatch : engine_refusal);
		present_paused_audio();
		return;
	}

	// Netpacket state and inbound packets are settled before the core runs, so
	// a frame sees everything that arrived since the last one.
	if (session_active && ra_mode && !solo_mode) {
		ra_tick();
		return;
	}
	pump_netpacket();
	if (session_active && dual_link_mode) {
		dual_link_tick();
		return;
	}

	if (session_active && netplay_mode && !solo_mode) {
		NetLink_markFrame();
		if (NetLink_allPeersConnected()) {
			peer_missing_since.tv_sec = peer_missing_since.tv_usec = 0;
		} else {
			if (!peer_missing_since.tv_sec) gettimeofday(&peer_missing_since, NULL);
			if (!recovery_failed && elapsed_ms(&peer_missing_since) > peer_wait_timeout_ms())
				recovery_fail("Peer unavailable.");
		}
		netplay_handshake();

		if (prime_pending) {
			/* One core frame per frontend frame, so a hardware-rendered core
			 * still presents exactly once per retro_run. */
			prime_pending = 0;
			core_priming = 1;
			if (prime_frames) shim_log("priming frame %u starting\n", prime_frames + 1);
			core.run();
			core_priming = 0;
			if (!prime_frames++)
				shim_log("core cannot save a state before it runs; running it before the first sync\n");
			else
				shim_log("priming frame %u done\n", prime_frames);
			return;
		}

		if (netplay_recovery_tick()) {
			if (fe_input_poll) fe_input_poll();
			if (recovery_failed) failure_input_tick();
			static unsigned recovery_wait;
			char failure_message[224];
			if (recovery_failed) failure_overlay_message(failure_message, sizeof(failure_message));
			const char* invited = NetLink_isConnected() ? NULL : invite_wait_message();
			present_paused_frame(recovery_wait++, recovery_failed ? failure_message
			                     : invited ? invited : recovery_status_message());
			present_paused_audio();
			return;
		}

		// The peer is in its menu. Without this the missing input below would
		// time out as "Peer stopped sending input" after 30 seconds.
		if (peer_pause_tick(netplay_frame)) return;

		if (!netplay_synced) {
			// Nothing to show yet and nothing to run; keep the frontend alive.
			if (fe_input_poll) fe_input_poll();
			static unsigned waiting;
			present_paused_frame(waiting++, "Starting session...");
			present_paused_audio();
			return;
		}

		if (rb_active) {
			rb_frame();
			return;
		}

		if (delay_switch_tick(netplay_frame)) {
			if (fe_input_poll) fe_input_poll();
			present_paused_frame(stall_run, NULL);
			present_paused_audio();
			stat_stalls++;
			return;
		}

		// Sample and send each frame's input exactly once. A stall returns
		// without advancing netplay_frame, so re-sampling here would overwrite
		// an input the peer may already have committed to - the two sides would
		// then run the same frame from different inputs.
		uint32_t target = netplay_frame + (uint32_t)input_delay;
		if (!input_scheduled || target > last_scheduled) {
			uint32_t local = fe_input_state
				? (uint16_t)fe_input_state(0, RETRO_DEVICE_JOYPAD, 0, RETRO_DEVICE_ID_JOYPAD_MASK)
				: 0;
			if (armgba_together)
				local &= ~((1u << RETRO_DEVICE_ID_JOYPAD_L2) | (1u << RETRO_DEVICE_ID_JOYPAD_R2));
			local_inputs[target % 256] = local;
			local_analog[target % 256] = sample_local_analog();
			NetLink_sendInputAnalog(target, local, local_analog[target % 256]);
			last_scheduled = target;
			input_scheduled = 1;
			rb_note_lockstep_lateness(netplay_frame);
		}

		// Our own input for the current frame was decided INPUT_DELAY frames
		// ago; the first few frames are primed neutral.
		// Frames a delay rise left unscheduled play neutral on both sides.
		bool gap = netplay_frame >= dual_gap_lo && netplay_frame <= dual_gap_hi;
		bool primed = gap || netplay_frame - timeline_start_frame < (uint32_t)input_delay;
		uint32_t mine = primed ? 0 : local_inputs[netplay_frame % 256];
		uint32_t mine_analog = primed ? 0 : local_analog[netplay_frame % 256];

		uint32_t remote_buttons[NETLINK_MAX_PLAYERS] = { 0 };
		uint32_t remote_analog[NETLINK_MAX_PLAYERS] = { 0 };
		unsigned missing_mask = 0;
		if (!gap && netplay_frame - timeline_start_frame >= (uint32_t)input_delay &&
		    !NetLink_getAllFrameInputs(netplay_frame, remote_buttons, remote_analog, &missing_mask)) {
			// Peer input for this frame has not arrived. Stall rather than run
			// ahead: advancing without it would desync immediately.
			if (fe_input_poll) fe_input_poll();
			if (!input_stall_since.tv_sec) {
				gettimeofday(&input_stall_since, NULL);
				input_requested_frame = netplay_frame - 1;
			}
			// If every redundant copy was lost, ask for one retransmit
			// instead of waiting the frame out to the 30 s failure. On a LAN
			// at once. Over the internet only once the input is ~4 frames
			// late: most first-frame requests on cellular were for inputs
			// still in flight, delayed by jitter rather than lost
			// (2026-11-17: 100-200 a session, almost all answered in vain).
			if (input_requested_frame != netplay_frame &&
			    elapsed_ms(&input_stall_since) >= (NetLink_isInternet() ? INPUT_REQUEST_LATE_MS : 0)) {
				NetLink_requestInputMask(netplay_frame, missing_mask);
				input_requested_frame = netplay_frame;
			}
			if (elapsed_ms(&input_stall_since) > peer_wait_timeout_ms()) {
				recovery_fail(NetLink_allPeersConnected()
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

			// Always present something - see present_paused_frame. Only say
			// anything once the wait is long enough to be worth explaining: a
			// held frame reads as a hitch, while a message that appears and
			// vanishes every few frames reads as a fault.
			present_paused_frame(stall_run, (explain || !have_last_frame())
			                         ? "Waiting for other player..." : NULL);
			present_paused_audio();
			return;
		}
		input_stall_since.tv_sec = input_stall_since.tv_usec = 0;
		if (!gap && netplay_frame - timeline_start_frame >= (uint32_t)input_delay)
			rb_note_lockstep_ran(netplay_frame, stall_run);
		stall_run = 0;

		unsigned me = NetLink_localClientId();
		for (unsigned p = 0; p < active_players && p < NETLINK_MAX_PLAYERS; p++) {
			frame_buttons[p] = (p == me) ? mine : remote_buttons[p];
			frame_analog[p]  = analog_on ? ((p == me) ? mine_analog : remote_analog[p]) : 0;
		}

		trace_frame();
		if (netplay_checkDivergence()) {
			if (fe_input_poll) fe_input_poll();
			present_paused_frame(0, "Desync detected - resynchronizing...");
			present_paused_audio();
			return;
		}
		netplay_frame++;
		stat_frames++;
		session_frames++;
		netplay_reportPacing();
		if (options_resync_pending) request_options_resync();
		test_resync_tick();
	}
	else if (session_active && !netplay_mode) {
		NetLink_markFrame();
		link_frames++;
		link_report_pacing();

		if (recovery_failed) {
			if (fe_input_poll) fe_input_poll();
			failure_input_tick();
			char failure_message[224];
			failure_overlay_message(failure_message, sizeof(failure_message));
			present_paused_frame(link_frames, failure_message);
			present_paused_audio();
			return;
		}

		// Peer's frontend is blocked - a menu, a sleep. Running ahead would only
		// fill a queue it is not draining, so skip the frame. This is a legal
		// dupe frame; the frontend loop keeps polling input and stays responsive.
		if (NetLink_isPeerPaused()) link_paused_frames++;
		if (peer_pause_tick(link_frames)) return;
	}

	// TODO(netplay): gate frame advance on the peer for input-lockstep netplay.
	// Returning without running the core is a legal frame skip; link play does
	// not need it - the cores keep their own timing.
	//
	// Bracketed so a core that blocks in here waiting on its peer is not
	// mistaken for a frontend that has gone away.
	struct timeval link_run_started, link_run_finished;
	gettimeofday(&link_run_started, NULL);
	NetLink_setCoreRunning(true);
	core.run();
	NetLink_setCoreRunning(false);
	gettimeofday(&link_run_finished, NULL);
	uint32_t link_run_us = timeval_delta_us(&link_run_started, &link_run_finished);
	if (NetLink_isConnected() &&
	    link_run_us > (uint32_t)link_starve_timeout_ms() * 1000u) {
		shim_log("link starved: one core call blocked %ums while the peer was connected\n",
		         link_run_us / 1000u);
		/* armGBA's exact link timing waits inside a frame for the other
		 * console the way a real cable does; a long block is the cable
		 * working, and freezing this side in a recovery dialog would
		 * guarantee the very failure it reports. Its own transfer
		 * timeout lets the game show a linking error when the peer is
		 * really gone, so only log ours. */
		if (!core_is_armgba())
			recovery_fail("Other player's game stopped sending link data.");
	}
}

size_t retro_serialize_size(void) {
	if (!core.handle) return 0;
	/* Save states are deliberately unavailable for every armed session. Stock
	 * minarch still draws its Save and Load rows, so returning zero here and
	 * failing the calls below is what makes them fail closed. Protocol
	 * synchronization calls core.serialize_* directly and is unaffected;
	 * battery-backed SRAM remains normal. */
	if (session_active) return 0;
	return core.serialize_size();
}

bool retro_serialize(void* data, size_t size) {
	if (!core.handle) return false;
	if (session_active) return false;
	return core.serialize(data, size);
}

bool retro_unserialize(const void* data, size_t size) {
	if (!core.handle) return false;
	if (session_active) {
		shim_log("frontend save-state load blocked during session\n");
		return false;
	}

	return core.unserialize(data, size);
}

void retro_cheat_reset(void) {
	if (!core.handle) return;
	core.cheat_reset();
}

void retro_cheat_set(unsigned index, bool enabled, const char* code) {
	if (!core.handle) return;
	core.cheat_set(index, enabled, code);
}

static bool hash_content_path(Sha256* hash, const char* path, unsigned depth) {
	if (depth > 4) return false;
	FILE* f = fopen(path, "rb");
	if (!f) return false;
	uint8_t buf[32768];
	size_t n;
	while ((n = fread(buf, 1, sizeof(buf), f)) != 0) sha256_update(hash, buf, n);
	bool ok = !ferror(f);
	fclose(f);
	if (!ok) return false;

	const char* ext = strrchr(path, '.');
	bool cue = ext && !strcasecmp(ext, ".cue");
	bool m3u = ext && (!strcasecmp(ext, ".m3u") || !strcasecmp(ext, ".m3u8"));
	if (!cue && !m3u) return true;
	f = fopen(path, "r");
	if (!f) return false;
	char dir[1024], line[2048];
	snprintf(dir, sizeof(dir), "%s", path);
	char* slash = strrchr(dir, '/');
	if (slash) *slash = '\0'; else snprintf(dir, sizeof(dir), ".");
	while (ok && fgets(line, sizeof(line), f)) {
		char* ref = line;
		char* end = strpbrk(ref, "\r\n"); if (end) *end = '\0';
		if (cue) {
			while (*ref == ' ' || *ref == '\t') ref++;
			if (strncasecmp(ref, "FILE", 4) || (ref[4] != ' ' && ref[4] != '\t')) continue;
			ref += 4; while (*ref == ' ' || *ref == '\t') ref++;
			if (*ref == '"') { ref++; end = strchr(ref, '"'); }
			else { end = strpbrk(ref, " \t"); }
			if (end) *end = '\0';
		} else {
			while (*ref == ' ' || *ref == '\t') ref++;
			if (!*ref || *ref == '#') continue;
			end = ref + strlen(ref);
			while (end > ref && (end[-1] == ' ' || end[-1] == '\t')) *--end = '\0';
		}
		if (!*ref) continue;
		char child[2048];
		if (ref[0] == '/') snprintf(child, sizeof(child), "%s", ref);
		else snprintf(child, sizeof(child), "%s/%s", dir, ref);
		static const uint8_t separator[] = { 0, 'R', 'E', 'F', 0 };
		sha256_update(hash, separator, sizeof(separator));
		ok = hash_content_path(hash, child, depth + 1);
	}
	fclose(f);
	return ok;
}

static bool hash_game_content(const struct retro_game_info* game, uint8_t out[32]) {
	Sha256 hash;
	sha256_init(&hash);
	if (game && game->data && game->size) {
		sha256_update(&hash, game->data, game->size);
	} else if (game && game->path) {
		if (!hash_content_path(&hash, game->path, 0)) return false;
	} else return false;
	sha256_final(&hash, out);
	return true;
}

/* A line of the session file, "key=value". */
static bool session_value(const char* key, char* out, size_t cap) {
	const char* path = getenv(SHIM_ENV_SESSION);
	FILE* f = path && *path ? fopen(path, "r") : NULL;
	if (!f) return false;
	char line[512];
	size_t kl = strlen(key);
	bool found = false;
	while (!found && fgets(line, sizeof(line), f)) {
		if (strncmp(line, key, kl) || line[kl] != '=') continue;
		char* v = line + kl + 1;
		v[strcspn(v, "\r\n")] = '\0';
		snprintf(out, cap, "%s", v);
		found = true;
	}
	fclose(f);
	return found;
}

/* The two devices settled on gpSP's link for GBA (app/engines.c: neither had
 * a better engine in common), but gpSP links only the games it knows
 * (gpsp_games.h). Any other game would play solo while both players wait, so
 * say why instead - and, when the host saw that mGBA would do, where to
 * install it. */
static void gpsp_engine_gate(const struct retro_game_info* game) {
	char engine[32];
	if (!session_value("engine.GBA", engine, sizeof(engine)) || strcmp(engine, "gpsp-link")) return;
	struct retro_system_info info;
	memset(&info, 0, sizeof(info));
	core.get_system_info(&info);
	if (!info.library_name || !contains_ci(info.library_name, "gpsp")) return;

	unsigned char header[0xB0];
	size_t got = 0;
	if (game && game->data && game->size >= sizeof(header)) {
		memcpy(header, game->data, sizeof(header));
		got = sizeof(header);
	} else if (game && game->path) {
		const char* ext = strrchr(game->path, '.');
		if (ext && !strcasecmp(ext, ".zip")) {
			shim_log("gpSP link: game is still zipped; not checking it\n");
			return;
		}
		FILE* f = fopen(game->path, "rb");
		if (f) { got = fread(header, 1, sizeof(header), f); fclose(f); }
	}
	if (got < sizeof(header)) {
		shim_log("gpSP link: could not read the cartridge header; not checking it\n");
		return;
	}
	if (gpsp_links_game(header, got)) {
		shim_log("gpSP link: %.4s is one gpSP links\n", (const char*)header + 0xAC);
		return;
	}
	char hint[48] = "", role[16] = "";
	session_value("engine_hint.GBA", hint, sizeof(hint));
	session_value("role", role, sizeof(role));
	const char* where = NULL;
	if (!strncmp(hint, "install-mgba:", 13)) {
		const char* who = hint + 13;
		bool we_host = !strcmp(role, "host");
		where = !strcmp(who, "both") ? "both devices"
		      : (!strcmp(who, "host") == we_host) ? "this device" : "the other device";
	}
	if (where)
		snprintf(engine_refusal, sizeof(engine_refusal),
		         "gpSP cannot link this game. Install mGBA on %s (Netplay > Cores) to play it together.",
		         where);
	else
		snprintf(engine_refusal, sizeof(engine_refusal),
		         "gpSP cannot link this game, and these devices have no other GBA core in common.");
	shim_log("gpSP link: %.4s is not a game gpSP links - %s\n", (const char*)header + 0xAC, engine_refusal);
}

/* A Game Boy (Color) cartridge: the Nintendo logo at 0x104 of its header
 * (a GBA ROM has its own at 0x04), or failing the bytes, the file's name. */
static bool content_is_game_boy(const struct retro_game_info* game) {
	static const uint8_t logo[4] = { 0xCE, 0xED, 0x66, 0x66 };
	if (!game) return false;
	if (game->data && game->size >= 0x150)
		return !memcmp((const uint8_t*)game->data + 0x104, logo, sizeof(logo));
	if (!game->path) return false;
	const char* dot = strrchr(game->path, '.');
	return dot && (!strcasecmp(dot, ".gb") || !strcasecmp(dot, ".gbc"));
}

bool retro_load_game(const struct retro_game_info* game) {
	ensure_loaded();
	content_game_boy = content_is_game_boy(game);
	if (session_active && !ra_mode) gpsp_engine_gate(game);
	/* RetroArch's content_get_crc(): the CRC-32 of the content's bytes - the
	 * file, or the archive member, which minarch has already extracted. Only
	 * a warning in RetroArch when it differs, so best effort. */
	if (session_active && ra_mode && game) {
		if (game->data && game->size) {
			ra_content_crc = (uint32_t)crc32(0L, (const Bytef*)game->data, (uInt)game->size);
		} else if (game->path) {
			void* buf = NULL;
			size_t len = 0;
			if (read_whole_file(game->path, &buf, &len))
				ra_content_crc = (uint32_t)crc32(0L, (const Bytef*)buf, (uInt)len);
			free(buf);
		}
		shim_log("content CRC-32 %08x (RetroArch's content identity)\n", ra_content_crc);
	}
	if (session_active && (netplay_mode || dual_link_mode)) {
		rom_hash_ready = hash_game_content(game, rom_sha256);
		if (!rom_hash_ready) {
			if (dual_link_mode) {
				dual_failed = 1;
				snprintf(dual_error, sizeof(dual_error), "Cannot hash ROM for instanced link.");
			} else recovery_fail("Cannot hash ROM content. Shared-screen launch refused.");
		} else {
			shim_log("ROM SHA-256: %02x%02x%02x%02x...%02x%02x%02x%02x\n",
			         rom_sha256[0], rom_sha256[1], rom_sha256[2], rom_sha256[3],
			         rom_sha256[28], rom_sha256[29], rom_sha256[30], rom_sha256[31]);
		}
	} else rom_hash_ready = 0;

	/* Remember our own cartridge. If the peer turns out to be running a
	 * different one that this device also owns, the pair is reloaded as two
	 * contents and both halves have to be supplied again - the frontend's
	 * buffer is not ours to keep. Failing to copy it is not fatal here; it
	 * only costs the different-cartridge case, which then demotes to serial. */
	if (dual_link_mode) {
		snprintf(dual_local_rom_path, sizeof(dual_local_rom_path), "%s",
		         game && game->path ? game->path : "");
		free(dual_own_rom);
		dual_own_rom = NULL;
		dual_own_rom_len = 0;
		if (game && game->data && game->size) {
			dual_own_rom = malloc(game->size);
			if (dual_own_rom) {
				memcpy(dual_own_rom, game->data, game->size);
				dual_own_rom_len = game->size;
			}
		} else if (dual_local_rom_path[0]) {
			read_whole_file(dual_local_rom_path, &dual_own_rom, &dual_own_rom_len);
		}
		dual_local_rom_size = (uint32_t)dual_own_rom_len;
		dual_local_rom_crc32 = dual_own_rom_len
			? (uint32_t)crc32(0L, (const Bytef*)dual_own_rom, (uInt)dual_own_rom_len)
			: 0;
		/* What the frontend just loaded: our cartridge in both consoles. */
		dual_content_rom[0] = '\0';
		dual_content_built = 1;
		if (!dual_own_rom_len)
			shim_log("could not retain the local cartridge; linked cartridges "
			         "will fall back to network serial\n");
	}
	/* armGBA too in Separate: its link options apply when the game opens, so
	 * the guest needs the host's before it loads (and checks Link Mode). */
	bool host_decides = session_active && !ra_mode &&
	                    (netplay_mode || dual_link_mode || armgba_session);
	if (host_decides && NetLink_getRole() == NETLINK_ROLE_CLIENT) guest_options_before_load();
	bool loaded = core.load_game(game);
	if (loaded) force_same_controllers();
	if (loaded && host_decides) host_options_publish();
	return loaded;
}

bool retro_load_game_special(unsigned game_type, const struct retro_game_info* info, size_t num_info) {
	ensure_loaded();
	if (!core.load_game_special) return false;
	if (session_active && netplay_mode) {
		recovery_fail("Cannot hash multi-content game. Shared-screen launch refused.");
	}
	return core.load_game_special(game_type, info, num_info);
}

void retro_unload_game(void) {
	if (!core.handle) return;
	/* The whole session in one line, its last partial window included: how
	 * many times the player saw "Waiting for other player". */
	if (session_active && (session_frames || session_stalls))
		shim_log("session totals: %u frames, stalled %u, waits %u, pauses %u\n",
		         session_frames, session_stalls, session_waits, session_pauses);
	core.unload_game();
}

unsigned retro_get_region(void) {
	if (!core.handle) return RETRO_REGION_NTSC;
	return core.get_region();
}

void* retro_get_memory_data(unsigned id) {
	if (!core.handle) return NULL;
	/* Minarch uses these entry points for both its startup read and its
	 * menu/sleep/exit writes. On a shared-screen guest, hide persistent memory
	 * from the frontend in both directions. Protocol code above deliberately
	 * calls core.get_memory_* directly, so the guest core still receives and
	 * uses the host's authoritative in-memory copy. */
	if (session_active && netplay_mode &&
	    NetLink_getRole() == NETLINK_ROLE_CLIENT &&
	    (id == RETRO_MEMORY_SAVE_RAM || id == RETRO_MEMORY_RTC))
		return NULL;
	return core.get_memory_data(id);
}

size_t retro_get_memory_size(unsigned id) {
	if (!core.handle) return 0;
	if (session_active && netplay_mode &&
	    NetLink_getRole() == NETLINK_ROLE_CLIENT &&
	    (id == RETRO_MEMORY_SAVE_RAM || id == RETRO_MEMORY_RTC))
		return 0;
	return core.get_memory_size(id);
}
