/*
 * =============================================================================
 * Kryzen OS — Keyboard shortcuts (desktop/shortcuts.c)
 * Language: C17
 *
 * The list of every keyboard shortcut, for people: Settings > Accessibility
 * > Keyboard shortcuts, the Terminal command `shortcuts`, and Win+/ show it.
 * The keys themselves are handled where they act: the global ones in
 * desktop_shortcut() (desktop_init.c) and wm_handle_key() (wm/wm.c), the rest
 * in each app. Keep this list in step with them.
 *
 * Part of the desktop unity build (included by desktop_init.c).
 * =============================================================================
 */

typedef struct {
    const char *group;          /* "Desktop", "Windows", an app name ...  */
    const char *keys;
    const char *what;
} shortcut_t;

static const shortcut_t g_shortcuts[] = {
    /* ---- anywhere on the desktop ---- */
    { "Desktop", "Win  or  Ctrl+Esc",   "Start menu" },
    { "Desktop", "Win+S",               "Search apps" },
    { "Desktop", "Win+D  /  Win+M",     "Show the desktop (minimise everything)" },
    { "Desktop", "Win+1 ... Win+9",     "Open the 1st ... 9th app on the taskbar" },
    { "Desktop", "Win+A",               "Quick settings" },
    { "Desktop", "Win+N",               "Calendar and notifications" },
    { "Desktop", "Win+Ctrl+C",          "Colour filter on / off (Settings > Accessibility)" },
    { "Desktop", "Win+L",               "Lock the PC" },
    { "Desktop", "Win+Shift+S / PrtSc", "Screenshot (saved to Pictures)" },
    { "Desktop", "Win+/",               "This list of shortcuts" },
    /* ---- opening apps ---- */
    { "Open apps", "Win+E",             "Files" },
    { "Open apps", "Win+T  /  Ctrl+Alt+T", "Terminal" },
    { "Open apps", "Win+B",             "Tor Browser" },
    { "Open apps", "Win+W",             "Notepad" },
    { "Open apps", "Win+I",             "Settings" },
    { "Open apps", "Win+C",             "Calculator" },
    { "Open apps", "Win+P",             "Photos" },
    { "Open apps", "Win+K",             "Clock" },
    { "Open apps", "Ctrl+Shift+Esc",    "Tasks (processes)" },
    { "Open apps", "Win+O",             "Apps (install software)" },
    { "Open apps", "Win+U",             "Disks" },
    { "Open apps", "Win+X",             "Device Manager" },
    { "Open apps", "Win+H",             "Security" },
    { "Open apps", "Win+G",             "Registry Editor" },
    { "Open apps", "Win+R",             "Run" },
    { "Open apps", "Win+J",             "The AI (or its setup, when the AI is off)" },
    /* ---- windows ---- */
    { "Windows", "Alt+Tab",             "Next window" },
    { "Windows", "Alt+F4",              "Close the window" },
    { "Windows", "Win+Left / Win+Right","Snap to the left / right half" },
    { "Windows", "Win+Up / Win+Down",   "Maximise / restore or minimise" },
    /* ---- apps ---- */
    { "Files", "Ctrl+C / Ctrl+X / Ctrl+V", "Copy / cut / paste" },
    { "Files", "Delete",                "Move to the Recycle Bin" },
    { "Files", "F2",                    "Rename" },
    { "Files", "Ctrl+Shift+N",          "New folder" },
    { "Files", "Ctrl+F",                "Search this folder" },
    { "Files", "Ctrl+L  /  Alt+D",      "Type a path" },
    { "Files", "F5  /  Ctrl+R",         "Refresh" },
    { "Files", "Alt+Left / Alt+Right / Alt+Up", "Back / forward / up a folder" },
    { "Files", "Enter  /  Backspace",   "Open / back" },
    { "Notepad", "Ctrl+N / Ctrl+O / Ctrl+S", "New window / open in new window / save" },
    { "Notepad", "Ctrl+Z / Ctrl+Y",     "Undo / redo" },
    { "Notepad", "Ctrl+A / C / X / V",  "Select all / copy / cut / paste" },
    { "Notepad", "Ctrl+F / Ctrl+H / Ctrl+G", "Find / replace / go to line" },
    { "Terminal", "Ctrl+C",             "Stop the running program" },
    { "Terminal", "Ctrl+Shift+C / Ctrl+V", "Copy / paste" },
    { "Terminal", "Ctrl+L",             "Clear the screen" },
    { "Terminal", "Ctrl+A / Ctrl+E",    "Start / end of the line" },
    { "Terminal", "Ctrl+U / Ctrl+K / Ctrl+W", "Delete before / after the cursor / a word" },
    { "Terminal", "Up / Down",          "Command history" },
    { "Terminal", "Tab",                "Complete a name" },
    { "Terminal", "Ctrl+J",             "Shell <-> ask the AI (when it is on)" },
    { "Tasks", "Up / Down",             "Choose a process" },
    { "Tasks", "Delete",                "End the process" },
    { "Tasks", "Space",                 "Pause / resume the process" },
    { "Tasks", "Ctrl+Tab  /  1 2 3",    "Next tab / a tab by number" },
    { "Settings", "Ctrl+Up / Ctrl+Down","Previous / next page" },
    { "Settings", "Up / Down / PgUp / PgDn", "Scroll" },
    { "Photos", "Left / Right",         "Previous / next picture" },
    { "Photos", "+ / - / 0",            "Zoom in / out / fit" },
    { "Photos", "R  /  Delete",         "Rotate / move to the Recycle Bin" },
    { "Calculator", "0-9 . + - * / % Enter", "Type a sum; Esc or C clears" },
    { "Security", "L",                  "Lock now" },
};
#define SHORTCUT_COUNT ((int)(sizeof(g_shortcuts) / sizeof(g_shortcuts[0])))

int shortcut_count(void) { return SHORTCUT_COUNT; }

const shortcut_t *shortcut_get(int i)
{
    return i >= 0 && i < SHORTCUT_COUNT ? &g_shortcuts[i] : NULL;
}
