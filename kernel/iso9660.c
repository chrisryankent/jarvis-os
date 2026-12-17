/* Read-only ISO-9660 access to the boot medium. The installer uses this to
 * stream the bundled software archive after its UI is running, instead of
 * asking GRUB to copy a gigabyte archive into RAM before the kernel starts. */
#include "kernel.h"
#include <string.h>

#define ISO_LOGICAL_BLOCK 2048u
#define ISO_SECTORS_PER_BLOCK 4u
#define ISO_PVD_LBA 16u
#define ISO_MAX_COMPONENT 128

static uint16_t iso_le16(const uint8_t *p)
{
    return (uint16_t)p[0] | (uint16_t)((uint16_t)p[1] << 8);
}

static uint32_t iso_le32(const uint8_t *p)
{
    return (uint32_t)p[0] | ((uint32_t)p[1] << 8) |
           ((uint32_t)p[2] << 16) | ((uint32_t)p[3] << 24);
}

static char iso_lower(char c)
{
    return c >= 'A' && c <= 'Z' ? (char)(c + ('a' - 'A')) : c;
}

static int iso_read_block(int dev, uint64_t lba, void *buf)
{
    block_info_t info;
    if (block_get_info(dev, &info) != 0 ||
        lba > info.sectors / ISO_SECTORS_PER_BLOCK ||
        info.sectors - lba * ISO_SECTORS_PER_BLOCK < ISO_SECTORS_PER_BLOCK)
        return -1;
    return block_read(dev, lba * ISO_SECTORS_PER_BLOCK, ISO_SECTORS_PER_BLOCK, buf);
}

static int iso_name_matches(const uint8_t *id, size_t id_len, const char *name)
{
    size_t actual = id_len, want = strlen(name);
    for (size_t i = 0; i < id_len; i++) {
        if (id[i] == ';') { actual = i; break; }
    }
    if (actual && id[actual - 1] == '.') actual--;
    if (actual != want) return 0;
    for (size_t i = 0; i < want; i++)
        if (iso_lower((char)id[i]) != iso_lower(name[i])) return 0;
    return 1;
}

/* The Rock Ridge name of a directory record (SUSP "NM" entries in its System
 * Use area), as grub-mkrescue/xorriso write it. The plain ISO-9660 name is
 * only 8.3 upper case ("KRYZEN_L.TAR;1"), so a long name such as
 * kryzen-layers.tar is found only here. Returns the name's length, 0 if the
 * record has none. Continuation areas (CE) are not followed: names that
 * long are not used on Kryzen media. */
static size_t iso_rr_name(const uint8_t *rec, size_t rec_len, char *out, size_t out_n)
{
    size_t id_len = rec[32];
    size_t su = 33 + id_len + ((id_len & 1) ? 0 : 1);   /* padded to an even offset */
    size_t len = 0;
    int found = 0;
    while (su + 4 <= rec_len) {
        const uint8_t *e = rec + su;
        size_t elen = e[2];
        if (elen < 4 || su + elen > rec_len) break;
        if (e[0] == 'S' && e[1] == 'T') break;           /* SUSP terminator */
        if (e[0] == 'N' && e[1] == 'M' && elen >= 5) {
            uint8_t flags = e[4];
            if (flags & 0x06) return 0;                  /* "." or ".." */
            for (size_t i = 5; i < elen && len + 1 < out_n; i++) out[len++] = (char)e[i];
            found = 1;
            if (!(flags & 0x01)) break;                  /* no CONTINUE flag: complete */
        }
        su += elen;
    }
    if (out_n) out[len < out_n ? len : out_n - 1] = 0;
    return found ? len : 0;
}

/* Finds one name in a directory. The output uses the first, little-endian
 * half of ISO-9660's both-endian extent and size fields. The Rock Ridge
 * name is compared first (exactly); the 8.3 ISO name is the fallback, case
 * ignored. */
static int iso_find_child(int dev, uint32_t dir_lba, uint32_t dir_size,
                          const char *name, uint32_t *lba_out,
                          uint32_t *size_out, int *dir_out)
{
    static uint8_t block[ISO_LOGICAL_BLOCK];   /* static: kept off small kernel stacks */
    static int lock;
    if (!lock) lock = kmutex_create("iso9660");
    if (lock > 0) kmutex_lock(lock);
    int result = 0;
    uint32_t blocks = (dir_size + ISO_LOGICAL_BLOCK - 1) / ISO_LOGICAL_BLOCK;
    for (uint32_t b = 0; b < blocks && !result; b++) {
        if (iso_read_block(dev, (uint64_t)dir_lba + b, block) != 0) { result = -1; break; }
        size_t limit = dir_size - b * ISO_LOGICAL_BLOCK;
        if (limit > ISO_LOGICAL_BLOCK) limit = ISO_LOGICAL_BLOCK;
        for (size_t off = 0; off < limit;) {
            uint8_t rec_len = block[off];
            if (!rec_len) break;                         /* padding to next logical block */
            if (rec_len < 34 || rec_len > limit - off) { result = -1; break; }
            uint8_t id_len = block[off + 32];
            if ((size_t)33 + id_len > rec_len) { result = -1; break; }
            if (id_len == 1 && (block[off + 33] == 0 || block[off + 33] == 1)) { off += rec_len; continue; }
            char rr[256];
            size_t rr_len = iso_rr_name(block + off, rec_len, rr, sizeof(rr));
            int match = rr_len ? !strcmp(rr, name) : 0;
            if (!match) match = iso_name_matches(block + off + 33, id_len, name);
            if (match) {
                uint8_t flags = block[off + 25];
                if (flags & 0x80) { result = -1; break; } /* multi-extent files are not used by this ISO */
                *lba_out = iso_le32(block + off + 2);
                *size_out = iso_le32(block + off + 10);
                *dir_out = (flags & 0x02) != 0;
                result = 1;
                break;
            }
            off += rec_len;
        }
    }
    if (lock > 0) kmutex_unlock(lock);
    return result;
}

static int iso_open_on_device(int dev, const char *path, boot_iso_file_t *out)
{
    uint8_t pvd[ISO_LOGICAL_BLOCK];
    if (iso_read_block(dev, ISO_PVD_LBA, pvd) != 0 || pvd[0] != 1 ||
        memcmp(pvd + 1, "CD001", 5) || pvd[6] != 1 ||
        iso_le16(pvd + 128) != ISO_LOGICAL_BLOCK)
        return 0;

    const uint8_t *root = pvd + 156;
    if (root[0] < 34 || root[32] != 1 || root[33] != 0 || !(root[25] & 0x02)) return 0;
    uint32_t dir_lba = iso_le32(root + 2), dir_size = iso_le32(root + 10);
    const char *p = path;
    while (*p == '/') p++;
    if (!*p) return 0;

    for (;;) {
        char component[ISO_MAX_COMPONENT];
        const char *slash = strchr(p, '/');
        size_t len = slash ? (size_t)(slash - p) : strlen(p);
        if (!len || len >= sizeof(component)) return 0;
        memcpy(component, p, len);
        component[len] = 0;

        uint32_t child_lba = 0, child_size = 0;
        int child_is_dir = 0;
        int found = iso_find_child(dev, dir_lba, dir_size, component,
                                   &child_lba, &child_size, &child_is_dir);
        if (found != 1) return 0;
        if (!slash) {
            if (child_is_dir) return 0;
            out->device = dev;
            out->start_sector = (uint64_t)child_lba * ISO_SECTORS_PER_BLOCK;
            out->size = child_size;
            return 1;
        }
        if (!child_is_dir) return 0;
        dir_lba = child_lba;
        dir_size = child_size;
        p = slash + 1;
    }
}

int boot_iso_open(const char *path, boot_iso_file_t *out)
{
    if (!path || !out) return -1;
    memset(out, 0, sizeof(*out));
    for (int dev = 0; dev < block_count(); dev++)
        if (iso_open_on_device(dev, path, out)) return 0;
    return -1;
}

int boot_iso_read(const boot_iso_file_t *file, uint64_t offset, void *buf, size_t len)
{
    if (!file || !buf || offset > file->size || len > file->size - offset) return -1;
    uint8_t *out = (uint8_t *)buf;
    uint8_t sector[512];
    size_t done = 0;
    while (done < len) {
        uint64_t pos = offset + done;
        uint64_t lba = file->start_sector + pos / 512;
        size_t sec_off = (size_t)(pos % 512);
        size_t remain = len - done;
        if (!sec_off && remain >= 512) {
            uint32_t sectors = (uint32_t)(remain / 512);
            if (sectors > 128) sectors = 128;
            if (block_read(file->device, lba, sectors, out + done) != 0) return -1;
            done += (size_t)sectors * 512;
        } else {
            if (block_read(file->device, lba, 1, sector) != 0) return -1;
            size_t n = 512 - sec_off;
            if (n > remain) n = remain;
            memcpy(out + done, sector + sec_off, n);
            done += n;
        }
    }
    return (int)done;
}
