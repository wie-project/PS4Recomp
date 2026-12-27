// Draws the notice of shader compiles (ps4_compile_notice.h) as Core Animation layers over the Metal
// layer, in the window's bottom-left corner. Main thread only, include from one Objective-C file.
//
// Layers, not a texture blended into the drawable as the performance overlay: the notice must also
// show while the game presents nothing (a compile inside a frame, the warm-up before the first flip:
// that is when the game looks hung), it costs the frame nothing, and no saved frame can contain it
// (screenshots and flip dumps read the game's textures). The layers are in the tree only while the
// notice is shown.
#ifndef PS4_COMPILE_NOTICE_VIEW_H
#define PS4_COMPILE_NOTICE_VIEW_H

#import <Cocoa/Cocoa.h>
#import <QuartzCore/QuartzCore.h>
#include <math.h>
#include <string.h>
#include "ps4_compile_notice.h"

@interface PS4CompileNotice : NSObject {
@public
    CALayer *root; // the pill; its origin is its bottom-left corner
    CAShapeLayer *ring, *arc;
    CATextLayer *title, *extra;
    CALayer *track, *fill;
    CALayer *shown_over; // the layer `root` is in, nil while hidden
    ps4_notice_view view;
    CGSize host_size;
    CGFloat scale;
    unsigned shows; // counts shows, so the end of an older fade does not hide a newer one
}
@end
@implementation PS4CompileNotice
@end

static CGColorRef notice_rgba(int r, int g, int b, int a) {
    return [NSColor colorWithSRGBRed:r / 255.0 green:g / 255.0 blue:b / 255.0 alpha:a / 255.0].CGColor;
}

static PS4CompileNotice *notice_new(void) {
    PS4CompileNotice *n = [PS4CompileNotice new];
    n->root = [CALayer layer];
    n->root.anchorPoint = CGPointZero;
    n->root.zPosition = 1;
    n->root.backgroundColor = notice_rgba(15, 18, 23, 235);
    n->root.borderColor = notice_rgba(255, 255, 255, 28);
    n->root.borderWidth = 1;
    n->ring = [CAShapeLayer layer];
    n->arc = [CAShapeLayer layer];
    n->ring.fillColor = n->arc.fillColor = NULL;
    n->ring.strokeColor = notice_rgba(56, 61, 74, 255);
    n->arc.strokeColor = notice_rgba(255, 199, 51, 255);
    n->title = [CATextLayer layer];
    n->extra = [CATextLayer layer];
    n->track = [CALayer layer];
    n->fill = [CALayer layer];
    n->track.backgroundColor = notice_rgba(56, 61, 74, 255);
    n->fill.backgroundColor = notice_rgba(255, 199, 51, 255);
    for (CALayer *l in @[ n->ring, n->arc, n->title, n->extra, n->track, n->fill ]) [n->root addSublayer:l];
    return n;
}

static NSAttributedString *notice_text(const char *s, CGFloat size, NSColor *color) {
    return [[NSAttributedString alloc]
        initWithString:@(s)
            attributes:@{
                NSFontAttributeName : [NSFont monospacedDigitSystemFontOfSize:size weight:NSFontWeightMedium],
                NSForegroundColorAttributeName : color,
            }];
}

// Text size for a window of this height: as the PS5 side's (14 px at 720 lines), never so small that
// a small test window makes it unreadable.
static CGFloat notice_font_size(CGFloat window_h) {
    return fmin(fmax(14.0 * window_h / 720.0, 12.0), 26.0);
}

// Lays the pill out for a view in a host of this size (points) and backing scale.
static void notice_layout(PS4CompileNotice *n, const ps4_notice_view *v, CGSize host, CGFloat scale) {
    const CGFloat size = notice_font_size(host.height), u = size / 14.0;
    const CGFloat pad = 10 * u, r = 8 * u, margin = 16 * u, small = size * 0.85;
    const bool card = v->mode == PS4_NOTICE_CARD;
    NSColor *white = [NSColor colorWithSRGBRed:1 green:1 blue:1 alpha:1];
    NSColor *grey = [NSColor colorWithSRGBRed:176 / 255.0 green:180 / 255.0 blue:192 / 255.0 alpha:1];
    NSColor *amber = [NSColor colorWithSRGBRed:1 green:199 / 255.0 blue:51 / 255.0 alpha:1];
    NSAttributedString *t = notice_text(v->title, size, white), *e = notice_text(v->extra, small, card ? amber : grey);
    const CGSize ts = [notice_text(v->widest, size, white) size], es = v->extra[0] ? [e size] : CGSizeZero;
    const CGFloat bar_h = card ? fmax(4.0, 5 * u) : 0, bar_gap = card ? 7 * u : 0;
    // badge: the extra text is a second line; card: it follows the title
    const CGFloat text_w = card ? ts.width + (v->extra[0] ? es.width + pad : 0) : fmax(ts.width, es.width);
    const CGFloat text_h = card ? ts.height : ts.height + es.height;
    const CGFloat row_h = fmax(text_h, 2 * r);
    const CGFloat w = ceil(pad * 3 + r * 2 + text_w), h = ceil(pad * 2 + row_h + bar_gap + bar_h);

    [CATransaction begin];
    [CATransaction setDisableActions:YES];
    n->root.bounds = CGRectMake(0, 0, w, h);
    n->root.position = CGPointMake(round(margin), round(margin));
    n->root.cornerRadius = fmin(14 * u, h / 2);
    const CGFloat row_y = pad + bar_h + bar_gap, mid = row_y + row_h / 2; // y goes up
    for (CAShapeLayer *l in @[ n->ring, n->arc ]) {
        l.bounds = CGRectMake(0, 0, 2 * r, 2 * r);
        l.position = CGPointMake(pad + r, mid);
        l.lineWidth = fmax(1.5, 2 * u);
        CGMutablePathRef p = CGPathCreateMutable();
        const CGFloat turn = (l == n->arc ? 0.3 : 1.0) * 2 * M_PI; // clockwise from the top
        CGPathAddArc(p, NULL, r, r, r - l.lineWidth / 2, M_PI_2, M_PI_2 - turn, true);
        l.path = p;
        CGPathRelease(p);
        l.contentsScale = scale;
    }
    const CGFloat tx = pad * 2 + r * 2, text_top = mid + text_h / 2;
    n->title.string = t;
    n->title.frame = CGRectMake(tx, text_top - ts.height, ceil(ts.width) + 1, ts.height);
    n->extra.string = e;
    n->extra.hidden = !v->extra[0];
    n->extra.frame = card ? CGRectMake(tx + ts.width + pad, mid - es.height / 2, ceil(es.width) + 1, es.height)
                          : CGRectMake(tx, text_top - ts.height - es.height, ceil(es.width) + 1, es.height);
    n->title.contentsScale = n->extra.contentsScale = scale;
    n->track.hidden = n->fill.hidden = !card;
    n->track.cornerRadius = n->fill.cornerRadius = bar_h / 2;
    const CGFloat bar_w = w - 2 * pad;
    n->track.frame = CGRectMake(pad, pad, bar_w, bar_h);
    n->fill.frame = CGRectMake(pad, pad, fmin(bar_w, fmax(bar_h, v->bar * bar_w)), bar_h);
    [CATransaction commit];
}

static void notice_fade(CALayer *l, float to, double seconds, void (^done)(void)) {
    const float from = l.presentationLayer ? ((CALayer *)l.presentationLayer).opacity : l.opacity;
    [CATransaction begin];
    [CATransaction setDisableActions:YES];
    [CATransaction setCompletionBlock:done];
    CABasicAnimation *a = [CABasicAnimation animationWithKeyPath:@"opacity"];
    a.fromValue = @(from);
    a.toValue = @(to);
    a.duration = seconds;
    l.opacity = to;
    [l addAnimation:a forKey:@"notice-fade"];
    [CATransaction commit];
}

static void notice_spin(CALayer *arc) {
    CABasicAnimation *a = [CABasicAnimation animationWithKeyPath:@"transform.rotation.z"];
    a.fromValue = @0;
    a.toValue = @(-2 * M_PI); // clockwise
    a.duration = 0.9;
    a.repeatCount = HUGE_VALF;
    if (@available(macOS 12.0, *)) a.preferredFrameRateRange = CAFrameRateRangeMake(15, 30, 30);
    [arc addAnimation:a forKey:@"notice-spin"];
}

// Shows, updates or hides the notice over `host` (nil: no window). True if what it shows changed.
static bool notice_apply(PS4CompileNotice *n, const ps4_notice_view *v, CALayer *host, CGFloat scale) {
    if (!host) return false;
    const bool changed = memcmp(v, &n->view, sizeof(*v)) != 0;
    if (v->mode == PS4_NOTICE_HIDDEN) {
        memcpy(&n->view, v, sizeof(*v));
        if (!n->shown_over) return changed;
        n->shown_over = nil;
        const unsigned shows = n->shows;
        notice_fade(n->root, 0, 0.4, ^{
            if (n->shows != shows) return; // shown again meanwhile
            [n->arc removeAllAnimations];
            [n->root removeFromSuperlayer];
        });
        return changed;
    }
    const CGSize size = host.bounds.size;
    if (changed || n->shown_over != host || n->scale != scale || !CGSizeEqualToSize(n->host_size, size)) {
        memcpy(&n->view, v, sizeof(*v));
        n->scale = scale;
        n->host_size = size;
        notice_layout(n, v, size, scale);
        // in a host whose y goes down: placed from the top, and its own layers still drawn y up
        const bool down = host.contentsAreFlipped;
        [CATransaction begin];
        [CATransaction setDisableActions:YES];
        n->root.geometryFlipped = down;
        if (down) {
            const CGPoint p = n->root.position;
            n->root.position = CGPointMake(p.x, size.height - p.y - n->root.bounds.size.height);
        }
        [CATransaction commit];
    }
    if (n->shown_over != host) {
        n->shown_over = host;
        n->shows++;
        if (n->root.superlayer != host) {
            [CATransaction begin];
            [CATransaction setDisableActions:YES];
            n->root.opacity = 0;
            [host addSublayer:n->root];
            [CATransaction commit];
        }
        notice_fade(n->root, 1, 0.15, nil);
        notice_spin(n->arc);
    }
    return changed;
}

#endif
