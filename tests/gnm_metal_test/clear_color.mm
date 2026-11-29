// SPDX-License-Identifier: GPL-2.0-or-later
// Native regression: a fast clear of an 8-bit sRGB attachment must decode. DRIVECLUB accumulates its
// sun shadow mask into an R8 sRGB target that it fast clears to 0 each frame; the clear was taken
// but never applied (ClearColorFor returned false), so the mask kept its old "fully lit" value and
// no cascade ever darkened it: no tree shadows on the track.
#import <Metal/Metal.h>
#include <cmath>
#include <cstdio>
#include <cstdlib>
#include "ps4_gnm_clear_color.h"

using ps4gnm_clear::ClearColorFor;

static void Check(bool ok, const char* message) {
    if (!ok) {
        fprintf(stderr, "FAIL: %s\n", message);
        exit(1);
    }
}

static bool Near(double a, double b) { return fabs(a - b) < 1e-4; }

int main(void) {
    MTLClearColor c{};
    Check(ClearColorFor(MTLPixelFormatR8Unorm_sRGB, 0x00, 0, &c), "R8 sRGB clear 0 decodes");
    Check(Near(c.red, 0.0) && Near(c.alpha, 1.0), "R8 sRGB raw 0 clears to 0");
    Check(ClearColorFor(MTLPixelFormatR8Unorm_sRGB, 0xFF, 0, &c) && Near(c.red, 1.0), "R8 sRGB raw 255 clears to 1");
    // raw 0x80 is the sRGB-encoded value 128/255; Metal wants the linear value (about 0.2159)
    Check(ClearColorFor(MTLPixelFormatR8Unorm_sRGB, 0x80, 0, &c) && Near(c.red, 0.21586), "R8 sRGB raw 128 is linearised");
    Check(ClearColorFor(MTLPixelFormatRG8Unorm_sRGB, 0xFF00, 0, &c) && Near(c.red, 0.0) && Near(c.green, 1.0),
          "RG8 sRGB channels");
    Check(ClearColorFor(MTLPixelFormatR8Unorm, 0x80, 0, &c) && Near(c.red, 128 / 255.0), "R8 unorm stays linear");
    // DCC fills: Hogwarts Legacy clears its translucency target by filling its DCC with 0x40404040;
    // ignored, the target kept alpha 0 and the composite multiplied the whole scene by it.
    using ps4gnm_clear::DccClearColorFor;
    const MTLPixelFormat f = MTLPixelFormatRGBA16Float;
    const uint32_t codes[4] = {0x00000000u, 0x40404040u, 0x80808080u, 0xC0C0C0C0u};
    for (int i = 0; i < 4; ++i) {
        Check(DccClearColorFor(f, codes[i], 0x12345678u, 0x9abcdef0u, &c), "DCC clear code decodes");
        Check(c.red == (i >> 1) && c.green == c.red && c.blue == c.red && c.alpha == (i & 1), "DCC clear code color");
    }
    Check(DccClearColorFor(f, 0x20202020u, 0, 0x3c000000u, &c) && c.red == 0 && c.alpha == 1, "DCC register color");
    Check(!DccClearColorFor(f, 0xFFFFFFFFu, 0, 0, &c) && !DccClearColorFor(f, 0x40404041u, 0, 0, &c),
          "not a DCC clear");
    puts("clear colors: 8-bit sRGB fast clears decode and are linearised");
    return 0;
}
