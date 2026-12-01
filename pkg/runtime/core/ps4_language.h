// SPDX-License-Identifier: GPL-2.0-or-later
// PS4 system languages (ORBIS_SYSTEM_PARAM_LANG_*): names, macOS locale mapping, and the languages
// a game carries in its trophy packs. A set of languages is a bit mask: bit n is language n.
#pragma once
#include <stdbool.h>
#include <stdint.h>

#ifdef __cplusplus
extern "C" {
#endif

#define PS4_LANG_COUNT 30
#define PS4_LANG_ALL ((1u << PS4_LANG_COUNT) - 1)
enum { PS4_LANG_ENGLISH_US = 1, PS4_LANG_ARABIC = 21 };

typedef struct {
    const char *pack;  // speech pack / folder name used by the game data
    const char *code;  // short name accepted by PS4_LANG
    const char *title; // the language's own name, shown in the settings window
} Ps4Language;

// Indexed by the Orbis language code.
extern const Ps4Language ps4_languages[PS4_LANG_COUNT];

// The language of a PS4_LANG value (code, pack name or number), or -1.
int ps4_language_from_name(const char *s);

// The first of the BCP 47 locales (in order of preference) that has a language in the set: the
// exact one, else a regional variant of it. Without a match English, else the lowest language of
// the set (English when the set is empty).
int ps4_language_pick(const char *const *locales, int count, uint32_t set);

// The languages of a trophy pack (TRP file): its TROP_nn.ESFM / TROP_nn.SFM entries. 0 when the
// file is missing, malformed or has none.
uint32_t ps4_language_trp(const char *path);

#ifdef __cplusplus
}
#endif
