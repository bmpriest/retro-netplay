/*
 * Session setup: discovery, session files, and the pre-arm safety checks.
 *
 * Deliberately separate from the UI so it can be exercised without a screen.
 */

#ifndef NETSETUP_H
#define NETSETUP_H

#include <sys/time.h>
#include <stdbool.h>
#include <stddef.h>
#include <stdint.h>

#define NS_MAX_PEERS 8
#define NS_IP_LEN    24

/* Shared screen (one instance each, inputs synced) versus link cable (the cores
 * carry their own serial/RFU traffic).
 *
 * No longer chosen here: the shim derives it from the core it ends up wrapping
 * (gambatte and gpSP get link cable, everything else gets shared screen), so
 * both sides agree by virtue of running the same ROM. Retained because the
 * discovery announcement still carries the field. */
typedef enum { NS_MODE_NETPLAY, NS_MODE_LINK } NS_Mode;

#define NS_SSID_LEN 24
#define NS_PSK_LEN  24

/* Which wire protocol a session speaks. Linkplay is Netplay.pak's own (the
 * shim's netlink.c); RetroArch is stock RetroArch netplay, protocols 5-7
 * (the shim's raproto.c). See docs/analysis/retroarch-protocol.md. */
typedef enum { NS_PROTO_LINKPLAY = 0, NS_PROTO_RETROARCH = 1 } NS_Protocol;

#define NS_NICK_LEN 32

typedef struct {
	char    ip[NS_IP_LEN];
	char    platform[16];
	NS_Protocol protocol;           /* from a version 2 announcement */
	char    nick[NS_NICK_LEN];      /* "" from an older host */
	NS_Mode mode;
	bool    hotspot;                /* host will move to its own network */
	bool    scanned;                /* found by SSID scan, not by announcement */
	bool    cable;                  /* announcement arrived from the USB peer */
	uint32_t features;              /* NPF_* from a version 3 announcement; 0 from a legacy host */
	struct timeval seen;            /* last announcement (NS_discoverTick expires it) */
	char    ssid[NS_SSID_LEN];
	char    psk[NS_PSK_LEN];
} NS_Peer;

/* --- environment ------------------------------------------------------- */

void NS_init(void);                  /* resolve pak path, platform, sd root */
const char* NS_platform(void);
const char* NS_pakPath(void);
const char* NS_sdPath(void);
const char* NS_statePath(void); /* durable state in .userdata/shared/Netplay */
bool NS_localIP(char* out, int len);
bool NS_wifiSSID(char* out, int len);
/* The cable daemon reports a live point-to-point peer through cable.status. */
bool NS_cablePeer(char* out, int len);

/* --- USB cable link (docs/cable.md) -------------------------------------
 *
 * netplay-cable.elf --role auto bridges IP over a USB cable between two
 * Bricks: whichever finds the other on its top socket becomes the USB host.
 * Both players start it - Host > USB cable and Join > USB cable - and the
 * netplay session then runs over the link like any other network. */
const char* NS_cablePortHint(void); /* which sockets the cable joins, for this device: a sentence */
bool NS_canCable(void);           /* this device can run the cable daemon */
bool NS_cableStart(char* err, int errlen);   /* starts it; true if running */
void NS_cableStop(void);          /* stops it and repairs USB; safe if not running */
bool NS_cableRunning(void);
/* "off", "waiting" (daemon up, no peer yet), "linked" or "failed"; a failure
 * fills detail with the daemon's reason when there is one. */
const char* NS_cableState(char* detail, int len);
/* A cable daemon that died uncleanly leaves the stock USB gadget and charger
 * needing repair. Runs that repair when nothing is running; true if it did. */
bool NS_cableRecover(void);

/* --- assumption checks -------------------------------------------------
 *
 * The shim leans on a few NextUI behaviours that are internal details rather
 * than promises. Three of them fail silently if they ever change - the launcher
 * simply never runs and games launch as stock - and one of those silently moves
 * save states. Checking at arm time turns all of that into a message.
 */

typedef enum {
	NS_CHECK_OK = 0,
	NS_CHECK_WARN,
	NS_CHECK_FAIL,
} NS_CheckResult;

typedef struct {
	NS_CheckResult result;
	char label[48];
	char detail[96];
} NS_Check;

/* Returns the number of checks run; worst result via *worst. */
int NS_runChecks(NS_Check* out, int max, NS_CheckResult* worst);

/* --- session ------------------------------------------------------------ */

typedef enum { NS_ROLE_HOST, NS_ROLE_CLIENT } NS_Role;

/* Write session.conf + shared Netplay/session, and install launch stubs.
 * Writes no mode= line - the shim picks the mode from the core. */
bool NS_arm(NS_Role role, const char* peer_ip, char* err, int errlen);
/* The protocol the next NS_arm writes into the session. Reset to Linkplay by
 * each NS_arm. */
void NS_setArmProtocol(NS_Protocol protocol);
NS_Protocol NS_armProtocol(void);
/* True when a RetroArch netplay host answers at ip:55435. Uses RetroArch's
 * own POKE probe, which a host answers with its header and then closes,
 * without taking a player slot. */
bool NS_probeRetroArch(const char* ip, int timeout_ms);
/* The nickname setting, or the device's model name when it is empty. */
void NS_nickname(char* out, int len);
/* Keeps printable ASCII without '=', trims to NS_NICK_LEN - 1. */
void NS_sanitizeNickname(char* nick);

/* Remove session, force flag and stubs. */
void NS_disarm(void);

/* Wi-Fi power save costs tens of milliseconds on the sparse per-frame traffic
 * netplay generates. Held off for as long as a session is armed; the prior
 * value is recorded and put back by NS_disarm. */
void NS_wifiPowerSaveDisable(void);   /* no-op when the setting is off */
/* H700: the radio's power save only changes when its driver is reloaded. True
 * when turning it off would need that reload (platform and current state). */
bool NS_wifiPowerSaveNeedsReload(void);
/* Reload the driver with power save off (or back on) - several seconds
 * without WiFi. Off lasts until the device reboots. */
bool NS_wifiPowerSaveReload(bool off, char* err, int errlen);
void NS_wifiPowerSaveRestore(void);
/* Switch the radio's power save directly where that works at runtime (not an
 * H700: see NS_wifiPowerSaveReload). For tests that need a known state. */
bool NS_wifiPowerSaveRadio(bool on);

/* Put the platform's own WiFi back. Safe to call at any time. The stranded
 * check runs at startup, NS_wifiRestore is the manual escape hatch for when it
 * does not fire.
 *
 * Three outcomes, not two. This returned a bare "we tried" and the caller read
 * it as "we succeeded", so a device whose restore had just failed - and logged
 * that it failed - was told on screen that it had reconnected. A failure the
 * user is not shown is a failure they cannot act on. */
typedef enum {
	NS_RECOVERY_NONE = 0,   /* nothing was owed */
	NS_RECOVERY_DONE,       /* the client stack is back, with an address */
	NS_RECOVERY_FAILED,     /* attempted; the record is retained for a retry */
} NS_Recovery;

NS_Recovery NS_wifiRecoverIfStranded(void);
void NS_wifiRestore(void);

/* Drop the session, keep the launch stubs. Games launch stock (the shim is a
 * passthrough with no session file) but the next session needs no reinstall. */
void NS_endSession(void);

bool NS_isArmed(void);         /* a session file exists */
bool NS_stubsInstalled(void);  /* launch stubs are in place, session or not */

/* Durable facts used by a newly opened setup app. The session file owns the
 * role/network/host fields; the detached broker contributes liveness and the
 * host's current guest table. */
typedef struct {
	bool    armed;
	NS_Role role;
	char    network[NS_SSID_LEN];
	char    psk[NS_PSK_LEN];
	char    host[NS_IP_LEN];
	bool    broker_running;
	int     guest_count;
	struct {
		char id[32];
		char ip[NS_IP_LEN];
	} guest[4];
	/* The session link (link.status): waiting|connected|lost|left, "" with no
	 * daemon; the other player's nickname; lan|direct|relay; round trip. */
	char    link[12];
	char    peer_nick[32];
	char    link_route[8];
	int     link_rtt_ms;
	/* Every player (link.status players=): p1 the host, then the guests by
	 * seat; `you` is this device's seat (0: no list yet). state is host,
	 * connected, lost or left. Index = seat - 1; an empty nick is a free seat. */
	int     player_count;
	int     you;
	struct {
		char nick[32];
		char state[12];
	} player[4];
} NS_SessionInfo;

bool NS_sessionInfo(NS_SessionInfo* out);

/* Remove an active-session record that belongs to a previous device boot.
 * Empty hosts and temporarily absent peers are valid and are never considered
 * stale. Returns true only when a leftover session was actually removed. */
bool NS_cleanupStaleSession(void);

/* Host-only detached owner of discovery and compatibility negotiation. */
bool NS_brokerStart(char* err, int errlen);
void NS_brokerStop(void);
/* A guest's session agent (netplay-broker.elf --guest): ends the guest's
 * session, and restores its WiFi after an ad hoc one, when the host ends the
 * session. Started once a guest is armed; exits on its own with the session. */
bool NS_guestAgentStart(void);
int  NS_guestAgentRun(void);
/* The session link heard the host end the session (any thread). */
void NS_guestAgentHostEnded(void);
/* Called on the agent's way out after the host ended it, before the slow
 * part (WiFi): the broker's --guest stops the link there. */
extern void (*NS_guestAgentBeforeEnd)(void);

/* Game invitations between the two devices of a session (netsetup.c).
 * Listen opens the port and returns its descriptor (-1 on failure); Tick
 * reads what has arrived and hands each new invitation from the session peer
 * to launcher/invite.sh; Send offers a game to the peer and returns once it
 * is acknowledged or after 4 s. rom is the path under the Roms folder. */
int  NS_inviteListen(void);
void NS_inviteTick(void);
bool NS_inviteSend(const char* system, const char* rom, const char* core);
/* Hand an invitation to launcher/invite.sh; nonce is the session link's
 * ("" for the old datagrams), which invite.sh answers with --invite-result. */
void NS_inviteRun(const char* system, const char* rom, const char* core, const char* nick, const char* nonce);

/* --- settings -----------------------------------------------------------
 *
 * Persisted to .userdata/shared/Netplay/settings as key=value. Read once at startup; written on
 * every change, because a handheld can lose power at any moment and a setting
 * that survives only until a clean exit is worse than no setting at all.
 */

/* Instanced cores run both consoles locally and network only the inputs, so the
 * serial link becomes an in-process call. That is only meaningful for link-cable
 * systems, where each player has their own screen. A shared-screen system is
 * already one instance by definition and instancing it would be pure overhead -
 * hence a fixed, short compatibility list rather than "any core". */
#define NS_INST_CORES 2
extern const char* const NS_INST_CORE[NS_INST_CORES];   /* gambatte, mgba */

typedef enum {
	NS_INST_OFF = 0,     /* never */
	NS_INST_ALL,         /* every compatible core that is installed */
	NS_INST_SELECTED,    /* only the ones ticked below */
} NS_InstMode;

/* Values are what the settings file stores; 1 was the old "on", which showed
 * the icon only while armed, so it keeps meaning that. */
typedef enum {
	NS_ICON_OFF = 0,        /* never */
	NS_ICON_SESSION = 1,    /* only while a session is armed */
	NS_ICON_PERSISTENT = 2, /* always, dimmed when no session is armed */
} NS_IconMode;

typedef struct {
	bool        share_cores;    /* frozen: retained so the setting can return later */
	bool        compatibility_cores; /* fall back to the pak's matched core set */
	bool        force_compatibility; /* testing: choose packaged builds even if installed match */
	bool        hybrid_network; /* UDP input/hash traffic, reliable TCP state and cable data */
	bool        verbose_logs; /* retain a complete immutable log for each game launch */
	bool        session_save_backups; /* keep the last three pre-session saves */
	bool        simple_client;  /* planned: accept an invitation for a matching local game */
	bool        add_gameswitcher; /* expose the Netplay quick app in NextUI recents/switcher */
	bool        disable_powersave; /* radio power save off while a session is armed */
	bool        adhoc_switch;  /* host: leave the station network for a quieter AP channel */
	bool        rollback;      /* experimental, host decides: shared-screen play predicts and replays (shim) */
	bool        dsperate;      /* DSP.pak installed by this pak for DS local wireless */
	bool        drastic;       /* local wireless added to the user's NDS.pak (DraStic) */
	/* spruce: the DS emulator a session runs - "" for spruce's own choice,
	 * else "drastic" or "dsperate" (launcher/spruce/nds-shadow.sh reads it
	 * from the settings file at each launch). */
	char        ds_core[16];
	NS_IconMode status_icon;    /* Varnish.pak overlay icon: dim, half lit hosting, lit connected */
	bool        quick_menu;     /* START in NextUI's menus opens a Varnish-drawn menu */
	/* The quick menu's button combination as evdev key codes ("314,315"), and
	 * how the app names it ("SELECT+START"). Empty means START. */
	char        quick_keys[32];
	char        quick_label[32];
	NS_InstMode instanced;
	bool        inst_core[NS_INST_CORES];
	/* Shown to the other player: RetroArch's NICK, Netplay's announcement.
	 * Empty means the device's model name. Printable ASCII, no '='. */
	char        nickname[NS_NICK_LEN];
	NS_Protocol host_protocol;  /* what Host offers */
	/* Internet play: the rendezvous server (HOST:PORT) that introduces two
	 * devices, and the STUN server each asks for its public address. */
	char        rendezvous[128];
	char        stun[128];
} NS_Settings;

/* Where Host/Join over Internet meet when the rendezvous setting is empty:
 * the Cloudflare Worker in tools/rendezvous/worker. */
#define NS_RENDEZVOUS_DEFAULT "http://netplay.priesthaus.com"

NS_Settings* NS_settings(void);   /* live, mutable; call NS_settingsSave after */
bool NS_varnishInstalled(void);   /* the overlay the status icon is drawn by */
bool NS_varnishBundled(void);     /* Netplay carries a Varnish for this platform */

typedef enum {
	NS_VARNISH_CURRENT,       /* installed, at least the bundled version */
	NS_VARNISH_OUTDATED,      /* installed, older than the bundled one */
	NS_VARNISH_MISSING,       /* not installed; the bundled one can be */
	NS_VARNISH_UNAVAILABLE,   /* not installed, and none bundled for here */
} NS_VarnishState;
NS_VarnishState NS_varnishStatus(void);
/* Installs or updates the bundled Varnish and enables it. It starts drawing
 * after the next reboot, when NextUI loads its hook. */
bool NS_varnishInstall(char* err, int errlen);
void NS_statusIconSync(void);     /* start/stop the icon watcher to match setting + session */
void NS_quickMenuSync(void);      /* start/stop the START quick menu to match the setting */
void NS_settingsLoad(void);
void NS_settingsSave(void);
void NS_linkOptions(char* text, size_t cap);
/* The core Netplay runs for a system on this device (app/engines.c's pick for
 * a session with a device like it); false where the table leaves the system
 * to the firmware. tag is a firmware tag (GB, MGBA, SMS, ...). */
bool NS_engineCore(const char* tag, char* core, int len);
/* Testing: pin a system's engine on this device as host (name NULL clears). */
bool NS_enginePinSet(const char* sys, const char* name);
bool NS_enginePinGet(const char* sys, char* name, size_t cap);
void NS_enginePinsClear(void);
bool NS_setLinkOption(const char* key, const char* value);
/* The armed session's agreed link option (option.<key>), and the host
 * changing one mid-session (false when the session never agreed that key). */
bool NS_sessionLinkOption(const char* key, char* out, size_t cap);
bool NS_setSessionLinkOption(const char* key, const char* value);
/* Broker, every two seconds: keeps a switched host's station down on a
 * firmware that brings it back by itself (spruce). */
void NS_switchGuardTick(void);

/* Is this core present anywhere we would load it from? Used to grey out an
 * instanced-core choice rather than offer something that cannot run. */
bool NS_coreInstalled(const char* core);
bool NS_dsperateLanAvailable(const char* path);

/* Emulator paks this pak ships and installs on request, backing up whatever
 * was there (launcher/pak-manage.sh does the file work). */
typedef enum {
	NS_PAK_MGBA = 0,   /* MGBA.pak, paired with the instanced mGBA core */
	NS_PAK_DSP,        /* DSP.pak (DSperate), Nintendo DS local wireless */
	NS_PAK_NDS,        /* an overlay on the user's NDS.pak (DraStic): radio + launcher */
	NS_PAK_COUNT
} NS_ManagedPak;

typedef struct {
	bool installed;
	bool managed;
	bool missing;
	bool mismatch;
	bool mismatch_ignored;
	/* NS_PAK_NDS only: an NDS.pak to add to exists, and its DraStic is a
	 * build the radio does not support. */
	bool base_installed;
	bool unsupported;
	bool base_bundled;     /* NS_PAK_NDS: Netplay can install NDS.pak itself */
	bool present;          /* a <pak>.pak is on the card, whoever put it there */
	bool has_backup;       /* restoring would put a pre-Netplay copy back */
	/* NS_PAK_DSP: a DSP.pak Netplay did not install, with a DSperate that can
	 * hold a session (v3.5.0+); launcher/nextui/dsp-hook.sh supplies the
	 * session. Not a mismatch. */
	bool upstream;
	char backup_date[32];
} NS_PakStatus;

/* Whether this pak carries a build of it for the running platform. */
bool NS_pakAvailable(NS_ManagedPak pak);
bool NS_pakStatus(NS_ManagedPak pak, NS_PakStatus* out);
bool NS_pakInstall(NS_ManagedPak pak, char* err, int errlen);
bool NS_pakIgnoreMismatch(NS_ManagedPak pak, char* err, int errlen);
bool NS_pakRestore(NS_ManagedPak pak, bool restore_pak, bool saves, bool states, char* err, int errlen);
/* Deletes the pak from the card without putting a backup back. */
bool NS_pakRemove(NS_ManagedPak pak, char* err, int errlen);

/* Whether a system's pak is here and would play over Netplay: its launch.sh
 * picks a core the shim drives. core gets the core it picks ("snes9x2005"),
 * or "" when the pak is absent. */
typedef enum {
	NS_SYS_ABSENT = 0,
	NS_SYS_PRESENT,      /* the pak is here, but not with a core Netplay drives */
	NS_SYS_READY,
} NS_SystemState;
NS_SystemState NS_systemStatus(const char* tag, char* core, int core_len);
/* The paired Gambatte core that dual-instance link play needs is staged. */
bool NS_gambatteDualAvailable(void);
bool NS_ggLinkAvailable(void);
/* NextUI: an emulator pak plays SYSTEM here (always true on spruce/Onion). */
bool NS_systemPakInstalled(const char* system);
/* The radio's power save now: 1 saving, 0 not, -1 unknown. */
int NS_wifiPowerSaveState(bool fresh);
/* absent | present | unavailable | ready: one engine on this device. */
const char* NS_engineLocalState(const char* name);
bool NS_mgbaDualAvailable(void);

/* --- core manifest ------------------------------------------------------
 *
 * What this device could bring to a session. Built at arm time so the peer's
 * installed and packaged builds are known before a game is picked.
 *
 * Identity is the source revision (library_version), not the file CRC: two
 * platforms building the same commit produce different files that may emulate
 * identically, so CRC alone is not a useful compatibility verdict.
 */
#define NS_MAX_MANIFEST 12

typedef struct {
	char     core[32];       /* "fceumm" */
	char     version[32];    /* library_version, e.g. "(SVN) afe65ef" */
	char     path[256];
	uint32_t crc;
	uint32_t size;
	uint16_t machine;        /* ELF e_machine: 40 ARM, 183 AArch64 */
	uint32_t glibc;          /* highest GLIBC_x.y required, major*1000+minor */
	bool     installed;
	char     compat_version[32]; /* pak fallback's source/build identity */
	bool     compat_available;
} NS_CoreInfo;

/* Fills out with every netplay-capable core installed here. Costs one dlopen
 * per core - retro_get_system_info is callable before retro_init, so no ROM is
 * needed. Returns the count. */
int NS_coreManifest(NS_CoreInfo* out, int max);

/* What this device can load, major*1000+minor. */
uint32_t NS_runtimeGlibc(void);

/* --- core compatibility -------------------------------------------------
 *
 * The devices compare installed-core manifests at arm time. Matching installed
 * builds remain first choice. When they differ and both devices have the same
 * pak compatibility build, both session files select that local fallback.
 * No executable code crosses the network.
 */
#define NS_CORE_PORT 55439

/* The USB bridge is a point-to-point TUN link, separate from ad hoc WiFi. */
#define NS_CABLE_HOST_IP   "10.77.0.1"
#define NS_CABLE_CLIENT_IP "10.77.0.2"
#define NS_CABLE_PREFIX    "30"

/* Host broker: accept and serve one exchange if a client is waiting.
 * Non-blocking accept keeps the idle detached process inexpensive. */
bool NS_compatServeStart(void);
void NS_compatServeTick(void);
void NS_compatServeStop(void);
const char* NS_compatLastPeer(void);
/* Host: every guest admitted to the session, first first; how many. */
int NS_compatPeers(char ips[][NS_IP_LEN], int max);

/* Client: compare manifests with the host. Returns the number of compatibility
 * fallbacks selected on both devices, or -1 on failure. */
int NS_compatSync(const char* host_ip, char* err, int errlen);
/* The same two halves on a stream that is already connected - LAN TCP, or
 * the encrypted internet path (internet.c). Neither closes fd. */
void NS_compatServeFd(int fd, const char* peer_label);
int  NS_compatSyncFd(int fd, char* err, int errlen);

/* Internet play. The next NS_arm writes an internet session (transport=enet,
 * this room and passkey, the rendezvous and STUN settings) when these are
 * set; NULL clears them. NS_internetArming reports what is set. */
void NS_setInternet(const char* room, const char* passkey);
bool NS_internetArming(char* room, int room_len, char* passkey, int passkey_len);

/* --- discovery ---------------------------------------------------------- */

/* Host: announce presence so clients can find us. Safe to call repeatedly. */
/* Ad hoc networking.
 *
 * Negotiation happens over whatever network both devices are already on: the
 * host advertises the credentials it *will* use, the client picks it up during
 * discovery, and only then do both move. That avoids typing an SSID on a
 * handheld and avoids the chicken-and-egg of needing the new network to learn
 * about the new network.
 *
 * The host's address on its own network is fixed (NS_HOTSPOT_HOST_IP), so the
 * client knows the peer address before it switches.
 */
#define NS_HOTSPOT_HOST_IP "10.0.0.1"
/* Android hosts too, on networks of their own Netplay did not set up: before
 * Android 13 that is a Wi-Fi Direct group, whose name Android insists starts
 * DIRECT-xy (so DIRECT-NP-XXXX) and whose owner is 192.168.49.1; from 13 a
 * hotspot named netplay-XXXX at an address Android picks at random. Either
 * way the host routes and leases addresses, so a client finds it at its
 * gateway once joined (NS_hotspotHost) and falls back to these. */
#define NS_DIRECT_PREFIX  "DIRECT-NP"
#define NS_DIRECT_HOST_IP "192.168.49.1"

/* Fixed credentials. Measured 1.7/4.3/21.5ms min/avg/max over this link versus
 * 6.5/26-43/118-300ms through an access point - one hop instead of two. That
 * worst case sits far inside the shim's input-delay window, which the
 * two-hop path did not. */
#define NS_ADHOC_PREFIX "netplay"
/* Joined when a host announces a network without naming it. */
#define NS_ADHOC_SSID   NS_ADHOC_PREFIX "-netplay"
#define NS_ADHOC_PSK  "playwithme"

/* Join retry shape. Each attempt is bounded so five failures cannot take
 * minutes with nothing on screen. */
#define NS_JOIN_ATTEMPTS 5
#define NS_JOIN_GAP_S    3
#define NS_JOIN_ASSOC_S  8
/* Seconds to wait for a lease, per request, of which two are made per attempt.
 * Polled rather than delegated to the client's own retry budget: `udhcpc -t 6`
 * multiplies its -T pause straight into wall clock (~18s a call, 36s an
 * attempt) and a client that is not installed at all returns instantly. */
#define NS_JOIN_DHCP_S   6

/* Frames of input lag traded for tolerance of a late peer. Written into both
 * session files from here as a transport-specific floor, alongside
 * input_delay_auto=1: the shim may raise it from the measured round trip, and
 * the two devices then adopt the higher of their proposals. They must end up on
 * the same number - each side substitutes neutral input for its own first
 * input_delay frames, so a mismatch diverges during priming and never recovers.
 *
 * Two values, because the two transports are not remotely comparable and a
 * single constant tuned for one is unusable on the other. Measured RTT:
 *
 *   ad hoc, one hop   1.7 / 4.3 / 21.5 ms   (min/avg/max)
 *   via access point  6.2 / 26-43 / 118-300 ms
 *
 * 3 frames is 50ms, roughly twice the ad hoc worst case. Applying that same 3
 * over the access point gave 33-47fps and 63-74% stalled frames, because a
 * 50ms budget cannot absorb a 300ms spike. Those spikes were mostly radio power
 * save: with it off on both devices (2026-11-04, house WiFi, RG35XXH guest of a
 * Brick, River City Ransom) the round trip was 13 / 115 / 145 ms (p50/p99/max),
 * and 5 frames ran 59.3fps with no "Waiting for other player", against 59.2fps
 * and 1-2 waits at 10. So 5 (83ms) is the floor; the measured round trip still
 * raises it on a worse link, and power save left on needs 10 or more. */
#define NS_INPUT_DELAY_ADHOC 3
#define NS_INPUT_DELAY_WIFI  5
/* A USB cable round trip is 1-2 ms (two Bricks, 2026-11-14): one frame of
 * slack is the floor, and the measured round trip can still raise it. */
#define NS_INPUT_DELAY_CABLE 1

/* Generate throwaway credentials for a session. */
void NS_hotspotCredentials(char* ssid, int ssid_len, char* psk, int psk_len);

/* Host: hand wlan0 from the client stack to hostapd, serve DHCP. */
bool NS_hotspotStart(const char* ssid, const char* psk, char* err, int errlen);

/* Client: associate with the host's network and take a lease. */
bool NS_hotspotJoin(const char* ssid, const char* psk, char* err, int errlen);

/* Put the normal WiFi back. Safe to call when no hotspot is running. */
void NS_hotspotStop(void);

bool NS_hotspotActive(void);

/* Whether this device has an AP-capable interface, so the UI can omit the
 * option rather than offer something that must fail. */
bool NS_canHostAdhoc(void);

/* Stations on our ad hoc network. ip is empty until the client has taken a
 * lease and talked to us - associated is not the same as reachable. */
typedef struct {
	char mac[32];
	char ip[NS_IP_LEN];
} NS_Client;

#define NS_MAX_CLIENTS 4
int NS_hotspotClients(NS_Client* out, int max);

/* Called roughly once a second while NS_hotspotJoin works, so the caller can
 * animate instead of appearing hung. */
typedef void (*NS_ProgressFn)(const char* stage, int attempt, int attempts);
void NS_setProgressCallback(NS_ProgressFn fn);

void NS_announceStart(NS_Mode mode);
void NS_announceHotspot(const char* ssid, const char* psk);

/* True for the network names and passphrases Netplay generates ("netplay-" or
 * an Android host's "DIRECT-NP-" plus letters and digits; an alphanumeric
 * passphrase of 8+ characters). Scan results, announcements and session values
 * that fail are ignored. */
bool NS_validAdhocSsid(const char* ssid);
/* True when a network's name starts like one of Netplay's. */
bool NS_isAdhocName(const char* ssid);
/* The host of the ad hoc network ssid, once joined: the network's gateway,
 * else the fixed address for networks of its kind. */
void NS_hotspotHost(const char* ssid, char* out, int len);
bool NS_validAdhocPsk(const char* psk);
void NS_announceTick(void);
void NS_announceStop(void);

/* Client: listen for announcements. Call repeatedly; accumulates into peers.
 * Returns the number known so far. */
/* Ad hoc networks we could join, found by scanning for our SSID prefix.
 *
 * Complements discovery rather than replacing it. A host that has already moved
 * to its own network cannot be heard by UDP broadcast on the network we are
 * still on - looking for its SSID is the only way to find it. Costs about two
 * seconds, so call it on demand, not per frame. */
int NS_scanAdhoc(NS_Peer* out, int max);

void NS_discoverStart(void);
int  NS_discoverTick(NS_Peer* peers, int max);
void NS_discoverStop(void);

#endif
