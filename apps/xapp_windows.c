/* Compatibility entry points for installed Linux and Wine applications.
 * Their xdg_toplevel surfaces are created and owned by desktop/wayland.c;
 * this file only connects the app catalogue and taskbar to those surfaces. */
#include "../kernel/kernel.h"
#include "../wm/wm.h"
#include "../desktop/ui.h"
#include <string.h>

int wayland_start_app(const char *command, const char *title, int is_windows);
int wayland_is_window(wm_window_t *win);
wm_window_t *wayland_window_by_title(const char *title);
int wayland_window_count(const char *title);
wm_window_t *wayland_window_at_title(const char *title, int ordinal);
const char *wayland_window_title(wm_window_t *win);

int linux_app_window_start(const char *command, const char *title)
{
    if (!layers_installed()) {
        notification_post(title ? title : "Linux application",
                          "Install the built-in Linux application layer before opening this app.",
                          NOTIF_WARNING, 5000);
        return -1;
    }
    return wayland_start_app(command, title ? title : "Application", 0);
}

int windows_app_window_start(const char *path, const char *title)
{
    if (!windows_installed()) {
        notification_post(title ? title : "Windows application",
                          "Install the Windows compatibility layer before opening this app.",
                          NOTIF_WARNING, 5000);
        return -1;
    }
    return wayland_start_app(path, title ? title : "Windows application", 1);
}

int linux_app_is_window(wm_window_t *win) { return wayland_is_window(win); }
wm_window_t *linux_app_window_by_title(const char *title) { return wayland_window_by_title(title); }
int linux_app_window_count_by_title(const char *title) { return wayland_window_count(title); }
wm_window_t *linux_app_window_at_title(const char *title, int ordinal)
{ return wayland_window_at_title(title, ordinal); }
const char *linux_app_window_title(wm_window_t *win) { return wayland_window_title(win); }
