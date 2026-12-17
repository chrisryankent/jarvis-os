/*
 * Minimal freestanding platform/runtime support for the skeleton kernel build.
 */

#include "kernel.h"
#include <stdarg.h>

/* Real font data now lives in kernel/font8x16.c (see that file's header
 * comment) — this used to be `const uint8_t font8x16[256][16] = {{0}};`
 * here, an all-zero placeholder that made fb_put_char() in drivers/gpu.c
 * always treat every glyph as "empty" and fall through to its tiny
 * ~50-character emergency fallback font. */

static uint8_t inb(uint16_t port)
{
    uint8_t val;
    __asm__ volatile ("inb %1, %0" : "=a"(val) : "Nd"(port));
    return val;
}

static void outb(uint16_t port, uint8_t val)
{
    __asm__ volatile ("outb %0, %1" :: "a"(val), "Nd"(port));
}

static char *append_char(char *out, size_t *left, char c)
{
    if (*left > 1) {
        *out++ = c;
        (*left)--;
    }
    return out;
}

/* printf with the usual flags: '-' (left align), '0' (zero pad), '+', ' ',
 * width and precision (also as '*'), and the conversions d i u x X o c s p
 * %zu %ld %lld %llu. %f prints with the given precision (default 2). */
static char *emit_field(char *out, size_t *left, const char *body, int blen,
                        const char *prefix, int width, int left_align, int zero)
{
    int plen = 0;
    while (prefix[plen]) plen++;
    int pad = width - blen - plen;
    if (!left_align && !zero) while (pad-- > 0) out = append_char(out, left, ' ');
    for (int i = 0; i < plen; i++) out = append_char(out, left, prefix[i]);
    if (!left_align && zero) while (pad-- > 0) out = append_char(out, left, '0');
    for (int i = 0; i < blen; i++) out = append_char(out, left, body[i]);
    if (left_align) while (pad-- > 0) out = append_char(out, left, ' ');
    return out;
}

static int kvsnprintf(char *buf, size_t size, const char *fmt, va_list ap)
{
    char *out = buf;
    size_t left = size;

    while (*fmt) {
        if (*fmt != '%') {
            out = append_char(out, &left, *fmt++);
            continue;
        }
        fmt++;
        if (*fmt == '%') {
            out = append_char(out, &left, *fmt++);
            continue;
        }

        int left_align = 0, zero = 0, plus = 0, space = 0, alt = 0;
        for (;; fmt++) {
            if (*fmt == '-') left_align = 1;
            else if (*fmt == '0') zero = 1;
            else if (*fmt == '+') plus = 1;
            else if (*fmt == ' ') space = 1;
            else if (*fmt == '#') alt = 1;
            else break;
        }
        int width = 0, prec = -1;
        if (*fmt == '*') { width = va_arg(ap, int); if (width < 0) { left_align = 1; width = -width; } fmt++; }
        else while (*fmt >= '0' && *fmt <= '9') width = width * 10 + (*fmt++ - '0');
        if (*fmt == '.') {
            fmt++;
            prec = 0;
            if (*fmt == '*') { prec = va_arg(ap, int); fmt++; }
            else while (*fmt >= '0' && *fmt <= '9') prec = prec * 10 + (*fmt++ - '0');
        }
        int long_count = 0, size_t_arg = 0;
        while (*fmt == 'l') { long_count++; fmt++; }
        if (*fmt == 'z') { size_t_arg = 1; fmt++; }
        if (*fmt == 'h') { fmt++; if (*fmt == 'h') fmt++; }

        char tmp[72];
        int tl = 0;
        char conv = *fmt ? *fmt++ : 0;
        switch (conv) {
        case 's': {
            const char *str = va_arg(ap, const char *);
            if (!str) str = "(null)";
            int n = 0;
            while (str[n] && (prec < 0 || n < prec)) n++;
            out = emit_field(out, &left, str, n, "", width, left_align, 0);
            break;
        }
        case 'c':
            tmp[0] = (char)va_arg(ap, int);
            out = emit_field(out, &left, tmp, 1, "", width, left_align, 0);
            break;
        case 'd': case 'i': case 'u': case 'x': case 'X': case 'o': case 'p': {
            uint64_t v;
            int neg = 0;
            unsigned base = conv == 'x' || conv == 'X' || conv == 'p' ? 16 : conv == 'o' ? 8 : 10;
            if (conv == 'p') v = (uint64_t)va_arg(ap, void *);
            else if (conv == 'd' || conv == 'i') {
                int64_t sv = (long_count || size_t_arg) ? va_arg(ap, int64_t) : va_arg(ap, int);
                if (sv < 0) { neg = 1; v = (uint64_t)(-(sv + 1)) + 1; } else v = (uint64_t)sv;
            } else v = (long_count || size_t_arg) ? va_arg(ap, uint64_t) : va_arg(ap, unsigned int);
            const char *digits = conv == 'X' ? "0123456789ABCDEF" : "0123456789abcdef";
            char rev[24];
            int rl = 0;
            if (v == 0 && prec != 0) rev[rl++] = '0';
            while (v) { rev[rl++] = digits[v % base]; v /= base; }
            while (rl < prec && rl < 23) rev[rl++] = '0';
            while (rl) tmp[tl++] = rev[--rl];
            const char *prefix = neg ? "-" : plus ? "+" : space ? " " : "";
            if (conv == 'p' || (alt && base == 16)) prefix = conv == 'X' ? "0X" : "0x";
            out = emit_field(out, &left, tmp, tl, prefix, width, left_align, zero && prec < 0);
            break;
        }
        case 'f': {
            double d = va_arg(ap, double);
            if (prec < 0) prec = 2;
            if (prec > 9) prec = 9;
            int neg = d < 0;
            if (neg) d = -d;
            uint64_t scale = 1;
            for (int i = 0; i < prec; i++) scale *= 10;
            uint64_t whole = (uint64_t)d;
            uint64_t frac = (uint64_t)((d - (double)whole) * (double)scale + 0.5);
            if (frac >= scale) { whole++; frac -= scale; }
            char rev[24];
            int rl = 0;
            for (int i = 0; i < prec; i++) { rev[rl++] = (char)('0' + frac % 10); frac /= 10; }
            if (prec) rev[rl++] = '.';
            if (!whole) rev[rl++] = '0';
            while (whole && rl < 23) { rev[rl++] = (char)('0' + whole % 10); whole /= 10; }
            while (rl) tmp[tl++] = rev[--rl];
            out = emit_field(out, &left, tmp, tl, neg ? "-" : plus ? "+" : "", width, left_align, zero);
            break;
        }
        default:
            break;
        }
    }

    if (size != 0)
        *out = '\0';
    return (int)(out - buf);
}

int vsnprintf(char *buf, size_t size, const char *fmt, va_list ap)
{
    return kvsnprintf(buf, size, fmt, ap);
}

int snprintf(char *buf, size_t size, const char *fmt, ...)
{
    va_list ap;
    va_start(ap, fmt);
    int n = kvsnprintf(buf, size, fmt, ap);
    va_end(ap);
    return n;
}

void *memcpy(void *dst, const void *src, size_t n)
{
    uint8_t *d = dst;
    const uint8_t *s = src;
    while (n--)
        *d++ = *s++;
    return dst;
}

void *memmove(void *dst, const void *src, size_t n)
{
    uint8_t *d = dst;
    const uint8_t *s = src;
    if (d < s) {
        while (n--)
            *d++ = *s++;
    } else {
        d += n;
        s += n;
        while (n--)
            *--d = *--s;
    }
    return dst;
}

void *memset(void *dst, int c, size_t n)
{
    uint8_t *d = dst;
    while (n--)
        *d++ = (uint8_t)c;
    return dst;
}

size_t strlen(const char *s)
{
    size_t n = 0;
    while (s[n])
        n++;
    return n;
}

int strcmp(const char *a, const char *b)
{
    while (*a && *a == *b) {
        a++;
        b++;
    }
    return (unsigned char)*a - (unsigned char)*b;
}

int strncmp(const char *a, const char *b, size_t n)
{
    while (n && *a && *a == *b) {
        a++;
        b++;
        n--;
    }
    return n ? (unsigned char)*a - (unsigned char)*b : 0;
}

char *strncpy(char *dst, const char *src, size_t n)
{
    char *ret = dst;
    while (n && *src) {
        *dst++ = *src++;
        n--;
    }
    while (n--)
        *dst++ = '\0';
    return ret;
}

char *strchr(const char *s, int c)
{
    while (*s) {
        if (*s == (char)c)
            return (char *)s;
        s++;
    }
    return c == 0 ? (char *)s : NULL;
}

char *strstr(const char *haystack, const char *needle)
{
    size_t nlen = strlen(needle);
    if (nlen == 0)
        return (char *)haystack;
    for (; *haystack; haystack++) {
        if (strncmp(haystack, needle, nlen) == 0)
            return (char *)haystack;
    }
    return NULL;
}

/* The last 32 KB of kernel messages, for 'dmesg'. */
static char g_klog[32768];
static size_t g_klog_pos;          /* total bytes ever written */

size_t klog_read(char *out, size_t n)
{
    size_t have = g_klog_pos < sizeof(g_klog) ? g_klog_pos : sizeof(g_klog);
    if (!n) return 0;
    if (have > n - 1) have = n - 1;
    size_t start = g_klog_pos - have;
    for (size_t i = 0; i < have; i++) out[i] = g_klog[(start + i) % sizeof(g_klog)];
    out[have] = 0;
    return have;
}

void terminal_puts(const char *s)
{
    for (const char *p = s; *p; p++) g_klog[g_klog_pos++ % sizeof(g_klog)] = *p;
    while (*s) {
        if (*s == '\n') {
            outb(0x3F8, (uint8_t)'\r');
        }
        outb(0x3F8, (uint8_t)*s++);
    }
}

void terminal_printf(const char *fmt, ...)
{
    char buf[512];
    va_list ap;
    va_start(ap, fmt);
    kvsnprintf(buf, sizeof(buf), fmt, ap);
    va_end(ap);
    terminal_puts(buf);
}

static void serial_init_port(uint16_t port)
{
    outb(port + 1, 0x00);
    outb(port + 3, 0x80);
    outb(port + 0, 0x01);
    outb(port + 1, 0x00);
    outb(port + 3, 0x03);
    outb(port + 2, 0xC7);
    outb(port + 4, 0x0B);
}

void terminal_init(void)
{
    serial_init_port(0x3F8); /* COM1: QEMU monitor/debug console */
    serial_init_port(0x2F8); /* COM2: host microphone/STT bridge */
}

/*
 * A UART that is not there reads back 0xFF from every register, which looks
 * like "data ready" forever. The desktop loop drains the voice bridge port
 * (COM2) with `while (poll)`, so on a machine without COM2 that loop never
 * returned and the desktop never got to draw. Probe each port once with the
 * scratch register and treat a missing port as permanently empty.
 */
static int serial_port_present(uint16_t port)
{
    static int probed[2], present[2];
    int idx = (port == 0x3F8) ? 0 : 1;

    if (!probed[idx]) {
        outb(port + 7, 0xA5);
        int ok = inb(port + 7) == 0xA5;
        outb(port + 7, 0x5A);
        ok = ok && inb(port + 7) == 0x5A;
        present[idx] = ok;
        probed[idx] = 1;
    }
    return present[idx];
}

static int serial_received_port(uint16_t port)
{
    if (!serial_port_present(port))
        return 0;
    uint8_t lsr = inb(port + 5);
    return lsr != 0xFF && (lsr & 1);
}

static char terminal_getchar(void)
{
    while (!serial_received_port(0x3F8))
        __asm__ volatile ("pause");
    return (char)inb(0x3F8);
}

void terminal_readline(const char *prompt, char *buf, size_t max, int echo)
{
    size_t len = 0;

    if (max == 0)
        return;

    terminal_puts(prompt);
    for (;;) {
        char c = terminal_getchar();

        if (c == '\r' || c == '\n') {
            terminal_puts("\n");
            break;
        }

        if (c == '\b' || c == 0x7F) {
            if (len > 0) {
                len--;
                if (echo)
                    terminal_puts("\b \b");
            }
            continue;
        }

        if ((uint8_t)c < 0x20 || (uint8_t)c > 0x7E)
            continue;

        if (len + 1 < max) {
            buf[len++] = c;
            if (echo)
                terminal_printf("%c", c);
            else
                terminal_puts("*");
        }
    }

    buf[len] = '\0';
}

int terminal_poll_char(char *out)
{
    if (!serial_received_port(0x3F8))
        return 0;
    *out = (char)inb(0x3F8);
    return 1;
}

int voice_serial_poll_char(char *out)
{
    if (!serial_received_port(0x2F8))
        return 0;
    *out = (char)inb(0x2F8);
    return 1;
}

void voice_serial_puts(const char *s)
{
    if (!s)
        return;
    while (*s) {
        while ((inb(0x2F8 + 5) & 0x20) == 0)
            __asm__ volatile ("pause");
        outb(0x2F8, (uint8_t)*s++);
    }
}

/*
 * ============================================================================
 * Real IDT / PIC / PIT / interrupt dispatch
 * ============================================================================
 * Replaces what used to be four empty-stub functions. Without this, there
 * was no IDT at all — the CPU had nowhere to dispatch interrupts to, so
 * irq0_timer_handler() (which drives ai_scheduler_tick(), which is what
 * actually runs ai_brain_thread/speech_stt_thread/etc.) was never invoked
 * by real hardware. The scheduler logic itself was already correct
 * (kernel/ipc_sched_pmm.c) — nothing was driving it.
 *
 * The 256 raw entry stubs (one tiny push+jmp per vector) live in
 * kernel/interrupts.S as isr_stub_table[256] — see that file for why a
 * generated table is lower-risk here than hand-writing 256 stubs, and for
 * the exact stack layout interrupt_dispatch() below relies on.
 *
 * No TSS/IST is set up: every interrupt taken while already in ring 0
 * (true for this whole kernel right now — there is no ring-3/user mode
 * yet) keeps using whatever stack was already active, which is standard
 * and safe. A double-fault or NMI taken on a *corrupted* stack wouldn't
 * have a known-good IST stack to fall back to — acceptable for now since
 * nothing creates ring-3 processes yet, but worth flagging as a future
 * hardening item once user-mode execution exists.
 */

#define IDT_ENTRIES   256
#define PIC1_CMD      0x20
#define PIC1_DATA     0x21
#define PIC2_CMD      0xA0
#define PIC2_DATA     0xA1
#define PIT_CHANNEL0  0x40
#define PIT_COMMAND   0x43
#define PIT_BASE_HZ   1193182u

typedef struct __attribute__((packed)) {
    uint16_t offset_low;
    uint16_t selector;
    uint8_t  ist;
    uint8_t  type_attr;
    uint16_t offset_mid;
    uint32_t offset_high;
    uint32_t reserved;
} idt_entry_t;

typedef struct __attribute__((packed)) {
    uint16_t limit;
    uint64_t base;
} idtr_t;

extern uint64_t isr_stub_table[IDT_ENTRIES];

static idt_entry_t            g_idt[IDT_ENTRIES];
static void (*g_irq_handlers[IDT_ENTRIES])(void);
static uint8_t                g_pic_master_offset = 0x20;
static uint8_t                g_pic_slave_offset  = 0x28;

static void idt_set_gate(int vector, uint64_t handler_addr)
{
    g_idt[vector].offset_low  = (uint16_t)(handler_addr & 0xFFFF);
    g_idt[vector].selector    = 0x08;   /* kernel 64-bit code segment, see gdt64 in multiboot2.asm */
    g_idt[vector].ist         = 0;
    g_idt[vector].type_attr   = 0x8E;   /* present | DPL=0 | 64-bit interrupt gate */
    g_idt[vector].offset_mid  = (uint16_t)((handler_addr >> 16) & 0xFFFF);
    g_idt[vector].offset_high = (uint32_t)(handler_addr >> 32);
    g_idt[vector].reserved    = 0;
}

void idt_init(void)
{
    for (int v = 0; v < IDT_ENTRIES; v++) {
        idt_set_gate(v, isr_stub_table[v]);
        g_irq_handlers[v] = NULL;
    }

    static idtr_t idtr;
    idtr.limit = (uint16_t)(sizeof(g_idt) - 1);
    idtr.base  = (uint64_t)&g_idt[0];
    __asm__ volatile ("lidt %0" :: "m"(idtr));

    terminal_puts("[IDT] 256-entry IDT loaded\n");
}

void idt_set_handler(uint8_t vector, void (*handler)(void))
{
    g_irq_handlers[vector] = handler;
}

void pic_remap(uint8_t master_offset, uint8_t slave_offset)
{
    g_pic_master_offset = master_offset;
    g_pic_slave_offset  = slave_offset;

    uint8_t mask1 = inb(PIC1_DATA);
    uint8_t mask2 = inb(PIC2_DATA);

    outb(PIC1_CMD, 0x11);   /* ICW1: start init sequence, expect ICW4    */
    outb(PIC2_CMD, 0x11);
    outb(PIC1_DATA, master_offset);   /* ICW2: vector offset              */
    outb(PIC2_DATA, slave_offset);
    outb(PIC1_DATA, 0x04);  /* ICW3: master has slave on IRQ2 (0000_0100) */
    outb(PIC2_DATA, 0x02);  /* ICW3: slave's identity is IRQ2 (0000_0010) */
    outb(PIC1_DATA, 0x01);  /* ICW4: 8086 mode                            */
    outb(PIC2_DATA, 0x01);

    outb(PIC1_DATA, mask1); /* restore whatever mask was set before remap */
    outb(PIC2_DATA, mask2);

    terminal_printf("[PIC] Remapped: master=0x%02x slave=0x%02x\n",
        master_offset, slave_offset);
}

void pit_set_frequency(uint32_t hz)
{
    if (hz == 0) hz = 100;
    uint32_t divisor = PIT_BASE_HZ / hz;
    if (divisor == 0) divisor = 1;
    if (divisor > 0xFFFF) divisor = 0xFFFF;

    outb(PIT_COMMAND, 0x36);  /* channel 0, lobyte/hibyte, mode 3 (square wave) */
    outb(PIT_CHANNEL0, (uint8_t)(divisor & 0xFF));
    outb(PIT_CHANNEL0, (uint8_t)((divisor >> 8) & 0xFF));

    terminal_printf("[PIT] Programmed to %u Hz (divisor %u)\n", hz, divisor);
}

void sti(void) { __asm__ volatile ("sti"); }
void cli(void) { __asm__ volatile ("cli"); }

static const char *exception_name(uint64_t vector)
{
    switch (vector) {
    case 0:  return "#DE Divide Error";
    case 1:  return "#DB Debug";
    case 2:  return "NMI";
    case 3:  return "#BP Breakpoint";
    case 4:  return "#OF Overflow";
    case 5:  return "#BR Bound Range Exceeded";
    case 6:  return "#UD Invalid Opcode";
    case 7:  return "#NM Device Not Available";
    case 8:  return "#DF Double Fault";
    case 10: return "#TS Invalid TSS";
    case 11: return "#NP Segment Not Present";
    case 12: return "#SS Stack Fault";
    case 13: return "#GP General Protection Fault";
    case 14: return "#PF Page Fault";
    case 16: return "#MF x87 FP Exception";
    case 17: return "#AC Alignment Check";
    case 18: return "#MC Machine Check";
    case 19: return "#XM SIMD FP Exception";
    default: return "Unknown Exception";
    }
}

/*
 * Called from the common assembly trampoline (kernel/interrupts.S) for
 * every one of the 256 vectors. See that file's header comment for the
 * exact register-save convention this relies on.
 */
/* Interrupts received per PIC line (0-15), for the device manager. */
static uint64_t g_irq_counts[16];

uint64_t irq_count(int irq_line)
{
    return (irq_line >= 0 && irq_line < 16) ? g_irq_counts[irq_line] : 0;
}

static void interrupt_dispatch_inner(uint64_t vector, uint64_t error_code, uint64_t *frame, const void *fpu);
int linux_interrupt_signal(uint64_t vector, uint64_t error_code, uint64_t cr2, uint64_t *frame, const void *fx);   /* kernel/linux.c */

/*
 * Every interrupt AND exception preserves the interrupted code's FPU/SSE
 * state. It used to be saved only for hardware interrupts, after the
 * exception path had already returned: a page fault (the first touch of a
 * new heap page, all the time in big programs) ran the memory manager -
 * compiled C that zeroes frames with SSE - and handed the program back
 * with its vector registers changed. glibc's memcpy/memset keep data in
 * those registers, so heap blocks were silently overwritten with zeros
 * (vim and python3 crashed in malloc). Nothing here may touch SSE before
 * the fxsave, hence general-regs-only. The buffer lives on the interrupted
 * process's own stack, so it also survives a process switch made inside
 * the handler.
 */
__attribute__((target("general-regs-only")))
void interrupt_dispatch(uint64_t vector, uint64_t error_code, uint64_t *frame)
{
    /* fxsave needs a 16-byte aligned buffer; the stub does not promise the
     * C ABI's alignment, so align by hand */
    uint8_t fpu_raw[512 + 16];
    uint8_t *fpu_state = (uint8_t *)(((uintptr_t)fpu_raw + 15) & ~(uintptr_t)15);
    __asm__ volatile ("fxsave (%0)" : : "r"(fpu_state) : "memory");
    interrupt_dispatch_inner(vector, error_code, frame, fpu_state);
    __asm__ volatile ("fxrstor (%0)" : : "r"(fpu_state) : "memory");
}

static void interrupt_dispatch_inner(uint64_t vector, uint64_t error_code, uint64_t *frame, const void *fpu)
{
    if (vector < 0x20) {
        /*
         * CPU exception. Three outcomes:
         *   1. A page fault the memory manager can satisfy (first touch of a
         *      demand-paged page, or a page that was swapped out): fix it and
         *      retry the instruction. The process never notices.
         *   2. A fault caused by an ordinary process: terminate that process
         *      and keep the system running.
         *   3. A fault in the kernel / desktop itself: nothing safe can be
         *      done, so report and halt.
         */
        uint64_t rip = frame ? frame[17] : 0;
        uint64_t cr2 = 0;
        if (vector == 14)
            __asm__ volatile ("mov %%cr2, %0" : "=r"(cr2));

        int vm_result = VM_FAULT_BAD_ADDRESS;
        if (vector == 14) {
            vm_result = vm_handle_fault(proc_current_space(), cr2, error_code);
            if (vm_result == 0)
                return;
            /* No memory for a program's page: the caches give some back,
             * or the biggest program ends, and this one tries again. Only
             * for a fault in user mode: in the kernel (a system call
             * copying to the program) a cache may be in use right now. */
            if (vm_result == VM_FAULT_NO_MEMORY && frame && (frame[18] & 3) == 3 &&
                !proc_current_is_system() && linux_out_of_memory())
                return;
        }

        /* a Linux program with a handler for this signal (SIGSEGV, SIGFPE ...): it runs it */
        if (!proc_current_is_system() && linux_interrupt_signal(vector, error_code, cr2, frame, fpu))
            return;

        if (!proc_current_is_system()) {
            char reason[96];
            const char *what = exception_name(vector);
            if (vector == 14) {
                what = vm_result == VM_FAULT_READ_ONLY  ? "wrote to read-only memory"
                     : vm_result == VM_FAULT_NO_EXECUTE ? "executed non-executable memory"
                     : vm_result == VM_FAULT_NO_MEMORY  ? "ran out of memory"
                     : "accessed memory it does not own";
                snprintf(reason, sizeof(reason), "%s (PID %u) terminated: %s at 0x%llx",
                         proc_current_name(), kthread_current_pid(), what,
                         (unsigned long long)cr2);
                terminal_printf("[FAULT] faulting instruction at 0x%llx\n", (unsigned long long)rip);
                /* The dump below reads the program's memory. It reads only
                 * pages already in memory, and a fault during it (which
                 * would report itself, dump again and fault again) skips
                 * the dump instead. */
                static int dumping;
                if (frame && !dumping) {
                    dumping = 1;
                    /* frame: r15 r14 r13 r12 r11 r10 r9 r8 rdi rsi rbp rdx rcx rbx rax vec err rip cs rfl rsp ss */
                    terminal_printf("[FAULT] rax=%llx rbx=%llx rcx=%llx rdx=%llx rsi=%llx rdi=%llx rbp=%llx rsp=%llx\n",
                        (unsigned long long)frame[14], (unsigned long long)frame[13], (unsigned long long)frame[12],
                        (unsigned long long)frame[11], (unsigned long long)frame[9], (unsigned long long)frame[8],
                        (unsigned long long)frame[10], (unsigned long long)frame[20]);
                    terminal_printf("[FAULT] r8=%llx r9=%llx r12=%llx r13=%llx r14=%llx r15=%llx\n",
                        (unsigned long long)frame[7], (unsigned long long)frame[6], (unsigned long long)frame[3],
                        (unsigned long long)frame[2], (unsigned long long)frame[1], (unsigned long long)frame[0]);
                    /* memory around the registers that hold user pointers */
                    for (int r = 0; r < 3; r++) {
                        uint64_t a = (r == 0 ? frame[11] : r == 1 ? frame[9] : frame[7]) & ~7ULL;   /* rdx, rsi, r8 */
                        if (a < 0x10000 || !vm_user_resident(proc_current_space(), a - 32, 96)) continue;
                        const uint64_t *m = (const uint64_t *)(a - 32);
                        terminal_printf("[FAULT] mem %s-32:", r == 0 ? "rdx" : r == 1 ? "rsi" : "r8");
                        for (int i = 0; i < 12; i++) terminal_printf(" %llx", (unsigned long long)m[i]);
                        terminal_puts("\n");
                    }
                    /* return addresses on the user stack, for a backtrace */
                    uint64_t usp = frame[20];
                    if (vm_user_resident(proc_current_space(), usp, 8 * 48)) {
                        const uint64_t *st = (const uint64_t *)usp;
                        terminal_puts("[FAULT] stack:");
                        for (int i = 0; i < 48; i++)
                            if ((st[i] >> 40) == 0x7f || (st[i] >> 40) == 0x55) terminal_printf(" %llx", (unsigned long long)st[i]);
                        terminal_puts("\n");
                    }
                }
                dumping = 0;            /* also after a nested fault: the next crash is dumped again */
            } else {
                snprintf(reason, sizeof(reason), "%s (PID %u) terminated: %s at 0x%llx",
                         proc_current_name(), kthread_current_pid(), what,
                         (unsigned long long)rip);
            }
            proc_fault_exit(reason);    /* never returns */
        }

        terminal_printf("\n[PANIC] CPU exception %llu: %s (error_code=0x%llx, rip=0x%llx",
            (unsigned long long)vector, exception_name(vector),
            (unsigned long long)error_code, (unsigned long long)rip);
        if (vector == 14)
            terminal_printf(", faulting address=0x%llx", (unsigned long long)cr2);
        terminal_puts(")\n[PANIC] System halted.\n");

        cli();
        for (;;) { __asm__ volatile ("hlt"); }
    }

    /* IRQ range: dispatch to whatever idt_set_handler() registered, then
     * always send EOI — even if nothing was registered for this line —
     * so an unhandled IRQ doesn't leave the PIC thinking it's still busy
     * and stop delivering further interrupts on that line. */
    /*
     * Acknowledge the PIC *before* running the handler. The timer handler
     * may switch to another process and not return here for a long time; if
     * the EOI waited until after it, no further timer interrupts would be
     * delivered and the new process could never be preempted. Interrupts
     * stay disabled until iretq, so acknowledging early cannot nest.
     */
    if (vector >= g_pic_master_offset && vector < (uint32_t)g_pic_master_offset + 8) {
        outb(PIC1_CMD, 0x20);
    } else if (vector >= g_pic_slave_offset && vector < (uint32_t)g_pic_slave_offset + 8) {
        outb(PIC1_CMD, 0x20);   /* cascade: ack master too */
        outb(PIC2_CMD, 0x20);
    }

    /* (FPU/SSE state: saved by interrupt_dispatch around all of this) */
    if (vector >= 0x20 && vector < 0x30)
        g_irq_counts[vector - 0x20]++;

    if (g_irq_handlers[vector])
        g_irq_handlers[vector]();

    /* back into a Linux program that never makes system calls: a signal
     * waiting for it runs its handler now */
    if (vector == g_pic_master_offset && frame && (frame[18] & 3) == 3)
        linux_interrupt_signal(vector, 0, 0, frame, fpu);
}

/*
 * IRQ0 timer handler — 100 Hz tick from PIT.
 *
 * This only advances the clock. It used to also call desktop_system_render()
 * every second tick, i.e. redraw the entire desktop from inside the interrupt
 * while the main loop was in the middle of drawing the same frame. A frame
 * takes longer than 20 ms to draw, so the interrupt-driven redraw kept
 * restarting on top of the unfinished one: the screen never showed a complete
 * frame and the main loop was starved. Rendering now happens only in
 * kernel_desktop_loop().
 */
void irq0_timer_handler(void)
{
    ai_scheduler_tick();        /* advances g_kstate.uptime_ticks */
}

/*
 * PS/2 keyboard, Scan Code Set 1 (the default set on every PC since the
 * original 8042 controller; QEMU and real hardware both speak this).
 * Translates make/break codes into WM key events via input_key_press()/
 * input_key_release() — previously this handler was a completely empty
 * `{}`, so keyboard input never reached the desktop at all; drivers/input.c
 * only ever drove the PS/2 *mouse* (polled, not interrupt-driven).
 *
 * Extended (0xE0-prefixed) codes are tracked across calls since the prefix
 * and the actual code arrive as separate IRQs.
 */
static int kbd_shift = 0, kbd_ctrl = 0, kbd_alt = 0, kbd_caps = 0, kbd_super = 0;

/* Modifier keys held right now (KMOD_*), for code that needs them outside a
 * key event, e.g. Shift+click. */
int input_current_mods(void);
static int kbd_extended_prefix = 0;

/* Scan Code Set 1 -> ASCII, unshifted (US QWERTY). 0 = no printable char. */
static const char sc1_to_ascii[128] = {
    0,  27, '1','2','3','4','5','6','7','8','9','0','-','=','\b','\t',
    'q','w','e','r','t','y','u','i','o','p','[',']','\n',0,
    'a','s','d','f','g','h','j','k','l',';','\'','`',0,'\\',
    'z','x','c','v','b','n','m',',','.','/',0,'*',0,' ',0,
    0,0,0,0,0,0,0,0,0,0,              /* 0x3B-0x44: F1-F10 */
    0,0,                              /* 0x45 Num Lock, 0x46 Scroll Lock */
    '7','8','9','-','4','5','6','+','1','2','3','0','.',   /* 0x47-0x53: keypad */
    0,0,0,0,0,0,0,0,0,0,0,0,0,0,0,0,0
};
static const char sc1_to_ascii_shift[128] = {
    0,  27, '!','@','#','$','%','^','&','*','(',')','_','+','\b','\t',
    'Q','W','E','R','T','Y','U','I','O','P','{','}','\n',0,
    'A','S','D','F','G','H','J','K','L',':','"','~',0,'|',
    'Z','X','C','V','B','N','M','<','>','?',0,'*',0,' ',0,
    0,0,0,0,0,0,0,0,0,0,              /* 0x3B-0x44: F1-F10 */
    0,0,                              /* 0x45 Num Lock, 0x46 Scroll Lock */
    '7','8','9','-','4','5','6','+','1','2','3','0','.',   /* 0x47-0x53: keypad */
    0,0,0,0,0,0,0,0,0,0,0,0,0,0,0,0,0
};

/*
 * Keyboard layouts. The two tables above are US QWERTY; every other layout is
 * a short list of the keys that differ from it, applied on top. Only keys that
 * produce a plain ASCII character are remapped: accented and dead keys need
 * the compose handling the input stack does not have yet, so a layout that
 * normally puts one there keeps the US character instead of producing nothing.
 */
typedef struct { uint8_t sc; char plain, shifted; } kbd_override_t;

/* UK: 2 -> ", 3 -> GBP (kept as #), ' -> @, # key, backslash/pipe swap. */
static const kbd_override_t kbd_uk[] = {
    { 0x03, '2', '"' }, { 0x04, '3', '#' }, { 0x28, '\'', '@' },
    { 0x2B, '#', '~' }, { 0x56, '\\', '|' },
};
/* German QWERTZ: y/z swapped, punctuation moved, umlauts fall back to US. */
static const kbd_override_t kbd_de[] = {
    { 0x15, 'z', 'Z' }, { 0x2C, 'y', 'Y' },
    { 0x03, '2', '"' }, { 0x07, '6', '&' }, { 0x08, '7', '/' },
    { 0x09, '8', '(' }, { 0x0A, '9', ')' }, { 0x0B, '0', '=' },
    { 0x0C, '-', '_' }, { 0x35, '-', '_' }, { 0x34, '.', ':' },
    { 0x33, ',', ';' }, { 0x2B, '#', '\'' }, { 0x56, '<', '>' },
};
/* French AZERTY: a/q and z/w swapped, m moved, digits need shift. */
static const kbd_override_t kbd_fr[] = {
    { 0x10, 'a', 'A' }, { 0x1E, 'q', 'Q' },
    { 0x11, 'z', 'Z' }, { 0x2C, 'w', 'W' },
    { 0x27, 'm', 'M' }, { 0x32, ',', '?' }, { 0x33, ';', '.' },
    { 0x34, ':', '/' }, { 0x35, '!', '!' },
    { 0x02, '&', '1' }, { 0x04, '"', '3' }, { 0x05, '\'', '4' },
    { 0x06, '(', '5' }, { 0x08, '-', '7' }, { 0x0A, '_', '9' },
    { 0x0D, '=', '+' }, { 0x56, '<', '>' },
};
/* Spanish: n-tilde and accents fall back to US; the rest moves. */
static const kbd_override_t kbd_es[] = {
    { 0x03, '2', '"' }, { 0x07, '6', '&' }, { 0x08, '7', '/' },
    { 0x09, '8', '(' }, { 0x0A, '9', ')' }, { 0x0B, '0', '=' },
    { 0x0C, '\'', '?' }, { 0x28, '\'', '"' }, { 0x2B, '#', '~' },
    { 0x33, ',', ';' }, { 0x34, '.', ':' }, { 0x35, '-', '_' },
    { 0x56, '<', '>' },
};

typedef struct {
    const char *id;                 /* stored in settings */
    const char *name;               /* shown in the installer and Settings */
    const kbd_override_t *over;
    int n;
} kbd_layout_def_t;

static const kbd_layout_def_t kbd_layouts[] = {
    { "us", "English (US)",     NULL,    0 },
    { "uk", "English (UK)",     kbd_uk,  (int)(sizeof(kbd_uk) / sizeof(kbd_uk[0])) },
    { "de", "German (QWERTZ)",  kbd_de,  (int)(sizeof(kbd_de) / sizeof(kbd_de[0])) },
    { "fr", "French (AZERTY)",  kbd_fr,  (int)(sizeof(kbd_fr) / sizeof(kbd_fr[0])) },
    { "es", "Spanish",          kbd_es,  (int)(sizeof(kbd_es) / sizeof(kbd_es[0])) },
};
#define KBD_LAYOUT_COUNT ((int)(sizeof(kbd_layouts) / sizeof(kbd_layouts[0])))

static int kbd_layout_id = 0;

int  kbd_layout_count(void) { return KBD_LAYOUT_COUNT; }
int  kbd_layout_get(void)   { return kbd_layout_id; }

const char *kbd_layout_name(int i)
{
    return (i >= 0 && i < KBD_LAYOUT_COUNT) ? kbd_layouts[i].name : "";
}

const char *kbd_layout_id_of(int i)
{
    return (i >= 0 && i < KBD_LAYOUT_COUNT) ? kbd_layouts[i].id : "us";
}

void kbd_layout_set(int i)
{
    if (i >= 0 && i < KBD_LAYOUT_COUNT) kbd_layout_id = i;
}

/* "de" -> its index, so a stored setting can be applied at boot. */
int kbd_layout_by_id(const char *id)
{
    if (!id || !id[0]) return 0;
    for (int i = 0; i < KBD_LAYOUT_COUNT; i++)
        if (!strcmp(kbd_layouts[i].id, id)) return i;
    return 0;
}

/* The character this scancode makes under the chosen layout. */
static char kbd_char(uint8_t sc, int shifted)
{
    const kbd_layout_def_t *l = &kbd_layouts[kbd_layout_id];
    for (int i = 0; i < l->n; i++)
        if (l->over[i].sc == sc) return shifted ? l->over[i].shifted : l->over[i].plain;
    return shifted ? sc1_to_ascii_shift[sc] : sc1_to_ascii[sc];
}

/* Non-printable key codes, matching the WM's expected uint32_t key space.
 * Printable keys are passed through as their ASCII value; these use a high
 * bit (0x100+) so they never collide with an ASCII byte. */
#define KEY_ESC        0x101
#define KEY_UP         0x102
#define KEY_DOWN       0x103
#define KEY_LEFT       0x104
#define KEY_RIGHT      0x105
#define KEY_DELETE     0x106
#define KEY_HOME       0x107
#define KEY_PGUP       0x109
#define KEY_PGDN       0x10A
#define KEY_END        0x108
#define KEY_F1         0x110  /* F1-F12 = 0x110..0x11B */
#define KEY_TAB        9      /* matches ASCII \t, already produced by sc1_to_ascii[0x0F] */
#define KEY_SUPER_TAP  0x120  /* Super pressed and released alone */

/*
 * IRQ1 (keyboard) and IRQ12 (mouse) share the 8042 output port. The handlers
 * only move raw bytes into a ring (drivers/input.c); decoding happens in
 * input_poll() on the main loop, so the keyboard IRQ can no longer swallow a
 * mouse byte (or the mouse poll a keyboard byte), and no UI code runs in
 * interrupt context.
 */
void irq1_keyboard_handler(void)
{
    ps2_irq_service();
    scheduler_wake_main();      /* handle the input now, not at the next tick */
}

void irq12_mouse_handler(void)
{
    ps2_irq_service();
    scheduler_wake_main();
}

static int kbd_super_used = 0;

/* Decode one keyboard scancode byte. Called from input_poll(). */
/* ==========================================================================
 * Key mapping (Control Panel > Keyboard > Key mapping, Terminal: keymap)
 *
 * Like Windows' Scancode Map: a key can be turned into another key or
 * switched off, for every app, before anything else sees it. Keys are
 * set-1 scan codes, 0x100 added for the E0-prefixed ones (USB keyboards are
 * translated to set 1 too, so one table serves both). Saved in
 * HKLM\System\Kryzen OS\Keyboard, value Remap: "from>to,..." in hex.
 * ========================================================================== */
static const struct { const char *name; uint16_t code; } kbd_keys[] = {
    { "Esc", 0x01 }, { "F1", 0x3B }, { "F2", 0x3C }, { "F3", 0x3D }, { "F4", 0x3E }, { "F5", 0x3F }, { "F6", 0x40 },
    { "F7", 0x41 }, { "F8", 0x42 }, { "F9", 0x43 }, { "F10", 0x44 }, { "F11", 0x57 }, { "F12", 0x58 },
    { "`", 0x29 }, { "1", 0x02 }, { "2", 0x03 }, { "3", 0x04 }, { "4", 0x05 }, { "5", 0x06 }, { "6", 0x07 },
    { "7", 0x08 }, { "8", 0x09 }, { "9", 0x0A }, { "0", 0x0B }, { "-", 0x0C }, { "=", 0x0D }, { "Backspace", 0x0E },
    { "Tab", 0x0F }, { "Q", 0x10 }, { "W", 0x11 }, { "E", 0x12 }, { "R", 0x13 }, { "T", 0x14 }, { "Y", 0x15 },
    { "U", 0x16 }, { "I", 0x17 }, { "O", 0x18 }, { "P", 0x19 }, { "[", 0x1A }, { "]", 0x1B }, { "\\", 0x2B },
    { "Caps Lock", 0x3A }, { "A", 0x1E }, { "S", 0x1F }, { "D", 0x20 }, { "F", 0x21 }, { "G", 0x22 }, { "H", 0x23 },
    { "J", 0x24 }, { "K", 0x25 }, { "L", 0x26 }, { ";", 0x27 }, { "'", 0x28 }, { "Enter", 0x1C },
    { "Left Shift", 0x2A }, { "Z", 0x2C }, { "X", 0x2D }, { "C", 0x2E }, { "V", 0x2F }, { "B", 0x30 }, { "N", 0x31 },
    { "M", 0x32 }, { ",", 0x33 }, { ".", 0x34 }, { "/", 0x35 }, { "Right Shift", 0x36 },
    { "Left Ctrl", 0x1D }, { "Left Win", 0x15B }, { "Left Alt", 0x38 }, { "Space", 0x39 }, { "Right Alt", 0x138 },
    { "Right Win", 0x15C }, { "Menu", 0x15D }, { "Right Ctrl", 0x11D },
    { "Insert", 0x152 }, { "Delete", 0x153 }, { "Home", 0x147 }, { "End", 0x14F }, { "Page Up", 0x149 },
    { "Page Down", 0x151 }, { "Up", 0x148 }, { "Down", 0x150 }, { "Left", 0x14B }, { "Right", 0x14D },
    { "Print Screen", 0x137 }, { "Scroll Lock", 0x46 }, { "Num Lock", 0x45 },
    { "Num /", 0x135 }, { "Num *", 0x37 }, { "Num -", 0x4A }, { "Num +", 0x4E }, { "Num Enter", 0x11C },
    { "Num 0", 0x52 }, { "Num 1", 0x4F }, { "Num 2", 0x50 }, { "Num 3", 0x51 }, { "Num 4", 0x4B },
    { "Num 5", 0x4C }, { "Num 6", 0x4D }, { "Num 7", 0x47 }, { "Num 8", 0x48 }, { "Num 9", 0x49 }, { "Num .", 0x53 },
};
#define KBD_KEY_COUNT ((int)(sizeof(kbd_keys) / sizeof(kbd_keys[0])))
#define KBD_REMAP_MAX 32
#define KBD_REMAP_REG "HKLM\\System\\Kryzen OS\\Keyboard"
static struct { uint16_t from, to; } kbd_remap[KBD_REMAP_MAX];     /* to 0: the key is off */
static int kbd_remap_n;
static volatile int kbd_capture = 0;          /* 1 waiting for a key, 2 got one */
static volatile uint16_t kbd_captured;
static int kbd_raw_e0, kbd_raw_e1;

int kbd_key_count(void) { return KBD_KEY_COUNT; }
const char *kbd_key_name(int i) { return i >= 0 && i < KBD_KEY_COUNT ? kbd_keys[i].name : ""; }
int kbd_key_code(int i) { return i >= 0 && i < KBD_KEY_COUNT ? kbd_keys[i].code : 0; }

const char *kbd_code_name(int code)
{
    static char other[16];
    if (!code) return "(off)";
    for (int i = 0; i < KBD_KEY_COUNT; i++) if (kbd_keys[i].code == code) return kbd_keys[i].name;
    snprintf(other, sizeof(other), "Key %s%02X", code & 0x100 ? "E0 " : "", code & 0x7F);
    return other;
}

/* By name (any case: "caps lock", "capslock", "lctrl" ...), "off", or a hex
 * scan code ("0x3a", "e0 5b"). 0 = off, -1 = unknown. */
int kbd_key_find(const char *name)
{
    char a[24], b[24];
    int n = 0;
    for (const char *c = name; *c && n < 23; c++) if (*c != ' ' && *c != '_') a[n++] = (char)(*c >= 'A' && *c <= 'Z' ? *c + 32 : *c);
    a[n] = 0;
    if (!strcmp(a, "off") || !strcmp(a, "none") || !strcmp(a, "disable") || !strcmp(a, "disabled")) return 0;
    static const char *const alias[][2] = {
        { "ctrl", "leftctrl" }, { "lctrl", "leftctrl" }, { "rctrl", "rightctrl" }, { "control", "leftctrl" },
        { "shift", "leftshift" }, { "lshift", "leftshift" }, { "rshift", "rightshift" }, { "alt", "leftalt" },
        { "lalt", "leftalt" }, { "ralt", "rightalt" }, { "altgr", "rightalt" }, { "win", "leftwin" }, { "super", "leftwin" },
        { "lwin", "leftwin" }, { "rwin", "rightwin" }, { "escape", "esc" }, { "caps", "capslock" }, { "return", "enter" },
        { "del", "delete" }, { "ins", "insert" }, { "pgup", "pageup" }, { "pgdn", "pagedown" }, { "prtsc", "printscreen" },
        { "backquote", "`" }, { "grave", "`" }, { "spacebar", "space" }, { "apps", "menu" },
    };
    for (size_t i = 0; i < sizeof(alias) / sizeof(alias[0]); i++) if (!strcmp(a, alias[i][0])) { snprintf(a, sizeof(a), "%s", alias[i][1]); break; }
    for (int i = 0; i < KBD_KEY_COUNT; i++) {
        int m = 0;
        for (const char *c = kbd_keys[i].name; *c && m < 23; c++) if (*c != ' ') b[m++] = (char)(*c >= 'A' && *c <= 'Z' ? *c + 32 : *c);
        b[m] = 0;
        if (!strcmp(a, b)) return kbd_keys[i].code;
    }
    int e0 = 0, v = 0, digits = 0;
    const char *c = a;
    if (!strncmp(c, "e0", 2) && c[2]) { e0 = 1; c += 2; }
    if (!strncmp(c, "0x", 2)) c += 2;
    for (; *c; c++, digits++) {
        int d = *c >= '0' && *c <= '9' ? *c - '0' : *c >= 'a' && *c <= 'f' ? *c - 'a' + 10 : -1;
        if (d < 0) return -1;
        v = v * 16 + d;
    }
    if (!digits || v < 1 || v > 0x7F) return -1;
    return v | (e0 ? 0x100 : 0);
}

int kbd_remap_count(void) { return kbd_remap_n; }
int kbd_remap_get(int i, int *from, int *to)
{
    if (i < 0 || i >= kbd_remap_n) return -1;
    *from = kbd_remap[i].from;
    *to = kbd_remap[i].to;
    return 0;
}

static void kbd_remap_save(void)
{
    char v[KBD_REMAP_MAX * 10 + 1];
    size_t o = 0;
    v[0] = 0;
    for (int i = 0; i < kbd_remap_n && o + 12 < sizeof(v); i++)
        o += (size_t)snprintf(v + o, sizeof(v) - o, "%s%x>%x", i ? "," : "", kbd_remap[i].from, kbd_remap[i].to);
    reg_open_key(KBD_REMAP_REG, 1);
    reg_set_sz(KBD_REMAP_REG, "Remap", v);
    reg_flush_checked();
}

void kbd_remap_load(void)
{
    char v[KBD_REMAP_MAX * 10 + 1];
    kbd_remap_n = 0;
    if (reg_get_text(KBD_REMAP_REG, "Remap", v, sizeof(v)) != 0) return;
    for (const char *c = v; *c && kbd_remap_n < KBD_REMAP_MAX; ) {
        int from = 0, to = 0;
        while (*c && *c != '>') { int d = *c >= 'a' ? *c - 'a' + 10 : *c - '0'; from = from * 16 + d; c++; }
        if (*c == '>') c++;
        while (*c && *c != ',') { int d = *c >= 'a' ? *c - 'a' + 10 : *c - '0'; to = to * 16 + d; c++; }
        if (*c == ',') c++;
        if (from > 0 && from < 0x200 && to >= 0 && to < 0x200 && from != to) {
            kbd_remap[kbd_remap_n].from = (uint16_t)from;
            kbd_remap[kbd_remap_n].to = (uint16_t)to;
            kbd_remap_n++;
        }
    }
}

/* to = 0 switches `from` off; to == from removes the mapping. 0, -1 full. */
int kbd_remap_set(int from, int to)
{
    if (from <= 0 || from >= 0x200 || to < 0 || to >= 0x200) return -1;
    for (int i = 0; i < kbd_remap_n; i++) {
        if (kbd_remap[i].from != from) continue;
        if (to == from) { kbd_remap[i] = kbd_remap[--kbd_remap_n]; }
        else kbd_remap[i].to = (uint16_t)to;
        kbd_remap_save();
        return 0;
    }
    if (to == from) return 0;
    if (kbd_remap_n >= KBD_REMAP_MAX) return -1;
    kbd_remap[kbd_remap_n].from = (uint16_t)from;
    kbd_remap[kbd_remap_n].to = (uint16_t)to;
    kbd_remap_n++;
    kbd_remap_save();
    return 0;
}

void kbd_remap_clear(void) { kbd_remap_n = 0; kbd_remap_save(); }

/* "Press a key": the next key pressed is recorded instead of typed. */
void kbd_capture_start(void) { kbd_captured = 0; kbd_capture = 1; }
void kbd_capture_cancel(void) { kbd_capture = 0; }
int  kbd_capture_result(void) { if (kbd_capture != 2) return -1; kbd_capture = 0; return kbd_captured; }
int  kbd_capturing(void) { return kbd_capture == 1; }

static void kbd_decode_scancode(uint8_t code);

void kbd_handle_scancode(uint8_t code)
{
    if (kbd_raw_e1) { kbd_raw_e1--; kbd_decode_scancode(code); return; }     /* Pause: passed on as it is */
    if (code == 0xE1) { kbd_raw_e1 = 5; kbd_decode_scancode(code); return; }
    if (code == 0xE0) { kbd_raw_e0 = 1; return; }
    int key = (code & 0x7F) | (kbd_raw_e0 ? 0x100 : 0), brk = code & 0x80;
    kbd_raw_e0 = 0;
    if (key == 0x12A || key == 0x136) { kbd_decode_scancode(0xE0); kbd_decode_scancode(code); return; }  /* Print Screen's fake shift */
    if (kbd_capture) {                          /* Control Panel is waiting for a key */
        if (!brk && kbd_capture == 1) { kbd_captured = (uint16_t)key; kbd_capture = 2; }
        return;
    }
    for (int i = 0; i < kbd_remap_n; i++)
        if (kbd_remap[i].from == key) {
            key = kbd_remap[i].to;
            if (!key) return;                   /* switched off */
            break;
        }
    if (key & 0x100) kbd_decode_scancode(0xE0);
    kbd_decode_scancode((uint8_t)((key & 0x7F) | brk));
}

static void kbd_decode_scancode(uint8_t code)
{
    if (code == 0xE0) {
        kbd_extended_prefix = 1;
        return;
    }

    int is_break = (code & 0x80) != 0;
    uint8_t sc = code & 0x7F;
    int extended = kbd_extended_prefix;
    kbd_extended_prefix = 0;

    /* Print Screen sends a fake shift (E0 2A / E0 AA) around E0 37: ignore it. */
    if (extended && (sc == 0x2A || sc == 0x36)) return;
    /* Modifier tracking (make = pressed, break = released) */
    if (sc == 0x2A || sc == 0x36) { kbd_shift = !is_break; return; }     /* L/R shift */
    if (sc == 0x1D) { kbd_ctrl  = !is_break; return; }                   /* ctrl (also E0-prefixed for R-ctrl; treated the same) */
    if (sc == 0x38) { kbd_alt   = !is_break; return; }                   /* alt (also E0-prefixed for R-alt) */
    if (sc == 0x3A) { if (!is_break) kbd_caps = !kbd_caps; return; }     /* caps lock toggles on make only */
    if (extended && (sc == 0x5B || sc == 0x5C)) {                          /* L/R Windows key */
        /* Tapping Super on its own opens the Start menu (sent on release,
         * and only if no other key was pressed while it was held). */
        if (!is_break) {
            kbd_super = 1;
            kbd_super_used = 0;
        } else {
            kbd_super = 0;
            if (!kbd_super_used)
                input_key_press(KEY_SUPER_TAP, 0);
        }
        return;
    }
    if (kbd_super && !is_break)
        kbd_super_used = 1;

    int mods = (kbd_shift ? KMOD_SHIFT : 0) | (kbd_ctrl ? KMOD_CTRL : 0) |
               (kbd_alt ? KMOD_ALT : 0) | (kbd_caps ? KMOD_CAPS : 0) |
               (kbd_super ? KMOD_SUPER : 0);

    uint32_t key = 0;

    if (extended) {
        switch (sc) {
        case 0x48: key = KEY_UP;     break;
        case 0x50: key = KEY_DOWN;   break;
        case 0x4B: key = KEY_LEFT;   break;
        case 0x4D: key = KEY_RIGHT;  break;
        case 0x53: key = KEY_DELETE; break;
        case 0x47: key = KEY_HOME;   break;
        case 0x4F: key = KEY_END;    break;
        case 0x49: key = KEY_PGUP;   break;
        case 0x51: key = KEY_PGDN;   break;
        case 0x52: key = 0x10C;      break;    /* Insert */
        case 0x37: key = 0x121;      break;    /* Print Screen */
        case 0x1C: key = '\n';      break;    /* keypad Enter */
        case 0x35: key = '/';        break;    /* keypad / */
        default: break;
        }
    } else if (sc == 0x01) {
        key = KEY_ESC;
    } else if (sc >= 0x3B && sc <= 0x44) {
        key = (uint32_t)(KEY_F1 + (sc - 0x3B)); /* F1..F10 */
    } else if (sc == 0x57 || sc == 0x58) {
        key = (uint32_t)(KEY_F1 + 10 + (sc - 0x57)); /* F11, F12 */
    } else if (sc < 128) {
        char base = kbd_char(sc, 0);
        int use_shift = kbd_shift ^ (kbd_caps && base >= 'a' && base <= 'z');
        char ch = kbd_char(sc, use_shift);
        if (ch != 0)
            key = (uint32_t)(unsigned char)ch;
    }

    if (key == 0)
        return;

    if (is_break) {
        input_key_release(key, mods);
    } else {
        input_key_press(key, mods);
        /* Also emit a text-input event for plain printable characters so
         * text fields (terminal, settings search box, etc.) don't have to
         * re-derive ASCII from raw key+mods themselves. */
        if (key < 0x100 && key >= 0x20 && !kbd_ctrl && !kbd_alt && !kbd_super)
            input_text_char((char)key);
        else if (key == '\b' || key == '\n' || key == '\t')
            input_text_char((char)key);
    }
}

void irq4_serial_handler(void)
{
    /* Voice bridge (the Python services, polling COM2) is read via polling in
     * voice_serial_poll_char(), which already works without an
     * interrupt-driven path. This handler's only job is to exist so the
     * IRQ line gets acknowledged (interrupt_dispatch() sends EOI
     * regardless of whether a handler is registered, but having an
     * explicit, documented handler here — rather than relying on that
     * implicit behaviour — makes the intent clear for anyone reading
     * interrupt_init() in kernel.c). */
}

void task_executor_run(const char *cmd)
{
    (void)cmd;
}

/* "Shut down" from the built-in assistant, the serial console or the speech
 * engine. It used to halt the CPU on the spot: unsynced files were lost and
 * the machine never powered off. Now it takes the same path as the Power
 * menu: save settings and files, notify the SSD, power off. */
void system_shutdown(void)
{
    desktop_system_shutdown();
}

/*
 * syscall_entry_stub() used to be defined here as an empty C function:
 *
 *     void syscall_entry_stub(void) {}
 *
 * syscall_init() in syscall.c writes this function's address into
 * MSR_LSTAR — that's the address the CPU jumps to on every single user
 * `syscall` instruction. An empty function compiles to a bare `ret`: with
 * no saved registers and nothing pushed, that `ret` pops whatever
 * garbage/user-controlled value happens to be on top of whatever stack the
 * CPU was already on (still the *user* stack pointer at this point — the
 * `syscall` instruction does not switch stacks by itself) and jumps to it.
 * That is an immediate crash (or, on real hardware with a malicious or
 * just slightly wrong stack, an exploitable jump) the first time any code
 * ever executes `syscall`.
 *
 * It was harmless only because syscall_init() is never actually called
 * anywhere in the current boot path — kernel.c's jarvis_kernel_main()
 * doesn't call it. The moment someone wires it in, this silently "builds
 * fine" stub becomes a guaranteed crash with no diagnostic.
 *
 * The real fix is a proper assembly trampoline, but that needs supporting
 * infrastructure this codebase doesn't have yet:
 *   1. MSR_STAR — kernel/user CS:SS selectors for SYSCALL/SYSRET, which
 *      needs a real GDT with the four selectors in the exact order
 *      SYSCALL/SYSRET require.
 *   2. swapgs + MSR_KERNEL_GS_BASE — so the trampoline can find a kernel
 *      stack without trusting the user's rsp. No per-CPU base is set up
 *      anywhere in this codebase.
 *   3. A per-CPU (or, for now, single-CPU-is-fine) kernel stack to switch
 *      onto before doing anything else, since `syscall` does NOT switch
 *      stacks for you — you're still running on whatever rsp the calling
 *      usermode code had, which the kernel must never trust.
 *   4. The trampoline itself: swapgs, switch to the kernel stack, push the
 *      registers the C ABI needs preserved + the user's rcx (return RIP)
 *      and r11 (saved RFLAGS) that SYSCALL stashes there, shuffle the
 *      incoming syscall-ABI argument registers (rdi,rsi,rdx,r10,r8,r9)
 *      into the SysV call-ABI registers syscall_handler() expects
 *      (rdi,rsi,rdx,rcx,r8,r9 + a6 on the stack — note rcx is reused for
 *      a different purpose in each convention, so the saved return RIP
 *      must come off rcx before this shuffle clobbers it), call
 *      syscall_handler(), restore rcx/r11, swapgs back, sysretq.
 *
 * Until 1–4 exist and have been validated against a real run (QEMU at
 * minimum — a wrong GDT selector or swapgs without a valid GS base is the
 * kind of bug that triple-faults with zero diagnostic output), do not
 * define syscall_entry_stub() and do not call syscall_init(). Leaving the
 * symbol undefined means the linker will refuse to build anything that
 * tries, which is the correct failure mode here — loud at link time, not
 * silent at runtime.
 */

int input_caps_lock(void)
{
    return kbd_caps;
}

int input_current_mods(void)
{
    return (kbd_shift ? KMOD_SHIFT : 0) | (kbd_ctrl ? KMOD_CTRL : 0) |
           (kbd_alt ? KMOD_ALT : 0) | (kbd_super ? KMOD_SUPER : 0);
}
