/*
 * =============================================================================
 * JARVIS AI OS — dpkg and apt for the Linux layer (kernel/dpkg.c)
 * Language: C17
 *
 * Installs real Debian packages (.deb) into the Linux root /kryzen/linux,
 * where the Linux compatibility layer (kernel/linux.c) runs them.
 *
 *   dpkg -i file.deb     unpack and register a package
 *   dpkg -r|-P name      remove it (files, links, registration)
 *   dpkg -l / -L / -s    list packages, a package's files, its status
 *   dpkg -c / -I f.deb   contents / control information of a .deb
 *   apt update           download the package index (Packages.xz) named in
 *                        /etc/apt/sources.list (Debian 12 by default)
 *   apt install names    resolve dependencies, download over HTTPS, check
 *                        size and SHA-256, unpack in dependency order
 *   apt remove|purge     remove packages and the ones that depend on them
 *   apt search|show|list|upgrade|policy
 *
 * The package database has the Debian layout (/var/lib/dpkg/status,
 * /var/lib/dpkg/info/<name>.list ...). Files listed in
 * /etc/dpkg/dpkg.cfg.d/excludes (manuals, translations, docs) are skipped,
 * as on Debian's minimal images.
 *
 * Maintainer scripts run as on Debian: preinst before unpacking, postinst
 * (configure) once every package of the transaction is unpacked, prerm and
 * postrm around removal, each as a Linux process with dpkg's environment
 * (DPKG_MAINTSCRIPT_*). A package whose postinst fails stays
 * "half-configured" and `dpkg --configure -a` retries it. apt installs
 * Debian's Essential tools (sh, coreutils, sed, the real dpkg helpers ...)
 * the first time a transaction needs them, since every script assumes them.
 * Release files are fetched over HTTPS
 * from the configured mirror and each .deb is checked against the SHA-256
 * in the index, but the index's GPG signature is not verified.
 * =============================================================================
 */

#include "kernel.h"
#include "crypto.h"
#include "xz.h"
#include <string.h>
#include <stdio.h>
#include <stdarg.h>

#define LXR          "/kryzen/linux"
#define DPKG_DIR     LXR "/var/lib/dpkg"
#define STATUS_FILE  DPKG_DIR "/status"
#define APT_LISTS    LXR "/var/lib/apt/lists"
#define SOURCES      LXR "/etc/apt/sources.list"
#define EXCLUDES     LXR "/etc/dpkg/dpkg.cfg.d/excludes"

/* ---- helpers ------------------------------------------------------------------------ */
static void *big_alloc(size_t n) { return n >= LARGE_ALLOC_THRESHOLD ? kmalloc_large(n) : kmalloc(n ? n : 1); }
static void big_free(void *p, size_t n) { if (!p) return; if (n >= LARGE_ALLOC_THRESHOLD) kfree_large(p, n); else kfree(p); }

static void say(const char *fmt, ...)
{
    char b[1024];
    va_list ap;
    va_start(ap, fmt);
    vsnprintf(b, sizeof(b), fmt, ap);
    va_end(ap);
    user_console_write(b, strlen(b));
}

static int lower(int c) { return c >= 'A' && c <= 'Z' ? c + 32 : c; }
static int is_digit(int c) { return c >= '0' && c <= '9'; }
static int is_alpha(int c) { return (c >= 'a' && c <= 'z') || (c >= 'A' && c <= 'Z'); }

static int ci_contains(const char *hay, size_t hl, const char *needle)
{
    size_t nl = strlen(needle);
    if (!nl) return 1;
    for (size_t i = 0; i + nl <= hl; i++) {
        size_t k = 0;
        while (k < nl && lower(hay[i + k]) == lower(needle[k])) k++;
        if (k == nl) return 1;
    }
    return 0;
}

/* Reads a whole JARVIS file into a fresh buffer (NUL-terminated). */
static char *read_all(const char *path, size_t *len)
{
    long size = vfs_size(path);
    if (size < 0 || vfs_is_dir(path)) return NULL;
    char *b = (char *)big_alloc((size_t)size + 1);
    if (!b) return NULL;
    int n = vfs_read_file(path, b, (size_t)size + 1);
    if (n < 0) { big_free(b, (size_t)size + 1); return NULL; }
    b[n] = 0;
    if (len) *len = (size_t)size;
    return b;
}

static uint64_t dec(const char *s)
{
    uint64_t v = 0;
    while (*s == ' ') s++;
    for (; is_digit(*s); s++) v = v * 10 + (uint64_t)(*s - '0');
    return v;
}

static void human(uint64_t bytes, char *out, size_t n)
{
    if (bytes >= 10ull << 20) snprintf(out, n, "%u MB", (unsigned)(bytes >> 20));
    else if (bytes >= 1024) snprintf(out, n, "%u kB", (unsigned)((bytes + 512) / 1024));
    else snprintf(out, n, "%u B", (unsigned)bytes);
}

/* JARVIS path of a Linux path (merged /usr and links in the folders). */
static void jpath(const char *linux_path, char *out, size_t n, int follow_last)
{
    char c[256];
    linux_canon(linux_path, c, follow_last);
    snprintf(out, n, "%s%s", LXR, strcmp(c, "/") ? c : "");
}

static void mkdirs(const char *jp)
{
    char p[256];
    snprintf(p, sizeof(p), "%s", jp);
    for (char *s = p + 1; *s; s++) {
        if (*s != '/') continue;
        *s = 0;
        if (!vfs_is_dir(p) && !vfs_exists(p)) vfs_mkdir(p);
        *s = '/';
    }
    if (!vfs_is_dir(p) && !vfs_exists(p)) vfs_mkdir(p);
}

/* ---- Debian control fields ---------------------------------------------------------- */
/* Value of `key` in a stanza (first line plus continuation lines joined). */
static int field(const char *st, size_t len, const char *key, char *out, size_t n)
{
    size_t kl = strlen(key);
    out[0] = 0;
    const char *end = st + len;
    for (const char *p = st; p < end;) {
        const char *eol = memchr(p, '\n', (size_t)(end - p));
        if (!eol) eol = end;
        if ((size_t)(eol - p) > kl && p[kl] == ':') {
            size_t k = 0;
            while (k < kl && lower(p[k]) == lower(key[k])) k++;
            if (k == kl) {
                const char *v = p + kl + 1;
                while (v < eol && (*v == ' ' || *v == '\t')) v++;
                size_t o = 0;
                for (; v < eol && o + 1 < n; v++) out[o++] = *v;
                /* continuation lines (not for Description) */
                if (strcmp(key, "Description"))
                    while (eol < end && eol + 1 < end && (eol[1] == ' ' || eol[1] == '\t')) {
                        const char *q = eol + 1;
                        eol = memchr(q, '\n', (size_t)(end - q));
                        if (!eol) eol = end;
                        while (q < eol && (*q == ' ' || *q == '\t')) q++;
                        if (o + 2 < n) out[o++] = ' ';
                        for (; q < eol && o + 1 < n; q++) out[o++] = *q;
                    }
                out[o] = 0;
                return 1;
            }
        }
        p = eol < end ? eol + 1 : end;
    }
    return 0;
}

/* ---- versions (Debian policy 5.6.12) --------------------------------------------------- */
static int vorder(int c)
{
    if (is_digit(c)) return 0;
    if (is_alpha(c)) return c;
    if (c == '~') return -1;
    if (c) return c + 256;
    return 0;
}

static int verrevcmp(const char *a, const char *ae, const char *b, const char *be)
{
    while (a < ae || b < be) {
        int first_diff = 0;
        while ((a < ae && !is_digit(*a)) || (b < be && !is_digit(*b))) {
            int ac = a < ae ? vorder(*a) : 0, bc = b < be ? vorder(*b) : 0;
            if (ac != bc) return ac - bc;
            a++; b++;
        }
        while (a < ae && *a == '0') a++;
        while (b < be && *b == '0') b++;
        while (a < ae && b < be && is_digit(*a) && is_digit(*b)) {
            if (!first_diff) first_diff = *a - *b;
            a++; b++;
        }
        if (a < ae && is_digit(*a)) return 1;
        if (b < be && is_digit(*b)) return -1;
        if (first_diff) return first_diff;
    }
    return 0;
}

int dpkg_vercmp(const char *a, const char *b)
{
    long ea = 0, eb = 0;
    const char *ca = strchr(a, ':'), *cb = strchr(b, ':');
    if (ca) { for (const char *p = a; p < ca; p++) ea = ea * 10 + (*p - '0'); a = ca + 1; }
    if (cb) { for (const char *p = b; p < cb; p++) eb = eb * 10 + (*p - '0'); b = cb + 1; }
    if (ea != eb) return ea < eb ? -1 : 1;
    const char *ra = strrchr(a, '-'), *rb = strrchr(b, '-');
    const char *ua_end = ra ? ra : a + strlen(a), *ub_end = rb ? rb : b + strlen(b);
    int r = verrevcmp(a, ua_end, b, ub_end);
    if (r) return r;
    const char *rae = a + strlen(a), *rbe = b + strlen(b);
    return verrevcmp(ra ? ra + 1 : rae, rae, rb ? rb + 1 : rbe, rbe);
}

static int ver_ok(const char *have, const char *op, const char *want)
{
    if (!op[0]) return 1;
    int c = dpkg_vercmp(have, want);
    if (!strcmp(op, ">=")) return c >= 0;
    if (!strcmp(op, "<=")) return c <= 0;
    if (!strcmp(op, ">>") || !strcmp(op, ">")) return c > 0;
    if (!strcmp(op, "<<") || !strcmp(op, "<")) return c < 0;
    if (!strcmp(op, "=")) return c == 0;
    return 1;
}

/* One alternative of a dependency: "name:any (>= 1.2)". alt: another
 * alternative of the same group follows ("a | b"). */
typedef struct { char name[96], op[4], ver[64]; int alt; } dep_t;

static const char *parse_dep(const char *p, const char *end, dep_t *d)
{
    memset(d, 0, sizeof(*d));
    while (p < end && *p == ' ') p++;
    size_t o = 0;
    while (p < end && *p != ' ' && *p != '(' && *p != ',' && *p != '|' && *p != ':' && *p != '[' && *p != '<' && o + 1 < sizeof(d->name)) d->name[o++] = *p++;
    d->name[o] = 0;
    while (p < end && *p != ',' && *p != '|') {
        if (*p == '(') {
            p++;
            while (p < end && *p == ' ') p++;
            o = 0;
            while (p < end && (*p == '<' || *p == '>' || *p == '=') && o < 2) d->op[o++] = *p++;
            d->op[o] = 0;
            while (p < end && *p == ' ') p++;
            o = 0;
            while (p < end && *p != ')' && *p != ' ' && o + 1 < sizeof(d->ver)) d->ver[o++] = *p++;
            d->ver[o] = 0;
            while (p < end && *p != ')') p++;
        }
        if (p < end) p++;
    }
    if (p < end) { d->alt = *p == '|'; p++; }              /* past the separator */
    return p;
}

/* ---- installed packages (/var/lib/dpkg/status) ------------------------------------------- */
#define MAX_INST 4096
typedef struct { char name[96], ver[64], status[40]; char *stanza; size_t len; } inst_t;
static inst_t g_inst[MAX_INST];
static int g_ninst;
static char *g_status;
static size_t g_status_len;

static void status_load(void)
{
    if (g_status) big_free(g_status, g_status_len + 1);
    g_status = read_all(STATUS_FILE, &g_status_len);
    if (!g_status) { g_status = (char *)big_alloc(1); g_status[0] = 0; g_status_len = 0; }
    g_ninst = 0;
    char *p = g_status, *end = g_status + g_status_len;
    while (p < end && g_ninst < MAX_INST) {
        while (p < end && *p == '\n') p++;
        if (p >= end) break;
        char *s = p;
        while (p < end && !(p[0] == '\n' && (p + 1 >= end || p[1] == '\n'))) p++;
        if (p < end) p++;
        inst_t *e = &g_inst[g_ninst];
        char status[64];
        field(s, (size_t)(p - s), "Status", status, sizeof(status));
        if (!field(s, (size_t)(p - s), "Package", e->name, sizeof(e->name)) || strstr(status, "not-installed") ||
            !(strstr(status, "installed") || strstr(status, "unpacked") || strstr(status, "half-configured"))) continue;
        snprintf(e->status, sizeof(e->status), "%s", status);
        field(s, (size_t)(p - s), "Version", e->ver, sizeof(e->ver));
        e->stanza = s;
        e->len = (size_t)(p - s);
        g_ninst++;
    }
}

static inst_t *inst_find(const char *name)
{
    for (int i = 0; i < g_ninst; i++) if (!strcmp(g_inst[i].name, name)) return &g_inst[i];
    return NULL;
}

/* Some installed package provides `name` (virtual package)? */
static int inst_provides(const char *name)
{
    static char prov[32768];
    for (int i = 0; i < g_ninst; i++) {
        if (!field(g_inst[i].stanza, g_inst[i].len, "Provides", prov, sizeof(prov))) continue;
        const char *p = prov, *end = prov + strlen(prov);
        while (p < end) {
            dep_t d;
            p = parse_dep(p, end, &d);
            if (!strcmp(d.name, name)) return 1;
        }
    }
    return 0;
}

/* Rewrites the status file: drops `name`, then appends `add` (if any). */
static int status_write(const char *name, const char *add, size_t add_len)
{
    size_t cap = g_status_len + add_len + 4;
    char *o = (char *)big_alloc(cap);
    if (!o) return -1;
    size_t n = 0;
    for (int i = 0; i < g_ninst; i++) {
        if (!strcmp(g_inst[i].name, name)) continue;
        memcpy(o + n, g_inst[i].stanza, g_inst[i].len);
        n += g_inst[i].len;
        if (n && o[n - 1] != '\n') o[n++] = '\n';
        o[n++] = '\n';
    }
    if (add_len) {
        memcpy(o + n, add, add_len);
        n += add_len;
        if (o[n - 1] != '\n') o[n++] = '\n';
        o[n++] = '\n';
    }
    int rc = vfs_write_file(STATUS_FILE, o, n);
    big_free(o, cap);
    status_load();
    return rc;
}

/* ---- path exclusions (dpkg path-exclude / path-include) -------------------------------- */
static int glob(const char *pat, const char *s)
{
    while (*pat) {
        if (*pat == '*') {
            pat++;
            if (!*pat) return 1;
            for (; *s; s++) if (glob(pat, s)) return 1;
            return glob(pat, s);
        }
        if (*pat == '?' ? !*s : *pat != *s) return 0;
        pat++; s++;
    }
    return !*s;
}

static char *g_excl;
static size_t g_excl_len;

static int script_mentions(const char *path);

static int excluded(const char *path)
{
    if (!g_excl) return 0;
    int ex = 0;
    for (char *p = g_excl; *p;) {
        char *eol = strchr(p, '\n');
        size_t l = eol ? (size_t)(eol - p) : strlen(p);
        char line[256];
        if (l < sizeof(line)) {
            memcpy(line, p, l);
            line[l] = 0;
            if (!strncmp(line, "path-exclude=", 13) && glob(line + 13, path)) ex = 1;
            else if (!strncmp(line, "path-include=", 13) && glob(line + 13, path)) ex = 0;
        }
        p = eol ? eol + 1 : p + l;
    }
    /* A file the package's own setup scripts name is kept even if it is a
     * manual: update-alternatives fails when its master path is missing
     * (bash's builtins.7.gz). */
    if (ex && script_mentions(path)) ex = 0;
    return ex;
}

/* ---- archives: ar, gzip, xz, tar ---------------------------------------------------------- */
typedef struct { const uint8_t *data; size_t len; char name[32]; } member_t;

static int ar_find(const uint8_t *a, size_t len, const char *prefix, member_t *m)
{
    if (len < 8 || memcmp(a, "!<arch>\n", 8)) return -1;
    size_t off = 8;
    while (off + 60 <= len) {
        const uint8_t *h = a + off;
        char name[17];
        memcpy(name, h, 16);
        name[16] = 0;
        for (int i = 15; i >= 0 && (name[i] == ' ' || name[i] == '/'); i--) name[i] = 0;
        size_t size = 0;
        for (int i = 48; i < 58 && h[i] >= '0' && h[i] <= '9'; i++) size = size * 10 + (size_t)(h[i] - '0');
        if (off + 60 + size > len) return -1;
        if (!strncmp(name, prefix, strlen(prefix))) {
            m->data = h + 60;
            m->len = size;
            snprintf(m->name, sizeof(m->name), "%s", name);
            return 0;
        }
        off += 60 + size + (size & 1);
    }
    return -1;
}

/* tar, fed in pieces */
enum { TE_FILE = 1, TE_DIR, TE_SYMLINK, TE_HARDLINK };
typedef int (*tar_entry_fn)(void *ctx, int type, const char *path, const char *link, const uint8_t *data, size_t size);

typedef struct {
    uint8_t hdr[512];
    size_t hfill;
    uint64_t remain, pad;
    int kind;                       /* 0 none, else the header type char */
    char path[512], link[512], longname[512], longlink[512];
    int has_longname, has_longlink;
    uint8_t *data;
    size_t dsize, dfill;
    int zeros, done;
    tar_entry_fn fn;
    void *ctx;
    char err[128];
} tar_t;

/* Modification time of the entry being handed out (its own header): files
 * keep the package's times, as dpkg and tar do, so .pyc caches, fontconfig
 * and make see stable times. */
static uint32_t g_tar_mtime;

static uint64_t octal(const uint8_t *p, int n)
{
    if (p[0] & 0x80) {                                      /* base-256 */
        uint64_t v = p[0] & 0x7F;
        for (int i = 1; i < n; i++) v = (v << 8) | p[i];
        return v;
    }
    uint64_t v = 0;
    for (int i = 0; i < n && p[i]; i++) if (p[i] >= '0' && p[i] <= '7') v = v * 8 + (uint64_t)(p[i] - '0');
    return v;
}

static void clean_path(const char *in, char *out, size_t n)
{
    while (in[0] == '.' && in[1] == '/') in += 2;
    while (in[0] == '/') in++;
    if (!strcmp(in, ".")) in = "";
    snprintf(out, n, "/%s", in);
    size_t l = strlen(out);
    while (l > 1 && out[l - 1] == '/') out[--l] = 0;
}

static int tar_finish(tar_t *t)
{
    char k = (char)t->kind;
    if (k == 'L') { snprintf(t->longname, sizeof(t->longname), "%.*s", (int)t->dfill, (char *)t->data); t->has_longname = 1; }
    else if (k == 'K') { snprintf(t->longlink, sizeof(t->longlink), "%.*s", (int)t->dfill, (char *)t->data); t->has_longlink = 1; }
    else if (k == 'x') {                                    /* pax: "len key=value\n" */
        const char *p = (const char *)t->data, *end = p + t->dfill;
        while (p < end) {
            size_t rl = 0;
            const char *q = p;
            while (q < end && is_digit(*q)) rl = rl * 10 + (size_t)(*q++ - '0');
            if (!rl || p + rl > end) break;
            const char *kv = q + 1, *eq = memchr(kv, '=', (size_t)(p + rl - kv));
            if (eq) {
                size_t vl = (size_t)(p + rl - 1 - (eq + 1));
                if (!strncmp(kv, "path=", 5)) { snprintf(t->longname, sizeof(t->longname), "%.*s", (int)vl, eq + 1); t->has_longname = 1; }
                if (!strncmp(kv, "linkpath=", 9)) { snprintf(t->longlink, sizeof(t->longlink), "%.*s", (int)vl, eq + 1); t->has_longlink = 1; }
            }
            p += rl;
        }
    } else if (k == '0' || k == 0 || k == '7') {
        if (t->fn(t->ctx, TE_FILE, t->path, "", t->data, t->dfill)) return -1;
    }
    if (t->data) big_free(t->data, t->dsize + 1);
    t->data = NULL;
    t->dsize = t->dfill = 0;
    t->kind = 0;
    return 0;
}

static int tar_header(tar_t *t)
{
    const uint8_t *h = t->hdr;
    int zero = 1;
    for (int i = 0; i < 512; i++) if (h[i]) { zero = 0; break; }
    if (zero) { if (++t->zeros >= 2) t->done = 1; return 0; }
    t->zeros = 0;
    uint64_t sum = 0, want = octal(h + 148, 8);
    for (int i = 0; i < 512; i++) sum += (i >= 148 && i < 156) ? ' ' : h[i];
    if (sum != want) { snprintf(t->err, sizeof(t->err), "damaged tar header"); return -1; }
    char name[512];
    if (!memcmp(h + 257, "ustar", 5) && h[345]) snprintf(name, sizeof(name), "%.155s/%.100s", (const char *)h + 345, (const char *)h);
    else snprintf(name, sizeof(name), "%.100s", (const char *)h);
    char link[512];
    snprintf(link, sizeof(link), "%.100s", (const char *)h + 157);
    if (t->has_longname) { snprintf(name, sizeof(name), "%s", t->longname); t->has_longname = 0; }
    if (t->has_longlink) { snprintf(link, sizeof(link), "%s", t->longlink); t->has_longlink = 0; }
    char type = (char)h[156];
    uint64_t size = octal(h + 124, 12);
    uint64_t mt = octal(h + 136, 12);
    g_tar_mtime = mt > 0xFFFFFFFFull ? 0 : (uint32_t)mt;
    clean_path(name, t->path, sizeof(t->path));
    snprintf(t->link, sizeof(t->link), "%s", link);
    t->remain = size;
    t->pad = (512 - size % 512) % 512;
    t->kind = type;
    if (type == '0' || type == 0 || type == '7' || type == 'L' || type == 'K' || type == 'x') {
        if (size > (256ull << 20)) { snprintf(t->err, sizeof(t->err), "a file in the package is too large"); return -1; }
        t->dsize = (size_t)size;
        t->dfill = 0;
        t->data = (uint8_t *)big_alloc(t->dsize + 1);
        if (!t->data) { snprintf(t->err, sizeof(t->err), "out of memory"); return -1; }
        if (!size) return tar_finish(t);
        return 0;
    }
    int rc = 0;
    if (type == '5') rc = t->fn(t->ctx, TE_DIR, t->path, "", NULL, 0);
    else if (type == '2') rc = t->fn(t->ctx, TE_SYMLINK, t->path, t->link, NULL, 0);
    else if (type == '1') { char lp[512]; clean_path(t->link, lp, sizeof(lp)); rc = t->fn(t->ctx, TE_HARDLINK, t->path, lp, NULL, 0); }
    t->kind = 0;                                            /* devices, fifos, pax globals: skipped */
    if (size) t->kind = 'g';
    return rc ? -1 : 0;
}

static int tar_feed(void *ctx, const uint8_t *p, size_t n)
{
    tar_t *t = (tar_t *)ctx;
    while (n && !t->done) {
        if (t->remain) {
            size_t k = n < t->remain ? n : (size_t)t->remain;
            if (t->data && t->dfill + k <= t->dsize) { memcpy(t->data + t->dfill, p, k); t->dfill += k; }
            p += k; n -= k; t->remain -= k;
            if (!t->remain && tar_finish(t)) return 1;
            continue;
        }
        if (t->pad) {
            size_t k = n < t->pad ? n : (size_t)t->pad;
            p += k; n -= k; t->pad -= k;
            continue;
        }
        size_t k = 512 - t->hfill;
        if (k > n) k = n;
        memcpy(t->hdr + t->hfill, p, k);
        t->hfill += k; p += k; n -= k;
        if (t->hfill == 512) {
            t->hfill = 0;
            if (tar_header(t)) return 1;
        }
    }
    return 0;
}

static void *xz_alloc(size_t n) { return big_alloc(n); }
static void xz_release(void *p, size_t n) { big_free(p, n); }

/* Decompresses a member (by its name: .xz, .gz or plain) into the tar parser. */
static int unpack_member(const member_t *m, tar_t *t, char *err, size_t en)
{
    const char *dot = strrchr(m->name, '.');
    int rc;
    if (dot && !strcmp(dot, ".xz")) rc = xz_decode(m->data, m->len, tar_feed, t, xz_alloc, xz_release, err, en);
    else if (dot && !strcmp(dot, ".gz")) {
        const uint8_t *g = m->data;
        if (m->len < 18 || g[0] != 0x1F || g[1] != 0x8B || g[2] != 8) { snprintf(err, en, "damaged gzip data"); return -1; }
        size_t p = 10;
        uint8_t fl = g[3];
        if (fl & 4) p += 2 + (size_t)(g[p] | g[p + 1] << 8);
        if (fl & 8) { while (p < m->len && g[p]) p++; p++; }
        if (fl & 16) { while (p < m->len && g[p]) p++; p++; }
        if (fl & 2) p += 2;
        size_t isize = (size_t)(g[m->len - 4] | g[m->len - 3] << 8 | g[m->len - 2] << 16 | (uint32_t)g[m->len - 1] << 24);
        uint8_t *out = (uint8_t *)big_alloc(isize + 1);
        if (!out) { snprintf(err, en, "out of memory"); return -1; }
        size_t got = 0;
        if (p >= m->len || inflate_raw(g + p, m->len - 8 - p, out, isize, &got) || got != isize) { big_free(out, isize + 1); snprintf(err, en, "damaged gzip data"); return -1; }
        if (xz_crc32(out, isize, 0) != (uint32_t)(g[m->len - 8] | g[m->len - 7] << 8 | g[m->len - 6] << 16 | (uint32_t)g[m->len - 5] << 24)) {
            big_free(out, isize + 1); snprintf(err, en, "gzip CRC mismatch: the package is damaged"); return -1;
        }
        rc = tar_feed(t, out, isize) ? -1 : 0;
        big_free(out, isize + 1);
    } else if (dot && !strcmp(dot, ".zst")) { snprintf(err, en, "zstd-compressed package (Ubuntu builds); use Debian packages"); return -1; }
    else if (!strcmp(m->name, "data.tar") || !strcmp(m->name, "control.tar")) rc = tar_feed(t, m->data, m->len) ? -1 : 0;
    else { snprintf(err, en, "unknown compression: %s", m->name); return -1; }
    if (t->err[0]) { snprintf(err, en, "%s", t->err); rc = -1; }
    if (t->data) { big_free(t->data, t->dsize + 1); t->data = NULL; }
    return rc;
}

/* ---- dpkg: control information --------------------------------------------------------------- */
typedef struct {
    char control[65536];            /* node-* packages list hundreds of Provides (21 KB) */
    size_t control_len;
    char conffiles[4096];
    char md5sums[65536];
    size_t md5_len;
    char scripts[96];               /* names of maintainer scripts present */
    char script_text[5][65536];     /* libc6's postinst is over 8 KB; the biggest Debian ones ~40 KB */
    size_t script_len[5];
    char script_too_big[16];        /* a script that did not fit: the package is refused, not cut */
    char templates[524288];         /* debconf questions with their translations (tzdata: 285 KB); scripts ask them */
    size_t templates_len;
    char triggers[4096];
    size_t triggers_len;
} ctl_t;

static const char *const g_script_names[5] = { "preinst", "postinst", "prerm", "postrm", "config" };


static int ctl_entry(void *ctx, int type, const char *path, const char *link, const uint8_t *data, size_t size)
{
    ctl_t *c = (ctl_t *)ctx;
    (void)link;
    if (type != TE_FILE) return 0;
    const char *n = path + 1;
    if (!strcmp(n, "control") && size < sizeof(c->control)) { memcpy(c->control, data, size); c->control[size] = 0; c->control_len = size; }
    else if (!strcmp(n, "conffiles") && size < sizeof(c->conffiles)) { memcpy(c->conffiles, data, size); c->conffiles[size] = 0; }
    else if (!strcmp(n, "md5sums") && size < sizeof(c->md5sums)) { memcpy(c->md5sums, data, size); c->md5sums[size] = 0; c->md5_len = size; }
    else if (!strcmp(n, "templates")) {
        if (size >= sizeof(c->templates)) { snprintf(c->script_too_big, sizeof(c->script_too_big), "templates"); return 0; }
        memcpy(c->templates, data, size); c->templates[size] = 0; c->templates_len = size;
    }
    else if (!strcmp(n, "triggers") && size < sizeof(c->triggers)) { memcpy(c->triggers, data, size); c->triggers[size] = 0; c->triggers_len = size; }
    else
        for (int i = 0; i < 5; i++)
            if (!strcmp(n, g_script_names[i])) {
                if (size >= sizeof(c->script_text[i])) { snprintf(c->script_too_big, sizeof(c->script_too_big), "%s", n); continue; }
                size_t l = size;
                memcpy(c->script_text[i], data, l);
                c->script_text[i][l] = 0;
                c->script_len[i] = l;
                if (strlen(c->scripts) + strlen(n) + 2 < sizeof(c->scripts)) {
                    if (c->scripts[0]) strcat(c->scripts, " ");
                    strcat(c->scripts, n);
                }
            }
    return 0;
}

static ctl_t g_ctl;

static int script_mentions(const char *path)
{
    if (!path || !path[0]) return 0;
    const char *p = path[0] == '.' ? path + 1 : path;          /* ./usr/... in some tars */
    for (int i = 0; i < 4; i++) {
        if (!g_ctl.script_len[i]) continue;
        const char *t = g_ctl.script_text[i], *end = t + g_ctl.script_len[i];
        size_t l = strlen(p);
        for (; t + l <= end; t++) if (*t == *p && !memcmp(t, p, l)) return 1;
    }
    return 0;
}

static int read_control(const uint8_t *deb, size_t len, ctl_t *c, char *err, size_t en)
{
    memset(c, 0, sizeof(*c));
    member_t m;
    if (len < 8 || memcmp(deb, "!<arch>\n", 8)) { snprintf(err, en, "not a Debian package (.deb)"); return -1; }
    if (ar_find(deb, len, "debian-binary", &m) || m.len < 3 || memcmp(m.data, "2.", 2)) { snprintf(err, en, "unsupported .deb format"); return -1; }
    if (ar_find(deb, len, "control.tar", &m)) { snprintf(err, en, "the package has no control information"); return -1; }
    static tar_t t;
    memset(&t, 0, sizeof(t));
    t.fn = ctl_entry;
    t.ctx = c;
    if (unpack_member(&m, &t, err, en)) return -1;
    if (!c->control_len) { snprintf(err, en, "the package has no control file"); return -1; }
    return 0;
}

/* ---- dpkg: unpacking ---------------------------------------------------------------------------- */
typedef struct {
    char *list;                     /* Linux paths, one per line */
    size_t len, cap;
    int files, links, skipped;
    uint64_t bytes;
    char err[160];
} unpack_t;

static void list_add(unpack_t *u, const char *p)
{
    size_t l = strlen(p);
    if (u->len + l + 2 > u->cap) {
        size_t nc = u->cap ? u->cap * 2 : 65536;
        while (nc < u->len + l + 2) nc *= 2;
        char *n = (char *)big_alloc(nc);
        if (!n) return;
        if (u->list) { memcpy(n, u->list, u->len); big_free(u->list, u->cap); }
        u->list = n;
        u->cap = nc;
    }
    memcpy(u->list + u->len, p, l);
    u->len += l;
    u->list[u->len++] = '\n';
    u->list[u->len] = 0;
}

static int data_entry(void *ctx, int type, const char *path, const char *link, const uint8_t *data, size_t size)
{
    unpack_t *u = (unpack_t *)ctx;
    if (!strcmp(path, "/")) return 0;
    char canon[256], jp[256];
    linux_canon(path, canon, 0);
    snprintf(jp, sizeof(jp), "%s%s", LXR, canon);
    if (strlen(jp) >= 250) { u->skipped++; return 0; }
    switch (type) {
    case TE_DIR:
        if (!vfs_is_dir(jp)) mkdirs(jp);
        list_add(u, canon);
        return 0;
    case TE_FILE:
        if (excluded(path)) { u->skipped++; return 0; }
        linux_link_remove(canon);
        {
            char parent[256];
            snprintf(parent, sizeof(parent), "%s", jp);
            char *s = strrchr(parent, '/');
            if (s && s != parent) { *s = 0; if (!vfs_is_dir(parent)) mkdirs(parent); }
        }
        if (vfs_is_dir(jp)) { snprintf(u->err, sizeof(u->err), "%s is a folder, the package has a file there", canon); return 1; }
        if (vfs_write_file(jp, data, size) != 0) { snprintf(u->err, sizeof(u->err), "could not write %s (disk full or too many files?)", canon); return 1; }
        if (g_tar_mtime) vfs_set_mtime(jp, g_tar_mtime);
        u->files++;
        u->bytes += size;
        list_add(u, canon);
        return 0;
    case TE_SYMLINK:
        if (excluded(path)) { u->skipped++; return 0; }
        if (vfs_exists(jp) && !vfs_is_dir(jp)) vfs_delete(jp);
        if (linux_link_set(canon, link)) { snprintf(u->err, sizeof(u->err), "too many symbolic links"); return 1; }
        u->links++;
        list_add(u, canon);
        return 0;
    case TE_HARDLINK: {
        if (excluded(path)) { u->skipped++; return 0; }
        char src[256];
        jpath(link, src, sizeof(src), 1);
        size_t l = 0;
        char *b = read_all(src, &l);
        if (!b) { snprintf(u->err, sizeof(u->err), "hard link target %s is missing", link); return 1; }
        int rc = vfs_write_file(jp, b, l);
        big_free(b, l + 1);
        if (rc) { snprintf(u->err, sizeof(u->err), "could not write %s", canon); return 1; }
        u->files++;
        list_add(u, canon);
        return 0;
    }
    }
    return 0;
}

static void info_path(const char *pkg, const char *ext, char *out, size_t n) { snprintf(out, n, "%s/info/%s.%s", DPKG_DIR, pkg, ext); }

/* ---- plain .tar.xz archives (Tor Browser) ---------------------------------------------------- */
/* Unpacks a release archive with the kernel's own xz and tar code, so it
 * does not depend on Debian's sh, tar and xz having been installed and
 * working. Paths land under dest (a Linux path such as /opt). */
typedef struct { const char *dest; int files, dirs, links; char err[160]; } untar_t;
static uint8_t *load_deb(const char *path, size_t *len);
static volatile uint32_t g_worker;

static int untar_entry(void *ctx, int type, const char *path, const char *link, const uint8_t *data, size_t size)
{
    untar_t *u = (untar_t *)ctx;
    if (!strcmp(path, "/")) return 0;
    if (strstr(path, "/../") || !strncmp(path, "/..", 3)) {
        snprintf(u->err, sizeof(u->err), "unsafe path %s in the archive", path);
        return 1;
    }
    char canon[256], jp[256];
    snprintf(canon, sizeof(canon), "%s%s", u->dest, path);
    snprintf(jp, sizeof(jp), "%s%s", LXR, canon);
    if (strlen(jp) >= 250) { snprintf(u->err, sizeof(u->err), "path too long: %s", canon); return 1; }
    if (type == TE_DIR) {
        if (!vfs_is_dir(jp)) mkdirs(jp);
        u->dirs++;
        return 0;
    }
    char parent[256];
    snprintf(parent, sizeof(parent), "%s", jp);
    char *slash = strrchr(parent, '/');
    if (slash && slash != parent) { *slash = 0; if (!vfs_is_dir(parent)) mkdirs(parent); }
    if (type == TE_FILE) {
        linux_link_remove(canon);
        if (vfs_write_file(jp, data, size) != 0) { snprintf(u->err, sizeof(u->err), "could not write %s (disk full?)", canon); return 1; }
        if (g_tar_mtime) vfs_set_mtime(jp, g_tar_mtime);
        u->files++;
    } else if (type == TE_SYMLINK) {
        if (vfs_exists(jp) && !vfs_is_dir(jp)) vfs_delete(jp);
        if (linux_link_set(canon, link)) { snprintf(u->err, sizeof(u->err), "too many symbolic links"); return 1; }
        u->links++;
    } else if (type == TE_HARDLINK) {
        char src[256], sjp[256];
        snprintf(src, sizeof(src), "%s%s", u->dest, link);
        snprintf(sjp, sizeof(sjp), "%s%s", LXR, src);
        size_t l = 0;
        char *b = read_all(sjp, &l);
        if (!b) { snprintf(u->err, sizeof(u->err), "hard link target %s is missing", src); return 1; }
        int rc = vfs_write_file(jp, b, l);
        big_free(b, l + 1);
        if (rc) { snprintf(u->err, sizeof(u->err), "could not write %s", canon); return 1; }
        u->files++;
    }
    return 0;
}

int dpkg_untar_xz(const char *archive, const char *dest, char *err, size_t en)
{
    if (en) err[0] = 0;
    size_t len = 0;
    uint8_t *buf = load_deb(archive, &len);
    if (!buf) { snprintf(err, en, "could not read %s into memory (%ld bytes)", archive, vfs_size(archive)); return -1; }
    static untar_t u;
    memset(&u, 0, sizeof(u));
    u.dest = dest;
    static tar_t t;
    memset(&t, 0, sizeof(t));
    t.fn = untar_entry;
    t.ctx = &u;
    member_t m;
    m.data = buf;
    m.len = len;
    snprintf(m.name, sizeof(m.name), "archive.tar.xz");
    int rc = unpack_member(&m, &t, err, en);
    big_free(buf, len + 1);
    if (u.err[0]) { snprintf(err, en, "%s", u.err); rc = -1; }
    if (!rc) say("Unpacked %d files and %d folders into %s\n", u.files, u.dirs, dest);
    return rc ? -1 : 0;
}

/* What dpkg's status says about a package: 2 installed and configured,
 * 1 unpacked or half-configured, 0 not installed, -1 dpkg is busy. */
int dpkg_package_state(const char *name)
{
    if (g_worker && proc_exists(g_worker)) return -1;
    status_load();
    inst_t *e = inst_find(name);
    if (!e) return 0;
    return strstr(e->status, "ok installed") ? 2 : 1;
}

/* Removes the files of an old list that the new list no longer has (or
 * all of them when new_list is NULL). Folders go only when empty, and the
 * top two levels (/usr/bin, /usr/lib ...) always stay. */
static int list_has(const char *list, const char *p)
{
    size_t l = strlen(p);
    for (const char *q = list; (q = strstr(q, p)) != NULL; q++)
        if ((q == list || q[-1] == '\n') && (q[l] == '\n' || q[l] == 0)) return 1;
    return 0;
}

static void remove_files(const char *old_list, const char *new_list)
{
    size_t n = strlen(old_list);
    while (n) {                                             /* backwards: files before their folders */
        size_t e = n;
        while (e && old_list[e - 1] == '\n') e--;
        size_t s = e;
        while (s && old_list[s - 1] != '\n') s--;
        n = s;
        if (s == e || e - s >= 250) continue;
        char p[256];
        memcpy(p, old_list + s, e - s);
        p[e - s] = 0;
        if (new_list && list_has(new_list, p)) continue;
        if (linux_link_remove(p) == 0) continue;
        char jp[256];
        snprintf(jp, sizeof(jp), "%s%s", LXR, p);
        if (vfs_is_dir(jp)) {
            int depth = 0;
            for (const char *c = p; *c; c++) if (*c == '/') depth++;
            if (depth > 2 && vfs_count_children(jp) == 0) vfs_delete(jp);
        } else if (vfs_exists(jp)) vfs_delete(jp);
    }
}

static void deps_missing(const char *control, size_t len, char *out, size_t on)
{
    static char deps[8192];
    out[0] = 0;
    const char *keys[2] = { "Pre-Depends", "Depends" };
    for (int k = 0; k < 2; k++) {
        if (!field(control, len, keys[k], deps, sizeof(deps))) continue;
        const char *p = deps, *end = deps + strlen(deps);
        while (p < end) {
            int ok = 0;
            char first[96] = "";
            for (;;) {
                dep_t d;
                p = parse_dep(p, end, &d);
                if (!first[0]) snprintf(first, sizeof(first), "%s", d.name);
                inst_t *i = inst_find(d.name);
                if ((i && ver_ok(i->ver, d.op, d.ver)) || (!d.op[0] && inst_provides(d.name))) ok = 1;
                if (d.alt && p < end) continue;
                break;
            }
            if (!ok && first[0] && strlen(out) + strlen(first) + 3 < on) { if (out[0]) strcat(out, ", "); strcat(out, first); }
        }
    }
}

/* Installs one .deb held in memory. quiet: apt prints its own lines. */
/* Packages whose job Kryzen OS itself does in the Linux root: base-files
 * (/etc/os-release and the folder layout), base-passwd (/etc/passwd and
 * /etc/group), and the merged /usr (usrmerge, usr-is-merged). They are
 * registered as installed so apt does not fetch the Debian ones, which
 * would replace Kryzen's files or try to convert /usr again. */
#define KRYZEN_PROVIDED_VERSION "99:1.0+kryzen"

static int kryzen_provides(const char *pkg)
{
    static const char *const names[] = { "base-files", "base-passwd", "usr-is-merged", "usrmerge" };
    for (size_t i = 0; i < sizeof(names) / sizeof(names[0]); i++)
        if (!strcmp(pkg, names[i])) return 1;
    return 0;
}

static void ensure_provided(void)
{
    static const char provided_version[] = KRYZEN_PROVIDED_VERSION;
    static const char *const provided[][2] = {
        { "base-files", "Kryzen's own /etc/os-release, /etc/hostname and Linux folder layout" },
        { "base-passwd", "Kryzen's own /etc/passwd and /etc/group" },
        { "usr-is-merged", "the Linux root of Kryzen OS has a merged /usr" },
        { "usrmerge", "the Linux root of Kryzen OS has a merged /usr" },
    };
    status_load();
    for (size_t i = 0; i < sizeof(provided) / sizeof(provided[0]); i++) {
        inst_t *have = inst_find(provided[i][0]);
        if (have && !strcmp(have->ver, provided_version)) continue;  /* already registered as Kryzen-provided */
        char st[512];
        int n = snprintf(st, sizeof(st),
            "Package: %s\nStatus: install ok installed\nPriority: required\nSection: admin\n"
            "Maintainer: Kryzen OS\nArchitecture: all\nVersion: %s\n"
            "Description: provided by Kryzen OS\n %s.\n", provided[i][0], provided_version, provided[i][1]);
        status_write(provided[i][0], st, (size_t)n);
        status_load();
    }
}

/* ---- maintainer scripts ------------------------------------------------------------------- */
/* Debian's scripts start with #!/bin/sh. Debian 12 ships /bin/sh as a link
 * made by dash's own postinst, which itself needs /bin/sh: make it here. */
static int ensure_sh(void)
{
    char jp[256];
    if (linux_find_command("sh", jp, sizeof(jp))) return 1;
    if (!linux_find_command("dash", jp, sizeof(jp))) return 0;
    linux_link_set("/usr/bin/sh", "dash");
    linux_links_save();
    return linux_find_command("sh", jp, sizeof(jp));
}

/* Runs /var/lib/dpkg/info/<pkg>.<script> with up to two arguments and waits
 * while it works: Debian's dpkg has no limit, and php8.2-common's script
 * starts commands for over 10 minutes here. It is stopped only after 20
 * minutes in which no new program started (stuck, e.g. waiting for input),
 * or after 2 hours in all. Returns 0 (done, or there is no such script), its exit
 * status (>0), or -1 if it cannot run (no /bin/sh yet). Its output goes to
 * the Terminal, as with Debian's dpkg. */
static int run_maint(const char *pkg, const char *script, const char *a1, const char *a2)
{
    char jp[256], lpath[256];
    info_path(pkg, script, jp, sizeof(jp));
    if (!vfs_exists(jp)) return 0;
    if (!ensure_sh()) return -1;
    snprintf(lpath, sizeof(lpath), "/var/lib/dpkg/info/%s.%s", pkg, script);
    char *argv[5];
    int argc = 0;
    char sh_jp[256];
    if (!linux_is_script(jp)) {                         /* no #! line: Debian runs it with sh */
        linux_find_command("sh", sh_jp, sizeof(sh_jp));
        argv[argc++] = (char *)"sh";
        argv[argc++] = lpath;
    } else {
        argv[argc++] = (char *)script;
    }
    if (a1 && *a1) argv[argc++] = (char *)a1;
    if (a2 && *a2) argv[argc++] = (char *)a2;
    argv[argc] = NULL;
    char e_pkg[128], e_name[64];
    snprintf(e_pkg, sizeof(e_pkg), "DPKG_MAINTSCRIPT_PACKAGE=%s", pkg);
    snprintf(e_name, sizeof(e_name), "DPKG_MAINTSCRIPT_NAME=%s", script);
    const char *const env[] = {
        e_pkg, e_name, "DPKG_MAINTSCRIPT_ARCH=amd64", "DPKG_MAINTSCRIPT_PACKAGE_REFCOUNT=1",
        "DPKG_ROOT=", "DPKG_ADMINDIR=/var/lib/dpkg", "DPKG_RUNNING_VERSION=1.21.22", "DPKG_FRONTEND_LOCKED=1",
        "DEBIAN_FRONTEND=noninteractive", "DEBCONF_NONINTERACTIVE_SEEN=true",
    };
    uint32_t pid = linux_exec_env(linux_is_script(jp) ? jp : sh_jp, argc, argv, LXR, env, (int)(sizeof(env) / sizeof(env[0])));
    if (!pid) return -1;
    uint32_t me = kthread_current_pid();
    uint64_t start = g_kstate.uptime_ticks, active = start;   /* 100 ticks a second */
    uint32_t seen = proc_last_pid();
    for (;;) {
        int code = 0;
        int r = proc_wait_child(me, (int32_t)pid, 1, NULL, &code);
        if (r == 1) return code;
        if (r < 0) return 0;                            /* gone without a record: treat as done */
        uint64_t now = g_kstate.uptime_ticks;
        if (proc_last_pid() != seen) { seen = proc_last_pid(); active = now; }
        if (now - active > 1200 * 100 || now - start > 7200 * 100) break;
        kthread_sleep(1);
    }
    proc_kill(pid);
    say("dpkg: %s's %s script stopped: it ran for %llu minutes, the last %llu with nothing new started\n", pkg, script,
        (unsigned long long)((g_kstate.uptime_ticks - start) / 6000), (unsigned long long)((g_kstate.uptime_ticks - active) / 6000));
    return 124;
}

/* Rewrites a package's Status line. */
static void set_status(const char *pkg, const char *status)
{
    status_load();
    inst_t *e = inst_find(pkg);
    if (!e) return;
    static char st[66000];
    size_t o = 0;
    const char *p = e->stanza, *end = e->stanza + e->len;
    while (p < end && o < sizeof(st) - 64) {
        const char *eol = memchr(p, '\n', (size_t)(end - p));
        if (!eol) eol = end;
        if (!strncmp(p, "Status:", 7)) o += (size_t)snprintf(st + o, sizeof(st) - o, "Status: %s\n", status);
        else if (eol > p) { size_t l = (size_t)(eol - p); if (o + l + 1 >= sizeof(st)) break; memcpy(st + o, p, l); o += l; st[o++] = '\n'; }
        p = eol < end ? eol + 1 : end;
    }
    status_write(pkg, st, o);
}

/* Packages unpacked in this run whose postinst has not run yet, in order. */
#define PENDING_MAX 4096
static struct { char name[96], oldver[64]; } g_pending[PENDING_MAX];
static int g_npending;
static int g_unpack_only;           /* dpkg --unpack: leave setup scripts for --configure */

/* Setup scripts run dependencies first, as Debian's dpkg does: the
 * Essential and required packages (whose tools every script assumes:
 * awk, update-alternatives, perl, debconf ...) before everything else,
 * and each package after the pending packages it Depends or Pre-Depends
 * on. Cycles are broken where they are found. */
static void order_pending(void)
{
    if (g_npending < 2) return;
    status_load();
    static int adj[65536], adj_start[PENDING_MAX + 1], state[PENDING_MAX], order[PENDING_MAX];
    static int stack[PENDING_MAX], pos[PENDING_MAX];
    static char deps[32768], tmp[64];
    static unsigned char essential[PENDING_MAX];
    int na = 0;
    for (int i = 0; i < g_npending; i++) {
        adj_start[i] = na;
        state[i] = 0;
        essential[i] = 0;
        inst_t *e = inst_find(g_pending[i].name);
        if (!e) continue;
        if ((field(e->stanza, e->len, "Essential", tmp, sizeof(tmp)) && !strcmp(tmp, "yes")) ||
            (field(e->stanza, e->len, "Priority", tmp, sizeof(tmp)) && !strcmp(tmp, "required")))
            essential[i] = 1;
        for (int f = 0; f < 2; f++) {
            if (!field(e->stanza, e->len, f ? "Depends" : "Pre-Depends", deps, sizeof(deps))) continue;
            const char *p = deps, *end = deps + strlen(deps);
            while (p < end) {
                dep_t d;
                p = parse_dep(p, end, &d);
                if (!d.name[0]) continue;
                for (int j = 0; j < g_npending; j++)
                    if (j != i && !strcmp(g_pending[j].name, d.name)) {
                        if (na < (int)(sizeof(adj) / sizeof(adj[0]))) adj[na++] = j;
                        break;
                    }
            }
        }
    }
    adj_start[g_npending] = na;
    int no = 0;
    for (int pass = 0; pass < 2; pass++) {
        for (int r = 0; r < g_npending; r++) {
            if (state[r] || essential[r] != (pass == 0)) continue;
            int sp = 0;
            stack[sp++] = r;
            while (sp) {
                int t = stack[sp - 1];
                if (state[t] == 0) { state[t] = 1; pos[t] = adj_start[t]; }
                if (pos[t] < adj_start[t + 1]) {
                    int j = adj[pos[t]++];
                    if (state[j] == 0 && sp < PENDING_MAX) stack[sp++] = j;   /* state 1: a cycle, broken here */
                } else {
                    state[t] = 2;
                    order[no++] = t;
                    sp--;
                }
            }
        }
    }
    static struct { char name[96], oldver[64]; } sorted[PENDING_MAX];
    _Static_assert(sizeof(sorted[0]) == sizeof(g_pending[0]), "same layout");
    for (int i = 0; i < no; i++) memcpy(&sorted[i], &g_pending[order[i]], sizeof(sorted[0]));
    for (int i = 0; i < no; i++) memcpy(&g_pending[i], &sorted[i], sizeof(g_pending[0]));
    g_npending = no;
}

/* Set by the first-start software setup (kernel/layers.c): a file that
 * names the setup script running now, "N of M packages", which its progress
 * screen turns into a percentage. NULL for an ordinary dpkg run. */
static const char *g_progress_file;
void dpkg_progress_file(const char *path) { g_progress_file = path; }

static void progress_note(int i, int n, const char *pkg)
{
    if (!g_progress_file || n <= 0) return;
    char line[200];
    int k = snprintf(line, sizeof(line), "Setting up the built-in software: %d of %d packages (%s)", i, n, pkg);
    if (k > 0) vfs_write_file(g_progress_file, line, (size_t)(k < (int)sizeof(line) ? k : (int)sizeof(line) - 1));
}

/* postinst configure for every pending package. Returns how many failed. */
static int configure_pending(void)
{
    int failed = 0, no_shell = 0;
    order_pending();
    for (int i = 0; i < g_npending; i++) {
        const char *pkg = g_pending[i].name;
        progress_note(i + 1, g_npending, pkg);
        char sp[256];
        info_path(pkg, "postinst", sp, sizeof(sp));
        if (vfs_size(sp) == 8191) {                     /* cut off by Kryzen OS before 2026-11-20 */
            say("dpkg: %s's setup script was saved incompletely by an older Kryzen OS. Fix it with: apt reinstall %s\n", pkg, pkg);
            set_status(pkg, "install ok half-configured");
            failed++;
            continue;
        }
        int r = run_maint(pkg, "postinst", "configure", g_pending[i].oldver);
        if (r == 0) {
            set_status(pkg, "install ok installed");
        } else if (r < 0) {
            set_status(pkg, "install ok installed");     /* nothing else can be done for it */
            no_shell++;
        } else {
            say("dpkg: error processing package %s (--configure):\n installed %s package post-installation script subprocess returned error exit status %d\n",
                pkg, pkg, r);
            set_status(pkg, "install ok half-configured");
            failed++;
        }
    }
    if (no_shell)
        say("  note: %d configuration script(s) were not run: /bin/sh is not installed (apt install dash)\n", no_shell);
    if (failed) {
        say("Errors were encountered while processing:\n");
        for (int i = 0; i < g_npending; i++) {
            inst_t *e = (status_load(), inst_find(g_pending[i].name));
            if (e && strstr(e->status, "half-configured")) say(" %s\n", g_pending[i].name);
        }
        say("Fix the problem shown above, then run: dpkg --configure -a\n");
    }
    g_npending = 0;
    return failed;
}

/* Packages installed before maintainer scripts could run (Kryzen OS 2026-11
 * and earlier) never had their postinst run: do it once. */
#define MAINT_MARK DPKG_DIR "/.kryzen-postinst-done"

/* A system whose packages have all been installed by this dpkg (which runs
 * setup scripts) has no "legacy" packages: mark it so, before the first
 * install, or the first `dpkg --configure -a` ran every installed
 * package's setup script a second time. */
static void fresh_system_mark(void)
{
    if (vfs_exists(MAINT_MARK)) return;
    status_load();
    for (int i = 0; i < g_ninst; i++) {
        if (kryzen_provides(g_inst[i].name)) continue;
        char jp[256];
        info_path(g_inst[i].name, "postinst", jp, sizeof(jp));
        if (vfs_exists(jp)) return;             /* installed before scripts ran: leave it to configure_legacy */
    }
    vfs_write_file(MAINT_MARK, "1\n", 2);
}
static int configure_legacy(void)
{
    if (vfs_exists(MAINT_MARK)) return 0;
    status_load();
    static char names[MAX_INST][96];
    int n = 0;
    for (int i = 0; i < g_ninst && n < MAX_INST; i++) {
        char jp[256];
        info_path(g_inst[i].name, "postinst", jp, sizeof(jp));
        if (vfs_exists(jp) && strstr(g_inst[i].status, "installed")) snprintf(names[n++], 96, "%s", g_inst[i].name);
    }
    if (n) say("Running the setup scripts of %d package(s) installed before Kryzen OS could run them...\n", n);
    int failed = 0;
    for (int i = 0; i < n && ensure_sh(); i++) {
        progress_note(i + 1, n, names[i]);
        char sp[256];
        info_path(names[i], "postinst", sp, sizeof(sp));
        if (vfs_size(sp) == 8191) {
            say("  %s: its setup script was saved incompletely by an older Kryzen OS. Fix it with: apt reinstall %s\n", names[i], names[i]);
            set_status(names[i], "install ok half-configured");
            failed++;
            continue;
        }
        int r = run_maint(names[i], "postinst", "configure", "");
        if (r > 0) { say("  %s: setup script failed (exit status %d)\n", names[i], r); set_status(names[i], "install ok half-configured"); failed++; }
    }
    if (ensure_sh()) vfs_write_file(MAINT_MARK, "1\n", 2);
    return failed;
}

static int dpkg_install_buf(const uint8_t *deb, size_t len, int check_deps, char *pkg_out, size_t pn)
{
    char err[160];
    if (read_control(deb, len, &g_ctl, err, sizeof(err))) { say("dpkg: error: %s\n", err); return -1; }
    char pkg[96], ver[64], arch[32];
    field(g_ctl.control, g_ctl.control_len, "Package", pkg, sizeof(pkg));
    field(g_ctl.control, g_ctl.control_len, "Version", ver, sizeof(ver));
    field(g_ctl.control, g_ctl.control_len, "Architecture", arch, sizeof(arch));
    if (pkg_out) snprintf(pkg_out, pn, "%s", pkg);
    if (!pkg[0]) { say("dpkg: error: the package has no name\n"); return -1; }
    if (g_ctl.script_too_big[0]) { say("dpkg: error: %s's %s is larger than dpkg here can hold (scripts 64 KB, templates 512 KB)\n", pkg, g_ctl.script_too_big); return -1; }
    if (strcmp(arch, "amd64") && strcmp(arch, "all")) { say("dpkg: error: %s is built for %s, not amd64 (x86-64)\n", pkg, arch); return -1; }
    status_load();
    inst_t *old = inst_find(pkg);
    char oldver[64] = "";
    if (old) snprintf(oldver, sizeof(oldver), "%s", old->ver);
    if (old && kryzen_provides(pkg) && !strcmp(oldver, KRYZEN_PROVIDED_VERSION)) {
        say("Skipping %s: Kryzen OS already provides this system component.\n", pkg);
        return 0;
    }
    if (check_deps) {
        char miss[512];
        deps_missing(g_ctl.control, g_ctl.control_len, miss, sizeof(miss));
        if (miss[0]) say("dpkg: warning: %s depends on %s, which %s not installed (apt install fetches dependencies)\n", pkg, miss, strchr(miss, ',') ? "are" : "is");
    }
    if (old) say("Preparing to unpack %s (%s) over (%s) ...\n", pkg, ver, oldver);
    else say("Selecting previously unselected package %s.\n", pkg);
    if (g_ctl.script_len[0]) {                          /* preinst install | upgrade <old> */
        char lp0[256];
        info_path(pkg, "preinst", lp0, sizeof(lp0));
        vfs_write_file(lp0, g_ctl.script_text[0], g_ctl.script_len[0]);
        int r = run_maint(pkg, "preinst", old ? "upgrade" : "install", old ? oldver : "");
        if (r > 0) {
            say("dpkg: error processing archive %s:\n new %s package pre-installation script subprocess returned error exit status %d\n", pkg, pkg, r);
            if (!old) vfs_delete(lp0);
            return -1;
        }
    }
    say("Unpacking %s (%s) ...\n", pkg, ver);

    member_t m;
    if (ar_find(deb, len, "data.tar", &m)) { say("dpkg: error: %s has no data.tar\n", pkg); return -1; }
    g_excl = read_all(EXCLUDES, &g_excl_len);
    static unpack_t u;
    memset(&u, 0, sizeof(u));
    static tar_t t;
    memset(&t, 0, sizeof(t));
    t.fn = data_entry;
    t.ctx = &u;
    int rc = unpack_member(&m, &t, err, sizeof(err));
    if (g_excl) { big_free(g_excl, g_excl_len + 1); g_excl = NULL; }
    if (rc) {
        say("dpkg: error processing %s: %s\n", pkg, u.err[0] ? u.err : err);
        linux_links_save();
        if (u.list) big_free(u.list, u.cap);
        return -1;
    }
    /* an upgrade: files the new version no longer has */
    char lp[256];
    info_path(pkg, "list", lp, sizeof(lp));
    if (old) {
        size_t ol;
        char *oldlist = read_all(lp, &ol);
        if (oldlist) { remove_files(oldlist, u.list ? u.list : ""); big_free(oldlist, ol + 1); }
    }
    linux_links_save();
    vfs_write_file(lp, u.list ? u.list : "", u.len);
    if (u.list) big_free(u.list, u.cap);
    if (g_ctl.md5_len) { info_path(pkg, "md5sums", lp, sizeof(lp)); vfs_write_file(lp, g_ctl.md5sums, g_ctl.md5_len); }
    if (g_ctl.conffiles[0]) { info_path(pkg, "conffiles", lp, sizeof(lp)); vfs_write_file(lp, g_ctl.conffiles, strlen(g_ctl.conffiles)); }
    for (int i = 0; i < 5; i++)
        if (g_ctl.script_len[i]) { info_path(pkg, g_script_names[i], lp, sizeof(lp)); vfs_write_file(lp, g_ctl.script_text[i], g_ctl.script_len[i]); }
    if (g_ctl.templates_len) { info_path(pkg, "templates", lp, sizeof(lp)); vfs_write_file(lp, g_ctl.templates, g_ctl.templates_len); }
    if (g_ctl.triggers_len) { info_path(pkg, "triggers", lp, sizeof(lp)); vfs_write_file(lp, g_ctl.triggers, g_ctl.triggers_len); }

    /* registration: the control stanza with a Status line after Package */
    static char st[66000];
    size_t o = 0;
    const char *c = g_ctl.control, *end = c + g_ctl.control_len;
    while (end > c && (end[-1] == '\n')) end--;
    const char *eol = memchr(c, '\n', (size_t)(end - c));
    if (!eol) eol = end;
    int has_postinst = g_ctl.script_len[1] != 0;
    o += (size_t)snprintf(st + o, sizeof(st) - o, "%.*s\nStatus: install ok %s\n", (int)(eol - c), c,
                          has_postinst ? "unpacked" : "installed");
    if (eol < end) {
        size_t rest = (size_t)(end - eol - 1);
        if (o + rest + 2 < sizeof(st)) { memcpy(st + o, eol + 1, rest); o += rest; st[o++] = '\n'; }
    }
    status_write(pkg, st, o);
    say("Setting up %s (%s) ...\n", pkg, ver);
    if (u.skipped) say("  (%d file(s) not unpacked: manuals/translations/docs, see /etc/dpkg/dpkg.cfg.d/excludes)\n", u.skipped);
    if (has_postinst && !g_unpack_only && g_npending < PENDING_MAX) {   /* configured once everything is unpacked */
        snprintf(g_pending[g_npending].name, sizeof(g_pending[0].name), "%s", pkg);
        snprintf(g_pending[g_npending].oldver, sizeof(g_pending[0].oldver), "%s", oldver);
        g_npending++;
    }
    g_storage_generation++;
    return 0;
}

static int dpkg_remove(const char *pkg, int purge, int force)
{
    status_load();
    inst_t *e = inst_find(pkg);
    if (!e) { say("dpkg: warning: ignoring request to remove %s which isn't installed\n", pkg); return -1; }
    if (!force) {
        /* refuse if something installed depends on it */
        static char deps[8192];
        for (int i = 0; i < g_ninst; i++) {
            if (!strcmp(g_inst[i].name, pkg)) continue;
            const char *keys[2] = { "Pre-Depends", "Depends" };
            for (int k = 0; k < 2; k++) {
                if (!field(g_inst[i].stanza, g_inst[i].len, keys[k], deps, sizeof(deps))) continue;
                const char *p = deps, *end = deps + strlen(deps);
                while (p < end) {
                    dep_t d;
                    int n = 0, hit = 0;
                    do { p = parse_dep(p, end, &d); n++; if (!strcmp(d.name, pkg)) hit = 1; } while (d.alt && p < end);
                    if (hit && n == 1) {
                        say("dpkg: dependency problems prevent removal of %s:\n %s depends on %s.\n", pkg, g_inst[i].name, pkg);
                        return -1;
                    }
                }
            }
        }
    }
    char ver[64];
    snprintf(ver, sizeof(ver), "%s", e->ver);
    say("Removing %s (%s) ...\n", pkg, ver);
    {
        int r = run_maint(pkg, "prerm", "remove", "");
        if (r > 0 && !force) {
            say("dpkg: error processing package %s (--remove):\n installed %s package pre-removal script subprocess returned error exit status %d\n", pkg, pkg, r);
            return -1;
        }
    }
    char lp[256];
    info_path(pkg, "list", lp, sizeof(lp));
    size_t ll;
    char *list = read_all(lp, &ll);
    if (list) { remove_files(list, NULL); big_free(list, ll + 1); }
    linux_links_save();
    if (run_maint(pkg, "postrm", "remove", "") > 0) say("dpkg: warning: %s's post-removal script failed\n", pkg);
    if (purge && run_maint(pkg, "postrm", "purge", "") > 0) say("dpkg: warning: %s's purge script failed\n", pkg);
    const char *exts[] = { "list", "md5sums", "conffiles", "preinst", "postinst", "prerm", "postrm", "config", "templates", "triggers" };
    for (size_t i = 0; i < sizeof(exts) / sizeof(exts[0]); i++) {
        info_path(pkg, exts[i], lp, sizeof(lp));
        if (vfs_exists(lp)) vfs_delete(lp);
    }
    status_write(pkg, NULL, 0);
    if (purge) say("Purging configuration files for %s (%s) ...\n", pkg, ver);
    g_storage_generation++;
    return 0;
}

/* ---- dpkg: queries --------------------------------------------------------------------------- */
static int list_contents(void *ctx, int type, const char *path, const char *link, const uint8_t *data, size_t size)
{
    (void)ctx; (void)data;
    char line[600];
    if (type == TE_DIR) snprintf(line, sizeof(line), "drwxr-xr-x  %10u  .%s/\n", 0u, strcmp(path, "/") ? path : "");
    else if (type == TE_SYMLINK) snprintf(line, sizeof(line), "lrwxrwxrwx  %10u  .%s -> %s\n", 0u, path, link);
    else if (type == TE_HARDLINK) snprintf(line, sizeof(line), "hrw-r--r--  %10u  .%s link to .%s\n", 0u, path, link);
    else snprintf(line, sizeof(line), "-rw-r--r--  %10u  .%s\n", (unsigned)size, path);
    user_console_write(line, strlen(line));
    return 0;
}

static uint8_t *load_deb(const char *path, size_t *len)
{
    long size = vfs_size(path);
    if (size <= 0) return NULL;
    uint8_t *b = (uint8_t *)big_alloc((size_t)size + 1);
    if (!b) return NULL;
    if (vfs_read_file(path, (char *)b, (size_t)size + 1) != size) { big_free(b, (size_t)size + 1); return NULL; }
    *len = (size_t)size;
    return b;
}

static int cmd_dpkg(int argc, char **argv, const char *cwd)
{
    if (argc < 2) { say("usage: dpkg -i <file.deb> | --unpack <file.deb> | --configure -a | -r <pkg> | -P <pkg> | -l [pattern] | -L <pkg> | -s <pkg> | -c <file.deb> | -I <file.deb>\n"); return 1; }
    const char *op = argv[1];
    int force = 0;
    for (int i = 1; i < argc; i++) if (!strncmp(argv[i], "--force", 7)) force = 1;
    if (!strcmp(op, "-l") || !strcmp(op, "--list")) {
        status_load();
        say("Desired=Unknown/Install/Remove/Purge/Hold\n| Status=Not/Inst/Conf-files/Unpacked/halF-conf/Half-inst/trig-aWait/Trig-pend\n");
        say("||/ %-30s %-24s %-6s %s\n", "Name", "Version", "Arch", "Description");
        say("+++-%s\n", "==============================-========================-======-==========================");
        int shown = 0;
        for (int i = 0; i < g_ninst; i++) {
            if (argc > 2 && !glob(argv[2], g_inst[i].name)) continue;
            char arch[16], desc[80];
            field(g_inst[i].stanza, g_inst[i].len, "Architecture", arch, sizeof(arch));
            field(g_inst[i].stanza, g_inst[i].len, "Description", desc, sizeof(desc));
            const char *st = g_inst[i].status;
            say("i%c  %-30s %-24s %-6s %s\n", strstr(st, "half-configured") ? 'F' : strstr(st, "unpacked") ? 'U' : 'i',
                g_inst[i].name, g_inst[i].ver, arch, desc);
            shown++;
        }
        if (!shown) say(argc > 2 ? "dpkg-query: no packages found matching %s\n" : "(no packages installed: try apt update, then apt install <name>)\n", argc > 2 ? argv[2] : "");
        return 0;
    }
    if (!strcmp(op, "--configure") || !strcmp(op, "configure") || !strcmp(op, "config") || !strcmp(op, "-a")) {
        /* Debian's spelling is --configure -a / --configure --pending. Accept
         * the short forms emitted by old Kryzen package scripts too, so an
         * interrupted first install can finish configuring its unpacked set. */
        int all = !strcmp(op, "-a") || argc == 2;
        for (int a = 2; a < argc; a++)
            if (!strcmp(argv[a], "-a") || !strcmp(argv[a], "--pending")) all = 1;
        if (!all && argc < 3) { say("dpkg: error: --configure needs -a or package names\n"); return 1; }
        status_load();
        g_npending = 0;
        for (int i = 0; i < g_ninst && g_npending < PENDING_MAX; i++) {
            int want = all ? !strstr(g_inst[i].status, "ok installed") : 0;
            for (int a = 2; a < argc && !all; a++) if (!strcmp(argv[a], g_inst[i].name)) want = 1;
            if (!want) continue;
            snprintf(g_pending[g_npending].name, sizeof(g_pending[0].name), "%s", g_inst[i].name);
            g_pending[g_npending].oldver[0] = 0;
            say("Setting up %s (%s) ...\n", g_inst[i].name, g_inst[i].ver);
            g_npending++;
        }
        int failed = configure_pending();
        if (all) failed += configure_legacy();
        return failed ? 1 : 0;
    }
    if (argc < 3) { say("dpkg: error: %s needs an argument\n", op); return 1; }
    int rc = 0;
    g_npending = 0;
    for (int a = 2; a < argc; a++) {
        const char *arg = argv[a];
        if (!strncmp(arg, "--", 2)) continue;
        if (!strcmp(op, "-L") || !strcmp(op, "--listfiles")) {
            char lp[256];
            info_path(arg, "list", lp, sizeof(lp));
            size_t l;
            char *list = read_all(lp, &l);
            if (!list) { say("dpkg-query: package '%s' is not installed\n", arg); rc = 1; continue; }
            user_console_write(list, l);
            big_free(list, l + 1);
        } else if (!strcmp(op, "-s") || !strcmp(op, "--status")) {
            status_load();
            inst_t *e = inst_find(arg);
            if (!e) { say("dpkg-query: package '%s' is not installed and no information is available\n", arg); rc = 1; continue; }
            user_console_write(e->stanza, e->len);
            say("\n");
        } else if (!strcmp(op, "-r") || !strcmp(op, "--remove") || !strcmp(op, "-P") || !strcmp(op, "--purge")) {
            if (dpkg_remove(arg, op[1] == 'P' || !strcmp(op, "--purge"), force)) rc = 1;
        } else if (!strcmp(op, "-i") || !strcmp(op, "--install") || !strcmp(op, "--unpack") || !strcmp(op, "-c") || !strcmp(op, "--contents") || !strcmp(op, "-I") || !strcmp(op, "--info")) {
            char p[256];
            if (arg[0] == '/') snprintf(p, sizeof(p), "%s", arg);
            else snprintf(p, sizeof(p), "%s/%s", cwd, arg);
            size_t len;
            uint8_t *deb = load_deb(p, &len);
            if (!deb) {
                if (vfs_exists(p) && vfs_size(p) > 0)
                    say("dpkg: error: cannot load archive '%s' (%ld bytes): not enough memory\n", arg, vfs_size(p));
                else
                    say("dpkg: error: cannot access archive '%s': No such file\n", arg);
                rc = 1;
                continue;
            }
            char err[160];
            if (op[1] == 'i' || !strcmp(op, "--install") || !strcmp(op, "--unpack")) {
                fresh_system_mark();
                g_unpack_only = !strcmp(op, "--unpack");
                if (dpkg_install_buf(deb, len, !g_unpack_only, NULL, 0)) rc = 1;
                g_unpack_only = 0;
            } else if (op[1] == 'I' || !strcmp(op, "--info")) {
                if (read_control(deb, len, &g_ctl, err, sizeof(err))) { say("dpkg-deb: error: %s\n", err); rc = 1; }
                else {
                    say(" new Debian package, version 2.0.\n size %u bytes.\n", (unsigned)len);
                    if (g_ctl.scripts[0]) say(" maintainer scripts: %s\n", g_ctl.scripts);
                    user_console_write(g_ctl.control, g_ctl.control_len);
                }
            } else {
                member_t m;
                static tar_t t;
                memset(&t, 0, sizeof(t));
                t.fn = list_contents;
                if (ar_find(deb, len, "data.tar", &m) || unpack_member(&m, &t, err, sizeof(err))) { say("dpkg-deb: error: %s\n", err[0] ? err : "no data.tar"); rc = 1; }
            }
            big_free(deb, len + 1);
        } else { say("dpkg: error: unknown option %s\n", op); return 1; }
    }
    if (g_npending && configure_pending()) rc = 1;      /* dpkg -i: configure what was unpacked */
    return rc;
}

/* ---- apt: sources and the package index ------------------------------------------------------ */
typedef struct { char uri[200], suite[48], comp[48]; } src_t;
#define APT_SOURCES_MAX 64
#define SOURCES_D    LXR "/etc/apt/sources.list.d"

/* The "deb URI suite component..." lines of one file, one entry per component. */
static int sources_parse(const char *path, src_t *out, int n, int max)
{
    size_t l;
    char *s = read_all(path, &l);
    if (!s) return n;
    for (char *p = s; *p && n < max;) {
        char *eol = strchr(p, '\n');
        if (eol) *eol = 0;
        char *w[16];
        int nw = 0;
        for (char *q = p; *q && nw < 16;) {
            while (*q == ' ' || *q == '\t') q++;
            if (!*q || *q == '#') break;
            w[nw++] = q;
            if (*q == '[') { while (*q && *q != ']') q++; if (*q) q++; nw--; }   /* [options] */
            else while (*q && *q != ' ' && *q != '\t') q++;
            if (*q) *q++ = 0;
        }
        if (nw >= 4 && !strcmp(w[0], "deb"))
            for (int c = 3; c < nw && n < max; c++) {
                snprintf(out[n].uri, sizeof(out[n].uri), "%s", w[1]);
                size_t ul = strlen(out[n].uri);
                if (ul && out[n].uri[ul - 1] == '/') out[n].uri[ul - 1] = 0;
                snprintf(out[n].suite, sizeof(out[n].suite), "%s", w[2]);
                snprintf(out[n].comp, sizeof(out[n].comp), "%s", w[c]);
                n++;
            }
        else if (nw == 3 && !strcmp(w[0], "deb"))
            say("W: %s: \"deb %s %s\" is a flat repository, which this apt cannot read yet; skipped\n", path, w[1], w[2]);
        if (!eol) break;
        p = eol + 1;
    }
    big_free(s, l + 1);
    return n;
}

typedef struct { char *paths; size_t used, cap; } dirlist_t;
static void list_dot_list(void *ctx, const char *name, size_t len, int is_dir)
{
    dirlist_t *d = (dirlist_t *)ctx;
    if (is_dir || len < 6 || strcmp(name + len - 5, ".list") || d->used + len + 2 > d->cap) return;
    memcpy(d->paths + d->used, name, len);
    d->used += len;
    d->paths[d->used++] = 0;
}

/* /etc/apt/sources.list, then every /etc/apt/sources.list.d/NAME.list (as apt does). */
static int sources(src_t *out, int max)
{
    int n = sources_parse(SOURCES, out, 0, max);
    static char names[4096];
    dirlist_t d = { names, 0, sizeof(names) };
    vfs_dir_entries(SOURCES_D, list_dot_list, &d);
    for (size_t o = 0; o < d.used && n < max; o += strlen(names + o) + 1) {
        char path[300];
        const char *leaf = strrchr(names + o, '/');
        snprintf(path, sizeof(path), SOURCES_D "/%s", leaf ? leaf + 1 : names + o);
        n = sources_parse(path, out, n, max);
    }
    return n;
}

static void list_name(const src_t *s, char *out, size_t n)
{
    char u[200];
    snprintf(u, sizeof(u), "%s", s->uri);
    for (char *c = u; *c; c++) if (*c == '/' || *c == ':') *c = '_';
    snprintf(out, n, "%s/%s_%s_%s_amd64.idx", APT_LISTS, u, s->suite, s->comp);
}

/* Downloads a URL into memory, printing progress. 0 = ok. */
static http_req_t g_req;
static char g_fetch_to[300];            /* set: the download goes into this file, not memory */
/* One download attempt. 1 = failed in a way worth retrying (connection
 * refused or dropped, server busy), -1 = failed for good, 0 = done. */
static int fetch_once(const char *url, int show_progress, int last_try)
{
    memset(&g_req, 0, sizeof(g_req));
    snprintf(g_req.url, sizeof(g_req.url), "%s", url);
    snprintf(g_req.save_path, sizeof(g_req.save_path), "%s", g_fetch_to);
    if (http_start(&g_req) != 0) { if (last_try) say("E: could not start the download of %s\n", url); return 1; }
    int last = -1;
    while (g_req.state != HTTP_DONE && g_req.state != HTTP_FAILED) {
        kthread_sleep(10);
        if (show_progress && g_req.expected > 2000000) {
            int pct = (int)(g_req.len * 100 / g_req.expected);
            if (pct / 20 != last / 20) { say("  %d%% [%u of %u kB]\n", pct, (unsigned)(g_req.len / 1024), (unsigned)(g_req.expected / 1024)); last = pct; }
        }
    }
    if (g_req.state == HTTP_FAILED) {
        if (last_try) say("E: Failed to fetch %s  %s\n", url, g_req.err);
        else say("W: %s: %s; trying again\n", url, g_req.err);
        http_free(&g_req);
        return 1;
    }
    if (g_req.status != 200 && !(g_req.status == 206 && g_req.streamed)) {     /* 206: a resumed download, completed */
        int busy = g_req.status >= 500 || g_req.status == 429 || g_req.status == 408;
        if (!busy || last_try) say("E: Failed to fetch %s  %d %s\n", url, g_req.status, g_req.status == 404 ? "Not Found" : "error");
        else say("W: %s: server answered %d; trying again\n", url, g_req.status);
        http_free(&g_req);
        return busy ? 1 : -1;
    }
    return 0;
}

/* Networks drop connections now and then (a mirror refuses one, Wi-Fi
 * blips): try up to 4 times, waiting a little longer each time, before an
 * install of 100+ packages is given up for one failed file. */
static int fetch(const char *url, int show_progress);

/* Downloads into a file (any size: it streams to disk and resumes). */
static int fetch_to(const char *url, const char *path, int show_progress)
{
    snprintf(g_fetch_to, sizeof(g_fetch_to), "%s", path);
    int rc = fetch(url, show_progress);
    g_fetch_to[0] = 0;
    http_free(&g_req);
    return rc;
}

/* SHA-256 of a file, read in pieces. 0 ok. */
static int file_sha256_hex(const char *path, char hex[65], uint64_t *size)
{
    int fd = vfs_open(path, VFS_FLAG_READ);
    if (fd < 0) return -1;
    static uint8_t piece[65536];
    hash_ctx_t c;
    hash_init(&c, HASH_SHA256);
    uint64_t total = 0;
    int n;
    while ((n = vfs_read(fd, piece, sizeof(piece))) > 0) { hash_update(&c, piece, (size_t)n); total += (uint64_t)n; }
    vfs_close(fd);
    if (n < 0) return -1;
    uint8_t d[32];
    hash_final(&c, d);
    for (int k = 0; k < 32; k++) snprintf(hex + k * 2, 3, "%02x", d[k]);
    *size = total;
    return 0;
}

/* A whole file in one buffer (big_alloc'd, len + 1). */
static uint8_t *file_load(const char *path, size_t *len)
{
    long size = vfs_size(path);
    if (size < 0) return NULL;
    uint8_t *b = (uint8_t *)big_alloc((size_t)size + 1);
    if (!b) return NULL;
    int fd = vfs_open(path, VFS_FLAG_READ);
    size_t got = 0;
    int n = 0;
    while (fd >= 0 && got < (size_t)size && (n = vfs_read(fd, b + got, (size_t)size - got)) > 0) got += (size_t)n;
    if (fd >= 0) vfs_close(fd);
    if (got != (size_t)size) { big_free(b, (size_t)size + 1); return NULL; }
    b[got] = 0;
    *len = got;
    return b;
}

static int fetch(const char *url, int show_progress)
{
    for (int attempt = 0; attempt < 4; attempt++) {
        int rc = fetch_once(url, show_progress, attempt == 3);
        if (rc <= 0) return rc;
        kthread_sleep(100 * (attempt + 1) * (attempt + 1));     /* 1 s, 4 s, 9 s */
    }
    return -1;
}

/* Packages -> one line per package:
 * name \t version \t arch \t pre-depends \t depends \t provides \t filename \t size \t sha256 \t installed-size \t description \t section */
enum { F_NAME, F_VER, F_ARCH, F_PREDEP, F_DEP, F_PROV, F_FILE, F_SIZE, F_SHA, F_ISIZE, F_DESC, F_SECT, F_COUNT };
static const char *const g_idx_keys[F_COUNT] = { "Package", "Version", "Architecture", "Pre-Depends", "Depends", "Provides", "Filename",
                                                 "Size", "SHA256", "Installed-Size", "Description", "Section" };

typedef struct {
    char *out;
    size_t len, cap;
    char line[32768];
    size_t ll;
    char fld[F_COUNT][4096];
    int have, count, fail;
    uint64_t in_bytes;
} idxb_t;

static void idx_emit(idxb_t *b)
{
    if (!b->have || !b->fld[F_NAME][0]) { b->have = 0; return; }
    size_t need = 0;
    for (int i = 0; i < F_COUNT; i++) need += strlen(b->fld[i]) + 1;
    if (b->len + need + 1 > b->cap) {
        size_t nc = b->cap * 2;
        while (nc < b->len + need + 1) nc *= 2;
        char *n = (char *)big_alloc(nc);
        if (!n) { b->fail = 1; return; }
        memcpy(n, b->out, b->len);
        big_free(b->out, b->cap);
        b->out = n;
        b->cap = nc;
    }
    for (int i = 0; i < F_COUNT; i++) {
        size_t l = strlen(b->fld[i]);
        for (size_t k = 0; k < l; k++) if (b->fld[i][k] == '\t') b->fld[i][k] = ' ';
        memcpy(b->out + b->len, b->fld[i], l);
        b->len += l;
        b->out[b->len++] = i == F_COUNT - 1 ? '\n' : '\t';
        b->fld[i][0] = 0;
    }
    b->count++;
    b->have = 0;
}

static void idx_line(idxb_t *b)
{
    b->line[b->ll] = 0;
    if (!b->ll) { idx_emit(b); return; }
    if (b->line[0] == ' ' || b->line[0] == '\t') return;   /* continuation (long description) */
    char *colon = strchr(b->line, ':');
    if (!colon) return;
    *colon = 0;
    for (int i = 0; i < F_COUNT; i++)
        if (!strcmp(b->line, g_idx_keys[i])) {
            const char *v = colon + 1;
            while (*v == ' ') v++;
            snprintf(b->fld[i], sizeof(b->fld[i]), "%s", v);
            if (i == F_FILE && !strncmp(b->fld[i], "pool/", 5)) memmove(b->fld[i], b->fld[i] + 5, strlen(b->fld[i]) - 4);
            if (i == F_DESC && strlen(b->fld[i]) > 90) b->fld[i][90] = 0;
            b->have = 1;
            break;
        }
}

static int idx_feed(void *ctx, const uint8_t *p, size_t n)
{
    idxb_t *b = (idxb_t *)ctx;
    b->in_bytes += n;
    for (size_t i = 0; i < n; i++) {
        if (p[i] == '\n') { idx_line(b); b->ll = 0; }
        else if (b->ll + 1 < sizeof(b->line)) b->line[b->ll++] = (char)p[i];
    }
    return b->fail;
}

/* gzip in memory -> a new buffer (big_alloc'd, *out_len + 1). */
static uint8_t *gunzip_buf(const uint8_t *g, size_t len, size_t *out_len, char *err, size_t en)
{
    if (len < 18 || g[0] != 0x1F || g[1] != 0x8B || g[2] != 8) { snprintf(err, en, "damaged gzip data"); return NULL; }
    size_t p = 10;
    uint8_t fl = g[3];
    if (fl & 4) p += 2 + (size_t)(g[p] | g[p + 1] << 8);
    if (fl & 8) { while (p < len && g[p]) p++; p++; }
    if (fl & 16) { while (p < len && g[p]) p++; p++; }
    if (fl & 2) p += 2;
    size_t isize = (size_t)(g[len - 4] | g[len - 3] << 8 | g[len - 2] << 16 | (uint32_t)g[len - 1] << 24);
    uint8_t *out = (uint8_t *)big_alloc(isize + 1);
    if (!out) { snprintf(err, en, "out of memory"); return NULL; }
    size_t got = 0;
    if (p >= len || inflate_raw(g + p, len - 8 - p, out, isize, &got) || got != isize ||
        xz_crc32(out, isize, 0) != (uint32_t)(g[len - 8] | g[len - 7] << 8 | g[len - 6] << 16 | (uint32_t)g[len - 5] << 24)) {
        big_free(out, isize + 1);
        snprintf(err, en, "damaged gzip data");
        return NULL;
    }
    *out_len = isize;
    return out;
}

/* The SHA256 line for `name` (e.g. "main/binary-amd64/Packages.xz") in a
 * Release file. 1 found. */
static int release_sha(const char *rel, const char *name, char sha[65], uint64_t *size)
{
    char key[200];
    snprintf(key, sizeof(key), " %s", name);
    const char *sec = strstr(rel, "\nSHA256:");
    for (const char *p = sec; p && *p;) {
        const char *eol = strchr(p + 1, '\n');
        if (!eol) eol = p + 1 + strlen(p + 1);
        const char *line = p + 1;
        if (line[0] != ' ' && line != sec + 1) break;           /* end of the SHA256 section */
        size_t kl = strlen(key);
        if ((size_t)(eol - line) > kl && !strncmp(eol - kl, key, kl) && eol - line > 66) {
            memcpy(sha, line + 1, 64);
            sha[64] = 0;
            *size = dec(line + 66);
            return 1;
        }
        if (!*eol) break;
        p = eol;
    }
    return 0;
}

static int apt_update(void)
{
    static src_t src[APT_SOURCES_MAX];
    int ns = sources(src, APT_SOURCES_MAX);
    if (!ns) { say("E: no sources in /etc/apt/sources.list (Settings > Update > Software sources, or a line like: deb https://deb.debian.org/debian bookworm main)\n"); return 1; }
    int total = 0, failed = 0;
    uint64_t fetched = 0;
    /* one Release file per repository and suite, shared by its components */
    static char *rel_text;
    static size_t rel_cap;
    char rel_for[260] = "";
    int rel_ok = 0, not_auto = 0;
    for (int i = 0; i < ns; i++) {
        char url[400], ln[300];
        list_name(&src[i], ln, sizeof(ln));
        /* InRelease lists the SHA-256 of every index: an unchanged index is
         * not downloaded again, and a changed one is checked against it */
        char want_sha[65] = "", rel[400], which[96] = "", this_rel[260];
        uint64_t want_size = 0;
        snprintf(this_rel, sizeof(this_rel), "%s %s", src[i].uri, src[i].suite);
        if (strcmp(this_rel, rel_for)) {
            snprintf(rel_for, sizeof(rel_for), "%s", this_rel);
            rel_ok = 0;
            snprintf(rel, sizeof(rel), "%s/dists/%s/InRelease", src[i].uri, src[i].suite);
            say("Get:%d %s %s InRelease\n", i + 1, src[i].uri, src[i].suite);
            int r = fetch(rel, 0);
            if (r) {                                    /* some repositories have only Release */
                snprintf(rel, sizeof(rel), "%s/dists/%s/Release", src[i].uri, src[i].suite);
                r = fetch(rel, 0);
            }
            if (!r) {
                fetched += g_req.len;
                if (g_req.len + 1 > rel_cap) {
                    if (rel_text) big_free(rel_text, rel_cap);
                    rel_cap = g_req.len + 1;
                    rel_text = (char *)big_alloc(rel_cap);
                }
                if (rel_text) {
                    memcpy(rel_text, g_req.data, g_req.len);
                    rel_text[g_req.len] = 0;
                    rel_ok = 1;
                    /* backports: used only for what the other repositories do not have, as apt does */
                    not_auto = strstr(rel_text, "\nNotAutomatic: yes") != NULL;
                }
                http_free(&g_req);
            }
        }
        if (!rel_ok) { failed++; continue; }
        /* the index: Packages.xz, else Packages.gz, else plain Packages */
        static const char *const kinds[] = { "Packages.xz", "Packages.gz", "Packages" };
        int kind = -1;
        for (int k = 0; k < 3 && kind < 0; k++) {
            snprintf(which, sizeof(which), "%s/binary-amd64/%s", src[i].comp, kinds[k]);
            if (release_sha(rel_text, which, want_sha, &want_size)) kind = k;
        }
        if (kind < 0) { say("E: %s/dists/%s has no %s/binary-amd64 package list (check the software sources)\n", src[i].uri, src[i].suite, src[i].comp); failed++; continue; }
        {   /* the saved index records the hash it was built from */
            char head[512];
            int hn = vfs_read_file(ln, head, sizeof(head));
            if (hn > 0) {
                char *e = strchr(head, '\n');
                if (e) *e = 0;
                const char *h = strstr(head, want_sha);
                if (h && !strncmp(head, "#source\t", 8)) {
                    const char *cnt = strrchr(head, '\t');
                    say("Hit:%d %s %s/%s amd64 Packages (unchanged)\n", i + 1, src[i].uri, src[i].suite, src[i].comp);
                    total += (int)dec(cnt + 1);
                    continue;
                }
            }
        }
        snprintf(url, sizeof(url), "%s/dists/%s/%s", src[i].uri, src[i].suite, which);
        char sz[24];
        human(want_size, sz, sizeof(sz));
        say("Get:%d %s %s/%s amd64 Packages [%s]\n", i + 1, src[i].uri, src[i].suite, src[i].comp, sz);
        if (fetch(url, 1)) { failed++; continue; }
        fetched += g_req.len;
        {
            uint8_t d[32];
            char hex[65];
            hash_once(HASH_SHA256, g_req.data, g_req.len, d);
            for (int k = 0; k < 32; k++) snprintf(hex + k * 2, 3, "%02x", d[k]);
            if (strcmp(hex, want_sha) || g_req.len != want_size) {
                say("E: Failed to fetch %s  Hash Sum mismatch\n", url);
                http_free(&g_req);
                failed++;
                continue;
            }
        }
        say("Reading package lists (decompressing %u kB) ...\n", (unsigned)(g_req.len / 1024));
        static idxb_t b;
        memset(&b, 0, sizeof(b));
        b.cap = 4u << 20;
        b.out = (char *)big_alloc(b.cap);
        if (!b.out) { say("E: out of memory\n"); http_free(&g_req); return 1; }
        /* header: #source uri suite comp flags sha256 count (count filled in below);
         * flags "na" = NotAutomatic (backports) */
        b.len = (size_t)snprintf(b.out, b.cap, "#source\t%s\t%s\t%s\t%s\t%s\t%10u\n", src[i].uri, src[i].suite, src[i].comp,
                                 not_auto ? "na" : "-", want_sha, 0u);
        char err[128] = "";
        int rc;
        if (kind == 0) rc = xz_decode(g_req.data, g_req.len, idx_feed, &b, xz_alloc, xz_release, err, sizeof(err));
        else if (kind == 1) {
            size_t pl = 0;
            uint8_t *plain = gunzip_buf(g_req.data, g_req.len, &pl, err, sizeof(err));
            rc = plain ? idx_feed(&b, plain, pl) : -1;
            if (plain) big_free(plain, pl + 1);
        } else rc = idx_feed(&b, g_req.data, g_req.len);
        http_free(&g_req);
        if (!rc) { b.ll = 0; idx_emit(&b); }
        if (rc || b.fail) { say("E: the package list from %s is damaged: %s\n", src[i].uri, b.fail ? "out of memory" : err); big_free(b.out, b.cap); failed++; continue; }
        {
            char cnt[16];
            snprintf(cnt, sizeof(cnt), "%10u", (unsigned)b.count);
            char *nl = memchr(b.out, '\n', b.len);
            if (nl) memcpy(nl - 10, cnt, 10);
        }
        if (vfs_write_file(ln, b.out, b.len) != 0) { say("E: could not save the package list (disk full?)\n"); big_free(b.out, b.cap); failed++; continue; }
        big_free(b.out, b.cap);
        total += b.count;
    }
    /* lists of repositories that were removed from the sources go too, as with apt */
    {
        static char listing[16384];
        vfs_list(APT_LISTS, listing, sizeof(listing));
        for (char *p = listing; *p;) {
            char *eol = strchr(p, '\n');
            if (!eol) eol = p + strlen(p);
            char *full = strchr(p, '/');
            if (full && full < eol && eol - full > 4 && !strncmp(eol - 4, ".idx", 4)) {
                char fp[300], ln[300];
                snprintf(fp, sizeof(fp), "%.*s", (int)(eol - full), full);
                int keep = 0;
                for (int i = 0; i < ns && !keep; i++) { list_name(&src[i], ln, sizeof(ln)); keep = !strcmp(ln, fp); }
                if (!keep) vfs_delete(fp);
            }
            p = *eol ? eol + 1 : eol;
        }
    }
    char h[32];
    human(fetched, h, sizeof(h));
    say("Fetched %s\n", h);
    if (total) say("Reading package lists... Done\n%d packages available.\n", total);
    return failed ? 1 : 0;
}

/* The loaded index: all .idx files, with a hash from name to record. */
static char *g_idx;
static size_t g_idx_len;
static uint32_t *g_idx_hash;          /* offset + 1 */
#define IDX_HASH 262144
typedef struct { const char *f[F_COUNT]; size_t l[F_COUNT]; char uri[200]; } rec_t;
static struct { size_t off; char uri[200]; int low; } g_src[APT_SOURCES_MAX];
static int g_nsrc;

/* 1 if the record at `off` comes from a NotAutomatic (backports) source. */
static int src_low(size_t off)
{
    int low = 0;
    for (int i = 0; i < g_nsrc; i++) if (g_src[i].off <= off) low = g_src[i].low;
    return low;
}

static uint32_t name_hash(const char *s, size_t n)
{
    uint32_t h = 2166136261u;
    for (size_t i = 0; i < n; i++) h = (h ^ (uint8_t)s[i]) * 16777619u;
    return h & (IDX_HASH - 1);
}

static int idx_load(void)
{
    if (g_idx) return 0;
    static char listing[8192];
    vfs_list(APT_LISTS, listing, sizeof(listing));
    size_t total = 0;
    for (char *p = listing; *p;) {
        char *eol = strchr(p, '\n');
        if (!eol) eol = p + strlen(p);
        char *full = strchr(p, '/');
        if (full && full < eol && eol - full > 4 && !strncmp(eol - 4, ".idx", 4)) {
            char fp[300];
            snprintf(fp, sizeof(fp), "%.*s", (int)(eol - full), full);
            long s = vfs_size(fp);
            if (s > 0) total += (size_t)s + 1;
        }
        p = *eol ? eol + 1 : eol;
    }
    if (!total) return -1;
    g_idx = (char *)big_alloc(total + 1);
    g_idx_hash = (uint32_t *)big_alloc(IDX_HASH * sizeof(uint32_t));
    if (!g_idx || !g_idx_hash) return -1;
    memset(g_idx_hash, 0, IDX_HASH * sizeof(uint32_t));
    g_idx_len = 0;
    for (char *p = listing; *p;) {
        char *eol = strchr(p, '\n');
        if (!eol) eol = p + strlen(p);
        char *full = strchr(p, '/');
        if (full && full < eol && eol - full > 4 && !strncmp(eol - 4, ".idx", 4)) {
            char fp[300];
            snprintf(fp, sizeof(fp), "%.*s", (int)(eol - full), full);
            int n = vfs_read_file(fp, g_idx + g_idx_len, total + 1 - g_idx_len);
            if (n > 0) { g_idx_len += (size_t)n; if (g_idx[g_idx_len - 1] != '\n') g_idx[g_idx_len++] = '\n'; }
        }
        p = *eol ? eol + 1 : eol;
    }
    g_idx[g_idx_len] = 0;
    /* hash names (the newest version wins); note where each source starts */
    g_nsrc = 0;
    for (size_t o = 0; o < g_idx_len;) {
        const char *line = g_idx + o;
        const char *tab = strchr(line, '\t'), *eol = strchr(line, '\n');
        if (!eol) break;
        if (!strncmp(line, "#source\t", 8) && g_nsrc < APT_SOURCES_MAX) {
            const char *u = line + 8, *t = strchr(u, '\t');
            g_src[g_nsrc].off = o;
            snprintf(g_src[g_nsrc].uri, sizeof(g_src[0].uri), "%.*s", (int)((t && t < eol ? t : eol) - u), u);
            /* uri suite comp FLAGS sha count: "na" = NotAutomatic (older lists have no flags field) */
            const char *f = t;
            for (int k = 0; k < 2 && f && f < eol; k++) f = strchr(f + 1, '\t');
            g_src[g_nsrc].low = f && f < eol && !strncmp(f + 1, "na\t", 3);
            g_nsrc++;
        }
        if (line[0] != '#' && tab && tab < eol) {
            uint32_t h = name_hash(line, (size_t)(tab - line));
            for (uint32_t k = h;; k = (k + 1) & (IDX_HASH - 1)) {
                if (!g_idx_hash[k]) { g_idx_hash[k] = (uint32_t)o + 1; break; }
                const char *other = g_idx + g_idx_hash[k] - 1;
                if (!strncmp(other, line, (size_t)(tab - line) + 1)) {
                    /* same name twice: keep the newer version */
                    const char *ov = strchr(other, '\t') + 1, *nv = tab + 1;
                    char a[64], b[64];
                    snprintf(a, sizeof(a), "%.*s", (int)(strchr(ov, '\t') - ov), ov);
                    snprintf(b, sizeof(b), "%.*s", (int)(strchr(nv, '\t') - nv), nv);
                    /* a backports version only when no normal repository has the package */
                    int old_low = src_low(g_idx_hash[k] - 1), new_low = g_nsrc ? g_src[g_nsrc - 1].low : 0;
                    if (old_low != new_low) { if (old_low) g_idx_hash[k] = (uint32_t)o + 1; }
                    else if (dpkg_vercmp(b, a) > 0) g_idx_hash[k] = (uint32_t)o + 1;
                    break;
                }
            }
        }
        o = (size_t)(eol - g_idx) + 1;
    }
    return 0;
}

static void rec_split(size_t off, rec_t *r)
{
    const char *p = g_idx + off;
    for (int i = 0; i < F_COUNT; i++) {
        const char *e = p;
        while (*e && *e != '\t' && *e != '\n') e++;
        r->f[i] = p;
        r->l[i] = (size_t)(e - p);
        p = *e == '\t' ? e + 1 : e;
    }
    /* the source this record came from */
    r->uri[0] = 0;
    for (int i = 0; i < g_nsrc; i++) if (g_src[i].off <= off) snprintf(r->uri, sizeof(r->uri), "%s", g_src[i].uri);
}

static int rec_find(const char *name, rec_t *r)
{
    if (!g_idx) return 0;
    size_t nl = strlen(name);
    for (uint32_t k = name_hash(name, nl);; k = (k + 1) & (IDX_HASH - 1)) {
        if (!g_idx_hash[k]) return 0;
        const char *line = g_idx + g_idx_hash[k] - 1;
        if (!strncmp(line, name, nl) && line[nl] == '\t') { rec_split(g_idx_hash[k] - 1, r); return 1; }
    }
}

static void fcopy(const rec_t *r, int f, char *out, size_t n) { snprintf(out, n, "%.*s", (int)r->l[f], r->f[f]); }

/* First package that provides `name`. */
static int rec_provider(const char *name, rec_t *r)
{
    size_t nl = strlen(name);
    for (size_t o = 0; o < g_idx_len;) {
        const char *eol = strchr(g_idx + o, '\n');
        if (!eol) break;
        if (g_idx[o] != '#') {
            rec_t t;
            rec_split(o, &t);
            for (size_t i = 0; i + nl <= t.l[F_PROV]; i++)
                if (!strncmp(t.f[F_PROV] + i, name, nl) && (i == 0 || t.f[F_PROV][i - 1] == ' ') &&
                    (i + nl == t.l[F_PROV] || t.f[F_PROV][i + nl] == ',' || t.f[F_PROV][i + nl] == ' ')) { *r = t; return 1; }
        }
        o = (size_t)(eol - g_idx) + 1;
    }
    return 0;
}

/* ---- apt: resolving and installing --------------------------------------------------------------- */
#define PLAN_MAX 512
typedef struct { rec_t r; char name[96]; int requested; } plan_t;
static plan_t g_plan[PLAN_MAX];
static int g_nplan;
static char g_visiting[PLAN_MAX][96];
static int g_nvisit;
static int g_reinstall;                     /* apt reinstall / install --reinstall: fetch the named ones again */

static int planned(const char *name)
{
    for (int i = 0; i < g_nplan; i++) if (!strcmp(g_plan[i].name, name)) return 1;
    for (int i = 0; i < g_nvisit; i++) if (!strcmp(g_visiting[i], name)) return 1;
    return 0;
}

static int plan_provides(const char *name)
{
    for (int i = 0; i < g_nplan; i++) {
        const rec_t *r = &g_plan[i].r;
        size_t nl = strlen(name);
        for (size_t k = 0; k + nl <= r->l[F_PROV]; k++)
            if (!strncmp(r->f[F_PROV] + k, name, nl) && (k == 0 || r->f[F_PROV][k - 1] == ' ') &&
                (k + nl == r->l[F_PROV] || r->f[F_PROV][k + nl] == ',' || r->f[F_PROV][k + nl] == ' ')) return 1;
    }
    return 0;
}

static int resolve(const char *name, const dep_t *want, int requested, int upgrade, int depth, char *why, size_t wn)
{
    if (depth > 40) { snprintf(why, wn, "dependencies nest too deeply at %s", name); return -1; }
    inst_t *in = inst_find(name);
    if (in && !requested && (!want || ver_ok(in->ver, want->op, want->ver))) return 0;
    if (planned(name)) return 0;
    rec_t r;
    if (!rec_find(name, &r)) {
        if (!want || !want->op[0]) {
            if (inst_provides(name) || plan_provides(name)) return 0;
            if (rec_provider(name, &r)) {
                char pn[96];
                fcopy(&r, F_NAME, pn, sizeof(pn));
                return resolve(pn, NULL, requested, upgrade, depth + 1, why, wn);
            }
        }
        snprintf(why, wn, requested ? "Unable to locate package %s" : "%s is not available (needed by another package)", name);
        return -1;
    }
    char ver[64];
    fcopy(&r, F_VER, ver, sizeof(ver));
    if (in && requested && !upgrade && !g_reinstall && !dpkg_vercmp(in->ver, ver)) return 0;          /* already newest */
    if (in && !(g_reinstall && requested) && dpkg_vercmp(in->ver, ver) >= 0 && (!want || ver_ok(in->ver, want->op, want->ver))) return 0;
    if (want && !ver_ok(ver, want->op, want->ver)) {
        snprintf(why, wn, "%s %s is available, but %s %s is needed", name, ver, want->op, want->ver);
        return -1;
    }
    if (g_nvisit >= PLAN_MAX || g_nplan >= PLAN_MAX) { snprintf(why, wn, "too many packages"); return -1; }
    snprintf(g_visiting[g_nvisit++], 96, "%s", name);
    /* One buffer per recursion depth: the dependency list being walked must
     * survive the recursive calls for its members (a single static buffer
     * was overwritten by the child's list, and the parent then parsed the
     * leftovers: "dpkg depends on .4)"). Static, not on the process stack. */
    static char deps_at[42][8192];
    static dep_t alts_at[42][8];
    char *deps = deps_at[depth];
    dep_t *alts = alts_at[depth];
    for (int f = F_PREDEP; f <= F_DEP; f++) {
        snprintf(deps, sizeof(deps_at[0]), "%.*s", (int)r.l[f], r.f[f]);
        const char *p = deps, *end = deps + strlen(deps);
        while (p < end) {
            int na = 0;
            for (;;) {
                dep_t d;
                p = parse_dep(p, end, &d);
                if (na < 8) alts[na++] = d;
                if (d.alt && p < end) continue;
                break;
            }
            int ok = 0;
            for (int a = 0; a < na && !ok; a++) {
                inst_t *i = inst_find(alts[a].name);
                if ((i && ver_ok(i->ver, alts[a].op, alts[a].ver)) || planned(alts[a].name) ||
                    (!alts[a].op[0] && (inst_provides(alts[a].name) || plan_provides(alts[a].name)))) ok = 1;
            }
            for (int a = 0; a < na && !ok; a++) {
                if (!alts[a].name[0]) { ok = 1; break; }
                char sub[160];
                if (resolve(alts[a].name, &alts[a], 0, 0, depth + 1, sub, sizeof(sub)) == 0) ok = 1;
                else if (a == na - 1) { snprintf(why, wn, "%s depends on %s: %s", name, alts[0].name, sub); g_nvisit--; return -1; }
            }
        }
    }
    g_nvisit--;
    plan_t *pl = &g_plan[g_nplan++];
    pl->r = r;
    snprintf(pl->name, sizeof(pl->name), "%s", name);
    pl->requested = requested;
    return 0;
}

static int ask_yes(int assume_yes)
{
    if (assume_yes) return 1;
    say("Do you want to continue? [Y/n] ");
    char line[16];
    int n = user_stdin_read(line, sizeof(line) - 1);
    if (n <= 0) { say("\nAbort (no answer; use -y to answer yes automatically).\n"); return 0; }
    line[n] = 0;
    return line[0] == '\n' || line[0] == 'y' || line[0] == 'Y';
}

static int apt_install(int nnames, char **names, int assume_yes, int upgrade_all)
{
    if (idx_load()) { say("E: no package lists yet. Run: apt update\n"); return 1; }
    say("Reading package lists... Done\nBuilding dependency tree... Done\n");
    ensure_provided();
    status_load();
    g_nplan = 0;
    g_nvisit = 0;
    char why[256];
    int bad = 0;
    /* Debian's Essential tools: every package's setup scripts assume them
     * (sh, coreutils, sed, grep, update-alternatives and dpkg-maintscript-
     * helper from the real dpkg, perl-base for debconf ...). Installed the
     * first time a transaction finds them missing. base-files and
     * base-passwd are left out: they would replace Kryzen's /etc files. */
    {
        static const char *const essential[] = {
            "dash", "bash", "coreutils", "sed", "grep", "debianutils", "dpkg", "perl-base", "libc-bin",
            "findutils", "diffutils", "gzip", "tar", "init-system-helpers", "hostname",
        };
        int added = 0;
        for (size_t i = 0; i < sizeof(essential) / sizeof(essential[0]); i++) {
            if (inst_find(essential[i]) || planned(essential[i])) continue;
            if (!resolve(essential[i], NULL, 0, 0, 0, why, sizeof(why))) added++;
        }
        if (added) say("Also installing Debian's base tools, which package setup scripts need (once).\n");
    }
    if (upgrade_all) {
        for (int i = 0; i < g_ninst; i++) {
            rec_t r;
            char v[64];
            if (!rec_find(g_inst[i].name, &r)) continue;
            fcopy(&r, F_VER, v, sizeof(v));
            if (dpkg_vercmp(v, g_inst[i].ver) > 0 && resolve(g_inst[i].name, NULL, 1, 1, 0, why, sizeof(why))) { say("E: %s\n", why); bad = 1; }
        }
    }
    for (int i = 0; i < nnames; i++) {
        char nm[96];
        snprintf(nm, sizeof(nm), "%s", names[i]);
        char *colon = strchr(nm, ':');
        if (colon) *colon = 0;                              /* name:amd64 */
        if (resolve(nm, NULL, 1, 0, 0, why, sizeof(why))) { say("E: %s\n", why); bad = 1; continue; }
        inst_t *in = inst_find(nm);
        if (in && !planned(nm)) say("%s is already the newest version (%s).\n", nm, in->ver);
    }
    if (bad) return 1;
    if (!g_nplan) { say("0 upgraded, 0 newly installed, 0 to remove.\n"); return 0; }
    uint64_t dl = 0, inst_size = 0;
    int extra = 0, upgrades = 0;
    for (int i = 0; i < g_nplan; i++) {
        char s[24], is[24];
        fcopy(&g_plan[i].r, F_SIZE, s, sizeof(s));
        fcopy(&g_plan[i].r, F_ISIZE, is, sizeof(is));
        uint64_t sz = 0, isz = 0;
        for (char *c = s; is_digit(*c); c++) sz = sz * 10 + (uint64_t)(*c - '0');
        for (char *c = is; is_digit(*c); c++) isz = isz * 10 + (uint64_t)(*c - '0');
        dl += sz;
        inst_size += isz * 1024;
        if (!g_plan[i].requested) extra++;
        if (inst_find(g_plan[i].name)) upgrades++;
    }
    if (extra) {
        say("The following additional packages will be installed:\n ");
        for (int i = 0; i < g_nplan; i++) if (!g_plan[i].requested) say(" %s", g_plan[i].name);
        say("\n");
    }
    if (g_nplan - upgrades) {
        say("The following NEW packages will be installed:\n ");
        for (int i = 0; i < g_nplan; i++) if (!inst_find(g_plan[i].name)) say(" %s", g_plan[i].name);
        say("\n");
    }
    if (upgrades) {
        say("The following packages will be upgraded:\n ");
        for (int i = 0; i < g_nplan; i++) if (inst_find(g_plan[i].name)) say(" %s", g_plan[i].name);
        say("\n");
    }
    char a[24], b[24];
    human(dl, a, sizeof(a));
    human(inst_size, b, sizeof(b));
    say("%d upgraded, %d newly installed, 0 to remove.\nNeed to get %s of archives.\nAfter this operation, %s of additional disk space will be used.\n",
        upgrades, g_nplan - upgrades, a, b);
    if ((extra || upgrade_all) && !ask_yes(assume_yes)) return 1;

    /* download everything first, like apt: into /var/cache/apt/archives,
     * checked against the index, so no package is ever held in memory
     * until it is unpacked (one at a time) */
    static char debs[PLAN_MAX][160];
    int rc = 0;
    vfs_mkdir(LXR "/var/cache/apt");
    vfs_mkdir(LXR "/var/cache/apt/archives");
    for (int i = 0; i < g_nplan; i++) {
        rec_t *r = &g_plan[i].r;
        char file[300], url[600], ver[64], s[24];
        fcopy(r, F_FILE, file, sizeof(file));
        fcopy(r, F_VER, ver, sizeof(ver));
        fcopy(r, F_SIZE, s, sizeof(s));
        snprintf(url, sizeof(url), "%s/pool/%s", r->uri, file);
        const char *leaf = strrchr(file, '/');
        snprintf(debs[i], sizeof(debs[i]), LXR "/var/cache/apt/archives/%s", leaf ? leaf + 1 : file);
        /* integrity: size and SHA-256 from the index */
        char sha[80], hex[65];
        uint64_t got = 0;
        fcopy(r, F_SHA, sha, sizeof(sha));
        human((uint64_t)dec(s), a, sizeof(a));
        if (vfs_exists(debs[i]) && file_sha256_hex(debs[i], hex, &got) == 0 && got == dec(s) && (!sha[0] || !strcmp(sha, hex))) {
            say("Hit:%d %s %s amd64 %s [%s, already downloaded]\n", i + 1, r->uri, g_plan[i].name, ver, a);
            continue;
        }
        say("Get:%d %s %s amd64 %s [%s]\n", i + 1, r->uri, g_plan[i].name, ver, a);
        if (fetch_to(url, debs[i], 1)) { rc = 1; break; }
        if (file_sha256_hex(debs[i], hex, &got) != 0 || got != dec(s) || (sha[0] && strcmp(sha, hex))) {
            say("E: Failed to fetch %s  Hash Sum mismatch\n   Expected SHA256 %s, got %s\n", url, sha, hex);
            vfs_delete(debs[i]);
            rc = 1;
            break;
        }
    }
    if (!rc) {
        human(dl, a, sizeof(a));
        say("Fetched %s\n", a);
        g_npending = 0;
        for (int i = 0; i < g_nplan && !rc; i++) {
            char got[96];
            size_t len = 0;
            uint8_t *deb = file_load(debs[i], &len);
            if (!deb) { say("E: could not read %s\n", debs[i]); rc = 1; break; }
            if (dpkg_install_buf(deb, len, 0, got, sizeof(got))) rc = 1;
            big_free(deb, len + 1);
            if (!rc && !apt_keep_debs()) vfs_delete(debs[i]);   /* installed: apt does not keep it (unless asked to) */
        }
        /* everything unpacked: now each package's postinst, dependencies first */
        if (g_npending && configure_pending()) rc = 1;
        if (!rc && configure_legacy()) rc = 1;
    }
    for (int i = 0; i < g_nplan; i++) debs[i][0] = 0;
    return rc;
}

static int apt_remove(int nnames, char **names, int assume_yes, int purge)
{
    status_load();
    static char victims[PLAN_MAX][96];
    int nv = 0;
    for (int i = 0; i < nnames; i++) {
        if (!inst_find(names[i])) { say("Package '%s' is not installed, so not removed\n", names[i]); continue; }
        if (nv < PLAN_MAX) snprintf(victims[nv++], 96, "%s", names[i]);
    }
    if (!nv) { say("0 upgraded, 0 newly installed, 0 to remove.\n"); return 0; }
    /* everything installed that (transitively) depends on them goes too */
    static char deps[8192];
    int requested = nv;
    for (int changed = 1; changed && nv < PLAN_MAX;) {
        changed = 0;
        for (int i = 0; i < g_ninst && nv < PLAN_MAX; i++) {
            int already = 0;
            for (int v = 0; v < nv; v++) if (!strcmp(victims[v], g_inst[i].name)) already = 1;
            if (already) continue;
            int hit = 0;
            for (int k = 0; k < 2 && !hit; k++) {
                if (!field(g_inst[i].stanza, g_inst[i].len, k ? "Depends" : "Pre-Depends", deps, sizeof(deps))) continue;
                const char *p = deps, *end = deps + strlen(deps);
                while (p < end && !hit) {
                    /* a group is broken only if every alternative is going away */
                    int all_gone = 1, any = 0;
                    for (;;) {
                        dep_t d;
                        p = parse_dep(p, end, &d);
                        any = 1;
                        int gone = 0;
                        for (int v = 0; v < nv; v++) if (!strcmp(victims[v], d.name)) gone = 1;
                        if (!gone) all_gone = 0;
                        if (d.alt && p < end) continue;
                        break;
                    }
                    if (any && all_gone) hit = 1;
                }
            }
            if (hit) { snprintf(victims[nv++], 96, "%s", g_inst[i].name); changed = 1; }
        }
    }
    say("Reading package lists... Done\nBuilding dependency tree... Done\nThe following packages will be REMOVED:\n ");
    for (int v = 0; v < nv; v++) say(" %s%s", victims[v], purge ? "*" : "");
    say("\n0 upgraded, 0 newly installed, %d to remove.\n", nv);
    if (nv > requested && !ask_yes(assume_yes)) return 1;
    int rc = 0;
    for (int v = nv - 1; v >= 0; v--) if (dpkg_remove(victims[v], purge, 1)) rc = 1;
    return rc;
}

static int cmd_apt(int argc, char **argv)
{
    const char *op = NULL;
    int yes = 0, installed = 0, upgradable = 0;
    static char *names[64];
    int nn = 0;
    for (int i = 1; i < argc; i++) {
        if (!strcmp(argv[i], "-y") || !strcmp(argv[i], "--yes") || !strcmp(argv[i], "--assume-yes")) yes = 1;
        else if (!strcmp(argv[i], "--reinstall")) g_reinstall = 1;
        else if (!strcmp(argv[i], "--installed")) installed = 1;
        else if (!strcmp(argv[i], "--upgradable")) upgradable = 1;
        else if (argv[i][0] == '-') continue;
        else if (!op) op = argv[i];
        else if (nn < 64) names[nn++] = argv[i];
    }
    if (!op) {
        say("apt 2.6 (Kryzen OS Linux layer)\nUsage: apt [options] command\n\n"
            "  update      download the package lists\n  install     install packages (and what they depend on)\n"
            "  remove      remove packages\n  purge       remove packages and their configuration\n"
            "  upgrade     upgrade installed packages\n  search      search package names and descriptions\n"
            "  show        show package details\n  list        list packages (--installed, --upgradable)\n"
            "  policy      show installed and candidate versions\n\nPrograms installed this way run from the Terminal by name, e.g. after\n'apt install hello' type: hello\n");
        return 0;
    }
    if (!strcmp(op, "update")) return apt_update();
    if (!strcmp(op, "install") || !strcmp(op, "reinstall")) {
        if (!nn) { say("E: give at least one package name, e.g. apt install hello\n"); return 1; }
        if (!strcmp(op, "reinstall")) g_reinstall = 1;
        int r = apt_install(nn, names, yes, 0);
        g_reinstall = 0;
        return r;
    }
    if (!strcmp(op, "upgrade") || !strcmp(op, "full-upgrade") || !strcmp(op, "dist-upgrade")) return apt_install(0, names, yes, 1);
    if (!strcmp(op, "remove") || !strcmp(op, "purge") || !strcmp(op, "autoremove")) {
        if (!strcmp(op, "autoremove")) { say("0 upgraded, 0 newly installed, 0 to remove.\n"); return 0; }
        if (!nn) { say("E: give at least one package name\n"); return 1; }
        return apt_remove(nn, names, yes, !strcmp(op, "purge"));
    }
    if (!strcmp(op, "clean") || !strcmp(op, "autoclean")) { say("(packages are installed straight from memory; nothing is cached)\n"); return 0; }
    if (!strcmp(op, "list") && installed) {
        status_load();
        say("Listing... Done\n");
        for (int i = 0; i < g_ninst; i++) {
            char arch[16];
            field(g_inst[i].stanza, g_inst[i].len, "Architecture", arch, sizeof(arch));
            if (nn && !glob(names[0], g_inst[i].name)) continue;
            say("%s/now %s %s [installed]\n", g_inst[i].name, g_inst[i].ver, arch);
        }
        return 0;
    }
    if (idx_load()) { say("E: no package lists yet. Run: apt update\n"); return 1; }
    status_load();
    if (!strcmp(op, "list")) {
        say("Listing... Done\n");
        int shown = 0;
        for (size_t o = 0; o < g_idx_len && shown < 200;) {
            const char *eol = strchr(g_idx + o, '\n');
            if (!eol) break;
            if (g_idx[o] != '#') {
                rec_t r;
                rec_split(o, &r);
                char nm[96], v[64], ar[16];
                fcopy(&r, F_NAME, nm, sizeof(nm));
                fcopy(&r, F_VER, v, sizeof(v));
                fcopy(&r, F_ARCH, ar, sizeof(ar));
                inst_t *in = inst_find(nm);
                int up = in && dpkg_vercmp(v, in->ver) > 0;
                if ((!upgradable || up) && (!nn || glob(names[0], nm))) {
                    say("%s %s %s%s\n", nm, v, ar, in ? (up ? " [upgradable]" : " [installed]") : "");
                    shown++;
                }
            }
            o = (size_t)(eol - g_idx) + 1;
        }
        if (!nn && !upgradable) say("(showing the first 200; give a pattern such as: apt list 'lib*ssl*')\n");
        return 0;
    }
    if (!strcmp(op, "search")) {
        if (!nn) { say("E: give a word to search for\n"); return 1; }
        int shown = 0;
        for (size_t o = 0; o < g_idx_len && shown < 100;) {
            const char *eol = strchr(g_idx + o, '\n');
            if (!eol) break;
            if (g_idx[o] != '#') {
                rec_t r;
                rec_split(o, &r);
                int all = 1;
                for (int k = 0; k < nn; k++)
                    if (!ci_contains(r.f[F_NAME], r.l[F_NAME], names[k]) && !ci_contains(r.f[F_DESC], r.l[F_DESC], names[k])) all = 0;
                if (all) {
                    char nm[96], v[64], d[100];
                    fcopy(&r, F_NAME, nm, sizeof(nm));
                    fcopy(&r, F_VER, v, sizeof(v));
                    fcopy(&r, F_DESC, d, sizeof(d));
                    say("%s/%s %s amd64%s\n  %s\n\n", nm, "stable", v, inst_find(nm) ? " [installed]" : "", d);
                    shown++;
                }
            }
            o = (size_t)(eol - g_idx) + 1;
        }
        if (shown == 100) say("(first 100 matches; add more words to narrow it down)\n");
        if (!shown) say("No packages found\n");
        return 0;
    }
    if (!strcmp(op, "show") || !strcmp(op, "policy")) {
        for (int k = 0; k < nn; k++) {
            rec_t r;
            if (!rec_find(names[k], &r)) { say("N: Unable to locate package %s\n", names[k]); continue; }
            inst_t *in = inst_find(names[k]);
            if (!strcmp(op, "policy")) {
                char v[64];
                fcopy(&r, F_VER, v, sizeof(v));
                say("%s:\n  Installed: %s\n  Candidate: %s\n", names[k], in ? in->ver : "(none)", v);
                continue;
            }
            const char *labels[F_COUNT] = { "Package", "Version", "Architecture", "Pre-Depends", "Depends", "Provides", "Filename", "Download-Size",
                                            "SHA256", "Installed-Size", "Description", "Section" };
            for (int f = 0; f < F_COUNT; f++) {
                if (!r.l[f] || f == F_SHA) continue;
                if (f == F_FILE) say("APT-Sources: %s\n", r.uri);
                else if (f == F_ISIZE) say("Installed-Size: %.*s kB\n", (int)r.l[f], r.f[f]);
                else say("%s: %.*s\n", labels[f], (int)r.l[f], r.f[f]);
            }
            say("Installed: %s\n\n", in ? in->ver : "no");
        }
        return 0;
    }
    say("E: Invalid operation %s\n", op);
    return 1;
}

/* ---- the worker process ------------------------------------------------------------------------ */
static char g_args[4096];
static char *g_argv[64];
static int g_argc;
static char g_cwd[256];
static volatile uint32_t g_worker;
static volatile uint32_t g_last_worker;
static volatile int g_last_result = -2;

static void dpkg_worker(void)
{
    const char *cmd = g_argv[0];
    int rc;
    ensure_provided();                                  /* also for the real dpkg tools scripts call */
    if (!strcmp(cmd, "dpkg") || !strcmp(cmd, "dpkg-query") || !strcmp(cmd, "dpkg-deb")) {
        if (!strcmp(cmd, "dpkg-deb") && g_argc > 1 && !strcmp(g_argv[1], "-x")) { say("dpkg-deb -x is not supported; use dpkg -i\n"); rc = 1; }
        else rc = cmd_dpkg(g_argc, g_argv, g_cwd);
    } else rc = cmd_apt(g_argc, g_argv);
    if (g_idx) { big_free(g_idx, g_idx_len + 1); g_idx = NULL; }
    if (g_idx_hash) { big_free(g_idx_hash, IDX_HASH * sizeof(uint32_t)); g_idx_hash = NULL; }
    g_last_worker = kthread_current_pid();
    g_last_result = rc ? -1 : 1;
    g_worker = 0;
    kthread_exit((uint64_t)rc);
}

/* Starts dpkg/apt/apt-get/apt-cache (argv[0]) as its own process; output
 * goes to the Terminal. Returns the PID, or 0 if one is already running. */
uint32_t dpkg_start(int argc, char **argv, const char *cwd)
{
    if (g_worker && proc_exists(g_worker)) {
        say("E: Could not get lock /var/lib/dpkg/lock-frontend. It is held by process %u (apt)\n", (unsigned)g_worker);
        return 0;
    }
    size_t o = 0;
    g_argc = 0;
    for (int i = 0; i < argc && g_argc < 63; i++) {
        size_t l = strlen(argv[i]);
        if (o + l + 1 > sizeof(g_args)) break;
        memcpy(g_args + o, argv[i], l + 1);
        g_argv[g_argc++] = g_args + o;
        o += l + 1;
    }
    g_argv[g_argc] = NULL;
    if (!strcmp(g_argv[0], "apt-get") || !strcmp(g_argv[0], "apt-cache")) g_argv[0] = (char *)"apt";
    snprintf(g_cwd, sizeof(g_cwd), "%s", cwd ? cwd : "/kryzen/data");
    uint64_t irq;
    __asm__ volatile ("pushfq; pop %0; cli" : "=r"(irq) :: "memory");
    g_worker = proc_spawn(!strcmp(g_argv[0], "apt") ? "apt" : "dpkg", dpkg_worker, PRIO_USER, 0);
    g_last_worker = g_worker;
    g_last_result = 0;
    if (irq & 0x200) __asm__ volatile ("sti");
    return g_worker;
}

static int apt_store_valid_name(const char *name)
{
    if (!name || !*name || strlen(name) >= 96) return 0;
    for (const char *p = name; *p; p++)
        if (!(is_alpha(*p) || is_digit(*p) || *p == '+' || *p == '-' || *p == '.')) return 0;
    return 1;
}

int apt_store_search(const char *query, apt_store_package_t *out, int max)
{
    if (!out || max <= 0 || !query || !*query) return 0;
    if (g_worker && proc_exists(g_worker)) return -2;
    if (idx_load()) return -1;
    status_load();
    if (max > 64) max = 64;
    static int rank[64];
    int n = 0;
    size_t qlen = strlen(query);
    for (uint32_t k = 0; k < IDX_HASH; k++) {
        if (!g_idx_hash[k]) continue;
        rec_t r;
        rec_split(g_idx_hash[k] - 1, &r);
        int name_hit = ci_contains(r.f[F_NAME], r.l[F_NAME], query);
        int desc_hit = ci_contains(r.f[F_DESC], r.l[F_DESC], query);
        if (!name_hit && !desc_hit) continue;
        int exact = r.l[F_NAME] == qlen;
        int prefix = r.l[F_NAME] >= qlen;
        for (size_t i = 0; i < qlen; i++) {
            if (i >= r.l[F_NAME] || lower(r.f[F_NAME][i]) != lower(query[i])) {
                prefix = 0;
                exact = 0;
            }
        }
        int quality = exact ? 0 : prefix ? 1 : name_hit ? 2 : 3;
        char candidate[96];
        fcopy(&r, F_NAME, candidate, sizeof(candidate));
        int pos = 0;
        while (pos < n && (rank[pos] < quality ||
               (rank[pos] == quality && strcmp(out[pos].name, candidate) < 0))) pos++;
        if (pos >= max) continue;
        if (n < max) n++;
        for (int i = n - 1; i > pos; i--) { out[i] = out[i - 1]; rank[i] = rank[i - 1]; }
        apt_store_package_t *item = &out[pos];
        memset(item, 0, sizeof(*item));
        fcopy(&r, F_NAME, item->name, sizeof(item->name));
        fcopy(&r, F_VER, item->version, sizeof(item->version));
        fcopy(&r, F_DESC, item->description, sizeof(item->description));
        item->installed = inst_find(item->name) != NULL;
        rank[pos] = quality;
    }
    return n;
}

uint32_t apt_store_start(const char *operation, const char *package)
{
    if (!user_is_admin()) return 0;
    if (g_worker && proc_exists(g_worker)) return 0;
    char *argv[5];
    int argc;
    if (operation && !strcmp(operation, "update")) {
        argv[0] = (char *)"apt";
        argv[1] = (char *)"update";
        argv[2] = NULL;
        argc = 2;
    } else if (operation && (!strcmp(operation, "install") || !strcmp(operation, "remove")) &&
               apt_store_valid_name(package)) {
        if (!idx_load()) {
            rec_t r;
            status_load();
            if (!strcmp(operation, "install") && !rec_find(package, &r)) return 0;
            if (!strcmp(operation, "remove") && !inst_find(package)) return 0;
        } else if (strcmp(operation, "remove")) return 0;
        argv[0] = (char *)"apt";
        argv[1] = (char *)operation;
        argv[2] = (char *)"-y";
        argv[3] = (char *)package;
        argv[4] = NULL;
        argc = 4;
    } else return 0;
    return dpkg_start(argc, argv, "/kryzen/data");
}

int apt_store_job_state(uint32_t pid)
{
    if (!pid) return -2;
    if (g_worker == pid && proc_exists(pid)) return 0;
    if (g_last_worker == pid) return g_last_result;
    return -2;
}

/* ---- Software sources and options (Settings > Update) ----------------------------------------
 * The same files apt and dpkg read, so a change made here and one made by
 * editing the files in the Terminal are the same thing:
 *   /etc/apt/sources.list                     Debian's own repositories
 *   /etc/apt/sources.list.d/kryzen-added.list repositories the user added
 *   /etc/apt/apt.conf.d/01kryzen-keep         APT::Keep-Downloaded-Packages
 *   /etc/dpkg/dpkg.cfg.d/excludes             leave out manuals and docs */
#define DEB_MIRROR   "https://deb.debian.org/debian"
#define DEB_SECURITY "https://deb.debian.org/debian-security"
#define DEB_CODENAME "bookworm"
#define ADDED_LIST   SOURCES_D "/kryzen-added.list"
#define KEEP_DEBS    LXR "/etc/apt/apt.conf.d/01kryzen-keep"

/* Which Debian areas and suites sources.list turns on (APT_SRC_*). */
int apt_sources_get(void)
{
    size_t l;
    char *s = read_all(SOURCES, &l);
    if (!s) return 0;
    int flags = 0;
    for (char *p = s; *p;) {
        char *eol = strchr(p, '\n');
        if (eol) *eol = 0;
        char *w[16];
        int nw = 0;
        for (char *q = p; *q && nw < 16;) {
            while (*q == ' ' || *q == '\t') q++;
            if (!*q || *q == '#') break;
            w[nw++] = q;
            if (*q == '[') { while (*q && *q != ']') q++; if (*q) q++; nw--; }
            else while (*q && *q != ' ' && *q != '\t') q++;
            if (*q) *q++ = 0;
        }
        if (nw >= 4 && !strcmp(w[0], "deb") && strstr(w[1], "deb.debian.org")) {
            const char *suite = w[2];
            if (!strcmp(suite, DEB_CODENAME)) flags |= APT_SRC_MAIN;
            else if (!strcmp(suite, DEB_CODENAME "-updates")) flags |= APT_SRC_UPDATES;
            else if (!strcmp(suite, DEB_CODENAME "-security")) flags |= APT_SRC_SECURITY;
            else if (!strcmp(suite, DEB_CODENAME "-backports")) flags |= APT_SRC_BACKPORTS;
            for (int c = 3; c < nw; c++) {
                if (!strcmp(w[c], "contrib")) flags |= APT_SRC_CONTRIB;
                else if (!strcmp(w[c], "non-free")) flags |= APT_SRC_NONFREE;
                else if (!strcmp(w[c], "non-free-firmware")) flags |= APT_SRC_FIRMWARE;
            }
        }
        if (!eol) break;
        p = eol + 1;
    }
    big_free(s, l + 1);
    return flags;
}

/* Rewrites sources.list for these flags; lines for other repositories in it are kept. */
int apt_sources_set(int flags)
{
    static char out[8192];
    size_t o = (size_t)snprintf(out, sizeof(out),
        "# Debian " DEB_CODENAME " for the Kryzen OS Linux layer. Settings > Update > Software sources\n"
        "# changes these lines; other repositories: sources.list.d/*.list.\n");
    char comps[96];
    snprintf(comps, sizeof(comps), "main%s%s%s", flags & APT_SRC_CONTRIB ? " contrib" : "",
             flags & APT_SRC_NONFREE ? " non-free" : "", flags & APT_SRC_FIRMWARE ? " non-free-firmware" : "");
    o += (size_t)snprintf(out + o, sizeof(out) - o, "deb " DEB_MIRROR " " DEB_CODENAME " %s\n", comps);
    if (flags & APT_SRC_UPDATES)   o += (size_t)snprintf(out + o, sizeof(out) - o, "deb " DEB_MIRROR " " DEB_CODENAME "-updates %s\n", comps);
    if (flags & APT_SRC_SECURITY)  o += (size_t)snprintf(out + o, sizeof(out) - o, "deb " DEB_SECURITY " " DEB_CODENAME "-security %s\n", comps);
    if (flags & APT_SRC_BACKPORTS) o += (size_t)snprintf(out + o, sizeof(out) - o, "deb " DEB_MIRROR " " DEB_CODENAME "-backports %s\n", comps);
    /* keep anything else the file had (another mirror, a vendor's repository) */
    size_t l;
    char *s = read_all(SOURCES, &l);
    for (char *p = s; p && *p;) {
        char *eol = strchr(p, '\n');
        size_t ll = eol ? (size_t)(eol - p) : strlen(p);
        char line[400];
        snprintf(line, sizeof(line), "%.*s", (int)(ll < sizeof(line) - 1 ? ll : sizeof(line) - 1), p);
        const char *q = line;
        while (*q == ' ' || *q == '\t') q++;
        int ours = *q == '#' || !*q || strstr(q, "deb.debian.org") != NULL;      /* comments and Debian's lines are rewritten above */
        if (!ours && o + ll + 2 < sizeof(out)) { memcpy(out + o, p, ll); o += ll; out[o++] = '\n'; }
        if (!eol) break;
        p = eol + 1;
    }
    if (s) big_free(s, l + 1);
    return vfs_write_file(SOURCES, out, o);
}

/* The "deb ..." lines of the files in sources.list.d, with the file each is in. */
int apt_extra_list(char lines[][200], char files[][64], int max)
{
    static char names[4096];
    dirlist_t d = { names, 0, sizeof(names) };
    vfs_dir_entries(SOURCES_D, list_dot_list, &d);
    int n = 0;
    for (size_t o = 0; o < d.used && n < max; o += strlen(names + o) + 1) {
        char path[300];
        snprintf(path, sizeof(path), SOURCES_D "/%s", names + o);
        size_t l;
        char *s = read_all(path, &l);
        for (char *p = s; p && *p && n < max;) {
            char *eol = strchr(p, '\n');
            if (eol) *eol = 0;
            const char *q = p;
            while (*q == ' ' || *q == '\t') q++;
            if (!strncmp(q, "deb ", 4)) { snprintf(lines[n], 200, "%s", q); snprintf(files[n], 64, "%s", names + o); n++; }
            if (!eol) break;
            p = eol + 1;
        }
        if (s) big_free(s, l + 1);
    }
    return n;
}

/* Adds a repository line ("deb https://... suite component"). 0 ok. */
int apt_extra_add(const char *line, char *err, size_t en)
{
    while (*line == ' ') line++;
    char w[4][200];
    int nw = 0;
    const char *q = line;
    while (*q && nw < 4) {
        while (*q == ' ') q++;
        if (!*q) break;
        if (*q == '[') { while (*q && *q != ']') q++; if (*q) q++; continue; }
        size_t k = 0;
        while (*q && *q != ' ' && k < 199) w[nw][k++] = *q++;
        w[nw++][k] = 0;
    }
    if (nw < 3 || strcmp(w[0], "deb")) { snprintf(err, en, "A repository line looks like: deb https://example.com/debian stable main"); return -1; }
    if (strncmp(w[1], "https://", 8) && strncmp(w[1], "http://", 7)) { snprintf(err, en, "The address must start with https:// (or http://)"); return -1; }
    if (nw < 4) { snprintf(err, en, "Name a component too (usually main): flat repositories are not supported yet"); return -1; }
    size_t l = 0;
    char *s = read_all(ADDED_LIST, &l);
    if (s && strstr(s, line)) { big_free(s, l + 1); snprintf(err, en, "That repository is already in the list"); return -1; }
    static char out[16384];
    size_t o = 0;
    if (s) { o = l < sizeof(out) - 300 ? l : sizeof(out) - 300; memcpy(out, s, o); big_free(s, l + 1); }
    else o = (size_t)snprintf(out, sizeof(out), "# Repositories added in Settings > Update > Software sources\n");
    if (o && out[o - 1] != '\n') out[o++] = '\n';
    o += (size_t)snprintf(out + o, sizeof(out) - o, "%s\n", line);
    vfs_mkdir(SOURCES_D);
    return vfs_write_file(ADDED_LIST, out, o) == 0 ? 0 : (snprintf(err, en, "could not save the list"), -1);
}

/* Removes a line from its sources.list.d file. */
int apt_extra_remove(const char *file, const char *line)
{
    char path[300];
    snprintf(path, sizeof(path), SOURCES_D "/%s", file);
    size_t l;
    char *s = read_all(path, &l);
    if (!s) return -1;
    static char out[16384];
    size_t o = 0;
    int removed = 0;
    for (char *p = s; *p;) {
        char *eol = strchr(p, '\n');
        size_t ll = eol ? (size_t)(eol - p) : strlen(p);
        const char *q = p;
        while (*q == ' ' || *q == '\t') q++;
        if (!removed && !strncmp(q, line, strlen(line)) && (size_t)(q - p) + strlen(line) == ll) removed = 1;
        else if (o + ll + 2 < sizeof(out)) { memcpy(out + o, p, ll); o += ll; out[o++] = '\n'; }
        if (!eol) break;
        p = eol + 1;
    }
    big_free(s, l + 1);
    if (!removed) return -1;
    return vfs_write_file(path, out, o);
}

/* Keep downloaded .deb files in /var/cache/apt/archives after installing. */
int apt_keep_debs(void)
{
    char b[128];
    return vfs_read_file(KEEP_DEBS, b, sizeof(b)) > 0 && strstr(b, "\"true\"") != NULL;
}

void apt_set_keep_debs(int on)
{
    vfs_mkdir(LXR "/etc/apt/apt.conf.d");
    const char *t = on ? "APT::Keep-Downloaded-Packages \"true\";\n" : "APT::Keep-Downloaded-Packages \"false\";\n";
    vfs_write_file(KEEP_DEBS, t, strlen(t));
}

/* Leave manuals, translations and docs out of installed packages. */
int dpkg_slim(void)
{
    size_t l;
    char *s = read_all(EXCLUDES, &l);
    if (!s) return 0;
    int on = 0;
    for (char *p = s; *p;) { if (!strncmp(p, "path-exclude=", 13)) on = 1; p = strchr(p, '\n'); if (!p) break; p++; }
    big_free(s, l + 1);
    return on;
}

void dpkg_set_slim(int on)
{
    static const char *const lines[] = { "path-exclude=/usr/share/man/*", "path-exclude=/usr/share/info/*",
        "path-exclude=/usr/share/locale/*", "path-exclude=/usr/share/doc/*", "path-include=/usr/share/doc/*/copyright",
        "path-exclude=/usr/share/lintian/*", "path-exclude=/usr/share/groff/*", "path-exclude=/usr/share/linda/*" };
    char out[1024];
    size_t o = (size_t)snprintf(out, sizeof(out), "# files dpkg does not unpack (Settings > Update; %s)\n", on ? "on" : "off: everything is unpacked");
    for (size_t i = 0; i < sizeof(lines) / sizeof(lines[0]); i++)
        o += (size_t)snprintf(out + o, sizeof(out) - o, "%s%s\n", on ? "" : "#", lines[i]);
    vfs_write_file(EXCLUDES, out, o);
}

/* ---- Control Panel > Programs and Features ----------------------------------------------- */
/* Installed Debian packages from /var/lib/dpkg/status, read into the caller's
 * array (sorted by name as the file is). Reads its own copy of the file so it
 * never touches the state an apt/dpkg job is changing. Returns how many. */
int apt_installed_list(apt_installed_t *out, int max)
{
    size_t len = 0;
    char *st = read_all(STATUS_FILE, &len);
    if (!st) return 0;
    int n = 0;
    char *p = st, *end = st + len;
    while (p < end && n < max) {
        while (p < end && *p == '\n') p++;
        if (p >= end) break;
        char *s = p;
        while (p < end && !(p[0] == '\n' && (p + 1 >= end || p[1] == '\n'))) p++;
        if (p < end) p++;
        size_t sl = (size_t)(p - s);
        char status[64], size[24], prio[24], ess[8];
        apt_installed_t *e = &out[n];
        memset(e, 0, sizeof(*e));
        field(s, sl, "Status", status, sizeof(status));
        if (!field(s, sl, "Package", e->name, sizeof(e->name)) || !strstr(status, " installed")) continue;
        field(s, sl, "Version", e->version, sizeof(e->version));
        field(s, sl, "Section", e->section, sizeof(e->section));
        field(s, sl, "Description", e->summary, sizeof(e->summary));
        field(s, sl, "Installed-Size", size, sizeof(size));
        for (const char *c = size; *c >= '0' && *c <= '9'; c++) e->size_kb = e->size_kb * 10 + (uint32_t)(*c - '0');
        field(s, sl, "Priority", prio, sizeof(prio));
        field(s, sl, "Essential", ess, sizeof(ess));
        e->required = !strcmp(ess, "yes") || !strcmp(prio, "required");
        n++;
    }
    big_free(st, len + 1);
    return n;
}
