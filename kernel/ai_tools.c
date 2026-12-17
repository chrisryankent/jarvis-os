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
 * Every tool goes through the same kernel functions the apps use. The owner’s
 * explicit file and environment requests run through those apps’ filesystem
 * and shell APIs. Protected data, filesystem access and administrator checks
 * still apply; other consequential system actions use the approval flow. The
 * optional ask-first setting can also prompt before ordinary changes.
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
void file_explorer_open_location(const char *path);
void notepad_open_file(const char *path);
void photos_open_file(const char *path);
void desktop_system_shutdown(void);
void desktop_system_restart(void);
int file_explorer_operation(const char *operation, const char *path, const char *to,
                            const char *name, const char *format, char *out, size_t n);
int shell_environment_count(void);
int shell_environment_at(int index, char *name, size_t nn, char *value, size_t vn);
int shell_environment_reload(void);
void shell_environment_set(const char *name, const char *value);
void shell_environment_unset(const char *name);

static char g_model[48];

/* Optional extra prompting for ordinary changes. Consequential operations
 * are confirmed regardless of this preference. */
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
static char g_host_failure[160];

int ai_host_loading(void)
{
    return !ai_host_online() && g_loading_seen && g_kstate.uptime_ticks - g_loading_beat < 500;
}

const char *ai_host_failure(void)
{
    return g_host_failure[0] ? g_host_failure : "";
}

const char *ai_host_model(void)
{
    return ai_host_online() ? g_model : "";
}

/* Send one protocol line; newlines in text are escaped as \n. */
static void send_line(const char *prefix, const char *text)
{
    static char out[131072];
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
typedef struct out_t out_t;
static void outf(out_t *o, const char *fmt, ...);
static void resolve(const char *in, char *out, size_t n);
static void tool_list_files(const char *args, out_t *o);
static void tool_find_files(const char *args, out_t *o);

static void tool_file_operation(const char *args, out_t *o)
{
    char op[48], raw[200], raw_to[200], name[120], format[24], device[32];
    json_str(args, "operation", op, sizeof(op));
    json_str(args, "path", raw, sizeof(raw));
    json_str(args, "to", raw_to, sizeof(raw_to));
    json_str(args, "name", name, sizeof(name));
    json_str(args, "format", format, sizeof(format));
    json_str(args, "device", device, sizeof(device));
    if (!op[0]) { outf(o, "error: specify a file operation"); return; }
    if (!strcmp(op, "search")) {
        char query[100], escaped[220], forwarded[256];
        if (!name[0]) json_str(args, "query", name, sizeof(name));
        snprintf(query, sizeof(query), "%s", name);
        if (!query[0]) { outf(o, "error: provide a name or query to search for"); return; }
        size_t used = 0;
        for (const char *p = query; *p && used + 2 < sizeof(escaped); p++) {
            if (*p == '"' || *p == '\\') escaped[used++] = '\\';
            if ((unsigned char)*p >= 32) escaped[used++] = *p;
        }
        escaped[used] = 0;
        snprintf(forwarded, sizeof(forwarded), "{\"name\":\"%s\"}", escaped);
        tool_find_files(forwarded, o);
        return;
    }
    if (!strcmp(op, "list")) { tool_list_files(args, o); return; }
    if (!strcmp(op, "mount") || !strcmp(op, "unmount") || !strcmp(op, "mount_iso")) {
        if (!strcmp(op, "mount_iso") || (raw[0] && strstr(raw, ".iso"))) {
            outf(o, "error: ISO images cannot be mounted because this kernel has no ISO-9660 filesystem driver"); return;
        }
        if (!user_is_admin()) { outf(o, "error: manual drive mounting requires an administrator"); return; }
        if (!device[0]) snprintf(device, sizeof(device), "%s", raw);
        char wanted[32]; snprintf(wanted, sizeof(wanted), "%s", device);
        for (char *p = wanted; *p; p++) if (*p >= 'A' && *p <= 'Z') *p = (char)(*p + 32);
        static drive_info_t drives[16];
        int nd = storage_list(drives, 16), dev = -1, mounted = 0;
        for (int i = 0; i < nd; i++) {
            if ((strcmp(wanted, drives[i].device) == 0 || strcmp(wanted, drives[i].mount) == 0) && drives[i].device[0]) {
                mounted |= drives[i].mount[0] != 0;
                for (int d = 0; d < block_count(); d++) {
                    block_info_t bi;
                    if (block_get_info(d, &bi) == 0 && !strcmp(bi.name, drives[i].device)) dev = d;
                }
            }
        }
        if (dev < 0) { outf(o, "error: no block device matches '%s'", wanted); return; }
        if (dev == diskfs_device()) { outf(o, "error: the live Kryzen system disk cannot be manually unmounted or remounted"); return; }
        if (!strcmp(op, "mount")) {
            if (mounted) { outf(o, "%s already has a mounted volume", wanted); return; }
            if (fatfs_mount_dev(dev) != 0) { outf(o, "error: %s has no readable FAT16 or FAT32 volume", wanted); return; }
            outf(o, "Mounted FAT volume(s) on %s", wanted); return;
        }
        if (!mounted) { outf(o, "error: %s has no mounted FAT volume", wanted); return; }
        fatfs_unmount_dev(dev);
        outf(o, "Unmounted %s", wanted); return;
    }
    char path[200], to[200];
    path[0] = to[0] = 0;
    if (raw[0]) resolve(raw, path, sizeof(path));
    if (raw_to[0]) resolve(raw_to, to, sizeof(to));
    char result[1024];
    int rc = file_explorer_operation(op, path, to, name, format, result, sizeof(result));
    outf(o, "%s", result[0] ? result : rc == 0 ? "Done." : "error: file operation failed");
}

static int tool_env_sensitive_name(const char *name)
{
    char upper[80];
    size_t i = 0;
    for (; name[i] && i + 1 < sizeof(upper); i++) {
        char c = name[i];
        upper[i] = c >= 'a' && c <= 'z' ? (char)(c - 32) : c;
    }
    upper[i] = 0;
    return strstr(upper, "KEY") || strstr(upper, "TOKEN") || strstr(upper, "PASSWORD") ||
           strstr(upper, "SECRET") || strstr(upper, "CREDENTIAL");
}

static int tool_env_name_valid(const char *name)
{
    if (!name || !*name) return 0;
    for (const char *p = name; *p; p++)
        if (!( (*p >= 'A' && *p <= 'Z') || (*p >= 'a' && *p <= 'z') ||
               (*p >= '0' && *p <= '9') || *p == '_')) return 0;
    return 1;
}

static void tool_environment_variable(const char *args, out_t *o)
{
    char action[24], wanted[80], value[512], current_name[80], current_value[512];
    json_str(args, "action", action, sizeof(action));
    json_str(args, "name", wanted, sizeof(wanted));
    json_str(args, "value", value, sizeof(value));
    if (!action[0] || !strcmp(action, "list")) {
        int count = shell_environment_count();
        for (int i = 0; i < count; i++) {
            if (shell_environment_at(i, current_name, sizeof(current_name), current_value, sizeof(current_value)) != 0) continue;
            outf(o, "%s=%s\n", current_name, tool_env_sensitive_name(current_name) ? "<redacted>" : current_value);
        }
        return;
    }
    if (!strcmp(action, "get")) {
        if (!wanted[0]) { outf(o, "error: provide a variable name"); return; }
        for (int i = 0, count = shell_environment_count(); i < count; i++) {
            if (shell_environment_at(i, current_name, sizeof(current_name), current_value, sizeof(current_value)) == 0 &&
                !strcmp(wanted, current_name)) {
                outf(o, "%s=%s", current_name, tool_env_sensitive_name(current_name) ? "<redacted>" : current_value);
                return;
            }
        }
        outf(o, "%s is not set in the current Terminal environment.", wanted);
        return;
    }
    if (!tool_env_name_valid(wanted)) { outf(o, "error: variable names use letters, numbers and underscores"); return; }
    if (!strcmp(action, "set")) {
        if (reg_set_sz("HKCU\\Environment", wanted, value) != 0 || reg_flush_checked() != 0) {
            outf(o, "error: could not save %s for this user", wanted); return;
        }
        shell_environment_set(wanted, value);
        outf(o, "Saved %s for this user and applied it to the current Terminal environment.", wanted);
        return;
    }
    if (!strcmp(action, "unset")) {
        int has_override = reg_get_text("HKCU\\Environment", wanted, current_value, sizeof(current_value)) == 0;
        if (has_override && (reg_delete_value("HKCU\\Environment", wanted) != 0 || reg_flush_checked() != 0)) {
            outf(o, "error: could not remove the saved override for %s", wanted); return;
        }
        if (has_override) shell_environment_reload();
        else shell_environment_unset(wanted);
        outf(o, has_override ? "Removed the saved override for %s and reloaded shell profiles." :
             "Removed %s from the current Terminal environment.", wanted);
        return;
    }
    if (!strcmp(action, "reload")) {
        int count = shell_environment_reload();
        if (count < 0) outf(o, "error: shell profiles could not be loaded");
        else outf(o, "Reloaded shell profiles and imported %d environment value(s).", count);
        return;
    }
    outf(o, "error: action must be list, get, set, unset or reload");
}

/* Paths from the model may be relative ("data/notes.txt") or use the names
 * people say ("Documents/notes.txt", "my downloads"). Map them onto the
 * real folders instead of failing. */
static void resolve(const char *in, char *out, size_t n)
{
    static const struct { const char *name; const char *path; } alias[] = {
        { "/kryzen/documents", "/kryzen/data/Documents" },
        { "documents", "/kryzen/data/Documents" },     { "my documents", "/kryzen/data/Documents" },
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
        if (!known && !vfs_exists(home)) { snprintf(out, n, "/kryzen/data/Documents/%s", tmp); goto older; }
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
            goto older;
        }
    }
    if (!tmp[0])                          snprintf(out, n, "/kryzen");
    else if (tmp[0] == '/')               snprintf(out, n, "%s", tmp);
    else if (!strncmp(tmp, "jarvis/", 7)) snprintf(out, n, "/%s", tmp);
    else                                  snprintf(out, n, "/kryzen/%s", tmp);
    goto trim;
older:
    /* Documents is /kryzen/data/Documents, as in Files and on the desktop.
     * Before December 2026 the AI saved "Documents/x" in /kryzen/data
     * itself: a file only there is still found where it is. */
    if (!strncmp(out, "/kryzen/data/Documents/", 23) && !vfs_exists(out)) {
        char old[220];
        snprintf(old, sizeof(old), "/kryzen/data/%s", out + 23);
        if (vfs_exists(old)) snprintf(out, n, "%s", old);
    }
trim:;
    size_t len = strlen(out);
    while (len > 1 && out[len - 1] == '/') out[--len] = 0;
}

/* ==========================================================================
 * Tools
 * ========================================================================== */
struct out_t { char *buf; size_t n, len; };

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

static const char *disk_scheme_name(int scheme)
{
    switch (scheme) {
    case DM_MBR: return "MBR";
    case DM_GPT: return "GPT";
    case DM_WHOLE: return "one volume without a partition table";
    case DM_EMPTY: return "uninitialized";
    default: return "unreadable";
    }
}

static void tool_disk_detail(int dev, out_t *o)
{
    dm_disk_t d;
    block_info_t b;
    if (block_get_info(dev, &b) != 0 || dm_disk_info(dev, &d) != 0) {
        outf(o, "error: disk %d is not available", dev);
        return;
    }
    char size[24];
    size_text(d.sectors * 512, size, sizeof(size));
    outf(o, "Disk %d (%s, %s): %s; %s%s.\n", dev, d.name, b.model, size,
         disk_scheme_name(d.scheme), d.system ? "; running system disk" : "");
    if (d.scheme == DM_GPT)
        outf(o, "GPT usable sectors: %llu through %llu.\n",
             (unsigned long long)d.first_usable, (unsigned long long)d.last_usable);

    uint64_t pos = d.scheme == DM_GPT ? d.first_usable : d.scheme == DM_MBR ? 2048 : 0;
    uint64_t limit = d.scheme == DM_GPT ? d.last_usable + 1 : d.sectors;
    for (int i = 0; i <= d.nparts; i++) {
        uint64_t next = i < d.nparts ? d.parts[i].start : limit;
        if (next > pos && next - pos >= 4096) {
            char free_size[24];
            size_text((next - pos) * 512, free_size, sizeof(free_size));
            outf(o, "Unallocated: sector %llu, %s.\n", (unsigned long long)pos, free_size);
        }
        if (i == d.nparts) break;
        dm_part_t *p = &d.parts[i];
        char part_size[24];
        size_text(p->sectors * 512, part_size, sizeof(part_size));
        outf(o, "Partition %d: %s%s%s, %s, sectors %llu-%llu",
             p->num, p->label[0] ? "\"" : "", p->label[0] ? p->label : p->fs,
             p->label[0] ? "\"" : "", part_size,
             (unsigned long long)p->start,
             (unsigned long long)(p->start + p->sectors - 1));
        if (p->label[0]) outf(o, " (%s)", p->fs);
        if (p->mount[0]) {
            uint64_t total = 0, free_b = 0;
            char t[24], f[24];
            outf(o, ", mounted at %s", p->mount);
            if (fatfs_volume_info(p->mount, NULL, 0, NULL, &total, &free_b) == 0) {
                size_text(free_b, f, sizeof(f));
                size_text(total, t, sizeof(t));
                outf(o, ", %s free of %s", f, t);
            }
        }
        outf(o, ".\n");
        if (p->start + p->sectors > pos) pos = p->start + p->sectors;
    }
    if (d.scheme != DM_GPT && d.scheme != DM_MBR && d.nparts == 1)
        outf(o, "Volume is currently mounted at %s.\n", d.parts[0].mount[0] ? d.parts[0].mount : "no mount point");
}

static int disk_resolve(const char *want)
{
    const char *input = want ? want : "";
    if (!input[0] || ci_contains(input, "system") || ci_contains(input, "jarvis") || ci_contains(input, "local")) {
        int sys = diskfs_device();
        if (sys >= 0 && sys < block_count()) return sys;
    }
    if (ci_contains(input, "usb") || ci_contains(input, "flash") || ci_contains(input, "stick")) {
        int found = -1, count = 0;
        for (int dev = 0; dev < block_count(); dev++) {
            block_info_t b;
            if (block_get_info(dev, &b) == 0 && !strncmp(b.name, "usb", 3)) { found = dev; count++; }
        }
        return count == 1 ? found : -1;
    }
    const char *p = input;
    if (!strncmp(p, "Disk ", 5) || !strncmp(p, "disk ", 5)) p += 5;
    if (!strncmp(p, "Drive ", 6) || !strncmp(p, "drive ", 6)) p += 6;
    if (p[0] >= '0' && p[0] <= '9') {
        int id = 0;
        for (; *p >= '0' && *p <= '9'; p++) {
            if (id > 100000) return -1;
            id = id * 10 + (*p - '0');
        }
        if (!*p && id < block_count()) return id;
    }
    for (int dev = 0; dev < block_count(); dev++) {
        block_info_t b;
        if (block_get_info(dev, &b) == 0 && !strcmp(b.name, input)) return dev;
    }
    if (ci_contains(input, "first disk") || ci_contains(input, "first drive")) {
        for (int dev = 0; dev < block_count(); dev++) { block_info_t b; if (block_get_info(dev, &b) == 0) return dev; }
    }
    if (ci_contains(input, "second disk") || ci_contains(input, "second drive")) {
        int seen = 0;
        for (int dev = 0; dev < block_count(); dev++) { block_info_t b; if (block_get_info(dev, &b) == 0 && ++seen == 2) return dev; }
    }
    return -1;
}

static int disk_volume_resolve(const dm_disk_t *d, const char *want)
{
    if (d->scheme == DM_WHOLE && (!want || !want[0] || !strcmp(want, "0"))) return 0;
    if (!want || !want[0]) return d->nparts == 1 ? d->parts[0].num : -1;
    const char *p = want;
    if (!strncmp(p, "partition ", 10)) p += 10;
    else if (!strncmp(p, "Partition ", 10)) p += 10;
    else if (!strncmp(p, "volume ", 7)) p += 7;
    else if (!strncmp(p, "Volume ", 7)) p += 7;
    if (p[0] >= '0' && p[0] <= '9') {
        int num = 0;
        for (; *p >= '0' && *p <= '9'; p++) num = num * 10 + (*p - '0');
        if (!*p) for (int i = 0; i < d->nparts; i++) if (d->parts[i].num == num) return num;
    }
    int match = -1;
    for (int i = 0; i < d->nparts; i++) {
        const dm_part_t *v = &d->parts[i];
        if ((v->label[0] && ci_contains(v->label, want)) || (v->mount[0] && ci_contains(v->mount, want))) {
            if (match >= 0) return -1;
            match = v->num;
        }
    }
    return match;
}

static uint64_t disk_largest_gap(const dm_disk_t *d, uint64_t *start_out, uint64_t *end_out)
{
    uint64_t pos = d->scheme == DM_GPT ? d->first_usable : d->scheme == DM_MBR ? 2048 : 2048;
    uint64_t limit = d->scheme == DM_GPT ? d->last_usable + 1 : d->sectors;
    uint64_t best = 0, best_start = 0, best_end = 0;
    for (int i = 0; i <= d->nparts; i++) {
        uint64_t next = i < d->nparts ? d->parts[i].start : limit;
        uint64_t aligned = (pos + 2047) & ~2047ull;
        if (next > aligned && next - aligned > best) {
            best = next - aligned;
            best_start = pos;
            best_end = next;
        }
        if (i < d->nparts && d->parts[i].start + d->parts[i].sectors > pos)
            pos = d->parts[i].start + d->parts[i].sectors;
    }
    if (start_out) *start_out = best_start;
    if (end_out) *end_out = best_end;
    return best;
}

/* Return a safe FAT data volume that can yield the requested contiguous
 * space immediately after shrinking. dm_resize checks the actual highest
 * allocated cluster before it writes anything. */
static int disk_shrink_candidate(const dm_disk_t *d, uint64_t target_sectors,
                                 int *volume_out, uint64_t *new_mb_out)
{
    if (d->scheme != DM_MBR && d->scheme != DM_GPT) return 0;
    uint64_t gap_after[DM_MAX_PARTS];
    for (int i = 0; i < d->nparts; i++) {
        uint64_t limit = d->scheme == DM_GPT ? d->last_usable + 1 : d->sectors;
        for (int j = 0; j < d->nparts; j++)
            if (d->parts[j].start >= d->parts[i].start + d->parts[i].sectors && d->parts[j].start < limit)
                limit = d->parts[j].start;
        gap_after[i] = limit > d->parts[i].start + d->parts[i].sectors
                     ? limit - (d->parts[i].start + d->parts[i].sectors) : 0;
    }
    int best = -1;
    uint64_t best_shrink = UINT64_MAX, best_new_mb = 0;
    for (int i = 0; i < d->nparts; i++) {
        const dm_part_t *p = &d->parts[i];
        if (p->efi_system || strncmp(p->fs, "FAT", 3) || !p->mount[0]) continue;
        uint64_t cur_mb = p->sectors / 2048;
        uint64_t existing = gap_after[i];
        uint64_t need = target_sectors > existing ? target_sectors - existing : 0;
        uint64_t shrink_mb = (need + 2047) / 2048;
        uint64_t min_mb = !strcmp(p->fs, "FAT32") ? 33 : 2;
        if (!shrink_mb || cur_mb <= shrink_mb + min_mb) continue;
        uint64_t new_mb = cur_mb - shrink_mb;
        if (shrink_mb < best_shrink) { best = i; best_shrink = shrink_mb; best_new_mb = new_mb; }
    }
    if (best < 0) return 0;
    if (volume_out) *volume_out = d->parts[best].num;
    if (new_mb_out) *new_mb_out = best_new_mb;
    return 1;
}

static void tool_store_file_on_volume(const char *args, out_t *o)
{
    static char source_arg[200], source[200], filename[120], text[3072], disk_arg[48], label[24];
    json_str(args, "path", source_arg, sizeof(source_arg));
    json_str(args, "filename", filename, sizeof(filename));
    int has_text = json_str(args, "text", text, sizeof(text));
    json_str(args, "disk", disk_arg, sizeof(disk_arg));
    json_str(args, "label", label, sizeof(label));
    resolve(source_arg, source, sizeof(source));
    int from_file = source_arg[0] && vfs_exists(source) && !vfs_is_dir(source);
    if (source_arg[0] && !from_file) { outf(o, "error: %s is not an existing file", source); return; }
    if (!from_file && !has_text) { outf(o, "error: provide an existing file path, or a filename and text to write"); return; }
    if (!filename[0] && from_file) {
        const char *leaf = strrchr(source, '/');
        snprintf(filename, sizeof(filename), "%s", leaf ? leaf + 1 : source);
    }
    if (!filename[0] || strchr(filename, '/') || !strcmp(filename, ".") || !strcmp(filename, "..")) {
        outf(o, "error: filename must be one name without a folder path"); return;
    }

    long source_size = from_file ? vfs_size(source) : (long)strlen(text);
    if (source_size < 0) { outf(o, "error: the source file size could not be read"); return; }
    uint64_t file_bytes = (uint64_t)source_size;
    long asked = json_int(args, "size_mb", 0);
    if (asked < 0) { outf(o, "error: size_mb must be a positive number"); return; }
    uint64_t file_mb = (file_bytes + ((1u << 20) - 1)) >> 20;
    uint64_t size_mb = asked ? (uint64_t)asked : file_mb + (file_mb / 4 > 8 ? file_mb / 4 : 8);
    if (size_mb < 2) size_mb = 2;
    if (size_mb > 0xFFFFFFFFull / 2048) { outf(o, "error: a FAT volume here cannot exceed 2 TB"); return; }
    if (size_mb * (1ull << 20) < file_bytes + 65536) {
        outf(o, "error: the requested %llu MB volume is too small for this file and its file-system metadata",
             (unsigned long long)size_mb);
        return;
    }

    int dev = disk_arg[0] ? disk_resolve(disk_arg) : -1;
    static dm_disk_t d;
    if (disk_arg[0] && dev < 0) { outf(o, "error: the requested disk could not be identified"); return; }
    if (!disk_arg[0]) {
        uint64_t need = size_mb * 2048;
        for (int candidate = 0; candidate < block_count(); candidate++) {
            if (dm_disk_info(candidate, &d) != 0 || d.system || d.removable) continue;
            if (d.scheme != DM_EMPTY && d.scheme != DM_MBR && d.scheme != DM_GPT) continue;
            if ((d.scheme == DM_MBR && d.nparts >= 4) || (d.scheme == DM_GPT && d.nparts >= 128)) continue;
            int vol; uint64_t new_mb;
            if (disk_largest_gap(&d, NULL, NULL) >= need || disk_shrink_candidate(&d, need, &vol, &new_mb)) { dev = candidate; break; }
        }
        if (dev < 0) { outf(o, "error: no non-system hard disk has enough unallocated or safely shrinkable FAT space"); return; }
    }
    if (dm_disk_info(dev, &d) != 0 || d.system) { outf(o, "error: the running system disk cannot be repartitioned for this operation"); return; }
    if (d.removable && !disk_arg[0]) { outf(o, "error: choose the removable disk explicitly before using it for new storage"); return; }
    if (d.scheme != DM_EMPTY && d.scheme != DM_MBR && d.scheme != DM_GPT) {
        outf(o, "error: disk %s has no editable MBR or GPT partition table; it was left unchanged", d.name); return;
    }
    if ((d.scheme == DM_MBR && d.nparts >= 4) || (d.scheme == DM_GPT && d.nparts >= 128)) {
        outf(o, "error: disk %s has no free partition-table entry; no existing volume was changed", d.name); return;
    }

    uint64_t need_sectors = size_mb * 2048;
    if (disk_largest_gap(&d, NULL, NULL) < need_sectors) {
        int vol = -1; uint64_t new_mb = 0;
        if (!disk_shrink_candidate(&d, need_sectors, &vol, &new_mb)) {
            outf(o, "error: disk %s has no free region this large and no mounted FAT data volume can safely be shrunk", d.name); return;
        }
        dm_part_t *p = NULL;
        for (int i = 0; i < d.nparts; i++) if (d.parts[i].num == vol) p = &d.parts[i];
        char old_label[16] = "volume";
        if (p && p->label[0]) snprintf(old_label, sizeof(old_label), "%s", p->label);
        char err[180] = "";
        if (dm_resize(dev, vol, new_mb, err, sizeof(err)) != 0) {
            outf(o, "error: could not safely shrink %s: %s. No new volume was created", old_label, err);
            return;
        }
        outf(o, "Shrank %s to %llu MB after checking the filesystem allocation.\n", old_label, (unsigned long long)new_mb);
    }

    if (!label[0]) snprintf(label, sizeof(label), "FILE STORE");
    int partition = 0;
    char err[180] = "";
    if (dm_create_partition(dev, size_mb, "auto", label, &partition, err, sizeof(err)) != 0) {
        outf(o, "error: storage space was prepared but the new volume could not be created: %s", err);
        return;
    }
    if (dm_disk_info(dev, &d) != 0) { outf(o, "error: volume %d was created but its mount point could not be read", partition); return; }
    dm_part_t *created = NULL;
    for (int i = 0; i < d.nparts; i++) if (d.parts[i].num == partition) created = &d.parts[i];
    if (!created || !created->mount[0]) { outf(o, "error: volume %d was created but did not mount as a readable FAT volume", partition); return; }
    char destination[200];
    if (snprintf(destination, sizeof(destination), "%s/%s", created->mount, filename) >= (int)sizeof(destination)) {
        outf(o, "error: the new volume path is too long"); return;
    }
    if (vfs_exists(destination)) { outf(o, "error: the destination %s already exists on the new volume", destination); return; }
    int rc = from_file ? vfs_copy(source, destination) : vfs_write_file(destination, text, strlen(text));
    if (rc != 0 || (uint64_t)vfs_size(destination) != file_bytes) {
        outf(o, "error: volume %d is mounted at %s, but %s could not be verified there; the source was kept",
             partition, created->mount, filename);
        desktop_files_changed();
        return;
    }
    outf(o, "Created and formatted partition %d on %s (%llu MB), mounted at %s. %s %s at %s; the source remains in place.",
         partition, d.name, (unsigned long long)size_mb, created->mount,
         from_file ? "Copied" : "Wrote", filename, destination);
    desktop_files_changed();
}

static void tool_disks(out_t *o)
{
    for (int dev = 0; dev < block_count(); dev++) {
        dm_disk_t d;
        if (dm_disk_info(dev, &d) == 0) tool_disk_detail(dev, o);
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

/* Everything that can be opened: the built-in apps, then the installed
 * ones (packages, and Linux applications with what each one is for), so the
 * model can pick the right one for a request ("write a letter" -> the word
 * processor) whatever happens to be installed on this PC. */
static void tool_apps(out_t *o)
{
    outf(o, "Built-in apps:");
    int n = desktop_app_count(), first = 1;
    for (int i = 0; i < n; i++) {
        if (desktop_app_kind(i, NULL, 0) != DESKTOP_APP_BUILTIN) continue;
        desktop_app_t *a = desktop_app_get(i);
        outf(o, "%s %s%s", first ? "" : ",", a->name, desktop_app_window_count(i) ? " (open)" : "");
        first = 0;
    }
    first = 1;
    for (int i = 0; i < n; i++) {
        char about[200];
        int k = desktop_app_kind(i, about, sizeof(about));
        if (k == DESKTOP_APP_BUILTIN || k < 0) continue;
        if (first) outf(o, "\nInstalled apps:");
        first = 0;
        desktop_app_t *a = desktop_app_get(i);
        outf(o, "\n- %s%s%s", a->name, about[0] ? " -- " : "", about);
    }
    if (first) outf(o, "\nNo other apps are installed.");
}

/* ---- Confirmation for destructive tools ---------------------------------- */
static struct {
    int  active;
    char id[16], name[32], args[60001];
    char text[160];
} g_pending;

/* Source operations run on the host so filesystem edits and compilation do
 * not stall the guest desktop loop. Their results return over CODE_RESULT. */
typedef struct {
    int active;
    char id[96];
    char name[32];
    char detail[160];
} code_pending_t;
static code_pending_t g_code_pending[8];

/* Gemini media jobs use the linked host bridge for the large Interactions API
 * response. The guest streams a source picture in bounded base64 records and
 * writes the returned image/video straight into its persistent VFS. */
typedef struct {
    int active, fd, video, next_chunk;
    char token[16], id[96], name[32], detail[160], path[256], mime[32];
    long expected, received;
} media_pending_t;
static media_pending_t g_media_pending[4];
static unsigned g_media_token, g_media_file_seq;
static char g_media_tx[50032];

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
    if (!desktop_app_active_window(i) && open) desktop_app_launch_new(i);
    if (label) snprintf(label, ln, "%s", app->name);
    return desktop_app_active_window(i);
}

static void bring_front(wm_window_t *w)
{
    if (!w) return;
    if (w->minimized) wm_set_minimized(w, 0);
    wm_raise_window(w);
    wm_set_focused(w);
}

static int request_close_app_windows(int app)
{
    wm_window_t *windows[128];
    int count = desktop_app_window_count(app);
    if (count > (int)(sizeof(windows) / sizeof(windows[0])))
        count = (int)(sizeof(windows) / sizeof(windows[0]));
    int found = 0;
    for (int i = 0; i < count; i++) windows[i] = desktop_app_window_at(app, i);
    for (int i = 0; i < count; i++) if (windows[i] && desktop_window_is_open(windows[i])) {
        wm_request_close(windows[i]);
        found++;
    }
    return found;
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
        if (i >= desktop_app_builtin_count()) {
            if (desktop_app_start(i) != 0) { outf(o, "error: %s could not be started", desktop_app_get(i)->name); return; }
            outf(o, "Started a new %s instance.", desktop_app_get(i)->name);
            return;
        }
        int before = desktop_app_window_count(i);
        wm_window_t *w = desktop_app_launch_new(i);
        if (!w || desktop_app_window_count(i) <= before) {
            outf(o, "error: another %s window could not be opened (the window limit may have been reached)", desktop_app_get(i)->name);
            return;
        }
        bring_front(w);
        outf(o, "Opened a new %s window.", desktop_app_get(i)->name);
        return;
    }
    if (!strcmp(act, "new")) {
        int i = desktop_app_find(a);
        if (i < 0) { outf(o, "error: no app called \"%s\". ", a); tool_apps(o); return; }
        if (i >= desktop_app_builtin_count()) {
            if (desktop_app_start(i) != 0) { outf(o, "error: %s could not be started", desktop_app_get(i)->name); return; }
            outf(o, "Started a new %s instance.", desktop_app_get(i)->name);
            return;
        }
        int before = desktop_app_window_count(i);
        wm_window_t *w = desktop_app_launch_new(i);
        if (w && desktop_app_window_count(i) > before)
            outf(o, "Opened a separate %s window.", desktop_app_get(i)->name);
        else outf(o, "error: another %s window could not be opened (the window limit may have been reached)", desktop_app_get(i)->name);
        return;
    }
    if (!strcmp(act, "close_all")) {
        int i = desktop_app_find(a);
        if (i < 0) { outf(o, "error: no app called \"%s\"", a); return; }
        int count = request_close_app_windows(i);
        outf(o, count ? "Asked %s to close all %d window%s." : "%s has no open windows.",
             desktop_app_get(i)->name, count, count == 1 ? "" : "s");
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

/* ---- Named desktop workspaces -------------------------------------------
 * A workspace is a small, inspectable per-user file: one built-in app and
 * its normal bounds, window state, minimized state and focus. Restoring it
 * calls the actual app registry and window manager. */
#define WORKSPACE_DIR "/kryzen/data/Workspaces"
#define WORKSPACE_MAX 24
#define WORKSPACE_FILE_MAX 4096

typedef struct {
    char app[64];
    int x, y, w, h, state, minimized, focused;
} workspace_window_t;

static int workspace_path(const char *name, char *out, size_t n)
{
    size_t len = name ? strlen(name) : 0;
    if (!len || len > 32 || name[0] == ' ' || name[len - 1] == ' ') return -1;
    for (size_t i = 0; i < len; i++) {
        char c = name[i];
        if (!((c >= 'a' && c <= 'z') || (c >= 'A' && c <= 'Z') ||
              (c >= '0' && c <= '9') || c == ' ' || c == '-' || c == '_')) return -1;
    }
    return snprintf(out, n, WORKSPACE_DIR "/%s.jws", name) >= (int)n ? -1 : 0;
}

static int workspace_int(const char *s, int *out)
{
    int sign = 1, value = 0, digits = 0;
    if (*s == '-') { sign = -1; s++; }
    while (*s >= '0' && *s <= '9') {
        if (value > 100000) return -1;
        value = value * 10 + (*s++ - '0');
        digits++;
    }
    if (!digits || *s) return -1;
    *out = sign * value;
    return 0;
}

static int workspace_parse(const char *data, workspace_window_t *items, int max)
{
    int count = 0;
    const char *p = strchr(data, '\n');
    if (!p || (size_t)(p - data) != 4 || memcmp(data, "JWS1", 4)) return -1;
    p++;
    while (*p) {
        char line[192], *fields[8];
        size_t len = 0;
        while (p[len] && p[len] != '\n') len++;
        if (len >= sizeof(line)) return -1;
        memcpy(line, p, len);
        line[len] = 0;
        p += len + (p[len] == '\n');
        if (!len) continue;
        if (count >= max) return -1;
        int nf = 1;
        fields[0] = line;
        for (char *c = line; *c; c++) {
            if (*c == '|') {
                *c = 0;
                if (nf >= 8) return -1;
                fields[nf++] = c + 1;
            }
        }
        if (nf != 8 || !fields[0][0] || strlen(fields[0]) >= sizeof(items[0].app)) return -1;
        workspace_window_t *w = &items[count];
        snprintf(w->app, sizeof(w->app), "%s", fields[0]);
        if (workspace_int(fields[1], &w->x) || workspace_int(fields[2], &w->y) ||
            workspace_int(fields[3], &w->w) || workspace_int(fields[4], &w->h) ||
            workspace_int(fields[5], &w->state) || workspace_int(fields[6], &w->minimized) ||
            workspace_int(fields[7], &w->focused)) return -1;
        if (w->w <= 0 || w->h <= 0 || w->w > 10000 || w->h > 10000 ||
            (w->state != WIN_STATE_NORMAL && w->state != WIN_STATE_MAXIMIZED &&
             w->state != WIN_STATE_SNAPPED_HALF_LEFT && w->state != WIN_STATE_SNAPPED_HALF_RIGHT) ||
            (w->minimized != 0 && w->minimized != 1) || (w->focused != 0 && w->focused != 1)) return -1;
        count++;
    }
    return count;
}

static void tool_workspace(const char *args, out_t *o)
{
    char action[24], name[40], path[128];
    json_any(args, "action", action, sizeof(action));
    json_str(args, "name", name, sizeof(name));

    if (!strcmp(action, "list")) {
        static char listing[4096];
        int n = vfs_list(WORKSPACE_DIR, listing, sizeof(listing));
        if (n < 0 || !strncmp(listing, "(empty)", 7)) { outf(o, "There are no saved workspaces yet."); return; }
        const size_t prefix = sizeof(WORKSPACE_DIR);
        int found = 0;
        outf(o, "Saved workspaces:");
        for (char *line = listing; *line;) {
            char *end = strchr(line, '\n');
            if (!end) end = line + strlen(line);
            if (!strncmp(line, "[file] ", 7)) {
                char *file = line + 7;
                size_t len = (size_t)(end - file);
                if (len > prefix && !strncmp(file, WORKSPACE_DIR "/", prefix) &&
                    len > prefix + 4 && !memchr(file + prefix, '/', len - prefix) &&
                    !memcmp(file + len - 4, ".jws", 4)) {
                    outf(o, "%s\n  %.*s", found ? "" : "", (int)(len - prefix - 4), file + prefix);
                    found++;
                }
            }
            line = *end ? end + 1 : end;
        }
        if (!found) outf(o, "\nNo saved workspaces yet.");
        return;
    }

    if (workspace_path(name, path, sizeof(path)) != 0) {
        outf(o, "error: give a workspace name of 1 to 32 letters, numbers, spaces, hyphens or underscores");
        return;
    }

    if (!strcmp(action, "save")) {
        if (!vfs_is_dir(WORKSPACE_DIR) && vfs_mkdir(WORKSPACE_DIR) != 0 && !vfs_is_dir(WORKSPACE_DIR)) {
            outf(o, "error: could not create the Workspaces folder"); return;
        }
        static char data[WORKSPACE_FILE_MAX];
        size_t used = (size_t)snprintf(data, sizeof(data), "JWS1\n");
        int saved = 0;
        for (int i = 0; i < desktop_app_builtin_count(); i++) {
            desktop_app_t *app = desktop_app_get(i);
            if (!app || !app->name || app->icon == ICON_JARVIS) continue;
            for (int wi = 0; wi < desktop_app_window_count(i); wi++) {
                wm_window_t *w = desktop_app_window_at(i, wi);
                if (!w) continue;
                int x = w->state == WIN_STATE_NORMAL ? w->x : w->restore_x;
                int y = w->state == WIN_STATE_NORMAL ? w->y : w->restore_y;
                int ww = w->state == WIN_STATE_NORMAL ? w->w : w->restore_w;
                int wh = w->state == WIN_STATE_NORMAL ? w->h : w->restore_h;
                int wrote = snprintf(data + used, sizeof(data) - used, "%s|%d|%d|%d|%d|%d|%d|%d\n",
                                     app->name, x, y, ww, wh, (int)w->state, w->minimized,
                                     w == g_wm_ctx.focused);
                if (wrote < 0 || (size_t)wrote >= sizeof(data) - used) {
                    outf(o, "error: this workspace has too many open windows to save"); return;
                }
                used += (size_t)wrote;
                saved++;
            }
        }
        if (!saved) { outf(o, "error: there are no open app windows to save"); return; }
        if (vfs_write_file(path, data, used) != 0) { outf(o, "error: could not save workspace %s", name); return; }
        outf(o, "Saved workspace %s with %d app window%s.", name, saved, saved == 1 ? "" : "s");
        return;
    }

    if (!strcmp(action, "delete")) {
        if (!vfs_exists(path)) { outf(o, "error: there is no saved workspace named %s", name); return; }
        outf(o, vfs_delete(path) == 0 ? "Deleted workspace %s." : "error: could not delete workspace %s", name);
        return;
    }

    if (!strcmp(action, "restore")) {
        if (!vfs_exists(path)) { outf(o, "error: there is no saved workspace named %s", name); return; }
        if (vfs_size(path) < 0 || vfs_size(path) >= WORKSPACE_FILE_MAX) { outf(o, "error: workspace file is too large to read"); return; }
        static char data[WORKSPACE_FILE_MAX];
        static workspace_window_t items[WORKSPACE_MAX];
        int len = vfs_read_file(path, data, sizeof(data));
        int count = len >= 0 ? workspace_parse(data, items, WORKSPACE_MAX) : -1;
        if (count <= 0) { outf(o, "error: workspace is empty or has an invalid format"); return; }

        int restored = 0, missing = 0;
        wm_window_t *focus = NULL;
        for (int i = 0; i < count; i++) {
            int app_id = desktop_app_find(items[i].app);
            if (app_id < 0 || app_id >= desktop_app_builtin_count()) { missing++; continue; }
            wm_window_t *w = desktop_app_launch_new(app_id);
            if (!w) { missing++; continue; }
            if (w->state != WIN_STATE_NORMAL) wm_restore_window(w);
            w->minimized = 0;
            int ww = items[i].w < w->min_w ? w->min_w : items[i].w;
            int wh = items[i].h < w->min_h ? w->min_h : items[i].h;
            if (g_wm_ctx.work_w > 0 && ww > g_wm_ctx.work_w) ww = g_wm_ctx.work_w;
            if (g_wm_ctx.work_h > 0 && wh > g_wm_ctx.work_h) wh = g_wm_ctx.work_h;
            int x = items[i].x, y = items[i].y;
            if (x < g_wm_ctx.work_x) x = g_wm_ctx.work_x;
            if (y < g_wm_ctx.work_y) y = g_wm_ctx.work_y;
            if (g_wm_ctx.work_w > 0 && x + ww > g_wm_ctx.work_x + g_wm_ctx.work_w) x = g_wm_ctx.work_x + g_wm_ctx.work_w - ww;
            if (g_wm_ctx.work_h > 0 && y + wh > g_wm_ctx.work_y + g_wm_ctx.work_h) y = g_wm_ctx.work_y + g_wm_ctx.work_h - wh;
            wm_move_window(w, x, y);
            wm_resize_window(w, ww, wh);
            if (items[i].state == WIN_STATE_MAXIMIZED) wm_set_maximized(w, 1);
            else if (items[i].state == WIN_STATE_SNAPPED_HALF_LEFT || items[i].state == WIN_STATE_SNAPPED_HALF_RIGHT)
                wm_snap_window(w, (wm_window_state_t)items[i].state);
            w->minimized = items[i].minimized;
            if (items[i].focused) focus = w;
            restored++;
        }
        if (focus && !focus->minimized) wm_set_focused(focus);
        desktop_invalidate();
        outf(o, "Restored %d app window%s from %s%s%s. Other open windows remain as they were.",
             restored, restored == 1 ? "" : "s", name, missing ? "; unavailable apps skipped: " : "", missing ? "yes" : "");
        return;
    }

    outf(o, "error: workspace action is save, list, restore or delete");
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
    if (!strcmp(name, "workspace")) {
        tool_workspace(args, o);
        return 0;
    }

    if (!strcmp(name, "file_operation")) {
        tool_file_operation(args, o);
        return 0;
    }
    if (!strcmp(name, "environment_variable")) {
        tool_environment_variable(args, o);
        return 0;
    }
    if (!strcmp(name, "workspace")) {
        tool_workspace(args, o);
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
        } else if (desktop_app_kind(i, NULL, 0) != DESKTOP_APP_BUILTIN) {
            /* an installed app: started as its .desktop file says (a window of its own, or the Terminal) */
            desktop_app_t *app = desktop_app_get(i);
            if (desktop_app_start(i) != 0)
                outf(o, "error: %s could not be started", app->name);
            else
                outf(o, "Started %s. It takes a few seconds to appear; use window list or read_screen to see it.", app->name);
        } else {
            wm_window_t *w = desktop_app_launch_new(i);
            if (!w) { outf(o, "error: another %s window could not be opened", desktop_app_get(i)->name); return 0; }
            bring_front(w);
            outf(o, "Opened a new %s window.", desktop_app_get(i)->name);
        }
    } else if (!strcmp(name, "close_app")) {
        json_str(args, "name", a, sizeof(a));
        int i = desktop_app_find(a);
        desktop_app_t *app = i >= 0 ? desktop_app_get(i) : NULL;
        if (!app) outf(o, "No app called %s is installed.", a);
        else {
            int count = request_close_app_windows(i);
            outf(o, count ? "Asked %s to close all %d window%s." : "%s is not open.",
                 app->name, count, count == 1 ? "" : "s");
        }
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
        char r[1024];
        file_explorer_operation("create_folder", p1, NULL, NULL, NULL, r, sizeof(r));
        outf(o, "%s", r);
    } else if (!strcmp(name, "delete")) {
        json_str(args, "path", a, sizeof(a)); resolve(a, p1, sizeof(p1));
        outf(o, file_explorer_trash_path(p1) == 0 ? "Moved %s to the Recycle Bin." :
             "error: %s could not be deleted (missing, protected, or on a read-only drive)", p1);
    } else if (!strcmp(name, "move") || !strcmp(name, "copy")) {
        json_str(args, "from", a, sizeof(a)); resolve(a, p1, sizeof(p1));
        json_str(args, "to", b, sizeof(b));   resolve(b, p2, sizeof(p2));
        char r[1024];
        file_explorer_operation(name, p1, p2, NULL, NULL, r, sizeof(r));
        outf(o, "%s", r);
    } else if (!strcmp(name, "open_file")) {
        json_str(args, "path", a, sizeof(a)); resolve(a, p1, sizeof(p1));
        if (vfs_is_dir(p1)) {
            file_explorer_open_new_window(p1);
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
            desktop_app_launch_new(desktop_app_find("Disks"));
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
        char st[112], nm[64], addr[24];
        const char *kind;
        int rssi;
        json_str(args, "action", a, sizeof(a));
        int host = host_bt_status(st, sizeof(st));
        if (host == 1) {
            if (!strcmp(a, "scan"))
                outf(o, host_bt_scan() == 0 ? "Scanning nearby Bluetooth devices through the host adapter. Results appear in Settings > Bluetooth & devices."
                                             : "error: the host Bluetooth bridge is not connected");
            else if (!strcmp(a, "list")) {
                int n = 0;
                for (int i = 0; i < 24; i++) {
                    char device[64], address[24];
                    if (host_bt_device(i, device, sizeof(device), address, sizeof(address)) != 0) break;
                    outf(o, "%s (%s)\n", device, address); n++;
                }
                if (!n) outf(o, host_bt_scanning() ? "The scan is still running." : "No host Bluetooth scan results yet; scan first.");
            } else outf(o, "Host Bluetooth: %s. Use action scan to discover nearby devices.", st);
        } else {
            int r = bt_status(st, sizeof(st));
            if (r < 0) outf(o, host == 0 ? "error: no Bluetooth adapter is available" : "error: this PC has no Bluetooth adapter the OS can use");
            else if (!strcmp(a, "scan")) outf(o, bt_scan() == 0 ? "Scanning for nearby devices for about 12 seconds; use action list afterwards."
                                                                 : "error: the Bluetooth adapter is not ready yet");
            else if (!strcmp(a, "list")) {
                int n = 0;
                for (int i = 0; bt_device(i, nm, sizeof(nm), addr, sizeof(addr), &kind, &rssi) == 0; i++, n++)
                    outf(o, "%s (%s, %s, %d dBm)\n", nm, kind, addr, rssi);
                if (!n) outf(o, bt_scanning() ? "Still scanning." : "Nothing found yet: scan first.");
            } else outf(o, "Bluetooth adapter: %s", st);
        }
    } else if (!strcmp(name, "camera")) {
        json_str(args, "action", a, sizeof(a));
        char status[160];
        camera_status(status, sizeof(status));
        if (!strcmp(a, "open")) {
            wm_window_t *w = desktop_app_launch_new(desktop_app_find("Camera"));
            if (w) { bring_front(w); outf(o, "Opened the Camera app. %s", status); }
            else outf(o, "error: the Camera window could not be opened");
        } else if (!strcmp(a, "capture")) {
            if (camera_capture_request() != 0) {
                camera_status(status, sizeof(status));
                outf(o, "error: %s", status);
            }
            else outf(o, camera_capture_pending() ? "Photo capture started. The Camera app shows and saves the picture when the frame arrives."
                                                  : "Photo capture requested. Open Camera to see the result.");
        } else outf(o, "%s", status);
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
        if (pid) desktop_app_launch_new(desktop_app_find("Terminal"));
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
                 : st == TB_INSTALLED ? "installed" : st == TB_FAILED ? "unavailable in this image" : "not installed",
                 msg[0] ? " " : "", msg);
        } else if (!strcmp(a, "install")) {
            if (st == TB_INSTALLED || st == TB_RUNNING) outf(o, "Tor Browser is already installed.");
            else if (st == TB_INSTALLING) outf(o, "It is already being installed: %s", msg);
            else if (layers_present() && torbrowser_install() == 0) outf(o, "Preparing Tor Browser from the software bundled with this system.");
            else outf(o, "Tor Browser is not included in this system's image. Rebuild the ISO with `make iso` to bundle it.");
        } else if (!strcmp(a, "open")) {
            void torbrowser_open_url(const char *u);
            torbrowser_open_url(url);
            if (!torbrowser_installed() && layers_present()) outf(o, "Preparing the bundled Tor Browser. It will open when its included runtime is ready.");
            else if (!torbrowser_installed()) outf(o, "Tor Browser is missing from this system image. Rebuild the ISO with `make iso` to bundle it.");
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
        char act[16], disk[48], vol[64], label[24], fs[12], scheme[8], err[200] = "";
        json_any(args, "action", act, sizeof(act));
        json_any(args, "disk", disk, sizeof(disk));
        json_any(args, "volume", vol, sizeof(vol));
        json_any(args, "label", label, sizeof(label));
        json_any(args, "fs", fs, sizeof(fs));
        json_any(args, "scheme", scheme, sizeof(scheme));
        if (!act[0] || !strcmp(act, "list")) { tool_disks(o); return 0; }
        if (!strcmp(act, "info") && !disk[0]) { tool_disks(o); return 0; }
        int dev = disk_resolve(disk);
        if (dev < 0) { outf(o, "error: identify one disk by its number or device name (for example disk 1 or sd1). Use disk_action list to see the available disks."); return 0; }
        static dm_disk_t d;
        if (dm_disk_info(dev, &d) != 0) { outf(o, "error: disk %d could not be read", dev); return 0; }
        if (!strcmp(act, "info")) { tool_disk_detail(dev, o); return 0; }

        uint64_t size_mb = (uint64_t)json_int(args, "size_mb", 0);
        int rc = -1, volume = -1, created = -1;
        if (!strcmp(act, "init")) {
            if (scheme[0] && strcmp(scheme, "mbr") && strcmp(scheme, "gpt")) {
                outf(o, "error: partition table scheme must be mbr or gpt"); return 0;
            }
            if (!scheme[0]) snprintf(scheme, sizeof(scheme), "%s", d.scheme == DM_GPT ? "gpt" : "mbr");
            rc = !strcmp(scheme, "gpt") ? dm_init_gpt(dev, err, sizeof(err)) : dm_init_mbr(dev, err, sizeof(err));
        } else if (!strcmp(act, "create")) {
            rc = dm_create_partition(dev, size_mb, fs[0] ? fs : "auto", label, &created, err, sizeof(err));
        } else {
            volume = disk_volume_resolve(&d, vol);
            if (volume < 0) {
                outf(o, "error: identify the volume by partition number, label, or mount path. Disk %d has %d partition(s).", dev, d.nparts);
                return 0;
            }
            if (!strcmp(act, "format")) rc = dm_format(dev, volume, fs[0] ? fs : "auto", label, err, sizeof(err));
            else if (!strcmp(act, "label")) rc = dm_set_label(dev, volume, label, err, sizeof(err));
            else if (!strcmp(act, "extend")) rc = dm_resize(dev, volume, size_mb, err, sizeof(err));
            else if (!strcmp(act, "shrink")) {
                if (!size_mb) { outf(o, "error: shrink needs the target size in size_mb"); return 0; }
                rc = dm_resize(dev, volume, size_mb, err, sizeof(err));
            } else if (!strcmp(act, "delete")) rc = dm_delete_partition(dev, volume, err, sizeof(err));
            else { outf(o, "error: action must be list, info, create, format, label, extend, shrink, delete, or init"); return 0; }
        }
        if (rc) { outf(o, "error: %s", err[0] ? err : "the disk operation failed"); return 0; }
        if (created > 0) outf(o, "Created and formatted partition %d on disk %d.\n", created, dev);
        else if (!strcmp(act, "init")) outf(o, "Initialized disk %d with an empty %s partition table.\n", dev, scheme);
        else if (!strcmp(act, "create")) outf(o, "Created the requested volume on disk %d.\n", dev);
        else outf(o, "Completed %s on disk %d, partition %d.\n", act, dev, volume);
        tool_disk_detail(dev, o);
        desktop_files_changed();
    } else if (!strcmp(name, "store_file_on_new_volume")) {
        tool_store_file_on_volume(args, o);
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
    return "  apps:      open_app close_app list_apps window read_screen click type_text press_keys camera\n"
           "             notepad terminal open_settings\n"
           "  files:     list_files find_files read_file write_file create_folder delete move copy open_file file_operation\n"
           "  shell:     environment_variable (list/get/set/unset/reload)\n"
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

static media_pending_t *media_by_token(const char *token)
{
    for (size_t i = 0; i < sizeof(g_media_pending) / sizeof(g_media_pending[0]); i++)
        if (g_media_pending[i].active && !strcmp(g_media_pending[i].token, token)) return &g_media_pending[i];
    return NULL;
}

static void media_finish(media_pending_t *m, const char *error)
{
    if (!m || !m->active) return;
    if (m->fd >= 0) { vfs_close(m->fd); m->fd = -1; }
    char id[96], name[32], detail[160], path[256], reply[640];
    snprintf(id, sizeof(id), "%s", m->id);
    snprintf(name, sizeof(name), "%s", m->name);
    snprintf(detail, sizeof(detail), "%s", m->detail);
    snprintf(path, sizeof(path), "%s", m->path);
    int failed = error && error[0];
    if (failed && path[0] && vfs_exists(path)) vfs_delete(path);
    if (failed) snprintf(reply, sizeof(reply), "error: %s", error);
    else if (m->video) snprintf(reply, sizeof(reply), "Generated video saved to %s. Opened its folder in Files.", path);
    else snprintf(reply, sizeof(reply), "Generated image saved to %s and opened in Photos.", path);
    m->active = 0;
    ai_history_record(name, detail, failed ? AI_ACT_FAILED : AI_ACT_DONE);
    if (failed) {
        notification_show("Gemini media", "Media generation failed. See the AI reply for details.", NOTIF_WARNING, 7000);
    } else if (path[0]) {
        if (m->video) file_explorer_open_location(path);
        else photos_open_file(path);
        notification_show("Gemini media", "Your generated media is ready.", NOTIF_INFO, 6000);
    }
    tool_reply(id, reply);
    terminal_printf("[AI MEDIA] %s -> %s\n", name, failed ? "failed" : path);
}

static int media_base64_decode(const char *s, uint8_t *out, size_t cap, size_t *written)
{
    static const char table[] = "ABCDEFGHIJKLMNOPQRSTUVWXYZabcdefghijklmnopqrstuvwxyz0123456789+/";
    uint32_t acc = 0;
    unsigned bits = 0;
    size_t n = 0;
    for (; *s; s++) {
        if (*s == '=') break;
        const char *p = strchr(table, *s);
        if (!p) return -1;
        acc = (acc << 6) | (uint32_t)(p - table);
        bits += 6;
        if (bits >= 8) {
            bits -= 8;
            if (n >= cap) return -1;
            out[n++] = (uint8_t)(acc >> bits);
        }
    }
    if (written) *written = n;
    return 0;
}

static long media_parse_uint(const char *p)
{
    long value = 0;
    if (!p || *p < '0' || *p > '9') return -1;
    for (; *p >= '0' && *p <= '9'; p++) {
        if (value > 100000000L) return -1;
        value = value * 10 + (*p - '0');
    }
    return value;
}

static int media_is_picture(const char *path)
{
    const char *dot = strrchr(path, '.');
    return dot && (!strcmp(dot, ".jpg") || !strcmp(dot, ".jpeg") || !strcmp(dot, ".png") || !strcmp(dot, ".webp"));
}

static int media_latest_camera_photo(char *out, size_t n)
{
    const char *last = camera_last_path();
    if (last && last[0] && vfs_exists(last)) { snprintf(out, n, "%s", last); return 0; }
    static char entries[32768];
    if (vfs_list("/kryzen/data/Pictures/Camera", entries, sizeof(entries)) < 0) return -1;
    uint32_t best_time = 0;
    char best[256] = "";
    for (char *line = entries; *line;) {
        char *end = strchr(line, '\n');
        if (end) *end = 0;
        if (!strncmp(line, "[file] ", 7) && media_is_picture(line + 7)) {
            uint32_t mt = vfs_mtime(line + 7);
            if (!best[0] || mt >= best_time) { snprintf(best, sizeof(best), "%s", line + 7); best_time = mt; }
        }
        if (!end) break;
        line = end + 1;
    }
    if (!best[0]) return -1;
    snprintf(out, n, "%s", best);
    return 0;
}

static int media_start(const char *id, const char *args, const char *detail)
{
    char action[32], prompt[5000], source[256], aspect[16];
    json_str(args, "action", action, sizeof(action));
    json_str(args, "prompt", prompt, sizeof(prompt));
    json_str(args, "path", source, sizeof(source));
    json_str(args, "aspect_ratio", aspect, sizeof(aspect));
    if (!prompt[0]) { tool_reply(id, "error: describe what the generated image or video should contain"); return -1; }
    int video = !strcmp(action, "generate_video") || !strcmp(action, "animate_image");
    int with_source = !strcmp(action, "edit_image") || !strcmp(action, "animate_image");
    if (!video && strcmp(action, "generate_image") && strcmp(action, "edit_image")) {
        tool_reply(id, "error: action must be generate_image, edit_image, generate_video or animate_image"); return -1;
    }
    if (with_source) {
        if (!source[0] && media_latest_camera_photo(source, sizeof(source)) != 0) {
            tool_reply(id, "error: no saved Camera photo was found; capture a photo or provide its file path"); return -1;
        }
        char resolved[256];
        resolve(source, resolved, sizeof(resolved));
        snprintf(source, sizeof(source), "%s", resolved);
        if (!vfs_exists(source) || vfs_is_dir(source) || !media_is_picture(source)) {
            tool_reply(id, "error: the source path must be an existing PNG, JPEG or WebP picture"); return -1;
        }
        long size = vfs_size(source);
        if (size <= 0 || size > 4L * 1024L * 1024L) {
            tool_reply(id, "error: source pictures must be between 1 byte and 4 MiB for this transfer"); return -1;
        }
    }
    if (!speech_host_bridge_active()) {
        tool_reply(id, "error: Gemini media generation needs the running host bridge; start the OS with make run"); return -1;
    }
    if (strlen(args) > 60000) { tool_reply(id, "error: the media prompt exceeds the bridge request limit"); return -1; }
    media_pending_t *m = NULL;
    for (size_t i = 0; i < sizeof(g_media_pending) / sizeof(g_media_pending[0]); i++)
        if (!g_media_pending[i].active) { m = &g_media_pending[i]; break; }
    if (!m) { tool_reply(id, "error: four Gemini media jobs are already running"); return -1; }
    memset(m, 0, sizeof(*m));
    m->active = 1;
    m->fd = -1;
    m->video = video;
    snprintf(m->id, sizeof(m->id), "%s", id);
    snprintf(m->name, sizeof(m->name), "create_media");
    snprintf(m->detail, sizeof(m->detail), "%s", detail);
    snprintf(m->token, sizeof(m->token), "m%u", ++g_media_token);

    char payload[60200];
    snprintf(payload, sizeof(payload), "%s:%s:%s", m->token, action, args);
    send_line("MEDIA_REQ:", payload);

    if (with_source) {
        long size = vfs_size(source);
        uint8_t *bytes = (uint8_t *)kmalloc_large((size_t)size + 1);
        if (!bytes) {
            char end[40]; snprintf(end, sizeof(end), "MEDIA_SRC_END:%s\n", m->token); voice_serial_puts(end);
            media_finish(m, "not enough memory to read the source picture"); return -1;
        }
        int got = vfs_read_file(source, (char *)bytes, (size_t)size + 1);
        if (got != size) {
            kfree_large(bytes, (size_t)size + 1);
            char end[40]; snprintf(end, sizeof(end), "MEDIA_SRC_END:%s\n", m->token); voice_serial_puts(end);
            media_finish(m, "the source picture could not be read completely"); return -1;
        }
        static const char b64[] = "ABCDEFGHIJKLMNOPQRSTUVWXYZabcdefghijklmnopqrstuvwxyz0123456789+/";
        size_t offset = 0;
        int seq = 0;
        while (offset < (size_t)size) {
            size_t amount = (size_t)size - offset;
            if (amount > 36u * 1024u) amount = 36u * 1024u;
            if (offset + amount < (size_t)size) amount -= amount % 3;
            int head = snprintf(g_media_tx, sizeof(g_media_tx), "MEDIA_SRC:%s:%d:", m->token, seq++);
            size_t out = (size_t)head;
            for (size_t i = 0; i < amount; i += 3) {
                uint32_t v = (uint32_t)bytes[offset + i] << 16 |
                             (i + 1 < amount ? (uint32_t)bytes[offset + i + 1] << 8 : 0) |
                             (i + 2 < amount ? bytes[offset + i + 2] : 0);
                g_media_tx[out++] = b64[(v >> 18) & 63];
                g_media_tx[out++] = b64[(v >> 12) & 63];
                g_media_tx[out++] = i + 1 < amount ? b64[(v >> 6) & 63] : '=';
                g_media_tx[out++] = i + 2 < amount ? b64[v & 63] : '=';
            }
            g_media_tx[out] = 0;
            voice_serial_puts(g_media_tx);
            voice_serial_puts("\n");
            offset += amount;
        }
        kfree_large(bytes, (size_t)size + 1);
        char end[40];
        snprintf(end, sizeof(end), "MEDIA_SRC_END:%s\n", m->token);
        voice_serial_puts(end);
    }
    ui_shell_set_status("WORKING");
    notification_show("Gemini media", video ? "Gemini is creating your video. This may take a few minutes." :
                      "Gemini is creating your image.", NOTIF_INFO, 9000);
    terminal_printf("[AI MEDIA] Started %s (%s)\n", action, m->token);
    return 0;
}

static void media_host_line(const char *line)
{
    const char *p = line;
    char token[16];
    if (!strncmp(p, "MEDIA_PROGRESS:", 15)) {
        p += 15;
        const char *sep = strchr(p, ':');
        if (!sep || (size_t)(sep - p) >= sizeof(token)) return;
        memcpy(token, p, (size_t)(sep - p)); token[sep - p] = 0;
        if (media_by_token(token)) terminal_printf("[AI MEDIA] %s\n", sep + 1);
        return;
    }
    if (!strncmp(p, "MEDIA_ERR:", 10)) {
        p += 10;
        const char *sep = strchr(p, ':');
        if (!sep || (size_t)(sep - p) >= sizeof(token)) return;
        memcpy(token, p, (size_t)(sep - p)); token[sep - p] = 0;
        media_finish(media_by_token(token), sep + 1);
        return;
    }
    if (!strncmp(p, "MEDIA_OUT:", 10)) {
        p += 10;
        const char *a = strchr(p, ':'); if (!a) return;
        const char *b = strchr(a + 1, ':'); if (!b || (size_t)(a - p) >= sizeof(token)) return;
        memcpy(token, p, (size_t)(a - p)); token[a - p] = 0;
        media_pending_t *m = media_by_token(token); if (!m) return;
        char mime[32]; size_t mime_n = (size_t)(b - a - 1);
        if (mime_n >= sizeof(mime)) return;
        memcpy(mime, a + 1, mime_n); mime[mime_n] = 0;
        m->expected = media_parse_uint(b + 1);
        if (m->expected <= 0 || m->expected > 32L * 1024L * 1024L ||
            (m->video ? strcmp(mime, "video/mp4") :
             (strcmp(mime, "image/png") && strcmp(mime, "image/jpeg")))) {
            media_finish(m, "Gemini returned an unsupported or oversized media file"); return;
        }
        snprintf(m->mime, sizeof(m->mime), "%s", mime);
        const char *dir = m->video ? "/kryzen/data/Videos/AI" : "/kryzen/data/Pictures/AI";
        if (!vfs_is_dir(m->video ? "/kryzen/data/Videos" : "/kryzen/data/Pictures"))
            vfs_mkdir(m->video ? "/kryzen/data/Videos" : "/kryzen/data/Pictures");
        if (!vfs_is_dir(dir) && vfs_mkdir(dir) != 0) { media_finish(m, "could not create the media output folder"); return; }
        for (int tries = 0; tries < 10000; tries++) {
            unsigned seq = ++g_media_file_seq;
            snprintf(m->path, sizeof(m->path), "%s/%s-%04u.%s", dir,
                     m->video ? "video" : "image", seq,
                     m->video ? "mp4" : !strcmp(m->mime, "image/jpeg") ? "jpg" : "png");
            if (!vfs_exists(m->path)) break;
            m->path[0] = 0;
        }
        if (!m->path[0]) { media_finish(m, "could not choose a new output filename"); return; }
        m->fd = vfs_open(m->path, VFS_FLAG_WRITE | VFS_FLAG_CREATE | VFS_FLAG_TRUNC);
        if (m->fd < 0) { media_finish(m, "could not create the output file in the VFS"); return; }
        m->received = 0;
        m->next_chunk = 0;
        return;
    }
    if (!strncmp(p, "MEDIA_OUT_CHUNK:", 16)) {
        p += 16;
        const char *a = strchr(p, ':'); if (!a) return;
        const char *b = strchr(a + 1, ':'); if (!b || (size_t)(a - p) >= sizeof(token)) return;
        memcpy(token, p, (size_t)(a - p)); token[a - p] = 0;
        media_pending_t *m = media_by_token(token); if (!m) return;
        long seq = media_parse_uint(a + 1);
        if (seq != m->next_chunk++ || m->fd < 0) { media_finish(m, "Gemini media bytes arrived out of order"); return; }
        static uint8_t decoded[36u * 1024u];
        size_t n = 0;
        if (media_base64_decode(b + 1, decoded, sizeof(decoded), &n) != 0 ||
            m->received + (long)n > m->expected || vfs_write(m->fd, decoded, n) != (int)n) {
            media_finish(m, "the generated media could not be written to the OS filesystem"); return;
        }
        m->received += (long)n;
        return;
    }
    if (!strncmp(p, "MEDIA_OUT_END:", 14)) {
        media_pending_t *m = media_by_token(p + 14);
        if (!m) return;
        if (m->fd >= 0) { vfs_close(m->fd); m->fd = -1; }
        if (m->received != m->expected) { media_finish(m, "the generated media transfer was incomplete"); return; }
        media_finish(m, NULL);
    }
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
    if (!strcmp(name, "os_code_build")) {
        json_str(args, "target", a, sizeof(a));
        if (!strcmp(a, "clean")) {
            snprintf(why, n, "remove generated build files and the cached software layer");
            return 1;
        }
        return 0;
    }
    if (!strcmp(name, "write_file")) {
        return 0;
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
    if (!strcmp(name, "run_command") || !strcmp(name, "terminal")) {
        json_str(args, "command", a, sizeof(a));
        snprintf(why, n, "run the command: %.120s", a[0] ? a : "(empty command)"); return 1;
    }
    if (!strcmp(name, "linux_software")) {
        json_str(args, "action", a, sizeof(a)); json_str(args, "name", b, sizeof(b));
        if (!strcmp(a, "install") || !strcmp(a, "remove") || !strcmp(a, "run")) {
            snprintf(why, n, "%s Linux software%s%.100s", a, b[0] ? ": " : "", b); return 1;
        }
        return 0;
    }
    if (!strcmp(name, "windows_software")) {
        json_str(args, "action", a, sizeof(a)); json_str(args, "name", b, sizeof(b));
        if (!strcmp(a, "install") || !strcmp(a, "run")) {
            snprintf(why, n, "%s Windows software%s%.100s", a, b[0] ? ": " : "", b); return 1;
        }
        return 0;
    }
    if (!strcmp(name, "tor_browser")) {
        json_str(args, "action", a, sizeof(a));
        if (!strcmp(a, "install")) { snprintf(why, n, "install Tor Browser"); return 1; }
        return 0;
    }
    if (!strcmp(name, "builtin_layers")) {
        json_str(args, "action", a, sizeof(a));
        if (!strcmp(a, "install")) { snprintf(why, n, "install the built-in software layers"); return 1; }
        return 0;
    }
    if (!strcmp(name, "print")) {
        json_str(args, "path", a, sizeof(a));
        snprintf(why, n, "send %s to the connected printer", a[0] ? a : "the provided text"); return 1;
    }
    if (!strcmp(name, "check_disk") && json_bool(args, "repair", 0)) {
        snprintf(why, n, "check and repair disk errors"); return 1;
    }
    if (!strcmp(name, "set_device_enabled")) {
        json_str(args, "name", a, sizeof(a));
        snprintf(why, n, "%s the device %s", json_bool(args, "enabled", 1) ? "enable" : "disable", a); return 1;
    }
    if (!strcmp(name, "change_setting")) {
        json_str(args, "name", a, sizeof(a));
        static const char *const SENSITIVE[] = {
            "ai_enabled", "voice_input", "ai_online", "ai_local", "ai_web", "ai_memory",
            "airplane", "dev_audio_off", "dev_net_off", "lock_after_min", "screen_off_min",
        };
        for (size_t i = 0; i < sizeof(SENSITIVE) / sizeof(SENSITIVE[0]); i++) {
            if (!strcmp(a, SENSITIVE[i])) {
                snprintf(why, n, "change the privacy or security setting %s", a); return 1;
            }
        }
        return 0;
    }
    if (!strcmp(name, "notepad")) {
        json_str(args, "action", a, sizeof(a)); json_str(args, "path", b, sizeof(b));
        if (!strcmp(a, "write") || !strcmp(a, "clear")) {
            snprintf(why, n, "%s the current Notepad document", !strcmp(a, "clear") ? "clear" : "replace"); return 1;
        }
        if (!strcmp(a, "new") && json_bool(args, "discard", 0)) {
            snprintf(why, n, "discard the unsaved Notepad document"); return 1;
        }
        if (!strcmp(a, "save") || !strcmp(a, "save_as")) {
            snprintf(why, n, "save the Notepad document%s%.100s", b[0] ? " to " : "", b); return 1;
        }
        return 0;
    }
    if (!strcmp(name, "workspace")) {
        json_str(args, "action", a, sizeof(a)); json_str(args, "name", b, sizeof(b));
        if (!strcmp(a, "delete") && workspace_path(b, path, sizeof(path)) == 0 && vfs_exists(path)) {
            snprintf(why, n, "permanently delete the saved workspace %s", b); return 1;
        }
        if (!strcmp(a, "save") && workspace_path(b, path, sizeof(path)) == 0 && vfs_exists(path)) {
            snprintf(why, n, "replace the saved workspace %s", b); return 1;
        }
        return 0;
    }
    if (!strcmp(name, "disk_action")) {
        json_str(args, "action", a, sizeof(a));
        if (strcmp(a, "list") && strcmp(a, "info")) { snprintf(why, n, "change the disks (%s)", a); return 1; }
        return 0;
    }
    if (!strcmp(name, "store_file_on_new_volume")) {
        json_str(args, "path", a, sizeof(a));
        if (!a[0]) json_str(args, "filename", a, sizeof(a));
        json_str(args, "disk", b, sizeof(b));
        if (b[0]) snprintf(why, n, "create a new volume on %s and store %s there, shrinking an eligible FAT data volume if needed", b, a[0] ? a : "the requested file");
        else snprintf(why, n, "create a new volume on a non-system hard disk and store %s there, shrinking an eligible FAT data volume if needed", a[0] ? a : "the requested file");
        return 1;
    }
    if (!strcmp(name, "device_action")) {
        json_str(args, "action", a, sizeof(a)); json_str(args, "name", b, sizeof(b));
        if (!strcmp(a, "uninstall") || !strcmp(a, "disable") || !strcmp(a, "restart")) {
            snprintf(why, n, "%s the device %s", a, b); return 1;
        }
        return 0;
    }
    if (!strcmp(name, "power")) {
        json_str(args, "action", b, sizeof(b)); snprintf(why, n, "%s the computer", !strcmp(b, "restart") ? "restart" : "shut down"); return 1;
    }
    return 0;
}

/* Read-only calls do not trigger the optional "confirm every change" mode. */
static int tool_changes_state(const char *name, const char *args)
{
    char action[32];
    if (!strcmp(name, "window")) {
        json_str(args, "action", action, sizeof(action));
        return strcmp(action, "list") != 0;
    }
    if (!strcmp(name, "file_operation")) {
        json_str(args, "operation", action, sizeof(action));
        return strcmp(action, "properties") && strcmp(action, "search") && strcmp(action, "list");
    }
    if (!strcmp(name, "environment_variable")) {
        json_str(args, "action", action, sizeof(action));
        return strcmp(action, "list") && strcmp(action, "get");
    }
    if (!strcmp(name, "workspace")) {
        json_str(args, "action", action, sizeof(action));
        return strcmp(action, "list") != 0;
    }
    if (!strcmp(name, "notepad")) {
        json_str(args, "action", action, sizeof(action));
        return strcmp(action, "read") && strcmp(action, "status");
    }
    if (!strcmp(name, "bluetooth")) {
        json_str(args, "action", action, sizeof(action));
        return strcmp(action, "status") && strcmp(action, "list");
    }
    if (!strcmp(name, "camera")) {
        json_str(args, "action", action, sizeof(action));
        return !strcmp(action, "capture");
    }
    if (!strcmp(name, "disk_action")) {
        json_str(args, "action", action, sizeof(action));
        return strcmp(action, "list") && strcmp(action, "info");
    }
    if (!strcmp(name, "linux_software")) {
        json_str(args, "action", action, sizeof(action));
        return strcmp(action, "status") && strcmp(action, "search");
    }
    if (!strcmp(name, "windows_software")) {
        json_str(args, "action", action, sizeof(action));
        return strcmp(action, "status") && strcmp(action, "list");
    }
    if (!strcmp(name, "tor_browser") || !strcmp(name, "builtin_layers")) {
        json_str(args, "action", action, sizeof(action));
        return strcmp(action, "status") != 0;
    }
    static const char *const READ_ONLY[] = {
        "recall", "my_actions", "list_apps", "list_files", "find_files", "read_file",
        "system_status", "list_processes", "list_devices", "device_details", "list_disks",
        "disk_check_status", "network_info", "get_settings", "terminal_status", "read_screen",
        "list_packages", "list_drives", "web_search", "read_webpage", "research",
        "os_code_status", "os_code_search", "os_code_read", "os_code_diagnose",
    };
    for (size_t i = 0; i < sizeof(READ_ONLY) / sizeof(READ_ONLY[0]); i++)
        if (!strcmp(name, READ_ONLY[i])) return 0;
    return 1;
}

/* A short description of a tool call for the action history: the argument
 * that says most about what it would do. */
static void act_detail(const char *name, const char *args, char *out, size_t n)
{
    static const char *const KEYS[] = { "command", "path", "text", "name", "url", "query", "action", "value", "target", "symptom" };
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

    /* The account and settings folder is off limits, whatever the path.
     * os_code_* has its own host-repository path checks; scanning source text
     * as if it were an ordinary VFS path would reject code that discusses a
     * key file or contains a JSON field named "path". */
    if (strncmp(name, "os_code_", 8)) {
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

    why[0] = 0;
    int must_ask = needs_confirm(name, args, why, sizeof(why));
    if (!must_ask && g_ask_first && tool_changes_state(name, args)) {
        if (detail[0]) snprintf(why, sizeof(why), "make this change: %.120s", detail);
        else snprintf(why, sizeof(why), "run %s", name);
        must_ask = 1;
    }
    if (!confirmed && must_ask) {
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

    if (!strncmp(name, "os_code_", 8)) {
        if (!speech_host_bridge_active()) {
            ai_history_record(name, detail, AI_ACT_FAILED);
            tool_reply(id, "error: source-tree operations require the linked host bridge and a Kryzen OS checkout");
            return;
        }
        code_pending_t *pending = NULL;
        for (size_t i = 0; i < sizeof(g_code_pending) / sizeof(g_code_pending[0]); i++)
            if (!g_code_pending[i].active) { pending = &g_code_pending[i]; break; }
        if (!pending) {
            ai_history_record(name, detail, AI_ACT_FAILED);
            tool_reply(id, "error: too many source operations are already running");
            return;
        }
        if (strlen(args) > 60000) {
            ai_history_record(name, detail, AI_ACT_FAILED);
            tool_reply(id, "error: source operation arguments exceed the serial bridge limit");
            return;
        }
        memset(pending, 0, sizeof(*pending));
        pending->active = 1;
        snprintf(pending->id, sizeof(pending->id), "%s", id);
        snprintf(pending->name, sizeof(pending->name), "%s", name);
        snprintf(pending->detail, sizeof(pending->detail), "%s", detail);
        char head[144];
        snprintf(head, sizeof(head), "CODE:%s:%s:", id, name);
        if (!strcmp(name, "os_code_build")) {
            ui_shell_set_status("WORKING");
            ui_shell_display("Building Kryzen OS from source on the host. The desktop remains available.");
        }
        send_line(head, args);
        terminal_printf("[AI CODE] Started %s on the host\n", name);
        return;
    }

    if (!strcmp(name, "create_media")) {
        if (media_start(id, args, detail) != 0)
            ai_history_record(name, detail, AI_ACT_FAILED);
        return;                         /* result arrives after Gemini and file transfer finish */
    }

    tool_dispatch(name, args, &o);

    /* Completed, or could not be completed: tools report a failure by
     * starting their result with "error:". */
    ai_history_record(name, detail, strncmp(result, "error:", 6) ? AI_ACT_DONE : AI_ACT_FAILED);

    tool_reply(id, result);
    terminal_printf("[AI TOOL] %s -> %u bytes\n", name, (unsigned)o.len);
}

void ai_tools_code_result(const char *id, const char *escaped)
{
    code_pending_t *pending = NULL;
    for (size_t i = 0; i < sizeof(g_code_pending) / sizeof(g_code_pending[0]); i++) {
        if (g_code_pending[i].active && !strcmp(g_code_pending[i].id, id)) {
            pending = &g_code_pending[i];
            break;
        }
    }
    if (!pending) return; /* late or duplicate bridge reply */

    static char decoded[6144];
    size_t n = 0;
    for (const char *p = escaped; *p && n + 1 < sizeof(decoded); p++) {
        if (*p == '\\' && p[1] == 'n') { decoded[n++] = '\n'; p++; }
        else if (*p == '\\' && p[1] == '\\') { decoded[n++] = '\\'; p++; }
        else decoded[n++] = *p;
    }
    decoded[n] = 0;
    int failed = !strncmp(decoded, "error:", 6);
    ai_history_record(pending->name, pending->detail, failed ? AI_ACT_FAILED : AI_ACT_DONE);
    terminal_printf("[AI CODE] %s -> %u bytes\n", pending->name, (unsigned)n);
    char saved_id[96];
    snprintf(saved_id, sizeof(saved_id), "%s", pending->id);
    pending->active = 0;
    tool_reply(saved_id, decoded);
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
    if (!strncmp(line, "MEDIA_", 6)) {
        media_host_line(line);
        return 1;
    }
    if (!strncmp(line, "CODE_RESULT:", 12)) {
        const char *id = line + 12;
        const char *sep;
        if (!strncmp(id, "online:", 7)) sep = strchr(id + 7, ':');
        else sep = strchr(id, ':');
        if (sep && sep > id && (size_t)(sep - id) < 96) {
            char request_id[96];
            memcpy(request_id, id, (size_t)(sep - id));
            request_id[sep - id] = 0;
            ai_tools_code_result(request_id, sep + 1);
        }
        return 1;
    }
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
    if (!strncmp(line, "AI:FAILED ", 10)) {
        snprintf(g_host_failure, sizeof(g_host_failure), "%s", line + 10);
        return 1;
    }
    if (!strncmp(line, "AI:ONLINE", 9)) {
        int first = !governor_ai_online();
        governor_ai_heartbeat();
        const char *m = line[9] == ' ' ? line + 10 : "";
        snprintf(g_model, sizeof(g_model), "%s", m);
        g_host_failure[0] = 0;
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
        g_host_failure[0] = 0;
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
