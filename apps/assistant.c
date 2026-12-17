/*
 * =============================================================================
 * Kryzen OS — Assistant window (apps/assistant.c)
 * Language: C17
 *
 * With the AI switched off (a new account) the window says so and opens
 * Settings > Assistant to set it up. With it on: the conversation with the
 * assistant (named by the user, "JARVIS" by default): everything heard through the voice pipeline
 * and every reply from the AI core, plus a text box so the assistant can be
 * used without a microphone. Typed text takes the same path as speech
 * (IPC_VOICE_INPUT), so voice commands such as "open terminal" work here too.
 * =============================================================================
 */

#include "../kernel/kernel.h"
#include "../wm/wm.h"
#include "../desktop/ui.h"
#include <string.h>

#define AS_HEADER_H  64
#define AS_CHIPS_H   34
#define AS_INPUT_H   48

typedef struct {
    wm_window_t *window;
    char input[120];
    int input_len;
} assistant_state_t;

#define ASSISTANT_WINDOW_MAX 8
static assistant_state_t g_assistant_slots[ASSISTANT_WINDOW_MAX];
static assistant_state_t *g_assistant_current = &g_assistant_slots[0];
#define g_assistant (*g_assistant_current)

static assistant_state_t *assistant_state_alloc(void)
{
    for (int i = 0; i < ASSISTANT_WINDOW_MAX; i++)
        if (!g_assistant_slots[i].window || !desktop_window_is_open(g_assistant_slots[i].window))
            return &g_assistant_slots[i];
    return NULL;
}

static void assistant_bind_window(wm_window_t *win)
{
    if (win && win->user_data) g_assistant_current = (assistant_state_t *)win->user_data;
}

static const char *const g_as_chips[] = {
    "What is open?", "System status", "Write a note in Notepad", "Search the web for today's news",
};
#define AS_CHIPS ((int)(sizeof(g_as_chips) / sizeof(g_as_chips[0])))

static int chip_x(int i)
{
    int x = 12;
    for (int k = 0; k < i; k++)
        x += fb_text_width(g_as_chips[k]) + 20 + 8;
    return x;
}

static void assistant_submit(void)
{
    if (g_assistant.input_len == 0) return;
    desktop_ask_jarvis(g_assistant.input);
    g_assistant.input[0] = 0;
    g_assistant.input_len = 0;
}

/* AI off: what the assistant would be, and the way to set it up. */
static void assistant_off_layout(int w, int h, int *bx, int *by, int *bw, int *bh)
{
    *bw = 200; *bh = 38;
    *bx = (w - *bw) / 2;
    *by = h / 2 + 70;
}

static void assistant_draw_off(int x, int y, int w, int h)
{
    fb_fill_rect(x, y, w, h, T(WINDOW));
    icon_draw(ICON_COPILOT, x + (w - 56) / 2, y + h / 2 - 150, 56);
    ui_text_center(x, y + h / 2 - 78, w, "The AI is off", T(TEXT));
    static const char *const lines[] = {
        "This PC runs on its own: no AI has access to",
        "your apps, files, settings or microphone.",
        "",
        "Set one up when you want it: give it a name,",
        "choose a male or female voice, and decide",
        "whether it listens for voice commands.",
    };
    for (int i = 0; i < 6; i++)
        ui_text_center(x, y + h / 2 - 46 + i * 18, w, lines[i], T(TEXT_DIM));
    int bx, by, bw, bh;
    assistant_off_layout(w, h, &bx, &by, &bw, &bh);
    ui_button(x + bx, y + by, bw, bh, "Set up the AI", T(ACCENT), T(ACCENT_TEXT));
}

void assistant_draw_callback(wm_window_t *win, uint32_t *framebuffer)
{
    (void)framebuffer;
    assistant_bind_window(win);
    int x, y, w, h;
    wm_get_client(win, &x, &y, &w, &h);
    if (strcmp(win->title, assistant_name()))
        snprintf(win->title, sizeof(win->title), "%s", assistant_name());
    if (!assistant_enabled()) { assistant_draw_off(x, y, w, h); return; }

    /* ---- Header: orb/copilot, status, streaming tag ---- */
    fb_fill_rect(x, y, w, AS_HEADER_H, 0x00141820);
    fb_fill_rect(x, y + AS_HEADER_H - 1, w, 1, 0x00262A31);
    icon_draw(ICON_COPILOT, x + 14, y + 12, 40);

    /* Only what is true: which brain answers, and what JARVIS is doing. */
    int online = ai_host_online();
    fb_draw_text_bold(x + 64, y + 14, assistant_name(), 0x00DFE2EB);
    ui_badge(x + 64 + fb_text_width_bold(assistant_name()) + 10, y + 12, online ? "Language model online" : "Built-in commands",
             0x00181C22, online ? 0x004CD7F6 : 0x00908FA0);

    char brain[96];
    /* The host names an online model "<name> (online)" (tools/online_models.py). */
    if (online && strstr(ai_host_model(), "(online)"))
        snprintf(brain, sizeof(brain), "Model: %s; the built-in model takes over offline", ai_host_model());
    else if (online) snprintf(brain, sizeof(brain), "Model: %s, running on this PC", ai_host_model());
    else snprintf(brain, sizeof(brain), "Language model offline: open, close and system commands still work");
    ui_text_fit(x + 64, y + 36, w - 64 - 140, brain, 0x00908FA0);

    /* What JARVIS is doing now */
    const char *st = ui_shell_get_status();
    char st_text[32];
    snprintf(st_text, sizeof(st_text), "%s", st && st[0] ? st : "READY");
    int st_w = fb_text_width(st_text) + 30;
    int st_x = x + w - st_w - 14;
    if (st_x > x + 300) {
        uint32_t c = !strcmp(st_text, "THINKING") ? 0x00F2B600 : 0x004CD7F6;
        fb_fill_rounded_rect(st_x, y + 20, st_w, 24, 12, 0x001C2026);
        fb_draw_rounded_rect(st_x, y + 20, st_w, 24, 12, 0x0031353C);
        fb_fill_circle(st_x + 10, y + 32, 2, c);
        fb_draw_text(st_x + 18, y + 25, st_text, c);
    }

    /* ---- Conversation (newest at the bottom, long lines wrapped) ---- */
    int chat_y = y + AS_HEADER_H + 8;
    int chat_h = h - AS_HEADER_H - AS_CHIPS_H - AS_INPUT_H - 16;
    int cols = (w - 32) / 8;
    if (cols < 8) cols = 8;
    if (cols > 120) cols = 120;

    fb_clip_t saved = fb_get_clip();
    fb_set_clip(x, chat_y, w, chat_h);

    int count = ui_shell_line_count();
    int row_y = chat_y + chat_h;
    for (int i = count - 1; i >= 0 && row_y > chat_y; i--) {
        const char *line = ui_shell_get_line(i);
        int len = (int)strlen(line);
        int rows = len ? (len + cols - 1) / cols : 1;
        int is_user = strncmp(line, "You: ", 5) == 0;
        uint32_t fg = is_user ? T(ACCENT) : T(TEXT);

        row_y -= rows * 18 + 4;
        for (int r = 0; r < rows; r++) {
            char seg[128];
            int n = len - r * cols;
            if (n > cols) n = cols;
            if (n < 0) n = 0;
            memcpy(seg, line + r * cols, (size_t)n);
            seg[n] = 0;
            fb_draw_text(x + 16, row_y + r * 18, seg, fg);
        }
    }
    if (count == 0)
        ui_text_center(x, chat_y + chat_h / 2 - 8, w, "Say something, or type below.", T(TEXT_DIM));
    fb_restore_clip(saved);

    /* ---- Suggestion chips ---- */
    int cy = y + h - AS_INPUT_H - AS_CHIPS_H;
    for (int i = 0; i < AS_CHIPS; i++) {
        int cw = fb_text_width(g_as_chips[i]) + 24;
        int cx = x + chip_x(i);
        if (cx + cw > x + w - 8) break;
        fb_fill_rounded_rect(cx, cy, cw, 26, 13, T(BORDER));
        fb_fill_rounded_rect(cx + 1, cy + 1, cw - 2, 24, 12, T(SURFACE));
        fb_draw_text(cx + 12, cy + 5, g_as_chips[i], T(TEXT));
    }

    /* ---- Input box ---- */
    int iy = y + h - AS_INPUT_H + 4;
    int send_w = 64;
    fb_fill_rounded_rect(x + 12, iy, w - 24 - send_w - 8, 36, 6, T(INPUT));
    fb_fill_rect(x + 18, iy + 35, w - 36 - send_w - 8, 1,
                 g_wm_ctx.focused == win ? T(ACCENT) : T(BORDER));
    if (g_assistant.input_len) {
        fb_clip_t c2 = fb_get_clip();
        fb_set_clip(x + 20, iy, w - 48 - send_w - 8, 36);
        int tw = fb_text_width(g_assistant.input);
        int avail = w - 56 - send_w - 8;
        int tx = x + 22 - (tw > avail ? tw - avail : 0);     /* keep the caret visible */
        fb_draw_text(tx, iy + 10, g_assistant.input, T(TEXT));
        fb_fill_rect(tx + tw + 1, iy + 10, 1, 16, 0x004CD7F6);
        fb_restore_clip(c2);
    } else {
        char hint[64];
        snprintf(hint, sizeof(hint), "Ask %s to do anything on this PC...", assistant_name());
        fb_draw_text(x + 22, iy + 10, hint, T(TEXT_DIM));
    }
    ui_button(x + w - 12 - send_w, iy, send_w, 36, "Send", 0x004CD7F6, 0x00003640);

    /* ---- An action waiting for the user's permission ---- */
    char ask[160];
    if (ai_tools_pending(ask, sizeof(ask))) {
        int pw = w - 40 < 380 ? w - 40 : 380, ph = 130;
        int px = x + (w - pw) / 2, py = y + (h - ph) / 2;
        fb_blend_rect(x, y, w, h, 0x00000000, 110);
        fb_fill_rounded_rect(px, py, pw, ph, 8, T(WARN));
        fb_fill_rounded_rect(px + 2, py + 2, pw - 4, ph - 4, 7, T(MENU));
        fb_draw_text_bold(px + 16, py + 14, "Permission needed", T(TEXT));
        ui_text_fit(px + 16, py + 40, pw - 32, ask, T(TEXT));
        ui_button(px + pw - 196, py + ph - 44, 90, 30, "Allow", T(ACCENT), T(ACCENT_TEXT));
        ui_button(px + pw - 98, py + ph - 44, 82, 30, "Deny", T(HOVER), T(TEXT));
    }
}

void assistant_event_callback(wm_window_t *win, wm_input_event_t *event)
{
    assistant_bind_window(win);
    int x, y, w, h;
    wm_get_client(win, &x, &y, &w, &h);

    if (!assistant_enabled()) {
        int bx, by, bw, bh;
        assistant_off_layout(w, h, &bx, &by, &bw, &bh);
        if ((event->type == IE_MOUSE_DOWN && event->data.mouse.button == 1 &&
             ui_hit(event->data.mouse.x, event->data.mouse.y, bx, by, bw, bh)) ||
            (event->type == IE_KEY_DOWN && event->data.keyboard.key == WM_KEY_ENTER))
            settings_show_assistant();
        return;
    }

    char ask[160];
    if (ai_tools_pending(ask, sizeof(ask))) {           /* Allow / Deny prompt is modal */
        int pw = w - 40 < 380 ? w - 40 : 380, ph = 130, px = (w - pw) / 2, py = (h - ph) / 2;
        if (event->type == IE_MOUSE_DOWN && event->data.mouse.button == 1) {
            int mx = event->data.mouse.x, my = event->data.mouse.y;
            if (ui_hit(mx, my, px + pw - 196, py + ph - 44, 90, 30)) ai_tools_confirm(1);
            else if (ui_hit(mx, my, px + pw - 98, py + ph - 44, 82, 30)) ai_tools_confirm(0);
        } else if (event->type == IE_KEY_DOWN && event->data.keyboard.key == WM_KEY_ESC) {
            ai_tools_confirm(0);
        }
        return;
    }

    if (event->type == IE_TEXT_INPUT) {
        char ch = event->data.text.ch;
        if (ch >= 32 && ch < 127 && g_assistant.input_len < (int)sizeof(g_assistant.input) - 1) {
            g_assistant.input[g_assistant.input_len++] = ch;
            g_assistant.input[g_assistant.input_len] = 0;
        }
    } else if (event->type == IE_KEY_DOWN) {
        uint32_t key = event->data.keyboard.key;
        if (key == WM_KEY_ENTER) {
            assistant_submit();
        } else if (key == WM_KEY_BACKSPACE) {
            if (g_assistant.input_len > 0)
                g_assistant.input[--g_assistant.input_len] = 0;
        } else if (key == WM_KEY_ESC) {
            g_assistant.input[0] = 0;
            g_assistant.input_len = 0;
        }
    } else if (event->type == IE_MOUSE_DOWN && event->data.mouse.button == 1) {
        int mx = event->data.mouse.x, my = event->data.mouse.y;
        int cy = h - AS_INPUT_H - AS_CHIPS_H;

        if (my >= cy && my < cy + 26) {
            for (int i = 0; i < AS_CHIPS; i++) {
                int cw = fb_text_width(g_as_chips[i]) + 24;
                if (ui_hit(mx, my, chip_x(i), cy, cw, 26)) {
                    desktop_ask_jarvis(g_as_chips[i]);
                    return;
                }
            }
        }
        if (ui_hit(mx, my, w - 12 - 64, h - AS_INPUT_H + 4, 64, 36))
            assistant_submit();
    }
}

wm_window_t *assistant_app_open(int x, int y, int w, int h)
{
    assistant_state_t *state = assistant_state_alloc();
    if (!state) return NULL;
    memset(state, 0, sizeof(*state));
    g_assistant_current = state;

    wm_window_t *win = wm_create_window(assistant_name(), x, y, w, h, WS_DEFAULT,
                                        assistant_draw_callback,
                                        assistant_event_callback);
    if (!win) return NULL;

    win->icon = ICON_COPILOT;
    win->min_w = 340;
    win->min_h = 300;
    state->window = win;
    win->user_data = state;
    return win;
}
