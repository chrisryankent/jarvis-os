/*
 * Tor Browser: the browser of Kryzen OS.
 *
 * The real Tor Browser from torproject.org, downloaded and checked inside
 * Kryzen OS and run through the Linux layer (it brings its own tor). There
 * is no other browser: apps/torbrowser.c is only its installer and launcher.
 */
#include "kernel.h"
#include <string.h>
#include <stdio.h>

/* ---- The real Tor Browser ---------------------------------------------------
 * Downloaded from torproject.org inside Kryzen OS by
 * /usr/local/sbin/kryzen-get-tor-browser (written by linux_install_root):
 * curl fetches the newest release, gpgv checks the Tor Project's signature
 * against their signing key's fingerprint, tar unpacks it into
 * /opt/tor-browser. The tools come from Debian first (apt). It runs as the
 * owner (uid 1000), never root: its own launcher refuses root. */
#define TB_DIR     "/kryzen/linux/opt/tor-browser"
#define TB_START   TB_DIR "/Browser/start-tor-browser"
#define TB_LOG     "/kryzen/linux/var/log/kryzen-tor-browser.log"
#define TB_RUN_LOG "/kryzen/linux/var/log/tor-browser-run.log"
#define TB_PROGRESS "/kryzen/linux/var/log/kryzen-tor-progress"   /* one line, rewritten while it downloads */
#define TB_X11_PORT 6001                                          /* the X server of apps/linuxdisplay.c */
static uint32_t g_tb_worker, g_tb_pid, g_tb_launcher;
static char g_tb_url[1024];

static void tb_say(const char *line)
{
    vfs_append(TB_LOG, line, strlen(line));
    vfs_append(TB_LOG, "\n", 1);
    terminal_printf("[TOR BROWSER] %s\n", line);
}

static void tb_installer(void)
{
    vfs_delete(TB_LOG);
    vfs_delete(TB_PROGRESS);
    /* the package lists first (a new PC has none), then the tools */
    tb_say("Reading the Debian package lists (apt update)");
    char *upd[] = { "apt", "update", NULL };
    uint32_t pid = 0;
    for (int i = 0; i < 600 && !(pid = dpkg_start(2, upd, "/kryzen/data")); i++) kthread_sleep(100);   /* apt busy: wait */
    while (pid && proc_exists(pid)) kthread_sleep(50);
    tb_say("Installing curl, xz-utils, gpgv and the X server it shows its window on (apt)");
    char *apt[] = { "apt", "install", "-y", "curl", "xz-utils", "gpgv", "ca-certificates", "tigervnc-standalone-server", NULL };
    pid = 0;
    for (int i = 0; i < 600 && !(pid = dpkg_start(8, apt, "/kryzen/data")); i++) kthread_sleep(100);
    while (pid && proc_exists(pid)) kthread_sleep(50);
    if (!vfs_exists("/kryzen/linux/usr/bin/curl") || !vfs_exists("/kryzen/linux/usr/bin/gpgv") || !vfs_exists("/kryzen/linux/usr/bin/xz")) {
        tb_say("ERROR: apt could not install curl, xz-utils and gpgv (see the Terminal)");
        kthread_exit(1);
    }
    char *argv[] = { "kryzen-get-tor-browser", NULL };
    /* Started the way dpkg starts its package scripts: the Linux root as the
     * working directory and a plain environment. Given "/" and no
     * environment the program died before its first line, silently. */
    const char *const env[] = {
        "PATH=/usr/sbin:/usr/bin:/sbin:/bin",
        "HOME=/root", "SHELL=/bin/sh", "TERM=dumb", "LC_ALL=C",
    };
    pid = linux_exec_env("/kryzen/linux/usr/local/sbin/kryzen-get-tor-browser", 1, argv,
                         "/kryzen/linux", env, (int)(sizeof(env) / sizeof(env[0])));
    while (pid && proc_exists(pid)) kthread_sleep(50);
    kthread_exit(0);
}

int torbrowser_install(void)
{
    if (g_tb_worker && proc_exists(g_tb_worker)) return 0;
    uint64_t irq;
    __asm__ volatile ("pushfq; pop %0; cli" : "=r"(irq) :: "memory");
    g_tb_worker = proc_spawn("tor-browser-install", tb_installer, PRIO_USER, 0);
    if (irq & 0x200) __asm__ volatile ("sti");
    return g_tb_worker ? 0 : -1;
}

/* The last line of a log file (its tail: a run log grows for hours). */
static void last_line(const char *path, char *out, size_t n)
{
    static char buf[16385];
    if (n) out[0] = 0;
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
    char *l = strrchr(buf, '\n');
    snprintf(out, n, "%s", l ? l + 1 : buf);
}

int torbrowser_state(char *msg, size_t n)
{
    if (g_tb_worker && proc_exists(g_tb_worker)) {
        last_line(TB_PROGRESS, msg, n);                     /* "... 42 MB of 150 MB (28%)" while it downloads */
        if (!msg[0]) last_line(TB_LOG, msg, n);
        return TB_INSTALLING;
    }
    if ((g_tb_pid && proc_exists(g_tb_pid)) || (g_tb_launcher && proc_exists(g_tb_launcher))) { last_line(TB_RUN_LOG, msg, n); return TB_RUNNING; }
    if (vfs_exists(TB_START)) {
        last_line(TB_RUN_LOG, msg, n);
        if (!msg[0]) { static char v[96]; v[0] = 0; vfs_read_file(TB_DIR "/.kryzen-version", v, sizeof(v)); snprintf(msg, n, "%s", v); }
        return TB_INSTALLED;
    }
    last_line(TB_LOG, msg, n);
    return !strncmp(msg, "ERROR", 5) ? TB_FAILED : TB_NONE;
}

int torbrowser_installed(void) { return vfs_exists(TB_START); }

/* Starts Tor Browser (its own launcher), optionally at an address or a local
 * file. The address reaches it through the environment, never through the
 * shell's command text, so no address can run commands. */
static void tb_launcher(void)
{
    /* Its window needs the X server (apps/linuxdisplay.c) listening first:
     * started at the same moment, Firefox would find no display and stop. */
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
    /* its window goes to Debian's X server (apps/linuxdisplay.c); Firefox's
     * own sandbox needs seccomp and namespaces, which the Linux layer does
     * not have yet, so it is switched off with Mozilla's own switches */
    const char *const env[] = { "HOME=/home/owner", "USER=owner", "LOGNAME=owner", "PATH=/usr/local/bin:/usr/bin:/bin",
                                "LANG=C.UTF-8", url_env, "DISPLAY=127.0.0.1:1", "GDK_BACKEND=x11", "MOZ_ENABLE_WAYLAND=0",
                                "MOZ_DISABLE_CONTENT_SANDBOX=1", "MOZ_DISABLE_GMP_SANDBOX=1", "MOZ_DISABLE_RDD_SANDBOX=1",
                                "MOZ_DISABLE_SOCKET_PROCESS_SANDBOX=1", "MOZ_DISABLE_UTILITY_SANDBOX=1" };
    g_tb_pid = linux_exec_as(LINUX_OWNER_UID, LINUX_OWNER_UID, sh, 3, argv, "/kryzen/linux", env, (int)(sizeof(env) / sizeof(env[0])));
    while (g_tb_pid && proc_exists(g_tb_pid)) kthread_sleep(200);       /* the window shows it as running */
    kthread_exit(0);
}

int torbrowser_open(const char *url)
{
    if (!vfs_exists(TB_START)) return -1;
    if ((g_tb_pid && proc_exists(g_tb_pid)) || (g_tb_launcher && proc_exists(g_tb_launcher))) return 0;
    snprintf(g_tb_url, sizeof(g_tb_url), "%s", url ? url : "");
    vfs_delete(TB_RUN_LOG);
    uint64_t irq;
    __asm__ volatile ("pushfq; pop %0; cli" : "=r"(irq) :: "memory");
    g_tb_launcher = proc_spawn("tor-browser", tb_launcher, PRIO_USER, 0);
    if (irq & 0x200) __asm__ volatile ("sti");
    return g_tb_launcher ? 0 : -1;
}
