/*
 * Netplay's front end on Onion (RedOnion): the menus, drawn with Miyoo-UI.
 * Every piece of session work stays in netplay.elf, which this runs headless
 * (`netplay.elf --ctl COMMAND ...`) exactly as spruce's PyUI front end does
 * (app/spruce/__main__.py): this file only draws and asks.
 *
 * launch.sh sets the environment netplay.elf expects (PLATFORM, NETPLAY_PAK,
 * NETPLAY_STATE, HOME, ...) and runs this from the app's folder, where
 * res/fonts holds Miyoo-UI's fonts.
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

#include "mui/chrome.h"
#include "mui/dialog.h"
#include "mui/gfx.h"
#include "mui/glyphs.h"
#include "mui/input.h"
#include "mui/list.h"
#include "mui/log.h"
#include "mui/onion.h"
#include "mui/theme.h"

#define OUT_MAX   16384 /* a ctl answer: peers, checks and status fit easily */
#define ROWS_MAX  32
#define FIELD_MAX 256

static Gfx gfx;
static TTF_Font *icons;
static bool quit_app; /* MENU or SDL_QUIT: leave from wherever we are */
static char engine[512];

/* ------------------------------------------------------------ engine */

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
        chrome_draw(&gfx, icons, title, NULL, "{A} OK");
        dialog_draw(&gfx, NULL, text);
        gfx_present(&gfx);
        Button b = input_wait(-1, &quit_app);
        if (quit_app || b == BTN_A || b == BTN_B) return;
        if (b == BTN_MENU) { quit_app = true; return; }
    }
}

static bool confirm(const char *title, const char *text)
{
    for (;;) {
        chrome_draw(&gfx, icons, title, NULL, "{A} Yes    {B} No");
        dialog_draw(&gfx, NULL, text);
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
            chrome_draw(&gfx, icons, title, NULL, "Please wait");
            busy_draw(&gfx, SCREEN_W / 2, SCREEN_H / 2 - 30, frame++, text);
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

/* Shows a list until A (returns the selected row's id), B (MENU_BACK) or MENU
 * (MENU_BACK, and the app quits). extra, if not BTN_NONE, is one more button
 * that returns MENU_EXTRA. With refresh_ms > 0, MENU_REFRESH comes back after
 * that long without a press, so the caller can redraw from fresh state. note
 * is the header's right-hand text and hint the footer. Row ids must be >= 0. */
#define MENU_BACK    (-1)
#define MENU_EXTRA   (-2)
#define MENU_REFRESH (-3)
static int menu(const char *title, const char *note, List *list, const char *hint, Button extra,
                int refresh_ms)
{
    for (;;) {
        chrome_draw(&gfx, icons, title, note, hint);
        bool scrolling = list_draw(&gfx, list, chrome_content());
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
        if (b == BTN_A) {
            ListRow *row = list_selected(list);
            if (row) return row->id;
            continue;
        }
        list_handle(list, b);
    }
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
    SDL_Rect area = chrome_content();
    int center = area.x + area.w / 2;
    int y = area.y + 56;
    gfx_text(&gfx, gfx.font_small, "Room", center, y, C_DIM, 0, ALIGN_CENTER);
    for (int i = 0; i < ROOM_DIGITS; i++) {
        char number[2] = {room[i], '\0'};
        gfx_text(&gfx, gfx.font_big, number, center + (2 * i - 3) * 20, y + 26,
                 digit == i ? C_ACCENT : C_WHITE, 0, ALIGN_CENTER);
    }
    y += 114;
    gfx_text(&gfx, gfx.font_small, "Passkey", center, y, C_DIM, 0, ALIGN_CENTER);
    for (int i = 0; i < PASSKEY_BUTTONS; i++)
        glyph_hint(&gfx, gfx.font, icons, passkey_hint(i < entered ? passkey[i] : '\0'),
                   center + (2 * i - 7) * 22, y + 32, C_WHITE);
    if (digit < 0 && entered < PASSKEY_BUTTONS) {
        SDL_Rect marker = {center + (2 * entered - 7) * 22 - 12, y + 68, 24, 3};
        gfx_fill(&gfx, &marker, C_ACCENT);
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
            message("Internet Room", "This room is no longer available.");
            return;
        }
        char link[24];
        field(out, "link", link, sizeof link);
        const char *detail = !strcmp(link, "connected")
            ? "Guest connected. Open the same game on both devices."
            : "Share this code with the other player.";
        chrome_draw(&gfx, icons, "Internet Room", NULL, "{B} Back");
        draw_room_code(room, passkey, -1, PASSKEY_BUTTONS);
        SDL_Rect area = chrome_content();
        gfx_text(&gfx, gfx.font, detail, area.x + area.w / 2, area.y + 284,
                 C_WHITE, area.w - 30, ALIGN_CENTER);
        gfx_present(&gfx);
        Button button = input_wait(1500, &quit_app);
        if (button == BTN_MENU) quit_app = true;
        if (quit_app || button == BTN_B) return;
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
        chrome_draw(&gfx, icons, "Join over Internet", NULL,
                    digit >= 0 ? "{DPAD} Edit room   {A} Passkey   {B} Back"
                               : "{L1} Delete   START Cancel");
        draw_room_code(room, passkey, digit, entered);
        SDL_Rect area = chrome_content();
        gfx_text(&gfx, gfx.font, digit >= 0 ? "Enter the four digits shown by the host."
                                           : "Press the eight buttons shown by the host.",
                 area.x + area.w / 2, area.y + 284, C_WHITE, area.w - 30, ALIGN_CENTER);
        gfx_present(&gfx);
        Button button = input_wait(-1, &quit_app);
        if (button == BTN_MENU) quit_app = true;
        if (quit_app || button == BTN_START) break;
        if (digit >= 0) {
            if (button == BTN_B) break;
            if (button == BTN_LEFT) digit = (digit + ROOM_DIGITS - 1) % ROOM_DIGITS;
            if (button == BTN_RIGHT) digit = (digit + 1) % ROOM_DIGITS;
            if (button == BTN_UP) room[digit] = '0' + (room[digit] - '0' + 1) % 10;
            if (button == BTN_DOWN) room[digit] = '0' + (room[digit] - '0' + 9) % 10;
            if (button == BTN_A) digit = -1;
            continue;
        }
        if (button == BTN_L1) {
            if (entered > 0) passkey[--entered] = '\0';
            else digit = 0;
            continue;
        }
        /* Miyoo-UI orders its first eight buttons U D L R A B X Y. */
        if (button < BTN_UP || button > BTN_Y) continue;
        passkey[entered++] = "UDLRABXY"[button - BTN_UP];
        if (entered < PASSKEY_BUTTONS) continue;

        char *const args[] = {"join", "internet", room, passkey, NULL};
        if (working("Join over Internet", "Finding the room and checking cores", args, out, sizeof out)) {
            message("Join over Internet", "Joined. Open the same game as the host.");
            break;
        }
        char why[FIELD_MAX];
        error_text(out, why, sizeof why);
        message("Join over Internet", why);
        if (!strncmp(why, "No host is waiting", sizeof("No host is waiting") - 1)) digit = 0;
        entered = 0;
        passkey[0] = '\0';
    }
    SDL_EnableKeyRepeat(repeat_delay, repeat_interval);
}

/* ------------------------------------------------------------ host / join */

/* Ad hoc: this device makes the network, so the other player needs no router.
 * Offered only where the engine finds an AP-capable interface. */
static void host(void)
{
    static char st[OUT_MAX];
    char *const sargs[] = {"status", NULL};
    ask(sargs, st, sizeof st);
    enum { HOST_WIFI = 1, HOST_ADHOC, HOST_INTERNET };
    ListRow rows[3];
    List list;
    list_init(&list, rows, 3);
    list_add(&list, HOST_WIFI, "This Wi-Fi network", NULL, "Both players on the same router");
    if (field_on(st, "can_host_adhoc"))
        list_add(&list, HOST_ADHOC, "Ad hoc network", NULL, "This device makes the network");
    list_add(&list, HOST_INTERNET, "Host over Internet", "Beta", "Share a room and passkey");
    int id = menu("Host", NULL, &list, "{A} Select    {B} Back", BTN_NONE, 0);
    if (id < 0) return;
    if (id == HOST_INTERNET) {
        char *const args[] = {"host", "internet", NULL};
        if (attempt("Host over Internet", "Opening an Internet room", args)) show_room();
        return;
    }
    bool adhoc = id == HOST_ADHOC;
    char *const args[] = {"host", adhoc ? "adhoc" : "wifi", NULL};
    if (!attempt("Host", adhoc ? "Starting the ad hoc network and the session"
                               : "Checking and starting the session", args))
        return;
    message("Host", adhoc ? "Hosting on this device's own network. The other player picks it "
                            "from Join in their Netplay menu, then you both start the same game."
                          : "Hosting on this Wi-Fi network. Start a game: the other player joins "
                            "from their Netplay menu.");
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
        if (!working("Join", "Looking for hosts on this network", args, out, sizeof out)) {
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
                snprintf(desc, sizeof desc, "%s - ad hoc network %s", p->platform, p->ssid);
            else
                snprintf(desc, sizeof desc, "%s - %s", p->platform, p->ip);
            list_add(&list, i, label, p->protocol == 1 ? "RetroArch" : "Linkplay", desc);
        }
        if (list.selected < 0) {
            if (!confirm("Join", "No hosts found on this network.\n\nLook again?")) return;
            continue;
        }
        int id = menu("Join", NULL, &list, "{A} Join    {Y} Look again    {B} Back", BTN_Y, 0);
        if (id == MENU_EXTRA) continue;
        if (id < 0) return;
        Peer *p = &peers[id];
        /* An ad hoc host also hands over its network's name and passphrase:
         * the engine moves this device onto that network first. */
        char *const jargs[] = {"join-peer", p->ip, p->protocol == 1 ? "retroarch" : "linkplay",
                               p->hotspot ? p->ssid : NULL, p->hotspot ? p->psk : NULL, NULL};
        if (attempt("Join", "Connecting and checking cores", jargs))
            message("Join", "Joined. Start the same game as the host: Netplay connects when "
                            "both of you are in it.");
        return;
    }
}

static void join(void)
{
    enum { JOIN_FIND = 1, JOIN_INTERNET };
    ListRow rows[2];
    List list;
    list_init(&list, rows, 2);
    list_add(&list, JOIN_FIND, "Find nearby hosts", NULL, "Shared Wi-Fi and ad hoc");
    list_add(&list, JOIN_INTERNET, "Join over Internet", "Beta", "Enter the host's room and passkey");
    int id = menu("Join", NULL, &list, "{A} Select    {B} Back", BTN_NONE, 0);
    if (id == JOIN_FIND) join_lan();
    if (id == JOIN_INTERNET) join_internet();
}

/* ------------------------------------------------------------ cores */

typedef struct {
    const char *key, *label;
    const char *values[7];
    const char *labels[7];
    const char *system;
} CoreOption;

static const CoreOption gpsp_options[] = {
    {"gpsp_serial", "Link type", {"auto", "rfu", "mul_poke", "mul_aw1", NULL},
     {"Automatic", "Wireless Adapter", "Pokémon Gen III cable", "Advance Wars cable"}, NULL},
};

static const CoreOption armgba_options[] = {
    {"armgba_link_players", "Number of players", {"2", "3", "4", NULL}, {"2", "3", "4"}, NULL},
    {"armgba_link_port", "Link port", {"cable", "wireless", NULL}, {"Cable", "Wireless Adapter"}, "GBA"},
    {"armgba_gb_link_port", "Link port", {"cable", "adapter", NULL}, {"Cable", "Four Player Adapter"}, "GB"},
    {"armgba_gb_link_timing", "Link timing", {"standard", "exact", NULL}, {"Standard", "Exact"}, "GB"},
    {"armgba_gb_model", "Game Boy model", {"Auto", "Game Boy", "Game Boy Pocket", "Game Boy Color",
                                          "Game Boy Advance", NULL},
     {"Auto", "Game Boy", "Game Boy Pocket", "Game Boy Color", "Game Boy Advance"}, "GB"},
};

static int option_index(const CoreOption *option, const char *out)
{
    char value[FIELD_MAX];
    field(out, option->key, value, sizeof value);
    for (int i = 0; option->values[i]; i++)
        if (!strcmp(option->values[i], value)) return i;
    return 0;
}

static bool core_options(const char *system, const char *core, const char *label, const char *out)
{
    const CoreOption *options;
    int count;
    if (!strcmp(core, "gpsp")) {
        options = gpsp_options;
        count = sizeof gpsp_options / sizeof *gpsp_options;
    } else if (!strcmp(core, "armgba")) {
        options = armgba_options;
        count = sizeof armgba_options / sizeof *armgba_options;
    } else {
        return false;
    }

    ListRow rows[4];
    List list;
    list_init(&list, rows, 4);
    for (int i = 0; i < count; i++) {
        const CoreOption *option = &options[i];
        if (option->system && strcmp(option->system, system)) continue;
        list_add(&list, i, option->label, option->labels[option_index(option, out)], NULL);
    }
    int id = menu(label, NULL, &list, "{A} Change    {B} Back", BTN_NONE, 0);
    if (id < 0) return false;

    const CoreOption *option = &options[id];
    ListRow value_rows[6];
    list_init(&list, value_rows, 6);
    for (int i = 0; option->values[i]; i++)
        list_add(&list, i, option->labels[i], NULL, NULL);
    list_select_id(&list, option_index(option, out));
    int value = menu(option->label, NULL, &list, "{A} Save    {B} Back", BTN_NONE, 0);
    if (value < 0) return false;
    char *const args[] = {"core-option", (char *)option->key, (char *)option->values[value], NULL};
    return attempt(label, "Saving link option", args);
}

static const char *core_state_label(const char *state)
{
    if (!strcmp(state, "dual") || !strcmp(state, "paired")) return "Paired";
    if (!strcmp(state, "link")) return "Link";
    if (!strcmp(state, "ready")) return "Ready";
    if (!strcmp(state, "available")) return "Available";
    if (!strcmp(state, "unsupported")) return "Unsupported";
    return "Installed";
}

static const char *core_system_label(const char *tag)
{
    static const struct { const char *tag, *label; } labels[] = {
        {"GB", "Game Boy / Game Boy Color"}, {"GBA", "Game Boy Advance"},
        {"GG", "Game Gear"}, {"NDS", "Nintendo DS"}, {"FC", "NES"},
        {"SFC", "SNES"}, {"MD", "Genesis / Mega Drive"}, {"SEGACD", "Sega CD / 32X"},
        {"SMS", "Master System"}, {"PS", "PlayStation"},
    };
    for (size_t i = 0; i < sizeof labels / sizeof *labels; i++)
        if (!strcmp(labels[i].tag, tag)) return labels[i].label;
    return tag;
}

static void cores(void)
{
    static char out[OUT_MAX], data[OUT_MAX];
    static ListRow rows[ROWS_MAX * 2];
    struct { char *system, *core, *label, *state; bool more; } items[ROWS_MAX];
    char *const args[] = {"cores", NULL};
    int keep = 0;
    bool refresh = true;
    while (!quit_app) {
        if (refresh && !working("Cores", "Checking cores", args, out, sizeof out)) {
            char why[FIELD_MAX];
            error_text(out, why, sizeof why);
            message("Cores", why);
            return;
        }
        strcpy(data, out);
        List list;
        list_init(&list, rows, ROWS_MAX * 2);
        const char *last = "";
        int n = 0;
        char *save;
        for (char *line = strtok_r(data, "\n", &save); line && n < ROWS_MAX;
             line = strtok_r(NULL, "\n", &save)) {
            if (strncmp(line, "core_engine\t", 12)) continue;
            char *fields[5], *next = line + 12;
            int count = 0;
            while (count < 5 && next) fields[count++] = strsep(&next, "\t");
            if (count != 5 || next || !strcmp(fields[3], "absent") ||
                !strcmp(fields[3], "unavailable")) continue;
            if (strcmp(last, fields[0])) {
                list_add_heading(&list, core_system_label(fields[0]));
                last = fields[0];
            }
            bool more = !strcmp(fields[4], "1");
            ListRow *row = list_add(&list, n, fields[2], core_state_label(fields[3]),
                                    more ? "Link options" : NULL);
            if (!row) break;
            items[n].state = fields[3];
            items[n].system = fields[0];
            items[n].core = fields[1];
            items[n].label = fields[2];
            items[n++].more = more;
        }
        if (!n) {
            message("Cores", "No supported cores were found.");
            return;
        }
        list_select_id(&list, keep);
        int id = menu("Cores", NULL, &list, "{A} Options    {B} Back", BTN_NONE, 0);
        if (id < 0) return;
        keep = id;
        if (items[id].more) {
            refresh = core_options(items[id].system, items[id].core, items[id].label, out);
        } else {
            char detail[FIELD_MAX];
            snprintf(detail, sizeof detail, "%s - %s.\n\nNetplay chooses the core when you connect.",
                     core_system_label(items[id].system), core_state_label(items[id].state));
            message(items[id].label, detail);
            refresh = false;
        }
    }
}

/* ------------------------------------------------------------ configuration */

enum {
    SET_PROTOCOL = 1, SET_HYBRID, SET_COMPAT, SET_POWERSAVE, SET_ROLLBACK,
};

static void settings(void)
{
    static char out[OUT_MAX];
    static ListRow rows[ROWS_MAX];
    List list;
    int keep = SET_PROTOCOL;
    for (;;) {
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
        list_add(&list, SET_HYBRID, "Hybrid network traffic", hybrid ? "On" : "Off",
                 "UDP inputs and hashes; applies to the next session");
        list_add(&list, SET_COMPAT, "Compatibility cores", field_on(out, "compatibility_cores") ? "On" : "Off",
                 "Use matched cores when builds differ");
        list_add(&list, SET_POWERSAVE, "Disable Wi-Fi power saving",
                 field_on(out, "disable_powersave") ? "On" : "Off", "May improve connection timing");
        list_add(&list, SET_ROLLBACK, "Rollback", field_on(out, "rollback") ? "On" : "Off",
                 "Experimental: applies when you host the next session");
        list_select_id(&list, keep);
        int id = menu("Settings", NULL, &list, "{A} Change    {B} Back", BTN_NONE, 0);
        if (id < 0) return;
        keep = id;
        if (id == SET_PROTOCOL) {
            bool ra = !strcmp(field(out, "host_protocol", v, sizeof v), "retroarch");
            char *const a[] = {"set", "host_protocol", ra ? "linkplay" : "retroarch", NULL};
            attempt("Settings", "Saving", a);
        } else if (id == SET_HYBRID) {
            char *const a[] = {"set", "hybrid_network", hybrid ? "0" : "1", NULL};
            attempt("Settings", "Saving", a);
        } else if (id == SET_COMPAT) {
            char *const a[] = {"set", "compatibility_cores",
                               field_on(out, "compatibility_cores") ? "0" : "1", NULL};
            attempt("Settings", "Saving", a);
        } else if (id == SET_ROLLBACK) {
            char *const a[] = {"set", "rollback", field_on(out, "rollback") ? "0" : "1", NULL};
            attempt("Settings", "Saving", a);
        } else if (id == SET_POWERSAVE) {
            bool off_now = field_on(out, "disable_powersave");
            if (!off_now && !confirm("Wi-Fi power saving",
                                     "Turning it off reloads the Wi-Fi driver: Wi-Fi is down for "
                                     "about ten seconds."))
                continue;
            char *const a[] = {"powersave", off_now ? "on" : "off", NULL};
            attempt("Wi-Fi power saving", "Reloading the Wi-Fi driver", a);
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
    if (!working("Checks", "Checking this device", args, out, sizeof out)) {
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
    for (;;) {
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
        list_add(&list, DBG_CHECKS, "Run checks", NULL, "RetroArch, shim, cores and network");
        list_add(&list, DBG_RESTORE, "Restore Wi-Fi", NULL, "Reconnect to your usual network");
        list_select_id(&list, keep);
        int id = menu("Debug", NULL, &list, "{A} Select    {B} Back", BTN_NONE, 0);
        if (id < 0) return;
        keep = id;
        const char *key = id == DBG_FORCE ? "force_compatibility"
                        : id == DBG_VERBOSE ? "verbose_logs"
                        : id == DBG_BACKUPS ? "session_save_backups" : NULL;
        if (key) {
            char *const a[] = {"set", (char *)key, field_on(out, key) ? "0" : "1", NULL};
            attempt("Debug", "Saving", a);
        } else if (id == DBG_CHECKS) {
            checks();
        } else if (id == DBG_RESTORE && confirm("Restore Wi-Fi", "Reconnect to your usual network?")) {
            char *const a[] = {"restore-wifi", NULL};
            attempt("Wi-Fi", "Restoring the connection", a);
        }
        if (quit_app) return;
    }
}

enum { CFG_NICK = 1, CFG_SETTINGS, CFG_DEBUG, CFG_OFF };

static void configuration(void)
{
    static char out[OUT_MAX];
    static ListRow rows[ROWS_MAX];
    List list;
    int keep = CFG_NICK;
    for (;;) {
        char *const args[] = {"settings", NULL};
        if (!ask(args, out, sizeof out)) {
            message("Configuration", "Netplay could not read its settings.");
            return;
        }
        char nick[FIELD_MAX];
        field(out, "nickname", nick, sizeof nick);
        list_init(&list, rows, ROWS_MAX);
        list_add(&list, CFG_NICK, "Nickname", nick, "Shown to other players");
        list_add(&list, CFG_SETTINGS, "Settings", NULL, "Protocol and connection options");
        list_add(&list, CFG_DEBUG, "Debug", NULL, "Checks, logs and backups");
        list_add(&list, CFG_OFF, "Turn off Netplay", NULL,
                 "End the session and restore ordinary game launches");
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
                attempt("Nickname", "Saving", a);
            }
        } else if (id == CFG_SETTINGS) {
            settings();
        } else if (id == CFG_DEBUG) {
            debug();
        } else if (id == CFG_OFF && confirm("Turn off Netplay",
                                            "Games will launch normally until you host or join again.")) {
            char *const a[] = {"off", NULL};
            if (attempt("Netplay", "Turning off", a)) return;
        }
        if (quit_app) return;
    }
}

/* ------------------------------------------------------------ main menu */

enum { MAIN_HOST = 1, MAIN_JOIN, MAIN_CONFIG, MAIN_SESSION, MAIN_END, MAIN_ROOM, MAIN_CORES };

/* One line about the armed session, from `ctl status`. */
static void session_detail(const char *st, char *out, size_t n)
{
    char role[16], host_ip[64], link[24], nick[64], rtt[16];
    field(st, "role", role, sizeof role);
    field(st, "host", host_ip, sizeof host_ip);
    field(st, "link", link, sizeof link);
    field(st, "peer_nick", nick, sizeof nick);
    field(st, "link_rtt_ms", rtt, sizeof rtt);
    bool hosting = !strcmp(role, "host");
    bool joined = !strcmp(link, "connected") || !strcmp(link, "lost") || !strcmp(link, "left");
    const char *state = !strcmp(link, "connected") ? "connected"
                      : !strcmp(link, "left") ? "left the session" : "reconnecting";
    char room[8];
    field(st, "inet_room", room, sizeof room);
    if (room[0])
        snprintf(out, n, "%s room %s - %s", hosting ? "Hosting" : "Joined", room,
                 joined ? state : "waiting for a peer");
    else if (hosting)
        snprintf(out, n, joined && nick[0] ? "Hosting - %s %s" : "Hosting - waiting for a guest",
                 nick, state);
    else if (joined && nick[0])
        snprintf(out, n, "Joined %s - %s", nick, state);
    else
        snprintf(out, n, "Joined %s", host_ip);
    if (!strcmp(link, "connected") && rtt[0] && strcmp(rtt, "0")) {
        size_t len = strlen(out);
        snprintf(out + len, n - len, ", %s ms", rtt);
    }
}

static void main_menu(void)
{
    static char st[OUT_MAX];
    static ListRow rows[ROWS_MAX];
    List list;
    int keep = -1;
    while (!quit_app) {
        char *const args[] = {"status", NULL};
        ask(args, st, sizeof st); /* exits non-zero when not armed: the fields still say so */
        bool armed = field_on(st, "armed");
        char ip[64], note[96];
        field(st, "ip", ip, sizeof ip);
        snprintf(note, sizeof note, "%s", strcmp(ip, "none") && ip[0] ? ip : "No Wi-Fi");

        list_init(&list, rows, ROWS_MAX);
        if (armed) {
            char detail[LIST_DESC_MAX];
            session_detail(st, detail, sizeof detail);
            list_add(&list, MAIN_SESSION, "Session", NULL, detail);
            char room[ROOM_DIGITS + 1], passkey[PASSKEY_BUTTONS + 1];
            char role[16];
            if (!strcmp(field(st, "role", role, sizeof role), "host") &&
                room_code(st, room, passkey))
                list_add(&list, MAIN_ROOM, "Room code", room, "Show the room and passkey");
            list_add(&list, MAIN_END, "End session", NULL, "Disconnect and return to normal play");
        } else {
            list_add(&list, MAIN_HOST, "Host", NULL, "Choose a local network or open an Internet room");
            list_add(&list, MAIN_JOIN, "Join", NULL, "Find a nearby host or enter an Internet room");
        }
        list_add(&list, MAIN_CORES, "Cores", NULL, "Supported systems and link settings");
        list_add(&list, MAIN_CONFIG, "Configuration", NULL, "Nickname, settings and debug");
        if (keep > 0) list_select_id(&list, keep);

        /* While armed, refresh every two seconds: the link state changes. */
        int id = menu("Netplay", note, &list, "{A} Select    {B} Exit", BTN_NONE, armed ? 2000 : 0);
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
        case MAIN_ROOM: show_room(); break;
        case MAIN_CORES: cores(); break;
        case MAIN_CONFIG: configuration(); break;
        case MAIN_SESSION: {
            char detail[LIST_DESC_MAX];
            session_detail(st, detail, sizeof detail);
            message("Session", detail);
            break;
        }
        case MAIN_END:
            if (confirm("End session", "Disconnect and restore normal play?")) {
                char *const a[] = {"end", NULL};
                attempt("Netplay", "Ending the session", a);
            }
            break;
        }
    }
}

/* ------------------------------------------------------------ main */

static void on_signal(int sig)
{
    (void)sig;
    quit_app = true;
}

int main(void)
{
    signal(SIGTERM, on_signal);
    signal(SIGINT, on_signal);
    signal(SIGPIPE, SIG_IGN);

    const char *pak = getenv("NETPLAY_PAK");
    const char *platform = getenv("PLATFORM");
    if (!pak || !platform) {
        LOG_ERROR("NETPLAY_PAK and PLATFORM must be set (run launch.sh)");
        return 2;
    }
    snprintf(engine, sizeof engine, "%s/bin/%s/netplay.elf", pak, platform);

    /* The theme's own font, as Onion's apps use it; Miyoo-UI's if none. */
    char font[512];
    if (!onion_theme_font(NULL, font, sizeof font)) font[0] = '\0';
    if (!gfx_init_font(&gfx, font, NULL)) {
        gfx_quit(&gfx);
        return 1;
    }
    icons = glyph_font_open(GLYPH_SIZE_SMALL);
    LOG_INFO("Netplay front end on %s, engine %s", platform, engine);

    main_menu();

    if (icons) TTF_CloseFont(icons);
    gfx_quit(&gfx);
    return 0;
}
