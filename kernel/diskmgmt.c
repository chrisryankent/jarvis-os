/*
 * =============================================================================
 * JARVIS AI OS — Disk management (kernel/diskmgmt.c)
 * Language: C17
 *
 * The operations behind the Disks app, the Terminal's "disk" command and
 * JARVIS's disk_action tool:
 *
 *   info        partition layout (MBR, GPT read-only, or one volume)
 *   init        new, empty MBR partition table (erases the disk)
 *   create      new partition in free space (1 MB aligned), then format
 *   delete      remove a partition
 *   format      FAT32 or FAT16, sized by the volume; label; mounted again
 *   label       rename a FAT volume
 *   extend      grow a partition into the free space after it, and its
 *               file system with it (FAT tables are sized at format time
 *               to cover the whole rest of the disk, so this works on any
 *               volume formatted here)
 *   shrink      shrink a partition when no data lies past the new end
 *   JARVIS disk the system volume can be extended and shrunk (resize);
 *               it cannot be deleted or formatted while the system runs
 *
 * Every operation unmounts the volumes of the disk first and mounts them
 * again afterwards, so no stale view of the disk survives.
 * =============================================================================
 */

#include "kernel.h"
#include <string.h>
#include <stdio.h>

static uint8_t g_s[512];
static const uint8_t g_gpt_esp_type[16] = {
    0x28,0x73,0x2A,0xC1,0x1F,0xF8,0xD2,0x11,
    0xBA,0x4B,0x00,0xA0,0xC9,0x3E,0xC9,0x3B
};
/* BIOS boot partition (21686148-6449-6E6F-744E-656564454649): holds the
 * second stage of the legacy-BIOS boot loader on a GPT disk. */
static const uint8_t g_gpt_bios_boot_type[16] = {
    0x48,0x61,0x68,0x21,0x49,0x64,0x6F,0x6E,
    0x74,0x4E,0x65,0x65,0x64,0x45,0x46,0x49
};

static uint16_t le16(const uint8_t *p) { return (uint16_t)(p[0] | (p[1] << 8)); }
static uint32_t le32(const uint8_t *p) { return (uint32_t)p[0] | ((uint32_t)p[1] << 8) | ((uint32_t)p[2] << 16) | ((uint32_t)p[3] << 24); }
static void put16(uint8_t *p, uint16_t v) { p[0] = (uint8_t)v; p[1] = (uint8_t)(v >> 8); }
static void put32(uint8_t *p, uint32_t v) { p[0] = (uint8_t)v; p[1] = (uint8_t)(v >> 8); p[2] = (uint8_t)(v >> 16); p[3] = (uint8_t)(v >> 24); }
static void put64(uint8_t *p, uint64_t v) { put32(p, (uint32_t)v); put32(p + 4, (uint32_t)(v >> 32)); }
static uint64_t le64(const uint8_t *p) { return (uint64_t)le32(p) | ((uint64_t)le32(p + 4) << 32); }

static uint32_t dm_crc32(const uint8_t *p, size_t n)
{
    uint32_t crc = 0xFFFFFFFFu;
    while (n--) {
        crc ^= *p++;
        for (int i = 0; i < 8; i++)
            crc = (crc >> 1) ^ (0xEDB88320u & (uint32_t)-(int32_t)(crc & 1));
    }
    return ~crc;
}

static const char *mbr_type_name(uint8_t t)
{
    switch (t) {
    case 0x01: return "FAT12";
    case 0x04: case 0x06: case 0x0E: return "FAT16";
    case 0x0B: case 0x0C: return "FAT32";
    case 0x07: return "NTFS/exFAT";
    case 0x05: case 0x0F: return "Extended";
    case 0x82: return "Linux swap";
    case 0x83: return "Linux";
    case 0xEE: return "GPT";
    case 0xEF: return "EFI system";
    default:   return "Other";
    }
}

/* What the boot sector at lba holds. */
static void probe_fs(int dev, uint64_t lba, char *fs, size_t n, char *label, size_t ln)
{
    snprintf(fs, n, "Unformatted");
    if (label) label[0] = 0;
    if (block_read(dev, lba, 1, g_s) != 0) { snprintf(fs, n, "Unreadable"); return; }
    if (!memcmp(g_s, "JARVISFS", 8)) { snprintf(fs, n, "JARVISFS"); return; }
    if (!memcmp(g_s + 3, "NTFS", 4)) { snprintf(fs, n, "NTFS"); return; }
    if (!memcmp(g_s + 3, "EXFAT", 5)) { snprintf(fs, n, "exFAT"); return; }
    if (g_s[510] == 0x55 && g_s[511] == 0xAA && le16(g_s + 11) == 512 && g_s[13] && g_s[16]) {
        int fat32 = le16(g_s + 22) == 0;
        snprintf(fs, n, "%s", fat32 ? "FAT32" : "FAT16");
        if (label) {
            const uint8_t *l = g_s + (fat32 ? 71 : 43);
            int k = 0;
            for (; k < 11 && k < (int)ln - 1; k++) label[k] = (char)l[k];
            label[k] = 0;
            while (k > 0 && (label[k - 1] == ' ' || !label[k - 1])) label[--k] = 0;
            if (!strcmp(label, "NO NAME")) label[0] = 0;
        }
        return;
    }
    int blank = 1;
    for (int i = 0; i < 512; i++) if (g_s[i]) { blank = 0; break; }
    if (!blank) snprintf(fs, n, "Unknown");
}

int dm_disk_info(int dev, dm_disk_t *d)
{
    memset(d, 0, sizeof(*d));
    block_info_t info;
    if (block_get_info(dev, &info) != 0) return -1;
    d->dev = dev;
    snprintf(d->name, sizeof(d->name), "%s", info.name);
    snprintf(d->model, sizeof(d->model), "%s", info.model);
    d->sectors = info.sectors;
    d->system = dev == diskfs_device();
    d->removable = !strncmp(info.name, "usb", 3);

    static uint8_t mbr[512];
    if (block_read(dev, 0, 1, mbr) != 0) { d->scheme = DM_UNREADABLE; return 0; }
    if (!memcmp(mbr, "JARVISFS", 8)) {
        d->scheme = DM_WHOLE;
        dm_part_t *p = &d->parts[d->nparts++];
        p->num = 0;
        p->start = 0;
        p->sectors = diskfs_max_blocks() ? 0 : 0;
        diskfs_stats_t st;
        if (diskfs_get_stats(&st) == 0) p->sectors = st.total_bytes / 512;
        else p->sectors = info.sectors;
        snprintf(p->fs, sizeof(p->fs), "JARVISFS");
        snprintf(p->label, sizeof(p->label), "Local Disk");
        snprintf(p->mount, sizeof(p->mount), "/kryzen");
        return 0;
    }
    char fs[16], label[16];
    probe_fs(dev, 0, fs, sizeof(fs), label, sizeof(label));
    if (!strncmp(fs, "FAT", 3)) {                           /* one volume, no partition table */
        d->scheme = DM_WHOLE;
        dm_part_t *p = &d->parts[d->nparts++];
        p->num = 0;
        p->start = 0;
        p->sectors = le16(g_s + 19) ? le16(g_s + 19) : le32(g_s + 32);
        snprintf(p->fs, sizeof(p->fs), "%s", fs);
        snprintf(p->label, sizeof(p->label), "%s", label);
        snprintf(p->mount, sizeof(p->mount), "%s", fatfs_mount_of(dev, 0));
        return 0;
    }
    if (mbr[510] != 0x55 || mbr[511] != 0xAA) { d->scheme = DM_EMPTY; return 0; }
    if (mbr[446 + 4] == 0xEE) {                             /* protective MBR: GPT */
        d->scheme = DM_GPT;
        static uint8_t hdr[512], table[128 * 512];
        if (block_read(dev, 1, 1, hdr) != 0 || memcmp(hdr, "EFI PART", 8)) return 0;
        uint32_t hsize = le32(hdr + 12), hcrc = le32(hdr + 16);
        if (hsize < 92 || hsize > 512 || le64(hdr + 24) != 1) { d->scheme = DM_UNREADABLE; return 0; }
        put32(hdr + 16, 0);
        uint32_t got_hcrc = dm_crc32(hdr, hsize);
        put32(hdr + 16, hcrc);
        if (got_hcrc != hcrc) { d->scheme = DM_UNREADABLE; return 0; }

        uint64_t lba = le64(hdr + 72);
        uint32_t count = le32(hdr + 80), esz = le32(hdr + 84);
        uint64_t first_usable = le64(hdr + 40), last_usable = le64(hdr + 48);
        if (!count || count > 128 || esz < 128 || esz > 512 ||
            first_usable > last_usable || last_usable >= info.sectors) {
            d->scheme = DM_UNREADABLE;
            return 0;
        }
        d->first_usable = first_usable;
        d->last_usable = last_usable;
        uint64_t table_bytes = (uint64_t)count * esz;
        uint32_t table_sectors = (uint32_t)((table_bytes + 511) / 512);
        if (lba >= info.sectors || table_sectors > info.sectors - lba ||
            block_read(dev, lba, table_sectors, table) != 0 ||
            dm_crc32(table, (size_t)table_bytes) != le32(hdr + 88)) {
            d->scheme = DM_UNREADABLE;
            return 0;
        }
        for (uint32_t i = 0; i < count && d->nparts < DM_MAX_PARTS; i++) {
            const uint8_t *e = table + i * esz;
            int empty = 1;
            for (int k = 0; k < 16; k++) if (e[k]) empty = 0;
            if (empty) continue;
            dm_part_t *p = &d->parts[d->nparts++];
            p->num = (int)i + 1;
            p->efi_system = memcmp(e, g_gpt_esp_type, sizeof(g_gpt_esp_type)) == 0;
            p->start = le64(e + 32);
            uint64_t end = le64(e + 40);
            if (end < p->start || p->start < first_usable || end > last_usable) {
                d->nparts--;
                continue;
            }
            p->sectors = end - p->start + 1;
            if (!memcmp(e, g_gpt_bios_boot_type, 16)) {
                snprintf(p->fs, sizeof(p->fs), "BIOS boot");
                snprintf(p->label, sizeof(p->label), "KRYZEN BIOS");
                continue;
            }
            probe_fs(dev, p->start, p->fs, sizeof(p->fs), p->label, sizeof(p->label));
            snprintf(p->mount, sizeof(p->mount), "%s", fatfs_mount_of(dev, p->num));
        }
        for (int a = 1; a < d->nparts; a++) {
            dm_part_t t = d->parts[a];
            int b = a - 1;
            while (b >= 0 && d->parts[b].start > t.start) { d->parts[b + 1] = d->parts[b]; b--; }
            d->parts[b + 1] = t;
        }
        return 0;
    }
    d->scheme = DM_MBR;
    for (int i = 0; i < 4; i++) {
        const uint8_t *e = mbr + 446 + i * 16;
        if (!e[4] || !le32(e + 12)) continue;
        dm_part_t *p = &d->parts[d->nparts++];
        p->num = i + 1;
        p->type = e[4];
        p->bootable = e[0] == 0x80;
        p->start = le32(e + 8);
        p->sectors = le32(e + 12);
        probe_fs(dev, p->start, p->fs, sizeof(p->fs), p->label, sizeof(p->label));
        if (!strcmp(p->fs, "Unformatted") && e[4] != 0x0C && e[4] != 0x0E) snprintf(p->fs, sizeof(p->fs), "%s", mbr_type_name(e[4]));
        snprintf(p->mount, sizeof(p->mount), "%s", fatfs_mount_of(dev, p->num));
    }
    /* sort by start */
    for (int a = 1; a < d->nparts; a++) {
        dm_part_t t = d->parts[a];
        int b = a - 1;
        while (b >= 0 && d->parts[b].start > t.start) { d->parts[b + 1] = d->parts[b]; b--; }
        d->parts[b + 1] = t;
    }
    return 0;
}

/* Free space after a partition (or the largest gap if num < 0). */
static uint64_t free_after(const dm_disk_t *d, uint64_t from)
{
    uint64_t next = d->sectors;
    for (int i = 0; i < d->nparts; i++)
        if (d->parts[i].start >= from && d->parts[i].start < next) next = d->parts[i].start;
    return next > from ? next - from : 0;
}

static dm_part_t *find_part(dm_disk_t *d, int num)
{
    for (int i = 0; i < d->nparts; i++) if (d->parts[i].num == num) return &d->parts[i];
    return NULL;
}

static int check_dev(int dev, char *err, size_t n, int allow_system)
{
    block_info_t info;
    if (!user_is_admin()) { snprintf(err, n, "changing disks needs an administrator"); return -1; }
    if (block_get_info(dev, &info) != 0) { snprintf(err, n, "there is no disk %d", dev); return -1; }
    if (!allow_system && dev == diskfs_device()) {
        snprintf(err, n, "%s is the system disk; Kryzen OS is running from it", info.name);
        return -1;
    }
    return 0;
}

static void remount(int dev)
{
    block_flush(dev);
    fatfs_mount_dev(dev);
    g_storage_generation++;
}

static int write_mbr_entry(int dev, int slot, uint8_t type, uint32_t start, uint32_t count)
{
    static uint8_t mbr[512];
    if (block_read(dev, 0, 1, mbr) != 0) return -1;
    uint8_t *e = mbr + 446 + slot * 16;
    memset(e, 0, 16);
    if (count) {
        e[0] = 0;
        e[1] = 0xFE; e[2] = 0xFF; e[3] = 0xFF;              /* CHS: use LBA */
        e[4] = type;
        e[5] = 0xFE; e[6] = 0xFF; e[7] = 0xFF;
        put32(e + 8, start);
        put32(e + 12, count);
    }
    mbr[510] = 0x55; mbr[511] = 0xAA;
    return block_write(dev, 0, 1, mbr);
}

int dm_init_mbr(int dev, char *err, size_t n)
{
    if (check_dev(dev, err, n, 0)) return -1;
    fatfs_unmount_dev(dev);
    static uint8_t mbr[512];
    memset(mbr, 0, sizeof(mbr));
    uint32_t sig = (uint32_t)(sys_unix_time() ^ 0x4A415256u);
    put32(mbr + 440, sig);
    mbr[510] = 0x55; mbr[511] = 0xAA;
    int rc = block_write(dev, 0, 1, mbr);
    /* clear the next sectors too: an old GPT header or boot sector must not linger */
    memset(mbr, 0, sizeof(mbr));
    for (int s = 1; s < 64 && !rc; s++) rc = block_write(dev, (uint64_t)s, 1, mbr);
    remount(dev);
    if (rc) snprintf(err, n, "the disk did not accept the write");
    else terminal_printf("[DISK] disk %d: new MBR partition table\n", dev);
    return rc ? -1 : 0;
}

/* ---- FAT formatting -------------------------------------------------------- */
static int zero_sectors(int dev, uint64_t lba, uint64_t count)
{
    static uint8_t z[32768];
    memset(z, 0, sizeof(z));
    while (count) {
        uint32_t k = count > 64 ? 64 : (uint32_t)count;
        if (block_write(dev, lba, k, z) != 0) return -1;
        lba += k;
        count -= k;
    }
    return 0;
}

/* Formats [start, start+sectors) as FAT. max_sectors sizes the FAT tables
 * so the volume can later be extended up to that size. */
static int format_fat(int dev, uint64_t start, uint64_t sectors, uint64_t max_sectors, const char *want, const char *label, char *err, size_t n)
{
    if (max_sectors < sectors) max_sectors = sectors;
    if (sectors > 0xFFFFFFFFull) { snprintf(err, n, "volumes over 2 TB are not supported"); return -1; }
    if (max_sectors > 0xFFFFFFFFull) max_sectors = 0xFFFFFFFFull;
    int fat32;
    if (!strcmp(want, "fat16")) fat32 = 0;
    else if (!strcmp(want, "fat32")) fat32 = 1;
    else fat32 = sectors >= 128 * 2048;                     /* auto: FAT32 from 128 MB */
    uint32_t spc;
    uint64_t mb = sectors / 2048;
    if (fat32) spc = mb < 260 ? 1 : mb <= 8192 ? 8 : mb <= 16384 ? 16 : mb <= 32768 ? 32 : 64;
    else {
        spc = 1;
        while (spc < 128 && sectors / spc > 65000) spc <<= 1;
    }
    uint32_t reserved = fat32 ? 32 : 4, nfats = 2, root_secs = fat32 ? 0 : 32;
    /* FAT size for the largest size this volume may grow to */
    uint64_t fatsz = 1;
    for (int it = 0; it < 32; it++) {
        uint64_t data = max_sectors - reserved - nfats * fatsz - root_secs;
        uint64_t clusters = data / spc;
        uint64_t need = ((clusters + 2) * (fat32 ? 4 : 2) + 511) / 512;
        if (need == fatsz) break;
        fatsz = need;
    }
    if (reserved + nfats * fatsz + root_secs >= sectors) { snprintf(err, n, "the volume is too small"); return -1; }
    uint64_t clusters = (sectors - reserved - nfats * fatsz - root_secs) / spc;
    if (fat32 && clusters < 65525) {
        if (!strcmp(want, "fat32")) { snprintf(err, n, "FAT32 needs a volume of at least 33 MB here; use fat16"); return -1; }
        return format_fat(dev, start, sectors, max_sectors, "fat16", label, err, n);
    }
    if (!fat32 && (clusters < 4085 || clusters > 65524)) {
        if (clusters > 65524 && strcmp(want, "fat16")) return format_fat(dev, start, sectors, max_sectors, "fat32", label, err, n);
        snprintf(err, n, clusters < 4085 ? "the volume is too small for FAT16 (at least 2 MB)" : "the volume is too big for FAT16; use fat32");
        return -1;
    }
    if (!fat32 && fatsz > 0xFFFF) fatsz = 0xFFFF;

    char lab[12];
    memset(lab, ' ', 11);
    lab[11] = 0;
    const char *src = label && *label ? label : "NO NAME";
    for (int i = 0; i < 11 && src[i]; i++) {
        char c = src[i];
        if (c >= 'a' && c <= 'z') c = (char)(c - 32);
        lab[i] = (c < 32 || strchr("\"*+,./:;<=>?[\\]|", c)) ? '_' : c;
    }

    /* boot sector */
    static uint8_t b[512];
    memset(b, 0, sizeof(b));
    b[0] = 0xEB; b[1] = fat32 ? 0x58 : 0x3C; b[2] = 0x90;
    memcpy(b + 3, "JARVISOS", 8);
    put16(b + 11, 512);
    b[13] = (uint8_t)spc;
    put16(b + 14, (uint16_t)reserved);
    b[16] = (uint8_t)nfats;
    put16(b + 17, fat32 ? 0 : 512);
    if (!fat32 && sectors < 65536) put16(b + 19, (uint16_t)sectors); else put32(b + 32, (uint32_t)sectors);
    b[21] = 0xF8;
    put16(b + 24, 63);
    put16(b + 26, 255);
    put32(b + 28, (uint32_t)start);
    uint32_t serial = (uint32_t)(sys_unix_time() * 2654435761u);
    if (fat32) {
        put32(b + 36, (uint32_t)fatsz);
        put32(b + 44, 2);                                   /* root directory cluster */
        put16(b + 48, 1);                                   /* FSInfo */
        put16(b + 50, 6);                                   /* backup boot sector */
        b[64] = 0x80; b[66] = 0x29;
        put32(b + 67, serial);
        memcpy(b + 71, lab, 11);
        memcpy(b + 82, "FAT32   ", 8);
    } else {
        put16(b + 22, (uint16_t)fatsz);
        b[36] = 0x80; b[38] = 0x29;
        put32(b + 39, serial);
        memcpy(b + 43, lab, 11);
        memcpy(b + 54, "FAT16   ", 8);
    }
    b[510] = 0x55; b[511] = 0xAA;

    /* metadata area: reserved sectors, both FATs, the root directory */
    uint64_t meta = reserved + nfats * fatsz + root_secs + (fat32 ? spc : 0);
    if (zero_sectors(dev, start, meta) != 0) { snprintf(err, n, "the disk did not accept the write"); return -1; }
    if (block_write(dev, start, 1, b) != 0) { snprintf(err, n, "could not write the boot sector"); return -1; }
    if (fat32) {
        if (block_write(dev, start + 6, 1, b) != 0) { snprintf(err, n, "could not write the FAT32 backup boot sector"); return -1; }
        static uint8_t fsi[512];
        memset(fsi, 0, sizeof(fsi));
        put32(fsi, 0x41615252);
        put32(fsi + 484, 0x61417272);
        put32(fsi + 488, (uint32_t)clusters - 1);           /* the root uses one */
        put32(fsi + 492, 3);
        put32(fsi + 508, 0xAA550000);
        if (block_write(dev, start + 1, 1, fsi) != 0 || block_write(dev, start + 7, 1, fsi) != 0) {
            snprintf(err, n, "could not write FAT32 free-space metadata");
            return -1;
        }
    }
    /* first FAT entries, in each copy */
    static uint8_t f[512];
    memset(f, 0, sizeof(f));
    if (fat32) { put32(f, 0x0FFFFFF8); put32(f + 4, 0x0FFFFFFF); put32(f + 8, 0x0FFFFFFF); }
    else { put16(f, 0xFFF8); put16(f + 2, 0xFFFF); }
    for (uint32_t k = 0; k < nfats; k++)
        if (block_write(dev, start + reserved + k * fatsz, 1, f) != 0) {
            snprintf(err, n, "could not initialize the FAT tables");
            return -1;
        }
    /* volume label entry in the root directory */
    if (label && *label) {
        static uint8_t r[512];
        memset(r, 0, sizeof(r));
        memcpy(r, lab, 11);
        r[11] = 0x08;
        uint64_t root = start + reserved + nfats * fatsz;
        if (block_write(dev, root, 1, r) != 0) { snprintf(err, n, "could not write the volume label"); return -1; }
    }
    if (block_flush(dev) != 0) { snprintf(err, n, "could not flush the formatted volume"); return -1; }
    terminal_printf("[DISK] disk %d: formatted %u MB at sector %u as %s (%u clusters of %u KB)\n", dev,
                    (unsigned)(sectors / 2048), (unsigned)start, fat32 ? "FAT32" : "FAT16", (unsigned)clusters, (unsigned)(spc / 2));
    return 0;
}

/* ---- GPT installer layout -------------------------------------------------
 * The first native installation layout is UEFI/GPT: one FAT32 EFI System
 * Partition, followed by one Kryzen data partition. The caller must already
 * have shown the selected disk and obtained explicit erase confirmation.
 */
#define GPT_ENTRY_COUNT 128
#define GPT_ENTRY_SIZE  128
#define GPT_TABLE_SECTORS (GPT_ENTRY_COUNT * GPT_ENTRY_SIZE / 512)

static uint8_t g_gpt_entries[GPT_TABLE_SECTORS * 512];
static uint8_t g_gpt_header[512];
static uint8_t g_gpt_verify[GPT_TABLE_SECTORS * 512];
#define GPT_EDIT_MAX_BYTES (128u * 512u)
static uint8_t g_gpt_edit_entries[GPT_EDIT_MAX_BYTES];
static uint8_t g_gpt_edit_verify[GPT_EDIT_MAX_BYTES];

typedef struct {
    uint8_t primary[512], backup[512];
    uint32_t count, entry_size, table_sectors;
    uint64_t primary_table, backup_table, first_usable, last_usable;
    size_t table_bytes;
} dm_gpt_edit_t;

static void dm_make_guid(uint8_t out[16], uint64_t seed, uint32_t salt)
{
    uint64_t x = seed ^ ((uint64_t)salt << 32) ^ 0x9E3779B97F4A7C15ull;
    if (!x) x = 0xD1B54A32D192ED03ull;
    for (int i = 0; i < 16; i++) {
        x ^= x >> 12;
        x ^= x << 25;
        x ^= x >> 27;
        out[i] = (uint8_t)((x * 0x2545F4914F6CDD1Dull) >> 56);
    }
    out[7] = (uint8_t)((out[7] & 0x0F) | 0x40); /* RFC 4122 version 4 */
    out[8] = (uint8_t)((out[8] & 0x3F) | 0x80);
}

static void dm_gpt_name(uint8_t *entry, const char *name)
{
    for (int i = 0; i < 36 && name[i]; i++) {
        entry[56 + i * 2] = (uint8_t)name[i];
        entry[57 + i * 2] = 0;
    }
}

static void dm_gpt_header(uint8_t out[512], uint64_t current, uint64_t backup,
                          uint64_t first, uint64_t last, uint64_t table_lba,
                          uint32_t table_crc, const uint8_t disk_guid[16])
{
    memset(out, 0, 512);
    memcpy(out, "EFI PART", 8);
    put32(out + 8, 0x00010000);
    put32(out + 12, 92);
    put64(out + 24, current);
    put64(out + 32, backup);
    put64(out + 40, first);
    put64(out + 48, last);
    memcpy(out + 56, disk_guid, 16);
    put64(out + 72, table_lba);
    put32(out + 80, GPT_ENTRY_COUNT);
    put32(out + 84, GPT_ENTRY_SIZE);
    put32(out + 88, table_crc);
    put32(out + 16, dm_crc32(out, 92));
}

static int dm_gpt_header_valid(int dev, uint64_t lba)
{
    uint8_t hdr[512];
    if (block_read(dev, lba, 1, hdr) != 0 || memcmp(hdr, "EFI PART", 8) ||
        le32(hdr + 12) != 92 || le64(hdr + 24) != lba)
        return 0;
    uint32_t want = le32(hdr + 16);
    put32(hdr + 16, 0);
    return dm_crc32(hdr, 92) == want;
}

static int dm_gpt_header_check(uint8_t hdr[512], uint64_t lba)
{
    if (memcmp(hdr, "EFI PART", 8)) return 0;
    uint32_t size = le32(hdr + 12), want = le32(hdr + 16);
    if (size < 92 || size > 512) return 0;
    put32(hdr + 16, 0);
    uint32_t got = dm_crc32(hdr, size);
    put32(hdr + 16, want);
    return got == want && le64(hdr + 24) == lba;
}

/* Load both copies and reject unsupported layouts before changing anything.
 * The partition manager edits standard 128-byte GPT entries and keeps both
 * copies synchronized with valid table and header CRCs. */
static int dm_gpt_edit_load(int dev, dm_gpt_edit_t *g, uint64_t *disk_sectors,
                            char *err, size_t n)
{
    block_info_t info;
    memset(g, 0, sizeof(*g));
    if (block_get_info(dev, &info) != 0 || info.sectors < GPT_TABLE_SECTORS + 4096 ||
        block_read(dev, 1, 1, g->primary) != 0 ||
        block_read(dev, info.sectors - 1, 1, g->backup) != 0 ||
        !dm_gpt_header_check(g->primary, 1) ||
        !dm_gpt_header_check(g->backup, info.sectors - 1)) {
        snprintf(err, n, "the primary or backup GPT header is unreadable or has a bad checksum");
        return -1;
    }
    uint32_t pc = le32(g->primary + 80), ps = le32(g->primary + 84);
    uint32_t bc = le32(g->backup + 80), bs = le32(g->backup + 84);
    uint64_t first = le64(g->primary + 40), last = le64(g->primary + 48);
    uint64_t sectors = info.sectors;
    g->count = pc;
    g->entry_size = ps;
    g->table_bytes = (size_t)pc * ps;
    g->table_sectors = (uint32_t)((g->table_bytes + 511) / 512);
    g->primary_table = le64(g->primary + 72);
    g->backup_table = le64(g->backup + 72);
    g->first_usable = first;
    g->last_usable = last;
    if (!pc || pc > 128 || ps != 128 || pc != bc || ps != bs ||
        g->table_bytes > GPT_EDIT_MAX_BYTES || first > last || last >= sectors ||
        le64(g->primary + 32) != sectors - 1 || le64(g->backup + 32) != 1 ||
        memcmp(g->primary + 56, g->backup + 56, 16) ||
        g->primary_table < 2 || g->primary_table + g->table_sectors > first ||
        g->backup_table + g->table_sectors > sectors - 1 || g->backup_table <= last) {
        snprintf(err, n, "this GPT layout is not supported for editing (standard 128-byte entries are required)");
        return -1;
    }
    if (block_read(dev, g->primary_table, g->table_sectors, g_gpt_edit_entries) != 0 ||
        dm_crc32(g_gpt_edit_entries, g->table_bytes) != le32(g->primary + 88) ||
        block_read(dev, g->backup_table, g->table_sectors, g_gpt_edit_verify) != 0 ||
        dm_crc32(g_gpt_edit_verify, g->table_bytes) != le32(g->backup + 88) ||
        memcmp(g_gpt_edit_entries, g_gpt_edit_verify, g->table_bytes)) {
        snprintf(err, n, "the primary and backup GPT partition tables do not match or failed their checksums");
        return -1;
    }
    if (disk_sectors) *disk_sectors = sectors;
    return 0;
}

static void dm_gpt_header_update_crc(uint8_t hdr[512])
{
    uint32_t size = le32(hdr + 12);
    put32(hdr + 16, 0);
    put32(hdr + 16, dm_crc32(hdr, size));
}

static int dm_gpt_edit_commit(int dev, dm_gpt_edit_t *g, char *err, size_t n)
{
    uint32_t table_crc = dm_crc32(g_gpt_edit_entries, g->table_bytes);
    put32(g->primary + 88, table_crc);
    put32(g->backup + 88, table_crc);
    dm_gpt_header_update_crc(g->primary);
    dm_gpt_header_update_crc(g->backup);

    /* Keep the valid primary copy until the backup is durable. A failure is
     * reported before the primary is changed, allowing the next open to use
     * its previously valid metadata. */
    int rc = block_write(dev, g->backup_table, g->table_sectors, g_gpt_edit_entries);
    if (!rc) rc = block_write(dev, le64(g->backup + 24), 1, g->backup);
    if (!rc) block_flush(dev);
    if (!rc) rc = block_write(dev, g->primary_table, g->table_sectors, g_gpt_edit_entries);
    if (!rc) rc = block_write(dev, le64(g->primary + 24), 1, g->primary);
    if (!rc) block_flush(dev);
    if (!rc && (block_read(dev, g->primary_table, g->table_sectors, g_gpt_edit_verify) != 0 ||
                dm_crc32(g_gpt_edit_verify, g->table_bytes) != table_crc ||
                block_read(dev, g->backup_table, g->table_sectors, g_gpt_edit_verify) != 0 ||
                dm_crc32(g_gpt_edit_verify, g->table_bytes) != table_crc ||
                block_read(dev, 1, 1, g_gpt_edit_verify) != 0 ||
                !dm_gpt_header_check(g_gpt_edit_verify, 1) ||
                block_read(dev, le64(g->backup + 24), 1, g_gpt_edit_verify) != 0 ||
                !dm_gpt_header_check(g_gpt_edit_verify, le64(g->backup + 24)))) rc = -1;
    if (rc) snprintf(err, n, "the GPT update failed or could not be verified; check both partition-table copies");
    return rc ? -1 : 0;
}

static int dm_gpt_empty_entry(const uint8_t *e)
{
    for (int i = 0; i < 16; i++) if (e[i]) return 0;
    return 1;
}

static const uint8_t g_gpt_basic_data_type[16] = {
    0xA2,0xA0,0xD0,0xEB,0xE5,0xB9,0x33,0x44,
    0x87,0xC0,0x68,0xB6,0xB7,0x26,0x99,0xC7
};

int dm_init_gpt(int dev, char *err, size_t n)
{
    if (check_dev(dev, err, n, 0)) return -1;
    block_info_t info;
    if (block_get_info(dev, &info) != 0 || info.sectors < GPT_TABLE_SECTORS + 4096) {
        snprintf(err, n, "the disk is too small or unreadable for GPT");
        return -1;
    }
    fatfs_unmount_dev(dev);
    memset(g_gpt_entries, 0, sizeof(g_gpt_entries));
    uint8_t guid[16], primary[512], backup[512], mbr[512];
    dm_make_guid(guid, sys_unix_time() ^ info.sectors, (uint32_t)dev);
    uint64_t backup_table = info.sectors - GPT_TABLE_SECTORS - 1;
    uint64_t first = GPT_TABLE_SECTORS + 2, last = backup_table - 1;
    uint32_t table_crc = dm_crc32(g_gpt_entries, sizeof(g_gpt_entries));
    dm_gpt_header(primary, 1, info.sectors - 1, first, last, 2, table_crc, guid);
    dm_gpt_header(backup, info.sectors - 1, 1, first, last, backup_table, table_crc, guid);
    int rc = block_write(dev, backup_table, GPT_TABLE_SECTORS, g_gpt_entries);
    if (!rc) rc = block_write(dev, info.sectors - 1, 1, backup);
    if (!rc) rc = block_write(dev, 2, GPT_TABLE_SECTORS, g_gpt_entries);
    if (!rc) rc = block_write(dev, 1, 1, primary);
    memset(mbr, 0, sizeof(mbr));
    if (!rc && block_read(dev, 0, 1, mbr) != 0) rc = -1;
    if (!rc) {
        memset(mbr + 446, 0, 64);
        uint8_t *e = mbr + 446;
        e[1] = 0xFE; e[2] = 0xFF; e[3] = 0xFF;
        e[4] = 0xEE;
        e[5] = 0xFE; e[6] = 0xFF; e[7] = 0xFF;
        put32(e + 8, 1);
        put32(e + 12, info.sectors - 1 > 0xFFFFFFFFull ? 0xFFFFFFFFu : (uint32_t)(info.sectors - 1));
        mbr[510] = 0x55; mbr[511] = 0xAA;
        rc = block_write(dev, 0, 1, mbr);
    }
    block_flush(dev);
    if (!rc) {
        dm_gpt_edit_t g;
        char verify[120];
        if (dm_gpt_edit_load(dev, &g, NULL, verify, sizeof(verify)) != 0)
            rc = -1;
    }
    remount(dev);
    if (rc) snprintf(err, n, "the GPT partition table could not be created and verified");
    else terminal_printf("[DISK] disk %d: initialized with an empty GPT partition table\n", dev);
    return rc ? -1 : 0;
}

int dm_create_gpt_layout(int dev, uint64_t efi_size_mb,
                         uint64_t *bios_start, uint64_t *bios_sectors,
                         uint64_t *efi_start, uint64_t *efi_sectors,
                         uint64_t *data_start, uint64_t *data_sectors,
                         int *efi_partition_num,
                         char *err, size_t n)
{
    if (check_dev(dev, err, n, 0)) return -1;
    block_info_t info;
    if (block_get_info(dev, &info) != 0 || info.sectors < 1282ull * 2048ull) {
        snprintf(err, n, "the selected disk is too small for a Kryzen installation");
        return -1;
    }
    if (efi_size_mb < 256 || efi_size_mb > 8192) efi_size_mb = 2048;
    /* 1 MiB BIOS boot partition first, so the same disk starts on legacy
     * BIOS firmware as well as on UEFI. */
    uint64_t bs = 2048, bn = 2048;
    uint64_t es = bs + bn;
    uint64_t en = efi_size_mb * 2048;
    uint64_t ds = (es + en + 2047) & ~2047ull;
    uint64_t last_usable = info.sectors - GPT_TABLE_SECTORS - 2;
    if (ds >= last_usable || last_usable - ds < 2048ull * 1024ull - 1) {
        snprintf(err, n, "the disk needs room for the EFI partition and at least 1 GB of Kryzen data");
        return -1;
    }

    fatfs_unmount_dev(dev);
    memset(g_gpt_entries, 0, sizeof(g_gpt_entries));
    static const uint8_t esp_type[16] = {
        0x28,0x73,0x2A,0xC1,0x1F,0xF8,0xD2,0x11,
        0xBA,0x4B,0x00,0xA0,0xC9,0x3E,0xC9,0x3B
    };
    static const uint8_t data_type[16] = {
        0xA2,0xA0,0xD0,0xEB,0xE5,0xB9,0x33,0x44,
        0x87,0xC0,0x68,0xB6,0xB7,0x26,0x99,0xC7
    };
    uint32_t tsc_lo, tsc_hi;
    __asm__ volatile ("rdtsc" : "=a"(tsc_lo), "=d"(tsc_hi));
    uint64_t seed = ((uint64_t)tsc_hi << 32) | tsc_lo;
    seed ^= sys_unix_time() ^ ((uint64_t)dev << 48);
    uint8_t disk_guid[16], unique[16];
    dm_make_guid(disk_guid, seed, 0);

    uint8_t *e = g_gpt_entries;
    memcpy(e, g_gpt_bios_boot_type, 16);
    dm_make_guid(unique, seed, 3); memcpy(e + 16, unique, 16);
    put64(e + 32, bs); put64(e + 40, bs + bn - 1);
    dm_gpt_name(e, "KRYZEN BIOS");

    e += GPT_ENTRY_SIZE;
    memcpy(e, esp_type, 16);
    dm_make_guid(unique, seed, 1); memcpy(e + 16, unique, 16);
    put64(e + 32, es); put64(e + 40, es + en - 1);
    put64(e + 48, 0x0000000000000001ull); /* required-partition attribute */
    dm_gpt_name(e, "KRYZEN EFI");

    e += GPT_ENTRY_SIZE;
    memcpy(e, data_type, 16);
    dm_make_guid(unique, seed, 2); memcpy(e + 16, unique, 16);
    uint64_t max_data_sectors = 65536ull * 2048ull; /* KryzenFS currently supports up to 64 GiB. */
    uint64_t data_end = ds + max_data_sectors - 1;
    if (data_end > last_usable) data_end = last_usable;
    put64(e + 32, ds); put64(e + 40, data_end);
    dm_gpt_name(e, "KRYZEN DATA");

    uint32_t table_crc = dm_crc32(g_gpt_entries, sizeof(g_gpt_entries));
    uint64_t backup_table = info.sectors - GPT_TABLE_SECTORS - 1;
    static uint8_t primary[512], mbr[512];
    dm_gpt_header(primary, 1, info.sectors - 1, GPT_TABLE_SECTORS + 2,
                  last_usable, 2, table_crc, disk_guid);
    dm_gpt_header(g_gpt_header, info.sectors - 1, 1, GPT_TABLE_SECTORS + 2,
                  last_usable, backup_table, table_crc, disk_guid);

    /* Write backup metadata first and make the protective MBR the final
     * commit marker, so an interrupted operation does not look like a valid
     * new disk until both GPT copies have been written. */
    int rc = block_write(dev, backup_table, GPT_TABLE_SECTORS, g_gpt_entries);
    if (!rc) rc = block_write(dev, info.sectors - 1, 1, g_gpt_header);
    if (!rc) rc = block_write(dev, 2, GPT_TABLE_SECTORS, g_gpt_entries);
    if (!rc) rc = block_write(dev, 1, 1, primary);
    if (rc ||
        block_read(dev, 2, GPT_TABLE_SECTORS, g_gpt_verify) != 0 ||
        dm_crc32(g_gpt_verify, sizeof(g_gpt_verify)) != table_crc ||
        block_read(dev, backup_table, GPT_TABLE_SECTORS, g_gpt_verify) != 0 ||
        dm_crc32(g_gpt_verify, sizeof(g_gpt_verify)) != table_crc) {
        snprintf(err, n, "the disk did not accept the GPT partition table");
        return -1;
    }

    memset(mbr, 0, sizeof(mbr));
    mbr[446 + 1] = 0xFE; mbr[446 + 2] = 0xFF; mbr[446 + 3] = 0xFF;
    mbr[446 + 4] = 0xEE;
    mbr[446 + 5] = 0xFE; mbr[446 + 6] = 0xFF; mbr[446 + 7] = 0xFF;
    put32(mbr + 446 + 8, 1);
    put32(mbr + 446 + 12, info.sectors - 1 > 0xFFFFFFFFull ? 0xFFFFFFFFu : (uint32_t)(info.sectors - 1));
    mbr[510] = 0x55; mbr[511] = 0xAA;
    if (block_write(dev, 0, 1, mbr) != 0 || block_flush(dev) != 0 ||
        !dm_gpt_header_valid(dev, 1) || !dm_gpt_header_valid(dev, info.sectors - 1)) {
        snprintf(err, n, "the GPT table could not be verified after writing");
        return -1;
    }

    if (zero_sectors(dev, bs, bn) != 0) { snprintf(err, n, "could not clear the BIOS boot partition"); return -1; }
    if (format_fat(dev, es, en, en, "fat32", "KRYZENEFI", err, n) != 0)
        return -1;
    if (block_flush(dev) != 0) { snprintf(err, n, "could not flush the EFI partition"); return -1; }
    if (fatfs_mount_dev(dev) != 0) { snprintf(err, n, "the EFI partition was created but could not be mounted"); return -1; }
    if (bios_start) *bios_start = bs;
    if (bios_sectors) *bios_sectors = bn;
    if (efi_start) *efi_start = es;
    if (efi_sectors) *efi_sectors = en;
    if (data_start) *data_start = ds;
    if (data_sectors) *data_sectors = data_end - ds + 1;
    if (efi_partition_num) *efi_partition_num = 2;
    g_storage_generation++;
    terminal_printf("[DISK] disk %d: GPT layout with BIOS boot, %llu MB EFI and Kryzen data partition\n",
                    dev, (unsigned long long)efi_size_mb);
    return 0;
}

/* Add an EFI + Kryzen pair inside a caller-selected unallocated GPT region.
 * Existing partition entries and data stay in place. The selected region is
 * rechecked against every GPT entry here, so a stale UI selection cannot
 * overwrite a partition that was added or changed since the disk scan. */
int dm_create_gpt_layout_in_gap(int dev, uint64_t gap_start, uint64_t gap_end,
                                uint64_t efi_size_mb, uint64_t data_size_mb,
                                uint64_t *efi_start, uint64_t *efi_sectors,
                                uint64_t *data_start, uint64_t *data_sectors,
                                int *efi_partition_num,
                                char *err, size_t n)
{
    if (check_dev(dev, err, n, 0)) return -1;
    block_info_t info;
    if (block_get_info(dev, &info) != 0 || info.sectors < GPT_TABLE_SECTORS + 4096) {
        snprintf(err, n, "the selected disk is too small for a Kryzen installation");
        return -1;
    }
    if (efi_size_mb < 256 || efi_size_mb > 8192) efi_size_mb = 2048;
    if (data_size_mb < 1024 || data_size_mb > 65536) {
        snprintf(err, n, "Kryzen data volumes must be between 1 GB and 64 GB");
        return -1;
    }

    uint8_t hdr[512];
    if (block_read(dev, 1, 1, hdr) != 0 || memcmp(hdr, "EFI PART", 8) ||
        le32(hdr + 12) != 92 || le64(hdr + 24) != 1 ||
        le64(hdr + 32) != info.sectors - 1) {
        snprintf(err, n, "manual installation requires a readable GPT disk");
        return -1;
    }
    uint32_t hcrc = le32(hdr + 16);
    put32(hdr + 16, 0);
    if (dm_crc32(hdr, 92) != hcrc) {
        snprintf(err, n, "the GPT header failed its checksum");
        return -1;
    }
    put32(hdr + 16, hcrc);
    uint64_t first_usable = le64(hdr + 40), last_usable = le64(hdr + 48);
    uint64_t table_lba = le64(hdr + 72);
    if (le32(hdr + 80) != GPT_ENTRY_COUNT || le32(hdr + 84) != GPT_ENTRY_SIZE ||
        table_lba != 2 || first_usable < GPT_TABLE_SECTORS + 2 ||
        last_usable >= info.sectors - GPT_TABLE_SECTORS - 1 || first_usable > last_usable ||
        block_read(dev, table_lba, GPT_TABLE_SECTORS, g_gpt_entries) != 0 ||
        dm_crc32(g_gpt_entries, sizeof(g_gpt_entries)) != le32(hdr + 88)) {
        snprintf(err, n, "this GPT layout uses an unsupported or damaged partition table");
        return -1;
    }

    if (gap_start < first_usable || gap_start > gap_end || gap_end > last_usable ||
        (gap_start & 2047ull)) {
        snprintf(err, n, "the selected free region is outside the GPT usable area");
        return -1;
    }
    int free_slots[2] = { -1, -1 };
    for (int i = 0; i < GPT_ENTRY_COUNT; i++) {
        uint8_t *entry = g_gpt_entries + i * GPT_ENTRY_SIZE;
        int empty = 1;
        for (int b = 0; b < 16; b++) if (entry[b]) { empty = 0; break; }
        if (empty) {
            if (free_slots[0] < 0) free_slots[0] = i;
            else if (free_slots[1] < 0) free_slots[1] = i;
            continue;
        }
        uint64_t pstart = le64(entry + 32), pend = le64(entry + 40);
        if (pend < pstart || (pstart <= gap_end && pend >= gap_start)) {
            snprintf(err, n, "the selected free region overlaps an existing partition");
            return -1;
        }
    }
    if (free_slots[1] < 0) {
        snprintf(err, n, "the GPT table has no two free partition entries");
        return -1;
    }

    uint64_t es = gap_start;
    uint64_t esp_sectors = efi_size_mb * 2048ull;
    uint64_t ds = (es + esp_sectors + 2047ull) & ~2047ull;
    uint64_t dsectors = data_size_mb * 2048ull;
    if (ds > gap_end || dsectors - 1 > gap_end - ds) {
        snprintf(err, n, "the selected region is too small for these partition sizes");
        return -1;
    }

    static const uint8_t esp_type[16] = {
        0x28,0x73,0x2A,0xC1,0x1F,0xF8,0xD2,0x11,
        0xBA,0x4B,0x00,0xA0,0xC9,0x3E,0xC9,0x3B
    };
    static const uint8_t data_type[16] = {
        0xA2,0xA0,0xD0,0xEB,0xE5,0xB9,0x33,0x44,
        0x87,0xC0,0x68,0xB6,0xB7,0x26,0x99,0xC7
    };
    uint32_t tlo, thi;
    __asm__ volatile ("rdtsc" : "=a"(tlo), "=d"(thi));
    uint64_t seed = ((uint64_t)thi << 32) | tlo;
    seed ^= sys_unix_time() ^ ((uint64_t)dev << 48) ^ gap_start;
    uint8_t unique[16];
    uint8_t *efi = g_gpt_entries + free_slots[0] * GPT_ENTRY_SIZE;
    memset(efi, 0, GPT_ENTRY_SIZE);
    memcpy(efi, esp_type, 16);
    dm_make_guid(unique, seed, 1); memcpy(efi + 16, unique, 16);
    put64(efi + 32, es); put64(efi + 40, es + esp_sectors - 1);
    put64(efi + 48, 1);
    dm_gpt_name(efi, "KRYZEN EFI");

    uint8_t *data = g_gpt_entries + free_slots[1] * GPT_ENTRY_SIZE;
    memset(data, 0, GPT_ENTRY_SIZE);
    memcpy(data, data_type, 16);
    dm_make_guid(unique, seed, 2); memcpy(data + 16, unique, 16);
    put64(data + 32, ds); put64(data + 40, ds + dsectors - 1);
    dm_gpt_name(data, "KRYZEN DATA");

    uint32_t table_crc = dm_crc32(g_gpt_entries, sizeof(g_gpt_entries));
    uint8_t disk_guid[16];
    memcpy(disk_guid, hdr + 56, 16);
    uint64_t backup_table = info.sectors - GPT_TABLE_SECTORS - 1;
    static uint8_t primary[512];
    dm_gpt_header(primary, 1, info.sectors - 1, first_usable, last_usable,
                  2, table_crc, disk_guid);
    dm_gpt_header(g_gpt_header, info.sectors - 1, 1, first_usable, last_usable,
                  backup_table, table_crc, disk_guid);
    fatfs_unmount_dev(dev);
    int rc = block_write(dev, backup_table, GPT_TABLE_SECTORS, g_gpt_entries);
    if (!rc) rc = block_write(dev, info.sectors - 1, 1, g_gpt_header);
    if (!rc) rc = block_write(dev, 2, GPT_TABLE_SECTORS, g_gpt_entries);
    if (!rc) rc = block_write(dev, 1, 1, primary);
    if (rc || block_flush(dev) != 0 ||
        block_read(dev, 2, GPT_TABLE_SECTORS, g_gpt_verify) != 0 ||
        dm_crc32(g_gpt_verify, sizeof(g_gpt_verify)) != table_crc ||
        block_read(dev, backup_table, GPT_TABLE_SECTORS, g_gpt_verify) != 0 ||
        dm_crc32(g_gpt_verify, sizeof(g_gpt_verify)) != table_crc ||
        !dm_gpt_header_valid(dev, 1) || !dm_gpt_header_valid(dev, info.sectors - 1)) {
        snprintf(err, n, "the updated GPT table could not be verified");
        return -1;
    }
    if (format_fat(dev, es, esp_sectors, esp_sectors, "fat32", "KRYZENEFI", err, n) != 0 ||
        block_flush(dev) != 0 || fatfs_mount_dev(dev) != 0) {
        if (!err[0]) snprintf(err, n, "the EFI partition could not be formatted and mounted");
        return -1;
    }
    if (efi_start) *efi_start = es;
    if (efi_sectors) *efi_sectors = esp_sectors;
    if (data_start) *data_start = ds;
    if (data_sectors) *data_sectors = dsectors;
    if (efi_partition_num) *efi_partition_num = free_slots[0] + 1;
    g_storage_generation++;
    terminal_printf("[DISK] disk %d: added EFI and Kryzen volumes in GPT free space\n", dev);
    return 0;
}

/* Add only the Kryzen data partition to GPT free space and keep a checked,
 * existing EFI System Partition intact. The caller supplies the ESP number
 * selected in the installer; both it and the free region are revalidated. */
int dm_create_gpt_data_in_gap(int dev, int efi_partition_num,
                              uint64_t gap_start, uint64_t gap_end,
                              uint64_t data_size_mb,
                              uint64_t *efi_start, uint64_t *efi_sectors,
                              uint64_t *data_start, uint64_t *data_sectors,
                              char *err, size_t n)
{
    if (check_dev(dev, err, n, 0)) return -1;
    block_info_t info;
    if (block_get_info(dev, &info) != 0 || info.sectors < GPT_TABLE_SECTORS + 4096) {
        snprintf(err, n, "the selected disk is too small for a Kryzen installation");
        return -1;
    }
    if (data_size_mb < 1024 || data_size_mb > 65536) {
        snprintf(err, n, "Kryzen data volumes must be between 1 GB and 64 GB");
        return -1;
    }

    static dm_disk_t disk;
    if (dm_disk_info(dev, &disk) != 0 || disk.scheme != DM_GPT) {
        snprintf(err, n, "using an existing EFI partition requires a readable GPT disk");
        return -1;
    }
    dm_part_t *esp = NULL;
    for (int i = 0; i < disk.nparts; i++)
        if (disk.parts[i].num == efi_partition_num) esp = &disk.parts[i];
    if (!esp || !esp->efi_system ||
        (strcmp(esp->fs, "FAT32") && strcmp(esp->fs, "FAT16")) ||
        esp->sectors < 32ull * 2048ull) {
        snprintf(err, n, "the selected partition is not a supported FAT EFI System Partition");
        return -1;
    }

    uint8_t hdr[512], backup_hdr[512];
    if (block_read(dev, 1, 1, hdr) != 0 || memcmp(hdr, "EFI PART", 8) ||
        le32(hdr + 12) != 92 || le64(hdr + 24) != 1 ||
        le64(hdr + 32) != info.sectors - 1) {
        snprintf(err, n, "manual installation requires a readable GPT disk");
        return -1;
    }
    uint32_t hcrc = le32(hdr + 16);
    put32(hdr + 16, 0);
    if (dm_crc32(hdr, 92) != hcrc) {
        snprintf(err, n, "the GPT header failed its checksum");
        return -1;
    }
    put32(hdr + 16, hcrc);
    uint64_t first_usable = le64(hdr + 40), last_usable = le64(hdr + 48);
    uint64_t table_lba = le64(hdr + 72);
    uint64_t backup_table = info.sectors - GPT_TABLE_SECTORS - 1;
    uint32_t table_crc = le32(hdr + 88);
    if (le32(hdr + 80) != GPT_ENTRY_COUNT || le32(hdr + 84) != GPT_ENTRY_SIZE ||
        table_lba != 2 || first_usable < GPT_TABLE_SECTORS + 2 ||
        last_usable >= backup_table || first_usable > last_usable ||
        block_read(dev, table_lba, GPT_TABLE_SECTORS, g_gpt_entries) != 0 ||
        dm_crc32(g_gpt_entries, sizeof(g_gpt_entries)) != table_crc ||
        block_read(dev, info.sectors - 1, 1, backup_hdr) != 0 ||
        memcmp(backup_hdr, "EFI PART", 8) || le32(backup_hdr + 12) != 92 ||
        le64(backup_hdr + 24) != info.sectors - 1 || le64(backup_hdr + 32) != 1 ||
        le64(backup_hdr + 40) != first_usable || le64(backup_hdr + 48) != last_usable ||
        memcmp(backup_hdr + 56, hdr + 56, 16) != 0 ||
        le64(backup_hdr + 72) != backup_table ||
        le32(backup_hdr + 80) != GPT_ENTRY_COUNT || le32(backup_hdr + 84) != GPT_ENTRY_SIZE ||
        le32(backup_hdr + 88) != table_crc || !dm_gpt_header_valid(dev, info.sectors - 1) ||
        block_read(dev, backup_table, GPT_TABLE_SECTORS, g_gpt_verify) != 0 ||
        dm_crc32(g_gpt_verify, sizeof(g_gpt_verify)) != table_crc) {
        snprintf(err, n, "this GPT layout uses an unsupported or damaged partition table");
        return -1;
    }

    if (gap_start < first_usable || gap_start > gap_end || gap_end > last_usable ||
        (gap_start & 2047ull)) {
        snprintf(err, n, "the selected free region is outside the GPT usable area");
        return -1;
    }
    int free_slot = -1;
    for (int i = 0; i < GPT_ENTRY_COUNT; i++) {
        uint8_t *entry = g_gpt_entries + i * GPT_ENTRY_SIZE;
        int empty = 1;
        for (int b = 0; b < 16; b++) if (entry[b]) { empty = 0; break; }
        if (empty) {
            if (free_slot < 0) free_slot = i;
            continue;
        }
        uint64_t pstart = le64(entry + 32), pend = le64(entry + 40);
        if (pend < pstart || pstart < first_usable || pend > last_usable ||
            (pstart <= gap_end && pend >= gap_start)) {
            snprintf(err, n, "the selected free region overlaps an existing or invalid partition");
            return -1;
        }
    }
    if (free_slot < 0) {
        snprintf(err, n, "the GPT table has no free partition entry");
        return -1;
    }

    uint64_t dsectors = data_size_mb * 2048ull;
    if (dsectors - 1 > gap_end - gap_start) {
        snprintf(err, n, "the selected region is too small for the Kryzen data partition");
        return -1;
    }
    static const uint8_t data_type[16] = {
        0xA2,0xA0,0xD0,0xEB,0xE5,0xB9,0x33,0x44,
        0x87,0xC0,0x68,0xB6,0xB7,0x26,0x99,0xC7
    };
    uint32_t tlo, thi;
    __asm__ volatile ("rdtsc" : "=a"(tlo), "=d"(thi));
    uint64_t seed = ((uint64_t)thi << 32) | tlo;
    seed ^= sys_unix_time() ^ ((uint64_t)dev << 48) ^ gap_start ^ (uint64_t)efi_partition_num;
    uint8_t unique[16];
    uint8_t *data = g_gpt_entries + free_slot * GPT_ENTRY_SIZE;
    memset(data, 0, GPT_ENTRY_SIZE);
    memcpy(data, data_type, sizeof(data_type));
    dm_make_guid(unique, seed, 2);
    memcpy(data + 16, unique, sizeof(unique));
    put64(data + 32, gap_start);
    put64(data + 40, gap_start + dsectors - 1);
    dm_gpt_name(data, "KRYZEN DATA");

    uint32_t new_table_crc = dm_crc32(g_gpt_entries, sizeof(g_gpt_entries));
    uint8_t disk_guid[16];
    memcpy(disk_guid, hdr + 56, sizeof(disk_guid));
    static uint8_t primary[512];
    dm_gpt_header(primary, 1, info.sectors - 1, first_usable, last_usable,
                  2, new_table_crc, disk_guid);
    dm_gpt_header(g_gpt_header, info.sectors - 1, 1, first_usable, last_usable,
                  backup_table, new_table_crc, disk_guid);

    fatfs_unmount_dev(dev);
    int rc = block_write(dev, backup_table, GPT_TABLE_SECTORS, g_gpt_entries);
    if (!rc) rc = block_write(dev, info.sectors - 1, 1, g_gpt_header);
    if (!rc) rc = block_write(dev, 2, GPT_TABLE_SECTORS, g_gpt_entries);
    if (!rc) rc = block_write(dev, 1, 1, primary);
    if (rc || block_flush(dev) != 0 ||
        block_read(dev, 2, GPT_TABLE_SECTORS, g_gpt_verify) != 0 ||
        dm_crc32(g_gpt_verify, sizeof(g_gpt_verify)) != new_table_crc ||
        block_read(dev, backup_table, GPT_TABLE_SECTORS, g_gpt_verify) != 0 ||
        dm_crc32(g_gpt_verify, sizeof(g_gpt_verify)) != new_table_crc ||
        !dm_gpt_header_valid(dev, 1) || !dm_gpt_header_valid(dev, info.sectors - 1)) {
        snprintf(err, n, "the updated GPT table could not be verified");
        return -1;
    }
    if (fatfs_mount_dev(dev) != 0 || !fatfs_mount_of(dev, efi_partition_num)[0]) {
        snprintf(err, n, "the existing EFI partition could not be remounted");
        return -1;
    }
    if (efi_start) *efi_start = esp->start;
    if (efi_sectors) *efi_sectors = esp->sectors;
    if (data_start) *data_start = gap_start;
    if (data_sectors) *data_sectors = dsectors;
    g_storage_generation++;
    terminal_printf("[DISK] disk %d: added Kryzen data partition and preserved EFI partition %d\n",
                    dev, efi_partition_num);
    return 0;
}

int dm_create_partition_in_gap(int dev, uint64_t gap_start, uint64_t gap_end,
                               uint64_t size_mb, const char *fs, const char *label,
                               int *out_num, char *err, size_t n)
{
    if (check_dev(dev, err, n, 0)) return -1;
    static dm_disk_t d;
    if (dm_disk_info(dev, &d) != 0) { snprintf(err, n, "cannot read the disk partition table"); return -1; }
    if (d.scheme == DM_EMPTY) {
        if (dm_init_mbr(dev, err, n) != 0 || dm_disk_info(dev, &d) != 0) return -1;
        if (!gap_end) gap_end = d.sectors;
    }
    if (d.scheme != DM_MBR && d.scheme != DM_GPT) {
        snprintf(err, n, "this disk is not initialized with an editable partition table");
        return -1;
    }

    uint64_t min_lba = d.scheme == DM_GPT ? d.first_usable : 2048;
    uint64_t max_lba = d.scheme == DM_GPT ? d.last_usable + 1 : d.sectors;
    if (!gap_end) gap_end = max_lba;
    if (gap_start < min_lba) gap_start = min_lba;
    if (gap_end > max_lba) gap_end = max_lba;
    if (gap_start >= gap_end) { snprintf(err, n, "the selected unallocated region is outside the usable partition area"); return -1; }
    uint64_t start = (gap_start + 2047) & ~2047ull;
    if (start >= gap_end || gap_end - start < 4096) { snprintf(err, n, "the selected free region is smaller than 2 MB after alignment"); return -1; }
    for (int i = 0; i < d.nparts; i++) {
        uint64_t end = d.parts[i].start + d.parts[i].sectors;
        if (start < end && gap_end > d.parts[i].start) {
            snprintf(err, n, "the selected region overlaps partition %d", d.parts[i].num);
            return -1;
        }
    }
    uint64_t room = gap_end - start;
    if (size_mb && size_mb > UINT64_MAX / 2048) { snprintf(err, n, "the requested size is too large"); return -1; }
    uint64_t want = size_mb ? size_mb * 2048 : room;
    if (want < 4096 || want > room) { snprintf(err, n, "only %u MB is available in the selected free region", (unsigned)(room / 2048)); return -1; }
    if ((!fs || strcmp(fs, "none")) && want > 0xFFFFFFFFull) {
        snprintf(err, n, "FAT volumes over 2 TB are not supported; choose a smaller volume"); return -1;
    }

    if (d.scheme == DM_GPT) {
        dm_gpt_edit_t g;
        uint64_t sectors;
        if (dm_gpt_edit_load(dev, &g, &sectors, err, n) != 0) return -1;
        int slot = -1;
        for (uint32_t i = 0; i < g.count; i++)
            if (dm_gpt_empty_entry(g_gpt_edit_entries + i * g.entry_size)) { slot = (int)i; break; }
        if (slot < 0) { snprintf(err, n, "the GPT partition table has no empty entries"); return -1; }

        uint8_t *entry = g_gpt_edit_entries + (size_t)slot * g.entry_size;
        memset(entry, 0, g.entry_size);
        memcpy(entry, g_gpt_basic_data_type, sizeof(g_gpt_basic_data_type));
        dm_make_guid(entry + 16, sys_unix_time() ^ g_kstate.uptime_ticks ^ start ^ sectors, (uint32_t)(dev * 131 + slot));
        put64(entry + 32, start);
        put64(entry + 40, start + want - 1);
        dm_gpt_name(entry, label && label[0] ? label : "KRYZEN DATA");

        fatfs_unmount_dev(dev);
        if (dm_gpt_edit_commit(dev, &g, err, n) != 0) { remount(dev); return -1; }
        if (out_num) *out_num = slot + 1;
        int rc = 0;
        if (!fs || strcmp(fs, "none")) {
            char ferr[128] = "";
            rc = format_fat(dev, start, want, room, fs ? fs : "auto", label, ferr, sizeof(ferr));
            if (rc) snprintf(err, n, "partition %d was created, but formatting failed: %.100s", slot + 1, ferr);
        }
        remount(dev);
        if (rc) return -1;
        g_storage_generation++;
        return 0;
    }

    int slot = -1;
    static uint8_t mbr[512];
    if (block_read(dev, 0, 1, mbr) != 0) { snprintf(err, n, "cannot read the MBR"); return -1; }
    for (int i = 0; i < 4; i++) if (!mbr[446 + i * 16 + 4]) { slot = i; break; }
    if (slot < 0) { snprintf(err, n, "the MBR already has 4 partitions"); return -1; }
    if (start > 0xFFFFFFFFull || want > 0xFFFFFFFFull) { snprintf(err, n, "MBR partitions are limited to 2 TB"); return -1; }
    fatfs_unmount_dev(dev);
    int fat32 = strcmp(fs ? fs : "", "fat16") && want >= 128 * 2048;
    if (write_mbr_entry(dev, slot, fat32 ? 0x0C : 0x0E, (uint32_t)start, (uint32_t)want) != 0) {
        snprintf(err, n, "could not write the partition table");
        remount(dev);
        return -1;
    }
    int rc = 0;
    if (!fs || strcmp(fs, "none")) {
        char ferr[128] = "";
        rc = format_fat(dev, start, want, room, fs ? fs : "auto", label, ferr, sizeof(ferr));
        if (!rc) {
            char got[16];
            probe_fs(dev, start, got, sizeof(got), NULL, 0);
            if (write_mbr_entry(dev, slot, !strcmp(got, "FAT32") ? 0x0C : 0x0E,
                                (uint32_t)start, (uint32_t)want) != 0) {
                snprintf(ferr, sizeof(ferr), "the FAT partition type could not be updated");
                rc = -1;
            }
        }
        if (rc) snprintf(err, n, "partition %d was created, but formatting failed: %.100s", slot + 1, ferr);
    }
    if (out_num) *out_num = slot + 1;
    remount(dev);
    if (rc) return -1;
    g_storage_generation++;
    return 0;
}

int dm_create_partition(int dev, uint64_t size_mb, const char *fs, const char *label, int *out_num, char *err, size_t n)
{
    if (check_dev(dev, err, n, 0)) return -1;
    static dm_disk_t d;
    if (dm_disk_info(dev, &d) != 0) { snprintf(err, n, "cannot read the disk partition table"); return -1; }
    if (d.scheme == DM_EMPTY) {
        if (dm_init_mbr(dev, err, n) != 0 || dm_disk_info(dev, &d) != 0) return -1;
    }
    if (d.scheme != DM_MBR && d.scheme != DM_GPT) {
        snprintf(err, n, "this disk is not initialized with an editable partition table");
        return -1;
    }
    uint64_t pos = d.scheme == DM_GPT ? d.first_usable : 2048;
    uint64_t end = d.scheme == DM_GPT ? d.last_usable + 1 : d.sectors;
    uint64_t best_start = 0, best_end = 0, best_len = 0;
    for (int i = 0; i <= d.nparts; i++) {
        uint64_t next = i < d.nparts ? d.parts[i].start : end;
        uint64_t aligned = (pos + 2047) & ~2047ull;
        if (next > aligned && next - aligned > best_len) {
            best_start = pos;
            best_end = next;
            best_len = next - aligned;
        }
        if (i < d.nparts) pos = d.parts[i].start + d.parts[i].sectors;
    }
    if (best_len < 4096) { snprintf(err, n, "there is no free space on this disk"); return -1; }
    return dm_create_partition_in_gap(dev, best_start, best_end, size_mb, fs, label, out_num, err, n);
}

int dm_delete_partition(int dev, int num, char *err, size_t n)
{
    if (check_dev(dev, err, n, 0)) return -1;
    static dm_disk_t d;
    dm_disk_info(dev, &d);
    if (d.scheme == DM_WHOLE && num == 0) {                 /* a whole-disk volume: erase its boot sector */
        fatfs_unmount_dev(dev);
        int rc = zero_sectors(dev, 0, 64);
        remount(dev);
        if (rc) snprintf(err, n, "the disk did not accept the write");
        return rc ? -1 : 0;
    }
    dm_part_t *p = find_part(&d, num);
    if (!p) { snprintf(err, n, "there is no partition %d", num); return -1; }
    fatfs_unmount_dev(dev);
    uint64_t start = p->start;
    int rc;
    if (d.scheme == DM_MBR) {
        rc = write_mbr_entry(dev, num - 1, 0, 0, 0);
    } else if (d.scheme == DM_GPT) {
        dm_gpt_edit_t g;
        if (dm_gpt_edit_load(dev, &g, NULL, err, n) != 0) { remount(dev); return -1; }
        if (num < 1 || (uint32_t)num > g.count) {
            remount(dev); snprintf(err, n, "there is no GPT partition %d", num); return -1;
        }
        uint8_t *entry = g_gpt_edit_entries + (size_t)(num - 1) * g.entry_size;
        if (dm_gpt_empty_entry(entry)) {
            remount(dev); snprintf(err, n, "there is no GPT partition %d", num); return -1;
        }
        memset(entry, 0, g.entry_size);
        rc = dm_gpt_edit_commit(dev, &g, err, n);
    } else {
        remount(dev); snprintf(err, n, "this disk has no deletable partition table"); return -1;
    }
    if (!rc) rc = zero_sectors(dev, start, 8);              /* old boot sector gone */
    remount(dev);
    if (rc && !err[0]) snprintf(err, n, "could not write the partition table");
    return rc ? -1 : 0;
}

int dm_format(int dev, int num, const char *fs, const char *label, char *err, size_t n)
{
    if (check_dev(dev, err, n, 0)) return -1;
    if (fs && *fs && strcmp(fs, "fat32") && strcmp(fs, "fat16") && strcmp(fs, "auto") && strcmp(fs, "fat")) {
        snprintf(err, n, "Kryzen OS can format fat32 or fat16 (%s is not supported)", fs);
        return -1;
    }
    if (fs && !strcmp(fs, "fat")) fs = "auto";
    static dm_disk_t d;
    dm_disk_info(dev, &d);
    uint64_t start, sectors, room;
    if (d.scheme == DM_EMPTY || d.scheme == DM_WHOLE || num == 0) {
        if (num != 0 && d.scheme == DM_MBR) { snprintf(err, n, "give a partition number"); return -1; }
        if (d.scheme == DM_MBR || d.scheme == DM_GPT) {
            snprintf(err, n, "this disk has a partition table; format a partition (1-4), or initialize the disk");
            return -1;
        }
        start = 0; sectors = d.sectors; room = d.sectors;
    } else if (d.scheme == DM_MBR || d.scheme == DM_GPT) {
        dm_part_t *p = find_part(&d, num);
        if (!p) { snprintf(err, n, "there is no partition %d", num); return -1; }
        start = p->start; sectors = p->sectors;
        room = sectors + free_after(&d, start + sectors);
        if (d.scheme == DM_GPT && start + room > d.last_usable + 1) room = d.last_usable + 1 - start;
    } else { snprintf(err, n, "this disk has no formattable volume"); return -1; }
    fatfs_unmount_dev(dev);
    int rc = format_fat(dev, start, sectors, room, fs && *fs ? fs : "auto", label, err, n);
    if (!rc && d.scheme == DM_MBR) {
        char got[16];
        probe_fs(dev, start, got, sizeof(got), NULL, 0);
        write_mbr_entry(dev, num - 1, !strcmp(got, "FAT32") ? 0x0C : 0x0E, (uint32_t)start, (uint32_t)sectors);
    }
    remount(dev);
    return rc;
}

static int vbr_of(int dev, int num, uint64_t *start, char *err, size_t n)
{
    static dm_disk_t d;
    dm_disk_info(dev, &d);
    dm_part_t *p = find_part(&d, num);
    if (!p) { snprintf(err, n, "there is no volume %d on this disk", num); return -1; }
    if (strncmp(p->fs, "FAT", 3)) { snprintf(err, n, "volume %d is %s, not FAT", num, p->fs); return -1; }
    *start = p->start;
    return 0;
}

int dm_set_label(int dev, int num, const char *label, char *err, size_t n)
{
    if (check_dev(dev, err, n, 0)) return -1;
    uint64_t start;
    if (vbr_of(dev, num, &start, err, n)) return -1;
    char lab[12];
    memset(lab, ' ', 11);
    lab[11] = 0;
    const char *src = label && *label ? label : "NO NAME";
    for (int i = 0; i < 11 && src[i]; i++) {
        char c = src[i];
        if (c >= 'a' && c <= 'z') c = (char)(c - 32);
        lab[i] = (c < 32 || strchr("\"*+,./:;<=>?[\\]|", c)) ? '_' : c;
    }
    fatfs_unmount_dev(dev);
    static uint8_t b[512];
    int rc = block_read(dev, start, 1, b);
    int fat32 = le16(b + 22) == 0;
    if (!rc) {
        memcpy(b + (fat32 ? 71 : 43), lab, 11);
        rc = block_write(dev, start, 1, b);
        if (fat32 && !rc) block_write(dev, start + 6, 1, b);
    }
    /* the label entry in the root directory (what Windows shows) */
    if (!rc) {
        uint32_t reserved = le16(b + 14), nfats = b[16], spc = b[13];
        uint32_t fatsz = le16(b + 22) ? le16(b + 22) : le32(b + 36);
        uint64_t root = start + reserved + (uint64_t)nfats * fatsz;
        uint32_t secs = fat32 ? spc : (uint32_t)((le16(b + 17) * 32 + 511) / 512);
        if (fat32) root += (uint64_t)(le32(b + 44) - 2) * spc;
        int done = 0;
        static uint8_t r[512];
        for (uint32_t s = 0; s < secs && !done; s++) {
            if (block_read(dev, root + s, 1, r) != 0) break;
            for (int i = 0; i < 512; i += 32) {
                if (r[i] == 0 || (r[i] != 0xE5 && r[i + 11] == 0x08)) {
                    int was_end = r[i] == 0;
                    memset(r + i, 0, 32);
                    memcpy(r + i, lab, 11);
                    r[i + 11] = 0x08;
                    if (was_end && i + 32 < 512) { /* still the end marker after it */ }
                    block_write(dev, root + s, 1, r);
                    done = 1;
                    break;
                }
            }
        }
    }
    remount(dev);
    if (rc) snprintf(err, n, "the disk did not accept the write");
    return rc ? -1 : 0;
}

/* Grow or shrink a volume to new_mb (0 = as large as possible). */
int dm_resize(int dev, int num, uint64_t new_mb, char *err, size_t n)
{
    if (check_dev(dev, err, n, 1)) return -1;
    if (dev == diskfs_device()) {                           /* the JARVIS system volume */
        uint64_t blocks = new_mb ? new_mb * 256 : diskfs_max_blocks();
        int rc = diskfs_resize(blocks, err, n);
        g_storage_generation++;
        return rc;
    }
    static dm_disk_t d;
    dm_disk_info(dev, &d);
    dm_part_t *p = find_part(&d, num);
    if (!p) { snprintf(err, n, "there is no volume %d on this disk", num); return -1; }
    uint64_t room = p->sectors + free_after(&d, p->start + p->sectors);
    if (d.scheme == DM_WHOLE) room = d.sectors;
    dm_gpt_edit_t gpt;
    uint8_t old_gpt_entry[128];
    int is_gpt = d.scheme == DM_GPT;
    if (is_gpt) {
        if (dm_gpt_edit_load(dev, &gpt, NULL, err, n) != 0) return -1;
        if (num < 1 || (uint32_t)num > gpt.count) { snprintf(err, n, "there is no GPT partition %d", num); return -1; }
        uint8_t *entry = g_gpt_edit_entries + (size_t)(num - 1) * gpt.entry_size;
        if (dm_gpt_empty_entry(entry)) { snprintf(err, n, "there is no GPT partition %d", num); return -1; }
        memcpy(old_gpt_entry, entry, sizeof(old_gpt_entry));
        uint64_t usable_room = gpt.last_usable + 1 - p->start;
        if (room > usable_room) room = usable_room;
    }
    if (new_mb > UINT64_MAX / 2048) { snprintf(err, n, "the requested size is too large"); return -1; }
    uint64_t target = new_mb ? new_mb * 2048 : room;
    if (target > room) { snprintf(err, n, "there is only room for %u MB", (unsigned)(room / 2048)); return -1; }
    if (target > 0xFFFFFFFFull) { snprintf(err, n, "FAT volumes over 2 TB are not supported"); return -1; }
    if (target == p->sectors) { snprintf(err, n, "the volume is already %u MB", (unsigned)(target / 2048)); return -1; }

    if (!strncmp(p->fs, "FAT", 3)) {
        static uint8_t b[512];
        if (block_read(dev, p->start, 1, b) != 0) { snprintf(err, n, "cannot read the volume"); return -1; }
        int fat32 = le16(b + 22) == 0;
        uint32_t spc = b[13], reserved = le16(b + 14), nfats = b[16], root_secs = (le16(b + 17) * 32 + 511) / 512;
        uint32_t fatsz = le16(b + 22) ? le16(b + 22) : le32(b + 36);
        uint64_t overhead = reserved + (uint64_t)nfats * fatsz + root_secs;
        uint64_t new_clusters = (target - overhead) / spc;
        uint64_t cap = (uint64_t)fatsz * 512 / (fat32 ? 4 : 2) - 2;
        if (target <= overhead) { snprintf(err, n, "too small"); return -1; }
        if (new_clusters > cap) {
            uint64_t max_mb = (overhead + cap * spc) / 2048;
            snprintf(err, n, "this file system can grow to %u MB at most (its allocation tables are full); back it up and format again for more", (unsigned)max_mb);
            return -1;
        }
        if (fat32 ? new_clusters < 65525 : (new_clusters < 4085 || new_clusters > 65524)) {
            snprintf(err, n, "%s needs between %s; choose another size", fat32 ? "FAT32" : "FAT16", fat32 ? "33 MB and 2 TB" : "2 MB and 2 GB");
            return -1;
        }
        const char *mnt = fatfs_mount_of(dev, p->num);
        if (target < p->sectors && mnt[0]) {
            uint32_t hi = fatfs_highest_used(mnt, NULL, NULL);
            if (hi >= new_clusters + 2) {
                uint64_t need = (overhead + (uint64_t)(hi - 1) * spc) / 2048 + 1;
                snprintf(err, n, "files are stored up to %u MB into the volume; it cannot be shrunk below that", (unsigned)need);
                return -1;
            }
        }
        static uint8_t old_b[512], old_backup[512];
        memcpy(old_b, b, sizeof(old_b));
        int have_backup = fat32 && block_read(dev, p->start + 6, 1, old_backup) == 0;
        fatfs_unmount_dev(dev);
        if (!fat32 && target < 65536) { put16(b + 19, (uint16_t)target); put32(b + 32, 0); }
        else { put16(b + 19, 0); put32(b + 32, (uint32_t)target); }
        int rc = block_write(dev, p->start, 1, b);
        if (fat32 && !rc) block_write(dev, p->start + 6, 1, b);
        if (!rc && fat32) {                                 /* FSInfo free count: recounted at mount */
            static uint8_t fsi[512];
            if (block_read(dev, p->start + le16(b + 48), 1, fsi) == 0 && le32(fsi) == 0x41615252) {
                put32(fsi + 488, 0xFFFFFFFF);
                block_write(dev, p->start + le16(b + 48), 1, fsi);
            }
        }
        if (!rc && d.scheme == DM_MBR) rc = write_mbr_entry(dev, num - 1, p->type, (uint32_t)p->start, (uint32_t)target);
        if (!rc && is_gpt) {
            uint8_t *entry = g_gpt_edit_entries + (size_t)(num - 1) * gpt.entry_size;
            put64(entry + 32, p->start);
            put64(entry + 40, p->start + target - 1);
            rc = dm_gpt_edit_commit(dev, &gpt, err, n);
            if (rc) {
                /* Best-effort rollback keeps the volume boundary and its FAT
                 * size in agreement if either mirrored table write failed. */
                block_write(dev, p->start, 1, old_b);
                if (have_backup) block_write(dev, p->start + 6, 1, old_backup);
                memcpy(entry, old_gpt_entry, sizeof(old_gpt_entry));
                char rollback_err[120];
                dm_gpt_edit_commit(dev, &gpt, rollback_err, sizeof(rollback_err));
            }
        }
        remount(dev);
        if (rc) { if (!err[0]) snprintf(err, n, "the disk did not accept the resize"); return -1; }
        terminal_printf("[DISK] disk %d volume %d resized to %u MB\n", dev, num, (unsigned)(target / 2048));
        return 0;
    }
    if ((d.scheme == DM_MBR || is_gpt) && !strcmp(p->fs, "Unformatted")) {
        int rc;
        if (is_gpt) {
            uint8_t *entry = g_gpt_edit_entries + (size_t)(num - 1) * gpt.entry_size;
            put64(entry + 32, p->start);
            put64(entry + 40, p->start + target - 1);
            rc = dm_gpt_edit_commit(dev, &gpt, err, n);
        } else rc = write_mbr_entry(dev, num - 1, p->type, (uint32_t)p->start, (uint32_t)target);
        remount(dev);
        if (rc && !err[0]) snprintf(err, n, "could not write the partition table");
        return rc ? -1 : 0;
    }
    snprintf(err, n, "%s volumes cannot be resized", p->fs);
    return -1;
}
