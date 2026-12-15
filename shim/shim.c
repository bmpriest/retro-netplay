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
#include <pthread.h>
#include <signal.h>
#include <stdbool.h>
#include <stdarg.h>
#include <stdio.h>
#include <stdlib.h>
#include <limits.h>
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
static int      dual_switch_state;   /* 3: guest, accepted, waiting for the host's verdict */
static int      dual_switch_leave;   /* this switch also ends paired rollback */
static int      dual_switch_verdict; /* host: guests wait for its GO / CANCEL */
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
/* What GET_SAVESTATE_CONTEXT answers while the shim itself saves; -1 leaves it
 * to the frontend. */
static int shim_state_context = -1;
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
/* From a host already playing with others, who will not handshake again:
 * the delay they run, which a device joining takes as it is (see
 * delay_held). */
#define MODE_DELAY_HELD 0x800u
/* Host: this connection joins a game others play on. They do not handshake
 * again, so the delay stays theirs: no measuring it again, no adopting the
 * newcomer's, and the newcomer is told to take it (MODE_DELAY_HELD). */
static int delay_held;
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
static int pcsx_exact_clock;  /* session: PCSX at psxclock auto-exact (NPF_PCSX_EXACT_CLOCK) */
static int rb_offer;          /* this device can do it for this core */
static int rb_agreed;         /* and so can the peer, the same way */
static int rb_active;         /* the current timeline is running it */
static int rb_demoted;        /* the session left it; lockstep until it is started again */
static int rb_final;          /* ...and it will not be: a mismatch, a failed save, or no re-entry */
static int rb_peer_reenter;   /* the peer offered RB_MODE_REENTER */
static int rb_canon;          /* every frame loads the state it just saved */
static int rb_canon_forced = -1;
static int rb_limits_off;
static int rb_save_all;       /* save before every frame, not only guessed ones (A/B) */     /* test: NETPLAY_ROLLBACK_LIMITS=0 lifts the state size and save time gates */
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

/* Where a session keeps its working files. /tmp on the handhelds; Android has
 * none, so its front end names a private directory instead. */
static const char* np_tmp_dir(void) {
	const char* dir = getenv("NETPLAY_TMPDIR");
	return dir && dir[0] ? dir : "/tmp";
}

/* np_tmp_dir()/name, for the diagnosis switches and their dumps. */
static const char* np_tmp_path(const char* name) {
	static __thread char path[512];
	snprintf(path, sizeof(path), "%s/%s", np_tmp_dir(), name);
	return path;
}
static char checkpoint_path[192];

static void* checkpoint_candidate;
static size_t checkpoint_candidate_len;
static uint32_t checkpoint_candidate_frame;
static uint32_t checkpoint_candidate_hash;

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

/* The shim is one compilation unit: these parts are included in this
 * order (each may use what an earlier one declares). See parts/README. */
/* shim.c, below: a launch reopened on the GBA Link Cable (gba_cart_tick). */
static bool gba_cable_forced(void);
static void gba_cart_tick(void);
#include "parts/session.c"
#include "parts/roster.c"
#include "parts/profiles.c"
#include "parts/agree.c"
#include "parts/core.c"
#include "parts/paired_core.c"
#include "parts/state.c"
#include "parts/lockstep.c"
#include "parts/link.c"
#include "parts/frontend.c"
#include "parts/paired.c"
#include "parts/retroarch.c"
#include "parts/rollback.c"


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
	if (session_active && !solo_mode) gba_cart_tick();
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
			/* A device that only watches plays neutral. */
			bool watching = NetLink_isSpectating();
			uint32_t local = fe_input_state && !watching
				? (uint16_t)fe_input_state(0, RETRO_DEVICE_JOYPAD, 0, RETRO_DEVICE_ID_JOYPAD_MASK)
				: 0;
			if (armgba_together)
				local &= ~((1u << RETRO_DEVICE_ID_JOYPAD_L2) | (1u << RETRO_DEVICE_ID_JOYPAD_R2));
			local_inputs[target % 256] = local;
			local_analog[target % 256] = watching ? 0 : sample_local_analog();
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

		unsigned me = roster_slot();
		for (unsigned p = 0; p < roster.players; p++) {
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
/* A GBA cartridge's first 0xB0 bytes; 0 when they cannot be read (a zipped
 * game, a short file). */
static size_t gba_header(const struct retro_game_info* game, unsigned char header[0xB0]) {
	size_t got = 0;
	if (game && game->data && game->size >= 0xB0) {
		memcpy(header, game->data, 0xB0);
		got = 0xB0;
	} else if (game && game->path) {
		const char* ext = strrchr(game->path, '.');
		if (ext && !strcasecmp(ext, ".zip")) return 0;
		FILE* f = fopen(game->path, "rb");
		if (f) { got = fread(header, 1, 0xB0, f); fclose(f); }
	}
	return got == 0xB0 ? got : 0;
}

/* The session's GBA link (option.gba_link_port, the host's choice in View
 * Cores): "wireless" plays a game that uses the Wireless Adapter over it and
 * every other game over its cable; "cable" the cable throughout. Mapped per
 * game onto the core's own option before the game loads, the same on every
 * device (same game, same rule).
 *
 * gpSP Plus has a real cable for every game (mul_cable: every player's GBA
 * on each device), which links games that speak different protocols over
 * it, such as FireRed with Ruby; its "auto" would put FireRed on the
 * adapter, where Ruby can never answer. So the cable choice is mul_cable
 * there. Stock gpSP has only its per-game cable protocols. Both cores call
 * themselves "gpSP": gpSP Plus is the session's gpsp-plus engine, or a core
 * file of that name (a test override). */
static bool gpsp_plus_core(void) {
	char engine[32];
	if (session_value("engine.GBA", engine, sizeof(engine)) && !strcmp(engine, "gpsp-plus")) return true;
	const char* real = getenv(SHIM_ENV_REAL_CORE);
	return real && strstr(real, "gpsp_plus") != NULL;
}

/* Mixed cartridges on the Wireless Adapter (NPF_GBA_CART). Each device picks
 * its port from its own cartridge as its game opens, and the host's opens
 * first, so Emerald against Ruby put one device on the adapter and the other
 * on its cable, and nothing linked. Once connected, each device tells the
 * others its cartridge and port (gba_cart_tick); a device that opened on the
 * adapter while another player's game cannot use it, or has not, asks the
 * launcher to reopen it once on the Link Cable (NETPLAY_GBA_PORT=cable). */
#define SHIM_ENV_GBA_PORT         "NETPLAY_GBA_PORT"
#define SHIM_ENV_GBA_CABLE_MARKER "NETPLAY_GBA_CABLE_MARKER"
static bool gba_cart_tracked;     /* a GBA link game whose port Netplay chose */
static uint8_t gba_cart_flags;    /* NETLINK_GBA_* for this device */
static bool gba_cable_requested;

static bool gba_cable_forced(void) {
	const char* v = getenv(SHIM_ENV_GBA_PORT);
	return v && !strcmp(v, "cable");
}

static void gba_link_port_for_game(const struct retro_game_info* game) {
	char port[16];
	gba_cart_tracked = false;
	if (!session_value("option.gba_link_port", port, sizeof(port))) return;
	bool wireless = !strcmp(port, "wireless");
	if (wireless && gba_cable_forced()) {
		shim_log("GBA link: another player's game cannot use the Wireless Adapter; Link Cable for this launch\n");
		wireless = false;
	}
	struct retro_system_info info;
	memset(&info, 0, sizeof(info));
	core.get_system_info(&info);
	if (!info.library_name) return;
	bool armgba = core_is_armgba();   /* arqGBA too */
	bool gpsp = contains_ci(info.library_name, "gpsp");
	if (!armgba && !gpsp) return;
	unsigned char header[0xB0];
	if (!gba_header(game, header)) {
		shim_log("GBA link: cannot read the cartridge header; the core's own link settings stand\n");
		return;
	}
	bool adapter = gba_uses_adapter(header, 0xB0);
	const char* key = armgba ? "armgba_link_port" : "gpsp_serial";
	const char* value;
	/* gpSP Plus: a game without the adapter takes the real cable even when
	 * the session chose Wireless, so it speaks the same cable as a partner
	 * that reopened on it (its "auto" would pick the game's own protocol). */
	if (armgba) value = wireless && adapter ? "wireless" : "cable";
	else if (wireless && (adapter || !gpsp_plus_core())) value = "auto";
	else if (gpsp_plus_core()) value = "mul_cable";
	else value = gba_is_pokemon(header, 0xB0) ? "mul_poke" : "auto";
	set_option_override(key, value);
	gba_cart_tracked = true;
	gba_cart_flags = (adapter ? NETLINK_GBA_USES_ADAPTER : 0) |
	                 (wireless && adapter ? NETLINK_GBA_ON_ADAPTER : 0);
	shim_log("GBA link: %s chosen, %.4s %s the Wireless Adapter -> %s=%s\n", wireless ? "Wireless Adapter" : "Link Cable",
	         (const char*)header + 0xAC, adapter ? "uses" : "does not use", key, value);
}

/* After the core has opened the game: the port it really opened on. armGBA's
 * comes from the host on a guest (host-decided), whatever this cartridge
 * chose. */
static void gba_cart_note_loaded(void) {
	if (!gba_cart_tracked) return;
	const char* v = find_option_override("armgba_link_port");
	if (v) {
		if (!strcmp(v, "wireless")) gba_cart_flags |= NETLINK_GBA_ON_ADAPTER;
		else gba_cart_flags &= (uint8_t)~NETLINK_GBA_ON_ADAPTER;
	}
}

static void request_gba_cable_relaunch(const char* why) {
	gba_cable_requested = true;
	const char* marker = getenv(SHIM_ENV_GBA_CABLE_MARKER);
	if (!marker || !marker[0]) {
		shim_log("GBA link: %s, but this launcher cannot reopen the game on the cable\n", why);
		return;
	}
	FILE* f = fopen(marker, "w");
	if (!f) {
		shim_log("GBA link: could not write %s: %s\n", marker, strerror(errno));
		return;
	}
	fprintf(f, "%s\n", why);
	fclose(f);
	shim_log("GBA link: %s; reopening the game on the Link Cable\n", why);
	exit_requested = 1;
	if (fe_environment) fe_environment(RETRO_ENVIRONMENT_SHUTDOWN, NULL);
}

static void gba_cart_tick(void) {
	static uint32_t told_generation;
	static int told;
	if (!gba_cart_tracked || gba_cable_requested || !NetLink_isConnected()) return;
	if (!NetLink_peerFeaturesKnown()) return;
	uint32_t generation = NetLink_connectionGeneration();
	if (!told || generation != told_generation) {
		told = NetLink_sendGbaCart(gba_cart_flags) > 0;
		told_generation = generation;
		if (told)
			shim_log("GBA link: told the others this cartridge %s the Wireless Adapter and opened on %s\n",
			         (gba_cart_flags & NETLINK_GBA_USES_ADAPTER) ? "uses" : "does not use",
			         (gba_cart_flags & NETLINK_GBA_ON_ADAPTER) ? "it" : "the cable");
	}
	/* Only between builds that tell each other; an older peer plays as
	 * before. */
	if (!told || !(gba_cart_flags & NETLINK_GBA_ON_ADAPTER)) return;
	if (!(gba_cart_flags & NETLINK_GBA_USES_ADAPTER)) {
		request_gba_cable_relaunch("this game does not use the Wireless Adapter the host chose");
		return;
	}
	uint8_t peers = 0;
	if (NetLink_peerGbaCarts(&peers) == 0) return;
	if (!(peers & NETLINK_GBA_USES_ADAPTER))
		request_gba_cable_relaunch("another player's game does not use the Wireless Adapter");
	else if (!(peers & NETLINK_GBA_ON_ADAPTER))
		request_gba_cable_relaunch("another player opened on the Link Cable");
}

/* gpSP Plus's dual cable runs the other consoles' games here too, and looks
 * for them next to ours - but a zipped game reaches the core unzipped into a
 * temporary folder, so nothing is next to it. Its patched dual.c also looks
 * in GPSP_DUAL_ROM_DIRS, zips included: the GBA folders first (NextUI's,
 * then spruce's and Onion's), then the whole library, as for mGBA Dual
 * (peer_rom_dirs). A value already set (a test) stands. */
static void gpsp_dual_rom_dirs(void) {
	if (getenv("GPSP_DUAL_ROM_DIRS")) return;
	const char* sd = getenv("SDCARD_PATH");
	if (!sd || !sd[0]) sd = "/mnt/SDCARD";
	char dirs[1600];
	snprintf(dirs, sizeof(dirs), "%s/Roms/Game Boy Advance (GBA):%s/Roms/GBA:%s/Roms", sd, sd, sd);
	setenv("GPSP_DUAL_ROM_DIRS", dirs, 1);
}

/* PicoDrive's four-player adapters, for 3-4 player sessions and only for a
 * game that supports one: either adapter answers only in its own protocol,
 * so a game that never asks for it reads garbage for player 1. Sega's Team
 * Player is declared in the cartridge header's I/O support field (0x190,
 * '4', as Genesis Plus GX reads it); EA's 4 Way Play has no header mark, so
 * EA's multi-tap titles are matched by name. Anything else keeps two pads,
 * and the other players watch. */
static const char* const MD_4WAY_TITLES[] = {
	"FIFA", "MADDEN", "NHL 9", "NHL HOCKEY", "NBA LIVE", "NBA SHOWDOWN", "GENERAL CHAOS",
	"BILL WALSH", "RUGBY WORLD CUP", "MUTANT LEAGUE HOCKEY", "COACH K", "ELITSERIEN",
	"AUSTRALIAN RUGBY", "COLLEGE FOOTBALL USA",
};

static bool md_title_has(const unsigned char* header, const char* word) {
	/* The domestic (0x120) and overseas (0x150) names, 48 bytes each. */
	for (int base = 0x120; base <= 0x150; base += 0x30) {
		char name[49];
		for (int i = 0; i < 48; i++) {
			unsigned char c = header[base + i];
			name[i] = c >= 'a' && c <= 'z' ? (char)(c - 32) : (c < 32 || c > 126) ? ' ' : (char)c;
		}
		name[48] = '\0';
		if (strstr(name, word)) return true;
	}
	return false;
}

static bool md_four_pads;   /* PicoDrive's adapter is on for this game */

static void md_adapter_for_game(const struct retro_game_info* game) {
	if (NetLink_maxPlayers() <= 2) return;
	struct retro_system_info info;
	memset(&info, 0, sizeof(info));
	core.get_system_info(&info);
	if (!info.library_name || !contains_ci(info.library_name, "picodrive")) return;
	unsigned char header[0x1A0];
	size_t got = 0;
	if (game && game->data && game->size >= sizeof(header)) {
		memcpy(header, game->data, sizeof(header));
		got = sizeof(header);
	} else if (game && game->path) {
		FILE* f = fopen(game->path, "rb");
		if (f) { got = fread(header, 1, sizeof(header), f); fclose(f); }
	}
	if (got < sizeof(header) || memcmp(header + 0x100, "SEGA", 4)) {
		shim_log("PicoDrive: no Mega Drive header to read; two pads, the other players watch\n");
		return;
	}
	bool team = memchr(header + 0x190, '4', 16) != NULL;
	bool way4 = false;
	for (size_t i = 0; !team && i < sizeof(MD_4WAY_TITLES) / sizeof(MD_4WAY_TITLES[0]); i++)
		if (md_title_has(header, MD_4WAY_TITLES[i])) way4 = true;
	if (team || way4) {
		set_option_override("picodrive_input1", team ? "team player" : "4way play");
		md_four_pads = true;
		shim_log("PicoDrive: %s for %u players (%s)\n", team ? "Team Player" : "EA 4 Way Play",
		         NetLink_maxPlayers(), team ? "the cartridge declares it" : "an EA multi-tap title");
	} else {
		shim_log("PicoDrive: this game supports no four-player adapter; two pads, the other players watch\n");
	}
}

/* Spectating: how many players this game takes input from in a 3-4 player
 * session - every one where the core has a four-player adapter on (FCEUmm's
 * Four Score, the multitaps, PicoDrive's for a game that supports one) or
 * takes the player count itself (armGBA, gpSP); two otherwise. The others
 * watch: their input is neutral everywhere and no one waits for it. Every
 * device works this out the same way from the same game and core. */
static void session_seats(void) {
	unsigned players = NetLink_maxPlayers();
	if (players <= 2) { NetLink_setSeats(0); return; }
	const CoreProfile* p = core_profile();
	unsigned seats = 2;
	if (p && (p->device_3p || p->multi[0].key || p->players)) seats = players;
	if (md_four_pads) seats = players;
	NetLink_setSeats(seats < players ? seats : 0);
	if (seats < players)
		shim_log("this game takes %u players; players %u-%u watch\n", seats, seats + 1, players);
}

static void gpsp_engine_gate(const struct retro_game_info* game) {
	char engine[32];
	if (!session_value("engine.GBA", engine, sizeof(engine)) || strcmp(engine, "gpsp-link")) return;
	struct retro_system_info info;
	memset(&info, 0, sizeof(info));
	core.get_system_info(&info);
	if (!info.library_name || !contains_ci(info.library_name, "gpsp")) return;

	unsigned char header[0xB0];
	size_t got = gba_header(game, header);
	if (!got) {
		shim_log("gpSP link: could not read the cartridge header (or it is zipped); not checking it\n");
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
	if (session_active && !ra_mode) {
		gba_link_port_for_game(game);
		if (gpsp_plus_core()) gpsp_dual_rom_dirs();
		md_adapter_for_game(game);
		session_seats();
		gpsp_engine_gate(game);
	}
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
	if (loaded) gba_cart_note_loaded();
	if (loaded) note_memory_at_load();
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
