// SPDX-License-Identifier: GPL-2.0-or-later
#include "ps4_language.h"
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <strings.h>

const Ps4Language ps4_languages[PS4_LANG_COUNT] = {
    {"japanese", "ja", "日本語"},
    {"english", "en", "English (US)"},
    {"french", "fr", "Français"},
    {"spanish", "es", "Español"},
    {"german", "de", "Deutsch"},
    {"italian", "it", "Italiano"},
    {"dutch", "nl", "Nederlands"},
    {"portuguese", "pt", "Português"},
    {"russian", "ru", "Русский"},
    {"korean", "ko", "한국어"},
    {"chinese-traditional", "zh-hant", "繁體中文"},
    {"chinese", "zh", "简体中文"},
    {"finnish", "fi", "Suomi"},
    {"swedish", "sv", "Svenska"},
    {"danish", "da", "Dansk"},
    {"norwegian", "no", "Norsk"},
    {"polish", "pl", "Polski"},
    {"brazilian", "pt-br", "Português (Brasil)"},
    {"english-gb", "en-gb", "English (UK)"},
    {"turkish", "tr", "Türkçe"},
    {"latam", "es-la", "Español (Latinoamérica)"},
    {"arabic", "ar", "العربية"},
    {"french-ca", "fr-ca", "Français (Canada)"},
    {"czech", "cs", "Čeština"},
    {"hungarian", "hu", "Magyar"},
    {"greek", "el", "Ελληνικά"},
    {"romanian", "ro", "Română"},
    {"thai", "th", "ไทย"},
    {"vietnamese", "vi", "Tiếng Việt"},
    {"indonesian", "id", "Bahasa Indonesia"},
};

int ps4_language_from_name(const char *s) {
    if (!s || !*s) return -1;
    char *end;
    const long v = strtol(s, &end, 10);
    if (*end == '\0') return v >= 0 && v < PS4_LANG_COUNT ? (int)v : -1;
    for (int i = 0; i < PS4_LANG_COUNT; i++) {
        if (!strcasecmp(s, ps4_languages[i].code) || !strcasecmp(s, ps4_languages[i].pack)) return i;
    }
    return -1;
}

// Whether one of the locale's subtags after the first is one of the space-separated tags.
static bool has_subtag(const char *locale, const char *tags) {
    for (const char *p = strchr(locale, '-'); p; p = strchr(p, '-')) {
        p++;
        const size_t n = strcspn(p, "-");
        for (const char *t = tags; *t;) {
            const size_t tn = strcspn(t, " ");
            if (n == tn && strncasecmp(p, t, n) == 0) return true;
            t += tn + (t[tn] == ' ');
        }
    }
    return false;
}

static int locale_language(const char *l) {
    const size_t n = strcspn(l, "-");
    if (n != 2) return -1;
#define IS(c) (strncasecmp(l, c, 2) == 0)
    if (IS("zh")) return has_subtag(l, "Hans") ? 11 : has_subtag(l, "Hant TW HK MO") ? 10 : 11;
    if (IS("pt")) return has_subtag(l, "BR") ? 17 : 7;
    if (IS("en")) return has_subtag(l, "GB IE AU NZ ZA IN") ? 18 : 1;
    if (IS("es")) {
        return has_subtag(l, "419 US MX AR BO CL CO CR CU DO EC GT HN NI PA PE PR PY SV UY VE") ? 20 : 3;
    }
    if (IS("fr")) return has_subtag(l, "CA") ? 22 : 2;
    if (IS("nb") || IS("nn")) return 15;
#undef IS
    for (int i = 0; i < PS4_LANG_COUNT; i++) {
        if (ps4_languages[i].code[2] == '\0' && strncasecmp(l, ps4_languages[i].code, 2) == 0) return i;
    }
    return -1;
}

int ps4_language_pick(const char *const *locales, int count, uint32_t set) {
    // The regional variants of one language, taken when the exact one is missing.
    static const int kPairs[][2] = {{1, 18}, {2, 22}, {3, 20}, {7, 17}, {10, 11}};
    for (int i = 0; i < count; i++) {
        const int l = locale_language(locales[i]);
        if (l < 0) continue;
        if (set >> l & 1) return l;
        for (size_t p = 0; p < sizeof(kPairs) / sizeof(kPairs[0]); p++) {
            const int other = kPairs[p][0] == l ? kPairs[p][1] : kPairs[p][1] == l ? kPairs[p][0] : -1;
            if (other >= 0 && (set >> other & 1)) return other;
        }
    }
    if (set >> PS4_LANG_ENGLISH_US & 1) return PS4_LANG_ENGLISH_US;
    if (set >> 18 & 1) return 18;
    for (int i = 0; i < PS4_LANG_COUNT; i++) {
        if (set >> i & 1) return i;
    }
    return PS4_LANG_ENGLISH_US;
}

static uint32_t be32(const uint8_t *p) {
    return (uint32_t)p[0] << 24 | (uint32_t)p[1] << 16 | (uint32_t)p[2] << 8 | p[3];
}

// The archive layout is described in libSceNpTrophy/ps4_trophy.c. Entry names are in the clear.
uint32_t ps4_language_trp(const char *path) {
    FILE *f = fopen(path, "rb");
    if (!f) return 0;
    uint32_t set = 0;
    uint8_t hdr[0x60], e[0x40];
    if (fread(hdr, sizeof(hdr), 1, f) == 1 && be32(hdr) == 0xDCA24D00u && be32(hdr + 0x14) == sizeof(e)) {
        const uint32_t count = be32(hdr + 0x10);
        for (uint32_t i = 0; i < count && fread(e, sizeof(e), 1, f) == 1; i++) {
            const char *name = (const char *)e;
            if (strncmp(name, "TROP_", 5) != 0) continue;
            const char *ext = name + 7;
            if (strncmp(ext, ".ESFM", 6) != 0 && strncmp(ext, ".SFM", 5) != 0) continue;
            if (name[5] < '0' || name[5] > '9' || name[6] < '0' || name[6] > '9') continue;
            const int lang = (name[5] - '0') * 10 + (name[6] - '0');
            if (lang < PS4_LANG_COUNT) set |= 1u << lang;
        }
    }
    fclose(f);
    return set;
}
