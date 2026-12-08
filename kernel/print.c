/*
 * JARVIS AI OS — printing (kernel/print.c)
 *
 * Text (a document, a file, what the AI wrote) to the first USB printer that
 * can take it. The page language is the printer's own, from its IEEE 1284
 * device ID: PostScript if it has it, else PCL (most laser and office
 * printers have one of the two). Printers that only take a maker's raster
 * format ("GDI") or IPP over USB are reported, not printed to.
 *
 * Pages: A4/Letter-safe margins, Courier 10 pt, long lines wrapped.
 */
#include "kernel.h"
#include <string.h>
#include <stdio.h>

int usb_printer_info(int nth, char *name, size_t nn, char *langs, size_t ln, int *can_print);
int usb_print_raw(int nth, const void *data, size_t len);

#define COLS   92
#define ROWS   64
#define OUTMAX (2 * 1024 * 1024)

/* Does the comma-separated language list contain one of the names? */
static int has_lang(const char *langs, const char *const *names)
{
    char tok[32];
    for (const char *p = langs; *p; ) {
        const char *e = strchr(p, ',');
        size_t l = e ? (size_t)(e - p) : strlen(p);
        while (l && *p == ' ') { p++; l--; }
        if (l < sizeof(tok)) {
            for (size_t i = 0; i < l; i++) tok[i] = (char)(p[i] >= 'a' && p[i] <= 'z' ? p[i] - 32 : p[i]);
            tok[l] = 0;
            for (int k = 0; names[k]; k++) if (!strcmp(tok, names[k])) return 1;
        }
        if (!e) break;
        p = e + 1;
    }
    return 0;
}

typedef struct { char *p; size_t len, cap; } out_t;
static void put(out_t *o, const char *s, size_t n)
{
    if (o->len + n > o->cap) n = o->cap - o->len;
    memcpy(o->p + o->len, s, n);
    o->len += n;
}
static void puts_(out_t *o, const char *s) { put(o, s, strlen(s)); }

/* Calls line(o, text, n) for each printed line (wrapped at COLS), and
 * page(o) between pages. */
static void layout(out_t *o, const char *text, void (*line)(out_t *, const char *, size_t, int),
                   void (*page)(out_t *, int))
{
    int row = 0, pg = 1;
    page(o, 0);
    for (const char *p = text; ; ) {
        const char *e = strchr(p, '\n');
        size_t l = e ? (size_t)(e - p) : strlen(p);
        if (l && p[l - 1] == '\r') l--;
        do {
            size_t k = l > COLS ? COLS : l;
            if (l > COLS) {                                   /* wrap at a space when there is one */
                size_t sp = k;
                while (sp > COLS / 2 && p[sp] != ' ') sp--;
                if (p[sp] == ' ') k = sp + 1;
            }
            if (row == ROWS) { page(o, ++pg); row = 0; }
            line(o, p, k > l ? l : k, row++);
            p += k; l -= k > l ? l : k;
        } while (l);
        if (!e) break;
        p = e + 1;
        if (!*p) break;
    }
    page(o, -1);
}

/* ---- PostScript ---- */
static void ps_line(out_t *o, const char *s, size_t n, int row)
{
    char b[32];
    snprintf(b, sizeof(b), "36 %d moveto (", 800 - 12 * row);
    puts_(o, b);
    for (size_t i = 0; i < n; i++) {
        char c = s[i];
        if (c == '(' || c == ')' || c == '\\') put(o, "\\", 1);
        if ((unsigned char)c < 0x20 && c != '\t') c = ' ';
        if (c == '\t') { put(o, "    ", 4); continue; }
        put(o, &c, 1);
    }
    puts_(o, ") show\n");
}
static void ps_page(out_t *o, int pg)
{
    if (pg == 0) { puts_(o, "%!PS-Adobe-3.0\n/Courier findfont 10 scalefont setfont\n"); return; }
    puts_(o, "showpage\n");
    if (pg < 0) puts_(o, "%%EOF\n\x04");
}

/* ---- PCL 5 ---- */
static void pcl_line(out_t *o, const char *s, size_t n, int row)
{
    (void)row;
    for (size_t i = 0; i < n; i++) { char c = s[i]; if ((unsigned char)c < 0x20 && c != '\t') c = ' '; put(o, &c, 1); }
    puts_(o, "\r\n");
}
static void pcl_page(out_t *o, int pg)
{
    if (pg == 0) { puts_(o, "\x1b" "E" "\x1b(s0p12h10v0s0b3T"); return; }   /* reset; Courier 12 cpi */
    puts_(o, "\f");
    if (pg < 0) puts_(o, "\x1b" "E");
}

/* Print text. 0 sent; -1 with a reason in msg. */
int print_text(const char *text, char *msg, size_t n)
{
    char name[64], langs[96];
    int can = 0, nth = -1;
    for (int i = 0; i < 4; i++) {
        if (usb_printer_info(i, name, sizeof(name), langs, sizeof(langs), &can) != 0) break;
        if (can) { nth = i; break; }
    }
    if (nth < 0) {
        if (usb_printer_info(0, name, sizeof(name), langs, sizeof(langs), &can) == 0)
            snprintf(msg, n, "%s is connected but only speaks IPP over USB, which is not supported yet", name);
        else
            snprintf(msg, n, "no printer is connected (USB printers are supported; network printers are not yet)");
        return -1;
    }
    static const char *const PS[] = { "POSTSCRIPT", "PS", "PS2", "PS3", "BR-SCRIPT", "BR-SCRIPT3", "KPDL", NULL };
    static const char *const PCL[] = { "PCL", "PCL5", "PCL5E", "PCL5C", "PCL3", "PCL3GUI", NULL };
    int ps = has_lang(langs, PS), pcl = has_lang(langs, PCL);
    if (!ps && !pcl && langs[0]) {
        snprintf(msg, n, "%s needs its maker's own driver (it understands %s), which this OS does not have yet", name, langs);
        return -1;
    }
    out_t o = { (char *)kmalloc_large(OUTMAX), 0, OUTMAX };
    if (!o.p) { snprintf(msg, n, "not enough memory to prepare the pages"); return -1; }
    if (ps) layout(&o, text, ps_line, ps_page);
    else layout(&o, text, pcl_line, pcl_page);                 /* PCL, or a printer that did not say: PCL text */
    int rc = usb_print_raw(nth, o.p, o.len);
    kfree_large(o.p, OUTMAX);
    if (rc != 0) { snprintf(msg, n, "%s did not take the pages (busy, out of paper, or unplugged?)", name); return -1; }
    snprintf(msg, n, "sent to %s (%s)", name, ps ? "PostScript" : "PCL");
    return 0;
}

/* Print a text file. */
int print_file(const char *path, char *msg, size_t n)
{
    static char buf[512 * 1024];
    int len = vfs_read_file(path, buf, sizeof(buf));
    if (len < 0) { snprintf(msg, n, "cannot read %s", path); return -1; }
    for (int i = 0; i < len; i++)
        if (!buf[i]) { snprintf(msg, n, "%s is not a text file (only text can be printed so far)", path); return -1; }
    return print_text(buf, msg, n);
}
