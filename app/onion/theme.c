#include "theme.h"

#include <ctype.h>
#include <math.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <sys/stat.h>

#include <SDL/SDL_image.h>

#include "cJSON.h"
#include "mui/chrome.h"
#include "mui/color.h"
#include "mui/glyphs.h"
#include "mui/image.h"
#include "mui/log.h"
#include "mui/onion.h"
#include "mui/text.h"
#include "mui/theme.h"

#define DEVICE_SDCARD  "/mnt/SDCARD"
#define FALLBACK_SKIN  "miyoo/app/skin/"
#define OVERRIDES      "Saves/CurrentProfile/theme/config.json"
#define MAX_JSON_BYTES (256 * 1024)

#define AMASK 0xFF000000u
#define RMASK 0x00FF0000u
#define GMASK 0x0000FF00u
#define BMASK 0x000000FFu

#define LIST_PAD_X 14

OnionTheme ui_theme;

static bool is_file(const char *path)
{
    struct stat st;
    return stat(path, &st) == 0 && S_ISREG(st.st_mode);
}

static cJSON *read_json(const char *path)
{
    FILE *f = fopen(path, "rb");
    if (!f) return NULL;
    char *buf = malloc(MAX_JSON_BYTES + 1);
    size_t len = buf ? fread(buf, 1, MAX_JSON_BYTES, f) : 0;
    fclose(f);
    if (!buf) return NULL;
    buf[len] = '\0';
    cJSON *root = cJSON_Parse(buf);
    free(buf);
    return root;
}

static const char *json_str(const cJSON *root, const char *obj, const char *key)
{
    if (!root) return NULL;
    const cJSON *o = obj ? cJSON_GetObjectItemCaseSensitive(root, obj) : root;
    const cJSON *v = cJSON_GetObjectItemCaseSensitive(o, key);
    return (cJSON_IsString(v) && v->valuestring[0]) ? v->valuestring : NULL;
}

static bool parse_hex_color(const char *hex, SDL_Color *out)
{
    if (!hex) return false;
    if (*hex == '#') hex++;
    if (strlen(hex) != 6) return false;
    for (int i = 0; i < 6; i++)
        if (!isxdigit((unsigned char)hex[i])) return false;
    unsigned int v = (unsigned int)strtoul(hex, NULL, 16);
    out->r = (Uint8)((v >> 16) & 0xFF);
    out->g = (Uint8)((v >> 8) & 0xFF);
    out->b = (Uint8)(v & 0xFF);
    out->unused = 0;
    return true;
}

static bool read_color(const cJSON *over, const cJSON *cfg, const char *obj, const char *key,
                       SDL_Color *out)
{
    const char *s = json_str(over, obj, key);
    if (s && parse_hex_color(s, out)) return true;
    s = json_str(cfg, obj, key);
    return s && parse_hex_color(s, out);
}

static int color_luma(SDL_Color c)
{
    return (299 * c.r + 587 * c.g + 114 * c.b) / 1000;
}

static int color_contrast(SDL_Color a, SDL_Color b)
{
    int d = color_luma(a) - color_luma(b);
    return d < 0 ? -d : d;
}

/* Loads a PNG as a 32-bit ARGB surface ready for alpha-blended blitting. */
static SDL_Surface *load_png(const char *path)
{
    if (!is_file(path)) return NULL;
    SDL_Surface *raw = IMG_Load(path);
    if (!raw) {
        LOG_WARN("theme: %s: %s", path, IMG_GetError());
        return NULL;
    }
    SDL_Surface *argb = SDL_CreateRGBSurface(SDL_SWSURFACE, raw->w, raw->h, 32,
                                             RMASK, GMASK, BMASK, AMASK);
    if (!argb) {
        SDL_FreeSurface(raw);
        return NULL;
    }
    if (!raw->format->Amask)
        SDL_FillRect(argb, NULL, AMASK);
    SDL_SetAlpha(raw, 0, SDL_ALPHA_OPAQUE);
    SDL_BlitSurface(raw, NULL, argb, NULL);
    SDL_FreeSurface(raw);
    SDL_SetAlpha(argb, SDL_SRCALPHA, SDL_ALPHA_OPAQUE);
    return argb;
}

static SDL_Surface *load_skin(const char *theme_dir, const char *sdcard, const char *name)
{
    char path[640];
    snprintf(path, sizeof path, "%sskin/%s", theme_dir, name);
    SDL_Surface *s = load_png(path);
    if (s) return s;
    snprintf(path, sizeof path, "%s/" FALLBACK_SKIN "%s", sdcard, name);
    return load_png(path);
}

/* Scales an ARGB8888 surface to exact dw x dh using bilinear / box sampling. */
static SDL_Surface *scale_surface(SDL_Surface *src, int dw, int dh)
{
    if (!src || dw <= 0 || dh <= 0) return NULL;
    SDL_Surface *dst = SDL_CreateRGBSurface(SDL_SWSURFACE, dw, dh, 32, RMASK, GMASK, BMASK, AMASK);
    if (!dst) return NULL;

    const int sw = src->w, sh = src->h;
    SDL_LockSurface(src);
    SDL_LockSurface(dst);
    for (int dy = 0; dy < dh; dy++) {
        int sy = dy * sh / dh;
        if (sy >= sh) sy = sh - 1;
        const Uint32 *srow = (const Uint32 *)((const Uint8 *)src->pixels + sy * src->pitch);
        Uint32 *drow = (Uint32 *)((Uint8 *)dst->pixels + dy * dst->pitch);
        for (int dx = 0; dx < dw; dx++) {
            int sx = dx * sw / dw;
            if (sx >= sw) sx = sw - 1;
            drow[dx] = srow[sx];
        }
    }
    SDL_UnlockSurface(dst);
    SDL_UnlockSurface(src);
    SDL_SetAlpha(dst, SDL_SRCALPHA, SDL_ALPHA_OPAQUE);
    return dst;
}

/* Trims transparent padding from an ARGB surface and area-average downscales
 * it to fit inside max_w x max_h (keeping aspect ratio). */
static SDL_Surface *trim_and_fit_icon(SDL_Surface *src, int max_w, int max_h)
{
    if (!src || src->w <= 0 || src->h <= 0) return NULL;
    int x0 = src->w, y0 = src->h, x1 = -1, y1 = -1;
    SDL_LockSurface(src);
    for (int y = 0; y < src->h; y++) {
        const Uint32 *row = (const Uint32 *)((const Uint8 *)src->pixels + y * src->pitch);
        for (int x = 0; x < src->w; x++) {
            if ((row[x] >> 24) >= 16) {
                if (x < x0) x0 = x;
                if (x > x1) x1 = x;
                if (y < y0) y0 = y;
                if (y > y1) y1 = y;
            }
        }
    }
    if (x1 < x0 || y1 < y0) {
        SDL_UnlockSurface(src);
        return NULL;
    }
    int cw = x1 - x0 + 1, ch = y1 - y0 + 1;
    int dw = cw, dh = ch;
    if (dw > max_w || dh > max_h) {
        dw = max_w;
        dh = ch * max_w / cw;
        if (dh > max_h) {
            dh = max_h;
            dw = cw * max_h / ch;
        }
    }
    if (dw < 1) dw = 1;
    if (dh < 1) dh = 1;

    SDL_Surface *dst = SDL_CreateRGBSurface(SDL_SWSURFACE, dw, dh, 32, RMASK, GMASK, BMASK, AMASK);
    if (!dst) {
        SDL_UnlockSurface(src);
        return NULL;
    }
    SDL_LockSurface(dst);
    for (int dy = 0; dy < dh; dy++) {
        int sy0 = y0 + dy * ch / dh;
        int sy1 = y0 + (dy + 1) * ch / dh;
        if (sy1 <= sy0) sy1 = sy0 + 1;
        Uint32 *drow = (Uint32 *)((Uint8 *)dst->pixels + dy * dst->pitch);
        for (int dx = 0; dx < dw; dx++) {
            int sx0 = x0 + dx * cw / dw;
            int sx1 = x0 + (dx + 1) * cw / dw;
            if (sx1 <= sx0) sx1 = sx0 + 1;
            Uint32 a = 0, r = 0, g = 0, b = 0, cnt = 0;
            for (int sy = sy0; sy < sy1; sy++) {
                const Uint32 *srow = (const Uint32 *)((const Uint8 *)src->pixels + sy * src->pitch);
                for (int sx = sx0; sx < sx1; sx++) {
                    Uint32 p = srow[sx];
                    a += p >> 24;
                    r += (p >> 16) & 0xFF;
                    g += (p >> 8) & 0xFF;
                    b += p & 0xFF;
                    cnt++;
                }
            }
            drow[dx] = ((a / cnt) << 24) | ((r / cnt) << 16) | ((g / cnt) << 8) | (b / cnt);
        }
    }
    SDL_UnlockSurface(dst);
    SDL_UnlockSurface(src);
    SDL_SetAlpha(dst, SDL_SRCALPHA, SDL_ALPHA_OPAQUE);
    return dst;
}

static SDL_Surface *load_skin_icon(const char *theme_dir, const char *sdcard, const char *name,
                                   int max_w, int max_h)
{
    SDL_Surface *raw = load_skin(theme_dir, sdcard, name);
    if (!raw) return NULL;
    SDL_Surface *out = trim_and_fit_icon(raw, max_w, max_h);
    SDL_FreeSurface(raw);
    return out;
}

/* Cached system status for the Onion top bar (refreshed every 2 seconds). */
typedef struct {
    Uint32 updated_at;
    int batt_pct;    /* 0..100, or -1 if unknown */
    bool charging;
    int wifi_bars;   /* 0 = disconnected, 1..4 = signal strength */
} BarStatus;

static BarStatus bar_status;

static void refresh_bar_status(void)
{
    Uint32 now = SDL_GetTicks();
    if (bar_status.updated_at && now - bar_status.updated_at < 2000) return;
    bar_status.updated_at = now ? now : 1;

    /* Battery: Onion's batmon writes 0..100 (or 500 when charging) to /tmp/percBat. */
    bar_status.batt_pct = -1;
    bar_status.charging = false;
    FILE *f = fopen("/tmp/percBat", "r");
    if (f) {
        int v = -1;
        if (fscanf(f, "%d", &v) == 1) {
            if (v >= 500) {
                bar_status.charging = true;
                bar_status.batt_pct = 100;
            } else if (v >= 0 && v <= 100) {
                bar_status.batt_pct = v;
            }
        }
        fclose(f);
    }
    if (bar_status.batt_pct < 0) {
        f = fopen("/sys/class/power_supply/battery/capacity", "r");
        if (f) {
            int v = -1;
            if (fscanf(f, "%d", &v) == 1 && v >= 0 && v <= 100) bar_status.batt_pct = v;
            fclose(f);
        }
    }

    /* Wi-Fi signal: read /proc/net/wireless for wlan0 dBm, else /tmp/wifi-status.txt. */
    bar_status.wifi_bars = 0;
    int rssi = -999;
    f = fopen("/proc/net/wireless", "r");
    if (f) {
        char line[256];
        while (fgets(line, sizeof line, f)) {
            char *p = strstr(line, "wlan0:");
            if (!p) continue;
            unsigned st = 0;
            float link = 0.0f, level = 0.0f;
            if (sscanf(p + 6, "%x %f %f", &st, &link, &level) == 3 && level > -250.0f && level < 0.0f)
                rssi = (int)level;
            break;
        }
        fclose(f);
    }
    if (rssi == -999) {
        f = fopen("/tmp/wifi-status.txt", "r");
        if (f) {
            char line[256];
            bool completed = false;
            int file_rssi = -999;
            while (fgets(line, sizeof line, f)) {
                if (!strncmp(line, "wpa_state=COMPLETED", 19)) completed = true;
                else if (!strncmp(line, "RSSI=", 5)) file_rssi = atoi(line + 5);
            }
            fclose(f);
            if (completed) rssi = (file_rssi > -250 && file_rssi < 0) ? file_rssi : -60;
        }
    }
    if (rssi > -250) {
        if (rssi >= -55) bar_status.wifi_bars = 4;
        else if (rssi >= -67) bar_status.wifi_bars = 3;
        else if (rssi >= -78) bar_status.wifi_bars = 2;
        else bar_status.wifi_bars = 1;
    }
}

/* Samples average opaque color in the central band of an ARGB surface. */
static bool sample_surface_color(SDL_Surface *s, SDL_Color *out)
{
    if (!s || s->w <= 0 || s->h <= 0) return false;
    int x0 = s->w / 4, x1 = s->w * 3 / 4;
    int y0 = s->h / 4, y1 = s->h * 3 / 4;
    if (x1 <= x0) { x0 = 0; x1 = s->w; }
    if (y1 <= y0) { y0 = 0; y1 = s->h; }
    unsigned long long sr = 0, sg = 0, sb = 0, cnt = 0;
    SDL_LockSurface(s);
    for (int y = y0; y < y1; y += 2) {
        const Uint32 *row = (const Uint32 *)((const Uint8 *)s->pixels + y * s->pitch);
        for (int x = x0; x < x1; x += 2) {
            Uint32 p = row[x];
            Uint32 a = p >> 24;
            if (a < 128) continue;
            sr += (p >> 16) & 0xFF;
            sg += (p >> 8) & 0xFF;
            sb += p & 0xFF;
            cnt++;
        }
    }
    SDL_UnlockSurface(s);
    if (!cnt) return false;
    out->r = (Uint8)(sr / cnt);
    out->g = (Uint8)(sg / cnt);
    out->b = (Uint8)(sb / cnt);
    out->unused = 0;
    return true;
}

void ui_theme_init(const char *sdcard, Gfx *gfx)
{
    memset(&ui_theme, 0, sizeof ui_theme);
    /* Start with Miyoo-UI defaults */
    ui_theme.bg = C_BG;
    ui_theme.panel = C_PANEL;
    ui_theme.rule = C_RULE;
    ui_theme.title_fg = C_WHITE;
    ui_theme.text_fg = C_WHITE;
    ui_theme.dim_fg = C_DIM;
    ui_theme.value_fg = C_DIM;
    ui_theme.hint_fg = C_DIM;
    ui_theme.accent = C_ACCENT;
    ui_theme.sel_bg = C_HIGHLIGHT;
    ui_theme.sel_fg = color_text_on(C_HIGHLIGHT);
    ui_theme.sel_dim = color_mix(ui_theme.sel_fg, ui_theme.sel_bg, 80);
    ui_theme.header_h = CHROME_HEADER_H;
    ui_theme.footer_h = CHROME_FOOTER_H;

    if (!sdcard) sdcard = DEVICE_SDCARD;
    char dir[512], path[640];
    onion_theme_dir(sdcard, dir, sizeof dir);

    snprintf(path, sizeof path, "%sconfig.json", dir);
    cJSON *cfg = read_json(path);
    snprintf(path, sizeof path, "%s/" OVERRIDES, sdcard);
    cJSON *over = read_json(path);

    /* Load skin assets */
    SDL_Surface *bg_raw = load_skin(dir, sdcard, "background.png");
    if (bg_raw) {
        if (bg_raw->w != SCREEN_W || bg_raw->h != SCREEN_H) {
            ui_theme.bg_img = scale_surface(bg_raw, SCREEN_W, SCREEN_H);
            SDL_FreeSurface(bg_raw);
        } else {
            ui_theme.bg_img = bg_raw;
        }
        /* Background is opaque; drop per-pixel alpha for fast blitting. */
        if (ui_theme.bg_img) {
            SDL_Surface *opt = SDL_DisplayFormat(ui_theme.bg_img);
            if (opt) {
                SDL_FreeSurface(ui_theme.bg_img);
                ui_theme.bg_img = opt;
            }
        }
    }

    ui_theme.header_img = load_skin(dir, sdcard, "bg-title.png");
    if (ui_theme.header_img) {
        int h = ui_theme.header_img->h;
        if (h >= 40 && h <= 76) ui_theme.header_h = h;
    }

    ui_theme.footer_img = load_skin(dir, sdcard, "tips-bar-bg.png");
    if (ui_theme.footer_img) {
        int h = ui_theme.footer_img->h;
        if (h >= 34 && h <= 68) ui_theme.footer_h = h;
    }

    ui_theme.row_sel_l = load_skin(dir, sdcard, "bg-list-l.png");
    ui_theme.row_sel_s = load_skin(dir, sdcard, "bg-list-s.png");
    ui_theme.div_h = load_skin(dir, sdcard, "div-line-h.png");

    /* Sample background luminance to adapt dark vs light themes */
    SDL_Surface *bg_probe = load_skin(dir, sdcard, "background.png");
    if (bg_probe) {
        if (sample_surface_color(bg_probe, &ui_theme.bg))
            ui_theme.light_bg = color_luma(ui_theme.bg) > 140;
        SDL_FreeSurface(bg_probe);
    }

    /* Parse colors from theme config.json */
    read_color(over, cfg, "title", "color", &ui_theme.title_fg);
    read_color(over, cfg, "list", "color", &ui_theme.text_fg);

    if (!read_color(over, cfg, "list", "valuecolor", &ui_theme.value_fg))
        ui_theme.value_fg = color_mix(ui_theme.text_fg, ui_theme.bg, 95);

    ui_theme.dim_fg = color_mix(ui_theme.text_fg, ui_theme.bg, 105);

    if (!read_color(over, cfg, "hint", "color", &ui_theme.hint_fg))
        ui_theme.hint_fg = ui_theme.dim_fg;
    /* Some themes (like NanoSwitch Dark) set hint.color very dark or hide hints;
     * ensure our footer hints stay legible against the footer bar. */
    SDL_Color footer_bg = ui_theme.bg;
    if (ui_theme.footer_img) sample_surface_color(ui_theme.footer_img, &footer_bg);
    if (color_contrast(ui_theme.hint_fg, footer_bg) < 55)
        ui_theme.hint_fg = color_text_on(footer_bg);

    /* Sample selected row bar for sel_bg and accent */
    SDL_Surface *sel_probe = ui_theme.row_sel_l ? ui_theme.row_sel_l : ui_theme.row_sel_s;
    bool has_sel_sample = sel_probe && sample_surface_color(sel_probe, &ui_theme.sel_bg);

    bool has_search_color = read_color(over, cfg, "gamelist", "searchColor", &ui_theme.accent);
    if (!has_search_color && has_sel_sample)
        ui_theme.accent = ui_theme.sel_bg;
    /* Ensure accent has enough contrast against background for headings/dots */
    if (color_contrast(ui_theme.accent, ui_theme.bg) < 45)
        ui_theme.accent = ui_theme.light_bg ? color_mix(ui_theme.bg, C_DARK, 170)
                                            : color_mix(ui_theme.bg, C_WHITE, 190);

    /* Selected row text color */
    SDL_Color grid_sel;
    if (read_color(over, cfg, "grid", "selectedcolor", &grid_sel) &&
        color_contrast(grid_sel, ui_theme.sel_bg) >= 70) {
        ui_theme.sel_fg = grid_sel;
    } else if (color_contrast(ui_theme.text_fg, ui_theme.sel_bg) >= 85) {
        ui_theme.sel_fg = ui_theme.text_fg;
    } else {
        ui_theme.sel_fg = color_text_on(ui_theme.sel_bg);
    }
    ui_theme.sel_dim = color_mix(ui_theme.sel_fg, ui_theme.sel_bg, 85);

    /* Panel and rule colors derived from background */
    if (ui_theme.light_bg) {
        ui_theme.panel = color_mix(ui_theme.bg, C_WHITE, 140);
        ui_theme.rule = color_mix(ui_theme.bg, C_DARK, 70);
    } else {
        ui_theme.panel = color_mix(ui_theme.bg, C_WHITE, 26);
        ui_theme.rule = color_mix(ui_theme.bg, C_WHITE, 55);
    }

    /* Optional title font (if different from list font) */
    const char *tfont = json_str(over, "title", "font");
    if (!tfont) tfont = json_str(cfg, "title", "font");
    if (tfont && gfx) {
        char cand[640];
        if (tfont[0] == '/')
            snprintf(cand, sizeof cand, "%s", tfont);
        else
            snprintf(cand, sizeof cand, "%s%s", dir, tfont);
        if (strcmp(cand, gfx->font_path) != 0 && is_file(cand))
            ui_theme.title_font = TTF_OpenFont(cand, gfx->sizes.normal);
    }

    /* Top bar battery & Wi-Fi icons from skin/ */
    static const char *const BATT_FILES[6] = {
        "power-0%-icon.png", "power-20%-icon.png", "power-50%-icon.png",
        "power-80%-icon.png", "power-full-icon.png", "ic-power-charge-100%.png",
    };
    for (int i = 0; i < 6; i++)
        ui_theme.batt_icons[i] = load_skin_icon(dir, sdcard, BATT_FILES[i], 38, 30);
    if (!ui_theme.batt_icons[5])
        ui_theme.batt_icons[5] = load_skin_icon(dir, sdcard, "charging-05.png", 38, 30);

    static const char *const WIFI_FILES[4] = {
        "icon-wifi-signal-01.png", "icon-wifi-signal-02.png",
        "icon-wifi-signal-03.png", "icon-wifi-signal-04.png",
    };
    for (int i = 0; i < 4; i++)
        ui_theme.wifi_icons[i] = load_skin_icon(dir, sdcard, WIFI_FILES[i], 30, 26);
    if (!ui_theme.wifi_icons[3]) {
        SDL_Surface *conn = load_skin_icon(dir, sdcard, "icon-wifi-connected.png", 30, 26);
        if (conn) ui_theme.wifi_icons[3] = conn;
    }

    /* Battery percentage config from theme */
    ui_theme.batt_visible = true;
    ui_theme.batt_onleft = false;
    ui_theme.batt_fg = ui_theme.title_fg;
    int batt_size = 18;
    const cJSON *bp_src = over ? cJSON_GetObjectItemCaseSensitive(over, "batteryPercentage") : NULL;
    const cJSON *bp_cfg = cfg ? cJSON_GetObjectItemCaseSensitive(cfg, "batteryPercentage") : NULL;
    const cJSON *bp = bp_src ? bp_src : bp_cfg;
    if (cJSON_IsObject(bp)) {
        const cJSON *vis = cJSON_GetObjectItemCaseSensitive(bp, "visible");
        if (cJSON_IsBool(vis)) ui_theme.batt_visible = cJSON_IsTrue(vis);
        const cJSON *onl = cJSON_GetObjectItemCaseSensitive(bp, "onleft");
        if (cJSON_IsBool(onl)) ui_theme.batt_onleft = cJSON_IsTrue(onl);
        const cJSON *sz = cJSON_GetObjectItemCaseSensitive(bp, "size");
        if (cJSON_IsNumber(sz) && sz->valueint >= 12 && sz->valueint <= 26)
            batt_size = sz->valueint;
    }
    read_color(over, cfg, "batteryPercentage", "color", &ui_theme.batt_fg);

    const char *bfont = json_str(over, "batteryPercentage", "font");
    if (!bfont) bfont = json_str(cfg, "batteryPercentage", "font");
    if (!bfont) bfont = tfont;
    if (bfont && gfx) {
        char cand[640];
        if (bfont[0] == '/')
            snprintf(cand, sizeof cand, "%s", bfont);
        else
            snprintf(cand, sizeof cand, "%s%s", dir, bfont);
        if (is_file(cand))
            ui_theme.batt_font = TTF_OpenFont(cand, batt_size);
    }

    ui_theme.loaded = ui_theme.bg_img || ui_theme.header_img || ui_theme.row_sel_l || cfg;
    LOG_INFO("theme: %s (bg=%d,%d,%d light=%d hdr=%d ftr=%d skin=%d)",
             dir, ui_theme.bg.r, ui_theme.bg.g, ui_theme.bg.b,
             ui_theme.light_bg, ui_theme.header_h, ui_theme.footer_h,
             ui_theme.bg_img != NULL);

    cJSON_Delete(cfg);
    cJSON_Delete(over);
}

void ui_theme_set_app_icon(const char *path)
{
    if (ui_theme.app_icon) {
        SDL_FreeSurface(ui_theme.app_icon);
        ui_theme.app_icon = NULL;
    }
    if (!path || !path[0]) return;
    int max_h = ui_theme.header_h - 18;
    if (max_h < 24) max_h = 24;
    if (max_h > 38) max_h = 38;
    ui_theme.app_icon = image_load_fit(path, max_h, max_h);
}

void ui_theme_quit(void)
{
    if (ui_theme.bg_img) SDL_FreeSurface(ui_theme.bg_img);
    if (ui_theme.header_img) SDL_FreeSurface(ui_theme.header_img);
    if (ui_theme.footer_img) SDL_FreeSurface(ui_theme.footer_img);
    if (ui_theme.row_sel_l) SDL_FreeSurface(ui_theme.row_sel_l);
    if (ui_theme.row_sel_s) SDL_FreeSurface(ui_theme.row_sel_s);
    if (ui_theme.div_h) SDL_FreeSurface(ui_theme.div_h);
    if (ui_theme.row_sel_cache) SDL_FreeSurface(ui_theme.row_sel_cache);
    if (ui_theme.title_font) TTF_CloseFont(ui_theme.title_font);
    if (ui_theme.batt_font) TTF_CloseFont(ui_theme.batt_font);
    if (ui_theme.app_icon) SDL_FreeSurface(ui_theme.app_icon);
    for (int i = 0; i < 6; i++)
        if (ui_theme.batt_icons[i]) SDL_FreeSurface(ui_theme.batt_icons[i]);
    for (int i = 0; i < 4; i++)
        if (ui_theme.wifi_icons[i]) SDL_FreeSurface(ui_theme.wifi_icons[i]);
    memset(&ui_theme, 0, sizeof ui_theme);
}

static SDL_Surface *pick_batt_icon(void)
{
    if (bar_status.charging && ui_theme.batt_icons[5]) return ui_theme.batt_icons[5];
    int p = bar_status.batt_pct;
    if (p < 0) return NULL;
    int idx = p > 90 ? 4 : p > 65 ? 3 : p > 35 ? 2 : p > 10 ? 1 : 0;
    return ui_theme.batt_icons[idx];
}

static SDL_Surface *pick_wifi_icon(void)
{
    if (bar_status.wifi_bars <= 0) return NULL;
    int idx = bar_status.wifi_bars - 1;
    if (idx > 3) idx = 3;
    if (ui_theme.wifi_icons[idx]) return ui_theme.wifi_icons[idx];
    for (int i = 3; i >= 0; i--)
        if (ui_theme.wifi_icons[i]) return ui_theme.wifi_icons[i];
    return NULL;
}

void ui_chrome_draw(Gfx *gfx, TTF_Font *icons, const char *title, const char *right,
                    const char *hint)
{
    refresh_bar_status();

    if (ui_theme.bg_img)
        gfx_blit(gfx, ui_theme.bg_img, 0, 0);
    else
        gfx_fill(gfx, NULL, ui_theme.bg);

    if (ui_theme.header_img) {
        gfx_blit(gfx, ui_theme.header_img, 0, 0);
    } else {
        SDL_Rect rule = {CHROME_MARGIN / 2, (Sint16)(ui_theme.header_h - 1),
                         SCREEN_W - CHROME_MARGIN, 1};
        gfx_fill(gfx, &rule, ui_theme.rule);
    }

    int hdr_h = ui_theme.header_h;
    int rx = SCREEN_W - 14;

    /* Right side of top bar: battery percentage + icon, Wi-Fi icon, then optional note */
    TTF_Font *bf = ui_theme.batt_font ? ui_theme.batt_font : gfx->font_small;
    SDL_Surface *bicon = pick_batt_icon();
    char pct_buf[16] = "";
    if (ui_theme.batt_visible && !bar_status.charging && bar_status.batt_pct >= 0)
        snprintf(pct_buf, sizeof pct_buf, "%d%%", bar_status.batt_pct);

    if (!ui_theme.batt_onleft) {
        if (pct_buf[0]) {
            int pw = gfx_text_width(bf, pct_buf);
            int py = (hdr_h - TTF_FontHeight(bf)) / 2;
            gfx_text(gfx, bf, pct_buf, rx, py, ui_theme.batt_fg, 0, ALIGN_RIGHT);
            rx -= pw + 6;
        }
        if (bicon) {
            rx -= bicon->w;
            gfx_blit(gfx, bicon, rx, (hdr_h - bicon->h) / 2);
            rx -= 10;
        }
    } else {
        if (bicon) {
            rx -= bicon->w;
            gfx_blit(gfx, bicon, rx, (hdr_h - bicon->h) / 2);
            rx -= 6;
        }
        if (pct_buf[0]) {
            int pw = gfx_text_width(bf, pct_buf);
            int py = (hdr_h - TTF_FontHeight(bf)) / 2;
            gfx_text(gfx, bf, pct_buf, rx, py, ui_theme.batt_fg, 0, ALIGN_RIGHT);
            rx -= pw + 10;
        }
    }

    SDL_Surface *wicon = pick_wifi_icon();
    if (wicon) {
        rx -= wicon->w;
        gfx_blit(gfx, wicon, rx, (hdr_h - wicon->h) / 2);
        rx -= 12;
    }

    if (right && right[0]) {
        int rw = gfx_text_width(gfx->font_small, right);
        int ry = (hdr_h - TTF_FontHeight(gfx->font_small)) / 2;
        SDL_Color right_fg = color_mix(ui_theme.title_fg, ui_theme.bg, 75);
        gfx_text(gfx, gfx->font_small, right, rx, ry, right_fg, 0, ALIGN_RIGHT);
        rx -= rw + 14;
    }

    /* Left side of top bar: app icon + title */
    int lx = CHROME_MARGIN;
    if (ui_theme.app_icon) {
        lx = 14;
        gfx_blit(gfx, ui_theme.app_icon, lx, (hdr_h - ui_theme.app_icon->h) / 2);
        lx += ui_theme.app_icon->w + 10;
    }

    TTF_Font *tf = ui_theme.title_font ? ui_theme.title_font : gfx->font;
    int title_w = rx - lx;
    if (title_w < 40) title_w = 40;
    int title_y = (hdr_h - TTF_FontHeight(tf)) / 2;
    if (title && title[0])
        gfx_text(gfx, tf, title, lx, title_y, ui_theme.title_fg, title_w, ALIGN_LEFT);

    if (ui_theme.footer_img)
        gfx_blit(gfx, ui_theme.footer_img, 0, SCREEN_H - ui_theme.footer_h);

    if (hint && hint[0]) {
        int y = SCREEN_H - ui_theme.footer_h +
                (ui_theme.footer_h - TTF_FontHeight(gfx->font_small)) / 2;
        glyph_hint(gfx, gfx->font_small, icons, hint, SCREEN_W / 2, y, ui_theme.hint_fg);
    }
}

SDL_Rect ui_content_rect(void)
{
    int y = ui_theme.header_h + (ui_theme.header_img ? 2 : 8);
    int bottom = SCREEN_H - ui_theme.footer_h - (ui_theme.footer_img ? 2 : 4);
    SDL_Rect r = {CHROME_MARGIN, (Sint16)y, SCREEN_W - 2 * CHROME_MARGIN, (Uint16)(bottom - y)};
    return r;
}

static SDL_Surface *get_row_sel_surface(int w, int h, bool tall)
{
    SDL_Surface *src = tall ? (ui_theme.row_sel_l ? ui_theme.row_sel_l : ui_theme.row_sel_s)
                            : (ui_theme.row_sel_s ? ui_theme.row_sel_s : ui_theme.row_sel_l);
    if (!src) return NULL;
    if (ui_theme.row_sel_cache && ui_theme.row_sel_cache_w == w &&
        ui_theme.row_sel_cache_h == h && ui_theme.row_sel_cache_tall == tall)
        return ui_theme.row_sel_cache;
    if (ui_theme.row_sel_cache) SDL_FreeSurface(ui_theme.row_sel_cache);
    ui_theme.row_sel_cache = scale_surface(src, w, h);
    ui_theme.row_sel_cache_w = w;
    ui_theme.row_sel_cache_h = h;
    ui_theme.row_sel_cache_tall = tall;
    return ui_theme.row_sel_cache;
}

bool ui_list_draw(Gfx *gfx, List *list, SDL_Rect area)
{
    bool has_desc = false;
    for (int i = 0; i < list->count; i++)
        if (list->rows[i].desc[0]) { has_desc = true; break; }

    int row_h = list_row_height(gfx, list);
    int rows = area.h / row_h;
    if (rows < 1) rows = 1;
    list->page = rows;

    if (list->selected >= 0) {
        int want_top = list->selected;
        if (want_top > 0 && list->rows[want_top - 1].kind == LIST_HEADING) want_top--;
        if (want_top < list->top) list->top = want_top;
        if (list->selected >= list->top + rows) list->top = list->selected - rows + 1;
    }
    if (list->top > list->count - rows) list->top = list->count - rows;
    if (list->top < 0) list->top = 0;

    bool use_skin = ui_theme.bg_img != NULL;
    bool scrolling = false;
    int label_h = TTF_FontHeight(gfx->font);

    for (int i = 0; i < rows && list->top + i < list->count; i++) {
        int index = list->top + i;
        ListRow *row = &list->rows[index];
        int ry = area.y + i * row_h;
        int rh = use_skin ? row_h : row_h - 4;
        SDL_Rect r = {area.x, (Sint16)ry, area.w, (Uint16)rh};
        bool sel = index == list->selected;

        if (row->kind == LIST_HEADING) {
            int y = ry + rh - TTF_FontHeight(gfx->font_small) - 6;
            gfx_text(gfx, gfx->font_small, row->label, r.x + LIST_PAD_X, y, ui_theme.accent,
                     r.w - 2 * LIST_PAD_X, ALIGN_LEFT);
            if (ui_theme.div_h) {
                gfx_blit(gfx, ui_theme.div_h, 0, ry + rh - ui_theme.div_h->h);
            } else {
                SDL_Rect rule = {r.x, (Sint16)(ry + rh - 1), r.w, 1};
                gfx_fill(gfx, &rule, ui_theme.rule);
            }
            continue;
        }

        if (sel) {
            SDL_Surface *bar = get_row_sel_surface(SCREEN_W, rh, has_desc);
            if (bar) {
                gfx_blit(gfx, bar, 0, ry);
            } else {
                gfx_fill(gfx, &r, ui_theme.sel_bg);
            }
        } else if (!use_skin) {
            gfx_fill(gfx, &r, ui_theme.panel);
        } else if (ui_theme.div_h && i + 1 < rows && index + 1 < list->count) {
            gfx_blit(gfx, ui_theme.div_h, 0, ry + rh - ui_theme.div_h->h);
        }

        SDL_Color fg = sel ? ui_theme.sel_fg : ui_theme.text_fg;
        SDL_Color val_fg = sel ? ui_theme.sel_fg : ui_theme.value_fg;
        SDL_Color dim = sel ? ui_theme.sel_dim : ui_theme.dim_fg;
        if (row->kind == LIST_DISABLED) {
            fg = val_fg = dim = ui_theme.dim_fg;
        }

        int text_x = r.x + LIST_PAD_X;
        int text_w = r.w - 2 * LIST_PAD_X;
        int value_w = 0;
        int label_y = row->desc[0] ? ry + 7 : ry + (rh - label_h) / 2;

        if (row->value[0]) {
            value_w = gfx_text_width(gfx->font_small, row->value);
            if (value_w > text_w / 2) value_w = text_w / 2;
            int vy = row->desc[0]
                ? ry + (label_h + 14 - TTF_FontHeight(gfx->font_small)) / 2
                : ry + (rh - TTF_FontHeight(gfx->font_small)) / 2;
            gfx_text(gfx, gfx->font_small, row->value, r.x + r.w - LIST_PAD_X, vy, val_fg, value_w,
                     ALIGN_RIGHT);
            value_w += 16;
        }
        if (sel) {
            Uint32 t = SDL_GetTicks() - list->selected_at;
            scrolling |= gfx_text_scroll(gfx, gfx->font, row->label, text_x, label_y,
                                         text_w - value_w, fg, ALIGN_LEFT, t);
        } else {
            gfx_text(gfx, gfx->font, row->label, text_x, label_y, fg, text_w - value_w,
                     ALIGN_LEFT);
        }
        if (row->desc[0]) {
            int dy = label_y + label_h;
            if (sel) {
                Uint32 t = SDL_GetTicks() - list->selected_at;
                scrolling |= gfx_text_scroll(gfx, gfx->font_small, row->desc, text_x, dy, text_w,
                                             dim, ALIGN_LEFT, t);
            } else {
                gfx_text(gfx, gfx->font_small, row->desc, text_x, dy, dim, text_w, ALIGN_LEFT);
            }
        }
    }

    if (list->count > rows) {
        int track_h = rows * row_h - 4;
        int bar_h = track_h * rows / list->count;
        if (bar_h < 12) bar_h = 12;
        int bar_y = area.y + (track_h - bar_h) * list->top / (list->count - rows);
        SDL_Rect track = {(Sint16)(area.x + area.w + 8), (Sint16)area.y, 4, (Uint16)track_h};
        SDL_Rect bar = {track.x, (Sint16)bar_y, 4, (Uint16)bar_h};
        gfx_fill(gfx, &track, ui_theme.panel);
        gfx_fill(gfx, &bar, ui_theme.dim_fg);
    }
    return scrolling;
}

#define DIALOG_W     520
#define DIALOG_PAD   24
#define DIALOG_LINES 10

void ui_dialog_draw(Gfx *gfx, const char *title, const char *text)
{
    int line_h = TTF_FontLineSkip(gfx->font_small) + 3;
    int text_w = DIALOG_W - 2 * DIALOG_PAD;
    char lines[DIALOG_LINES][TEXT_LINE_MAX];
    int n = text_wrap(gfx->font_small, text, text_w, lines, DIALOG_LINES);

    int title_h = title && title[0] ? TTF_FontHeight(gfx->font) + 12 : 0;
    int h = DIALOG_PAD * 2 + title_h + n * line_h;
    SDL_Rect r = {(SCREEN_W - DIALOG_W) / 2, (Sint16)((SCREEN_H - h) / 2), DIALOG_W, (Uint16)h};
    gfx_fill(gfx, &r, ui_theme.panel);
    gfx_border_on(gfx->screen, &r, 2, ui_theme.rule);

    int y = r.y + DIALOG_PAD;
    if (title_h) {
        gfx_text(gfx, gfx->font, title, SCREEN_W / 2, y, ui_theme.accent, text_w, ALIGN_CENTER);
        y += title_h;
    }
    for (int i = 0; i < n; i++)
        gfx_text(gfx, gfx->font_small, lines[i], SCREEN_W / 2, y + i * line_h, ui_theme.text_fg,
                 text_w, ALIGN_CENTER);
}

void ui_busy_draw(Gfx *gfx, int cx, int cy, int frame, const char *text)
{
    const int dots = 8, radius = 20, size = 6;
    for (int i = 0; i < dots; i++) {
        double a = 2 * M_PI * i / dots;
        int x = cx + (int)lround(cos(a) * radius) - size / 2;
        int y = cy + (int)lround(sin(a) * radius) - size / 2;
        bool lit = i == frame % dots || i == (frame + dots - 1) % dots;
        SDL_Rect d = {(Sint16)x, (Sint16)y, size, size};
        gfx_fill(gfx, &d, lit ? ui_theme.accent : ui_theme.rule);
    }
    if (text && text[0])
        gfx_text_wrapped(gfx, gfx->font_small, text, cx - 260, cy + radius + 18, 520, 0, 3,
                         ui_theme.text_fg, ALIGN_CENTER);
}
