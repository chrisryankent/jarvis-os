/*
 * =============================================================================
 * Kryzen OS — Theme Manager (desktop/theme.c)
 * Language: C17
 *
 * One palette per mode. Everything on screen reads its colours through
 * theme_color(), so switching mode restyles the whole desktop: windows,
 * taskbar, Start menu, apps and wallpaper.
 * =============================================================================
 */

#include "../kernel/kernel.h"
#include "ui.h"

static const uint32_t g_palettes[3][TC_COUNT] = {
    [THEME_DARK] = {
        [TC_ACCENT]         = 0x008B78FF,
        [TC_ACCENT_TEXT]    = 0x00FFFFFF,
        [TC_WINDOW]         = 0x00151524,
        [TC_SURFACE]        = 0x00201F32,
        [TC_HOVER]          = 0x00312F4B,
        [TC_TEXT]           = 0x00F2F2F2,
        [TC_TEXT_DIM]       = 0x00A5A5A5,
        [TC_BORDER]         = 0x00413D61,
        [TC_TITLE_ACTIVE]   = 0x001B1A2B,
        [TC_TITLE_INACTIVE] = 0x00151524,
        [TC_TITLE_TEXT]     = 0x00F2F2F2,
        [TC_TASKBAR]        = 0x0017152A,
        [TC_MENU]           = 0x001D1B31,
        [TC_WALL_TOP]       = 0x00150D55,
        [TC_WALL_BOTTOM]    = 0x00200A55,
        [TC_INPUT]          = 0x0019182A,
        [TC_OK]             = 0x003CCB92,
        [TC_WARN]           = 0x00F2B84B,
        [TC_DANGER]         = 0x00F06B83,
    },
    [THEME_LIGHT] = {
        [TC_ACCENT]         = 0x000078D4,
        [TC_ACCENT_TEXT]    = 0x00FFFFFF,
        [TC_WINDOW]         = 0x00F3F3F3,
        [TC_SURFACE]        = 0x00FFFFFF,
        [TC_HOVER]          = 0x00E5F1FB,
        [TC_TEXT]           = 0x001C1C1C,
        [TC_TEXT_DIM]       = 0x00616161,
        [TC_BORDER]         = 0x00D6D6D6,
        [TC_TITLE_ACTIVE]   = 0x00FFFFFF,
        [TC_TITLE_INACTIVE] = 0x00F3F3F3,
        [TC_TITLE_TEXT]     = 0x001C1C1C,
        [TC_TASKBAR]        = 0x00E8EDF3,
        [TC_MENU]           = 0x00FFFFFF,
        [TC_WALL_TOP]       = 0x00DDEEFF,
        [TC_WALL_BOTTOM]    = 0x00B9DBF8,
        [TC_INPUT]          = 0x00FFFFFF,
        [TC_OK]             = 0x00107C10,
        [TC_WARN]           = 0x009D5D00,
        [TC_DANGER]         = 0x00C42B1C,
    },
    [THEME_HIGH_CONTRAST] = {
        [TC_ACCENT]         = 0x00FFFF00,
        [TC_ACCENT_TEXT]    = 0x00000000,
        [TC_WINDOW]         = 0x00000000,
        [TC_SURFACE]        = 0x00000000,
        [TC_HOVER]          = 0x00303030,
        [TC_TEXT]           = 0x00FFFFFF,
        [TC_TEXT_DIM]       = 0x00FFFF00,
        [TC_BORDER]         = 0x00FFFFFF,
        [TC_TITLE_ACTIVE]   = 0x00000000,
        [TC_TITLE_INACTIVE] = 0x00000000,
        [TC_TITLE_TEXT]     = 0x00FFFFFF,
        [TC_TASKBAR]        = 0x00000000,
        [TC_MENU]           = 0x00000000,
        [TC_WALL_TOP]       = 0x00000000,
        [TC_WALL_BOTTOM]    = 0x00000000,
        [TC_INPUT]          = 0x00000000,
        [TC_OK]             = 0x0000FF00,
        [TC_WARN]           = 0x00FFFF00,
        [TC_DANGER]         = 0x00FF4040,
    },
};

static theme_mode_t g_theme_mode = THEME_LIGHT;

/* desktop/desktop.c: the wallpaper is cached, so it must be rebuilt. */
void desktop_wallpaper_invalidate(void);

void theme_init(void)
{
    g_theme_mode = THEME_LIGHT;
}

void theme_set_mode(theme_mode_t mode)
{
    if (mode > THEME_HIGH_CONTRAST || mode == g_theme_mode)
        return;
    g_theme_mode = mode;
    desktop_wallpaper_invalidate();
    desktop_invalidate();
}

theme_mode_t theme_get_mode(void)
{
    return g_theme_mode;
}

const char *theme_get_name(void)
{
    static const char *const names[3] = { "Dark", "Light", "High Contrast" };
    return names[g_theme_mode];
}

/* Accent colour and wallpaper chosen in Settings > Personalization
 * (index 0 = the theme's own). High contrast keeps its fixed colours. */
static const uint32_t g_accents[] = { 0, 0x000078D4, 0x00D83B01, 0x00107C10, 0x00CA5010, 0x00854CC7, 0x00E74856 };
static const uint32_t g_walls[][2] = {
    { 0, 0 }, { 0x00200A30, 0x006B2D8F }, { 0x00052A1A, 0x001E7A4C },
    { 0x00301008, 0x00C4501E }, { 0x00101010, 0x00383838 }, { 0x00042030, 0x00087A8C },
};
static int g_accent_idx = 0, g_wall_idx = 0;

void theme_set_accent(int idx)
{
    if (idx < 0 || idx >= (int)(sizeof(g_accents) / sizeof(g_accents[0]))) idx = 0;
    g_accent_idx = idx;
    desktop_invalidate();
}

void theme_set_wallpaper(int idx)
{
    if (idx < 0 || idx >= (int)(sizeof(g_walls) / sizeof(g_walls[0]))) idx = 0;
    g_wall_idx = idx;
    desktop_wallpaper_invalidate();
    desktop_invalidate();
}

uint32_t theme_color(theme_color_t id)
{
    if ((unsigned)id >= TC_COUNT)
        id = TC_WINDOW;
    if (g_theme_mode != THEME_HIGH_CONTRAST) {
        if (g_accent_idx && id == TC_ACCENT) return g_accents[g_accent_idx];
        if (g_accent_idx && id == TC_ACCENT_TEXT) {
            uint32_t c = g_accents[g_accent_idx];
            int lum = (int)(((c >> 16) & 255) * 3 + ((c >> 8) & 255) * 6 + (c & 255)) / 10;
            return lum > 140 ? 0x00000000 : 0x00FFFFFF;
        }
        if (g_wall_idx && id == TC_WALL_TOP)    return g_walls[g_wall_idx][0];
        if (g_wall_idx && id == TC_WALL_BOTTOM) return g_walls[g_wall_idx][1];
    }
    return g_palettes[g_theme_mode][id];
}
