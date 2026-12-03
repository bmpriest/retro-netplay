#ifndef NETPLAY_ONION_THEME_H
#define NETPLAY_ONION_THEME_H

#include <stdbool.h>
#include <SDL/SDL.h>
#include <SDL/SDL_ttf.h>

#include "mui/gfx.h"
#include "mui/list.h"

/* Active OnionOS theme: colors from config.json (plus profile overrides) and
 * skin PNGs from <theme>/skin/ (falling back to /mnt/SDCARD/miyoo/app/skin/
 * and finally Miyoo-UI's default dark palette). */
typedef struct {
    bool loaded;
    bool light_bg;

    /* Palette */
    SDL_Color bg;
    SDL_Color panel;
    SDL_Color rule;
    SDL_Color title_fg;
    SDL_Color text_fg;
    SDL_Color dim_fg;
    SDL_Color value_fg;
    SDL_Color hint_fg;
    SDL_Color accent;
    SDL_Color sel_bg;
    SDL_Color sel_fg;
    SDL_Color sel_dim;

    /* Layout dimensions derived from skin assets (or Miyoo-UI defaults) */
    int header_h;
    int footer_h;

    /* Optional skin surfaces (NULL if absent) */
    SDL_Surface *bg_img;      /* 640x480 background.png */
    SDL_Surface *header_img;  /* 640xheader_h bg-title.png */
    SDL_Surface *footer_img;  /* 640xfooter_h tips-bar-bg.png */
    SDL_Surface *row_sel_l;   /* bg-list-l.png (tall selected row) */
    SDL_Surface *row_sel_s;   /* bg-list-s.png (compact selected row) */
    SDL_Surface *div_h;       /* div-line-h.png */

    /* Cached scaled copies of row highlight bars */
    SDL_Surface *row_sel_cache;
    int row_sel_cache_w;
    int row_sel_cache_h;
    bool row_sel_cache_tall;

    /* Optional title font if the theme specifies a different font for titles */
    TTF_Font *title_font;

    /* Top bar icons: app icon on left, Wi-Fi + battery on right */
    SDL_Surface *app_icon;
    SDL_Surface *batt_icons[6]; /* 0%, 20%, 50%, 80%, 100%, charging */
    SDL_Surface *wifi_icons[4]; /* signal 1..4 */
    bool batt_visible;
    bool batt_onleft;
    SDL_Color batt_fg;
    TTF_Font *batt_font;
} OnionTheme;

extern OnionTheme ui_theme;

/* Loads the active Onion theme from sdcard (NULL for /mnt/SDCARD). Safe to
 * call once after gfx_init_font(). */
void ui_theme_init(const char *sdcard, Gfx *gfx);
void ui_theme_set_app_icon(const char *path);
void ui_theme_quit(void);

/* Themed screen chrome (background, header bar, title, right note, footer bar). */
void ui_chrome_draw(Gfx *gfx, TTF_Font *icons, const char *title, const char *right,
                    const char *hint);

/* Content area between header and footer. */
SDL_Rect ui_content_rect(void);

/* Themed list drawing (supports LIST_ROW, LIST_HEADING, LIST_DISABLED). */
bool ui_list_draw(Gfx *gfx, List *list, SDL_Rect area);

/* Themed centered dialog box and busy spinner. */
void ui_dialog_draw(Gfx *gfx, const char *title, const char *text);
void ui_busy_draw(Gfx *gfx, int cx, int cy, int frame, const char *text);

#endif
