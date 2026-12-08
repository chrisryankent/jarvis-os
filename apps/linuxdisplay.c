/*
 * =============================================================================
 * Kryzen OS — Linux display (apps/linuxdisplay.c)
 * Language: C17
 *
 * Linux programs with windows (Tor Browser, GTK and Qt apps, xterm ...) draw
 * on an X server. Kryzen OS does not imitate one: it runs Debian's own,
 * TigerVNC's Xtigervnc (apt install tigervnc-standalone-server), as display
 * :1 inside the Linux layer. That server keeps the screen in memory and
 * offers it over the RFB (VNC) protocol on 127.0.0.1:5901; this window is
 * the viewer: it shows the screen and sends the keyboard and mouse back.
 * Programs reach the server through DISPLAY=:1 (X11 over TCP 127.0.0.1:6001).
 *
 * The RFB client (RFC 6143) runs in its own kernel process: version 3.8,
 * security "None" (the server listens on this PC only), 32-bit pixels in the
 * framebuffer's own layout, Raw and CopyRect encodings.
 * =============================================================================
 */

#include "../kernel/kernel.h"
#include "../wm/wm.h"
#include "../desktop/ui.h"
#include <string.h>
#include <stdio.h>

#define LXD_DISPLAY  1
#define LXD_RFB_PORT (5900 + LXD_DISPLAY)
#define LXD_XSERVER  "/kryzen/linux/usr/bin/Xtigervnc"
/* In /tmp, not /var/log: the X server runs as the owner, who may not
 * write there. When the redirect failed the shell quit before it got
 * to the server, and the window waited for ever with nothing to show. */
#define LXD_LOG      "/kryzen/linux/tmp/kryzen-xserver.log"

static struct {
    wm_window_t *window;
    uint32_t *fb;                   /* the X screen, w * h pixels (0x00RRGGBB) */
    int fw, fh;
    volatile int sock;              /* -1: not connected */
    volatile int connected;
    char status[200];
    uint32_t xserver_pid, worker_pid;
    int buttons;                    /* RFB button mask */
    int want_w, want_h;             /* screen size the server is started with */
} lxd = { .sock = -1 };

/* ---- RFB transport ---------------------------------------------------------- */
static int lxd_read(void *buf, size_t n)
{
    uint8_t *p = (uint8_t *)buf;
    while (n) {
        int k = tcp_recv(lxd.sock, p, n, 60000);
        if (k == 0) return -1;              /* the server closed */
        if (k < 0) continue;                /* nothing for a minute: still fine */
        p += k;
        n -= (size_t)k;
    }
    return 0;
}

static int lxd_send(const void *buf, size_t n)
{
    int s = lxd.sock;
    return s >= 0 && lxd.connected ? tcp_send(s, buf, n) : -1;
}

static uint16_t be16(const uint8_t *p) { return (uint16_t)(p[0] << 8 | p[1]); }
static uint32_t be32(const uint8_t *p) { return (uint32_t)p[0] << 24 | (uint32_t)p[1] << 16 | (uint32_t)p[2] << 8 | p[3]; }
static void put16(uint8_t *p, uint32_t v) { p[0] = (uint8_t)(v >> 8); p[1] = (uint8_t)v; }
static void put32(uint8_t *p, uint32_t v) { p[0] = (uint8_t)(v >> 24); p[1] = (uint8_t)(v >> 16); p[2] = (uint8_t)(v >> 8); p[3] = (uint8_t)v; }

static void lxd_request(int incremental)
{
    uint8_t m[10] = { 3, (uint8_t)incremental };
    put16(m + 6, (uint32_t)lxd.fw);
    put16(m + 8, (uint32_t)lxd.fh);
    lxd_send(m, sizeof(m));
}

/* ---- the X server ------------------------------------------------------------ */
int linux_display_installed(void) { return vfs_exists(LXD_XSERVER); }

static int lxd_start_server(void)
{
    if (lxd.xserver_pid && proc_exists(lxd.xserver_pid)) return 0;
    if (linux_listening(LXD_RFB_PORT)) return 0;            /* started from the Terminal */
    if (!vfs_exists(LXD_XSERVER)) return -1;
    char sh[256];
    if (!linux_find_command("sh", sh, sizeof(sh))) return -1;
    static char geo[48];
    snprintf(geo, sizeof(geo), "KRYZEN_GEOMETRY=%dx%d", lxd.want_w, lxd.want_h);
    /* no password: it listens on 127.0.0.1 only, which only this PC reaches */
    /* A line of our own goes in first, so the window can tell "the server
     * said nothing" apart from "the log never reached us". The stale lock of
     * a server that died earlier is cleared: left behind, it makes every
     * later start fail with the display already in use. */
    char *argv[] = { "sh", "-c",
        "echo 'starting the X server' > /tmp/kryzen-xserver.log 2>&1 || exit 97; "
        "rm -f /tmp/.X1-lock /tmp/.X11-unix/X1; mkdir -p /tmp/.X11-unix; "
        "exec Xtigervnc :1 -geometry \"$KRYZEN_GEOMETRY\" -depth 24 -SecurityTypes None -localhost "
        "-rfbport 5901 -listen tcp -ac -AlwaysShared >> /tmp/kryzen-xserver.log 2>&1", NULL };
    const char *const env[] = { "HOME=/home/owner", "USER=owner", "LOGNAME=owner", "PATH=/usr/local/bin:/usr/bin:/bin", geo };
    vfs_mkdir("/kryzen/linux/tmp");
    vfs_delete(LXD_LOG);
    lxd.xserver_pid = linux_exec_as(LINUX_OWNER_UID, LINUX_OWNER_UID, sh, 3, argv, "/kryzen/linux", env, 5);
    return lxd.xserver_pid ? 0 : -1;
}

/* The X server's last words, for the window when it is not reachable. */
static void lxd_server_said(char *out, size_t n)
{
    static char buf[4096];
    out[0] = 0;
    int len = vfs_read_file(LXD_LOG, buf, sizeof(buf));
    if (len <= 0) return;
    while (len > 0 && (buf[len - 1] == '\n' || buf[len - 1] == ' ')) buf[--len] = 0;
    char *l = strrchr(buf, '\n');
    snprintf(out, n, "%s", l ? l + 1 : buf);
}

/* ---- the viewer process ------------------------------------------------------ */
static void lxd_fail(const char *why)
{
    snprintf(lxd.status, sizeof(lxd.status), "%s", why);
    lxd.connected = 0;
    if (lxd.sock >= 0) { tcp_close(lxd.sock); lxd.sock = -1; }
    desktop_invalidate();
}

static int lxd_session(void)
{
    uint8_t b[64];
    /* version */
    if (lxd_read(b, 12) || memcmp(b, "RFB 003.", 8)) { lxd_fail("the X server did not answer as a VNC server"); return -1; }
    if (tcp_send(lxd.sock, "RFB 003.008\n", 12)) return -1;
    /* security: None */
    if (lxd_read(b, 1)) return -1;
    int ntypes = b[0], none = 0;
    if (!ntypes) { lxd_fail("the X server refused the connection"); return -1; }
    if (lxd_read(b, (size_t)ntypes)) return -1;
    for (int i = 0; i < ntypes; i++) if (b[i] == 1) none = 1;
    if (!none) { lxd_fail("the X server wants a password (start it with -SecurityTypes None)"); return -1; }
    b[0] = 1;
    if (tcp_send(lxd.sock, b, 1) || lxd_read(b, 4) || be32(b)) { lxd_fail("the X server refused the connection"); return -1; }
    /* ClientInit (shared), ServerInit */
    b[0] = 1;
    if (tcp_send(lxd.sock, b, 1) || lxd_read(b, 24)) return -1;
    int w = be16(b), h = be16(b + 2);
    uint32_t nlen = be32(b + 20);
    while (nlen) { uint8_t skip[64]; uint32_t k = nlen < 64 ? nlen : 64; if (lxd_read(skip, k)) return -1; nlen -= k; }
    if (w <= 0 || h <= 0 || w > 8192 || h > 8192) { lxd_fail("the X server reported an impossible screen size"); return -1; }
    if (lxd.fb && (lxd.fw != w || lxd.fh != h)) { kfree_large(lxd.fb, (size_t)lxd.fw * lxd.fh * 4); lxd.fb = NULL; }
    if (!lxd.fb) lxd.fb = (uint32_t *)kmalloc_large((size_t)w * h * 4);
    if (!lxd.fb) { lxd_fail("out of memory for the Linux screen"); return -1; }
    memset(lxd.fb, 0, (size_t)w * h * 4);
    lxd.fw = w; lxd.fh = h;
    lxd.connected = 1;
    /* our pixel format: 32 bits, the framebuffer's 0x00RRGGBB, little-endian */
    uint8_t pf[20] = { 0, 0, 0, 0, 32, 24, 0, 1, 0, 255, 0, 255, 0, 255, 16, 8, 0 };
    if (lxd_send(pf, sizeof(pf))) return -1;
    uint8_t enc[12] = { 2, 0, 0, 2 };
    put32(enc + 4, 1);                                   /* CopyRect */
    put32(enc + 8, 0);                                   /* Raw */
    if (lxd_send(enc, sizeof(enc))) return -1;
    snprintf(lxd.status, sizeof(lxd.status), "Connected: Linux display :1, %dx%d", w, h);
    lxd_request(0);
    desktop_invalidate();
    for (;;) {
        if (lxd_read(b, 1)) return -1;
        if (b[0] == 0) {                                 /* FramebufferUpdate */
            if (lxd_read(b, 3)) return -1;
            int nr = be16(b + 1);
            for (int r = 0; r < nr; r++) {
                if (lxd_read(b, 12)) return -1;
                int x = be16(b), y = be16(b + 2), rw = be16(b + 4), rh = be16(b + 6);
                int32_t e = (int32_t)be32(b + 8);
                if (x + rw > lxd.fw || y + rh > lxd.fh) { lxd_fail("the X server sent a picture outside its screen"); return -1; }
                if (e == 0) {                            /* Raw */
                    for (int row = 0; row < rh; row++)
                        if (lxd_read(lxd.fb + (size_t)(y + row) * lxd.fw + x, (size_t)rw * 4)) return -1;
                } else if (e == 1) {                     /* CopyRect: a row at a time, in a safe order */
                    if (lxd_read(b, 4)) return -1;
                    int sx = be16(b), sy = be16(b + 2);
                    if (sx + rw > lxd.fw || sy + rh > lxd.fh) { lxd_fail("bad CopyRect from the X server"); return -1; }
                    if (sy > y || (sy == y && sx >= x))
                        for (int row = 0; row < rh; row++)
                            memmove(lxd.fb + (size_t)(y + row) * lxd.fw + x, lxd.fb + (size_t)(sy + row) * lxd.fw + sx, (size_t)rw * 4);
                    else
                        for (int row = rh - 1; row >= 0; row--)
                            memmove(lxd.fb + (size_t)(y + row) * lxd.fw + x, lxd.fb + (size_t)(sy + row) * lxd.fw + sx, (size_t)rw * 4);
                } else { lxd_fail("the X server used an encoding this viewer does not know"); return -1; }
            }
            desktop_invalidate();
            lxd_request(1);
        } else if (b[0] == 1) {                          /* SetColourMapEntries: true colour, ignored */
            if (lxd_read(b, 5)) return -1;
            uint32_t n = (uint32_t)be16(b + 3) * 6;
            while (n) { uint32_t k = n < 64 ? n : 64; if (lxd_read(b, k)) return -1; n -= k; }
        } else if (b[0] == 2) {                          /* Bell */
        } else if (b[0] == 3) {                          /* ServerCutText */
            if (lxd_read(b, 7)) return -1;
            uint32_t n = be32(b + 3);
            while (n) { uint32_t k = n < 64 ? n : 64; if (lxd_read(b, k)) return -1; n -= k; }
        } else { lxd_fail("unknown message from the X server"); return -1; }
    }
}

static void lxd_worker(void)
{
    for (;;) {                                           /* keeps the connection while the window is closed */
        if (lxd.sock < 0) {
            lxd_start_server();
            int s = tcp_connect(0x7F000001, LXD_RFB_PORT);
            if (s < 0) {
                char said[160];
                lxd_server_said(said, sizeof(said));
                if (lxd.xserver_pid && !proc_exists(lxd.xserver_pid))
                    snprintf(lxd.status, sizeof(lxd.status), "The X server stopped: %s", said[0] ? said : "no message");
                else snprintf(lxd.status, sizeof(lxd.status), "Starting the X server%s%s", said[0] ? ": " : "", said);
                desktop_invalidate();
                kthread_sleep(100);
                continue;
            }
            lxd.sock = s;
            lxd_session();                               /* returns when the connection ends */
            if (lxd.sock >= 0) { tcp_close(lxd.sock); lxd.sock = -1; }
            lxd.connected = 0;
            kthread_sleep(100);
        }
    }
}

/* ---- window ------------------------------------------------------------------ */
void linuxdisplay_draw(wm_window_t *win, uint32_t *framebuffer)
{
    (void)framebuffer;
    int x, y, w, h;
    wm_get_client(win, &x, &y, &w, &h);
    if (!vfs_exists(LXD_XSERVER)) {
        fb_fill_rect(x, y, w, h, T(SURFACE));
        fb_draw_text_bold(x + 20, y + 20, "Linux display", T(TEXT));
        ui_text_fit(x + 20, y + 46, w - 40, "Windows of Linux programs (Tor Browser, GTK and Qt apps) appear here.", T(TEXT_DIM));
        ui_text_fit(x + 20, y + 70, w - 40, "It needs Debian's X server: press Enter to install it (apt install tigervnc-standalone-server).", T(TEXT_DIM));
        return;
    }
    if (!lxd.connected || !lxd.fb) {
        fb_fill_rect(x, y, w, h, 0x00101018);
        ui_text_fit(x + 20, y + 20, w - 40, lxd.status[0] ? lxd.status : "Starting the X server", T(TEXT_DIM));
        return;
    }
    fb_clip_t c = fb_get_clip();
    uint32_t *dst = fb_get_base();
    int sw = (int)fb_get_width();
    int cw = w < lxd.fw ? w : lxd.fw, ch = h < lxd.fh ? h : lxd.fh;
    for (int row = 0; row < ch; row++) {
        int yy = y + row;
        if (yy < c.y0 || yy >= c.y1) continue;
        int x0 = x < c.x0 ? c.x0 - x : 0, x1 = x + cw > c.x1 ? c.x1 - x : cw;
        if (x1 > x0) memcpy(dst + (size_t)yy * sw + x + x0, lxd.fb + (size_t)row * lxd.fw + x0, (size_t)(x1 - x0) * 4);
    }
    if (w > cw) fb_fill_rect(x + cw, y, w - cw, h, 0x00101018);
    if (h > ch) fb_fill_rect(x, y + ch, cw, h - ch, 0x00101018);
}

static void lxd_key(uint32_t keysym, int down)
{
    uint8_t m[8] = { 4, (uint8_t)down };
    put32(m + 4, keysym);
    lxd_send(m, sizeof(m));
}

static void lxd_tap(uint32_t keysym) { lxd_key(keysym, 1); lxd_key(keysym, 0); }

static uint32_t lxd_keysym(uint32_t k)
{
    switch (k) {
    case WM_KEY_BACKSPACE: return 0xff08;
    case WM_KEY_TAB:       return 0xff09;
    case WM_KEY_ENTER:     return 0xff0d;
    case WM_KEY_ESC:       return 0xff1b;
    case WM_KEY_DELETE:    return 0xffff;
    case WM_KEY_HOME:      return 0xff50;
    case WM_KEY_LEFT:      return 0xff51;
    case WM_KEY_UP:        return 0xff52;
    case WM_KEY_RIGHT:     return 0xff53;
    case WM_KEY_DOWN:      return 0xff54;
    case WM_KEY_PGUP:      return 0xff55;
    case WM_KEY_PGDN:      return 0xff56;
    case WM_KEY_END:       return 0xff57;
    case WM_KEY_INSERT:    return 0xff63;
    }
    if (k >= WM_KEY_F1 && k < WM_KEY_F1 + 12) return 0xffbe + (k - WM_KEY_F1);
    return 0;
}

static void lxd_pointer(int x, int y)
{
    uint8_t m[6] = { 5, (uint8_t)lxd.buttons };
    put16(m + 2, (uint32_t)(x < 0 ? 0 : x));
    put16(m + 4, (uint32_t)(y < 0 ? 0 : y));
    lxd_send(m, sizeof(m));
}

void linuxdisplay_event(wm_window_t *win, wm_input_event_t *ev)
{
    (void)win;
    if (!vfs_exists(LXD_XSERVER)) {
        if (ev->type == IE_KEY_DOWN && ev->data.keyboard.key == WM_KEY_ENTER) {
            char *apt[] = { "apt", "install", "-y", "tigervnc-standalone-server", NULL };
            uint32_t pid = dpkg_start(4, apt, "/kryzen/data");
            snprintf(lxd.status, sizeof(lxd.status), pid ? "Installing the X server: progress in the Terminal" : "apt is busy; try again when it finishes");
        }
        return;
    }
    if (!lxd.connected) return;
    switch (ev->type) {
    case IE_TEXT_INPUT: {
        unsigned char c = (unsigned char)ev->data.text.ch;
        if (c >= 32 && c < 127) lxd_tap(c);
        break;
    }
    case IE_KEY_DOWN: {
        uint32_t k = ev->data.keyboard.key;
        int mods = ev->data.keyboard.mods;
        uint32_t ks = lxd_keysym(k);
        if (!ks && (mods & (KMOD_CTRL | KMOD_ALT)) && k >= 32 && k < 127) ks = k >= 'A' && k <= 'Z' ? k + 32 : k;   /* Ctrl+C ... */
        if (!ks) break;
        if (mods & KMOD_CTRL) lxd_key(0xffe3, 1);
        if (mods & KMOD_ALT) lxd_key(0xffe9, 1);
        if (mods & KMOD_SHIFT) lxd_key(0xffe1, 1);
        lxd_tap(ks);
        if (mods & KMOD_SHIFT) lxd_key(0xffe1, 0);
        if (mods & KMOD_ALT) lxd_key(0xffe9, 0);
        if (mods & KMOD_CTRL) lxd_key(0xffe3, 0);
        break;
    }
    case IE_MOUSE_MOVE: lxd_pointer(ev->data.mouse.x, ev->data.mouse.y); break;
    case IE_MOUSE_DOWN:
    case IE_MOUSE_UP: {
        int bit = ev->data.mouse.button == 1 ? 1 : ev->data.mouse.button == 3 ? 2 : ev->data.mouse.button == 2 ? 4 : 0;
        if (ev->type == IE_MOUSE_DOWN) lxd.buttons |= bit; else lxd.buttons &= ~bit;
        lxd_pointer(ev->data.mouse.x, ev->data.mouse.y);
        break;
    }
    case IE_MOUSE_WHEEL: {                               /* buttons 4 / 5, pressed and released */
        int bit = ev->data.mouse.button > 0 ? 8 : 16;
        for (int n = ev->data.mouse.button > 0 ? ev->data.mouse.button : -ev->data.mouse.button; n > 0; n--) {
            lxd.buttons |= bit;  lxd_pointer(ev->data.mouse.x, ev->data.mouse.y);
            lxd.buttons &= ~bit; lxd_pointer(ev->data.mouse.x, ev->data.mouse.y);
        }
        break;
    }
    default: break;
    }
}

wm_window_t *linuxdisplay_app_open(int x, int y, int w, int h)
{
    wm_window_t *win = wm_create_window("Linux display", x, y, w, h, WS_DEFAULT, linuxdisplay_draw, linuxdisplay_event);
    if (!win) return NULL;
    win->icon = ICON_TERMINAL;
    win->min_w = 640;
    win->min_h = 400;
    lxd.window = win;
    int cx, cy, cw, ch;
    wm_get_client(win, &cx, &cy, &cw, &ch);
    lxd.want_w = cw & ~7;
    lxd.want_h = ch & ~1;
    if (!lxd.worker_pid || !proc_exists(lxd.worker_pid))
        lxd.worker_pid = proc_spawn("linux-display", lxd_worker, PRIO_USER, 0);
    return win;
}

/* DISPLAY for programs started from Kryzen OS (Tor Browser). */
const char *linux_display_env(void) { return "DISPLAY=127.0.0.1:1"; }

/* Opens the Linux display window (and with it the X server). */
void linux_display_open(void) { desktop_app_launch(desktop_app_find("Linux display")); }
