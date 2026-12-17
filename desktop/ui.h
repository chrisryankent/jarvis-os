/*
 * =============================================================================
 * Kryzen OS — Shared desktop UI definitions (desktop/ui.h)
 *
 * Theme palette, icon set, small widgets and system helpers used by the
 * window manager, the shell (taskbar / Start / notifications) and every app.
 * =============================================================================
 */

#pragma once

#include <stdint.h>
#include <stddef.h>
#include "../drivers/gpu.h"

/* ---- Theme --------------------------------------------------------------- */
typedef enum {
    THEME_DARK = 0,
    THEME_LIGHT = 1,
    THEME_HIGH_CONTRAST = 2,
} theme_mode_t;

typedef enum {
    TC_ACCENT = 0,      /* highlight colour (selection, focus, indicators)  */
    TC_ACCENT_TEXT,     /* text drawn on top of TC_ACCENT                    */
    TC_WINDOW,          /* window client background                          */
    TC_SURFACE,         /* cards, sidebars, list headers                     */
    TC_HOVER,           /* hovered / pressed control                         */
    TC_TEXT,
    TC_TEXT_DIM,
    TC_BORDER,
    TC_TITLE_ACTIVE,
    TC_TITLE_INACTIVE,
    TC_TITLE_TEXT,
    TC_TASKBAR,
    TC_MENU,            /* Start menu, context menu, flyouts                 */
    TC_WALL_TOP,
    TC_WALL_BOTTOM,
    TC_INPUT,           /* text field background                             */
    TC_OK,
    TC_WARN,
    TC_DANGER,
    TC_COUNT
} theme_color_t;

void         theme_init(void);
void         desktop_invalidate(void);
void         theme_set_mode(theme_mode_t mode);
theme_mode_t theme_get_mode(void);
const char  *theme_get_name(void);
uint32_t     theme_color(theme_color_t id);
void         theme_set_accent(int idx);         /* 0 = theme default, 1..6 */
void         theme_set_wallpaper(int idx);      /* 0 = theme default, 1..5 */
#define T(id) theme_color(TC_##id)

/* ---- Icons --------------------------------------------------------------- */
typedef enum {
    ICON_NONE = 0,
    ICON_FOLDER,
    ICON_FILE,
    ICON_TERMINAL,
    ICON_JARVIS,        /* the assistant orb */
    ICON_SHIELD,
    ICON_GEAR,
    ICON_CALC,
    ICON_PC,
    ICON_TRASH,
    ICON_CHART,         /* system monitor */
    ICON_START,
    ICON_DRIVE,         /* internal disk */
    ICON_USB,           /* removable USB drive */
    ICON_PACKAGE,       /* installable .jpk package */
    ICON_PROGRAM,       /* runnable program */
    ICON_STORE,         /* Apps (package manager) */
    ICON_DISKS,         /* Disks (disk management) */
    ICON_DEVICES,       /* Device Manager */
    ICON_PHOTOS,        /* Photos */
    ICON_CLOCK,         /* Clock */
    ICON_REGEDIT,       /* Registry Editor */
    ICON_BROWSER,       /* Browser */
    ICON_NEURAL,        /* Neural Studio / AI engine */
    ICON_COPILOT,       /* AI Copilot sparkle assistant */
    ICON_CODE,          /* VS Code / Hybrid IDE */
    ICON_CONTROL,       /* Control Panel */
    ICON_CAMERA,        /* Camera */
} icon_id_t;

typedef enum {
    GLYPH_SEARCH = 0,
    GLYPH_POWER,
    GLYPH_LOCK,
    GLYPH_RESTART,
    GLYPH_BELL,
    GLYPH_NET,
    GLYPH_VOLUME,
    GLYPH_MIC,
    GLYPH_USER,
    GLYPH_BACK,
    GLYPH_UP,
    GLYPH_REFRESH,
    GLYPH_FORWARD,
    GLYPH_GRID,         /* large icons view */
    GLYPH_LIST,         /* details view */
    GLYPH_SUN,          /* brightness */
    GLYPH_MOON,         /* night light */
    GLYPH_PLANE,        /* airplane mode */
    GLYPH_CONTRAST,     /* dark mode */
    GLYPH_CAMERA,       /* screenshot */
    GLYPH_BOLT,         /* quick prompt / telemetry bolt */
    GLYPH_BATTERY,      /* status battery */
    /* line glyphs (anti-aliased strokes) */
    GLYPH_MENU,         /* three bars */
    GLYPH_COG,          /* settings gear, one colour */
    GLYPH_ACCESS,       /* accessibility figure */
    GLYPH_CHECK,
    GLYPH_ARROW_RIGHT,
    GLYPH_CHEVRON_RIGHT,
    GLYPH_CHEVRON_LEFT,
    GLYPH_CHEVRON_UP,
    GLYPH_WARNING,      /* triangle with ! */
    GLYPH_HISTORY,      /* clock with a turn-back arrow */
    GLYPH_DISPLAY,      /* monitor */
    GLYPH_SQUARE,       /* rounded square: show desktop */
    GLYPH_PADLOCK,      /* outline padlock */
    GLYPH_PROFILE,      /* person in a circle */
    GLYPH_FOLDER_LINE,
    GLYPH_CLOSE,
    GLYPH_KEYBOARD,
    GLYPH_DISK,
} glyph_id_t;

void icon_kryzen_logo(int x, int y, int size);          /* the Kryzen K */
void ui_orb(int cx, int cy, int r, int level);          /* the assistant orb */
/* Full-colour app icon in a size x size box. */
void icon_draw(icon_id_t icon, int x, int y, int size);
/* Single-colour UI glyph; bg is the colour it sits on (used for cut-outs). */
void glyph_draw(glyph_id_t glyph, int x, int y, int size, uint32_t fg, uint32_t bg);

/* ---- Widgets ------------------------------------------------------------- */
int  ui_hit(int px, int py, int x, int y, int w, int h);
void ui_button(int x, int y, int w, int h, const char *label,
               uint32_t bg, uint32_t fg);
void ui_card(int x, int y, int w, int h);
void ui_progress(int x, int y, int w, int h, int percent,
                 uint32_t track, uint32_t fill);
/* Draws at most max_w pixels of text, ending in ".." when truncated. */
void ui_text_fit(int x, int y, int max_w, const char *text, uint32_t fg);
int  ui_text_label2(int x, int y, int w, const char *text, uint32_t fg);   /* icon name: two lines, then ... */
void ui_text_center(int x, int y, int w, const char *text, uint32_t fg);
void ui_switch(int x, int y, int on, uint32_t accent_color);
void ui_slider(int x, int y, int w, int h, int val, int min, int max, uint32_t track_col, uint32_t fill_col);
void ui_badge(int x, int y, const char *text, uint32_t bg, uint32_t fg);
void ui_tooltip(int x, int y, const char *text);
void ui_pill_button(int x, int y, int w, int h, const char *label, int active, uint32_t bg, uint32_t fg);
void ui_sparkline(int x, int y, int w, int h, const uint32_t *values, int count, uint32_t line_col, uint32_t fill_col);

/* ---- System helpers ------------------------------------------------------ */
typedef struct {
    int year, month, day;       /* month 1-12, day 1-31 */
    int hour, minute, second;
    int weekday;                /* 0 = Sunday */
} sys_time_t;

void sys_get_time(sys_time_t *t);                   /* CMOS real-time clock  */
void sys_format_clock(char *buf, size_t n);         /* "14:05" or "2:05 PM"  */
void sys_set_clock_24h(int on);
int  sys_clock_24h(void);
void sys_cpu_name(char *out, size_t n);
void sys_format_date(char *buf, size_t n);          /* "Thu 12 Nov 2026"     */
void sys_format_date_long(char *buf, size_t n);     /* "Monday, November 16, 2026" */
void sys_format_uptime(char *buf, size_t n);        /* "1h 04m 09s"          */
void sys_poweroff(void);
void sys_set_local_time(const sys_time_t *t);       /* Date and Time, set by hand */
int  ui_double_click_ticks(void);                   /* Mouse: double-click speed, 10 ms ticks */
void sys_reboot(void);

/* ---- App registry (desktop/desktop_init.c) ------------------------------- */
struct wm_window;
typedef struct {
    const char *name;           /* short name: taskbar tooltip, Start label   */
    icon_id_t   icon;
    struct wm_window *window;   /* NULL when not running                      */
} desktop_app_t;

int            desktop_app_count(void);          /* built-in + installed apps */
int            desktop_app_builtin_count(void);  /* the taskbar shows these */
int            desktop_app_linux_index(int index); /* Linux catalog index, or -1 */
desktop_app_t *desktop_app_get(int index);
void           desktop_app_launch(int index);      /* focus an existing window, or open one if closed */
struct wm_window *desktop_app_launch_new(int index); /* open a new window/run for an app launch */
void           desktop_app_activate(int index);    /* taskbar click behaviour */
struct wm_window *desktop_app_active_window(int index);
struct wm_window *desktop_app_window_at(int index, int ordinal);
int            desktop_app_window_count(int index);
int            desktop_window_is_open(struct wm_window *window);
void           desktop_search_query(const char *query);
int            desktop_search_file_count(void);
int            desktop_search_is_running(void);
int            desktop_search_directories_visited(void);
int            desktop_search_was_truncated(void);
int            desktop_search_file_at(int index, char *name, size_t name_size,
                                      char *path, size_t path_size, int *is_dir);
void           file_explorer_open_new_window(const char *path);
void           shell_open_path(const char *path);
void           file_explorer_open_location(const char *path);
void           file_explorer_show_properties(const char *path);
void           shell_open_path_with(const char *path, const char *app_name);
int            lxapps_find(const char *name);
int            lxapps_launch(int index, const char *file);
int            lxapps_compatible_count(const char *path);
int            lxapps_compatible_at(const char *path, int ordinal, char *name, size_t n);
int            lxapps_default_for_file(const char *path);
int            shell_open_with_count(const char *path);
int            shell_open_with_at(const char *path, int ordinal, char *name, size_t n);
int            lxapps_can_run_as_admin(int index);
int            lxapps_launch_as_admin(int index, const char *file);
int            lxapps_launcher_can_run_as_admin(const char *path);
int            lxapps_launcher_run_as_admin(const char *path);
int            windows_app_window_start(const char *path, const char *title);
int            lxapps_open_location(int index);
int            lxapps_launcher_open_location(const char *path);
#define DESKTOP_APP_BUILTIN 0
#define DESKTOP_APP_PACKAGE 1
#define DESKTOP_APP_LINUX   2
int            desktop_app_kind(int index, char *about, size_t n);
int            desktop_app_start(int index);       /* an installed app: 0 started, -1 not */
int            desktop_app_make_shortcut(int index, const char *dir, char *made, size_t n);   /* 0 made, 1 already there */
int            desktop_app_find(const char *name); /* -1 if unknown           */
int            desktop_app_matches(int index, const char *query);   /* search: name, other names, keywords */
void           app_icon_draw(const desktop_app_t *app, int x, int y, int size);   /* its own picture or built-in icon */
const char    *desktop_app_key(int index);         /* stable settings key (pins, startup) */
void           desktop_assistant_changed(int announce); /* Settings > Assistant changed */
void           settings_show_assistant(void);      /* open Settings > Assistant */
void           settings_show_shortcuts(void);      /* open the keyboard shortcut list */

/* Text clipboard shared by all apps (desktop/desktop_init.c). */
void        clipboard_set(const char *text, size_t len);
const char *clipboard_get(size_t *len);         /* "" and 0 when empty */

/* Sends text to the assistant as if it had been spoken. */
void           desktop_ask_jarvis(const char *text);
void           desktop_lock(void);

/* ---- Notifications (desktop/notifications.c) ----------------------------- */
typedef enum {
    NOTIF_INFO = 0,
    NOTIF_WARNING = 1,
    NOTIF_CRITICAL = 2,
} notification_priority_t;

void     notifications_init(void);
uint32_t notification_show(const char *title, const char *body,
                           notification_priority_t priority, uint32_t timeout_ms);
void     notification_post(const char *title, const char *body,      /* from a background process */
                          notification_priority_t priority, uint32_t timeout_ms);
void     notifications_draw(void);
int      notifications_tick(void);              /* 1 if a toast expired      */
void     notifications_toggle_center(void);
void     notifications_close_center(void);
int      notifications_center_is_visible(void);
int      notifications_click(int x, int y);     /* 1 if consumed             */
int      notifications_get_count(void);
int      notifications_get_unread_count(void);

/* ---- Taskbar + Start menu (desktop/taskbar.c) ---------------------------- */
#define TASKBAR_H 76            /* the dock (64) with its margins */
#define TOPBAR_H  24            /* the slim bar along the top */
int  desktop_panel_right(void);                 /* right edge of the app panel */
int  desktop_panel_hover(int x, int y);
int  desktop_cpu_percent(void);                 /* processor load, last sample */
void taskbar_init(void);
void taskbar_draw(void);
int  taskbar_hover(int x, int y);               /* 1 if highlight changed    */
void start_menu_close(void);
int  start_menu_click(int x, int y);            /* 1 if consumed             */
int  start_menu_hover(int x, int y);
int  start_menu_key(uint32_t key, int mods);    /* 1 if consumed             */
int  start_menu_text(char ch);

int  taskbar_tray_hit(int x, int y);
int  taskbar_handle_right_click(int x, int y);
int  taskbar_is_pinned(int app_index);
void taskbar_set_pinned(int app_index, int on);

/* ---- Flyouts: Quick Settings, Calendar (desktop/flyouts.c) ---------------- */
enum { FLY_NONE = 0, FLY_QUICK, FLY_CALENDAR };
int  shell_flyout_is_open(void);            /* FLY_* */
void shell_flyout_toggle(int which);
void shell_flyout_close(void);
void shell_flyout_draw(void);
int  shell_flyout_click(int x, int y);
int  shell_flyout_hover(int x, int y);
int  shell_flyout_wheel(int x, int y, int delta);
void shell_flyout_release(void);
int  shell_flyout_dragging(void);

void desktop_take_screenshot(char *saved, size_t n);    /* desktop_init.c */
void settings_show_page(const char *name);              /* apps/settings.c */
int  prefs_set(const char *name, const char *value, char *msg, size_t n);   /* desktop/prefs.c */
int  prefs_get(const char *name, char *out, size_t n);

/* ---- Desktop surface (desktop/desktop.c) --------------------------------- */
void desktop_init(void);
void desktop_draw(void);
int  desktop_handle_click(int x, int y);
const char *desktop_get_icon_target(int index);
void desktop_wallpaper_invalidate(void);
void wallpaper_paint_backdrop(int dim);           /* desktop/wallpaper.c */
/* Frosted glass cut from the blurred picture behind (wallpaper or backdrop). */
#define UI_NEON_CYAN    0x00E6E6E6
#define UI_NEON_VIOLET  0x00A8A8A8
#define UI_TEXT_SOFT    0x00A9A9A9
uint32_t ui_monochrome_color(uint32_t color);
void ui_glass(int x, int y, int w, int h, int r);
void ui_glass_tinted(int x, int y, int w, int h, int r, uint32_t tint, int tint_alpha);
void ui_neon_frame(int x, int y, int w, int h, int r, int thickness, int glow);
int  wallpaper_style(void);
const char *wallpaper_style_name(int i);
const char *wallpaper_style_title(int i);
const char *wallpaper_fit_name(int i);
const char *wallpaper_last_error(void);
const uint32_t *wallpaper_thumb(int style);       /* 76 x 43 preview */
int  desktop_icon_at(int x, int y);
void desktop_files_changed(void);             /* Desktop folder contents changed */
int  desktop_rename_active(void);
void desktop_rename_input(uint32_t key, char ch);
void desktop_rename_finish(int commit);
void desktop_delete_selected(void);

/* ---- Popup menu (desktop/desktop.c) -------------------------------------- */
typedef struct {
    const char *label;
    int id;                     /* passed to the callback when chosen */
    int disabled;               /* shown greyed out, not clickable    */
    int separator_before;
} ui_menu_item_t;
typedef void (*ui_menu_cb)(int id, void *ctx);

/* Opens a popup menu at screen position (x,y). Items are copied. */
void ui_menu_open(int x, int y, const ui_menu_item_t *items, int count,
                  ui_menu_cb callback, void *ctx);
int  desktop_context_is_open(void);
void desktop_context_open(int x, int y);
void desktop_context_close(void);
void desktop_context_draw(void);
int  desktop_context_click(int x, int y);
int  desktop_context_hover(int x, int y);
