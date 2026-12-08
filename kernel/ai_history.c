/*
 * JARVIS AI OS — the record of what the AI did (kernel/ai_history.c)
 *
 * Concept document, 9 Autonomy, Trust and User Control: "Users should be
 * able to stop an active task, revoke permissions and inspect a history of
 * important actions", and "The assistant should distinguish between actions
 * it has completed, actions it has only suggested and actions it could not
 * complete." Section 16 asks for the same thing as a security property: "an
 * inspectable record of important AI actions, approvals, changes and
 * external sharing."
 *
 * Every tool the AI runs passes through run_tool() in kernel/ai_tools.c, so
 * that one place records it here, with how it ended:
 *
 *   done      the tool ran and reported success
 *   failed    it ran and reported an error        (could not complete)
 *   asked     it needed the owner's approval      (suggested, not done)
 *   allowed   the owner approved it
 *   denied    the owner refused it
 *   blocked   the OS refused it (protected folder, stored keys, locked PC)
 *
 * The log is per account and lives in /kryzen/system, which vfs_is_private()
 * keeps out of reach of every AI file tool: the AI cannot quietly edit the
 * record of its own actions. It is read back through ai_history_list() for
 * the Terminal's `actions` command, and through a read-only tool so the AI
 * can answer "what have you done?" from the record instead of memory.
 */
#include "kernel.h"
#include <string.h>
#include <stdio.h>

#define ACT_RING   96                   /* recent actions kept in RAM */
#define ACT_LINE   176
#define LOG_MAX    (192 * 1024)         /* then the oldest half is dropped */

static const char *const STATUS_WORD[] = {
    "done", "failed", "asked", "allowed", "denied", "blocked",
};

typedef struct {
    char    text[ACT_LINE];
    uint8_t status;
    int64_t when;
} act_t;

static act_t   g_ring[ACT_RING];
static int     g_head, g_n;
static int     g_uid = -1;

static void log_path(int uid, char *out, size_t n)
{
    snprintf(out, n, "/kryzen/system/ai-actions-%d.log", uid);
}

/* Trim the log when it grows past LOG_MAX, keeping the newest half: an audit
 * trail that fills the disk protects nobody. */
static void rotate(const char *path)
{
    long size = vfs_size(path);
    if (size < LOG_MAX) return;
    static char buf[LOG_MAX + 1024];
    int len = vfs_read_file(path, buf, sizeof(buf) - 1);
    if (len <= 0) return;
    buf[len] = 0;
    int from = len / 2;
    while (from < len && buf[from] != '\n') from++;      /* start on a line */
    if (from >= len) return;
    from++;
    char head[128];
    int hl = snprintf(head, sizeof(head), "--- earlier entries trimmed ---\n");
    vfs_write_file(path, head, (size_t)hl);
    vfs_append(path, buf + from, (size_t)(len - from));
}

/* One line, control bytes stripped, so a tool argument cannot forge an
 * entry of its own by including a newline. */
static void clean(const char *in, char *out, size_t n)
{
    size_t k = 0;
    for (size_t i = 0; in && in[i] && k < n - 1; i++) {
        unsigned char c = (unsigned char)in[i];
        if (c == '\n' || c == '\r' || c == '\t') { if (k && out[k - 1] != ' ') out[k++] = ' '; }
        else if (c >= 0x20) out[k++] = (char)c;
    }
    while (k && out[k - 1] == ' ') k--;
    out[k] = 0;
}

void ai_history_record(const char *tool, const char *detail, int status)
{
    if (status < 0 || status >= (int)(sizeof(STATUS_WORD) / sizeof(STATUS_WORD[0]))) return;
    int uid = user_uid();
    if (uid != g_uid) { g_uid = uid; g_head = g_n = 0; }    /* never mix accounts */

    char what[ACT_LINE];
    if (detail && detail[0]) {
        char d[ACT_LINE];
        clean(detail, d, sizeof(d));
        snprintf(what, sizeof(what), "%s: %s", tool ? tool : "?", d);
    } else {
        snprintf(what, sizeof(what), "%s", tool ? tool : "?");
    }

    act_t *a = &g_ring[g_head];
    snprintf(a->text, sizeof(a->text), "%s", what);
    a->status = (uint8_t)status;
    a->when = sys_unix_time();
    g_head = (g_head + 1) % ACT_RING;
    if (g_n < ACT_RING) g_n++;

    if (uid <= 0) return;                                   /* nobody to file it under */
    char path[72], line[ACT_LINE + 64];
    log_path(uid, path, sizeof(path));
    int l = snprintf(line, sizeof(line), "%lld\t%s\t%s\n",
                     (long long)a->when, STATUS_WORD[status], a->text);
    vfs_mkdir("/kryzen/system");
    rotate(path);
    vfs_append(path, line, (size_t)l);
}

/* The `count` most recent actions, newest last, as the owner should read
 * them. Comes from RAM: this is the "what just happened" view. */
int ai_history_list(char *out, size_t n, int count)
{
    out[0] = 0;
    if (count <= 0 || count > g_n) count = g_n;
    if (!g_n) { snprintf(out, n, "The AI has not done anything yet this session.\n"); return 0; }

    size_t o = 0;
    int shown = 0;
    for (int i = count; i >= 1 && o + 16 < n; i--) {
        const act_t *a = &g_ring[(g_head - i + ACT_RING * 2) % ACT_RING];
        int64_t secs = a->when;
        int hh = 0, mm = 0;
        if (secs > 0) { hh = (int)((secs / 3600) % 24); mm = (int)((secs / 60) % 60); }
        o += (size_t)snprintf(out + o, n - o, "%02d:%02d  %-8s %s\n",
                              hh, mm, STATUS_WORD[a->status], a->text);
        shown++;
    }
    return shown;
}

/* How many of the recent actions ended each way, for a one-line summary. */
void ai_history_counts(int *done, int *failed, int *refused)
{
    int d = 0, f = 0, r = 0;
    for (int i = 0; i < g_n; i++) {
        switch (g_ring[i].status) {
        case AI_ACT_DONE:    d++; break;
        case AI_ACT_FAILED:  f++; break;
        case AI_ACT_DENIED:
        case AI_ACT_BLOCKED: r++; break;
        default: break;
        }
    }
    if (done) *done = d;
    if (failed) *failed = f;
    if (refused) *refused = r;
}

/* The owner clears their own record. The AI has no tool for this. */
int ai_history_clear(void)
{
    int uid = user_uid();
    g_head = g_n = 0;
    if (uid <= 0) return 0;
    char path[72];
    log_path(uid, path, sizeof(path));
    vfs_delete(path);
    terminal_puts("[AI LOG] the action history was cleared by the owner\n");
    return 0;
}

/* The whole filed record, oldest first, for `actions all`. */
int ai_history_read_log(char *out, size_t n)
{
    int uid = user_uid();
    out[0] = 0;
    if (uid <= 0) return 0;
    char path[72];
    log_path(uid, path, sizeof(path));
    int len = vfs_read_file(path, out, n - 1);
    if (len <= 0) { snprintf(out, n, "Nothing has been filed yet.\n"); return 0; }
    out[len] = 0;
    return len;
}
