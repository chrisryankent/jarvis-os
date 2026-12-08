/*
 * =============================================================================
 * Kryzen OS — Tor Browser (apps/torbrowser.c)
 * Language: C17
 *
 * The browser of Kryzen OS is the real Tor Browser from torproject.org. This
 * window is only its installer and launcher: it downloads it (signature
 * checked, kernel/tor.c), starts it, and shows what it reports. Web pages
 * are shown by Tor Browser itself, never by Kryzen OS.
 * =============================================================================
 */

#include "../kernel/kernel.h"
#include "../wm/wm.h"
#include "../desktop/ui.h"
#include <string.h>
#include <stdio.h>

void linux_display_open(void);

static struct {
    wm_window_t *window;
    char pending_url[1024];             /* asked to open before it was installed */
    int  last_state;                    /* to notice the install finishing */
} g_torb;

#define TB_BTN_Y 150
#define TB_BTN_W 170

/* The button's action for the current state ("Install", "Open", or none). */
static const char *tb_action(int st)
{
    if (st == TB_NONE || st == TB_FAILED) return "Install Tor Browser";
    if (st == TB_INSTALLED) return "Open Tor Browser";
    return NULL;
}

/* Opens Tor Browser on the Linux display. */
static void tb_start(const char *url)
{
    linux_display_open();                   /* its window shows there */
    torbrowser_open(url && url[0] ? url : NULL);
}

static void tb_do(void)
{
    char msg[200];
    int st = torbrowser_state(msg, sizeof(msg));
    if (st == TB_NONE || st == TB_FAILED) torbrowser_install();
    else if (st == TB_INSTALLED) {
        tb_start(g_torb.pending_url);
        g_torb.pending_url[0] = 0;
    }
    desktop_invalidate();
}

void torbrowser_draw_callback(wm_window_t *win, uint32_t *framebuffer)
{
    (void)framebuffer;
    int x, y, w, h;
    wm_get_client(win, &x, &y, &w, &h);
    char msg[200];
    int st = torbrowser_state(msg, sizeof(msg));
    /* the download took hours: start the browser as soon as it is installed */
    if (st == TB_INSTALLED && g_torb.last_state == TB_INSTALLING) { tb_start(g_torb.pending_url); g_torb.pending_url[0] = 0; }
    g_torb.last_state = st;

    icon_draw(ICON_BROWSER, x + 18, y + 16, 44);
    fb_draw_text_bold(x + 76, y + 16, "Tor Browser", T(TEXT));
    fb_draw_text(x + 76, y + 38, "from torproject.org, run through the Linux layer", T(TEXT_DIM));

    const char *head = st == TB_INSTALLING ? "Installing" :
                       st == TB_RUNNING    ? "Running" :
                       st == TB_INSTALLED  ? "Installed" :
                       st == TB_FAILED     ? "The install stopped" : "Not installed yet";
    uint32_t col = st == TB_FAILED ? T(DANGER) : st == TB_RUNNING || st == TB_INSTALLED ? T(OK) : T(TEXT);
    ui_card(x + 16, y + 74, w - 32, 62);
    fb_draw_text_bold(x + 30, y + 84, head, col);
    const char *detail = msg[0] ? msg :
        st == TB_NONE ? "About 150 MB, and it shows how far along it is. Its signature is checked against the Tor Project's key "
                        "before anything is installed; a download that stops carries on where it left off." : "";
    if (st == TB_FAILED && !strncmp(detail, "ERROR: ", 7)) detail += 7;
    ui_text_fit(x + 30, y + 106, w - 60, detail, T(TEXT_DIM));

    const char *act = tb_action(st);
    if (act) ui_button(x + 16, y + TB_BTN_Y, TB_BTN_W, 34, act, T(ACCENT), T(ACCENT_TEXT));
    if (g_torb.pending_url[0]) {
        char p[300];
        snprintf(p, sizeof(p), "Then opens: %s", g_torb.pending_url);
        ui_text_fit(x + 16 + TB_BTN_W + 14, y + TB_BTN_Y + 9, w - TB_BTN_W - 60, p, T(TEXT_DIM));
    }
    if (st == TB_INSTALLED || st == TB_RUNNING) {
        ui_text_fit(x + 16, y + TB_BTN_Y + 50, w - 32,
                    "Its window opens in Linux display (Debian's X server), which it waits for. If it stops, the message above says why.", T(TEXT_DIM));
    }
}

void torbrowser_event_callback(wm_window_t *win, wm_input_event_t *ev)
{
    (void)win;
    if (ev->type == IE_KEY_DOWN && ev->data.keyboard.key == WM_KEY_ENTER) { tb_do(); return; }
    if (ev->type == IE_MOUSE_DOWN && ev->data.mouse.button == 1 &&
        ui_hit(ev->data.mouse.x, ev->data.mouse.y, 16, TB_BTN_Y, TB_BTN_W, 34))
        tb_do();
}

wm_window_t *torbrowser_app_open(int x, int y, int w, int h)
{
    wm_window_t *win = wm_create_window("Tor Browser", x, y, w, h, WS_DEFAULT,
                                        torbrowser_draw_callback, torbrowser_event_callback);
    if (!win) return NULL;
    win->icon = ICON_BROWSER;
    win->min_w = 460;
    win->min_h = 240;
    g_torb.window = win;
    g_torb.last_state = -1;
    if (torbrowser_installed()) tb_start(NULL);              /* opening the app starts the browser */
    return win;
}

/* An address (or a local file) to show in Tor Browser: started with it, or
 * opened once it is installed. */
void torbrowser_open_url(const char *url)
{
    desktop_app_launch(desktop_app_find("Tor Browser"));
    if (!url || !url[0]) return;
    if (torbrowser_installed()) tb_start(url);
    else snprintf(g_torb.pending_url, sizeof(g_torb.pending_url), "%s", url);
}

void torbrowser_open_file(const char *path)
{
    char u[600];
    snprintf(u, sizeof(u), "file://%s", path);
    torbrowser_open_url(u);
}
