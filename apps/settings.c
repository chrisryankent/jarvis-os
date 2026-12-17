/*
 * =============================================================================
 * Kryzen OS — Settings (apps/settings.c)
 * Language: C17
 *
 * Laid out the way Windows 11 Settings is, after Microsoft's "Guidelines for
 * app settings", the Windows Community Toolkit's SettingsCard and the Windows
 * 11 Settings app itself (GNOME Settings and macOS System Settings compared):
 *
 *   - a navigation pane: the account, "Find a setting", then the categories
 *     with coloured icons; a back button walks back through the pages seen;
 *   - a category page is a list of cards leading to its pages; a page is a
 *     list of setting cards (icon, name, one-line description, and its
 *     control: switch, drop-down list, slider, text box or button) under
 *     headings, no wider than 1000 px;
 *   - the title is a breadcrumb ("System > Display"); the parents are links;
 *   - Home: this PC, recommended settings (the pages used most lately),
 *     focus, personalisation, storage, devices and the account at a glance;
 *   - search goes through every setting on every page, then opens the page
 *     at that setting and makes it flash.
 *
 * Every control changes something real, through prefs_set() wherever the
 * setting has a name, so the Terminal's "set" and the AI change the same
 * thing. What Kryzen OS cannot do yet is not offered as a switch.
 *
 * The AI's page (named after the AI) is where the AI is switched on. It is
 * off for a new account: the OS runs on its own until the user gives an AI
 * control, names it, and picks its voice.
 *
 * Settings also keeps three things running with its window closed
 * (settings_tick): focus sessions, the do-not-disturb schedule and Storage
 * Sense.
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
/* apps/control_panel.c (later in the unity build) */
int  control_panel_show(const char *what);
int  control_panel_zone_count(void);
const char *control_panel_zone(int i, int32_t *off);
const char *control_panel_backup_folder(int i);
int  control_panel_backup_drive(char *name, size_t n);
int  control_panel_backup_now(char *msg, size_t n);
int  control_panel_backup_state(char *phase, size_t n);
void settings_tick(void);
int  settings_color_filter_toggle(void);

/* ==========================================================================
 * Pages
 * ========================================================================== */
enum {
    SP_HOME,
    SP_SYSTEM, SP_DISPLAY, SP_SOUND, SP_NOTIFY, SP_FOCUS, SP_POWER, SP_STORAGE, SP_SENSE, SP_MULTITASK,
    SP_CLIPBOARD, SP_DEVELOPER, SP_RECOVERY, SP_ABOUT,
    SP_DEVICES, SP_ALLDEV, SP_PRINTERS, SP_MOUSE, SP_AUTOPLAY,
    SP_NETWORK, SP_ETHERNET, SP_PROXY, SP_ADVNET,
    SP_PERSONAL, SP_BACKGROUND, SP_COLORS, SP_THEMES, SP_TASKBAR,
    SP_APPS, SP_INSTALLED, SP_DEFAULTS, SP_STARTUP, SP_FEATURES,
    SP_AI,
    SP_ACCOUNTS, SP_YOURINFO, SP_SIGNIN, SP_USERS, SP_BACKUP,
    SP_TIME, SP_DATETIME, SP_REGION, SP_TYPING, SP_SPEECH,
    SP_ACCESS, SP_VISUAL, SP_FILTERS, SP_CONTRAST, SP_NARRATOR, SP_ACCKEYS, SP_ACCMOUSE,
    SP_PRIVACY, SP_SECURITY, SP_FIREWALL, SP_MIC, SP_ACTIVITY,
    SP_UPDATE, SP_LOCATION,
    SP_COUNT
};

/* line icons, drawn in a 48 x 48 grid (st_icon) */
enum {
    SI_NONE, SI_HOME, SI_SYSTEM, SI_BT, SI_GLOBE, SI_BRUSH, SI_APPS, SI_AI, SI_USER, SI_CLOCK, SI_ACCESS, SI_SHIELD,
    SI_UPDATE, SI_SOUND, SI_BELL, SI_FOCUS, SI_POWER, SI_DISK, SI_BROOM, SI_WINDOWS, SI_CLIP, SI_CODE, SI_RESTORE,
    SI_INFO, SI_DEVICES, SI_PRINTER, SI_MOUSE, SI_PLAY, SI_PLUG, SI_NODES, SI_IMAGE, SI_PALETTE, SI_TASKBAR,
    SI_LIST, SI_CHECKBOX, SI_BOLT, SI_PUZZLE, SI_KEY, SI_PEOPLE, SI_BACKUP, SI_KEYBOARD, SI_MIC, SI_EYE, SI_FILTER,
    SI_CONTRAST, SI_SPEECH, SI_LOCK, SI_WALL, SI_HISTORY, SI_WRENCH, SI_EXTERNAL, SI_SUN, SI_MOON, SI_PLANE, SI_TRASH,
    SI_FOLDER, SI_SEARCH, SI_DOC, SI_MUSIC, SI_VIDEO, SI_DOWNLOAD, SI_TERMINAL, SI_CHEVRON, SI_CHEVDOWN, SI_BACK,
    SI_CLOSE, SI_CHECK, SI_WARN, SI_LANGUAGE, SI_USB, SI_RESTART,
};

typedef struct {
    const char *key;            /* settings_show_page() and "Recommended settings" */
    const char *title, *desc;
    const char *words;          /* other words search should find it by */
    int parent;                 /* the page it is under; -1: a category */
    int icon;
    uint32_t color;             /* categories: the navigation icon's colour */
} st_page_t;

static const st_page_t st_pages[SP_COUNT] = {
    [SP_HOME]      = { "home", "Home", "This PC at a glance", "start overview recommended", -1, SI_HOME, 0x003B82F6 },
    [SP_SYSTEM]    = { "system", "System", "Display, sound, notifications, power, storage", "computer pc", -1, SI_SYSTEM, 0x002F80ED },
    [SP_DISPLAY]   = { "display", "Display", "Brightness, night light, resolution", "screen monitor resolution brightness night light scale", SP_SYSTEM, SI_SYSTEM, 0 },
    [SP_SOUND]     = { "sound", "Sound", "Volume, output and input devices", "audio volume speaker speakers mute microphone input output", SP_SYSTEM, SI_SOUND, 0 },
    [SP_NOTIFY]    = { "notifications", "Notifications", "Do not disturb, pop-ups, reading them aloud", "alerts toasts do not disturb dnd quiet hours presentation", SP_SYSTEM, SI_BELL, 0 },
    [SP_FOCUS]     = { "focus", "Focus", "Focus sessions, without distractions", "focus session timer concentrate pomodoro", SP_SYSTEM, SI_FOCUS, 0 },
    [SP_POWER]     = { "power", "Power", "Power mode, screen and lock timeouts", "power plan sleep screen off lock timeout shutdown restart presentation", SP_SYSTEM, SI_POWER, 0 },
    [SP_STORAGE]   = { "storage", "Storage", "What uses the disk, clean up, Storage Sense", "disk space drive free clean up temporary files recycle bin", SP_SYSTEM, SI_DISK, 0 },
    [SP_SENSE]     = { "storage sense", "Storage Sense", "Free up space automatically", "storage sense automatic cleanup clean recycle bin downloads temporary", SP_STORAGE, SI_BROOM, 0 },
    [SP_MULTITASK] = { "multitasking", "Multitasking", "Snap windows", "snap windows drag edge half maximise maximize", SP_SYSTEM, SI_WINDOWS, 0 },
    [SP_CLIPBOARD] = { "clipboard", "Clipboard", "What is copied; clear it", "copy paste clipboard", SP_SYSTEM, SI_CLIP, 0 },
    [SP_DEVELOPER] = { "developers", "For developers", "Windows and Linux layers, developer tools", "developer windows nt linux debian terminal registry host environment variables", SP_SYSTEM, SI_CODE, 0 },
    [SP_RECOVERY]  = { "recovery", "Recovery", "Reset this PC, troubleshoot, restart", "reset recovery restore factory reinstall troubleshoot", SP_SYSTEM, SI_RESTORE, 0 },
    [SP_ABOUT]     = { "about", "About", "Device specifications, rename this PC", "about pc name rename processor memory ram version specifications", SP_SYSTEM, SI_INFO, 0 },

    [SP_DEVICES]   = { "bluetooth", "Bluetooth & devices", "Bluetooth, printers, mouse, USB", "devices", -1, SI_BT, 0x000EA5E9 },
    [SP_ALLDEV]    = { "devices", "Devices", "Everything connected to this PC", "device manager hardware usb pci drivers", SP_DEVICES, SI_DEVICES, 0 },
    [SP_PRINTERS]  = { "printers", "Printers & scanners", "Printers plugged into this PC", "printer print test page scanner", SP_DEVICES, SI_PRINTER, 0 },
    [SP_MOUSE]     = { "mouse", "Mouse", "Buttons, pointer speed, scrolling", "mouse pointer cursor speed buttons left handed scroll wheel double click", SP_DEVICES, SI_MOUSE, 0 },
    [SP_AUTOPLAY]  = { "autoplay", "AutoPlay & USB", "What happens when a drive is plugged in", "autoplay usb drive stick removable", SP_DEVICES, SI_PLAY, 0 },

    [SP_NETWORK]   = { "network", "Network & internet", "Ethernet, proxy, airplane mode", "internet online", -1, SI_GLOBE, 0x000891B2 },
    [SP_ETHERNET]  = { "ethernet", "Ethernet", "IP address, DNS, properties", "ethernet ip address dns dhcp static gateway mask cable lan", SP_NETWORK, SI_PLUG, 0 },
    [SP_PROXY]     = { "proxy", "Proxy", "A proxy server for programs", "proxy http https server", SP_NETWORK, SI_GLOBE, 0 },
    [SP_ADVNET]    = { "advanced network", "Advanced network settings", "Adapters, data usage, network reset", "adapter data usage network reset hardware properties mac", SP_NETWORK, SI_NODES, 0 },

    [SP_PERSONAL]  = { "personalization", "Personalization", "Background, colours, themes, taskbar", "personalise personalize customise customize look", -1, SI_BRUSH, 0x00F97316 },
    [SP_BACKGROUND]= { "background", "Background", "Wallpaper picture, colour, or a built-in one", "wallpaper background picture image solid colour color desktop", SP_PERSONAL, SI_IMAGE, 0 },
    [SP_COLORS]    = { "colors", "Colours", "Dark or light, accent colour, transparency", "colours colors dark mode light mode accent transparency theme", SP_PERSONAL, SI_PALETTE, 0 },
    [SP_THEMES]    = { "themes", "Themes", "Background, colours and accent together", "theme themes look", SP_PERSONAL, SI_BRUSH, 0 },
    [SP_TASKBAR]   = { "taskbar", "Taskbar", "Alignment, clock, desktop icons", "taskbar clock seconds alignment centre center left desktop icons", SP_PERSONAL, SI_TASKBAR, 0 },

    [SP_APPS]      = { "apps", "Apps", "Installed apps, default apps, startup", "programs software", -1, SI_APPS, 0x007C3AED },
    [SP_INSTALLED] = { "installed apps", "Installed apps", "Every app on this PC; uninstall", "uninstall remove programs packages debian linux windows installed apps features", SP_APPS, SI_LIST, 0 },
    [SP_DEFAULTS]  = { "default apps", "Default apps", "Which app opens each kind of file", "default apps file types associations open with", SP_APPS, SI_CHECKBOX, 0 },
    [SP_STARTUP]   = { "startup", "Startup", "Apps that open when you sign in", "startup autostart sign in launch", SP_APPS, SI_BOLT, 0 },
    [SP_FEATURES]  = { "optional features", "Optional features", "Linux, Windows programs, Tor Browser", "optional features wine windows programs linux layer tor browser install", SP_APPS, SI_PUZZLE, 0 },

    [SP_AI]        = { "ai", "AI", "The AI that runs this PC", "assistant ai voice model online ollama jarvis", -1, SI_AI, 0x008B5CF6 },

    [SP_ACCOUNTS]  = { "accounts", "Accounts", "Your info, sign-in, other users, backup", "account user", -1, SI_USER, 0x0010B981 },
    [SP_YOURINFO]  = { "your info", "Your info", "Your name and account type", "name account info", SP_ACCOUNTS, SI_USER, 0 },
    [SP_SIGNIN]    = { "sign-in options", "Sign-in options", "Password, PIN, voice, lock", "password pin sign in sign-in passphrase voice lock security", SP_ACCOUNTS, SI_KEY, 0 },
    [SP_USERS]     = { "other users", "Other users", "Add and manage the people who use this PC", "users family other people add user administrator", SP_ACCOUNTS, SI_PEOPLE, 0 },
    [SP_BACKUP]    = { "backup", "Backup", "Copy your files to a drive", "backup back up file history copy restore", SP_ACCOUNTS, SI_BACKUP, 0 },

    [SP_TIME]      = { "time", "Time & language", "Date, time zone, region, typing", "clock date language", -1, SI_CLOCK, 0x000D9488 },
    [SP_DATETIME]  = { "date & time", "Date & time", "Time zone, internet time, the clock", "date time zone timezone clock sync internet time ntp 24 hour", SP_TIME, SI_CLOCK, 0 },
    [SP_REGION]    = { "language & region", "Language & region", "Date formats, first day of the week", "language region format date format week monday country", SP_TIME, SI_LANGUAGE, 0 },
    [SP_TYPING]    = { "typing", "Typing", "Keyboard layout, key repeat, key mapping", "keyboard layout typing key repeat delay rate remap mapping", SP_TIME, SI_KEYBOARD, 0 },
    [SP_SPEECH]    = { "speech", "Speech", "Voice commands and the AI's voice", "speech voice microphone dictation", SP_TIME, SI_MIC, 0 },

    [SP_ACCESS]    = { "accessibility", "Accessibility", "Colour filters, contrast, narrator, keyboard", "ease of access", -1, SI_ACCESS, 0x002563EB },
    [SP_VISUAL]    = { "visual effects", "Visual effects", "Transparency, how long notifications stay", "visual effects transparency animation notifications dismiss", SP_ACCESS, SI_EYE, 0 },
    [SP_FILTERS]   = { "color filters", "Colour filters", "Grey scale, inverted, colour blindness filters", "colour filters color filters grayscale greyscale invert inverted colour blind color blind deuteranopia protanopia tritanopia", SP_ACCESS, SI_FILTER, 0 },
    [SP_CONTRAST]  = { "contrast themes", "Contrast themes", "High contrast colours", "high contrast contrast themes", SP_ACCESS, SI_CONTRAST, 0 },
    [SP_NARRATOR]  = { "narrator", "Narrator", "Read notifications aloud", "narrator read aloud screen reader speak", SP_ACCESS, SI_SPEECH, 0 },
    [SP_ACCKEYS]   = { "keyboard", "Keyboard", "Every keyboard shortcut, key repeat", "keyboard shortcuts hotkeys keys", SP_ACCESS, SI_KEYBOARD, 0 },
    [SP_ACCMOUSE]  = { "mouse pointer", "Mouse", "Pointer speed, buttons, double-click", "mouse pointer", SP_ACCESS, SI_MOUSE, 0 },

    [SP_PRIVACY]   = { "privacy", "Privacy & security", "Security, firewall, permissions", "privacy security", -1, SI_SHIELD, 0x0064748B },
    [SP_SECURITY]  = { "security", "Security", "Protection status of this PC", "security threat protection encryption disk check", SP_PRIVACY, SI_SHIELD, 0 },
    [SP_FIREWALL]  = { "firewall", "Firewall & network protection", "Turn the firewall on or off; ping", "firewall network protection ping block rules", SP_PRIVACY, SI_WALL, 0 },
    [SP_MIC]       = { "microphone", "Microphone", "What may use the microphone", "microphone mic voice permission", SP_PRIVACY, SI_MIC, 0 },
    [SP_LOCATION]  = { "location", "Location", "Location services and sharing", "location gps coordinates map share privacy", SP_PRIVACY, SI_GLOBE, 0 },
    [SP_ACTIVITY]  = { "activity history", "Activity history", "What the AI remembered and did", "activity history memory record ai actions", SP_PRIVACY, SI_HISTORY, 0 },

    [SP_UPDATE]    = { "software & updates", "Software & updates", "Updates, software sources, packages", "update updates upgrade apt dpkg repositories sources debian packages windows update", -1, SI_UPDATE, 0x000EA5E9 },
};

/* the navigation pane, top to bottom */
static const int st_nav[] = { SP_HOME, SP_SYSTEM, SP_DEVICES, SP_NETWORK, SP_PERSONAL, SP_APPS, SP_AI, SP_ACCOUNTS,
                              SP_TIME, SP_ACCESS, SP_PRIVACY, SP_UPDATE };
#define ST_NNAV ((int)(sizeof(st_nav) / sizeof(st_nav[0])))

static const char *st_title(int p) { return p == SP_AI ? assistant_name() : st_pages[p].title; }

static int st_category(int p)
{
    for (int guard = 0; guard < 4 && p >= 0 && st_pages[p].parent >= 0; guard++) p = st_pages[p].parent;
    return p < 0 ? SP_HOME : p;
}

/* ==========================================================================
 * Rows: a page is built as a list of rows each time it is drawn
 * ========================================================================== */
enum {
    SR_HEAD, SR_NOTE, SR_INFO, SR_TOGGLE, SR_CHOICE, SR_SLIDER, SR_FIELD, SR_BUTTON, SR_LINK, SR_BAR, SR_WALLS,
    SR_SWATCH, SR_THEMES, SR_HERO, SR_PREVIEW, SR_TEXTAREA, SR_RADIO,
};
enum { HERO_PC, HERO_NET, HERO_USER, HERO_LOOK, HERO_CLOCK, HERO_FOCUS };

typedef struct {
    int type, id, value, lo, hi;
    int enabled, danger, primary, masked, external, icon;
    uint32_t color;
    const uint32_t *colors;                 /* SR_SWATCH */
    char label[80], text[176], btn[32];
    char val[128];                          /* SR_FIELD: what is in the box before it is edited */
    const char *const *opts;                /* SR_CHOICE / SR_SWATCH: what is shown */
    const char *const *vals;                /* SR_CHOICE: the prefs_set value of each */
    int nopts;
    int y, h;                               /* layout, in content coordinates */
} st_row_t;

#define ST_MAX_ROWS 240
static st_row_t st_rows[ST_MAX_ROWS];       /* one page at a time: rebuilt for each draw and event */
static int st_nrows;
static int st_searching;                    /* building pages to search them: skip long lists */

/* ==========================================================================
 * Actions (row ids)
 * ========================================================================== */
#define SA_GO(p)   (1 + (p))                /* open a page */
#define SA_PREF0   100                      /* + PF_*: prefs_set() */
#define SA_PF(k)   (SA_PREF0 + (k))
enum {
    SA_PLAIN = 200,
    SA_DARK_TOGGLE, SA_HC, SA_SOLID, SA_PICTURE, SA_DEVICE_NAME, SA_COPY_SPECS, SA_COPY_NET, SA_EMPTY_TRASH, SA_CLEAN_TEMP,
    SA_SENSE_ON, SA_SENSE_FREQ, SA_SENSE_TEMP, SA_SENSE_TRASH, SA_SENSE_DL, SA_SENSE_RUN, SA_SCAN, SA_OPEN_DISKS,
    SA_OPEN_FOLDER, SA_CLEAR_CLIP, SA_HOST_NT, SA_HOST_LINUX, SA_OPEN_REGEDIT, SA_OPEN_ENV, SA_OPEN_TERMINAL,
    SA_RESET1, SA_RESET2, SA_RESET3, SA_RESTART, SA_SHUTDOWN, SA_LOCK_NOW, SA_SIGN_OUT, SA_TROUBLESHOOT,
    SA_PRESENTATION, SA_SOUND_TEST, SA_SOUND_CARD, SA_DND_SCHED, SA_DND_FROM, SA_DND_TO, SA_NOTIFY_TEST,
    SA_FOCUS_LEN, SA_FOCUS_START, SA_FOCUS_STOP, SA_FOCUS_DND, SA_FOCUS_SOUND, SA_FOCUS_ADD5,
    SA_BT_SCAN, SA_OPEN_CAMERA, SA_OPEN_DEVMGR, SA_PRINT_TEST, SA_MOUSE_CP, SA_RENEW, SA_IP_MODE, SA_IP_ADDR, SA_IP_MASK, SA_IP_GW,
    SA_DNS_MODE, SA_DNS_ADDR, SA_IP_SAVE, SA_PX_ON, SA_PX_ADDR, SA_PX_BYPASS, SA_PX_SAVE, SA_ADAPTER, SA_NET_RESET,
    SA_NET_TEST, SA_OPEN_FW, SA_FW_ON, SA_FW_PING, SA_THEME_CUSTOM,
    SA_APP_FILTER, SA_APP_SORT, SA_APP_MORE, SA_APT_RELOAD, SA_ASSOC_ADD, SA_LAYERS_INSTALL, SA_WIN_INSTALL,
    SA_TOR_INSTALL, SA_TOR_OPEN, SA_OPEN_STORE,
    SA_NAME, SA_PASSWORD, SA_PASSWORD_DEL, SA_PIN, SA_PIN_DEL, SA_VOICE, SA_VOICE_DEL, SA_USER_ADD,
    SA_FH_ON, SA_FH_FREQ, SA_FH_KEEP, SA_BACKUP_NOW, SA_BACKUP_MORE,
    SA_TZ, SA_TIME_AUTO, SA_TIME_SYNC, SA_SET_DATE, SA_SET_TIME, SA_KEYMAP, SA_TYPE_TEST, SA_HEAR_NARRATOR,
    SA_SHORTCUT_CF, SA_CHECK_DISK, SA_FONTS, SA_OPEN_SECURITY, SA_OPEN_PHOTOS,
    SA_AI_ON, SA_AI_NAME, SA_AI_VOICE, SA_AI_PREVIEW, SA_AI_STARTUP, SA_AI_ASK, SA_AI_WEB, SA_AI_MEM, SA_AI_MEM_CLEAR,
    SA_AI_ACT_CLEAR, SA_AI_LOCAL, SA_AI_LURL, SA_AI_LMODEL, SA_AI_ONLINE, SA_AI_PROVIDER, SA_AI_OMODEL,
    SA_AI_OKEY, SA_AI_OSPEECH, SA_CLEAR_HISTORY, SA_VOICE_IN, SA_VOICE_VOL,
    SA_LOCATION_TOGGLE, SA_LOCATION_FIND, SA_LOCATION_COPY,
    SA_APT_ADD, SA_APT_UPDATE, SA_APT_UPGRADE, SA_DPKG_CONFIGURE, SA_DPKG_SLIM, SA_APT_KEEP,
    SA_HOME_FOCUS0 = 600,       /* + minutes index: start a focus session from Home */
    SA_RESULT0 = 700,           /* + search result */
    SA_STARTUP0 = 800,          /* + app index */
    SA_USER_ROLE0 = 900,        /* + user index */
    SA_USER_DEL0 = 920,
    SA_USER_PASS0 = 940,
    SA_APT_SRC0 = 1000,         /* + APT_SRC_* bit number */
    SA_APT_DEL0 = 1020,         /* + added repository */
    SA_PKG_DEL0 = 1100,         /* + Kryzen package */
    SA_LX_OPEN0 = 1200,         /* + Linux app */
    SA_LX_DEL0 = 1600,
    SA_WIN_OPEN0 = 2000,        /* + Windows program */
    SA_ASSOC0 = 2100,           /* + file type */
    SA_THEME0 = 2200,           /* + theme */
    SA_WALL0 = 2240,            /* + wallpaper style */
    SA_ACCENT0 = 2260,          /* + accent */
    SA_COLOR0 = 2280,           /* + solid colour */
    SA_CF0 = 2300,              /* + colour filter */
    SA_STORAGE0 = 2320,         /* + storage category */
    SA_RECENT0 = 2340,          /* + recommended page */
    SA_PIN0 = 2400,             /* + app index: pinned to the taskbar */
    SA_DEB_DEL0 = 10000,        /* + Debian package */
};

/* Settings changed through prefs_set(): SA_PF(k), the name here. */
static const char *const st_pref_names[] = {
    "brightness", "night_light", "night_light_strength", "night_light_auto", "resolution", "screen_off_min",
    "wallpaper_fit", "transparency", "taskbar_align", "desktop_icons", "clock_seconds", "clock_24h", "scroll_lines",
    "mute", "volume", "voice_volume", "mouse_speed", "mouse_swap", "double_click_ms", "key_repeat_delay",
    "key_repeat_rate", "kbd_layout", "date_format", "week_starts_monday", "power_plan", "dnd", "lock_after_min",
    "airplane", "narrator", "autoplay", "color_filter", "color_filter_type", "notify_seconds", "snap_windows", "theme",
    "bloom_color", "ai_voice", "ai_web",
};
enum {
    PF_BRIGHT, PF_NIGHT, PF_NIGHT_STR, PF_NIGHT_AUTO, PF_RES, PF_SCREEN_OFF, PF_FIT, PF_TRANSP, PF_ALIGN, PF_ICONS,
    PF_SECONDS, PF_CLOCK24, PF_SCROLL, PF_MUTE, PF_VOLUME, PF_VOICEVOL, PF_MSPEED, PF_MSWAP, PF_DBL, PF_KDELAY,
    PF_KRATE, PF_KLAYOUT, PF_DATEFMT, PF_WEEKMON, PF_PLAN, PF_DND, PF_LOCK, PF_AIRPLANE, PF_NARRATOR, PF_AUTOPLAY,
    PF_CFILTER, PF_CFTYPE, PF_NOTIFYSEC, PF_SNAP, PF_THEME, PF_BLOOM, PF_AIVOICE, PF_AIWEB, PF_COUNT
};
_Static_assert(sizeof(st_pref_names) / sizeof(st_pref_names[0]) == PF_COUNT, "st_pref_names and PF_* differ");

/* ==========================================================================
 * Per-window state (Settings can be open in several windows)
 * ========================================================================== */
enum {
    HK_NONE, HK_NAV, HK_BACK, HK_SEARCH, HK_SEARCH_CLEAR, HK_ACT, HK_COMBO, HK_DROPITEM, HK_SLIDER, HK_FIELD, HK_SAVE,
    HK_DLG_OK, HK_DLG_CANCEL, HK_SCROLLBAR, HK_MSG_CLOSE, HK_BLOCK, HK_USER,
};
typedef struct { int16_t x, y, w, h; uint8_t kind; int a, b; } st_hit_t;
#define ST_MAX_HITS 320
#define ST_MAX_RES  48

typedef struct {
    wm_window_t *window;
    int page, scroll, content_h, view_h, nav_scroll;
    int hist[16], hist_scroll[16], nhist;
    /* search */
    char query[48]; int qlen, search_focus;
    struct { int page; char label[64]; } res[ST_MAX_RES]; int nres;
    /* a text box being typed in (its row id), and what is typed */
    int edit_id; char edit[256]; int edit_len;
    /* an open drop-down list (its row id) */
    int drop_id, drop_scroll;
    /* a slider being dragged */
    int drag_id, drag_x, drag_w, drag_lo, drag_hi, drag_val;
    /* after a search: scroll to this setting and make it flash */
    char seek[80]; char flash[80]; uint64_t flash_until;
    /* the dialog (confirm, or confirm with a password) */
    int verified;
    int dlg_open, dlg_action, dlg_value, dlg_mode;    /* mode: ST_DLG_* */
    char dlg_title[64], dlg_body[220], dlg_btn[24], dlg_buf[64], dlg_err[96]; int dlg_len;
    /* the message bar */
    char message[160]; uint32_t message_color; int message_ok; uint64_t message_tick;
    /* pointer, hit areas of the last frame */
    int mx, my, hover_hit;
    st_hit_t hits[ST_MAX_HITS]; int nhits;
    /* forms that are filled in before Save */
    int net_loaded, ip_static, dns_manual; char ip[20], mask[20], gw[20], dns[20];
    int px_loaded, px_on; char px_addr[96], px_bypass[128];
    char app_filter[40]; int app_shown, app_sort;
} settings_state_t;
enum { ST_DLG_CONFIRM, ST_DLG_SELF, ST_DLG_ADMIN, ST_DLG_ERASE };

#define SETTINGS_WINDOW_MAX 8
static settings_state_t sg_slots[SETTINGS_WINDOW_MAX];
static settings_state_t *sg_current = &sg_slots[0];
#define sg (*sg_current)

static void settings_bind_window(wm_window_t *win)
{
    if (win && win->user_data) sg_current = (settings_state_t *)win->user_data;
}

void settings_window_closed(wm_window_t *win)
{
    if (!win || !win->user_data) return;
    settings_state_t *state = (settings_state_t *)win->user_data;
    memset(state, 0, sizeof(*state));
    win->user_data = NULL;
    sg_current = &sg_slots[0];
}

static settings_state_t *settings_slot_alloc(void)
{
    for (int i = 0; i < SETTINGS_WINDOW_MAX; i++)
        if (!sg_slots[i].window) return &sg_slots[i];
    return NULL;
}

/* ==========================================================================
 * Small helpers
 * ========================================================================== */
static int st_lower_has(const char *hay, const char *needle)
{
    if (!needle || !*needle) return 1;
    if (!hay) return 0;
    for (; *hay; hay++) {
        const char *h = hay, *n = needle;
        while (*h && *n) {
            char a = (*h >= 'A' && *h <= 'Z') ? (char)(*h + 32) : *h;
            char b = (*n >= 'A' && *n <= 'Z') ? (char)(*n + 32) : *n;
            if (a != b) break;
            h++; n++;
        }
        if (!*n) return 1;
    }
    return 0;
}

static int st_atoi(const char *s, int *pos)
{
    int i = pos ? *pos : 0, v = 0, any = 0, neg = 0;
    if (s[i] == '-') { neg = 1; i++; }
    while (s[i] >= '0' && s[i] <= '9') { v = v * 10 + (s[i++] - '0'); any = 1; }
    if (pos) *pos = i;
    return any ? (neg ? -v : v) : -1;
}

static void st_fmt_size(uint64_t b, char *o, size_t n)
{
    if (b >= (1ULL << 30)) snprintf(o, n, "%u.%u GB", (unsigned)(b >> 30), (unsigned)(((b & 0x3FFFFFFF) * 10) >> 30));
    else if (b >= (1ULL << 20)) snprintf(o, n, "%u MB", (unsigned)(b >> 20));
    else if (b) snprintf(o, n, "%u KB", (unsigned)((b + 1023) >> 10));
    else snprintf(o, n, "0 KB");
}

static void st_fmt_ago(int64_t when, char *o, size_t n)
{
    int64_t d = sys_unix_time() - when;
    if (!when) snprintf(o, n, "never");
    else if (d < 60) snprintf(o, n, "just now");
    else if (d < 3600) snprintf(o, n, "%d min ago", (int)(d / 60));
    else if (d < 86400) snprintf(o, n, "%d h ago", (int)(d / 3600));
    else snprintf(o, n, "%d days ago", (int)(d / 86400));
}

static int st_has_device(const char *type, const char *name_part)
{
    static dev_info_t d[48];
    int n = devmgr_list(d, 48);
    for (int i = 0; i < n; i++)
        if ((!type || !strcmp(d[i].type, type)) && (!name_part || strstr(d[i].name, name_part))) return 1;
    return 0;
}

static void st_say(int ok, const char *fmt, ...) __attribute__((format(printf, 2, 3)));
static void st_say(int ok, const char *fmt, ...)
{
    __builtin_va_list ap;
    __builtin_va_start(ap, fmt);
    vsnprintf(sg.message, sizeof(sg.message), fmt, ap);
    __builtin_va_end(ap);
    sg.message_ok = ok;
    sg.message_color = ok ? T(OK) : T(DANGER);
    sg.message_tick = g_kstate.uptime_ticks;
}

static int st_admin_only(const char *what)
{
    if (user_is_admin()) return 0;
    st_say(0, "Only an administrator can %s.", what);
    return 1;
}

static int st_any_admin_sign_in(void)
{
    for (int i = 0; i < user_count(); i++) {
        user_info_t u;
        if (user_info(i, &u) == 0 && u.admin && (u.has_password || u.has_pin)) return 1;
    }
    return 0;
}

static void st_open_app(const char *name)
{
    int a = desktop_app_find(name);
    if (a >= 0) desktop_app_launch_new(a);
}

/* ==========================================================================
 * Icons
 * ========================================================================== */
static void st_poly(const ic_t *c, const int *p, int n, uint32_t col)
{
    for (int i = 0; i + 1 < n; i++) gl_line(c, p[2 * i], p[2 * i + 1], p[2 * i + 2], p[2 * i + 3], col);
}
static void st_rect(const ic_t *c, int x0, int y0, int x1, int y1, uint32_t col)
{
    gl_line(c, x0, y0, x1, y0, col); gl_line(c, x1, y0, x1, y1, col);
    gl_line(c, x1, y1, x0, y1, col); gl_line(c, x0, y1, x0, y0, col);
}
static void st_dot(const ic_t *c, int gx, int gy, int r48, uint32_t col)
{
    int r = c->size * r48 / 48;
    fb_fill_circle(c->x + c->size * gx / 48, c->y + c->size * gy / 48, r < 1 ? 1 : r, col);
}

static void st_icon(int si, int x, int y, int size, uint32_t col, uint32_t bg)
{
    col = ui_monochrome_color(col);
    bg = ui_monochrome_color(bg);
    ic_t c = { x, y, size };
    switch (si) {
    case SI_HOME: { static const int p[] = { 6, 24, 24, 8, 42, 24 }; st_poly(&c, p, 3, col);
        static const int q[] = { 11, 20, 11, 40, 37, 40, 37, 20 }; st_poly(&c, q, 4, col);
        static const int d[] = { 20, 40, 20, 29, 28, 29, 28, 40 }; st_poly(&c, d, 4, col); break; }
    case SI_SYSTEM: glyph_draw(GLYPH_DISPLAY, x, y, size, col, bg); break;
    case SI_BT: { static const int p[] = { 15, 15, 32, 31, 24, 39, 24, 9, 32, 17, 15, 33 }; st_poly(&c, p, 6, col); break; }
    case SI_GLOBE:
        gl_arc(&c, 24, 24, 17, 0, 360, col);
        gl_line(&c, 7, 24, 41, 24, col);
        gl_arc(&c, 40, 24, 23, 136, 88, col);
        gl_arc(&c, 8, 24, 23, 316, 88, col);
        break;
    case SI_BRUSH: { static const int p[] = { 38, 5, 42, 9, 29, 26, 25, 22, 38, 5 }; st_poly(&c, p, 5, col);
        static const int q[] = { 25, 22, 15, 28, 8, 42, 21, 35, 29, 26 }; st_poly(&c, q, 5, col); break; }
    case SI_APPS:
        st_rect(&c, 8, 8, 21, 21, col); st_rect(&c, 27, 8, 40, 21, col);
        st_rect(&c, 8, 27, 21, 40, col); st_rect(&c, 27, 27, 40, 40, col);
        break;
    case SI_AI: { static const int p[] = { 22, 8, 26, 20, 38, 24, 26, 28, 22, 40, 18, 28, 6, 24, 18, 20, 22, 8 }; st_poly(&c, p, 9, col);
        gl_line(&c, 38, 4, 38, 14, col); gl_line(&c, 33, 9, 43, 9, col); break; }
    case SI_USER: glyph_draw(GLYPH_PROFILE, x, y, size, col, bg); break;
    case SI_CLOCK:
        gl_arc(&c, 24, 24, 17, 0, 360, col);
        gl_line(&c, 24, 24, 24, 13, col); gl_line(&c, 24, 24, 32, 29, col);
        break;
    case SI_ACCESS: glyph_draw(GLYPH_ACCESS, x, y, size, col, bg); break;
    case SI_SHIELD: { static const int p[] = { 24, 5, 40, 11, 40, 23, 35, 34, 24, 43, 13, 34, 8, 23, 8, 11, 24, 5 }; st_poly(&c, p, 9, col); break; }
    case SI_UPDATE:
        gl_arc(&c, 24, 24, 15, 200, 150, col);
        gl_line(&c, 39, 21, 39, 12, col); gl_line(&c, 39, 21, 31, 21, col);
        gl_arc(&c, 24, 24, 15, 20, 150, col);
        gl_line(&c, 9, 27, 9, 36, col); gl_line(&c, 9, 27, 17, 27, col);
        break;
    case SI_RESTART:
        gl_arc(&c, 24, 25, 15, 300, 300, col);
        gl_line(&c, 31, 12, 32, 4, col); gl_line(&c, 31, 12, 39, 14, col);
        break;
    case SI_SOUND: { static const int p[] = { 7, 18, 15, 18, 25, 9, 25, 39, 15, 30, 7, 30, 7, 18 }; st_poly(&c, p, 7, col);
        gl_arc(&c, 27, 24, 7, 300, 120, col); gl_arc(&c, 27, 24, 14, 305, 110, col); break; }
    case SI_BELL:
        gl_arc(&c, 24, 22, 11, 180, 180, col);
        gl_line(&c, 13, 22, 11, 34, col); gl_line(&c, 35, 22, 37, 34, col); gl_line(&c, 7, 35, 41, 35, col);
        gl_arc(&c, 24, 37, 4, 0, 180, col); gl_line(&c, 24, 6, 24, 11, col);
        break;
    case SI_FOCUS:
        gl_arc(&c, 24, 24, 17, 0, 360, col); gl_arc(&c, 24, 24, 10, 0, 360, col); st_dot(&c, 24, 24, 3, col);
        break;
    case SI_POWER: gl_arc(&c, 24, 26, 15, 300, 300, col); gl_line(&c, 24, 6, 24, 23, col); break;
    case SI_DISK: glyph_draw(GLYPH_DISK, x, y, size, col, bg); break;
    case SI_BROOM: { gl_line(&c, 38, 5, 26, 22, col);
        static const int p[] = { 20, 20, 32, 27, 28, 43, 9, 37, 20, 20 }; st_poly(&c, p, 5, col);
        gl_line(&c, 18, 30, 15, 39, col); gl_line(&c, 23, 32, 21, 41, col); break; }
    case SI_WINDOWS: st_rect(&c, 6, 9, 42, 39, col); gl_line(&c, 24, 9, 24, 39, col); gl_line(&c, 24, 24, 42, 24, col); break;
    case SI_CLIP: st_rect(&c, 11, 10, 37, 43, col); st_rect(&c, 18, 6, 30, 13, col); break;
    case SI_CODE: { static const int a[] = { 16, 13, 6, 24, 16, 35 }, b[] = { 32, 13, 42, 24, 32, 35 };
        st_poly(&c, a, 3, col); st_poly(&c, b, 3, col); gl_line(&c, 28, 9, 20, 39, col); break; }
    case SI_RESTORE: case SI_HISTORY: glyph_draw(GLYPH_HISTORY, x, y, size, col, bg); break;
    case SI_INFO: gl_arc(&c, 24, 24, 17, 0, 360, col); gl_line(&c, 24, 21, 24, 34, col); st_dot(&c, 24, 14, 2, col); break;
    case SI_DEVICES: case SI_KEYBOARD: glyph_draw(GLYPH_KEYBOARD, x, y, size, col, bg); break;
    case SI_PRINTER: { static const int p[] = { 14, 16, 14, 6, 34, 6, 34, 16 }; st_poly(&c, p, 4, col);
        st_rect(&c, 6, 16, 42, 33, col); static const int q[] = { 14, 27, 14, 42, 34, 42, 34, 27 }; st_poly(&c, q, 4, col); break; }
    case SI_MOUSE:
        gl_arc(&c, 24, 18, 10, 180, 180, col); gl_line(&c, 14, 18, 14, 31, col); gl_line(&c, 34, 18, 34, 31, col);
        gl_arc(&c, 24, 31, 10, 0, 180, col); gl_line(&c, 24, 8, 24, 18, col);
        break;
    case SI_PLAY: { gl_arc(&c, 24, 24, 17, 0, 360, col); static const int p[] = { 19, 15, 33, 24, 19, 33, 19, 15 }; st_poly(&c, p, 4, col); break; }
    case SI_USB: { gl_line(&c, 24, 6, 24, 42, col); static const int p[] = { 18, 12, 24, 6, 30, 12 }; st_poly(&c, p, 3, col);
        gl_line(&c, 24, 30, 14, 22, col); gl_line(&c, 24, 26, 34, 18, col); st_dot(&c, 14, 21, 3, col); st_dot(&c, 34, 17, 3, col); break; }
    case SI_PLUG: { st_rect(&c, 8, 14, 40, 40, col); static const int p[] = { 18, 14, 18, 8, 30, 8, 30, 14 }; st_poly(&c, p, 4, col);
        for (int i = 0; i < 4; i++) gl_line(&c, 15 + i * 6, 24, 15 + i * 6, 31, col);
        break; }
    case SI_NODES:
        gl_arc(&c, 24, 10, 5, 0, 360, col); gl_arc(&c, 10, 38, 5, 0, 360, col); gl_arc(&c, 38, 38, 5, 0, 360, col);
        gl_line(&c, 21, 14, 13, 34, col); gl_line(&c, 27, 14, 35, 34, col); gl_line(&c, 15, 38, 33, 38, col);
        break;
    case SI_IMAGE: { st_rect(&c, 6, 10, 42, 38, col); static const int p[] = { 9, 35, 19, 23, 27, 31, 32, 26, 40, 35 }; st_poly(&c, p, 5, col);
        gl_arc(&c, 32, 18, 3, 0, 360, col); break; }
    case SI_PALETTE:
        gl_arc(&c, 24, 24, 17, 40, 300, col); gl_arc(&c, 33, 30, 4, 0, 360, col);
        st_dot(&c, 16, 18, 2, col); st_dot(&c, 25, 13, 2, col); st_dot(&c, 33, 18, 2, col); st_dot(&c, 15, 28, 2, col);
        break;
    case SI_TASKBAR: st_rect(&c, 6, 10, 42, 38, col); gl_line(&c, 6, 31, 42, 31, col);
        gl_line(&c, 19, 34, 22, 34, col); gl_line(&c, 26, 34, 29, 34, col); break;
    case SI_LIST:
        for (int i = 0; i < 3; i++) { st_dot(&c, 10, 14 + i * 10, 2, col); gl_line(&c, 16, 14 + i * 10, 40, 14 + i * 10, col); }
        break;
    case SI_CHECKBOX: { st_rect(&c, 8, 8, 40, 40, col); static const int p[] = { 15, 24, 22, 31, 34, 17 }; st_poly(&c, p, 3, col); break; }
    case SI_BOLT: { static const int p[] = { 28, 5, 12, 27, 24, 27, 20, 43, 36, 21, 24, 21, 28, 5 }; st_poly(&c, p, 7, col); break; }
    case SI_PUZZLE: st_rect(&c, 8, 8, 40, 40, col); gl_line(&c, 24, 16, 24, 32, col); gl_line(&c, 16, 24, 32, 24, col); break;
    case SI_KEY: gl_arc(&c, 16, 31, 8, 0, 360, col); gl_line(&c, 22, 25, 40, 7, col);
        gl_line(&c, 34, 13, 39, 18, col); gl_line(&c, 29, 18, 33, 22, col); break;
    case SI_PEOPLE:
        gl_arc(&c, 18, 16, 6, 0, 360, col); gl_arc(&c, 18, 40, 12, 180, 180, col);
        gl_arc(&c, 34, 18, 5, 0, 360, col); gl_arc(&c, 35, 38, 9, 200, 140, col);
        break;
    case SI_BACKUP: { static const int p[] = { 8, 28, 8, 40, 40, 40, 40, 28 }; st_poly(&c, p, 4, col);
        gl_line(&c, 24, 33, 24, 8, col); static const int q[] = { 16, 16, 24, 8, 32, 16 }; st_poly(&c, q, 3, col); break; }
    case SI_DOWNLOAD: { static const int p[] = { 8, 30, 8, 40, 40, 40, 40, 30 }; st_poly(&c, p, 4, col);
        gl_line(&c, 24, 8, 24, 32, col); static const int q[] = { 16, 24, 24, 32, 32, 24 }; st_poly(&c, q, 3, col); break; }
    case SI_MIC:
        gl_arc(&c, 24, 15, 7, 180, 180, col); gl_line(&c, 17, 15, 17, 25, col); gl_line(&c, 31, 15, 31, 25, col);
        gl_arc(&c, 24, 25, 7, 0, 180, col); gl_arc(&c, 24, 25, 12, 0, 180, col);
        gl_line(&c, 24, 37, 24, 43, col); gl_line(&c, 17, 43, 31, 43, col);
        break;
    case SI_EYE: gl_arc(&c, 24, 40, 22, 230, 80, col); gl_arc(&c, 24, 8, 22, 50, 80, col); gl_arc(&c, 24, 24, 6, 0, 360, col); break;
    case SI_FILTER: gl_arc(&c, 18, 18, 10, 0, 360, col); gl_arc(&c, 30, 18, 10, 0, 360, col); gl_arc(&c, 24, 29, 10, 0, 360, col); break;
    case SI_CONTRAST:
        gl_arc(&c, 24, 24, 17, 0, 360, col);
        for (int dx = 0; dx <= 16; dx += 2) {
            int hgt = 0;
            while ((hgt + 1) * (hgt + 1) + dx * dx <= 17 * 17) hgt++;
            gl_line(&c, 24 + dx, 24 - hgt, 24 + dx, 24 + hgt, col);
        }
        break;
    case SI_SPEECH: { static const int p[] = { 8, 10, 40, 10, 40, 30, 22, 30, 14, 38, 14, 30, 8, 30, 8, 10 }; st_poly(&c, p, 8, col); break; }
    case SI_LOCK: glyph_draw(GLYPH_PADLOCK, x, y, size, col, bg); break;
    case SI_WALL:
        st_rect(&c, 6, 10, 42, 38, col); gl_line(&c, 6, 19, 42, 19, col); gl_line(&c, 6, 28, 42, 28, col);
        gl_line(&c, 18, 10, 18, 19, col); gl_line(&c, 32, 10, 32, 19, col); gl_line(&c, 12, 19, 12, 28, col);
        gl_line(&c, 25, 19, 25, 28, col); gl_line(&c, 38, 19, 38, 28, col); gl_line(&c, 18, 28, 18, 38, col);
        gl_line(&c, 32, 28, 32, 38, col);
        break;
    case SI_WRENCH: gl_arc(&c, 32, 16, 9, 110, 280, col); gl_line(&c, 26, 22, 9, 39, col); gl_line(&c, 30, 25, 13, 42, col); break;
    case SI_EXTERNAL: { static const int p[] = { 22, 12, 8, 12, 8, 40, 36, 40, 36, 26 }; st_poly(&c, p, 5, col);
        gl_line(&c, 22, 26, 40, 8, col); static const int q[] = { 27, 8, 40, 8, 40, 21 }; st_poly(&c, q, 3, col); break; }
    case SI_SUN: glyph_draw(GLYPH_SUN, x, y, size, col, bg); break;
    case SI_MOON: glyph_draw(GLYPH_MOON, x, y, size, col, bg); break;
    case SI_PLANE: glyph_draw(GLYPH_PLANE, x, y, size, col, bg); break;
    case SI_TRASH: { gl_line(&c, 8, 12, 40, 12, col); static const int h[] = { 18, 12, 18, 7, 30, 7, 30, 12 }; st_poly(&c, h, 4, col);
        static const int p[] = { 12, 12, 15, 42, 33, 42, 36, 12 }; st_poly(&c, p, 4, col);
        gl_line(&c, 20, 18, 21, 36, col); gl_line(&c, 28, 18, 27, 36, col); break; }
    case SI_FOLDER: glyph_draw(GLYPH_FOLDER_LINE, x, y, size, col, bg); break;
    case SI_SEARCH: gl_arc(&c, 20, 20, 12, 0, 360, col); gl_line(&c, 29, 29, 41, 41, col); break;
    case SI_DOC: { static const int p[] = { 12, 6, 30, 6, 38, 14, 38, 42, 12, 42, 12, 6 }; st_poly(&c, p, 6, col);
        static const int q[] = { 30, 6, 30, 14, 38, 14 }; st_poly(&c, q, 3, col);
        gl_line(&c, 18, 24, 32, 24, col); gl_line(&c, 18, 31, 32, 31, col); break; }
    case SI_MUSIC: { gl_line(&c, 20, 12, 20, 34, col); gl_arc(&c, 15, 34, 5, 0, 360, col);
        static const int p[] = { 20, 12, 36, 8, 36, 30 }; st_poly(&c, p, 3, col); gl_arc(&c, 31, 30, 5, 0, 360, col); break; }
    case SI_VIDEO: { st_rect(&c, 6, 14, 31, 36, col); static const int p[] = { 31, 21, 42, 15, 42, 35, 31, 29 }; st_poly(&c, p, 4, col); break; }
    case SI_TERMINAL: { st_rect(&c, 6, 10, 42, 38, col); static const int p[] = { 12, 18, 18, 24, 12, 30 }; st_poly(&c, p, 3, col);
        gl_line(&c, 22, 30, 32, 30, col); break; }
    case SI_LANGUAGE: { static const int p[] = { 6, 12, 24, 12 }; st_poly(&c, p, 2, col); gl_line(&c, 15, 8, 15, 12, col);
        gl_arc(&c, 12, 18, 9, 300, 120, col); gl_line(&c, 9, 16, 22, 30, col);
        static const int a[] = { 24, 42, 33, 20, 42, 42 }; st_poly(&c, a, 3, col); gl_line(&c, 28, 34, 38, 34, col); break; }
    case SI_CHEVRON: glyph_draw(GLYPH_CHEVRON_RIGHT, x, y, size, col, bg); break;
    case SI_CHEVDOWN: gl_line(&c, 10, 18, 24, 32, col); gl_line(&c, 24, 32, 38, 18, col); break;
    case SI_BACK: { gl_line(&c, 8, 24, 40, 24, col); static const int p[] = { 20, 12, 8, 24, 20, 36 }; st_poly(&c, p, 3, col); break; }
    case SI_CLOSE: glyph_draw(GLYPH_CLOSE, x, y, size, col, bg); break;
    case SI_CHECK: glyph_draw(GLYPH_CHECK, x, y, size, col, bg); break;
    case SI_WARN: glyph_draw(GLYPH_WARNING, x, y, size, col, bg); break;
    default: break;
    }
}

/* ==========================================================================
 * Row builders
 * ========================================================================== */
static st_row_t *st_add(int type, const char *label)
{
    if (st_nrows >= ST_MAX_ROWS) {
        static st_row_t spare;                  /* page too long: the rest is not shown */
        memset(&spare, 0, sizeof(spare));
        return &spare;
    }
    st_row_t *r = &st_rows[st_nrows++];
    memset(r, 0, sizeof(*r));
    r->type = type;
    r->enabled = 1;
    snprintf(r->label, sizeof(r->label), "%s", label ? label : "");
    return r;
}
static void st_head(const char *t)               { st_add(SR_HEAD, t); }
static void st_note(const char *t)               { snprintf(st_add(SR_NOTE, "")->text, sizeof(st_rows[0].text), "%s", t); }
static st_row_t *st_info(const char *l, const char *v)
{
    st_row_t *r = st_add(SR_INFO, l);
    snprintf(r->text, sizeof(r->text), "%s", v ? v : "");
    return r;
}
static st_row_t *st_toggle(const char *l, const char *d, int on, int id)
{
    st_row_t *r = st_add(SR_TOGGLE, l);
    r->value = on ? 1 : 0; r->id = id;
    snprintf(r->text, sizeof(r->text), "%s", d ? d : "");
    return r;
}
static st_row_t *st_choice(const char *l, const char *d, const char *const *opts, int n, int cur, int id)
{
    st_row_t *r = st_add(SR_CHOICE, l);
    r->opts = opts; r->nopts = n; r->value = cur; r->id = id;
    snprintf(r->text, sizeof(r->text), "%s", d ? d : "");
    return r;
}
static st_row_t *st_slider(const char *l, const char *d, int v, int lo, int hi, const char *unit, int id)
{
    st_row_t *r = st_add(SR_SLIDER, l);
    r->value = v; r->lo = lo; r->hi = hi; r->id = id;
    snprintf(r->text, sizeof(r->text), "%s", d ? d : "");
    snprintf(r->btn, sizeof(r->btn), "%s", unit ? unit : "");
    return r;
}
static st_row_t *st_field(const char *l, const char *d, const char *value, int masked, int id)
{
    st_row_t *r = st_add(SR_FIELD, l);
    r->masked = masked; r->id = id;
    snprintf(r->text, sizeof(r->text), "%s", d ? d : "");
    snprintf(r->val, sizeof(r->val), "%s", value ? value : "");
    return r;
}
static st_row_t *st_button(const char *l, const char *d, const char *btn, int id, int danger)
{
    st_row_t *r = st_add(SR_BUTTON, l);
    r->id = id; r->danger = danger;
    snprintf(r->text, sizeof(r->text), "%s", d ? d : "");
    snprintf(r->btn, sizeof(r->btn), "%s", btn ? btn : "");
    return r;
}
static st_row_t *st_link(const char *l, const char *d, int icon, int id)
{
    st_row_t *r = st_add(SR_LINK, l);
    r->icon = icon; r->id = id;
    snprintf(r->text, sizeof(r->text), "%s", d ? d : "");
    return r;
}
static st_row_t *st_go_link(int page)
{
    return st_link(st_title(page), st_pages[page].desc, st_pages[page].icon, SA_GO(page));
}
static st_row_t *st_bar(const char *l, uint64_t part, uint64_t whole, const char *detail)
{
    st_row_t *r = st_add(SR_BAR, l);
    r->value = whole ? (int)(part * 1000 / whole) : 0;       /* tenths of a percent */
    snprintf(r->text, sizeof(r->text), "%s", detail ? detail : "");
    return r;
}

/* rows that change a named setting (prefs_set) */
static int st_pref_on(int k)
{
    char v[16] = "";
    prefs_get(st_pref_names[k], v, sizeof(v));
    return !strcmp(v, "on");
}
static int st_pref_int(int k)
{
    char v[24] = "";
    prefs_get(st_pref_names[k], v, sizeof(v));
    return st_atoi(v, NULL);
}
static st_row_t *st_ptoggle(const char *l, const char *d, int k)
{
    return st_toggle(l, d, st_pref_on(k), SA_PF(k));
}
static st_row_t *st_pchoice(const char *l, const char *d, int k, const char *const *opts, const char *const *vals, int n)
{
    char v[64] = "";
    prefs_get(st_pref_names[k], v, sizeof(v));
    int cur = -1;
    for (int i = 0; i < n; i++) if (!strcmp(v, vals[i])) cur = i;
    st_row_t *r = st_choice(l, d, opts, n, cur, SA_PF(k));
    r->vals = vals;
    if (cur < 0) snprintf(r->btn, sizeof(r->btn), "%s", v);    /* a value set elsewhere: shown as it is */
    return r;
}
static st_row_t *st_pslider(const char *l, const char *d, int k, int lo, int hi, const char *unit)
{
    return st_slider(l, d, st_pref_int(k), lo, hi, unit, SA_PF(k));
}

/* ==========================================================================
 * Choices shared by several pages
 * ========================================================================== */
static const char *const SO_MIN[] = { "Never", "1 minute", "2 minutes", "5 minutes", "10 minutes", "15 minutes", "30 minutes", "1 hour" };
static const char *const SV_MIN[] = { "0", "1", "2", "5", "10", "15", "30", "60" };
static const char *const SO_PLAN[] = { "Balanced", "Best power efficiency", "Best performance" };
static const char *const SV_PLAN[] = { "balanced", "power_saver", "high_performance" };
static const char *const SO_SPEED[] = { "Slow", "Normal", "Fast", "Fastest" };
static const char *const SV_SPEED[] = { "slow", "normal", "fast", "fastest" };
static const char *const SO_SCROLL[] = { "1 line", "3 lines", "5 lines", "10 lines" };
static const char *const SV_SCROLL[] = { "1", "3", "5", "10" };
static const char *const SO_BUTTON[] = { "Left", "Right" };
static const char *const SV_ONOFF[] = { "off", "on" };
static const char *const SO_ALIGN[] = { "Centre", "Left" };
static const char *const SV_ALIGN[] = { "center", "left" };
static const char *const SO_MODE[] = { "Dark", "Light" };
static const char *const SV_MODE[] = { "dark", "light" };
static const char *const SO_FIT[] = { "Fill", "Fit", "Stretch", "Centre", "Tile" };
static const char *const SV_FIT[] = { "fill", "fit", "stretch", "center", "tile" };
static const char *const SO_BLOOM[] = { "Theme", "Purple", "Forest", "Sunset", "Graphite", "Ocean" };
static const char *const SV_BLOOM[] = { "theme", "purple", "forest", "sunset", "graphite", "ocean" };
static const char *const SO_CF[] = { "Greyscale", "Inverted", "Greyscale inverted", "Red-green (green weak, deuteranopia)",
                                    "Red-green (red weak, protanopia)", "Blue-yellow (tritanopia)" };
static const char *const SV_CF[] = { "grayscale", "inverted", "grayscale_inverted", "deuteranopia", "protanopia", "tritanopia" };
static const char *const SO_NOTIFY[] = { "As the sender chooses", "7 seconds", "15 seconds", "30 seconds", "1 minute", "5 minutes" };
static const char *const SV_NOTIFY[] = { "0", "7", "15", "30", "60", "300" };
static const char *const SO_FOCUS[] = { "5 minutes", "10 minutes", "15 minutes", "20 minutes", "25 minutes", "30 minutes",
                                       "45 minutes", "1 hour", "90 minutes", "2 hours", "3 hours", "4 hours" };
static const int FOCUS_MIN[] = { 5, 10, 15, 20, 25, 30, 45, 60, 90, 120, 180, 240 };
static const char *const SO_SSFREQ[] = { "When disk space is low", "Every day", "Every week", "Every month" };
static const char *const SO_DAYS[] = { "Never", "1 day", "14 days", "30 days", "60 days" };
static const int SS_DAYS[] = { 0, 1, 14, 30, 60 };
static const char *const SO_FHFREQ[] = { "Every hour", "Every 3 hours", "Every 12 hours", "Daily" };
static const char *const SO_FHKEEP[] = { "The last 3", "The last 5", "The last 10", "All of them" };
static const char *const SO_IPMODE[] = { "Automatic (DHCP)", "Manual" };
static const char *const SO_SORT[] = { "Name", "Size, largest first" };
static const char *const SO_VOICE[] = { "Male", "Female" };
static const char *const SV_VOICE[] = { "male", "female" };
static const char *const SO_PROVIDER[] = { "Automatic (Gemini)", "Gemini", "Ollama (local)" };
static const char *const SOPT_COLORS[] = { "Navy", "Blue", "Teal", "Green", "Purple", "Pink", "Orange", "Graphite", "Black" };
static const char *const COLOR_HEX[] = { "#0A1A3A", "#1E5AA8", "#107C7C", "#1E7A3C", "#5B2A86", "#C2408A", "#C4501E", "#404040", "#000000" };
static const uint32_t COLOR_RGB[] = { 0x000A1A3A, 0x001E5AA8, 0x00107C7C, 0x001E7A3C, 0x005B2A86, 0x00C2408A, 0x00C4501E, 0x00404040, 0x00000000 };
static const char *const SOPT_ACCENT[] = { "Automatic", "Blue", "Red", "Green", "Gold", "Purple", "Orange" };
static const char *const SV_ACCENT[] = { "default", "blue", "red", "green", "gold", "purple", "orange" };

static const struct { const char *name; int mode, accent; int wall; } st_themes[] = {
    { "Kryzen", THEME_DARK, 0, WP_KRYZEN }, { "Daylight", THEME_LIGHT, 1, WP_KRYZEN }, { "Bloom", THEME_DARK, 5, WP_BLOOM },
    { "Aurora", THEME_DARK, 3, WP_AURORA }, { "Mountains", THEME_LIGHT, 6, WP_MOUNTAINS }, { "Dunes", THEME_LIGHT, 4, WP_DUNES },
    { "Night sky", THEME_DARK, 4, WP_NIGHT }, { "Waves", THEME_DARK, 1, WP_WAVES },
};
#define ST_NTHEMES ((int)(sizeof(st_themes) / sizeof(st_themes[0])))

static char st_hour_txt[24][8];
static const char *st_hours[24];
static void st_hours_init(void)
{
    if (st_hours[0]) return;
    for (int i = 0; i < 24; i++) { snprintf(st_hour_txt[i], sizeof(st_hour_txt[i]), "%02d:00", i); st_hours[i] = st_hour_txt[i]; }
}

static int st_index_of(const int *vals, int n, int v, int dflt)
{
    for (int i = 0; i < n; i++) if (vals[i] == v) return i;
    return dflt;
}

/* ==========================================================================
 * What runs without the window: storage scan, Storage Sense, focus sessions,
 * the do-not-disturb schedule, package look-ups
 * ========================================================================== */
enum { SC_APPS, SC_LINUX, SC_DOCS, SC_PICS, SC_MUSIC, SC_VIDEOS, SC_DOWNLOADS, SC_DESKTOP, SC_SHOTS, SC_TRASH, SC_TEMP, SC_COUNT };
static const struct { const char *name, *path, *desc; int icon; } st_cats[SC_COUNT] = {
    [SC_APPS]      = { "Apps", "/kryzen/apps", "Apps installed from .jpk packages", SI_APPS },
    [SC_LINUX]     = { "Linux and Windows software", "/kryzen/linux", "Debian packages, Linux and Windows programs", SI_TERMINAL },
    [SC_DOCS]      = { "Documents", "/kryzen/data/Documents", "Your Documents folder", SI_DOC },
    [SC_PICS]      = { "Pictures", "/kryzen/data/Pictures", "Your Pictures folder", SI_IMAGE },
    [SC_MUSIC]     = { "Music", "/kryzen/data/Music", "Your Music folder", SI_MUSIC },
    [SC_VIDEOS]    = { "Videos", "/kryzen/data/Videos", "Your Videos folder", SI_VIDEO },
    [SC_DOWNLOADS] = { "Downloads", "/kryzen/data/Downloads", "Your Downloads folder", SI_DOWNLOAD },
    [SC_DESKTOP]   = { "Desktop", "/kryzen/desktop", "Files on the desktop", SI_SYSTEM },
    [SC_SHOTS]     = { "Screenshots", "/kryzen/screenshots", "Screenshots you took", SI_IMAGE },
    [SC_TRASH]     = { "Recycle Bin", "/kryzen/trash", "Deleted files you can still restore", SI_TRASH },
    [SC_TEMP]      = { "Temporary files", NULL, "Downloaded packages and temporary folders", SI_BROOM },
};
static const char *const st_temp_dirs[] = { "/kryzen/linux/var/cache/apt/archives", "/kryzen/linux/tmp", "/kryzen/linux/var/tmp" };

static struct { volatile int running; int done; int64_t when; uint64_t size[SC_COUNT]; } st_scan;

static uint64_t st_dir_size(const char *p)
{
    long s = vfs_size(p);
    return s > 0 ? (uint64_t)s : 0;
}
static uint64_t st_temp_size(void)
{
    uint64_t t = 0;
    for (size_t i = 0; i < sizeof(st_temp_dirs) / sizeof(st_temp_dirs[0]); i++) t += st_dir_size(st_temp_dirs[i]);
    return t;
}

static void st_scan_worker(void)
{
    uint64_t s[SC_COUNT];
    for (int i = 0; i < SC_COUNT; i++) s[i] = st_cats[i].path ? st_dir_size(st_cats[i].path) : 0;
    s[SC_TEMP] = st_temp_size();
    s[SC_LINUX] = s[SC_LINUX] > s[SC_TEMP] ? s[SC_LINUX] - s[SC_TEMP] : 0;   /* the temporary folders are inside it */
    memcpy(st_scan.size, s, sizeof(s));
    st_scan.when = sys_unix_time();
    st_scan.done = 1;
    st_scan.running = 0;
    desktop_invalidate();
    kthread_exit(0);
}

static void st_scan_start(void)
{
    if (st_scan.running) return;
    st_scan.running = 1;
    if (!proc_spawn("storage-scan", st_scan_worker, PRIO_USER, 0)) st_scan.running = 0;
}

/* Storage Sense: the rules from Settings > System > Storage > Storage Sense */
static struct { volatile int running; int temp_only; uint64_t freed; int files; int64_t when; } st_ss;
static char st_ss_names[16384];
static size_t st_ss_used;

static void st_ss_collect(void *ctx, const char *name, size_t len, int is_dir)
{
    (void)ctx; (void)is_dir;
    const char *leaf = name;
    for (size_t i = 0; i < len; i++) if (name[i] == '/') leaf = name + i + 1;
    size_t l = len - (size_t)(leaf - name);
    if (!l || st_ss_used + l + 2 > sizeof(st_ss_names)) return;
    memcpy(st_ss_names + st_ss_used, leaf, l);
    st_ss_used += l;
    st_ss_names[st_ss_used++] = 0;
}

/* Deletes the entries of dir not changed for min_age seconds (0: all);
 * suffix: only names ending so. */
static void st_ss_clean(const char *dir, int64_t min_age, const char *suffix)
{
    if (!vfs_is_dir(dir)) return;
    st_ss_used = 0;
    vfs_dir_entries(dir, st_ss_collect, NULL);
    int64_t now = sys_unix_time();
    for (size_t o = 0; o < st_ss_used; o += strlen(st_ss_names + o) + 1) {
        const char *nm = st_ss_names + o;
        size_t l = strlen(nm), sl = suffix ? strlen(suffix) : 0;
        if (!strcmp(nm, ".") || !strcmp(nm, "..") || !strcmp(nm, "lock") || !strcmp(nm, "partial")) continue;
        if (suffix && (l < sl || strcmp(nm + l - sl, suffix))) continue;
        char p[300];
        snprintf(p, sizeof(p), "%s/%s", dir, nm);
        uint32_t mt = vfs_mtime(p);
        if (min_age && (!mt || now - (int64_t)mt < min_age)) continue;
        uint64_t sz = st_dir_size(p);
        if (vfs_delete(p) == 0) { st_ss.freed += sz; st_ss.files++; }
    }
}

static void st_ss_trash(int days)
{
    if (!vfs_is_dir("/kryzen/trash")) return;
    st_ss_used = 0;
    vfs_dir_entries("/kryzen/trash", st_ss_collect, NULL);
    int64_t now = sys_unix_time();
    for (size_t o = 0; o < st_ss_used; o += strlen(st_ss_names + o) + 1) {
        const char *nm = st_ss_names + o;
        if (!strcmp(nm, ".metadata")) continue;
        char p[300], meta[64];
        snprintf(p, sizeof(p), "/kryzen/trash/%s", nm);
        uint32_t hash = 2166136261u;            /* the Recycle Bin's own record of when it was deleted */
        for (const char *c = p; *c; c++) hash = (hash ^ (uint8_t)*c) * 16777619u;
        snprintf(meta, sizeof(meta), "/kryzen/trash/.metadata/%08x", hash);
        uint32_t when = vfs_mtime(meta);
        if (!when) when = vfs_mtime(p);
        if (!when || now - (int64_t)when < (int64_t)days * 86400) continue;
        uint64_t sz = st_dir_size(p);
        if (vfs_delete(p) == 0) { vfs_delete(meta); st_ss.freed += sz; st_ss.files++; }
    }
}

static void st_ss_worker(void)
{
    if (st_ss.temp_only || setting_get_int("ss_temp", 1)) {
        st_ss_clean("/kryzen/linux/var/cache/apt/archives/partial", 0, NULL);
        if (!apt_keep_debs()) st_ss_clean("/kryzen/linux/var/cache/apt/archives", 0, ".deb");
        st_ss_clean("/kryzen/linux/tmp", 7 * 86400, NULL);
        st_ss_clean("/kryzen/linux/var/tmp", 7 * 86400, NULL);
    }
    if (!st_ss.temp_only) {
        int td = setting_get_int("ss_trash_days", 30), dd = setting_get_int("ss_dl_days", 0);
        if (td > 0) st_ss_trash(td);
        if (dd > 0) st_ss_clean("/kryzen/data/Downloads", (int64_t)dd * 86400, NULL);
    }
    st_ss.when = sys_unix_time();
    setting_set_int("ss_last", (int)st_ss.when);
    setting_set_int("ss_freed_kb", (int)(st_ss.freed / 1024));
    st_scan.done = 0;                           /* sizes changed */
    st_ss.running = 0;
    desktop_files_changed();
    desktop_invalidate();
    kthread_exit(0);
}

static int st_ss_start(int temp_only)
{
    if (st_ss.running) return -1;
    st_ss.temp_only = temp_only;
    st_ss.freed = 0;
    st_ss.files = 0;
    st_ss.running = 1;
    if (!proc_spawn("storage-sense", st_ss_worker, PRIO_USER, 0)) { st_ss.running = 0; return -1; }
    return 0;
}

/* Focus sessions */
static struct { int active; uint64_t start, end; int minutes, dnd_set; } st_focus;

static void st_chime(void)
{
    static float buf[12000];
    static int made;
    if (!made) {
        made = 1;
        for (int i = 0; i < 12000; i++) {
            float t = i / 16000.0f;
            float f = t < 0.25f ? 659.3f : 987.8f;
            float local = t < 0.25f ? t : t - 0.25f;
            float env = wp_exp_neg(local * 7.0f) * (local < 0.01f ? local * 100 : 1);
            buf[i] = 0.3f * env * wp_sin(2 * WP_PI * f * t);
        }
    }
    if (g_kstate.audio_ready && !setting_get_int("mute", 0)) audio_write_frames(buf, 12000);
}

static void st_focus_start(int minutes)
{
    char m[64];
    if (minutes < 1) minutes = 25;
    st_focus.active = 1;
    st_focus.minutes = minutes;
    st_focus.start = g_kstate.uptime_ticks;
    st_focus.end = st_focus.start + (uint64_t)minutes * 6000;
    st_focus.dnd_set = 0;
    if (setting_get_int("focus_dnd", 1) && !setting_get_int("dnd", 0)) {
        prefs_set("dnd", "on", m, sizeof(m));
        st_focus.dnd_set = 1;                   /* it was off: turned back off at the end */
    }
    desktop_invalidate();
}

static void st_focus_stop(int finished)
{
    char m[64];
    if (!st_focus.active) return;
    st_focus.active = 0;
    if (st_focus.dnd_set) prefs_set("dnd", "off", m, sizeof(m));
    st_focus.dnd_set = 0;
    if (finished) {
        if (setting_get_int("focus_sound", 1)) st_chime();
        snprintf(m, sizeof(m), "Your %d-minute focus session is over. Time for a break.", st_focus.minutes);
        notification_show("Focus", m, NOTIF_INFO, 8000);
    }
    desktop_invalidate();
}

static int st_focus_left_s(void)
{
    if (!st_focus.active) return 0;
    int64_t l = (int64_t)st_focus.end - (int64_t)g_kstate.uptime_ticks;
    return l > 0 ? (int)((l + 99) / 100) : 0;
}

/* Debian packages, read once when Installed apps opens */
#define SG_APT_MAX 2000
static apt_installed_t *st_apt;
static int st_apt_n = -1;
static int st_apt_order[SG_APT_MAX];
static uint32_t st_apt_job;
static char st_apt_job_name[64];

static void st_apt_load(int sort_size)
{
    if (!st_apt) st_apt = (apt_installed_t *)kmalloc_large(SG_APT_MAX * sizeof(apt_installed_t));
    st_apt_n = st_apt ? apt_installed_list(st_apt, SG_APT_MAX) : 0;
    if (st_apt_n < 0) st_apt_n = 0;
    for (int i = 0; i < st_apt_n; i++) st_apt_order[i] = i;
    for (int i = 1; i < st_apt_n; i++) {        /* insertion sort: name, or size */
        int k = st_apt_order[i], j = i - 1;
        while (j >= 0 && (sort_size ? st_apt[st_apt_order[j]].size_kb < st_apt[k].size_kb
                                    : strcmp(st_apt[st_apt_order[j]].name, st_apt[k].name) > 0)) {
            st_apt_order[j + 1] = st_apt_order[j];
            j--;
        }
        st_apt_order[j + 1] = k;
    }
}

/* Which Debian package put a Linux app's .desktop file there (like dpkg -S),
 * then removing that package with apt. */
static struct { volatile int running; int done, found, remove; char id[96], name[64], pkg[64]; } st_own;
static char st_own_names[65536];
static size_t st_own_used;

static void st_own_collect(void *ctx, const char *name, size_t len, int is_dir)
{
    (void)ctx;
    const char *leaf = name;
    for (size_t i = 0; i < len; i++) if (name[i] == '/') leaf = name + i + 1;
    size_t l = len - (size_t)(leaf - name);
    if (is_dir || l < 6 || strncmp(leaf + l - 5, ".list", 5) || st_own_used + l + 2 > sizeof(st_own_names)) return;
    memcpy(st_own_names + st_own_used, leaf, l);
    st_own_used += l;
    st_own_names[st_own_used++] = 0;
}

static void st_own_worker(void)
{
    static char *buf;
    const size_t cap = 1u << 20;
    char needle[140];
    if (!buf) buf = (char *)kmalloc_large(cap);
    snprintf(needle, sizeof(needle), "/usr/share/applications/%s\n", st_own.id);
    st_own_used = 0;
    vfs_dir_entries("/kryzen/linux/var/lib/dpkg/info", st_own_collect, NULL);
    for (size_t o = 0; buf && o < st_own_used && !st_own.found; o += strlen(st_own_names + o) + 1) {
        char p[300];
        snprintf(p, sizeof(p), "/kryzen/linux/var/lib/dpkg/info/%s", st_own_names + o);
        int n = vfs_read_file(p, buf, cap - 2);
        if (n <= 0) continue;
        buf[n] = '\n'; buf[n + 1] = 0;
        if (strstr(buf, needle)) {
            snprintf(st_own.pkg, sizeof(st_own.pkg), "%s", st_own_names + o);
            char *dot = strstr(st_own.pkg, ".list");
            if (dot) *dot = 0;
            char *colon = strchr(st_own.pkg, ':');    /* pkg:amd64 */
            if (colon) *colon = 0;
            st_own.found = 1;
        }
    }
    st_own.done = 1;
    st_own.running = 0;
    kthread_exit(0);
}

static int st_own_start(const char *id, const char *name, int remove)
{
    if (st_own.running) return -1;
    memset((void *)&st_own, 0, sizeof(st_own));
    snprintf(st_own.id, sizeof(st_own.id), "%s", id);
    snprintf(st_own.name, sizeof(st_own.name), "%s", name);
    st_own.remove = remove;
    st_own.running = 1;
    if (!proc_spawn("dpkg-search", st_own_worker, PRIO_USER, 0)) { st_own.running = 0; return -1; }
    return 0;
}

/* "Recommended settings" on Home: the pages opened most recently */
static void st_recent_note(int page)
{
    if (page <= SP_HOME || st_pages[page].parent < 0 || page == SP_AI) return;
    char cur[160] = "", out[160] = "";
    setting_get("settings_recent", cur, sizeof(cur));
    snprintf(out, sizeof(out), "%d", page);
    int kept = 1;
    for (char *p = cur; *p && kept < 6; ) {
        char *e = strchr(p, ',');
        if (e) *e = 0;
        int v = st_atoi(p, NULL);
        if (v > 0 && v < SP_COUNT && v != page) {
            size_t l = strlen(out);
            snprintf(out + l, sizeof(out) - l, ",%d", v);
            kept++;
        }
        if (!e) break;
        p = e + 1;
    }
    setting_set("settings_recent", out);
}

static int st_recent(int *out, int max)
{
    char cur[160] = "";
    int n = 0;
    setting_get("settings_recent", cur, sizeof(cur));
    for (char *p = cur; *p && n < max; ) {
        int v = st_atoi(p, NULL);
        if (v > 0 && v < SP_COUNT) out[n++] = v;
        char *e = strchr(p, ',');
        if (!e) break;
        p = e + 1;
    }
    static const int dflt[] = { SP_DISPLAY, SP_SOUND, SP_BACKGROUND, SP_ETHERNET, SP_POWER, SP_STORAGE };
    for (size_t i = 0; i < sizeof(dflt) / sizeof(dflt[0]) && n < max; i++) {   /* filled up with the usual ones */
        int dup = 0;
        for (int j = 0; j < n; j++) if (out[j] == dflt[i]) dup = 1;
        if (!dup) out[n++] = dflt[i];
    }
    return n;
}

/* ==========================================================================
 * Pages: System
 * ========================================================================== */
static void st_hero(int kind) { st_add(SR_HERO, "")->value = kind; }

static void st_page_system(void)
{
    st_hero(HERO_PC);
    st_go_link(SP_DISPLAY);
    st_go_link(SP_SOUND);
    st_go_link(SP_NOTIFY)->btn[0] = 0;
    st_row_t *r = st_go_link(SP_FOCUS);
    if (st_focus.active) snprintf(r->btn, sizeof(r->btn), "%d min left", (st_focus_left_s() + 59) / 60);
    st_go_link(SP_POWER);
    st_go_link(SP_STORAGE);
    st_go_link(SP_MULTITASK);
    st_go_link(SP_CLIPBOARD);
    st_go_link(SP_DEVELOPER);
    st_link("Troubleshoot", "Find and fix problems with the network, sound, keys and the clock", SI_WRENCH, SA_TROUBLESHOOT)->external = 1;
    st_go_link(SP_RECOVERY);
    st_go_link(SP_ABOUT);
}

static char st_res_txt[16][16];
static const char *st_res_ptr[16];
static void st_page_display(void)
{
    char a[96];
    st_head("Brightness & colour");
    st_pslider("Brightness", "How bright the screen is", PF_BRIGHT, 10, 100, "%")->icon = SI_SUN;
    st_ptoggle("Night light", "Warmer colours, easier on the eyes in the evening", PF_NIGHT)->icon = SI_MOON;
    st_pslider("Strength", "How warm the night light is", PF_NIGHT_STR, 0, 100, "%");
    st_ptoggle("Schedule night light", "On by itself from 19:00 to 07:00", PF_NIGHT_AUTO);
    st_link("Colour filters", "Greyscale, inverted, and filters for colour blindness", SI_FILTER, SA_GO(SP_FILTERS));
    st_head("Scale & layout");
    int n = fb_mode_count();
    if (n > 16) n = 16;
    for (int i = 0; i < n; i++) {
        int w, h;
        fb_mode_get(i, &w, &h);
        snprintf(st_res_txt[i], sizeof(st_res_txt[i]), "%dx%d", w, h);
        st_res_ptr[i] = st_res_txt[i];
    }
    if (n > 1) {
        st_row_t *r = st_pchoice("Display resolution", "Changes at once; windows are moved to fit", PF_RES, st_res_ptr, st_res_ptr, n);
        r->icon = SI_SYSTEM;
    } else {
        snprintf(a, sizeof(a), "%u x %u (this display adapter keeps the mode the PC started with)", fb_get_width(), fb_get_height());
        st_info("Display resolution", a)->icon = SI_SYSTEM;
    }
    snprintf(a, sizeof(a), "%u x %u, 32-bit colour", fb_get_width(), fb_get_height());
    st_info("Current mode", a);
    st_info("Graphics", st_has_device("Display", NULL) ? "Framebuffer driver (no hardware acceleration)" : "None found");
    st_head("Related settings");
    st_link("Screen timeout", "Turn the screen off after a while", SI_POWER, SA_GO(SP_POWER));
    st_link("Contrast themes", "High contrast colours", SI_CONTRAST, SA_GO(SP_CONTRAST));
}

static void st_dev_name(const char *type, char *out, size_t n, const char *dflt)
{
    static dev_info_t d[48];
    int k = devmgr_list(d, 48);
    for (int i = 0; i < k; i++) if (!strcmp(d[i].type, type)) { snprintf(out, n, "%s", d[i].name); return; }
    snprintf(out, n, "%s", dflt);
}

static void st_page_sound(void)
{
    char a[96];
    int ready = g_kstate.audio_ready;
    st_head("Output");
    st_dev_name("Audio", a, sizeof(a), ready ? "Sound card" : "No sound card was found");
    st_info("Choose where to play sound", ready ? a : "No sound card was found (no driver for it)")->icon = SI_SOUND;
    st_pslider("Volume", NULL, PF_VOLUME, 0, 100, "%")->enabled = ready;
    st_ptoggle("Mute", "No sound from the speakers", PF_MUTE)->enabled = ready;
    st_button("Test the speakers", "Plays a short sound", "Test", SA_SOUND_TEST, 0)->enabled = ready && audio_is_enabled();
    st_toggle("Sound card", "Off: no sound at all, as if it were unplugged", ready && audio_is_enabled(), SA_SOUND_CARD)->enabled = ready;
    st_head("Input");
    st_info("Microphone", !assistant_mic_wanted() ? "Not in use" : kernel_voice_bridge_connected()
                          ? "Host microphone, through the voice bridge" : "Not connected (start with make run-voice)")->icon = SI_MIC;
    if (assistant_enabled()) st_pslider("Volume of the AI's voice", NULL, PF_VOICEVOL, 0, 100, "%");
    st_head("Advanced");
    st_link("Troubleshoot common sound problems", "Checks the sound card, whether it is on, the volume and mute", SI_WRENCH,
            SA_TROUBLESHOOT)->external = 1;
}

static void st_page_notify(void)
{
    char a[96];
    st_hours_init();
    int sched = setting_get_int("dnd_sched", 0);
    st_head("Do not disturb");
    st_ptoggle("Do not disturb", "Pop-ups are hidden; notifications still go to the notification centre", PF_DND)->icon = SI_BELL;
    st_toggle("Turn on do not disturb automatically", "Every day, during the hours below", sched, SA_DND_SCHED);
    st_choice("From", NULL, st_hours, 24, setting_get_int("dnd_from", 22), SA_DND_FROM)->enabled = sched;
    st_choice("To", NULL, st_hours, 24, setting_get_int("dnd_to", 7), SA_DND_TO)->enabled = sched;
    st_toggle("Presentation mode", "Notifications stay quiet and the screen never turns off",
              setting_get_int("presentation", 0), SA_PRESENTATION);
    st_link("Focus", "A focus session turns on do not disturb for as long as it lasts", SI_FOCUS, SA_GO(SP_FOCUS));
    st_head("Pop-ups");
    st_pchoice("Keep notifications on the screen for", NULL, PF_NOTIFYSEC, SO_NOTIFY, SV_NOTIFY, 6);
    st_ptoggle("Read notifications aloud", "Each notification is spoken", PF_NARRATOR);
    snprintf(a, sizeof(a), "%d, %d not read yet", notifications_get_count(), notifications_get_unread_count());
    st_info("In the notification centre", a);
    st_button("Try it", "Sends a test notification", "Send", SA_NOTIFY_TEST, 0);
}

static void st_page_focus(void)
{
    int len = setting_get_int("focus_minutes", 30);
    st_hero(HERO_FOCUS);
    st_head("Focus session");
    st_choice("Session length", NULL, SO_FOCUS, 12, st_index_of(FOCUS_MIN, 12, len, 5), SA_FOCUS_LEN)->icon = SI_CLOCK;
    st_toggle("Turn on do not disturb", "Pop-ups stay hidden until the session ends", setting_get_int("focus_dnd", 1), SA_FOCUS_DND)->icon = SI_BELL;
    st_toggle("Play a sound when it ends", NULL, setting_get_int("focus_sound", 1), SA_FOCUS_SOUND)->icon = SI_SOUND;
    st_note("A notification says when the session is over. It keeps running when Settings is closed.");
}

static void st_page_power(void)
{
    static const char *const plan_desc[] = {
        "Screen off after 10 minutes; your brightness and lock time are kept",
        "Screen off after 2 minutes, lock after 5, brightness at most 70%",
        "The screen stays on, at full brightness",
    };
    char v[24] = "";
    prefs_get("power_plan", v, sizeof(v));
    int plan = !strcmp(v, "power_saver") ? 1 : !strcmp(v, "high_performance") ? 2 : 0;
    st_head("Power");
    st_pchoice("Power mode", plan_desc[plan], PF_PLAN, SO_PLAN, SV_PLAN, 3)->icon = SI_BOLT;
    st_head("Screen and lock");
    st_pchoice("Turn my screen off after", NULL, PF_SCREEN_OFF, SO_MIN, SV_MIN, 8)->icon = SI_SYSTEM;
    st_pchoice("Lock this PC after", "You sign in again to go on", PF_LOCK, SO_MIN, SV_MIN, 8)->icon = SI_LOCK;
    st_toggle("Presentation mode", "Notifications stay quiet and the screen never turns off",
              setting_get_int("presentation", 0), SA_PRESENTATION)->icon = SI_SYSTEM;
    st_head("Power options");
    st_button("Lock", "Show the sign-in screen", "Lock", SA_LOCK_NOW, 0)->icon = SI_LOCK;
    st_button("Sign out", "Close your apps and return to the sign-in screen", "Sign out", SA_SIGN_OUT, 0)->icon = SI_USER;
    st_button("Restart", "Saves your files, then restarts", "Restart", SA_RESTART, 0)->icon = SI_RESTART;
    st_button("Shut down", "Saves your files, then turns the PC off", "Shut down", SA_SHUTDOWN, 1)->icon = SI_POWER;
}

static void st_page_storage(void)
{
    char a[96], b[32], c[32];
    drive_info_t dr[8];
    int nd = storage_list(dr, 8);
    if (nd > 0) {
        uint64_t used = dr[0].total - dr[0].free;
        st_head(dr[0].name);
        st_fmt_size(used, b, sizeof(b)); st_fmt_size(dr[0].total, c, sizeof(c));
        snprintf(a, sizeof(a), "%s used of %s", b, c);
        st_fmt_size(dr[0].free, b, sizeof(b));
        st_row_t *r = st_bar(a, used, dr[0].total, "");
        snprintf(r->text, sizeof(r->text), "%s free", b);
        r->icon = SI_DISK;
        if (!st_scan.done) {
            st_note(st_scan.running ? "Working out what uses the space..." : "Open this page again to see what uses the space.");
        } else if (!st_searching) {
            int order[SC_COUNT], n = 0;
            uint64_t known = 0;
            for (int i = 0; i < SC_COUNT; i++) { known += st_scan.size[i]; if (st_scan.size[i]) order[n++] = i; }
            for (int i = 1; i < n; i++)                         /* largest first */
                for (int j = i; j > 0 && st_scan.size[order[j]] > st_scan.size[order[j - 1]]; j--) { int t = order[j]; order[j] = order[j - 1]; order[j - 1] = t; }
            for (int i = 0; i < n; i++) {
                int k = order[i];
                st_fmt_size(st_scan.size[k], b, sizeof(b));
                st_row_t *cr = st_bar(st_cats[k].name, st_scan.size[k], used ? used : 1, b);
                cr->icon = st_cats[k].icon;
                cr->id = SA_STORAGE0 + k;
                snprintf(cr->btn, sizeof(cr->btn), "%s", st_cats[k].desc);
            }
            if (used > known) {
                st_fmt_size(used - known, b, sizeof(b));
                st_row_t *cr = st_bar("System and other", used - known, used, b);
                cr->icon = SI_SYSTEM;
                snprintf(cr->btn, sizeof(cr->btn), "Kryzen OS itself and settings");
            }
            st_fmt_ago(st_scan.when, b, sizeof(b));
            snprintf(a, sizeof(a), "Measured %s", b);
            st_button("Refresh", a, "Refresh", SA_SCAN, 0)->enabled = !st_scan.running;
        }
    }
    st_head("Storage management");
    st_row_t *s = st_go_link(SP_SENSE);
    snprintf(s->btn, sizeof(s->btn), "%s", setting_get_int("ss_on", 0) ? "On" : "Off");
    if (st_scan.done) {                                  /* sizes come from the scan, not from walking the disk at each redraw */
        st_fmt_size(st_scan.size[SC_TEMP], b, sizeof(b));
        snprintf(a, sizeof(a), "%s in downloaded packages and temporary folders", b);
    } else snprintf(a, sizeof(a), "Downloaded packages and temporary folders");
    st_button("Temporary files", a, st_ss.running ? "Cleaning..." : "Clean up", SA_CLEAN_TEMP, 0)->enabled = !st_ss.running;
    st_rows[st_nrows - 1].icon = SI_BROOM;
    if (st_scan.done) {
        st_fmt_size(st_scan.size[SC_TRASH], b, sizeof(b));
        snprintf(a, sizeof(a), "%s of deleted files", b);
    } else snprintf(a, sizeof(a), "Deleted files you can still restore");
    st_button("Recycle Bin", a, "Empty", SA_EMPTY_TRASH, 0)->icon = SI_TRASH;
    st_head("Advanced storage settings");
    st_link("Disks & volumes", "Partitions, formatting and mounting (Disks)", SI_DISK, SA_OPEN_DISKS)->external = 1;
    st_link("Backup", "Copy your files to a USB drive", SI_BACKUP, SA_GO(SP_BACKUP));
    if (nd > 1) {
        st_head("Other drives");
        for (int i = 1; i < nd; i++) {
            st_fmt_size(dr[i].total - dr[i].free, b, sizeof(b)); st_fmt_size(dr[i].total, c, sizeof(c));
            char l[96];
            snprintf(l, sizeof(l), "%s (%s)", dr[i].name, dr[i].device[0] ? dr[i].device : "memory");
            snprintf(a, sizeof(a), "%s used of %s, %s%s", b, c, dr[i].fs, dr[i].read_only ? ", read-only" : "");
            st_bar(l, dr[i].total - dr[i].free, dr[i].total, a)->icon = dr[i].removable ? SI_USB : SI_DISK;
        }
    }
}

static void st_page_sense(void)
{
    char a[120], b[32], c[32];
    int on = setting_get_int("ss_on", 0);
    st_head("Cleanup of temporary files");
    st_toggle("Clean up temporary files by themselves", "Downloaded packages that are no longer needed, and temporary files a week old",
              setting_get_int("ss_temp", 1), SA_SENSE_TEMP)->icon = SI_BROOM;
    st_head("Automatic user content cleanup");
    st_toggle("Storage Sense", "Frees up space automatically: temporary files and old files in the Recycle Bin", on, SA_SENSE_ON)->icon = SI_DISK;
    st_head("Configure cleanup schedules");
    st_choice("Run Storage Sense", NULL, SO_SSFREQ, 4, setting_get_int("ss_freq", 0), SA_SENSE_FREQ)->enabled = on;
    st_choice("Delete files in my Recycle Bin if they have been there for over", NULL, SO_DAYS, 5,
              st_index_of(SS_DAYS, 5, setting_get_int("ss_trash_days", 30), 3), SA_SENSE_TRASH)->icon = SI_TRASH;
    st_choice("Delete files in my Downloads folder if they have not changed for more than", "They are deleted for good, not moved to the Recycle Bin",
              SO_DAYS, 5, st_index_of(SS_DAYS, 5, setting_get_int("ss_dl_days", 0), 0), SA_SENSE_DL)->icon = SI_DOWNLOAD;
    int64_t last = setting_get_int("ss_last", 0);
    st_fmt_ago(last, b, sizeof(b));
    st_fmt_size((uint64_t)setting_get_int("ss_freed_kb", 0) * 1024, c, sizeof(c));
    if (st_ss.running) snprintf(a, sizeof(a), "Cleaning up...");
    else if (last) snprintf(a, sizeof(a), "Last run %s: %s freed", b, c);
    else snprintf(a, sizeof(a), "Not run yet");
    st_row_t *r = st_button("Run Storage Sense now", a, st_ss.running ? "Running..." : "Run now", SA_SENSE_RUN, 0);
    r->enabled = !st_ss.running;
    r->primary = 1;
}

static void st_page_multitask(void)
{
    st_head("Snap windows");
    st_ptoggle("Snap windows", "Drag a window to the top edge to maximise it, or to a side to fill that half of the screen", PF_SNAP)->icon = SI_WINDOWS;
    st_note("Win+Left, Win+Right and Win+Up snap the active window from the keyboard either way.");
    st_head("Desktop");
    st_ptoggle("Show desktop icons", NULL, PF_ICONS)->icon = SI_SYSTEM;
    st_link("Keyboard shortcuts", "Every shortcut for windows and apps", SI_KEYBOARD, SA_GO(SP_ACCKEYS));
}

static void st_page_clipboard(void)
{
    size_t n = 0;
    const char *t = clipboard_get(&n);
    char a[64];
    st_head("Clipboard");
    snprintf(a, sizeof(a), "%u characters", (unsigned)n);
    st_info("Copied now", n ? a : "Nothing")->icon = SI_CLIP;
    if (n && t) {
        st_row_t *r = st_add(SR_TEXTAREA, "");
        size_t k = 0;
        for (size_t i = 0; i < n && k + 1 < sizeof(r->text); i++) r->text[k++] = (t[i] == '\n' || t[i] == '\r' || t[i] == '\t') ? ' ' : t[i];
        r->text[k] = 0;
    }
    st_button("Clear clipboard data", "Removes what is copied", "Clear", SA_CLEAR_CLIP, 0)->enabled = n > 0;
    st_note("Ctrl+C copies and Ctrl+V pastes in every app; only the latest copy is kept.");
}

static void st_page_developer(void)
{
    st_head("Host environments");
    st_toggle("Windows NT commands & registry", "dir, copy, tasklist, reg, regedit ... in the Terminal",
              setting_get_int("host_nt", 1), SA_HOST_NT)->icon = SI_TERMINAL;
    st_toggle("Debian Linux layer", "Linux programs, apt and dpkg", setting_get_int("host_linux", 1), SA_HOST_LINUX)->icon = SI_TERMINAL;
    st_head("Developer tools");
    st_link("Terminal", "Commands, scripts, apt and dpkg", SI_TERMINAL, SA_OPEN_TERMINAL)->external = 1;
    st_link("Registry Editor", "The settings database, as keys and values", SI_LIST, SA_OPEN_REGEDIT)->external = 1;
    st_link("Environment Variables", "PATH, proxy and other variables programs read", SI_CODE, SA_OPEN_ENV)->external = 1;
    st_go_link(SP_FEATURES);
}

static void st_page_recovery(void)
{
    st_head("Recovery options");
    st_button("Reset settings", "Settings, the AI's setup and the registry go back to their defaults. Accounts and files stay.",
              "Reset", SA_RESET1, 1)->icon = SI_RESTORE;
    st_button("Reset this PC", "Removes every account and its files, saved keys, logs and installed apps",
              "Reset PC", SA_RESET2, 1)->icon = SI_RESTORE;
    st_button("Reset and reinstall software", "As above, and unpacks the built-in Linux, Windows and Tor software again",
              "Reset PC", SA_RESET3, 1)->icon = SI_RESTORE;
    st_note("An administrator's password is asked for first. The PC restarts at once.");
    st_link("Fix problems without resetting", "Troubleshooters for the network, sound, keys and the clock", SI_WRENCH, SA_TROUBLESHOOT)->external = 1;
    st_link("Back up your files first", "Copy them to a USB drive", SI_BACKUP, SA_GO(SP_BACKUP));
    st_head("Restart");
    st_button("Restart now", "Saves your files and restarts", "Restart now", SA_RESTART, 0)->icon = SI_RESTART;
}

static void st_page_about(void)
{
    char a[96];
    uint64_t total, freef;
    pmm_get_stats(&total, &freef);
    st_hero(HERO_PC);
    st_head("Device specifications");
    setting_get("device_name", a, sizeof(a));
    st_field("Device name", "Shown on the network and in backups", a[0] ? a : "Kryzen-PC", 0, SA_DEVICE_NAME)->icon = SI_SYSTEM;
    sys_cpu_name(a, sizeof(a));
    st_info("Processor", a);
    snprintf(a, sizeof(a), "%u MB (%u MB in use)", (unsigned)(total >> 8), (unsigned)((total - freef) >> 8));
    st_info("Installed RAM", a);
    st_info("System type", "64-bit operating system, x86-64 processor");
    snprintf(a, sizeof(a), "%u x %u, 32-bit colour", fb_get_width(), fb_get_height());
    st_info("Display", a);
    st_button("Copy device specifications", "To paste them somewhere else", "Copy", SA_COPY_SPECS, 0)->icon = SI_CLIP;
    st_head("Kryzen OS specifications");
    st_info("Edition", "Kryzen OS 2026");
    st_info("Version", "2026, built " __DATE__);
    sys_format_uptime(a, sizeof(a));
    st_info("Running for", a);
    st_info("Author", "Chris Ryan Kent");
    st_head("Related");
    st_link("Device Manager", "Every device and its driver", SI_DEVICES, SA_OPEN_DEVMGR)->external = 1;
    st_link("Disks", "Drives, partitions and volumes", SI_DISK, SA_OPEN_DISKS)->external = 1;
}

/* ==========================================================================
 * Pages: Bluetooth & devices
 * ========================================================================== */
static void st_page_devices(void)
{
    st_head("Bluetooth");
    {
        char st[96], nm[64], addr[24], line[96];
        const char *kind;
        int rssi, host = host_bt_status(st, sizeof(st));
        int r = host == 1 ? 1 : bt_status(st, sizeof(st));
        if (r < 0) st_info("Bluetooth adapter", st_has_device(NULL, "Bluetooth") ? "Found, but it did not start" : "None found on this PC")->icon = SI_BT;
        else {
            st_info("Bluetooth adapter", st)->icon = SI_BT;
            int scanning = host == 1 ? host_bt_scanning() : bt_scanning();
            st_button("Devices nearby", scanning ? "Looking..." : "Look for phones, headsets, keyboards and other devices",
                      scanning ? "Looking..." : "Scan", SA_BT_SCAN, 0)->enabled = !scanning;
            if (host == 1) {
                for (int i = 0; i < 12 && host_bt_device(i, nm, sizeof(nm), addr, sizeof(addr)) == 0; i++) {
                    snprintf(line, sizeof(line), "%s", addr);
                    st_info(nm, line);
                }
                if (host_bt_scan_status()[0]) st_note(host_bt_scan_status());
                st_note("The QEMU device bridge uses the host Bluetooth controller. Scan starts only when you press Scan.");
            } else {
                for (int i = 0; i < 12 && bt_device(i, nm, sizeof(nm), addr, sizeof(addr), &kind, &rssi) == 0; i++) {
                    snprintf(line, sizeof(line), "%s, %s, signal %d dBm", kind, addr, rssi);
                    st_info(nm, line);
                }
                st_note("Nearby devices can be discovered. Pairing and Bluetooth profiles are not implemented by the native USB stack yet.");
            }
        }
    }
    st_head("Camera");
    {
        char status[160];
        camera_status(status, sizeof(status));
        st_info("Camera access", status);
        st_button("Camera", "Preview and save photos to Pictures/Camera", "Open", SA_OPEN_CAMERA, 0);
    }
    st_head("Devices");
    st_go_link(SP_ALLDEV);
    st_go_link(SP_PRINTERS);
    st_go_link(SP_MOUSE);
    st_go_link(SP_AUTOPLAY);
}

static void st_page_alldev(void)
{
    static dev_info_t d[48];
    static const char *const st_name[] = { "Working", "No driver", "Not working" };
    char a[120];
    int n = devmgr_list(d, 48);
    const char *types[16];
    int nt = 0;
    for (int i = 0; i < n && nt < 16; i++) {
        int seen = 0;
        for (int j = 0; j < nt; j++) if (!strcmp(types[j], d[i].type)) seen = 1;
        if (!seen) types[nt++] = d[i].type;
    }
    for (int t = 0; t < nt; t++) {
        st_head(types[t]);
        for (int i = 0; i < n; i++) {
            if (strcmp(d[i].type, types[t])) continue;
            snprintf(a, sizeof(a), "%s%s%s", st_name[d[i].state % 3], d[i].location[0] ? ", " : "", d[i].location);
            st_row_t *r = st_info(d[i].name, a);
            r->icon = !strcmp(types[t], "USB") ? SI_USB : !strcmp(types[t], "Network") ? SI_PLUG : !strcmp(types[t], "Display") ? SI_SYSTEM
                    : !strcmp(types[t], "Audio") ? SI_SOUND : !strcmp(types[t], "Storage") ? SI_DISK : SI_DEVICES;
        }
    }
    if (!n) st_note("No devices were found.");
    st_head("More");
    st_link("Device Manager", "Drivers, resources, turning devices off", SI_DEVICES, SA_OPEN_DEVMGR)->external = 1;
}

static void st_page_printers(void)
{
    char nm[64], langs[96];
    int can = 0, n = 0;
    st_head("Printers & scanners");
    for (int i = 0; usb_printer_info(i, nm, sizeof(nm), langs, sizeof(langs), &can) == 0; i++, n++)
        st_info(nm, can ? "Ready to print text" : "Connected; it needs IPP over USB, which is not supported yet")->icon = SI_PRINTER;
    if (!n) st_info("Printers", "None connected. A USB printer shows up here when it is plugged in.")->icon = SI_PRINTER;
    else st_button("Print a test page", "A page of text, to check the printer works", "Print", SA_PRINT_TEST, 0);
    st_note("Notepad prints with Ctrl+P. Scanners and network printers are not supported yet.");
}

static void st_page_mouse(void)
{
    st_head("Mouse");
    st_pchoice("Primary mouse button", NULL, PF_MSWAP, SO_BUTTON, SV_ONOFF, 2)->icon = SI_MOUSE;
    st_pchoice("Mouse pointer speed", NULL, PF_MSPEED, SO_SPEED, SV_SPEED, 4);
    st_pslider("Double-click speed", "Two clicks closer together than this make a double-click", PF_DBL, 200, 900, " ms");
    st_head("Scrolling");
    st_pchoice("Lines to scroll at a time", "With the mouse wheel", PF_SCROLL, SO_SCROLL, SV_SCROLL, 4);
    st_head("Related settings");
    st_link("Additional mouse settings", "Control Panel > Mouse", SI_MOUSE, SA_MOUSE_CP)->external = 1;
}

static void st_page_autoplay(void)
{
    static dev_info_t d[48];
    char a[96], b[32], c[32];
    st_head("AutoPlay");
    st_ptoggle("Use AutoPlay for all media and devices", "Open This PC when a USB drive is plugged in", PF_AUTOPLAY)->icon = SI_PLAY;
    st_head("USB devices");
    int n = devmgr_list(d, 48), usb = 0;
    for (int i = 0; i < n; i++) {
        if (strcmp(d[i].type, "USB") || !strncmp(d[i].name, "USB host", 8)) continue;
        snprintf(a, sizeof(a), "%s%s%s", d[i].location, d[i].location[0] ? ", " : "", d[i].state == 0 ? "working" : "no driver");
        st_info(d[i].name, a)->icon = SI_USB;
        usb++;
    }
    if (!usb) st_info("USB devices", "Nothing plugged in")->icon = SI_USB;
    drive_info_t dr[8];
    int nd = storage_list(dr, 8), rem = 0;
    for (int i = 0; i < nd; i++) {
        if (!dr[i].removable) continue;
        if (!rem++) st_head("Removable drives");
        st_fmt_size(dr[i].total - dr[i].free, b, sizeof(b)); st_fmt_size(dr[i].total, c, sizeof(c));
        snprintf(a, sizeof(a), "%s used of %s, %s", b, c, dr[i].fs);
        st_bar(dr[i].name, dr[i].total - dr[i].free, dr[i].total, a)->icon = SI_USB;
    }
}

/* ==========================================================================
 * Pages: Network & internet
 * ========================================================================== */
static void st_net_load(void)
{
    if (sg.net_loaded) return;
    net_info_t ni;
    net_config_t c;
    net_get_info(&ni);
    net_config_get(&c);
    sg.ip_static = c.use_static;
    sg.dns_manual = c.dns != 0;
    net_format_ip(c.use_static ? c.ip : ni.ip, sg.ip, sizeof(sg.ip));
    net_format_ip(c.use_static ? c.mask : ni.mask, sg.mask, sizeof(sg.mask));
    net_format_ip(c.use_static ? c.gateway : ni.gateway, sg.gw, sizeof(sg.gw));
    net_format_ip(c.dns ? c.dns : ni.dns, sg.dns, sizeof(sg.dns));
    sg.net_loaded = 1;
}

static void st_px_load(void)
{
    if (sg.px_loaded) return;
    char v[128] = "";
    reg_get_text("HKCU\\Environment", "http_proxy", v, sizeof(v));
    sg.px_on = v[0] != 0;
    const char *p = strstr(v, "://");
    snprintf(sg.px_addr, sizeof(sg.px_addr), "%s", p ? p + 3 : v);
    size_t l = strlen(sg.px_addr);
    if (l && sg.px_addr[l - 1] == '/') sg.px_addr[l - 1] = 0;
    v[0] = 0;
    reg_get_text("HKCU\\Environment", "no_proxy", v, sizeof(v));
    snprintf(sg.px_bypass, sizeof(sg.px_bypass), "%s", v[0] ? v : "localhost,127.0.0.1");
    sg.px_loaded = 1;
}

static const char *st_net_state(const net_info_t *ni)
{
    return !ni->adapter ? "No network adapter" : !net_adapter_enabled() ? "Adapter turned off" : net_is_offline() ? "Airplane mode"
         : !ni->link ? "Cable unplugged" : ni->configured ? "Connected" : "Getting an address...";
}

static void st_page_network(void)
{
    net_info_t ni;
    net_get_info(&ni);
    st_hero(HERO_NET);
    st_ptoggle("Airplane mode", "Stops all network traffic", PF_AIRPLANE)->icon = SI_PLANE;
    st_row_t *r = st_go_link(SP_ETHERNET);
    snprintf(r->btn, sizeof(r->btn), "%s", st_net_state(&ni));
    st_info("Wi-Fi", st_has_device("Network", "Wireless") ? "An adapter was found, but there is no Wi-Fi driver yet" : "No Wi-Fi adapter on this PC")->icon = SI_GLOBE;
    st_px_load();
    r = st_go_link(SP_PROXY);
    snprintf(r->btn, sizeof(r->btn), "%s", sg.px_on ? "On" : "Off");
    st_link("Firewall & network protection", fw_enabled() ? "The firewall is on" : "The firewall is off", SI_WALL, SA_GO(SP_FIREWALL));
    st_go_link(SP_ADVNET);
    st_note("In a virtual machine the internet comes through Ethernet: the host PC's Wi-Fi is shared with it.");
}

static void st_page_ethernet(void)
{
    net_info_t ni;
    char a[64], b[64];
    net_get_info(&ni);
    st_net_load();
    st_head("Status");
    st_info("Connection", st_net_state(&ni))->icon = SI_PLUG;
    st_button("Renew the address", "Ask the network (DHCP) for an address again", "Renew", SA_RENEW, 0)->enabled = ni.adapter && !net_is_static();
    st_head("IP settings");
    st_choice("IP assignment", NULL, SO_IPMODE, 2, sg.ip_static, SA_IP_MODE);
    st_field("IP address", NULL, sg.ip, 0, SA_IP_ADDR)->enabled = sg.ip_static;
    st_field("Subnet mask", NULL, sg.mask, 0, SA_IP_MASK)->enabled = sg.ip_static;
    st_field("Gateway", NULL, sg.gw, 0, SA_IP_GW)->enabled = sg.ip_static;
    st_choice("DNS server assignment", NULL, SO_IPMODE, 2, sg.dns_manual, SA_DNS_MODE);
    st_field("Preferred DNS", NULL, sg.dns, 0, SA_DNS_ADDR)->enabled = sg.dns_manual;
    st_row_t *r = st_button("Save these settings", "Used at once and after every restart", "Save", SA_IP_SAVE, 0);
    r->primary = 1;
    st_head("Properties");
    net_format_ip(ni.ip, a, sizeof(a)); net_format_ip(ni.mask, b, sizeof(b));
    st_info("IPv4 address", ni.configured ? a : "None yet");
    st_info("Subnet mask", ni.configured ? b : "-");
    net_format_ip(ni.gateway, a, sizeof(a)); net_format_ip(ni.dns, b, sizeof(b));
    st_info("Default gateway", ni.configured ? a : "-");
    st_info("DNS server", ni.configured ? b : "-");
    snprintf(a, sizeof(a), "%02X-%02X-%02X-%02X-%02X-%02X", ni.mac[0], ni.mac[1], ni.mac[2], ni.mac[3], ni.mac[4], ni.mac[5]);
    st_info("Physical address (MAC)", ni.adapter ? a : "-");
    st_dev_name("Network", a, sizeof(a), "None");
    st_info("Adapter", a);
    st_button("Copy the properties", NULL, "Copy", SA_COPY_NET, 0);
}

static void st_page_proxy(void)
{
    st_px_load();
    st_head("Manual proxy setup");
    st_toggle("Use a proxy server", "For Linux and Windows programs started from now on", sg.px_on, SA_PX_ON)->icon = SI_GLOBE;
    st_field("Address and port", "For example 192.168.1.10:3128", sg.px_addr, 0, SA_PX_ADDR)->enabled = sg.px_on;
    st_field("Don't use it for", "Addresses separated by commas", sg.px_bypass, 0, SA_PX_BYPASS)->enabled = sg.px_on;
    st_row_t *r = st_button("Save", "Kept in your account's environment variables (http_proxy, https_proxy)", "Save", SA_PX_SAVE, 0);
    r->primary = 1;
    st_note("Programs read the proxy when they start; ones already running keep what they had.");
}

static void st_page_advnet(void)
{
    net_info_t ni;
    char a[96];
    net_get_info(&ni);
    st_head("Network adapters");
    st_dev_name("Network", a, sizeof(a), "Ethernet adapter");
    if (ni.adapter) st_toggle(a, "Off: no traffic at all, as if unplugged", net_adapter_enabled(), SA_ADAPTER)->icon = SI_PLUG;
    else st_info("Network adapters", "None supported was found")->icon = SI_PLUG;
    st_head("Data usage");
    snprintf(a, sizeof(a), "%u received, %u sent", (unsigned)ni.rx_frames, (unsigned)ni.tx_frames);
    st_info("Packets since start-up", a)->icon = SI_NODES;
    st_head("More settings");
    st_button("Hardware and connection properties", "Copies everything about the connection", "Copy", SA_COPY_NET, 0)->icon = SI_INFO;
    st_link("Network troubleshooter", "Checks the adapter, address, router, names and the internet", SI_WRENCH, SA_NET_TEST)->external = 1;
    st_button("Network reset", "Automatic address and DNS, no proxy, airplane mode off, adapter on", "Reset now", SA_NET_RESET, 1)->icon = SI_RESTORE;
}

/* ==========================================================================
 * Pages: Personalization
 * ========================================================================== */
static void st_page_personal(void)
{
    st_hero(HERO_LOOK);
    st_go_link(SP_BACKGROUND);
    st_go_link(SP_COLORS);
    st_go_link(SP_THEMES);
    st_go_link(SP_TASKBAR);
    st_link("Fonts", "Install and remove fonts (Control Panel > Fonts)", SI_DOC, SA_FONTS)->external = 1;
}

static void st_page_background(void)
{
    char a[200];
    int st = wallpaper_style();
    st_add(SR_WALLS, "Personalise your background")->value = st;
    if (st == WP_BLOOM) st_pchoice("Bloom colours", NULL, PF_BLOOM, SO_BLOOM, SV_BLOOM, 6);
    if (st == WP_SOLID || st == WP_PICTURE) {
        char c[16] = "";
        prefs_get("wallpaper_color", c, sizeof(c));
        st_row_t *r = st_add(SR_SWATCH, st == WP_SOLID ? "Choose your background colour" : "Colour around the picture");
        r->opts = SOPT_COLORS; r->colors = COLOR_RGB; r->nopts = 9; r->id = SA_COLOR0; r->value = -1;
        for (int i = 0; i < 9; i++) if (!strcmp(c, COLOR_HEX[i])) r->value = i;
    }
    if (st == WP_PICTURE) st_pchoice("Choose a fit for your desktop image", NULL, PF_FIT, SO_FIT, SV_FIT, 5);
    setting_get("wallpaper_picture", a, sizeof(a));
    st_field("Picture file", "PNG, JPEG or BMP, for example /kryzen/data/Pictures/beach.jpg", a, 0, SA_PICTURE)->icon = SI_IMAGE;
    if (wallpaper_last_error()[0]) st_note(wallpaper_last_error());
    st_link("Browse photos", "Open a picture in Photos and choose Set as wallpaper", SI_IMAGE, SA_OPEN_PHOTOS)->external = 1;
}

static void st_page_colors(void)
{
    int mode = (int)theme_get_mode();
    st_head("Colours");
    st_row_t *r = st_choice("Choose your mode", "Light or dark colours for Kryzen OS and its apps", SO_MODE, 2,
                            mode == THEME_DARK ? 0 : mode == THEME_LIGHT ? 1 : -1, SA_PF(PF_THEME));
    r->vals = SV_MODE;
    r->icon = SI_PALETTE;
    if (mode == THEME_HIGH_CONTRAST) snprintf(r->btn, sizeof(r->btn), "High contrast");
    st_ptoggle("Transparency effects", "Windows and surfaces appear slightly see-through", PF_TRANSP)->icon = SI_WINDOWS;
    static uint32_t accent_rgb[7];
    accent_rgb[0] = g_palettes[mode][TC_ACCENT];
    for (int i = 1; i < 7; i++) accent_rgb[i] = g_accents[i];
    st_row_t *s = st_add(SR_SWATCH, "Accent colour");
    s->opts = SOPT_ACCENT; s->colors = accent_rgb; s->nopts = 7; s->id = SA_ACCENT0;
    s->value = setting_get_int("accent", 0);
    st_link("Contrast themes", "High contrast colours for low vision", SI_CONTRAST, SA_GO(SP_CONTRAST));
}

static void st_page_themes(void)
{
    st_head("Current theme");
    st_add(SR_THEMES, "Themes");
    st_note("A theme sets the background, dark or light mode and the accent colour together; change any of them afterwards.");
    st_head("Related settings");
    st_go_link(SP_BACKGROUND);
    st_go_link(SP_COLORS);
}

static void st_page_taskbar(void)
{
    st_head("Taskbar behaviours");
    st_pchoice("Taskbar alignment", NULL, PF_ALIGN, SO_ALIGN, SV_ALIGN, 2)->icon = SI_TASKBAR;
    st_ptoggle("24-hour clock", "Otherwise the clock shows AM and PM", PF_CLOCK24)->icon = SI_CLOCK;
    st_ptoggle("Show seconds in the clock", NULL, PF_SECONDS);
    st_ptoggle("Show desktop icons", NULL, PF_ICONS);
    if (st_searching) return;
    st_head("Pinned to the taskbar");
    for (int i = 0; i < desktop_app_builtin_count() && i < 40; i++) {
        desktop_app_t *app = desktop_app_get(i);
        if (!app || (!strcmp(desktop_app_key(i), "JARVIS") && !assistant_enabled())) continue;
        st_toggle(app->name, NULL, taskbar_is_pinned(i), SA_PIN0 + i);
    }
}

/* ==========================================================================
 * Pages: Apps
 * ========================================================================== */
static void st_page_apps(void)
{
    st_go_link(SP_INSTALLED);
    st_go_link(SP_DEFAULTS);
    st_go_link(SP_STARTUP);
    st_go_link(SP_FEATURES);
    st_link("Get apps", "Install Kryzen apps and Debian software (Apps)", SI_DOWNLOAD, SA_OPEN_STORE)->external = 1;
}

static pkg_info_t st_pkgs[16];
static int st_npkgs;
static void st_page_installed(void)
{
    char a[176], b[24];
    st_field("Search apps", NULL, sg.app_filter, 0, SA_APP_FILTER)->icon = SI_SEARCH;
    st_choice("Sort by", NULL, SO_SORT, 2, sg.app_sort, SA_APP_SORT);
    if (st_searching) return;
    const char *q = sg.app_filter;
    int admin = user_is_admin();

    st_npkgs = pkg_list(st_pkgs, 16);
    int order[16];
    for (int i = 0; i < st_npkgs; i++) order[i] = i;
    for (int i = 1; i < st_npkgs; i++)
        for (int j = i; j > 0 && (sg.app_sort ? st_pkgs[order[j]].bytes > st_pkgs[order[j - 1]].bytes
                                              : strcmp(st_pkgs[order[j]].title, st_pkgs[order[j - 1]].title) < 0); j--) {
            int t = order[j]; order[j] = order[j - 1]; order[j - 1] = t;
        }
    st_head("Kryzen apps");
    int shown = 0;
    for (int k = 0; k < st_npkgs; k++) {
        pkg_info_t *p = &st_pkgs[order[k]];
        if (!st_lower_has(p->title, q) && !st_lower_has(p->name, q)) continue;
        st_fmt_size(p->bytes, b, sizeof(b));
        snprintf(a, sizeof(a), "%s  |  version %s  |  %s", b, p->version, p->publisher[0] ? p->publisher : "unknown publisher");
        st_row_t *r = st_button(p->title, a, "Uninstall", SA_PKG_DEL0 + order[k], 1);
        r->enabled = admin;
        r->icon = SI_APPS;
        shown++;
    }
    if (!shown) st_note(st_npkgs ? "None match the search." : "No apps installed from .jpk packages.");

    st_head("Linux apps");
    shown = 0;
    int nl = lxapps_count();
    for (int i = 0; i < nl && i < 400 && st_nrows < ST_MAX_ROWS - 60; i++) {
        lxapp_t *x = lxapps_get(i);
        if (!x || (!st_lower_has(x->name, q) && !st_lower_has(x->generic, q) && !st_lower_has(x->bin, q))) continue;
        snprintf(a, sizeof(a), "%s", x->comment[0] ? x->comment : x->generic[0] ? x->generic : x->bin);
        st_row_t *r = st_button(x->name, a, st_own.running && !strcmp(st_own.id, x->id) ? "Looking..." : "Uninstall", SA_LX_DEL0 + i, 1);
        r->enabled = admin && !st_apt_job && !st_own.running;
        r->icon = SI_TERMINAL;
        shown++;
    }
    if (!shown) st_note(nl ? "None match the search." : "No Linux apps with a desktop entry are installed.");

    {
        static char wl[4096];
        int n = windows_programs(wl, sizeof(wl)), k = 0, w = 0;
        if (n > 0) st_head("Windows programs");
        for (char *l = wl; n > 0 && *l && k < 60; k++) {
            char *e = strchr(l, '\n');
            if (e) *e = 0;
            char *tab = strchr(l, '\t');
            if (tab) {
                *tab = 0;
                if (st_lower_has(l, q)) { st_button(l, "Windows program (Wine)", "Open", SA_WIN_OPEN0 + k, 0)->icon = SI_WINDOWS; w++; }
            }
            l = e ? e + 1 : l + strlen(l);
        }
        if (n > 0 && !w) st_note("None match the search.");
    }

    st_head("Debian packages");
    if (st_apt_n < 0) st_apt_load(sg.app_sort);
    if (st_apt_job) {
        snprintf(a, sizeof(a), "Removing %s... progress shows in the Terminal.", st_apt_job_name);
        st_note(a);
    }
    uint64_t total = 0;
    for (int i = 0; i < st_apt_n; i++) total += st_apt[i].size_kb;
    st_fmt_size(total * 1024, b, sizeof(b));
    snprintf(a, sizeof(a), "%d packages, %s", st_apt_n, b);
    st_info("Installed", a)->icon = SI_LIST;
    int matched = 0;
    shown = 0;
    int limit = sg.app_shown > 0 ? sg.app_shown : 25;
    for (int k = 0; k < st_apt_n; k++) {
        apt_installed_t *p = &st_apt[st_apt_order[k]];
        if (q[0] && !st_lower_has(p->name, q) && !st_lower_has(p->summary, q)) continue;
        matched++;
        if (shown >= limit || st_nrows > ST_MAX_ROWS - 4) continue;
        st_fmt_size((uint64_t)p->size_kb * 1024, b, sizeof(b));
        snprintf(a, sizeof(a), "%s  |  %s  |  %s", b, p->version, p->summary);
        st_row_t *r = st_button(p->name, a, p->required ? "Required" : "Uninstall", SA_DEB_DEL0 + st_apt_order[k], !p->required);
        r->enabled = !p->required && admin && !st_apt_job;
        shown++;
    }
    if (matched > shown) {
        snprintf(a, sizeof(a), "%d more", matched - shown);
        st_button(a, "Search narrows the list", "Show more", SA_APP_MORE, 0);
    }
    if (!admin) st_note("Only an administrator can uninstall apps.");
}

/* apps a file type can open with */
static char st_open_names[40][48];
static const char *st_open_ptr[40];
static int st_open_n;
static char st_assoc_ext[64][20];
static int st_assoc_n;
static void st_open_list(void)
{
    static const char *const fixed[] = { "Notepad", "Photos", "Tor Browser", "Apps", "Registry Editor", "Windows programs",
                                         "Microsoft Word", "Microsoft Excel", "Microsoft PowerPoint" };
    st_open_n = 0;
    for (size_t i = 0; i < sizeof(fixed) / sizeof(fixed[0]); i++) snprintf(st_open_names[st_open_n++], 48, "%s", fixed[i]);
    int n = desktop_app_count();
    for (int i = 0; i < n && st_open_n < 40; i++) {
        char about[8];
        if (desktop_app_kind(i, about, sizeof(about)) != DESKTOP_APP_LINUX) continue;
        desktop_app_t *app = desktop_app_get(i);
        if (app && app->name) snprintf(st_open_names[st_open_n++], 48, "%s", app->name);
    }
    for (int i = 0; i < st_open_n; i++) st_open_ptr[i] = st_open_names[i];
}

static void st_page_defaults(void)
{
    st_head("Set a default for a file type");
    st_field("Add a file type", "For example .odt; it opens in Notepad until you choose an app", "", 0, SA_ASSOC_ADD)->icon = SI_DOC;
    if (st_searching) return;
    st_open_list();
    int hk = reg_open_key("HKCR", 0);
    st_assoc_n = 0;
    for (int i = 0; hk >= 0 && st_assoc_n < 64 && st_nrows < ST_MAX_ROWS - 4; i++) {
        int k = reg_key_child(hk, i);
        if (k < 0) break;
        const char *nm = reg_key_name(k);
        if (!nm || nm[0] != '.') continue;
        char app[48] = "", path[64];
        snprintf(path, sizeof(path), "HKCR\\%s", nm);
        reg_get_text(path, "", app, sizeof(app));
        int cur = -1;
        for (int j = 0; j < st_open_n; j++) if (!strcmp(st_open_names[j], app)) cur = j;
        snprintf(st_assoc_ext[st_assoc_n], sizeof(st_assoc_ext[0]), "%s", nm);
        char label[40];
        snprintf(label, sizeof(label), "%s files", nm);
        st_row_t *r = st_choice(label, NULL, st_open_ptr, st_open_n, cur, SA_ASSOC0 + st_assoc_n);
        if (cur < 0 && app[0]) snprintf(r->btn, sizeof(r->btn), "%s", app);
        r->icon = SI_DOC;
        st_assoc_n++;
    }
}

static void st_page_startup(void)
{
    st_head("Startup apps");
    st_note("Apps that open by themselves after you sign in.");
    if (st_searching) return;
    for (int i = 0; i < desktop_app_builtin_count() && i < 40; i++) {
        desktop_app_t *app = desktop_app_get(i);
        char key[48];
        if (!app) continue;
        snprintf(key, sizeof(key), "startup_%s", desktop_app_key(i));
        if (!strcmp(desktop_app_key(i), "JARVIS") && !assistant_enabled()) continue;   /* the AI is off */
        st_toggle(app->name, NULL, setting_get_int(key, 0), SA_STARTUP0 + i)->icon = SI_BOLT;
    }
}

static void st_page_features(void)
{
    char m[120];
    st_head("Kryzen OS features");
    st_toggle("Windows commands and registry", "dir, copy, tasklist, reg ... in the Terminal", setting_get_int("host_nt", 1), SA_HOST_NT)->icon = SI_TERMINAL;
    st_toggle("Debian Linux layer", "Linux programs, apt and dpkg", setting_get_int("host_linux", 1), SA_HOST_LINUX)->icon = SI_TERMINAL;
    st_head("Built-in software");
    int ls = layers_state(m, sizeof(m));
    if (layers_present()) {
        st_row_t *r = st_button("Linux, Windows and Tor software", ls == LAYERS_READY ? "Unpacked and ready" : m[0] ? m : "Not unpacked yet",
                                ls == LAYERS_READY ? "Installed" : "Install", SA_LAYERS_INSTALL, 0);
        r->enabled = ls != LAYERS_READY && ls != LAYERS_INSTALLING && user_is_admin();
        r->icon = SI_PUZZLE;
    }
    int ws = windows_state(m, sizeof(m));
    static const char *const wsn[] = { "Not installed", "Installing...", "Installed", "Running", "Failed" };
    st_row_t *r = st_button("Windows programs (Wine)", ws == WIN_INSTALLING && m[0] ? m : wsn[ws >= 0 && ws < 5 ? ws : 0],
                            windows_installed() ? "Installed" : "Install", SA_WIN_INSTALL, 0);
    r->enabled = !windows_installed() && ws != WIN_INSTALLING && user_is_admin();
    r->icon = SI_WINDOWS;
    int ts = torbrowser_state(m, sizeof(m));
    r = st_button("Tor Browser", ts == TB_INSTALLING && m[0] ? m : torbrowser_installed() ? "Installed" : "Not installed",
                  torbrowser_installed() ? "Open" : "Install", torbrowser_installed() ? SA_TOR_OPEN : SA_TOR_INSTALL, 0);
    r->enabled = ts != TB_INSTALLING;
    r->icon = SI_GLOBE;
}

/* ==========================================================================
 * Page: the AI
 * ========================================================================== */
static void st_page_ai(void)
{
    char a[160];
    int on = assistant_enabled();
    st_head("AI");
    if (kernel_safe_mode()) { st_note("Safe Mode: the AI is not available. Restart normally to use it."); return; }
    st_toggle("AI", on ? "On: it can open and use apps, manage files, settings, processes and resources"
                       : "Off: this PC runs on its own; no AI has access to anything", on, SA_AI_ON)->icon = SI_AI;
    if (!on) st_note("Kryzen OS works fully without an AI. Turn it on whenever you want one to run this PC: it then gets access to everything on it, the way you choose below.");
    st_head(on ? "Name and voice" : "Set it up first (you can change all of this later)");
    st_field(assistant_has_name() ? "Name" : "1. Name it (required)",
             assistant_has_name() ? "The AI uses this name in greetings; saying it before a request is optional"
                                  : "Choose a name for the AI; it does not have to be said before requests",
             assistant_has_name() ? assistant_name() : "", 0, SA_AI_NAME)->icon = SI_USER;
    st_row_t *v = st_choice("Voice", NULL, SO_VOICE, 2, assistant_voice_female(), SA_AI_VOICE);
    v->icon = SI_SPEECH;
    st_button("Hear the voice", "A short sample in the chosen voice", "Play", SA_AI_PREVIEW, 0);
    if (on) st_slider("Voice volume", NULL, setting_get_int("voice_volume", 100), 0, 100, "%", SA_VOICE_VOL);
    st_head("Voice commands");
    snprintf(a, sizeof(a), "Speak naturally; no wake word is needed. The microphone stays active while this is on");
    st_toggle("Voice commands", a, setting_get_int("voice_input", 0), SA_VOICE_IN)->icon = SI_MIC;
    if (setting_get_int("voice_input", 0))
        st_info("Microphone", kernel_voice_bridge_connected() ? "Host microphone, through the voice bridge" : "Not connected (start with make run-voice)");
    if (on) {
        st_head("Voice sign-in");
        if (account_has_password() || account_has_pin())
            st_note(sg.verified ? "Identity confirmed for this session." : "You will be asked for your current PIN or password first.");
        st_field("Spoken passphrase", "Said on the sign-in screen; three or more words others will not guess", "", 1, SA_VOICE)->icon = SI_KEY;
        if (account_has_voice()) st_button("Remove passphrase", "Turn off voice sign-in", "Remove", SA_VOICE_DEL, 1);
        st_note("Small mishearings are tolerated. It works while the AI is on; with the AI off the sign-in screen does not listen.");
    }
    st_toggle("Open when I sign in", "Show the AI's window after each sign-in", setting_get_int("startup_JARVIS", 0), SA_AI_STARTUP);
    st_head("What it may do");
    st_toggle("Confirm every change", "Also ask before routine changes. Risky actions always need approval.", ai_tools_ask_first(), SA_AI_ASK)->icon = SI_SHIELD;
    st_toggle("Internet search", "Your questions may be sent to a web search engine", setting_get_int("ai_web", 1), SA_AI_WEB)->icon = SI_GLOBE;
    st_head("Memory");
    st_toggle("Remember things about me", "Preferences, projects and how you like things done, kept for next time",
              ai_memory_enabled(), SA_AI_MEM)->icon = SI_HISTORY;
    {
        int n = ai_memory_count();
        if (n == 0) snprintf(a, sizeof(a), "Nothing remembered yet");
        else if (n == 1) snprintf(a, sizeof(a), "1 thing remembered");
        else snprintf(a, sizeof(a), "%d things remembered", n);
        st_info("Stored", a);
        st_note("See it all with \"memory\" in the Terminal; \"memory forget <number>\" removes one line.");
        if (n) st_button("Delete what it remembers", "Everything the AI has remembered about you", "Delete", SA_AI_MEM_CLEAR, 1);
    }
    st_head("Record of what it did");
    {
        int done = 0, failed = 0, refused = 0;
        ai_history_counts(&done, &failed, &refused);
        snprintf(a, sizeof(a), "%d finished, %d could not be done, %d refused", done, failed, refused);
        st_info("This session", a);
        st_note("Every action is filed, approvals and refusals included. See it with \"actions\" in the Terminal.");
        st_button("Delete the record", "The filed history of the AI's actions", "Delete", SA_AI_ACT_CLEAR, 1);
    }
    st_head("Online model");
    int online = ai_online_enabled(), prov = setting_get_int("ai_online_provider", 0);
    if (prov < 0 || prov > 4) prov = 0;
    int automatic = ai_online_auto();
    st_toggle("Use an online model", "When this PC is online an online model runs it; offline, the built-in model does",
              online, SA_AI_ONLINE)->icon = SI_GLOBE;
    if (online) {
        char val[96], lbl[176];
        int is_local = !automatic && prov == 4;
        st_choice("Provider", NULL, SO_PROVIDER, 3, automatic ? 0 : is_local ? 2 : 1, SA_AI_PROVIDER);
        if (automatic) {
            snprintf(lbl, sizeof(lbl), "%s%s", ai_online_provider_label(),
                     ai_online_builtin() ? " (Gemini key built into this OS)" : "");
            st_info("In use", lbl);
            st_note("Gemini is the only online service. The local model can take over when enabled.");
        } else if (is_local) {
            st_info("In use", "The local Ollama model");
            st_note("This choice keeps requests on this PC and uses the local model settings below.");
        } else {
            int has_key = secret_has("online_key_google");
            snprintf(lbl, sizeof(lbl), "Gemini API key");
            st_field(lbl, has_key ? "Yours is saved; type a new one to replace it, or save it empty to remove it"
                              : ai_online_has_builtin(1) ? "The built-in key is in use; type yours to use it instead" : "Needed to use it",
                     "", 1, SA_AI_OKEY)->icon = SI_KEY;
            st_note("Get a key at aistudio.google.com (Get API key).");
            st_note("It belongs to your account, is stored encrypted on this PC, is sent only to the provider and is never shown again.");
        }
        if (!is_local) {
            setting_get("ai_online_model", val, sizeof(val));
            st_field("Model", "Empty: Gemini chooses a suitable model automatically", val, 0, SA_AI_OMODEL);
        }
        int speech_possible = !is_local;
        st_toggle("Online voice", !speech_possible ? "Gemini online voice needs the Gemini provider"
                  : "Gemini hears voice commands and speaks replies; the built-in voice is used offline",
                  ai_online_speech_enabled() && speech_possible, SA_AI_OSPEECH)->enabled = speech_possible;
        st_info("Online model", ai_online_status());
        st_note("While it is on, your requests, and what the AI reads on screen, in files and in the Terminal to carry them out, are sent to the provider. Airplane mode keeps everything on this PC.");
        if (ai_online_speech_enabled() && speech_possible)
            st_note("With Gemini online voice, microphone audio is sent to Gemini for transcription; every recognized utterance can be handled directly without saying the AI's name.");
    }
    st_head("Local model (Ollama)");
    {
        char val[160];
        st_toggle("Use a local model", "Answers when no online model can: offline, out of credit, or refused",
                  setting_get_int("ai_local", 0), SA_AI_LOCAL)->icon = SI_SYSTEM;
        setting_get("ai_local_url", val, sizeof(val));
        st_field("Address", "Empty: http://127.0.0.1:11434/v1, Ollama in this PC's Linux layer", val, 0, SA_AI_LURL);
        setting_get("ai_local_model", val, sizeof(val));
        st_field("Model", "Empty: the best one installed; \"kryzen\" if it is there", val, 0, SA_AI_LMODEL);
        st_note("Ollama on another computer: http://<its address>:11434/v1 (start it with OLLAMA_HOST=0.0.0.0). In QEMU, the computer running QEMU is http://10.0.2.2:11434/v1. Set the model up there with tools/ollama/setup.sh; nothing you say leaves your own network.");
    }
    if (on) {
        st_head("Status");
        st_info("Language model", ai_host_online() ? ai_host_model() : ai_host_loading() ? "Starting..." : "Offline (built-in commands)");
        st_button("Conversation", "Forget everything said so far", "Clear", SA_CLEAR_HISTORY, 0);
    }
}

/* ==========================================================================
 * Pages: Accounts
 * ========================================================================== */
static void st_page_accounts(void)
{
    st_hero(HERO_USER);
    st_go_link(SP_YOURINFO);
    st_go_link(SP_SIGNIN);
    st_go_link(SP_USERS);
    st_row_t *r = st_go_link(SP_BACKUP);
    int64_t last = setting_get_int("fh_last", 0);
    char b[32];
    st_fmt_ago(last, b, sizeof(b));
    if (last) snprintf(r->btn, sizeof(r->btn), "Last: %s", b);
}

static void st_page_yourinfo(void)
{
    st_hero(HERO_USER);
    st_head("Account settings");
    st_field("Name", "Shown on the sign-in screen and in Start", account_name(), 0, SA_NAME)->icon = SI_USER;
    st_info("Account type", user_is_admin() ? "Administrator: can manage users, disks, devices and apps" : "Standard user");
    st_info("Account", "Local account: everything stays on this PC");
    st_go_link(SP_SIGNIN);
}

static void st_page_signin(void)
{
    char m[160];
    st_head("Ways to sign in");
    if (account_has_password() || account_has_pin())
        st_note(sg.verified ? "Identity confirmed for this session." : "You will be asked for your current PIN or password first.");
    st_field("Password", account_has_password() ? "Set: type a new one to change it" : "Not set: type one to require it",
             "", 1, SA_PASSWORD)->icon = SI_KEY;
    if (account_has_password()) st_button("Remove the password", "Sign in without a password", "Remove", SA_PASSWORD_DEL, 1);
    st_field("PIN (4-12 digits)", account_has_pin() ? "Set: type a new one to change it" : "Not set", "", 1, SA_PIN)->icon = SI_LOCK;
    if (account_has_pin()) st_button("Remove the PIN", "Sign in without a PIN", "Remove", SA_PIN_DEL, 1);
    snprintf(m, sizeof(m), assistant_enabled() ? "Voice sign-in (a spoken passphrase) is set up in %s."
                                               : "Voice sign-in comes with the AI: set it up in %s.", ai_settings_where());
    st_link("Voice sign-in", account_has_voice() ? "Set up" : m, SI_MIC, SA_GO(SP_AI));
    st_head("Additional settings");
    st_pchoice("Lock this PC after", "When you have not used it for a while", PF_LOCK, SO_MIN, SV_MIN, 8)->icon = SI_LOCK;
    st_button("Lock now", "Show the sign-in screen (Win+L)", "Lock", SA_LOCK_NOW, 0);
}

static void st_page_users(void)
{
    st_head("Users of this PC");
    if (st_searching) return;
    int me = user_current(), admin = user_is_admin();
    for (int i = 0; i < user_count(); i++) {
        user_info_t u;
        char d[128];
        if (user_info(i, &u) != 0) continue;
        snprintf(d, sizeof(d), "%s  |  %s%s", u.admin ? "Administrator" : "Standard user",
                 u.has_password ? "password" : u.has_pin ? "PIN" : "no sign-in", i == me ? "  |  you" : "");
        st_info(u.name, d)->icon = SI_USER;
        if (!admin || i == me) continue;
        st_button(u.admin ? "Make standard user" : "Make administrator",
                  u.admin ? "Can no longer manage users, disks, devices or apps" : "Can manage users, disks, devices and apps",
                  "Change", SA_USER_ROLE0 + i, 0);
        st_field("New password", "Their PIN and passphrase are cleared", "", 1, SA_USER_PASS0 + i);
        st_button("Remove this user", "Deletes the account and every file in its home folder", "Remove", SA_USER_DEL0 + i, 1);
    }
    st_head("Add someone");
    if (admin) {
        st_field("Add a user", "Type a name. They start as a standard user with no password, a private home folder and their own settings",
                 "", 0, SA_USER_ADD)->icon = SI_PEOPLE;
    } else {
        st_note("Only an administrator can add, change or remove users.");
    }
}

static void st_page_backup(void)
{
    char drive[96], phase[176], b[32];
    int has = control_panel_backup_drive(drive, sizeof(drive));
    int running = control_panel_backup_state(phase, sizeof(phase));
    int on = setting_get_int("fh_on", 0);
    int64_t last = setting_get_int("fh_last", 0);
    st_head("Back up your files");
    st_info("Backup drive", has ? drive : "None plugged in: connect a USB drive")->icon = SI_USB;
    st_fmt_ago(last, b, sizeof(b));
    char d[176];
    if (running) snprintf(d, sizeof(d), "%s", phase[0] ? phase : "Backing up...");
    else snprintf(d, sizeof(d), "Last backup: %s", b);
    st_row_t *r = st_button("Back up now", d, running ? "Backing up..." : "Back up now", SA_BACKUP_NOW, 0);
    r->enabled = has && !running;
    r->primary = 1;
    r->icon = SI_BACKUP;
    if (!running && phase[0]) st_note(phase);
    st_toggle("Back up my files automatically", "To the drive above, whenever it is plugged in", on, SA_FH_ON)->enabled = has || on;
    st_choice("How often", NULL, SO_FHFREQ, 4, setting_get_int("fh_freq", 0), SA_FH_FREQ)->enabled = on;
    st_choice("Backups to keep", "Older ones on the drive are deleted", SO_FHKEEP, 4, setting_get_int("fh_keep", 1), SA_FH_KEEP)->enabled = on;
    st_head("Folders that are backed up");
    for (int i = 0; control_panel_backup_folder(i); i++) st_info(control_panel_backup_folder(i), "Included")->icon = SI_FOLDER;
    st_link("Restore files and more options", "Control Panel > File History", SI_HISTORY, SA_BACKUP_MORE)->external = 1;
}

/* ==========================================================================
 * Pages: Time & language
 * ========================================================================== */
static void st_page_time(void)
{
    st_hero(HERO_CLOCK);
    st_go_link(SP_DATETIME);
    st_go_link(SP_REGION);
    st_go_link(SP_TYPING);
    st_go_link(SP_SPEECH);
}

static const char *st_zone_ptr[48];
static void st_page_datetime(void)
{
    char a[96];
    st_hero(HERO_CLOCK);
    st_head("Date & time");
    int automatic = sys_time_auto();
    st_toggle("Set the time automatically", "From an internet time server (pool.ntp.org) when the PC is online", automatic, SA_TIME_AUTO)->icon = SI_GLOBE;
    int nz = control_panel_zone_count(), cur = -1;
    if (nz > 48) nz = 48;
    for (int i = 0; i < nz; i++) {
        int32_t off;
        st_zone_ptr[i] = control_panel_zone(i, &off);
        if (sys_tz_is_set() && off == sys_tz_offset()) cur = i;
    }
    st_row_t *z = st_choice("Time zone", sys_tz_is_set() ? NULL : "Not chosen: the PC's own clock is shown as it is", st_zone_ptr, nz, cur, SA_TZ);
    z->icon = SI_CLOCK;
    int64_t when;
    int s = net_time_sync_status(&when);
    if (s == 2) {
        sys_time_t t;
        sys_unix_to_time(when - sys_utc_offset() + sys_tz_offset(), &t);
        snprintf(a, sizeof(a), "Last synchronised at %02d:%02d on %d-%02d-%02d", t.hour, t.minute, t.year, t.month, t.day);
    } else snprintf(a, sizeof(a), "%s", s == 1 ? "Asking the time server..." : s < 0 ? "No time server answered" : "Not synchronised since start-up");
    st_button("Synchronise your clock", a, "Sync now", SA_TIME_SYNC, 0)->enabled = s != 1;
    st_head("Set the date and time by hand");
    sys_time_t t;
    sys_get_time(&t);
    char date_now[16], time_now[8];
    snprintf(date_now, sizeof(date_now), "%d-%02d-%02d", t.year, t.month, t.day);
    snprintf(time_now, sizeof(time_now), "%02d:%02d", t.hour, t.minute);
    st_field("Date", automatic ? "Turn off \"Set the time automatically\" first" : "YYYY-MM-DD", date_now, 0, SA_SET_DATE)->enabled = !automatic;
    st_field("Time", automatic ? "Turn off \"Set the time automatically\" first" : "HH:MM, 24-hour", time_now, 0, SA_SET_TIME)->enabled = !automatic;
    st_head("Clock");
    st_ptoggle("24-hour clock", NULL, PF_CLOCK24);
    st_ptoggle("Show seconds in the taskbar clock", NULL, PF_SECONDS);
}

static char st_datefmt_txt[5][40];
static const char *st_datefmt_ptr[5];
static const char *const SV_DATE[] = { "day_month", "month_day", "iso", "dd/mm/yyyy", "mm/dd/yyyy" };
static void st_page_region(void)
{
    static const char *const days[7] = { "Sun", "Mon", "Tue", "Wed", "Thu", "Fri", "Sat" };
    static const char *const months[12] = { "Jan", "Feb", "Mar", "Apr", "May", "Jun", "Jul", "Aug", "Sep", "Oct", "Nov", "Dec" };
    sys_time_t t;
    sys_get_time(&t);
    int wd = t.weekday % 7, mo = (t.month + 11) % 12;
    snprintf(st_datefmt_txt[0], 40, "%s %d %s %d", days[wd], t.day, months[mo], t.year);
    snprintf(st_datefmt_txt[1], 40, "%s %s %d, %d", days[wd], months[mo], t.day, t.year);
    snprintf(st_datefmt_txt[2], 40, "%d-%02d-%02d", t.year, t.month, t.day);
    snprintf(st_datefmt_txt[3], 40, "%02d/%02d/%d", t.day, t.month, t.year);
    snprintf(st_datefmt_txt[4], 40, "%02d/%02d/%d", t.month, t.day, t.year);
    for (int i = 0; i < 5; i++) st_datefmt_ptr[i] = st_datefmt_txt[i];
    st_head("Language");
    st_info("Display language", "English (United States)")->icon = SI_LANGUAGE;
    st_note("Kryzen OS is in English only for now.");
    st_head("Region");
    st_pchoice("Regional format: dates", "The taskbar, notifications and Notepad's time stamp", PF_DATEFMT, st_datefmt_ptr, SV_DATE, 5)->icon = SI_CLOCK;
    st_ptoggle("Weeks start on Monday", "In the calendar; otherwise on Sunday", PF_WEEKMON);
    st_ptoggle("24-hour time", NULL, PF_CLOCK24);
    st_link("Time zone", "Date & time", SI_CLOCK, SA_GO(SP_DATETIME));
}

static char st_layout_names[24][48];
static const char *st_layout_ptr[24], *st_layout_ids[24];
static void st_page_typing(void)
{
    st_head("Keyboard");
    int nl = kbd_layout_count();
    if (nl > 24) nl = 24;
    for (int i = 0; i < nl; i++) {
        snprintf(st_layout_names[i], sizeof(st_layout_names[i]), "%s", kbd_layout_name(i));
        st_layout_ptr[i] = st_layout_names[i];
        st_layout_ids[i] = kbd_layout_id_of(i);
    }
    st_row_t *r = st_choice("Keyboard layout", "Which character each key types", st_layout_ptr, nl, kbd_layout_get(), SA_PF(PF_KLAYOUT));
    r->vals = st_layout_ids;
    r->icon = SI_KEYBOARD;
    st_pslider("Repeat delay", "How long a key is held before it starts repeating", PF_KDELAY, 250, 1000, " ms");
    st_pslider("Repeat rate", "Characters a second while a key is held down", PF_KRATE, 2, 30, "/s");
    st_row_t *f = st_field("Try the key repeat", "Click in the box and hold a key down", "", 0, SA_TYPE_TEST);
    snprintf(f->btn, sizeof(f->btn), "Clear");
    st_head("Keys");
    st_link("Key mapping", "Make a key type another one, or turn keys off (Control Panel > Keyboard)", SI_KEYBOARD, SA_KEYMAP)->external = 1;
    st_link("Keyboard shortcuts", "Every shortcut, on one page", SI_LIST, SA_GO(SP_ACCKEYS));
}

static void st_page_speech(void)
{
    char m[128];
    st_head("Speech");
    st_info("Voice bridge", kernel_voice_bridge_connected() ? "Connected: the host's microphone and speakers" : "Not connected (start with make run-voice)")->icon = SI_MIC;
    st_info("Voice commands", !assistant_enabled() ? "Off (the AI is off)" : assistant_listening() ? "On" : "Off");
    snprintf(m, sizeof(m), "Voice commands and the AI's voice are in %s", ai_settings_where());
    st_link("Voice commands and the AI's voice", m, SI_AI, SA_GO(SP_AI));
    st_link("Narrator", "Read notifications aloud", SI_SPEECH, SA_GO(SP_NARRATOR));
}

/* ==========================================================================
 * Pages: Accessibility
 * ========================================================================== */
static void st_page_access(void)
{
    st_head("Vision");
    st_go_link(SP_VISUAL);
    st_row_t *r = st_go_link(SP_FILTERS);
    snprintf(r->btn, sizeof(r->btn), "%s", setting_get_int("color_filter", 0) ? "On" : "Off");
    r = st_go_link(SP_CONTRAST);
    snprintf(r->btn, sizeof(r->btn), "%s", theme_get_mode() == THEME_HIGH_CONTRAST ? "On" : "Off");
    r = st_go_link(SP_NARRATOR);
    snprintf(r->btn, sizeof(r->btn), "%s", setting_get_int("narrator", 0) ? "On" : "Off");
    st_head("Interaction");
    st_go_link(SP_ACCKEYS);
    st_go_link(SP_ACCMOUSE);
    st_go_link(SP_SPEECH);
}

static void st_page_visual(void)
{
    st_head("Visual effects");
    st_ptoggle("Transparency effects", "Off: solid backgrounds, easier to read", PF_TRANSP)->icon = SI_WINDOWS;
    st_pchoice("Dismiss notifications after this amount of time", NULL, PF_NOTIFYSEC, SO_NOTIFY, SV_NOTIFY, 6)->icon = SI_BELL;
    st_ptoggle("Show desktop icons", NULL, PF_ICONS);
    st_link("Text and colours", "Dark or light, accent colour", SI_PALETTE, SA_GO(SP_COLORS));
}

static void st_page_filters(void)
{
    int on = setting_get_int("color_filter", 0), type = setting_get_int("color_filter_type", 0);
    st_add(SR_PREVIEW, "Colour filter preview");
    st_head("Colour filters");
    st_ptoggle("Colour filters", "Change the colours of the whole screen", PF_CFILTER)->icon = SI_FILTER;
    for (int i = 0; i < 6; i++) {
        st_row_t *r = st_add(SR_RADIO, SO_CF[i]);
        r->value = type == i;
        r->id = SA_CF0 + i;
        r->enabled = on;
    }
    st_toggle("Keyboard shortcut for colour filters", "Win+Ctrl+C turns the filter on or off", setting_get_int("cf_shortcut", 1), SA_SHORTCUT_CF)->icon = SI_KEYBOARD;
    st_note("The filter changes what the screen shows, not the pictures themselves: screenshots keep their true colours.");
}

static void st_page_contrast(void)
{
    st_head("Contrast themes");
    st_toggle("High contrast", "Black, white and yellow, as much contrast as possible", theme_get_mode() == THEME_HIGH_CONTRAST, SA_HC)->icon = SI_CONTRAST;
    st_note("Turning it off goes back to the dark theme. Colour filters can also make the screen easier to see.");
    st_link("Colour filters", "Greyscale, inverted, colour blindness", SI_FILTER, SA_GO(SP_FILTERS));
}

static void st_page_narrator(void)
{
    st_head("Narrator");
    st_ptoggle("Read notifications aloud", "Each notification is spoken as it arrives", PF_NARRATOR)->icon = SI_SPEECH;
    st_button("Hear the voice", "A short sample", "Play", SA_HEAR_NARRATOR, 0)->enabled = g_kstate.audio_ready || kernel_voice_bridge_connected();
    st_ptoggle("Do not disturb", "Quiet: notifications are not read while it is on", PF_DND);
}

static void st_page_acckeys(void)
{
    st_head("Keyboard");
    st_link("Key repeat and layout", "Typing", SI_KEYBOARD, SA_GO(SP_TYPING));
    st_link("Key mapping", "Make a key type another one, or turn keys off (Control Panel > Keyboard)", SI_KEYBOARD, SA_KEYMAP)->external = 1;
    if (st_searching) return;
    const char *group = "";
    for (int i = 0; i < shortcut_count() && st_nrows < ST_MAX_ROWS - 2; i++) {
        const shortcut_t *sc = shortcut_get(i);
        if (strcmp(sc->group, group)) {
            char hdr[64];
            group = sc->group;
            snprintf(hdr, sizeof(hdr), i ? "Shortcuts: %s" : "Keyboard shortcuts: %s", group);
            st_head(hdr);
        }
        st_info(sc->keys, sc->what);
    }
}

/* ==========================================================================
 * Pages: Privacy & security
 * ========================================================================== */
static void st_page_privacy(void)
{
    st_head("Security");
    st_go_link(SP_SECURITY);
    st_row_t *r = st_go_link(SP_FIREWALL);
    snprintf(r->btn, sizeof(r->btn), "%s", fw_enabled() ? "On" : "Off");
    st_go_link(SP_DEVELOPER);
    st_head("Permissions");
    r = st_go_link(SP_MIC);
    snprintf(r->btn, sizeof(r->btn), "%s", assistant_mic_wanted() ? "In use" : "Not in use");
    st_go_link(SP_LOCATION);
    st_go_link(SP_ACTIVITY);
    st_row_t *ai = st_link("The AI", assistant_enabled() ? "On: it can act on this PC" : "Off: no AI has access to this PC", SI_AI, SA_GO(SP_AI));
    snprintf(ai->label, sizeof(ai->label), "%s", assistant_name());
}

static void st_page_location(void)
{
    char status[160], place[144], lat[24], lon[24], coords[64];
    int enabled = setting_get_int("location_enabled", 0);
    int state = host_location_state(status, sizeof(status));
    st_head("Location services");
    st_toggle("Allow location lookup", "Uses the public IP address for an approximate network area", enabled,
              SA_LOCATION_TOGGLE)->icon = SI_GLOBE;
    st_info("Provider", state < 0 ? "Online lookup is available through the make run host bridge" :
            "ipapi.co, requested only when you press Find");
    if (!enabled) st_info("Status", "Off. No location request is made.");
    else if (state == 2) st_info("Status", status);
    else if (state == 1 && host_location_get(place, sizeof(place), lat, sizeof(lat), lon, sizeof(lon)) == 0) {
        st_info("Approximate area", place);
        snprintf(coords, sizeof(coords), "%s, %s", lat, lon);
        st_info("Coordinates", coords);
        st_info("Status", status);
    } else st_info("Status", state < 0 ? status : status);
    st_button("Find my approximate location", "Sends the public IP to the location provider; GPS and Wi-Fi are not used",
              state == 2 ? "Looking..." : "Find", SA_LOCATION_FIND, 0)->enabled = enabled && state != 2;
    st_button("Copy location to clipboard", "Paste the coordinates and Maps link into another app", "Copy", SA_LOCATION_COPY, 0)->enabled = enabled && state == 1;
    st_note("IP-based location can be inaccurate and may only identify a nearby population centre. Nothing is shared until you copy and paste it.");
    st_head("Privacy");
    st_note("When you press Find, the host sends its public IP address over HTTPS to ipapi.co. Turning this setting off clears the current result.");
}

static void st_page_security(void)
{
    st_head("Protection");
    st_info("Threat level", ui_shell_get_security_label())->icon = SI_SHIELD;
    st_info("Sign-in", account_has_sign_in() ? "Required" : "Not set: anyone can use this PC")->icon = SI_KEY;
    st_info("Account data", "Protected: programs, the AI and the Terminal cannot read it")->icon = SI_LOCK;
    st_info("Disk encryption", "Not available yet: files on the disk are not encrypted")->icon = SI_DISK;
    st_head("Actions");
    if (!account_has_sign_in()) st_link("Add a password or PIN", "So that only you can use this PC", SI_KEY, SA_GO(SP_SIGNIN));
    st_link("Check the disk for errors", "Control Panel > Security and Maintenance", SI_CHECK, SA_CHECK_DISK)->external = 1;
    st_link("Firewall & network protection", NULL, SI_WALL, SA_GO(SP_FIREWALL));
    st_link("Security app", "Threats, scans and what the guard has seen", SI_SHIELD, SA_OPEN_SECURITY)->external = 1;
}

static void st_page_firewall(void)
{
    char a[96];
    st_head("Firewall");
    st_toggle("Firewall", fw_enabled() ? "On: its rules are enforced" : "Off: no rule is enforced", fw_enabled(), SA_FW_ON)->icon = SI_WALL;
    st_toggle("Answer ping", "Other computers can check this PC is there (ICMP echo)", fw_ping_allowed(), SA_FW_PING)->icon = SI_NODES;
    snprintf(a, sizeof(a), "%d", fw_rule_count());
    st_info("Rules", a);
    snprintf(a, sizeof(a), "%u connections, %u pings", (unsigned)fw_blocked_count(), (unsigned)fw_pings_refused());
    st_info("Blocked since start-up", a);
    st_link("Advanced settings", "Rules for programs, hosts and ports, and the log (Control Panel > Firewall)", SI_WALL, SA_OPEN_FW)->external = 1;
    st_head("Network");
    st_ptoggle("Airplane mode", "Stops all network traffic", PF_AIRPLANE)->icon = SI_PLANE;
    st_go_link(SP_NETWORK);
}

static void st_page_mic(void)
{
    st_head("Microphone");
    st_info("Microphone", kernel_voice_bridge_connected() ? "The host's, through the voice bridge" : "None connected")->icon = SI_MIC;
    st_toggle("Voice commands", assistant_enabled() ? "The AI handles speech directly; no wake word is needed" : "Needs the AI to be on",
              setting_get_int("voice_input", 0), SA_VOICE_IN)->enabled = assistant_enabled();
    st_info("Voice sign-in", account_has_voice() ? "Set up: the sign-in screen listens while the AI is on" : "Not set up");
    if (ai_online_enabled() && ai_online_speech_enabled())
        st_info("Online voice", "On: Gemini transcribes microphone audio and generates spoken replies");
    st_link("The AI's settings", ai_settings_where(), SI_AI, SA_GO(SP_AI));
}

static void st_page_activity(void)
{
    char a[96];
    st_head("What the AI remembers");
    st_toggle("Remember things about me", "Preferences, projects and how you like things done", ai_memory_enabled(), SA_AI_MEM)->icon = SI_HISTORY;
    int n = ai_memory_count();
    snprintf(a, sizeof(a), n == 1 ? "1 thing" : "%d things", n);
    st_info("Stored", a);
    if (n) st_button("Delete what it remembers", NULL, "Delete", SA_AI_MEM_CLEAR, 1);
    st_head("What the AI did");
    int done = 0, failed = 0, refused = 0;
    ai_history_counts(&done, &failed, &refused);
    snprintf(a, sizeof(a), "%d finished, %d could not be done, %d refused", done, failed, refused);
    st_info("This session", a)->icon = SI_LIST;
    st_button("Delete the record", "The filed history of the AI's actions", "Delete", SA_AI_ACT_CLEAR, 1);
    st_note("\"memory\" and \"actions\" in the Terminal show it all.");
}

/* ==========================================================================
 * Page: Software & updates
 * ========================================================================== */
#define APT_EXTRA_MAX 24
static char s_apt_lines[APT_EXTRA_MAX][200], s_apt_files[APT_EXTRA_MAX][64];

static void st_page_update(void)
{
    static const struct { int bit; const char *name, *desc; } areas[] = {
        { APT_SRC_SECURITY,  "Security updates",   "Fixes for security problems (debian-security)" },
        { APT_SRC_UPDATES,   "Stable updates",     "Important fixes between Debian releases (bookworm-updates)" },
        { APT_SRC_CONTRIB,   "Contrib",            "Free software that needs something non-free to work" },
        { APT_SRC_NONFREE,   "Non-free",           "Software with restrictive licences, such as some drivers" },
        { APT_SRC_FIRMWARE,  "Non-free firmware",  "Firmware for Wi-Fi cards, graphics and other devices" },
        { APT_SRC_BACKPORTS, "Backports",          "Newer versions; used only for software Debian 12 does not have" },
    };
    int admin = user_is_admin();
    st_head("Updates");
    st_row_t *r = st_button("Check for updates", "Read what the software sources offer now (apt update)", "Check", SA_APT_UPDATE, 0);
    r->primary = 1; r->icon = SI_UPDATE; r->enabled = admin;
    st_button("Install updates", "Install newer versions of everything installed (apt upgrade)", "Update", SA_APT_UPGRADE, 0)->enabled = admin;
    st_button("Finish interrupted installs", "Set up packages left half-installed (dpkg --configure -a)", "Finish", SA_DPKG_CONFIGURE, 0)->enabled = admin;
    st_note("Progress shows in the Terminal and in Tasks.");
    st_head("Software sources");
    st_info("Debian 12 (bookworm)", "main: always on")->icon = SI_GLOBE;
    int flags = apt_sources_get();
    for (size_t i = 0; i < sizeof(areas) / sizeof(areas[0]); i++) {
        int b = 0;
        while ((1 << b) != areas[i].bit) b++;
        st_toggle(areas[i].name, areas[i].desc, (flags & areas[i].bit) != 0, SA_APT_SRC0 + b);
    }
    st_head("Other repositories");
    int n = st_searching ? 0 : apt_extra_list(s_apt_lines, s_apt_files, APT_EXTRA_MAX);
    for (int i = 0; i < n; i++) {
        char d[160], l[64];
        snprintf(d, sizeof(d), "in /etc/apt/sources.list.d/%s", s_apt_files[i]);
        const char *u = strstr(s_apt_lines[i], "://");
        snprintf(l, sizeof(l), "%.60s", u ? u + 3 : s_apt_lines[i]);
        st_button(l, d, "Remove", SA_APT_DEL0 + i, 1);
    }
    if (!n) st_note("None. A program's website gives the line to add, starting with deb https://");
    st_field("Add a repository", "Paste the deb line the vendor gives, e.g. deb https://example.com/apt stable main", "", 0, SA_APT_ADD);
    st_note("Package lists are checked against the repository's Release file over HTTPS; its signing key is not checked yet, so add only repositories you trust.");
    st_head("Options");
    st_toggle("Leave out manuals and translations", "Saves disk space; programs work the same", dpkg_slim(), SA_DPKG_SLIM);
    st_toggle("Keep downloaded packages", "In /var/cache/apt/archives after installing", apt_keep_debs(), SA_APT_KEEP);
    st_head("Kryzen OS");
    st_info("Version", "2026, built " __DATE__)->icon = SI_INFO;
    st_info("How it is updated", "Install a newer system image, then restart");
    st_note("Your files, apps and settings are on the disk and are kept across updates.");
}

/* ==========================================================================
 * Building the current page
 * ========================================================================== */
static void st_build_results(void);

static void st_build_page(int page)
{
    st_nrows = 0;
    switch (page) {
    case SP_HOME: break;                                    /* drawn by st_draw_home() */
    case SP_SYSTEM: st_page_system(); break;
    case SP_DISPLAY: st_page_display(); break;
    case SP_SOUND: st_page_sound(); break;
    case SP_NOTIFY: st_page_notify(); break;
    case SP_FOCUS: st_page_focus(); break;
    case SP_POWER: st_page_power(); break;
    case SP_STORAGE: st_page_storage(); break;
    case SP_SENSE: st_page_sense(); break;
    case SP_MULTITASK: st_page_multitask(); break;
    case SP_CLIPBOARD: st_page_clipboard(); break;
    case SP_DEVELOPER: st_page_developer(); break;
    case SP_RECOVERY: st_page_recovery(); break;
    case SP_ABOUT: st_page_about(); break;
    case SP_DEVICES: st_page_devices(); break;
    case SP_ALLDEV: if (!st_searching) st_page_alldev(); break;
    case SP_PRINTERS: st_page_printers(); break;
    case SP_MOUSE: case SP_ACCMOUSE: st_page_mouse(); break;
    case SP_AUTOPLAY: st_page_autoplay(); break;
    case SP_NETWORK: st_page_network(); break;
    case SP_ETHERNET: st_page_ethernet(); break;
    case SP_PROXY: st_page_proxy(); break;
    case SP_ADVNET: st_page_advnet(); break;
    case SP_PERSONAL: st_page_personal(); break;
    case SP_BACKGROUND: st_page_background(); break;
    case SP_COLORS: st_page_colors(); break;
    case SP_THEMES: st_page_themes(); break;
    case SP_TASKBAR: st_page_taskbar(); break;
    case SP_APPS: st_page_apps(); break;
    case SP_INSTALLED: st_page_installed(); break;
    case SP_DEFAULTS: st_page_defaults(); break;
    case SP_STARTUP: st_page_startup(); break;
    case SP_FEATURES: st_page_features(); break;
    case SP_AI: st_page_ai(); break;
    case SP_ACCOUNTS: st_page_accounts(); break;
    case SP_YOURINFO: st_page_yourinfo(); break;
    case SP_SIGNIN: st_page_signin(); break;
    case SP_USERS: st_page_users(); break;
    case SP_BACKUP: st_page_backup(); break;
    case SP_TIME: st_page_time(); break;
    case SP_DATETIME: st_page_datetime(); break;
    case SP_REGION: st_page_region(); break;
    case SP_TYPING: st_page_typing(); break;
    case SP_SPEECH: st_page_speech(); break;
    case SP_ACCESS: st_page_access(); break;
    case SP_VISUAL: st_page_visual(); break;
    case SP_FILTERS: st_page_filters(); break;
    case SP_CONTRAST: st_page_contrast(); break;
    case SP_NARRATOR: st_page_narrator(); break;
    case SP_ACCKEYS: st_page_acckeys(); break;
    case SP_PRIVACY: st_page_privacy(); break;
    case SP_LOCATION: st_page_location(); break;
    case SP_SECURITY: st_page_security(); break;
    case SP_FIREWALL: st_page_firewall(); break;
    case SP_MIC: st_page_mic(); break;
    case SP_ACTIVITY: st_page_activity(); break;
    case SP_UPDATE: st_page_update(); break;
    default: break;
    }
}

static void st_build(void)
{
    if (sg.qlen) st_build_results();
    else st_build_page(sg.page);
}

/* ==========================================================================
 * Drawing helpers
 * ========================================================================== */
static void st_hit(int x, int y, int w, int h, int kind, int a, int b)
{
    if (sg.nhits >= ST_MAX_HITS || w <= 0 || h <= 0) return;
    st_hit_t *t = &sg.hits[sg.nhits++];
    t->x = (int16_t)x; t->y = (int16_t)y; t->w = (int16_t)w; t->h = (int16_t)h;
    t->kind = (uint8_t)kind; t->a = a; t->b = b;
}

static int st_hover(int x, int y, int w, int h)
{
    return !sg.dlg_open && !sg.drop_id && sg.mx >= x && sg.mx < x + w && sg.my >= y && sg.my < y + h;
}

/* text cut to max_w with "..." */
static void st_fit(int x, int y, int max_w, const char *t, uint32_t col, int font)
{
    if (!t || max_w <= 8) return;
    if (fb_text_width_font(t, font) <= max_w) { fb_text(x, y, t, col, font); return; }
    int dots = fb_text_width_font("...", font), n = (int)strlen(t);
    while (n > 0 && fb_text_width_n_font(t, n, font) + dots > max_w) n--;
    int ex = fb_text_n(x, y, t, n, col, font);
    fb_text(ex, y, "...", col, font);
}

/* word-wrapped text: the number of lines (drawn only when draw) */
static int st_wrap(int x, int y, int w, const char *t, uint32_t col, int font, int lh, int draw, int max_lines)
{
    int lines = 0;
    const char *p = t;
    while (p && *p && (!max_lines || lines < max_lines)) {
        while (*p == ' ') p++;
        if (!*p) break;
        int n = 0, last_space = -1, len = (int)strlen(p);
        while (n < len && p[n] != '\n') {
            if (fb_text_width_n_font(p, n + 1, font) > w) break;
            if (p[n] == ' ') last_space = n;
            n++;
        }
        if (n < len && p[n] != '\n' && last_space > 0) n = last_space;
        if (n == 0) n = 1;
        if (draw) {
            if (max_lines && lines == max_lines - 1 && n < len) st_fit(x, y + lines * lh, w, p, col, font);
            else fb_text_n(x, y + lines * lh, p, n, col, font);
        }
        lines++;
        p += n;
        if (*p == '\n') p++;
    }
    return lines;
}

/* a wallpaper's thumbnail, scaled to w x h (nearest pixel), inside the clip */
static void st_blit_thumb(int style, int x, int y, int w, int h)
{
    const uint32_t *t = wallpaper_thumb(style);
    if (!t || w <= 0 || h <= 0) return;
    fb_clip_t c = fb_get_clip();
    uint32_t *fbp = fb_get_base();
    int sw = (int)fb_get_width();
    for (int j = 0; j < h; j++) {
        int yy = y + j;
        if (yy < c.y0 || yy >= c.y1) continue;
        const uint32_t *src = t + (j * WP_THUMB_H / h) * WP_THUMB_W;
        for (int k = 0; k < w; k++) {
            int xx = x + k;
            if (xx >= c.x0 && xx < c.x1) fbp[(size_t)yy * sw + xx] = src[k * WP_THUMB_W / w];
        }
    }
}

static void st_card(int x, int y, int w, int h, int hover)
{
    fb_fill_rounded_rect(x, y, w, h, 6, hover ? T(HOVER) : T(SURFACE));
}

static void st_switch(int x, int y, int on, int enabled)
{
    uint32_t acc = enabled ? T(ACCENT) : T(BORDER);
    if (on) {
        fb_fill_rounded_rect(x, y, 40, 20, 10, acc);
        fb_fill_circle(x + 30, y + 10, 6, enabled ? T(ACCENT_TEXT) : T(SURFACE));
    } else {
        fb_draw_rounded_rect(x, y, 40, 20, 10, enabled ? T(TEXT_DIM) : T(BORDER));
        fb_fill_circle(x + 10, y + 10, 5, enabled ? T(TEXT_DIM) : T(BORDER));
    }
}

static int st_btn(int x, int y, int w, const char *label, int primary, int danger, int enabled, int hit_id, int hit_val)
{
    int hv = enabled && st_hover(x, y, w, 32);
    uint32_t bg = !enabled ? T(SURFACE) : primary ? T(ACCENT) : danger ? T(DANGER) : hv ? T(BORDER) : T(HOVER);
    uint32_t fg = !enabled ? T(TEXT_DIM) : primary ? T(ACCENT_TEXT) : danger ? 0x00FFFFFF : T(TEXT);
    fb_fill_rounded_rect(x, y, w, 32, 5, bg);
    if (!primary && !danger) fb_draw_rounded_rect(x, y, w, 32, 5, T(BORDER));
    if (hv && (primary || danger)) fb_blend_rect(x + 2, y + 2, w - 4, 28, 0x00FFFFFF, 28);
    int tw = fb_text_width_font(label, FONT_UI);
    st_fit(x + (w - tw > 16 ? (w - tw) / 2 : 8), y + 9, w - 16, label, fg, FONT_UI);
    if (enabled && hit_id) st_hit(x, y, w, 32, HK_ACT, hit_id, hit_val);
    return w;
}

static int st_btn_width(const char *label)
{
    int w = fb_text_width_font(label, FONT_UI) + 32;
    return w < 96 ? 96 : w;
}

static int st_link_text(int x, int y, const char *t, int id, int font)
{
    int w = fb_text_width_font(t, font), hv = st_hover(x, y - 2, w, 20);
    fb_text(x, y, t, T(ACCENT), font);
    if (hv) fb_fill_rect(x, y + 16, w, 1, T(ACCENT));
    st_hit(x, y - 2, w, 20, HK_ACT, id, 0);
    return w;
}

/* ==========================================================================
 * Layout of the rows
 * ========================================================================== */
#define ST_CTRL_GAP 4

static int st_walls_per_line(int w) { int n = (w - 32 + 14) / (WP_THUMB_W + 14); return n < 1 ? 1 : n; }
static int st_themes_per_line(int w) { int n = (w - 32 + 12) / (168 + 12); return n < 1 ? 1 : n; }

static void st_layout(int w)
{
    int y = 0;
    for (int i = 0; i < st_nrows; i++) {
        st_row_t *r = &st_rows[i];
        int has_desc = r->text[0] != 0;
        int text_w = w - (r->icon ? 56 : 18) - 300;
        switch (r->type) {
        case SR_HEAD: r->h = i == 0 ? 30 : 46; break;
        case SR_NOTE: r->h = st_wrap(0, 0, w - 8, r->text, 0, FONT_UI, 18, 0, 0) * 18 + 10; break;
        case SR_INFO: {
            int lw = fb_text_width_font(r->label, FONT_UI) + (r->icon ? 56 : 18) + 40;
            r->h = fb_text_width_font(r->text, FONT_UI) > w - lw - 16 ? 66 : 48;
            break;
        }
        case SR_BAR: r->h = r->btn[0] ? 74 : 64; break;
        case SR_WALLS: r->h = 46 + ((WP_COUNT + st_walls_per_line(w) - 1) / st_walls_per_line(w)) * (WP_THUMB_H + 34) + 4; break;
        case SR_SWATCH: r->h = 100; break;
        case SR_THEMES: r->h = 16 + ((ST_NTHEMES + st_themes_per_line(w) - 1) / st_themes_per_line(w)) * (122 + 12); break;
        case SR_HERO: r->h = r->value == HERO_FOCUS ? 176 : 132; break;
        case SR_PREVIEW: r->h = 104; break;
        case SR_TEXTAREA: r->h = st_wrap(0, 0, w - 36, r->text, 0, FONT_MONO, 18, 0, 6) * 18 + 24; break;
        case SR_RADIO: r->h = 44; break;
        default:
            r->h = has_desc ? 64 : 50;
            if (has_desc && text_w > 120 && fb_text_width_font(r->text, FONT_UI) > text_w + 300 - (r->type == SR_LINK ? 60 : 340)) r->h = 64;
            break;
        }
        r->y = y;
        y += r->h + (r->type == SR_HEAD || r->type == SR_NOTE ? 0 : ST_CTRL_GAP);
    }
    sg.content_h = y + 24;
}

/* where the open drop-down list hangs from (screen) */
static int st_drop_x, st_drop_y, st_drop_w, st_drop_seen;

/* ==========================================================================
 * One row
 * ========================================================================== */
static void st_draw_hero(st_row_t *r, int x, int y, int w);
static void st_draw_row(st_row_t *r, int x, int y, int w)
{
    int h = r->h, en = r->enabled;
    if (r->type == SR_HEAD) { fb_text(x + 2, y + h - 22, r->label, T(TEXT), FONT_UI_BOLD); return; }
    if (r->type == SR_NOTE) { st_wrap(x + 4, y + 4, w - 8, r->text, T(TEXT_DIM), FONT_UI, 18, 1, 0); return; }
    if (r->type == SR_HERO) { st_draw_hero(r, x, y, w); return; }

    int clickable = en && (r->type == SR_TOGGLE || r->type == SR_LINK || r->type == SR_RADIO || (r->type == SR_BAR && r->id));
    int hv = clickable && st_hover(x, y, w, h);
    st_card(x, y, w, h, hv);
    if (sg.flash[0] && g_kstate.uptime_ticks < sg.flash_until && !strncmp(sg.flash, r->label, sizeof(sg.res[0].label) - 1)) {
        fb_draw_rounded_rect(x, y, w, h, 6, T(ACCENT));
        fb_draw_rounded_rect(x + 1, y + 1, w - 2, h - 2, 5, T(ACCENT));
    }
    uint32_t fg = en ? T(TEXT) : T(TEXT_DIM);
    int tx = x + 18;
    if (r->icon) { st_icon(r->icon, x + 18, y + (h - 20) / 2, 20, fg, T(SURFACE)); tx = x + 56; }
    int rx = x + w - 16, cy = y + h / 2;

    switch (r->type) {
    case SR_INFO: {
        int lw = fb_text_width_font(r->label, FONT_UI);
        if (h > 50) {
            fb_text(tx, y + 12, r->label, fg, FONT_UI);
            st_fit(tx, y + 34, x + w - 16 - tx, r->text, T(TEXT_DIM), FONT_UI);
        } else {
            fb_text(tx, y + 16, r->label, fg, FONT_UI);
            int vw = fb_text_width_font(r->text, FONT_UI), maxw = w - (tx - x) - lw - 40;
            st_fit(rx - (vw < maxw ? vw : maxw), y + 16, maxw, r->text, T(TEXT_DIM), FONT_UI);
        }
        return;
    }
    case SR_TEXTAREA:
        fb_fill_rounded_rect(x + 10, y + 8, w - 20, h - 16, 4, T(INPUT));
        st_wrap(x + 18, y + 12, w - 36, r->text, T(TEXT), FONT_MONO, 18, 1, 6);
        return;
    case SR_BAR: {
        fb_text(tx, y + 12, r->label, fg, FONT_UI);
        int dw = fb_text_width_font(r->text, FONT_UI);
        fb_text(rx - dw, y + 12, r->text, T(TEXT_DIM), FONT_UI);
        int bw = rx - tx, pct = r->value;
        fb_fill_rounded_rect(tx, y + 36, bw, 6, 3, T(BORDER));
        int fw = bw * (pct > 1000 ? 1000 : pct) / 1000;
        if (fw > 0) fb_fill_rounded_rect(tx, y + 36, fw < 6 ? 6 : fw, 6, 3, r->id == 0 && pct >= 900 ? T(DANGER) : T(ACCENT));
        if (r->btn[0]) st_fit(tx, y + 50, bw, r->btn, T(TEXT_DIM), FONT_UI);
        if (r->id && en) st_hit(x, y, w, h, HK_ACT, r->id, 0);
        return;
    }
    case SR_WALLS: {
        fb_text(x + 18, y + 14, r->label, fg, FONT_UI);
        int per = st_walls_per_line(w);
        for (int i = 0; i < WP_COUNT; i++) {
            int tx2 = x + 18 + (i % per) * (WP_THUMB_W + 14), ty = y + 42 + (i / per) * (WP_THUMB_H + 34);
            st_blit_thumb(i, tx2, ty, WP_THUMB_W, WP_THUMB_H);
            int sel = i == r->value, thv = st_hover(tx2 - 3, ty - 3, WP_THUMB_W + 6, WP_THUMB_H + 26);
            if (sel || thv) {
                fb_draw_rounded_rect(tx2 - 3, ty - 3, WP_THUMB_W + 6, WP_THUMB_H + 6, 5, sel ? T(ACCENT) : T(TEXT_DIM));
                if (sel) fb_draw_rounded_rect(tx2 - 2, ty - 2, WP_THUMB_W + 4, WP_THUMB_H + 4, 4, T(ACCENT));
            }
            const char *nm = wallpaper_style_title(i);
            fb_text(tx2 + (WP_THUMB_W - fb_text_width_font(nm, FONT_SMALL)) / 2, ty + WP_THUMB_H + 8, nm, sel ? T(TEXT) : T(TEXT_DIM), FONT_SMALL);
            st_hit(tx2 - 3, ty - 3, WP_THUMB_W + 6, WP_THUMB_H + 26, HK_ACT, SA_WALL0 + i, 0);
        }
        return;
    }
    case SR_SWATCH: {
        fb_text(x + 18, y + 14, r->label, fg, FONT_UI);
        for (int i = 0; i < r->nopts; i++) {
            int sx = x + 34 + i * 46, sy = y + 54;
            if (sx + 20 > x + w) break;
            int sel = i == r->value;
            if (sel) fb_fill_circle(sx, sy, 19, T(TEXT));
            else if (st_hover(sx - 18, sy - 18, 36, 36)) fb_fill_circle(sx, sy, 19, T(BORDER));
            fb_fill_circle(sx, sy, sel ? 16 : 17, T(SURFACE));
            fb_fill_circle(sx, sy, 15, r->colors[i]);
            if (sel) st_icon(SI_CHECK, sx - 8, sy - 8, 16, 0x00FFFFFF, r->colors[i]);
            st_hit(sx - 18, sy - 18, 36, 36, HK_ACT, r->id + i, 0);
        }
        if (r->value >= 0 && r->value < r->nopts) fb_text(x + 18, y + 80, r->opts[r->value], T(TEXT_DIM), FONT_SMALL);
        return;
    }
    case SR_THEMES: {
        int per = st_themes_per_line(w), mode = (int)theme_get_mode(), acc = setting_get_int("accent", 0), ws = wallpaper_style();
        for (int i = 0; i < ST_NTHEMES; i++) {
            int cx = x + 16 + (i % per) * (168 + 12), cy2 = y + 12 + (i / per) * (122 + 12);
            int sel = st_themes[i].mode == mode && st_themes[i].accent == acc && st_themes[i].wall == ws;
            st_blit_thumb(st_themes[i].wall, cx, cy2, 168, 94);
            int m = st_themes[i].mode;
            uint32_t win = g_palettes[m][TC_WINDOW], bar = g_palettes[m][TC_SURFACE], txt = g_palettes[m][TC_TEXT];
            uint32_t ac = st_themes[i].accent ? g_accents[st_themes[i].accent] : g_palettes[m][TC_ACCENT];
            fb_fill_rounded_rect(cx + 44, cy2 + 26, 96, 56, 4, win);
            fb_fill_rect(cx + 48, cy2 + 30, 88, 8, bar);
            fb_fill_rect(cx + 52, cy2 + 46, 48, 3, txt);
            fb_fill_rect(cx + 52, cy2 + 54, 36, 3, txt);
            fb_fill_rounded_rect(cx + 104, cy2 + 66, 30, 10, 3, ac);
            if (sel || st_hover(cx, cy2, 168, 122)) {
                fb_draw_rounded_rect(cx - 3, cy2 - 3, 174, 100, 6, sel ? T(ACCENT) : T(TEXT_DIM));
                if (sel) fb_draw_rounded_rect(cx - 2, cy2 - 2, 172, 98, 5, T(ACCENT));
            }
            fb_text(cx + 2, cy2 + 102, st_themes[i].name, sel ? T(TEXT) : T(TEXT_DIM), FONT_UI);
            st_hit(cx - 3, cy2 - 3, 174, 125, HK_ACT, SA_THEME0 + i, 0);
        }
        return;
    }
    case SR_PREVIEW: {
        static const uint32_t cols[] = { 0x00E53935, 0x00FB8C00, 0x00FDD835, 0x0043A047, 0x0000ACC1, 0x001E88E5, 0x005E35B1, 0x00D81B60 };
        fb_text(x + 18, y + 12, "Preview: the screen shows these colours through the filter", T(TEXT_DIM), FONT_UI);
        int bw = (w - 36) / 8;
        for (int i = 0; i < 8; i++) fb_fill_rect(x + 18 + i * bw, y + 36, bw - 4, 28, cols[i]);
        for (int i = 0; i < w - 36; i += 2) {
            int v = i * 255 / (w - 36);
            fb_fill_rect(x + 18 + i, y + 72, 2, 18, (uint32_t)(v << 16 | v << 8 | v));
        }
        return;
    }
    case SR_RADIO: {
        int rcx = x + 30;
        if (r->value && en) { fb_fill_circle(rcx, cy, 9, T(ACCENT)); fb_fill_circle(rcx, cy, 4, T(ACCENT_TEXT)); }
        else { fb_fill_circle(rcx, cy, 9, en ? T(TEXT_DIM) : T(BORDER)); fb_fill_circle(rcx, cy, 8, hv ? T(HOVER) : T(SURFACE)); }
        fb_text(x + 52, cy - 8, r->label, fg, FONT_UI);
        if (en) st_hit(x, y, w, h, HK_ACT, r->id, 0);
        return;
    }
    default: break;
    }

    /* the label and description of a setting card */
    int ctrl_w = 0;
    switch (r->type) {
    case SR_TOGGLE: ctrl_w = 96; break;
    case SR_CHOICE: ctrl_w = 0; break;     /* worked out below */
    case SR_SLIDER: ctrl_w = 300; break;
    case SR_FIELD: ctrl_w = 0; break;
    case SR_BUTTON: ctrl_w = st_btn_width(r->btn) + 16; break;
    case SR_LINK: ctrl_w = 36 + (r->btn[0] ? fb_text_width_font(r->btn, FONT_UI) + 12 : 0); break;
    default: break;
    }
    int combo_w = 0, field_w = 0;
    if (r->type == SR_CHOICE) {
        for (int i = 0; i < r->nopts; i++) { int ow = fb_text_width_font(r->opts[i], FONT_UI); if (ow > combo_w) combo_w = ow; }
        if (r->btn[0] && fb_text_width_font(r->btn, FONT_UI) > combo_w) combo_w = fb_text_width_font(r->btn, FONT_UI);
        combo_w += 48;
        if (combo_w < 150) combo_w = 150;
        if (combo_w > w * 45 / 100) combo_w = w * 45 / 100;
        ctrl_w = combo_w + 16;
    }
    if (r->type == SR_FIELD) {
        field_w = w * 38 / 100;
        if (field_w > 320) field_w = 320;
        if (field_w < 150) field_w = 150;
        ctrl_w = field_w + 92;
    }
    int text_w = rx - ctrl_w - tx;
    if (r->text[0]) {
        st_fit(tx, y + 14, text_w, r->label, fg, FONT_UI);
        st_fit(tx, y + 34, text_w, r->text, T(TEXT_DIM), FONT_UI);
    } else {
        st_fit(tx, cy - 8, text_w, r->label, fg, FONT_UI);
    }

    switch (r->type) {
    case SR_TOGGLE: {
        const char *st = r->value ? "On" : "Off";
        st_switch(rx - 40, cy - 10, r->value, en);
        fb_text(rx - 52 - fb_text_width_font(st, FONT_UI), cy - 8, st, fg, FONT_UI);
        if (en) st_hit(x, y, w, h, HK_ACT, r->id, !r->value);
        break;
    }
    case SR_CHOICE: {
        int bx = rx - combo_w, by = cy - 16;
        int chv = en && st_hover(bx, by, combo_w, 32);
        fb_fill_rounded_rect(bx, by, combo_w, 32, 5, chv ? T(HOVER) : T(INPUT));
        fb_draw_rounded_rect(bx, by, combo_w, 32, 5, sg.drop_id == r->id ? T(ACCENT) : T(BORDER));
        const char *cur = r->value >= 0 && r->value < r->nopts ? r->opts[r->value] : r->btn[0] ? r->btn : "Choose";
        st_fit(bx + 12, by + 9, combo_w - 40, cur, en ? T(TEXT) : T(TEXT_DIM), FONT_UI);
        st_icon(SI_CHEVDOWN, bx + combo_w - 26, by + 9, 14, T(TEXT_DIM), T(INPUT));
        if (en) st_hit(bx, by, combo_w, 32, HK_COMBO, r->id, 0);
        if (sg.drop_id == r->id) { st_drop_x = bx; st_drop_y = by; st_drop_w = combo_w; st_drop_seen = 1; }
        break;
    }
    case SR_SLIDER: {
        char v[24];
        int sw = 220, sx = rx - sw - 60, range = r->hi - r->lo;
        int val = r->value < r->lo ? r->lo : r->value > r->hi ? r->hi : r->value;
        if (sg.drag_id == r->id) val = sg.drag_val;
        int px = sx + (range > 0 ? (val - r->lo) * sw / range : 0);
        fb_fill_rounded_rect(sx, cy - 2, sw, 4, 2, T(BORDER));
        if (px > sx) fb_fill_rounded_rect(sx, cy - 2, px - sx, 4, 2, en ? T(ACCENT) : T(TEXT_DIM));
        fb_fill_circle(px, cy, 10, T(BORDER));
        fb_fill_circle(px, cy, 9, T(SURFACE));
        fb_fill_circle(px, cy, sg.drag_id == r->id || st_hover(px - 10, cy - 10, 20, 20) ? 6 : 5, en ? T(ACCENT) : T(TEXT_DIM));
        snprintf(v, sizeof(v), "%d%s", val, r->btn);
        fb_text(rx - fb_text_width_font(v, FONT_UI), cy - 8, v, T(TEXT_DIM), FONT_UI);
        if (en) st_hit(sx - 12, cy - 14, sw + 24, 28, HK_SLIDER, r->id, (int)(r - st_rows));
        break;
    }
    case SR_FIELD: {
        int fx = rx - field_w - 84, fy = cy - 16, editing = sg.edit_id == r->id;
        const char *shown = editing ? sg.edit : r->val;
        char masked[96];
        if (r->masked) {
            int n = editing ? sg.edit_len : 0;
            if (n > 95) n = 95;
            for (int i = 0; i < n; i++) masked[i] = '*';
            masked[n] = 0;
            shown = masked;
        }
        fb_fill_rounded_rect(fx, fy, field_w, 32, 5, en ? T(INPUT) : T(SURFACE));
        fb_draw_rounded_rect(fx, fy, field_w, 32, 5, editing ? T(ACCENT) : T(BORDER));
        if (editing) fb_fill_rect(fx + 4, fy + 30, field_w - 8, 2, T(ACCENT));
        int tw = fb_text_width_font(shown, FONT_UI), room = field_w - 20;
        if (editing && tw > room) {                       /* keep the end in view */
            const char *s = shown;
            while (*s && fb_text_width_font(s, FONT_UI) > room) s++;
            fb_text(fx + 10, fy + 9, s, T(TEXT), FONT_UI);
            tw = fb_text_width_font(s, FONT_UI);
        } else if (shown[0]) st_fit(fx + 10, fy + 9, room, shown, en ? T(TEXT) : T(TEXT_DIM), FONT_UI);
        else if (!editing) fb_text(fx + 10, fy + 9, r->masked ? "Type a new one" : "", T(TEXT_DIM), FONT_UI);
        if (editing && ((g_kstate.uptime_ticks / 50) & 1) == 0) fb_fill_rect(fx + 11 + (tw < room ? tw : room), fy + 8, 1, 16, T(TEXT));
        if (en) st_hit(fx, fy, field_w, 32, HK_FIELD, r->id, 0);
        const char *sv = r->btn[0] ? r->btn : "Save";
        int bw = 72, bx = rx - bw;
        int bhv = en && st_hover(bx, fy, bw, 32);
        fb_fill_rounded_rect(bx, fy, bw, 32, 5, editing ? T(ACCENT) : bhv ? T(BORDER) : T(HOVER));
        fb_text(bx + (bw - fb_text_width_font(sv, FONT_UI)) / 2, fy + 9, sv, editing ? T(ACCENT_TEXT) : en ? T(TEXT) : T(TEXT_DIM), FONT_UI);
        if (en) st_hit(bx, fy, bw, 32, HK_SAVE, r->id, 0);
        break;
    }
    case SR_BUTTON: {
        int bw = st_btn_width(r->btn);
        st_btn(rx - bw, cy - 16, bw, r->btn, r->primary, r->danger, en, r->id, 0);
        break;
    }
    case SR_LINK: {
        if (r->external) st_icon(SI_EXTERNAL, rx - 16, cy - 8, 16, T(TEXT_DIM), T(SURFACE));
        else st_icon(SI_CHEVRON, rx - 18, cy - 9, 18, T(TEXT_DIM), T(SURFACE));
        if (r->btn[0]) fb_text(rx - 30 - fb_text_width_font(r->btn, FONT_UI), cy - 8, r->btn, T(TEXT_DIM), FONT_UI);
        if (en) st_hit(x, y, w, h, HK_ACT, r->id, 0);
        break;
    }
    default: break;
    }
}

/* ==========================================================================
 * Hero cards (top of some pages) and Home
 * ========================================================================== */
static void st_monitor(int x, int y, int w, int h)
{
    fb_fill_rounded_rect(x, y, w, h, 6, 0x00202020);
    st_blit_thumb(wallpaper_style(), x + 4, y + 4, w - 8, h - 8);
    fb_fill_rect(x + w / 2 - 6, y + h, 12, 8, T(TEXT_DIM));
    fb_fill_rounded_rect(x + w / 2 - 22, y + h + 8, 44, 4, 2, T(TEXT_DIM));
}

static void st_avatar(int cx, int cy, int r)
{
    fb_fill_circle(cx, cy, r, T(ACCENT));
    const char *n = account_name();
    char ini[2] = { n && n[0] ? n[0] : '?', 0 };
    if (ini[0] >= 'a' && ini[0] <= 'z') ini[0] = (char)(ini[0] - 32);
    int font = r >= 30 ? FONT_LARGE : r >= 20 ? FONT_TITLE : FONT_UI_BOLD;
    int tw = fb_text_width_font(ini, font), th = font == FONT_LARGE ? 32 : font == FONT_TITLE ? 22 : 13;
    fb_text(cx - tw / 2, cy - th / 2 - 2, ini, T(ACCENT_TEXT), font);
}

/* a status line with an icon that opens a page */
static void st_chip(int x, int y, int w, int icon, const char *title, const char *sub, int id)
{
    int hv = st_hover(x, y, w, 40);
    if (hv) fb_fill_rounded_rect(x - 6, y - 2, w + 6, 44, 5, T(HOVER));
    st_icon(icon, x, y + 8, 22, T(ACCENT), T(SURFACE));
    st_fit(x + 32, y + 2, w - 36, title, T(TEXT), FONT_UI_BOLD);
    st_fit(x + 32, y + 21, w - 36, sub, T(TEXT_DIM), FONT_UI);
    st_hit(x - 6, y - 2, w + 6, 44, HK_ACT, id, 0);
}

static void st_draw_hero(st_row_t *r, int x, int y, int w)
{
    char a[96], b[64];
    int h = r->h;
    st_card(x, y, w, h, 0);
    switch (r->value) {
    case HERO_PC: {
        uint64_t total, freef;
        pmm_get_stats(&total, &freef);
        st_monitor(x + 20, y + 18, 150, 84);
        setting_get("device_name", a, sizeof(a));
        st_fit(x + 194, y + 26, w - 194 - 250, a[0] ? a : "Kryzen-PC", T(TEXT), FONT_TITLE);
        sys_cpu_name(b, sizeof(b));
        snprintf(a, sizeof(a), "%u MB RAM", (unsigned)(total >> 8));
        st_fit(x + 194, y + 58, w - 194 - 250, b, T(TEXT_DIM), FONT_UI);
        st_fit(x + 194, y + 76, w - 194 - 250, a, T(TEXT_DIM), FONT_UI);
        st_link_text(x + 194, y + 100, "Rename", sg.page == SP_ABOUT && !sg.qlen ? SA_DEVICE_NAME : SA_GO(SP_ABOUT), FONT_UI);
        if (w > 640) {
            net_info_t ni;
            net_get_info(&ni);
            int cx = x + w - 236;
            st_chip(cx, y + 14, 220, SI_GLOBE, "Network", st_net_state(&ni), SA_GO(SP_NETWORK));
            st_chip(cx, y + 62, 220, SI_AI, assistant_name(), assistant_enabled() ? "On" : "Off", SA_GO(SP_AI));
        }
        break;
    }
    case HERO_NET: {
        net_info_t ni;
        net_get_info(&ni);
        fb_fill_circle(x + 60, y + 66, 38, T(HOVER));
        st_icon(ni.configured && !net_is_offline() ? SI_PLUG : SI_GLOBE, x + 36, y + 42, 48, T(ACCENT), T(HOVER));
        fb_text(x + 120, y + 30, "Ethernet", T(TEXT), FONT_TITLE);
        fb_text(x + 120, y + 62, st_net_state(&ni), ni.configured && !net_is_offline() ? T(OK) : T(TEXT_DIM), FONT_UI);
        net_format_ip(ni.ip, b, sizeof(b));
        snprintf(a, sizeof(a), "IPv4 %s", ni.configured ? b : "-");
        fb_text(x + 120, y + 82, a, T(TEXT_DIM), FONT_UI);
        st_link_text(x + 120, y + 104, "Properties", SA_GO(SP_ETHERNET), FONT_UI);
        if (w > 600) {
            snprintf(a, sizeof(a), "%u in / %u out", (unsigned)ni.rx_frames, (unsigned)ni.tx_frames);
            st_chip(x + w - 236, y + 40, 220, SI_NODES, "Data usage (packets)", a, SA_GO(SP_ADVNET));
        }
        break;
    }
    case HERO_USER: {
        st_avatar(x + 66, y + 66, 42);
        st_fit(x + 130, y + 30, w - 150, account_name(), T(TEXT), FONT_TITLE);
        fb_text(x + 130, y + 62, user_is_admin() ? "Local account  |  Administrator" : "Local account  |  Standard user", T(TEXT_DIM), FONT_UI);
        snprintf(a, sizeof(a), "Sign-in: %s%s%s", account_has_password() ? "password " : "", account_has_pin() ? "PIN " : "",
                 account_has_sign_in() ? "" : "none set");
        fb_text(x + 130, y + 82, a, T(TEXT_DIM), FONT_UI);
        st_link_text(x + 130, y + 104, "Sign-in options", SA_GO(SP_SIGNIN), FONT_UI);
        break;
    }
    case HERO_CLOCK: {
        sys_format_clock(a, sizeof(a));
        fb_text(x + 28, y + 20, a, T(TEXT), FONT_HEADLINE);
        sys_format_date_long(b, sizeof(b));
        fb_text(x + 30, y + 72, b, T(TEXT_DIM), FONT_SUBHEAD);
        int cur = -1, nz = control_panel_zone_count();
        for (int i = 0; i < nz; i++) { int32_t off; control_panel_zone(i, &off); if (sys_tz_is_set() && off == sys_tz_offset()) cur = i; }
        snprintf(a, sizeof(a), "%s%s", cur >= 0 ? control_panel_zone(cur, NULL) : "No time zone chosen",
                 sys_time_auto() ? "  |  set automatically" : "");
        st_fit(x + 30, y + 102, w - 60, a, T(TEXT_DIM), FONT_UI);
        break;
    }
    case HERO_LOOK: {
        st_monitor(x + 20, y + 14, 170, 92);
        fb_text(x + 214, y + 18, "Select a theme to apply", T(TEXT), FONT_UI_BOLD);
        int mode = (int)theme_get_mode(), acc = setting_get_int("accent", 0), ws = wallpaper_style();
        for (int i = 0; i < 4 && x + 214 + i * 96 + 86 < x + w; i++) {
            int tx = x + 214 + i * 96, ty = y + 44;
            st_blit_thumb(st_themes[i].wall, tx, ty, 86, 48);
            uint32_t ac = st_themes[i].accent ? g_accents[st_themes[i].accent] : g_palettes[st_themes[i].mode][TC_ACCENT];
            fb_fill_rounded_rect(tx + 52, ty + 30, 28, 12, 3, g_palettes[st_themes[i].mode][TC_WINDOW]);
            fb_fill_rect(tx + 56, ty + 34, 20, 4, ac);
            int sel = st_themes[i].mode == mode && st_themes[i].accent == acc && st_themes[i].wall == ws;
            if (sel || st_hover(tx, ty, 86, 48)) fb_draw_rounded_rect(tx - 2, ty - 2, 90, 52, 4, sel ? T(ACCENT) : T(TEXT_DIM));
            fb_text(tx, ty + 54, st_themes[i].name, T(TEXT_DIM), FONT_SMALL);
            st_hit(tx - 2, ty - 2, 90, 68, HK_ACT, SA_THEME0 + i, 0);
        }
        break;
    }
    case HERO_FOCUS: {
        int len = setting_get_int("focus_minutes", 30);
        if (st_focus.active) {
            int left = st_focus_left_s(), total = st_focus.minutes * 60;
            snprintf(a, sizeof(a), "%02d:%02d", left / 60, left % 60);
            fb_text(x + 28, y + 22, "Focus session", T(TEXT_DIM), FONT_UI);
            fb_text(x + 26, y + 44, a, T(TEXT), FONT_DISPLAY);
            int bw = w - 56;
            fb_fill_rounded_rect(x + 28, y + 116, bw, 6, 3, T(BORDER));
            int done = total ? (total - left) * bw / total : 0;
            if (done > 0) fb_fill_rounded_rect(x + 28, y + 116, done, 6, 3, T(ACCENT));
            st_btn(x + 28, y + 134, 150, "End session", 0, 0, 1, SA_FOCUS_STOP, 0);
            st_btn(x + 190, y + 134, 120, "+5 minutes", 0, 0, 1, SA_FOCUS_ADD5, 0);
        } else {
            snprintf(a, sizeof(a), "%d min", len);
            fb_text(x + 28, y + 22, "Ready to focus", T(TEXT_DIM), FONT_UI);
            fb_text(x + 26, y + 44, a, T(TEXT), FONT_DISPLAY);
            fb_text(x + 30, y + 112, setting_get_int("focus_dnd", 1) ? "Do not disturb comes on while it runs" : "Notifications still pop up",
                    T(TEXT_DIM), FONT_UI);
            st_btn(x + 28, y + 134, 190, "Start focus session", 1, 0, 1, SA_FOCUS_START, 0);
        }
        break;
    }
    default: break;
    }
}

/* Home: cards, measured first (draw = 0), then drawn */
static int st_home_recent(int x, int y, int w, int draw)
{
    int pages[6], n = st_recent(pages, 4), h = 44 + n * 42 + 6;
    if (!draw) return h;
    st_card(x, y, w, h, 0);
    fb_text(x + 18, y + 16, "Recommended settings", T(TEXT), FONT_UI_BOLD);
    fb_text(x + 18 + fb_text_width_font("Recommended settings", FONT_UI_BOLD) + 10, y + 16, "Recent and often used", T(TEXT_DIM), FONT_UI);
    for (int i = 0; i < n; i++) {
        int iy = y + 44 + i * 42, p = pages[i];
        int hv = st_hover(x + 8, iy, w - 16, 40);
        if (hv) fb_fill_rounded_rect(x + 8, iy, w - 16, 40, 5, T(HOVER));
        st_icon(st_pages[p].icon, x + 20, iy + 10, 20, T(TEXT), hv ? T(HOVER) : T(SURFACE));
        st_fit(x + 54, iy + 4, w - 100, st_title(p), T(TEXT), FONT_UI);
        st_fit(x + 54, iy + 21, w - 100, st_pages[st_pages[p].parent >= 0 ? st_pages[p].parent : p].title, T(TEXT_DIM), FONT_SMALL);
        st_icon(SI_CHEVRON, x + w - 34, iy + 11, 18, T(TEXT_DIM), T(SURFACE));
        st_hit(x + 8, iy, w - 16, 40, HK_ACT, SA_GO(p), 0);
    }
    return h;
}

static int st_home_focus(int x, int y, int w, int draw)
{
    static const int mins[] = { 15, 25, 45, 60 };
    int h = 150;
    if (!draw) return h;
    char a[32];
    st_card(x, y, w, h, 0);
    fb_text(x + 18, y + 16, "Focus", T(TEXT), FONT_UI_BOLD);
    if (st_focus.active) {
        int left = st_focus_left_s();
        snprintf(a, sizeof(a), "%02d:%02d left", left / 60, left % 60);
        fb_text(x + 18, y + 44, a, T(TEXT), FONT_LARGE);
        st_btn(x + 18, y + 98, 130, "End session", 0, 0, 1, SA_FOCUS_STOP, 0);
    } else {
        fb_text(x + 18, y + 42, "Work without notifications for a while", T(TEXT_DIM), FONT_UI);
        for (int i = 0; i < 4; i++) {
            snprintf(a, sizeof(a), "%d min", mins[i]);
            int bw = 76, bx = x + 18 + i * (bw + 8);
            if (bx + bw > x + w - 10) break;
            st_btn(bx, y + 68, bw, a, i == 1, 0, 1, SA_HOME_FOCUS0 + i, 0);
        }
    }
    st_link_text(x + 18, y + 122, "Focus settings", SA_GO(SP_FOCUS), FONT_UI);
    return h;
}

static int st_home_look(int x, int y, int w, int draw)
{
    int h = 168;
    if (!draw) return h;
    st_card(x, y, w, h, 0);
    fb_text(x + 18, y + 16, "Personalise your device", T(TEXT), FONT_UI_BOLD);
    st_blit_thumb(wallpaper_style(), x + 18, y + 44, 152, 86);
    fb_draw_rounded_rect(x + 17, y + 43, 154, 88, 3, T(BORDER));
    int mode = (int)theme_get_mode(), acc = setting_get_int("accent", 0), ws = wallpaper_style();
    for (int i = 0; i < 4; i++) {
        int tx = x + 186 + (i % 2) * 84, ty = y + 44 + (i / 2) * 46;
        if (tx + 76 > x + w - 8) break;
        st_blit_thumb(st_themes[i].wall, tx, ty, 76, 40);
        int sel = st_themes[i].mode == mode && st_themes[i].accent == acc && st_themes[i].wall == ws;
        if (sel || st_hover(tx, ty, 76, 40)) fb_draw_rounded_rect(tx - 2, ty - 2, 80, 44, 4, sel ? T(ACCENT) : T(TEXT_DIM));
        st_hit(tx - 2, ty - 2, 80, 44, HK_ACT, SA_THEME0 + i, 0);
    }
    st_link_text(x + 18, y + 142, "Browse more backgrounds and themes", SA_GO(SP_THEMES), FONT_UI);
    return h;
}

static int st_home_storage(int x, int y, int w, int draw)
{
    int h = 140;
    if (!draw) return h;
    char a[96], b[32], c[32];
    drive_info_t dr[8];
    int nd = storage_list(dr, 8);
    st_card(x, y, w, h, 0);
    fb_text(x + 18, y + 16, "Storage", T(TEXT), FONT_UI_BOLD);
    if (nd > 0) {
        uint64_t used = dr[0].total - dr[0].free;
        st_icon(SI_DISK, x + 18, y + 44, 24, T(TEXT), T(SURFACE));
        st_fit(x + 52, y + 44, w - 70, dr[0].name, T(TEXT), FONT_UI);
        st_fmt_size(used, b, sizeof(b)); st_fmt_size(dr[0].total, c, sizeof(c));
        snprintf(a, sizeof(a), "%s used of %s", b, c);
        fb_text(x + 52, y + 62, a, T(TEXT_DIM), FONT_UI);
        int bw = w - 70, pct = dr[0].total ? (int)(used * 1000 / dr[0].total) : 0;
        fb_fill_rounded_rect(x + 52, y + 86, bw, 6, 3, T(BORDER));
        fb_fill_rounded_rect(x + 52, y + 86, bw * pct / 1000 < 6 ? 6 : bw * pct / 1000, 6, 3, pct >= 900 ? T(DANGER) : T(ACCENT));
    }
    st_link_text(x + 18, y + 112, "See storage and clean up", SA_GO(SP_STORAGE), FONT_UI);
    return h;
}

static int st_home_devices(int x, int y, int w, int draw)
{
    static dev_info_t d[48];
    int n = devmgr_list(d, 48), shown = 0, idx[3];
    for (int i = 0; i < n && shown < 3; i++)
        if (!strcmp(d[i].type, "USB") && strncmp(d[i].name, "USB host", 8)) idx[shown++] = i;
    char nm[64], langs[64];
    int can = 0, printers = 0;
    while (printers < 2 && usb_printer_info(printers, nm, sizeof(nm), langs, sizeof(langs), &can) == 0) printers++;
    int h = 44 + (shown ? shown : 1) * 30 + 36;
    if (!draw) return h;
    st_card(x, y, w, h, 0);
    fb_text(x + 18, y + 16, "Devices", T(TEXT), FONT_UI_BOLD);
    for (int i = 0; i < shown; i++) {
        st_icon(SI_USB, x + 18, y + 44 + i * 30, 18, T(TEXT), T(SURFACE));
        st_fit(x + 46, y + 46 + i * 30, w - 64, d[idx[i]].name, T(TEXT), FONT_UI);
    }
    if (!shown) fb_text(x + 18, y + 46, printers ? "A printer is connected" : "No USB devices plugged in", T(TEXT_DIM), FONT_UI);
    st_link_text(x + 18, y + h - 26, "View all devices", SA_GO(SP_ALLDEV), FONT_UI);
    return h;
}

static int st_home_account(int x, int y, int w, int draw)
{
    int h = 150;
    if (!draw) return h;
    st_card(x, y, w, h, 0);
    fb_text(x + 18, y + 16, "Your account", T(TEXT), FONT_UI_BOLD);
    st_avatar(x + 40, y + 66, 22);
    st_fit(x + 72, y + 50, w - 90, account_name(), T(TEXT), FONT_MEDIUM_BOLD);
    fb_text(x + 72, y + 72, account_has_sign_in() ? "Signs in with a password or PIN" : "No password: anyone can use this PC",
            account_has_sign_in() ? T(TEXT_DIM) : T(WARN), FONT_UI);
    st_link_text(x + 18, y + 104, "Sign-in options", SA_GO(SP_SIGNIN), FONT_UI);
    st_link_text(x + 18, y + 124, "Back up your files", SA_GO(SP_BACKUP), FONT_UI);
    return h;
}

static int st_draw_home(int x, int y, int w)
{
    /* the PC at the top, then two columns of cards (one when narrow) */
    st_row_t hero;
    memset(&hero, 0, sizeof(hero));
    hero.type = SR_HERO; hero.value = HERO_PC; hero.h = 132;
    st_draw_hero(&hero, x, y, w);
    int top = y + 132 + 12;
    int (*cards[])(int, int, int, int) = { st_home_recent, st_home_focus, st_home_look, st_home_storage, st_home_devices, st_home_account };
    int ncards = (int)(sizeof(cards) / sizeof(cards[0]));
    int cols = w >= 620 ? 2 : 1, cw = cols == 2 ? (w - 12) / 2 : w;
    int colh[2] = { top, top };
    for (int i = 0; i < ncards; i++) {
        int c = cols == 2 && colh[1] < colh[0] ? 1 : 0;
        int cx = x + c * (cw + 12);
        int h = cards[i](cx, colh[c], cw, 0);
        cards[i](cx, colh[c], cw, 1);
        colh[c] += h + 12;
    }
    int bottom = colh[0] > colh[1] ? colh[0] : colh[1];
    return bottom - y + 12;
}

/* ==========================================================================
 * Navigation pane, title, the drop-down list, the dialog
 * ========================================================================== */
static int st_nav_w(int w) { return w >= 1040 ? 288 : w >= 880 ? 256 : 220; }

static void st_draw_nav(int x, int y, int nw, int h)
{
    int back = sg.nhist > 0;
    int bhv = back && st_hover(x + 8, y + 8, 36, 32);
    if (bhv) fb_fill_rounded_rect(x + 8, y + 8, 36, 32, 5, T(HOVER));
    st_icon(SI_BACK, x + 18, y + 16, 16, back ? T(TEXT) : T(BORDER), T(WINDOW));
    if (back) st_hit(x + 8, y + 8, 36, 32, HK_BACK, 0, 0);
    fb_text(x + 54, y + 16, "Settings", T(TEXT_DIM), FONT_UI);

    /* the account */
    int uy = y + 46, uhv = st_hover(x + 8, uy, nw - 16, 56);
    if (uhv) fb_fill_rounded_rect(x + 8, uy, nw - 16, 56, 6, T(HOVER));
    st_avatar(x + 40, uy + 28, 22);
    st_fit(x + 72, uy + 9, nw - 84, account_name(), T(TEXT), FONT_MEDIUM_BOLD);
    st_fit(x + 72, uy + 31, nw - 84, user_is_admin() ? "Local account, administrator" : "Local account", T(TEXT_DIM), FONT_UI);
    st_hit(x + 8, uy, nw - 16, 56, HK_USER, 0, 0);

    /* Find a setting */
    int sx = x + 14, sy = uy + 64, sw = nw - 28;
    fb_fill_rounded_rect(sx, sy, sw, 34, 5, T(INPUT));
    fb_draw_rounded_rect(sx, sy, sw, 34, 5, sg.search_focus ? T(ACCENT) : T(BORDER));
    if (sg.search_focus) fb_fill_rect(sx + 4, sy + 32, sw - 8, 2, T(ACCENT));
    if (sg.qlen) {
        st_fit(sx + 12, sy + 10, sw - 46, sg.query, T(TEXT), FONT_UI);
        st_icon(SI_CLOSE, sx + sw - 28, sy + 9, 16, T(TEXT_DIM), T(INPUT));
        st_hit(sx + sw - 32, sy, 32, 34, HK_SEARCH_CLEAR, 0, 0);
    } else {
        fb_text(sx + 12, sy + 10, "Find a setting", T(TEXT_DIM), FONT_UI);
        st_icon(SI_SEARCH, sx + sw - 28, sy + 9, 16, T(TEXT_DIM), T(INPUT));
    }
    if (sg.search_focus && ((g_kstate.uptime_ticks / 50) & 1) == 0) {
        int cw = fb_text_width_font(sg.query, FONT_UI);
        fb_fill_rect(sx + 12 + (cw < sw - 46 ? cw : sw - 46), sy + 9, 1, 16, T(TEXT));
    }
    st_hit(sx, sy, sw - (sg.qlen ? 32 : 0), 34, HK_SEARCH, 0, 0);

    /* the categories */
    int ly = sy + 44, item_h = 34, avail = y + h - ly;
    int total = ST_NNAV * item_h;
    if (sg.nav_scroll > total - avail) sg.nav_scroll = total - avail;
    if (sg.nav_scroll < 0) sg.nav_scroll = 0;
    fb_clip_t saved = fb_get_clip();
    fb_set_clip(x, ly, nw, avail);
    int cat = st_category(sg.page);
    for (int i = 0; i < ST_NNAV; i++) {
        int p = st_nav[i], iy = ly + i * item_h - sg.nav_scroll;
        if (iy + item_h < ly || iy > y + h) continue;
        int sel = !sg.qlen && p == cat, hv = st_hover(x + 6, iy, nw - 12, item_h - 4);
        if (sel) fb_fill_rounded_rect(x + 6, iy, nw - 12, item_h - 4, 5, T(HOVER));
        else if (hv) fb_blend_rect(x + 6, iy, nw - 12, item_h - 4, T(HOVER), 150);
        if (sel) fb_fill_rounded_rect(x + 6, iy + 8, 3, item_h - 20, 1, T(ACCENT));
        st_icon(st_pages[p].icon, x + 22, iy + 7, 17, st_pages[p].color, sel ? T(HOVER) : T(WINDOW));
        st_fit(x + 52, iy + 8, nw - 62, st_title(p), T(TEXT), FONT_UI);
        st_hit(x + 6, iy, nw - 12, item_h - 4, HK_NAV, p, 0);
    }
    fb_restore_clip(saved);
}

/* "System > Display": the parents are links */
static void st_draw_title(int x, int y, int w)
{
    if (sg.qlen) {
        fb_text(x, y, "Search results", T(TEXT), FONT_TITLE);
        return;
    }
    int chain[4], n = 0;
    for (int p = sg.page; p >= 0 && n < 4; p = st_pages[p].parent) chain[n++] = p;
    int total = 0, sep = 26;
    for (int i = n - 1; i >= 0; i--) total += fb_text_width_font(st_title(chain[i]), FONT_TITLE) + (i ? sep : 0);
    if (total > w || n == 1) { st_fit(x, y, w, st_title(sg.page), T(TEXT), FONT_TITLE); return; }
    int cx = x;
    for (int i = n - 1; i >= 0; i--) {
        const char *t = st_title(chain[i]);
        int tw = fb_text_width_font(t, FONT_TITLE);
        if (i) {
            int hv = st_hover(cx, y - 2, tw, 30);
            fb_text(cx, y, t, hv ? T(TEXT) : T(TEXT_DIM), FONT_TITLE);
            st_hit(cx, y - 2, tw, 30, HK_ACT, SA_GO(chain[i]), 0);
            st_icon(SI_CHEVRON, cx + tw + 4, y + 4, 18, T(TEXT_DIM), T(WINDOW));
            cx += tw + sep;
        } else fb_text(cx, y, t, T(TEXT), FONT_TITLE);
    }
}

static void st_draw_drop(int win_y, int win_h)
{
    st_row_t *r = NULL;
    for (int i = 0; i < st_nrows; i++) if (st_rows[i].id == sg.drop_id && st_rows[i].type == SR_CHOICE) r = &st_rows[i];
    if (!r || !st_drop_seen) { sg.drop_id = 0; return; }
    int item_h = 34, vis = r->nopts < 10 ? r->nopts : 10;
    int ph = vis * item_h + 8, pw = st_drop_w;
    for (int i = 0; i < r->nopts; i++) { int ow = fb_text_width_font(r->opts[i], FONT_UI) + 40; if (ow > pw) pw = ow; }
    int px = st_drop_x + st_drop_w - pw, py = st_drop_y + 34;
    if (py + ph > win_y + win_h - 8) py = st_drop_y - ph - 2;
    if (py < win_y + 4) py = win_y + 4;
    if (sg.drop_scroll > r->nopts - vis) sg.drop_scroll = r->nopts - vis;
    if (sg.drop_scroll < 0) sg.drop_scroll = 0;
    fb_blend_rect(px + 3, py + 4, pw, ph, 0x00000000, 60);
    fb_fill_rounded_rect(px, py, pw, ph, 7, T(BORDER));
    fb_fill_rounded_rect(px + 1, py + 1, pw - 2, ph - 2, 6, T(MENU));
    for (int k = 0; k < vis; k++) {
        int i = k + sg.drop_scroll, iy = py + 4 + k * item_h;
        int sel = i == r->value, hv = sg.mx >= px && sg.mx < px + pw && sg.my >= iy && sg.my < iy + item_h;
        if (sel || hv) fb_fill_rounded_rect(px + 4, iy + 1, pw - 8, item_h - 2, 5, T(HOVER));
        if (sel) fb_fill_rounded_rect(px + 4, iy + 9, 3, item_h - 18, 1, T(ACCENT));
        st_fit(px + 16, iy + 9, pw - 28, r->opts[i], T(TEXT), FONT_UI);
        st_hit(px, iy, pw, item_h, HK_DROPITEM, r->id, i);
    }
    if (r->nopts > vis) {                               /* where in the list */
        int th = ph * vis / r->nopts, ty = py + (ph - th) * sg.drop_scroll / (r->nopts - vis);
        fb_fill_rounded_rect(px + pw - 6, ty + 2, 3, th - 4, 1, T(TEXT_DIM));
    }
}

static void st_draw_dialog(int x, int y, int w, int h)
{
    int dw = 460 < w - 40 ? 460 : w - 40;
    int body_lines = st_wrap(0, 0, dw - 48, sg.dlg_body, 0, FONT_UI, 18, 0, 8);
    int dh = 70 + body_lines * 18 + (sg.dlg_mode != ST_DLG_CONFIRM ? 70 : 10) + (sg.dlg_err[0] ? 22 : 0) + 64;
    int dx = x + (w - dw) / 2, dy = y + (h - dh) / 2;
    fb_blend_rect(x, y, w, h, 0x00000000, 120);
    fb_fill_rounded_rect(dx, dy, dw, dh, 8, T(BORDER));
    fb_fill_rounded_rect(dx + 1, dy + 1, dw - 2, dh - 2, 7, T(MENU));
    fb_text(dx + 24, dy + 22, sg.dlg_title, T(TEXT), FONT_MEDIUM_BOLD);
    int cy = dy + 54;
    st_wrap(dx + 24, cy, dw - 48, sg.dlg_body, T(TEXT_DIM), FONT_UI, 18, 1, 8);
    cy += body_lines * 18 + 12;
    if (sg.dlg_mode != ST_DLG_CONFIRM) {
        const char *prompt = sg.dlg_mode == ST_DLG_ERASE ? "Type ERASE to go ahead:" : sg.dlg_mode == ST_DLG_ADMIN
                             ? "An administrator's password or PIN:" : "Your current PIN or password:";
        fb_text(dx + 24, cy, prompt, T(TEXT), FONT_UI);
        cy += 22;
        char m[64];
        int n = sg.dlg_len < 63 ? sg.dlg_len : 63;
        if (sg.dlg_mode == ST_DLG_ERASE) snprintf(m, sizeof(m), "%s", sg.dlg_buf);
        else { for (int i = 0; i < n; i++) m[i] = '*'; m[n] = 0; }
        fb_fill_rounded_rect(dx + 24, cy, dw - 48, 34, 5, T(INPUT));
        fb_draw_rounded_rect(dx + 24, cy, dw - 48, 34, 5, T(ACCENT));
        fb_fill_rect(dx + 28, cy + 32, dw - 56, 2, T(ACCENT));
        fb_text(dx + 34, cy + 10, m, T(TEXT), FONT_UI);
        if (((g_kstate.uptime_ticks / 50) & 1) == 0) fb_fill_rect(dx + 35 + fb_text_width_font(m, FONT_UI), cy + 9, 1, 16, T(TEXT));
        cy += 46;
        if (auth_wait_seconds() && sg.dlg_mode != ST_DLG_ERASE) {
            char wmsg[64];
            snprintf(wmsg, sizeof(wmsg), "Wait %d s before trying again.", auth_wait_seconds());
            fb_text(dx + 24, cy - 8, wmsg, T(WARN), FONT_UI);
        }
    }
    if (sg.dlg_err[0]) { fb_text(dx + 24, cy, sg.dlg_err, T(DANGER), FONT_UI); cy += 22; }
    int danger = sg.dlg_action == SA_RESET1 || sg.dlg_action == SA_RESET2 || sg.dlg_action == SA_RESET3 || sg.dlg_action == SA_NET_RESET;
    int bw = (dw - 24 * 2 - 10) / 2, by = dy + dh - 52;
    fb_fill_rect(dx + 1, by - 14, dw - 2, dh - (by - 14 - dy) - 8, T(SURFACE));
    int ohv = sg.mx >= dx + 24 && sg.mx < dx + 24 + bw && sg.my >= by && sg.my < by + 32;
    fb_fill_rounded_rect(dx + 24, by, bw, 32, 5, danger ? T(DANGER) : T(ACCENT));
    if (ohv) fb_blend_rect(dx + 26, by + 2, bw - 4, 28, 0x00FFFFFF, 28);
    fb_text(dx + 24 + (bw - fb_text_width_font(sg.dlg_btn, FONT_UI)) / 2, by + 9, sg.dlg_btn, danger ? 0x00FFFFFF : T(ACCENT_TEXT), FONT_UI);
    st_hit(dx + 24, by, bw, 32, HK_DLG_OK, 0, 0);
    int chv = sg.mx >= dx + 34 + bw && sg.mx < dx + 34 + 2 * bw && sg.my >= by && sg.my < by + 32;
    fb_fill_rounded_rect(dx + 34 + bw, by, bw, 32, 5, chv ? T(BORDER) : T(HOVER));
    fb_draw_rounded_rect(dx + 34 + bw, by, bw, 32, 5, T(BORDER));
    fb_text(dx + 34 + bw + (bw - fb_text_width_font("Cancel", FONT_UI)) / 2, by + 9, "Cancel", T(TEXT), FONT_UI);
    st_hit(dx + 34 + bw, by, bw, 32, HK_DLG_CANCEL, 0, 0);
}

/* ==========================================================================
 * The window
 * ========================================================================== */
void settings_draw_callback(wm_window_t *win, uint32_t *framebuffer)
{
    (void)framebuffer;
    settings_bind_window(win);
    int x, y, w, h;
    wm_get_client(win, &x, &y, &w, &h);
    sg.nhits = 0;
    if (sg.message[0] && g_kstate.uptime_ticks - sg.message_tick > 1200) sg.message[0] = 0;   /* 12 s */

    fb_fill_rect(x, y, w, h, T(WINDOW));
    int nw = st_nav_w(w);
    st_draw_nav(x, y, nw, h);

    int cx = x + nw + 24, cw = w - nw - 24 - 28;
    if (cw > 1000) cw = 1000;
    st_draw_title(cx, y + 16, cw);
    int vy = y + 60;
    if (sg.message[0]) {                                 /* the message bar */
        uint32_t c = sg.message_ok ? T(OK) : T(DANGER);
        fb_fill_rounded_rect(cx, vy, cw, 38, 6, T(SURFACE));
        fb_blend_rect(cx, vy, cw, 38, c, 40);
        fb_fill_rounded_rect(cx, vy, 4, 38, 2, c);
        st_icon(sg.message_ok ? SI_CHECK : SI_WARN, cx + 14, vy + 10, 18, c, T(SURFACE));
        st_fit(cx + 42, vy + 11, cw - 84, sg.message, T(TEXT), FONT_UI);
        st_icon(SI_CLOSE, cx + cw - 28, vy + 11, 16, T(TEXT_DIM), T(SURFACE));
        st_hit(cx + cw - 34, vy + 4, 30, 30, HK_MSG_CLOSE, 0, 0);
        vy += 46;
    }
    int vh = y + h - vy;
    sg.view_h = vh;

    st_drop_seen = 0;
    st_build();
    fb_clip_t saved = fb_get_clip();
    fb_set_clip(x + nw, vy, w - nw, vh);
    if (!sg.qlen && sg.page == SP_HOME) {
        int max_scroll = sg.content_h - vh;
        if (sg.scroll > max_scroll) sg.scroll = max_scroll;
        if (sg.scroll < 0) sg.scroll = 0;
        sg.content_h = st_draw_home(cx, vy + 4 - sg.scroll, cw) + 8;
    } else {
        st_layout(cw);
        if (sg.seek[0]) {                               /* after a search: to the setting */
            for (int i = 0; i < st_nrows; i++)
                if (!strncmp(st_rows[i].label, sg.seek, sizeof(sg.res[0].label) - 1)) { sg.scroll = st_rows[i].y - 60; break; }
            sg.seek[0] = 0;
        }
        int max_scroll = sg.content_h - vh;
        if (sg.scroll > max_scroll) sg.scroll = max_scroll;
        if (sg.scroll < 0) sg.scroll = 0;
        for (int i = 0; i < st_nrows; i++) {
            st_row_t *r = &st_rows[i];
            int ry = vy + 4 + r->y - sg.scroll;
            if (ry + r->h < vy || ry > vy + vh) continue;
            st_draw_row(r, cx, ry, cw);
        }
        if (!st_nrows && sg.qlen) {
            fb_text(cx, vy + 20, "No settings match that.", T(TEXT_DIM), FONT_MEDIUM);
            fb_text(cx, vy + 46, "Try another word, such as wallpaper, volume, password or time zone.", T(TEXT_DIM), FONT_UI);
        }
    }
    fb_restore_clip(saved);

    if (sg.content_h > vh) {                            /* scroll bar */
        int max_scroll = sg.content_h - vh;
        int th = vh * vh / sg.content_h;
        if (th < 30) th = 30;
        int ty = vy + (vh - th) * sg.scroll / (max_scroll > 0 ? max_scroll : 1);
        int sbx = x + w - 10;
        fb_fill_rounded_rect(sbx, ty + 2, st_hover(sbx - 6, vy, 16, vh) ? 6 : 3, th - 4, 2, T(TEXT_DIM));
        st_hit(sbx - 6, vy, 16, vh, HK_SCROLLBAR, vy, vh);
    }
    if (sg.drop_id) st_draw_drop(y, h);
    if (sg.dlg_open) { sg.nhits = 0; st_draw_dialog(x, y, w, h); }
}

/* ==========================================================================
 * Search: every setting on every page, worked out once per change of the
 * query (st_search_run) and shown as links (st_build_results)
 * ========================================================================== */
static void st_path(int p, char *out, size_t n)
{
    int chain[4], k = 0;
    for (int q = p; q >= 0 && k < 4; q = st_pages[q].parent) chain[k++] = q;
    out[0] = 0;
    for (int i = k - 1; i >= 0; i--) {
        size_t l = strlen(out);
        snprintf(out + l, n - l, "%s%s", i == k - 1 ? "" : "  >  ", st_title(chain[i]));
    }
}

static void st_search_run(void)
{
    const char *q = sg.query;
    sg.nres = 0;
    if (!sg.qlen) return;
    /* the pages: names, descriptions and other words for them */
    for (int p = 1; p < SP_COUNT && sg.nres < ST_MAX_RES; p++) {
        if (p == SP_ACCMOUSE) continue;                           /* the same page as Bluetooth & devices > Mouse */
        if (st_lower_has(st_title(p), q) || st_lower_has(st_pages[p].words, q) || (sg.qlen >= 3 && st_lower_has(st_pages[p].desc, q))) {
            sg.res[sg.nres].page = p;
            sg.res[sg.nres].label[0] = 0;
            sg.nres++;
        }
    }
    /* each setting, by its name (and its description, for three letters or more) */
    st_searching = 1;
    for (int p = 1; p < SP_COUNT && sg.nres < ST_MAX_RES; p++) {
        if (p == SP_ACCMOUSE) continue;
        st_build_page(p);
        for (int i = 0; i < st_nrows && sg.nres < ST_MAX_RES; i++) {
            const st_row_t *r = &st_rows[i];
            if (!r->label[0] || r->type == SR_HEAD || r->type == SR_NOTE || r->type == SR_HERO || r->type == SR_TEXTAREA) continue;
            if (r->type == SR_LINK && r->id >= SA_GO(0) && r->id < SA_GO(SP_COUNT)) continue;    /* a page: above */
            if (!st_lower_has(r->label, q) && !(sg.qlen >= 3 && st_lower_has(r->text, q))) continue;
            int dup = 0;
            for (int k = 0; k < sg.nres && !dup; k++) dup = !strncmp(sg.res[k].label, r->label, sizeof(sg.res[0].label) - 1);
            if (dup) continue;
            sg.res[sg.nres].page = p;
            snprintf(sg.res[sg.nres].label, sizeof(sg.res[0].label), "%.63s", r->label);
            sg.nres++;
        }
    }
    st_searching = 0;
    st_nrows = 0;
}

static void st_build_results(void)
{
    char where[176];
    st_nrows = 0;
    for (int k = 0; k < sg.nres; k++) {
        int p = sg.res[k].page;
        st_row_t *r;
        if (sg.res[k].label[0]) {
            st_path(p, where, sizeof(where));
            r = st_link(sg.res[k].label, where, st_pages[p].icon, SA_RESULT0 + k);
        } else {
            char up[120];
            if (st_pages[p].parent >= 0) st_path(st_pages[p].parent, up, sizeof(up));
            else snprintf(up, sizeof(up), "Settings");
            snprintf(where, sizeof(where), "%s  |  %s", up, st_pages[p].desc);
            r = st_link(st_title(p), where, st_pages[p].icon, SA_RESULT0 + k);
        }
        (void)r;
    }
}

/* ==========================================================================
 * Going to pages
 * ========================================================================== */
static void st_edit_clear(void)
{
    memset(sg.edit, 0, sizeof(sg.edit));        /* passwords and keys do not linger */
    sg.edit_len = 0;
    sg.edit_id = 0;
}

static void st_go(int page, int push)
{
    if (page < 0 || page >= SP_COUNT) return;
    if (push && (page != sg.page || sg.qlen)) {
        if (sg.nhist == 16) {
            memmove(sg.hist, sg.hist + 1, 15 * sizeof(int));
            memmove(sg.hist_scroll, sg.hist_scroll + 1, 15 * sizeof(int));
            sg.nhist = 15;
        }
        sg.hist[sg.nhist] = sg.page;
        sg.hist_scroll[sg.nhist] = sg.scroll;
        sg.nhist++;
    }
    sg.page = page;
    sg.scroll = 0;
    st_edit_clear();
    sg.drop_id = sg.drag_id = 0;
    sg.qlen = 0; sg.query[0] = 0; sg.nres = 0; sg.search_focus = 0;
    sg.message[0] = 0;
    st_recent_note(page);
    if (page == SP_STORAGE && !st_scan.running) st_scan_start();
    if (page == SP_INSTALLED) { st_apt_n = -1; sg.app_shown = 25; }
    if (page == SP_ETHERNET || page == SP_NETWORK) sg.net_loaded = 0;
    if (page == SP_PROXY || page == SP_NETWORK) sg.px_loaded = 0;
    desktop_invalidate();
}

static void st_back(void)
{
    if (sg.qlen) { sg.qlen = 0; sg.query[0] = 0; sg.nres = 0; desktop_invalidate(); return; }
    if (sg.nhist <= 0) return;
    sg.nhist--;
    int scroll = sg.hist_scroll[sg.nhist];
    st_go(sg.hist[sg.nhist], 0);
    sg.scroll = scroll;
}

static const st_row_t *st_row_by_id(int id)
{
    for (int i = 0; i < st_nrows; i++) if (st_rows[i].id == id && st_rows[i].type != SR_HEAD) return &st_rows[i];
    return NULL;
}

/* ==========================================================================
 * The dialog
 * ========================================================================== */
static void st_dialog(int action, int value, int mode, const char *title, const char *body, const char *btn)
{
    sg.dlg_open = 1;
    sg.dlg_action = action;
    sg.dlg_value = value;
    sg.dlg_mode = mode;
    snprintf(sg.dlg_title, sizeof(sg.dlg_title), "%s", title);
    snprintf(sg.dlg_body, sizeof(sg.dlg_body), "%s", body);
    snprintf(sg.dlg_btn, sizeof(sg.dlg_btn), "%s", btn);
    memset(sg.dlg_buf, 0, sizeof(sg.dlg_buf));
    sg.dlg_len = 0;
    sg.dlg_err[0] = 0;
    st_edit_clear();
    sg.drop_id = sg.drag_id = sg.search_focus = 0;
    desktop_invalidate();
}

static void st_dialog_close(void)
{
    sg.dlg_open = 0;
    memset(sg.dlg_buf, 0, sizeof(sg.dlg_buf));
    sg.dlg_len = 0;
    sg.dlg_err[0] = 0;
    desktop_invalidate();
}

static int st_is_secret_field(int id)
{
    return id == SA_PASSWORD || id == SA_PIN || id == SA_VOICE || id == SA_USER_ADD || (id >= SA_USER_PASS0 && id < SA_USER_PASS0 + 20);
}

/* Changes to how people sign in ask for the current PIN or password first,
 * once per window. */
static int st_needs_verify(int id)
{
    int sensitive = st_is_secret_field(id) || id == SA_PASSWORD_DEL || id == SA_PIN_DEL || id == SA_VOICE_DEL ||
                    (id >= SA_USER_ROLE0 && id < SA_USER_PASS0 + 20);
    return sensitive && (account_has_password() || account_has_pin()) && !sg.verified;
}

static void st_verify_first(int id, int value)
{
    st_dialog(id, value, ST_DLG_SELF, "Confirm it's you", "Changes to how this PC is signed in to need your current PIN or password.", "OK");
}

/* ==========================================================================
 * Text boxes
 * ========================================================================== */
static int st_is_form_field(int id)
{
    return id == SA_IP_ADDR || id == SA_IP_MASK || id == SA_IP_GW || id == SA_DNS_ADDR || id == SA_PX_ADDR || id == SA_PX_BYPASS ||
           id == SA_APP_FILTER || id == SA_TYPE_TEST;
}

static void st_edit_begin(int id)
{
    const st_row_t *r = st_row_by_id(id);
    if (!r || r->type != SR_FIELD || !r->enabled) return;
    if (st_needs_verify(id)) { st_verify_first(id, 0); return; }
    st_edit_clear();
    sg.edit_id = id;
    sg.search_focus = 0;
    sg.drop_id = 0;
    if (!r->masked) snprintf(sg.edit, sizeof(sg.edit), "%s", r->val);
    sg.edit_len = (int)strlen(sg.edit);
    desktop_invalidate();
}

static int st_days_in(int y, int m)
{
    static const int d[12] = { 31, 28, 31, 30, 31, 30, 31, 31, 30, 31, 30, 31 };
    return m == 2 && ((y % 4 == 0 && y % 100 != 0) || y % 400 == 0) ? 29 : d[(m - 1) % 12];
}

static void st_commit(int id, const char *text)
{
    char err[160] = "", msg[200];
    int rc = 0;
    switch (id) {
    /* forms: kept until their Save button */
    case SA_IP_ADDR:   snprintf(sg.ip, sizeof(sg.ip), "%s", text); return;
    case SA_IP_MASK:   snprintf(sg.mask, sizeof(sg.mask), "%s", text); return;
    case SA_IP_GW:     snprintf(sg.gw, sizeof(sg.gw), "%s", text); return;
    case SA_DNS_ADDR:  snprintf(sg.dns, sizeof(sg.dns), "%s", text); return;
    case SA_PX_ADDR:   snprintf(sg.px_addr, sizeof(sg.px_addr), "%s", text); return;
    case SA_PX_BYPASS: snprintf(sg.px_bypass, sizeof(sg.px_bypass), "%s", text); return;
    case SA_APP_FILTER: snprintf(sg.app_filter, sizeof(sg.app_filter), "%s", text); sg.app_shown = 25; return;
    case SA_TYPE_TEST: return;

    case SA_DEVICE_NAME:
        if (!text[0]) { st_say(0, "Type a name for this PC."); return; }
        if (prefs_set("device_name", text, msg, sizeof(msg)) != 0) st_say(0, "%s", msg);
        else st_say(1, "This PC is now called %s.", text);
        return;
    case SA_PICTURE: {
        char path[256];
        if (!text[0]) return;
        sh_path(text, path, sizeof(path));
        if (prefs_set("wallpaper", path, msg, sizeof(msg)) != 0) st_say(0, "%s", msg);
        else st_say(1, "The picture is your background.");
        return;
    }
    case SA_ASSOC_ADD: {
        char ext[20], path[64], cur[48];
        size_t k = 0;
        const char *a = text[0] == '.' ? text + 1 : text;
        int ok = a[0] != 0;
        for (; *a && k < 14; a++) {
            char c = *a;
            if (c >= 'A' && c <= 'Z') c = (char)(c + 32);
            if (!((c >= 'a' && c <= 'z') || (c >= '0' && c <= '9') || c == '_' || c == '-')) { ok = 0; break; }
            ext[1 + k++] = c;
        }
        if (!ok || *a) { st_say(0, "Type a file type like .odt (letters and digits)."); return; }
        ext[0] = '.'; ext[1 + k] = 0;
        snprintf(path, sizeof(path), "HKCR\\%s", ext);
        if (reg_get_text(path, "", cur, sizeof(cur)) == 0 && cur[0]) { st_say(0, "%s files already open in %s (change it below).", ext, cur); return; }
        if (reg_open_key(path, 1) < 0 || reg_set_sz(path, "", "Notepad") != 0 || reg_flush_checked() != 0) st_say(0, "It could not be saved.");
        else st_say(1, "%s files open in Notepad; choose another app below.", ext);
        return;
    }
    case SA_NAME:
        if (!text[0]) { st_say(0, "Type your name."); return; }
        rc = account_set_name(text);
        if (rc) st_say(0, "That name could not be used (it may belong to another user)."); else st_say(1, "Your name was changed.");
        return;
    case SA_PASSWORD:
        if (!text[0]) return;
        rc = account_set_password(text);
        if (rc) st_say(0, "The password could not be saved."); else st_say(1, "Password saved.");
        return;
    case SA_PIN:
        if (!text[0]) return;
        rc = account_set_pin(text, err, sizeof(err));
        if (rc) st_say(0, "%s", err[0] ? err : "The PIN could not be saved."); else st_say(1, "PIN saved.");
        return;
    case SA_VOICE:
        if (!text[0]) return;
        rc = account_set_voice(text, err, sizeof(err));
        if (rc) st_say(0, "%s", err[0] ? err : "The passphrase could not be saved."); else st_say(1, "Spoken passphrase saved.");
        return;
    case SA_USER_ADD:
        if (!text[0] || st_admin_only("add users")) return;
        if (user_add(text, "", "", "", 0, err, sizeof(err)) < 0) st_say(0, "%s", err[0] ? err : "The user could not be added.");
        else st_say(1, "%s was added. They can sign in from the sign-in screen.", text);
        return;
    case SA_SET_DATE: case SA_SET_TIME: {
        if (!text[0]) return;
        if (sys_time_auto()) { st_say(0, "Turn off \"Set the time automatically\" first."); return; }
        if (st_admin_only("change the time")) return;
        sys_time_t t;
        sys_get_time(&t);
        int pos = 0;
        if (id == SA_SET_DATE) {
            int y = st_atoi(text, &pos), m = text[pos] == '-' ? (pos++, st_atoi(text, &pos)) : -1;
            int d = text[pos] == '-' ? (pos++, st_atoi(text, &pos)) : -1;
            if (y < 2000 || y > 2099 || m < 1 || m > 12 || d < 1 || d > st_days_in(y, m) || text[pos]) {
                st_say(0, "Write the date as YYYY-MM-DD, for example 2026-12-09."); return;
            }
            t.year = y; t.month = m; t.day = d;
        } else {
            int hh = st_atoi(text, &pos), mm = text[pos] == ':' ? (pos++, st_atoi(text, &pos)) : -1;
            if (hh < 0 || hh > 23 || mm < 0 || mm > 59 || text[pos]) { st_say(0, "Write the time as HH:MM, for example 14:30."); return; }
            t.hour = hh; t.minute = mm; t.second = 0;
        }
        sys_set_local_time(&t);
        st_say(1, "The clock was set.");
        return;
    }
    case SA_AI_NAME:
        if (prefs_set("ai_name", text, msg, sizeof(msg)) != 0) st_say(0, "%s", msg);
        else st_say(1, "The AI is now called %s.", assistant_name());
        return;
    case SA_AI_OMODEL: prefs_set("ai_online_model", text, msg, sizeof(msg)); st_say(1, text[0] ? "Model saved." : "The model is chosen automatically."); return;
    case SA_AI_LURL:   prefs_set("ai_local_url", text, msg, sizeof(msg)); ai_online_reload(); st_say(1, "Address saved."); return;
    case SA_AI_LMODEL: prefs_set("ai_local_model", text, msg, sizeof(msg)); ai_online_reload(); st_say(1, "Model saved."); return;
    case SA_AI_OKEY: {
        /* kept in this account's encrypted secrets (kernel/secrets.c) */
        if (secret_set("online_key_google", text) != 0) { st_say(0, "The key could not be saved on this PC."); return; }
        ai_online_reload();
        st_say(1, text[0] ? "API key saved to your account." : "API key removed.");
        return;
    }
    case SA_APT_ADD:
        if (!text[0] || st_admin_only("add software sources")) return;
        if (apt_extra_add(text, err, sizeof(err)) != 0) st_say(0, "%s", err);
        else st_say(1, "Added. Check for updates to see its software.");
        return;
    default:
        if (id >= SA_USER_PASS0 && id < SA_USER_PASS0 + 20 && text[0]) {
            user_info_t u;
            if (st_admin_only("change other people's passwords") || user_info(id - SA_USER_PASS0, &u) != 0) return;
            if (user_reset_password(u.name, text, err, sizeof(err)) != 0) st_say(0, "%s", err[0] ? err : "The password could not be set.");
            else st_say(1, "%s's password was set. Their PIN and passphrase were cleared.", u.name);
        }
        return;
    }
}

/* leaving a text box: a form keeps what was typed; anything else is dropped */
static void st_edit_leave(void)
{
    if (!sg.edit_id) return;
    if (st_is_form_field(sg.edit_id)) st_commit(sg.edit_id, sg.edit);
    st_edit_clear();
}

static void st_edit_enter(void)
{
    int id = sg.edit_id;
    char t[256];
    if (id == SA_TYPE_TEST) return;
    snprintf(t, sizeof(t), "%s", sg.edit);
    st_edit_clear();
    st_commit(id, t);
    memset(t, 0, sizeof(t));
    desktop_invalidate();
}

/* Tab: the next text box on the page */
static void st_edit_next(int back)
{
    int cur = -1;
    for (int i = 0; i < st_nrows; i++) if (st_rows[i].id == sg.edit_id && st_rows[i].type == SR_FIELD) cur = i;
    if (cur < 0) return;
    for (int k = 1; k < st_nrows; k++) {
        int i = (cur + (back ? -k : k) + st_nrows) % st_nrows;
        if (st_rows[i].type == SR_FIELD && st_rows[i].enabled && !st_rows[i].masked) {
            st_edit_leave();
            st_edit_begin(st_rows[i].id);
            return;
        }
    }
}

/* ==========================================================================
 * Doing things
 * ========================================================================== */
static void st_pref_apply(int id, int value)
{
    int k = id - SA_PREF0;
    const st_row_t *r = st_row_by_id(id);
    char v[64], msg[200];
    if (!r || k < 0 || k >= PF_COUNT) return;
    if (r->type == SR_TOGGLE) snprintf(v, sizeof(v), "%s", value ? "on" : "off");
    else if (r->type == SR_CHOICE) {
        if (!r->vals || value < 0 || value >= r->nopts) return;
        snprintf(v, sizeof(v), "%s", r->vals[value]);
    } else {
        if (k == PF_BRIGHT && value < 10) value = 10;
        snprintf(v, sizeof(v), "%d", value);
    }
    if (prefs_set(st_pref_names[k], v, msg, sizeof(msg)) != 0) st_say(0, "%s", msg);
}

static void st_theme_apply(int i)
{
    char msg[200];
    if (i < 0 || i >= ST_NTHEMES) return;
    prefs_set("theme", st_themes[i].mode == THEME_LIGHT ? "light" : "dark", msg, sizeof(msg));
    prefs_set("accent", SV_ACCENT[st_themes[i].accent], msg, sizeof(msg));
    if (prefs_set("wallpaper", wallpaper_style_name(st_themes[i].wall), msg, sizeof(msg)) != 0) st_say(0, "%s", msg);
}

static void st_px_apply(int on)
{
    static const char *const vars[] = { "http_proxy", "https_proxy", "HTTP_PROXY", "HTTPS_PROXY" };
    if (on) {
        const char *a = sg.px_addr, *p = strstr(a, "://");
        if (p) a = p + 3;
        const char *colon = strrchr(a, ':');
        int pos = 0, port = -1;
        if (colon) { pos = (int)(colon - a) + 1; port = st_atoi(a, &pos); }
        if (!a[0] || !colon || colon == a || port <= 0 || port > 65535 || (a[pos] && a[pos] != '/')) {
            st_say(0, "Type the proxy as address:port, for example 192.168.1.10:3128.");
            return;
        }
        char v[128];
        int hostlen = 0;
        while (a[hostlen] && a[hostlen] != '/') hostlen++;
        snprintf(v, sizeof(v), "http://%.*s/", hostlen, a);
        for (int i = 0; i < 4; i++) { reg_set_sz("HKCU\\Environment", vars[i], v); shell_environment_set(vars[i], v); }
        reg_set_sz("HKCU\\Environment", "no_proxy", sg.px_bypass);
        reg_set_sz("HKCU\\Environment", "NO_PROXY", sg.px_bypass);
        shell_environment_set("no_proxy", sg.px_bypass);
        shell_environment_set("NO_PROXY", sg.px_bypass);
    } else {
        for (int i = 0; i < 4; i++) { reg_delete_value("HKCU\\Environment", vars[i]); shell_environment_unset(vars[i]); }
        reg_delete_value("HKCU\\Environment", "no_proxy");
        reg_delete_value("HKCU\\Environment", "NO_PROXY");
        shell_environment_unset("no_proxy");
        shell_environment_unset("NO_PROXY");
    }
    if (reg_flush_checked() != 0) st_say(0, "The proxy could not be saved.");
    else st_say(1, on ? "Programs started from now on use the proxy." : "No proxy: programs connect directly.");
    sg.px_loaded = 0;
}

static void st_print_test(void)
{
    char page[600], pc[40], date[48], clock[24], nm[64], langs[96], msg[120];
    int can = 0;
    if (usb_printer_info(0, nm, sizeof(nm), langs, sizeof(langs), &can) != 0) { st_say(0, "No printer is connected."); return; }
    setting_get("device_name", pc, sizeof(pc));
    sys_format_date_long(date, sizeof(date));
    sys_format_clock(clock, sizeof(clock));
    snprintf(page, sizeof(page),
             "Kryzen OS - printer test page\n\nPrinter:  %s\nComputer: %s\nPrinted:  %s, %s\n\n"
             "If you can read this page, the printer works with Kryzen OS.\n\n"
             "ABCDEFGHIJKLMNOPQRSTUVWXYZ\nabcdefghijklmnopqrstuvwxyz\n0123456789 !\"#$%%&'()*+,-./:;<=>?@[]{}\n",
             nm, pc[0] ? pc : "Kryzen-PC", date, clock);
    if (print_text(page, msg, sizeof(msg)) == 0) st_say(1, "Test page %s.", msg);
    else st_say(0, "Not printed: %s.", msg);
}

static void st_copy_specs(void)
{
    char t[600], nm[64], cpu[64];
    uint64_t total, freef;
    pmm_get_stats(&total, &freef);
    setting_get("device_name", nm, sizeof(nm));
    sys_cpu_name(cpu, sizeof(cpu));
    snprintf(t, sizeof(t),
             "Device name\t%s\nProcessor\t%s\nInstalled RAM\t%u MB\nSystem type\t64-bit operating system, x86-64 processor\n"
             "Display\t%u x %u\nEdition\tKryzen OS 2026\nVersion\t2026, built %s\n",
             nm[0] ? nm : "Kryzen-PC", cpu, (unsigned)(total >> 8), fb_get_width(), fb_get_height(), __DATE__);
    clipboard_set(t, strlen(t));
    st_say(1, "Device specifications copied.");
}

static void st_copy_net(void)
{
    net_info_t ni;
    char ip[20], mask[20], gw[20], dns[20], adapter[64], t[600];
    net_get_info(&ni);
    net_format_ip(ni.ip, ip, sizeof(ip));
    net_format_ip(ni.mask, mask, sizeof(mask));
    net_format_ip(ni.gateway, gw, sizeof(gw));
    net_format_ip(ni.dns, dns, sizeof(dns));
    st_dev_name("Network", adapter, sizeof(adapter), "None");
    snprintf(t, sizeof(t),
             "Adapter\t%s\nConnection\t%s\nIP assignment\t%s\nIPv4 address\t%s\nSubnet mask\t%s\nDefault gateway\t%s\nDNS server\t%s\n"
             "Physical address (MAC)\t%02X-%02X-%02X-%02X-%02X-%02X\nPackets received\t%u\nPackets sent\t%u\n",
             adapter, st_net_state(&ni), net_is_static() ? "Manual" : "Automatic (DHCP)", ni.configured ? ip : "-", ni.configured ? mask : "-",
             ni.configured ? gw : "-", ni.configured ? dns : "-", ni.mac[0], ni.mac[1], ni.mac[2], ni.mac[3], ni.mac[4], ni.mac[5],
             (unsigned)ni.rx_frames, (unsigned)ni.tx_frames);
    clipboard_set(t, strlen(t));
    st_say(1, "The connection's properties were copied.");
}

static void st_do(int id, int value, int confirmed);

static void st_empty_trash(int confirmed)
{
    if (!confirmed) {
        st_dialog(SA_EMPTY_TRASH, 0, ST_DLG_CONFIRM, "Empty the Recycle Bin?", "Everything in it is deleted for good.", "Empty");
        return;
    }
    int n = file_explorer_empty_trash();
    st_scan.done = 0;
    desktop_files_changed();
    st_say(1, n == 1 ? "1 item was deleted." : "%d items were deleted.", n);
    if (sg.page == SP_STORAGE) st_scan_start();
}

static void st_do(int id, int value, int confirmed)
{
    char msg[200], err[160] = "";

    /* ---- ranges ---- */
    if (id >= SA_GO(0) && id < SA_GO(SP_COUNT)) { st_go(id - SA_GO(0), 1); return; }
    if (id >= SA_PREF0 && id < SA_PREF0 + PF_COUNT) { st_pref_apply(id, value); desktop_invalidate(); return; }
    if (id >= SA_RESULT0 && id < SA_RESULT0 + ST_MAX_RES) {
        int k = id - SA_RESULT0;
        if (k >= sg.nres) return;
        char label[64];
        snprintf(label, sizeof(label), "%s", sg.res[k].label);
        st_go(sg.res[k].page, 1);
        if (label[0]) {
            snprintf(sg.seek, sizeof(sg.seek), "%s", label);
            snprintf(sg.flash, sizeof(sg.flash), "%s", label);
            sg.flash_until = g_kstate.uptime_ticks + 250;
        }
        return;
    }
    if (id >= SA_HOME_FOCUS0 && id < SA_HOME_FOCUS0 + 4) {
        static const int mins[] = { 15, 25, 45, 60 };
        st_focus_start(mins[id - SA_HOME_FOCUS0]);
        return;
    }
    if (id >= SA_STARTUP0 && id < SA_STARTUP0 + 40) {
        char key[48];
        snprintf(key, sizeof(key), "startup_%s", desktop_app_key(id - SA_STARTUP0));
        setting_set_int(key, value);
        desktop_invalidate();
        return;
    }
    if (id >= SA_PIN0 && id < SA_PIN0 + 40) { taskbar_set_pinned(id - SA_PIN0, value); desktop_invalidate(); return; }
    if (id >= SA_USER_ROLE0 && id < SA_USER_ROLE0 + 20) {
        user_info_t u;
        if (st_admin_only("change accounts") || user_info(id - SA_USER_ROLE0, &u) != 0) return;
        if (!confirmed && st_needs_verify(id)) { st_verify_first(id, value); return; }
        if (user_set_admin(u.name, !u.admin, err, sizeof(err)) != 0) st_say(0, "%s", err[0] ? err : "The account type could not be changed.");
        else st_say(1, "%s is now %s.", u.name, u.admin ? "a standard user" : "an administrator");
        return;
    }
    if (id >= SA_USER_DEL0 && id < SA_USER_DEL0 + 20) {
        user_info_t u;
        if (st_admin_only("remove users") || user_info(id - SA_USER_DEL0, &u) != 0) return;
        if (!confirmed) {
            snprintf(msg, sizeof(msg), "%s's account and every file in their home folder are deleted. This cannot be undone.", u.name);
            st_dialog(id, value, st_needs_verify(id) ? ST_DLG_SELF : ST_DLG_CONFIRM, "Remove this user?", msg, "Remove");
            return;
        }
        if (user_remove(u.name, err, sizeof(err)) != 0) st_say(0, "%s", err[0] ? err : "The user could not be removed.");
        else st_say(1, "%s was removed.", u.name);
        return;
    }
    if (id >= SA_APT_SRC0 && id < SA_APT_SRC0 + 8) {
        if (st_admin_only("change the software sources")) return;
        int f = apt_sources_get() ^ (1 << (id - SA_APT_SRC0));
        if (apt_sources_set(f | APT_SRC_MAIN) != 0) st_say(0, "The software sources could not be saved.");
        else st_say(1, "Saved. Check for updates to use the change.");
        return;
    }
    if (id >= SA_APT_DEL0 && id < SA_APT_DEL0 + APT_EXTRA_MAX) {
        int i = id - SA_APT_DEL0;
        if (st_admin_only("change the software sources")) return;
        if (!confirmed) {
            st_dialog(id, value, ST_DLG_CONFIRM, "Remove this repository?", "Its software can no longer be installed or updated. What is installed stays.", "Remove");
            return;
        }
        if (apt_extra_remove(s_apt_files[i], s_apt_lines[i]) != 0) st_say(0, "That repository could not be removed.");
        else st_say(1, "Removed. Check for updates to use the change.");
        return;
    }
    if (id >= SA_PKG_DEL0 && id < SA_PKG_DEL0 + 16) {
        int i = id - SA_PKG_DEL0;
        if (i >= st_npkgs || st_admin_only("uninstall apps")) return;
        char name[64];
        snprintf(name, sizeof(name), "%s", st_pkgs[i].name);
        if (!confirmed) {
            snprintf(msg, sizeof(msg), "%s and its files are removed from this PC.", st_pkgs[i].title);
            st_dialog(id, value, ST_DLG_CONFIRM, "Uninstall this app?", msg, "Uninstall");
            return;
        }
        if (pkg_uninstall(name) == 0) st_say(1, "%s was uninstalled.", st_pkgs[i].title);
        else st_say(0, "%s could not be uninstalled.", st_pkgs[i].title);
        return;
    }
    if (id >= SA_LX_DEL0 && id < SA_LX_DEL0 + 400) {
        lxapp_t *x = lxapps_get(id - SA_LX_DEL0);
        if (!x || st_admin_only("uninstall apps")) return;
        if (!confirmed) {
            snprintf(msg, sizeof(msg), "apt removes the Debian package that installed %s, and programs that need that package.", x->name);
            st_dialog(id, value, ST_DLG_CONFIRM, "Uninstall this app?", msg, "Uninstall");
            return;
        }
        if (st_own_start(x->id, x->name, 1) != 0) st_say(0, "A search for a package is still running; try again in a moment.");
        else st_say(1, "Looking for the package that installed %s...", x->name);
        return;
    }
    if (id >= SA_WIN_OPEN0 && id < SA_WIN_OPEN0 + 60) {
        static char wl[4096];
        int n = windows_programs(wl, sizeof(wl)), k = 0;
        const char *path = NULL;
        for (char *l = wl; n > 0 && *l && k < 60 && !path; k++) {
            char *e = strchr(l, '\n');
            if (e) *e = 0;
            char *tab = strchr(l, '\t');
            if (tab && k == id - SA_WIN_OPEN0) path = tab + 1;
            l = e ? e + 1 : l + strlen(l);
        }
        if (!path || windows_run(path) != 0) st_say(0, "The program could not be started.");
        else st_say(1, "Starting...");
        return;
    }
    if (id >= SA_ASSOC0 && id < SA_ASSOC0 + 64) {
        int k = id - SA_ASSOC0;
        if (k >= st_assoc_n || value < 0 || value >= st_open_n) return;
        char path[64];
        snprintf(path, sizeof(path), "HKCR\\%s", st_assoc_ext[k]);
        if (reg_set_sz(path, "", st_open_names[value]) != 0 || reg_flush_checked() != 0) st_say(0, "The change could not be saved.");
        else st_say(1, "%s files now open in %s.", st_assoc_ext[k], st_open_names[value]);
        return;
    }
    if (id >= SA_THEME0 && id < SA_THEME0 + ST_NTHEMES) { st_theme_apply(id - SA_THEME0); desktop_invalidate(); return; }
    if (id >= SA_WALL0 && id < SA_WALL0 + WP_COUNT) {
        int k = id - SA_WALL0;
        char pic[256];
        setting_get("wallpaper_picture", pic, sizeof(pic));
        if (k == WP_PICTURE && !pic[0]) { st_say(0, "Type a picture's path in Picture file below, or open it in Photos and choose Set as wallpaper."); return; }
        if (prefs_set("wallpaper", k == WP_PICTURE ? pic : wallpaper_style_name(k), msg, sizeof(msg)) != 0) st_say(0, "%s", msg);
        desktop_invalidate();
        return;
    }
    if (id >= SA_ACCENT0 && id < SA_ACCENT0 + 7) { prefs_set("accent", SV_ACCENT[id - SA_ACCENT0], msg, sizeof(msg)); desktop_invalidate(); return; }
    if (id >= SA_COLOR0 && id < SA_COLOR0 + 9) {
        if (prefs_set("wallpaper_color", COLOR_HEX[id - SA_COLOR0], msg, sizeof(msg)) != 0) st_say(0, "%s", msg);
        desktop_invalidate();
        return;
    }
    if (id >= SA_CF0 && id < SA_CF0 + 6) {
        prefs_set("color_filter_type", SV_CF[id - SA_CF0], msg, sizeof(msg));
        prefs_set("color_filter", "on", msg, sizeof(msg));
        desktop_invalidate();
        return;
    }
    if (id >= SA_STORAGE0 && id < SA_STORAGE0 + SC_COUNT) {
        int k = id - SA_STORAGE0;
        if (k == SC_APPS || k == SC_LINUX) st_go(SP_INSTALLED, 1);
        else if (k == SC_TEMP) {
            if (!confirmed) st_dialog(id, 0, ST_DLG_CONFIRM, "Clean up temporary files?",
                                      "Downloaded packages that are no longer needed, and temporary files a week old, are deleted.", "Clean up");
            else if (st_ss_start(1) != 0) st_say(0, "A clean-up is already running.");
            else st_say(1, "Cleaning up temporary files...");
        } else if (st_cats[k].path) file_explorer_open_location(st_cats[k].path);
        return;
    }
    if (id >= SA_DEB_DEL0 && id < SA_DEB_DEL0 + SG_APT_MAX) {
        int i = id - SA_DEB_DEL0;
        if (!st_apt || i >= st_apt_n || st_admin_only("remove software")) return;
        char name[64];
        snprintf(name, sizeof(name), "%s", st_apt[i].name);
        if (!confirmed) {
            snprintf(msg, sizeof(msg), "apt removes %s. Programs that need it are removed too. Progress shows in the Terminal.", name);
            st_dialog(id, value, ST_DLG_CONFIRM, "Uninstall this package?", msg, "Uninstall");
            return;
        }
        st_apt_job = apt_store_start("remove", name);
        if (!st_apt_job) st_say(0, "apt is busy with another job, or %s is not installed.", name);
        else { snprintf(st_apt_job_name, sizeof(st_apt_job_name), "%s", name); st_say(1, "Removing %s...", name); }
        return;
    }

    /* ---- one action each ---- */
    switch (id) {
    /* System */
    case SA_TROUBLESHOOT: case SA_NET_TEST: control_panel_show("Troubleshooting"); break;
    case SA_PRESENTATION:
        setting_set_int("presentation", value);
        st_say(1, value ? "Presentation mode: notifications stay quiet and the screen stays on." : "Presentation mode is off.");
        break;
    case SA_SOUND_TEST:
        if (setting_get_int("mute", 0)) st_say(0, "Sound is muted: turn Mute off to hear it.");
        else st_chime();
        break;
    case SA_SOUND_CARD:
        audio_set_enabled(value);
        setting_set_int("dev_audio_off", !value);
        break;
    case SA_DND_SCHED: setting_set_int("dnd_sched", value); settings_tick(); break;
    case SA_DND_FROM: setting_set_int("dnd_from", value); break;
    case SA_DND_TO: setting_set_int("dnd_to", value); break;
    case SA_NOTIFY_TEST:
        notification_show("Settings", "This is how notifications look. They also go to the notification centre.", NOTIF_INFO, 0);
        if (setting_get_int("dnd", 0)) st_say(1, "Sent. Do not disturb is on, so it went straight to the notification centre.");
        break;
    case SA_FOCUS_LEN: if (value >= 0 && value < 12) setting_set_int("focus_minutes", FOCUS_MIN[value]); break;
    case SA_FOCUS_START: st_focus_start(setting_get_int("focus_minutes", 30)); break;
    case SA_FOCUS_STOP: st_focus_stop(0); break;
    case SA_FOCUS_ADD5:
        if (st_focus.active) { st_focus.end += 5 * 6000; st_focus.minutes += 5; }
        break;
    case SA_FOCUS_DND: setting_set_int("focus_dnd", value); break;
    case SA_FOCUS_SOUND: setting_set_int("focus_sound", value); break;
    case SA_LOCK_NOW: desktop_lock(); break;
    case SA_SIGN_OUT: desktop_sign_out(); return;
    case SA_RESTART: case SA_SHUTDOWN:
        if (!confirmed) {
            st_dialog(id, 0, ST_DLG_CONFIRM, id == SA_RESTART ? "Restart now?" : "Shut down now?",
                      "Your files are saved first; apps that are open are closed.", id == SA_RESTART ? "Restart" : "Shut down");
            break;
        }
        if (id == SA_RESTART) desktop_system_restart(); else desktop_system_shutdown();
        return;
    case SA_EMPTY_TRASH: st_empty_trash(confirmed); break;
    case SA_CLEAN_TEMP:
        if (st_ss_start(1) != 0) st_say(0, "A clean-up is already running.");
        else st_say(1, "Cleaning up temporary files...");
        break;
    case SA_SCAN: st_scan.done = 0; st_scan_start(); break;
    case SA_SENSE_ON: setting_set_int("ss_on", value); break;
    case SA_SENSE_FREQ: setting_set_int("ss_freq", value); break;
    case SA_SENSE_TEMP: setting_set_int("ss_temp", value); break;
    case SA_SENSE_TRASH: if (value >= 0 && value < 5) setting_set_int("ss_trash_days", SS_DAYS[value]); break;
    case SA_SENSE_DL: if (value >= 0 && value < 5) setting_set_int("ss_dl_days", SS_DAYS[value]); break;
    case SA_SENSE_RUN:
        if (st_ss_start(0) != 0) st_say(0, "Storage Sense is already running.");
        break;
    case SA_OPEN_DISKS: st_open_app("Disks"); break;
    case SA_CLEAR_CLIP: clipboard_set("", 0); st_say(1, "The clipboard is empty."); break;
    case SA_HOST_NT: setting_set_int("host_nt", value); break;
    case SA_HOST_LINUX: setting_set_int("host_linux", value); break;
    case SA_OPEN_REGEDIT: st_open_app("Registry Editor"); break;
    case SA_OPEN_ENV: st_open_app("Environment Variables"); break;
    case SA_OPEN_TERMINAL: st_open_app("Terminal"); break;
    case SA_RESET1: case SA_RESET2: case SA_RESET3: {
        static const char *const what[3] = {
            "Settings, the AI's setup and the registry go back to their defaults. Accounts and files stay.",
            "Every account and its files, saved keys, logs and installed apps are deleted.",
            "Everything is deleted and the built-in Linux, Windows and Tor software is unpacked again.",
        };
        int k = id - SA_RESET1;
        if (st_admin_only("reset this PC")) break;
        if (!confirmed) {
            snprintf(msg, sizeof(msg), "%s This cannot be undone. The PC restarts at once.", what[k]);
            st_dialog(id, 0, st_any_admin_sign_in() ? ST_DLG_ADMIN : ST_DLG_ERASE, k ? "Reset this PC?" : "Reset settings?", msg, "Reset");
            break;
        }
        unsigned depth = k == 0 ? RESET_SETTINGS : k == 1 ? RESET_EVERYTHING : RESET_SOFTWARE;
        if (system_reset(depth, err, sizeof(err)) != 0) st_say(0, "%s", err);
        break;
    }
    case SA_DEVICE_NAME: case SA_PICTURE: case SA_NAME: case SA_PASSWORD: case SA_PIN: case SA_VOICE: case SA_USER_ADD:
    case SA_IP_ADDR: case SA_IP_MASK: case SA_IP_GW: case SA_DNS_ADDR: case SA_PX_ADDR: case SA_PX_BYPASS: case SA_APP_FILTER:
    case SA_ASSOC_ADD: case SA_SET_DATE: case SA_SET_TIME: case SA_TYPE_TEST: case SA_AI_NAME: case SA_AI_OMODEL:
    case SA_AI_OKEY: case SA_AI_LURL: case SA_AI_LMODEL: case SA_APT_ADD:
        st_edit_begin(id);
        break;
    case SA_COPY_SPECS: st_copy_specs(); break;

    /* Devices */
    case SA_BT_SCAN:
        if (host_bt_status(err, sizeof(err)) == 1) {
            if (host_bt_scan() != 0) st_say(0, "The host Bluetooth bridge is not connected.");
            else st_say(1, "Looking for nearby Bluetooth devices with the host adapter.");
        } else if (bt_scan() != 0) st_say(0, "The Bluetooth adapter is not ready yet.");
        else st_say(1, "Looking for Bluetooth devices for about 12 seconds.");
        break;
    case SA_OPEN_CAMERA: st_open_app("Camera"); break;
    case SA_OPEN_DEVMGR: st_open_app("Device Manager"); break;
    case SA_PRINT_TEST: st_print_test(); break;
    case SA_MOUSE_CP: control_panel_show("Mouse"); break;

    /* Network */
    case SA_RENEW: net_renew(); st_say(1, "Asking the network for an address..."); break;
    case SA_IP_MODE: sg.ip_static = value == 1; break;
    case SA_DNS_MODE: sg.dns_manual = value == 1; break;
    case SA_IP_SAVE:
        st_edit_leave();
        if (st_admin_only("change the network settings")) break;
        if (net_config_set(sg.ip_static, sg.ip, sg.mask, sg.gw, sg.dns_manual ? sg.dns : "", err, sizeof(err)) != 0) st_say(0, "%s", err);
        else { st_say(1, sg.ip_static ? "This PC now uses the fixed address." : "This PC gets its address from the network."); sg.net_loaded = 0; }
        break;
    case SA_PX_ON:
        if (!value) { sg.px_on = 0; st_px_apply(0); }
        else { sg.px_on = 1; st_say(1, "Type the proxy's address and port, then Save."); }
        break;
    case SA_PX_SAVE: st_edit_leave(); st_px_apply(sg.px_on); break;
    case SA_ADAPTER:
        if (st_admin_only("turn the network adapter on or off")) break;
        net_set_adapter_enabled(value);
        setting_set_int("dev_net_off", !value);
        st_say(1, value ? "The network adapter is on." : "The network adapter is off.");
        break;
    case SA_NET_RESET:
        if (st_admin_only("reset the network")) break;
        if (!confirmed) {
            st_dialog(id, 0, ST_DLG_CONFIRM, "Reset the network?",
                      "The address and DNS go back to automatic, the proxy is removed, airplane mode turns off and the adapter turns on.", "Reset now");
            break;
        }
        if (net_config_set(0, "", "", "", "", err, sizeof(err)) != 0) { st_say(0, "%s", err); break; }
        st_px_apply(0);
        prefs_set("airplane", "off", msg, sizeof(msg));
        net_set_adapter_enabled(1);
        setting_set_int("dev_net_off", 0);
        net_renew();
        sg.net_loaded = 0;
        sg.px_loaded = 0;
        st_say(1, "The network was reset. Getting an address...");
        break;
    case SA_COPY_NET: st_copy_net(); break;
    case SA_OPEN_FW: control_panel_show("Firewall"); break;
    case SA_FW_ON:
        if (st_admin_only("change the firewall")) break;
        fw_set_enabled(value);
        st_say(value, value ? "The firewall is on." : "The firewall is off: no rule is enforced.");
        break;
    case SA_FW_PING:
        if (st_admin_only("change the firewall")) break;
        fw_set_ping_allowed(value);
        break;

    /* Personalization */
    case SA_HC:
        if (theme_get_mode() == THEME_HIGH_CONTRAST) {
            int before = setting_get_int("theme_before_hc", THEME_DARK);
            prefs_set("theme", before == THEME_LIGHT ? "light" : "dark", msg, sizeof(msg));
        } else {
            setting_set_int("theme_before_hc", (int)theme_get_mode());
            prefs_set("theme", "high_contrast", msg, sizeof(msg));
        }
        break;
    case SA_FONTS: control_panel_show("Fonts"); break;
    case SA_OPEN_PHOTOS: st_open_app("Photos"); break;

    /* Apps */
    case SA_APP_SORT: sg.app_sort = value; st_apt_n = -1; break;
    case SA_APP_MORE: sg.app_shown = (sg.app_shown > 0 ? sg.app_shown : 25) + 50; break;
    case SA_APT_RELOAD: st_apt_n = -1; break;
    case SA_OPEN_STORE: st_open_app("Apps"); break;
    case SA_LAYERS_INSTALL:
        if (st_admin_only("install software")) break;
        if (layers_install() != 0) st_say(0, "The built-in software could not be unpacked.");
        else st_say(1, "Unpacking the built-in software...");
        break;
    case SA_WIN_INSTALL:
        if (st_admin_only("install software")) break;
        if (windows_install() != 0) st_say(0, "The Windows layer could not be installed (see the Terminal).");
        else st_say(1, "Installing...");
        break;
    case SA_TOR_INSTALL:
        if (st_admin_only("install programs")) break;
        if (torbrowser_install() != 0) st_say(0, "Tor Browser could not be installed (see the Terminal).");
        else st_say(1, "Installing Tor Browser...");
        break;
    case SA_TOR_OPEN: st_open_app("Tor Browser"); break;

    /* Accounts */
    case SA_PASSWORD_DEL: case SA_PIN_DEL: case SA_VOICE_DEL: {
        const char *what = id == SA_PASSWORD_DEL ? "password" : id == SA_PIN_DEL ? "PIN" : "spoken passphrase";
        if (!confirmed) {
            snprintf(msg, sizeof(msg), "You will no longer sign in with your %s.", what);
            st_dialog(id, 0, st_needs_verify(id) ? ST_DLG_SELF : ST_DLG_CONFIRM, "Remove it?", msg, "Remove");
            break;
        }
        if (id == SA_PASSWORD_DEL) account_set_password("");
        else if (id == SA_PIN_DEL) account_set_pin("", err, sizeof(err));
        else account_set_voice("", err, sizeof(err));
        st_say(1, "Your %s was removed.", what);
        break;
    }
    case SA_FH_ON: setting_set_int("fh_on", value); break;
    case SA_FH_FREQ: setting_set_int("fh_freq", value); break;
    case SA_FH_KEEP: setting_set_int("fh_keep", value); break;
    case SA_BACKUP_NOW:
        if (control_panel_backup_now(msg, sizeof(msg)) != 0) st_say(0, "%s", msg[0] ? msg : "The backup could not start.");
        else st_say(1, "%s", msg[0] ? msg : "Backing up...");
        break;
    case SA_BACKUP_MORE: control_panel_show("File History"); break;

    /* Time & language */
    case SA_TZ: {
        int32_t off;
        const char *nm = value >= 0 && value < control_panel_zone_count() ? control_panel_zone(value, &off) : NULL;
        if (!nm) break;
        sys_set_tz_offset(off);
        reg_flush_checked();
        st_say(1, "Time zone: %s", nm);
        break;
    }
    case SA_TIME_AUTO:
        sys_set_time_auto(value);
        if (value) net_time_sync_now();
        break;
    case SA_TIME_SYNC:
        if (net_time_sync_now() != 0) st_say(0, "The time server could not be asked (is this PC online?).");
        break;
    case SA_KEYMAP: control_panel_show("Keyboard"); break;
    case SA_HEAR_NARRATOR: {
        const char *line = "This is Narrator. Notifications are read aloud in this voice.";
        tts_speak(line, strlen(line));
        break;
    }
    case SA_SHORTCUT_CF: setting_set_int("cf_shortcut", value); break;

    /* Privacy & security */
    case SA_CHECK_DISK: control_panel_show("Security and Maintenance"); break;
    case SA_OPEN_SECURITY: st_open_app("Security"); break;
    case SA_LOCATION_TOGGLE:
        setting_set_int("location_enabled", value != 0);
        if (!value) host_location_clear();
        st_say(1, value ? "Location lookup is allowed. Find still runs only when you press the button." : "Location is off and the current result was cleared.");
        break;
    case SA_LOCATION_FIND:
        if (!setting_get_int("location_enabled", 0)) { st_say(0, "Turn on Allow location lookup first."); break; }
        if (host_location_request() != 0) st_say(0, "Location needs the online host bridge used by make run.");
        else st_say(1, "Finding an approximate area from the public IP...");
        break;
    case SA_LOCATION_COPY: {
        char place[144], lat[24], lon[24], share[400];
        if (!setting_get_int("location_enabled", 0) || host_location_get(place, sizeof(place), lat, sizeof(lat), lon, sizeof(lon)) != 0) {
            st_say(0, "Find a location first; no coordinates were copied.");
            break;
        }
        snprintf(share, sizeof(share), "Approximate location: %s\nCoordinates: %s, %s\nMap: https://maps.google.com/?q=%s,%s",
                 place, lat, lon, lat, lon);
        clipboard_set(share, strlen(share));
        st_say(1, "Location link and coordinates copied. Paste them into a message or document to share.");
        break;
    }

    /* The AI */
    case SA_AI_ON:
        prefs_set("ai_enabled", assistant_enabled() ? "off" : "on", msg, sizeof(msg));
        if (!assistant_has_name()) { st_say(0, "Give the AI a name first: type it in Name, then Save."); break; }
        st_say(1, assistant_enabled() ? "The AI is on." : "The AI is off. This PC runs on its own.");
        break;
    case SA_AI_VOICE: prefs_set("ai_voice", value ? "female" : "male", msg, sizeof(msg)); break;
    case SA_AI_PREVIEW: {
        char line[128];
        desktop_send_host_prefs();                              /* the host speaks with the chosen voice */
        if (assistant_has_name()) snprintf(line, sizeof(line), "Hello, I'm %s. This is how I will sound.", assistant_name());
        else snprintf(line, sizeof(line), "Hello. This is how I will sound.");
        tts_speak(line, strlen(line));
        break;
    }
    case SA_VOICE_VOL: snprintf(msg, sizeof(msg), "%d", value); prefs_set("voice_volume", msg, err, sizeof(err)); break;
    case SA_VOICE_IN: prefs_set("voice_input", setting_get_int("voice_input", 0) ? "off" : "on", msg, sizeof(msg)); break;
    case SA_AI_STARTUP: setting_set_int("startup_JARVIS", !setting_get_int("startup_JARVIS", 0)); break;
    case SA_AI_ASK: ai_tools_set_ask_first(!ai_tools_ask_first()); setting_set_int("ai_ask_first", ai_tools_ask_first()); break;
    case SA_AI_WEB: prefs_set("ai_web", setting_get_int("ai_web", 1) ? "off" : "on", msg, sizeof(msg)); break;
    case SA_AI_MEM: setting_set_int("ai_memory", !ai_memory_enabled()); break;
    case SA_AI_MEM_CLEAR:
        if (!confirmed) { st_dialog(id, 0, ST_DLG_CONFIRM, "Delete what the AI remembers?", "Everything it has remembered about you is deleted.", "Delete"); break; }
        ai_memory_forget(0, err, sizeof(err));
        st_say(1, "The AI's memory is empty.");
        break;
    case SA_AI_ACT_CLEAR:
        if (!confirmed) { st_dialog(id, 0, ST_DLG_CONFIRM, "Delete the record?", "The filed history of what the AI did is deleted.", "Delete"); break; }
        ai_history_clear();
        st_say(1, "The record was deleted.");
        break;
    case SA_AI_LOCAL: setting_set_int("ai_local", !setting_get_int("ai_local", 0)); ai_online_reload(); break;
    case SA_AI_ONLINE: prefs_set("ai_online", ai_online_enabled() ? "off" : "on", msg, sizeof(msg)); break;
    case SA_AI_PROVIDER: {
        if (value <= 0 || value > 2) { setting_set("ai_online_provider", ""); ai_online_reload(); desktop_send_host_prefs(); }
        else prefs_set("ai_online_provider", value == 2 ? "ollama" : "gemini", msg, sizeof(msg));
        break;
    }
    case SA_AI_OSPEECH: prefs_set("ai_online_speech", ai_online_speech_enabled() ? "off" : "on", msg, sizeof(msg)); break;
    case SA_CLEAR_HISTORY:
        ui_shell_clear_lines();
        ai_host_pref("forget");
        st_say(1, "The conversation was cleared.");
        break;

    /* Software & updates */
    case SA_APT_UPDATE: case SA_APT_UPGRADE: case SA_DPKG_CONFIGURE: {
        if (st_admin_only("update software")) break;
        char *upd[] = { "apt", "update", NULL }, *upg[] = { "apt", "upgrade", "-y", NULL }, *cfg[] = { "dpkg", "--configure", "-a", NULL };
        uint32_t pid = id == SA_APT_UPDATE ? dpkg_start(2, upd, "/kryzen/data") : id == SA_APT_UPGRADE ? dpkg_start(3, upg, "/kryzen/data")
                                           : dpkg_start(3, cfg, "/kryzen/data");
        if (pid) st_say(1, "Started: progress shows in the Terminal and in Tasks.");
        else st_say(0, "apt is busy with another job; try again when it finishes.");
        break;
    }
    case SA_DPKG_SLIM: dpkg_set_slim(!dpkg_slim()); break;
    case SA_APT_KEEP: apt_set_keep_debs(!apt_keep_debs()); break;
    default: break;
    }
    desktop_invalidate();
}

static void st_dialog_ok(void)
{
    int wait = auth_wait_seconds();
    switch (sg.dlg_mode) {
    case ST_DLG_SELF:
        if (wait) { snprintf(sg.dlg_err, sizeof(sg.dlg_err), "Too many tries: wait %d s.", wait); goto wrong; }
        if (!auth_check_typed(sg.dlg_buf)) { snprintf(sg.dlg_err, sizeof(sg.dlg_err), "That is not your PIN or password."); goto wrong; }
        sg.verified = 1;
        break;
    case ST_DLG_ADMIN:
        if (wait) { snprintf(sg.dlg_err, sizeof(sg.dlg_err), "Too many tries: wait %d s.", wait); goto wrong; }
        if (!auth_check_admin(sg.dlg_buf)) { snprintf(sg.dlg_err, sizeof(sg.dlg_err), "That is not an administrator's password or PIN."); goto wrong; }
        break;
    case ST_DLG_ERASE:
        if (strcmp(sg.dlg_buf, "ERASE")) { snprintf(sg.dlg_err, sizeof(sg.dlg_err), "Type ERASE in capital letters to go ahead."); goto wrong; }
        break;
    default: break;
    }
    {
        int action = sg.dlg_action, value = sg.dlg_value, mode = sg.dlg_mode;
        st_dialog_close();
        if (mode == ST_DLG_SELF && st_is_secret_field(action)) st_edit_begin(action);   /* now type the new one */
        else st_do(action, value, 1);
    }
    return;
wrong:
    memset(sg.dlg_buf, 0, sizeof(sg.dlg_buf));
    sg.dlg_len = 0;
    desktop_invalidate();
}

/* ==========================================================================
 * Events
 * ========================================================================== */
static int st_hit_at(int mx, int my)
{
    for (int i = sg.nhits - 1; i >= 0; i--) {           /* the last drawn is on top */
        const st_hit_t *t = &sg.hits[i];
        if (mx >= t->x && mx < t->x + t->w && my >= t->y && my < t->y + t->h) return i;
    }
    return -1;
}

static void st_slider_set(int mx)
{
    int v = sg.drag_lo + (sg.drag_w > 0 ? ((mx - sg.drag_x) * (sg.drag_hi - sg.drag_lo) + sg.drag_w / 2) / sg.drag_w : 0);
    sg.drag_val = v < sg.drag_lo ? sg.drag_lo : v > sg.drag_hi ? sg.drag_hi : v;
}

static void st_query_changed(void)
{
    sg.query[sg.qlen] = 0;
    sg.scroll = 0;
    st_search_run();
    desktop_invalidate();
}

static void st_click(int mx, int my)
{
    int hi = st_hit_at(mx, my);
    const st_hit_t *t = hi >= 0 ? &sg.hits[hi] : NULL;
    int kind = t ? t->kind : HK_NONE;

    if (sg.dlg_open) {
        if (kind == HK_DLG_OK) st_dialog_ok();
        else if (kind == HK_DLG_CANCEL) st_dialog_close();
        return;
    }
    if (sg.drop_id) {
        int id = sg.drop_id;
        sg.drop_id = 0;
        if (kind == HK_DROPITEM) st_do(id, t->b, 0);
        desktop_invalidate();
        return;
    }
    if (kind != HK_SEARCH && kind != HK_SEARCH_CLEAR) sg.search_focus = 0;
    if (kind != HK_FIELD && kind != HK_SAVE) st_edit_leave();

    switch (kind) {
    case HK_NAV: st_go(t->a, 1); break;
    case HK_BACK: st_back(); break;
    case HK_USER: st_go(SP_YOURINFO, 1); break;
    case HK_SEARCH: st_edit_leave(); sg.search_focus = 1; break;
    case HK_SEARCH_CLEAR: sg.qlen = 0; sg.query[0] = 0; sg.nres = 0; sg.search_focus = 1; break;
    case HK_ACT: st_do(t->a, t->b, 0); break;
    case HK_COMBO: {
        const st_row_t *r = st_row_by_id(t->a);
        sg.drop_id = t->a;
        sg.drop_scroll = r && r->value > 4 ? r->value - 4 : 0;
        break;
    }
    case HK_SLIDER: {
        const st_row_t *r = t->b >= 0 && t->b < st_nrows ? &st_rows[t->b] : NULL;
        if (!r || r->id != t->a) break;
        sg.drag_id = t->a;
        sg.drag_x = t->x + 12;
        sg.drag_w = t->w - 24;
        sg.drag_lo = r->lo;
        sg.drag_hi = r->hi;
        st_slider_set(mx);
        break;
    }
    case HK_FIELD:
        if (sg.edit_id != t->a) { st_edit_leave(); st_edit_begin(t->a); }
        break;
    case HK_SAVE:
        if (t->a == SA_TYPE_TEST) { st_edit_clear(); st_edit_begin(SA_TYPE_TEST); break; }
        if (sg.edit_id == t->a) st_edit_enter();
        else { st_edit_leave(); st_edit_begin(t->a); }
        break;
    case HK_SCROLLBAR: {
        int max_scroll = sg.content_h - t->b;
        if (max_scroll > 0 && t->b > 0) sg.scroll = (my - t->a) * max_scroll / t->b;
        break;
    }
    case HK_MSG_CLOSE: sg.message[0] = 0; break;
    default: break;
    }
    desktop_invalidate();
}

static int st_ieq(const char *a, const char *b)
{
    for (; *a && *b; a++, b++) {
        char x = (*a >= 'A' && *a <= 'Z') ? (char)(*a + 32) : *a, y = (*b >= 'A' && *b <= 'Z') ? (char)(*b + 32) : *b;
        if (x != y) return 0;
    }
    return *a == *b;
}

static void st_key(int key, int mods, int ch, int is_text)
{
    int ctrl = mods & KMOD_CTRL, alt = mods & KMOD_ALT, shift = mods & KMOD_SHIFT;

    if (sg.dlg_open) {
        if (is_text) {
            if (ch >= 32 && ch < 127 && sg.dlg_len < (int)sizeof(sg.dlg_buf) - 1 && sg.dlg_mode != ST_DLG_CONFIRM) {
                sg.dlg_buf[sg.dlg_len++] = (char)ch;
                sg.dlg_buf[sg.dlg_len] = 0;
            }
        } else if (key == WM_KEY_BACKSPACE && sg.dlg_len) sg.dlg_buf[--sg.dlg_len] = 0;
        else if (key == WM_KEY_ENTER) st_dialog_ok();
        else if (key == WM_KEY_ESC) st_dialog_close();
        desktop_invalidate();
        return;
    }
    if (sg.drop_id) {
        if (is_text) return;
        const st_row_t *r = st_row_by_id(sg.drop_id);
        if (key == WM_KEY_ESC || !r) sg.drop_id = 0;
        else if (key == WM_KEY_UP || key == WM_KEY_DOWN) {             /* moves the choice, as a closed list would */
            int v = r->value + (key == WM_KEY_UP ? -1 : 1);
            if (v >= 0 && v < r->nopts) { int id = sg.drop_id; st_do(id, v, 0); sg.drop_id = id; sg.drop_scroll = v > 4 ? v - 4 : 0; }
        } else if (key == WM_KEY_ENTER) sg.drop_id = 0;
        desktop_invalidate();
        return;
    }
    if (sg.edit_id) {
        if (is_text) {
            if (ch >= 32 && ch < 127 && sg.edit_len < (int)sizeof(sg.edit) - 2) {
                sg.edit[sg.edit_len++] = (char)ch;
                sg.edit[sg.edit_len] = 0;
                if (sg.edit_id == SA_APP_FILTER) { snprintf(sg.app_filter, sizeof(sg.app_filter), "%s", sg.edit); sg.app_shown = 25; }
            }
        } else if (key == WM_KEY_BACKSPACE && sg.edit_len) {
            sg.edit[--sg.edit_len] = 0;
            if (sg.edit_id == SA_APP_FILTER) snprintf(sg.app_filter, sizeof(sg.app_filter), "%s", sg.edit);
        } else if (key == WM_KEY_ENTER) st_edit_enter();
        else if (key == WM_KEY_ESC) st_edit_clear();
        else if (key == WM_KEY_TAB) st_edit_next(shift);
        desktop_invalidate();
        return;
    }
    if (sg.search_focus) {
        if (is_text) {
            if (ch >= 32 && ch < 127 && sg.qlen < (int)sizeof(sg.query) - 1) { sg.query[sg.qlen++] = (char)ch; st_query_changed(); }
            return;
        }
        if (key == WM_KEY_BACKSPACE) { if (sg.qlen) { sg.qlen--; st_query_changed(); } return; }
        if (key == WM_KEY_ENTER) { if (sg.nres) st_do(SA_RESULT0, 0, 0); return; }
        if (key == WM_KEY_ESC) { sg.qlen = 0; sg.query[0] = 0; sg.nres = 0; sg.search_focus = 0; desktop_invalidate(); return; }
    }
    if (is_text) return;

    if (ctrl && (key == 'f' || key == 'F')) { sg.search_focus = 1; desktop_invalidate(); return; }
    if ((alt && key == WM_KEY_LEFT) || key == WM_KEY_BACKSPACE) { st_back(); return; }
    if (ctrl && (key == WM_KEY_UP || key == WM_KEY_DOWN)) {             /* the previous / next category */
        int cat = st_category(sg.page), i = 0;
        while (i < ST_NNAV && st_nav[i] != cat) i++;
        i = (i + (key == WM_KEY_UP ? -1 : 1) + ST_NNAV) % ST_NNAV;
        st_go(st_nav[i], 1);
        return;
    }
    int page = sg.view_h > 100 ? sg.view_h - 60 : 40;
    if (key == WM_KEY_DOWN) sg.scroll += 40;
    else if (key == WM_KEY_UP) sg.scroll -= 40;
    else if (key == WM_KEY_PGDN) sg.scroll += page;
    else if (key == WM_KEY_PGUP) sg.scroll -= page;
    else if (key == WM_KEY_HOME) sg.scroll = 0;
    else if (key == WM_KEY_END) sg.scroll = sg.content_h;
    else return;
    if (sg.scroll < 0) sg.scroll = 0;
    desktop_invalidate();
}

void settings_event_callback(wm_window_t *win, wm_input_event_t *ev)
{
    settings_bind_window(win);
    int x, y, w, h;
    wm_get_client(win, &x, &y, &w, &h);
    st_build();                                         /* the rows of what is shown */

    switch (ev->type) {
    case IE_MOUSE_MOVE: {
        sg.mx = x + ev->data.mouse.x;
        sg.my = y + ev->data.mouse.y;
        if (sg.drag_id) { st_slider_set(sg.mx); desktop_invalidate(); break; }
        int hi = st_hit_at(sg.mx, sg.my);                  /* redrawn only when what is under the pointer changes */
        if (hi != sg.hover_hit) { sg.hover_hit = hi; desktop_invalidate(); }
        break;
    }
    case IE_MOUSE_DOWN:
        sg.mx = x + ev->data.mouse.x;
        sg.my = y + ev->data.mouse.y;
        if (ev->data.mouse.button == 1) st_click(sg.mx, sg.my);
        break;
    case IE_MOUSE_UP:
        if (sg.drag_id) {
            int id = sg.drag_id, v = sg.drag_val;
            sg.drag_id = 0;
            st_do(id, v, 0);
        }
        break;
    case IE_MOUSE_WHEEL: {
        int d = ev->data.mouse.button;
        if (sg.dlg_open) break;
        if (sg.drop_id) sg.drop_scroll -= d;
        else if (sg.mx < x + st_nav_w(w)) sg.nav_scroll -= d * 34;
        else {
            sg.scroll -= d * 48;
            if (sg.scroll > sg.content_h - sg.view_h) sg.scroll = sg.content_h - sg.view_h;
            if (sg.scroll < 0) sg.scroll = 0;
        }
        sg.hover_hit = -2;
        desktop_invalidate();
        break;
    }
    case IE_KEY_DOWN:
        st_key((int)ev->data.keyboard.key, ev->data.keyboard.mods, 0, 0);
        break;
    case IE_TEXT_INPUT:
        st_key(0, 0, (unsigned char)ev->data.text.ch, 1);
        break;
    default: break;
    }
}

/* ==========================================================================
 * Running with the window closed: focus sessions, the do-not-disturb
 * schedule, Storage Sense, package removals (called every half second)
 * ========================================================================== */
static void st_dnd_schedule(void)
{
    char m[64];
    int by = setting_get_int("dnd_by_sched", 0);        /* 1: the schedule turned it on; 2: it was on already */
    if (!setting_get_int("dnd_sched", 0)) {
        if (by) {
            setting_set_int("dnd_by_sched", 0);
            if (by == 1 && setting_get_int("dnd", 0)) prefs_set("dnd", "off", m, sizeof(m));
        }
        return;
    }
    sys_time_t t;
    sys_get_time(&t);
    int from = setting_get_int("dnd_from", 22), to = setting_get_int("dnd_to", 7), hr = t.hour;
    int inside = from == to ? 0 : from < to ? (hr >= from && hr < to) : (hr >= from || hr < to);
    if (inside && !by) {
        int was = setting_get_int("dnd", 0);
        if (!was) prefs_set("dnd", "on", m, sizeof(m));
        setting_set_int("dnd_by_sched", was ? 2 : 1);
    } else if (!inside && by) {
        if (by == 1 && setting_get_int("dnd", 0)) prefs_set("dnd", "off", m, sizeof(m));
        setting_set_int("dnd_by_sched", 0);
    }
}

static void st_sense_schedule(void)
{
    if (!setting_get_int("ss_on", 0) || st_ss.running) return;
    int64_t now = sys_unix_time(), last = setting_get_int("ss_last", 0);
    int freq = setting_get_int("ss_freq", 0);
    if (freq == 0) {                                    /* when the disk is low on space, at most hourly */
        drive_info_t dr[8];
        if (storage_list(dr, 8) < 1 || !dr[0].total || dr[0].free * 10 >= dr[0].total || now - last < 3600) return;
    } else {
        static const int64_t every[4] = { 0, 86400, 7 * 86400, 30 * 86400 };
        if (now - last < every[freq & 3]) return;
    }
    st_ss_start(0);
}

void settings_tick(void)
{
    static uint64_t last_min, last_sched;
    uint64_t now = g_kstate.uptime_ticks;
    char m[220];

    if (st_focus.active && now >= st_focus.end) st_focus_stop(1);
    if (ui_shell_is_desktop()) {                        /* someone is signed in: their settings */
        if (now - last_sched >= 500 || !last_sched) { last_sched = now; st_dnd_schedule(); }
        if (now - last_min >= 6000) { last_min = now; st_sense_schedule(); }
    }

    if (st_own.done) {                                  /* the package behind a Linux app was looked for */
        st_own.done = 0;
        if (st_own.found && st_own.remove) {
            st_apt_job = apt_store_start("remove", st_own.pkg);
            if (st_apt_job) {
                snprintf(st_apt_job_name, sizeof(st_apt_job_name), "%s", st_own.pkg);
                snprintf(m, sizeof(m), "Removing %s, the package that installed %s. Progress shows in the Terminal.", st_own.pkg, st_own.name);
                notification_show("Settings", m, NOTIF_INFO, 0);
            } else notification_show("Settings", "apt is busy with another job; try again when it finishes.", NOTIF_WARNING, 0);
        } else if (!st_own.found) {
            snprintf(m, sizeof(m), "No Debian package installed %s, so apt cannot remove it.", st_own.name);
            notification_show("Settings", m, NOTIF_WARNING, 0);
        }
        desktop_invalidate();
    }
    if (st_apt_job) {
        int s = apt_store_job_state(st_apt_job);
        if (s != 0) {
            snprintf(m, sizeof(m), s == 1 ? "%s was uninstalled." : "%s could not be removed (see the Terminal).", st_apt_job_name);
            notification_show("Settings", m, s == 1 ? NOTIF_INFO : NOTIF_WARNING, 0);
            st_apt_job = 0;
            st_apt_n = -1;
            desktop_invalidate();
        }
    }
}

/* Win+Ctrl+C: 1 when it was used */
int settings_color_filter_toggle(void)
{
    char m[120];
    if (!setting_get_int("cf_shortcut", 1)) return 0;
    prefs_set("color_filter", setting_get_int("color_filter", 0) ? "off" : "on", m, sizeof(m));
    desktop_invalidate();
    return 1;
}

/* ==========================================================================
 * Opening Settings
 * ========================================================================== */
static int st_bring_up(void)
{
    int app = desktop_app_find("Settings");
    wm_window_t *win = desktop_app_launch_new(app);
    if (!win || !win->user_data) return 0;
    settings_bind_window(win);
    wm_set_focused(win);
    return 1;
}

/* A page by its name, or part of it: "display", "network", "personalization",
 * "wallpaper" ... Anything else is searched for. */
void settings_show_page(const char *name)
{
    static const struct { const char *alias; int page; } al[] = {
        { "resolution", SP_DISPLAY }, { "screen", SP_DISPLAY }, { "brightness", SP_DISPLAY }, { "night light", SP_DISPLAY },
        { "apt", SP_UPDATE }, { "repositories", SP_UPDATE }, { "sources", SP_UPDATE }, { "dpkg", SP_UPDATE }, { "update", SP_UPDATE },
        { "updates", SP_UPDATE }, { "assistant", SP_AI }, { "wallpaper", SP_BACKGROUND }, { "personalisation", SP_PERSONAL },
        { "personalize", SP_PERSONAL }, { "wifi", SP_NETWORK }, { "wi-fi", SP_NETWORK }, { "internet", SP_NETWORK },
        { "shortcuts", SP_ACCKEYS }, { "keyboard shortcuts", SP_ACCKEYS }, { "time zone", SP_DATETIME }, { "timezone", SP_DATETIME },
        { "clock", SP_DATETIME }, { "language", SP_REGION }, { "region", SP_REGION }, { "users", SP_USERS }, { "password", SP_SIGNIN },
        { "pin", SP_SIGNIN }, { "colours", SP_COLORS }, { "dark mode", SP_COLORS }, { "light mode", SP_COLORS }, { "accent", SP_COLORS },
        { "colour filters", SP_FILTERS }, { "high contrast", SP_CONTRAST }, { "notification", SP_NOTIFY }, { "dnd", SP_NOTIFY },
        { "do not disturb", SP_NOTIFY }, { "disk", SP_STORAGE }, { "uninstall", SP_INSTALLED }, { "programs", SP_INSTALLED },
        { "file types", SP_DEFAULTS }, { "volume", SP_SOUND }, { "audio", SP_SOUND }, { "lock", SP_POWER }, { "sleep", SP_POWER },
        { "keyboard layout", SP_TYPING }, { "key repeat", SP_TYPING }, { "snap", SP_MULTITASK }, { "reset", SP_RECOVERY },
    };
    if (!name || !st_bring_up()) return;
    int page = -1;
    if (!name[0] || st_ieq(name, "settings")) page = SP_HOME;
    for (size_t i = 0; page < 0 && i < sizeof(al) / sizeof(al[0]); i++) if (st_ieq(name, al[i].alias)) page = al[i].page;
    if (page < 0 && st_ieq(name, assistant_name())) page = SP_AI;
    for (int p = 0; page < 0 && p < SP_COUNT; p++) if (st_ieq(name, st_pages[p].key) || st_ieq(name, st_pages[p].title)) page = p;
    for (int p = 0; page < 0 && p < SP_COUNT; p++) if (st_lower_has(st_pages[p].title, name)) page = p;
    for (int p = 1; page < 0 && p < SP_COUNT; p++) if (st_lower_has(st_pages[p].words, name)) page = p;
    if (page >= 0) { st_go(page, 1); return; }
    st_go(SP_HOME, 1);                                  /* nothing called that: search for it */
    snprintf(sg.query, sizeof(sg.query), "%s", name);
    sg.qlen = (int)strlen(sg.query);
    sg.search_focus = 1;
    st_search_run();
    desktop_invalidate();
}

void settings_show_shortcuts(void)
{
    if (!st_bring_up()) return;
    st_go(SP_ACCKEYS, 1);
    if (shortcut_count() > 0) snprintf(sg.seek, sizeof(sg.seek), "Keyboard shortcuts: %s", shortcut_get(0)->group);
}

void settings_show_assistant(void)
{
    if (!st_bring_up()) return;
    st_go(SP_AI, 1);
}

wm_window_t *settings_app_open(int x, int y, int w, int h)
{
    settings_state_t *state = settings_slot_alloc();
    if (!state) return NULL;
    memset(state, 0, sizeof(*state));
    sg_current = state;
    state->page = SP_HOME;
    state->app_shown = 25;
    state->hover_hit = -1;
    wm_window_t *win = wm_create_window("Settings", x, y, w, h, WS_DEFAULT, settings_draw_callback, settings_event_callback);
    if (!win) return NULL;
    win->icon = ICON_GEAR;
    win->min_w = 760;
    win->min_h = 420;
    state->window = win;
    win->user_data = state;
    return win;
}
