/* The compatibility matrix, worked out from app/engines.c for every pair of
 * known device profiles, and checks on the parts of it that matter.
 *
 *   cc -I app -o /tmp/engines-test testing/engines-test.c app/engines.c
 *   (make test runs it)
 *   /tmp/engines-test            checks; non-zero exit on a failure
 *   /tmp/engines-test --matrix   the matrix as Markdown (docs/engine-matrix.md)
 *
 * A profile lists what a device of that kind has out of the box. Add one per
 * new device or firmware; the matrix and these checks then cover it. */
#include "engines.h"
#include "../shim/gpsp_games.h"

#include <stdio.h>
#include <string.h>

typedef struct {
	const char* name;
	int tier;
	const char* arch;       /* 32, 64, 64+32 */
	const char* have;
	const char* install;
} Profile;

#define SPRUCE_CORES "fceumm,supafaust,snes9x,picodrive,gearsystem," \
	"gambatte-dual,gambatte-link,armgba-together,armgba-separate,mgba-dual,gpsp-link,pcsx_rearmed"
#define NEXTUI_CORES "fceumm,snes9x,supafaust,picodrive,gambatte-dual,gambatte-link,gpsp-link,pcsx_rearmed"
/* Netplay ships gpSP Plus and superwhizkid for every platform (cores/override). */
#define SHIPPED ",gpsp-plus,superwhizkid,superwhizkid-dual"

static const Profile PROFILES[] = {
	/* Netplay's own link cores: gearsystem-link, race-dual and wswan-dual for
	 * every word size. */
	{ "spruce 64-bit",          3, "64+32", SPRUCE_CORES SHIPPED ",gearsystem-link,race-dual,wswan-dual,parallel_n64", "" },
	/* spruce since December 2026: armGBA renamed arqGBA (arq_gba_libretro.so),
	 * which Netplay runs as armGBA but never pairs with an armGBA build. */
	{ "spruce 64-bit + arqGBA", 3, "64+32", "fceumm,supafaust,snes9x,picodrive,gearsystem,gambatte-dual,gambatte-link,"
	  "arqgba-together,arqgba-separate,mgba-dual,gpsp-link,pcsx_rearmed" SHIPPED ",gearsystem-link,race-dual,wswan-dual,parallel_n64", "" },
	{ "spruce A30",             2, "32",    SPRUCE_CORES SHIPPED ",gearsystem-link,race-dual,wswan-dual", "" },
	{ "spruce Mini",            1, "32",    SPRUCE_CORES SHIPPED ",gearsystem-link,race-dual,wswan-dual", "" },
	{ "NextUI 64-bit",          3, "64",    NEXTUI_CORES SHIPPED ",gearsystem-link,race-dual,wswan-dual", "mgba-dual" },
	{ "NextUI 64-bit + mGBA",   3, "64",    NEXTUI_CORES SHIPPED ",gearsystem-link,race-dual,wswan-dual,mgba-dual", "" },
	/* NextUI with the armGBA pak (the RG35XXH on the rig). */
	{ "NextUI 64-bit + armGBA", 3, "64",    NEXTUI_CORES SHIPPED ",gearsystem-link,race-dual,wswan-dual,armgba-together,armgba-separate", "mgba-dual" },
	/* RedOnion (Miyoo Mini Flip, cfw/onion): RedOnion's own cores match no
	 * one's, so a session runs Netplay's armv7 compatibility set - which now
	 * carries RACE and WonderSwan Dual too. */
	{ "RedOnion Flip",          1, "32",    "fceumm,supafaust,picodrive,gambatte-dual,gambatte-link,gpsp-link,pcsx_rearmed,gearsystem-link,race-dual,wswan-dual" SHIPPED, "" },
};
#define PROFILE_COUNT ((int)(sizeof(PROFILES) / sizeof(PROFILES[0])))

static NS_EngineCaps caps_of(const Profile* p) {
	char text[1024];
	snprintf(text, sizeof(text), "tier=%d;arch=%s;have=%s;install=%s", p->tier, p->arch, p->have, p->install);
	NS_EngineCaps c;
	NS_engineCapsDecode(text, &c);
	return c;
}

static const char* resolve(int h, int g, const char* system, char* hint, size_t hint_len) {
	NS_EngineCaps hc = caps_of(&PROFILES[h]), gc = caps_of(&PROFILES[g]);
	int e = NS_engineResolve(system, &hc, &gc, hint, hint_len);
	return e < 0 ? "-" : NS_engineAt(e)->name;
}

static int find(const char* name) {
	for (int i = 0; i < PROFILE_COUNT; i++) if (!strcmp(PROFILES[i].name, name)) return i;
	return -1;
}

static int failures;

/* A session of several devices, host first: "a,b,c". */
static void expect_n(const char* devices, const char* system, const char* engine, const char* hint) {
	NS_EngineCaps caps[4];
	const NS_EngineCaps* ptr[4];
	char list[160], got_hint[64];
	int n = 0;
	snprintf(list, sizeof(list), "%s", devices);
	for (char* tok = strtok(list, ","); tok && n < 4; tok = strtok(NULL, ",")) {
		caps[n] = caps_of(&PROFILES[find(tok)]);
		ptr[n] = &caps[n];
		n++;
	}
	int e = NS_engineResolveN(system, ptr, n, got_hint, sizeof(got_hint));
	const char* got = e < 0 ? "-" : NS_engineAt(e)->name;
	bool ok = !strcmp(got, engine) && (!hint || !strcmp(got_hint, hint));
	printf("  %s %s, %s: %s%s%s\n", ok ? "ok  " : "FAIL", devices, system, got,
	       got_hint[0] ? " / " : "", got_hint);
	if (!ok) {
		printf("       want %s%s%s\n", engine, hint && hint[0] ? " / " : "", hint ? hint : "");
		failures++;
	}
}

static void expect(const char* host, const char* guest, const char* system,
                   const char* engine, const char* hint) {
	char got_hint[64];
	const char* got = resolve(find(host), find(guest), system, got_hint, sizeof(got_hint));
	bool ok = !strcmp(got, engine) && (!hint || !strcmp(got_hint, hint));
	printf("  %s %s + %s, %s: %s%s%s\n", ok ? "ok  " : "FAIL", host, guest, system, got,
	       got_hint[0] ? " / " : "", got_hint);
	if (!ok) {
		printf("       want %s%s%s\n", engine, hint && hint[0] ? " / " : "", hint ? hint : "");
		failures++;
	}
}

/* Short column names for the device grids. */
static const char* short_name(const char* profile) {
	static const struct { const char* name; const char* abbr; } A[] = {
		{ "spruce 64-bit", "spruce 64" }, { "spruce A30", "spruce A30" }, { "spruce Mini", "spruce Mini" },
		{ "NextUI 64-bit", "NextUI 64" }, { "NextUI 64-bit + mGBA", "NextUI 64+mGBA" },
		{ "NextUI 64-bit + armGBA", "NextUI 64+armGBA" }, { "RedOnion Flip", "RedOnion Flip" },
		{ "spruce 64-bit + arqGBA", "spruce 64+arqGBA" },
	};
	for (size_t i = 0; i < sizeof(A) / sizeof(A[0]); i++) if (!strcmp(A[i].name, profile)) return A[i].abbr;
	return profile;
}

/* One grid row: the devices, then each system's engine (and its seats when
 * fewer than the devices: the others watch). */
static void grid_row(const int* devs, int n) {
	NS_EngineCaps caps[4];
	const NS_EngineCaps* ptr[4];
	printf("|");
	for (int d = 0; d < n; d++) {
		caps[d] = caps_of(&PROFILES[devs[d]]);
		ptr[d] = &caps[d];
		printf("%s%s", d ? " + " : " ", short_name(PROFILES[devs[d]].name));
	}
	printf(" |");
	for (int s = 0; s < NS_engineSystemCount(); s++) {
		char hint[64];
		int e = NS_engineResolveN(NS_engineSystemAt(s), ptr, n, hint, sizeof(hint));
		if (e < 0) { printf(" - |"); continue; }
		const NS_Engine* en = NS_engineAt(e);
		printf(" %s%s%s", en->name, hint[0] ? " / " : "", hint);
		if (en->players < n) printf(" (%d play)", en->players);
		printf(" |");
	}
	printf("\n");
}

static void grid_head(void) {
	printf("\n| Devices |");
	for (int s = 0; s < NS_engineSystemCount(); s++) printf(" %s |", NS_engineSystemAt(s));
	printf("\n|---|");
	for (int s = 0; s < NS_engineSystemCount(); s++) printf("---|");
	printf("\n");
}

static void matrix(void) {
	printf("# Engine matrix\n\n"
	       "Generated by `testing/engines-test.c --matrix` from the table in\n"
	       "`app/engines.c`. Do not edit by hand: change the table (or a device\n"
	       "profile in the test) and regenerate.\n");

	printf("\n## Engines\n\n"
	       "Within a system, best first. A session runs the first row every device\n"
	       "has, on the slowest device's tier (1 Miyoo Mini family, 2 A30, 3 64-bit),\n"
	       "and only a row marked 32/64 when a 32-bit device plays a 64-bit one that\n"
	       "cannot drop to 32-bit cores. Past two devices a row that seats everyone\n"
	       "comes first.\n\n"
	       "| System | Engine | Core | Mode | Lowest tier | 32/64 | Seats |\n|---|---|---|---|---|---|---|\n");
	for (int r = 0; r < NS_engineRowCount(); r++) {
		const NS_Engine* e = NS_engineRow(r);
		printf("| %s | %s | %s | %s | %d | %s | %d |\n", e->system, e->name, e->core,
		       e->mode ? e->mode : "shared", e->min_tier, e->cross_arch ? "yes" : "no", e->players);
	}

	printf("\n## Device profiles\n\n| Profile | Tier | Word size | Engines it has | Can install |\n|---|---|---|---|---|\n");
	for (int p = 0; p < PROFILE_COUNT; p++)
		printf("| %s | %d | %s | %s | %s |\n", PROFILES[p].name, PROFILES[p].tier, PROFILES[p].arch,
		       PROFILES[p].have, PROFILES[p].install[0] ? PROFILES[p].install : "-");

	printf("\n## Two devices\n\n"
	       "Host first. `-`: no engine in common, so each device runs its own core.\n"
	       "After `/`, the advice shown when a better engine was missed only because\n"
	       "a device could install it.\n");
	grid_head();
	for (int h = 0; h < PROFILE_COUNT; h++)
		for (int g = h; g < PROFILE_COUNT; g++) grid_row((int[]){ h, g }, 2);

	printf("\n## Three and four devices\n\n"
	       "The same rules over every device, plus seats: `(2 play)` means the\n"
	       "engine seats two and the other players watch.\n");
	grid_head();
	static const char* const MIXES[][4] = {
		{ "spruce 64-bit", "spruce 64-bit", "spruce 64-bit", NULL },
		{ "spruce 64-bit", "spruce 64-bit", "spruce 64-bit", "spruce 64-bit" },
		{ "NextUI 64-bit", "NextUI 64-bit", "NextUI 64-bit", NULL },
		{ "spruce 64-bit", "NextUI 64-bit", "NextUI 64-bit", NULL },
		{ "spruce 64-bit", "NextUI 64-bit + mGBA", "NextUI 64-bit", NULL },
		{ "spruce 64-bit", "spruce 64-bit", "spruce A30", NULL },
		{ "spruce 64-bit", "spruce A30", "spruce Mini", NULL },
		{ "spruce 64-bit", "spruce 64-bit", "RedOnion Flip", NULL },
		{ "NextUI 64-bit", "spruce 64-bit", "RedOnion Flip", "spruce A30" },
		{ "spruce 64-bit", "spruce 64-bit", "spruce 64-bit", "NextUI 64-bit + armGBA" },
		{ "spruce 64-bit", "spruce 64-bit", "NextUI 64-bit + armGBA", NULL },
		{ "spruce 64-bit + arqGBA", "spruce 64-bit + arqGBA", "spruce 64-bit + arqGBA", NULL },
		{ "spruce 64-bit + arqGBA", "spruce 64-bit + arqGBA", "NextUI 64-bit + armGBA", NULL },
	};
	for (size_t m = 0; m < sizeof(MIXES) / sizeof(MIXES[0]); m++) {
		int devs[4], n = 0;
		while (n < 4 && MIXES[m][n]) { devs[n] = find(MIXES[m][n]); n++; }
		grid_row(devs, n);
	}
}

int main(int argc, char** argv) {
	if (argc > 1 && !strcmp(argv[1], "--matrix")) { matrix(); return 0; }

	printf("== same-firmware pairs follow the tiers\n");
	/* Master System is PicoDrive everywhere. */
	expect("spruce 64-bit", "spruce 64-bit", "MS", "picodrive", "");
	expect("spruce 64-bit", "spruce A30", "MS", "picodrive", "");
	/* Gear-to-Gear: Netplay's own Gearsystem on every device, either word size. */
	expect("spruce 64-bit", "spruce 64-bit", "GG", "gearsystem-link", "");
	/* N64: 64-bit devices that both have ParaLLEl N64, and nothing else. */
	expect("spruce 64-bit", "spruce 64-bit", "N64", "parallel_n64", "");
	expect("spruce 64-bit", "spruce A30", "N64", "-", "");
	expect("spruce 64-bit", "NextUI 64-bit", "GG", "gearsystem-link", "");
	expect("NextUI 64-bit", "NextUI 64-bit", "GG", "gearsystem-link", "");
	expect("spruce 64-bit", "spruce A30", "GG", "gearsystem-link", "");
	expect("spruce Mini", "NextUI 64-bit", "GG", "gearsystem-link", "");
	/* GBA: armGBA Together on 64-bit spruce; the A30, the Miyoo Minis and
	 * RedOnion run gpSP Plus. */
	expect("spruce A30", "spruce Mini", "GBA", "gpsp-plus", "");
	expect("spruce 64-bit", "spruce A30", "GBA", "gpsp-plus", "");
	expect("spruce A30", "spruce A30", "GBA", "gpsp-plus", "");
	expect("spruce 64-bit", "RedOnion Flip", "GBA", "gpsp-plus", "");
	expect("RedOnion Flip", "RedOnion Flip", "GBA", "gpsp-plus", "");
	expect("spruce Mini", "spruce Mini", "SFC", "supafaust", "");
	expect("spruce Mini", "spruce A30", "GB", "gambatte-dual", "");
	expect("spruce 64-bit", "spruce A30", "PS", "pcsx_rearmed", "");

	/* Neo Geo Pocket: RACE's dual link everywhere, except where a 32-bit
	 * build would face a 64-bit one (they do not keep step). WonderSwan: the
	 * dual core everywhere, across word sizes too. */
	expect("spruce 64-bit", "spruce 64-bit", "NGPC", "race-dual", "");
	expect("spruce 64-bit", "spruce A30", "NGP", "race-dual", "");
	expect("spruce Mini", "spruce A30", "NGPC", "race-dual", "");
	expect("NextUI 64-bit", "spruce A30", "NGPC", "-", "");
	expect("spruce 64-bit", "NextUI 64-bit", "WSC", "wswan-dual", "");
	expect("NextUI 64-bit", "NextUI 64-bit", "WS", "wswan-dual", "");
	expect("spruce 64-bit", "spruce A30", "WSC", "wswan-dual", "");
	expect("NextUI 64-bit", "RedOnion Flip", "WSC", "wswan-dual", "");

	printf("== three and four devices\n");
	/* Everyone must have it; the slowest tier and any 32-bit device narrow it. */
	expect_n("spruce 64-bit,NextUI 64-bit,spruce 64-bit", "WSC", "wswan-dual", "");
	expect_n("spruce 64-bit,NextUI 64-bit,spruce A30", "WSC", "wswan-dual", "");
	/* NextUI 64-bit cannot drop to 32-bit: with an A30 the session is mixed,
	 * and RACE's two word sizes are not measured against each other yet. */
	expect_n("spruce 64-bit,NextUI 64-bit,spruce A30", "NGPC", "-", "");
	expect_n("spruce 64-bit,spruce A30,spruce Mini", "NGPC", "race-dual", "");
	/* GBA past two players: armGBA Together for three 64-bit devices; with an
	 * A30 or a Mini, and for any four, gpSP Plus. mGBA Dual seats two: no
	 * advice to install it for three. */
	expect_n("spruce 64-bit,spruce A30,spruce Mini,spruce 64-bit", "GBA", "gpsp-plus", "");
	expect_n("spruce 64-bit,spruce 64-bit,spruce 64-bit", "GBA", "armgba-together", "");
	expect_n("spruce 64-bit,spruce 64-bit,spruce A30", "GBA", "gpsp-plus", "");
	expect_n("spruce 64-bit,spruce 64-bit,spruce 64-bit,spruce 64-bit", "GBA", "gpsp-plus", "");
	expect_n("spruce 64-bit,spruce 64-bit,NextUI 64-bit + armGBA", "GBA", "armgba-together", "");
	expect_n("spruce 64-bit,NextUI 64-bit + mGBA,NextUI 64-bit", "GBA", "gpsp-plus", "");
	expect_n("spruce 64-bit,NextUI 64-bit", "GBA", "gpsp-plus", "install-mgba:guest");
	/* Past two players, an engine that seats everyone first: Game Boy goes
	 * to armGBA (its four-player adapter) where every device has it ... */
	expect_n("spruce 64-bit,spruce 64-bit,spruce 64-bit", "GB", "armgba-together", "");
	expect_n("spruce 64-bit,spruce 64-bit", "GB", "gambatte-dual", "");
	/* ... and where none seats everyone, the best one still runs (the third
	 * player watches). */
	expect_n("spruce 64-bit,NextUI 64-bit,NextUI 64-bit", "GB", "gambatte-dual", "");
	expect_n("spruce 64-bit,spruce 64-bit,spruce 64-bit", "NGPC", "race-dual", "");
	expect_n("spruce 64-bit,spruce 64-bit,spruce 64-bit", "SFC", "supafaust", "");
	expect_n("NextUI 64-bit,spruce A30,NextUI 64-bit", "NGPC", "-", "");

	printf("== arqGBA (armGBA renamed, spruce)\n");
	/* It runs where every device has it, in armGBA's place ... */
	expect("spruce 64-bit + arqGBA", "spruce 64-bit + arqGBA", "GBA", "arqgba-together", "");
	expect_n("spruce 64-bit + arqGBA,spruce 64-bit + arqGBA,spruce 64-bit + arqGBA", "GBA", "arqgba-together", "");
	expect_n("spruce 64-bit + arqGBA,spruce 64-bit + arqGBA,spruce 64-bit + arqGBA", "GB", "arqgba-together", "");
	expect("spruce 64-bit + arqGBA", "spruce 64-bit + arqGBA", "GB", "gambatte-dual", "");
	/* ... and never against armGBA, a different build: mGBA Dual or gpSP
	 * Plus instead, as for any pair without a common armGBA. */
	expect("spruce 64-bit + arqGBA", "spruce 64-bit", "GBA", "mgba-dual", "");
	expect("spruce 64-bit + arqGBA", "NextUI 64-bit + armGBA", "GBA", "gpsp-plus", "install-mgba:guest");
	expect("NextUI 64-bit + armGBA", "spruce 64-bit + arqGBA", "GBA", "gpsp-plus", "install-mgba:host");
	expect("spruce 64-bit + arqGBA", "NextUI 64-bit + mGBA", "GBA", "mgba-dual", "");
	expect_n("spruce 64-bit + arqGBA,spruce 64-bit + arqGBA,NextUI 64-bit + armGBA", "GBA", "gpsp-plus", "");
	expect_n("spruce 64-bit + arqGBA,spruce 64-bit,spruce 64-bit", "GB", "gambatte-dual", "");

	printf("== spruce and NextUI\n");
	expect("spruce 64-bit", "NextUI 64-bit + mGBA", "GBA", "mgba-dual", "");
	expect("spruce 64-bit", "NextUI 64-bit", "GBA", "gpsp-plus", "install-mgba:guest");
	expect("NextUI 64-bit", "spruce 64-bit", "GBA", "gpsp-plus", "install-mgba:host");
	expect("spruce 64-bit", "NextUI 64-bit + armGBA", "GBA", "armgba-together", "");
	expect("NextUI 64-bit + armGBA", "NextUI 64-bit + mGBA", "GBA", "gpsp-plus", "install-mgba:host");
	expect("spruce A30", "NextUI 64-bit + mGBA", "GBA", "gpsp-plus", "");
	expect("spruce Mini", "NextUI 64-bit", "GBA", "gpsp-plus", "");
	expect("NextUI 64-bit", "RedOnion Flip", "GBA", "gpsp-plus", "");
	expect("spruce 64-bit", "NextUI 64-bit", "MS", "picodrive", "");
	expect("spruce 64-bit", "NextUI 64-bit", "SFC", "supafaust", "");
	expect("spruce 64-bit", "NextUI 64-bit", "GBC", "gambatte-dual", "");
	expect("spruce A30", "NextUI 64-bit", "PS", "-", "");
	expect("NextUI 64-bit", "RedOnion Flip", "SFC", "supafaust", "");

	printf("== gpSP's link games\n");
	static const struct { const char* code; const char* title; bool links; } GAMES[] = {
		{ "AW2E", "", true }, { "BPEE", "", true }, { "AXVJ", "", true }, { "BMGE", "", true },
		{ "AMKE", "", false },                     /* Mario Kart Super Circuit */
		{ "XXXX", "POKEMON FIRE", true },          /* a hack keeping the title */
	};
	for (size_t i = 0; i < sizeof(GAMES) / sizeof(GAMES[0]); i++) {
		unsigned char header[0xC0];
		memset(header, 0, sizeof(header));
		memcpy(header + 0xA0, GAMES[i].title, strlen(GAMES[i].title));
		memcpy(header + 0xAC, GAMES[i].code, 4);
		bool got = gpsp_links_game(header, sizeof(header));
		printf("  %s %s%s%s -> %s\n", got == GAMES[i].links ? "ok  " : "FAIL", GAMES[i].code,
		       GAMES[i].title[0] ? " " : "", GAMES[i].title, got ? "links" : "does not link");
		if (got != GAMES[i].links) failures++;
	}

	printf("== caps round trip\n");
	NS_EngineCaps a = caps_of(&PROFILES[find("NextUI 64-bit")]), b;
	char text[1024];
	NS_engineCapsEncode(&a, text, sizeof(text));
	bool same = NS_engineCapsDecode(text, &b) && !memcmp(&a, &b, sizeof(a));
	printf("  %s %s\n", same ? "ok  " : "FAIL", text);
	if (!same) failures++;
	NS_engineCapsDecode("tier=2;arch=32;have=fceumm,some_future_core", &b);
	same = b.tier == 2 && b.is32 && b.have[NS_engineIndex("fceumm")];
	printf("  %s unknown engine names are ignored\n", same ? "ok  " : "FAIL");
	if (!same) failures++;

	printf("== pins (ctl engine)\n");
	{
		NS_EngineCaps sp = caps_of(&PROFILES[find("spruce 64-bit")]);
		NS_EngineCaps nx = caps_of(&PROFILES[find("NextUI 64-bit")]);
		NS_EngineCaps a30 = caps_of(&PROFILES[find("spruce A30")]);
		struct { const char* sys; const char* pin; NS_EngineCaps* h; NS_EngineCaps* g; const char* want; } P[] = {
			{ "GB",  "armgba-together", &sp, &sp,  "armgba-together" },  /* below Gambatte, still pinnable */
			{ "GBC", "armgba-separate", &sp, &sp,  "armgba-separate" },
			{ "GBA", "mgba-dual",       &sp, &sp,  "mgba-dual" },        /* outranked by armGBA */
			{ "GBA", "armgba-together", &sp, &a30, "armgba-together" },  /* tier ignored */
			{ "GB",  "armgba-together", &sp, &nx,  "-" },                /* the guest lacks it */
			{ "FC",  "pcsx_rearmed",    &sp, &sp,  "-" },                /* not an FC engine */
		};
		for (size_t i = 0; i < sizeof(P) / sizeof(P[0]); i++) {
			int e = NS_enginePinned(P[i].sys, P[i].pin, P[i].h, P[i].g);
			const char* got = e < 0 ? "-" : NS_engineAt(e)->name;
			bool ok = !strcmp(got, P[i].want);
			printf("  %s %s pinned %s: %s\n", ok ? "ok  " : "FAIL", P[i].sys, P[i].pin, got);
			if (!ok) failures++;
		}
	}

	printf("%s (%d failures)\n", failures ? "FAILED" : "ok", failures);
	return failures != 0;
}
