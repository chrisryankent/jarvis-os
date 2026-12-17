/*
 * =============================================================================
 * Kryzen OS — Windows programs (apps/winapps.c)
 * Language: C17
 *
 * Installs the Windows layer and starts Windows programs. Kryzen OS does not
 * reimplement Windows: this window drives Wine on the Linux layer (see
 * kernel/windows.c) and lists what is installed in the Windows drive C:, so
 * .exe and .msi files open the way every other file does.
 *
 * Each Windows program gets an independent Kryzen window and private X11
 * display. Wine translates Windows window and input calls to that display.
 * =============================================================================
 */

#include "../kernel/kernel.h"
#include "../wm/wm.h"
#include "../desktop/ui.h"
#include <string.h>
#include <stdio.h>

int windows_app_window_start(const char *path, const char *title);

#define WA_MAX_PROGS 64
#define WA_BTN_Y     150
#define WA_BTN_W     200
#define WA_ROW_H     30
#define WA_LIST_Y    (WA_BTN_Y + 50)

typedef struct {
    wm_window_t *window;
    char pending[512];                  /* a file asked for before the layer was installed */
    int  last_state;
    char progs[16384];                  /* "<name>\t<shortcut>" per line, from windows_programs */
    int  nprogs;
    char *name[WA_MAX_PROGS], *path[WA_MAX_PROGS];
    uint64_t listed_at;                 /* when the list was last read (ticks) */
    int  scroll;
    char note[200];
} winapps_state_t;

#define WINAPPS_WINDOW_MAX 8
static winapps_state_t wa_slots[WINAPPS_WINDOW_MAX];
static winapps_state_t *wa_current = &wa_slots[0];
#define g_wa (*wa_current)

static winapps_state_t *wa_state_alloc(void)
{
    for (int i = 0; i < WINAPPS_WINDOW_MAX; i++)
        if (!wa_slots[i].window || !desktop_window_is_open(wa_slots[i].window)) return &wa_slots[i];
    return NULL;
}

static void wa_bind_window(wm_window_t *win)
{
    if (win && win->user_data) wa_current = (winapps_state_t *)win->user_data;
}

/* Reads the installed programs out of drive C:, at most every few seconds. */
static void wa_refresh(int force)
{
    if (!force && g_wa.listed_at && g_kstate.uptime_ticks - g_wa.listed_at < 500) return;
    g_wa.listed_at = g_kstate.uptime_ticks ? g_kstate.uptime_ticks : 1;
    g_wa.nprogs = 0;
    if (!windows_installed()) { g_wa.progs[0] = 0; return; }
    windows_programs(g_wa.progs, sizeof(g_wa.progs));
    for (char *p = g_wa.progs; *p && g_wa.nprogs < WA_MAX_PROGS;) {
        char *eol = strchr(p, '\n');
        char *tab = strchr(p, '\t');
        if (!eol) break;
        *eol = 0;
        if (tab && tab < eol) {
            *tab = 0;
            g_wa.name[g_wa.nprogs] = p;
            g_wa.path[g_wa.nprogs] = tab + 1;
            g_wa.nprogs++;
        }
        p = eol + 1;
    }
}

/* Starts a Windows program (and the display its window goes to). */
static void wa_start(const char *path)
{
    if (!path || !path[0]) return;
    int r = windows_app_window_start(path, strrchr(path, '/') ? strrchr(path, '/') + 1 : path);
    if (r == -2) snprintf(g_wa.note, sizeof(g_wa.note), "All app display slots are in use; close an app window and try again.");
    else if (r != 0) snprintf(g_wa.note, sizeof(g_wa.note), "That program could not be started.");
    else {
        const char *slash = strrchr(path, '/');
        snprintf(g_wa.note, sizeof(g_wa.note), "Opening %s in its own Kryzen window", slash ? slash + 1 : path);
    }
    desktop_invalidate();
}

/* The button's action for the state the layer is in. */
static const char *wa_action(int st)
{
    if (st == WIN_NONE) return "Install the Windows layer";
    if (st == WIN_FAILED) return "Try the install again";
    if (st == WIN_INSTALLING) return NULL;
    return g_wa.pending[0] ? "Open the waiting program" : NULL;
}

static void wa_do(void)
{
    char msg[200];
    int st = windows_state(msg, sizeof(msg));
    if (st == WIN_NONE || st == WIN_FAILED) {
        windows_install();
        snprintf(g_wa.note, sizeof(g_wa.note), "Installing Wine and building drive C:. Progress shows here and in the Terminal.");
    } else if (g_wa.pending[0]) {
        char p[512];
        snprintf(p, sizeof(p), "%s", g_wa.pending);
        g_wa.pending[0] = 0;
        wa_start(p);
    }
    desktop_invalidate();
}

void winapps_draw_callback(wm_window_t *win, uint32_t *framebuffer)
{
    (void)framebuffer;
    wa_bind_window(win);
    int x, y, w, h;
    wm_get_client(win, &x, &y, &w, &h);
    char msg[200];
    int st = windows_state(msg, sizeof(msg));
    if (st != WIN_NONE && st != WIN_INSTALLING) wa_refresh(g_wa.last_state == WIN_INSTALLING);
    /* the install takes a long time: open what was waiting as soon as it ends */
    if (st == WIN_READY && g_wa.last_state == WIN_INSTALLING && g_wa.pending[0]) {
        char p[512];
        snprintf(p, sizeof(p), "%s", g_wa.pending);
        g_wa.pending[0] = 0;
        wa_start(p);
    }
    g_wa.last_state = st;

    icon_draw(ICON_PROGRAM, x + 18, y + 16, 44);
    fb_draw_text_bold(x + 76, y + 16, "Windows programs", T(TEXT));
    fb_draw_text(x + 76, y + 38, "Windows software (.exe, .msi) run through Wine on the Linux layer", T(TEXT_DIM));

    const char *head = st == WIN_INSTALLING ? "Installing the Windows layer" :
                       st == WIN_RUNNING    ? "A Windows program is running" :
                       st == WIN_READY      ? "Ready" :
                       st == WIN_FAILED     ? "The install stopped" : "Not installed yet";
    uint32_t col = st == WIN_FAILED ? T(DANGER) : (st == WIN_READY || st == WIN_RUNNING) ? T(OK) : T(TEXT);
    ui_card(x + 16, y + 74, w - 32, 62);
    fb_draw_text_bold(x + 30, y + 84, head, col);
    const char *detail = g_wa.note[0] && st != WIN_INSTALLING ? g_wa.note : msg[0] ? msg :
        st == WIN_NONE ? "About 500 MB from Debian. Afterwards a Windows program opens like any other file."
                       : "Open a .exe or .msi from Files, or pick a program below.";
    if (st == WIN_FAILED && !strncmp(detail, "ERROR: ", 7)) detail += 7;
    ui_text_fit(x + 30, y + 106, w - 60, detail, T(TEXT_DIM));

    const char *act = wa_action(st);
    if (act) ui_button(x + 16, y + WA_BTN_Y, WA_BTN_W, 34, act, T(ACCENT), T(ACCENT_TEXT));
    if (g_wa.pending[0]) {
        char p[400];
        snprintf(p, sizeof(p), "Waiting to open: %s", g_wa.pending);
        ui_text_fit(x + (act ? 16 + WA_BTN_W + 14 : 16), y + WA_BTN_Y + 9, w - (act ? WA_BTN_W + 60 : 32), p, T(TEXT_DIM));
    }

    if (st == WIN_NONE || st == WIN_INSTALLING) {
        ui_text_fit(x + 16, y + WA_LIST_Y, w - 32,
                    st == WIN_INSTALLING ? "This takes a while: Wine is a large download, and drive C: is built after it."
                                         : "64-bit Windows programs are supported. 32-bit ones need packages this system does not install.",
                    T(TEXT_DIM));
        return;
    }

    fb_draw_text_bold(x + 16, y + WA_LIST_Y - 24, g_wa.nprogs ? "Installed in drive C:" : "Nothing installed in drive C: yet", T(TEXT));
    if (!g_wa.nprogs) {
        ui_text_fit(x + 16, y + WA_LIST_Y, w - 32,
                    "Open a Windows installer (.exe or .msi) from Files and it installs here, like on Windows.", T(TEXT_DIM));
        return;
    }
    int rows = (h - (WA_LIST_Y + 8)) / WA_ROW_H;
    if (rows < 1) rows = 1;
    if (g_wa.scroll > g_wa.nprogs - rows) g_wa.scroll = g_wa.nprogs - rows;
    if (g_wa.scroll < 0) g_wa.scroll = 0;
    for (int i = 0; i < rows && g_wa.scroll + i < g_wa.nprogs; i++) {
        int idx = g_wa.scroll + i, ry = y + WA_LIST_Y + i * WA_ROW_H;
        ui_card(x + 16, ry, w - 32, WA_ROW_H - 4);
        icon_draw(ICON_PROGRAM, x + 24, ry + 3, 18);
        ui_text_fit(x + 50, ry + 6, w - 160, g_wa.name[idx], T(TEXT));
        fb_draw_text(x + w - 90, ry + 6, "Open", T(ACCENT));
    }
    if (g_wa.nprogs > rows) {
        char more[80];
        snprintf(more, sizeof(more), "%d more below — scroll with the wheel", g_wa.nprogs - rows - g_wa.scroll);
        if (g_wa.nprogs - rows - g_wa.scroll > 0) ui_text_fit(x + 16, y + h - 18, w - 32, more, T(TEXT_DIM));
    }
}

void winapps_event_callback(wm_window_t *win, wm_input_event_t *ev)
{
    wa_bind_window(win);
    int x, y, w, h;
    wm_get_client(win, &x, &y, &w, &h);
    (void)x; (void)y;
    if (ev->type == IE_KEY_DOWN && ev->data.keyboard.key == WM_KEY_ENTER) { wa_do(); return; }
    if (ev->type == IE_MOUSE_WHEEL) { g_wa.scroll -= ev->data.mouse.button; desktop_invalidate(); return; }
    if (ev->type != IE_MOUSE_DOWN || ev->data.mouse.button != 1) return;
    char msg[200];
    if (ui_hit(ev->data.mouse.x, ev->data.mouse.y, 16, WA_BTN_Y, WA_BTN_W, 34) && wa_action(windows_state(msg, sizeof(msg)))) {
        wa_do();
        return;
    }
    int rows = (h - (WA_LIST_Y + 8)) / WA_ROW_H;
    for (int i = 0; i < rows && g_wa.scroll + i < g_wa.nprogs; i++)
        if (ui_hit(ev->data.mouse.x, ev->data.mouse.y, 16, WA_LIST_Y + i * WA_ROW_H, w - 32, WA_ROW_H - 4)) {
            wa_start(g_wa.path[g_wa.scroll + i]);
            return;
        }
}

wm_window_t *winapps_app_open(int x, int y, int w, int h)
{
    winapps_state_t *state = wa_state_alloc();
    if (!state) return NULL;
    memset(state, 0, sizeof(*state));
    wa_current = state;
    wm_window_t *win = wm_create_window("Windows programs", x, y, w, h, WS_DEFAULT,
                                        winapps_draw_callback, winapps_event_callback);
    if (!win) return NULL;
    win->icon = ICON_PROGRAM;
    win->min_w = 520;
    win->min_h = 300;
    state->window = win;
    win->user_data = state;
    state->last_state = -1;
    wa_refresh(1);
    return win;
}

/* Opening a Windows program from Files, the Terminal or the AI: it runs if the
 * layer is there, and waits for it if it is still being installed. */
void winapps_open_file(const char *path)
{
    int app = desktop_app_find("Windows programs");
    desktop_app_launch_new(app);
    wa_bind_window(desktop_app_active_window(app));
    if (!path || !path[0]) return;
    int bits = windows_program_bits(path);
    if (bits == 0) {
        snprintf(g_wa.note, sizeof(g_wa.note),
                 "This is a 32-bit Windows program. The Windows layer here is 64-bit, so it cannot run it.");
        desktop_invalidate();
        return;
    }
    if (windows_installed()) wa_start(path);
    else {
        snprintf(g_wa.pending, sizeof(g_wa.pending), "%s", path);
        snprintf(g_wa.note, sizeof(g_wa.note), "The Windows layer is not installed yet: install it and this opens straight after.");
        desktop_invalidate();
    }
}
