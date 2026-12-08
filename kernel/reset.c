/*
 * JARVIS AI OS — reset this PC (kernel/reset.c)
 *
 * Puts the machine back to how it left the factory, in three depths:
 *
 *   RESET_SETTINGS   settings, the AI's setup and the registry go back to
 *                    their defaults. Accounts and files are kept.
 *   RESET_EVERYTHING the above, plus every account, every account's files,
 *                    saved API keys, logs and installed Kryzen apps. The PC
 *                    restarts into first-run setup, as if it were new.
 *   RESET_SOFTWARE   on top of that, the Debian/Wine/Tor software that was
 *                    unpacked at first install. Only useful when that
 *                    software is broken: it is part of the installation
 *                    media, so the next boot unpacks it again (offline),
 *                    which takes a while.
 *
 * The caller is responsible for asking the owner first and for checking an
 * administrator's password (the shell's `reset` command does both). Nothing
 * here asks anything: by the time it runs, the decision is made.
 *
 * Everything is deleted and then the machine restarts straight away. It must
 * not go back to the desktop in between: half the state would be gone while
 * processes still held the other half, and the first thing a normal restart
 * does is write the registry back out (reg_flush), which would recreate the
 * file this just removed.
 */
#include "kernel.h"
#include <string.h>
#include <stdio.h>

void sys_reboot(void);              /* desktop/sysutil.c (declared in desktop/ui.h) */

/* State that belongs to the machine's setup rather than to the owner. */
static const char *const SETTINGS_PATHS[] = {
    "/kryzen/system/registry.reg",      /* every setting, including the AI's */
    "/kryzen/system/prefs.conf",
    "/kryzen/system/shortcuts.conf",
};

/* The owner's own things. */
static const char *const OWNER_PATHS[] = {
    "/kryzen/users",                    /* every account's home folder */
    "/kryzen/system/users.conf",        /* the accounts themselves */
    "/kryzen/system/account.conf",      /* the older single-owner file */
    "/kryzen/system/machine.key",       /* so old secrets files cannot be read */
    "/kryzen/logs",
    "/kryzen/trash",
    "/kryzen/screenshots",
    "/kryzen/data",
    "/kryzen/desktop",
    "/kryzen/apps",                     /* installed Kryzen apps */
};

/* The built-in Linux/Windows software, unpacked at first install. */
static const char *const SOFTWARE_PATHS[] = {
    "/kryzen/linux",
    "/opt/windows",
};

static int wipe(const char *const *paths, size_t n, const char *what)
{
    int gone = 0;
    for (size_t i = 0; i < n; i++) {
        if (vfs_size(paths[i]) < 0 && !vfs_is_dir(paths[i])) continue;   /* not there */
        if (vfs_delete(paths[i]) == 0) { gone++; terminal_printf("[RESET] removed %s\n", paths[i]); }
        else terminal_printf("[RESET] could NOT remove %s\n", paths[i]);
    }
    terminal_printf("[RESET] %s: %d item(s) removed\n", what, gone);
    return gone;
}

/* Every account's saved API keys (kernel/secrets.c writes one file per uid).
 * The machine key goes too, in OWNER_PATHS, so any copy left elsewhere is
 * undecryptable; this clears the files themselves as well. */
static void wipe_secrets(void)
{
    char path[64];
    int gone = 0;
    for (int uid = 0; uid < 64; uid++) {
        snprintf(path, sizeof(path), "/kryzen/system/secrets-%d", uid);
        if (vfs_size(path) < 0) continue;
        if (vfs_delete(path) == 0) gone++;
    }
    terminal_printf("[RESET] saved API keys: %d file(s) removed\n", gone);
}

int system_reset(unsigned depth, char *err, size_t errn)
{
    if (depth != RESET_SETTINGS && depth != RESET_EVERYTHING && depth != RESET_SOFTWARE) {
        snprintf(err, errn, "unknown reset depth");
        return -1;
    }

    /* System view: the owner's session view hides other accounts' folders,
     * and a reset has to reach all of them. */
    vfs_set_session(NULL, 1);

    terminal_puts("[RESET] Resetting this PC\n");
    wipe(SETTINGS_PATHS, sizeof(SETTINGS_PATHS) / sizeof(SETTINGS_PATHS[0]), "settings");

    if (depth >= RESET_EVERYTHING) {
        wipe_secrets();
        wipe(OWNER_PATHS, sizeof(OWNER_PATHS) / sizeof(OWNER_PATHS[0]), "accounts and files");
    }
    if (depth >= RESET_SOFTWARE) {
        wipe(SOFTWARE_PATHS, sizeof(SOFTWARE_PATHS) / sizeof(SOFTWARE_PATHS[0]),
             "installed Linux and Windows software");
        terminal_puts("[RESET] the built-in software will be unpacked again at the next boot\n");
    }

    terminal_puts("[RESET] Done. Restarting.\n");
    diskfs_sync();              /* the deletions reach the disk */
    sys_reboot();               /* NOT desktop_system_restart(): that writes the registry back */
    return 0;                   /* not reached */
}
