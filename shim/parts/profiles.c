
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

/* The launcher routed Netplay's compatibility build (core-route.sh), the one
 * with exact loads and the exact clock; a stock PCSX of the same revision
 * reports the same name and version. */
static bool pcsx_netplay_build(void) {
	const char* e = getenv("NETPLAY_COMPAT_CORE");
	return e && !strcmp(e, "1");
}

static int core_is_pcsx(void) {
	struct retro_system_info info;
	memset(&info, 0, sizeof(info));
	core.get_system_info(&info);
	return info.library_name && contains_ci(info.library_name, "pcsx");
}

static int core_is_fceumm(void) {
	struct retro_system_info info;
	memset(&info, 0, sizeof(info));
	core.get_system_info(&info);
	return info.library_name && contains_ci(info.library_name, "fceumm");
}

/* arqGBA is armGBA under its new name (spruce ships arq_gba_libretro.so since
 * December 2026): the same core, with its options named arq_gba_* rather
 * than armgba_*. The shim treats it as armGBA throughout, in armGBA's names:
 * the session file, the host-decided options and the overrides all say
 * armgba_*. Keys are translated only where they meet the core
 * (option_key_from_core) or go to the frontend for one of the core's
 * options (option_key_to_core). An arqGBA and an armGBA still never play
 * each other: the core identity hashes the library name. */
static int core_is_arqgba(void) {
	static int known = -1;
	if (known >= 0) return known;
	struct retro_system_info info;
	memset(&info, 0, sizeof(info));
	core.get_system_info(&info);
	if (!info.library_name) return 0;
	known = contains_ci(info.library_name, "arqgba");
	return known;
}

static int core_is_armgba(void) {
	struct retro_system_info info;
	memset(&info, 0, sizeof(info));
	core.get_system_info(&info);
	return (info.library_name && contains_ci(info.library_name, "armgba")) || core_is_arqgba();
}

/* A key the core asked for, in the shim's names. */
static const char* option_key_from_core(const char* key, char* buf, size_t cap) {
	if (!key || strncmp(key, "arq_gba_", 8) || !core_is_arqgba()) return key;
	snprintf(buf, cap, "armgba_%s", key + 8);
	return buf;
}

/* One of the shim's names, as the core and its frontend know it. */
static const char* option_key_to_core(const char* key, char* buf, size_t cap) {
	if (!key || strncmp(key, "armgba_", 7) || !core_is_arqgba()) return key;
	snprintf(buf, cap, "arq_gba_%s", key + 7);
	return buf;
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
		char kb[64];
		struct retro_variable var = { option_key_to_core("armgba_link_mode", kb, sizeof(kb)), NULL };
		if (fe_environment(RETRO_ENVIRONMENT_GET_VARIABLE, &var) && var.value && *var.value) {
			snprintf(mode, sizeof(mode), "%s", var.value);
			return mode;
		}
	}
	return "separate";
}

/* ---------------------------------------------------------------------------
 * Per-core profiles
 *
 * What the shim does differently for particular cores, as data: one row per
 * core, matched on the library_name it reports (the pak stages cores under
 * other file names, so the name is what identifies one).
 *
 *   link     the core carries its own cable over the netpacket interface, so
 *            it takes the link path; every other core gets shared screen,
 *            which needs only serialize/unserialize and works for any core.
 *            A session line mode=link / mode=netplay overrides it; armGBA's
 *            path follows its agreed link mode instead (armgba_link_mode).
 *   view     cores that run every console in one core (Gearsystem's
 *            Gear-to-Gear, armGBA Together, handheld-link-cores' WS/NGP
 *            Dual): on shared screen all devices run all consoles in
 *            lockstep and differ only in which one they show, hear and
 *            play. One value per player slot (host 0, guests 1-3); applied
 *            at load and again once the host has assigned this device its
 *            slot (3-4 players).
 *   forced   options every device of a session runs alike.
 *   multi    options a 3-4 player session needs, on either path (the SNES's
 *            Super Multitap).
 *   players  an option told the player count when there are more than two,
 *            on either path (gpSP Plus's dual cable takes it on the link
 *            path; armGBA Together on shared screen).
 * ------------------------------------------------------------------------- */

typedef struct { const char* key; const char* slot[NETLINK_MAX_PLAYERS]; } ProfileView;
typedef struct { const char* key; const char* value; } ProfileForced;

typedef struct {
	const char*   label;      /* for the log */
	const char*   exact;      /* library_name equals this, or */
	const char*   contains;   /* library_name contains this (any case) */
	int           link;       /* takes the link path */
	unsigned      consoles;   /* consoles in one core, for views */
	ProfileView   view[2];
	ProfileForced forced[3];
	const char*   players;
	ProfileForced multi[2];   /* options for 3-4 players only (a multitap) */
	unsigned      device_3p;  /* 3-4 players: the device for ports 3-4 (0: the
	                           * standard pad), as a four-player adapter wants */
	unsigned      mirror_p2;  /* 3-4 players: a libretro port (1-based) that
	                           * also carries player 2, 0: none */
	const char*   note;       /* appended to the view's log line */
} CoreProfile;

static const CoreProfile CORE_PROFILES[] = {
	/* Game Boy Link over netpacket (our Gambatte, and gambatte-dual). */
	{ .label = "Gambatte", .contains = "gambatte", .link = 1 },
	/* GBA link cable and RFU (gpSP, and Ninoh-FOX gpSP Plus's dual cable,
	 * which runs every player's GBA on each device and takes its player
	 * count from the host's gpsp_cable_players). */
	{ .label = "gpSP", .contains = "gpsp", .link = 1, .players = "gpsp_cable_players" },
	/* Our paired mGBA (its dual ABI). handheld-link-cores' "mGBA Dual" is a
	 * shared-screen core and needs mode=netplay in the session. */
	{ .label = "mGBA Dual", .contains = "mgba dual", .link = 1 },
	/* RACE (Neo Geo Pocket): Ninoh-FOX's dual-link build runs both consoles
	 * on each device and sends only buttons over netpacket, like gpSP Plus.
	 * Whole name only: "race" is inside too many words. A stock RACE has no
	 * netpacket interface and so plays alone on this path. */
	{ .label = "RACE", .exact = "RACE", .link = 1 },
	/* superwhizkid (Gamate): its UART link cable over netpacket, one Gamate
	 * per device; each received bit lands at the sender's clock mapped onto
	 * this device's. */
	{ .label = "superwhizkid", .exact = "superwhizkid", .link = 1 },
	/* Netplay's paired superwhizkid: both Gamates and the cable in one core,
	 * pad 1 on Gamate 1 and pad 2 on Gamate 2; each device shows and hears
	 * its own. */
	{ .label = "superwhizkid Dual", .exact = "superwhizkid Dual", .consoles = 2,
	  .view = { { "superwhizkid_dual_screen", { "1P", "2P" } } },
	  .forced = { { "superwhizkid_dual_link", "on" } } },
	/* FCEUmm (NES): its plain pad on ports 3-4 turns the Four Score on only
	 * for the games in its own list; its "gamepad" subclass turns it on for
	 * any game. Harmless for a two-player game (it reads 8 bits per port). */
	{ .label = "FCEUmm", .contains = "fceumm", .device_3p = (2u << 8) | 1u /* RETRO_DEVICE_SUBCLASS(JOYPAD, 1) */ },
	/* PCSX ReARMed (PS): a multitap in port 1, players 1-4 on its slots.
	 * Games look for it there: Crash Team Racing offered 3P and 4P only
	 * with it in port 1, not port 2 (2026-12-03). A game without multitap
	 * support reads slot A as controller 1 and port 2's own pad as
	 * controller 2 - libretro port 5 with the multitap in - so that port
	 * carries player 2 as well. */
	{ .label = "PCSX ReARMed", .contains = "pcsx",
	  .multi = { { "pcsx_rearmed_multitap", "port 1" } }, .mirror_p2 = 5 },
	/* Supafaust (SNES): players 3-4 come through a Super Multitap in port 2,
	 * which also opens libretro ports 3-5 (read at load). */
	{ .label = "Supafaust", .contains = "supafaust",
	  .multi = { { "supafaust_multitap", "port2" } } },
	/* Gearsystem 3.9.20+: two Game Gears and the cable in one core, pad 1 on
	 * console 1 and pad 2 on console 2. The link switch is the same on all
	 * (the core links only native Game Gear games). Older Gearsystems have
	 * none of these options and never ask. */
	{ .label = "Gearsystem Gear-to-Gear", .contains = "gearsystem", .consoles = 2,
	  .view = { { "gearsystem_link_screen", { "Screen 1", "Screen 2" } },
	            { "gearsystem_link_audio",  { "Screen 1", "Screen 2" } } },
	  .forced = { { "gearsystem_link_enable", "Enabled" }, { "gearsystem_link_switch", "Disabled" } } },
	/* handheld-link-cores (Squirbie): two consoles and the cable in one core,
	 * pad 1 on 1P and pad 2 on 2P. The link is forced on: a device with it
	 * off runs one console, a different game. */
	/* TGB Dual (Game Boy): two Game Boys and the cable in one core, pad 1 on
	 * Game Boy #1 and pad 2 on #2; each device shows and hears its own. The
	 * link switch is read at load, so it is forced before the game loads. */
	{ .label = "TGB Dual", .contains = "tgb dual", .consoles = 2,
	  .view = { { "tgbdual_single_screen_mp", { "player 1 only", "player 2 only" } },
	            { "tgbdual_audio_output",     { "Game Boy #1", "Game Boy #2" } } },
	  .forced = { { "tgbdual_gblink_enable", "enabled" }, { "tgbdual_switch_screens", "normal" } } },
	{ .label = "Beetle WonderSwan Dual", .exact = "Beetle WonderSwan Dual", .consoles = 2,
	  .view = { { "wswan_dual_screen", { "1P", "2P" } } },
	  .forced = { { "wswan_dual_link", "on" } } },
	{ .label = "Beetle NeoPop Dual", .exact = "Beetle NeoPop Dual", .consoles = 2,
	  .view = { { "ngp_dual_screen", { "1P", "2P" } } },
	  .forced = { { "ngp_dual_link", "on" } } },
	/* armGBA Together (the view applies only when the session runs it shared
	 * screen): every console on every device; GET_NETPLAY_CLIENT_INDEX tells
	 * it which is this device's. R2 and L2 change the layout mid-game, so they
	 * never leave this device (armgba_together masks them; GBA and Game Boy
	 * have no such buttons), and the controller-switch combo, which moves
	 * inputs between consoles, is off on all. */
	{ .label = "armGBA Together", .contains = "armgba", .consoles = 4,
	  .view = { { "armgba_link_screens", { "player 1", "player 2", "player 3", "player 4" } } },
	  .forced = { { "armgba_r2_follows", "auto" }, { "armgba_switch_controller", "off" } },
	  .players = "armgba_link_players",
	  .note = " only; L2/R2 layout changes and controller switching are off" },
};

static const CoreProfile* core_profile(void) {
	static const CoreProfile* cached;
	static int looked;
	if (looked) return cached;
	struct retro_system_info info;
	memset(&info, 0, sizeof(info));
	core.get_system_info(&info);
	if (!info.library_name) return NULL;
	looked = 1;
	/* arqGBA takes armGBA's profile, in armGBA's option names. */
	const char* name = core_is_arqgba() ? "armGBA" : info.library_name;
	for (size_t i = 0; i < sizeof(CORE_PROFILES) / sizeof(CORE_PROFILES[0]); i++) {
		const CoreProfile* p = &CORE_PROFILES[i];
		if ((p->exact && !strcmp(name, p->exact)) ||
		    (p->contains && contains_ci(name, p->contains))) {
			cached = p;
			break;
		}
	}
	return cached;
}

static int core_wants_link(void) {
	const CoreProfile* p = core_profile();
	return p && p->link;
}

static int armgba_session;
static int armgba_together;

/* The player count for a core that needs telling, on any path. Two players
 * are told too: the option is the player's own otherwise, and gpSP Plus left
 * at 3 or 4 from an earlier session would wait for a player who never comes.
 * The multitap options are for 3-4 players only. */
static void profile_players(void) {
	const CoreProfile* p = core_profile();
	unsigned players = NetLink_maxPlayers();
	if (!p) return;
	for (size_t i = 0; players > 2 && i < sizeof(p->multi) / sizeof(p->multi[0]) && p->multi[i].key; i++) {
		set_option_override(p->multi[i].key, p->multi[i].value);
		shim_log("%s: %s=%s for %u players\n", p->label, p->multi[i].key, p->multi[i].value, players);
	}
	if (!p->players) return;
	static const char* const counts[NETLINK_MAX_PLAYERS + 1] = { "2", "2", "2", "3", "4" };
	set_option_override(p->players, counts[players <= NETLINK_MAX_PLAYERS ? players : 2]);
	shim_log("%s: %u players\n", p->label, players);
}

/* Shared screen with a core that runs every console: show, hear and play
 * this device's own. Screens are this device's business - nothing here is
 * host-decided - but the forced options are the same on every device. */
static void profile_local_view(void) {
	const CoreProfile* p = core_profile();
	if (!p || !p->view[0].key) return;
	/* armGBA runs Together only when the session agreed it (else Separate). */
	if (contains_ci(p->label, "armgba") && !armgba_together) return;
	unsigned slot = roster_slot();
	if (p->consoles && slot >= p->consoles) {
		shim_log("%s: this core has %u consoles and this device is player %u; showing console 1\n",
		         p->label, p->consoles, slot + 1);
		slot = 0;
	}
	for (size_t i = 0; i < sizeof(p->view) / sizeof(p->view[0]) && p->view[i].key; i++)
		set_option_override(p->view[i].key, p->view[i].slot[slot]);
	for (size_t i = 0; i < sizeof(p->forced) / sizeof(p->forced[0]) && p->forced[i].key; i++)
		set_option_override(p->forced[i].key, p->forced[i].value);
	shim_log("%s: this device shows and plays %s%s\n", p->label, p->view[0].slot[slot],
	         p->note ? p->note : "");
}
