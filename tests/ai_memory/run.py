#!/usr/bin/env python3
"""Host test for kernel/ai_memory.c, the AI's per-account memory.

The real source file is copied next to a small stand-in kernel.h (an
in-memory file system, a settings table and a switchable signed-in user),
so the code under test is exactly what the kernel ships.

Checked: add / list / forget / clear, duplicates, the 64-line cap, newline
injection, persistence across a reload, the off switch, and that one
account never sees another account's memory.
"""
import pathlib, shutil, subprocess, sys, tempfile

ROOT = pathlib.Path(__file__).resolve().parents[2]

SHIM = r'''
#pragma once
#include <stdio.h>
#include <string.h>
#include <stdint.h>
#include <stddef.h>
#include <stdarg.h>
#define terminal_printf(...) ((void)0)
#define terminal_puts(s)     ((void)0)

/* in-memory files */
#define NF 32
static struct { char path[96]; char data[16384]; int len; int used; } F[NF];
static int fidx(const char *p) { for (int i = 0; i < NF; i++) if (F[i].used && !strcmp(F[i].path, p)) return i; return -1; }
static int vfs_mkdir(const char *p) { (void)p; return 0; }
static int vfs_write_file(const char *p, const void *d, size_t n) {
    int i = fidx(p);
    if (i < 0) for (i = 0; i < NF && F[i].used; i++);
    if (i >= NF || n > sizeof(F[i].data)) return -1;
    F[i].used = 1; snprintf(F[i].path, sizeof(F[i].path), "%s", p);
    memcpy(F[i].data, d, n); F[i].len = (int)n; return 0;
}
static int vfs_read_file(const char *p, char *b, size_t max) {
    int i = fidx(p); if (i < 0) return -1;
    int n = F[i].len < (int)max ? F[i].len : (int)max; memcpy(b, F[i].data, (size_t)n); return n;
}
static int vfs_delete(const char *p) { int i = fidx(p); if (i >= 0) F[i].used = 0; return 0; }

/* settings + the signed-in user */
static int g_setting_mem = 1, g_test_uid = 1000;
static int setting_get_int(const char *k, int d) { return !strcmp(k, "ai_memory") ? g_setting_mem : d; }
static int user_uid(void) { return g_test_uid; }
'''

TEST = r'''
#include "kernel.h"
#include "ai_memory.c"
static int fails;
#define CHECK(c, m) do { if (c) printf("ok  : %s\n", m); else { printf("FAIL: %s\n", m); fails++; } } while (0)
int main(void)
{
    char err[96], out[16384];
    CHECK(ai_memory_add("prefers Times New Roman, 12 point", err, sizeof err) == 0, "remembers a fact");
    CHECK(ai_memory_add("university folder is Documents/university", err, sizeof err) == 0, "remembers a second");
    CHECK(ai_memory_count() == 2, "two lines stored");
    CHECK(ai_memory_add("prefers Times New Roman, 12 point", err, sizeof err) != 0, "refuses a duplicate");
    CHECK(ai_memory_add("  ", err, sizeof err) != 0, "refuses an empty fact");

    CHECK(ai_memory_add("first\nsecond injected", err, sizeof err) == 0, "takes a fact containing a newline");
    ai_memory_list(out, sizeof out);
    CHECK(strstr(out, "first second injected") != NULL, "...but stores it as ONE line");
    CHECK(ai_memory_count() == 3, "so a newline cannot forge an extra memory");

    ai_memory_reload();
    CHECK(ai_memory_count() == 3, "survives a reload from disk");

    ai_memory_prompt(out, sizeof out);
    CHECK(strstr(out, "Times New Roman") && strstr(out, "can see and delete"), "is offered to the model, with the owner's rights stated");

    CHECK(ai_memory_forget(1, err, sizeof err) == 0 && ai_memory_count() == 2, "forgets line 1");
    ai_memory_list(out, sizeof out);
    CHECK(strstr(out, " 1. university") != NULL, "the rest are renumbered from 1");
    CHECK(ai_memory_forget(42, err, sizeof err) != 0, "refuses a line that does not exist");

    /* another account must see none of it */
    g_test_uid = 1001; ai_memory_reload();
    CHECK(ai_memory_count() == 0, "a different account sees nothing of the first one's memory");
    CHECK(ai_memory_add("second owner's fact", err, sizeof err) == 0, "and keeps its own");
    g_test_uid = 1000; ai_memory_reload();
    CHECK(ai_memory_count() == 2, "the first account's memory is intact");
    ai_memory_list(out, sizeof out);
    CHECK(strstr(out, "second owner") == NULL, "and does not contain the other account's fact");

    /* nobody signed in */
    g_test_uid = 0; ai_memory_reload();
    CHECK(ai_memory_add("x y z", err, sizeof err) != 0, "nothing is stored when nobody is signed in");
    g_test_uid = 1000; ai_memory_reload();

    /* the off switch */
    g_setting_mem = 0;
    CHECK(ai_memory_add("should not stay", err, sizeof err) != 0, "memory off: refuses to remember");
    ai_memory_prompt(out, sizeof out);
    CHECK(out[0] == 0, "memory off: nothing reaches the model");
    g_setting_mem = 1;

    /* the cap */
    ai_memory_forget(0, err, sizeof err);
    int added = 0;
    for (int i = 0; i < 80; i++) { char t[64]; snprintf(t, sizeof t, "fact number %d", i); if (ai_memory_add(t, err, sizeof err) == 0) added++; }
    CHECK(added == MEM_MAX, "stops at the 64-line cap");
    CHECK(strstr(err, "full") != NULL, "and says memory is full");

    CHECK(ai_memory_forget(0, err, sizeof err) == 0 && ai_memory_count() == 0, "clear removes everything");
    ai_memory_reload();
    CHECK(ai_memory_count() == 0, "and the clear reached the disk");

    printf("\n%s (%d failure(s))\n", fails ? "FAILED" : "PASSED", fails);
    return fails != 0;
}
'''

with tempfile.TemporaryDirectory() as d:
    d = pathlib.Path(d)
    shutil.copy(ROOT / "kernel" / "ai_memory.c", d / "ai_memory.c")
    (d / "kernel.h").write_text(SHIM)
    (d / "t.c").write_text(TEST)
    r = subprocess.run(["gcc", "-std=c17", "-Wall", "-Wno-unused-function", "-o", str(d / "t"), str(d / "t.c")],
                       capture_output=True, text=True, cwd=d)
    if r.returncode:
        print(r.stderr); sys.exit(2)
    r = subprocess.run([str(d / "t")], capture_output=True, text=True)
    print(r.stdout, end="")
    sys.exit(r.returncode)
