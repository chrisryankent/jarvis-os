/*
 * =============================================================================
 * Kryzen OS — Desktop system (desktop/desktop_init.c)
 * Language: C17
 *
 * Ties the desktop together: the app registry, the frame compositor, and
 * mouse / keyboard routing between the shell (taskbar, Start menu,
 * notifications, context menu), the window manager and the lock screen.
 *
 * This file is a unity build: it #includes the rest of the shell and the
 * apps so they share one translation unit.
 * =============================================================================
 */

#include "../kernel/kernel.h"
#include "../wm/wm.h"
#include "ui.h"
#include <string.h>
#include <stdio.h>

void ui_shell_lock_input(uint32_t key, char ch);    /* desktop/ui_shell.c */
void ui_shell_login_click(int x, int y);
int linux_app_is_window(wm_window_t *win);           /* apps/xapp_windows.c */
wm_window_t *linux_app_window_by_title(const char *title);
wm_window_t *linux_app_window_at_title(const char *title, int ordinal);
int linux_app_window_count_by_title(const char *title);
const char *linux_app_window_title(wm_window_t *win);

#include "../input/input_events.c"
#include "theme.c"
#include "sysutil.c"
#include "icons.c"
#include "linuxapps.c"
#include "notifications.c"
#include "wallpaper.c"
#include "prefs.c"
#include "shortcuts.c"
#include "desktop.c"
#include "search.c"
#include "taskbar.c"
#include "flyouts.c"
#include "../apps/file_explorer.c"
#include "../apps/shell.c"
#include "../apps/terminal.c"
#include "../apps/settings.c"
#include "../apps/calculator.c"
#include "../apps/assistant.c"
#include "../apps/security_center.c"
#include "../apps/sysmon.c"
#include "../apps/notepad.c"
#include "../apps/store.c"
#include "../apps/disks.c"
#include "../apps/devices.c"
#include "../apps/photos.c"
#include "../apps/camera.c"
#include "../apps/clock.c"
#include "../apps/environment.c"
#include "../apps/regedit.c"
#include "wayland.c"
#include "../apps/linuxdisplay.c"
#include "../apps/xapp_windows.c"
#include "../apps/torbrowser.c"
#include "../apps/winapps.c"
#include "../apps/control_panel.c"

/* ---- App registry -------------------------------------------------------- */
typedef wm_window_t *(*app_open_fn)(int x, int y, int w, int h);

typedef struct {
    desktop_app_t pub;
    app_open_fn open;
    int w, h;
    const char *aliases;        /* space-separated, lower case */
} app_entry_t;

static app_entry_t g_apps[] = {
    { { "Files",      ICON_FOLDER,   NULL }, file_explorer_open,  920, 560, "files file explorer this pc computer drives" },
    { { "Terminal",   ICON_TERMINAL, NULL }, terminal_app_open,   1060, 600, "terminal term console shell command" },
    { { "AI",         ICON_JARVIS,   NULL }, assistant_app_open,  460, 500, "assistant ai jarvis controller voice" },
    { { "Security",   ICON_SHIELD,   NULL }, security_app_open,   470, 440, "security guard" },
    { { "Settings",   ICON_GEAR,     NULL }, settings_app_open,   1000, 600, "settings personalize" },
    { { "Calculator", ICON_CALC,     NULL }, calculator_app_open, 300, 430, "calculator calc" },
    { { "Tasks",      ICON_CHART,    NULL }, sysmon_app_open,     900, 500, "system monitor taskmgr processes" },
    { { "Notepad",    ICON_FILE,     NULL }, notepad_app_open,    780, 520, "notepad editor text" },
    { { "Apps",       ICON_STORE,    NULL }, store_app_open,      760, 520, "apps store install installer packages" },
    { { "Disks",      ICON_DISKS,    NULL }, disks_app_open,      960, 600, "disks disk management manager drives partitions storage" },
    { { "Device Manager", ICON_DEVICES, NULL }, devices_app_open, 940, 600, "device manager devices hardware drivers devmgmt" },
    { { "Photos",     ICON_PHOTOS,   NULL }, photos_app_open,     900, 600, "photos pictures images viewer gallery picture" },
    { { "Camera",     ICON_CAMERA,   NULL }, camera_app_open,     760, 560, "camera webcam take photo photograph capture" },
    { { "Clock",      ICON_CLOCK,    NULL }, clock_app_open,      520, 460, "clock alarm alarms timer stopwatch" },
    { { "Run",        ICON_TERMINAL, NULL }, run_app_open,        480, 170, "run" },
    { { "Registry Editor", ICON_REGEDIT, NULL }, regedit_app_open, 1000, 600, "regedit registry editor reg" },
    { { "Environment Variables", ICON_GEAR, NULL }, environment_app_open, 820, 560, "environment variables env vars path toolchain sdk compiler java python" },
    { { "Tor Browser", ICON_BROWSER, NULL }, torbrowser_app_open, 1100, 720, "tor browser web internet firefox chrome edge www" },
    { { "Windows programs", ICON_PROGRAM, NULL }, winapps_app_open, 700, 460, "windows exe msi wine word office program software install" },
    { { "Control Panel", ICON_CONTROL, NULL }, control_panel_open, 1120, 720,
      "control panel classic control firewall backup restore file history power options mouse keyboard key mapping remap "
      "network connections ip address dns proxy programs features uninstall default programs fonts date time region "
      "user accounts credentials event viewer administrative tools troubleshooting recovery reset ease of access" },
};
#define APP_COUNT ((int)(sizeof(g_apps) / sizeof(g_apps[0])))
#define APP_WINDOW_MAX 128
static struct { app_entry_t *app; wm_window_t *window; } g_app_windows[APP_WINDOW_MAX];

void notepad_window_closed(wm_window_t *win);
void settings_window_closed(wm_window_t *win);
int taskbar_preview_handle_click(int x, int y);

/* ---- Desktop state ------------------------------------------------------- */
static struct {
    int initialized;
    int dirty;                  /* scene changed: recompose the frame */
    int cursor_dirty;           /* only the pointer moved             */
    uint64_t last_draw_tick;
    uint32_t frame_count;
    int launch_count;
} g_ds;

void desktop_invalidate(void)
{
    g_ds.dirty = 1;
}

uint32_t desktop_frame_count(void)
{
    return g_ds.frame_count;
}

int desktop_system_is_initialized(void)
{
    return g_ds.initialized;
}

/* ---- Clipboard ----------------------------------------------------------- */
#define CLIPBOARD_MAX (256 * 1024)
static char   g_clipboard[CLIPBOARD_MAX + 1];
static size_t g_clipboard_len = 0;

void clipboard_set(const char *text, size_t len)
{
    if (len > CLIPBOARD_MAX) len = CLIPBOARD_MAX;
    memcpy(g_clipboard, text, len);
    g_clipboard[len] = 0;
    g_clipboard_len = len;
}

const char *clipboard_get(size_t *len)
{
    if (len) *len = g_clipboard_len;
    return g_clipboard;
}

/* ---- Apps ----------------------------------------------------------------
 * Built-in apps (g_apps) come first, then one entry per installed package,
 * rebuilt whenever a package is installed or removed. Package entries show in
 * Start and search, not on the taskbar.
 */
#define PKG_APPS_MAX 24
static struct { desktop_app_t pub; char title[48]; char name[32]; } g_pkg_apps[PKG_APPS_MAX];
static int g_pkg_app_count = 0;
static uint32_t g_pkg_seen = 0;

static void pkg_apps_refresh(void)
{
    if (g_pkg_seen == g_pkg_generation) return;
    g_pkg_seen = g_pkg_generation;
    static pkg_info_t list[PKG_APPS_MAX];
    int n = pkg_list(list, PKG_APPS_MAX);
    for (int i = 0; i < n; i++) {
        snprintf(g_pkg_apps[i].title, sizeof(g_pkg_apps[i].title), "%s", list[i].title);
        snprintf(g_pkg_apps[i].name, sizeof(g_pkg_apps[i].name), "%s", list[i].name);
        g_pkg_apps[i].pub.name = g_pkg_apps[i].title;
        g_pkg_apps[i].pub.icon = ICON_PROGRAM;
        g_pkg_apps[i].pub.window = NULL;
    }
    g_pkg_app_count = n;
}

/* Linux applications (desktop/linuxapps.c) follow the packages. */
#define LXA_FIRST (APP_COUNT + g_pkg_app_count)

int desktop_app_count(void)
{
    pkg_apps_refresh();
    return APP_COUNT + g_pkg_app_count + lxapps_count();
}

int desktop_app_builtin_count(void)
{
    return APP_COUNT;
}

/* Translate the public app index to the installed Linux catalog index. JPK
 * apps sit between built-ins and Linux apps, so subtracting only APP_COUNT is
 * incorrect whenever a package app is installed. */
int desktop_app_linux_index(int index)
{
    pkg_apps_refresh();
    int first = APP_COUNT + g_pkg_app_count;
    if (index < first || index >= first + lxapps_count()) return -1;
    return index - first;
}

desktop_app_t *desktop_app_get(int index)
{
    if (index >= LXA_FIRST) { lxapp_t *a = lxapps_get(index - LXA_FIRST); return a ? &a->pub : NULL; }
    if (index >= APP_COUNT && index < APP_COUNT + g_pkg_app_count) return &g_pkg_apps[index - APP_COUNT].pub;
    if (index < 0 || index >= APP_COUNT) return NULL;
    return &g_apps[index].pub;
}

static int word_ieq(const char *a, const char *b, size_t blen)
{
    size_t i = 0;
    for (; i < blen; i++) {
        if (!a[i] || lower(a[i]) != lower(b[i])) return 0;
    }
    return a[i] == 0;
}

int desktop_app_find(const char *name)
{
    if (!name || !*name) return -1;

    for (int i = 0; i < APP_COUNT; i++) {
        if (word_ieq(name, g_apps[i].pub.name, strlen(g_apps[i].pub.name)))
            return i;
        for (const char *p = g_apps[i].aliases; *p;) {
            const char *end = p;
            while (*end && *end != ' ') end++;
            if (word_ieq(name, p, (size_t)(end - p)))
                return i;
            p = *end ? end + 1 : end;
        }
    }
    int lx = lxapps_find(name);                 /* an installed Linux application */
    if (lx >= 0) { pkg_apps_refresh(); return LXA_FIRST + lx; }
    return -1;
}

/* Does app `index` answer the search `q`? Built-in apps by name and their
 * other names, installed applications also by what they are and their
 * keywords. */
int desktop_app_matches(int index, const char *q)
{
    if (index >= LXA_FIRST) return lxapps_matches(index - LXA_FIRST, q);
    desktop_app_t *a = desktop_app_get(index);
    if (!a) return 0;
    if (icontains(a->name, q)) return 1;
    if (index < APP_COUNT && q[0])
        for (const char *p = g_apps[index].aliases; *p;) {
            const char *end = p;
            while (*end && *end != ' ') end++;
            char w[48];
            size_t l = (size_t)(end - p) < sizeof(w) - 1 ? (size_t)(end - p) : sizeof(w) - 1;
            memcpy(w, p, l);
            w[l] = 0;
            if (icontains(w, q)) return 1;
            p = *end ? end + 1 : end;
        }
    return 0;
}

/* What kind of app `index` is: DESKTOP_APP_BUILTIN (a Kryzen window),
 * DESKTOP_APP_PACKAGE (a .jpk console program) or DESKTOP_APP_LINUX (an
 * installed Linux application). With `about`, a line saying what it is,
 * from its .desktop file ("Word Processor: Create and edit text ..."). */
int desktop_app_kind(int index, char *about, size_t n)
{
    if (about && n) about[0] = 0;
    if (index >= LXA_FIRST) {
        lxapp_t *a = lxapps_get(index - LXA_FIRST);
        if (!a) return -1;
        if (about && n)
            snprintf(about, n, "%s%s%s%s", a->generic, a->generic[0] && a->comment[0] ? ": " : "", a->comment,
                     a->terminal ? " (runs in the Terminal)" : "");
        return DESKTOP_APP_LINUX;
    }
    if (index >= APP_COUNT && index < APP_COUNT + g_pkg_app_count) return DESKTOP_APP_PACKAGE;
    if (index < 0 || index >= APP_COUNT) return -1;
    return DESKTOP_APP_BUILTIN;
}

static void app_closed(void *ctx)
{
    int slot = -1;
    for (int i = 0; i < APP_WINDOW_MAX; i++)
        if (&g_app_windows[i] == ctx) { slot = i; break; }
    if (slot < 0) return;
    app_entry_t *app = g_app_windows[slot].app;
    wm_window_t *closed = g_app_windows[slot].window;
    if (app == &g_apps[desktop_app_find("Settings")]) settings_window_closed(closed);
    if (app == &g_apps[desktop_app_find("Notepad")]) notepad_window_closed(closed);
    if (app == &g_apps[desktop_app_find("Files")]) file_explorer_window_closed(closed);
    if (app && app->pub.window == closed) {
        app->pub.window = NULL;
        for (int i = 0; i < APP_WINDOW_MAX; i++)
            if (i != slot && g_app_windows[i].app == app && g_app_windows[i].window) {
                app->pub.window = g_app_windows[i].window;
                break;
            }
    }
    g_app_windows[slot].app = NULL;
    g_app_windows[slot].window = NULL;
}

wm_window_t *desktop_app_active_window(int index)
{
    if (index < 0) return NULL;
    if (index < APP_COUNT && !strcmp(g_apps[index].pub.name, "Tor Browser"))
        return linux_app_window_by_title("Tor Browser");
    if (index >= APP_COUNT) {
        if (index < LXA_FIRST) return NULL;
        desktop_app_t *app = desktop_app_get(index);
        if (!app) return NULL;
        for (wm_window_t *w = g_wm_ctx.windows_head; w; w = w->next)
            if (w == g_wm_ctx.focused && linux_app_is_window(w) && !strcmp(w->title, app->name)) return w;
        return linux_app_window_at_title(app->name, 0);
    }
    for (int i = 0; i < APP_WINDOW_MAX; i++)
        if (g_app_windows[i].app == &g_apps[index] && g_app_windows[i].window == g_wm_ctx.focused)
            return g_wm_ctx.focused;
    for (wm_window_t *w = g_wm_ctx.windows_head; w; w = w->next)
        for (int i = 0; i < APP_WINDOW_MAX; i++)
            if (g_app_windows[i].app == &g_apps[index] && g_app_windows[i].window == w) return w;
    return NULL;
}

int desktop_window_is_open(wm_window_t *window)
{
    if (!window) return 0;
    for (wm_window_t *w = g_wm_ctx.windows_head; w; w = w->next)
        if (w == window) return 1;
    return 0;
}

int desktop_app_window_count(int index)
{
    if (index < 0) return 0;
    if (index < APP_COUNT && !strcmp(g_apps[index].pub.name, "Tor Browser"))
        return linux_app_window_count_by_title("Tor Browser");
    if (index >= APP_COUNT) {
        if (index < LXA_FIRST) return 0;
        desktop_app_t *app = desktop_app_get(index);
        return app ? linux_app_window_count_by_title(app->name) : 0;
    }
    int count = 0;
    for (int i = 0; i < APP_WINDOW_MAX; i++) if (g_app_windows[i].app == &g_apps[index] && g_app_windows[i].window) count++;
    return count;
}

wm_window_t *desktop_app_window_at(int index, int ordinal)
{
    if (index < 0 || ordinal < 0) return NULL;
    if (index < APP_COUNT && !strcmp(g_apps[index].pub.name, "Tor Browser"))
        return linux_app_window_at_title("Tor Browser", ordinal);
    if (index >= APP_COUNT) {
        if (index < LXA_FIRST) return NULL;
        desktop_app_t *app = desktop_app_get(index);
        return app ? linux_app_window_at_title(app->name, ordinal) : NULL;
    }
    for (wm_window_t *w = g_wm_ctx.windows_head; w; w = w->next)
        for (int i = 0; i < APP_WINDOW_MAX; i++)
            if (g_app_windows[i].app == &g_apps[index] && g_app_windows[i].window == w) {
                if (ordinal-- == 0) return w;
                break;
            }
    return NULL;
}

static wm_window_t *desktop_app_open_builtin(int index)
{
    app_entry_t *app = &g_apps[index];
    int slot = -1;
    for (int i = 0; i < APP_WINDOW_MAX; i++) if (!g_app_windows[i].window) { slot = i; break; }
    if (slot < 0) {
        notification_show("Desktop", "The open-window limit has been reached.", NOTIF_WARNING, 4000);
        return NULL;
    }
    /* Cascade new windows from the top-left of the work area. */
    int step = g_ds.launch_count++ % 6;
    int x = desktop_panel_right() + 26 + step * 34;
    int y = TOPBAR_H + 14 + step * 30;
    if (x + app->w > (int)fb_get_width() - 8) x = (int)fb_get_width() - 8 - app->w;
    if (x < 0) x = 0;
    if (y + app->h > (int)fb_get_height() - TASKBAR_H) y = (int)fb_get_height() - TASKBAR_H - app->h;
    if (y < TOPBAR_H) y = TOPBAR_H;

    wm_window_t *win = app->open(x, y, app->w, app->h);
    if (!win) return NULL;
    g_app_windows[slot].app = app;
    g_app_windows[slot].window = win;
    wm_set_close_callback(win, app_closed, &g_app_windows[slot]);
    app->pub.window = win;
    desktop_invalidate();
    return win;
}

void torbrowser_reopen(void);                        /* apps/torbrowser.c */

/* An installed app (a Linux application or a .jpk package): each start is
 * a new run of it. 0 when it was started, -1 (and a notification) when not. */
int desktop_app_start(int index)
{
    if (!g_ds.initialized) return -1;
    if (index >= LXA_FIRST) {
        lxapp_t *a = lxapps_get(index - LXA_FIRST);
        if (!a) return -1;
        if (lxapps_launch(index - LXA_FIRST, NULL) == 0) return 0;
        notification_show(a->name, "The app could not be started.", NOTIF_WARNING, 4000);
        return -1;
    }
    if (index >= APP_COUNT && index < APP_COUNT + g_pkg_app_count) {
        /* a console program, shown in the Terminal */
        const char *name = g_pkg_apps[index - APP_COUNT].name;
        desktop_app_launch_new(desktop_app_find("Terminal"));
        if (pkg_run(name)) return 0;
        notification_show(g_pkg_apps[index - APP_COUNT].title, "The app could not be started.", NOTIF_WARNING, 4000);
        return -1;
    }
    return -1;
}

static wm_window_t *desktop_app_launch_impl(int index, int force_new)
{
    if (index >= APP_COUNT && g_ds.initialized) { desktop_app_start(index); return NULL; }
    if (index < 0 || index >= APP_COUNT || !g_ds.initialized) return NULL;

    if (!strcmp(g_apps[index].pub.name, "Tor Browser")) {
        wm_window_t *browser = linux_app_window_by_title("Tor Browser");
        if (browser && !force_new) { wm_set_focused(browser); return browser; }
        torbrowser_open_url(NULL);
        int count = linux_app_window_count_by_title("Tor Browser");
        return count > 0 ? linux_app_window_at_title("Tor Browser", count - 1) : NULL;
    }

    wm_window_t *existing = desktop_app_active_window(index);
    if (existing && !force_new) {
        wm_set_focused(existing);
        return existing;
    }
    return desktop_app_open_builtin(index);
}

void desktop_app_launch(int index)
{
    (void)desktop_app_launch_impl(index, 0);
}

wm_window_t *desktop_app_launch_new(int index)
{
    if (index < 0 || index >= APP_COUNT) {
        return desktop_app_launch_impl(index, 0);
    }
    return desktop_app_launch_impl(index, 1);
}

/* Taskbar icon behaviour: launch, bring forward, or minimize if already
 * in front. */
void desktop_app_activate(int index)
{
    if (index >= APP_COUNT) {
        desktop_app_t *app = desktop_app_get(index);
        wm_window_t *external = app ? linux_app_window_by_title(app->name) : NULL;
        if (!external) { desktop_app_launch(index); return; }
        if (external == g_wm_ctx.focused && !external->minimized) wm_set_minimized(external, 1);
        else wm_set_focused(external);
        return;
    }
    if (index < 0) return;
    wm_window_t *win = desktop_app_active_window(index);

    if (!win)
        desktop_app_launch(index);
    else if (win == g_wm_ctx.focused && !win->minimized)
        wm_set_minimized(win, 1);
    else
        wm_set_focused(win);
}

void desktop_system_open_app(const char *app)
{
    if (!g_ds.initialized || !app) return;

    int idx = desktop_app_find(app);
    if (idx >= 0) {
        desktop_app_launch_new(idx);
    } else {
        terminal_printf("[DESKTOP] Unknown app: %s\n", app);
    }
}

void desktop_system_close_all(void)
{
    while (g_wm_ctx.windows_head)
        wm_close_window(g_wm_ctx.windows_head);
}

/* Typed questions take the same route as recognised speech. */
void desktop_ask_jarvis(const char *text)
{
    if (!text || !*text) return;

    desktop_app_launch(desktop_app_find("assistant"));
    if (!assistant_enabled()) return;           /* its window offers to set it up */

    static ipc_message_t msg;       /* 4 KB payload: keep it off the stack */
    size_t len = strlen(text);
    if (len >= sizeof(msg.payload)) len = sizeof(msg.payload) - 1;

    memset(&msg, 0, sizeof(msg));
    msg.type = IPC_VOICE_INPUT;
    msg.sender_pid = IPC_SENDER_KEYBOARD;       /* typed: allowed with voice commands off */
    memcpy(msg.payload, text, len);
    msg.payload_len = len;
    ipc_send(&msg);
}

/* ---- Settings that take effect outside the Settings app ----------------- */
void desktop_apply_settings(void)
{
    /* The new default is Windows-style Light with the color home screen.
     * Migrate an older installation once, then leave later user theme
     * choices alone. */
    if (setting_get_int("ui_theme_migration", 0) < 1) {
        setting_set_int("theme", THEME_LIGHT);
        setting_set_int("ui_theme_migration", 1);
    }
    theme_set_mode((theme_mode_t)setting_get_int("theme", THEME_LIGHT));
    theme_set_accent(setting_get_int("accent", 0));
    theme_set_wallpaper(setting_get_int("wallpaper", 0));
    sys_set_clock_24h(setting_get_int("clock_24h", 1));
    {   /* the keyboard layout chosen during installation */
        char kb[16];
        setting_get("kbd_layout", kb, sizeof(kb));
        kbd_layout_set(kbd_layout_by_id(kb));
    }
    ui_shell_set_mouse(setting_get_int("mouse_speed", 2), setting_get_int("mouse_swap", 0));
    kbd_set_repeat(setting_get_int("key_repeat_delay", 500), setting_get_int("key_repeat_rate", 30));
    {   /* the PC's own network settings (Control Panel), once */
        static int net_done;
        if (!net_done) { net_done = 1; net_config_load(); fw_load(); kbd_remap_load(); }
    }
    audio_set_volume(setting_get_int("volume", 80));
    ai_tools_set_ask_first(setting_get_int("ai_ask_first", 0));
    if (setting_get_int("airplane", 0)) net_set_offline(1);
    if (setting_get_int("dev_net_off", 0)) net_set_adapter_enabled(0);
    if (setting_get_int("dev_audio_off", 0)) audio_set_enabled(0);
    if (setting_get_int("mute", 0)) audio_set_volume(0);
    prefs_apply_display();
    static int res_done;
    if (!res_done) {                    /* saved resolution: once, at start-up */
        res_done = 1;
        char r[16], msg[160];
        setting_get("resolution", r, sizeof(r));
        if (r[0]) prefs_apply_resolution(r, msg, sizeof(msg));
    }
}

/* The screen mode changed: re-fit the work area, windows and wallpaper. */
static void desktop_display_changed(void)
{
    int W = (int)fb_get_width(), H = (int)fb_get_height();
    g_wm_ctx.screen_w = (uint32_t)W;
    g_wm_ctx.screen_h = (uint32_t)H;
    wm_set_workarea(0, TOPBAR_H, W, H - TASKBAR_H - TOPBAR_H);
    for (wm_window_t *w = g_wm_ctx.windows_head; w; w = w->next) {
        if (w->state != WIN_STATE_NORMAL) {           /* maximized or snapped: re-apply */
            wm_window_state_t st = w->state;
            w->state = WIN_STATE_NORMAL;
            if (st == WIN_STATE_MAXIMIZED) wm_set_maximized(w, 1);
            else wm_snap_window(w, st);
            continue;
        }
        if (w->w > W) w->w = W;
        if (w->h > H - TASKBAR_H) w->h = H - TASKBAR_H;
        if (w->x + w->w > W) w->x = W - w->w;
        if (w->y + w->h > H - TASKBAR_H) w->y = H - TASKBAR_H - w->h;
        if (w->x < 0) w->x = 0;
        if (w->y < TOPBAR_H) w->y = TOPBAR_H;
    }
    desktop_wallpaper_invalidate();
    desktop_files_changed();
    desktop_invalidate();
}

/* What the host side (voice bridge, language model, voice) must know. With
 * ai=0 the host does not load the language model; with mic=0 it does not
 * open the microphone at all. */
void desktop_send_host_prefs(void)
{
    char p[48];
    snprintf(p, sizeof(p), "name=%s", assistant_has_name() ? assistant_name() : "");
    ai_host_pref(p);
    ai_host_pref(assistant_voice_female() ? "voice=female" : "voice=male");
    snprintf(p, sizeof(p), "web=%d", setting_get_int("ai_web", 1));
    ai_host_pref(p);
    snprintf(p, sizeof(p), "volume=%d", setting_get_int("voice_volume", 100));
    ai_host_pref(p);
    /* Keep host Whisper active until Gemini has passed its startup check. */
    int host_listen = assistant_listening() && !ai_online_speech_ready();
    ai_host_pref(host_listen ? "listen=1" : "listen=0");
    if (assistant_listening())
        terminal_printf("[VOICE] Microphone route: %s\n", host_listen ? "host bridge (local Whisper)" : "Gemini (guest audio)");
    ai_host_pref(assistant_voice_signin() ? "signin_voice=1" : "signin_voice=0");
    /* The online model runs in this OS (kernel/ai_online.c) with the key
     * that never leaves it except to the provider: the host's own online
     * client stays off and holds no key. */
    ai_host_pref("online_key=");
    ai_host_pref("online=0");
    ai_online_reload();                     /* sign-in, airplane mode or AI switch changed */
    ai_host_pref(assistant_enabled() ? "ai=1" : "ai=0");
}

/* The assistant app shows the name the user gave it; its settings keys
 * (taskbar pin, startup) keep the fixed key "JARVIS" so a rename keeps them. */
static int assistant_app_index(void)
{
    for (int i = 0; i < APP_COUNT; i++)
        if (g_apps[i].open == assistant_app_open) return i;
    return -1;
}

const char *desktop_app_key(int index)
{
    if (index >= 0 && index == assistant_app_index()) return "JARVIS";
    desktop_app_t *a = desktop_app_get(index);
    /* the browser kept its key when it became Tor Browser: saved pins and
     * startup settings ("Browser") still apply to it */
    if (a && !strcmp(a->name, "Tor Browser")) return "Browser";
    return a ? a->name : "";
}

static void desktop_assistant_refresh_name(void)
{
    int i = assistant_app_index();
    if (i < 0) return;
    g_apps[i].pub.name = assistant_name();
    if (g_apps[i].pub.window)
        snprintf(g_apps[i].pub.window->title, sizeof(g_apps[i].pub.window->title), "%s", assistant_name());
}

/* Settings > Assistant changed (turned on or off, renamed, new voice, voice
 * commands): tell the host and redraw. announce: it was just turned on. */
void desktop_assistant_changed(int announce)
{
    desktop_assistant_refresh_name();
    desktop_send_host_prefs();
    if (!assistant_enabled()) ui_shell_set_status("READY");
    if (announce) {
        char line[160];
        snprintf(line, sizeof(line), assistant_listening()
                     ? "Hello, I'm %s. Speak naturally or type to me in my window."
                     : "Hello, I'm %s. Type to me in my window, or turn on voice commands in Settings.",
                 assistant_name());
        notification_show(assistant_name(), "The AI is on.", NOTIF_INFO, 6000);
        ui_shell_display(line);
        tts_speak(line, strlen(line));
    }
    desktop_invalidate();
}

/* Apps chosen in Settings > Apps > Startup open after each sign-in. */
static void run_startup_apps(void)
{
    for (int i = 0; i < APP_COUNT; i++) {
        char key[48];
        if (i == assistant_app_index() && !assistant_enabled()) continue;
        snprintf(key, sizeof(key), "startup_%s", desktop_app_key(i));
        if (setting_get_int(key, 0)) desktop_app_launch(i);
    }
}

static uint64_t g_last_input_tick = 0;
void desktop_note_input(void) { g_last_input_tick = g_kstate.uptime_ticks; }

/* Sign out: close this user's windows, forget the conversation, end the
 * session and return to the sign-in screen. */
void desktop_sign_out(void)
{
    start_menu_close();
    notifications_close_center();
    desktop_context_close();
    shell_flyout_close();
    desktop_system_close_all();
    ui_shell_clear_lines();
    ai_host_pref("forget");
    user_session_end();
    ui_shell_show_lock_screen();
}

void desktop_lock(void)
{
    start_menu_close();
    notifications_close_center();
    desktop_context_close();
    ui_shell_show_lock_screen();
}

/* Print Screen / Win+Shift+S / "screenshot": the current frame as a PNG in
 * Pictures/Screenshots. */
void desktop_take_screenshot(char *saved, size_t n)
{
    saved[0] = 0;
    const char *dir = "/kryzen/data/Pictures/Screenshots";
    if (!vfs_is_dir("/kryzen/data/Pictures")) vfs_mkdir("/kryzen/data/Pictures");
    if (!vfs_is_dir(dir)) vfs_mkdir(dir);
    sys_time_t t;
    sys_get_time(&t);
    char path[160];
    snprintf(path, sizeof(path), "%s/Screenshot %04d-%02d-%02d %02d%02d%02d.png", dir, t.year, t.month, t.day, t.hour, t.minute, t.second);
    if (image_save_png(path, fb_get_base(), (int)fb_get_width(), (int)fb_get_height()) != 0) return;
    snprintf(saved, n, "%s", path);
    notification_show("Screenshot saved", "Saved in Pictures > Screenshots. Open Photos to see it.", NOTIF_INFO, 4000);
    desktop_files_changed();
}

static void power_screen(const char *text)
{
    fb_reset_clip();
    fb_clear(0x00000000);
    ui_text_center(0, (int)fb_get_height() / 2 - 8, (int)fb_get_width(), text, 0x00FFFFFF);
    fb_cursor_show(0);
    fb_present();
}

static int window_still_open(wm_window_t *w)
{
    for (wm_window_t *x = g_wm_ctx.windows_head; x; x = x->next)
        if (x == w) return 1;
    return 0;
}

/* Before power-off or restart: ask every window to close, as clicking its X
 * does. An app holding unsaved work (Notepad) stays open and asks Save /
 * Don't save; then power-off waits instead of throwing the work away.
 * Returns 1 when everything closed. */
int desktop_close_windows_for_power(const char *action)
{
    wm_window_t *list[64];
    int n = 0;
    for (wm_window_t *w = g_wm_ctx.windows_head; w && n < 64; w = w->next) list[n++] = w;
    for (int i = 0; i < n; i++)
        if (window_still_open(list[i])) wm_request_close(list[i]);
    wm_window_t *left = g_wm_ctx.windows_head;
    if (!left) return 1;
    char said[160];
    snprintf(said, sizeof(said), "%s has unsaved changes. Save or discard them, then %s again.",
             left->title[0] ? left->title : "An app", action);
    terminal_printf("[POWER] Not yet: %s\n", said);
    wm_set_focused(left);
    ui_shell_display(said);
    tts_speak(said, strlen(said));
    g_ds.dirty = 1;
    return 0;
}

void desktop_system_shutdown(void)
{
    if (!desktop_close_windows_for_power("shut down")) return;
    power_screen("Shutting down...");
    reg_flush();
    diskfs_sync();          /* nothing unsaved is lost */
    sys_poweroff();
}

void desktop_system_restart(void)
{
    if (!desktop_close_windows_for_power("restart")) return;
    power_screen("Restarting...");
    reg_flush();
    diskfs_sync();          /* nothing unsaved is lost */
    sys_reboot();
}

/* ---- Initialization ------------------------------------------------------ */
void desktop_system_init(void)
{
    if (g_ds.initialized)
        return;

    uint32_t W = fb_get_width(), H = fb_get_height();
    terminal_printf("[DESKTOP] Initializing desktop at %ux%u\n", W, H);

    if (W == 0 || H == 0) {
        terminal_puts("[DESKTOP] No framebuffer; desktop disabled\n");
        return;
    }

    wm_init(W, H);
    wm_set_workarea(0, TOPBAR_H, (int)W, (int)H - TASKBAR_H - TOPBAR_H);
    theme_init();
    input_queue_init();
    notifications_init();
    taskbar_init();
    desktop_init();
    wayland_init();

    g_ds.initialized = 1;
    g_ds.dirty = 1;

    notification_show("Welcome to Kryzen OS",
                      "Click Start to open apps, or Settings to make it yours.",
                      NOTIF_INFO, 6000);
    terminal_puts("[DESKTOP] Desktop system ready\n");
}

/* ---- Frame compositor ----------------------------------------------------
 * Called from the kernel main loop on every wake-up. A full frame is only
 * composed when something changed (or twice a second for the clock and the
 * terminal caret); plain pointer movement repaints just the pointer.
 */
void desktop_system_render(void)
{
    if (!g_ds.initialized)
        return;

    uint64_t now = g_kstate.uptime_ticks;

    /* Scheduler events raised inside other processes (they must not touch
     * the UI themselves) are shown from here, on the desktop process. */
    governor_tick();        /* resource policy: AI advice or built-in rules */

    /* Save changed files to disk every two seconds. */
    static uint64_t last_sync;
    if (now - last_sync >= 200) {
        last_sync = now;
        reg_flush();
        diskfs_sync();
        /* hardware or apps changed: rebuild the live registry keys */
        static uint32_t seen_storage, seen_pkg;
        if (seen_storage != g_storage_generation || seen_pkg != g_pkg_generation) {
            seen_storage = g_storage_generation;
            seen_pkg = g_pkg_generation;
            reg_refresh_live();
        }
    }

    /* Output printed by user programs appears in the Terminal. */
    static char prog_out[512];
    size_t out_len = user_console_read(prog_out, sizeof(prog_out) - 1);
    if (out_len) {
        prog_out[out_len] = 0;
        terminal_puts(prog_out);                            /* serial log */
        desktop_app_t *term = desktop_app_get(desktop_app_find("Terminal"));
        if (term && term->window)
            terminal_app_write(prog_out);
        g_ds.dirty = 1;
    }

    char sched_msg[96];
    if (scheduler_take_event(sched_msg, sizeof(sched_msg))) {
        int usb = !strncmp(sched_msg, "USB drive", 9);
        if (!strcmp(sched_msg, "Disk check finished")) {
            diskfs_check_t ck;
            diskfs_check_status(&ck);
            notification_show("Disk check finished", ck.summary, ck.problems ? NOTIF_WARNING : NOTIF_INFO, 8000);
            ai_tools_disk_check_done();
        } else
            notification_show(usb ? "USB" : "Process manager", sched_msg, usb ? NOTIF_INFO : NOTIF_WARNING, 8000);
        /* AutoPlay: show the new drive in This PC */
        if (!strncmp(sched_msg, "USB drive connected", 19) && setting_get_int("autoplay", 1) && ui_shell_is_desktop()) {
            file_explorer_open_new_window("::thispc");
        }
    }

    /* Sign-in after each unlock: startup apps; idle: lock automatically. */
    static int was_desktop = 0;
    int is_desktop = ui_shell_is_desktop();
    if (is_desktop && !was_desktop) { g_last_input_tick = now; desktop_assistant_refresh_name(); run_startup_apps(); }
    was_desktop = is_desktop;
    int idle_min = setting_get_int("presentation", 0) ? 0 : setting_get_int("lock_after_min", 0);   /* presentation mode: stay awake */
    if (is_desktop && idle_min > 0 && account_has_sign_in() && now - g_last_input_tick > (uint64_t)idle_min * 6000)
        desktop_lock();

    /* Settings' focus sessions, do-not-disturb schedule and Storage Sense
     * keep time with the screen off too. */
    static uint64_t last_settings_tick;
    if (now - last_settings_tick >= 50) { last_settings_tick = now; settings_tick(); }

    /* Screen off after inactivity (Settings > Display > Power): a black
     * frame until the next key press or mouse movement. */
    static int screen_off = 0;
    int off_min = setting_get_int("presentation", 0) ? 0 : setting_get_int("screen_off_min", 0);
    if (off_min > 0 && now - g_last_input_tick > (uint64_t)off_min * 6000) {
        if (!screen_off) {
            screen_off = 1;
            fb_reset_clip();
            fb_clear(0);
            fb_cursor_show(0);
            fb_present();
        }
        return;
    }
    if (screen_off) { screen_off = 0; fb_cursor_show(1); g_ds.dirty = 1; }

    if (notifications_tick())
        g_ds.dirty = 1;
    shell_poll_downloads();
    static uint64_t last_pref_tick;
    if (now - last_pref_tick >= 50) { last_pref_tick = now; prefs_tick(); clock_tick(); control_panel_tick(); }
    if (now - g_ds.last_draw_tick >= 50)
        g_ds.dirty = 1;

    if (!g_ds.dirty) {
        if (g_ds.cursor_dirty) {
            fb_cursor_refresh();
            g_ds.cursor_dirty = 0;
        }
        return;
    }

    g_ds.dirty = 0;
    g_ds.cursor_dirty = 0;
    g_ds.last_draw_tick = now;
    g_ds.frame_count++;

    if (!ui_shell_is_desktop()) {
        ui_shell_render_fullscreen();       /* boot / setup / lock screen */
        return;
    }

    fb_reset_clip();
    desktop_draw();
    wm_draw_all(fb_get_base());
    wm_draw_snap_preview();
    taskbar_draw();
    start_menu_draw();
    notifications_draw();
    shell_flyout_draw();
    desktop_context_draw();
    fb_present();
}

/* ---- Mouse --------------------------------------------------------------- */
void desktop_system_handle_mouse_move(int x, int y)
{
    g_last_input_tick = g_kstate.uptime_ticks;
    fb_cursor_set_pos(x, y);
    g_ds.cursor_dirty = 1;

    if (!g_ds.initialized || !ui_shell_is_desktop())
        return;

    int changed = 0;
    if (shell_flyout_dragging()) {
        if (shell_flyout_hover(x, y)) g_ds.dirty = 1;
        return;
    }
    if (wm_is_dragging()) {
        changed = wm_handle_mouse_move(x, y);
    } else {
        changed |= desktop_context_hover(x, y);
        changed |= start_menu_hover(x, y);
        changed |= taskbar_hover(x, y);
        changed |= desktop_panel_hover(x, y);
        changed |= shell_flyout_hover(x, y);
        changed |= wm_handle_mouse_move(x, y);
    }
    if (changed)
        g_ds.dirty = 1;
}

void desktop_open_icon(int icon)
{
    const char *target = desktop_get_icon_target(icon);

    if (!strncmp(target, "::", 2) || !strcmp(target, "/kryzen/trash") ||
        (target[0] == '/' && vfs_is_dir(target))) {
        /* This PC, the Recycle Bin (even while it is still empty) or a folder */
        file_explorer_open_new_window(target);
    } else if (!strcmp(target, "@network")) {
        settings_show_page("network");
    } else if (target[0] == '/') {
        shell_open_path(target);
    } else if (target[0]) {
        desktop_system_open_app(target);
    }
}

void desktop_system_handle_mouse_click(int x, int y, int button)
{
    if (!g_ds.initialized)
        return;
    g_ds.dirty = 1;

    if (!ui_shell_is_desktop()) {          /* sign-in or first-run setup screen */
        if (button == 1) ui_shell_login_click(x, y);
        return;
    }

    /* Clicking anywhere accepts a desktop rename in progress. */
    if (desktop_rename_active())
        desktop_rename_finish(1);

    /* Top-most layers first. */
    if (desktop_context_click(x, y))
        return;
    if (taskbar_preview_handle_click(x, y))
        return;
    if (shell_flyout_is_open()) {
        if (shell_flyout_click(x, y)) return;
        if (y < (int)fb_get_height() - TASKBAR_H) { shell_flyout_close(); return; }  /* click outside dismisses it */
    }
    if (button == 2 && taskbar_handle_right_click(x, y))
        return;
    if (taskbar_handle_click(x, y))
        return;
    if (taskbar_is_start_menu_open()) {
        if (!start_menu_click(x, y))
            start_menu_close();             /* click outside dismisses it */
        return;
    }
    if (notifications_center_is_visible()) {
        if (!notifications_click(x, y))
            notifications_close_center();
        return;
    }

    /* A right-click anywhere first dismisses a menu that is already open
     * (handled above), then goes to the window or desktop under it. */
    if (wm_handle_mouse_click(x, y, button))
        return;

    /* Bare desktop */
    if (button == 2) {
        desktop_context_open(x, y);
    } else if (button == 1) {
        int icon = desktop_handle_click(x, y);
        if (icon >= 0)
            desktop_open_icon(icon);
    }
}

void desktop_system_handle_mouse_release(int x, int y, int button)
{
    if (!g_ds.initialized || !ui_shell_is_desktop())
        return;
    shell_flyout_release();
    wm_handle_mouse_release(x, y, button);
    g_ds.dirty = 1;
}

/* The wheel goes to the window under the pointer (as on Windows 10/11),
 * one event per notch; delta > 0 = scroll up. */
void desktop_system_handle_mouse_wheel(int x, int y, int delta)
{
    g_last_input_tick = g_kstate.uptime_ticks;
    if (!g_ds.initialized || !ui_shell_is_desktop()) return;
    if (taskbar_is_start_menu_open() || desktop_context_is_open()) return;
    if (shell_flyout_wheel(x, y, delta)) { g_ds.dirty = 1; return; }
    wm_window_t *win = wm_window_at_point(x, y);
    if (!win || !win->on_event) return;
    int cx, cy, cw, ch;
    wm_get_client(win, &cx, &cy, &cw, &ch);
    wm_input_event_t ev;
    ev.type = IE_MOUSE_WHEEL;
    ev.timestamp = (uint32_t)g_kstate.uptime_ticks;
    ev.data.mouse.x = x - cx;
    ev.data.mouse.y = y - cy;
    int lines = setting_get_int("scroll_lines", 3);
    for (int i = 0; i < (delta < 0 ? -delta : delta); i++) {
        ev.data.mouse.button = delta > 0 ? lines : -lines;
        win->on_event(win, &ev);
    }
    g_ds.dirty = 1;
}

/* ---- Keyboard ------------------------------------------------------------ */
/* Global shortcuts. Returns 1 if the key was consumed. */
static int desktop_shortcut(uint32_t key, int mods)
{
    if (key == WM_KEY_PRTSC || ((mods & KMOD_SUPER) && (mods & KMOD_SHIFT) && lower((char)key) == 's')) {
        char saved[160];
        desktop_take_screenshot(saved, sizeof(saved));
        return 1;
    }
    if ((mods & KMOD_CTRL) && (mods & KMOD_SHIFT) && key == WM_KEY_ESC) {
        desktop_app_launch_new(desktop_app_find("Tasks"));
        return 1;
    }
    if (key == WM_KEY_SUPER_TAP || ((mods & KMOD_CTRL) && key == WM_KEY_ESC)) {
        taskbar_toggle_start_menu();
        return 1;
    }

    if ((mods & KMOD_SUPER) && key >= '1' && key <= '9') {   /* the n-th app on the taskbar */
        int want = (int)(key - '1');
        for (int i = 0; i < desktop_app_builtin_count(); i++) {
            if (!taskbar_is_pinned(i) || (!assistant_enabled() && !strcmp(desktop_app_key(i), "JARVIS"))) continue;
            if (want-- == 0) { desktop_app_activate(i); break; }
        }
        return 1;
    }
    if ((mods & KMOD_SUPER) && (mods & KMOD_CTRL) && lower((char)key) == 'c' && settings_color_filter_toggle())
        return 1;                                            /* Win+Ctrl+C: colour filter on / off */
    if (mods & KMOD_SUPER) {
        static const struct { char k; const char *app; } open_keys[] = {
            { 'e', "Files" }, { 't', "Terminal" }, { 'b', "Tor Browser" }, { 'w', "Notepad" }, { 'i', "Settings" },
            { 'c', "Calculator" }, { 'p', "Photos" }, { 'k', "Clock" }, { 'o', "Apps" }, { 'u', "Disks" },
            { 'x', "Device Manager" }, { 'h', "Security" }, { 'g', "Registry Editor" }, { 'r', "Run" },
        };
        char lk = lower((char)key);
        for (size_t i = 0; i < sizeof(open_keys) / sizeof(open_keys[0]); i++)
            if (lk == open_keys[i].k) { desktop_app_launch_new(desktop_app_find(open_keys[i].app)); return 1; }
        switch (lk) {
        case 's': if (!taskbar_is_start_menu_open()) taskbar_toggle_start_menu(); return 1;
        case '/': settings_show_shortcuts();                           return 1;
        case 'm':
        case 'd': wm_minimize_all();                                   return 1;
        case 'j': desktop_app_launch_new(desktop_app_find("assistant"));  return 1;
        case 'l': desktop_lock();                                      return 1;
        case 'a': shell_flyout_toggle(FLY_QUICK);                      return 1;
        case 'n': shell_flyout_toggle(FLY_CALENDAR);                   return 1;
        default: break;
        }
    }
    if ((mods & KMOD_CTRL) && (mods & KMOD_ALT) && lower((char)key) == 't') {
        desktop_app_launch_new(desktop_app_find("Terminal"));
        return 1;
    }
    return 0;
}

void desktop_dispatch_event(wm_input_event_t *event)
{
    g_last_input_tick = g_kstate.uptime_ticks;
    if (!g_ds.initialized || !event)
        return;

    if (!ui_shell_is_desktop()) {          /* sign-in or first-run setup screen */
        if (event->type == IE_KEY_DOWN)
            ui_shell_lock_input(event->data.keyboard.key, 0);
        else if (event->type == IE_TEXT_INPUT)
            ui_shell_lock_input(0, event->data.text.ch);
        g_ds.dirty = 1;
        return;
    }

    switch (event->type) {
    case IE_KEY_DOWN: {
        uint32_t key = event->data.keyboard.key;
        int mods = event->data.keyboard.mods;
        g_ds.dirty = 1;

        if (desktop_rename_active()) {
            desktop_rename_input(key, 0);
            return;
        }
        if (desktop_shortcut(key, mods))
            return;
        if (start_menu_key(key, mods))
            return;
        /* With no window focused, Delete / F2 act on the selected desktop icon. */
        if (!g_wm_ctx.focused && key == WM_KEY_DELETE) {
            desktop_delete_selected();
            return;
        }
        if (key == WM_KEY_ESC && (desktop_context_is_open() || shell_flyout_is_open() ||
                                  notifications_center_is_visible())) {
            shell_flyout_close();
            desktop_context_close();
            notifications_close_center();
            return;
        }
        wm_handle_input(event);
        break;
    }
    case IE_TEXT_INPUT:
        g_ds.dirty = 1;
        if (desktop_rename_active()) {
            desktop_rename_input(0, event->data.text.ch);
            return;
        }
        if (start_menu_text(event->data.text.ch))
            return;
        wm_handle_input(event);
        break;
    case IE_KEY_UP:
        wm_handle_input(event);
        break;
    default:
        break;
    }
}

/* Kept for callers that inject input directly (voice commands, tests). */
void desktop_system_handle_key(uint32_t key, int mods)
{
    input_key_press(key, mods);
    input_process_queue();
}

void desktop_system_handle_key_up(uint32_t key, int mods)
{
    input_key_release(key, mods);
    input_process_queue();
}

void desktop_system_handle_text_input(char ch)
{
    input_text_char(ch);
    input_process_queue();
}

/* ---- Diagnostics --------------------------------------------------------- */
void desktop_system_status(void)
{
    terminal_printf("[DESKTOP STATUS]\n");
    terminal_printf("  Frames rendered: %u\n", g_ds.frame_count);
    terminal_printf("  Open windows: %d\n", wm_count_windows());
    terminal_printf("  Notifications: %d (%d unread)\n",
        notifications_get_count(), notifications_get_unread_count());
    terminal_printf("  Theme: %s\n", theme_get_name());
    terminal_printf("  AI Core: %s\n", g_kstate.ai_ready ? "READY" : "LOADING");
    terminal_printf("  Speech: %s\n", g_kstate.speech_ready ? "READY" : "LOADING");
    terminal_printf("  Security: %s\n", g_kstate.security_enabled ? "ENABLED" : "DISABLED");
}
