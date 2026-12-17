/*
 * =============================================================================
 * JARVIS AI OS — Virtual File System  (kernel/vfs.c)
 * Language: C17
 *
 * Provides a unified file interface over:
 *   - ext4 partitions (user data, /home)
 *   - JARVIS internal ramfs (/kryzen/models, /kryzen/logs, /kryzen/data)
 *   - AHCI/NVMe block layer
 *
 * All file operations are intercepted by the AI filesystem service for:
 *   - Access logging (security audit)
 *   - Semantic indexing (file embedder)
 *   - Anomaly detection (unexpected reads of sensitive files)
 *
 * AI-specific additions over a standard VFS:
 *   - vfs_ai_search()    — query the Python AI filesystem via IPC
 *   - vfs_model_map()    — mmap a model file directly into model pool
 *   - vfs_encrypted_*   — transparent AES-256-XTS for sensitive paths
 * =============================================================================
 */

#include "kernel.h"
#include <stdio.h>
#include <string.h>

/* ---- VFS types ----------------------------------------------------------- */
#define VFS_TYPE_RAMFS  1
#define VFS_TYPE_EXT4   2

/* VFS_FLAG_* (vfs_open) are in kernel.h */

typedef struct vfs_node vfs_node_t;
typedef struct vfs_ops  vfs_ops_t;

struct vfs_ops {
    int    (*read)  (vfs_node_t *node, uint64_t offset, void *buf, size_t len);
    int    (*write) (vfs_node_t *node, uint64_t offset, const void *buf, size_t len);
    int    (*stat)  (vfs_node_t *node, void *stat_buf);
    int    (*readdir)(vfs_node_t *node, int idx, char *name_out, size_t name_max);
    void   (*close) (vfs_node_t *node);
};

struct vfs_node {
    char         name[256];
    uint8_t      type;      /* VFS_TYPE_* */
    uint64_t     size;
    uint64_t     inode;
    vfs_ops_t   *ops;
    void        *priv;      /* fs-specific state */
};

/* ---- Mount table --------------------------------------------------------- */
#define MAX_MOUNTS 16

typedef struct {
    char        mountpoint[128];
    uint8_t     fs_type;
    vfs_ops_t  *ops;
    void       *priv;       /* fs root block, partition offset, etc. */
} mount_t;

static mount_t mount_table[MAX_MOUNTS];
static int     mount_count = 0;

/* ---- File descriptor table ----------------------------------------------- */
#define MAX_FDS 1024

typedef struct {
    vfs_node_t *node;
    uint64_t    offset;
    uint32_t    flags;
    int         used;
} fd_t;

static fd_t fd_table[MAX_FDS];

/* ---- RAMFS --------------------------------------------------------------- */
#define RAMFS_MAX_FILES 131072          /* fits the complete built-in Debian layer and room for user files */

/*
 * RAMFS_MAX_SIZE bounds files staying on the small kernel heap only — see
 * LARGE_ALLOC_THRESHOLD's twin in ipc_sched_pmm.c. It does NOT apply to
 * large/PMM-backed files: model_manifest.c stages a 2 GB brain.gguf, a
 * 1.5 GB Whisper model, a 327 MB Kokoro TTS model, etc., and capping every
 * ramfs file at 64 MB would make it impossible to ever stage any of them —
 * directly defeating the reason this filesystem exists. (Previously this
 * constant was defined and never referenced anywhere at all, so neither
 * bound applied.)
 */
#define RAMFS_MAX_SIZE  (64 * 1024 * 1024)  /* 64 MB ceiling for SMALL files only */

typedef struct {
    char     path[256];
    uint8_t *data;
    size_t   size;
    size_t   capacity;
    int      used;
    int      is_dir;
    int      large;   /* 1 if data[] came from kmalloc_large(), not kmalloc() */
    int      dirty;   /* changed since it was last written to disk */
    int      disk_idx;/* its entry in the on-disk file table, -1 = none yet */
    uint32_t gen;     /* bumped on every change (detects a change mid-save) */
    int      hnext;   /* next slot + 1 in the same hash bucket, 0 = end */
    int      ondisk;  /* contents are on disk (entry disk_idx), not in data[]: see below */
    int      opens;   /* open descriptors (vfs_open .. vfs_close) */
    int      orphan;  /* deleted while open: nameless until the last close, as on Linux */
    uint32_t mtime;   /* last change, Unix seconds (0 = unknown: a disk written before times were kept) */
} ramfs_file_t;

/* Files on the data disk are not all held in memory. At boot only their
 * names and sizes are read (vfs_restore_meta). A small file (up to
 * VFS_CACHE_MAX) is read into memory the first time it is used and stays
 * there; a file over VFS_DIRECT_MAX is never held in memory: it is read and
 * written in place on disk (diskfs_pread / diskfs_pwrite), so a file can be
 * as big as the disk. Files that are not saved to disk (/kryzen/models,
 * /kryzen/bin, or no disk at all) are always in memory. */
#define VFS_CACHE_MAX  (256u * 1024)
#define VFS_DIRECT_MAX (1024u * 1024)

/* On-disk entries whose file was deleted; cleared by the next disk sync. */
static int ramfs_deleted[RAMFS_MAX_FILES];
static int ramfs_deleted_count = 0;

/* A fixed time for files whose change time is unknown, so their time does
 * not move: fontconfig, Python (.pyc) and make all compare file times. */
#define VFS_TIME_UNKNOWN 1767225600u    /* 2026-01-01 00:00 UTC */

/* Now, in Unix seconds: the timer tick, anchored to the real-time clock
 * once a minute (a clock read is ~30 port accesses; this runs on every
 * write). The UTC offset is only used once it is known, so this never
 * reads the registry from inside the file system. */
static uint32_t vfs_now(void)
{
    static int64_t base = 0;
    static uint64_t anchored = 0;
    uint64_t ticks = g_kstate.uptime_ticks;
    if (!base || ticks - anchored >= 6000) {
        anchored = ticks;
        base = sys_unix_time() - sys_utc_offset_cached() - (int64_t)(ticks / 100);
    }
    int64_t t = base + (int64_t)(ticks / 100);
    return t > 0 ? (uint32_t)t : VFS_TIME_UNKNOWN;
}

static void ramfs_touch(ramfs_file_t *f)
{
    f->dirty = 1;
    f->gen++;
    f->mtime = vfs_now();
}

static ramfs_file_t ramfs_files[RAMFS_MAX_FILES];
static int          ramfs_count = 0;
static int          ramfs_free_hint = 0;  /* no reusable slot below this index */

/* Exact-path lookups go through a hash index (slot + 1 per bucket head). */
#define RAMFS_BUCKETS 262144            /* keep path lookups fast at the larger file count */
static int ramfs_bucket[RAMFS_BUCKETS];

static uint32_t ramfs_hash(const char *p)
{
    uint32_t h = 2166136261u;
    for (; *p; p++) h = (h ^ (uint8_t)*p) * 16777619u;
    return h & (RAMFS_BUCKETS - 1);
}

/* Folders by path (a 64-bit hash), each with the number of entries beneath
 * it. A folder can exist only as the start of deeper paths, so without this
 * "does /usr/lib/x/tls exist?" meant comparing against every file (100,000+
 * with the Linux layer) - and the dynamic linker asks that dozens of times
 * for every program it starts. If the table ever fills, lookups go back to
 * scanning. */
#define RAMFS_DIRIDX 262144
static uint64_t g_dir_key[RAMFS_DIRIDX];
static uint32_t g_dir_cnt[RAMFS_DIRIDX];
static int      g_dir_used, g_dir_full;

#define DIR_FNV_OFF 1469598103934665603ULL
#define DIR_FNV_MUL 1099511628211ULL

static uint32_t *dir_slot(uint64_t k, int create)
{
    if (!k) k = 1;
    uint32_t i = (uint32_t)(k ^ (k >> 29)) & (RAMFS_DIRIDX - 1);
    for (uint32_t n = 0; n < RAMFS_DIRIDX; n++, i = (i + 1) & (RAMFS_DIRIDX - 1)) {
        if (g_dir_key[i] == k) return &g_dir_cnt[i];
        if (!g_dir_key[i]) {
            if (!create) return NULL;
            if (g_dir_used >= RAMFS_DIRIDX / 8 * 7) { g_dir_full = 1; return NULL; }
            g_dir_key[i] = k;
            g_dir_cnt[i] = 0;
            g_dir_used++;
            return &g_dir_cnt[i];
        }
    }
    return NULL;
}

/* Counts `path` in (delta 1) or out (-1) of every folder above it. */
static void dir_index(const char *path, int delta)
{
    if (g_dir_full) return;
    uint64_t h = DIR_FNV_OFF;
    for (const char *p = path; *p; p++) {
        if (*p == '/' && p > path) {                /* h is the hash of path[0 .. p) */
            uint32_t *c = dir_slot(h, delta > 0);
            if (c) { if (delta > 0) (*c)++; else if (*c) (*c)--; }
            else if (delta > 0) return;             /* full */
        }
        h = (h ^ (uint8_t)*p) * DIR_FNV_MUL;
    }
}

/* 1: something lies beneath `path`; 0: nothing; -1: unknown (scan). */
static int dir_has_children(const char *path)
{
    if (g_dir_full) return -1;
    uint64_t h = DIR_FNV_OFF;
    for (const char *p = path; *p; p++) h = (h ^ (uint8_t)*p) * DIR_FNV_MUL;
    uint32_t *c = dir_slot(h, 0);
    return c && *c ? 1 : 0;
}

static void ramfs_rehash(ramfs_file_t *f)
{
    uint32_t b = ramfs_hash(f->path);
    f->hnext = ramfs_bucket[b];
    ramfs_bucket[b] = (int)(f - ramfs_files) + 1;
    dir_index(f->path, 1);
}

static void ramfs_unhash(ramfs_file_t *f)
{
    int me = (int)(f - ramfs_files) + 1;
    int *link = &ramfs_bucket[ramfs_hash(f->path)];
    while (*link) {
        if (*link == me) { *link = f->hnext; f->hnext = 0; dir_index(f->path, -1); return; }
        link = &ramfs_files[*link - 1].hnext;
    }
}

static ramfs_file_t *ramfs_find(const char *path)
{
    for (int i = ramfs_bucket[ramfs_hash(path)]; i; i = ramfs_files[i - 1].hnext)
        if (ramfs_files[i - 1].used && strcmp(ramfs_files[i - 1].path, path) == 0)
            return &ramfs_files[i - 1];
    return NULL;
}

/* File contents of a page or more come from whole pages (PMM), not from
 * the 16 MB kernel heap, so thousands of library files (the Linux layer)
 * do not exhaust it. Smaller files stay on the heap. */
/* Interrupts off around changes the disk sync also makes. */
static inline uint64_t vfs_irq_save(void)
{
    uint64_t flags;
    __asm__ volatile ("pushfq; pop %0; cli" : "=r"(flags) : : "memory");
    return flags;
}

static inline void vfs_irq_restore(uint64_t flags)
{
    if (flags & 0x200) __asm__ volatile ("sti");
}

#define RAMFS_PAGE_ALLOC 4096
/* File data may use at most this much of the small kernel heap; past it,
 * even small files take whole pages. Without a limit, the 100,000 small
 * files of the built-in Debian software filled the heap, and dpkg itself
 * then failed with "out of memory". */
#define RAMFS_HEAP_BUDGET (8u << 20)
/* Saved files whose contents are cached in memory are let go once file
 * data in memory passes this (see ramfs_trim). */
#define RAMFS_MEM_BUDGET  (160ull << 20)
static uint64_t g_ramfs_heap;           /* bytes of file data on the kernel heap */
static uint64_t g_ramfs_mem;            /* bytes of file data in memory, heap and pages */

static uint8_t *ramfs_alloc(size_t cap, int *large)
{
    *large = 0;
    if (!cap) return NULL;
    *large = cap >= RAMFS_PAGE_ALLOC || g_ramfs_heap + cap > RAMFS_HEAP_BUDGET;
    uint8_t *p = NULL;
    if (!*large) {
        p = (uint8_t *)kmalloc(cap);
        if (!p) *large = 1;
    }
    if (*large) p = (uint8_t *)kmalloc_large(cap);
    if (p) {
        if (!*large) g_ramfs_heap += cap;
        g_ramfs_mem += cap;
    }
    return p;
}

static void ramfs_free_mem(uint8_t *p, size_t cap, int large)
{
    if (!p) return;
    if (large) kfree_large(p, cap);
    else { kfree(p); g_ramfs_heap -= cap; }
    g_ramfs_mem -= cap;
}

static int g_vfs_restoring;
static void ramfs_parent_changed(const char *path);

static ramfs_file_t *ramfs_create_node(const char *path, size_t initial_cap, int is_dir)
{
    ramfs_file_t *existing = ramfs_find(path);
    if (existing) return existing;
    if (strlen(path) >= sizeof(ramfs_files[0].path)) return NULL;

    /* Reuse a slot freed by vfs_delete() before growing the table. No free
     * slot exists below ramfs_free_hint, so 100,000+ files do not mean a
     * full scan for every new one. */
    ramfs_file_t *f = NULL;
    for (int i = ramfs_free_hint; i < ramfs_count; i++) {
        if (!ramfs_files[i].used && !ramfs_files[i].orphan) { f = &ramfs_files[i]; ramfs_free_hint = i + 1; break; }
    }
    if (!f) ramfs_free_hint = ramfs_count + 1;
    if (!f) {
        if (ramfs_count >= RAMFS_MAX_FILES) return NULL;
        f = &ramfs_files[ramfs_count++];
    }
    memset(f, 0, sizeof(*f));
    f->disk_idx = -1;
    f->dirty = 1;
    strncpy(f->path, path, sizeof(f->path) - 1);
    f->capacity = is_dir ? 0 : initial_cap;     /* folders and new files: no buffer yet */
    f->data     = ramfs_alloc(f->capacity, &f->large);
    if (f->capacity && !f->data) {
        memset(f, 0, sizeof(*f));
        if ((int)(f - ramfs_files) < ramfs_free_hint) ramfs_free_hint = (int)(f - ramfs_files);
        return NULL;
    }
    f->size     = 0;
    f->used     = 1;
    f->is_dir   = is_dir;
    f->mtime    = vfs_now();
    ramfs_rehash(f);
    ramfs_parent_changed(f->path);
    return f;
}

/* A folder's time changes when something is added to it, removed or renamed,
 * as on Linux (fontconfig rescans a font folder only when its time moves). */
static int g_vfs_restoring = 0;
static void ramfs_parent_changed(const char *path)
{
    if (g_vfs_restoring) return;
    char parent[sizeof(ramfs_files[0].path)];
    strncpy(parent, path, sizeof(parent) - 1);
    parent[sizeof(parent) - 1] = 0;
    char *slash = strrchr(parent, '/');
    if (!slash || slash == parent) return;
    *slash = 0;
    ramfs_file_t *d = ramfs_find(parent);
    if (d && d->is_dir) ramfs_touch(d);
}

static ramfs_file_t *ramfs_create(const char *path, size_t initial_cap)
{
    return ramfs_create_node(path, initial_cap, 0);
}

static int ramfs_mem_reserve(ramfs_file_t *f, size_t end);
static void ramfs_release(ramfs_file_t *f);

/* The end of a pinned read (opens++ for its duration). */
static void ramfs_unpin(ramfs_file_t *f)
{
    if (f->opens > 0) f->opens--;
    if (f->orphan && !f->opens) ramfs_release(f);
}

/* Reads the contents of an on-disk file into memory (it is then an ordinary
 * in-memory file, still matching its disk copy). */
static int ramfs_load(ramfs_file_t *f)
{
    if (!f->ondisk) return 0;
    size_t size = f->size;
    int large = 0;
    uint8_t *d = size ? ramfs_alloc(size, &large) : NULL;
    if (size && !d) return -1;
    if (size && diskfs_pread(f->disk_idx, 0, d, size) != (int)size) {
        ramfs_free_mem(d, size, large);
        return -1;
    }
    f->data = d;
    f->capacity = size;
    f->large = large;
    f->ondisk = 0;
    return 0;
}

/* A file saved to disk (clean, with an on-disk entry) and not open lets go
 * of its contents: the next read takes them from the disk. This is what
 * keeps 4 GB of installed software from having to fit in memory. */
static int ramfs_evictable(const ramfs_file_t *f)
{
    return f->used && !f->is_dir && !f->dirty && !f->ondisk && !f->orphan && !f->opens &&
           f->disk_idx >= 0 && f->data && f->size > 0;
}

static void ramfs_evict(ramfs_file_t *f)
{
    ramfs_free_mem(f->data, f->capacity, f->large);
    f->data = NULL;
    f->capacity = 0;
    f->large = 0;
    f->ondisk = 1;
}

/* Over budget: saved files cached for reading go, oldest slots first in a
 * round-robin sweep, until file data is back under three quarters of it. */
static void ramfs_trim(void)
{
    static int hand;
    if (g_ramfs_mem <= RAMFS_MEM_BUDGET) return;
    uint64_t irq = vfs_irq_save();
    for (int seen = 0; seen < ramfs_count && g_ramfs_mem > RAMFS_MEM_BUDGET * 3 / 4; seen++) {
        if (hand >= ramfs_count) hand = 0;
        ramfs_file_t *f = &ramfs_files[hand++];
        if (ramfs_evictable(f)) ramfs_evict(f);
    }
    vfs_irq_restore(irq);
}

/* Saved files' contents held in memory that could be let go (the rest of
 * g_ramfs_mem is files that live only in memory, are open, or not saved
 * yet). A walk of the table: fine for /proc/meminfo, not for a hot path. */
uint64_t vfs_cache_bytes(void)
{
    uint64_t n = 0;
    uint64_t irq = vfs_irq_save();
    for (int i = 0; i < ramfs_count; i++)
        if (ramfs_evictable(&ramfs_files[i])) n += ramfs_files[i].capacity;
    vfs_irq_restore(irq);
    return n;
}

/* Memory is short: saved files cached for reading go, whatever the budget,
 * until want_bytes are freed or none is left. Same sweep as ramfs_trim, so
 * it is just as safe wherever that runs. */
uint64_t vfs_reclaim(uint64_t want_bytes)
{
    static int hand;
    uint64_t before = g_ramfs_mem;
    uint64_t irq = vfs_irq_save();
    for (int seen = 0; seen < ramfs_count && before - g_ramfs_mem < want_bytes; seen++) {
        if (hand >= ramfs_count) hand = 0;
        ramfs_file_t *f = &ramfs_files[hand++];
        if (ramfs_evictable(f)) ramfs_evict(f);
    }
    vfs_irq_restore(irq);
    return before > g_ramfs_mem ? before - g_ramfs_mem : 0;
}

/* Moves an in-memory file that grew past VFS_DIRECT_MAX onto the disk. */
static int ramfs_to_disk(ramfs_file_t *f)
{
    int idx = diskfs_direct_create(f->disk_idx, f->path, f->data, f->size);
    if (idx < 0) return idx;
    ramfs_free_mem(f->data, f->capacity, f->large);
    f->data = NULL;
    f->capacity = 0;
    f->large = 0;
    f->disk_idx = idx;
    f->ondisk = 1;
    f->dirty = 0;                       /* its entry was just written */
    f->gen++;
    return 0;
}

/* The copies in and out of an in-memory file's buffer run with interrupts off.
 * Several programs write one file at once (every Firefox process writes to
 * the same log), and a writer that grows the buffer frees the old one: a
 * copy another program was preempted in the middle of then wrote into freed
 * pages, which by then belonged to something else in the kernel. A buffer can
 * also be evicted (ramfs_trim) between loading it and reading it. The user
 * buffer may fault in a page meanwhile; the fault handler runs with
 * interrupts off anyway. */
static int ramfs_pread(ramfs_file_t *f, uint64_t offset, void *buf, size_t len)
{
    if (!f || f->is_dir || offset >= f->size) return 0;
    for (int tries = 0; tries < 4; tries++) {
        if (f->ondisk && f->size <= VFS_CACHE_MAX) { ramfs_trim(); ramfs_load(f); }   /* small: cache it */
        if (f->ondisk) return diskfs_pread(f->disk_idx, offset, buf, len);
        uint64_t irq = vfs_irq_save();
        if (f->ondisk || !f->data) { vfs_irq_restore(irq); continue; }      /* evicted meanwhile */
        if (offset >= f->size) { vfs_irq_restore(irq); return 0; }
        size_t avail = f->size - (size_t)offset;
        size_t to_read = avail < len ? avail : len;
        memcpy(buf, f->data + offset, to_read);
        vfs_irq_restore(irq);
        return (int)to_read;
    }
    return -1;
}

static int ramfs_pwrite(ramfs_file_t *f, uint64_t offset, const void *buf, size_t len)
{
    if (!f || f->is_dir) return -1;
    uint64_t end = offset + len;
    for (int tries = 0; tries < 4; tries++) {
        if (!f->ondisk && end > VFS_DIRECT_MAX && diskfs_direct_ok(f->path)) {
            int rc = ramfs_to_disk(f);
            if (rc == -2) return -1;        /* disk full */
        }
        if (f->ondisk && end <= VFS_DIRECT_MAX && f->size <= VFS_DIRECT_MAX && ramfs_load(f) != 0) return -1;
        if (f->ondisk) {
            if (diskfs_pwrite(f->disk_idx, offset, buf, len) != 0) return -1;
            f->size = diskfs_file_size(f->disk_idx);
            ramfs_touch(f);                 /* the next sync stores its entry */
            return (int)len;
        }
        uint64_t irq = vfs_irq_save();      /* reserve, copy and the new size as one step */
        if (f->ondisk) { vfs_irq_restore(irq); continue; }                  /* evicted or moved meanwhile */
        if (ramfs_mem_reserve(f, (size_t)end) != 0) { vfs_irq_restore(irq); return -1; }
        memcpy(f->data + offset, buf, len);
        ramfs_touch(f);
        if (end > f->size) f->size = (size_t)end;
        vfs_irq_restore(irq);
        return (int)len;
    }
    return -1;
}

static int ramfs_read(vfs_node_t *node, uint64_t offset, void *buf, size_t len)
{
    return ramfs_pread((ramfs_file_t *)node->priv, offset, buf, len);
}

static int ramfs_write(vfs_node_t *node, uint64_t offset, const void *buf, size_t len)
{
    ramfs_file_t *f = (ramfs_file_t *)node->priv;
    int n = ramfs_pwrite(f, offset, buf, len);
    if (n > 0) node->size = f->size;
    return n;
}

/* Room in memory for `end` bytes. */
static int ramfs_mem_reserve(ramfs_file_t *f, size_t end)
{
    if (end <= f->capacity) return 0;
    /* A file written in one go gets exactly its size; a growing file doubles.
     * From a page up, the buffer comes from whole pages (PMM) rather than
     * the small kernel heap, which holds only files under RAMFS_MAX_SIZE. */
    size_t new_cap = f->size == 0 ? end : (end > f->capacity * 2 ? end : f->capacity * 2);
    if (new_cap < 64) new_cap = 64;
    int new_cap_is_large = 0;
    uint8_t *new_buf = ramfs_alloc(new_cap, &new_cap_is_large);
    if (!new_buf) return -1;
    if (f->size) memcpy(new_buf, f->data, f->size);
    ramfs_free_mem(f->data, f->capacity, f->large);     /* the two allocators are not interchangeable */
    f->data     = new_buf;
    f->capacity = new_cap;
    f->large    = new_cap_is_large;
    return 0;
}

static vfs_ops_t ramfs_ops = {
    .read    = ramfs_read,
    .write   = ramfs_write,
    .stat    = NULL,
    .readdir = NULL,
    .close   = NULL,
};

/* ---- VFS init ------------------------------------------------------------ */
void vfs_init(void)
{
    terminal_puts("[VFS] Initialising virtual file system\n");

    /* Mount ramfs at /kryzen */
    mount_table[mount_count++] = (mount_t){
        .mountpoint = "/kryzen",
        .fs_type    = VFS_TYPE_RAMFS,
        .ops        = &ramfs_ops,
        .priv       = NULL,
    };

    /* Create standard JARVIS directories in ramfs */
    const char *dirs[] = {
        "/kryzen/models/brain",
        "/kryzen/models/stt",
        "/kryzen/models/tts",
        "/kryzen/models/wake",
        "/kryzen/models/security",
        "/kryzen/models/filesystem",
        "/kryzen/logs",
        "/kryzen/data",
        "/kryzen/bin",
        "/kryzen/screenshots",
        "/kryzen/fonts",
        "/kryzen/desktop",
        "/kryzen/apps",
        "/kryzen/trash",
        "/kryzen/data/Downloads",
        "/kryzen/system",
        NULL
    };
    for (int i = 0; dirs[i]; i++) {
        ramfs_create_node(dirs[i], 0, 1);
        terminal_printf("[VFS] Created: %s\n", dirs[i]);
    }

    vfs_seed_packaged_models();

    /* TODO: mount ext4 at /home and / from AHCI partition */
    /* ext4_mount("/dev/nvme0n1p2", "/"); */

    terminal_puts("[VFS] VFS ready\n");
}

static int vfs_on_mount(const char *path);   /* defined with vfs_list() */

/* ---- Per-user view ----------------------------------------------------------
 * While a user is signed in, /kryzen/data, /kryzen/desktop and /kryzen/trash
 * are that user's own folders: the paths are redirected to
 * /kryzen/users/<name>/{data,desktop,trash}. Everything written for the
 * single-owner system keeps working, and every user gets private files.
 *
 * Another user's home (/kryzen/users/<other>/...) is refused unless the
 * signed-in user is an administrator. With nobody signed in (boot, lock
 * screen, installer) paths are taken as they are.
 */
#define VFS_PATH_MAX 256
static char g_vfs_home[64];             /* "/kryzen/users/<name>"; "" = no session */
static int  g_vfs_admin = 1;
static const char *const g_vfs_user_roots[] = { "/kryzen/data", "/kryzen/desktop", "/kryzen/trash" };

void vfs_set_session(const char *home, int admin)
{
    if (home && home[0]) snprintf(g_vfs_home, sizeof(g_vfs_home), "%s", home);
    else g_vfs_home[0] = 0;
    g_vfs_admin = admin || !g_vfs_home[0];
}

/* Physical path for `in`. Returns 0, or -1 if this user may not go there.
 * *mapped is set when a redirect was applied. */
static int vfs_user_path(const char *in, char *out, size_t n, int *mapped)
{
    if (mapped) *mapped = 0;
    if (!in) return -1;
    if (g_vfs_home[0]) {
        for (int i = 0; i < 3; i++) {
            size_t rl = strlen(g_vfs_user_roots[i]);
            if (!strncmp(in, g_vfs_user_roots[i], rl) && (in[rl] == 0 || in[rl] == '/')) {
                if (snprintf(out, n, "%s%s%s", g_vfs_home, g_vfs_user_roots[i] + 7, in + rl) >= (int)n) return -1;
                if (mapped) *mapped = 1;
                return 0;
            }
        }
        if (!g_vfs_admin && !strncmp(in, "/kryzen/users/", 14)) {
            size_t hl = strlen(g_vfs_home);
            if (strncmp(in, g_vfs_home, hl) || (in[hl] != 0 && in[hl] != '/')) return -1;
        }
    }
    if (strlen(in) >= n) return -1;
    memcpy(out, in, strlen(in) + 1);
    return 0;
}

/* A listing made through a redirect names the user's folders the way the
 * caller asked for them (/kryzen/data/...). */
static void vfs_unmap_listing(char *buf)
{
    size_t hl = strlen(g_vfs_home);
    if (!hl) return;
    char *w = buf;
    for (char *r = buf; *r;) {
        if (!strncmp(r, g_vfs_home, hl) && r[hl] == '/' && (r == buf || r[-1] == ' ')) {
            memcpy(w, "/kryzen", 7);
            w += 7;
            r += hl;
            continue;
        }
        *w++ = *r++;
    }
    *w = 0;
}


/* ---- Public VFS API ------------------------------------------------------ */

/* Open a file, returns fd or negative on error */
int vfs_open(const char *path, uint32_t flags)
{
    char path_phys[VFS_PATH_MAX];
    if (vfs_user_path(path, path_phys, sizeof(path_phys), NULL) != 0) return -1;
    path = path_phys;
    if (vfs_on_mount(path)) return -1;      /* use vfs_read_file for USB drives */
    /* Find free fd slot */
    int fd = -1;
    for (int i = 3; i < MAX_FDS; i++) { /* 0,1,2 reserved for stdin/out/err */
        if (!fd_table[i].used) { fd = i; break; }
    }
    if (fd < 0) return -1;

    /* Security audit — notify security daemon */
    if (flags & VFS_FLAG_WRITE) {
        ipc_message_t msg = {};
        msg.type = IPC_SECURITY_ALERT;
        snprintf((char *)msg.payload, sizeof(msg.payload),
            "File write: %s", path);
        /* Only send for sensitive paths */
        if (strncmp(path, "/kryzen/models", 14) == 0 ||
            strncmp(path, "/etc", 4) == 0) {
            ipc_send(&msg);
        }
    }

    /* Lookup file in ramfs */
    ramfs_file_t *rf = ramfs_find(path);
    if (!rf && (flags & VFS_FLAG_CREATE)) {
        rf = ramfs_create(path, 0);
    }
    if (!rf) return -1;

    vfs_node_t *node = (vfs_node_t *)kmalloc(sizeof(vfs_node_t));
    strncpy(node->name, path, sizeof(node->name) - 1);
    node->type   = VFS_TYPE_RAMFS;
    node->size   = rf->size;
    node->ops    = &ramfs_ops;
    node->priv   = rf;

    rf->opens++;
    fd_table[fd].node   = node;
    fd_table[fd].offset = (flags & VFS_FLAG_APPEND) ? rf->size : 0;
    fd_table[fd].flags  = flags;
    fd_table[fd].used   = 1;

    if (flags & VFS_FLAG_TRUNC) {
        /* an on-disk file becomes an empty in-memory one; the next save
         * replaces its entry and releases the old blocks */
        rf->ondisk = 0;
        ramfs_touch(rf);
        rf->size   = 0;
        node->size = 0;
    }

    return fd;
}

int64_t vfs_lseek(int fd, int64_t off, int whence)
{
    if (fd < 0 || fd >= MAX_FDS || !fd_table[fd].used) return -1;
    fd_t *f = &fd_table[fd];
    int64_t base = whence == 1 ? (int64_t)f->offset : whence == 2 ? (int64_t)f->node->size : 0;
    if (base + off < 0) return -1;
    f->offset = (uint64_t)(base + off);
    return (int64_t)f->offset;
}

int vfs_read(int fd, void *buf, size_t len)
{
    if (fd < 0 || fd >= MAX_FDS || !fd_table[fd].used) return -1;
    fd_t *f  = &fd_table[fd];
    int   n  = f->node->ops->read(f->node, f->offset, buf, len);
    if (n > 0) f->offset += (size_t)n;
    return n;
}

/* At an offset, leaving the descriptor's own position alone (Linux pread /
 * pwrite: two processes sharing a descriptor must not move each other's). */
int vfs_pread(int fd, void *buf, size_t len, uint64_t off)
{
    if (fd < 0 || fd >= MAX_FDS || !fd_table[fd].used) return -1;
    return fd_table[fd].node->ops->read(fd_table[fd].node, off, buf, len);
}

int vfs_pwrite(int fd, const void *buf, size_t len, uint64_t off)
{
    if (fd < 0 || fd >= MAX_FDS || !fd_table[fd].used) return -1;
    return fd_table[fd].node->ops->write(fd_table[fd].node, off, buf, len);
}

/* A new size for a file: cut, or grown with zeros (any size: big files stay on disk). */
int vfs_truncate(const char *path, uint64_t size)
{
    char path_phys[VFS_PATH_MAX];
    if (vfs_user_path(path, path_phys, sizeof(path_phys), NULL) != 0) return -1;
    ramfs_file_t *f = ramfs_find(path_phys);
    if (!f || f->is_dir) return -1;
    if (!f->ondisk && size > VFS_DIRECT_MAX && diskfs_direct_ok(f->path) && ramfs_to_disk(f) != 0) return -1;
    if (f->ondisk) {
        if (diskfs_truncate(f->disk_idx, size) != 0) return -1;
        f->size = (size_t)diskfs_file_size(f->disk_idx);
        ramfs_touch(f);
        return 0;
    }
    uint64_t irq = vfs_irq_save();          /* as in ramfs_pwrite: no other writer in between */
    if (f->ondisk) { vfs_irq_restore(irq); return vfs_truncate(path, size); }   /* evicted meanwhile */
    if (size > f->size) {
        if (ramfs_mem_reserve(f, (size_t)size) != 0) { vfs_irq_restore(irq); return -1; }
        memset(f->data + f->size, 0, (size_t)size - f->size);
    }
    f->size = (size_t)size;
    ramfs_touch(f);
    vfs_irq_restore(irq);
    return 0;
}

int vfs_write(int fd, const void *buf, size_t len)
{
    if (fd < 0 || fd >= MAX_FDS || !fd_table[fd].used) return -1;
    fd_t *f = &fd_table[fd];
    int   n = f->node->ops->write(f->node, f->offset, buf, len);
    if (n > 0) f->offset += (size_t)n;
    return n;
}

void vfs_close(int fd)
{
    if (fd < 0 || fd >= MAX_FDS || !fd_table[fd].used) return;
    if (fd_table[fd].node->ops->close)
        fd_table[fd].node->ops->close(fd_table[fd].node);
    if (fd_table[fd].node->type == VFS_TYPE_RAMFS) {
        ramfs_file_t *rf = (ramfs_file_t *)fd_table[fd].node->priv;
        if (rf && rf->used) {
            if ((fd_table[fd].flags & VFS_FLAG_WRITE) && rf->ondisk && !rf->orphan)
                diskfs_trim(rf->disk_idx);  /* give back the room it was growing into */
            if (rf->opens > 0) rf->opens--;
            if (rf->orphan && !rf->opens) ramfs_release(rf);    /* deleted earlier: now it goes */
        }
    }
    kfree(fd_table[fd].node);
    fd_table[fd].used = 0;
}

int vfs_stat(const char *path)
{
    char path_phys[VFS_PATH_MAX];
    if (vfs_user_path(path, path_phys, sizeof(path_phys), NULL) != 0) return -1;
    path = path_phys;
    return ramfs_find(path) ? 0 : -1;
}

int vfs_create_file(const char *path)
{
    char path_phys[VFS_PATH_MAX];
    if (vfs_user_path(path, path_phys, sizeof(path_phys), NULL) != 0) return -1;
    path = path_phys;
    if (vfs_on_mount(path)) return fatfs_write_file(path, "", 0);
    return ramfs_create_node(path, 4096, 0) ? 0 : -1;
}

int vfs_mkdir(const char *path)
{
    char path_phys[VFS_PATH_MAX];
    if (vfs_user_path(path, path_phys, sizeof(path_phys), NULL) != 0) return -1;
    path = path_phys;
    if (vfs_on_mount(path)) return fatfs_mkdir(path);
    return ramfs_create_node(path, 0, 1) ? 0 : -1;
}

int vfs_read_file(const char *path, char *buf, size_t max)
{
    char path_phys[VFS_PATH_MAX];
    if (vfs_user_path(path, path_phys, sizeof(path_phys), NULL) != 0) return -1;
    path = path_phys;
    if (vfs_on_mount(path)) {
        if (max == 0) return -1;
        int n = fatfs_read(path, 0, buf, max - 1);
        if (n < 0) return -1;
        buf[n] = '\0';
        return n;
    }
    ramfs_file_t *rf = ramfs_find(path);
    if (!rf || rf->is_dir || max == 0)
        return -1;
    size_t len = rf->size;
    if (len >= max)
        len = max - 1;
    rf->opens++;                        /* pinned: not let go of mid-copy */
    int got = len ? ramfs_pread(rf, 0, buf, len) : 0;
    ramfs_unpin(rf);
    if (got < 0) return -1;
    buf[got] = '\0';
    return got;
}

/* Folders backed by another file system (USB drives, kernel/fatfs.c). They
 * are listed as folders here but never stored in the ramfs, so nothing about
 * them is saved to the JARVIS disk. */
static char vfs_mounts[4][16];

/* The account and settings folder: only the kernel may touch it. */
int vfs_is_private(const char *path)
{
    return path && !strncmp(path, "/kryzen/system", 14) && (path[14] == 0 || path[14] == '/');
}

void vfs_mount_point(const char *path)
{
    for (int i = 0; i < 4; i++)
        if (!vfs_mounts[i][0]) { strncpy(vfs_mounts[i], path, sizeof(vfs_mounts[i]) - 1); return; }
}

void vfs_unmount_point(const char *path)
{
    for (int i = 0; i < 4; i++)
        if (!strcmp(vfs_mounts[i], path)) vfs_mounts[i][0] = 0;
}

/* 1 if path is on a read-only mounted volume (writes must be refused). */
static int vfs_on_mount(const char *path)
{
    return path && fatfs_owns(path);
}

/* Calls fn once for every entry directly inside `dir`: files, folders, and
 * folders that exist only because something lives beneath them. Returns
 * the number of entries, or -1 if `dir` is on a USB drive (use vfs_list). */
int vfs_dir_entries(const char *dir, void (*fn)(void *ctx, const char *name, size_t len, int is_dir), void *ctx)
{
    char dir_phys[VFS_PATH_MAX];
    if (vfs_user_path(dir, dir_phys, sizeof(dir_phys), NULL) != 0) return -1;
    dir = dir_phys;
    if (vfs_on_mount(dir)) return -1;
    static int32_t seen[8192];                  /* implied folders already reported: slot + 1 */
    static uint16_t seen_len[8192];
    memset(seen, 0, sizeof(seen));
    size_t dl = strlen(dir);
    while (dl > 1 && dir[dl - 1] == '/') dl--;
    if (dl == 1) dl = 0;                        /* the root */
    int n = 0;
    for (int i = 0; i < ramfs_count; i++) {
        ramfs_file_t *f = &ramfs_files[i];
        if (!f->used || strncmp(f->path, dir, dl) != 0 || f->path[dl] != '/' || !f->path[dl + 1]) continue;
        const char *name = f->path + dl + 1;
        const char *slash = strchr(name, '/');
        size_t nl = slash ? (size_t)(slash - name) : strlen(name);
        int is_dir = slash ? 1 : f->is_dir;
        /* report each folder name once (it may appear explicitly and implied) */
        if (is_dir) {
            uint32_t h = 2166136261u;
            for (size_t k = 0; k < nl; k++) h = (h ^ (uint8_t)name[k]) * 16777619u;
            int dup = 0;
            for (uint32_t k = h & 8191, tries = 0; tries < 8192; k = (k + 1) & 8191, tries++) {
                if (!seen[k]) { seen[k] = i + 1; seen_len[k] = (uint16_t)nl; break; }
                const char *other = ramfs_files[seen[k] - 1].path + dl + 1;
                if (seen_len[k] == nl && !strncmp(other, name, nl)) { dup = 1; break; }
            }
            if (dup) continue;
        }
        fn(ctx, name, nl, is_dir);
        n++;
    }
    return n;
}

static int vfs_list_phys(const char *prefix, char *buf, size_t max)
{
    size_t out = 0;
    size_t plen = strlen(prefix);

    if (max == 0)
        return -1;
    if (vfs_on_mount(prefix))
        return fatfs_list(prefix, buf, max);
    buf[0] = '\0';

    for (int m = 0; m < 4; m++) {
        if (!vfs_mounts[m][0] || strncmp(vfs_mounts[m], prefix, plen) != 0) continue;
        const char *parts[] = { "[dir] ", vfs_mounts[m], "\n" };
        for (int p = 0; p < 3; p++)
            for (const char *t = parts[p]; *t && out + 1 < max; t++) buf[out++] = *t;
    }

    for (int i = 0; i < ramfs_count; i++) {
        ramfs_file_t *rf = &ramfs_files[i];
        if (!rf->used)
            continue;
        if (plen && strncmp(rf->path, prefix, plen) != 0)
            continue;

        const char *kind = rf->is_dir ? "[dir] " : "[file] ";
        const char *parts[] = { kind, rf->path, "\n" };
        for (int p = 0; p < 3; p++) {
            const char *s = parts[p];
            while (*s && out + 1 < max)
                buf[out++] = *s++;
        }
    }

    if (out == 0) {
        const char *empty = "(empty)\n";
        while (*empty && out + 1 < max)
            buf[out++] = *empty++;
    }
    buf[out] = '\0';
    return (int)out;
}

int vfs_list(const char *prefix, char *buf, size_t max)
{
    char phys[VFS_PATH_MAX];
    int mapped = 0;
    if (vfs_user_path(prefix, phys, sizeof(phys), &mapped) != 0) return -1;
    int rc = vfs_list_phys(phys, buf, max);
    if (rc >= 0 && mapped && max) vfs_unmap_listing(buf);
    return rc;
}

/* Append to a file by path (used by security logger) */
void vfs_append(const char *path, const char *data, size_t len)
{
    char path_phys[VFS_PATH_MAX];
    if (vfs_user_path(path, path_phys, sizeof(path_phys), NULL) != 0) return;
    path = path_phys;
    if (vfs_on_mount(path)) { fatfs_append(path, data, len); return; }
    int fd = vfs_open(path, VFS_FLAG_WRITE | VFS_FLAG_APPEND | VFS_FLAG_CREATE);
    if (fd < 0) return;
    vfs_write(fd, data, len);
    vfs_close(fd);
}

/* ==========================================================================
 * File management: used by the Files app, Notepad and the terminal.
 *
 * The ramfs is a flat table of full paths, so a directory "contains" every
 * entry whose path starts with "<dir>/". A directory may also exist only
 * implicitly, as the prefix of deeper entries (e.g. /kryzen/models).
 * ========================================================================== */

/* 1 if `path` is `dir` itself or lies anywhere beneath it. */
static int path_is_under(const char *path, const char *dir, size_t dlen)
{
    return strncmp(path, dir, dlen) == 0 && (path[dlen] == '/' || path[dlen] == '\0');
}

/* Deleting a file that a program still has open (ldconfig replacing
 * ld.so.cache, apt replacing a library in use) must not pull it from under
 * that program: like Linux, the name goes now and the contents (and its
 * disk blocks) at the last close. */
static void ramfs_free_node(ramfs_file_t *f)
{
    if (f->opens > 0) {
        ramfs_unhash(f);
        f->orphan = 1;
        f->path[0] = 0;                 /* matches no lookup or listing */
        f->dirty = 0;
        return;
    }
    ramfs_release(f);
}

static void ramfs_release(ramfs_file_t *f)
{
    if (!f->orphan) ramfs_unhash(f);
    if (f->disk_idx >= 0 && ramfs_deleted_count < RAMFS_MAX_FILES)
        ramfs_deleted[ramfs_deleted_count++] = f->disk_idx;
    ramfs_free_mem(f->data, f->capacity, f->large);
    memset(f, 0, sizeof(*f));
    int idx = (int)(f - ramfs_files);
    if (idx >= 0 && idx < ramfs_free_hint) ramfs_free_hint = idx;
}

int vfs_exists(const char *path)
{
    char path_phys[VFS_PATH_MAX];
    if (vfs_user_path(path, path_phys, sizeof(path_phys), NULL) != 0) return 0;
    path = path_phys;
    if (vfs_on_mount(path)) return fatfs_stat(path, NULL, NULL) == 0;
    if (ramfs_find(path)) return 1;
    int known = dir_has_children(path);
    if (known >= 0) return known;
    size_t plen = strlen(path);
    for (int i = 0; i < ramfs_count; i++)
        if (ramfs_files[i].used && path_is_under(ramfs_files[i].path, path, plen))
            return 1;
    return 0;
}

int vfs_is_dir(const char *path)
{
    char path_phys[VFS_PATH_MAX];
    if (vfs_user_path(path, path_phys, sizeof(path_phys), NULL) != 0) return 0;
    path = path_phys;
    if (vfs_on_mount(path)) {
        int d = 0;
        return fatfs_stat(path, &d, NULL) == 0 && d;
    }
    ramfs_file_t *rf = ramfs_find(path);
    if (rf) return rf->is_dir;

    /* implicit directory: something lives beneath it */
    int known = dir_has_children(path);
    if (known >= 0) return known;
    size_t plen = strlen(path);
    for (int i = 0; i < ramfs_count; i++)
        if (ramfs_files[i].used && strncmp(ramfs_files[i].path, path, plen) == 0 &&
            ramfs_files[i].path[plen] == '/')
            return 1;
    return 0;
}

/* Size in bytes of a file, or the total of everything under a directory. */
long vfs_size(const char *path)
{
    char path_phys[VFS_PATH_MAX];
    if (vfs_user_path(path, path_phys, sizeof(path_phys), NULL) != 0) return -1;
    path = path_phys;
    if (vfs_on_mount(path)) {
        uint32_t sz;
        return fatfs_stat(path, NULL, &sz) == 0 ? (long)sz : -1;
    }
    ramfs_file_t *rf = ramfs_find(path);
    if (rf && !rf->is_dir) return (long)rf->size;
    size_t plen = strlen(path);
    long total = -1;
    for (int i = 0; i < ramfs_count; i++) {
        ramfs_file_t *f = &ramfs_files[i];
        if (!f->used || !path_is_under(f->path, path, plen)) continue;
        if (total < 0) total = 0;
        if (!f->is_dir) total += (long)f->size;
    }
    return total;
}

/* Number of entries beneath a directory (all levels). */
int vfs_count_children(const char *path)
{
    char path_phys[VFS_PATH_MAX];
    if (vfs_user_path(path, path_phys, sizeof(path_phys), NULL) != 0) return 0;
    path = path_phys;
    if (vfs_on_mount(path)) {
        static char listing[8192];
        int n = 0;
        if (fatfs_list(path, listing, sizeof(listing)) < 0) return 0;
        for (const char *p = listing; *p; p++) if (*p == '\n') n++;
        return n;
    }
    size_t plen = strlen(path);
    int n = 0;
    for (int i = 0; i < ramfs_count; i++)
        if (ramfs_files[i].used && strncmp(ramfs_files[i].path, path, plen) == 0 &&
            ramfs_files[i].path[plen] == '/')
            n++;
    return n;
}

/* Delete a file, or a directory together with everything inside it. */
int vfs_delete(const char *path)
{
    char path_phys[VFS_PATH_MAX];
    if (vfs_user_path(path, path_phys, sizeof(path_phys), NULL) != 0) return -1;
    path = path_phys;
    if (vfs_on_mount(path)) return fatfs_delete(path);
    size_t plen = strlen(path);
    int removed = 0;

    if (plen < 2) return -1;                    /* never the root */
    for (int i = 0; i < ramfs_count; i++) {
        ramfs_file_t *f = &ramfs_files[i];
        if (f->used && path_is_under(f->path, path, plen)) {
            ramfs_free_node(f);
            removed++;
        }
    }
    if (removed) ramfs_parent_changed(path);
    return removed ? 0 : -1;
}

/* Rename / move a file or a whole directory tree. */
int vfs_rename(const char *from, const char *to)
{
    char from_phys[VFS_PATH_MAX], to_phys[VFS_PATH_MAX];
    if (vfs_user_path(from, from_phys, sizeof(from_phys), NULL) != 0 ||
        vfs_user_path(to, to_phys, sizeof(to_phys), NULL) != 0) return -1;
    from = from_phys; to = to_phys;
    if (vfs_on_mount(from) || vfs_on_mount(to)) {
        if (!vfs_exists(from) || vfs_exists(to) || !strcmp(from, to)) return -1;
        if (vfs_on_mount(from) && vfs_on_mount(to) && fatfs_rename(from, to) == 0) return 0;
        /* between drives: copy, then remove the original */
        if (vfs_copy(from, to) != 0) return -1;
        return vfs_delete(from);
    }
    size_t flen = strlen(from), tlen = strlen(to);

    if (flen < 2 || tlen < 2 || strcmp(from, to) == 0) return -1;
    if (!vfs_exists(from) || vfs_exists(to)) return -1;
    if (path_is_under(to, from, flen)) return -1;   /* into itself */

    /* Check every new path fits before changing anything. */
    for (int i = 0; i < ramfs_count; i++) {
        ramfs_file_t *f = &ramfs_files[i];
        if (f->used && path_is_under(f->path, from, flen) &&
            strlen(f->path) - flen + tlen >= sizeof(f->path))
            return -1;
    }

    for (int i = 0; i < ramfs_count; i++) {
        ramfs_file_t *f = &ramfs_files[i];
        if (!f->used || !path_is_under(f->path, from, flen)) continue;

        char tail[sizeof(f->path)];
        strncpy(tail, f->path + flen, sizeof(tail) - 1);
        tail[sizeof(tail) - 1] = '\0';
        ramfs_unhash(f);
        snprintf(f->path, sizeof(f->path), "%s%s", to, tail);
        ramfs_rehash(f);
        uint32_t kept = f->mtime;       /* a rename keeps the file's own time */
        ramfs_touch(f);
        f->mtime = kept;
    }
    ramfs_parent_changed(from);
    ramfs_parent_changed(to);
    return 0;
}

/* Copy a file, or a directory tree, to a new path. */
/* Copy a file or folder from a mounted USB drive onto the JARVIS disk. */
static int copy_from_mount(const char *from, const char *to, int depth)
{
    int is_dir = 0;
    uint32_t size = 0;
    if (depth > 16 || fatfs_stat(from, &is_dir, &size) != 0) return -1;

    if (!is_dir) {
        if (size > 256u * 1024 * 1024) return -1;           /* RAM-backed: keep it sane */
        uint8_t *buf = size >= LARGE_ALLOC_THRESHOLD ? (uint8_t *)kmalloc_large(size ? size : 1)
                                                     : (uint8_t *)kmalloc(size ? size : 1);
        if (!buf) return -1;
        int n = fatfs_read(from, 0, buf, size);
        int rc = (n == (int)size) ? vfs_write_file(to, buf, size) : -1;
        if (size >= LARGE_ALLOC_THRESHOLD) kfree_large(buf, size); else kfree(buf);
        return rc;
    }

    if (vfs_mkdir(to) != 0) return -1;
    char *listing = (char *)kmalloc(16384);
    if (!listing) return -1;
    int rc = fatfs_list(from, listing, 16384) < 0 ? -1 : 0;
    for (char *p = listing; rc == 0 && *p;) {
        char *eol = strchr(p, '\n');
        if (eol) *eol = 0;
        char *child = strchr(p, '/');                      /* full path after "[dir] " */
        const char *leaf = child ? strrchr(child, '/') + 1 : NULL;
        if (child && leaf && *leaf) {
            char dst[256];
            snprintf(dst, sizeof(dst), "%s/%s", to, leaf);
            rc = copy_from_mount(child, dst, depth + 1);
        }
        if (!eol) break;
        p = eol + 1;
    }
    kfree(listing);
    return rc;
}

/* Copy a file or folder (from anywhere) onto a FAT drive. */
static int copy_to_mount(const char *from, const char *to, int depth)
{
    if (depth > 16) return -1;
    if (!vfs_is_dir(from)) {
        long size = vfs_size(from);
        if (size < 0 || size > 512L * 1024 * 1024) return -1;
        size_t cap = (size_t)size + 1;
        uint8_t *buf = cap >= LARGE_ALLOC_THRESHOLD ? (uint8_t *)kmalloc_large(cap) : (uint8_t *)kmalloc(cap);
        if (!buf) return -1;
        int n = size ? vfs_read_file(from, (char *)buf, cap) : 0;
        int rc = n == (int)size ? fatfs_write_file(to, buf, (size_t)size) : -1;
        if (cap >= LARGE_ALLOC_THRESHOLD) kfree_large(buf, cap); else kfree(buf);
        return rc;
    }
    if (!vfs_is_dir(to) && fatfs_mkdir(to) != 0) return -1;
    char *listing = (char *)kmalloc_large(65536);
    if (!listing) return -1;
    int rc = vfs_list(from, listing, 65536) < 0 ? -1 : 0;
    size_t fl = strlen(from);
    for (char *p = listing; rc == 0 && *p;) {
        char *eol = strchr(p, '\n');
        if (eol) *eol = 0;
        char *child = strchr(p, '/');
        if (child && !strncmp(child, from, fl) && child[fl] == '/' && !strchr(child + fl + 1, '/')) {
            char dst[256];
            snprintf(dst, sizeof(dst), "%s/%s", to, child + fl + 1);
            if (!vfs_exists(dst)) rc = copy_to_mount(child, dst, depth + 1);
        }
        if (!eol) break;
        p = eol + 1;
    }
    kfree_large(listing, 65536);
    return rc;
}

int vfs_copy(const char *from, const char *to)
{
    char from_phys[VFS_PATH_MAX], to_phys[VFS_PATH_MAX];
    if (vfs_user_path(from, from_phys, sizeof(from_phys), NULL) != 0 ||
        vfs_user_path(to, to_phys, sizeof(to_phys), NULL) != 0) return -1;
    from = from_phys; to = to_phys;
    if (vfs_on_mount(to)) {
        if (!vfs_exists(from) || vfs_exists(to)) return -1;
        size_t fl = strlen(from);
        if (!strncmp(to, from, fl) && to[fl] == '/') return -1;     /* into itself */
        return copy_to_mount(from, to, 0);
    }
    if (vfs_on_mount(from)) return vfs_exists(to) ? -1 : copy_from_mount(from, to, 0);
    size_t flen = strlen(from);
    int count = ramfs_count;            /* don't revisit the copies we add */
    int copied = 0;

    if (!vfs_exists(from) || vfs_exists(to)) return -1;
    if (path_is_under(to, from, flen)) return -1;

    for (int i = 0; i < count; i++) {
        ramfs_file_t *src = &ramfs_files[i];
        if (!src->used || !path_is_under(src->path, from, flen)) continue;

        char dst_path[sizeof(src->path)];
        if (strlen(src->path) - flen + strlen(to) >= sizeof(dst_path)) return -1;
        snprintf(dst_path, sizeof(dst_path), "%s%s", to, src->path + flen);

        size_t size = src->size;
        int is_dir = src->is_dir;
        ramfs_file_t *dst = ramfs_create_node(dst_path, 0, is_dir);
        if (!dst) return -1;

        src = &ramfs_files[i];
        if (!is_dir && size) {                  /* in pieces: big files go straight to disk */
            uint8_t *chunk = (uint8_t *)kmalloc_large(65536);
            if (!chunk) return -1;
            src->opens++;                       /* pinned while it is copied */
            for (uint64_t at = 0; at < size;) {
                int n = ramfs_pread(src, at, chunk, 65536);
                if (n <= 0 || ramfs_pwrite(dst, at, chunk, (size_t)n) != n) { ramfs_unpin(src); kfree_large(chunk, 65536); return -1; }
                at += (uint64_t)n;
            }
            ramfs_unpin(src);
            kfree_large(chunk, 65536);
        }
        ramfs_touch(dst);
        copied++;
    }

    /* Copying an implicit directory still has to produce a directory. */
    if (!ramfs_find(to) && vfs_is_dir(from))
        ramfs_create_node(to, 0, 1);
    return copied || vfs_exists(to) ? 0 : -1;
}

/* Replace the contents of a file (created if missing). */
int vfs_write_file(const char *path, const void *data, size_t len)
{
    char path_phys[VFS_PATH_MAX];
    if (vfs_user_path(path, path_phys, sizeof(path_phys), NULL) != 0) return -1;
    path = path_phys;
    if (vfs_on_mount(path)) return fatfs_write_file(path, data, len);
    int fd = vfs_open(path, VFS_FLAG_WRITE | VFS_FLAG_CREATE | VFS_FLAG_TRUNC);
    if (fd < 0) return -1;

    ramfs_file_t *rf = ramfs_find(path);
    if (rf) { rf->size = 0; ramfs_touch(rf); }

    int n = len ? vfs_write(fd, data, len) : 0;
    vfs_close(fd);
    return n < 0 ? -1 : 0;
}

/* Last-change time of a file or folder (Unix seconds); 0 if none. A folder
 * that exists only as the prefix of deeper paths has the fixed time. */
uint32_t vfs_mtime(const char *path)
{
    char path_phys[VFS_PATH_MAX];
    if (vfs_user_path(path, path_phys, sizeof(path_phys), NULL) != 0) return 0;
    ramfs_file_t *f = ramfs_find(path_phys);
    if (f) return f->mtime ? f->mtime : VFS_TIME_UNKNOWN;
    return vfs_is_dir(path_phys) ? VFS_TIME_UNKNOWN : 0;
}

/* Set a file's time (touch -d, tar and dpkg extraction, cp -p). The next
 * sync stores it. */
int vfs_set_mtime(const char *path, uint32_t t)
{
    char path_phys[VFS_PATH_MAX];
    if (vfs_user_path(path, path_phys, sizeof(path_phys), NULL) != 0) return -1;
    ramfs_file_t *f = ramfs_find(path_phys);
    if (!f) {
        if (!vfs_is_dir(path_phys) || vfs_on_mount(path_phys)) return vfs_exists(path_phys) ? 0 : -1;
        g_vfs_restoring = 1;                    /* give an implicit folder an entry to hold the time */
        f = ramfs_create_node(path_phys, 0, 1);
        g_vfs_restoring = 0;
        if (!f) return -1;
    }
    if (f->mtime == t) return 0;
    uint64_t irq = vfs_irq_save();
    f->dirty = 1;                               /* a folder or on-disk file: only its entry is rewritten */
    f->gen++;
    f->mtime = t;
    vfs_irq_restore(irq);
    return 0;
}

/* ==========================================================================
 * Interface for the on-disk file system (kernel/diskfs.c)
 * ========================================================================== */
int vfs_slot_max(void)
{
    return ramfs_count;
}

int vfs_slot_info(int slot, vfs_slot_info_t *out)
{
    if (slot < 0 || slot >= ramfs_count || !ramfs_files[slot].used || ramfs_files[slot].orphan) return -1;
    uint64_t irq = vfs_irq_save();
    ramfs_file_t *f = &ramfs_files[slot];
    strncpy(out->path, f->path, sizeof(out->path) - 1);
    out->path[sizeof(out->path) - 1] = '\0';
    out->size = f->size;
    out->is_dir = f->is_dir;
    out->dirty = f->dirty;
    out->disk_idx = f->disk_idx;
    out->direct = f->ondisk;
    out->gen = f->gen;
    out->mtime = f->mtime;
    vfs_irq_restore(irq);
    return 0;
}

/* Copy part of a file for saving. Fails (-1) if the file changed since
 * `gen` was read, so a save never mixes two versions of a file. */
int vfs_slot_read(int slot, uint64_t offset, void *buf, size_t len, uint32_t gen)
{
    if (slot < 0 || slot >= ramfs_count) return -1;
    uint64_t irq = vfs_irq_save();
    ramfs_file_t *f = &ramfs_files[slot];
    int n = -1;
    if (f->used && f->gen == gen && !f->ondisk) {
        size_t avail = offset < f->size ? f->size - (size_t)offset : 0;
        if (len > avail) len = avail;
        memcpy(buf, f->data + offset, len);
        n = (int)len;
    }
    vfs_irq_restore(irq);
    return n;
}

void vfs_slot_synced(int slot, int disk_idx, uint32_t gen)
{
    if (slot < 0 || slot >= ramfs_count) return;
    uint64_t irq = vfs_irq_save();
    ramfs_file_t *f = &ramfs_files[slot];
    if (f->used) {
        f->disk_idx = disk_idx;
        if (f->gen == gen) f->dirty = 0;    /* else: changed again, save again */
        /* Written and now safely on disk: unless memory is plentiful, its
         * contents need not stay. Big installs (dpkg unpacking thousands
         * of files) would otherwise keep every byte they wrote in RAM. */
        if (ramfs_evictable(f) && (g_ramfs_mem > RAMFS_MEM_BUDGET / 2 || f->size > 64 * 1024)) ramfs_evict(f);
    }
    vfs_irq_restore(irq);
}

int vfs_take_deleted(int *disk_idx)
{
    uint64_t irq = vfs_irq_save();
    int had = ramfs_deleted_count > 0;
    if (had) *disk_idx = ramfs_deleted[--ramfs_deleted_count];
    vfs_irq_restore(irq);
    return had;
}

/* A file or folder found on disk at mount. Only its name and size are kept
 * now; the contents are read when it is first used. */
int vfs_restore_meta(const char *path, int is_dir, uint64_t size, int disk_idx, uint32_t mtime)
{
    g_vfs_restoring = 1;
    ramfs_file_t *f = ramfs_create_node(path, 0, is_dir);
    g_vfs_restoring = 0;
    if (!f) return -1;
    f->mtime = mtime ? mtime : VFS_TIME_UNKNOWN;
    ramfs_free_mem(f->data, f->capacity, f->large);
    f->data = NULL;
    f->capacity = 0;
    f->large = 0;
    f->is_dir = is_dir;
    f->size = is_dir ? 0 : (size_t)size;
    f->ondisk = !is_dir && size > 0;
    f->disk_idx = disk_idx;
    f->dirty = 0;
    return 0;
}

/* Memory-map a model file into the model pool (zero-copy for large weights) */
void *vfs_model_map(const char *path)
{
    ramfs_file_t *rf = ramfs_find(path);
    if (!rf || ramfs_load(rf) != 0) return NULL;
    /*
     * In production: the file data IS already in kernel memory (ramfs).
     * For disk-backed files: DMA read into model_pool and return pointer.
     */
    return rf->data;
}

/* AI file search — sends IPC to Python ai_filesystem.py service */
void ai_filesystem_search(const char *query)
{
    ipc_message_t msg = {};
    msg.type = IPC_FILE_OP;
    snprintf((char *)msg.payload, sizeof(msg.payload),
             "{\"type\":\"FILE_SEARCH\",\"payload\":\"%s\"}", query);
    msg.payload_len = strlen((char *)msg.payload);
    ipc_send(&msg);
}

void ai_filesystem_handle(void *msg_void)
{
    ipc_message_t *msg = (ipc_message_t *)msg_void;
    /* Parse JSON type field and dispatch */
    const char *p = (const char *)msg->payload;
    if (strstr(p, "FILE_SEARCH"))
        ai_filesystem_search(p);
    else if (strstr(p, "OPEN:"))
        vfs_open(p + 5, VFS_FLAG_READ);
}


