/*
 * PS/2 keyboard + mouse input (QEMU's default pair, and real 8042 hardware).
 *
 * Interrupt handlers only queue raw bytes; input_poll() decodes them on the
 * main loop and feeds the desktop.
 */

#include "../kernel/kernel.h"
#include "gpu.h"

#define PS2_DATA   0x60
#define PS2_STATUS 0x64
#define PS2_CMD    0x64

static int mouse_ready = 0;
static uint8_t mouse_packet[4];
static int mouse_packet_size = 3;     /* 4 with a wheel (IntelliMouse) */
static int mouse_packet_len = 0;
static int mouse_buttons = 0;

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

static int ps2_wait_input_empty(void)
{
    for (int i = 0; i < 100000; i++) {
        if ((inb(PS2_STATUS) & 0x02) == 0)
            return 1;
        cpu_relax();
    }
    return 0;
}

static int ps2_wait_output_full(void)
{
    for (int i = 0; i < 100000; i++) {
        if (inb(PS2_STATUS) & 0x01)
            return 1;
        cpu_relax();
    }
    return 0;
}

static void ps2_write_cmd(uint8_t cmd)
{
    if (ps2_wait_input_empty())
        outb(PS2_CMD, cmd);
}

static void ps2_write_data(uint8_t data)
{
    if (ps2_wait_input_empty())
        outb(PS2_DATA, data);
}

static uint8_t ps2_read_data(void)
{
    if (!ps2_wait_output_full())
        return 0;
    return inb(PS2_DATA);
}

/* Control Panel > Keyboard: how long a key is held before it repeats
 * (250-1000 ms) and how fast it then repeats (2-30 characters a second).
 * A PS/2 keyboard repeats by itself: it is sent the typematic byte (command
 * 0xF3: delay in bits 5-6, rate in bits 0-4). USB keyboards repeat in the
 * USB driver. Returns 0, or -1 when no PS/2 keyboard acknowledged it. */
void usb_kbd_set_repeat(int delay_ticks, int every_ticks);
int kbd_set_repeat(int delay_ms, int rate_cps)
{
    if (delay_ms < 250) delay_ms = 250;
    if (delay_ms > 1000) delay_ms = 1000;
    if (rate_cps < 2) rate_cps = 2;
    if (rate_cps > 30) rate_cps = 30;
    /* the PS/2 rate code closest to rate_cps: period = (8 + A) * 2^B * 4.17 ms */
    int best = 0, best_err = 1 << 30;
    for (int code = 0; code < 32; code++) {
        int a = code & 7, b = (code >> 3) & 3;
        int cps100 = 100000 * 100 / ((8 + a) * (1 << b) * 417);   /* x100 */
        int err = cps100 - rate_cps * 100;
        if (err < 0) err = -err;
        if (err < best_err) { best_err = err; best = code; }
    }
    uint8_t byte = (uint8_t)((((delay_ms + 125) / 250 - 1) & 3) << 5 | best);
    usb_kbd_set_repeat(delay_ms / 10, (100 + rate_cps / 2) / rate_cps);
    cli();                                  /* the IRQ handler would take the ACKs */
    ps2_write_data(0xF3);
    int ok = ps2_read_data() == 0xFA;
    if (ok) {
        ps2_write_data(byte);
        ok = ps2_read_data() == 0xFA;
    }
    sti();
    return ok ? 0 : -1;
}

static int ps2_mouse_write(uint8_t data)
{
    ps2_write_cmd(0xD4);
    ps2_write_data(data);
    return ps2_read_data() == 0xFA;
}

static void input_init_locked(void)
{
    ps2_write_cmd(0xA8);                    /* enable the mouse port          */
    ps2_write_cmd(0x20);                    /* read controller command byte   */
    uint8_t command_byte = ps2_read_data();
    command_byte |= 0x03;                   /* IRQ1 (keyboard) + IRQ12 (mouse) */
    command_byte &= (uint8_t)~0x20;         /* un-gate the mouse clock        */
    ps2_write_cmd(0x60);
    ps2_write_data(command_byte);

    if (!ps2_mouse_write(0xF6)) {
        mouse_ready = 0;
        terminal_puts("[INPUT] PS/2 mouse not responding; keyboard only\n");
        return;
    }
    /* IntelliMouse handshake: sample rates 200, 100, 80, then ask the ID.
     * ID 3 means the mouse now sends a 4th byte with the wheel movement. */
    if (ps2_mouse_write(0xF3) && ps2_mouse_write(200) && ps2_mouse_write(0xF3) && ps2_mouse_write(100) &&
        ps2_mouse_write(0xF3) && ps2_mouse_write(80) && ps2_mouse_write(0xF2)) {
        uint8_t id = ps2_read_data();
        if (id == 3 || id == 4) {
            mouse_packet_size = 4;
            terminal_puts("[INPUT] Mouse wheel found (IntelliMouse)\n");
        }
    }
    if (!ps2_mouse_write(0xF4)) {
        mouse_ready = 0;
        terminal_puts("[INPUT] PS/2 mouse not responding; keyboard only\n");
        return;
    }

    mouse_ready = 1;
    terminal_puts("[INPUT] PS/2 mouse ready\n");
}

void input_init(void)
{
    terminal_puts("[INPUT] Initialising PS/2 keyboard + mouse\n");

    /* Interrupts off while we talk to the controller: otherwise the IRQ
     * handlers would steal the ACK bytes this sequence is waiting for. */
    cli();
    input_init_locked();

    /* Unmask IRQ1 (keyboard), IRQ2 (cascade) on the master PIC and IRQ12
     * (mouse) on the slave. */
    outb(0x21, (uint8_t)(inb(0x21) & ~0x06));
    outb(0xA1, (uint8_t)(inb(0xA1) & ~0x10));
    sti();
}

/* ---- Raw byte ring: filled from IRQ1/IRQ12, drained by input_poll() ------ */
#define PS2_RING_SIZE 256
static volatile uint16_t ps2_ring[PS2_RING_SIZE];   /* bit 8 set = mouse byte */
static volatile uint32_t ps2_ring_head = 0;         /* written by producer    */
static volatile uint32_t ps2_ring_tail = 0;         /* written by consumer    */

/*
 * Pull every pending byte out of the 8042 and tag it with its source (status
 * bit 5 = "from the mouse port"). Runs with interrupts off: either inside an
 * IRQ handler or from input_poll() under cli().
 */
void ps2_irq_service(void)
{
    for (int reads = 0; reads < 32; reads++) {
        uint8_t status = inb(PS2_STATUS);
        if ((status & 0x01) == 0)
            return;

        uint16_t entry = inb(PS2_DATA);
        if (status & 0x20)
            entry |= 0x100;

        uint32_t next = (ps2_ring_head + 1) % PS2_RING_SIZE;
        if (next != ps2_ring_tail) {
            ps2_ring[ps2_ring_head] = entry;
            ps2_ring_head = next;
        }
    }
}

void ui_shell_mouse_wheel(int delta);

static void mouse_handle_byte(uint8_t data)
{
    /* Byte 0 of every packet has bit 3 set; use it to stay in sync. */
    if (mouse_packet_len == 0 && (data & 0x08) == 0)
        return;

    mouse_packet[mouse_packet_len++] = data;
    if (mouse_packet_len < mouse_packet_size)
        return;
    mouse_packet_len = 0;
    if (mouse_packet_size == 4) {
        int z = (int)(int8_t)(uint8_t)(mouse_packet[3] << 4) >> 4;      /* signed 4 bits */
        if (z) ui_shell_mouse_wheel(-z);                    /* IntelliMouse: negative = rolled away (up) */
    }

    if (mouse_packet[0] & 0xC0)     /* X/Y overflow: discard the packet */
        return;

    int dx = (int)mouse_packet[1] - ((mouse_packet[0] & 0x10) ? 256 : 0);
    int dy = (int)mouse_packet[2] - ((mouse_packet[0] & 0x20) ? 256 : 0);
    int buttons = mouse_packet[0] & 0x07;

    if (dx != 0 || dy != 0)
        ui_shell_move_cursor(dx, -dy);

    /* Press and release are reported separately so windows can be dragged.
     * (This used to send a click+release pair on press, which made dragging,
     * resizing and anything else that needs a held button impossible.) */
    static const int button_ids[3] = { 1, 2, 3 };  /* left, right, middle */
    for (int b = 0; b < 3; b++) {
        int mask = 1 << b;
        if ((buttons & mask) && !(mouse_buttons & mask))
            ui_shell_mouse_button(button_ids[b], 1);
        else if (!(buttons & mask) && (mouse_buttons & mask))
            ui_shell_mouse_button(button_ids[b], 0);
    }
    mouse_buttons = buttons;
}

/* ---- USB keyboards and pointers (drivers/usb.c) ----------------------------
 * The "usb-input" process files events here; input_poll() replays them on
 * the main loop: keys as PS/2 scancodes, pointers like the PS/2 mouse. */
typedef struct { uint8_t type; uint8_t code; int16_t dx, dy, wheel; uint8_t buttons; uint16_t ax, ay; } usb_ev_t;
#define USB_EV_RING 512
static usb_ev_t usb_ev[USB_EV_RING];
static volatile uint32_t usb_ev_head, usb_ev_tail;
static int usb_buttons;

static void usb_ev_push(const usb_ev_t *e)
{
    uint32_t next = (usb_ev_head + 1) % USB_EV_RING;
    if (next == usb_ev_tail) return;                        /* full: drop */
    usb_ev[usb_ev_head] = *e;
    __asm__ volatile ("" ::: "memory");
    usb_ev_head = next;
}

void input_usb_scancode(uint8_t code)
{
    usb_ev_t e = { 1, code, 0, 0, 0, 0, 0, 0 };
    usb_ev_push(&e);
}

void input_usb_pointer(int dx, int dy, int buttons, int wheel, int absolute, int ax, int ay)
{
    usb_ev_t e = { (uint8_t)(absolute ? 3 : 2), 0, (int16_t)dx, (int16_t)dy, (int16_t)wheel, (uint8_t)buttons,
                   (uint16_t)ax, (uint16_t)ay };
    usb_ev_push(&e);
}

void ui_shell_set_cursor(int x, int y);

static void usb_ev_replay(void)
{
    while (usb_ev_tail != usb_ev_head) {
        usb_ev_t e = usb_ev[usb_ev_tail];
        usb_ev_tail = (usb_ev_tail + 1) % USB_EV_RING;
        if (e.type == 1) { kbd_handle_scancode(e.code); continue; }
        if (e.type == 3) ui_shell_set_cursor((int)((uint32_t)e.ax * fb_get_width() / 32768),
                                             (int)((uint32_t)e.ay * fb_get_height() / 32768));
        else if (e.dx || e.dy) ui_shell_move_cursor(e.dx, e.dy);
        if (e.wheel) ui_shell_mouse_wheel(e.wheel);
        static const int ids[3] = { 1, 2, 3 };              /* left, right, middle */
        for (int b = 0; b < 3; b++) {
            int m = 1 << b;
            if ((e.buttons & m) && !(usb_buttons & m)) ui_shell_mouse_button(ids[b], 1);
            else if (!(e.buttons & m) && (usb_buttons & m)) ui_shell_mouse_button(ids[b], 0);
        }
        usb_buttons = e.buttons;
    }
}

void input_poll(void)
{
    usb_ev_replay();

    /* Catch anything whose IRQ is masked or was missed. */
    cli();
    ps2_irq_service();
    sti();

    while (ps2_ring_tail != ps2_ring_head) {
        uint16_t entry = ps2_ring[ps2_ring_tail];
        ps2_ring_tail = (ps2_ring_tail + 1) % PS2_RING_SIZE;

        if (entry & 0x100) {
            if (mouse_ready)
                mouse_handle_byte((uint8_t)entry);
        } else {
            kbd_handle_scancode((uint8_t)entry);
        }
    }
}
