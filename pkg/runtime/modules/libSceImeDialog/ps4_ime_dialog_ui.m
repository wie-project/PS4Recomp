// SPDX-License-Identifier: GPL-2.0-or-later

// The sceImeDialogInit panel as an AppKit window (shadPS4 draws an ImGui on-screen keyboard): the
// title, a text field with the placeholder, and OK (labelled like OrbisImeEnterLabel) / Cancel.
// Edits and the result go to ps4_ime_dialog.c with the view serial.

#import <Cocoa/Cocoa.h>
#include "ps4_ime_dialog.h"
#include "ps4_ime_dialog_ui.h"

static NSString *enter_title(uint32_t label) {
    switch (label) {
    case 1: return @"Send";
    case 2: return @"Search";
    case 3: return @"Go";
    default: return @"OK";
    }
}

@interface ImeDialogController : NSObject <NSTextFieldDelegate, NSWindowDelegate>
@property(strong) NSPanel *panel;
@property(strong) NSTextField *field;
@property(weak) NSWindow *previousKey;
@property uint32_t serial;
@property uint32_t maxLength;
@property BOOL multiline;
@property BOOL programmatic;
@property BOOL closed;
@end

static ImeDialogController *g_controller;

@implementation ImeDialogController

- (NSTextView *)editor {
    return (NSTextView *)[self.field currentEditor];
}

- (void)showView:(const ImeDialogView *)view title:(NSString *)title placeholder:(NSString *)placeholder text:(NSString *)text {
    self.serial = view->serial;
    self.maxLength = view->max_text_length;
    self.multiline = (view->option & ORBIS_IME_OPTION_MULTILINE) != 0;
    const BOOL password = (view->option & ORBIS_IME_OPTION_PASSWORD) != 0;
    self.previousKey = NSApp.keyWindow;

    const CGFloat fieldHeight = self.multiline ? 100 : 24;
    self.panel = [[NSPanel alloc] initWithContentRect:NSMakeRect(0, 0, 440, fieldHeight + 100)
                                             styleMask:NSWindowStyleMaskTitled | NSWindowStyleMaskClosable
                                               backing:NSBackingStoreBuffered
                                                 defer:NO];
    self.panel.title = title.length ? title : @"PlayStation 4 keyboard";
    self.panel.level = NSFloatingWindowLevel;
    self.panel.delegate = self;
    self.panel.releasedWhenClosed = NO;

    self.field = password ? [[NSSecureTextField alloc] initWithFrame:NSMakeRect(20, 60, 400, fieldHeight)]
                          : [[NSTextField alloc] initWithFrame:NSMakeRect(20, 60, 400, fieldHeight)];
    self.field.delegate = self;
    self.field.stringValue = text;
    self.field.placeholderString = placeholder;
    if (self.multiline) {
        self.field.cell.wraps = YES;
        self.field.cell.usesSingleLineMode = NO;
    }
    [self.panel.contentView addSubview:self.field];

    NSButton *ok = [NSButton buttonWithTitle:enter_title(view->enter_label) target:self action:@selector(pressOK:)];
    ok.frame = NSMakeRect(330, 15, 90, 28);
    ok.keyEquivalent = self.multiline ? @"" : @"\r";
    [self.panel.contentView addSubview:ok];
    NSButton *cancel = [NSButton buttonWithTitle:@"Cancel" target:self action:@selector(pressCancel:)];
    cancel.frame = NSMakeRect(230, 15, 90, 28);
    [self.panel.contentView addSubview:cancel];

    [self.panel center];
    [self.panel makeKeyAndOrderFront:nil];
    [self.panel makeFirstResponder:self.field];
    [NSApp activateIgnoringOtherApps:YES];
    [self editor].selectedRange = NSMakeRange(MIN((NSUInteger)view->caret, text.length), 0);
}

- (void)setText:(NSString *)text caret:(NSUInteger)caret {
    self.programmatic = YES;
    self.field.stringValue = text;
    [self editor].selectedRange = NSMakeRange(MIN(caret, text.length), 0);
    self.programmatic = NO;
}

- (void)close {
    self.closed = YES;
    [self.panel orderOut:nil];
    [self.previousKey makeKeyAndOrderFront:nil];
}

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
    ps4_ime_dialog_text_edited(self.serial, units, (uint32_t)text.length, (uint32_t)editor.selectedRange.location);
    free(units);
}

- (BOOL)control:(NSControl *)control textView:(NSTextView *)textView doCommandBySelector:(SEL)command {
    if (self.multiline && command == @selector(insertNewline:)) {
        [textView insertNewlineIgnoringFieldEditor:nil];
        return YES;
    }
    return NO;
}

- (void)pressOK:(id)sender {
    if (!self.closed) ps4_ime_dialog_finish(self.serial, true);
}

- (void)pressCancel:(id)sender {
    if (!self.closed) ps4_ime_dialog_finish(self.serial, false);
}

- (BOOL)windowShouldClose:(NSWindow *)sender {
    [self pressCancel:nil];
    return NO;
}

@end

static NSString *ns_text(const uint16_t *text, uint32_t len) {
    return text ? [NSString stringWithCharacters:(const unichar *)text length:len] : @"";
}

// The panel closes itself when the dialog finishes: the library reports the result to the title
// at its next sceImeDialogGetStatus, and Term / Abort / ForceClose dismiss it.
bool ps4_ime_dialog_ui_show(const ImeDialogView *view) {
    if (getenv("PS4_RECOMP_HEADLESS") || !NSApp) return false;
    const ImeDialogView v = *view;
    NSString *title = ns_text(view->title, view->title_len);
    NSString *placeholder = ns_text(view->placeholder, view->placeholder_len);
    NSString *text = ns_text(view->text, view->text_len);
    dispatch_async(dispatch_get_main_queue(), ^{
        [g_controller close];
        g_controller = [ImeDialogController new];
        [g_controller showView:&v title:title placeholder:placeholder text:text];
    });
    return true;
}

void ps4_ime_dialog_ui_set_text(uint32_t serial, const uint16_t *text, uint32_t len, uint32_t caret) {
    if (!NSApp) return;
    NSString *s = ns_text(text, len);
    dispatch_async(dispatch_get_main_queue(), ^{
        if (g_controller.serial == serial && !g_controller.closed) [g_controller setText:s caret:caret];
    });
}

void ps4_ime_dialog_ui_dismiss(void) {
    if (!NSApp) return;
    dispatch_async(dispatch_get_main_queue(), ^{
        [g_controller close];
        g_controller = nil;
    });
}
