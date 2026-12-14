#include "engines.h"

#include <stdio.h>
#include <stdlib.h>
#include <string.h>

/* The table. Within a system, best first; the first row both devices can run
 * wins. Tiers: 1 Miyoo Mini family, 2 A30, 3 64-bit devices.
 *
 * cross_arch comes from measurement (docs/analysis/32-vs-64bit.md): whether
 * the 32-bit and 64-bit builds compute the same game.
 *
 * players, the last column: how many players the engine seats as Netplay sets
 * it up for 3-4 players (FCEUmm's Four Score, Supafaust's and PCSX ReARMed's
 * multitaps, armGBA's and gpSP's player counts). PicoDrive seats four on the
 * Mega Drive for the games that support Sega's Team Player or EA's 4 Way
 * Play (the shim decides per game; other games seat two and the rest
 * watch). The two-console link cores seat two. A session of more devices prefers
 * an engine that seats them all; with none, the best one still runs and the
 * players past its seats only watch. A 64-bit spruce device
 * paired with a 32-bit one drops to its 32-bit RetroArch and cores, so the
 * column only bites where that cannot happen (a 64-bit NextUI device). */
static const NS_Engine ENGINES[] = {
	{ "FC",     "fceumm",          "fceumm",             NULL,       1, true,  ENG_GATE_NONE, 4 },
	{ "FDS",    "fceumm",          "fceumm",             NULL,       1, true,  ENG_GATE_NONE, 4 },
	{ "SFC",    "supafaust",       "mednafen_supafaust", NULL,       1, true,  ENG_GATE_NONE, 4 },
	{ "SFC",    "snes9x",          "snes9x",             NULL,       1, true,  ENG_GATE_NONE, 2 },
	{ "MD",     "picodrive",       "picodrive",          NULL,       1, true,  ENG_GATE_NONE, 4 },
	{ "SEGACD", "picodrive",       "picodrive",          NULL,       1, true,  ENG_GATE_NONE, 4 },
	{ "32X",    "picodrive",       "picodrive",          NULL,       1, true,  ENG_GATE_NONE, 4 },
	/* Master System: PicoDrive, as for every other Sega console. */
	{ "MS",     "picodrive",       "picodrive",          NULL,       1, true,  ENG_GATE_NONE, 2 },
	/* Game Gear is Gearsystem. First Gear-to-Gear: Netplay's Gearsystem
	 * 3.9.25 build, both consoles and the cable in one core, each device
	 * showing its own; its armv7 and AArch64 builds compute the same game and
	 * load each other's states. Then the firmware's own Gearsystem, for a
	 * peer without the link build; picodrive only where neither has one. */
	{ "GG",     "gearsystem-link", "gearsystem",         "link",     1, true,  ENG_GATE_NONE, 2 },
	{ "GG",     "gearsystem",      "gearsystem",         NULL,       1, true,  ENG_GATE_NONE, 2 },
	{ "GG",     "picodrive",       "picodrive",          NULL,       1, true,  ENG_GATE_NONE, 2 },
	{ "GB",     "gambatte-dual",   "gambatte",           "paired",   1, true,  ENG_GATE_NONE, 2 },
	{ "GB",     "gambatte-link",   "gambatte",           "link",     1, true,  ENG_GATE_NONE, 2 },
	/* TGB Dual: Netplay's build, both Game Boys and the cable in one core,
	 * each device showing its own, like Gear-to-Gear. Not yet measured
	 * against Gambatte, so ranked below it: a pin chooses it. Its armv7 and
	 * AArch64 builds are not yet compared, so same word size only. */
	{ "GB",     "tgbdual",         "tgbdual",            "link",     1, false, ENG_GATE_NONE, 2 },
	/* armGBA plays GB and GBC too. Below Gambatte, which every device has,
	 * so the table never reaches it for two players. Past two it seats
	 * everyone (its four-player adapter), so a 3-4 player Game Boy session
	 * runs armGBA where every device has it; two players stay on Gambatte
	 * Dual.
	 *
	 * arqGBA is armGBA under its new name (spruce ships arq_gba_libretro.so
	 * since December 2026): the same core and options, armgba_* renamed
	 * arq_gba_*. It runs exactly as armGBA does (the shim translates the
	 * option names), but as its own engine, beside armGBA's: an arqGBA and
	 * an armGBA build are different cores, which the shim will not pair, so
	 * a session runs arqGBA only where every device has it. A build from
	 * before these rows does not know their names and never picks them. */
	{ "GB",     "armgba-together", "armgba",             "together", 2, true,  ENG_GATE_NONE, 4 },
	{ "GB",     "armgba-separate", "armgba",             "separate", 1, true,  ENG_GATE_NONE, 4 },
	{ "GB",     "arqgba-together", "arq_gba",            "together", 2, true,  ENG_GATE_NONE, 4 },
	{ "GB",     "arqgba-separate", "arq_gba",            "separate", 1, true,  ENG_GATE_NONE, 4 },
	{ "GBC",    "gambatte-dual",   "gambatte",           "paired",   1, true,  ENG_GATE_NONE, 2 },
	{ "GBC",    "gambatte-link",   "gambatte",           "link",     1, true,  ENG_GATE_NONE, 2 },
	{ "GBC",    "tgbdual",         "tgbdual",            "link",     1, false, ENG_GATE_NONE, 2 },
	{ "GBC",    "armgba-together", "armgba",             "together", 2, true,  ENG_GATE_NONE, 4 },
	{ "GBC",    "armgba-separate", "armgba",             "separate", 1, true,  ENG_GATE_NONE, 4 },
	{ "GBC",    "arqgba-together", "arq_gba",            "together", 2, true,  ENG_GATE_NONE, 4 },
	{ "GBC",    "arqgba-separate", "arq_gba",            "separate", 1, true,  ENG_GATE_NONE, 4 },
	/* GBA. armGBA Together where every device has it (spruce always does,
	 * NextUI with its armGBA pak) and every device is 64-bit: three players
	 * want 64-bit devices, and four are untested, so it seats three. The
	 * A30 and the Miyoo Minis are the exceptions (decided 2026-12-10): they
	 * play gpSP Plus. Then our paired mGBA (NextUI's MGBA pak, 64-bit).
	 * Then gpSP Plus (Ninoh-FOX), which Netplay ships for every device:
	 * every player's GBA on each device over its cable link, or the
	 * Wireless Adapter for the games that use one; the A30, the Miyoo Minis
	 * and RedOnion land here, as does any four-player session. Its armv7 and AArch64 builds
	 * played each other on devices (Brick + Mini Flip, Mario Kart Super
	 * Circuit). Last, plain gpSP's link for a peer from before gpSP Plus. */
	{ "GBA",    "armgba-together", "armgba",             "together", 3, true,  ENG_GATE_NONE, 3, 3 },
	{ "GBA",    "arqgba-together", "arq_gba",            "together", 3, true,  ENG_GATE_NONE, 3, 3 },
	{ "GBA",    "mgba-dual",       "mgba",               "paired",   3, true,  ENG_GATE_NONE, 2 },
	{ "GBA",    "gpsp-plus",       "gpsp_plus",          "link",     1, true,  ENG_GATE_NONE, 4 },
	{ "GBA",    "gpsp-link",       "gpsp",               "link",     1, true,  ENG_GATE_GPSP_GAMES, 4 },
	/* Neo Geo Pocket: Netplay's RACE dual link (Ninoh-FOX's, with Netplay's
	 * resync): both consoles on each device, buttons over netpacket. Light
	 * enough for every tier. Its 32-bit and 64-bit builds do not keep step
	 * (a Brick against a Mini Flip, 2026-12-03: out of sync 2 s in, and the
	 * resync then hangs the armv7 side). No fallback: a stock core links
	 * nothing. */
	{ "NGP",    "race-dual",       "race",               "link",     1, false, ENG_GATE_NONE, 2 },
	{ "NGPC",   "race-dual",       "race",               "link",     1, false, ENG_GATE_NONE, 2 },
	/* WonderSwan: Beetle WonderSwan Dual (handheld-link-cores), both consoles
	 * and the cable in one core, played shared screen; two WonderSwans cost
	 * ~6.6 ms a frame on a Brick. Every tier, and across word sizes: a Brick
	 * against a Mini Flip (armv7) held step, 0 desyncs at ~57 fps, the Flip
	 * setting the pace (2026-12-03). */
	{ "WS",     "wswan-dual",      "mednafen_wswan",     "together", 1, true,  ENG_GATE_NONE, 2 },
	{ "WSC",    "wswan-dual",      "mednafen_wswan",     "together", 1, true,  ENG_GATE_NONE, 2 },
	{ "PS",     "pcsx_rearmed",    "pcsx_rearmed",       NULL,       1, false, ENG_GATE_NONE, 4 },
	/* Nintendo 64: ParaLLEl N64, the firmware's own (spruce ships it in its
	 * 64-bit cores), shared screen with the analog sticks synced. In step
	 * on two Bricks (60/60 checks, ~59 fps, 2026-11-30); 64-bit devices
	 * only, and only against the same word size. armN64 1.5 also held
	 * step (Vulkan, ~55-58 fps) but repeats one desync at frame 300 that a
	 * resync fixes; Ludicrous desyncs and mupen64plus_next hangs on load. */
	{ "N64",    "parallel_n64",    "parallel_n64",       NULL,       3, false, ENG_GATE_NONE, 4 },
	/* Gamate: superwhizkid (ryanmsartor), Netplay's own builds on every
	 * firmware. First its paired build (Netplay's patch): both Gamates and the
	 * cable in one core, played shared screen, each device showing its own,
	 * with rollback. Two Gamates cost ~6 ms a frame on a Brick but ~14.6 ms
	 * on a Mini Flip (a headless Flip session ran at half speed), so 64-bit
	 * devices only. Then the link build: its cable over netpacket, one Gamate
	 * per device (~7 ms on the Flip), every tier. Both compute bit-identically
	 * as armv7, AArch64 and x86-64 (3000 frames of World Cup Soccer, state
	 * hashes equal), and a Brick and a Flip stayed in sync in a paired session
	 * with rollback (2026-12-03). */
	{ "GAMATE", "superwhizkid-dual", "superwhizkid_dual", "together", 3, true, ENG_GATE_NONE, 2 },
	{ "GAMATE", "superwhizkid",    "superwhizkid",       "link",     1, true,  ENG_GATE_NONE, 2 },
};
#define ROWS ((int)(sizeof(ENGINES) / sizeof(ENGINES[0])))

/* Engine ids, each once: what a device's caps are indexed by. */
static const char* names[ENG_MAX_ENGINES];
static int name_count = -1;

static void index_names(void) {
	if (name_count >= 0) return;
	name_count = 0;
	for (int r = 0; r < ROWS; r++) {
		int i = 0;
		while (i < name_count && strcmp(names[i], ENGINES[r].name)) i++;
		if (i == name_count && name_count < ENG_MAX_ENGINES) names[name_count++] = ENGINES[r].name;
	}
}

int NS_engineCount(void) { index_names(); return name_count; }

/* Every row of the table, in order (the matrix document lists them). */
int NS_engineRowCount(void) { return ROWS; }
const NS_Engine* NS_engineRow(int r) { return r >= 0 && r < ROWS ? &ENGINES[r] : NULL; }

/* The first row of an engine stands for its core and mode. */
const NS_Engine* NS_engineAt(int i) {
	index_names();
	if (i < 0 || i >= name_count) return NULL;
	for (int r = 0; r < ROWS; r++) if (!strcmp(ENGINES[r].name, names[i])) return &ENGINES[r];
	return NULL;
}

int NS_engineIndex(const char* name) {
	index_names();
	for (int i = 0; name && i < name_count; i++) if (!strcmp(names[i], name)) return i;
	return -1;
}

const char* NS_engineSystem(const char* tag) {
	if (!tag) return NULL;
	static const struct { const char* from; const char* to; } ALIAS[] = {
		{ "SMS", "MS" }, { "THIRTYTWOX", "32X" }, { "SUPA", "SFC" }, { "MGBA", "GBA" },
	};
	for (size_t a = 0; a < sizeof(ALIAS) / sizeof(ALIAS[0]); a++)
		if (!strcmp(tag, ALIAS[a].from)) tag = ALIAS[a].to;
	for (int r = 0; r < ROWS; r++) if (!strcmp(ENGINES[r].system, tag)) return ENGINES[r].system;
	return NULL;
}

int NS_engineSystemCount(void) {
	int n = 0;
	for (int r = 0; r < ROWS; r++) if (!r || strcmp(ENGINES[r].system, ENGINES[r - 1].system)) n++;
	return n;
}

const char* NS_engineSystemAt(int i) {
	for (int r = 0, n = 0; r < ROWS; r++) {
		if (r && !strcmp(ENGINES[r].system, ENGINES[r - 1].system)) continue;
		if (n++ == i) return ENGINES[r].system;
	}
	return NULL;
}

/* Whether the two devices run different word sizes. A 64-bit spruce device
 * facing a 32-bit one runs its 32-bit RetroArch and cores, so that pair is
 * all 32-bit. */
static bool mixed_arch(const NS_EngineCaps* a, const NS_EngineCaps* b) {
	if (a->is32 == b->is32) return false;
	const NS_EngineCaps* wide = a->is32 ? b : a;
	return !wide->has_ra32;
}

int NS_engineResolveN(const char* system, const NS_EngineCaps* const* caps, int count,
                      char* hint, size_t hint_len) {
	if (hint && hint_len) hint[0] = '\0';
	if (!system || !caps || count < 2) return -1;
	int tier = caps[0]->tier;
	bool mixed = false;
	for (int d = 1; d < count; d++) {
		if (caps[d]->tier < tier) tier = caps[d]->tier;
		for (int e = 0; e < d; e++) if (mixed_arch(caps[e], caps[d])) mixed = true;
	}
	bool hinted = false;
	/* First an engine that seats every player, then (more devices than any
	 * common engine seats) the best one regardless. Two devices: one pass. */
	for (int pass = count > 2 ? 0 : 1; pass < 2; pass++)
	for (int r = 0; r < ROWS; r++) {
		const NS_Engine* e = &ENGINES[r];
		if (strcmp(e->system, system)) continue;
		if (e->min_tier > tier || (mixed && !e->cross_arch)) continue;
		if (count > 2 && e->multi_tier > tier) continue;
		if (!pass && e->players < count) continue;
		int i = NS_engineIndex(e->name);
		bool all = true, could = true, host_lacks = false, guest_lacks = false;
		for (int d = 0; d < count; d++) {
			if (caps[d]->have[i]) continue;
			all = false;
			if (!caps[d]->installable[i]) could = false;
			if (d == 0) host_lacks = true; else guest_lacks = true;
		}
		if (all) return i;
		/* Missed only because a device lacks what it could install: say so,
		 * for the first such engine, and keep looking for what runs now. */
		if (!hinted && hint && hint_len && could) {
			snprintf(hint, hint_len, "install-%s:%s", e->core,
			         host_lacks && guest_lacks ? "both" : host_lacks ? "host" : "guest");
			hinted = true;
		}
	}
	return -1;
}

int NS_engineResolve(const char* system, const NS_EngineCaps* host,
                     const NS_EngineCaps* guest, char* hint, size_t hint_len) {
	const NS_EngineCaps* both[2] = { host, guest };
	if (hint && hint_len) hint[0] = '\0';
	if (!host || !guest) return -1;
	return NS_engineResolveN(system, both, 2, hint, hint_len);
}

int NS_enginePinned(const char* system, const char* name,
                    const NS_EngineCaps* host, const NS_EngineCaps* guest) {
	if (!system || !name || !host || !guest) return -1;
	for (int r = 0; r < ROWS; r++) {
		if (strcmp(ENGINES[r].system, system) || strcmp(ENGINES[r].name, name)) continue;
		int i = NS_engineIndex(name);
		return host->have[i] && guest->have[i] ? i : -1;
	}
	return -1;
}

bool NS_engineServes(const char* system, const char* name) {
	for (int r = 0; system && name && r < ROWS; r++)
		if (!strcmp(ENGINES[r].system, system) && !strcmp(ENGINES[r].name, name)) return true;
	return false;
}

void NS_engineCapsEncode(const NS_EngineCaps* caps, char* out, size_t len) {
	if (!len) return;
	size_t n = (size_t)snprintf(out, len, "tier=%d;arch=%s;have=", caps->tier,
	                            caps->is32 ? "32" : caps->has_ra32 ? "64+32" : "64");
	const char* sep = "";
	for (int pass = 0; pass < 2; pass++) {
		if (pass) {
			if (n < len) n += (size_t)snprintf(out + n, len - n, ";install=");
			sep = "";
		}
		for (int i = 0; i < NS_engineCount() && n < len; i++) {
			if (!(pass ? caps->installable[i] : caps->have[i])) continue;
			n += (size_t)snprintf(out + n, len - n, "%s%s", sep, names[i]);
			sep = ",";
		}
	}
	if (n >= len) out[len - 1] = '\0';
}

static void decode_list(const char* p, size_t len, bool* set) {
	while (len) {
		const char* comma = memchr(p, ',', len);
		size_t item = comma ? (size_t)(comma - p) : len;
		char name[48];
		if (item && item < sizeof(name)) {
			memcpy(name, p, item);
			name[item] = '\0';
			int i = NS_engineIndex(name);
			if (i >= 0) set[i] = true;
		}
		if (!comma) break;
		len -= item + 1;
		p = comma + 1;
	}
}

bool NS_engineCapsDecode(const char* text, NS_EngineCaps* caps) {
	memset(caps, 0, sizeof(*caps));
	if (!text) return false;
	bool tier = false;
	for (const char* p = text; *p; ) {
		const char* end = strchr(p, ';');
		size_t len = end ? (size_t)(end - p) : strlen(p);
		if (len > 5 && !strncmp(p, "tier=", 5)) {
			caps->tier = atoi(p + 5);
			tier = caps->tier >= ENG_TIER_MINI && caps->tier <= ENG_TIER_NORMAL;
		} else if (len > 5 && !strncmp(p, "arch=", 5)) {
			caps->is32 = len == 7 && !strncmp(p + 5, "32", 2);
			caps->has_ra32 = len == 10 && !strncmp(p + 5, "64+32", 5);
		} else if (len >= 5 && !strncmp(p, "have=", 5)) {
			decode_list(p + 5, len - 5, caps->have);
		} else if (len >= 8 && !strncmp(p, "install=", 8)) {
			decode_list(p + 8, len - 8, caps->installable);
		}
		p = end ? end + 1 : p + len;
	}
	return tier;
}
