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
 *   live media      read directly from /boot/kryzen-layers.tar on the ISO
 *                   (or from an older Multiboot2 module, when provided)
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
#define LAY_FAILURE LX_ROOT "/var/lib/kryzen-layers.failure"
/* The next line of install-order to handle, so a restart part way through
 * carries on instead of starting the 1,400 packages again. */
#define LAY_NEXT    LX_ROOT "/var/lib/kryzen-layers.next"
#define LAY_FAILED_LIST LX_ROOT "/var/log/kryzen-layers-failed"
#define LAY_TOR_LOG LX_ROOT "/tmp/kryzen-tor-unpack.log"
#define LAY_RETRY   LX_ROOT "/var/lib/kryzen-layers.retry"
#define LAY_ESP_FILE "/EFI/Kryzen/layers.tar"
#define TB_START    LX_ROOT "/opt/tor-browser/Browser/start-tor-browser"
#define LX_CWD      "/kryzen/data"   /* a working directory the kernel resolves */

/* Where this system's copy of the archive is: in memory (a boot module) or
 * in a file on a mounted FAT volume (the EFI System Partition). */
typedef struct {
    const uint8_t *mem;
    uint64_t       size;
    char           path[128];
    boot_iso_file_t iso;
} lay_src_t;

static uint32_t g_lay_worker;
static char     g_lay_manifest[256];
static char     g_lay_error[240];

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
    vfs_write_file(LAY_PROGRESS, line, strlen(line));
    if (!g_lay_error[0] && !strncmp(line, "ERROR:", 6))
        snprintf(g_lay_error, sizeof(g_lay_error), "%s", line);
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
    /* The installation disc (or USB stick) it was started from. Looked up
     * once per change of the attached drives: the Tor Browser window asks
     * every frame, and each lookup reads every drive. */
    static uint32_t iso_gen;
    static int iso_found;
    static boot_iso_file_t iso_file;
    if (iso_gen != g_storage_generation) {
        iso_gen = g_storage_generation;
        iso_found = boot_iso_open("/boot/kryzen-layers.tar", &iso_file) == 0 && iso_file.size > 1024;
    }
    if (iso_found) {
        s->iso = iso_file;
        s->size = iso_file.size;
        return 1;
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
    if (s->iso.size) return boot_iso_read(&s->iso, off, buf, n) == (int)n ? 0 : -1;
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
    int code = 0;
    int waited = proc_wait_child(kthread_current_pid(), (int32_t)pid, 0, NULL, &code);
    return waited == 1 ? code : -1;
}

/* The package name of a Debian file name: name_version_arch.deb */
static void lay_pkg_name(const char *file, char *out, size_t n)
{
    size_t k = 0;
    while (file[k] && file[k] != '_' && k + 1 < n) { out[k] = file[k]; k++; }
    out[k] = 0;
}

static int lay_find_deb(const char *file)
{
    for (int i = 0; i < g_lay_ndebs; i++)
        if (!strcmp(g_lay_index[i].name, file)) return i;
    return -1;
}

static void lay_note_failed(const char *pkg, const char *why)
{
    char line[200];
    snprintf(line, sizeof(line), "%s: %s\n", pkg, why);
    vfs_append(LAY_FAILED_LIST, line, strlen(line));
}

/* Tor Browser out of its release archive into /opt/tor-browser. The
 * kernel's own xz and tar code does it, so the browser does not wait for
 * (or depend on) Debian's sh, tar and xz being installed and working;
 * Debian's tar is the fallback when memory is short. */
static int lay_unpack_tor(void)
{
    if (vfs_exists(TB_START)) return 1;
    if (!vfs_exists(LAY_TORBALL)) { lay_say("ERROR: no Tor Browser archive to unpack"); return 0; }
    lay_say("Unpacking Tor Browser into /opt/tor-browser");
    lay_progress("Unpacking Tor Browser into /opt/tor-browser");
    if (vfs_is_dir(LX_ROOT "/opt/tor-browser")) vfs_delete(LX_ROOT "/opt/tor-browser");
    char err[200];
    if (dpkg_untar_xz(LAY_TORBALL, "/opt", err, sizeof(err)) == 0 && vfs_exists(TB_START)) {
        vfs_delete(LAY_TORBALL);
        lay_say("Tor Browser is in /opt/tor-browser");
        return 1;
    }
    {
        char w[260];
        snprintf(w, sizeof(w), "Tor Browser: the kernel unpacker stopped (%s); trying Debian's tar", err[0] ? err : "no start script");
        lay_say(w);
    }
    char sh[256], tool[256];
    if (!linux_find_command("sh", sh, sizeof(sh)) || !linux_find_command("tar", tool, sizeof(tool)) ||
        !linux_find_command("xz", tool, sizeof(tool))) {
        lay_say("ERROR: Tor Browser was not unpacked: Debian's sh, tar or xz is not installed yet");
        return 0;
    }
    char *argv[] = { "sh", "-c",
        "exec >/tmp/kryzen-tor-unpack.log 2>&1; set -ex; "
        "mkdir -p /opt; rm -rf /opt/tor-browser; "
        "tar -xJf /var/cache/tor-browser/tor-browser-linux-x86_64.tar.xz -C /opt --no-same-owner; "
        "rm -f /var/cache/tor-browser/tor-browser-linux-x86_64.tar.xz", NULL };
    const char *const env[] = {
        "PATH=/usr/sbin:/usr/bin:/sbin:/bin",
        "HOME=/root", "SHELL=/bin/sh", "TERM=dumb", "LC_ALL=C",
    };
    if (!vfs_is_dir(LX_ROOT "/tmp")) vfs_mkdir(LX_ROOT "/tmp");
    vfs_write_file(LAY_TOR_LOG, "", 0);
    uint32_t pid = linux_exec_env(sh, 3, argv, LX_ROOT, env, (int)(sizeof(env) / sizeof(env[0])));
    int code = -1;
    if (pid) {
        uint32_t me = kthread_current_pid();
        uint64_t deadline = g_kstate.uptime_ticks + 900 * 100;   /* 15 minutes */
        int finished = 0;
        while (g_kstate.uptime_ticks < deadline) {
            int r = proc_wait_child(me, (int32_t)pid, 1, NULL, &code);
            if (r == 1) { finished = 1; break; }
            if (r < 0) { code = -1; break; }
            kthread_sleep(10);
        }
        if (!finished && g_kstate.uptime_ticks >= deadline) { proc_kill(pid); code = 124; }
    }
    if (code == 0 && vfs_exists(TB_START)) {
        lay_say("Tor Browser is in /opt/tor-browser");
        return 1;
    }
    char w[96];
    snprintf(w, sizeof(w), "ERROR: unpacking Tor Browser with Debian's tar ended with code %d; it said:", code);
    lay_say(w);
    static char out[512];
    int n = vfs_read_file(LAY_TOR_LOG, out, sizeof(out) - 1);
    if (n > 0) {
        out[n] = 0;
        for (char *p = out; *p;) {
            char *eol = strchr(p, '\n');
            if (eol) *eol = 0;
            if (*p) lay_say(p);
            p = eol ? eol + 1 : p + strlen(p);
        }
    } else lay_say("(nothing: the shell could not open its log, or did not start)");
    return 0;
}

static void lay_worker(void)
{
    lay_src_t src;
    vfs_delete(LAY_LOG);
    vfs_delete(LAY_PROGRESS);
    vfs_delete(LAY_FAILURE);
    g_lay_error[0] = 0;
    lay_say("Installing the layers that came with this system (no download needed)");
    static const char *const dirs[] = { LX_ROOT "/var", LX_ROOT "/var/cache", LX_ROOT "/var/cache/apt",
                                        LAY_ARCHIVE, LAY_TORDIR, LX_ROOT "/var/lib", LX_ROOT "/var/log", LX_ROOT "/opt",
                                        LX_ROOT "/etc", LX_ROOT "/etc/dpkg", LX_ROOT "/etc/dpkg/dpkg.cfg.d" };
    for (size_t i = 0; i < sizeof(dirs) / sizeof(dirs[0]); i++) if (!vfs_is_dir(dirs[i])) vfs_mkdir(dirs[i]);
    if (!lay_source(&src)) { lay_say("ERROR: the built-in software archive is missing"); goto fail; }
    {
        char line[160];
        snprintf(line, sizeof(line), "Reading %u MB of built-in software from %s", (unsigned)(src.size >> 20),
                 src.mem ? "memory" : src.iso.size ? "the installation disc" : src.path);
        lay_say(line);
    }

    /* Manuals, info pages, translations and documentation are left out of
     * the built-in set (an owner can switch this off in Settings > Update).
     * Together they are over 30,000 files and hundreds of MB. */
    if (!vfs_exists(LX_ROOT "/etc/dpkg/dpkg.cfg.d/excludes")) dpkg_set_slim(1);

    /* 1. an index of the archive, and the parts that are not packages */
    if (!g_lay_index) g_lay_index = (lay_entry_t *)kmalloc_large(sizeof(lay_entry_t) * LAY_MAX_DEBS);
    if (!g_lay_index) { lay_say("ERROR: not enough memory to read the built-in software"); goto fail; }
    static char order[65536];
    order[0] = 0;
    g_lay_ndebs = 0;
    int have_tor = 0;
    uint64_t pos = 0, size = 0, tor_at = 0, tor_size = 0;
    char name[128];
    int r;
    for (; (r = lay_next(&src, &pos, name, sizeof(name), &size)) == 1; pos += (size + 511) & ~511ULL) {
        if (!strncmp(name, "debs/", 5)) {
            if (g_lay_ndebs < LAY_MAX_DEBS) {
                snprintf(g_lay_index[g_lay_ndebs].name, sizeof(g_lay_index[0].name), "%s", name + 5);
                g_lay_index[g_lay_ndebs].at = pos;
                g_lay_index[g_lay_ndebs].size = size;
                g_lay_ndebs++;
            }
        } else if (!strcmp(name, "install-order")) {
            if (size >= sizeof(order)) { lay_say("ERROR: the install-order list is larger than 64 KB"); goto fail; }
            if (lay_read(&src, pos, order, (size_t)size) != 0) { lay_say("ERROR: could not read the install-order list"); goto fail; }
            order[size] = 0;
        } else if (!strcmp(name, "tor-browser.tar.xz")) {
            have_tor = 1;
            tor_at = pos;
            tor_size = size;
        } else if (!strcmp(name, "manifest")) {
            size_t k = size < sizeof(g_lay_manifest) - 1 ? (size_t)size : sizeof(g_lay_manifest) - 1;
            if (lay_read(&src, pos, g_lay_manifest, k) == 0) g_lay_manifest[k] = 0;
        }
    }
    if (r < 0) { lay_say("ERROR: the built-in software archive is damaged (a header could not be read)"); goto fail; }
    if (!g_lay_ndebs) { lay_say("ERROR: this system carries no built-in software"); goto fail; }
    if (!order[0]) { lay_say("ERROR: the built-in software has no install-order list"); goto fail; }

    /* 2. Tor Browser first: one archive, a minute's work, and the browser
     *    is in place even while the packages below take their time. */
    int tor_ok = vfs_exists(TB_START);
    if (have_tor && !tor_ok) {
        if (!(vfs_exists(LAY_TORBALL) && (uint64_t)vfs_size(LAY_TORBALL) == tor_size)) {
            lay_progress("Taking Tor Browser out of the built-in software");
            g_lay_why[0] = 0;
            if (lay_extract(&src, tor_at, tor_size, LAY_TORBALL) != 0) {
                diskfs_stats_t st;
                char why[220];
                if (diskfs_get_stats(&st) == 0 && st.total_bytes)
                    snprintf(why, sizeof(why), "ERROR: Tor Browser (%u MB) could not be taken out: %s; disk holds %u of %u MB",
                             (unsigned)(tor_size >> 20), g_lay_why[0] ? g_lay_why : "reason unknown",
                             (unsigned)(st.used_bytes >> 20), (unsigned)(st.total_bytes >> 20));
                else
                    snprintf(why, sizeof(why), "ERROR: Tor Browser (%u MB) could not be taken out: %s",
                             (unsigned)(tor_size >> 20), g_lay_why[0] ? g_lay_why : "reason unknown");
                lay_say(why);
            }
        }
        if (vfs_exists(LAY_TORBALL)) tor_ok = lay_unpack_tor();
    }

    /* 3. The packages, the way Debian's own apt does it: first every
     *    package is unpacked (dpkg --unpack), then the setup scripts run
     *    (step 4), dependencies first. Run package by package, a script
     *    found the tools it calls (awk, perl, update-alternatives,
     *    deb-systemd-helper ...) missing whenever their package came later
     *    in the list. Each batch is taken out of the archive, unpacked and
     *    its files deleted again, so the disk never holds the whole archive
     *    twice; LAY_NEXT remembers the position across a restart. A package
     *    that fails is noted and the rest carry on. */
    int start_at = 0;
    {
        char nb[16];
        int k = vfs_read_file(LAY_NEXT, nb, sizeof(nb) - 1);
        if (k > 0) { nb[k] = 0; for (char *q = nb; *q >= '0' && *q <= '9'; q++) start_at = start_at * 10 + (*q - '0'); }
    }
    if (vfs_exists(LAY_STAGE)) start_at = 1 << 30;      /* every package was handled on an earlier start */
    if (start_at == 0) { vfs_delete(LAY_FAILED_LIST); vfs_delete(LAY_RETRY); }
    else if (start_at < (1 << 30)) {
        char line[96];
        snprintf(line, sizeof(line), "Carrying on from package %d of the install order", start_at + 1);
        lay_say(line);
    }

    int failed = 0;
    {
        enum { BATCH = 16 };
        char batch[BATCH][160], pkgs[BATCH][96];
        char *argv[BATCH + 3];
        int n = 0, line_no = 0, total = 0;
        for (char *p = order; *p; p++) if (*p == '\n') total++;
        if (order[0] && order[strlen(order) - 1] != '\n') total++;
        char *p = order;
        while (*p || n) {
            if (*p) {
                char *eol = strchr(p, '\n');
                if (!eol) eol = p + strlen(p);
                char file[128];
                snprintf(file, sizeof(file), "%.*s", (int)(eol - p), p);
                p = *eol ? eol + 1 : eol;
                int this_line = line_no++;
                if (this_line < start_at || !file[0]) continue;
                int at = lay_find_deb(file);
                if (at < 0) { lay_note_failed(file, "listed in install-order but not in the archive"); failed++; continue; }
                snprintf(batch[n], sizeof(batch[0]), "%s/%s", LAY_ARCHIVE, file);
                lay_pkg_name(file, pkgs[n], sizeof(pkgs[0]));
                if (!vfs_exists(batch[n]) || (uint64_t)vfs_size(batch[n]) != g_lay_index[at].size) {
                    g_lay_why[0] = 0;
                    if (lay_extract(&src, g_lay_index[at].at, g_lay_index[at].size, batch[n]) != 0) {
                        char why[200];
                        snprintf(why, sizeof(why), "ERROR: taking %s out of the archive failed: %s", file,
                                 g_lay_why[0] ? g_lay_why : "reason unknown");
                        lay_say(why);
                        goto fail;                      /* the disk or the archive is in trouble: stop, retry later */
                    }
                }
                n++;
                if (n < BATCH && *p) continue;
            }
            if (!n) break;

            argv[0] = (char *)"dpkg";
            argv[1] = (char *)"--unpack";
            for (int i = 0; i < n; i++) argv[i + 2] = batch[i];
            argv[n + 2] = NULL;
            char line[120];
            snprintf(line, sizeof(line), "Unpacking the built-in software: %d of %d packages (%s)", line_no, total, pkgs[n - 1]);
            lay_progress(line);
            int rc = lay_dpkg(argv, n + 2);
            if (rc != 0) {
                /* Which ones? A package that did not unpack gets one more
                 * try on its own. */
                for (int i = 0; i < n; i++) {
                    int st = dpkg_package_state(pkgs[i]);
                    if (st == 0) {
                        char *one[] = { (char *)"dpkg", (char *)"--unpack", batch[i], NULL };
                        lay_dpkg(one, 3);
                        st = dpkg_package_state(pkgs[i]);
                    }
                    if (st == 0) {
                        /* Kept for a retry after the setup scripts have run:
                         * a pre-install script that needs debconf (perl)
                         * fails while perl is still only unpacked. */
                        char line2[200];
                        int k2 = snprintf(line2, sizeof(line2), "%s\n", batch[i] + strlen(LAY_ARCHIVE) + 1);
                        vfs_append(LAY_RETRY, line2, (size_t)k2);
                    }
                }
            }
            for (int i = 0; i < n; i++) vfs_delete(batch[i]);   /* the archive still has it for a later retry */
            n = 0;
            char nb[16];
            int k = snprintf(nb, sizeof(nb), "%d\n", line_no);
            vfs_write_file(LAY_NEXT, nb, (size_t)k);
        }
    }
    vfs_write_file(LAY_STAGE, "debs\n", 5);

    /* 4. Every setup script, dependencies first (kernel/dpkg.c orders
     *    them). A script that still fails gets a second run once all the
     *    others are done, as a later package's script often fixes it. */
    lay_say("Running the setup scripts of the built-in packages");
    lay_progress("Setting up the built-in software (running the packages' setup scripts)");
    dpkg_progress_file(LAY_PROGRESS);           /* "N of M packages" on the progress screen */
    int configure_rc = lay_dpkg((char *[]){ (char *)"dpkg", (char *)"--configure", (char *)"-a", NULL }, 3);
    if (configure_rc != 0) {
        lay_say("Some setup scripts failed; running the failed ones once more");
        lay_progress("Setting up the built-in software: second pass");
        configure_rc = lay_dpkg((char *[]){ (char *)"dpkg", (char *)"--configure", (char *)"-a", NULL }, 3);
    }
    dpkg_progress_file(NULL);
    /* 4b. Packages that would not unpack the first time, once more with
     *     every other package set up. */
    {
        static char retry[16384], remaining[16384];
        size_t remaining_len = 0;
        int k = vfs_read_file(LAY_RETRY, retry, sizeof(retry) - 1);
        if (k > 0) {
            retry[k] = 0;
            lay_say("Installing the packages that could not be unpacked before the others were set up");
            for (char *p = retry; *p;) {
                char *eol = strchr(p, '\n');
                if (eol) *eol = 0;
                int at = *p ? lay_find_deb(p) : -1;
                if (at >= 0) {
                    char dest[200], pkg[96];
                    snprintf(dest, sizeof(dest), "%s/%s", LAY_ARCHIVE, p);
                    lay_pkg_name(p, pkg, sizeof(pkg));
                    if (lay_extract(&src, g_lay_index[at].at, g_lay_index[at].size, dest) == 0) {
                        char *one[] = { (char *)"dpkg", (char *)"-i", dest, NULL };
                        lay_dpkg(one, 3);
                        vfs_delete(dest);
                    }
                    int state = dpkg_package_state(pkg);
                    if (state == 0) {
                        lay_note_failed(pkg, "could not be installed (see the Terminal output of dpkg)");
                        failed++;
                        size_t left = sizeof(remaining) - remaining_len;
                        if (left > strlen(p) + 1) {
                            int wrote = snprintf(remaining + remaining_len, left, "%s\n", p);
                            if (wrote > 0) remaining_len += (size_t)wrote;
                        }
                    } else if (state == 1) configure_rc = 1;
                } else if (*p) {
                    lay_note_failed(p, "the package is no longer present in the built-in archive");
                    failed++;
                    size_t left = sizeof(remaining) - remaining_len;
                    if (left > strlen(p) + 1) {
                        int wrote = snprintf(remaining + remaining_len, left, "%s\n", p);
                        if (wrote > 0) remaining_len += (size_t)wrote;
                    }
                }
                p = eol ? eol + 1 : p + strlen(p);
            }
            if (remaining_len) vfs_write_file(LAY_RETRY, remaining, remaining_len);
            else vfs_delete(LAY_RETRY);
            if (configure_rc != 0)
                configure_rc = lay_dpkg((char *[]){ (char *)"dpkg", (char *)"--configure", (char *)"-a", NULL }, 3);
        }
    }
    if (configure_rc != 0) {
        char note[140];
        snprintf(note, sizeof(note), "Some package setup scripts still failed (dpkg --configure -a: %d); the programs are installed, "
                 "run 'dpkg --configure -a' in the Terminal to see which", configure_rc);
        lay_say(note);
    }

    /* 5. Tor Browser again, if it failed before the packages were in:
     *    Debian's tar is available now as the fallback. */
    if (have_tor && !tor_ok) tor_ok = lay_unpack_tor();

    lay_release(&src);
    if (failed) {
        char note[160];
        snprintf(note, sizeof(note), "ERROR: %d package(s) could not be installed; retrying from the built-in archive", failed);
        lay_say(note);
        goto fail;
    }
    if (configure_rc != 0) {
        lay_say("ERROR: some package setup scripts still fail; the next start will retry dpkg --configure -a");
        goto fail;
    }
    if (have_tor && !tor_ok) {
        lay_say("ERROR: the packages are installed but Tor Browser is not; it is tried again at the next start");
        goto fail;
    }
    {
        static char stamp[512];
        int k = snprintf(stamp, sizeof(stamp), "%s%sfailed-packages %d\nsetup-scripts %s\n",
                         g_lay_manifest[0] ? g_lay_manifest : "installed\n",
                         g_lay_manifest[0] && g_lay_manifest[strlen(g_lay_manifest) - 1] != '\n' ? "\n" : "",
                         failed, configure_rc == 0 ? "ok" : "some-failed");
        vfs_write_file(LAY_STAMP, stamp, (size_t)k);
    }
    vfs_delete(LAY_NEXT);
    lay_say("DONE: the built-in Linux, Windows and Tor Browser layers are installed");
    g_lay_worker = 0;
    kthread_exit(0);

fail:
    lay_release(&src);
    {
        if (!g_lay_error[0]) {
            snprintf(g_lay_error, sizeof(g_lay_error), "ERROR: the built-in software setup stopped; see the layer log for details");
            lay_say(g_lay_error);
        }
        vfs_write_file(LAY_FAILURE, g_lay_error, strlen(g_lay_error));
    }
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
    if (vfs_read_file(LAY_FAILURE, msg, n) > 0) return LAYERS_FAILED;
    if (!layers_present()) return LAYERS_NONE;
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
