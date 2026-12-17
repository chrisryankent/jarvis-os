/*
 * =============================================================================
 * Kryzen OS — the Windows layer (kernel/windows.c)
 * Language: C17
 *
 * Runs Windows programs (.exe, .msi) so the owner — and the AI that works this
 * PC for them — can use Windows software next to everything else. Kryzen OS
 * does not reimplement Windows: it runs Wine, the Windows program layer from
 * Debian (apt install wine64), on top of the Linux layer (kernel/linux.c).
 * Wine turns the Windows calls a program makes into the Linux calls this
 * kernel already answers. Wine's Wayland driver connects each application
 * surface to Kryzen's shared compositor and native window manager.
 *
 * Three pieces, in this order:
 *   1. apt installs wine64 and its fonts (several hundred megabytes).
 *   2. `wineboot --init` builds a Windows drive C: in /opt/windows — the
 *      registry, the system folders and the fake Windows files programs
 *      expect. This runs as the owner (uid 1000), never as root, because
 *      Wine keeps the whole Windows installation in that user's folder.
 *   3. A program is started with `wine <file>` (`wine msiexec /i <file>` for
 *      an installer, `wine start /unix <file>` for a Start Menu shortcut).
 *
 * The layer is 64-bit: Debian's wine64 runs 64-bit Windows programs. 32-bit
 * Windows programs need Debian's wine32, which needs i386 packages the Linux
 * layer does not install, so they are reported as unsupported rather than
 * started and left to fail.
 * =============================================================================
 */
#include "kernel.h"
#include <string.h>
#include <stdio.h>

#define WIN_PREFIX_LX  "/opt/windows"                            /* as Linux programs see it */
#define WIN_PREFIX     "/kryzen/linux" WIN_PREFIX_LX             /* as Kryzen OS sees it */
#define WIN_DRIVE_C    WIN_PREFIX "/drive_c"
#define WIN_WINE_FILE  WIN_PREFIX "/.kryzen-wine"                /* the wine command the setup found */
#define WIN_LOG        "/kryzen/linux/var/log/kryzen-windows.log"
#define WIN_PROGRESS   "/kryzen/linux/var/log/kryzen-windows-progress"
#define WIN_RUN_LOG    "/kryzen/linux/var/log/kryzen-windows-run.log"
#define WIN_SETUP      "/kryzen/linux/usr/local/sbin/kryzen-setup-windows"

/* Case-insensitive compare, for file name endings and program names. */
static int win_same(const char *a, const char *b)
{
    for (; *a && *b; a++, b++) {
        char x = *a >= 'A' && *a <= 'Z' ? (char)(*a + 32) : *a;
        char y = *b >= 'A' && *b <= 'Z' ? (char)(*b + 32) : *b;
        if (x != y) return 0;
    }
    return !*a && !*b;
}

static uint32_t g_win_worker;
#define WIN_RUNS 8
typedef struct {
    int used, active, group;
    char exe[512];
    uint32_t pid, launcher;
} win_run_t;
static win_run_t g_win_runs[WIN_RUNS];

static void win_launcher_0(void); static void win_launcher_1(void);
static void win_launcher_2(void); static void win_launcher_3(void);
static void win_launcher_4(void); static void win_launcher_5(void);
static void win_launcher_6(void); static void win_launcher_7(void);
static void (*const win_launchers[WIN_RUNS])(void) = {
    win_launcher_0, win_launcher_1, win_launcher_2, win_launcher_3,
    win_launcher_4, win_launcher_5, win_launcher_6, win_launcher_7
};

static void win_say(const char *line)
{
    vfs_append(WIN_LOG, line, strlen(line));
    vfs_append(WIN_LOG, "\n", 1);
    vfs_write_file(WIN_PROGRESS, "", 0);
    terminal_printf("[WINDOWS] %s\n", line);
}

/* The last line of a log (its tail: these logs grow for the whole install). */
static void win_last_line(const char *path, char *out, size_t n)
{
    static char buf[16385];
    if (n) out[0] = 0;
    long size = vfs_size(path);
    if (size <= 0) return;
    int len;
    if (size <= (long)sizeof(buf) - 1) len = vfs_read_file(path, buf, sizeof(buf));
    else {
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

/* ---- is it a Windows program? ---------------------------------------------
 * A PE file ("MZ" at the start, then a PE header the DOS stub points at),
 * or a Windows installer package (.msi, which is not a PE file). */
int windows_is_program(const char *path)
{
    const char *dot = strrchr(path, '.');
    if (dot && (win_same(dot, ".msi") || win_same(dot, ".lnk"))) return 1;
    char head[1024];
    int n = vfs_read_file(path, head, sizeof(head));
    if (n < 0x40 || head[0] != 'M' || head[1] != 'Z') return 0;
    uint32_t at;
    memcpy(&at, head + 0x3C, 4);
    if (at + 4 > (uint32_t)n) return dot && win_same(dot, ".exe");   /* header past what was read */
    return !memcmp(head + at, "PE\0\0", 4);
}

/* 1 = 64-bit, 0 = 32-bit, -1 = not a PE file (an .msi, a shortcut). */
int windows_program_bits(const char *path)
{
    char head[1024];
    int n = vfs_read_file(path, head, sizeof(head));
    if (n < 0x40 || head[0] != 'M' || head[1] != 'Z') return -1;
    uint32_t at;
    memcpy(&at, head + 0x3C, 4);
    if (at + 6 > (uint32_t)n || memcmp(head + at, "PE\0\0", 4)) return -1;
    uint16_t machine;
    memcpy(&machine, head + at + 4, 2);
    return machine == 0x8664 ? 1 : machine == 0x014C ? 0 : -1;    /* AMD64 : i386 */
}

/* ---- the Wine command -------------------------------------------------------- */
static int win_wine(char *out, size_t n)
{
    char line[200];
    if (vfs_read_file(WIN_WINE_FILE, line, sizeof(line)) <= 0) return 0;
    for (char *c = line; *c; c++) if (*c == '\n' || *c == '\r') { *c = 0; break; }
    if (!line[0]) return 0;
    snprintf(out, n, "%s", line);
    return 1;
}

int windows_installed(void)
{
    char w[200];
    return vfs_is_dir(WIN_DRIVE_C "/windows") && win_wine(w, sizeof(w));
}

/* The environment every Wine process runs in. `extra` (may be NULL) is one
 * more variable, e.g. the program to start. */
static int win_env(const char **env, int max, const char *extra, const char *display)
{
    static const char *const base[] = {
        "HOME=/home/owner", "USER=owner", "LOGNAME=owner",
        "PATH=/opt/wine-stable/bin:/usr/local/bin:/usr/bin:/bin:/usr/local/sbin:/usr/sbin:/sbin",
        "LANG=C.UTF-8", "WINEPREFIX=" WIN_PREFIX_LX, "WINEARCH=win64",
        /* no download prompts for Microsoft's .NET or its HTML engine: Wine's
         * own replacements are used instead (they need no network) */
        "WINEDLLOVERRIDES=mscoree=d;mshtml=d",
        "WINEDEBUG=-all",                                   /* quiet: the run log is for the owner, not for Wine's authors */
        "XDG_RUNTIME_DIR=/tmp",
        "XDG_SESSION_TYPE=wayland", "XDG_CURRENT_DESKTOP=Kryzen",
    };
    int n = 0;
    for (size_t i = 0; i < sizeof(base) / sizeof(base[0]) && n < max; i++) env[n++] = base[i];
    if (display && n < max) env[n++] = display;
    if (extra && n < max) env[n++] = extra;
    return n;
}

/* ---- installing ------------------------------------------------------------ */
static void win_installer(void)
{
    vfs_delete(WIN_LOG);
    vfs_delete(WIN_PROGRESS);
    /* Wine usually came with this system (kernel/layers.c): then nothing is
     * downloaded and only drive C: has to be built, which works offline. */
    int have_wine = vfs_exists("/kryzen/linux/usr/lib/wine/wine64") ||
                    vfs_exists("/kryzen/linux/usr/bin/wine64") ||
                    vfs_exists("/kryzen/linux/usr/bin/wine") ||
                    vfs_exists("/kryzen/linux/opt/wine-stable/bin/wine64");
    if (have_wine) { win_say("Wine came with this system; setting up the Windows drive C:"); goto setup; }
    win_say("Reading the Debian package lists (apt update)");
    char *upd[] = { "apt", "update", NULL };
    uint32_t pid = 0;
    for (int i = 0; i < 600 && !(pid = dpkg_start(2, upd, "/kryzen/data")); i++) kthread_sleep(100);
    while (pid && proc_exists(pid)) kthread_sleep(50);

    /* Wine itself. The `wine` metapackage wants 32-bit packages this system
     * has no place for, so wine64 is installed on its own; fonts-wine gives
     * Windows programs the fonts they draw their text with. */
    win_say("Installing Wine, the Windows program layer (several hundred MB; this takes a while)");
    char *apt[] = { "apt", "install", "-y", "wine64", "fonts-wine", "libwine", NULL };
    pid = 0;
    for (int i = 0; i < 600 && !(pid = dpkg_start(6, apt, "/kryzen/data")); i++) kthread_sleep(100);
    while (pid && proc_exists(pid)) kthread_sleep(50);

    /* drive C: — as the owner, because Wine keeps it in the owner's folder */
setup:
    win_say("Setting up the Windows drive C: (wineboot)");
    char *argv[] = { "kryzen-setup-windows", NULL };
    const char *env[20];
    int envc = win_env(env, 20, NULL, "WAYLAND_DISPLAY=wayland-0");
    pid = linux_exec_as(LINUX_OWNER_UID, LINUX_OWNER_UID, WIN_SETUP, 1, argv, "/kryzen/linux", env, envc);
    while (pid && proc_exists(pid)) kthread_sleep(50);

    if (!windows_installed()) {
        char why[200];
        win_last_line(WIN_LOG, why, sizeof(why));
        if (strncmp(why, "ERROR", 5)) win_say("ERROR: the Windows layer could not be set up (see the Terminal for what apt said)");
        kthread_exit(1);
    }
    win_say("DONE: the Windows layer is ready. Windows programs (.exe, .msi) now open here.");
    kthread_exit(0);
}

int windows_install(void)
{
    if (g_win_worker && proc_exists(g_win_worker)) return 0;
    uint64_t irq;
    __asm__ volatile ("pushfq; pop %0; cli" : "=r"(irq) :: "memory");
    g_win_worker = proc_spawn("windows-layer-install", win_installer, PRIO_USER, 0);
    if (irq & 0x200) __asm__ volatile ("sti");
    return g_win_worker ? 0 : -1;
}

int windows_state(char *msg, size_t n)
{
    if (g_win_worker && proc_exists(g_win_worker)) {
        win_last_line(WIN_PROGRESS, msg, n);
        if (!msg[0]) win_last_line(WIN_LOG, msg, n);
        return WIN_INSTALLING;
    }
    int running = 0;
    for (int i = 0; i < WIN_RUNS; i++)
        if (g_win_runs[i].active && ((g_win_runs[i].pid && proc_exists(g_win_runs[i].pid)) ||
                                     (g_win_runs[i].launcher && proc_exists(g_win_runs[i].launcher)))) running = 1;
    if (running) {
        win_last_line(WIN_RUN_LOG, msg, n);
        return WIN_RUNNING;
    }
    if (windows_installed()) {
        win_last_line(WIN_RUN_LOG, msg, n);
        return WIN_READY;
    }
    win_last_line(WIN_LOG, msg, n);
    return !strncmp(msg, "ERROR", 5) ? WIN_FAILED : WIN_NONE;
}

/* ---- running a Windows program ---------------------------------------------
 * The file reaches Wine through the environment, never through the text of a
 * shell command, so no file name can run commands of its own. */
static void win_launcher_for(win_run_t *run)
{
    for (int i = 0; i < 1200 && run->active && !wayland_ready(); i++) {
        if (i == 20) {
            const char *w = "Waiting for Kryzen's shared Wayland compositor\n";
            vfs_append(WIN_RUN_LOG, w, strlen(w));
        }
        kthread_sleep(100);
    }
    if (!run->active) kthread_exit(0);
    if (!wayland_ready()) {
        const char *w = "ERROR: Kryzen's shared Wayland compositor is unavailable\n";
        vfs_append(WIN_RUN_LOG, w, strlen(w));
        run->active = 0; run->launcher = 0;
        kthread_exit(1);
    }
    char sh[256], wine[200], cmd[700], exe_env[600], wine_env[260], wayland_env[64];
    if (!linux_find_command("sh", sh, sizeof(sh)) || !win_wine(wine, sizeof(wine))) {
        run->active = 0; run->launcher = 0; kthread_exit(1);
    }
    const char *dot = strrchr(run->exe, '.');
    int document = dot && (win_same(dot, ".doc") || win_same(dot, ".docx") || win_same(dot, ".odt") ||
                           win_same(dot, ".rtf") || win_same(dot, ".ott") || win_same(dot, ".xls") ||
                           win_same(dot, ".xlsx") || win_same(dot, ".ods") || win_same(dot, ".ppt") ||
                           win_same(dot, ".pptx") || win_same(dot, ".odp"));
    const char *how = dot && win_same(dot, ".msi") ? "\"$KRYZEN_WINE\" msiexec /i \"$KRYZEN_EXE\""
                    : (document || (dot && win_same(dot, ".lnk"))) ? "\"$KRYZEN_WINE\" start /unix \"$KRYZEN_EXE\""
                    : "\"$KRYZEN_WINE\" \"$KRYZEN_EXE\"";
    snprintf(cmd, sizeof(cmd),
             "cd \"$(dirname \"$KRYZEN_EXE\")\" 2>/dev/null || cd /home/owner; exec %s >> /var/log/kryzen-windows-run.log 2>&1", how);
    snprintf(exe_env, sizeof(exe_env), "KRYZEN_EXE=%s", run->exe);
    snprintf(wine_env, sizeof(wine_env), "KRYZEN_WINE=%s", wine);
    if (run->group > 0)
        snprintf(wayland_env, sizeof(wayland_env), "WAYLAND_DISPLAY=wayland-app-%d", run->group);
    else
        snprintf(wayland_env, sizeof(wayland_env), "WAYLAND_DISPLAY=wayland-0");
    char *argv[] = { "sh", "-c", cmd, NULL };
    const char *env[24];
    int envc = win_env(env, 22, exe_env, wayland_env);
    env[envc++] = wine_env;
    run->pid = linux_exec_as(LINUX_OWNER_UID, LINUX_OWNER_UID, sh, 3, argv, "/kryzen/linux", env, envc);
    while (run->active && run->pid && proc_exists(run->pid)) kthread_sleep(200);
    run->pid = 0; run->active = 0; run->launcher = 0;
    desktop_invalidate();
    kthread_exit(0);
}

#define WIN_LAUNCHER(N) static void win_launcher_##N(void) { win_launcher_for(&g_win_runs[N]); }
WIN_LAUNCHER(0) WIN_LAUNCHER(1) WIN_LAUNCHER(2) WIN_LAUNCHER(3)
WIN_LAUNCHER(4) WIN_LAUNCHER(5) WIN_LAUNCHER(6) WIN_LAUNCHER(7)

int windows_run_on_display(const char *path, int display)
{
    if (display < 0) display = 0;
    if (!windows_installed() || !path || !path[0]) return -1;
    char lx[512];
    if (!strncmp(path, "/kryzen/linux/", 14)) snprintf(lx, sizeof(lx), "%s", path + 13);
    else snprintf(lx, sizeof(lx), "%s", path);
    int slot = -1;
    uint64_t irq;
    __asm__ volatile ("pushfq; pop %0; cli" : "=r"(irq) :: "memory");
    for (int i = 0; i < WIN_RUNS; i++) {
        if (!g_win_runs[i].active &&
            (!g_win_runs[i].launcher || !proc_exists(g_win_runs[i].launcher)) &&
            (!g_win_runs[i].pid || !proc_exists(g_win_runs[i].pid))) {
            slot = i;
            g_win_runs[i].used = g_win_runs[i].active = 1;
            g_win_runs[i].group = display;
            snprintf(g_win_runs[i].exe, sizeof(g_win_runs[i].exe), "%s", lx);
            break;
        }
    }
    if (irq & 0x200) __asm__ volatile ("sti");
    if (slot < 0) return -2;
    vfs_delete(WIN_RUN_LOG);
    g_win_runs[slot].launcher = proc_spawn("windows-program", win_launchers[slot], PRIO_USER, 0);
    if (!g_win_runs[slot].launcher) { g_win_runs[slot].active = 0; return -1; }
    return 0;
}

int windows_run(const char *path)
{
    return windows_run_on_display(path, 1);
}

void windows_stop_display(int display)
{
    for (int i = 0; i < WIN_RUNS; i++) {
        win_run_t *run = &g_win_runs[i];
        if (!run->active || run->group != display) continue;
        run->active = 0;
        if (run->pid && proc_exists(run->pid)) proc_kill(run->pid);
        if (run->launcher && proc_exists(run->launcher)) proc_kill(run->launcher);
    }
}

/* ---- the installed Windows programs ----------------------------------------
 * Wine puts a shortcut in drive C:'s Start Menu for everything installed in
 * it, exactly as Windows does. Each line of `out` is one program:
 * "<name>\t<path of the shortcut>". Returns how many were found. */
int windows_programs(char *out, size_t max)
{
    static char listing[65536];
    int count = 0;
    size_t used = 0;
    if (max) out[0] = 0;
    static const char *const menus[] = {
        WIN_DRIVE_C "/ProgramData/Microsoft/Windows/Start Menu/Programs",
        WIN_DRIVE_C "/users/owner/AppData/Roaming/Microsoft/Windows/Start Menu/Programs",
        WIN_DRIVE_C "/users/Public/Desktop",
        WIN_DRIVE_C "/users/owner/Desktop",
    };
    for (size_t m = 0; m < sizeof(menus) / sizeof(menus[0]); m++) {
        if (!vfs_is_dir(menus[m])) continue;
        if (vfs_list(menus[m], listing, sizeof(listing)) < 0) continue;
        for (char *p = listing; *p;) {
            char *eol = strchr(p, '\n');
            if (!eol) eol = p + strlen(p);
            char *full = strchr(p, '/');
            if (strncmp(p, "[file]", 6) || !full || full >= eol) { p = *eol ? eol + 1 : eol; continue; }
            char path[400];
            snprintf(path, sizeof(path), "%.*s", (int)(eol - full), full);
            const char *dot = strrchr(path, '.');
            if (!dot || !win_same(dot, ".lnk")) { p = *eol ? eol + 1 : eol; continue; }
            const char *slash = strrchr(path, '/');
            char name[160];
            snprintf(name, sizeof(name), "%.*s", (int)(dot - (slash + 1)), slash + 1);
            /* Wine writes a shortcut for its own tools too: those are not programs the owner installed */
            if (win_same(name, "Wine") || win_same(name, "Uninstall Wine")) { p = *eol ? eol + 1 : eol; continue; }
            char line[600];
            int n = snprintf(line, sizeof(line), "%s\t%s\n", name, path);
            if (used + (size_t)n + 1 < max) { memcpy(out + used, line, (size_t)n); used += (size_t)n; out[used] = 0; }
            count++;
            p = *eol ? eol + 1 : eol;
        }
    }
    return count;
}

/* The script wineboot runs through, written at every start (so a fix to it
 * reaches a PC that already has the layer). It runs as the owner. */
void windows_install_scripts(void)
{
    static const char setup[] =
        "#!/bin/sh\n"
        "# Kryzen OS: builds the Windows drive C: with Wine (run as the owner).\n"
        "LOG=/var/log/kryzen-windows.log\n"
        "PROG=/var/log/kryzen-windows-progress\n"
        "say() { echo \"$*\"; echo \"$*\" >> \"$LOG\"; : > \"$PROG\"; }\n"
        "progress() { echo \"$*\" > \"$PROG\"; }\n"
        "fail() { say \"ERROR: $*\"; exit 1; }\n"
        "WINE=\n"
        "# Debian installs the 64-bit Wine under several names depending on its version\n"
        "for w in wine64 wine /usr/lib/wine/wine64 /usr/lib/wine/wine; do\n"
        "    if command -v \"$w\" > /dev/null 2>&1; then WINE=$w; break; fi\n"
        "    if [ -x \"$w\" ]; then WINE=$w; break; fi\n"
        "done\n"
        "[ -n \"$WINE\" ] || fail \"Wine is not installed: apt could not fetch wine64 (check the network in Settings)\"\n"
        "say \"Using $WINE\"\n"
        "mkdir -p \"$WINEPREFIX\" || fail \"cannot create $WINEPREFIX\"\n"
        "progress \"Building the Windows drive C: — this takes a few minutes the first time\"\n"
        "\"$WINE\" wineboot --init >> \"$LOG\" 2>&1\n"
        "# wineboot returns before the server has finished writing the registry\n"
        "if command -v wineserver > /dev/null 2>&1; then wineserver -w; else sleep 20; fi\n"
        "[ -d \"$WINEPREFIX/drive_c/windows\" ] || fail \"wineboot did not create a Windows drive (see $LOG)\"\n"
        "echo \"$WINE\" > \"$WINEPREFIX/.kryzen-wine\"\n"
        "say \"Drive C: is ready in $WINEPREFIX\"\n"
        "";
    vfs_mkdir("/kryzen/linux/usr/local/sbin");
    vfs_write_file(WIN_SETUP, setup, sizeof(setup) - 1);
}
