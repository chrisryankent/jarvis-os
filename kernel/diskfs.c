/*
 * =============================================================================
 * JARVIS AI OS — On-disk file system "JARVISFS" (kernel/diskfs.c)
 * Language: C17
 *
 * Makes files survive a reboot. The VFS keeps working copies of files in
 * memory; this module stores them on a block device and loads them back at
 * boot. Changed files are written out by diskfs_sync(), which the desktop
 * calls every couple of seconds and before shutting down.
 *
 * Disk layout (4 KB blocks):
 *   block 0            superblock
 *   bitmap blocks      one bit per block: 1 = in use     (space map)
 *   table blocks       512 file entries of 512 bytes     (path, size, extents)
 *   data blocks        file contents, in up to 14 contiguous extents per file;
 *                      also more file table: when the first 512 entries are
 *                      in use, chunks of 512 more (64 blocks each, up to 255)
 *                      are taken from the data area and listed in the
 *                      superblock. A new kernel can use up to 131072 entries;
 *                      older kernels safely reject volumes using more than
 *                      their 16384-entry limit.
 *   A volume grown past what its space map covers gets a bigger map placed
 *   at the start of the new space (version 3): bitmap_start then points
 *   into the data area, and older kernels refuse the disk instead of
 *   writing files over the moved map.
 *
 * Safety rules:
 *   - A disk is formatted only if it is completely blank. A disk that holds
 *     anything else (a partition table, another file system) is left alone.
 *   - New data is written to freshly allocated blocks before the file's
 *     entry is switched over, so a crash mid-save keeps the old version.
 *   - The space map is rebuilt from the file table at every mount, so a
 *     crash can never leave it inconsistent with the files.
 * There is no journal: a crash can lose changes made since the last sync.
 *
 * Not stored on disk: /kryzen/models (packaged with the system image) and
 * /kryzen/bin (reinstalled from the system image at every boot).
 * =============================================================================
 */

#include "kernel.h"
#include <string.h>
#include <stdio.h>

#define FS_BLOCK        4096
#define FS_SPB          8                   /* sectors per block */
#define FS_PRIMARY      512                 /* entries in the first table */
#define FS_CHUNK        512                 /* entries per extension chunk */
#define FS_CHUNK_BLOCKS (FS_CHUNK * 512 / 4096)
#define FS_MAX_CHUNKS   255              /* 255 x 512 extension entries + 512 primary */
#define FS_MAX_FILES    (FS_PRIMARY + FS_MAX_CHUNKS * FS_CHUNK)    /* 131072 */
#define FS_MAX_EXTENTS  14
#define FS_MAX_BLOCKS   (1u << 24)          /* 64 GB */
#define FS_VERSION      1
#define FS_VERSION_EXT  2                   /* has extension chunks */
#define FS_VERSION_BMP  3                   /* space map moved into the data area */

typedef struct {
    char     magic[8];                      /* "JARVISFS" */
    uint32_t version;
    uint32_t block_size;
    uint64_t total_blocks;
    uint32_t bitmap_start, bitmap_blocks;
    uint32_t table_start, table_blocks;
    uint32_t data_start;
    uint32_t chunk_count;                   /* version 2: extension chunks */
    uint32_t chunk_start[FS_MAX_CHUNKS];
} fs_super_t;

_Static_assert(sizeof(fs_super_t) <= FS_BLOCK, "file-system header must fit in its first block");

typedef struct {
    uint32_t used;
    uint32_t is_dir;
    uint64_t size;
    uint32_t extent_count;
    uint32_t mtime;                         /* last change, Unix seconds (0 on disks from before) */
    struct { uint32_t start, count; } extents[FS_MAX_EXTENTS];
    char     path[256];
    uint8_t  reserved[120];
} fs_entry_t;

_Static_assert(sizeof(fs_entry_t) == 512, "file entry must be 512 bytes");

static fs_super_t g_super;
static fs_entry_t g_table[FS_MAX_FILES];
static uint8_t    g_bitmap[FS_MAX_BLOCKS / 8];
static uint8_t    g_io[65536];              /* transfer buffer (16 blocks) */
static uint8_t    g_verify[65536];
static int        g_dev = -1;
static int        g_mounted = 0;
static uint64_t   g_start_sector = 0;        /* partition start on g_dev */
static uint64_t   g_limit_blocks = 0;        /* bounded volume size */
static uint64_t   g_used_blocks = 0;
static int        g_full_reported = 0;
static int        g_fs_lock = -1;           /* sync vs. the disk check */
static int        g_nent = FS_PRIMARY;      /* entries in use: primary + chunks */

static void fs_lock(void)   { if (g_fs_lock >= 0) kmutex_lock(g_fs_lock); }
static void fs_unlock(void) { if (g_fs_lock >= 0) kmutex_unlock(g_fs_lock); }

/* ---- Block helpers ------------------------------------------------------- */
static int rd_sectors(uint64_t sector, uint32_t count, void *buf)
{
    if (g_dev < 0 || sector > g_limit_blocks * FS_SPB ||
        count > g_limit_blocks * FS_SPB - sector)
        return -1;
    return block_read(g_dev, g_start_sector + sector, count, buf);
}

static int wr_sectors(uint64_t sector, uint32_t count, const void *buf)
{
    if (g_dev < 0 || sector > g_limit_blocks * FS_SPB ||
        count > g_limit_blocks * FS_SPB - sector)
        return -1;
    return block_write(g_dev, g_start_sector + sector, count, buf);
}

static int rd(uint64_t block, uint32_t count, void *buf)
{
    if (count > UINT32_MAX / FS_SPB) return -1;
    return rd_sectors(block * FS_SPB, count * FS_SPB, buf);
}

static int wr(uint64_t block, uint32_t count, const void *buf)
{
    if (count > UINT32_MAX / FS_SPB) return -1;
    return wr_sectors(block * FS_SPB, count * FS_SPB, buf);
}

static int  bit_get(uint32_t b) { return g_bitmap[b / 8] & (1u << (b % 8)); }
static void bit_set(uint32_t b) { if (!bit_get(b)) { g_bitmap[b / 8] |= (uint8_t)(1u << (b % 8)); g_used_blocks++; } }
static void bit_clr(uint32_t b) { if (bit_get(b))  { g_bitmap[b / 8] &= (uint8_t)~(1u << (b % 8)); g_used_blocks--; } }

static void free_extents(const fs_entry_t *e)
{
    for (uint32_t i = 0; i < e->extent_count && i < FS_MAX_EXTENTS; i++)
        for (uint32_t b = 0; b < e->extents[i].count; b++)
            bit_clr(e->extents[i].start + b);
}

/* First-fit allocation of `blocks` blocks in at most FS_MAX_EXTENTS runs.
 * Returns 0 and fills e->extents, or -1 (nothing stays allocated). */
/* Where the last allocation ended. New data goes after it (next fit), so
 * the small holes deleted and rewritten files leave near the start of the
 * volume do not chop every new file into pieces: with first fit, a 1 MB
 * file landed in 14 one-block holes and its save failed as "disk full"
 * on a volume that was 85% empty. */
static uint32_t g_alloc_hint;

/* The first free run of at least `want` blocks, searching from the hint and
 * wrapping round; failing that, the longest free run seen. Returns its
 * length (at most want), 0 when nothing is free. */
static uint32_t find_free_run(uint32_t want, uint32_t *start)
{
    uint32_t total = (uint32_t)g_super.total_blocks, ds = g_super.data_start;
    if (g_alloc_hint < ds || g_alloc_hint >= total) g_alloc_hint = ds;
    uint32_t best = 0, best_len = 0;
    for (int pass = 0; pass < 2; pass++) {
        uint32_t b = pass ? ds : g_alloc_hint, end = pass ? g_alloc_hint : total;
        while (b < end) {
            if (!(b & 7) && b + 8 <= end && g_bitmap[b / 8] == 0xFF) { b += 8; continue; }
            if (bit_get(b)) { b++; continue; }
            uint32_t s0 = b;
            while (b < total && b - s0 < want) {
                if (!(b & 7) && b + 8 <= total && b - s0 + 8 <= want && g_bitmap[b / 8] == 0) { b += 8; continue; }
                if (bit_get(b)) break;
                b++;
            }
            if (b - s0 > best_len) { best = s0; best_len = b - s0; }
            if (best_len >= want) { *start = best; return want; }
        }
    }
    *start = best;
    return best_len;
}

static int alloc_extents(fs_entry_t *e, uint32_t blocks)
{
    e->extent_count = 0;
    while (blocks && e->extent_count < FS_MAX_EXTENTS) {
        uint32_t start = 0, run = find_free_run(blocks, &start);
        if (!run) break;
        for (uint32_t k = 0; k < run; k++) bit_set(start + k);
        e->extents[e->extent_count].start = start;
        e->extents[e->extent_count].count = run;
        e->extent_count++;
        blocks -= run;
        g_alloc_hint = start + run;
    }
    if (blocks) {                       /* no room: give back what was taken */
        for (uint32_t i = 0; i < e->extent_count; i++)
            for (uint32_t k = 0; k < e->extents[i].count; k++)
                bit_clr(e->extents[i].start + k);
        e->extent_count = 0;
        return -1;
    }
    return 0;
}

static int write_bitmap(void);

/* Disk block holding entry idx (8 entries per block). */
static uint32_t entry_block(int idx)
{
    if (idx < FS_PRIMARY) return g_super.table_start + (uint32_t)idx / 8;
    int c = (idx - FS_PRIMARY) / FS_CHUNK, j = (idx - FS_PRIMARY) % FS_CHUNK;
    return g_super.chunk_start[c] + (uint32_t)j / 8;
}

static int write_entry(int idx)
{
    int first = idx & ~7;
    return wr(entry_block(idx), 1, &g_table[first]);
}

static int write_super(void)
{
    memset(g_io, 0, FS_BLOCK);
    memcpy(g_io, &g_super, sizeof(g_super));
    return wr(0, 1, g_io);
}

/* No free entry exists below this index. With 100,000+ files (the built-in
 * Debian software) a scan from 0 for every new file cost seconds per
 * package; entries freed below it lower it again. */
static int g_free_hint;
static void entry_freed(int idx) { if (idx >= 0 && idx < g_free_hint) g_free_hint = idx; }

static int add_chunk(void);
static int find_free_entry(void)
{
    if (g_free_hint < 0) g_free_hint = 0;
    for (int i = g_free_hint; i < g_nent; i++)
        if (!g_table[i].used) { g_free_hint = i; return i; }
    g_free_hint = g_nent;
    return add_chunk();
}

/* All entries in use: take 64 contiguous free blocks for 512 more. */
static int add_chunk(void)
{
    if (g_super.chunk_count >= FS_MAX_CHUNKS) return -1;
    uint32_t total = (uint32_t)g_super.total_blocks, b = g_super.data_start;
    while (b + FS_CHUNK_BLOCKS <= total) {
        uint32_t k = 0;
        while (k < FS_CHUNK_BLOCKS && !bit_get(b + k)) k++;
        if (k == FS_CHUNK_BLOCKS) break;
        b += k + 1;
    }
    if (b + FS_CHUNK_BLOCKS > total) return -1;
    int first = FS_PRIMARY + (int)g_super.chunk_count * FS_CHUNK;
    memset(&g_table[first], 0, FS_CHUNK * sizeof(fs_entry_t));
    if (wr(b, FS_CHUNK_BLOCKS, &g_table[first]) != 0) return -1;
    for (uint32_t k = 0; k < FS_CHUNK_BLOCKS; k++) bit_set(b + k);
    g_super.chunk_start[g_super.chunk_count++] = b;
    if (g_super.version < FS_VERSION_EXT) g_super.version = FS_VERSION_EXT;
    if (write_super() != 0 || write_bitmap() != 0) {
        g_super.chunk_count--;
        for (uint32_t k = 0; k < FS_CHUNK_BLOCKS; k++) bit_clr(b + k);
        return -1;
    }
    g_nent = FS_PRIMARY + (int)g_super.chunk_count * FS_CHUNK;
    terminal_printf("[FS] File table extended to %d entries\n", g_nent);
    return first;
}

static int write_bitmap(void)
{
    return wr(g_super.bitmap_start, g_super.bitmap_blocks, g_bitmap);
}

static int verify_disk_metadata(void)
{
    if (rd(0, 1, g_io) != 0 || memcmp(g_io, &g_super, sizeof(g_super))) return -1;
    for (int i = 0; i < g_nent; i += 8) {
        if (rd(entry_block(i), 1, g_io) != 0 ||
            memcmp(g_io, &g_table[i], FS_BLOCK) != 0)
            return -1;
    }
    for (uint32_t off = 0; off < g_super.bitmap_blocks;) {
        uint32_t count = g_super.bitmap_blocks - off;
        if (count > sizeof(g_io) / FS_BLOCK) count = sizeof(g_io) / FS_BLOCK;
        if (rd(g_super.bitmap_start + off, count, g_io) != 0 ||
            memcmp(g_io, g_bitmap + (size_t)off * FS_BLOCK,
                   (size_t)count * FS_BLOCK) != 0)
            return -1;
        off += count;
    }
    return 0;
}

static int persistable(const char *path)
{
    return strncmp(path, "/kryzen/models", 14) != 0 &&
           strncmp(path, "/kryzen/bin", 11) != 0 &&
           strlen(path) < sizeof(g_table[0].path);
}

int diskfs_device(void) { return g_mounted ? g_dev : -1; }

/* ---- Format / mount ------------------------------------------------------ */
static int format(uint64_t total_blocks)
{
    memset(&g_super, 0, sizeof(g_super));
    memcpy(g_super.magic, "JARVISFS", 8);
    g_super.version = FS_VERSION;
    g_super.block_size = FS_BLOCK;
    g_super.total_blocks = total_blocks;
    g_super.bitmap_start = 1;
    g_super.bitmap_blocks = (uint32_t)((total_blocks + FS_BLOCK * 8 - 1) / (FS_BLOCK * 8));
    g_super.table_start = g_super.bitmap_start + g_super.bitmap_blocks;
    g_super.table_blocks = FS_PRIMARY * sizeof(fs_entry_t) / FS_BLOCK;
    g_super.data_start = g_super.table_start + g_super.table_blocks;

    memset(g_table, 0, sizeof(g_table));
    g_nent = FS_PRIMARY;
    g_free_hint = 0;
    memset(g_io, 0, FS_BLOCK);
    memcpy(g_io, &g_super, sizeof(g_super));

    if (wr(g_super.table_start, g_super.table_blocks, g_table) != 0 || wr(0, 1, g_io) != 0)
        return -1;
    terminal_printf("[FS] Formatted blank disk: %llu MB\n",
        (unsigned long long)(total_blocks * FS_BLOCK >> 20));
    return 0;
}

static void rebuild_bitmap(void)
{
    memset(g_bitmap, 0, sizeof(g_bitmap));
    g_used_blocks = 0;
    for (uint32_t b = 0; b < g_super.data_start; b++)
        bit_set(b);                                 /* metadata */
    for (uint32_t c = 0; c < g_super.chunk_count; c++)
        for (uint32_t k = 0; k < FS_CHUNK_BLOCKS; k++)
            bit_set(g_super.chunk_start[c] + k);    /* more file table */
    if (g_super.bitmap_start >= g_super.data_start)
        for (uint32_t k = 0; k < g_super.bitmap_blocks; k++)
            bit_set(g_super.bitmap_start + k);      /* the space map, moved by a resize */
    for (int i = 0; i < g_nent; i++)
        if (g_table[i].used)
            for (uint32_t x = 0; x < g_table[i].extent_count && x < FS_MAX_EXTENTS; x++)
                for (uint32_t k = 0; k < g_table[i].extents[x].count; k++)
                    if (g_table[i].extents[x].start + k < g_super.total_blocks)
                        bit_set(g_table[i].extents[x].start + k);
}


static void diskfs_clear_selection(void)
{
    g_dev = -1;
    g_start_sector = 0;
    g_limit_blocks = 0;
}

static int diskfs_mount_range(int dev, uint64_t start_sector,
                              uint64_t sector_count, int format_blank)
{
    block_info_t info;
    if (g_mounted || block_get_info(dev, &info) != 0 || start_sector >= info.sectors)
        return -1;
    if (!sector_count || sector_count > info.sectors - start_sector)
        sector_count = info.sectors - start_sector;

    uint64_t total_blocks = sector_count / FS_SPB;
    if (total_blocks > FS_MAX_BLOCKS) total_blocks = FS_MAX_BLOCKS;
    if (total_blocks < 1024) return -1;

    g_dev = dev;
    g_start_sector = start_sector;
    g_limit_blocks = total_blocks;

    if (rd(0, 16, g_io) != 0) {
        diskfs_clear_selection();
        return -1;
    }
    memcpy(&g_super, g_io, sizeof(g_super));

    if (memcmp(g_super.magic, "JARVISFS", 8) != 0) {
        int blank = 1;
        for (size_t i = 0; i < sizeof(g_io); i++)
            if (g_io[i]) { blank = 0; break; }
        if (!blank || !format_blank) {
            terminal_puts("[FS] Disk contains data that is not a JARVIS file system; leaving it untouched\n");
            diskfs_clear_selection();
            return -1;
        }
        if (format(total_blocks) != 0) {
            terminal_puts("[FS] Format failed\n");
            diskfs_clear_selection();
            return -1;
        }
    } else if ((g_super.version != FS_VERSION && g_super.version != FS_VERSION_EXT && g_super.version != FS_VERSION_BMP) ||
               g_super.block_size != FS_BLOCK ||
               g_super.total_blocks > total_blocks ||
               (uint64_t)g_super.bitmap_blocks * FS_BLOCK * 8 < g_super.total_blocks ||
               (uint64_t)g_super.bitmap_start + g_super.bitmap_blocks > g_super.total_blocks ||
               (g_super.bitmap_start >= g_super.data_start) != (g_super.version == FS_VERSION_BMP) ||
               g_super.table_blocks != FS_PRIMARY * sizeof(fs_entry_t) / FS_BLOCK ||
               (g_super.version == FS_VERSION && g_super.chunk_count) || g_super.chunk_count > FS_MAX_CHUNKS) {
        terminal_puts("[FS] Unsupported file system version; leaving the disk untouched\n");
        diskfs_clear_selection();
        return -1;
    } else {
        int bad = rd(g_super.table_start, g_super.table_blocks, g_table) != 0;
        for (uint32_t c = 0; c < g_super.chunk_count && !bad; c++)
            bad = g_super.chunk_start[c] < g_super.data_start || g_super.chunk_start[c] + FS_CHUNK_BLOCKS > g_super.total_blocks ||
                  rd(g_super.chunk_start[c], FS_CHUNK_BLOCKS, &g_table[FS_PRIMARY + c * FS_CHUNK]) != 0;
        if (bad) {
            terminal_puts("[FS] Could not read the file table\n");
            diskfs_clear_selection();
            return -1;
        }
    }
    g_nent = FS_PRIMARY + (int)g_super.chunk_count * FS_CHUNK;
    g_free_hint = 0;

    rebuild_bitmap();
    g_mounted = 1;
    if (g_fs_lock < 0) g_fs_lock = kmutex_create("jarvisfs");

    int files = 0, bad = 0;
    for (int i = 0; i < g_nent; i++) {
        if (!g_table[i].used) continue;
        g_table[i].path[sizeof(g_table[i].path) - 1] = 0;
        if (vfs_restore_meta(g_table[i].path, (int)g_table[i].is_dir, g_table[i].size, i, g_table[i].mtime) == 0) files++; else bad++;
    }
    terminal_printf("[FS] Mounted %s (%s): %d item(s) restored, %llu of %llu MB used\n",
        info.name, info.model, files,
        (unsigned long long)(g_used_blocks * FS_BLOCK >> 20),
        (unsigned long long)(g_super.total_blocks * FS_BLOCK >> 20));
    if (bad)
        terminal_printf("[FS] %d item(s) could not be read\n", bad);
    return 0;
}

/* A volume that is the whole disk (no partition table: starts at sector 0)
 * whose disk got bigger, e.g. a VM disk image enlarged with truncate or
 * qemu-img, grows to fill it, as a partition volume does when Disks extends
 * it. Partition volumes are left at their partition's size. */
static void grow_whole_disk(void)
{
    if (!g_mounted || g_start_sector != 0) return;
    uint64_t want = diskfs_max_blocks();
    if (want <= g_super.total_blocks + 2560) return;       /* under 10 MB of new space */
    char err[160];
    if (diskfs_resize(want, err, sizeof(err)) != 0)
        terminal_printf("[FS] The disk has grown, but the volume could not follow: %s\n", err);
}

void diskfs_mount(void)
{
    static dm_disk_t disk;
    for (int dev = 0; dev < block_count(); dev++) {
        if (dm_disk_info(dev, &disk) != 0) continue;
        for (int p = 0; p < disk.nparts; p++) {
            if (!strcmp(disk.parts[p].fs, "JARVISFS") &&
                diskfs_mount_range(dev, disk.parts[p].start, disk.parts[p].sectors, 0) == 0) {
                grow_whole_disk();
                return;
            }
        }
    }

    /* Preserve the existing blank-image development workflow. A partitioned
     * disk with no KryzenFS volume is left alone by diskfs_mount_range().
     * The first fixed disk is the candidate: never the installation disc
     * (cd0) or a USB stick, which may have been found before it. */
    int first = -1;
    for (int dev = 0; dev < block_count() && first < 0; dev++) {
        block_info_t info;
        if (block_get_info(dev, &info) == 0 && strncmp(info.name, "cd", 2) && strncmp(info.name, "usb", 3)) first = dev;
    }
    if (first < 0 || diskfs_mount_range(first, 0, 0, 1) != 0) {
        terminal_puts("[FS] No usable Kryzen data volume: files are kept in memory only and will not survive a restart\n");
        return;
    }
    grow_whole_disk();
}

int diskfs_mount_partition(int dev, uint64_t start_sector, uint64_t sector_count)
{
    return diskfs_mount_range(dev, start_sector, sector_count, 0);
}

int diskfs_format_partition(int dev, uint64_t start_sector, uint64_t sector_count)
{
    block_info_t info;
    if (g_mounted || block_get_info(dev, &info) != 0 || start_sector >= info.sectors)
        return -1;
    if (!sector_count || sector_count > info.sectors - start_sector)
        sector_count = info.sectors - start_sector;
    uint64_t total_blocks = sector_count / FS_SPB;
    if (total_blocks > FS_MAX_BLOCKS) total_blocks = FS_MAX_BLOCKS;
    if (total_blocks < 1024) return -1;

    g_dev = dev;
    g_start_sector = start_sector;
    g_limit_blocks = total_blocks;
    if (format(total_blocks) != 0) {
        diskfs_clear_selection();
        return -1;
    }
    g_nent = FS_PRIMARY;
    g_free_hint = 0;
    g_full_reported = 0;
    rebuild_bitmap();
    if (write_bitmap() != 0 || block_flush(dev) != 0 || verify_disk_metadata() != 0) {
        terminal_puts("[FS] Formatted Kryzen partition failed its read-back check\n");
        diskfs_clear_selection();
        return -1;
    }
    g_mounted = 1;
    if (g_fs_lock < 0) g_fs_lock = kmutex_create("jarvisfs");
    terminal_printf("[FS] Formatted %s partition: %llu MB\n", info.name,
                    (unsigned long long)(total_blocks * FS_BLOCK >> 20));
    return 0;
}


/* ---- Files kept on disk (not in memory) -----------------------------------
 * Files over a megabyte are not held in RAM (kernel/vfs.c): their contents
 * stay in their blocks here and are read and written in place, so a file can
 * be as large as the disk (a 150 MB download, a GB of software). Such a file
 * grows in big contiguous runs (each new run at least as large as the file
 * so far), so the 14 runs of an entry cover many GB; the unused tail of the
 * last run is given back when the file is closed (diskfs_trim). Its entry is
 * written by the next sync, or by a trim. Blocks are only ever released after
 * the entry that no longer lists them has been written. */
static uint8_t g_dio[65536];

static uint64_t ent_blocks(const fs_entry_t *e)
{
    uint64_t n = 0;
    for (uint32_t x = 0; x < e->extent_count && x < FS_MAX_EXTENTS; x++) n += e->extents[x].count;
    return n;
}

/* Disk block of file block fb, and how many blocks follow it contiguously
 * (within its run). 0 when fb is past the allocation. */
static uint32_t ent_map(const fs_entry_t *e, uint64_t fb, uint32_t *run)
{
    for (uint32_t x = 0; x < e->extent_count && x < FS_MAX_EXTENTS; x++) {
        if (fb < e->extents[x].count) {
            if (run) *run = e->extents[x].count - (uint32_t)fb;
            return e->extents[x].start + (uint32_t)fb;
        }
        fb -= e->extents[x].count;
    }
    return 0;
}

/* Makes room for `need` blocks, with spare room to grow into. -1: disk full. */
static int ent_grow(fs_entry_t *e, uint64_t need)
{
    uint64_t have = ent_blocks(e);
    if (have >= need) return 0;
    uint32_t total = (uint32_t)g_super.total_blocks;
    uint64_t extra = have < 256 ? 256 : have;             /* at least 1 MB, then double */
    if (extra > 65536) extra = 65536;                     /* at most 256 MB ahead */
    uint64_t want = need - have + extra, must = need - have;
    /* 1. lengthen the last run in place */
    if (e->extent_count) {
        uint32_t *cnt = &e->extents[e->extent_count - 1].count;
        uint32_t b = e->extents[e->extent_count - 1].start + *cnt;
        while (want && b < total && !bit_get(b)) { bit_set(b); (*cnt)++; b++; want--; if (must) must--; }
    }
    /* 2. new runs: the first free run big enough, else the biggest one */
    while (must && e->extent_count < FS_MAX_EXTENTS) {
        uint32_t best = 0, best_len = find_free_run(want > 0xFFFFFFFFull ? 0xFFFFFFFFu : (uint32_t)want, &best);
        if (!best_len) break;
        for (uint32_t k = 0; k < best_len; k++) bit_set(best + k);
        g_alloc_hint = best + best_len;
        e->extents[e->extent_count].start = best;
        e->extents[e->extent_count].count = best_len;
        e->extent_count++;
        want = want > best_len ? want - best_len : 0;
        must = must > best_len ? must - best_len : 0;
    }
    return must ? -1 : 0;
}

/* Reads or writes [off, off+len) of the file through g_dio. */
static int ent_io(fs_entry_t *e, uint64_t off, void *buf, size_t len, int write)
{
    uint8_t *p = (uint8_t *)buf;
    uint64_t old_size = e->size;
    while (len) {
        uint64_t fb = off / FS_BLOCK;
        uint32_t in_blk = (uint32_t)(off % FS_BLOCK), run = 0;
        uint32_t db = ent_map(e, fb, &run);
        if (!db) return -1;
        uint32_t n = run < 16 ? run : 16;
        uint64_t span = (uint64_t)n * FS_BLOCK - in_blk;
        size_t take = len < span ? len : (size_t)span;
        n = (uint32_t)((in_blk + take + FS_BLOCK - 1) / FS_BLOCK);
        if (!write) {
            if (rd(db, n, g_dio) != 0) return -1;
            memcpy(p, g_dio + in_blk, take);
        } else {
            int whole = in_blk == 0 && take % FS_BLOCK == 0;
            if (!whole) {
                if (fb * FS_BLOCK < old_size) { if (rd(db, n, g_dio) != 0) return -1; }   /* keep what is there */
                else memset(g_dio, 0, (size_t)n * FS_BLOCK);
            }
            memcpy(g_dio + in_blk, p, take);
            if (wr(db, n, g_dio) != 0) return -1;
        }
        p += take; off += take; len -= take;
    }
    return 0;
}

int diskfs_direct_ok(const char *path) { return g_mounted && persistable(path); }

uint64_t diskfs_file_size(int idx) { return idx >= 0 && idx < g_nent && g_table[idx].used ? g_table[idx].size : 0; }

/* Bytes read (short at the end of the file), or -1. */
int diskfs_pread(int idx, uint64_t off, void *buf, size_t len)
{
    if (!g_mounted || idx < 0 || idx >= g_nent) return -1;
    fs_lock();
    fs_entry_t *e = &g_table[idx];
    int n = -1;
    if (e->used && !e->is_dir) {
        if (off >= e->size) n = 0;
        else {
            if (len > e->size - off) len = (size_t)(e->size - off);
            n = ent_io(e, off, buf, len, 0) == 0 ? (int)len : -1;
        }
    }
    fs_unlock();
    return n;
}

/* 0, -1 (I/O error), -2 (disk full). The entry is written by the next sync. */
int diskfs_pwrite(int idx, uint64_t off, const void *buf, size_t len)
{
    if (!g_mounted || idx < 0 || idx >= g_nent) return -1;
    fs_lock();
    fs_entry_t *e = &g_table[idx];
    int rc = -1;
    if (e->used && !e->is_dir) {
        uint64_t end = off + len;
        if (ent_grow(e, (end + FS_BLOCK - 1) / FS_BLOCK) != 0) rc = -2;
        else {
            int ok = 1;
            if (off > e->size) {                          /* a hole: zeros, as a sparse file reads */
                static const uint8_t zero[FS_BLOCK];
                for (uint64_t z = e->size; z < off && ok;) {
                    size_t k = off - z < FS_BLOCK ? (size_t)(off - z) : FS_BLOCK;
                    if (ent_io(e, z, (void *)zero, k, 1) != 0) ok = 0;
                    else { z += k; e->size = z; }
                }
            }
            rc = ok && ent_io(e, off, (void *)buf, len, 1) == 0 ? 0 : -1;
            if (rc == 0 && end > e->size) e->size = end;
        }
    }
    fs_unlock();
    if (rc == -2 && !g_full_reported) { g_full_reported = 1; scheduler_post_event("Disk is full: a file could not be written"); }
    return rc;
}

/* A smaller size (the blocks past it are given back by the trim), or a
 * bigger one (zeros, through the hole fill of diskfs_pwrite). */
int diskfs_truncate(int idx, uint64_t size)
{
    if (!g_mounted || idx < 0 || idx >= g_nent) return -1;
    uint64_t cur = diskfs_file_size(idx);
    if (size > cur) { static const uint8_t z = 0; return diskfs_pwrite(idx, size - 1, &z, 1); }
    fs_lock();
    if (g_table[idx].used) g_table[idx].size = size;
    fs_unlock();
    diskfs_trim(idx);
    return 0;
}

/* Gives back the blocks past the end of the file; writes its entry. */
void diskfs_trim(int idx)
{
    if (!g_mounted || idx < 0 || idx >= g_nent) return;
    fs_lock();
    fs_entry_t *e = &g_table[idx];
    if (e->used && !e->is_dir) {
        uint64_t keep = (e->size + FS_BLOCK - 1) / FS_BLOCK;
        fs_entry_t old = *e;
        uint64_t seen = 0;
        uint32_t x = 0;
        for (; x < e->extent_count && seen < keep; x++) {
            if (seen + e->extents[x].count > keep) e->extents[x].count = (uint32_t)(keep - seen);
            seen += e->extents[x].count;
        }
        e->extent_count = x;
        for (; x < FS_MAX_EXTENTS; x++) e->extents[x].start = e->extents[x].count = 0;
        if (write_entry(idx) == 0) {
            /* release what the written entry no longer lists */
            uint64_t fb = 0;
            for (uint32_t i = 0; i < old.extent_count; i++)
                for (uint32_t k = 0; k < old.extents[i].count; k++, fb++)
                    if (fb >= keep) bit_clr(old.extents[i].start + k);
        } else *e = old;
    }
    fs_unlock();
}

/* A file that outgrew memory: its contents go into fresh blocks, then its
 * entry (old_idx, or a new one) is switched over and the old blocks released,
 * as a save does. Returns the entry index, or -1 / -2 (disk full). */
int diskfs_direct_create(int old_idx, const char *path, const void *data, uint64_t size)
{
    if (!g_mounted || !persistable(path)) return -1;
    fs_lock();
    int idx = old_idx;
    if (idx < 0 || idx >= g_nent) {
        /* a save that ran just before may have given this file an entry already */
        idx = -1;
        for (int i = 0; i < g_nent && idx < 0; i++) if (g_table[i].used && !strcmp(g_table[i].path, path)) idx = i;
        if (idx < 0) idx = find_free_entry();
    }
    int rc = -1;
    if (idx >= 0) {
        fs_entry_t fresh;
        memset(&fresh, 0, sizeof(fresh));
        fresh.used = 1;
        fresh.mtime = g_table[idx].used ? g_table[idx].mtime : 0;   /* the next sync stores the file's own */
        strncpy(fresh.path, path, sizeof(fresh.path) - 1);
        if (ent_grow(&fresh, (size + FS_BLOCK - 1) / FS_BLOCK) != 0) { free_extents(&fresh); rc = -2; }
        else if (size && ent_io(&fresh, 0, (void *)data, (size_t)size, 1) != 0) free_extents(&fresh);
        else {
            fresh.size = size;
            fs_entry_t old = g_table[idx];
            g_table[idx] = fresh;
            if (write_entry(idx) != 0) { g_table[idx] = old; free_extents(&fresh); }
            else { if (old.used) free_extents(&old); rc = idx; }
        }
    }
    fs_unlock();
    if (rc == -2 && !g_full_reported) { g_full_reported = 1; scheduler_post_event("Disk is full: a file could not be written"); }
    return rc;
}

/* A kept-on-disk file was renamed (or just written): store its entry. */
static int save_direct(int slot, const vfs_slot_info_t *s)
{
    int idx = s->disk_idx;
    if (idx < 0 || idx >= g_nent || !g_table[idx].used) return -2;
    fs_entry_t *e = &g_table[idx];
    if (strcmp(e->path, s->path)) { memset(e->path, 0, sizeof(e->path)); strncpy(e->path, s->path, sizeof(e->path) - 1); }
    e->mtime = s->mtime;
    if (write_entry(idx) != 0) return -2;
    vfs_slot_synced(slot, idx, s->gen);
    return 0;
}

/* ---- Sync ---------------------------------------------------------------- */
static int save_slot(int slot, const vfs_slot_info_t *s)
{
    int idx = s->disk_idx;
    if (idx < 0) {
        idx = find_free_entry();
        if (idx < 0) return -1;
    }

    fs_entry_t fresh;
    memset(&fresh, 0, sizeof(fresh));
    fresh.used = 1;
    fresh.is_dir = (uint32_t)s->is_dir;
    fresh.size = s->is_dir ? 0 : s->size;
    fresh.mtime = s->mtime;
    strncpy(fresh.path, s->path, sizeof(fresh.path) - 1);

    uint32_t blocks = (uint32_t)((fresh.size + FS_BLOCK - 1) / FS_BLOCK);
    if (blocks && alloc_extents(&fresh, blocks) != 0)
        return -1;

    /* 1. data into the new blocks */
    uint64_t off = 0;
    for (uint32_t x = 0; x < fresh.extent_count; x++) {
        for (uint32_t k = 0; k < fresh.extents[x].count; k += 16) {
            uint32_t n = fresh.extents[x].count - k;
            if (n > 16) n = 16;
            memset(g_io, 0, (size_t)n * FS_BLOCK);
            if (vfs_slot_read(slot, off, g_io, (size_t)n * FS_BLOCK, s->gen) < 0 ||
                wr(fresh.extents[x].start + k, n, g_io) != 0) {
                free_extents(&fresh);       /* changed under us, or I/O error */
                return -2;
            }
            off += (uint64_t)n * FS_BLOCK;
        }
    }

    /* 2. switch the entry over, 3. release the old blocks */
    fs_entry_t old = g_table[idx];
    g_table[idx] = fresh;
    if (write_entry(idx) != 0) {
        g_table[idx] = old;
        free_extents(&fresh);
        return -2;
    }
    if (old.used) free_extents(&old);
    vfs_slot_synced(slot, idx, s->gen);
    return 0;
}

/* Write every change to disk. Returns the number of items written. */
int diskfs_sync(void)
{
    if (!g_mounted) return 0;

    fs_lock();
    int changed = 0, idx;
    while (vfs_take_deleted(&idx)) {
        if (idx >= 0 && idx < g_nent && g_table[idx].used) {
            free_extents(&g_table[idx]);
            memset(&g_table[idx], 0, sizeof(g_table[idx]));
            write_entry(idx);
            entry_freed(idx);
            changed++;
        }
    }

    int slots = vfs_slot_max();
    for (int i = 0; i < slots; i++) {
        vfs_slot_info_t s;
        if (vfs_slot_info(i, &s) != 0 || !s.dirty || !persistable(s.path))
            continue;
        int rc = s.direct ? save_direct(i, &s) : save_slot(i, &s);
        if (rc == 0) {
            changed++;
        } else if (rc == -1 && !g_full_reported) {
            g_full_reported = 1;
            scheduler_post_event("Disk is full: recent changes could not be saved");
        }
    }

    if (changed) {
        write_bitmap();
        block_flush(g_dev);
    }
    fs_unlock();
    return changed;
}

/* Installer first-account completion uses a stronger persistence barrier
 * than the desktop's periodic save. First sync all pending VFS changes, flush
 * the device, then verify KryzenFS metadata and every saved persistent file
 * against its in-memory VFS contents. */
int diskfs_sync_verified(void)
{
    if (!g_mounted) return -1;
    diskfs_sync();

    int failed = 0, account_seen = 0, registry_seen = 0;
    fs_lock();
    if (block_flush(g_dev) != 0 || verify_disk_metadata() != 0) failed = 1;

    int slots = vfs_slot_max();
    for (int slot = 0; slot < slots; slot++) {
        vfs_slot_info_t s;
        if (vfs_slot_info(slot, &s) != 0 || !persistable(s.path)) continue;
        int account_file = !strcmp(s.path, "/kryzen/system/users.conf");
        int registry_file = !strcmp(s.path, "/kryzen/system/registry.reg");
        if (account_file) account_seen = 1;
        if (registry_file) registry_seen = 1;
        if (s.dirty) { failed = 1; continue; }
        if (s.disk_idx < 0) {
            if (account_file || registry_file) failed = 1;
            continue;
        }
        if (s.disk_idx >= g_nent) { failed = 1; continue; }
        fs_entry_t *e = &g_table[s.disk_idx];
        if (!e->used || strcmp(e->path, s.path) || e->size != s.size ||
            e->is_dir != (uint32_t)s.is_dir || e->extent_count > FS_MAX_EXTENTS) {
            failed = 1;
            continue;
        }
        if (s.is_dir || !s.size || s.direct) continue;      /* kept on disk: nothing in memory to compare */

        uint64_t left = s.size, offset = 0;
        for (uint32_t x = 0; x < e->extent_count && left; x++) {
            for (uint32_t k = 0; k < e->extents[x].count && left; k += 16) {
                uint32_t blocks = e->extents[x].count - k;
                if (blocks > 16) blocks = 16;
                if (rd(e->extents[x].start + k, blocks, g_io) != 0) {
                    failed = 1;
                    left = 0;
                    break;
                }
                size_t bytes = (size_t)blocks * FS_BLOCK;
                if ((uint64_t)bytes > left) bytes = (size_t)left;
                int got = vfs_slot_read(slot, offset, g_verify, bytes, s.gen);
                if (got < 0 || (size_t)got != bytes || memcmp(g_io, g_verify, bytes) != 0) {
                    failed = 1;
                    left = 0;
                    break;
                }
                offset += bytes;
                left -= bytes;
            }
        }
        if (left) failed = 1;
    }
    if (!account_seen || !registry_seen) failed = 1;
    fs_unlock();
    return failed ? -1 : 0;
}

int diskfs_get_stats(diskfs_stats_t *out)
{
    memset(out, 0, sizeof(*out));
    out->mounted = g_mounted;
    if (!g_mounted) return -1;

    block_info_t info;
    block_get_info(g_dev, &info);
    strncpy(out->device, info.name, sizeof(out->device) - 1);
    strncpy(out->model, info.model, sizeof(out->model) - 1);
    out->total_bytes = g_super.total_blocks * FS_BLOCK;
    out->used_bytes = g_used_blocks * FS_BLOCK;
    for (int i = 0; i < g_nent; i++)
        if (g_table[i].used) out->items++;
    return 0;
}

/* ---- Resize (Disks: Extend / Shrink volume) --------------------------------
 * The JARVIS volume may be a whole disk or a bounded partition range.
 * Growing is limited by the disk and by the space map's capacity (one bit
 * per block in the bitmap blocks reserved at format time); shrinking needs
 * the blocks past the new end to be free. Returns 0, or -1 with the reason. */
uint64_t diskfs_max_blocks(void)
{
    if (!g_mounted) return 0;
    block_info_t info;
    if (block_get_info(g_dev, &info) != 0) return 0;
    uint64_t m = g_limit_blocks;
    if (!m) m = (info.sectors - g_start_sector) / FS_SPB;
    if (m > FS_MAX_BLOCKS) m = FS_MAX_BLOCKS;      /* a bigger space map is made if needed */
    return m;
}

uint64_t diskfs_min_blocks(void)
{
    if (!g_mounted) return 0;
    uint64_t hi = g_super.data_start;
    uint64_t end = g_super.total_blocks;
    while (end > g_super.data_start) {
        uint64_t byte = (end - 1) >> 3;
        int top_bit = (int)((end - 1) & 7);
        uint8_t used = g_bitmap[byte];
        int found = 0;
        for (int bit = top_bit; bit >= 0; bit--) {
            if (used & (1u << bit)) {
                uint64_t candidate = byte * 8 + (uint64_t)bit + 1;
                if (candidate > hi) hi = candidate;
                found = 1;
                break;
            }
        }
        if (found) break;
        end = byte * 8;
    }
    /* keep a margin so the next saves have room (files are rewritten into
     * fresh blocks before the old ones are released) */
    uint64_t margin = g_used_blocks / 4 + 256;
    return hi + margin;
}

/* The volume is growing past what its space map covers: put a big enough
 * map at the start of the new space (free by definition) and point the
 * superblock at it. Written map first, superblock last, so a crash in
 * between leaves the old, still valid layout. Called with the lock held. */
static int grow_space_map(uint64_t new_blocks, char *err, size_t n)
{
    uint64_t old = g_super.total_blocks;
    uint32_t nb = (uint32_t)((new_blocks + FS_BLOCK * 8 - 1) / (FS_BLOCK * 8));
    if (old + nb + 256 > new_blocks) {
        snprintf(err, n, "grow it by at least %u MB at once", (unsigned)((nb + 256) * FS_BLOCK >> 20) + 1);
        return -1;
    }
    for (uint32_t k = 0; k < nb; k++) bit_set((uint32_t)old + k);
    if (wr(old, nb, g_bitmap) != 0) {
        for (uint32_t k = 0; k < nb; k++) bit_clr((uint32_t)old + k);
        snprintf(err, n, "could not write the new space map");
        return -1;
    }
    g_super.bitmap_start = (uint32_t)old;
    g_super.bitmap_blocks = nb;
    g_super.version = FS_VERSION_BMP;
    return 0;
}

int diskfs_resize(uint64_t new_blocks, char *err, size_t n)
{
    if (!g_mounted) { snprintf(err, n, "no JARVIS disk is mounted"); return -1; }
    fs_lock();
    uint64_t maxb = diskfs_max_blocks(), minb = diskfs_min_blocks();
    int rc = -1;
    if (new_blocks > maxb) snprintf(err, n, "the largest possible size is %u MB", (unsigned)(maxb * FS_BLOCK >> 20));
    else if (new_blocks < minb) snprintf(err, n, "files use the disk up to %u MB; the smallest possible size is %u MB",
                                          (unsigned)((minb - g_used_blocks / 4 - 256) * FS_BLOCK >> 20), (unsigned)(minb * FS_BLOCK >> 20));
    else {
        fs_super_t saved = g_super;
        int moved = new_blocks > (uint64_t)g_super.bitmap_blocks * FS_BLOCK * 8;
        if (moved && grow_space_map(new_blocks, err, n) != 0) {
            fs_unlock();
            return -1;
        }
        g_super.total_blocks = new_blocks;
        memset(g_io, 0, FS_BLOCK);
        memcpy(g_io, &g_super, sizeof(g_super));
        if (wr(0, 1, g_io) != 0 || block_flush(g_dev) != 0) {
            if (moved)
                for (uint32_t k = 0; k < g_super.bitmap_blocks; k++) bit_clr(g_super.bitmap_start + k);
            g_super = saved;                        /* the disk still holds the old superblock */
            snprintf(err, n, "could not write the superblock");
        } else {
            rc = 0;
            if (moved)
                terminal_printf("[FS] Space map moved to block %u (%u blocks) to cover the new size\n",
                                (unsigned)g_super.bitmap_start, (unsigned)g_super.bitmap_blocks);
            terminal_printf("[FS] Volume resized from %u MB to %u MB\n", (unsigned)(saved.total_blocks * FS_BLOCK >> 20),
                            (unsigned)(new_blocks * FS_BLOCK >> 20));
        }
    }
    fs_unlock();
    return rc;
}

/* ---- Consistency check ("Check disk") -------------------------------------
 * Runs as its own process so the desktop keeps working. Read-only unless
 * `repair` is set; repairs use the intact copies the VFS holds in memory:
 *   - a file whose entry, blocks or contents are wrong is saved again into
 *     fresh blocks (its memory copy is the one the user sees and edits)
 *   - entries no file refers to are released
 *   - the space map is rewritten from the file table
 * -------------------------------------------------------------------------- */
static diskfs_check_t g_chk;
static int g_chk_surface, g_chk_repair;
static int g_chk_need_save[FS_MAX_FILES], g_chk_referenced[FS_MAX_FILES];
static int32_t g_chk_seen[262144];         /* duplicate-path detection for the expanded file table */
static uint8_t g_chk_owned[FS_MAX_BLOCKS / 8];
static uint8_t g_chk_buf[65536], g_chk_mem[65536];

static void chk_issue(const char *fmt, const char *a, long n)
{
    g_chk.problems++;
    if (g_chk.issue_count >= DISKFS_CHECK_ISSUES) return;
    char *o = g_chk.issue[g_chk.issue_count++];
    /* fmt holds at most one %s and one %ld (kernel snprintf has no widths) */
    snprintf(o, sizeof(g_chk.issue[0]), fmt, a ? a : "", n);
}

static int chk_entry_blocks(const fs_entry_t *e)
{
    uint64_t sum = 0;
    for (uint32_t x = 0; x < e->extent_count && x < FS_MAX_EXTENTS; x++) sum += e->extents[x].count;
    return (int)sum;
}

static void diskfs_check_process(void)
{
    int *need_save = g_chk_need_save, *referenced = g_chk_referenced;
    memset(g_chk_need_save, 0, sizeof(g_chk_need_save));
    memset(g_chk_referenced, 0, sizeof(g_chk_referenced));
    uint64_t total = g_super.total_blocks;

    /* 1. superblock and file table as stored on the disk */
    g_chk.phase = "Reading the file table";
    fs_lock();
    if (rd_sectors(0, FS_SPB, g_chk_buf) != 0) { g_chk.read_errors++; chk_issue("The superblock cannot be read", 0, 0); }
    else if (memcmp(g_chk_buf, &g_super, sizeof(g_super)) != 0) chk_issue("The superblock on disk differs from the one in use", 0, 0);
    /* the table as stored, one block (8 entries) at a time */
    for (int i = 0; i < g_nent; i += 8) {
        if (rd_sectors((uint64_t)entry_block(i) * FS_SPB, FS_SPB, g_chk_buf) != 0) {
            g_chk.read_errors++;
            chk_issue("The file table cannot be read (entry %s%ld)", "#", i);
            continue;
        }
        for (int k = 0; k < 8; k++)
            if (memcmp(g_chk_buf + k * sizeof(fs_entry_t), &g_table[i + k], sizeof(fs_entry_t)) != 0) {
                chk_issue("Entry %s%ld was not written correctly", "#", i + k);
                if (g_table[i + k].used) need_save[i + k] = 1;
            }
    }

    /* 2. every entry: path, size, extents, overlaps */
    memset(g_chk_owned, 0, sizeof(g_chk_owned));
    memset(g_chk_seen, 0, sizeof(g_chk_seen));
    for (uint32_t c = 0; c < g_super.chunk_count; c++)          /* table chunks own their blocks */
        for (uint32_t k = 0; k < FS_CHUNK_BLOCKS; k++)
            g_chk_owned[(g_super.chunk_start[c] + k) / 8] |= (uint8_t)(1u << ((g_super.chunk_start[c] + k) % 8));
    if (g_super.bitmap_start >= g_super.data_start)             /* so does a moved space map */
        for (uint32_t k = 0; k < g_super.bitmap_blocks; k++)
            g_chk_owned[(g_super.bitmap_start + k) / 8] |= (uint8_t)(1u << ((g_super.bitmap_start + k) % 8));
    for (int i = 0; i < g_nent; i++) {
        fs_entry_t *e = &g_table[i];
        if (!e->used) continue;
        if (e->is_dir) g_chk.dirs++; else g_chk.files++;
        if (e->path[0] != '/' || !memchr(e->path, 0, sizeof(e->path))) { chk_issue("Entry #%s%ld has a damaged name", "", i); continue; }
        {   /* duplicates: paths hashed into an open-addressed table */
            uint32_t h = 2166136261u;
            for (const char *q = e->path; *q; q++) h = (h ^ (uint8_t)*q) * 16777619u;
            for (uint32_t k = h & 262143;; k = (k + 1) & 262143) {
                if (!g_chk_seen[k]) { g_chk_seen[k] = i + 1; break; }
                if (!strcmp(g_table[g_chk_seen[k] - 1].path, e->path)) { chk_issue("%s is stored twice (%ld)", e->path, g_chk_seen[k] - 1); need_save[i] = 1; break; }
            }
        }
        if (e->is_dir && (e->size || e->extent_count)) { chk_issue("Folder %s claims data blocks", e->path, 0); need_save[i] = 1; }
        if (e->extent_count > FS_MAX_EXTENTS) { chk_issue("%s has %ld block runs (damaged)", e->path, (long)e->extent_count); need_save[i] = 1; continue; }
        if ((uint64_t)chk_entry_blocks(e) != (e->size + FS_BLOCK - 1) / FS_BLOCK) {
            chk_issue("%s: size and blocks disagree (%ld blocks)", e->path, chk_entry_blocks(e));
            need_save[i] = 1;
        }
        int shared = 0;
        for (uint32_t x = 0; x < e->extent_count; x++) {
            uint64_t st = e->extents[x].start, n = e->extents[x].count;
            if (st < g_super.data_start || st + n > total) { chk_issue("%s points outside the data area (block %ld)", e->path, (long)st); need_save[i] = 1; continue; }
            for (uint64_t b = st; b < st + n; b++) {
                if (g_chk_owned[b / 8] & (1u << (b % 8))) { g_chk.overlaps++; need_save[i] = 1; shared = 1; }
                g_chk_owned[b / 8] |= (uint8_t)(1u << (b % 8));
            }
        }
        if (shared) chk_issue("%s shares blocks with another file", e->path, 0);
    }
    fs_unlock();
    g_chk.progress = 10;

    /* 3. which entries the files in memory refer to */
    int slots = vfs_slot_max();
    for (int s = 0; s < slots; s++) {
        vfs_slot_info_t si;
        if (vfs_slot_info(s, &si) == 0 && si.disk_idx >= 0 && si.disk_idx < g_nent) referenced[si.disk_idx] = 1;
    }
    for (int i = 0; i < g_nent; i++)
        if (g_table[i].used && !referenced[i]) chk_issue("%s is on disk but no longer in use (entry %ld)", g_table[i].path, i);

    /* 4. the space map on disk against the file table */
    g_chk.phase = "Checking the space map";
    uint64_t bm_bytes = (uint64_t)g_super.bitmap_blocks * FS_BLOCK;
    for (uint64_t off = 0; off < bm_bytes; off += sizeof(g_chk_buf)) {
        uint32_t n = (uint32_t)((bm_bytes - off) < sizeof(g_chk_buf) ? (bm_bytes - off) : sizeof(g_chk_buf));
        if (rd_sectors((uint64_t)g_super.bitmap_start * FS_SPB + off / 512, n / 512, g_chk_buf) != 0) { g_chk.read_errors++; break; }
        fs_lock();
        for (uint32_t k = 0; k < n && off + k < sizeof(g_bitmap); k++) {
            uint8_t d = (uint8_t)(g_chk_buf[k] ^ g_bitmap[off + k]);
            while (d) { g_chk.bitmap_diff += d & 1; d >>= 1; }
        }
        fs_unlock();
    }
    /* blocks a file owns must be marked used, or a later save could overwrite them */
    {
        uint64_t unprotected = 0;
        fs_lock();
        for (uint64_t b = g_super.data_start; b < total; b++)
            if ((g_chk_owned[b / 8] & (1u << (b % 8))) && !bit_get((uint32_t)b)) unprotected++;
        fs_unlock();
        if (unprotected) chk_issue("%s%ld blocks in use are marked free", "", (long)unprotected);
    }
    g_chk.progress = 15;

    /* 5. contents: every saved file read back and compared with memory */
    g_chk.phase = "Comparing file contents";
    for (int s = 0; s < slots; s++) {
        vfs_slot_info_t si;
        if (vfs_slot_info(s, &si) != 0 || si.is_dir || si.dirty || si.disk_idx < 0 || si.disk_idx >= g_nent) continue;
        fs_lock();
        fs_entry_t e = g_table[si.disk_idx];
        int bad = 0, changed = 0;
        if (e.used && !need_save[si.disk_idx] && e.size == si.size) {
            uint64_t off = 0;
            for (uint32_t x = 0; x < e.extent_count && !bad && !changed && off < e.size; x++)
                for (uint32_t k = 0; k < e.extents[x].count && off < e.size; k += 16) {
                    uint32_t n = e.extents[x].count - k;
                    if (n > 16) n = 16;
                    if (rd_sectors((uint64_t)(e.extents[x].start + k) * FS_SPB, n * FS_SPB, g_chk_buf) != 0) {
                        g_chk.read_errors++; bad = 1; break;
                    }
                    g_chk.blocks_read += n;
                    size_t want = (size_t)n * FS_BLOCK;
                    if (want > e.size - off) want = (size_t)(e.size - off);
                    int got = vfs_slot_read(s, off, g_chk_mem, want, si.gen);
                    if (got < 0) { changed = 1; break; }        /* edited meanwhile: skip */
                    if ((size_t)got != want || memcmp(g_chk_buf, g_chk_mem, want)) { bad = 1; break; }
                    off += want;
                }
        } else if (e.used && e.size != si.size && !need_save[si.disk_idx]) bad = 1;
        fs_unlock();
        if (bad && !changed) {
            g_chk.content_mismatch++;
            need_save[si.disk_idx] = 1;
            chk_issue("%s on disk differs from the file in use", si.path, 0);
        }
        g_chk.progress = 15 + (int)((long)s * (g_chk_surface ? 35 : 80) / (slots ? slots : 1));
    }

    /* 6. optional surface scan: read every block of the disk */
    if (g_chk_surface) {
        g_chk.phase = "Reading every block";
        for (uint64_t b = 0; b < total; b += 16) {
            uint32_t n = (uint32_t)(total - b < 16 ? total - b : 16);
            if (rd_sectors(b * FS_SPB, n * FS_SPB, g_chk_buf) != 0) {
                g_chk.read_errors++;
                if (g_chk.read_errors <= 3) chk_issue("Unreadable blocks near %s%ld", "block ", (long)b);
            }
            g_chk.blocks_read += n;
            g_chk.progress = 50 + (int)(b * 45 / total);
            if ((b & 1023) == 0) kthread_yield();
        }
    }

    /* 7. repair */
    if (g_chk_repair) {
        g_chk.phase = "Repairing";
        fs_lock();
        for (int i = 0; i < g_nent; i++) {
            if (g_table[i].used && !referenced[i]) {        /* release unused entries */
                free_extents(&g_table[i]);
                memset(&g_table[i], 0, sizeof(g_table[i]));
                entry_freed(i);
                write_entry(i);
                g_chk.repaired++;
            }
        }
        rebuild_bitmap();                                   /* drops blocks of damaged entries too */
        for (int s = 0; s < slots; s++) {
            vfs_slot_info_t si;
            if (vfs_slot_info(s, &si) == 0 && si.disk_idx >= 0 && si.disk_idx < g_nent && need_save[si.disk_idx]) {
                memset(&g_table[si.disk_idx], 0, sizeof(fs_entry_t));      /* forget the bad blocks */
                entry_freed(si.disk_idx);
                rebuild_bitmap();
                if (save_slot(s, &si) == 0) g_chk.repaired++;
            }
        }
        if (write_bitmap() == 0) g_chk.bitmap_diff = 0;
        block_flush(g_dev);
        fs_unlock();
    }

    /* the space map is rebuilt at every start, so a stale one is not a fault */
    if (g_chk.problems == 0 && g_chk.read_errors == 0)
        snprintf(g_chk.summary, sizeof(g_chk.summary), "No problems found.");
    else if (g_chk_repair)
        snprintf(g_chk.summary, sizeof(g_chk.summary), "%d problem(s) found, %d repaired.", g_chk.problems, g_chk.repaired);
    else
        snprintf(g_chk.summary, sizeof(g_chk.summary), "%d problem(s) found. Run the check with Repair to fix them.", g_chk.problems);
    g_chk.progress = 100;
    g_chk.phase = "Finished";
    g_chk.running = 0;
    g_chk.done = 1;
    g_storage_generation++;
    scheduler_post_event("Disk check finished");
    kthread_exit(0);
}

/* Start a check (surface: also read every block; repair: fix what is found).
 * Returns the checker's PID, or 0 if no JARVIS disk or a check is running. */
uint32_t diskfs_check_start(int surface, int repair)
{
    if (!g_mounted || g_chk.running) return 0;
    if (repair) diskfs_sync();                  /* save pending changes first */
    memset(&g_chk, 0, sizeof(g_chk));
    g_chk.running = 1;
    g_chk.surface = surface;
    g_chk.repair = repair;
    g_chk.phase = "Starting";
    g_chk_surface = surface;
    g_chk_repair = repair;
    uint32_t pid = proc_spawn("disk-check", diskfs_check_process, PRIO_USER, 0);
    if (!pid) g_chk.running = 0;
    g_chk.pid = pid;
    return pid;
}

void diskfs_check_status(diskfs_check_t *out) { *out = g_chk; }
