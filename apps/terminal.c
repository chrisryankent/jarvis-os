/*
 * =============================================================================
 * Kryzen OS — Kryzen AI Command Console (apps/terminal.c)
 * Language: C17
 *
 * Three parts, all showing live state:
 *   Conversation stream (left)   the JARVIS transcript as chat bubbles, an
 *                                "Ask JARVIS" box, the microphone level, and
 *                                Allow / Deny when JARVIS asks permission
 *   Execution pipeline (top)     every command run here or by JARVIS, with
 *                                its host environment and how it ended
 *   Shell (bottom)               the shell (apps/shell.c): scrollback with a
 *                                coloured prompt, line editing (arrows,
 *                                Home/End, Ctrl+A/E/U/K/W, Delete), Tab
 *                                completion, history kept across sessions,
 *                                scrolling, mouse selection, copy and paste
 * Narrow windows drop the conversation, short ones the pipeline; the shell
 * pane can also be expanded to fill the window.
 * =============================================================================
 */

#include "../kernel/kernel.h"
#include "../wm/wm.h"
#include "../desktop/ui.h"
#include <string.h>
#include <stdio.h>

#define TERM_LINES      600
#define TERM_COLS_MAX   200
#define HISTORY_MAX     200
#define TERM_BG         0x00080B16
#define TERM_FG         0x00DFE6F5
#define TERM_ERR        0x00FF6B6B
#define TERM_USER       0x0046E08C
#define TERM_PATH       0x0070C8FF
#define TERM_SEL        0x00203A6A
#define TERM_OK         0x0046E08C
#define PIPE_MAX        48
#define CHAT_INPUT_MAX  160
#define HISTORY_FILE    "/kryzen/data/.jsh_history"

int  shell_execute(const char *line);
void shell_prompt(char *out, size_t n);
const char *shell_cwd(void);
int  shell_complete_command(const char *prefix, const char **out, int max);
int  shell_complete_path(const char *partial, char out[][96], int max, int *is_dir);

enum { LK_OUT = 0, LK_ERR = 1, LK_CMD = 2 };

typedef struct {
    wm_window_t *window;
    uint32_t total_lines;
    char lines[TERM_LINES][TERM_COLS_MAX + 1];
    uint8_t kind[TERM_LINES];
    uint8_t plen[TERM_LINES];   /* LK_CMD: prompt length within the line */
    int first, count, col;
    int cols;                   /* columns that fit the window          */
    int cur_kind;               /* kind of text being written now       */
    int scroll;                 /* lines scrolled back from the bottom  */

    char input[1024];               /* long apt / pip / python -c lines */
    int input_len, cursor;

    char history[HISTORY_MAX][1024];
    int history_count, history_pos;
    char saved_input[1024];

    int sel_active, sel_dragging;
    int sel_a_line, sel_a_col, sel_b_line, sel_b_col;   /* absolute line index (0 = oldest) */
    int rows_shown, top_line;   /* layout of the last frame, for mouse hits */

    /* console layout of the last frame (client coordinates) */
    int sh_x, sh_y, sh_w, sh_h;         /* shell text area */
    int chat_x, chat_y, chat_w, chat_h; /* conversation card; chat_w 0 = hidden */
    int in_x, in_y, in_w, in_h;         /* "Ask JARVIS" box */
    int exp_x, exp_y;                   /* expand / restore button of the shell pane */
    int allow_x, allow_y, deny_x;       /* permission buttons (allow_y < 0: none) */
    int shell_full;                     /* shell pane fills the window */
    int chat_focus;                     /* keys go to the Ask JARVIS box */
    int chat_scroll;                    /* messages scrolled back */
    char chat_input[CHAT_INPUT_MAX];
    int chat_len;
    int ai_next;                        /* the next command is typed by JARVIS */
    int sh_x0, sh_y0;                   /* client origin of the last frame */
} terminal_context_t;

/* One command in the execution pipeline. */
typedef struct {
    char cmd[96];
    int  rc;                            /* exit status */
    uint8_t by_ai;
    uint32_t running;                   /* PID of the program it started, 0 = finished */
    char fault[40];
} pipe_entry_t;

static struct { pipe_entry_t e[PIPE_MAX]; int count; } g_cpipe;

#define TERMINAL_WINDOW_MAX 8
static terminal_context_t g_terminal_slots[TERMINAL_WINDOW_MAX];
static terminal_context_t *g_terminal_current = &g_terminal_slots[0];
static terminal_context_t *g_terminal_exec_context;
#define g_terminal (*g_terminal_current)
#define g_term_total (g_terminal.total_lines)

static terminal_context_t *terminal_state_alloc(void)
{
    for (int i = 0; i < TERMINAL_WINDOW_MAX; i++)
        if (!g_terminal_slots[i].window || !desktop_window_is_open(g_terminal_slots[i].window))
            return &g_terminal_slots[i];
    return NULL;
}

static void terminal_bind_window(wm_window_t *win)
{
    if (win && win->user_data) g_terminal_current = (terminal_context_t *)win->user_data;
}

static void terminal_bind_active(void)
{
    if (g_terminal_exec_context) { g_terminal_current = g_terminal_exec_context; return; }
    for (int i = 0; i < TERMINAL_WINDOW_MAX; i++)
        if (g_terminal_slots[i].window == g_wm_ctx.focused) { g_terminal_current = &g_terminal_slots[i]; return; }
    int app = desktop_app_find("Terminal");
    terminal_bind_window(desktop_app_active_window(app));
}

/* ---- Output -------------------------------------------------------------- */
static char *term_line(int i)
{
    return g_terminal.lines[(g_terminal.first + i) % TERM_LINES];
}
static int term_slot(int i) { return (g_terminal.first + i) % TERM_LINES; }

static void term_newline(void)
{
    g_term_total++;
    if (g_terminal.count < TERM_LINES) g_terminal.count++;
    else g_terminal.first = (g_terminal.first + 1) % TERM_LINES;
    int s = term_slot(g_terminal.count - 1);
    g_terminal.lines[s][0] = 0;
    g_terminal.kind[s] = (uint8_t)g_terminal.cur_kind;
    g_terminal.plen[s] = 0;
    g_terminal.col = 0;
}

void terminal_app_clear(void)
{
    g_terminal.first = 0;
    g_terminal.count = 1;
    g_terminal.col = 0;
    g_terminal.lines[0][0] = 0;
    g_terminal.kind[0] = LK_OUT;
    g_terminal.scroll = 0;
    g_terminal.sel_active = 0;
}

void terminal_app_put_char(char c)
{
    int cols = g_terminal.cols > 10 ? g_terminal.cols : 100;
    if (cols > TERM_COLS_MAX) cols = TERM_COLS_MAX;
    if (c == '\n') {
        term_newline();
    } else if (c == '\t') {
        do terminal_app_put_char(' '); while (g_terminal.col % 8);
    } else if ((unsigned char)c >= 32) {
        if (g_terminal.col >= cols) term_newline();
        int s = term_slot(g_terminal.count - 1);
        if (g_terminal.col == 0) g_terminal.kind[s] = (uint8_t)g_terminal.cur_kind;
        g_terminal.lines[s][g_terminal.col++] = c;
        g_terminal.lines[s][g_terminal.col] = 0;
    }
}

void terminal_app_write(const char *text)
{
    terminal_bind_active();
    while (*text) terminal_app_put_char(*text++);
    g_terminal.scroll = 0;
    desktop_invalidate();
}

void terminal_app_write_err(const char *text)
{
    g_terminal.cur_kind = LK_ERR;
    terminal_app_write(text);
    g_terminal.cur_kind = LK_OUT;
}

/* ---- History ------------------------------------------------------------- */
static void history_push(const char *cmd, int save)
{
    /* never keep a line that carries a password */
    if (!strncmp(cmd, "passwd", 6) || !strncmp(cmd, "useradd", 7) || !strncmp(cmd, "adduser", 7)) return;
    if (!*cmd) return;
    if (g_terminal.history_count > 0 &&
        !strcmp(g_terminal.history[(g_terminal.history_count - 1) % HISTORY_MAX], cmd))
        return;
    snprintf(g_terminal.history[g_terminal.history_count % HISTORY_MAX], sizeof(g_terminal.history[0]), "%s", cmd);
    g_terminal.history_count++;
    if (save) {
        vfs_append(HISTORY_FILE, cmd, strlen(cmd));
        vfs_append(HISTORY_FILE, "\n", 1);
        if (vfs_size(HISTORY_FILE) > 64 * 1024) {        /* keep the file small: rewrite the last entries */
            static char b[HISTORY_MAX * 64];
            size_t o = 0;
            int avail = g_terminal.history_count < HISTORY_MAX ? g_terminal.history_count : HISTORY_MAX;
            for (int i = g_terminal.history_count - avail; i < g_terminal.history_count && o < sizeof(b) - 260; i++)
                o += (size_t)snprintf(b + o, sizeof(b) - o, "%s\n", g_terminal.history[i % HISTORY_MAX]);
            vfs_write_file(HISTORY_FILE, b, o);
        }
    }
}

static void history_load_file(void)
{
    static char b[64 * 1024 + 1];
    int n = vfs_read_file(HISTORY_FILE, b, sizeof(b));
    if (n <= 0) return;
    for (char *p = b; *p;) {
        char *e = strchr(p, '\n');
        if (e) *e = 0;
        history_push(p, 0);
        if (!e) break;
        p = e + 1;
    }
}

const char *terminal_history_get(int i)
{
    int avail = g_terminal.history_count < HISTORY_MAX ? g_terminal.history_count : HISTORY_MAX;
    if (i < 0 || i >= avail) return NULL;
    return g_terminal.history[(g_terminal.history_count - avail + i) % HISTORY_MAX];
}

static void set_input(const char *s)
{
    snprintf(g_terminal.input, sizeof(g_terminal.input), "%s", s);
    g_terminal.input_len = (int)strlen(g_terminal.input);
    g_terminal.cursor = g_terminal.input_len;
}

static void history_move(int dir)
{
    int avail = g_terminal.history_count < HISTORY_MAX ? g_terminal.history_count : HISTORY_MAX;
    int pos = g_terminal.history_pos + dir;
    if (pos < -1 || pos >= avail) return;
    if (g_terminal.history_pos == -1) snprintf(g_terminal.saved_input, sizeof(g_terminal.saved_input), "%s", g_terminal.input);
    g_terminal.history_pos = pos;
    if (pos == -1) set_input(g_terminal.saved_input);
    else set_input(g_terminal.history[(g_terminal.history_count - 1 - pos) % HISTORY_MAX]);
}

/* ---- Drawing ------------------------------------------------------------- */
static int sel_contains(int line, int col)
{
    if (!g_terminal.sel_active) return 0;
    int al = g_terminal.sel_a_line, ac = g_terminal.sel_a_col, bl = g_terminal.sel_b_line, bc = g_terminal.sel_b_col;
    if (al > bl || (al == bl && ac > bc)) { int t = al; al = bl; bl = t; t = ac; ac = bc; bc = t; }
    if (line < al || line > bl) return 0;
    if (line == al && col < ac) return 0;
    if (line == bl && col >= bc) return 0;
    return 1;
}

/* user@host in green, ':' and '$ ' in white, the folder in blue */
static void draw_prompt_text(int x, int y, const char *prompt, int n)
{
    int colon = -1;
    for (int i = 0; i < n; i++) if (prompt[i] == ':') { colon = i; break; }
    for (int i = 0; i < n; i++) {
        uint32_t c = i < colon ? TERM_USER : (i == colon || i >= n - 2) ? TERM_FG : TERM_PATH;
        const font_face_t *f = &g_font_faces[i < colon ? FONT_MONO_BOLD : FONT_MONO];
        (void)f;
        char s[2] = { prompt[i], 0 };
        fb_text(x + i * 8, y, s, c, i < colon ? FONT_MONO_BOLD : FONT_MONO);
    }
}

static void draw_line(int x, int y, int abs_line, const char *s, int kind, int plen)
{
    int len = (int)strlen(s);
    for (int c = 0; c < len; c++)
        if (sel_contains(abs_line, c)) fb_fill_rect(x + c * 8, y, 8, 16, TERM_SEL);
    if (kind == LK_CMD && plen > 0 && plen <= len) {
        draw_prompt_text(x, y, s, plen);
        fb_text_n(x + plen * 8, y, s + plen, -1, 0x00FFFFFF, FONT_MONO);
    } else {
        fb_draw_text_mono(x, y, s, kind == LK_ERR ? TERM_ERR : TERM_FG);
    }
}

/* The program running in the Terminal crashed: say so, instead of the
 * prompt simply coming back. Called when drawing and when JARVIS reads. */
void terminal_poll_crash(void)
{
    static uint32_t watched;
    uint32_t fgpid = user_foreground();
    if (fgpid) { watched = fgpid; return; }
    if (!watched) return;
    char why[96];
    if (proc_last_fault(watched, why, sizeof(why))) {
        char line[140];
        snprintf(line, sizeof(line), "\n%s\n", why);
        g_terminal.cur_kind = LK_ERR;
        terminal_app_write(line);
        g_terminal.cur_kind = LK_OUT;
    }
    watched = 0;
}

/* ---- Execution pipeline ---------------------------------------------------- */
static int word_in(const char *w, size_t wl, const char *const *list, size_t n)
{
    for (size_t i = 0; i < n; i++)
        if (strlen(list[i]) == wl && !strncmp(w, list[i], wl)) return 1;
    return 0;
}

/* Which host environment a command line belongs to. */
static const char *term_env(const char *cmd)
{
    static const char *const nt[] = {
        "dir", "type", "copy", "xcopy", "move", "ren", "rename", "del", "erase", "md", "rd", "cls", "findstr",
        "tasklist", "taskkill", "ipconfig", "systeminfo", "ver", "where", "reg", "regedit", "diskpart", "chkdsk",
        "setx", "runas", "logoff", "start", "notepad", "netstat", "tracert", "nslookup",
    };
    static const char *const lx[] = {
        "apt", "apt-get", "apt-cache", "dpkg", "dpkg-query", "dpkg-deb", "linux", "ls", "cat", "grep", "find",
        "rm", "cp", "mv", "mkdir", "rmdir", "touch", "chmod", "ps", "kill", "killall", "pkill", "top", "free",
        "df", "du", "uname", "ip", "ping", "curl", "wget", "sudo", "su", "useradd", "adduser", "userdel",
        "deluser", "usermod", "passwd", "id", "groups", "head", "tail", "wc", "sort", "uniq", "tee", "nano",
        "lsblk", "mount", "umount", "fsck", "lscpu", "lspci", "lsusb", "dmesg", "env", "export", "pwd", "cd",
    };
    while (*cmd == ' ') cmd++;
    if (!strncmp(cmd, "sudo ", 5)) { cmd += 5; while (*cmd == ' ') cmd++; }
    size_t l = 0;
    while (cmd[l] && cmd[l] != ' ') l++;
    if (word_in(cmd, l, nt, sizeof(nt) / sizeof(nt[0]))) return "Windows NT";
    if (word_in(cmd, l, lx, sizeof(lx) / sizeof(lx[0])) || cmd[0] == '/' || cmd[0] == '.') return "Debian Linux";
    return "Kryzen";
}

/* Records a finished (or started) command. Also used by JARVIS's run_command. */
void terminal_pipeline_note(const char *cmd, int rc, int by_ai)
{
    while (*cmd == ' ') cmd++;
    if (!*cmd) return;
    if (!strncmp(cmd, "passwd", 6) || !strncmp(cmd, "useradd", 7) || !strncmp(cmd, "adduser", 7)) {
        /* the line carries a password: keep only the command name */
        static char safe[16];
        size_t l = 0;
        while (cmd[l] && cmd[l] != ' ' && l < sizeof(safe) - 5) { safe[l] = cmd[l]; l++; }
        memcpy(safe + l, " ...", 5);
        cmd = safe;
    }
    if (g_cpipe.count == PIPE_MAX) { memmove(g_cpipe.e, g_cpipe.e + 1, sizeof(g_cpipe.e[0]) * (PIPE_MAX - 1)); g_cpipe.count--; }
    pipe_entry_t *e = &g_cpipe.e[g_cpipe.count++];
    memset(e, 0, sizeof(*e));
    snprintf(e->cmd, sizeof(e->cmd), "%s", cmd);
    e->rc = rc;
    e->by_ai = (uint8_t)(by_ai ? 1 : 0);
    e->running = by_ai ? 0 : user_foreground();
    desktop_invalidate();
}

/* A program started from the pipeline ended: record how. */
static void pipe_poll(void)
{
    uint32_t fg = user_foreground();
    for (int i = 0; i < g_cpipe.count; i++) {
        pipe_entry_t *e = &g_cpipe.e[i];
        if (!e->running || e->running == fg) continue;
        char why[96];
        if (proc_last_fault(e->running, why, sizeof(why))) {
            snprintf(e->fault, sizeof(e->fault), "%s", why);
            e->rc = 139;
        }
        e->running = 0;
    }
}

/* ---- Small drawing helpers ------------------------------------------------- */
/* Word wrap: draws (draw = 1) or only counts the lines of `text`. */
static int wrap_text(int x, int y, int max_w, const char *text, uint32_t col, int font, int line_h, int draw)
{
    int lines = 0;
    const char *p = text;
    if (!*p) return 1;
    while (*p) {
        int n = 0, last_space = -1;
        while (p[n] && p[n] != '\n') {
            if (p[n] == ' ') last_space = n;
            if (fb_text_width_n_font(p, n + 1, font) > max_w) break;
            n++;
        }
        if (p[n] && p[n] != '\n' && last_space > 0) n = last_space;
        if (n == 0 && p[0] && p[0] != '\n') n = 1;
        if (draw) fb_text_n(x, y + lines * line_h, p, n, col, font);
        lines++;
        p += n;
        while (*p == ' ') p++;
        if (*p == '\n') p++;
    }
    return lines;
}

/* Dark pane with the neon outline and a title bar. Returns the y where its
 * content starts. */
static int draw_pane(int x, int y, int w, int h, const char *title, uint32_t title_col)
{
    fb_blend_rounded_rect(x, y, w, h, 10, TERM_BG, 236);
    ui_neon_frame(x, y, w, h, 10, 1, 4);
    fb_blend_rounded_rect(x + 1, y + 1, w - 2, 30, 9, 0x00FFFFFF, 14);
    fb_neon_rounded_rect(x + 10, y + 31, w - 20, 1, 0, 1, 0, UI_NEON_CYAN, UI_NEON_VIOLET, 120);
    fb_clip_t c = fb_get_clip();
    fb_set_clip(x + 12, y + 4, w - 70, 26);
    fb_text(x + 14, y + 6, title, title_col, FONT_MEDIUM_BOLD);
    fb_restore_clip(c);
    return y + 38;
}

/* Status circle on a connector: check (done), spinner (running), ! (failed). */
static void status_node(int cx, int cy, int state)
{
    uint32_t col = state == 2 ? T(DANGER) : state == 1 ? UI_NEON_CYAN : 0x0060E0D0;
    fb_glow_circle(cx, cy, 12, 6, col, 50);
    fb_fill_circle(cx, cy, 13, 0x000A1228);
    if (state == 1) {
        int a = (int)(g_kstate.uptime_ticks * 6 % 360);
        fb_draw_arc(cx, cy, 14, 3, a, 260, UI_NEON_CYAN, 255);
    } else {
        fb_draw_arc(cx, cy, 14, 2, 0, 360, col, 230);
        glyph_draw(state == 2 ? GLYPH_CLOSE : GLYPH_CHECK, cx - 8, cy - 8, 16, col, 0);
    }
}

/* Curve from (x0,y0) to (x1,y1), leaving and arriving horizontally. */
static void connector(int x0, int y0, int x1, int y1)
{
    int px = x0, py = y0;
    for (int i = 1; i <= 20; i++) {
        int t = i * 1024 / 20, u = 1024 - t;
        /* cubic Bezier with control points half-way across */
        int64_t mx = (x0 + x1) / 2;
        int64_t bx = ((int64_t)u * u * u * x0 + 3LL * u * u * t * mx + 3LL * u * t * t * mx + (int64_t)t * t * t * x1) >> 30;
        int64_t by = ((int64_t)u * u * u * y0 + 3LL * u * u * t * y0 + 3LL * u * t * t * y1 + (int64_t)t * t * t * y1) >> 30;
        uint32_t c = i < 10 ? UI_NEON_CYAN : UI_NEON_VIOLET;
        fb_draw_line_aa(px, py, (int)bx, (int)by, 4, c, 40);
        fb_draw_line_aa(px, py, (int)bx, (int)by, 1, c, 230);
        px = (int)bx; py = (int)by;
    }
    fb_fill_circle(x1, y1, 3, UI_NEON_VIOLET);
    fb_fill_circle(x0, y0, 3, UI_NEON_CYAN);
}

/* ---- Conversation stream --------------------------------------------------- */
static void draw_chat(wm_window_t *win, int x, int y, int w, int h)
{
    fb_blend_rounded_rect(x, y, w, h, 14, 0x00080C1E, 120);
    fb_neon_rounded_rect(x, y, w, h, 14, 1, 0, 0x00C8D8FF, 0x00C8D8FF, 45);

    /* header: who answers, and what JARVIS is doing now */
    const char *st = ui_shell_get_status();
    int online = ai_host_online();
    ui_orb(x + 24, y + 22, 11, ui_shell_get_mic_level());
    fb_text(x + 44, y + 8, "Conversation Stream", 0x00F2F5FF, FONT_UI_BOLD);
    fb_text(x + 44, y + 25, online ? "Language model online" : "Built-in commands (model offline)", T(TEXT_DIM), FONT_SMALL);
    int sw = fb_text_width_font(st, FONT_SMALL) + 18;
    if (sw < w - 230) {
        fb_blend_rounded_rect(x + w - sw - 12, y + 12, sw, 20, 10, UI_NEON_CYAN, 34);
        fb_text(x + w - sw - 3, y + 15, st, UI_NEON_CYAN, FONT_SMALL);
    }

    /* permission request: it blocks JARVIS until answered */
    char ask[160];
    int msg_bottom = y + h - 92;
    g_terminal.allow_y = -1;
    if (ai_tools_pending(ask, sizeof(ask))) {
        int ph = 18 + 18 * wrap_text(0, 0, w - 40, ask, 0, FONT_UI, 18, 0) + 40;
        int py = msg_bottom - ph;
        fb_blend_rounded_rect(x + 10, py, w - 20, ph - 6, 10, 0x00402808, 200);
        fb_neon_rounded_rect(x + 10, py, w - 20, ph - 6, 10, 1, 0, T(WARN), T(WARN), 200);
        wrap_text(x + 22, py + 10, w - 44, ask, 0x00FFF2D8, FONT_UI, 18, 1);
        g_terminal.allow_x = x + w - 190; g_terminal.deny_x = x + w - 100; g_terminal.allow_y = py + ph - 38;
        fb_fill_rounded_rect(g_terminal.allow_x, g_terminal.allow_y, 80, 26, 13, 0x0038B6FF);
        fb_text(g_terminal.allow_x + 22, g_terminal.allow_y + 5, "Allow", 0x00FFFFFF, FONT_UI_BOLD);
        fb_blend_rounded_rect(g_terminal.deny_x, g_terminal.allow_y, 80, 26, 13, 0x00FFFFFF, 40);
        fb_text(g_terminal.deny_x + 24, g_terminal.allow_y + 5, "Deny", 0x00FFFFFF, FONT_UI);
        msg_bottom = py - 4;
    }

    /* messages, newest at the bottom: yours on the right, JARVIS's on the left */
    fb_clip_t saved = fb_get_clip();
    fb_set_clip(x + 2, y + 44, w - 4, msg_bottom - (y + 44));
    int count = ui_shell_line_count();
    int bubble_w = w * 74 / 100;
    int by = msg_bottom;
    int last = count - 1 - g_terminal.chat_scroll;
    if (last < -1) last = -1;
    for (int i = last; i >= 0 && by > y + 44; i--) {
        const char *line = ui_shell_get_line(i);
        int mine = !strncmp(line, "You: ", 5);
        const char *text = mine ? line + 5 : line;
        if (mine) {
            int lines = wrap_text(0, 0, bubble_w - 28, text, 0, FONT_MEDIUM, 20, 0);
            int bh = lines * 20 + 18;
            int tw = lines == 1 ? fb_text_width_font(text, FONT_MEDIUM) + 28 : bubble_w;
            by -= bh + 10;
            int bx = x + w - 14 - tw;
            fb_blend_rounded_rect(bx, by, tw, bh, 12, 0x00B8C8F0, 40);
            fb_neon_rounded_rect(bx, by, tw, bh, 12, 1, 0, 0x00C8D8FF, 0x00C8D8FF, 60);
            wrap_text(bx + 14, by + 9, tw - 28, text, 0x00F2F5FF, FONT_MEDIUM, 20, 1);
        } else {
            int lines = wrap_text(0, 0, w - 44, text, 0, FONT_MEDIUM, 20, 0);
            int prev_mine = i == 0 || !strncmp(ui_shell_get_line(i - 1), "You: ", 5);
            int head = prev_mine ? 24 : 0;
            by -= lines * 20 + head + 10;
            if (head) fb_text(x + 18, by, assistant_name(), UI_NEON_CYAN, FONT_MEDIUM_BOLD);
            wrap_text(x + 18, by + head, w - 44, text, 0x00E8ECF8, FONT_MEDIUM, 20, 1);
        }
    }
    if (count == 0) {
        char hint[160];
        snprintf(hint, sizeof(hint), "Say something to %s, or type below. Commands %s runs show up in the pipeline.",
                 assistant_name(), assistant_name());
        wrap_text(x + 24, y + h / 2 - 40, w - 48, hint, T(TEXT_DIM), FONT_UI, 18, 1);
    }
    fb_restore_clip(saved);

    /* live microphone level, then the Ask JARVIS box */
    int level = ui_shell_get_mic_level();
    static const uint8_t shape[9] = { 30, 55, 80, 100, 70, 100, 80, 55, 30 };
    for (int i = 0; i < 9; i++) {
        int amp = 2 + (12 * shape[i] / 100) * (10 + level) / 110;
        int bx = x + w / 2 - 24 + i * 6;
        fb_draw_line_aa(bx, y + h - 76 - amp, bx, y + h - 76 + amp, 2, i < 4 ? UI_NEON_CYAN : UI_NEON_VIOLET, 230);
    }
    int ix = x + 12, iy = y + h - 54, iw = w - 24, ih = 40;
    g_terminal.in_x = ix; g_terminal.in_y = iy; g_terminal.in_w = iw; g_terminal.in_h = ih;
    int focused = g_wm_ctx.focused == win && g_terminal.chat_focus;
    fb_blend_rounded_rect(ix, iy, iw, ih, ih / 2, 0x00B8C4E8, 34);
    if (focused) ui_neon_frame(ix, iy, iw, ih, ih / 2, 1, 3);
    else fb_neon_rounded_rect(ix, iy, iw, ih, ih / 2, 1, 0, 0x00C8D8FF, 0x00C8D8FF, 60);
    fb_clip_t c2 = fb_get_clip();
    fb_set_clip(ix + 14, iy, iw - 60, ih);
    if (g_terminal.chat_len) {
        int tw = fb_text_width_font(g_terminal.chat_input, FONT_MEDIUM);
        int avail = iw - 70;
        int tx = ix + 18 - (tw > avail ? tw - avail : 0);
        fb_text(tx, iy + 10, g_terminal.chat_input, 0x00FFFFFF, FONT_MEDIUM);
        if (focused) fb_fill_rect(tx + tw + 1, iy + 11, 1, 18, 0x00FFFFFF);
    } else {
        char ph[64];
        snprintf(ph, sizeof(ph), focused ? "Ask %s... (Enter to send)" : "Click here to ask %s", assistant_name());
        fb_text(ix + 18, iy + 10, ph, 0x007C87A8, FONT_MEDIUM);
        if (focused) fb_fill_rect(ix + 17, iy + 11, 1, 18, 0x00FFFFFF);
    }
    fb_restore_clip(c2);
    glyph_draw(GLYPH_ARROW_RIGHT, ix + iw - 34, iy + 10, 20, g_terminal.chat_len ? UI_NEON_CYAN : 0x007C87A8, 0);
}

/* ---- Execution pipeline pane ------------------------------------------------ */
static void draw_pipeline(int x, int y, int w, int h)
{
    char title[140];
    pipe_poll();
    const pipe_entry_t *last = g_cpipe.count ? &g_cpipe.e[g_cpipe.count - 1] : NULL;
    if (last) snprintf(title, sizeof(title), "%s Pipeline: %s", term_env(last->cmd), last->cmd);
    else snprintf(title, sizeof(title), "Execution Pipeline");
    int cy = draw_pane(x, y, w, h, title, 0x00F2F5FF);
    int rows = (y + h - 8 - cy) / 22;
    if (rows < 1) return;
    if (!g_cpipe.count) {
        fb_text(x + 16, cy + 4, assistant_enabled() ? "Commands you or the AI run appear here,"
                                                    : "Commands you run appear here,", T(TEXT_DIM), FONT_UI);
        fb_text(x + 16, cy + 24, "with their environment and how they ended.", T(TEXT_DIM), FONT_UI);
        return;
    }
    int first = g_cpipe.count - rows;
    if (first < 0) first = 0;
    fb_clip_t c = fb_get_clip();
    fb_set_clip(x + 4, cy, w - 8, y + h - 6 - cy);
    for (int i = first; i < g_cpipe.count; i++, cy += 22) {
        const pipe_entry_t *e = &g_cpipe.e[i];
        char status[48];
        uint32_t scol;
        if (e->running) { snprintf(status, sizeof(status), "[RUNNING]"); scol = UI_NEON_CYAN; }
        else if (e->fault[0]) { snprintf(status, sizeof(status), "[CRASHED]"); scol = T(DANGER); }
        else if (e->rc == 0) { snprintf(status, sizeof(status), "[DONE]"); scol = TERM_OK; }
        else { snprintf(status, sizeof(status), "[EXIT %d]", e->rc); scol = T(DANGER); }
        int sw = (int)strlen(status) * 8;
        if (e->running) fb_draw_arc(x + 23, cy + 9, 7, 2, (int)(g_kstate.uptime_ticks * 6 % 360), 250, UI_NEON_CYAN, 255);
        else glyph_draw(e->rc == 0 && !e->fault[0] ? GLYPH_CHECK : GLYPH_CLOSE, x + 14, cy, 18, scol, 0);
        int tx = x + 40;
        const char *env = term_env(e->cmd);
        char tag[24];
        snprintf(tag, sizeof(tag), "%s%s", e->by_ai ? "AI \x80 " : "", !strcmp(env, "Windows NT") ? "NT" : !strcmp(env, "Debian Linux") ? "Linux" : "Kryzen");
        int tgw = fb_text_width_font(tag, FONT_SMALL) + 12;
        fb_blend_rounded_rect(tx, cy + 1, tgw, 17, 8, e->by_ai ? UI_NEON_VIOLET : 0x00FFFFFF, e->by_ai ? 60 : 26);
        fb_text(tx + 6, cy + 3, tag, e->by_ai ? 0x00E8DEFF : T(TEXT_DIM), FONT_SMALL);
        tx += tgw + 8;
        int avail = x + w - 20 - sw - 10 - tx;
        char shown[96];
        snprintf(shown, sizeof(shown), "%s", e->cmd);
        int n = (int)strlen(shown);
        while (n > 3 && (int)n * 8 > avail) n--;
        if (n < (int)strlen(shown) && n > 3) { shown[n - 2] = '.'; shown[n - 1] = '.'; shown[n] = 0; }
        fb_draw_text_mono(tx, cy + 1, shown, 0x00F2F5FF);
        fb_draw_text_mono(x + w - 16 - sw, cy + 1, status, scol);
    }
    fb_restore_clip(c);
}

/* ---- Shell pane --------------------------------------------------------------- */
static void draw_shell(wm_window_t *win, int x, int y, int w, int h)
{
    char title[160];
    const char *env = g_cpipe.count ? term_env(g_cpipe.e[g_cpipe.count - 1].cmd) : "Kryzen";
    snprintf(title, sizeof(title), "%s Shell: %s", env, shell_cwd());
    int top_y = draw_pane(x, y, w, h, title, 0x00F2F5FF);
    /* expand / restore */
    g_terminal.exp_x = x + w - 34; g_terminal.exp_y = y + 4;
    if (g_terminal.shell_full) {
        fb_neon_rounded_rect(x + w - 26, y + 13, 9, 9, 2, 1, 0, 0x00C8D8FF, 0x00C8D8FF, 255);
        fb_neon_rounded_rect(x + w - 23, y + 10, 9, 9, 2, 1, 0, 0x00C8D8FF, 0x00C8D8FF, 160);
    } else {
        fb_neon_rounded_rect(x + w - 26, y + 10, 12, 12, 2, 1, 0, 0x00C8D8FF, 0x00C8D8FF, 255);
    }

    int tx = x + 6, ty = top_y - 4, tw = w - 12, th = y + h - 6 - ty;
    g_terminal.sh_x = tx - g_terminal.sh_x0; g_terminal.sh_y = ty - g_terminal.sh_y0;
    g_terminal.sh_w = tw; g_terminal.sh_h = th;
    fb_clip_t saved = fb_get_clip();
    fb_set_clip(tx, ty, tw, th);

    g_terminal.cols = (tw - 24) / 8;
    if (g_terminal.cols > TERM_COLS_MAX) g_terminal.cols = TERM_COLS_MAX;
    if (g_terminal.cols < 10) g_terminal.cols = 10;
    int rows = (th - 12) / 16;
    if (rows < 2) rows = 2;

    uint32_t fgpid = user_foreground();
    terminal_poll_crash();
    int out_lines = g_terminal.count;
    if (term_line(out_lines - 1)[0] == 0 || fgpid) out_lines--;

    /* the input row counts as one more row at the bottom */
    int total = out_lines + 1;
    int max_scroll = total - rows;
    if (max_scroll < 0) max_scroll = 0;
    if (g_terminal.scroll > max_scroll) g_terminal.scroll = max_scroll;
    int top = total - rows - g_terminal.scroll;
    if (top < 0) top = 0;
    g_terminal.top_line = top;
    g_terminal.rows_shown = rows;

    int ly = ty + 6;
    for (int i = top; i < out_lines && ly + 16 <= ty + th; i++, ly += 16)
        draw_line(tx + 8, ly, i, term_line(i), g_terminal.kind[term_slot(i)], g_terminal.plen[term_slot(i)]);

    if (out_lines >= top && ly + 16 <= ty + th) {
        /* input row: the shell prompt, or a running program's last line */
        int px;
        if (fgpid) {
            const char *lead = term_line(g_terminal.count - 1);
            fb_draw_text_mono(tx + 8, ly, lead, TERM_FG);
            px = tx + 8 + (int)strlen(lead) * 8;
        } else {
            char prompt[200];
            shell_prompt(prompt, sizeof(prompt));
            int pl = (int)strlen(prompt);
            draw_prompt_text(tx + 8, ly, prompt, pl);
            px = tx + 8 + pl * 8;
        }
        fb_text_n(px, ly, g_terminal.input, -1, 0x00FFFFFF, FONT_MONO);
        int focused = g_wm_ctx.focused == win && !g_terminal.chat_focus;
        int cxp = px + g_terminal.cursor * 8;
        if (focused && (g_kstate.uptime_ticks / 50) % 2 == 0) {
            fb_fill_rect(cxp, ly, 8, 16, TERM_FG);
            if (g_terminal.cursor < g_terminal.input_len) fb_draw_char(cxp, ly, g_terminal.input[g_terminal.cursor], TERM_BG);
        } else if (!focused) fb_draw_rect(cxp, ly, 8, 16, 0x00707890);
    }

    /* scrollbar while scrolled back */
    if (max_scroll > 0) {
        int track = th - 8, thumb = track * rows / total;
        if (thumb < 20) thumb = 20;
        int pos = (track - thumb) * (max_scroll - g_terminal.scroll) / max_scroll;
        fb_fill_rounded_rect(tx + tw - 7, ty + 4 + pos, 4, thumb, 2, g_terminal.scroll ? 0x00808CB0 : 0x00404A68);
    }
    fb_restore_clip(saved);
}

void terminal_app_draw_callback(wm_window_t *win, uint32_t *framebuffer)
{
    (void)framebuffer;
    terminal_bind_window(win);
    int x, y, w, h;
    wm_get_client(win, &x, &y, &w, &h);
    g_terminal.sh_x0 = x; g_terminal.sh_y0 = y;
    ui_glass_tinted(x, y, w, h, 0, 0x00141830, 175);

    int pad = 14;
    int show_chat = w >= 760 && !g_terminal.shell_full && assistant_enabled();   /* AI off: shell only */
    int chat_w = show_chat ? w * 40 / 100 : 0;
    int conn_w = show_chat ? 70 : 0;
    int rx = x + pad + (show_chat ? chat_w + conn_w : 0);
    int rw = x + w - pad - rx;
    int show_pipe = h >= 360 && !g_terminal.shell_full;
    int pipe_h = 0;
    if (show_pipe) {
        pipe_h = h * 36 / 100;
        if (pipe_h < 120) pipe_h = 120;
        if (pipe_h > 230) pipe_h = 230;
    }
    int py = y + pad, sy = py + (show_pipe ? pipe_h + 16 : 0);
    int sh = y + h - pad - sy;
    if (!show_chat && g_terminal.chat_focus) g_terminal.chat_focus = 0;

    g_terminal.chat_w = 0;
    if (show_chat) {
        int cx = x + pad, cy = y + pad, ch = h - 2 * pad;
        g_terminal.chat_x = cx - x; g_terminal.chat_y = cy - y; g_terminal.chat_w = chat_w; g_terminal.chat_h = ch;
        draw_chat(win, cx, cy, chat_w, ch);
        /* connectors: the conversation drives both panes */
        int sx0 = cx + chat_w, sy0 = cy + ch * 55 / 100;
        int state_pipe = 0, state_shell = user_foreground() ? 1 : 0;
        if (g_cpipe.count) {
            const pipe_entry_t *e = &g_cpipe.e[g_cpipe.count - 1];
            state_pipe = e->running ? 1 : (e->rc || e->fault[0]) ? 2 : 0;
        }
        if (show_pipe) {
            connector(sx0, sy0, rx, py + pipe_h / 2);
            status_node(sx0 + conn_w / 2, (sy0 + py + pipe_h / 2) / 2, state_pipe);
        }
        connector(sx0, sy0, rx, sy + sh / 2);
        status_node(sx0 + conn_w / 2, (sy0 + sy + sh / 2) / 2, state_shell);
    }
    if (show_pipe) draw_pipeline(rx, py, rw, pipe_h);
    draw_shell(win, rx, sy, rw, sh);
}

/* ---- Running a line -------------------------------------------------------- */
static void term_echo_command(const char *cmd)
{
    char prompt[200];
    shell_prompt(prompt, sizeof(prompt));
    if (term_line(g_terminal.count - 1)[0] != 0) term_newline();
    g_terminal.cur_kind = LK_CMD;
    int s = term_slot(g_terminal.count - 1);
    g_terminal.kind[s] = LK_CMD;
    g_terminal.plen[s] = (uint8_t)strlen(prompt);
    terminal_app_write(prompt);
    terminal_app_write(cmd);
    g_terminal.cur_kind = LK_OUT;
    terminal_app_write("\n");
}

void terminal_app_execute_command(const char *cmd)
{
    terminal_bind_active();
    while (*cmd == ' ') cmd++;
    if (!*cmd) return;
    history_push(cmd, 1);
    int by_ai = g_terminal.ai_next;
    g_terminal.ai_next = 0;
    terminal_context_t *previous = g_terminal_exec_context;
    g_terminal_exec_context = g_terminal_current;
    int rc = shell_execute(cmd);
    g_terminal_exec_context = previous;
    terminal_pipeline_note(cmd, rc, by_ai);
}

/* A console application chosen from Start or search (Terminal=true in its
 * .desktop file: htop, vim, python3): the Terminal opens and runs it as if
 * it had been typed, so its prompt, input and Ctrl+C all work there. When a
 * program already holds another Terminal, this command gets a separate
 * window and shell context. */
int shell_run_in_terminal(const char *command)
{
    if (!command || !*command) return -1;
    int t = desktop_app_find("Terminal");
    if (t < 0) return -1;
    wm_window_t *w = desktop_app_launch_new(t);
    if (!w) return -1;
    terminal_bind_window(w);
    wm_set_focused(w);
    static char cmd[1024];
    snprintf(cmd, sizeof(cmd), "%s", command);
    term_echo_command(cmd);
    terminal_app_execute_command(cmd);
    desktop_invalidate();
    return 0;
}

/* ---- Tab completion ------------------------------------------------------- */
static void term_complete(void)
{
    /* the word under the cursor */
    int ws = g_terminal.cursor;
    while (ws > 0 && g_terminal.input[ws - 1] != ' ') ws--;
    char word[128];
    int wl = g_terminal.cursor - ws;
    if (wl >= (int)sizeof(word)) return;
    memcpy(word, g_terminal.input + ws, (size_t)wl);
    word[wl] = 0;
    int first_word = 1;
    for (int i = 0; i < ws; i++) if (g_terminal.input[i] != ' ') first_word = 0;

    static char names[64][96];
    static int dirs[64];
    int n = 0;
    if (first_word && !strchr(word, '/') && word[0] != '.' && word[0] != '~') {
        const char *c[64];
        n = shell_complete_command(word, c, 64);
        for (int i = 0; i < n; i++) { snprintf(names[i], 96, "%s", c[i]); dirs[i] = 0; }
    }
    int path_mode = n == 0;
    if (path_mode) n = shell_complete_path(word, names, 64, dirs);
    if (!n) return;

    const char *slash = strrchr(word, '/');
    int stem_off = slash ? (int)(slash - word + 1) : 0;
    /* longest common prefix */
    int common = (int)strlen(names[0]);
    for (int i = 1; i < n; i++) {
        int k = 0;
        while (k < common && names[i][k] && (names[i][k] | 32) == (names[0][k] | 32)) k++;
        common = k;
    }
    if (n > 1 && common <= wl - stem_off) {
        /* nothing more to add: list the choices */
        term_echo_command(g_terminal.input);
        for (int i = 0; i < n; i++) {
            char item[110];
            snprintf(item, sizeof(item), "%s%s  ", names[i], dirs[i] ? "/" : "");
            terminal_app_write(item);
        }
        terminal_app_write("\n");
        return;
    }
    char repl[160];
    snprintf(repl, sizeof(repl), "%.*s%.*s%s", stem_off, word, common, names[0],
             n == 1 ? (path_mode && dirs[0] ? "/" : " ") : "");
    char rest[256];
    snprintf(rest, sizeof(rest), "%s", g_terminal.input + g_terminal.cursor);
    char out[256];
    snprintf(out, sizeof(out), "%.*s%s%s", ws, g_terminal.input, repl, rest);
    int newcur = ws + (int)strlen(repl);
    set_input(out);
    g_terminal.cursor = newcur > g_terminal.input_len ? g_terminal.input_len : newcur;
}

/* ---- Editing helpers -------------------------------------------------------- */
static void insert_text(const char *s)
{
    for (; *s; s++) {
        char ch = *s;
        if ((unsigned char)ch < 32 || g_terminal.input_len >= (int)sizeof(g_terminal.input) - 1) continue;
        memmove(g_terminal.input + g_terminal.cursor + 1, g_terminal.input + g_terminal.cursor,
                (size_t)(g_terminal.input_len - g_terminal.cursor + 1));
        g_terminal.input[g_terminal.cursor++] = ch;
        g_terminal.input_len++;
    }
}

static void delete_range(int a, int b)
{
    if (a < 0) a = 0;
    if (b > g_terminal.input_len) b = g_terminal.input_len;
    if (b <= a) return;
    memmove(g_terminal.input + a, g_terminal.input + b, (size_t)(g_terminal.input_len - b + 1));
    g_terminal.input_len -= b - a;
    g_terminal.cursor = a;
}

static void copy_selection(void)
{
    if (!g_terminal.sel_active) return;
    static char buf[32768];
    size_t o = 0;
    int al = g_terminal.sel_a_line, ac = g_terminal.sel_a_col, bl = g_terminal.sel_b_line, bc = g_terminal.sel_b_col;
    if (al > bl || (al == bl && ac > bc)) { int t = al; al = bl; bl = t; t = ac; ac = bc; bc = t; }
    for (int l = al; l <= bl && l < g_terminal.count; l++) {
        const char *s = term_line(l);
        int len = (int)strlen(s);
        int from = l == al ? ac : 0, to = l == bl ? bc : len;
        if (to > len) to = len;
        for (int c = from; c < to && o < sizeof(buf) - 2; c++) buf[o++] = s[c];
        if (l != bl && o < sizeof(buf) - 2) buf[o++] = '\n';
    }
    clipboard_set(buf, o);
    notification_show("Terminal", "Copied to the clipboard.", NOTIF_INFO, 1500);
}

static void paste_clipboard(void)
{
    size_t len;
    const char *c = clipboard_get(&len);
    static char line[1024];
    size_t k = 0;
    for (size_t i = 0; i < len; i++) {
        if (c[i] == '\n') {                     /* multi-line paste: run each full line */
            line[k] = 0;
            insert_text(line);
            k = 0;
            static char cmd[1024];
            snprintf(cmd, sizeof(cmd), "%s", g_terminal.input);
            term_echo_command(cmd);
            set_input("");
            terminal_app_execute_command(cmd);
            continue;
        }
        if (c[i] == '\r') continue;
        if (k < sizeof(line) - 1) line[k++] = c[i];
    }
    line[k] = 0;
    insert_text(line);
}

/* ---- Events -------------------------------------------------------------- */
static void mouse_to_cell(int mx, int my, int *line, int *col)
{
    int row = (my - g_terminal.sh_y - 6) / 16;
    if (row < 0) row = 0;
    *line = g_terminal.top_line + row;
    if (*line >= g_terminal.count) *line = g_terminal.count - 1;
    *col = (mx - g_terminal.sh_x - 8 + 4) / 8;
    if (*col < 0) *col = 0;
}

static int in_chat(int mx, int my)
{
    return g_terminal.chat_w && ui_hit(mx, my, g_terminal.chat_x, g_terminal.chat_y, g_terminal.chat_w, g_terminal.chat_h);
}

static void chat_send(void)
{
    if (!g_terminal.chat_len) return;
    static ipc_message_t msg;                   /* 4 KB payload: keep it off the stack */
    memset(&msg, 0, sizeof(msg));
    msg.type = IPC_VOICE_INPUT;
    size_t len = (size_t)g_terminal.chat_len;
    if (len >= sizeof(msg.payload)) len = sizeof(msg.payload) - 1;
    memcpy(msg.payload, g_terminal.chat_input, len);
    msg.payload_len = len;
    ipc_send(&msg);
    g_terminal.chat_input[0] = 0;
    g_terminal.chat_len = 0;
    g_terminal.chat_scroll = 0;
}

/* Keys while the Ask JARVIS box has focus. */
static void chat_key(uint32_t key, char ch)
{
    if (ch >= 32 && ch < 127) {
        if (g_terminal.chat_len < CHAT_INPUT_MAX - 1) {
            g_terminal.chat_input[g_terminal.chat_len++] = ch;
            g_terminal.chat_input[g_terminal.chat_len] = 0;
        }
    } else if (key == WM_KEY_BACKSPACE) {
        if (g_terminal.chat_len) g_terminal.chat_input[--g_terminal.chat_len] = 0;
    } else if (key == WM_KEY_ENTER) {
        chat_send();
    } else if (key == WM_KEY_ESC) {
        g_terminal.chat_input[0] = 0;
        g_terminal.chat_len = 0;
    } else if (key == WM_KEY_TAB) {
        g_terminal.chat_focus = 0;              /* Tab: back to the shell */
    }
    desktop_invalidate();
}

void terminal_app_event_callback(wm_window_t *win, wm_input_event_t *event)
{
    terminal_bind_window(win);
    switch (event->type) {
    case IE_MOUSE_WHEEL:
        if (in_chat(event->data.mouse.x, event->data.mouse.y)) {
            g_terminal.chat_scroll += event->data.mouse.button > 0 ? 1 : -1;
            if (g_terminal.chat_scroll < 0) g_terminal.chat_scroll = 0;
            if (g_terminal.chat_scroll > ui_shell_line_count() - 1) g_terminal.chat_scroll = ui_shell_line_count() - 1;
            if (g_terminal.chat_scroll < 0) g_terminal.chat_scroll = 0;
            desktop_invalidate();
            return;
        }
        g_terminal.scroll += event->data.mouse.button > 0 ? 3 : -3;
        if (g_terminal.scroll < 0) g_terminal.scroll = 0;
        desktop_invalidate();
        return;
    case IE_MOUSE_DOWN: {
        int mx = event->data.mouse.x, my = event->data.mouse.y;
        if (event->data.mouse.button == 1 && g_terminal.allow_y >= 0 && my >= g_terminal.allow_y && my < g_terminal.allow_y + 26) {
            int ax = g_terminal.allow_x - g_terminal.sh_x0, dx = g_terminal.deny_x - g_terminal.sh_x0;
            int ay = g_terminal.allow_y - g_terminal.sh_y0;
            (void)ay;
            if (mx >= ax && mx < ax + 80) { ai_tools_confirm(1); return; }
            if (mx >= dx && mx < dx + 80) { ai_tools_confirm(0); return; }
        }
        if (event->data.mouse.button == 1 &&
            ui_hit(mx, my, g_terminal.exp_x - g_terminal.sh_x0, g_terminal.exp_y - g_terminal.sh_y0, 30, 26)) {
            g_terminal.shell_full = !g_terminal.shell_full;
            desktop_invalidate();
            return;
        }
        if (in_chat(mx, my)) {
            g_terminal.chat_focus = 1;
            if (event->data.mouse.button == 1 &&
                ui_hit(mx, my, g_terminal.in_x - g_terminal.sh_x0 + g_terminal.in_w - 44, g_terminal.in_y - g_terminal.sh_y0, 44, g_terminal.in_h))
                chat_send();
            desktop_invalidate();
            return;
        }
        g_terminal.chat_focus = 0;
    }
        if (event->data.mouse.button == 2) {           /* right-click: copy, or paste */
            if (g_terminal.sel_active) { copy_selection(); g_terminal.sel_active = 0; }
            else paste_clipboard();
            return;
        }
        if (event->data.mouse.button != 1) return;
        mouse_to_cell(event->data.mouse.x, event->data.mouse.y, &g_terminal.sel_a_line, &g_terminal.sel_a_col);
        g_terminal.sel_b_line = g_terminal.sel_a_line;
        g_terminal.sel_b_col = g_terminal.sel_a_col;
        g_terminal.sel_active = 0;
        g_terminal.sel_dragging = 1;
        return;
    case IE_MOUSE_MOVE:
        if (!g_terminal.sel_dragging) return;
        mouse_to_cell(event->data.mouse.x, event->data.mouse.y, &g_terminal.sel_b_line, &g_terminal.sel_b_col);
        g_terminal.sel_active = g_terminal.sel_b_line != g_terminal.sel_a_line || g_terminal.sel_b_col != g_terminal.sel_a_col;
        desktop_invalidate();
        return;
    case IE_MOUSE_UP:
        g_terminal.sel_dragging = 0;
        return;
    case IE_TEXT_INPUT: {
        char ch = event->data.text.ch;
        if (g_terminal.chat_focus) { chat_key(0, ch); return; }
        if (ch >= 32 && ch < 127) {
            char s[2] = { ch, 0 };
            insert_text(s);
            g_terminal.scroll = 0;
        }
        return;
    }
    case IE_KEY_DOWN:
        break;
    default:
        return;
    }

    uint32_t key = event->data.keyboard.key;
    int mods = event->data.keyboard.mods;
    int ctrl = (mods & KMOD_CTRL) != 0;
    char lk = (key >= 'A' && key <= 'Z') ? (char)(key + 32) : (char)key;

    if (ctrl && lk == 'j' && g_terminal.chat_w) {       /* Ctrl+J: talk to JARVIS / back to the shell */
        g_terminal.chat_focus = !g_terminal.chat_focus;
        desktop_invalidate();
        return;
    }
    if (g_terminal.chat_focus) {
        if (key < 0x100 && key >= 32) return;           /* the character arrives as text input */
        chat_key(key, 0);
        return;
    }

    /* copy / paste work in every mode */
    if (ctrl && (mods & KMOD_SHIFT) && lk == 'c') { copy_selection(); return; }
    if (ctrl && lk == 'v') { paste_clipboard(); return; }

    /* A program started with 'run' owns the keyboard until it ends. */
    uint32_t fg = user_foreground();
    if (fg) {
        if (key == WM_KEY_ENTER) {
            terminal_app_write(g_terminal.input);
            terminal_app_write("\n");
            user_stdin_push(g_terminal.input, (size_t)g_terminal.input_len);
            user_stdin_push("\n", 1);
            set_input("");
        } else if (key == WM_KEY_BACKSPACE) {
            if (g_terminal.cursor > 0) delete_range(g_terminal.cursor - 1, g_terminal.cursor);
        } else if (ctrl && lk == 'c') {
            proc_kill(fg);
            user_set_foreground(0);
            set_input("");
            terminal_app_write("^C\n");
        }
        return;
    }

    if (key == WM_KEY_ENTER) g_terminal.sel_active = 0;
    switch (key) {
    case WM_KEY_ENTER: {
        static char cmd[1024];                  /* the whole input line (it holds 1024) */
        snprintf(cmd, sizeof(cmd), "%s", g_terminal.input);
        term_echo_command(cmd);
        set_input("");
        g_terminal.history_pos = -1;
        g_terminal.scroll = 0;
        terminal_app_execute_command(cmd);
        return;
    }
    case WM_KEY_BACKSPACE:
        if (ctrl) { int a = g_terminal.cursor; while (a > 0 && g_terminal.input[a - 1] == ' ') a--; while (a > 0 && g_terminal.input[a - 1] != ' ') a--; delete_range(a, g_terminal.cursor); }
        else if (g_terminal.cursor > 0) delete_range(g_terminal.cursor - 1, g_terminal.cursor);
        return;
    case WM_KEY_DELETE: if (g_terminal.cursor < g_terminal.input_len) delete_range(g_terminal.cursor, g_terminal.cursor + 1); return;
    case WM_KEY_LEFT:
        if (ctrl) { while (g_terminal.cursor > 0 && g_terminal.input[g_terminal.cursor - 1] == ' ') g_terminal.cursor--; while (g_terminal.cursor > 0 && g_terminal.input[g_terminal.cursor - 1] != ' ') g_terminal.cursor--; }
        else if (g_terminal.cursor > 0) g_terminal.cursor--;
        return;
    case WM_KEY_RIGHT:
        if (ctrl) { while (g_terminal.cursor < g_terminal.input_len && g_terminal.input[g_terminal.cursor] != ' ') g_terminal.cursor++; while (g_terminal.cursor < g_terminal.input_len && g_terminal.input[g_terminal.cursor] == ' ') g_terminal.cursor++; }
        else if (g_terminal.cursor < g_terminal.input_len) g_terminal.cursor++;
        return;
    case WM_KEY_HOME: g_terminal.cursor = 0; return;
    case WM_KEY_END: g_terminal.cursor = g_terminal.input_len; return;
    case WM_KEY_UP:
        if (mods & KMOD_SHIFT) { g_terminal.scroll++; return; }
        history_move(1); return;
    case WM_KEY_DOWN:
        if (mods & KMOD_SHIFT) { if (g_terminal.scroll > 0) g_terminal.scroll--; return; }
        history_move(-1); return;
    case WM_KEY_PGUP: g_terminal.scroll += g_terminal.rows_shown - 2; return;
    case WM_KEY_PGDN: g_terminal.scroll -= g_terminal.rows_shown - 2; if (g_terminal.scroll < 0) g_terminal.scroll = 0; return;
    case WM_KEY_TAB: term_complete(); return;
    case WM_KEY_ESC: set_input(""); g_terminal.history_pos = -1; return;
    default: break;
    }
    if (!ctrl) return;
    switch (lk) {
    case 'l': terminal_app_clear(); break;
    case 'a': g_terminal.cursor = 0; break;
    case 'e': g_terminal.cursor = g_terminal.input_len; break;
    case 'u': delete_range(0, g_terminal.cursor); break;
    case 'k': delete_range(g_terminal.cursor, g_terminal.input_len); break;
    case 'w': { int a = g_terminal.cursor; while (a > 0 && g_terminal.input[a - 1] == ' ') a--; while (a > 0 && g_terminal.input[a - 1] != ' ') a--; delete_range(a, g_terminal.cursor); break; }
    case 'c':
        if (g_terminal.sel_active) { copy_selection(); break; }
        term_echo_command(g_terminal.input);
        terminal_app_write("^C\n");
        set_input("");
        break;
    default: break;
    }
}

/* ---- Public API ---------------------------------------------------------- */
wm_window_t *terminal_app_open(int x, int y, int w, int h)
{
    terminal_context_t *state = terminal_state_alloc();
    if (!state) return NULL;
    memset(state, 0, sizeof(*state));
    g_terminal_current = state;
    terminal_app_clear();
    g_terminal.history_pos = -1;
    {   /* the shell pane's width, as the first frame will lay it out */
        int cw = w - 2 - 28;
        if (w >= 760) cw -= w * 40 / 100 + 70;
        g_terminal.cols = (cw - 12 - 24) / 8;
        if (g_terminal.cols < 10) g_terminal.cols = 10;
    }
    history_load_file();

    wm_window_t *win = wm_create_window(assistant_enabled() ? "Kryzen AI Command Console" : "Kryzen Terminal", x, y, w, h, WS_DEFAULT,
                                        terminal_app_draw_callback,
                                        terminal_app_event_callback);
    if (!win) return NULL;

    win->icon = ICON_START;
    state->window = win;
    win->user_data = state;
    g_terminal.allow_y = -1;

    /* Only facts: what this shell is and what it can run right now. */
    char banner[600], ai_line[160];
    if (assistant_enabled())
        snprintf(ai_line, sizeof(ai_line), "%s (AI): %s. Ctrl+J switches between the shell and the Ask box.\n",
                 assistant_name(), ai_host_online() ? "language model online" : "built-in commands (language model offline)");
    else
        snprintf(ai_line, sizeof(ai_line), "AI: off. Turn it on in %s (or: set ai_enabled on).\n", ai_settings_where());
    snprintf(banner, sizeof(banner),
        "Kryzen OS 2026 (x86-64), built " __DATE__ "\n"
        "Shell: Kryzen shell - type 'help' for commands. Linux programs from Debian\n"
        "(apt install <package>) run through the Linux compatibility layer.\n"
        "%s\n", ai_line);
    terminal_app_write(banner);
    return win;
}

/* ---- JARVIS (kernel/ai_tools.c, tool "terminal") --------------------------
 * A mark before a command, then the text written after it: what the user
 * sees in the window, so the reply never claims output that is not there. */
uint32_t terminal_ai_mark(void)
{
    terminal_bind_active();
    g_terminal.chat_focus = 0;          /* JARVIS types into the shell, not the chat box */
    g_terminal.ai_next = 1;
    return g_term_total;
}

void terminal_ai_since(uint32_t mark, char *out, size_t n)
{
    terminal_bind_active();
    terminal_poll_crash();
    size_t k = 0;
    out[0] = 0;
    uint32_t newer = g_term_total - mark;               /* lines started since the mark */
    int first = g_terminal.count - 1 - (int)newer;
    if (first < 0) first = 0;
    /* too much to fit: keep the end (how the command finished matters most),
     * plus the first line (the command itself) */
    size_t total = 0;
    for (int i = first; i < g_terminal.count; i++) total += strlen(term_line(i)) + 1;
    if (total + 2 > n && first < g_terminal.count - 1) {
        const char *l0 = term_line(first);
        k = (size_t)snprintf(out, n, "%s\n...\n", l0);
        if (k >= n) k = n - 1;
        size_t room = n - k - 2, tail = 0;
        int start = g_terminal.count;
        while (start > first + 1 && tail + strlen(term_line(start - 1)) + 1 <= room) tail += strlen(term_line(--start)) + 1;
        first = start;
    }
    for (int i = first; i < g_terminal.count && k + 2 < n; i++) {
        const char *l = term_line(i);
        size_t ll = strlen(l);
        if (ll > n - k - 2) ll = n - k - 2;
        memcpy(out + k, l, ll);
        k += ll;
        out[k++] = '\n';
    }
    while (k && (out[k - 1] == '\n' || out[k - 1] == ' ')) k--;
    out[k] = 0;
}

int terminal_ai_is_open(void) { return g_terminal.window != NULL; }
