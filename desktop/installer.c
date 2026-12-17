/*
 * Full-screen install wizard (included by desktop/ui_shell.c).
 *
 * A step rail on the left, one question per page on the right. Nothing on
 * any drive changes until the owner confirms the Review page; the
 * destructive work is done by kernel/installer.c.
 *
 * Kryzen OS is always installed whole: the built-in software (Debian
 * packages, developer tools, LibreOffice, Tor Browser) travels on the media
 * and goes onto the disk with the system. Media without it is incomplete
 * and the installer says so instead of installing half a system.
 *
 * Partitions: the boot partition is the EFI System Partition, FAT32 because
 * UEFI firmware reads nothing else; it also carries the built-in software
 * archive until the first start unpacks it. The system partition is
 * KryzenFS, the only file system the Kryzen kernel runs from.
 */

enum {
    INST_WELCOME,
    INST_LICENSE,
    INST_LANGUAGE,
    INST_TIMEZONE,
    INST_DISKS,
    INST_LAYOUT,
    INST_REVIEW,
    INST_PROGRESS,
    INST_ERROR,
    INST_COMPLETE,
};

typedef struct {
    int dev;
    block_info_t info;
    dm_disk_t disk;
} installer_disk_row_t;

typedef struct {
    uint64_t start;
    uint64_t end;
} installer_gap_t;

/* Languages offered at install time. Kryzen's own screens are written in
 * English; what this choice really sets is the system locale the Linux layer
 * and its programs run under, plus sensible keyboard and time zone defaults. */
typedef struct {
    const char *name;        /* shown in the list */
    const char *locale;      /* LANG= for the Linux layer */
    const char *kbd;         /* keyboard layout id to preselect */
    int         tz;          /* index into installer_zones */
} installer_lang_t;

static const installer_lang_t installer_langs[] = {
    { "English (United States)", "en_US.UTF-8", "us", 4 },
    { "English (United Kingdom)", "en_GB.UTF-8", "uk", 8 },
    { "Deutsch (German)",        "de_DE.UTF-8", "de", 9 },
    { "Francais (French)",       "fr_FR.UTF-8", "fr", 9 },
    { "Espanol (Spanish)",       "es_ES.UTF-8", "es", 9 },
};
#define INSTALLER_LANG_COUNT ((int)(sizeof(installer_langs) / sizeof(installer_langs[0])))

typedef struct { const char *name; int32_t offset; } installer_zone_t;

/* Whole-hour zones, enough to cover the inhabited world without a tzdata
 * database. Daylight saving is not applied: the owner picks the offset in
 * force where they are. */
static const installer_zone_t installer_zones[] = {
    { "UTC-10:00  Hawaii",                          -10 * 3600 },
    { "UTC-08:00  Pacific Time (US & Canada)",       -8 * 3600 },
    { "UTC-07:00  Mountain Time (US & Canada)",      -7 * 3600 },
    { "UTC-06:00  Central Time (US & Canada)",       -6 * 3600 },
    { "UTC-05:00  Eastern Time (US & Canada)",       -5 * 3600 },
    { "UTC-04:00  Atlantic, Santiago",               -4 * 3600 },
    { "UTC-03:00  Sao Paulo, Buenos Aires",          -3 * 3600 },
    { "UTC+00:00  London, Lisbon, Accra",                     0 },
    { "UTC+01:00  Berlin, Paris, Madrid, Lagos",      1 * 3600 },
    { "UTC+02:00  Cairo, Johannesburg, Athens",       2 * 3600 },
    { "UTC+03:00  Nairobi, Kampala, Moscow",          3 * 3600 },
    { "UTC+04:00  Dubai, Baku",                       4 * 3600 },
    { "UTC+05:30  India",                       5 * 3600 + 1800 },
    { "UTC+07:00  Bangkok, Jakarta",                  7 * 3600 },
    { "UTC+08:00  Singapore, Beijing, Perth",         8 * 3600 },
    { "UTC+09:00  Tokyo, Seoul",                      9 * 3600 },
    { "UTC+10:00  Sydney, Brisbane",                 10 * 3600 },
    { "UTC+12:00  Auckland",                         12 * 3600 },
};
#define INSTALLER_ZONE_COUNT ((int)(sizeof(installer_zones) / sizeof(installer_zones[0])))

#define INSTALLER_LIST_ROWS 8          /* rows visible in a scrolling list */
#define INSTALLER_DISK_ROWS 5          /* drives shown on the drive page */

static struct {
    int page;
    int lang;                  /* installer_langs index */
    int kbd;                   /* kbd_layout_* index */
    int zone;                  /* installer_zones index */
    int zone_top;              /* first visible row of the zone list */
    int zone_chosen;           /* the owner picked a zone: no more guessing */
    int accepted;              /* the terms were accepted */
    char kbd_try[48];          /* the try-the-layout box on the language page */
    int has_software;          /* the media carries the built-in software */
    int disk_count;
    int selected;
    int efi_size_mb;           /* boot partition: boot files + the software archive */
    int required_data_mb;      /* system partition minimum */
    int manual;
    int gap_count;
    int gap_selected;
    int existing_efi_part;         /* GPT partition number, 0 = create a new ESP */
    int data_size_gb;              /* 0 = use the largest size that fits */
    char error[128];
    installer_disk_row_t disks[8];
    installer_gap_t gaps[DM_MAX_PARTS + 1];
} ins;

static void installer_select_disk(int index);

/* ---- Sizes and layout rules --------------------------------------------- */
static uint64_t installer_align_up(uint64_t sector)
{
    return (sector + 2047ull) & ~2047ull;
}

static void installer_fmt_size(char *out, size_t n, uint64_t mb)
{
    if (mb >= 10240) snprintf(out, n, "%llu GB", (unsigned long long)(mb / 1024));
    else if (mb >= 1024) snprintf(out, n, "%llu.%llu GB", (unsigned long long)(mb / 1024),
                                  (unsigned long long)(mb % 1024 * 10 / 1024));
    else snprintf(out, n, "%llu MB", (unsigned long long)mb);
}

/* An existing EFI partition Kryzen can share: FAT, and big enough for the
 * boot files and the built-in software archive (a Windows ESP of 100 MB is
 * not; a new one is made in the free space instead). */
static int installer_efi_partition_supported(const dm_part_t *part)
{
    return part && part->efi_system &&
           (!strcmp(part->fs, "FAT32") || !strcmp(part->fs, "FAT16")) &&
           part->sectors >= (uint64_t)ins.efi_size_mb * 2048ull;
}

static int installer_media_has_offline_layers(void)
{
    const void *payload = NULL;
    size_t payload_size = 0;
    if (kernel_installer_payload(3, &payload, &payload_size) == 0 && payload_size > 1024)
        return 1;
    boot_iso_file_t iso;
    return boot_iso_open("/boot/kryzen-layers.tar", &iso) == 0 && iso.size > 1024;
}

static int installer_minimum_data_mb(void)
{
    return ins.required_data_mb ? ins.required_data_mb : 8192;
}

/* The smallest drive a guided install fits on, in MB. */
static uint64_t installer_disk_min_mb(void)
{
    return 1ull + (uint64_t)ins.efi_size_mb + (uint64_t)installer_minimum_data_mb() + 1ull;
}

static int installer_first_efi_partition(const installer_disk_row_t *row)
{
    if (!row || row->disk.scheme != DM_GPT) return 0;
    for (int i = 0; i < row->disk.nparts; i++)
        if (installer_efi_partition_supported(&row->disk.parts[i]))
            return row->disk.parts[i].num;
    return 0;
}


static void installer_cycle_efi_partition(int direction)
{
    if (ins.selected < 0 || ins.selected >= ins.disk_count) return;
    installer_disk_row_t *row = &ins.disks[ins.selected];
    int indices[DM_MAX_PARTS], count = 0, current = -1;
    for (int i = 0; i < row->disk.nparts; i++) {
        if (!installer_efi_partition_supported(&row->disk.parts[i])) continue;
        indices[count] = row->disk.parts[i].num;
        if (indices[count] == ins.existing_efi_part) current = count;
        count++;
    }
    if (!count) { ins.existing_efi_part = 0; return; }
    if (current < 0) current = direction > 0 ? -1 : 0;
    current = (current + direction + count) % count;
    ins.existing_efi_part = indices[current];
}

static void installer_find_gaps(void)
{
    ins.gap_count = 0;
    ins.gap_selected = 0;
    if (ins.selected < 0 || ins.selected >= ins.disk_count) return;
    installer_disk_row_t *row = &ins.disks[ins.selected];
    if (row->disk.scheme != DM_GPT || row->disk.sectors < 4096) return;

    uint64_t cursor = 34;
    uint64_t last_usable = row->disk.sectors - 34;
    for (int i = 0; i < row->disk.nparts; i++) {
        dm_part_t *p = &row->disk.parts[i];
        uint64_t start = installer_align_up(cursor);
        if (p->start > start && p->start - 1 >= start &&
            ins.gap_count < DM_MAX_PARTS + 1) {
            ins.gaps[ins.gap_count++] = (installer_gap_t){ start, p->start - 1 };
        }
        uint64_t end = p->start + p->sectors;
        if (end > cursor) cursor = end;
    }
    uint64_t start = installer_align_up(cursor);
    if (last_usable >= start && ins.gap_count < DM_MAX_PARTS + 1)
        ins.gaps[ins.gap_count++] = (installer_gap_t){ start, last_usable };
}

static uint64_t installer_manual_max_mb(void)
{
    if (ins.gap_selected < 0 || ins.gap_selected >= ins.gap_count) return 0;
    installer_gap_t *gap = &ins.gaps[ins.gap_selected];
    uint64_t data_start = ins.existing_efi_part
        ? installer_align_up(gap->start)
        : installer_align_up(gap->start + (uint64_t)ins.efi_size_mb * 2048ull);
    if (data_start > gap->end) return 0;
    uint64_t max_mb = (gap->end - data_start + 1) / 2048ull;
    return max_mb > 65536 ? 65536 : max_mb;
}

static uint64_t installer_manual_data_mb(void)
{
    uint64_t max_mb = installer_manual_max_mb();
    uint64_t chosen = ins.data_size_gb > 0 && (uint64_t)ins.data_size_gb * 1024ull <= max_mb
                    ? (uint64_t)ins.data_size_gb * 1024ull : max_mb;
    return chosen >= (uint64_t)installer_minimum_data_mb() ? chosen : 0;
}

static uint64_t installer_guided_data_mb(const installer_disk_row_t *row)
{
    if (!row || row->info.sectors < 34) return 0;
    uint64_t data_start = installer_align_up(2048ull + (uint64_t)ins.efi_size_mb * 2048ull);
    uint64_t last_usable = row->info.sectors - 34;
    if (data_start > last_usable) return 0;
    uint64_t mb = (last_usable - data_start + 1) / 2048ull;
    return mb > 65536 ? 65536 : mb;
}

static int installer_disk_fits(const installer_disk_row_t *row)
{
    return installer_guided_data_mb(row) >= (uint64_t)installer_minimum_data_mb();
}

/* The chosen layout leaves room for the system partition: the built-in
 * software is about 4.5 GB once unpacked, plus Tor Browser's data, Wine's
 * drive C: and the owner's own files. */
static int installer_layout_ok(const installer_disk_row_t *row)
{
    uint64_t need = (uint64_t)installer_minimum_data_mb();
    return ins.manual ? installer_manual_data_mb() >= need
                      : installer_guided_data_mb(row) >= need;
}

static installer_disk_row_t *installer_row(void)
{
    return ins.selected >= 0 && ins.selected < ins.disk_count ? &ins.disks[ins.selected] : NULL;
}

static int installer_manual_available(const installer_disk_row_t *row)
{
    return row && row->disk.scheme == DM_GPT && ins.gap_count > 0;
}

static void installer_scan_disks(void)
{
    ins.disk_count = 0;
    ins.selected = -1;
    for (int dev = 0; dev < block_count() && ins.disk_count < 8; dev++) {
        block_info_t info;
        if (block_get_info(dev, &info) != 0) continue;
        /* The live installer is loaded from removable media. Keep those
         * devices visible to the OS but out of the install target list. */
        if (!strncmp(info.name, "usb", 3) || !strncmp(info.name, "cd", 2)) continue;
        installer_disk_row_t *row = &ins.disks[ins.disk_count];
        memset(row, 0, sizeof(*row));
        row->dev = dev;
        row->info = info;
        if (dm_disk_info(dev, &row->disk) != 0) continue;
        if (row->disk.scheme == DM_UNREADABLE) continue;
        for (int a = 1; a < row->disk.nparts; a++) {
            dm_part_t part = row->disk.parts[a];
            int b = a - 1;
            while (b >= 0 && row->disk.parts[b].start > part.start) {
                row->disk.parts[b + 1] = row->disk.parts[b];
                b--;
            }
            row->disk.parts[b + 1] = part;
        }
        ins.disk_count++;
    }
    int first = 0;                                  /* preselect the first drive that is big enough */
    for (int i = 0; i < ins.disk_count; i++) if (installer_disk_fits(&ins.disks[i])) { first = i; break; }
    if (ins.disk_count) installer_select_disk(first);
}

static void installer_select_disk(int index)
{
    if (index < 0 || index >= ins.disk_count) return;
    ins.selected = index;
    ins.manual = 0;
    ins.existing_efi_part = 0;
    ins.data_size_gb = 0;
    installer_find_gaps();
}

/* What can be installed from this media on this firmware. */
static int installer_media_ok(int *kernel_ok, int *efi_ok, int *bios_ok)
{
    int k, e, b;
    installer_media_check(&k, &e, &b);
    if (kernel_ok) *kernel_ok = k;
    if (efi_ok) *efi_ok = e;
    if (bios_ok) *bios_ok = b;
    return k && e && ins.has_software;
}

static int installer_ready(void)
{
    return installer_media_ok(NULL, NULL, NULL) && ins.disk_count > 0;
}

/* ---- Geometry shared by drawing and clicks ------------------------------- */
#define INS_RAIL_W   196
#define INS_BTN_H    44
#define INS_BACK_W   112
#define INS_NEXT_W   220

static void installer_geometry(int *x, int *y, int *w, int *h)
{
    wizard_rect(x, y, w, h);
}

/* The page's content column: left edge, top (below the title) and width. */
static void ins_content(int *cx, int *cy, int *cw)
{
    int x, y, w, h;
    installer_geometry(&x, &y, &w, &h);
    *cx = x + INS_RAIL_W + 28;
    *cy = y + 112;
    *cw = w - INS_RAIL_W - 28 - 32;
}

/* Footer buttons: Back (left of the content), the main action (right). */
static void ins_footer(int *back_x, int *next_x, int *by)
{
    int x, y, w, h, cx, cy, cw;
    installer_geometry(&x, &y, &w, &h);
    ins_content(&cx, &cy, &cw);
    *back_x = cx;
    *next_x = x + w - 32 - INS_NEXT_W;
    *by = y + h - 66;
}

static int ins_hit_back(int mx, int my)
{
    int bx, nx, by;
    ins_footer(&bx, &nx, &by);
    return ui_hit(mx, my, bx, by, INS_BACK_W, INS_BTN_H);
}

static int ins_hit_next(int mx, int my)
{
    int bx, nx, by;
    ins_footer(&bx, &nx, &by);
    return ui_hit(mx, my, nx, by, INS_NEXT_W, INS_BTN_H);
}

static void ins_buttons(int back, const char *next, int next_enabled, int arrow)
{
    int bx, nx, by;
    ins_footer(&bx, &nx, &by);
    if (back) fs_secondary(bx, by, INS_BACK_W, INS_BTN_H, "Back", 1);
    if (next) fs_primary(nx, by, INS_NEXT_W, INS_BTN_H, next, next_enabled, arrow);
}

/* ---- Drawing -------------------------------------------------------------- */
#define INS_ACCENT   0x0036B4FF
#define INS_BOOT_COL 0x0036B4FF
#define INS_SYS_COL  0x008C6CFF
#define INS_KEEP_COL 0x00606A8C
#define INS_FREE_COL 0x002A3050

static const char *const installer_step_names[] = {
    "Welcome", "Terms", "Language", "Time zone", "Drive", "Installation type", "Review", "Install",
    "Your account", "Finish",
};
#define INSTALLER_STEPS ((int)(sizeof(installer_step_names) / sizeof(installer_step_names[0])))

static int installer_step(int page)
{
    switch (page) {
    case INST_WELCOME:  return 0;
    case INST_LICENSE:  return 1;
    case INST_LANGUAGE: return 2;
    case INST_TIMEZONE: return 3;
    case INST_DISKS:    return 4;
    case INST_LAYOUT:   return 5;
    case INST_REVIEW:   return 6;
    case INST_COMPLETE: return 9;             /* the account step (login.c) is between */
    default:            return 7;
    }
}

static void ins_rail(int x, int y, int h)
{
    fb_blend_rounded_rect(x + 18, y + 20, INS_RAIL_W - 8, h - 40, 14, 0x000A0E22, 110);
    icon_kryzen_logo(x + 34, y + 38, 34);
    fb_text(x + 78, y + 40, "Kryzen OS", FS_WHITE, FONT_MEDIUM_BOLD);
    fb_text(x + 78, y + 62, "Installer", FS_DIM, FONT_UI);
    fb_blend_rect(x + 32, y + 92, INS_RAIL_W - 36, 1, 0x00FFFFFF, 30);
    int cur = installer_step(ins.page);
    int done_all = 0;                         /* on the last page Finish is the current step */
    int pitch = (h - 136) / INSTALLER_STEPS;
    if (pitch > 44) pitch = 44;
    for (int i = 0; i < INSTALLER_STEPS; i++) {
        int sy = y + 110 + i * pitch;
        int cx = x + 46, cy = sy + 12;
        int done = i < cur || done_all, now = i == cur && !done_all;
        if (i + 1 < INSTALLER_STEPS)
            fb_blend_rect(cx - 1, cy + 13, 2, pitch - 26, 0x00FFFFFF, done ? 90 : 34);
        if (done) {
            fb_fill_circle(cx, cy, 12, INS_ACCENT);
            glyph_draw(GLYPH_CHECK, cx - 7, cy - 7, 14, 0x00FFFFFF, INS_ACCENT);
        } else {
            fb_fill_circle(cx, cy, 12, now ? INS_ACCENT : 0x00505A7C);
            fb_fill_circle(cx, cy, 10, now ? 0x00163A6C : 0x00141830);
            char num[4];
            snprintf(num, sizeof(num), "%d", i + 1);
            fs_text_center(cx - 12, cy - 8, 24, num, now ? FS_WHITE : FS_FAINT, FONT_UI);
        }
        fb_text(x + 68, sy + 4, installer_step_names[i], now ? FS_WHITE : done ? FS_DIM : FS_FAINT,
                now ? FONT_UI_BOLD : FONT_UI);
    }
}

/* A row with a glyph, a bold title and a dim line under it. */
static void ins_feature(int x, int y, int w, glyph_id_t g, const char *title, const char *line, uint32_t line_col)
{
    fs_card(x, y, w, 60, 0);
    fb_blend_rounded_rect(x + 14, y + 12, 36, 36, 10, INS_ACCENT, 40);
    glyph_draw(g, x + 21, y + 19, 22, UI_NEON_CYAN, 0);
    fb_text(x + 64, y + 10, title, FS_WHITE, FONT_MEDIUM_BOLD);
    fs_text_fit(x + 64, y + 34, w - 80, line, line_col, FONT_UI);
}

/* Label on the left, value on the right (review page). */
static void ins_kv(int x, int y, int w, const char *label, const char *value, uint32_t col)
{
    fb_text(x, y, label, FS_DIM, FONT_UI);
    fs_text_fit(x + 150, y, w - 150, value, col, FONT_UI);
}

static void ins_radio(int cx, int cy, int on, int enabled)
{
    fb_fill_circle(cx, cy, 10, on ? INS_ACCENT : enabled ? 0x00808AAC : 0x00404864);
    fb_fill_circle(cx, cy, 8, 0x00121630);
    if (on) fb_fill_circle(cx, cy, 5, INS_ACCENT);
}

/* One proportional segment of the partition bar; returns the next x. */
static int ins_bar_seg(int x, int y, int w, int h, uint32_t col, int alpha)
{
    if (w <= 0) return x;
    fb_blend_rect(x, y, w, h, col, (uint8_t)alpha);
    fb_blend_rect(x + w - 1, y, 1, h, 0x00000000, 160);
    return x + w;
}

static void ins_legend(int x, int y, int w, uint32_t col, const char *text, const char *note)
{
    fb_fill_rounded_rect(x, y + 3, 12, 12, 3, col);
    int tw = fb_text_width_font(text, FONT_UI_BOLD);
    fb_text(x + 22, y, text, FS_WHITE, FONT_UI_BOLD);
    if (note) fs_text_fit(x + 30 + tw, y, w - 30 - tw, note, FS_DIM, FONT_UI);
}

/* The planned layout of the selected drive, as a bar and a legend. */
static void ins_partition_plan(int cx, int y, int cw, const installer_disk_row_t *row)
{
    int bar_h = 26;
    fb_blend_rounded_rect(cx, y, cw, bar_h, 6, INS_FREE_COL, 200);
    if (!row || !row->info.sectors) return;
    uint64_t total = row->info.sectors;
    char a[24], b[24], line[96];
    int lx = y + bar_h + 14;
    if (!ins.manual) {
        uint64_t efi = (uint64_t)ins.efi_size_mb * 2048ull, data = installer_guided_data_mb(row) * 2048ull;
        int we = (int)((uint64_t)cw * efi / total), wd = (int)((uint64_t)cw * data / total);
        if (we < 8) we = 8;
        if (we + wd > cw) wd = cw - we;
        int px = ins_bar_seg(cx, y, we, bar_h, INS_BOOT_COL, 230);
        ins_bar_seg(px, y, wd, bar_h, INS_SYS_COL, 230);
        installer_fmt_size(a, sizeof(a), (uint64_t)ins.efi_size_mb);
        snprintf(line, sizeof(line), "Boot  %s", a);
        ins_legend(cx, lx, cw, INS_BOOT_COL, line, "EFI System  \x80  FAT32  \x80  new");
        installer_fmt_size(b, sizeof(b), installer_guided_data_mb(row));
        snprintf(line, sizeof(line), "System  %s", b);
        ins_legend(cx, lx + 24, cw, INS_SYS_COL, line, "KryzenFS  \x80  new");
        uint64_t used = 1ull + (uint64_t)ins.efi_size_mb + installer_guided_data_mb(row);
        if (total / 2048 > used + 64) {
            installer_fmt_size(a, sizeof(a), total / 2048 - used);
            snprintf(line, sizeof(line), "Free  %s", a);
            ins_legend(cx, lx + 48, cw, INS_FREE_COL + 0x00303030, line, "left unallocated (KryzenFS volumes go up to 64 GB)");
        }
        return;
    }
    /* free-space install: what is kept, and what is added in the chosen region */
    for (int i = 0; i < row->disk.nparts; i++) {
        const dm_part_t *p = &row->disk.parts[i];
        int px = cx + (int)((uint64_t)cw * p->start / total), pw = (int)((uint64_t)cw * p->sectors / total);
        if (pw < 3) pw = 3;
        int is_boot = ins.existing_efi_part && p->num == ins.existing_efi_part;
        ins_bar_seg(px, y, pw, bar_h, is_boot ? INS_BOOT_COL : INS_KEEP_COL, is_boot ? 230 : 200);
    }
    if (ins.gap_count && ins.gap_selected < ins.gap_count) {
        const installer_gap_t *g = &ins.gaps[ins.gap_selected];
        uint64_t at = g->start;
        if (!ins.existing_efi_part) {
            uint64_t efi = (uint64_t)ins.efi_size_mb * 2048ull;
            int we = (int)((uint64_t)cw * efi / total);
            ins_bar_seg(cx + (int)((uint64_t)cw * at / total), y, we < 6 ? 6 : we, bar_h, INS_BOOT_COL, 230);
            at += efi;
        }
        uint64_t data = installer_manual_data_mb() * 2048ull;
        int wd = (int)((uint64_t)cw * data / total);
        ins_bar_seg(cx + (int)((uint64_t)cw * at / total), y, wd < 6 ? 6 : wd, bar_h, INS_SYS_COL, 230);
    }
    if (ins.existing_efi_part) {
        snprintf(line, sizeof(line), "Boot  partition %d", ins.existing_efi_part);
        ins_legend(cx, lx, cw, INS_BOOT_COL, line, "existing EFI System, FAT32  \x80  its files are kept");
    } else {
        installer_fmt_size(a, sizeof(a), (uint64_t)ins.efi_size_mb);
        snprintf(line, sizeof(line), "Boot  %s", a);
        ins_legend(cx, lx, cw, INS_BOOT_COL, line, "EFI System  \x80  FAT32  \x80  new");
    }
    installer_fmt_size(b, sizeof(b), installer_manual_data_mb());
    snprintf(line, sizeof(line), "System  %s", installer_manual_data_mb() ? b : "-");
    ins_legend(cx, lx + 24, cw, INS_SYS_COL, line, "KryzenFS  \x80  new, in the free space");
    snprintf(line, sizeof(line), "Kept  %d partition%s", row->disk.nparts, row->disk.nparts == 1 ? "" : "s");
    ins_legend(cx, lx + 48, cw, INS_KEEP_COL, line, "untouched");
}

static void installer_draw(void)
{
    int x, y, w, h, cx, cy, cw;
    installer_geometry(&x, &y, &w, &h);
    ins_content(&cx, &cy, &cw);
    wizard_frame("Kryzen Installer");
    ins_rail(x, y, h);

    installer_disk_row_t *row = installer_row();
    char drive_name[96] = "the selected drive";
    if (row) snprintf(drive_name, sizeof(drive_name), "%s", row->info.model[0] ? row->info.model : row->info.name);

    const char *title = "Install Kryzen OS", *detail = "A few questions, then the installer does the rest";
    char detail_buf[160];
    switch (ins.page) {
    case INST_LICENSE:  title = "Terms and privacy"; detail = "Please read these and accept them to continue"; break;
    case INST_LANGUAGE: title = "Language and keyboard"; detail = "The system language, and the layout printed on your keys"; break;
    case INST_TIMEZONE: title = "Time zone"; detail = "The clock on this computer keeps the zone you pick"; break;
    case INST_DISKS:    title = "Choose a drive"; detail = "Where Kryzen OS will live"; break;
    case INST_LAYOUT:
        title = "Installation type";
        snprintf(detail_buf, sizeof(detail_buf), "How Kryzen OS uses %s", drive_name);
        detail = detail_buf;
        break;
    case INST_REVIEW:   title = "Ready to install"; detail = "Check your choices. Nothing has been changed yet."; break;
    case INST_PROGRESS: title = "Installing Kryzen OS"; detail = "This takes a few minutes"; break;
    case INST_ERROR:    title = "The installation stopped"; detail = "The installer stopped safely at the step below"; break;
    case INST_COMPLETE: title = "Kryzen OS is installed"; detail = "Restart to start using it"; break;
    default: break;
    }
    fb_text(cx, y + 30, title, FS_WHITE, FONT_TITLE);
    fs_text_fit(cx, y + 64, cw, detail, FS_DIM, FONT_UI);
    fb_blend_rect(cx, y + 94, cw, 1, 0x00FFFFFF, 30);
    if (ins.page != INST_PROGRESS) fs_tray();

    switch (ins.page) {
    case INST_WELCOME:
        ins_feature(cx, cy, cw, GLYPH_DISPLAY, "The Kryzen desktop",
                    "Files, Terminal, Settings, and an AI controller that stays off until you set it up", FS_DIM);
        ins_feature(cx, cy + 70, cw, GLYPH_GRID, "Built-in software, installed with the system",
                    ins.has_software ? "Python, Java, Go, C/C++, Rust, LibreOffice, Tor Browser and more, all offline"
                                     : "Missing from this installer media: rebuild it with make layers and make iso",
                    ins.has_software ? FS_DIM : T(DANGER));
        ins_feature(cx, cy + 140, cw, GLYPH_POWER, "Starts on any PC",
                    "UEFI and legacy BIOS boot loaders, read back and verified after writing", FS_DIM);
        ins_feature(cx, cy + 210, cw, GLYPH_PADLOCK, "Private by default",
                    "No telemetry: nothing about you leaves this computer", FS_DIM);
        fs_text_fit(cx, cy + 290, cw, "Nothing on your drives changes until you confirm on the Review step.", FS_FAINT, FONT_UI);
        ins_buttons(0, "Install Kryzen OS", 1, 1);
        break;

    case INST_LICENSE:
        fs_card(cx, cy, cw, 296, 0);
        fb_text(cx + 22, cy + 18, "Kryzen OS terms", FS_WHITE, FONT_UI_BOLD);
        fs_paragraph(cx + 22, cy + 44, cw - 44,
                     "Kryzen OS is provided as it is, with no warranty. Installing erases the partitions you choose, "
                     "and you are responsible for having a copy of anything on them that matters.", FS_DIM, FONT_UI, 20);
        fb_text(cx + 22, cy + 120, "Privacy", FS_WHITE, FONT_UI_BOLD);
        fs_paragraph(cx + 22, cy + 146, cw - 44,
                     "Kryzen OS collects no telemetry and sends nothing about you anywhere. It starts with no AI: "
                     "nothing listens to the microphone until you set one up yourself in Settings.", FS_DIM, FONT_UI, 20);
        fs_paragraph(cx + 22, cy + 222, cw - 44,
                     "The Debian packages and Tor Browser built into this media keep their own licences, which are "
                     "installed alongside them.", FS_DIM, FONT_UI, 20);
        fs_chip(cx, cy + 312, 26, 26, "", ins.accepted);
        if (ins.accepted) glyph_draw(GLYPH_CHECK, cx + 4, cy + 316, 18, 0x00FFFFFF, 0);
        fb_text(cx + 38, cy + 316, "I accept these terms", ins.accepted ? FS_WHITE : FS_DIM, FONT_UI);
        ins_buttons(1, "Continue", ins.accepted, 1);
        break;

    case INST_LANGUAGE: {
        int half = (cw - 16) / 2, kx = cx + half + 16;
        fb_text(cx, cy, "System language", FS_WHITE, FONT_UI_BOLD);
        fb_text(kx, cy, "Keyboard layout", FS_WHITE, FONT_UI_BOLD);
        for (int i = 0; i < INSTALLER_LANG_COUNT; i++) {
            int ry = cy + 26 + i * 36;
            fs_card(cx, ry, half, 32, i == ins.lang);
            fs_text_fit(cx + 16, ry + 8, half - 24, installer_langs[i].name, i == ins.lang ? FS_WHITE : FS_DIM, FONT_UI);
        }
        for (int i = 0; i < kbd_layout_count() && i < 6; i++) {
            int ry = cy + 26 + i * 36;
            fs_card(kx, ry, half, 32, i == ins.kbd);
            fs_text_fit(kx + 16, ry + 8, half - 24, kbd_layout_name(i), i == ins.kbd ? FS_WHITE : FS_DIM, FONT_UI);
        }
        fs_card(cx, cy + 250, cw, 78, 0);
        fb_text(cx + 18, cy + 262, "Try the layout", FS_DIM, FONT_UI);
        fs_field(cx + 18, cy + 286, cw - 36, 30, ins.kbd_try, (int)strlen(ins.kbd_try), 0,
                 "type here: the keys you press appear as this layout reads them", 1, -1);
        fs_text_fit(cx, cy + 340, cw, "Kryzen's own screens are in English; the language sets the locale Linux programs use.", FS_FAINT, FONT_UI);
        ins_buttons(1, "Continue", 1, 1);
        break;
    }

    case INST_TIMEZONE: {
        for (int r = 0; r < INSTALLER_LIST_ROWS; r++) {
            int i = ins.zone_top + r;
            if (i >= INSTALLER_ZONE_COUNT) break;
            int ry = cy + r * 36;
            fs_card(cx, ry, cw, 32, i == ins.zone);
            fs_text_fit(cx + 16, ry + 8, cw - 32, installer_zones[i].name, i == ins.zone ? FS_WHITE : FS_DIM, FONT_UI);
        }
        int ly = cy + INSTALLER_LIST_ROWS * 36 + 4;
        fs_chip(cx, ly, 100, 28, "Earlier", ins.zone_top > 0);
        fs_chip(cx + 110, ly, 100, 28, "Later", ins.zone_top + INSTALLER_LIST_ROWS < INSTALLER_ZONE_COUNT);
        {
            char line[112];
            int32_t off = installer_zones[ins.zone].offset;
            int mins = (off < 0 ? -off : off) / 60;
            snprintf(line, sizeof(line), "The clock will read UTC%c%02d:%02d.", off < 0 ? '-' : '+', mins / 60, mins % 60);
            fs_text_fit(cx + 226, ly + 6, cw - 226, line, FS_DIM, FONT_UI);
        }
        ins_buttons(1, "Continue", 1, 1);
        break;
    }

    case INST_DISKS: {
        int kernel_ok, efi_ok, bios_ok;
        int media_ok = installer_media_ok(&kernel_ok, &efi_ok, &bios_ok);
        int ly = cy;
        if (!media_ok) {
            fs_card(cx, ly, cw, 58, 0);
            glyph_draw(GLYPH_WARNING, cx + 16, ly + 18, 22, T(DANGER), 0);
            fs_text_fit(cx + 50, ly + 10, cw - 66, "This installer media is incomplete", T(DANGER), FONT_UI_BOLD);
            fs_text_fit(cx + 50, ly + 32, cw - 66,
                        !kernel_ok || !efi_ok ? "The kernel or the UEFI boot loader is missing. Rebuild it with make iso."
                                              : "The built-in software is missing. Rebuild it with make layers and make iso.",
                        FS_DIM, FONT_UI);
            ly += 70;
        }
        char need[24], line[160];
        installer_fmt_size(need, sizeof(need), installer_disk_min_mb());
        if (!ins.disk_count) {
            fb_text(cx, ly + 10, "No internal drive found", T(WARN), FONT_MEDIUM_BOLD);
            snprintf(line, sizeof(line), "Connect a drive of %s or more and choose Rescan. The installer media itself is not listed.", need);
            fs_paragraph(cx, ly + 40, cw, line, FS_DIM, FONT_UI, 20);
        }
        for (int i = 0; i < ins.disk_count && i < INSTALLER_DISK_ROWS; i++) {
            installer_disk_row_t *r = &ins.disks[i];
            int ry = ly + i * 72, fits = installer_disk_fits(r);
            fs_card(cx, ry, cw, 64, i == ins.selected);
            glyph_draw(GLYPH_DISK, cx + 18, ry + 18, 28, i == ins.selected ? UI_NEON_CYAN : FS_DIM, 0);
            char size[24], sub[96];
            installer_fmt_size(size, sizeof(size), r->info.sectors / 2048);
            int sw = fb_text_width_font(size, FONT_MEDIUM_BOLD);
            fs_text_fit(cx + 62, ry + 11, cw - 92 - sw, r->info.model[0] ? r->info.model : "Internal drive", FS_WHITE, FONT_MEDIUM_BOLD);
            fb_text(cx + cw - 18 - sw, ry + 11, size, FS_WHITE, FONT_MEDIUM_BOLD);
            if (r->disk.scheme == DM_GPT || r->disk.scheme == DM_MBR)
                snprintf(sub, sizeof(sub), "%s  \x80  %s  \x80  %d partition%s", r->info.name, r->disk.scheme == DM_GPT ? "GPT" : "MBR",
                         r->disk.nparts, r->disk.nparts == 1 ? "" : "s");
            else snprintf(sub, sizeof(sub), "%s  \x80  empty", r->info.name);
            const char *badge = fits ? "Big enough" : "Too small";
            int bw = fb_text_width_font(badge, FONT_UI);
            fs_text_fit(cx + 62, ry + 38, cw - 100 - bw, sub, FS_DIM, FONT_UI);
            fb_text(cx + cw - 18 - bw, ry + 38, badge, fits ? T(OK) : T(DANGER), FONT_UI);
        }
        if (ins.disk_count) {
            int ny = ly + (ins.disk_count < INSTALLER_DISK_ROWS ? ins.disk_count : INSTALLER_DISK_ROWS) * 72 + 4;
            snprintf(line, sizeof(line), "Kryzen OS with its built-in software needs a drive of %s or more: "
                     "a %d GB boot partition and at least %d GB for the system.", need, ins.efi_size_mb / 1024,
                     installer_minimum_data_mb() / 1024);
            fs_paragraph(cx, ny, cw, line, row && !installer_disk_fits(row) ? T(WARN) : FS_FAINT, FONT_UI, 19);
        }
        int bx, nx, by;
        ins_footer(&bx, &nx, &by);
        fs_secondary(bx + INS_BACK_W + 12, by, INS_BACK_W, INS_BTN_H, "Rescan", 1);
        ins_buttons(1, "Continue", installer_ready() && row &&
                    (installer_disk_fits(row) || installer_manual_available(row)), 1);
        break;
    }

    case INST_LAYOUT: {
        int manual_ok = installer_manual_available(row);
        const char *opt_t[2] = { "Erase the drive and install Kryzen OS", "Install in free space" };
        const char *opt_d[2] = {
            "Deletes everything on this drive and gives it to Kryzen OS",
            manual_ok ? "Keeps every existing partition; Kryzen OS uses unallocated space"
                      : "Not available: this drive has no unallocated GPT space",
        };
        for (int i = 0; i < 2; i++) {
            int ry = cy + i * 64, on = ins.manual == i, enabled = i == 0 || manual_ok;
            fs_card(cx, ry, cw, 56, on);
            ins_radio(cx + 24, ry + 28, on, enabled);
            fb_text(cx + 46, ry + 9, opt_t[i], enabled ? FS_WHITE : FS_FAINT, FONT_MEDIUM_BOLD);
            fs_text_fit(cx + 46, ry + 33, cw - 62, opt_d[i], enabled ? FS_DIM : FS_FAINT, FONT_UI);
        }
        fb_text(cx, cy + 136, "Partitions", FS_WHITE, FONT_UI_BOLD);
        ins_partition_plan(cx, cy + 160, cw, row);
        int ty = cy + 266;
        if (ins.manual) {
            char line[96], a[24];
            fb_text(cx, ty + 6, "Free space", FS_DIM, FONT_UI);
            fs_chip(cx + 120, ty, 84, 28, "Previous", 0);
            fs_chip(cx + 210, ty, 84, 28, "Next", 0);
            if (ins.gap_count && ins.gap_selected < ins.gap_count) {
                installer_fmt_size(a, sizeof(a), (ins.gaps[ins.gap_selected].end - ins.gaps[ins.gap_selected].start + 1) / 2048);
                snprintf(line, sizeof(line), "region %d of %d  \x80  %s", ins.gap_selected + 1, ins.gap_count, a);
            } else snprintf(line, sizeof(line), "no free region");
            fs_text_fit(cx + 304, ty + 6, cw - 304, line, FS_DIM, FONT_UI);
            fb_text(cx, ty + 42, "System size", FS_DIM, FONT_UI);
            fs_chip(cx + 120, ty + 36, 64, 28, "- 1 GB", 0);
            fs_chip(cx + 190, ty + 36, 64, 28, "+ 1 GB", 0);
            fs_chip(cx + 260, ty + 36, 58, 28, "Max", ins.data_size_gb == 0);
            installer_fmt_size(a, sizeof(a), installer_manual_data_mb() ? installer_manual_data_mb() : installer_manual_max_mb());
            fs_text_fit(cx + 330, ty + 42, cw - 330, a, FS_WHITE, FONT_UI);
            fb_text(cx, ty + 78, "Boot partition", FS_DIM, FONT_UI);
            int have_efi = row && installer_first_efi_partition(row);
            fs_chip(cx + 120, ty + 72, 104, 28, "Create new", ins.existing_efi_part == 0);
            fs_chip(cx + 230, ty + 72, 110, 28, "Use existing", ins.existing_efi_part > 0);
            if (ins.existing_efi_part) fs_chip(cx + 346, ty + 72, 84, 28, "Next one", 0);
            else if (!have_efi) fs_text_fit(cx + 350, ty + 78, cw - 350, "none of 2 GB or more", FS_FAINT, FONT_UI);
            ty += 110;
        } else {
            ty = fs_paragraph(cx, ty, cw,
                              "UEFI firmware starts computers only from FAT32, so every PC's boot partition is FAT32; Kryzen's "
                              "also holds the built-in software until the first start unpacks it. Kryzen OS itself runs from "
                              "KryzenFS, the file system its kernel is built on.", FS_FAINT, FONT_UI, 19);
        }
        if (!installer_layout_ok(row)) {
            char line[160], need[24];
            installer_fmt_size(need, sizeof(need), (uint64_t)installer_minimum_data_mb());
            snprintf(line, sizeof(line), "Not enough room: the system partition needs at least %s for Kryzen OS and its built-in software.", need);
            fs_text_fit(cx, ty + 6, cw, line, T(DANGER), FONT_UI);
        }
        ins_buttons(1, "Continue", installer_layout_ok(row), 1);
        break;
    }

    case INST_REVIEW: {
        char line[160], a[24], b[24];
        int ly = cy;
        if (row) installer_fmt_size(a, sizeof(a), row->info.sectors / 2048);
        if (!ins.manual) {
            fb_blend_rounded_rect(cx, ly, cw, 48, 10, 0x00E0405A, 46);
            glyph_draw(GLYPH_WARNING, cx + 16, ly + 13, 22, T(DANGER), 0);
            snprintf(line, sizeof(line), "Everything on %s (%s) will be erased.", drive_name, row ? a : "?");
            fs_text_fit(cx + 50, ly + 15, cw - 66, line, FS_WHITE, FONT_UI_BOLD);
        } else {
            fb_blend_rounded_rect(cx, ly, cw, 48, 10, 0x005CE6C8, 30);
            glyph_draw(GLYPH_CHECK, cx + 16, ly + 13, 22, T(OK), 0);
            fs_text_fit(cx + 50, ly + 15, cw - 66, "The existing partitions on this drive are kept.", FS_WHITE, FONT_UI_BOLD);
        }
        ly += 60;
        fs_card(cx, ly, cw, 270, 0);
        int ky = ly + 18, kx = cx + 20, kw = cw - 40;
        snprintf(line, sizeof(line), "%s  \x80  %s  \x80  %s", drive_name, row ? row->info.name : "-", row ? a : "-");
        ins_kv(kx, ky, kw, "Drive", line, FS_WHITE); ky += 30;
        if (ins.manual) snprintf(line, sizeof(line), "In free space (region %d)", ins.gap_selected + 1);
        else snprintf(line, sizeof(line), "Erase the drive");
        ins_kv(kx, ky, kw, "Installation", line, FS_WHITE); ky += 30;
        if (ins.manual && ins.existing_efi_part) snprintf(line, sizeof(line), "Existing partition %d  \x80  FAT32  \x80  files kept", ins.existing_efi_part);
        else { installer_fmt_size(b, sizeof(b), (uint64_t)ins.efi_size_mb); snprintf(line, sizeof(line), "EFI System  \x80  FAT32  \x80  %s  \x80  new", b); }
        ins_kv(kx, ky, kw, "Boot partition", line, FS_WHITE); ky += 30;
        installer_fmt_size(b, sizeof(b), ins.manual ? installer_manual_data_mb() : installer_guided_data_mb(row));
        snprintf(line, sizeof(line), "KryzenFS  \x80  %s  \x80  new", b);
        ins_kv(kx, ky, kw, "System partition", line, FS_WHITE); ky += 30;
        ins_kv(kx, ky, kw, "Built-in software", "Debian apps, developer tools, LibreOffice, Tor Browser", FS_WHITE); ky += 30;
        ins_kv(kx, ky, kw, "Language", installer_langs[ins.lang].name, FS_WHITE); ky += 30;
        ins_kv(kx, ky, kw, "Keyboard", kbd_layout_name(ins.kbd), FS_WHITE); ky += 30;
        ins_kv(kx, ky, kw, "Time zone", installer_zones[ins.zone].name, FS_WHITE);
        fs_text_fit(cx, ly + 284, cw, "Every boot file is read back and verified. The built-in software is set up on the first start.", FS_FAINT, FONT_UI);
        ins_buttons(1, ins.manual ? "Install" : "Erase and install", 1, 0);
        break;
    }

    case INST_PROGRESS: {
        installer_status_t status;
        installer_get_status(&status);
        char pct[16];
        snprintf(pct, sizeof(pct), "%d%%", status.percent);
        fb_text(cx, cy, pct, FS_WHITE, FONT_LARGE);
        fs_text_fit(cx, cy + 48, cw, status.detail[0] ? status.detail : "Preparing the installation", FS_WHITE, FONT_MEDIUM);
        fb_blend_rounded_rect(cx, cy + 82, cw, 10, 5, 0x00B8C4E8, 50);
        if (status.percent > 0) {
            int pw = cw * status.percent / 100;
            fb_fill_rounded_rect_grad(cx, cy + 82, pw > 10 ? pw : 10, 10, 5, UI_NEON_CYAN, UI_NEON_VIOLET, 255);
        }
        static const struct { const char *name; int at; } phases[] = {
            { "Partitions", 3 }, { "System partition (KryzenFS)", 18 }, { "Boot loader", 30 }, { "Kernel", 40 },
            { "Built-in software", 44 }, { "Boot menu", 60 }, { "Saving and verifying", 95 },
        };
        int np = (int)(sizeof(phases) / sizeof(phases[0]));
        for (int i = 0; i < np; i++) {
            int ry = cy + 116 + i * 30;
            int next_at = i + 1 < np ? phases[i + 1].at : 101;
            int done = status.percent >= next_at || status.complete, now = !done && status.percent >= phases[i].at;
            if (done) glyph_draw(GLYPH_CHECK, cx, ry, 18, T(OK), 0);
            else fb_fill_circle(cx + 9, ry + 9, now ? 5 : 3, now ? UI_NEON_CYAN : FS_FAINT);
            fb_text(cx + 30, ry + 1, phases[i].name, done ? FS_DIM : now ? FS_WHITE : FS_FAINT, now ? FONT_UI_BOLD : FONT_UI);
        }
        fs_text_fit(cx, cy + 116 + np * 30 + 10, cw, "Keep the computer powered on until the installation is complete.", FS_FAINT, FONT_UI);
        break;
    }

    case INST_ERROR:
        fs_card(cx, cy, cw, 176, 0);
        glyph_draw(GLYPH_WARNING, cx + 20, cy + 20, 26, T(DANGER), 0);
        fb_text(cx + 58, cy + 22, "Kryzen OS could not be installed", FS_WHITE, FONT_MEDIUM_BOLD);
        fs_paragraph(cx + 58, cy + 52, cw - 78, ins.error, T(DANGER), FONT_UI, 20);
        fs_paragraph(cx + 58, cy + 120, cw - 78,
                     "Start the installer again from the installer media. Do not remove power while the drive is busy.",
                     FS_DIM, FONT_UI, 20);
        ins_buttons(0, "Restart the installer", 1, 0);
        break;

    case INST_COMPLETE:
        fb_fill_circle(cx + 30, cy + 34, 28, T(OK));
        glyph_draw(GLYPH_CHECK, cx + 16, cy + 20, 28, 0x00FFFFFF, T(OK));
        fb_text(cx + 76, cy + 12, "Installation complete", FS_WHITE, FONT_MEDIUM_BOLD);
        fs_text_fit(cx + 76, cy + 38, cw - 76, "Your account and choices are saved on the drive and verified.", FS_DIM, FONT_UI);
        fs_card(cx, cy + 90, cw, 200, 0);
        fb_text(cx + 20, cy + 106, "What happens next", FS_WHITE, FONT_UI_BOLD);
        fs_paragraph(cx + 20, cy + 132, cw - 40,
                     "From now on the computer starts from its own drive: the Kryzen boot menu shows for a few seconds, "
                     "then Kryzen OS opens your sign-in screen. The installer does not run again.", FS_DIM, FONT_UI, 20);
        fs_paragraph(cx + 20, cy + 204, cw - 40,
                     "The first start unpacks the built-in software before the desktop opens. If the installer media is "
                     "still plugged in, its menu starts the installed system for you; remove it when convenient.",
                     FS_FAINT, FONT_UI, 20);
        ins_buttons(0, "Restart now", 1, 0);
        break;
    }
}

/* ---- Choices ---------------------------------------------------------------- */
/* The zone this PC is really in, when the OS has measured it: at boot it
 * compares the hardware clock with internet time (kernel timesync ->
 * HKLM\System\Kryzen OS\Time ClockAheadOfUtc). A PC that ran Windows, and
 * QEMU with -rtc base=localtime, keeps local time in that clock, so the
 * difference IS the local offset -- far better than guessing from the
 * language. -1 when nothing was measured or no row matches. */
static int installer_zone_measured(void)
{
    char v[16];
    if (reg_get_text("HKLM\\System\\Kryzen OS\\Time", "ClockAheadOfUtc", v, sizeof(v)) < 0 || !v[0]) return -1;
    int32_t off = sys_utc_offset();
    for (int z = 0; z < INSTALLER_ZONE_COUNT; z++)
        if (installer_zones[z].offset == off) return z;
    return -1;
}

static void installer_zone_scroll(void)
{
    ins.zone_top = ins.zone - INSTALLER_LIST_ROWS / 2;
    if (ins.zone_top > INSTALLER_ZONE_COUNT - INSTALLER_LIST_ROWS)
        ins.zone_top = INSTALLER_ZONE_COUNT - INSTALLER_LIST_ROWS;
    if (ins.zone_top < 0) ins.zone_top = 0;
}

/* Picking a language preselects the keyboard and zone that usually go with
 * it; both stay changeable on their own pages. */
static void installer_pick_language(int i)
{
    if (i < 0 || i >= INSTALLER_LANG_COUNT) return;
    ins.lang = i;
    ins.kbd = kbd_layout_by_id(installer_langs[i].kbd);
    kbd_layout_set(ins.kbd);
    if (!ins.zone_chosen) {                      /* the owner's own pick always wins */
        int measured = installer_zone_measured();
        ins.zone = measured >= 0 ? measured : installer_langs[i].tz;
        if (ins.zone >= INSTALLER_ZONE_COUNT) ins.zone = 0;
        installer_zone_scroll();
    }
    ins.kbd_try[0] = 0;
}

static void installer_pick_keyboard(int i)
{
    if (i < 0 || i >= kbd_layout_count()) return;
    ins.kbd = i;
    kbd_layout_set(i);          /* live: the try box types in the new layout */
    ins.kbd_try[0] = 0;
}

/* Saved so the installed system starts in the same language, layout and zone. */
static void installer_save_choices(void)
{
    setting_set("language", installer_langs[ins.lang].locale);
    setting_set("kbd_layout", kbd_layout_id_of(ins.kbd));
    kbd_layout_set(ins.kbd);
    sys_set_tz_offset(installer_zones[ins.zone].offset);
}

static void installer_on_show(void)
{
    memset(&ins, 0, sizeof(ins));
    ins.page = INST_WELCOME;
    ins.selected = -1;
    ins.has_software = installer_media_has_offline_layers();
    /* boot files + the 1.3 GB software archive; KryzenFS volumes reach 64 GB */
    ins.efi_size_mb = 2048;
    ins.required_data_mb = 8192;
    installer_pick_language(0);
    installer_scan_disks();
}

static void installer_on_complete(void)
{
    ins.page = INST_COMPLETE;
    desktop_invalidate();
}

static void installer_run_selected(void)
{
    if (ins.selected < 0 || ins.selected >= ins.disk_count) return;
    if (!installer_media_ok(NULL, NULL, NULL)) {
        snprintf(ins.error, sizeof(ins.error), "This installer media is incomplete. Rebuild it with make layers and make iso.");
        ins.page = INST_ERROR;
        return;
    }
    uint64_t gap_start = 0, gap_end = 0, data_size_mb = 0;
    if (ins.manual) {
        if (ins.gap_selected < 0 || ins.gap_selected >= ins.gap_count) {
            snprintf(ins.error, sizeof(ins.error), "Choose a free region of the drive before continuing.");
            ins.page = INST_ERROR;
            return;
        }
        gap_start = ins.gaps[ins.gap_selected].start;
        gap_end = ins.gaps[ins.gap_selected].end;
        data_size_mb = installer_manual_data_mb();
        if (data_size_mb < (uint64_t)installer_minimum_data_mb()) {
            snprintf(ins.error, sizeof(ins.error), "The free region must hold at least %d GB for the system partition.",
                     installer_minimum_data_mb() / 1024);
            ins.page = INST_ERROR;
            return;
        }
    } else if (!installer_layout_ok(&ins.disks[ins.selected])) {
        char need[24];
        installer_fmt_size(need, sizeof(need), installer_disk_min_mb());
        snprintf(ins.error, sizeof(ins.error), "This drive is too small: Kryzen OS with its built-in software needs %s.", need);
        ins.page = INST_ERROR;
        return;
    }
    ins.page = INST_PROGRESS;
    ins.error[0] = 0;
    ui_shell_draw_frame();
    char err[128];
    if (installer_install_disk(ins.disks[ins.selected].dev, ins.manual,
                               gap_start, gap_end, (uint64_t)ins.efi_size_mb,
                               data_size_mb, ins.manual ? ins.existing_efi_part : 0,
                               err, sizeof(err)) == 0) {
        ui_shell_show_setup_wizard();
        return;
    }
    snprintf(ins.error, sizeof(ins.error), "%s", err[0] ? err : "The installation failed.");
    ins.page = INST_ERROR;
    ui_shell_draw_frame();
}

/* ---- Navigation ------------------------------------------------------------- */
static void installer_next(void)
{
    installer_disk_row_t *row = installer_row();
    switch (ins.page) {
    case INST_WELCOME: ins.page = INST_LICENSE; break;
    case INST_LICENSE: if (ins.accepted) ins.page = INST_LANGUAGE; break;
    case INST_LANGUAGE: {
        int measured = installer_zone_measured();
        if (!ins.zone_chosen && measured >= 0) { ins.zone = measured; installer_zone_scroll(); }
        ins.page = INST_TIMEZONE;
        break;
    }
    case INST_TIMEZONE: installer_save_choices(); installer_scan_disks(); ins.page = INST_DISKS; break;
    case INST_DISKS:
        if (installer_ready() && row && (installer_disk_fits(row) || installer_manual_available(row))) {
            if (!installer_disk_fits(row)) {             /* too small to erase: only its free space can work */
                ins.manual = 1;
                ins.gap_selected = 0;
                ins.existing_efi_part = installer_first_efi_partition(row);
            }
            ins.page = INST_LAYOUT;
        }
        break;
    case INST_LAYOUT: if (installer_layout_ok(row)) ins.page = INST_REVIEW; break;
    case INST_REVIEW: installer_run_selected(); break;
    case INST_COMPLETE: case INST_ERROR: desktop_system_restart(); break;
    default: break;
    }
}

static void installer_back(void)
{
    switch (ins.page) {
    case INST_LICENSE:  ins.page = INST_WELCOME; break;
    case INST_LANGUAGE: ins.page = INST_LICENSE; break;
    case INST_TIMEZONE: ins.page = INST_LANGUAGE; break;
    case INST_DISKS:    ins.page = INST_TIMEZONE; break;
    case INST_LAYOUT:   ins.page = INST_DISKS; break;
    case INST_REVIEW:   ins.page = INST_LAYOUT; break;
    default: break;
    }
}

static void installer_set_manual(int manual)
{
    installer_disk_row_t *row = installer_row();
    if (manual && !installer_manual_available(row)) return;
    ins.manual = manual;
    ins.data_size_gb = 0;
    if (manual) {
        ins.gap_selected = 0;
        ins.existing_efi_part = installer_first_efi_partition(row);
    }
}

static void installer_input(uint32_t key, char ch)
{
    if (ins.page == INST_PROGRESS) return;
    if (ins.page == INST_LANGUAGE) {
        if (key == 0x102) { installer_pick_language(ins.lang > 0 ? ins.lang - 1 : 0); }
        else if (key == 0x103) { installer_pick_language(ins.lang + 1 < INSTALLER_LANG_COUNT ? ins.lang + 1 : ins.lang); }
        else if (key == 0x104) { installer_pick_keyboard(ins.kbd > 0 ? ins.kbd - 1 : 0); }
        else if (key == 0x105) { installer_pick_keyboard(ins.kbd + 1 < kbd_layout_count() ? ins.kbd + 1 : ins.kbd); }
        else if (key == 10) installer_next();
        else if (key == 0x101) installer_back();
        else if (key == '\b') { size_t n = strlen(ins.kbd_try); if (n) ins.kbd_try[n - 1] = 0; }
        else if (ch >= ' ' && ch < 127) {       /* the try-the-layout box */
            size_t n = strlen(ins.kbd_try);
            if (n + 1 < sizeof(ins.kbd_try)) { ins.kbd_try[n] = ch; ins.kbd_try[n + 1] = 0; }
        }
        ui_shell_draw_frame();
        return;
    }
    if (ins.page == INST_TIMEZONE && (key == 0x102 || key == 0x103)) {
        if (key == 0x102 && ins.zone > 0) { ins.zone--; ins.zone_chosen = 1; }
        else if (key == 0x103 && ins.zone + 1 < INSTALLER_ZONE_COUNT) { ins.zone++; ins.zone_chosen = 1; }
        if (ins.zone < ins.zone_top) ins.zone_top = ins.zone;
        if (ins.zone >= ins.zone_top + INSTALLER_LIST_ROWS) ins.zone_top = ins.zone - INSTALLER_LIST_ROWS + 1;
    } else if (ins.page == INST_LICENSE && key == ' ') {
        ins.accepted = !ins.accepted;
    } else if (ins.page == INST_DISKS && (key == 0x102 || key == 0x103)) {
        if (key == 0x102 && ins.selected > 0) installer_select_disk(ins.selected - 1);
        else if (key == 0x103 && ins.selected + 1 < ins.disk_count) installer_select_disk(ins.selected + 1);
    } else if (ins.page == INST_LAYOUT && (key == 0x102 || key == 0x103)) {
        if (ins.manual && ins.gap_count > 1) {
            ins.gap_selected = (ins.gap_selected + (key == 0x102 ? ins.gap_count - 1 : 1)) % ins.gap_count;
            ins.data_size_gb = 0;
        } else installer_set_manual(key == 0x103);
    } else if (key == 10) installer_next();
    else if (key == 0x101) installer_back();
    ui_shell_draw_frame();
}

static void installer_click(int mx, int my)
{
    int cx, cy, cw;
    ins_content(&cx, &cy, &cw);
    if (ins.page == INST_PROGRESS) return;
    if (fs_tray_click(mx, my)) { ui_shell_draw_frame(); return; }
    if (fs_sidebar_hit(mx, my) == 1) { g_fs.status_hidden = !g_fs.status_hidden; ui_shell_draw_frame(); return; }
    installer_disk_row_t *row = installer_row();
    int has_back = ins.page != INST_WELCOME && ins.page != INST_ERROR && ins.page != INST_COMPLETE;

    if (has_back && ins_hit_back(mx, my)) { installer_back(); ui_shell_draw_frame(); return; }
    if (ins_hit_next(mx, my)) { installer_next(); ui_shell_draw_frame(); return; }

    switch (ins.page) {
    case INST_LICENSE:
        if (ui_hit(mx, my, cx, cy + 308, 260, 34)) ins.accepted = !ins.accepted;
        break;
    case INST_LANGUAGE: {
        int half = (cw - 16) / 2, kx = cx + half + 16;
        for (int i = 0; i < INSTALLER_LANG_COUNT; i++)
            if (ui_hit(mx, my, cx, cy + 26 + i * 36, half, 32)) installer_pick_language(i);
        for (int i = 0; i < kbd_layout_count() && i < 6; i++)
            if (ui_hit(mx, my, kx, cy + 26 + i * 36, half, 32)) installer_pick_keyboard(i);
        break;
    }
    case INST_TIMEZONE: {
        int ly = cy + INSTALLER_LIST_ROWS * 36 + 4;
        for (int r = 0; r < INSTALLER_LIST_ROWS; r++) {
            int i = ins.zone_top + r;
            if (i < INSTALLER_ZONE_COUNT && ui_hit(mx, my, cx, cy + r * 36, cw, 32)) { ins.zone = i; ins.zone_chosen = 1; }
        }
        if (ui_hit(mx, my, cx, ly, 100, 28)) {
            ins.zone_top -= INSTALLER_LIST_ROWS;
            if (ins.zone_top < 0) ins.zone_top = 0;
        } else if (ui_hit(mx, my, cx + 110, ly, 100, 28)) {
            ins.zone_top += INSTALLER_LIST_ROWS;
            if (ins.zone_top > INSTALLER_ZONE_COUNT - INSTALLER_LIST_ROWS) ins.zone_top = INSTALLER_ZONE_COUNT - INSTALLER_LIST_ROWS;
        }
        break;
    }
    case INST_DISKS: {
        int bx, nx, by;
        ins_footer(&bx, &nx, &by);
        if (ui_hit(mx, my, bx + INS_BACK_W + 12, by, INS_BACK_W, INS_BTN_H)) { installer_scan_disks(); break; }
        int ly = cy + (installer_media_ok(NULL, NULL, NULL) ? 0 : 70);
        for (int i = 0; i < ins.disk_count && i < INSTALLER_DISK_ROWS; i++)
            if (ui_hit(mx, my, cx, ly + i * 72, cw, 64)) installer_select_disk(i);
        break;
    }
    case INST_LAYOUT: {
        if (ui_hit(mx, my, cx, cy, cw, 56)) installer_set_manual(0);
        else if (ui_hit(mx, my, cx, cy + 64, cw, 56)) installer_set_manual(1);
        else if (ins.manual) {
            int ty = cy + 266;
            if (ui_hit(mx, my, cx + 120, ty, 84, 28) && ins.gap_count) {
                ins.gap_selected = (ins.gap_selected + ins.gap_count - 1) % ins.gap_count;
                ins.data_size_gb = 0;
            } else if (ui_hit(mx, my, cx + 210, ty, 84, 28) && ins.gap_count) {
                ins.gap_selected = (ins.gap_selected + 1) % ins.gap_count;
                ins.data_size_gb = 0;
            } else if (ui_hit(mx, my, cx + 120, ty + 36, 64, 28)) {
                int max_gb = (int)(installer_manual_max_mb() / 1024), min_gb = installer_minimum_data_mb() / 1024;
                int current = ins.data_size_gb ? ins.data_size_gb : max_gb;
                ins.data_size_gb = current - 1 >= min_gb ? current - 1 : min_gb;
            } else if (ui_hit(mx, my, cx + 190, ty + 36, 64, 28)) {
                int max_gb = (int)(installer_manual_max_mb() / 1024);
                int current = ins.data_size_gb ? ins.data_size_gb : max_gb;
                ins.data_size_gb = current + 1 < max_gb ? current + 1 : 0;
            } else if (ui_hit(mx, my, cx + 260, ty + 36, 58, 28)) ins.data_size_gb = 0;
            else if (ui_hit(mx, my, cx + 120, ty + 72, 104, 28)) { ins.existing_efi_part = 0; ins.data_size_gb = 0; }
            else if (ui_hit(mx, my, cx + 230, ty + 72, 110, 28) && row && installer_first_efi_partition(row)) {
                if (!ins.existing_efi_part) ins.existing_efi_part = installer_first_efi_partition(row);
                ins.data_size_gb = 0;
            } else if (ins.existing_efi_part && ui_hit(mx, my, cx + 346, ty + 72, 84, 28)) {
                installer_cycle_efi_partition(1);
                ins.data_size_gb = 0;
            }
        }
        break;
    }
    default:
        break;
    }
    ui_shell_draw_frame();
}
