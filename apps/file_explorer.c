/*
 * =============================================================================
 * Kryzen OS — Files (apps/file_explorer.c)
 * Language: C17
 *
 * The file manager.
 *
 *   This PC        every drive (the JARVIS disk, each USB drive) with a
 *                  capacity bar, plus the main folders
 *   navigation     back / forward / up, a breadcrumb address bar (click a
 *                  part to jump there, or click the empty part to type a
 *                  path), a sidebar with Quick access, drives and the
 *                  Recycle Bin, and a search box that filters the folder
 *   views          details (sortable Name / Type / Size columns) or large
 *                  icons
 *   operations     new folder / text document, cut, copy, fx_paste, rename,
 *                  delete to the Recycle Bin, restore, empty, properties;
 *                  opening a package installs it, opening a program runs it
 *   keyboard       arrows, Enter, Backspace or Alt+Left (back), Alt+Right,
 *                  Alt+Up, F2 rename, Delete, F5 refresh, Ctrl+C/X/V,
 *                  Ctrl+F search
 *
 * USB drives are read-only: their files can be opened and copied onto the
 * JARVIS disk, but not changed.
 * =============================================================================
 */

#include "../kernel/kernel.h"
#include "../wm/wm.h"
#include "../desktop/ui.h"
#include <string.h>
#include <stdio.h>

void notepad_open_file(const char *path);       /* apps/notepad.c */
void desktop_files_changed(void);               /* desktop/desktop.c */
void apps_store_show_install(const char *path); /* apps/store.c */
void shell_open_path(const char *p);            /* apps/shell.c */
int shell_change_directory(const char *path);    /* apps/shell.c */

#define FX_MAX_FILES   256
#define FX_PATH_LEN    200
#define FX_NAME_LEN    96
#define FX_HISTORY     16
#define FX_TRASH       "/kryzen/trash"
#define FX_TRASH_MAX   64
#define LOC_THISPC     "::thispc"
#define FX_INSTANCE_MAX 8
#define FX_TAB_MAX      8
#define FX_TAB_H        30
#define FX_CLIP_MAX     64
#define FX_BOOKMARK_MAX 8
#define FX_PANE_W       232
#define FX_UNDO_MAX     32

#define TOOLBAR_H   46
#define CMDBAR_H    40
#define SIDEBAR_W   196
#define STATUS_H    26
#define ROW_H       26
#define HEADER_H    28
#define CELL_W      104
#define CELL_H      100
#define SIDE_ROW_H  28

enum { KIND_FOLDER, KIND_TEXT, KIND_PROGRAM, KIND_PACKAGE, KIND_IMAGE, KIND_AUDIO,
       KIND_MODEL, KIND_OTHER };
enum { SORT_NAME, SORT_TYPE, SORT_SIZE };
enum { VIEW_DETAILS, VIEW_ICONS, VIEW_LIST, VIEW_TILES, VIEW_CONTENT };

typedef struct {
    char name[FX_NAME_LEN];
    char path[FX_PATH_LEN];
    int  is_dir;
    int  kind;
    long size;
} fx_file_entry_t;

typedef struct { int x, y, w, h; } fx_rect_t;
typedef struct { const char *label; const char *path; icon_id_t icon; fx_rect_t r; } fx_side_item_t;
typedef struct { const char *label; int id; int enabled; fx_rect_t r; } fx_cmd_t;

typedef struct {
    int used;
    wm_window_t *window;
    char path[FX_PATH_LEN];                 /* current folder, or LOC_THISPC */
    fx_file_entry_t all[FX_MAX_FILES];
    int all_count;
    int shown[FX_MAX_FILES];                /* indices into all[] after search + sort */
    int shown_count;
    int selected;                           /* index into shown[] (or This PC tiles), -1 = none */
    int scroll;
    int free_scroll;            /* wheel moved the view: don't snap back to the selection */
    int view, sort, sort_desc, icon_size, show_hidden, show_extensions;
    int compact, show_checkboxes, preview_pane, info_pane, options_open;

    char back[FX_HISTORY][FX_PATH_LEN]; int back_n;
    char fwd[FX_HISTORY][FX_PATH_LEN];  int fwd_n;

    char search[48]; int search_len; int search_focus;
    char addr[FX_PATH_LEN]; int addr_len; int addr_focus;

    uint8_t selected_items[FX_MAX_FILES];
    int selection_anchor;

    int  renaming;
    char rename_buf[FX_NAME_LEN]; int rename_len; int rename_fresh;

    int  props_open;
    char props_path[FX_PATH_LEN];

    uint32_t last_click_tick; int last_click_idx;
    uint32_t storage_seen;

    drive_info_t drives[8]; int drive_count;

    /* hit areas from the last draw, in client coordinates */
    fx_side_item_t side[32]; int side_count;
    fx_cmd_t cmds[12]; int cmd_count;
    fx_rect_t crumbs[12]; char crumb_paths[12][FX_PATH_LEN]; int crumb_count;
    fx_rect_t pc_tiles[16]; char pc_paths[16][FX_PATH_LEN]; int pc_count;
    fx_rect_t col_name, col_type, col_size;
    char tabs[FX_TAB_MAX][FX_PATH_LEN];
    int tab_count, tab_active, tab_drag;
    int tab_dragging, tab_drag_x, tab_drag_y;
    fx_rect_t tab_rects[FX_TAB_MAX], tab_new_rect;
    int drag_item, drag_active, drag_x, drag_y;
    char drag_path[FX_PATH_LEN];
    uint32_t archive_pid;
    char archive_action[24];
} fx_state_t;

typedef struct { char paths[FX_CLIP_MAX][FX_PATH_LEN]; int count, cut; } fx_clipboard_t;
enum { FX_H_MOVE, FX_H_COPY, FX_H_CREATE_FILE, FX_H_CREATE_FOLDER, FX_H_TRASH, FX_H_RESTORE };
typedef struct { int kind; char from[FX_PATH_LEN], to[FX_PATH_LEN]; } fx_history_entry_t;
static fx_state_t fx_instances[FX_INSTANCE_MAX];
static fx_state_t *fx_context;
static fx_clipboard_t fx_clipboard;
static fx_history_entry_t fx_history[FX_UNDO_MAX];
static int fx_history_count, fx_history_cursor, fx_history_replaying;
#define FX (*fx_context)

static char fx_g_listing[32768];
static char fx_bookmark_paths[FX_BOOKMARK_MAX][FX_PATH_LEN];
static char fx_bookmark_names[FX_BOOKMARK_MAX][FX_NAME_LEN];
static const char *fx_leaf_of(const char *path);
static int fx_under(const char *path, const char *dir);
static int fx_at_thispc(void);
static int fx_in_trash(void);
static int fx_is_protected(const char *path);
static void fx_toast(const char *title, const char *body);
static void fx_history_push(int kind, const char *from, const char *to);
static int fx_history_can_undo(void) { return fx_history_cursor > 0; }
static int fx_history_can_redo(void) { return fx_history_cursor < fx_history_count; }
static void fx_history_undo(void);
static void fx_history_redo(void);
static int fx_trash_metadata_write(const char *trash_path, const char *origin);
static void fx_load_folder(void);
int file_explorer_bookmark_path(const char *path);
int file_explorer_restore_path(const char *trash_path);
int file_explorer_operation(const char *operation, const char *path, const char *to,
                            const char *name, const char *format, char *out, size_t n);

/* Where each item in the Recycle Bin came from. */
static struct { char trash_path[FX_PATH_LEN]; char origin[FX_PATH_LEN]; } fx_g_trash[FX_TRASH_MAX];

static fx_state_t *fx_find_state(wm_window_t *win)
{
    if (!win) return NULL;
    for (int i = 0; i < FX_INSTANCE_MAX; i++)
        if (fx_instances[i].used && fx_instances[i].window == win) return &fx_instances[i];
    return NULL;
}

static fx_state_t *fx_state_alloc(void)
{
    for (int i = 0; i < FX_INSTANCE_MAX; i++) if (!fx_instances[i].used) {
        memset(&fx_instances[i], 0, sizeof(fx_instances[i]));
        fx_instances[i].used = 1;
        fx_instances[i].selection_anchor = -1;
        fx_instances[i].tab_drag = -1;
        return &fx_instances[i];
    }
    return NULL;
}

static void fx_bind_window(wm_window_t *win)
{
    fx_state_t *state = fx_find_state(win);
    if (state) fx_context = state;
}

static void fx_public_context(void)
{
    if (g_wm_ctx.focused) fx_bind_window(g_wm_ctx.focused);
    if (fx_context && fx_context->used) return;
    for (int i = 0; i < FX_INSTANCE_MAX; i++) if (fx_instances[i].used) { fx_context = &fx_instances[i]; return; }
}

static int fx_path_in_clipboard(const char *path)
{
    for (int i = 0; i < fx_clipboard.count; i++) if (!strcmp(fx_clipboard.paths[i], path)) return 1;
    return 0;
}

static int fx_item_selected(int shown_index)
{
    return shown_index >= 0 && shown_index < FX_MAX_FILES && FX.selected_items[shown_index];
}

static void fx_selection_clear(void)
{
    memset(FX.selected_items, 0, sizeof(FX.selected_items));
    FX.selected = -1;
    FX.selection_anchor = -1;
}

static int fx_selection_count(void)
{
    int count = 0;
    for (int i = 0; i < FX.shown_count; i++) if (FX.selected_items[i]) count++;
    return count;
}

static void fx_selection_only(int i)
{
    memset(FX.selected_items, 0, sizeof(FX.selected_items));
    FX.selected = i;
    if (i >= 0 && i < FX.shown_count) FX.selected_items[i] = 1;
    FX.selection_anchor = i;
}

void file_explorer_window_closed(wm_window_t *win)
{
    fx_state_t *state = fx_find_state(win);
    if (!state) return;
    state->window = NULL;
    state->used = 0;
    if (fx_context == state) {
        fx_context = NULL;
        for (int i = 0; i < FX_INSTANCE_MAX; i++) if (fx_instances[i].used) { fx_context = &fx_instances[i]; break; }
    }
}

static int fx_bookmarks_load(void)
{
    static const char *const values[FX_BOOKMARK_MAX] = { "Folder0", "Folder1", "Folder2", "Folder3", "Folder4", "Folder5", "Folder6", "Folder7" };
    int count = 0;
    memset(fx_bookmark_paths, 0, sizeof(fx_bookmark_paths));
    memset(fx_bookmark_names, 0, sizeof(fx_bookmark_names));
    for (int i = 0; i < FX_BOOKMARK_MAX; i++) {
        if (reg_get_text("HKCU\\Software\\Kryzen OS\\Explorer", values[i], fx_bookmark_paths[i], FX_PATH_LEN) != 0 ||
            !vfs_is_dir(fx_bookmark_paths[i])) continue;
        snprintf(fx_bookmark_names[i], sizeof(fx_bookmark_names[i]), "%s", fx_leaf_of(fx_bookmark_paths[i]));
        count++;
    }
    return count;
}

static int fx_bookmark_find(const char *path)
{
    for (int i = 0; i < FX_BOOKMARK_MAX; i++)
        if (fx_bookmark_paths[i][0] && !strcmp(fx_bookmark_paths[i], path)) return i;
    return -1;
}

static void fx_bookmark_toggle(void)
{
    int r = file_explorer_bookmark_path(FX.path);
    if (r < 0) fx_toast("Quick access", "Could not change this folder bookmark.");
    else fx_toast("Quick access", r ? "Folder pinned." : "Folder unpinned.");
    fx_bookmarks_load();
    desktop_invalidate();
}

int file_explorer_bookmark_path(const char *path)
{
    static const char *const values[FX_BOOKMARK_MAX] = { "Folder0", "Folder1", "Folder2", "Folder3", "Folder4", "Folder5", "Folder6", "Folder7" };
    if (!path || !vfs_is_dir(path) || fx_under(path, FX_TRASH) || fx_is_protected(path) || fatfs_owns(path)) return -1;
    fx_bookmarks_load();
    int old = fx_bookmark_find(path);
    if (old >= 0) {
        if (reg_delete_value("HKCU\\Software\\Kryzen OS\\Explorer", values[old]) != 0 || reg_flush_checked() != 0) return -1;
        return 0;
    }
    int slot = -1;
    for (int i = 0; i < FX_BOOKMARK_MAX; i++) if (!fx_bookmark_paths[i][0]) { slot = i; break; }
    if (slot < 0) return -1;
    reg_open_key("HKCU\\Software\\Kryzen OS\\Explorer", 1);
    if (reg_set_sz("HKCU\\Software\\Kryzen OS\\Explorer", values[slot], path) != 0 || reg_flush_checked() != 0) return -1;
    return 1;
}

static int fx_setting_enabled(const char *name, int fallback)
{
    char value[16];
    if (reg_get_text("HKCU\\Software\\Kryzen OS\\Explorer", name, value, sizeof(value)) != 0)
        return fallback;
    return value[0] == '1' || value[0] == 't' || value[0] == 'T' || value[0] == 'y' || value[0] == 'Y';
}

static void fx_settings_load(fx_state_t *state)
{
    char value[16];
    state->show_hidden = fx_setting_enabled("ShowHidden", 0);
    state->show_extensions = fx_setting_enabled("ShowExtensions", 1);
    state->show_checkboxes = fx_setting_enabled("ShowCheckboxes", 0);
    state->compact = fx_setting_enabled("Compact", 0);
    state->preview_pane = fx_setting_enabled("PreviewPane", 0);
    state->info_pane = fx_setting_enabled("InfoPane", 0);
    if (state->preview_pane) state->info_pane = 0;
    state->view = VIEW_DETAILS;
    if (reg_get_text("HKCU\\Software\\Kryzen OS\\Explorer", "View", value, sizeof(value)) == 0 &&
        value[0] >= '0' && value[0] <= '4' && !value[1]) state->view = value[0] - '0';
    state->icon_size = 1;
    if (reg_get_text("HKCU\\Software\\Kryzen OS\\Explorer", "IconSize", value, sizeof(value)) == 0 &&
        value[0] >= '0' && value[0] <= '3' && !value[1]) state->icon_size = value[0] - '0';
}

static void fx_settings_save(void)
{
    int show_hidden = FX.show_hidden, show_extensions = FX.show_extensions;
    int show_checkboxes = FX.show_checkboxes, compact = FX.compact;
    int preview_pane = FX.preview_pane, info_pane = FX.info_pane;
    char view[8], icon_size[8];
    snprintf(view, sizeof(view), "%d", FX.view);
    snprintf(icon_size, sizeof(icon_size), "%d", FX.icon_size);
    reg_open_key("HKCU\\Software\\Kryzen OS\\Explorer", 1);
    reg_set_sz("HKCU\\Software\\Kryzen OS\\Explorer", "ShowHidden", show_hidden ? "1" : "0");
    reg_set_sz("HKCU\\Software\\Kryzen OS\\Explorer", "ShowExtensions", show_extensions ? "1" : "0");
    reg_set_sz("HKCU\\Software\\Kryzen OS\\Explorer", "ShowCheckboxes", show_checkboxes ? "1" : "0");
    reg_set_sz("HKCU\\Software\\Kryzen OS\\Explorer", "Compact", compact ? "1" : "0");
    reg_set_sz("HKCU\\Software\\Kryzen OS\\Explorer", "PreviewPane", preview_pane ? "1" : "0");
    reg_set_sz("HKCU\\Software\\Kryzen OS\\Explorer", "InfoPane", info_pane ? "1" : "0");
    reg_set_sz("HKCU\\Software\\Kryzen OS\\Explorer", "View", view);
    reg_set_sz("HKCU\\Software\\Kryzen OS\\Explorer", "IconSize", icon_size);
    reg_flush_checked();
    fx_state_t *saved = fx_context;
    for (int i = 0; i < FX_INSTANCE_MAX; i++) {
        fx_state_t *state = &fx_instances[i];
        if (!state->used || state == saved) continue;
        int reload = state->show_hidden != show_hidden;
        state->show_hidden = show_hidden;
        state->show_extensions = show_extensions;
        state->show_checkboxes = show_checkboxes;
        state->compact = compact;
        state->preview_pane = preview_pane;
        state->info_pane = info_pane;
        if (reload) { fx_context = state; fx_load_folder(); }
    }
    fx_context = saved;
}

/* ==========================================================================
 * Helpers
 * ========================================================================== */
static const char *fx_leaf_of(const char *path)
{
    const char *s = strrchr(path, '/');
    return s ? s + 1 : path;
}

static int fx_under(const char *path, const char *dir)
{
    size_t n = strlen(dir);
    return strncmp(path, dir, n) == 0 && (path[n] == '/' || path[n] == 0);
}

static int fx_at_thispc(void) { return strcmp(FX.path, LOC_THISPC) == 0; }
static int fx_in_trash(void)  { return fx_under(FX.path, FX_TRASH); }
static int fx_read_only_here(void) { return fx_at_thispc() || fatfs_owns(FX.path); }

static char fx_lc(char c) { return (c >= 'A' && c <= 'Z') ? (char)(c + 32) : c; }

static int fx_icmp(const char *a, const char *b)
{
    for (; *a && *b; a++, b++)
        if (fx_lc(*a) != fx_lc(*b)) return (int)fx_lc(*a) - (int)fx_lc(*b);
    return (int)fx_lc(*a) - (int)fx_lc(*b);
}

static int fx_icontains(const char *hay, const char *needle)
{
    if (!*needle) return 1;
    for (; *hay; hay++) {
        const char *h = hay, *n = needle;
        while (*h && *n && fx_lc(*h) == fx_lc(*n)) { h++; n++; }
        if (!*n) return 1;
    }
    return 0;
}

static int fx_ext_is(const char *name, const char *ext)
{
    const char *dot = strrchr(name, '.');
    return dot && fx_icmp(dot + 1, ext) == 0;
}

/* System folders the OS depends on cannot be moved or deleted. */
static int fx_is_protected(const char *path)
{
    if (!path || !*path) return 1;
    static const char *const fixed[] = {
        "/kryzen", "/kryzen/models", "/kryzen/bin", "/kryzen/logs", "/kryzen/data",
        "/kryzen/fonts", "/kryzen/screenshots", "/kryzen/desktop", "/kryzen/apps",
        "/kryzen/data/Downloads", FX_TRASH, "/kryzen/trash/.metadata",
    };
    for (size_t i = 0; i < sizeof(fixed) / sizeof(fixed[0]); i++)
        if (strcmp(path, fixed[i]) == 0) return 1;
    return fx_under(path, "/kryzen/models") || fx_under(path, "/kryzen/apps") ||
           fx_under(path, "/kryzen/trash/.metadata") || fatfs_owns(path);
}

static void fx_toast(const char *title, const char *body)
{
    notification_show(title, body, NOTIF_WARNING, 4000);
}

static void fx_history_push(int kind, const char *from, const char *to)
{
    if (fx_history_replaying) return;
    if (fx_history_cursor < fx_history_count) fx_history_count = fx_history_cursor;
    if (fx_history_count == FX_UNDO_MAX) {
        memmove(fx_history, fx_history + 1, sizeof(fx_history[0]) * (FX_UNDO_MAX - 1));
        fx_history_count--;
        if (fx_history_cursor) fx_history_cursor--;
    }
    fx_history_entry_t *entry = &fx_history[fx_history_count++];
    memset(entry, 0, sizeof(*entry));
    entry->kind = kind;
    snprintf(entry->from, sizeof(entry->from), "%s", from ? from : "");
    snprintf(entry->to, sizeof(entry->to), "%s", to ? to : "");
    fx_history_cursor = fx_history_count;
}

static void fx_format_size(uint64_t bytes, char *out, size_t n)
{
    if (bytes < 1024)                       snprintf(out, n, "%u bytes", (unsigned)bytes);
    else if (bytes < 1024 * 1024)           snprintf(out, n, "%u KB", (unsigned)((bytes + 1023) / 1024));
    else if (bytes < 1024ULL * 1024 * 1024) snprintf(out, n, "%u.%u MB", (unsigned)(bytes >> 20),
                                                     (unsigned)(((bytes & 0xFFFFF) * 10) >> 20));
    else                                    snprintf(out, n, "%u.%u GB", (unsigned)(bytes >> 30),
                                                     (unsigned)(((bytes & 0x3FFFFFFF) * 10) >> 30));
}

/* dir/name, or "name (2)", "name (3)" ... if taken. 0 on success. */
static int fx_unique_path(char *out, size_t n, const char *dir, const char *name)
{
    snprintf(out, n, "%s/%s", dir, name);
    if (!vfs_exists(out)) return 0;

    char stem[FX_NAME_LEN];
    const char *ext = strrchr(name, '.');
    size_t slen = (ext && ext != name) ? (size_t)(ext - name) : strlen(name);
    if (slen >= sizeof(stem)) slen = sizeof(stem) - 1;
    memcpy(stem, name, slen);
    stem[slen] = 0;
    if (!ext || ext == name) ext = "";
    for (int i = 2; i < 100; i++) {
        snprintf(out, n, "%s/%s (%d)%s", dir, stem, i, ext);
        if (!vfs_exists(out)) return 0;
    }
    return -1;
}

static int fx_classify(const char *path, const char *name, int is_dir)
{
    if (is_dir) return KIND_FOLDER;
    if (fx_ext_is(name, "jpk")) return KIND_PACKAGE;
    if (fx_ext_is(name, "txt") || fx_ext_is(name, "md") || fx_ext_is(name, "log") || fx_ext_is(name, "json") ||
        fx_ext_is(name, "html") || fx_ext_is(name, "htm") || fx_ext_is(name, "cfg") || fx_ext_is(name, "ini") ||
        fx_ext_is(name, "c") || fx_ext_is(name, "h") || fx_ext_is(name, "py") || fx_ext_is(name, "csv") ||
        fx_ext_is(name, "sh") || fx_ext_is(name, "xml"))
        return KIND_TEXT;
    if (fx_ext_is(name, "png") || fx_ext_is(name, "jpg") || fx_ext_is(name, "jpeg") || fx_ext_is(name, "bmp") ||
        fx_ext_is(name, "gif") || fx_ext_is(name, "webp"))
        return KIND_IMAGE;
    if (fx_ext_is(name, "wav") || fx_ext_is(name, "mp3") || fx_ext_is(name, "ogg") || fx_ext_is(name, "flac"))
        return KIND_AUDIO;
    if (fx_ext_is(name, "gguf") || fx_ext_is(name, "onnx") || fx_ext_is(name, "safetensors") ||
        fx_ext_is(name, "pth") || fx_ext_is(name, "pt") || fx_ext_is(name, "bin"))
        return KIND_MODEL;
    if (!strchr(name, '.') && user_is_program(path)) return KIND_PROGRAM;
    return KIND_OTHER;
}

static const char *fx_kind_name(const fx_file_entry_t *e, char *buf, size_t n)
{
    switch (e->kind) {
    case KIND_FOLDER:  return "File folder";
    case KIND_TEXT:    return "Text document";
    case KIND_PROGRAM: return "Program";
    case KIND_PACKAGE: return "JARVIS package";
    case KIND_IMAGE:   return "Image";
    case KIND_AUDIO:   return "Audio";
    case KIND_MODEL:   return "AI model file";
    default: {
        const char *dot = strrchr(e->name, '.');
        if (!dot || !dot[1]) return "File";
        size_t i = 0;
        for (dot++; *dot && i < 6; dot++) buf[i++] = (*dot >= 'a' && *dot <= 'z') ? (char)(*dot - 32) : *dot;
        snprintf(buf + i, n - i, " file");
        return buf;
    }
    }
}

static icon_id_t fx_kind_icon(int kind)
{
    switch (kind) {
    case KIND_FOLDER:  return ICON_FOLDER;
    case KIND_PROGRAM: return ICON_PROGRAM;
    case KIND_PACKAGE: return ICON_PACKAGE;
    default:           return ICON_FILE;
    }
}

/* Friendly name for a location: drive label for a drive root, else the leaf. */
static void fx_location_name(const char *path, char *out, size_t n)
{
    if (!strcmp(path, LOC_THISPC)) { snprintf(out, n, "This PC"); return; }
    if (!strcmp(path, FX_TRASH))   { snprintf(out, n, "Recycle Bin"); return; }
    if (!strcmp(path, "/kryzen/data")) { snprintf(out, n, "Home"); return; }
    if (!strcmp(path, "/kryzen/desktop")) { snprintf(out, n, "Desktop"); return; }
    for (int i = 0; i < FX.drive_count; i++) {
        if (FX.drives[i].mount[0] && !strcmp(FX.drives[i].mount, path)) {
            snprintf(out, n, "%s", FX.drives[i].name);
            return;
        }
    }
    snprintf(out, n, "%s", fx_leaf_of(path));
}

static int fx_window_open(void)
{
    return fx_context && FX.window != NULL;
}

/* ==========================================================================
 * Loading, sorting, filtering
 * ========================================================================== */
static int fx_entry_cmp(const fx_file_entry_t *a, const fx_file_entry_t *b)
{
    if (a->is_dir != b->is_dir) return b->is_dir - a->is_dir;          /* folders first */
    int r = 0;
    if (FX.sort == SORT_SIZE) r = (a->size > b->size) - (a->size < b->size);
    else if (FX.sort == SORT_TYPE) {
        char x[24], y[24];
        r = fx_icmp(fx_kind_name(a, x, sizeof(x)), fx_kind_name(b, y, sizeof(y)));
    }
    if (r == 0) r = fx_icmp(a->name, b->name);
    return FX.sort_desc ? -r : r;
}

static void fx_apply_filter(void)
{
    FX.shown_count = 0;
    for (int i = 0; i < FX.all_count; i++)
        if (fx_icontains(FX.all[i].name, FX.search)) FX.shown[FX.shown_count++] = i;
    for (int i = 1; i < FX.shown_count; i++) {
        int k = FX.shown[i], j = i - 1;
        while (j >= 0 && fx_entry_cmp(&FX.all[FX.shown[j]], &FX.all[k]) > 0) {
            FX.shown[j + 1] = FX.shown[j];
            j--;
        }
        FX.shown[j + 1] = k;
    }
    if (FX.selected >= FX.shown_count && !fx_at_thispc()) FX.selected = FX.shown_count - 1;
}

static void fx_load_folder(void)
{
    FX.all_count = 0;
    FX.drive_count = storage_list(FX.drives, 8);
    if (fx_at_thispc()) { fx_apply_filter(); return; }

    if (!strcmp(FX.path, FX_TRASH)) vfs_mkdir(FX_TRASH);
    if (vfs_list(FX.path, fx_g_listing, sizeof(fx_g_listing)) < 0) { fx_apply_filter(); return; }

    size_t dlen = strlen(FX.path);
    for (const char *p = fx_g_listing; *p && FX.all_count < FX_MAX_FILES;) {
        const char *eol = p;
        while (*eol && *eol != '\n') eol++;
        int is_dir = strncmp(p, "[dir] ", 6) == 0;
        int is_file = strncmp(p, "[file] ", 7) == 0;
        const char *full = p + (is_dir ? 6 : 7);
        size_t flen = (size_t)(eol - full);

        if ((is_dir || is_file) && flen > dlen + 1 && flen < FX_PATH_LEN &&
            strncmp(full, FX.path, dlen) == 0 && full[dlen] == '/') {
            const char *name = full + dlen + 1;
            size_t nlen = flen - dlen - 1;
            for (size_t i = 0; i < nlen; i++) {        /* deeper path => direct child folder */
                if (name[i] == '/') { nlen = i; flen = dlen + 1 + nlen; is_dir = 1; break; }
            }
            /* the Recycle Bin has its own sidebar entry; not listed in Local Disk */
            int known = flen == strlen(FX_TRASH) && !strncmp(full, FX_TRASH, flen);
            if (flen >= 14 && !strncmp(full, "/kryzen/system", 14)) known = 1;   /* hidden system folder */
            for (int d = 0; d < FX.drive_count && !known; d++)       /* other drives: in This PC */
                if (FX.drives[d].removable && FX.drives[d].mount[0] &&
                    strlen(FX.drives[d].mount) == flen && !strncmp(FX.drives[d].mount, full, flen))
                    known = 1;
            for (int k = 0; k < FX.all_count && !known; k++)
                if (strlen(FX.all[k].name) == nlen && !strncmp(FX.all[k].name, name, nlen)) known = 1;
            if (!known && nlen && nlen < FX_NAME_LEN && (FX.show_hidden || name[0] != '.')) {
                fx_file_entry_t *e = &FX.all[FX.all_count++];
                memcpy(e->name, name, nlen); e->name[nlen] = 0;
                memcpy(e->path, full, flen); e->path[flen] = 0;
                e->is_dir = is_dir;
                e->kind = fx_classify(e->path, e->name, is_dir);
                e->size = is_dir ? 0 : vfs_size(e->path);
            }
        }
        p = *eol ? eol + 1 : eol;
    }
    fx_apply_filter();
}

static void fx_update_title(void)
{
    char name[64], title[96];
    fx_location_name(FX.path, name, sizeof(name));
    snprintf(title, sizeof(title), "%s - Files", name);
    if (fx_window_open()) wm_set_title(FX.window, title);
}

/* Go somewhere. record = 1 pushes the current place on the back stack. */
static void fx_navigate(const char *path, int record)
{
    if (!path || !*path) path = LOC_THISPC;
    char target[FX_PATH_LEN];
    snprintf(target, sizeof(target), "%s", path);
    size_t l = strlen(target);
    while (l > 1 && target[l - 1] == '/') target[--l] = 0;

    if (!strcmp(target, FX_TRASH)) vfs_mkdir(FX_TRASH);
    if (vfs_is_private(target)) { fx_toast("Files", "That is a protected system folder."); return; }
    if (strcmp(target, LOC_THISPC) && !vfs_is_dir(target)) {
        fx_toast("Files", "That folder does not exist.");
        return;
    }
    if (record && strcmp(target, FX.path)) {
        if (FX.back_n == FX_HISTORY) {
            memmove(FX.back[0], FX.back[1], sizeof(FX.back[0]) * (FX_HISTORY - 1));
            FX.back_n--;
        }
        snprintf(FX.back[FX.back_n++], FX_PATH_LEN, "%s", FX.path);
        FX.fwd_n = 0;
    }
    snprintf(FX.path, sizeof(FX.path), "%s", target);
    if (FX.tab_count > 0 && FX.tab_active >= 0 && FX.tab_active < FX.tab_count)
        snprintf(FX.tabs[FX.tab_active], FX_PATH_LEN, "%s", target);
    fx_selection_clear();
    FX.scroll = 0;
    FX.renaming = -1;
    FX.props_open = 0;
    FX.search[0] = 0; FX.search_len = 0; FX.search_focus = 0;
    FX.addr_focus = 0;
    FX.last_click_idx = -1;
    fx_load_folder();
    fx_update_title();
    desktop_invalidate();
}

static void fx_switch_tab(int index)
{
    if (index < 0 || index >= FX.tab_count || index == FX.tab_active) return;
    FX.tab_active = index;
    FX.back_n = FX.fwd_n = 0;
    fx_navigate(FX.tabs[index], 0);
}

static void fx_new_tab(const char *path)
{
    if (FX.tab_count >= FX_TAB_MAX) { fx_toast("Files", "This window already has eight tabs."); return; }
    FX.tab_active = FX.tab_count++;
    snprintf(FX.tabs[FX.tab_active], FX_PATH_LEN, "%s", path && *path ? path : FX.path);
    FX.back_n = FX.fwd_n = 0;
    fx_navigate(FX.tabs[FX.tab_active], 0);
}

static void fx_close_tab(void)
{
    if (FX.tab_count <= 1) return;
    int old = FX.tab_active;
    for (int i = old; i + 1 < FX.tab_count; i++)
        snprintf(FX.tabs[i], FX_PATH_LEN, "%s", FX.tabs[i + 1]);
    FX.tab_count--;
    FX.tab_active = old < FX.tab_count ? old : FX.tab_count - 1;
    FX.back_n = FX.fwd_n = 0;
    fx_navigate(FX.tabs[FX.tab_active], 0);
}

static void fx_go_back(void)
{
    if (!FX.back_n) return;
    if (FX.fwd_n < FX_HISTORY) snprintf(FX.fwd[FX.fwd_n++], FX_PATH_LEN, "%s", FX.path);
    char p[FX_PATH_LEN];
    snprintf(p, sizeof(p), "%s", FX.back[--FX.back_n]);
    fx_navigate(p, 0);
}

static void fx_go_forward(void)
{
    if (!FX.fwd_n) return;
    if (FX.back_n < FX_HISTORY) snprintf(FX.back[FX.back_n++], FX_PATH_LEN, "%s", FX.path);
    char p[FX_PATH_LEN];
    snprintf(p, sizeof(p), "%s", FX.fwd[--FX.fwd_n]);
    fx_navigate(p, 0);
}

static void fx_go_up(void)
{
    if (fx_at_thispc()) return;
    for (int i = 0; i < FX.drive_count; i++)            /* drive root -> This PC */
        if (FX.drives[i].mount[0] && !strcmp(FX.drives[i].mount, FX.path)) { fx_navigate(LOC_THISPC, 1); return; }
    if (!strcmp(FX.path, FX_TRASH)) { fx_navigate(LOC_THISPC, 1); return; }
    char parent[FX_PATH_LEN];
    snprintf(parent, sizeof(parent), "%s", FX.path);
    char *s = strrchr(parent, '/');
    if (s && s != parent) { *s = 0; fx_navigate(parent, 1); }
    else fx_navigate(LOC_THISPC, 1);
}

/* Reload in place, keeping the selection by name. */
static void fx_reload(const char *select_name)
{
    char keep[FX_NAME_LEN] = "";
    if (select_name) snprintf(keep, sizeof(keep), "%s", select_name);
    else if (!fx_at_thispc() && FX.selected >= 0 && FX.selected < FX.shown_count)
        snprintf(keep, sizeof(keep), "%s", FX.all[FX.shown[FX.selected]].name);
    fx_load_folder();
    if (!fx_at_thispc()) {
        FX.selected = -1;
        for (int i = 0; keep[0] && i < FX.shown_count; i++)
            if (!strcmp(FX.all[FX.shown[i]].name, keep)) FX.selected = i;
    }
    desktop_invalidate();
}

void file_explorer_refresh(void)
{
    fx_state_t *saved = fx_context;
    for (int i = 0; i < FX_INSTANCE_MAX; i++) if (fx_instances[i].used && fx_instances[i].window) {
        fx_context = &fx_instances[i];
        fx_reload(NULL);
    }
    fx_context = saved && saved->used ? saved : NULL;
}

static fx_file_entry_t *fx_selected_entry(void)
{
    if (fx_at_thispc() || FX.selected < 0 || FX.selected >= FX.shown_count) return NULL;
    return &FX.all[FX.shown[FX.selected]];
}

/* ==========================================================================
 * Operations
 * ========================================================================== */
static void fx_open_entry(fx_file_entry_t *e)
{
    if (!e) return;
    if (e->is_dir) {
        char p[FX_PATH_LEN];
        snprintf(p, sizeof(p), "%s", e->path);
        fx_navigate(p, 1);
        return;
    }
    switch (e->kind) {
    case KIND_PACKAGE:
        apps_store_show_install(e->path);
        break;
    case KIND_PROGRAM:
        desktop_app_launch_new(desktop_app_find("Terminal"));
        if (!user_exec(e->path)) fx_toast("Run", "The program could not be started.");
        break;
    case KIND_AUDIO: case KIND_MODEL:
        fx_toast(e->name, "There is no app for this kind of file yet.");
        break;
    default:
        shell_open_path(e->path);              /* the app registered in HKEY_CLASSES_ROOT */
        break;
    }
}

static void fx_start_rename(void)
{
    fx_file_entry_t *e = fx_selected_entry();
    if (!e) return;
    if (fx_selection_count() > 1) {
        snprintf(FX.rename_buf, sizeof(FX.rename_buf), "File");
        FX.rename_len = 4;
        FX.rename_fresh = 1;
        FX.renaming = -2;
        return;
    }
    if (fx_is_protected(e->path)) {
        fx_toast("Rename", fatfs_owns(e->path) ? "USB drives are read-only." : "System folders cannot be renamed.");
        return;
    }
    FX.renaming = FX.selected;
    snprintf(FX.rename_buf, sizeof(FX.rename_buf), "%s", e->name);
    FX.rename_len = (int)strlen(FX.rename_buf);
    FX.rename_fresh = 1;
}

static void fx_commit_rename(void)
{
    int idx = FX.renaming;
    FX.renaming = -1;
    if (idx == -2) {
        if (!FX.rename_len || fx_read_only_here() || fx_in_trash()) return;
        int changed = 0, failed = 0, sequence = 1;
        for (int i = 0; i < FX.shown_count; i++) {
            if (!fx_item_selected(i)) continue;
            fx_file_entry_t *item = &FX.all[FX.shown[i]];
            if (fx_is_protected(item->path)) { failed++; continue; }
            const char *dot = strrchr(item->name, '.');
            if (dot == item->name) dot = NULL;
            char newname[FX_NAME_LEN], target[FX_PATH_LEN];
            snprintf(newname, sizeof(newname), "%s (%d)%s", FX.rename_buf, sequence++, dot ? dot : "");
            snprintf(target, sizeof(target), "%s/%s", FX.path, newname);
            if (vfs_exists(target) || vfs_rename(item->path, target) != 0) failed++;
            else { fx_history_push(FX_H_MOVE, item->path, target); changed++; }
        }
        desktop_files_changed();
        fx_selection_clear();
        fx_reload(NULL);
        if (failed) fx_toast("Batch rename", "Some selected items could not be renamed.");
        else if (changed) fx_toast("Batch rename", "All selected items were renamed.");
        return;
    }
    if (idx < 0 || idx >= FX.shown_count) return;
    fx_file_entry_t *e = &FX.all[FX.shown[idx]];
    if (!FX.rename_len || !strcmp(FX.rename_buf, e->name)) return;

    char target[FX_PATH_LEN];
    snprintf(target, sizeof(target), "%s/%s", FX.path, FX.rename_buf);
    if (vfs_exists(target)) { fx_toast("Rename", "An item with that name already exists here."); return; }
    if (vfs_rename(e->path, target) != 0) { fx_toast("Rename", "The item could not be renamed."); return; }
    fx_history_push(FX_H_MOVE, e->path, target);
    desktop_files_changed();
    fx_reload(FX.rename_buf);
}

/* Move to the Recycle Bin, remembering where it came from. */
int file_explorer_trash_path(const char *path)
{
    fx_public_context();
    char target[FX_PATH_LEN];
    if (!path || !*path || !vfs_exists(path) || fx_is_protected(path) || fx_under(path, FX_TRASH)) return -1;
    vfs_mkdir(FX_TRASH);
    if (fx_unique_path(target, sizeof(target), FX_TRASH, fx_leaf_of(path)) != 0 || vfs_rename(path, target) != 0)
        return -1;
    if (fx_trash_metadata_write(target, path) != 0) { vfs_rename(target, path); return -1; }
    for (int i = 0; i < FX_TRASH_MAX; i++) {
        if (!fx_g_trash[i].trash_path[0]) {
            snprintf(fx_g_trash[i].trash_path, FX_PATH_LEN, "%s", target);
            snprintf(fx_g_trash[i].origin, FX_PATH_LEN, "%s", path);
            break;
        }
    }
    for (int i = 0; i < fx_clipboard.count; i++) if (!strcmp(fx_clipboard.paths[i], path)) {
        fx_clipboard.paths[i][0] = 0;
        if (fx_clipboard.cut) {
            int n = 0;
            for (int k = 0; k < fx_clipboard.count; k++) if (fx_clipboard.paths[k][0]) {
                if (n != k) snprintf(fx_clipboard.paths[n], FX_PATH_LEN, "%s", fx_clipboard.paths[k]);
                n++;
            }
            fx_clipboard.count = n;
        }
        break;
    }
    fx_history_push(FX_H_TRASH, path, target);
    file_explorer_refresh();
    desktop_files_changed();
    return 0;
}

static const char *fx_trash_origin(const char *trash_path)
{
    for (int i = 0; i < FX_TRASH_MAX; i++)
        if (fx_g_trash[i].trash_path[0] && !strcmp(fx_g_trash[i].trash_path, trash_path)) return fx_g_trash[i].origin;
    static char origin[FX_PATH_LEN], data[FX_PATH_LEN * 2 + 4];
    uint32_t hash = 2166136261u;
    for (const char *p = trash_path; *p; p++) hash = (hash ^ (uint8_t)*p) * 16777619u;
    char meta[FX_PATH_LEN];
    snprintf(meta, sizeof(meta), "/kryzen/trash/.metadata/%08x", hash);
    int len = vfs_read_file(meta, data, sizeof(data) - 1);
    if (len <= 0) return NULL;
    data[len] = 0;
    char *saved_path = strchr(data, '\n');
    if (!saved_path) return NULL;
    *saved_path++ = 0;
    if (strcmp(data, trash_path)) return NULL;
    char *end = strchr(saved_path, '\n');
    if (end) *end = 0;
    snprintf(origin, sizeof(origin), "%s", saved_path);
    return origin[0] ? origin : NULL;
}

static void fx_trash_metadata_delete(const char *trash_path)
{
    uint32_t hash = 2166136261u;
    for (const char *p = trash_path; *p; p++) hash = (hash ^ (uint8_t)*p) * 16777619u;
    char meta[FX_PATH_LEN];
    snprintf(meta, sizeof(meta), "/kryzen/trash/.metadata/%08x", hash);
    vfs_delete(meta);
}

static int fx_trash_metadata_write(const char *trash_path, const char *origin)
{
    vfs_mkdir(FX_TRASH);
    vfs_mkdir("/kryzen/trash/.metadata");
    uint32_t hash = 2166136261u;
    for (const char *p = trash_path; *p; p++) hash = (hash ^ (uint8_t)*p) * 16777619u;
    char meta[FX_PATH_LEN], payload[FX_PATH_LEN * 2 + 4];
    snprintf(meta, sizeof(meta), "/kryzen/trash/.metadata/%08x", hash);
    snprintf(payload, sizeof(payload), "%s\n%s\n", trash_path, origin);
    return vfs_write_file(meta, payload, strlen(payload));
}

static int fx_history_apply(fx_history_entry_t *entry, int undo)
{
    char path[FX_PATH_LEN], parent[FX_PATH_LEN], leaf[FX_NAME_LEN], target[FX_PATH_LEN];
    int rc = -1;
    fx_history_replaying = 1;
    switch (entry->kind) {
    case FX_H_MOVE:
        if (undo) rc = !vfs_exists(entry->from) && vfs_exists(entry->to) ? vfs_rename(entry->to, entry->from) : -1;
        else rc = vfs_exists(entry->from) && !vfs_exists(entry->to) ? vfs_rename(entry->from, entry->to) : -1;
        break;
    case FX_H_COPY:
        if (undo) rc = vfs_exists(entry->to) ? vfs_delete(entry->to) : -1;
        else rc = vfs_exists(entry->from) && !vfs_exists(entry->to) ? vfs_copy(entry->from, entry->to) : -1;
        break;
    case FX_H_CREATE_FILE: case FX_H_CREATE_FOLDER:
        if (undo) {
            if (!vfs_exists(entry->to) || (entry->kind == FX_H_CREATE_FOLDER && vfs_count_children(entry->to) != 0) ||
                (entry->kind == FX_H_CREATE_FILE && vfs_size(entry->to) != 0)) rc = -1;
            else rc = vfs_delete(entry->to);
        } else if (!vfs_exists(entry->to)) {
            rc = entry->kind == FX_H_CREATE_FOLDER ? vfs_mkdir(entry->to) : vfs_create_file(entry->to);
        }
        break;
    case FX_H_TRASH:
        if (undo) {
            if (vfs_exists(entry->to) && !vfs_exists(entry->from) && vfs_rename(entry->to, entry->from) == 0) {
                fx_trash_metadata_delete(entry->to);
                for (int i = 0; i < FX_TRASH_MAX; i++) if (!strcmp(fx_g_trash[i].trash_path, entry->to)) fx_g_trash[i].trash_path[0] = 0;
                rc = 0;
            }
        } else if (vfs_exists(entry->from) && !vfs_exists(entry->to) && vfs_rename(entry->from, entry->to) == 0) {
            if (fx_trash_metadata_write(entry->to, entry->from) == 0) rc = 0;
            else vfs_rename(entry->to, entry->from);
        }
        break;
    case FX_H_RESTORE:
        if (undo) {
            if (vfs_exists(entry->to) && fx_unique_path(target, sizeof(target), FX_TRASH, fx_leaf_of(entry->to)) == 0 &&
                file_explorer_trash_path(entry->to) == 0) {
                snprintf(entry->from, sizeof(entry->from), "%s", target);
                rc = 0;
            }
        } else if (vfs_exists(entry->from)) {
            const char *saved = fx_trash_origin(entry->from);
            if (saved) {
                snprintf(path, sizeof(path), "%s", saved);
                snprintf(parent, sizeof(parent), "%s", path);
                char *slash = strrchr(parent, '/');
                if (slash && slash != parent) {
                    snprintf(leaf, sizeof(leaf), "%s", slash + 1);
                    *slash = 0;
                    if (fx_unique_path(target, sizeof(target), parent, leaf) == 0 && file_explorer_restore_path(entry->from) == 0) {
                        snprintf(entry->to, sizeof(entry->to), "%s", target);
                        rc = 0;
                    }
                }
            }
        }
        break;
    }
    fx_history_replaying = 0;
    return rc;
}

static void fx_history_undo(void)
{
    if (!fx_history_can_undo()) { fx_toast("Undo", "There is no file operation to undo."); return; }
    fx_history_entry_t *entry = &fx_history[fx_history_cursor - 1];
    if (fx_history_apply(entry, 1) != 0) { fx_toast("Undo", "The last file operation can no longer be undone safely."); return; }
    fx_history_cursor--;
    desktop_files_changed(); file_explorer_refresh();
    fx_toast("Undo", "Undid the last file operation.");
}

static void fx_history_redo(void)
{
    if (!fx_history_can_redo()) { fx_toast("Redo", "There is no file operation to redo."); return; }
    fx_history_entry_t *entry = &fx_history[fx_history_cursor];
    if (fx_history_apply(entry, 0) != 0) { fx_toast("Redo", "The last file operation can no longer be repeated safely."); return; }
    fx_history_cursor++;
    desktop_files_changed(); file_explorer_refresh();
    fx_toast("Redo", "Repeated the last file operation.");
}

static void fx_delete_selected(void)
{
    char paths[FX_CLIP_MAX][FX_PATH_LEN];
    int count = 0, failed = 0;
    for (int i = 0; i < FX.shown_count && count < FX_CLIP_MAX; i++)
        if (fx_item_selected(i)) snprintf(paths[count++], FX_PATH_LEN, "%s", FX.all[FX.shown[i]].path);
    if (!count) return;
    for (int i = 0; i < count; i++) {
        if (fx_in_trash()) {
            for (int k = 0; k < FX_TRASH_MAX; k++)
                if (!strcmp(fx_g_trash[k].trash_path, paths[i])) fx_g_trash[k].trash_path[0] = 0;
            fx_trash_metadata_delete(paths[i]);
            if (vfs_delete(paths[i]) != 0) failed++;
        } else if (fx_is_protected(paths[i])) failed++;
        else if (file_explorer_trash_path(paths[i]) != 0) failed++;
    }
    fx_selection_clear();
    fx_reload(NULL);
    if (failed) fx_toast("Delete", "Some selected items were protected or could not be removed.");
}

static void fx_restore_selected(void)
{
    char paths[FX_CLIP_MAX][FX_PATH_LEN];
    int count = 0, failed = 0;
    for (int i = 0; i < FX.shown_count && count < FX_CLIP_MAX; i++)
        if (fx_item_selected(i)) snprintf(paths[count++], FX_PATH_LEN, "%s", FX.all[FX.shown[i]].path);
    if (!count) {
        fx_file_entry_t *e = fx_selected_entry();
        if (e) snprintf(paths[count++], FX_PATH_LEN, "%s", e->path);
    }
    for (int i = 0; i < count; i++) if (file_explorer_restore_path(paths[i]) != 0) failed++;
    if (!count || failed) {
        fx_toast("Restore", failed && count > 1 ? "Some selected items could not be restored." :
                 "The item could not be restored to its recorded location.");
    }
    fx_reload(NULL);
}

int file_explorer_restore_path(const char *trash_path)
{
    if (!trash_path || !fx_under(trash_path, FX_TRASH) || fx_is_protected(trash_path) || !vfs_exists(trash_path)) return -1;
    const char *origin = fx_trash_origin(trash_path);
    if (!origin) return -1;
    char saved_origin[FX_PATH_LEN], dir[FX_PATH_LEN], target[FX_PATH_LEN];
    snprintf(saved_origin, sizeof(saved_origin), "%s", origin);
    snprintf(dir, sizeof(dir), "%s", saved_origin);
    char *s = strrchr(dir, '/');
    if (!s || s == dir) return -1;
    char leaf[FX_NAME_LEN]; snprintf(leaf, sizeof(leaf), "%s", s + 1);
    *s = 0;
    if (!vfs_is_dir(dir) || fx_unique_path(target, sizeof(target), dir, leaf) != 0 ||
        vfs_rename(trash_path, target) != 0) return -1;
    for (int i = 0; i < FX_TRASH_MAX; i++)
        if (!strcmp(fx_g_trash[i].trash_path, trash_path)) fx_g_trash[i].trash_path[0] = 0;
    fx_trash_metadata_delete(trash_path);
    fx_history_push(FX_H_RESTORE, trash_path, target);
    desktop_files_changed();
    file_explorer_refresh();
    return 0;
}

int file_explorer_permanent_delete_path(const char *path)
{
    if (!path || !*path || !vfs_exists(path) || fx_is_protected(path) || fatfs_owns(path)) return -1;
    int rc = vfs_delete(path);
    if (rc == 0) {
        if (fx_under(path, FX_TRASH)) fx_trash_metadata_delete(path);
        desktop_files_changed(); file_explorer_refresh();
    }
    return rc;
}

int file_explorer_empty_trash(void)
{
    fx_public_context();
    if (!fx_context) return 0;
    static char listing[8192];
    int removed = 0;
    size_t tlen = strlen(FX_TRASH);

    vfs_mkdir(FX_TRASH);
    for (int guard = 0; guard < 512; guard++) {
        if (vfs_list(FX_TRASH, listing, sizeof(listing)) < 0) break;
        char victim[FX_PATH_LEN] = "";
        for (const char *p = listing; *p && !victim[0];) {
            const char *eol = p;
            while (*eol && *eol != '\n') eol++;
            const char *full = strchr(p, '/');
            if (full && full < eol && (size_t)(eol - full) > tlen + 1 &&
                !strncmp(full, FX_TRASH, tlen) && full[tlen] == '/') {
                size_t n = tlen + 1;
                while (full + n < eol && full[n] != '/') n++;
                if (n < sizeof(victim)) { memcpy(victim, full, n); victim[n] = 0; }
            }
            p = *eol ? eol + 1 : eol;
        }
        if (!victim[0]) break;
        vfs_delete(victim);
        removed++;
    }
    for (int i = 0; i < FX_TRASH_MAX; i++) fx_g_trash[i].trash_path[0] = 0;
    notification_show("Recycle Bin", removed ? "The Recycle Bin has been emptied." : "The Recycle Bin is already empty.",
                      NOTIF_INFO, 3000);
    file_explorer_refresh();
    return removed;
}

static void fx_clip(int cut)
{
    fx_clipboard.count = 0;
    fx_clipboard.cut = cut;
    for (int i = 0; i < FX.shown_count && fx_clipboard.count < FX_CLIP_MAX; i++) {
        if (!fx_item_selected(i)) continue;
        fx_file_entry_t *e = &FX.all[FX.shown[i]];
        if (cut && fx_is_protected(e->path)) {
            fx_clipboard.count = 0;
            fx_toast("Cut", fatfs_owns(e->path) ? "USB drives are read-only: use Copy instead." : "System items cannot be moved.");
            return;
        }
        snprintf(fx_clipboard.paths[fx_clipboard.count++], FX_PATH_LEN, "%s", e->path);
    }
}

static void fx_paste(void)
{
    if (!fx_clipboard.count) return;
    if (fx_read_only_here() || fx_in_trash()) { fx_toast("Paste", "Items cannot be pasted here."); return; }
    int moved = 0, failed = 0, already_here = 0;
    char first[FX_NAME_LEN] = "";
    for (int i = 0; i < fx_clipboard.count; i++) {
        char src[FX_PATH_LEN], target[FX_PATH_LEN];
        snprintf(src, sizeof(src), "%s", fx_clipboard.paths[i]);
        if (!vfs_exists(src)) { failed++; continue; }
        if (fx_under(FX.path, src)) { failed++; continue; }
        const char *name = fx_leaf_of(src);
        if (fx_clipboard.cut) {
            char parent[FX_PATH_LEN];
            snprintf(parent, sizeof(parent), "%s", src);
            char *slash = strrchr(parent, '/');
            if (!slash) parent[0] = 0;
            else if (slash == parent) slash[1] = 0;
            else *slash = 0;
            if (!strcmp(parent, FX.path)) { already_here++; continue; }
        }
        if (fx_unique_path(target, sizeof(target), FX.path, name) != 0) { failed++; continue; }
        int rc = fx_clipboard.cut ? vfs_rename(src, target) : vfs_copy(src, target);
        if (rc != 0) { failed++; continue; }
        fx_history_push(fx_clipboard.cut ? FX_H_MOVE : FX_H_COPY, src, target);
        if (!first[0]) snprintf(first, sizeof(first), "%s", fx_leaf_of(target));
        moved++;
        if (fx_clipboard.cut) fx_clipboard.paths[i][0] = 0;
    }
    if (fx_clipboard.cut) {
        int n = 0;
        for (int i = 0; i < fx_clipboard.count; i++) if (fx_clipboard.paths[i][0]) {
            if (n != i) snprintf(fx_clipboard.paths[n], FX_PATH_LEN, "%s", fx_clipboard.paths[i]);
            n++;
        }
        fx_clipboard.count = n;
    }
    if (!moved) {
        fx_toast("Paste", already_here && !failed ? "Those cut items are already in this folder." :
                 "No clipboard items could be pasted here.");
        return;
    }
    desktop_files_changed();
    fx_reload(first);
    if (failed) fx_toast("Paste", "Some clipboard items could not be pasted.");
}

int file_explorer_create_in(const char *dir, int folder, char *out, size_t n)
{
    vfs_mkdir(dir);
    if (fx_unique_path(out, n, dir, folder ? "New folder" : "New Text Document.txt") != 0) return -1;
    if ((folder ? vfs_mkdir(out) : vfs_create_file(out)) != 0) return -1;
    fx_history_push(folder ? FX_H_CREATE_FOLDER : FX_H_CREATE_FILE, NULL, out);
    file_explorer_refresh();
    desktop_files_changed();
    return 0;
}

static void fx_new_item(int folder)
{
    char path[FX_PATH_LEN];
    if (fx_read_only_here() || fx_in_trash()) { fx_toast("New", "New items cannot be created here."); return; }
    if (file_explorer_create_in(FX.path, folder, path, sizeof(path)) != 0) {
        fx_toast("New", "The item could not be created.");
        return;
    }
    fx_reload(fx_leaf_of(path));
    fx_start_rename();
}

/* ==========================================================================
 * Commands and menus
 * ========================================================================== */
enum {
    C_NEW_FOLDER = 1, C_NEW_TEXT, C_CUT, C_COPY, C_PASTE, C_RENAME, C_DELETE, C_PROPS,
    C_OPEN, C_RESTORE, C_EMPTY, C_REFRESH, C_INSTALL, C_RUN, C_NEW_MENU,
    C_SORT_MENU, C_SORT_NAME, C_SORT_TYPE, C_SORT_SIZE, C_VIEW_TOGGLE, C_OPEN_TERMINAL,
    C_BATCH_RENAME, C_BOOKMARK, C_ARCHIVE_ZIP, C_ARCHIVE_TAR, C_EXTRACT,
    C_MORE_MENU, C_NEW_TAB, C_NEW_WINDOW, C_TOGGLE_HIDDEN, C_TOGGLE_EXTENSIONS,
    C_SELECT_ALL, C_SELECT_NONE, C_SELECT_INVERT, C_ICON_SIZE,
    C_DUPLICATE_TAB, C_CLOSE_TAB, C_TAB_WINDOW,
    C_VIEW_MENU, C_VIEW_DETAILS, C_VIEW_LIST, C_VIEW_TILES, C_VIEW_CONTENT,
    C_ICON_SMALL, C_ICON_MEDIUM, C_ICON_LARGE, C_ICON_XLARGE,
    C_TOGGLE_PREVIEW, C_TOGGLE_INFO, C_TOGGLE_CHECKBOXES, C_TOGGLE_COMPACT, C_UNDO, C_REDO,
    C_FOLDER_OPTIONS, C_RUN_ADMIN, C_OPEN_WITH_MENU, C_OPEN_WITH_APP_BASE = 6000,
};

static void fx_do_command(int id, void *ctx);
static char fx_open_with_path[FX_PATH_LEN];
static char fx_open_with_names[24][64];
static int fx_open_with_count;
static int fx_open_with_x, fx_open_with_y;

static void fx_open_with_menu(void)
{
    ui_menu_item_t items[24];
    int total = shell_open_with_count(fx_open_with_path);
    if (total > 23) total = 23;
    fx_open_with_count = 0;
    for (int i = 0; i < total; i++) {
        char name[64];
        if (shell_open_with_at(fx_open_with_path, i, name, sizeof(name)) < 0) continue;
        snprintf(fx_open_with_names[fx_open_with_count], sizeof(fx_open_with_names[0]), "%s", name);
        items[fx_open_with_count] = (ui_menu_item_t){ fx_open_with_names[fx_open_with_count], C_OPEN_WITH_APP_BASE + fx_open_with_count, 0, 0 };
        fx_open_with_count++;
    }
    if (!fx_open_with_count) {
        items[0] = (ui_menu_item_t){ "No installed compatible apps", C_OPEN_WITH_APP_BASE, 1, 0 };
        ui_menu_open(fx_open_with_x, fx_open_with_y, items, 1, fx_do_command, NULL);
        return;
    }
    ui_menu_open(fx_open_with_x, fx_open_with_y, items, fx_open_with_count, fx_do_command, NULL);
}

static int fx_linux_start(char **argv, int argc, const char *tool)
{
    char program[256];
    if (!linux_find_command(tool, program, sizeof(program))) return -1;
    return (int)linux_exec_as(LINUX_OWNER_UID, LINUX_OWNER_UID, program, argc, argv,
                              FX.path, NULL, 0);
}

static void fx_archive_start(int extract, int tar_format)
{
    if (FX.archive_pid) { fx_toast("Archive", "An archive operation is already running."); return; }
    if (fx_at_thispc() || fx_in_trash() || fx_read_only_here()) { fx_toast("Archive", "This location cannot be changed."); return; }
    if (extract) {
        fx_file_entry_t *e = fx_selected_entry();
        if (!e || e->is_dir) return;
        char *argv[8];
        int argc;
        if (fx_ext_is(e->name, "zip")) {
            argv[0] = "unzip"; argv[1] = "-o"; argv[2] = e->path; argv[3] = "-d"; argv[4] = FX.path; argc = 5;
            snprintf(FX.archive_action, sizeof(FX.archive_action), "Extract ZIP");
            int pid = fx_linux_start(argv, argc, "unzip");
            if (pid <= 0) { fx_toast("Archive", "The bundled unzip utility is unavailable."); return; }
            FX.archive_pid = (uint32_t)pid;
        } else if (fx_ext_is(e->name, "tar") || fx_ext_is(e->name, "tgz") || fx_ext_is(e->name, "gz")) {
            argv[0] = "tar"; argv[1] = "-xf"; argv[2] = e->path; argv[3] = "-C"; argv[4] = FX.path; argc = 5;
            snprintf(FX.archive_action, sizeof(FX.archive_action), "Extract TAR");
            int pid = fx_linux_start(argv, argc, "tar");
            if (pid <= 0) { fx_toast("Archive", "The bundled tar utility is unavailable."); return; }
            FX.archive_pid = (uint32_t)pid;
        } else { fx_toast("Archive", "Choose a .zip, .tar, .tgz or .gz archive."); return; }
        return;
    }

    int selected = 0;
    fx_file_entry_t *first = NULL;
    for (int i = 0; i < FX.shown_count; i++) if (fx_item_selected(i)) {
        if (!first) first = &FX.all[FX.shown[i]];
        selected++;
    }
    if (!selected || selected > 30) { fx_toast("Archive", "Select between one and thirty items."); return; }
    char archive_name[FX_NAME_LEN], archive_path[FX_PATH_LEN];
    snprintf(archive_name, sizeof(archive_name), "%s.%s", first->name, tar_format ? "tar" : "zip");
    if (fx_unique_path(archive_path, sizeof(archive_path), FX.path, archive_name) != 0) {
        fx_toast("Archive", "Could not choose a unique archive name."); return;
    }
    char *argv[36];
    char names[31][FX_NAME_LEN];
    int argc = 0;
    if (tar_format) { argv[argc++] = "tar"; argv[argc++] = "-cf"; }
    else { argv[argc++] = "zip"; argv[argc++] = "-r"; }
    argv[argc++] = (char *)fx_leaf_of(archive_path);
    argv[argc++] = "--";
    int n = 0;
    for (int i = 0; i < FX.shown_count && n < 30; i++) if (fx_item_selected(i)) {
        snprintf(names[n], sizeof(names[n]), "%s", FX.all[FX.shown[i]].name);
        argv[argc++] = names[n++];
    }
    int pid = fx_linux_start(argv, argc, tar_format ? "tar" : "zip");
    if (pid <= 0) { fx_toast("Archive", tar_format ? "The bundled tar utility is unavailable." : "The bundled zip utility is unavailable."); return; }
    FX.archive_pid = (uint32_t)pid;
    snprintf(FX.archive_action, sizeof(FX.archive_action), "Create archive");
}

static void fx_archive_poll(void)
{
    if (!FX.archive_pid) return;
    int code = 0;
    int r = proc_wait_child(kthread_current_pid(), (int32_t)FX.archive_pid, 1, NULL, &code);
    if (r == 0) return;
    FX.archive_pid = 0;
    if (r == 1 && code == 0) {
        desktop_files_changed();
        fx_reload(NULL);
        fx_toast("Archive", "Archive operation completed.");
    } else fx_toast("Archive", "Archive operation failed; check the selected items and available disk space.");
}

int file_explorer_archive_path(const char *path, const char *format)
{
    if (!path || !vfs_exists(path) || !format) return -1;
    int app = desktop_app_find("Files");
    desktop_app_launch(app);
    wm_window_t *win = desktop_app_active_window(app);
    fx_state_t *state = fx_find_state(win);
    if (!state) return -1;
    fx_context = state;
    int extract = !strcmp(format, "extract");
    if (extract && vfs_is_dir(path)) return -1;
    char folder[FX_PATH_LEN];
    snprintf(folder, sizeof(folder), "%s", path);
    if (!vfs_is_dir(path)) {
        char *slash = strrchr(folder, '/');
        if (!slash || slash == folder) snprintf(folder, sizeof(folder), "/");
        else *slash = 0;
    }
    fx_navigate(folder, 0);
    int selected = -1;
    for (int i = 0; i < FX.shown_count; i++)
        if (!strcmp(FX.all[FX.shown[i]].path, path)) { selected = i; break; }
    if (selected < 0) return -1;
    fx_selection_only(selected);
    if (extract) fx_archive_start(1, 0);
    else if (!strcmp(format, "zip")) fx_archive_start(0, 0);
    else if (!strcmp(format, "tar")) fx_archive_start(0, 1);
    else return -1;
    return FX.archive_pid ? 0 : -1;
}

static void fx_open_dropdown(int id)
{
    int x = 0, y = 0, wx, wy, ww, wh;
    for (int i = 0; i < FX.cmd_count; i++)
        if (FX.cmds[i].id == id) { x = FX.cmds[i].r.x; y = FX.cmds[i].r.y + FX.cmds[i].r.h; }
    wm_get_client(FX.window, &wx, &wy, &ww, &wh);
    if (id == C_NEW_MENU) {
        ui_menu_item_t items[2] = { { "Folder", C_NEW_FOLDER, 0, 0 }, { "Text document", C_NEW_TEXT, 0, 0 } };
        ui_menu_open(wx + x, wy + y + 2, items, 2, fx_do_command, NULL);
    } else if (id == C_SORT_MENU) {
        ui_menu_item_t items[3] = { { "Name", C_SORT_NAME, 0, 0 }, { "Type", C_SORT_TYPE, 0, 0 },
                                    { "Size", C_SORT_SIZE, 0, 0 } };
        ui_menu_open(wx + x, wy + y + 2, items, 3, fx_do_command, NULL);
    } else if (id == C_VIEW_MENU) {
        ui_menu_item_t items[9] = {
            { "Details", C_VIEW_DETAILS, 0, 0 }, { "List", C_VIEW_LIST, 0, 0 },
            { "Tiles", C_VIEW_TILES, 0, 0 }, { "Content", C_VIEW_CONTENT, 0, 0 },
            { "Small icons", C_ICON_SMALL, 0, 1 }, { "Medium icons", C_ICON_MEDIUM, 0, 0 },
            { "Large icons", C_ICON_LARGE, 0, 0 }, { "Extra large icons", C_ICON_XLARGE, 0, 0 },
            { "Icons", C_VIEW_TOGGLE, 0, 1 },
        };
        ui_menu_open(wx + x, wy + y + 2, items, 9, fx_do_command, NULL);
    } else {
        ui_menu_item_t items[20] = {
            { "Undo", C_UNDO, !fx_history_can_undo(), 0 },
            { "Redo", C_REDO, !fx_history_can_redo(), 0 },
            { "Select all", C_SELECT_ALL, fx_at_thispc(), 0 },
            { "Select none", C_SELECT_NONE, fx_at_thispc(), 0 },
            { "Invert selection", C_SELECT_INVERT, fx_at_thispc(), 0 },
            { "Batch rename", C_BATCH_RENAME, fx_selection_count() < 2 || fx_in_trash(), 0 },
            { "Compress to ZIP", C_ARCHIVE_ZIP, fx_selection_count() == 0 || fx_read_only_here() || fx_in_trash(), 0 },
            { "Compress to TAR", C_ARCHIVE_TAR, fx_selection_count() == 0 || fx_read_only_here() || fx_in_trash(), 0 },
            { "Extract archive", C_EXTRACT, !fx_selected_entry() || fx_selected_entry()->is_dir, 0 },
            { "Pin or unpin folder", C_BOOKMARK, fx_at_thispc() || fx_in_trash(), 0 },
            { FX.show_hidden ? "Hide hidden files" : "Show hidden files", C_TOGGLE_HIDDEN, 0, 0 },
            { FX.show_extensions ? "Hide extensions" : "Show extensions", C_TOGGLE_EXTENSIONS, 0, 0 },
            { "Open in Terminal", C_OPEN_TERMINAL, fx_at_thispc(), 0 },
            { "New window", C_NEW_WINDOW, 0, 0 },
            { FX.preview_pane ? "Hide preview pane" : "Show preview pane", C_TOGGLE_PREVIEW, 0, 1 },
            { FX.info_pane ? "Hide information pane" : "Show information pane", C_TOGGLE_INFO, 0, 0 },
            { FX.show_checkboxes ? "Hide item check boxes" : "Show item check boxes", C_TOGGLE_CHECKBOXES, 0, 1 },
            { FX.compact ? "Use comfortable spacing" : "Use compact spacing", C_TOGGLE_COMPACT, 0, 0 },
            { "Folder options...", C_FOLDER_OPTIONS, 0, 1 },
        };
        ui_menu_open(wx + x, wy + y + 2, items, 19, fx_do_command, NULL);
    }
}

static void fx_new_window_at(const char *path)
{
    int app = desktop_app_find("Files");
    desktop_app_launch_new(app);
    wm_window_t *win = desktop_app_active_window(app);
    fx_state_t *state = fx_find_state(win);
    if (state) { fx_context = state; fx_navigate(path, 0); }
}

static void fx_do_command(int id, void *ctx)
{
    (void)ctx;
    fx_file_entry_t *e = fx_selected_entry();
    switch (id) {
    case C_NEW_FOLDER: fx_new_item(1); break;
    case C_NEW_TEXT:   fx_new_item(0); break;
    case C_CUT:        fx_clip(1); break;
    case C_COPY:       fx_clip(0); break;
    case C_PASTE:      fx_paste(); break;
    case C_RENAME:     fx_start_rename(); break;
    case C_BATCH_RENAME: fx_start_rename(); break;
    case C_DELETE:     fx_delete_selected(); break;
    case C_RESTORE:    fx_restore_selected(); break;
    case C_EMPTY:      file_explorer_empty_trash(); break;
    case C_REFRESH:    fx_reload(NULL); break;
    case C_OPEN: case C_INSTALL: case C_RUN: fx_open_entry(e); break;
    case C_OPEN_WITH_MENU: fx_open_with_menu(); break;
    case C_RUN_ADMIN:
        if (e && lxapps_launcher_run_as_admin(e->path) != 0)
            fx_toast("Run as administrator", "This installed Linux app could not be started as root.");
        break;
    case C_PROPS:
        if (fx_at_thispc()) break;
        snprintf(FX.props_path, sizeof(FX.props_path), "%s", e ? e->path : FX.path);
        FX.props_open = 1;
        break;
    case C_SORT_NAME: case C_SORT_TYPE: case C_SORT_SIZE: {
        int s = id - C_SORT_NAME;
        if (FX.sort == s) FX.sort_desc = !FX.sort_desc; else { FX.sort = s; FX.sort_desc = 0; }
        fx_apply_filter();
        break;
    }
    case C_VIEW_TOGGLE: FX.view = FX.view == VIEW_DETAILS ? VIEW_ICONS : VIEW_DETAILS; FX.scroll = 0; fx_settings_save(); break;
    case C_VIEW_MENU: fx_open_dropdown(id); break;
    case C_VIEW_DETAILS: FX.view = VIEW_DETAILS; FX.scroll = 0; fx_settings_save(); break;
    case C_VIEW_LIST: FX.view = VIEW_LIST; FX.scroll = 0; fx_settings_save(); break;
    case C_VIEW_TILES: FX.view = VIEW_TILES; FX.scroll = 0; fx_settings_save(); break;
    case C_VIEW_CONTENT: FX.view = VIEW_CONTENT; FX.scroll = 0; fx_settings_save(); break;
    case C_ICON_SMALL: FX.view = VIEW_ICONS; FX.icon_size = 0; FX.scroll = 0; fx_settings_save(); break;
    case C_ICON_MEDIUM: FX.view = VIEW_ICONS; FX.icon_size = 1; FX.scroll = 0; fx_settings_save(); break;
    case C_ICON_LARGE: FX.view = VIEW_ICONS; FX.icon_size = 2; FX.scroll = 0; fx_settings_save(); break;
    case C_ICON_XLARGE: FX.view = VIEW_ICONS; FX.icon_size = 3; FX.scroll = 0; fx_settings_save(); break;
    case C_TOGGLE_PREVIEW: FX.preview_pane = !FX.preview_pane; if (FX.preview_pane) FX.info_pane = 0; fx_settings_save(); break;
    case C_TOGGLE_INFO: FX.info_pane = !FX.info_pane; if (FX.info_pane) FX.preview_pane = 0; fx_settings_save(); break;
    case C_TOGGLE_CHECKBOXES: FX.show_checkboxes = !FX.show_checkboxes; fx_settings_save(); break;
    case C_TOGGLE_COMPACT: FX.compact = !FX.compact; fx_settings_save(); break;
    case C_FOLDER_OPTIONS: FX.options_open = 1; break;
    case C_UNDO: fx_history_undo(); break;
    case C_REDO: fx_history_redo(); break;
    case C_OPEN_TERMINAL:
        shell_change_directory(e && e->is_dir ? e->path : FX.path);
        desktop_app_launch_new(desktop_app_find("Terminal"));
        break;
    case C_NEW_MENU: case C_SORT_MENU: case C_MORE_MENU: fx_open_dropdown(id); break;
    case C_BOOKMARK:
        if (e && e->is_dir) {
            int r = file_explorer_bookmark_path(e->path);
            fx_toast("Quick access", r < 0 ? "Could not change this folder bookmark." : r ? "Folder pinned." : "Folder unpinned.");
            fx_bookmarks_load();
        } else fx_bookmark_toggle();
        break;
    case C_ARCHIVE_ZIP: fx_archive_start(0, 0); break;
    case C_ARCHIVE_TAR: fx_archive_start(0, 1); break;
    case C_EXTRACT: fx_archive_start(1, 0); break;
    case C_NEW_TAB: fx_new_tab(FX.path); break;
    case C_DUPLICATE_TAB: fx_new_tab(FX.tabs[FX.tab_active]); break;
    case C_CLOSE_TAB: fx_close_tab(); break;
    case C_TAB_WINDOW: { char path[FX_PATH_LEN]; snprintf(path, sizeof(path), "%s", FX.tabs[FX.tab_active]); fx_new_window_at(path); break; }
    case C_NEW_WINDOW: { char path[FX_PATH_LEN]; snprintf(path, sizeof(path), "%s", FX.path); fx_new_window_at(path); break; }
    case C_TOGGLE_HIDDEN: FX.show_hidden = !FX.show_hidden; fx_settings_save(); fx_reload(NULL); break;
    case C_TOGGLE_EXTENSIONS: FX.show_extensions = !FX.show_extensions; fx_settings_save(); break;
    case C_SELECT_ALL:
        memset(FX.selected_items, 1, sizeof(FX.selected_items));
        FX.selected = FX.shown_count ? FX.shown_count - 1 : -1;
        FX.selection_anchor = 0;
        break;
    case C_SELECT_NONE: fx_selection_clear(); break;
    case C_SELECT_INVERT:
        for (int i = 0; i < FX.shown_count; i++) FX.selected_items[i] = !fx_item_selected(i);
        FX.selected = -1;
        for (int i = FX.shown_count - 1; i >= 0; i--) if (FX.selected_items[i]) { FX.selected = i; break; }
        break;
    case C_ICON_SIZE: FX.icon_size = (FX.icon_size + 1) % 4; FX.scroll = 0; fx_settings_save(); break;
    }
    if (id >= C_OPEN_WITH_APP_BASE && id < C_OPEN_WITH_APP_BASE + fx_open_with_count) {
        int i = id - C_OPEN_WITH_APP_BASE;
        shell_open_path_with(fx_open_with_path, fx_open_with_names[i]);
    }
    desktop_invalidate();
}

static void fx_build_commands(void)
{
    fx_file_entry_t *e = fx_selected_entry();
    int ro = fx_read_only_here(), sel = e != NULL;
    int n = 0;
#define CMD(l, i, en) do { FX.cmds[n].label = (l); FX.cmds[n].id = (i); FX.cmds[n].enabled = (en); n++; } while (0)
    if (fx_at_thispc()) {
        FX.cmd_count = 0;                       /* nothing to edit on This PC */
        return;
    }
    if (fx_in_trash()) {
        CMD("Restore", C_RESTORE, sel);
        CMD("Delete", C_DELETE, sel);
        CMD("Empty Recycle Bin", C_EMPTY, FX.all_count > 0);
    } else {
        CMD("New", C_NEW_MENU, !ro);
        CMD("Cut", C_CUT, sel && !ro);
        CMD("Copy", C_COPY, sel);
        CMD("Paste", C_PASTE, fx_clipboard.count && !ro);
        CMD("Rename", C_RENAME, sel && !ro);
        CMD("Delete", C_DELETE, sel && !ro);
        if (e && e->kind == KIND_PACKAGE) CMD("Install", C_INSTALL, 1);
        if (e && e->kind == KIND_PROGRAM) CMD("Run", C_RUN, 1);
    }
    CMD("Sort", C_SORT_MENU, !fx_at_thispc());
    CMD("View", C_VIEW_MENU, !fx_at_thispc());
    CMD("More", C_MORE_MENU, 1);
#undef CMD
    FX.cmd_count = n;
}

static void fx_context_menu(int sx, int sy)
{
    ui_menu_item_t items[20];
    int n = 0;
    fx_file_entry_t *e = fx_selected_entry();
    int ro = fx_read_only_here(), noclip = !fx_clipboard.count;

    if (e && fx_in_trash()) {
        items[n++] = (ui_menu_item_t){ "Restore", C_RESTORE, fx_trash_origin(e->path) == NULL, 0 };
        items[n++] = (ui_menu_item_t){ "Delete permanently", C_DELETE, 0, 0 };
        items[n++] = (ui_menu_item_t){ "Properties", C_PROPS, 0, 1 };
    } else if (e) {
        snprintf(fx_open_with_path, sizeof(fx_open_with_path), "%s", e->path);
        fx_open_with_x = sx + 22;
        fx_open_with_y = sy + 26;
        items[n++] = (ui_menu_item_t){ e->kind == KIND_PACKAGE ? "Install" : e->kind == KIND_PROGRAM ? "Run" : "Open",
                                       C_OPEN, 0, 0 };
        if (!e->is_dir && user_is_admin() && lxapps_launcher_can_run_as_admin(e->path))
            items[n++] = (ui_menu_item_t){ "Run as administrator", C_RUN_ADMIN, 0, 1 };
        items[n++] = (ui_menu_item_t){ "Cut", C_CUT, ro, 1 };
        items[n++] = (ui_menu_item_t){ "Copy", C_COPY, 0, 0 };
        items[n++] = (ui_menu_item_t){ "Paste", C_PASTE, noclip || ro, 0 };
        items[n++] = (ui_menu_item_t){ fx_selection_count() > 1 ? "Batch rename" : "Rename", C_RENAME, ro, 1 };
        items[n++] = (ui_menu_item_t){ "Delete", C_DELETE, ro, 0 };
        items[n++] = (ui_menu_item_t){ "Properties", C_PROPS, 0, 1 };
        if (!e->is_dir)
            items[n++] = (ui_menu_item_t){ "Open with...", C_OPEN_WITH_MENU, shell_open_with_count(e->path) == 0, 1 };
        if (!e->is_dir && (fx_ext_is(e->name, "zip") || fx_ext_is(e->name, "tar") || fx_ext_is(e->name, "tgz") || fx_ext_is(e->name, "gz")))
            items[n++] = (ui_menu_item_t){ "Extract here", C_EXTRACT, 0, 1 };
        if (e->is_dir) items[n++] = (ui_menu_item_t){ fx_bookmark_find(e->path) >= 0 ? "Unpin folder" : "Pin folder", C_BOOKMARK, 0, 1 };
        items[n++] = (ui_menu_item_t){ "Compress to ZIP", C_ARCHIVE_ZIP, ro, 0 };
        items[n++] = (ui_menu_item_t){ "Compress to TAR", C_ARCHIVE_TAR, ro, 0 };
        items[n++] = (ui_menu_item_t){ "Open in Terminal", C_OPEN_TERMINAL, 0, 1 };
    } else if (fx_in_trash()) {
        items[n++] = (ui_menu_item_t){ "Empty Recycle Bin", C_EMPTY, FX.all_count == 0, 0 };
        items[n++] = (ui_menu_item_t){ "Refresh", C_REFRESH, 0, 0 };
    } else if (!fx_at_thispc()) {
        items[n++] = (ui_menu_item_t){ "New folder", C_NEW_FOLDER, ro, 0 };
        items[n++] = (ui_menu_item_t){ "New text document", C_NEW_TEXT, ro, 0 };
        items[n++] = (ui_menu_item_t){ "Paste", C_PASTE, noclip || ro, 1 };
        items[n++] = (ui_menu_item_t){ "Select all", C_SELECT_ALL, 0, 1 };
        items[n++] = (ui_menu_item_t){ FX.view == VIEW_DETAILS ? "View: icons" : "View: details", C_VIEW_TOGGLE, 0, 1 };
        items[n++] = (ui_menu_item_t){ "Sort by name", C_SORT_NAME, 0, 0 };
        items[n++] = (ui_menu_item_t){ "Sort by size", C_SORT_SIZE, 0, 0 };
        items[n++] = (ui_menu_item_t){ "Refresh", C_REFRESH, 0, 0 };
        items[n++] = (ui_menu_item_t){ "Open Terminal", C_OPEN_TERMINAL, 0, 1 };
        items[n++] = (ui_menu_item_t){ "Pin folder", C_BOOKMARK, fx_bookmark_find(FX.path) >= 0, 0 };
        items[n++] = (ui_menu_item_t){ "Properties", C_PROPS, 0, 0 };
    } else {
        items[n++] = (ui_menu_item_t){ "Refresh", C_REFRESH, 0, 0 };
    }
    ui_menu_open(sx, sy, items, n, fx_do_command, NULL);
}

/* ==========================================================================
 * Drawing (all hit rectangles are stored relative to the client origin)
 * ========================================================================== */
static int fx_pane_width(int w)
{
    if (!FX.preview_pane && !FX.info_pane) return 0;
    int available = w - SIDEBAR_W - 430;
    if (available < 120) return 0;
    return available < FX_PANE_W ? available : FX_PANE_W;
}

static fx_rect_t fx_content_rect(int w, int h)
{
    int pane = fx_pane_width(w);
    return (fx_rect_t){ SIDEBAR_W, TOOLBAR_H + FX_TAB_H + CMDBAR_H, w - SIDEBAR_W - pane,
                        h - TOOLBAR_H - FX_TAB_H - CMDBAR_H - STATUS_H };
}

static int fx_row_height(void) { return FX.compact ? 20 : ROW_H; }
static int fx_is_icon_grid(void) { return FX.view == VIEW_ICONS; }
static int fx_is_tile_grid(void) { return FX.view == VIEW_TILES; }

static int fx_addr_width(int w) { return w - 148 - 222; }

static void fx_draw_toolbar(int x, int y, int w)
{
    fb_fill_rect(x, y, w, TOOLBAR_H, T(SURFACE));
    struct { glyph_id_t g; int on; } nav[4] = {
        { GLYPH_BACK, FX.back_n > 0 }, { GLYPH_FORWARD, FX.fwd_n > 0 },
        { GLYPH_UP, !fx_at_thispc() }, { GLYPH_REFRESH, 1 },
    };
    for (int i = 0; i < 4; i++)
        glyph_draw(nav[i].g, x + 12 + i * 34, y + 14, 18, nav[i].on ? T(TEXT) : T(TEXT_DIM), T(SURFACE));

    int ax = x + 148, aw = fx_addr_width(w);
    fb_fill_rounded_rect(ax, y + 8, aw, 30, 5, T(INPUT));
    fb_draw_rounded_rect(ax, y + 8, aw, 30, 5, FX.addr_focus ? T(ACCENT) : T(BORDER));
    FX.crumb_count = 0;
    if (FX.addr_focus) {
        ui_text_fit(ax + 10, y + 15, aw - 20, FX.addr, T(TEXT));
        int cx = ax + 10 + fb_text_width_n(FX.addr, FX.addr_len);
        if (cx < ax + aw - 6) fb_fill_rect(cx, y + 15, 1, 16, T(TEXT));
    } else {
        /* This PC > Local Disk > data > projects */
        static char parts[12][FX_PATH_LEN];
        int np = 0;
        snprintf(parts[np++], FX_PATH_LEN, "%s", LOC_THISPC);
        if (!fx_at_thispc()) {
            const char *root = "/kryzen";
            for (int i = 0; i < FX.drive_count; i++)                /* deepest matching drive root */
                if (FX.drives[i].mount[0] && fx_under(FX.path, FX.drives[i].mount) &&
                    strlen(FX.drives[i].mount) > strlen(root)) root = FX.drives[i].mount;
            if (fx_under(FX.path, FX_TRASH)) root = FX_TRASH;
            snprintf(parts[np++], FX_PATH_LEN, "%s", root);
            const char *p = FX.path + strlen(root);
            while (*p == '/' && np < 12) {
                const char *slash = strchr(p + 1, '/');
                size_t len = slash ? (size_t)(slash - FX.path) : strlen(FX.path);
                memcpy(parts[np], FX.path, len);
                parts[np][len] = 0;
                np++;
                p = slash ? slash : FX.path + strlen(FX.path);
            }
        }
        int cx = ax + 8;
        icon_draw(fx_at_thispc() ? ICON_PC : fatfs_owns(FX.path) ? ICON_USB : fx_in_trash() ? ICON_TRASH : ICON_DRIVE,
                  cx, y + 15, 16);
        cx += 24;
        for (int i = 0; i < np && cx < ax + aw - 30; i++) {
            char name[64];
            fx_location_name(parts[i], name, sizeof(name));
            int tw = fb_text_width(name);
            if (i) { fb_draw_text(cx, y + 15, ">", T(TEXT_DIM)); cx += 16; }
            fb_draw_text(cx, y + 15, name, i == np - 1 ? T(TEXT) : T(TEXT_DIM));
            FX.crumbs[FX.crumb_count] = (fx_rect_t){ cx - 4 - x, 8, tw + 8, 30 };
            snprintf(FX.crumb_paths[FX.crumb_count++], FX_PATH_LEN, "%s", parts[i]);
            cx += tw + 8;
        }
    }

    int sx = x + w - 212;
    fb_fill_rounded_rect(sx, y + 8, 200, 30, 5, T(INPUT));
    fb_draw_rounded_rect(sx, y + 8, 200, 30, 5, FX.search_focus ? T(ACCENT) : T(BORDER));
    glyph_draw(GLYPH_SEARCH, sx + 8, y + 15, 16, T(TEXT_DIM), T(INPUT));
    if (FX.search_len || FX.search_focus) {
        ui_text_fit(sx + 30, y + 15, 160, FX.search, T(TEXT));
        if (FX.search_focus) fb_fill_rect(sx + 31 + fb_text_width_n(FX.search, FX.search_len), y + 15, 1, 16, T(TEXT));
    } else {
        char name[64], hint[80];
        fx_location_name(FX.path, name, sizeof(name));
        snprintf(hint, sizeof(hint), "Search %s", name);
        ui_text_fit(sx + 30, y + 15, 160, hint, T(TEXT_DIM));
    }
}

static void fx_draw_cmdbar(int x, int y, int w)
{
    fx_build_commands();
    fb_fill_rect(x, y, w, CMDBAR_H, T(WINDOW));
    fb_fill_rect(x, y + CMDBAR_H - 1, w, 1, T(BORDER));
    int cx = x + 10;
    for (int i = 0; i < FX.cmd_count; i++) {
        fx_cmd_t *c = &FX.cmds[i];
        int dropdown = c->id == C_NEW_MENU || c->id == C_SORT_MENU || c->id == C_MORE_MENU || c->id == C_VIEW_MENU;
        int tw = fb_text_width(c->label) + 20 + (dropdown ? 14 : 0);
        if (c->id == C_SORT_MENU && i > 0) { fb_fill_rect(cx + 2, y + 10, 1, 20, T(BORDER)); cx += 10; }
        if (cx + tw > x + w - 8) { c->r = (fx_rect_t){ -100, -100, 0, 0 }; continue; }
        c->r = (fx_rect_t){ cx - x, TOOLBAR_H + FX_TAB_H + 6, tw, 28 };
        if ((c->id == C_NEW_MENU || c->id == C_INSTALL || c->id == C_RUN) && c->enabled)
            fb_fill_rounded_rect(cx, y + 6, tw, 28, 5, T(HOVER));
        fb_draw_text(cx + 10, y + 12, c->label, c->enabled ? T(TEXT) : T(TEXT_DIM));
        if (dropdown) fb_draw_text(cx + tw - 18, y + 12, "v", T(TEXT_DIM));
        cx += tw + 4;
    }
}

static void fx_draw_tabs(int x, int y, int w)
{
    fb_fill_rect(x, y, w, FX_TAB_H, T(SURFACE));
    fb_fill_rect(x, y + FX_TAB_H - 1, w, 1, T(BORDER));
    int left = 10;
    for (int i = 0; i < FX.tab_count; i++) {
        char label[64];
        if (!strcmp(FX.tabs[i], LOC_THISPC)) snprintf(label, sizeof(label), "This PC");
        else fx_location_name(FX.tabs[i], label, sizeof(label));
        int width = fb_text_width(label) + 34;
        if (width < 82) width = 82;
        if (width > 180) width = 180;
        if (left + width > w - 42) width = w - 42 - left;
        if (width < 48) { FX.tab_rects[i] = (fx_rect_t){ 0,0,0,0 }; continue; }
        FX.tab_rects[i] = (fx_rect_t){ left, TOOLBAR_H, width, FX_TAB_H };
        if (i == FX.tab_active) fb_fill_rounded_rect(x + left, y + 2, width - 2, FX_TAB_H - 3, 5, T(WINDOW));
        ui_text_fit(x + left + 12, y + 9, width - 30, label, i == FX.tab_active ? T(TEXT) : T(TEXT_DIM));
        if (i == FX.tab_active) fb_draw_text(x + left + width - 18, y + 8, "x", T(TEXT_DIM));
        left += width + 3;
    }
    for (int i = FX.tab_count; i < FX_TAB_MAX; i++) FX.tab_rects[i] = (fx_rect_t){ 0,0,0,0 };
    FX.tab_new_rect = (fx_rect_t){ left, TOOLBAR_H + 2, 28, FX_TAB_H - 4 };
    fb_fill_rounded_rect(x + left, y + 3, 26, FX_TAB_H - 6, 4, T(HOVER));
    fb_draw_text(x + left + 8, y + 8, "+", T(TEXT));
}

static void fx_draw_sidebar(int x, int y, int h)
{
    static const struct { const char *label; const char *path; icon_id_t icon; } quick[] = {
        { "Desktop",   "/kryzen/desktop",        ICON_PC },
        { "Documents", "/kryzen/data/Documents", ICON_FOLDER },
        { "Downloads", "/kryzen/data/Downloads", ICON_FOLDER },
        { "Programs",  "/kryzen/bin",            ICON_PROGRAM },
        { "Apps",      "/kryzen/apps",           ICON_STORE },
    };
    int top = TOOLBAR_H + FX_TAB_H + CMDBAR_H;           /* sidebar origin in client coordinates */

    fb_fill_rect(x, y, SIDEBAR_W, h, T(SURFACE));
    fb_fill_rect(x + SIDEBAR_W - 1, y, 1, h, T(BORDER));

    FX.side_count = 0;
    int ry = 8;
    fb_draw_text(x + 14, y + ry, "Quick access", T(TEXT_DIM));
    ry += 22;
    for (size_t i = 0; i < sizeof(quick) / sizeof(quick[0]); i++, ry += SIDE_ROW_H)
        FX.side[FX.side_count++] = (fx_side_item_t){ quick[i].label, quick[i].path, quick[i].icon,
                                                  { 0, top + ry, SIDEBAR_W, SIDE_ROW_H } };
    if (fx_bookmarks_load()) {
        ry += 6;
        fb_draw_text(x + 14, y + ry, "Pinned", T(TEXT_DIM));
        ry += 20;
        int shown = 0;
        for (int i = 0; i < FX_BOOKMARK_MAX && FX.side_count < 20 && shown < 4; i++) if (fx_bookmark_paths[i][0]) {
            FX.side[FX.side_count++] = (fx_side_item_t){ fx_bookmark_names[i], fx_bookmark_paths[i], ICON_FOLDER,
                                                        { 0, top + ry, SIDEBAR_W, SIDE_ROW_H } };
            ry += SIDE_ROW_H;
            shown++;
        }
    }
    ry += 8;
    FX.side[FX.side_count++] = (fx_side_item_t){ "This PC", LOC_THISPC, ICON_PC, { 0, top + ry, SIDEBAR_W, SIDE_ROW_H } };
    ry += SIDE_ROW_H;
    for (int i = 0; i < FX.drive_count && FX.side_count < 24; i++) {
        if (!FX.drives[i].mount[0]) continue;
        FX.side[FX.side_count++] = (fx_side_item_t){ FX.drives[i].name, FX.drives[i].mount,
                                                  FX.drives[i].removable ? ICON_USB : ICON_DRIVE,
                                                  { 14, top + ry, SIDEBAR_W - 14, SIDE_ROW_H } };
        ry += SIDE_ROW_H;
    }
    ry += 8;
    FX.side[FX.side_count++] = (fx_side_item_t){ "Recycle Bin", FX_TRASH, ICON_TRASH, { 0, top + ry, SIDEBAR_W, SIDE_ROW_H } };

    for (int i = 0; i < FX.side_count; i++) {
        fx_side_item_t *s = &FX.side[i];
        int sy = y + s->r.y - top;
        if (sy + SIDE_ROW_H > y + h) { s->r.w = 0; continue; }
        if (!strcmp(FX.path, s->path)) {
            fb_fill_rounded_rect(x + 6 + s->r.x, sy + 1, SIDEBAR_W - 13 - s->r.x, SIDE_ROW_H - 2, 4, T(HOVER));
            fb_fill_rounded_rect(x + 6 + s->r.x, sy + 8, 3, 12, 1, T(ACCENT));
        }
        icon_draw(s->icon, x + 16 + s->r.x, sy + 6, 16);
        ui_text_fit(x + 40 + s->r.x, sy + 6, SIDEBAR_W - 48 - s->r.x, s->label, T(TEXT));
    }
}

static void fx_draw_drive_tile(int x, int y, int w, drive_info_t *d, int selected)
{
    char buf[96], a[24], b[24];
    if (selected) fb_fill_rounded_rect(x, y, w, 70, 6, T(HOVER));
    icon_draw(d->removable ? ICON_USB : ICON_DRIVE, x + 10, y + 13, 44);
    snprintf(buf, sizeof(buf), "%s (%s)", d->name, d->device[0] ? d->device : "memory");
    ui_text_fit(x + 66, y + 8, w - 74, buf, T(TEXT));
    if (d->total && d->mount[0]) {
        int pct = (int)((d->total - d->free) * 100 / d->total);
        ui_progress(x + 66, y + 30, w - 80, 10, pct, T(BORDER), pct >= 90 ? T(DANGER) : T(ACCENT));
        fx_format_size(d->free, a, sizeof(a));
        fx_format_size(d->total, b, sizeof(b));
        snprintf(buf, sizeof(buf), "%s free of %s%s", a, b, d->read_only ? "  (read-only)" : "");
        ui_text_fit(x + 66, y + 46, w - 74, buf, T(TEXT_DIM));
    } else if (!d->mount[0]) {
        ui_text_fit(x + 66, y + 32, w - 74, "Format not supported (needs FAT32)", T(WARN));
    } else {
        ui_text_fit(x + 66, y + 32, w - 74, "No disk: files are not saved", T(TEXT_DIM));
    }
}

static void fx_draw_thispc(fx_rect_t c, int ox, int oy)
{
    static const struct { const char *label; const char *path; icon_id_t icon; } folders[] = {
        { "Desktop", "/kryzen/desktop", ICON_PC }, { "Documents", "/kryzen/data/Documents", ICON_FOLDER },
        { "Downloads", "/kryzen/data/Downloads", ICON_FOLDER }, { "Programs", "/kryzen/bin", ICON_PROGRAM },
        { "Apps", "/kryzen/apps", ICON_STORE }, { "Recycle Bin", FX_TRASH, ICON_TRASH },
    };
    int x = ox + c.x + 20, y = oy + c.y + 14, w = c.w - 40;
    int cols = w >= 600 ? 2 : 1, tw = (w - (cols - 1) * 12) / cols;
    FX.pc_count = 0;

    fb_draw_text_bold(x, y, "Devices and drives", T(TEXT));
    y += 26;
    for (int i = 0; i < FX.drive_count && FX.pc_count < 16; i++) {
        int tx = x + (i % cols) * (tw + 12), ty = y + (i / cols) * 78;
        fx_draw_drive_tile(tx, ty, tw, &FX.drives[i], FX.selected == FX.pc_count);
        FX.pc_tiles[FX.pc_count] = (fx_rect_t){ tx - ox, ty - oy, tw, 70 };
        snprintf(FX.pc_paths[FX.pc_count++], FX_PATH_LEN, "%s", FX.drives[i].mount);
    }
    y += ((FX.drive_count + cols - 1) / cols) * 78 + 12;

    if (y + 40 >= oy + c.y + c.h) return;
    fb_draw_text_bold(x, y, "Folders", T(TEXT));
    y += 26;
    int fcols = w / CELL_W;
    if (fcols < 1) fcols = 1;
    for (size_t i = 0; i < sizeof(folders) / sizeof(folders[0]) && FX.pc_count < 16; i++) {
        int fx0 = x + (int)(i % (size_t)fcols) * CELL_W, fy0 = y + (int)(i / (size_t)fcols) * 84;
        if (fy0 + 80 > oy + c.y + c.h) break;
        if (FX.selected == FX.pc_count) fb_fill_rounded_rect(fx0, fy0, CELL_W - 8, 80, 6, T(HOVER));
        icon_draw(folders[i].icon, fx0 + (CELL_W - 8 - 40) / 2, fy0 + 8, 40);
        ui_text_center(fx0, fy0 + 56, CELL_W - 8, folders[i].label, T(TEXT));
        FX.pc_tiles[FX.pc_count] = (fx_rect_t){ fx0 - ox, fy0 - oy, CELL_W - 8, 80 };
        snprintf(FX.pc_paths[FX.pc_count++], FX_PATH_LEN, "%s", folders[i].path);
    }
}

static int fx_visible_rows(fx_rect_t c)
{
    int r = (c.h - HEADER_H) / fx_row_height();
    return r < 1 ? 1 : r;
}

static int fx_icon_cols(fx_rect_t c)
{
    static const int sizes[4] = { 76, 104, 136, 172 };
    int cell = sizes[FX.icon_size & 3];
    int n = (c.w - 16) / cell;
    return n < 1 ? 1 : n;
}

static int fx_tile_width(fx_rect_t c)
{
    int n = c.w / 244;
    return n < 1 ? 1 : n;
}

/* Name, or the inline rename box when this item is being renamed. */
static void fx_draw_name(int x, int y, int box_w, fx_file_entry_t *e, int idx, uint32_t fg, int centered)
{
    if (idx != FX.renaming) {
        char display[FX_NAME_LEN];
        snprintf(display, sizeof(display), "%s", e->name);
        if (!FX.show_extensions && !e->is_dir) {
            char *dot = strrchr(display, '.');
            if (dot && dot != display) *dot = 0;
        }
        if (centered) {
            char s[16];
            size_t n = strlen(display);
            if (n > 12) { memcpy(s, display, 10); s[10] = '.'; s[11] = '.'; s[12] = 0; }
            else memcpy(s, display, n + 1);
            ui_text_center(x, y, box_w, s, fg);
        } else {
            ui_text_fit(x, y, box_w, display, fg);
        }
        return;
    }
    fb_fill_rect(x - 3, y - 3, box_w, 22, T(INPUT));
    fb_draw_rect(x - 3, y - 3, box_w, 22, T(ACCENT));
    if (FX.rename_fresh) {
        int sw = fb_text_width_n(FX.rename_buf, FX.rename_len) + 2;
        fb_fill_rect(x - 1, y, sw < box_w - 4 ? sw : box_w - 4, 16, T(ACCENT));
    }
    ui_text_fit(x, y, box_w - 8, FX.rename_buf, FX.rename_fresh ? T(ACCENT_TEXT) : T(TEXT));
    if (!FX.rename_fresh) fb_fill_rect(x + 1 + fb_text_width_n(FX.rename_buf, FX.rename_len), y, 1, 16, T(TEXT));
}

static void fx_draw_details(fx_rect_t c, int ox, int oy)
{
    int x = ox + c.x, y = oy + c.y;
    int type_x = c.w - 290, size_x = c.w - 110;
    char buf[32];

    fb_fill_rect(x, y + HEADER_H - 1, c.w, 1, T(BORDER));
    FX.col_name = (fx_rect_t){ c.x, c.y, type_x - 8, HEADER_H };
    FX.col_type = (fx_rect_t){ c.x + type_x - 8, c.y, size_x - type_x, HEADER_H };
    FX.col_size = (fx_rect_t){ c.x + size_x - 8, c.y, c.w - size_x + 8, HEADER_H };
    const char *names[3] = { "Name", "Type", "Size" };
    int xs[3] = { 40, type_x, size_x };
    for (int i = 0; i < 3; i++) {
        fb_draw_text(x + xs[i], y + 6, names[i], T(TEXT_DIM));
        if (FX.sort == i)
            fb_draw_text(x + xs[i] + fb_text_width(names[i]) + 6, y + 6, FX.sort_desc ? "v" : "^", T(ACCENT));
    }

    int rows = fx_visible_rows(c);
    if (FX.scroll > FX.shown_count - rows) FX.scroll = FX.shown_count - rows;
    if (FX.scroll < 0) FX.scroll = 0;
    if (FX.selected >= 0 && !FX.free_scroll) {
        if (FX.selected < FX.scroll) FX.scroll = FX.selected;
        if (FX.selected >= FX.scroll + rows) FX.scroll = FX.selected - rows + 1;
    }
    int row_h = fx_row_height();
    int ry = y + HEADER_H;
    for (int i = FX.scroll; i < FX.shown_count && i < FX.scroll + rows; i++, ry += row_h) {
        fx_file_entry_t *e = &FX.all[FX.shown[i]];
        int cut = fx_clipboard.cut && fx_path_in_clipboard(e->path);
        uint32_t fg = cut ? T(TEXT_DIM) : T(TEXT), dim = T(TEXT_DIM);
        if (fx_item_selected(i)) {
            fb_fill_rounded_rect(x + 4, ry + 1, c.w - 8, row_h - 2, 4, T(ACCENT));
            fg = dim = T(ACCENT_TEXT);
        }
        int off = 14;
        if (FX.show_checkboxes) {
            fb_draw_rect(x + 5, ry + (row_h - 10) / 2, 10, 10, fg);
            if (fx_item_selected(i)) fb_fill_rect(x + 7, ry + (row_h - 6) / 2, 6, 6, fg);
            off = 22;
        }
        icon_draw(fx_kind_icon(e->kind), x + off, ry + (row_h - 16) / 2, 16);
        fx_draw_name(x + off + 26, ry + (row_h - 16) / 2, type_x - off - 34, e, i, fg, 0);
        fb_draw_text(x + type_x, ry + (row_h - 16) / 2, fx_kind_name(e, buf, sizeof(buf)), dim);
        if (!e->is_dir && e->size >= 0) {
            fx_format_size((uint64_t)e->size, buf, sizeof(buf));
            fb_draw_text(x + size_x, ry + (row_h - 16) / 2, buf, dim);
        }
    }
}

static void fx_draw_icons(fx_rect_t c, int ox, int oy)
{
    static const int widths[4] = { 76, 104, 136, 172 };
    static const int heights[4] = { 76, 100, 132, 164 };
    static const int icons[4] = { 24, 40, 56, 72 };
    int cell_w = widths[FX.icon_size & 3], cell_h = heights[FX.icon_size & 3], icon = icons[FX.icon_size & 3];
    int cols = fx_icon_cols(c), rows = c.h / cell_h;
    if (rows < 1) rows = 1;
    int total_rows = (FX.shown_count + cols - 1) / cols;
    if (FX.scroll > total_rows - rows) FX.scroll = total_rows - rows;
    if (FX.scroll < 0) FX.scroll = 0;
    if (FX.selected >= 0 && !FX.free_scroll) {
        int r = FX.selected / cols;
        if (r < FX.scroll) FX.scroll = r;
        if (r >= FX.scroll + rows) FX.scroll = r - rows + 1;
    }
    for (int i = FX.scroll * cols; i < FX.shown_count && i < (FX.scroll + rows) * cols; i++) {
        fx_file_entry_t *e = &FX.all[FX.shown[i]];
        int cx = ox + c.x + 8 + (i % cols) * cell_w, cy = oy + c.y + 8 + (i / cols - FX.scroll) * cell_h;
        if (fx_item_selected(i)) fb_fill_rounded_rect(cx, cy, cell_w - 6, cell_h - 6, 6, T(HOVER));
        if (FX.show_checkboxes) {
            fb_draw_rect(cx + 3, cy + 3, 10, 10, T(TEXT_DIM));
            if (fx_item_selected(i)) fb_fill_rect(cx + 5, cy + 5, 6, 6, T(ACCENT));
        }
        icon_draw(fx_kind_icon(e->kind), cx + (cell_w - 6 - icon) / 2, cy + 6, icon);
        fx_draw_name(cx + 2, cy + icon + 14, cell_w - 10, e, i, T(TEXT), 1);
    }
}

static void fx_draw_list(fx_rect_t c, int ox, int oy, int content)
{
    int row_h = content ? 72 : fx_row_height();
    int rows = c.h / row_h;
    if (rows < 1) rows = 1;
    if (FX.scroll > FX.shown_count - rows) FX.scroll = FX.shown_count - rows;
    if (FX.scroll < 0) FX.scroll = 0;
    if (FX.selected >= 0 && !FX.free_scroll) {
        if (FX.selected < FX.scroll) FX.scroll = FX.selected;
        if (FX.selected >= FX.scroll + rows) FX.scroll = FX.selected - rows + 1;
    }
    int x = ox + c.x, y = oy + c.y + 4;
    for (int i = FX.scroll; i < FX.shown_count && i < FX.scroll + rows; i++, y += row_h) {
        fx_file_entry_t *e = &FX.all[FX.shown[i]];
        uint32_t fg = fx_clipboard.cut && fx_path_in_clipboard(e->path) ? T(TEXT_DIM) : T(TEXT);
        if (fx_item_selected(i)) fb_fill_rounded_rect(x + 4, y, c.w - 8, row_h - 2, 4, T(ACCENT));
        if (fx_item_selected(i)) fg = T(ACCENT_TEXT);
        int offset = FX.show_checkboxes ? 26 : 8;
        if (FX.show_checkboxes) {
            fb_draw_rect(x + 8, y + (row_h - 10) / 2, 10, 10, fg);
            if (fx_item_selected(i)) fb_fill_rect(x + 10, y + (row_h - 6) / 2, 6, 6, fg);
        }
        icon_draw(fx_kind_icon(e->kind), x + offset, y + (content ? 6 : (row_h - 16) / 2), content ? 30 : 16);
        fx_draw_name(x + offset + (content ? 42 : 24), y + (content ? 7 : (row_h - 16) / 2),
                     c.w - offset - 52, e, i, fg, 0);
        if (content) {
            char meta[96], size[24], type[32];
            if (!e->is_dir && e->size >= 0) fx_format_size((uint64_t)e->size, size, sizeof(size));
            else snprintf(size, sizeof(size), "%d items", vfs_count_children(e->path));
            const char *kind = fx_kind_name(e, type, sizeof(type));
            snprintf(meta, sizeof(meta), "%s  |  %s", kind, size);
            ui_text_fit(x + offset + 42, y + 34, c.w - offset - 52, meta, T(TEXT_DIM));
        }
    }
}

static void fx_draw_tiles(fx_rect_t c, int ox, int oy)
{
    int cols = fx_tile_width(c), tile_w = c.w / cols, tile_h = 78;
    int rows = c.h / tile_h;
    if (rows < 1) rows = 1;
    int total = (FX.shown_count + cols - 1) / cols;
    if (FX.scroll > total - rows) FX.scroll = total - rows;
    if (FX.scroll < 0) FX.scroll = 0;
    if (FX.selected >= 0 && !FX.free_scroll) {
        int r = FX.selected / cols;
        if (r < FX.scroll) FX.scroll = r;
        if (r >= FX.scroll + rows) FX.scroll = r - rows + 1;
    }
    for (int i = FX.scroll * cols; i < FX.shown_count && i < (FX.scroll + rows) * cols; i++) {
        fx_file_entry_t *e = &FX.all[FX.shown[i]];
        int tx = ox + c.x + 4 + (i % cols) * tile_w;
        int ty = oy + c.y + 4 + (i / cols - FX.scroll) * tile_h;
        fb_fill_rounded_rect(tx, ty, tile_w - 8, tile_h - 6, 5, fx_item_selected(i) ? T(ACCENT) : T(SURFACE));
        uint32_t fg = fx_item_selected(i) ? T(ACCENT_TEXT) : T(TEXT);
        int offset = FX.show_checkboxes ? 28 : 8;
        if (FX.show_checkboxes) {
            fb_draw_rect(tx + 7, ty + 8, 10, 10, fg);
            if (fx_item_selected(i)) fb_fill_rect(tx + 9, ty + 10, 6, 6, fg);
        }
        icon_draw(fx_kind_icon(e->kind), tx + offset, ty + 16, 36);
        fx_draw_name(tx + offset + 44, ty + 13, tile_w - offset - 58, e, i, fg, 0);
        char meta[64], size[24], type[32];
        if (!e->is_dir && e->size >= 0) fx_format_size((uint64_t)e->size, size, sizeof(size));
        else snprintf(size, sizeof(size), "%d items", vfs_count_children(e->path));
        const char *kind = fx_kind_name(e, type, sizeof(type));
        snprintf(meta, sizeof(meta), "%s  %s", kind, size);
        ui_text_fit(tx + offset + 44, ty + 40, tile_w - offset - 58, meta, fx_item_selected(i) ? T(ACCENT_TEXT) : T(TEXT_DIM));
    }
}

static void fx_draw_side_pane(int x, int y, int window_w, fx_rect_t c)
{
    int pw = fx_pane_width(window_w);
    if (!pw) return;
    int px = x + c.x + c.w, py = y + c.y, ph = c.h;
    fb_fill_rect(px, py, pw, ph, T(SURFACE));
    fb_fill_rect(px, py, 1, ph, T(BORDER));
    fx_file_entry_t *e = fx_selected_entry();
    char path[FX_PATH_LEN], buf[128];
    snprintf(path, sizeof(path), "%s", e ? e->path : FX.path);
    if (FX.info_pane) {
        fb_draw_text(px + 14, py + 14, "Information", T(TEXT));
        fb_fill_rect(px + 12, py + 38, pw - 24, 1, T(BORDER));
        ui_text_fit(px + 14, py + 52, pw - 28, fx_leaf_of(path), T(TEXT));
        ui_text_fit(px + 14, py + 78, pw - 28, path, T(TEXT_DIM));
        fb_draw_text(px + 14, py + 116, e && e->is_dir ? "Folder" : "File", T(TEXT));
        if (e && !e->is_dir && e->size >= 0) fx_format_size((uint64_t)e->size, buf, sizeof(buf));
        else snprintf(buf, sizeof(buf), e ? "%d items" : "%d items", e ? vfs_count_children(path) : FX.shown_count);
        fb_draw_text(px + 14, py + 142, buf, T(TEXT_DIM));
        fb_draw_text(px + 14, py + 176, fatfs_owns(path) ? "Read-only FAT volume" : "Kryzen virtual filesystem", T(TEXT_DIM));
        fb_draw_text(px + 14, py + 202, "No Unix mode bits or ACLs are stored.", T(TEXT_DIM));
        return;
    }
    fb_draw_text(px + 14, py + 14, "Preview", T(TEXT));
    fb_fill_rect(px + 12, py + 38, pw - 24, 1, T(BORDER));
    if (!e) { ui_text_fit(px + 14, py + 54, pw - 28, "Select a file to preview.", T(TEXT_DIM)); return; }
    if (e->is_dir) {
        snprintf(buf, sizeof(buf), "%d items", vfs_count_children(e->path));
        ui_text_fit(px + 14, py + 54, pw - 28, buf, T(TEXT_DIM));
        return;
    }
    if (e->kind != KIND_TEXT) {
        ui_text_fit(px + 14, py + 54, pw - 28, "No built-in preview for this file type.", T(TEXT_DIM));
        if (e->kind == KIND_IMAGE) ui_text_fit(px + 14, py + 82, pw - 28, "Open it in Photos to view the image.", T(TEXT_DIM));
        return;
    }
    static char preview[1500];
    int len = vfs_read_file(e->path, preview, sizeof(preview) - 1);
    if (len < 0) { ui_text_fit(px + 14, py + 54, pw - 28, "This file could not be read.", T(WARN)); return; }
    preview[len] = 0;
    int line = 0;
    for (char *p = preview; *p && line < 32 && py + 56 + line * 18 < py + ph - 10;) {
        char *end = strchr(p, '\n');
        if (end) *end = 0;
        ui_text_fit(px + 14, py + 54 + line * 18, pw - 28, p, T(TEXT_DIM));
        line++;
        if (!end) break;
        p = end + 1;
    }
}

static void fx_draw_options(int x, int y, int w, int h)
{
    if (!FX.options_open) return;
    int pw = 440, ph = 300, px = x + (w - pw) / 2, py = y + (h - ph) / 2;
    fb_blend_rect(x, y, w, h, 0x00000000, 96);
    fb_fill_rounded_rect(px, py, pw, ph, 8, T(MENU));
    fb_draw_rounded_rect(px, py, pw, ph, 8, T(BORDER));
    fb_draw_text(px + 20, py + 18, "Folder options", T(TEXT));
    fb_draw_text(px + 20, py + 44, "Choose what Files shows by default.", T(TEXT_DIM));
    const char *labels[] = { "Show hidden files", "Show file name extensions", "Show item check boxes", "Use compact spacing" };
    int values[] = { FX.show_hidden, FX.show_extensions, FX.show_checkboxes, FX.compact };
    for (int i = 0; i < 4; i++) {
        int yy = py + 80 + i * 34;
        fb_draw_rect(px + 22, yy, 14, 14, values[i] ? T(ACCENT) : T(BORDER));
        if (values[i]) fb_fill_rect(px + 25, yy + 3, 8, 8, T(ACCENT));
        fb_draw_text(px + 48, yy, labels[i], T(TEXT));
    }
    fb_draw_text(px + 20, py + 246, "Escape closes this window.", T(TEXT_DIM));
    ui_button(px + pw - 94, py + ph - 46, 74, 30, "Done", T(ACCENT), T(ACCENT_TEXT));
}

static void fx_draw_properties(int x, int y, int w, int h)
{
    int pw = 380, ph = 236;
    int px = x + (w - pw) / 2, py = y + (h - ph) / 2;
    const char *path = FX.props_path;
    int is_dir = vfs_is_dir(path);
    char buf[96], dir[FX_PATH_LEN], name[64];
    fx_file_entry_t tmp;
    memset(&tmp, 0, sizeof(tmp));
    snprintf(tmp.name, sizeof(tmp.name), "%s", fx_leaf_of(path));
    tmp.is_dir = is_dir;
    tmp.kind = fx_classify(path, tmp.name, is_dir);

    fb_blend_rect(x, y, w, h, 0x00000000, 90);
    fb_blend_rounded_rect(px + 2, py + 5, pw, ph, 8, 0x00000000, 80);
    fb_fill_rounded_rect(px, py, pw, ph, 8, T(BORDER));
    fb_fill_rounded_rect(px + 1, py + 1, pw - 2, ph - 2, 7, T(MENU));

    icon_draw(fx_kind_icon(tmp.kind), px + 20, py + 18, 32);
    fx_location_name(path, name, sizeof(name));
    ui_text_fit(px + 64, py + 18, pw - 80, name, T(TEXT));
    fb_draw_text(px + 64, py + 38, fx_kind_name(&tmp, buf, sizeof(buf)), T(TEXT_DIM));
    fb_fill_rect(px + 16, py + 66, pw - 32, 1, T(BORDER));

    snprintf(dir, sizeof(dir), "%s", path);
    char *s = strrchr(dir, '/');
    if (s && s != dir) *s = 0;
    fb_draw_text(px + 20, py + 80, "Location", T(TEXT_DIM));
    ui_text_fit(px + 110, py + 80, pw - 126, dir, T(TEXT));
    fb_draw_text(px + 20, py + 104, "Size", T(TEXT_DIM));
    long size = vfs_size(path);
    if (size >= 0) fx_format_size((uint64_t)size, buf, sizeof(buf)); else snprintf(buf, sizeof(buf), "-");
    fb_draw_text(px + 110, py + 104, buf, T(TEXT));
    fb_draw_text(px + 20, py + 128, "Contains", T(TEXT_DIM));
    if (is_dir) snprintf(buf, sizeof(buf), "%d item(s)", vfs_count_children(path));
    else snprintf(buf, sizeof(buf), "-");
    fb_draw_text(px + 110, py + 128, buf, T(TEXT));
    fb_draw_text(px + 20, py + 152, "Access", T(TEXT_DIM));
    fb_draw_text(px + 110, py + 152, fatfs_owns(path) ? "Read-only (USB drive)" :
                 fx_is_protected(path) ? "System item" : "Read and write", T(TEXT));
    ui_button(px + pw - 100, py + ph - 46, 84, 30, "OK", T(ACCENT), T(ACCENT_TEXT));
}

static void fx_draw_status(int x, int y, int w)
{
    char left[96], right[96], a[24], b[24];
    fb_fill_rect(x, y, w, STATUS_H, T(SURFACE));
    fb_fill_rect(x, y, w, 1, T(BORDER));

    if (fx_at_thispc()) {
        snprintf(left, sizeof(left), "%d drive%s", FX.drive_count, FX.drive_count == 1 ? "" : "s");
    } else {
        int n = snprintf(left, sizeof(left), "%d item%s", FX.shown_count, FX.shown_count == 1 ? "" : "s");
        int selected = fx_selection_count();
        uint64_t total = 0;
        for (int i = 0; i < FX.shown_count; i++) if (fx_item_selected(i) && !FX.all[FX.shown[i]].is_dir && FX.all[FX.shown[i]].size > 0)
            total += (uint64_t)FX.all[FX.shown[i]].size;
        if (selected && total) {
            fx_format_size(total, a, sizeof(a));
            snprintf(left + n, sizeof(left) - (size_t)n, "    %d selected, %s", selected, a);
        } else if (selected) {
            snprintf(left + n, sizeof(left) - (size_t)n, "    %d selected", selected);
        }
    }
    fb_draw_text(x + 12, y + 5, left, T(TEXT_DIM));

    right[0] = 0;
    if (fx_clipboard.count) {
        snprintf(right, sizeof(right), "%s %d item%s", fx_clipboard.cut ? "Cut" : "Copied", fx_clipboard.count,
                 fx_clipboard.count == 1 ? "" : "s");
    } else if (!fx_at_thispc()) {
        for (int i = FX.drive_count - 1; i >= 0; i--) {
            if (FX.drives[i].mount[0] && fx_under(FX.path, FX.drives[i].mount) && FX.drives[i].total) {
                fx_format_size(FX.drives[i].free, a, sizeof(a));
                fx_format_size(FX.drives[i].total, b, sizeof(b));
                snprintf(right, sizeof(right), "%s free of %s", a, b);
                break;
            }
        }
    }
    if (right[0]) fb_draw_text(x + w - 12 - fb_text_width(right), y + 5, right, T(TEXT_DIM));
}

void explorer_draw_callback(wm_window_t *win, uint32_t *framebuffer)
{
    (void)framebuffer;
    fx_bind_window(win);
    if (!fx_context) return;
    fx_archive_poll();
    int x, y, w, h;
    wm_get_client(win, &x, &y, &w, &h);

    /* A drive was plugged in or removed: refresh; leave a drive that is gone. */
    if (FX.storage_seen != g_storage_generation) {
        FX.storage_seen = g_storage_generation;
        if (!fx_at_thispc() && !vfs_is_dir(FX.path) && !fx_in_trash()) {
            fx_toast("Files", "The drive was removed.");
            FX.back_n = FX.fwd_n = 0;
            fx_navigate(LOC_THISPC, 0);
        } else {
            fx_reload(NULL);
        }
    }

    fx_rect_t c = fx_content_rect(w, h);
    fx_draw_toolbar(x, y, w);
    fx_draw_tabs(x, y + TOOLBAR_H, w);
    fx_draw_cmdbar(x, y + TOOLBAR_H + FX_TAB_H, w);
    fx_draw_sidebar(x, y + TOOLBAR_H + FX_TAB_H + CMDBAR_H, c.h);

    fb_fill_rect(x + c.x, y + c.y, c.w, c.h, T(WINDOW));
    fb_clip_t saved = fb_get_clip();
    fb_set_clip(x + c.x, y + c.y, c.w, c.h);
    if (fx_at_thispc()) fx_draw_thispc(c, x, y);
    else if (FX.view == VIEW_ICONS) fx_draw_icons(c, x, y);
    else if (FX.view == VIEW_TILES) fx_draw_tiles(c, x, y);
    else if (FX.view == VIEW_LIST) fx_draw_list(c, x, y, 0);
    else if (FX.view == VIEW_CONTENT) fx_draw_list(c, x, y, 1);
    else fx_draw_details(c, x, y);
    if (!fx_at_thispc() && FX.shown_count == 0) {
        const char *msg = FX.search_len ? "No items match your search." :
                          fx_in_trash() ? "The Recycle Bin is empty." : "This folder is empty.";
        ui_text_center(x + c.x, y + c.y + 60, c.w, msg, T(TEXT_DIM));
    }
    fb_restore_clip(saved);

    fx_draw_side_pane(x, y, w, c);
    fx_draw_status(x, y + h - STATUS_H, w);
    if (FX.props_open) fx_draw_properties(x, y, w, h);
    if (FX.options_open) fx_draw_options(x, y, w, h);
    if (FX.renaming == -2) {
        int pw = 420, ph = 142, px = x + (w - pw) / 2, py = y + (h - ph) / 2;
        fb_blend_rect(x, y, w, h, 0x00000000, 96);
        fb_fill_rounded_rect(px, py, pw, ph, 8, T(MENU));
        fb_draw_rounded_rect(px, py, pw, ph, 8, T(BORDER));
        fb_draw_text(px + 20, py + 18, "Batch rename selected items", T(TEXT));
        fb_draw_text(px + 20, py + 42, "Each name receives a number; file extensions are kept.", T(TEXT_DIM));
        fb_fill_rounded_rect(px + 20, py + 68, pw - 40, 30, 4, T(INPUT));
        fb_draw_rounded_rect(px + 20, py + 68, pw - 40, 30, 4, T(ACCENT));
        ui_text_fit(px + 30, py + 76, pw - 60, FX.rename_buf, T(TEXT));
        fb_draw_text(px + 30 + fb_text_width_n(FX.rename_buf, FX.rename_len), py + 76, "|", T(ACCENT));
        fb_draw_text(px + 20, py + 112, "Enter applies    Esc cancels", T(TEXT_DIM));
    }
}

/* ==========================================================================
 * Input
 * ========================================================================== */
static int fx_rhit(fx_rect_t r, int mx, int my) { return ui_hit(mx, my, r.x, r.y, r.w, r.h); }

static int fx_item_at(fx_rect_t c, int mx, int my)
{
    if (fx_at_thispc()) {
        for (int i = 0; i < FX.pc_count; i++) if (fx_rhit(FX.pc_tiles[i], mx, my)) return i;
        return -1;
    }
    if (FX.view == VIEW_ICONS) {
        static const int widths[4] = { 76, 104, 136, 172 };
        static const int heights[4] = { 76, 100, 132, 164 };
        int cell_w = widths[FX.icon_size & 3], cell_h = heights[FX.icon_size & 3];
        int cols = fx_icon_cols(c);
        if (mx < c.x + 8 || my < c.y + 8) return -1;
        int col = (mx - c.x - 8) / cell_w, row = (my - c.y - 8) / cell_h;
        if (col >= cols) return -1;
        int i = (row + FX.scroll) * cols + col;
        return i < FX.shown_count ? i : -1;
    }
    if (FX.view == VIEW_TILES) {
        int cols = fx_tile_width(c), tile_w = c.w / cols, tile_h = 78;
        if (mx < c.x + 4 || my < c.y + 4) return -1;
        int col = (mx - c.x - 4) / tile_w, row = (my - c.y - 4) / tile_h;
        if (col >= cols) return -1;
        int i = (row + FX.scroll) * cols + col;
        return i < FX.shown_count ? i : -1;
    }
    if (FX.view == VIEW_LIST || FX.view == VIEW_CONTENT) {
        int row_h = FX.view == VIEW_CONTENT ? 72 : fx_row_height();
        if (my < c.y + 4) return -1;
        int i = FX.scroll + (my - c.y - 4) / row_h;
        return i < FX.shown_count ? i : -1;
    }
    if (my < c.y + HEADER_H) return -1;
    int i = FX.scroll + (my - c.y - HEADER_H) / fx_row_height();
    return i < FX.shown_count ? i : -1;
}

static void fx_activate(int idx)
{
    if (fx_at_thispc()) {
        if (idx < 0 || idx >= FX.pc_count) return;
        if (!FX.pc_paths[idx][0]) {
            fx_toast("Files", "This drive's format is not supported yet (only FAT32 and FAT16).");
            return;
        }
        char p[FX_PATH_LEN];
        snprintf(p, sizeof(p), "%s", FX.pc_paths[idx]);
        fx_navigate(p, 1);
        return;
    }
    if (idx >= 0 && idx < FX.shown_count) fx_open_entry(&FX.all[FX.shown[idx]]);
}

static int fx_text_edit(char *buf, int *len, int max, wm_input_event_t *ev)
{
    if (ev->type == IE_TEXT_INPUT) {
        char ch = ev->data.text.ch;
        if (ch >= 32 && ch < 127 && *len < max - 1) { buf[(*len)++] = ch; buf[*len] = 0; return 1; }
        return 0;
    }
    if (ev->type == IE_KEY_DOWN && ev->data.keyboard.key == WM_KEY_BACKSPACE) {
        if (*len) buf[--(*len)] = 0;
        return 1;
    }
    return 0;
}

void explorer_event_callback(wm_window_t *win, wm_input_event_t *event)
{
    fx_bind_window(win);
    if (!fx_context) return;
    int x, y, w, h;
    wm_get_client(win, &x, &y, &w, &h);
    fx_rect_t c = fx_content_rect(w, h);

    if (FX.options_open) {
        if (event->type == IE_KEY_DOWN && event->data.keyboard.key == WM_KEY_ESC) {
            FX.options_open = 0;
            desktop_invalidate();
            return;
        }
        if (event->type == IE_MOUSE_DOWN && event->data.mouse.button == 1) {
            int mx = event->data.mouse.x, my = event->data.mouse.y;
            int pw = 440, ph = 300, px = (w - pw) / 2, py = (h - ph) / 2;
            if (ui_hit(mx, my, px + pw - 94, py + ph - 46, 74, 30)) FX.options_open = 0;
            else if (ui_hit(mx, my, px + 12, py + 72, pw - 24, 152)) {
                int row = (my - py - 72) / 34;
                if (row == 0) { FX.show_hidden = !FX.show_hidden; fx_reload(NULL); }
                else if (row == 1) FX.show_extensions = !FX.show_extensions;
                else if (row == 2) FX.show_checkboxes = !FX.show_checkboxes;
                else if (row == 3) FX.compact = !FX.compact;
                if (row >= 0 && row < 4) fx_settings_save();
            } else if (!ui_hit(mx, my, px, py, pw, ph)) FX.options_open = 0;
            desktop_invalidate();
        }
        return;
    }

    if (event->type == IE_MOUSE_WHEEL) {
        int step = FX.view == VIEW_DETAILS ? event->data.mouse.button : (event->data.mouse.button > 0 ? 1 : -1);
        FX.scroll -= step;
        if (FX.scroll < 0) FX.scroll = 0;
        FX.free_scroll = 1;
        return;
    }
    if (event->type == IE_MOUSE_DOWN || event->type == IE_KEY_DOWN) FX.free_scroll = 0;

    if (FX.props_open) {
        if (event->type == IE_MOUSE_DOWN || event->type == IE_KEY_DOWN) FX.props_open = 0;
        return;
    }

    /* ---- text fields: rename, address, search ---- */
    if (FX.renaming != -1) {
        if (event->type == IE_TEXT_INPUT) {
            char ch = event->data.text.ch;
            if (ch >= 32 && ch < 127 && ch != '/') {
                if (FX.rename_fresh) { FX.rename_len = 0; FX.rename_fresh = 0; }
                if (FX.rename_len < FX_NAME_LEN - 1) { FX.rename_buf[FX.rename_len++] = ch; FX.rename_buf[FX.rename_len] = 0; }
            }
            return;
        }
        if (event->type == IE_KEY_DOWN) {
            uint32_t k = event->data.keyboard.key;
            if (k == WM_KEY_ENTER) fx_commit_rename();
            else if (k == WM_KEY_ESC) FX.renaming = -1;
            else if (k == WM_KEY_BACKSPACE) {
                if (FX.rename_fresh) FX.rename_len = 0; else if (FX.rename_len) FX.rename_len--;
                FX.rename_buf[FX.rename_len] = 0;
                FX.rename_fresh = 0;
            } else if (k == WM_KEY_RIGHT || k == WM_KEY_END) FX.rename_fresh = 0;
            return;
        }
        if (event->type == IE_MOUSE_DOWN) fx_commit_rename();
        else return;
    }
    if (FX.addr_focus && (event->type == IE_TEXT_INPUT || event->type == IE_KEY_DOWN)) {
        uint32_t k = event->type == IE_KEY_DOWN ? event->data.keyboard.key : 0;
        if (k == WM_KEY_ENTER) {
            char p[FX_PATH_LEN];
            snprintf(p, sizeof(p), "%s", FX.addr);
            FX.addr_focus = 0;
            if (!*p || !fx_icmp(p, "This PC")) fx_navigate(LOC_THISPC, 1);
            else if (p[0] == '/') fx_navigate(p, 1);
            else { char q[FX_PATH_LEN]; snprintf(q, sizeof(q), "/kryzen/%s", p); fx_navigate(q, 1); }
        } else if (k == WM_KEY_ESC) {
            FX.addr_focus = 0;
        } else {
            fx_text_edit(FX.addr, &FX.addr_len, (int)sizeof(FX.addr), event);
        }
        return;
    }
    if (FX.search_focus && (event->type == IE_TEXT_INPUT || event->type == IE_KEY_DOWN)) {
        uint32_t k = event->type == IE_KEY_DOWN ? event->data.keyboard.key : 0;
        if (k == WM_KEY_ESC) { FX.search_focus = 0; FX.search[0] = 0; FX.search_len = 0; fx_apply_filter(); }
        else if (k == WM_KEY_ENTER || k == WM_KEY_DOWN) { FX.search_focus = 0; if (FX.shown_count) FX.selected = 0; }
        else if (fx_text_edit(FX.search, &FX.search_len, (int)sizeof(FX.search), event)) {
            FX.selected = -1; FX.scroll = 0; fx_apply_filter();
        }
        return;
    }

    /* ---- mouse ---- */
    if (event->type == IE_MOUSE_DOWN) {
        int mx = event->data.mouse.x, my = event->data.mouse.y, button = event->data.mouse.button;
        FX.search_focus = 0;
        FX.addr_focus = 0;

        if (my < TOOLBAR_H) {
            if (button != 1) return;
            if (ui_hit(mx, my, 6, 6, 32, 34))        fx_go_back();
            else if (ui_hit(mx, my, 40, 6, 32, 34))  fx_go_forward();
            else if (ui_hit(mx, my, 74, 6, 32, 34))  fx_go_up();
            else if (ui_hit(mx, my, 108, 6, 32, 34)) fx_reload(NULL);
            else if (ui_hit(mx, my, w - 212, 8, 200, 30)) {
                if (!fx_at_thispc()) FX.search_focus = 1;
            } else if (ui_hit(mx, my, 148, 8, fx_addr_width(w), 30)) {
                for (int i = 0; i < FX.crumb_count; i++) {
                    if (fx_rhit(FX.crumbs[i], mx, my)) {
                        char p[FX_PATH_LEN];
                        snprintf(p, sizeof(p), "%s", FX.crumb_paths[i]);
                        fx_navigate(p, 1);
                        return;
                    }
                }
                FX.addr_focus = 1;                  /* the empty part: type a path */
                snprintf(FX.addr, sizeof(FX.addr), "%s", fx_at_thispc() ? "" : FX.path);
                FX.addr_len = (int)strlen(FX.addr);
            }
            return;
        }
        if (my < TOOLBAR_H + FX_TAB_H) {
            if (button == 2) {
                for (int i = 0; i < FX.tab_count; i++) if (fx_rhit(FX.tab_rects[i], mx, my)) {
                    fx_switch_tab(i);
                    int wx, wy, ww, wh; wm_get_client(win, &wx, &wy, &ww, &wh);
                    ui_menu_item_t items[3] = {
                        { "Duplicate tab", C_DUPLICATE_TAB, 0, 0 },
                        { "Open tab in new window", C_TAB_WINDOW, 0, 0 },
                        { "Close tab", C_CLOSE_TAB, FX.tab_count <= 1, 0 },
                    };
                    ui_menu_open(wx + mx, wy + my, items, 3, fx_do_command, NULL);
                    return;
                }
                return;
            }
            if (button != 1) return;
            if (fx_rhit(FX.tab_new_rect, mx, my)) { fx_new_tab(FX.path); return; }
            for (int i = 0; i < FX.tab_count; i++) if (fx_rhit(FX.tab_rects[i], mx, my)) {
                if (i == FX.tab_active && mx >= FX.tab_rects[i].x + FX.tab_rects[i].w - 24) {
                    fx_close_tab(); FX.tab_drag = -1; return;
                }
                fx_switch_tab(i);
                FX.tab_drag = i;
                FX.tab_drag_x = mx; FX.tab_drag_y = my; FX.tab_dragging = 0;
                return;
            }
            return;
        }
        if (my < TOOLBAR_H + FX_TAB_H + CMDBAR_H) {
            if (button != 1) return;
            for (int i = 0; i < FX.cmd_count; i++)
                if (FX.cmds[i].enabled && fx_rhit(FX.cmds[i].r, mx, my)) { fx_do_command(FX.cmds[i].id, NULL); return; }
            return;
        }
        if (my >= h - STATUS_H) return;
        if (mx < SIDEBAR_W) {
            if (button != 1) return;
            for (int i = 0; i < FX.side_count; i++)
                if (FX.side[i].r.w && fx_rhit(FX.side[i].r, mx, my)) { fx_navigate(FX.side[i].path, 1); return; }
            return;
        }
        if (!fx_at_thispc() && FX.view == VIEW_DETAILS && my < c.y + HEADER_H) {
            if (button != 1) return;
            if (fx_rhit(FX.col_name, mx, my))      fx_do_command(C_SORT_NAME, NULL);
            else if (fx_rhit(FX.col_type, mx, my)) fx_do_command(C_SORT_TYPE, NULL);
            else if (fx_rhit(FX.col_size, mx, my)) fx_do_command(C_SORT_SIZE, NULL);
            return;
        }

        int idx = fx_item_at(c, mx, my);
        if (button == 2) {
            if (idx >= 0 && !fx_item_selected(idx)) fx_selection_only(idx);
            fx_context_menu(x + mx, y + my);
            return;
        }
        if (button != 1) return;
        int dbl = idx >= 0 && idx == FX.last_click_idx && event->timestamp - FX.last_click_tick <= (uint32_t)ui_double_click_ticks();
        FX.last_click_idx = dbl ? -1 : idx;
        FX.last_click_tick = event->timestamp;
        int checkbox = 0;
        if (idx >= 0 && !fx_at_thispc() && FX.show_checkboxes) {
            if (FX.view == VIEW_ICONS) {
                static const int widths[4] = { 76, 104, 136, 172 };
                int cell_w = widths[FX.icon_size & 3], cols = fx_icon_cols(c);
                int tile_x = c.x + 8 + (idx % cols) * cell_w;
                checkbox = mx >= tile_x && mx < tile_x + 18;
            } else if (FX.view == VIEW_TILES) {
                int cols = fx_tile_width(c), tile_w = c.w / cols;
                int tile_x = c.x + 4 + (idx % cols) * tile_w;
                checkbox = mx >= tile_x + 2 && mx < tile_x + 24;
            } else if (FX.view == VIEW_LIST || FX.view == VIEW_CONTENT) {
                checkbox = mx >= c.x + 4 && mx < c.x + 24;
            } else checkbox = mx >= c.x + 2 && mx < c.x + 20;
        }
        if (checkbox) {
            FX.selected_items[idx] = !FX.selected_items[idx];
            FX.selected = idx;
            if (FX.selected_items[idx] && FX.selection_anchor < 0) FX.selection_anchor = idx;
        } else {
            fx_selection_only(idx);
            if (dbl) fx_activate(idx);
        }
        if (idx >= 0 && !dbl && !checkbox && !fx_at_thispc()) {
            FX.drag_item = idx;
            FX.drag_x = mx; FX.drag_y = my;
            snprintf(FX.drag_path, sizeof(FX.drag_path), "%s", FX.all[FX.shown[idx]].path);
            FX.drag_active = 0;
        } else { FX.drag_item = -1; FX.drag_path[0] = 0; }
        return;
    }

    if (event->type == IE_MOUSE_MOVE && FX.tab_drag >= 0) {
        int mx = event->data.mouse.x, my = event->data.mouse.y;
        int dx = mx - FX.tab_drag_x, dy = my - FX.tab_drag_y;
        if (dx * dx + dy * dy > 36) FX.tab_dragging = 1;
        return;
    }
    if (event->type == IE_MOUSE_UP && FX.tab_drag >= 0) {
        int mx = event->data.mouse.x, my = event->data.mouse.y;
        if (FX.tab_dragging) {
            int target = -1;
            for (int i = 0; i < FX.tab_count; i++) if (fx_rhit(FX.tab_rects[i], mx, my)) { target = i; break; }
            if (target >= 0 && target != FX.tab_drag) {
                char moving[FX_PATH_LEN];
                snprintf(moving, sizeof(moving), "%s", FX.tabs[FX.tab_drag]);
                if (FX.tab_drag < target) for (int i = FX.tab_drag; i < target; i++)
                    snprintf(FX.tabs[i], FX_PATH_LEN, "%s", FX.tabs[i + 1]);
                else for (int i = FX.tab_drag; i > target; i--)
                    snprintf(FX.tabs[i], FX_PATH_LEN, "%s", FX.tabs[i - 1]);
                snprintf(FX.tabs[target], FX_PATH_LEN, "%s", moving);
                FX.tab_active = target;
            } else if (my > TOOLBAR_H + FX_TAB_H) {
                char path[FX_PATH_LEN]; snprintf(path, sizeof(path), "%s", FX.tabs[FX.tab_drag]);
                fx_state_t *source_state = fx_context;
                wm_window_t *source_window = FX.window;
                int windows_before = desktop_app_window_count(desktop_app_find("Files"));
                fx_new_window_at(path);
                fx_context = source_state;
                if (desktop_app_window_count(desktop_app_find("Files")) > windows_before) {
                    if (source_state->tab_count > 1) fx_close_tab();
                    else wm_request_close(source_window);
                } else fx_toast("Files", "Could not detach this tab into another window.");
            }
        }
        FX.tab_drag = -1; FX.tab_dragging = 0;
        desktop_invalidate();
        return;
    }

    if (event->type == IE_MOUSE_MOVE && FX.drag_item >= 0 && FX.drag_path[0]) {
        int mx = event->data.mouse.x, my = event->data.mouse.y;
        int dx = mx - FX.drag_x, dy = my - FX.drag_y;
        if (dx * dx + dy * dy > 36) FX.drag_active = 1;
        return;
    }
    if (event->type == IE_MOUSE_UP && FX.drag_item >= 0) {
        if (FX.drag_active && FX.drag_path[0]) {
            int screen_x = x + event->data.mouse.x, screen_y = y + event->data.mouse.y;
            wm_window_t *target_win = wm_window_at_point(screen_x, screen_y);
            fx_state_t *target_state = fx_find_state(target_win);
            char destination[FX_PATH_LEN] = "";
            fx_state_t *source_state = fx_context;
            if (target_state) {
                fx_context = target_state;
                int tx, ty, tw, th;
                wm_get_client(target_win, &tx, &ty, &tw, &th);
                fx_rect_t target_area = fx_content_rect(tw, th);
                int local_x = screen_x - tx, local_y = screen_y - ty;
                int target_item = fx_item_at(target_area, local_x, local_y);
                if (!fx_at_thispc() && target_item >= 0 && FX.all[FX.shown[target_item]].is_dir)
                    snprintf(destination, sizeof(destination), "%s", FX.all[FX.shown[target_item]].path);
                else if (!fx_at_thispc()) snprintf(destination, sizeof(destination), "%s", FX.path);
                fx_context = source_state;
            }
            if (destination[0] && strcmp(FX.drag_path, destination)) {
                char message[256];
                const char *operation = fatfs_owns(FX.drag_path) ? "copy" : "move";
                if (file_explorer_operation(operation, FX.drag_path, destination, NULL, NULL, message, sizeof(message)) != 0)
                    fx_toast("Move", message);
            }
        }
        FX.drag_item = -1; FX.drag_active = 0; FX.drag_path[0] = 0;
        return;
    }

    /* ---- keyboard ---- */
    if (event->type != IE_KEY_DOWN) return;
    uint32_t k = event->data.keyboard.key;
    int mods = event->data.keyboard.mods, ctrl = mods & KMOD_CTRL, alt = mods & KMOD_ALT, shift = mods & KMOD_SHIFT;
    int count = fx_at_thispc() ? FX.pc_count : FX.shown_count;
    int step = (!fx_at_thispc() && fx_is_icon_grid()) ? fx_icon_cols(c) :
               (!fx_at_thispc() && fx_is_tile_grid()) ? fx_tile_width(c) : 1;

    if (ctrl && (k == 'z' || k == 'Z'))      fx_history_undo();
    else if (ctrl && (k == 'y' || k == 'Y')) fx_history_redo();
    else if (ctrl && (k == 'c' || k == 'C')) fx_clip(0);
    else if (ctrl && (k == 'x' || k == 'X')) fx_clip(1);
    else if (ctrl && (k == 'v' || k == 'V')) fx_paste();
    else if (ctrl && (k == 'f' || k == 'F')) { if (!fx_at_thispc()) FX.search_focus = 1; }
    else if (ctrl && (k == 't' || k == 'T') && shift) fx_new_tab(FX.tabs[FX.tab_active]);
    else if (ctrl && (k == 't' || k == 'T')) fx_new_tab(FX.path);
    else if (ctrl && (k == 'w' || k == 'W')) { if (FX.tab_count > 1) fx_close_tab(); else wm_request_close(win); }
    else if (ctrl && k == WM_KEY_TAB) fx_switch_tab((FX.tab_active + (shift ? FX.tab_count - 1 : 1)) % FX.tab_count);
    else if (ctrl && (k == 'n' || k == 'N') && !shift) { char path[FX_PATH_LEN]; snprintf(path, sizeof(path), "%s", FX.path); fx_new_window_at(path); }
    else if (ctrl && (k == 'a' || k == 'A') && shift) fx_do_command(C_SELECT_INVERT, NULL);
    else if (ctrl && (k == 'a' || k == 'A')) fx_do_command(C_SELECT_ALL, NULL);
    else if (ctrl && (mods & KMOD_SHIFT) && (k == 'n' || k == 'N')) { if (!fx_at_thispc() && !fx_in_trash()) fx_new_item(1); }
    else if (ctrl && shift && (k == 'r' || k == 'R')) fx_start_rename();
    else if (ctrl && (k == 'r' || k == 'R')) fx_reload(NULL);
    else if ((ctrl && (k == 'l' || k == 'L')) || (alt && (k == 'd' || k == 'D'))) {
        FX.addr_focus = 1;                                    /* type a path */
        snprintf(FX.addr, sizeof(FX.addr), "%s", fx_at_thispc() ? "" : FX.path);
        FX.addr_len = (int)strlen(FX.addr);
    }
    else if (alt && k == WM_KEY_LEFT)  fx_go_back();
    else if (alt && k == WM_KEY_RIGHT) fx_go_forward();
    else if (alt && k == WM_KEY_UP)    fx_go_up();
    else switch (k) {
    case WM_KEY_UP: case WM_KEY_DOWN: case WM_KEY_LEFT: case WM_KEY_RIGHT: case WM_KEY_HOME: case WM_KEY_END: {
        int next = FX.selected;
        if (k == WM_KEY_UP && next - step >= 0) next -= step;
        else if (k == WM_KEY_DOWN && next < 0 && count) next = 0;
        else if (k == WM_KEY_DOWN && next + step < count) next += step;
        else if (k == WM_KEY_LEFT && step > 1 && next > 0) next--;
        else if (k == WM_KEY_RIGHT && step > 1 && next + 1 < count) next++;
        else if (k == WM_KEY_HOME && count) next = 0;
        else if (k == WM_KEY_END && count) next = count - 1;
        if (next >= 0 && next < count && !fx_at_thispc()) {
            if (shift) {
                if (FX.selection_anchor < 0) FX.selection_anchor = FX.selected >= 0 ? FX.selected : next;
                memset(FX.selected_items, 0, sizeof(FX.selected_items));
                int lo = next < FX.selection_anchor ? next : FX.selection_anchor;
                int hi = next > FX.selection_anchor ? next : FX.selection_anchor;
                for (int i = lo; i <= hi; i++) FX.selected_items[i] = 1;
                FX.selected = next;
            } else fx_selection_only(next);
        } else if (fx_at_thispc()) FX.selected = next;
        break;
    }
    case WM_KEY_ENTER: fx_activate(FX.selected); break;
    case WM_KEY_BACKSPACE: fx_go_back(); break;
    case WM_KEY_DELETE: if (!fx_at_thispc()) fx_delete_selected(); break;
    case WM_KEY_F1 + 1: if (!fx_at_thispc()) fx_start_rename(); break;      /* F2 */
    case WM_KEY_F1 + 4: fx_reload(NULL); break;                          /* F5 */
    case ' ':
        if (!fx_at_thispc() && FX.selected >= 0 && FX.selected < FX.shown_count) {
            FX.selected_items[FX.selected] = !FX.selected_items[FX.selected];
            if (FX.selection_anchor < 0) FX.selection_anchor = FX.selected;
        }
        break;
    default: break;
    }
}

/* ==========================================================================
 * Public API
 * ========================================================================== */
wm_window_t *file_explorer_open(int x, int y, int w, int h)
{
    fx_context = fx_state_alloc();
    if (!fx_context) return NULL;
    FX.renaming = -1;
    FX.selected = -1;
    fx_settings_load(&FX);
    FX.sort = SORT_NAME;
    FX.storage_seen = g_storage_generation;
    FX.drag_item = -1;
    snprintf(FX.path, sizeof(FX.path), "%s", LOC_THISPC);
    FX.tab_count = 1;
    FX.tab_active = 0;
    snprintf(FX.tabs[0], sizeof(FX.tabs[0]), "%s", LOC_THISPC);

    wm_window_t *win = wm_create_window("This PC - Files", x, y, w, h, WS_DEFAULT,
                                        explorer_draw_callback, explorer_event_callback);
    if (!win) { FX.used = 0; return NULL; }
    win->icon = ICON_FOLDER;
    win->min_w = 640;
    win->min_h = 360;
    FX.window = win;
    win->user_data = fx_context;
    fx_navigate(LOC_THISPC, 0);
    return win;
}

void file_explorer_navigate_to(const char *path)
{
    fx_public_context();
    if (!fx_context) return;
    FX.back_n = 0;
    FX.fwd_n = 0;
    fx_navigate(path, 0);
}

void file_explorer_open_new_window(const char *path)
{
    char target[FX_PATH_LEN];
    snprintf(target, sizeof(target), "%s", path && *path ? path : LOC_THISPC);
    fx_new_window_at(target);
}

void file_explorer_open_location(const char *path)
{
    if (!path || !path[0]) return;
    char file[FX_PATH_LEN], dir[FX_PATH_LEN];
    snprintf(file, sizeof(file), "%s", path);
    snprintf(dir, sizeof(dir), "%s", path);
    char *slash = strrchr(dir, '/');
    if (!slash) return;
    if (slash == dir) slash[1] = 0;
    else *slash = 0;
    if (!vfs_is_dir(dir)) return;
    fx_new_window_at(dir);
    int app = desktop_app_find("Files");
    fx_state_t *state = fx_find_state(desktop_app_active_window(app));
    if (!state) return;
    fx_context = state;
    const char *base = strrchr(file, '/');
    base = base ? base + 1 : file;
    for (int i = 0; i < FX.shown_count; i++)
        if (!strcmp(FX.all[FX.shown[i]].name, base)) { fx_selection_only(i); break; }
    desktop_invalidate();
}

void file_explorer_show_properties(const char *path)
{
    if (!path || !vfs_exists(path)) return;
    file_explorer_open_location(path);
    int app = desktop_app_find("Files");
    fx_state_t *state = fx_find_state(desktop_app_active_window(app));
    if (!state) return;
    fx_context = state;
    snprintf(FX.props_path, sizeof(FX.props_path), "%s", path);
    FX.props_open = 1;
    wm_set_focused(FX.window);
    desktop_invalidate();
}

int file_explorer_operation(const char *operation, const char *path, const char *to,
                            const char *name, const char *format, char *out, size_t n)
{
    if (!operation || !out || !n) return -1;
    out[0] = 0;
    fx_public_context();
    if (!strcmp(operation, "undo") || !strcmp(operation, "redo")) {
        int before = fx_history_cursor;
        if (!strcmp(operation, "undo")) fx_history_undo(); else fx_history_redo();
        if (before == fx_history_cursor) {
            snprintf(out, n, "error: the last file operation could not be %s", operation);
            return -1;
        }
        snprintf(out, n, "%s the last file operation.", !strcmp(operation, "undo") ? "Undid" : "Repeated");
        return 0;
    }
    if (!strcmp(operation, "create_file") || !strcmp(operation, "create_folder")) {
        if (!path || !*path || fx_is_protected(path) || fatfs_owns(path) || vfs_exists(path)) goto failed;
        int rc = !strcmp(operation, "create_folder") ? vfs_mkdir(path) : vfs_create_file(path);
        if (rc) goto failed;
        fx_history_push(!strcmp(operation, "create_folder") ? FX_H_CREATE_FOLDER : FX_H_CREATE_FILE, NULL, path);
        desktop_files_changed(); file_explorer_refresh();
        snprintf(out, n, "Created %s %s.", !strcmp(operation, "create_folder") ? "folder" : "file", path);
        return 0;
    }
    if (!strcmp(operation, "copy") || !strcmp(operation, "move") || !strcmp(operation, "rename")) {
        int is_copy = !strcmp(operation, "copy");
        int is_rename = !strcmp(operation, "rename");
        if (!path || !*path || !vfs_exists(path) || (fx_is_protected(path) && !(is_copy && fatfs_owns(path))) ||
            (!is_copy && fatfs_owns(path)) || (!is_rename && (!to || !*to)) ||
            (is_rename && (!name || !*name || strchr(name, '/') || strchr(name, '\\')))) goto failed;
        char target[FX_PATH_LEN];
        if (is_rename) {
            char dir[FX_PATH_LEN]; snprintf(dir, sizeof(dir), "%s", path);
            char *slash = strrchr(dir, '/');
            if (!slash || slash == dir) goto failed;
            *slash = 0;
            snprintf(target, sizeof(target), "%s/%s", dir, name);
        } else if (vfs_is_dir(to)) snprintf(target, sizeof(target), "%s/%s", to, fx_leaf_of(path));
        else snprintf(target, sizeof(target), "%s", to);
        if (!strcmp(path, target) && !is_copy) {
            snprintf(out, n, "%s is already in that location.", path);
            return 0;
        }
        if (vfs_exists(target) || (vfs_is_dir(path) && fx_under(target, path)) || fatfs_owns(target) || fx_is_protected(target)) goto failed;
        int rc = is_copy ? vfs_copy(path, target) : vfs_rename(path, target);
        if (rc) goto failed;
        fx_history_push(is_copy ? FX_H_COPY : FX_H_MOVE, path, target);
        desktop_files_changed(); file_explorer_refresh();
        snprintf(out, n, "%s %s to %s.", is_copy ? "Copied" : "Moved", path, target);
        return 0;
    }
    if (!strcmp(operation, "trash") || !strcmp(operation, "delete")) {
        if (!path || file_explorer_trash_path(path) != 0) goto failed;
        snprintf(out, n, "Moved %s to the Recycle Bin.", path);
        return 0;
    }
    if (!strcmp(operation, "restore")) {
        if (!path || file_explorer_restore_path(path) != 0) goto failed;
        snprintf(out, n, "Restored %s to its recorded folder.", path);
        return 0;
    }
    if (!strcmp(operation, "permanent_delete")) {
        if (!path || file_explorer_permanent_delete_path(path) != 0) goto failed;
        snprintf(out, n, "Permanently deleted %s.", path);
        return 0;
    }
    if (!strcmp(operation, "bookmark") || !strcmp(operation, "pin")) {
        int rc = file_explorer_bookmark_path(path);
        if (rc < 0) goto failed;
        snprintf(out, n, "%s %s in Quick access.", rc ? "Pinned" : "Unpinned", path);
        return 0;
    }
    if (!strcmp(operation, "properties")) {
        if (!path || (!vfs_exists(path) && !vfs_is_dir(path))) goto failed;
        int dir = vfs_is_dir(path);
        long size = vfs_size(path);
        snprintf(out, n, "Path: %s\nType: %s\nSize: %ld bytes\nChildren: %d\nAccess: %s\n"
                 "The Kryzen virtual filesystem does not store per-file Unix mode bits, ACLs, or timestamps.",
                 path, dir ? "folder" : "file", size, dir ? vfs_count_children(path) : 0,
                 fatfs_owns(path) ? "read-only mounted drive" : "read/write filesystem operation available");
        return 0;
    }
    if (!strcmp(operation, "open")) {
        if (!path || (!vfs_exists(path) && !vfs_is_dir(path))) goto failed;
        if (vfs_is_dir(path)) file_explorer_open_new_window(path);
        else shell_open_path(path);
        snprintf(out, n, "Opened %s.", path);
        return 0;
    }
    if (!strcmp(operation, "compress") || !strcmp(operation, "extract")) {
        if (!path || !format || file_explorer_archive_path(path, !strcmp(operation, "extract") ? "extract" : format) != 0) goto failed;
        snprintf(out, n, "%s started for %s.", !strcmp(operation, "extract") ? "Extraction" : "Compression", path);
        return 0;
    }
    if (!strcmp(operation, "symlink") || !strcmp(operation, "shortcut")) {
        if (!path || !to || strncmp(path, "/kryzen/linux/", 14) || strncmp(to, "/kryzen/linux/", 14) ||
            vfs_exists(path) || fx_is_protected(path)) goto failed;
        if (linux_link_set(path, to + 13) != 0) goto failed;
        linux_links_save();
        snprintf(out, n, "Created Linux symbolic link %s -> %s.", path, to);
        return 0;
    }
    if (!strcmp(operation, "share") || !strcmp(operation, "share_cloud")) {
        snprintf(out, n, "error: this OS has no configured file-sharing server or cloud provider."); return -1;
    }
    if (!strcmp(operation, "permissions") || !strcmp(operation, "set_permissions")) {
        snprintf(out, n, "error: per-file permissions cannot be changed because KryzenFS and the mounted FAT support do not store Unix mode bits or ACLs."); return -1;
    }
    if (!strcmp(operation, "mount_iso")) {
        snprintf(out, n, "error: the current kernel has no ISO-9660 filesystem driver."); return -1;
    }
    snprintf(out, n, "error: unsupported file operation '%s'.", operation);
    return -1;
failed:
    snprintf(out, n, "error: %s failed for %s%s%s; check the path, filesystem support, and write access.",
             operation, path ? path : "(no path)", to ? " -> " : "", to ? to : "");
    return -1;
}

/* Control Panel > File Explorer Options wrote new options to the registry:
 * every open Files window takes them (each keeps its own view and icon size;
 * the default view is for new windows). */
void file_explorer_settings_changed(void)
{
    fx_state_t *saved = fx_context;
    for (int i = 0; i < FX_INSTANCE_MAX; i++) {
        fx_state_t *state = &fx_instances[i];
        if (!state->used) continue;
        int hidden = state->show_hidden, view = state->view, icon_size = state->icon_size;
        fx_settings_load(state);
        state->view = view;
        state->icon_size = icon_size;
        if (hidden != state->show_hidden) { fx_context = state; fx_load_folder(); }
    }
    fx_context = saved;
    desktop_invalidate();
}
