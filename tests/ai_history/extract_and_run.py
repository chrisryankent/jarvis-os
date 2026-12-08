#!/usr/bin/env python3
"""Host test for the AI conversation history in kernel/ai_online.c.

It does not copy the code: it cuts the real buffer helpers and the real
history functions out of kernel/ai_online.c, wraps them in a test main and
compiles that, so the test always exercises what the kernel ships.

Checked here:
  1. hist_add is all-or-nothing  — never a trailing comma, never half an
     object, so the request body stays valid JSON.
  2. hist_room empties the OLDEST tool results, keeps their messages (a
     provider 400s if a tool_call has no matching tool message), and keeps
     the text valid JSON throughout.
  3. hist_drop_turn and hist_make_room keep the message index in step with
     the text.
"""
import json, re, subprocess, sys, tempfile, pathlib

ROOT = pathlib.Path(__file__).resolve().parents[2]
SRC = (ROOT / "kernel" / "ai_online.c").read_text()


def cut(start_marker: str, end_marker: str, *, inclusive_end=True) -> str:
    i = SRC.index(start_marker)
    j = SRC.index(end_marker, i)
    return SRC[i : j + (len(end_marker) if inclusive_end else 0)]


# The growable buffer helpers, verbatim.
bufs = cut("typedef struct { char *p; size_t len, cap; int over; } buf_t;",
           'static void b_jstr(buf_t *b, const char *s) { b_jstr_n(b, s, strlen(s)); }')
# The history block, verbatim.
hist = cut("#define HIST_CAP", "static const char SYSTEM_PROMPT[] =", inclusive_end=False)
# Drop the parts of that block the test does not need (they pull in the kernel).
hist = hist.split("static const char SYSTEM_PROMPT")[0]

harness = r"""
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <stdint.h>
#include <stdarg.h>
#include <assert.h>

static int g_new_conversation;        /* referenced by the block, unused here */

@@BUFS@@
@@HIST@@

/* ---- test support ------------------------------------------------------- */
static int failures;
#define CHECK(cond, msg) do { if (!(cond)) { printf("FAIL: %%s\n", msg); failures++; } \
                              else printf("ok  : %%s\n", msg); } while (0)

/* The body the kernel would send, so the test can parse it as JSON. */
static void dump_body(const char *path)
{
    FILE *f = fopen(path, "w");
    fprintf(f, "{\"messages\":[%%.*s]}", (int)g_hist.len, g_hist.p);
    fclose(f);
}

static void add_tool(const char *id, size_t payload)
{
    static char msg[700000];
    static char big[650000];
    memset(big, 'x', payload); big[payload] = 0;
    buf_t m = { msg, 0, sizeof(msg), 0 };
    b_str(&m, "{\"role\":\"tool\",\"tool_call_id\":");
    b_jstr(&m, id);
    b_str(&m, ",\"content\":");
    b_jstr(&m, big);
    b_str(&m, "}");
    hist_add_msg(m.p, m.len, id);
}

static void add_user(const char *text)
{
    static char msg[4096];
    buf_t m = { msg, 0, sizeof(msg), 0 };
    b_str(&m, "{\"role\":\"user\",\"content\":");
    b_jstr(&m, text);
    b_str(&m, "}");
    hist_add(m.p, m.len);
}

int main(int argc, char **argv)
{
    const char *out = argc > 1 ? argv[1] : "/tmp/hist.json";

    /* 1. a plain exchange */
    hist_clear();
    g_turn_start[g_turns++] = 0;
    add_user("open notepad and write a letter");
    add_tool("call_1", 200);
    CHECK(g_hist.p[g_hist.len - 1] == '}', "history never ends on a comma");
    CHECK(g_msgs == 2, "both messages are indexed");

    /* 2. overflow: far more tool output than the buffer holds */
    size_t before = g_hist.len;
    for (int i = 0; i < 400; i++) {
        char id[32]; snprintf(id, sizeof(id), "call_%d", i + 2);
        add_tool(id, 6000);
    }
    CHECK(g_hist.len > before, "history grew");
    CHECK(g_hist.len + 1 <= HIST_CAP, "history stayed inside its buffer");
    CHECK(g_hist.p[g_hist.len - 1] == '}', "still never ends on a comma");
    CHECK(strstr(g_hist.p, ",,") == NULL, "no empty slot between messages");
    CHECK(strstr(g_hist.p, "dropped to make room") != NULL,
          "old results were emptied to make room");

    /* every indexed message must sit exactly where the index says */
    int placed = 1;
    for (int i = 0; i < g_msgs; i++)
        if (g_hist.p[g_msg_off[i]] != '{') placed = 0;
    CHECK(placed, "every indexed message starts at its recorded offset");

    dump_body(out);

    /* 3. dropping a failed turn puts the history back as it was.
     *    On a fresh history, so no compaction moves the offsets underneath
     *    the test (when the buffer IS full, shrinking old results shifts
     *    every later offset left -- which is why this starts clean). */
    hist_clear();
    g_turn_start[g_turns++] = 0;
    add_user("first request");
    add_tool("call_a", 300);
    size_t at_turn = g_hist.len;
    g_turn_start[g_turns++] = at_turn + 1;
    add_user("second request");
    add_tool("call_b", 500);
    int msgs_before_drop = g_msgs;
    hist_drop_turn();
    CHECK(g_hist.len == at_turn, "dropping the turn restored the length exactly");
    CHECK(g_hist.p[g_hist.len] == 0, "and terminated the text");
    CHECK(g_msgs == msgs_before_drop - 2, "the dropped turn left no index entries");
    CHECK(strstr(g_hist.p, "call_b") == NULL, "the dropped turn's messages are gone");
    CHECK(strstr(g_hist.p, "call_a") != NULL, "the kept turn is untouched");
    CHECK(g_hist.p[g_hist.len - 1] == '}', "no trailing comma after the drop");
    int in_range = 1;
    for (int i = 0; i < g_msgs; i++) if (g_msg_off[i] >= g_hist.len) in_range = 0;
    CHECK(in_range, "no index entry points past the end");

    /* 4. a drop while the buffer is full must still leave valid text */
    for (int i = 0; i < 400; i++) {
        char id[32]; snprintf(id, sizeof(id), "full_%d", i);
        add_tool(id, 6000);
    }
    g_turn_start[g_turns++] = g_hist.len + 1;
    add_user("a request that will fail");
    add_tool("call_fail", 4000);
    hist_drop_turn();
    CHECK(g_hist.p[g_hist.len - 1] == '}', "still no trailing comma when full");
    CHECK(strstr(g_hist.p, "call_fail") == NULL, "the failed turn is gone");
    dump_body(out);

    /* 5. the turn trimmer keeps text and index in step */
    hist_make_room();
    int still_placed = 1;
    for (int i = 0; i < g_msgs; i++)
        if (g_msg_off[i] >= g_hist.len || g_hist.p[g_msg_off[i]] != '{') still_placed = 0;
    CHECK(still_placed, "index survives trimming whole turns");

    printf("\n%%s (%%d failure(s))\n", failures ? "FAILED" : "PASSED", failures);
    return failures ? 1 : 0;
}
"""
harness = (harness.replace("@@BUFS@@", bufs).replace("@@HIST@@", hist)
                  .replace("%%", "%"))

with tempfile.TemporaryDirectory() as d:
    c = pathlib.Path(d) / "t.c"
    c.write_text(harness)
    exe = pathlib.Path(d) / "t"
    r = subprocess.run(["gcc", "-std=c17", "-O1", "-Wall", "-o", str(exe), str(c)],
                       capture_output=True, text=True)
    if r.returncode:
        print("compile failed:\n" + r.stderr)
        sys.exit(2)
    body = pathlib.Path(d) / "body.json"
    r = subprocess.run([str(exe), str(body)], capture_output=True, text=True)
    print(r.stdout, end="")
    if r.stderr:
        print(r.stderr, end="")
    rc = r.returncode
    # The real point of all this: the provider must be able to parse it.
    try:
        msgs = json.loads(body.read_text())["messages"]
        print(f"ok  : the request body parses as JSON ({len(msgs)} messages)")
        ids = [m["tool_call_id"] for m in msgs if m.get("role") == "tool"]
        print(f"ok  : every tool message still carries its id ({len(ids)} of them)")
        if len(ids) != len(set(ids)):
            print("FAIL: duplicate tool_call_id")
            rc = 1
    except Exception as e:
        print(f"FAIL: the request body is not valid JSON: {e}")
        rc = 1
sys.exit(rc)
