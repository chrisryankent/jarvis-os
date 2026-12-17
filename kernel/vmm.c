/*
 * =============================================================================
 * JARVIS AI OS — Virtual Memory Manager (kernel/vmm.c)
 * Language: C17
 *
 * Memory management on top of the physical frame allocator:
 *
 *   address spaces   every process can have its own top-level page table.
 *                    The kernel's mappings are shared into each one; the
 *                    private part starts at VM_USER_BASE.
 *   paging           4 KB pages, 4-level x86-64 page tables.
 *   protection       per-page read-only / writable / user / no-execute.
 *                    CR0.WP is set so even kernel-mode code faults on a
 *                    write to a read-only page.
 *   isolation        two processes can use the same virtual address and see
 *                    different memory.
 *   demand paging    a region costs nothing until touched; the first access
 *                    to each page faults and gets a zeroed frame.
 *   swapping         pages can be evicted to a compressed in-memory swap
 *                    store and are brought back transparently on the next
 *                    access (second-chance / clock eviction).
 *   status           counters for RAM, swap and faults (see vm_get_stats).
 *
 * About segmentation: in 64-bit long mode the CPU ignores segment bases and
 * limits, so memory protection here is done entirely with paging. The GDT
 * segments that separate kernel and user privilege arrive with user mode.
 *
 * Layout of every address space:
 *   PML4[0]      identity map of the first 4 GiB (kernel only), except
 *                the low user window [4 MB, 64 MB) of a space that asks for
 *                it: there the space gets private copies of the PML4[0]
 *                PDPT and first PD, and the window is ordinary user memory.
 *                Linux programs linked at a fixed address (non-PIE, e.g.
 *                python3 at 0x400000) live there. Safe because the kernel
 *                only reaches physical [4 MB, 64 MB) - its own image -
 *                through its higher-half addresses, never the identity map.
 *   PML4[1..255] private to the address space (VM_USER_BASE upwards)
 *   PML4[511]    kernel image (kernel only)
 *
 * Page tables are reached through the identity map, so frames used for them
 * must lie below 4 GiB.
 * =============================================================================
 */

#include "kernel.h"
#include <string.h>
#include <stdio.h>

#define PAGE_SIZE     4096UL
#define PTE_P         0x001ULL
#define PTE_W         0x002ULL
#define PTE_U         0x004ULL
#define PTE_A         0x020ULL
#define PTE_SWAPPED   0x200ULL          /* not present: bits 12+ hold a swap slot */
#define PTE_SHARED    0x400ULL          /* present: shared memory (pmm_ref_frame); fork shares it, swap leaves it */
#define PTE_COW       0x800ULL          /* with PTE_SHARED: a file's cached page, kept read-only; a write makes a private copy */
#define PTE_NX        (1ULL << 63)
#define PTE_ADDR      0x000FFFFFFFFFF000ULL

#define VM_MAX_SPACES   128             /* every Linux process has one */
#define VM_MAX_REGIONS  65536           /* as Linux's vm.max_map_count: Firefox's allocator cuts its heap into thousands */
#define VM_USER_END     0x0000800000000000ULL
#define SWAP_SLOTS      2048

typedef struct {
    int      used;
    uint64_t start;
    uint32_t pages;
    uint32_t flags;
    char     name[16];
} vm_region_t;

typedef struct {
    int         used;
    uint64_t    pml4;               /* physical address of the top-level table */
    uint32_t    owner_pid;
    vm_region_t *regions;           /* nreg regions, sorted by start, never overlapping; room for capreg */
    int         nreg, capreg;
    uint32_t    resident;           /* pages currently in RAM   */
    uint32_t    swapped;            /* pages currently in swap  */
    uint32_t    faults;
    int         mlock_future;       /* MCL_FUTURE: keep new mappings resident */
    uint64_t    low_pdpt, low_pd;   /* private low tables (low user window), or 0 */
} vm_space_t;

typedef struct {
    int      used;
    uint8_t *data;                  /* NULL for an all-zero page */
    uint16_t len;                   /* stored bytes (4096 = uncompressed) */
} swap_slot_t;

static vm_space_t  g_spaces[VM_MAX_SPACES];     /* index 0 unused: id 0 = kernel */

/* Memory for region tables (they grow with the program). */
static void *region_mem(size_t bytes) { return bytes >= LARGE_ALLOC_THRESHOLD ? kmalloc_large(bytes) : kmalloc(bytes); }
static void region_mem_free(void *p, size_t bytes) { if (!p) return; if (bytes >= LARGE_ALLOC_THRESHOLD) kfree_large(p, bytes); else kfree(p); }
static swap_slot_t g_swap[SWAP_SLOTS];
static uint64_t    g_kernel_pml4 = 0;
static int         g_nx_enabled = 0;
static vm_stats_t  g_stats;

static inline uint64_t vm_irq_save(void)
{
    uint64_t flags;
    __asm__ volatile ("pushfq; pop %0; cli" : "=r"(flags) : : "memory");
    return flags;
}

static inline void vm_irq_restore(uint64_t flags)
{
    if (flags & 0x200)
        __asm__ volatile ("sti");
}

static inline uint64_t read_cr3(void)
{
    uint64_t v;
    __asm__ volatile ("mov %%cr3, %0" : "=r"(v));
    return v;
}

static inline void invlpg(uint64_t virt)
{
    __asm__ volatile ("invlpg (%0)" : : "r"(virt) : "memory");
}

/* ---- Init ---------------------------------------------------------------- */
void vmm_init(uint64_t model_pool_phys)
{
    (void)model_pool_phys;

    g_kernel_pml4 = read_cr3() & PTE_ADDR;

    /* Honour read-only pages in kernel mode too. */
    uint64_t cr0;
    __asm__ volatile ("mov %%cr0, %0" : "=r"(cr0));
    cr0 |= (1ULL << 16);
    __asm__ volatile ("mov %0, %%cr0" : : "r"(cr0));

    /* No-execute support, if the CPU has it. */
    uint32_t eax = 0x80000001, ebx, ecx, edx;
    __asm__ volatile ("cpuid" : "+a"(eax), "=b"(ebx), "=c"(ecx), "=d"(edx));
    if (edx & (1u << 20)) {
        uint32_t lo, hi;
        __asm__ volatile ("rdmsr" : "=a"(lo), "=d"(hi) : "c"(0xC0000080u));
        lo |= (1u << 11);
        __asm__ volatile ("wrmsr" : : "a"(lo), "d"(hi), "c"(0xC0000080u));
        g_nx_enabled = 1;
    }

    memset(g_spaces, 0, sizeof(g_spaces));
    memset(g_swap, 0, sizeof(g_swap));
    memset(&g_stats, 0, sizeof(g_stats));

    terminal_printf("[VMM] Paging online: kernel PML4 at 0x%llx, write-protect on, NX %s\n",
        g_kernel_pml4, g_nx_enabled ? "on" : "unavailable");
}

/* Device memory (PCI registers, framebuffers) for the kernel. Below 4 GiB the
 * boot identity map already covers it. Above 4 GiB, where UEFI firmware puts
 * 64-bit BARs (NVMe or xHCI registers on some boards, a GPU framebuffer with
 * Resizable BAR), it is mapped with 2 MB pages into a window of the kernel's
 * PML4[511], which every address space shares. VMM_PROT_NOCACHE maps it
 * uncached: device registers must never sit in the CPU cache. */
#define MMIO_WINDOW_BASE 0xFFFFFFC000000000ULL      /* PDPT entry 256 of PML4[511] */
#define MMIO_WINDOW_END  0xFFFFFFFE00000000ULL      /* below the kernel image (entries 510, 511) */
#define PTE_PWT          0x008ULL
#define PTE_PCD          0x010ULL
#define PTE_PS           0x080ULL
static uint64_t frame_alloc_zeroed(void);
static uint64_t g_mmio_next = MMIO_WINDOW_BASE;
static struct { uint64_t phys, len, virt; } g_mmio[16];
static int g_mmio_count;

void *vmm_map_range(uint64_t phys, uint64_t size, uint32_t flags)
{
    if (!size) size = 1;
    if (phys + size <= 0x100000000ULL)
        return (void *)phys;

    for (int i = 0; i < g_mmio_count; i++)                  /* already mapped (a driver restarting) */
        if (phys >= g_mmio[i].phys && phys + size <= g_mmio[i].phys + g_mmio[i].len)
            return (void *)(g_mmio[i].virt + (phys - g_mmio[i].phys));

    uint64_t start = phys & ~0x1FFFFFULL;
    uint64_t end = (phys + size + 0x1FFFFF) & ~0x1FFFFFULL;
    uint64_t va = g_mmio_next;
    if (end - start > MMIO_WINDOW_END - va || g_mmio_count >= (int)(sizeof(g_mmio) / sizeof(g_mmio[0]))) {
        terminal_printf("[VMM] Cannot map device memory at 0x%llx (%llu KB): window full\n",
                        (unsigned long long)phys, (unsigned long long)(size >> 10));
        return NULL;
    }
    uint64_t *pml4 = (uint64_t *)(g_kernel_pml4 ? g_kernel_pml4 : (read_cr3() & PTE_ADDR));
    uint64_t *pdpt = (uint64_t *)(pml4[511] & PTE_ADDR);
    uint64_t cache = (flags & VMM_PROT_NOCACHE) ? (PTE_PCD | PTE_PWT) : 0;
    for (uint64_t off = 0; off < end - start; off += 0x200000) {
        uint64_t v = va + off;
        uint64_t pi = (v >> 30) & 511, di = (v >> 21) & 511;
        if (!(pdpt[pi] & PTE_P)) {
            uint64_t f = frame_alloc_zeroed();
            if (!f) return NULL;
            g_stats.table_frames++;
            pdpt[pi] = f | PTE_P | PTE_W;
        }
        uint64_t *pd = (uint64_t *)(pdpt[pi] & PTE_ADDR);
        pd[di] = (start + off) | PTE_P | PTE_W | PTE_PS | cache | (g_nx_enabled ? PTE_NX : 0);
        invlpg(v);
    }
    g_mmio[g_mmio_count].phys = start;
    g_mmio[g_mmio_count].len = end - start;
    g_mmio[g_mmio_count].virt = va;
    g_mmio_count++;
    g_mmio_next = va + (end - start);
    terminal_printf("[VMM] Device memory 0x%llx (%llu KB) mapped above 4 GiB at 0x%llx\n",
                    (unsigned long long)phys, (unsigned long long)(size >> 10), (unsigned long long)(va + (phys - start)));
    return (void *)(va + (phys - start));
}

uint64_t vmm_kernel_cr3(void)
{
    return g_kernel_pml4;
}

/* ---- Frames -------------------------------------------------------------- */
static int vm_reclaim_locked(int id, int max_pages, int force);

/* A zeroed frame usable for page tables or data. Evicts pages to swap if
 * RAM has run out. Returns 0 on failure. */
static uint64_t frame_alloc_zeroed(void)
{
    uint64_t f = pmm_alloc_frame_below(0x100000000ULL);
    if (!f) {
        if (vm_reclaim_locked(0, 32, 0) == 0)
            vm_reclaim_locked(0, 32, 1);
        f = pmm_alloc_frame_below(0x100000000ULL);
    }
    if (!f) return 0;
    memset((void *)f, 0, PAGE_SIZE);
    return f;
}

/* ---- Page table walk ----------------------------------------------------- */
static int vm_user_addr(uint64_t virt)
{
    return (virt >= VM_USER_BASE && virt < VM_USER_END) ||
           (virt >= VM_LOW_USER_START && virt < VM_LOW_USER_END);
}

static int vm_low_addr(uint64_t virt)
{
    return virt >= VM_LOW_USER_START && virt < VM_LOW_USER_END;
}

static uint64_t *pte_walk(uint64_t pml4, uint64_t virt, int create)
{
    uint64_t *table = (uint64_t *)pml4;

    for (int shift = 39; shift > 12; shift -= 9) {
        uint64_t idx = (virt >> shift) & 511;
        if ((table[idx] & PTE_P) && (table[idx] & 0x80) && shift > 12) return NULL;   /* a 2 MB/1 GB page */
        if (!(table[idx] & PTE_P)) {
            if (!create) return NULL;
            uint64_t f = frame_alloc_zeroed();
            if (!f) return NULL;
            table[idx] = f | PTE_P | PTE_W | PTE_U;
            g_stats.table_frames++;
        }
        table = (uint64_t *)(table[idx] & PTE_ADDR);
    }
    return &table[(virt >> 12) & 511];
}

/* Map arbitrary physical frames into the shared, supervisor-only kernel
 * half. Used by kmalloc_large for buffers whose physical pages are not
 * contiguous. PML4[511] is copied into every process address space. */
int vmm_kernel_map_page(uint64_t virt, uint64_t phys)
{
    if (!g_kernel_pml4 || (virt & 4095) || (phys & 4095) ||
        ((virt >> 39) & 511) != 511 || !phys)
        return -1;

    uint64_t irq = vm_irq_save();
    uint64_t *pte = pte_walk(g_kernel_pml4, virt, 1);
    if (!pte || (*pte & PTE_P)) {
        vm_irq_restore(irq);
        return -1;
    }
    *pte = (phys & PTE_ADDR) | PTE_P | PTE_W | (g_nx_enabled ? PTE_NX : 0);
    invlpg(virt);
    vm_irq_restore(irq);
    return 0;
}

uint64_t vmm_kernel_unmap_page(uint64_t virt)
{
    if (!g_kernel_pml4 || (virt & 4095) || ((virt >> 39) & 511) != 511)
        return 0;

    uint64_t irq = vm_irq_save();
    uint64_t *pte = pte_walk(g_kernel_pml4, virt, 0);
    uint64_t phys = 0;
    if (pte && (*pte & PTE_P)) {
        phys = *pte & PTE_ADDR;
        *pte = 0;
        invlpg(virt);
    }
    vm_irq_restore(irq);
    return phys;
}

static uint64_t pte_flags(uint32_t flags)
{
    uint64_t f = PTE_P;
    if (flags & VM_WRITE) f |= PTE_W;
    if (flags & VM_USER)  f |= PTE_U;
    if (!(flags & VM_EXEC) && g_nx_enabled) f |= PTE_NX;
    return f;
}

static vm_space_t *space_get(int id)
{
    if (id <= 0 || id >= VM_MAX_SPACES || !g_spaces[id].used) return NULL;
    return &g_spaces[id];
}

static void flush_if_current(vm_space_t *s, uint64_t virt)
{
    if ((read_cr3() & PTE_ADDR) == s->pml4)
        invlpg(virt);
}

/* ---- Address spaces ------------------------------------------------------ */
int vm_space_create(uint32_t owner_pid)
{
    uint64_t irq = vm_irq_save();
    int id = -1;

    for (int i = 1; i < VM_MAX_SPACES; i++) {
        if (!g_spaces[i].used) { id = i; break; }
    }
    uint64_t pml4 = id > 0 ? frame_alloc_zeroed() : 0;
    if (!pml4) {
        vm_irq_restore(irq);
        /* said once per cause, not at every failed fork */
        static int told_full, told_mem;
        if (id <= 0 && !told_full++) terminal_printf("[VMM] all %d address spaces are in use: no new program can start\n", VM_MAX_SPACES - 1);
        if (id > 0 && !told_mem++) terminal_printf("[VMM] no memory for a new address space\n");
        return -1;
    }

    /* Share the kernel's mappings; everything else starts empty. */
    uint64_t *kernel = (uint64_t *)g_kernel_pml4;
    uint64_t *top = (uint64_t *)pml4;
    top[0] = kernel[0];
    top[511] = kernel[511];

    vm_space_t *s = &g_spaces[id];
    memset(s, 0, sizeof(*s));
    s->used = 1;
    s->pml4 = pml4;
    s->owner_pid = owner_pid;
    g_stats.spaces++;

    vm_irq_restore(irq);
    return id;
}

static void swap_free(uint32_t slot);
static void swap_load(uint32_t slot, uint8_t *page);

/* Free one page-table level and everything below it. */
static void free_table(uint64_t table_phys, int level, vm_space_t *s)
{
    uint64_t *table = (uint64_t *)table_phys;

    for (int i = 0; i < 512; i++) {
        uint64_t e = table[i];
        if (level == 1) {
            if (e & PTE_P)             pmm_free_frame(e & PTE_ADDR);
            else if (e & PTE_SWAPPED)  swap_free((uint32_t)((e & PTE_ADDR) >> 12));
        } else if (e & PTE_P) {
            free_table(e & PTE_ADDR, level - 1, s);
        }
    }
    pmm_free_frame(table_phys);
    if (g_stats.table_frames) g_stats.table_frames--;
}

void vm_space_destroy(int id)
{
    uint64_t irq = vm_irq_save();
    vm_space_t *s = space_get(id);

    if (s) {
        /* Never free the tables the CPU is using right now. */
        if ((read_cr3() & PTE_ADDR) == s->pml4)
            __asm__ volatile ("mov %0, %%cr3" : : "r"(g_kernel_pml4) : "memory");

        uint64_t *top = (uint64_t *)s->pml4;
        for (int i = 1; i < 256; i++)
            if (top[i] & PTE_P)
                free_table(top[i] & PTE_ADDR, 3, s);
        if (s->low_pd) {                                      /* the low window's page tables */
            uint64_t *pd = (uint64_t *)s->low_pd;
            for (uint64_t v = VM_LOW_USER_START; v < VM_LOW_USER_END; v += 0x200000)
                if (pd[(v >> 21) & 511] & PTE_P) free_table(pd[(v >> 21) & 511] & PTE_ADDR, 1, s);
            pmm_free_frame(s->low_pd);
            pmm_free_frame(s->low_pdpt);
            if (g_stats.table_frames >= 2) g_stats.table_frames -= 2;
        }
        pmm_free_frame(s->pml4);

        if (g_stats.swapped_pages >= s->swapped) g_stats.swapped_pages -= s->swapped;
        region_mem_free(s->regions, (size_t)s->capreg * sizeof(vm_region_t));
        s->regions = NULL;
        s->nreg = s->capreg = 0;
        s->used = 0;
        if (g_stats.spaces) g_stats.spaces--;
    }
    vm_irq_restore(irq);
}

uint64_t vm_space_cr3(int id)
{
    vm_space_t *s = space_get(id);
    return s ? s->pml4 : 0;
}

/* ---- Regions and mappings ------------------------------------------------ */
/* Reserve a range of virtual addresses. No memory is used until a page is
 * touched (demand paging). */
/* Gives space s its own copies of the identity map's PDPT and first PD,
 * with the low user window emptied, so user pages can be mapped there
 * without touching the kernel's shared tables. */
static int low_prepare(vm_space_t *s)
{
    if (s->low_pd) return 0;
    uint64_t *top = (uint64_t *)s->pml4;
    uint64_t kpdpt = top[0] & PTE_ADDR;
    if (!kpdpt) return -1;
    uint64_t kpd0 = ((uint64_t *)kpdpt)[0];
    if (!(kpd0 & PTE_P) || (kpd0 & 0x80)) return -1;      /* first GB must be a PD of 2 MB pages */
    uint64_t pdpt = frame_alloc_zeroed(), pd = pdpt ? frame_alloc_zeroed() : 0;
    if (!pdpt || !pd) { if (pdpt) pmm_free_frame(pdpt); return -1; }
    memcpy((void *)pdpt, (void *)kpdpt, PAGE_SIZE);
    memcpy((void *)pd, (void *)(kpd0 & PTE_ADDR), PAGE_SIZE);
    for (uint64_t v = VM_LOW_USER_START; v < VM_LOW_USER_END; v += 0x200000)
        ((uint64_t *)pd)[(v >> 21) & 511] = 0;
    ((uint64_t *)pdpt)[0] = pd | PTE_P | PTE_W | PTE_U;
    s->low_pdpt = pdpt;
    s->low_pd = pd;
    g_stats.table_frames += 2;
    top[0] = pdpt | PTE_P | PTE_W | PTE_U;            /* identity leaves stay kernel-only (no U) */
    if ((read_cr3() & PTE_ADDR) == s->pml4)
        __asm__ volatile ("mov %0, %%cr3" : : "r"(s->pml4) : "memory");
    return 0;
}

/* ---- The region table --------------------------------------------------
 * A space's regions are kept sorted by address and never overlap, so finding
 * the one around an address is a binary search: a page fault, or a system
 * call checking a pointer, costs the same with ten regions or ten thousand.
 * The table grows as needed, up to VM_MAX_REGIONS. */
static inline uint64_t region_end(const vm_region_t *r) { return r->start + (uint64_t)r->pages * PAGE_SIZE; }

/* Index of the first region ending above virt (nreg if none). */
static int region_index(vm_space_t *s, uint64_t virt)
{
    int lo = 0, hi = s->nreg;
    while (lo < hi) {
        int mid = (lo + hi) / 2;
        if (region_end(&s->regions[mid]) <= virt) lo = mid + 1; else hi = mid;
    }
    return lo;
}

static vm_region_t *region_find(vm_space_t *s, uint64_t virt)
{
    int i = region_index(s, virt);
    return i < s->nreg && s->regions[i].start <= virt ? &s->regions[i] : NULL;
}


/* Room for `more` regions. 0, or -1 when the table is at its limit or memory ran out. */
static int region_room(vm_space_t *s, int more)
{
    if (s->nreg + more <= s->capreg) return 0;
    if (s->nreg + more > VM_MAX_REGIONS) return -1;
    int cap = s->capreg ? s->capreg : 64;
    while (cap < s->nreg + more) cap *= 2;
    if (cap > VM_MAX_REGIONS) cap = VM_MAX_REGIONS;
    vm_region_t *n = (vm_region_t *)region_mem((size_t)cap * sizeof(vm_region_t));
    if (!n) return -1;
    if (s->nreg) memcpy(n, s->regions, (size_t)s->nreg * sizeof(vm_region_t));
    region_mem_free(s->regions, (size_t)s->capreg * sizeof(vm_region_t));
    s->regions = n;
    s->capreg = cap;
    return 0;
}

static void region_remove(vm_space_t *s, int at, int count)
{
    if (count <= 0) return;
    memmove(&s->regions[at], &s->regions[at + count], (size_t)(s->nreg - at - count) * sizeof(vm_region_t));
    s->nreg -= count;
}

/* Two neighbours that can be one region: touching, same protection, same name. */
static int region_alike(const vm_region_t *a, const vm_region_t *b)
{
    return region_end(a) == b->start && a->flags == b->flags && !strncmp(a->name, b->name, sizeof(a->name)) &&
           (uint64_t)a->pages + b->pages <= 0xFFFFFFFFull && vm_low_addr(a->start) == vm_low_addr(b->start);
}

/* Joins region i with its neighbours when they are alike. Programs map
 * memory a piece at a time (the Java VM commits its heap 64 KB at a time,
 * glibc grows each thread's heap with mprotect); joined, the pieces take one
 * entry. Returns the index the region ends up at. */
static int region_join(vm_space_t *s, int i)
{
    if (i < 0 || i >= s->nreg) return i;
    if (i > 0 && region_alike(&s->regions[i - 1], &s->regions[i])) {
        s->regions[i - 1].pages += s->regions[i].pages;
        region_remove(s, i, 1);
        i--;
    }
    if (i + 1 < s->nreg && region_alike(&s->regions[i], &s->regions[i + 1])) {
        s->regions[i].pages += s->regions[i + 1].pages;
        region_remove(s, i + 1, 1);
    }
    return i;
}

/* Splits the region containing virt so that a region starts exactly there. 0, or -1 if there was no room. */
static int region_split_at(vm_space_t *s, uint64_t virt)
{
    int i = region_index(s, virt);
    if (i >= s->nreg || s->regions[i].start >= virt) return 0;     /* nothing around it, or one starts there */
    if (region_room(s, 1) != 0) return -1;
    vm_region_t *r = &s->regions[i];
    memmove(&s->regions[i + 2], &s->regions[i + 1], (size_t)(s->nreg - i - 1) * sizeof(vm_region_t));
    s->nreg++;
    uint32_t first = (uint32_t)((virt - r->start) / PAGE_SIZE);
    s->regions[i + 1] = *r;
    s->regions[i + 1].start = virt;
    s->regions[i + 1].pages = r->pages - first;
    r->pages = first;
    return 0;
}

/* Takes [virt, end) out of the table (the pages are the caller's business). 0, or -1 if a split found no room. */
static int region_cut(vm_space_t *s, uint64_t virt, uint64_t end)
{
    if (region_split_at(s, virt) != 0 || region_split_at(s, end) != 0) return -1;
    int a = region_index(s, virt), b = a;
    while (b < s->nreg && s->regions[b].start < end) b++;
    region_remove(s, a, b - a);
    return 0;
}

int vm_region_add(int id, uint64_t start, uint32_t pages, uint32_t flags, const char *name)
{
    uint64_t irq = vm_irq_save();
    vm_space_t *s = space_get(id);
    int rc = -1;

    uint64_t last = start + (uint64_t)pages * PAGE_SIZE - 1;
    if (s && pages && !(start & (PAGE_SIZE - 1)) && vm_user_addr(start) && vm_user_addr(last) &&
        vm_low_addr(start) == vm_low_addr(last) &&           /* one zone: never across the kernel's range */
        (!vm_low_addr(start) || low_prepare(s) == 0) &&
        region_cut(s, start, last + 1) == 0 &&               /* whatever was there gives way */
        region_room(s, 1) == 0) {
        int i = region_index(s, start);
        memmove(&s->regions[i + 1], &s->regions[i], (size_t)(s->nreg - i) * sizeof(vm_region_t));
        s->nreg++;
        vm_region_t *r = &s->regions[i];
        memset(r, 0, sizeof(*r));
        r->used = 1;
        r->start = start;
        r->pages = pages;
        r->flags = flags | (s->mlock_future ? VM_LOCKED : 0);
        strncpy(r->name, name ? name : "region", sizeof(r->name) - 1);
        region_join(s, i);
        rc = 0;
    }
    vm_irq_restore(irq);
    return rc;
}

/* Map one page to a specific physical frame. */
/* ---- Copying a whole address space (Linux fork) ---------------------------
 * The child gets the same regions and its own copy of every page that
 * exists, whether in RAM or in swap. Pages never touched stay unallocated
 * in both. The copy is eager (no copy-on-write yet): a forked child that
 * calls exec soon after (the usual case) frees it again. */
static int clone_page(vm_space_t *src, vm_space_t *dst, uint64_t virt)
{
    {   /* shared memory: the child maps the same page (MAP_SHARED survives fork).
         * A private page is shared too, copy-on-write: parent and child keep
         * reading the one frame, and whichever writes first gets a copy. Most
         * children call exec straight away, so most pages are never copied. */
        uint64_t *dp = pte_walk(dst->pml4, virt, 1);    /* first: making a table may evict pages */
        if (!dp) return -1;
        uint64_t irq;
        __asm__ volatile ("pushfq; pop %0; cli" : "=r"(irq) :: "memory");
        uint64_t *sp = pte_walk(src->pml4, virt, 0);
        if (sp && (*sp & PTE_P) && pmm_ref_frame(*sp & PTE_ADDR) == 0) {
            if (!(*sp & PTE_SHARED)) {
                *sp = (*sp & ~PTE_W) | PTE_SHARED | PTE_COW;
                flush_if_current(src, virt);
            }
            *dp = *sp & ~PTE_A;
            dst->resident++;
            if (irq & 0x200) __asm__ volatile ("sti");
            return 0;
        }
        if (irq & 0x200) __asm__ volatile ("sti");
        if (sp && (*sp & PTE_P) && (*sp & PTE_SHARED) && !(*sp & PTE_COW))
            return -1;                                  /* true shared memory must stay shared */
    }
    uint64_t f = frame_alloc_zeroed();          /* may evict pages, even src's: read src after */
    if (!f) return -1;
    uint64_t pte_bits = 0;
    uint64_t irq;
    __asm__ volatile ("pushfq; pop %0; cli" : "=r"(irq) :: "memory");
    uint64_t *sp = pte_walk(src->pml4, virt, 0);
    uint64_t e = sp ? *sp : 0;
    if (e & PTE_P) {
        memcpy((void *)f, (const void *)(e & PTE_ADDR), PAGE_SIZE);
        pte_bits = (e & (PTE_W | PTE_U | PTE_NX)) | PTE_P;
        if (e & PTE_COW) {                              /* the copy is the child's own: the region says what it may do */
            vm_region_t *r = region_find(src, virt);
            if (r) pte_bits = pte_flags(r->flags);
        }
    } else if (e & PTE_SWAPPED) {
        swap_load((uint32_t)((e & PTE_ADDR) >> 12), (uint8_t *)f);
        vm_region_t *r = region_find(src, virt);
        pte_bits = r ? pte_flags(r->flags) : (PTE_P | PTE_W | PTE_U | (g_nx_enabled ? PTE_NX : 0));
    }
    if (irq & 0x200) __asm__ volatile ("sti");
    if (!pte_bits) { pmm_free_frame(f); return 0; }     /* it went away meanwhile (munmap) */

    uint64_t *dp = pte_walk(dst->pml4, virt, 1);
    if (!dp) { pmm_free_frame(f); return -1; }
    *dp = f | pte_bits;
    dst->resident++;
    return 0;
}

static int clone_pt(vm_space_t *src, vm_space_t *dst, uint64_t pt_phys, uint64_t base)
{
    const uint64_t *pt = (const uint64_t *)pt_phys;
    for (int l = 0; l < 512; l++)
        if ((pt[l] & (PTE_P | PTE_SWAPPED)) && clone_page(src, dst, base + ((uint64_t)l << 12)) != 0)
            return -1;
    return 0;
}

int vm_space_clone(int src_id, uint32_t owner_pid)
{
    vm_space_t *src = space_get(src_id);
    if (!src) return -1;
    int id = vm_space_create(owner_pid);
    if (id < 0) return -1;
    vm_space_t *d = &g_spaces[id];
    int bad = 0;
    {
        uint64_t irq = vm_irq_save();
        if (region_room(d, src->nreg) == 0) {
            if (src->nreg) memcpy(d->regions, src->regions, (size_t)src->nreg * sizeof(vm_region_t));
            d->nreg = src->nreg;
            for (int i = 0; i < d->nreg; i++) d->regions[i].flags &= ~VM_LOCKED;
            d->mlock_future = 0; /* Linux does not inherit mlock state across fork */
        } else bad = 1;
        vm_irq_restore(irq);
    }
    bad = bad || (src->low_pd && low_prepare(d) != 0);

    /* the private area: PML4 entries 1..255 (entry 0 is the shared identity map) */
    const uint64_t *top = (const uint64_t *)src->pml4;
    for (int i = 1; i < 256 && !bad; i++) {
        if (!(top[i] & PTE_P)) continue;
        const uint64_t *pdpt = (const uint64_t *)(top[i] & PTE_ADDR);
        for (int j = 0; j < 512 && !bad; j++) {
            if (!(pdpt[j] & PTE_P) || (pdpt[j] & 0x80)) continue;
            const uint64_t *pd = (const uint64_t *)(pdpt[j] & PTE_ADDR);
            for (int k = 0; k < 512 && !bad; k++) {
                if (!(pd[k] & PTE_P) || (pd[k] & 0x80)) continue;
                uint64_t base = ((uint64_t)i << 39) | ((uint64_t)j << 30) | ((uint64_t)k << 21);
                bad = clone_pt(src, d, pd[k] & PTE_ADDR, base) != 0;
            }
        }
    }
    /* the low window of a fixed-address program: its own page directory */
    if (src->low_pd && !bad) {
        const uint64_t *pd = (const uint64_t *)src->low_pd;
        for (uint64_t v = VM_LOW_USER_START; v < VM_LOW_USER_END && !bad; v += 0x200000) {
            uint64_t e = pd[(v >> 21) & 511];
            if ((e & PTE_P) && !(e & 0x80)) bad = clone_pt(src, d, e & PTE_ADDR, v) != 0;
        }
    }
    if (bad) {
        terminal_printf("[VMM] fork: the address space could not be copied (%u regions, %llu pages resident)\n",
                        (unsigned)src->nreg, (unsigned long long)src->resident);
        vm_space_destroy(id);
        return -1;
    }
    return id;
}

int vm_map_page(int id, uint64_t virt, uint64_t phys, uint32_t flags)
{
    uint64_t irq = vm_irq_save();
    vm_space_t *s = space_get(id);
    int rc = -1;

    if (s && vm_user_addr(virt)) {
        uint64_t *pte = pte_walk(s->pml4, virt & ~(PAGE_SIZE - 1), 1);
        if (pte && !(*pte & (PTE_P | PTE_SWAPPED))) {
            *pte = (phys & PTE_ADDR) | pte_flags(flags);
            s->resident++;
            flush_if_current(s, virt);
            rc = 0;
        }
    }
    vm_irq_restore(irq);
    return rc;
}

/* Maps a page of shared memory (it gains an owner: pmm_ref_frame). */
int vm_map_shared_page(int id, uint64_t virt, uint64_t phys, uint32_t flags)
{
    if (pmm_ref_frame(phys) != 0) return -1;
    uint64_t irq = vm_irq_save();
    vm_space_t *s = space_get(id);
    int rc = -1;
    if (s && vm_user_addr(virt)) {
        uint64_t *pte = pte_walk(s->pml4, virt & ~(PAGE_SIZE - 1), 1);
        if (pte && !(*pte & (PTE_P | PTE_SWAPPED))) {
            *pte = (phys & PTE_ADDR) | pte_flags(flags) | PTE_SHARED;
            s->resident++;
            flush_if_current(s, virt);
            rc = 0;
        }
    }
    vm_irq_restore(irq);
    if (rc) pmm_free_frame(phys);       /* undo the reference */
    return rc;
}

/* Maps a page of a file's shared cache copy-on-write: every program that
 * maps the file reads the same frame, and the first write (by the program,
 * or by the kernel on its behalf) gives that program a copy of its own. */
int vm_map_cow_page(int id, uint64_t virt, uint64_t phys, uint32_t flags)
{
    if (pmm_ref_frame(phys) != 0) return -1;
    uint64_t irq = vm_irq_save();
    vm_space_t *s = space_get(id);
    int rc = -1;
    if (s && vm_user_addr(virt)) {
        uint64_t *pte = pte_walk(s->pml4, virt, 1);
        if (pte && !(*pte & (PTE_P | PTE_SWAPPED))) {
            *pte = (phys & PTE_ADDR) | pte_flags(flags & ~VM_WRITE) | PTE_SHARED | PTE_COW;
            s->resident++;
            flush_if_current(s, virt);
            rc = 0;
        }
    }
    vm_irq_restore(irq);
    if (rc) pmm_free_frame(phys);
    return rc;
}

int vm_unmap_page(int id, uint64_t virt, int free_frame)
{
    uint64_t irq = vm_irq_save();
    vm_space_t *s = space_get(id);
    int rc = -1;

    if (s && vm_user_addr(virt)) {
        uint64_t *pte = pte_walk(s->pml4, virt, 0);
        if (pte && (*pte & PTE_P)) {
            if (free_frame) pmm_free_frame(*pte & PTE_ADDR);
            *pte = 0;
            if (s->resident) s->resident--;
            flush_if_current(s, virt);
            rc = 0;
        }
    }
    vm_irq_restore(irq);
    return rc;
}

/* ---- Partial unmap / protect (Linux munmap, mprotect) -------------------- */
/* Removes [virt, virt+pages) from the address space: regions are cut and
 * the memory behind them is freed. */
int vm_region_unmap(int id, uint64_t virt, uint32_t pages)
{
    uint64_t irq = vm_irq_save();
    vm_space_t *s = space_get(id);
    if (!s || (virt & (PAGE_SIZE - 1)) || !pages) { vm_irq_restore(irq); return -1; }
    uint64_t end = virt + (uint64_t)pages * PAGE_SIZE;
    if (region_cut(s, virt, end) != 0) { vm_irq_restore(irq); return -1; }
    for (uint64_t v = virt; v < end; v += PAGE_SIZE) {
        uint64_t *pte = pte_walk(s->pml4, v, 0);
        if (!pte) continue;
        if (*pte & PTE_P) {
            pmm_free_frame(*pte & PTE_ADDR);
            if (s->resident) s->resident--;
            flush_if_current(s, v);
        } else if (*pte & PTE_SWAPPED) {
            swap_free((uint32_t)((*pte & PTE_ADDR) >> 12));
            if (s->swapped) s->swapped--;
            if (g_stats.swapped_pages) g_stats.swapped_pages--;
        }
        *pte = 0;
    }
    vm_irq_restore(irq);
    return 0;
}

/* Throws away the contents of [virt, virt+pages) but keeps the region:
 * the next touch gets a fresh zeroed page, as Linux gives after brk
 * shrinks and grows again, or after madvise(MADV_DONTNEED). glibc's
 * calloc relies on that memory being zero. */
int vm_discard(int id, uint64_t virt, uint32_t pages)
{
    vm_region_t *rf;
    uint64_t irq = vm_irq_save();
    vm_space_t *s = space_get(id);
    if (!s || (virt & (PAGE_SIZE - 1))) { vm_irq_restore(irq); return -1; }
    uint64_t end = virt + (uint64_t)pages * PAGE_SIZE;
    for (uint64_t v = virt; v < end; v += PAGE_SIZE) {
        if (!vm_user_addr(v)) continue;
        uint64_t *pte = pte_walk(s->pml4, v, 0);
        if (!pte) continue;
        if ((*pte & PTE_SHARED) && !(*pte & PTE_COW)) continue;   /* shared memory keeps its contents, as on Linux */
        if ((*pte & PTE_COW) && (rf = region_find(s, v)) && !strncmp(rf->name, "file", 4)) continue;   /* a file's page: still the file's bytes */
        if (*pte & PTE_P) {
            pmm_free_frame(*pte & PTE_ADDR);
            if (s->resident) s->resident--;
            flush_if_current(s, v);
        } else if (*pte & PTE_SWAPPED) {
            swap_free((uint32_t)((*pte & PTE_ADDR) >> 12));
            if (s->swapped) s->swapped--;
            if (g_stats.swapped_pages) g_stats.swapped_pages--;
        } else continue;
        *pte = 0;
    }
    vm_irq_restore(irq);
    return 0;
}

/* Sets the protection of [virt, virt+pages), splitting regions as needed;
 * pages not mapped by any region are left alone. */
int vm_region_protect(int id, uint64_t virt, uint32_t pages, uint32_t flags)
{
    uint64_t irq = vm_irq_save();
    vm_space_t *s = space_get(id);
    if (!s || (virt & (PAGE_SIZE - 1))) { vm_irq_restore(irq); return -1; }
    uint64_t end = virt + (uint64_t)pages * PAGE_SIZE;
    if (region_split_at(s, virt) != 0 || region_split_at(s, end) != 0) { vm_irq_restore(irq); return -1; }
    int any = 0;
    int a = region_index(s, virt), b = a;
    for (; b < s->nreg && s->regions[b].start < end; b++) {
        s->regions[b].flags = (flags & ~VM_LOCKED) | (s->regions[b].flags & VM_LOCKED);
        any = 1;
    }
    if (any) {                                              /* the pieces, now alike, join again (and with the neighbours) */
        int i = region_join(s, a);
        while (i + 1 < s->nreg && s->regions[i + 1].start < end) i = region_join(s, i + 1);
        region_join(s, i);
    }
    for (uint64_t v = virt; v < end; v += PAGE_SIZE) {
        if (!region_find(s, v)) continue;
        uint64_t *pte = pte_walk(s->pml4, v, 0);
        if (pte && (*pte & PTE_P)) {
            uint32_t pf = (*pte & PTE_COW) ? (flags & ~VM_WRITE) : flags;   /* copy-on-write: the first write copies */
            *pte = (*pte & PTE_ADDR) | pte_flags(pf) | (*pte & (PTE_A | PTE_SHARED | PTE_COW));
            flush_if_current(s, v);
        }
    }
    vm_irq_restore(irq);
    return any ? 0 : -1;
}

/* Linux mlock/munlock. Locked regions are excluded from the reclaimer, and a
 * normal mlock faults every page in before it returns. MLOCK_ONFAULT and
 * MCL_ONFAULT only set the region bit; the normal page-fault path then keeps
 * each page resident when it is first touched. */
int vm_lock_range(int id, uint64_t addr, uint64_t len, int lock, int onfault)
{
    if (!len) return 0;
    uint64_t raw_end = addr + len;
    if (raw_end < addr || raw_end > UINT64_MAX - (PAGE_SIZE - 1)) return -1;
    uint64_t start = addr & ~(PAGE_SIZE - 1);
    uint64_t end = (raw_end + PAGE_SIZE - 1) & ~(PAGE_SIZE - 1);
    if (end <= start || !vm_user_addr(start) || !vm_user_addr(end - 1) ||
        vm_low_addr(start) != vm_low_addr(end - 1)) return -1;

    uint64_t irq = vm_irq_save();
    vm_space_t *s = space_get(id);
    int valid = s != NULL;
    for (uint64_t at = start; valid && at < end;) {
        vm_region_t *r = region_find(s, at);
        if (!r || r->start > at || !(r->flags & VM_USER)) { valid = 0; break; }
        uint64_t next = region_end(r);
        at = next < end ? next : end;
    }
    if (!valid || region_split_at(s, start) != 0 || region_split_at(s, end) != 0) {
        vm_irq_restore(irq);
        return -1;
    }

    int first = region_index(s, start), last = first;
    for (; last < s->nreg && s->regions[last].start < end; last++) {
        if (lock) s->regions[last].flags |= VM_LOCKED;
        else s->regions[last].flags &= ~VM_LOCKED;
    }
    for (int i = first; i < last && i < s->nreg; i++) i = region_join(s, i);
    vm_irq_restore(irq);

    if (lock && !onfault) {
        for (uint64_t v = start; v < end; v += PAGE_SIZE) {
            irq = vm_irq_save();
            vm_space_t *space = space_get(id);
            uint64_t *pte = space ? pte_walk(space->pml4, v, 0) : NULL;
            int rc = pte && (*pte & PTE_P) ? 0 : vm_handle_fault(id, v, 0);
            vm_irq_restore(irq);
            if (rc != 0) {
                vm_lock_range(id, start, end - start, 0, 1);
                return -1;
            }
        }
    }
    return 0;
}

int vm_lock_all(int id, int current, int future, int onfault)
{
    if (!current && !future) return -1;
    if (!space_get(id)) return -1;
    if (current) {
        uint64_t cursor = 0;
        for (;;) {
            uint64_t irq = vm_irq_save();
            vm_space_t *s = space_get(id);
            int i = s ? region_index(s, cursor) : 0;
            if (!s || i >= s->nreg) { vm_irq_restore(irq); break; }
            uint64_t start = s->regions[i].start;
            uint64_t end = region_end(&s->regions[i]);
            vm_irq_restore(irq);
            if (vm_lock_range(id, start, end - start, 1, onfault) != 0) return -1;
            cursor = end;
        }
    }
    if (future) {
        uint64_t irq = vm_irq_save();
        vm_space_t *s = space_get(id);
        if (s) s->mlock_future = 1;
        vm_irq_restore(irq);
    }
    return 0;
}

void vm_unlock_all(int id)
{
    uint64_t irq = vm_irq_save();
    vm_space_t *s = space_get(id);
    if (s) {
        s->mlock_future = 0;
        for (int i = 0; i < s->nreg; i++) s->regions[i].flags &= ~VM_LOCKED;
        for (int i = 0; i + 1 < s->nreg;) {
            if (region_alike(&s->regions[i], &s->regions[i + 1])) region_join(s, i);
            else i++;
        }
    }
    vm_irq_restore(irq);
}

/* How many regions the address space has (VM_MAX_REGIONS at most). */
int vm_region_count(int id)
{
    vm_space_t *s = space_get(id);
    return s ? s->nreg : 0;
}

/* Is any page of [virt, virt+len) inside a region? */
int vm_range_used(int id, uint64_t virt, uint64_t len)
{
    vm_space_t *s = space_get(id);
    if (!s) return 0;
    uint64_t end = virt + len;
    int i = region_index(s, virt);
    return i < s->nreg && s->regions[i].start < end;
}

/* Change the protection of a range (and of the region it belongs to, so
 * pages that fault in later get the new protection as well). */
int vm_protect(int id, uint64_t virt, uint32_t pages, uint32_t flags)
{
    uint64_t irq = vm_irq_save();
    vm_space_t *s = space_get(id);
    int rc = -1;

    if (s && vm_user_addr(virt)) {
        vm_region_t *r = region_find(s, virt);
        if (r && r->start == virt && r->pages == pages)
            r->flags = (flags & ~VM_LOCKED) | (r->flags & VM_LOCKED);
        else if (r) {                                       /* joined with a neighbour: split it off again */
            vm_irq_restore(irq);
            return vm_region_protect(id, virt, pages, flags);
        }

        for (uint32_t i = 0; i < pages; i++) {
            uint64_t v = (virt & ~(PAGE_SIZE - 1)) + (uint64_t)i * PAGE_SIZE;
            uint64_t *pte = pte_walk(s->pml4, v, 0);
            if (pte && (*pte & PTE_P)) {
                uint32_t pf = (*pte & PTE_COW) ? (flags & ~VM_WRITE) : flags;
                *pte = (*pte & PTE_ADDR) | pte_flags(pf) | (*pte & (PTE_A | PTE_SHARED | PTE_COW));
                flush_if_current(s, v);
            }
        }
        rc = 0;
    }
    vm_irq_restore(irq);
    return rc;
}

/* ---- Swap store ----------------------------------------------------------
 * Evicted pages are kept compressed in kernel memory (run-length encoding;
 * an all-zero page takes no storage at all). There is no disk driver to
 * swap to yet, so this trades CPU for RAM the same way zram does on Linux.
 */
static size_t rle_compress(const uint8_t *src, uint8_t *dst, size_t dst_max)
{
    size_t out = 0;
    for (size_t i = 0; i < PAGE_SIZE;) {
        uint8_t b = src[i];
        size_t run = 1;
        while (i + run < PAGE_SIZE && src[i + run] == b && run < 255) run++;
        if (out + 2 > dst_max) return 0;        /* does not compress */
        dst[out++] = (uint8_t)run;
        dst[out++] = b;
        i += run;
    }
    return out;
}

static void rle_expand(const uint8_t *src, size_t len, uint8_t *dst)
{
    size_t out = 0;
    for (size_t i = 0; i + 1 < len && out < PAGE_SIZE; i += 2) {
        size_t run = src[i];
        if (out + run > PAGE_SIZE) run = PAGE_SIZE - out;
        memset(dst + out, src[i + 1], run);
        out += run;
    }
}

static void swap_free(uint32_t slot)
{
    if (slot >= SWAP_SLOTS || !g_swap[slot].used) return;
    if (g_swap[slot].data) {
        kfree(g_swap[slot].data);
        if (g_stats.swap_bytes >= g_swap[slot].len) g_stats.swap_bytes -= g_swap[slot].len;
    }
    memset(&g_swap[slot], 0, sizeof(g_swap[slot]));
    if (g_stats.swap_slots_used) g_stats.swap_slots_used--;
}

/* Store a page; returns the slot or -1 if the store is full. */
static int swap_store(const uint8_t *page)
{
    static uint8_t scratch[PAGE_SIZE];
    int slot = -1;

    for (int i = 0; i < SWAP_SLOTS; i++) {
        if (!g_swap[i].used) { slot = i; break; }
    }
    if (slot < 0) return -1;

    int all_zero = 1;
    for (size_t i = 0; i < PAGE_SIZE; i++)
        if (page[i]) { all_zero = 0; break; }

    swap_slot_t *sl = &g_swap[slot];
    sl->data = NULL;
    sl->len = 0;

    if (!all_zero) {
        size_t clen = rle_compress(page, scratch, PAGE_SIZE - 64);
        size_t len = clen ? clen : PAGE_SIZE;
        sl->data = (uint8_t *)kmalloc(len);
        if (!sl->data) return -1;
        memcpy(sl->data, clen ? scratch : page, len);
        sl->len = (uint16_t)len;
        g_stats.swap_bytes += len;
    }
    sl->used = 1;
    g_stats.swap_slots_used++;
    return slot;
}

static void swap_load(uint32_t slot, uint8_t *page)
{
    swap_slot_t *sl = &g_swap[slot];
    if (!sl->data)                  memset(page, 0, PAGE_SIZE);
    else if (sl->len == PAGE_SIZE)  memcpy(page, sl->data, PAGE_SIZE);
    else                            rle_expand(sl->data, sl->len, page);
}

static int swap_out_pte(vm_space_t *s, uint64_t virt, uint64_t *pte)
{
    uint64_t frame = *pte & PTE_ADDR;
    int slot = swap_store((const uint8_t *)frame);
    if (slot < 0) return -1;

    *pte = ((uint64_t)slot << 12) | PTE_SWAPPED;
    pmm_free_frame(frame);
    flush_if_current(s, virt);
    if (s->resident) s->resident--;
    s->swapped++;
    g_stats.swapped_pages++;
    g_stats.swap_outs++;
    return 0;
}

/*
 * Evict up to max_pages from one address space (id > 0) or from all (id 0).
 * Second-chance: a page whose Accessed bit is set is spared once (the bit is
 * cleared); a page not touched since is evicted. force skips the grace.
 */
static int vm_reclaim_locked(int id, int max_pages, int force)
{
    int evicted = 0;

    for (int si = 1; si < VM_MAX_SPACES && evicted < max_pages; si++) {
        vm_space_t *s = &g_spaces[si];
        if (!s->used || (id > 0 && si != id)) continue;

        for (int ri = 0; ri < s->nreg && evicted < max_pages; ri++) {
            vm_region_t *r = &s->regions[ri];
            if (r->flags & VM_LOCKED) continue;

            for (uint32_t p = 0; p < r->pages && evicted < max_pages; p++) {
                uint64_t virt = r->start + (uint64_t)p * PAGE_SIZE;
                uint64_t *pte = pte_walk(s->pml4, virt, 0);
                if (!pte || !(*pte & PTE_P) || (*pte & PTE_SHARED)) continue;   /* shared: other processes see it */

                if ((*pte & PTE_A) && !force) {
                    *pte &= ~PTE_A;
                    flush_if_current(s, virt);
                    continue;
                }
                if (swap_out_pte(s, virt, pte) == 0)
                    evicted++;
            }
        }
    }
    return evicted;
}

int vm_reclaim(int id, int max_pages, int force)
{
    uint64_t irq = vm_irq_save();
    int n = vm_reclaim_locked(id, max_pages, force);
    vm_irq_restore(irq);
    return n;
}

/* ---- Page faults ---------------------------------------------------------
 * Called from the page-fault exception with interrupts off.
 * Returns 0 if the fault was resolved (the instruction is simply retried),
 * or a negative VM_FAULT_* code if the access was genuinely illegal.
 */
int vm_handle_fault(int id, uint64_t addr, uint64_t error_code)
{
    vm_space_t *s = space_get(id);
    if (!s || !vm_user_addr(addr))
        return VM_FAULT_BAD_ADDRESS;

    vm_region_t *r = region_find(s, addr);
    if (!r)
        return VM_FAULT_BAD_ADDRESS;

    uint64_t virt = addr & ~(PAGE_SIZE - 1);
    uint64_t *pte = pte_walk(s->pml4, virt, 1);
    if (!pte)
        return VM_FAULT_NO_MEMORY;

    s->faults++;

    if ((*pte & PTE_P) && (*pte & PTE_COW) && (error_code & 0x2) && (r->flags & VM_WRITE)) {
        /* a write to a copy-on-write page (a file's cached page, or one shared
         * with a parent or child since fork): this program gets its own copy,
         * unless nobody else holds the page any more */
        uint64_t old = *pte & PTE_ADDR;
        if (!pmm_frame_shared(old)) {
            *pte = old | pte_flags(r->flags) | PTE_A;
            invlpg(virt);
            return 0;
        }
        uint64_t frame = frame_alloc_zeroed();
        if (!frame)
            return VM_FAULT_NO_MEMORY;
        memcpy((void *)frame, (const void *)old, PAGE_SIZE);
        *pte = frame | pte_flags(r->flags) | PTE_A;
        invlpg(virt);
        pmm_free_frame(old);                    /* one sharer fewer */
        return 0;
    }

    if (*pte & PTE_P) {
        /* The page is there, so this is a protection violation. */
        g_stats.protection_faults++;
        if ((error_code & 0x2) && !(r->flags & VM_WRITE))
            return VM_FAULT_READ_ONLY;
        if (error_code & 0x10)
            return VM_FAULT_NO_EXECUTE;
        return VM_FAULT_PROTECTION;
    }

    uint64_t frame = frame_alloc_zeroed();
    if (!frame)
        return VM_FAULT_NO_MEMORY;

    if (*pte & PTE_SWAPPED) {                   /* bring it back from swap */
        uint32_t slot = (uint32_t)((*pte & PTE_ADDR) >> 12);
        swap_load(slot, (uint8_t *)frame);
        swap_free(slot);
        if (s->swapped) s->swapped--;
        if (g_stats.swapped_pages) g_stats.swapped_pages--;
        g_stats.swap_ins++;
    } else {                                    /* first touch: zero page */
        g_stats.demand_faults++;
    }

    *pte = frame | pte_flags(r->flags) | PTE_A;
    s->resident++;
    invlpg(virt);
    return 0;
}

/* 1 if [addr, addr+len) lies entirely inside user-accessible regions of the
 * address space (and, for a write, writable ones). Used to check every
 * pointer a program hands to a system call. */
/* A space's regions, lowest address first (for /proc/self/maps). Returns how many. */
int vm_region_list(int id, vm_region_info_t *out, int max)
{
    uint64_t irq = vm_irq_save();
    vm_space_t *s = space_get(id);
    int n = 0;
    for (int i = 0; s && i < s->nreg && n < max; i++) {    /* the table is in address order already */
        vm_region_t *r = &s->regions[i];
        vm_region_info_t v = { r->start, (uint64_t)r->pages * PAGE_SIZE, r->flags, "" };
        memcpy(v.name, r->name, sizeof(v.name));
        out[n++] = v;
    }
    vm_irq_restore(irq);
    return n;
}

int vm_user_range_ok(int id, uint64_t addr, uint64_t len, int write)
{
    uint64_t irq = vm_irq_save();
    vm_space_t *s = space_get(id);
    int ok = s != NULL && addr + len >= addr;

    for (uint64_t at = addr; ok && at < addr + len;) {
        vm_region_t *r = vm_user_addr(at) ? region_find(s, at) : NULL;
        if (!r || !(r->flags & VM_USER) || (write && !(r->flags & VM_WRITE)))
            ok = 0;
        else
            at = r->start + (uint64_t)r->pages * PAGE_SIZE;     /* skip to its end */
    }
    vm_irq_restore(irq);
    return ok;
}

/* 1 if every page of [addr, addr+len) is in memory right now, so the kernel
 * can read it without taking a page fault. A crash report reads the dying
 * program's memory: a page it never touched would be faulted in, and with
 * memory exhausted that fault failed, was reported, and the report faulted
 * again, over and over until the kernel stack ran out. */
int vm_user_resident(int id, uint64_t addr, uint64_t len)
{
    uint64_t irq = vm_irq_save();
    vm_space_t *s = space_get(id);
    int ok = s != NULL && len > 0 && addr + len > addr;
    for (uint64_t v = addr & ~(PAGE_SIZE - 1); ok && v < addr + len; v += PAGE_SIZE) {
        uint64_t *pte = vm_user_addr(v) ? pte_walk(s->pml4, v, 0) : NULL;
        if (!pte || !(*pte & PTE_P) || !(*pte & PTE_U)) ok = 0;
    }
    vm_irq_restore(irq);
    return ok;
}

/* Pages an address space holds, in memory and swapped out (0 if none). */
uint64_t vm_space_pages(int id)
{
    uint64_t irq = vm_irq_save();
    vm_space_t *s = space_get(id);
    uint64_t n = s ? (uint64_t)s->resident + s->swapped : 0;
    vm_irq_restore(irq);
    return n;
}

/* ---- Status -------------------------------------------------------------- */
void vm_get_stats(vm_stats_t *out)
{
    uint64_t irq = vm_irq_save();
    *out = g_stats;
    vm_irq_restore(irq);
}

/* Fills out[] with the live address spaces; returns how many. */
int vm_space_list(vm_space_info_t *out, int max)
{
    uint64_t irq = vm_irq_save();
    int n = 0;

    for (int i = 1; i < VM_MAX_SPACES && n < max; i++) {
        vm_space_t *s = &g_spaces[i];
        if (!s->used) continue;
        out[n].id = i;
        out[n].owner_pid = s->owner_pid;
        out[n].resident_pages = s->resident;
        out[n].swapped_pages = s->swapped;
        out[n].faults = s->faults;
        n++;
    }
    vm_irq_restore(irq);
    return n;
}
