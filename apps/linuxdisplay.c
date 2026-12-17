/*
 * Linux application display integration.
 *
 * Graphical applications connect directly to Kryzen's in-kernel Wayland
 * compositor. There is no per-app X server, remote-framebuffer viewer, or
 * whole-screen window in this launch path.
 */
#include "../kernel/kernel.h"
#include "../wm/wm.h"
#include "../desktop/ui.h"
#include <stdio.h>

int linux_app_window_start(const char *command, const char *title);
int wayland_start_app_as_admin(const char *command, const char *title);

int linux_display_installed(void)
{
    return layers_installed();
}

int linux_gui_start(const char *command, const char *title)
{
    if (!layers_installed()) {
        notification_post(title ? title : "Linux application",
                          "The built-in Linux runtime has not finished installing.",
                          NOTIF_WARNING, 5000);
        return -1;
    }
    return linux_app_window_start(command, title);
}

int linux_gui_start_as_admin(const char *command, const char *title)
{
    if (!layers_installed() || !user_is_admin()) {
        notification_post(title ? title : "Linux application",
                          !layers_installed() ? "The built-in Linux runtime has not finished installing."
                                              : "Sign in with an administrator account to run this app as root.",
                          NOTIF_WARNING, 5000);
        return -1;
    }
    return wayland_start_app_as_admin(command, title);
}

const char *linux_display_env(void) { return "WAYLAND_DISPLAY=wayland-0"; }

/* Kept for the old in-tree browser status surface while its launcher migrates
 * to a real Wayland top-level. Normal applications never call these hooks. */
void linux_display_attach(wm_window_t *win) { (void)win; }
void linuxdisplay_draw(wm_window_t *win, uint32_t *framebuffer)
{
    (void)framebuffer;
    int x, y, w, h; wm_get_client(win, &x, &y, &w, &h);
    fb_fill_rect(x, y, w, h, T(WINDOW));
    ui_text_fit(x + 24, y + 24, w - 48, "Applications open as Kryzen-managed windows.", T(TEXT));
}
void linuxdisplay_event(wm_window_t *win, wm_input_event_t *event)
{ (void)win; (void)event; }
