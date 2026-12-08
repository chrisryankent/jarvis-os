/*
 * Tor Browser is part of the Kryzen OS runtime image. The ISO builder fetches
 * the official archive and verifies its Tor Project signature; kernel/layers.c
 * installs that payload before the browser is launched. There is deliberately
 * no first-run downloader here: a browser click starts the in-image browser.
 */
#include "kernel.h"
#include <string.h>
#include <stdio.h>

#define TB_DIR      "/kryzen/linux/opt/tor-browser"
#define TB_START    TB_DIR "/Browser/start-tor-browser"
#define TB_RUN_LOG  "/kryzen/linux/var/log/tor-browser-run.log"
#define TB_X11_PORT 6001

static uint32_t g_tb_pid, g_tb_launcher;
static char g_tb_url[1024];

static void last_line(const char *path, char *out, size_t n)
{
    static char buf[16385];
    if (!n) return;
    out[0] = 0;
    long size = vfs_size(path);
    if (size <= 0) return;
    int len;
    if (size <= (long)sizeof(buf) - 1) {
        len = vfs_read_file(path, buf, sizeof(buf));
    } else {
        int fd = vfs_open(path, VFS_FLAG_READ);
        if (fd < 0) return;
        len = vfs_pread(fd, buf, sizeof(buf) - 1, (uint64_t)size - (sizeof(buf) - 1));
        vfs_close(fd);
        if (len > 0) buf[len] = 0;
    }
    if (len <= 0) return;
    buf[len > (int)sizeof(buf) - 1 ? (int)sizeof(buf) - 1 : len] = 0;
    while (len > 0 && (buf[len - 1] == '\n' || buf[len - 1] == '\r')) buf[--len] = 0;
    char *line = strrchr(buf, '\n');
    snprintf(out, n, "%s", line ? line + 1 : buf);
}

int torbrowser_state(char *msg, size_t n)
{
    if (n) msg[0] = 0;
    if ((g_tb_pid && proc_exists(g_tb_pid)) || (g_tb_launcher && proc_exists(g_tb_launcher))) {
        last_line(TB_RUN_LOG, msg, n);
        return TB_RUNNING;
    }
    if (vfs_exists(TB_START)) {
        last_line(TB_RUN_LOG, msg, n);
        if (n && !msg[0]) {
            char version[96] = "Bundled with Kryzen OS";
            vfs_read_file(TB_DIR "/.kryzen-version", version, sizeof(version));
            snprintf(msg, n, "%s", version);
        }
        return TB_INSTALLED;
    }

    int ls = layers_state(msg, n);
    if (ls == LAYERS_INSTALLING || ls == LAYERS_WAITING) return TB_INSTALLING;
    if (ls == LAYERS_FAILED) return TB_FAILED;
    if (n) snprintf(msg, n, "Tor Browser is missing from this ISO. Rebuild the media with `make iso` to include the signed browser and runtime.");
    return TB_FAILED;
}

int torbrowser_installed(void) { return vfs_exists(TB_START); }

/* The AI install action can finish installing the signed software bundle
 * already carried by this system. It never downloads a separate browser. */
int torbrowser_install(void)
{
    if (torbrowser_installed()) return 0;
    return layers_install();
}

static void tb_launcher(void)
{
    for (int i = 0; i < 1200 && !linux_listening(TB_X11_PORT); i++) {
        if (i == 20) {
            const char *w = "Waiting for the Linux display (X server) to start\n";
            vfs_append(TB_RUN_LOG, w, strlen(w));
        }
        kthread_sleep(100);
    }
    if (!linux_listening(TB_X11_PORT)) {
        const char *w = "ERROR: the Linux display did not start, so Tor Browser has nowhere to draw\n";
        vfs_append(TB_RUN_LOG, w, strlen(w));
        kthread_exit(1);
    }
    char sh[256];
    if (!linux_find_command("sh", sh, sizeof(sh))) kthread_exit(1);
    char *argv[] = { "sh", "-c",
        "cd /opt/tor-browser/Browser && exec ./start-tor-browser --verbose ${KRYZEN_URL:+\"$KRYZEN_URL\"} > /var/log/tor-browser-run.log 2>&1", NULL };
    static char url_env[1100];
    snprintf(url_env, sizeof(url_env), "KRYZEN_URL=%s", g_tb_url);
    const char *const env[] = { "HOME=/home/owner", "USER=owner", "LOGNAME=owner", "PATH=/usr/local/bin:/usr/bin:/bin",
                                "LANG=C.UTF-8", url_env, "DISPLAY=127.0.0.1:1", "GDK_BACKEND=x11", "MOZ_ENABLE_WAYLAND=0",
                                "MOZ_DISABLE_CONTENT_SANDBOX=1", "MOZ_DISABLE_GMP_SANDBOX=1", "MOZ_DISABLE_RDD_SANDBOX=1",
                                "MOZ_DISABLE_SOCKET_PROCESS_SANDBOX=1", "MOZ_DISABLE_UTILITY_SANDBOX=1" };
    g_tb_pid = linux_exec_as(LINUX_OWNER_UID, LINUX_OWNER_UID, sh, 3, argv, "/kryzen/linux", env,
                             (int)(sizeof(env) / sizeof(env[0])));
    while (g_tb_pid && proc_exists(g_tb_pid)) kthread_sleep(200);
    kthread_exit(0);
}

int torbrowser_open(const char *url)
{
    if (!torbrowser_installed()) return -1;
    if ((g_tb_pid && proc_exists(g_tb_pid)) || (g_tb_launcher && proc_exists(g_tb_launcher))) return 0;
    snprintf(g_tb_url, sizeof(g_tb_url), "%s", url ? url : "");
    vfs_delete(TB_RUN_LOG);
    uint64_t irq;
    __asm__ volatile ("pushfq; pop %0; cli" : "=r"(irq) :: "memory");
    g_tb_launcher = proc_spawn("tor-browser", tb_launcher, PRIO_USER, 0);
    if (irq & 0x200) __asm__ volatile ("sti");
    return g_tb_launcher ? 0 : -1;
}
