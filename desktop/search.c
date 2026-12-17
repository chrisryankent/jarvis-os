/* Bounded, background filename search used by the Start menu. */
#include "../kernel/kernel.h"
#include "ui.h"
#include <string.h>
#include <stdio.h>

#define DS_QUERY_MAX 40
#define DS_RESULT_MAX 12
#define DS_DIR_MAX 32768
#define DS_PATH_MAX 384
#define DS_SCAN_MAX DS_DIR_MAX
#define DS_HASH_SIZE (DS_DIR_MAX * 2)

typedef struct {
    char name[128];
    char path[DS_PATH_MAX];
    int is_dir;
} ds_result_t;

static char ds_query[DS_QUERY_MAX];
static volatile uint32_t ds_generation;
static volatile uint32_t ds_worker_pid;
static volatile int ds_running;
static volatile int ds_count;
static volatile int ds_visited;
static ds_result_t ds_results[DS_RESULT_MAX];
static char (*ds_dirs)[DS_PATH_MAX];
static uint16_t ds_dir_hash[DS_HASH_SIZE];
static volatile int ds_truncated;

static char ds_lower(char c)
{
    return c >= 'A' && c <= 'Z' ? (char)(c + 32) : c;
}

static int ds_contains(const char *text, const char *query)
{
    if (!query[0]) return 0;
    for (const char *p = text; *p; p++) {
        const char *a = p, *b = query;
        while (*a && *b && ds_lower(*a) == ds_lower(*b)) { a++; b++; }
        if (!*b) return 1;
    }
    return 0;
}

static int ds_name_eq(const char *a, const char *b)
{
    while (*a && *b && ds_lower(*a) == ds_lower(*b)) { a++; b++; }
    return !*a && !*b;
}

static int ds_skip_dir(const char *path)
{
    static const char *const skip[] = {
        "/proc", "/sys", "/dev", "/run", "/tmp",
        "/kryzen/linux", "/kryzen/system", "/kryzen/models", "/kryzen/bin",
    };
    for (size_t i = 0; i < sizeof(skip) / sizeof(skip[0]); i++) {
        size_t n = strlen(skip[i]);
        if (!strncmp(path, skip[i], n) && (path[n] == 0 || path[n] == '/')) return 1;
    }
    return 0;
}

/* Start search is for things a person can safely find and open. The Linux
 * root, OS internals and per-app configuration are deliberately outside the
 * search roots; hidden folders and common system configuration files are
 * also omitted from removable volumes. */
static int ds_skip_name(const char *name, int is_dir)
{
    static const char *const system_dirs[] = {
        "etc", "proc", "sys", "dev", "run", "boot", "root", "var", "lib", "lib64",
        "usr", "bin", "sbin", "Windows", "System32", "Program Files", "Program Files (x86)",
        "System Volume Information", "$RECYCLE.BIN", "lost+found", ".git", ".config", ".ssh",
        "node_modules", "Cache", "Caches",
    };
    if (!name || !name[0] || name[0] == '.') return 1;
    if (is_dir) {
        for (size_t i = 0; i < sizeof(system_dirs) / sizeof(system_dirs[0]); i++)
            if (ds_name_eq(name, system_dirs[i])) return 1;
        return 0;
    }
    const char *dot = strrchr(name, '.');
    if (!dot) return 0;
    static const char *const config_exts[] = {
        ".conf", ".ini", ".reg", ".sys", ".dll", ".so", ".service", ".desktop", ".lock",
    };
    for (size_t i = 0; i < sizeof(config_exts) / sizeof(config_exts[0]); i++) {
        const char *a = dot, *b = config_exts[i];
        while (*a && *b && ds_lower(*a) == *b) { a++; b++; }
        if (!*a && !*b) return 1;
    }
    return 0;
}

static uint32_t ds_path_hash(const char *path)
{
    uint32_t h = 2166136261u;
    for (const unsigned char *p = (const unsigned char *)path; *p; p++) h = (h ^ *p) * 16777619u;
    return h ? h : 1;
}

static int ds_enqueue(const char *path, int *count)
{
    uint32_t h = ds_path_hash(path);
    uint32_t slot = h & (DS_HASH_SIZE - 1);
    for (uint32_t probes = 0; probes < DS_HASH_SIZE; probes++, slot = (slot + 1) & (DS_HASH_SIZE - 1)) {
        uint16_t entry = ds_dir_hash[slot];
        if (!entry) {
            if (*count >= DS_DIR_MAX || strlen(path) >= DS_PATH_MAX) { ds_truncated = 1; return 0; }
            snprintf(ds_dirs[*count], DS_PATH_MAX, "%s", path);
            ds_dir_hash[slot] = (uint16_t)(*count + 1);
            (*count)++;
            return 1;
        }
        if (!strcmp(ds_dirs[entry - 1], path)) return 0;
    }
    ds_truncated = 1;
    return 0;
}

typedef struct {
    uint32_t generation;
    char query[DS_QUERY_MAX];
    char dir[DS_PATH_MAX];
    int count;
} ds_scan_ctx_t;

static void ds_scan_entry(void *opaque, const char *name, size_t len, int is_dir)
{
    ds_scan_ctx_t *ctx = (ds_scan_ctx_t *)opaque;
    if (ds_generation != ctx->generation || !len || len >= 128) return;
    char full[DS_PATH_MAX];
    size_t dlen = strlen(ctx->dir);
    int plen = snprintf(full, sizeof(full), "%s%s%.*s", ctx->dir,
                        dlen && ctx->dir[dlen - 1] == '/' ? "" : "/", (int)len, name);
    if (plen < 0 || plen >= (int)sizeof(full)) { ds_truncated = 1; return; }

    if (ds_skip_name(name, is_dir)) return;

    if (is_dir && !ds_skip_dir(full)) ds_enqueue(full, &ctx->count);

    if (!ds_contains(name, ctx->query) && !ds_contains(full, ctx->query)) return;
    int count = ds_count;
    for (int i = 0; i < count; i++) if (!strcmp(ds_results[i].path, full)) return;
    if (count >= DS_RESULT_MAX) return;
    ds_result_t *r = &ds_results[count];
    memset(r, 0, sizeof(*r));
    snprintf(r->path, sizeof(r->path), "%s", full);
    snprintf(r->name, sizeof(r->name), "%.*s", (int)len, name);
    r->is_dir = is_dir;
    ds_count = count + 1;
}

static void ds_worker(void)
{
    for (;;) {
        uint32_t generation = ds_generation;
        char query[DS_QUERY_MAX];
        memcpy(query, ds_query, sizeof(query));
        query[sizeof(query) - 1] = 0;
        ds_count = 0;
        ds_visited = 0;
        ds_truncated = 0;
        desktop_invalidate();
        if (strlen(query) < 2) break;

        size_t bytes = (size_t)DS_DIR_MAX * DS_PATH_MAX;
        ds_dirs = (char (*)[DS_PATH_MAX])kmalloc_large(bytes);
        if (!ds_dirs) break;
        memset(ds_dir_hash, 0, sizeof(ds_dir_hash));
        int count = 0;
        /* Do not walk the system root. The active user's home is mapped by
         * VFS to these familiar folders, and other mounted disks are searched
         * separately below. */
        ds_enqueue("/kryzen/data", &count);
        ds_enqueue("/kryzen/desktop", &count);
        drive_info_t drives[16];
        int ndrives = storage_list(drives, 16);
        for (int i = 0; i < ndrives && count < DS_DIR_MAX; i++) {
            const char *mount = drives[i].mount;
            if (!mount[0] || !strcmp(mount, "/kryzen") || ds_skip_dir(mount)) continue;
            ds_enqueue(mount, &count);
        }

        int head = 0, restart = 0, visited = 0;
        while (head < count && visited < DS_SCAN_MAX) {
            if (generation != ds_generation) { restart = 1; break; }
            ds_scan_ctx_t ctx;
            ctx.generation = generation;
            ctx.count = count;
            snprintf(ctx.query, sizeof(ctx.query), "%s", query);
            char dir[DS_PATH_MAX];
            snprintf(dir, sizeof(dir), "%s", ds_dirs[head++]);
            snprintf(ctx.dir, sizeof(ctx.dir), "%s", dir);
            if (ds_skip_dir(dir)) continue;
            vfs_dir_entries(dir, ds_scan_entry, &ctx);
            count = ctx.count;
            visited++;
            ds_visited = visited;
            if ((visited & 15) == 0) desktop_invalidate();
            if ((visited & 31) == 0) kthread_sleep(1);
        }
        kfree_large(ds_dirs, bytes);
        ds_dirs = NULL;
        if (generation != ds_generation || restart) continue;
        break;
    }
    ds_running = 0;
    ds_worker_pid = 0;
    desktop_invalidate();
    kthread_exit(0);
}

void desktop_search_query(const char *query)
{
    char next[DS_QUERY_MAX] = "";
    if (query) snprintf(next, sizeof(next), "%s", query);
    if (!strcmp(next, ds_query)) return;
    snprintf(ds_query, sizeof(ds_query), "%s", next);
    ds_generation++;
    ds_count = 0;
    ds_visited = 0;
    ds_running = strlen(next) >= 2;
    if (!ds_running) { desktop_invalidate(); return; }
    if (!ds_worker_pid || !proc_exists(ds_worker_pid)) {
        ds_worker_pid = proc_spawn("desktop-search", ds_worker, PRIO_USER, 0);
        if (!ds_worker_pid) ds_running = 0;
    }
    desktop_invalidate();
}

int desktop_search_file_count(void) { return ds_count; }
int desktop_search_is_running(void) { return ds_running; }
int desktop_search_directories_visited(void) { return ds_visited; }
int desktop_search_was_truncated(void) { return ds_truncated; }

int desktop_search_file_at(int index, char *name, size_t name_size,
                           char *path, size_t path_size, int *is_dir)
{
    if (index < 0 || index >= ds_count) return 0;
    ds_result_t r = ds_results[index];
    if (name && name_size) snprintf(name, name_size, "%s", r.name);
    if (path && path_size) snprintf(path, path_size, "%s", r.path);
    if (is_dir) *is_dir = r.is_dir;
    return 1;
}
