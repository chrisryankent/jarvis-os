/*
 * Kryzen OS — Tor Browser application.
 * The signed Tor Browser payload ships in the OS image and is installed with
 * its Linux runtime. Opening this app launches it directly; the app never
 * asks the user to download a separate browser.
 */
#include "../kernel/kernel.h"
#include "../wm/wm.h"
#include "../desktop/ui.h"
#include <string.h>
#include <stdio.h>

void linux_display_open(void);

static struct {
    wm_window_t *window;
    char pending_url[1024];
    int last_state;
    int launch_when_ready;
} g_torb;

#define TB_BTN_Y 150
#define TB_BTN_W 170

static void tb_start(const char *url)
{
    linux_display_open();
    torbrowser_open(url && url[0] ? url : NULL);
}

static void tb_do(void)
{
    char msg[200];
    int st = torbrowser_state(msg, sizeof(msg));
    if (st == TB_INSTALLED) {
        tb_start(g_torb.pending_url);
        g_torb.pending_url[0] = 0;
        g_torb.launch_when_ready = 0;
    }
    desktop_invalidate();
}

void torbrowser_draw_callback(wm_window_t *win, uint32_t *framebuffer)
{
    (void)framebuffer;
    int x, y, w, h;
    wm_get_client(win, &x, &y, &w, &h);
    char msg[240];
    int st = torbrowser_state(msg, sizeof(msg));
    if (st == TB_INSTALLED && g_torb.launch_when_ready) {
        tb_start(g_torb.pending_url);
        g_torb.pending_url[0] = 0;
        g_torb.launch_when_ready = 0;
    }
    g_torb.last_state = st;

    icon_draw(ICON_BROWSER, x + 18, y + 16, 44);
    fb_draw_text_bold(x + 76, y + 16, "Tor Browser", T(TEXT));
    fb_draw_text(x + 76, y + 38, "Included with Kryzen OS", T(TEXT_DIM));

    const char *head = st == TB_INSTALLING ? "Preparing the browser included with this OS" :
                       st == TB_RUNNING    ? "Tor Browser is running" :
                       st == TB_INSTALLED  ? "Ready" : "Browser payload unavailable";
    uint32_t col = st == TB_FAILED ? T(DANGER) : st == TB_RUNNING || st == TB_INSTALLED ? T(OK) : T(TEXT);
    ui_card(x + 16, y + 74, w - 32, 62);
    fb_draw_text_bold(x + 30, y + 84, head, col);
    const char *detail = msg[0] ? msg :
        st == TB_INSTALLING ? "The bundled Linux runtime and browser are being installed. The browser will open when ready." :
        st == TB_INSTALLED ? "Open Tor Browser using the button below." : "This installation has no bundled Tor Browser.";
    ui_text_fit(x + 30, y + 106, w - 60, detail, T(TEXT_DIM));

    if (st == TB_INSTALLED || st == TB_RUNNING)
        ui_button(x + 16, y + TB_BTN_Y, TB_BTN_W, 34, "Open Tor Browser", T(ACCENT), T(ACCENT_TEXT));
    if (g_torb.pending_url[0]) {
        char p[300];
        snprintf(p, sizeof(p), "Then opens: %s", g_torb.pending_url);
        ui_text_fit(x + 16 + TB_BTN_W + 14, y + TB_BTN_Y + 9, w - TB_BTN_W - 60, p, T(TEXT_DIM));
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
    if (torbrowser_installed()) tb_start(g_torb.pending_url);
    else {
        g_torb.launch_when_ready = 1;
        if (layers_present()) layers_install();
    }
    return win;
}

void torbrowser_open_url(const char *url)
{
    desktop_app_launch(desktop_app_find("Tor Browser"));
    if (!url || !url[0]) return;
    if (torbrowser_installed()) tb_start(url);
    else {
        snprintf(g_torb.pending_url, sizeof(g_torb.pending_url), "%s", url);
        g_torb.launch_when_ready = 1;
        if (layers_present()) layers_install();
    }
}

void torbrowser_open_file(const char *path)
{
    char u[600];
    snprintf(u, sizeof(u), "file://%s", path);
    torbrowser_open_url(u);
}
