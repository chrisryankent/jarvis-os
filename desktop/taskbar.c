/*
 * =============================================================================
 * Kryzen OS — Taskbar and Start menu (desktop/taskbar.c)
 * Language: C17
 *
 * Taskbar: centred Start button, search and app icons (with running / focused
 * indicators); system tray on the right with the JARVIS status chip, network
 * and volume, clock and the notification bell.
 *
 * Start menu: search box (type to filter, Enter to launch or ask JARVIS),
 * app grid, JARVIS status card, and lock / restart / shut down.
 * =============================================================================
 */

#include "../kernel/kernel.h"
#include "../wm/wm.h"
#include "ui.h"
#include <string.h>
#include <stdio.h>

typedef struct { int x, y, w, h; } rect_t;

static int net_connected(void)
{
    net_info_t ni;
    net_get_info(&ni);
    return ni.configured;
}

static int rect_hit(const rect_t *r, int px, int py)
{
    return ui_hit(px, py, r->x, r->y, r->w, r->h);
}

/* ==========================================================================
 * TASKBAR: the slim top bar and the dock
 *
 * Top bar   K (Start) on the left; on the right quick settings, lock,
 *           network, sound, the clock and show-desktop.
 * Dock      Kryzen logo (Start), the assistant orb, the search field, pinned
 *           and running apps, then Settings, quick settings, sound,
 *           notifications and show-desktop.
 * ========================================================================== */
#define TB_MAX_APPS 16
#define TB_PREVIEW_MAX 8
#define TB_CLOSE_MAX 128
#define TB_THUMB_W 96
#define TB_THUMB_H 54
#define DOCK_H      64

enum {
    TBH_NONE = 0, TBH_START, TBH_SEARCH, TBH_CHIP, TBH_CLOCK, TBH_BELL, TBH_STATUS,
    TBH_SHOWDESK, TBH_SETTINGS, TBH_VOLUME,
    TBH_TOP_K, TBH_TOP_TRAY, TBH_TOP_LOCK, TBH_TOP_NET, TBH_TOP_VOL, TBH_TOP_DESK,
    TBH_APP0 = 100,
};

static struct {
    rect_t dock, start, search, apps[TB_MAX_APPS], chip, status, bell, showdesk, settings, volume;
    rect_t top_k, top_tray, top_lock, top_net, top_vol, clock, top_desk;
    int app_idx[TB_MAX_APPS];   /* taskbar slot -> app index; -1 is an external app window */
    wm_window_t *app_win[TB_MAX_APPS];
    int app_count;
    int hover;
    int pointer_x, pointer_y;
    int preview_slot, preview_count, preview_total, preview_offset;
    rect_t previews[TB_PREVIEW_MAX];
    rect_t preview_prev, preview_next, preview_close_all;
    rect_t preview_panel;
    wm_window_t *preview_win[TB_PREVIEW_MAX];
    uint32_t preview_pixels[TB_PREVIEW_MAX][TB_THUMB_W * TB_THUMB_H];
    int preview_app;
} g_tb;

static struct {
    int open;
    char query[40];
    int qlen;
    int hover;
    rect_t file_rows[8];
    int file_count;
} g_start;

static wm_window_t *taskbar_app_window_for(int index)
{
    wm_window_t *win = desktop_app_active_window(index);
    if (win || index < desktop_app_builtin_count()) return win;
    desktop_app_t *app = desktop_app_get(index);
    return app ? linux_app_window_by_title(app->name) : NULL;
}

static int taskbar_preview_contains(int x, int y)
{
    if (rect_hit(&g_tb.preview_prev, x, y) || rect_hit(&g_tb.preview_next, x, y)) return 1;
    if (rect_hit(&g_tb.preview_close_all, x, y)) return 1;
    for (int i = 0; i < g_tb.preview_count; i++)
        if (rect_hit(&g_tb.previews[i], x, y)) return 1;
    return 0;
}

static void taskbar_preview_build(int slot)
{
    int offset = g_tb.preview_slot == slot ? g_tb.preview_offset : 0;
    g_tb.preview_slot = -1;
    g_tb.preview_count = 0;
    g_tb.preview_total = 0;
    g_tb.preview_offset = offset;
    g_tb.preview_app = -1;
    g_tb.preview_prev = (rect_t){ 0, 0, 0, 0 };
    g_tb.preview_next = (rect_t){ 0, 0, 0, 0 };
    g_tb.preview_close_all = (rect_t){ 0, 0, 0, 0 };
    g_tb.preview_panel = (rect_t){ 0, 0, 0, 0 };
    if (slot < 0 || slot >= g_tb.app_count) return;
    int index = g_tb.app_idx[slot];
    if (index >= 0 && index < desktop_app_builtin_count()) {
        int n = desktop_app_window_count(index);
        g_tb.preview_total = n;
        if (offset >= n) offset = g_tb.preview_offset = 0;
        for (int i = offset; i < n && g_tb.preview_count < TB_PREVIEW_MAX; i++)
            g_tb.preview_win[g_tb.preview_count++] = desktop_app_window_at(index, i);
    } else if (index >= desktop_app_builtin_count() && index >= 0) {
        int n = desktop_app_window_count(index);
        g_tb.preview_total = n;
        if (offset >= n) offset = g_tb.preview_offset = 0;
        for (int i = offset; i < n && g_tb.preview_count < TB_PREVIEW_MAX; i++)
            g_tb.preview_win[g_tb.preview_count++] = desktop_app_window_at(index, i);
    } else if (g_tb.app_win[slot]) {
        const char *title = linux_app_window_title(g_tb.app_win[slot]);
        int n = title ? linux_app_window_count_by_title(title) : 1;
        g_tb.preview_total = n;
        if (offset >= n) offset = g_tb.preview_offset = 0;
        for (int i = offset; i < n && g_tb.preview_count < TB_PREVIEW_MAX; i++)
            g_tb.preview_win[g_tb.preview_count++] = title ? linux_app_window_at_title(title, i) : g_tb.app_win[slot];
    }
    if (!g_tb.preview_count) return;

    int W = (int)fb_get_width(), H = (int)fb_get_height();
    int cols = W >= 1280 ? 3 : 2;
    int gap = 8, margin = 12;
    int cw = (W - margin * 2 - gap * (cols - 1)) / cols;
    if (cw > 236) cw = 236;
    if (cw < 150) cw = 150;
    int rows = (g_tb.preview_count + cols - 1) / cols;
    int thumb_h = cw * 9 / 16;
    if (thumb_h > 104) thumb_h = 104;
    int available_h = g_tb.dock.y - TOPBAR_H - 20;
    int footer_h = g_tb.preview_total > 1 ? 30 + gap : 0;
    int max_thumb_h = (available_h - rows * 36 - (rows - 1) * gap - footer_h) / rows;
    if (thumb_h > max_thumb_h) thumb_h = max_thumb_h;
    if (thumb_h < 36) thumb_h = 36;
    int ch = thumb_h + 36;
    int pw = cols * cw + (cols - 1) * gap;
    int card_h = rows * ch + (rows - 1) * gap;
    int ph = card_h + (g_tb.preview_total > 1 ? gap + 30 : 0);
    int ax = g_tb.apps[slot].x + g_tb.apps[slot].w / 2;
    int px = ax - pw / 2;
    if (px < 8) px = 8;
    if (px + pw > W - 8) px = W - 8 - pw;
    int py = g_tb.dock.y - ph - 12;
    if (py < TOPBAR_H + 4) py = TOPBAR_H + 4;
    if (py + ph > H - DOCK_H - 4) py = H - DOCK_H - 4 - ph;
    for (int i = 0; i < g_tb.preview_count; i++) {
        int col = i % cols, row = i / cols;
        g_tb.previews[i] = (rect_t){ px + col * (cw + gap), py + row * (ch + gap), cw, ch };
    }
    g_tb.preview_panel = (rect_t){ px, py, pw, ph };
    if (g_tb.preview_total > 1) {
        int fy = py + card_h + gap;
        if (g_tb.preview_total > TB_PREVIEW_MAX) {
            int bw = 54, bg = 6;
            g_tb.preview_prev = (rect_t){ px, fy, bw, 30 };
            g_tb.preview_next = (rect_t){ px + pw - bw, fy, bw, 30 };
            g_tb.preview_close_all = (rect_t){ px + bw + bg, fy, pw - 2 * (bw + bg), 30 };
        } else {
            g_tb.preview_close_all = (rect_t){ px, fy, pw, 30 };
        }
    }
    g_tb.preview_slot = slot;
    g_tb.preview_app = index;
}

static void taskbar_preview_capture(void)
{
    uint32_t *fb = fb_get_base();
    int sw = (int)fb_get_width(), sh = (int)fb_get_height();
    if (!fb || sw <= 0 || sh <= 0) return;
    for (int i = 0; i < g_tb.preview_count; i++) {
        wm_window_t *win = g_tb.preview_win[i];
        uint32_t *dst = g_tb.preview_pixels[i];
        if (!win || win->minimized || win->w <= 0 || win->h <= 0) {
            for (int p = 0; p < TB_THUMB_W * TB_THUMB_H; p++) dst[p] = T(SURFACE);
            continue;
        }
        for (int y = 0; y < TB_THUMB_H; y++) {
            int sy = win->y + (y * (int)win->h) / TB_THUMB_H;
            for (int x = 0; x < TB_THUMB_W; x++) {
                int sx = win->x + (x * (int)win->w) / TB_THUMB_W;
                dst[y * TB_THUMB_W + x] = (sx >= 0 && sy >= 0 && sx < sw && sy < sh)
                    ? fb[(size_t)sy * sw + sx] : T(SURFACE);
            }
        }
    }
}

static void taskbar_preview_draw(void)
{
    if (g_tb.preview_slot < 0 || !g_tb.preview_count) return;
    taskbar_preview_capture();
    uint32_t *fb = fb_get_base();
    int sw = (int)fb_get_width();
    for (int i = 0; i < g_tb.preview_count; i++) {
        wm_window_t *win = g_tb.preview_win[i];
        rect_t *r = &g_tb.previews[i];
        int hh = r->h - 36;
        fb_blend_rounded_rect(r->x + 2, r->y + 3, r->w, r->h, 10, 0x00000000, 100);
        fb_fill_rounded_rect(r->x, r->y, r->w, r->h, 9, T(MENU));
        fb_draw_rounded_rect(r->x, r->y, r->w, r->h, 9,
                             win == g_wm_ctx.focused ? T(ACCENT) : T(BORDER));
        fb_fill_rounded_rect(r->x + 7, r->y + 7, r->w - 14, hh, 4, T(SURFACE));
        if (win && !win->minimized) {
            for (int y = 0; y < TB_THUMB_H; y++) {
                int dy = r->y + 8 + (y * (hh - 2)) / TB_THUMB_H;
                if (dy < 0 || dy >= (int)fb_get_height()) continue;
                for (int x = 0; x < TB_THUMB_W; x++) {
                    int dx = r->x + 8 + (x * (r->w - 16)) / TB_THUMB_W;
                    if (dx >= 0 && dx < sw) fb[(size_t)dy * sw + dx] = g_tb.preview_pixels[i][y * TB_THUMB_W + x];
                }
            }
        } else if (win) {
            icon_draw(win->icon, r->x + 14, r->y + 18, 28);
            fb_draw_text(r->x + 52, r->y + 24, "Minimized", T(TEXT_DIM));
        }
        if (win) ui_text_fit(r->x + 9, r->y + r->h - 23, r->w - 18, win->title, T(TEXT));
    }
    if (g_tb.preview_close_all.w) {
        rect_t *r = &g_tb.preview_close_all;
        fb_fill_rounded_rect(r->x, r->y, r->w, r->h, 7, T(SURFACE));
        fb_draw_rounded_rect(r->x, r->y, r->w, r->h, 7, T(BORDER));
        ui_text_center(r->x, r->y + 8, r->w, "Close all windows", T(TEXT));
    }
    if (g_tb.preview_prev.w) {
        int active = g_tb.preview_offset > 0;
        fb_fill_rounded_rect(g_tb.preview_prev.x, g_tb.preview_prev.y, g_tb.preview_prev.w,
                             g_tb.preview_prev.h, 7, T(SURFACE));
        fb_draw_rounded_rect(g_tb.preview_prev.x, g_tb.preview_prev.y, g_tb.preview_prev.w,
                             g_tb.preview_prev.h, 7, T(BORDER));
        ui_text_center(g_tb.preview_prev.x, g_tb.preview_prev.y + 8, g_tb.preview_prev.w,
                       "Prev", active ? T(TEXT) : T(TEXT_DIM));
    }
    if (g_tb.preview_next.w) {
        int active = g_tb.preview_offset + g_tb.preview_count < g_tb.preview_total;
        fb_fill_rounded_rect(g_tb.preview_next.x, g_tb.preview_next.y, g_tb.preview_next.w,
                             g_tb.preview_next.h, 7, T(SURFACE));
        fb_draw_rounded_rect(g_tb.preview_next.x, g_tb.preview_next.y, g_tb.preview_next.w,
                             g_tb.preview_next.h, 7, T(BORDER));
        ui_text_center(g_tb.preview_next.x, g_tb.preview_next.y + 8, g_tb.preview_next.w,
                       "Next", active ? T(TEXT) : T(TEXT_DIM));
    }
}

/* ---- Pinned apps (setting "pins": names separated by commas) -------------- */
static const char *g_default_pins = "Files,Browser,Notepad,Photos,Terminal,JARVIS,Settings";

int taskbar_is_pinned(int idx)
{
    char pins[256];
    setting_get("pins", pins, sizeof(pins));
    if (!pins[0]) snprintf(pins, sizeof(pins), "%s", g_default_pins);
    desktop_app_t *a = desktop_app_get(idx);
    if (!a) return 0;
    const char *key = desktop_app_key(idx);
    size_t l = strlen(key);
    for (const char *p = pins; *p;) {
        const char *e = strchr(p, ',');
        size_t n = e ? (size_t)(e - p) : strlen(p);
        if (n == l && !strncmp(p, key, l)) return 1;
        if (!e) break;
        p = e + 1;
    }
    return 0;
}

void taskbar_set_pinned(int idx, int on)
{
    char pins[256], out[256] = "";
    setting_get("pins", pins, sizeof(pins));
    if (!pins[0]) snprintf(pins, sizeof(pins), "%s", g_default_pins);
    desktop_app_t *a = desktop_app_get(idx);
    if (!a) return;
    const char *key = desktop_app_key(idx);
    for (char *p = pins; *p;) {
        char *e = strchr(p, ',');
        if (e) *e = 0;
        if (strcmp(p, key) && *p) snprintf(out + strlen(out), sizeof(out) - strlen(out), "%s%s", out[0] ? "," : "", p);
        if (!e) break;
        p = e + 1;
    }
    if (on) snprintf(out + strlen(out), sizeof(out) - strlen(out), "%s%s", out[0] ? "," : "", key);
    setting_set("pins", out[0] ? out : ",");
    desktop_invalidate();
}

static int taskbar_y(void)
{
    return (int)fb_get_height() - TASKBAR_H;
}

/* One layout function shared by drawing and hit-testing, so what you see is
 * always exactly what you can click. */
static void taskbar_layout(void)
{
    int W = (int)fb_get_width(), H = (int)fb_get_height();

    /* ---- top bar ---- */
    g_tb.top_k    = (rect_t){ 0, 0, 32, TOPBAR_H };
    int rx = W - 4;
    g_tb.top_desk = (rect_t){ rx - 26, 0, 26, TOPBAR_H };  rx -= 30;
    g_tb.clock    = (rect_t){ rx - 74, 0, 74, TOPBAR_H };  rx -= 78;
    g_tb.top_vol  = (rect_t){ rx - 24, 0, 24, TOPBAR_H };  rx -= 26;
    g_tb.top_net  = (rect_t){ rx - 24, 0, 24, TOPBAR_H };  rx -= 26;
    g_tb.top_lock = (rect_t){ rx - 24, 0, 24, TOPBAR_H };  rx -= 26;
    g_tb.top_tray = (rect_t){ rx - 24, 0, 24, TOPBAR_H };

    /* ---- dock ---- */
    int dx = 8, dy = H - DOCK_H - 6, dw = W - 16;
    g_tb.dock = (rect_t){ dx, dy, dw, DOCK_H };
    g_tb.start = (rect_t){ dx + 10, dy + 8, W >= 1000 ? 152 : 50, 48 };

    /* right cluster */
    rx = dx + dw - 10;
    g_tb.showdesk = (rect_t){ rx - 40, dy + 12, 40, 40 };  rx -= 44;
    g_tb.bell     = (rect_t){ rx - 40, dy + 12, 40, 40 };  rx -= 44;
    g_tb.volume   = (rect_t){ rx - 40, dy + 12, 40, 40 };  rx -= 44;
    g_tb.status   = (rect_t){ rx - 40, dy + 12, 40, 40 };  rx -= 44;
    g_tb.settings = (rect_t){ rx - 40, dy + 12, 40, 40 };  rx -= 44;
    int right_edge = rx - 8;

    /* Pinned apps first, then open built-ins and installed app windows. */
    int n = 0;
    for (int i = 0; i < TB_MAX_APPS; i++) { g_tb.app_idx[i] = -1; g_tb.app_win[i] = NULL; }
    for (int i = 0; i < desktop_app_count() && n < TB_MAX_APPS; i++)
        if (taskbar_is_pinned(i) && (assistant_enabled() || strcmp(desktop_app_key(i), "JARVIS"))) {
            g_tb.app_idx[n] = i;
            g_tb.app_win[n] = taskbar_app_window_for(i);
            n++;
        }
    for (int i = 0; i < desktop_app_builtin_count() && n < TB_MAX_APPS; i++)
        if (!taskbar_is_pinned(i) && desktop_app_window_count(i)) {
            g_tb.app_idx[n] = i;
            g_tb.app_win[n] = taskbar_app_window_for(i);
            n++;
        }
    for (wm_window_t *win = g_wm_ctx.windows_head; win && n < TB_MAX_APPS; win = win->next) {
        int listed = 0;
        for (int i = 0; i < n; i++) if (g_tb.app_win[i] == win) { listed = 1; break; }
        if (!listed && linux_app_is_window(win)) {
            const char *title = linux_app_window_title(win);
            int app_index = title ? desktop_app_find(title) : -1;
            if (app_index >= desktop_app_builtin_count() && desktop_app_window_count(app_index) > 0) {
                for (int i = 0; i < n; i++) if (g_tb.app_idx[i] == app_index) { listed = 1; break; }
                if (!listed) {
                    g_tb.app_idx[n] = app_index;
                    g_tb.app_win[n++] = desktop_app_active_window(app_index);
                }
            } else {
                for (int i = 0; title && i < n; i++) {
                    const char *listed_title = g_tb.app_idx[i] < 0 ? linux_app_window_title(g_tb.app_win[i]) : NULL;
                    if (listed_title && !strcmp(listed_title, title)) { listed = 1; break; }
                }
                if (!listed) {
                    g_tb.app_idx[n] = -1;
                    g_tb.app_win[n++] = title ? linux_app_window_at_title(title, 0) : win;
                }
            }
        }
    }

    /* orb, search and apps share what is left between the logo and the tray */
    int left_edge = g_tb.start.x + g_tb.start.w + 12;
    int room = right_edge - left_edge;
    int max_apps = (room - 60 - 60) / 46;                   /* orb + a minimal search button */
    if (max_apps < 0) max_apps = 0;
    if (n > max_apps) n = max_apps;
    g_tb.app_count = n;
    int search_w = room - 60 - n * 46 - 24;
    if (search_w > 360) search_w = 360;
    if (search_w < 120) search_w = 44;                      /* just the magnifier */
    int total = 56 + 12 + search_w + 14 + n * 46;
    int cx = left_edge + (room - total) / 2;
    int ideal = W * 30 / 100 - 28;                          /* the orb sits about a third along */
    if (cx > ideal && ideal >= left_edge) cx = ideal;
    g_tb.chip = (rect_t){ cx, dy + 4, 56, 56 };             cx += 56 + 12;
    g_tb.search = (rect_t){ cx, dy + 12, search_w, 40 };    cx += search_w + 14;
    for (int i = 0; i < n; i++, cx += 46)
        g_tb.apps[i] = (rect_t){ cx, dy + 9, 46, 46 };
}

static int taskbar_hit(int x, int y)
{
    taskbar_layout();
    if (y < TOPBAR_H) {
        if (rect_hit(&g_tb.top_k, x, y))    return TBH_TOP_K;
        if (rect_hit(&g_tb.top_tray, x, y)) return TBH_TOP_TRAY;
        if (rect_hit(&g_tb.top_lock, x, y)) return TBH_TOP_LOCK;
        if (rect_hit(&g_tb.top_net, x, y))  return TBH_TOP_NET;
        if (rect_hit(&g_tb.top_vol, x, y))  return TBH_TOP_VOL;
        if (rect_hit(&g_tb.clock, x, y))    return TBH_CLOCK;
        if (rect_hit(&g_tb.top_desk, x, y)) return TBH_TOP_DESK;
        return TBH_NONE;
    }
    if (rect_hit(&g_tb.start, x, y))    return TBH_START;
    if (rect_hit(&g_tb.chip, x, y))     return TBH_CHIP;
    if (rect_hit(&g_tb.search, x, y))   return TBH_SEARCH;
    for (int i = 0; i < g_tb.app_count; i++)
        if (rect_hit(&g_tb.apps[i], x, y)) return TBH_APP0 + i;
    if (rect_hit(&g_tb.settings, x, y)) return TBH_SETTINGS;
    if (rect_hit(&g_tb.status, x, y))   return TBH_STATUS;
    if (rect_hit(&g_tb.volume, x, y))   return TBH_VOLUME;
    if (rect_hit(&g_tb.bell, x, y))     return TBH_BELL;
    if (rect_hit(&g_tb.showdesk, x, y)) return TBH_SHOWDESK;
    return TBH_NONE;
}

void taskbar_init(void)
{
    memset(&g_tb, 0, sizeof(g_tb));
    memset(&g_start, 0, sizeof(g_start));
    g_start.hover = -1;
    g_tb.preview_slot = -1;
}

int taskbar_hover(int x, int y)
{
    g_tb.pointer_x = x;
    g_tb.pointer_y = y;
    if (taskbar_preview_contains(x, y)) return 0;
    if (g_tb.preview_slot >= 0 && x >= g_tb.preview_panel.x && x < g_tb.preview_panel.x + g_tb.preview_panel.w &&
        y >= g_tb.preview_panel.y - 20 && y < g_tb.dock.y + g_tb.dock.h) return 0;
    int h = (y < TOPBAR_H || y >= taskbar_y()) ? taskbar_hit(x, y) : TBH_NONE;
    int old_hover = g_tb.hover, old_preview = g_tb.preview_slot;
    g_tb.hover = h;
    if (h >= TBH_APP0) taskbar_preview_build(h - TBH_APP0);
    else {
        g_tb.preview_slot = -1;
        g_tb.preview_count = 0;
        g_tb.preview_total = 0;
        g_tb.preview_prev = g_tb.preview_next = g_tb.preview_close_all = (rect_t){ 0, 0, 0, 0 };
    }
    return h != old_hover || g_tb.preview_slot != old_preview;
}

static void tb_hover_bg(const rect_t *r, int code, int active)
{
    if (g_tb.hover == code || active)
        fb_blend_rounded_rect(r->x, r->y, r->w, r->h, 9, 0x00FFFFFF, active ? 44 : 28);
}

static void tb_top_item(const rect_t *r, int code, glyph_id_t g, uint32_t col)
{
    if (g_tb.hover == code) fb_blend_rect(r->x, r->y, r->w, r->h, 0x00FFFFFF, 30);
    glyph_draw(g, r->x + (r->w - 16) / 2, r->y + (TOPBAR_H - 16) / 2, 16, col, 0);
}

void taskbar_draw(void)
{
    int W = (int)fb_get_width();
    uint32_t fg = T(TEXT), dim = T(TEXT_DIM);
    int muted = !g_kstate.audio_ready || setting_get_int("mute", 0);

    taskbar_layout();

    /* ---- top bar ---- */
    ui_glass_tinted(-12, -12, W + 24, TOPBAR_H + 12, 0, 0x00141830, 170);
    if (g_start.open || g_tb.hover == TBH_TOP_K) fb_blend_rect(0, 0, 32, TOPBAR_H, 0x00FFFFFF, 28);
    icon_kryzen_logo(8, 3, 18);
    tb_top_item(&g_tb.top_tray, TBH_TOP_TRAY, GLYPH_CHEVRON_UP, fg);
    tb_top_item(&g_tb.top_lock, TBH_TOP_LOCK, GLYPH_PADLOCK, fg);
    tb_top_item(&g_tb.top_net, TBH_TOP_NET, GLYPH_NET, net_connected() ? fg : dim);
    tb_top_item(&g_tb.top_vol, TBH_TOP_VOL, GLYPH_VOLUME, muted ? dim : fg);
    {
        char clock[16];
        sys_time_t t;
        sys_get_time(&t);
        sys_format_clock(clock, sizeof(clock));
        if (setting_get_int("clock_seconds", 0)) {
            if (sys_clock_24h()) snprintf(clock, sizeof(clock), "%02d:%02d:%02d", t.hour, t.minute, t.second);
            else snprintf(clock, sizeof(clock), "%d:%02d:%02d %s", t.hour % 12 ? t.hour % 12 : 12, t.minute, t.second, t.hour < 12 ? "AM" : "PM");
        }
        if (g_tb.hover == TBH_CLOCK || shell_flyout_is_open() == FLY_CALENDAR)
            fb_blend_rect(g_tb.clock.x, 0, g_tb.clock.w, TOPBAR_H, 0x00FFFFFF, 30);
        fb_draw_text(g_tb.clock.x + (g_tb.clock.w - fb_text_width(clock)) / 2, (TOPBAR_H - 16) / 2, clock, fg);
    }
    tb_top_item(&g_tb.top_desk, TBH_TOP_DESK, GLYPH_SQUARE, fg);

    /* ---- dock ---- */
    rect_t *d = &g_tb.dock;
    fb_blend_rounded_rect(d->x, d->y + 3, d->w, d->h, 16, 0x00000000, 60);
    ui_glass(d->x, d->y, d->w, d->h, 14);

    /* logo: opens Start */
    tb_hover_bg(&g_tb.start, TBH_START, g_start.open);
    icon_kryzen_logo(g_tb.start.x + 6, g_tb.start.y + 5, 38);
    if (g_tb.start.w > 100)
        fb_text(g_tb.start.x + 52, g_tb.start.y + 8, "Kryzen", T(TEXT), FONT_TITLE);

    /* the assistant */
    {
        rect_t *r = &g_tb.chip;
        int level = ui_shell_get_mic_level();
        ui_orb(r->x + r->w / 2, r->y + r->h / 2, g_tb.hover == TBH_CHIP ? 25 : 23, level);
    }

    /* search */
    {
        rect_t *r = &g_tb.search;
        if (r->w > 60) {
            fb_blend_rounded_rect(r->x, r->y, r->w, r->h, r->h / 2, T(INPUT), g_tb.hover == TBH_SEARCH ? 150 : 110);
            fb_draw_rounded_rect(r->x, r->y, r->w, r->h, r->h / 2, T(BORDER));
            glyph_draw(GLYPH_SEARCH, r->x + 14, r->y + 11, 18, dim, 0);
            ui_text_fit(r->x + 42, r->y + 12, r->w - 56, assistant_enabled() ? "Search applications, files, and AI..." : "Search applications and files...", dim);
        } else {
            tb_hover_bg(r, TBH_SEARCH, 0);
            glyph_draw(GLYPH_SEARCH, r->x + (r->w - 20) / 2, r->y + 10, 20, fg, 0);
        }
    }

    /* apps */
    for (int i = 0; i < g_tb.app_count; i++) {
        int index = g_tb.app_idx[i];
        wm_window_t *active = g_tb.app_win[i];
        rect_t *r = &g_tb.apps[i];
        int running = active != NULL;
        int focused = active && active == g_wm_ctx.focused;
        tb_hover_bg(r, TBH_APP0 + i, focused);
        if (index >= 0) app_icon_draw(desktop_app_get(index), r->x + 8, r->y + 6, 30);
        else if (active) icon_draw(active->icon, r->x + 8, r->y + 6, 30);
        if (focused) fb_fill_rounded_rect(r->x + 15, r->y + 41, 16, 3, 1, T(ACCENT));
        else if (running) fb_fill_circle(r->x + 23, r->y + 42, 2, 0x00FFFFFF);
        const char *group_title = index < 0 && active ? linux_app_window_title(active) : NULL;
        int windows = index >= 0 ? desktop_app_window_count(index) :
                      group_title ? linux_app_window_count_by_title(group_title) : (running ? 1 : 0);
        if (windows > 1) {
            char badge[4];
            if (windows > 9) snprintf(badge, sizeof(badge), "9+");
            else snprintf(badge, sizeof(badge), "%d", windows);
            int bw = fb_text_width(badge) + 8;
            fb_fill_rounded_rect(r->x + r->w - bw + 1, r->y + 1, bw, 16, 8, T(ACCENT));
            fb_draw_text(r->x + r->w - bw + 5, r->y + 1, badge, T(ACCENT_TEXT));
        }
    }

    /* right cluster */
    tb_hover_bg(&g_tb.settings, TBH_SETTINGS, 0);
    glyph_draw(GLYPH_COG, g_tb.settings.x + 8, g_tb.settings.y + 8, 24, fg, 0);
    tb_hover_bg(&g_tb.status, TBH_STATUS, shell_flyout_is_open() == FLY_QUICK);
    glyph_draw(GLYPH_DISPLAY, g_tb.status.x + 8, g_tb.status.y + 8, 24, fg, 0);
    tb_hover_bg(&g_tb.volume, TBH_VOLUME, 0);
    glyph_draw(GLYPH_VOLUME, g_tb.volume.x + 9, g_tb.volume.y + 9, 22, muted ? dim : fg, 0);
    if (muted) fb_draw_line_aa(g_tb.volume.x + 10, g_tb.volume.y + 30, g_tb.volume.x + 30, g_tb.volume.y + 10, 2, T(DANGER), 255);
    tb_hover_bg(&g_tb.bell, TBH_BELL, notifications_center_is_visible());
    glyph_draw(GLYPH_BELL, g_tb.bell.x + 9, g_tb.bell.y + 9, 22, fg, 0);
    if (notifications_get_unread_count() > 0) fb_fill_circle(g_tb.bell.x + 29, g_tb.bell.y + 11, 4, UI_NEON_CYAN);
    tb_hover_bg(&g_tb.showdesk, TBH_SHOWDESK, 0);
    glyph_draw(GLYPH_SQUARE, g_tb.showdesk.x + 8, g_tb.showdesk.y + 8, 24, fg, 0);
    taskbar_preview_draw();
}

static int g_tb_menu_app = -1;
static char g_tb_menu_path[384];
static wm_window_t *g_tb_menu_window;
static void taskbar_close_group(int index);
static int taskbar_window_is_live(wm_window_t *target)
{
    for (wm_window_t *w = g_wm_ctx.windows_head; w; w = w->next) if (w == target) return 1;
    return 0;
}

static void taskbar_menu_action(int id, void *ctx)
{
    (void)ctx;
    if (g_tb_menu_path[0]) {
        char path[sizeof(g_tb_menu_path)];
        snprintf(path, sizeof(path), "%s", g_tb_menu_path);
        g_tb_menu_path[0] = 0;
        if (id == 20) {
            if (vfs_is_dir(path)) file_explorer_open_new_window(path);
            else shell_open_path(path);
        } else if (id == 21) file_explorer_open_location(path);
        else if (id == 22) file_explorer_show_properties(path);
        else if (id == 23 && lxapps_launcher_run_as_admin(path) != 0)
            notification_show("Run as administrator", "This installed Linux app could not be started as root.", NOTIF_WARNING, 5000);
        return;
    }
    int idx = g_tb_menu_app;
    if (idx < 0) {
        if (!taskbar_window_is_live(g_tb_menu_window)) return;
        if (id == 1) wm_set_focused(g_tb_menu_window);
        else if (id == 2) wm_request_close(g_tb_menu_window);
        else if (id == 4) desktop_app_launch_new(desktop_app_find("Tasks"));
        else if (id == 5) settings_show_page("personalization");
        return;
    }
    desktop_app_t *a = idx >= 0 ? desktop_app_get(idx) : NULL;
    switch (id) {
    case 1:
        if (a) {
            wm_window_t *win = taskbar_app_window_for(idx);
            if (win) wm_set_focused(win); else desktop_app_launch_new(idx);
        }
        break;
    case 2: {
        wm_window_t *win = taskbar_app_window_for(idx);
        if (a && win) wm_request_close(win);
        break;
    }
    case 3: taskbar_set_pinned(idx, !taskbar_is_pinned(idx)); break;
    case 4: desktop_app_launch_new(desktop_app_find("Tasks")); break;
    case 5: settings_show_page("personalization"); break;
    case 6: desktop_app_launch_new(idx); break;
    case 8: taskbar_close_group(idx); break;
    case 9:
        if (desktop_app_linux_index(idx) >= 0 && lxapps_open_location(desktop_app_linux_index(idx)) != 0)
            notification_show("Open file location", "The application executable could not be found in the Linux layer.", NOTIF_WARNING, 5000);
        break;
    case 11:
        if (desktop_app_linux_index(idx) >= 0 &&
            lxapps_launch_as_admin(desktop_app_linux_index(idx), NULL) != 0)
            notification_show("Run as administrator", "The app could not be started with Linux root credentials.", NOTIF_WARNING, 5000);
        break;
    case 10: desktop_app_launch_new(idx); break;
    case 7: {                                           /* a shortcut on the desktop */
        char made[256];
        int r = a ? desktop_app_make_shortcut(idx, "/kryzen/desktop", made, sizeof(made)) : -1;
        if (r < 0) notification_show(a ? a->name : "Desktop", "The shortcut could not be made.", NOTIF_WARNING, 4000);
        else if (r == 1) notification_show(a->name, "Its shortcut is already on the desktop.", NOTIF_INFO, 3000);
        desktop_files_changed();
        break;
    }
    }
}

static int start_ext_is(const char *path, const char *ext)
{
    const char *dot = strrchr(path, '.');
    if (!dot || strlen(dot + 1) != strlen(ext)) return 0;
    dot++;
    while (*dot && *ext) {
        char c = *dot++;
        if (c >= 'A' && c <= 'Z') c = (char)(c + 32);
        if (c != *ext++) return 0;
    }
    return !*dot && !*ext;
}

/* Search results use the actual installed default app's icon where possible,
 * so documents and images are distinguishable from unknown binary files. */
static void start_file_icon(const char *path, int is_dir, int x, int y, int size)
{
    if (is_dir) { icon_draw(ICON_FOLDER, x, y, size); return; }
    if (start_ext_is(path, "doc") || start_ext_is(path, "docx") || start_ext_is(path, "odt") ||
        start_ext_is(path, "rtf") || start_ext_is(path, "ott")) {
        int writer = desktop_app_find("LibreOffice Writer");
        if (writer < 0) writer = desktop_app_find("libreoffice-writer");
        if (writer >= 0) {
            desktop_app_t *app = desktop_app_get(writer);
            if (app) { app_icon_draw(app, x, y, size); return; }
        }
    }
    if (start_ext_is(path, "xls") || start_ext_is(path, "xlsx") || start_ext_is(path, "ods")) {
        int calc = desktop_app_find("LibreOffice Calc");
        if (calc < 0) calc = desktop_app_find("libreoffice-calc");
        desktop_app_t *app = calc >= 0 ? desktop_app_get(calc) : NULL;
        if (app) { app_icon_draw(app, x, y, size); return; }
    }
    if (start_ext_is(path, "ppt") || start_ext_is(path, "pptx") || start_ext_is(path, "odp")) {
        int impress = desktop_app_find("LibreOffice Impress");
        if (impress < 0) impress = desktop_app_find("libreoffice-impress");
        desktop_app_t *app = impress >= 0 ? desktop_app_get(impress) : NULL;
        if (app) { app_icon_draw(app, x, y, size); return; }
    }
    if (start_ext_is(path, "png") || start_ext_is(path, "jpg") || start_ext_is(path, "jpeg") ||
        start_ext_is(path, "bmp") || start_ext_is(path, "gif")) {
        icon_draw(ICON_PHOTOS, x, y, size); return;
    }
    if (start_ext_is(path, "jpk")) { icon_draw(ICON_PACKAGE, x, y, size); return; }
    if (start_ext_is(path, "exe") || start_ext_is(path, "msi")) { icon_draw(ICON_PROGRAM, x, y, size); return; }
    if (start_ext_is(path, "html") || start_ext_is(path, "htm")) { icon_draw(ICON_BROWSER, x, y, size); return; }
    icon_draw(ICON_FILE, x, y, size);
}

static void taskbar_close_group(int index)
{
    wm_window_t *targets[TB_CLOSE_MAX];
    int n = 0;
    if (index >= 0) {
        int count = desktop_app_window_count(index);
        for (int i = 0; i < count && n < TB_CLOSE_MAX; i++) {
            wm_window_t *win = desktop_app_window_at(index, i);
            if (win) targets[n++] = win;
        }
    } else {
        const char *title = g_tb.preview_count ? linux_app_window_title(g_tb.preview_win[0]) : NULL;
        int count = title ? linux_app_window_count_by_title(title) : g_tb.preview_count;
        for (int i = 0; i < count && n < TB_CLOSE_MAX; i++) {
            wm_window_t *win = title ? linux_app_window_at_title(title, i) : g_tb.preview_win[i];
            if (win) targets[n++] = win;
        }
    }
    for (int i = 0; i < n; i++)
        if (desktop_window_is_open(targets[i])) wm_request_close(targets[i]);
    g_tb.preview_slot = -1;
    g_tb.preview_count = 0;
    g_tb.preview_total = 0;
    g_tb.preview_offset = 0;
    g_tb.preview_prev = g_tb.preview_next = (rect_t){ 0, 0, 0, 0 };
    g_tb.preview_close_all = (rect_t){ 0, 0, 0, 0 };
    g_tb.preview_panel = (rect_t){ 0, 0, 0, 0 };
    desktop_invalidate();
}

static void start_rect(int *x, int *y, int *w, int *h);
static int start_hit(int px, int py);
static int start_matches(int *out, int max);

/* Is (x,y) on a sound icon? (the mouse wheel changes the volume there) */
int taskbar_tray_hit(int x, int y)
{
    taskbar_layout();
    return rect_hit(&g_tb.volume, x, y) || rect_hit(&g_tb.top_vol, x, y);
}

/* Right-click on the taskbar: per-app menu, or taskbar menu. */
int taskbar_handle_right_click(int x, int y)
{
    g_tb_menu_path[0] = 0;
    if (g_start.open) {                                 /* an app in Start: what can be done with it */
        int sx, sy, sw, sh, m[TB_MAX_APPS];
        start_rect(&sx, &sy, &sw, &sh);
        if (ui_hit(x, y, sx, sy, sw, sh)) {
            int hit = start_hit(x, y), n = start_matches(m, TB_MAX_APPS);
            if (hit >= 100 && hit < 200 && hit - 100 < n) {
                g_tb_menu_path[0] = 0;
                g_tb_menu_app = m[hit - 100];
                ui_menu_item_t items[5];
                int nitems = 0, kind = desktop_app_kind(g_tb_menu_app, NULL, 0);
                items[nitems++] = (ui_menu_item_t){ "Open", 10, 0, 0 };
                int linux_index = desktop_app_linux_index(g_tb_menu_app);
                if (kind == DESKTOP_APP_LINUX && user_is_admin() && linux_index >= 0 &&
                    lxapps_can_run_as_admin(linux_index))
                    items[nitems++] = (ui_menu_item_t){ "Run as administrator", 11, 0, 1 };
                if (kind == DESKTOP_APP_LINUX)
                    items[nitems++] = (ui_menu_item_t){ "Open file location", 9, 0, 1 };
                items[nitems++] = (ui_menu_item_t){ taskbar_is_pinned(g_tb_menu_app) ? "Unpin from taskbar" : "Pin to taskbar", 3, 0, 1 };
                items[nitems++] = (ui_menu_item_t){ "Add to desktop", 7, 0, 0 };
                ui_menu_open(x, y, items, nitems, taskbar_menu_action, NULL);
            } else if (hit >= 300 && hit < 300 + g_start.file_count) {
                char name[128]; int is_dir = 0;
                if (desktop_search_file_at(hit - 300, name, sizeof(name), g_tb_menu_path,
                                           sizeof(g_tb_menu_path), &is_dir)) {
                    (void)name; (void)is_dir;
                ui_menu_item_t items[4] = {
                        { "Open", 20, 0, 0 },
                        { "Open file location", 21, 0, 0 },
                        { "Properties", 22, 0, 1 },
                    };
                    int nitems = 3;
                    if (!is_dir && user_is_admin() && lxapps_launcher_can_run_as_admin(g_tb_menu_path))
                        items[nitems++] = (ui_menu_item_t){ "Run as administrator", 23, 0, 1 };
                    ui_menu_open(x, y, items, nitems, taskbar_menu_action, NULL);
                }
            }
            return 1;
        }
    }
    if (y < taskbar_y() && y >= TOPBAR_H) return 0;
    int hit = taskbar_hit(x, y);
    if (hit >= TBH_APP0) {
        int slot = hit - TBH_APP0;
        g_tb_menu_app = g_tb.app_idx[slot];
        g_tb_menu_window = g_tb.app_win[slot];
        if (g_tb_menu_app < 0) {
            ui_menu_item_t items[3] = {
                { "Bring to front", 1, 0, 0 },
                { "Close window", 2, 0, 0 },
                { "Task Manager", 4, 0, 0 },
            };
            ui_menu_open(x, taskbar_y() - 3 * 30 - 16, items, 3, taskbar_menu_action, NULL);
            return 1;
        }
        ui_menu_item_t items[6];
        int count = 0, running = taskbar_app_window_for(g_tb_menu_app) != NULL || desktop_app_window_count(g_tb_menu_app) != 0;
        items[count++] = (ui_menu_item_t){ running ? "Bring to front" : "Open", 1, 0, 0 };
        items[count++] = (ui_menu_item_t){ "New window", 6, 0, 0 };
        int kind = desktop_app_kind(g_tb_menu_app, NULL, 0);
        int linux_index = desktop_app_linux_index(g_tb_menu_app);
        if (kind == DESKTOP_APP_LINUX && user_is_admin() && linux_index >= 0 &&
            lxapps_can_run_as_admin(linux_index))
            items[count++] = (ui_menu_item_t){ "Run as administrator", 11, 0, 1 };
        items[count++] = (ui_menu_item_t){ taskbar_is_pinned(g_tb_menu_app) ? "Unpin from taskbar" : "Pin to taskbar", 3, 0, 1 };
        items[count++] = (ui_menu_item_t){ "Close window", 2, !running, 0 };
        if (desktop_app_window_count(g_tb_menu_app) > 1)
            items[count++] = (ui_menu_item_t){ "Close all windows", 8, 0, 1 };
        ui_menu_open(x, taskbar_y() - count * 30 - 16, items, count, taskbar_menu_action, NULL);
    } else {
        ui_menu_item_t items[2] = { { "Task Manager", 4, 0, 0 }, { "Taskbar settings", 5, 0, 0 } };
        ui_menu_open(x, taskbar_y() - 2 * 30 - 16, items, 2, taskbar_menu_action, NULL);
    }
    return 1;
}

/* Returns 1 if the click landed on the top bar or the dock. */
int taskbar_preview_handle_click(int x, int y)
{
    if (rect_hit(&g_tb.preview_prev, x, y)) {
        if (g_tb.preview_offset > 0) {
            g_tb.preview_offset -= TB_PREVIEW_MAX;
            taskbar_preview_build(g_tb.preview_slot);
            desktop_invalidate();
        }
        return 1;
    }
    if (rect_hit(&g_tb.preview_next, x, y)) {
        if (g_tb.preview_offset + g_tb.preview_count < g_tb.preview_total) {
            g_tb.preview_offset += g_tb.preview_count;
            taskbar_preview_build(g_tb.preview_slot);
            desktop_invalidate();
        }
        return 1;
    }
    if (rect_hit(&g_tb.preview_close_all, x, y)) {
        taskbar_close_group(g_tb.preview_app);
        return 1;
    }
    if (taskbar_preview_contains(x, y)) {
        for (int i = 0; i < g_tb.preview_count; i++)
            if (rect_hit(&g_tb.previews[i], x, y) && g_tb.preview_win[i]) {
                start_menu_close();
                shell_flyout_close();
                notifications_close_center();
                wm_set_focused(g_tb.preview_win[i]);
                desktop_invalidate();
                return 1;
            }
    }
    return 0;
}

int taskbar_handle_click(int x, int y)
{
    if (taskbar_preview_handle_click(x, y)) return 1;
    if (y < taskbar_y() && y >= TOPBAR_H)
        return 0;

    int hit = taskbar_hit(x, y);

    if (hit != TBH_START && hit != TBH_SEARCH && hit != TBH_TOP_K)
        start_menu_close();
    if (hit != TBH_BELL)
        notifications_close_center();
    if (hit != TBH_STATUS && hit != TBH_CLOCK && hit != TBH_TOP_TRAY && hit != TBH_TOP_NET)
        shell_flyout_close();

    if (hit == TBH_START || hit == TBH_TOP_K) {
        taskbar_toggle_start_menu();
    } else if (hit == TBH_SEARCH) {
        if (!g_start.open) taskbar_toggle_start_menu();
    } else if (hit >= TBH_APP0) {
        int slot = hit - TBH_APP0;
        int index = g_tb.app_idx[slot];
        const char *group_title = index < 0 ? linux_app_window_title(g_tb.app_win[slot]) : NULL;
        int count = index >= 0 ? desktop_app_window_count(index) :
                    group_title ? linux_app_window_count_by_title(group_title) : (g_tb.app_win[slot] ? 1 : 0);
        if (count > 1) {
            g_tb.hover = hit;
            taskbar_preview_build(slot);
        } else if (index >= 0) desktop_app_activate(index);
        else if (g_tb.app_win[slot] && g_tb.app_win[slot] == g_wm_ctx.focused && !g_tb.app_win[slot]->minimized)
            wm_set_minimized(g_tb.app_win[slot], 1);
        else if (g_tb.app_win[slot]) wm_set_focused(g_tb.app_win[slot]);
    } else if (hit == TBH_STATUS || hit == TBH_TOP_TRAY || hit == TBH_TOP_NET) {
        shell_flyout_toggle(FLY_QUICK);
    } else if (hit == TBH_VOLUME || hit == TBH_TOP_VOL) {
        char msg[96];
        prefs_set("mute", setting_get_int("mute", 0) ? "off" : "on", msg, sizeof(msg));
    } else if (hit == TBH_SETTINGS) {
        desktop_app_launch_new(desktop_app_find("Settings"));
    } else if (hit == TBH_CHIP) {
        desktop_app_launch_new(desktop_app_find("assistant"));
    } else if (hit == TBH_CLOCK) {
        shell_flyout_toggle(FLY_CALENDAR);
    } else if (hit == TBH_BELL) {
        notifications_toggle_center();
    } else if (hit == TBH_TOP_LOCK) {
        desktop_lock();
    } else if (hit == TBH_SHOWDESK || hit == TBH_TOP_DESK) {
        wm_minimize_all();
    }

    desktop_invalidate();
    return 1;
}

/* ==========================================================================
 * START MENU
 * ========================================================================== */
#define SM_W        600
#define SM_COLS     6
#define SM_CELL_W   92
#define SM_CELL_H   84
#define SM_FOOTER_H 60

enum { SMH_NONE = -1, SMH_SIGNOUT = 200, SMH_LOCK, SMH_RESTART, SMH_POWER };

static void start_rect(int *x, int *y, int *w, int *h)
{
    int H = (int)fb_get_height() - TASKBAR_H - 24;
    *w = SM_W;
    if (*w > (int)fb_get_width() - 24) *w = (int)fb_get_width() - 24;
    H -= TOPBAR_H;
    *h = H < 580 ? H : 580;
    *x = 8;
    *y = taskbar_y() - *h - 2;
}

static char lower(char c)
{
    return (c >= 'A' && c <= 'Z') ? (char)(c + 32) : c;
}

static int icontains(const char *hay, const char *needle)
{
    if (!*needle) return 1;
    for (; *hay; hay++) {
        const char *h = hay, *n = needle;
        while (*h && *n && lower(*h) == lower(*n)) { h++; n++; }
        if (!*n) return 1;
    }
    return 0;
}

/* Fills out[] with the indices of apps matching the search query. */
static int start_matches(int *out, int max)
{
    int n = 0;
    int searching = g_start.query[0] != 0;
    for (int i = 0; i < desktop_app_count() && n < max; i++)
        if ((searching && desktop_app_matches(i, g_start.query)) ||
            (!searching && taskbar_is_pinned(i) && (assistant_enabled() || strcmp(desktop_app_key(i), "JARVIS"))))
            out[n++] = i;
    return n;
}

static void start_cell_rect(int k, int sx, int sy, rect_t *r)
{
    r->x = sx + 24 + (k % SM_COLS) * SM_CELL_W;
    r->y = sy + 106 + (k / SM_COLS) * SM_CELL_H;
    r->w = SM_CELL_W;
    r->h = SM_CELL_H - 4;
}

static void start_power_rect(int which, int sx, int sy, int sw, int sh, rect_t *r)
{
    /* which: 0 = sign out, 1 = lock, 2 = restart, 3 = power (right-most) */
    r->w = 36; r->h = 36;
    r->x = sx + sw - 20 - 36 - (3 - which) * 42;
    r->y = sy + sh - SM_FOOTER_H + 12;
}

static int start_hit(int px, int py)
{
    int x, y, w, h, m[TB_MAX_APPS];
    rect_t r;

    start_rect(&x, &y, &w, &h);
    int n = start_matches(m, TB_MAX_APPS);
    for (int k = 0; k < n; k++) {
        start_cell_rect(k, x, y, &r);
        if (rect_hit(&r, px, py)) return 100 + k;
    }
    for (int i = 0; i < g_start.file_count; i++)
        if (rect_hit(&g_start.file_rows[i], px, py)) return 300 + i;
    for (int b = 0; b < 4; b++) {
        start_power_rect(b, x, y, w, h, &r);
        if (rect_hit(&r, px, py)) return SMH_SIGNOUT + b;
    }
    return SMH_NONE;
}

void taskbar_toggle_start_menu(void)
{
    g_start.open = !g_start.open;
    g_start.query[0] = 0;
    g_start.qlen = 0;
    g_start.hover = SMH_NONE;
    g_start.file_count = 0;
    desktop_search_query("");
    if (g_start.open) {
        notifications_close_center();
        desktop_context_close();
    }
    desktop_invalidate();
}

int taskbar_is_start_menu_open(void)
{
    return g_start.open;
}

void start_menu_close(void)
{
    if (g_start.open)
        taskbar_toggle_start_menu();
}

int start_menu_hover(int px, int py)
{
    if (!g_start.open) return 0;
    int h = start_hit(px, py);
    if (h == g_start.hover) return 0;
    g_start.hover = h;
    return 1;
}

static void status_row(int x, int y, const char *label, const char *value, uint32_t dot)
{
    fb_fill_circle(x + 5, y + 8, 4, dot);
    fb_draw_text(x + 18, y, label, T(TEXT_DIM));
    fb_draw_text(x + 18 + fb_text_width(label) + 8, y, value, T(TEXT));
}

void start_menu_draw(void)
{
    if (!g_start.open) return;

    int x, y, w, h, m[TB_MAX_APPS];
    rect_t r;
    start_rect(&x, &y, &w, &h);

    fb_blend_rounded_rect(x + 2, y + 6, w, h, 14, 0x00000000, 70);
    ui_glass_tinted(x, y, w, h, 14, 0x001A1E36, 200);
    ui_neon_frame(x, y, w, h, 14, 1, 5);

    /* ---- Search box ---- */
    fb_blend_rounded_rect(x + 24, y + 24, w - 48, 36, 18, 0x00050818, 130);
    fb_neon_rounded_rect(x + 24, y + 24, w - 48, 36, 18, 1, 0, UI_NEON_CYAN, UI_NEON_VIOLET, 150);
    glyph_draw(GLYPH_SEARCH, x + 38, y + 34, 16, T(TEXT_DIM), 0);
    if (g_start.qlen) {
        fb_draw_text(x + 64, y + 34, g_start.query, T(TEXT));
        fb_fill_rect(x + 64 + fb_text_width_n(g_start.query, g_start.qlen) + 1, y + 34, 1, 16, T(TEXT));
    } else {
        char hint[64];
        if (assistant_enabled()) snprintf(hint, sizeof(hint), "Type to search apps, or ask %s", assistant_name());
        else snprintf(hint, sizeof(hint), "Type to search apps and settings");
        fb_draw_text(x + 64, y + 34, hint, T(TEXT_DIM));
    }

    /* ---- App grid ---- */
    int n = start_matches(m, TB_MAX_APPS);
    fb_draw_text_bold(x + 32, y + 78, g_start.qlen ? "Best match" : "Pinned", T(TEXT));

    for (int k = 0; k < n; k++) {
        desktop_app_t *app = desktop_app_get(m[k]);
        start_cell_rect(k, x, y, &r);
        if (g_start.hover == 100 + k || (g_start.qlen && k == 0))
            fb_blend_rounded_rect(r.x + 2, r.y, r.w - 4, r.h, 8, 0x00FFFFFF, 30);
        app_icon_draw(app, r.x + (r.w - 36) / 2, r.y + 6, 36);
        ui_text_label2(r.x + 3, r.y + 46, r.w - 6, app->name, T(TEXT));
        if (desktop_app_window_count(m[k]))
            fb_fill_rounded_rect(r.x + r.w / 2 - 4, r.y + r.h - 6, 8, 3, 1, T(ACCENT));
    }

    g_start.file_count = 0;
    if (g_start.qlen >= 2) {
        int app_rows = (n + SM_COLS - 1) / SM_COLS;
        int fy0 = y + 106 + app_rows * SM_CELL_H + 2;
        int footer_top = y + h - SM_FOOTER_H - 10;
        int max_files = (footer_top - fy0 - 22) / 34;
        if (max_files > 8) max_files = 8;
        if (max_files < 0) max_files = 0;
        int found = desktop_search_file_count();
        int shown = found < max_files ? found : max_files;
        if (shown > 0 || desktop_search_is_running()) {
            fb_draw_text_bold(x + 32, fy0, "Files on this PC", T(TEXT));
            int fy = fy0 + 22;
            for (int i = 0; i < shown; i++) {
                char name[128], path[384]; int is_dir = 0;
                if (!desktop_search_file_at(i, name, sizeof(name), path, sizeof(path), &is_dir)) break;
                rect_t *fr = &g_start.file_rows[g_start.file_count++];
                *fr = (rect_t){ x + 28, fy, w - 56, 32 };
                if (g_start.hover == 300 + i) fb_blend_rounded_rect(fr->x, fr->y, fr->w, fr->h, 5, 0x00FFFFFF, 32);
                start_file_icon(path, is_dir, fr->x + 6, fr->y + 6, 20);
                ui_text_fit(fr->x + 34, fr->y + 2, fr->w - 44, name, T(TEXT));
                ui_text_fit(fr->x + 34, fr->y + 16, fr->w - 44, path, T(TEXT_DIM));
                fy += 34;
            }
            if (desktop_search_is_running()) {
                char progress[96];
                snprintf(progress, sizeof(progress), "Searching files and folders… %d folders checked",
                         desktop_search_directories_visited());
                ui_text_fit(x + 32, fy, w - 64, progress, T(TEXT_DIM));
            } else if (desktop_search_was_truncated()) {
                ui_text_fit(x + 32, fy, w - 64, "Search reached a folder or path limit. Use Files to continue searching.", T(WARN));
            }
        } else if (!n) {
            if (desktop_search_is_running())
                fb_draw_text(x + 32, y + 116, "Searching files and folders on this PC…", T(TEXT_DIM));
            else
                fb_draw_text(x + 32, y + 116, "No apps or files match this search.", T(TEXT_DIM));
        }
    } else if (n == 0 && g_start.qlen) {
        fb_draw_text(x + 32, y + 116, "Keep typing to search files and folders.", T(TEXT_DIM));
    }

    /* ---- JARVIS status card ---- */
    int card_h = 96;
    int card_y = y + h - SM_FOOTER_H - card_h - 16;
    int rows_end = y + 106 + ((n + SM_COLS - 1) / SM_COLS) * SM_CELL_H;
    if (g_start.file_count) rows_end = g_start.file_rows[g_start.file_count - 1].y + 32;
    if (card_y >= rows_end + 8) {
        int half = (w - 48) / 2;
        fb_blend_rounded_rect(x + 24, card_y, w - 48, card_h, 10, 0x00050818, 120);
        icon_draw(ICON_JARVIS, x + 36, card_y + 10, 20);
        int ai_on = assistant_enabled();
        fb_draw_text_bold(x + 64, card_y + 12, assistant_name(), T(TEXT));
        fb_draw_text(x + 64 + fb_text_width_bold(assistant_name()) + 12, card_y + 12,
                     ai_on ? ui_shell_get_status() : "OFF", ai_on ? T(ACCENT) : T(TEXT_DIM));

        if (ai_on) {
            status_row(x + 36, card_y + 42, "AI brain", ai_host_online() ? "Online" : g_kstate.ai_ready ? "Built-in" : "Loading",
                       ai_host_online() || g_kstate.ai_ready ? T(OK) : T(WARN));
            status_row(x + 36 + half, card_y + 42, "Voice", assistant_listening() ? "Listening" : "Off",
                       assistant_listening() ? T(OK) : T(TEXT_DIM));
        } else {
            { char off[80]; snprintf(off, sizeof(off), "Off: %s", ai_settings_where()); status_row(x + 36, card_y + 42, "AI", off, T(TEXT_DIM)); }
        }
        status_row(x + 36, card_y + 66, "Security", ui_shell_get_security_label(),
                   ui_shell_get_security_alert() ? T(DANGER) : T(OK));
        net_info_t ni;
        net_get_info(&ni);
        status_row(x + 36 + half, card_y + 66, "Network", ni.configured ? "Connected" : ni.adapter ? "Not connected" : "No adapter",
                   ni.configured ? T(OK) : T(TEXT_DIM));
    }

    /* ---- Footer: user + power ---- */
    int fy = y + h - SM_FOOTER_H;
    fb_blend_rect(x + 14, fy, w - 28, 1, 0x00FFFFFF, 30);
    fb_fill_circle(x + 40, fy + 30, 16, T(ACCENT));
    glyph_draw(GLYPH_USER, x + 31, fy + 20, 18, T(ACCENT_TEXT), T(ACCENT));
    {
        user_info_t u;
        int have = user_current() >= 0 && user_info(user_current(), &u) == 0;
        fb_draw_text(x + 66, fy + 14, have ? u.name : "Live session", T(TEXT));
        fb_text(x + 66, fy + 32, have ? (u.admin ? "Administrator" : "Standard user") : "No account: nothing is kept",
                T(TEXT_DIM), FONT_SMALL);
    }

    /* sign out, lock, restart, shut down */
    static const glyph_id_t power_glyphs[4] = { GLYPH_PROFILE, GLYPH_PADLOCK, GLYPH_RESTART, GLYPH_POWER };
    for (int b = 0; b < 4; b++) {
        start_power_rect(b, x, y, w, h, &r);
        if (g_start.hover == SMH_SIGNOUT + b)
            fb_blend_rounded_rect(r.x, r.y, r.w, r.h, 8, 0x00FFFFFF, 34);
        glyph_draw(power_glyphs[b], r.x + 8, r.y + 8, 20, b == 0 && user_current() < 0 ? T(TEXT_DIM) : T(TEXT), 0);
    }
    static const char *const tips[4] = { "Sign out / switch user", "Lock", "Restart", "Shut down" };
    if (g_start.hover >= SMH_SIGNOUT && g_start.hover <= SMH_POWER) {
        start_power_rect(g_start.hover - SMH_SIGNOUT, x, y, w, h, &r);
        int tw = fb_text_width(tips[g_start.hover - SMH_SIGNOUT]) + 16;
        fb_fill_rounded_rect(r.x + r.w - tw, r.y - 28, tw, 22, 6, 0x000A0E20);
        fb_draw_text(r.x + r.w - tw + 8, r.y - 25, tips[g_start.hover - SMH_SIGNOUT], 0x00F2F5FF);
    }
}

/* Click while the Start menu is open. Returns 1 if it landed inside. */
int start_menu_click(int px, int py)
{
    if (!g_start.open) return 0;

    int x, y, w, h, m[TB_MAX_APPS];
    start_rect(&x, &y, &w, &h);
    if (!ui_hit(px, py, x, y, w, h))
        return 0;

    int hit = start_hit(px, py);
    if (hit >= 100 && hit < 200) {
        int n = start_matches(m, TB_MAX_APPS);
        int k = hit - 100;
        start_menu_close();
        if (k < n) desktop_app_launch_new(m[k]);
    } else if (hit >= 300 && hit < 300 + g_start.file_count) {
        char name[128], path[384]; int is_dir = 0;
        int k = hit - 300;
        if (desktop_search_file_at(k, name, sizeof(name), path, sizeof(path), &is_dir)) {
            start_menu_close();
            if (is_dir) file_explorer_open_new_window(path);
            else shell_open_path(path);
        }
    } else if (hit == SMH_SIGNOUT) {
        start_menu_close();
        if (user_current() >= 0) desktop_sign_out();
    } else if (hit == SMH_LOCK) {
        start_menu_close();
        desktop_lock();
    } else if (hit == SMH_RESTART) {
        desktop_system_restart();
    } else if (hit == SMH_POWER) {
        desktop_system_shutdown();
    }
    return 1;
}

int start_menu_key(uint32_t key, int mods)
{
    (void)mods;
    if (!g_start.open) return 0;

    if (key == WM_KEY_ESC) {
        start_menu_close();
    } else if (key == WM_KEY_BACKSPACE) {
        if (g_start.qlen > 0) {
            g_start.query[--g_start.qlen] = 0;
            desktop_search_query(g_start.query);
        }
    } else if (key == WM_KEY_ENTER) {
        int m[TB_MAX_APPS];
        int n = start_matches(m, TB_MAX_APPS);
        char query[sizeof(g_start.query)];
        memcpy(query, g_start.query, sizeof(query));
        char file_name[128] = "", file_path[384] = "";
        int file_is_dir = 0;
        int have_file = n == 0 && desktop_search_file_count() > 0 &&
            desktop_search_file_at(0, file_name, sizeof(file_name), file_path, sizeof(file_path), &file_is_dir);
        start_menu_close();
        if (n > 0)
            desktop_app_launch_new(m[0]);
        else if (have_file) {
            if (file_is_dir) file_explorer_open_new_window(file_path);
            else shell_open_path(file_path);
        }
        else if (query[0] && assistant_enabled())
            desktop_ask_jarvis(query);
    }
    desktop_invalidate();
    return 1;                       /* the menu swallows all keys while open */
}

int start_menu_text(char ch)
{
    if (!g_start.open) return 0;
    if (ch >= 32 && ch < 127 && g_start.qlen < (int)sizeof(g_start.query) - 1) {
        g_start.query[g_start.qlen++] = ch;
        g_start.query[g_start.qlen] = 0;
        desktop_search_query(g_start.query);
        desktop_invalidate();
    }
    return 1;
}
