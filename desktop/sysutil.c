/*
 * =============================================================================
 * Kryzen OS — System helpers for the desktop (desktop/sysutil.c)
 *
 * Real-time clock (CMOS), power off / reboot, and time formatting.
 * =============================================================================
 */

#include "../kernel/kernel.h"
#include "ui.h"

static inline uint8_t io_inb(uint16_t port)
{
    uint8_t val;
    __asm__ volatile ("inb %1, %0" : "=a"(val) : "Nd"(port));
    return val;
}

static inline void io_outb(uint16_t port, uint8_t val)
{
    __asm__ volatile ("outb %0, %1" :: "a"(val), "Nd"(port));
}

static inline void io_outw(uint16_t port, uint16_t val)
{
    __asm__ volatile ("outw %0, %1" :: "a"(val), "Nd"(port));
}

/* ---- CMOS real-time clock ------------------------------------------------ */
static uint8_t cmos_read(uint8_t reg)
{
    io_outb(0x70, reg);
    return io_inb(0x71);
}

static int bcd_to_bin(int v)
{
    return (v & 0x0F) + ((v >> 4) * 10);
}

static void sys_get_time_raw(sys_time_t *t)
{
    /* Each CMOS read is two port accesses (index, then data): with interrupts
     * on, another thread reading the clock in between makes this one read
     * the wrong register (Linux programs with many threads, like tor, saw the
     * year jump 24 years). So: interrupts off, and read until two passes agree. */
    int sec, min, hour, day, mon, year, regb;
    uint64_t fl;
    __asm__ volatile ("pushfq; pop %0; cli" : "=r"(fl) :: "memory");
    for (int tries = 0; tries < 5; tries++) {
        for (int i = 0; i < 100000 && (cmos_read(0x0A) & 0x80); i++)   /* an update is in progress */
            ;
        sec  = cmos_read(0x00); min = cmos_read(0x02); hour = cmos_read(0x04);
        day  = cmos_read(0x07); mon = cmos_read(0x08); year = cmos_read(0x09);
        if (sec == cmos_read(0x00) && min == cmos_read(0x02) && hour == cmos_read(0x04) &&
            day == cmos_read(0x07) && mon == cmos_read(0x08) && year == cmos_read(0x09)) break;
    }
    regb = cmos_read(0x0B);
    if (fl & 0x200) __asm__ volatile ("sti" ::: "memory");

    int pm = hour & 0x80;
    hour &= 0x7F;

    if (!(regb & 0x04)) {           /* BCD mode */
        sec  = bcd_to_bin(sec);
        min  = bcd_to_bin(min);
        hour = bcd_to_bin(hour);
        day  = bcd_to_bin(day);
        mon  = bcd_to_bin(mon);
        year = bcd_to_bin(year);
    }
    if (!(regb & 0x02)) {           /* 12-hour mode */
        hour %= 12;
        if (pm) hour += 12;
    }

    year += 2000;
    if (mon < 1 || mon > 12) mon = 1;
    if (day < 1 || day > 31) day = 1;

    t->year = year; t->month = mon; t->day = day;
    t->hour = hour % 24; t->minute = min % 60; t->second = sec % 60;

    /* Sakamoto's day-of-week algorithm */
    static const int offs[12] = { 0, 3, 2, 5, 0, 3, 5, 1, 4, 6, 2, 4 };
    int y = year - (mon < 3);
    t->weekday = (y + y / 4 - y / 100 + y / 400 + offs[mon - 1] + day) % 7;
}

static int sys_is_leap(int y) { return y % 4 == 0 && (y % 100 != 0 || y % 400 == 0); }

static int64_t sys_time_to_unix(const sys_time_t *t)
{
    static const int mdays[12] = { 31, 28, 31, 30, 31, 30, 31, 31, 30, 31, 30, 31 };
    int64_t days = 0;
    for (int y = 1970; y < t->year; y++) days += sys_is_leap(y) ? 366 : 365;
    for (int m = 1; m < t->month; m++) days += mdays[m - 1] + (m == 2 && sys_is_leap(t->year));
    days += t->day - 1;
    return days * 86400 + t->hour * 3600 + t->minute * 60 + t->second;
}

static void sys_unix_to_time(int64_t secs, sys_time_t *t)
{
    static const int mdays[12] = { 31, 28, 31, 30, 31, 30, 31, 31, 30, 31, 30, 31 };
    if (secs < 0) secs = 0;
    int64_t days = secs / 86400, rem = secs % 86400;
    t->hour = (int)(rem / 3600);
    t->minute = (int)((rem % 3600) / 60);
    t->second = (int)(rem % 60);
    t->weekday = (int)((days + 4) % 7);          /* 1 Jan 1970 was a Thursday */
    int y = 1970;
    for (;;) {
        int len = sys_is_leap(y) ? 366 : 365;
        if (days < len) break;
        days -= len;
        y++;
    }
    t->year = y;
    int m = 0;
    for (;;) {
        int len = mdays[m] + (m == 1 && sys_is_leap(y));
        if (days < len) break;
        days -= len;
        m++;
    }
    t->month = m + 1;
    t->day = (int)days + 1;
}

/* The time the user sees. Without a chosen time zone this is the hardware
 * clock exactly as before. With one, the clock is taken back to UTC (using
 * the measured ClockAheadOfUtc) and the chosen offset is applied, so the
 * desktop shows that zone's time whatever the RTC happens to hold. */
void sys_get_time(sys_time_t *t)
{
    sys_get_time_raw(t);
    if (!sys_tz_is_set()) return;
    int64_t shifted = sys_time_to_unix(t) - (int64_t)sys_utc_offset() + (int64_t)sys_tz_offset();
    sys_unix_to_time(shifted, t);
}

/* The kernel snprintf ignores width/padding, so pad by hand. */
static char *put2(char *p, int v)
{
    *p++ = (char)('0' + (v / 10) % 10);
    *p++ = (char)('0' + v % 10);
    return p;
}

static int g_clock_24h = 1;
void sys_set_clock_24h(int on) { g_clock_24h = on ? 1 : 0; }
int  sys_clock_24h(void)       { return g_clock_24h; }

/* "14:05", or "2:05 PM" with the 12-hour clock (needs n >= 9). */
void sys_format_clock(char *buf, size_t n)
{
    sys_time_t t;
    if (n < 6) { if (n) buf[0] = 0; return; }
    sys_get_time(&t);
    if (!g_clock_24h && n >= 9) {
        int h = t.hour % 12 ? t.hour % 12 : 12;
        char *p = buf;
        if (h >= 10) *p++ = (char)('0' + h / 10);
        *p++ = (char)('0' + h % 10);
        *p++ = ':';
        p = put2(p, t.minute);
        *p++ = ' '; *p++ = t.hour < 12 ? 'A' : 'P'; *p++ = 'M';
        *p = 0;
        return;
    }
    char *p = put2(buf, t.hour);
    *p++ = ':';
    p = put2(p, t.minute);
    *p = 0;
}

/* The processor's own name, from CPUID (e.g. "Intel(R) Core(TM) i5-8250U"). */
void sys_cpu_name(char *out, size_t n)
{
    uint32_t r[12];
    uint32_t max;
    __asm__ volatile ("cpuid" : "=a"(max) : "a"(0x80000000u) : "ebx", "ecx", "edx");
    if (max < 0x80000004u || n < 2) { snprintf(out, n, "Unknown processor"); return; }
    for (uint32_t i = 0; i < 3; i++)
        __asm__ volatile ("cpuid" : "=a"(r[i * 4]), "=b"(r[i * 4 + 1]), "=c"(r[i * 4 + 2]), "=d"(r[i * 4 + 3])
                          : "a"(0x80000002u + i));
    const char *s = (const char *)r;
    size_t k = 0, i = 0;
    while (i < 48 && s[i] == ' ') i++;
    for (; i < 48 && s[i] && k < n - 1; i++) out[k++] = s[i];    /* (no %.*s in the kernel printf) */
    out[k] = 0;
}

void sys_format_date_long(char *buf, size_t n)
{
    static const char *const days[7] =
        { "Sunday", "Monday", "Tuesday", "Wednesday", "Thursday", "Friday", "Saturday" };
    static const char *const months[12] =
        { "January", "February", "March", "April", "May", "June",
          "July", "August", "September", "October", "November", "December" };
    sys_time_t t;
    sys_get_time(&t);
    snprintf(buf, n, "%s, %s %d, %d", days[t.weekday % 7], months[(t.month + 11) % 12], t.day, t.year);
}

void sys_format_date(char *buf, size_t n)
{
    static const char *const days[7] =
        { "Sun", "Mon", "Tue", "Wed", "Thu", "Fri", "Sat" };
    static const char *const months[12] =
        { "Jan", "Feb", "Mar", "Apr", "May", "Jun",
          "Jul", "Aug", "Sep", "Oct", "Nov", "Dec" };
    sys_time_t t;
    sys_get_time(&t);
    switch (setting_get_int("date_format", 0)) {              /* Control Panel > Region */
    case 1:  snprintf(buf, n, "%s %s %d, %d", days[t.weekday], months[t.month - 1], t.day, t.year); break;
    case 2:  { char *p = buf; if (n < 11) { buf[0] = 0; break; }
               p += snprintf(p, n, "%d-", t.year); p = put2(p, t.month); *p++ = '-'; p = put2(p, t.day); *p = 0; break; }
    case 3:  { char *p = buf; if (n < 11) { buf[0] = 0; break; }
               p = put2(p, t.day); *p++ = '/'; p = put2(p, t.month); p += snprintf(p, n - 6, "/%d", t.year); break; }
    case 4:  { char *p = buf; if (n < 11) { buf[0] = 0; break; }
               p = put2(p, t.month); *p++ = '/'; p = put2(p, t.day); p += snprintf(p, n - 6, "/%d", t.year); break; }
    default: snprintf(buf, n, "%s %d %s %d", days[t.weekday], t.day, months[t.month - 1], t.year); break;
    }
}

void sys_format_uptime(char *buf, size_t n)
{
    uint64_t secs = g_kstate.uptime_ticks / 100;
    int h = (int)(secs / 3600);
    int m = (int)((secs % 3600) / 60);
    int s = (int)(secs % 60);
    char mm[3], ss[3];
    *put2(mm, m) = 0;
    *put2(ss, s) = 0;
    snprintf(buf, n, "%dh %sm %ss", h, mm, ss);
}

/* ---- Power --------------------------------------------------------------- */
void sys_poweroff(void)
{
    terminal_puts("[POWER] Shutting down\n");
    nvme_shutdown();            /* the SSD saves its cache before power goes */
    cli();
    io_outw(0x604, 0x2000);     /* QEMU (ACPI PM1a) */
    io_outw(0xB004, 0x2000);    /* Bochs / old QEMU */
    io_outw(0x4004, 0x3400);    /* VirtualBox       */
    for (;;)
        __asm__ volatile ("hlt");
}

void sys_reboot(void)
{
    terminal_puts("[POWER] Restarting\n");
    nvme_shutdown();
    cli();
    for (int i = 0; i < 100000 && (io_inb(0x64) & 0x02); i++)
        ;
    io_outb(0x64, 0xFE);        /* pulse the CPU reset line via the 8042 */
    for (;;)
        __asm__ volatile ("hlt");
}

/* Seconds since 1 Jan 1970 (UTC is not known: the clock's own time zone). */
int64_t sys_unix_time(void)
{
    static const int mdays[12] = { 31, 28, 31, 30, 31, 30, 31, 31, 30, 31, 30, 31 };
    sys_time_t t;
    sys_get_time_raw(&t);
    int64_t days = 0;
    for (int y = 1970; y < t.year; y++) days += (y % 4 == 0 && (y % 100 != 0 || y % 400 == 0)) ? 366 : 365;
    for (int m = 1; m < t.month; m++) days += mdays[m - 1] + (m == 2 && (t.year % 4 == 0 && (t.year % 100 != 0 || t.year % 400 == 0)));
    days += t.day - 1;
    return days * 86400 + t.hour * 3600 + t.minute * 60 + t.second;
}

/* Real UTC: the clock's time minus how far it is ahead of UTC. PCs that also
 * run Windows keep the clock in local time, so that difference is measured
 * against an internet time server (time_sync in kernel/tor.c) and kept in
 * the registry. Linux programs get this time; tor refuses to work when its
 * clock is hours off. */
static int g_utc_known = 0;
static int32_t g_utc_off;

int32_t sys_utc_offset(void)
{
    if (!g_utc_known) {
        char v[16];
        g_utc_off = 0;
        if (reg_get_text("HKLM\\System\\Kryzen OS\\Time", "ClockAheadOfUtc", v, sizeof(v)) >= 0) {
            int neg = v[0] == '-', x = 0;
            for (const char *q = v + neg; *q >= '0' && *q <= '9'; q++) x = x * 10 + (*q - '0');
            g_utc_off = neg ? -x : x;
        }
        g_utc_known = 1;
    }
    return g_utc_off;
}

/* The offset if it has been read already, else 0 (never reads the registry). */
int32_t sys_utc_offset_cached(void) { return g_utc_known ? g_utc_off : 0; }

void sys_set_utc_offset(int32_t secs)
{
    char v[16];
    snprintf(v, sizeof(v), "%d", (int)secs);
    reg_set_sz("HKLM\\System\\Kryzen OS\\Time", "ClockAheadOfUtc", v);
    g_utc_off = secs;
    g_utc_known = 1;
}

int64_t sys_utc_time(void) { return sys_unix_time() - sys_utc_offset(); }

/* The time zone the owner picked during installation: seconds east of UTC.
 * Unset means "show the hardware clock", which is what Kryzen did before. */
static int g_tz_known = 0, g_tz_set = 0;
static int32_t g_tz_off;

static void sys_tz_load(void)
{
    if (g_tz_known) return;
    char v[16];
    g_tz_off = 0;
    g_tz_set = 0;
    if (reg_get_text("HKLM\\System\\Kryzen OS\\Time", "TimeZoneOffset", v, sizeof(v)) >= 0 && v[0]) {
        int neg = v[0] == '-', x = 0;
        for (const char *q = v + neg; *q >= '0' && *q <= '9'; q++) x = x * 10 + (*q - '0');
        g_tz_off = neg ? -x : x;
        g_tz_set = 1;
    }
    g_tz_known = 1;
}

int32_t sys_tz_offset(void) { sys_tz_load(); return g_tz_off; }
int     sys_tz_is_set(void) { sys_tz_load(); return g_tz_set; }

void sys_set_tz_offset(int32_t secs)
{
    char v[16];
    snprintf(v, sizeof(v), "%d", (int)secs);
    reg_set_sz("HKLM\\System\\Kryzen OS\\Time", "TimeZoneOffset", v);
    g_tz_off = secs;
    g_tz_set = 1;
    g_tz_known = 1;
}

/* Control Panel > Date and Time, with automatic time off: the time this PC
 * shows from now on. The hardware clock is left as it is; what changes is
 * how far it is taken to be from UTC (as internet time measures it), so the
 * taskbar, file times and Linux programs all follow the new time. */
void sys_set_local_time(const sys_time_t *t)
{
    if (!sys_tz_is_set()) sys_set_tz_offset(sys_utc_offset());   /* the zone that shows today's time */
    sys_time_t c = *t;
    int64_t local = sys_time_to_unix(&c);
    sys_set_utc_offset((int32_t)(sys_unix_time() - (local - (int64_t)sys_tz_offset())));
    reg_flush_checked();
}

/* Two clicks closer together than this are a double-click (Control Panel >
 * Mouse). In 10 ms ticks; the setting is in milliseconds. */
int ui_double_click_ticks(void)
{
    int ms = setting_get_int("double_click_ms", 500);
    if (ms < 200) ms = 200;
    if (ms > 900) ms = 900;
    return ms / 10;
}
