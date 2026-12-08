/*
 * JARVIS AI OS — what the AI remembers about its owner (kernel/ai_memory.c)
 *
 * Concept document, 4.4 Memory and personalisation: the AI may keep the
 * owner's preferences, recurring workflows and project context, and that
 * memory "should be visible and manageable by the user. Users should be able
 * to review, correct, limit or clear information used for personalisation."
 *
 * So this is deliberately small and plain:
 *
 *   - one short line per remembered thing, no embeddings, nothing hidden;
 *   - one file per account, so one owner's memory is not another's;
 *   - the owner can list it, delete one line, or clear the lot, from the
 *     Terminal (`memory`) or by asking the AI;
 *   - it is off unless the owner turns it on (setting "ai_memory"), because
 *     the OS starts manual and nothing about the AI is assumed;
 *   - the file lives in /kryzen/system, which vfs_is_private() keeps out of
 *     reach of every AI file tool. The AI can only change its memory through
 *     the remember/forget tools, never by writing the file behind the
 *     owner's back.
 *
 * It is capped on purpose. A fixed, readable budget is worth more here than
 * an unbounded store the owner cannot survey: 64 lines a person can read in
 * a minute, rather than a growing profile they cannot.
 */
#include "kernel.h"
#include <string.h>
#include <stdio.h>

#define MEM_MAX   64                    /* remembered lines */
#define MEM_TEXT  192                   /* bytes in each */

static char g_mem[MEM_MAX][MEM_TEXT];
static int  g_count;
static int  g_uid = -1;                 /* whose memory is loaded (-1: none) */
static int  g_loaded;

static void mem_path(int uid, char *out, size_t n)
{
    snprintf(out, n, "/kryzen/system/ai-memory-%d", uid);
}

int ai_memory_enabled(void) { return setting_get_int("ai_memory", 0) ? 1 : 0; }

/* One line of stored text, with the newline and any stray control bytes
 * taken out, so a remembered fact can never forge a second line. */
static void clean(const char *in, char *out, size_t n)
{
    size_t k = 0;
    for (size_t i = 0; in[i] && k < n - 1; i++) {
        unsigned char c = (unsigned char)in[i];
        if (c == '\n' || c == '\r' || c == '\t') { if (k && out[k - 1] != ' ') out[k++] = ' '; }
        else if (c >= 0x20) out[k++] = (char)c;
    }
    while (k && out[k - 1] == ' ') k--;
    out[k] = 0;
}

static void save(void)
{
    static char buf[MEM_MAX * MEM_TEXT + 64];
    size_t o = 0;
    for (int i = 0; i < g_count; i++)
        o += (size_t)snprintf(buf + o, sizeof(buf) - o, "%s\n", g_mem[i]);
    char path[64];
    mem_path(g_uid, path, sizeof(path));
    vfs_mkdir("/kryzen/system");
    if (o == 0) vfs_delete(path);
    else        vfs_write_file(path, buf, o);
}

static void load(void)
{
    int uid = user_uid();
    if (g_loaded && uid == g_uid) return;
    g_uid = uid;
    g_loaded = 1;
    g_count = 0;
    if (uid <= 0) return;

    static char buf[MEM_MAX * MEM_TEXT + 64];
    char path[64];
    mem_path(uid, path, sizeof(path));
    int len = vfs_read_file(path, buf, sizeof(buf) - 1);
    if (len <= 0) return;
    buf[len] = 0;
    for (char *p = buf; *p && g_count < MEM_MAX; ) {
        char *e = strchr(p, '\n');
        if (e) *e = 0;
        if (*p) clean(p, g_mem[g_count], MEM_TEXT), g_count += g_mem[g_count][0] ? 1 : 0;
        if (!e) break;
        p = e + 1;
    }
}

/* The account changed: forget what was loaded, do not mix owners. */
void ai_memory_reload(void) { g_loaded = 0; g_count = 0; g_uid = -1; }

int ai_memory_count(void) { load(); return g_count; }

/* Remember one thing. Returns 0, or -1 with a reason in `err`. */
int ai_memory_add(const char *text, char *err, size_t errn)
{
    char line[MEM_TEXT];
    if (!ai_memory_enabled()) { snprintf(err, errn, "memory is off; turn it on in Settings"); return -1; }
    load();
    if (g_uid <= 0) { snprintf(err, errn, "nobody is signed in"); return -1; }
    clean(text ? text : "", line, sizeof(line));
    if (strlen(line) < 3) { snprintf(err, errn, "there is nothing to remember"); return -1; }
    for (int i = 0; i < g_count; i++)
        if (!strcmp(g_mem[i], line)) { snprintf(err, errn, "that is already remembered"); return -1; }
    if (g_count >= MEM_MAX) {
        snprintf(err, errn, "memory is full (%d lines); forget something first", MEM_MAX);
        return -1;
    }
    snprintf(g_mem[g_count++], MEM_TEXT, "%s", line);
    save();
    terminal_printf("[AI MEM] remembered: %s\n", line);
    return 0;
}

/* Forget line `index` (1-based), or everything when index is 0. The number
 * is the one ai_memory_list() printed, so the owner deletes what they read. */
int ai_memory_forget(int index, char *err, size_t errn)
{
    load();
    if (g_uid <= 0) { snprintf(err, errn, "nobody is signed in"); return -1; }
    if (index == 0) {
        if (!g_count) { snprintf(err, errn, "there is nothing remembered"); return -1; }
        terminal_printf("[AI MEM] cleared %d line(s)\n", g_count);
        g_count = 0;
        save();
        return 0;
    }
    if (index < 1 || index > g_count) { snprintf(err, errn, "there is no line %d", index); return -1; }
    terminal_printf("[AI MEM] forgot: %s\n", g_mem[index - 1]);
    for (int i = index - 1; i < g_count - 1; i++) snprintf(g_mem[i], MEM_TEXT, "%s", g_mem[i + 1]);
    g_count--;
    save();
    return 0;
}

/* Numbered, for the owner to read and pick from. */
int ai_memory_list(char *out, size_t n)
{
    load();
    size_t o = 0;
    out[0] = 0;
    if (!g_count) {
        snprintf(out, n, ai_memory_enabled() ? "Nothing is remembered yet.\n"
                                             : "Memory is off. Turn it on in Settings to let the AI remember things.\n");
        return 0;
    }
    for (int i = 0; i < g_count && o + 8 < n; i++)
        o += (size_t)snprintf(out + o, n - o, "%2d. %s\n", i + 1, g_mem[i]);
    return g_count;
}

/* Compact, for the system prompt. Empty when memory is off or empty, so the
 * prompt carries nothing the owner has not agreed to. */
int ai_memory_prompt(char *out, size_t n)
{
    out[0] = 0;
    if (!ai_memory_enabled()) return 0;
    load();
    if (!g_count) return 0;
    size_t o = (size_t)snprintf(out, n, "\nWhat you remember about this owner (they can see and delete any of it; "
                                        "keep it in mind, and do not repeat it back unless it is relevant):\n");
    for (int i = 0; i < g_count && o + 8 < n; i++)
        o += (size_t)snprintf(out + o, n - o, "- %s\n", g_mem[i]);
    return g_count;
}
