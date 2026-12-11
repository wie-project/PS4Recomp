// SPDX-License-Identifier: GPL-2.0-or-later
// PS4Recomp - the Metal compile options of translated shaders, shared by the renderer (ps4_gnm_draw.mm)
// and the offline preparation (ps4_gnm_prepare.mm): the library store's configuration is derived from
// them (ps4gnm_lib_store::OptionsTag), so both must use the same ones.
#pragma once

#import <Metal/Metal.h>

#include "ps4_gnm_shader_math.h"

namespace ps4gnm {

// msl: the text to compile. One marked for relaxed maths (ps4_gnm_shader_math.h) gets it: the mark is
// in the text's hash, so the store's configuration (of no text) is the same for both.
inline MTLCompileOptions* ShaderCompileOptions(const char* msl = nullptr) {
    MTLCompileOptions* opt = [MTLCompileOptions new];
    if (@available(macOS 15.0, *))
        if (HasRelaxedMath(msl)) {
            opt.mathMode = MTLMathModeRelaxed;
            opt.mathFloatingPointFunctions = MTLMathFloatingPointFunctionsFast;
            opt.preserveInvariance = YES;
            opt.enableLogging = YES;
            return opt;
        }
    // Kept as before (not mathMode): the options are part of the system Metal cache's key, so a
    // different spelling of the same options could make the player's cache miss once.
#pragma clang diagnostic push
#pragma clang diagnostic ignored "-Wdeprecated-declarations"
    opt.fastMathEnabled = NO;
#pragma clang diagnostic pop
    opt.preserveInvariance = YES;
    if (@available(macOS 15.0, *)) opt.enableLogging = YES; // the loop budget's message
    return opt;
}

} // namespace ps4gnm
