/*
 * ============================================================================
 * JARVIS AI OS — Main Kernel  (kernel/kernel.c)
 * Language: C (C17)
 * Build:    see kernel/Makefile — this is a multi-file kernel (kernel.c,
 *           ipc_sched_pmm.c, vfs.c, syscall.c, platform.c, libc_stub.c,
 *           model_manifest.c, context_switch.S) linked with linker.ld.
 *           The previous single-file `gcc ... -o kernel.elf kernel.c` comment
 *           here was stale from before this became a multi-file kernel and
 *           didn't account for -mcmodel=kernel, linker.ld, or the asm file.
 *
 * This is the core of the AI-native operating system. Unlike a traditional
 * kernel, every subsystem here is designed to hand work off to the AI layer.
 * The scheduler is AI-priority-aware; the IPC bus passes intent messages;
 * the memory manager reserves a contiguous VRAM-adjacent pool for model weights.
 * ============================================================================
 */

#include "kernel.h"
#include "../wm/wm.h"
#include "../desktop/ui.h"
#include <stdio.h>
#include <string.h>

/* ---- Forward declarations ------------------------------------------------ */
static void ipc_dispatch(ipc_message_t *msg);
static void memory_init(void);
static void load_e820_from_bootloader(void);
static void interrupt_init(void);
static void device_init(void);
static void ai_core_init(void);
static void speech_daemon_init(void);
static void security_daemon_init(void);
static void first_boot_setup(void);
static void kernel_desktop_loop(void);
int kernel_voice_bridge_connected(void);
static void kernel_service_ipc(void);
static void kernel_service_console(void);
static void kernel_service_voice_serial(void);
static void kernel_handle_command(const char *cmd);
static void kernel_show_devices(void);
static int kernel_owner_control(const char *text);
static void kernel_controller_unavailable(void);
static void kernel_verify_models(void);

/* ---- Boot options ----------------------------------------------------------
 * boot/multiboot2.asm leaves the kernel command line, the firmware type and
 * the installer payload ranges in low memory. They are copied here once,
 * before the memory manager starts.
 *
 *   kryzen.mode=installer   live installer
 *   kryzen.mode=live        non-persistent live desktop
 *   kryzen.mode=safe        safe mode and recovery (default display mode, no
 *                           startup apps, no network, no AI services)
 *   kryzen.mode=tty         full-screen console instead of the desktop
 */
static char g_boot_cmdline[256];
static int  g_boot_mode = KBOOT_NORMAL;
static int  g_boot_uefi;
static int  g_boot_captured;
static struct { uint32_t start, end; } g_boot_payload[3];

int kernel_boot_option(const char *key, char *out, size_t n)
{
    size_t kl = strlen(key);
    if (out && n) out[0] = 0;
    for (const char *p = g_boot_cmdline; *p;) {
        while (*p == ' ') p++;
        const char *end = p;
        while (*end && *end != ' ') end++;
        if ((size_t)(end - p) >= kl && !strncmp(p, key, kl) && (p[kl] == '=' || p + kl == end)) {
            if (out && n) {
                const char *v = p[kl] == '=' ? p + kl + 1 : end;
                size_t l = (size_t)(end - v);
                if (l >= n) l = n - 1;
                memcpy(out, v, l);
                out[l] = 0;
            }
            return 1;
        }
        p = end;
    }
    return 0;
}

static void boot_params_capture(void)
{
    if (g_boot_captured) return;
    g_boot_captured = 1;
    const char *src = (const char *)0x7C00;
    size_t i = 0;
    for (; i < sizeof(g_boot_cmdline) - 1 && src[i]; i++) g_boot_cmdline[i] = src[i];
    g_boot_cmdline[i] = 0;
    g_boot_uefi = (*(volatile uint32_t *)0x7B10 & 1) != 0;
    volatile uint32_t *range = (volatile uint32_t *)0x7B14;
    for (int k = 0; k < 3; k++) {
        g_boot_payload[k].start = range[k * 2];
        g_boot_payload[k].end = range[k * 2 + 1];
    }
    char mode[24];
    if (kernel_boot_option("kryzen.mode", mode, sizeof(mode))) {
        if (!strcmp(mode, "installer")) g_boot_mode = KBOOT_INSTALLER;
        else if (!strcmp(mode, "safe")) g_boot_mode = KBOOT_SAFE;
        else if (!strcmp(mode, "tty"))  g_boot_mode = KBOOT_TTY;
        else if (!strcmp(mode, "live")) g_boot_mode = KBOOT_LIVE;
    }
}

const char *kernel_cmdline(void)     { boot_params_capture(); return g_boot_cmdline; }
int kernel_boot_mode(void)           { boot_params_capture(); return g_boot_mode; }
int kernel_installer_boot_mode(void) { return kernel_boot_mode() == KBOOT_INSTALLER; }
static int kernel_live_boot_mode(void) { return kernel_boot_mode() == KBOOT_LIVE; }
int kernel_safe_mode(void)           { return kernel_boot_mode() == KBOOT_SAFE; }
int kernel_tty_mode(void)            { return kernel_boot_mode() == KBOOT_TTY; }
int kernel_booted_uefi(void)         { boot_params_capture(); return g_boot_uefi; }

/* which: 1 = kernel image, 2 = boot bundle (tar: boot loaders, menu, theme),
 * 3 = the built-in software layers (kernel/layers.c) */
int kernel_installer_payload(int which, const void **data, size_t *size)
{
    boot_params_capture();
    if (!data || !size || which < 1 || which > 3) return -1;
    uint32_t start = g_boot_payload[which - 1].start, end = g_boot_payload[which - 1].end;
    if (!start || end <= start) return -1;
    *data = (const void *)(uintptr_t)start;
    *size = end - start;
    return 0;
}
static const char *skip_spaces(const char *s);
void ai_scheduler_tick(void);  /* Called from IRQ0 timer handler */

/* ---- Global kernel state ------------------------------------------------- */
kernel_state_t g_kstate = {
    .mode          = KMODE_BOOTING,
    .ai_ready      = 0,
    .speech_ready  = 0,
    .audio_ready   = 0,
    .mic_ready     = 0,
    .speaker_ready = 0,
    .network_ready = 0,
    .usb_ready     = 0,
    .camera_ready  = 0,
    .uptime_ticks  = 0,
};

/*
 * Multiboot2's memory-map tag was parsed in boot/multiboot2.asm
 * (parse_multiboot2_memmap) and written to a fixed scratch address —
 * u32 count at 0x7100, followed by up to 128 packed {base:u64,
 * length:u64, type:u32} entries at 0x7104 — using the exact same
 * E820_USABLE/RESERVED/ACPI/NVS type values already defined in
 * kernel.h. This is read here, before memory_init() runs, so the PMM
 * gets the real installed RAM size and reserved regions instead of the
 * previous behaviour: e820_count was always 0 (nothing ever populated
 * it), so memory_init() always fell back to a hardcoded "conservative
 * 512 MB" guess — correct by coincidence on a default QEMU VM, wrong
 * (wasteful or unsafe) on any real machine or differently-sized VM.
 */
static void load_e820_from_bootloader(void)
{
    volatile uint32_t *count_ptr = (volatile uint32_t *)0x7100;
    uint32_t count = *count_ptr;

    if (count > MAX_E820)
        count = MAX_E820;

    g_kstate.e820_count = (int)count;
    if (count == 0) {
        terminal_puts("[MEM] Bootloader provided no memory map\n");
        return;
    }

    const uint8_t *src = (const uint8_t *)0x7104;
    for (uint32_t i = 0; i < count; i++) {
        const uint8_t *entry = src + (size_t)i * 20;
        memcpy(&g_kstate.e820[i], entry, sizeof(e820_entry_t));
    }
    terminal_printf("[MEM] Bootloader memory map: %u region(s)\n", count);
}

/* ---- Kernel entry point — called from stage2 bootloader ------------------ */
void jarvis_kernel_main(void)
{
    /*
     * Order matters here. Hardware must be init'd before we touch
     * any memory-mapped registers; interrupts come up before daemons.
     */
    terminal_init();
    terminal_puts("[JARVIS] Kernel entry\n");
    terminal_puts("[BUILD] Bluetooth scan + native Camera + direct voice v6 (CD-first)\n");
    boot_params_capture();
    terminal_printf("[BOOT] Firmware: %s, command line: \"%s\"\n",
                    g_boot_uefi ? "UEFI" : "BIOS", g_boot_cmdline);

    load_e820_from_bootloader();   /* must run before memory_init() */
    memory_init();        /* physical frame allocator + virtual memory map   */
    interrupt_init();     /* IDT, PIC remapping, timer IRQ0 wired to AI tick */
    ui_shell_set_boot_progress(3, "Mapping the display");
    gpu_framebuffer_init();        /* draw visible, measured startup progress from here */
    ui_shell_set_boot_progress(7, "Display ready; detecting hardware");
    device_init();        /* PCI scan, AHCI, USB, NIC, audio, GPU framebuf   */
    ui_shell_set_boot_progress(68, "Hardware ready; starting system services");
    vfs_init();           /* ramfs, model slots, user data folders */
    ui_shell_set_boot_progress(72, "Preparing storage and system files");
    devmgr_init();                 /* table of every device and its driver */
    net_init();                    /* network process: DHCP, then ready for use */
    if (!kernel_installer_boot_mode() && !kernel_live_boot_mode())
        diskfs_mount();            /* installer media must not claim the target disk */
    fatfs_mount_all();             /* USB flash drives -> /kryzen/usb0, ... */
    usb_start_hotplug();           /* notice drives plugged in / removed later */
    usermode_install_programs();   /* bundled user programs -> /kryzen/bin */
    linux_install_root();          /* /kryzen/linux: the Linux programs' root */
    /* The built-in Linux, Windows and Tor Browser software. Not in the live
     * installer session: there is no data volume yet, so its file system is
     * in RAM and the 150 MB Tor Browser archive does not fit. The installer
     * puts the archive on the EFI System Partition, and the installed system
     * unpacks it at its first boot, with the screen to itself. */
    if (!kernel_installer_boot_mode() && !kernel_live_boot_mode())
        layers_boot();
    ui_shell_set_boot_progress(80, "System services ready; checking the network");
    pkg_place_samples();           /* sample .jpk packages -> Downloads */
    accounts_init();               /* the owner's account and settings (from disk) */
    desktop_apply_settings();      /* theme, clock, mouse, network ... */
    if (!kernel_installer_boot_mode())
        ai_online_bootstrap_start(); /* DHCP and Gemini model discovery run while the desktop loads */
    ui_shell_show_loading_desktop();

    /* The installer needs the display as soon as device setup completes. Do
     * not make someone wait through model and speech service startup before
     * they can see and use the disk picker. */
    if (kernel_installer_boot_mode()) {
        ui_shell_set_boot_progress(100, "Installer ready");
        g_kstate.mode = KMODE_RUNNING;
        first_boot_setup();
        terminal_puts("[INSTALL] Installer UI ready; AI services are not needed here\n");
        for (;;) {
            kernel_service_console();
            input_poll();
            input_process_queue();
            desktop_system_render();
            kthread_sleep(1);
        }
    }

    /*
     * AI subsystems. Each init function:
     *   1. Allocates a ring buffer in shared memory
     *   2. Spawns a kernel thread (kthread_create)
     *   3. Leaves a MODEL_SLOT marker where the user drops a .safetensors
     */
    ai_core_init();           /* LLM brain — loads model, sets up inference Q */
    speech_daemon_init();     /* Whisper STT + TTS — mic → text → LLM → audio */
    security_daemon_init();   /* Anomaly detection, auth, disk encryption       */

    g_kstate.mode = KMODE_RUNNING;
    ui_shell_set_boot_progress(100, "Desktop ready");

    first_boot_setup();

    terminal_puts("[JARVIS] Boot complete. Running desktop loop.\n");

    /* The assistant loads now and stays quiet: it greets whoever signs in
     * (kernel_session_started). Safe Mode runs without the AI services. */
    if (!kernel_safe_mode()) ai_brain_start();
    else terminal_puts("[AI] Safe Mode: the AI was not started\n");
    kernel_desktop_loop();
}

/* ==========================================================================
 * MEMORY MANAGER
 * Physical frame allocator using a bitmap. Reserves 0–1 MB for legacy,
 * 1 MB–(kernel_end) for kernel; every other usable frame is free.
 * ========================================================================== */
#define PAGE_SIZE         4096UL

/*
 * NOTE: there used to be a *second*, entirely separate `phys_bitmap[262144]`
 * static array declared right here. It was filled with 0xFF on every boot
 * and then never read by anything else in this file — the real frame
 * bitmap that pmm_free_range()/pmm_reserve_range()/pmm_alloc_contiguous()
 * actually use lives in ipc_sched_pmm.c as its own file-scope static. Two
 * arrays with the same name in different translation units don't collide
 * at link time (internal linkage), so this wasn't a build error — just
 * 256 KB of .bss doing nothing. Removed.
 */
static void memory_init(void)
{
    terminal_puts("[MEM] Initializing physical frame allocator\n");

    /*
     * Parse E820 memory map (passed by bootloader in g_kstate.e820).
     * Mark usable frames as free.
     */
    for (int i = 0; i < g_kstate.e820_count; i++) {
        e820_entry_t *e = &g_kstate.e820[i];
        if (e->type == E820_USABLE)
            pmm_free_range(e->base, e->length);
    }

    if (g_kstate.e820_count == 0) {
        terminal_puts("[MEM] No boot memory map; using conservative 512 MB QEMU fallback\n");
        pmm_free_range(0x100000, 511ULL * 1024ULL * 1024ULL);
    }

    /* Reserve first 1 MB (BIOS, VGA, IVT) */
    pmm_reserve_range(0, 0x100000);

    /*
     * Reserve the kernel image. _kernel_start/_kernel_end are *virtual*
     * (higher-half) addresses, but the frame allocator works on physical
     * ones: reserving the virtual range reserved nothing, and the 256 MB
     * model pool (since removed) was handed out at 0x100000 — on top of the
     * boot page tables, kernel code and .bss. Reserve the physical range
     * from 1 MB (boot stub + page tables) to the end of .bss instead.
     */
    extern uint8_t _kernel_start, _kernel_end, _kernel_phys_base;
    uint64_t kernel_phys_end = (uint64_t)&_kernel_phys_base +
                               (uint64_t)(&_kernel_end - &_kernel_start);
    pmm_reserve_range(0x100000, kernel_phys_end - 0x100000 + PAGE_SIZE - 1);

    /* GRUB modules remain live until the installer has copied the boot
     * payloads. Keep those physical pages out of the allocator in the live
     * environment, where they are needed by the install wizard. */
    for (int i = 0; i < 3; i++) {
        uint32_t start = g_boot_payload[i].start, end = g_boot_payload[i].end;
        if (start && end > start) {
            pmm_reserve_range(start, (uint64_t)end - start);
            terminal_printf("[BOOT] Install payload %d: 0x%x - 0x%x (%u KB)\n", i + 1,
                            start, end, (end - start) / 1024);
        }
    }

    /*
     * No memory is set aside for AI models any more. A 256 MB "model pool"
     * used to be carved out here at every boot and was never used by
     * anything: the assistant's model runs online or in Ollama, outside
     * this kernel. On a 2 GB machine it was an eighth of the memory, held
     * idle while Tor Browser and Python ran out.
     */
    g_kstate.model_pool_base = 0;
    g_kstate.model_pool_size = 0;

    /* Set up 4-level page tables for kernel virtual address space */
    vmm_init(0);

    terminal_puts("[MEM] Memory manager ready\n");
}

/* ==========================================================================
 * INTERRUPT DESCRIPTOR TABLE
 * Standard x86_64 IDT. IRQ0 (timer) drives the AI scheduler tick.
 * IRQ1 (keyboard), IRQ4/3 (UART), IRQ11 (GPU DMA done) wired to handlers.
 * ========================================================================== */
static void interrupt_init(void)
{
    terminal_puts("[IRQ] Setting up IDT\n");
    idt_init();

    scheduler_init();   /* the running code becomes process 1 */
    usermode_init();    /* GDT with user segments, TSS, SYSCALL */

    /* Remap PIC: master 0x20–0x27, slave 0x28–0x2F */
    pic_remap(0x20, 0x28);

    /* Timer: 100 Hz → each tick = 10 ms → ai_scheduler_tick() */
    pit_set_frequency(100);
    idt_set_handler(0x20, irq0_timer_handler);

    /* PS/2 keyboard (IRQ1) and mouse (IRQ12) */
    idt_set_handler(0x21, irq1_keyboard_handler);
    idt_set_handler(0x2C, irq12_mouse_handler);

    /* Serial (debug console) */
    idt_set_handler(0x24, irq4_serial_handler);

    sti();  /* enable interrupts */
    terminal_puts("[IRQ] Interrupts enabled\n");
}

/* ==========================================================================
 * AI-AWARE PROCESS SCHEDULER — timer tick and host bridge flag
 * Full scheduler implementation: kernel/ipc_sched_pmm.c
 *
 * There used to be a *second* `current_proc` variable declared right here,
 * separate from the one ipc_sched_pmm.c uses internally for every
 * preemption/requeue decision. This one was the only copy ai_scheduler_tick
 * ever actually updated, which meant ipc_sched_pmm.c's own bookkeeping saw
 * "current" as permanently NULL — so context_switch(current_proc, next)
 * always ran with from=NULL, which its own NULL-guard silently no-ops. Net
 * effect: kernel threads were created and "selected" by the scheduler's
 * bookkeeping, but the CPU register switch into them never happened, so
 * none of them ever ran a single instruction. scheduler_pick_next() now
 * owns current_proc and performs context_switch() itself, so there's one
 * source of truth and an actual switch happens.
 * ========================================================================== */
static int host_voice_bridge_active = 0;

int voice_bridge_is_active(void)
{
    return host_voice_bridge_active;
}

/* Called from IRQ0 timer handler every 10 ms */
void ai_scheduler_tick(void)
{
    g_kstate.uptime_ticks++;
    scheduler_tick();       /* may switch to another process */
}


/* ==========================================================================
 * IPC MESSAGE BUS
 * Processes communicate with the AI core via typed messages on a lock-free
 * ring buffer. The LLM brain reads "REQUEST" messages and emits "RESPONSE".
 * ========================================================================== */
static void ipc_dispatch(ipc_message_t *msg)
{
    switch (msg->type) {
    case IPC_VOICE_INPUT:
        /* Speech engine decoded audio — forward to LLM brain */
        if (!ui_shell_is_desktop()) {
            /* Locked: speech is a sign-in attempt and nothing else. It may be
             * the passphrase, so it is neither shown nor acted on. */
            ui_shell_voice_attempt((const char *)msg->payload);
            break;
        }
        if (!assistant_enabled()) {                       /* the OS runs on its own */
            terminal_printf("[VOICE] Ignored: the AI is switched off (%s)\n", ai_settings_where());
            break;
        }
        if (msg->sender_pid != IPC_SENDER_KEYBOARD && !assistant_listening()) {
            terminal_puts("[VOICE] Ignored: voice commands are switched off in Settings\n");
            break;
        }
        ui_shell_set_status("THINKING");
        ui_shell_add_transcript((const char *)msg->payload);
        /* The AI controller is the language model, and every request goes
         * to it, spoken or typed: it works out what is wanted, plans, uses
         * its tools (every installed app among them) and checks the result.
         * No list of phrases stands in front of it and no canned replies
         * behind it; without a model it says so, and how to get one. Only
         * the owner's answer to an approval, and "stop", are taken here. */
        if (kernel_owner_control((const char *)msg->payload)) { ui_shell_set_status("READY"); break; }
        if (ai_online_ask((const char *)msg->payload) == 0) break;       /* an online service or the local model */
        if (ai_host_online() || ai_host_loading()) {
            if (ai_host_loading()) ui_shell_display("The local language model is loading. This request is queued.");
            ai_host_ask((const char *)msg->payload);
            break;
        }   /* the development host's model */
        kernel_controller_unavailable();
        ui_shell_set_status("READY");
        break;

    case IPC_AI_RESPONSE:
        /* LLM produced text — send to TTS for voice output */
        tts_speak((const char *)msg->payload, msg->payload_len);
        /* Also display on UI shell */
        ui_shell_display((const char *)msg->payload);
        break;

    case IPC_TASK_EXECUTE:
        /* User asked JARVIS to run something */
        task_executor_run((const char *)msg->payload);
        break;

    case IPC_FILE_OP:
        ai_filesystem_handle(msg);
        break;

    case IPC_SECURITY_ALERT:
        security_respond(msg);
        break;

    case IPC_SHUTDOWN:
        terminal_puts("[JARVIS] Shutting down...\n");
        system_shutdown();
        break;

    default:
        terminal_printf("[IPC] Unknown message type: 0x%02X\n", msg->type);
        break;
    }
}

/* ==========================================================================
 * DEVICE INIT STUB
 * Full PCI enumeration + driver binding. Each driver exposes a kernel API
 * that the AI core can call without going through user space.
 * ========================================================================== */
static void device_init(void)
{
    ui_shell_set_boot_progress(10, "Detecting connected devices");
    terminal_puts("[DEV] PCI enumeration...\n");
    pci_enumerate();          /* fills g_kstate.pci_devices[]        */

    ui_shell_set_boot_progress(28, "Starting storage controllers");
    ahci_init();              /* SATA disks                            */
    nvme_init();              /* NVMe SSDs (most PCs since ~2018)      */

    ui_shell_set_boot_progress(45, "Starting USB, keyboard, and mouse");
    usb_init();               /* USB HID (keyboard, mouse)            */
    input_init();             /* PS/2 mouse cursor path for QEMU       */

    ui_shell_set_boot_progress(58, "Starting network and audio");
    nic_init();               /* network stack (TCP/IP)               */
    audio_init();             /* audio in (mic) / out (speakers)      */

    ui_shell_set_boot_progress(66, "Opening the desktop");
    desktop_system_init();    /* initialize Windows 11-style desktop   */

    terminal_puts("[DEV] All devices online\n");
}

/* First run: create the account. Later boots: sign in if the account has a
 * password, PIN or spoken passphrase; otherwise straight to the desktop. */
static void first_boot_setup(void)
{
    g_kstate.setup_complete = 1;
    if (kernel_installer_boot_mode()) {
        terminal_puts("[INSTALL] Live installer mode: persistent storage is not mounted yet\n");
        ui_shell_show_installer_wizard();
    } else if (ui_shell_show_first_setup()) {
        /* First boot of an installed system: the built-in Linux, Windows and
         * Tor Browser software is going in. That gets the screen until it is
         * done, then the shell moves on to setup or sign-in by itself. */
        terminal_puts("[JARVIS] First boot: installing the built-in software\n");
    } else if (!account_exists()) {
        terminal_puts("[JARVIS] First run: account setup\n");
        ui_shell_show_setup_wizard();
    } else if (user_count() > 1 || account_has_sign_in()) {
        terminal_printf("[JARVIS] Sign-in required (%d user account(s))\n", user_count());
        ui_shell_show_lock_screen();
    } else {
        ui_shell_unlock_desktop();
    }
}

/* A user's session has just started (first sign-in, or another user took
 * over). The assistant wakes up for them: it greets by name if this user
 * lets JARVIS listen, and yesterday's conversation is not carried over to
 * someone else. */
void kernel_session_started(void)
{
    desktop_send_host_prefs();
    if (kernel_safe_mode()) return;
    if (!assistant_listening()) {
        ui_shell_set_status("READY");
        terminal_puts(assistant_enabled() ? "[AI] Session started: voice commands are off for this user\n"
                                          : "[AI] Session started: the AI is switched off for this user\n");
        return;
    }
    ai_brain_greet_user();
}

static void kernel_service_ipc(void)
{
    for (int i = 0; i < 8; i++) {
        ipc_message_t msg = {};

        if (ipc_has_message(IPC_VOICE_INPUT))
            msg = ipc_recv_type(IPC_VOICE_INPUT);
        else if (ipc_has_message(IPC_AI_RESPONSE))
            msg = ipc_recv_type(IPC_AI_RESPONSE);
        else if (ipc_has_message(IPC_TASK_EXECUTE))
            msg = ipc_recv_type(IPC_TASK_EXECUTE);
        else if (ipc_has_message(IPC_FILE_OP))
            msg = ipc_recv_type(IPC_FILE_OP);
        else if (ipc_has_message(IPC_SECURITY_ALERT))
            msg = ipc_recv_type(IPC_SECURITY_ALERT);
        else if (ipc_has_message(IPC_SHUTDOWN))
            msg = ipc_recv_type(IPC_SHUTDOWN);
        else
            return;

        if (msg.type == 0)
            return;
        ipc_dispatch(&msg);
    }
}

static const char *skip_spaces(const char *s)
{
    while (*s == ' ' || *s == '\t')
        s++;
    return s;
}

/* The owner's own answers. These never go to the model:
 *  - a spoken or typed "yes" / "no" while the controller waits for approval
 *    of an action (the model must never be able to approve its own action,
 *    and with no hands on the keyboard the owner has to be able to answer);
 *  - "stop" while it works (a request sent then would only join the queue
 *    behind the task it is meant to end).
 * Only a whole short answer counts ("yes", "no thanks", "stop it"); a
 * sentence is a request and goes to the model. */
static void kernel_plain_words(const char *src, char *dst, size_t max)
{
    size_t o = 0;
    int space = 1;
    for (; *src && o + 1 < max; src++) {
        char c = *src;
        if (c >= 'A' && c <= 'Z') c = (char)(c - 'A' + 'a');
        if ((c >= 'a' && c <= 'z') || (c >= '0' && c <= '9')) { dst[o++] = c; space = 0; }
        else if (c == '\'') continue;                       /* "don't" -> "dont" */
        else if (!space) { dst[o++] = ' '; space = 1; }
    }
    while (o && dst[o - 1] == ' ') o--;
    dst[o] = 0;
}

static int kernel_answer_is(const char *said, const char *const *list, size_t count)
{
    for (size_t i = 0; i < count; i++)
        if (!strcmp(said, list[i])) return 1;
    return 0;
}

/* Returns 1 when the text was the owner's answer and has been acted on. */
static int kernel_owner_control(const char *text)
{
    static const char *const yes[] = {
        "yes", "yeah", "yep", "sure", "ok", "okay", "allow", "allow it", "approve", "approved", "confirm",
        "do it", "go ahead", "yes please", "yes do it", "yes go ahead", "yes allow", "yes allow it", "yes you can"
    };
    static const char *const no[] = {
        "no", "nope", "deny", "deny it", "dont", "do not", "dont do it", "do not do it", "cancel", "stop",
        "never mind", "no thanks", "no thank you", "no dont"
    };
    static const char *const stop[] = {
        "stop", "stop it", "stop that", "stop now", "stop working", "cancel", "cancel it", "cancel that",
        "abort", "halt", "never mind", "forget it"
    };
    char said[96], name[48];
    kernel_plain_words(text, said, sizeof(said));
    kernel_plain_words(assistant_name(), name, sizeof(name));
    {   /* "Friday, stop": the assistant's name is how it is addressed */
        size_t nl = strlen(name);
        if (nl && !strncmp(said, name, nl) && (said[nl] == ' ' || said[nl] == 0))
            memmove(said, said + nl + (said[nl] == ' '), strlen(said + nl + (said[nl] == ' ')) + 1);
    }
    if (!said[0]) return 0;

    char ask[200];
    if (ai_tools_pending(ask, sizeof(ask))) {
        int allow = kernel_answer_is(said, yes, sizeof(yes) / sizeof(yes[0]));
        int deny = !allow && kernel_answer_is(said, no, sizeof(no) / sizeof(no[0]));
        if (allow || deny) {
            terminal_printf("[AI] Owner %s: %s\n", allow ? "allowed" : "denied", ask);
            ui_shell_display(allow ? "Allowed." : "Denied.");
            ai_tools_confirm(allow);
            return 1;
        }
        return 0;
    }
    if (ai_online_busy() && kernel_answer_is(said, stop, sizeof(stop) / sizeof(stop[0]))) {
        ai_online_cancel();
        return 1;
    }
    return 0;
}

/* A request arrived and no language model can take it: say why, plainly,
 * and what would fix it. The desktop itself keeps working by hand. */
static void kernel_controller_unavailable(void)
{
    char msg[360];
    const char *why = ai_host_failure();
    if (!why || !why[0]) why = ai_online_status();
    snprintf(msg, sizeof(msg), "%s cannot act on requests right now: no language model is available (%s). "
             "Connect to the internet with an AI service set up, or set up a local model, in Settings > AI.",
             assistant_name(), why && why[0] ? why : "none is set up");
    terminal_printf("[AI] No model for a request: %s\n", why ? why : "");
    ui_shell_display(msg);
    tts_speak(msg, strlen(msg));
}

static void kernel_show_devices(void)
{
    ui_shell_display(g_kstate.audio_ready ? "Audio: HDA mapped, ring buffers ready." : "Audio: not ready.");
    ui_shell_display(g_kstate.mic_ready ? "Microphone: capture DMA ready." : "Microphone: HDA capture DMA not wired yet.");
    ui_shell_display(g_kstate.speaker_ready ? "Speaker: machine speaker fallback ready." : "Speaker: not ready.");
    ui_shell_display(g_kstate.network_ready ? "Network: e1000 mapped, RX/TX rings ready." : "Network: not ready.");
    ui_shell_display(g_kstate.usb_ready ? "USB: host controller present." : "USB: not ready.");
    ui_shell_display(g_kstate.camera_ready ? "Camera: ready." : "Camera: UVC driver/pass-through not available yet.");
}

static void kernel_verify_models(void)
{
    int brain = vfs_stat("/kryzen/models/brain/model.gguf") == 0;
    int stt = vfs_stat("/kryzen/models/stt/ggml-base.en.bin") == 0 ||
              vfs_stat("/kryzen/models/stt/ggml-medium.en.bin") == 0;
    int tts = vfs_stat("/kryzen/models/tts/kokoro-v1.0.onnx") == 0 ||
              vfs_stat("/kryzen/models/tts/kokoro-v1_0.pth") == 0;

    ui_shell_display(brain ? "Brain model: visible to kernel VFS." : "Brain model: not visible to kernel VFS.");
    ui_shell_display(stt ? "STT model: visible to kernel VFS." : "STT model: not visible to kernel VFS.");
    ui_shell_display(tts ? "TTS model: visible to kernel VFS." : "TTS model: not visible to kernel VFS.");
    ui_shell_display("Voice activation: direct speech detection; no wake-word model required.");

    if (!brain || !stt || !tts)
        ui_shell_display("Model verifier: ISO/disk file loading is not wired into kernel VFS yet.");
}

static void kernel_handle_command(const char *cmd)
{
    char buf[512];

    if (strcmp(cmd, "help") == 0) {
        ui_shell_display("Commands: help, apps, cursor, click, status, devices, files, terminal, network, camera, settings, security, models, ai-test, shutdown.");
    } else if (strcmp(cmd, "apps") == 0 || strcmp(cmd, "desktop") == 0) {
        ui_shell_display("Apps: Files, Terminal, Web, Guard, Models, Voice, Settings, Network, Camera.");
    } else if (strcmp(cmd, "cursor") == 0) {
        ui_shell_display("Cursor: use cursor up/down/left/right, click. QEMU host cursor stays visible.");
    } else if (strncmp(cmd, "cursor ", 7) == 0) {
        const char *dir = skip_spaces(cmd + 7);
        if (strcmp(dir, "up") == 0) {
            ui_shell_move_cursor(0, -24);
        } else if (strcmp(dir, "down") == 0) {
            ui_shell_move_cursor(0, 24);
        } else if (strcmp(dir, "left") == 0) {
            ui_shell_move_cursor(-24, 0);
        } else if (strcmp(dir, "right") == 0) {
            ui_shell_move_cursor(24, 0);
        }
        ui_shell_display("Cursor moved.");
    } else if (strcmp(cmd, "click") == 0) {
        ui_shell_click_cursor();
    } else if (strcmp(cmd, "status") == 0) {
        ui_shell_display(g_kstate.ai_ready ? "AI core ready." : "AI core loading.");
        ui_shell_display(g_kstate.speech_ready ? "Voice pipeline ready." : "Voice pipeline loading.");
        ui_shell_display(g_kstate.security_enabled ? "Security lock enabled." : "Security lock not configured.");
        kernel_show_devices();
    } else if (strcmp(cmd, "devices") == 0) {
        kernel_show_devices();
    } else if (strcmp(cmd, "verify") == 0 || strcmp(cmd, "models") == 0) {
        kernel_verify_models();
    } else if (strcmp(cmd, "voice-test") == 0) {
        if (g_kstate.speech_ready && g_kstate.mic_ready)
            ui_shell_display("Voice test: speech service is listening for microphone PCM; serial text is debug only.");
        else
            ui_shell_display("Voice test: microphone capture is not wired yet; serial text is debug only.");
    } else if (strcmp(cmd, "usb-test") == 0) {
        void usb_debug(void);
        usb_debug();
    } else if (strcmp(cmd, "ai-test") == 0) {
        /* Memory and the action record, end to end, with no model and no
         * GUI: the same calls the AI's remember/forget/recall tools make. */
        static char out[4096];
        char err[96];
        int was = ai_memory_enabled();
        setting_set_int("ai_memory", 1);
        terminal_printf("[AITEST] memory starts with %d line(s)\n", ai_memory_count());
        terminal_printf("[AITEST] add 1: %s\n",
            ai_memory_add("prefers Times New Roman at 12 point", err, sizeof(err)) == 0 ? "ok" : err);
        terminal_printf("[AITEST] add 2: %s\n",
            ai_memory_add("the university folder is Documents/university", err, sizeof(err)) == 0 ? "ok" : err);
        terminal_printf("[AITEST] duplicate refused: %s\n",
            ai_memory_add("prefers Times New Roman at 12 point", err, sizeof(err)) != 0 ? err : "NO - it was accepted");
        terminal_printf("[AITEST] a newline cannot forge a line: %s\n",
            ai_memory_add("harmless\nsecond line injected", err, sizeof(err)) == 0 ? "stored as one line" : err);
        ai_memory_list(out, sizeof(out));
        terminal_printf("[AITEST] %d line(s):\n%s", ai_memory_count(), out);
        ai_memory_prompt(out, sizeof(out));
        terminal_printf("[AITEST] prompt block is %u bytes\n", (unsigned)strlen(out));
        terminal_printf("[AITEST] forget line 1: %s\n",
            ai_memory_forget(1, err, sizeof(err)) == 0 ? "ok" : err);
        terminal_printf("[AITEST] forget line 99: %s\n",
            ai_memory_forget(99, err, sizeof(err)) != 0 ? err : "NO - it was accepted");
        terminal_printf("[AITEST] %d line(s) left; survives a reload: ", ai_memory_count());
        ai_memory_reload();
        terminal_printf("%d\n", ai_memory_count());
        terminal_printf("[AITEST] clear: %s, now %d\n",
            ai_memory_forget(0, err, sizeof(err)) == 0 ? "ok" : err, ai_memory_count());
        setting_set_int("ai_memory", 0);
        terminal_printf("[AITEST] with memory off, add: %s\n",
            ai_memory_add("should not be kept", err, sizeof(err)) != 0 ? err : "NO - it was accepted");
        ai_memory_prompt(out, sizeof(out));
        terminal_printf("[AITEST] with memory off, prompt block is %u bytes (0 expected)\n", (unsigned)strlen(out));
        setting_set_int("ai_memory", was);

        ai_history_record("open_app", "Notepad", AI_ACT_DONE);
        ai_history_record("write_file", "Documents/letter.txt", AI_ACT_DONE);
        ai_history_record("delete", "move Documents/old.txt to the Recycle Bin", AI_ACT_ASKED);
        ai_history_record("delete", "move Documents/old.txt to the Recycle Bin", AI_ACT_DENIED);
        ai_history_record("read_file", "the protected system folder", AI_ACT_BLOCKED);
        ai_history_record("terminal", "apt install nonexistent-package", AI_ACT_FAILED);
        ai_history_list(out, sizeof(out), 10);
        terminal_printf("[AITEST] action record:\n%s", out);
        {
            int d = 0, f = 0, r = 0;
            ai_history_counts(&d, &f, &r);
            terminal_printf("[AITEST] counts: %d done, %d failed, %d refused\n", d, f, r);
        }
        terminal_puts("[AITEST] done\n");
    } else if (strcmp(cmd, "online-test") == 0) {
        void ai_online_selftest(void);
        ai_online_selftest();
    } else if (strcmp(cmd, "mic-test") == 0) {
        /* one second from the microphone: how much arrived, and how loud */
        static int16_t buf[1600];
        size_t total = 0;
        int peak = 0;
        uint64_t until = g_kstate.uptime_ticks + 100;
        audio_flush_input();
        while (g_kstate.uptime_ticks < until) {
            size_t got = audio_read_frames(buf, 1600);
            for (size_t i = 0; i < got; i++) { int v = buf[i] < 0 ? -buf[i] : buf[i]; if (v > peak) peak = v; }
            total += got;
            audio_playback_poll();
            cpu_relax();
        }
        terminal_printf("[AUDIO] Mic test: %u samples in 1 s (16000 expected), peak %d\n", (unsigned)total, peak);
    } else if (strcmp(cmd, "speaker-test long") == 0) {
        int audio_tone_test(int seconds);
        terminal_printf("[AUDIO] Long tone test: %s\n", audio_tone_test(6) == 0 ? "6 s queued" : "no streaming output");
    } else if (strcmp(cmd, "speaker-test") == 0) {
        if (audio_self_test() == 0)
            ui_shell_display("Speaker test: tone queued to playback ring.");
        else
            ui_shell_display("Speaker test failed: audio device not ready.");
    } else if (strcmp(cmd, "net-test") == 0) {
        if (nic_self_test() == 0)
            ui_shell_display("Network test: e1000 status register read successfully.");
        else
            ui_shell_display("Network test failed: NIC not ready.");
    } else if (strncmp(cmd, "ls", 2) == 0 && (cmd[2] == '\0' || cmd[2] == ' ')) {
        const char *path = skip_spaces(cmd + 2);
        if (*path == '\0') path = "/kryzen";
        if (vfs_list(path, buf, sizeof(buf)) >= 0)
            ui_shell_display(buf);
        else
            ui_shell_display("List failed.");
    } else if (strncmp(cmd, "mkdir ", 6) == 0) {
        const char *path = skip_spaces(cmd + 6);
        if (vfs_mkdir(path) == 0) {
            snprintf(buf, sizeof(buf), "Created folder: %s", path);
            ui_shell_display(buf);
        } else {
            ui_shell_display("Folder creation failed.");
        }
    } else if (strncmp(cmd, "touch ", 6) == 0) {
        const char *path = skip_spaces(cmd + 6);
        if (vfs_create_file(path) == 0) {
            snprintf(buf, sizeof(buf), "Created file: %s", path);
            ui_shell_display(buf);
        } else {
            ui_shell_display("File creation failed.");
        }
    } else if (strncmp(cmd, "write ", 6) == 0) {
        const char *path = skip_spaces(cmd + 6);
        const char *text = path;
        while (*text && *text != ' ' && *text != '\t')
            text++;
        if (*text) {
            size_t path_len = (size_t)(text - path);
            char file_path[160];
            if (path_len >= sizeof(file_path))
                path_len = sizeof(file_path) - 1;
            memcpy(file_path, path, path_len);
            file_path[path_len] = '\0';
            text = skip_spaces(text);
            int fd = vfs_open(file_path, 0x02 | 0x04 | 0x10);
            if (fd >= 0) {
                vfs_write(fd, text, strlen(text));
                vfs_close(fd);
                snprintf(buf, sizeof(buf), "Wrote file: %s", file_path);
                ui_shell_display(buf);
            } else {
                ui_shell_display("Write failed.");
            }
        } else {
            ui_shell_display("Usage: write /kryzen/data/file.txt hello");
        }
    } else if (strncmp(cmd, "read ", 5) == 0) {
        const char *path = skip_spaces(cmd + 5);
        if (vfs_read_file(path, buf, sizeof(buf)) >= 0)
            ui_shell_display(buf);
        else
            ui_shell_display("Read failed.");
    } else if (strcmp(cmd, "files") == 0) {
        desktop_system_open_app("Files");
    } else if (strcmp(cmd, "terminal") == 0 || strcmp(cmd, "term") == 0) {
        desktop_system_open_app("Terminal");
    } else if (strcmp(cmd, "network") == 0 || strcmp(cmd, "net") == 0) {
        ui_shell_display(g_kstate.network_ready ? "Network: Ethernet adapter online." : "Network app: adapter not ready.");
    } else if (strcmp(cmd, "camera") == 0) {
        ui_shell_display(g_kstate.camera_ready ? "Camera app: camera ready." : "Camera app: UVC camera driver is not implemented yet.");
    } else if (strcmp(cmd, "voice") == 0) {
        ui_shell_display("Voice app: host bridge, direct speech capture, microphone level, and TTS controls.");
    } else if (strcmp(cmd, "web") == 0 || strcmp(cmd, "browser") == 0) {
        desktop_system_open_app("Tor Browser");
    } else if (strcmp(cmd, "settings") == 0) {
        desktop_system_open_app("Settings");
    } else if (strcmp(cmd, "security") == 0) {
        ui_shell_set_security("SAFE", 0);
        ui_shell_display("Security center: system call audit and network monitor active. Disk encryption is not available yet.");
    } else if (strcmp(cmd, "clear") == 0) {
        desktop_system_close_all();
        ui_shell_display("Desktop cleared.");
    } else if (strcmp(cmd, "shutdown") == 0) {
        ui_shell_display("Shutdown requested.");
        system_shutdown();
    } else if (cmd[0] != '\0') {
        ui_shell_display("Serial console is debug input only. Voice transcript updates only from microphone audio.");
    }
}

static void kernel_deliver_voice_text(const char *text)
{
    ipc_message_t msg;
    size_t len;

    host_voice_bridge_active = 1;
    text = skip_spaces(text);
    len = strlen(text);
    if (len == 0)
        return;
    if (len >= sizeof(msg.payload))
        len = sizeof(msg.payload) - 1;

    memset(&msg, 0, sizeof(msg));
    msg.type = IPC_VOICE_INPUT;
    memcpy(msg.payload, text, len);
    msg.payload[len] = '\0';
    msg.payload_len = len;
    ipc_send(&msg);

    if (ui_shell_is_desktop())
        terminal_printf("[VOICE] Host bridge transcript: %s\n", (const char *)msg.payload);
    else
        terminal_puts("[VOICE] Host bridge transcript (hidden: signed out)\n");
    if (assistant_mic_wanted()) ui_shell_set_status("LISTENED");
}

/* Tells the voice bridge whether the sign-in screen is up: there, speech is
 * a passphrase; on the desktop, direct conversation does not require the
 * configured AI name as an acoustic wake word. */
static int g_sent_locked = -1;

static void kernel_sync_lock_state(void)
{
    if (!host_voice_bridge_active) return;
    int locked = !ui_shell_is_desktop();
    if (locked == g_sent_locked) return;
    g_sent_locked = locked;
    desktop_send_host_prefs();          /* whose settings apply changes with the screen */
    ai_host_pref(locked ? "locked=1" : "locked=0");
}

static void kernel_handle_voice_serial_line(const char *line)
{
    const char *text;
    const char *trimmed = skip_spaces(line);

    if (peripherals_host_line(trimmed))
        return;

    if (ai_host_line(trimmed))          /* language model: replies and tool calls */
        return;

    if (strcmp(trimmed, "BRIDGE:READY") == 0 ||
        strcmp(trimmed, "VOICE_BRIDGE_READY") == 0 ||
        strstr(trimmed, "BRIDGE") != NULL ||
        strstr(trimmed, "RIDGE:READY") != NULL) {
        if (host_voice_bridge_active)
            return;
        host_voice_bridge_active = 1;
        g_sent_locked = -1;
        terminal_puts("[VOICE] Host voice bridge connected; COM2 transcripts enabled\n");
        peripherals_host_probe();
        ui_shell_display("Host voice bridge connected.");
        ui_shell_voice_prompt();            /* signed out: ask for the passphrase now */
        desktop_send_host_prefs();          /* web search permission, voice volume */
        return;
    }

    if (strncmp(trimmed, "VOICE:", 6) == 0) {
        text = trimmed + 6;
    } else if (strncmp(trimmed, "VOICE ", 6) == 0) {
        text = trimmed + 6;
    } else if (strncmp(trimmed, "TRANSCRIPT:", 11) == 0) {
        text = trimmed + 11;
    } else {
        terminal_printf("[VOICE] Ignoring COM2 line: %s\n", trimmed);
        return;
    }

    kernel_deliver_voice_text(text);
}

static void kernel_service_voice_serial(void)
{
    static char line_buf[131072]; /* tool and source-patch payloads use the host bridge */
    static size_t line_len = 0;
    char c;

    while (voice_serial_poll_char(&c)) {
        if (c == '\r' || c == '\n') {
            if (line_len > 0) {
                line_buf[line_len] = '\0';
                kernel_handle_voice_serial_line(line_buf);
                line_len = 0;
                line_buf[0] = '\0';
            }
            continue;
        }

        if (c == '\b' || c == 0x7F) {
            if (line_len > 0)
                line_len--;
            line_buf[line_len] = '\0';
            continue;
        }

        if ((uint8_t)c < 0x20)
            continue;

        if (line_len + 1 < sizeof(line_buf)) {
            line_buf[line_len++] = c;
            line_buf[line_len] = '\0';
        }
    }
}

static void kernel_service_console(void)
{
    static char cmd_buf[160];
    static size_t cmd_len = 0;
    char c;

    while (terminal_poll_char(&c)) {
        if (c == '\r' || c == '\n') {
            cmd_buf[cmd_len] = '\0';
            terminal_puts("\n");
            kernel_handle_command(cmd_buf);
            cmd_len = 0;
            cmd_buf[0] = '\0';
            ui_shell_set_status("READY");
            continue;
        }

        if (c == '\b' || c == 0x7F) {
            if (cmd_len > 0)
                cmd_len--;
            cmd_buf[cmd_len] = '\0';
            continue;
        }

        if ((uint8_t)c < 0x20 || (uint8_t)c > 0x7E)
            continue;

        if (cmd_len + 1 < sizeof(cmd_buf)) {
            cmd_buf[cmd_len++] = c;
            cmd_buf[cmd_len] = '\0';
            ui_shell_set_status("DEBUG");
        }
    }
}

static void kernel_desktop_loop(void)
{
    terminal_puts("[DESKTOP] Desktop runtime is active.\n");

    for (;;) {
        kernel_service_console();
        input_poll();
        input_process_queue();
        kernel_service_voice_serial();
        kernel_sync_lock_state();
        speech_service_stt_once();
        kernel_service_ipc();
        speech_service_tts_once();
        ai_online_poll();                   /* online model: replies, tool calls, voice */
        linux_memory_check();               /* memory short: file caches give some back */

        /* Draws only when something changed (see desktop_system_render). */
        ui_shell_first_setup_poll();        /* first boot: the setup screen ticks */
        desktop_system_render();

        /*
         * Give up the CPU until the next tick (or sooner, on keyboard / mouse
         * input). Other processes run in the meantime; if there are none the
         * scheduler halts the CPU.
         */
        kthread_sleep(1);
    }
}

/* ==========================================================================
 * AI CORE INIT
 * Spawns the LLM inference kernel thread. The actual model is a HuggingFace
 * .safetensors file placed in /kryzen/models/brain/. The C++ ai_runtime
 * (ai_core/runtime.cpp) handles tensor loading and forward pass.
 *
 * [MODEL_SLOT:LLM_BRAIN]
 * Expected model: any CausalLM (Llama 3, Mistral, Qwen, Phi-3…)
 * Drop model files in /kryzen/models/brain/ — runtime auto-detects.
 * ========================================================================== */
static void ai_core_init(void)
{
    terminal_puts("[AI] Initialising LLM brain...\n");

    /* Map model pool into kernel virtual space */
    g_kstate.model_vaddr = g_kstate.model_pool_size
        ? vmm_map_range(g_kstate.model_pool_base, g_kstate.model_pool_size, VMM_PROT_RW | VMM_PROT_NOCACHE)
        : NULL;

    /* Spawn AI inference thread (runs on CPU core 1, pinned) */
    proc_spawn("ai_brain", ai_brain_thread, PRIO_AI, PROC_FLAG_SERVICE);

    /* Shared context window buffer — LLM reads from here */
    g_kstate.context_buffer = kmalloc(CONTEXT_BUFFER_SIZE);
    g_kstate.context_len    = 0;

    g_kstate.ai_ready = 1;
    ui_shell_display("AI brain service registered.");
    terminal_puts("[AI] LLM brain service registered for scheduler startup.\n");
    terminal_puts("[AI] Foreground desktop loop will keep the OS responsive meanwhile.\n");
}

/* ==========================================================================
 * SPEECH DAEMON INIT
 * [MODEL_SLOT:SPEECH_STT] — Whisper or similar (openai/whisper, systran/faster-whisper)
 * [MODEL_SLOT:SPEECH_TTS] — Kokoro, Coqui XTTS, or Bark
 *
 * Audio pipeline:
 *   Mic → ALSA ring buffer → voice activity detection → Whisper STT → IPC(VOICE_INPUT)
 *   IPC(TTS_REQUEST) → TTS model → ALSA playback
 * ========================================================================== */
static void speech_daemon_init(void)
{
    terminal_puts("[SPEECH] Initialising speech pipeline...\n");

    /* Thread: mic capture → VAD → STT */
    proc_spawn("speech_stt", speech_stt_thread, PRIO_REALTIME, PROC_FLAG_SERVICE);

    /* Thread: TTS render → speaker */
    proc_spawn("speech_tts", speech_tts_thread, PRIO_REALTIME, PROC_FLAG_SERVICE);

    g_kstate.speech_ready = 1;
    terminal_puts("[SPEECH] Speech pipeline ready\n");
}

/* ==========================================================================
 * SECURITY DAEMON INIT
 * [MODEL_SLOT:SECURITY_ANOMALY] — lightweight anomaly detection model
 *   Options: DistilBERT fine-tuned on syscall sequences, or a simple
 *   autoencoder trained on normal behaviour profiles.
 *
 * Monitors: syscall sequences, network flows, file access patterns.
 * On alert: locks session, encrypts sensitive pages, notifies user via voice.
 * ========================================================================== */
static void security_daemon_init(void)
{
    terminal_puts("[SEC] Initialising security daemon...\n");

    /* Syscall hook — every syscall passes through security_audit() */
    syscall_set_hook(security_audit);

    /* Network monitor — NIC driver calls this for each packet header */
    nic_set_packet_hook(security_net_audit);

    /* Anomaly detection thread */
    proc_spawn("sec_daemon", security_daemon_thread, PRIO_AI, PROC_FLAG_SERVICE);

    /* Disk encryption (AES-256-XTS) key — derived from user voiceprint hash */
    disk_encryption_init();

    terminal_puts("[SEC] Security daemon active\n");
}

/* 1 once the host voice bridge (microphone + speech) has connected. */
int kernel_voice_bridge_connected(void)
{
    return host_voice_bridge_active;
}
