/*
 * JARVIS AI OS — Realtek Ethernet (drivers/rtl8169.c)
 *
 * The Ethernet chips on most desktop and laptop motherboards:
 *   RTL8111 / RTL8168 (gigabit, PCIe)        10ec:8168 8161 8162 8167
 *   RTL8101 / 8102 / 8103 / 8105 / 8106      10ec:8136 (fast Ethernet)
 *   RTL8169 (gigabit, PCI)                    10ec:8169
 *   RTL8125 (2.5 gigabit) and Killer E3000    10ec:8125 3000
 * Not the old RTL8139 (10ec:8139): a different design.
 *
 * Like drivers/nic.c (Intel e1000) it only sends and receives Ethernet frames;
 * kernel/net.c does the rest. Polled, interrupts masked. Descriptor rings and
 * buffers are in low physical memory, reached through the identity map.
 *
 * Newer chips (RTL8168g and later, RTL8125) start with the "out of band"
 * management firmware owning the MAC and with receive gated; both are
 * released here the way Linux r8169 does it. PHY firmware patches are not
 * loaded: links come up on the chips' defaults, which works for most boards.
 */
#include "../kernel/kernel.h"
#include <string.h>

#define R_IDR0      0x00
#define R_MAR0      0x08
#define R_TNPDS     0x20
#define R_CMD       0x37
#define R_TPPOLL    0x38          /* 8168/8169/8101 */
#define R_IMR       0x3C          /* 16-bit (8125: 0x38, 32-bit) */
#define R_ISR       0x3E          /* 16-bit (8125: 0x3C, 32-bit) */
#define R_TCR       0x40
#define R_RCR       0x44
#define R_9346      0x50
#define R_PHYAR     0x60
#define R_PHYSTATUS 0x6C
#define R_TPPOLL_8125 0x90
#define R_GPHY_OCP  0xB8
#define R_MCU       0xD3
#define R_RMS       0xDA
#define R_CPCR      0xE0
#define R_RDSAR     0xE4
#define R_ETTHR     0xEC
#define R_MISC      0xF0

#define CMD_RST     0x10
#define CMD_RE      0x08
#define CMD_TE      0x04

#define D_OWN  (1u << 31)
#define D_EOR  (1u << 30)
#define D_FS   (1u << 29)
#define D_LS   (1u << 28)
#define D_RES  (1u << 21)         /* receive error summary */

#define NDESC    64
#define BUFSZ    2048

typedef struct { volatile uint32_t opts1, opts2; volatile uint64_t addr; } __attribute__((packed)) desc_t;

static volatile uint8_t *mmio;
static uint16_t iobase;
static int is_8125, new_gen, ready;
static desc_t *rxd, *txd;
static uint8_t *rxb, *txb;
static int rx_i, tx_i;
static uint8_t mac[6];
static uint64_t g_rx, g_tx;
static pci_device_t *g_dev;

static uint8_t  r8(uint32_t o)  { if (mmio) return *(volatile uint8_t *)(mmio + o); uint8_t v; __asm__ volatile("inb %1,%0" : "=a"(v) : "Nd"((uint16_t)(iobase + o))); return v; }
static uint16_t r16(uint32_t o) { if (mmio) return *(volatile uint16_t *)(mmio + o); uint16_t v; __asm__ volatile("inw %1,%0" : "=a"(v) : "Nd"((uint16_t)(iobase + o))); return v; }
static uint32_t r32(uint32_t o) { if (mmio) return *(volatile uint32_t *)(mmio + o); uint32_t v; __asm__ volatile("inl %1,%0" : "=a"(v) : "Nd"((uint16_t)(iobase + o))); return v; }
static void w8(uint32_t o, uint8_t v)   { if (mmio) *(volatile uint8_t *)(mmio + o) = v;  else __asm__ volatile("outb %0,%1" :: "a"(v), "Nd"((uint16_t)(iobase + o))); }
static void w16(uint32_t o, uint16_t v) { if (mmio) *(volatile uint16_t *)(mmio + o) = v; else __asm__ volatile("outw %0,%1" :: "a"(v), "Nd"((uint16_t)(iobase + o))); }
static void w32(uint32_t o, uint32_t v) { if (mmio) *(volatile uint32_t *)(mmio + o) = v; else __asm__ volatile("outl %0,%1" :: "a"(v), "Nd"((uint16_t)(iobase + o))); }

static void udelay(int us) { while (us-- > 0) __asm__ volatile("outb %%al, $0x80" ::: "memory"); }

int rtl_supported(const pci_device_t *d)
{
    if (!d || d->vendor_id != 0x10EC) return 0;
    switch (d->device_id) {
    case 0x8168: case 0x8161: case 0x8162: case 0x8167: case 0x8136: case 0x8169:
    case 0x8125: case 0x3000: case 0x2502: case 0x2600:
        return 1;
    }
    return 0;
}

/* ---- PHY (standard registers: 0 = control, 1 = status) ---- */
static int phy_read(int reg)
{
    if (new_gen) {                                   /* OCP access, page 0xA400 */
        w32(R_GPHY_OCP, (uint32_t)(0xA400 + reg * 2) << 15);
        for (int i = 0; i < 1000; i++) { udelay(10); uint32_t v = r32(R_GPHY_OCP); if (v & (1u << 31)) return (int)(v & 0xFFFF); }
        return -1;
    }
    w32(R_PHYAR, (uint32_t)(reg & 0x1F) << 16);
    for (int i = 0; i < 1000; i++) { udelay(25); uint32_t v = r32(R_PHYAR); if (v & (1u << 31)) return (int)(v & 0xFFFF); }
    return -1;
}

static void phy_write(int reg, int val)
{
    if (new_gen) {
        w32(R_GPHY_OCP, (1u << 31) | (uint32_t)(0xA400 + reg * 2) << 15 | (uint32_t)(val & 0xFFFF));
        for (int i = 0; i < 1000 && (r32(R_GPHY_OCP) & (1u << 31)); i++) udelay(10);
        return;
    }
    w32(R_PHYAR, (1u << 31) | (uint32_t)(reg & 0x1F) << 16 | (uint32_t)(val & 0xFFFF));
    for (int i = 0; i < 1000 && (r32(R_PHYAR) & (1u << 31)); i++) udelay(25);
}

static void rings_reset(void)
{
    memset(rxd, 0, NDESC * sizeof(desc_t));
    memset(txd, 0, NDESC * sizeof(desc_t));
    for (int i = 0; i < NDESC; i++) {
        rxd[i].addr = (uint64_t)(uintptr_t)(rxb + i * BUFSZ);
        rxd[i].opts1 = D_OWN | BUFSZ | (i == NDESC - 1 ? D_EOR : 0);
        txd[i].addr = (uint64_t)(uintptr_t)(txb + i * BUFSZ);
        txd[i].opts1 = i == NDESC - 1 ? D_EOR : 0;
    }
    rx_i = tx_i = 0;
}

static int program(void)
{
    ready = 0;
    w8(R_CMD, CMD_RST);
    for (int i = 0; i < 10000 && (r8(R_CMD) & CMD_RST); i++) udelay(10);
    if (r8(R_CMD) & CMD_RST) { terminal_puts("[NIC] Realtek: reset did not finish\n"); return -1; }

    uint32_t tcr = r32(R_TCR);
    uint32_t xid = tcr >> 20 & 0x7C0;
    new_gen = is_8125 || (xid >= 0x4C0 && xid != 0x7C0);
    if (new_gen) {
        /* the management firmware hands the MAC over; receive is ungated */
        w8(R_MCU, r8(R_MCU) & (uint8_t)~0x80);                    /* NOW_IS_OOB off */
        w32(R_MISC, r32(R_MISC) & ~(1u << 19));                    /* RXDV_GATED_EN off */
    }

    for (int i = 0; i < 6; i++) mac[i] = r8(R_IDR0 + (uint32_t)i);

    /* PHY powered up, auto-negotiation on */
    if (new_gen) w32(R_GPHY_OCP, 0);
    phy_write(0x1F, 0);                                            /* page 0 (old chips) */
    int bmcr = phy_read(0);
    if (bmcr >= 0 && ((bmcr & 0x0800) || !(bmcr & 0x1000))) phy_write(0, 0x1200);

    w8(R_9346, 0xC0);                                              /* unlock config */
    w16(R_CPCR, (uint16_t)(r16(R_CPCR) & ~(1u << 6)));            /* no VLAN tag stripping */
    w16(R_RMS, BUFSZ);
    if (!is_8125) w8(R_ETTHR, 0x3F);
    rings_reset();
    w32(R_TNPDS, (uint32_t)(uintptr_t)txd);
    w32(R_TNPDS + 4, (uint32_t)((uint64_t)(uintptr_t)txd >> 32));
    w32(R_RDSAR, (uint32_t)(uintptr_t)rxd);
    w32(R_RDSAR + 4, (uint32_t)((uint64_t)(uintptr_t)rxd >> 32));
    w8(R_9346, 0x00);

    w8(R_CMD, CMD_RE | CMD_TE);
    w32(R_TCR, (3u << 24) | (7u << 8));                            /* standard gap, unlimited DMA burst */
    w32(R_RCR, (is_8125 ? (8u << 27) : (7u << 13)) | (7u << 8) | 0x0E);   /* broadcast, multicast, ours */
    w32(R_MAR0, 0xFFFFFFFF);
    w32(R_MAR0 + 4, 0xFFFFFFFF);
    if (is_8125) { w32(0x38, 0); w32(0x3C, 0xFFFFFFFF); }          /* interrupts masked, status clear */
    else { w16(R_IMR, 0); w16(R_ISR, 0xFFFF); }

    terminal_printf("[NIC] Realtek %04x (chip 0x%03x%s), MAC %02x:%02x:%02x:%02x:%02x:%02x\n", g_dev->device_id,
                    (unsigned)(tcr >> 20 & 0x7CF), new_gen ? ", new" : "", mac[0], mac[1], mac[2], mac[3], mac[4], mac[5]);
    ready = 1;
    return 0;
}

int rtl_init(pci_device_t *d)
{
    g_dev = d;
    is_8125 = d->device_id == 0x8125 || d->device_id == 0x3000 || d->device_id == 0x2502 || d->device_id == 0x2600;
    /* the first memory BAR (32- or 64-bit); else the I/O BAR */
    mmio = NULL;
    iobase = 0;
    for (int i = 0; i < 6; i++) {
        uint32_t b = d->bar[i];
        if (!b) continue;
        if (b & 1) { if (!iobase) iobase = (uint16_t)(b & ~3u); continue; }
        uint64_t addr = b & ~0xFULL;
        if ((b & 6) == 4 && i < 5) { addr |= (uint64_t)d->bar[i + 1] << 32; }
        if (addr) { mmio = (volatile uint8_t *)vmm_map_range(addr, 0x1000, VMM_PROT_RW | VMM_PROT_NOCACHE); break; }
        if ((b & 6) == 4) i++;
    }
    if (!mmio && !iobase) { terminal_puts("[NIC] Realtek: no usable register window\n"); return -1; }

    uint64_t pages = 2 + 2 * (NDESC * BUFSZ / 4096);
    uint64_t mem = pmm_alloc_contiguous(pages);
    if (!mem || mem + pages * 4096 > 0xFFF00000ULL) { terminal_puts("[NIC] Realtek: no DMA memory\n"); return -1; }
    memset((void *)(uintptr_t)mem, 0, 2 * 4096);
    rxd = (desc_t *)(uintptr_t)mem;                       /* 256-byte aligned: page */
    txd = (desc_t *)(uintptr_t)(mem + 4096);
    rxb = (uint8_t *)(uintptr_t)(mem + 2 * 4096);
    txb = rxb + NDESC * BUFSZ;
    return program();
}

int rtl_restart(void) { return g_dev ? program() : -1; }
int rtl_link_up(void) { return ready && (r8(R_PHYSTATUS) & 0x02); }
void rtl_get_mac(uint8_t out[6]) { memcpy(out, mac, 6); }
void rtl_counters(uint64_t *rx, uint64_t *tx) { if (rx) *rx = g_rx; if (tx) *tx = g_tx; }

int rtl_send(const uint8_t *frame, size_t len)
{
    if (!ready || len > 1514) return -1;
    desc_t *d = &txd[tx_i];
    for (uint32_t spin = 0; d->opts1 & D_OWN; spin++) {           /* ring full: wait */
        if (spin > 20000000u) return -1;
        __asm__ volatile("pause");
    }
    uint8_t *b = txb + tx_i * BUFSZ;
    memcpy(b, frame, len);
    if (len < 60) { memset(b + len, 0, 60 - len); len = 60; }
    d->opts2 = 0;
    __asm__ volatile("" ::: "memory");
    d->opts1 = D_OWN | D_FS | D_LS | (uint32_t)len | (tx_i == NDESC - 1 ? D_EOR : 0);
    __asm__ volatile("mfence" ::: "memory");
    if (is_8125) w16(R_TPPOLL_8125, 1);
    else w8(R_TPPOLL, 0x40);                                        /* normal priority queue */
    tx_i = (tx_i + 1) % NDESC;
    g_tx++;
    return 0;
}

void rtl_poll(void)
{
    if (!ready) return;
    for (int n = 0; n < NDESC && !(rxd[rx_i].opts1 & D_OWN); n++) {
        uint32_t o = rxd[rx_i].opts1;
        size_t len = o & 0x3FFF;
        if ((o & D_FS) && (o & D_LS) && !(o & D_RES) && len > 18 && len <= BUFSZ) {
            g_rx++;
            net_receive(rxb + rx_i * BUFSZ, len - 4);              /* without the CRC */
        }
        rxd[rx_i].opts2 = 0;
        __asm__ volatile("" ::: "memory");
        rxd[rx_i].opts1 = D_OWN | BUFSZ | (rx_i == NDESC - 1 ? D_EOR : 0);
        rx_i = (rx_i + 1) % NDESC;
    }
}
