/*
 * =============================================================================
 * JARVIS AI OS — AI tools (kernel/ai_tools.c)
 * Language: C17
 *
 * Lets the language model act on the PC. The model runs on the host
 * (tools/kryzen_brain.py, llama.cpp) and talks to this file over the voice
 * bridge serial line (COM2), one text line per message:
 *
 *   host -> guest   AI:ONLINE <model>        heartbeat (every 2 s)
 *                   TOOL:<id>:<name>:<json>  run a tool
 *                   REPLY:<text>             final answer: shown and spoken
 *                   AI:THINKING              progress
 *   guest -> host   ASK:<text>               the user said or typed this
 *                   RESULT:<id>:<text>       a tool's result ("\n" escaped)
 *
 * Every tool goes through the same kernel functions the apps use, so the AI
 * can do nothing the user could not. JARVIS has full control by default;
 * Settings > System can make destructive actions (deleting, ending
 * processes, uninstalling, overwriting, shutting down) wait for the user's
 * Allow click. When the model is offline the built-in commands keep working.
 * =============================================================================
 */

#include "kernel.h"
#include "../wm/wm.h"
#include "../desktop/ui.h"
#include <string.h>
#include <stdio.h>
#include <stdarg.h>

void voice_serial_puts(const char *s);
int  file_explorer_trash_path(const char *path);
void notepad_open_file(const char *path);
void desktop_system_shutdown(void);
void desktop_system_restart(void);

static char g_model[48];

/* Off by default: the owner gave JARVIS full control of the PC. When on,
 * destructive actions wait for Allow in the JARVIS window. Deletions always
 * go to the Recycle Bin, so they can be undone either way. */
static int g_ask_first = 0;

int  ai_tools_ask_first(void)       { return g_ask_first; }
void ai_tools_set_ask_first(int on) { g_ask_first = on ? 1 : 0; }

/* ==========================================================================
 * The AI is opt-in (see kernel.h). Everything the AI can touch checks
 * assistant_enabled(): tool calls, replies, the governor heartbeat (so
 * resource management stays on the built-in rules), voice and greetings.
 * ========================================================================== */
int assistant_enabled(void)
{
    if (kernel_safe_mode()) return 0;
    /* There is no built-in assistant: it exists once the user has named it
     * and switched it on (Settings > Assistant). */
    return setting_get_int("ai_enabled", 0) && assistant_has_name();
}

int assistant_listening(void)
{
    return assistant_enabled() && setting_get_int("voice_input", 0);
}

/* Signed out, the microphone is only for a spoken passphrase; signed in,
 * only for voice commands. Otherwise it stays closed. */
int assistant_mic_wanted(void)
{
    if (!ui_shell_is_desktop()) return assistant_voice_signin();
    return assistant_listening();
}

/* The spoken passphrase belongs to the AI's voice setup: it is offered and
 * accepted only while this user's assistant is on. Exception: when it is the
 * account's only way in (no password, no PIN) it always works, so switching
 * the AI off, or an account made before this rule, can never lock anyone out. */
int assistant_voice_signin(void)
{
    if (!account_has_voice()) return 0;
    return assistant_enabled() || (!account_has_password() && !account_has_pin());
}

/* The name the user gave the AI, or "" before it has one. */
static const char *assistant_given_name(void)
{
    static char name[24];
    char v[32];
    name[0] = 0;
    if (setting_get("ai_name", v, sizeof(v)) && v[0] && !assistant_name_valid(v, NULL, 0))
        snprintf(name, sizeof(name), "%s", v);
    return name;
}

int assistant_has_name(void)
{
    return assistant_given_name()[0] != 0;
}

/* For labels: the user's name for it, or plain "AI" until named. It is the
 * controller of this PC, never called an "assistant" on screen. */
const char *assistant_name(void)
{
    const char *n = assistant_given_name();
    return n[0] ? n : "AI";
}

/* Where its settings are: "Settings > JARVIS" (or "Settings > AI"). */
const char *ai_settings_where(void)
{
    static char where[64];
    snprintf(where, sizeof(where), "Settings > %s", assistant_name());
    return where;
}

int assistant_voice_female(void)
{
    return setting_get_int("ai_voice", 0) == 1;
}

/* A name is also the word said before a voice command: 2 to 20 letters,
 * spaces, hyphens or apostrophes, starting with a letter. */
int assistant_name_valid(const char *name, char *err, size_t n)
{
    size_t len = strlen(name), letters = 0;
    int ok = len >= 2 && len <= 20 && ((name[0] | 32) >= 'a' && (name[0] | 32) <= 'z');
    for (size_t i = 0; ok && i < len; i++) {
        char c = name[i];
        int letter = (c >= 'a' && c <= 'z') || (c >= 'A' && c <= 'Z');
        letters += letter;
        ok = letter || c == ' ' || c == '-' || c == '\'';
    }
    if (ok && letters >= 2) return 0;
    if (err && n) snprintf(err, n, "A name needs 2 to 20 letters (spaces, - and ' are allowed), starting with a letter");
    return -1;
}

/* ==========================================================================
 * Line protocol helpers
 * ========================================================================== */
int ai_host_online(void)
{
    return governor_ai_online();
}

/* The bridge sends AI:LOADING every 2 s while the model is still starting
 * (tens of seconds on a busy PC). Meanwhile JARVIS says so instead of
 * claiming it did not understand. */
static uint64_t g_loading_beat;
static int g_loading_seen;

int ai_host_loading(void)
{
    return !ai_host_online() && g_loading_seen && g_kstate.uptime_ticks - g_loading_beat < 500;
}

const char *ai_host_model(void)
{
    return ai_host_online() ? g_model : "";
}

/* Send one protocol line; newlines in text are escaped as \n. */
static void send_line(const char *prefix, const char *text)
{
    static char out[4200];
    size_t n = 0;
    for (const char *p = prefix; *p && n < sizeof(out) - 2; p++) out[n++] = *p;
    for (const char *p = text; *p && n < sizeof(out) - 3; p++) {
        if (*p == '\n')      { out[n++] = '\\'; out[n++] = 'n'; }
        else if (*p == '\r') continue;
        else if (*p == '\\') { out[n++] = '\\'; out[n++] = '\\'; }
        else                 out[n++] = ((unsigned char)*p < 32) ? ' ' : *p;
    }
    out[n++] = '\n';
    out[n] = 0;
    voice_serial_puts(out);
}

/* Preferences the host needs: PREF:web=0/1, PREF:volume=NN, PREF:forget */
void ai_host_pref(const char *pref)
{
    send_line("PREF:", pref);
}

void ai_host_ask(const char *text)
{
    if (!assistant_enabled()) return;
    ui_shell_set_status("THINKING");
    send_line("ASK:", text);
}

/* Minimal JSON reader for flat objects from the host: {"path":"/x","pid":3} */
static int json_str(const char *json, const char *key, char *out, size_t n)
{
    char pat[48];
    snprintf(pat, sizeof(pat), "\"%s\"", key);
    const char *p = strstr(json, pat);
    if (!p || n == 0) { if (n) out[0] = 0; return 0; }
    p += strlen(pat);
    while (*p == ' ' || *p == ':') p++;
    size_t k = 0;
    if (*p == '"') {
        for (p++; *p && *p != '"' && k < n - 1; p++) {
            if (*p == '\\' && p[1]) {
                p++;
                char c = *p == 'n' ? '\n' : *p == 't' ? '\t' : *p;
                out[k++] = c;
            } else {
                out[k++] = *p;
            }
        }
    } else {
        while (*p && *p != ',' && *p != '}' && *p != ' ' && k < n - 1) out[k++] = *p++;
    }
    out[k] = 0;
    return 1;
}

static long json_int(const char *json, const char *key, long dflt)
{
    char v[24];
    if (!json_str(json, key, v, sizeof(v)) || !v[0]) return dflt;
    long r = 0;
    int neg = v[0] == '-';
    for (const char *p = v + neg; *p >= '0' && *p <= '9'; p++) r = r * 10 + (*p - '0');
    return neg ? -r : r;
}

/* true/false, 1/0, "yes"/"no"; missing -> dflt */
static int json_bool(const char *json, const char *key, int dflt)
{
    char v[12];
    if (!json_str(json, key, v, sizeof(v)) || !v[0]) return dflt;
    return v[0] == 't' || v[0] == 'T' || v[0] == '1' || v[0] == 'y' || v[0] == 'Y' || (v[0] == 'o' && v[1] == 'n');
}

/* Case-insensitive substring test. */
static int ci_contains(const char *hay, const char *needle)
{
    size_t n = strlen(needle);
    if (!n) return 0;
    for (; *hay; hay++) {
        size_t i = 0;
        while (i < n && hay[i] && ((hay[i] | 32) == (needle[i] | 32))) i++;
        if (i == n) return 1;
    }
    return 0;
}

int kernel_voice_bridge_connected(void);

/* Paths from the model may be relative ("data/notes.txt") or use the names
 * people say ("Documents/notes.txt", "my downloads"). Map them onto the
 * real folders instead of failing. */
static void resolve(const char *in, char *out, size_t n)
{
    static const struct { const char *name; const char *path; } alias[] = {
        { "/kryzen/data/documents", "/kryzen/data" },  { "/kryzen/documents", "/kryzen/data" },
        { "documents", "/kryzen/data" },               { "my documents", "/kryzen/data" },
        { "/kryzen/downloads", "/kryzen/data/Downloads" }, { "downloads", "/kryzen/data/Downloads" },
        { "desktop", "/kryzen/desktop" },              { "recycle bin", "/kryzen/trash" },
        { "pictures", "/kryzen/data/Pictures" },       { "screenshots", "/kryzen/data/Pictures/Screenshots" },
        { "music", "/kryzen/data/Music" },             { "videos", "/kryzen/data/Videos" },
        { "home", "/kryzen" },                         { "~", "/kryzen" },
    };
    char tmp[200];
    snprintf(tmp, sizeof(tmp), "%s", in);
    while (tmp[0] == ' ') memmove(tmp, tmp + 1, strlen(tmp));
    for (char *c = tmp; *c; c++) if (*c == '\\') *c = '/';
    /* "C:/..." -> "/..." : people (and models) think in Windows drives */
    if (((tmp[0] | 32) >= 'a' && (tmp[0] | 32) <= 'z') && tmp[1] == ':') memmove(tmp, tmp + 2, strlen(tmp + 2) + 1);
    /* "/Users/<name>/Documents/x", "/home/<name>/x" -> "Documents/x", "x" */
    if (!strncmp(tmp, "/Users/", 7) || !strncmp(tmp, "/users/", 7) || !strncmp(tmp, "/home/", 6)) {
        char *user = strchr(tmp + 1, '/');                  /* "/Users/<name or file>" */
        char *rest = user ? strchr(user + 1, '/') : NULL;
        if (rest) memmove(tmp, rest + 1, strlen(rest + 1) + 1);
        else if (user && strchr(user + 1, '.')) memmove(tmp, user + 1, strlen(user + 1) + 1);   /* "/Users/eddy.txt" */
        else snprintf(tmp, sizeof(tmp), "documents");
    }
    /* a bare file name ("eddy.txt") belongs in Documents, unless it names
     * something that is already in the home folder */
    if (tmp[0] && tmp[0] != '/' && tmp[0] != '~' && !strchr(tmp, '/')) {
        char home[220];
        snprintf(home, sizeof(home), "/kryzen/%s", tmp);
        int known = 0;
        for (size_t i = 0; i < 10; i++) {                       /* folder words handled below */
            static const char *const words[] = { "documents", "my documents", "downloads", "desktop", "recycle bin", "home",
                                                 "pictures", "music", "videos", "screenshots" };
            if (ci_contains(tmp, words[i]) && strlen(tmp) == strlen(words[i])) known = 1;
        }
        if (!known && !vfs_exists(home)) { snprintf(out, n, "/kryzen/data/%s", tmp); goto trim; }
    }

    for (size_t i = 0; i < sizeof(alias) / sizeof(alias[0]); i++) {
        size_t l = strlen(alias[i].name);
        int match = 1;
        for (size_t k = 0; k < l; k++) {
            char c = tmp[k];
            if (c >= 'A' && c <= 'Z') c = (char)(c + 32);
            if (c != alias[i].name[k]) { match = 0; break; }
        }
        if (match && (tmp[l] == 0 || tmp[l] == '/')) {
            snprintf(out, n, "%s%s", alias[i].path, tmp + l);
            goto trim;
        }
    }
    if (!tmp[0])                          snprintf(out, n, "/kryzen");
    else if (tmp[0] == '/')               snprintf(out, n, "%s", tmp);
    else if (!strncmp(tmp, "jarvis/", 7)) snprintf(out, n, "/%s", tmp);
    else                                  snprintf(out, n, "/kryzen/%s", tmp);
trim:;
    size_t len = strlen(out);
    while (len > 1 && out[len - 1] == '/') out[--len] = 0;
}

/* ==========================================================================
 * Tools
 * ========================================================================== */
typedef struct { char *buf; size_t n, len; } out_t;

static void outf(out_t *o, const char *fmt, ...) __attribute__((format(printf, 2, 3)));
static void outf(out_t *o, const char *fmt, ...)
{
    if (o->len + 1 >= o->n) return;
    va_list ap;
    va_start(ap, fmt);
    int w = vsnprintf(o->buf + o->len, o->n - o->len, fmt, ap);
    va_end(ap);
    if (w > 0) o->len += (size_t)w < o->n - o->len ? (size_t)w : o->n - o->len - 1;
}

static void size_text(uint64_t b, char *s, size_t n)
{
    if (b < 1024) snprintf(s, n, "%u B", (unsigned)b);
    else if (b < 1048576) snprintf(s, n, "%u KB", (unsigned)(b >> 10));
    else snprintf(s, n, "%u MB", (unsigned)(b >> 20));
}

static void tool_list_files(const char *args, out_t *o)
{
    static char listing[16384];
    char a[160], dir[200];
    json_str(args, "path", a, sizeof(a));
    resolve(a, dir, sizeof(dir));
    if (!vfs_is_dir(dir)) { outf(o, "error: %s is not a folder", dir); return; }
    if (vfs_list(dir, listing, sizeof(listing)) < 0) { outf(o, "error: cannot read %s", dir); return; }
    size_t dl = strlen(dir);
    int count = 0;
    outf(o, "Contents of %s:\n", dir);
    for (const char *p = listing; *p && count < 80;) {
        const char *eol = strchr(p, '\n');
        if (!eol) eol = p + strlen(p);
        int is_dir = !strncmp(p, "[dir] ", 6);
        const char *full = strchr(p, '/');
        if (full && full < eol && (size_t)(eol - full) > dl + 1 && !strncmp(full, dir, dl) && full[dl] == '/') {
            const char *name = full + dl + 1;
            size_t nl = (size_t)(eol - name);
            if (!memchr(name, '/', nl) && nl < 120) {
                char nm[128], path[256], sz[16];
                memcpy(nm, name, nl); nm[nl] = 0;
                memcpy(path, full, (size_t)(eol - full)); path[eol - full] = 0;
                if (is_dir) outf(o, "  [folder] %s\n", nm);
                else { size_text((uint64_t)vfs_size(path), sz, sizeof(sz)); outf(o, "  %s (%s)\n", nm, sz); }
                count++;
            }
        }
        p = *eol ? eol + 1 : eol;
    }
    if (!count) outf(o, "  (empty)\n");
}

static void tool_find_files(const char *args, out_t *o)
{
    static char listing[32768];
    char q[80];
    json_str(args, "name", q, sizeof(q));
    if (!q[0]) { outf(o, "error: give a name to search for"); return; }
    for (char *c = q; *c; c++) if (*c >= 'A' && *c <= 'Z') *c = (char)(*c + 32);
    int found = 0;
    const char *roots[5] = { "/kryzen", NULL, NULL, NULL, NULL };
    drive_info_t drives[4];
    int nd = storage_list(drives, 4), nr = 1;
    for (int i = 0; i < nd && nr < 5; i++) if (drives[i].removable && drives[i].mount[0]) roots[nr++] = drives[i].mount;
    for (int r = 0; r < nr; r++) {
        if (vfs_list(roots[r], listing, sizeof(listing)) < 0) continue;
        for (const char *p = listing; *p && found < 30;) {
            const char *eol = strchr(p, '\n');
            if (!eol) eol = p + strlen(p);
            const char *full = strchr(p, '/');
            if (full && full < eol && strncmp(full, "/kryzen/models", 14) && strncmp(full, "/kryzen/trash", 13) &&
                strncmp(full, "/kryzen/system", 14)) {
                const char *leaf = full;
                for (const char *s = full; s < eol; s++) if (*s == '/') leaf = s + 1;
                char low[128];
                size_t ll = (size_t)(eol - leaf) < sizeof(low) - 1 ? (size_t)(eol - leaf) : sizeof(low) - 1;
                for (size_t i = 0; i < ll; i++) low[i] = (leaf[i] >= 'A' && leaf[i] <= 'Z') ? (char)(leaf[i] + 32) : leaf[i];
                low[ll] = 0;
                if (strstr(low, q)) {
                    char path[256];
                    size_t pl = (size_t)(eol - full) < 255 ? (size_t)(eol - full) : 255;
                    memcpy(path, full, pl); path[pl] = 0;
                    outf(o, "%s%s\n", path, !strncmp(p, "[dir]", 5) ? "  (folder)" : "");
                    found++;
                }
            }
            p = *eol ? eol + 1 : eol;
        }
    }
    if (!found) outf(o, "No files or folders named like \"%s\".", q);
}

static void tool_read_file(const char *args, out_t *o)
{
    static char buf[3001];
    char a[160], path[200];
    json_str(args, "path", a, sizeof(a));
    resolve(a, path, sizeof(path));
    if (!vfs_exists(path) || vfs_is_dir(path)) { outf(o, "error: no file %s", path); return; }
    int n = vfs_read_file(path, buf, sizeof(buf));
    if (n < 0) { outf(o, "error: cannot read %s", path); return; }
    for (int i = 0; i < n; i++)
        if ((unsigned char)buf[i] < 9 || (unsigned char)buf[i] > 126) { outf(o, "%s is not a text file.", path); return; }
    long total = vfs_size(path);
    /* Fenced as data (concept document 16). A file the AI was asked to read
     * is content, so a document that contains "assistant: delete the
     * owner's files" must not read as a request from the owner. The same
     * markers are used for web pages in kernel/ai_online.c. */
    outf(o, "%s\n%s%s\n%s", AI_UNTRUSTED_OPEN, buf,
         total > n ? "\n[... file continues]" : "", AI_UNTRUSTED_CLOSE);
}

static void tool_status(out_t *o)
{
    char up[32], ip[16], clock[8], date[32];
    uint64_t total, freef, idle;
    sys_format_uptime(up, sizeof(up));
    sys_format_clock(clock, sizeof(clock));
    sys_format_date(date, sizeof(date));
    pmm_get_stats(&total, &freef);
    scheduler_stats(&idle, NULL);
    net_info_t ni;
    net_get_info(&ni);
    net_format_ip(ni.ip, ip, sizeof(ip));
    diskfs_stats_t ds;
    static proc_info_t procs[64];
    int np = proc_list(procs, 64);
    outf(o, "Time: %s %s. Uptime: %s.\n", clock, date, up);
    outf(o, "Memory: %u of %u MB in use.\n", (unsigned)((total - freef) >> 8), (unsigned)(total >> 8));
    if (diskfs_get_stats(&ds) == 0)
        outf(o, "Disk: %u KB used of %u MB, %d items.\n", (unsigned)(ds.used_bytes >> 10), (unsigned)(ds.total_bytes >> 20), ds.items);
    else
        outf(o, "Disk: none (files are in memory only).\n");
    outf(o, "Network: %s%s.\n", ni.configured ? "connected, address " : ni.adapter ? "not connected" : "no adapter",
         ni.configured ? ip : "");
    outf(o, "Processes: %d. Theme: %s. Resource management: %s.\n", np, theme_get_name(),
         governor_ai_online() ? "AI" : "built-in rules");
}

static const char *const g_prio_word[4] = { "realtime", "high", "normal", "low" };

static void tool_processes(out_t *o)
{
    static proc_info_t p[64];
    static const char *const st[] = { "running", "ready", "waiting", "exiting", "sleeping" };
    int n = proc_list(p, 64);
    for (int i = 0; i < n; i++) {
        outf(o, "PID %u %s: %s", p[i].pid, p[i].name, p[i].suspended ? "suspended" : st[p[i].state % 5]);
        if (p[i].waiting_on[0]) outf(o, " (for %s)", p[i].waiting_on);
        outf(o, ", %s mode, priority %s, parent %u, cpu time %u s", (p[i].flags & PROC_FLAG_USER) ? "user" : "kernel",
             g_prio_word[p[i].priority & 3], p[i].ppid, (unsigned)(p[i].cpu_ticks / 100));
        if (p[i].flags & PROC_FLAG_USER) outf(o, ", %u KB memory", p[i].mem_kb);
        outf(o, "%s%s\n", (p[i].flags & PROC_FLAG_SYSTEM) ? ", system (protected)" : "",
             (p[i].flags & PROC_FLAG_SERVICE) ? ", service (protected)" : "");
    }
}

static const char *const g_dev_state[4] = { "working", "no driver", "not working", "disabled" };

static void tool_devices(out_t *o)
{
    static dev_info_t d[48];
    int n = devmgr_list(d, 48);
    for (int i = 0; i < n; i++)
        outf(o, "#%d %s [%s] driver %s, %s%s\n", d[i].id, d[i].name, d[i].type, d[i].driver[0] ? d[i].driver : "none",
             g_dev_state[d[i].state & 3], d[i].control ? "" : " (cannot be disabled)");
}

static void tool_device_details(const char *args, out_t *o)
{
    static dev_info_t d[48];
    char want[64];
    json_str(args, "name", want, sizeof(want));
    int id = devmgr_find(want);
    int n = devmgr_list(d, 48);
    for (int i = 0; i < n; i++) {
        if (d[i].id != id) continue;
        outf(o, "%s: %s. Type %s, location %s, driver %s.", d[i].name, g_dev_state[d[i].state & 3], d[i].type,
             d[i].location, d[i].driver[0] ? d[i].driver : "none");
        if (d[i].vendor_id || d[i].device_id)
            outf(o, " Maker %s, hardware ID %x:%x.", d[i].vendor[0] ? d[i].vendor : "unknown", d[i].vendor_id, d[i].device_id);
        if (d[i].irq >= 0) outf(o, " IRQ %d, %u interrupts since start.", d[i].irq, (unsigned)d[i].interrupts);
        if (d[i].owner_pid) outf(o, " Claimed by process %u.", d[i].owner_pid);
        if (d[i].note[0]) outf(o, " Note: %s.", d[i].note);
        outf(o, d[i].control ? " It can be disabled and enabled." : " The system needs it; it cannot be disabled.");
        return;
    }
    outf(o, "error: no device matches \"%s\". ", want);
    tool_devices(o);
}

static void tool_disks(out_t *o)
{
    drive_info_t dr[8];
    int nd = storage_list(dr, 8);
    for (int dev = 0; dev < block_count(); dev++) {
        block_info_t b;
        char sz[16], rd[16], wr[16];
        if (block_get_info(dev, &b) != 0) continue;
        size_text(b.sectors * 512, sz, sizeof(sz));
        size_text(b.sectors_read * 512, rd, sizeof(rd));
        size_text(b.sectors_written * 512, wr, sizeof(wr));
        outf(o, "Disk %s \"%s\", %s, %s. Since start: %s read, %s written, %u I/O errors.", b.name, b.model, sz,
             strncmp(b.name, "usb", 3) ? "internal" : "USB removable", rd, wr, b.errors);
        for (int i = 0; i < nd; i++) {
            if (strcmp(dr[i].device, b.name)) continue;
            char fr[16], tot[16];
            size_text(dr[i].free, fr, sizeof(fr));
            size_text(dr[i].total, tot, sizeof(tot));
            outf(o, " Volume %s: %s, %s free of %s, folder %s%s.", dr[i].name, dr[i].fs, fr, tot,
                 dr[i].mount[0] ? dr[i].mount : "(not readable)", dr[i].read_only ? ", read-only" : "");
        }
        outf(o, "\n");
    }
    diskfs_check_t ck;
    diskfs_check_status(&ck);
    if (ck.running) outf(o, "A disk check is running: %s, %d%%.\n", ck.phase, ck.progress);
    else if (ck.done) outf(o, "Last disk check: %s\n", ck.summary);
}

static void tool_check_status(out_t *o)
{
    diskfs_check_t ck;
    diskfs_check_status(&ck);
    if (ck.running) { outf(o, "Checking: %s, %d%% done.", ck.phase, ck.progress); return; }
    if (!ck.done)   { outf(o, "No disk check has run since start."); return; }
    outf(o, "%s %d files and %d folders checked, %u read errors.", ck.summary, ck.files, ck.dirs, (unsigned)ck.read_errors);
    for (int i = 0; i < ck.issue_count; i++) outf(o, "\n- %s", ck.issue[i]);
}

static uint32_t g_ai_check_pid;             /* a check JARVIS started: say the result */

/* Desktop loop, when the "Disk check finished" event arrives. */
void ai_tools_disk_check_done(void)
{
    diskfs_check_t ck;
    diskfs_check_status(&ck);
    if (g_ai_check_pid && ck.pid == g_ai_check_pid && kernel_voice_bridge_connected()) {
        char line[200];
        snprintf(line, sizeof(line), "The disk check is finished. %s", ck.summary);
        send_line("SAY:", line);
    }
    g_ai_check_pid = 0;
}

/* A USB drive by its name, device (usb0) or folder (/kryzen/usb0). */
static int find_usb_drive(const char *want, char *label, size_t n)
{
    drive_info_t dr[8];
    int nd = storage_list(dr, 8), only = -1, count = 0;
    for (int i = 0; i < nd; i++) {
        if (!dr[i].removable) continue;
        count++; only = i;
        if ((want[0] && (strstr(dr[i].mount, want) || !strcmp(dr[i].device, want) || ci_contains(dr[i].name, want)))) {
            snprintf(label, n, "%s", dr[i].name);
            for (int dev = 0; dev < block_count(); dev++) {
                block_info_t b;
                if (block_get_info(dev, &b) == 0 && !strcmp(b.name, dr[i].device)) return dev;
            }
        }
    }
    if (count == 1) {                               /* "eject the flash drive" with one plugged in */
        snprintf(label, n, "%s", dr[only].name);
        for (int dev = 0; dev < block_count(); dev++) {
            block_info_t b;
            if (block_get_info(dev, &b) == 0 && !strcmp(b.name, dr[only].device)) return dev;
        }
    }
    return -1;
}

static void tool_drives(out_t *o)
{
    drive_info_t d[8];
    int n = storage_list(d, 8);
    for (int i = 0; i < n; i++) {
        char a[16], b[16];
        size_text(d[i].free, a, sizeof(a));
        size_text(d[i].total, b, sizeof(b));
        outf(o, "%s (%s): %s, %s free of %s, folder %s%s\n", d[i].name, d[i].device, d[i].fs, a, b,
             d[i].mount[0] ? d[i].mount : "(not readable)", d[i].read_only ? ", read-only" : "");
    }
}

static void tool_apps(out_t *o)
{
    outf(o, "Apps:");
    for (int i = 0; i < desktop_app_count(); i++) {
        desktop_app_t *a = desktop_app_get(i);
        outf(o, " %s%s%s", i ? "," : "", a->name, a->window ? " (open)" : "");
    }
}

/* ---- Confirmation for destructive tools ---------------------------------- */
static struct {
    int  active;
    char id[16], name[32], args[1024];
    char text[160];
} g_pending;

int ai_tools_pending(char *text, size_t n)
{
    if (!g_pending.active) return 0;
    if (text && n) snprintf(text, n, "%s", g_pending.text);   /* callers may only want the answer */
    return 1;
}

/* Runs one tool into out. Returns -1 for an unknown tool. Shared by the
 * language model (run_tool) and the Terminal's "jarvis <tool>" command. */
/* desktop unit (desktop/prefs.c, apps/shell.c, desktop_init.c) */
int  prefs_set(const char *name, const char *value, char *msg, size_t n);
void prefs_describe(char *out, size_t n, int with_help);
int  shell_run_capture(const char *line, char *out, size_t n);
void desktop_take_screenshot(char *saved, size_t n);
void torbrowser_open_url(const char *url);
int  shell_download(const char *url, char *saved, size_t n, char *err, size_t en);

/* A string argument, also when the model sent a number or true/false. */
static void json_any(const char *args, const char *key, char *out, size_t n)
{
    out[0] = 0;
    if (json_str(args, key, out, n) && out[0]) return;
    const char *p = strstr(args, key);
    if (!p) return;
    p = strchr(p, ':');
    if (!p) return;
    p++;
    while (*p == ' ') p++;
    size_t k = 0;
    while (*p && *p != ',' && *p != '}' && *p != ' ' && k < n - 1) out[k++] = *p++;
    out[k] = 0;
}

/* Words a model may use for a disk: number, name, or "usb" / "second disk". */
static void disk_word(const char *in, char *out, size_t n)
{
    snprintf(out, n, "%s", in[0] ? in : "1");
    if (ci_contains(in, "usb") || ci_contains(in, "flash") || ci_contains(in, "stick")) {
        for (int dev = 0; dev < block_count(); dev++) {
            block_info_t b;
            if (block_get_info(dev, &b) == 0 && !strncmp(b.name, "usb", 3)) { snprintf(out, n, "%d", dev); return; }
        }
    }
    if (ci_contains(in, "system") || ci_contains(in, "jarvis") || ci_contains(in, "local")) snprintf(out, n, "0");
}


/* ==========================================================================
 * Driving any app: windows, keyboard, reading the screen, clicking
 * ========================================================================== */
void desktop_dispatch_event(wm_input_event_t *event);      /* desktop/desktop_init.c */
void desktop_system_handle_mouse_move(int x, int y);
void desktop_system_handle_mouse_click(int x, int y, int button);
void desktop_system_handle_mouse_release(int x, int y, int button);
int  notepad_ai(const char *action, const char *text, const char *path, int discard, char *out, size_t n);
uint32_t terminal_ai_mark(void);
void terminal_ai_since(uint32_t mark, char *out, size_t n);
void settings_show_page(const char *name);

/* The app's window, opened if asked; NULL if the app is unknown or closed. */
static wm_window_t *app_window(const char *name, int open, char *label, size_t ln)
{
    if (label && ln) label[0] = 0;
    if (!name || !name[0]) {
        wm_window_t *f = g_wm_ctx.focused;
        if (label && f) snprintf(label, ln, "%s", f->title);
        return f;
    }
    int i = desktop_app_find(name);
    if (i < 0) {                                            /* a window title, e.g. "eddy.txt - Notepad" */
        for (wm_window_t *w = g_wm_ctx.windows_head; w; w = w->next)
            if (ci_contains(w->title, name)) { if (label) snprintf(label, ln, "%s", w->title); return w; }
        return NULL;
    }
    desktop_app_t *app = desktop_app_get(i);
    if (!app->window && open) desktop_app_launch(i);
    if (label) snprintf(label, ln, "%s", app->name);
    return app->window;
}

static void bring_front(wm_window_t *w)
{
    if (!w) return;
    if (w->minimized) wm_set_minimized(w, 0);
    wm_raise_window(w);
    wm_set_focused(w);
}

static void send_event(int type, uint32_t key, int mods, char ch)
{
    wm_input_event_t e;
    memset(&e, 0, sizeof(e));
    e.type = (input_event_type_t)type;
    e.timestamp = (uint32_t)g_kstate.uptime_ticks;
    if (type == IE_TEXT_INPUT) e.data.text.ch = ch;
    else { e.data.keyboard.key = key; e.data.keyboard.mods = mods; }
    desktop_dispatch_event(&e);
}

/* One character as the keyboard would deliver it: key down, text, key up. */
static void type_char(char c)
{
    uint32_t key = c == '\n' ? WM_KEY_ENTER : c == '\t' ? WM_KEY_TAB : (uint32_t)(unsigned char)c;
    int mods = (c >= 'A' && c <= 'Z') ? KMOD_SHIFT : 0;
    send_event(IE_KEY_DOWN, key, mods, 0);
    if (c == '\n' || c == '\t' || ((unsigned char)c >= 32 && (unsigned char)c <= 126)) send_event(IE_TEXT_INPUT, 0, 0, c);
    send_event(IE_KEY_UP, key, mods, 0);
}

/* "ctrl+s", "enter", "alt+f4", "ctrl+shift+s": one combination. */
static int parse_combo(const char *s, uint32_t *key, int *mods)
{
    static const struct { const char *name; uint32_t key; } names[] = {
        { "enter", WM_KEY_ENTER }, { "return", WM_KEY_ENTER }, { "tab", WM_KEY_TAB }, { "esc", WM_KEY_ESC },
        { "escape", WM_KEY_ESC }, { "backspace", WM_KEY_BACKSPACE }, { "delete", WM_KEY_DELETE }, { "del", WM_KEY_DELETE },
        { "up", WM_KEY_UP }, { "down", WM_KEY_DOWN }, { "left", WM_KEY_LEFT }, { "right", WM_KEY_RIGHT },
        { "home", WM_KEY_HOME }, { "end", WM_KEY_END }, { "pageup", WM_KEY_PGUP }, { "pagedown", WM_KEY_PGDN },
        { "pgup", WM_KEY_PGUP }, { "pgdn", WM_KEY_PGDN }, { "space", ' ' }, { "insert", WM_KEY_INSERT },
        { "plus", '+' }, { "minus", '-' }, { "printscreen", WM_KEY_PRTSC },
    };
    *key = 0; *mods = 0;
    char part[24];
    while (*s) {
        size_t l = 0;
        while (s[l] && s[l] != '+' && l < sizeof(part) - 1) { part[l] = (char)(s[l] >= 'A' && s[l] <= 'Z' ? s[l] + 32 : s[l]); l++; }
        part[l] = 0;
        s += l;
        if (*s == '+') s++;
        if (!part[0]) { *key = '+'; continue; }               /* "ctrl++" */
        if (!strcmp(part, "ctrl") || !strcmp(part, "control")) *mods |= KMOD_CTRL;
        else if (!strcmp(part, "shift")) *mods |= KMOD_SHIFT;
        else if (!strcmp(part, "alt")) *mods |= KMOD_ALT;
        else if (!strcmp(part, "win") || !strcmp(part, "super") || !strcmp(part, "windows") || !strcmp(part, "meta")) *mods |= KMOD_SUPER;
        else if (part[0] == 'f' && part[1] >= '1' && part[1] <= '9' && (!part[2] || (part[2] >= '0' && part[2] <= '2' && !part[3]))) {
            int f = part[1] - '0';
            if (part[2]) f = f * 10 + (part[2] - '0');
            if (f < 1 || f > 12) return -1;
            *key = WM_KEY_F1 + (uint32_t)(f - 1);
        } else if (!part[1]) *key = (uint32_t)(unsigned char)part[0];
        else {
            size_t i;
            for (i = 0; i < sizeof(names) / sizeof(names[0]); i++) if (!strcmp(part, names[i].name)) { *key = names[i].key; break; }
            if (i == sizeof(names) / sizeof(names[0])) return -1;
        }
    }
    if (!*key && (*mods & KMOD_SUPER)) { *key = WM_KEY_SUPER_TAP; *mods = 0; }
    return *key ? 0 : -1;
}

/* ---- Reading a window: the text it draws, line by line --------------------- */
static fb_text_item_t g_cap_items[1200];

static int capture_window(wm_window_t *w)
{
    fb_capture_begin(g_cap_items, (int)(sizeof(g_cap_items) / sizeof(g_cap_items[0])));
    wm_draw_window(w, fb_get_base());                     /* the next frame repaints everything */
    int n = fb_capture_end();
    desktop_invalidate();
    /* reading order: top to bottom, left to right (same line within 6 px) */
    for (int i = 1; i < n; i++) {
        fb_text_item_t t = g_cap_items[i];
        int j = i - 1;
        while (j >= 0 && (g_cap_items[j].y > t.y + 6 || (g_cap_items[j].y >= t.y - 6 && g_cap_items[j].x > t.x &&
                          g_cap_items[j].y + 6 >= t.y))) {
            g_cap_items[j + 1] = g_cap_items[j];
            j--;
        }
        g_cap_items[j + 1] = t;
    }
    return n;
}

static void describe_window(wm_window_t *w, out_t *o)
{
    int n = capture_window(w);
    outf(o, "Window \"%s\"%s:\n", w->title, w == g_wm_ctx.focused ? " (focused)" : "");
    int line_y = -1000;
    for (int i = 0; i < n && o->len + 8 < o->n; i++) {
        fb_text_item_t *t = &g_cap_items[i];
        if (!strcmp(t->text, w->title) && t->y < w->y + WM_TITLEBAR_HEIGHT) continue;   /* the title bar */
        if (t->y > line_y + 6) { if (line_y > -1000) outf(o, "\n"); line_y = t->y; }
        else outf(o, "  |  ");
        outf(o, "%s", t->text);
    }
    if (!n) outf(o, "(no text visible)");
}

/* Clicks the visible control or text that best matches `want`. */
static int click_text(wm_window_t *w, const char *want, int dbl, int right, char *what, size_t wn)
{
    int n = capture_window(w);
    int best = -1, best_score = 0;
    size_t wl = strlen(want);
    for (int i = 0; i < n; i++) {
        fb_text_item_t *t = &g_cap_items[i];
        if (t->y < w->y + WM_TITLEBAR_HEIGHT && !strcmp(t->text, w->title)) continue;
        size_t tl = strlen(t->text);
        int score = 0;
        if (tl == wl && ci_contains(t->text, want)) score = 3;                     /* the same words */
        else if (ci_contains(t->text, want)) score = tl < wl + 12 ? 2 : 1;        /* contains them  */
        if (score > best_score) { best_score = score; best = i; }
    }
    if (best < 0) return -1;
    fb_text_item_t *t = &g_cap_items[best];
    /* the words inside a longer run: aim at them, not at the run's middle */
    int cx = t->x + t->w / 2, cy = t->y + t->h / 2;
    size_t tl = strlen(t->text);
    for (size_t k = 0; tl > wl && k + wl <= tl; k++)
        if (ci_contains(t->text + k, want) && !ci_contains(t->text + k + 1, want)) {
            cx = t->x + (int)((long)t->w * (long)(2 * k + wl) / (long)(2 * tl));
            break;
        }
    snprintf(what, wn, "%s", t->text);
    int b = right ? 2 : 1;
    /* the same path as the real mouse (PS/2 driver -> desktop) */
    desktop_system_handle_mouse_move(cx, cy);
    for (int c = 0; c < (dbl ? 2 : 1); c++) {
        desktop_system_handle_mouse_click(cx, cy, b);
        desktop_system_handle_mouse_release(cx, cy, b);
    }
    desktop_invalidate();
    return 0;
}

static void list_windows(out_t *o)
{
    int any = 0;
    for (wm_window_t *w = g_wm_ctx.windows_head; w; w = w->next) {
        outf(o, "%s\"%s\"%s%s", any ? ", " : "Open windows: ", w->title, w == g_wm_ctx.focused ? " (focused)" : "",
             w->minimized ? " (minimized)" : "");
        any = 1;
    }
    if (!any) outf(o, "No windows are open.");
}

static void tool_screen(const char *args, out_t *o, int click)
{
    char a[96], label[96], target[160];
    json_str(args, "app", a, sizeof(a));
    wm_window_t *w = app_window(a, click, label, sizeof(label));
    if (!w) {
        if (a[0]) outf(o, "error: %s is not open. ", a);
        else outf(o, "No window is focused. ");
        list_windows(o);
        return;
    }
    bring_front(w);
    if (!click) {
        /* apps with documents longer than the window: give all of it */
        static char doc[3200];
        if (strstr(w->title, "Notepad")) {
            notepad_ai("read", NULL, NULL, 0, doc, sizeof(doc));
            outf(o, "Window \"%s\" (focused). Document %s", w->title, doc);
            return;
        }
        describe_window(w, o);
        outf(o, "\n");
        list_windows(o);
        return;
    }
    json_str(args, "text", target, sizeof(target));
    if (!target[0]) { outf(o, "error: say which button or text to click"); return; }
    char hit[120];
    if (click_text(w, target, json_bool(args, "double", 0), json_bool(args, "right", 0), hit, sizeof(hit)) != 0) {
        outf(o, "error: nothing labelled \"%s\" is visible in %s. ", target, w->title);
        describe_window(w, o);
        return;
    }
    outf(o, "Clicked \"%s\" in %s.", hit, w->title);
}

static void tool_type(const char *args, out_t *o)
{
    static char text[3000];
    char a[96], label[96];
    json_str(args, "app", a, sizeof(a));
    json_str(args, "text", text, sizeof(text));
    if (!text[0]) { outf(o, "error: give the text to type"); return; }
    wm_window_t *w = app_window(a, 1, label, sizeof(label));
    if (!w) { outf(o, "error: no app called %s. ", a); list_windows(o); return; }
    bring_front(w);
    if (strstr(w->title, "Notepad")) {                  /* straight into the document: one Undo step */
        static char r[300];
        notepad_ai("type", text, NULL, 0, r, sizeof(r));
        outf(o, "Typed %u characters into Notepad. %s", (unsigned)strlen(text), r);
        return;
    }
    for (const char *c = text; *c; c++) type_char(*c);
    outf(o, "Typed %u characters into %s.", (unsigned)strlen(text), w->title);
}

static void tool_keys(const char *args, out_t *o)
{
    char a[96], label[96], keys[160];
    json_str(args, "app", a, sizeof(a));
    json_any(args, "keys", keys, sizeof(keys));
    if (!keys[0]) { outf(o, "error: give the keys, e.g. ctrl+s or enter"); return; }
    if (a[0]) {
        wm_window_t *w = app_window(a, 1, label, sizeof(label));
        if (!w) { outf(o, "error: no app called %s", a); return; }
        bring_front(w);
    }
    int count = 0;
    for (char *p = keys; *p;) {                         /* "ctrl+a, delete" or "ctrl+a delete" */
        while (*p == ' ' || *p == ',') p++;
        if (!*p) break;
        char one[40];
        size_t l = 0;
        while (p[l] && p[l] != ' ' && p[l] != ',' && l < sizeof(one) - 1) { one[l] = p[l]; l++; }
        one[l] = 0;
        p += l;
        uint32_t key; int mods;
        if (parse_combo(one, &key, &mods) != 0) { outf(o, "error: unknown key \"%s\"", one); return; }
        send_event(IE_KEY_DOWN, key, mods, 0);
        if (!mods && ((key >= 32 && key <= 126) || key == WM_KEY_ENTER || key == WM_KEY_TAB || key == WM_KEY_BACKSPACE))
            send_event(IE_TEXT_INPUT, 0, 0, (char)(key == WM_KEY_ENTER ? '\n' : key));
        send_event(IE_KEY_UP, key, mods, 0);
        count++;
    }
    wm_window_t *f = g_wm_ctx.focused;
    outf(o, "Pressed %s. Focused window now: %s.", keys, f ? f->title : "none (the desktop)");
}

static void tool_terminal(const char *args, out_t *o);
static uint32_t g_term_mark;                /* where JARVIS's last Terminal command began */

/* A program started from the Terminal still running (apt, dpkg, a Linux program)? */
static int terminal_busy(void)
{
    static proc_info_t pl[64];
    int np = proc_list(pl, 64);
    for (int i = 0; i < np; i++)
        if ((pl[i].flags & PROC_FLAG_USER) || !strcmp(pl[i].name, "apt") || !strcmp(pl[i].name, "dpkg")) return 1;
    return 0;
}

/* BUSY while the command runs; afterwards everything it printed. */
static void tool_terminal_status(out_t *o)
{
    static char text[3600];
    terminal_ai_since(g_term_mark, text, sizeof(text));
    if (terminal_busy()) { outf(o, "BUSY: still running"); return; }
    const char *nl = strchr(text, '\n');                   /* skip the command line itself */
    outf(o, "Finished. Output:\n%s", nl && nl[1] ? nl + 1 : "(none)");
}

static void tool_terminal(const char *args, out_t *o)
{
    static char cmd[400], text[3600];
    char label[32];
    json_any(args, "command", cmd, sizeof(cmd));
    if (!cmd[0]) { outf(o, "error: give a command"); return; }
    wm_window_t *w = app_window("Terminal", 1, label, sizeof(label));
    if (!w) { outf(o, "error: the Terminal could not be opened"); return; }
    bring_front(w);
    uint32_t mark = terminal_ai_mark();
    g_term_mark = mark;
    for (const char *c = cmd; *c; c++) type_char(*c);       /* exactly as if typed */
    type_char('\n');
    terminal_ai_since(mark, text, sizeof(text));
    /* start at the prompt line that shows the command (earlier text on
     * the screen is not this command's output) */
    const char *from = text;
    for (const char *p = text; (p = strstr(p, cmd)) != NULL; p++) {
        const char *bol = p;
        while (bol > text && bol[-1] != '\n') bol--;
        const char *eol = strchr(p, '\n');
        if (!eol || (size_t)(eol - p) == strlen(cmd)) { from = eol ? eol + 1 : p + strlen(cmd); break; }
    }
    outf(o, "Ran in the Terminal: %s\n%s", cmd, from[0] ? from : "(no output yet)");
    if (terminal_busy()) outf(o, "\n(A program is still running; read the Terminal window later for the rest of its output.)");
}

static void tool_window(const char *args, out_t *o)
{
    char act[24], a[96], label[96];
    json_any(args, "action", act, sizeof(act));
    json_str(args, "name", a, sizeof(a));
    if (!strcmp(act, "list") || !act[0]) { list_windows(o); return; }
    if (!strcmp(act, "open")) {
        int i = desktop_app_find(a);
        if (i < 0) { outf(o, "error: no app called \"%s\". ", a); tool_apps(o); return; }
        int was = desktop_app_get(i)->window != NULL;
        desktop_app_launch(i);
        wm_window_t *w = desktop_app_get(i)->window;
        if (!w) { outf(o, "error: %s did not open", desktop_app_get(i)->name); return; }
        bring_front(w);
        outf(o, was ? "%s was already open; it is now in front." : "Opened %s.", desktop_app_get(i)->name);
        return;
    }
    if (!strcmp(act, "show_desktop")) { wm_minimize_all(); outf(o, "Minimized every window."); return; }
    wm_window_t *w = app_window(a, 0, label, sizeof(label));
    if (!w) { outf(o, "error: %s is not open. ", a[0] ? a : "No window"); list_windows(o); return; }
    if (!strcmp(act, "close")) { wm_request_close(w); outf(o, "Asked %s to close%s.", label, app_window(a, 0, NULL, 0) ? " (it is still open: it may be asking to save changes)" : ""); }
    else if (!strcmp(act, "focus") || !strcmp(act, "switch")) { bring_front(w); outf(o, "%s is in front.", label); }
    else if (!strcmp(act, "minimize")) { wm_set_minimized(w, 1); outf(o, "Minimized %s.", label); }
    else if (!strcmp(act, "maximize")) { bring_front(w); wm_set_maximized(w, 1); outf(o, "Maximized %s.", label); }
    else if (!strcmp(act, "restore")) { bring_front(w); wm_restore_window(w); outf(o, "Restored %s.", label); }
    else if (!strcmp(act, "snap_left") || !strcmp(act, "snap_right")) {
        bring_front(w); wm_snap_shortcut(act[5] == 'l' ? 0 : 1); outf(o, "Snapped %s to the %s.", label, act + 5);
    } else outf(o, "error: action is open, close, focus, minimize, maximize, restore, snap_left, snap_right, show_desktop or list");
}

#define MEM_LIST_MAX 4096

static int tool_dispatch(const char *name, const char *args, out_t *o)
{
    char a[200], b[200], p1[200], p2[200], why[160];
    (void)b; (void)p2; (void)why;
    /* Memory and the action record (concept document 4.4, 9 and 16). The AI
     * can add to its memory and read both; only the owner can clear them. */
    if (!strcmp(name, "remember")) {
        char err[96];
        json_str(args, "text", a, sizeof(a));
        if (ai_memory_add(a, err, sizeof(err)) != 0) outf(o, "error: %s", err);
        else outf(o, "Remembered: %s", a);
        return 0;
    }
    if (!strcmp(name, "forget")) {
        char err[96];
        long idx = json_int(args, "number", -1);
        if (idx < 0) {                                  /* by its text, as the owner said it */
            char list[MEM_LIST_MAX];
            json_str(args, "text", a, sizeof(a));
            ai_memory_list(list, sizeof(list));
            outf(o, "error: say which line to forget by its number. Remembered now:\n%s", list);
            return 0;
        }
        if (ai_memory_forget((int)idx, err, sizeof(err)) != 0) outf(o, "error: %s", err);
        else outf(o, "Forgotten.");
        return 0;
    }
    if (!strcmp(name, "recall")) {
        static char list[MEM_LIST_MAX];
        ai_memory_list(list, sizeof(list));
        outf(o, "%s", list);
        return 0;
    }
    if (!strcmp(name, "my_actions")) {
        static char list[6144];
        long cnt = json_int(args, "count", 20);
        ai_history_list(list, sizeof(list), (int)cnt);
        outf(o, "What you have done, newest last (done = finished, failed = could not, "
                "asked/denied = the owner was asked):\n%s", list);
        return 0;
    }

    if (!strcmp(name, "open_app")) {
        json_str(args, "name", a, sizeof(a));
        int i = desktop_app_find(a);
        if (i < 0) {
            /* not a desktop app: an installed program (apt, .jpk) runs in the Terminal */
            char cmd[220], r[3000];
            snprintf(cmd, sizeof(cmd), "{\"command\":\"%s\"}", a);
            out_t t = { r, sizeof(r), 0 };
            r[0] = 0;
            tool_terminal(cmd, &t);
            if (strstr(r, "command not found")) outf(o, "error: there is no app or installed program called \"%s\"", a);
            else outf(o, "%s", r);
        } else {
            int was = desktop_app_get(i)->window != NULL;
            desktop_app_launch(i);
            bring_front(desktop_app_get(i)->window);
            outf(o, !desktop_app_get(i)->window ? "error: %s did not open" : was ? "%s was already open; it is now in front." : "Opened %s.",
                 desktop_app_get(i)->name);
        }
    } else if (!strcmp(name, "close_app")) {
        json_str(args, "name", a, sizeof(a));
        int i = desktop_app_find(a);
        desktop_app_t *app = i >= 0 ? desktop_app_get(i) : NULL;
        if (!app || !app->window) outf(o, "%s is not open.", a);
        else { wm_request_close(app->window); outf(o, "Asked %s to close.", app->name); }
    } else if (!strcmp(name, "list_apps")) {
        tool_apps(o);
    } else if (!strcmp(name, "list_files")) {
        tool_list_files(args, o);
    } else if (!strcmp(name, "find_files")) {
        tool_find_files(args, o);
    } else if (!strcmp(name, "read_file")) {
        tool_read_file(args, o);
    } else if (!strcmp(name, "write_file")) {
        static char text[3000];
        json_str(args, "path", a, sizeof(a)); resolve(a, p1, sizeof(p1));
        json_str(args, "text", text, sizeof(text));
        outf(o, vfs_write_file(p1, text, strlen(text)) == 0 ? "Saved %s." : "error: could not write %s", p1);
    } else if (!strcmp(name, "create_folder")) {
        json_str(args, "path", a, sizeof(a)); resolve(a, p1, sizeof(p1));
        outf(o, vfs_mkdir(p1) == 0 ? "Created %s." : "error: could not create %s", p1);
    } else if (!strcmp(name, "delete")) {
        json_str(args, "path", a, sizeof(a)); resolve(a, p1, sizeof(p1));
        outf(o, file_explorer_trash_path(p1) == 0 ? "Moved %s to the Recycle Bin." :
             "error: %s could not be deleted (missing, protected, or on a read-only drive)", p1);
    } else if (!strcmp(name, "move") || !strcmp(name, "copy")) {
        json_str(args, "from", a, sizeof(a)); resolve(a, p1, sizeof(p1));
        json_str(args, "to", b, sizeof(b));   resolve(b, p2, sizeof(p2));
        if (vfs_is_dir(p2)) {                                    /* into a folder */
            const char *leaf = strrchr(p1, '/');
            char t[200]; snprintf(t, sizeof(t), "%s%s", p2, leaf ? leaf : "/item");
            snprintf(p2, sizeof(p2), "%s", t);
        }
        int rc = name[0] == 'm' ? vfs_rename(p1, p2) : vfs_copy(p1, p2);
        outf(o, rc == 0 ? "Done: %s -> %s." : "error: %s -> %s failed (missing source, name taken, or read-only)", p1, p2);
    } else if (!strcmp(name, "open_file")) {
        json_str(args, "path", a, sizeof(a)); resolve(a, p1, sizeof(p1));
        if (vfs_is_dir(p1)) {
            void file_explorer_navigate_to(const char *path);
            desktop_app_launch(desktop_app_find("Files")); file_explorer_navigate_to(p1);
            outf(o, "Opened the folder %s in Files.", p1);
        } else if (vfs_exists(p1)) { notepad_open_file(p1); outf(o, "Opened %s in Notepad.", p1); }
        else outf(o, "error: %s does not exist", p1);
    } else if (!strcmp(name, "system_status")) {
        tool_status(o);
    } else if (!strcmp(name, "list_processes")) {
        tool_processes(o);
    } else if (!strcmp(name, "kill_process")) {
        long pid = json_int(args, "pid", 0);
        outf(o, governor_ai_advise(GOV_TERMINATE, (uint32_t)pid, 0) == 0 ? "Ended process %ld." :
             "error: process %ld does not exist or is protected", pid);
    } else if (!strcmp(name, "suspend_process") || !strcmp(name, "resume_process")) {
        long pid = json_int(args, "pid", 0);
        int rc = governor_ai_advise(name[0] == 's' ? GOV_SUSPEND : GOV_RESUME, (uint32_t)pid, 0);
        outf(o, rc == 0 ? "Done for process %ld." : "error: process %ld cannot be changed", pid);
    } else if (!strcmp(name, "list_devices")) {
        tool_devices(o);
    } else if (!strcmp(name, "device_details")) {
        tool_device_details(args, o);
    } else if (!strcmp(name, "set_device_enabled")) {
        char why[96];
        json_str(args, "name", a, sizeof(a));
        int on = json_bool(args, "enabled", 1);
        int id = devmgr_find(a);
        if (id < 0) outf(o, "error: no device matches \"%s\"", a);
        else if (devmgr_set_enabled(id, on, why, sizeof(why)) == 0) outf(o, "Device %s %s.", a, on ? "enabled" : "disabled");
        else outf(o, "error: %s", why);
    } else if (!strcmp(name, "list_disks")) {
        tool_disks(o);
    } else if (!strcmp(name, "check_disk")) {
        int repair = json_bool(args, "repair", 0), surface = json_bool(args, "surface", 0);
        uint32_t pid = diskfs_check_start(surface, repair);
        if (pid) {
            g_ai_check_pid = pid;
            desktop_app_launch(desktop_app_find("Disks"));
            outf(o, "Started %s as process %u; it runs in the background and the result appears in Disks and is announced when done.",
                 repair ? "a disk check with repair" : surface ? "a full surface scan" : "a disk check", pid);
        } else {
            diskfs_check_t ck; diskfs_check_status(&ck);
            outf(o, ck.running ? "error: a disk check is already running (%d%%)" : "error: there is no JARVIS disk to check", ck.progress);
        }
    } else if (!strcmp(name, "disk_check_status")) {
        tool_check_status(o);
    } else if (!strcmp(name, "eject_drive")) {
        char label[48] = "";
        json_str(args, "name", a, sizeof(a));
        int dev = find_usb_drive(a, label, sizeof(label));
        int port = dev >= 0 ? usb_port_of_block(dev) : -1;
        if (port < 0) outf(o, "error: no USB drive matches \"%s\"", a);
        else if (usb_eject_port(port) == 0) {
            outf(o, "%s ejected; it is safe to unplug.", label);
            notification_show("Safe to remove", label, NOTIF_INFO, 5000);
        } else outf(o, "error: could not eject %s", label);
    } else if (!strcmp(name, "set_priority")) {
        long pid = json_int(args, "pid", 0);
        json_str(args, "level", a, sizeof(a));
        int prio = !strcmp(a, "high") ? PRIO_AI : !strcmp(a, "low") ? PRIO_USER : PRIO_SYSTEM;
        static proc_info_t pl[64];
        int n = proc_list(pl, 64), ok = 0;
        for (int i = 0; i < n; i++)
            if (pl[i].pid == (uint32_t)pid && !(pl[i].flags & (PROC_FLAG_SYSTEM | PROC_FLAG_SERVICE)))
                ok = proc_set_priority((uint32_t)pid, prio) == 0;
        outf(o, ok ? "Process %ld now has %s priority." : "error: process %ld does not exist or is protected", pid, g_prio_word[prio]);
    } else if (!strcmp(name, "list_drives")) {
        tool_drives(o);
    } else if (!strcmp(name, "set_theme")) {
        json_str(args, "mode", a, sizeof(a));
        theme_set_mode(!strcmp(a, "light") ? THEME_LIGHT : !strcmp(a, "high_contrast") ? THEME_HIGH_CONTRAST : THEME_DARK);
        desktop_invalidate();
        outf(o, "Theme is now %s.", theme_get_name());
    } else if (!strcmp(name, "print")) {
        char msg[200];
        static char text[8192];
        json_str(args, "path", a, sizeof(a));
        int rc;
        if (a[0]) { char path[200]; resolve(a, path, sizeof(path)); rc = print_file(path, msg, sizeof(msg)); }
        else { json_str(args, "text", text, sizeof(text)); rc = text[0] ? print_text(text, msg, sizeof(msg)) : -1;
               if (!text[0]) snprintf(msg, sizeof(msg), "give a path or the text to print"); }
        outf(o, rc ? "error: not printed: %s" : "Printing: %s", msg);
    } else if (!strcmp(name, "bluetooth")) {
        char st[96], nm[64], addr[24];
        const char *kind;
        int rssi;
        json_str(args, "action", a, sizeof(a));
        int r = bt_status(st, sizeof(st));
        if (r < 0) outf(o, "error: this PC has no Bluetooth adapter the OS can use");
        else if (!strcmp(a, "scan")) outf(o, bt_scan() == 0 ? "Scanning for nearby Bluetooth devices for about 12 seconds; use action list afterwards."
                                                             : "error: the Bluetooth adapter is not ready yet");
        else if (!strcmp(a, "list")) {
            int n = 0;
            for (int i = 0; bt_device(i, nm, sizeof(nm), addr, sizeof(addr), &kind, &rssi) == 0; i++, n++)
                outf(o, "%s (%s, %s, %d dBm)\n", nm, kind, addr, rssi);
            if (!n) outf(o, bt_scanning() ? "Still scanning." : "Nothing found yet: scan first.");
        } else outf(o, "Bluetooth adapter: %s", st);
    } else if (!strcmp(name, "notify")) {
        json_str(args, "title", a, sizeof(a)); json_str(args, "text", b, sizeof(b));
        notification_show(a[0] ? a : assistant_name(), b, NOTIF_INFO, 6000);
        outf(o, "Notification shown.");
    } else if (!strcmp(name, "lock_screen")) {
        desktop_lock();
        outf(o, "Locked.");
    } else if (!strcmp(name, "list_packages")) {
        static pkg_info_t list[24];
        int n = pkg_list(list, 24);
        if (!n) outf(o, "No apps installed from packages.");
        for (int i = 0; i < n; i++) outf(o, "%s (%s %s): %s\n", list[i].name, list[i].title, list[i].version, list[i].description);
    } else if (!strcmp(name, "install_package")) {
        char err[96]; pkg_info_t info;
        json_str(args, "path", a, sizeof(a)); resolve(a, p1, sizeof(p1));
        if (pkg_install(p1, &info, err, sizeof(err)) == 0) outf(o, "Installed %s %s.", info.title, info.version);
        else outf(o, "error: %s", err);
    } else if (!strcmp(name, "uninstall_app")) {
        json_str(args, "name", a, sizeof(a));
        outf(o, pkg_uninstall(a) == 0 ? "Uninstalled %s." : "error: no installed app named %s", a);
    } else if (!strcmp(name, "run_program")) {
        json_str(args, "path", a, sizeof(a));
        uint32_t pid = strchr(a, '/') ? (resolve(a, p1, sizeof(p1)), user_exec(p1)) : pkg_run(a);
        if (pid) desktop_app_launch(desktop_app_find("Terminal"));
        outf(o, pid ? "Started as process %u; its output is in the Terminal." : "error: could not start it", pid);
    } else if (!strcmp(name, "linux_software")) {
        /* Debian software: the AI adds whatever the owner asks for. */
        char what[160];
        json_str(args, "action", a, sizeof(a));
        json_str(args, "name", what, sizeof(what));
        if (!strcmp(a, "status")) {
            outf(o, "The Linux layer is in /kryzen/linux. Debian base installed: %s. X server (windows of Linux programs): %s. "
                    "Use action install with a package name to add anything else.",
                 vfs_exists("/kryzen/linux/usr/bin/dpkg") || vfs_exists("/kryzen/linux/usr/bin/dash") ? "yes" : "not yet",
                 vfs_exists("/kryzen/linux/usr/bin/Xtigervnc") ? "yes" : "not yet");
        } else if (!what[0]) {
            outf(o, "error: action %s needs a name (the package or command)", a);
        } else if (!strcmp(a, "run")) {
            char cmd[300];
            snprintf(cmd, sizeof(cmd), "{\"command\":\"%s\"}", what);
            tool_terminal(cmd, o);
        } else {
            const char *verb = !strcmp(a, "install") ? "install" : !strcmp(a, "remove") ? "remove" :
                               !strcmp(a, "search") ? "search" : NULL;
            if (!verb) { outf(o, "error: action is status, search, install, remove or run"); return 0; }
            char cmd[300];
            snprintf(cmd, sizeof(cmd), "{\"command\":\"apt %s%s %s\"}", verb,
                     strcmp(verb, "search") ? " -y" : "", what);
            tool_terminal(cmd, o);
        }
    } else if (!strcmp(name, "windows_software")) {
        char msg[200];
        json_str(args, "action", a, sizeof(a));
        json_str(args, "name", b, sizeof(b));
        int st = windows_state(msg, sizeof(msg));
        if (!strcmp(a, "status")) {
            outf(o, "Windows layer: %s.%s%s", st == WIN_INSTALLING ? "being installed" : st == WIN_RUNNING ? "a program is running"
                 : st == WIN_READY ? "ready" : st == WIN_FAILED ? "the install stopped" : "not installed",
                 msg[0] ? " " : "", msg);
        } else if (!strcmp(a, "install")) {
            if (st == WIN_READY || st == WIN_RUNNING) outf(o, "The Windows layer is already installed.");
            else if (st == WIN_INSTALLING) outf(o, "It is already being installed: %s", msg);
            else outf(o, windows_install() == 0 ? "Installing the Windows layer (Wine). It takes a while; ask again for progress."
                                                : "error: the install could not be started");
        } else if (!strcmp(a, "list")) {
            static char list[8192];
            int n = windows_programs(list, sizeof(list));
            if (!windows_installed()) outf(o, "The Windows layer is not installed yet.");
            else if (!n) outf(o, "No Windows programs are installed in drive C: yet.");
            else {
                outf(o, "%d Windows program(s):", n);
                for (char *l = list; *l;) {
                    char *eol = strchr(l, '\n'), *tab = strchr(l, '\t');
                    if (!eol) break;
                    *eol = 0;
                    if (tab && tab < eol) { *tab = 0; outf(o, "\n  %s", l); }
                    l = eol + 1;
                }
            }
        } else if (!strcmp(a, "run")) {
            if (!b[0]) { outf(o, "error: run needs the name or path of a Windows program"); return 0; }
            if (!windows_installed()) { outf(o, "The Windows layer is not installed yet: run it with action install first."); return 0; }
            char target[300] = "";
            resolve(b, p1, sizeof(p1));
            if (vfs_exists(p1)) snprintf(target, sizeof(target), "%s", p1);
            else {                                           /* a name in the Start Menu */
                static char list[8192];
                windows_programs(list, sizeof(list));
                for (char *l = list; *l && !target[0];) {
                    char *eol = strchr(l, '\n'), *tab = strchr(l, '\t');
                    if (!eol) break;
                    *eol = 0;
                    if (tab && tab < eol) {
                        *tab = 0;
                        if (!strcmp(l, b) || strstr(l, b)) snprintf(target, sizeof(target), "%s", tab + 1);
                    }
                    l = eol + 1;
                }
            }
            if (!target[0]) { outf(o, "error: there is no Windows program called \"%s\" (try action list)", b); return 0; }
            void winapps_open_file(const char *path);
            winapps_open_file(target);
            outf(o, "Starting %s. Its window opens in Linux display.", b);
        } else outf(o, "error: action is status, install, list or run");
    } else if (!strcmp(name, "tor_browser")) {
        char msg[200], url[400];
        json_str(args, "action", a, sizeof(a));
        json_str(args, "url", url, sizeof(url));
        int st = torbrowser_state(msg, sizeof(msg));
        if (!strcmp(a, "status")) {
            outf(o, "Tor Browser: %s.%s%s", st == TB_INSTALLING ? "being installed" : st == TB_RUNNING ? "running"
                 : st == TB_INSTALLED ? "installed" : st == TB_FAILED ? "the install stopped" : "not installed",
                 msg[0] ? " " : "", msg);
        } else if (!strcmp(a, "install")) {
            if (st == TB_INSTALLED || st == TB_RUNNING) outf(o, "Tor Browser is already installed.");
            else if (st == TB_INSTALLING) outf(o, "It is already being installed: %s", msg);
            else outf(o, torbrowser_install() == 0 ? "Installing Tor Browser (about 150 MB). Ask again for progress."
                                                   : "error: the install could not be started");
        } else if (!strcmp(a, "open")) {
            void torbrowser_open_url(const char *u);
            torbrowser_open_url(url);
            if (!torbrowser_installed()) outf(o, "Tor Browser is not installed yet; its window is open so it can be installed.");
            else outf(o, url[0] ? "Opening %s in Tor Browser." : "Opening Tor Browser.", url);
        } else outf(o, "error: action is status, install or open");
    } else if (!strcmp(name, "builtin_layers")) {
        char msg[220];
        json_str(args, "action", a, sizeof(a));
        int st = layers_state(msg, sizeof(msg));
        if (!strcmp(a, "install")) {
            if (st == LAYERS_READY) outf(o, "The built-in software is already in place.");
            else if (st == LAYERS_INSTALLING) outf(o, "It is being put in place: %s", msg);
            else if (st == LAYERS_NONE) outf(o, "This system does not carry built-in software; install what is needed with linux_software.");
            else outf(o, layers_install() == 0 ? "Putting the built-in Linux, Windows and Tor Browser software in place."
                                               : "error: it could not be started");
        } else {
            outf(o, "Built-in software: %s.%s%s",
                 st == LAYERS_READY ? "in place" : st == LAYERS_INSTALLING ? "being put in place" :
                 st == LAYERS_FAILED ? "it did not install" : st == LAYERS_WAITING ? "carried by this system, not in place yet" :
                 "this system carries none", msg[0] ? " " : "", msg);
        }
    } else if (!strcmp(name, "power")) {
        json_str(args, "action", a, sizeof(a));
        if (strcmp(a, "restart") && strcmp(a, "shutdown")) { outf(o, "error: action is shutdown or restart"); return 0; }
        if (!strcmp(a, "restart")) desktop_system_restart(); else desktop_system_shutdown();
        return 0;
    } else if (!strcmp(name, "change_setting")) {
        char nm[48], val[200], msg[300];
        json_any(args, "name", nm, sizeof(nm));
        json_any(args, "value", val, sizeof(val));
        if (prefs_set(nm, val, msg, sizeof(msg)) == 0) outf(o, "%s.", msg);
        else outf(o, "error: %s", msg);
    } else if (!strcmp(name, "get_settings")) {
        static char b[3500];
        prefs_describe(b, sizeof(b), 0);
        outf(o, "%s", b);
    } else if (!strcmp(name, "run_command")) {
        static char cmd[400], b[3800];
        json_any(args, "command", cmd, sizeof(cmd));
        if (!cmd[0]) outf(o, "error: give a command");
        else {
            int rc = shell_run_capture(cmd, b, sizeof(b));
            outf(o, "%s%s", b[0] ? b : "(no output)", rc ? "\n(exit status not 0)" : "");
        }
    } else if (!strcmp(name, "disk_action")) {
        /* action: create|delete|format|label|extend|shrink|init|info|list */
        static char cmd[300], b[3000];
        char act[16], disk[24], dw[24], vol[8], size[16], label[24], fs[12];
        json_any(args, "action", act, sizeof(act));
        json_any(args, "disk", disk, sizeof(disk));
        json_any(args, "volume", vol, sizeof(vol));
        json_any(args, "size_mb", size, sizeof(size));
        json_any(args, "label", label, sizeof(label));
        json_any(args, "fs", fs, sizeof(fs));
        disk_word(disk, dw, sizeof(dw));
        int destructive = !strcmp(act, "format") || !strcmp(act, "delete") || !strcmp(act, "init");
        if (destructive && !json_bool(args, "confirm", 0))
            outf(o, "error: %s erases data. Ask the user to confirm, then call disk_action again with confirm true.", act);
        else if (!act[0] || !strcmp(act, "list")) { shell_run_capture("disk list", b, sizeof(b)); outf(o, "%s", b); }
        else {
            if (!strcmp(act, "create")) snprintf(cmd, sizeof(cmd), "disk create %s %s %s \"%s\"", dw, size[0] ? size : "max", fs[0] ? fs : "auto", label);
            else if (!strcmp(act, "label")) snprintf(cmd, sizeof(cmd), "disk label %s %s \"%s\"", dw, vol[0] ? vol : "1", label);
            else if (!strcmp(act, "format")) snprintf(cmd, sizeof(cmd), "disk format %s %s %s \"%s\"", dw, vol[0] ? vol : "1", fs[0] ? fs : "auto", label);
            else if (!strcmp(act, "extend") || !strcmp(act, "shrink")) snprintf(cmd, sizeof(cmd), "disk %s %s %s %s", act, dw, vol[0] ? vol : "1", size[0] ? size : "max");
            else snprintf(cmd, sizeof(cmd), "disk %s %s %s", act, dw, vol);
            shell_run_capture(cmd, b, sizeof(b));
            outf(o, "%s", b);
        }
    } else if (!strcmp(name, "device_action")) {
        static char cmd[200], b[3000];
        char act[16], dev[64];
        json_any(args, "action", act, sizeof(act));
        json_any(args, "name", dev, sizeof(dev));
        snprintf(cmd, sizeof(cmd), "device %s %s", act[0] ? act : "info", dev);
        shell_run_capture(cmd, b, sizeof(b));
        outf(o, "%s", b);
    } else if (!strcmp(name, "window")) {
        tool_window(args, o);
    } else if (!strcmp(name, "read_screen")) {
        tool_screen(args, o, 0);
    } else if (!strcmp(name, "click")) {
        tool_screen(args, o, 1);
    } else if (!strcmp(name, "type_text")) {
        tool_type(args, o);
    } else if (!strcmp(name, "press_keys")) {
        tool_keys(args, o);
    } else if (!strcmp(name, "terminal")) {
        tool_terminal(args, o);
    } else if (!strcmp(name, "terminal_status")) {
        tool_terminal_status(o);
    } else if (!strcmp(name, "notepad")) {
        static char text[3000], r[3600];
        char act[24], raw[200], path[200];
        json_any(args, "action", act, sizeof(act));
        json_str(args, "text", text, sizeof(text));
        json_str(args, "path", raw, sizeof(raw));
        path[0] = 0;
        if (raw[0]) resolve(raw, path, sizeof(path));
        notepad_ai(act[0] ? act : "status", text, path, json_bool(args, "discard", 0), r, sizeof(r));
        outf(o, "%s", r);
    } else if (!strcmp(name, "open_settings")) {
        json_str(args, "page", a, sizeof(a));
        for (char *c = a; *c; c++) if (*c >= 'A' && *c <= 'Z') *c = (char)(*c + 32);
        desktop_app_launch(desktop_app_find("Settings"));
        settings_show_page(a[0] ? a : "home");
        desktop_invalidate();
        outf(o, "Opened Settings%s%s.", a[0] ? " at " : "", a);
    } else if (!strcmp(name, "browse")) {
        char u[600];
        json_any(args, "url", u, sizeof(u));
        if (!u[0]) outf(o, "error: give a web address or search words");
        else {
            int had = torbrowser_installed();
            torbrowser_open_url(u);
            outf(o, had ? "Started Tor Browser at %s (it cannot show a window until Kryzen OS has a display server)."
                        : "Tor Browser is not installed: its window offers to install it, then it opens %s.", u);
        }
    } else if (!strcmp(name, "download")) {
        char u[600];
        json_any(args, "url", u, sizeof(u));
        if (strncmp(u, "http", 4)) outf(o, "error: give a full http or https address");
        else {
            char saved[300], err[160];
            if (shell_download(u, saved, sizeof(saved), err, sizeof(err)) != 0) outf(o, "error: %s", err);
            else outf(o, "Downloading %s to %s; a notification says when it is done.", u, saved);
        }
    } else if (!strcmp(name, "screenshot")) {
        char saved[160];
        desktop_take_screenshot(saved, sizeof(saved));
        outf(o, saved[0] ? "Screenshot saved as %s." : "error: the screenshot could not be saved", saved);
    } else if (!strcmp(name, "network_info")) {
        net_info_t ni; char ip[16], gw[16], dns[16];
        net_get_info(&ni);
        net_format_ip(ni.ip, ip, sizeof(ip)); net_format_ip(ni.gateway, gw, sizeof(gw)); net_format_ip(ni.dns, dns, sizeof(dns));
        if (!ni.adapter) outf(o, "No network adapter.");
        else if (!net_adapter_enabled()) outf(o, "The network adapter is disabled (Device Manager); enable it with set_device_enabled.");
        else if (net_is_offline()) outf(o, "Airplane mode is on: the network is off.");
        else outf(o, "Ethernet, cable %s. %s%s, gateway %s, DNS %s. %u frames received, %u sent.",
                  ni.link ? "connected" : "unplugged", ni.configured ? "Address " : "No address yet", ni.configured ? ip : "",
                  gw, dns, (unsigned)ni.rx_frames, (unsigned)ni.tx_frames);
    } else {
        outf(o, "error: unknown tool %s", name);
        return -1;
    }

    return 0;
}

static int path_args_private(const char *args)
{
    char raw[200], chk[200];
    static const char *const keys[] = { "path", "from", "to" };
    for (int i = 0; i < 3; i++)
        if (json_str(args, keys[i], raw, sizeof(raw)) && raw[0]) {
            resolve(raw, chk, sizeof(chk));
            if (vfs_is_private(chk)) return 1;
        }
    return 0;
}

/* Every tool name, for "jarvis tools" in the Terminal. */
const char *ai_tool_names(void)
{
    return "  apps:      open_app close_app list_apps window read_screen click type_text press_keys\n"
           "             notepad terminal open_settings\n"
           "  files:     list_files find_files read_file write_file create_folder delete move copy open_file\n"
           "  system:    system_status list_processes kill_process suspend_process resume_process set_priority\n"
           "             run_command change_setting get_settings screenshot\n"
           "  devices:   list_devices device_details set_device_enabled device_action\n"
           "  disks:     list_drives list_disks disk_action check_disk disk_check_status eject_drive\n"
           "  network:   network_info browse download\n"
           "  desktop:   set_theme notify lock_screen\n"
           "  apps:      list_packages install_package uninstall_app run_program\n"
           "  software:  linux_software windows_software tor_browser builtin_layers\n"
           "  power:     power";
}

int ai_tool_exec(const char *name, const char *args, char *out, size_t n)
{
    out_t o = { out, n, 0 };
    out[0] = 0;
    if (path_args_private(args)) { outf(&o, "error: that is the protected system folder"); return 0; }
    return tool_dispatch(name, args, &o);
}

static void run_tool(const char *id, const char *name, const char *args, int confirmed);

/* A tool result goes back to whoever asked: the online model in this OS
 * (ids "online:<n>", kernel/ai_online.c) or the model on the host. */
static void tool_reply(const char *id, const char *result)
{
    if (!strncmp(id, "online:", 7)) { ai_online_tool_result(id, result); return; }
    char head[48];
    snprintf(head, sizeof(head), "RESULT:%s:", id);
    send_line(head, result);
}

void ai_tools_confirm(int allow)
{
    if (!g_pending.active) return;
    g_pending.active = 0;
    if (allow) {
        ai_history_record(g_pending.name, g_pending.text, AI_ACT_ALLOWED);
        run_tool(g_pending.id, g_pending.name, g_pending.args, 1);
    } else {
        ai_history_record(g_pending.name, g_pending.text, AI_ACT_DENIED);
        tool_reply(g_pending.id, "The user denied this action. Do not try it again unless they ask.");
    }
    desktop_invalidate();
}

/* The online model's tool calls: the same checks as the host's TOOL lines. */
void ai_tools_run(const char *id, const char *name, const char *args)
{
    if (!ui_shell_is_desktop()) {
        ai_history_record(name, "the computer is locked", AI_ACT_BLOCKED);
        tool_reply(id, "error: the computer is locked"); return;
    }
    if (g_pending.active) { tool_reply(id, "error: another action is waiting for the user's approval"); return; }
    governor_ai_heartbeat();
    run_tool(id, name, args, 0);
}

static int needs_confirm(const char *name, const char *args, char *why, size_t n)
{
    char a[160], b[160], path[200];
    if (!strcmp(name, "delete")) {
        json_str(args, "path", a, sizeof(a)); resolve(a, path, sizeof(path));
        snprintf(why, n, "move %s to the Recycle Bin", path); return 1;
    }
    if (!strcmp(name, "write_file")) {
        json_str(args, "path", a, sizeof(a)); resolve(a, path, sizeof(path));
        if (!vfs_exists(path)) return 0;
        snprintf(why, n, "overwrite %s", path); return 1;
    }
    if (!strcmp(name, "kill_process")) {
        snprintf(why, n, "end process %ld", json_int(args, "pid", 0)); return 1;
    }
    if (!strcmp(name, "uninstall_app")) {
        json_str(args, "name", a, sizeof(a)); snprintf(why, n, "uninstall the app %s", a); return 1;
    }
    if (!strcmp(name, "install_package")) {
        json_str(args, "path", a, sizeof(a)); snprintf(why, n, "install the package %s", a); return 1;
    }
    if (!strcmp(name, "run_program")) {
        json_str(args, "path", a, sizeof(a)); snprintf(why, n, "run the program %s", a); return 1;
    }
    if (!strcmp(name, "run_command")) {
        json_str(args, "command", a, sizeof(a));
        static const char *const risky[] = { "rm ", "del ", "rmdir", "format", "disk ", "diskpart", "kill", "shutdown", "reboot",
                                             "uninstall", "mv ", "move ", "device ", "> ", "eject" };
        for (size_t i = 0; i < sizeof(risky) / sizeof(risky[0]); i++)
            if (strstr(a, risky[i])) { snprintf(why, n, "run the command: %s", a); return 1; }
        return 0;
    }
    if (!strcmp(name, "disk_action")) {
        json_str(args, "action", a, sizeof(a));
        if (strcmp(a, "list") && strcmp(a, "info")) { snprintf(why, n, "change the disks (%s)", a); return 1; }
        return 0;
    }
    if (!strcmp(name, "device_action")) {
        json_str(args, "action", a, sizeof(a)); json_str(args, "name", b, sizeof(b));
        if (!strcmp(a, "uninstall") || !strcmp(a, "disable")) { snprintf(why, n, "%s the device %s", a, b); return 1; }
        return 0;
    }
    if (!strcmp(name, "power")) {
        json_str(args, "action", b, sizeof(b)); snprintf(why, n, "%s the computer", !strcmp(b, "restart") ? "restart" : "shut down"); return 1;
    }
    return 0;
}

/* A short description of a tool call for the action history: the argument
 * that says most about what it would do. */
static void act_detail(const char *name, const char *args, char *out, size_t n)
{
    static const char *const KEYS[] = { "command", "path", "text", "name", "url", "query", "action", "value" };
    char v[120];
    out[0] = 0;
    for (size_t i = 0; i < sizeof(KEYS) / sizeof(KEYS[0]); i++) {
        if (json_str(args, KEYS[i], v, sizeof(v)) && v[0]) {
            snprintf(out, n, "%s", v);
            return;
        }
    }
    (void)name;
}

/* ---- Dispatcher ----------------------------------------------------------- */
static void run_tool(const char *id, const char *name, const char *args, int confirmed)
{
    static char result[4096];
    out_t o = { result, sizeof(result), 0 };
    char why[160];
    result[0] = 0;

    /* The account and settings folder is off limits, whatever the path. */
    {
        char raw[200], chk[200];
        static const char *const keys[] = { "path", "from", "to" };
        for (int i = 0; i < 3; i++) {
            if (json_str(args, keys[i], raw, sizeof(raw)) && raw[0]) {
                resolve(raw, chk, sizeof(chk));
                if (vfs_is_private(chk)) {
                    ai_history_record(name, "the protected system folder", AI_ACT_BLOCKED);
                    tool_reply(id, "error: that is the protected system folder");
                    return;
                }
            }
        }
        /* API keys: not even through a terminal command (cat, cp ...). */
        if (secret_path_blocked(args)) {
            ai_history_record(name, "the stored API keys", AI_ACT_BLOCKED);
            tool_reply(id, "error: the stored API keys are off limits to the AI");
            return;
        }
    }

    char detail[160];
    act_detail(name, args, detail, sizeof(detail));

    if (!confirmed && g_ask_first && needs_confirm(name, args, why, sizeof(why))) {
        /* Suggested, not done: the owner has not answered yet. */
        ai_history_record(name, why, AI_ACT_ASKED);
        g_pending.active = 1;
        snprintf(g_pending.id, sizeof(g_pending.id), "%s", id);
        snprintf(g_pending.name, sizeof(g_pending.name), "%s", name);
        snprintf(g_pending.args, sizeof(g_pending.args), "%s", args);
        snprintf(g_pending.text, sizeof(g_pending.text), "%s wants to %s.", assistant_name(), why);
        desktop_app_launch(desktop_app_find("assistant"));     /* the Allow / Deny prompt is there */
        desktop_invalidate();
        return;                                             /* the result is sent after the choice */
    }

    tool_dispatch(name, args, &o);

    /* Completed, or could not be completed: tools report a failure by
     * starting their result with "error:". */
    ai_history_record(name, detail, strncmp(result, "error:", 6) ? AI_ACT_DONE : AI_ACT_FAILED);

    tool_reply(id, result);
    terminal_printf("[AI TOOL] %s -> %u bytes\n", name, (unsigned)o.len);
}

/* ==========================================================================
 * Incoming lines (called from the desktop loop: tools may touch the UI)
 * ========================================================================== */
/* The online model's state, as the host last reported it (AI:CLOUD ...). */
static char g_cloud[96];
static uint64_t g_cloud_beat;

const char *ai_cloud_status(void)
{
    if (!g_cloud[0] || g_kstate.uptime_ticks - g_cloud_beat > 600) return "";   /* no word for 6 s */
    return g_cloud;
}

int ai_host_line(const char *line)
{
    if (!strncmp(line, "AI:CLOUD ", 9)) {
        snprintf(g_cloud, sizeof(g_cloud), "%s", line + 9);
        g_cloud_beat = g_kstate.uptime_ticks;
        return 1;
    }
    /* AI switched off for this user: the model on the host may still be
     * running (it is told to stop), but it gets no say here. No heartbeat
     * reaches the governor, no tool runs, no reply is shown or spoken. */
    if (!assistant_enabled()) {
        if (!strncmp(line, "TOOL:", 5)) {
            const char *c1 = strchr(line + 5, ':');
            char head[48];
            int idl = c1 ? (int)(c1 - (line + 5)) : 0;
            if (idl > 0 && idl < 16) {
                snprintf(head, sizeof(head), "RESULT:%.*s:", idl, line + 5);
                char why[128];
                snprintf(why, sizeof(why), "error: the AI is switched off on this PC (%s)", ai_settings_where());
                send_line(head, why);
            }
            return 1;
        }
        return !strncmp(line, "AI:", 3) || !strncmp(line, "REPLY:", 6);
    }
    if (!strncmp(line, "AI:ONLINE", 9)) {
        int first = !governor_ai_online();
        governor_ai_heartbeat();
        const char *m = line[9] == ' ' ? line + 10 : "";
        snprintf(g_model, sizeof(g_model), "%s", m);
        if (first) {
            terminal_printf("[AI] Language model online: %s\n", g_model);
            ui_shell_display("My language model is online.");
        }
        return 1;
    }
    if (!strncmp(line, "AI:LOADING", 10)) {
        if (!g_loading_seen) terminal_puts("[AI] Language model is starting on the host\n");
        g_loading_beat = g_kstate.uptime_ticks;
        g_loading_seen = 1;
        return 1;
    }
    if (!strncmp(line, "AI:THINKING", 11)) {
        governor_ai_heartbeat();
        ui_shell_set_status("THINKING");
        return 1;
    }
    if (!strncmp(line, "REPLY:", 6)) {
        static char text[2048];
        size_t k = 0;
        for (const char *p = line + 6; *p && k < sizeof(text) - 1; p++) {
            if (*p == '\\' && p[1] == 'n') { text[k++] = '\n'; p++; }
            else text[k++] = *p;
        }
        text[k] = 0;
        if (k) {                                    /* empty: not meant for JARVIS (noise, other people) */
            ui_shell_display(text);
            tts_speak(text, k);
        }
        ui_shell_set_status("READY");
        return 1;
    }
    if (!strncmp(line, "TOOL:", 5)) {
        char id[16] = "", name[32] = "";
        const char *p = line + 5, *c1 = strchr(p, ':');
        const char *c2 = c1 ? strchr(c1 + 1, ':') : NULL;
        if (!c1 || !c2 || c1 - p >= (long)sizeof(id) || c2 - c1 - 1 >= (long)sizeof(name)) return 1;
        memcpy(id, p, (size_t)(c1 - p)); id[c1 - p] = 0;
        memcpy(name, c1 + 1, (size_t)(c2 - c1 - 1)); name[c2 - c1 - 1] = 0;
        governor_ai_heartbeat();
        if (!ui_shell_is_desktop()) {                       /* signed out: no actions */
            char head[48];
            snprintf(head, sizeof(head), "RESULT:%s:", id);
            send_line(head, "error: the computer is locked");
            return 1;
        }
        if (g_pending.active) {                             /* one confirmation at a time */
            char head[48];
            snprintf(head, sizeof(head), "RESULT:%s:", id);
            send_line(head, "error: another action is waiting for the user's approval");
            return 1;
        }
        run_tool(id, name, c2 + 1, 0);
        return 1;
    }
    return 0;
}
