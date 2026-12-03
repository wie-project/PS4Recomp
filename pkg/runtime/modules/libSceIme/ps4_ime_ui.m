// SPDX-License-Identifier: GPL-2.0-or-later

// The sceImeOpen text panel as an AppKit window (shadPS4 draws an ImGui on-screen keyboard).
// A text field with the Enter button (labelled like OrbisImeEnterLabel) and a Close button; the
// field reports edits, caret moves, Enter and Close to ps4_ime.c with the view serial.

#import <Cocoa/Cocoa.h>
#include "ps4_ime.h"
#include "ps4_ime_ui.h"

static NSString *enter_title(uint32_t label) {
    switch (label) {
    case 1: return @"Send";
    case 2: return @"Search";
    case 3: return @"Go";
    default: return @"OK";
    }
}

@interface ImePanelController : NSObject <NSTextFieldDelegate, NSWindowDelegate>
@property(strong) NSPanel *panel;
@property(strong) NSTextField *field;
@property(weak) NSWindow *previousKey;
@property uint32_t serial;
@property uint32_t maxLength;
@property BOOL multiline;
@property BOOL programmatic; // a change made by sceImeSetText / sceImeSetCaret, not by the user
@property BOOL closed;
- (void)showView:(const ImeView *)view text:(NSString *)text;
- (void)setText:(NSString *)text caret:(NSUInteger)caret;
- (void)setCaret:(NSUInteger)caret;
- (void)close;
@end

static ImePanelController *g_controller;

@implementation ImePanelController

- (NSTextView *)editor {
    return (NSTextView *)[self.field currentEditor];
}

- (void)showView:(const ImeView *)view text:(NSString *)text {
    self.serial = view->serial;
    self.maxLength = view->max_text_length;
    self.multiline = (view->option & ORBIS_IME_OPTION_MULTILINE) != 0;
    const BOOL password = (view->option & ORBIS_IME_OPTION_PASSWORD) != 0;
    self.previousKey = NSApp.keyWindow;

    self.panel = [[NSPanel alloc] initWithContentRect:NSMakeRect(0, 0, 440, self.multiline ? 190 : 120)
                                             styleMask:NSWindowStyleMaskTitled | NSWindowStyleMaskClosable
                                               backing:NSBackingStoreBuffered
                                                 defer:NO];
    self.panel.title = @"PlayStation 4 keyboard";
    self.panel.level = NSFloatingWindowLevel;
    self.panel.delegate = self;
    self.panel.releasedWhenClosed = NO;

    NSRect fieldFrame = NSMakeRect(20, self.multiline ? 70 : 55, 400, self.multiline ? 100 : 24);
    self.field = password ? [[NSSecureTextField alloc] initWithFrame:fieldFrame]
                          : [[NSTextField alloc] initWithFrame:fieldFrame];
    self.field.delegate = self;
    self.field.stringValue = text;
    if (self.multiline) {
        self.field.cell.wraps = YES;
        self.field.cell.usesSingleLineMode = NO;
    }
    [self.panel.contentView addSubview:self.field];

    NSButton *enter = [NSButton buttonWithTitle:enter_title(view->enter_label) target:self action:@selector(pressEnter:)];
    enter.frame = NSMakeRect(330, 15, 90, 28);
    enter.keyEquivalent = self.multiline ? @"" : @"\r";
    [self.panel.contentView addSubview:enter];
    NSButton *close = [NSButton buttonWithTitle:@"Close" target:self action:@selector(pressClose:)];
    close.frame = NSMakeRect(230, 15, 90, 28);
    [self.panel.contentView addSubview:close];

    [self.panel center];
    [self.panel makeKeyAndOrderFront:nil];
    [self.panel makeFirstResponder:self.field];
    [NSApp activateIgnoringOtherApps:YES];
    NSTextView *editor = [self editor];
    editor.selectedRange = NSMakeRange(MIN((NSUInteger)view->caret, text.length), 0);
    [[NSNotificationCenter defaultCenter] addObserver:self
                                             selector:@selector(selectionChanged:)
                                                 name:NSTextViewDidChangeSelectionNotification
                                               object:editor];
}

- (void)setText:(NSString *)text caret:(NSUInteger)caret {
    self.programmatic = YES;
    self.field.stringValue = text;
    NSTextView *editor = [self editor];
    editor.selectedRange = NSMakeRange(MIN(caret, text.length), 0);
    self.programmatic = NO;
}

- (void)setCaret:(NSUInteger)caret {
    self.programmatic = YES;
    NSTextView *editor = [self editor];
    editor.selectedRange = NSMakeRange(MIN(caret, self.field.stringValue.length), 0);
    self.programmatic = NO;
}

- (void)close {
    self.closed = YES;
    [[NSNotificationCenter defaultCenter] removeObserver:self];
    [self.panel orderOut:nil];
    [self.previousKey makeKeyAndOrderFront:nil];
}

// The field editor holds the text being typed; ps4_ime.c gets it in UTF-16 units.
- (void)controlTextDidChange:(NSNotification *)note {
    if (self.closed || self.programmatic) return;
    NSTextView *editor = [self editor];
    NSString *text = editor.string;
    if (text.length > self.maxLength) {
        text = [text substringToIndex:self.maxLength];
        self.programmatic = YES;
        editor.string = text;
        self.programmatic = NO;
    }
    unichar *units = malloc((text.length + 1) * sizeof(unichar));
    if (!units) return;
    [text getCharacters:units range:NSMakeRange(0, text.length)];
    ps4_ime_text_edited(self.serial, units, (uint32_t)text.length, (uint32_t)editor.selectedRange.location);
    free(units);
}

// Typing changes the selection as well; looking at it after the pending text change keeps those
// from counting as caret moves.
- (void)selectionChanged:(NSNotification *)note {
    dispatch_async(dispatch_get_main_queue(), ^{
        if (self.closed || self.programmatic) return;
        ps4_ime_caret_moved(self.serial, (uint32_t)[self editor].selectedRange.location);
    });
}

- (BOOL)control:(NSControl *)control textView:(NSTextView *)textView doCommandBySelector:(SEL)command {
    if (self.multiline && command == @selector(insertNewline:)) {
        [textView insertNewlineIgnoringFieldEditor:nil];
        return YES;
    }
    return NO;
}

- (void)pressEnter:(id)sender {
    if (!self.closed) ps4_ime_enter_pressed(self.serial);
}

- (void)pressClose:(id)sender {
    if (!self.closed) ps4_ime_close_pressed(self.serial);
}

- (BOOL)windowShouldClose:(NSWindow *)sender {
    [self pressClose:nil];
    return NO;
}

@end

static NSString *ns_text(const uint16_t *text, uint32_t len) {
    return [NSString stringWithCharacters:(const unichar *)text length:len];
}

bool ps4_ime_ui_show(const ImeView *view) {
    if (getenv("PS4_RECOMP_HEADLESS") || !NSApp) return false;
    const ImeView v = *view;
    NSString *text = ns_text(view->text, view->text_len);
    dispatch_async(dispatch_get_main_queue(), ^{
        [g_controller close];
        g_controller = [ImePanelController new];
        [g_controller showView:&v text:text];
    });
    return true;
}

void ps4_ime_ui_set_text(uint32_t serial, const uint16_t *text, uint32_t len, uint32_t caret) {
    if (!NSApp) return;
    NSString *s = ns_text(text, len);
    dispatch_async(dispatch_get_main_queue(), ^{
        if (g_controller.serial == serial && !g_controller.closed) [g_controller setText:s caret:caret];
    });
}

void ps4_ime_ui_set_caret(uint32_t serial, uint32_t caret) {
    if (!NSApp) return;
    dispatch_async(dispatch_get_main_queue(), ^{
        if (g_controller.serial == serial && !g_controller.closed) [g_controller setCaret:caret];
    });
}

void ps4_ime_ui_dismiss(void) {
    if (!NSApp) return;
    dispatch_async(dispatch_get_main_queue(), ^{
        [g_controller close];
        g_controller = nil;
    });
}
