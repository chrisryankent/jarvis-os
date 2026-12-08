/*
 * =============================================================================
 * JARVIS AI OS — NVMe SSD driver (drivers/nvme.c)
 * Language: C17
 *
 * Most PCs since about 2018 store everything on an NVMe SSD (an M.2 stick or
 * a PCIe card). This driver finds every NVMe controller on the PCI bus,
 * enables it, identifies its namespaces (the drives it exposes; usually one)
 * and registers each with the block layer (kernel/block.c) as nvme0, nvme1,
 * ... so the file system, the Disks app and the installer use it like any
 * other disk.
 *
 * Queues: the admin queue plus one I/O submission/completion queue pair per
 * controller, 64 entries each, polled for completion (interrupts stay off,
 * like the AHCI driver). One mutex per controller serialises commands.
 *
 * Transfers go through a 64 KB DMA buffer below 4 GiB described by a PRP
 * list, so callers may pass any kernel pointer. Requests are split to the
 * controller's maximum transfer size (MDTS). The block layer counts 512-byte
 * sectors; a namespace formatted with 4096-byte blocks is handled by
 * converting, with read-modify-write for a write that covers part of a block.
 *
 * At power-off the controller gets a normal shutdown notification, so the
 * drive saves its volatile cache and mapping tables before power is cut.
 *
 * Follows the NVM Express Base Specification 1.4.
 * =============================================================================
 */

#include "../kernel/kernel.h"
#include <string.h>
#include <stdio.h>

#define NVME_MAX_CTRL   4
#define NVME_MAX_NS     4
#define NVME_QDEPTH     64
#define NVME_DMA_BYTES  65536

/* controller registers (BAR0) */
#define REG_CAP    0x00
#define REG_VS     0x08
#define REG_INTMS  0x0C
#define REG_CC     0x14
#define REG_CSTS   0x1C
#define REG_AQA    0x24
#define REG_ASQ    0x28
#define REG_ACQ    0x30

#define CC_EN          (1u << 0)
#define CC_CSS_NVM     (0u << 4)
#define CC_MPS_4K      (0u << 7)
#define CC_SHN_NORMAL  (1u << 14)
#define CC_SHN_MASK    (3u << 14)
#define CC_IOSQES      (6u << 16)       /* 64-byte submission entries */
#define CC_IOCQES      (4u << 20)       /* 16-byte completion entries */
#define CSTS_RDY       (1u << 0)
#define CSTS_CFS       (1u << 1)
#define CSTS_SHST_MASK (3u << 2)
#define CSTS_SHST_DONE (2u << 2)

/* admin and NVM command opcodes */
#define ADM_CREATE_SQ  0x01
#define ADM_CREATE_CQ  0x05
#define ADM_IDENTIFY   0x06
#define NVM_FLUSH      0x00
#define NVM_WRITE      0x01
#define NVM_READ       0x02

typedef struct {
    uint32_t cdw0;                      /* opcode, flags, command id */
    uint32_t nsid;
    uint32_t rsv[2];
    uint64_t mptr;
    uint64_t prp1, prp2;
    uint32_t cdw10, cdw11, cdw12, cdw13, cdw14, cdw15;
} __attribute__((packed)) nvme_sqe_t;

typedef struct {
    uint32_t dw0, dw1;
    uint16_t sq_head, sq_id;
    uint16_t cid;
    uint16_t status;                    /* bit 0: phase tag; bits 1-15: status */
} __attribute__((packed)) nvme_cqe_t;

typedef struct {
    nvme_sqe_t *sq;
    nvme_cqe_t *cq;
    uint16_t    sq_tail, cq_head;
    uint8_t     phase;
    uint16_t    qid;
} nvme_queue_t;

struct nvme_ctrl;

typedef struct {
    struct nvme_ctrl *c;
    uint32_t nsid;
    uint32_t lba_shift;                 /* log2 of the block size (9 or 12) */
    uint64_t blocks;                    /* namespace size in its own blocks */
} nvme_ns_t;

typedef struct nvme_ctrl {
    volatile uint8_t *regs;
    uint32_t     db_stride;             /* bytes between doorbells */
    uint32_t     timeout_ms;
    uint32_t     max_bytes;             /* largest transfer, from MDTS */
    nvme_queue_t admin, io;
    uint8_t     *dma;                   /* 64 KB transfer buffer */
    uint64_t    *prp_list;              /* entries for dma pages 1..15 */
    uint16_t     next_cid;
    int          lock;
    char         model[41];
    nvme_ns_t    ns[NVME_MAX_NS];
    int          ns_count;
    int          ok;
} nvme_ctrl_t;

static nvme_ctrl_t g_ctrl[NVME_MAX_CTRL];
static int g_ctrl_count;

static inline uint32_t rd32(nvme_ctrl_t *c, uint32_t off) { return *(volatile uint32_t *)(c->regs + off); }
static inline void wr32(nvme_ctrl_t *c, uint32_t off, uint32_t v) { *(volatile uint32_t *)(c->regs + off) = v; }
static inline uint64_t rd64(nvme_ctrl_t *c, uint32_t off)
{
    return (uint64_t)rd32(c, off) | ((uint64_t)rd32(c, off + 4) << 32);
}
static inline void wr64(nvme_ctrl_t *c, uint32_t off, uint64_t v)
{
    wr32(c, off, (uint32_t)v);
    wr32(c, off + 4, (uint32_t)(v >> 32));
}

static int wait_csts(nvme_ctrl_t *c, uint32_t mask, uint32_t want, uint32_t ms)
{
    uint64_t deadline = g_kstate.uptime_ticks + ms / 10 + 2;
    for (uint32_t spin = 0; ; spin++) {
        uint32_t s = rd32(c, REG_CSTS);
        if (s == 0xFFFFFFFFu) return -1;                    /* the device went away */
        if ((s & mask) == want) return 0;
        if (g_kstate.uptime_ticks > deadline || spin > 800000000u) return -1;
        __asm__ volatile ("pause");
    }
}

/* Physically contiguous, zeroed, page aligned, below 4 GiB (the kernel
 * reaches it through the identity map). */
static void *dma_pages(uint64_t pages)
{
    uint64_t p = pmm_alloc_contiguous(pages);
    if (!p || p + pages * 4096 > 0x100000000ULL) return NULL;
    memset((void *)p, 0, pages * 4096);
    return (void *)p;
}

/* Submits one command on queue q and polls for its completion. Returns 0,
 * or -1 with the NVMe status (if the command completed with an error) or a
 * timeout. The caller holds the controller lock. */
static int submit(nvme_ctrl_t *c, nvme_queue_t *q, nvme_sqe_t *cmd, uint32_t *dw0_out)
{
    uint16_t cid = c->next_cid++;
    if (c->next_cid == 0xFFFF) c->next_cid = 0;
    cmd->cdw0 = (cmd->cdw0 & 0xFFFF) | ((uint32_t)cid << 16);
    q->sq[q->sq_tail] = *cmd;
    q->sq_tail = (uint16_t)((q->sq_tail + 1) % NVME_QDEPTH);
    __asm__ volatile ("mfence" ::: "memory");
    wr32(c, 0x1000 + (2u * q->qid) * c->db_stride, q->sq_tail);

    uint64_t deadline = g_kstate.uptime_ticks + c->timeout_ms / 10 + 2;
    for (uint32_t spin = 0; ; spin++) {
        volatile nvme_cqe_t *e = &q->cq[q->cq_head];
        if ((e->status & 1) == q->phase) {
            uint16_t status = (uint16_t)(e->status >> 1);
            uint16_t got = e->cid;
            uint32_t dw0 = e->dw0;
            q->cq_head = (uint16_t)((q->cq_head + 1) % NVME_QDEPTH);
            if (q->cq_head == 0) q->phase ^= 1;
            wr32(c, 0x1000 + (2u * q->qid + 1) * c->db_stride, q->cq_head);
            if (got != cid) continue;                       /* a stale completion: keep waiting */
            if (dw0_out) *dw0_out = dw0;
            if (status) {
                terminal_printf("[NVMe] command 0x%x failed: status 0x%x\n", cmd->cdw0 & 0xFF, status);
                return -1;
            }
            return 0;
        }
        if (g_kstate.uptime_ticks > deadline || spin > 800000000u) {
            terminal_printf("[NVMe] command 0x%x timed out\n", cmd->cdw0 & 0xFF);
            return -1;
        }
        __asm__ volatile ("pause");
    }
}

/* PRP entries for a transfer of `bytes` from the start of the DMA buffer. */
static void set_prps(nvme_ctrl_t *c, nvme_sqe_t *cmd, uint32_t bytes)
{
    cmd->prp1 = (uint64_t)(uintptr_t)c->dma;
    if (bytes <= 4096) cmd->prp2 = 0;
    else if (bytes <= 8192) cmd->prp2 = (uint64_t)(uintptr_t)c->dma + 4096;
    else cmd->prp2 = (uint64_t)(uintptr_t)c->prp_list;
}

static int identify(nvme_ctrl_t *c, uint32_t cns, uint32_t nsid)
{
    nvme_sqe_t cmd;
    memset(&cmd, 0, sizeof(cmd));
    cmd.cdw0 = ADM_IDENTIFY;
    cmd.nsid = nsid;
    set_prps(c, &cmd, 4096);
    cmd.cdw10 = cns;
    memset(c->dma, 0, 4096);
    return submit(c, &c->admin, &cmd, NULL);
}

/* One transfer of whole blocks through the DMA buffer. */
static int rw_blocks(nvme_ns_t *ns, int write, uint64_t lba, uint32_t nblocks)
{
    nvme_ctrl_t *c = ns->c;
    nvme_sqe_t cmd;
    memset(&cmd, 0, sizeof(cmd));
    cmd.cdw0 = write ? NVM_WRITE : NVM_READ;
    cmd.nsid = ns->nsid;
    set_prps(c, &cmd, nblocks << ns->lba_shift);
    cmd.cdw10 = (uint32_t)lba;
    cmd.cdw11 = (uint32_t)(lba >> 32);
    cmd.cdw12 = (nblocks - 1) & 0xFFFF;
    return submit(c, &c->io, &cmd, NULL);
}

static void lock(nvme_ctrl_t *c)   { if (c->lock >= 0) kmutex_lock(c->lock); }
static void unlock(nvme_ctrl_t *c) { if (c->lock >= 0) kmutex_unlock(c->lock); }

/* ---- block layer interface: 512-byte sectors ------------------------------ */
static int nvme_block_read(void *ctx, uint64_t sector, uint32_t count, void *buf)
{
    nvme_ns_t *ns = (nvme_ns_t *)ctx;
    nvme_ctrl_t *c = ns->c;
    uint32_t spb = 1u << (ns->lba_shift - 9);               /* sectors per block */
    uint32_t max_blocks = c->max_bytes >> ns->lba_shift;
    uint8_t *out = (uint8_t *)buf;
    int rc = 0;
    lock(c);
    while (count && rc == 0) {
        uint64_t lba = sector / spb;
        uint32_t skip = (uint32_t)(sector % spb);           /* sectors to skip in the first block */
        uint32_t want_blocks = (skip + count + spb - 1) / spb;
        uint32_t nb = want_blocks < max_blocks ? want_blocks : max_blocks;
        if (lba + nb > ns->blocks) { rc = -1; break; }
        if (rw_blocks(ns, 0, lba, nb) != 0) { rc = -1; break; }
        uint32_t avail = nb * spb - skip;
        uint32_t take = count < avail ? count : avail;
        memcpy(out, c->dma + (size_t)skip * 512, (size_t)take * 512);
        out += (size_t)take * 512;
        sector += take;
        count -= take;
    }
    unlock(c);
    return rc;
}

static int nvme_block_write(void *ctx, uint64_t sector, uint32_t count, const void *buf)
{
    nvme_ns_t *ns = (nvme_ns_t *)ctx;
    nvme_ctrl_t *c = ns->c;
    uint32_t spb = 1u << (ns->lba_shift - 9);
    uint32_t max_blocks = c->max_bytes >> ns->lba_shift;
    const uint8_t *in = (const uint8_t *)buf;
    int rc = 0;
    lock(c);
    while (count && rc == 0) {
        uint64_t lba = sector / spb;
        uint32_t skip = (uint32_t)(sector % spb);
        uint32_t want_blocks = (skip + count + spb - 1) / spb;
        uint32_t nb = want_blocks < max_blocks ? want_blocks : max_blocks;
        if (lba + nb > ns->blocks) { rc = -1; break; }
        uint32_t avail = nb * spb - skip;
        uint32_t take = count < avail ? count : avail;
        /* part of a block stays as it is: read it first (only with 4 KB blocks) */
        if (spb > 1 && (skip || (skip + take) % spb)) {
            if (rw_blocks(ns, 0, lba, nb) != 0) { rc = -1; break; }
        }
        memcpy(c->dma + (size_t)skip * 512, in, (size_t)take * 512);
        if (rw_blocks(ns, 1, lba, nb) != 0) { rc = -1; break; }
        in += (size_t)take * 512;
        sector += take;
        count -= take;
    }
    unlock(c);
    return rc;
}

static int nvme_block_flush(void *ctx)
{
    nvme_ns_t *ns = (nvme_ns_t *)ctx;
    nvme_sqe_t cmd;
    memset(&cmd, 0, sizeof(cmd));
    cmd.cdw0 = NVM_FLUSH;
    cmd.nsid = ns->nsid;
    lock(ns->c);
    int rc = submit(ns->c, &ns->c->io, &cmd, NULL);
    unlock(ns->c);
    return rc;
}

/* ---- bring-up -------------------------------------------------------------- */
static int queue_alloc(nvme_queue_t *q, uint16_t qid)
{
    q->sq = (nvme_sqe_t *)dma_pages(1);                     /* 64 x 64 B = 4 KB */
    q->cq = (nvme_cqe_t *)dma_pages(1);                     /* 64 x 16 B = 1 KB */
    if (!q->sq || !q->cq) return -1;
    q->sq_tail = q->cq_head = 0;
    q->phase = 1;
    q->qid = qid;
    return 0;
}

static void copy_trimmed(char *dst, const uint8_t *src, int n)
{
    memcpy(dst, src, (size_t)n);
    dst[n] = 0;
    for (int i = n - 1; i >= 0 && (dst[i] == ' ' || dst[i] == 0); i--) dst[i] = 0;
}

static void ctrl_setup(pci_device_t *pd)
{
    if (g_ctrl_count >= NVME_MAX_CTRL) return;
    nvme_ctrl_t *c = &g_ctrl[g_ctrl_count];
    memset(c, 0, sizeof(*c));
    c->lock = -1;

    uint64_t bar = (uint64_t)(pd->bar[0] & ~0xFULL);
    if ((pd->bar[0] & 0x6) == 0x4) bar |= (uint64_t)pd->bar[1] << 32;     /* 64-bit BAR */
    if (!bar) { terminal_puts("[NVMe] Controller has no memory BAR\n"); return; }
    c->regs = (volatile uint8_t *)vmm_map_range(bar, 0x4000, VMM_PROT_RW | VMM_PROT_NOCACHE);
    if (!c->regs) return;

    uint64_t cap = rd64(c, REG_CAP);
    if (cap == ~0ULL) { terminal_puts("[NVMe] Controller does not answer\n"); return; }
    c->db_stride = 4u << ((cap >> 32) & 0xF);
    c->timeout_ms = (uint32_t)((cap >> 24) & 0xFF) * 500;
    if (c->timeout_ms < 2000) c->timeout_ms = 2000;
    uint32_t mpsmin = (uint32_t)((cap >> 48) & 0xF);
    if (mpsmin > 0) { terminal_puts("[NVMe] Controller needs pages larger than 4 KB; not supported\n"); return; }
    if (!((cap >> 37) & 1)) { terminal_puts("[NVMe] Controller lacks the NVM command set\n"); return; }

    /* reset: disable, then set up the admin queue and enable */
    if (rd32(c, REG_CC) & CC_EN) {
        wr32(c, REG_CC, rd32(c, REG_CC) & ~CC_EN);
    }
    if (wait_csts(c, CSTS_RDY, 0, c->timeout_ms) != 0) { terminal_puts("[NVMe] Controller did not stop\n"); return; }

    if (queue_alloc(&c->admin, 0) != 0 || queue_alloc(&c->io, 1) != 0) { terminal_puts("[NVMe] No DMA memory for queues\n"); return; }
    c->dma = (uint8_t *)dma_pages(NVME_DMA_BYTES / 4096);
    c->prp_list = (uint64_t *)dma_pages(1);
    if (!c->dma || !c->prp_list) { terminal_puts("[NVMe] No DMA memory for transfers\n"); return; }
    for (int i = 1; i < NVME_DMA_BYTES / 4096; i++)
        c->prp_list[i - 1] = (uint64_t)(uintptr_t)c->dma + (uint64_t)i * 4096;

    wr32(c, REG_AQA, ((NVME_QDEPTH - 1) << 16) | (NVME_QDEPTH - 1));
    wr64(c, REG_ASQ, (uint64_t)(uintptr_t)c->admin.sq);
    wr64(c, REG_ACQ, (uint64_t)(uintptr_t)c->admin.cq);
    wr32(c, REG_INTMS, 0xFFFFFFFFu);                        /* polled: no interrupts */
    wr32(c, REG_CC, CC_EN | CC_CSS_NVM | CC_MPS_4K | CC_IOSQES | CC_IOCQES);
    if (wait_csts(c, CSTS_RDY, CSTS_RDY, c->timeout_ms) != 0 || (rd32(c, REG_CSTS) & CSTS_CFS)) {
        terminal_puts("[NVMe] Controller did not become ready\n");
        return;
    }

    /* who are you */
    if (identify(c, 1, 0) != 0) { terminal_puts("[NVMe] Identify controller failed\n"); return; }
    copy_trimmed(c->model, c->dma + 24, 40);
    uint32_t mdts = c->dma[77];
    uint32_t nn = *(uint32_t *)(c->dma + 516);
    c->max_bytes = NVME_DMA_BYTES;
    if (mdts && mdts < 5 && (4096u << mdts) < c->max_bytes) c->max_bytes = 4096u << mdts;

    /* one I/O queue pair: completion queue first */
    nvme_sqe_t cmd;
    memset(&cmd, 0, sizeof(cmd));
    cmd.cdw0 = ADM_CREATE_CQ;
    cmd.prp1 = (uint64_t)(uintptr_t)c->io.cq;
    cmd.cdw10 = ((NVME_QDEPTH - 1) << 16) | 1;
    cmd.cdw11 = 1;                                          /* physically contiguous, no interrupts */
    if (submit(c, &c->admin, &cmd, NULL) != 0) { terminal_puts("[NVMe] Could not create the I/O completion queue\n"); return; }
    memset(&cmd, 0, sizeof(cmd));
    cmd.cdw0 = ADM_CREATE_SQ;
    cmd.prp1 = (uint64_t)(uintptr_t)c->io.sq;
    cmd.cdw10 = ((NVME_QDEPTH - 1) << 16) | 1;
    cmd.cdw11 = (1u << 16) | 1;                             /* completion queue 1, contiguous */
    if (submit(c, &c->admin, &cmd, NULL) != 0) { terminal_puts("[NVMe] Could not create the I/O submission queue\n"); return; }

    c->ok = 1;
    int idx = g_ctrl_count++;
    if (nn > 1024) nn = 1024;
    for (uint32_t n = 1; n <= nn && c->ns_count < NVME_MAX_NS; n++) {
        if (identify(c, 0, n) != 0) continue;
        uint64_t nsze = *(uint64_t *)c->dma;
        if (!nsze) continue;                                /* not active */
        uint32_t flbas = c->dma[26] & 0xF;
        uint32_t lbaf = *(uint32_t *)(c->dma + 128 + 4 * flbas);
        uint32_t lbads = (lbaf >> 16) & 0xFF;
        uint32_t ms = lbaf & 0xFFFF;
        if (lbads < 9 || lbads > 12 || ms) {
            terminal_printf("[NVMe] Namespace %u: block size 2^%u with %u metadata bytes is not supported\n", n, lbads, ms);
            continue;
        }
        nvme_ns_t *ns = &c->ns[c->ns_count];
        ns->c = c;
        ns->nsid = n;
        ns->lba_shift = lbads;
        ns->blocks = nsze;
        uint64_t sectors = nsze << (lbads - 9);

        char name[16];
        snprintf(name, sizeof(name), c->ns_count ? "nvme%dn%d" : "nvme%d", idx, c->ns_count + 1);
        terminal_printf("[NVMe] %s: %s, %llu MB, %u-byte blocks\n", name, c->model[0] ? c->model : "NVMe SSD",
                        (unsigned long long)(sectors / 2048), 1u << lbads);
        int bdev = block_register(name, c->model[0] ? c->model : "NVMe SSD", sectors,
                                  nvme_block_read, nvme_block_write, nvme_block_flush, ns);
        if (bdev >= 0) {
            block_set_native_sector(bdev, 1u << lbads);
            c->ns_count++;
        }
    }
    if (!c->ns_count) terminal_printf("[NVMe] %s: no usable namespace\n", c->model[0] ? c->model : "controller");
}

void nvme_init(void)
{
    for (int i = 0; ; i++) {
        pci_device_t *d = pci_get(i);
        if (!d) break;
        if (d->class_code == 0x01 && d->subclass == 0x08 && d->prog_if == 0x02) {
            terminal_printf("[NVMe] Controller %04x:%04x at %02x:%02x.%x\n", d->vendor_id, d->device_id, d->bus, d->dev, d->fn);
            ctrl_setup(d);
        }
    }
    for (int i = 0; i < g_ctrl_count; i++)
        if (g_ctrl[i].ok && g_ctrl[i].lock < 0) g_ctrl[i].lock = kmutex_create("nvme");
}

int nvme_drive_count(void)
{
    int n = 0;
    for (int i = 0; i < g_ctrl_count; i++) n += g_ctrl[i].ns_count;
    return n;
}

/* Power-off: flush, then tell each controller to shut down normally so the
 * SSD saves its cache and mapping tables (an abrupt power cut makes it run a
 * slower recovery at the next start, and can lose recent writes). */
void nvme_shutdown(void)
{
    for (int i = 0; i < g_ctrl_count; i++) {
        nvme_ctrl_t *c = &g_ctrl[i];
        if (!c->ok) continue;
        for (int n = 0; n < c->ns_count; n++) nvme_block_flush(&c->ns[n]);
        wr32(c, REG_CC, (rd32(c, REG_CC) & ~CC_SHN_MASK) | CC_SHN_NORMAL);
        wait_csts(c, CSTS_SHST_MASK, CSTS_SHST_DONE, 3000);
    }
}
