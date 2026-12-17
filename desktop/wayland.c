/*
 * Kryzen's Wayland compositor.
 *
 * This runs as part of the OS desktop, not as a Linux display process. Linux
 * toolkits and Wine's Wayland driver connect to the compositor through the
 * kernel's AF_UNIX bridge. wl_shm buffers are copied from the client's shared
 * memory into Kryzen-owned window surfaces; Kryzen owns decoration, stacking,
 * focus, input dispatch, and the taskbar entry for every xdg_toplevel.
 */
#include "../kernel/kernel.h"
#include "../wm/wm.h"
#include "ui.h"
#include <string.h>
#include <stdio.h>

static const char wl_us_keymap[] =
#include "keymap_us.inc"
;

#define WL_CLIENTS       32
#define WL_OBJECTS       192
#define WL_SURFACES      16
#define WL_POOLS         16
#define WL_BUFFERS       64
#define WL_TX_COUNT      96
#define WL_TX_BYTES      160
#define WL_RX_BYTES      65536
#define WL_MAX_DIM       4096
#define WL_MAX_BYTES     (32u * 1024u * 1024u)
#define WL_LISTENER_PATH "/tmp/wayland-0"
#define WL_GROUPS        64

enum { WO_NONE, WO_REGISTRY, WO_COMPOSITOR, WO_SHM, WO_POOL, WO_SURFACE,
       WO_BUFFER, WO_WM_BASE, WO_XDG_SURFACE, WO_TOPLEVEL, WO_SEAT,
       WO_POINTER, WO_KEYBOARD, WO_OUTPUT, WO_CALLBACK, WO_POSITIONER,
       WO_POPUP, WO_REGION };
typedef struct wl_client wl_client_t;
typedef struct wl_surface wl_surface_t;
typedef struct wl_pool wl_pool_t;
typedef struct wl_buffer wl_buffer_t;
typedef struct {
    int used, pending, listener;
    uint32_t id;
    char name[64], app_id[96];
} wl_group_t;

typedef struct { uint32_t id; uint8_t type; void *ptr; } wl_object_t;
typedef struct { uint16_t len, nfds; uint8_t data[WL_TX_BYTES]; int fds[2]; } wl_tx_t;

struct wl_pool { int used, dead, kfd, refs; uint32_t id, size; wl_client_t *client; };
struct wl_buffer {
    int used, dead;
    uint32_t id, offset, width, height, stride, format;
    wl_pool_t *pool;
    wl_client_t *client;
};
struct wl_surface {
    int used, role, configured, alive, popup, sent_w, sent_h;
    uint32_t id, xdg_id, role_id, pending_buffer, serial;
    uint32_t width, height, pitch, app_group;
    char title[128], app_id[96];
    uint32_t *pixels;
    size_t bytes;
    wm_window_t *window;
    wl_client_t *client;
};
struct wl_client {
    int used, closing, conn, hgot, bgot, body_len, nfds;
    uint32_t launch_group;
    uint8_t header[8];
    uint8_t *body;
    int rx_fds[8];
    wl_object_t objects[WL_OBJECTS];
    wl_surface_t surfaces[WL_SURFACES];
    wl_pool_t pools[WL_POOLS];
    wl_buffer_t buffers[WL_BUFFERS];
    wl_tx_t tx[WL_TX_COUNT];
    volatile uint32_t tx_head, tx_count;
    uint32_t serial, last_pointer_surface, last_keyboard_surface;
    uint32_t keys_down[8], modifiers;
    uint32_t last_pointer_time;
};

static wl_client_t wl_clients[WL_CLIENTS];
static wl_group_t wl_groups[WL_GROUPS];
static int wl_listener = -1, wl_keymap_kfd = -1;
static uint32_t wl_serial = 1, wl_next_group = 1, wl_server_pid;
static int wl_started;
static int wl_session_bus_started;
static wl_surface_t *wl_keyboard_focus_surface;
static const uint32_t WL_GLOBAL_COMPOSITOR = 1, WL_GLOBAL_SHM = 2,
                      WL_GLOBAL_SEAT = 3, WL_GLOBAL_OUTPUT = 4,
                      WL_GLOBAL_XDG = 5;

static uint32_t wl_u32(const uint8_t *p)
{ uint32_t v; memcpy(&v, p, sizeof(v)); return v; }
static void wl_w32(uint8_t *p, uint32_t v) { memcpy(p, &v, sizeof(v)); }
static uint32_t wl_next_serial(void) { if (++wl_serial == 0) ++wl_serial; return wl_serial; }

static wl_object_t *wl_obj(wl_client_t *c, uint32_t id)
{
    for (int i = 0; i < WL_OBJECTS; i++) if (c->objects[i].type && c->objects[i].id == id) return &c->objects[i];
    return NULL;
}
static int wl_add_obj(wl_client_t *c, uint32_t id, int type, void *ptr)
{
    if (!id || wl_obj(c, id)) return -1;
    for (int i = 0; i < WL_OBJECTS; i++) if (!c->objects[i].type) {
        c->objects[i].id = id; c->objects[i].type = (uint8_t)type; c->objects[i].ptr = ptr; return 0;
    }
    return -1;
}
static void wl_drop_obj(wl_client_t *c, uint32_t id)
{
    wl_object_t *o = wl_obj(c, id);
    if (o) memset(o, 0, sizeof(*o));
}

/* All callbacks append small wire messages; the server thread drains them
 * without making the desktop's input path wait on a Linux client. */
static void wl_queue(wl_client_t *c, uint32_t id, uint16_t opcode,
                     const void *payload, size_t n, int fd)
{
    if (!c || !c->used || n + 8 > WL_TX_BYTES) return;
    uint64_t flags;
    __asm__ volatile("pushfq; pop %0; cli" : "=r"(flags) :: "memory");
    if (c->tx_count < WL_TX_COUNT) {
        uint32_t at = (c->tx_head + c->tx_count) % WL_TX_COUNT;
        wl_tx_t *t = &c->tx[at];
        memset(t, 0, sizeof(*t));
        wl_w32(t->data, id);
        uint32_t word = (uint32_t)((n + 8) << 16) | opcode;
        wl_w32(t->data + 4, word);
        if (n) memcpy(t->data + 8, payload, n);
        t->len = (uint16_t)(n + 8);
        if (fd >= 0) { t->nfds = 1; t->fds[0] = fd; }
        c->tx_count++;
    }
    if (flags & 0x200) __asm__ volatile("sti" ::: "memory");
}
static void wl_queue_u32(wl_client_t *c, uint32_t id, uint16_t op, uint32_t a)
{ uint8_t p[4]; wl_w32(p, a); wl_queue(c, id, op, p, sizeof(p), -1); }
static void wl_queue_two(wl_client_t *c, uint32_t id, uint16_t op, uint32_t a, uint32_t b)
{ uint8_t p[8]; wl_w32(p, a); wl_w32(p + 4, b); wl_queue(c, id, op, p, sizeof(p), -1); }

static void wl_flush(wl_client_t *c)
{
    while (c->used && c->tx_count) {
        wl_tx_t *t = &c->tx[c->tx_head];
        if (linux_kconn_room(c->conn) < t->len) return;
        int64_t n = linux_kconn_write(c->conn, t->data, t->len, t->fds, t->nfds);
        if (n < 0) return;
        uint64_t flags;
        __asm__ volatile("pushfq; pop %0; cli" : "=r"(flags) :: "memory");
        c->tx_head = (c->tx_head + 1) % WL_TX_COUNT;
        c->tx_count--;
        if (flags & 0x200) __asm__ volatile("sti" ::: "memory");
    }
}

static int wl_read_string(const uint8_t *p, size_t n, size_t *at, char *out, size_t cap)
{
    if (*at + 4 > n) return -1;
    uint32_t len = wl_u32(p + *at); *at += 4;
    if (!len || len > n - *at || len > cap) return -1;
    size_t chars = len;
    if (p[*at + len - 1] == 0) chars--;
    if (chars >= cap) chars = cap - 1;
    memcpy(out, p + *at, chars); out[chars] = 0;
    *at += len;
    return 0;
}

static void wl_global(wl_client_t *c, uint32_t reg, uint32_t name,
                      const char *iface, uint32_t version)
{
    uint8_t p[128]; size_t n = 0, l = strlen(iface) + 1;
    wl_w32(p + n, name); n += 4;
    wl_w32(p + n, (uint32_t)l); n += 4;
    size_t padded = (l + 3) & ~(size_t)3; memset(p + n, 0, padded); memcpy(p + n, iface, l); n += padded;
    wl_w32(p + n, version); n += 4;
    wl_queue(c, reg, 0, p, n, -1);
}

static void wl_registry_globals(wl_client_t *c, uint32_t id)
{
    wl_global(c, id, WL_GLOBAL_COMPOSITOR, "wl_compositor", 4);
    wl_global(c, id, WL_GLOBAL_SHM, "wl_shm", 1);
    wl_global(c, id, WL_GLOBAL_SEAT, "wl_seat", 4);
    wl_global(c, id, WL_GLOBAL_OUTPUT, "wl_output", 2);
    wl_global(c, id, WL_GLOBAL_XDG, "xdg_wm_base", 6);
}

static void wl_send_configure(wl_surface_t *s, int width, int height)
{
    if (!s || !s->client || !s->role_id || !s->xdg_id) return;
    uint8_t top[12], xdg[4];
    wl_w32(top, (uint32_t)(width > 0 ? width : 0));
    wl_w32(top + 4, (uint32_t)(height > 0 ? height : 0));
    wl_w32(top + 8, 0);                       /* empty wl_array of states */
    wl_queue(s->client, s->role_id, 0, top, sizeof(top), -1);
    s->serial = wl_next_serial();
    wl_w32(xdg, s->serial);
    wl_queue(s->client, s->xdg_id, 0, xdg, sizeof(xdg), -1);
}

static int wl_surface_close_request(wm_window_t *win)
{
    wl_surface_t *s = win ? (wl_surface_t *)win->user_data : NULL;
    if (!s || !s->alive || !s->client || !s->role_id) return 1;
    wl_queue(s->client, s->role_id, 0, NULL, 0, -1);       /* xdg_toplevel.close */
    return 0;                                               /* client destroys after its own save/close flow */
}

static void wl_update_title(wl_surface_t *s)
{
    if (s && s->window) wm_set_title(s->window, s->title[0] ? s->title : "Application");
}

static void wl_surface_draw(wm_window_t *win, uint32_t *framebuffer)
{
    (void)framebuffer;
    wl_surface_t *s = (wl_surface_t *)win->user_data;
    int x, y, w, h; wm_get_client(win, &x, &y, &w, &h);
    if (!s || !s->pixels || !s->width || !s->height) { fb_fill_rect(x, y, w, h, 0x00131820); return; }
    fb_clip_t clip = fb_get_clip(); uint32_t *dst = fb_get_base(); int stride = (int)fb_get_width();
    int x0 = x < clip.x0 ? clip.x0 : x, y0 = y < clip.y0 ? clip.y0 : y;
    int x1 = x + w > clip.x1 ? clip.x1 : x + w, y1 = y + h > clip.y1 ? clip.y1 : y + h;
    for (int yy = y0; yy < y1; yy++) {
        uint32_t sy = (uint32_t)((uint64_t)(yy - y) * s->height / (uint32_t)(h ? h : 1));
        for (int xx = x0; xx < x1; xx++) {
            uint32_t sx = (uint32_t)((uint64_t)(xx - x) * s->width / (uint32_t)(w ? w : 1));
            uint32_t px = s->pixels[(size_t)sy * s->pitch / 4 + sx];
            uint32_t a = px >> 24;
            if (a >= 255) dst[(size_t)yy * stride + xx] = px & 0x00FFFFFF;
            else if (a) {
                uint32_t old = dst[(size_t)yy * stride + xx];
                uint32_t inv = 255 - a;
                uint32_t r = (((px >> 16) & 255) + (((old >> 16) & 255) * inv + 127) / 255);
                uint32_t g = (((px >> 8) & 255) + (((old >> 8) & 255) * inv + 127) / 255);
                uint32_t b = ((px & 255) + ((old & 255) * inv + 127) / 255);
                dst[(size_t)yy * stride + xx] = (r > 255 ? 255 : r) << 16 | (g > 255 ? 255 : g) << 8 | (b > 255 ? 255 : b);
            }
        }
    }
    int want_w = w, want_h = h;
    (void)want_w; (void)want_h;                 /* worker sends xdg configure after a Kryzen resize */
}

static void wl_focus_keyboard(wl_surface_t *s)
{
    if (!s || !s->client) return;
    if (wl_keyboard_focus_surface == s && s->client->last_keyboard_surface == s->id) return;
    wl_surface_t *old = wl_keyboard_focus_surface;
    if (old && old->client) {
        wl_client_t *oc = old->client;
        uint32_t serial = wl_next_serial();
        for (int i = 0; i < WL_OBJECTS; i++) if (oc->objects[i].type == WO_KEYBOARD)
            wl_queue_two(oc, oc->objects[i].id, 1, serial, old->id);
        oc->last_keyboard_surface = 0;
    }
    wl_client_t *c = s->client;
    c->last_keyboard_surface = 0;
    uint32_t serial = wl_next_serial();
    uint32_t keyboard = 0;
    for (int i = 0; i < WL_OBJECTS; i++) if (c->objects[i].type == WO_KEYBOARD) {
        keyboard = c->objects[i].id; break;
    }
    wl_keyboard_focus_surface = s;
    if (!keyboard) return;
    uint8_t p[12]; wl_w32(p, serial); wl_w32(p + 4, s->id); wl_w32(p + 8, 0);
    wl_queue(c, keyboard, 0, p, sizeof(p), -1);             /* enter + empty key array */
    c->last_keyboard_surface = s->id;
}

void wayland_focus_window(wm_window_t *win)
{
    wl_surface_t *next = NULL;
    if (win) for (int ci = 0; ci < WL_CLIENTS && !next; ci++)
        if (wl_clients[ci].used) for (int si = 0; si < WL_SURFACES; si++)
            if (wl_clients[ci].surfaces[si].used && wl_clients[ci].surfaces[si].window == win) {
                next = &wl_clients[ci].surfaces[si]; break;
            }
    if (next) { wl_focus_keyboard(next); return; }
    wl_surface_t *old = wl_keyboard_focus_surface;
    if (!old || !old->client) return;
    wl_client_t *c = old->client;
    uint32_t serial = wl_next_serial();
    if (c->last_keyboard_surface) for (int i = 0; i < WL_OBJECTS; i++)
        if (c->objects[i].type == WO_KEYBOARD)
            wl_queue_two(c, c->objects[i].id, 1, serial, old->id);
    c->last_keyboard_surface = 0;
    wl_keyboard_focus_surface = NULL;
}

static uint32_t wl_evdev_key(uint32_t k)
{
    static const uint8_t alpha[26] = {30,48,46,32,18,33,34,35,23,36,37,38,50,49,24,25,16,19,31,20,22,47,17,45,21,44};
    if (k >= 'a' && k <= 'z') return alpha[k - 'a'];
    if (k >= 'A' && k <= 'Z') return alpha[k - 'A'];
    if (k >= '1' && k <= '9') return k - '1' + 2;
    if (k == '0') return 11;
    if (k >= WM_KEY_F1 && k < WM_KEY_F1 + 12) return 59 + k - WM_KEY_F1;
    switch (k) {
    case WM_KEY_ESC: return 1; case WM_KEY_BACKSPACE: return 14; case WM_KEY_TAB: return 15;
    case WM_KEY_ENTER: return 28; case WM_KEY_DELETE: return 111; case WM_KEY_HOME: return 102;
    case WM_KEY_UP: return 103; case WM_KEY_PGUP: return 104; case WM_KEY_LEFT: return 105;
    case WM_KEY_RIGHT: return 106; case WM_KEY_END: return 107; case WM_KEY_DOWN: return 108;
    case WM_KEY_PGDN: return 109; case WM_KEY_INSERT: return 110; case ' ': return 57;
    case '-': return 12; case '=': return 13; case '[': return 26; case ']': return 27;
    case ';': return 39; case '\'': return 40; case '`': return 41; case '\\': return 43;
    case ',': return 51; case '.': return 52; case '/': return 53;
    default: return 0;
    }
}

static void wl_send_modifiers(wl_client_t *c, int mods)
{
    uint32_t depressed = 0;
    if (mods & KMOD_SHIFT) depressed |= 1u;
    if (mods & KMOD_CTRL) depressed |= 4u;
    if (mods & KMOD_ALT) depressed |= 8u;
    uint8_t p[16]; uint32_t serial = wl_next_serial();
    wl_w32(p, serial); wl_w32(p + 4, depressed); wl_w32(p + 8, 0); wl_w32(p + 12, 0);
    for (int i = 0; i < WL_OBJECTS; i++) if (c->objects[i].type == WO_KEYBOARD)
        wl_queue(c, c->objects[i].id, 4, p, sizeof(p), -1);
    c->modifiers = (uint32_t)mods;
}

static void wl_surface_event(wm_window_t *win, wm_input_event_t *ev)
{
    wl_surface_t *s = win ? (wl_surface_t *)win->user_data : NULL;
    if (!s || !s->alive || !s->client) return;
    wl_client_t *c = s->client;
    uint32_t serial = wl_next_serial(), time = (uint32_t)(g_kstate.uptime_ticks * 10);
    int cx, cy, cw, ch; wm_get_client(win, &cx, &cy, &cw, &ch); (void)cx; (void)cy;
    if (ev->type == IE_MOUSE_MOVE || ev->type == IE_MOUSE_DOWN || ev->type == IE_MOUSE_UP || ev->type == IE_MOUSE_WHEEL) {
        if (ev->type == IE_MOUSE_DOWN) wl_focus_keyboard(s);
        int32_t sx = (int32_t)((int64_t)ev->data.mouse.x * 256), sy = (int32_t)((int64_t)ev->data.mouse.y * 256);
        for (int i = 0; i < WL_OBJECTS; i++) if (c->objects[i].type == WO_POINTER) {
            uint32_t id = c->objects[i].id;
            if (c->last_pointer_surface != s->id) {
                uint8_t p[16]; wl_w32(p, serial); wl_w32(p + 4, s->id); wl_w32(p + 8, (uint32_t)sx); wl_w32(p + 12, (uint32_t)sy);
                wl_queue(c, id, 0, p, sizeof(p), -1); c->last_pointer_surface = s->id;
            }
            if (ev->type == IE_MOUSE_MOVE) {
                uint8_t p[12]; wl_w32(p, time); wl_w32(p + 4, (uint32_t)sx); wl_w32(p + 8, (uint32_t)sy);
                wl_queue(c, id, 2, p, sizeof(p), -1);
            } else if (ev->type == IE_MOUSE_DOWN || ev->type == IE_MOUSE_UP) {
                uint32_t button = ev->data.mouse.button == 1 ? 0x110 : ev->data.mouse.button == 3 ? 0x111 : 0x112;
                uint8_t p[16]; wl_w32(p, serial); wl_w32(p + 4, time); wl_w32(p + 8, button);
                wl_w32(p + 12, ev->type == IE_MOUSE_DOWN ? 1 : 0);
                wl_queue(c, id, 3, p, sizeof(p), -1);
            } else {
                int count = ev->data.mouse.button > 0 ? ev->data.mouse.button : -ev->data.mouse.button;
                uint8_t p[12]; wl_w32(p, time); wl_w32(p + 4, 0); wl_w32(p + 8, (uint32_t)(ev->data.mouse.button > 0 ? count * 256 : -count * 256));
                wl_queue(c, id, 4, p, sizeof(p), -1);
            }
            break;
        }
    } else if (ev->type == IE_KEY_DOWN || ev->type == IE_KEY_UP) {
        wl_focus_keyboard(s);
        uint32_t key = wl_evdev_key(ev->data.keyboard.key);
        if (key) {
            uint8_t p[16]; wl_w32(p, serial); wl_w32(p + 4, time); wl_w32(p + 8, key);
            wl_w32(p + 12, ev->type == IE_KEY_DOWN ? 1 : 0);
            for (int i = 0; i < WL_OBJECTS; i++) if (c->objects[i].type == WO_KEYBOARD)
                wl_queue(c, c->objects[i].id, 3, p, sizeof(p), -1);
        }
        wl_send_modifiers(c, ev->data.keyboard.mods);
    }
    (void)cw; (void)ch;
}

static wl_group_t *wl_group_for_title(const char *title, int create)
{
    for (int i = 0; i < WL_GROUPS; i++)
        if (wl_groups[i].used && !strcmp(wl_groups[i].name, title)) {
            if (create) wl_groups[i].pending++;
            return &wl_groups[i];
        }
    if (!create) return NULL;
    for (int i = 0; i < WL_GROUPS; i++) if (!wl_groups[i].used) {
        wl_groups[i].used = 1; wl_groups[i].id = wl_next_group++;
        wl_groups[i].listener = -1;
        snprintf(wl_groups[i].name, sizeof(wl_groups[i].name), "%s", title);
        wl_groups[i].pending++;
        return &wl_groups[i];
    }
    return NULL;
}

static wl_surface_t *wl_surface_new(wl_client_t *c, uint32_t id)
{
    for (int i = 0; i < WL_SURFACES; i++) if (!c->surfaces[i].used) {
        wl_surface_t *s = &c->surfaces[i]; memset(s, 0, sizeof(*s));
        s->used = s->alive = 1; s->id = id; s->client = c;
        s->app_group = 0;
        snprintf(s->title, sizeof(s->title), "Application");
        if (wl_add_obj(c, id, WO_SURFACE, s) != 0) { memset(s, 0, sizeof(*s)); return NULL; }
        return s;
    }
    return NULL;
}

static void wl_surface_remove(wl_surface_t *s)
{
    if (!s || !s->used) return;
    if (wl_keyboard_focus_surface == s) wl_keyboard_focus_surface = NULL;
    if (s->window) {
        s->window->on_close = NULL;
        wm_destroy_window(s->window);
        s->window = NULL;
    }
    if (s->pixels) {
        if (s->bytes >= LARGE_ALLOC_THRESHOLD) kfree_large(s->pixels, s->bytes);
        else kfree(s->pixels);
    }
    if (s->client) {
        wl_drop_obj(s->client, s->id);
        wl_drop_obj(s->client, s->xdg_id);
        wl_drop_obj(s->client, s->role_id);
    }
    memset(s, 0, sizeof(*s));
    desktop_invalidate();
}

static wl_pool_t *wl_pool_new(wl_client_t *c, uint32_t id, uint32_t size, int kfd)
{
    int64_t fdsize = linux_kfd_size(kfd);
    if (fdsize < 0 || size > (uint64_t)fdsize || size > WL_MAX_BYTES) return NULL;
    for (int i = 0; i < WL_POOLS; i++) if (!c->pools[i].used) {
        wl_pool_t *p = &c->pools[i]; memset(p, 0, sizeof(*p));
        p->used = 1; p->kfd = kfd; p->id = id; p->size = size; p->refs = 1; p->client = c;
        if (wl_add_obj(c, id, WO_POOL, p) != 0) { linux_kfd_close(kfd); memset(p, 0, sizeof(*p)); return NULL; }
        return p;
    }
    return NULL;
}

static void wl_pool_unref(wl_pool_t *p)
{
    if (!p || !p->used) return;
    if (--p->refs > 0) return;
    if (p->kfd >= 0) linux_kfd_close(p->kfd);
    if (p->client) wl_drop_obj(p->client, p->id);
    memset(p, 0, sizeof(*p));
}

static wl_buffer_t *wl_buffer_new(wl_client_t *c, uint32_t id, wl_pool_t *pool,
                                  uint32_t off, uint32_t w, uint32_t h, uint32_t stride, uint32_t format)
{
    if (!pool || !pool->used || w == 0 || h == 0 || w > WL_MAX_DIM || h > WL_MAX_DIM ||
        stride < w * 4 || (format != 0 && format != 1) ||
        (uint64_t)off + (uint64_t)stride * h > pool->size) return NULL;
    for (int i = 0; i < WL_BUFFERS; i++) if (!c->buffers[i].used) {
        wl_buffer_t *b = &c->buffers[i]; memset(b, 0, sizeof(*b));
        b->used = 1; b->id = id; b->offset = off; b->width = w; b->height = h;
        b->stride = stride; b->format = format; b->pool = pool; b->client = c; pool->refs++;
        if (wl_add_obj(c, id, WO_BUFFER, b) != 0) { pool->refs--; memset(b, 0, sizeof(*b)); return NULL; }
        return b;
    }
    return NULL;
}

static void wl_buffer_remove(wl_buffer_t *b)
{
    if (!b || !b->used) return;
    if (b->client) wl_drop_obj(b->client, b->id);
    wl_pool_t *p = b->pool; memset(b, 0, sizeof(*b)); wl_pool_unref(p);
}

static void wl_new_host_window(wl_surface_t *s)
{
    if (!s || s->window) return;
    int slot = 0;
    for (int ci = 0; ci < WL_CLIENTS; ci++) if (wl_clients[ci].used)
        for (int si = 0; si < WL_SURFACES; si++) if (wl_clients[ci].surfaces[si].window) slot++;
    int step = slot % 6;
    int w = 900, h = 620;
    int x = 44 + step * 30, y = 40 + step * 26;
    s->window = wm_create_window(s->title, x, y, w, h, WS_DEFAULT, wl_surface_draw, wl_surface_event);
    if (!s->window) return;
    s->window->icon = ICON_PROGRAM;
    s->window->min_w = 360; s->window->min_h = 220;
    s->window->user_data = s;
    s->window->on_close_request = wl_surface_close_request;
    s->sent_w = w - 2; s->sent_h = h - WM_TITLEBAR_HEIGHT - 1;
    wayland_focus_window(s->window);
    desktop_invalidate();
}

static void wl_queue_wm_configure(wl_surface_t *s)
{
    if (!s || !s->window || !s->role_id || !s->xdg_id) return;
    int x, y, w, h; wm_get_client(s->window, &x, &y, &w, &h); (void)x; (void)y;
    if (w == s->sent_w && h == s->sent_h) return;
    s->sent_w = w; s->sent_h = h;
    wl_send_configure(s, w, h);
}

static void wl_surface_commit(wl_surface_t *s)
{
    if (!s || !s->alive) return;
    wl_buffer_t *b = NULL;
    if (s->pending_buffer) {
        wl_object_t *o = wl_obj(s->client, s->pending_buffer);
        if (o && o->type == WO_BUFFER) b = (wl_buffer_t *)o->ptr;
        s->pending_buffer = 0;
    }
    if (!b || !b->used || !s->configured) return;
    uint64_t bytes = (uint64_t)b->width * b->height * 4;
    if (bytes > WL_MAX_BYTES) return;
    if (s->bytes != bytes) {
        uint32_t *pix = bytes >= LARGE_ALLOC_THRESHOLD ? kmalloc_large((size_t)bytes) : kmalloc((size_t)bytes);
        if (!pix) return;
        if (s->pixels) {
            if (s->bytes >= LARGE_ALLOC_THRESHOLD) kfree_large(s->pixels, s->bytes); else kfree(s->pixels);
        }
        s->pixels = pix; s->bytes = (size_t)bytes;
    }
    for (uint32_t y = 0; y < b->height; y++) {
        uint8_t *dst = (uint8_t *)s->pixels + (size_t)y * b->width * 4;
        uint64_t src = (uint64_t)b->offset + (uint64_t)y * b->stride;
        if (linux_kfd_copy(b->pool->kfd, src, dst, (size_t)b->width * 4) != 0) return;
        if (b->format == 1) for (uint32_t x = 0; x < b->width; x++) dst[x * 4 + 3] = 255;
    }
    s->width = b->width; s->height = b->height; s->pitch = b->width * 4;
    wl_queue(b->client, b->id, 0, NULL, 0, -1);          /* wl_buffer.release */
    desktop_invalidate();
}

static void wl_client_cleanup(wl_client_t *c)
{
    if (!c || !c->used) return;
    for (int i = 0; i < WL_SURFACES; i++) wl_surface_remove(&c->surfaces[i]);
    for (int i = 0; i < WL_BUFFERS; i++) if (c->buffers[i].used) wl_buffer_remove(&c->buffers[i]);
    for (int i = 0; i < WL_POOLS; i++) if (c->pools[i].used) {
        c->pools[i].dead = 1;
        if (c->pools[i].refs == 1) wl_pool_unref(&c->pools[i]);
    }
    for (int i = 0; i < c->nfds; i++) if (c->rx_fds[i] >= 0) linux_kfd_close(c->rx_fds[i]);
    if (c->body) kfree_large(c->body, WL_RX_BYTES);
    if (c->conn >= 0) linux_kconn_close(c->conn);
    memset(c, 0, sizeof(*c));
    desktop_invalidate();
}

static void wl_protocol_error(wl_client_t *c)
{
    if (!c || !c->used) return;
    c->closing = 1;
}

static void wl_bind(wl_client_t *c, const uint8_t *p, size_t n)
{
    if (n < 16) { wl_protocol_error(c); return; }
    uint32_t name = wl_u32(p); size_t at = 4; char iface[64];
    if (wl_read_string(p, n, &at, iface, sizeof(iface)) || at + 8 > n) { wl_protocol_error(c); return; }
    uint32_t version = wl_u32(p + at); at += 4; uint32_t id = wl_u32(p + at);
    int type = 0;
    if (name == WL_GLOBAL_COMPOSITOR && !strcmp(iface, "wl_compositor")) type = WO_COMPOSITOR;
    else if (name == WL_GLOBAL_SHM && !strcmp(iface, "wl_shm")) type = WO_SHM;
    else if (name == WL_GLOBAL_SEAT && !strcmp(iface, "wl_seat")) type = WO_SEAT;
    else if (name == WL_GLOBAL_OUTPUT && !strcmp(iface, "wl_output")) type = WO_OUTPUT;
    else if (name == WL_GLOBAL_XDG && !strcmp(iface, "xdg_wm_base")) type = WO_WM_BASE;
    if (!type || version == 0 || wl_add_obj(c, id, type, NULL)) { wl_protocol_error(c); return; }
    wl_object_t *o = wl_obj(c, id); (void)o;
    if (type == WO_SHM) {
        wl_queue_u32(c, id, 0, 0); wl_queue_u32(c, id, 0, 1); /* ARGB8888, XRGB8888 */
    } else if (type == WO_SEAT) {
        wl_queue_u32(c, id, 0, 3);                         /* pointer + keyboard */
        uint8_t q[12]; wl_w32(q, 7); memcpy(q + 4, "Kryzen", 7);
        q[11] = 0; wl_queue(c, id, 1, q, sizeof(q), -1);
    } else if (type == WO_OUTPUT) {
        uint32_t width = fb_get_width(), height = fb_get_height(); uint8_t q[48];
        memset(q, 0, sizeof(q)); wl_w32(q + 20, 7); memcpy(q + 24, "Kryzen", 7);
        wl_w32(q + 32, 8); memcpy(q + 36, "Desktop", 8);
        wl_queue(c, id, 0, q, sizeof(q), -1);
        uint8_t mode[16]; wl_w32(mode, 1); wl_w32(mode + 4, width); wl_w32(mode + 8, height); wl_w32(mode + 12, 60000);
        wl_queue(c, id, 1, mode, sizeof(mode), -1);
        uint8_t scale[4]; wl_w32(scale, 1); wl_queue(c, id, 3, scale, sizeof(scale), -1);
        wl_queue(c, id, 2, NULL, 0, -1);
    }
}

static void wl_make_keymap(wl_client_t *c, uint32_t id)
{
    if (wl_keymap_kfd < 0) return;
    size_t size = sizeof(wl_us_keymap);
    uint8_t p[8]; wl_w32(p, 1); wl_w32(p + 4, (uint32_t)size);
    wl_queue(c, id, 0, p, sizeof(p), wl_keymap_kfd);
    uint8_t repeat[8]; wl_w32(repeat, 25); wl_w32(repeat + 4, 600);
    wl_queue(c, id, 2, repeat, sizeof(repeat), -1);
}

static wl_group_t *wl_group_id(uint32_t id)
{
    for (int i = 0; i < WL_GROUPS; i++) if (wl_groups[i].used && wl_groups[i].id == id) return &wl_groups[i];
    return NULL;
}

static void wl_surface_assign_group(wl_surface_t *s, const char *app_id)
{
    if (!s) return;
    if (app_id && app_id[0]) {
        for (int i = 0; i < WL_GROUPS; i++) {
            if (wl_groups[i].used && wl_groups[i].app_id[0] && !strcmp(wl_groups[i].app_id, app_id)) {
                s->app_group = wl_groups[i].id;
                return;
            }
        }
    }
    wl_group_t *g = wl_group_id(s->app_group);
    if (g && app_id && app_id[0] && !g->app_id[0]) snprintf(g->app_id, sizeof(g->app_id), "%s", app_id);
}

static wl_group_t *wl_next_pending_group(void)
{
    for (int i = 0; i < 64; i++) if (wl_groups[i].used && wl_groups[i].pending > 0) {
        wl_groups[i].pending--;
        return &wl_groups[i];
    }
    return NULL;
}

static void wl_handle_request(wl_client_t *c, uint32_t id, uint16_t op,
                              const uint8_t *p, size_t n)
{
    wl_object_t *o = wl_obj(c, id);
    if (!o) { wl_protocol_error(c); return; }
    size_t at = 0;
    switch (o->type) {
    case WO_REGISTRY:
        if (op == 0) wl_bind(c, p, n);
        else wl_protocol_error(c);
        break;
    case WO_COMPOSITOR:
        if (op == 0 && n >= 4) {
            uint32_t newid = wl_u32(p);
            if (!wl_surface_new(c, newid)) wl_protocol_error(c);
        } else if (op == 1 && n >= 4) {
            uint32_t newid = wl_u32(p);
            if (wl_add_obj(c, newid, WO_REGION, NULL)) wl_protocol_error(c);
        } else wl_protocol_error(c);
        break;
    case WO_SHM:
        if (op == 0 && n >= 8 && c->nfds > 0) {
            uint32_t newid = wl_u32(p), size = wl_u32(p + 4);
            int fd = -1;
            for (int i = 0; i < c->nfds; i++) if (c->rx_fds[i] >= 0) { fd = c->rx_fds[i]; c->rx_fds[i] = -1; break; }
            if (fd < 0 || !wl_pool_new(c, newid, size, fd)) { if (fd >= 0) linux_kfd_close(fd); wl_protocol_error(c); }
        } else if (op == 1) wl_drop_obj(c, id);
        else wl_protocol_error(c);
        break;
    case WO_POOL: {
        wl_pool_t *pool = (wl_pool_t *)o->ptr;
        if (op == 0 && n >= 24) {
            uint32_t newid = wl_u32(p), offset = wl_u32(p + 4), w = wl_u32(p + 8);
            uint32_t h = wl_u32(p + 12), stride = wl_u32(p + 16), format = wl_u32(p + 20);
            if (!wl_buffer_new(c, newid, pool, offset, w, h, stride, format)) wl_protocol_error(c);
        } else if (op == 1) {
            wl_drop_obj(c, id); pool->dead = 1; wl_pool_unref(pool);
        } else if (op == 2 && n >= 4) {
            uint32_t size = wl_u32(p); int64_t total = linux_kfd_size(pool->kfd);
            if (total < 0 || size > (uint64_t)total || size > WL_MAX_BYTES) wl_protocol_error(c);
            else pool->size = size;
        } else wl_protocol_error(c);
        break;
    }
    case WO_BUFFER:
        if (op == 0) wl_buffer_remove((wl_buffer_t *)o->ptr);
        else wl_protocol_error(c);
        break;
    case WO_SURFACE: {
        wl_surface_t *s = (wl_surface_t *)o->ptr;
        if (op == 0) wl_surface_remove(s);
        else if (op == 1 && n >= 12) s->pending_buffer = wl_u32(p);
        else if (op == 2 && n >= 16) { /* damage rectangle in surface-local coordinates */ }
        else if (op == 3 && n >= 4) {
            uint32_t newid = wl_u32(p);
            if (wl_add_obj(c, newid, WO_CALLBACK, NULL)) wl_protocol_error(c);
            else { wl_queue_u32(c, newid, 0, wl_next_serial()); wl_drop_obj(c, newid); }
        } else if ((op == 4 || op == 5) && n >= 4) { /* opaque/input region: Kryzen clips to the client area */ }
        else if (op == 6) wl_surface_commit(s);
        else if (op == 7 && n >= 4) { /* buffer transform; pixel copy already uses the committed orientation */ }
        else if (op == 8 && n >= 4) { /* buffer scale: accepted; current display scale is 1 */ }
        else if (op == 9 && n >= 16) { /* buffer-local damage */ }
        else if (op == 10 && n >= 8) { /* wl_surface.offset; xdg clients use window geometry */ }
        else wl_protocol_error(c);
        break;
    }
    case WO_WM_BASE:
        if (op == 0) wl_drop_obj(c, id);
        else if (op == 1 && n >= 4) {
            uint32_t newid = wl_u32(p); if (wl_add_obj(c, newid, WO_POSITIONER, NULL)) wl_protocol_error(c);
        } else if (op == 2 && n >= 8) {
            uint32_t newid = wl_u32(p), surfid = wl_u32(p + 4);
            wl_object_t *so = wl_obj(c, surfid);
            if (!so || so->type != WO_SURFACE || wl_add_obj(c, newid, WO_XDG_SURFACE, so->ptr)) wl_protocol_error(c);
            else { wl_surface_t *s = (wl_surface_t *)so->ptr; s->xdg_id = newid; }
        } else if (op == 3 && n >= 4) { /* pong(serial) */ }
        else wl_protocol_error(c);
        break;
    case WO_XDG_SURFACE: {
        wl_surface_t *s = (wl_surface_t *)o->ptr;
        if (op == 0) { wl_drop_obj(c, id); s->xdg_id = 0; }
        else if (op == 1 && n >= 4) {
            uint32_t newid = wl_u32(p);
            if (wl_add_obj(c, newid, WO_TOPLEVEL, s)) { wl_protocol_error(c); break; }
            s->role = 1; s->role_id = newid;
            wl_group_t *g = c->launch_group ? wl_group_id(c->launch_group) : wl_next_pending_group();
            if (g) { s->app_group = g->id; snprintf(s->title, sizeof(s->title), "%s", g->name); }
            if (g && g->pending > 0) g->pending--;
            wl_new_host_window(s);
            wl_send_configure(s, s->sent_w, s->sent_h);
        } else if (op == 2 && n >= 12) {
            uint32_t newid = wl_u32(p); /* parent and positioner are advisory to Kryzen's independent window manager */
            if (wl_add_obj(c, newid, WO_POPUP, s)) { wl_protocol_error(c); break; }
            s->role = 2; s->popup = 1; s->role_id = newid;
            wl_group_t *g = c->launch_group ? wl_group_id(c->launch_group) : wl_next_pending_group();
            if (g) s->app_group = g->id;
            wl_new_host_window(s);
            uint8_t rect[16]; wl_w32(rect, 0); wl_w32(rect + 4, 0); wl_w32(rect + 8, 400); wl_w32(rect + 12, 260);
            wl_queue(c, newid, 0, rect, sizeof(rect), -1);
            wl_send_configure(s, s->sent_w, s->sent_h);
        } else if (op == 3 && n >= 16) { /* window geometry; Kryzen owns outer window geometry */ }
        else if (op == 4 && n >= 4) { s->configured = 1; }
        else wl_protocol_error(c);
        break;
    }
    case WO_TOPLEVEL: {
        wl_surface_t *s = (wl_surface_t *)o->ptr;
        if (op == 0) { wl_surface_remove(s); }
        else if (op == 1 && n >= 4) { /* set_parent */ }
        else if ((op == 2 || op == 3) && wl_read_string(p, n, &at, op == 2 ? s->title : s->app_id,
                                                         op == 2 ? sizeof(s->title) : sizeof(s->app_id)) == 0) {
            if (op == 2) wl_update_title(s);
            else {
                wl_surface_assign_group(s, s->app_id);
                if (s->window && s->app_group) {
                    wl_group_t *g = wl_group_id(s->app_group);
                    if (g) { /* the app id, not the document title, is the taskbar identity */ }
                }
            }
        } else if (op >= 4 && op <= 8) { /* menu/move/resize/max-size/min-size */ }
        else if (op == 9 || op == 10 || op == 11 || op == 12 || op == 13) {
            /* State changes are reflected by Kryzen's own window manager. */
        } else wl_protocol_error(c);
        break;
    }
    case WO_SEAT:
        if (op == 0 && n >= 4) {
            uint32_t newid = wl_u32(p); if (wl_add_obj(c, newid, WO_POINTER, NULL)) wl_protocol_error(c);
        } else if (op == 1 && n >= 4) {
            uint32_t newid = wl_u32(p); if (wl_add_obj(c, newid, WO_KEYBOARD, NULL)) wl_protocol_error(c);
            else {
                wl_make_keymap(c, newid);
                if (wl_keyboard_focus_surface && wl_keyboard_focus_surface->client == c) {
                    uint8_t enter[12]; wl_w32(enter, wl_next_serial());
                    wl_w32(enter + 4, wl_keyboard_focus_surface->id); wl_w32(enter + 8, 0);
                    wl_queue(c, newid, 0, enter, sizeof(enter), -1);
                    c->last_keyboard_surface = wl_keyboard_focus_surface->id;
                }
            }
        } else if (op == 2 && n >= 4) {
            uint32_t newid = wl_u32(p); if (wl_add_obj(c, newid, WO_NONE, NULL)) wl_protocol_error(c);
        } else if (op == 3) wl_drop_obj(c, id);
        else wl_protocol_error(c);
        break;
    case WO_POINTER:
        if (op == 0) { /* set_cursor */ }
        else if (op == 1) wl_drop_obj(c, id);
        else wl_protocol_error(c);
        break;
    case WO_KEYBOARD:
        if (op == 0) wl_drop_obj(c, id); else wl_protocol_error(c);
        break;
    case WO_OUTPUT:
        if (op == 0) wl_drop_obj(c, id); else wl_protocol_error(c);
        break;
    case WO_POSITIONER:
        if (op == 0) wl_drop_obj(c, id);
        else if (op <= 8) { /* geometry and anchor hints inform client placement, not the native WM */ }
        else wl_protocol_error(c);
        break;
    case WO_POPUP:
        if (op == 0) wl_surface_remove((wl_surface_t *)o->ptr);
        else if (op <= 4) { /* grab/reposition requests do not change the surface role */ }
        else wl_protocol_error(c);
        break;
    case WO_REGION:
        if (op == 0) wl_drop_obj(c, id);
        else if (op == 1 || op == 2) { /* region rectangles are currently only used for hit-test clipping */ }
        else wl_protocol_error(c);
        break;
    case WO_CALLBACK:
        wl_protocol_error(c);
        break;
    default:
        wl_protocol_error(c);
        break;
    }
    for (int i = 0; i < c->nfds; i++) if (c->rx_fds[i] >= 0) {
        linux_kfd_close(c->rx_fds[i]); c->rx_fds[i] = -1;
    }
    c->nfds = 0;
}

static void wl_dispatch(wl_client_t *c, const uint8_t *message, size_t n)
{
    if (n < 8) { wl_protocol_error(c); return; }
    uint32_t id = wl_u32(message), word = wl_u32(message + 4);
    uint16_t size = (uint16_t)(word >> 16), op = (uint16_t)word;
    if (size != n || size < 8) { wl_protocol_error(c); return; }
    if (id == 1) { /* wl_display */
        if (op == 0 && n >= 12) {
            uint32_t cb = wl_u32(message + 8);
            if (!wl_add_obj(c, cb, WO_CALLBACK, NULL)) {
                wl_queue_u32(c, cb, 0, wl_next_serial()); wl_drop_obj(c, cb);
            } else wl_protocol_error(c);
        } else if (op == 1 && n >= 12) {
            uint32_t reg = wl_u32(message + 8);
            if (!wl_add_obj(c, reg, WO_REGISTRY, NULL)) wl_registry_globals(c, reg);
            else wl_protocol_error(c);
        } else wl_protocol_error(c);
    } else {
        wl_object_t *o = wl_obj(c, id);
        if (!o) { wl_protocol_error(c); return; }
        wl_handle_request(c, id, op, message + 8, n - 8);
    }
}

static int wl_collect_fds(wl_client_t *c, int *fds, int nfds)
{
    for (int i = 0; i < nfds; i++) {
        int at = c->nfds;
        for (int j = 0; j < 8; j++) if (c->rx_fds[j] < 0) { at = j; break; }
        if (at == 8) { linux_kfd_close(fds[i]); continue; }
        c->rx_fds[at] = fds[i]; c->nfds++;
    }
    return 0;
}

static void wl_service_input(wl_client_t *c)
{
    for (int budget = 0; c->used && !c->closing && budget < 8; budget++) {
        int fds[8], nfds = 0; int64_t got;
        if (c->hgot < 8) {
            got = linux_kconn_read(c->conn, c->header + c->hgot, 8 - c->hgot, fds, 8, &nfds);
            if (got == 0) { c->closing = 1; return; }
            if (got < 0) return;
            wl_collect_fds(c, fds, nfds); c->hgot += (int)got;
            if (c->hgot < 8) return;
            uint32_t word = wl_u32(c->header + 4);
            uint32_t size = word >> 16;
            if (size < 8 || size > WL_RX_BYTES) { wl_protocol_error(c); return; }
            c->body_len = (int)size - 8; c->bgot = 0;
        }
        if (c->bgot < c->body_len) {
            got = linux_kconn_read(c->conn, c->body + c->bgot, (size_t)(c->body_len - c->bgot), fds, 8, &nfds);
            if (got == 0) { c->closing = 1; return; }
            if (got < 0) return;
            wl_collect_fds(c, fds, nfds); c->bgot += (int)got;
            if (c->bgot < c->body_len) return;
        }
        memmove(c->body + 8, c->body, (size_t)c->body_len);
        memcpy(c->body, c->header, 8);
        wl_dispatch(c, c->body, (size_t)c->body_len + 8);
        c->hgot = c->bgot = c->body_len = 0;
    }
}

static void wl_accept_clients(int listener, uint32_t launch_group)
{
    for (int i = 0; i < 8; i++) {
        int conn = linux_kserver_accept(listener);
        if (conn < 0) return;
        wl_client_t *c = NULL;
        for (int j = 0; j < WL_CLIENTS; j++) if (!wl_clients[j].used) { c = &wl_clients[j]; break; }
        if (!c) { linux_kconn_close(conn); continue; }
        memset(c, 0, sizeof(*c)); c->used = 1; c->conn = conn;
        c->launch_group = launch_group;
        for (int j = 0; j < 8; j++) c->rx_fds[j] = -1;
        c->body = (uint8_t *)kmalloc_large(WL_RX_BYTES);
        if (!c->body) { linux_kconn_close(conn); memset(c, 0, sizeof(*c)); continue; }
        /* wl_display is object 1 in every Wayland connection. */
        wl_add_obj(c, 1, WO_NONE, NULL);
    }
}

static void wl_server_worker(void)
{
    wl_listener = linux_kserver_listen(WL_LISTENER_PATH);
    if (wl_listener < 0) { terminal_puts("[WAYLAND] Could not create the desktop display socket\n"); kthread_exit(1); }
    while (1) {
        wl_accept_clients(wl_listener, 0);
        for (int gi = 0; gi < WL_GROUPS; gi++)
            if (wl_groups[gi].used && wl_groups[gi].listener >= 0)
                wl_accept_clients(wl_groups[gi].listener, wl_groups[gi].id);
        for (int i = 0; i < WL_CLIENTS; i++) if (wl_clients[i].used) {
            wl_client_t *c = &wl_clients[i];
            wl_service_input(c);
            if (c->closing) { wl_client_cleanup(c); continue; }
            for (int j = 0; j < WL_SURFACES; j++) {
                wl_surface_t *s = &c->surfaces[j];
                if (s->used && s->window) wl_queue_wm_configure(s);
            }
            wl_flush(c);
        }
        kthread_sleep(1);
    }
}

void wayland_init(void)
{
    if (wl_started) return;
    wl_started = 1;
    for (int i = 0; i < WL_GROUPS; i++) wl_groups[i].listener = -1;
    if (!vfs_is_dir("/kryzen/linux/tmp")) vfs_mkdir("/kryzen/linux/tmp");
    wl_keymap_kfd = linux_kfd_new_shm(wl_us_keymap, sizeof(wl_us_keymap));
    uint64_t flags;
    __asm__ volatile("pushfq; pop %0; cli" : "=r"(flags) :: "memory");
    wl_server_pid = proc_spawn("kryzen-wayland", wl_server_worker, PRIO_USER, 0);
    if (flags & 0x200) __asm__ volatile("sti" ::: "memory");
    if (!wl_server_pid) terminal_puts("[WAYLAND] Could not start the native compositor worker\n");
    else terminal_puts("[WAYLAND] Starting Kryzen's native Wayland compositor\n");
}

int wayland_ready(void)
{
    return wl_started && wl_listener >= 0 && wl_server_pid && proc_exists(wl_server_pid);
}

static int wl_group_ensure_listener(wl_group_t *group)
{
    if (!group) return 0;
    if (group->listener >= 0) return 1;
    char path[64];
    snprintf(path, sizeof(path), "/tmp/wayland-app-%u", group->id);
    int listener = linux_kserver_listen(path);
    if (listener < 0) return 0;
    group->listener = listener;
    return 1;
}

int wayland_is_window(wm_window_t *win)
{
    if (!win) return 0;
    for (int i = 0; i < WL_CLIENTS; i++) if (wl_clients[i].used)
        for (int j = 0; j < WL_SURFACES; j++) if (wl_clients[i].surfaces[j].window == win) return 1;
    return 0;
}

static wl_surface_t *wayland_surface_for_window(wm_window_t *win)
{
    if (!win) return NULL;
    for (int i = 0; i < WL_CLIENTS; i++) if (wl_clients[i].used)
        for (int j = 0; j < WL_SURFACES; j++) if (wl_clients[i].surfaces[j].window == win) return &wl_clients[i].surfaces[j];
    return NULL;
}

const char *wayland_window_title(wm_window_t *win)
{
    wl_surface_t *s = wayland_surface_for_window(win);
    wl_group_t *g = s ? wl_group_id(s->app_group) : NULL;
    return g ? g->name : NULL;
}

wm_window_t *wayland_window_by_title(const char *title)
{
    if (!title) return NULL;
    for (int i = 0; i < WL_CLIENTS; i++) if (wl_clients[i].used)
        for (int j = 0; j < WL_SURFACES; j++) {
            wl_surface_t *s = &wl_clients[i].surfaces[j]; wl_group_t *g = wl_group_id(s->app_group);
            if (s->window && g && !strcmp(g->name, title)) return s->window;
        }
    return NULL;
}

int wayland_window_count(const char *title)
{
    if (!title) return 0;
    int count = 0;
    for (int i = 0; i < WL_CLIENTS; i++) if (wl_clients[i].used)
        for (int j = 0; j < WL_SURFACES; j++) {
            wl_surface_t *s = &wl_clients[i].surfaces[j]; wl_group_t *g = wl_group_id(s->app_group);
            if (s->window && g && !strcmp(g->name, title)) count++;
        }
    return count;
}

wm_window_t *wayland_window_at_title(const char *title, int ordinal)
{
    if (!title || ordinal < 0) return NULL;
    for (int i = 0; i < WL_CLIENTS; i++) if (wl_clients[i].used)
        for (int j = 0; j < WL_SURFACES; j++) {
            wl_surface_t *s = &wl_clients[i].surfaces[j]; wl_group_t *g = wl_group_id(s->app_group);
            if (s->window && g && !strcmp(g->name, title) && ordinal-- == 0) return s->window;
        }
    return NULL;
}

/* Linux applications share one D-Bus session for this desktop login. A
 * private dbus-run-session per app tears down children when a short-lived
 * launcher (such as LibreOffice's) exits after handing off its window. */
static int wayland_session_bus_start(void)
{
    if (wl_session_bus_started) return 1;
    char dbus[256];
    if (!linux_find_command("dbus-daemon", dbus, sizeof(dbus))) return 0;
    char *argv[] = { "dbus-daemon", "--session", "--address=unix:path=/tmp/kryzen-session-bus",
                     "--fork", "--nopidfile", NULL };
    const char *env[] = { "HOME=/home/owner", "USER=owner", "LOGNAME=owner",
                          "PATH=/usr/local/bin:/usr/bin:/bin:/usr/local/sbin:/usr/sbin:/sbin", "LANG=C.UTF-8" };
    uint32_t pid = linux_exec_as(LINUX_OWNER_UID, LINUX_OWNER_UID, dbus, 5, argv,
                                 "/kryzen/linux/home/owner", env, 5);
    if (!pid) return 0;
    wl_session_bus_started = 1;
    for (int i = 0; i < 10; i++) kthread_sleep(1); /* wait for the Unix socket to bind */
    return 1;
}

int wayland_start_app(const char *command, const char *title, int is_windows)
{
    if (!command || !*command || !title || !*title) return -1;
    wayland_init();
    for (int i = 0; i < 500 && !wayland_ready(); i++) kthread_sleep(1);
    if (!wayland_ready()) return -1;
    wl_group_t *group = wl_group_for_title(title, 1);
    if (!group) return -1;
    int grouped_display = wl_group_ensure_listener(group);
    if (is_windows) return windows_run_on_display(command, grouped_display ? (int)group->id : 0);
    int have_session_bus = wayland_session_bus_start();
    char sh[256], line[512], cmd_env[5000], display_env[80];
    if (!linux_find_command("sh", sh, sizeof(sh))) return -1;
    snprintf(line, sizeof(line), "exec sh -c \"$KRYZEN_COMMAND\" >> /tmp/kryzen-app-run.log 2>&1");
    snprintf(cmd_env, sizeof(cmd_env), "KRYZEN_COMMAND=%s", command);
    if (grouped_display)
        snprintf(display_env, sizeof(display_env), "WAYLAND_DISPLAY=wayland-app-%u", group->id);
    else
        snprintf(display_env, sizeof(display_env), "WAYLAND_DISPLAY=wayland-0");
    char *argv[] = { "sh", "-c", line, NULL };
    const char *env[] = { "HOME=/home/owner", "USER=owner", "LOGNAME=owner",
        "PATH=/usr/local/bin:/usr/bin:/bin:/usr/local/sbin:/usr/sbin:/sbin",
        "LANG=C.UTF-8", display_env, "XDG_RUNTIME_DIR=/tmp",
        "GDK_BACKEND=wayland", "QT_QPA_PLATFORM=wayland", "SDL_VIDEODRIVER=wayland",
        "MOZ_ENABLE_WAYLAND=1", "XDG_SESSION_TYPE=wayland", "XDG_CURRENT_DESKTOP=Kryzen",
        "XDG_SESSION_DESKTOP=Kryzen", "XDG_SESSION_CLASS=user", "XDG_SESSION_ID=1",
        "NO_AT_BRIDGE=1", "GTK_CSD=0", "QT_WAYLAND_DISABLE_WINDOWDECORATION=1", cmd_env,
        "DBUS_SESSION_BUS_ADDRESS=unix:path=/tmp/kryzen-session-bus" };
    uint32_t pid = linux_exec_as(LINUX_OWNER_UID, LINUX_OWNER_UID, sh, 3, argv,
                                 "/kryzen/linux/home/owner", env, have_session_bus ? 21 : 20);
    if (!pid) { if (group->pending) group->pending--; return -1; }
    return 0;
}

/* Launch a Linux GUI app with the Linux root credentials. The caller must
 * already have checked the signed-in Kryzen account's administrator role.
 * Keep the same compositor group and desktop environment as normal launches
 * so root-launched apps remain ordinary, independently managed windows. */
int wayland_start_app_as_admin(const char *command, const char *title)
{
    if (!user_is_admin() || !command || !*command || !title || !*title) return -1;
    wayland_init();
    for (int i = 0; i < 500 && !wayland_ready(); i++) kthread_sleep(1);
    if (!wayland_ready()) return -1;
    wl_group_t *group = wl_group_for_title(title, 1);
    if (!group) return -1;
    int grouped_display = wl_group_ensure_listener(group);
    int have_session_bus = wayland_session_bus_start();
    char sh[256], line[512], cmd_env[5000], display_env[80];
    if (!linux_find_command("sh", sh, sizeof(sh))) return -1;
    snprintf(line, sizeof(line), "exec sh -c \"$KRYZEN_COMMAND\" >> /tmp/kryzen-app-run.log 2>&1");
    snprintf(cmd_env, sizeof(cmd_env), "KRYZEN_COMMAND=%s", command);
    if (grouped_display)
        snprintf(display_env, sizeof(display_env), "WAYLAND_DISPLAY=wayland-app-%u", group->id);
    else
        snprintf(display_env, sizeof(display_env), "WAYLAND_DISPLAY=wayland-0");
    char *argv[] = { "sh", "-c", line, NULL };
    const char *env[] = { "HOME=/root", "USER=root", "LOGNAME=root",
        "PATH=/usr/local/bin:/usr/bin:/bin:/usr/local/sbin:/usr/sbin:/sbin",
        "LANG=C.UTF-8", display_env, "XDG_RUNTIME_DIR=/tmp",
        "GDK_BACKEND=wayland", "QT_QPA_PLATFORM=wayland", "SDL_VIDEODRIVER=wayland",
        "MOZ_ENABLE_WAYLAND=1", "XDG_SESSION_TYPE=wayland", "XDG_CURRENT_DESKTOP=Kryzen",
        "XDG_SESSION_DESKTOP=Kryzen", "XDG_SESSION_CLASS=user", "XDG_SESSION_ID=1",
        "NO_AT_BRIDGE=1", "GTK_CSD=0", "QT_WAYLAND_DISABLE_WINDOWDECORATION=1", cmd_env,
        "DBUS_SESSION_BUS_ADDRESS=unix:path=/tmp/kryzen-session-bus" };
    uint32_t pid = linux_exec_as(0, 0, sh, 3, argv, "/kryzen/linux/root", env, have_session_bus ? 21 : 20);
    if (!pid) { if (group->pending) group->pending--; return -1; }
    return 0;
}

int wayland_start_tor(const char *url)
{
    char command[4600];
    size_t used = (size_t)snprintf(command, sizeof(command),
        "cd /opt/tor-browser/Browser && exec ./start-tor-browser --verbose");
    if (url && url[0] && used + 4 < sizeof(command)) {
        command[used++] = ' ';
        command[used++] = '\'';
        for (const char *p = url; *p && used + 5 < sizeof(command); p++) {
            if (*p == '\'') {
                command[used++] = '\''; command[used++] = '\\';
                command[used++] = '\''; command[used++] = '\'';
            } else command[used++] = *p;
        }
        command[used++] = '\'';
        command[used] = 0;
    }
    return wayland_start_app(command, "Tor Browser", 0);
}
