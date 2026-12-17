/*
 * =============================================================================
 * Kryzen OS — Notepad (apps/notepad.c)
 * Language: C17
 *
 * A plain-text editor.
 *
 *   File    New window (Ctrl+N), Open in a new window (Ctrl+O), Save (Ctrl+S), Save As
 *           (Ctrl+Shift+S), Exit. Asks before discarding unsaved changes,
 *           including when the window is closed.
 *   Edit    Undo (Ctrl+Z), Redo (Ctrl+Y), Cut / Copy / Paste (Ctrl+X/C/V,
 *           shared clipboard), Delete, Find (Ctrl+F), Find next (F3),
 *           Replace (Ctrl+H), Go to line (Ctrl+G), Select all (Ctrl+A),
 *           Time/Date (F5)
 *   View    Word wrap, Status bar
 *   Text    mouse click / drag / double-click (word) selection, Shift+arrows,
 *           Ctrl+arrows (word jumps), Home/End, Ctrl+Home/End, Page Up/Down,
 *           Tab characters, scrollbar
 *
 * Windows files (CRLF line endings) are shown normally and saved back with
 * CRLF. Files on USB drives open read-only: Save offers Save As.
 * =============================================================================
 */

#include "../kernel/kernel.h"
#include "../wm/wm.h"
#include "../desktop/ui.h"
#include <string.h>
#include <stdio.h>

void file_explorer_refresh(void);           /* apps/file_explorer.c */
void desktop_files_changed(void);           /* desktop/desktop.c    */
wm_window_t *desktop_app_launch_new(int index);

#define NP_MAX_TEXT   (4u << 20)            /* 4 MB */
#define NP_MENU_H     28
#define NP_STATUS_H   24
#define NP_FIND_H     40
#define NP_SCROLL_W   12
#define NP_LINE_H     18
#define NP_PAD        8
#define NP_TAB        4
#define NP_UNDO_MAX   200
#define NP_PATH_LEN   200

/* ---- Allocation: small buffers from the heap, large ones from pages ---- */
static void *np_alloc(size_t n)
{
    return n >= LARGE_ALLOC_THRESHOLD ? kmalloc_large(n) : kmalloc(n);
}

static void np_free(void *p, size_t n)
{
    if (!p) return;
    if (n >= LARGE_ALLOC_THRESHOLD) kfree_large(p, n); else kfree(p);
}

/* ---- Undo records: replace `del` at pos with `ins` ------------------------ */
typedef struct {
    int    pos;
    char  *del; int del_len;
    char  *ins; int ins_len;
    int    sel_before;                      /* caret before the edit */
} np_op_t;

enum { DLG_NONE, DLG_OPEN, DLG_SAVEAS, DLG_UNSAVED, DLG_GOTO };
enum { AFTER_NOTHING, AFTER_NEW, AFTER_OPEN_DIALOG, AFTER_OPEN_PATH, AFTER_CLOSE };

typedef struct {
    wm_window_t *window;

    char  *text; size_t len, cap;
    int    caret, anchor;                   /* selection = [min, max) of the two */
    int    goal_x;                          /* column kept while moving up/down  */
    int    modified, crlf, read_only, ro_warned;
    char   path[NP_PATH_LEN];

    /* layout */
    int   *rows; int row_count, row_cap;    /* index where each visual row starts */
    int    layout_cols, layout_dirty;
    int    scroll_row, scroll_x;
    int    free_scroll;         /* wheel moved the view away from the caret */
    int    wrap, status_bar;
    int    dragging, scroll_dragging;
    uint32_t last_click_tick; int last_click_pos;

    /* undo / redo */
    np_op_t undo[NP_UNDO_MAX]; int undo_n;
    np_op_t redo[NP_UNDO_MAX]; int redo_n;
    uint64_t last_edit_tick;

    /* find / replace bar */
    int    find_open, replace_mode, find_field;   /* field 0 = find, 1 = replace */
    char   find[64]; int find_len;
    char   repl[64]; int repl_len;
    int    match_case;

    /* dialogs */
    int    dialog, after;
    char   after_path[NP_PATH_LEN];
    char   dlg_dir[NP_PATH_LEN];
    char   dlg_name[96]; int dlg_name_len; int dlg_fresh;   /* fresh: typing replaces the name */
    char   dlg_items[64][96]; int dlg_is_dir[64]; int dlg_count, dlg_sel, dlg_scroll;
    char   dlg_error[96];
    uint32_t dlg_click_tick; int dlg_click_idx;
} np_state_t;

#define NP_INSTANCE_MAX 8
static np_state_t np_instances[NP_INSTANCE_MAX];
static np_state_t *np_current = &np_instances[0];
#define np_ctx (*np_current)

static void np_select_window(wm_window_t *win)
{
    if (!win || !win->user_data) return;
    np_state_t *candidate = (np_state_t *)win->user_data;
    for (int i = 0; i < NP_INSTANCE_MAX; i++)
        if (candidate == &np_instances[i]) { np_current = candidate; return; }
}

static void np_select_preferred(void)
{
    wm_window_t *focused = g_wm_ctx.focused;
    if (focused && focused->user_data) {
        np_state_t *candidate = (np_state_t *)focused->user_data;
        for (int i = 0; i < NP_INSTANCE_MAX; i++)
            if (candidate == &np_instances[i] && candidate->window == focused) { np_current = candidate; return; }
    }
    for (wm_window_t *w = g_wm_ctx.windows_head; w; w = w->next) {
        np_state_t *candidate = (np_state_t *)w->user_data;
        for (int i = 0; i < NP_INSTANCE_MAX; i++)
            if (candidate == &np_instances[i] && candidate->window == w) { np_current = candidate; return; }
    }
    np_current = &np_instances[0];
}

static np_state_t *np_new_instance(void)
{
    for (int i = 0; i < NP_INSTANCE_MAX; i++)
        if (!np_instances[i].window) return &np_instances[i];
    return NULL;
}

static int np_is_open(void)
{
    for (int i = 0; i < NP_INSTANCE_MAX; i++) if (np_instances[i].window) return 1;
    return 0;
}

static int sel_start(void) { return np_ctx.caret < np_ctx.anchor ? np_ctx.caret : np_ctx.anchor; }
static int sel_end(void)   { return np_ctx.caret < np_ctx.anchor ? np_ctx.anchor : np_ctx.caret; }
static int has_sel(void)   { return np_ctx.caret != np_ctx.anchor; }

static const char *doc_name(void)
{
    if (!np_ctx.path[0]) return "Untitled";
    const char *s = strrchr(np_ctx.path, '/');
    return s ? s + 1 : np_ctx.path;
}

static void update_title(void)
{
    char title[96];
    snprintf(title, sizeof(title), "%s%s - Notepad", np_ctx.modified ? "*" : "", doc_name());
    if (np_is_open()) wm_set_title(np_ctx.window, title);
}

static void np_toast(const char *msg)
{
    notification_show("Notepad", msg, NOTIF_WARNING, 5000);
}

/* ==========================================================================
 * Text buffer
 * ========================================================================== */
static int ensure_cap(size_t need)
{
    if (need + 1 <= np_ctx.cap) return 0;
    if (need > NP_MAX_TEXT) return -1;
    size_t cap = np_ctx.cap ? np_ctx.cap : 16384;
    while (cap < need + 1) cap *= 2;
    char *t = (char *)np_alloc(cap);
    if (!t) return -1;
    if (np_ctx.text) { memcpy(t, np_ctx.text, np_ctx.len + 1); np_free(np_ctx.text, np_ctx.cap); }
    else t[0] = 0;
    np_ctx.text = t;
    np_ctx.cap = cap;
    return 0;
}

static char *dup_range(int pos, int n)
{
    char *p = (char *)np_alloc((size_t)n + 1);
    if (!p) return NULL;
    memcpy(p, np_ctx.text + pos, (size_t)n);
    p[n] = 0;
    return p;
}

static void op_free(np_op_t *o)
{
    np_free(o->del, (size_t)o->del_len + 1);
    np_free(o->ins, (size_t)o->ins_len + 1);
    memset(o, 0, sizeof(*o));
}

static void stack_clear(np_op_t *s, int *n)
{
    for (int i = 0; i < *n; i++) op_free(&s[i]);
    *n = 0;
}

static void stack_push(np_op_t *s, int *n, np_op_t *o)
{
    if (*n == NP_UNDO_MAX) {                 /* drop the oldest */
        op_free(&s[0]);
        memmove(&s[0], &s[1], sizeof(np_op_t) * (NP_UNDO_MAX - 1));
        (*n)--;
    }
    s[(*n)++] = *o;
}

/* Raw replace without undo bookkeeping. 0 on success. */
static int raw_replace(int pos, int del_len, const char *ins, int ins_len)
{
    if (pos < 0 || del_len < 0 || pos + del_len > (int)np_ctx.len) return -1;
    size_t new_len = np_ctx.len - (size_t)del_len + (size_t)ins_len;
    if (ensure_cap(new_len) != 0) return -1;
    memmove(np_ctx.text + pos + ins_len, np_ctx.text + pos + del_len, np_ctx.len - (size_t)(pos + del_len) + 1);
    memcpy(np_ctx.text + pos, ins, (size_t)ins_len);
    np_ctx.len = new_len;
    np_ctx.layout_dirty = 1;
    return 0;
}

/* The one way text changes: replaces [pos, pos+del_len) with ins, records
 * undo (merging consecutive typing), moves the caret after the insertion. */
static void edit(int pos, int del_len, const char *ins, int ins_len)
{
    if (np_ctx.read_only && !np_ctx.ro_warned) {
        np_ctx.ro_warned = 1;
        np_toast("This file is on a read-only drive: use Save As to keep your changes.");
    }
    np_op_t *last = np_ctx.undo_n ? &np_ctx.undo[np_ctx.undo_n - 1] : NULL;
    int typing = ins_len == 1 && del_len == 0 && ins[0] != '\n' && ins[0] != ' ';
    int merge = typing && last && last->del_len == 0 && last->ins_len < 512 &&
                last->pos + last->ins_len == pos && g_kstate.uptime_ticks - np_ctx.last_edit_tick < 150;

    if (merge) {
        char *grown = (char *)np_alloc((size_t)last->ins_len + 2);
        if (!grown) return;
        memcpy(grown, last->ins, (size_t)last->ins_len);
        grown[last->ins_len] = ins[0];
        grown[last->ins_len + 1] = 0;
        if (raw_replace(pos, 0, ins, 1) != 0) { np_free(grown, (size_t)last->ins_len + 2); np_toast("The document is too large."); return; }
        np_free(last->ins, (size_t)last->ins_len + 1);
        last->ins = grown;
        last->ins_len++;
    } else {
        np_op_t o = { pos, dup_range(pos, del_len), del_len, NULL, ins_len, np_ctx.caret };
        o.ins = (char *)np_alloc((size_t)ins_len + 1);
        if (!o.del || !o.ins) { op_free(&o); return; }
        memcpy(o.ins, ins, (size_t)ins_len);
        o.ins[ins_len] = 0;
        if (raw_replace(pos, del_len, ins, ins_len) != 0) { op_free(&o); np_toast("The document is too large."); return; }
        stack_push(np_ctx.undo, &np_ctx.undo_n, &o);
    }
    stack_clear(np_ctx.redo, &np_ctx.redo_n);
    np_ctx.last_edit_tick = g_kstate.uptime_ticks;
    np_ctx.caret = np_ctx.anchor = pos + ins_len;
    np_ctx.goal_x = -1;
    if (!np_ctx.modified) { np_ctx.modified = 1; update_title(); }
}

static void replace_selection(const char *ins, int ins_len)
{
    edit(sel_start(), sel_end() - sel_start(), ins, ins_len);
}

static void undo(void)
{
    if (!np_ctx.undo_n) return;
    np_op_t o = np_ctx.undo[--np_ctx.undo_n];
    raw_replace(o.pos, o.ins_len, o.del ? o.del : "", o.del_len);
    np_ctx.caret = np_ctx.anchor = o.pos + o.del_len;
    stack_push(np_ctx.redo, &np_ctx.redo_n, &o);
    np_ctx.modified = 1; np_ctx.last_edit_tick = 0;
    update_title();
}

static void redo(void)
{
    if (!np_ctx.redo_n) return;
    np_op_t o = np_ctx.redo[--np_ctx.redo_n];
    raw_replace(o.pos, o.del_len, o.ins ? o.ins : "", o.ins_len);
    np_ctx.caret = np_ctx.anchor = o.pos + o.ins_len;
    stack_push(np_ctx.undo, &np_ctx.undo_n, &o);
    np_ctx.modified = 1; np_ctx.last_edit_tick = 0;
    update_title();
}

static void copy_sel(void)
{
    if (has_sel()) clipboard_set(np_ctx.text + sel_start(), (size_t)(sel_end() - sel_start()));
}

static void paste(void)
{
    size_t n;
    const char *c = clipboard_get(&n);
    if (n) replace_selection(c, (int)n);
}

/* ==========================================================================
 * Layout: visual rows (with optional word wrap and tab stops)
 * ========================================================================== */
static int text_cols(int w)
{
    int c = (w - 2 * NP_PAD - NP_SCROLL_W) / 8;
    return c < 8 ? 8 : c;
}

static int text_rows(int h)
{
    int r = (h - NP_MENU_H - (np_ctx.find_open ? NP_FIND_H : 0) - (np_ctx.status_bar ? NP_STATUS_H : 0) - 2 * 4) / NP_LINE_H;
    return r < 1 ? 1 : r;
}

static int push_row(int start)
{
    if (np_ctx.row_count == np_ctx.row_cap) {
        int cap = np_ctx.row_cap ? np_ctx.row_cap * 2 : 1024;
        int *r = (int *)np_alloc((size_t)cap * sizeof(int));
        if (!r) return -1;
        if (np_ctx.rows) { memcpy(r, np_ctx.rows, (size_t)np_ctx.row_count * sizeof(int)); np_free(np_ctx.rows, (size_t)np_ctx.row_cap * sizeof(int)); }
        np_ctx.rows = r;
        np_ctx.row_cap = cap;
    }
    np_ctx.rows[np_ctx.row_count++] = start;
    return 0;
}

static void layout(int cols)
{
    if (!np_ctx.layout_dirty && np_ctx.layout_cols == cols) return;
    np_ctx.layout_dirty = 0;
    np_ctx.layout_cols = cols;
    np_ctx.row_count = 0;
    push_row(0);

    int col = 0, row_start = 0, last_space = -1;
    for (int i = 0; i < (int)np_ctx.len; i++) {
        char c = np_ctx.text[i];
        if (c == '\n') { push_row(i + 1); row_start = i + 1; col = 0; last_space = -1; continue; }
        int w = c == '\t' ? NP_TAB - col % NP_TAB : 1;
        if (np_ctx.wrap && col + w > cols && i > row_start) {
            int brk = (last_space >= row_start && last_space + 1 < i + 1 && last_space > row_start) ? last_space + 1 : i;
            push_row(brk);
            row_start = brk;
            col = 0;
            for (int k = brk; k < i; k++) col += np_ctx.text[k] == '\t' ? NP_TAB - col % NP_TAB : 1;
            last_space = -1;
            w = c == '\t' ? NP_TAB - col % NP_TAB : 1;
        }
        if (c == ' ' || c == '\t') last_space = i;
        col += w;
    }
}

static int row_of(int idx)
{
    int lo = 0, hi = np_ctx.row_count - 1;
    while (lo < hi) {
        int mid = (lo + hi + 1) / 2;
        if (np_ctx.rows[mid] <= idx) lo = mid; else hi = mid - 1;
    }
    /* a position exactly at a wrapped row boundary belongs to the next row */
    return lo;
}

static int row_end(int r)                   /* index just past the row's last char */
{
    int end = r + 1 < np_ctx.row_count ? np_ctx.rows[r + 1] : (int)np_ctx.len;
    if (end > np_ctx.rows[r] && end <= (int)np_ctx.len && end - 1 >= 0 && np_ctx.text[end - 1] == '\n') end--;
    return end;
}

static int col_of(int idx)
{
    int r = row_of(idx), col = 0;
    for (int i = np_ctx.rows[r]; i < idx; i++) col += np_ctx.text[i] == '\t' ? NP_TAB - col % NP_TAB : 1;
    return col;
}

static int index_at(int r, int target_col)
{
    if (r < 0) r = 0;
    if (r >= np_ctx.row_count) r = np_ctx.row_count - 1;
    int i = np_ctx.rows[r], end = row_end(r), col = 0;
    while (i < end) {
        int w = np_ctx.text[i] == '\t' ? NP_TAB - col % NP_TAB : 1;
        if (col + w / 2 + (w & 1) > target_col) break;
        col += w;
        i++;
    }
    return i;
}

static void line_col(int idx, int *line, int *col)  /* logical, 1-based */
{
    int l = 1, start = 0;
    for (int i = 0; i < idx && i < (int)np_ctx.len; i++)
        if (np_ctx.text[i] == '\n') { l++; start = i + 1; }
    *line = l;
    *col = idx - start + 1;
}

/* ==========================================================================
 * Files
 * ========================================================================== */
static void reset_doc(void)
{
    stack_clear(np_ctx.undo, &np_ctx.undo_n);
    stack_clear(np_ctx.redo, &np_ctx.redo_n);
    ensure_cap(0);
    np_ctx.len = 0;
    np_ctx.text[0] = 0;
    np_ctx.caret = np_ctx.anchor = 0;
    np_ctx.scroll_row = np_ctx.scroll_x = 0;
    np_ctx.modified = 0;
    np_ctx.crlf = 0;
    np_ctx.read_only = 0;
    np_ctx.ro_warned = 0;
    np_ctx.path[0] = 0;
    np_ctx.layout_dirty = 1;
    np_ctx.goal_x = -1;
}

static int load_file(const char *path)
{
    long size = vfs_size(path);
    if (vfs_is_private(path)) { np_toast("That file is part of the protected system folder."); return -1; }
    if (size < 0 || vfs_is_dir(path)) { np_toast("The file could not be opened."); return -1; }
    if ((size_t)size > NP_MAX_TEXT) { np_toast("The file is larger than 4 MB."); return -1; }

    char *buf = (char *)np_alloc((size_t)size + 1);
    if (!buf) { np_toast("Not enough memory to open the file."); return -1; }
    int n = size ? vfs_read_file(path, buf, (size_t)size + 1) : 0;
    if (n < 0) { np_free(buf, (size_t)size + 1); np_toast("The file could not be read."); return -1; }

    int crlf = 0, binary = 0;
    for (int i = 0; i < n; i++) {
        unsigned char c = (unsigned char)buf[i];
        if (c == 0 || (c < 32 && c != '\n' && c != '\r' && c != '\t' && c != 12)) { binary = 1; break; }
        if (c == '\r' && i + 1 < n && buf[i + 1] == '\n') crlf = 1;
    }
    if (binary) { np_free(buf, (size_t)size + 1); np_toast("This is not a text file, so Notepad cannot show it."); return -1; }

    reset_doc();
    if (ensure_cap((size_t)n) != 0) { np_free(buf, (size_t)size + 1); np_toast("Not enough memory."); return -1; }
    size_t out = 0;
    for (int i = 0; i < n; i++) {
        char c = buf[i];
        if (c == '\r' && i + 1 < n && buf[i + 1] == '\n') continue;     /* CRLF -> LF */
        if ((unsigned char)c > 126) c = '?';
        np_ctx.text[out++] = c;
    }
    np_ctx.text[out] = 0;
    np_ctx.len = out;
    np_free(buf, (size_t)size + 1);

    np_ctx.crlf = crlf;
    np_ctx.read_only = fatfs_owns(path);
    snprintf(np_ctx.path, sizeof(np_ctx.path), "%s", path);
    update_title();
    return 0;
}

static int save_to(const char *path)
{
    if (fatfs_owns(path)) { np_toast("USB drives are read-only. Choose a folder on the Local Disk."); return -1; }
    if (vfs_is_private(path)) { np_toast("That is the protected system folder."); return -1; }
    size_t out_len = np_ctx.len;
    if (np_ctx.crlf) for (size_t i = 0; i < np_ctx.len; i++) if (np_ctx.text[i] == '\n') out_len++;
    char *out = np_ctx.text;
    if (np_ctx.crlf) {
        out = (char *)np_alloc(out_len + 1);
        if (!out) { np_toast("Not enough memory to save."); return -1; }
        size_t k = 0;
        for (size_t i = 0; i < np_ctx.len; i++) { if (np_ctx.text[i] == '\n') out[k++] = '\r'; out[k++] = np_ctx.text[i]; }
    }
    int rc = vfs_write_file(path, out, out_len);
    if (np_ctx.crlf) np_free(out, out_len + 1);
    if (rc != 0) { np_toast("The file could not be saved (disk or file table full?)."); return -1; }

    snprintf(np_ctx.path, sizeof(np_ctx.path), "%s", path);
    np_ctx.modified = 0;
    np_ctx.read_only = 0;
    update_title();
    file_explorer_refresh();
    desktop_files_changed();
    return 0;
}

/* ---- Open / Save As dialog ----------------------------------------------- */
static void dlg_load(const char *dir)
{
    static char listing[16384];
    snprintf(np_ctx.dlg_dir, sizeof(np_ctx.dlg_dir), "%s", dir);
    np_ctx.dlg_count = 0; np_ctx.dlg_sel = -1; np_ctx.dlg_scroll = 0; np_ctx.dlg_error[0] = 0;
    if (vfs_list(dir, listing, sizeof(listing)) < 0) return;
    size_t dl = strlen(dir);
    for (const char *p = listing; *p && np_ctx.dlg_count < 64;) {
        const char *eol = strchr(p, '\n');
        if (!eol) eol = p + strlen(p);
        int is_dir = !strncmp(p, "[dir] ", 6);
        const char *full = strchr(p, '/');
        if (full && full < eol && (size_t)(eol - full) > dl + 1 && !strncmp(full, dir, dl) && full[dl] == '/') {
            const char *name = full + dl + 1;
            size_t nl = (size_t)(eol - name);
            const char *slash = memchr(name, '/', nl);
            if (slash) { nl = (size_t)(slash - name); is_dir = 1; }
            int dup = 0;
            for (int k = 0; k < np_ctx.dlg_count && !dup; k++)
                if (strlen(np_ctx.dlg_items[k]) == nl && !strncmp(np_ctx.dlg_items[k], name, nl)) dup = 1;
            if (!dup && nl && nl < 96 && !(dl == 7 && nl == 5 && !strncmp(name, "trash", 5))) {
                memcpy(np_ctx.dlg_items[np_ctx.dlg_count], name, nl);
                np_ctx.dlg_items[np_ctx.dlg_count][nl] = 0;
                np_ctx.dlg_is_dir[np_ctx.dlg_count++] = is_dir;
            }
        }
        p = *eol ? eol + 1 : eol;
    }
    /* folders first, then names (simple insertion sort) */
    for (int i = 1; i < np_ctx.dlg_count; i++) {
        char name[96]; int d = np_ctx.dlg_is_dir[i];
        memcpy(name, np_ctx.dlg_items[i], 96);
        int j = i - 1;
        while (j >= 0 && (np_ctx.dlg_is_dir[j] < d || (np_ctx.dlg_is_dir[j] == d && strcmp(np_ctx.dlg_items[j], name) > 0))) {
            memcpy(np_ctx.dlg_items[j + 1], np_ctx.dlg_items[j], 96);
            np_ctx.dlg_is_dir[j + 1] = np_ctx.dlg_is_dir[j];
            j--;
        }
        memcpy(np_ctx.dlg_items[j + 1], name, 96);
        np_ctx.dlg_is_dir[j + 1] = d;
    }
}

static void open_dialog(int which)
{
    np_ctx.dialog = which;
    const char *start = vfs_is_dir("/kryzen/data/Documents") ? "/kryzen/data/Documents" : "/kryzen/data";
    char cur[NP_PATH_LEN];
    if (np_ctx.path[0]) {                                   /* start in the file's folder */
        snprintf(cur, sizeof(cur), "%s", np_ctx.path);
        char *s = strrchr(cur, '/');
        if (s && s != cur) {
            *s = 0;
            if (vfs_is_dir(cur) && (which == DLG_OPEN || !fatfs_owns(cur))) start = cur;
        }
    }
    dlg_load(start);
    if (which == DLG_SAVEAS) {
        snprintf(np_ctx.dlg_name, sizeof(np_ctx.dlg_name), "%s", np_ctx.path[0] ? doc_name() : "Untitled.txt");
    } else {
        np_ctx.dlg_name[0] = 0;
    }
    np_ctx.dlg_name_len = (int)strlen(np_ctx.dlg_name);
    np_ctx.dlg_fresh = np_ctx.dlg_name_len > 0;
}

static void continue_after(void);

static void dlg_accept(void)
{
    char path[NP_PATH_LEN];
    if (np_ctx.dlg_sel >= 0 && np_ctx.dlg_is_dir[np_ctx.dlg_sel]) {
        snprintf(path, sizeof(path), "%s/%s", np_ctx.dlg_dir, np_ctx.dlg_items[np_ctx.dlg_sel]);
        dlg_load(path);
        return;
    }
    if (!np_ctx.dlg_name_len) { snprintf(np_ctx.dlg_error, sizeof(np_ctx.dlg_error), "Type a file name."); return; }
    if (strchr(np_ctx.dlg_name, '/')) snprintf(path, sizeof(path), "%s", np_ctx.dlg_name);
    else snprintf(path, sizeof(path), "%s/%s", np_ctx.dlg_dir, np_ctx.dlg_name);

    if (np_ctx.dialog == DLG_OPEN) {
        if (!vfs_exists(path) || vfs_is_dir(path)) { snprintf(np_ctx.dlg_error, sizeof(np_ctx.dlg_error), "There is no file with that name here."); return; }
        np_ctx.dialog = DLG_NONE;
        load_file(path);
    } else {
        if (fatfs_owns(path)) { snprintf(np_ctx.dlg_error, sizeof(np_ctx.dlg_error), "USB drives are read-only."); return; }
        if (!strchr(np_ctx.dlg_name, '.') && !strchr(np_ctx.dlg_name, '/')) {      /* add .txt like Notepad */
            size_t l = strlen(path);
            if (l + 4 < sizeof(path)) memcpy(path + l, ".txt", 5);
        }
        np_ctx.dialog = DLG_NONE;
        if (save_to(path) == 0) continue_after();
    }
}

/* ---- Unsaved changes ----------------------------------------------------- */
/* Run `after` now, or ask about unsaved changes first. */
static void guard(int after, const char *path)
{
    np_ctx.after = after;
    snprintf(np_ctx.after_path, sizeof(np_ctx.after_path), "%s", path ? path : "");
    if (np_ctx.modified && (np_ctx.len || np_ctx.path[0])) { np_ctx.dialog = DLG_UNSAVED; return; }
    continue_after();
}

static void continue_after(void)
{
    int a = np_ctx.after;
    np_ctx.after = AFTER_NOTHING;
    switch (a) {
    case AFTER_NEW:         reset_doc(); update_title(); break;
    case AFTER_OPEN_DIALOG: open_dialog(DLG_OPEN); break;
    case AFTER_OPEN_PATH:   load_file(np_ctx.after_path); break;
    case AFTER_CLOSE:       np_ctx.modified = 0; wm_close_window(np_ctx.window); break;
    default: break;
    }
}

static void save(void)
{
    if (!np_ctx.path[0] || np_ctx.read_only) { open_dialog(DLG_SAVEAS); return; }
    if (save_to(np_ctx.path) == 0) continue_after();
}

static int on_close_request(wm_window_t *win)
{
    np_select_window(win);
    if (!np_ctx.modified || (!np_ctx.len && !np_ctx.path[0])) return 1;
    guard(AFTER_CLOSE, NULL);
    desktop_invalidate();
    return 0;
}

/* ==========================================================================
 * Find / replace / go to
 * ========================================================================== */
static int match_at(int i, const char *s, int n)
{
    if (i + n > (int)np_ctx.len) return 0;
    for (int k = 0; k < n; k++) {
        char a = np_ctx.text[i + k], b = s[k];
        if (!np_ctx.match_case) {
            if (a >= 'A' && a <= 'Z') a = (char)(a + 32);
            if (b >= 'A' && b <= 'Z') b = (char)(b + 32);
        }
        if (a != b) return 0;
    }
    return 1;
}

static int find_next(int from_end_of_sel)
{
    if (!np_ctx.find_len) return 0;
    int start = from_end_of_sel ? sel_end() : sel_start();
    for (int pass = 0; pass < 2; pass++) {              /* wraps around once */
        for (int i = pass ? 0 : start; i <= (int)np_ctx.len - np_ctx.find_len; i++) {
            if (match_at(i, np_ctx.find, np_ctx.find_len)) {
                np_ctx.anchor = i;
                np_ctx.caret = i + np_ctx.find_len;
                np_ctx.goal_x = -1;
                return 1;
            }
        }
    }
    char msg[96];
    snprintf(msg, sizeof(msg), "Cannot find \"%s\".", np_ctx.find);
    notification_show("Notepad", msg, NOTIF_INFO, 3000);
    return 0;
}

static void replace_one(void)
{
    if (has_sel() && sel_end() - sel_start() == np_ctx.find_len && match_at(sel_start(), np_ctx.find, np_ctx.find_len))
        replace_selection(np_ctx.repl, np_ctx.repl_len);
    find_next(1);
}

static void replace_all(void)
{
    int count = 0;
    if (!np_ctx.find_len) return;
    for (int i = 0; i <= (int)np_ctx.len - np_ctx.find_len;) {
        if (match_at(i, np_ctx.find, np_ctx.find_len)) {
            np_ctx.last_edit_tick = 0;                      /* each is its own undo step */
            edit(i, np_ctx.find_len, np_ctx.repl, np_ctx.repl_len);
            i += np_ctx.repl_len;
            count++;
        } else {
            i++;
        }
    }
    char msg[64];
    snprintf(msg, sizeof(msg), "Replaced %d occurrence%s.", count, count == 1 ? "" : "s");
    notification_show("Notepad", msg, NOTIF_INFO, 3000);
}

static void goto_line(int line)
{
    int l = 1, i = 0;
    while (l < line && i < (int)np_ctx.len) { if (np_ctx.text[i] == '\n') l++; i++; }
    np_ctx.caret = np_ctx.anchor = i;
    np_ctx.goal_x = -1;
}

/* ==========================================================================
 * Menus
 * ========================================================================== */
enum {
    M_NEW = 1, M_OPEN, M_SAVE, M_SAVEAS, M_EXIT,
    M_UNDO, M_REDO, M_CUT, M_COPY, M_PASTE, M_DELETE, M_FIND, M_FINDNEXT, M_REPLACE, M_GOTO,
    M_SELALL, M_TIMEDATE, M_WRAP, M_STATUS, M_ABOUT,
};

static wm_window_t *np_open_new_window(int show_open_dialog)
{
    wm_window_t *win = desktop_app_launch_new(desktop_app_find("Notepad"));
    if (!win) return NULL;
    np_select_window(win);
    if (show_open_dialog) guard(AFTER_OPEN_DIALOG, NULL);
    return win;
}

static void insert_time_date(void)
{
    char clock[12], date[32], both[48];
    sys_format_clock(clock, sizeof(clock));
    sys_format_date(date, sizeof(date));
    snprintf(both, sizeof(both), "%s %s", clock, date);
    replace_selection(both, (int)strlen(both));
}

static void do_menu(int id, void *ctx)
{
    (void)ctx;
    switch (id) {
    case M_NEW:      np_open_new_window(0); break;
    case M_OPEN:     np_open_new_window(1); break;
    case M_SAVE:     save(); break;
    case M_SAVEAS:   open_dialog(DLG_SAVEAS); break;
    case M_EXIT:     wm_request_close(np_ctx.window); break;
    case M_UNDO:     undo(); break;
    case M_REDO:     redo(); break;
    case M_CUT:      copy_sel(); if (has_sel()) replace_selection("", 0); break;
    case M_COPY:     copy_sel(); break;
    case M_PASTE:    paste(); break;
    case M_DELETE:   if (has_sel()) replace_selection("", 0); else if (np_ctx.caret < (int)np_ctx.len) edit(np_ctx.caret, 1, "", 0); break;
    case M_FIND:     np_ctx.find_open = 1; np_ctx.replace_mode = 0; np_ctx.find_field = 0; break;
    case M_REPLACE:  np_ctx.find_open = 1; np_ctx.replace_mode = 1; np_ctx.find_field = 0; break;
    case M_FINDNEXT: if (np_ctx.find_len) find_next(1); else { np_ctx.find_open = 1; np_ctx.find_field = 0; } break;
    case M_GOTO:     np_ctx.dialog = DLG_GOTO; np_ctx.dlg_name[0] = 0; np_ctx.dlg_name_len = 0; np_ctx.dlg_error[0] = 0; break;
    case M_SELALL:   np_ctx.anchor = 0; np_ctx.caret = (int)np_ctx.len; break;
    case M_TIMEDATE: insert_time_date(); break;
    case M_WRAP:     np_ctx.wrap = !np_ctx.wrap; np_ctx.scroll_x = 0; np_ctx.layout_dirty = 1; break;
    case M_STATUS:   np_ctx.status_bar = !np_ctx.status_bar; break;
    case M_ABOUT:    notification_show("Notepad", "Kryzen OS Notepad: plain-text editor.", NOTIF_INFO, 4000); break;
    }
    desktop_invalidate();
}

static const char *const g_menus[4] = { "File", "Edit", "View", "Help" };

static int menu_x(int i)
{
    int x = 8;
    for (int k = 0; k < i; k++) x += fb_text_width(g_menus[k]) + 20;
    return x;
}

static void open_menu(int which)
{
    int wx, wy, ww, wh;
    wm_get_client(np_ctx.window, &wx, &wy, &ww, &wh);
    int x = wx + menu_x(which), y = wy + NP_MENU_H;
    int sel = has_sel(), ro = 0;
    (void)ro;
    if (which == 0) {
        ui_menu_item_t it[] = {
            { "New window        Ctrl+N", M_NEW, 0, 0 },
            { "Open in new window Ctrl+O", M_OPEN, 0, 0 },
            { "Save              Ctrl+S", M_SAVE, 0, 0 },
            { "Save as...  Ctrl+Shift+S", M_SAVEAS, 0, 0 },
            { "Exit",                     M_EXIT, 0, 1 },
        };
        ui_menu_open(x, y, it, 5, do_menu, NULL);
    } else if (which == 1) {
        ui_menu_item_t it[] = {
            { "Undo              Ctrl+Z", M_UNDO, !np_ctx.undo_n, 0 },
            { "Redo              Ctrl+Y", M_REDO, !np_ctx.redo_n, 0 },
            { "Cut               Ctrl+X", M_CUT, !sel, 1 },
            { "Copy              Ctrl+C", M_COPY, !sel, 0 },
            { "Paste             Ctrl+V", M_PASTE, 0, 0 },
            { "Delete               Del", M_DELETE, 0, 0 },
            { "Find...           Ctrl+F", M_FIND, 0, 1 },
            { "Find next             F3", M_FINDNEXT, 0, 0 },
            { "Replace...        Ctrl+H", M_REPLACE, 0, 0 },
            { "Go to...          Ctrl+G", M_GOTO, 0, 0 },
            { "Select all        Ctrl+A", M_SELALL, 0, 1 },
            { "Time/Date             F5", M_TIMEDATE, 0, 0 },
        };
        ui_menu_open(x, y, it, 12, do_menu, NULL);
    } else if (which == 2) {
        ui_menu_item_t it[] = {
            { np_ctx.wrap ? "[x] Word wrap" : "[ ] Word wrap", M_WRAP, 0, 0 },
            { np_ctx.status_bar ? "[x] Status bar" : "[ ] Status bar", M_STATUS, 0, 0 },
        };
        ui_menu_open(x, y, it, 2, do_menu, NULL);
    } else {
        ui_menu_item_t it[] = { { "About Notepad", M_ABOUT, 0, 0 } };
        ui_menu_open(x, y, it, 1, do_menu, NULL);
    }
}

/* ==========================================================================
 * Drawing
 * ========================================================================== */
typedef struct { int x, y, w, h; } np_rect_t;

static np_rect_t text_area(int w, int h)
{
    int top = NP_MENU_H + (np_ctx.find_open ? NP_FIND_H : 0);
    int bottom = np_ctx.status_bar ? NP_STATUS_H : 0;
    return (np_rect_t){ 0, top, w - NP_SCROLL_W, h - top - bottom };
}

static void keep_caret_visible(int rows, int cols)
{
    int r = row_of(np_ctx.caret);
    if (r < np_ctx.scroll_row) np_ctx.scroll_row = r;
    if (r >= np_ctx.scroll_row + rows) np_ctx.scroll_row = r - rows + 1;
    if (!np_ctx.wrap) {
        int c = col_of(np_ctx.caret);
        if (c < np_ctx.scroll_x) np_ctx.scroll_x = c > 8 ? c - 8 : 0;
        if (c >= np_ctx.scroll_x + cols) np_ctx.scroll_x = c - cols + 8;
    }
    int max_scroll = np_ctx.row_count - 1;
    if (np_ctx.scroll_row > max_scroll) np_ctx.scroll_row = max_scroll;
    if (np_ctx.scroll_row < 0) np_ctx.scroll_row = 0;
}

static void draw_field(int x, int y, int w, const char *label, const char *text, int len, int focused)
{
    fb_draw_text(x, y + 6, label, T(TEXT_DIM));
    int fx = x + fb_text_width(label) + 8;
    fb_fill_rounded_rect(fx, y, w, 26, 4, T(INPUT));
    fb_draw_rounded_rect(fx, y, w, 26, 4, focused ? T(ACCENT) : T(BORDER));
    ui_text_fit(fx + 6, y + 5, w - 12, text, T(TEXT));
    if (focused && 7 + fb_text_width_n(text, len) < w) fb_fill_rect(fx + 7 + fb_text_width_n(text, len), y + 5, 1, 16, T(TEXT));
}

static void draw_find_bar(int x, int y, int w)
{
    fb_fill_rect(x, y, w, NP_FIND_H, T(SURFACE));
    fb_fill_rect(x, y + NP_FIND_H - 1, w, 1, T(BORDER));
    draw_field(x + 10, y + 7, 200, "Find", np_ctx.find, np_ctx.find_len, np_ctx.find_field == 0);
    int bx = x + 10 + 40 + 200 + 10;
    if (np_ctx.replace_mode) {
        draw_field(bx, y + 7, 180, "Replace", np_ctx.repl, np_ctx.repl_len, np_ctx.find_field == 1);
        bx += 70 + 180 + 10;
    }
    ui_button(bx, y + 7, 70, 26, "Next", T(HOVER), T(TEXT));
    bx += 76;
    if (np_ctx.replace_mode) {
        ui_button(bx, y + 7, 80, 26, "Replace", T(HOVER), T(TEXT)); bx += 86;
        ui_button(bx, y + 7, 60, 26, "All", T(HOVER), T(TEXT)); bx += 66;
    }
    ui_button(bx, y + 7, 36, 26, np_ctx.match_case ? "Aa" : "aa", np_ctx.match_case ? T(ACCENT) : T(HOVER),
              np_ctx.match_case ? T(ACCENT_TEXT) : T(TEXT_DIM));
    fb_draw_text(x + w - 24, y + 12, "x", T(TEXT_DIM));
}

static void draw_dialog(int x, int y, int w, int h)
{
    char line[160];
    fb_blend_rect(x, y, w, h, 0x00000000, 110);

    if (np_ctx.dialog == DLG_UNSAVED || np_ctx.dialog == DLG_GOTO) {
        int pw = 420, ph = np_ctx.dialog == DLG_GOTO ? 150 : 140, px = x + (w - pw) / 2, py = y + (h - ph) / 2;
        fb_fill_rounded_rect(px, py, pw, ph, 8, T(BORDER));
        fb_fill_rounded_rect(px + 1, py + 1, pw - 2, ph - 2, 7, T(MENU));
        if (np_ctx.dialog == DLG_UNSAVED) {
            fb_draw_text_bold(px + 20, py + 20, "Notepad", T(TEXT));
            snprintf(line, sizeof(line), "Do you want to save changes to %s?", doc_name());
            ui_text_fit(px + 20, py + 50, pw - 40, line, T(TEXT));
            ui_button(px + pw - 290, py + ph - 46, 80, 30, "Save", T(ACCENT), T(ACCENT_TEXT));
            ui_button(px + pw - 202, py + ph - 46, 100, 30, "Don't save", T(HOVER), T(TEXT));
            ui_button(px + pw - 94, py + ph - 46, 76, 30, "Cancel", T(HOVER), T(TEXT));
        } else {
            fb_draw_text_bold(px + 20, py + 18, "Go to line", T(TEXT));
            draw_field(px + 20, py + 50, 200, "Line number", np_ctx.dlg_name, np_ctx.dlg_name_len, 1);
            if (np_ctx.dlg_error[0]) fb_draw_text(px + 20, py + 84, np_ctx.dlg_error, T(DANGER));
            ui_button(px + pw - 196, py + ph - 46, 90, 30, "Go to", T(ACCENT), T(ACCENT_TEXT));
            ui_button(px + pw - 98, py + ph - 46, 80, 30, "Cancel", T(HOVER), T(TEXT));
        }
        return;
    }

    /* Open / Save As */
    int pw = w - 80 < 560 ? w - 80 : 560, ph = h - 60 < 380 ? h - 60 : 380;
    int px = x + (w - pw) / 2, py = y + (h - ph) / 2;
    fb_fill_rounded_rect(px, py, pw, ph, 8, T(BORDER));
    fb_fill_rounded_rect(px + 1, py + 1, pw - 2, ph - 2, 7, T(MENU));
    fb_draw_text_bold(px + 16, py + 14, np_ctx.dialog == DLG_OPEN ? "Open" : "Save as", T(TEXT));

    fb_fill_rounded_rect(px + 16, py + 40, 30, 26, 4, T(HOVER));
    glyph_draw(GLYPH_UP, px + 23, py + 45, 16, T(TEXT), T(HOVER));
    fb_fill_rounded_rect(px + 52, py + 40, pw - 68, 26, 4, T(INPUT));
    ui_text_fit(px + 60, py + 45, pw - 84, np_ctx.dlg_dir, T(TEXT));

    int ly = py + 74, lh = ph - 74 - 92, rows = lh / 22;
    fb_fill_rect(px + 16, ly, pw - 32, lh, T(WINDOW));
    if (np_ctx.dlg_sel >= 0) {
        if (np_ctx.dlg_sel < np_ctx.dlg_scroll) np_ctx.dlg_scroll = np_ctx.dlg_sel;
        if (np_ctx.dlg_sel >= np_ctx.dlg_scroll + rows) np_ctx.dlg_scroll = np_ctx.dlg_sel - rows + 1;
    }
    for (int i = np_ctx.dlg_scroll; i < np_ctx.dlg_count && i < np_ctx.dlg_scroll + rows; i++) {
        int ry = ly + (i - np_ctx.dlg_scroll) * 22;
        uint32_t fg = T(TEXT);
        if (i == np_ctx.dlg_sel) { fb_fill_rect(px + 16, ry, pw - 32, 22, T(ACCENT)); fg = T(ACCENT_TEXT); }
        icon_draw(np_ctx.dlg_is_dir[i] ? ICON_FOLDER : ICON_FILE, px + 22, ry + 3, 16);
        ui_text_fit(px + 46, ry + 3, pw - 80, np_ctx.dlg_items[i], fg);
    }
    if (!np_ctx.dlg_count) fb_draw_text(px + 26, ly + 8, "This folder is empty.", T(TEXT_DIM));

    if (np_ctx.dlg_fresh) {
        int fx = px + 16 + fb_text_width("File name") + 8;
        fb_fill_rounded_rect(fx, py + ph - 82, pw - 120, 26, 4, T(INPUT));
        fb_draw_rounded_rect(fx, py + ph - 82, pw - 120, 26, 4, T(ACCENT));
        fb_draw_text(px + 16, py + ph - 76, "File name", T(TEXT_DIM));
        fb_fill_rect(fx + 5, py + ph - 77, fb_text_width_n(np_ctx.dlg_name, np_ctx.dlg_name_len) + 2, 16, T(ACCENT));
        ui_text_fit(fx + 6, py + ph - 77, pw - 132, np_ctx.dlg_name, T(ACCENT_TEXT));
    } else {
        draw_field(px + 16, py + ph - 82, pw - 120, "File name", np_ctx.dlg_name, np_ctx.dlg_name_len, 1);
    }
    if (np_ctx.dlg_error[0]) fb_draw_text(px + 16, py + ph - 48, np_ctx.dlg_error, T(DANGER));
    ui_button(px + pw - 196, py + ph - 44, 90, 30, np_ctx.dialog == DLG_OPEN ? "Open" : "Save", T(ACCENT), T(ACCENT_TEXT));
    ui_button(px + pw - 98, py + ph - 44, 80, 30, "Cancel", T(HOVER), T(TEXT));
}

void notepad_draw_callback(wm_window_t *win, uint32_t *framebuffer)
{
    (void)framebuffer;
    np_select_window(win);
    int x, y, w, h;
    wm_get_client(win, &x, &y, &w, &h);
    np_rect_t ta = text_area(w, h);
    int cols = text_cols(w), rows = text_rows(h);
    layout(cols);

    /* menu bar */
    fb_fill_rect(x, y, w, NP_MENU_H, T(SURFACE));
    for (int i = 0; i < 4; i++) fb_draw_text(x + menu_x(i) + 6, y + 6, g_menus[i], T(TEXT));
    fb_fill_rect(x, y + NP_MENU_H - 1, w, 1, T(BORDER));
    if (np_ctx.find_open) draw_find_bar(x, y + NP_MENU_H, w);

    /* text */
    if (!np_ctx.free_scroll) keep_caret_visible(rows, cols);
    if (np_ctx.scroll_row > np_ctx.row_count - 1) np_ctx.scroll_row = np_ctx.row_count > 0 ? np_ctx.row_count - 1 : 0;
    if (np_ctx.scroll_row < 0) np_ctx.scroll_row = 0;
    fb_fill_rect(x + ta.x, y + ta.y, ta.w + NP_SCROLL_W, ta.h, T(INPUT));
    fb_clip_t saved = fb_get_clip();
    fb_set_clip(x + ta.x, y + ta.y, ta.w, ta.h);
    int s0 = sel_start(), s1 = sel_end();
    int tx = x + NP_PAD, ty = y + ta.y + 4;
    for (int r = np_ctx.scroll_row; r < np_ctx.row_count && r < np_ctx.scroll_row + rows; r++) {
        int ry = ty + (r - np_ctx.scroll_row) * NP_LINE_H, col = 0, end = row_end(r);
        for (int i = np_ctx.rows[r]; i <= end; i++) {
            int wch = (i < end && np_ctx.text[i] == '\t') ? NP_TAB - col % NP_TAB : 1;
            int vx = col - np_ctx.scroll_x;
            int selected = i >= s0 && i < s1;
            if (selected && i < (int)np_ctx.len && vx + wch > 0)
                fb_fill_rect(tx + vx * 8, ry, wch * 8 + (i == end ? 4 : 0), NP_LINE_H, T(ACCENT));
            if (i < end && vx >= 0 && vx < cols + 2 && np_ctx.text[i] != '\t')
                fb_draw_char(tx + vx * 8, ry + 1, np_ctx.text[i], selected ? T(ACCENT_TEXT) : T(TEXT));
            col += wch;
        }
    }
    /* caret */
    if (g_wm_ctx.focused == win && !np_ctx.dialog && !(np_ctx.find_open && np_ctx.find_field >= 0) &&
        (g_kstate.uptime_ticks / 50) % 2 == 0) {
        int r = row_of(np_ctx.caret), c = col_of(np_ctx.caret) - np_ctx.scroll_x;
        if (r >= np_ctx.scroll_row && r < np_ctx.scroll_row + rows && c >= 0)
            fb_fill_rect(tx + c * 8, ty + (r - np_ctx.scroll_row) * NP_LINE_H, 2, 17, T(TEXT));
    }
    fb_restore_clip(saved);

    /* scrollbar */
    int sx = x + w - NP_SCROLL_W, sy = y + ta.y;
    fb_fill_rect(sx, sy, NP_SCROLL_W, ta.h, T(SURFACE));
    if (np_ctx.row_count > rows) {
        int th = ta.h * rows / np_ctx.row_count;
        if (th < 24) th = 24;
        int max = np_ctx.row_count - rows;
        int ty2 = sy + (ta.h - th) * (np_ctx.scroll_row > max ? max : np_ctx.scroll_row) / (max ? max : 1);
        fb_fill_rounded_rect(sx + 2, ty2, NP_SCROLL_W - 4, th, 3, np_ctx.scroll_dragging ? T(ACCENT) : T(BORDER));
    }

    /* status bar */
    if (np_ctx.status_bar) {
        char buf[96];
        int line, col;
        line_col(np_ctx.caret, &line, &col);
        int sy2 = y + h - NP_STATUS_H;
        fb_fill_rect(x, sy2, w, NP_STATUS_H, T(SURFACE));
        fb_fill_rect(x, sy2, w, 1, T(BORDER));
        snprintf(buf, sizeof(buf), "Ln %d, Col %d", line, col);
        fb_draw_text(x + 12, sy2 + 4, buf, T(TEXT_DIM));
        if (has_sel()) {
            snprintf(buf, sizeof(buf), "%d selected", s1 - s0);
            fb_draw_text(x + 160, sy2 + 4, buf, T(TEXT_DIM));
        }
        snprintf(buf, sizeof(buf), "%u characters%s   %s   ASCII", (unsigned)np_ctx.len,
                 np_ctx.read_only ? "   Read-only" : "", np_ctx.crlf ? "Windows (CRLF)" : "Unix (LF)");
        fb_draw_text(x + w - 12 - fb_text_width(buf), sy2 + 4, buf, T(TEXT_DIM));
    }

    if (np_ctx.dialog) draw_dialog(x, y, w, h);
}

/* ==========================================================================
 * Input
 * ========================================================================== */
static int is_word(char c)
{
    return (c >= 'a' && c <= 'z') || (c >= 'A' && c <= 'Z') || (c >= '0' && c <= '9') || c == '_';
}

static int word_left(int i)
{
    while (i > 0 && !is_word(np_ctx.text[i - 1])) i--;
    while (i > 0 && is_word(np_ctx.text[i - 1])) i--;
    return i;
}

static int word_right(int i)
{
    while (i < (int)np_ctx.len && is_word(np_ctx.text[i])) i++;
    while (i < (int)np_ctx.len && !is_word(np_ctx.text[i])) i++;
    return i;
}

static int pos_from_mouse(int mx, int my, np_rect_t ta)
{
    int r = np_ctx.scroll_row + (my - ta.y - 4) / NP_LINE_H;
    if (my < ta.y + 4) r = np_ctx.scroll_row - 1;
    int c = (mx - NP_PAD + 4) / 8 + np_ctx.scroll_x;
    if (c < 0) c = 0;
    if (r < 0) return r == -1 && np_ctx.scroll_row == 0 ? 0 : index_at(r < 0 ? 0 : r, c);
    if (r >= np_ctx.row_count) return (int)np_ctx.len;
    return index_at(r, c);
}

static int field_edit(char *buf, int *len, int max, wm_input_event_t *ev)
{
    if (ev->type == IE_TEXT_INPUT) {
        char ch = ev->data.text.ch;
        if (ch >= 32 && ch < 127 && *len < max - 1) { buf[(*len)++] = ch; buf[*len] = 0; }
        return 1;
    }
    if (ev->type == IE_KEY_DOWN && ev->data.keyboard.key == WM_KEY_BACKSPACE) {
        if (*len) buf[--(*len)] = 0;
        return 1;
    }
    return 0;
}

static void dialog_event(wm_input_event_t *ev, int w, int h)
{
    uint32_t key = ev->type == IE_KEY_DOWN ? ev->data.keyboard.key : 0;

    if (np_ctx.dialog == DLG_UNSAVED) {
        int pw = 420, ph = 140, px = (w - pw) / 2, py = (h - ph) / 2;
        int choice = -1;
        if (key == WM_KEY_ENTER) choice = 0;
        else if (key == WM_KEY_ESC) choice = 2;
        else if (ev->type == IE_MOUSE_DOWN) {
            int mx = ev->data.mouse.x, my = ev->data.mouse.y;
            if (ui_hit(mx, my, px + pw - 290, py + ph - 46, 80, 30)) choice = 0;
            else if (ui_hit(mx, my, px + pw - 202, py + ph - 46, 100, 30)) choice = 1;
            else if (ui_hit(mx, my, px + pw - 94, py + ph - 46, 76, 30)) choice = 2;
        }
        if (choice == 0) { np_ctx.dialog = DLG_NONE; save(); }
        else if (choice == 1) { np_ctx.dialog = DLG_NONE; np_ctx.modified = 0; continue_after(); }
        else if (choice == 2) { np_ctx.dialog = DLG_NONE; np_ctx.after = AFTER_NOTHING; }
        return;
    }

    if (np_ctx.dialog == DLG_GOTO) {
        int pw = 420, ph = 150, px = (w - pw) / 2, py = (h - ph) / 2;
        int go = key == WM_KEY_ENTER, cancel = key == WM_KEY_ESC;
        if (ev->type == IE_MOUSE_DOWN) {
            int mx = ev->data.mouse.x, my = ev->data.mouse.y;
            go = ui_hit(mx, my, px + pw - 196, py + ph - 46, 90, 30);
            cancel = ui_hit(mx, my, px + pw - 98, py + ph - 46, 80, 30);
        }
        if (ev->type == IE_TEXT_INPUT && (ev->data.text.ch < '0' || ev->data.text.ch > '9')) return;
        field_edit(np_ctx.dlg_name, &np_ctx.dlg_name_len, 8, ev);
        if (cancel) { np_ctx.dialog = DLG_NONE; return; }
        if (go) {
            int line = 0, lines = 1;
            for (int i = 0; i < np_ctx.dlg_name_len; i++) line = line * 10 + (np_ctx.dlg_name[i] - '0');
            for (size_t i = 0; i < np_ctx.len; i++) if (np_ctx.text[i] == '\n') lines++;
            if (line < 1 || line > lines) { snprintf(np_ctx.dlg_error, sizeof(np_ctx.dlg_error), "The line number is beyond the total number of lines."); return; }
            np_ctx.dialog = DLG_NONE;
            goto_line(line);
        }
        return;
    }

    /* Open / Save As */
    int pw = w - 80 < 560 ? w - 80 : 560, ph = h - 60 < 380 ? h - 60 : 380;
    int px = (w - pw) / 2, py = (h - ph) / 2;
    int ly = py + 74, lh = ph - 74 - 92;
    if (key == WM_KEY_ESC) { np_ctx.dialog = DLG_NONE; np_ctx.after = AFTER_NOTHING; return; }
    if (key == WM_KEY_ENTER) { dlg_accept(); return; }
    if (key == WM_KEY_UP && np_ctx.dlg_sel > 0) { np_ctx.dlg_sel--; goto picked; }
    if (key == WM_KEY_DOWN && np_ctx.dlg_sel + 1 < np_ctx.dlg_count) { np_ctx.dlg_sel++; goto picked; }
    if (np_ctx.dlg_fresh && (ev->type == IE_TEXT_INPUT ||
                         (ev->type == IE_KEY_DOWN && key == WM_KEY_BACKSPACE))) {
        np_ctx.dlg_name[0] = 0;                     /* the suggested name is replaced */
        np_ctx.dlg_name_len = 0;
    }
    if (ev->type == IE_TEXT_INPUT || key == WM_KEY_BACKSPACE || ev->type == IE_MOUSE_DOWN) np_ctx.dlg_fresh = 0;
    if (field_edit(np_ctx.dlg_name, &np_ctx.dlg_name_len, (int)sizeof(np_ctx.dlg_name), ev)) { np_ctx.dlg_error[0] = 0; return; }
    if (ev->type != IE_MOUSE_DOWN || ev->data.mouse.button != 1) return;
    {
        int mx = ev->data.mouse.x, my = ev->data.mouse.y;
        if (ui_hit(mx, my, px + 16, py + 40, 30, 26)) {            /* up */
            char up[NP_PATH_LEN];
            snprintf(up, sizeof(up), "%s", np_ctx.dlg_dir);
            char *s = strrchr(up, '/');
            if (s && s != up) { *s = 0; dlg_load(up); }
            return;
        }
        if (ui_hit(mx, my, px + pw - 196, py + ph - 44, 90, 30)) { dlg_accept(); return; }
        if (ui_hit(mx, my, px + pw - 98, py + ph - 44, 80, 30)) { np_ctx.dialog = DLG_NONE; np_ctx.after = AFTER_NOTHING; return; }
        if (ui_hit(mx, my, px + 16, ly, pw - 32, lh)) {
            int i = np_ctx.dlg_scroll + (my - ly) / 22;
            if (i >= np_ctx.dlg_count) return;
            int dbl = i == np_ctx.dlg_click_idx && ev->timestamp - np_ctx.dlg_click_tick <= (uint32_t)ui_double_click_ticks();
            np_ctx.dlg_click_idx = dbl ? -1 : i;
            np_ctx.dlg_click_tick = ev->timestamp;
            np_ctx.dlg_sel = i;
            if (dbl) { dlg_accept(); return; }
            goto picked;
        }
        return;
    }
picked:
    if (np_ctx.dlg_sel >= 0 && !np_ctx.dlg_is_dir[np_ctx.dlg_sel]) {
        snprintf(np_ctx.dlg_name, sizeof(np_ctx.dlg_name), "%s", np_ctx.dlg_items[np_ctx.dlg_sel]);
        np_ctx.dlg_name_len = (int)strlen(np_ctx.dlg_name);
        np_ctx.dlg_fresh = 1;
    }
}

static void move_caret(int to, int extend)
{
    if (to < 0) to = 0;
    if (to > (int)np_ctx.len) to = (int)np_ctx.len;
    np_ctx.caret = to;
    if (!extend) np_ctx.anchor = to;
}

void notepad_event_callback(wm_window_t *win, wm_input_event_t *event)
{
    np_select_window(win);
    int x, y, w, h;
    wm_get_client(win, &x, &y, &w, &h);
    np_rect_t ta = text_area(w, h);
    int cols = text_cols(w), rows = text_rows(h);
    layout(cols);
    if (event->type == IE_MOUSE_WHEEL && !np_ctx.dialog) {
        np_ctx.scroll_row -= event->data.mouse.button;
        if (np_ctx.scroll_row > np_ctx.row_count - rows) np_ctx.scroll_row = np_ctx.row_count - rows;
        if (np_ctx.scroll_row < 0) np_ctx.scroll_row = 0;
        np_ctx.free_scroll = 1;
        return;
    }
    if (event->type == IE_KEY_DOWN || event->type == IE_TEXT_INPUT || event->type == IE_MOUSE_DOWN) np_ctx.free_scroll = 0;

    if (np_ctx.dialog) { dialog_event(event, w, h); return; }

    /* ---- find bar has the keyboard while open and focused ---- */
    if (np_ctx.find_open && np_ctx.find_field >= 0 && (event->type == IE_TEXT_INPUT || event->type == IE_KEY_DOWN)) {
        uint32_t key = event->type == IE_KEY_DOWN ? event->data.keyboard.key : 0;
        if (key == WM_KEY_ESC) { np_ctx.find_open = 0; return; }
        if (key == WM_KEY_ENTER) { if (np_ctx.find_field == 1) replace_one(); else find_next(1); return; }
        if (key == WM_KEY_TAB && np_ctx.replace_mode) { np_ctx.find_field ^= 1; return; }
        if (key == WM_KEY_F1 + 2) { find_next(1); return; }
        if (np_ctx.find_field == 0 ? field_edit(np_ctx.find, &np_ctx.find_len, (int)sizeof(np_ctx.find), event)
                               : field_edit(np_ctx.repl, &np_ctx.repl_len, (int)sizeof(np_ctx.repl), event))
            return;
        if (key == WM_KEY_DOWN || key == WM_KEY_UP) { np_ctx.find_field = -1; }
        else if (event->type == IE_KEY_DOWN && !(event->data.keyboard.mods & KMOD_CTRL)) return;
    }

    /* ---- mouse ---- */
    if (event->type == IE_MOUSE_DOWN) {
        int mx = event->data.mouse.x, my = event->data.mouse.y, button = event->data.mouse.button;
        if (my < NP_MENU_H) {
            for (int i = 0; i < 4; i++)
                if (button == 1 && ui_hit(mx, my, menu_x(i), 2, fb_text_width(g_menus[i]) + 12, NP_MENU_H - 4)) open_menu(i);
            return;
        }
        if (np_ctx.find_open && my < NP_MENU_H + NP_FIND_H) {           /* find bar */
            int fy = NP_MENU_H + 7, bx = 10 + 40 + 200 + 10;
            if (ui_hit(mx, my, 10, fy, 40 + 200, 26)) np_ctx.find_field = 0;
            if (np_ctx.replace_mode) {
                if (ui_hit(mx, my, bx, fy, 70 + 180, 26)) np_ctx.find_field = 1;
                bx += 70 + 180 + 10;
            }
            if (ui_hit(mx, my, bx, fy, 70, 26)) find_next(1);
            bx += 76;
            if (np_ctx.replace_mode) {
                if (ui_hit(mx, my, bx, fy, 80, 26)) replace_one();
                bx += 86;
                if (ui_hit(mx, my, bx, fy, 60, 26)) replace_all();
                bx += 66;
            }
            if (ui_hit(mx, my, bx, fy, 36, 26)) np_ctx.match_case = !np_ctx.match_case;
            if (ui_hit(mx, my, w - 32, fy, 28, 26)) np_ctx.find_open = 0;
            return;
        }
        if (my >= ta.y && my < ta.y + ta.h && mx >= w - NP_SCROLL_W) {   /* scrollbar */
            np_ctx.scroll_dragging = 1;
            int max = np_ctx.row_count - rows;
            if (max > 0) np_ctx.scroll_row = (my - ta.y) * max / (ta.h ? ta.h : 1);
            return;
        }
        if (my < ta.y || my >= ta.y + ta.h) return;
        if (np_ctx.find_open) np_ctx.find_field = -1;                        /* typing goes to the text */

        int pos = pos_from_mouse(mx, my, ta);
        if (button == 2) {
            if (pos < sel_start() || pos > sel_end() || !has_sel()) move_caret(pos, 0);
            ui_menu_item_t it[] = {
                { "Undo", M_UNDO, !np_ctx.undo_n, 0 }, { "Cut", M_CUT, !has_sel(), 1 }, { "Copy", M_COPY, !has_sel(), 0 },
                { "Paste", M_PASTE, 0, 0 }, { "Delete", M_DELETE, !has_sel(), 0 }, { "Select all", M_SELALL, 0, 1 },
            };
            ui_menu_open(x + mx, y + my, it, 6, do_menu, NULL);
            return;
        }
        if (button != 1) return;
        int dbl = pos == np_ctx.last_click_pos && event->timestamp - np_ctx.last_click_tick <= (uint32_t)ui_double_click_ticks();
        np_ctx.last_click_pos = dbl ? -1 : pos;
        np_ctx.last_click_tick = event->timestamp;
        if (dbl) {                                                  /* select the word */
            int a = pos, b = pos;
            while (a > 0 && is_word(np_ctx.text[a - 1])) a--;
            while (b < (int)np_ctx.len && is_word(np_ctx.text[b])) b++;
            np_ctx.anchor = a; np_ctx.caret = b;
            return;
        }
        move_caret(pos, (input_current_mods() & KMOD_SHIFT) ? 1 : 0);
        np_ctx.goal_x = -1;
        np_ctx.dragging = 1;
        return;
    }
    if (event->type == IE_MOUSE_MOVE) {
        int mx = event->data.mouse.x, my = event->data.mouse.y;
        if (np_ctx.scroll_dragging) {
            int max = np_ctx.row_count - rows;
            if (max > 0) {
                int r = (my - ta.y) * max / (ta.h ? ta.h : 1);
                np_ctx.scroll_row = r < 0 ? 0 : r > max ? max : r;
            }
        } else if (np_ctx.dragging) {
            if (my < ta.y && np_ctx.scroll_row > 0) np_ctx.scroll_row--;     /* auto-scroll */
            if (my >= ta.y + ta.h && np_ctx.scroll_row + rows < np_ctx.row_count) np_ctx.scroll_row++;
            np_ctx.caret = pos_from_mouse(mx, my, ta);
        }
        return;
    }
    if (event->type == IE_MOUSE_UP) { np_ctx.dragging = 0; np_ctx.scroll_dragging = 0; return; }

    /* ---- typing ---- */
    if (event->type == IE_TEXT_INPUT) {
        char ch = event->data.text.ch;
        if (ch >= 32 && ch < 127) replace_selection(&ch, 1);
        return;
    }
    if (event->type != IE_KEY_DOWN) return;

    uint32_t key = event->data.keyboard.key;
    int mods = event->data.keyboard.mods;
    int ctrl = mods & KMOD_CTRL, shift = mods & KMOD_SHIFT;
    char lk = (key < 128) ? (char)((key >= 'A' && key <= 'Z') ? key + 32 : key) : 0;

    if (ctrl && shift && lk == 'n') { np_open_new_window(0); return; }
    if (ctrl && lk) {
        switch (lk) {
        case 'n': do_menu(M_NEW, NULL); return;
        case 'o': do_menu(M_OPEN, NULL); return;
        case 's': do_menu(shift ? M_SAVEAS : M_SAVE, NULL); return;
        case 'z': undo(); return;
        case 'y': redo(); return;
        case 'x': do_menu(M_CUT, NULL); return;
        case 'c': copy_sel(); return;
        case 'v': paste(); return;
        case 'a': do_menu(M_SELALL, NULL); return;
        case 'f': do_menu(M_FIND, NULL); return;
        case 'h': do_menu(M_REPLACE, NULL); return;
        case 'g': do_menu(M_GOTO, NULL); return;
        default: break;
        }
    }

    int r = row_of(np_ctx.caret);
    if (np_ctx.goal_x < 0) np_ctx.goal_x = col_of(np_ctx.caret);
    int keep_goal = 0;

    switch (key) {
    case WM_KEY_ENTER:     replace_selection("\n", 1); break;
    case WM_KEY_TAB:       replace_selection("\t", 1); break;
    case WM_KEY_BACKSPACE:
        if (has_sel()) replace_selection("", 0);
        else if (np_ctx.caret > 0) {
            int from = ctrl ? word_left(np_ctx.caret) : np_ctx.caret - 1;
            np_ctx.last_edit_tick = 0;
            edit(from, np_ctx.caret - from, "", 0);
        }
        break;
    case WM_KEY_DELETE:
        if (has_sel()) replace_selection("", 0);
        else if (np_ctx.caret < (int)np_ctx.len) edit(np_ctx.caret, (ctrl ? word_right(np_ctx.caret) : np_ctx.caret + 1) - np_ctx.caret, "", 0);
        break;
    case WM_KEY_LEFT:
        if (has_sel() && !shift) move_caret(sel_start(), 0);
        else move_caret(ctrl ? word_left(np_ctx.caret) : np_ctx.caret - 1, shift);
        break;
    case WM_KEY_RIGHT:
        if (has_sel() && !shift) move_caret(sel_end(), 0);
        else move_caret(ctrl ? word_right(np_ctx.caret) : np_ctx.caret + 1, shift);
        break;
    case WM_KEY_UP:
        if (r > 0) move_caret(index_at(r - 1, np_ctx.goal_x), shift); else move_caret(0, shift);
        keep_goal = 1;
        break;
    case WM_KEY_DOWN:
        if (r + 1 < np_ctx.row_count) move_caret(index_at(r + 1, np_ctx.goal_x), shift); else move_caret((int)np_ctx.len, shift);
        keep_goal = 1;
        break;
    case WM_KEY_PGUP:
        move_caret(index_at(r - rows, np_ctx.goal_x), shift);
        np_ctx.scroll_row -= rows;
        keep_goal = 1;
        break;
    case WM_KEY_PGDN:
        move_caret(index_at(r + rows, np_ctx.goal_x), shift);
        np_ctx.scroll_row += rows;
        keep_goal = 1;
        break;
    case WM_KEY_HOME:      move_caret(ctrl ? 0 : np_ctx.rows[r], shift); break;
    case WM_KEY_END:       move_caret(ctrl ? (int)np_ctx.len : row_end(r), shift); break;
    case WM_KEY_F1 + 2:    do_menu(M_FINDNEXT, NULL); break;      /* F3 */
    case WM_KEY_F1 + 4:    insert_time_date(); break;             /* F5 */
    case WM_KEY_ESC:       if (np_ctx.find_open) np_ctx.find_open = 0; else np_ctx.anchor = np_ctx.caret; break;
    default: break;
    }
    if (!keep_goal) np_ctx.goal_x = -1;
}

/* ==========================================================================
 * Public API
 * ========================================================================== */
void notepad_window_closed(wm_window_t *win)
{
    np_select_window(win);
    np_state_t *state = np_current;
    if (state->window != win) return;
    stack_clear(state->undo, &state->undo_n);
    stack_clear(state->redo, &state->redo_n);
    np_free(state->text, state->cap);
    np_free(state->rows, (size_t)state->row_cap * sizeof(int));
    memset(state, 0, sizeof(*state));
    np_select_preferred();
}

wm_window_t *notepad_app_open(int x, int y, int w, int h)
{
    np_state_t *state = np_new_instance();
    if (!state) {
        notification_show("Notepad", "Eight independent Notepad windows are already open.", NOTIF_WARNING, 4000);
        return NULL;
    }
    np_current = state;
    memset(state, 0, sizeof(*state));
    np_ctx.wrap = 1;
    np_ctx.status_bar = 1;
    np_ctx.find_field = -1;
    np_ctx.last_click_pos = -1;
    reset_doc();

    wm_window_t *win = wm_create_window("Untitled - Notepad", x, y, w, h, WS_DEFAULT,
                                        notepad_draw_callback, notepad_event_callback);
    if (!win) {
        np_free(state->text, state->cap);
        np_free(state->rows, (size_t)state->row_cap * sizeof(int));
        memset(state, 0, sizeof(*state));
        np_select_preferred();
        return NULL;
    }
    win->icon = ICON_FILE;
    win->min_w = 420;
    win->min_h = 240;
    win->on_close_request = on_close_request;
    win->user_data = state;
    np_ctx.window = win;
    return win;
}

/* A file opened from Files gets its own Notepad window and document state. */
void notepad_open_file(const char *path)
{
    wm_window_t *win = desktop_app_launch_new(desktop_app_find("Notepad"));
    if (!win) return;
    np_select_window(win);
    guard(AFTER_OPEN_PATH, path);
    desktop_invalidate();
}

/* ==========================================================================
 * JARVIS control (kernel/ai_tools.c, tool "notepad"). Every action goes
 * through the same editing and saving code as the keyboard, so the window
 * shows exactly what happened, Undo works, and the reply describes the real
 * result (the file that was written, the title now shown).
 *
 *   type     insert text at the caret          write   replace the whole text
 *   append   add text at the end               read    the document's text
 *   save     save (path needed when Untitled)  save_as save under a new name
 *   new      empty document (unsaved changes are kept unless discard)
 *   undo / redo / select_all / clear / close / status
 * ========================================================================== */
/* What a person would say about the document now. */
static void np_ai_status(char *out, size_t n)
{
    int lines = np_ctx.len ? 1 : 0;
    for (size_t i = 0; i < np_ctx.len; i++) if (np_ctx.text[i] == '\n') lines++;
    const char *name = np_ctx.path[0] ? doc_name() : "the new document";
    if (!np_ctx.len) snprintf(out, n, "Notepad is open with %s, which is empty.", name);
    else snprintf(out, n, "Notepad now has %d line%s of text in %s%s.", lines, lines == 1 ? "" : "s", name,
                  np_ctx.modified ? (np_ctx.path[0] ? ", not saved yet" : ", not saved yet") : ", saved");
    if (np_ctx.dialog == DLG_UNSAVED) snprintf(out + strlen(out), n - strlen(out), " It is asking whether to save the changes.");
}

int notepad_ai(const char *action, const char *text, const char *path, int discard, char *out, size_t n)
{
    out[0] = 0;
    /* names a model may use for the same actions */
    static const struct { const char *from, *to; } alias[] = {
        { "type_text", "type" }, { "insert_text", "type" }, { "write_text", "type" }, { "enter", "type" }, { "add", "append" },
        { "set_text", "write" }, { "replace", "write" }, { "save_file", "save" }, { "saveas", "save_as" }, { "rename", "save_as" },
        { "open_file", "open" }, { "read_text", "read" }, { "get_text", "read" }, { "new_file", "new" }, { "exit", "close" },
    };
    for (size_t i = 0; i < sizeof(alias) / sizeof(alias[0]); i++)
        if (!strcmp(action, alias[i].from)) { action = alias[i].to; break; }
    if (!np_is_open()) desktop_app_launch(desktop_app_find("Notepad"));
    if (!np_is_open()) { snprintf(out, n, "error: Notepad could not be opened"); return -1; }
    np_select_preferred();
    wm_set_focused(np_ctx.window);
    int tl = text ? (int)strlen(text) : 0;
    int rc = 0;

    if (!strcmp(action, "type") || !strcmp(action, "insert")) {
        if (!tl) { snprintf(out, n, "error: give the text to type"); return -1; }
        replace_selection(text, tl);
    } else if (!strcmp(action, "append")) {
        if (!tl) { snprintf(out, n, "error: give the text to add"); return -1; }
        int at = (int)np_ctx.len;
        if (at && np_ctx.text[at - 1] != '\n' && text[0] != '\n') edit(at, 0, "\n", 1), at++;
        edit(at, 0, text, tl);
    } else if (!strcmp(action, "write") || !strcmp(action, "replace_all")) {
        edit(0, (int)np_ctx.len, text ? text : "", tl);
    } else if (!strcmp(action, "clear")) {
        edit(0, (int)np_ctx.len, "", 0);
    } else if (!strcmp(action, "select_all")) {
        np_ctx.anchor = 0; np_ctx.caret = (int)np_ctx.len;
    } else if (!strcmp(action, "undo")) {
        undo();
    } else if (!strcmp(action, "redo")) {
        redo();
    } else if (!strcmp(action, "read")) {
        size_t k = (size_t)snprintf(out, n, "%s:\n", np_ctx.path[0] ? np_ctx.path : "Untitled (not saved yet)");
        size_t take = np_ctx.len < n - k - 1 ? np_ctx.len : n - k - 1;
        if (k < n) { memcpy(out + k, np_ctx.text, take); out[k + take] = 0; }
        if (!np_ctx.len) snprintf(out + k, n - k, "(the document is empty)");
        desktop_invalidate();
        return 0;
    } else if (!strcmp(action, "save") || !strcmp(action, "save_as")) {
        int as = !strcmp(action, "save_as") || !np_ctx.path[0] || np_ctx.read_only;
        if (as && (!path || !path[0])) {
            snprintf(out, n, "error: the document has no name yet; say what to call it (save_as with a path)");
            return -1;
        }
        char p[NP_PATH_LEN];
        snprintf(p, sizeof(p), "%s", as ? path : np_ctx.path);
        if (as && !strchr(strrchr(p, '/') ? strrchr(p, '/') : p, '.') && strlen(p) + 4 < sizeof(p)) memcpy(p + strlen(p), ".txt", 5);
        if (np_ctx.dialog == DLG_SAVEAS || np_ctx.dialog == DLG_UNSAVED) np_ctx.dialog = DLG_NONE;
        rc = save_to(p);
        if (rc) { snprintf(out, n, "error: Notepad could not save %s (read-only drive, protected folder or disk full)", p); return -1; }
        snprintf(out, n, "Saved %s.", np_ctx.path);
        desktop_invalidate();
        return 0;
    } else if (!strcmp(action, "new")) {
        if (np_ctx.modified && np_ctx.len && !discard) {
            snprintf(out, n, "error: the current document has unsaved changes; save it first, or ask the user whether to discard them");
            return -1;
        }
        np_ctx.dialog = DLG_NONE;
        reset_doc(); update_title();
    } else if (!strcmp(action, "open")) {
        if (!path || !path[0] || !vfs_exists(path) || vfs_is_dir(path)) { snprintf(out, n, "error: no file %s", path ? path : ""); return -1; }
        if (np_ctx.modified && np_ctx.len && !discard) {
            snprintf(out, n, "error: the current document has unsaved changes; save it first, or ask the user whether to discard them");
            return -1;
        }
        np_ctx.dialog = DLG_NONE;
        if (load_file(path)) { snprintf(out, n, "error: %s could not be opened (not a text file?)", path); return -1; }
    } else if (!strcmp(action, "close")) {
        if (np_ctx.modified && np_ctx.len && !discard) {
            snprintf(out, n, "error: the document has unsaved changes; save it first, or ask the user whether to discard them");
            return -1;
        }
        np_ctx.modified = 0;
        wm_close_window(np_ctx.window);
        snprintf(out, n, "Closed Notepad.");
        desktop_invalidate();
        return 0;
    } else if (strcmp(action, "status")) {
        snprintf(out, n, "error: unknown Notepad action %s (type, append, write, read, save, save_as, new, open, undo, redo, select_all, clear, close, status)", action);
        return -1;
    }
    np_ctx.layout_dirty = 1;
    update_title();
    desktop_invalidate();
    np_ai_status(out, n);
    return rc;
}
