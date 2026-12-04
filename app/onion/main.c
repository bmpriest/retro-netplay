/*
 * Netplay's front end on Onion (RedOnion): the menus, drawn with Miyoo-UI
 * and styled from the active Onion theme. Every piece of session work stays
 * in netplay.elf, which this runs headless (`netplay.elf --ctl COMMAND ...`)
 * exactly as spruce's PyUI front end does (app/spruce/__main__.py).
 *
 * launch.sh sets the environment netplay.elf expects (PLATFORM, NETPLAY_PAK,
 * NETPLAY_STATE, HOME, ...) and runs this from the app's folder, where
 * res/fonts holds Miyoo-UI's fallback fonts.
 */

#include <dlfcn.h>
#include <errno.h>
#include <fcntl.h>
#include <pthread.h>
#include <signal.h>
#include <stdbool.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <sys/stat.h>
#include <sys/wait.h>
#include <unistd.h>

#include <SDL/SDL.h>

#include "cJSON.h"
#include "mui/gfx.h"
#include "mui/glyphs.h"
#include "mui/input.h"
#include "mui/list.h"
#include "mui/log.h"
#include "mui/onion.h"
#include "mui/text.h"
#include "mui/theme.h"

#include "theme.h"

#define OUT_MAX   16384 /* a ctl answer: peers, checks and status fit easily */
#define ROWS_MAX  64
#define FIELD_MAX 256

static Gfx gfx;
static TTF_Font *icons;
static bool quit_app;      /* MENU or SDL_QUIT: leave from wherever we are */
static bool session_ended; /* global X ended the session: unwind to main menu */
static char engine[512];
static char pak_dir[512];
static char state_dir[512];

/* ------------------------------------------------------------ engine */

static bool session_active(void)
{
    char path[600];
    struct stat st;
    snprintf(path, sizeof path, "%s/session", state_dir);
    return stat(path, &st) == 0 && S_ISREG(st.st_mode);
}

/* Runs `netplay.elf --ctl args...` and collects its stdout into out. Returns
 * its exit status (-1 if it could not run). stderr goes where ours does
 * (launch.sh's log). */
static int run_ctl(char *const args[], char *out, size_t n)
{
    out[0] = '\0';
    char *argv[16];
    int argc = 0;
    argv[argc++] = engine;
    argv[argc++] = "--ctl";
    for (int i = 0; args[i] && argc < 15; i++) argv[argc++] = args[i];
    argv[argc] = NULL;

    int fd[2];
    if (pipe(fd) != 0) return -1;
    pid_t pid = fork();
    if (pid < 0) {
        close(fd[0]);
        close(fd[1]);
        return -1;
    }
    if (pid == 0) {
        dup2(fd[1], STDOUT_FILENO);
        close(fd[0]);
        close(fd[1]);
        /* netplay.elf links only libc: the system's libraries, not SDL's */
        const char *lib = getenv("NETPLAY_ENGINE_LD_LIBRARY_PATH");
        if (lib) setenv("LD_LIBRARY_PATH", lib, 1);
        execv(engine, argv);
        _exit(127);
    }
    close(fd[1]);
    size_t len = 0;
    for (;;) {
        ssize_t r = read(fd[0], out + len, n - 1 - len);
        if (r < 0 && errno == EINTR) continue;
        if (r <= 0) break;
        len += (size_t)r;
        if (len >= n - 1) {
            char sink[256]; /* keep draining so the child never blocks */
            while (read(fd[0], sink, sizeof sink) > 0) {}
            break;
        }
    }
    out[len] = '\0';
    close(fd[0]);
    int status = 0;
    while (waitpid(pid, &status, 0) < 0 && errno == EINTR) {}
    int rc = WIFEXITED(status) ? WEXITSTATUS(status) : -1;
    LOG_INFO("ctl %s -> %d", args[0], rc);
    return rc;
}

/* The value of key= in a ctl answer, "" if absent. */
static const char *field(const char *out, const char *key, char *buf, size_t n)
{
    size_t k = strlen(key);
    buf[0] = '\0';
    for (const char *p = out; p && *p;) {
        if (!strncmp(p, key, k) && p[k] == '=') {
            const char *v = p + k + 1;
            size_t len = strcspn(v, "\n");
            if (len >= n) len = n - 1;
            memcpy(buf, v, len);
            buf[len] = '\0';
            return buf;
        }
        p = strchr(p, '\n');
        if (p) p++;
    }
    return buf;
}

static bool field_on(const char *out, const char *key)
{
    char v[8];
    return !strcmp(field(out, key, v, sizeof v), "1");
}

/* A failing command's answer ends "error <why>": the why, or the whole answer. */
static void error_text(const char *out, char *buf, size_t n)
{
    const char *why = NULL;
    for (const char *p = out; p && *p;) {
        if (!strncmp(p, "error ", 6)) why = p + 6;
        p = strchr(p, '\n');
        if (p) p++;
    }
    if (!why) why = out[0] ? out : "Netplay could not do that.";
    snprintf(buf, n, "%.*s", (int)strcspn(why, "\n"), why);
}

/* ------------------------------------------------------------ screens */

/* Drops buttons pressed while we were busy, so nothing queued acts later. */
static void drain_input(void)
{
    while (input_wait(0, &quit_app) != BTN_NONE) {}
}

static void message(const char *title, const char *text)
{
    for (;;) {
        ui_chrome_draw(&gfx, icons, title, NULL, "{A} OK");
        ui_dialog_draw(&gfx, NULL, text);
        gfx_present(&gfx);
        Button b = input_wait(-1, &quit_app);
        if (quit_app || b == BTN_A || b == BTN_B) return;
        if (b == BTN_MENU) { quit_app = true; return; }
    }
}

static bool confirm(const char *title, const char *text)
{
    for (;;) {
        ui_chrome_draw(&gfx, icons, title, NULL, "{A} Yes    {B} No");
        ui_dialog_draw(&gfx, NULL, text);
        gfx_present(&gfx);
        Button b = input_wait(-1, &quit_app);
        if (quit_app) return false;
        if (b == BTN_A) return true;
        if (b == BTN_B) return false;
        if (b == BTN_MENU) { quit_app = true; return false; }
    }
}

typedef struct {
    char *const *args;
    char *out;
    size_t n;
    int rc;
    bool done;
} Job;

static void *job_run(void *arg)
{
    Job *job = arg;
    job->rc = run_ctl(job->args, job->out, job->n);
    __atomic_store_n(&job->done, true, __ATOMIC_RELEASE);
    return NULL;
}

/* Runs a ctl command behind the busy page. Returns true when it succeeded;
 * out holds its answer either way. */
static bool working(const char *title, const char *text, char *const args[], char *out, size_t n)
{
    Job job = {args, out, n, -1, false};
    pthread_t t;
    if (pthread_create(&t, NULL, job_run, &job) != 0) {
        job_run(&job);
    } else {
        int frame = 0;
        while (!__atomic_load_n(&job.done, __ATOMIC_ACQUIRE)) {
            ui_chrome_draw(&gfx, icons, title, NULL, "Please wait");
            ui_busy_draw(&gfx, SCREEN_W / 2, SCREEN_H / 2 - 20, frame++, text);
            gfx_present(&gfx);
            /* buttons are ignored while the engine works; MENU too */
            input_wait(90, NULL);
        }
        pthread_join(t, NULL);
    }
    drain_input();
    return job.rc == 0;
}

/* working(), then the engine's reason as a message if it failed. */
static bool attempt(const char *title, const char *text, char *const args[])
{
    static char out[OUT_MAX];
    if (working(title, text, args, out, sizeof out)) return true;
    char why[FIELD_MAX];
    error_text(out, why, sizeof why);
    message(title, why);
    return false;
}

/* A quick ctl call with no busy page (status, settings). */
static bool ask(char *const args[], char *out, size_t n)
{
    return run_ctl(args, out, n) == 0;
}

static bool end_session_now(void)
{
    char *const a[] = {"end", NULL};
    if (attempt("Netplay", "Ending session", a)) {
        session_ended = true;
        return true;
    }
    return false;
}

/* Shows a list until A (returns the selected row's id), B (MENU_BACK) or MENU
 * (MENU_BACK, and the app quits).
 * - extra, if not BTN_NONE, returns MENU_EXTRA.
 * - lr_actions: if true, LEFT/RIGHT return MENU_LEFT/MENU_RIGHT instead of
 *   page-scrolling (L1/R1 still page-scroll).
 * - Global X ends an active session from any menu and unwinds to main_menu(). */
#define MENU_BACK    (-1)
#define MENU_EXTRA   (-2)
#define MENU_REFRESH (-3)
#define MENU_LEFT    (-4)
#define MENU_RIGHT   (-5)
static int menu_ex(const char *title, const char *note, List *list, const char *hint, Button extra,
                   int refresh_ms, bool lr_actions)
{
    for (;;) {
        char full_hint[160];
        bool active = session_active();
        if (active && extra != BTN_X) {
            snprintf(full_hint, sizeof full_hint, "%s%s{X} End session",
                     hint && hint[0] ? hint : "", hint && hint[0] ? "   " : "");
        } else {
            snprintf(full_hint, sizeof full_hint, "%s", hint ? hint : "");
        }

        ui_chrome_draw(&gfx, icons, title, note, full_hint);
        bool scrolling = ui_list_draw(&gfx, list, ui_content_rect());
        gfx_present(&gfx);
        int wait = scrolling ? 33 : refresh_ms > 0 ? refresh_ms : -1;
        Button b = input_wait(wait, &quit_app);
        if (quit_app) return MENU_BACK;
        if (b == BTN_NONE) {
            if (!scrolling && refresh_ms > 0) return MENU_REFRESH;
            continue;
        }
        if (b == BTN_MENU) { quit_app = true; return MENU_BACK; }
        if (b == BTN_B) return MENU_BACK;
        if (b == extra && extra != BTN_NONE) return MENU_EXTRA;
        if (b == BTN_X && active) {
            if (end_session_now()) return MENU_BACK;
            continue;
        }
        if (lr_actions && b == BTN_LEFT) return MENU_LEFT;
        if (lr_actions && b == BTN_RIGHT) return MENU_RIGHT;
        if (b == BTN_A) {
            ListRow *row = list_selected(list);
            if (row) return row->id;
            continue;
        }
        list_handle(list, b);
    }
}

static int menu(const char *title, const char *note, List *list, const char *hint, Button extra,
                int refresh_ms)
{
    return menu_ex(title, note, list, hint, extra, refresh_ms, false);
}

/* ------------------------------------------------------------ onboarding */

/* "v1.2.0" -> 1002000; anything else -> -1. */
static int version_key(const char *text)
{
    if (!text || text[0] != 'v') return -1;
    int major = 0, minor = 0, patch = 0;
    char trailing = '\0';
    if (sscanf(text + 1, "%d.%d.%d%c", &major, &minor, &patch, &trailing) != 3) return -1;
    if (major < 0 || minor < 0 || patch < 0) return -1;
    return major * 1000000 + minor * 1000 + patch;
}

static cJSON *read_json_file(const char *path)
{
    FILE *f = fopen(path, "rb");
    if (!f) return NULL;
    char *buf = malloc(128 * 1024 + 1);
    size_t len = buf ? fread(buf, 1, 128 * 1024, f) : 0;
    fclose(f);
    if (!buf) return NULL;
    buf[len] = '\0';
    cJSON *root = cJSON_Parse(buf);
    free(buf);
    return root;
}

static bool onboarding(void)
{
    char marker_path[600], json_path[600];
    snprintf(marker_path, sizeof marker_path, "%s/onboarding-complete", state_dir);
    snprintf(json_path, sizeof json_path, "%s/pak_onboarding.json", pak_dir);

    struct stat st;
    bool done = stat(marker_path, &st) == 0 && S_ISREG(st.st_mode);
    char seen[64] = "";
    if (done) {
        FILE *f = fopen(marker_path, "r");
        if (f) {
            if (fgets(seen, sizeof seen, f))
                seen[strcspn(seen, "\r\n")] = '\0';
            fclose(f);
        }
    }

    cJSON *root = read_json_file(json_path);
    if (!root) return true;
    const cJSON *all_pages = cJSON_GetObjectItemCaseSensitive(root, "pages");
    if (!cJSON_IsArray(all_pages)) {
        cJSON_Delete(root);
        return true;
    }

    const cJSON *pages[32];
    int page_count = 0;
    char newest[64] = "";
    int newest_key = -1;
    int seen_key = version_key(seen);

    const cJSON *item = NULL;
    cJSON_ArrayForEach(item, all_pages) {
        const cJSON *since_j = cJSON_GetObjectItemCaseSensitive(item, "since");
        const char *since = cJSON_IsString(since_j) ? since_j->valuestring : "";
        int sk = version_key(since);
        if (sk > newest_key) {
            newest_key = sk;
            snprintf(newest, sizeof newest, "%s", since);
        }
        const cJSON *upg_j = cJSON_GetObjectItemCaseSensitive(item, "upgrade");
        bool upgrade = cJSON_IsTrue(upg_j);
        if (!done) {
            if (!upgrade && page_count < 32) pages[page_count++] = item;
        } else {
            if (sk > seen_key && page_count < 32) pages[page_count++] = item;
        }
    }

    if (page_count == 0) {
        cJSON_Delete(root);
        return true;
    }

    /* Read current settings so option pages start on the active value. */
    static char cur_settings[OUT_MAX];
    char *const sargs[] = {"settings", NULL};
    ask(sargs, cur_settings, sizeof cur_settings);

    int choices[32];
    bool has_opt[32];
    for (int i = 0; i < page_count; i++) {
        choices[i] = 0;
        has_opt[i] = false;
        const cJSON *set_j = cJSON_GetObjectItemCaseSensitive(pages[i], "setting");
        const cJSON *opts = cJSON_GetObjectItemCaseSensitive(pages[i], "options");
        if (cJSON_IsString(set_j) && set_j->valuestring[0] &&
            cJSON_IsArray(opts) && cJSON_GetArraySize(opts) > 0) {
            has_opt[i] = true;
            char cur[FIELD_MAX];
            field(cur_settings, set_j->valuestring, cur, sizeof cur);
            int idx = 0;
            const cJSON *opt = NULL;
            cJSON_ArrayForEach(opt, opts) {
                const cJSON *val = cJSON_GetObjectItemCaseSensitive(opt, "value");
                char vbuf[64] = "";
                if (cJSON_IsNumber(val)) snprintf(vbuf, sizeof vbuf, "%d", val->valueint);
                else if (cJSON_IsString(val)) snprintf(vbuf, sizeof vbuf, "%s", val->valuestring);
                if (!strcmp(vbuf, cur)) { choices[i] = idx; break; }
                idx++;
            }
        }
    }

    bool whats_new = done;
    int idx = 0;
    while (idx < page_count && !quit_app) {
        const cJSON *p = pages[idx];
        const cJSON *title_j = cJSON_GetObjectItemCaseSensitive(p, "title");
        const cJSON *desc_j = cJSON_GetObjectItemCaseSensitive(p, "description");
        const char *title = cJSON_IsString(title_j) ? title_j->valuestring : "Netplay";
        const char *desc = cJSON_IsString(desc_j) ? desc_j->valuestring : "";

        const char *hint = has_opt[idx]
            ? "{LEFT}{RIGHT} Choose   {A} Next   {B} Back"
            : (idx == page_count - 1 ? "{A} Finish   {B} Back" : "{A} Next   {B} Back");

        ui_chrome_draw(&gfx, icons, whats_new ? "What's New" : "Netplay", NULL, hint);
        SDL_Rect area = ui_content_rect();
        int cx = area.x + area.w / 2;

        /* Title */
        int ty = area.y + area.h / 10;
        gfx_text(&gfx, gfx.font, title, cx, ty, ui_theme.accent, area.w - 24, ALIGN_CENTER);

        /* Wrapped description */
        int text_w = area.w - 40;
        char lines[10][TEXT_LINE_MAX];
        int nlines = text_wrap(gfx.font_small, desc, text_w, lines, 10);
        int line_h = TTF_FontLineSkip(gfx.font_small) + 4;
        int body_center = area.y + (has_opt[idx] ? (area.h * 44 / 100) : (area.h * 50 / 100));
        int ly = body_center - (nlines * line_h) / 2;
        if (ly < ty + TTF_FontHeight(gfx.font) + 16)
            ly = ty + TTF_FontHeight(gfx.font) + 16;
        for (int l = 0; l < nlines; l++)
            gfx_text(&gfx, gfx.font_small, lines[l], cx, ly + l * line_h,
                     ui_theme.text_fg, text_w, ALIGN_CENTER);

        /* Setting options */
        if (has_opt[idx]) {
            const cJSON *opts = cJSON_GetObjectItemCaseSensitive(p, "options");
            int nopts = cJSON_GetArraySize(opts);
            int oy = area.y + area.h * 74 / 100;
            for (int o = 0; o < nopts; o++) {
                const cJSON *opt = cJSON_GetArrayItem(opts, o);
                const cJSON *lbl_j = cJSON_GetObjectItemCaseSensitive(opt, "label");
                const char *lbl = cJSON_IsString(lbl_j) ? lbl_j->valuestring : "";
                bool picked = choices[idx] == o;
                char buf[96];
                snprintf(buf, sizeof buf, picked ? "< %s >" : "%s", lbl);
                int ox = area.x + area.w * (o + 1) / (nopts + 1);
                gfx_text(&gfx, gfx.font, buf, ox, oy,
                         picked ? ui_theme.accent : ui_theme.dim_fg, 0, ALIGN_CENTER);
            }
        }

        /* Page indicator dots (drawn as crisp squares for universal font support) */
        int dot_y = area.y + area.h - 22;
        int step = 20;
        int start_x = cx - (page_count - 1) * step / 2;
        for (int i = 0; i < page_count; i++) {
            int sz = (i == idx) ? 10 : 6;
            SDL_Rect d = {(Sint16)(start_x + i * step - sz / 2), (Sint16)(dot_y - sz / 2),
                          (Uint16)sz, (Uint16)sz};
            gfx_fill(&gfx, &d, i == idx ? ui_theme.accent : ui_theme.rule);
        }

        gfx_present(&gfx);

        Button b = input_wait(-1, &quit_app);
        if (b == BTN_MENU) quit_app = true;
        if (quit_app) {
            cJSON_Delete(root);
            return false;
        }
        if (b == BTN_X && session_active()) {
            end_session_now();
            continue;
        }
        if (b == BTN_B) {
            if (idx == 0) {
                if (!whats_new) {
                    cJSON_Delete(root);
                    return false;
                }
                break; /* What's new dismissed: counts as seen */
            }
            idx--;
        } else if (has_opt[idx] && (b == BTN_LEFT || b == BTN_RIGHT)) {
            const cJSON *opts = cJSON_GetObjectItemCaseSensitive(p, "options");
            int nopts = cJSON_GetArraySize(opts);
            int delta = b == BTN_LEFT ? -1 : 1;
            choices[idx] = (choices[idx] + delta + nopts) % nopts;
        } else if (b == BTN_A) {
            idx++;
        }
    }

    /* Save any chosen settings */
    for (int i = 0; i < page_count; i++) {
        if (!has_opt[i]) continue;
        const cJSON *p = pages[i];
        const cJSON *title_j = cJSON_GetObjectItemCaseSensitive(p, "title");
        const cJSON *set_j = cJSON_GetObjectItemCaseSensitive(p, "setting");
        const cJSON *opts = cJSON_GetObjectItemCaseSensitive(p, "options");
        const cJSON *opt = cJSON_GetArrayItem(opts, choices[i]);
        const cJSON *val = cJSON_GetObjectItemCaseSensitive(opt, "value");
        char vbuf[64] = "";
        if (cJSON_IsNumber(val)) snprintf(vbuf, sizeof vbuf, "%d", val->valueint);
        else if (cJSON_IsString(val)) snprintf(vbuf, sizeof vbuf, "%s", val->valuestring);
        char *const a[] = {"set", (char *)set_j->valuestring, vbuf, NULL};
        if (!attempt(cJSON_IsString(title_j) ? title_j->valuestring : "Netplay", "Saving choice", a)) {
            cJSON_Delete(root);
            return false;
        }
    }

    FILE *f = fopen(marker_path, "w");
    if (f) {
        fprintf(f, "%s\n", newest_key > -1 ? newest : "1");
        fclose(f);
    }
    cJSON_Delete(root);
    return true;
}

/* ------------------------------------------------------------ keyboard */

/* Onion's on-screen keyboard (libkbinput.so, as Tweaks uses it). It draws
 * with our SDL video surface and its resources live under .tmp_update.
 * Returns false if cancelled or unavailable. */
static bool keyboard(const char *title, const char *initial, char *out, size_t n)
{
    static void *lib;
    static const char *(*launch)(const char *, const char *);
    if (!launch) {
        lib = dlopen("libkbinput.so", RTLD_NOW);
        if (!lib) lib = dlopen("/mnt/SDCARD/.tmp_update/lib/libkbinput.so", RTLD_NOW);
        if (lib) launch = (const char *(*)(const char *, const char *))dlsym(lib, "launch_keyboard");
        if (!launch) {
            LOG_WARN("no keyboard: %s", dlerror());
            message(title, "Onion's keyboard (libkbinput.so) is not available.");
            return false;
        }
    }
    char cwd[512];
    if (!getcwd(cwd, sizeof cwd)) cwd[0] = '\0';
    if (chdir("/mnt/SDCARD/.tmp_update") != 0) LOG_WARN("chdir .tmp_update failed");
    const char *result = launch(initial, title);
    if (cwd[0] && chdir(cwd) != 0) LOG_WARN("chdir back failed");
    drain_input();
    if (!result) return false;
    snprintf(out, n, "%s", result);
    return true;
}

/* ------------------------------------------------------------ Internet play */

enum { ROOM_DIGITS = 4, PASSKEY_BUTTONS = 8 };

static const char *passkey_hint(char symbol)
{
    switch (symbol) {
    case 'U': return "{UP}";
    case 'D': return "{DOWN}";
    case 'L': return "{LEFT}";
    case 'R': return "{RIGHT}";
    case 'A': return "{A}";
    case 'B': return "{B}";
    case 'X': return "{X}";
    case 'Y': return "{Y}";
    default: return "_";
    }
}

static void draw_room_code(const char *room, const char *passkey, int digit, int entered)
{
    SDL_Rect area = ui_content_rect();
    int center = area.x + area.w / 2;
    int y = area.y + 42;
    gfx_text(&gfx, gfx.font_small, "ROOM", center, y, ui_theme.dim_fg, 0, ALIGN_CENTER);
    for (int i = 0; i < ROOM_DIGITS; i++) {
        char number[2] = {room[i] ? room[i] : '_', '\0'};
        gfx_text(&gfx, gfx.font_big, number, center + (2 * i - 3) * 22, y + 24,
                 digit == i ? ui_theme.accent : ui_theme.text_fg, 0, ALIGN_CENTER);
    }
    y += 108;
    gfx_text(&gfx, gfx.font_small, "PASSWORD", center, y, ui_theme.dim_fg, 0, ALIGN_CENTER);
    for (int i = 0; i < PASSKEY_BUTTONS; i++)
        glyph_hint(&gfx, gfx.font, icons, passkey_hint(i < entered ? passkey[i] : '\0'),
                   center + (2 * i - 7) * 24, y + 30, ui_theme.text_fg);
    if (digit < 0 && entered < PASSKEY_BUTTONS) {
        SDL_Rect marker = {(Sint16)(center + (2 * entered - 7) * 24 - 12), (Sint16)(y + 66), 24, 3};
        gfx_fill(&gfx, &marker, ui_theme.accent);
    }
}

static bool room_code(const char *out, char *room, char *passkey)
{
    field(out, "inet_room", room, ROOM_DIGITS + 1);
    field(out, "inet_passkey", passkey, PASSKEY_BUTTONS + 1);
    return strlen(room) == ROOM_DIGITS && strspn(room, "0123456789") == ROOM_DIGITS &&
           strlen(passkey) == PASSKEY_BUTTONS && strspn(passkey, "UDLRABXY") == PASSKEY_BUTTONS;
}

static void show_room(void)
{
    char room[ROOM_DIGITS + 1], passkey[PASSKEY_BUTTONS + 1];
    char out[OUT_MAX];
    char *const args[] = {"status", NULL};
    for (;;) {
        if (!ask(args, out, sizeof out) || !field_on(out, "armed") ||
            !room_code(out, room, passkey)) {
            return;
        }
        char link[24];
        field(out, "link", link, sizeof link);
        if (!strcmp(link, "connected") || !strcmp(link, "lost") || !strcmp(link, "left"))
            return;
        ui_chrome_draw(&gfx, icons, "Hosting over the Internet", NULL,
                       "{B} Back    {X} End session");
        SDL_Rect area = ui_content_rect();
        gfx_text(&gfx, gfx.font_small, "On the other device: Join over Internet",
                 area.x + area.w / 2, area.y + 8, ui_theme.text_fg, area.w - 24, ALIGN_CENTER);
        draw_room_code(room, passkey, -1, PASSKEY_BUTTONS);
        gfx_text(&gfx, gfx.font_small, "Waiting for the other player...",
                 area.x + area.w / 2, area.y + 266, ui_theme.dim_fg, area.w - 30, ALIGN_CENTER);
        gfx_present(&gfx);
        Button button = input_wait(1200, &quit_app);
        if (button == BTN_MENU) quit_app = true;
        if (quit_app || button == BTN_B) return;
        if (button == BTN_X && end_session_now()) return;
    }
}

static void join_internet(void)
{
    char room[ROOM_DIGITS + 1] = "0000", passkey[PASSKEY_BUTTONS + 1] = "";
    char out[OUT_MAX];
    int digit = 0, entered = 0;
    int repeat_delay, repeat_interval;
    SDL_GetKeyRepeat(&repeat_delay, &repeat_interval);
    SDL_EnableKeyRepeat(0, 0);
    while (!quit_app) {
        bool have_passkey = entered == PASSKEY_BUTTONS;
        ui_chrome_draw(&gfx, icons, "Join over Internet", NULL,
                       digit >= 0
                           ? (have_passkey ? "{DPAD} Edit room   {A} Join   {B} Back"
                                           : "{DPAD} Edit room   {A} Password   {B} Back")
                           : "{L1} Delete   START Cancel");
        draw_room_code(room, passkey, digit, entered);
        SDL_Rect area = ui_content_rect();
        const char *prompt = digit >= 0
            ? (have_passkey ? "Fix the room digits, then press A to join again."
                            : "Enter the four digits shown on the host's screen.")
            : "Press the eight buttons shown on the host's screen.";
        gfx_text(&gfx, gfx.font_small, prompt, area.x + area.w / 2, area.y + 266,
                 ui_theme.text_fg, area.w - 30, ALIGN_CENTER);
        gfx_present(&gfx);
        Button button = input_wait(-1, &quit_app);
        if (button == BTN_MENU) quit_app = true;
        if (quit_app || button == BTN_START) break;
        bool submit = false;
        if (digit >= 0) {
            if (button == BTN_B) break;
            if (button == BTN_LEFT) digit = (digit + ROOM_DIGITS - 1) % ROOM_DIGITS;
            if (button == BTN_RIGHT) digit = (digit + 1) % ROOM_DIGITS;
            if (button == BTN_UP) room[digit] = '0' + (room[digit] - '0' + 1) % 10;
            if (button == BTN_DOWN) room[digit] = '0' + (room[digit] - '0' + 9) % 10;
            if (button == BTN_A) {
                if (have_passkey) submit = true;
                else digit = -1;
            }
            if (!submit) continue;
        } else if (button == BTN_L1) {
            if (entered > 0) passkey[--entered] = '\0';
            else digit = 0;
            continue;
        } else {
            /* Miyoo-UI orders its first eight buttons U D L R A B X Y. */
            if (button < BTN_UP || button > BTN_Y) continue;
            if (entered < PASSKEY_BUTTONS) {
                passkey[entered++] = "UDLRABXY"[button - BTN_UP];
                passkey[entered] = '\0';
            }
            if (entered < PASSKEY_BUTTONS) continue;
            submit = true;
        }

        if (submit) {
            char detail[96];
            snprintf(detail, sizeof detail, "Joining room %s", room);
            char *const args[] = {"join", "internet", room, passkey, NULL};
            if (working("Joining", detail, args, out, sizeof out)) break;
            char why[FIELD_MAX];
            error_text(out, why, sizeof why);
            message("Joining", why);
            /* No host in that room: keep the password, move back to room digits.
             * Otherwise the password was the likelier fault: clear it, keep room. */
            if (!strncmp(why, "No host is waiting", sizeof("No host is waiting") - 1)) {
                digit = 0;
            } else {
                digit = -1;
                entered = 0;
                passkey[0] = '\0';
            }
        }
    }
    SDL_EnableKeyRepeat(repeat_delay, repeat_interval);
}

/* ------------------------------------------------------------ host / join */

static const char *cable_hint(const char *st, char *buf, size_t n)
{
    field(st, "cable_hint", buf, n);
    if (!buf[0])
        snprintf(buf, n, "Join one device's top socket to the other's bottom socket.");
    return buf;
}

static void host(void)
{
    static char st[OUT_MAX];
    char *const sargs[] = {"status", NULL};
    ask(sargs, st, sizeof st);
    enum { HOST_ADHOC = 1, HOST_WIFI, HOST_CABLE, HOST_INTERNET };
    ListRow rows[4];
    List list;
    list_init(&list, rows, 4);
    if (field_on(st, "can_host_adhoc"))
        list_add(&list, HOST_ADHOC, "Create ad hoc network", NULL, "Fast local connection");
    list_add(&list, HOST_WIFI, "Host over WiFi", NULL, "Use the current network");
    if (field_on(st, "can_cable")) {
        char chint[LIST_DESC_MAX];
        list_add(&list, HOST_CABLE, "Host over USB cable", NULL,
                 cable_hint(st, chint, sizeof chint));
    }
    list_add(&list, HOST_INTERNET, "Host over Internet", NULL,
             "Play from anywhere with a room code");
    int id = menu("Host", NULL, &list, "{A} Select    {B} Back", BTN_NONE, 0);
    if (id < 0) return;
    if (id == HOST_INTERNET) {
        char *const args[] = {"host", "internet", NULL};
        if (attempt("Hosting", "Opening a room", args)) show_room();
        return;
    }
    const char *mode = id == HOST_ADHOC ? "adhoc" : id == HOST_CABLE ? "cable" : "wifi";
    char *const args[] = {"host", (char *)mode, NULL};
    attempt("Hosting", "Checking and starting session", args);
}

typedef struct {
    char ip[48], nick[64], platform[32], ssid[64], psk[64];
    int protocol, hotspot;
} Peer;

/* Splits "peer\tip\tnick\tplatform\tprotocol\thotspot\tssid\tpsk" lines. */
static int parse_peers(char *out, Peer *peers, int max)
{
    int n = 0;
    for (char *line = strtok(out, "\n"); line && n < max; line = strtok(NULL, "\n")) {
        if (strncmp(line, "peer\t", 5)) continue;
        char *f[8] = {0};
        int k = 0;
        for (char *p = line; p && k < 8; k++) {
            f[k] = p;
            p = strchr(p, '\t');
            if (p) *p++ = '\0';
        }
        if (k < 6) continue;
        Peer *pe = &peers[n++];
        memset(pe, 0, sizeof *pe);
        snprintf(pe->ip, sizeof pe->ip, "%s", f[1]);
        snprintf(pe->nick, sizeof pe->nick, "%s", f[2]);
        snprintf(pe->platform, sizeof pe->platform, "%s", f[3]);
        pe->protocol = atoi(f[4]);
        pe->hotspot = atoi(f[5]);
        if (f[6]) snprintf(pe->ssid, sizeof pe->ssid, "%s", f[6]);
        if (f[7]) snprintf(pe->psk, sizeof pe->psk, "%s", f[7]);
    }
    return n;
}

static void join_lan(void)
{
    static char out[OUT_MAX];
    static Peer peers[ROWS_MAX];
    static ListRow rows[ROWS_MAX];
    List list;
    for (;;) {
        char *const args[] = {"peers", "3", NULL};
        if (!working("Join", "Looking for hosts", args, out, sizeof out)) {
            char why[FIELD_MAX];
            error_text(out, why, sizeof why);
            message("Join", why);
            return;
        }
        int n = parse_peers(out, peers, ROWS_MAX);
        list_init(&list, rows, ROWS_MAX);
        for (int i = 0; i < n; i++) {
            Peer *p = &peers[i];
            char desc[LIST_DESC_MAX];
            const char *label = p->nick[0] ? p->nick : p->ssid[0] ? p->ssid : p->ip;
            if (p->hotspot)
                snprintf(desc, sizeof desc, "%s - Ad hoc (%s)", p->platform, p->ssid);
            else
                snprintf(desc, sizeof desc, "%s - %s", p->platform, p->ip);
            list_add(&list, i, label, p->protocol == 1 ? "RetroArch" : "Linkplay", desc);
        }
        if (list.selected < 0) {
            if (!confirm("Join", "No hosts found. Check Wi-Fi and try again?\n\nLook again?"))
                return;
            continue;
        }
        int id = menu("Join", NULL, &list, "{A} Join    {Y} Rescan    {B} Back", BTN_Y, 0);
        if (id == MENU_EXTRA) continue;
        if (id < 0) return;
        Peer *p = &peers[id];
        char *const jargs[] = {"join-peer", p->ip, p->protocol == 1 ? "retroarch" : "linkplay",
                               p->hotspot ? p->ssid : NULL, p->hotspot ? p->psk : NULL, NULL};
        attempt("Joining", "Connecting and checking cores", jargs);
        return;
    }
}

static void join(void)
{
    static char st[OUT_MAX];
    char *const sargs[] = {"status", NULL};
    ask(sargs, st, sizeof st);
    enum { JOIN_FIND = 1, JOIN_CABLE, JOIN_INTERNET };
    ListRow rows[3];
    List list;
    list_init(&list, rows, 3);
    list_add(&list, JOIN_FIND, "Find hosts", NULL, "WiFi and ad hoc");
    if (field_on(st, "can_cable")) {
        char chint[LIST_DESC_MAX], desc[LIST_DESC_MAX];
        cable_hint(st, chint, sizeof chint);
        snprintf(desc, sizeof desc, "%s Both players choose USB cable.", chint);
        list_add(&list, JOIN_CABLE, "Join over USB cable", NULL, desc);
    }
    list_add(&list, JOIN_INTERNET, "Join over Internet", NULL,
             "Enter the code from the host's screen");
    int id = menu("Join", NULL, &list, "{A} Select    {B} Back", BTN_NONE, 0);
    if (id == JOIN_FIND) join_lan();
    else if (id == JOIN_CABLE) {
        char *const args[] = {"join", "cable", "30", NULL};
        attempt("Joining", "Linking over the USB cable and looking for the host", args);
    } else if (id == JOIN_INTERNET) join_internet();
}

/* ------------------------------------------------------------ cores */

typedef struct {
    const char *tag;
    const char *label;
} CoreGroup;

static const CoreGroup CORE_GROUPS[] = {
    {"GB", "GB/GBC"},
    {"GBA", "GBA"},
    {"GG", "Game Gear"},
    {"NDS", "NDS"},
    {"FC", "NES / FC"},
    {"SFC", "SNES / SFC"},
    {"MD", "Genesis / MegaDrive"},
    {"SEGACD", "SegaCD / 32X"},
    {"SMS", "Master System"},
    {"PS", "PS"},
};
#define CORE_GROUP_COUNT ((int)(sizeof CORE_GROUPS / sizeof *CORE_GROUPS))

typedef struct {
    char system[16];
    char core[48];
    char label[64];
    char state[32];
    bool more;
} CoreEngine;

static const char *const GPSP_CABLE_VALUES[] = {"mul_poke", "mul_aw1", "mul_aw2"};
static const char *const GPSP_CABLE_LABELS[] = {
    "Pokemon Gen III", "Advance Wars 1", "Advance Wars 2"
};
#define GPSP_CABLE_COUNT 3

static int find_in_list(const char *val, const char *const *vals, int count)
{
    for (int i = 0; i < count; i++)
        if (!strcmp(val, vals[i])) return i;
    return -1;
}

typedef struct {
    const char *key;
    const char *label;
    const char *values[6];
    const char *labels[6];
    int count;
    const char *system;
} CoreOption;

static const CoreOption ARMGBA_OPTIONS[] = {
    {"armgba_link_players", "Number of Players", {"2", "3", "4"}, {"2", "3", "4"}, 3, NULL},
    {"armgba_link_port", "Link Port", {"cable", "wireless"},
     {"Link Cable", "Wireless Adapter"}, 2, "GBA"},
    {"armgba_gb_link_port", "Link Port", {"cable", "adapter"},
     {"Link Cable", "Four Player Adapter"}, 2, "GB"},
    {"armgba_gb_link_timing", "Link Timing", {"standard", "exact"},
     {"Standard", "Exact"}, 2, "GB"},
    {"armgba_gb_model", "Game Boy Model",
     {"Auto", "Game Boy", "Game Boy Pocket", "Game Boy Color", "Game Boy Advance"},
     {"Auto", "Game Boy", "Game Boy Pocket", "Game Boy Color", "Game Boy Advance"}, 5, "GB"},
};
#define ARMGBA_OPT_COUNT ((int)(sizeof ARMGBA_OPTIONS / sizeof *ARMGBA_OPTIONS))

static bool core_options_gpsp(const char *title, const char *initial_out)
{
    char serial[64], cable_game[64];
    field(initial_out, "gpsp_serial", serial, sizeof serial);
    if (!serial[0]) snprintf(serial, sizeof serial, "auto");
    if (find_in_list(serial, GPSP_CABLE_VALUES, GPSP_CABLE_COUNT) >= 0)
        snprintf(cable_game, sizeof cable_game, "%s", serial);
    else
        snprintf(cable_game, sizeof cable_game, "%s", GPSP_CABLE_VALUES[0]);

    static const char *const MODE_VALS[] = {"auto", "rfu", "cable"};
    static const char *const MODE_LBLS[] = {"Automatic", "Wireless Adapter", "Link Cable"};

    bool changed = false;
    int keep = 0;
    ListRow rows[4];
    List list;

    while (!quit_app && !session_ended) {
        int cable_idx = find_in_list(serial, GPSP_CABLE_VALUES, GPSP_CABLE_COUNT);
        int mode_idx = cable_idx >= 0 ? 2 : (!strcmp(serial, "rfu") ? 1 : 0);

        list_init(&list, rows, 4);
        char val[LIST_VALUE_MAX];
        snprintf(val, sizeof val, "< %s >", MODE_LBLS[mode_idx]);
        list_add(&list, 0, "Link Type", val, NULL);
        if (mode_idx == 2) {
            snprintf(val, sizeof val, "< %s >", GPSP_CABLE_LABELS[cable_idx]);
            list_add(&list, 1, "Cable Game", val, NULL);
        }
        list_select_id(&list, keep);

        int r = menu_ex(title, NULL, &list, "{A} / {LEFT}{RIGHT} Change    {B} Back",
                        BTN_NONE, 0, true);
        if (r == MENU_BACK) return changed;
        ListRow *sel = list_selected(&list);
        if (!sel) continue;
        keep = sel->id;
        int dir = (r == MENU_LEFT) ? -1 : 1;

        const char *new_serial = NULL;
        if (sel->id == 0) {
            int next = (mode_idx + dir + 3) % 3;
            new_serial = next == 2 ? cable_game : MODE_VALS[next];
        } else {
            int next = (cable_idx + dir + GPSP_CABLE_COUNT) % GPSP_CABLE_COUNT;
            new_serial = GPSP_CABLE_VALUES[next];
        }
        char *const args[] = {"core-option", "gpsp_serial", (char *)new_serial, NULL};
        if (attempt(title, "Saving link option", args)) {
            snprintf(serial, sizeof serial, "%s", new_serial);
            if (find_in_list(serial, GPSP_CABLE_VALUES, GPSP_CABLE_COUNT) >= 0)
                snprintf(cable_game, sizeof cable_game, "%s", serial);
            changed = true;
        }
    }
    return changed;
}

static bool core_options_armgba(const char *system, const char *title, const char *initial_out)
{
    char values[ARMGBA_OPT_COUNT][64];
    for (int i = 0; i < ARMGBA_OPT_COUNT; i++) {
        field(initial_out, ARMGBA_OPTIONS[i].key, values[i], sizeof values[i]);
        if (!values[i][0])
            snprintf(values[i], sizeof values[i], "%s", ARMGBA_OPTIONS[i].values[0]);
    }

    bool changed = false;
    int keep = -1;
    ListRow rows[ARMGBA_OPT_COUNT];
    List list;

    while (!quit_app && !session_ended) {
        list_init(&list, rows, ARMGBA_OPT_COUNT);
        for (int i = 0; i < ARMGBA_OPT_COUNT; i++) {
            const CoreOption *opt = &ARMGBA_OPTIONS[i];
            if (opt->system && strcmp(opt->system, system)) continue;
            int idx = find_in_list(values[i], opt->values, opt->count);
            if (idx < 0) idx = 0;
            char val[LIST_VALUE_MAX];
            snprintf(val, sizeof val, "< %s >", opt->labels[idx]);
            list_add(&list, i, opt->label, val, NULL);
        }
        if (keep >= 0) list_select_id(&list, keep);

        int r = menu_ex(title, NULL, &list, "{A} / {LEFT}{RIGHT} Change    {B} Back",
                        BTN_NONE, 0, true);
        if (r == MENU_BACK) return changed;
        ListRow *sel = list_selected(&list);
        if (!sel) continue;
        int i = sel->id;
        keep = i;
        const CoreOption *opt = &ARMGBA_OPTIONS[i];
        int cur = find_in_list(values[i], opt->values, opt->count);
        if (cur < 0) cur = 0;
        int dir = (r == MENU_LEFT) ? -1 : 1;
        int next = (cur + dir + opt->count) % opt->count;
        char *const args[] = {"core-option", (char *)opt->key, (char *)opt->values[next], NULL};
        if (attempt(title, "Saving link option", args)) {
            snprintf(values[i], sizeof values[i], "%s", opt->values[next]);
            changed = true;
        }
    }
    return changed;
}

static const char *core_state_label(const char *state)
{
    if (!strcmp(state, "dual") || !strcmp(state, "paired") || !strcmp(state, "instanced"))
        return "Paired";
    if (!strcmp(state, "link")) return "Link";
    if (!strcmp(state, "ready")) return "Ready";
    if (!strcmp(state, "available")) return "Available";
    if (!strcmp(state, "unsupported")) return "Unsupported";
    return "Installed";
}

static int parse_engines(const char *out, CoreEngine *engines, int max)
{
    static char copy[OUT_MAX];
    snprintf(copy, sizeof copy, "%s", out);
    int n = 0;
    char *save = NULL;
    for (char *line = strtok_r(copy, "\n", &save); line && n < max;
         line = strtok_r(NULL, "\n", &save)) {
        if (strncmp(line, "core_engine\t", 12)) continue;
        char *f[5], *next = line + 12;
        int count = 0;
        while (count < 5 && next) f[count++] = strsep(&next, "\t");
        if (count != 5 || next) continue;
        if (!strcmp(f[3], "absent") || !strcmp(f[3], "unavailable")) continue;
        CoreEngine *e = &engines[n++];
        snprintf(e->system, sizeof e->system, "%s", f[0]);
        snprintf(e->core, sizeof e->core, "%s", f[1]);
        snprintf(e->label, sizeof e->label, "%s", f[2]);
        snprintf(e->state, sizeof e->state, "%s", f[3]);
        e->more = !strcmp(f[4], "1");
    }
    return n;
}

/* Row IDs in Cores list:
 *   0 .. CORE_GROUP_COUNT-1            system group row
 *   100 + engine_index                 expanded child engine row */
#define CORE_ENGINE_ID_BASE 100

static void cores(void)
{
    static char out[OUT_MAX];
    static CoreEngine engines[ROWS_MAX];
    static ListRow rows[ROWS_MAX];
    bool expanded[CORE_GROUP_COUNT] = {false};
    char *const args[] = {"cores", NULL};

    if (!working("Cores", "Checking cores", args, out, sizeof out)) {
        char why[FIELD_MAX];
        error_text(out, why, sizeof why);
        message("Cores", why);
        return;
    }

    int eng_count = parse_engines(out, engines, ROWS_MAX);
    int keep = 0;

    while (!quit_app && !session_ended) {
        List list;
        list_init(&list, rows, ROWS_MAX);

        for (int g = 0; g < CORE_GROUP_COUNT; g++) {
            if (g == 0) list_add_heading(&list, "Link Play");
            if (g == 4) list_add_heading(&list, "Shared Screen");

            int count = 0, only = -1;
            for (int i = 0; i < eng_count; i++) {
                if (!strcmp(engines[i].system, CORE_GROUPS[g].tag)) {
                    count++;
                    only = i;
                }
            }

            if (count == 0) {
                ListRow *r = list_add(&list, g, CORE_GROUPS[g].label, "", NULL);
                if (r) r->kind = LIST_DISABLED;
                continue;
            }
            if (count == 1) {
                CoreEngine *e = &engines[only];
                char lbl[LIST_LABEL_MAX], val[LIST_VALUE_MAX];
                snprintf(lbl, sizeof lbl, "%s (%s)", CORE_GROUPS[g].label, e->label);
                snprintf(val, sizeof val, "%s%s", core_state_label(e->state),
                         e->more ? "  >" : "");
                list_add(&list, g, lbl, val, NULL);
                continue;
            }

            list_add(&list, g, CORE_GROUPS[g].label, expanded[g] ? "v" : ">", NULL);
            if (!expanded[g]) continue;
            for (int i = 0; i < eng_count; i++) {
                if (strcmp(engines[i].system, CORE_GROUPS[g].tag)) continue;
                CoreEngine *e = &engines[i];
                char lbl[LIST_LABEL_MAX], val[LIST_VALUE_MAX];
                snprintf(lbl, sizeof lbl, "   %s", e->label);
                snprintf(val, sizeof val, "%s%s", core_state_label(e->state),
                         e->more ? "  >" : "");
                list_add(&list, CORE_ENGINE_ID_BASE + i, lbl, val, NULL);
            }
        }

        list_select_id(&list, keep);
        int r = menu_ex("Cores", NULL, &list, "{A} Select   {LEFT}{RIGHT} Expand   {B} Back",
                        BTN_NONE, 0, true);
        if (r == MENU_BACK) {
            bool any_exp = false;
            for (int g = 0; g < CORE_GROUP_COUNT; g++) {
                if (expanded[g]) { expanded[g] = false; any_exp = true; }
            }
            if (any_exp) {
                if (keep >= CORE_ENGINE_ID_BASE) {
                    int ei = keep - CORE_ENGINE_ID_BASE;
                    for (int g = 0; g < CORE_GROUP_COUNT; g++)
                        if (!strcmp(CORE_GROUPS[g].tag, engines[ei].system)) { keep = g; break; }
                }
                continue;
            }
            return;
        }

        ListRow *sel = list_selected(&list);
        if (!sel) continue;
        keep = sel->id;

        if (sel->id < CORE_ENGINE_ID_BASE) {
            int g = sel->id;
            int count = 0, only = -1;
            for (int i = 0; i < eng_count; i++) {
                if (!strcmp(engines[i].system, CORE_GROUPS[g].tag)) {
                    count++;
                    only = i;
                }
            }
            if (count > 1) {
                if (r == MENU_LEFT) expanded[g] = false;
                else if (r == MENU_RIGHT) expanded[g] = true;
                else expanded[g] = !expanded[g];
                continue;
            }
            if (count == 1 && r != MENU_LEFT) {
                CoreEngine *e = &engines[only];
                if (e->more) {
                    char title[96];
                    snprintf(title, sizeof title, "%s - %s", CORE_GROUPS[g].label, e->label);
                    bool changed = !strcmp(e->core, "gpsp")
                        ? core_options_gpsp(title, out)
                        : core_options_armgba(e->system, title, out);
                    if (changed && working("Cores", "Checking cores", args, out, sizeof out))
                        eng_count = parse_engines(out, engines, ROWS_MAX);
                } else {
                    char detail[FIELD_MAX];
                    snprintf(detail, sizeof detail,
                             "%s - %s.\n\nNetplay chooses the core when you connect.",
                             CORE_GROUPS[g].label, core_state_label(e->state));
                    message(e->label, detail);
                }
            }
        } else {
            int ei = sel->id - CORE_ENGINE_ID_BASE;
            CoreEngine *e = &engines[ei];
            int g = 0;
            for (int k = 0; k < CORE_GROUP_COUNT; k++)
                if (!strcmp(CORE_GROUPS[k].tag, e->system)) { g = k; break; }

            if (r == MENU_LEFT) {
                expanded[g] = false;
                keep = g;
                continue;
            }
            if (r == MENU_RIGHT && !e->more) continue;
            if (e->more) {
                char title[96];
                snprintf(title, sizeof title, "%s - %s", CORE_GROUPS[g].label, e->label);
                bool changed = !strcmp(e->core, "gpsp")
                    ? core_options_gpsp(title, out)
                    : core_options_armgba(e->system, title, out);
                if (changed && working("Cores", "Checking cores", args, out, sizeof out))
                    eng_count = parse_engines(out, engines, ROWS_MAX);
            } else {
                char detail[FIELD_MAX];
                snprintf(detail, sizeof detail,
                         "%s - %s.\n\nNetplay chooses the core when you connect.",
                         CORE_GROUPS[g].label, core_state_label(e->state));
                message(e->label, detail);
            }
        }
    }
}

/* ------------------------------------------------------------ configuration */

enum {
    SET_PROTOCOL = 1, SET_HYBRID, SET_ROLLBACK, SET_COMPAT, SET_POWERSAVE,
};

static void settings(void)
{
    static char out[OUT_MAX];
    static ListRow rows[ROWS_MAX];
    List list;
    int keep = SET_PROTOCOL;
    while (!quit_app && !session_ended) {
        char *const args[] = {"settings", NULL};
        if (!ask(args, out, sizeof out)) {
            message("Settings", "Netplay could not read its settings.");
            return;
        }
        char v[FIELD_MAX];
        list_init(&list, rows, ROWS_MAX);
        list_add(&list, SET_PROTOCOL, "Host protocol",
                 !strcmp(field(out, "host_protocol", v, sizeof v), "retroarch") ? "RetroArch" : "Linkplay",
                 "Protocol used for the next session");
        bool hybrid = strcmp(field(out, "hybrid_network", v, sizeof v), "0") != 0;
        list_add(&list, SET_HYBRID, "Hybrid Network Traffic", hybrid ? "On" : "Off",
                 "UDP inputs and hashes; applies to the next session");
        list_add(&list, SET_ROLLBACK, "Rollback", field_on(out, "rollback") ? "On" : "Off",
                 "Experimental: less input lag; the host decides");
        list_add(&list, SET_COMPAT, "Compatibility cores",
                 field_on(out, "compatibility_cores") ? "On" : "Off",
                 "Use matched cores when builds differ");
        list_add(&list, SET_POWERSAVE, "Disable Wi-Fi Power Saving",
                 field_on(out, "disable_powersave") ? "On" : "Off",
                 "May improve connection timing");
        list_select_id(&list, keep);
        int r = menu_ex("Settings", NULL, &list, "{A} Change    {B} Back", BTN_NONE, 0, true);
        if (r == MENU_BACK) return;
        ListRow *sel = list_selected(&list);
        if (!sel) continue;
        int id = sel->id;
        keep = id;
        if (id == SET_PROTOCOL) {
            bool ra = !strcmp(field(out, "host_protocol", v, sizeof v), "retroarch");
            char *const a[] = {"set", "host_protocol", ra ? "linkplay" : "retroarch", NULL};
            attempt("Settings", "Applying change", a);
        } else if (id == SET_HYBRID) {
            char *const a[] = {"set", "hybrid_network", hybrid ? "0" : "1", NULL};
            attempt("Settings", "Applying change", a);
        } else if (id == SET_ROLLBACK) {
            char *const a[] = {"set", "rollback", field_on(out, "rollback") ? "0" : "1", NULL};
            attempt("Settings", "Applying change", a);
        } else if (id == SET_COMPAT) {
            char *const a[] = {"set", "compatibility_cores",
                               field_on(out, "compatibility_cores") ? "0" : "1", NULL};
            attempt("Settings", "Applying change", a);
        } else if (id == SET_POWERSAVE) {
            bool off_now = field_on(out, "disable_powersave");
            if (!off_now && !confirm("Wi-Fi Power Saving",
                                     "This may reload the Wi-Fi driver for several seconds."))
                continue;
            char *const a[] = {"powersave", off_now ? "on" : "off", NULL};
            attempt("Settings", "Applying change", a);
        }
    }
}

enum {
    DBG_FORCE = 1, DBG_VERBOSE, DBG_BACKUPS, DBG_CHECKS, DBG_RESTORE,
};

static void checks(void)
{
    static char out[OUT_MAX];
    static ListRow rows[ROWS_MAX];
    char *const args[] = {"checks", NULL};
    if (!working("Checks", "Checking device", args, out, sizeof out)) {
        char why[FIELD_MAX];
        error_text(out, why, sizeof why);
        message("Checks", why);
        return;
    }
    List list;
    list_init(&list, rows, ROWS_MAX);
    static const char *LEVEL[] = {"OK", "Warn", "Fail"};
    int i = 0;
    for (char *line = strtok(out, "\n"); line; line = strtok(NULL, "\n")) {
        if (strncmp(line, "check\t", 6)) continue;
        char *level = line + 6, *label = strchr(level, '\t');
        if (!label) continue;
        *label++ = '\0';
        char *detail = strchr(label, '\t');
        if (detail) *detail++ = '\0';
        int lv = atoi(level);
        list_add(&list, i++, label, LEVEL[lv >= 0 && lv <= 2 ? lv : 2], detail);
    }
    menu("Checks", NULL, &list, "{B} Back", BTN_NONE, 0);
}

static void debug(void)
{
    static char out[OUT_MAX];
    static ListRow rows[ROWS_MAX];
    List list;
    int keep = DBG_FORCE;
    while (!quit_app && !session_ended) {
        char *const args[] = {"settings", NULL};
        if (!ask(args, out, sizeof out)) {
            message("Debug", "Netplay could not read its settings.");
            return;
        }
        list_init(&list, rows, ROWS_MAX);
        list_add(&list, DBG_FORCE, "Force compatibility cores",
                 field_on(out, "force_compatibility") ? "On" : "Off", "Testing option");
        list_add(&list, DBG_VERBOSE, "Verbose debugging logs",
                 field_on(out, "verbose_logs") ? "On" : "Off", "Keep game launch logs");
        list_add(&list, DBG_BACKUPS, "Session save backups",
                 field_on(out, "session_save_backups") ? "On" : "Off",
                 "Keep three original save snapshots");
        list_add(&list, DBG_CHECKS, "Run checks", NULL, "Bindings, paths, cores and network");
        list_add(&list, DBG_RESTORE, "Restore Wi-Fi", NULL, "Reconnect to your usual network");
        list_select_id(&list, keep);
        int r = menu_ex("Debug", NULL, &list, "{A} Select    {B} Back", BTN_NONE, 0, true);
        if (r == MENU_BACK) return;
        ListRow *sel = list_selected(&list);
        if (!sel) continue;
        int id = sel->id;
        keep = id;
        const char *key = id == DBG_FORCE ? "force_compatibility"
                        : id == DBG_VERBOSE ? "verbose_logs"
                        : id == DBG_BACKUPS ? "session_save_backups" : NULL;
        if (key) {
            char *const a[] = {"set", (char *)key, field_on(out, key) ? "0" : "1", NULL};
            attempt("Debug", "Saving setting", a);
        } else if (r == MENU_LEFT || r == MENU_RIGHT) {
            continue;
        } else if (id == DBG_CHECKS) {
            checks();
        } else if (id == DBG_RESTORE && confirm("Restore Wi-Fi", "Reconnect to your usual network?")) {
            char *const a[] = {"restore-wifi", NULL};
            attempt("Wi-Fi", "Restoring connection", a);
        }
    }
}

enum { CFG_NICK = 1, CFG_CORES, CFG_SETTINGS, CFG_DEBUG, CFG_OFF };

static void configuration(void)
{
    static char out[OUT_MAX];
    static ListRow rows[ROWS_MAX];
    List list;
    int keep = CFG_NICK;
    while (!quit_app && !session_ended) {
        char *const args[] = {"settings", NULL};
        if (!ask(args, out, sizeof out)) {
            message("Configuration", "Netplay could not read its settings.");
            return;
        }
        char nick[FIELD_MAX];
        field(out, "nickname", nick, sizeof nick);
        list_init(&list, rows, ROWS_MAX);
        list_add(&list, CFG_NICK, "Nickname", nick, "Shown to other players");
        list_add(&list, CFG_CORES, "Cores", NULL, "Supported systems and paired play");
        list_add(&list, CFG_SETTINGS, "Settings", NULL, "Protocol and connection options");
        list_add(&list, CFG_DEBUG, "Debug", NULL, "Checks, logs and backups");
        list_add(&list, CFG_OFF, "Turn Off Netplay", NULL,
                 "End the session and restore ordinary emulator launches");
        list_select_id(&list, keep);
        int id = menu("Configuration", NULL, &list, "{A} Select    {B} Back", BTN_NONE, 0);
        if (id < 0) return;
        keep = id;
        if (id == CFG_NICK) {
            char custom[FIELD_MAX], typed[FIELD_MAX];
            field(out, "nickname_custom", custom, sizeof custom);
            if (keyboard("NICKNAME", custom, typed, sizeof typed)) {
                typed[31] = '\0';
                char *const a[] = {"set", "nickname", typed, NULL};
                attempt("Nickname", "Saving nickname", a);
            }
        } else if (id == CFG_CORES) {
            cores();
        } else if (id == CFG_SETTINGS) {
            settings();
        } else if (id == CFG_DEBUG) {
            debug();
        } else if (id == CFG_OFF && confirm("Turn Off Netplay",
                                            "Games will launch normally until you host or join again.")) {
            char *const a[] = {"off", NULL};
            if (attempt("Netplay", "Turning off", a)) return;
        }
    }
}

/* ------------------------------------------------------------ main menu */

enum { MAIN_HOST = 1, MAIN_JOIN, MAIN_CONFIG };

/* One line about the armed session, from `ctl status`. */
/* ------------------------------------------------------------ the armed session */

/* The cores a session agreed on, by system (spruce's and NextUI's View Cores). */
static const struct { const char *id, *label; } ENGINE_LABELS[] = {
    {"fceumm", "FCEUmm"}, {"supafaust", "Supafaust"}, {"snes9x", "Snes9x"},
    {"picodrive", "PicoDrive"}, {"genesis_plus_gx", "Genesis Plus GX"},
    {"gearsystem", "Gearsystem"}, {"gearsystem-link", "Gearsystem Link"},
    {"gambatte-dual", "Gambatte Dual"}, {"gambatte-link", "Gambatte Link"},
    {"armgba-together", "armGBA"}, {"armgba-separate", "armGBA (Separate)"},
    {"mgba-dual", "mGBA Dual"}, {"gpsp-plus", "gpSP Plus"}, {"gpsp-link", "gpSP"}, {"race-dual", "RACE"},
    {"wswan-dual", "WonderSwan Dual"}, {"pcsx_rearmed", "PCSX reARMed"}, {"superwhizkid", "superwhizkid"},
    {"superwhizkid-dual", "superwhizkid Dual"}, {"parallel_n64", "ParaLLEl N64"},
};

static const char *engine_label(const char *e)
{
    for (size_t i = 0; i < sizeof ENGINE_LABELS / sizeof *ENGINE_LABELS; i++)
        if (!strcmp(ENGINE_LABELS[i].id, e)) return ENGINE_LABELS[i].label;
    return e;
}

typedef struct { const char *label; const char *systems[2]; int n; } SystemGroup;
static const SystemGroup LINK_SYSTEMS[] = {
    {"GB/GBC", {"GB", "GBC"}, 2}, {"GBA", {"GBA"}, 1}, {"Game Gear", {"GG"}, 1},
    {"NGP/NGPC", {"NGP", "NGPC"}, 2}, {"WS/WSC", {"WS", "WSC"}, 2}, {"Gamate", {"GAMATE"}, 1},
};
static const SystemGroup SHARED_SYSTEMS[] = {
    {"NES/FC", {"FC", "FDS"}, 2}, {"SNES/SFC", {"SFC"}, 1}, {"Genesis/MD", {"MD"}, 1},
    {"Sega CD/32X", {"SEGACD", "32X"}, 2}, {"Master System", {"MS"}, 1},
    {"PlayStation", {"PS"}, 1}, {"Nintendo 64", {"N64"}, 1},
};

/* The session's GBA link: wireless or not, and whether its engine and every
 * device in the session let the host change it. */
static bool gba_wireless(const char *st, bool *changeable)
{
    char engine[32], port[16];
    field(st, "engine.GBA", engine, sizeof engine);
    bool adapter_core = !strncmp(engine, "armgba", 6) || !strncmp(engine, "gpsp-", 5);
    *changeable = false;
    if (!adapter_core) return false;
    if (strstr(st, "option.gba_link_port=")) {
        *changeable = true;
        return !strcmp(field(st, "option.gba_link_port", port, sizeof port), "wireless");
    }
    return !strcmp(field(st, "option.armgba_link_port", port, sizeof port), "wireless");
}

/* A guest whose session gained or lost players since it last synced has not
 * heard the host decide the cores again. */
static bool guest_needs_sync(const char *st)
{
    char role[16], players[8], path[600], line[96];
    field(st, "role", role, sizeof role);
    field(st, "players", players, sizeof players);
    if (strcmp(role, "client") || !players[0]) return false;
    int agreed = 2;
    snprintf(path, sizeof path, "%s/session", state_dir);
    FILE *f = fopen(path, "r");
    while (f && fgets(line, sizeof line, f)) sscanf(line, "players=%d", &agreed);
    if (f) fclose(f);
    return agreed != atoi(players);
}

enum { CORES_GBA_MODE = 900, CORES_SYSTEM = 1000 };

static void add_system_rows(List *list, const char *st, const SystemGroup *g, int *next_id)
{
    char first[32], e[32], key[32];
    snprintf(key, sizeof key, "engine.%s", g->systems[0]);
    field(st, key, first, sizeof first);
    bool same = true;
    for (int i = 1; i < g->n; i++) {
        snprintf(key, sizeof key, "engine.%s", g->systems[i]);
        if (strcmp(field(st, key, e, sizeof e), first)) same = false;
    }
    for (int i = 0; i < (same ? 1 : g->n); i++) {
        snprintf(key, sizeof key, "engine.%s", g->systems[i]);
        field(st, key, e, sizeof e);
        list_add(list, (*next_id)++, same ? g->label : g->systems[i], e[0] ? engine_label(e) : "Own core",
                 e[0] ? "Every device in this session runs this core."
                      : "No core in common: each device plays with its own.");
    }
}

/* SELECT in a session: one line per system with the core the session agreed
 * on, link play first; the host can switch the GBA link. */
static void session_cores(void)
{
    static char st[OUT_MAX], out[OUT_MAX];
    static ListRow rows[ROWS_MAX];
    List list;
    int keep = -1;
    char *const status_args[] = {"status", NULL};
    ask(status_args, st, sizeof st);
    if (guest_needs_sync(st)) {
        char *const a[] = {"sync", NULL};
        working("Session Cores", "Checking the session's cores with the host", a, out, sizeof out);
    }
    while (!quit_app) {
        ask(status_args, st, sizeof st);
        if (!field_on(st, "armed")) return;
        char role[16];
        bool host = !strcmp(field(st, "role", role, sizeof role), "host");
        bool changeable = false, wireless = false;
        int next_id = CORES_SYSTEM;

        list_init(&list, rows, ROWS_MAX);
        list_add_heading(&list, "Link Play");
        for (size_t i = 0; i < sizeof LINK_SYSTEMS / sizeof *LINK_SYSTEMS; i++) {
            add_system_rows(&list, st, &LINK_SYSTEMS[i], &next_id);
            char engine[32];
            if (!strcmp(LINK_SYSTEMS[i].label, "GBA") && field(st, "engine.GBA", engine, sizeof engine)[0]) {
                wireless = gba_wireless(st, &changeable);
                char value[48];
                const char *detail;
                snprintf(value, sizeof value, "%s", wireless ? "Wireless Adapter" : "Link Cable");
                if (!changeable)
                    detail = !strcmp(engine, "mgba-dual") ? "mGBA Dual links by cable only."
                                                          : "A device in this session cannot change the GBA link.";
                else if (host) {
                    detail = "Games that use the Wireless Adapter play over it; the rest link by cable. From the next game.";
                    snprintf(value, sizeof value, "< %s >", wireless ? "Wireless Adapter" : "Link Cable");
                } else
                    detail = "The host chooses the GBA link.";
                list_add(&list, CORES_GBA_MODE, "    Mode", value, detail);
            }
        }
        list_add_heading(&list, "Shared Screen");
        for (size_t i = 0; i < sizeof SHARED_SYSTEMS / sizeof *SHARED_SYSTEMS; i++)
            add_system_rows(&list, st, &SHARED_SYSTEMS[i], &next_id);
        if (keep > 0) list_select_id(&list, keep);

        int id = menu_ex("Session Cores", NULL, &list,
                         host && changeable ? "{LEFTRIGHT} GBA link    {B} Back" : "{B} Back",
                         BTN_NONE, 0, true);
        if (id == MENU_BACK) return;
        ListRow *row = list_selected(&list);
        keep = row ? row->id : -1;
        if (keep != CORES_GBA_MODE || !host || !changeable) continue;
        if (id != CORES_GBA_MODE && id != MENU_LEFT && id != MENU_RIGHT) continue;
        char *const a[] = {"session-option", "gba_link_port", wireless ? "cable" : "wireless", NULL};
        attempt("Session Cores", "Changing the GBA link", a);
    }
}

/* The right column of the session screen: the network, this device's address
 * and every player, P1 the host. */
#define SESSION_LINES 12
static int session_lines(const char *st, char lines[SESSION_LINES][96], bool bright[SESSION_LINES])
{
    char role[16], room[16], link[24], network[64], ip[64], cable[24], you[8], v[64];
    field(st, "role", role, sizeof role);
    field(st, "inet_room", room, sizeof room);
    field(st, "link", link, sizeof link);
    field(st, "network", network, sizeof network);
    field(st, "ip", ip, sizeof ip);
    field(st, "cable", cable, sizeof cable);
    field(st, "you", you, sizeof you);
    bool host = !strcmp(role, "host");
    int n = 0;
#define LINE(b, ...) do { if (n < SESSION_LINES) { snprintf(lines[n], 96, __VA_ARGS__); bright[n++] = (b); } } while (0)
    if (room[0]) LINE(true, "Internet room %s", room);
    else if (network[0] && strcmp(network, "wifi")) LINE(true, "Ad hoc: %s", network);
    else LINE(true, "Wi-Fi");
    if (room[0] && !host && !strcmp(link, "connected")) {
        char route[24], rtt[16];
        field(st, "link_route", route, sizeof route);
        LINE(false, "%s, %s ms", !strcmp(route, "relay") ? "Relayed" : "Direct",
             field(st, "link_rtt_ms", rtt, sizeof rtt));
    } else if (ip[0] && strcmp(ip, "none")) {
        LINE(false, "%s", ip);
    }
    if (cable[0] && strcmp(cable, "off")) LINE(false, "USB cable: %s", cable);
    LINE(false, "%s", "");
    int players = 0;
    for (int i = 1; i <= 4; i++) {
        char key[32], nick[64], state[16];
        snprintf(key, sizeof key, "player_%d_nick", i);
        if (!field(st, key, nick, sizeof nick)[0]) continue;
        snprintf(key, sizeof key, "player_%d_state", i);
        field(st, key, state, sizeof state);
        snprintf(v, sizeof v, "%d", i);
        LINE(!strcmp(state, "host") || !strcmp(state, "connected"), "P%d  %s%s%s", i, nick,
             !strcmp(v, you) ? " (you)" : "",
             !strcmp(state, "lost") ? " - reconnecting" : !strcmp(state, "left") ? " - left" : "");
        players++;
    }
    if (!players && !host && field(st, "peer_nick", v, sizeof v)[0]) {
        LINE(true, "P1  %s", v);
        LINE(true, "P2  (you)");
    }
    if (host && players <= 1) LINE(false, "%s", room[0] ? "Waiting for a guest" : "Waiting for players...");
#undef LINE
    return n;
}

/* The armed session, in two columns: on the left Hosting or Joined, with
 * Configuration at the bottom (A); on the right the network, this device's
 * address and every player. SELECT: the session's cores; X: end the session
 * (host) or leave it (guest); Y: an internet room's code; B: exit the app.
 * Returns false to leave the app, true when the session is over. */
static bool session_screen(void)
{
    static char st[OUT_MAX];
    char *const args[] = {"status", NULL};
    for (;;) {
        ask(args, st, sizeof st);
        if (!field_on(st, "armed")) return true;
        char role[16], room[16], link[24];
        field(st, "role", role, sizeof role);
        field(st, "inet_room", room, sizeof room);
        field(st, "link", link, sizeof link);
        bool host = !strcmp(role, "host");
        bool guest_in = !strcmp(link, "connected") || !strcmp(link, "lost") || !strcmp(link, "left");
        bool show_code = host && room[0] && !guest_in;

        char lines[SESSION_LINES][96];
        bool bright[SESSION_LINES];
        int n = session_lines(st, lines, bright);
        char hint[160];
        snprintf(hint, sizeof hint, "{A} Configuration   SELECT Cores   %s{X} %s",
                 show_code ? "{Y} Code   " : "", host ? "End session" : "Leave");
        ui_chrome_draw(&gfx, icons, "Netplay", NULL, hint);
        SDL_Rect area = ui_content_rect();
        int split = area.w * 11 / 20, margin = 16;
        int big_h = TTF_FontLineSkip(gfx.font_big), small_h = TTF_FontLineSkip(gfx.font_small);

        int y = area.y + 12;
        gfx_text(&gfx, gfx.font_big, host ? "Hosting" : "Joined", area.x + margin, y,
                 ui_theme.text_fg, split - 2 * margin, ALIGN_LEFT);
        y += big_h + 6;
        if (room[0])
            gfx_text(&gfx, gfx.font_small, "over the Internet", area.x + margin, y, ui_theme.dim_fg,
                     split - 2 * margin, ALIGN_LEFT);
        else if (!host && !guest_in)
            gfx_text(&gfx, gfx.font_small, "Connecting to the host...", area.x + margin, y, ui_theme.dim_fg,
                     split - 2 * margin, ALIGN_LEFT);

        int rx = area.x + split + margin / 2, rw = area.w - split - margin - margin / 2;
        y = area.y + 12;
        for (int i = 0; i < n; i++) {
            if (lines[i][0])
                gfx_text(&gfx, gfx.font_small, lines[i], rx, y,
                         bright[i] ? ui_theme.text_fg : ui_theme.dim_fg, rw, ALIGN_LEFT);
            y += small_h + 4;
        }

        /* Configuration, selected, at the bottom of the left column. */
        int pill_h = big_h + 16;
        SDL_Rect pill = {area.x, (Sint16)(area.y + area.h - pill_h - 6), (Uint16)split, (Uint16)pill_h};
        gfx_fill(&gfx, &pill, ui_theme.sel_bg);
        gfx_text(&gfx, gfx.font, "Configuration", area.x + margin, pill.y + (pill_h - TTF_FontLineSkip(gfx.font)) / 2,
                 ui_theme.sel_fg, split - 2 * margin, ALIGN_LEFT);
        gfx_present(&gfx);

        Button b = input_wait(1000, &quit_app);
        if (quit_app || b == BTN_MENU) { quit_app = true; return false; }
        switch (b) {
        case BTN_B: return false;
        case BTN_A: configuration(); break;
        case BTN_SELECT: session_cores(); break;
        case BTN_Y: if (show_code) show_room(); break;
        case BTN_X:
            if (confirm(host ? "End session" : "Leave session",
                        host ? "Disconnect everyone and restore normal play?"
                             : "Leave this session and restore normal play? The others keep playing.")
                && end_session_now())
                return true;
            break;
        default: break;
        }
        if (quit_app) return false;
    }
}

static void main_menu(void)
{
    static char st[OUT_MAX];
    static ListRow rows[ROWS_MAX];
    List list;
    int keep = -1;
    while (!quit_app) {
        session_ended = false;
        char *const args[] = {"status", NULL};
        ask(args, st, sizeof st); /* exits non-zero when not armed: the fields still say so */
        bool armed = field_on(st, "armed");
        if (armed) {
            if (!session_screen()) return;
            keep = -1;
            continue;
        }
        char ip[64], note[96];
        field(st, "ip", ip, sizeof ip);
        snprintf(note, sizeof note, "%s", strcmp(ip, "none") && ip[0] ? ip : "No Wi-Fi");

        list_init(&list, rows, ROWS_MAX);
        list_add(&list, MAIN_HOST, "Host", NULL, "Start a session");
        list_add(&list, MAIN_JOIN, "Join", NULL, "Find someone hosting");
        list_add(&list, MAIN_CONFIG, "Configuration", NULL, "Nickname, cores, settings and debug");
        if (keep > 0) list_select_id(&list, keep);

        int id = menu("Netplay", note, &list, "{A} Select    {B} Exit", BTN_NONE, 0);
        if (session_ended) {
            keep = -1;
            continue;
        }
        if (id == MENU_REFRESH) {
            ListRow *row = list_selected(&list);
            keep = row ? row->id : -1;
            continue;
        }
        if (id < 0) return;
        keep = id;
        switch (id) {
        case MAIN_HOST: host(); break;
        case MAIN_JOIN: join(); break;
        case MAIN_CONFIG: configuration(); break;
        }
    }
}

/* ------------------------------------------------------------ main */

static void on_signal(int sig)
{
    (void)sig;
    quit_app = true;
    SDL_Event ev;
    ev.type = SDL_QUIT;
    SDL_PushEvent(&ev);
}

int main(void)
{
    signal(SIGTERM, on_signal);
    signal(SIGINT, on_signal);
    signal(SIGPIPE, SIG_IGN);

    const char *pak = getenv("NETPLAY_PAK");
    const char *platform = getenv("PLATFORM");
    const char *state = getenv("NETPLAY_STATE");
    if (!pak || !platform) {
        LOG_ERROR("NETPLAY_PAK and PLATFORM must be set (run launch.sh)");
        return 2;
    }
    snprintf(pak_dir, sizeof pak_dir, "%s", pak);
    snprintf(state_dir, sizeof state_dir, "%s",
             state && state[0] ? state : "/mnt/SDCARD/Saves/netplay");
    snprintf(engine, sizeof engine, "%s/bin/%s/netplay.elf", pak, platform);

    /* The theme's own font, as Onion's apps use it; Miyoo-UI's if none. */
    char font[512];
    if (!onion_theme_font(NULL, font, sizeof font)) font[0] = '\0';
    if (!gfx_init_font(&gfx, font, NULL)) {
        gfx_quit(&gfx);
        return 1;
    }
    ui_theme_init(NULL, &gfx);
    char icon_path[600];
    snprintf(icon_path, sizeof icon_path, "%s/netplay.png", pak_dir);
    ui_theme_set_app_icon(icon_path);
    icons = glyph_font_open(GLYPH_SIZE_SMALL);
    LOG_INFO("Netplay front end on %s, engine %s", platform, engine);

    if (onboarding()) main_menu();

    if (icons) TTF_CloseFont(icons);
    ui_theme_quit();
    gfx_quit(&gfx);
    return 0;
}
