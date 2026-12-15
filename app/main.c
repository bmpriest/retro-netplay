/*
 * Netplay.pak - session setup.
 *
 * Replaces hand-edited config files: pick host or join, discover the other
 * device, arm. Session setup lives here rather than in the shim because
 * minarch's GFX_/PAD_ are compiled into the executable and unreachable from a
 * loaded core (see docs/analysis/shim-architecture.md).
 */

#include <signal.h>
#include <ctype.h>
#include <stdbool.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <unistd.h>
#include <strings.h>
#include <time.h>
#include <fcntl.h>
#include <poll.h>
#include <sys/ioctl.h>
#include <sys/time.h>
#include <stdint.h>

#include <msettings.h>
#include "defines.h"
#include "api.h"
#include "utils.h"

#include "chordcap.h"
#include "control.h"
#include "hints.h"
#include "internet.h"
#include "netsetup.h"
#include "onboarding.h"
#include "qoi.h"
#include <arpa/inet.h>
#include <ifaddrs.h>
#include <netinet/in.h>

typedef enum {
	SCREEN_MENU,
	SCREEN_ONBOARDING,
	SCREEN_HOST_MENU,
	SCREEN_JOIN_MENU,       /* Find hosts / USB cable, where a cable can work */
	SCREEN_CONFIG,
	SCREEN_NICKNAME,
	SCREEN_CORE_LIST,       /* Systems and their expanded emulator rows */
	SCREEN_CORE_OPTIONS,    /* Gambatte's or mGBA's, per opt_core */
	SCREEN_SETTINGS,
	SCREEN_DEBUG,
	SCREEN_CHORD,
	SCREEN_PAK_INSTALL,     /* the managed-pak screens serve pak_kind */
	SCREEN_PAK_MISMATCH,
	SCREEN_PAK_RESTORE,
	SCREEN_PAK_REMOVE,
	SCREEN_REMOVE_CONFIRM,
	SCREEN_POWERSAVE_CONFIRM,
	SCREEN_VARNISH_CONFIRM,
	SCREEN_VARNISH_REBOOT,
	SCREEN_CHECKS,
	SCREEN_JOINING,
	SCREEN_INET_JOIN,       /* Join over Internet: room and password entry */
	SCREEN_INET_HOST,       /* Host over Internet: the room and password, waiting for the guest */
	SCREEN_SESSION_CORES,   /* SELECT in a session: the cores it runs, the GBA link */
	SCREEN_OVERLAY,         /* NextUI: Quick Menu, Netplay Icon, Game Switcher entry */
} Screen;

/* Join over Internet: the 4-digit room, then the 8 button presses of the
 * password, one cursor across all twelve; 0 is an empty slot. */
#define IJ_ROOM 4
#define IJ_LEN  (IJ_ROOM + 8)

static int quit = 0;
static bool quick_mode = false;
static void on_signal(int s) { (void)s; quit = 1; }

static Screen screen = SCREEN_MENU;
static int    menu_sel = 0;
static int    sub_sel = 0;
static int onboarding_page, onboarding_choice[OB_MAX_PAGES];
static SDL_Surface* onboarding_image;
static int onboarding_image_page = -1;
static char onboarding_marker[512];
static bool onboarding_whats_new;   /* only the pages since an older onboarding */

static bool onboarding_image_path(const char* name, char* path, size_t cap) {
	if (!name[0] || name[0] == '/' || strstr(name, "..") || strchr(name, '\\')) return false;
	for (const char* p = name; *p; p++)
		if (!(isalnum((unsigned char)*p) || *p == '/' || *p == '_' || *p == '-' || *p == '.')) return false;
	return snprintf(path, cap, "%s/%s", NS_pakPath(), name) < (int)cap;
}

static void onboarding_finish(void) {
	NS_Settings* settings = NS_settings();
	for (int i = 0; i < OB_count(); i++) {
		const OB_Page* page = OB_page(i);
		if (page->setting[0]) OB_apply(page->setting, page->options[onboarding_choice[i]].value, settings);
	}
	NS_settingsSave(); cores_fresh = false;
	char marker_tmp[sizeof(onboarding_marker) + 8];
	snprintf(marker_tmp, sizeof(marker_tmp), "%s.tmp", onboarding_marker);
	FILE* f = fopen(marker_tmp, "w");
	if (f) {
		/* The newest release whose pages were seen: an upgrade then shows only
		 * what is newer (OB_select). "1" when no page has a release. */
		fprintf(f, "%s\n", OB_newest()[0] ? OB_newest() : "1");
		if (fclose(f) == 0) rename(marker_tmp, onboarding_marker);
		else remove(marker_tmp);
	}
	screen = SCREEN_MENU;
}
static NS_Peer peers[NS_MAX_PEERS];
static int     peer_count = 0;
static int     peer_sel = 0;

/* Two ways to find a host, shown as one list: announcements heard on the
 * network we are already on, and ad hoc networks found by scanning for our SSID
 * prefix. A host that has already moved to its own network can only be found
 * the second way, so neither source alone is sufficient. */
static NS_Peer adhoc[NS_MAX_PEERS];
static int     adhoc_count = 0;
static int     join_total = 0;      /* peer_count + adhoc_count */
static NS_Peer* join_at(int i) { return i < peer_count ? &peers[i] : &adhoc[i - peer_count]; }

/* More than one host in reach is rare, so a lone host is joined without a
 * press: once the list has held exactly one entry for JOIN_AUTO_SETTLE_MS (a
 * second host's announcement gets that long to turn up), and never sooner
 * than JOIN_AUTO_MIN_MS after opening the screen. Two or more, or any press of
 * Up, Down or Y, leaves the choice to the user for the rest of the visit. */
#define JOIN_AUTO_SETTLE_MS 2500
#define JOIN_AUTO_MIN_MS    3000
/* With nothing found, scan for ad hoc networks again this often. A scan holds
 * the radio for about two seconds, so only while the list is empty. */
#define JOIN_RESCAN_MS     10000
static bool   join_auto = false;
static Uint32 join_opened_at, join_single_since, join_scanned_at;
/* Join > USB cable: this visit started the cable link and lists only hosts
 * that announce over it; no ad hoc scans. */
static bool   join_cable = false;
/* Whether this device can run the cable link at all; probed once at start. */
static bool   can_cable = false;

/* A hotspot can be visible both through its last broadcast announcement and
 * through the WiFi scan. They are two sightings of one host, not two choices.
 * Prefer the announcement: it carries platform metadata and credentials. Mark
 * that row as scanned, though, so the UI presents the SSID the user just found
 * instead of making the ad-hoc result appear to have vanished into an IP. */
static void dedupe_adhoc(void) {
	int kept = 0;
	for (int i = 0; i < adhoc_count; i++) {
		bool duplicate = false;
		for (int j = 0; j < peer_count; j++) {
			if (peers[j].hotspot && peers[j].ssid[0] &&
			    !strcmp(peers[j].ssid, adhoc[i].ssid)) {
				peers[j].scanned = true;
				duplicate = true;
				break;
			}
		}
		if (!duplicate) {
			if (kept != i) adhoc[kept] = adhoc[i];
			kept++;
		}
	}
	adhoc_count = kept;
}

//////////////////////////////////////////////////////////////////////////////
// drawing helpers
//////////////////////////////////////////////////////////////////////////////

/* The screen's title sits in the top row, level with NextUI's status group
 * (clock, WiFi, battery) on the right, and the content starts one row down -
 * as NextUI's own lists start at the top: on a 480-line screen that leaves
 * five rows, four with a hint line under them. hw_group_w is the status
 * group's width, from the last GFX_blitHardwareGroup. */
#define CONTENT_Y SCALE1(PADDING + PILL_SIZE)
static int hw_group_w;

static void draw_title(SDL_Surface* screen_s, const char* title) {
	int x = SCALE1(PADDING + BUTTON_PADDING);
	int room = screen_s->w - SCALE1(PADDING) - hw_group_w - SCALE1(BUTTON_PADDING) - x;
	int right = x + room;
	/* A title too long for the large font beside the status group takes the
	 * medium one; still too long, it is cut with an ellipsis. */
	TTF_Font* f = font.large;
	int w = 0;
	TTF_SizeUTF8(f, title, &w, NULL);
	if (w > room) f = font.medium;
	char cut[96];
	snprintf(cut, sizeof(cut), "%s", title);
	TTF_SizeUTF8(f, cut, &w, NULL);
	for (size_t n = strlen(cut); w > room && n > 4; n--) {
		snprintf(cut + n - 4, 4, "...");
		TTF_SizeUTF8(f, cut, &w, NULL);
	}
	SDL_Surface* t = TTF_RenderUTF8_Blended(f, cut, COLOR_WHITE);
	if (t) {
		/* In the middle of the top bar, clear of the status group. */
		int cx = (screen_s->w - t->w) / 2;
		if (cx + t->w > right) cx = right - t->w;
		if (cx > x) x = cx;
		int y = SCALE1(PADDING) + (SCALE1(PILL_SIZE) - t->h) / 2;
		SDL_BlitSurface(t, NULL, screen_s, &(SDL_Rect){x, y, 0, 0});
		SDL_FreeSurface(t);
	}
}

static int draw_line_f(SDL_Surface* screen_s, TTF_Font* f, const char* text, int y, SDL_Color color);
static int draw_line(SDL_Surface* screen_s, const char* text, int y, SDL_Color color, bool small) {
	return draw_line_f(screen_s, small ? font.small : font.large, text, y, color);
}

static int draw_line_f(SDL_Surface* screen_s, TTF_Font* f, const char* text, int y, SDL_Color color) {
	bool small = f != font.large;
	SDL_Surface* t = TTF_RenderUTF8_Blended(f, text, color);
	if (t) {
		SDL_BlitSurface(t, NULL, screen_s,
		                &(SDL_Rect){SCALE1(PADDING + BUTTON_PADDING), y, 0, 0});
		/* Small lines sit closer: two of them under a list then leave room
		 * for a fourth row on a 480-line screen. */
		y += t->h + (small ? SCALE1(2) : SCALE1(4));
		SDL_FreeSurface(t);
	}
	return y;
}

/* Text with its vertical centre at cy; returns its width. */
static int blit_text(SDL_Surface* s, TTF_Font* f, const char* text, int x, int cy, SDL_Color color) {
	if (!text[0]) return 0;
	SDL_Surface* t = TTF_RenderUTF8_Blended(f, text, color);
	if (!t) return 0;
	int w = t->w;
	SDL_BlitSurface(t, NULL, s, &(SDL_Rect){x, cy - t->h / 2, 0, 0});
	SDL_FreeSurface(t);
	return w;
}

static int text_w(TTF_Font* f, const char* text) {
	int w = 0;
	if (text[0]) TTF_SizeUTF8(f, text, &w, NULL);
	return w;
}

/* One password symbol as the button it is, in a BUTTON_SIZE square at x,y:
 * A/B/X/Y on NextUI's round button, a D-pad direction as a cross with that
 * arm lit - so a password reads as presses, not as letters like "UUDLR". */
static void draw_symbol(SDL_Surface* s, char sym, int x, int y) {
	int b = SCALE1(BUTTON_SIZE);
	if (sym == 'A' || sym == 'B' || sym == 'X' || sym == 'Y') {
		GFX_blitAssetColor(ASSET_BUTTON, NULL, s, &(SDL_Rect){x, y, b, b}, THEME_COLOR1);
		char l[2] = { sym, 0 };
		SDL_Surface* t = TTF_RenderUTF8_Blended(font.medium, l, ALT_BUTTON_TEXT_COLOR);
		if (t) {
			SDL_BlitSurface(t, NULL, s, &(SDL_Rect){x + (b - t->w) / 2, y + (b - t->h) / 2, 0, 0});
			SDL_FreeSurface(t);
		}
		return;
	}
	/* The same round button, a light cross on it, the pressed arm dark. */
	GFX_blitAssetColor(ASSET_BUTTON, NULL, s, &(SDL_Rect){x, y, b, b}, THEME_COLOR1);
	int c = b * 3 / 4, t = c / 3;
	int cx = x + (b - c) / 2, cy = y + (b - c) / 2;
	uint32_t dim = SDL_MapRGB(s->format, 0xb8, 0xb8, 0xb8);
	uint32_t lit = SDL_MapRGB(s->format, ALT_BUTTON_TEXT_COLOR.r, ALT_BUTTON_TEXT_COLOR.g, ALT_BUTTON_TEXT_COLOR.b);
	SDL_FillRect(s, &(SDL_Rect){cx, cy + t, c, t}, dim);
	SDL_FillRect(s, &(SDL_Rect){cx + t, cy, t, c}, dim);
	SDL_Rect arm = sym == 'U' ? (SDL_Rect){cx + t, cy, t, t + t / 2}
	             : sym == 'D' ? (SDL_Rect){cx + t, cy + c - t - t / 2, t, t + t / 2}
	             : sym == 'L' ? (SDL_Rect){cx, cy + t, t + t / 2, t}
	             : (SDL_Rect){cx + c - t - t / 2, cy + t, t + t / 2, t};
	SDL_FillRect(s, &arm, lit);
}

/* "ROOM | PASSWORD" over the 4 digits and the 8 symbols, one line, centred
 * at y. code holds IJ_LEN slots (0 empty); cursor is the slot being entered,
 * or -1 for a code only shown. Returns the y below it. */
static int draw_code(SDL_Surface* s, const char* code, int cursor, int y) {
	int b = SCALE1(BUTTON_SIZE), gap = SCALE1(4), sep = SCALE1(14);
	int digit_w = text_w(font.large, "0") + SCALE1(4);
	if (digit_w < b / 2) digit_w = b / 2;
	int room_w = IJ_ROOM * digit_w + (IJ_ROOM - 1) * gap;
	int pass_w = 8 * b + 7 * gap;
	int x0 = (s->w - (room_w + 2 * sep + pass_w)) / 2;
	int xp = x0 + room_w + 2 * sep;

	int label_h = TTF_FontHeight(font.small);
	blit_text(s, font.small, "ROOM", x0 + (room_w - text_w(font.small, "ROOM")) / 2, y + label_h / 2, COLOR_GRAY);
	blit_text(s, font.small, "PASSWORD", xp + (pass_w - text_w(font.small, "PASSWORD")) / 2, y + label_h / 2, COLOR_GRAY);
	y += label_h + SCALE1(6);

	uint32_t under = SDL_MapRGB(s->format, 0x70, 0x70, 0x70), here = SDL_MapRGB(s->format, 0xff, 0xff, 0xff);
	int line_h = SCALE1(2);
	for (int i = 0; i < IJ_LEN; i++) {
		bool room = i < IJ_ROOM;
		int x = room ? x0 + i * (digit_w + gap) : xp + (i - IJ_ROOM) * (b + gap);
		int w = room ? digit_w : b;
		if (code[i]) {
			if (room) {
				char d[2] = { code[i], 0 };
				blit_text(s, font.large, d, x + (w - text_w(font.large, d)) / 2, y + b / 2, COLOR_WHITE);
			} else {
				draw_symbol(s, code[i], x, y);
			}
		}
		/* Slots being entered are underlined; the cursor's in white. */
		if (cursor >= 0)
			SDL_FillRect(s, &(SDL_Rect){x, y + b + SCALE1(3), w, i == cursor ? line_h * 2 : line_h},
			             i == cursor ? here : under);
	}
	/* The bar between room and password. */
	SDL_FillRect(s, &(SDL_Rect){x0 + room_w + sep - SCALE1(1), y - SCALE1(2), SCALE1(2), b + SCALE1(4)}, here);
	return y + b + SCALE1(12);
}

/* The armed session's internet room and password, if it is one. */
static bool session_inet_code(char* room, char* pass) {
	char path[512], line[160];
	snprintf(path, sizeof(path), "%s/session", NS_statePath());
	FILE* f = fopen(path, "r");
	if (!f) return false;
	room[0] = pass[0] = '\0';
	while (fgets(line, sizeof(line), f)) {
		line[strcspn(line, "\r\n")] = '\0';
		if (!strncmp(line, "inet_room=", 10)) snprintf(room, 5, "%.4s", line + 10);
		else if (!strncmp(line, "inet_passkey=", 13)) snprintf(pass, 9, "%.8s", line + 13);
	}
	fclose(f);
	return room[0] != '\0';
}

/* Small text wrapped to the screen width, at most max_lines lines. With
 * lines non-NULL nothing is drawn; *lines gets how many it would take. */
static int wrap_in(SDL_Surface* s, TTF_Font* f, const char* text, int x, int width, int y, SDL_Color color,
                   int max_lines, int* lines);
static int wrap_text(SDL_Surface* s, TTF_Font* f, const char* text, int y, SDL_Color color, int max_lines, int* lines) {
	int x = SCALE1(PADDING + BUTTON_PADDING);
	return wrap_in(s, f, text, x, s->w - 2 * x, y, color, max_lines, lines);   /* the same margin both sides */
}

/* Text wrapped into `width` from x. With lines non-NULL nothing is drawn and
 * *lines counts every line the whole text takes (max_lines or not). */
static int wrap_in(SDL_Surface* s, TTF_Font* f, const char* text, int x, int width, int y, SDL_Color color,
                   int max_lines, int* lines) {
	char line[256];
	const char* p = text;
	for (int n = 0; *p && n < max_lines; n++) {
		int len = 0, fit = 0;
		while (p[len]) {
			int next = len;
			while (p[next] && p[next] != ' ') next++;
			snprintf(line, sizeof(line), "%.*s", next, p);
			if (fit && text_w(f, line) > width) break;
			fit = next;
			len = next;
			if (!p[len]) break;
			len++;
		}
		if (!fit) fit = (int)strlen(p);
		snprintf(line, sizeof(line), "%.*s", fit, p);
		if (lines) ++*lines;
		else {
			SDL_Surface* t = TTF_RenderUTF8_Blended(f, line, color);
			if (t) {
				SDL_BlitSurface(t, NULL, s, &(SDL_Rect){x, y, 0, 0});
				y += t->h + (f == font.large ? SCALE1(4) : SCALE1(2));
				SDL_FreeSurface(t);
			}
		}
		p += fit;
		while (*p == ' ') p++;
	}
	return y;
}

static int draw_wrapped(SDL_Surface* s, const char* text, int y, SDL_Color color, int max_lines) {
	return wrap_text(s, font.small, text, y, color, max_lines, NULL);
}

/* A list row's hint, under the list: the tiny font, so the hint takes less
 * of the screen than the rows it explains (a fourth row fits under the
 * Cores headings on a 480-line screen). */
static int draw_hint(SDL_Surface* s, const char* text, int y, int max_lines) {
	return wrap_text(s, font.tiny, text, y, COLOR_GRAY, max_lines, NULL);
}

static int hint_lines(SDL_Surface* s, const char* text, int max_lines) {
	int n = 0;
	wrap_text(s, font.tiny, text, 0, COLOR_GRAY, max_lines, &n);
	return n;
}

/* The empty left of the bottom row, beside a right-aligned button group of
 * width buttons_w: a hint that fits there in two tiny lines goes there, and
 * the list above runs down to the button bar. */
static void hint_box(SDL_Surface* s, int buttons_w, int* x, int* w) {
	*x = SCALE1(PADDING + BUTTON_PADDING);
	*w = s->w - SCALE1(PADDING) - buttons_w - SCALE1(BUTTON_PADDING) - *x;
}

static bool hint_fits_box(SDL_Surface* s, const char* text, int buttons_w) {
	if (!text[0]) return true;
	int x, w, n = 0;
	hint_box(s, buttons_w, &x, &w);
	if (w < SCALE1(60)) return false;
	wrap_in(s, font.tiny, text, x, w, 0, COLOR_GRAY, 8, &n);
	return n <= 2;
}

static void draw_hint_box(SDL_Surface* s, const char* text, int buttons_w) {
	if (!text[0]) return;
	int x, w, n = 0;
	hint_box(s, buttons_w, &x, &w);
	wrap_in(s, font.tiny, text, x, w, 0, COLOR_GRAY, 2, &n);
	int line_h = TTF_FontHeight(font.tiny) + SCALE1(2);
	int top = s->h - SCALE1(PADDING + PILL_SIZE) + (SCALE1(PILL_SIZE) - n * line_h) / 2;
	wrap_in(s, font.tiny, text, x, w, top, COLOR_GRAY, 2, NULL);
}

/* Height of n lines in a font, as draw_line_f spaces them. */
static int lines_height(TTF_Font* f, int n) {
	return n * (TTF_FontHeight(f) + (f == font.large ? SCALE1(4) : SCALE1(2)));
}

//////////////////////////////////////////////////////////////////////////////
// two-column rows
//
// A label on the left and, on the right, what it is set to: a value, status
// marks, ">" for more behind it. The selection pill sits on the right column
// when the row has options to step through, and on the label when the row is
// something to do or somewhere to go.
//////////////////////////////////////////////////////////////////////////////

typedef enum { ROW_ACTION, ROW_SUBMENU, ROW_VALUE, ROW_HEADING } RowKind;

typedef struct {
	RowKind     kind;
	int         id;
	char        label[64];
	char        suffix[64];
	char        value[40];
	int         mark;
	bool        more;      /* ">" after the value */
	bool        dim;
	bool        small;
	bool        indent;
	bool        accordion;
	const char* hint;
} Row;

#define MAX_ROWS 64
static Row rows[MAX_ROWS];
static int row_count;

static Row* add_row(RowKind kind, int id, const char* label, const char* hint) {
	if (row_count >= MAX_ROWS) return &rows[MAX_ROWS - 1];
	Row* r = &rows[row_count++];
	memset(r, 0, sizeof(*r));
	r->kind = kind;
	r->id = id;
	snprintf(r->label, sizeof(r->label), "%s", label);
	r->hint = hint ? hint : "";
	if (kind == ROW_SUBMENU) r->more = true;
	return r;
}

static void fill(SDL_Surface* s, int x, int y, int w, int h, SDL_Color c) {
	SDL_FillRect(s, &(SDL_Rect){x, y, w, h}, SDL_MapRGB(s->format, c.r, c.g, c.b));
}

static void segment(SDL_Surface* s, int x0, int y0, int x1, int y1, int t, SDL_Color c) {
	int dx = abs(x1 - x0), dy = abs(y1 - y0);
	int steps = dx > dy ? dx : dy;
	if (steps < 1) steps = 1;
	for (int i = 0; i <= steps; i++)
		fill(s, x0 + (x1 - x0) * i / steps - t / 2, y0 + (y1 - y0) * i / steps - t / 2, t, t, c);
}

/* Drawn rather than typeset: NextUI's fonts need not carry these glyphs. */
static void draw_mark(SDL_Surface* s, int mark, int x, int cy, int size, SDL_Color c) {
	int t = SCALE1(2);
	if (mark == MARK_CHECK) {
		segment(s, x + t, cy, x + size * 2 / 5, cy + size * 2 / 5 - t, t, c);
		segment(s, x + size * 2 / 5, cy + size * 2 / 5 - t, x + size - t, cy - size / 2 + t, t, c);
	} else if (mark == MARK_CIRCLE) {
		int r = size / 2 - t / 2, cx = x + size / 2;
		for (int py = -r - t; py <= r + t; py++)
			for (int px = -r - t; px <= r + t; px++) {
				int d2 = px * px + py * py;
				if (d2 <= (r + t / 2) * (r + t / 2) && d2 >= (r - t / 2 - 1) * (r - t / 2 - 1))
					fill(s, cx + px, cy + py, 1, 1, c);
			}
	} else if (mark == MARK_DASH) {
		fill(s, x + size / 4, cy - t / 2, size / 2, t, c);
	}
}

static int row_height(const Row* r) {
	return r->small || r->kind == ROW_HEADING ? SCALE1(PILL_SIZE * 3 / 4) : SCALE1(PILL_SIZE);
}

static int draw_two_col(SDL_Surface* s, const Row* r, int y, bool selected) {
	int row_h = row_height(r);
	int pad = SCALE1(BUTTON_PADDING);
	int x = SCALE1(PADDING);
	if (r->indent) x += SCALE1(12);
	int right = s->w - SCALE1(PADDING);
	int cy = y + row_h / 2;
	int gap = SCALE1(4);
	SDL_Color base = r->dim ? COLOR_GRAY : COLOR_WHITE;
	if (r->kind == ROW_HEADING) {
		int heading_x = r->small ? x + pad : (s->w - text_w(font.medium, r->label)) / 2;
		blit_text(s, font.medium, r->label, heading_x, cy, COLOR_GRAY);
		return y + row_h;
	}

	/* The right column, measured first: marks, value, ">". */
	TTF_Font* value_font = r->small ? font.medium : font.large;
	int size = TTF_FontHeight(value_font) * 3 / 5;
	int marks = r->mark == MARK_DOUBLE ? 2 : r->mark ? 1 : 0;
	int mw = marks ? marks * size + (marks - 1) * gap : 0;
	int vw = text_w(value_font, r->value);
	/* The accordion's caret takes the ">" column's width, so it lines up
	 * with the ">"s of the rows below it rather than reaching past them. */
	int gw = r->accordion || r->more ? text_w(value_font, ">") : 0;
	int group = mw + vw + gw;
	if (mw && vw) group += gap * 2;
	if (gw && (mw || vw)) group += gap * 2;
	int gx = right - pad - group;

	bool pill_right = selected && r->kind == ROW_VALUE && group;
	bool pill_left = selected && !pill_right;

	/* The label shrinks to the medium font rather than run into the value. */
	TTF_Font* lf = value_font;
	int lw = text_w(lf, r->label) + text_w(lf, r->suffix);
	if (x + pad + lw + SCALE1(8) > gx - (pill_right ? pad : 0)) {
		lf = font.medium;
		lw = text_w(lf, r->label) + text_w(lf, r->suffix);
	}
	if (pill_left) {
		int pw = lw + pad * 2;
		if (pw > right - x) pw = right - x;
		GFX_blitPill(ASSET_WHITE_PILL, s, &(SDL_Rect){x, y, pw, row_h});
	}
	int label_width = blit_text(s, lf, r->label, x + pad, cy, pill_left ? COLOR_BLACK : base);
	if (r->suffix[0]) blit_text(s, lf, r->suffix, x + pad + label_width, cy, COLOR_GRAY);

	if (pill_right)
		GFX_blitPill(ASSET_WHITE_PILL, s, &(SDL_Rect){gx - pad, y, group + pad * 2, row_h});
	SDL_Color rc = pill_right ? COLOR_BLACK : base;
	int cx = gx;
	for (int i = 0; i < marks; i++) {
		draw_mark(s, r->mark == MARK_DOUBLE ? MARK_CHECK : r->mark, cx, cy, size, rc);
		cx += size + gap;
	}
	if (marks) cx += gap - (vw ? 0 : gap);
	if (vw) cx += blit_text(s, value_font, r->value, cx, cy, rc) + gap * 2;
	if (r->accordion) {
		int t = SCALE1(2);
		segment(s, cx, cy - gw / 4, cx + gw / 2, cy + gw / 4, t, COLOR_GRAY);
		segment(s, cx + gw / 2, cy + gw / 4, cx + gw, cy - gw / 4, t, COLOR_GRAY);
	} else if (gw) blit_text(s, value_font, ">", cx, cy, rc);
	return y + row_h;
}

/* The rows, scrolled so the selection is visible above footer_lines lines of
 * small text (hint, status) and the button bar. */
static int draw_rows(SDL_Surface* s, int sel, int* top, int y, int footer_h) {
	/* Down to the top of the button bar, less the footer's height. */
	int bottom = s->h - SCALE1(PADDING + PILL_SIZE) - SCALE1(2) - footer_h;
	if (!row_count) return y;
	if (*top >= row_count) *top = row_count - 1;
	if (sel < *top) *top = sel;
	if (*top < 0) *top = 0;
	if (*top == sel && sel > 0 && rows[sel - 1].kind == ROW_HEADING && !rows[sel - 1].small)
		(*top)--;
	int used = 0;
	for (int i = *top; i <= sel; i++) used += row_height(&rows[i]);
	while (used > bottom - y && *top < sel) used -= row_height(&rows[(*top)++]);
	int first_y = y, last = *top - 1;
	for (int i = *top; i < row_count && (i == *top || y + row_height(&rows[i]) <= bottom); i++) {
		y = draw_two_col(s, &rows[i], y, i == sel);
		last = i;
	}
	/* More above or below: a chevron at the top or bottom of the list,
	 * centred on the column of ">"s (right-aligned at the rows' right
	 * padding), so the player knows to scroll. */
	int c = SCALE1(5), t = SCALE1(2);
	int cx = s->w - SCALE1(PADDING) - SCALE1(BUTTON_PADDING) - text_w(font.large, ">") / 2;
	if (*top > 0) {
		int cy = first_y + c / 2;
		segment(s, cx - c, cy + c / 2, cx, cy - c / 2, t, COLOR_GRAY);
		segment(s, cx, cy - c / 2, cx + c, cy + c / 2, t, COLOR_GRAY);
	}
	if (last < row_count - 1) {
		/* On the last row's bottom edge, clear of its ">". */
		int cy = y;
		segment(s, cx - c, cy - c / 2, cx, cy + c / 2, t, COLOR_GRAY);
		segment(s, cx, cy + c / 2, cx + c, cy - c / 2, t, COLOR_GRAY);
	}
	return y;
}

/* Hint for the selected row and the status line, under the list. */
static int draw_footer(SDL_Surface* s, int sel, int y);

//////////////////////////////////////////////////////////////////////////////
// screens
//////////////////////////////////////////////////////////////////////////////

/* Several short screens' worth of choices, not one long list.
 *
 * The flat menu had grown to seven entries and pushed the WiFi status line off
 * the bottom, with no way to scroll to it - which is precisely the information
 * you need to tell an ad hoc session from a failed one. Submenus keep the top
 * level short enough that the status line is always visible. */
enum { MENU_HOST, MENU_JOIN, MENU_CONFIG, MENU_COUNT };
enum { HOST_ADHOC, HOST_WIFI, HOST_CABLE, HOST_INTERNET, HOST_COUNT };
enum { JOIN_FIND, JOIN_CABLE, JOIN_INTERNET, JOIN_COUNT };
enum { CONF_NICKNAME, CONF_CORES, CONF_SETTINGS, CONF_OVERLAY, CONF_DEBUG, CONF_OFF };
/* "Use simple client" (NS_Settings.simple_client) stays hidden: it was planned
 * but never implemented. The setting is still read and written. */
enum { SET_QUICK_MENU, SET_STATUS_ICON, SET_COMPAT, SET_GAMESWITCHER, SET_POWERSAVE, SET_ADHOC_SWITCH,
	   SET_HOST_PROTOCOL, SET_HYBRID_NETWORK, SET_ROLLBACK };
enum { DEBUG_FORCE_COMPAT, DEBUG_VERBOSE_LOGS, DEBUG_SAVE_BACKUPS, DEBUG_CHECKS, DEBUG_RESTORE_WIFI };
enum { OPT_DUAL, OPT_INSTANCED, OPT_REMOVE, OPT_PAIRED_MGBA };
enum { REM_NETPLAY, REM_DEVICE, REM_BACKUP, REM_CANCEL };

/* Creating our own network needs an AP-capable interface. Offering it on a
 * device that cannot do it produces a failure the user cannot act on, so the
 * entry is simply absent there. */
/* The same goes for the USB cable, offered only where the link can run. */
static int host_items(int out[HOST_COUNT]) {
	int n = 0;
	if (NS_canHostAdhoc()) out[n++] = HOST_ADHOC;
	out[n++] = HOST_WIFI;
	if (can_cable) out[n++] = HOST_CABLE;
	out[n++] = HOST_INTERNET;
	return n;
}

static int join_items(int out[JOIN_COUNT]) {
	int n = 0;
	out[n++] = JOIN_FIND;
	if (can_cable) out[n++] = JOIN_CABLE;
	out[n++] = JOIN_INTERNET;
	return n;
}

static const char* host_label(int item) {
	switch (item) {
	case HOST_ADHOC: return "Create ad hoc network";
	case HOST_WIFI:  return "Host over WiFi";
	case HOST_CABLE: return "Host over USB cable";
	case HOST_INTERNET: return "Host over Internet";
	}
	return "";
}

static const char* join_label(int item) {
	return item == JOIN_CABLE ? "Join over USB cable" : item == JOIN_INTERNET ? "Join over Internet" : "Find hosts";
}

static char ij_code[IJ_LEN];
static int  ij_cursor;

static int config_sel = 0, config_top = 0;
static char nickname_edit[NS_NICK_LEN];

//////////////////////////////////////////////////////////////////////////////
// on-screen keyboard
//
// NextUI has none of its own (paks in the Pak Store ship minui-keyboard), and
// spruce's is its own; this one is drawn like the rest of the app. A QWERTY
// grid under the text: the D-pad moves, A types the key, B deletes, Y shifts,
// START saves and SELECT cancels. The bottom row's keys are SHIFT, SPACE, DEL
// and DONE, two to four columns wide.
//////////////////////////////////////////////////////////////////////////////

#define KB_COLS 10
static const char* const KB_ROWS[] = { "1234567890", "qwertyuiop", "asdfghjkl-", "zxcvbnm_." };
#define KB_TEXT_ROWS 4
enum { KB_SHIFT, KB_SPACE, KB_DEL, KB_DONE, KB_SPECIALS };
static const struct { const char* label; int cols; } KB_SPECIAL[KB_SPECIALS] = {
	{ "SHIFT", 2 }, { "SPACE", 4 }, { "DEL", 2 }, { "DONE", 2 },
};
static int kb_row, kb_col;   /* kb_row KB_TEXT_ROWS is the specials row; kb_col then a KB_* */
static bool kb_shift;

static int kb_row_len(int row) { return row < KB_TEXT_ROWS ? (int)strlen(KB_ROWS[row]) : KB_SPECIALS; }

/* The column a key starts at, for moving between rows of different widths. */
static int kb_key_col(int row, int col) {
	if (row < KB_TEXT_ROWS) return col;
	int c = 0;
	for (int i = 0; i < col; i++) c += KB_SPECIAL[i].cols;
	return c;
}

static int kb_key_at(int row, int col_pos) {
	if (row < KB_TEXT_ROWS) {
		int n = kb_row_len(row);
		return col_pos < n ? col_pos : n - 1;
	}
	int c = 0;
	for (int i = 0; i < KB_SPECIALS; i++) {
		if (col_pos < c + KB_SPECIAL[i].cols) return i;
		c += KB_SPECIAL[i].cols;
	}
	return KB_SPECIALS - 1;
}

static void kb_reset(void) { kb_row = 1; kb_col = 0; kb_shift = false; }

static char kb_char(int row, int col) {
	char c = KB_ROWS[row][col];
	return kb_shift && c >= 'a' && c <= 'z' ? (char)(c - 'a' + 'A') : c;
}

/* The text being entered, then the keyboard under it. */
static void kb_draw(SDL_Surface* s, const char* text, const char* placeholder, int y) {
	int x0 = SCALE1(PADDING);
	int field_h = SCALE1(PILL_SIZE);
	/* The text, with a caret after it. */
	char shown[NS_NICK_LEN + 2];
	snprintf(shown, sizeof(shown), "%s_", text);
	if (text[0]) blit_text(s, font.large, shown, x0 + SCALE1(BUTTON_PADDING), y + field_h / 2, COLOR_WHITE);
	else {
		int w = blit_text(s, font.large, "_", x0 + SCALE1(BUTTON_PADDING), y + field_h / 2, COLOR_WHITE);
		blit_text(s, font.medium, placeholder, x0 + SCALE1(BUTTON_PADDING) + w + SCALE1(8), y + field_h / 2, COLOR_GRAY);
	}
	y += field_h + SCALE1(4);

	int cell_w = (s->w - 2 * x0) / KB_COLS;
	int key_h = SCALE1(PILL_SIZE * 3 / 4);
	for (int row = 0; row <= KB_TEXT_ROWS; row++) {
		int n = kb_row_len(row);
		/* A shorter text row sits centred under the full ones. */
		int rx = x0 + (row < KB_TEXT_ROWS ? (KB_COLS - n) * cell_w / 2 : 0);
		for (int k = 0; k < n; k++) {
			int kx = rx + kb_key_col(row, k) * cell_w - (row < KB_TEXT_ROWS ? 0 : 0);
			int kw = (row < KB_TEXT_ROWS ? 1 : KB_SPECIAL[k].cols) * cell_w;
			bool here = row == kb_row && k == kb_col;
			char label[8];
			TTF_Font* f = font.large;
			if (row < KB_TEXT_ROWS) snprintf(label, sizeof(label), "%c", kb_char(row, k));
			else {
				snprintf(label, sizeof(label), "%s", KB_SPECIAL[k].label);
				f = font.small;
			}
			bool lit = row == KB_TEXT_ROWS && k == KB_SHIFT && kb_shift;
			/* A plain box: NextUI's pill is drawn for a full row's height
			 * and clipped on a key this size. */
			if (here) SDL_FillRect(s, &(SDL_Rect){kx + SCALE1(2), y + SCALE1(1), kw - SCALE1(4), key_h - SCALE1(2)},
			                       SDL_MapRGB(s->format, 0xff, 0xff, 0xff));
			SDL_Color c = here ? COLOR_BLACK : lit ? COLOR_WHITE : row < KB_TEXT_ROWS ? COLOR_WHITE : COLOR_GRAY;
			blit_text(s, f, label, kx + (kw - text_w(f, label)) / 2, y + key_h / 2, c);
		}
		y += key_h;
	}
}

/* One frame's input; returns 1 when DONE or START, -1 for SELECT, 0 else.
 * Typing stops at cap - 1 characters. */
static int kb_input(char* text, size_t cap, int* dirty) {
	int col_pos = kb_key_col(kb_row, kb_col);
	if (PAD_justRepeated(BTN_UP))    { kb_row = (kb_row + KB_TEXT_ROWS) % (KB_TEXT_ROWS + 1); kb_col = kb_key_at(kb_row, col_pos); *dirty = 1; }
	if (PAD_justRepeated(BTN_DOWN))  { kb_row = (kb_row + 1) % (KB_TEXT_ROWS + 1); kb_col = kb_key_at(kb_row, col_pos); *dirty = 1; }
	if (PAD_justRepeated(BTN_LEFT))  { int n = kb_row_len(kb_row); kb_col = (kb_col + n - 1) % n; *dirty = 1; }
	if (PAD_justRepeated(BTN_RIGHT)) { int n = kb_row_len(kb_row); kb_col = (kb_col + 1) % n; *dirty = 1; }
	if (PAD_justPressed(BTN_Y)) { kb_shift = !kb_shift; *dirty = 1; }
	size_t len = strlen(text);
	if (PAD_justRepeated(BTN_B) && len) { text[len - 1] = '\0'; *dirty = 1; }
	if (PAD_justPressed(BTN_START)) return 1;
	if (PAD_justPressed(BTN_SELECT)) return -1;
	if (!PAD_justRepeated(BTN_A)) return 0;
	*dirty = 1;
	char c = 0;
	if (kb_row < KB_TEXT_ROWS) c = kb_char(kb_row, kb_col);
	else if (kb_col == KB_SPACE) c = ' ';
	else if (kb_col == KB_SHIFT) kb_shift = !kb_shift;
	else if (kb_col == KB_DEL) { if (len) text[len - 1] = '\0'; }
	else if (kb_col == KB_DONE) return 1;
	if (c && len + 1 < cap) { text[len] = c; text[len + 1] = '\0'; }
	return 0;
}
static int list_sel = 0, list_top = 0;
static int settings_sel = 0, settings_top = 0;
static int debug_sel = 0, debug_top = 0;
static int overlay_sel = 0, overlay_top = 0;
static int opt_sel = 0, opt_top = 0;
static int remove_sel = 0, remove_top = 0;
static int prompt_sel = 0;
static int restore_sel = 0;
static bool restore_choice[3] = { true, true, true };
static bool restore_then_off = false;
static NS_PakStatus pak_status;

/* The status icon and quick menu are drawn by Varnish.pak. Switching either on
 * offers to install (or update) the copy Netplay carries; the setting changes
 * only once it is in place. */
static int varnish_for;                 /* the setting waiting on it */
static NS_VarnishState varnish_state;

static bool needs_varnish(int setting) {
	varnish_state = NS_varnishStatus();
	if (varnish_state == NS_VARNISH_CURRENT) return false;
	if (varnish_state == NS_VARNISH_UNAVAILABLE) {
		snprintf(status, sizeof(status), "Needs Varnish.pak, which is not available here.");
		return true;
	}
	varnish_for = setting;
	screen = SCREEN_VARNISH_CONFIRM;
	return true;
}

/* Which managed pak the install, mismatch, restore and remove screens are
 * about, and where they go back to. */
static NS_ManagedPak pak_kind = NS_PAK_MGBA;
static Screen pak_return = SCREEN_MENU;
static const struct {
	const char* name;      /* in sentences */
	const char* pak;       /* the Emus/<p>/<pak>.pak directory */
	const char* binary;    /* the file whose build is compared */
	const char* install_title;
	const char* needs;
} PAK_UI[NS_PAK_COUNT] = {
	{ "mGBA", "MGBA", "mgba_libretro.so", "Install instanced mGBA?", "Instanced mGBA needs Netplay's MGBA.pak." },
	{ "DSperate", "DSP", "dsperate", "Install DSperate?", "DS local wireless needs DSP.pak (DSperate)." },
	{ "DraStic", "NDS", "libdrastic_wifi.so", "Add DS local wireless?", "Netplay adds its radio and launcher to NDS.pak." },
};

static bool core_expanded[GROUP_COUNT];

static void set_progress(const char* title, const char* note);
static void draw_progress(const char* stage, int step, int steps);

/* Reading which cores and paks the device has takes ~2.7 s on an RG35XXH
 * (pak-manage.sh hashes each managed pak; DSperate's binary is searched for
 * its LAN options). Nothing outside Netplay changes them while it runs, so
 * the list is read once per launch and again only after something here
 * changed it (cores_fresh is cleared by a pak action or a settings save). */
static void open_core_list(void) {
	list_sel = 1;
	list_top = 0;
	status[0] = '\0';
	if (!cores_fresh) {
		set_progress("Cores", "Only the first time Cores opens.");
		draw_progress("Checking this device's cores", 1, 1);
		refresh_cores();
	}
	screen = SCREEN_CORE_LIST;
}

static bool core_visible(int i) {
#ifdef NETPLAY_SPRUCE
	return strcmp(core_state[i].state, "absent") && strcmp(core_state[i].state, "unavailable");
#else
	return CORE_DEFS[i].kind == CK_MGBA || CORE_DEFS[i].kind == CK_DSP ||
		   CORE_DEFS[i].kind == CK_NDS || strcmp(core_state[i].state, "absent");
#endif
}

static void build_core_rows(void) {
	if (!cores_fresh) refresh_cores();
	row_count = 0;
	for (int group = 0; group < GROUP_COUNT; group++) {
		if (group == GROUP_GB || group == GROUP_NES)
			add_row(ROW_HEADING, -100, group == GROUP_GB ? "Link Play" : "Shared Screen", "");
		int count = 0, only = -1;
		for (int i = 0; i < CORE_COUNT; i++) {
			if (CORE_DEFS[i].group != group || !core_visible(i)) continue;
			count++;
			only = i;
		}
		Row* parent = add_row(ROW_ACTION, -group - 1, CORE_GROUPS[group].label, "");
		parent->accordion = count > 1;
		parent->dim = count == 0;
		if (count == 1) {
			parent->id = only;
			snprintf(parent->suffix, sizeof(parent->suffix), " (%s)", CORE_DEFS[only].label);
			parent->mark = core_state[only].mark;
			parent->more = core_state[only].more;
			parent->hint = HINT_getf("cores.%s.%s", CORE_DEFS[only].tag, core_state[only].state);
			continue;
		}
		if (count == 0) {
			/* No pak plays this system here: say where to get one. */
			parent->hint = HINT_getf("cores.%s.nopak", CORE_GROUPS[group].tag);
			continue;
		}
		if (!core_expanded[group]) continue;
		for (int i = 0; i < CORE_COUNT; i++) {
			if (CORE_DEFS[i].group != group || !core_visible(i)) continue;
			const CoreState* st = &core_state[i];
			Row* r = add_row(st->more ? ROW_SUBMENU : ROW_ACTION, i,
							 CORE_DEFS[i].label, HINT_getf("cores.%s.%s", CORE_DEFS[i].tag, st->state));
			r->small = true;
			r->indent = true;
			r->mark = st->mark;
			r->dim = st->dim;
			if (CORE_DEFS[i].kind == CK_UNSUPPORTED)
				r->hint = group == GROUP_GG ? "Gear-to-Gear link is not implemented by this core."
										   : "This core is installed. Netplay does not support it.";
		}
	}
}

/* Options for the emulator selected inside a system accordion. */
static CoreKind opt_core = CK_GAMBATTE;
static int opt_engine;

typedef struct {
	const char* key;
	const char* label;
	const char* values[6];
	const char* labels[6];
	int count;
	int systems; /* 1: GB/GBC, 2: GBA, 4: gpSP */
} CoreOption;

static const CoreOption LINK_OPTIONS[] = {
	{ "gpsp_serial", "Link Type", { "auto", "rfu", "mul_poke", "mul_aw1", "mul_aw2" },
	  { "Automatic", "Wireless Adapter", "Cable: Pokemon Gen III", "Cable: Advance Wars 1", "Cable: Advance Wars 2" }, 5, 4 },
};
#define LINK_OPTION_COUNT (int)(sizeof(LINK_OPTIONS) / sizeof(LINK_OPTIONS[0]))
#define OPT_LINK_BASE 100

static int link_option_index(const CoreOption* option) {
	char options[1024], key[96];
	NS_linkOptions(options, sizeof(options));
	snprintf(key, sizeof(key), "%s=", option->key);
	const char* value = strstr(options, key);
	if (!value) return 0;
	value += strlen(key);
	size_t length = strcspn(value, "\n");
	for (int i = 0; i < option->count; i++)
		if (strlen(option->values[i]) == length && !strncmp(value, option->values[i], length)) return i;
	return 0;
}

static void build_option_rows(void) {
	row_count = 0;
	const CoreDef* engine = &CORE_DEFS[opt_engine];
	if (opt_core == CK_GBA && !strcmp(engine->core, "gpsp")) {
		int mask = 4;
		for (int i = 0; i < LINK_OPTION_COUNT; i++) {
			const CoreOption* option = &LINK_OPTIONS[i];
			if (!(option->systems & mask)) continue;
			Row* row = add_row(ROW_VALUE, OPT_LINK_BASE + i, option->label,
							  "Changes apply to the next session. A, Left or Right to change.");
			snprintf(row->value, sizeof(row->value), "< %s >", option->labels[link_option_index(option)]);
		}
	} else if (opt_core == CK_MGBA) {
		/* MGBA.pak itself: with it installed, sessions with another device
		 * that has it run mGBA Dual for GBA (app/engines.c). */
		bool ready = pak_status.managed && pak_status.installed && !pak_status.missing;
		if (!ready || pak_status.mismatch)
			add_row(ROW_ACTION, OPT_INSTANCED, ready ? "Reinstall MGBA.pak" : "Install MGBA.pak",
			        HINT_get("mgba.instanced.install"));
		if (pak_status.managed)
			add_row(ROW_ACTION, OPT_REMOVE, "Remove MGBA.pak", HINT_get("mgba.remove"));
	}
}

static void build_remove_rows(void) {
	const char* tag = PAK_UI[pak_kind].pak;
	row_count = 0;
	add_row(ROW_ACTION, REM_NETPLAY, "Remove from Netplay", HINT_getf("remove.netplay.%s", tag));
	add_row(ROW_ACTION, REM_DEVICE, "Remove from device", HINT_getf("remove.device.%s", tag));
	if (pak_kind == NS_PAK_DSP && pak_status.has_backup)
		add_row(ROW_ACTION, REM_BACKUP, "Restore backup", HINT_getf("remove.backup.%s", tag));
	add_row(ROW_ACTION, REM_CANCEL, "Cancel", HINT_get("remove.cancel"));
}

//////////////////////////////////////////////////////////////////////////////
// settings, debug, configuration
//////////////////////////////////////////////////////////////////////////////

static const char* const ICON_NAMES[] = { "Disabled", "Active Session", "Always" };

static void build_config_rows(void) {
	row_count = 0;
	Row* nick = add_row(ROW_SUBMENU, CONF_NICKNAME, "Nickname", HINT_get("config.nickname"));
	char shown[NS_NICK_LEN];
	NS_nickname(shown, sizeof(shown));
	snprintf(nick->value, sizeof(nick->value), "%s", shown);
	add_row(ROW_SUBMENU, CONF_CORES, "Cores", HINT_get("config.cores"));
	add_row(ROW_SUBMENU, CONF_SETTINGS, "Settings", HINT_get("config.settings"));
#ifndef NETPLAY_SPRUCE
	/* NextUI's own: what Varnish draws, and NextUI's Game Switcher. */
	add_row(ROW_SUBMENU, CONF_OVERLAY, "Overlay", "Quick Menu, the Netplay icon and the Game Switcher entry.");
#endif
	add_row(ROW_SUBMENU, CONF_DEBUG, "Debug", HINT_get("config.debug"));
	add_row(ROW_ACTION, CONF_OFF, "Turn Off Netplay", HINT_get("config.off"));
}

static const char* on_off(bool on) { return on ? "On" : "Off"; }

static void build_settings_rows(void) {
	NS_Settings* c = NS_settings();
	bool varnish = NS_varnishInstalled();
	const char* need = NS_varnishBundled() ? "needs_varnish" : "unavailable";
	row_count = 0;
	Row* r;

	(void)varnish; (void)need;

	r = add_row(ROW_VALUE, SET_HOST_PROTOCOL, "Host protocol",
	            HINT_getf("settings.host_protocol.%s",
	                      c->host_protocol == NS_PROTO_RETROARCH ? "retroarch" : "linkplay"));
	snprintf(r->value, sizeof(r->value), "%s",
	         c->host_protocol == NS_PROTO_RETROARCH ? "RetroArch" : "Linkplay");

	r = add_row(ROW_VALUE, SET_HYBRID_NETWORK, "Hybrid Network Traffic",
	            "UDP inputs and hashes with reliable TCP state. Applies to the next session.");
	snprintf(r->value, sizeof(r->value), "%s", on_off(c->hybrid_network));

	r = add_row(ROW_VALUE, SET_ROLLBACK, "Rollback",
	            HINT_getf("settings.rollback.%s", c->rollback ? "on" : "off"));
	snprintf(r->value, sizeof(r->value), "%s", on_off(c->rollback));

	r = add_row(ROW_VALUE, SET_COMPAT, "Use compatibility cores",
	            HINT_getf("settings.compat.%s", c->compatibility_cores ? "on" : "off"));
	snprintf(r->value, sizeof(r->value), "%s", on_off(c->compatibility_cores));


	{
		const char* ps_hint;
		bool ps_shown = NC_powersaveShown(&ps_hint);
		r = add_row(ROW_VALUE, SET_POWERSAVE, "Disable Wi-Fi Power Saving",
		            HINT_getf("settings.powersave.%s", ps_hint));
		snprintf(r->value, sizeof(r->value), "%s", on_off(ps_shown));
	}

	/* Only where this device can host an ad hoc network at all, and not on
	 * spruce (see NS_hotspotStart). */
#ifndef NETPLAY_SPRUCE
	if (NS_canHostAdhoc()) {
		r = add_row(ROW_VALUE, SET_ADHOC_SWITCH, "Ad Hoc Network Switch",
		            HINT_getf("settings.adhoc_switch.%s", c->adhoc_switch ? "on" : "off"));
		snprintf(r->value, sizeof(r->value), "%s", on_off(c->adhoc_switch));
	}
#endif
}

static void build_overlay_rows(void) {
	row_count = 0;
#ifndef NETPLAY_SPRUCE
	/* Varnish draws the first two; the Game Switcher is NextUI's own. */
	NS_Settings* c = NS_settings();
	bool varnish = NS_varnishInstalled();
	const char* need = NS_varnishBundled() ? "needs_varnish" : "unavailable";
	Row* r;
	r = add_row(ROW_VALUE, SET_QUICK_MENU, "Quick Menu",
	                 HINT_getf("settings.quick_menu.%s",
	                           c->quick_menu ? (c->quick_keys[0] ? "custom" : "on")
	                           : varnish ? "off" : need));
	if (c->quick_menu) {
		snprintf(r->value, sizeof(r->value), "%s", c->quick_label[0] ? c->quick_label : "START");
		r->more = true;
	} else snprintf(r->value, sizeof(r->value), "Off");

	static const char* const ICON_HINT[] = { "disabled", "session", "always" };
	r = add_row(ROW_VALUE, SET_STATUS_ICON, "Netplay Icon in NextUI",
	            HINT_getf("settings.icon.%s",
	                      c->status_icon == NS_ICON_OFF && !varnish ? need : ICON_HINT[c->status_icon]));
	snprintf(r->value, sizeof(r->value), "%s", ICON_NAMES[c->status_icon]);

	r = add_row(ROW_VALUE, SET_GAMESWITCHER, "Add Netplay to GameSwitcher",
	            HINT_getf("settings.gameswitcher.%s", c->add_gameswitcher ? "on" : "off"));
	snprintf(r->value, sizeof(r->value), "%s", on_off(c->add_gameswitcher));
#endif
}

static void build_debug_rows(void) {
	NS_Settings* c = NS_settings();
	row_count = 0;
	Row* r = add_row(ROW_VALUE, DEBUG_FORCE_COMPAT, "Force compatibility cores",
	                 HINT_getf("debug.force_compat.%s", c->force_compatibility ? "on" : "off"));
	snprintf(r->value, sizeof(r->value), "%s", on_off(c->force_compatibility));
	r = add_row(ROW_VALUE, DEBUG_VERBOSE_LOGS, "Verbose debugging logs",
	            HINT_getf("debug.verbose_logs.%s", c->verbose_logs ? "on" : "off"));
	snprintf(r->value, sizeof(r->value), "%s", on_off(c->verbose_logs));
	r = add_row(ROW_VALUE, DEBUG_SAVE_BACKUPS, "Session save backups",
	            HINT_getf("debug.save_backups.%s", c->session_save_backups ? "on" : "off"));
	snprintf(r->value, sizeof(r->value), "%s", on_off(c->session_save_backups));
	add_row(ROW_ACTION, DEBUG_CHECKS, "Run checks", HINT_get("debug.checks"));
	add_row(ROW_ACTION, DEBUG_RESTORE_WIFI, "Restore Wi-Fi", HINT_get("debug.restore_wifi"));
}

//////////////////////////////////////////////////////////////////////////////
// View Cores (SELECT in a session): one line per system with the core the
// session agreed on, link play first; GBA's link (Wireless Adapter or Link
// Cable) is the one thing the host can change here.
//////////////////////////////////////////////////////////////////////////////

#define SC_GBA_MODE 900
static int sc_sel = 0, sc_top = 0;

static const char* engine_label(const char* e) {
	static const struct { const char* id; const char* label; } L[] = {
		{ "fceumm", "FCEUmm" }, { "supafaust", "Supafaust" }, { "snes9x", "Snes9x" },
		{ "picodrive", "PicoDrive" }, { "genesis_plus_gx", "Genesis Plus GX" },
		{ "gearsystem", "Gearsystem" }, { "gearsystem-link", "Gearsystem Link" },
		{ "gambatte-dual", "Gambatte Dual" }, { "gambatte-link", "Gambatte Link" },
		{ "armgba-together", "armGBA" }, { "armgba-separate", "armGBA (Separate)" },
		{ "arqgba-together", "arqGBA" }, { "arqgba-separate", "arqGBA (Separate)" },
		{ "mgba-dual", "mGBA Dual" }, { "gpsp-plus", "gpSP Plus" }, { "gpsp-link", "gpSP" },
		{ "race-dual", "RACE" }, { "wswan-dual", "WonderSwan Dual" },
		{ "pcsx_rearmed", "PCSX reARMed" }, { "superwhizkid", "superwhizkid" },
		{ "superwhizkid-dual", "superwhizkid Dual" },
		{ "parallel_n64", "ParaLLEl N64" },
	};
	for (size_t i = 0; i < sizeof(L) / sizeof(L[0]); i++) if (!strcmp(L[i].id, e)) return L[i].label;
	return e;
}

/* engine.<SYS>= from the session, or "" (each device runs its own core). */
/* The session's engine for a system: its name, "-" when no core every device
 * can run (engine_none: its games play offline), "" when nothing was agreed
 * (a peer from before engines: each device's own core). */
static void session_engine(const char* sys, char* out, size_t cap) {
	char path[512], line[160], want[32], none[40];
	out[0] = '\0';
	snprintf(path, sizeof(path), "%s/session", NS_statePath());
	snprintf(want, sizeof(want), "engine.%s=", sys);
	snprintf(none, sizeof(none), "engine_none.%s=1", sys);
	FILE* f = fopen(path, "r");
	while (f && fgets(line, sizeof(line), f)) {
		line[strcspn(line, "\r\n")] = '\0';
		if (!strncmp(line, want, strlen(want))) snprintf(out, cap, "%s", line + strlen(want));
		else if (!strcmp(line, none)) snprintf(out, cap, "-");
	}
	if (f) fclose(f);
}

static const char* const SC_HINT_CORE = "Every device in this session runs this core.";
static const char* const SC_HINT_OWN = "No core in common: each device plays with its own.";
static const char* const SC_HINT_OFFLINE = "No core every device can run: games play offline.";

static void sc_system_row(const char* label, const char* const* systems, int n) {
	char first[32], e[32];
	session_engine(systems[0], first, sizeof(first));
	bool same = true;
	for (int i = 1; i < n; i++) {
		session_engine(systems[i], e, sizeof(e));
		if (strcmp(e, first)) same = false;
	}
	for (int i = 0; i < (same ? 1 : n); i++) {
		session_engine(systems[i], e, sizeof(e));
		bool offline = !strcmp(e, "-");
		Row* r = add_row(ROW_VALUE, 0, same ? label : systems[i],
		                 offline ? SC_HINT_OFFLINE : e[0] ? SC_HINT_CORE : SC_HINT_OWN);
		snprintf(r->value, sizeof(r->value), "%s", offline ? "Offline" : e[0] ? engine_label(e) : "Own core");
		r->dim = offline || !e[0];
		r->small = true;   /* one line per system: more of them on a 480-line screen */
	}
}

/* Whether the session's GBA link is wireless, and whether the GBA engine and
 * the session (every device understood the choice) let it change. */
static bool sc_gba_wireless(bool* changeable) {
	char engine[32], port[16];
	session_engine("GBA", engine, sizeof(engine));
	bool adapter_core = !strncmp(engine, "armgba", 6) || !strncmp(engine, "arqgba", 6) ||
	                    !strncmp(engine, "gpsp-", 5);
	bool agreed = NS_sessionLinkOption("gba_link_port", port, sizeof(port));
	*changeable = adapter_core && agreed;
	if (!adapter_core) return false;
	if (agreed) return !strcmp(port, "wireless");
	/* A device from before the choice: what the core was agreed to do. */
	return NS_sessionLinkOption("armgba_link_port", port, sizeof(port)) && !strcmp(port, "wireless");
}

/* A guest whose session gained or lost players since it last synced has not
 * heard the host decide the cores again: ask before showing them. */
static void sc_refresh(void) {
	NS_SessionInfo info;
	if (!NS_sessionInfo(&info) || info.role != NS_ROLE_CLIENT || info.player_count < 2 || !info.host[0]) return;
	char path[512], line[96];
	int agreed = 2;
	snprintf(path, sizeof(path), "%s/session", NS_statePath());
	FILE* f = fopen(path, "r");
	while (f && fgets(line, sizeof(line), f)) sscanf(line, "players=%d", &agreed);
	if (f) fclose(f);
	if (agreed == info.player_count) return;
	char err[128] = "";
	if (NS_compatSync(info.host, err, sizeof(err)) < 0)
		snprintf(status, sizeof(status), "Could not check the cores with the host: %s", err);
}

static void build_session_core_rows(void) {
	row_count = 0;
	NS_SessionInfo info;
	bool host = NS_sessionInfo(&info) && info.role == NS_ROLE_HOST;
	add_row(ROW_HEADING, 0, "Link Play", NULL)->small = true;
	static const char* const GB[] = { "GB", "GBC" }, *const GG[] = { "GG" }, *const NGP[] = { "NGP", "NGPC" },
	                         *const WS[] = { "WS", "WSC" }, *const GBA[] = { "GBA" }, *const GAM[] = { "GAMATE" };
	sc_system_row("GB/GBC", GB, 2);
	sc_system_row("GBA", GBA, 1);
	char engine[32];
	session_engine("GBA", engine, sizeof(engine));
	if (engine[0]) {
		bool changeable;
		bool wireless = sc_gba_wireless(&changeable);
		const char* hint = !changeable ? (!strcmp(engine, "mgba-dual") ? "mGBA Dual links by cable only."
		                                  : "A device in this session cannot change the GBA link.")
		                 : host ? "Games that use the Wireless Adapter play over it; the rest link by cable. From the next game."
		                        : "The host chooses the GBA link.";
		Row* r = add_row(ROW_VALUE, SC_GBA_MODE, "Mode", hint);
		r->indent = true;
		r->small = true;
		const char* v = wireless ? "Wireless Adapter" : "Link Cable";
		if (changeable && host) snprintf(r->value, sizeof(r->value), "< %s >", v);
		else snprintf(r->value, sizeof(r->value), "%s", v);
		r->dim = !(changeable && host);
	}
	sc_system_row("Game Gear", GG, 1);
	sc_system_row("NGP/NGPC", NGP, 2);
	sc_system_row("WS/WSC", WS, 2);
	sc_system_row("Gamate", GAM, 1);
	add_row(ROW_HEADING, 0, "Shared Screen", NULL)->small = true;
	static const char* const FC[] = { "FC", "FDS" }, *const SFC[] = { "SFC" }, *const MD[] = { "MD" },
	                         *const CD[] = { "SEGACD", "32X" }, *const MS[] = { "MS" }, *const PS[] = { "PS" },
	                         *const N64[] = { "N64" };
	sc_system_row("NES/FC", FC, 2);
	sc_system_row("SNES/SFC", SFC, 1);
	sc_system_row("Genesis/MD", MD, 1);
	sc_system_row("Sega CD/32X", CD, 2);
	sc_system_row("Master System", MS, 1);
	sc_system_row("PlayStation", PS, 1);
	sc_system_row("Nintendo 64", N64, 1);
}

static void build_menu_rows(void) {
	row_count = 0;
	add_row(ROW_ACTION, MENU_HOST, "Host", HINT_get("menu.host"));
	add_row(ROW_ACTION, MENU_JOIN, "Join", HINT_get("menu.join"));
	add_row(ROW_ACTION, MENU_CONFIG, "Configuration", HINT_get("menu.config"));
}

/* The rows of the screen being shown, for drawing and for input alike. */
static void build_rows(void) {
	row_count = 0;
	switch (screen) {
	case SCREEN_MENU:         build_menu_rows(); break;
	case SCREEN_CONFIG:       build_config_rows(); break;
	case SCREEN_CORE_LIST:    build_core_rows(); break;
	case SCREEN_CORE_OPTIONS: build_option_rows(); break;
	case SCREEN_SETTINGS:     build_settings_rows(); break;
	case SCREEN_DEBUG:        build_debug_rows(); break;
	case SCREEN_OVERLAY:      build_overlay_rows(); break;
	case SCREEN_SESSION_CORES: build_session_core_rows(); break;
	case SCREEN_PAK_REMOVE:   build_remove_rows(); break;
	default: break;
	}
}

static int draw_footer(SDL_Surface* s, int sel, int y) {
	y += SCALE1(2);
	if (sel >= 0 && sel < row_count && rows[sel].hint[0])
		y = draw_hint(s, rows[sel].hint, y, 2);
	if (status[0]) y = draw_wrapped(s, status, y, COLOR_GRAY, 1);
	return y;
}

/* Steps a list selection, wrapping, with held-button repeat. */
static bool step_sel(int* sel, int n) {
	if (n <= 0) return false;
	if (PAD_justRepeated(BTN_UP))   { *sel = (*sel + n - 1) % n; return true; }
	if (PAD_justRepeated(BTN_DOWN)) { *sel = (*sel + 1) % n; return true; }
	if (*sel >= n) { *sel = n - 1; return true; }
	return false;
}

//////////////////////////////////////////////////////////////////////////////
// quick menu buttons
//
// Held, then released: whatever was held at once is the combination. The
// screen ignores the buttons it is capturing, so A and B mean something only
// once a combination is on screen; MENU, which can never be part of one, backs
// out.
//////////////////////////////////////////////////////////////////////////////

typedef enum { CS_WAIT_RELEASE, CS_CAPTURE, CS_CONFIRM } ChordStep;
static ChordStep chord_step;
static int  chord_codes[8];
static int  chord_code_count;
static uint32_t chord_mask;
static bool chord_axis;
static const char* chord_note = "";   /* why the last one was refused */
static char chord_label[32];

static const struct { int btn; const char* name; } CHORD_BUTTONS[] = {
	{ BTN_SELECT, "SELECT" }, { BTN_START, "START" },
	{ BTN_L1, "L1" }, { BTN_R1, "R1" }, { BTN_L2, "L2" }, { BTN_R2, "R2" },
	{ BTN_L3, "L3" }, { BTN_R3, "R3" },
	{ BTN_X, "X" }, { BTN_Y, "Y" }, { BTN_A, "A" }, { BTN_B, "B" },
	{ BTN_DPAD_UP, "UP" }, { BTN_DPAD_DOWN, "DOWN" }, { BTN_DPAD_LEFT, "LEFT" }, { BTN_DPAD_RIGHT, "RIGHT" },
	{ BTN_MENU, "MENU" }, { BTN_POWER, "POWER" }, { BTN_PLUS, "VOL+" }, { BTN_MINUS, "VOL-" },
};
#define CHORD_BUTTON_COUNT (int)(sizeof(CHORD_BUTTONS) / sizeof(CHORD_BUTTONS[0]))

static void open_chord(void) {
	CHORD_open();
	chord_step = CS_WAIT_RELEASE;
	chord_note = "";
	chord_code_count = 0;
	chord_mask = 0;
	chord_axis = false;
	screen = SCREEN_CHORD;
}

static void close_chord(void) {
	CHORD_close();
	screen = SCREEN_OVERLAY;
}

/* What the combination held is, or why it cannot be one (NULL if fine). */
static const char* chord_verdict(void) {
	int buttons = 0;
	bool only_nav = true;
	for (int i = 0; i < CHORD_BUTTON_COUNT; i++) {
		if (!(chord_mask & CHORD_BUTTONS[i].btn)) continue;
		buttons++;
		if (CHORD_BUTTONS[i].btn & (BTN_MENU | BTN_POWER | BTN_PLUS | BTN_MINUS))
			return HINT_get("chord.refused_system");
		if (!(CHORD_BUTTONS[i].btn & (BTN_A | BTN_B | BTN_DPAD_UP | BTN_DPAD_DOWN |
		                              BTN_DPAD_LEFT | BTN_DPAD_RIGHT)))
			only_nav = false;
	}
	for (int i = 0; i < chord_code_count; i++)
		if (CHORD_isSystemKey(chord_codes[i])) return HINT_get("chord.refused_system");
	if (chord_axis || buttons > chord_code_count || buttons == 0) return HINT_get("chord.refused_axis");
	if (buttons > 3) return HINT_get("chord.refused_many");
	if (buttons == 1 && only_nav) return HINT_get("chord.refused_single");
	return NULL;
}

static void chord_tick(void) {
	CHORD_poll();
	int codes[8];
	int n = CHORD_held(codes, 8);
	bool axis = CHORD_axisHeld();
	uint32_t mask = 0;
	for (int i = 0; i < CHORD_BUTTON_COUNT; i++)
		if (PAD_isPressed(CHORD_BUTTONS[i].btn)) mask |= CHORD_BUTTONS[i].btn;
	bool any = n || axis || mask;

	switch (chord_step) {
	case CS_WAIT_RELEASE:
		if (!any) chord_step = CS_CAPTURE;
		break;
	case CS_CAPTURE:
		if (any) {
			for (int i = 0; i < n; i++) {
				bool seen = false;
				for (int j = 0; j < chord_code_count; j++) seen = seen || chord_codes[j] == codes[i];
				if (!seen && chord_code_count < 8) chord_codes[chord_code_count++] = codes[i];
			}
			chord_mask |= mask;
			chord_axis = chord_axis || axis;
		} else if (chord_mask || chord_code_count || chord_axis) {
			if (chord_mask == BTN_MENU) { close_chord(); break; }   /* MENU alone backs out */
			const char* why = chord_verdict();
			if (why) {
				chord_note = why;
			} else {
				chord_label[0] = '\0';
				for (int i = 0; i < CHORD_BUTTON_COUNT; i++) {
					if (!(chord_mask & CHORD_BUTTONS[i].btn)) continue;
					if (chord_label[0]) strncat(chord_label, "+", sizeof(chord_label) - strlen(chord_label) - 1);
					strncat(chord_label, CHORD_BUTTONS[i].name, sizeof(chord_label) - strlen(chord_label) - 1);
				}
				chord_note = "";
				chord_step = CS_CONFIRM;
			}
			if (chord_step != CS_CONFIRM) {
				chord_code_count = 0;
				chord_mask = 0;
				chord_axis = false;
			}
		}
		break;
	case CS_CONFIRM:
		if (PAD_justPressed(BTN_A)) {
			NS_Settings* c = NS_settings();
			if (!strcmp(chord_label, "START")) {
				/* START is the default, kept per platform by the quick menu itself. */
				c->quick_keys[0] = c->quick_label[0] = '\0';
			} else {
				char keys[32] = "";
				for (int i = 0; i < chord_code_count; i++) {
					char one[12];
					snprintf(one, sizeof(one), "%s%d", i ? "," : "", chord_codes[i]);
					strncat(keys, one, sizeof(keys) - strlen(keys) - 1);
				}
				snprintf(c->quick_keys, sizeof(c->quick_keys), "%s", keys);
				snprintf(c->quick_label, sizeof(c->quick_label), "%s", chord_label);
			}
			NS_settingsSave(); cores_fresh = false;
			snprintf(status, sizeof(status), "The quick menu opens with %s.", chord_label);
			close_chord();
		} else if (PAD_justPressed(BTN_B)) {
			chord_step = CS_WAIT_RELEASE;
			chord_code_count = 0;
			chord_mask = 0;
			chord_axis = false;
		}
		break;
	}
}

//////////////////////////////////////////////////////////////////////////////
// wifi status
//
// Polled, not read per frame: PLAT_wifiConnection shells out to wpa_cli, ip
// and iw, which is far too expensive to do at render rate.
//////////////////////////////////////////////////////////////////////////////

static char wifi_ssid[SSID_MAX] = "";
static int  wifi_rssi = 0;
static bool wifi_up = false;
static uint32_t wifi_checked_ms = 0;

#define WIFI_POLL_MS 5000

static void wifi_poll(bool force) {
	uint32_t now = SDL_GetTicks();
	if (!force && wifi_checked_ms && now - wifi_checked_ms < WIFI_POLL_MS) return;
	wifi_checked_ms = now;

	struct WIFI_connection c;
	memset(&c, 0, sizeof(c));
#ifdef NETPLAY_SPRUCE
	/* NextUI's reader asks a supplicant socket path spruce does not use. */
	c.valid = NS_wifiSSID(c.ssid, sizeof(c.ssid));
	if (c.valid) NS_localIP(c.ip, sizeof(c.ip));
#else
	PLAT_wifiConnection(&c);
#endif

	wifi_up = c.valid && c.ssid[0];
	wifi_rssi = c.rssi;
	snprintf(wifi_ssid, sizeof(wifi_ssid), "%s", wifi_up ? c.ssid : "not connected");
	if (c.valid && c.ip[0]) snprintf(local_ip, sizeof(local_ip), "%s", c.ip);
}

/* SSID plus what it means for us: the address a peer would dial. */
static int draw_wifi_line(SDL_Surface* s, int y) {
	char line[160];
	if (wifi_up && wifi_rssi) snprintf(line, sizeof(line), "%s  (%d dBm)  -  %s", wifi_ssid, wifi_rssi, local_ip);
	else if (wifi_up) snprintf(line, sizeof(line), "%s  -  %s", wifi_ssid, local_ip);
	else         snprintf(line, sizeof(line), "WiFi: %s", wifi_ssid);
	y = draw_line(s, line, y, COLOR_GRAY, true);
	if (can_cable) {
		char detail[96];
		const char* state = NS_cableState(detail, sizeof(detail));
		if (strcmp(state, "off")) {
			if (!strcmp(state, "linked"))  snprintf(line, sizeof(line), "USB cable: linked");
			else if (!strcmp(state, "failed")) snprintf(line, sizeof(line), "USB cable failed: %s", detail);
			else snprintf(line, sizeof(line), "USB cable: waiting for the other device");
			y = draw_wrapped(s, line, y, COLOR_GRAY, 2);
		}
	}
	return y;
}

/* Joining blocks for up to a minute inside NS_hotspotJoin. Without a frame in
 * between, the device looks hung at exactly the moment the user is most likely
 * to power-cycle it. The callback lets us draw one per second. */
static SDL_Surface* progress_surface;

/* What the spinner is currently for. Joining is not the only slow operation:
 * ending a session puts the client stack back, which is the same work in
 * reverse and just as slow, and it used to run with nothing on screen at all. */
static const char* progress_title = "Joining";
static const char* progress_note  = "This can take up to a minute.";

static void set_progress(const char* title, const char* note) {
	progress_title = title;
	progress_note  = note;
}

static void turn_off_now(void) {
	set_progress("Turning off", "Putting WiFi back.");
	NS_disarm();
	set_progress("Joining", "This can take up to a minute.");
	NS_announceStop();
	NS_hotspotStop();
	hosting_hotspot = 0;
	snprintf(status, sizeof(status), "Netplay off. Launches are stock again.");
	screen = SCREEN_MENU;
}

/* Turning Netplay off offers each managed pak's restore in turn, from `from`
 * on, then turns off. A status that cannot be read stops the chain rather than
 * guessing, as the mGBA-only version did. */
static void turn_off_from(NS_ManagedPak from) {
	for (int k = from; k < NS_PAK_COUNT; k++) {
		/* Not gated on NS_pakAvailable: a card shared between platforms can
		 * hold another platform's managed install, and status reads that. */
		if (!NS_pakStatus((NS_ManagedPak)k, &pak_status)) {
			snprintf(status, sizeof(status), "Could not check %s status - try again.", PAK_UI[k].name);
			screen = SCREEN_CONFIG;
			return;
		}
		if (!pak_status.managed) continue;
		pak_kind = (NS_ManagedPak)k;
		restore_choice[0] = restore_choice[1] = restore_choice[2] = true;
		restore_sel = 0;
		restore_then_off = true;
		pak_return = SCREEN_CONFIG;
		screen = SCREEN_PAK_RESTORE;
		return;
	}
	turn_off_now();
}

static void pak_done(void) {
	cores_fresh = false;
	if (pak_return == SCREEN_CORE_OPTIONS) NS_pakStatus(pak_kind, &pak_status);
	screen = pak_return;
}

/* After a restore screen is done with: the setting it governs follows the pak. */
static void pak_restore_done(bool pak_restored) {
	if (!restore_then_off || pak_restored) {
		if (pak_kind == NS_PAK_MGBA) set_instanced(1, false);
		else if (pak_kind == NS_PAK_DSP) { NS_settings()->dsperate = false; NS_settingsSave(); cores_fresh = false; }
		else { NS_settings()->drastic = false; NS_settingsSave(); cores_fresh = false; }
	}
	if (restore_then_off) turn_off_from((NS_ManagedPak)(pak_kind + 1));
	else pak_done();
}

/* B on a restore screen cancels, as its button says: when turning Netplay off
 * that means not turning it off at all. "Keep installed" is how to go on
 * without restoring one pak. */
static void cancel_restore(void) {
	if (restore_then_off) {
		restore_then_off = false;
		snprintf(status, sizeof(status), "Netplay is still on.");
		screen = SCREEN_CONFIG;
	} else pak_done();
}

/* A on a DS row: set it up for Netplay, or offer to take it out. */
static void ds_row_action(NS_ManagedPak k, const CoreState* st) {
	pak_kind = k;
	pak_return = SCREEN_CORE_LIST;
	if (!st->pak_ok) {
		snprintf(status, sizeof(status), "Could not check %s.pak - try again.", PAK_UI[k].pak);
		return;
	}
	pak_status = st->pak;
	if (st->mark == MARK_CHECK) {
		remove_sel = remove_top = 0;
		screen = SCREEN_PAK_REMOVE;
		return;
	}
	if (k == NS_PAK_DSP) {
		/* Netplay's own DSP.pak, or an upstream one that can hold a session,
		 * only switched off: switch it back on. */
		if (((pak_status.managed && !pak_status.mismatch) || pak_status.upstream) &&
		    pak_status.installed && !pak_status.missing) {
			NS_settings()->dsperate = true;
			NS_settingsSave(); cores_fresh = false;
			snprintf(status, sizeof(status), "DSperate plays over Netplay again.");
			cores_fresh = false;
			return;
		}
	} else if (pak_status.base_installed && pak_status.unsupported) {
		snprintf(status, sizeof(status), "This NDS.pak's DraStic build is not supported.");
		return;
	} else if (!pak_status.base_installed && !pak_status.base_bundled) {
		snprintf(status, sizeof(status), "Install NDS from the Pak Store first.");
		return;
	}
	prompt_sel = 0;
	screen = SCREEN_PAK_INSTALL;
}

static void draw_progress(const char* stage, int step, int steps);

static void run_pak_install(void) {
	char title[48];
	snprintf(title, sizeof(title), "Installing %s", PAK_UI[pak_kind].name);
	set_progress(title, pak_kind == NS_PAK_NDS && !pak_status.base_installed
	                    ? "Copying NDS.pak. This takes a minute."
	                    : "Backing up files and verifying builds.");
	draw_progress("Installing", 1, 1);
	if (NS_pakInstall(pak_kind, status, sizeof(status))) {
		if (pak_kind == NS_PAK_MGBA) {
			set_instanced(1, true);
			snprintf(status, sizeof(status), "Instanced mGBA installed.");
		} else if (pak_kind == NS_PAK_DSP) {
			NS_settings()->dsperate = true;
			NS_settingsSave(); cores_fresh = false;
			snprintf(status, sizeof(status), "DSperate installed.");
		} else {
			NS_settings()->drastic = true;
			NS_settingsSave(); cores_fresh = false;
			snprintf(status, sizeof(status), pak_status.base_installed
			         ? "DS local wireless added to NDS.pak." : "NDS.pak installed with local wireless.");
		}
	}
	set_progress("Joining", "This can take up to a minute.");
	pak_done();
}

static void draw_progress(const char* stage, int step, int steps) {
	static const char* SPINNER[] = { "|", "/", "-", "\\" };
	static int tick;

	if (!progress_surface) return;

	SDL_Surface* s = progress_surface;
	GFX_clear(s);
	hw_group_w = GFX_blitHardwareGroup(s, 0);
	draw_title(s, progress_title);

	int y = CONTENT_Y;
	char line[128];
	snprintf(line, sizeof(line), "%s %s", SPINNER[tick++ % 4], stage);
	y = draw_line(s, line, y, COLOR_WHITE, false);
	y += SCALE1(6);
	/* Used to name NS_ADHOC_SSID, which is the legacy fixed name and not what
	 * a generated netplay-XXXX session is actually called. */
	snprintf(line, sizeof(line), "step %d of %d", step, steps);
	y = draw_line(s, line, y, COLOR_GRAY, true);
	draw_line(s, progress_note, y, COLOR_GRAY, true);

	GFX_flip(s);
}

/* A centred-ish two-choice prompt's rows: Continue / Cancel and the like. */
static int draw_choice(SDL_Surface* s, int y, const char* a, const char* b, int sel) {
	Row r = { .kind = ROW_ACTION };
	snprintf(r.label, sizeof(r.label), "%s", a);
	y = draw_two_col(s, &r, y, sel == 0);
	snprintf(r.label, sizeof(r.label), "%s", b);
	return draw_two_col(s, &r, y, sel == 1);
}

/* The platform's own reading of the WiFi signal (the status bar's icon), where
 * this NextUI build has it. */
#pragma weak PLAT_connectionStrength
static int wifi_asset(void) {
	int strength;
	if (PLAT_connectionStrength) strength = PLAT_connectionStrength();
	else strength = !wifi_up ? SIGNAL_STRENGTH_OFF : wifi_rssi >= -60 ? SIGNAL_STRENGTH_HIGH
	              : wifi_rssi >= -70 ? SIGNAL_STRENGTH_MED : SIGNAL_STRENGTH_LOW;
	return strength == SIGNAL_STRENGTH_HIGH ? ASSET_WIFI : strength == SIGNAL_STRENGTH_MED ? ASSET_WIFI_MED
	     : strength == SIGNAL_STRENGTH_LOW ? ASSET_WIFI_LOW : ASSET_WIFI_OFF;
}

/* One line of the status column: the small font, the tiny one when the
 * small does not fit (640-wide screens), cut with "..." past that. */
static int status_line(SDL_Surface* s, const char* text, int x, int w, int y, SDL_Color color) {
	TTF_Font* f = text_w(font.small, text) <= w ? font.small : font.tiny;
	char cut[160];
	snprintf(cut, sizeof(cut), "%s", text);
	for (size_t n = strlen(cut); text_w(f, cut) > w && n > 4; n--) snprintf(cut + n - 4, 4, "...");
	int h = TTF_FontHeight(font.small);
	blit_text(s, f, cut, x, y + h / 2, color);
	return y + h + SCALE1(2);
}

/* This device's address on the ad hoc network (10.0.0.x), "" when it has
 * none: the H700 has one radio, so its house WiFi name and address are gone
 * while it is on the ad hoc network, and a two-radio device's are beside the
 * point. */
static void adhoc_address(char* out, size_t cap) {
	out[0] = '\0';
	struct ifaddrs* list = NULL;
	if (getifaddrs(&list) != 0) return;
	for (struct ifaddrs* a = list; a; a = a->ifa_next) {
		if (!a->ifa_addr || a->ifa_addr->sa_family != AF_INET) continue;
		char ip[INET_ADDRSTRLEN];
		inet_ntop(AF_INET, &((struct sockaddr_in*)a->ifa_addr)->sin_addr, ip, sizeof(ip));
		if (!strncmp(ip, "10.0.0.", 7)) { snprintf(out, cap, "%s", ip); break; }
	}
	freeifaddrs(list);
}

/* The status column, on the right of the main screen with or without a
 * session: the network (WiFi with the platform's signal icon, the ad hoc
 * network, or the internet room), this device's address, then in a session
 * every player, p1 the host - and an internet room's password while its
 * guest has yet to come. Returns the y below. */
static int draw_status_column(SDL_Surface* s, const NS_SessionInfo* session, int rx, int rw, int y) {
	char line[160];
	char inet_room[8], inet_pass[16];
	bool inet = session && session_inet_code(inet_room, inet_pass);
	bool adhoc = session && session->network[0];
	bool host = session && session->role == NS_ROLE_HOST;
	bool linked = session && !strcmp(session->link, "connected");
	bool joined = linked || (session && (!strcmp(session->link, "left") || !strcmp(session->link, "lost")));

	if (inet) snprintf(line, sizeof(line), "Internet room %s", inet_room);
	else if (adhoc) snprintf(line, sizeof(line), "Ad hoc: %s", session->network);
	else snprintf(line, sizeof(line), "%s", wifi_up ? wifi_ssid : "WiFi: not connected");
	y = status_line(s, line, rx, rw, y, COLOR_WHITE);

	if (adhoc) {
		char ip[INET_ADDRSTRLEN];
		adhoc_address(ip, sizeof(ip));
		if (ip[0]) y = status_line(s, ip, rx, rw, y, COLOR_GRAY);
	} else if (inet && linked && !host) {
		snprintf(line, sizeof(line), "%s, %d ms", !strcmp(session->link_route, "relay") ? "Relayed" : "Direct",
		         session->link_rtt_ms);
		y = status_line(s, line, rx, rw, y, COLOR_GRAY);
	} else if (wifi_up) {
		int asset = wifi_asset();
		SDL_Rect r;
		GFX_assetRect(asset, &r);
		int h = TTF_FontHeight(font.small);
		GFX_blitAssetColor(asset, NULL, s, &(SDL_Rect){rx, y + (h - r.h) / 2, 0, 0}, THEME_COLOR6);
		int ix = rx + r.w + SCALE1(4);
		y = status_line(s, local_ip, ix, rw - (ix - rx), y, COLOR_GRAY);
	}
	if (can_cable) {
		char detail[96];
		const char* state = NS_cableState(detail, sizeof(detail));
		if (!strcmp(state, "linked")) y = status_line(s, "USB cable: linked", rx, rw, y, COLOR_GRAY);
		else if (!strcmp(state, "failed")) y = status_line(s, "USB cable failed", rx, rw, y, COLOR_GRAY);
		else if (strcmp(state, "off")) y = status_line(s, "USB cable: waiting", rx, rw, y, COLOR_GRAY);
	}
	if (!session) return y;

	/* An internet room's password, read out to the guest: two rows of four
	 * button symbols, until the guest is in. */
	if (inet && host && !joined) {
		y = status_line(s, "Password", rx, rw, y + SCALE1(4), COLOR_GRAY);
		int b = SCALE1(BUTTON_SIZE), gap = SCALE1(4);
		for (int row = 0; row < 2; row++) {
			for (int i = 0; i < 4; i++)
				if (inet_pass[row * 4 + i]) draw_symbol(s, inet_pass[row * 4 + i], rx + i * (b + gap), y);
			y += b + gap;
		}
	}

	y += SCALE1(6);
	if (session->player_count > 0) {
		for (int seat = 1; seat <= 4; seat++) {
			const char* nick = session->player[seat - 1].nick;
			const char* state = session->player[seat - 1].state;
			if (!nick[0]) continue;
			bool here = !strcmp(state, "host") || !strcmp(state, "connected");
			snprintf(line, sizeof(line), "P%d  %s%s%s", seat, nick, seat == session->you ? " (you)" : "",
			         !strcmp(state, "lost") ? " - reconnecting" : !strcmp(state, "left") ? " - left" : "");
			y = status_line(s, line, rx, rw, y, here ? COLOR_WHITE : COLOR_GRAY);
		}
	} else if (!host && session->peer_nick[0]) {
		/* A host from before the player list: it and this device. */
		snprintf(line, sizeof(line), "P1  %s", session->peer_nick);
		y = status_line(s, line, rx, rw, y, COLOR_WHITE);
		y = status_line(s, "P2  (you)", rx, rw, y, COLOR_WHITE);
	}
	if (host && session->player_count <= 1)
		y = status_line(s, inet && !joined ? "Waiting for a guest" : "Waiting for players...", rx, rw, y, COLOR_GRAY);
	return y;
}

/* The two columns of the main screen. */
static void column_geometry(SDL_Surface* s, int* x, int* lw, int* rx, int* rw) {
	*x = SCALE1(PADDING + BUTTON_PADDING);
	int split = s->w * 11 / 20;
	*lw = split - *x - SCALE1(BUTTON_PADDING);
	*rx = split + SCALE1(BUTTON_PADDING);
	*rw = s->w - SCALE1(PADDING + BUTTON_PADDING) - *rx;
}

/* Configuration at the bottom of the left column, the status line over it
 * (no lower than `above`). */
static void draw_config_bottom(SDL_Surface* s, int bottom, int x, int lw, int above, bool selected) {
	Row conf = { .kind = ROW_ACTION };
	snprintf(conf.label, sizeof(conf.label), "Configuration");
	int conf_y = bottom - SCALE1(PILL_SIZE);
	if (status[0]) {
		int lines = 0;
		wrap_in(s, font.small, status, x, lw, 0, COLOR_GRAY, 2, &lines);
		int sy = conf_y - SCALE1(4) - lines * (TTF_FontHeight(font.small) + SCALE1(2));
		if (sy >= above) wrap_in(s, font.small, status, x, lw, sy, COLOR_GRAY, 2, NULL);
	}
	draw_two_col(s, &conf, conf_y, selected);
}

/* The armed session: what this device is doing on the left (Hosting or
 * Joined, then Configuration at the bottom), the status on the right. */
static void draw_session(SDL_Surface* s, const NS_SessionInfo* session, int bottom) {
	int x, lw, rx, rw;
	column_geometry(s, &x, &lw, &rx, &rw);
	bool host = session->role == NS_ROLE_HOST;
	char inet_room[8], inet_pass[16];
	bool inet = session_inet_code(inet_room, inet_pass);
	bool linked = !strcmp(session->link, "connected");
	bool joined = linked || !strcmp(session->link, "left") || !strcmp(session->link, "lost");

	int y = CONTENT_Y;
	y = wrap_in(s, font.large, host ? "Hosting" : "Joined", x, lw, y, COLOR_WHITE, 1, NULL);
	if (inet) y = wrap_in(s, font.small, "over the Internet", x, lw, y, COLOR_GRAY, 1, NULL);
	if (!host && !linked && !inet && !joined)
		y = wrap_in(s, font.small, "Connecting to the host...", x, lw, y, COLOR_GRAY, 2, NULL);
	if (!session->broker_running && host)
		y = wrap_in(s, font.small, "Host broker is not running.", x, lw, y, COLOR_GRAY, 2, NULL);
	draw_status_column(s, session, rx, rw, CONTENT_Y);
	draw_config_bottom(s, bottom, x, lw, y, true);
}

static void render(SDL_Surface* s) {
	GFX_clear(s);

	/* Battery and the WiFi signal icon, in the standard top-right position. */
	hw_group_w = GFX_blitHardwareGroup(s, 0);
	build_rows();

	switch (screen) {
	case SCREEN_ONBOARDING: {
		const OB_Page* page = OB_page(onboarding_page);
		if (!page) break;
		draw_title(s, page->title);
		int y = CONTENT_Y;
		if (onboarding_image_page != onboarding_page) {
			if (onboarding_image) SDL_FreeSurface(onboarding_image);
			onboarding_image = NULL;
			onboarding_image_page = onboarding_page;
			char path[512];
			if (onboarding_image_path(page->image, path, sizeof(path))) onboarding_image = IMG_Load(path);
		}
		if (onboarding_image) {
			int maxw = s->w - SCALE1(PADDING * 2 + BUTTON_PADDING * 2);
			int maxh = page->setting[0] ? s->h / 4 : s->h / 3;
			int w = onboarding_image->w, h = onboarding_image->h;
			if (w > maxw) { h = h * maxw / w; w = maxw; }
			if (h > maxh) { w = w * maxh / h; h = maxh; }
			SDL_Rect dst = {(s->w - w) / 2, y, w, h};
#ifdef USE_SDL2
			SDL_BlitScaled(onboarding_image, NULL, s, &dst);
#else
			SDL_SoftStretch(onboarding_image, NULL, s, &dst);
#endif
			y += h + SCALE1(6);
		}
		if (page->description[0]) y = draw_wrapped(s, page->description, y, COLOR_WHITE,
			page->setting[0] ? 3 : 6);
		if (page->setting[0]) {
			y += SCALE1(3);
			int bottom = s->h - SCALE1(PADDING + PILL_SIZE * 2 + 4);
			int visible = (bottom - y) / SCALE1(PILL_SIZE);
			if (visible < 1) visible = 1;
			int first = onboarding_choice[onboarding_page] - visible + 1;
			if (first < 0) first = 0;
			if (first > page->option_count - visible) first = page->option_count - visible;
			if (first < 0) first = 0;
			for (int i = first; i < page->option_count && i < first + visible; i++) {
				Row row = {.kind = ROW_ACTION};
				snprintf(row.label, sizeof(row.label), "%s", page->options[i].label);
				y = draw_two_col(s, &row, y, onboarding_choice[onboarding_page] == i);
			}
		}
		char progress[40];
		snprintf(progress, sizeof(progress), "%d / %d", onboarding_page + 1, OB_count());
		draw_line(s, progress, s->h - SCALE1(PADDING + PILL_SIZE * 2), COLOR_GRAY, true);
		GFX_blitButtonGroup((char*[]){"B", "BACK", "A", onboarding_page == OB_count()-1 ? "FINISH" : "NEXT", NULL}, 1, s, 1);
		break;
	}
	case SCREEN_MENU: {
		NS_SessionInfo session;
		bool armed = NS_sessionInfo(&session);
		/* The lowest a row or line may reach: the top of the button bar. */
		int bottom = s->h - SCALE1(PADDING + PILL_SIZE) - SCALE1(4);
		int small_h = TTF_FontHeight(font.small) + SCALE1(2);
		draw_title(s, quick_mode ? "Netplay Quick" : "Netplay");
		int y = CONTENT_Y;
		if (armed) {
			draw_session(s, &session, bottom);
		} else {
			/* Host and Join on the left with the hint under them,
			 * Configuration at the bottom; the network on the right. */
			int x, lw, rx, rw;
			column_geometry(s, &x, &lw, &rx, &rw);
			y = draw_two_col(s, &rows[MENU_HOST], y, menu_sel == MENU_HOST);
			y = draw_two_col(s, &rows[MENU_JOIN], y, menu_sel == MENU_JOIN);
			y += SCALE1(4);
			if (!status[0] && menu_sel != MENU_CONFIG && rows[menu_sel].hint[0])
				y = wrap_in(s, font.tiny, rows[menu_sel].hint, x, lw, y, COLOR_GRAY, 4, NULL);
			draw_status_column(s, NULL, rx, rw, CONTENT_Y);
			draw_config_bottom(s, bottom, x, lw, y, menu_sel == MENU_CONFIG);
			(void)small_h;
		}
		/* A guest leaves; only the host ends the session for everyone. Four
		 * pairs do not fit a 640-wide screen: in a session A goes without a
		 * hint (Configuration, the one row, is shown selected). */
		if (armed) {
			GFX_blitButtonGroup((char*[]){"SELECT", "CORES", "X",
			                              session.role == NS_ROLE_HOST ? "END SESSION" : "LEAVE", NULL}, 0, s, 0);
			GFX_blitButtonGroup((char*[]){"B", "EXIT", NULL}, 1, s, 1);
		} else {
			GFX_blitButtonGroup((char*[]){"B", "EXIT", "A", "SELECT", NULL}, 1, s, 1);
		}
		break;
	}
	case SCREEN_HOST_MENU: {
		draw_title(s, "Host");
		int y = CONTENT_Y;
		int items[HOST_COUNT], n = host_items(items);
		for (int i = 0; i < n; i++) {
			Row r = { .kind = ROW_ACTION };
			snprintf(r.label, sizeof(r.label), "%s", host_label(items[i]));
			y = draw_two_col(s, &r, y, i == sub_sel);
		}
		if (!NS_canHostAdhoc())
			y = draw_wrapped(s, "This device cannot create a network (no AP interface).",
			                 y + SCALE1(6), COLOR_GRAY, 2);
		y = draw_wifi_line(s, y + SCALE1(8));
		if (status[0]) draw_line(s, status, y, COLOR_GRAY, true);
		GFX_blitButtonGroup((char*[]){"B", "BACK", "A", "SELECT", NULL}, 1, s, 1);
		break;
	}
	case SCREEN_JOIN_MENU: {
		draw_title(s, "Join");
		int y = CONTENT_Y;
		int jitems[JOIN_COUNT], jn = join_items(jitems);
		for (int i = 0; i < jn; i++) {
			Row r = { .kind = ROW_ACTION };
			snprintf(r.label, sizeof(r.label), "%s", join_label(jitems[i]));
			y = draw_two_col(s, &r, y, i == sub_sel);
		}
		/* Which sockets the cable joins, under the list while its row is
		 * the selection; otherwise the WiFi line. */
		int bottom = s->h - SCALE1(PADDING + PILL_SIZE) - SCALE1(4);
		if (status[0]) y = draw_wrapped(s, status, y + SCALE1(4), COLOR_GRAY, 2);
		else if (sub_sel < jn && jitems[sub_sel] == JOIN_CABLE) {
			char hint[256];
			snprintf(hint, sizeof(hint), "%s Both players choose USB cable.", NS_cablePortHint());
			y = draw_wrapped(s, hint, y + SCALE1(4), COLOR_GRAY, 3);
		}
		if (y + TTF_FontHeight(font.small) <= bottom) draw_wifi_line(s, y + SCALE1(4));
		GFX_blitButtonGroup((char*[]){"B", "BACK", "A", "SELECT", NULL}, 1, s, 1);
		break;
	}
	case SCREEN_CONFIG:
	case SCREEN_CORE_LIST:
	case SCREEN_CORE_OPTIONS:
	case SCREEN_SETTINGS:
	case SCREEN_DEBUG:
	case SCREEN_SESSION_CORES:
	case SCREEN_OVERLAY:
	case SCREEN_PAK_REMOVE: {
		int* sel; int* top; const char* title; char buf[48];
		bool values = false;
		switch (screen) {
		case SCREEN_CONFIG:   sel = &config_sel; top = &config_top; title = "Configuration"; break;
		case SCREEN_CORE_LIST: sel = &list_sel; top = &list_top; title = "Cores"; break;
		case SCREEN_CORE_OPTIONS:
			sel = &opt_sel; top = &opt_top;
			snprintf(buf, sizeof(buf), "%s - %s",
			         CORE_GROUPS[CORE_DEFS[opt_engine].group].label, CORE_DEFS[opt_engine].label);
			title = buf;
			values = true;
			break;
		case SCREEN_SETTINGS: sel = &settings_sel; top = &settings_top; title = "Settings"; values = true; break;
		case SCREEN_DEBUG:    sel = &debug_sel; top = &debug_top; title = "Debug"; values = true; break;
		case SCREEN_SESSION_CORES: sel = &sc_sel; top = &sc_top; title = "Session Cores"; values = true; break;
		case SCREEN_OVERLAY:  sel = &overlay_sel; top = &overlay_top; title = "Overlay"; values = true; break;
		default:
			snprintf(buf, sizeof(buf), "Remove %s?", PAK_UI[pak_kind].name);
			sel = &remove_sel; top = &remove_top; title = buf;
			break;
		}
		draw_title(s, title);
		int y = CONTENT_Y;
		if (*sel >= row_count) *sel = row_count ? row_count - 1 : 0;
		/* Room for the longest hint on this screen, so the list does not
		 * change length as the selection moves. */
		bool lr = values && *sel < row_count && rows[*sel].kind == ROW_VALUE &&
		          /* View Cores: only the GBA link the host can change */
		          !(screen == SCREEN_SESSION_CORES && (rows[*sel].id != SC_GBA_MODE || rows[*sel].dim));
		int buttons_w = GFX_blitButtonGroup(lr ? (char*[]){"B", "BACK", "A", "CHANGE", NULL}
		                                    : screen == SCREEN_SESSION_CORES ? (char*[]){"B", "BACK", NULL}
		                                    : (char*[]){"B", "BACK", "A", "SELECT", NULL}, 1, s, 1);
		/* Hints beside the buttons when every one on this screen fits there;
		 * otherwise under the list, with room kept for the longest so the
		 * list does not change length as the selection moves. */
		bool boxed = true;
		int most = 0;
		for (int i = 0; i < row_count; i++) {
			if (!hint_fits_box(s, rows[i].hint, buttons_w)) boxed = false;
			int n = hint_lines(s, rows[i].hint, 2);
			if (n > most) most = n;
		}
		int footer_h = (boxed ? 0 : SCALE1(2) + lines_height(font.tiny, most)) +
		               (status[0] ? SCALE1(2) + lines_height(font.small, 1) : 0);
		y = draw_rows(s, *sel, top, y, footer_h);
		if (boxed) {
			if (*sel >= 0 && *sel < row_count) draw_hint_box(s, rows[*sel].hint, buttons_w);
			if (status[0]) draw_wrapped(s, status, y + SCALE1(2), COLOR_GRAY, 1);
		} else {
			draw_footer(s, *sel, y);
		}
		break;
	}
	case SCREEN_INET_JOIN: {
		draw_title(s, "Join over Internet");
		int y = CONTENT_Y;
		y = draw_wrapped(s, "Enter the room and password shown on the host's screen.", y, COLOR_WHITE, 2);
		/* What went wrong (no host in that room, a refused password), in
		 * place of the how-to line: under the code it ran into the buttons. */
		if (status[0]) y = draw_wrapped(s, status, y + SCALE1(4), COLOR_WHITE, 2);
		else y = draw_wrapped(s, ij_cursor < IJ_ROOM
		                    ? (ij_code[IJ_LEN - 1] ? "Room: LEFT/RIGHT moves, UP/DOWN changes a digit, A joins again."
		                                           : "Room: LEFT/RIGHT moves, UP/DOWN changes a digit, A when all four are set.")
		                    : "Password: press each button as it is shown.", y + SCALE1(4), COLOR_GRAY, 2);
		y = draw_code(s, ij_code, ij_cursor, y + SCALE1(16));
		GFX_blitButtonGroup((char*[]){"L", "DELETE", "R", "NEXT", NULL}, 0, s, 0);
		GFX_blitButtonGroup((char*[]){"START+SELECT", "CANCEL", NULL}, 1, s, 1);
		break;
	}
	case SCREEN_INET_HOST: {
		/* As spruce shows it: the code to read out, until the guest is in. */
		draw_title(s, "Hosting over the Internet");
		int y = CONTENT_Y;
		y = draw_wrapped(s, "On the other device: Join over Internet", y, COLOR_WHITE, 2);
		char room[8], pass[16], code[IJ_LEN];
		if (session_inet_code(room, pass)) {
			for (int i = 0; i < IJ_LEN; i++) code[i] = i < IJ_ROOM ? room[i] : pass[i - IJ_ROOM];
			y = draw_code(s, code, -1, y + SCALE1(10));
		}
		y = draw_wrapped(s, "Waiting for the other player...", y, COLOR_GRAY, 1);
		if (status[0]) draw_wrapped(s, status, y, COLOR_GRAY, 2);
		GFX_blitButtonGroup((char*[]){"B", "BACK", "X", "END SESSION", NULL}, 1, s, 1);
		break;
	}
	case SCREEN_NICKNAME: {
		draw_title(s, "Nickname");
		kb_draw(s, nickname_edit, "(the device's name)", CONTENT_Y - SCALE1(PILL_SIZE) / 4);
		/* DONE (or START) saves; two groups of four did not fit 640 px. */
		GFX_blitButtonGroup((char*[]){"SELECT", "CANCEL", NULL}, 0, s, 0);
		GFX_blitButtonGroup((char*[]){"B", "DELETE", "A", "TYPE", NULL}, 1, s, 1);
		break;
	}
	case SCREEN_CHORD: {
		draw_title(s, "Quick Menu Buttons");
		int y = CONTENT_Y;
		if (chord_step == CS_CONFIRM) {
			y = draw_line(s, chord_label, y, COLOR_WHITE, false);
			y += SCALE1(4);
			y = draw_wrapped(s, HINT_get("chord.warning"), y, COLOR_GRAY, 2);
			GFX_blitButtonGroup((char*[]){"B", "TRY AGAIN", "A", "SAVE", NULL}, 1, s, 1);
		} else {
			y = draw_wrapped(s, HINT_get("chord.intro"), y, COLOR_WHITE, 2);
			y += SCALE1(4);
			y = draw_wrapped(s, HINT_get("chord.warning"), y, COLOR_GRAY, 2);
			if (chord_note[0]) {
				y += SCALE1(4);
				y = draw_wrapped(s, chord_note, y, COLOR_WHITE, 2);
			}
			GFX_blitButtonGroup((char*[]){"MENU", "CANCEL", NULL}, 1, s, 1);
		}
		break;
	}
	case SCREEN_PAK_INSTALL: {
		bool nds_base = pak_kind == NS_PAK_NDS && !pak_status.base_installed;
		draw_title(s, nds_base ? "Install NDS.pak?" : PAK_UI[pak_kind].install_title);
		int y = CONTENT_Y;
		char line[128];
		if (nds_base) {
			y = draw_line(s, "Netplay installs NDS.pak (DraStic 2.5.2.0)", y, COLOR_WHITE, true);
			y = draw_line(s, "with DS local wireless for every platform", y, COLOR_WHITE, true);
			y = draw_line(s, "on your device. Continue?", y, COLOR_WHITE, true);
		} else if (pak_kind == NS_PAK_NDS) {
			/* An overlay: the user's DraStic and its settings stay. */
			y = draw_line(s, PAK_UI[pak_kind].needs, y, COLOR_WHITE, true);
			y = draw_line(s, "Your DraStic settings stay as they are, and", y, COLOR_WHITE, true);
			y = draw_line(s, "the files it replaces are kept for later.", y, COLOR_WHITE, true);
			y = draw_line(s, "Continue?", y, COLOR_WHITE, true);
		} else {
			y = draw_line(s, PAK_UI[pak_kind].needs, y, COLOR_WHITE, true);
			if (pak_status.installed || pak_status.present) {
				snprintf(line, sizeof(line), "Your current %s.pak, saves and savestates", PAK_UI[pak_kind].pak);
				y = draw_line(s, line, y, COLOR_WHITE, true);
				y = draw_line(s, "will be backed up.", y, COLOR_WHITE, true);
			}
			snprintf(line, sizeof(line), "%s will be installed for every platform", PAK_UI[pak_kind].pak);
			y = draw_line(s, line, y, COLOR_WHITE, true);
			y = draw_line(s, "on your device. Continue?", y, COLOR_WHITE, true);
		}
		y += SCALE1(5);
		draw_choice(s, y, "Continue", "Cancel", prompt_sel);
		GFX_blitButtonGroup((char*[]){"B", "CANCEL", "A", "SELECT", NULL}, 1, s, 1);
		break;
	}
	case SCREEN_PAK_MISMATCH: {
		char line[128];
		snprintf(line, sizeof(line), "%s build changed", PAK_UI[pak_kind].name);
		draw_title(s, line);
		int y = CONTENT_Y;
		snprintf(line, sizeof(line), "The installed %s does not match", PAK_UI[pak_kind].binary);
		y = draw_line(s, line, y, COLOR_WHITE, true);
		y = draw_line(s, "the build supplied by Netplay.", y, COLOR_WHITE, true);
		snprintf(line, sizeof(line), "Reinstall %s?", PAK_UI[pak_kind].pak);
		y = draw_line(s, line, y, COLOR_WHITE, true);
		y += SCALE1(5);
		draw_choice(s, y, "Reinstall", "Ignore this build", prompt_sel);
		GFX_blitButtonGroup((char*[]){"B", "IGNORE", "A", "SELECT", NULL}, 1, s, 1);
		break;
	}
	case SCREEN_REMOVE_CONFIRM: {
		char line[128];
		snprintf(line, sizeof(line), "Delete %s.pak?", PAK_UI[pak_kind].pak);
		draw_title(s, line);
		int y = CONTENT_Y;
		y = draw_wrapped(s, HINT_getf("remove.device.%s", PAK_UI[pak_kind].pak), y, COLOR_WHITE, 2);
		y += SCALE1(5);
		draw_choice(s, y, "Delete", "Cancel", prompt_sel);
		GFX_blitButtonGroup((char*[]){"B", "CANCEL", "A", "SELECT", NULL}, 1, s, 1);
		break;
	}
	case SCREEN_POWERSAVE_CONFIRM: {
		draw_title(s, "Disable Power Saving?");
		int y = CONTENT_Y;
		y = draw_line(s, "Disabling Power Saving requires a driver reboot", y, COLOR_WHITE, true);
		y = draw_line(s, "that may take several seconds. Continue?", y, COLOR_WHITE, true);
		y += SCALE1(5);
		draw_line(s, "WiFi drops briefly. Lasts until the device reboots.", y, COLOR_GRAY, true);
		GFX_blitButtonGroup((char*[]){"B", "CANCEL", "A", "CONTINUE", NULL}, 1, s, 1);
		break;
	}
	case SCREEN_VARNISH_CONFIRM: {
		bool update = varnish_state == NS_VARNISH_OUTDATED;
		draw_title(s, update ? "Update Varnish?" : "Install Varnish?");
		int y = CONTENT_Y;
		if (update) {
			y = draw_line(s, "The status icon and quick menu need a newer", y, COLOR_WHITE, true);
			y = draw_line(s, "Varnish.pak. Update it from Netplay now?", y, COLOR_WHITE, true);
		} else {
			y = draw_line(s, "The status icon and quick menu are drawn by", y, COLOR_WHITE, true);
			y = draw_line(s, "Varnish.pak. Install it to Tools now?", y, COLOR_WHITE, true);
		}
		y += SCALE1(5);
		draw_line(s, "It starts drawing after the next reboot.", y, COLOR_GRAY, true);
		GFX_blitButtonGroup((char*[]){"B", "CANCEL", "A", update ? "UPDATE" : "INSTALL", NULL}, 1, s, 1);
		break;
	}
	case SCREEN_VARNISH_REBOOT: {
		draw_title(s, "Varnish installed");
		int y = CONTENT_Y;
		y = draw_line(s, "NextUI loads it when it starts, so it", y, COLOR_WHITE, true);
		y = draw_line(s, "begins drawing after a reboot. Reboot now?", y, COLOR_WHITE, true);
		GFX_blitButtonGroup((char*[]){"B", "LATER", "A", "REBOOT", NULL}, 1, s, 1);
		break;
	}
	case SCREEN_PAK_RESTORE: {
		char line[128];
		if (pak_kind == NS_PAK_NDS) {
			/* Nothing but NDS.pak's own files to put back: no saves, no states. */
			draw_title(s, "Remove DS local wireless?");
			int y = CONTENT_Y;
			y = draw_line(s, "NDS.pak gets its own launcher back. DraStic,", y, COLOR_WHITE, true);
			y = draw_line(s, "its settings and your saves are not touched.", y, COLOR_WHITE, true);
			y += SCALE1(5);
			draw_choice(s, y, "Remove from NDS.pak", "Keep it", restore_sel);
			GFX_blitButtonGroup((char*[]){"B", "CANCEL", "A", "SELECT", NULL}, 1, s, 1);
			break;
		}
		snprintf(line, sizeof(line), "Restore %s backup?", PAK_UI[pak_kind].name);
		draw_title(s, line);
		int y = CONTENT_Y;
		snprintf(line, sizeof(line), "Backup created: %s",
		         pak_status.backup_date[0] ? pak_status.backup_date : "unknown date");
		y = draw_line(s, line, y, COLOR_GRAY, true);
		char pak_q[64];
		snprintf(pak_q, sizeof(pak_q), "Restore %s.pak", PAK_UI[pak_kind].pak);
		const char* names[3] = { pak_q, "Restore saves", "Restore save states" };
		for (int i = 0; i < 3; i++) {
			Row r = { .kind = ROW_VALUE };
			snprintf(r.label, sizeof(r.label), "%s", names[i]);
			snprintf(r.value, sizeof(r.value), "%s", restore_choice[i] ? "Yes" : "No");
			y = draw_two_col(s, &r, y, restore_sel == i);
		}
		Row apply = { .kind = ROW_ACTION };
		snprintf(apply.label, sizeof(apply.label), "Apply");
		y = draw_two_col(s, &apply, y, restore_sel == 3);
		snprintf(apply.label, sizeof(apply.label), "Keep installed %s", PAK_UI[pak_kind].pak);
		y = draw_two_col(s, &apply, y, restore_sel == 4);
		y = draw_line(s, "Restoring saves/save states may overwrite progress.", y + SCALE1(3), COLOR_GRAY, true);
		draw_line(s, "Overwritten files move to .userdata/shared/Netplay.", y, COLOR_GRAY, true);
		GFX_blitButtonGroup((char*[]){"B", "CANCEL", "A", "SELECT", NULL}, 1, s, 1);
		break;
	}
	case SCREEN_CHECKS: {
		draw_title(s, "Checks");
		int y = CONTENT_Y;
		for (int i = 0; i < check_count; i++) {
			char line[160];
			const char* mark = checks[i].result == NS_CHECK_OK ? "OK  "
			                 : checks[i].result == NS_CHECK_WARN ? "WARN" : "FAIL";
			snprintf(line, sizeof(line), "%s  %s", mark, checks[i].label);
			y = draw_line(s, line, y,
			              checks[i].result == NS_CHECK_OK ? COLOR_WHITE : COLOR_GRAY, false);
			y = draw_line(s, checks[i].detail, y, COLOR_GRAY, true);
		}
		GFX_blitButtonGroup((char*[]){"B", "BACK", NULL}, 1, s, 1);
		break;
	}
	case SCREEN_JOINING: {
		draw_title(s, "Join");
		int y = CONTENT_Y;
		if (join_total == 0 && join_cable) {
			char detail[96];
			const char* state = NS_cableState(detail, sizeof(detail));
			y = draw_line(s, !strcmp(state, "linked") ? "Cable linked. Looking for a host..."
			                 : "Waiting for the other device on the cable...", y, COLOR_WHITE, false);
			y += SCALE1(4);
			if (!strcmp(state, "failed"))
				y = draw_line(s, detail, y, COLOR_GRAY, true);
			else if (!strcmp(state, "linked"))
				y = draw_line(s, "The other player chooses Host > Host over USB cable.", y, COLOR_GRAY, true);
			else
				y = draw_line(s, NS_cablePortHint(), y, COLOR_GRAY, true);
		} else if (join_total == 0) {
			y = draw_line(s, "Looking for a host...", y, COLOR_WHITE, false);
			y += SCALE1(4);
			y = draw_line(s, "WiFi: the host session must be armed.", y, COLOR_GRAY, true);
			y = draw_line(s, "Ad hoc: scans again every 10s; Y scans now.", y, COLOR_GRAY, true);
		} else {
			for (int i = 0; i < join_total; i++) {
				NS_Peer* pr = join_at(i);
				Row r = { .kind = ROW_ACTION };
				if (pr->scanned) {
					/* The SSID carries the host's code, which is what the user
					 * sees on the hosting device - that is the thing to match. */
					snprintf(r.label, sizeof(r.label), "%s", pr->ssid);
					snprintf(r.value, sizeof(r.value), "ad hoc");
				} else {
					int same = !strcmp(pr->platform, NS_platform());
					/* A version 2 announcement names the host's player. */
					if (pr->nick[0])
						snprintf(r.label, sizeof(r.label), "%s (%s)", pr->nick, pr->ip);
					else
						snprintf(r.label, sizeof(r.label), "%s", pr->ip);
					snprintf(r.value, sizeof(r.value), "%s%s%s", pr->cable ? "USB cable" : pr->hotspot ? "ad hoc" : "WiFi",
					         pr->protocol == NS_PROTO_RETROARCH ? ", RetroArch" : "",
					         same ? "" : ", other device");
				}
				y = draw_two_col(s, &r, y, i == peer_sel);
			}
		}
		y = draw_wifi_line(s, y + SCALE1(8));
		if (status[0]) draw_line(s, status, y, COLOR_GRAY, true);
		GFX_blitButtonGroup(join_cable ? (char*[]){"B", "BACK", "A", "SELECT", NULL}
		                               : (char*[]){"B", "BACK", "Y", "RESCAN", "A", "SELECT", NULL}, 1, s, 1);
		break;
	}
	}

	GFX_flip(s);
}

//////////////////////////////////////////////////////////////////////////////

/* Arming as the menus do it: the outcome picks the screen, and a join's core
 * check shows its progress. */
static void arm_progress(const char* title, const char* note, const char* stage) {
	set_progress(title, note);
	if (stage) draw_progress(stage, 1, 1);
}

static void do_arm(NS_Role role, const char* peer) {
	NC_onProgress = arm_progress;
	screen = NC_arm(role, peer) == NC_ARM_CHECKS_FAILED ? SCREEN_CHECKS : SCREEN_MENU;
}

/* LEFT/RIGHT step through a value's options; A steps forward too, except
 * where A means something else (the quick menu's buttons). */
static int lr_step(void) {
	if (PAD_justPressed(BTN_RIGHT)) return 1;
	if (PAD_justPressed(BTN_LEFT)) return -1;
	return 0;
}

static void change_setting(int id, int dir) {
	NS_Settings* c = NS_settings();
	status[0] = '\0';
	switch (id) {
	case SET_QUICK_MENU:
		if (!c->quick_menu) {
			if (needs_varnish(SET_QUICK_MENU)) return;
			c->quick_menu = true;
			/* On means START; other buttons are chosen afresh each time. */
			c->quick_keys[0] = c->quick_label[0] = '\0';
		} else c->quick_menu = false;
		break;
	case SET_STATUS_ICON: {
		/* Disabled < Active Session < Always, stepping either way. */
		int v = ((int)c->status_icon + dir + 3) % 3;
		if (c->status_icon == NS_ICON_OFF && needs_varnish(SET_STATUS_ICON)) return;
		c->status_icon = (NS_IconMode)v;
		break;
	}
	case SET_COMPAT:
		c->compatibility_cores = !c->compatibility_cores;
		if (!c->compatibility_cores) c->force_compatibility = false;
		break;
	case SET_GAMESWITCHER:
		c->add_gameswitcher = !c->add_gameswitcher;
		break;
	case SET_ADHOC_SWITCH:
		/* Read when a host starts its AP; a session already hosting keeps
		 * the channel it has. */
		c->adhoc_switch = !c->adhoc_switch;
		break;
	case SET_HYBRID_NETWORK:
		c->hybrid_network = !c->hybrid_network;
		break;
	case SET_ROLLBACK:
		/* Read by the next Host's core exchange (decide_rollback); a
		 * joiner follows its host whatever this says. */
		c->rollback = !c->rollback;
		break;
	case SET_HOST_PROTOCOL:
		/* Read by the next Host; an armed session keeps its protocol. */
		c->host_protocol = c->host_protocol == NS_PROTO_RETROARCH ? NS_PROTO_LINKPLAY
		                                                          : NS_PROTO_RETROARCH;
		break;
	case SET_POWERSAVE:
		/* A changes what the row shows: where a reboot turned power saving
		 * back on, that is Off, so A turns it off again (the setting alone
		 * still said On, and A used to flip that). */
		c->disable_powersave = NC_powersaveShown(NULL);
		/* Applies to an armed session now, not only from the next game
		 * launch: Restore is a no-op when nothing was recorded. */
		if (!c->disable_powersave && NS_wifiPowerSaveNeedsReload()) {
			screen = SCREEN_POWERSAVE_CONFIRM;   /* H700: slow, so ask */
			return;
		}
		c->disable_powersave = !c->disable_powersave;
		if (c->disable_powersave) {
			NS_SessionInfo armed;
			if (NS_sessionInfo(&armed)) NS_wifiPowerSaveDisable();
		} else {
			NS_wifiPowerSaveRestore();
			/* Reloading back would cost the same wait again for no
			 * gain; the next boot loads the driver's default. */
			if (!strcmp(PLATFORM, "h700"))
				snprintf(status, sizeof(status), "Power saving returns after the next reboot.");
		}
		NS_wifiPowerSaveState(true);
		break;
	}
	NS_settingsSave(); cores_fresh = false;
}

static void change_option(int id, int direction) {
	if (id >= OPT_LINK_BASE && id < OPT_LINK_BASE + LINK_OPTION_COUNT) {
		const CoreOption* option = &LINK_OPTIONS[id - OPT_LINK_BASE];
		int index = (link_option_index(option) + direction + option->count) % option->count;
		if (!NS_setLinkOption(option->key, option->values[index]))
			snprintf(status, sizeof(status), "Could not save core option.");
		else status[0] = '\0';
		return;
	}
	status[0] = '\0';
	if (id == OPT_INSTANCED) {
		pak_kind = NS_PAK_MGBA;
		pak_return = SCREEN_CORE_OPTIONS;
		prompt_sel = 0;
		screen = SCREEN_PAK_INSTALL;
	}
}

/* Opens the Join list. Over the cable, the link comes up first; the list then
 * shows only hosts announcing over it. Otherwise one ad hoc scan on entry, so
 * an ad hoc host shows up without the user having to know to press anything. */
static void open_join(SDL_Surface* s, bool cable) {
	if (cable) {
		snprintf(status, sizeof(status), "Starting the USB cable link...");
		render(s);
		char err[128] = "";
		if (!NS_cableStart(err, sizeof(err))) {
			snprintf(status, sizeof(status), "%s", err);
			return;   /* stay on the Join menu with the reason */
		}
		status[0] = '\0';
	}
	join_cable = cable;
	peer_count = 0; peer_sel = 0; adhoc_count = 0; join_total = 0;
	NS_discoverTick(NULL, 0);
	NS_discoverStart();
	screen = SCREEN_JOINING;
	/* The player picks a network or host themselves (no joining on its own). */
	join_auto = false;
	join_opened_at = SDL_GetTicks();
	join_single_since = 0;
	if (!cable) {
		snprintf(status, sizeof(status), "Scanning for ad hoc networks...");
		render(s);
		adhoc_count = NS_scanAdhoc(adhoc, NS_MAX_PEERS);
		status[0] = '\0';
	}
	join_scanned_at = SDL_GetTicks();
}

/* Join the host at row i of the Join list - picked with A, or the lone host
 * joined on its own. */
static void join_peer(SDL_Surface* s, int i) {
	NS_Peer* pr = join_at(i);
	join_auto = false;
	NS_discoverStop();

	if (pr->hotspot) {
		char err[96] = "";
		// Credentials are fixed, so a network found by scan - or an
		// announcement that predates this build - is still joinable.
		const char* ssid = pr->ssid[0] ? pr->ssid : NS_ADHOC_SSID;
		const char* psk  = pr->psk[0]  ? pr->psk  : NS_ADHOC_PSK;

		snprintf(status, sizeof(status), "Joining %s...", ssid);
		render(s);   // this blocks for a while; say so first
		if (!NS_hotspotJoin(ssid, psk, err, sizeof(err))) {
			// NS_hotspotJoin has already put the old network back.
			snprintf(status, sizeof(status), "%s", err);
			screen = SCREEN_MENU;
			return;
		}
		// The host routes its own network, so it is the gateway we
		// were just given - fixed for a handheld, not for an Android host.
		char host[NS_IP_LEN];
		NS_hotspotHost(ssid, host, sizeof(host));
		join_peer_protocol = pr->protocol;
		do_arm(NS_ROLE_CLIENT, host);
	} else {
		join_peer_protocol = pr->protocol;
		do_arm(NS_ROLE_CLIENT, pr->ip);
	}
}

/* Box art for a prompt: spruce keeps almost all of it as QOI, which SDL_image
 * does not read; anything else goes through IMG_Load. */
static SDL_Surface* load_art(const char* path) {
	size_t n = strlen(path);
	if (n > 4 && !strcasecmp(path + n - 4, ".qoi")) {
		int w, h;
		uint8_t* px = QOI_read(path, &w, &h);
		if (!px) return NULL;
		SDL_Surface* wrap = SDL_CreateRGBSurfaceFrom(px, w, h, 32, w * 4,
			0x000000FF, 0x0000FF00, 0x00FF0000, 0xFF000000);
		SDL_Surface* art = wrap ? SDL_ConvertSurface(wrap, wrap->format, 0) : NULL;
		if (wrap) SDL_FreeSurface(wrap);
		free(px);
		return art;
	}
	return IMG_Load(path);
}

/* A question asked over another frontend's menu, for game invitations:
 *
 *   --prompt --title T [--text TEXT] [--art PATH] [--accept LABEL]
 *            [--decline LABEL] [--browse LABEL] [--timeout SECONDS]
 *
 * Draws only what it is given - no network, no settings, no session state - so
 * it is on screen as soon as the display is up. An empty --accept hides A (the
 * game is not on this device); --browse adds X. Prints accept, decline, browse
 * or timeout; exits 0, 1, 3 or 2. The caller owns whatever frontend it
 * covered, and pauses it first: the menu pad is grabbed while we ask.
 *
 * --input-only 1 draws nothing and only reads the answer from the grabbed
 * pad: spruce's invitation is drawn by Netplay's PyUI front end, which
 * reads input through SDL and so cannot keep it from the paused menu. */
static int prompt_main(int argc, char* argv[]) {
	struct timespec t0;
	clock_gettime(CLOCK_MONOTONIC, &t0);
	const char *title = "", *text = "", *art_path = NULL;
	const char *accept = "PLAY", *decline = "DECLINE", *browse = "";
	int timeout_s = 60;
	bool input_only = false;
	for (int i = 0; i + 1 < argc; i += 2) {
		if (!strcmp(argv[i], "--input-only")) input_only = atoi(argv[i + 1]) != 0;
		if (!strcmp(argv[i], "--title")) title = argv[i + 1];
		else if (!strcmp(argv[i], "--text")) text = argv[i + 1];
		else if (!strcmp(argv[i], "--art")) art_path = argv[i + 1];
		else if (!strcmp(argv[i], "--accept")) accept = argv[i + 1];
		else if (!strcmp(argv[i], "--decline")) decline = argv[i + 1];
		else if (!strcmp(argv[i], "--browse")) browse = argv[i + 1];
		else if (!strcmp(argv[i], "--timeout")) timeout_s = atoi(argv[i + 1]);
	}

	if (input_only) return NC_promptAnswer(accept, browse, timeout_s, &t0);

	SDL_Surface* s = GFX_init(MODE_MAIN);
	MenuPad pad;
	bool own_pad = menu_pad_open(&pad, true);
	if (!own_pad) PAD_init();   /* not spruce: NextUI's pad layer */
	long display_ms = elapsed_since_ms(&t0);
	SDL_Surface* art = art_path ? load_art(art_path) : NULL;
	long art_ms = elapsed_since_ms(&t0) - display_ms;

	GFX_clear(s);
	draw_title(s, title);
	int y = CONTENT_Y;
	if (art) {
		int maxw = s->w - SCALE1(PADDING * 2 + BUTTON_PADDING * 2);
		int maxh = s->h - y - SCALE1(PADDING + PILL_SIZE * 2 + 40);
		int w = art->w, h = art->h;
		if (w > maxw) { h = h * maxw / w; w = maxw; }
		if (h > maxh) { w = w * maxh / h; h = maxh; }
		SDL_Rect dst = {(s->w - w) / 2, y, w, h};
#ifdef USE_SDL2
		SDL_BlitScaled(art, NULL, s, &dst);
#else
		SDL_SoftStretch(art, NULL, s, &dst);
#endif
		y += h + SCALE1(6);
	}
	if (text[0]) draw_wrapped(s, text, y, COLOR_WHITE, 2);
	if (browse[0]) GFX_blitButtonGroup((char*[]){"X", (char*)browse, NULL}, 0, s, 0);
	if (accept[0]) GFX_blitButtonGroup((char*[]){"B", (char*)decline, "A", (char*)accept, NULL}, 1, s, 1);
	else GFX_blitButtonGroup((char*[]){"B", (char*)decline, NULL}, 0, s, 1);
	GFX_flip(s);
	fprintf(stderr, "prompt: display up after %ld ms, art %ld ms, first frame after %ld ms\n",
	        display_ms, art_ms, elapsed_since_ms(&t0));

	int result = 2;
	while (elapsed_since_ms(&t0) < timeout_s * 1000L) {
		int button = 0;
		if (own_pad) button = menu_pad_read(&pad, 50);
		else {
			PAD_poll();
			button = PAD_justPressed(BTN_A) ? 'a' : PAD_justPressed(BTN_B) ? 'b' : PAD_justPressed(BTN_X) ? 'x' : 0;
			GFX_sync();
		}
		if (button == 'a' && accept[0]) { result = 0; break; }
		if (button == 'b') { result = 1; break; }
		if (button == 'x' && browse[0]) { result = 3; break; }
	}
	printf("%s\n", result == 0 ? "accept" : result == 1 ? "decline" : result == 3 ? "browse" : "timeout");
	if (art) SDL_FreeSurface(art);
	if (own_pad) menu_pad_close(&pad);
	else PAD_quit();
	GFX_quit();
	return result;
}

int main(int argc, char* argv[]) {
	for (int i = 1; i < argc; i++) {
		if (!strcmp(argv[i], "--quick")) quick_mode = true;
		if (!strcmp(argv[i], "--ctl")) {
			setvbuf(stdout, NULL, _IOLBF, 0);
			return NC_ctlMain(argc - i - 1, argv + i + 1);
		}
		if (!strcmp(argv[i], "--prompt")) {
			setvbuf(stdout, NULL, _IOLBF, 0);
			return prompt_main(argc - i - 1, argv + i + 1);
		}
		if (!strcmp(argv[i], "--nudge")) return NC_nudgeMain();
	}

	SDL_Surface* s = GFX_init(MODE_MAIN);
	PAD_init();
	PWR_init();
	/* NextUI launches every pak at the performance ceiling. This setup UI and
	 * its detached broker are low-duty control-plane work; use the platform's
	 * normal menu profile instead. Gameplay still pins performance only while
	 * an armed emulator process is running. */
	PWR_setCPUSpeed(CPU_SPEED_MENU);
	InitSettings();

	signal(SIGINT, on_signal);
	signal(SIGTERM, on_signal);

	NS_init();
	snprintf(onboarding_marker, sizeof(onboarding_marker), "%s/onboarding-complete", NS_statePath());
	bool onboarded = false;
	char onboarded_seen[16];
	OB_readMarker(onboarding_marker, &onboarded, onboarded_seen, sizeof(onboarded_seen));
	if (!quick_mode) {
		/* A first run shows every page but the upgrade ones; someone who
		 * finished an older onboarding sees only the pages since ("What's
		 * new"), and nothing at all when there are none. */
		char path[512];
		snprintf(path, sizeof(path), "%s/pak_onboarding.json", NS_pakPath());
		if (OB_load(path) && OB_select(onboarded, onboarded_seen) > 0) {
			onboarding_whats_new = onboarded;
			for (int i = 0; i < OB_count(); i++) {
				const OB_Page* page = OB_page(i);
				int current = OB_settingValue(page->setting, NS_settings());
				for (int j = 0; j < page->option_count; j++)
					if (page->options[j].value == current) onboarding_choice[i] = j;
			}
			screen = SCREEN_ONBOARDING;
		}
	}
	{
		char hints_path[512];
		snprintf(hints_path, sizeof(hints_path), "%s/pak_hints.json", NS_pakPath());
		HINT_load(hints_path, NS_platform());
	}
	progress_surface = s;
	NS_setProgressCallback(draw_progress);
	WIFI_init();
	bool cleaned_leftover = NS_cleanupStaleSession();
	can_cable = NS_canCable();
	bool cable_repaired = NS_cableRecover();

	// A join that failed - or an AP that vanished after a successful one - used
	// to leave the device associated to nothing, with no way back except the
	// system WiFi menu. Check on every launch, before anything else.
	NS_Recovery recovered = NS_wifiRecoverIfStranded();
	if (recovered == NS_RECOVERY_DONE) {
		snprintf(status, sizeof(status), "Reconnected to WiFi after an ad hoc session.");
	} else if (recovered == NS_RECOVERY_FAILED) {
		snprintf(status, sizeof(status),
		         "Could not reconnect to WiFi - use Restore WiFi, or reboot.");
	} else if (cable_repaired) {
		snprintf(status, sizeof(status), "Repaired USB after a cable link that ended unexpectedly.");
	} else if (cleaned_leftover) {
		snprintf(status, sizeof(status), "Cleaned up a session left by a previous boot.");
	}
	if (!NS_localIP(local_ip, sizeof(local_ip))) snprintf(local_ip, sizeof(local_ip), "no network");
	wifi_poll(true);
	NS_SessionInfo startup_session;
	if (NS_sessionInfo(&startup_session)) {
		if (startup_session.role == NS_ROLE_HOST && !startup_session.broker_running) {
			char broker_err[96] = "";
			if (NS_brokerStart(broker_err, sizeof(broker_err)))
				snprintf(status, sizeof(status), "Host broker restarted.");
			else
				snprintf(status, sizeof(status), "%s", broker_err);
		}
		/* (No "already set up" note: the session screen says so itself.) */
		NS_statusIconSync();   /* restart the icon if its watcher died */
	}
	/* Where only a driver reload turns power save off, a reboot turns it back
	 * on behind the setting's back. Show what the radio is actually doing. */
	if (NS_settings()->disable_powersave && NS_wifiPowerSaveNeedsReload()) {
		NS_settings()->disable_powersave = false;
		NS_settingsSave(); cores_fresh = false;
		snprintf(status, sizeof(status), "WiFi power saving is back on after a reboot.");
	}
	/* An installed pak can be replaced by an updater while the setting remains
	 * enabled. Check once per setup-app launch; an ignored verdict is keyed to
	 * both hashes, so it stays quiet only until either binary changes. */
	NS_Settings* startup_settings = NS_settings();
	if (screen != SCREEN_ONBOARDING && mgba_instanced() && NS_pakStatus(NS_PAK_MGBA, &pak_status) &&
	    pak_status.mismatch && !pak_status.mismatch_ignored) {
		pak_kind = NS_PAK_MGBA;
		prompt_sel = 0;
		screen = SCREEN_PAK_MISMATCH;
	} else if (screen != SCREEN_ONBOARDING && startup_settings->dsperate && NS_pakAvailable(NS_PAK_DSP) &&
	           NS_pakStatus(NS_PAK_DSP, &pak_status) &&
	           pak_status.mismatch && !pak_status.mismatch_ignored) {
		pak_kind = NS_PAK_DSP;
		prompt_sel = 0;
		screen = SCREEN_PAK_MISMATCH;
	} else if (screen != SCREEN_ONBOARDING && startup_settings->drastic && NS_pakAvailable(NS_PAK_NDS) &&
	           NS_pakStatus(NS_PAK_NDS, &pak_status) &&
	           pak_status.mismatch && !pak_status.mismatch_ignored) {
		pak_kind = NS_PAK_NDS;
		prompt_sel = 0;
		screen = SCREEN_PAK_MISMATCH;
	}

	int dirty = 1;
	uint32_t session_checked_ms = 0;
	while (!quit) {
		PAD_poll();

		/* Rate-limited internally; a change in signal or SSID redraws. */
		char was_ssid[SSID_MAX];
		bool was_up = wifi_up;
		snprintf(was_ssid, sizeof(was_ssid), "%s", wifi_ssid);
		wifi_poll(false);
		if (was_up != wifi_up || strcmp(was_ssid, wifi_ssid)) dirty = 1;
		if (NS_isArmed()) {
			uint32_t now = SDL_GetTicks();
			if (!session_checked_ms || now - session_checked_ms >= 1000) {
				session_checked_ms = now;
				dirty = 1;
				/* The room locked after too many wrong passkeys: its code is
				 * useless now, so end the session and say why. */
				if (NI_roomClosed()) {
					NS_endSession();
					core_note[0] = '\0';
					wifi_poll(true);
					snprintf(status, sizeof(status), "Room closed: too many wrong passkeys. Host again for a new code.");
					screen = SCREEN_MENU;
				}
			}
		}

		/* X ends the session from any screen. It is the thing most often
		 * wanted and it used to be buried in the list. Not while X might be
		 * one of the quick menu's buttons being held. */
		if (PAD_justPressed(BTN_X) && NS_isArmed() && screen != SCREEN_CHORD && screen != SCREEN_NICKNAME &&
		    screen != SCREEN_INET_JOIN) {
			// NS_endSession stops the AP and restores wifi itself; calling
			// NS_hotspotStop again here ran the teardown twice and logged a
			// spurious "nothing recorded to restore wifi with".
			NS_SessionInfo was;
			bool guest = NS_sessionInfo(&was) && was.role == NS_ROLE_CLIENT;
			set_progress("Restoring original WiFi", "Leaving the ad hoc network.");
			NS_endSession();
			set_progress("Joining", "This can take up to a minute.");
			core_note[0] = '\0';
			hosting_hotspot = 0;
			/* Forced, not the 5s poll. The cached values are from before the
			 * teardown, so without this the status text reports the network we
			 * were on while the live icon reports the one we are on - which is
			 * how a device claiming to be connected showed no WiFi icon. */
			wifi_poll(true);
			if (guest)
				snprintf(status, sizeof(status), wifi_up ? "You left the session."
				         : "You left the session. Original WiFi recovery continues...");
			else
				snprintf(status, sizeof(status), wifi_up
				         ? "Session ended. Bindings kept."
				         : "Session ended. Original WiFi recovery continues...");
			screen = SCREEN_MENU;
			dirty = 1;
		}

		build_rows();

		switch (screen) {
		case SCREEN_ONBOARDING: {
			const OB_Page* page = OB_page(onboarding_page);
			if (page && page->option_count) {
				if (PAD_justPressed(BTN_UP)) { onboarding_choice[onboarding_page] = (onboarding_choice[onboarding_page] + page->option_count - 1) % page->option_count; dirty = 1; }
				if (PAD_justPressed(BTN_DOWN)) { onboarding_choice[onboarding_page] = (onboarding_choice[onboarding_page] + 1) % page->option_count; dirty = 1; }
			}
			if (PAD_justPressed(BTN_B)) {
				if (onboarding_page) onboarding_page--;
				/* What's new is dismissed, and counts as seen; a first
				 * onboarding is left, and comes back next time. */
				else if (onboarding_whats_new) onboarding_finish();
				else quit = 1;
				dirty = 1;
			}
			if (PAD_justPressed(BTN_A)) {
				if (onboarding_page + 1 < OB_count()) onboarding_page++;
				else onboarding_finish();
				dirty = 1;
			}
			break;
		}
		case SCREEN_MENU:
			if (NS_isArmed()) {
				/* Session status replaces Host/Join while armed. Configuration
				 * is the only selectable row; X remains the explicit lifecycle
				 * action. */
				if (PAD_justPressed(BTN_B)) quit = 1;
				if (PAD_justPressed(BTN_A)) {
					status[0] = '\0';
					config_sel = 0;
					screen = SCREEN_CONFIG;
					dirty = 1;
				}
				if (PAD_justPressed(BTN_SELECT) && !PAD_isPressed(BTN_START)) {
					status[0] = '\0';
					sc_refresh();
					sc_sel = 1;
					sc_top = 0;
					screen = SCREEN_SESSION_CORES;
					dirty = 1;
				}
				break;
			}
			if (step_sel(&menu_sel, MENU_COUNT)) dirty = 1;
			if (PAD_justPressed(BTN_B))    quit = 1;
			if (PAD_justPressed(BTN_A)) {
				status[0] = '\0';
				sub_sel = 0;
				switch (menu_sel) {
				case MENU_HOST:   screen = SCREEN_HOST_MENU; break;
				case MENU_CONFIG: config_sel = 0; screen = SCREEN_CONFIG; break;
				case MENU_JOIN:
					sub_sel = 0;
					screen = SCREEN_JOIN_MENU;
					break;
				}
				dirty = 1;
			}
			break;

		case SCREEN_JOIN_MENU: {
			int jitems[JOIN_COUNT], jn = join_items(jitems);
			if (sub_sel >= jn) sub_sel = 0;
			if (PAD_justPressed(BTN_UP))   { sub_sel = (sub_sel + jn - 1) % jn; dirty = 1; }
			if (PAD_justPressed(BTN_DOWN)) { sub_sel = (sub_sel + 1) % jn; dirty = 1; }
			if (PAD_justPressed(BTN_B))    { status[0] = '\0'; screen = SCREEN_MENU; dirty = 1; }
			if (PAD_justPressed(BTN_A)) {
				status[0] = '\0';
				if (jitems[sub_sel] == JOIN_INTERNET) {
					memset(ij_code, 0, sizeof(ij_code));
					ij_cursor = 0;
					screen = SCREEN_INET_JOIN;
				} else {
					open_join(s, jitems[sub_sel] == JOIN_CABLE);
				}
				dirty = 1;
			}
			break;
		}

		case SCREEN_INET_JOIN: {
			/* B, X and the D-pad are password symbols here, so leaving takes
			 * START+SELECT together; L and R move the cursor. */
			if ((PAD_justPressed(BTN_START) && PAD_isPressed(BTN_SELECT)) ||
			    (PAD_justPressed(BTN_SELECT) && PAD_isPressed(BTN_START))) {
				status[0] = '\0';
				screen = SCREEN_JOIN_MENU;
				dirty = 1;
				break;
			}
			if (PAD_justPressed(BTN_L1)) {          /* delete the slot before the cursor */
				if (ij_cursor > 0 && !(ij_cursor == IJ_LEN - 1 && ij_code[ij_cursor])) ij_cursor--;
				ij_code[ij_cursor] = 0;
				dirty = 1;
			}
			if (PAD_justPressed(BTN_R1) && ij_cursor < IJ_LEN - 1 && ij_code[ij_cursor]) { ij_cursor++; dirty = 1; }
			bool complete = false;
			if (ij_cursor < IJ_ROOM) {
				/* The room: LEFT/RIGHT move between its digits, UP/DOWN change
				 * one, A goes on to the password once all four are set (until
				 * then it sets this one and moves right). */
				char* d = &ij_code[ij_cursor];
				if (PAD_justPressed(BTN_UP))   { *d = !*d ? '0' : *d == '9' ? '0' : *d + 1; dirty = 1; }
				if (PAD_justPressed(BTN_DOWN)) { *d = !*d ? '9' : *d == '0' ? '9' : *d - 1; dirty = 1; }
				if (PAD_justPressed(BTN_LEFT) && ij_cursor > 0)           { ij_cursor--; dirty = 1; }
				if (PAD_justPressed(BTN_RIGHT) && ij_cursor < IJ_ROOM - 1) { ij_cursor++; dirty = 1; }
				if (PAD_justPressed(BTN_A)) {
					bool all = true, pass = true;
					for (int i = 0; i < IJ_ROOM; i++) if (!ij_code[i]) all = false;
					for (int i = IJ_ROOM; i < IJ_LEN; i++) if (!ij_code[i]) pass = false;
					/* With the password still there (a room corrected after
					 * "no host"), A joins at once. */
					if (all && pass) complete = true;
					else if (all) ij_cursor = IJ_ROOM;
					else { if (!*d) *d = '0'; if (ij_cursor < IJ_ROOM - 1) ij_cursor++; }
					status[0] = '\0';
					dirty = 1;
				}
			} else {
				static const struct { int btn; char sym; } keys[] = {
					{ BTN_UP, 'U' }, { BTN_DOWN, 'D' }, { BTN_LEFT, 'L' }, { BTN_RIGHT, 'R' },
					{ BTN_A, 'A' }, { BTN_B, 'B' }, { BTN_X, 'X' }, { BTN_Y, 'Y' },
				};
				for (size_t k = 0; k < sizeof(keys) / sizeof(keys[0]); k++) {
					if (!PAD_justPressed(keys[k].btn)) continue;
					ij_code[ij_cursor] = keys[k].sym;
					if (ij_cursor < IJ_LEN - 1) ij_cursor++;
					else complete = true;
					status[0] = '\0';
					dirty = 1;
					break;
				}
			}
			if (complete) {
				char room[IJ_ROOM + 1], pass[9];
				memcpy(room, ij_code, IJ_ROOM); room[IJ_ROOM] = '\0';
				memcpy(pass, ij_code + IJ_ROOM, 8); pass[8] = '\0';
				bool filled = strlen(room) == IJ_ROOM && strlen(pass) == 8;
				if (!filled) { snprintf(status, sizeof(status), "Fill every slot first."); break; }
				snprintf(status, sizeof(status), "Joining room %s...", room);
				render(s);
				NS_setInternet(room, pass);
				do_arm(NS_ROLE_CLIENT, NULL);
				NS_setInternet(NULL, NULL);
				if (NS_isArmed()) status[0] = '\0';   /* the main screen says it */
				if (!NS_isArmed() && screen == SCREEN_MENU) {
					/* Stay to correct it: the reason is in status. No host
					 * in that room: back on the room's digits, the password
					 * kept, A joins again. Otherwise the password was the
					 * likelier fault: it is cleared, the room kept. */
					if (nc_room_missing) {
						ij_cursor = 0;
					} else {
						memset(ij_code + IJ_ROOM, 0, 8);
						ij_cursor = IJ_ROOM;
					}
					screen = SCREEN_INET_JOIN;
				}
				dirty = 1;
			}
			break;
		}

		case SCREEN_INET_HOST: {
			/* Back to the main screen once the guest's link is up (or the
			 * session is gone); B goes there sooner, and the main screen
			 * keeps the code. X ends the session (above). */
			static uint32_t checked;
			if (SDL_GetTicks() - checked >= 500) {
				checked = SDL_GetTicks();
				NS_SessionInfo si;
				bool armed = NS_sessionInfo(&si);
				if (!armed || !strcmp(si.link, "connected") || !strcmp(si.link, "lost") || !strcmp(si.link, "left")) {
					screen = SCREEN_MENU;
					dirty = 1;
				}
			}
			if (PAD_justPressed(BTN_B)) { screen = SCREEN_MENU; dirty = 1; }
			break;
		}

		case SCREEN_HOST_MENU: {
			int items[HOST_COUNT], n = host_items(items);
			if (PAD_justPressed(BTN_UP))   { sub_sel = (sub_sel + n - 1) % n; dirty = 1; }
			if (PAD_justPressed(BTN_DOWN)) { sub_sel = (sub_sel + 1) % n; dirty = 1; }
			if (PAD_justPressed(BTN_B))    { screen = SCREEN_MENU; dirty = 1; }
			if (PAD_justPressed(BTN_A)) {
				int choice = items[sub_sel < n ? sub_sel : 0];
				status[0] = '\0';

				if (choice == HOST_INTERNET) {
					/* Made here, never chosen: shown on the main screen once
					 * armed, for the other player to enter. */
					char room[5], pass[9];
					if (!NI_generate(room, pass)) {
						snprintf(status, sizeof(status), "Could not make a room and password.");
						dirty = 1;
						break;
					}
					hosting_hotspot = 0;
					NS_hotspotStop();
					NS_announceHotspot(NULL, NULL);
					NS_cableStop();
					snprintf(status, sizeof(status), "Opening room %s...", room);
					render(s);
					status[0] = '\0';
					NS_setInternet(room, pass);
					do_arm(NS_ROLE_HOST, NULL);
					NS_setInternet(NULL, NULL);
					/* Its own screen shows the code as buttons until the guest
					 * is in; the arming message would repeat it as letters. */
					if (NS_isArmed()) { status[0] = '\0'; screen = SCREEN_INET_HOST; }
					dirty = 1;
					break;
				}

				if (choice == HOST_ADHOC) {
					NS_hotspotCredentials(hs_ssid, sizeof(hs_ssid), hs_psk, sizeof(hs_psk));
					// The channel survey takes a couple of seconds; say so.
					snprintf(status, sizeof(status), "Surveying channels...");
					render(s);

					char err[96] = "";
					if (!NS_hotspotStart(hs_ssid, hs_psk, err, sizeof(err))) {
						snprintf(status, sizeof(status), "%s", err);
						dirty = 1;
						break;   // stay here so the reason is readable
					}
					hosting_hotspot = 1;
					snprintf(local_ip, sizeof(local_ip), "%s", NS_HOTSPOT_HOST_IP);
					NS_announceHotspot(hs_ssid, hs_psk);
					NS_cableStop();
				} else {
					// Leaving an AP up would share one radio and one channel
					// with the network this session is about to run over.
					hosting_hotspot = 0;
					NS_hotspotStop();
					NS_announceHotspot(NULL, NULL);
					if (choice == HOST_CABLE) {
						snprintf(status, sizeof(status), "Starting the USB cable link...");
						render(s);
						char err[128] = "";
						if (!NS_cableStart(err, sizeof(err))) {
							snprintf(status, sizeof(status), "%s", err);
							dirty = 1;
							break;
						}
						status[0] = '\0';
					} else {
						NS_cableStop();
					}
				}

				NS_setArmProtocol(NS_settings()->host_protocol);
				do_arm(NS_ROLE_HOST, NULL);
				dirty = 1;
			}
			break;
		}

		case SCREEN_CONFIG:
			if (step_sel(&config_sel, row_count)) dirty = 1;
			if (PAD_justPressed(BTN_B)) { status[0] = '\0'; screen = SCREEN_MENU; dirty = 1; }
			if (PAD_justPressed(BTN_A)) {
				status[0] = '\0';
				switch (rows[config_sel].id) {
				case CONF_NICKNAME:
					snprintf(nickname_edit, sizeof(nickname_edit), "%s", NS_settings()->nickname);
					kb_reset();
					screen = SCREEN_NICKNAME;
					break;
				case CONF_CORES:    open_core_list(); break;
				case CONF_SETTINGS: settings_sel = 0; screen = SCREEN_SETTINGS; break;
				case CONF_OVERLAY:  overlay_sel = 0; screen = SCREEN_OVERLAY; break;
				case CONF_DEBUG:    debug_sel = 0; screen = SCREEN_DEBUG; break;
				case CONF_OFF:      turn_off_from(NS_PAK_MGBA); break;
				}
				dirty = 1;
			}
			break;

		case SCREEN_NICKNAME: {
			int done = kb_input(nickname_edit, sizeof(nickname_edit), &dirty);
			if (done > 0) {
				NS_sanitizeNickname(nickname_edit);
				snprintf(NS_settings()->nickname, sizeof(NS_settings()->nickname), "%s", nickname_edit);
				NS_settingsSave(); cores_fresh = false;
				screen = SCREEN_CONFIG;
				dirty = 1;
			}
			if (done < 0) { screen = SCREEN_CONFIG; dirty = 1; }
			break;
		}

		case SCREEN_CORE_LIST: {
			if (step_sel(&list_sel, row_count)) {
				while (rows[list_sel].kind == ROW_HEADING) step_sel(&list_sel, row_count);
				dirty = 1;
			}
			if (PAD_justPressed(BTN_B)) {
				bool expanded = false;
				for (int i = 0; i < GROUP_COUNT; i++) {
					expanded |= core_expanded[i];
					core_expanded[i] = false;
				}
				status[0] = '\0';
				if (!expanded) screen = SCREEN_CONFIG;
				else {
					int id = rows[list_sel].id;
					int group = id < 0 ? -id - 1 : CORE_DEFS[id].group;
					build_core_rows();
					for (int i = 0; i < row_count; i++)
						if (rows[i].id == -group - 1 ||
						    (rows[i].id >= 0 && !rows[i].small && CORE_DEFS[rows[i].id].group == group))
							list_sel = i;
				}
				dirty = 1;
				break;
			}
			int direction = lr_step();
			if ((PAD_justPressed(BTN_A) || direction) && list_sel < row_count) {
				int id = rows[list_sel].id;
				if (direction < 0 && id >= 0) {
					int group = CORE_DEFS[id].group;
					core_expanded[group] = false;
					build_core_rows();
					for (int i = 0; i < row_count; i++)
						if (rows[i].id == -group - 1 ||
						    (rows[i].id >= 0 && !rows[i].small && CORE_DEFS[rows[i].id].group == group))
							list_sel = i;
					dirty = 1;
					break;
				}
				if (id < 0) {
					int group = -id - 1;
					if (group < GROUP_COUNT)
						core_expanded[group] = direction ? direction > 0 : !core_expanded[group];
					dirty = 1;
					break;
				}
				const CoreDef* d = &CORE_DEFS[id];
				const CoreState* st = &core_state[id];
				status[0] = '\0';
				switch (d->kind) {
				case CK_SHIM:
				case CK_UNSUPPORTED:
				case CK_SPRUCE_DS:
				case CK_GGLINK:
					break;   /* status only */
				case CK_GAMBATTE:
				case CK_ARMGBA:
				case CK_GBA:
					if (st->more) {
						opt_core = d->kind;
						opt_engine = id;
						opt_sel = 0;
						opt_top = 0;
						screen = SCREEN_CORE_OPTIONS;
					}
					break;
				case CK_MGBA:
					if (!strcmp(st->state, "unavailable")) break;
					if (!st->pak_ok) {
						snprintf(status, sizeof(status), "Could not check MGBA.pak - try again.");
						break;
					}
					pak_status = st->pak;
					opt_core = CK_MGBA;
					opt_engine = id;
					opt_sel = 0;
					screen = SCREEN_CORE_OPTIONS;
					break;
				case CK_DSP:
				case CK_NDS:
					if (!strcmp(st->state, "unavailable")) break;
					ds_row_action(d->kind == CK_DSP ? NS_PAK_DSP : NS_PAK_NDS, st);
					break;
				}
				dirty = 1;
			}
			break;
		}

		case SCREEN_CORE_OPTIONS: {
			if (step_sel(&opt_sel, row_count)) {
				if (rows[opt_sel].kind == ROW_HEADING) step_sel(&opt_sel, row_count);
				dirty = 1;
			}
			if (PAD_justPressed(BTN_B)) { status[0] = '\0'; screen = SCREEN_CORE_LIST; dirty = 1; }
			if (opt_sel >= row_count) break;
			int id = rows[opt_sel].id;
			int direction = lr_step();
			if (rows[opt_sel].kind == ROW_VALUE && (direction || PAD_justPressed(BTN_A))) {
				change_option(id, direction ? direction : 1);
				dirty = 1;
			} else if (id == OPT_INSTANCED && PAD_justPressed(BTN_A)) {
				change_option(id, 1);
				dirty = 1;
			} else if (id == OPT_REMOVE && PAD_justPressed(BTN_A)) {
				pak_kind = NS_PAK_MGBA;
				pak_return = SCREEN_CORE_OPTIONS;
				restore_choice[0] = restore_choice[1] = restore_choice[2] = true;
				restore_sel = 0; restore_then_off = false;
				screen = SCREEN_PAK_RESTORE;
				dirty = 1;
			}
			break;
		}

		case SCREEN_SESSION_CORES: {
			if (step_sel(&sc_sel, row_count)) {
				if (rows[sc_sel].kind == ROW_HEADING) step_sel(&sc_sel, row_count);
				dirty = 1;
			}
			if (!NS_isArmed() || PAD_justPressed(BTN_B)) { status[0] = '\0'; screen = SCREEN_MENU; dirty = 1; break; }
			if (sc_sel >= row_count || rows[sc_sel].id != SC_GBA_MODE) break;
			if (!lr_step() && !PAD_justPressed(BTN_A)) break;
			NS_SessionInfo info;
			bool changeable;
			bool wireless = sc_gba_wireless(&changeable);
			if (!NS_sessionInfo(&info) || info.role != NS_ROLE_HOST) {
				snprintf(status, sizeof(status), "The host chooses the GBA link.");
			} else if (changeable) {
				if (NS_setSessionLinkOption("gba_link_port", wireless ? "cable" : "wireless"))
					snprintf(status, sizeof(status), "GBA link: %s, from the next game.",
					         wireless ? "Link Cable" : "Wireless Adapter");
				else
					snprintf(status, sizeof(status), "Could not change the GBA link.");
			}
			dirty = 1;
			break;
		}

		case SCREEN_OVERLAY:
		case SCREEN_SETTINGS: {
			int* sel = screen == SCREEN_OVERLAY ? &overlay_sel : &settings_sel;
			if (step_sel(sel, row_count)) dirty = 1;
			if (PAD_justPressed(BTN_B)) { status[0] = '\0'; screen = SCREEN_CONFIG; dirty = 1; }
			if (!row_count) break;
			int id = rows[*sel].id;
			int dir = lr_step();
			if (dir) {
				change_setting(id, dir);
				dirty = 1;
			} else if (PAD_justPressed(BTN_A)) {
				if (id == SET_QUICK_MENU && NS_settings()->quick_menu) open_chord();
				else change_setting(id, 1);
				dirty = 1;
			}
			break;
		}

		case SCREEN_CHORD:
			chord_tick();
			dirty = 1;
			break;

		case SCREEN_DEBUG: {
			NS_Settings* c = NS_settings();
			if (step_sel(&debug_sel, row_count)) dirty = 1;
			if (PAD_justPressed(BTN_B)) { status[0] = '\0'; screen = SCREEN_CONFIG; dirty = 1; }
			int id = rows[debug_sel].id;
			bool change = rows[debug_sel].kind == ROW_VALUE ? (lr_step() || PAD_justPressed(BTN_A))
			                                               : PAD_justPressed(BTN_A);
			if (!change) break;
			status[0] = '\0';
			switch (id) {
			case DEBUG_FORCE_COMPAT:
				c->force_compatibility = !c->force_compatibility;
				if (c->force_compatibility) c->compatibility_cores = true;
				NS_settingsSave(); cores_fresh = false;
				break;
			case DEBUG_VERBOSE_LOGS:
				c->verbose_logs = !c->verbose_logs;
				NS_settingsSave(); cores_fresh = false;
				break;
			case DEBUG_SAVE_BACKUPS:
				c->session_save_backups = !c->session_save_backups;
				NS_settingsSave(); cores_fresh = false;
				break;
			case DEBUG_CHECKS:
				check_count = NS_runChecks(checks, 8, &check_worst);
				screen = SCREEN_CHECKS;
				break;
			case DEBUG_RESTORE_WIFI:
				snprintf(status, sizeof(status), "Restoring WiFi...");
				render(s);
				set_progress("Restoring WiFi", "Reconnecting to your network.");
				NS_wifiRestore();
				set_progress("Joining", "This can take up to a minute.");
				wifi_poll(true);
				snprintf(status, sizeof(status), wifi_up
				         ? "Reconnected to %s." : "Could not reconnect - use system WiFi settings.",
				         wifi_ssid);
				break;
			}
			dirty = 1;
			break;
		}

		case SCREEN_PAK_INSTALL:
			if (PAD_justPressed(BTN_UP) || PAD_justPressed(BTN_DOWN)) { prompt_sel = !prompt_sel; dirty = 1; }
			if (PAD_justPressed(BTN_B)) { pak_done(); dirty = 1; }
			if (PAD_justPressed(BTN_A)) {
				if (prompt_sel == 0) run_pak_install();
				else pak_done();
				dirty = 1;
			}
			break;

		case SCREEN_PAK_REMOVE: {
			if (step_sel(&remove_sel, row_count)) dirty = 1;
			if (PAD_justPressed(BTN_B)) { pak_done(); dirty = 1; }
			if (!PAD_justPressed(BTN_A)) break;
			status[0] = '\0';
			switch (rows[remove_sel].id) {
			case REM_NETPLAY:
				if (pak_kind == NS_PAK_DSP) {
					NS_settings()->dsperate = false;
					NS_settingsSave(); cores_fresh = false;
					snprintf(status, sizeof(status), "DSP.pak kept; its games play offline now.");
				} else {
					set_progress("Removing DS local wireless", "Putting NDS.pak's own files back.");
					draw_progress("Restoring", 1, 1);
					if (NS_pakRestore(pak_kind, true, false, false, status, sizeof(status))) {
						NS_settings()->drastic = false;
						NS_settingsSave(); cores_fresh = false;
						snprintf(status, sizeof(status), "NDS.pak has its own launcher back.");
					}
					set_progress("Joining", "This can take up to a minute.");
				}
				pak_done();
				break;
			case REM_DEVICE:
				prompt_sel = 1;   /* deleting is never the default */
				screen = SCREEN_REMOVE_CONFIRM;
				break;
			case REM_BACKUP:
				restore_choice[0] = restore_choice[1] = restore_choice[2] = true;
				restore_sel = 0; restore_then_off = false;
				screen = SCREEN_PAK_RESTORE;
				break;
			default:
				pak_done();
				break;
			}
			dirty = 1;
			break;
		}

		case SCREEN_REMOVE_CONFIRM:
			if (PAD_justPressed(BTN_UP) || PAD_justPressed(BTN_DOWN)) { prompt_sel = !prompt_sel; dirty = 1; }
			if (PAD_justPressed(BTN_B)) { screen = SCREEN_PAK_REMOVE; dirty = 1; }
			if (PAD_justPressed(BTN_A)) {
				if (prompt_sel == 0) {
					char title[48];
					snprintf(title, sizeof(title), "Removing %s", PAK_UI[pak_kind].pak);
					set_progress(title, "Deleting the pak from the card.");
					draw_progress("Deleting", 1, 1);
					if (NS_pakRemove(pak_kind, status, sizeof(status))) {
						if (pak_kind == NS_PAK_DSP) NS_settings()->dsperate = false;
						else NS_settings()->drastic = false;
						NS_settingsSave(); cores_fresh = false;
						snprintf(status, sizeof(status), "%s.pak removed.", PAK_UI[pak_kind].pak);
					}
					set_progress("Joining", "This can take up to a minute.");
					pak_done();
				} else screen = SCREEN_PAK_REMOVE;
				dirty = 1;
			}
			break;

		case SCREEN_VARNISH_CONFIRM:
			if (PAD_justPressed(BTN_B)) { screen = SCREEN_OVERLAY; dirty = 1; }
			if (PAD_justPressed(BTN_A)) {
				set_progress(varnish_state == NS_VARNISH_OUTDATED ? "Updating Varnish" : "Installing Varnish",
				             "Copying Varnish.pak to Tools.");
				draw_progress("Installing", 1, 1);
				status[0] = '\0';
				screen = SCREEN_OVERLAY;
				if (NS_varnishInstall(status, sizeof(status))) {
					NS_Settings* c = NS_settings();
					if (varnish_for == SET_STATUS_ICON) c->status_icon = NS_ICON_PERSISTENT;
					else { c->quick_menu = true; c->quick_keys[0] = c->quick_label[0] = '\0'; }
					NS_settingsSave(); cores_fresh = false;
					screen = SCREEN_VARNISH_REBOOT;
				}
				dirty = 1;
			}
			break;

		case SCREEN_VARNISH_REBOOT:
			if (PAD_justPressed(BTN_B)) {
				snprintf(status, sizeof(status), "Varnish starts after the next reboot.");
				screen = SCREEN_OVERLAY;
				dirty = 1;
			}
			if (PAD_justPressed(BTN_A)) {
				/* NextUI's launcher reboots when a pak exits leaving this. */
				FILE* f = fopen("/tmp/reboot", "w");
				if (f) { fclose(f); sync(); quit = 1; }
				else {
					snprintf(status, sizeof(status), "Could not reboot - restart the device.");
					screen = SCREEN_OVERLAY;
				}
				dirty = 1;
			}
			break;

		case SCREEN_POWERSAVE_CONFIRM:
			if (PAD_justPressed(BTN_B)) { screen = SCREEN_SETTINGS; dirty = 1; }
			if (PAD_justPressed(BTN_A)) {
				/* Blocking for the whole reload; one progress frame says why. */
				set_progress("Disabling Power Saving", "WiFi reconnects when the driver is back.");
				draw_progress("Restarting the WiFi driver", 1, 1);
				NS_Settings* c = NS_settings();
				status[0] = '\0';
				if (NS_wifiPowerSaveReload(true, status, sizeof(status))) {
					c->disable_powersave = true;
					NS_settingsSave(); cores_fresh = false;
					NS_SessionInfo armed;
					if (NS_sessionInfo(&armed)) NS_wifiPowerSaveDisable();
					if (!status[0])
						snprintf(status, sizeof(status), "Power saving off until the device reboots.");
				}
				NS_wifiPowerSaveState(true);   /* the row shows the radio */
				set_progress("Joining", "This can take up to a minute.");
				wifi_poll(true);
				screen = SCREEN_SETTINGS;
				dirty = 1;
			}
			break;

		case SCREEN_PAK_MISMATCH:
			if (PAD_justPressed(BTN_UP) || PAD_justPressed(BTN_DOWN)) { prompt_sel = !prompt_sel; dirty = 1; }
			if (PAD_justPressed(BTN_B)) {
				NS_pakIgnoreMismatch(pak_kind, status, sizeof(status)); pak_done(); dirty = 1;
			}
			if (PAD_justPressed(BTN_A)) {
				if (prompt_sel == 0) {
					char title[48];
					snprintf(title, sizeof(title), "Reinstalling %s", PAK_UI[pak_kind].name);
					set_progress(title, "Preserving your original backup.");
					if (NS_pakInstall(pak_kind, status, sizeof(status)))
						snprintf(status, sizeof(status), "%s reinstalled.", PAK_UI[pak_kind].name);
				} else NS_pakIgnoreMismatch(pak_kind, status, sizeof(status));
				pak_done();
				dirty = 1;
			}
			break;

		case SCREEN_PAK_RESTORE:
			if (pak_kind == NS_PAK_NDS) {
				if (PAD_justPressed(BTN_UP) || PAD_justPressed(BTN_DOWN)) { restore_sel = !restore_sel; dirty = 1; }
				if (PAD_justPressed(BTN_B)) { cancel_restore(); dirty = 1; }
				if (PAD_justPressed(BTN_A)) {
					if (restore_sel == 0) {
						set_progress("Removing DS local wireless", "Putting NDS.pak's own files back.");
						if (NS_pakRestore(pak_kind, true, false, false, status, sizeof(status)))
							pak_restore_done(true);
						else screen = SCREEN_PAK_RESTORE;
					} else pak_restore_done(false);
					dirty = 1;
				}
				break;
			}
			if (PAD_justPressed(BTN_UP))   { restore_sel = (restore_sel + 4) % 5; dirty = 1; }
			if (PAD_justPressed(BTN_DOWN)) { restore_sel = (restore_sel + 1) % 5; dirty = 1; }
			if (PAD_justPressed(BTN_B)) { cancel_restore(); dirty = 1; }
			if (restore_sel < 3 && (lr_step() || PAD_justPressed(BTN_A))) {
				restore_choice[restore_sel] = !restore_choice[restore_sel];
				dirty = 1;
			} else if (PAD_justPressed(BTN_A)) {
				if (restore_sel == 3) {
					char title[48];
					snprintf(title, sizeof(title), "Restoring %s", PAK_UI[pak_kind].name);
					set_progress(title, "Preserving files that would be overwritten.");
					if (NS_pakRestore(pak_kind, restore_choice[0], restore_choice[1], restore_choice[2], status, sizeof(status)))
						pak_restore_done(restore_choice[0]);
					else screen = SCREEN_PAK_RESTORE;
				} else {
					pak_restore_done(false);
				}
				dirty = 1;
			}
			break;

		case SCREEN_CHECKS:
			/* This screen had no input case at all: it drew "B BACK" and
			 * nothing read B, so opening it was a dead end that needed the
			 * device power-cycled. The render switch handles every screen and
			 * this one did not, which is exactly the asymmetry to watch for
			 * when adding a screen. */
			if (PAD_justPressed(BTN_B) || PAD_justPressed(BTN_A)) {
				screen = SCREEN_DEBUG;
				dirty = 1;
			}
			break;

		case SCREEN_JOINING: {
			int n = NS_discoverTick(peers, NS_MAX_PEERS);
			if (join_cable) {
				/* Only hosts reached over the link this visit started. */
				int kept = 0;
				for (int i = 0; i < n; i++) if (peers[i].cable) peers[kept++] = peers[i];
				n = kept;
				static const char* cable_was;
				char detail[96];
				const char* state = NS_cableState(detail, sizeof(detail));
				if (state != cable_was) { cable_was = state; dirty = 1; }
			}
			if (n != peer_count) { peer_count = n; dirty = 1; }
			dedupe_adhoc();
			join_total = peer_count + adhoc_count;
			if (peer_sel >= join_total) peer_sel = join_total ? join_total - 1 : 0;

			if (PAD_justPressed(BTN_UP) && join_total)   { join_auto = false; peer_sel = (peer_sel + join_total - 1) % join_total; dirty = 1; }
			if (PAD_justPressed(BTN_DOWN) && join_total) { join_auto = false; peer_sel = (peer_sel + 1) % join_total; dirty = 1; }
			if (PAD_justPressed(BTN_B)) {
				join_auto = false;
				NS_discoverStop();
				if (join_cable && !NS_isArmed()) {
					snprintf(status, sizeof(status), "Stopping the USB cable link...");
					render(s);
					NS_cableStop();
					status[0] = '\0';
				}
				join_cable = false;
				screen = SCREEN_MENU;
				dirty = 1;
				break;
			}

			/* A scan costs ~2s and briefly steals the radio: on demand, or on a
			 * timer only while nothing has been found - discovery keeps
			 * updating meanwhile. */
			Uint32 now = SDL_GetTicks();
			bool pressed_y = !join_cable && PAD_justPressed(BTN_Y);
			if (pressed_y) join_auto = false;
			if (!join_cable && (pressed_y || (join_total == 0 && now - join_scanned_at >= JOIN_RESCAN_MS))) {
				snprintf(status, sizeof(status), "Scanning for ad hoc networks...");
				render(s);
				adhoc_count = NS_scanAdhoc(adhoc, NS_MAX_PEERS);
				join_scanned_at = now = SDL_GetTicks();
				int scanned_count = adhoc_count;
				dedupe_adhoc();
				join_total = peer_count + adhoc_count;
				if (pressed_y) snprintf(status, sizeof(status), "%d ad hoc network(s) found.", scanned_count);
				else status[0] = '\0';
				dirty = 1;
			}

			if (join_auto) {
				if (join_total == 1) {
					if (!join_single_since) { join_single_since = now; dirty = 1; }
					NS_Peer* only = join_at(0);
					snprintf(status, sizeof(status), "Joining %s - B to cancel.",
					         only->scanned ? only->ssid : only->ip);
					if (now - join_single_since >= JOIN_AUTO_SETTLE_MS &&
					    now - join_opened_at >= JOIN_AUTO_MIN_MS) {
						join_peer(s, 0);
						dirty = 1;
						break;
					}
				} else {
					if (join_single_since) { join_single_since = 0; status[0] = '\0'; dirty = 1; }
					/* Two or more: the user picks, for the rest of this visit. */
					if (join_total > 1) { join_auto = false; status[0] = '\0'; dirty = 1; }
				}
			}

			if (PAD_justPressed(BTN_A) && join_total) {
				join_peer(s, peer_sel);
				dirty = 1;
			}
			break;
		}

		}

#ifndef NETPLAY_SPRUCE
		// spruce's own daemons own sleep and the power button; NextUI's
		// autosleep here suspends the device behind spruce's back.
		PWR_update(&dirty, NULL, NULL, NULL);
#endif

		if (dirty) { render(s); dirty = 0; }
		else GFX_sync();
	}

	NS_announceStop();
	NS_compatServeStop();
	NS_discoverStop();

	QuitSettings();
	if (onboarding_image) SDL_FreeSurface(onboarding_image);
	PWR_quit();
	PAD_quit();
	GFX_quit();
	return 0;
}
