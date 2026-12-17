/* Tor Browser is a regular Wayland application surface, not an embedded
 * framebuffer view. The desktop routes its xdg_toplevel into Kryzen's window
 * manager and taskbar like every other Linux or Wine window. */
#include "../kernel/kernel.h"
#include "../wm/wm.h"
#include <stdio.h>

wm_window_t *wayland_window_by_title(const char *title);
void torbrowser_open_url(const char *url);

wm_window_t *torbrowser_app_open(int x, int y, int w, int h)
{
    (void)x; (void)y; (void)w; (void)h;
    torbrowser_open_url(NULL);
    return wayland_window_by_title("Tor Browser");
}

void torbrowser_reopen(void) { torbrowser_open_url(NULL); }

void torbrowser_open_url(const char *url)
{
    if (!torbrowser_installed()) {
        if (layers_present()) layers_install();
        return;
    }
    if (torbrowser_open(url) != 0)
        terminal_printf("[TOR] Could not open Tor Browser through Kryzen's Wayland compositor\n");
}

void torbrowser_open_file(const char *path)
{
    if (!path) return;
    char url[700]; snprintf(url, sizeof(url), "file://%s", path);
    torbrowser_open_url(url);
}
