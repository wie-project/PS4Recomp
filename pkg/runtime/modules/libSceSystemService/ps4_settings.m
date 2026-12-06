// Settings of the host application, resolved once before the guest starts
// (ps4_host_settings_init, called from main()):
//   - system language (sceSystemServiceParamGetInt(ORBIS_SYSTEM_SERVICE_PARAM_ID_LANG)),
//   - PS4 Pro (Neo) mode reported to the game (sceKernelIsNeoMode; on by default),
//   - MetalFX upscaling of the presented frame,
//   - the FPS counter,
//   - controller vibration (scePadSetVibration; off by default).
// Values come from ~/Library/Application Support/PS4Recomp/settings/<title id>.cfg; a Cocoa dialog
// asks for them on the first launch and whenever Option is held at startup, and Cmd+, opens it as
// a sheet of the game window (ps4_host_settings_show). The game reads the language and Pro mode
// many times and keeps what it derives from them, so those two change with a restart; the others
// change at once. Environment variables override the stored values: PS4_LANG, PS4_PRO=0|1 (or
// PS4_NEO_MODE), PS4_UPSCALE=off|metalfx, MTL_HUD_ENABLED=0|1, PS4_VIBRATION=0|1; PS4_NO_DIALOGS=1 never
// shows the dialog.
//
// The dialog is in the macOS user language; it offers the languages the game's data has.
//
// The language is the console system language. Games typically use it only as the default
// for a new profile: e.g. The Last of Us Remastered stores its text/subtitle/speech language
// in its profile save, so once a save exists, the in-game Options menu changes the language.

#import <Cocoa/Cocoa.h>
#include <stdatomic.h>
#include <stdbool.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <sys/stat.h>

#include "ps4_game_key.h"
#include "ps4_language.h"
#include "ps4_settings_file.h"
#include "ps4_settings_text.h"
#include "ps4_vfs.h"
#include "recomp_runtime.h"

// Languages with a speech pack in the game data, else those of its trophy packs; every language
// when the data has neither.
static uint32_t available_langs(void) {
    const char *root = ps4_vfs_get_app_root();
    uint32_t set = 0;
    for (int i = 0; i < PS4_LANG_COUNT; i++) {
        char p[2300];
        struct stat st;
        snprintf(p, sizeof(p), "%s/build/ps4/main/sound1/streams/speech/%s-sp.psarc", root ? root : ".",
                 ps4_languages[i].pack);
        bool ok = stat(p, &st) == 0;
        if (!ok) {
            snprintf(p, sizeof(p), "%s/build/ps4/main/sound1/streams/speech/%s", root ? root : ".",
                     ps4_languages[i].pack);
            ok = stat(p, &st) == 0;
        }
        if (ok) set |= 1u << i;
    }
    if (set) return set;
    for (int i = 0; i < 100; i++) {
        char guest[64], host[1024];
        snprintf(guest, sizeof(guest), "/app0/sce_sys/trophy/trophy%02d.trp", i);
        if (ps4_vfs_resolve(guest, host, sizeof(host)) != 0) break;
        struct stat st;
        if (stat(host, &st) != 0) break;
        set |= ps4_language_trp(host);
    }
    return set ? set : PS4_LANG_ALL;
}

// The first of the user's macOS languages that is in the set.
static int system_language(uint32_t set) {
    @autoreleasepool {
        const char *locales[32];
        int n = 0;
        for (NSString *l in [NSLocale preferredLanguages]) {
            if (n < 32) locales[n++] = l.UTF8String;
        }
        return ps4_language_pick(locales, n, set);
    }
}

int ps4_host_ui_language(void) {
    static int lang;
    static dispatch_once_t once;
    dispatch_once(&once, ^{ lang = system_language(PS4_LANG_ALL); });
    return lang;
}

static NSString *text(Ps4SettingsText id) { return @(ps4_settings_text(ps4_host_ui_language(), id)); }

// The stored choice, and the values in use: environment variables override the choice, and a
// changed language or Pro mode is in use after a restart.
static Ps4SettingsFile g_stored = {.lang = -1, .pro = 1, .upscale = 0, .hud = 1, .vibration = 0, .metal = 3};
static int g_lang, g_pro, g_metal;
static atomic_bool g_upscale, g_hud, g_vibration;
static bool g_settings_ready;
static struct { bool lang, pro, upscale, hud, vibration, metal; } g_locked; // set by the environment

static bool env_set(const char *name) {
    const char *e = getenv(name);
    return e && *e;
}

static void settings_dir(char *out, size_t n) {
    // Follows the save data location (PS4RECOMP_DATA_DIR), so a separate data dir
    // also has its own settings.
    const char *data_dir = getenv("PS4RECOMP_DATA_DIR");
    if (data_dir && *data_dir) {
        snprintf(out, n, "%s/settings", data_dir);
        return;
    }
    const char *home = getenv("HOME");
    snprintf(out, n, "%s/Library/Application Support/PS4Recomp/settings", home ? home : ".");
}

static void game_key(char *out, size_t n) {
    if (!ps4_current_game_key(out, n)) snprintf(out, n, "default");
}

static bool save_settings(const Ps4SettingsFile *s) {
    char dir[1500], key[256], path[2048];
    settings_dir(dir, sizeof(dir));
    [[NSFileManager defaultManager] createDirectoryAtPath:@(dir) withIntermediateDirectories:YES attributes:nil error:nil];
    game_key(key, sizeof(key));
    snprintf(path, sizeof(path), "%s/%s.cfg", dir, key);
    if (ps4_settings_file_write(path, s)) return true;
    fprintf(stderr, "[ps4-settings] could not write %s\n", path);
    return false;
}

static NSAlert *notice(Ps4SettingsText id) {
    NSAlert *alert = [[NSAlert alloc] init];
    alert.messageText = text(id);
    [alert addButtonWithTitle:text(ST_OK)];
    return alert;
}

@interface PS4SettingsForm : NSObject
@property(nonatomic) NSAlert *alert;
@property(nonatomic) NSPopUpButton *lang; // the items' tags are Orbis codes
@property(nonatomic) NSPopUpButton *metal; 
@property(nonatomic) NSButton *pro, *upscale, *hud, *vibration, *remember;
@end

@implementation PS4SettingsForm
@end

static NSButton *checkbox(Ps4SettingsText id, bool on, bool locked) {
    NSButton *b = [NSButton checkboxWithTitle:text(id) target:nil action:nil];
    b.state = on ? NSControlStateValueOn : NSControlStateValueOff;
    b.enabled = !locked;
    return b;
}

// The settings window showing s; in_game adds what only applies while the game runs.
static PS4SettingsForm *make_form(const Ps4SettingsFile *s, bool in_game) {
    PS4SettingsForm *f = [[PS4SettingsForm alloc] init];
    f.alert = [[NSAlert alloc] init];
    f.alert.messageText = text(ST_TITLE);
    f.alert.informativeText = in_game ? text(ST_RUNNING) : text(ST_HINT);

    f.lang = [[NSPopUpButton alloc] initWithFrame:NSZeroRect pullsDown:NO];
    // A language chosen before stays selectable even when the game's data does not name it.
    uint32_t set = available_langs();
    if (s->lang >= 0 && s->lang < PS4_LANG_COUNT) set |= 1u << s->lang;
    for (int i = 0; i < PS4_LANG_COUNT; i++) {
        if (!(set >> i & 1)) continue;
        [f.lang addItemWithTitle:@(ps4_languages[i].title)];
        f.lang.lastItem.tag = i;
    }
    [f.lang selectItemWithTag:s->lang];
    f.lang.enabled = !g_locked.lang;
    f.lang.accessibilityLabel = text(ST_LANGUAGE);

    f.pro = checkbox(ST_PRO, s->pro, g_locked.pro);
    f.metal = [[NSPopUpButton alloc] initWithFrame:NSZeroRect pullsDown:NO];
    [f.metal addItemWithTitle:text(ST_METAL3)];
    f.metal.lastItem.tag = 3;
    [f.metal addItemWithTitle:text(ST_METAL4)];
    f.metal.lastItem.tag = 4;
    [f.metal selectItemWithTag:s->metal];
    f.metal.enabled = !g_locked.metal;
    f.metal.accessibilityLabel = text(ST_GFX_BACKEND);

    f.upscale = checkbox(ST_UPSCALE, s->upscale, g_locked.upscale);
    f.hud = checkbox(ST_HUD, s->hud, g_locked.hud);
    f.vibration = checkbox(ST_VIBRATION, s->vibration, g_locked.vibration);
    f.remember = checkbox(ST_REMEMBER, true, false);
    NSStackView *stack = [NSStackView stackViewWithViews:@[
        [NSTextField labelWithString:text(ST_LANGUAGE)], f.lang, [NSTextField labelWithString:text(ST_GFX_BACKEND)], f.metal, f.pro, f.upscale, f.hud, f.vibration, f.remember
    ]];
    stack.orientation = NSUserInterfaceLayoutOrientationVertical;
    stack.alignment = NSLayoutAttributeLeading;
    stack.spacing = 8;
    if (ps4_host_ui_language() == PS4_LANG_ARABIC) {
        stack.userInterfaceLayoutDirection = NSUserInterfaceLayoutDirectionRightToLeft;
        for (NSView *v in stack.arrangedSubviews) {
            v.userInterfaceLayoutDirection = NSUserInterfaceLayoutDirectionRightToLeft;
        }
    }
    const NSSize size = stack.fittingSize;
    stack.frame = NSMakeRect(0, 0, MAX(size.width, 300), size.height);
    f.alert.accessoryView = stack;
    [f.alert addButtonWithTitle:text(ST_OK)];
    if (in_game) {
        NSButton *cancel = [f.alert addButtonWithTitle:text(ST_CANCEL)];
        cancel.keyEquivalent = @"\033";
    }
    return f;
}

// s with what the user chose in the form. Options set by the environment keep the stored value.
static void read_form(PS4SettingsForm *f, Ps4SettingsFile *s) {
    if (!g_locked.lang) s->lang = (int)f.lang.selectedTag;
    if (!g_locked.pro) s->pro = f.pro.state == NSControlStateValueOn;
    if (!g_locked.metal) s->metal = (int)f.metal.selectedTag;
    if (!g_locked.upscale) s->upscale = f.upscale.state == NSControlStateValueOn;
    if (!g_locked.hud) s->hud = f.hud.state == NSControlStateValueOn;
    if (!g_locked.vibration) s->vibration = f.vibration.state == NSControlStateValueOn;
}

// What the form shows: the stored choice, and the value in use for an option the environment sets.
static Ps4SettingsFile shown_settings(const Ps4SettingsFile *stored) {
    Ps4SettingsFile s = *stored;
    if (g_locked.lang) s.lang = g_lang;
    if (g_locked.pro) s.pro = g_pro;
    if (g_locked.metal) s.metal = g_metal;
    if (g_locked.upscale) s.upscale = atomic_load(&g_upscale);
    if (g_locked.hud) s.hud = atomic_load(&g_hud);
    if (g_locked.vibration) s.vibration = atomic_load(&g_vibration);
    return s;
}

static void show_startup_dialog(Ps4SettingsFile *s) {
    @autoreleasepool {
        [NSApplication sharedApplication];
        [NSApp setActivationPolicy:NSApplicationActivationPolicyRegular];
        const Ps4SettingsFile shown = shown_settings(s);
        PS4SettingsForm *f = make_form(&shown, false);
        [NSApp activateIgnoringOtherApps:YES];
        [f.alert runModal];
        read_form(f, s);
        if (f.remember.state == NSControlStateValueOn && !save_settings(s)) [notice(ST_SAVE_FAILED) runModal];
    }
}

void ps4_host_settings_init(void) {
    if (g_settings_ready) return;
    char dir[1500], key[256], base[256];
    settings_dir(dir, sizeof(dir));
    game_key(key, sizeof(key));
    if (!ps4_game_key_for_root(NULL, ps4_vfs_get_app_root(), base, sizeof(base))) snprintf(base, sizeof(base), "default");
    Ps4SettingsFile s = g_stored;
    const bool stored = ps4_settings_file_load(dir, key, base, &s);
    if (s.metal != 3 && s.metal != 4) s.metal = 3;
    if (s.lang < 0 || s.lang >= PS4_LANG_COUNT) s.lang = system_language(available_langs());

    // Environment overrides.
    const int env_lang = ps4_language_from_name(getenv("PS4_LANG"));
    g_locked.lang = env_lang >= 0;
    g_locked.pro = env_set("PS4_PRO") || env_set("PS4_NEO_MODE");
    g_locked.metal = env_set("PS4_GNM_METAL");
    g_locked.upscale = env_set("PS4_UPSCALE");
    g_locked.hud = env_set("MTL_HUD_ENABLED");
    g_locked.vibration = env_set("PS4_VIBRATION");
    g_lang = env_lang;
    g_pro = env_set("PS4_NEO_MODE") ? getenv("PS4_NEO_MODE")[0] == '1'
                                    : g_locked.pro && strcmp(getenv("PS4_PRO"), "0") != 0;
    g_metal = g_locked.metal && env_set("PS4_GNM_METAL") ? (atoi(getenv("PS4_GNM_METAL")) == 4 ? 4 : 3) : 3;
    atomic_store(&g_upscale, g_locked.upscale && strcasecmp(getenv("PS4_UPSCALE"), "metalfx") == 0);
    atomic_store(&g_hud, g_locked.hud && strcmp(getenv("MTL_HUD_ENABLED"), "0") != 0);
    atomic_store(&g_vibration, g_locked.vibration && strcmp(getenv("PS4_VIBRATION"), "0") != 0);

    const bool option_held = ([NSEvent modifierFlags] & NSEventModifierFlagOption) != 0;
    if ((!stored || option_held) && ps4_host_settings_available() && !getenv("PS4_LANG")) {
        if ([NSThread isMainThread]) {
            show_startup_dialog(&s);
        } else {
            __block Ps4SettingsFile bs = s;
            dispatch_sync(dispatch_get_main_queue(), ^{ show_startup_dialog(&bs); });
            s = bs;
        }
    }
    g_stored = s;
    if (!g_locked.lang) g_lang = s.lang;
    if (!g_locked.pro) g_pro = s.pro;
    if (!g_locked.metal) g_metal = s.metal;
    if (!g_locked.upscale) atomic_store(&g_upscale, s.upscale != 0);
    if (!g_locked.hud) atomic_store(&g_hud, s.hud != 0);
    if (!g_locked.vibration) atomic_store(&g_vibration, s.vibration != 0);
    g_settings_ready = true;
    fprintf(stderr, "[ps4-settings] language %d, PS4 Pro mode %s, MetalFX upscaling %s, FPS HUD %s, vibration %s\n",
            g_lang, g_pro ? "on" : "off", atomic_load(&g_upscale) ? "on" : "off", atomic_load(&g_hud) ? "on" : "off",
            atomic_load(&g_vibration) ? "on" : "off");
}

bool ps4_host_settings_available(void) { return getenv("PS4_NO_DIALOGS") == NULL; }

static void begin_sheet(NSAlert *alert, NSWindow *window, void (^done)(NSModalResponse)) {
    alert.window.preventsApplicationTerminationWhenModal = NO;
    [alert beginSheetModalForWindow:window
                  completionHandler:^(NSModalResponse r) {
                      [alert.window orderOut:nil];
                      done(r);
                  }];
}

static void ask_restart(NSWindow *window, void (*closed)(void)) {
    NSAlert *alert = [[NSAlert alloc] init];
    alert.messageText = text(ST_RESTART_TITLE);
    alert.informativeText = text(ST_RESTART_TEXT);
    [alert addButtonWithTitle:text(ST_LATER)]; // the default: a restart loses unsaved progress
    [alert addButtonWithTitle:text(ST_RESTART_NOW)];
    begin_sheet(alert, window, ^(NSModalResponse r) {
        if (r == NSAlertSecondButtonReturn) {
            const int err = ps4_host_restart();
            fprintf(stderr, "[ps4-settings] restart failed: %s\n", strerror(err));
            begin_sheet(notice(ST_RESTART_FAILED), window, ^(NSModalResponse r2) {
                (void)r2;
                closed();
            });
            return;
        }
        closed();
    });
}

void ps4_host_settings_show(void *ns_window, void (*closed)(void)) {
    ps4_host_settings_init();
    NSWindow *window = (__bridge NSWindow *)ns_window;
    const Ps4SettingsFile shown = shown_settings(&g_stored);
    PS4SettingsForm *f = make_form(&shown, true);
    begin_sheet(f.alert, window, ^(NSModalResponse r) {
        if (r != NSAlertFirstButtonReturn) {
            closed();
            return;
        }
        Ps4SettingsFile s = g_stored;
        read_form(f, &s);
        if (!g_locked.upscale) atomic_store(&g_upscale, s.upscale != 0);
        if (!g_locked.hud) atomic_store(&g_hud, s.hud != 0);
        if (!g_locked.vibration) atomic_store(&g_vibration, s.vibration != 0);
        if (f.remember.state != NSControlStateValueOn) {
            // Only for this run: the language and Pro mode cannot change in it.
            s.lang = g_stored.lang;
            s.pro = g_stored.pro;
            s.metal = g_stored.metal;
            g_stored = s;
            closed();
            return;
        }
        if (!save_settings(&s)) {
            begin_sheet(notice(ST_SAVE_FAILED), window, ^(NSModalResponse r2) {
                (void)r2;
                closed();
            });
            return;
        }
        g_stored = s;
        if ((!g_locked.lang && s.lang != g_lang) || (!g_locked.pro && s.pro != g_pro) || (!g_locked.metal && s.metal != g_metal)) {
            ask_restart(window, closed);
        } else {
            closed();
        }
    });
}

int ps4_host_choose_language(void) {
    ps4_host_settings_init();
    return g_lang;
}

int ps4_host_setting_pro_mode(void) {
    ps4_host_settings_init();
    return g_pro;
}

int ps4_host_setting_upscale(void) {
    ps4_host_settings_init();
    return atomic_load(&g_upscale);
}

int ps4_host_setting_metal(void) {
    ps4_host_settings_init();
    return g_metal;
}

int ps4_host_setting_hud(void) {
    ps4_host_settings_init();
    return atomic_load(&g_hud);
}

int ps4_host_setting_vibration(void) {
    ps4_host_settings_init();
    return atomic_load(&g_vibration);
}
