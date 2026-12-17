/* The signed Tor Browser bundle is launched as a native Wayland client. */
#include "kernel.h"
#include <string.h>
#include <stdio.h>

#define TB_START "/kryzen/linux/opt/tor-browser/Browser/start-tor-browser"
extern int wayland_start_tor(const char *url);
extern int wayland_window_count(const char *title);

int torbrowser_installed(void) { return vfs_exists(TB_START); }

int torbrowser_state(char *msg, size_t n)
{
    if (n) msg[0] = 0;
    if (wayland_window_count("Tor Browser") > 0) {
        if (n) snprintf(msg, n, "Running in Kryzen's native Wayland desktop");
        return TB_RUNNING;
    }
    if (torbrowser_installed()) {
        if (n) snprintf(msg, n, "Included and ready to open");
        return TB_INSTALLED;
    }
    int st = layers_state(msg, n);
    if (st == LAYERS_INSTALLING || st == LAYERS_WAITING) return TB_INSTALLING;
    if (st == LAYERS_FAILED) return TB_FAILED;
    if (n) snprintf(msg, n, "Tor Browser is not included in this build");
    return TB_FAILED;
}

int torbrowser_install(void)
{
    if (torbrowser_installed()) return 0;
    return layers_install();
}

int torbrowser_open(const char *url)
{
    if (!torbrowser_installed()) return -1;
    return wayland_start_tor(url);
}
