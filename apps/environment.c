/*
 * Kryzen OS — Environment Variables
 * Persistent per-user variables shared with the Kryzen Terminal and Linux
 * programs started from it. Values are stored in HKCU\Environment.
 */
#include "../kernel/kernel.h"
#include "../wm/wm.h"
#include "../desktop/ui.h"
#include <string.h>
#include <stdio.h>

int shell_environment_count(void);
int shell_environment_at(int index, char *name, size_t nn, char *value, size_t vn);
int shell_environment_reload(void);
void shell_environment_set(const char *name, const char *value);

#define EV_MAX 64
#define EV_NAME 64
#define EV_VALUE 512
#define EV_ROW 25

typedef struct { char name[EV_NAME], value[EV_VALUE]; int persistent; } ev_item_t;
typedef struct {
    wm_window_t *win;
    ev_item_t items[EV_MAX];
    int count, selected, scroll;
    char name[EV_NAME], value[EV_VALUE], status[144];
    int name_len, value_len, focus, fresh, status_ok;
} ev_state_t;

#define EV_WINDOW_MAX 8
static ev_state_t ev_slots[EV_WINDOW_MAX];
static ev_state_t *ev_current = &ev_slots[0];
#define EV_STATE (*ev_current)

static ev_state_t *ev_state_alloc(void)
{
    for (int i = 0; i < EV_WINDOW_MAX; i++)
        if (!ev_slots[i].win || !desktop_window_is_open(ev_slots[i].win)) return &ev_slots[i];
    return NULL;
}

static void ev_bind_window(wm_window_t *win)
{
    if (win && win->user_data) ev_current = (ev_state_t *)win->user_data;
}

static int ev_name_valid(const char *s)
{
    if (!s || !*s) return 0;
    for (const char *p = s; *p; p++)
        if (!( (*p >= 'A' && *p <= 'Z') || (*p >= 'a' && *p <= 'z') ||
               (*p >= '0' && *p <= '9') || *p == '_')) return 0;
    return 1;
}

static void ev_status(int ok, const char *text)
{
    EV_STATE.status_ok = ok;
    snprintf(EV_STATE.status, sizeof(EV_STATE.status), "%s", text);
}

static void ev_refresh(void)
{
    char keep[EV_NAME];
    snprintf(keep, sizeof(keep), "%s", EV_STATE.name);
    EV_STATE.count = shell_environment_count();
    if (EV_STATE.count > EV_MAX) EV_STATE.count = EV_MAX;
    for (int i = 0; i < EV_STATE.count; i++) {
        ev_item_t *it = &EV_STATE.items[i];
        shell_environment_at(i, it->name, sizeof(it->name), it->value, sizeof(it->value));
        char saved[EV_VALUE];
        it->persistent = reg_get_text("HKCU\\Environment", it->name, saved, sizeof(saved)) == 0;
    }
    EV_STATE.selected = -1;
    for (int i = 0; keep[0] && i < EV_STATE.count; i++)
        if (!strcmp(keep, EV_STATE.items[i].name)) { EV_STATE.selected = i; break; }
}

static void ev_select(int i)
{
    if (i < 0 || i >= EV_STATE.count) return;
    EV_STATE.selected = i;
    snprintf(EV_STATE.name, sizeof(EV_STATE.name), "%s", EV_STATE.items[i].name);
    snprintf(EV_STATE.value, sizeof(EV_STATE.value), "%s", EV_STATE.items[i].value);
    EV_STATE.name_len = (int)strlen(EV_STATE.name);
    EV_STATE.value_len = (int)strlen(EV_STATE.value);
    EV_STATE.focus = 0;
    EV_STATE.fresh = 0;
}

static void ev_new(void)
{
    snprintf(EV_STATE.name, sizeof(EV_STATE.name), "NEW_VARIABLE");
    EV_STATE.value[0] = 0;
    EV_STATE.name_len = (int)strlen(EV_STATE.name);
    EV_STATE.value_len = 0;
    EV_STATE.selected = -1;
    EV_STATE.focus = 1;
    EV_STATE.fresh = 1;
    ev_status(1, "Enter a variable name and value, then choose Save.");
}

static void ev_save(void)
{
    if (!ev_name_valid(EV_STATE.name)) { ev_status(0, "Names use letters, numbers and underscores."); return; }
    if (reg_set_sz("HKCU\\Environment", EV_STATE.name, EV_STATE.value) != 0 || reg_flush_checked() != 0) {
        ev_status(0, "Could not save this user variable to the registry.");
        return;
    }
    shell_environment_set(EV_STATE.name, EV_STATE.value);
    ev_refresh();
    ev_status(1, "Saved for this user and applied to the current Terminal.");
}

static void ev_delete(void)
{
    if (!EV_STATE.name[0] || reg_delete_value("HKCU\\Environment", EV_STATE.name) != 0) {
        ev_status(0, "This variable has no saved user override.");
        return;
    }
    if (reg_flush_checked() != 0) { ev_status(0, "Could not save the registry change."); return; }
    shell_environment_reload();
    ev_refresh();
    ev_status(1, "Removed the saved override and reloaded shell profiles.");
}

static void ev_draw_button(int x, int y, int w, const char *label, int accent)
{
    fb_fill_rounded_rect(x, y, w, 30, 5, accent ? T(ACCENT) : T(HOVER));
    fb_draw_rounded_rect(x, y, w, 30, 5, T(BORDER));
    ui_text_center(x, y + 8, w, label, accent ? T(ACCENT_TEXT) : T(TEXT));
}

static void ev_draw_field(int x, int y, int w, int h, const char *label, const char *value, int focused, int cursor)
{
    fb_draw_text(x, y, label, T(TEXT_DIM));
    fb_fill_rounded_rect(x, y + 20, w, h, 5, T(INPUT));
    fb_draw_rounded_rect(x, y + 20, w, h, 5, focused ? T(ACCENT) : T(BORDER));
    ui_text_fit(x + 10, y + 30, w - 20, value, T(TEXT));
    if (focused) {
        int cw = fb_text_width_n(value, cursor);
        if (cw > w - 24) cw = w - 24;
        fb_fill_rect(x + 10 + cw, y + 30, 1, 16, T(TEXT));
    }
}

void environment_draw_callback(wm_window_t *win, uint32_t *framebuffer)
{
    (void)framebuffer;
    ev_bind_window(win);
    int x, y, w, h;
    wm_get_client(win, &x, &y, &w, &h);
    fb_fill_rect(x, y, w, h, T(WINDOW));
    fb_draw_text(x + 20, y + 14, "Environment Variables", T(TEXT));
    fb_draw_text(x + 20, y + 35,
                 "User values persist across sign-ins and are passed to Terminal-launched Linux tools.", T(TEXT_DIM));

    ev_draw_button(x + 20, y + 58, 74, "New", 1);
    ev_draw_button(x + 101, y + 58, 74, "Save", 1);
    ev_draw_button(x + 182, y + 58, 92, "Delete override", 0);
    ev_draw_button(x + 281, y + 58, 118, "Reload profiles", 0);

    int split = w < 700 ? 260 : 310;
    int list_x = x + 20, list_y = y + 102, list_w = split - 28, bottom = y + h - 52;
    fb_fill_rect(list_x, list_y, list_w, bottom - list_y, T(SURFACE));
    fb_draw_rect(list_x, list_y, list_w, bottom - list_y, T(BORDER));
    fb_fill_rect(list_x, list_y, list_w, EV_ROW, T(HOVER));
    fb_draw_text(list_x + 10, list_y + 6, "Name", T(TEXT_DIM));
    fb_draw_text(list_x + list_w - 82, list_y + 6, "Scope", T(TEXT_DIM));
    int rows = (bottom - list_y - EV_ROW) / EV_ROW;
    if (rows < 1) rows = 1;
    if (EV_STATE.scroll > EV_STATE.count - rows) EV_STATE.scroll = EV_STATE.count - rows;
    if (EV_STATE.scroll < 0) EV_STATE.scroll = 0;
    for (int i = EV_STATE.scroll; i < EV_STATE.count && i < EV_STATE.scroll + rows; i++) {
        int ry = list_y + EV_ROW + (i - EV_STATE.scroll) * EV_ROW;
        if (i == EV_STATE.selected) fb_fill_rounded_rect(list_x + 3, ry + 1, list_w - 6, EV_ROW - 2, 3, T(ACCENT));
        ui_text_fit(list_x + 10, ry + 5, list_w - 98, EV_STATE.items[i].name, i == EV_STATE.selected ? T(ACCENT_TEXT) : T(TEXT));
        fb_draw_text(list_x + list_w - 82, ry + 5, EV_STATE.items[i].persistent ? "Saved" : "Default", i == EV_STATE.selected ? T(ACCENT_TEXT) : T(TEXT_DIM));
    }

    int right_x = list_x + split, right_w = w - split - 42;
    if (right_w < 220) { right_x = x + split; right_w = w - split - 30; }
    ev_draw_field(right_x, y + 108, right_w, 38, "Variable name", EV_STATE.name, EV_STATE.focus == 1, EV_STATE.name_len);
    ev_draw_field(right_x, y + 190, right_w, 72, "Value", EV_STATE.value, EV_STATE.focus == 2, EV_STATE.value_len);
    if (EV_STATE.selected >= 0 && EV_STATE.selected < EV_STATE.count) {
        fb_draw_text(right_x, y + 300, EV_STATE.items[EV_STATE.selected].persistent ? "Stored in this user's profile" : "Operating system default or sourced profile", T(TEXT_DIM));
        fb_draw_text(right_x, y + 324, "Changes reach new Terminal child processes immediately.", T(TEXT_DIM));
    } else {
        fb_draw_text(right_x, y + 300, "Values from /etc/profile and ~/.profile are loaded when the Terminal starts.", T(TEXT_DIM));
        fb_draw_text(right_x, y + 324, "Use source <file> in Terminal to load another Linux shell profile.", T(TEXT_DIM));
    }
    if (EV_STATE.status[0]) fb_draw_text(x + 20, y + h - 30, EV_STATE.status, EV_STATE.status_ok ? T(OK) : T(DANGER));
}

static int ev_edit(char *buf, int *len, int cap, wm_input_event_t *event, int name)
{
    if (event->type == IE_TEXT_INPUT) {
        char c = event->data.text.ch;
        if (c < 32 || c >= 127 || *len >= cap - 1 || (name && !((c >= 'A' && c <= 'Z') || (c >= 'a' && c <= 'z') || (c >= '0' && c <= '9') || c == '_'))) return 0;
        if (EV_STATE.fresh) { *len = 0; buf[0] = 0; EV_STATE.fresh = 0; }
        buf[(*len)++] = c; buf[*len] = 0; return 1;
    }
    if (event->type == IE_KEY_DOWN && event->data.keyboard.key == WM_KEY_BACKSPACE) {
        if (EV_STATE.fresh) { *len = 0; buf[0] = 0; EV_STATE.fresh = 0; }
        else if (*len) buf[--(*len)] = 0;
        return 1;
    }
    return 0;
}

void environment_event_callback(wm_window_t *win, wm_input_event_t *event)
{
    ev_bind_window(win);
    int x, y, w, h;
    wm_get_client(win, &x, &y, &w, &h);
    if (event->type == IE_MOUSE_WHEEL) {
        EV_STATE.scroll -= event->data.mouse.button;
        if (EV_STATE.scroll < 0) EV_STATE.scroll = 0;
        return;
    }
    if (EV_STATE.focus && (event->type == IE_TEXT_INPUT || event->type == IE_KEY_DOWN)) {
        if (event->type == IE_KEY_DOWN) {
            uint32_t k = event->data.keyboard.key;
            if (k == WM_KEY_TAB) { EV_STATE.focus = EV_STATE.focus == 1 ? 2 : 1; EV_STATE.fresh = 0; return; }
            if (k == WM_KEY_ENTER) { ev_save(); return; }
            if (k == WM_KEY_ESC) { EV_STATE.focus = 0; return; }
        }
        int changed = EV_STATE.focus == 1 ? ev_edit(EV_STATE.name, &EV_STATE.name_len, sizeof(EV_STATE.name), event, 1) :
                                      ev_edit(EV_STATE.value, &EV_STATE.value_len, sizeof(EV_STATE.value), event, 0);
        if (changed) desktop_invalidate();
        return;
    }
    if (event->type == IE_KEY_DOWN) {
        uint32_t k = event->data.keyboard.key;
        int ctrl = event->data.keyboard.mods & KMOD_CTRL;
        if (ctrl && (k == 's' || k == 'S')) ev_save();
        else if (k == WM_KEY_UP && EV_STATE.selected > 0) ev_select(--EV_STATE.selected);
        else if (k == WM_KEY_DOWN && EV_STATE.selected + 1 < EV_STATE.count) ev_select(++EV_STATE.selected);
        desktop_invalidate();
        return;
    }
    if (event->type != IE_MOUSE_DOWN || event->data.mouse.button != 1) return;
    int mx = event->data.mouse.x, my = event->data.mouse.y;
    EV_STATE.focus = 0;
    if (my >= 58 && my < 90) {
        if (mx >= 20 && mx < 94) ev_new();
        else if (mx >= 101 && mx < 175) ev_save();
        else if (mx >= 182 && mx < 274) ev_delete();
        else if (mx >= 281 && mx < 399) {
            int n = shell_environment_reload();
            ev_refresh();
            ev_status(n ? 1 : 0, n ? "Linux environment profiles reloaded." : "No Linux profile files were found.");
        }
    } else if (mx >= 20 && mx < (w < 700 ? 232 : 282) && my >= 127) {
        int i = EV_STATE.scroll + (my - 127) / EV_ROW;
        ev_select(i);
    } else if (mx >= (w < 700 ? 260 : 310) && my >= 128 && my < 180) {
        EV_STATE.focus = 1; EV_STATE.fresh = 0;
    } else if (mx >= (w < 700 ? 260 : 310) && my >= 210 && my < 290) {
        EV_STATE.focus = 2; EV_STATE.fresh = 0;
    }
    desktop_invalidate();
}

wm_window_t *environment_app_open(int x, int y, int w, int h)
{
    ev_state_t *state = ev_state_alloc();
    if (!state) return NULL;
    memset(state, 0, sizeof(*state));
    ev_current = state;
    state->selected = -1;
    ev_refresh();
    ev_status(1, "Terminal environment values are user-scoped.");
    wm_window_t *win = wm_create_window("Environment Variables", x, y, w, h, WS_DEFAULT,
                                        environment_draw_callback, environment_event_callback);
    if (!win) return NULL;
    win->icon = ICON_GEAR;
    win->min_w = 700;
    win->min_h = 440;
    state->win = win;
    win->user_data = state;
    return win;
}
