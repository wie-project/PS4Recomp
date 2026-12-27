// Host test of the frame generation GPU part (pkg/runtime/modules/libSceVideoOut/ps4_framegen_metal.m) on synthetic
// frames (textured noise + edges, 1920x1080): the motion search finds a pan / a diagonal pan / no motion to within
// 0.5 working pixels, the generated frame of a pan is far closer to the true middle frame than either input or
// their blend, the first frame after a cut gives nothing, interpolate:false keeps the ring and gives nothing,
// a size change starts a new history. Needs a Metal device with MetalFX frame interpolation (macOS 26+): without
// one it prints SKIP and exits 77. Built and run by TestMetalFrameGen (pkg/runtime/framegen_gpu_darwin_test.go).
#import <Metal/Metal.h>
#include <math.h>
#include <stdio.h>
#include <stdlib.h>
#include "ps4_framegen.h"
#import "ps4_framegen_metal.h"

static id<MTLDevice> dev;
static id<MTLCommandQueue> q;
static int fails;
#define CHECK(c)                                                                                                       \
    do {                                                                                                               \
        if (!(c)) {                                                                                                    \
            fprintf(stderr, "FAIL %s:%d: %s\n", __FILE__, __LINE__, #c);                                               \
            fails++;                                                                                                   \
        }                                                                                                              \
    } while (0)

// a deterministic picture: value noise at 3 scales + a few hard edges, evaluated at (x, y) (float px)
static float hashf(int x, int y) {
    uint32_t h = (uint32_t)x * 374761393u + (uint32_t)y * 668265263u;
    h = (h ^ (h >> 13)) * 1274126177u;
    return (float)((h ^ (h >> 16)) & 0xffff) / 65535.0f;
}
static float noise(float x, float y, float s) {
    x /= s;
    y /= s;
    const int xi = (int)floorf(x), yi = (int)floorf(y);
    const float fx = x - xi, fy = y - yi;
    const float a = hashf(xi, yi), b = hashf(xi + 1, yi), c = hashf(xi, yi + 1), d = hashf(xi + 1, yi + 1);
    return (a * (1 - fx) + b * fx) * (1 - fy) + (c * (1 - fx) + d * fx) * fy;
}
static void picture(uint8_t *bgra, int w, int h, float dx, float dy) {
    for (int y = 0; y < h; y++)
        for (int x = 0; x < w; x++) {
            const float u = x - dx, v = y - dy;
            float l = 0.45f * noise(u, v, 24) + 0.35f * noise(u, v, 7) + 0.2f * noise(u, v, 2.5f);
            if (fmodf(fabsf(u) + 1000.0f, 160.0f) < 6.0f) l = 0.95f;
            uint8_t *p = bgra + ((size_t)y * w + x) * 4;
            p[0] = (uint8_t)(l * 200);
            p[1] = (uint8_t)(l * 255);
            p[2] = (uint8_t)(255 - l * 180);
            p[3] = 255;
        }
}

static id<MTLTexture> upload(int w, int h, float dx, float dy) {
    uint8_t *b = malloc((size_t)w * h * 4);
    picture(b, w, h, dx, dy);
    MTLTextureDescriptor *td = [MTLTextureDescriptor texture2DDescriptorWithPixelFormat:MTLPixelFormatBGRA8Unorm width:w height:h mipmapped:NO];
    td.storageMode = MTLStorageModeShared;
    td.usage = MTLTextureUsageShaderRead;
    id<MTLTexture> t = [dev newTextureWithDescriptor:td];
    [t replaceRegion:MTLRegionMake2D(0, 0, w, h) mipmapLevel:0 withBytes:b bytesPerRow:w * 4];
    free(b);
    return t;
}

static void *download(id<MTLTexture> t, size_t bpp) {
    MTLTextureDescriptor *td = [MTLTextureDescriptor texture2DDescriptorWithPixelFormat:t.pixelFormat width:t.width height:t.height mipmapped:NO];
    td.storageMode = MTLStorageModeShared;
    id<MTLTexture> s = [dev newTextureWithDescriptor:td];
    id<MTLCommandBuffer> cb = [q commandBuffer];
    id<MTLBlitCommandEncoder> b = [cb blitCommandEncoder];
    [b copyFromTexture:t toTexture:s];
    [b endEncoding];
    [cb commit];
    [cb waitUntilCompleted];
    void *o = malloc(t.width * t.height * bpp);
    [s getBytes:o bytesPerRow:t.width * bpp fromRegion:MTLRegionMake2D(0, 0, t.width, t.height) mipmapLevel:0];
    return o;
}

static double psnr(const uint8_t *a, const uint8_t *b, int w, int h) {
    double se = 0;
    long n = 0;
    for (int y = 48; y < h - 48; y++)
        for (int x = 48; x < w - 48; x++)
            for (int c = 0; c < 3; c++) {
                const double d = (double)a[((size_t)y * w + x) * 4 + c] - b[((size_t)y * w + x) * 4 + c];
                se += d * d;
                n++;
            }
    return 10 * log10(255.0 * 255.0 / (se / n + 1e-9));
}

static id<MTLTexture> step(PS4FrameGen *g, id<MTLTexture> src, bool cut, bool interp, bool reset) {
    id<MTLCommandBuffer> cb = [q commandBuffer];
    id<MTLTexture> r = [g encode:cb source:src cut:cut interpolate:interp resetHistory:reset deltaTime:0.05f];
    [cb commit];
    [cb waitUntilCompleted];
    CHECK(cb.status == MTLCommandBufferStatusCompleted);
    return r;
}

// mean motion in the middle half (working pixels, prev - cur)
static void mean_motion(PS4FrameGen *g, double *mx, double *my) {
    __fp16 *mv = download(g.motion, 4);
    const int w = (int)g.width, h = (int)g.height;
    double sx = 0, sy = 0;
    int n = 0;
    for (int y = h / 4; y < 3 * h / 4; y += 4)
        for (int x = w / 4; x < 3 * w / 4; x += 4) {
            sx += mv[((size_t)y * w + x) * 2];
            sy += mv[((size_t)y * w + x) * 2 + 1];
            n++;
        }
    free(mv);
    *mx = sx / n;
    *my = sy / n;
}

// a pan of (dx, dy) source px per frame: A at -d/2, B at +d/2, truth at 0; history warmed with alternating frames
static void pan_case(PS4FrameGen *g, float dx, float dy, bool check_quality) {
    const int W = 1920, H = 1080;
    id<MTLTexture> a = upload(W, H, -dx / 2, -dy / 2), b = upload(W, H, dx / 2, dy / 2), t = upload(W, H, 0, 0);
    id<MTLTexture> gen = nil;
    step(g, a, true, true, false);
    for (int i = 0; i < 4; i++) {
        gen = step(g, b, false, true, i == 0);
        if (i < 3) step(g, a, false, true, false);
    }
    CHECK(gen != nil && gen.width == W && gen.height == H); // shown at the source size
    double mx, my;
    mean_motion(g, &mx, &my);
    const double s = (double)g.width / W;
    printf("pan (%.0f,%.0f): motion (%.2f,%.2f) want (%.2f,%.2f)\n", dx, dy, mx, my, -dx * s, -dy * s);
    CHECK(fabs(mx + dx * s) < 0.5 && fabs(my + dy * s) < 0.5);
    if (!check_quality || !gen) return;
    // the truth at the working size through a fresh generator's resize
    PS4FrameGen *tg = [PS4FrameGen frameGenWithDevice:dev lines:720 why:NULL];
    step(tg, t, true, true, false);
    uint8_t *G = download(g.generated, 4), *T = download(tg.current, 4), *A = download(g.previous, 4), *B = download(g.current, 4);
    const int w = (int)g.width, h = (int)g.height;
    uint8_t *M = malloc((size_t)w * h * 4);
    for (size_t i = 0; i < (size_t)w * h * 4; i++) M[i] = (uint8_t)((A[i] + B[i] + 1) / 2);
    const double pg = psnr(G, T, w, h), pa = psnr(A, T, w, h), pb = psnr(B, T, w, h), pm = psnr(M, T, w, h);
    printf("  PSNR vs the middle frame: generated %.1f, blend %.1f, A %.1f, B %.1f dB\n", pg, pm, pa, pb);
    CHECK(pg > pm + 10.0 && pg > pa + 10.0 && pg > pb + 10.0);
    // the shown (source-size) picture against the truth at the source size: the resize keeps the quality
    uint8_t *GF = download(gen, 4), *TF = download(t, 4);
    const double pf = psnr(GF, TF, W, H);
    printf("  source size: generated %.1f dB vs the middle frame\n", pf);
    CHECK(pf > pm + 10.0);
    free(GF);
    free(TF);
    free(G);
    free(T);
    free(A);
    free(B);
    free(M);
}


// MetalFX keeps its own history: after a frame it did not evaluate, an evaluation without a reset makes a
// wrong picture (probe 12-26). With ps4_fg_history (reset after a skip, 2 warm-up evaluations hidden) every
// picture that would be shown is close to the true middle frame.
static void skip_case(void) {
    PS4FrameGen *g = [PS4FrameGen frameGenWithDevice:dev lines:720 why:NULL];
    PS4FrameGen *tg = [PS4FrameGen frameGenWithDevice:dev lines:720 why:NULL];
    const char *pat = "11111011011111";
    ps4_fg_history h = {0, 0, 0};
    int shown = 0;
    for (int i = 0; pat[i]; i++) {
        int reset = 0;
        const int ev = ps4_fg_history_frame(&h, i == 0, pat[i] == '1', &reset);
        id<MTLTexture> gen = step(g, upload(1920, 1080, 12.0f * i, 0), i == 0, ev, reset);
        if (!gen || !ps4_fg_history_showable(&h)) continue;
        step(tg, upload(1920, 1080, 12.0f * i - 6.0f, 0), true, true, false);
        CHECK(gen.width == 1920 && gen.height == 1080);
        uint8_t *G = download(g.generated, 4), *T = download(tg.current, 4);
        const double p = psnr(G, T, 1280, 720);
        printf("skip pattern frame %d: generated vs middle %.1f dB\n", i, p);
        CHECK(p > 35.0);
        shown++;
        free(G);
        free(T);
    }
    CHECK(shown == 3); // frames 4 | 12 13 (each reset: 3 warm-up evaluations hidden)
}

int main(void) {
    @autoreleasepool {
        dev = MTLCreateSystemDefaultDevice();
        q = [dev newCommandQueue];
        const char *why = NULL;
        PS4FrameGen *g = [PS4FrameGen frameGenWithDevice:dev lines:720 why:&why];
        if (!g) {
            printf("SKIP framegen_gpu_unit: %s\n", why ? why : "no device");
            return 77;
        }
        // the first frame after a cut: nothing to interpolate from
        id<MTLTexture> a = upload(1920, 1080, 0, 0);
        CHECK(step(g, a, true, true, true) == nil);
        CHECK(g.width == 1280 && g.height == 720);
        pan_case(g, 12, 0, true);
        pan_case(g, 18, 9, true);
        pan_case(g, 40, 0, false); // larger than the finer levels' reach: found by the coarse level
        pan_case(g, 0, 0, false);  // a still picture: zero motion
        skip_case();
        // interpolate:false: ring only (the frame becomes the previous one), nothing generated
        id<MTLTexture> b = upload(1920, 1080, 6, 0);
        CHECK(step(g, b, false, false, false) == nil);
        uint8_t *C = download(g.current, 4);
        PS4FrameGen *tg = [PS4FrameGen frameGenWithDevice:dev lines:720 why:NULL];
        step(tg, b, true, true, false);
        uint8_t *R = download(tg.current, 4);
        CHECK(psnr(C, R, 1280, 720) > 60.0);
        free(C);
        free(R);
        // a size change: a new history (the first frame at the new size gives nothing)
        id<MTLTexture> small = upload(1440, 1080, 0, 0); // 4:3: 720x540 instead of 960x540
        PS4FrameGen *g2 = [PS4FrameGen frameGenWithDevice:dev lines:540 why:NULL];
        CHECK(step(g2, a, true, true, true) == nil);
        CHECK(step(g2, a, false, true, true) != nil);
        PS4FrameGen *g3 = [PS4FrameGen frameGenWithDevice:dev lines:720 why:NULL]; // source = working size: no copy
        id<MTLTexture> s720 = upload(1280, 720, 0, 0);
        step(g3, s720, true, true, true);
        id<MTLTexture> r3 = step(g3, s720, false, true, true);
        CHECK(r3 != nil && r3 == g3.generated);
        CHECK(step(g2, small, false, true, false) == nil && g2.width == 720 && g2.height == 540);
        CHECK(g.mib > 1.0 && g.mib < 200.0);
        printf("memory %.1f MiB\n", g.mib);
    }
    if (fails) {
        printf("FAIL framegen_gpu_unit (%d)\n", fails);
        return 1;
    }
    printf("PASS framegen_gpu_unit\n");
    return 0;
}
