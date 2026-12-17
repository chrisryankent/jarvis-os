/*
 * =============================================================================
 * Kryzen OS — Control Panel (apps/control_panel.c)
 * Language: C17
 *
 * The classic control panel: every setting of the PC in one place, laid out
 * the way Windows' Control Panel is (researched against Microsoft's Control
 * Panel UX guidelines and the GNOME / KDE settings panels):
 *
 *   Home        the categories, each with its most common tasks as links,
 *               or every item as large or small icons ("View by")
 *   Category    the items of one category with their task links, and the
 *               other categories in a pane on the left
 *   Item        the item's own page: sections of settings (switches,
 *               choices, sliders, fields, buttons), related links on the left
 *   Search      items and tasks matching what is typed in the search box
 *
 * Back / Forward / Up and a clickable address bar move around it. Changes
 * apply at once, as on a hybrid hub page; risky ones (reset, removing users,
 * uninstalling) ask first, and account changes ask for the password.
 *
 * Every item works on the real system: the settings go through prefs_set()
 * (so the Terminal's `set` and the AI change them the same way), the network
 * settings through kernel/net.c (fixed address, DNS, firewall), keyboard
 * mapping through kernel/platform.c, programs through pkg/apt/dpkg, and so
 * on. Nothing here only looks like a setting.
 * =============================================================================
 */

#include "../kernel/kernel.h"
#include "../wm/wm.h"
#include "../desktop/ui.h"
#include <string.h>
#include <stdio.h>

void file_explorer_settings_changed(void);
int  file_explorer_empty_trash(void);
int  kernel_voice_bridge_connected(void);
void desktop_apply_settings(void);
void desktop_send_host_prefs(void);
void prefs_apply_display(void);
int  shell_environment_reload(void);
void shell_environment_set(const char *name, const char *value);
int  lxapps_count(void);
int  lxapps_find(const char *name);
void shell_environment_unset(const char *name);
int  shell_run_in_terminal(const char *command);

/* ==========================================================================
 * Layout
 * ========================================================================== */
#define CP_NAV_H     56
#define CP_STATUS_H  28
#define CP_LEFT_W    232
#define CP_MAX_ROWS  260
#define CP_HITS      320
#define CP_HISTORY   32
#define CP_ROW_MAXW  860

/* symbols drawn on the item tiles: glyph ids below 100, custom ones above */
enum { CS_MOUSE = 100, CS_GLOBE, CS_PRINTER, CS_FONT, CS_CLOCK, CS_SHIELD, CS_APPS, CS_KEY, CS_CALENDAR,
       CS_PLAY, CS_FLAME, CS_SPEAKER, CS_TOOLS, CS_FLAG, CS_PANEL };

enum { CAT_SYSTEM, CAT_NETWORK, CAT_HARDWARE, CAT_PROGRAMS, CAT_ACCOUNTS, CAT_APPEARANCE, CAT_CLOCK, CAT_EASE, CAT_COUNT };

enum {
    I_SYSTEM, I_SECURITY, I_FIREWALL, I_POWER, I_BACKUP, I_FILEHIST, I_ADMIN, I_EVENTS, I_RECOVERY, I_TROUBLE,
    I_AI, I_DEVMGR, I_NETCENTER, I_NETCONN, I_INTERNET, I_DEVICES, I_SOUND, I_MOUSE, I_KEYBOARD, I_AUTOPLAY,
    I_DISPLAY, I_MOBILITY, I_SPEECH, I_PROGRAMS, I_DEFAULTS, I_ACCOUNTS, I_CREDS, I_PERSONAL, I_TASKBAR,
    I_EXPLORER, I_FONTS, I_DATETIME, I_REGION, I_EASE, I_COUNT
};

typedef struct {
    const char *name, *desc;
    uint32_t c1, c2;            /* tile gradient */
    int sym;
} cp_cat_t;

static const cp_cat_t cp_cats[CAT_COUNT] = {
    { "System and Security", "Review your computer's status, back up, firewall, power and recovery", 0x002B6CD9, 0x00174A9E, CS_SHIELD },
    { "Network and Internet", "View network status, change adapter settings and internet options", 0x0018A0C8, 0x00106E9C, CS_GLOBE },
    { "Hardware and Sound", "Devices and printers, sound, mouse, keyboard, display and power", 0x008355D8, 0x005A36A8, CS_SPEAKER },
    { "Programs", "Uninstall programs, Kryzen features and default programs", 0x00D47A1E, 0x00A85512, CS_APPS },
    { "User Accounts", "Change accounts, passwords and stored credentials", 0x00C8458A, 0x00942F66, GLYPH_PROFILE },
    { "Appearance and Personalization", "Theme, taskbar, File Explorer options and fonts", 0x00D04545, 0x009C2C2C, GLYPH_CONTRAST },
    { "Clock and Region", "Date, time, time zone, date formats and keyboard layout", 0x001E9C6A, 0x00137248, CS_CLOCK },
    { "Ease of Access", "Make the PC easier to see, hear and use", 0x002E8FB8, 0x00206A8A, GLYPH_ACCESS },
};

typedef struct {
    const char *name;
    int cat, cat2;
    uint32_t c1, c2;
    int sym;
    const char *desc;
    const char *keys;           /* search words, lower case */
    const char *tasks[4];       /* task links shown under the item */
    const char *task_sec[4];    /* section each task opens at ("@App" opens that app, ">Item" that item) */
    const char *app;            /* opening the item opens this app instead of a page */
} cp_item_t;

static const cp_item_t cp_items[I_COUNT] = {
    [I_SYSTEM]   = { "System", CAT_SYSTEM, -1, 0x002B6CD9, 0x00174A9E, GLYPH_DISPLAY,
                     "Processor, memory, PC name and what is installed",
                     "system about computer name pc name processor cpu ram memory version uptime layers",
                     { "View amount of RAM and processor speed", "Rename this PC", "Environment variables" },
                     { "This PC", "PC name", "@Environment Variables" }, NULL },
    [I_SECURITY] = { "Security and Maintenance", CAT_SYSTEM, -1, 0x00239C58, 0x00187040, CS_SHIELD,
                     "Review the PC's status and fix problems",
                     "security maintenance status check disk scan problems action center health",
                     { "Review your computer's status", "Check the disk for errors", "View device problems" },
                     { NULL, "Maintenance", "Problems" }, NULL },
    [I_FIREWALL] = { "Firewall", CAT_SYSTEM, CAT_NETWORK, 0x00D2582A, 0x00A03C18, CS_FLAME,
                     "Block programs, addresses and ports; answer pings or not",
                     "firewall defender block allow port rule ping icmp outbound inbound",
                     { "Check firewall status", "Allow or block a program", "Turn pings on or off" },
                     { NULL, "Add an outbound rule", "Incoming" }, NULL },
    [I_POWER]    = { "Power Options", CAT_SYSTEM, CAT_HARDWARE, 0x00D9A21E, 0x00A87512, GLYPH_POWER,
                     "Power plans, when the screen turns off and the power buttons",
                     "power plan battery saver performance screen off display off sleep lock shut down restart",
                     { "Choose a power plan", "Change when the display turns off", "Shut down or restart" },
                     { "Power plan", "Plan settings", "Power buttons" }, NULL },
    [I_BACKUP]   = { "Backup and Restore", CAT_SYSTEM, -1, 0x00169C9C, 0x000F7070, GLYPH_HISTORY,
                     "Copy your folders to another drive and get them back",
                     "backup restore copy save files drive usb recover",
                     { "Back up your files", "Restore files from a backup" }, { "Back up", "Restore" }, NULL },
    [I_FILEHIST] = { "File History", CAT_SYSTEM, -1, 0x002A9C78, 0x001C7052, GLYPH_FOLDER_LINE,
                     "Back up your folders automatically, every hour or every day",
                     "file history automatic backup versions schedule",
                     { "Turn on automatic backups" }, { NULL }, NULL },
    [I_ADMIN]    = { "Administrative Tools", CAT_SYSTEM, -1, 0x00586678, 0x003C4858, CS_TOOLS,
                     "Device Manager, Disk Management, Event Viewer, Registry Editor ...",
                     "administrative tools windows tools disk management registry event viewer task manager services computer management",
                     { "Free up disk space", "Manage disks and partitions", "View event logs" },
                     { "Free up disk space", "@Disks", ">Event Viewer" }, NULL },
    [I_EVENTS]   = { "Event Viewer", CAT_SYSTEM, -1, 0x004A5C8C, 0x00344068, GLYPH_LIST,
                     "The system's log: start-up, drivers, network, errors",
                     "event viewer log logs dmesg kernel errors warnings events journal",
                     { "View event logs", "Save the log to a file" }, { NULL, "Log" }, NULL },
    [I_RECOVERY] = { "Recovery", CAT_SYSTEM, -1, 0x005B4FC8, 0x00403698, GLYPH_RESTART,
                     "Reset this PC, keeping or removing your files",
                     "recovery reset factory restore refresh reinstall restart",
                     { "Reset this PC" }, { "Reset this PC" }, NULL },
    [I_TROUBLE]  = { "Troubleshooting", CAT_SYSTEM, -1, 0x00C88A1E, 0x00986612, GLYPH_WARNING,
                     "Find and fix problems with the network, sound, disk and more",
                     "troubleshoot troubleshooting fix problem repair diagnose diagnostic not working internet sound",
                     { "Fix internet connections", "Fix sound problems", "Fix software installs" },
                     { "Internet connections", "Playing sound", "Software installs" }, NULL },
    [I_AI]       = { "AI", CAT_SYSTEM, -1, 0x007B5CFF, 0x004C8CFF, GLYPH_BOLT,
                     "The AI that controls this PC: on or off, voice, model",
                     "ai artificial intelligence model voice controller online assistant",
                     { "Turn the AI on or off" }, { NULL }, NULL },
    [I_DEVMGR]   = { "Device Manager", CAT_HARDWARE, CAT_SYSTEM, 0x00606C80, 0x00444E60, GLYPH_MENU,
                     "Drivers and hardware: enable, disable, update",
                     "device manager drivers hardware devmgmt", { NULL }, { NULL }, "Device Manager" },
    [I_NETCENTER]= { "Network and Sharing Center", CAT_NETWORK, -1, 0x0018A0C8, 0x00106E9C, GLYPH_NET,
                     "Connection status, address, airplane mode and diagnostics",
                     "network sharing center status internet connection ip address airplane ethernet wifi",
                     { "View network status and tasks", "Turn airplane mode on or off", "Test the connection" },
                     { NULL, "Airplane mode", "Connection test" }, NULL },
    [I_NETCONN]  = { "Network Connections", CAT_NETWORK, -1, 0x00208CB0, 0x00166488, CS_GLOBE,
                     "Adapters, fixed IP address and DNS server",
                     "network connections adapter settings ipv4 static ip address dhcp dns gateway subnet mask ncpa",
                     { "Change adapter settings", "Set a fixed IP address", "Change the DNS server" },
                     { NULL, "IPv4 address", "DNS server" }, NULL },
    [I_INTERNET] = { "Internet Options", CAT_NETWORK, -1, 0x002E7FD0, 0x001F5CA0, CS_GLOBE,
                     "Proxy server for programs and the web browser",
                     "internet options proxy browser http https no_proxy connections lan",
                     { "Change the proxy server", "Open the web browser" }, { "Proxy server", "@Tor Browser" }, NULL },
    [I_DEVICES]  = { "Devices and Printers", CAT_HARDWARE, -1, 0x008355D8, 0x005A36A8, CS_PRINTER,
                     "Printers, Bluetooth and everything plugged in",
                     "devices printers bluetooth usb print test page add device scan hardware",
                     { "View devices and printers", "Add a Bluetooth device", "Print a test page" },
                     { NULL, "Bluetooth", "Printers" }, NULL },
    [I_SOUND]    = { "Sound", CAT_HARDWARE, -1, 0x00A04CC8, 0x007A3498, CS_SPEAKER,
                     "Volume, the sound card, test sounds and the microphone",
                     "sound audio volume mute speaker speakers microphone mic recording playback test",
                     { "Adjust system volume", "Test the speakers", "Manage audio devices" },
                     { "Playback", "Playback", "Sound card" }, NULL },
    [I_MOUSE]    = { "Mouse", CAT_HARDWARE, -1, 0x006A5ACD, 0x004A3CA0, CS_MOUSE,
                     "Buttons, double-click speed, pointer speed, wheel",
                     "mouse pointer cursor speed double click swap buttons left handed wheel scroll touchpad",
                     { "Change mouse settings", "Change the double-click speed", "Swap the mouse buttons" },
                     { NULL, "Buttons", "Buttons" }, NULL },
    [I_KEYBOARD] = { "Keyboard", CAT_HARDWARE, CAT_EASE, 0x00506A9C, 0x00364C78, GLYPH_KEYBOARD,
                     "Key repeat, layout and key mapping (remap or turn off keys)",
                     "keyboard key repeat delay rate layout mapping remap map keys swap caps lock disable key scancode shortcuts",
                     { "Change key repeat", "Remap a key", "Keyboard shortcuts" },
                     { "Character repeat", "Key mapping", "Shortcuts" }, NULL },
    [I_AUTOPLAY] = { "AutoPlay", CAT_HARDWARE, -1, 0x002F9C4A, 0x00207034, CS_PLAY,
                     "What happens when a USB drive is plugged in",
                     "autoplay usb drive plug in removable media", { "Change AutoPlay" }, { NULL }, NULL },
    [I_DISPLAY]  = { "Display", CAT_HARDWARE, CAT_APPEARANCE, 0x003A70D8, 0x002650A8, GLYPH_SUN,
                     "Brightness, night light, resolution",
                     "display screen brightness night light resolution monitor colour color warm",
                     { "Adjust screen resolution", "Turn night light on" }, { "Resolution", "Brightness and colour" }, NULL },
    [I_MOBILITY] = { "Mobility Center", CAT_HARDWARE, -1, 0x00287878, 0x001A5656, GLYPH_BOLT,
                     "Brightness, volume and presentation mode in one place",
                     "mobility center presentation mode brightness volume quick laptop",
                     { "Turn presentation mode on" }, { NULL }, NULL },
    [I_SPEECH]   = { "Speech Recognition", CAT_EASE, CAT_HARDWARE, 0x00B04880, 0x0088305E, GLYPH_MIC,
                     "Voice commands, microphone and the spoken voice",
                     "speech recognition voice commands microphone dictation text to speech tts narrator listen",
                     { "Start voice commands", "Hear the voice" }, { NULL, "Text to speech" }, NULL },
    [I_PROGRAMS] = { "Programs and Features", CAT_PROGRAMS, -1, 0x00D47A1E, 0x00A85512, CS_APPS,
                     "Uninstall apps and Debian software; turn Kryzen features on or off",
                     "programs features uninstall remove apps software installed debian packages apt dpkg windows wine tor features add remove",
                     { "Uninstall a program", "Turn Kryzen features on or off", "View installed software" },
                     { "Kryzen apps", "Kryzen features", "Debian software" }, NULL },
    [I_DEFAULTS] = { "Default Programs", CAT_PROGRAMS, -1, 0x00C8642A, 0x00984818, GLYPH_CHECK,
                     "Which app opens each type of file; startup apps",
                     "default programs apps open with file type association extension startup",
                     { "Associate a file type with a program", "Change startup apps" }, { "File types", "Startup apps" }, NULL },
    [I_ACCOUNTS] = { "User Accounts", CAT_ACCOUNTS, -1, 0x00C8458A, 0x00942F66, GLYPH_PROFILE,
                     "Your name, password and PIN; the other users of this PC",
                     "user accounts password pin name account type administrator standard add user remove user sign out",
                     { "Change your password", "Change account type", "Add a user" },
                     { "Sign-in options", "Users of this PC", "Users of this PC" }, NULL },
    [I_CREDS]    = { "Credential Manager", CAT_ACCOUNTS, -1, 0x00A85CC8, 0x00803CA0, CS_KEY,
                     "Keys and passwords saved for your account",
                     "credential manager passwords keys api key saved secrets vault",
                     { "Manage stored credentials" }, { NULL }, NULL },
    [I_PERSONAL] = { "Personalization", CAT_APPEARANCE, -1, 0x00D04545, 0x009C2C2C, GLYPH_CONTRAST,
                     "Theme, accent colour, wallpaper, transparency",
                     "personalization theme dark light mode accent colour color wallpaper background transparency",
                     { "Change the theme", "Change the desktop background" }, { "Theme", "Background" }, NULL },
    [I_TASKBAR]  = { "Taskbar and Navigation", CAT_APPEARANCE, -1, 0x00384C68, 0x00243448, GLYPH_SQUARE,
                     "Taskbar alignment, pinned apps, clock, notifications",
                     "taskbar navigation start menu pinned pin clock seconds alignment notifications do not disturb",
                     { "Pin or unpin apps", "Change the clock" }, { "Pinned apps", "Clock" }, NULL },
    [I_EXPLORER] = { "File Explorer Options", CAT_APPEARANCE, -1, 0x00D9A830, 0x00A87C1C, GLYPH_FOLDER_LINE,
                     "Hidden files, file name extensions, default view",
                     "file explorer options folder options hidden files extensions view checkboxes preview pane",
                     { "Show hidden files and folders", "Show file name extensions" }, { "View", "View" }, NULL },
    [I_FONTS]    = { "Fonts", CAT_APPEARANCE, -1, 0x00505050, 0x00303030, CS_FONT,
                     "The system's fonts and fonts for Linux and Windows programs",
                     "fonts font typeface ttf otf install font preview",
                     { "Preview fonts", "Install a font" }, { "System fonts", "Install a font" }, NULL },
    [I_DATETIME] = { "Date and Time", CAT_CLOCK, -1, 0x001E9C6A, 0x00137248, CS_CLOCK,
                     "Set the date, time and time zone; internet time",
                     "date time clock time zone timezone internet time ntp sync set time 24 hour",
                     { "Set the time and date", "Change the time zone", "Synchronize with internet time" },
                     { "Set the date and time", "Time zone", "Internet time" }, NULL },
    [I_REGION]   = { "Region", CAT_CLOCK, -1, 0x00249C9C, 0x00187070, CS_FLAG,
                     "Date formats, first day of the week, keyboard layout",
                     "region regional language format date format week monday sunday keyboard layout locale",
                     { "Change date formats", "Change the keyboard layout" }, { "Formats", "Keyboard layout" }, NULL },
    [I_EASE]     = { "Ease of Access Center", CAT_EASE, -1, 0x002E8FB8, 0x00206A8A, GLYPH_ACCESS,
                     "High contrast, notifications read aloud, easier mouse and keyboard",
                     "ease of access accessibility high contrast narrator read aloud vision hearing mouse keyboard reduce motion",
                     { "Optimize visual display", "Read notifications aloud" }, { "Vision", "Hearing" }, NULL },
};

/* Category home: the most common tasks of each category (item, section). */
static const struct { int item; const char *label, *sec; } cp_cat_tasks[CAT_COUNT][3] = {
    [CAT_SYSTEM]     = { { I_SECURITY, "Review your computer's status", NULL }, { I_BACKUP, "Back up your computer", NULL },
                         { I_FIREWALL, "Check firewall status", NULL } },
    [CAT_NETWORK]    = { { I_NETCENTER, "View network status and tasks", NULL }, { I_NETCONN, "Change adapter settings", NULL },
                         { I_INTERNET, "Set a proxy server", "Proxy server" } },
    [CAT_HARDWARE]   = { { I_DEVICES, "View devices and printers", NULL }, { I_SOUND, "Adjust system volume", "Playback" },
                         { I_KEYBOARD, "Remap a key", "Key mapping" } },
    [CAT_PROGRAMS]   = { { I_PROGRAMS, "Uninstall a program", "Kryzen apps" }, { I_DEFAULTS, "Choose default programs", NULL },
                         { -1, NULL, NULL } },
    [CAT_ACCOUNTS]   = { { I_ACCOUNTS, "Change account type", "Users of this PC" }, { I_CREDS, "Manage stored credentials", NULL },
                         { -1, NULL, NULL } },
    [CAT_APPEARANCE] = { { I_PERSONAL, "Change the theme", "Theme" }, { I_EXPLORER, "Show hidden files and folders", "View" },
                         { I_TASKBAR, "Customize the taskbar", NULL } },
    [CAT_CLOCK]      = { { I_REGION, "Change date, time or number formats", "Formats" }, { I_DATETIME, "Set the time and date", NULL },
                         { -1, NULL, NULL } },
    [CAT_EASE]       = { { I_EASE, "Optimize visual display", "Vision" }, { I_SPEECH, "Start voice commands", NULL },
                         { -1, NULL, NULL } },
};

/* ==========================================================================
 * State
 * ========================================================================== */
enum { V_HOME, V_CAT, V_ITEM, V_SEARCH };
enum { VB_CATEGORY, VB_LARGE, VB_SMALL };

enum { CPR_HDR, CPR_INFO, CPR_TOGGLE, CPR_CHOICE, CPR_SLIDER, CPR_FIELD, CPR_BUTTON, CPR_NOTE, CPR_LINK, CPR_BAR, CPR_MONO, CPR_FONT, CPR_KEYMAP, CPR_BIGCLOCK };

typedef struct {
    int type, id, value, min, max, danger, masked, enabled, font;
    int sym; uint32_t c1;                       /* CPR_LINK: small tile */
    char label[72], text[160], btn[28];
    const char *const *opts; int nopts;
    int y, h, card;                             /* layout */
} cp_row_t;

typedef struct { int view, cat, item, scroll; } cp_loc_t;

/* clickable regions found while drawing, in client coordinates */
enum { H_NONE, H_BACK, H_FWD, H_UP, H_CRUMB, H_SEARCH, H_SEARCH_CLEAR, H_VIEWBY, H_CAT, H_ITEM, H_TASK, H_CATTASK,
       H_ROW, H_ROWOPT, H_ROWBTN, H_ROWFIELD, H_ROWSLIDER, H_DLG_OK, H_DLG_CANCEL, H_DLG_FIELD, H_HOMELINK, H_REFRESH,
       H_FIELD_SAVE, H_LEFTAPP, H_LIST_ITEM, H_LIST_CLOSE };
typedef struct { int x, y, w, h, kind, a, b; } cp_hit_t;

typedef struct {
    wm_window_t *window;
    cp_loc_t loc;
    cp_loc_t back[CP_HISTORY]; int nback;
    cp_loc_t fwd[CP_HISTORY]; int nfwd;
    int viewby;
    char search[64]; int search_len, search_focus;
    const char *goto_sec;                       /* scroll to this section after the next build */
    cp_row_t rows[CP_MAX_ROWS]; int nrows;
    int content_h, view_h;
    cp_hit_t hits[CP_HITS]; int nhits;
    int mx, my, hover_kind, hover_a, hover_b;
    int edit_id; char edit[200]; int edit_len;  /* field being typed in (row id), -1 */
    int drag_id;                                /* slider being dragged (row id), -1 */
    int drag_x, drag_w, drag_min, drag_max;
    int menu_row;                               /* row id whose dropdown is open */
    char msg[160]; uint32_t msg_color; uint64_t msg_tick;
    int verified;
    /* dialog */
    struct {
        int open, masked, has_field, action, arg, danger;
        int check;                              /* 0 none, 1 your password, 2 an administrator's, 3 the word ERASE */
        char title[64], text[3][120], ok[28], field[128]; int flen;
        char err[120];
    } dlg;
    int pending_action, pending_value;          /* waiting for the password */
    char pending_text[200];
    int confirmed;                              /* the dialog said yes: do it now */
    struct { const char *const *opts; int n, scroll, action, cur, rx, ry, rw, rh; char title[72]; } list;   /* the list dialog */
    int drag_val;                               /* the slider's value while it is dragged */
    int last_hover;                             /* hit under the mouse at the last move */
} cp_state_t;

/* One state per Control Panel window; `cp` is the window being drawn or
 * handled (cp_bind). */
#define CP_WINDOWS 8
static cp_state_t cp_store[CP_WINDOWS];
static cp_state_t *cpi = &cp_store[0];
#define cp (*cpi)

static void cp_say(uint32_t color, const char *fmt, ...) __attribute__((format(printf, 2, 3)));
#include <stdarg.h>
static void cp_say(uint32_t color, const char *fmt, ...)
{
    va_list ap;
    va_start(ap, fmt);
    vsnprintf(cp.msg, sizeof(cp.msg), fmt, ap);
    va_end(ap);
    cp.msg_color = color;
    cp.msg_tick = g_kstate.uptime_ticks;
    desktop_invalidate();
}
#define CP_OK  T(OK)
#define CP_ERR T(DANGER)

static int cp_lower_has(const char *hay, const char *needle)
{
    if (!needle[0]) return 1;
    size_t nl = strlen(needle);
    for (const char *h = hay; *h; h++) {
        size_t i = 0;
        for (; i < nl && h[i]; i++) {
            char a = h[i], b = needle[i];
            if (a >= 'A' && a <= 'Z') a = (char)(a + 32);
            if (b >= 'A' && b <= 'Z') b = (char)(b + 32);
            if (a != b) break;
        }
        if (i == nl) return 1;
    }
    return 0;
}

static void cp_fmt_size(uint64_t b, char *o, size_t n)
{
    if (b >= (1ULL << 30)) snprintf(o, n, "%u.%u GB", (unsigned)(b >> 30), (unsigned)(((b & 0x3FFFFFFF) * 10) >> 30));
    else if (b >= (1ULL << 20)) snprintf(o, n, "%u MB", (unsigned)(b >> 20));
    else snprintf(o, n, "%u KB", (unsigned)((b + 1023) >> 10));
}

/* ==========================================================================
 * Row builders (an item's page is rebuilt each frame from the live state)
 * ========================================================================== */
static cp_row_t *cp_add(int type, const char *label)
{
    static cp_row_t spare;
    if (cp.nrows >= CP_MAX_ROWS) { memset(&spare, 0, sizeof(spare)); return &spare; }
    cp_row_t *r = &cp.rows[cp.nrows++];
    memset(r, 0, sizeof(*r));
    r->type = type;
    r->enabled = 1;
    snprintf(r->label, sizeof(r->label), "%s", label ? label : "");
    return r;
}
static void cp_hdr(const char *t) { cp_add(CPR_HDR, t); }
static void cp_note(const char *t) { snprintf(cp_add(CPR_NOTE, "")->text, 160, "%s", t); }
static void cp_mono(const char *t) { snprintf(cp_add(CPR_MONO, "")->text, 160, "%s", t); }
static void cp_info(const char *l, const char *v) { snprintf(cp_add(CPR_INFO, l)->text, 160, "%s", v ? v : ""); }
static cp_row_t *cp_toggle(const char *l, const char *d, int on, int id)
{
    cp_row_t *r = cp_add(CPR_TOGGLE, l);
    r->value = on; r->id = id;
    snprintf(r->text, 160, "%s", d ? d : "");
    return r;
}
static cp_row_t *cp_choice(const char *l, const char *d, const char *const *opts, int n, int cur, int id)
{
    cp_row_t *r = cp_add(CPR_CHOICE, l);
    r->opts = opts; r->nopts = n; r->value = cur; r->id = id;
    snprintf(r->text, 160, "%s", d ? d : "");
    return r;
}
static cp_row_t *cp_slider(const char *l, int v, int lo, int hi, int id)
{
    cp_row_t *r = cp_add(CPR_SLIDER, l);
    r->value = v; r->min = lo; r->max = hi; r->id = id;
    return r;
}
static cp_row_t *cp_button(const char *l, const char *d, const char *btn, int id, int danger)
{
    cp_row_t *r = cp_add(CPR_BUTTON, l);
    r->id = id; r->danger = danger;
    snprintf(r->text, 160, "%s", d ? d : "");
    snprintf(r->btn, sizeof(r->btn), "%s", btn);
    return r;
}
static cp_row_t *cp_field(const char *l, const char *value, int masked, int id)
{
    cp_row_t *r = cp_add(CPR_FIELD, l);
    r->masked = masked; r->id = id;
    snprintf(r->text, 160, "%s", value ? value : "");
    return r;
}
static cp_row_t *cp_link(const char *l, const char *d, int sym, uint32_t color, int id)
{
    cp_row_t *r = cp_add(CPR_LINK, l);
    r->id = id; r->sym = sym; r->c1 = color;
    snprintf(r->text, 160, "%s", d ? d : "");
    return r;
}
static void cp_bar(const char *l, int percent, const char *detail)
{
    cp_row_t *r = cp_add(CPR_BAR, l);
    r->value = percent < 0 ? 0 : percent > 100 ? 100 : percent;
    snprintf(r->text, 160, "%s", detail ? detail : "");
}

/* ==========================================================================
 * Drawing helpers
 * ========================================================================== */
static void cp_hit(int x, int y, int w, int h, int kind, int a, int b)
{
    if (cp.nhits >= CP_HITS) return;
    cp.hits[cp.nhits++] = (cp_hit_t){ x, y, w, h, kind, a, b };
}

static int cp_hovered(int x, int y, int w, int h) { return cp.mx >= x && cp.mx < x + w && cp.my >= y && cp.my < y + h; }

/* A symbol in a size x size box, in colour fg on background bg. */
static void cp_symbol(int sym, int x, int y, int s, uint32_t fg, uint32_t bg)
{
    if (sym < 100) { glyph_draw((glyph_id_t)sym, x, y, s, fg, bg); return; }
    int u = s / 24 > 0 ? s / 24 : 1, cx = x + s / 2, cy = y + s / 2, t = s >= 28 ? 2 : 1;
    switch (sym) {
    case CS_MOUSE:
        fb_draw_rounded_rect(x + 7 * s / 24, y + 3 * s / 24, 10 * s / 24, 18 * s / 24, 5 * s / 24, fg);
        fb_draw_rounded_rect(x + 7 * s / 24 + 1, y + 3 * s / 24 + 1, 10 * s / 24 - 2, 18 * s / 24 - 2, 5 * s / 24 - 1, fg);
        fb_fill_rect(cx - t / 2, y + 5 * s / 24, t, 5 * s / 24, fg);
        break;
    case CS_GLOBE:
        fb_draw_arc(cx, cy, 9 * s / 24, t, 0, 360, fg, 255);
        fb_draw_arc(cx, cy, 9 * s / 24 / 2, t, 0, 360, fg, 160);
        fb_fill_rect(x + 3 * s / 24, cy - t / 2, 18 * s / 24, t, fg);
        fb_fill_rect(cx - t / 2, y + 3 * s / 24, t, 18 * s / 24, fg);
        fb_fill_rect(x + 5 * s / 24, cy - 5 * s / 24, 14 * s / 24, 1, fg);
        fb_fill_rect(x + 5 * s / 24, cy + 5 * s / 24, 14 * s / 24, 1, fg);
        break;
    case CS_PRINTER:
        fb_draw_rect(x + 7 * s / 24, y + 3 * s / 24, 10 * s / 24, 6 * s / 24, fg);
        fb_fill_rounded_rect(x + 3 * s / 24, y + 9 * s / 24, 18 * s / 24, 9 * s / 24, 2 * u, fg);
        fb_fill_rect(x + 7 * s / 24, y + 15 * s / 24, 10 * s / 24, 6 * s / 24, bg);
        fb_draw_rect(x + 7 * s / 24, y + 15 * s / 24, 10 * s / 24, 6 * s / 24, fg);
        break;
    case CS_FONT: {
        int f = s >= 40 ? FONT_TITLE : s >= 24 ? FONT_MEDIUM_BOLD : FONT_UI_BOLD;
        int tw = fb_text_width_font("Aa", f), th = f == FONT_TITLE ? 26 : 16;
        fb_text(cx - tw / 2, cy - th / 2 - (f == FONT_TITLE ? 2 : 0), "Aa", fg, f);
        break;
    }
    case CS_CLOCK:
        fb_draw_arc(cx, cy, 9 * s / 24, t + 1, 0, 360, fg, 255);
        fb_draw_line_aa(cx, cy, cx, cy - 6 * s / 24, t + 1, fg, 255);
        fb_draw_line_aa(cx, cy, cx + 4 * s / 24, cy + 2 * s / 24, t + 1, fg, 255);
        break;
    case CS_SHIELD: {
        int l = x + 5 * s / 24, r = x + 19 * s / 24, top = y + 3 * s / 24, mid = y + 13 * s / 24, bot = y + 21 * s / 24;
        fb_draw_line_aa(l, top + 2 * u, cx, top, t + 1, fg, 255);
        fb_draw_line_aa(cx, top, r, top + 2 * u, t + 1, fg, 255);
        fb_draw_line_aa(l, top + 2 * u, l, mid, t + 1, fg, 255);
        fb_draw_line_aa(r, top + 2 * u, r, mid, t + 1, fg, 255);
        fb_draw_line_aa(l, mid, cx, bot, t + 1, fg, 255);
        fb_draw_line_aa(r, mid, cx, bot, t + 1, fg, 255);
        fb_draw_line_aa(cx - 4 * s / 24, cy, cx - s / 24, cy + 3 * s / 24, t + 1, fg, 255);
        fb_draw_line_aa(cx - s / 24, cy + 3 * s / 24, cx + 4 * s / 24, cy - 3 * s / 24, t + 1, fg, 255);
        break;
    }
    case CS_APPS:
        for (int i = 0; i < 4; i++)
            fb_fill_rounded_rect(x + (4 + (i % 2) * 9) * s / 24, y + (4 + (i / 2) * 9) * s / 24, 7 * s / 24, 7 * s / 24, 2 * u, fg);
        break;
    case CS_KEY:
        fb_draw_arc(x + 8 * s / 24, cy, 4 * s / 24, t + 1, 0, 360, fg, 255);
        fb_fill_rect(x + 12 * s / 24, cy - t / 2 - 1, 9 * s / 24, t + 1, fg);
        fb_fill_rect(x + 17 * s / 24, cy, t + 1, 4 * s / 24, fg);
        fb_fill_rect(x + 20 * s / 24 - t, cy, t + 1, 3 * s / 24, fg);
        break;
    case CS_CALENDAR:
        fb_draw_rect(x + 4 * s / 24, y + 5 * s / 24, 16 * s / 24, 15 * s / 24, fg);
        fb_fill_rect(x + 4 * s / 24, y + 5 * s / 24, 16 * s / 24, 4 * s / 24, fg);
        for (int i = 0; i < 6; i++) fb_fill_rect(x + (7 + (i % 3) * 4) * s / 24, y + (12 + (i / 3) * 4) * s / 24, 2 * u, 2 * u, fg);
        break;
    case CS_PLAY:
        fb_draw_arc(cx, cy, 9 * s / 24, t, 0, 360, fg, 255);
        for (int i = 0; i < 9 * s / 24; i++)
            fb_fill_rect(cx - 3 * s / 24 + i, cy - (9 * s / 24 - i) / 2, 1, 9 * s / 24 - i, fg);
        break;
    case CS_FLAME:          /* firewall: a brick wall */
        for (int row = 0; row < 4; row++)
            for (int col = 0; col < 3; col++) {
                int bx = x + (3 + col * 6 + (row & 1) * 3) * s / 24, by = y + (4 + row * 4) * s / 24;
                int bw = 5 * s / 24;
                if (bx + bw > x + 21 * s / 24) bw = x + 21 * s / 24 - bx;
                if (bw > 0) fb_fill_rect(bx, by, bw, 3 * s / 24, fg);
            }
        break;
    case CS_SPEAKER:
        glyph_draw(GLYPH_VOLUME, x, y, s, fg, bg);
        break;
    case CS_TOOLS:
        glyph_draw(GLYPH_COG, x, y, s, fg, bg);
        break;
    case CS_FLAG:
        fb_fill_rect(x + 5 * s / 24, y + 3 * s / 24, t + 1, 18 * s / 24, fg);
        fb_fill_rect(x + 7 * s / 24, y + 4 * s / 24, 12 * s / 24, 8 * s / 24, fg);
        break;
    case CS_PANEL:
        for (int i = 0; i < 3; i++) {
            int ly = y + (6 + i * 6) * s / 24;
            fb_fill_rect(x + 4 * s / 24, ly, 16 * s / 24, t, fg);
            fb_fill_circle(x + (i == 1 ? 15 : 9) * s / 24, ly + t / 2, 2 * s / 24 + 1, fg);
        }
        break;
    }
}

/* The item / category picture: a rounded gradient tile with a white symbol. */
static void cp_tile(int x, int y, int size, uint32_t c1, uint32_t c2, int sym)
{
    int r = size / 5;
    if (theme_get_mode() == THEME_HIGH_CONTRAST) {
        fb_fill_rounded_rect(x, y, size, size, r, 0x00000000);
        fb_draw_rounded_rect(x, y, size, size, r, 0x00FFFF00);
        cp_symbol(sym, x + size / 6, y + size / 6, size * 2 / 3, 0x00FFFF00, 0x00000000);
        return;
    }
    fb_fill_rounded_rect_grad(x, y, size, size, r, c1, c2, 255);
    fb_blend_rounded_rect(x + 1, y + 1, size - 2, size / 2, r, 0x00FFFFFF, 18);   /* soft top light */
    cp_symbol(sym, x + size / 6, y + size / 6, size * 2 / 3, 0x00FFFFFF, c2);
}

/* Text that is a link: accent colour, underlined when hovered. Returns end x. */
static int cp_link_text(int x, int y, const char *t, int font, int kind, int a, int b)
{
    int w = fb_text_width_font(t, font), h = font == FONT_MEDIUM_BOLD || font == FONT_MEDIUM ? 20 : 17;
    int hov = cp_hovered(x, y - 2, w, h + 2);
    uint32_t col = theme_get_mode() == THEME_HIGH_CONTRAST ? 0x0000FFFF : T(ACCENT);
    fb_text(x, y, t, col, font);
    if (hov) fb_fill_rect(x, y + h - 2, w, 1, col);
    cp_hit(x, y - 2, w, h + 2, kind, a, b);
    return x + w;
}

static void cp_button_draw(int x, int y, int w, int h, const char *label, int primary, int danger, int enabled)
{
    int hov = enabled && cp_hovered(x, y, w, h);
    uint32_t bg = !enabled ? T(SURFACE) : danger ? T(DANGER) : primary ? T(ACCENT) : hov ? T(BORDER) : T(HOVER);
    uint32_t fg = !enabled ? T(TEXT_DIM) : danger ? 0x00FFFFFF : primary ? T(ACCENT_TEXT) : T(TEXT);
    if ((primary || danger) && hov) bg = fb_alpha_blend(0x00FFFFFF, bg, 30);
    fb_fill_rounded_rect(x, y, w, h, 6, bg);
    if (!primary && !danger) fb_draw_rounded_rect(x, y, w, h, 6, T(BORDER));
    ui_text_center(x, y + (h - 16) / 2, w, label, fg);
}

static void cp_keycap(int x, int y, int w, const char *name, int off)
{
    fb_fill_rounded_rect(x, y + 2, w, 30, 6, T(BORDER));
    fb_fill_rounded_rect(x, y, w, 30, 6, off ? T(SURFACE) : T(INPUT));
    fb_draw_rounded_rect(x, y, w, 30, 6, T(BORDER));
    ui_text_center(x, y + 7, w, name, off ? T(TEXT_DIM) : T(TEXT));
}

/* ==========================================================================
 * Row layout and drawing
 * ========================================================================== */
static int cp_row_height(const cp_row_t *r)
{
    switch (r->type) {
    case CPR_HDR:    return 46;
    case CPR_NOTE:   return 30;
    case CPR_INFO:   return 40;
    case CPR_TOGGLE: return r->text[0] ? 60 : 46;
    case CPR_CHOICE: return r->text[0] ? 62 : 52;
    case CPR_SLIDER: return 56;
    case CPR_FIELD:  return 60;
    case CPR_BUTTON: return r->text[0] ? 60 : 48;
    case CPR_LINK:   return 56;
    case CPR_BAR:    return 64;
    case CPR_MONO:   return 20;
    case CPR_FONT:   return r->font == FONT_DISPLAY ? 96 : r->font == FONT_HEADLINE ? 76 : 64;
    case CPR_KEYMAP: return 50;
    case CPR_BIGCLOCK: return 116;
    }
    return 44;
}

static void cp_layout_rows(int y0)
{
    int y = y0, card = 0;
    for (int i = 0; i < cp.nrows; i++) {
        cp_row_t *r = &cp.rows[i];
        if (r->type == CPR_HDR) {
            if (i) y += 10;
            card++;
        }
        r->card = card;
        r->h = cp_row_height(r);
        r->y = y;
        y += r->h;
    }
    cp.content_h = y + 24;
}

static int cp_choice_seg_width(const cp_row_t *r)
{
    int total = 0;
    for (int i = 0; i < r->nopts; i++) total += fb_text_width(r->opts[i]) + 22 + 4;
    return total;
}

static void cp_draw_row(int idx, int x, int y, int w)
{
    cp_row_t *r = &cp.rows[idx];
    int right = x + w - 18, lx = x + 18, mid = y + r->h / 2;
    uint32_t tc = r->enabled ? T(TEXT) : T(TEXT_DIM);

    switch (r->type) {
    case CPR_HDR:
        fb_text(x + 2, y + 18, r->label, T(TEXT), FONT_MEDIUM_BOLD);
        return;
    case CPR_NOTE:
        ui_text_fit(lx, mid - 8, w - 36, r->text, T(TEXT_DIM));
        return;
    case CPR_MONO:
        fb_text(lx, y + 2, r->text, T(TEXT), FONT_MONO);
        return;
    case CPR_INFO: {
        fb_text(lx, mid - 8, r->label, tc, FONT_UI);
        int vw = fb_text_width(r->text), maxw = w * 55 / 100;
        if (vw > maxw) vw = maxw;
        ui_text_fit(right - vw, mid - 8, maxw, r->text, T(TEXT_DIM));
        return;
    }
    case CPR_BIGCLOCK: {
        fb_text(lx, y + 14, r->label, T(TEXT), FONT_LARGE);
        fb_text(lx + 2, y + 62, r->text, T(TEXT_DIM), FONT_SUBHEAD);
        return;
    }
    case CPR_FONT: {
        int fh = r->font == FONT_DISPLAY ? 60 : r->font == FONT_HEADLINE ? 40 : r->font == FONT_LARGE ? 34 : 24;
        fb_text(lx, y + 10, r->label, T(TEXT_DIM), FONT_SMALL);
        fb_text(lx, y + r->h - fh - 8, r->text, T(TEXT), r->font);
        return;
    }
    case CPR_BAR: {
        fb_text(lx, y + 10, r->label, tc, FONT_UI);
        int vw = fb_text_width(r->text);
        ui_text_fit(right - (vw < w / 2 ? vw : w / 2), y + 10, w / 2, r->text, T(TEXT_DIM));
        fb_fill_rounded_rect(lx, y + 38, w - 36, 10, 5, T(HOVER));
        if (r->value) fb_fill_rounded_rect(lx, y + 38, (w - 36) * r->value / 100 < 10 ? 10 : (w - 36) * r->value / 100, 10, 5,
                                           r->value >= 90 ? T(DANGER) : T(ACCENT));
        return;
    }
    default: break;
    }

    /* interactive rows: label (+ description) on the left */
    int textx = lx;
    if (r->type == CPR_LINK && r->sym) {
        cp_tile(lx, mid - 16, 32, r->c1, fb_alpha_blend(0x00000000, r->c1, 60), r->sym);
        textx = lx + 46;
    }
    if (r->type == CPR_KEYMAP) {
        int kw = 150;
        cp_keycap(lx, mid - 15, kw, r->label, 0);
        glyph_draw(GLYPH_ARROW_RIGHT, lx + kw + 14, mid - 9, 18, T(TEXT_DIM), T(SURFACE));
        cp_keycap(lx + kw + 46, mid - 15, kw, r->text, !strcmp(r->text, "(off)"));
        int bw = 90;
        cp_button_draw(right - bw, mid - 15, bw, 30, "Remove", 0, 0, 1);
        cp_hit(right - bw, mid - 15, bw, 30, H_ROWBTN, idx, 0);
        return;
    }
    int has_desc = r->text[0] && r->type != CPR_FIELD;
    int label_font = r->type == CPR_LINK ? FONT_UI_BOLD : FONT_UI;
    fb_text(textx, has_desc ? y + 12 : mid - 8, r->label, tc, label_font);
    int desc_w = w - (textx - x) - 36;
    if (r->type == CPR_TOGGLE) desc_w -= 110;
    else if (r->type == CPR_BUTTON) desc_w -= fb_text_width(r->btn) + 50;
    else if (r->type == CPR_CHOICE) desc_w = w / 2 - 40;
    if (has_desc) ui_text_fit(textx, y + 32, desc_w, r->text, T(TEXT_DIM));

    switch (r->type) {
    case CPR_TOGGLE:
        fb_text(right - 42 - 34, mid - 8, r->value ? "On" : "Off", T(TEXT_DIM), FONT_UI);
        ui_switch(right - 42, mid - 11, r->value, r->enabled ? T(ACCENT) : T(BORDER));
        if (r->enabled) cp_hit(x, y, w, r->h, H_ROW, idx, 0);
        break;
    case CPR_LINK:
        glyph_draw(GLYPH_CHEVRON_RIGHT, right - 14, mid - 7, 14, T(TEXT_DIM), T(SURFACE));
        if (r->enabled) cp_hit(x, y, w, r->h, H_ROW, idx, 0);
        break;
    case CPR_CHOICE: {
        int seg = cp_choice_seg_width(r), avail = w - fb_text_width(r->label) - 80;
        if (r->text[0]) avail = w - 60 - (w / 2 - 40);
        if (seg <= avail && r->nopts <= 6) {
            int cx = right - seg + 4;
            for (int i = 0; i < r->nopts; i++) {
                int cw = fb_text_width(r->opts[i]) + 22, sel = i == r->value;
                int hov = r->enabled && cp_hovered(cx, mid - 15, cw, 30);
                fb_fill_rounded_rect(cx, mid - 15, cw, 30, 6, sel ? T(ACCENT) : hov ? T(BORDER) : T(HOVER));
                fb_text(cx + 11, mid - 8, r->opts[i], sel ? T(ACCENT_TEXT) : tc, FONT_UI);
                if (r->enabled) cp_hit(cx, mid - 15, cw, 30, H_ROWOPT, idx, i);
                cx += cw + 4;
            }
        } else {                                /* too many to show: a drop-down */
            const char *cur = r->value >= 0 && r->value < r->nopts ? r->opts[r->value] : "Choose...";
            int dw = fb_text_width(cur) + 52;
            if (dw < 180) dw = 180;
            if (dw > w / 2) dw = w / 2;
            int dx = right - dw, hov = r->enabled && cp_hovered(dx, mid - 16, dw, 32);
            fb_fill_rounded_rect(dx, mid - 16, dw, 32, 6, hov ? T(HOVER) : T(INPUT));
            fb_draw_rounded_rect(dx, mid - 16, dw, 32, 6, T(BORDER));
            ui_text_fit(dx + 12, mid - 8, dw - 40, cur, tc);
            glyph_draw(GLYPH_CHEVRON_UP, dx + dw - 24, mid - 6, 12, T(TEXT_DIM), T(INPUT));
            if (r->enabled) cp_hit(dx, mid - 16, dw, 32, H_ROWOPT, idx, -1);
        }
        break;
    }
    case CPR_SLIDER: {
        char v[16];
        if (cp.drag_id > 0 && cp.drag_id == r->id) r->value = cp.drag_val;
        int sw = w / 3 < 300 ? w / 3 : 300, sx = right - sw - 52;
        int span = r->max > r->min ? r->max - r->min : 1, pos = (r->value - r->min) * sw / span;
        fb_fill_rounded_rect(sx, mid - 2, sw, 4, 2, T(BORDER));
        fb_fill_rounded_rect(sx, mid - 2, pos, 4, 2, T(ACCENT));
        fb_fill_circle(sx + pos, mid, 9, T(ACCENT));
        fb_fill_circle(sx + pos, mid, 4, T(ACCENT_TEXT));
        snprintf(v, sizeof(v), "%d", r->value);
        fb_text(right - 40, mid - 8, v, T(TEXT_DIM), FONT_UI);
        if (r->enabled) cp_hit(sx - 10, y, sw + 20, r->h, H_ROWSLIDER, idx, sx);
        break;
    }
    case CPR_BUTTON: {
        int bw = fb_text_width(r->btn) + 36;
        cp_button_draw(right - bw, mid - 16, bw, 32, r->btn, 0, r->danger, r->enabled);
        if (r->enabled) cp_hit(right - bw, mid - 16, bw, 32, H_ROWBTN, idx, 0);
        break;
    }
    case CPR_FIELD: {
        int fw = w / 2 > 380 ? 380 : w / 2, fx = right - fw, editing = cp.edit_id == r->id && r->id;
        char shown[200];
        const char *val = editing ? cp.edit : r->text;
        if (r->masked) {
            size_t n = strlen(val);
            if (n > sizeof(shown) - 1) n = sizeof(shown) - 1;
            memset(shown, '*', n); shown[n] = 0;
            if (!editing && !n) snprintf(shown, sizeof(shown), "%s", "");
        } else snprintf(shown, sizeof(shown), "%s", val);
        int bx = editing ? fx - 0 : fx, bwid = editing ? fw - 74 : fw;
        fb_fill_rounded_rect(bx, mid - 16, bwid, 32, 6, T(INPUT));
        fb_draw_rounded_rect(bx, mid - 16, bwid, 32, 6, editing ? T(ACCENT) : T(BORDER));
        if (editing) fb_fill_rect(bx + 6, mid + 14, bwid - 12, 2, T(ACCENT));
        if (!shown[0] && !editing) ui_text_fit(bx + 10, mid - 8, bwid - 20, r->masked ? "Type to set" : "Click to type", T(TEXT_DIM));
        else {
            int tw = fb_text_width(shown), room = bwid - 20;
            const char *s = shown;
            while (editing && tw > room && *s) { s++; tw = fb_text_width(s); }   /* keep the end in view */
            ui_text_fit(bx + 10, mid - 8, room, s, r->enabled ? T(TEXT) : T(TEXT_DIM));
            if (editing) fb_fill_rect(bx + 10 + (tw < room ? tw : room) + 1, mid - 8, 1, 16, T(TEXT));
        }
        if (editing) {
            cp_button_draw(right - 66, mid - 16, 66, 32, "Save", 1, 0, 1);
            cp_hit(right - 66, mid - 16, 66, 32, H_FIELD_SAVE, idx, 0);
        }
        if (r->enabled) cp_hit(bx, mid - 16, bwid, 32, H_ROWFIELD, idx, 0);
        break;
    }
    }
}

static void cp_draw_rows(int x, int w, int top, int bottom, int scroll)
{
    int i = 0;
    while (i < cp.nrows) {
        cp_row_t *r = &cp.rows[i];
        if (r->type == CPR_HDR) {
            int y = r->y - scroll;
            if (y + r->h >= top && y < bottom) cp_draw_row(i, x, y, w);
            i++;
            continue;
        }
        /* one card: the rows up to the next header */
        int j = i;
        while (j < cp.nrows && cp.rows[j].type != CPR_HDR) j++;
        int cy = cp.rows[i].y - scroll, ch = cp.rows[j - 1].y + cp.rows[j - 1].h - cp.rows[i].y;
        int mono = cp.rows[i].type == CPR_MONO;
        if (cy + ch >= top && cy < bottom) {
            fb_fill_rounded_rect(x, cy, w, ch + (mono ? 12 : 0), 8, T(BORDER));
            fb_fill_rounded_rect(x + 1, cy + 1, w - 2, ch - 2 + (mono ? 12 : 0), 7, mono ? T(INPUT) : T(SURFACE));
            for (int k = i; k < j; k++) {
                cp_row_t *rk = &cp.rows[k];
                int ry = rk->y - scroll + (mono ? 6 : 0);
                if (ry + rk->h < top || ry > bottom) continue;
                int hoverable = rk->enabled && (rk->type == CPR_TOGGLE || rk->type == CPR_LINK);
                if (hoverable && cp_hovered(x, ry, w, rk->h))
                    fb_fill_rounded_rect(x + 4, ry + 2, w - 8, rk->h - 4, 6, T(HOVER));
                if (k > i && rk->type != CPR_MONO) fb_fill_rect(x + 16, ry, w - 32, 1, T(BORDER));
                cp_draw_row(k, x, ry, w);
            }
        }
        i = j;
    }
}

/* ==========================================================================
 * Pages
 * ========================================================================== */
static void cp_build_item(int item);           /* the item pages, below */
static int  cp_item_order[I_COUNT];            /* alphabetical, for the icon views */

static void cp_sort_items(void)
{
    for (int i = 0; i < I_COUNT; i++) cp_item_order[i] = i;
    for (int i = 1; i < I_COUNT; i++)
        for (int j = i; j > 0 && strcmp(cp_items[cp_item_order[j]].name, cp_items[cp_item_order[j - 1]].name) < 0; j--) {
            int t = cp_item_order[j]; cp_item_order[j] = cp_item_order[j - 1]; cp_item_order[j - 1] = t;
        }
}

static const char *const CP_VIEWBY[] = { "Category", "Large icons", "Small icons" };

static void cp_chip(int *x, int y, uint32_t dot, const char *text, int item)
{
    int w = fb_text_width(text) + 34, hov = cp_hovered(*x, y, w, 28);
    fb_fill_rounded_rect(*x, y, w, 28, 14, hov ? T(BORDER) : T(HOVER));
    fb_fill_circle(*x + 14, y + 14, 4, dot);
    fb_text(*x + 24, y + 6, text, T(TEXT), FONT_UI);
    cp_hit(*x, y, w, 28, H_ITEM, item, 0);
    *x += w + 8;
}

static int cp_draw_home(int x, int y, int w)
{
    int pad = 28, cx = x + pad, cw = w - pad * 2;
    fb_text(cx, y + 22, "Adjust your computer's settings", T(TEXT), FONT_TITLE);
    /* View by */
    const char *vb = CP_VIEWBY[cp.viewby];
    int dw = fb_text_width(vb) + 44, dx = cx + cw - dw;
    fb_text(dx - fb_text_width("View by:") - 10, y + 30, "View by:", T(TEXT_DIM), FONT_UI);
    int hov = cp_hovered(dx, y + 22, dw, 30);
    fb_fill_rounded_rect(dx, y + 22, dw, 30, 6, hov ? T(HOVER) : T(INPUT));
    fb_draw_rounded_rect(dx, y + 22, dw, 30, 6, T(BORDER));
    fb_text(dx + 12, y + 29, vb, T(ACCENT), FONT_UI_BOLD);
    glyph_draw(GLYPH_CHEVRON_UP, dx + dw - 22, y + 31, 11, T(TEXT_DIM), T(INPUT));
    cp_hit(dx, y + 22, dw, 30, H_VIEWBY, 0, 0);

    /* This PC */
    int sy = y + 70;
    char pc[48], line[120];
    setting_get("device_name", pc, sizeof(pc));
    fb_fill_rounded_rect(cx, sy, cw, 84, 10, T(BORDER));
    fb_fill_rounded_rect(cx + 1, sy + 1, cw - 2, 82, 9, T(SURFACE));
    fb_fill_rounded_rect_grad(cx + 1, sy + 1, cw / 3, 82, 9, fb_alpha_blend(T(ACCENT), T(SURFACE), 40), T(SURFACE), 255);
    cp_tile(cx + 18, sy + 16, 52, 0x003A70D8, 0x005B3FC8, CS_PANEL);
    fb_text(cx + 86, sy + 18, pc[0] ? pc : "Kryzen-PC", T(TEXT), FONT_MEDIUM_BOLD);
    snprintf(line, sizeof(line), "%s  " SYM_BULLET "  Kryzen OS 2026  " SYM_BULLET "  %s", account_name()[0] ? account_name() : "No account",
             user_is_admin() ? "Administrator" : "Standard user");
    ui_text_fit(cx + 86, sy + 44, cw / 2 - 60, line, T(TEXT_DIM));
    {
        net_info_t ni;
        net_get_info(&ni);
        int chip_x = cx + cw / 2 + 10;
        if (chip_x + 360 > cx + cw) chip_x = cx + cw - 360;
        int online = ni.configured && !net_is_offline();
        cp_chip(&chip_x, sy + 28, online ? T(OK) : T(WARN), net_is_offline() ? "Airplane mode" : online ? "Connected" : "Not connected", I_NETCENTER);
        cp_chip(&chip_x, sy + 28, fw_enabled() ? T(OK) : T(DANGER), fw_enabled() ? "Firewall on" : "Firewall off", I_FIREWALL);
        cp_chip(&chip_x, sy + 28, assistant_enabled() ? UI_NEON_VIOLET : T(TEXT_DIM), assistant_enabled() ? "AI on" : "AI off", I_AI);
    }
    int gy = sy + 108;

    if (cp.viewby == VB_CATEGORY) {
        int cols = cw >= 760 ? 2 : 1, colw = (cw - (cols - 1) * 24) / cols, bh = 124;
        for (int c = 0; c < CAT_COUNT; c++) {
            int bx = cx + (c % cols) * (colw + 24), by = gy + (c / cols) * bh;
            int bhov = cp_hovered(bx, by, colw, bh - 12);
            if (bhov) fb_fill_rounded_rect(bx - 8, by - 8, colw + 16, bh - 4, 10, fb_alpha_blend(T(HOVER), T(WINDOW), 140));
            cp_tile(bx, by, 60, cp_cats[c].c1, cp_cats[c].c2, cp_cats[c].sym);
            cp_link_text(bx + 78, by + 2, cp_cats[c].name, FONT_MEDIUM_BOLD, H_CAT, c, 0);
            int ty = by + 30;
            for (int t = 0; t < 3; t++) {
                if (cp_cat_tasks[c][t].item < 0) continue;
                cp_link_text(bx + 78, ty, cp_cat_tasks[c][t].label, FONT_UI, H_CATTASK, c, t);
                ty += 22;
            }
        }
        return gy + ((CAT_COUNT + cols - 1) / cols) * bh - y + 10;
    }
    int large = cp.viewby == VB_LARGE;
    int cellw = large ? 300 : 236, cellh = large ? 72 : 40, cols = cw / cellw;
    if (cols < 1) cols = 1;
    cellw = cw / cols;
    for (int k = 0; k < I_COUNT; k++) {
        int i = cp_item_order[k], bx = cx + (k % cols) * cellw, by = gy + (k / cols) * cellh;
        const cp_item_t *it = &cp_items[i];
        int ts = large ? 44 : 24, hv = cp_hovered(bx, by, cellw - 8, cellh - 6);
        if (hv) fb_fill_rounded_rect(bx - 4, by - 2, cellw - 4, cellh - 4, 8, T(HOVER));
        cp_tile(bx + 4, by + (cellh - 6 - ts) / 2, ts, it->c1, it->c2, it->sym);
        int tx = bx + ts + 18;
        if (large) {
            fb_text(tx, by + 10, it->name, hv ? T(ACCENT) : T(TEXT), FONT_UI_BOLD);
            ui_text_fit(tx, by + 32, cellw - ts - 34, it->desc, T(TEXT_DIM));
        } else ui_text_fit(tx, by + (cellh - 6) / 2 - 8, cellw - ts - 30, it->name, hv ? T(ACCENT) : T(TEXT));
        cp_hit(bx, by, cellw - 8, cellh - 6, H_ITEM, i, 0);
    }
    return gy + ((I_COUNT + cols - 1) / cols) * cellh - y + 16;
}

/* An item with its task links, as on a category page or in search results. */
static int cp_draw_item_entry(int i, int x, int y, int w, const char *filter)
{
    const cp_item_t *it = &cp_items[i];
    cp_tile(x, y, 44, it->c1, it->c2, it->sym);
    cp_link_text(x + 60, y + 2, it->name, FONT_MEDIUM_BOLD, H_ITEM, i, 0);
    int tx = x + 60, ty = y + 28, maxx = x + w;
    int shown = 0;
    for (int t = 0; t < 4 && it->tasks[t]; t++) {
        if (filter && filter[0] && !cp_lower_has(it->tasks[t], filter) && !cp_lower_has(it->name, filter) &&
            !cp_lower_has(it->keys, filter)) continue;
        int tw = fb_text_width(it->tasks[t]);
        if (shown && tx + tw + 30 > maxx) { tx = x + 60; ty += 22; }
        else if (shown) { fb_fill_rect(tx + 10, ty + 3, 1, 12, T(BORDER)); tx += 21; }
        tx = cp_link_text(tx, ty, it->tasks[t], FONT_UI, H_TASK, i, t);
        shown++;
    }
    if (!shown) ui_text_fit(x + 60, ty, w - 60, it->desc, T(TEXT_DIM));
    return ty + 34 - y;
}

static void cp_left_pane(int x, int y, int h, int cur_cat, int cur_item)
{
    fb_fill_rect(x, y, CP_LEFT_W, h, T(SURFACE));
    fb_fill_rect(x + CP_LEFT_W - 1, y, 1, h, T(BORDER));
    int ly = y + 22;
    cp_link_text(x + 22, ly, "Control Panel Home", FONT_UI_BOLD, H_HOMELINK, 0, 0);
    ly += 38;
    if (cur_item >= 0) {
        fb_text(x + 22, ly, "In this category", T(TEXT_DIM), FONT_SMALL);
        ly += 22;
        int cat = cp_items[cur_item].cat;
        for (int i = 0; i < I_COUNT && ly < y + h - 120; i++) {
            if (cp_items[i].cat != cat && cp_items[i].cat2 != cat) continue;
            if (i == cur_item) {
                fb_fill_rounded_rect(x + 10, ly - 4, CP_LEFT_W - 20, 26, 5, T(HOVER));
                fb_fill_rounded_rect(x + 10, ly + 1, 3, 14, 1, T(ACCENT));
                fb_text(x + 22, ly, cp_items[i].name, T(TEXT), FONT_UI_BOLD);
            } else cp_link_text(x + 22, ly, cp_items[i].name, FONT_UI, H_ITEM, i, 0);
            ly += 26;
        }
        if (cp_items[cur_item].app == NULL) {
            ly += 12;
            fb_text(x + 22, ly, "See also", T(TEXT_DIM), FONT_SMALL);
            ly += 22;
            cp_link_text(x + 22, ly, "Settings", FONT_UI, H_LEFTAPP, 0, 0);
            ly += 24;
            cp_link_text(x + 22, ly, "Terminal", FONT_UI, H_LEFTAPP, 1, 0);
        }
        return;
    }
    fb_text(x + 22, ly, "Categories", T(TEXT_DIM), FONT_SMALL);
    ly += 22;
    for (int c = 0; c < CAT_COUNT; c++) {
        if (c == cur_cat) {
            fb_fill_rounded_rect(x + 10, ly - 4, CP_LEFT_W - 20, 26, 5, T(HOVER));
            fb_fill_rounded_rect(x + 10, ly + 1, 3, 14, 1, T(ACCENT));
            ui_text_fit(x + 22, ly, CP_LEFT_W - 34, cp_cats[c].name, T(TEXT));
        } else cp_link_text(x + 22, ly, cp_cats[c].name, FONT_UI, H_CAT, c, 0);
        ly += 28;
    }
}

static int cp_draw_category(int x, int y, int w, int cat)
{
    int cx = x + 28;
    cp_tile(cx, y + 20, 52, cp_cats[cat].c1, cp_cats[cat].c2, cp_cats[cat].sym);
    fb_text(cx + 70, y + 22, cp_cats[cat].name, T(TEXT), FONT_TITLE);
    ui_text_fit(cx + 70, y + 52, w - 130, cp_cats[cat].desc, T(TEXT_DIM));
    int iy = y + 100;
    for (int i = 0; i < I_COUNT; i++) {
        if (cp_items[i].cat != cat && cp_items[i].cat2 != cat) continue;
        iy += cp_draw_item_entry(i, cx + 6, iy, w - 70, NULL) + 10;
    }
    return iy - y + 10;
}

static int cp_item_matches(int i, const char *q)
{
    const cp_item_t *it = &cp_items[i];
    if (cp_lower_has(it->name, q) || cp_lower_has(it->keys, q) || cp_lower_has(it->desc, q)) return 1;
    for (int t = 0; t < 4 && it->tasks[t]; t++) if (cp_lower_has(it->tasks[t], q)) return 1;
    return 0;
}

static int cp_draw_search(int x, int y, int w)
{
    int cx = x + 28, iy = y + 70, n = 0;
    char t[120];
    snprintf(t, sizeof(t), "Search results for \"%s\"", cp.search);
    fb_text(cx, y + 22, t, T(TEXT), FONT_TITLE);
    for (int i = 0; i < I_COUNT; i++) {
        if (!cp_item_matches(i, cp.search)) continue;
        iy += cp_draw_item_entry(i, cx + 6, iy, w - 70, cp.search) + 10;
        n++;
    }
    if (!n) {
        fb_text(cx, iy, "No items match your search.", T(TEXT_DIM), FONT_MEDIUM);
        cp_link_text(cx, iy + 30, "Search the PC's settings in Settings instead", FONT_UI, H_LEFTAPP, 0, 0);
        iy += 60;
    }
    return iy - y + 10;
}


static int cp_draw_item_page(int x, int y, int w, int scroll, int top, int bottom)
{
    const cp_item_t *it = &cp_items[cp.loc.item];
    int cx = x + 28, cw = w - 56;
    if (cw > CP_ROW_MAXW) cw = CP_ROW_MAXW;
    int hy = y - scroll;
    if (hy + 90 > top) {
        cp_tile(cx, hy + 22, 48, it->c1, it->c2, it->sym);
        fb_text(cx + 64, hy + 22, it->name, T(TEXT), FONT_TITLE);
        ui_text_fit(cx + 64, hy + 52, cw - 70, it->desc, T(TEXT_DIM));
    }
    cp_draw_rows(cx, cw, top, bottom, scroll - y);
    return cp.content_h;
}

/* ==========================================================================
 * The frame
 * ========================================================================== */
static void cp_draw_nav(int x, int y, int w)
{
    fb_fill_rect(x, y, w, CP_NAV_H, T(SURFACE));
    fb_fill_rect(x, y + CP_NAV_H - 1, w, 1, T(BORDER));
    struct { int g, kind, on; } nb[3] = { { GLYPH_BACK, H_BACK, cp.nback > 0 }, { GLYPH_FORWARD, H_FWD, cp.nfwd > 0 },
                                          { GLYPH_UP, H_UP, cp.loc.view != V_HOME } };
    for (int i = 0; i < 3; i++) {
        int bx = x + 10 + i * 36, by = y + 12;
        int hov = nb[i].on && cp_hovered(bx, by, 32, 32);
        if (hov) fb_fill_rounded_rect(bx, by, 32, 32, 6, T(HOVER));
        glyph_draw((glyph_id_t)nb[i].g, bx + 8, by + 8, 16, nb[i].on ? T(TEXT) : T(BORDER), hov ? T(HOVER) : T(SURFACE));
        if (nb[i].on) cp_hit(bx, by, 32, 32, nb[i].kind, 0, 0);
    }
    /* address bar */
    int sw = w > 900 ? 300 : 220;
    int ax = x + 124, aw = w - 124 - sw - 24, ay = y + 11;
    fb_fill_rounded_rect(ax, ay, aw, 34, 8, T(INPUT));
    fb_draw_rounded_rect(ax, ay, aw, 34, 8, T(BORDER));
    cp_tile(ax + 8, ay + 6, 22, 0x003A70D8, 0x005B3FC8, CS_PANEL);
    const char *crumb[3] = { "Control Panel", NULL, NULL };
    int ncr = 1;
    if (cp.loc.view == V_CAT) crumb[ncr++] = cp_cats[cp.loc.cat].name;
    if (cp.loc.view == V_ITEM) {
        crumb[ncr++] = cp_cats[cp.loc.cat >= 0 ? cp.loc.cat : cp_items[cp.loc.item].cat].name;
        crumb[ncr++] = cp_items[cp.loc.item].name;
    }
    if (cp.loc.view == V_SEARCH) crumb[ncr++] = "Search results";
    int tx = ax + 40;
    for (int i = 0; i < ncr; i++) {
        if (i) { glyph_draw(GLYPH_CHEVRON_RIGHT, tx + 4, ay + 11, 12, T(TEXT_DIM), T(INPUT)); tx += 22; }
        int cw = fb_text_width(crumb[i]) + 12;
        if (tx + cw > ax + aw - 40) break;
        int last = i == ncr - 1, hov = !last && cp_hovered(tx, ay + 4, cw, 26);
        if (hov) fb_fill_rounded_rect(tx, ay + 4, cw, 26, 5, T(HOVER));
        fb_text(tx + 6, ay + 9, crumb[i], last ? T(TEXT) : T(TEXT_DIM), last ? FONT_UI_BOLD : FONT_UI);
        if (!last) cp_hit(tx, ay + 4, cw, 26, H_CRUMB, i, 0);
        tx += cw;
    }
    int rhov = cp_hovered(ax + aw - 34, ay + 4, 28, 26);
    if (rhov) fb_fill_rounded_rect(ax + aw - 34, ay + 4, 28, 26, 5, T(HOVER));
    glyph_draw(GLYPH_REFRESH, ax + aw - 28, ay + 9, 16, T(TEXT_DIM), rhov ? T(HOVER) : T(INPUT));
    cp_hit(ax + aw - 34, ay + 4, 28, 26, H_REFRESH, 0, 0);
    /* search box */
    int qx = x + w - sw - 12;
    fb_fill_rounded_rect(qx, ay, sw, 34, 17, T(INPUT));
    fb_draw_rounded_rect(qx, ay, sw, 34, 17, cp.search_focus ? T(ACCENT) : T(BORDER));
    glyph_draw(GLYPH_SEARCH, qx + 12, ay + 9, 16, T(TEXT_DIM), T(INPUT));
    if (cp.search_len) {
        ui_text_fit(qx + 38, ay + 9, sw - 74, cp.search, T(TEXT));
        glyph_draw(GLYPH_CLOSE, qx + sw - 26, ay + 11, 12, T(TEXT_DIM), T(INPUT));
        cp_hit(qx + sw - 32, ay, 30, 34, H_SEARCH_CLEAR, 0, 0);
    } else fb_text(qx + 38, ay + 9, "Search Control Panel", T(TEXT_DIM), FONT_UI);
    if (cp.search_focus) {
        int cw = fb_text_width(cp.search);
        if (cw > sw - 74) cw = sw - 74;
        fb_fill_rect(qx + 39 + cw, ay + 9, 1, 16, T(TEXT));
    }
    cp_hit(qx, ay, sw - (cp.search_len ? 32 : 0), 34, H_SEARCH, 0, 0);
}

static void cp_draw_dialog(int x, int y, int w, int h)
{
    fb_blend_rect(x, y, w, h, 0x00000000, 120);
    int dw = 480, dh = 150 + (cp.dlg.has_field ? 56 : 0) + (cp.dlg.err[0] ? 22 : 0);
    for (int i = 0; i < 3; i++) if (cp.dlg.text[i][0]) dh += 22;
    int dx = x + (w - dw) / 2, dy = y + (h - dh) / 2;
    fb_fill_rounded_rect(dx - 1, dy - 1, dw + 2, dh + 2, 12, T(BORDER));
    fb_fill_rounded_rect(dx, dy, dw, dh, 11, T(WINDOW));
    fb_text(dx + 24, dy + 22, cp.dlg.title, T(TEXT), FONT_SUBHEAD);
    int ty = dy + 60;
    for (int i = 0; i < 3; i++) if (cp.dlg.text[i][0]) { ui_text_fit(dx + 24, ty, dw - 48, cp.dlg.text[i], T(TEXT_DIM)); ty += 22; }
    if (cp.dlg.has_field) {
        ty += 6;
        char shown[130];
        size_t n = strlen(cp.dlg.field);
        if (cp.dlg.masked) { if (n > sizeof(shown) - 1) n = sizeof(shown) - 1; memset(shown, '*', n); shown[n] = 0; }
        else snprintf(shown, sizeof(shown), "%s", cp.dlg.field);
        fb_fill_rounded_rect(dx + 24, ty, dw - 48, 36, 6, T(INPUT));
        fb_draw_rounded_rect(dx + 24, ty, dw - 48, 36, 6, T(ACCENT));
        ui_text_fit(dx + 36, ty + 10, dw - 72, shown, T(TEXT));
        int cw = fb_text_width(shown);
        if (cw > dw - 72) cw = dw - 72;
        fb_fill_rect(dx + 37 + cw, ty + 10, 1, 16, T(TEXT));
        cp_hit(dx + 24, ty, dw - 48, 36, H_DLG_FIELD, 0, 0);
        ty += 50;
    }
    if (cp.dlg.err[0]) { ui_text_fit(dx + 24, ty, dw - 48, cp.dlg.err, T(DANGER)); ty += 22; }
    int bw = 112, by = dy + dh - 54;
    cp_button_draw(dx + dw - 24 - bw, by, bw, 34, "Cancel", 0, 0, 1);
    cp_hit(dx + dw - 24 - bw, by, bw, 34, H_DLG_CANCEL, 0, 0);
    int ow = fb_text_width(cp.dlg.ok) + 40;
    if (ow < bw) ow = bw;
    cp_button_draw(dx + dw - 36 - bw - ow, by, ow, 34, cp.dlg.ok, !cp.dlg.danger, cp.dlg.danger, 1);
    cp_hit(dx + dw - 36 - bw - ow, by, ow, 34, H_DLG_OK, 0, 0);
}

static void cp_rebuild(void)
{
    cp.nrows = 0;
    if (cp.loc.view == V_ITEM) {
        cp_build_item(cp.loc.item);
        cp_layout_rows(100);
        if (cp.goto_sec) {                      /* a task link: start at its section */
            for (int i = 0; i < cp.nrows; i++)
                if (cp.rows[i].type == CPR_HDR && !strcmp(cp.rows[i].label, cp.goto_sec)) { cp.loc.scroll = cp.rows[i].y - 12; break; }
            cp.goto_sec = NULL;
        }
    }
}

static void cp_bind(wm_window_t *win);
static void cp_poll(void);
static void cp_draw_list(int x, int y, int w, int h);

void control_panel_draw(wm_window_t *win, uint32_t *framebuffer)
{
    (void)framebuffer;
    cp_bind(win);
    if (win != cp.window) return;
    int x, y, w, h;
    wm_get_client(win, &x, &y, &w, &h);
    cp_poll();
    cp.nhits = 0;
    fb_fill_rect(x, y, w, h, T(WINDOW));
    cp_rebuild();

    int body_y = y + CP_NAV_H, body_h = h - CP_NAV_H - CP_STATUS_H;
    int left = cp.loc.view == V_CAT || cp.loc.view == V_ITEM;
    int bx = x + (left ? CP_LEFT_W : 0), bw = w - (left ? CP_LEFT_W : 0);
    cp.view_h = body_h;
    fb_clip_t saved = fb_get_clip();
    fb_set_clip(bx, body_y, bw, body_h);
    int scroll = cp.loc.scroll, used = 0;
    /* hits and the mouse are in screen coordinates */
    int hit_from = cp.nhits;
    if (cp.loc.view == V_SEARCH && !cp.search_len) cp.loc.view = V_HOME;
    switch (cp.loc.view) {
    case V_HOME:   used = cp_draw_home(bx, body_y - scroll, bw); break;
    case V_CAT:    used = cp_draw_category(bx, body_y - scroll, bw, cp.loc.cat); break;
    case V_SEARCH: used = cp_draw_search(bx, body_y - scroll, bw); break;
    case V_ITEM:   used = cp_draw_item_page(bx, body_y, bw, scroll, body_y, body_y + body_h); break;
    }
    for (int i = hit_from; i < cp.nhits; i++) {   /* scrolled out of view: not clickable */
        cp_hit_t *ht = &cp.hits[i];
        if (ht->y + ht->h <= body_y || ht->y >= body_y + body_h) ht->kind = H_NONE;
        else {
            if (ht->y < body_y) { ht->h -= body_y - ht->y; ht->y = body_y; }
            if (ht->y + ht->h > body_y + body_h) ht->h = body_y + body_h - ht->y;
        }
    }
    cp.content_h = used;
    if (cp.loc.scroll > 0 && cp.loc.scroll > used - body_h) {     /* the page got shorter */
        cp.loc.scroll = used > body_h ? used - body_h : 0;
        desktop_invalidate();
    }
    if (used > body_h) {                        /* scroll bar */
        int th = body_h * body_h / used, ty = body_y + (body_h - th) * scroll / (used - body_h);
        fb_fill_rounded_rect(x + w - 8, ty, 4, th < 30 ? 30 : th, 2, T(BORDER));
    }
    fb_restore_clip(saved);
    if (left) cp_left_pane(x, body_y, body_h, cp.loc.view == V_CAT ? cp.loc.cat : -1, cp.loc.view == V_ITEM ? cp.loc.item : -1);
    cp_draw_nav(x, y, w);
    /* status bar */
    int sy = y + h - CP_STATUS_H;
    fb_fill_rect(x, sy, w, CP_STATUS_H, T(SURFACE));
    fb_fill_rect(x, sy, w, 1, T(BORDER));
    if (cp.msg[0] && g_kstate.uptime_ticks - cp.msg_tick < 1500) ui_text_fit(x + 14, sy + 6, w * 2 / 3, cp.msg, cp.msg_color);
    else {
        char s[96];
        if (cp.loc.view == V_ITEM) snprintf(s, sizeof(s), "%s", cp_items[cp.loc.item].desc);
        else snprintf(s, sizeof(s), "%d items in %d categories", I_COUNT, CAT_COUNT);
        ui_text_fit(x + 14, sy + 6, w * 2 / 3, s, T(TEXT_DIM));
    }
    {
        char t[48];
        snprintf(t, sizeof(t), "%s", user_is_admin() ? "Administrator" : "Standard user");
        fb_text(x + w - fb_text_width(t) - 14, sy + 6, t, T(TEXT_DIM), FONT_UI);
    }
    if (cp.dlg.open) {
        cp.nhits = 0;                           /* only the dialog takes clicks */
        cp_draw_dialog(x, y, w, h);
    } else if (cp.list.opts) {
        cp.nhits = 0;
        cp_draw_list(x, y, w, h);
    }
}

/* ==========================================================================
 * Actions (row ids)
 * ========================================================================== */
enum {
    CPA_NONE = 0,
    CPA_PCNAME, CPA_DISKCHECK, CPA_DISKREPAIR, CPA_DISKSURFACE, CPA_FW_ON, CPA_FW_PING, CPA_FW_PROG, CPA_FW_HOST, CPA_FW_PORT, CPA_FW_PROTO,
    CPA_FW_ADD, CPA_LOCK, CPA_SIGNOUT, CPA_RESTART, CPA_SHUTDOWN, CPA_BK_DRIVE, CPA_BK_NOW, CPA_FH_ON, CPA_FH_FREQ, CPA_FH_KEEP,
    CPA_EV_FILTER, CPA_EV_SAVE, CPA_EV_REFRESH, CPA_RESET1, CPA_RESET2, CPA_RESET3, CPA_TS_NET, CPA_TS_SOUND, CPA_TS_SOUND_FIX,
    CPA_TS_DPKG, CPA_TS_KEYS, CPA_TS_TIME, CPA_TS_DISPLAY, CPA_AI_ON, CPA_AI_VOICEIN, CPA_AI_SETTINGS, CPA_NET_TEST, CPA_NET_RENEW,
    CPA_NET_ADAPTER, CPA_IP_MODE, CPA_IP_ADDR, CPA_IP_MASK, CPA_IP_GW, CPA_DNS_MODE, CPA_DNS_ADDR, CPA_IP_APPLY, CPA_PX_ON, CPA_PX_ADDR,
    CPA_PX_BYPASS, CPA_PX_APPLY, CPA_TOR_OPEN, CPA_TOR_INSTALL, CPA_BT_SCAN, CPA_HW_RESCAN, CPA_SND_TEST, CPA_SND_CARD, CPA_DBL_TEST,
    CPA_KB_TEST, CPA_KM_CAP_FROM, CPA_KM_CAP_TO, CPA_KM_FROM, CPA_KM_TO, CPA_KM_OFF, CPA_KM_ADD, CPA_KM_CLEAR, CPA_KM_PRESET_CAPSCTRL,
    CPA_KM_PRESET_SWAP, CPA_KM_PRESET_CAPSOFF, CPA_KM_PRESET_INSOFF, CPA_SHORTCUTS, CPA_PRESENT, CPA_SPEECH_PREVIEW, CPA_PK_FILTER,
    CPA_PK_MORE, CPA_WIN_INSTALL, CPA_TOR_INSTALL2, CPA_HOST_NT, CPA_HOST_LINUX, CPA_UPDATES, CPA_ASSOC_EXT, CPA_USER_NAME,
    CPA_PASSWORD, CPA_PASSWORD_DEL, CPA_PIN, CPA_PIN_DEL, CPA_USER_ADD, CPA_FX_HIDDEN, CPA_FX_EXT, CPA_FX_CHECK, CPA_FX_COMPACT,
    CPA_FX_PREVIEW, CPA_FX_VIEW, CPA_FX_TRASH, CPA_FX_DEFAULTS, CPA_FONT_INSTALL, CPA_TZ, CPA_TIME_AUTO, CPA_TIME_SYNC, CPA_SET_DATE,
    CPA_SET_TIME, CPA_HC, CPA_WALL_PICTURE, CPA_LAYERS_INSTALL, CPA_UPD_INSTALL,
    CPA_ITEM0 = 1000,             /* + item: open it */
    CPA_APP0 = 1100,              /* + cp_apps index: open the app */
    CPA_PREF0 = 1200,             /* + cp_prefs index: prefs_set */
    CPA_FW_TOG0 = 1300, CPA_FW_DEL0 = 1340,
    CPA_RESTORE0 = 1400,          /* + backup set */
    CPA_KM_DEL0 = 1460,
    CPA_PKG_DEL0 = 1500,          /* + Kryzen package */
    CPA_APT_DEL0 = 1540,          /* + Debian package (index into the loaded list) */
    CPA_WINRUN0 = 4600,
    CPA_ASSOC0 = 4700,            /* + file type */
    CPA_STARTUP0 = 4800, CPA_PIN0 = 4840,
    CPA_ROLE0 = 4900, CPA_UPASS0 = 4920, CPA_UDEL0 = 4940,
    CPA_CRED0 = 5000,
    CPA_FONTDEL0 = 5100,
    CPA_PRINT0 = 5300,
};

static const char *const cp_apps[] = {
    "Settings", "Terminal", "Device Manager", "Disks", "Registry Editor", "Tasks", "Environment Variables",
    "Tor Browser", "Security", "Apps", "Files", "Windows programs",
};
enum { AP_SETTINGS, AP_TERMINAL, AP_DEVMGR, AP_DISKS, AP_REGEDIT, AP_TASKS, AP_ENV, AP_TOR, AP_SECURITY, AP_STORE,
       AP_FILES, AP_WINAPPS };
#define CPA_APP(k) (CPA_APP0 + (k))
#define CPA_ITEM(k) (CPA_ITEM0 + (k))

/* Settings changed through prefs_set (the one place that saves and applies). */
static const char *const V_THEME[] = { "dark", "light", "high_contrast" };
static const char *const V_ACCENT[] = { "default", "blue", "red", "green", "gold", "purple", "orange" };
static const char *const V_MIN[] = { "0", "1", "2", "5", "10", "15", "30", "60" };
static const char *const V_SPEED[] = { "slow", "normal", "fast", "fastest" };
static const char *const V_SCROLL[] = { "1", "3", "5", "10" };
static const char *const V_ALIGN[] = { "center", "left" };
static const char *const V_DATE[] = { "day_month", "month_day", "iso", "dd/mm/yyyy", "mm/dd/yyyy" };
static const char *const V_PLAN[] = { "balanced", "power_saver", "high_performance" };
static const char *const V_VOICE[] = { "male", "female" };
static const char *const V_WALL[] = { "kryzen", "bloom", "aurora", "mountains", "dunes", "night", "waves", "solid" };
#define CP_VALS(a) a, (int)(sizeof(a) / sizeof(a[0]))
static const struct { const char *name; const char *const *vals; int nvals; } cp_prefs[] = {
    { "theme", CP_VALS(V_THEME) }, { "accent", CP_VALS(V_ACCENT) }, { "transparency", NULL, 0 }, { "brightness", NULL, 0 },
    { "night_light", NULL, 0 }, { "night_light_strength", NULL, 0 }, { "night_light_auto", NULL, 0 }, { "screen_off_min", CP_VALS(V_MIN) },
    { "lock_after_min", CP_VALS(V_MIN) }, { "volume", NULL, 0 }, { "mute", NULL, 0 }, { "voice_volume", NULL, 0 },
    { "mouse_speed", CP_VALS(V_SPEED) }, { "mouse_swap", NULL, 0 }, { "scroll_lines", CP_VALS(V_SCROLL) }, { "double_click_ms", NULL, 0 },
    { "autoplay", NULL, 0 }, { "dnd", NULL, 0 }, { "airplane", NULL, 0 }, { "narrator", NULL, 0 }, { "clock_24h", NULL, 0 },
    { "clock_seconds", NULL, 0 }, { "taskbar_align", CP_VALS(V_ALIGN) }, { "desktop_icons", NULL, 0 }, { "key_repeat_delay", NULL, 0 },
    { "key_repeat_rate", NULL, 0 }, { "kbd_layout", NULL, 0 }, { "date_format", CP_VALS(V_DATE) }, { "week_starts_monday", NULL, 0 },
    { "power_plan", CP_VALS(V_PLAN) }, { "wallpaper", CP_VALS(V_WALL) }, { "resolution", NULL, 0 }, { "voice_input", NULL, 0 },
    { "ai_voice", CP_VALS(V_VOICE) }, { "ai_online_speech", NULL, 0 }, { "ai_enabled", NULL, 0 },
};
#undef CP_VALS
enum { CPP_THEME, CPP_ACCENT, CPP_TRANSP, CPP_BRIGHT, CPP_NIGHT, CPP_NIGHT_STR, CPP_NIGHT_AUTO, CPP_SCREEN_OFF, CPP_LOCK, CPP_VOLUME,
       CPP_MUTE, CPP_VOICEVOL, CPP_MSPEED, CPP_MSWAP, CPP_SCROLL, CPP_DBL, CPP_AUTOPLAY, CPP_DND, CPP_AIRPLANE, CPP_NARRATOR, CPP_CLOCK24,
       CPP_SECONDS, CPP_ALIGN, CPP_ICONS, CPP_KDELAY, CPP_KRATE, CPP_KLAYOUT, CPP_DATEFMT, CPP_WEEKMON, CPP_PLAN, CPP_WALL, CPP_RES,
       CPP_VOICEIN, CPP_AIVOICE, CPP_AISPEECH, CPP_AION, CPP_COUNT };
#define CPA_PREF(k) (CPA_PREF0 + (k))

static const char *const O_MIN[] = { "Never", "1 minute", "2 minutes", "5 minutes", "10 minutes", "15 minutes", "30 minutes", "1 hour" };
static int cp_min_index(const char *pref, int dflt)
{
    char v[12];
    snprintf(v, sizeof(v), "%d", setting_get_int(pref, dflt));
    for (int i = 0; i < 8; i++) if (!strcmp(V_MIN[i], v)) return i;
    return -1;
}

/* forms: what is typed before a button applies it */
static struct {
    char fw_prog[32], fw_host[64], fw_port[8]; int fw_proto;
    int ip_static, dns_manual; char ip[20], mask[20], gw[20], dns[20]; int ip_loaded;
    int px_on; char px_addr[96], px_bypass[96]; int px_loaded;
    int km_from, km_to; int km_capture;          /* 1 capturing From, 2 capturing To */
    uint64_t km_capture_tick;
    char kb_test[96];
    char pk_filter[48]; int pk_shown;
    int ev_filter;
    int dbl_last; uint64_t dbl_tick;
} cf = { .km_from = -1, .km_to = -1, .pk_shown = 40 };

/* ==========================================================================
 * Background work: backups, connection tests (own processes; the UI polls)
 * ========================================================================== */
static const struct { const char *label, *path; } cp_bk_src[] = {
    { "Desktop", "/kryzen/desktop" }, { "Documents", "/kryzen/data/Documents" }, { "Downloads", "/kryzen/data/Downloads" },
    { "Pictures", "/kryzen/data/Pictures" }, { "Music", "/kryzen/data/Music" }, { "Videos", "/kryzen/data/Videos" },
    { "Screenshots", "/kryzen/screenshots" },
};
static struct {
    volatile int running;
    int restore, ok, folders, failed, keep;
    char target[64];            /* drive mount, e.g. /usb0 */
    char set[48];               /* backup set (time stamp) */
    char phase[96], result[160];
    int64_t finished;           /* sys_unix_time when it ended, 0 = not yet noted */
} cp_bk;

static void cp_stamp(char *out, size_t n)
{
    sys_time_t t;
    sys_get_time(&t);
    char m[3], d[3], h[3], mi[3];
    snprintf(m, 3, "%c%c", '0' + t.month / 10, '0' + t.month % 10);
    snprintf(d, 3, "%c%c", '0' + t.day / 10, '0' + t.day % 10);
    snprintf(h, 3, "%c%c", '0' + t.hour / 10, '0' + t.hour % 10);
    snprintf(mi, 3, "%c%c", '0' + t.minute / 10, '0' + t.minute % 10);
    snprintf(out, n, "%d-%s-%s_%s%s", t.year, m, d, h, mi);
}

static void cp_bk_root(const char *mount, char *out, size_t n)
{
    char pc[40];
    setting_get("device_name", pc, sizeof(pc));
    snprintf(out, n, "%s/KryzenBackup/%s", mount, pc[0] ? pc : "Kryzen-PC");
}

/* Backup sets on a drive, newest first. */
static int cp_bk_sets(const char *mount, char sets[][32], int max)
{
    static char list[8192];
    char root[96];
    cp_bk_root(mount, root, sizeof(root));
    if (vfs_list(root, list, sizeof(list)) < 0) return 0;
    int n = 0;
    size_t rl = strlen(root);
    for (char *l = list; *l && n < max; ) {
        char *e = strchr(l, '\n');
        if (e) *e = 0;
        if (!strncmp(l, "[dir] ", 6) && !strncmp(l + 6, root, rl) && l[6 + rl] == '/' && !strchr(l + 7 + rl, '/'))
            snprintf(sets[n++], 32, "%s", l + 7 + rl);
        l = e ? e + 1 : l + strlen(l);
    }
    for (int i = 1; i < n; i++)                 /* time stamps sort as text: newest first */
        for (int j = i; j > 0 && strcmp(sets[j], sets[j - 1]) > 0; j--) {
            char t[32]; memcpy(t, sets[j], 32); memcpy(sets[j], sets[j - 1], 32); memcpy(sets[j - 1], t, 32);
        }
    return n;
}

static void cp_backup_worker(void)
{
    char root[96], set[160], dst[200];
    cp_bk_root(cp_bk.target, root, sizeof(root));
    if (!cp_bk.restore) {
        char top[96];
        snprintf(top, sizeof(top), "%s/KryzenBackup", cp_bk.target);
        vfs_mkdir(top);
        vfs_mkdir(root);
        snprintf(set, sizeof(set), "%s/%s", root, cp_bk.set);
        if (vfs_mkdir(set) != 0 && !vfs_is_dir(set)) {
            snprintf(cp_bk.result, sizeof(cp_bk.result), "Could not create %s on the drive (is it full or read-only?)", set);
            goto out;
        }
        char manifest[512];
        int mn = snprintf(manifest, sizeof(manifest), "Kryzen OS backup\nAccount: %s\nTaken: %s\nFolders:\n", account_name(), cp_bk.set);
        for (size_t i = 0; i < sizeof(cp_bk_src) / sizeof(cp_bk_src[0]); i++) {
            if (!vfs_is_dir(cp_bk_src[i].path)) continue;
            snprintf(cp_bk.phase, sizeof(cp_bk.phase), "Copying %s...", cp_bk_src[i].label);
            snprintf(dst, sizeof(dst), "%s/%s", set, cp_bk_src[i].label);
            if (vfs_count_children(cp_bk_src[i].path) <= 0) { vfs_mkdir(dst); cp_bk.folders++; continue; }
            if (vfs_copy(cp_bk_src[i].path, dst) == 0) cp_bk.folders++; else cp_bk.failed++;
            if (mn > 0 && (size_t)mn < sizeof(manifest)) mn += snprintf(manifest + mn, sizeof(manifest) - (size_t)mn, "  %s\n", cp_bk_src[i].label);
        }
        snprintf(dst, sizeof(dst), "%s/backup.txt", set);
        vfs_write_file(dst, manifest, strlen(manifest));
        /* keep only the newest sets */
        if (cp_bk.keep > 0) {
            static char sets[64][32];
            int n = cp_bk_sets(cp_bk.target, sets, 64);
            for (int i = cp_bk.keep; i < n; i++) {
                snprintf(cp_bk.phase, sizeof(cp_bk.phase), "Removing the old backup %s...", sets[i]);
                snprintf(dst, sizeof(dst), "%s/%s", root, sets[i]);
                vfs_delete(dst);
            }
        }
        cp_bk.ok = cp_bk.failed == 0;
        snprintf(cp_bk.result, sizeof(cp_bk.result), cp_bk.failed ? "Backup %s: %d folder(s) copied, %d could not be copied"
                                                                  : "Backup %s finished: %d folder(s) copied to the drive",
                 cp_bk.set, cp_bk.folders, cp_bk.failed);
    } else {
        char into[160];
        snprintf(set, sizeof(set), "%s/%s", root, cp_bk.set);
        vfs_mkdir("/kryzen/data/Documents");
        snprintf(into, sizeof(into), "/kryzen/data/Documents/Restored %s", cp_bk.set);
        if (vfs_exists(into)) {
            snprintf(cp_bk.result, sizeof(cp_bk.result), "%s already exists: rename or delete it first", into);
            goto out;
        }
        vfs_mkdir(into);
        for (size_t i = 0; i < sizeof(cp_bk_src) / sizeof(cp_bk_src[0]); i++) {
            char from[200];
            snprintf(from, sizeof(from), "%s/%s", set, cp_bk_src[i].label);
            if (!vfs_is_dir(from)) continue;
            snprintf(cp_bk.phase, sizeof(cp_bk.phase), "Restoring %s...", cp_bk_src[i].label);
            snprintf(dst, sizeof(dst), "%s/%s", into, cp_bk_src[i].label);
            if (vfs_copy(from, dst) == 0) cp_bk.folders++; else cp_bk.failed++;
        }
        cp_bk.ok = cp_bk.failed == 0 && cp_bk.folders > 0;
        if (cp_bk.folders)
            snprintf(cp_bk.result, sizeof(cp_bk.result), "Restored %d folder(s) into Documents > Restored %s", cp_bk.folders, cp_bk.set);
        else snprintf(cp_bk.result, sizeof(cp_bk.result), "Nothing to restore in the backup %s", cp_bk.set);
        desktop_files_changed();
    }
out:
    cp_bk.phase[0] = 0;
    cp_bk.finished = sys_unix_time();
    cp_bk.running = 0;
    desktop_invalidate();
    kthread_exit(0);
}

static int cp_bk_start(const char *mount, int restore, const char *set, int keep)
{
    if (cp_bk.running) return -1;
    memset(&cp_bk, 0, sizeof(cp_bk));
    snprintf(cp_bk.target, sizeof(cp_bk.target), "%s", mount);
    cp_bk.restore = restore;
    cp_bk.keep = keep;
    if (set) snprintf(cp_bk.set, sizeof(cp_bk.set), "%s", set); else cp_stamp(cp_bk.set, sizeof(cp_bk.set));
    snprintf(cp_bk.phase, sizeof(cp_bk.phase), "Starting...");
    cp_bk.running = 1;
    if (!proc_spawn(restore ? "restore" : "backup", cp_backup_worker, PRIO_USER, 0)) { cp_bk.running = 0; return -1; }
    return 0;
}

/* Drives a backup can go to: mounted, writable, not the system disk. */
static int cp_bk_drives(drive_info_t *out, int max)
{
    drive_info_t all[8];
    int n = storage_list(all, 8), k = 0;
    for (int i = 0; i < n && k < max; i++)
        if (all[i].mount[0] && !all[i].read_only && strcmp(all[i].fs, "JARVISFS") && strcmp(all[i].mount, "/")) out[k++] = all[i];
    return k;
}

static int cp_bk_drive_index(drive_info_t *d, int n)
{
    char want[16];
    setting_get("backup_drive", want, sizeof(want));
    for (int i = 0; i < n; i++) if (!strcmp(d[i].device, want)) return i;
    return n ? 0 : -1;
}

/* Connection test: each step's result (the troubleshooter uses it too). */
static struct { volatile int running; int done; char line[7][110]; int ok[7]; int n; } cp_nt;

static void cp_nt_line(int ok, const char *fmt, ...) __attribute__((format(printf, 2, 3)));
static void cp_nt_line(int ok, const char *fmt, ...)
{
    if (cp_nt.n >= 7) return;
    va_list ap;
    va_start(ap, fmt);
    vsnprintf(cp_nt.line[cp_nt.n], sizeof(cp_nt.line[0]), fmt, ap);
    va_end(ap);
    cp_nt.ok[cp_nt.n++] = ok;
    desktop_invalidate();
}

static void cp_net_worker(void)
{
    net_info_t ni;
    char a[20];
    uint32_t ip;
    net_get_info(&ni);
    if (!ni.adapter) { cp_nt_line(0, "No network adapter: Kryzen OS has no driver for this PC's network card"); goto out; }
    if (!net_adapter_enabled()) { cp_nt_line(0, "The network adapter is turned off (Network Connections)"); goto out; }
    if (net_is_offline()) { cp_nt_line(0, "Airplane mode is on: turn it off in Network and Sharing Center"); goto out; }
    if (!ni.link) { cp_nt_line(0, "No cable: the network cable is unplugged"); goto out; }
    cp_nt_line(1, "Adapter and cable: working");
    if (!ni.configured) { cp_nt_line(0, net_is_static() ? "The fixed address is not set" : "No address from the network (DHCP) yet"); goto out; }
    net_format_ip(ni.ip, a, sizeof(a));
    cp_nt_line(1, "Address: %s (%s)", a, net_is_static() ? "fixed" : "from DHCP");
    net_format_ip(ni.gateway, a, sizeof(a));
    int ms = ni.gateway ? net_ping(ni.gateway, 2000) : -1;
    if (ms >= 0) cp_nt_line(1, "Router %s answers in %d ms", a, ms);
    else cp_nt_line(0, "The router %s does not answer pings (it may block them)", a);
    if (dns_resolve("debian.org", &ip) == 0 && ip) { net_format_ip(ip, a, sizeof(a)); cp_nt_line(1, "Names are found (debian.org is %s)", a); }
    else { net_format_ip(ni.dns, a, sizeof(a)); cp_nt_line(0, "The DNS server %s does not find names", a); goto out; }
    int sock = tcp_connect(ip, 80);
    if (sock >= 0) { tcp_close(sock); cp_nt_line(1, "The internet is reachable (a web server answered)"); }
    else cp_nt_line(0, fw_blocked_count() ? "No connection to the internet: check the firewall's rules" : "No connection to the internet");
out:
    cp_nt.done = 1;
    cp_nt.running = 0;
    desktop_invalidate();
    kthread_exit(0);
}

static void cp_net_test_start(void)
{
    if (cp_nt.running) return;
    memset(&cp_nt, 0, sizeof(cp_nt));
    cp_nt.running = 1;
    if (!proc_spawn("nettest", cp_net_worker, PRIO_USER, 0)) { cp_nt.running = 0; cp_say(CP_ERR, "The test could not start."); }
}

static void cp_nt_rows(void)
{
    for (int i = 0; i < cp_nt.n; i++) {
        char t[120];
        snprintf(t, sizeof(t), "%s  %s", cp_nt.ok[i] ? SYM_CHECK : SYM_TIMES, cp_nt.line[i]);
        cp_note(t);
    }
    if (cp_nt.running) cp_note("Testing...");
}

/* ==========================================================================
 * Item pages
 * ========================================================================== */
static void cp_page_system(void)
{
    char a[160], b[32], c[32];
    uint64_t total, freef;
    pmm_get_stats(&total, &freef);
    cp_hdr("Kryzen OS edition");
    cp_info("Edition", "Kryzen OS 2026");
    cp_info("Version", "1.0, built " __DATE__);
    cp_info("Author", "Chris Ryan Kent");
    cp_hdr("This PC");
    sys_cpu_name(a, sizeof(a));
    cp_info("Processor", a);
    snprintf(a, sizeof(a), "%u MB (%u MB in use)", (unsigned)(total >> 8), (unsigned)((total - freef) >> 8));
    cp_info("Installed memory (RAM)", a);
    cp_info("System type", "64-bit operating system, x86-64 processor");
    snprintf(a, sizeof(a), "%u x %u, 32-bit colour", fb_get_width(), fb_get_height());
    cp_info("Display", a);
    sys_format_uptime(a, sizeof(a));
    cp_info("Running for", a);
    drive_info_t dr[8];
    int nd = storage_list(dr, 8);
    for (int i = 0; i < nd && i < 4; i++) {
        if (!dr[i].total) continue;
        cp_fmt_size(dr[i].free, b, sizeof(b)); cp_fmt_size(dr[i].total, c, sizeof(c));
        snprintf(a, sizeof(a), "%s free of %s (%s)", b, c, dr[i].fs);
        char l[64];
        snprintf(l, sizeof(l), "%s (%s)", dr[i].name, dr[i].device[0] ? dr[i].device : "memory");
        cp_bar(l, (int)((dr[i].total - dr[i].free) * 100 / dr[i].total), a);
    }
    cp_hdr("PC name");
    setting_get("device_name", a, sizeof(a));
    cp_field("Computer name", a[0] ? a : "Kryzen-PC", 0, CPA_PCNAME);
    cp_note("1 to 30 characters. The AI, backups and the sign-in screen use this name.");
    cp_hdr("Software layers");
    char m[120];
    static const char *const ls[] = { "Not on this system", "Waiting", "Installing", "Ready", "Failed" };
    int st = layers_state(m, sizeof(m));
    snprintf(a, sizeof(a), "%s%s%s", ls[st >= 0 && st < 5 ? st : 0], m[0] && st != LAYERS_READY ? ": " : "", st != LAYERS_READY ? m : "");
    cp_info("Linux (Debian 12)", a);
    static const char *const ws[] = { "Not installed", "Installing", "Ready", "Running", "Failed" };
    st = windows_state(m, sizeof(m));
    cp_info("Windows programs (Wine)", ws[st >= 0 && st < 5 ? st : 0]);
    static const char *const ts[] = { "Not installed", "Installing", "Installed", "Running", "Failed" };
    st = torbrowser_state(m, sizeof(m));
    cp_info("Tor Browser", ts[st >= 0 && st < 5 ? st : 0]);
    cp_hdr("Advanced system settings");
    cp_link("Environment Variables", "Variables for the Terminal and Linux programs", GLYPH_LIST, 0x00506A9C, CPA_APP(AP_ENV));
    cp_link("Device Manager", "Drivers and hardware", GLYPH_MENU, 0x00606C80, CPA_APP(AP_DEVMGR));
    cp_link("Performance", "Processes, memory and processor use (Tasks)", GLYPH_BOLT, 0x00287878, CPA_APP(AP_TASKS));
    cp_link("Startup and recovery", "Reset this PC", GLYPH_RESTART, 0x005B4FC8, CPA_ITEM(I_RECOVERY));
}

static int cp_log_errors(void)
{
    static char log[16384];
    size_t n = klog_read(log, sizeof(log));
    int e = 0;
    for (size_t i = 0; i < n; i++)
        if ((i == 0 || log[i - 1] == '\n')) {
            char *nl = memchr(log + i, '\n', n - i);
            size_t ll = nl ? (size_t)(nl - (log + i)) : n - i;
            char line[160];
            if (ll >= sizeof(line)) ll = sizeof(line) - 1;
            memcpy(line, log + i, ll); line[ll] = 0;
            if (cp_lower_has(line, "error") || cp_lower_has(line, "fail")) e++;
        }
    return e;
}

static void cp_page_security(void)
{
    char a[160];
    cp_hdr("Security");
    cp_link("Firewall", fw_enabled() ? "On: outbound rules and pings are enforced" : "Off: turn it on", CS_FLAME,
            fw_enabled() ? 0x00239C58 : 0x00C83030, CPA_ITEM(I_FIREWALL));
    snprintf(a, sizeof(a), "%s", account_has_sign_in() ? "A password or PIN is needed to sign in" : "Not set: anyone can use this PC");
    cp_link("Sign-in protection", a, GLYPH_PADLOCK, account_has_sign_in() ? 0x00239C58 : 0x00C88A1E, CPA_ITEM(I_ACCOUNTS));
    cp_info("Saved keys and passwords", "Encrypted for your account (AES-256-GCM)");
    cp_info("Threat level", ui_shell_get_security_label());
    cp_info("AI access", assistant_enabled() ? "On: the AI may act on this PC" : "Off: no AI has access to this PC");
    cp_link("Security", "Open the Security app", CS_SHIELD, 0x00239C58, CPA_APP(AP_SECURITY));
    cp_hdr("Maintenance");
    diskfs_check_t st;
    diskfs_check_status(&st);
    if (st.running) {
        snprintf(a, sizeof(a), "%s  -  %d files, %d folders", st.phase ? st.phase : "Checking", st.files, st.dirs);
        cp_bar("Checking the disk", st.progress, a);
    } else if (st.done) {
        cp_info("Last disk check", st.summary[0] ? st.summary : (st.problems ? "Problems found" : "No problems found"));
        for (int i = 0; i < st.issue_count && i < DISKFS_CHECK_ISSUES; i++) cp_note(st.issue[i]);
    }
    cp_button("Check the disk", "Reads every file and folder of the system disk and reports problems", "Check", CPA_DISKCHECK, 0)->enabled = !st.running;
    cp_button("Check and repair", "Also fixes the problems it finds", "Repair", CPA_DISKREPAIR, 0)->enabled = !st.running;
    cp_button("Surface scan", "Also reads every block of the disk: finds bad sectors (slow)", "Scan", CPA_DISKSURFACE, 0)->enabled = !st.running;
    {
        int64_t last = setting_get_int("fh_last", 0);
        if (last) {
            sys_time_t t;
            sys_unix_to_time(last, &t);
            snprintf(a, sizeof(a), "%d-%02d-%02d %02d:%02d", t.year, t.month, t.day, t.hour, t.minute);
        }
        cp_link("Backup", last ? a : "Your files have not been backed up", GLYPH_HISTORY, last ? 0x00169C9C : 0x00C88A1E, CPA_ITEM(I_BACKUP));
    }
    cp_hdr("Problems");
    static dev_info_t d[48];
    int n = devmgr_list(d, 48), bad = 0;
    for (int i = 0; i < n; i++) {
        if (d[i].state == DEV_WORKING || d[i].state == DEV_DISABLED) continue;
        snprintf(a, sizeof(a), "%s: %s", d[i].type, d[i].state == DEV_NO_DRIVER ? "no driver" : "not working");
        cp_info(d[i].name, a);
        bad++;
    }
    if (!bad) cp_note(SYM_CHECK "  Every device that has a driver is working.");
    cp_link("Device Manager", "See every device and its driver", GLYPH_MENU, 0x00606C80, CPA_APP(AP_DEVMGR));
    int e = cp_log_errors();
    snprintf(a, sizeof(a), e ? "%d error or failure message(s) since start-up" : "No errors since start-up", e);
    cp_link("Event Viewer", a, GLYPH_LIST, e ? 0x00C88A1E : 0x004A5C8C, CPA_ITEM(I_EVENTS));
}

static const char *const O_PROTO[] = { "Any", "TCP", "UDP" };
static void cp_page_firewall(void)
{
    char a[160];
    cp_hdr("Firewall");
    cp_toggle("Firewall", fw_enabled() ? "Rules are enforced and pings are answered as set below" : "Off: no rule is enforced",
              fw_enabled(), CPA_FW_ON);
    snprintf(a, sizeof(a), "%u connection(s) blocked, %u ping(s) refused since start-up", fw_blocked_count(), fw_pings_refused());
    cp_info("Activity", a);
    cp_hdr("Incoming");
    cp_info("Incoming connections", "None accepted: nothing on this PC listens to the network");
    cp_toggle("Answer pings", "Other computers can check that this PC is on the network (ICMP echo)", fw_ping_allowed(), CPA_FW_PING)->enabled = fw_enabled();
    cp_hdr("Outbound rules");
    int n = fw_rule_count();
    for (int i = 0; i < n; i++) {
        fw_rule_t r;
        if (fw_rule_get(i, &r)) continue;
        char ipb[16], d[150];
        net_format_ip(r.ip, ipb, sizeof(ipb));
        snprintf(d, sizeof(d), "Program: %s  " SYM_BULLET "  Address: %s  " SYM_BULLET "  Port: %s%u  " SYM_BULLET "  %s",
                 r.program[0] ? r.program : "any", r.ip ? ipb : "any", r.port ? "" : "any", r.port, O_PROTO[r.proto == 6 ? 1 : r.proto == 17 ? 2 : 0]);
        if (!r.port) { char *p = strstr(d, "any0"); if (p) memmove(p + 3, p + 4, strlen(p + 4) + 1); }
        cp_toggle(r.name, d, r.enabled, CPA_FW_TOG0 + i);
        cp_button("", NULL, "Remove rule", CPA_FW_DEL0 + i, 1);
    }
    if (!n) cp_note("No rules: every program may connect anywhere.");
    cp_hdr("Add an outbound rule");
    cp_field("Program (its name in Tasks)", cf.fw_prog, 0, CPA_FW_PROG);
    cp_field("Address or host name", cf.fw_host, 0, CPA_FW_HOST);
    cp_field("Port (empty for any)", cf.fw_port, 0, CPA_FW_PORT);
    cp_choice("Protocol", NULL, O_PROTO, 3, cf.fw_proto, CPA_FW_PROTO);
    cp_button("Block", "Blocks what matches everything given above", "Add rule", CPA_FW_ADD, 0);
    cp_hdr("Log");
    char log[800];
    if (fw_log_get(log, sizeof(log))) {
        for (char *l = log; *l; ) { char *e = strchr(l, '\n'); if (e) *e = 0; cp_mono(l); l = e ? e + 1 : l + strlen(l); }
    } else cp_mono("(nothing blocked yet)");
}

static const char *const O_PLAN[] = { "Balanced", "Power saver", "High performance" };
static void cp_page_power(void)
{
    static const char *const plan_desc[] = {
        "Screen off after 10 minutes; your brightness and lock time are kept",
        "Screen off after 2 minutes, lock after 5, brightness at most 70%",
        "The screen stays on, full brightness",
    };
    int plan = setting_get_int("power_plan", 0);
    if (plan < 0 || plan > 2) plan = 0;
    cp_hdr("Power plan");
    cp_choice("Plan", plan_desc[plan], O_PLAN, 3, plan, CPA_PREF(CPP_PLAN));
    cp_note("A plan sets the values below; you can change any of them afterwards.");
    cp_hdr("Plan settings");
    cp_choice("Turn off the display after", NULL, O_MIN, 8, cp_min_index("screen_off_min", 0), CPA_PREF(CPP_SCREEN_OFF));
    cp_choice("Lock the PC after", NULL, O_MIN, 8, cp_min_index("lock_after_min", 0), CPA_PREF(CPP_LOCK));
    cp_slider("Screen brightness", setting_get_int("brightness", 100), 10, 100, CPA_PREF(CPP_BRIGHT));
    cp_hdr("Power buttons");
    cp_button("Lock", "Show the sign-in screen", "Lock", CPA_LOCK, 0);
    cp_button("Sign out", "Close your apps and return to the sign-in screen", "Sign out", CPA_SIGNOUT, 0);
    cp_button("Restart", "Save your files, then restart", "Restart", CPA_RESTART, 0);
    cp_button("Shut down", "Save your files, then turn the PC off", "Shut down", CPA_SHUTDOWN, 1);
}

static char cp_drive_names[8][64];
static const char *cp_drive_ptr[8];
static void cp_backup_progress_rows(void)
{
    if (cp_bk.running) cp_bar(cp_bk.restore ? "Restoring" : "Backing up", 50, cp_bk.phase);
    else if (cp_bk.result[0]) cp_note(cp_bk.result);
}

static void cp_page_backup(void)
{
    drive_info_t d[8];
    char a[160], b[32];
    int n = cp_bk_drives(d, 8), cur = cp_bk_drive_index(d, n);
    cp_hdr("Back up");
    cp_info("What is backed up", "Desktop, Documents, Downloads, Pictures, Music, Videos, Screenshots");
    if (!n) {
        cp_note("Plug in a USB drive, or add a second disk formatted as FAT32 (Disks), to back up to.");
    } else {
        for (int i = 0; i < n; i++) {
            snprintf(cp_drive_names[i], sizeof(cp_drive_names[i]), "%s (%s)", d[i].name, d[i].device);
            cp_drive_ptr[i] = cp_drive_names[i];
        }
        cp_choice("Back up to", NULL, cp_drive_ptr, n, cur, CPA_BK_DRIVE);
        cp_fmt_size(d[cur].free, b, sizeof(b));
        snprintf(a, sizeof(a), "%s free, in %s/KryzenBackup", b, d[cur].mount);
        cp_info("Space on the drive", a);
        cp_backup_progress_rows();
        cp_button("Back up now", "Copies the folders into a new backup named after the date and time", "Back up now", CPA_BK_NOW, 0)->enabled = !cp_bk.running;
    }
    cp_hdr("Restore");
    if (n) {
        static char sets[24][32];
        int ns = cp_bk_sets(d[cur].mount, sets, 24);
        for (int i = 0; i < ns; i++) {
            snprintf(a, sizeof(a), "Into Documents > Restored %s (nothing of yours is overwritten)", sets[i]);
            cp_button(sets[i], a, "Restore", CPA_RESTORE0 + i, 0)->enabled = !cp_bk.running;
        }
        if (!ns) cp_note("No backups of this PC on that drive yet.");
    } else cp_note("Backups are listed here when their drive is plugged in.");
    cp_link("File History", "Back up automatically, on a schedule", GLYPH_FOLDER_LINE, 0x002A9C78, CPA_ITEM(I_FILEHIST));
}

static const char *const O_FREQ[] = { "Every hour", "Every 3 hours", "Every 12 hours", "Daily" };
static const int FREQ_MIN[] = { 60, 180, 720, 1440 };
static const char *const O_KEEP[] = { "Last 3", "Last 5", "Last 10", "All" };
static const int KEEP_N[] = { 3, 5, 10, 0 };
static void cp_page_filehist(void)
{
    drive_info_t d[8];
    char a[96];
    int n = cp_bk_drives(d, 8), cur = cp_bk_drive_index(d, n);
    cp_hdr("File History");
    cp_toggle("Back up my files automatically", "Desktop, Documents, Downloads, Pictures, Music, Videos and Screenshots",
              setting_get_int("fh_on", 0), CPA_FH_ON)->enabled = n > 0;
    if (!n) cp_note("Plug in a USB drive or add a FAT32 disk: File History needs a drive to copy to.");
    else {
        for (int i = 0; i < n; i++) {
            snprintf(cp_drive_names[i], sizeof(cp_drive_names[i]), "%s (%s)", d[i].name, d[i].device);
            cp_drive_ptr[i] = cp_drive_names[i];
        }
        cp_choice("Drive", NULL, cp_drive_ptr, n, cur, CPA_BK_DRIVE);
    }
    cp_choice("How often", NULL, O_FREQ, 4, setting_get_int("fh_freq", 0), CPA_FH_FREQ);
    cp_choice("Keep", "Older backups are deleted from the drive", O_KEEP, 4, setting_get_int("fh_keep", 1), CPA_FH_KEEP);
    int64_t last = setting_get_int("fh_last", 0);
    if (last) {
        sys_time_t t;
        sys_unix_to_time(last, &t);
        snprintf(a, sizeof(a), "%d-%02d-%02d at %02d:%02d", t.year, t.month, t.day, t.hour, t.minute);
    }
    cp_info("Last backup", last ? a : "Never");
    cp_backup_progress_rows();
    cp_button("Run now", "Back up straight away", "Run now", CPA_BK_NOW, 0)->enabled = n > 0 && !cp_bk.running;
    cp_link("Restore files", "Backup and Restore", GLYPH_HISTORY, 0x00169C9C, CPA_ITEM(I_BACKUP));
}

static void cp_page_admin(void)
{
    cp_hdr("Tools");
    cp_link("Device Manager", "Hardware and drivers: enable, disable, uninstall, scan for changes", GLYPH_MENU, 0x00606C80, CPA_APP(AP_DEVMGR));
    cp_link("Disk Management", "Partitions, formatting, labels, resizing (Disks)", GLYPH_DISK, 0x00287878, CPA_APP(AP_DISKS));
    cp_link("Event Viewer", "The system log", GLYPH_LIST, 0x004A5C8C, CPA_ITEM(I_EVENTS));
    cp_link("Task Manager", "Processes, memory, processor (Tasks)", GLYPH_BOLT, 0x00287878, CPA_APP(AP_TASKS));
    cp_link("Registry Editor", "Every setting of the system, as keys and values", GLYPH_GRID, 0x004A5C8C, CPA_APP(AP_REGEDIT));
    cp_link("Environment Variables", "Variables for the Terminal and Linux programs", GLYPH_LIST, 0x00506A9C, CPA_APP(AP_ENV));
    cp_link("Terminal", "Every command of the system", GLYPH_MENU, 0x00303A48, CPA_APP(AP_TERMINAL));
    cp_link("Firewall", "Outbound rules and pings", CS_FLAME, 0x00D2582A, CPA_ITEM(I_FIREWALL));
    cp_link("System Information", "Processor, memory, versions", GLYPH_DISPLAY, 0x002B6CD9, CPA_ITEM(I_SYSTEM));
    cp_link("Disk check", "Check the system disk for errors", GLYPH_CHECK, 0x00239C58, CPA_ITEM(I_SECURITY));
    cp_hdr("Free up disk space");
    long trash = vfs_size("/kryzen/trash");
    char a[64], b[24];
    cp_fmt_size(trash > 0 ? (uint64_t)trash : 0, b, sizeof(b));
    snprintf(a, sizeof(a), "The Recycle Bin uses %s", b);
    cp_button("Empty the Recycle Bin", a, "Empty", CPA_FX_TRASH, 0);
}

static const char *const O_EVFILTER[] = { "All", "Errors", "Devices", "Network", "Firewall", "Time" };
static void cp_page_events(void)
{
    static char log[65536];
    cp_hdr("Show");
    cp_choice("Messages", NULL, O_EVFILTER, 6, cf.ev_filter, CPA_EV_FILTER);
    cp_button("Refresh", "Read the log again", "Refresh", CPA_EV_REFRESH, 0);
    cp_button("Save the log to a file", "Into Documents, as a text file", "Save", CPA_EV_SAVE, 0);
    cp_hdr("Log");
    size_t n = klog_read(log, sizeof(log));
    log[n] = 0;
    /* newest last in the log: collect the matching lines, show the last 150 */
    static const char *starts[4096];
    int cnt = 0;
    for (char *l = log; *l && cnt < 4096; ) {
        char *e = strchr(l, '\n');
        if (e) *e = 0;
        int keep = 1;
        switch (cf.ev_filter) {
        case 1: keep = cp_lower_has(l, "error") || cp_lower_has(l, "fail") || cp_lower_has(l, "warn"); break;
        case 2: keep = cp_lower_has(l, "[dev") || cp_lower_has(l, "[usb") || cp_lower_has(l, "[pci") || cp_lower_has(l, "[ahci") ||
                       cp_lower_has(l, "[input") || cp_lower_has(l, "[audio") || cp_lower_has(l, "[nvme"); break;
        case 3: keep = cp_lower_has(l, "[net") || cp_lower_has(l, "[dhcp") || cp_lower_has(l, "[dns") || cp_lower_has(l, "[tls"); break;
        case 4: keep = cp_lower_has(l, "[firewall"); break;
        case 5: keep = cp_lower_has(l, "[time"); break;
        }
        if (keep && *l) starts[cnt++] = l;
        l = e ? e + 1 : l + strlen(l);
    }
    for (int i = cnt > 150 ? cnt - 150 : 0; i < cnt; i++) cp_mono(starts[i]);
    if (!cnt) cp_mono("(no messages of this kind)");
}

static void cp_page_recovery(void)
{
    cp_hdr("Reset this PC");
    cp_button("Reset settings", "Settings, the AI's setup and the registry go back to their defaults. Accounts and files stay.",
              "Reset", CPA_RESET1, 1);
    cp_button("Remove everything", "Every account and its files, saved keys, logs and installed apps. The PC starts like new.",
              "Reset", CPA_RESET2, 1);
    cp_button("Remove everything and reinstall software", "Also unpacks the built-in Linux, Windows and Tor software again",
              "Reset", CPA_RESET3, 1);
    cp_note("An administrator's password is asked for first. The PC restarts at once.");
    cp_hdr("Restart");
    cp_button("Restart now", "Save your files and restart", "Restart", CPA_RESTART, 0);
    cp_link("Back up first", "Copy your files to a drive before a reset", GLYPH_HISTORY, 0x00169C9C, CPA_ITEM(I_BACKUP));
}

static int cp_ts_sound_ran, cp_ts_time_ran;
static void cp_page_trouble(void)
{
    char a[160];
    cp_hdr("Internet connections");
    cp_button("Find and fix problems connecting to the internet", "Checks the adapter, address, router, names and the internet",
              cp_nt.running ? "Running" : "Run", CPA_TS_NET, 0)->enabled = !cp_nt.running;
    cp_nt_rows();
    if (cp_nt.done && !net_adapter_enabled()) cp_button("Fix: turn the adapter on", NULL, "Fix", CPA_NET_ADAPTER, 0);
    if (cp_nt.done && net_is_offline() && net_adapter_enabled()) cp_toggle("Fix: airplane mode", NULL, 1, CPA_PREF(CPP_AIRPLANE));
    if (cp_nt.done && !net_is_static()) cp_button("Fix: ask the network for a new address", NULL, "Renew", CPA_NET_RENEW, 0);
    cp_hdr("Playing sound");
    cp_button("Find and fix problems playing sound", "Checks the sound card, whether it is on, the volume and mute", "Run", CPA_TS_SOUND, 0);
    if (cp_ts_sound_ran) {
        int ready = g_kstate.audio_ready, on = audio_is_enabled(), mute = setting_get_int("mute", 0), vol = setting_get_int("volume", 80);
        cp_note(ready ? SYM_CHECK "  A sound card was found" : SYM_TIMES "  No sound card was found (no driver for it)");
        if (ready) cp_note(on ? SYM_CHECK "  The sound card is on" : SYM_TIMES "  The sound card is turned off");
        if (ready) { snprintf(a, sizeof(a), "%s  Volume %d%%%s", !mute && vol >= 10 ? SYM_CHECK : SYM_TIMES, vol, mute ? ", muted" : ""); cp_note(a); }
        if (ready && (!on || mute || vol < 10)) cp_button("Fix: turn sound on, unmute, volume 60%", NULL, "Fix", CPA_TS_SOUND_FIX, 0);
        if (ready && on) cp_button("Play a test sound", NULL, "Test", CPA_SND_TEST, 0);
    }
    cp_hdr("Software installs");
    cp_button("Finish software that did not finish installing", "Sets up Debian packages left half-installed (dpkg --configure -a)",
              "Run", CPA_TS_DPKG, 0);
    cp_hdr("Keyboard");
    snprintf(a, sizeof(a), kbd_remap_count() ? "%d key(s) are remapped or turned off" : "No keys are remapped", kbd_remap_count());
    cp_info("Key mapping", a);
    if (kbd_remap_count()) cp_button("Fix: put every key back as it was", "Removes all key mappings", "Fix", CPA_TS_KEYS, 0);
    cp_hdr("Clock");
    cp_button("Check the clock against internet time", NULL, "Run", CPA_TS_TIME, 0);
    if (cp_ts_time_ran) {
        int64_t when;
        int s = net_time_sync_status(&when);
        cp_note(s == 2 ? SYM_CHECK "  The clock was checked against an internet time server" : s == 1 ? "Asking the time server..."
                       : SYM_TIMES "  No time server answered (is the PC online?)");
    }
    cp_hdr("Disk");
    cp_link("Check the disk for errors", "Security and Maintenance", GLYPH_CHECK, 0x00239C58, CPA_ITEM(I_SECURITY));
    cp_hdr("AI");
    cp_info("Online model", ai_cloud_status());
    cp_link("AI settings", NULL, GLYPH_BOLT, 0x007B5CFF, CPA_AI_SETTINGS);
}

static void cp_page_ai(void)
{
    char a[128];
    cp_hdr("AI");
    cp_toggle("The AI controls this PC", assistant_has_name() ? "Apps, files, settings and resources, by voice or text"
                                                             : "Give it a name in the AI settings first",
              assistant_enabled(), CPA_AI_ON)->enabled = assistant_has_name();
    snprintf(a, sizeof(a), "%s", assistant_has_name() ? assistant_name() : "Not named yet");
    cp_info("Name", a);
    cp_toggle("Voice commands", "It listens to the microphone for its name", assistant_listening(), CPA_AI_VOICEIN)->enabled = assistant_enabled();
    cp_info("Online model", ai_cloud_status());
    cp_link("AI settings", "Name, voice, model, memory and what it may do", GLYPH_BOLT, 0x007B5CFF, CPA_AI_SETTINGS);
}

static void cp_page_netcenter(void)
{
    net_info_t ni;
    char a[64], b[64];
    net_get_info(&ni);
    cp_hdr("Your network");
    const char *st = !ni.adapter ? "No supported network adapter" : !net_adapter_enabled() ? "Adapter turned off"
                   : net_is_offline() ? "Airplane mode" : !ni.link ? "Cable unplugged" : ni.configured ? "Connected" : "Getting an address...";
    cp_info("Status", st);
    cp_info("Connection type", ni.adapter ? "Ethernet" : "None");
    if (ni.configured) {
        net_format_ip(ni.ip, a, sizeof(a)); net_format_ip(ni.mask, b, sizeof(b));
        char c[96]; snprintf(c, sizeof(c), "%s / %s (%s)", a, b, net_is_static() ? "fixed" : "DHCP");
        cp_info("IPv4 address", c);
        net_format_ip(ni.gateway, a, sizeof(a)); cp_info("Default gateway", a);
        net_format_ip(ni.dns, a, sizeof(a)); cp_info("DNS server", a);
    }
    if (ni.adapter) {
        snprintf(a, sizeof(a), "%02X-%02X-%02X-%02X-%02X-%02X", ni.mac[0], ni.mac[1], ni.mac[2], ni.mac[3], ni.mac[4], ni.mac[5]);
        cp_info("Physical address (MAC)", a);
        snprintf(a, sizeof(a), "%u received, %u sent", (unsigned)ni.rx_frames, (unsigned)ni.tx_frames);
        cp_info("Packets", a);
    }
    cp_hdr("Airplane mode");
    cp_toggle("Airplane mode", "Stops all network traffic", net_is_offline() && net_adapter_enabled(), CPA_PREF(CPP_AIRPLANE));
    cp_hdr("Connection test");
    cp_button("Test the connection", "Adapter, address, router, names, internet", cp_nt.running ? "Testing" : "Test", CPA_NET_TEST, 0)->enabled = !cp_nt.running;
    cp_nt_rows();
    cp_hdr("Tasks");
    cp_button("Renew the address", net_is_static() ? "This PC uses a fixed address" : "Ask DHCP for an address again", "Renew", CPA_NET_RENEW, 0)->enabled = !net_is_static();
    cp_link("Change adapter settings", "Turn the adapter on or off; fixed IP address and DNS", CS_GLOBE, 0x00208CB0, CPA_ITEM(I_NETCONN));
    cp_link("Firewall", "Outbound rules and pings", CS_FLAME, 0x00D2582A, CPA_ITEM(I_FIREWALL));
    cp_link("Internet Options", "Proxy server", CS_GLOBE, 0x002E7FD0, CPA_ITEM(I_INTERNET));
}

static const char *const O_IPMODE[] = { "Automatic (DHCP)", "Use this address" };
static const char *const O_DNSMODE[] = { "Automatic", "Use this server" };
static void cp_page_netconn(void)
{
    net_info_t ni;
    net_get_info(&ni);
    if (!cf.ip_loaded) {                        /* fill the form with what is in use */
        net_config_t c;
        net_config_get(&c);
        cf.ip_static = c.use_static;
        cf.dns_manual = c.dns != 0;
        net_format_ip(c.use_static ? c.ip : ni.ip, cf.ip, sizeof(cf.ip));
        net_format_ip(c.use_static ? c.mask : ni.mask, cf.mask, sizeof(cf.mask));
        net_format_ip(c.use_static ? c.gateway : ni.gateway, cf.gw, sizeof(cf.gw));
        net_format_ip(c.dns ? c.dns : ni.dns, cf.dns, sizeof(cf.dns));
        cf.ip_loaded = 1;
    }
    cp_hdr("Ethernet adapter");
    if (!ni.adapter) cp_note("No supported network adapter was found on this PC.");
    else {
        static dev_info_t d[48];
        int n = devmgr_list(d, 48);
        for (int i = 0; i < n; i++) if (!strcmp(d[i].type, "Network")) { cp_info("Adapter", d[i].name); break; }
        cp_toggle("Adapter on", "Off: no traffic at all, as if unplugged", net_adapter_enabled(), CPA_NET_ADAPTER);
    }
    cp_hdr("IPv4 address");
    cp_choice("Get the address", NULL, O_IPMODE, 2, cf.ip_static, CPA_IP_MODE);
    cp_field("IP address", cf.ip, 0, CPA_IP_ADDR)->enabled = cf.ip_static;
    cp_field("Subnet mask", cf.mask, 0, CPA_IP_MASK)->enabled = cf.ip_static;
    cp_field("Default gateway", cf.gw, 0, CPA_IP_GW)->enabled = cf.ip_static;
    cp_hdr("DNS server");
    cp_choice("DNS server", NULL, O_DNSMODE, 2, cf.dns_manual, CPA_DNS_MODE);
    cp_field("Preferred DNS server", cf.dns, 0, CPA_DNS_ADDR)->enabled = cf.dns_manual;
    cp_button("Apply", "Saves these settings for this PC and uses them now", "Apply", CPA_IP_APPLY, 0);
}

static void cp_proxy_load(void)
{
    if (cf.px_loaded) return;
    char v[96] = "";
    reg_get_text("HKCU\\Environment", "http_proxy", v, sizeof(v));
    cf.px_on = v[0] != 0;
    const char *p = strstr(v, "://");
    snprintf(cf.px_addr, sizeof(cf.px_addr), "%s", p ? p + 3 : v);
    size_t l = strlen(cf.px_addr);
    if (l && cf.px_addr[l - 1] == '/') cf.px_addr[l - 1] = 0;
    v[0] = 0;
    reg_get_text("HKCU\\Environment", "no_proxy", v, sizeof(v));
    snprintf(cf.px_bypass, sizeof(cf.px_bypass), "%s", v[0] ? v : "localhost,127.0.0.1");
    cf.px_loaded = 1;
}

static void cp_page_internet(void)
{
    char m[120];
    cp_proxy_load();
    cp_hdr("Proxy server");
    cp_toggle("Use a proxy server", "For Linux and Windows programs started after this (http_proxy, https_proxy)", cf.px_on, CPA_PX_ON);
    cp_field("Address and port", cf.px_addr, 0, CPA_PX_ADDR)->enabled = cf.px_on;
    cp_field("Don't use it for", cf.px_bypass, 0, CPA_PX_BYPASS)->enabled = cf.px_on;
    cp_button("Apply", "Saves the proxy for your account", "Apply", CPA_PX_APPLY, 0);
    cp_note("Example: 192.168.1.10:3128. Saved in your Environment Variables.");
    cp_hdr("Web browser");
    int st = torbrowser_state(m, sizeof(m));
    static const char *const ts[] = { "Not installed", "Installing", "Installed", "Running", "Failed" };
    cp_info("Tor Browser", ts[st >= 0 && st < 5 ? st : 0]);
    if (torbrowser_installed()) cp_button("Open the web browser", NULL, "Open", CPA_TOR_OPEN, 0);
    else cp_button("Install Tor Browser", "From the signed copy the system carries", "Install", CPA_TOR_INSTALL, 0)->enabled = st != TB_INSTALLING;
}

static void cp_page_devices(void)
{
    static dev_info_t d[48];
    static const char *const st[] = { "Working", "No driver", "Not working", "Turned off" };
    char a[120];
    cp_hdr("Printers");
    {
        char nm[64], langs[96];
        int can = 0, n = 0;
        for (int i = 0; usb_printer_info(i, nm, sizeof(nm), langs, sizeof(langs), &can) == 0 && i < 8; i++, n++)
            cp_button(nm, can ? "Ready: prints text" : "Connected; it needs IPP over USB, which Kryzen OS does not have yet",
                      "Print a test page", CPA_PRINT0 + i, 0)->enabled = can;
        if (!n) cp_note("No printer is connected. USB printers appear here when they are plugged in.");
    }
    cp_hdr("Bluetooth");
    {
        char s[96], nm[64], addr[24];
        const char *kind;
        int rssi, host = host_bt_status(s, sizeof(s));
        int r = host == 1 ? 1 : bt_status(s, sizeof(s));
        if (r < 0) cp_info("Bluetooth adapter", "None found on this PC");
        else {
            cp_info("Bluetooth adapter", s);
            int scanning = host == 1 ? host_bt_scanning() : bt_scanning();
            cp_button("Add a device", scanning ? "Looking for devices nearby..." : "Look for phones, headsets, keyboards nearby",
                      "Scan", CPA_BT_SCAN, 0)->enabled = !scanning;
            if (host == 1) {
                for (int i = 0; i < 16 && host_bt_device(i, nm, sizeof(nm), addr, sizeof(addr)) == 0; i++) {
                    snprintf(a, sizeof(a), "%s", addr);
                    cp_info(nm, a);
                }
                if (host_bt_scan_status()[0]) cp_note(host_bt_scan_status());
            } else {
                for (int i = 0; i < 16 && bt_device(i, nm, sizeof(nm), addr, sizeof(addr), &kind, &rssi) == 0; i++) {
                    snprintf(a, sizeof(a), "%s  " SYM_BULLET "  %s  " SYM_BULLET "  signal %d dBm", kind, addr, rssi);
                    cp_info(nm, a);
                }
            }
        }
    }
    int n = devmgr_list(d, 48);
    static const char *const groups[] = { "Input", "Storage", "Network", "Audio", "Display", "USB" };
    for (size_t g = 0; g < sizeof(groups) / sizeof(groups[0]); g++) {
        int any = 0;
        for (int i = 0; i < n; i++) {
            int match = !strcmp(d[i].type, groups[g]) || (g == 0 && (!strcmp(d[i].type, "Keyboard") || !strcmp(d[i].type, "Mouse")));
            if (!match) continue;
            if (!any) { char h[40]; snprintf(h, sizeof(h), "%s devices", groups[g]); cp_hdr(h); any = 1; }
            snprintf(a, sizeof(a), "%s%s%s", st[d[i].state & 3], d[i].vendor[0] ? "  " SYM_BULLET "  " : "", d[i].vendor);
            cp_info(d[i].name, a);
        }
    }
    cp_hdr("Hardware");
    cp_button("Scan for hardware changes", "Finds devices plugged in or removed", "Scan", CPA_HW_RESCAN, 0);
    cp_link("Device Manager", "Drivers: enable, disable, uninstall", GLYPH_MENU, 0x00606C80, CPA_APP(AP_DEVMGR));
}

static void cp_page_sound(void)
{
    static dev_info_t d[48];
    int n = devmgr_list(d, 48);
    const char *card = NULL;
    for (int i = 0; i < n; i++) if (!strcmp(d[i].type, "Audio")) { card = d[i].name; break; }
    cp_hdr("Playback");
    cp_slider("Volume", setting_get_int("volume", 80), 0, 100, CPA_PREF(CPP_VOLUME))->enabled = g_kstate.audio_ready;
    cp_toggle("Mute", "No sound from the speakers", setting_get_int("mute", 0), CPA_PREF(CPP_MUTE));
    cp_button("Test", "Plays a short chime through the speakers", "Test", CPA_SND_TEST, 0)->enabled = g_kstate.audio_ready && audio_is_enabled();
    if (assistant_enabled()) cp_slider("Volume of the AI's voice", setting_get_int("voice_volume", 100), 0, 100, CPA_PREF(CPP_VOICEVOL));
    cp_hdr("Sound card");
    cp_info("Device", card ? card : "No sound card found");
    if (card) cp_toggle("Sound card on", "Off: no sound at all, as if it were not there", audio_is_enabled(), CPA_SND_CARD);
    cp_hdr("Recording");
    cp_info("Microphone", audio_mic_is_ready() ? "Ready" : kernel_voice_bridge_connected() ? "The host's microphone, through the voice bridge" : "None found");
    cp_info("Used by", !assistant_mic_wanted() ? "Nothing at the moment" : assistant_listening() ? "Voice commands" : "Voice sign-in");
    cp_link("Speech Recognition", "Voice commands and the spoken voice", GLYPH_MIC, 0x00B04880, CPA_ITEM(I_SPEECH));
}

static const char *const O_SPEED[] = { "Slow", "Normal", "Fast", "Fastest" };
static const char *const O_SCROLL[] = { "1 line", "3 lines", "5 lines", "10 lines" };
static void cp_page_mouse(void)
{
    char a[96];
    cp_hdr("Buttons");
    cp_toggle("Switch primary and secondary buttons", "For left-handed use", setting_get_int("mouse_swap", 0), CPA_PREF(CPP_MSWAP));
    cp_slider("Double-click speed (ms)", setting_get_int("double_click_ms", 500), 200, 900, CPA_PREF(CPP_DBL));
    snprintf(a, sizeof(a), "Two clicks within %d ms count as a double-click", setting_get_int("double_click_ms", 500));
    cp_button("Test the speed", cf.dbl_last == 2 ? "Double-click detected" : a, cf.dbl_last == 2 ? "Again" : "Double-click me", CPA_DBL_TEST, 0);
    cp_hdr("Pointer");
    int sp = setting_get_int("mouse_speed", 2) - 1;
    cp_choice("Pointer speed", NULL, O_SPEED, 4, sp < 0 || sp > 3 ? 1 : sp, CPA_PREF(CPP_MSPEED));
    cp_hdr("Wheel");
    int sl = setting_get_int("scroll_lines", 3), si = sl <= 1 ? 0 : sl <= 3 ? 1 : sl <= 5 ? 2 : 3;
    cp_choice("Each notch scrolls", NULL, O_SCROLL, 4, si, CPA_PREF(CPP_SCROLL));
}

static char cp_layout_names[24][40];
static const char *cp_layout_ptr[24];
static void cp_page_keyboard(void)
{
    char a[160];
    cp_hdr("Character repeat");
    cp_slider("Repeat delay (ms)", setting_get_int("key_repeat_delay", 500), 250, 1000, CPA_PREF(CPP_KDELAY));
    cp_slider("Repeat rate (characters a second)", setting_get_int("key_repeat_rate", 30), 2, 30, CPA_PREF(CPP_KRATE));
    cp_field("Click here and hold down a key to test", cf.kb_test, 0, CPA_KB_TEST);
    cp_hdr("Keyboard layout");
    int nl = kbd_layout_count();
    if (nl > 24) nl = 24;
    for (int i = 0; i < nl; i++) {
        snprintf(cp_layout_names[i], sizeof(cp_layout_names[i]), "%s", kbd_layout_name(i));
        cp_layout_ptr[i] = cp_layout_names[i];
    }
    cp_choice("Layout", "What each key types", cp_layout_ptr, nl, kbd_layout_get(), CPA_PREF(CPP_KLAYOUT));
    cp_hdr("Key mapping");
    cp_note("Turn a key into another key, or switch it off, for every app. Works on USB and PS/2 keyboards.");
    int nm = kbd_remap_count();
    for (int i = 0; i < nm; i++) {
        int from, to;
        if (kbd_remap_get(i, &from, &to)) continue;
        cp_row_t *r = cp_add(CPR_KEYMAP, kbd_code_name(from));
        snprintf(r->text, sizeof(r->text), "%s", kbd_code_name(to));
        r->id = CPA_KM_DEL0 + i;
    }
    if (!nm) cp_note("No keys are remapped.");
    if (cf.km_capture) {
        snprintf(a, sizeof(a), "Press the key %s now...", cf.km_capture == 1 ? "to remap" : "it should become");
        cp_note(a);
    }
    snprintf(a, sizeof(a), "%s", cf.km_from >= 0 ? kbd_code_name(cf.km_from) : "Not chosen");
    cp_button("Key", a, cf.km_capture == 1 ? "Waiting..." : "Press a key", CPA_KM_CAP_FROM, 0);
    cp_field("...or type its name (e.g. Caps Lock)", "", 0, CPA_KM_FROM);
    snprintf(a, sizeof(a), "%s", cf.km_to > 0 ? kbd_code_name(cf.km_to) : cf.km_to == 0 ? "(off)" : "Not chosen");
    cp_button("Becomes", a, cf.km_capture == 2 ? "Waiting..." : "Press a key", CPA_KM_CAP_TO, 0);
    cp_field("...or type its name (e.g. Left Ctrl)", "", 0, CPA_KM_TO);
    cp_button("Switch the key off instead", NULL, "Turn off", CPA_KM_OFF, 0);
    cp_button("Save the mapping", NULL, "Add mapping", CPA_KM_ADD, 0)->enabled = cf.km_from > 0 && cf.km_to >= 0;
    cp_hdr("Common mappings");
    cp_button("Caps Lock becomes Ctrl", NULL, "Use", CPA_KM_PRESET_CAPSCTRL, 0);
    cp_button("Swap Caps Lock and Left Ctrl", NULL, "Use", CPA_KM_PRESET_SWAP, 0);
    cp_button("Turn Caps Lock off", NULL, "Use", CPA_KM_PRESET_CAPSOFF, 0);
    cp_button("Turn Insert off", NULL, "Use", CPA_KM_PRESET_INSOFF, 0);
    if (nm) cp_button("Remove every mapping", "All keys work as printed again", "Clear", CPA_KM_CLEAR, 1);
    cp_hdr("In the Terminal");
    cp_mono("keymap                      list the mappings");
    cp_mono("keymap keys                 names of the keys");
    cp_mono("keymap add capslock lctrl   Caps Lock becomes Left Ctrl");
    cp_mono("keymap off insert           switch a key off");
    cp_mono("keymap remove capslock      back to normal");
    cp_mono("keymap clear                remove every mapping");
    cp_mono("set key_repeat_delay 250    set key_repeat_rate 20");
    cp_hdr("Shortcuts");
    cp_link("Keyboard shortcuts", "Every shortcut of the desktop", GLYPH_KEYBOARD, 0x00506A9C, CPA_SHORTCUTS);
}

static void cp_page_autoplay(void)
{
    cp_hdr("AutoPlay");
    cp_toggle("Use AutoPlay for USB drives", "When a USB drive is plugged in, open it in This PC; off: do nothing",
              setting_get_int("autoplay", 1), CPA_PREF(CPP_AUTOPLAY));
}

static char cp_res_names[20][16];
static const char *cp_res_ptr[20];
static void cp_page_display(void)
{
    char a[80];
    cp_hdr("Brightness and colour");
    cp_slider("Brightness", setting_get_int("brightness", 100), 10, 100, CPA_PREF(CPP_BRIGHT));
    cp_toggle("Night light", "Warmer colours, easier on the eyes in the evening", setting_get_int("night_light", 0), CPA_PREF(CPP_NIGHT));
    cp_slider("Night light strength", setting_get_int("night_light_strength", 50), 0, 100, CPA_PREF(CPP_NIGHT_STR));
    cp_toggle("Schedule night light", "On from 19:00 to 07:00", setting_get_int("night_light_auto", 0), CPA_PREF(CPP_NIGHT_AUTO));
    cp_hdr("Resolution");
    int n = fb_mode_count(), cur = -1;
    if (n > 20) n = 20;
    for (int i = 0; i < n; i++) {
        int mw, mh;
        fb_mode_get(i, &mw, &mh);
        snprintf(cp_res_names[i], sizeof(cp_res_names[i]), "%dx%d", mw, mh);
        cp_res_ptr[i] = cp_res_names[i];
        if ((uint32_t)mw == fb_get_width() && (uint32_t)mh == fb_get_height()) cur = i;
    }
    if (n > 1) cp_choice("Display resolution", NULL, cp_res_ptr, n, cur, CPA_PREF(CPP_RES));
    else {
        snprintf(a, sizeof(a), "%u x %u (this display adapter cannot change it)", fb_get_width(), fb_get_height());
        cp_info("Display resolution", a);
    }
    cp_hdr("Screen");
    cp_choice("Turn the screen off after", NULL, O_MIN, 8, cp_min_index("screen_off_min", 0), CPA_PREF(CPP_SCREEN_OFF));
}

static void cp_page_mobility(void)
{
    cp_hdr("Mobility Center");
    cp_slider("Brightness", setting_get_int("brightness", 100), 10, 100, CPA_PREF(CPP_BRIGHT));
    cp_slider("Volume", setting_get_int("volume", 80), 0, 100, CPA_PREF(CPP_VOLUME));
    cp_toggle("Mute", NULL, setting_get_int("mute", 0), CPA_PREF(CPP_MUTE));
    cp_toggle("Presentation mode", "Notifications stay quiet and the screen never turns off", setting_get_int("presentation", 0), CPA_PRESENT);
    cp_toggle("Night light", NULL, setting_get_int("night_light", 0), CPA_PREF(CPP_NIGHT));
    cp_toggle("Airplane mode", NULL, net_is_offline() && net_adapter_enabled(), CPA_PREF(CPP_AIRPLANE));
    cp_link("Display", "Resolution and colour", GLYPH_SUN, 0x003A70D8, CPA_ITEM(I_DISPLAY));
}

static const char *const O_VOICE[] = { "Male", "Female" };
static void cp_page_speech(void)
{
    cp_hdr("Voice commands");
    if (!assistant_enabled()) cp_note("Voice commands are given to the AI: turn the AI on first.");
    cp_toggle("Listen for voice commands", "Say the AI's name, then what to do", assistant_listening(), CPA_PREF(CPP_VOICEIN))->enabled = assistant_enabled();
    cp_info("Microphone", audio_mic_is_ready() ? "Ready" : kernel_voice_bridge_connected() ? "Through the voice bridge" : "None found");
    cp_info("Voice bridge", kernel_voice_bridge_connected() ? "Connected" : "Not connected");
    cp_toggle("Online speech", "Hear and speak with the online provider's voice", ai_online_speech_enabled(), CPA_PREF(CPP_AISPEECH))->enabled = assistant_enabled();
    cp_hdr("Text to speech");
    cp_choice("Voice", NULL, O_VOICE, 2, assistant_voice_female(), CPA_PREF(CPP_AIVOICE));
    cp_button("Hear it", "Says a sentence with this voice", "Preview", CPA_SPEECH_PREVIEW, 0);
    cp_slider("Voice volume", setting_get_int("voice_volume", 100), 0, 100, CPA_PREF(CPP_VOICEVOL));
    cp_toggle("Read notifications aloud", NULL, setting_get_int("narrator", 0), CPA_PREF(CPP_NARRATOR));
    cp_link("AI settings", "Name, voice sign-in, model", GLYPH_BOLT, 0x007B5CFF, CPA_AI_SETTINGS);
}

/* Debian packages: loaded once when the page opens, again after a job */
static apt_installed_t *cp_apt;
static int cp_apt_n = -1;
static uint32_t cp_apt_job;
static void cp_apt_load(void)
{
    if (!cp_apt) cp_apt = (apt_installed_t *)kmalloc_large(3000 * sizeof(apt_installed_t));
    cp_apt_n = cp_apt ? apt_installed_list(cp_apt, 3000) : 0;
}

static pkg_info_t cp_pkgs[16];
static int cp_npkgs;
static void cp_page_programs(void)
{
    char a[160], b[24];
    cp_hdr("Kryzen apps");
    cp_npkgs = pkg_list(cp_pkgs, 16);
    for (int i = 0; i < cp_npkgs; i++) {
        snprintf(a, sizeof(a), "Version %s  " SYM_BULLET "  %s", cp_pkgs[i].version, cp_pkgs[i].publisher[0] ? cp_pkgs[i].publisher : "unknown publisher");
        cp_button(cp_pkgs[i].title, a, "Uninstall", CPA_PKG_DEL0 + i, 1)->enabled = user_is_admin();
    }
    if (!cp_npkgs) cp_note("No apps installed from .jpk packages.");
    cp_link("Get apps", "Install apps and Debian software (Apps)", CS_APPS, 0x00D47A1E, CPA_APP(AP_STORE));
    cp_hdr("Debian software");
    if (cp_apt_n < 0) cp_apt_load();
    if (cp_apt_job) {
        int s = apt_store_job_state(cp_apt_job);
        if (s == 0) cp_note("Removing... progress shows in the Terminal.");
        else { cp_apt_job = 0; cp_apt_load(); cp_say(s == 1 ? CP_OK : CP_ERR, s == 1 ? "Uninstalled." : "The package could not be removed (see the Terminal)."); }
    }
    uint64_t total = 0;
    for (int i = 0; i < cp_apt_n; i++) total += cp_apt[i].size_kb;
    cp_fmt_size(total * 1024, b, sizeof(b));
    snprintf(a, sizeof(a), "%d packages, %s", cp_apt_n, b);
    cp_info("Installed", a);
    cp_field("Find", cf.pk_filter, 0, CPA_PK_FILTER);
    int shown = 0, matched = 0;
    for (int i = 0; i < cp_apt_n; i++) {
        if (cf.pk_filter[0] && !cp_lower_has(cp_apt[i].name, cf.pk_filter) && !cp_lower_has(cp_apt[i].summary, cf.pk_filter)) continue;
        matched++;
        if (shown >= cf.pk_shown || cp.nrows > CP_MAX_ROWS - 40) continue;
        cp_fmt_size((uint64_t)cp_apt[i].size_kb * 1024, b, sizeof(b));
        snprintf(a, sizeof(a), "%s  " SYM_BULLET "  %s  " SYM_BULLET "  %s", cp_apt[i].version, b, cp_apt[i].summary);
        cp_row_t *r = cp_button(cp_apt[i].name, a, cp_apt[i].required ? "Required" : "Uninstall", CPA_APT_DEL0 + i, !cp_apt[i].required);
        r->enabled = !cp_apt[i].required && user_is_admin() && !cp_apt_job;
        shown++;
    }
    if (matched > shown) {
        snprintf(a, sizeof(a), "%d more match", matched - shown);
        cp_button(a, "Narrow the list with Find, or show more", "Show more", CPA_PK_MORE, 0);
    }
    cp_hdr("Windows programs");
    {
        static char wl[4096];
        int n = windows_programs(wl, sizeof(wl)), k = 0;
        for (char *l = wl; n > 0 && *l && k < 24; k++) {
            char *e = strchr(l, '\n');
            if (e) *e = 0;
            char *tab = strchr(l, '\t');
            if (tab) { *tab = 0; cp_button(l, tab + 1, "Open", CPA_WINRUN0 + k, 0); }
            l = e ? e + 1 : l + strlen(l);
        }
        if (n <= 0) cp_note(windows_installed() ? "No Windows programs installed yet." : "Windows programs need the Windows layer (below).");
    }
    cp_hdr("Kryzen features");
    cp_toggle("Windows commands and registry", "dir, copy, tasklist, reg ... in the Terminal", setting_get_int("host_nt", 1), CPA_HOST_NT);
    cp_toggle("Debian Linux layer", "Linux programs, apt and dpkg", setting_get_int("host_linux", 1), CPA_HOST_LINUX);
    {
        char m[120];
        int ls = layers_state(m, sizeof(m));
        if (ls != LAYERS_READY && layers_present())
            cp_button("Built-in Linux, Windows and Tor software", m[0] ? m : "Not unpacked yet", "Install", CPA_LAYERS_INSTALL, 0)->enabled = ls != LAYERS_INSTALLING;
        int ws = windows_state(m, sizeof(m));
        static const char *const wsn[] = { "Not installed", "Installing...", "Installed", "Running", "Failed" };
        cp_button("Windows programs (Wine)", ws == WIN_INSTALLING && m[0] ? m : wsn[ws >= 0 && ws < 5 ? ws : 0],
                  windows_installed() ? "Installed" : "Install", CPA_WIN_INSTALL, 0)->enabled = !windows_installed() && ws != WIN_INSTALLING;
        int ts = torbrowser_state(m, sizeof(m));
        cp_button("Tor Browser", ts == TB_INSTALLING && m[0] ? m : torbrowser_installed() ? "Installed" : "Not installed",
                  torbrowser_installed() ? "Installed" : "Install", CPA_TOR_INSTALL2, 0)->enabled = !torbrowser_installed() && ts != TB_INSTALLING;
    }
    cp_hdr("Updates");
    cp_button("Check for updates", "Downloads the latest list of Debian software (apt update), in the Terminal", "Check", CPA_UPDATES, 0)->enabled = user_is_admin();
    cp_button("Install updates", "Updates every installed Debian package (apt upgrade), in the Terminal", "Update", CPA_UPD_INSTALL, 0)->enabled = user_is_admin();
    cp_link("Get apps", "Search and install Debian software (Apps)", CS_APPS, 0x00D47A1E, CPA_APP(AP_STORE));
}

/* the apps a file type can be opened with */
static char cp_open_names[40][48];
static const char *cp_open_ptr[40];
static int cp_open_n;
static void cp_open_list(void)
{
    static const char *const fixed[] = { "Notepad", "Photos", "Tor Browser", "Apps", "Registry Editor", "Windows programs",
                                         "Microsoft Word", "Microsoft Excel", "Microsoft PowerPoint" };
    cp_open_n = 0;
    for (size_t i = 0; i < sizeof(fixed) / sizeof(fixed[0]); i++) snprintf(cp_open_names[cp_open_n++], 48, "%s", fixed[i]);
    int n = desktop_app_count();
    for (int i = 0; i < n && cp_open_n < 40; i++) {
        char about[8];
        if (desktop_app_kind(i, about, sizeof(about)) != DESKTOP_APP_LINUX) continue;
        desktop_app_t *app = desktop_app_get(i);
        if (app && app->name) snprintf(cp_open_names[cp_open_n++], 48, "%s", app->name);
    }
    for (int i = 0; i < cp_open_n; i++) cp_open_ptr[i] = cp_open_names[i];
}

static char cp_assoc_ext[64][20];
static int cp_assoc_n;
static void cp_page_defaults(void)
{
    cp_hdr("File types");
    cp_open_list();
    int hk = reg_open_key("HKCR", 0);
    cp_assoc_n = 0;
    for (int i = 0; hk >= 0 && cp_assoc_n < 64; i++) {
        int k = reg_key_child(hk, i);
        if (k < 0) break;
        const char *nm = reg_key_name(k);
        if (!nm || nm[0] != '.') continue;
        char app[48] = "", path[64];
        snprintf(path, sizeof(path), "HKCR\\%s", nm);
        reg_get_text(path, "", app, sizeof(app));
        int cur = -1;
        for (int j = 0; j < cp_open_n; j++) if (!strcmp(cp_open_names[j], app)) cur = j;
        snprintf(cp_assoc_ext[cp_assoc_n], sizeof(cp_assoc_ext[0]), "%s", nm);
        char label[40];
        snprintf(label, sizeof(label), "%s files", nm);
        cp_choice(label, NULL, cp_open_ptr, cp_open_n, cur, CPA_ASSOC0 + cp_assoc_n);
        cp_assoc_n++;
    }
    cp_field("Add a file type (e.g. .odt)", "", 0, CPA_ASSOC_EXT);
    cp_note("A new type opens in Notepad until you choose an app for it above.");
    cp_hdr("Startup apps");
    cp_note("Apps that open by themselves after you sign in:");
    for (int i = 0; i < desktop_app_builtin_count() && i < 40; i++) {
        desktop_app_t *app = desktop_app_get(i);
        char key[48];
        snprintf(key, sizeof(key), "startup_%s", desktop_app_key(i));
        if (!strcmp(desktop_app_key(i), "JARVIS") && !assistant_enabled()) continue;
        cp_toggle(app->name, NULL, setting_get_int(key, 0), CPA_STARTUP0 + i);
    }
    cp_link("AutoPlay", "What happens when a USB drive is plugged in", CS_PLAY, 0x002F9C4A, CPA_ITEM(I_AUTOPLAY));
}

static void cp_page_accounts(void)
{
    char d[128];
    cp_hdr("Your account");
    cp_field("Name", account_name(), 0, CPA_USER_NAME);
    cp_info("Account type", user_is_admin() ? "Administrator" : "Standard user");
    cp_hdr("Sign-in options");
    if (account_has_password() || account_has_pin())
        cp_note(cp.verified ? "Identity confirmed for this session." : "Your current password or PIN is asked for first.");
    cp_field("New password", "", 1, CPA_PASSWORD);
    if (account_has_password()) cp_button("Remove the password", "Sign in without a password", "Remove", CPA_PASSWORD_DEL, 1);
    cp_field("New PIN (4-12 digits)", "", 1, CPA_PIN);
    if (account_has_pin()) cp_button("Remove the PIN", "Sign in without a PIN", "Remove", CPA_PIN_DEL, 1);
    snprintf(d, sizeof(d), "Voice sign-in (a spoken passphrase) is set up in %s.", ai_settings_where());
    cp_note(d);
    cp_hdr("Users of this PC");
    int me = user_current(), admin = user_is_admin();
    for (int i = 0; i < user_count(); i++) {
        user_info_t u;
        if (user_info(i, &u) != 0) continue;
        snprintf(d, sizeof(d), "%s  " SYM_BULLET "  %s%s", u.admin ? "Administrator" : "Standard user",
                 u.has_password ? "password" : u.has_pin ? "PIN" : "no sign-in", i == me ? "  " SYM_BULLET "  you" : "");
        cp_info(u.name, d);
        if (!admin || i == me) continue;
        cp_button(u.admin ? "Make standard user" : "Make administrator", NULL, "Change type", CPA_ROLE0 + i, 0);
        cp_field("Set a new password", "", 1, CPA_UPASS0 + i);
        cp_button("Remove this user", "Deletes the account and every file in its home folder", "Remove", CPA_UDEL0 + i, 1);
    }
    if (admin) cp_field("Add a user (type a name)", "", 0, CPA_USER_ADD);
    else cp_note("Only an administrator can add, change or remove users.");
    cp_hdr("Sign out");
    cp_button("Sign out", "Close your apps and return to the sign-in screen", "Sign out", CPA_SIGNOUT, 0);
}

static char cp_cred_names[24][48];
static int cp_ncred;
static void cp_page_creds(void)
{
    static const struct { const char *id, *what; } known[] = {
        { "online_key_openai", "Legacy online key (ignored)" }, { "online_key_google", "Gemini API key (the AI)" },
        { "online_key_groq", "Legacy online key (ignored)" }, { "online_key_custom", "Legacy online key (ignored)" },
        { "online_key_local", "Key of the local model server" },
    };
    cp_hdr("Stored for your account");
    cp_ncred = secret_names(cp_cred_names, 24);
    if (cp_ncred < 0) { cp_note("The credential store could not be opened (damaged, or made on another PC)."); cp_ncred = 0; }
    for (int i = 0; i < cp_ncred; i++) {
        const char *what = "Saved credential";
        for (size_t k = 0; k < sizeof(known) / sizeof(known[0]); k++) if (!strcmp(known[k].id, cp_cred_names[i])) what = known[k].what;
        cp_button(what, cp_cred_names[i], "Remove", CPA_CRED0 + i, 1);
    }
    if (!cp_ncred) cp_note("Nothing is stored. API keys you give the AI are kept here, encrypted.");
    cp_note("Values are never shown: they are encrypted with a key that belongs to this PC and your account.");
    cp_link("AI settings", "Add or change an API key", GLYPH_BOLT, 0x007B5CFF, CPA_AI_SETTINGS);
}

static const char *const O_THEME[] = { "Dark", "Light", "High contrast" };
static const char *const O_ACCENT[] = { "Default", "Blue", "Red", "Green", "Gold", "Purple", "Orange" };
static const char *const O_WALL[] = { "Kryzen", "Bloom", "Aurora", "Mountains", "Dunes", "Night sky", "Waves", "Solid colour" };
static void cp_page_personal(void)
{
    char a[200];
    cp_hdr("Theme");
    cp_choice("Mode", NULL, O_THEME, 3, (int)theme_get_mode(), CPA_PREF(CPP_THEME));
    cp_choice("Accent colour", NULL, O_ACCENT, 7, setting_get_int("accent", 0), CPA_PREF(CPP_ACCENT));
    cp_toggle("Transparency effects", "See-through taskbar, Start menu and flyouts", setting_get_int("transparency", 1), CPA_PREF(CPP_TRANSP));
    cp_hdr("Background");
    int st = wallpaper_style();
    cp_choice("Wallpaper", st == WP_PICTURE ? "A picture (below)" : NULL, O_WALL, 8, st < WP_PICTURE ? st : -1, CPA_PREF(CPP_WALL));
    setting_get("wallpaper_picture", a, sizeof(a));
    cp_field("Picture file (full path)", a, 0, CPA_WALL_PICTURE);
    cp_note("PNG, JPEG or BMP. In Photos, a picture's menu also has Set as wallpaper.");
    cp_link("Display", "Brightness, night light, resolution", GLYPH_SUN, 0x003A70D8, CPA_ITEM(I_DISPLAY));
    cp_link("Taskbar and Navigation", NULL, GLYPH_SQUARE, 0x00384C68, CPA_ITEM(I_TASKBAR));
}

static const char *const O_ALIGN[] = { "Centre", "Left" };
static void cp_page_taskbar(void)
{
    cp_hdr("Taskbar");
    cp_choice("Alignment", NULL, O_ALIGN, 2, setting_get_int("taskbar_align", 0), CPA_PREF(CPP_ALIGN));
    cp_toggle("Show desktop icons", NULL, setting_get_int("desktop_icons", 1), CPA_PREF(CPP_ICONS));
    cp_hdr("Clock");
    cp_toggle("24-hour clock", "Otherwise AM and PM", sys_clock_24h(), CPA_PREF(CPP_CLOCK24));
    cp_toggle("Show seconds", NULL, setting_get_int("clock_seconds", 0), CPA_PREF(CPP_SECONDS));
    cp_hdr("Notifications");
    cp_toggle("Do not disturb", "Pop-ups are hidden; notifications wait in the notification centre", setting_get_int("dnd", 0), CPA_PREF(CPP_DND));
    cp_toggle("Read notifications aloud", NULL, setting_get_int("narrator", 0), CPA_PREF(CPP_NARRATOR));
    cp_hdr("Pinned apps");
    for (int i = 0; i < desktop_app_builtin_count() && i < 40; i++) {
        desktop_app_t *app = desktop_app_get(i);
        if (!app || !app->name) continue;
        cp_toggle(app->name, NULL, taskbar_is_pinned(i), CPA_PIN0 + i);
    }
}

static int cp_fx_get(const char *name, int dflt)
{
    char v[8];
    if (reg_get_text("HKCU\\Software\\Kryzen OS\\Explorer", name, v, sizeof(v)) != 0) return dflt;
    return v[0] == '1';
}
static const char *const O_FXVIEW[] = { "Details", "Icons", "List", "Tiles", "Content" };
static void cp_page_explorer(void)
{
    char a[64], b[24];
    cp_hdr("View");
    cp_toggle("Show hidden files and folders", "Names that start with a dot", cp_fx_get("ShowHidden", 0), CPA_FX_HIDDEN);
    cp_toggle("Show file name extensions", "notes.txt instead of notes", cp_fx_get("ShowExtensions", 1), CPA_FX_EXT);
    cp_toggle("Use check boxes to select items", NULL, cp_fx_get("ShowCheckboxes", 0), CPA_FX_CHECK);
    cp_toggle("Compact spacing", "More items in less space", cp_fx_get("Compact", 0), CPA_FX_COMPACT);
    cp_toggle("Show the preview pane", NULL, cp_fx_get("PreviewPane", 0), CPA_FX_PREVIEW);
    char v[8] = "0";
    reg_get_text("HKCU\\Software\\Kryzen OS\\Explorer", "View", v, sizeof(v));
    int view = v[0] >= '0' && v[0] <= '4' ? v[0] - '0' : 0;
    cp_choice("View for new windows", NULL, O_FXVIEW, 5, view, CPA_FX_VIEW);
    cp_button("Restore defaults", "Every option above back to how it started", "Restore", CPA_FX_DEFAULTS, 0);
    cp_hdr("Recycle Bin");
    long trash = vfs_size("/kryzen/trash");
    cp_fmt_size(trash > 0 ? (uint64_t)trash : 0, b, sizeof(b));
    snprintf(a, sizeof(a), "Uses %s", b);
    cp_button("Empty the Recycle Bin", a, "Empty", CPA_FX_TRASH, 1);
}

static char cp_font_user[32][160];
static int cp_nfont_user;
static void cp_page_fonts(void)
{
    static const struct { const char *name; int font; } faces[] = {
        { "Noto Sans 13 px (menus, labels, text)", FONT_UI }, { "Noto Sans SemiBold 13 px (headings in lists)", FONT_UI_BOLD },
        { "Noto Sans 16 px (lists, fields)", FONT_MEDIUM }, { "Noto Sans 19 px (subtitles)", FONT_SUBHEAD },
        { "Noto Sans SemiBold 22 px (titles)", FONT_TITLE }, { "Noto Sans 32 px (large numbers)", FONT_LARGE },
        { "Noto Sans Light 38 px (headlines)", FONT_HEADLINE }, { "Noto Sans Mono 13 px (Terminal, code)", FONT_MONO },
        { "Noto Sans 11 px (captions)", FONT_SMALL },
    };
    cp_hdr("System fonts");
    for (size_t i = 0; i < sizeof(faces) / sizeof(faces[0]); i++) {
        cp_row_t *r = cp_add(CPR_FONT, faces[i].name);
        r->font = faces[i].font;
        snprintf(r->text, sizeof(r->text), "%s", faces[i].font == FONT_MONO ? "0O 1lI {} => kryzen@pc:~$ ls" :
                 faces[i].font >= FONT_TITLE && faces[i].font <= FONT_DISPLAY ? "Kryzen OS 2026" : "The quick brown fox jumps over the lazy dog 0123456789");
    }
    cp_hdr("Fonts for Linux and Windows programs");
    static char list[32768];
    int count = 0;
    char fam[24][48];
    int nf = 0;
    const char *dirs[] = { "/kryzen/linux/usr/share/fonts", "/kryzen/linux/usr/local/share/fonts" };
    cp_nfont_user = 0;
    for (int d = 0; d < 2; d++) {
        if (vfs_list(dirs[d], list, sizeof(list)) < 0) continue;
        for (char *l = list; *l; ) {
            char *e = strchr(l, '\n');
            if (e) *e = 0;
            const char *dot = strrchr(l, '.');
            if (!strncmp(l, "[file] ", 7) && dot && (!strcmp(dot, ".ttf") || !strcmp(dot, ".otf") || !strcmp(dot, ".ttc") || !strcmp(dot, ".pfb"))) {
                count++;
                const char *base = strrchr(l, '/');
                base = base ? base + 1 : l + 7;
                if (d == 1 && cp_nfont_user < 32) snprintf(cp_font_user[cp_nfont_user++], 160, "%s", l + 7);
                char f[48];
                size_t k = 0;
                for (const char *c = base; *c && *c != '-' && *c != '.' && *c != '_' && k < sizeof(f) - 1; c++) f[k++] = *c;
                f[k] = 0;
                int seen = 0;
                for (int j = 0; j < nf; j++) if (!strcmp(fam[j], f)) seen = 1;
                if (!seen && nf < 24) snprintf(fam[nf++], 48, "%s", f);
            }
            l = e ? e + 1 : l + strlen(l);
        }
    }
    char a[200];
    snprintf(a, sizeof(a), "%d font files", count);
    cp_info("Installed", count ? a : "None (the Linux layer is not installed)");
    if (nf) {
        a[0] = 0;
        for (int j = 0; j < nf; j++) snprintf(a + strlen(a), sizeof(a) - strlen(a), "%s%s", j ? ", " : "", fam[j]);
        cp_note(a);
    }
    cp_hdr("Install a font");
    cp_field("Font file (.ttf or .otf, full path)", "", 0, CPA_FONT_INSTALL);
    cp_note("It goes to /usr/local/share/fonts, where LibreOffice, GIMP and other programs find it.");
    for (int i = 0; i < cp_nfont_user; i++) {
        const char *base = strrchr(cp_font_user[i], '/');
        cp_button(base ? base + 1 : cp_font_user[i], "Installed by you", "Remove", CPA_FONTDEL0 + i, 1);
    }
}

static const struct { const char *name; int32_t off; } cp_zones[] = {
    { "UTC-12:00  Baker Island", -12 * 3600 }, { "UTC-11:00  American Samoa", -11 * 3600 }, { "UTC-10:00  Hawaii", -10 * 3600 },
    { "UTC-09:00  Alaska", -9 * 3600 }, { "UTC-08:00  Pacific Time (US & Canada)", -8 * 3600 },
    { "UTC-07:00  Mountain Time (US & Canada)", -7 * 3600 }, { "UTC-06:00  Central Time, Mexico City", -6 * 3600 },
    { "UTC-05:00  Eastern Time, Bogota, Lima", -5 * 3600 }, { "UTC-04:00  Atlantic, Caracas, Santiago", -4 * 3600 },
    { "UTC-03:30  Newfoundland", -3 * 3600 - 1800 }, { "UTC-03:00  Sao Paulo, Buenos Aires", -3 * 3600 },
    { "UTC-02:00  South Georgia", -2 * 3600 }, { "UTC-01:00  Azores, Cape Verde", -1 * 3600 },
    { "UTC+00:00  London, Lisbon, Accra, Dakar", 0 }, { "UTC+01:00  Berlin, Paris, Lagos, Kinshasa", 1 * 3600 },
    { "UTC+02:00  Cairo, Johannesburg, Kigali, Athens", 2 * 3600 }, { "UTC+03:00  Kampala, Nairobi, Moscow, Riyadh", 3 * 3600 },
    { "UTC+03:30  Tehran", 3 * 3600 + 1800 }, { "UTC+04:00  Dubai, Baku, Mauritius", 4 * 3600 }, { "UTC+04:30  Kabul", 4 * 3600 + 1800 },
    { "UTC+05:00  Karachi, Tashkent", 5 * 3600 }, { "UTC+05:30  India, Sri Lanka", 5 * 3600 + 1800 },
    { "UTC+05:45  Kathmandu", 5 * 3600 + 2700 }, { "UTC+06:00  Dhaka, Almaty", 6 * 3600 }, { "UTC+06:30  Yangon", 6 * 3600 + 1800 },
    { "UTC+07:00  Bangkok, Jakarta, Hanoi", 7 * 3600 }, { "UTC+08:00  Beijing, Singapore, Perth", 8 * 3600 },
    { "UTC+09:00  Tokyo, Seoul", 9 * 3600 }, { "UTC+09:30  Adelaide, Darwin", 9 * 3600 + 1800 },
    { "UTC+10:00  Sydney, Brisbane, Guam", 10 * 3600 }, { "UTC+11:00  Solomon Islands", 11 * 3600 },
    { "UTC+12:00  Auckland, Fiji", 12 * 3600 }, { "UTC+13:00  Samoa, Tonga", 13 * 3600 },
};
#define CP_NZONES ((int)(sizeof(cp_zones) / sizeof(cp_zones[0])))
static const char *cp_zone_ptr[CP_NZONES];

static void cp_page_datetime(void)
{
    char clock[24], date[48], a[96];
    sys_format_clock(clock, sizeof(clock));
    sys_format_date_long(date, sizeof(date));
    cp_row_t *r = cp_add(CPR_BIGCLOCK, clock);
    snprintf(r->text, sizeof(r->text), "%s", date);
    cp_hdr("Time zone");
    int cur = -1;
    for (int i = 0; i < CP_NZONES; i++) { cp_zone_ptr[i] = cp_zones[i].name; if (sys_tz_is_set() && cp_zones[i].off == sys_tz_offset()) cur = i; }
    cp_choice("Time zone", sys_tz_is_set() ? NULL : "Not chosen: the PC's own clock is shown as it is", cp_zone_ptr, CP_NZONES, cur, CPA_TZ);
    cp_hdr("Internet time");
    int automatic = sys_time_auto();
    cp_toggle("Set the time automatically", "From an internet time server (pool.ntp.org) when the PC is online", automatic, CPA_TIME_AUTO);
    int64_t when;
    int s = net_time_sync_status(&when);
    if (s == 2) {
        sys_time_t t;
        sys_unix_to_time(when - sys_utc_offset() + sys_tz_offset(), &t);
        snprintf(a, sizeof(a), "Synchronized at %02d:%02d on %d-%02d-%02d", t.hour, t.minute, t.year, t.month, t.day);
    } else snprintf(a, sizeof(a), "%s", s == 1 ? "Asking the time server..." : s < 0 ? "No time server answered" : "Not synchronized since start-up");
    cp_info("Last synchronization", a);
    cp_button("Synchronize now", NULL, "Sync now", CPA_TIME_SYNC, 0)->enabled = s != 1;
    cp_hdr("Set the date and time");
    if (automatic) cp_note("Turn off \"Set the time automatically\" to set it by hand.");
    sys_time_t t;
    sys_get_time(&t);
    char date_now[16], time_now[8];
    snprintf(date_now, sizeof(date_now), "%d-%02d-%02d", t.year, t.month, t.day);
    snprintf(time_now, sizeof(time_now), "%02d:%02d", t.hour, t.minute);
    cp_field("Date (YYYY-MM-DD)", date_now, 0, CPA_SET_DATE)->enabled = !automatic;
    cp_field("Time (HH:MM, 24-hour)", time_now, 0, CPA_SET_TIME)->enabled = !automatic;
    cp_hdr("Clock");
    cp_toggle("24-hour clock", NULL, sys_clock_24h(), CPA_PREF(CPP_CLOCK24));
    cp_toggle("Show seconds in the taskbar", NULL, setting_get_int("clock_seconds", 0), CPA_PREF(CPP_SECONDS));
    cp_link("Region", "How dates are written; first day of the week", CS_FLAG, 0x00249C9C, CPA_ITEM(I_REGION));
}

static char cp_datefmt_names[5][40];
static const char *cp_datefmt_ptr[5];
static void cp_page_region(void)
{
    cp_hdr("Formats");
    int was = setting_get_int("date_format", 0);
    {                                           /* today's date in each format (as sys_format_date writes it) */
        static const char *const days[7] = { "Sun", "Mon", "Tue", "Wed", "Thu", "Fri", "Sat" };
        static const char *const months[12] = { "Jan", "Feb", "Mar", "Apr", "May", "Jun", "Jul", "Aug", "Sep", "Oct", "Nov", "Dec" };
        sys_time_t t;
        sys_get_time(&t);
        int wd = t.weekday % 7, mo = (t.month + 11) % 12;
        snprintf(cp_datefmt_names[0], 40, "%s %d %s %d", days[wd], t.day, months[mo], t.year);
        snprintf(cp_datefmt_names[1], 40, "%s %s %d, %d", days[wd], months[mo], t.day, t.year);
        snprintf(cp_datefmt_names[2], 40, "%d-%02d-%02d", t.year, t.month, t.day);
        snprintf(cp_datefmt_names[3], 40, "%02d/%02d/%d", t.day, t.month, t.year);
        snprintf(cp_datefmt_names[4], 40, "%02d/%02d/%d", t.month, t.day, t.year);
        for (int i = 0; i < 5; i++) cp_datefmt_ptr[i] = cp_datefmt_names[i];
    }
    cp_choice("Short date", "Taskbar, notifications, Notepad's time stamp", cp_datefmt_ptr, 5, was, CPA_PREF(CPP_DATEFMT));
    cp_toggle("Weeks start on Monday", "In the calendar; otherwise on Sunday", setting_get_int("week_starts_monday", 0), CPA_PREF(CPP_WEEKMON));
    cp_toggle("24-hour time", NULL, sys_clock_24h(), CPA_PREF(CPP_CLOCK24));
    cp_hdr("Keyboard layout");
    int nl = kbd_layout_count();
    if (nl > 24) nl = 24;
    for (int i = 0; i < nl; i++) {
        snprintf(cp_layout_names[i], sizeof(cp_layout_names[i]), "%s", kbd_layout_name(i));
        cp_layout_ptr[i] = cp_layout_names[i];
    }
    cp_choice("Layout", NULL, cp_layout_ptr, nl, kbd_layout_get(), CPA_PREF(CPP_KLAYOUT));
    cp_link("Keyboard", "Key repeat and key mapping", GLYPH_KEYBOARD, 0x00506A9C, CPA_ITEM(I_KEYBOARD));
    cp_hdr("Language");
    cp_info("Display language", "English (United States)");
    cp_link("Date and Time", "Time zone, internet time", CS_CLOCK, 0x001E9C6A, CPA_ITEM(I_DATETIME));
}

static void cp_page_ease(void)
{
    cp_hdr("Vision");
    cp_toggle("High contrast", "Black, white and yellow, as much contrast as possible", theme_get_mode() == THEME_HIGH_CONTRAST, CPA_HC);
    cp_toggle("Transparency effects", "Off: solid backgrounds, easier to read", setting_get_int("transparency", 1), CPA_PREF(CPP_TRANSP));
    cp_slider("Brightness", setting_get_int("brightness", 100), 10, 100, CPA_PREF(CPP_BRIGHT));
    cp_hdr("Hearing");
    cp_toggle("Read notifications aloud", "Each notification is spoken", setting_get_int("narrator", 0), CPA_PREF(CPP_NARRATOR));
    cp_toggle("Do not disturb", NULL, setting_get_int("dnd", 0), CPA_PREF(CPP_DND));
    cp_hdr("Mouse and keyboard");
    int sp = setting_get_int("mouse_speed", 2) - 1;
    cp_choice("Pointer speed", NULL, O_SPEED, 4, sp < 0 || sp > 3 ? 1 : sp, CPA_PREF(CPP_MSPEED));
    cp_toggle("Swap mouse buttons", NULL, setting_get_int("mouse_swap", 0), CPA_PREF(CPP_MSWAP));
    cp_slider("Double-click speed (ms)", setting_get_int("double_click_ms", 500), 200, 900, CPA_PREF(CPP_DBL));
    cp_slider("Key repeat delay (ms)", setting_get_int("key_repeat_delay", 500), 250, 1000, CPA_PREF(CPP_KDELAY));
    cp_link("Key mapping", "Turn hard-to-reach keys into others, or off", GLYPH_KEYBOARD, 0x00506A9C, CPA_ITEM(I_KEYBOARD));
    cp_link("Keyboard shortcuts", NULL, GLYPH_KEYBOARD, 0x00506A9C, CPA_SHORTCUTS);
    cp_hdr("Speech");
    cp_link("Speech Recognition", "Control the PC by voice", GLYPH_MIC, 0x00B04880, CPA_ITEM(I_SPEECH));
}

static void cp_build_item(int item)
{
    switch (item) {
    case I_SYSTEM: cp_page_system(); break;         case I_SECURITY: cp_page_security(); break;
    case I_FIREWALL: cp_page_firewall(); break;     case I_POWER: cp_page_power(); break;
    case I_BACKUP: cp_page_backup(); break;         case I_FILEHIST: cp_page_filehist(); break;
    case I_ADMIN: cp_page_admin(); break;           case I_EVENTS: cp_page_events(); break;
    case I_RECOVERY: cp_page_recovery(); break;     case I_TROUBLE: cp_page_trouble(); break;
    case I_AI: cp_page_ai(); break;                 case I_NETCENTER: cp_page_netcenter(); break;
    case I_NETCONN: cp_page_netconn(); break;       case I_INTERNET: cp_page_internet(); break;
    case I_DEVICES: cp_page_devices(); break;       case I_SOUND: cp_page_sound(); break;
    case I_MOUSE: cp_page_mouse(); break;           case I_KEYBOARD: cp_page_keyboard(); break;
    case I_AUTOPLAY: cp_page_autoplay(); break;     case I_DISPLAY: cp_page_display(); break;
    case I_MOBILITY: cp_page_mobility(); break;     case I_SPEECH: cp_page_speech(); break;
    case I_PROGRAMS: cp_page_programs(); break;     case I_DEFAULTS: cp_page_defaults(); break;
    case I_ACCOUNTS: cp_page_accounts(); break;     case I_CREDS: cp_page_creds(); break;
    case I_PERSONAL: cp_page_personal(); break;     case I_TASKBAR: cp_page_taskbar(); break;
    case I_EXPLORER: cp_page_explorer(); break;     case I_FONTS: cp_page_fonts(); break;
    case I_DATETIME: cp_page_datetime(); break;     case I_REGION: cp_page_region(); break;
    case I_EASE: cp_page_ease(); break;
    default: break;
    }
}

/* ==========================================================================
 * Windows: each Control Panel window has its own state
 * ========================================================================== */
static int cp_window_alive(wm_window_t *w)
{
    for (wm_window_t *v = g_wm_ctx.windows_head; v && w; v = v->next)
        if (v == w && v->on_draw == control_panel_draw) return 1;
    return 0;
}

static void cp_bind(wm_window_t *win)
{
    if (!win) return;
    uintptr_t p = (uintptr_t)win->user_data, lo = (uintptr_t)&cp_store[0], hi = (uintptr_t)&cp_store[CP_WINDOWS];
    if (p >= lo && p < hi) { cpi = (cp_state_t *)win->user_data; return; }
    for (int i = 0; i < CP_WINDOWS; i++)
        if (cp_store[i].window == win) { cpi = &cp_store[i]; return; }
}

/* ==========================================================================
 * Navigation
 * ========================================================================== */
static void cp_leave_page(void)
{
    memset(cp.edit, 0, sizeof(cp.edit));
    cp.edit_id = -1;
    cp.edit_len = 0;
    cp.drag_id = -1;
    cp.list.opts = NULL;
    cp.verified = 0;
    cp.goto_sec = NULL;
    if (cf.km_capture) { kbd_capture_cancel(); cf.km_capture = 0; }
    cf.ip_loaded = 0;
    cf.px_loaded = 0;
    cf.pk_shown = 40;
    cf.dbl_last = 0;
    cp_apt_n = -1;
    cp_ts_sound_ran = 0;
    cp_ts_time_ran = 0;
}

static void cp_go(int view, int cat, int item)
{
    if (cp.loc.view == view && cp.loc.cat == cat && cp.loc.item == item && view != V_SEARCH) {
        cp.loc.scroll = 0;
        desktop_invalidate();
        return;
    }
    if (cp.loc.view != V_SEARCH || view != V_SEARCH) {
        if (cp.nback == CP_HISTORY) { memmove(&cp.back[0], &cp.back[1], sizeof(cp.back[0]) * (CP_HISTORY - 1)); cp.nback--; }
        cp.back[cp.nback++] = cp.loc;
        cp.nfwd = 0;
    }
    cp_leave_page();
    cp.loc.view = view;
    cp.loc.cat = cat;
    cp.loc.item = item;
    cp.loc.scroll = 0;
    if (view != V_SEARCH) cp.search_focus = 0;
    desktop_invalidate();
}

static void cp_back(void)
{
    if (!cp.nback) return;
    if (cp.nfwd < CP_HISTORY) cp.fwd[cp.nfwd++] = cp.loc;
    cp_leave_page();
    cp.loc = cp.back[--cp.nback];
    if (cp.loc.view == V_SEARCH && !cp.search_len) cp.loc.view = V_HOME;
    desktop_invalidate();
}

static void cp_forward(void)
{
    if (!cp.nfwd) return;
    if (cp.nback < CP_HISTORY) cp.back[cp.nback++] = cp.loc;
    cp_leave_page();
    cp.loc = cp.fwd[--cp.nfwd];
    if (cp.loc.view == V_SEARCH && !cp.search_len) cp.loc.view = V_HOME;
    desktop_invalidate();
}

static int cp_loc_cat(void) { return cp.loc.cat >= 0 ? cp.loc.cat : cp.loc.item >= 0 ? cp_items[cp.loc.item].cat : 0; }

static void cp_up(void)
{
    if (cp.loc.view == V_ITEM) cp_go(V_CAT, cp_loc_cat(), -1);
    else if (cp.loc.view != V_HOME) cp_go(V_HOME, -1, -1);
}

static void cp_launch(const char *app)
{
    int i = desktop_app_find(app);
    if (i < 0) { cp_say(CP_ERR, "%s is not on this PC.", app); return; }
    /* A Control Panel task opens that program as its own new window. Feature
       links inside Control Panel still navigate this instance through cp_go. */
    desktop_app_launch_new(i);
}

static void cp_open_item(int item, const char *sec)
{
    if (item < 0 || item >= I_COUNT) return;
    if (sec && sec[0] == '@') { cp_launch(sec + 1); return; }
    if (sec && sec[0] == '>') {
        for (int i = 0; i < I_COUNT; i++) if (!strcmp(cp_items[i].name, sec + 1)) { cp_open_item(i, NULL); return; }
        return;
    }
    if (cp_items[item].app) { cp_launch(cp_items[item].app); return; }
    int cat = cp_items[item].cat;
    if ((cp.loc.view == V_CAT || cp.loc.view == V_ITEM) && cp.loc.cat >= 0 &&
        (cp_items[item].cat2 == cp.loc.cat || cp_items[item].cat == cp.loc.cat))
        cat = cp.loc.cat;                       /* stay in the category it was opened from */
    cp_go(V_ITEM, cat, item);
    cp.goto_sec = sec;
}

static void cp_search_changed(void)
{
    if (cp.search_len && cp.loc.view != V_SEARCH) cp_go(V_SEARCH, -1, -1);
    else if (!cp.search_len && cp.loc.view == V_SEARCH) cp_back();
    else cp.loc.scroll = 0;
    desktop_invalidate();
}

/* ==========================================================================
 * Dialogs
 * ========================================================================== */
static void cp_dialog(int action, int arg, const char *pending, int danger, int check, const char *title, const char *ok,
                      const char *l1, const char *l2, const char *l3)
{
    memset(&cp.dlg, 0, sizeof(cp.dlg));
    cp.dlg.open = 1;
    cp.dlg.action = action;
    cp.dlg.arg = arg;
    cp.dlg.danger = danger;
    cp.dlg.check = check;
    cp.dlg.has_field = check != 0;
    cp.dlg.masked = check == 1 || check == 2;
    snprintf(cp.dlg.title, sizeof(cp.dlg.title), "%s", title);
    snprintf(cp.dlg.ok, sizeof(cp.dlg.ok), "%s", ok);
    snprintf(cp.dlg.text[0], sizeof(cp.dlg.text[0]), "%s", l1 ? l1 : "");
    snprintf(cp.dlg.text[1], sizeof(cp.dlg.text[1]), "%s", l2 ? l2 : "");
    snprintf(cp.dlg.text[2], sizeof(cp.dlg.text[2]), "%s", l3 ? l3 : "");
    snprintf(cp.pending_text, sizeof(cp.pending_text), "%s", pending ? pending : "");
    cp.edit_id = -1;
    cp.search_focus = 0;
    cp.list.opts = NULL;
    desktop_invalidate();
}

static void cp_dialog_close(void)
{
    memset(cp.dlg.field, 0, sizeof(cp.dlg.field));      /* it may have held a password */
    cp.dlg.flen = 0;
    cp.dlg.open = 0;
    memset(cp.pending_text, 0, sizeof(cp.pending_text));
    desktop_invalidate();
}

static void cp_do(int id, int value, const char *arg);

static void cp_dialog_ok(void)
{
    switch (cp.dlg.check) {
    case 1:
        if (!auth_check_typed(cp.dlg.field)) { snprintf(cp.dlg.err, sizeof(cp.dlg.err), "That is not your password or PIN."); goto wrong; }
        cp.verified = 1;
        break;
    case 2:
        if (!auth_check_admin(cp.dlg.field)) { snprintf(cp.dlg.err, sizeof(cp.dlg.err), "That is not an administrator's password or PIN."); goto wrong; }
        break;
    case 3:
        if (strcmp(cp.dlg.field, "ERASE")) { snprintf(cp.dlg.err, sizeof(cp.dlg.err), "Type ERASE in capital letters to go ahead."); goto wrong; }
        break;
    }
    {
        int action = cp.dlg.action, arg = cp.dlg.arg;
        char text[200];
        snprintf(text, sizeof(text), "%s", cp.pending_text);
        cp_dialog_close();
        cp.confirmed = 1;
        cp_do(action, arg, text);
        cp.confirmed = 0;
        memset(text, 0, sizeof(text));
    }
    return;
wrong:
    memset(cp.dlg.field, 0, sizeof(cp.dlg.field));
    cp.dlg.flen = 0;
    desktop_invalidate();
}

/* The list dialog: a long choice (time zones, layouts, apps ...). */
static void cp_list_open(const cp_row_t *r)
{
    cp.list.opts = r->opts;
    cp.list.n = r->nopts;
    cp.list.action = r->id;
    cp.list.cur = r->value;
    snprintf(cp.list.title, sizeof(cp.list.title), "%s", r->label);
    cp.list.scroll = r->value > 4 ? r->value - 4 : 0;
    desktop_invalidate();
}

static void cp_list_choose(int i)
{
    int action = cp.list.action;
    cp.list.opts = NULL;
    if (action == -1) {                         /* View by */
        cp.viewby = i;
        setting_set_int("cp_viewby", i);
    } else if (i >= 0) cp_do(action, i, NULL);
    desktop_invalidate();
}

static void cp_draw_list(int x, int y, int w, int h)
{
    fb_blend_rect(x, y, w, h, 0x00000000, 100);
    int rowh = 34, vis = cp.list.n < 12 ? cp.list.n : 12;
    if (vis * rowh + 90 > h - 20) vis = (h - 110) / rowh;
    if (vis < 1) vis = 1;
    int lw = fb_text_width(cp.list.title) + 80;
    for (int i = 0; i < cp.list.n; i++) { int tw = fb_text_width(cp.list.opts[i]) + 80; if (tw > lw) lw = tw; }
    if (lw < 340) lw = 340;
    if (lw > w - 60) lw = w - 60;
    int lh = 64 + vis * rowh + 14, lx = x + (w - lw) / 2, ly = y + (h - lh) / 2;
    if (cp.list.scroll > cp.list.n - vis) cp.list.scroll = cp.list.n - vis;
    if (cp.list.scroll < 0) cp.list.scroll = 0;
    cp.list.rx = lx; cp.list.ry = ly; cp.list.rw = lw; cp.list.rh = lh;
    fb_fill_rounded_rect(lx - 1, ly - 1, lw + 2, lh + 2, 12, T(BORDER));
    fb_fill_rounded_rect(lx, ly, lw, lh, 11, T(WINDOW));
    ui_text_fit(lx + 20, ly + 20, lw - 70, cp.list.title, T(TEXT));
    int cx = lx + lw - 40, chov = cp_hovered(cx, ly + 12, 28, 28);
    if (chov) fb_fill_rounded_rect(cx, ly + 12, 28, 28, 6, T(HOVER));
    glyph_draw(GLYPH_CLOSE, cx + 8, ly + 20, 12, T(TEXT_DIM), chov ? T(HOVER) : T(WINDOW));
    cp_hit(cx, ly + 12, 28, 28, H_LIST_CLOSE, 0, 0);
    int ry = ly + 56;
    for (int k = 0; k < vis && cp.list.scroll + k < cp.list.n; k++) {
        int i = cp.list.scroll + k, sel = i == cp.list.cur, hov = cp_hovered(lx + 8, ry, lw - 16, rowh - 2);
        if (sel || hov) fb_fill_rounded_rect(lx + 8, ry, lw - 16, rowh - 2, 6, sel ? fb_alpha_blend(T(ACCENT), T(WINDOW), 70) : T(HOVER));
        if (sel) fb_fill_rounded_rect(lx + 8, ry + 9, 3, rowh - 20, 1, T(ACCENT));
        ui_text_fit(lx + 22, ry + (rowh - 2) / 2 - 8, lw - 60, cp.list.opts[i], T(TEXT));
        if (sel) glyph_draw(GLYPH_CHECK, lx + lw - 36, ry + 10, 14, T(ACCENT), fb_alpha_blend(T(ACCENT), T(WINDOW), 70));
        cp_hit(lx + 8, ry, lw - 16, rowh - 2, H_LIST_ITEM, i, 0);
        ry += rowh;
    }
    if (cp.list.n > vis) {
        int th = vis * rowh * vis / cp.list.n, tr = ly + 56 + (vis * rowh - th) * cp.list.scroll / (cp.list.n - vis);
        fb_fill_rounded_rect(lx + lw - 7, tr, 3, th < 24 ? 24 : th, 1, T(BORDER));
    }
}

/* ==========================================================================
 * Small helpers for the actions
 * ========================================================================== */
static int cp_admin_only(const char *what)
{
    if (user_is_admin()) return 0;
    cp_say(CP_ERR, "Only an administrator can %s.", what);
    return 1;
}

static int cp_any_admin_sign_in(void)
{
    for (int i = 0; i < user_count(); i++) {
        user_info_t u;
        if (user_info(i, &u) == 0 && u.admin && (u.has_password || u.has_pin)) return 1;
    }
    return 0;
}

static void cp_pref(int k, int value)
{
    char v[96], msg[160];
    if (k < 0 || k >= CPP_COUNT) return;
    if (k == CPP_RES) {
        if (value < 0 || value >= 20) return;
        snprintf(v, sizeof(v), "%s", cp_res_names[value]);
    } else if (k == CPP_KLAYOUT) {
        if (value < 0 || value >= kbd_layout_count()) return;
        snprintf(v, sizeof(v), "%s", kbd_layout_id_of(value));
    } else if (cp_prefs[k].vals) {
        if (value < 0 || value >= cp_prefs[k].nvals) return;
        snprintf(v, sizeof(v), "%s", cp_prefs[k].vals[value]);
    } else snprintf(v, sizeof(v), "%d", value);
    if (prefs_set(cp_prefs[k].name, v, msg, sizeof(msg)) == 0) cp_say(CP_OK, "%s", msg);
    else cp_say(CP_ERR, "%s", msg);
}

static void cp_fx_set(const char *name, const char *v)
{
    reg_open_key("HKCU\\Software\\Kryzen OS\\Explorer", 1);
    reg_set_sz("HKCU\\Software\\Kryzen OS\\Explorer", name, v);
    if (reg_flush_checked() != 0) cp_say(CP_ERR, "The change could not be saved.");
    file_explorer_settings_changed();
}

static void cp_fx_toggle(const char *name, int dflt)
{
    cp_fx_set(name, cp_fx_get(name, dflt) ? "0" : "1");
    cp_say(CP_OK, "File Explorer windows use the new setting.");
}

/* A number from text: -1 if it is not one. */
static int cp_num(const char *s, int *pos)
{
    int v = 0, d = 0;
    while (s[*pos] >= '0' && s[*pos] <= '9' && d < 6) { v = v * 10 + (s[*pos] - '0'); (*pos)++; d++; }
    return d ? v : -1;
}

static int cp_days_in(int y, int m)
{
    static const int dm[12] = { 31, 28, 31, 30, 31, 30, 31, 31, 30, 31, 30, 31 };
    if (m == 2 && ((y % 4 == 0 && y % 100 != 0) || y % 400 == 0)) return 29;
    return dm[(m - 1) % 12];
}

static void cp_play_chime(void)
{
    static float buf[12800];
    static int made;
    if (!made) {
        made = 1;
        for (int i = 0; i < 12800; i++) {
            float t = i / 16000.0f, local = t < 0.3f ? t : t - 0.3f;
            float f = t < 0.3f ? 659.25f : 987.77f;
            float env = wp_exp_neg(local * 7.0f) * (local < 0.01f ? local * 100 : 1);
            buf[i] = 0.32f * env * wp_sin(2 * WP_PI * f * t);
        }
    }
    audio_write_frames(buf, 12800);
}

static void cp_km_preset(const char *from, const char *to)
{
    int f = kbd_key_find(from), t = to ? kbd_key_find(to) : 0;
    if (f <= 0 || t < 0) return;
    if (kbd_remap_set(f, t) != 0) cp_say(CP_ERR, "No room for more key mappings (remove one first).");
    else cp_say(CP_OK, t ? "%s now works as %s." : "%s is switched off.", kbd_code_name(f), t ? kbd_code_name(t) : "");
}

/* The name a numbered action is about (package, user, font ...). */
static void cp_target(int id, const char *arg, char *out, size_t n)
{
    snprintf(out, n, "%s", arg ? arg : "");
    if (id >= CPA_PKG_DEL0 && id < CPA_PKG_DEL0 + 16 && id - CPA_PKG_DEL0 < cp_npkgs) snprintf(out, n, "%s", cp_pkgs[id - CPA_PKG_DEL0].name);
    else if (id >= CPA_APT_DEL0 && id < CPA_APT_DEL0 + 3000 && cp_apt && id - CPA_APT_DEL0 < cp_apt_n) snprintf(out, n, "%s", cp_apt[id - CPA_APT_DEL0].name);
    else if (id >= CPA_CRED0 && id < CPA_CRED0 + 24 && id - CPA_CRED0 < cp_ncred) snprintf(out, n, "%s", cp_cred_names[id - CPA_CRED0]);
    else if (id >= CPA_FONTDEL0 && id < CPA_FONTDEL0 + 32 && id - CPA_FONTDEL0 < cp_nfont_user) snprintf(out, n, "%s", cp_font_user[id - CPA_FONTDEL0]);
    else if ((id >= CPA_ROLE0 && id < CPA_ROLE0 + 20) || (id >= CPA_UPASS0 && id < CPA_UPASS0 + 20) || (id >= CPA_UDEL0 && id < CPA_UDEL0 + 20)) {
        int i = id >= CPA_UDEL0 ? id - CPA_UDEL0 : id >= CPA_UPASS0 ? id - CPA_UPASS0 : id - CPA_ROLE0;
        user_info_t u;
        if (user_info(i, &u) == 0) snprintf(out, n, "%s", u.name);
    }
}

#define CP_CONFIRM(title, ok, l1, l2) \
    do { if (!confirmed) { cp_dialog(id, value, name, 1, 0, title, ok, l1, l2, NULL); return; } } while (0)
#define CP_VERIFY() \
    do { if ((account_has_password() || account_has_pin()) && !cp.verified) { \
        cp_dialog(id, value, arg, 0, 1, "Confirm it's you", "Continue", "Type your current password or PIN.", NULL, NULL); return; } } while (0)

/* ==========================================================================
 * Actions: what each switch, choice, slider, field and button does
 * ========================================================================== */
static void cp_do(int id, int value, const char *arg)
{
    char name[200], err[160], msg[200];
    int confirmed = cp.confirmed;
    cp.confirmed = 0;
    if (!arg) arg = "";
    if (confirmed) snprintf(name, sizeof(name), "%s", arg);
    else cp_target(id, arg, name, sizeof(name));
    err[0] = 0;

    if (id >= CPA_ITEM0 && id < CPA_ITEM0 + I_COUNT) { cp_open_item(id - CPA_ITEM0, NULL); return; }
    if (id >= CPA_APP0 && id < CPA_APP0 + (int)(sizeof(cp_apps) / sizeof(cp_apps[0]))) { cp_launch(cp_apps[id - CPA_APP0]); return; }
    if (id >= CPA_PREF0 && id < CPA_PREF0 + CPP_COUNT) { cp_pref(id - CPA_PREF0, value); return; }
    if (id >= CPA_FW_TOG0 && id < CPA_FW_TOG0 + 40) {
        if (cp_admin_only("change the firewall")) return;
        fw_rule_toggle(id - CPA_FW_TOG0);
        return;
    }
    if (id >= CPA_FW_DEL0 && id < CPA_FW_DEL0 + 40) {
        if (cp_admin_only("change the firewall")) return;
        if (fw_rule_remove(id - CPA_FW_DEL0) == 0) cp_say(CP_OK, "Rule removed.");
        return;
    }
    if (id >= CPA_RESTORE0 && id < CPA_RESTORE0 + 60) {
        drive_info_t d[8];
        int n = cp_bk_drives(d, 8), cur = cp_bk_drive_index(d, n);
        if (cur < 0) return;
        if (cp_bk_start(d[cur].mount, 1, name, 0) != 0) cp_say(CP_ERR, "A backup or restore is already running.");
        return;
    }
    if (id >= CPA_KM_DEL0 && id < CPA_KM_DEL0 + 40) {
        int from, to;
        if (kbd_remap_get(id - CPA_KM_DEL0, &from, &to) == 0) {
            kbd_remap_set(from, from);
            cp_say(CP_OK, "%s works as printed again.", kbd_code_name(from));
        }
        return;
    }
    if (id >= CPA_PKG_DEL0 && id < CPA_PKG_DEL0 + 16) {
        if (cp_admin_only("uninstall apps")) return;
        snprintf(msg, sizeof(msg), "%s and its files are removed from this PC.", name);
        CP_CONFIRM("Uninstall this app?", "Uninstall", msg, NULL);
        if (pkg_uninstall(name) == 0) { cp_say(CP_OK, "%s was uninstalled.", name); desktop_invalidate(); }
        else cp_say(CP_ERR, "%s could not be uninstalled.", name);
        return;
    }
    if (id >= CPA_APT_DEL0 && id < CPA_APT_DEL0 + 3000) {
        if (cp_admin_only("remove software")) return;
        snprintf(msg, sizeof(msg), "apt removes %s. Programs that need it are removed too.", name);
        CP_CONFIRM("Uninstall this package?", "Uninstall", msg, "Progress shows in the Terminal.");
        cp_apt_job = apt_store_start("remove", name);
        if (!cp_apt_job) cp_say(CP_ERR, "apt is busy with another job, or %s is not installed.", name);
        else cp_say(CP_OK, "Removing %s...", name);
        return;
    }
    if (id >= CPA_WINRUN0 && id < CPA_WINRUN0 + 100) {
        if (windows_run(arg) != 0) cp_say(CP_ERR, "The program could not be started.");
        else cp_say(CP_OK, "Starting...");
        return;
    }
    if (id >= CPA_ASSOC0 && id < CPA_ASSOC0 + 64) {
        int k = id - CPA_ASSOC0;
        if (k >= cp_assoc_n || value < 0 || value >= cp_open_n) return;
        char path[64];
        snprintf(path, sizeof(path), "HKCR\\%s", cp_assoc_ext[k]);
        if (reg_set_sz(path, "", cp_open_names[value]) != 0 || reg_flush_checked() != 0) cp_say(CP_ERR, "The change could not be saved.");
        else cp_say(CP_OK, "%s files now open in %s.", cp_assoc_ext[k], cp_open_names[value]);
        return;
    }
    if (id >= CPA_STARTUP0 && id < CPA_STARTUP0 + 40) {
        char key[48];
        snprintf(key, sizeof(key), "startup_%s", desktop_app_key(id - CPA_STARTUP0));
        setting_set_int(key, value);
        cp_say(CP_OK, value ? "It opens after you sign in." : "It no longer opens after you sign in.");
        return;
    }
    if (id >= CPA_PIN0 && id < CPA_PIN0 + 40) {
        taskbar_set_pinned(id - CPA_PIN0, value);
        desktop_invalidate();
        return;
    }
    if (id >= CPA_ROLE0 && id < CPA_ROLE0 + 20) {
        user_info_t u;
        if (user_info(id - CPA_ROLE0, &u) != 0) return;
        if (user_set_admin(u.name, !u.admin, err, sizeof(err)) != 0) cp_say(CP_ERR, "%s", err[0] ? err : "The account type could not be changed.");
        else cp_say(CP_OK, "%s is now %s.", u.name, u.admin ? "a standard user" : "an administrator");
        return;
    }
    if (id >= CPA_UPASS0 && id < CPA_UPASS0 + 20) {
        if (!arg[0]) return;
        if (user_reset_password(name, arg, err, sizeof(err)) != 0) cp_say(CP_ERR, "%s", err[0] ? err : "The password could not be set.");
        else cp_say(CP_OK, "%s's password was changed.", name);
        return;
    }
    if (id >= CPA_UDEL0 && id < CPA_UDEL0 + 20) {
        snprintf(msg, sizeof(msg), "%s's account and every file in its home folder are deleted.", name);
        CP_CONFIRM("Remove this user?", "Remove", msg, "This cannot be undone.");
        if (user_remove(name, err, sizeof(err)) != 0) cp_say(CP_ERR, "%s", err[0] ? err : "The user could not be removed.");
        else cp_say(CP_OK, "%s was removed.", name);
        return;
    }
    if (id >= CPA_CRED0 && id < CPA_CRED0 + 24) {
        snprintf(msg, sizeof(msg), "%s is deleted from your account.", name);
        CP_CONFIRM("Remove this credential?", "Remove", msg, "Whatever used it asks for it again.");
        if (secret_set(name, "") == 0) { cp_say(CP_OK, "Removed."); ai_online_reload(); }
        else cp_say(CP_ERR, "It could not be removed.");
        return;
    }
    if (id >= CPA_FONTDEL0 && id < CPA_FONTDEL0 + 32) {
        if (cp_admin_only("remove fonts")) return;
        const char *base = strrchr(name, '/');
        snprintf(msg, sizeof(msg), "%s is removed for every program.", base ? base + 1 : name);
        CP_CONFIRM("Remove this font?", "Remove", msg, NULL);
        if (strncmp(name, "/kryzen/linux/usr/local/share/fonts/", 36) || strstr(name, "..")) return;
        if (vfs_delete(name) == 0) cp_say(CP_OK, "Font removed."); else cp_say(CP_ERR, "The font could not be removed.");
        return;
    }
    if (id >= CPA_PRINT0 && id < CPA_PRINT0 + 8) {
        char page[600], pc[40], date[48], clock[24];
        setting_get("device_name", pc, sizeof(pc));
        sys_format_date_long(date, sizeof(date));
        sys_format_clock(clock, sizeof(clock));
        snprintf(page, sizeof(page),
                 "Kryzen OS - printer test page\n\nPrinter:  %s\nComputer: %s\nPrinted:  %s, %s\n\n"
                 "If you can read this page, the printer works with Kryzen OS.\n\n"
                 "ABCDEFGHIJKLMNOPQRSTUVWXYZ\nabcdefghijklmnopqrstuvwxyz\n0123456789 !\"#$%%&'()*+,-./:;<=>?@[]{}\n",
                 arg, pc[0] ? pc : "Kryzen-PC", date, clock);
        if (print_text(page, msg, sizeof(msg)) == 0) cp_say(CP_OK, "Test page %s.", msg);
        else cp_say(CP_ERR, "Not printed: %s.", msg);
        return;
    }

    switch (id) {
    /* ---- System ---- */
    case CPA_PCNAME:
        if (prefs_set("device_name", arg, msg, sizeof(msg)) == 0) cp_say(CP_OK, "This PC is now called %s.", arg);
        else cp_say(CP_ERR, "%s", msg);
        break;
    case CPA_DISKCHECK: case CPA_DISKREPAIR: case CPA_DISKSURFACE:
        if (id == CPA_DISKREPAIR && cp_admin_only("repair the disk")) break;
        if (!diskfs_check_start(id == CPA_DISKSURFACE, id == CPA_DISKREPAIR)) cp_say(CP_ERR, "A check is already running, or the system disk is not mounted.");
        else cp_say(CP_OK, "Checking the disk...");
        break;
    case CPA_LOCK: desktop_lock(); break;
    case CPA_SIGNOUT: desktop_sign_out(); break;
    case CPA_RESTART: desktop_system_restart(); break;
    case CPA_SHUTDOWN: desktop_system_shutdown(); break;

    /* ---- Firewall ---- */
    case CPA_FW_ON:
        if (cp_admin_only("change the firewall")) break;
        fw_set_enabled(value);
        cp_say(value ? CP_OK : CP_ERR, value ? "The firewall is on." : "The firewall is off: no rule is enforced.");
        break;
    case CPA_FW_PING:
        if (cp_admin_only("change the firewall")) break;
        fw_set_ping_allowed(value);
        break;
    case CPA_FW_PROG: snprintf(cf.fw_prog, sizeof(cf.fw_prog), "%s", arg); break;
    case CPA_FW_HOST: snprintf(cf.fw_host, sizeof(cf.fw_host), "%s", arg); break;
    case CPA_FW_PORT: snprintf(cf.fw_port, sizeof(cf.fw_port), "%s", arg); break;
    case CPA_FW_PROTO: cf.fw_proto = value; break;
    case CPA_FW_ADD: {
        if (cp_admin_only("change the firewall")) break;
        int port = 0, pos = 0;
        if (cf.fw_port[0]) {
            port = cp_num(cf.fw_port, &pos);
            if (port <= 0 || port > 65535 || cf.fw_port[pos]) { cp_say(CP_ERR, "A port is a number from 1 to 65535."); break; }
        }
        if (fw_rule_add(NULL, cf.fw_prog, cf.fw_host, port, cf.fw_proto == 1 ? 6 : cf.fw_proto == 2 ? 17 : 0, err, sizeof(err)) != 0) {
            cp_say(CP_ERR, "%s", err);
            break;
        }
        cp_say(CP_OK, "Rule added: matching connections are blocked.");
        cf.fw_prog[0] = cf.fw_host[0] = cf.fw_port[0] = 0;
        cf.fw_proto = 0;
        break;
    }

    /* ---- Backup and File History ---- */
    case CPA_BK_DRIVE: {
        drive_info_t d[8];
        int n = cp_bk_drives(d, 8);
        if (value >= 0 && value < n) { setting_set("backup_drive", d[value].device); cp_say(CP_OK, "Backups go to %s.", d[value].name); }
        break;
    }
    case CPA_BK_NOW: {
        drive_info_t d[8];
        int n = cp_bk_drives(d, 8), cur = cp_bk_drive_index(d, n);
        if (cur < 0) { cp_say(CP_ERR, "Plug in a drive to back up to."); break; }
        int keep = 0;
        if (cp.loc.item == I_FILEHIST) { int k = setting_get_int("fh_keep", 1); keep = KEEP_N[k >= 0 && k < 4 ? k : 1]; }
        if (cp_bk_start(d[cur].mount, 0, NULL, keep) != 0) cp_say(CP_ERR, "A backup or restore is already running.");
        break;
    }
    case CPA_FH_ON:
        setting_set_int("fh_on", value);
        cp_say(CP_OK, value ? "Your files are backed up automatically." : "Automatic backups are off.");
        break;
    case CPA_FH_FREQ: if (value >= 0 && value < 4) setting_set_int("fh_freq", value); break;
    case CPA_FH_KEEP: if (value >= 0 && value < 4) setting_set_int("fh_keep", value); break;

    /* ---- Event Viewer ---- */
    case CPA_EV_FILTER: cf.ev_filter = value; cp.loc.scroll = 0; break;
    case CPA_EV_REFRESH: cp_say(CP_OK, "The log was read again."); break;
    case CPA_EV_SAVE: {
        static char log[65536];
        char stamp[32], path[128];
        size_t n = klog_read(log, sizeof(log));
        cp_stamp(stamp, sizeof(stamp));
        vfs_mkdir("/kryzen/data/Documents");
        snprintf(path, sizeof(path), "/kryzen/data/Documents/Event log %s.txt", stamp);
        if (vfs_write_file(path, log, n) == 0) { cp_say(CP_OK, "Saved as Documents > Event log %s.txt", stamp); desktop_files_changed(); }
        else cp_say(CP_ERR, "The log could not be saved.");
        break;
    }

    /* ---- Recovery ---- */
    case CPA_RESET1: case CPA_RESET2: case CPA_RESET3: {
        if (cp_admin_only("reset this PC")) break;
        static const char *const what[3] = {
            "Settings, the AI's setup and the registry go back to their defaults. Accounts and files stay.",
            "Every account and its files, saved keys, logs and installed apps are deleted.",
            "Everything is deleted and the built-in Linux, Windows and Tor software is unpacked again.",
        };
        int k = id - CPA_RESET1;
        if (!confirmed) {
            int pw = cp_any_admin_sign_in();
            cp_dialog(id, value, "", 1, pw ? 2 : 3, "Reset this PC", "Reset", what[k], "This cannot be undone. The PC restarts at once.",
                      pw ? "Type an administrator's password or PIN:" : "Type ERASE to go ahead:");
            break;
        }
        unsigned depth = k == 0 ? RESET_SETTINGS : k == 1 ? RESET_EVERYTHING : RESET_SOFTWARE;
        if (system_reset(depth, err, sizeof(err)) != 0) cp_say(CP_ERR, "%s", err);
        break;
    }

    /* ---- Troubleshooting ---- */
    case CPA_TS_NET: case CPA_NET_TEST: cp_net_test_start(); break;
    case CPA_TS_SOUND: cp_ts_sound_ran = 1; break;
    case CPA_TS_SOUND_FIX:
        audio_set_enabled(1);
        setting_set_int("dev_audio_off", 0);
        prefs_set("mute", "off", msg, sizeof(msg));
        if (setting_get_int("volume", 80) < 10) prefs_set("volume", "60", msg, sizeof(msg));
        cp_say(CP_OK, "Sound is on.");
        break;
    case CPA_TS_DPKG:
        if (cp_admin_only("set up software")) break;
        if (shell_run_in_terminal("dpkg --configure -a") != 0) cp_say(CP_ERR, "The Terminal is busy; try again when it is free.");
        break;
    case CPA_TS_KEYS: kbd_remap_clear(); cp_say(CP_OK, "Every key works as printed again."); break;
    case CPA_TS_TIME: cp_ts_time_ran = 1; net_time_sync_now(); break;

    /* ---- AI ---- */
    case CPA_AI_ON: cp_pref(CPP_AION, value); break;
    case CPA_AI_VOICEIN: cp_pref(CPP_VOICEIN, value); break;
    case CPA_AI_SETTINGS: settings_show_assistant(); break;

    /* ---- Network ---- */
    case CPA_NET_RENEW: net_renew(); cp_say(CP_OK, "Asking the network for an address..."); break;
    case CPA_NET_ADAPTER: {
        if (cp_admin_only("turn the network adapter on or off")) break;
        int on = !net_adapter_enabled();
        net_set_adapter_enabled(on);
        setting_set_int("dev_net_off", !on);
        cp_say(CP_OK, on ? "The network adapter is on." : "The network adapter is off.");
        break;
    }
    case CPA_IP_MODE: cf.ip_static = value; break;
    case CPA_DNS_MODE: cf.dns_manual = value; break;
    case CPA_IP_ADDR: snprintf(cf.ip, sizeof(cf.ip), "%s", arg); break;
    case CPA_IP_MASK: snprintf(cf.mask, sizeof(cf.mask), "%s", arg); break;
    case CPA_IP_GW: snprintf(cf.gw, sizeof(cf.gw), "%s", arg); break;
    case CPA_DNS_ADDR: snprintf(cf.dns, sizeof(cf.dns), "%s", arg); break;
    case CPA_IP_APPLY:
        if (cp_admin_only("change the network settings")) break;
        if (net_config_set(cf.ip_static, cf.ip, cf.mask, cf.gw, cf.dns_manual ? cf.dns : "", err, sizeof(err)) != 0) cp_say(CP_ERR, "%s", err);
        else {
            cp_say(CP_OK, cf.ip_static ? "This PC now uses the fixed address." : "This PC gets its address from the network.");
            cf.ip_loaded = 0;
        }
        break;
    case CPA_PX_ON: cf.px_on = value; break;
    case CPA_PX_ADDR: snprintf(cf.px_addr, sizeof(cf.px_addr), "%s", arg); break;
    case CPA_PX_BYPASS: snprintf(cf.px_bypass, sizeof(cf.px_bypass), "%s", arg); break;
    case CPA_PX_APPLY: {
        static const char *const vars[] = { "http_proxy", "https_proxy", "HTTP_PROXY", "HTTPS_PROXY" };
        if (cf.px_on) {
            const char *a = cf.px_addr, *p = strstr(a, "://");
            if (p) a = p + 3;
            const char *colon = strrchr(a, ':');
            int pos = 0, port = colon ? (pos = (int)(colon - a) + 1, cp_num(a, &pos)) : -1;
            if (!a[0] || !colon || colon == a || port <= 0 || port > 65535 || (a[pos] && a[pos] != '/')) {
                cp_say(CP_ERR, "Type the proxy as address:port, for example 192.168.1.10:3128.");
                break;
            }
            char v[128];
            int hostlen = 0;
            while (a[hostlen] && a[hostlen] != '/') hostlen++;
            snprintf(v, sizeof(v), "http://%.*s/", hostlen, a);
            for (int i = 0; i < 4; i++) { reg_set_sz("HKCU\\Environment", vars[i], v); shell_environment_set(vars[i], v); }
            reg_set_sz("HKCU\\Environment", "no_proxy", cf.px_bypass);
            reg_set_sz("HKCU\\Environment", "NO_PROXY", cf.px_bypass);
            shell_environment_set("no_proxy", cf.px_bypass);
            shell_environment_set("NO_PROXY", cf.px_bypass);
        } else {
            for (int i = 0; i < 4; i++) { reg_delete_value("HKCU\\Environment", vars[i]); shell_environment_unset(vars[i]); }
            reg_delete_value("HKCU\\Environment", "no_proxy");
            reg_delete_value("HKCU\\Environment", "NO_PROXY");
            shell_environment_unset("no_proxy");
            shell_environment_unset("NO_PROXY");
        }
        if (reg_flush_checked() != 0) cp_say(CP_ERR, "The proxy could not be saved.");
        else cp_say(CP_OK, cf.px_on ? "Programs started from now on use the proxy." : "No proxy: programs connect directly.");
        cf.px_loaded = 0;
        break;
    }
    case CPA_TOR_OPEN: cp_launch("Tor Browser"); break;
    case CPA_TOR_INSTALL: case CPA_TOR_INSTALL2:
        if (cp_admin_only("install programs")) break;
        if (torbrowser_install() != 0) cp_say(CP_ERR, "Tor Browser could not be installed (see the Terminal).");
        else cp_say(CP_OK, "Installing Tor Browser...");
        break;

    /* ---- Devices, sound, mouse ---- */
    case CPA_BT_SCAN:
        if (host_bt_status(err, sizeof(err)) == 1) {
            if (host_bt_scan() != 0) cp_say(CP_ERR, "The host Bluetooth bridge is not connected.");
            else cp_say(CP_OK, "Looking for nearby Bluetooth devices with the host adapter.");
        } else if (bt_scan() != 0) cp_say(CP_ERR, "The Bluetooth adapter is not ready yet.");
        break;
    case CPA_HW_RESCAN: cp_say(CP_OK, "%d devices found.", devmgr_rescan()); break;
    case CPA_SND_TEST: cp_play_chime(); break;
    case CPA_SND_CARD: {
        int on = !audio_is_enabled();
        audio_set_enabled(on);
        setting_set_int("dev_audio_off", !on);
        break;
    }
    case CPA_DBL_TEST: {
        uint64_t now = g_kstate.uptime_ticks;
        if (cf.dbl_last == 1 && now - cf.dbl_tick <= (uint64_t)ui_double_click_ticks()) { cf.dbl_last = 2; cp_say(CP_OK, "Double-click detected."); }
        else { cf.dbl_last = 1; cf.dbl_tick = now; }
        break;
    }

    /* ---- Keyboard ---- */
    case CPA_KB_TEST: snprintf(cf.kb_test, sizeof(cf.kb_test), "%s", arg); break;
    case CPA_KM_CAP_FROM: case CPA_KM_CAP_TO: {
        int which = id == CPA_KM_CAP_FROM ? 1 : 2;
        if (cf.km_capture == which) { kbd_capture_cancel(); cf.km_capture = 0; break; }
        kbd_capture_start();
        cf.km_capture = which;
        cf.km_capture_tick = g_kstate.uptime_ticks;
        break;
    }
    case CPA_KM_FROM: case CPA_KM_TO: {
        if (!arg[0]) break;
        int code = kbd_key_find(arg);
        if (code < 0 || (code == 0 && id == CPA_KM_FROM)) { cp_say(CP_ERR, "There is no key called \"%s\" (try Caps Lock, Left Ctrl, F1, Insert ...).", arg); break; }
        if (id == CPA_KM_FROM) cf.km_from = code; else cf.km_to = code;
        break;
    }
    case CPA_KM_OFF:
        if (cf.km_from <= 0) { cp_say(CP_ERR, "Choose the key first."); break; }
        if (kbd_remap_set(cf.km_from, 0) != 0) { cp_say(CP_ERR, "No room for more key mappings."); break; }
        cp_say(CP_OK, "%s is switched off.", kbd_code_name(cf.km_from));
        cf.km_from = cf.km_to = -1;
        break;
    case CPA_KM_ADD:
        if (cf.km_from <= 0 || cf.km_to < 0) break;
        if (kbd_remap_set(cf.km_from, cf.km_to) != 0) { cp_say(CP_ERR, "No room for more key mappings."); break; }
        if (cf.km_to == cf.km_from) cp_say(CP_OK, "%s works as printed.", kbd_code_name(cf.km_from));
        else if (cf.km_to) cp_say(CP_OK, "%s now works as %s.", kbd_code_name(cf.km_from), kbd_code_name(cf.km_to));
        else cp_say(CP_OK, "%s is switched off.", kbd_code_name(cf.km_from));
        cf.km_from = cf.km_to = -1;
        break;
    case CPA_KM_CLEAR:
        CP_CONFIRM("Remove every key mapping?", "Remove all", "All keys work as printed on them again.", NULL);
        kbd_remap_clear();
        cp_say(CP_OK, "Every key works as printed again.");
        break;
    case CPA_KM_PRESET_CAPSCTRL: cp_km_preset("capslock", "lctrl"); break;
    case CPA_KM_PRESET_SWAP: cp_km_preset("capslock", "lctrl"); cp_km_preset("lctrl", "capslock");
        cp_say(CP_OK, "Caps Lock and Left Ctrl are swapped."); break;
    case CPA_KM_PRESET_CAPSOFF: cp_km_preset("capslock", NULL); break;
    case CPA_KM_PRESET_INSOFF: cp_km_preset("insert", NULL); break;
    case CPA_SHORTCUTS: settings_show_shortcuts(); break;

    /* ---- Mobility, speech ---- */
    case CPA_PRESENT:
        setting_set_int("presentation", value);
        cp_say(CP_OK, value ? "Presentation mode: no pop-ups, the screen stays on." : "Presentation mode is off.");
        break;
    case CPA_SPEECH_PREVIEW: {
        char line[160];
        snprintf(line, sizeof(line), "Hello. This is how %s sounds on this PC.", assistant_has_name() ? assistant_name() : "the voice");
        tts_speak(line, strlen(line));
        break;
    }

    /* ---- Programs ---- */
    case CPA_PK_FILTER: snprintf(cf.pk_filter, sizeof(cf.pk_filter), "%s", arg); cf.pk_shown = 40; break;
    case CPA_PK_MORE: cf.pk_shown += 60; break;
    case CPA_WIN_INSTALL:
        if (cp_admin_only("install programs")) break;
        if (windows_install() != 0) cp_say(CP_ERR, "The Windows layer could not be installed (see the Terminal)."); else cp_say(CP_OK, "Installing...");
        break;
    case CPA_LAYERS_INSTALL:
        if (cp_admin_only("install programs")) break;
        if (layers_install() != 0) cp_say(CP_ERR, "The built-in software could not be unpacked."); else cp_say(CP_OK, "Unpacking...");
        break;
    case CPA_HOST_NT: setting_set_int("host_nt", value); break;
    case CPA_HOST_LINUX: setting_set_int("host_linux", value); break;
    case CPA_UPDATES: case CPA_UPD_INSTALL:
        if (cp_admin_only("update software")) break;
        if (shell_run_in_terminal(id == CPA_UPDATES ? "apt update" : "apt upgrade -y") != 0) cp_say(CP_ERR, "The Terminal is busy; try again when it is free.");
        break;
    case CPA_ASSOC_EXT: {
        char ext[20], path[64], cur[48];
        size_t k = 0;
        const char *a = arg[0] == '.' ? arg + 1 : arg;
        int ok = a[0] != 0;
        for (; *a && k < 14; a++) {
            char c = *a;
            if (c >= 'A' && c <= 'Z') c = (char)(c + 32);
            if (!((c >= 'a' && c <= 'z') || (c >= '0' && c <= '9') || c == '_' || c == '-')) { ok = 0; break; }
            ext[1 + k++] = c;
        }
        if (!ok || *a) { cp_say(CP_ERR, "Type a file type like .odt (letters and digits)."); break; }
        ext[0] = '.'; ext[1 + k] = 0;
        snprintf(path, sizeof(path), "HKCR\\%s", ext);
        if (reg_get_text(path, "", cur, sizeof(cur)) == 0 && cur[0]) { cp_say(CP_ERR, "%s files already open in %s (change it above).", ext, cur); break; }
        if (reg_open_key(path, 1) < 0 || reg_set_sz(path, "", "Notepad") != 0 || reg_flush_checked() != 0) cp_say(CP_ERR, "It could not be saved.");
        else cp_say(CP_OK, "%s files open in Notepad; choose another app above.", ext);
        break;
    }

    /* ---- Accounts ---- */
    case CPA_USER_NAME:
        if (!arg[0]) break;
        if (account_set_name(arg) != 0) cp_say(CP_ERR, "That name cannot be used (1 to 31 letters, digits, spaces; not taken).");
        else cp_say(CP_OK, "Your name is now %s.", arg);
        break;
    case CPA_PASSWORD:
        if (!arg[0]) break;
        CP_VERIFY();
        if (account_set_password(arg) != 0) cp_say(CP_ERR, "The password could not be saved.");
        else cp_say(CP_OK, "Password saved.");
        break;
    case CPA_PASSWORD_DEL:
        CP_VERIFY();
        if (account_set_password("") != 0) cp_say(CP_ERR, "The password could not be removed.");
        else cp_say(CP_OK, "Password removed.");
        break;
    case CPA_PIN:
        if (!arg[0]) break;
        CP_VERIFY();
        if (account_set_pin(arg, err, sizeof(err)) != 0) cp_say(CP_ERR, "%s", err[0] ? err : "The PIN could not be saved.");
        else cp_say(CP_OK, "PIN saved.");
        break;
    case CPA_PIN_DEL:
        CP_VERIFY();
        if (account_set_pin("", err, sizeof(err)) != 0) cp_say(CP_ERR, "%s", err[0] ? err : "The PIN could not be removed.");
        else cp_say(CP_OK, "PIN removed.");
        break;
    case CPA_USER_ADD:
        if (!arg[0] || cp_admin_only("add users")) break;
        if (user_add(arg, "", "", "", 0, err, sizeof(err)) < 0) cp_say(CP_ERR, "%s", err[0] ? err : "The user could not be added.");
        else cp_say(CP_OK, "%s was added as a standard user, with no password yet.", arg);
        break;

    /* ---- File Explorer ---- */
    case CPA_FX_HIDDEN: cp_fx_toggle("ShowHidden", 0); break;
    case CPA_FX_EXT: cp_fx_toggle("ShowExtensions", 1); break;
    case CPA_FX_CHECK: cp_fx_toggle("ShowCheckboxes", 0); break;
    case CPA_FX_COMPACT: cp_fx_toggle("Compact", 0); break;
    case CPA_FX_PREVIEW: cp_fx_toggle("PreviewPane", 0); break;
    case CPA_FX_VIEW: {
        char v[4];
        snprintf(v, sizeof(v), "%d", value >= 0 && value < 5 ? value : 0);
        cp_fx_set("View", v);
        cp_say(CP_OK, "New File Explorer windows open in %s view.", O_FXVIEW[value >= 0 && value < 5 ? value : 0]);
        break;
    }
    case CPA_FX_DEFAULTS:
        reg_open_key("HKCU\\Software\\Kryzen OS\\Explorer", 1);
        reg_set_sz("HKCU\\Software\\Kryzen OS\\Explorer", "ShowHidden", "0");
        reg_set_sz("HKCU\\Software\\Kryzen OS\\Explorer", "ShowExtensions", "1");
        reg_set_sz("HKCU\\Software\\Kryzen OS\\Explorer", "ShowCheckboxes", "0");
        reg_set_sz("HKCU\\Software\\Kryzen OS\\Explorer", "Compact", "0");
        reg_set_sz("HKCU\\Software\\Kryzen OS\\Explorer", "PreviewPane", "0");
        cp_fx_set("View", "0");
        cp_say(CP_OK, "File Explorer options are back to their defaults.");
        break;
    case CPA_FX_TRASH: {
        CP_CONFIRM("Empty the Recycle Bin?", "Empty", "Everything in it is deleted for good.", NULL);
        int n = file_explorer_empty_trash();
        cp_say(CP_OK, "%d item(s) deleted.", n);
        desktop_files_changed();
        break;
    }

    /* ---- Fonts ---- */
    case CPA_FONT_INSTALL: {
        if (!arg[0] || cp_admin_only("install fonts")) break;
        const char *dot = strrchr(arg, '.'), *base = strrchr(arg, '/');
        char lower[8] = "";
        for (int i = 0; dot && dot[i] && i < 7; i++) lower[i] = (char)(dot[i] >= 'A' && dot[i] <= 'Z' ? dot[i] + 32 : dot[i]), lower[i + 1] = 0;
        if (arg[0] != '/' || !base || !dot || (strcmp(lower, ".ttf") && strcmp(lower, ".otf") && strcmp(lower, ".ttc"))) {
            cp_say(CP_ERR, "Give the full path of a .ttf, .otf or .ttc file."); break;
        }
        if (!vfs_exists(arg) || vfs_is_dir(arg)) { cp_say(CP_ERR, "%s was not found.", arg); break; }
        if (!vfs_is_dir("/kryzen/linux/usr")) { cp_say(CP_ERR, "Fonts for programs need the Linux layer (Programs and Features)."); break; }
        vfs_mkdir("/kryzen/linux/usr/local");
        vfs_mkdir("/kryzen/linux/usr/local/share");
        vfs_mkdir("/kryzen/linux/usr/local/share/fonts");
        char dst[200];
        snprintf(dst, sizeof(dst), "/kryzen/linux/usr/local/share/fonts/%s", base + 1);
        if (vfs_exists(dst)) { cp_say(CP_ERR, "%s is already installed.", base + 1); break; }
        if (vfs_copy(arg, dst) != 0) cp_say(CP_ERR, "The font could not be copied.");
        else cp_say(CP_OK, "%s installed. Programs started from now on can use it.", base + 1);
        break;
    }

    /* ---- Date and time ---- */
    case CPA_TZ:
        if (value < 0 || value >= CP_NZONES) break;
        sys_set_tz_offset(cp_zones[value].off);
        reg_flush_checked();
        cp_say(CP_OK, "Time zone: %s", cp_zones[value].name);
        desktop_invalidate();
        break;
    case CPA_TIME_AUTO:
        sys_set_time_auto(value);
        if (value) net_time_sync_now();
        break;
    case CPA_TIME_SYNC:
        if (net_time_sync_now() != 0) cp_say(CP_ERR, "The time server could not be asked.");
        break;
    case CPA_SET_DATE: case CPA_SET_TIME: {
        if (!arg[0]) break;
        if (sys_time_auto()) { cp_say(CP_ERR, "Turn off \"Set the time automatically\" first."); break; }
        if (cp_admin_only("change the time")) break;
        sys_time_t t;
        sys_get_time(&t);
        int pos = 0;
        if (id == CPA_SET_DATE) {
            int y = cp_num(arg, &pos), m = arg[pos] == '-' ? (pos++, cp_num(arg, &pos)) : -1, d = arg[pos] == '-' ? (pos++, cp_num(arg, &pos)) : -1;
            if (y < 2000 || y > 2099 || m < 1 || m > 12 || d < 1 || d > cp_days_in(y, m) || arg[pos]) {
                cp_say(CP_ERR, "Write the date as YYYY-MM-DD, for example 2026-12-09."); break;
            }
            t.year = y; t.month = m; t.day = d;
        } else {
            int hh = cp_num(arg, &pos), mm = arg[pos] == ':' ? (pos++, cp_num(arg, &pos)) : -1;
            if (hh < 0 || hh > 23 || mm < 0 || mm > 59 || arg[pos]) { cp_say(CP_ERR, "Write the time as HH:MM, for example 14:30."); break; }
            t.hour = hh; t.minute = mm; t.second = 0;
        }
        sys_set_local_time(&t);
        cp_say(CP_OK, "The clock was set.");
        desktop_invalidate();
        break;
    }

    /* ---- Appearance, ease of access ---- */
    case CPA_HC: {
        if (theme_get_mode() == THEME_HIGH_CONTRAST) {
            int before = setting_get_int("theme_before_hc", 0);
            cp_pref(CPP_THEME, before >= 0 && before < 2 ? before : 0);
        } else {
            setting_set_int("theme_before_hc", (int)theme_get_mode());
            cp_pref(CPP_THEME, 2);
        }
        break;
    }
    case CPA_WALL_PICTURE:
        if (!arg[0]) break;
        if (prefs_set("wallpaper", arg, msg, sizeof(msg)) == 0) cp_say(CP_OK, "The picture is your wallpaper.");
        else cp_say(CP_ERR, "%s", msg);
        break;
    default:
        break;
    }
}

/* ==========================================================================
 * Fields, sliders, keys, mouse
 * ========================================================================== */
/* Fields that only fill in a form: what is typed is kept when another
 * control is clicked (the form's button then applies it). */
static int cp_field_is_form(int id)
{
    return id == CPA_FW_PROG || id == CPA_FW_HOST || id == CPA_FW_PORT || id == CPA_IP_ADDR || id == CPA_IP_MASK || id == CPA_IP_GW ||
           id == CPA_DNS_ADDR || id == CPA_PX_ADDR || id == CPA_PX_BYPASS || id == CPA_PK_FILTER || id == CPA_KB_TEST ||
           id == CPA_KM_FROM || id == CPA_KM_TO;
}

static void cp_field_start(const cp_row_t *r)
{
    memset(cp.edit, 0, sizeof(cp.edit));
    cp.edit_id = r->id;
    if (!r->masked && r->id != CPA_KM_FROM && r->id != CPA_KM_TO) snprintf(cp.edit, sizeof(cp.edit), "%s", r->text);
    cp.edit_len = (int)strlen(cp.edit);
    cp.search_focus = 0;
}

static void cp_field_cancel(void)
{
    memset(cp.edit, 0, sizeof(cp.edit));
    cp.edit_len = 0;
    cp.edit_id = -1;
}

static void cp_field_commit(void)
{
    int id = cp.edit_id;
    char text[200];
    snprintf(text, sizeof(text), "%s", cp.edit);
    size_t l = strlen(text);
    while (l && text[l - 1] == ' ') text[--l] = 0;          /* trailing spaces from typing */
    cp_field_cancel();
    if (id > 0) cp_do(id, 0, text);
    memset(text, 0, sizeof(text));
    desktop_invalidate();
}

static int cp_edit_key(char *buf, int *len, int cap, wm_input_event_t *e)
{
    if (e->type == IE_TEXT_INPUT) {
        char c = e->data.text.ch;
        if ((unsigned char)c < 32 || c == 127 || *len >= cap - 1) return 0;
        buf[(*len)++] = c;
        buf[*len] = 0;
        return 1;
    }
    if (e->type == IE_KEY_DOWN && e->data.keyboard.key == WM_KEY_BACKSPACE && *len > 0) {
        if (e->data.keyboard.mods & KMOD_CTRL) {                /* a word at a time */
            while (*len > 0 && buf[*len - 1] == ' ') buf[--(*len)] = 0;
            while (*len > 0 && buf[*len - 1] != ' ') buf[--(*len)] = 0;
        } else buf[--(*len)] = 0;
        return 1;
    }
    return 0;
}

static void cp_slider_move(int sx)
{
    int span = cp.drag_max - cp.drag_min, w = cp.drag_w > 1 ? cp.drag_w : 1;
    int v = cp.drag_min + ((sx - cp.drag_x) * span + (sx >= cp.drag_x ? w / 2 : -w / 2)) / w;
    if (span >= 500) v = (v + 5) / 10 * 10;                   /* milliseconds: steps of 10 */
    if (v < cp.drag_min) v = cp.drag_min;
    if (v > cp.drag_max) v = cp.drag_max;
    cp.drag_val = v;
}

static void cp_scroll_by(int d)
{
    int max = cp.content_h - cp.view_h;
    cp.loc.scroll += d;
    if (cp.loc.scroll > max) cp.loc.scroll = max;
    if (cp.loc.scroll < 0) cp.loc.scroll = 0;
    desktop_invalidate();
}

static int cp_hit_at(int sx, int sy)
{
    for (int i = cp.nhits - 1; i >= 0; i--) {
        cp_hit_t *t = &cp.hits[i];
        if (t->kind != H_NONE && sx >= t->x && sx < t->x + t->w && sy >= t->y && sy < t->y + t->h) return i + 1;
    }
    return 0;
}

static void cp_click(int sx, int sy)
{
    int hi = cp_hit_at(sx, sy);
    cp_hit_t *h = hi ? &cp.hits[hi - 1] : NULL;
    int kind = h ? h->kind : H_NONE;
    if (cp.dlg.open) {
        if (kind == H_DLG_OK) cp_dialog_ok();
        else if (kind == H_DLG_CANCEL) cp_dialog_close();
        return;
    }
    if (cp.list.opts) {
        if (kind == H_LIST_ITEM) cp_list_choose(h->a);
        else if (kind == H_LIST_CLOSE || sx < cp.list.rx || sx >= cp.list.rx + cp.list.rw || sy < cp.list.ry || sy >= cp.list.ry + cp.list.rh)
            cp.list.opts = NULL;
        desktop_invalidate();
        return;
    }
    cp_row_t *r = ((kind >= H_ROW && kind <= H_ROWSLIDER) || kind == H_FIELD_SAVE) && h->a >= 0 && h->a < cp.nrows ? &cp.rows[h->a] : NULL;
    if (cp.edit_id > 0) {                       /* leaving the field being typed in */
        int same = r && (kind == H_ROWFIELD || kind == H_FIELD_SAVE) && r->id == cp.edit_id;
        if (same && kind == H_FIELD_SAVE) { cp_field_commit(); return; }
        if (!same) {
            int id = cp.edit_id;
            if (cp_field_is_form(id)) cp_field_commit(); else cp_field_cancel();
        }
    }
    if (kind != H_SEARCH) cp.search_focus = 0;
    switch (kind) {
    case H_BACK: cp_back(); break;
    case H_FWD: cp_forward(); break;
    case H_UP: cp_up(); break;
    case H_CRUMB:
        if (h->a == 0) cp_go(V_HOME, -1, -1);
        else if (cp.loc.view == V_ITEM) cp_go(V_CAT, cp_loc_cat(), -1);
        break;
    case H_SEARCH: cp.search_focus = 1; break;
    case H_SEARCH_CLEAR:
        cp.search[0] = 0;
        cp.search_len = 0;
        cp.search_focus = 1;
        cp_search_changed();
        break;
    case H_VIEWBY: {
        cp_row_t vb;
        memset(&vb, 0, sizeof(vb));
        vb.opts = CP_VIEWBY; vb.nopts = 3; vb.id = -1; vb.value = cp.viewby;
        snprintf(vb.label, sizeof(vb.label), "View by");
        cp_list_open(&vb);
        break;
    }
    case H_CAT: cp_go(V_CAT, h->a, -1); break;
    case H_ITEM: cp_open_item(h->a, NULL); break;
    case H_TASK: cp_open_item(h->a, cp_items[h->a].task_sec[h->b]); break;
    case H_CATTASK: cp_open_item(cp_cat_tasks[h->a][h->b].item, cp_cat_tasks[h->a][h->b].sec); break;
    case H_HOMELINK: cp_go(V_HOME, -1, -1); break;
    case H_REFRESH:
        cp_apt_n = -1; cf.ip_loaded = 0; cf.px_loaded = 0;
        cp_say(T(TEXT_DIM), "Refreshed.");
        break;
    case H_LEFTAPP: cp_launch(h->a ? "Terminal" : "Settings"); break;
    case H_ROW:
        if (!r) break;
        if (r->type == CPR_TOGGLE) cp_do(r->id, !r->value, r->label);
        else if (r->type == CPR_LINK) cp_do(r->id, 0, r->label);
        break;
    case H_ROWOPT:
        if (!r) break;
        if (h->b < 0) cp_list_open(r);
        else if (h->b != r->value) cp_do(r->id, h->b, r->label);
        break;
    case H_ROWBTN:
        if (!r) break;
        cp_do(r->id, 0, r->id >= CPA_WINRUN0 && r->id < CPA_WINRUN0 + 100 ? r->text : r->label);
        break;
    case H_ROWFIELD:
        if (r && cp.edit_id != r->id) cp_field_start(r);
        break;
    case H_ROWSLIDER:
        if (!r) break;
        cp.drag_id = r->id;
        cp.drag_x = h->b;
        cp.drag_w = h->w - 20;
        cp.drag_min = r->min;
        cp.drag_max = r->max;
        cp_slider_move(sx);
        break;
    default: break;
    }
    desktop_invalidate();
}

static void cp_key(wm_input_event_t *e)
{
    uint32_t k = e->type == IE_KEY_DOWN ? e->data.keyboard.key : 0;
    int mods = e->type == IE_KEY_DOWN ? e->data.keyboard.mods : 0;
    if (cp.dlg.open) {
        if (k == WM_KEY_ESC) cp_dialog_close();
        else if (k == WM_KEY_ENTER) cp_dialog_ok();
        else if (cp.dlg.has_field && cp_edit_key(cp.dlg.field, &cp.dlg.flen, sizeof(cp.dlg.field), e)) { cp.dlg.err[0] = 0; desktop_invalidate(); }
        return;
    }
    if (cp.list.opts) {
        if (k == WM_KEY_ESC) cp.list.opts = NULL;
        else if (k == WM_KEY_UP && cp.list.cur > 0) cp.list.cur--;
        else if (k == WM_KEY_DOWN && cp.list.cur < cp.list.n - 1) cp.list.cur++;
        else if (k == WM_KEY_ENTER && cp.list.cur >= 0) { cp_list_choose(cp.list.cur); return; }
        if (cp.list.opts && cp.list.cur < cp.list.scroll) cp.list.scroll = cp.list.cur;
        if (cp.list.opts && cp.list.cur >= cp.list.scroll + 10) cp.list.scroll = cp.list.cur - 9;
        desktop_invalidate();
        return;
    }
    if (cp.edit_id > 0) {
        if (k == WM_KEY_ESC) cp_field_cancel();
        else if (k == WM_KEY_ENTER || k == WM_KEY_TAB) cp_field_commit();
        else cp_edit_key(cp.edit, &cp.edit_len, sizeof(cp.edit), e);
        desktop_invalidate();
        return;
    }
    if (cp.search_focus) {
        if (k == WM_KEY_ESC) cp.search_focus = 0;
        else if (k == WM_KEY_ENTER && cp.loc.view == V_SEARCH) {      /* open the first match */
            for (int i = 0; i < I_COUNT; i++) if (cp_item_matches(i, cp.search)) { cp.search_focus = 0; cp_open_item(i, NULL); break; }
        } else if (cp_edit_key(cp.search, &cp.search_len, sizeof(cp.search), e)) cp_search_changed();
        desktop_invalidate();
        return;
    }
    if (e->type == IE_TEXT_INPUT) {             /* typing anywhere searches */
        char c = e->data.text.ch;
        if (c > 32 && c < 127 && cp.search_len < (int)sizeof(cp.search) - 1) {
            cp.search_focus = 1;
            cp.search[cp.search_len++] = c;
            cp.search[cp.search_len] = 0;
            cp_search_changed();
        }
        return;
    }
    if (e->type != IE_KEY_DOWN) return;
    int page = cp.view_h > 120 ? cp.view_h - 80 : 80;
    if ((mods & KMOD_ALT) && k == WM_KEY_LEFT) cp_back();
    else if ((mods & KMOD_ALT) && k == WM_KEY_RIGHT) cp_forward();
    else if ((mods & KMOD_ALT) && k == WM_KEY_UP) cp_up();
    else if (k == WM_KEY_BACKSPACE) cp_back();
    else if (((mods & KMOD_CTRL) && (k == 'f' || k == 'F' || k == 'e' || k == 'E')) || k == WM_KEY_F1 + 2) cp.search_focus = 1;
    else if (k == WM_KEY_F1 + 4) { cp_apt_n = -1; cf.ip_loaded = 0; cf.px_loaded = 0; }
    else if (k == WM_KEY_UP) cp_scroll_by(-48);
    else if (k == WM_KEY_DOWN) cp_scroll_by(48);
    else if (k == WM_KEY_PGUP) cp_scroll_by(-page);
    else if (k == WM_KEY_PGDN) cp_scroll_by(page);
    else if (k == WM_KEY_HOME) cp_scroll_by(-cp.content_h);
    else if (k == WM_KEY_END) cp_scroll_by(cp.content_h);
    desktop_invalidate();
}

void control_panel_event(wm_window_t *win, wm_input_event_t *e)
{
    cp_bind(win);
    if (win != cp.window) return;
    int x, y, w, h;
    wm_get_client(win, &x, &y, &w, &h);
    switch (e->type) {
    case IE_MOUSE_MOVE: {
        cp.mx = x + e->data.mouse.x;
        cp.my = y + e->data.mouse.y;
        if (cp.drag_id > 0) { cp_slider_move(cp.mx); desktop_invalidate(); return; }
        int hv = cp_hit_at(cp.mx, cp.my);
        if (hv != cp.last_hover) { cp.last_hover = hv; desktop_invalidate(); }
        return;
    }
    case IE_MOUSE_DOWN:
        cp.mx = x + e->data.mouse.x;
        cp.my = y + e->data.mouse.y;
        if (e->data.mouse.button == 1) cp_click(cp.mx, cp.my);
        return;
    case IE_MOUSE_UP:
        if (cp.drag_id > 0) {
            int id = cp.drag_id, v = cp.drag_val;
            cp.drag_id = -1;
            cp_do(id, v, NULL);
            desktop_invalidate();
        }
        return;
    case IE_MOUSE_WHEEL:
        if (cp.dlg.open) return;
        if (cp.list.opts) { cp.list.scroll -= e->data.mouse.button; desktop_invalidate(); return; }
        {
            int lines = setting_get_int("scroll_lines", 3);
            cp_scroll_by(-e->data.mouse.button * (lines < 1 ? 1 : lines) * 16);
        }
        return;
    case IE_KEY_DOWN:
    case IE_TEXT_INPUT:
        cp_key(e);
        return;
    default:
        return;
    }
}

/* Each frame: keys pressed for the key mapping. */
static void cp_poll(void)
{
    if (!cf.km_capture) return;
    int code = kbd_capture_result();
    if (code >= 0) {
        if (cf.km_capture == 1) cf.km_from = code; else cf.km_to = code;
        cf.km_capture = 0;
        cp_say(CP_OK, "Key: %s", kbd_code_name(code));
    } else if (!kbd_capturing()) cf.km_capture = 0;          /* cancelled elsewhere */
}

/* ==========================================================================
 * Opening, the schedule, the Terminal and the AI
 * ========================================================================== */
wm_window_t *control_panel_open(int x, int y, int w, int h)
{
    cp_state_t *st = NULL;
    for (int i = 0; i < CP_WINDOWS && !st; i++)
        if (!cp_store[i].window || !cp_window_alive(cp_store[i].window)) st = &cp_store[i];
    if (!st) {
        notification_show("Control Panel", "Eight Control Panel windows are already open.", NOTIF_INFO, 3000);
        return NULL;
    }
    static int sorted;
    if (!sorted) { cp_sort_items(); sorted = 1; }
    memset(st, 0, sizeof(*st));
    cpi = st;
    cp.edit_id = -1;
    cp.drag_id = -1;
    cp.menu_row = -1;
    cp.viewby = setting_get_int("cp_viewby", VB_CATEGORY);
    if (cp.viewby < 0 || cp.viewby > VB_SMALL) cp.viewby = VB_CATEGORY;
    cp.loc.view = V_HOME;
    cp.loc.cat = cp.loc.item = -1;
    wm_window_t *win = wm_create_window("Control Panel", x, y, w, h, WS_DEFAULT, control_panel_draw, control_panel_event);
    if (!win) return NULL;
    win->icon = ICON_CONTROL;
    win->min_w = 780;
    win->min_h = 480;
    win->user_data = st;
    st->window = win;
    return win;
}

static int cp_any_window(void)
{
    for (int i = 0; i < CP_WINDOWS; i++) if (cp_window_alive(cp_store[i].window)) return 1;
    return 0;
}

/* Every half second from the desktop loop: File History's schedule. */
static int cp_fh_auto;
void control_panel_tick(void)
{
    /* a key capture never outlives its window, and gives the keyboard back
       after 20 seconds if no key comes */
    if (cf.km_capture && (!cp_any_window() || g_kstate.uptime_ticks - cf.km_capture_tick > 2000)) {
        kbd_capture_cancel();
        cf.km_capture = 0;
        desktop_invalidate();
    }
    if (cp_bk.finished && !cp_bk.running) {     /* a backup or restore just ended */
        if (!cp_bk.restore && cp_bk.ok) setting_set_int("fh_last", (int)cp_bk.finished);
        if (cp_fh_auto || !cp_any_window())
            notification_show(cp_bk.restore ? "Restore" : "File History", cp_bk.result, cp_bk.ok ? NOTIF_INFO : NOTIF_WARNING, 6000);
        cp_fh_auto = 0;
        cp_bk.finished = 0;
        desktop_invalidate();
    }
    static uint64_t last_check;
    uint64_t now = g_kstate.uptime_ticks;
    if (now - last_check < 6000) return;        /* once a minute */
    last_check = now;
    if (!setting_get_int("fh_on", 0) || cp_bk.running || !ui_shell_is_desktop()) return;
    int f = setting_get_int("fh_freq", 0), k = setting_get_int("fh_keep", 1);
    if (f < 0 || f > 3) f = 0;
    if (k < 0 || k > 3) k = 1;
    int64_t last = setting_get_int("fh_last", 0), t = sys_unix_time();
    if (last && t - last < (int64_t)FREQ_MIN[f] * 60) return;
    drive_info_t d[8];
    int n = cp_bk_drives(d, 8), cur = cp_bk_drive_index(d, n);
    if (cur < 0) return;                        /* no drive plugged in: try again later */
    if (cp_bk_start(d[cur].mount, 0, NULL, KEEP_N[k]) == 0) cp_fh_auto = 1;
}

/* Find an item by name, search words or its Windows .cpl name. */
static int cp_find_item(const char *q)
{
    static const struct { const char *cpl; int item; } cpl[] = {
        { "appwiz.cpl", I_PROGRAMS }, { "ncpa.cpl", I_NETCONN }, { "main.cpl", I_MOUSE }, { "mmsys.cpl", I_SOUND },
        { "timedate.cpl", I_DATETIME }, { "intl.cpl", I_REGION }, { "firewall.cpl", I_FIREWALL }, { "powercfg.cpl", I_POWER },
        { "sysdm.cpl", I_SYSTEM }, { "desk.cpl", I_DISPLAY }, { "inetcpl.cpl", I_INTERNET }, { "access.cpl", I_EASE },
        { "hdwwiz.cpl", I_DEVMGR }, { "devmgmt.msc", I_DEVMGR }, { "nusrmgr.cpl", I_ACCOUNTS }, { "userpasswords", I_ACCOUNTS },
        { "printers", I_DEVICES }, { "admintools", I_ADMIN }, { "keymgr.cpl", I_CREDS }, { "eventvwr", I_EVENTS },
        { "eventvwr.msc", I_EVENTS }, { "keyboard", I_KEYBOARD }, { "fonts", I_FONTS }, { "folders", I_EXPLORER },
        { "wscui.cpl", I_SECURITY }, { "rstrui", I_RECOVERY }, { "sdclt", I_BACKUP }, { "mblctr", I_MOBILITY },
        { "keymap", I_KEYBOARD }, { "network", I_NETCENTER },
    };
    for (size_t i = 0; i < sizeof(cpl) / sizeof(cpl[0]); i++) if (!strcasecmp_s(q, cpl[i].cpl)) return cpl[i].item;
    for (int i = 0; i < I_COUNT; i++) if (!strcasecmp_s(q, cp_items[i].name)) return i;
    for (int i = 0; i < I_COUNT; i++) if (cp_lower_has(cp_items[i].name, q)) return i;
    for (int i = 0; i < I_COUNT; i++) if (cp_item_matches(i, q)) return i;
    return -1;
}

const char *control_panel_item_name(int i) { return i >= 0 && i < I_COUNT ? cp_items[i].name : NULL; }
const char *control_panel_item_desc(int i) { return i >= 0 && i < I_COUNT ? cp_items[i].desc : NULL; }

/* Open the Control Panel (what empty) or one of its items. 0, or -1 if
 * nothing is called that. */
int control_panel_show(const char *what)
{
    int item = -1;
    if (what && what[0] && strcasecmp_s(what, "home") && strcasecmp_s(what, "control panel")) {
        item = cp_find_item(what);
        if (item < 0) return -1;
        if (cp_items[item].app) { cp_launch(cp_items[item].app); return 0; }
    }
    int idx = desktop_app_find("Control Panel");
    if (idx < 0) return -1;
    wm_window_t *w = desktop_app_launch_new(idx);
    if (!w) return -1;
    wm_set_focused(w);
    cp_bind(w);
    if (item >= 0) cp_open_item(item, NULL);
    else cp_go(V_HOME, -1, -1);
    desktop_invalidate();
    return 0;
}

/* ==========================================================================
 * Shared with Settings (apps/settings.c): the time zones and File History's
 * backup engine, so both apps show and do the same thing.
 * ========================================================================== */
int control_panel_zone_count(void) { return CP_NZONES; }

const char *control_panel_zone(int i, int32_t *off)
{
    if (i < 0 || i >= CP_NZONES) return NULL;
    if (off) *off = cp_zones[i].off;
    return cp_zones[i].name;
}

const char *control_panel_backup_folder(int i)
{
    return i >= 0 && i < (int)(sizeof(cp_bk_src) / sizeof(cp_bk_src[0])) ? cp_bk_src[i].label : NULL;
}

/* The drive backups go to: 1 (name filled in), or 0 when none is plugged in. */
int control_panel_backup_drive(char *name, size_t n)
{
    drive_info_t d[8];
    int nd = cp_bk_drives(d, 8), cur = cp_bk_drive_index(d, nd);
    if (cur < 0) { if (n) name[0] = 0; return 0; }
    snprintf(name, n, "%s (%s)", d[cur].name, d[cur].mount);
    return 1;
}

/* Back up now, to File History's drive. 0 started, -1 (msg says why). */
int control_panel_backup_now(char *msg, size_t n)
{
    drive_info_t d[8];
    int nd = cp_bk_drives(d, 8), cur = cp_bk_drive_index(d, nd);
    if (cp_bk.running) { snprintf(msg, n, "A backup is already running."); return -1; }
    if (cur < 0) { snprintf(msg, n, "Plug in a USB drive (or another writable drive) to back up to."); return -1; }
    int k = setting_get_int("fh_keep", 1);
    if (k < 0 || k > 3) k = 1;
    if (cp_bk_start(d[cur].mount, 0, NULL, KEEP_N[k]) != 0) { snprintf(msg, n, "The backup could not start."); return -1; }
    cp_fh_auto = 1;                             /* its result is shown as a notification */
    snprintf(msg, n, "Backing up to %s...", d[cur].name);
    return 0;
}

/* 1 while a backup or restore runs (what it is doing in phase); 0 when idle
 * (phase: the last result, "" if none this session). */
int control_panel_backup_state(char *phase, size_t n)
{
    snprintf(phase, n, "%s", cp_bk.running ? cp_bk.phase : cp_bk.result);
    return cp_bk.running ? 1 : 0;
}

#undef CP_CONFIRM
#undef CP_VERIFY
#undef cp
