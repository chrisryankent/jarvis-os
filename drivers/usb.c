/*
 * =============================================================================
 * JARVIS AI OS — USB (drivers/usb.c)
 * Language: C17
 *
 *   xHCI host controller   the USB 3 controller in every modern PC (and in
 *                          QEMU as qemu-xhci): reset, command and event
 *                          rings, root-hub ports
 *   enumeration            every device plugged in at boot gets an address,
 *                          and its descriptors are read to learn what it is
 *   mass storage           flash drives and USB disks (Bulk-Only Transport,
 *                          SCSI commands); registered as block devices
 *                          usb0, usb1, ...
 *
 *   HID                    keyboards, mice, touch pads, touch screens
 *
 * Other devices (Bluetooth adapters, printers, phones, cameras) are
 * identified and listed in the device manager.
 *
 * Plugging in and unplugging: a kernel process ("usb") checks the root-hub
 * ports twice a second; new devices are set up, removed ones are torn down
 * and their drives disappear from the file manager. Devices behind an
 * external USB hub are not detected. Everything is polled; the controller's
 * interrupts are not used. One mutex serialises all controller access.
 *
 * Follows the xHCI 1.2 and USB Mass Storage Bulk-Only 1.0 specifications.
 * =============================================================================
 */

#include "../kernel/kernel.h"
#include <string.h>
#include <stdio.h>

#define RING_TRBS     64
#define MAX_SLOTS     16
#define USB_MAX_DEVS  16
#define MSC_BUF       65536

/* TRB types */
#define TRB_NORMAL       1
#define TRB_SETUP        2
#define TRB_DATA         3
#define TRB_STATUS       4
#define TRB_LINK         6
#define TRB_ENABLE_SLOT  9
#define TRB_ADDRESS_DEV  11
#define TRB_CONFIG_EP    12
#define TRB_EV_TRANSFER  32
#define TRB_EV_COMMAND   33
#define TRB_EV_PORT      34

#define CC_SUCCESS     1
#define CC_SHORT       13

typedef struct { uint64_t param; uint32_t status; uint32_t control; } trb_t;

typedef struct {
    trb_t   *trbs;
    uint32_t index;
    uint32_t cycle;
} ring_t;

typedef struct {
    int      used;
    int      block_dev;         /* registered block device, -1 = none */
    int      slot;
    int      port;              /* root-hub port, 1-based (of the top hub for devices behind hubs) */
    int      parent;            /* index of the hub it is plugged into, -1 = a root port */
    int      hub_port;          /* port on that hub */
    int      depth;             /* 0 on a root port */
    uint32_t route;             /* xHCI route string */
    int      is_hub, hub_ports; /* a USB 2 hub, and how many ports it has */
    uint8_t  hub_tries[16];     /* failed set-ups per hub port */
    int      speed;             /* 1 full, 2 low, 3 high, 4 super */
    uint16_t vendor, product;
    uint8_t  dev_class, dev_subclass, dev_protocol;     /* of the device or its first interface */
    char     name[48];
    char     driver[16];
    ring_t   ep0;
    uint8_t *out_ctx;
    uint8_t *in_ctx;
    /* mass storage */
    int      bulk_in_dci, bulk_out_dci;
    ring_t   bulk_in, bulk_out;
    uint8_t *buf;
    uint32_t tag;
    uint64_t blocks;
    /* keyboards, mice, touch screens (HID): up to two functions per device */
    struct hid_fn {
        int      kind;                  /* 0 none, 1 keyboard, 2 pointer */
        uint8_t  iface;
        int      dci;
        uint16_t mps;
        ring_t   ring;
        volatile int ready;             /* a report arrived (event routed) */
        uint32_t len;
        uint8_t  report[64];                /* (kind 3: Bluetooth HCI events) */
        uint8_t  prev[8];               /* keyboard: last report */
        uint32_t reports;               /* how many arrived (diagnostics) */
        /* pointer layout from the report descriptor (bit offsets after the ID byte) */
        int      boot, id, absolute;
        int      btn_off, btn_cnt, x_off, x_size, y_off, y_size, w_off, w_size;
        int32_t  x_min, x_max, y_min, y_max, signed_xy;
        int      buttons;
    } hid[2];
    int      prn;                       /* printer: 1 prints, 2 IPP-over-USB only */
    char     prn_cmd[96];               /* page languages it understands */
} usb_dev_t;

static volatile uint8_t *g_cap, *g_op, *g_rt;
static volatile uint32_t *g_db;
static uint64_t *g_dcbaa;
static ring_t    g_cmd;
static trb_t    *g_evt;
static uint32_t  g_evt_index, g_evt_cycle;
static int       g_ctx_size = 32;
static int       g_max_ports;
static usb_dev_t g_devs[USB_MAX_DEVS];
static int       g_dev_count = 0;
static int       usb_ready = 0;
static int       g_lock = -1;
static uint8_t   g_port_tries[256];  /* failed set-up attempts per port */
static int       g_dev_events;      /* announce plug-ins (not the ones found at boot) */
#define PORT_EJECTED 0xFE           /* stopped by the user; set up again when re-plugged or enabled */

/* ---- Small helpers ------------------------------------------------------- */
static uint32_t rd32(volatile uint8_t *base, uint32_t off) { return *(volatile uint32_t *)(base + off); }
static void     wr32(volatile uint8_t *base, uint32_t off, uint32_t v) { *(volatile uint32_t *)(base + off) = v; }
static void     wr64(volatile uint8_t *base, uint32_t off, uint64_t v)
{
    *(volatile uint32_t *)(base + off) = (uint32_t)v;
    *(volatile uint32_t *)(base + off + 4) = (uint32_t)(v >> 32);
}

static void *dma_alloc(uint32_t pages)
{
    uint64_t p = pmm_alloc_contiguous(pages);
    if (!p || p + pages * 4096ULL > 0x100000000ULL) return NULL;
    memset((void *)p, 0, pages * 4096ULL);
    return (void *)p;
}

static void dma_free(void *p, uint32_t pages)
{
    if (!p) return;
    for (uint32_t i = 0; i < pages; i++)
        pmm_free_frame((uint64_t)(uintptr_t)p + i * 4096ULL);
}

static void delay_ms(uint32_t ms)
{
    uint64_t end = g_kstate.uptime_ticks + ms / 10 + 1;
    while (g_kstate.uptime_ticks < end) __asm__ volatile ("pause");
}

static int ring_init(ring_t *r)
{
    r->trbs = (trb_t *)dma_alloc(1);
    if (!r->trbs) return -1;
    r->index = 0;
    r->cycle = 1;
    trb_t *link = &r->trbs[RING_TRBS - 1];         /* last TRB jumps back to the start */
    link->param = (uint64_t)(uintptr_t)r->trbs;
    link->control = (TRB_LINK << 10) | (1u << 1);   /* toggle cycle */
    return 0;
}

static uint64_t ring_push(ring_t *r, uint64_t param, uint32_t status, uint32_t control)
{
    trb_t *t = &r->trbs[r->index];
    t->param = param;
    t->status = status;
    __asm__ volatile ("" ::: "memory");
    t->control = control | r->cycle;
    uint64_t addr = (uint64_t)(uintptr_t)t;

    if (++r->index == RING_TRBS - 1) {              /* reached the link TRB */
        trb_t *link = &r->trbs[RING_TRBS - 1];
        link->control = (link->control & ~1u) | r->cycle;
        r->index = 0;
        r->cycle ^= 1;
    }
    return addr;
}

/* Wait for an event of `type` (and, for transfers, on `slot`). Returns the
 * completion code, or -1 on timeout. Other events are consumed. */
static void route_event(const trb_t *ev);

static int wait_event(uint32_t type, int slot, int dci, uint32_t ms, trb_t *out)
{
    uint64_t end = g_kstate.uptime_ticks + ms / 10 + 2;
    while (g_kstate.uptime_ticks < end) {
        trb_t *e = &g_evt[g_evt_index];
        if ((e->control & 1) != g_evt_cycle) { __asm__ volatile ("pause"); continue; }

        trb_t ev = *e;
        if (++g_evt_index == RING_TRBS) { g_evt_index = 0; g_evt_cycle ^= 1; }
        wr64(g_rt, 0x20 + 0x18, (uint64_t)(uintptr_t)&g_evt[g_evt_index] | (1u << 3));

        uint32_t t = (ev.control >> 10) & 63;
        if (t == type && (slot < 0 || (int)(ev.control >> 24) == slot) &&
            (dci < 0 || (int)((ev.control >> 16) & 31) == dci)) {
            if (out) *out = ev;
            return (int)(ev.status >> 24);
        }
        route_event(&ev);                       /* e.g. a key press: not lost */
    }
    return -1;
}

static int command(uint64_t param, uint32_t control, trb_t *ev)
{
    ring_push(&g_cmd, param, 0, control);
    g_db[0] = 0;
    return wait_event(TRB_EV_COMMAND, -1, -1, 1000, ev);
}

static uint32_t *ctx(uint8_t *base, int index)         /* index 0 = slot (or input control) */
{
    return (uint32_t *)(base + index * g_ctx_size);
}

/* ---- Control transfers on endpoint 0 ------------------------------------- */
static int control(usb_dev_t *d, uint8_t reqtype, uint8_t req, uint16_t value,
                   uint16_t index, void *data, uint16_t len)
{
    uint64_t setup = reqtype | ((uint64_t)req << 8) | ((uint64_t)value << 16) |
                     ((uint64_t)index << 32) | ((uint64_t)len << 48);
    int in = (reqtype & 0x80) != 0;
    uint32_t trt = len ? (in ? 3u : 2u) : 0u;
    if (!in && len && data) memcpy(d->buf, data, len);

    ring_push(&d->ep0, setup, 8, (TRB_SETUP << 10) | (1u << 6) | (trt << 16));
    if (len)
        ring_push(&d->ep0, (uint64_t)(uintptr_t)d->buf, len, (TRB_DATA << 10) | (in ? 1u << 16 : 0));
    ring_push(&d->ep0, 0, 0, (TRB_STATUS << 10) | (1u << 5) | ((len && in) ? 0 : 1u << 16));
    g_db[d->slot] = 1;

    int cc = wait_event(TRB_EV_TRANSFER, d->slot, 1, 1000, NULL);
    if (cc != CC_SUCCESS && cc != CC_SHORT) return -1;
    if (in && len && data) memcpy(data, d->buf, len);
    return 0;
}

/* ---- Bulk transfers ------------------------------------------------------ */
static int bulk(usb_dev_t *d, int in, void *data, uint32_t len)
{
    ring_t *r = in ? &d->bulk_in : &d->bulk_out;
    int dci = in ? d->bulk_in_dci : d->bulk_out_dci;
    if (!in && len) memcpy(d->buf, data, len);

    ring_push(r, (uint64_t)(uintptr_t)d->buf, len, (TRB_NORMAL << 10) | (1u << 5) | (1u << 2));
    g_db[d->slot] = (uint32_t)dci;
    trb_t ev;
    int cc = wait_event(TRB_EV_TRANSFER, d->slot, dci, 5000, &ev);
    if (cc != CC_SUCCESS && cc != CC_SHORT) return -1;
    if (in && len) memcpy(data, d->buf, len);
    return (int)(len - (ev.status & 0xFFFFFF));     /* bytes actually moved */
}

/* ---- Mass storage: Bulk-Only Transport + SCSI ---------------------------- */
static int scsi(usb_dev_t *d, const uint8_t *cdb, int cdb_len, int in, void *data, uint32_t len)
{
    uint8_t cbw[31], csw[13];
    memset(cbw, 0, sizeof(cbw));
    uint32_t tag = ++d->tag;
    cbw[0] = 'U'; cbw[1] = 'S'; cbw[2] = 'B'; cbw[3] = 'C';
    memcpy(cbw + 4, &tag, 4);
    memcpy(cbw + 8, &len, 4);
    cbw[12] = in ? 0x80 : 0;
    cbw[14] = (uint8_t)cdb_len;
    memcpy(cbw + 15, cdb, (size_t)cdb_len);

    if (bulk(d, 0, cbw, 31) != 31) return -1;
    if (len && bulk(d, in, data, len) < 0) return -1;
    if (bulk(d, 1, csw, 13) != 13) return -1;
    if (csw[0] != 'U' || csw[1] != 'S' || csw[2] != 'B' || csw[3] != 'S' ||
        memcmp(csw + 4, &tag, 4) != 0 || csw[12] != 0)
        return -1;
    return 0;
}

static int msc_rw(usb_dev_t *d, int write, uint64_t lba, uint32_t count, uint8_t *buf)
{
    if (g_lock >= 0) kmutex_lock(g_lock);
    int rc = 0;
    while (count && rc == 0) {
        uint32_t n = count > MSC_BUF / 512 ? MSC_BUF / 512 : count;
        uint8_t cdb[10] = { write ? 0x2A : 0x28, 0,
                            (uint8_t)(lba >> 24), (uint8_t)(lba >> 16), (uint8_t)(lba >> 8), (uint8_t)lba,
                            0, (uint8_t)(n >> 8), (uint8_t)n, 0 };
        if (!d->used || lba + n > 0xFFFFFFFFULL || scsi(d, cdb, 10, !write, buf, n * 512) != 0) {
            rc = -1;
            break;
        }
        buf += n * 512; lba += n; count -= n;
    }
    if (g_lock >= 0) kmutex_unlock(g_lock);
    return rc;
}

static int msc_read(void *c, uint64_t lba, uint32_t count, void *buf)
{
    return msc_rw((usb_dev_t *)c, 0, lba, count, (uint8_t *)buf);
}

static int msc_write(void *c, uint64_t lba, uint32_t count, const void *buf)
{
    return msc_rw((usb_dev_t *)c, 1, lba, count, (uint8_t *)buf);
}

static int configure_bulk(usb_dev_t *d, uint8_t ep_in, uint16_t mps_in, uint8_t ep_out, uint16_t mps_out)
{
    d->bulk_in_dci = (ep_in & 15) * 2 + 1;
    d->bulk_out_dci = (ep_out & 15) * 2;
    if (ring_init(&d->bulk_in) || ring_init(&d->bulk_out)) return -1;

    memset(d->in_ctx, 0, 33 * (size_t)g_ctx_size);
    ctx(d->in_ctx, 0)[1] = 1u | (1u << d->bulk_in_dci) | (1u << d->bulk_out_dci);    /* add slot + both */
    memcpy(ctx(d->in_ctx, 1), ctx(d->out_ctx, 0), (size_t)g_ctx_size);              /* current slot ctx */
    int last = d->bulk_in_dci > d->bulk_out_dci ? d->bulk_in_dci : d->bulk_out_dci;
    uint32_t *slot = ctx(d->in_ctx, 1);
    slot[0] = (slot[0] & ~(31u << 27)) | ((uint32_t)last << 27);

    struct { int dci; ring_t *r; uint32_t type; uint16_t mps; } eps[2] = {
        { d->bulk_in_dci, &d->bulk_in, 6, mps_in },      /* bulk IN  */
        { d->bulk_out_dci, &d->bulk_out, 2, mps_out },   /* bulk OUT */
    };
    for (int i = 0; i < 2; i++) {
        uint32_t *ep = ctx(d->in_ctx, eps[i].dci + 1);
        ep[1] = (3u << 1) | (eps[i].type << 3) | ((uint32_t)eps[i].mps << 16);
        uint64_t deq = (uint64_t)(uintptr_t)eps[i].r->trbs | 1;
        ep[2] = (uint32_t)deq; ep[3] = (uint32_t)(deq >> 32);
        ep[4] = 3072;                                   /* average TRB length */
    }
    return command((uint64_t)(uintptr_t)d->in_ctx, (TRB_CONFIG_EP << 10) | ((uint32_t)d->slot << 24), NULL)
           == CC_SUCCESS ? 0 : -1;
}

static void msc_attach(usb_dev_t *d, uint8_t ep_in, uint16_t mps_in, uint8_t ep_out, uint16_t mps_out)
{
    uint8_t data[36];
    if (configure_bulk(d, ep_in, mps_in, ep_out, mps_out) != 0) {
        terminal_printf("[USB] %s: could not configure its endpoints\n", d->name);
        return;
    }

    uint8_t inquiry[6] = { 0x12, 0, 0, 0, 36, 0 };
    if (scsi(d, inquiry, 6, 1, data, 36) == 0) {
        char vendor[9], product[17];
        memcpy(vendor, data + 8, 8); vendor[8] = 0;
        memcpy(product, data + 16, 16); product[16] = 0;
        for (int i = 7; i >= 0 && vendor[i] == ' '; i--) vendor[i] = 0;
        for (int i = 15; i >= 0 && product[i] == ' '; i--) product[i] = 0;
        snprintf(d->name, sizeof(d->name), "%s %s", vendor, product);
    }

    uint8_t cap[8], rc10[10] = { 0x25 };
    int ok = 0;
    for (int attempt = 0; attempt < 5 && !ok; attempt++) {     /* may report "not ready" at first */
        uint8_t tur[6] = { 0 };
        scsi(d, tur, 6, 0, NULL, 0);
        ok = scsi(d, rc10, 10, 1, cap, 8) == 0;
        if (!ok) delay_ms(100);
    }
    if (!ok) {
        terminal_printf("[USB] %s: no medium\n", d->name);
        return;
    }
    uint32_t last = ((uint32_t)cap[0] << 24) | ((uint32_t)cap[1] << 16) | ((uint32_t)cap[2] << 8) | cap[3];
    uint32_t bsize = ((uint32_t)cap[4] << 24) | ((uint32_t)cap[5] << 16) | ((uint32_t)cap[6] << 8) | cap[7];
    if (bsize != 512) {
        terminal_printf("[USB] %s: %u-byte sectors are not supported\n", d->name, bsize);
        return;
    }
    d->blocks = (uint64_t)last + 1;

    /* lowest free usbN name, so a re-plugged stick gets its old name back */
    char name[8] = "usb0";
    for (int n = 0; n < 10; n++) {
        name[3] = (char)('0' + n);
        int taken = 0;
        for (int i = 0; i < USB_MAX_DEVS; i++) {
            block_info_t bi;
            if (g_devs[i].used && g_devs[i].block_dev >= 0 &&
                block_get_info(g_devs[i].block_dev, &bi) == 0 && !strcmp(bi.name, name))
                taken = 1;
        }
        if (!taken) break;
    }
    strncpy(d->driver, "usb-storage", sizeof(d->driver) - 1);
    d->block_dev = block_register(name, d->name, d->blocks, msc_read, msc_write, NULL, d);
    terminal_printf("[USB] %s: %s, %llu MB\n", name, d->name, (unsigned long long)(d->blocks / 2048));
}

/* ---- Enumeration --------------------------------------------------------- */
static const char *class_name(uint8_t cls, uint8_t sub, uint8_t proto)
{
    switch (cls) {
    case 0x01: return "USB audio device";
    case 0x02: return "USB modem / network";
    case 0x03: return proto == 1 ? "USB keyboard" : proto == 2 ? "USB mouse" : "USB input device";
    case 0x06: return "USB camera / phone (PTP)";
    case 0x07: return "USB printer";
    case 0x08: return "USB storage";
    case 0x09: return "USB hub";
    case 0x0E: return "USB camera";
    case 0xE0: return (sub == 1 && proto == 1) ? "USB Bluetooth adapter" : "USB wireless device";
    case 0xFF: return "USB device (vendor-specific)";
    default:   return "USB device";
    }
}

static void device_free(usb_dev_t *d)
{
    dma_free(d->out_ctx, 1);
    dma_free(d->in_ctx, 2);
    dma_free(d->buf, MSC_BUF / 4096);
    dma_free(d->ep0.trbs, 1);
    dma_free(d->bulk_in.trbs, 1);
    dma_free(d->bulk_out.trbs, 1);
    dma_free(d->hid[0].ring.trbs, 1);
    dma_free(d->hid[1].ring.trbs, 1);
    memset(d, 0, sizeof(*d));
    d->block_dev = -1;
}

static void drain_events(void);

/* ==========================================================================
 * HID: keyboards, mice, touch pads and touch screens
 *
 * Keyboards use the boot protocol (8-byte reports, every keyboard has it);
 * the key codes become PS/2 set-1 scancodes, so the rest of the OS sees the
 * same keys as from a PS/2 keyboard. Pointers keep the report protocol and
 * their report descriptor says where buttons, X, Y and the wheel are, which
 * covers mice with wheels and absolute devices (tablets, touch screens,
 * QEMU's usb-tablet). Interrupt-IN transfers complete into the event ring;
 * route_event() files them and the "usb-input" process (every 10 ms) hands
 * them to the input layer and queues the next transfer.
 * ========================================================================== */
void input_usb_scancode(uint8_t code);
void input_usb_pointer(int dx, int dy, int buttons, int wheel, int absolute, int ax, int ay);

static void route_event(const trb_t *ev)
{
    if (((ev->control >> 10) & 63) != TRB_EV_TRANSFER) return;
    int slot = (int)(ev->control >> 24), dci = (int)((ev->control >> 16) & 31);
    for (int i = 0; i < USB_MAX_DEVS; i++) {
        usb_dev_t *d = &g_devs[i];
        if (!d->used || d->slot != slot) continue;
        for (int f = 0; f < 2; f++) {
            struct hid_fn *h = &d->hid[f];
            if (!h->kind || h->dci != dci) continue;
            uint32_t cc = ev->status >> 24, residual = ev->status & 0xFFFFFF;
            h->len = (cc == CC_SUCCESS || cc == CC_SHORT) && residual <= h->mps ? h->mps - residual : 0;
            if (h->len > sizeof(h->report)) h->len = sizeof(h->report);
            memcpy(h->report, d->buf + 4096 + f * 128, h->len);
            h->ready = 1;
            return;
        }
    }
}

static void hid_queue(usb_dev_t *d, int f)
{
    struct hid_fn *h = &d->hid[f];
    ring_push(&h->ring, (uint64_t)(uintptr_t)(d->buf + 4096 + f * 128), h->mps,
              (TRB_NORMAL << 10) | (1u << 5) | (1u << 2));          /* IOC, ISP */
    g_db[d->slot] = (uint32_t)h->dci;
}

/* xHCI endpoint interval from bInterval (units of 125 us, as 2^n). */
static uint32_t ep_interval(int speed, uint8_t binterval)
{
    if (!binterval) binterval = 1;
    if (speed >= 3) return binterval > 16 ? 15u : (uint32_t)binterval - 1;    /* high/super speed: 2^(b-1) */
    uint32_t frames = (uint32_t)binterval * 8, n = 0;                        /* full/low speed: ms */
    while ((1u << (n + 1)) <= frames) n++;
    return n < 3 ? 3 : n > 10 ? 10 : n;
}

static int hid_configure(usb_dev_t *d, int f, uint8_t ep, uint8_t binterval)
{
    struct hid_fn *h = &d->hid[f];
    h->dci = (ep & 15) * 2 + 1;
    if (ring_init(&h->ring)) return -1;
    memset(d->in_ctx, 0, 33 * (size_t)g_ctx_size);
    ctx(d->in_ctx, 0)[1] = 1u | (1u << h->dci);
    memcpy(ctx(d->in_ctx, 1), ctx(d->out_ctx, 0), (size_t)g_ctx_size);
    uint32_t *slot = ctx(d->in_ctx, 1);
    uint32_t last = slot[0] >> 27;
    if ((uint32_t)h->dci > last) last = (uint32_t)h->dci;
    slot[0] = (slot[0] & ~(31u << 27)) | (last << 27);
    uint32_t *e = ctx(d->in_ctx, h->dci + 1);
    e[0] = ep_interval(d->speed, binterval) << 16;
    e[1] = (3u << 1) | (7u << 3) | ((uint32_t)h->mps << 16);         /* interrupt IN */
    uint64_t deq = (uint64_t)(uintptr_t)h->ring.trbs | 1;
    e[2] = (uint32_t)deq; e[3] = (uint32_t)(deq >> 32);
    e[4] = ((uint32_t)h->mps << 16) | h->mps;
    return command((uint64_t)(uintptr_t)d->in_ctx, (TRB_CONFIG_EP << 10) | ((uint32_t)d->slot << 24), NULL)
           == CC_SUCCESS ? 0 : -1;
}

/* Where the buttons, X, Y and wheel of a pointer are in its reports. */
static void hid_parse_pointer(struct hid_fn *h, const uint8_t *rd, int len)
{
    uint32_t page = 0, rsize = 0, rcount = 0, id = 0;
    int32_t lmin = 0, lmax = 0;
    uint32_t usages[16], nus = 0, umin = 0, umax = 0;
    int offs[16] = { 0 }; uint32_t ids[16] = { 0 }; int nids = 1;   /* bit offset per report ID */
    int *off = &offs[0];
    h->x_off = h->y_off = h->w_off = h->btn_off = -1;
    for (int i = 0; i < len;) {
        uint8_t b = rd[i];
        if (b == 0xFE) { i += 3 + (i + 1 < len ? rd[i + 1] : 0); continue; }   /* long item */
        int sz = (b & 3) == 3 ? 4 : (b & 3), type = (b >> 2) & 3, tag = b >> 4;
        if (i + 1 + sz > len) break;
        uint32_t v = 0;
        for (int k = 0; k < sz; k++) v |= (uint32_t)rd[i + 1 + k] << (8 * k);
        int32_t sv = sz == 1 ? (int8_t)v : sz == 2 ? (int16_t)v : (int32_t)v;
        i += 1 + sz;
        if (type == 1) {                                     /* global */
            if (tag == 0) page = v;
            else if (tag == 1) lmin = sv;
            else if (tag == 2) lmax = lmin >= 0 && sz < 4 ? (int32_t)v : sv;
            else if (tag == 7) rsize = v;
            else if (tag == 8) {                             /* report ID: its own bit offsets */
                id = v;
                int k = 0;
                while (k < nids && ids[k] != id) k++;
                if (k == nids && nids < 16) { ids[nids] = id; offs[nids] = 0; nids++; }
                off = &offs[k < 16 ? k : 0];
            } else if (tag == 9) rcount = v;
        } else if (type == 2) {                              /* local */
            if (tag == 0 && nus < 16) usages[nus++] = sz == 4 ? v : (page << 16 | v);
            else if (tag == 1) umin = v;
            else if (tag == 2) umax = v;
        } else if (type == 0) {                              /* main */
            if (tag == 8) {                                  /* input */
                int constant = v & 1, relative = (v >> 2) & 1;
                for (uint32_t n = 0; n < rcount && !constant; n++) {
                    uint32_t u = n < nus ? usages[n] : nus ? usages[nus - 1] : (page << 16 | (umin + n));
                    if (!nus && umax && umin + n > umax) break;
                    int bit = *off + (int)(n * rsize);
                    uint32_t up = u >> 16, us = u & 0xFFFF;
                    if (up == 9 && h->btn_off < 0) { h->btn_off = bit; h->btn_cnt = (int)rcount; h->id = (int)id; }
                    if (up == 1 && us == 0x30 && h->x_off < 0) {
                        h->x_off = bit; h->x_size = (int)rsize; h->x_min = lmin; h->x_max = lmax;
                        h->absolute = !relative; h->signed_xy = lmin < 0; h->id = (int)id;
                    }
                    if (up == 1 && us == 0x31 && h->y_off < 0) { h->y_off = bit; h->y_size = (int)rsize; h->y_min = lmin; h->y_max = lmax; }
                    if (up == 1 && us == 0x38 && h->w_off < 0) { h->w_off = bit; h->w_size = (int)rsize; }
                }
                *off += (int)(rcount * rsize);
            }
            nus = 0; umin = umax = 0;
        }
    }
}

static int32_t bits_at(const uint8_t *r, int len, int off, int size, int sign)
{
    if (off < 0 || size <= 0 || size > 32 || (off + size + 7) / 8 > len) return 0;
    uint32_t v = 0;
    for (int b = 0; b < size; b++)
        if (r[(off + b) / 8] & (1u << ((off + b) % 8))) v |= 1u << b;
    if (sign && size < 32 && (v & (1u << (size - 1)))) v |= ~0u << size;
    return (int32_t)v;
}

/* USB key code -> PS/2 set-1 scancode (0x100 = with the E0 prefix). */
static const uint16_t HID_SET1[0x66] = {
    [0x04]=0x1E,[0x05]=0x30,[0x06]=0x2E,[0x07]=0x20,[0x08]=0x12,[0x09]=0x21,[0x0A]=0x22,[0x0B]=0x23,[0x0C]=0x17,
    [0x0D]=0x24,[0x0E]=0x25,[0x0F]=0x26,[0x10]=0x32,[0x11]=0x31,[0x12]=0x18,[0x13]=0x19,[0x14]=0x10,[0x15]=0x13,
    [0x16]=0x1F,[0x17]=0x14,[0x18]=0x16,[0x19]=0x2F,[0x1A]=0x11,[0x1B]=0x2D,[0x1C]=0x15,[0x1D]=0x2C,
    [0x1E]=0x02,[0x1F]=0x03,[0x20]=0x04,[0x21]=0x05,[0x22]=0x06,[0x23]=0x07,[0x24]=0x08,[0x25]=0x09,[0x26]=0x0A,[0x27]=0x0B,
    [0x28]=0x1C,[0x29]=0x01,[0x2A]=0x0E,[0x2B]=0x0F,[0x2C]=0x39,[0x2D]=0x0C,[0x2E]=0x0D,[0x2F]=0x1A,[0x30]=0x1B,
    [0x31]=0x2B,[0x32]=0x2B,[0x33]=0x27,[0x34]=0x28,[0x35]=0x29,[0x36]=0x33,[0x37]=0x34,[0x38]=0x35,[0x39]=0x3A,
    [0x3A]=0x3B,[0x3B]=0x3C,[0x3C]=0x3D,[0x3D]=0x3E,[0x3E]=0x3F,[0x3F]=0x40,[0x40]=0x41,[0x41]=0x42,[0x42]=0x43,
    [0x43]=0x44,[0x44]=0x57,[0x45]=0x58,[0x46]=0x137,[0x47]=0x46,[0x49]=0x152,[0x4A]=0x147,[0x4B]=0x149,
    [0x4C]=0x153,[0x4D]=0x14F,[0x4E]=0x151,[0x4F]=0x14D,[0x50]=0x14B,[0x51]=0x150,[0x52]=0x148,[0x53]=0x45,
    [0x54]=0x135,[0x55]=0x37,[0x56]=0x4A,[0x57]=0x4E,[0x58]=0x11C,[0x59]=0x4F,[0x5A]=0x50,[0x5B]=0x51,[0x5C]=0x4B,
    [0x5D]=0x4C,[0x5E]=0x4D,[0x5F]=0x47,[0x60]=0x48,[0x61]=0x49,[0x62]=0x52,[0x63]=0x53,[0x64]=0x56,[0x65]=0x15D,
};
static const uint16_t MOD_SET1[8] = { 0x1D, 0x2A, 0x38, 0x15B, 0x11D, 0x36, 0x138, 0x15C };

static void send_key(uint16_t sc, int release)
{
    if (!sc) return;
    if (sc & 0x100) input_usb_scancode(0xE0);
    input_usb_scancode((uint8_t)((sc & 0xFF) | (release ? 0x80 : 0)));
}

static uint8_t  g_rep_key;                 /* key held for auto-repeat */
static uint64_t g_rep_next;
static uint32_t g_rep_delay = 50, g_rep_every = 3;   /* ticks: Control Panel > Keyboard */

/* USB keyboards repeat in software: first after delay, then every interval. */
void usb_kbd_set_repeat(int delay_ticks, int every_ticks)
{
    g_rep_delay = (uint32_t)(delay_ticks < 10 ? 10 : delay_ticks);
    g_rep_every = (uint32_t)(every_ticks < 1 ? 1 : every_ticks);
}

static void hid_keyboard(struct hid_fn *h)
{
    if (h->len < 8) return;
    const uint8_t *r = h->report, *p = h->prev;
    if (r[2] == 1) return;                                   /* rollover error: keep the state */
    for (int b = 0; b < 8; b++) {
        int now = (r[0] >> b) & 1, was = (p[0] >> b) & 1;
        if (now != was) send_key(MOD_SET1[b], !now);
    }
    for (int i = 2; i < 8; i++) {                            /* released */
        if (p[i] < 4) continue;
        int still = 0;
        for (int k = 2; k < 8; k++) if (r[k] == p[i]) still = 1;
        if (!still) { send_key(p[i] < 0x66 ? HID_SET1[p[i]] : 0, 1); if (g_rep_key == p[i]) g_rep_key = 0; }
    }
    for (int i = 2; i < 8; i++) {                            /* pressed */
        if (r[i] < 4) continue;
        int before = 0;
        for (int k = 2; k < 8; k++) if (p[k] == r[i]) before = 1;
        if (!before) {
            send_key(r[i] < 0x66 ? HID_SET1[r[i]] : 0, 0);
            if (r[i] != 0x39 && r[i] != 0x53) { g_rep_key = r[i]; g_rep_next = g_kstate.uptime_ticks + g_rep_delay; }  /* not Caps/Num Lock */
        }
    }
    memcpy(h->prev, r, 8);
}

static void hid_pointer(struct hid_fn *h)
{
    const uint8_t *r = h->report;
    int len = (int)h->len;
    if (h->boot) {                                           /* buttons, dx, dy [, wheel] */
        if (len < 3) return;
        input_usb_pointer((int8_t)r[1], (int8_t)r[2], r[0] & 7, len > 3 ? (int8_t)r[3] : 0, 0, 0, 0);
        return;
    }
    if (h->id) { if (len < 1 || r[0] != h->id) return; r++; len--; }
    int buttons = 0;
    for (int b = 0; b < h->btn_cnt && b < 5; b++) buttons |= bits_at(r, len, h->btn_off + b, 1, 0) << b;
    int x = bits_at(r, len, h->x_off, h->x_size, h->signed_xy);
    int y = bits_at(r, len, h->y_off, h->y_size, h->signed_xy);
    int w = h->w_off >= 0 ? bits_at(r, len, h->w_off, h->w_size, 1) : 0;
    if (h->absolute) {                                       /* scale to 0..32767 */
        int32_t xs = h->x_max > h->x_min ? h->x_max - h->x_min : 1, ys = h->y_max > h->y_min ? h->y_max - h->y_min : 1;
        int ax = (int)((int64_t)(x - h->x_min) * 32767 / xs), ay = (int)((int64_t)(y - h->y_min) * 32767 / ys);
        input_usb_pointer(0, 0, buttons, w, 1, ax, ay);
    } else {
        input_usb_pointer(x, y, buttons, w, 0, 0, 0);
    }
}

/* Set up the HID functions found in the configuration descriptor. */
static void hid_attach(usb_dev_t *d, const uint8_t *cfg, int total)
{
    int f = -1, ifc_class = 0, ifc_sub = 0, ifc_proto = 0, alt = 0;
    uint16_t rd_len[2] = { 0, 0 };
    uint8_t eps[2] = { 0, 0 }, ivals[2] = { 0, 0 };
    for (int i = 0; i + 2 <= total && cfg[i] >= 2; i += cfg[i]) {
        if (cfg[i + 1] == 4) {                                       /* interface */
            alt = cfg[i + 3];
            ifc_class = cfg[i + 5]; ifc_sub = cfg[i + 6]; ifc_proto = cfg[i + 7];
            f = -1;
            if (ifc_class == 3 && alt == 0) {
                for (int k = 0; k < 2; k++) if (!d->hid[k].kind && !eps[k] && f < 0) {
                    f = k;
                    d->hid[k].iface = cfg[i + 2];
                    d->hid[k].kind = ifc_proto == 1 ? 1 : 2;          /* keyboard, else pointer (decided below) */
                    d->hid[k].boot = ifc_sub == 1 && ifc_proto == 2;
                }
            }
        } else if (cfg[i + 1] == 0x21 && f >= 0) {                   /* HID descriptor */
            rd_len[f] = (uint16_t)(cfg[i + 7] | (cfg[i + 8] << 8));
        } else if (cfg[i + 1] == 5 && f >= 0 && (cfg[i + 3] & 3) == 3 && (cfg[i + 2] & 0x80) && !eps[f]) {
            eps[f] = cfg[i + 2];
            d->hid[f].mps = (uint16_t)((cfg[i + 4] | (cfg[i + 5] << 8)) & 0x7FF);
            if (d->hid[f].mps > 64) d->hid[f].mps = 64;
            ivals[f] = cfg[i + 6];
        }
    }
    for (int k = 0; k < 2; k++) {
        struct hid_fn *h = &d->hid[k];
        if (!h->kind || !eps[k]) { memset(h, 0, sizeof(*h)); continue; }
        if (h->kind == 1) {
            control(d, 0x21, 0x0B, 0, h->iface, NULL, 0);            /* SET_PROTOCOL: boot */
            control(d, 0x21, 0x0A, 0, h->iface, NULL, 0);            /* SET_IDLE: report changes only */
        } else {
            uint8_t rd[512];
            uint16_t n = rd_len[k] && rd_len[k] <= sizeof(rd) ? rd_len[k] : 0;
            if (n && control(d, 0x81, 6, 0x2200, h->iface, rd, n) == 0) hid_parse_pointer(h, rd, n);
            if (h->x_off < 0 || h->y_off < 0) {
                int kbd = 0;                                          /* a keyboard after all (e.g. media keys)? */
                for (int i = 0; i + 1 < n; i++) if (rd[i] == 0x05 && rd[i + 1] == 0x07) kbd = 1;
                if (kbd && h->boot == 0 && ifc_sub == 1) { h->kind = 1; control(d, 0x21, 0x0B, 0, h->iface, NULL, 0); }
                else if (rd_len[k] && !h->boot) { memset(h, 0, sizeof(*h)); continue; }   /* consumer keys etc.: not yet */
                else { h->boot = 1; control(d, 0x21, 0x0B, 0, h->iface, NULL, 0); }
            }
        }
        if (hid_configure(d, k, eps[k], ivals[k]) != 0) { memset(h, 0, sizeof(*h)); continue; }
        hid_queue(d, k);
        terminal_printf("[USB] Port %d: %s ready (%s)\n", d->port, h->kind == 1 ? "keyboard" : "pointer",
                        h->kind == 1 ? "boot protocol" : h->boot ? "boot mouse" : h->absolute ? "absolute" : "relative");
        snprintf(d->driver, sizeof(d->driver), "usb-hid");
        if (h->kind == 1 && !strstr(d->name, "keyboard")) snprintf(d->name, sizeof(d->name), "USB keyboard");
        else if (h->kind == 2 && d->hid[0].kind != 1 && h->absolute) snprintf(d->name, sizeof(d->name), "USB touch screen / tablet");
        else if (h->kind == 2 && d->hid[0].kind != 1) snprintf(d->name, sizeof(d->name), "USB mouse");
    }
}

/* ==========================================================================
 * Printers (USB printer class). The printer says who it is and which page
 * languages it understands in its IEEE 1284 device ID ("MFG:HP;MDL:LaserJet
 * 1020;CMD:PJL,PCL,POSTSCRIPT;"); kernel/print.c turns text into one of
 * them and usb_print_raw() sends the bytes. Printers that only speak a
 * maker's own raster format ("GDI"), or only IPP over USB, are listed but
 * cannot print yet.
 * ========================================================================== */
static void id_field(const char *id, const char *k1, const char *k2, char *out, size_t n)
{
    out[0] = 0;
    for (const char *p = id; *p; ) {
        const char *e = strchr(p, ';');
        size_t l = e ? (size_t)(e - p) : strlen(p);
        const char *c = memchr(p, ':', l);
        if (c) {
            size_t kl = (size_t)(c - p);
            if ((kl == strlen(k1) && !strncmp(p, k1, kl)) || (k2 && kl == strlen(k2) && !strncmp(p, k2, kl))) {
                size_t vl = l - kl - 1;
                if (vl >= n) vl = n - 1;
                memcpy(out, c + 1, vl);
                out[vl] = 0;
                return;
            }
        }
        if (!e) break;
        p = e + 1;
    }
}

static int printer_attach(usb_dev_t *d, const uint8_t *cfg, int total)
{
    int iface = -1, proto = 0, cur = -1, cur_proto = 0, alt = 0;
    uint8_t ep_in = 0, ep_out = 0;
    uint16_t mps_in = 0, mps_out = 0;
    for (int i = 0; i + 2 <= total && cfg[i] >= 2; i += cfg[i]) {
        if (cfg[i + 1] == 4) {
            alt = cfg[i + 3];
            cur = cfg[i + 5] == 7 && alt == 0 && iface < 0 ? cfg[i + 2] : -1;
            cur_proto = cfg[i + 7];
            if (cur >= 0 && cur_proto != 4) { iface = cur; proto = cur_proto; }     /* not IPP-over-USB */
            else if (cur >= 0) { proto = 4; }
        } else if (cfg[i + 1] == 5 && cur >= 0 && cur == iface && (cfg[i + 3] & 3) == 2) {
            uint16_t mps = (uint16_t)(cfg[i + 4] | (cfg[i + 5] << 8));
            if (cfg[i + 2] & 0x80) { if (!ep_in) { ep_in = cfg[i + 2]; mps_in = mps; } }
            else if (!ep_out) { ep_out = cfg[i + 2]; mps_out = mps; }
        }
    }
    if (iface < 0 && proto != 4) return 0;
    d->prn = 1;
    snprintf(d->driver, sizeof(d->driver), "usb-printer");
    char id[400] = "", mfg[48] = "", mdl[64] = "";
    if (iface >= 0) {
        uint8_t raw[400];
        if (control(d, 0xA1, 0, 0, (uint16_t)(iface << 8), raw, sizeof(raw) - 1) == 0) {
            int len = (raw[0] << 8) | raw[1];
            if (len > (int)sizeof(raw) - 1) len = (int)sizeof(raw) - 1;
            if (len > 2) { memcpy(id, raw + 2, (size_t)(len - 2)); id[len - 2] = 0; }
        }
    }
    id_field(id, "MFG", "MANUFACTURER", mfg, sizeof(mfg));
    id_field(id, "MDL", "MODEL", mdl, sizeof(mdl));
    id_field(id, "CMD", "COMMAND SET", d->prn_cmd, sizeof(d->prn_cmd));
    snprintf(d->name, sizeof(d->name), "Printer: %s%s%s", mfg, mfg[0] && mdl[0] ? " " : "", mdl[0] ? mdl : mfg[0] ? "" : "USB printer");
    if (iface < 0 || !ep_out) {
        d->prn = 2;                                        /* IPP over USB only */
        terminal_printf("[USB] Port %d: %s (IPP over USB: printing not supported yet)\n", d->port, d->name);
        return 1;
    }
    /* bulk endpoints (IN optional: unidirectional printers) */
    d->bulk_out_dci = (ep_out & 15) * 2;
    d->bulk_in_dci = ep_in ? (ep_in & 15) * 2 + 1 : 0;
    if (ring_init(&d->bulk_out) || (ep_in && ring_init(&d->bulk_in))) return 1;
    memset(d->in_ctx, 0, 33 * (size_t)g_ctx_size);
    ctx(d->in_ctx, 0)[1] = 1u | (1u << d->bulk_out_dci) | (ep_in ? 1u << d->bulk_in_dci : 0);
    memcpy(ctx(d->in_ctx, 1), ctx(d->out_ctx, 0), (size_t)g_ctx_size);
    int last = d->bulk_in_dci > d->bulk_out_dci ? d->bulk_in_dci : d->bulk_out_dci;
    uint32_t *slot = ctx(d->in_ctx, 1);
    if ((uint32_t)last > (slot[0] >> 27)) slot[0] = (slot[0] & ~(31u << 27)) | ((uint32_t)last << 27);
    struct { int dci; ring_t *r; uint32_t type; uint16_t mps; } eps[2] = {
        { d->bulk_out_dci, &d->bulk_out, 2, mps_out }, { d->bulk_in_dci, &d->bulk_in, 6, mps_in } };
    for (int k = 0; k < (ep_in ? 2 : 1); k++) {
        uint32_t *e = ctx(d->in_ctx, eps[k].dci + 1);
        e[1] = (3u << 1) | (eps[k].type << 3) | ((uint32_t)eps[k].mps << 16);
        uint64_t deq = (uint64_t)(uintptr_t)eps[k].r->trbs | 1;
        e[2] = (uint32_t)deq; e[3] = (uint32_t)(deq >> 32);
        e[4] = 3072;
    }
    if (command((uint64_t)(uintptr_t)d->in_ctx, (TRB_CONFIG_EP << 10) | ((uint32_t)d->slot << 24), NULL) != CC_SUCCESS) {
        terminal_printf("[USB] Port %d: printer endpoints could not be set up\n", d->port);
        d->bulk_out_dci = d->bulk_in_dci = 0;
        return 1;
    }
    terminal_printf("[USB] Port %d: %s ready (languages: %s)\n", d->port, d->name, d->prn_cmd[0] ? d->prn_cmd : "not reported");
    return 1;
}

/* The nth printer: its name and page languages. 0, or -1 if there is none. */
int usb_printer_info(int nth, char *name, size_t nn, char *langs, size_t ln, int *can_print)
{
    for (int i = 0; i < USB_MAX_DEVS; i++) {
        usb_dev_t *d = &g_devs[i];
        if (!d->used || !d->prn || nth--) continue;
        snprintf(name, nn, "%s", d->name);
        snprintf(langs, ln, "%s", d->prn_cmd);
        if (can_print) *can_print = d->prn == 1 && d->bulk_out_dci;
        return 0;
    }
    return -1;
}

/* Send bytes to the nth printer, in pieces (the USB lock is let go between
 * them, so keyboards and drives keep working while it prints). */
int usb_print_raw(int nth, const void *data, size_t len)
{
    const uint8_t *p = (const uint8_t *)data;
    while (len) {
        if (kmutex_lock(g_lock) != 0) return -1;
        usb_dev_t *d = NULL;
        for (int i = 0, k = nth; i < USB_MAX_DEVS; i++)
            if (g_devs[i].used && g_devs[i].prn == 1 && g_devs[i].bulk_out_dci && !k--) { d = &g_devs[i]; break; }
        if (!d) { kmutex_unlock(g_lock); return -1; }
        uint32_t k = len > 16384 ? 16384 : (uint32_t)len;
        int sent = bulk(d, 0, (void *)p, k);
        kmutex_unlock(g_lock);
        if (sent <= 0) return -1;
        p += sent;
        len -= (size_t)sent;
    }
    return 0;
}

/* ==========================================================================
 * Bluetooth adapters (USB, HCI). Commands go out on the control endpoint,
 * events come back on the interrupt endpoint (filed like HID reports). The
 * adapter is reset, its address read, and on request it scans for nearby
 * devices: classic inquiry (with names from extended inquiry results or a
 * remote-name request) and Bluetooth LE advertising (names from the
 * advertising data). Pairing and connections (keyboards, headsets) need the
 * L2CAP/SDP/security layers: not yet.
 * ========================================================================== */
#define BT_MAX 32
typedef struct { uint8_t addr[6]; char name[48]; int rssi; uint32_t cod; uint16_t appearance; int le; } bt_found_t;
static struct {
    int dev;                         /* index in g_devs, -1 none */
    int iface, ready, le_ok;
    uint8_t addr[6];
    uint16_t hci_ver, manufacturer;
    int scanning;
    uint64_t scan_until;
    int naming;                      /* remote-name requests after the scan */
    bt_found_t found[BT_MAX];
    int nfound;
    uint8_t ev[300];
    int evlen;
    char state[64];
} g_bt = { .dev = -1 };

static int bt_cmd(uint16_t opcode, const uint8_t *params, uint8_t plen)
{
    if (g_bt.dev < 0) return -1;
    uint8_t c[64];
    c[0] = (uint8_t)opcode; c[1] = (uint8_t)(opcode >> 8); c[2] = plen;
    if (plen) memcpy(c + 3, params, plen);
    return control(&g_devs[g_bt.dev], 0x20, 0, 0, (uint16_t)g_bt.iface, c, (uint16_t)(3 + plen));
}

static bt_found_t *bt_slot(const uint8_t *addr)
{
    for (int i = 0; i < g_bt.nfound; i++) if (!memcmp(g_bt.found[i].addr, addr, 6)) return &g_bt.found[i];
    if (g_bt.nfound >= BT_MAX) return NULL;
    bt_found_t *f = &g_bt.found[g_bt.nfound++];
    memset(f, 0, sizeof(*f));
    memcpy(f->addr, addr, 6);
    return f;
}

/* Names (and LE appearance) from EIR / advertising data. */
static void bt_ad(bt_found_t *f, const uint8_t *p, int len)
{
    for (int i = 0; i + 1 < len && p[i]; i += p[i] + 1) {
        int l = p[i], t = p[i + 1];
        if (i + 1 + l > len) break;
        if ((t == 0x09 || (t == 0x08 && !f->name[0])) && l > 1) {
            int n = l - 1 < (int)sizeof(f->name) - 1 ? l - 1 : (int)sizeof(f->name) - 1;
            memcpy(f->name, p + i + 2, (size_t)n); f->name[n] = 0;
        } else if (t == 0x19 && l >= 3) {
            f->appearance = (uint16_t)(p[i + 2] | (p[i + 3] << 8));
        }
    }
}

static void bt_scan_stop(void)
{
    uint8_t off[2] = { 0, 0 };
    if (g_bt.le_ok) bt_cmd(0x200C, off, 2);                              /* LE scan off */
    bt_cmd(0x0402, NULL, 0);                                             /* inquiry cancel */
    g_bt.scanning = 0;
    g_bt.naming = 0;
    for (int i = 0; i < g_bt.nfound; i++)                                /* classic devices without a name */
        if (!g_bt.found[i].le && !g_bt.found[i].name[0]) {
            uint8_t p[10];
            memcpy(p, g_bt.found[i].addr, 6); p[6] = 2; p[7] = 0; p[8] = 0; p[9] = 0;
            bt_cmd(0x0419, p, 10);
            g_bt.naming = 1;
            break;
        }
    snprintf(g_bt.state, sizeof(g_bt.state), "found %d device(s)", g_bt.nfound);
    if (!g_bt.naming) {
        char m[80];
        snprintf(m, sizeof(m), "Bluetooth: %d device(s) nearby", g_bt.nfound);
        scheduler_post_event(m);
    }
}

static void bt_event(const uint8_t *e, int len)
{
    int code = e[0];
    const uint8_t *p = e + 2;
    int pl = len - 2;
    if (code == 0x0E && pl >= 4) {                                       /* command complete */
        uint16_t op = (uint16_t)(p[1] | (p[2] << 8));
        int status = p[3];
        if (op == 0x0C03) {                                               /* reset: then the rest of the set-up */
            uint8_t mask[8] = { 0xFF, 0xFF, 0xFF, 0xFF, 0xFF, 0x1F, 0x00, 0x20 };   /* + LE meta events */
            bt_cmd(0x0C01, mask, 8);
            uint8_t mode = 2;                                             /* extended inquiry results (names) */
            bt_cmd(0x0C45, &mode, 1);
            bt_cmd(0x1001, NULL, 0);
            bt_cmd(0x1009, NULL, 0);
        } else if (op == 0x1001 && !status && pl >= 12) {
            g_bt.hci_ver = p[4];
            g_bt.manufacturer = (uint16_t)(p[8] | (p[9] << 8));
            g_bt.le_ok = g_bt.hci_ver >= 6;                               /* Bluetooth 4.0 or later */
        } else if (op == 0x1009 && !status && pl >= 10) {
            memcpy(g_bt.addr, p + 4, 6);
            g_bt.ready = 1;
            snprintf(g_bt.state, sizeof(g_bt.state), "ready");
            terminal_printf("[BT] Adapter ready: %02x:%02x:%02x:%02x:%02x:%02x, Bluetooth %s\n", g_bt.addr[5], g_bt.addr[4],
                            g_bt.addr[3], g_bt.addr[2], g_bt.addr[1], g_bt.addr[0],
                            g_bt.hci_ver >= 9 ? "5" : g_bt.hci_ver >= 6 ? "4" : g_bt.hci_ver >= 3 ? "2/3" : "1");
            scheduler_post_event("Bluetooth adapter ready");
        } else if (status && op != 0x0402 && op != 0x200C) {
            terminal_printf("[BT] Command %04x failed (status 0x%02x)\n", op, status);
        }
    } else if (code == 0x0F && pl >= 4 && p[0]) {                         /* command status: failed */
        terminal_printf("[BT] Command %04x refused (status 0x%02x)\n", p[2] | (p[3] << 8), p[0]);
        if ((p[2] | (p[3] << 8)) == 0x0419) { g_bt.naming = 0; bt_scan_stop(); }
    } else if ((code == 0x02 || code == 0x22) && pl >= 1) {               /* inquiry result (with RSSI) */
        int n = p[0], sz = code == 0x02 ? 14 : 14;
        for (int i = 0; i < n && 1 + (i + 1) * sz <= pl; i++) {
            const uint8_t *r = p + 1 + i * sz;
            bt_found_t *f = bt_slot(r);
            if (!f) continue;
            f->cod = (uint32_t)(r[9] | (r[10] << 8) | (r[11] << 16));
            if (code == 0x22) f->rssi = (int8_t)r[13];
        }
    } else if (code == 0x2F && pl >= 15) {                                /* extended inquiry result */
        bt_found_t *f = bt_slot(p + 1);
        if (f) {
            f->cod = (uint32_t)(p[9] | (p[10] << 8) | (p[11] << 16));
            f->rssi = (int8_t)p[14];
            bt_ad(f, p + 15, pl - 15);
        }
    } else if (code == 0x07 && pl >= 7) {                                 /* remote name */
        bt_found_t *f = bt_slot(p + 1);
        if (f && !p[0]) {
            int n = 0;
            while (n < 247 && n < pl - 7 && p[7 + n]) n++;
            if (n > (int)sizeof(f->name) - 1) n = (int)sizeof(f->name) - 1;
            memcpy(f->name, p + 7, (size_t)n); f->name[n] = 0;
        }
        if (f && !f->name[0]) snprintf(f->name, sizeof(f->name), "(no name)");
        bt_scan_stop();                                                    /* next one, or done */
    } else if (code == 0x3E && pl >= 2 && p[0] == 0x02) {                 /* LE advertising reports */
        int n = p[1], off = 2;
        for (int i = 0; i < n && off + 9 <= pl; i++) {
            const uint8_t *a = p + off + 2;
            int dl = p[off + 8];
            if (off + 9 + dl + 1 > pl) break;
            bt_found_t *f = bt_slot(a);
            if (f) { f->le = 1; bt_ad(f, p + off + 9, dl); f->rssi = (int8_t)p[off + 9 + dl]; }
            off += 9 + dl + 1;
        }
    } else if (code == 0x01) {                                            /* inquiry complete */
        if (g_bt.scanning && g_kstate.uptime_ticks + 100 < g_bt.scan_until) g_bt.scan_until = g_kstate.uptime_ticks + 100;
    }
}

static void bt_rx(const uint8_t *data, int len)
{
    if (g_bt.evlen + len > (int)sizeof(g_bt.ev)) g_bt.evlen = 0;          /* lost track: start over */
    memcpy(g_bt.ev + g_bt.evlen, data, (size_t)len);
    g_bt.evlen += len;
    while (g_bt.evlen >= 2 && g_bt.evlen >= 2 + g_bt.ev[1]) {
        int n = 2 + g_bt.ev[1];
        bt_event(g_bt.ev, n);
        memmove(g_bt.ev, g_bt.ev + n, (size_t)(g_bt.evlen - n));
        g_bt.evlen -= n;
    }
}

static int bt_attach(usb_dev_t *d, const uint8_t *cfg, int total)
{
    int iface = -1, cur = -1;
    uint8_t ep = 0, ival = 0;
    uint16_t mps = 0;
    for (int i = 0; i + 2 <= total && cfg[i] >= 2; i += cfg[i]) {
        if (cfg[i + 1] == 4) {
            cur = cfg[i + 5] == 0xE0 && cfg[i + 6] == 1 && cfg[i + 7] == 1 && cfg[i + 3] == 0 ? cfg[i + 2] : -1;
            if (cur >= 0 && iface < 0) iface = cur;
        } else if (cfg[i + 1] == 5 && cur >= 0 && cur == iface && (cfg[i + 3] & 3) == 3 && (cfg[i + 2] & 0x80) && !ep) {
            ep = cfg[i + 2];
            mps = (uint16_t)((cfg[i + 4] | (cfg[i + 5] << 8)) & 0x7FF);
            ival = cfg[i + 6];
        }
    }
    if (iface < 0 || !ep) return 0;
    snprintf(d->name, sizeof(d->name), "Bluetooth adapter");
    snprintf(d->driver, sizeof(d->driver), "bluetooth");
    if (g_bt.dev >= 0) { terminal_puts("[BT] A second adapter: only the first is used\n"); return 1; }
    struct hid_fn *h = &d->hid[0];
    memset(h, 0, sizeof(*h));
    h->kind = 3;
    h->iface = (uint8_t)iface;
    h->mps = mps > 64 ? 64 : mps;
    if (hid_configure(d, 0, ep, ival) != 0) { memset(h, 0, sizeof(*h)); return 1; }
    memset(&g_bt, 0, sizeof(g_bt));
    g_bt.dev = (int)(d - g_devs);
    g_bt.iface = iface;
    snprintf(g_bt.state, sizeof(g_bt.state), "starting");
    hid_queue(d, 0);
    terminal_printf("[BT] Adapter %04x:%04x on port %d: starting\n", d->vendor, d->product, d->port);
    bt_cmd(0x0C03, NULL, 0);                                               /* HCI reset */
    return 1;
}

static void bt_tick(void)
{
    if (g_bt.dev < 0 || !g_bt.scanning) return;
    if (g_kstate.uptime_ticks >= g_bt.scan_until) bt_scan_stop();
}

/* Start looking for nearby devices (about 12 s). 0 started, -1 no adapter. */
int bt_scan(void)
{
    if (kmutex_lock(g_lock) != 0) return -1;
    int rc = -1;
    if (g_bt.dev >= 0 && g_bt.ready && !g_bt.scanning) {
        g_bt.nfound = 0;
        uint8_t inq[5] = { 0x33, 0x8B, 0x9E, 0x0A, 0x00 };                  /* GIAC, 12.8 s, no limit */
        bt_cmd(0x0401, inq, 5);
        if (g_bt.le_ok) {
            uint8_t sp[7] = { 0x01, 0x30, 0x00, 0x30, 0x00, 0x00, 0x00 };   /* active, 30 ms window */
            bt_cmd(0x200B, sp, 7);
            uint8_t on[2] = { 1, 1 };
            bt_cmd(0x200C, on, 2);
        }
        g_bt.scanning = 1;
        g_bt.scan_until = g_kstate.uptime_ticks + 1200;
        snprintf(g_bt.state, sizeof(g_bt.state), "scanning");
        rc = 0;
    } else if (g_bt.scanning) rc = 0;
    kmutex_unlock(g_lock);
    return rc;
}

/* For Settings, the Terminal and the AI. */
int bt_status(char *out, size_t n)
{
    if (g_bt.dev < 0) { snprintf(out, n, "no Bluetooth adapter"); return -1; }
    if (!g_bt.ready) { snprintf(out, n, "adapter %s", g_bt.state[0] ? g_bt.state : "not answering"); return 0; }
    snprintf(out, n, "%02X:%02X:%02X:%02X:%02X:%02X, %s", g_bt.addr[5], g_bt.addr[4], g_bt.addr[3], g_bt.addr[2],
             g_bt.addr[1], g_bt.addr[0], g_bt.state);
    return 1;
}

static const char *bt_kind(const bt_found_t *f)
{
    if (f->appearance) {
        int cat = f->appearance >> 6;
        switch (cat) {
        case 1: return "phone"; case 2: return "computer"; case 3: return "watch"; case 15: return "input device";
        case 37: return "audio"; case 16: return "glucose meter";
        }
        if (f->appearance == 0x03C1) return "keyboard";
        if (f->appearance == 0x03C2) return "mouse";
    }
    switch ((f->cod >> 8) & 0x1F) {
    case 1: return "computer";
    case 2: return "phone";
    case 4: return "audio";
    case 5: return (f->cod & 0xC0) == 0x40 ? "keyboard" : (f->cod & 0xC0) == 0x80 ? "mouse" : "input device";
    case 6: return "printer / camera";
    case 7: return "watch";
    }
    return f->le ? "LE device" : "device";
}

int bt_device(int i, char *name, size_t nn, char *addr, size_t an, const char **kind, int *rssi)
{
    if (i < 0 || i >= g_bt.nfound) return -1;
    bt_found_t *f = &g_bt.found[i];
    snprintf(name, nn, "%s", f->name[0] ? f->name : "(unnamed)");
    snprintf(addr, an, "%02X:%02X:%02X:%02X:%02X:%02X", f->addr[5], f->addr[4], f->addr[3], f->addr[2], f->addr[1], f->addr[0]);
    *kind = bt_kind(f);
    *rssi = f->rssi;
    return 0;
}

int bt_scanning(void) { return g_bt.scanning || g_bt.naming; }

/* Every 10 ms: reports to the input layer, next transfers queued, key repeat. */
static void usb_input_process(void)
{
    for (;;) {
        kthread_sleep(1);
        if (kmutex_lock(g_lock) != 0) continue;
        drain_events();
        for (int i = 0; i < USB_MAX_DEVS; i++) {
            usb_dev_t *d = &g_devs[i];
            if (!d->used) continue;
            for (int f = 0; f < 2; f++) {
                struct hid_fn *h = &d->hid[f];
                if (!h->kind || !h->ready) continue;
                h->ready = 0;
                h->reports++;
                if (h->kind == 1) hid_keyboard(h);
                else if (h->kind == 3) bt_rx(h->report, (int)h->len);
                else hid_pointer(h);
                hid_queue(d, f);
            }
        }
        bt_tick();
        if (g_rep_key && g_kstate.uptime_ticks >= g_rep_next) {           /* held key: repeat */
            send_key(HID_SET1[g_rep_key], 0);
            g_rep_next = g_kstate.uptime_ticks + g_rep_every;
        }
        kmutex_unlock(g_lock);
    }
}

/* Returns 1 if a device was set up on the port. */
static int detach(usb_dev_t *d);
/* ==========================================================================
 * USB 2 hubs: monitors, docks, keyboards with ports, plain hubs. Their ports
 * are powered, then checked with the plug-in scan like root ports; a device
 * behind a hub is addressed through the xHCI route string (and the hub's
 * transaction translator for full/low-speed devices). USB 3 hubs show up
 * twice, as a USB 2 hub and a USB 3 hub: USB 2 devices work through the
 * USB 2 side; the USB 3 side is not driven yet.
 * ========================================================================== */
static int enumerate_device(int port, int speed, usb_dev_t *hub, int hub_port);

static void hub_attach(usb_dev_t *d)
{
    if (d->speed >= 4) {
        snprintf(d->name, sizeof(d->name), "USB 3 hub (USB 3 side)");
        terminal_printf("[USB] Port %d: USB 3 hub: its USB 2 side carries keyboards, mice and printers\n", d->port);
        return;
    }
    if (d->depth >= 4) { terminal_puts("[USB] Hub nested too deep: ignored\n"); return; }
    uint8_t hd[16];
    if (control(d, 0xA0, 6, 0x2900, 0, hd, 9) != 0) { terminal_puts("[USB] Hub: no hub descriptor\n"); return; }
    int nports = hd[2] > 15 ? 15 : hd[2];
    uint16_t chars = (uint16_t)(hd[3] | (hd[4] << 8));
    /* tell the controller it is a hub (ports, transaction translator think time) */
    memset(d->in_ctx, 0, 2 * (size_t)g_ctx_size);
    ctx(d->in_ctx, 0)[1] = 1;
    memcpy(ctx(d->in_ctx, 1), ctx(d->out_ctx, 0), (size_t)g_ctx_size);
    uint32_t *slot = ctx(d->in_ctx, 1);
    slot[0] |= 1u << 26;                                       /* Hub */
    slot[1] = (slot[1] & 0x00FFFFFF) | ((uint32_t)nports << 24);
    if (d->speed == 3) slot[2] = (slot[2] & ~(3u << 16)) | ((uint32_t)((chars >> 5) & 3) << 16);
    command((uint64_t)(uintptr_t)d->in_ctx, (TRB_CONFIG_EP << 10) | ((uint32_t)d->slot << 24), NULL);
    for (int p = 1; p <= nports; p++) control(d, 0x23, 3, 8, (uint16_t)p, NULL, 0);   /* SET_FEATURE PORT_POWER */
    delay_ms((uint32_t)hd[5] * 2 + 100);
    d->is_hub = 1;
    d->hub_ports = nports;
    snprintf(d->name, sizeof(d->name), "USB hub (%d ports)", nports);
    snprintf(d->driver, sizeof(d->driver), "usb-hub");
    terminal_printf("[USB] Port %d: hub with %d ports ready\n", d->port, nports);
}

static usb_dev_t *child_on(usb_dev_t *hub, int p)
{
    for (int i = 0; i < USB_MAX_DEVS; i++)
        if (g_devs[i].used && g_devs[i].parent == (int)(hub - g_devs) && g_devs[i].hub_port == p) return &g_devs[i];
    return NULL;
}

static int hub_port_status(usb_dev_t *hub, int p, uint16_t *status, uint16_t *change)
{
    uint8_t st[4];
    if (control(hub, 0xA3, 0, 0, (uint16_t)p, st, 4) != 0) return -1;
    *status = (uint16_t)(st[0] | (st[1] << 8));
    *change = (uint16_t)(st[2] | (st[3] << 8));
    return 0;
}

/* One look at every port of every hub: new devices set up, gone ones removed.
 * Drives that appear or go are added to the lists for (un)mounting. */
static void hubs_scan(int *added, int *na, int *removed, int *nr)
{
    for (int pass = 0; pass < 4; pass++) {                    /* hubs found behind hubs: next pass */
        int found = 0;
        for (int i = 0; i < USB_MAX_DEVS; i++) {
            usb_dev_t *hub = &g_devs[i];
            if (!hub->used || !hub->is_hub) continue;
            for (int p = 1; p <= hub->hub_ports; p++) {
                uint16_t status, change;
                if (hub_port_status(hub, p, &status, &change) != 0) continue;
                if (change & 1) control(hub, 0x23, 1, 16, (uint16_t)p, NULL, 0);        /* clear C_PORT_CONNECTION */
                usb_dev_t *c = child_on(hub, p);
                if (!(status & 1)) {                          /* nothing there */
                    hub->hub_tries[p] = 0;
                    if (c) { int dev = detach(c); if (dev >= 0 && *nr < USB_MAX_DEVS) removed[(*nr)++] = dev; }
                    continue;
                }
                if (c || hub->hub_tries[p] >= 3) continue;
                control(hub, 0x23, 3, 4, (uint16_t)p, NULL, 0);                         /* SET_FEATURE PORT_RESET */
                int done = 0;
                for (int t = 0; t < 50 && !done; t++) {
                    delay_ms(10);
                    if (hub_port_status(hub, p, &status, &change) == 0 && ((change & 0x10) || !(status & 0x10))) done = 1;
                }
                control(hub, 0x23, 1, 20, (uint16_t)p, NULL, 0);                        /* clear C_PORT_RESET */
                delay_ms(20);
                if (hub_port_status(hub, p, &status, &change) != 0 || !(status & 2)) { hub->hub_tries[p]++; continue; }
                int speed = (status & 0x200) ? 2 : (status & 0x400) ? 3 : 1;           /* low, high, else full */
                if (enumerate_device(hub->port, speed, hub, p)) {
                    usb_dev_t *n = child_on(hub, p);
                    if (n && n->block_dev >= 0 && *na < USB_MAX_DEVS) added[(*na)++] = n->block_dev;
                    if (n && n->is_hub) found = 1;
                    g_storage_generation++;
                } else {
                    hub->hub_tries[p]++;
                }
            }
        }
        if (!found) break;
    }
}

/* Set up the device on root port `port`, or (hub != NULL) on port `hub_port`
 * of that hub. Returns 1 if a device was set up. */
static int enumerate_device(int port, int speed, usb_dev_t *hub, int hub_port)
{
    usb_dev_t *d = NULL;
    for (int i = 0; i < USB_MAX_DEVS; i++)
        if (!g_devs[i].used && !g_devs[i].slot) { d = &g_devs[i]; break; }
    if (!d) return 0;
    memset(d, 0, sizeof(*d));
    d->block_dev = -1;
    d->parent = hub ? (int)(hub - g_devs) : -1;
    d->hub_port = hub_port;
    d->depth = hub ? hub->depth + 1 : 0;
    d->route = hub ? hub->route | ((uint32_t)(hub_port > 15 ? 15 : hub_port) << (4 * hub->depth)) : 0;
    if (d - g_devs >= g_dev_count) g_dev_count = (int)(d - g_devs) + 1;
    trb_t ev;

    if (command(0, TRB_ENABLE_SLOT << 10, &ev) != CC_SUCCESS) return 0;
    d->slot = (int)(ev.control >> 24);
    d->port = port;
    d->speed = speed;
    d->out_ctx = (uint8_t *)dma_alloc(1);
    d->in_ctx = (uint8_t *)dma_alloc(2);
    d->buf = (uint8_t *)dma_alloc(MSC_BUF / 4096);
    if (!d->out_ctx || !d->in_ctx || !d->buf || ring_init(&d->ep0)) goto fail;
    g_dcbaa[d->slot] = (uint64_t)(uintptr_t)d->out_ctx;

    uint16_t mps0 = speed == 4 ? 512 : speed == 3 ? 64 : 8;
    ctx(d->in_ctx, 0)[1] = 3;                               /* add slot + EP0 */
    uint32_t *slot = ctx(d->in_ctx, 1);
    slot[0] = ((uint32_t)speed << 20) | (1u << 27) | (d->route & 0xFFFFF);
    slot[1] = (uint32_t)port << 16;
    if (hub && hub->speed == 3 && speed <= 2)                /* full/low speed behind a high-speed hub: its TT */
        slot[2] = (uint32_t)hub->slot | ((uint32_t)hub_port << 8);
    uint32_t *ep0 = ctx(d->in_ctx, 2);
    ep0[1] = (3u << 1) | (4u << 3) | ((uint32_t)mps0 << 16);
    uint64_t deq = (uint64_t)(uintptr_t)d->ep0.trbs | 1;
    ep0[2] = (uint32_t)deq; ep0[3] = (uint32_t)(deq >> 32);
    ep0[4] = 8;

    if (command((uint64_t)(uintptr_t)d->in_ctx, (TRB_ADDRESS_DEV << 10) | ((uint32_t)d->slot << 24), NULL)
        != CC_SUCCESS) {
        terminal_printf("[USB] Port %d: device did not accept an address\n", port);
        goto fail;
    }

    uint8_t desc[18];
    if (speed <= 2) {
        /* Full-speed devices may use 64-byte control packets: learn the size
         * from the first 8 bytes, then tell the controller (Evaluate Context). */
        if (control(d, 0x80, 6, 0x0100, 0, desc, 8) != 0) goto fail;
        if (desc[7] && desc[7] != mps0) {
            memset(d->in_ctx, 0, 3 * (size_t)g_ctx_size);
            ctx(d->in_ctx, 0)[1] = 2;                               /* EP0 */
            uint32_t *e0 = ctx(d->in_ctx, 2);
            memcpy(e0, ctx(d->out_ctx, 1), (size_t)g_ctx_size);
            e0[1] = (e0[1] & 0xFFFF) | ((uint32_t)desc[7] << 16);
            if (command((uint64_t)(uintptr_t)d->in_ctx, (13u << 10) | ((uint32_t)d->slot << 24), NULL) != CC_SUCCESS)
                goto fail;
        }
    }
    if (control(d, 0x80, 6, 0x0100, 0, desc, 18) != 0) goto fail;
    d->vendor = (uint16_t)(desc[8] | (desc[9] << 8));
    d->product = (uint16_t)(desc[10] | (desc[11] << 8));
    d->dev_class = desc[4]; d->dev_subclass = desc[5]; d->dev_protocol = desc[6];

    uint8_t cfg[512];
    if (control(d, 0x80, 6, 0x0200, 0, cfg, 9) != 0) goto fail;
    uint16_t total = (uint16_t)(cfg[2] | (cfg[3] << 8));
    if (total > sizeof(cfg)) total = sizeof(cfg);
    if (control(d, 0x80, 6, 0x0200, 0, cfg, total) != 0) goto fail;

    /* First interface decides what the device is; note bulk endpoints. */
    int iface_seen = 0, is_msc = 0;
    uint8_t ep_in = 0, ep_out = 0;
    uint16_t mps_in = 0, mps_out = 0;
    for (int i = 0; i + 2 <= total && cfg[i] >= 2; i += cfg[i]) {
        if (cfg[i + 1] == 4 && !iface_seen) {               /* interface */
            iface_seen = 1;
            if (d->dev_class == 0) {
                d->dev_class = cfg[i + 5]; d->dev_subclass = cfg[i + 6]; d->dev_protocol = cfg[i + 7];
            }
            is_msc = cfg[i + 5] == 8 && cfg[i + 7] == 0x50;
        } else if (cfg[i + 1] == 5 && is_msc && (cfg[i + 3] & 3) == 2) {   /* bulk endpoint */
            uint16_t mps = (uint16_t)(cfg[i + 4] | (cfg[i + 5] << 8));
            if (cfg[i + 2] & 0x80) { if (!ep_in) { ep_in = cfg[i + 2]; mps_in = mps; } }
            else                   { if (!ep_out) { ep_out = cfg[i + 2]; mps_out = mps; } }
        }
    }

    snprintf(d->name, sizeof(d->name), "%s", class_name(d->dev_class, d->dev_subclass, d->dev_protocol));
    d->used = 1;
    if (hub) terminal_printf("[USB] Port %d, hub port %d: %s (%04x:%04x)\n", port, hub_port, d->name, d->vendor, d->product);
    else terminal_printf("[USB] Port %d: %s (%04x:%04x)\n", port, d->name, d->vendor, d->product);

    if (control(d, 0x00, 9, cfg[5], 0, NULL, 0) != 0)       /* SET_CONFIGURATION */
        return 1;
    if (is_msc && ep_in && ep_out)
        msc_attach(d, ep_in, mps_in, ep_out, mps_out);
    else if (d->dev_class == 9)
        hub_attach(d);
    else if (!printer_attach(d, cfg, total) && !bt_attach(d, cfg, total))
        hid_attach(d, cfg, total);                           /* keyboards, mice, touch screens */
    if (d->driver[0]) {                                      /* tell the owner what was plugged in */
        static const char *const what[] = { "keyboard", "mouse", "tablet", "Printer", "Bluetooth", "hub" };
        for (int k = 0; k < 6; k++)
            if (strstr(d->name, what[k])) {
                char m[80];
                snprintf(m, sizeof(m), "Connected: %s", d->name);
                if (g_dev_events) scheduler_post_event(m);
                break;
            }
    }
    return 1;

fail:
    if (d->slot) {
        g_dcbaa[d->slot] = 0;
        command(0, (10u << 10) | ((uint32_t)d->slot << 24), NULL);     /* DISABLE_SLOT */
    }
    device_free(d);
    return 0;
}

/* The device on a port was unplugged. Returns its block device or -1. */
static int g_orphan_drives[USB_MAX_DEVS], g_orphans;     /* drives that went with a hub: unmount later */

static int detach(usb_dev_t *d)
{
    for (int i = 0; i < USB_MAX_DEVS; i++)                  /* a hub: everything behind it first */
        if (g_devs[i].used && g_devs[i].parent == (int)(d - g_devs)) {
            int cdev = detach(&g_devs[i]);
            if (cdev >= 0 && g_orphans < USB_MAX_DEVS) g_orphan_drives[g_orphans++] = cdev;
        }
    int dev = d->block_dev;
    terminal_printf("[USB] Port %d: %s removed\n", d->port, d->name);
    if (g_bt.dev == (int)(d - g_devs)) { memset(&g_bt, 0, sizeof(g_bt)); g_bt.dev = -1; }
    if (d->driver[0] && dev < 0 && g_dev_events) {
        char m[80];
        snprintf(m, sizeof(m), "Disconnected: %s", d->name);
        scheduler_post_event(m);
    }
    if (dev >= 0) block_remove(dev);
    g_dcbaa[d->slot] = 0;
    command(0, (10u << 10) | ((uint32_t)d->slot << 24), NULL);         /* DISABLE_SLOT */
    device_free(d);
    return dev;
}

/* ---- Controller bring-up ------------------------------------------------- */
static int wait32(volatile uint8_t *base, uint32_t off, uint32_t mask, uint32_t want, uint32_t ms)
{
    uint64_t end = g_kstate.uptime_ticks + ms / 10 + 2;
    while ((rd32(base, off) & mask) != want)
        if (g_kstate.uptime_ticks > end) return -1;
    return 0;
}

#define PORT_RO_RWS  ((1u << 0) | (1u << 3) | (0xFu << 10) | (1u << 30) | (0xFu << 5) | (1u << 9) | (3u << 14) | (7u << 25))

static usb_dev_t *device_on_port(int port)
{
    for (int i = 0; i < USB_MAX_DEVS; i++)
        if (g_devs[i].used && g_devs[i].parent < 0 && g_devs[i].port == port) return &g_devs[i];
    return NULL;
}

/* Enable the port if needed and set up the device on it. Returns 1 if a
 * device is now working there. */
static int port_bringup(int p)
{
    uint32_t off = 0x400 + (uint32_t)(p - 1) * 0x10;
    uint32_t sc = rd32(g_op, off);
    if (!(sc & 1)) return 0;                                /* nothing connected */

    if (!(sc & 2) && ((sc >> 5) & 15) != 5) {               /* USB 2 (not USB 3 RxDetect): reset */
        wr32(g_op, off, (sc & PORT_RO_RWS) | (1u << 4));
        if (wait32(g_op, off, 1u << 21, 1u << 21, 500)) return 0;
        delay_ms(20);
    }
    sc = rd32(g_op, off);
    wr32(g_op, off, (sc & PORT_RO_RWS) | (0x7Fu << 17));    /* clear change bits */
    if (!(sc & 2)) return 0;                                /* not enabled (yet) */
    return enumerate_device(p, (int)((sc >> 10) & 15), NULL, 0);
}

/* Consume pending events (port changes etc.) so the event ring never fills. */
static void drain_events(void)
{
    /* (also files key and mouse reports: route_event) */
    for (int n = 0; n < RING_TRBS; n++) {
        trb_t *e = &g_evt[g_evt_index];
        if ((e->control & 1) != g_evt_cycle) break;
        trb_t ev = *e;
        if (++g_evt_index == RING_TRBS) { g_evt_index = 0; g_evt_cycle ^= 1; }
        wr64(g_rt, 0x20 + 0x18, (uint64_t)(uintptr_t)&g_evt[g_evt_index] | (1u << 3));
        route_event(&ev);
    }
}

static int usb_device_count(void);

static void usb_hotplug_process(void)
{
    for (;;) {
        kthread_sleep(50);
        int added[USB_MAX_DEVS], removed[USB_MAX_DEVS], na = 0, nr = 0;

        kmutex_lock(g_lock);
        drain_events();
        for (int p = 1; p <= g_max_ports && p < 256; p++) {
            uint32_t off = 0x400 + (uint32_t)(p - 1) * 0x10;
            uint32_t sc = rd32(g_op, off);
            usb_dev_t *d = device_on_port(p);

            if (!(sc & 1)) {                                /* empty */
                g_port_tries[p] = 0;
                if (d) {
                    int dev = detach(d);
                    if (dev >= 0) removed[nr++] = dev;
                }
                if (sc & (0x7Fu << 17)) wr32(g_op, off, (sc & PORT_RO_RWS) | (0x7Fu << 17));
                continue;
            }
            if (d || g_port_tries[p] >= 3) continue;        /* already set up / gave up / ejected */

            if (port_bringup(p)) {
                d = device_on_port(p);
                if (d && d->block_dev >= 0) added[na++] = d->block_dev;
                else if (d) g_storage_generation++;          /* device manager refresh */
            } else {
                g_port_tries[p]++;
            }
        }
        hubs_scan(added, &na, removed, &nr);                 /* and every hub's ports */
        kmutex_unlock(g_lock);

        /* File systems are mounted outside the USB lock: they read through it. */
        for (int i = 0; i < nr; i++) fatfs_unmount_dev(removed[i]);
        while (g_orphans > 0) { fatfs_unmount_dev(g_orphan_drives[--g_orphans]); nr++; }
        for (int i = 0; i < na; i++) fatfs_mount_dev(added[i]);
        if (nr) scheduler_post_event("USB drive removed");
    }
}

/* Safe removal: tell the drive to stop (SCSI START STOP UNIT, eject), then
 * release it. The port stays off until the drive is re-plugged or enabled
 * again. Returns 0, or -1 if no USB device is on that port. */
int usb_eject_port(int port)
{
    if (!usb_ready || port < 1 || port >= 256) return -1;
    kmutex_lock(g_lock);
    usb_dev_t *d = device_on_port(port);
    int dev = d ? d->block_dev : -1;
    kmutex_unlock(g_lock);
    if (!d) return -1;

    if (dev >= 0) {
        fatfs_unmount_dev(dev);                     /* nothing reads it any more */
        block_flush(dev);
    }
    kmutex_lock(g_lock);
    d = device_on_port(port);
    if (d) {
        if (d->bulk_in_dci && d->block_dev >= 0) {
            uint8_t cdb[6] = { 0x1B, 0, 0, 0, 0x02, 0 };    /* START STOP UNIT: LoEj=1, Start=0 */
            scsi(d, cdb, 6, 0, NULL, 0);
        }
        detach(d);
        g_port_tries[port] = PORT_EJECTED;
    }
    kmutex_unlock(g_lock);
    g_storage_generation++;
    return 0;
}

/* Undo usb_eject_port: the hot-plug thread sets the device up again. */
int usb_enable_port(int port)
{
    if (port < 1 || port >= 256 || g_port_tries[port] != PORT_EJECTED) return -1;
    g_port_tries[port] = 0;
    return 0;
}

/* Ports holding a device that was ejected but is still plugged in. */
int usb_ejected_ports(int *ports, int max)
{
    int n = 0;
    for (int p = 1; p <= g_max_ports && p < 256 && n < max; p++)
        if (g_port_tries[p] == PORT_EJECTED && (rd32(g_op, 0x400 + (uint32_t)(p - 1) * 0x10) & 1)) ports[n++] = p;
    return n;
}

/* USB port of a block device (usbN), or -1. */
int usb_port_of_block(int dev)
{
    for (int i = 0; i < USB_MAX_DEVS; i++)
        if (g_devs[i].used && g_devs[i].block_dev == dev) return g_devs[i].port;
    return -1;
}

void usb_start_hotplug(void)
{
    if (!usb_ready) return;
    g_dev_events = 1;                                       /* from now on: notify plug-ins */
    proc_spawn("usb", usb_hotplug_process, PRIO_SYSTEM, 0);
    proc_spawn("usb-input", usb_input_process, PRIO_SYSTEM, 0);
}

void usb_init(void)
{
    g_kstate.usb_ready = 0;
    g_kstate.camera_ready = 0;

    pci_device_t *pci = NULL;
    for (int i = 0; (pci = pci_get(i)) != NULL; i++)
        if (pci->class_code == 0x0C && pci->subclass == 0x03 && pci->prog_if == 0x30) break;
    if (!pci) {
        terminal_puts("[USB] No USB 3 (xHCI) controller found\n");
        return;
    }

    uint64_t bar = (pci->bar[0] & ~0xFULL) | ((pci->bar[0] & 4) ? (uint64_t)pci->bar[1] << 32 : 0);
    if (!bar || bar >= 0x100000000ULL) {
        terminal_puts("[USB] xHCI registers are outside the mapped range\n");
        return;
    }
    g_cap = (volatile uint8_t *)vmm_map_range(bar, 0x10000, VMM_PROT_RW | VMM_PROT_NOCACHE);
    g_op = g_cap + (rd32(g_cap, 0) & 0xFF);
    g_rt = g_cap + (rd32(g_cap, 0x18) & ~0x1Fu);
    g_db = (volatile uint32_t *)(g_cap + (rd32(g_cap, 0x14) & ~0x3u));
    uint32_t hcs1 = rd32(g_cap, 4), hcs2 = rd32(g_cap, 8);
    g_max_ports = (int)(hcs1 >> 24);
    g_ctx_size = (rd32(g_cap, 0x10) & 4) ? 64 : 32;

    /* BIOS handoff: some firmware keeps the controller until asked. */
    uint32_t xecp = (rd32(g_cap, 0x10) >> 16) << 2;
    for (int guard = 0; xecp && guard < 32; guard++) {
        uint32_t v = rd32(g_cap, xecp);
        if ((v & 0xFF) == 1) {
            wr32(g_cap, xecp, v | (1u << 24));
            wait32(g_cap, xecp, (1u << 16), 0, 1000);
            break;
        }
        uint32_t next = (v >> 8) & 0xFF;
        xecp = next ? xecp + next * 4 : 0;
    }

    wr32(g_op, 0, rd32(g_op, 0) & ~1u);                     /* stop */
    wait32(g_op, 4, 1, 1, 100);
    wr32(g_op, 0, 2);                                       /* reset */
    if (wait32(g_op, 0, 2, 0, 1000) || wait32(g_op, 4, 1u << 11, 0, 1000)) {
        terminal_puts("[USB] Controller did not come out of reset\n");
        return;
    }

    wr32(g_op, 0x38, MAX_SLOTS);
    g_dcbaa = (uint64_t *)dma_alloc(1);
    uint32_t scratch = ((hcs2 >> 27) & 31) | (((hcs2 >> 21) & 31) << 5);
    if (!g_dcbaa) return;
    if (scratch) {
        uint64_t *arr = (uint64_t *)dma_alloc(1);
        if (!arr || scratch > 512) return;
        for (uint32_t i = 0; i < scratch; i++) {
            void *pg = dma_alloc(1);
            if (!pg) return;
            arr[i] = (uint64_t)(uintptr_t)pg;
        }
        g_dcbaa[0] = (uint64_t)(uintptr_t)arr;
    }
    wr64(g_op, 0x30, (uint64_t)(uintptr_t)g_dcbaa);

    if (ring_init(&g_cmd)) return;
    wr64(g_op, 0x18, (uint64_t)(uintptr_t)g_cmd.trbs | 1);

    g_evt = (trb_t *)dma_alloc(1);
    uint64_t *erst = (uint64_t *)dma_alloc(1);
    if (!g_evt || !erst) return;
    erst[0] = (uint64_t)(uintptr_t)g_evt;
    erst[1] = RING_TRBS;
    g_evt_index = 0; g_evt_cycle = 1;
    wr32(g_rt, 0x20 + 0x08, 1);                             /* one segment */
    wr64(g_rt, 0x20 + 0x18, (uint64_t)(uintptr_t)g_evt);
    wr64(g_rt, 0x20 + 0x10, (uint64_t)(uintptr_t)erst);

    wr32(g_op, 0, 1);                                       /* run */
    if (wait32(g_op, 4, 1, 0, 1000)) {
        terminal_puts("[USB] Controller did not start\n");
        return;
    }
    usb_ready = 1;
    g_kstate.usb_ready = 1;
    terminal_printf("[USB] xHCI controller running, %d ports\n", g_max_ports);

    for (int i = 0; i < USB_MAX_DEVS; i++) g_devs[i].block_dev = -1;
    g_lock = kmutex_create("usb");
    delay_ms(100);                                          /* let ports settle */
    for (int p = 1; p <= g_max_ports; p++)
        port_bringup(p);
    {
        int added[USB_MAX_DEVS], removed[USB_MAX_DEVS], na = 0, nr = 0;
        hubs_scan(added, &na, removed, &nr);                 /* drives mount when the file system starts */
    }
    terminal_printf("[USB] %d device(s) found\n", usb_device_count());
}

int usb_is_ready(void)    { return usb_ready; }
/* For the device manager: devices currently connected. */
static int usb_device_count(void)
{
    int n = 0;
    for (int i = 0; i < USB_MAX_DEVS; i++) if (g_devs[i].used) n++;
    return n;
}

int usb_device_total(void) { return usb_device_count(); }

int usb_device_info(int nth, char *name, size_t name_len, char *driver, size_t drv_len,
                    uint16_t *vendor, uint16_t *product, int *port)
{
    for (int i = 0; i < USB_MAX_DEVS; i++) {
        if (!g_devs[i].used || nth--) continue;
        snprintf(name, name_len, "%s", g_devs[i].name);
        snprintf(driver, drv_len, "%s", g_devs[i].driver);
        *vendor = g_devs[i].vendor;
        *product = g_devs[i].product;
        *port = g_devs[i].port;
        return 0;
    }
    return -1;
}

/* Console "usb-test": what is connected and what its HID functions received. */
void usb_debug(void)
{
    terminal_printf("[USB] %s, %d device(s)\n", usb_ready ? "xHCI running" : "no controller", usb_device_count());
    for (int i = 0; i < USB_MAX_DEVS; i++) {
        usb_dev_t *d = &g_devs[i];
        if (!d->used) continue;
        terminal_printf("[USB]   port %d slot %d: %s (%04x:%04x) class %02x/%02x/%02x driver %s\n", d->port, d->slot, d->name,
                        d->vendor, d->product, d->dev_class, d->dev_subclass, d->dev_protocol, d->driver[0] ? d->driver : "-");
        for (int f = 0; f < 2; f++)
            if (d->hid[f].kind)
                terminal_printf("[USB]     %s on endpoint %d: %u reports\n", d->hid[f].kind == 1 ? "keyboard" : "pointer",
                                d->hid[f].dci, d->hid[f].reports);
    }
}
