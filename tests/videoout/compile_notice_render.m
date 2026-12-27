// Host test of ps4_compile_notice_view.h (run by tools/compile_notice_unit.sh): lays the notice out
// in windows of several sizes and draws it into an image, without a window or the GPU. Checks that
// it stays in the bottom-left corner, is small and drawn, and (argv[1]) saves the images.
#import <ImageIO/ImageIO.h>
#include <stdlib.h>
#include "ps4_compile_notice_view.h"

static int fails;
#define CHECK(c) do { if (!(c)) { fails++; fprintf(stderr, "FAIL %s:%d %s (%s)\n", __FILE__, __LINE__, #c, what); } } while (0)

static void save(CGContextRef ctx, const char *dir, const char *name) {
    NSString *path = [NSString stringWithFormat:@"%s/%s.png", dir, name];
    CGImageRef img = CGBitmapContextCreateImage(ctx);
    CGImageDestinationRef d = CGImageDestinationCreateWithURL((__bridge CFURLRef)[NSURL fileURLWithPath:path],
                                                              CFSTR("public.png"), 1, NULL);
    CGImageDestinationAddImage(d, img, NULL);
    CGImageDestinationFinalize(d);
    CFRelease(d);
    CGImageRelease(img);
}

static void one(const char *what, ps4_compile_counts counts, CGFloat w, CGFloat h, bool down, const char *dir) {
    ps4_compile_notice state = {0};
    ps4_notice_view v;
    ps4_compile_notice_step(&state, 1000, &counts, &v);
    ps4_compile_notice_step(&state, 2000, &counts, &v);
    const CGFloat scale = 2;
    CALayer *host = [CALayer layer];
    host.bounds = CGRectMake(0, 0, w, h);
    host.geometryFlipped = down;
    host.backgroundColor = [NSColor colorWithSRGBRed:0.35 green:0.45 blue:0.5 alpha:1].CGColor; // "the game"
    PS4CompileNotice *n = notice_new();
    CHECK(notice_apply(n, &v, host, scale));
    CHECK(!notice_apply(n, &v, host, scale)); // the same view again: no work
    CHECK(n->root.superlayer == host);

    const CGRect f = n->root.frame;
    const CGFloat bottom = down ? h - CGRectGetMaxY(f) : CGRectGetMinY(f);
    CHECK(f.origin.x >= 4 && f.origin.x < w * 0.05);
    CHECK(bottom >= 4 && bottom < h * 0.06);
    CHECK(CGRectGetMaxX(f) < w * 0.75 && f.size.height < h * 0.25);
    // readable: at least 12 point text in the smallest window
    const CGSize text = n->title.bounds.size;
    CHECK(text.height >= 14 && text.width >= 60);
    CHECK(CGRectGetMaxX(n->title.frame) < f.size.width && CGRectGetMaxY(n->title.frame) < f.size.height);
    if (v.extra[0]) CHECK(CGRectGetMaxX(n->extra.frame) < f.size.width && n->extra.frame.origin.y > 0);

    [n->root removeAllAnimations];
    n->root.opacity = 1;
    const size_t pw = (size_t)(w * scale), ph = (size_t)(h * scale);
    CGColorSpaceRef cs = CGColorSpaceCreateWithName(kCGColorSpaceSRGB);
    CGContextRef ctx = CGBitmapContextCreate(NULL, pw, ph, 8, pw * 4, cs,
                                             kCGImageAlphaPremultipliedFirst | kCGBitmapByteOrder32Little);
    CGColorSpaceRelease(cs);
    if (down) { // the window flips such a host; renderInContext: does not
        CGContextTranslateCTM(ctx, 0, ph);
        CGContextScaleCTM(ctx, 1, -1);
    }
    CGContextScaleCTM(ctx, scale, scale);
    [host layoutIfNeeded];
    [host renderInContext:ctx];
    // drawn: white text and amber spinner pixels inside the pill, none outside it
    const uint8_t *px = CGBitmapContextGetData(ctx);
    size_t white = 0, amber = 0, outside = 0;
    for (size_t y = 0; y < ph; y++)
        for (size_t x = 0; x < pw; x++) {
            const uint8_t *p = px + (y * pw + x) * 4; // BGRA, row 0 on top
            const bool is_white = p[0] > 230 && p[1] > 230 && p[2] > 230, is_amber = p[2] > 200 && p[1] > 150 && p[0] < 110;
            const bool in = x / scale >= f.origin.x && x / scale <= CGRectGetMaxX(f) && (ph - 1 - y) / scale >= bottom - 1 &&
                            (ph - 1 - y) / scale <= bottom + f.size.height;
            if (in) white += is_white, amber += is_amber;
            else outside += is_white || is_amber;
        }
    CHECK(white > 100 && amber > 20 && outside == 0);
    if (dir) save(ctx, dir, what);
    CGContextRelease(ctx);

    // hidden: no change of layout, and gone from the tree's shown state
    memset(&v, 0, sizeof(v));
    CHECK(notice_apply(n, &v, host, scale));
    CHECK(n->shown_over == nil && n->root.opacity == 0);
}

int main(int argc, char **argv) {
    const char *dir = argc > 1 ? argv[1] : NULL;
    @autoreleasepool {
        const ps4_compile_counts few = {.in_flight = 7}, waiting = {.in_flight = 128, .draws_waiting = 9};
        const ps4_compile_counts warm = {.warm_done = 412, .warm_total = 1380};
        const ps4_compile_counts warm_live = {.in_flight = 12, .warm_done = 1001, .warm_total = 1380};
        const struct { const char *name; CGFloat w, h; } sizes[] = {
            {"small", 454, 255}, {"test", 605, 340}, {"window", 1037, 583}, {"full", 1728, 1117}};
        for (int i = 0; i < 4; i++) {
            char name[64];
            snprintf(name, sizeof(name), "%s_badge", sizes[i].name);
            one(name, few, sizes[i].w, sizes[i].h, false, dir);
            snprintf(name, sizeof(name), "%s_badge_waiting", sizes[i].name);
            one(name, waiting, sizes[i].w, sizes[i].h, false, dir);
            snprintf(name, sizeof(name), "%s_card", sizes[i].name);
            one(name, warm, sizes[i].w, sizes[i].h, false, dir);
            snprintf(name, sizeof(name), "%s_card_live", sizes[i].name);
            one(name, warm_live, sizes[i].w, sizes[i].h, false, dir);
        }
        one("flipped_badge", few, 1037, 583, true, dir);
    }
    if (!fails) puts("compile_notice_render: OK");
    return fails != 0;
}
