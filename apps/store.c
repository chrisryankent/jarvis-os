/*
 * =============================================================================
 * Kryzen OS — Apps (apps/store.c)
 * Language: C17
 *
 * The software window.
 *   Installed / Available   Kryzen .jpk packages installed locally or found
 *                           in Downloads, Documents, Desktop and USB drives
 *   Linux packages          real packages from the configured Debian apt
 *                           repositories, installed by the OS apt/dpkg code
 * Opening a .jpk in Files shows the install confirmation here.
 * =============================================================================
 */

#include "../kernel/kernel.h"
#include "../wm/wm.h"
#include "../desktop/ui.h"
#include <string.h>
#include <stdio.h>

#define ST_TAB_H   44
#define ST_ROW_H   64
#define ST_MAX     24
#define ST_APT_MAX 32

typedef struct { pkg_info_t info; char path[200]; } avail_t;

static struct {
    wm_window_t *window;
    int tab;                                /* 0 installed, 1 available, 2 Linux */
    pkg_info_t installed[ST_MAX]; int installed_n;
    avail_t avail[ST_MAX]; int avail_n;
    uint32_t seen_pkg, seen_storage;
    int scroll;
    /* install confirmation */
    int confirm;
    char confirm_path[200];
    pkg_info_t confirm_info;
    char confirm_err[96];
    char apt_query[64];
    apt_store_package_t apt[ST_APT_MAX]; int apt_n;
    int apt_searched, apt_search_error, apt_query_focus;
    uint32_t apt_job;
    int apt_job_kind;                      /* 1 update, 2 install, 3 remove */
    char apt_job_package[96];
    char apt_status[160];
} st;

static int store_open(void)
{
    desktop_app_t *app = desktop_app_get(desktop_app_find("Apps"));
    return app && app->window != NULL;
}

static void scan_folder(const char *dir)
{
    static char listing[8192];
    if (vfs_list(dir, listing, sizeof(listing)) < 0) return;
    size_t dlen = strlen(dir);
    for (const char *p = listing; *p && st.avail_n < ST_MAX;) {
        const char *eol = strchr(p, '\n');
        if (!eol) eol = p + strlen(p);
        const char *full = strchr(p, '/');
        size_t flen = full ? (size_t)(eol - full) : 0;
        if (!strncmp(p, "[file] ", 7) && full && flen > dlen + 5 && flen < 200 &&
            !strncmp(full, dir, dlen) && full[dlen] == '/' && !memchr(full + dlen + 1, '/', flen - dlen - 1) &&
            !strncmp(eol - 4, ".jpk", 4)) {
            avail_t *a = &st.avail[st.avail_n];
            memcpy(a->path, full, flen);
            a->path[flen] = 0;
            char err[8];
            if (pkg_inspect(a->path, &a->info, err, sizeof(err)) == 0) st.avail_n++;
        }
        p = *eol ? eol + 1 : eol;
    }
}

static void store_reload(void)
{
    st.installed_n = pkg_list(st.installed, ST_MAX);
    st.avail_n = 0;
    scan_folder("/kryzen/data/Downloads");
    scan_folder("/kryzen/data");
    scan_folder("/kryzen/desktop");
    drive_info_t drives[8];
    int n = storage_list(drives, 8);
    for (int i = 0; i < n; i++)
        if (drives[i].removable && drives[i].mount[0]) scan_folder(drives[i].mount);
    st.seen_pkg = g_pkg_generation;
    st.seen_storage = g_storage_generation;
}

/* Called by Files when a package is opened. */
void apps_store_show_install(const char *path)
{
    desktop_app_launch(desktop_app_find("Apps"));
    if (!store_open()) return;
    snprintf(st.confirm_path, sizeof(st.confirm_path), "%s", path);
    st.confirm_err[0] = 0;
    if (pkg_inspect(path, &st.confirm_info, st.confirm_err, sizeof(st.confirm_err)) != 0) {
        notification_show("Install", st.confirm_err, NOTIF_WARNING, 6000);
        return;
    }
    st.confirm = 1;
    desktop_invalidate();
}

static void do_install(const char *path)
{
    pkg_info_t info;
    char err[96], msg[128];
    if (pkg_install(path, &info, err, sizeof(err)) == 0) {
        snprintf(msg, sizeof(msg), "%s %s is installed. Find it in Start or under Installed.", info.title, info.version);
        notification_show("App installed", msg, NOTIF_INFO, 6000);
        st.tab = 0;
    } else {
        notification_show("Install failed", err, NOTIF_CRITICAL, 7000);
    }
    store_reload();
}

static void apt_search(void)
{
    st.apt_n = 0;
    st.apt_search_error = 0;
    st.apt_searched = 1;
    if (!st.apt_query[0]) { snprintf(st.apt_status, sizeof(st.apt_status), "Enter a package name or search term."); return; }
    int n = apt_store_search(st.apt_query, st.apt, ST_APT_MAX);
    if (n < 0) {
        st.apt_search_error = n;
        snprintf(st.apt_status, sizeof(st.apt_status), "%s",
                 n == -2 ? "Wait for the current apt operation to finish." : "No package catalog yet. Select Update catalog first.");
        return;
    }
    st.apt_n = n;
    if (n) snprintf(st.apt_status, sizeof(st.apt_status), "%d Debian package(s) found.", n);
    else snprintf(st.apt_status, sizeof(st.apt_status), "No matching Debian packages.");
}

static void apt_start_job(int kind, const char *package)
{
    if (st.apt_job) {
        notification_show("Software", "Wait for the current package operation to finish.", NOTIF_WARNING, 5000);
        return;
    }
    if (!user_is_admin()) {
        notification_show("Administrator required", "Sign in with an administrator account to change system packages.", NOTIF_WARNING, 6000);
        return;
    }
    const char *op = kind == 1 ? "update" : kind == 2 ? "install" : "remove";
    uint32_t pid = apt_store_start(op, package);
    if (!pid) {
        notification_show("Software", "The apt operation could not start. Check the catalog and package name.", NOTIF_WARNING, 6000);
        return;
    }
    st.apt_job = pid;
    st.apt_job_kind = kind;
    snprintf(st.apt_job_package, sizeof(st.apt_job_package), "%s", package ? package : "");
    snprintf(st.apt_status, sizeof(st.apt_status), "%s",
             kind == 1 ? "Updating Debian package catalog…" : kind == 2 ? "Installing from Debian…" : "Removing Debian package…");
}

static void apt_poll_job(void)
{
    if (!st.apt_job) return;
    int r = apt_store_job_state(st.apt_job);
    if (r == 0) return;
    int kind = st.apt_job_kind;
    char package[sizeof(st.apt_job_package)];
    snprintf(package, sizeof(package), "%s", st.apt_job_package);
    st.apt_job = 0;
    st.apt_job_kind = 0;
    st.apt_job_package[0] = 0;
    if (r > 0) {
        if (kind == 1) {
            snprintf(st.apt_status, sizeof(st.apt_status), "Debian catalog updated. Search for an app.");
            if (st.apt_query[0]) apt_search();
        } else if (kind == 2) {
            if (st.apt_query[0]) apt_search();
            snprintf(st.apt_status, sizeof(st.apt_status), "%s installed.", package);
            notification_show("Software installed", package, NOTIF_INFO, 5000);
        } else {
            if (st.apt_query[0]) apt_search();
            snprintf(st.apt_status, sizeof(st.apt_status), "%s removed.", package);
            notification_show("Software removed", package, NOTIF_INFO, 5000);
        }
    } else {
        snprintf(st.apt_status, sizeof(st.apt_status), "The apt operation failed. Open Terminal for the package manager output.");
        notification_show("Software operation failed", "Open Terminal to see the apt error and correct it.", NOTIF_WARNING, 7000);
    }
}

/* ---- Drawing ------------------------------------------------------------- */
static void draw_row(int x, int y, int w, const pkg_info_t *p, const char *b1, const char *b2, int hl)
{
    char line[160], size[24];
    ui_card(x, y, w, ST_ROW_H - 6);
    icon_draw(ICON_PROGRAM, x + 12, y + 12, 34);
    snprintf(line, sizeof(line), "%s  %s", p->title, p->version);
    ui_text_fit(x + 58, y + 8, w - 300, line, T(TEXT));
    if (p->bytes < 1024 * 1024) snprintf(size, sizeof(size), "%u KB", (unsigned)((p->bytes + 1023) / 1024));
    else snprintf(size, sizeof(size), "%u MB", (unsigned)(p->bytes >> 20));
    snprintf(line, sizeof(line), "%s%s%s", p->publisher[0] ? p->publisher : "Unknown publisher", "  -  ", size);
    ui_text_fit(x + 58, y + 26, w - 300, line, T(TEXT_DIM));
    ui_text_fit(x + 58, y + 42, w - 300, p->description, T(TEXT_DIM));
    if (b1) ui_button(x + w - 220, y + 14, 100, 30, b1, hl ? T(ACCENT) : T(HOVER), hl ? T(ACCENT_TEXT) : T(TEXT));
    if (b2) ui_button(x + w - 112, y + 14, 100, 30, b2, T(HOVER), T(TEXT));
}

static void draw_confirm(int x, int y, int w, int h)
{
    int pw = 440, ph = 230, px = x + (w - pw) / 2, py = y + (h - ph) / 2;
    pkg_info_t *p = &st.confirm_info;
    char line[200];

    fb_blend_rect(x, y, w, h, 0x00000000, 110);
    fb_fill_rounded_rect(px, py, pw, ph, 8, T(BORDER));
    fb_fill_rounded_rect(px + 1, py + 1, pw - 2, ph - 2, 7, T(MENU));
    icon_draw(ICON_PACKAGE, px + 20, py + 20, 40);
    snprintf(line, sizeof(line), "%s %s %s?", p->installed ? "Reinstall" : "Install", p->title, p->version);
    ui_text_fit(px + 76, py + 22, pw - 96, line, T(TEXT));
    snprintf(line, sizeof(line), "From %s", p->publisher[0] ? p->publisher : "an unknown publisher");
    ui_text_fit(px + 76, py + 42, pw - 96, line, T(TEXT_DIM));
    ui_text_fit(px + 20, py + 80, pw - 40, p->description, T(TEXT));
    snprintf(line, sizeof(line), "%u file(s) will be installed in /kryzen/apps/%s", p->files, p->name);
    ui_text_fit(px + 20, py + 108, pw - 40, line, T(TEXT_DIM));
    ui_text_fit(px + 20, py + 128, pw - 40, "Packages are not signed: only install apps you trust.", T(WARN));
    ui_button(px + pw - 220, py + ph - 48, 100, 32, p->installed ? "Reinstall" : "Install", T(ACCENT), T(ACCENT_TEXT));
    ui_button(px + pw - 112, py + ph - 48, 92, 32, "Cancel", T(HOVER), T(TEXT));
}

static void draw_apt_catalog(int x, int y, int w, int h)
{
    int field_w = w - 330;
    if (field_w < 150) field_w = 150;
    ui_card(x + 12, y + ST_TAB_H + 8, field_w, 34);
    fb_draw_text(x + 22, y + ST_TAB_H + 18, st.apt_query[0] ? st.apt_query : "Search Debian packages…",
                 st.apt_query[0] ? T(TEXT) : T(TEXT_DIM));
    ui_button(x + 20 + field_w, y + ST_TAB_H + 9, 82, 32, "Search", T(HOVER), T(TEXT));
    ui_button(x + w - 126, y + ST_TAB_H + 9, 112, 32, "Update catalog", T(ACCENT), T(ACCENT_TEXT));
    if (st.apt_status[0]) ui_text_fit(x + 14, y + ST_TAB_H + 48, w - 28, st.apt_status, T(TEXT_DIM));
    else if (!st.apt_searched) ui_text_fit(x + 14, y + ST_TAB_H + 48, w - 28,
                                           "Search packages from the configured Debian repositories.", T(TEXT_DIM));

    int start_y = ST_TAB_H + 72;
    int rows = (h - start_y - 8) / ST_ROW_H;
    if (rows < 1) rows = 1;
    if (st.apt_searched && st.apt_search_error == -1 && !st.apt_job)
        ui_text_center(x, y + start_y + 14, w, "Update catalog to download the real Debian package list.", T(WARN));
    else if (st.apt_searched && st.apt_search_error == 0 && st.apt_query[0] && !st.apt_n)
        ui_text_center(x, y + start_y + 14, w, "No matching packages. Try a broader search.", T(TEXT_DIM));
    for (int i = 0; i < st.apt_n && i < rows; i++) {
        int ry = y + start_y + i * ST_ROW_H;
        apt_store_package_t *p = &st.apt[i];
        ui_card(x + 12, ry, w - 24, ST_ROW_H - 6);
        icon_draw(ICON_PACKAGE, x + 22, ry + 10, 30);
        char title[180];
        snprintf(title, sizeof(title), "%s  %s%s", p->name, p->version, p->installed ? "  (installed)" : "");
        ui_text_fit(x + 62, ry + 8, w - 190, title, T(TEXT));
        ui_text_fit(x + 62, ry + 30, w - 190, p->description, T(TEXT_DIM));
        ui_button(x + w - 106, ry + 15, 88, 30, p->installed ? "Remove" : "Install",
                  p->installed ? T(HOVER) : T(ACCENT), p->installed ? T(TEXT) : T(ACCENT_TEXT));
    }
}

void store_draw_callback(wm_window_t *win, uint32_t *fb)
{
    (void)fb;
    int x, y, w, h;
    wm_get_client(win, &x, &y, &w, &h);
    apt_poll_job();
    if (st.seen_pkg != g_pkg_generation || st.seen_storage != g_storage_generation) store_reload();

    static const char *const tabs[3] = { "Installed", "Available", "Debian packages" };
    fb_fill_rect(x, y, w, ST_TAB_H, T(SURFACE));
    fb_fill_rect(x, y + ST_TAB_H - 1, w, 1, T(BORDER));
    for (int i = 0; i < 3; i++) {
        int tx = x + 12 + i * 132;
        char label[32];
        if (i == 0) snprintf(label, sizeof(label), "%s (%d)", tabs[i], st.installed_n);
        else if (i == 1) snprintf(label, sizeof(label), "%s (%d)", tabs[i], st.avail_n);
        else snprintf(label, sizeof(label), "%s", tabs[i]);
        if (st.tab == i) {
            fb_fill_rounded_rect(tx, y + 8, 128, 28, 5, T(HOVER));
            fb_fill_rounded_rect(tx + 48, y + 33, 32, 3, 1, T(ACCENT));
        }
        ui_text_center(tx, y + 14, 128, label, T(TEXT));
    }

    fb_fill_rect(x, y + ST_TAB_H, w, h - ST_TAB_H, T(WINDOW));
    if (st.tab == 2) {
        draw_apt_catalog(x, y, w, h);
        if (st.confirm) draw_confirm(x, y, w, h);
        return;
    }
    int ry = y + ST_TAB_H + 12;
    if (st.tab == 0) {
        for (int i = 0; i < st.installed_n && ry + ST_ROW_H < y + h; i++, ry += ST_ROW_H)
            draw_row(x + 12, ry, w - 24, &st.installed[i], "Open", "Uninstall", 1);
        if (!st.installed_n)
            ui_text_center(x, y + ST_TAB_H + 60, w, "No apps installed yet. See Available.", T(TEXT_DIM));
    } else {
        for (int i = 0; i < st.avail_n && ry + ST_ROW_H < y + h; i++, ry += ST_ROW_H)
            draw_row(x + 12, ry, w - 24, &st.avail[i].info,
                     st.avail[i].info.installed ? "Reinstall" : "Install", NULL, !st.avail[i].info.installed);
        if (!st.avail_n)
            ui_text_center(x, y + ST_TAB_H + 60, w, "No .jpk packages found in Downloads, Documents, Desktop or on USB drives.",
                           T(TEXT_DIM));
    }
    if (st.confirm) draw_confirm(x, y, w, h);
}

void store_event_callback(wm_window_t *win, wm_input_event_t *ev)
{
    int x, y, w, h;
    wm_get_client(win, &x, &y, &w, &h);
    if (ev->type == IE_KEY_DOWN && st.confirm) {
        if (ev->data.keyboard.key == WM_KEY_ESC) st.confirm = 0;
        else if (ev->data.keyboard.key == WM_KEY_ENTER) { st.confirm = 0; do_install(st.confirm_path); }
        return;
    }
    if (st.tab == 2 && st.apt_query_focus) {
        if (ev->type == IE_TEXT_INPUT) {
            char c = ev->data.text.ch;
            size_t n = strlen(st.apt_query);
            if (c >= 32 && c < 127 && n + 1 < sizeof(st.apt_query)) {
                st.apt_query[n] = c;
                st.apt_query[n + 1] = 0;
                st.apt_searched = 0;
                st.apt_n = 0;
            }
            return;
        }
        if (ev->type == IE_KEY_DOWN) {
            uint32_t key = ev->data.keyboard.key;
            if (key == WM_KEY_BACKSPACE && st.apt_query[0]) {
                st.apt_query[strlen(st.apt_query) - 1] = 0;
                st.apt_searched = 0;
                st.apt_n = 0;
            } else if (key == WM_KEY_ENTER) apt_search();
            else if (key == WM_KEY_ESC) st.apt_query_focus = 0;
            return;
        }
    }
    if (ev->type != IE_MOUSE_DOWN || ev->data.mouse.button != 1) return;
    int mx = ev->data.mouse.x, my = ev->data.mouse.y;

    if (st.confirm) {
        int pw = 440, ph = 230, px = (w - pw) / 2, py = (h - ph) / 2;
        if (ui_hit(mx, my, px + pw - 220, py + ph - 48, 100, 32)) { st.confirm = 0; do_install(st.confirm_path); }
        else if (ui_hit(mx, my, px + pw - 112, py + ph - 48, 92, 32)) st.confirm = 0;
        return;
    }
    if (my < ST_TAB_H) {
        for (int i = 0; i < 3; i++) if (ui_hit(mx, my, 12 + i * 132, 8, 128, 28)) {
            st.tab = i;
            st.apt_query_focus = 0;
        }
        return;
    }
    if (st.tab == 2) {
        int field_w = w - 330;
        if (field_w < 150) field_w = 150;
        if (ui_hit(mx, my, 12, ST_TAB_H + 8, field_w, 34)) {
            st.apt_query_focus = 1;
            return;
        }
        if (ui_hit(mx, my, 20 + field_w, ST_TAB_H + 9, 82, 32)) { st.apt_query_focus = 0; apt_search(); return; }
        if (ui_hit(mx, my, w - 126, ST_TAB_H + 9, 112, 32)) { st.apt_query_focus = 0; apt_start_job(1, NULL); return; }
        int start_y = ST_TAB_H + 72;
        int row = (my - start_y) / ST_ROW_H;
        int rows = (h - start_y - 8) / ST_ROW_H;
        if (rows < 1) rows = 1;
        if (row >= 0 && row < st.apt_n && row < rows && ui_hit(mx, my, w - 106, start_y + row * ST_ROW_H + 15, 88, 30)) {
            apt_store_package_t *p = &st.apt[row];
            st.apt_query_focus = 0;
            apt_start_job(p->installed ? 3 : 2, p->name);
        } else st.apt_query_focus = 0;
        return;
    }
    int row = (my - ST_TAB_H - 12) / ST_ROW_H, ry = ST_TAB_H + 12 + row * ST_ROW_H;
    int bx1 = 12 + (w - 24) - 220, bx2 = 12 + (w - 24) - 112;
    if (st.tab == 0 && row >= 0 && row < st.installed_n) {
        pkg_info_t *p = &st.installed[row];
        if (ui_hit(mx, my, bx1, ry + 14, 100, 30)) {
            desktop_app_launch(desktop_app_find("Terminal"));
            if (!pkg_run(p->name)) notification_show(p->title, "The app could not be started.", NOTIF_WARNING, 4000);
        } else if (ui_hit(mx, my, bx2, ry + 14, 100, 30)) {
            char msg[96];
            snprintf(msg, sizeof(msg), pkg_uninstall(p->name) == 0 ? "%s was uninstalled." : "%s could not be uninstalled.", p->title);
            notification_show("Apps", msg, NOTIF_INFO, 4000);
            store_reload();
        }
    } else if (st.tab == 1 && row >= 0 && row < st.avail_n) {
        if (ui_hit(mx, my, bx1, ry + 14, 100, 30)) do_install(st.avail[row].path);
    }
}

wm_window_t *store_app_open(int x, int y, int w, int h)
{
    memset(&st, 0, sizeof(st));
    wm_window_t *win = wm_create_window("Apps", x, y, w, h, WS_DEFAULT, store_draw_callback, store_event_callback);
    if (!win) return NULL;
    win->icon = ICON_STORE;
    win->min_w = 560;
    win->min_h = 320;
    st.window = win;
    store_reload();
    st.tab = st.installed_n ? 0 : 1;
    return win;
}
