/*
 * =============================================================================
 * Kryzen OS — Linux applications in the desktop (desktop/linuxapps.c)
 * Language: C17
 *
 * Software installed in the Linux layer (apt install, dpkg -i, the built-in
 * layers) announces its applications the freedesktop.org way: one .desktop
 * file each in /usr/share/applications (Desktop Entry Specification 1.5),
 * with the name, keywords, command and icon name; the icon itself lives in
 * an icon theme (/usr/share/icons/hicolor/48x48/apps/NAME.png ...) or in
 * /usr/share/pixmaps. This file reads them, so what is installed shows in
 * Start, search and the app list with its own icon, and starts from there.
 *
 * The list is read again whenever dpkg's database changes (an install or a
 * removal) or a user's own .desktop file appears, checked at most once a
 * second, so an app shows up as soon as its install finishes.
 * =============================================================================
 */

#define LXA_MAX        256
#define LXA_ICON       48                       /* icons are kept at 48x48, scaled when drawn */
#define LXA_ROOT       "/kryzen/linux"
#define LXA_DPKG_STATUS LXA_ROOT "/var/lib/dpkg/status"

typedef struct {
    desktop_app_t pub;                          /* pub.name -> name */
    char id[96];                                /* the .desktop file's name: what pins and "Open with" keep */
    char name[64], generic[64], comment[128], keywords[192], categories[128];
    char mime_types[768];
    char exec[384];                             /* Exec=, field codes still in it */
    char exec_program[256];                     /* first executable in Exec=, with an absolute path if supplied */
    char icon[160];
    char bin[64];                               /* the program's file name, for search ("soffice", "gimp") */
    int  terminal;                              /* Terminal=true: a console program */
    int  icon_tried;
    uint32_t *px;                               /* LXA_ICON x LXA_ICON, alpha in the top byte; NULL: none */
} lxapp_t;

static lxapp_t *g_lxa;
static int g_lxa_count;
static uint32_t g_lxa_mtime, g_lxa_user_mtime;
static long g_lxa_size = -1;
static uint64_t g_lxa_checked;
static uint32_t g_lxa_generation;               /* bumps on every new list */

/* ---- .desktop parsing -------------------------------------------------------- */

/* A value with the spec's escapes undone: \s \n \t \r \\ (and \; in lists). */
static void lxa_unescape(const char *v, size_t n, char *out, size_t max)
{
    size_t o = 0;
    for (size_t i = 0; i < n && o + 1 < max; i++) {
        char c = v[i];
        if (c == '\\' && i + 1 < n) {
            char e = v[++i];
            c = e == 's' ? ' ' : e == 'n' ? ' ' : e == 't' ? ' ' : e == 'r' ? ' ' : e;
        }
        out[o++] = c;
    }
    out[o] = 0;
}

static int lxa_true(const char *v) { return !strcmp(v, "true") || !strcmp(v, "1"); }

/* The program a command line starts: "env A=1 /usr/bin/foo --x" -> "foo". */
static void lxa_exec_bin(const char *exec, char *out, size_t n, char *program, size_t program_n)
{
    const char *p = exec;
    char word[256];
    for (;;) {
        while (*p == ' ') p++;
        size_t k = 0;
        int q = 0;
        while (*p && (q || *p != ' ')) {
            if (*p == '"') { q = !q; p++; continue; }
            if (k + 1 < sizeof(word)) word[k++] = *p;
            p++;
        }
        word[k] = 0;
        if (!k) { out[0] = 0; return; }
        if (!strcmp(word, "env") || strchr(word, '=')) continue;     /* environment settings come first */
        break;
    }
    if (program && program_n) snprintf(program, program_n, "%s", word);
    const char *leaf = strrchr(word, '/');
    snprintf(out, n, "%s", leaf ? leaf + 1 : word);
}

/* Reads one .desktop file into *a. 1 if it is an application to show. */
static int lxa_parse(const char *path, const char *id, lxapp_t *a)
{
    static char buf[16384];
    int n = vfs_read_file(path, buf, sizeof(buf) - 1);
    if (n <= 0) return 0;
    buf[n] = 0;
    memset(a, 0, sizeof(*a));
    snprintf(a->id, sizeof(a->id), "%s", id);
    char type[32] = "", tryexec[160] = "", only[128] = "";
    int nodisplay = 0, hidden = 0, in_main = 0;
    for (char *line = buf; line && *line;) {
        char *eol = strchr(line, '\n');
        if (eol) *eol = 0;
        size_t len = strlen(line);
        if (len && line[len - 1] == '\r') line[--len] = 0;
        if (line[0] == '[') in_main = !strcmp(line, "[Desktop Entry]");
        else if (in_main && line[0] != '#') {
            char *eq = strchr(line, '=');
            if (eq) {
                char *k = line, *ke = eq;
                while (ke > k && ke[-1] == ' ') ke--;
                *ke = 0;
                char *v = eq + 1;
                while (*v == ' ') v++;
                size_t vl = strlen(v);
                /* localized keys (Name[de]) are skipped: the plain one is the default */
                if (!strcmp(k, "Type")) lxa_unescape(v, vl, type, sizeof(type));
                else if (!strcmp(k, "Name")) lxa_unescape(v, vl, a->name, sizeof(a->name));
                else if (!strcmp(k, "GenericName")) lxa_unescape(v, vl, a->generic, sizeof(a->generic));
                else if (!strcmp(k, "Comment")) lxa_unescape(v, vl, a->comment, sizeof(a->comment));
                else if (!strcmp(k, "Keywords")) lxa_unescape(v, vl, a->keywords, sizeof(a->keywords));
                else if (!strcmp(k, "Categories")) lxa_unescape(v, vl, a->categories, sizeof(a->categories));
                else if (!strcmp(k, "MimeType")) lxa_unescape(v, vl, a->mime_types, sizeof(a->mime_types));
                else if (!strcmp(k, "Exec")) snprintf(a->exec, sizeof(a->exec), "%s", v);
                else if (!strcmp(k, "TryExec")) lxa_unescape(v, vl, tryexec, sizeof(tryexec));
                else if (!strcmp(k, "Icon")) lxa_unescape(v, vl, a->icon, sizeof(a->icon));
                else if (!strcmp(k, "Terminal")) a->terminal = lxa_true(v);
                else if (!strcmp(k, "NoDisplay")) nodisplay = lxa_true(v);
                else if (!strcmp(k, "Hidden")) hidden = lxa_true(v);
                else if (!strcmp(k, "OnlyShowIn")) lxa_unescape(v, vl, only, sizeof(only));
            }
        }
        line = eol ? eol + 1 : NULL;
    }
    if (strcmp(type, "Application") || nodisplay || hidden || !a->name[0] || !a->exec[0]) return 0;
    /* meant for one desktop only (GNOME's, KDE's): their own settings tools */
    if (only[0] && !strstr(only, "Kryzen")) return 0;
    char jp[256];
    lxa_exec_bin(a->exec, a->bin, sizeof(a->bin), a->exec_program, sizeof(a->exec_program));
    if (tryexec[0] && !linux_find_command(tryexec, jp, sizeof(jp))) return 0;   /* its program is not installed */
    if (!a->bin[0] || !linux_find_command(a->exec_program[0] == '/' ? a->exec_program : a->bin, jp, sizeof(jp))) return 0;
    a->pub.name = a->name;
    a->pub.icon = a->terminal ? ICON_TERMINAL : ICON_PROGRAM;
    a->pub.window = NULL;
    return 1;
}

typedef struct { const char *dir; } lxa_scan_ctx_t;

static void lxa_dir_entry(void *ctx, const char *name, size_t len, int is_dir)
{
    const char *dir = ((lxa_scan_ctx_t *)ctx)->dir;
    if (is_dir || len < 9 || len >= 96 || strncmp(name + len - 8, ".desktop", 8) || g_lxa_count >= LXA_MAX) return;
    char id[96], path[320];
    memcpy(id, name, len);
    id[len] = 0;
    for (int i = 0; i < g_lxa_count; i++) if (!strcmp(g_lxa[i].id, id)) return;     /* the user's own copy came first */
    snprintf(path, sizeof(path), "%s/%s", dir, id);
    if (linux_link_get(path + strlen(LXA_ROOT))) {          /* a symbolic link: read what it points to */
        char rp[256];
        if (linux_resolve_path(path + strlen(LXA_ROOT), rp, sizeof(rp)) != 0) return;
        snprintf(path, sizeof(path), "%s%s", LXA_ROOT, rp);
    }
    if (lxa_parse(path, id, &g_lxa[g_lxa_count])) g_lxa_count++;
}

static int lxa_cmp(const lxapp_t *a, const lxapp_t *b)
{
    for (const char *p = a->name, *q = b->name;; p++, q++) {
        char x = (*p >= 'A' && *p <= 'Z') ? (char)(*p + 32) : *p, y = (*q >= 'A' && *q <= 'Z') ? (char)(*q + 32) : *q;
        if (x != y || !x) return x - y;
    }
}

static void lxa_scan(void)
{
    if (!g_lxa) {
        g_lxa = (lxapp_t *)kmalloc_large(sizeof(lxapp_t) * LXA_MAX);
        if (!g_lxa) return;
        memset(g_lxa, 0, sizeof(lxapp_t) * LXA_MAX);
    }
    for (int i = 0; i < g_lxa_count; i++) if (g_lxa[i].px) kfree(g_lxa[i].px);
    g_lxa_count = 0;
    /* the user's own entries first: they replace the system's of the same name */
    static const char *const dirs[] = {
        LXA_ROOT "/home/owner/.local/share/applications",
        LXA_ROOT "/home/owner/.local/share/flatpak/exports/share/applications",
        LXA_ROOT "/var/lib/flatpak/exports/share/applications",
        LXA_ROOT "/var/lib/snapd/desktop/applications",
        LXA_ROOT "/usr/local/share/applications",
        LXA_ROOT "/usr/share/applications",
    };
    for (size_t d = 0; d < sizeof(dirs) / sizeof(dirs[0]); d++) {
        if (!vfs_is_dir(dirs[d])) continue;
        lxa_scan_ctx_t ctx = { dirs[d] };
        vfs_dir_entries(dirs[d], lxa_dir_entry, &ctx);
    }
    /* by name, as Start lists them */
    for (int i = 1; i < g_lxa_count; i++) {
        lxapp_t t = g_lxa[i];
        int j = i - 1;
        while (j >= 0 && lxa_cmp(&g_lxa[j], &t) > 0) { g_lxa[j + 1] = g_lxa[j]; j--; }
        g_lxa[j + 1] = t;
    }
    for (int i = 0; i < g_lxa_count; i++) g_lxa[i].pub.name = g_lxa[i].name;   /* moved: point at the new place */
    g_lxa_generation++;
}

/* ---- installed applications and desktop shortcuts ------------------------------
 * Reconcile shortcuts against the live application catalog on every catalog
 * refresh. This repairs a missing shortcut after an interrupted first boot or
 * reinstall while leaving existing user shortcuts untouched. The seen file is
 * only used to distinguish newly installed apps for the notification/log. */
#define LXA_SEEN "/kryzen/system/apps-seen"
#define LXA_SHORTCUT_DIR "/kryzen/desktop"
static int lxa_write_shortcut(const lxapp_t *a, const char *dir, char *made, size_t n);
static int g_lxa_layers_ready = -1;

static void lxa_note_new_apps(int layers_ready)
{
    static char seen[16384], out[16384];
    int len = vfs_read_file(LXA_SEEN, seen, sizeof(seen) - 1);
    if (len < 0) len = 0;
    seen[len] = 0;
    int baseline = !layers_ready || strncmp(seen, "ready\n", 6) != 0;
    int made = 0;
    char first[64] = "";
    if (layers_ready && setting_get_int("shortcut_on_install", 1)) {
        for (int i = 0; i < g_lxa_count; i++) {
            char line[100];
            snprintf(line, sizeof(line), "\n%s\n", g_lxa[i].id);
            int is_new = !baseline && !strstr(seen + 5, line);
            int shortcut_created = lxa_write_shortcut(&g_lxa[i], LXA_SHORTCUT_DIR, NULL, 0) == 0;
            if (shortcut_created) {
                if (!made) snprintf(first, sizeof(first), "%s", g_lxa[i].name);
                made++;
            }
            if (is_new)
                terminal_printf("[APPS] new application: %s (%s)\n", g_lxa[i].name, g_lxa[i].id);
        }
    }
    size_t o = (size_t)snprintf(out, sizeof(out), "%s\n", layers_ready ? "ready" : "setup");
    for (int i = 0; i < g_lxa_count && o + 100 < sizeof(out); i++)
        o += (size_t)snprintf(out + o, sizeof(out) - o, "%s\n", g_lxa[i].id);
    if (len != (int)o || memcmp(seen, out, o)) vfs_write_file(LXA_SEEN, out, o);
    if (made) {
        char msg[160];
        if (made == 1) snprintf(msg, sizeof(msg), "%s is in Start and now has a desktop shortcut.", first);
        else snprintf(msg, sizeof(msg), "%d installed applications now have desktop shortcuts, including %s.", made, first);
        notification_show("App installed", msg, NOTIF_INFO, 6000);
        desktop_files_changed();
    }
}

/* Reads the list again if software was installed or removed since. */
static void lxa_refresh(void)
{
    if (g_lxa && g_kstate.uptime_ticks - g_lxa_checked < 100) return;
    g_lxa_checked = g_kstate.uptime_ticks;
    uint32_t mt = vfs_mtime(LXA_DPKG_STATUS);
    long sz = vfs_size(LXA_DPKG_STATUS);
    static const char *const app_dirs[] = {
        LXA_ROOT "/home/owner/.local/share/applications",
        LXA_ROOT "/home/owner/.local/share/flatpak/exports/share/applications",
        LXA_ROOT "/var/lib/flatpak/exports/share/applications",
        LXA_ROOT "/var/lib/snapd/desktop/applications",
        LXA_ROOT "/usr/local/share/applications",
        LXA_ROOT "/usr/share/applications",
    };
    uint32_t umt = 0;
    for (size_t i = 0; i < sizeof(app_dirs) / sizeof(app_dirs[0]); i++)
        umt = (umt * 16777619u) ^ vfs_mtime(app_dirs[i]);
    char lmsg[8];
    int ready = layers_state(lmsg, sizeof(lmsg)) == LAYERS_READY || !layers_present();
    if (g_lxa && mt == g_lxa_mtime && sz == g_lxa_size && umt == g_lxa_user_mtime && ready == g_lxa_layers_ready) return;
    g_lxa_mtime = mt;
    g_lxa_size = sz;
    g_lxa_user_mtime = umt;
    g_lxa_layers_ready = ready;
    lxa_scan();
    if (g_lxa) lxa_note_new_apps(ready);
}

/* ---- icons ------------------------------------------------------------------- */

/* The icon file for a name, as a Kryzen path: the theme's PNGs nearest 48
 * px first (hicolor is every app's fallback theme), then /usr/share/pixmaps.
 * 1 if found. */
static int lxa_icon_file(const char *icon, char *out, size_t n)
{
    char lp[320], rp[320];
    if (icon[0] == '/') {
        if (linux_resolve_path(icon, rp, sizeof(rp)) != 0) return 0;
        snprintf(out, n, "%s%s", LXA_ROOT, rp);
        return vfs_exists(out) && !vfs_is_dir(out);
    }
    static const char *const themes[] = { "hicolor", "Adwaita", "gnome" };
    static const int sizes[] = { 48, 64, 32, 96, 128, 256, 72, 24, 22, 512, 16 };
    for (size_t t = 0; t < sizeof(themes) / sizeof(themes[0]); t++)
        for (size_t s = 0; s < sizeof(sizes) / sizeof(sizes[0]); s++) {
            snprintf(lp, sizeof(lp), "/usr/share/icons/%s/%dx%d/apps/%s.png", themes[t], sizes[s], sizes[s], icon);
            if (linux_resolve_path(lp, rp, sizeof(rp)) != 0) continue;
            snprintf(out, n, "%s%s", LXA_ROOT, rp);
            if (vfs_exists(out)) return 1;
        }
    static const char *const ext[] = { "png", "xpm" };
    for (size_t e = 0; e < 2; e++) {
        snprintf(lp, sizeof(lp), "/usr/share/pixmaps/%s.%s", icon, ext[e]);
        if (linux_resolve_path(lp, rp, sizeof(rp)) != 0) continue;
        snprintf(out, n, "%s%s", LXA_ROOT, rp);
        if (vfs_exists(out)) return 1;
    }
    return 0;
}

/* Loads the app's icon the first time it is drawn. */
static const uint32_t *lxa_icon(lxapp_t *a)
{
    if (a->icon_tried) return a->px;
    a->icon_tried = 1;
    char path[320], err[64];
    if (!a->icon[0] || !lxa_icon_file(a->icon, path, sizeof(path))) return NULL;
    image_t img;
    if (image_load_alpha(path, &img, err, sizeof(err)) != 0) return NULL;
    a->px = (uint32_t *)kmalloc(LXA_ICON * LXA_ICON * 4);
    if (a->px) image_scale(&img, a->px, LXA_ICON, LXA_ICON);
    image_free(&img);
    return a->px;
}

/* Draws an icon kept with alpha (premultiplied) at x, y, size x size. */
static void lxa_draw_px(const uint32_t *px, int x, int y, int size)
{
    for (int dy = 0; dy < size; dy++) {
        int sy = dy * LXA_ICON / size;
        for (int dx = 0; dx < size; dx++) {
            uint32_t p = px[sy * LXA_ICON + dx * LXA_ICON / size];
            uint32_t a = p >> 24;
            if (!a) continue;
            if (a == 255) { fb_put_pixel(x + dx, y + dy, p & 0x00FFFFFFu); continue; }
            uint32_t r = ((p >> 16) & 255) * 255 / a, g = ((p >> 8) & 255) * 255 / a, b = (p & 255) * 255 / a;
            if (r > 255) r = 255;
            if (g > 255) g = 255;
            if (b > 255) b = 255;
            fb_blend_pixel(x + dx, y + dy, r << 16 | g << 8 | b, (uint8_t)a);
        }
    }
}

/* ---- the catalog, for desktop_init.c ----------------------------------------- */

int lxapps_count(void)
{
    lxa_refresh();
    return g_lxa ? g_lxa_count : 0;
}

lxapp_t *lxapps_get(int i)
{
    return g_lxa && i >= 0 && i < g_lxa_count ? &g_lxa[i] : NULL;
}

/* The catalog entry behind a desktop app record, or NULL (a built-in app). */
lxapp_t *lxapps_of(const desktop_app_t *app)
{
    if (!g_lxa || (const void *)app < (const void *)g_lxa || (const void *)app >= (const void *)(g_lxa + g_lxa_count)) return NULL;
    return (lxapp_t *)app;
}

/* Draws any app's icon: an installed app's own picture, or the built-in one. */
void app_icon_draw(const desktop_app_t *app, int x, int y, int size)
{
    lxapp_t *a = lxapps_of(app);
    const uint32_t *px = a ? lxa_icon(a) : NULL;
    if (px) lxa_draw_px(px, x, y, size);
    else icon_draw(app->icon, x, y, size);
}

static int lxa_icontains(const char *hay, const char *needle)
{
    if (!*needle) return 1;
    for (; *hay; hay++) {
        const char *h = hay, *n = needle;
        while (*h && *n) {
            char a = (*h >= 'A' && *h <= 'Z') ? (char)(*h + 32) : *h;
            char b = (*n >= 'A' && *n <= 'Z') ? (char)(*n + 32) : *n;
            if (a != b) break;
            h++; n++;
        }
        if (!*n) return 1;
    }
    return 0;
}

/* Search: the name, what it is (GenericName), its keywords and its program
 * ("word processor", "office", "soffice" all find LibreOffice Writer). */
int lxapps_matches(int i, const char *q)
{
    lxapp_t *a = lxapps_get(i);
    if (!a) return 0;
    return lxa_icontains(a->name, q) || lxa_icontains(a->generic, q) || lxa_icontains(a->keywords, q) ||
           lxa_icontains(a->bin, q) || lxa_icontains(a->id, q);
}

static int lxa_nieq(const char *a, const char *b, size_t n)
{
    for (size_t i = 0; i < n; i++) {
        char x = (a[i] >= 'A' && a[i] <= 'Z') ? (char)(a[i] + 32) : a[i];
        char y = (b[i] >= 'A' && b[i] <= 'Z') ? (char)(b[i] + 32) : b[i];
        if (x != y) return 0;
        if (!x) return 1;
    }
    return 1;
}
static int lxa_ieq(const char *a, const char *b) { return strlen(a) == strlen(b) && lxa_nieq(a, b, strlen(a)); }

/* Index of the entry whose name or desktop id is `name`, or -1. */
int lxapps_find(const char *name)
{
    lxa_refresh();
    for (int i = 0; g_lxa && i < g_lxa_count; i++) {
        if (lxa_ieq(g_lxa[i].name, name) || lxa_ieq(g_lxa[i].id, name)) return i;
        size_t l = strlen(g_lxa[i].id);
        if (l > 8 && strlen(name) == l - 8 && lxa_nieq(g_lxa[i].id, name, l - 8)) return i;   /* without .desktop */
    }
    return -1;
}

/* Resolve a filename through the installed shared-mime-info glob database.
 * This keeps Open with aligned with the MIME declarations in .desktop files. */
static int lxa_mime_for_path(const char *path, char *out, size_t n)
{
    const char *dot = strrchr(path ? path : "", '.');
    const char *slash = strrchr(path ? path : "", '/');
    if (!dot || (slash && dot < slash) || !dot[1]) return 0;
    static char globs[32768];
    int got = vfs_read_file(LXA_ROOT "/usr/share/mime/globs2", globs, sizeof(globs) - 1);
    if (got > 0) {
        globs[got] = 0;
        /* globs2 records are weight:mime:glob[:flags]. Prefer the most
         * specific matching suffix; file order is weight sorted. */
        for (char *line = globs; line && *line;) {
            char *end = strchr(line, '\n');
            if (end) *end = 0;
            char *first = strchr(line, ':');
            char *second = first ? strchr(first + 1, ':') : NULL;
            if (second && !strncmp(second + 1, "*.", 2)) {
                const char *suffix = second + 2;
                size_t sl = strlen(suffix), el = strlen(dot + 1);
                if (sl == el && lxa_nieq(dot + 1, suffix, sl)) {
                    size_t ml = (size_t)(second - (first + 1));
                    if (ml && ml < n) { memcpy(out, first + 1, ml); out[ml] = 0; return 1; }
                }
            }
            line = end ? end + 1 : NULL;
        }
    }
    /* Small fallback for minimal Linux layers that omit shared-mime-info. */
    static const struct { const char *ext, *mime; } fallback[] = {
        {"txt","text/plain"},{"log","text/plain"},{"md","text/markdown"},{"csv","text/csv"},
        {"html","text/html"},{"htm","text/html"},{"css","text/css"},{"js","text/javascript"},
        {"json","application/json"},{"pdf","application/pdf"},{"doc","application/msword"},
        {"docx","application/vnd.openxmlformats-officedocument.wordprocessingml.document"},
        {"odt","application/vnd.oasis.opendocument.text"},{"rtf","application/rtf"},
        {"xls","application/vnd.ms-excel"},{"xlsx","application/vnd.openxmlformats-officedocument.spreadsheetml.sheet"},
        {"ods","application/vnd.oasis.opendocument.spreadsheet"},{"ppt","application/vnd.ms-powerpoint"},
        {"pptx","application/vnd.openxmlformats-officedocument.presentationml.presentation"},
        {"odp","application/vnd.oasis.opendocument.presentation"},{"png","image/png"},{"jpg","image/jpeg"},
        {"jpeg","image/jpeg"},{"gif","image/gif"},{"webp","image/webp"},{"bmp","image/bmp"},
        {"svg","image/svg+xml"},{"mp3","audio/mpeg"},{"wav","audio/x-wav"},{"mp4","video/mp4"},
        {"mkv","video/x-matroska"},{"zip","application/zip"},{"tar","application/x-tar"},
        {"gz","application/gzip"},{"deb","application/vnd.debian.binary-package"}
    };
    for (unsigned i = 0; i < sizeof(fallback) / sizeof(fallback[0]); i++)
        if (lxa_ieq(dot + 1, fallback[i].ext)) { snprintf(out, n, "%s", fallback[i].mime); return 1; }
    return 0;
}

static int lxa_app_accepts(const lxapp_t *a, const char *mime)
{
    if (!a || !mime || !*mime || !a->mime_types[0]) return 0;
    size_t ml = strlen(mime);
    for (const char *p = a->mime_types; *p;) {
        const char *end = strchr(p, ';');
        size_t len = end ? (size_t)(end - p) : strlen(p);
        if (len == ml && !strncmp(p, mime, ml)) return 1;
        p = end ? end + 1 : p + len;
    }
    return 0;
}

int lxapps_compatible_count(const char *path)
{
    char mime[128];
    if (!lxa_mime_for_path(path, mime, sizeof(mime))) return 0;
    lxa_refresh();
    int count = 0;
    for (int i = 0; g_lxa && i < g_lxa_count; i++)
        if (!g_lxa[i].terminal && lxa_app_accepts(&g_lxa[i], mime)) count++;
    return count;
}

int lxapps_compatible_at(const char *path, int ordinal, char *name, size_t n)
{
    char mime[128];
    if (!name || !n || ordinal < 0 || !lxa_mime_for_path(path, mime, sizeof(mime))) return -1;
    lxa_refresh();
    for (int i = 0; g_lxa && i < g_lxa_count; i++) {
        if (g_lxa[i].terminal || !lxa_app_accepts(&g_lxa[i], mime)) continue;
        if (!ordinal--) { snprintf(name, n, "%s", g_lxa[i].name); return i; }
    }
    return -1;
}

static int lxa_mime_default_file(const char *file, const char *mime)
{
    static char data[8192];
    int got = vfs_read_file(file, data, sizeof(data) - 1);
    if (got <= 0) return -1;
    data[got] = 0;
    int defaults = 0;
    for (char *line = data; line && *line;) {
        char *end = strchr(line, '\n');
        if (end) *end = 0;
        size_t len = strlen(line);
        while (len && (line[len - 1] == '\r' || line[len - 1] == ' ' || line[len - 1] == '\t')) line[--len] = 0;
        while (*line == ' ' || *line == '\t') line++;
        if (line[0] == '[') defaults = !strcmp(line, "[Default Applications]");
        else if (defaults && line[0] != '#' && line[0]) {
            char *eq = strchr(line, '=');
            if (eq) {
                *eq = 0;
                if (!strcmp(line, mime)) {
                    char *p = eq + 1;
                    while (*p) {
                        while (*p == ' ' || *p == '\t' || *p == ';') p++;
                        if (!*p) break;
                        char *sep = strchr(p, ';');
                        size_t n = sep ? (size_t)(sep - p) : strlen(p);
                        while (n && (p[n - 1] == ' ' || p[n - 1] == '\t')) n--;
                        char id[112];
                        if (n && n < sizeof(id)) {
                            memcpy(id, p, n); id[n] = 0;
                            int index = lxapps_find(id);
                            lxapp_t *a = lxapps_get(index);
                            if (a && !a->terminal && lxa_app_accepts(a, mime)) return index;
                        }
                        if (!sep) break;
                        p = sep + 1;
                    }
                }
            }
        }
        line = end ? end + 1 : NULL;
    }
    return -1;
}

int lxapps_default_for_file(const char *path)
{
    char mime[128];
    if (!lxa_mime_for_path(path, mime, sizeof(mime))) return -1;
    lxa_refresh();
    static const char *const files[] = {
        LXA_ROOT "/home/owner/.config/mimeapps.list",
        LXA_ROOT "/etc/xdg/mimeapps.list",
        LXA_ROOT "/usr/share/applications/mimeapps.list",
    };
    for (unsigned i = 0; i < sizeof(files) / sizeof(files[0]); i++) {
        int index = lxa_mime_default_file(files[i], mime);
        if (index >= 0) return index;
    }
    for (int i = 0; g_lxa && i < g_lxa_count; i++)
        if (!g_lxa[i].terminal && lxa_app_accepts(&g_lxa[i], mime)) return i;
    return -1;
}

/* The command line to run, with the spec's field codes filled in: the files
 * (%f %F %u %U) by `file` (a Linux path, or none), %c by the name, %k by the
 * entry's path; %i, %d, %n ... dropped. */
static void lxa_command(const lxapp_t *a, const char *file, char *out, size_t n)
{
    size_t o = 0;
    for (const char *p = a->exec; *p && o + 1 < n; p++) {
        if (*p != '%') { out[o++] = *p; continue; }
        char c = *++p;
        if (!c) break;
        const char *ins = NULL;
        char tmp[300];
        if (c == '%') ins = "%";
        else if ((c == 'f' || c == 'F' || c == 'u' || c == 'U') && file && file[0]) {
            /* single-quoted for the shell; a ' inside is closed, escaped and reopened */
            size_t t = 0;
            tmp[t++] = '\'';
            for (const char *f = file; *f && t + 5 < sizeof(tmp); f++) {
                if (*f == '\'') { memcpy(tmp + t, "'\\''", 4); t += 4; }
                else tmp[t++] = *f;
            }
            tmp[t++] = '\'';
            tmp[t] = 0;
            ins = tmp;
        } else if (c == 'c') {
            snprintf(tmp, sizeof(tmp), "'%s'", a->name);
            ins = tmp;
        }
        for (; ins && *ins && o + 1 < n; ins++) out[o++] = *ins;
    }
    out[o] = 0;
}

int  linux_gui_start(const char *command, const char *title);     /* apps/linuxdisplay.c */
int  linux_gui_start_as_admin(const char *command, const char *title);
int  shell_run_in_terminal(const char *command);                   /* apps/terminal.c */

/* Starts the app (with a file to open, a Linux path, or NULL). 0 when started. */
int lxapps_launch(int i, const char *file)
{
    lxapp_t *a = lxapps_get(i);
    if (!a) return -1;
    char cmd[512];
    lxa_command(a, file, cmd, sizeof(cmd));
    if (a->terminal) return shell_run_in_terminal(cmd);
    return linux_gui_start(cmd, a->name);
}

int lxapps_can_run_as_admin(int i)
{
    lxapp_t *a = lxapps_get(i);
    return a && !a->terminal;
}

int lxapps_launch_as_admin(int i, const char *file)
{
    lxapp_t *a = lxapps_get(i);
    if (!a || a->terminal || !user_is_admin()) return -1;
    char cmd[512];
    lxa_command(a, file, cmd, sizeof(cmd));
    return linux_gui_start_as_admin(cmd, a->name);
}

/* Is `bin` (a file name) the program of an installed windowed app? */
int lxapps_is_gui_program(const char *bin)
{
    lxa_refresh();
    for (int i = 0; g_lxa && i < g_lxa_count; i++)
        if (!g_lxa[i].terminal && !strcmp(g_lxa[i].bin, bin)) return 1;
    return 0;
}

uint32_t lxapps_generation(void) { lxa_refresh(); return g_lxa_generation; }

/* ---- launchers: .desktop files outside the menu (desktop shortcuts) ---------
 * A shortcut on the desktop is what it is on GNOME, KDE and Xfce: a .desktop
 * file in the Desktop folder. Three kinds are told apart:
 *   - a Kryzen app (X-Kryzen-App=Notepad): opens that built-in app;
 *   - an installed application (the same file name as its menu entry, or the
 *     same command): runs the installed entry, so the file itself never
 *     decides what runs;
 *   - any other launcher (downloaded, written by hand): it runs only once
 *     the owner has chosen "Allow launching" for it, and a change to the
 *     file takes that permission away (GNOME's trusted launchers). */
#define LXA_TRUST_KEY "HKCU\\Software\\Kryzen\\TrustedLaunchers"

typedef struct {
    int  kind;                  /* LXL_* */
    int  app;                   /* LXL_INSTALLED: catalog index; LXL_KRYZEN: desktop app index */
    char name[64];
} lxa_launcher_t;
enum { LXL_NONE, LXL_KRYZEN, LXL_INSTALLED, LXL_OTHER };

int lxapps_find_id(const char *id)
{
    lxa_refresh();
    for (int i = 0; g_lxa && i < g_lxa_count; i++) if (!strcmp(g_lxa[i].id, id)) return i;
    return -1;
}

static int lxa_is_launcher(const char *path)
{
    size_t l = strlen(path);
    return l > 8 && !strcmp(path + l - 8, ".desktop");
}

/* One key of a launcher's [Desktop Entry] (the plain one, not Name[de]). */
static int lxa_launcher_key(const char *path, const char *key, char *out, size_t n)
{
    static char buf[8192];
    out[0] = 0;
    int len = vfs_read_file(path, buf, sizeof(buf) - 1);
    if (len <= 0) return 0;
    buf[len] = 0;
    size_t kl = strlen(key);
    int in_main = 0;
    for (char *line = buf; line && *line;) {
        char *eol = strchr(line, '\n');
        if (eol) *eol = 0;
        if (line[0] == '[') in_main = !strncmp(line, "[Desktop Entry]", 15);
        else if (in_main && !strncmp(line, key, kl) && (line[kl] == '=' || line[kl] == ' ')) {
            char *v = strchr(line, '=');
            if (v) {
                v++;
                while (*v == ' ') v++;
                size_t vl = strlen(v);
                while (vl && (v[vl - 1] == '\r' || v[vl - 1] == ' ')) vl--;
                lxa_unescape(v, vl, out, n);
                return 1;
            }
        }
        line = eol ? eol + 1 : NULL;
    }
    return 0;
}

static int lxa_launcher_info(const char *path, lxa_launcher_t *l)
{
    static lxapp_t tmp;
    memset(l, 0, sizeof(*l));
    l->app = -1;
    if (!lxa_is_launcher(path)) return 0;
    char kryzen[48];
    if (lxa_launcher_key(path, "X-Kryzen-App", kryzen, sizeof(kryzen)) && kryzen[0]) {
        l->app = desktop_app_find(kryzen);
        if (l->app < 0) return 0;
        lxa_launcher_key(path, "Name", l->name, sizeof(l->name));
        if (!l->name[0]) snprintf(l->name, sizeof(l->name), "%s", desktop_app_get(l->app)->name);
        return l->kind = LXL_KRYZEN;
    }
    const char *base = strrchr(path, '/');
    base = base ? base + 1 : path;
    int ok = lxa_parse(path, base, &tmp);
    lxa_launcher_key(path, "Name", l->name, sizeof(l->name));
    l->app = lxapps_find_id(base);
    if (l->app < 0 && ok)
        for (int i = 0; i < g_lxa_count; i++) if (!strcmp(g_lxa[i].exec, tmp.exec)) { l->app = i; break; }
    if (l->app >= 0) {
        if (!l->name[0]) snprintf(l->name, sizeof(l->name), "%s", g_lxa[l->app].name);
        return l->kind = LXL_INSTALLED;
    }
    if (!ok) return 0;                          /* not an application, or its program is missing */
    return l->kind = LXL_OTHER;
}

/* The permission is kept per file and content: editing the file ends it. */
static void lxa_trust_name(const char *path, char *out, size_t n)
{
    static char buf[16384];
    uint64_t h = 1469598103934665603ull;
    for (const char *p = path; *p; p++) { h ^= (uint8_t)*p; h *= 1099511628211ull; }
    int len = vfs_read_file(path, buf, sizeof(buf));
    for (int i = 0; i < len; i++) { h ^= (uint8_t)buf[i]; h *= 1099511628211ull; }
    snprintf(out, n, "%08x%08x", (unsigned)(h >> 32), (unsigned)h);
}

int lxapps_launcher_trusted(const char *path)
{
    lxa_launcher_t l;
    int k = lxa_launcher_info(path, &l);
    if (k == LXL_KRYZEN || k == LXL_INSTALLED) return 1;
    if (k != LXL_OTHER) return 0;
    char name[24], v[8];
    lxa_trust_name(path, name, sizeof(name));
    return reg_get_text(LXA_TRUST_KEY, name, v, sizeof(v)) == 0 && v[0] == '1';
}

void lxapps_launcher_allow(const char *path)
{
    char name[24];
    lxa_trust_name(path, name, sizeof(name));
    reg_set_dword(LXA_TRUST_KEY, name, 1);
}

/* What a launcher file shows: its name, and its icon drawn at (x, y). */
int lxapps_launcher_name(const char *path, char *out, size_t n)
{
    lxa_launcher_t l;
    if (!lxa_launcher_info(path, &l)) return 0;
    snprintf(out, n, "%s", l.name);
    return 1;
}

int lxapps_launcher_draw_icon(const char *path, int x, int y, int size)
{
    lxa_launcher_t l;
    int k = lxa_launcher_info(path, &l);
    if (k == LXL_KRYZEN) { icon_draw(desktop_app_get(l.app)->icon, x, y, size); return 1; }
    if (k == LXL_INSTALLED) { app_icon_draw(&g_lxa[l.app].pub, x, y, size); return 1; }
    if (k == LXL_OTHER) { icon_draw(ICON_PROGRAM, x, y, size); return 1; }
    return 0;
}

/* Double-click on a launcher. 0 started; -1 not a launcher that can run
 * (open it as text); -2 a launcher that has not been allowed to run. */
int lxapps_launcher_open(const char *path)
{
    lxa_launcher_t l;
    int k = lxa_launcher_info(path, &l);
    if (k == LXL_KRYZEN) { desktop_app_launch_new(l.app); return 0; }
    if (k == LXL_INSTALLED) return lxapps_launch(l.app, NULL) == 0 ? 0 : -1;
    if (k != LXL_OTHER) return -1;
    if (!lxapps_launcher_trusted(path)) return -2;
    static lxapp_t tmp;
    const char *base = strrchr(path, '/');
    if (!lxa_parse(path, base ? base + 1 : path, &tmp)) return -1;
    char cmd[512];
    lxa_command(&tmp, NULL, cmd, sizeof(cmd));
    if (tmp.terminal) return shell_run_in_terminal(cmd) == 0 ? 0 : -1;
    return linux_gui_start(cmd, tmp.name) == 0 ? 0 : -1;
}

static int lxa_open_program_location(const lxapp_t *app)
{
    if (!app || !app->bin[0]) return -1;
    char executable[512];
    const char *program = app->exec_program[0] == '/' ? app->exec_program : app->bin;
    if (!linux_find_command(program, executable, sizeof(executable)) || !vfs_exists(executable)) return -1;
    file_explorer_open_location(executable);
    return 0;
}

int lxapps_open_location(int index)
{
    return lxa_open_program_location(lxapps_get(index));
}

int lxapps_launcher_open_location(const char *path)
{
    lxa_launcher_t l;
    int k = lxa_launcher_info(path, &l);
    if (k == LXL_INSTALLED && l.app >= 0) return lxa_open_program_location(&g_lxa[l.app]);
    if (k == LXL_OTHER) {
        static lxapp_t tmp;
        const char *base = strrchr(path, '/');
        if (!lxa_parse(path, base ? base + 1 : path, &tmp)) return -1;
        return lxa_open_program_location(&tmp);
    }
    return -1;
}

int lxapps_launcher_can_run_as_admin(const char *path)
{
    lxa_launcher_t l;
    return user_is_admin() && lxa_launcher_info(path, &l) == LXL_INSTALLED &&
           lxapps_can_run_as_admin(l.app);
}

int lxapps_launcher_run_as_admin(const char *path)
{
    lxa_launcher_t l;
    if (!user_is_admin() || lxa_launcher_info(path, &l) != LXL_INSTALLED ||
        !lxapps_can_run_as_admin(l.app)) return -1;
    return lxapps_launch_as_admin(l.app, NULL);
}

/* A new name for a launcher is its Name= (the file keeps its own name, which
 * is what ties it to the installed app). */
int lxapps_launcher_rename(const char *path, const char *name)
{
    static char buf[16384], out[16640];
    int len = vfs_read_file(path, buf, sizeof(buf) - 1);
    if (len <= 0 || !name[0] || strchr(name, '\n')) return -1;
    buf[len] = 0;
    size_t o = 0;
    int in_main = 0, done = 0;
    int was_trusted = lxapps_launcher_trusted(path);
    for (char *line = buf; line && *line;) {
        char *eol = strchr(line, '\n');
        if (eol) *eol = 0;
        if (line[0] == '[') in_main = !strncmp(line, "[Desktop Entry]", 15);
        int skip = in_main && !strncmp(line, "Name", 4) && (line[4] == '=' || line[4] == '[' || line[4] == ' ');
        if (skip && !done) { o += (size_t)snprintf(out + o, sizeof(out) - o, "Name=%s\n", name); done = 1; }
        else if (!skip) o += (size_t)snprintf(out + o, sizeof(out) - o, "%s\n", line);
        if (o >= sizeof(out)) return -1;
        line = eol ? eol + 1 : NULL;
    }
    if (!done) return -1;
    if (vfs_write_file(path, out, o) != 0) return -1;
    if (was_trusted) lxapps_launcher_allow(path);       /* the owner's own change keeps the permission */
    return 0;
}

/* A shortcut in `dir` (a = NULL: to the built-in app `app`). 0 made, 1 there already, -1 failed. */
static int lxa_write_shortcut_any(const lxapp_t *a, const desktop_app_t *app, const char *dir, char *made, size_t n)
{
    char path[256];
    static char text[1024];
    if (a) {
        snprintf(path, sizeof(path), "%s/%s", dir, a->id);
        snprintf(text, sizeof(text), "[Desktop Entry]\nType=Application\nName=%s\nExec=%s\nIcon=%s\nTerminal=%s\n",
                 a->name, a->exec, a->icon, a->terminal ? "true" : "false");
    } else {
        snprintf(path, sizeof(path), "%s/%s.desktop", dir, app->name);
        snprintf(text, sizeof(text), "[Desktop Entry]\nType=Application\nName=%s\nX-Kryzen-App=%s\n", app->name, app->name);
    }
    if (made && n) snprintf(made, n, "%s", path);
    if (vfs_exists(path)) return 1;
    vfs_mkdir(dir);
    return vfs_write_file(path, text, strlen(text)) == 0 ? 0 : -1;
}

static int lxa_write_shortcut(const lxapp_t *a, const char *dir, char *made, size_t n)
{
    return lxa_write_shortcut_any(a, NULL, dir, made, n);
}

/* Puts a shortcut to app `index` (any desktop app) in `dir`. 0 made, 1 there already. */
int desktop_app_make_shortcut(int index, const char *dir, char *made, size_t n)
{
    desktop_app_t *app = desktop_app_get(index);
    if (!app) return -1;
    return lxa_write_shortcut_any(lxapps_of(app), app, dir, made, n);
}
