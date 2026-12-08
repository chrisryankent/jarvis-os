/*
 * =============================================================================
 * Kryzen OS — the built-in runtime layers (kernel/layers.c)
 * Language: C17
 *
 * The Linux layer's Debian base, the X server, the Windows layer (Wine) and
 * the real Tor Browser are part of Kryzen OS, not something the owner's PC
 * downloads the first time they are wanted. tools/build_layers.py collects
 * them on the build machine into one ustar archive, which travels with the
 * system in two ways:
 *
 *   live media      GRUB hands it to the kernel as the Multiboot2 module
 *                   "kryzen-layers" (payload 3, see boot/multiboot2.asm)
 *   installed disk  the installer copies it to the EFI System Partition as
 *                   EFI/Kryzen/layers.tar, where this code finds it at the
 *                   first boot of the installed system
 *
 * Either way it is unpacked once, into the Linux layer's own package cache,
 * and installed offline by the OS's own dpkg — the same code path a later
 * `apt install` uses, so nothing about the result is special. A stamp file
 * records that it is done, so later boots skip straight past.
 *
 * The archive holds:
 *   debs/<name>.deb      Debian packages
 *   install-order        one package file name per line, dependencies first
 *   tor-browser.tar.xz   the Tor Browser release (signature checked at build)
 *   tor-browser.version  its file name
 *   manifest             what is inside
 * =============================================================================
 */
#include "kernel.h"
#include <string.h>
#include <stdio.h>

#define LX_ROOT     "/kryzen/linux"
#define LAY_ARCHIVE LX_ROOT "/var/cache/apt/archives"
#define LAY_TORDIR  LX_ROOT "/var/cache/tor-browser"
#define LAY_TORBALL LAY_TORDIR "/tor-browser-linux-x86_64.tar.xz"
#define LAY_STAMP   LX_ROOT "/var/lib/kryzen-layers.stamp"
/* Written once the packages are in, so a reboot part way through does not
 * unpack and reinstall all 249 of them again before it gets to Tor. */
#define LAY_STAGE   LX_ROOT "/var/lib/kryzen-layers.debs"
#define LAY_LOG     LX_ROOT "/var/log/kryzen-layers.log"
#define LAY_PROGRESS LX_ROOT "/var/log/kryzen-layers-progress"
#define LAY_ESP_FILE "/EFI/Kryzen/layers.tar"
#define TB_START    LX_ROOT "/opt/tor-browser/Browser/start-tor-browser"
#define LX_CWD      "/kryzen/data"   /* a working directory the kernel resolves */

/* Where this system's copy of the archive is: in memory (a boot module) or
 * in a file on a mounted FAT volume (the EFI System Partition). */
typedef struct {
    const uint8_t *mem;
    uint64_t       size;
    char           path[128];
} lay_src_t;

static uint32_t g_lay_worker;
static char     g_lay_manifest[256];

/* Where each package sits in the archive. Built by reading only the 512-byte
 * headers, so nothing is held in memory: a package is taken out, installed
 * and deleted again, which is what keeps a big archive from filling RAM. */
#define LAY_MAX_DEBS 2048
typedef struct { char name[88]; uint64_t at, size; } lay_entry_t;
static lay_entry_t *g_lay_index;
static int g_lay_ndebs;

static void lay_say(const char *line)
{
    vfs_append(LAY_LOG, line, strlen(line));
    vfs_append(LAY_LOG, "\n", 1);
    vfs_write_file(LAY_PROGRESS, "", 0);
    terminal_printf("[LAYERS] %s\n", line);
}

static void lay_progress(const char *line)
{
    vfs_write_file(LAY_PROGRESS, line, strlen(line));
}

/* ---- finding the archive ----------------------------------------------------- */

/* The EFI System Partition of an installed system, among the mounted FAT
 * volumes (/kryzen/sda1, /kryzen/nvme0n1p1 ...). */
static int lay_find_esp(char *out, size_t n)
{
    static char listing[8192];
    if (vfs_list("/kryzen", listing, sizeof(listing)) < 0) return 0;
    for (char *p = listing; *p;) {
        char *eol = strchr(p, '\n');
        if (!eol) eol = p + strlen(p);
        char *full = strchr(p, '/');
        if (!strncmp(p, "[dir]", 5) && full && full < eol) {
            char mount[96], cand[160];
            snprintf(mount, sizeof(mount), "%.*s", (int)(eol - full), full);
            snprintf(cand, sizeof(cand), "%s%s", mount, LAY_ESP_FILE);
            int is_dir = 0;
            uint32_t size = 0;
            if (fatfs_owns(cand) && fatfs_stat(cand, &is_dir, &size) == 0 && !is_dir && size > 1024) {
                snprintf(out, n, "%s", cand);
                return 1;
            }
        }
        p = *eol ? eol + 1 : eol;
    }
    return 0;
}

static int lay_source(lay_src_t *s)
{
    memset(s, 0, sizeof(*s));
    const void *data = NULL;
    size_t size = 0;
    if (kernel_installer_payload(3, &data, &size) == 0 && size > 1024) {   /* live media */
        s->mem = (const uint8_t *)data;
        s->size = size;
        return 1;
    }
    char path[128];
    if (lay_find_esp(path, sizeof(path))) {                                 /* installed system */
        int is_dir = 0;
        uint32_t fsize = 0;
        if (fatfs_stat(path, &is_dir, &fsize) == 0 && !is_dir) {
            snprintf(s->path, sizeof(s->path), "%s", path);
            s->size = fsize;
            return 1;
        }
    }
    return 0;
}

/* Hands a boot module's pages back to the frame allocator. */
static void lay_release(lay_src_t *s)
{
    if (!s->mem || !s->size) return;
    uint64_t base = (uint64_t)(uintptr_t)s->mem & ~0xFFFULL;
    uint64_t end = ((uint64_t)(uintptr_t)s->mem + s->size + 0xFFF) & ~0xFFFULL;
    s->mem = NULL;
    pmm_free_range(base, end - base);
    terminal_printf("[LAYERS] %u KB of memory the built-in software used is free again\n",
                    (unsigned)((end - base) / 1024));
}

static int lay_read(const lay_src_t *s, uint64_t off, void *buf, size_t n)
{
    if (!n) return 0;
    if (off + n > s->size) return -1;
    if (s->mem) { memcpy(buf, s->mem + off, n); return 0; }
    return fatfs_read(s->path, off, buf, n) == (int)n ? 0 : -1;
}

/* ---- ustar ------------------------------------------------------------------- */
static uint64_t lay_octal(const char *p, int n)
{
    uint64_t v = 0;
    for (int i = 0; i < n && p[i]; i++)
        if (p[i] >= '0' && p[i] <= '7') v = v * 8 + (uint64_t)(p[i] - '0');
    return v;
}

/* Steps to the next regular file. *pos starts at 0; on return it is the
 * offset of the entry's data. 1 = an entry, 0 = the end, -1 = damaged. */
static int lay_next(const lay_src_t *s, uint64_t *pos, char *name, size_t nl, uint64_t *size)
{
    char hdr[512];
    for (;;) {
        if (*pos + 512 > s->size) return 0;
        if (lay_read(s, *pos, hdr, 512) != 0) return -1;
        int empty = 1;
        for (int i = 0; i < 512 && empty; i++) if (hdr[i]) empty = 0;
        if (empty) return 0;
        if (memcmp(hdr + 257, "ustar", 5)) return -1;
        uint64_t sz = lay_octal(hdr + 124, 12);
        char type = hdr[156];
        *pos += 512;
        if (type == '0' || type == 0) {
            snprintf(name, nl, "%.*s", 100, hdr);
            *size = sz;
            return 1;
        }
        *pos += (sz + 511) & ~511ULL;                      /* a folder or something else: skip it */
    }
}

/* Why the last lay_extract failed, so the log can say something useful. */
static char g_lay_why[96];

/* Copies one entry out of the archive into a file in the Linux layer. */
static int lay_extract(const lay_src_t *s, uint64_t at, uint64_t size, const char *dest)
{
    enum { CHUNK = 262144 };
    uint8_t *buf = (uint8_t *)kmalloc_large(CHUNK);
    if (!buf) {
        snprintf(g_lay_why, sizeof(g_lay_why), "no memory for a %d KB copy buffer", CHUNK / 1024);
        return -1;
    }
    vfs_delete(dest);
    int fd = vfs_open(dest, VFS_FLAG_WRITE | VFS_FLAG_CREATE);
    if (fd < 0) {
        snprintf(g_lay_why, sizeof(g_lay_why), "could not create %s", dest);
        kfree_large(buf, CHUNK);
        return -1;
    }
    int rc = 0;
    for (uint64_t done = 0; done < size;) {
        size_t k = size - done < CHUNK ? (size_t)(size - done) : CHUNK;
        if (lay_read(s, at + done, buf, k) != 0) {
            snprintf(g_lay_why, sizeof(g_lay_why), "read failed %u KB into the archive (at %u KB)",
                     (unsigned)(done / 1024), (unsigned)((at + done) / 1024));
            rc = -1;
            break;
        }
        if (vfs_write(fd, buf, k) < 0) {
            snprintf(g_lay_why, sizeof(g_lay_why), "write failed %u KB into %s (disk full?)",
                     (unsigned)(done / 1024), dest);
            rc = -1;
            break;
        }
        done += k;
    }
    vfs_close(fd);
    kfree_large(buf, CHUNK);
    if (rc) vfs_delete(dest);
    return rc;
}

/* ---- installing --------------------------------------------------------------- */

/* dpkg -i for one batch of packages already in the cache. */
static int lay_dpkg(char **argv, int argc)
{
    uint32_t pid = 0;
    for (int i = 0; i < 1200 && !(pid = dpkg_start(argc, argv, "/kryzen/data")); i++) kthread_sleep(100);
    if (!pid) return -1;
    while (proc_exists(pid)) kthread_sleep(50);
    return 0;
}

static void lay_worker(void)
{
    lay_src_t src;
    if (!lay_source(&src)) { g_lay_worker = 0; kthread_exit(1); }

    vfs_delete(LAY_LOG);
    vfs_delete(LAY_PROGRESS);
    lay_say("Installing the layers that came with this system (no download needed)");
    static const char *const dirs[] = { LX_ROOT "/var", LX_ROOT "/var/cache", LX_ROOT "/var/cache/apt",
                                        LAY_ARCHIVE, LAY_TORDIR, LX_ROOT "/var/lib", LX_ROOT "/var/log", LX_ROOT "/opt" };
    for (size_t i = 0; i < sizeof(dirs) / sizeof(dirs[0]); i++) if (!vfs_is_dir(dirs[i])) vfs_mkdir(dirs[i]);

    /* 1. an index of the archive, and the parts that are not packages */
    if (!g_lay_index) g_lay_index = (lay_entry_t *)kmalloc_large(sizeof(lay_entry_t) * LAY_MAX_DEBS);
    if (!g_lay_index) { lay_say("ERROR: not enough memory to read the built-in software"); goto fail; }
    static char order[32768];
    order[0] = 0;
    g_lay_ndebs = 0;
    int have_tor = 0;
    uint64_t pos = 0, size = 0;
    char name[128];
    for (int r; (r = lay_next(&src, &pos, name, sizeof(name), &size)) == 1; pos += (size + 511) & ~511ULL) {
        if (!strncmp(name, "debs/", 5)) {
            if (g_lay_ndebs < LAY_MAX_DEBS) {
                snprintf(g_lay_index[g_lay_ndebs].name, sizeof(g_lay_index[0].name), "%s", name + 5);
                g_lay_index[g_lay_ndebs].at = pos;
                g_lay_index[g_lay_ndebs].size = size;
                g_lay_ndebs++;
            }
        } else if (!strcmp(name, "install-order")) {
            size_t k = size < sizeof(order) - 1 ? (size_t)size : sizeof(order) - 1;
            if (lay_read(&src, pos, order, k) != 0) goto fail;
            order[k] = 0;
        } else if (!strcmp(name, "tor-browser.tar.xz")) {
            have_tor = 1;                                   /* taken out last, once tar and xz are installed */
        } else if (!strcmp(name, "manifest")) {
            size_t k = size < sizeof(g_lay_manifest) - 1 ? (size_t)size : sizeof(g_lay_manifest) - 1;
            if (lay_read(&src, pos, g_lay_manifest, k) == 0) g_lay_manifest[k] = 0;
        }
    }
    if (!g_lay_ndebs) { lay_say("ERROR: this system carries no built-in software"); goto fail; }

    /* 2. Everything out of the archive and onto the disk, including Tor
     *    Browser's own archive. Disk is plentiful; memory is what dpkg and
     *    the maintainer scripts need, so the archive is emptied first and
     *    its memory handed back before a single package is installed. */
    int debs_done = vfs_exists(LAY_STAGE);
    for (int i = 0; !debs_done && i < g_lay_ndebs; i++) {
        char dest[256], line[96];
        snprintf(dest, sizeof(dest), "%s/%s", LAY_ARCHIVE, g_lay_index[i].name);
        if (!vfs_exists(dest) || (uint64_t)vfs_size(dest) != g_lay_index[i].size) {
            if (lay_extract(&src, g_lay_index[i].at, g_lay_index[i].size, dest) != 0) {
                char why[160];
                snprintf(why, sizeof(why), "ERROR: unpacking %s (%d of %d) failed: %s",
                         g_lay_index[i].name, i + 1, g_lay_ndebs,
                         g_lay_why[0] ? g_lay_why : "reason unknown");
                lay_say(why);
                goto fail;
            }
        }
        snprintf(line, sizeof(line), "Unpacking the built-in software: %d of %d packages", i + 1, g_lay_ndebs);
        lay_progress(line);
    }
    if (have_tor && !vfs_exists(TB_START)) {
        uint64_t tpos = 0, tsize = 0;
        char tname[128];
        have_tor = 0;
        for (int r; (r = lay_next(&src, &tpos, tname, sizeof(tname), &tsize)) == 1; tpos += (tsize + 511) & ~511ULL)
            if (!strcmp(tname, "tor-browser.tar.xz")) {
                if (vfs_exists(LAY_TORBALL) && (uint64_t)vfs_size(LAY_TORBALL) == tsize) {
                    have_tor = 1;              /* taken out whole on an earlier boot */
                } else {
                    lay_progress("Unpacking the built-in Tor Browser");
                    g_lay_why[0] = 0;
                    have_tor = lay_extract(&src, tpos, tsize, LAY_TORBALL) == 0;
                    if (!have_tor) {
                        /* Silent until now: the browser simply never appeared. */
                        diskfs_stats_t st;
                        char why[200];
                        if (diskfs_get_stats(&st) == 0 && st.total_bytes)
                            snprintf(why, sizeof(why),
                                     "ERROR: Tor Browser (%u MB) could not be taken out: %s; disk holds %u of %u MB",
                                     (unsigned)(tsize >> 20), g_lay_why[0] ? g_lay_why : "reason unknown",
                                     (unsigned)(st.used_bytes >> 20), (unsigned)(st.total_bytes >> 20));
                        else
                            snprintf(why, sizeof(why), "ERROR: Tor Browser (%u MB) could not be taken out: %s",
                                     (unsigned)(tsize >> 20), g_lay_why[0] ? g_lay_why : "reason unknown");
                        lay_say(why);
                    }
                }
                break;
            }
        if (!have_tor && !g_lay_why[0])
            lay_say("ERROR: the Tor Browser archive was not found inside the built-in software");
    }
    {
        char line[160];
        snprintf(line, sizeof(line), "Tor Browser: archive %s, browser %s",
                 vfs_exists(LAY_TORBALL) ? "on disk" : "missing",
                 vfs_exists(TB_START) ? "installed" : "not installed");
        lay_say(line);
    }
    lay_release(&src);                                      /* the archive's memory goes back to the system */

    /* 3. Installed by the OS's own dpkg, a few at a time, each package file
     *    deleted once it is in. */
    if (debs_done) {
        lay_say("The built-in packages are already installed; carrying on from there");
    } else {
        enum { BATCH = 8 };
        char batch[BATCH][160];
        char *argv[BATCH + 3];
        int n = 0, done = 0;
        for (char *p = order; *p;) {
            char *eol = strchr(p, '\n');
            if (!eol) eol = p + strlen(p);
            if (eol > p) {
                snprintf(batch[n], sizeof(batch[0]), "%s/%.*s", LAY_ARCHIVE, (int)(eol - p), p);
                if (vfs_exists(batch[n])) n++;
            }
            p = *eol ? eol + 1 : eol;
            if (n == BATCH || (!*p && n)) {
                argv[0] = (char *)"dpkg";
                argv[1] = (char *)"-i";
                for (int i = 0; i < n; i++) argv[i + 2] = batch[i];
                argv[n + 2] = NULL;
                done += n;
                char line[96];
                snprintf(line, sizeof(line), "Installing the built-in software: %d of %d packages", done, g_lay_ndebs);
                lay_progress(line);
                if (lay_dpkg(argv, n + 2) != 0) { lay_say("ERROR: dpkg could not be started"); goto fail; }
                for (int i = 0; i < n; i++) vfs_delete(batch[i]);    /* installed: the file is not needed again */
                n = 0;
            }
        }
        lay_progress("Finishing the package setup");
        char *conf[] = { "dpkg", "--configure", "-a", NULL };
        lay_dpkg(conf, 3);
        vfs_write_file(LAY_STAGE, "debs\n", 5);
    }

    /* 4. Tor Browser, unpacked by Debian's own tar now that it is installed */
    if (have_tor && !vfs_exists(TB_START)) {
        char sh[256];
        lay_say("Unpacking Tor Browser with the layer's own tar");
        lay_progress("Installing Tor Browser into /opt/tor-browser");
        if (!linux_find_command("sh", sh, sizeof(sh))) {
            lay_say("ERROR: the Linux layer has no shell, so Tor Browser was not unpacked");
        } else {
            lay_progress("Unpacking Tor Browser into /opt/tor-browser");
            /* The release archive already holds one top-level tor-browser/
             * folder, so it goes straight into /opt: no staging copy to move
             * afterwards. The caller checks the result, so a half-finished
             * unpack is noticed and done again rather than trusted. */
            char *argv[] = { "sh", "-c",
                "exec >/var/log/kryzen-tor-unpack.log 2>&1; set -ex; "
                "mkdir -p /opt; rm -rf /opt/tor-browser; "
                "tar -xJf /var/cache/tor-browser/tor-browser-linux-x86_64.tar.xz -C /opt; "
                "rm -f /var/cache/tor-browser/tor-browser-linux-x86_64.tar.xz", NULL };
            /* Started the way dpkg starts its package scripts, which is the
             * one way of running a Linux program from the kernel that is
             * known to work: the shell the layer itself reports, the Linux
             * root as the working directory, and a plain environment. Given
             * anything else the shell died before it ran a single line, and
             * the browser quietly never appeared. */
            const char *const env[] = {
                "PATH=/usr/sbin:/usr/bin:/sbin:/bin",
                "HOME=/root", "SHELL=/bin/sh", "TERM=dumb", "LC_ALL=C",
            };
            uint32_t pid = linux_exec_env(sh, 3, argv, LX_ROOT, env,
                                          (int)(sizeof(env) / sizeof(env[0])));
            if (!pid) lay_say("ERROR: Tor Browser could not be unpacked: no shell would start");
            int code = 0;
            if (pid) {
                uint32_t me = kthread_current_pid();
                uint64_t deadline = g_kstate.uptime_ticks + 900 * 100;   /* 15 minutes */
                while (g_kstate.uptime_ticks < deadline) {
                    int r = proc_wait_child(me, (int32_t)pid, 1, NULL, &code);
                    if (r == 1) break;
                    if (r < 0) break;                      /* gone without a record */
                    kthread_sleep(10);
                }
            }
            if (vfs_exists(TB_START)) {
                lay_say("Tor Browser is in /opt/tor-browser");
            } else {
                static char out[512];
                char w[96];
                snprintf(w, sizeof(w), "ERROR: unpacking Tor Browser ended with code %d; it said:", code);
                lay_say(w);
                int n = vfs_read_file(LX_ROOT "/var/log/kryzen-tor-unpack.log", out, sizeof(out) - 1);
                if (n > 0) {
                    out[n] = 0;
                    for (char *p = out; *p;) {           /* one log line at a time */
                        char *eol = strchr(p, '\n');
                        if (eol) *eol = 0;
                        if (*p) lay_say(p);
                        p = eol ? eol + 1 : p + strlen(p);
                    }
                } else lay_say("(it printed nothing)");
            }
        }
    } else if (!have_tor) {
        lay_say("ERROR: no Tor Browser archive to unpack");
    }

    /*
     * Only now is this finished. The stamp used to be written whatever
     * happened above, so a run that never produced Tor Browser still told
     * every later boot that everything was in place. If the media carries
     * Tor Browser and it is not there, the package stage stands (those are
     * installed and are not done again) but the stamp is withheld, so the
     * next boot picks up at this step instead of declaring success.
     */
    if (have_tor && !vfs_exists(TB_START)) {
        lay_say("ERROR: the packages are installed but Tor Browser is not; it is tried again at the next start");
        goto fail;
    }
    vfs_write_file(LAY_STAMP, g_lay_manifest[0] ? g_lay_manifest : "installed\n",
                   strlen(g_lay_manifest[0] ? g_lay_manifest : "installed\n"));
    lay_say("DONE: the built-in Linux, Windows and Tor Browser layers are installed");
    g_lay_worker = 0;
    kthread_exit(0);

fail:
    g_lay_worker = 0;
    kthread_exit(1);
}

/* ---- what the rest of the system asks ------------------------------------------ */

int layers_present(void)
{
    lay_src_t s;
    return lay_source(&s);
}

int layers_installed(void) { return vfs_exists(LAY_STAMP); }

int layers_state(char *msg, size_t n)
{
    if (n) msg[0] = 0;
    if (g_lay_worker && proc_exists(g_lay_worker)) {
        if (vfs_read_file(LAY_PROGRESS, msg, n) <= 0) snprintf(msg, n, "Installing the built-in software");
        return LAYERS_INSTALLING;
    }
    if (layers_installed()) {
        if (vfs_read_file(LAY_STAMP, msg, n) <= 0) snprintf(msg, n, "installed");
        return LAYERS_READY;
    }
    if (!layers_present()) return LAYERS_NONE;
    static char last[200];
    if (vfs_read_file(LAY_LOG, last, sizeof(last)) > 0 && !strncmp(last, "ERROR", 5)) {
        snprintf(msg, n, "%s", last);
        return LAYERS_FAILED;
    }
    return LAYERS_WAITING;
}

/* Installs them in the background. Called at boot when this system carries
 * them and they are not in place yet; safe to call again. */
int layers_install(void)
{
    if (g_lay_worker && proc_exists(g_lay_worker)) return 0;
    if (!layers_present()) return -1;
    uint64_t irq;
    __asm__ volatile ("pushfq; pop %0; cli" : "=r"(irq) :: "memory");
    g_lay_worker = proc_spawn("layers-install", lay_worker, PRIO_USER, 0);
    if (irq & 0x200) __asm__ volatile ("sti");
    return g_lay_worker ? 0 : -1;
}

void layers_boot(void)
{
    if (layers_installed() || !layers_present()) return;
    terminal_printf("[LAYERS] This system carries its Linux, Windows and Tor Browser layers; installing them now\n");
    layers_install();
}
