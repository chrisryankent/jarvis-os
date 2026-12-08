/*
 * =============================================================================
 * Kryzen OS — Settings (apps/settings.c)
 * Language: C17
 *
 * Categories: Home, System, Bluetooth & devices, Network & internet,
 * Personalization, Apps, Assistant, Accounts, Time & language,
 * Accessibility, Privacy & security, Update.
 *
 * Assistant is where the AI is switched on. It is off for a new account:
 * the OS works on its own until the user chooses to give an AI control,
 * names it, picks a male or female voice and decides on voice commands.
 *
 * Every switch changes something real; hardware or features Kryzen OS does
 * not support yet are listed as such instead of offering a switch that does
 * nothing. Choices are saved in /kryzen/system/settings.conf and applied at
 * boot (desktop_apply_settings).
 *
 * A page is a list of rows (s_header, s_info, switch, s_choice, s_slider, text
 * s_field, s_button, s_drive bar, s_note), built each frame and scrolled as one.
 * =============================================================================
 */

#include "../kernel/kernel.h"
#include "../wm/wm.h"
#include "../desktop/ui.h"
#include <string.h>
#include <stdio.h>

void desktop_apply_settings(void);
void desktop_send_host_prefs(void);
int  file_explorer_empty_trash(void);
int  kernel_voice_bridge_connected(void);

#define SET_SIDEBAR_W 230
#define SET_TITLE_H   64
#define SET_MAX_ROWS  160

enum {
    P_HOME, P_SYSTEM, P_DISPLAY, P_DEVICES, P_NETWORK, P_PERSONAL, P_APPS, P_ASSISTANT, P_ACCOUNTS, P_TIME,
    P_ACCESS, P_PRIVACY, P_UPDATE, P_COUNT
};
static const struct { const char *name; icon_id_t icon; } s_g_pages[P_COUNT] = {
    { "Home", ICON_PC }, { "System", ICON_PC }, { "Display", ICON_PHOTOS }, { "Bluetooth & devices", ICON_USB },
    { "Network & internet", ICON_CHART }, { "Personalization", ICON_GEAR }, { "Apps", ICON_STORE },
    { "AI", ICON_COPILOT },
    { "Accounts", ICON_JARVIS }, { "Time & language", ICON_CALC }, { "Accessibility", ICON_JARVIS },
    { "Privacy & security", ICON_SHIELD }, { "Software & updates", ICON_DRIVE },
};

enum { R_HEADER, R_INFO, R_TOGGLE, R_CHOICE, R_SLIDER, R_FIELD, R_BUTTON, R_DRIVE, R_NOTE, R_WALLS };

typedef struct {
    int type, id, value, danger, masked, enabled;
    char label[64], text[128];
    const char *const *opts; int nopts;
    int y, h;                                   /* layout, content coordinates */
} s_row_t;

/* action ids */
enum {
    A_NONE, A_THEME, A_ACCENT, A_WALL, A_CLOCK24, A_DND, A_NARRATOR, A_VOICE_IN, A_AI_ASK, A_AI_WEB,
    A_AI_MEM, A_AI_MEM_CLEAR, A_AI_ACT_CLEAR, A_AI_LOCAL, A_AI_LURL, A_AI_LMODEL,
    A_VOLUME, A_VOICE_VOL, A_MOUSE_SPEED, A_MOUSE_SWAP, A_AUTOPLAY, A_AIRPLANE, A_RENEW, A_LOCK_AFTER,
    A_LOCK_NOW, A_RESTART, A_SHUTDOWN, A_EMPTY_TRASH, A_CLEAR_CLIP, A_CLEAR_HISTORY, A_DEVICE_NAME,
    A_NAME, A_PASSWORD, A_PASSWORD_DEL, A_PIN, A_PIN_DEL, A_VOICE, A_VOICE_DEL, A_HC,
    A_AI_ON, A_AI_NAME, A_AI_VOICE, A_AI_PREVIEW, A_AI_STARTUP,
    A_AI_ONLINE, A_AI_PROVIDER, A_AI_OMODEL, A_AI_OURL, A_AI_OKEY, A_AI_OSPEECH, A_BT_SCAN,
    A_HOST_NT, A_HOST_LINUX, A_SIGN_OUT, A_USER_ADD, A_UNINSTALL0,
    A_STARTUP0 = 200,
    A_PREF0 = 300,              /* settings changed through prefs_set(): see s_pref_names */
    A_USER_ROLE0 = 400,         /* + user index: administrator <-> standard */
    A_USER_DEL0 = 420,          /* + user index: remove the account */
    A_USER_PASS0 = 440,         /* + user index: set a new password */
    A_APT_SRC0 = 500,           /* + APT_SRC_* bit number: a Debian area or suite on/off */
    A_APT_DEL0 = 520,           /* + row: remove an added repository */
    A_APT_ADD = 560, A_APT_UPDATE, A_APT_UPGRADE, A_DPKG_CONFIGURE, A_DPKG_SLIM, A_APT_KEEP,
};
#define APT_EXTRA_MAX 24
static char s_apt_lines[APT_EXTRA_MAX][200], s_apt_files[APT_EXTRA_MAX][64];

static struct {
    wm_window_t *window;
    int page;
    int scroll;
    s_row_t rows[SET_MAX_ROWS]; int nrows;
    int content_h;
    int editing;                                /* row index of the s_field being typed in, -1 */
    char edit[256]; int edit_len;               /* room for an API key (OpenAI keys are ~164) */
    int verified;                               /* current password/PIN confirmed this session */
    int verify_open, verify_action;
    char verify_buf[64]; int verify_len;
    char message[96]; uint32_t message_color;
    pkg_info_t pkgs[16]; int npkgs;
} sg;

static const char *const OPT_THEME[] = { "Dark", "Light", "High contrast" };
static const char *const OPT_ACCENT[] = { "Default", "Blue", "Red", "Green", "Gold", "Purple", "Orange" };
static const char *const OPT_WALL[] = { "Theme", "Purple", "Forest", "Sunset", "Graphite", "Ocean" };
static const char *const OPT_SPEED[] = { "Slow", "Normal", "Fast", "Fastest" };
static const char *const OPT_VOICE[] = { "Male", "Female" };
static const char *const OPT_PROVIDER[] = { "Automatic", "OpenAI", "Google", "Groq", "Other", "Ollama (local)" };
/* stored number (ai_online_provider: 0 openai, 1 google, 2 custom, 3 groq, 4 ollama) -> shown choice;
 * "Automatic" is no stored value at all */
static const int PROV_SHOWN[5] = { 1, 2, 4, 3, 5 };
static const char *const OPT_LOCK[] = { "Never", "1 min", "5 min", "15 min", "30 min" };
static const int LOCK_MIN[] = { 0, 1, 5, 15, 30 };

/* ==========================================================================
 * Row builders
 * ========================================================================== */
static s_row_t *s_add(int type, const char *label)
{
    if (sg.nrows >= SET_MAX_ROWS) return &sg.rows[SET_MAX_ROWS - 1];
    s_row_t *r = &sg.rows[sg.nrows++];
    memset(r, 0, sizeof(*r));
    r->type = type;
    r->enabled = 1;
    snprintf(r->label, sizeof(r->label), "%s", label ? label : "");
    return r;
}
static void s_header(const char *t)                  { s_add(R_HEADER, t); }
static void s_note(const char *t)                    { snprintf(s_add(R_NOTE, "")->text, 128, "%s", t); }
static void s_info(const char *l, const char *v)     { snprintf(s_add(R_INFO, l)->text, 128, "%s", v); }
static void s_toggle(const char *l, const char *d, int on, int id)
{
    s_row_t *r = s_add(R_TOGGLE, l); r->value = on; r->id = id; snprintf(r->text, 128, "%s", d ? d : "");
}
static void s_choice(const char *l, const char *const *opts, int n, int cur, int id)
{
    s_row_t *r = s_add(R_CHOICE, l); r->opts = opts; r->nopts = n; r->value = cur; r->id = id;
}
static void s_slider(const char *l, int v, int id)  { s_row_t *r = s_add(R_SLIDER, l); r->value = v; r->id = id; }
static void s_button(const char *l, const char *d, const char *btn, int id, int danger)
{
    s_row_t *r = s_add(R_BUTTON, l); r->id = id; r->danger = danger;
    snprintf(r->text, 128, "%s", d ? d : "");
    r->opts = NULL; r->nopts = 0;
    snprintf(r->label + strlen(r->label), sizeof(r->label) - strlen(r->label), "%c%s", 1, btn);  /* label \1 s_button */
}
static void s_field(const char *l, const char *value, int masked, int id)
{
    s_row_t *r = s_add(R_FIELD, l); r->masked = masked; r->id = id; snprintf(r->text, 128, "%s", value ? value : "");
}
static void s_drive(const char *l, uint64_t used, uint64_t total, const char *detail)
{
    s_row_t *r = s_add(R_DRIVE, l);
    r->value = total ? (int)(used * 100 / total) : 0;
    snprintf(r->text, 128, "%s", detail);
}

static void s_fmt_size(uint64_t b, char *o, size_t n)
{
    if (b >= (1ULL << 30)) snprintf(o, n, "%u.%u GB", (unsigned)(b >> 30), (unsigned)(((b & 0x3FFFFFFF) * 10) >> 30));
    else if (b >= (1ULL << 20)) snprintf(o, n, "%u MB", (unsigned)(b >> 20));
    else snprintf(o, n, "%u KB", (unsigned)((b + 1023) >> 10));
}

static int s_has_device(const char *type, const char *name_part)
{
    static dev_info_t d[48];
    int n = devmgr_list(d, 48);
    for (int i = 0; i < n; i++)
        if ((!type || !strcmp(d[i].type, type)) && (!name_part || strstr(d[i].name, name_part))) return 1;
    return 0;
}

static int s_lock_index(void)
{
    int m = setting_get_int("lock_after_min", 0);
    for (int i = 0; i < 5; i++) if (LOCK_MIN[i] == m) return i;
    return 0;
}

/* ==========================================================================
 * Pages
 * ========================================================================== */
static void s_page_home(void)
{
    char a[64], b[64], c[96];
    drive_info_t dr[8];
    net_info_t ni;
    int nd = storage_list(dr, 8);
    net_get_info(&ni);

    s_header("Your account");
    snprintf(a, sizeof(a), "%s%s%s", account_has_password() ? "Password  " : "", account_has_pin() ? "PIN  " : "",
             assistant_voice_signin() ? "Voice passphrase" : "");
    s_info(account_name(), account_has_sign_in() ? a : "No sign-in set (anyone can use this PC)");
    s_header("This PC");
    setting_get("device_name", b, sizeof(b));
    s_info("Device name", b[0] ? b : "Kryzen-PC");
    if (nd) {
        s_fmt_size(dr[0].free, a, sizeof(a)); s_fmt_size(dr[0].total, b, sizeof(b));
        snprintf(c, sizeof(c), "%s free of %s", a, b);
        s_drive("Storage", dr[0].total - dr[0].free, dr[0].total, c);
    }
    net_format_ip(ni.ip, a, sizeof(a));
    snprintf(c, sizeof(c), "%s%s", net_is_offline() ? "Airplane mode" : ni.configured ? "Connected (Ethernet), " : "Not connected",
             !net_is_offline() && ni.configured ? a : "");
    s_info("Network", c);
    s_header("Quick settings");
    s_toggle("Dark mode", "Switch between the dark and light theme", theme_get_mode() == THEME_DARK, A_THEME);
    s_toggle("Do not disturb", "Notifications go straight to the notification centre", setting_get_int("dnd", 0), A_DND);
}

static void s_page_system(void)
{
    char a[96], b[32], c[32];
    uint64_t total, freef;
    drive_info_t dr[8];
    int nd = storage_list(dr, 8);
    pmm_get_stats(&total, &freef);

    s_header("Host environments");
    s_toggle("Windows NT commands & registry", "dir, copy, tasklist, reg, regedit ... in the Terminal",
             setting_get_int("host_nt", 1), A_HOST_NT);
    s_toggle("Debian Linux layer", "Linux programs, apt and dpkg", setting_get_int("host_linux", 1), A_HOST_LINUX);
    s_header("Display");
    snprintf(a, sizeof(a), "%u x %u, 32-bit colour", fb_get_width(), fb_get_height());
    s_info("Resolution", a);
    s_info("Graphics", s_has_device("Display", NULL) ? "Framebuffer driver (no hardware acceleration)" : "None");
    s_header("Sound");
    s_info("Output", g_kstate.audio_ready ? "AC97 sound card" : "No sound card found");
    s_slider("System volume", setting_get_int("volume", 80), A_VOLUME);
    if (assistant_enabled()) s_slider("Volume of the AI's voice", setting_get_int("voice_volume", 100), A_VOICE_VOL);
    s_info("Microphone", !assistant_mic_wanted() ? "Not in use" : kernel_voice_bridge_connected()
                         ? "Host microphone, through the voice bridge" : "Not connected (start with make run-voice)");
    s_header("Notifications");
    s_toggle("Do not disturb", "Pop-ups are hidden; notifications stay in the notification centre", setting_get_int("dnd", 0), A_DND);
    s_header("Power");
    s_choice("Lock the PC after inactivity", OPT_LOCK, 5, s_lock_index(), A_LOCK_AFTER);
    s_button("Lock now", "Show the sign-in screen", "Lock", A_LOCK_NOW, 0);
    s_button("Restart", "Saves your files, then restarts", "Restart", A_RESTART, 0);
    s_button("Shut down", "Saves your files, then turns the PC off", "Shut down", A_SHUTDOWN, 1);
    s_header("Storage");
    for (int i = 0; i < nd; i++) {
        s_fmt_size(dr[i].total - dr[i].free, b, sizeof(b)); s_fmt_size(dr[i].total, c, sizeof(c));
        snprintf(a, sizeof(a), "%s used of %s  -  %s%s", b, c, dr[i].fs, dr[i].read_only ? ", read-only" : "");
        char lbl[64]; snprintf(lbl, sizeof(lbl), "%s (%s)", dr[i].name, dr[i].device[0] ? dr[i].device : "memory");
        s_drive(lbl, dr[i].total - dr[i].free, dr[i].total, a);
    }
    long trash = vfs_size("/kryzen/trash");
    s_fmt_size(trash > 0 ? (uint64_t)trash : 0, b, sizeof(b));
    snprintf(a, sizeof(a), "Uses %s", b);
    s_button("Recycle Bin", a, "Empty", A_EMPTY_TRASH, 0);
    s_header("Clipboard");
    size_t clen;
    clipboard_get(&clen);
    snprintf(a, sizeof(a), "%u characters copied", (unsigned)clen);
    s_button("Clipboard", a, "Clear", A_CLEAR_CLIP, 0);
    s_header("About");
    setting_get("device_name", a, sizeof(a));
    s_field("Device name", a[0] ? a : "Kryzen-PC", 0, A_DEVICE_NAME);
    sys_cpu_name(a, sizeof(a));
    s_info("Processor", a);
    snprintf(a, sizeof(a), "%u MB usable, %u MB in use", (unsigned)(total >> 8), (unsigned)((total - freef) >> 8));
    s_info("Memory", a);
    sys_format_uptime(a, sizeof(a));
    s_info("Running for", a);
    s_info("System", "Kryzen OS 2026, 64-bit (x86-64), built " __DATE__);
    s_info("Author", "Chris Ryan Kent");
}

static void s_page_devices(void)
{
    static dev_info_t d[48];
    static const char *const st_name[] = { "Working", "No driver", "Not working" };
    int n = devmgr_list(d, 48);
    char a[96];

    s_header("Bluetooth");
    {
        char st[96], nm[64], addr[24], line[96];
        const char *kind;
        int rssi, r = bt_status(st, sizeof(st));
        if (r < 0) s_info("Bluetooth adapter", s_has_device(NULL, "Bluetooth") ? "Found, but it did not start" : "None found on this PC");
        else {
            s_info("Bluetooth adapter", st);
            s_button("Devices nearby", bt_scanning() ? "Looking..." : "Look for phones, headsets, keyboards and other devices",
                     "Scan", A_BT_SCAN, 0);
            for (int i = 0; i < 12 && bt_device(i, nm, sizeof(nm), addr, sizeof(addr), &kind, &rssi) == 0; i++) {
                snprintf(line, sizeof(line), "%s, %s", kind, addr);
                s_info(nm, line);
            }
            s_note("Connecting to (pairing with) Bluetooth devices is not supported yet.");
        }
    }
    s_header("Printers");
    {
        char nm[64], langs[96];
        int can = 0, n = 0;
        for (int i = 0; usb_printer_info(i, nm, sizeof(nm), langs, sizeof(langs), &can) == 0; i++, n++)
            s_info(nm, can ? "Ready to print text" : "Connected; printing needs IPP over USB (not supported yet)");
        if (!n) s_info("Printers", "None connected (USB printers appear here when plugged in)");
    }
    s_header("Mouse");
    s_choice("Pointer speed", OPT_SPEED, 4, setting_get_int("mouse_speed", 2) - 1, A_MOUSE_SPEED);
    s_toggle("Swap left and right buttons", "For left-handed use", setting_get_int("mouse_swap", 0), A_MOUSE_SWAP);
    s_header("USB");
    s_toggle("AutoPlay", "Open This PC when a USB drive is plugged in", setting_get_int("autoplay", 1), A_AUTOPLAY);
    int usb = 0;
    for (int i = 0; i < n; i++) {
        if (strcmp(d[i].type, "USB") || !strncmp(d[i].name, "USB host", 8)) continue;
        snprintf(a, sizeof(a), "%s, %s", d[i].location, st_name[d[i].state % 3]);
        s_info(d[i].name, a);
        usb++;
    }
    if (!usb) s_info("USB devices", "Nothing plugged in");
    s_header("All devices");
    for (int i = 0; i < n; i++) {
        if (!strcmp(d[i].type, "USB") && strncmp(d[i].name, "USB host", 8)) continue;
        snprintf(a, sizeof(a), "%s  -  %s", d[i].type, st_name[d[i].state % 3]);
        s_info(d[i].name, a);
    }
    s_note("Printers, cameras and phones need drivers Kryzen OS does not have yet.");
}

static void s_page_network(void)
{
    net_info_t ni;
    char a[64], b[64];
    net_get_info(&ni);
    s_header("Airplane mode");
    s_toggle("Airplane mode", "Stops all network traffic", net_is_offline(), A_AIRPLANE);
    s_header("Ethernet");
    if (!ni.adapter) {
        s_info("Ethernet", "No supported Ethernet adapter found");
    } else {
        s_info("Status", !net_adapter_enabled() ? "Adapter disabled in Device Manager" : net_is_offline() ? "Off (airplane mode)" : !ni.link ? "Cable unplugged" :
             ni.configured ? "Connected" : "Waiting for an address");
        net_format_ip(ni.ip, a, sizeof(a)); net_format_ip(ni.mask, b, sizeof(b));
        if (ni.configured) { s_info("IP address", a); s_info("Subnet mask", b); }
        net_format_ip(ni.gateway, a, sizeof(a)); net_format_ip(ni.dns, b, sizeof(b));
        if (ni.configured) { s_info("Gateway", a); s_info("DNS server", b); }
        snprintf(a, sizeof(a), "%02x:%02x:%02x:%02x:%02x:%02x", ni.mac[0], ni.mac[1], ni.mac[2], ni.mac[3], ni.mac[4], ni.mac[5]);
        s_info("Physical address (MAC)", a);
        snprintf(a, sizeof(a), "%u received, %u sent", (unsigned)ni.rx_frames, (unsigned)ni.tx_frames);
        s_info("Packets", a);
        s_button("Renew address", "Ask the network (DHCP) for an address again", "Renew", A_RENEW, 0);
    }
    s_header("Wi-Fi");
    s_info("Wi-Fi adapter", s_has_device("Network", "Wireless") ? "Found, but there is no Wi-Fi driver yet" : "None found on this PC");
    s_note("In the virtual machine, the internet comes through Ethernet: your PC's Wi-Fi is shared with it.");
    s_note("VPN, proxy and mobile hotspot are not available yet.");
}

/* Rows that change a setting through prefs_set(): the id is A_PREF0 + the
 * index here; choices pass their option text as the value. */
static const char *const s_pref_names[] = {
    "brightness", "night_light", "night_light_strength", "night_light_auto", "resolution", "screen_off_min",
    "wallpaper", "wallpaper_fit", "wallpaper_color", "transparency", "taskbar_align", "desktop_icons",
    "clock_seconds", "scroll_lines", "mute", "wallpaper_picture",
};
enum { PF_BRIGHT, PF_NIGHT, PF_NIGHT_STR, PF_NIGHT_AUTO, PF_RES, PF_SCREEN_OFF, PF_WALL, PF_FIT, PF_COLOR,
       PF_TRANSP, PF_ALIGN, PF_ICONS, PF_SECONDS, PF_SCROLL, PF_MUTE, PF_PICTURE };
#define A_PF(k) (A_PREF0 + (k))

static const char *const OPT_SCREEN_OFF[] = { "Never", "2 min", "5 min", "10 min", "30 min" };
static const int SCREEN_OFF_MIN[] = { 0, 2, 5, 10, 30 };
static const char *const OPT_FIT[] = { "Fill", "Fit", "Stretch", "Centre", "Tile" };
static const char *const OPT_ALIGN[] = { "Centre", "Left" };
static const char *const OPT_COLORS[] = { "Navy", "Blue", "Teal", "Green", "Purple", "Pink", "Orange", "Graphite", "Black" };
static const char *const COLOR_HEX[] = { "#0A1A3A", "#1E5AA8", "#107C7C", "#1E7A3C", "#5B2A86", "#C2408A", "#C4501E", "#404040", "#000000" };
static const char *const OPT_SCROLL[] = { "1", "3", "5", "10" };
static char s_res_opts[48][16];
static const char *s_res_ptr[48];

static void s_page_display(void)
{
    char a[96];
    s_header("Brightness & colour");
    s_slider("Brightness", setting_get_int("brightness", 100), A_PF(PF_BRIGHT));
    s_toggle("Night light", "Warmer colours, easier on the eyes in the evening", setting_get_int("night_light", 0), A_PF(PF_NIGHT));
    s_slider("Night light strength", setting_get_int("night_light_strength", 50), A_PF(PF_NIGHT_STR));
    s_toggle("Schedule night light", "On automatically from 19:00 to 07:00", setting_get_int("night_light_auto", 0), A_PF(PF_NIGHT_AUTO));
    s_header("Scale & layout");
    int n = fb_mode_count(), cur = 0;
    if (n > 48) n = 48;
    for (int i = 0; i < n; i++) {
        int w, h;
        fb_mode_get(i, &w, &h);
        snprintf(s_res_opts[i], sizeof(s_res_opts[i]), "%dx%d", w, h);
        s_res_ptr[i] = s_res_opts[i];
        if ((uint32_t)w == fb_get_width() && (uint32_t)h == fb_get_height()) cur = i;
    }
    if (n > 1) {
        /* every mode the display offers, four to a row */
        for (int first = 0; first < n; first += 4) {
            int cnt = n - first < 4 ? n - first : 4;
            s_choice(first ? "" : "Display resolution", s_res_ptr + first, cnt,
                     cur >= first && cur < first + cnt ? cur - first : -1, A_PF(PF_RES));
        }
    } else {
        snprintf(a, sizeof(a), "%u x %u (the firmware's mode; this display adapter cannot change it)", fb_get_width(), fb_get_height());
        s_info("Display resolution", a);
    }
    snprintf(a, sizeof(a), "%u x %u, 32-bit colour", fb_get_width(), fb_get_height());
    s_info("Current mode", a);
    s_header("Power");
    int so = setting_get_int("screen_off_min", 0), si = 0;
    for (int i = 0; i < 5; i++) if (SCREEN_OFF_MIN[i] == so) si = i;
    s_choice("Turn the screen off after", OPT_SCREEN_OFF, 5, si, A_PF(PF_SCREEN_OFF));
    s_header("Graphics");
    s_info("Graphics adapter", s_has_device("Display", NULL) ? "Framebuffer driver (no hardware acceleration)" : "None");
}

static void s_page_personal(void)
{
    char a[200];
    s_header("Theme");
    s_choice("Mode", OPT_THEME, 3, (int)theme_get_mode(), A_THEME);
    s_choice("Accent colour", OPT_ACCENT, 7, setting_get_int("accent", 0), A_ACCENT);
    s_toggle("Transparency effects", "See-through taskbar, Start menu and flyouts", setting_get_int("transparency", 1), A_PF(PF_TRANSP));
    s_header("Background");
    s_add(R_WALLS, "Wallpaper")->value = wallpaper_style();
    int st = wallpaper_style();
    if (st == WP_BLOOM) s_choice("Bloom colours", OPT_WALL, 6, setting_get_int("wallpaper", 0), A_WALL);
    if (st == WP_SOLID || st == WP_PICTURE) {
        char c[16];
        prefs_get("wallpaper_color", c, sizeof(c));
        int ci = -1;
        for (int i = 0; i < 9; i++) if (!strcmp(c, COLOR_HEX[i])) ci = i;
        s_choice(st == WP_SOLID ? "Colour" : "Colour around the picture", OPT_COLORS, 9, ci, A_PF(PF_COLOR));
    }
    if (st == WP_PICTURE) s_choice("Fit the picture", OPT_FIT, 5, setting_get_int("wallpaper_fit", 0), A_PF(PF_FIT));
    setting_get("wallpaper_picture", a, sizeof(a));
    s_field("Picture file", a, 0, A_PF(PF_PICTURE));
    s_note(wallpaper_last_error()[0] ? wallpaper_last_error() : "PNG, JPEG or BMP. Or open a picture in Photos and choose Set as wallpaper.");
    s_header("Taskbar");
    s_choice("Taskbar alignment", OPT_ALIGN, 2, setting_get_int("taskbar_align", 0), A_PF(PF_ALIGN));
    s_toggle("24-hour clock", "Otherwise the clock shows AM and PM", sys_clock_24h(), A_CLOCK24);
    s_toggle("Show seconds in the clock", NULL, setting_get_int("clock_seconds", 0), A_PF(PF_SECONDS));
    s_header("Desktop");
    s_toggle("Show desktop icons", NULL, setting_get_int("desktop_icons", 1), A_PF(PF_ICONS));
    int sl = setting_get_int("scroll_lines", 3), sli = 1;
    for (int i = 0; i < 4; i++) if (sh_num(OPT_SCROLL[i], 0) == sl) sli = i;
    s_choice("Mouse wheel scrolls (lines)", OPT_SCROLL, 4, sli, A_PF(PF_SCROLL));
}

static void s_page_apps(void)
{
    char a[96];
    sg.npkgs = pkg_list(sg.pkgs, 16);
    s_header("Installed apps");
    for (int i = 0; i < sg.npkgs && i < 16; i++) {
        snprintf(a, sizeof(a), "Version %s  -  %s", sg.pkgs[i].version, sg.pkgs[i].publisher[0] ? sg.pkgs[i].publisher : "unknown publisher");
        s_button(sg.pkgs[i].title, a, "Uninstall", A_UNINSTALL0 + i, 1);
    }
    if (!sg.npkgs) s_note("No apps installed from packages. Open the Apps app to install some.");
    s_header("Startup");
    s_note("Apps that open automatically after you sign in:");
    for (int i = 0; i < desktop_app_builtin_count(); i++) {
        desktop_app_t *app = desktop_app_get(i);
        char key[48];
        snprintf(key, sizeof(key), "startup_%s", desktop_app_key(i));
        if (!strcmp(desktop_app_key(i), "JARVIS") && !assistant_enabled()) continue;   /* AI off */
        s_toggle(app->name, NULL, setting_get_int(key, 0), A_STARTUP0 + i);
    }
    s_header("Default apps");
    s_info("Text files", "Notepad");
    s_info("Packages (.jpk)", "Apps");
    s_info("Programs", "Terminal");
}

static void s_page_accounts(void)
{
    s_header("Your info");
    s_field("Name", account_name(), 0, A_NAME);
    s_header("Sign-in options");
    if (account_has_password() || account_has_pin())
        s_note(sg.verified ? "Identity confirmed for this session." : "You will be asked for your current PIN or password first.");
    s_field("Password", "", 1, A_PASSWORD);
    if (account_has_password()) s_button("Remove password", "Sign in without a password", "Remove", A_PASSWORD_DEL, 1);
    s_field("PIN (4-12 digits)", "", 1, A_PIN);
    if (account_has_pin()) s_button("Remove PIN", "Sign in without a PIN", "Remove", A_PIN_DEL, 1);
    { char m[128]; snprintf(m, sizeof(m), assistant_enabled() ? "Voice sign-in (a spoken passphrase) is in %s." : "Voice sign-in comes with the AI: set it up in %s.", ai_settings_where()); s_note(m); }
    s_header("Users of this PC");
    int me = user_current(), admin = user_is_admin();
    for (int i = 0; i < user_count(); i++) {
        user_info_t u;
        char d[96];
        if (user_info(i, &u) != 0) continue;
        snprintf(d, sizeof(d), "%s  \x80  uid %d%s", u.admin ? "Administrator" : "Standard user", u.uid, i == me ? "  \x80  you" : "");
        s_info(u.name, d);
        if (!admin || i == me) continue;
        s_button(u.admin ? "Make standard user" : "Make administrator",
                 u.admin ? "Can no longer manage users, disks, devices or apps" : "Can manage users, disks, devices and apps",
                 "Change", A_USER_ROLE0 + i, 0);
        s_field("New password", "", 1, A_USER_PASS0 + i);
        s_button("Remove this user", "Deletes the account and every file in its home folder", "Remove", A_USER_DEL0 + i, 1);
    }
    if (admin) {
        s_field("Add a user (type a name)", "", 0, A_USER_ADD);
        s_note("A new user starts as a standard user with no password, and gets a private home folder and their own settings.");
    } else {
        s_note("Only an administrator can add, change or remove users.");
    }
    s_button("Sign out", "Closes your apps and returns to the sign-in screen", "Sign out", A_SIGN_OUT, 0);
}

static void s_page_time(void)
{
    char clock[16], date[40];
    s_header("Date & time");
    sys_format_clock(clock, sizeof(clock));
    sys_format_date(date, sizeof(date));
    s_info("Time", clock);
    s_info("Date", date);
    s_info("Time source", "The PC's hardware clock");
    s_toggle("24-hour clock", NULL, sys_clock_24h(), A_CLOCK24);
    s_header("Language & region");
    s_info("Language", "English (United States)");
    s_info("Keyboard", "US layout");
    s_header("Speech");
    s_info("Voice bridge", kernel_voice_bridge_connected() ? "Connected" : "Not connected");
    s_info("Voice commands", !assistant_enabled() ? "Off (the AI is off)" : assistant_listening() ? "On" : "Off");
    { char m[128]; snprintf(m, sizeof(m), "Voice commands and the AI's voice are in %s.", ai_settings_where()); s_note(m); }
}

static void s_page_access(void)
{
    s_header("Vision");
    s_toggle("High contrast", "Black, white and yellow, maximum contrast", theme_get_mode() == THEME_HIGH_CONTRAST, A_HC);
    s_header("Hearing and speech");
    s_toggle("Read notifications aloud", "Each notification is spoken", setting_get_int("narrator", 0), A_NARRATOR);
    s_header("Interaction");
    s_choice("Pointer speed", OPT_SPEED, 4, setting_get_int("mouse_speed", 2) - 1, A_MOUSE_SPEED);
    s_toggle("Swap mouse buttons", NULL, setting_get_int("mouse_swap", 0), A_MOUSE_SWAP);
    /* Keyboard shortcuts (desktop/shortcuts.c): one header per group */
    const char *group = "";
    for (int i = 0; i < shortcut_count(); i++) {
        const shortcut_t *sc = shortcut_get(i);
        if (strcmp(sc->group, group)) {
            char hdr[64];
            group = sc->group;
            snprintf(hdr, sizeof(hdr), i ? "Shortcuts: %s" : "Keyboard shortcuts: %s", group);
            s_header(hdr);
        }
        s_info(sc->keys, sc->what);
    }
}

static void s_page_privacy(void)
{
    s_header("Security");
    s_info("Threat level", ui_shell_get_security_label());
    s_info("Sign-in", account_has_sign_in() ? "Required" : "Not set: anyone can use this PC");
    s_info("Account data", "Protected: programs, the AI and the Terminal cannot read it");
    s_info("Disk encryption", "Not available yet: files on the disk are not encrypted");
    s_header("AI");
    s_info("AI", assistant_enabled() ? "On: it can act on this PC" : "Off: no AI has access to this PC");
    s_info("Microphone", assistant_mic_wanted() ? (assistant_listening() ? "Used for voice commands" : "Used for voice sign-in")
                                                : "Not in use");
    { char m[128]; snprintf(m, sizeof(m), "What the AI may do is set in %s.", ai_settings_where()); s_note(m); }
}

/* Where Debian software comes from, and how it is installed: the same
 * files apt and dpkg read (kernel/dpkg.c), so nothing here needs the Terminal. */
static void s_page_software(void)
{
    static const struct { int bit; const char *name, *desc; } areas[] = {
        { APT_SRC_SECURITY,  "Security updates",   "Fixes for security problems (debian-security)" },
        { APT_SRC_UPDATES,   "Stable updates",     "Important fixes between Debian releases (bookworm-updates)" },
        { APT_SRC_CONTRIB,   "Contrib",            "Free software that needs something non-free to work" },
        { APT_SRC_NONFREE,   "Non-free",           "Software with restrictive licences, such as some drivers" },
        { APT_SRC_FIRMWARE,  "Non-free firmware",  "Firmware for Wi-Fi cards, graphics and other devices" },
        { APT_SRC_BACKPORTS, "Backports",          "Newer versions; used only for software Debian 12 does not have" },
    };
    int flags = apt_sources_get();
    s_header("Software sources");
    s_info("Debian 12 (bookworm)", "main: always on");
    for (size_t i = 0; i < sizeof(areas) / sizeof(areas[0]); i++) {
        int b = 0;
        while ((1 << b) != areas[i].bit) b++;
        s_toggle(areas[i].name, areas[i].desc, (flags & areas[i].bit) != 0, A_APT_SRC0 + b);
    }
    s_header("Other repositories");
    int n = apt_extra_list(s_apt_lines, s_apt_files, APT_EXTRA_MAX);
    for (int i = 0; i < n; i++) {
        char d[160];
        snprintf(d, sizeof(d), "in /etc/apt/sources.list.d/%s", s_apt_files[i]);
        char l[64];
        const char *u = strstr(s_apt_lines[i], "://");
        snprintf(l, sizeof(l), "%.60s", u ? u + 3 : s_apt_lines[i]);
        s_button(l, d, "Remove", A_APT_DEL0 + i, 1);
    }
    if (!n) s_note("None. A program's website gives the line to add, starting with deb https://");
    s_field("Add a repository", "", 0, A_APT_ADD);
    s_note("Paste the deb line the vendor gives, e.g. deb https://example.com/apt stable main");
    s_note("Package lists are checked against the repository's Release file over HTTPS;");
    s_note("its signing key is not checked yet, so add only repositories you trust.");
    s_header("Packages");
    s_button("Refresh package lists", "Read what the sources offer now (apt update)", "Refresh", A_APT_UPDATE, 0);
    s_button("Update installed software", "Install newer versions of everything (apt upgrade)", "Update", A_APT_UPGRADE, 0);
    s_button("Finish interrupted installs", "Set up packages left half-installed (dpkg --configure -a)", "Finish", A_DPKG_CONFIGURE, 0);
    s_toggle("Leave out manuals and translations", "Saves disk space; programs work the same", dpkg_slim(), A_DPKG_SLIM);
    s_toggle("Keep downloaded packages", "In /var/cache/apt/archives after installing", apt_keep_debs(), A_APT_KEEP);
    s_note("Progress shows in the Terminal and in Tasks.");
}

static void s_page_update(void)
{
    s_page_software();
    s_header("Kryzen OS");
    s_info("Version", "2026, built " __DATE__);
    s_info("Author", "Chris Ryan Kent");
    s_info("How updates work", "Install a newer system image (make iso), then restart");
    s_note("Automatic updates need an update server, which Kryzen OS does not have yet.");
    s_note("Your files, apps and settings are on the disk and are kept across updates.");
}


/* The AI: off until the user turns it on. Setting it up = choosing what it
 * is called, how it sounds and whether it listens; turning it on gives it
 * the control it always had (every tool, resource management, voice). */
static void s_page_assistant(void)
{
    char a[128];
    int on = assistant_enabled();
    s_header("AI");
    if (kernel_safe_mode()) {
        s_note("Safe Mode: the AI is not available. Restart normally to use it.");
        return;
    }
    s_toggle("AI", on ? "On: it can open and use apps, manage files, settings, processes and resources"
                                : "Off: this PC runs on its own, no AI has access to anything",
             on, A_AI_ON);
    if (!on) {
        s_note("Kryzen OS works fully without an AI. Turn it on whenever you want it to run this PC:");
        s_note("it then gets access to everything on this PC, the way you choose below.");
    }
    s_header(on ? "Name and voice" : "Set it up first (you can change all of this later)");
    s_field(assistant_has_name() ? "Name" : "1. Name it (required)", assistant_has_name() ? assistant_name() : "", 0, A_AI_NAME);
    if (assistant_has_name())
        snprintf(a, sizeof(a), "You call it by this name: \"%s, open Notepad\".", assistant_name());
    else
        snprintf(a, sizeof(a), "Any name you like. It is also the word you say before a voice command, so pick one easy to say.");
    s_note(a);
    s_choice("Voice", OPT_VOICE, 2, assistant_voice_female(), A_AI_VOICE);
    s_button("Hear the voice", "A short sample in the chosen voice", "Play", A_AI_PREVIEW, 0);
    if (on) s_slider("Voice volume", setting_get_int("voice_volume", 100), A_VOICE_VOL);
    s_header("Voice commands");
    snprintf(a, sizeof(a), "Say \"%s\" before a command. The mic is used only while on", assistant_name());
    s_toggle("Voice commands", a, setting_get_int("voice_input", 0), A_VOICE_IN);
    if (setting_get_int("voice_input", 0))
        s_info("Microphone", kernel_voice_bridge_connected() ? "Host microphone, through the voice bridge"
                                                             : "Not connected (start with make run-voice)");
    if (on) {
        s_header("Voice sign-in");
        if (account_has_password() || account_has_pin())
            s_note(sg.verified ? "Identity confirmed for this session." : "You will be asked for your current PIN or password first.");
        s_field("Spoken passphrase", "", 1, A_VOICE);
        if (account_has_voice()) s_button("Remove passphrase", "Turn off voice sign-in", "Remove", A_VOICE_DEL, 1);
        s_note("Say it on the sign-in screen; small mishearings are tolerated. Use three or more words others will not guess.");
        s_note("It works while the AI is on; with the AI off the sign-in screen does not listen.");
    }
    s_toggle("Open when I sign in", "Show the AI's window after each sign-in",
             setting_get_int("startup_JARVIS", 0), A_AI_STARTUP);
    s_header("What it may do");
    s_toggle("Confirm every change", "Also ask before routine changes. Risky actions always need approval.", ai_tools_ask_first(), A_AI_ASK);
    s_toggle("Internet search", "Your questions may be sent to a web search engine", setting_get_int("ai_web", 1), A_AI_WEB);

    /* Concept document 4.4 and 10: memory the owner can see and delete, and
     * a record of what the AI did that they can inspect. */
    s_header("Memory");
    s_toggle("Remember things about me", "Preferences, projects and how you like things done, kept for next time",
             ai_memory_enabled(), A_AI_MEM);
    {
        char lbl[128];
        int n = ai_memory_count();
        if (n == 0)      snprintf(lbl, sizeof(lbl), "Nothing remembered yet");
        else if (n == 1) snprintf(lbl, sizeof(lbl), "1 thing remembered");
        else             snprintf(lbl, sizeof(lbl), "%d things remembered", n);
        s_info("Stored", lbl);
        s_note("See it all with \"memory\" in the Terminal; \"memory forget <number>\" removes one line.");
        if (n) s_button("Delete what it remembers", "Everything the AI has remembered about you", "Delete",
                        A_AI_MEM_CLEAR, 1);
    }
    s_header("Record of what it did");
    {
        int done = 0, failed = 0, refused = 0;
        char lbl[128];
        ai_history_counts(&done, &failed, &refused);
        snprintf(lbl, sizeof(lbl), "%d finished, %d could not be done, %d refused", done, failed, refused);
        s_info("This session", lbl);
        s_note("Every action is filed, approvals and refusals included. See it with \"actions\" in the Terminal.");
        s_button("Delete the record", "The filed history of the AI's actions", "Delete", A_AI_ACT_CLEAR, 1);
    }

    s_header("Online model");
    int online = ai_online_enabled(), prov = setting_get_int("ai_online_provider", 0);
    if (prov < 0 || prov > 4) prov = 0;
    int automatic = ai_online_auto();
    s_toggle("Use an online model", "When this PC is online an online model runs it; offline, the built-in model does",
             online, A_AI_ONLINE);
    if (online) {
        static const char *const slot[] = { "online_key_openai", "online_key_google", "online_key_custom", "online_key_groq",
                                            "online_key_local" };
        char v[96], lbl[160];
        s_choice("Provider", OPT_PROVIDER, 6, automatic ? 0 : PROV_SHOWN[prov], A_AI_PROVIDER);
        if (automatic) {
            snprintf(lbl, sizeof(lbl), "%s%s", ai_online_provider_label(),
                     ai_online_builtin() ? " (built-in key; another provider takes over if it refuses)" : "");
            s_info("In use", lbl);
            s_note("Choose a provider to use your own API key with it.");
        } else {
            if (prov == 2) {
                setting_get("ai_online_url", v, sizeof(v));
                s_field("Service address (OpenAI-compatible, e.g. https://host/v1)", v, 0, A_AI_OURL);
            }
            int has_key = secret_has(slot[prov]);
            snprintf(lbl, sizeof(lbl), "%s API key%s", OPT_PROVIDER[PROV_SHOWN[prov]],
                     has_key ? " (yours, saved; type a new one to replace it, or clear the field to remove it)"
                     : ai_online_has_builtin(prov) ? " (the built-in key is in use; type yours to use it instead)" : "");
            s_field(lbl, "", 1, A_AI_OKEY);
            s_note(prov == 1 ? "Get a key at aistudio.google.com (Get API key). It belongs to your account and is stored"
                   : prov == 3 ? "Get a key at console.groq.com (API Keys). It belongs to your account and is stored"
                   : prov == 2 ? "The service's key. It belongs to your account and is stored"
                               : "Get a key at platform.openai.com (API keys). It belongs to your account and is stored");
            s_note("encrypted on this PC; it is sent only to the provider and never shown again.");
        }
        setting_get("ai_online_model", v, sizeof(v));
        s_field("Model (empty = the provider's best fit, chosen automatically)", v, 0, A_AI_OMODEL);
        int speech_possible = automatic || prov != 2;
        s_toggle("Online voice", !speech_possible ? "Not available for other services" :
                 "The AI hears and speaks with the provider's voice (the built-in voice when offline)",
                 ai_online_speech_enabled() && speech_possible, A_AI_OSPEECH);
        s_info("Online model", ai_online_status());
        s_note("While it is on, your requests, and what the AI reads on screen, in files and in the");
        s_note("Terminal to carry them out, are sent to the provider. Airplane mode keeps everything on this PC.");
        if (ai_online_speech_enabled() && speech_possible) {
            s_note("With the online voice, what the microphone hears is sent to the provider to be turned into");
            s_note("text; only sentences that start with the AI's name (or answer it) are acted on.");
        }
    }
    /* A model on this PC through Ollama: it answers when the internet, the
     * online credit or every service is gone. */
    s_header("Local model (Ollama)");
    {
        char v[160];
        s_toggle("Use a local model", "Answers when no online model can: offline, out of credit, or refused",
                 setting_get_int("ai_local", 0), A_AI_LOCAL);
        setting_get("ai_local_url", v, sizeof(v));
        s_field("Address (empty = http://127.0.0.1:11434/v1, Ollama in this PC's Linux layer)", v, 0, A_AI_LURL);
        setting_get("ai_local_model", v, sizeof(v));
        s_field("Model (empty = the best one installed; \"kryzen\" if it is there)", v, 0, A_AI_LMODEL);
        s_note("Ollama on another computer: http://<its address>:11434/v1 (start it with OLLAMA_HOST=0.0.0.0).");
        s_note("In QEMU, the computer running QEMU is http://10.0.2.2:11434/v1.");
        s_note("Set the model up there with tools/ollama/setup.sh. Nothing you say leaves your own network.");
    }

    if (on) {
        s_header("Status");
        s_info("Language model", ai_host_online() ? ai_host_model() : ai_host_loading() ? "Starting..." : "Offline (built-in commands)");
        s_button("Conversation", "Forget everything said so far", "Clear", A_CLEAR_HISTORY, 0);
    }
}

static void s_build_page(void);

void settings_show_shortcuts(void)
{
    desktop_app_launch(desktop_app_find("Settings"));
    if (!sg.window) return;
    sg.page = P_ACCESS;
    sg.editing = -1;
    sg.scroll = 0;
    s_build_page();
    for (int i = 0; i < sg.nrows; i++)                       /* start at the shortcuts */
        if (sg.rows[i].type == R_HEADER && !strncmp(sg.rows[i].label, "Keyboard shortcuts", 18)) { sg.scroll = sg.rows[i].y; break; }
    wm_set_focused(sg.window);
    desktop_invalidate();
}

void settings_show_assistant(void)
{
    desktop_app_launch(desktop_app_find("Settings"));
    if (!sg.window) return;
    sg.page = P_ASSISTANT;
    sg.scroll = 0;
    sg.editing = -1;
    wm_set_focused(sg.window);
    desktop_invalidate();
}

static void s_build_page(void)
{
    sg.nrows = 0;
    switch (sg.page) {
    case P_HOME: s_page_home(); break;           case P_SYSTEM: s_page_system(); break;
    case P_DISPLAY: s_page_display(); break;
    case P_DEVICES: s_page_devices(); break;     case P_NETWORK: s_page_network(); break;
    case P_PERSONAL: s_page_personal(); break;   case P_APPS: s_page_apps(); break;
    case P_ASSISTANT: s_page_assistant(); break;
    case P_ACCOUNTS: s_page_accounts(); break;   case P_TIME: s_page_time(); break;
    case P_ACCESS: s_page_access(); break;       case P_PRIVACY: s_page_privacy(); break;
    default: s_page_update(); break;
    }
    int y = 0;
    for (int i = 0; i < sg.nrows; i++) {
        s_row_t *r = &sg.rows[i];
        r->h = r->type == R_HEADER ? 40 : r->type == R_NOTE ? 24 : r->type == R_INFO ? 36 : r->type == R_WALLS ? 132 : 58;
        if (r->type == R_HEADER && i == 0) r->h = 30;
        r->y = y;
        y += r->h + (r->type == R_HEADER || r->type == R_NOTE ? 0 : 4);
    }
    sg.content_h = y;
}

/* ==========================================================================
 * Actions
 * ========================================================================== */
static void s_say(const char *msg, uint32_t color)
{
    snprintf(sg.message, sizeof(sg.message), "%s", msg);
    sg.message_color = color;
}

static int s_needs_verify(int id)
{
    return (id == A_PASSWORD || id == A_PASSWORD_DEL || id == A_PIN || id == A_PIN_DEL || id == A_VOICE ||
            id == A_VOICE_DEL || id == A_USER_ADD || (id >= A_USER_ROLE0 && id < A_USER_PASS0 + USER_ACCOUNT_MAX)) &&
           (account_has_password() || account_has_pin()) && !sg.verified;
}

static void s_say(const char *msg, uint32_t color);

static void s_apply_field(int id, const char *text)
{
    char err[96] = "";
    int rc = 0;
    if (id == A_PF(PF_PICTURE)) {
        char msg[200], path[256];
        sh_path(text, path, sizeof(path));
        if (prefs_set("wallpaper", path, msg, sizeof(msg))) s_say(msg, T(DANGER)); else s_say("Wallpaper changed.", T(OK));
        return;
    }
    if (id == A_APT_ADD) {
        char e[120];
        if (!text[0]) return;
        if (apt_extra_add(text, e, sizeof(e)) != 0) s_say(e, T(DANGER));
        else s_say("Added. Refresh package lists to see its software.", T(OK));
        return;
    }
    switch (id) {
    case A_DEVICE_NAME: if (text[0]) setting_set("device_name", text); break;
    case A_AI_OMODEL: { char m[160]; prefs_set("ai_online_model", text, m, sizeof(m)); return; }
    case A_AI_OURL:   { char m[160]; prefs_set("ai_online_url", text, m, sizeof(m)); return; }
    case A_AI_LURL:   { char m[160]; prefs_set("ai_local_url", text, m, sizeof(m)); ai_online_reload(); return; }
    case A_AI_LMODEL: { char m[160]; prefs_set("ai_local_model", text, m, sizeof(m)); ai_online_reload(); return; }
    case A_AI_OKEY: {
        /* Kept in this account's encrypted secrets (kernel/secrets.c). */
        static const char *const slots[] = { "online_key_openai", "online_key_google", "online_key_custom", "online_key_groq",
                                             "online_key_local" };
        int pv = setting_get_int("ai_online_provider", 0);
        const char *slot = slots[pv < 0 || pv > 4 ? 0 : pv];
        if (secret_set(slot, text) != 0) { s_say("The key could not be saved on this PC.", T(DANGER)); return; }
        ai_online_reload();                             /* the model can use it straight away */
        s_say(text[0] ? "API key saved to your account." : "API key removed.", T(OK));
        return;
    }
    case A_AI_NAME: {
        char msg[160];
        if (prefs_set("ai_name", text, msg, sizeof(msg))) s_say(msg, T(DANGER));
        else { snprintf(msg, sizeof(msg), "The AI is now called %s.", assistant_name()); s_say(msg, T(OK)); }
        return;
    }
    case A_NAME:        rc = account_set_name(text); break;
    case A_PASSWORD:    rc = text[0] ? account_set_password(text) : -1; if (text[0] && !rc) s_say("Password saved.", T(OK)); break;
    case A_PIN:         rc = text[0] ? account_set_pin(text, err, sizeof(err)) : -1; if (!rc) s_say("PIN saved.", T(OK)); break;
    case A_VOICE:       rc = text[0] ? account_set_voice(text, err, sizeof(err)) : -1; if (!rc) s_say("Spoken passphrase saved.", T(OK)); break;
    case A_USER_ADD:
        if (text[0]) {
            rc = user_add(text, "", "", "", 0, err, sizeof(err)) < 0;
            if (!rc) s_say("User added. They can sign in from the sign-in screen.", T(OK));
        }
        break;
    default:
        if (id >= A_USER_PASS0 && id < A_USER_PASS0 + USER_ACCOUNT_MAX && text[0]) {
            user_info_t u;
            if (user_info(id - A_USER_PASS0, &u) == 0) {
                rc = user_reset_password(u.name, text, err, sizeof(err));
                if (!rc) s_say("Password set. Their PIN and passphrase were cleared.", T(OK));
            }
        }
        break;
    }
    if (rc && err[0]) s_say(err, T(DANGER));
}

static void s_do_action(int id, int value)
{
    char p[24];
    if (s_needs_verify(id)) { sg.verify_open = 1; sg.verify_action = id; sg.verify_len = 0; sg.verify_buf[0] = 0; return; }

    if (id >= A_PREF0 && id < A_PREF0 + (int)(sizeof(s_pref_names) / sizeof(s_pref_names[0]))) {
        int k = id - A_PREF0;
        char v[24], msg[200];
        const s_row_t *row = NULL;
        for (int i = 0; i < sg.nrows; i++) if (sg.rows[i].id == id) row = &sg.rows[i];
        if (k == PF_BRIGHT) snprintf(v, sizeof(v), "%d", value < 10 ? 10 : value);
        else if (k == PF_SCREEN_OFF) snprintf(v, sizeof(v), "%d", SCREEN_OFF_MIN[value]);
        else if (k == PF_FIT) snprintf(v, sizeof(v), "%s", wallpaper_fit_name(value));
        else if (k == PF_ALIGN) snprintf(v, sizeof(v), "%s", value ? "left" : "center");
        else if (k == PF_COLOR) snprintf(v, sizeof(v), "%s", COLOR_HEX[value]);
        else if (k == PF_WALL) snprintf(v, sizeof(v), "%s", wallpaper_style_name(value));
        else if (row && row->type == R_CHOICE) snprintf(v, sizeof(v), "%s", row->opts[value]);
        else if (row && row->type == R_TOGGLE) snprintf(v, sizeof(v), "%s", value ? "on" : "off");
        else snprintf(v, sizeof(v), "%d", value);
        if (prefs_set(s_pref_names[k], v, msg, sizeof(msg))) s_say(msg, T(DANGER));
        return;
    }
    if (id >= A_APT_SRC0 && id < A_APT_SRC0 + 8) {
        int bit = 1 << (id - A_APT_SRC0);
        int f = apt_sources_get() ^ bit;
        if (apt_sources_set(f | APT_SRC_MAIN) != 0) s_say("Could not save the software sources.", T(DANGER));
        else s_say("Saved. Refresh package lists to use the change.", T(OK));
        return;
    }
    if (id >= A_APT_DEL0 && id < A_APT_DEL0 + APT_EXTRA_MAX) {
        int i = id - A_APT_DEL0;
        if (apt_extra_remove(s_apt_files[i], s_apt_lines[i]) != 0) s_say("Could not remove that repository.", T(DANGER));
        else s_say("Removed. Refresh package lists to use the change.", T(OK));
        return;
    }
    if (id == A_APT_UPDATE || id == A_APT_UPGRADE || id == A_DPKG_CONFIGURE) {
        char *upd[] = { "apt", "update", NULL }, *upg[] = { "apt", "upgrade", "-y", NULL }, *cfg[] = { "dpkg", "--configure", "-a", NULL };
        uint32_t pid = id == A_APT_UPDATE ? dpkg_start(2, upd, "/kryzen/data") : id == A_APT_UPGRADE ? dpkg_start(3, upg, "/kryzen/data")
                                          : dpkg_start(3, cfg, "/kryzen/data");
        s_say(pid ? "Started: progress shows in the Terminal." : "apt is busy with another job; try again when it finishes.", pid ? T(OK) : T(DANGER));
        return;
    }
    if (id == A_DPKG_SLIM) { dpkg_set_slim(!dpkg_slim()); return; }
    if (id == A_APT_KEEP)  { apt_set_keep_debs(!apt_keep_debs()); return; }
    switch (id) {
    case A_THEME:
        if (sg.page == P_HOME) value = theme_get_mode() == THEME_DARK ? THEME_LIGHT : THEME_DARK;
        theme_set_mode((theme_mode_t)value); setting_set_int("theme", value); break;
    case A_HC: {
        int v = theme_get_mode() == THEME_HIGH_CONTRAST ? THEME_DARK : THEME_HIGH_CONTRAST;
        theme_set_mode((theme_mode_t)v); setting_set_int("theme", v); break;
    }
    case A_ACCENT:      theme_set_accent(value); setting_set_int("accent", value); break;
    case A_WALL:        theme_set_wallpaper(value); setting_set_int("wallpaper", value); break;
    case A_CLOCK24:     sys_set_clock_24h(!sys_clock_24h()); setting_set_int("clock_24h", sys_clock_24h()); break;
    case A_DND:         setting_set_int("dnd", !setting_get_int("dnd", 0)); break;
    case A_NARRATOR:    setting_set_int("narrator", !setting_get_int("narrator", 0)); break;
    case A_VOICE_IN:    { char m[96]; prefs_set("voice_input", setting_get_int("voice_input", 0) ? "off" : "on", m, sizeof(m)); break; }
    case A_AI_ON: {
        char m[96];
        prefs_set("ai_enabled", assistant_enabled() ? "off" : "on", m, sizeof(m));
        if (!assistant_has_name()) { s_say("Give the AI a name first (type it in Name, then Save).", T(DANGER)); break; }
        s_say(assistant_enabled() ? "The AI is on." : "The AI is off. This PC runs on its own.", T(OK));
        break;
    }
    case A_AI_VOICE: {
        char m[96];
        prefs_set("ai_voice", value ? "female" : "male", m, sizeof(m));
        break;
    }
    case A_AI_PREVIEW: {
        char line[128];
        desktop_send_host_prefs();                     /* the host speaks with the chosen voice */
        if (assistant_has_name()) snprintf(line, sizeof(line), "Hello, I'm %s. This is how I will sound.", assistant_name());
        else snprintf(line, sizeof(line), "Hello. This is how I will sound.");
        tts_speak(line, strlen(line));
        break;
    }
    case A_AI_ONLINE:   { char m[96]; prefs_set("ai_online", ai_online_enabled() ? "off" : "on", m, sizeof(m)); break; }
    case A_AI_PROVIDER: {
        static const char *const shown[6] = { "", "openai", "google", "groq", "custom", "ollama" };
        char m[96];
        if (value <= 0 || value > 5) { setting_set("ai_online_provider", ""); ai_online_reload(); desktop_send_host_prefs(); }
        else prefs_set("ai_online_provider", shown[value], m, sizeof(m));
        break;
    }
    case A_BT_SCAN:     s_say(bt_scan() == 0 ? "Looking for Bluetooth devices for about 12 seconds." : "The Bluetooth adapter is not ready.", T(OK)); break;
    case A_AI_OSPEECH:  { char m[96]; prefs_set("ai_online_speech", ai_online_speech_enabled() ? "off" : "on", m, sizeof(m)); break; }
    case A_AI_STARTUP:  setting_set_int("startup_JARVIS", !setting_get_int("startup_JARVIS", 0)); break;
    case A_AI_ASK:      ai_tools_set_ask_first(!ai_tools_ask_first()); setting_set_int("ai_ask_first", ai_tools_ask_first()); break;
    case A_AI_WEB:      setting_set_int("ai_web", !setting_get_int("ai_web", 1)); desktop_send_host_prefs(); break;
    case A_AI_MEM:      setting_set_int("ai_memory", !ai_memory_enabled()); break;
    case A_AI_LOCAL:    setting_set_int("ai_local", !setting_get_int("ai_local", 0)); ai_online_reload(); break;
    case A_AI_MEM_CLEAR: { char e[96]; ai_memory_forget(0, e, sizeof(e)); } break;
    case A_AI_ACT_CLEAR: ai_history_clear(); break;
    case A_VOLUME:      audio_set_volume(value); setting_set_int("volume", value); break;
    case A_VOICE_VOL:   setting_set_int("voice_volume", value); desktop_send_host_prefs(); break;
    case A_MOUSE_SPEED: setting_set_int("mouse_speed", value + 1); desktop_apply_settings(); break;
    case A_MOUSE_SWAP:  setting_set_int("mouse_swap", !setting_get_int("mouse_swap", 0)); desktop_apply_settings(); break;
    case A_AUTOPLAY:    setting_set_int("autoplay", !setting_get_int("autoplay", 1)); break;
    case A_AIRPLANE:    net_set_offline(!net_is_offline()); setting_set_int("airplane", net_is_offline()); desktop_send_host_prefs(); break;
    case A_RENEW:       net_renew(); s_say("Asked the network for a new address.", T(OK)); break;
    case A_LOCK_AFTER:  setting_set_int("lock_after_min", LOCK_MIN[value]); break;
    case A_LOCK_NOW:    desktop_lock(); break;
    case A_RESTART:     desktop_system_restart(); break;
    case A_SHUTDOWN:    desktop_system_shutdown(); break;
    case A_EMPTY_TRASH: file_explorer_empty_trash(); break;
    case A_CLEAR_CLIP:  clipboard_set("", 0); break;
    case A_CLEAR_HISTORY:
        ui_shell_clear_lines();
        ai_host_pref("forget");
        s_say("The conversation was cleared.", T(OK));
        break;
    case A_PASSWORD_DEL: account_set_password(""); s_say("Password removed.", T(OK)); break;
    case A_PIN_DEL:      { char e[8]; account_set_pin("", e, sizeof(e)); s_say("PIN removed.", T(OK)); break; }
    case A_VOICE_DEL:    { char e[8]; account_set_voice("", e, sizeof(e)); s_say("Voice sign-in removed.", T(OK)); break; }
    case A_HOST_NT:      setting_set_int("host_nt", !setting_get_int("host_nt", 1)); break;
    case A_HOST_LINUX:   setting_set_int("host_linux", !setting_get_int("host_linux", 1)); break;
    case A_SIGN_OUT:     desktop_sign_out(); return;
    default:
        if (id >= A_USER_ROLE0 && id < A_USER_DEL0 + USER_ACCOUNT_MAX) {
            user_info_t u;
            char e[128] = "";
            int del = id >= A_USER_DEL0;
            if (user_info(id - (del ? A_USER_DEL0 : A_USER_ROLE0), &u) == 0) {
                int rc = del ? user_remove(u.name, e, sizeof(e)) : user_set_admin(u.name, !u.admin, e, sizeof(e));
                s_say(rc ? e : del ? "The user was removed." : "The user's role was changed.", rc ? T(DANGER) : T(OK));
            }
            break;
        }
        if (id >= A_UNINSTALL0 && id < A_UNINSTALL0 + 16 && id - A_UNINSTALL0 < sg.npkgs) {
            snprintf(p, sizeof(p), "%s", sg.pkgs[id - A_UNINSTALL0].name);
            s_say(pkg_uninstall(p) == 0 ? "The app was uninstalled." : "The app could not be uninstalled.", T(OK));
        } else if (id >= A_STARTUP0 && id < A_STARTUP0 + 32) {
            char key[48];
            snprintf(key, sizeof(key), "startup_%s", desktop_app_key(id - A_STARTUP0));
            setting_set_int(key, !setting_get_int(key, 0));
        }
        break;
    }
    desktop_invalidate();
}

/* ==========================================================================
 * Drawing
 * ========================================================================== */
static void s_draw_toggle(int x, int y, int on)
{
    fb_fill_rounded_rect(x, y, 44, 22, 11, on ? T(ACCENT) : T(BORDER));
    fb_fill_circle(on ? x + 33 : x + 11, y + 11, 7, on ? T(ACCENT_TEXT) : T(TEXT));
}

static int s_choice_width(const s_row_t *r, int i) { return fb_text_width(r->opts[i]) + 18; }

static void s_draw_row(s_row_t *r, int idx, int x, int y, int w)
{
    char btn[48] = "", *sep;
    if (r->type == R_HEADER) { fb_draw_text_bold(x, y + 14, r->label, T(TEXT)); return; }
    if (r->type == R_NOTE)   { ui_text_fit(x + 4, y + 4, w - 8, r->text, T(TEXT_DIM)); return; }

    fb_fill_rounded_rect(x, y, w, r->h, 6, T(SURFACE));
    if ((sep = strchr(r->label, 1)) != NULL) { snprintf(btn, sizeof(btn), "%s", sep + 1); *sep = 0; }

    if (r->type == R_INFO) {
        fb_draw_text(x + 16, y + 10, r->label, T(TEXT));
        int tw = fb_text_width(r->text), maxw = w / 2;
        ui_text_fit(x + w - 16 - (tw < maxw ? tw : maxw), y + 10, maxw, r->text, T(TEXT_DIM));
        if (sep) *sep = 1;
        return;
    }
    if (r->type != R_DRIVE && r->type != R_WALLS)
        fb_draw_text(x + 16, y + (r->text[0] && r->type != R_FIELD ? 10 : 20), r->label, T(TEXT));
    if (r->text[0] && r->type != R_FIELD && r->type != R_DRIVE)
        ui_text_fit(x + 16, y + 32, w - 300, r->text, T(TEXT_DIM));

    int rx = x + w - 16;
    switch (r->type) {
    case R_TOGGLE:
        fb_draw_text(rx - 44 - 40, y + 20, r->value ? "On" : "Off", T(TEXT_DIM));
        s_draw_toggle(rx - 44, y + 18, r->value);
        break;
    case R_CHOICE: {
        int total = 0;
        for (int i = 0; i < r->nopts; i++) total += s_choice_width(r, i) + 4;
        int cx = rx - total;
        for (int i = 0; i < r->nopts; i++) {
            int cw = s_choice_width(r, i);
            int sel = i == r->value;
            fb_fill_rounded_rect(cx, y + 15, cw, 28, 5, sel ? T(ACCENT) : T(HOVER));
            fb_draw_text(cx + 9, y + 21, r->opts[i], sel ? T(ACCENT_TEXT) : T(TEXT));
            cx += cw + 4;
        }
        break;
    }
    case R_SLIDER: {
        char v[8];
        int sw = 220, sx = rx - sw - 44;
        fb_fill_rounded_rect(sx, y + 27, sw, 4, 2, T(BORDER));
        fb_fill_rounded_rect(sx, y + 27, sw * r->value / 100, 4, 2, T(ACCENT));
        fb_fill_circle(sx + sw * r->value / 100, y + 29, 8, T(ACCENT));
        snprintf(v, sizeof(v), "%d", r->value);
        fb_draw_text(rx - 32, y + 21, v, T(TEXT_DIM));
        break;
    }
    case R_BUTTON: {
        int bw = fb_text_width(btn) + 28;
        ui_button(rx - bw, y + 14, bw, 30, btn, r->danger ? T(DANGER) : T(HOVER), r->danger ? 0x00FFFFFF : T(TEXT));
        break;
    }
    case R_FIELD: {
        int fw = 260, fx = rx - fw - 76;
        int editing = sg.editing == idx;
        const char *shown = editing ? sg.edit : r->text;
        char masked[96];
        if (r->masked) {
            int n = editing ? sg.edit_len : 0;
            for (int i = 0; i < n && i < 95; i++) masked[i] = '*';
            masked[n < 95 ? n : 95] = 0;
            shown = masked;
        }
        fb_fill_rounded_rect(fx, y + 14, fw, 30, 5, T(INPUT));
        fb_draw_rounded_rect(fx, y + 14, fw, 30, 5, editing ? T(ACCENT) : T(BORDER));
        if (shown[0]) ui_text_fit(fx + 8, y + 21, fw - 16, shown, T(TEXT));
        else ui_text_fit(fx + 8, y + 21, fw - 16, r->masked ? (editing ? "" : "Type a new one") : "", T(TEXT_DIM));
        if (editing) fb_fill_rect(fx + 9 + fb_text_width(shown), y + 21, 1, 16, T(TEXT));
        ui_button(rx - 68, y + 14, 68, 30, "Save", editing ? T(ACCENT) : T(HOVER), editing ? T(ACCENT_TEXT) : T(TEXT_DIM));
        break;
    }
    case R_WALLS: {
        fb_draw_text(x + 16, y + 10, r->label, T(TEXT));
        for (int i = 0; i < WP_COUNT; i++) {
            int tx = x + 16 + i * (WP_THUMB_W + 10), ty = y + 36;
            if (tx + WP_THUMB_W > x + w - 8) break;
            const uint32_t *t = wallpaper_thumb(i);
            fb_clip_t c = fb_get_clip();
            uint32_t *fbp = fb_get_base();
            int sw = (int)fb_get_width();
            for (int j = 0; j < WP_THUMB_H; j++) {
                int yy = ty + j;
                if (yy < c.y0 || yy >= c.y1) continue;
                for (int k = 0; k < WP_THUMB_W; k++) {
                    int xx = tx + k;
                    if (xx >= c.x0 && xx < c.x1) fbp[(size_t)yy * sw + xx] = t[j * WP_THUMB_W + k];
                }
            }
            if (i == r->value) {
                fb_draw_rounded_rect(tx - 3, ty - 3, WP_THUMB_W + 6, WP_THUMB_H + 6, 5, T(ACCENT));
                fb_draw_rounded_rect(tx - 2, ty - 2, WP_THUMB_W + 4, WP_THUMB_H + 4, 4, T(ACCENT));
            }
            fb_text(tx + (WP_THUMB_W - fb_text_width_font(wallpaper_style_title(i), FONT_SMALL)) / 2, ty + WP_THUMB_H + 8,
                    wallpaper_style_title(i), i == r->value ? T(TEXT) : T(TEXT_DIM), FONT_SMALL);
        }
        break;
    }
    case R_DRIVE:
        fb_draw_text(x + 16, y + 10, r->label, T(TEXT));
        ui_progress(x + 16, y + 32, w - 32 - 300, 8, r->value, T(BORDER), r->value >= 90 ? T(DANGER) : T(ACCENT));
        ui_text_fit(x + w - 296, y + 28, 280, r->text, T(TEXT_DIM));
        break;
    }
    if (sep) *sep = 1;
}

void settings_draw_callback(wm_window_t *win, uint32_t *framebuffer)
{
    (void)framebuffer;
    int x, y, w, h;
    wm_get_client(win, &x, &y, &w, &h);
    s_build_page();

    /* sidebar */
    fb_fill_rect(x, y, SET_SIDEBAR_W, h, T(SURFACE));
    fb_fill_circle(x + 36, y + 36, 20, T(ACCENT));
    glyph_draw(GLYPH_USER, x + 26, y + 26, 20, T(ACCENT_TEXT), T(ACCENT));
    ui_text_fit(x + 66, y + 22, SET_SIDEBAR_W - 76, account_name(), T(TEXT));
    fb_draw_text(x + 66, y + 40, "Local account", T(TEXT_DIM));
    for (int i = 0; i < P_COUNT; i++) {
        int iy = y + 76 + i * 34;
        if (iy + 32 > y + h) break;
        if (sg.page == i) {
            fb_fill_rounded_rect(x + 8, iy, SET_SIDEBAR_W - 16, 32, 5, T(HOVER));
            fb_fill_rounded_rect(x + 8, iy + 9, 3, 14, 1, T(ACCENT));
        }
        icon_draw(s_g_pages[i].icon, x + 20, iy + 8, 16);
        ui_text_fit(x + 46, iy + 8, SET_SIDEBAR_W - 56, i == P_ASSISTANT ? assistant_name() : s_g_pages[i].name, T(TEXT));
    }

    /* page */
    int px = x + SET_SIDEBAR_W, pw = w - SET_SIDEBAR_W;
    fb_fill_rect(px, y, pw, h, T(WINDOW));
    fb_draw_text_scaled(px + 28, y + 18, sg.page == P_ASSISTANT ? assistant_name() : s_g_pages[sg.page].name, T(TEXT), 2);
    if (sg.message[0]) {
        int mw = fb_text_width(sg.message);
        fb_draw_text(px + pw - 28 - mw, y + 26, sg.message, sg.message_color);
    }

    int view_y = y + SET_TITLE_H, view_h = h - SET_TITLE_H;
    int max_scroll = sg.content_h - view_h + 16;
    if (sg.scroll > max_scroll) sg.scroll = max_scroll;
    if (sg.scroll < 0) sg.scroll = 0;

    fb_clip_t saved = fb_get_clip();
    fb_set_clip(px, view_y, pw, view_h);
    for (int i = 0; i < sg.nrows; i++) {
        s_row_t *r = &sg.rows[i];
        int ry = view_y + r->y - sg.scroll;
        if (ry + r->h < view_y || ry > view_y + view_h) continue;
        s_draw_row(r, i, px + 28, ry, pw - 56 - 10);
    }
    fb_restore_clip(saved);

    if (sg.content_h > view_h) {                                   /* scrollbar */
        int th = view_h * view_h / sg.content_h;
        int ty = view_y + (view_h - th) * sg.scroll / (max_scroll > 0 ? max_scroll : 1);
        fb_fill_rounded_rect(px + pw - 10, ty, 6, th, 3, T(BORDER));
    }

    if (sg.verify_open) {                                          /* confirm identity */
        int vw = 380, vh = 170, vx = x + (w - vw) / 2, vy = y + (h - vh) / 2;
        fb_blend_rect(x, y, w, h, 0x00000000, 110);
        fb_fill_rounded_rect(vx, vy, vw, vh, 8, T(BORDER));
        fb_fill_rounded_rect(vx + 1, vy + 1, vw - 2, vh - 2, 7, T(MENU));
        fb_draw_text_bold(vx + 20, vy + 18, "Confirm it's you", T(TEXT));
        fb_draw_text(vx + 20, vy + 44, "Type your current PIN or password.", T(TEXT_DIM));
        char m[64];
        int n = sg.verify_len < 63 ? sg.verify_len : 63;
        for (int i = 0; i < n; i++) m[i] = '*';
        m[n] = 0;
        fb_fill_rounded_rect(vx + 20, vy + 72, vw - 40, 32, 5, T(INPUT));
        fb_draw_rounded_rect(vx + 20, vy + 72, vw - 40, 32, 5, T(ACCENT));
        fb_draw_text(vx + 30, vy + 80, m, T(TEXT));
        fb_fill_rect(vx + 31 + n * 8, vy + 80, 1, 16, T(TEXT));
        if (auth_wait_seconds()) {
            char wmsg[48];
            snprintf(wmsg, sizeof(wmsg), "Wait %d s before trying again.", auth_wait_seconds());
            fb_draw_text(vx + 20, vy + 112, wmsg, T(WARN));
        }
        ui_button(vx + vw - 190, vy + vh - 44, 84, 30, "OK", T(ACCENT), T(ACCENT_TEXT));
        ui_button(vx + vw - 98, vy + vh - 44, 80, 30, "Cancel", T(HOVER), T(TEXT));
    }
}

/* ==========================================================================
 * Input
 * ========================================================================== */
static void s_verify_submit(void)
{
    if (auth_check_typed(sg.verify_buf)) {
        sg.verified = 1;
        sg.verify_open = 0;
        int id = sg.verify_action;
        if (id == A_PASSWORD || id == A_PIN || id == A_VOICE) {
            for (int i = 0; i < sg.nrows; i++)                     /* start typing in that s_field */
                if (sg.rows[i].id == id) { sg.editing = i; sg.edit_len = 0; sg.edit[0] = 0; }
        } else {
            s_do_action(id, 0);
        }
    } else {
        sg.verify_len = 0; sg.verify_buf[0] = 0;
        s_say("That PIN or password is incorrect.", T(DANGER));
    }
}

/* Opens a page by (part of) its name: "display", "network", "personalization" ... */
void settings_show_page(const char *name)
{
    if (!name) return;
    if (!strcmp(name, "display") || !strcmp(name, "resolution") || !strcmp(name, "screen")) { sg.page = P_DISPLAY; sg.scroll = 0; return; }
    if (!strcmp(name, "system") || !strcmp(name, "sound") || !strcmp(name, "power")) { sg.page = P_SYSTEM; sg.scroll = 0; return; }
    if (!strcmp(name, "apt") || !strcmp(name, "repositories") || !strcmp(name, "sources") || !strcmp(name, "dpkg")) { sg.page = P_UPDATE; sg.scroll = 0; return; }
    for (int i = 0; i < P_COUNT; i++) {
        char low[40];
        snprintf(low, sizeof(low), "%s", s_g_pages[i].name);
        for (char *c = low; *c; c++) if (*c >= 'A' && *c <= 'Z') *c = (char)(*c + 32);
        if (strstr(low, name)) { sg.page = i; sg.scroll = 0; return; }
    }
}

void settings_event_callback(wm_window_t *win, wm_input_event_t *ev)
{
    int x, y, w, h;
    wm_get_client(win, &x, &y, &w, &h);
    int pw = w - SET_SIDEBAR_W, view_h = h - SET_TITLE_H;
    if (ev->type == IE_MOUSE_WHEEL) { sg.scroll -= ev->data.mouse.button * 16; if (sg.scroll < 0) sg.scroll = 0; return; }

    if (sg.verify_open) {
        int vw = 380, vh = 170, vx = (w - vw) / 2, vy = (h - vh) / 2;
        if (ev->type == IE_TEXT_INPUT && sg.verify_len < 63) {
            sg.verify_buf[sg.verify_len++] = ev->data.text.ch; sg.verify_buf[sg.verify_len] = 0;
        } else if (ev->type == IE_KEY_DOWN) {
            uint32_t k = ev->data.keyboard.key;
            if (k == WM_KEY_BACKSPACE && sg.verify_len) sg.verify_buf[--sg.verify_len] = 0;
            else if (k == WM_KEY_ENTER) s_verify_submit();
            else if (k == WM_KEY_ESC) sg.verify_open = 0;
        } else if (ev->type == IE_MOUSE_DOWN) {
            int mx = ev->data.mouse.x, my = ev->data.mouse.y;
            if (ui_hit(mx, my, vx + vw - 190, vy + vh - 44, 84, 30)) s_verify_submit();
            else if (ui_hit(mx, my, vx + vw - 98, vy + vh - 44, 80, 30)) sg.verify_open = 0;
        }
        return;
    }

    if (sg.editing >= 0 && (ev->type == IE_TEXT_INPUT || ev->type == IE_KEY_DOWN)) {
        if (ev->type == IE_TEXT_INPUT) {
            char ch = ev->data.text.ch;
            if (ch >= 32 && ch < 127 && sg.edit_len < (int)sizeof(sg.edit) - 2) { sg.edit[sg.edit_len++] = ch; sg.edit[sg.edit_len] = 0; }
            return;
        }
        uint32_t k = ev->data.keyboard.key;
        if (k == WM_KEY_BACKSPACE && sg.edit_len) sg.edit[--sg.edit_len] = 0;
        else if (k == WM_KEY_ESC) sg.editing = -1;
        else if (k == WM_KEY_ENTER) {
            int id = sg.rows[sg.editing].id;
            sg.editing = -1;
            s_apply_field(id, sg.edit);
            memset(sg.edit, 0, sizeof(sg.edit));    /* passwords and keys do not linger */
            sg.edit_len = 0;
        }
        return;
    }

    if (ev->type == IE_KEY_DOWN) {
        uint32_t k = ev->data.keyboard.key;
        if ((ev->data.keyboard.mods & KMOD_CTRL) && (k == WM_KEY_UP || k == WM_KEY_DOWN || k == WM_KEY_PGUP || k == WM_KEY_PGDN)) {
            int d = k == WM_KEY_UP || k == WM_KEY_PGUP ? -1 : 1;     /* previous / next page */
            sg.page = (sg.page + d + P_COUNT) % P_COUNT;
            sg.scroll = 0;
            sg.message[0] = 0;
            return;
        }
        if (k == WM_KEY_DOWN) sg.scroll += 40;
        else if (k == WM_KEY_UP) sg.scroll -= 40;
        else if (k == WM_KEY_PGDN) sg.scroll += view_h - 60;
        else if (k == WM_KEY_PGUP) sg.scroll -= view_h - 60;
        else if (k == WM_KEY_HOME) sg.scroll = 0;
        if (sg.scroll < 0) sg.scroll = 0;
        return;
    }
    if (ev->type != IE_MOUSE_DOWN || ev->data.mouse.button != 1) return;
    int mx = ev->data.mouse.x, my = ev->data.mouse.y;
    sg.message[0] = 0;

    if (mx < SET_SIDEBAR_W) {
        int i = (my - 76) / 34;
        if (my >= 76 && i >= 0 && i < P_COUNT) { sg.page = i; sg.scroll = 0; sg.editing = -1; }
        return;
    }
    if (my < SET_TITLE_H) return;
    s_build_page();
    if (mx > w - 16) {                                             /* scrollbar */
        int max_scroll = sg.content_h - view_h + 16;
        if (max_scroll > 0) sg.scroll = (my - SET_TITLE_H) * max_scroll / (view_h ? view_h : 1);
        return;
    }
    int cx = mx - SET_SIDEBAR_W - 28, cy = my - SET_TITLE_H + sg.scroll, rw = pw - 56 - 10, rx = rw - 16;
    for (int i = 0; i < sg.nrows; i++) {
        s_row_t *r = &sg.rows[i];
        if (cy < r->y || cy >= r->y + r->h || cx < 0 || cx > rw) continue;
        int ly = cy - r->y;
        switch (r->type) {
        case R_TOGGLE:
            if (cx >= rx - 90) s_do_action(r->id, !r->value);
            break;
        case R_WALLS: {
            int k = (cx - 16) / (WP_THUMB_W + 10);
            if (ly >= 30 && ly < 30 + WP_THUMB_H + 24 && k >= 0 && k < WP_COUNT) {
                char msg[200], pic[256];
                setting_get("wallpaper_picture", pic, sizeof(pic));
                if (k == WP_PICTURE && !pic[0]) s_say("Type a picture's path below, or use Photos > Set as wallpaper.", T(WARN));
                else if (k == WP_PICTURE ? prefs_set("wallpaper", pic, msg, sizeof(msg)) : prefs_set("wallpaper", wallpaper_style_name(k), msg, sizeof(msg)))
                    s_say(msg, T(DANGER));
            }
            break;
        }
        case R_CHOICE: {
            int total = 0;
            for (int k = 0; k < r->nopts; k++) total += s_choice_width(r, k) + 4;
            int bx = rx - total;
            for (int k = 0; k < r->nopts; k++) {
                int bw = s_choice_width(r, k);
                if (cx >= bx && cx < bx + bw && ly >= 15 && ly < 43) { s_do_action(r->id, k); break; }
                bx += bw + 4;
            }
            break;
        }
        case R_SLIDER: {
            int sw = 220, sx = rx - sw - 44;
            if (cx >= sx - 8 && cx <= sx + sw + 8) {
                int v = (cx - sx) * 100 / sw;
                s_do_action(r->id, v < 0 ? 0 : v > 100 ? 100 : v);
            }
            break;
        }
        case R_BUTTON: {
            char *sep = strchr(r->label, 1);
            int bw = (sep ? fb_text_width(sep + 1) : 40) + 28;
            if (cx >= rx - bw && ly >= 14 && ly < 44) s_do_action(r->id, 0);
            break;
        }
        case R_FIELD: {
            int fw = 260, fx = rx - fw - 76;
            if (cx >= fx && cx < fx + fw) {
                if (s_needs_verify(r->id)) { s_do_action(r->id, 0); break; }
                sg.editing = i;
                snprintf(sg.edit, sizeof(sg.edit), "%s", r->masked ? "" : r->text);
                sg.edit_len = (int)strlen(sg.edit);
            } else if (cx >= rx - 68 && sg.editing == i) {
                sg.editing = -1;
                s_apply_field(r->id, sg.edit);
                memset(sg.edit, 0, sizeof(sg.edit));
                sg.edit_len = 0;
            }
            break;
        }
        default: break;
        }
        return;
    }
}

wm_window_t *settings_app_open(int x, int y, int w, int h)
{
    memset(&sg, 0, sizeof(sg));
    sg.editing = -1;
    wm_window_t *win = wm_create_window("Settings", x, y, w, h, WS_DEFAULT, settings_draw_callback, settings_event_callback);
    if (!win) return NULL;
    win->icon = ICON_GEAR;
    win->min_w = 760;
    win->min_h = 420;
    sg.window = win;
    return win;
}
