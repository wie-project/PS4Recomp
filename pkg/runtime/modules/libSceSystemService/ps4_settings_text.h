// SPDX-License-Identifier: GPL-2.0-or-later
// Texts of the settings window and the app menu in every PS4 system language.
#pragma once

typedef enum {
    ST_TITLE,
    ST_HINT, // how to open the window again
    ST_LANGUAGE,
    ST_PRO,
    ST_UPSCALE,
    ST_HUD,
    ST_VIBRATION,
    ST_REMEMBER,
    ST_OK,
    ST_CANCEL,
    ST_RUNNING, // shown while the game runs
    ST_RESTART_TITLE,
    ST_RESTART_TEXT,
    ST_RESTART_NOW,
    ST_LATER,
    ST_SAVE_FAILED,
    ST_RESTART_FAILED,
    ST_MENU_SETTINGS,
    ST_MENU_QUIT, // %@ is the application name
    ST_MENU_CLOSE,
    ST_GFX_BACKEND,
    ST_METAL3,
    ST_METAL4,
    ST_COUNT
} Ps4SettingsText;

// UTF-8 text in the Orbis language lang (English for a value out of range).
const char *ps4_settings_text(int lang, Ps4SettingsText id);
