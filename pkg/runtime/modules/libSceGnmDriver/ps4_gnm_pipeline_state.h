// SPDX-License-Identifier: GPL-2.0-or-later
/*
 * PS4Recomp - the state of a render pipeline as bytes: the renderer's stable pipeline key
 * (ps4_gnm_draw.mm GetGfxPipeline), which names the two shaders by their MSL hashes and holds
 * everything else the pipeline is made of. The renderer records the key of every pipeline it builds
 * (<title cache>/msl/pipelines.rec), so that the pipelines can be built again before play
 * (ps4_gnm_prepare.h) on a machine, OS or GPU whose pipeline archive is empty.
 *
 * Key (little-endian): u64 vertex MSL hash, u64 pixel MSL hash (0: none); for each of 8 colour
 * targets u32 format, and unless that is 0 u32 write mask, u32 blend[7] (enable, source RGB,
 * destination RGB, operation RGB, the same for alpha); u32 depth format, u32 samples, u32 alpha to
 * coverage, u32 rasterizer discard; per vertex attribute u32 format, offset, buffer, stride, step
 * function, step rate, location. A compute pipeline's is u64 MSL hash, u64 threads per threadgroup.
 * pipelines.rec: {u32 bytes, key}*.
 */
#pragma once

#import <Metal/Metal.h>

#include <cstdint>
#include <cstring>
#include <string>
#include <vector>

#include "ps4_gnm_vertex_layout.h"

namespace ps4gnm_pipeline_state {

struct Color {
    uint32_t format = 0, write_mask = 0, blend[7] = {};
};
struct Attribute {
    uint32_t format, offset, buffer, stride, step_fn, step_rate, location;
};
struct State {
    uint64_t vs = 0, ps = 0;
    Color colors[8];
    uint32_t depth_format = 0, samples = 1, alpha_to_coverage = 0, discard = 0;
    std::vector<Attribute> attributes;
};

constexpr size_t kComputeKeyBytes = 16;

// The hash under which the pipeline archive and the list of known pipelines hold a pipeline (a
// render key's, or a compute key's): FNV-1a as the renderer's Fnv.
inline uint64_t StableHash(const void* key, size_t n) {
    uint64_t h = n == kComputeKeyBytes ? 0x5ca1ab1e5ca1ab1eull : 1469598103934665603ull;
    const uint8_t* p = (const uint8_t*)key;
    for (size_t i = 0; i < n; ++i) {
        h ^= p[i];
        h *= 1099511628211ull;
    }
    return h;
}

// False if the bytes are not a render pipeline's key.
inline bool Parse(const void* bytes, size_t n, State* out) {
    const uint8_t* p = (const uint8_t*)bytes;
    const uint8_t* const end = p + n;
    const auto take = [&](void* dst, size_t k) {
        if ((size_t)(end - p) < k) return false;
        memcpy(dst, p, k);
        p += k;
        return true;
    };
    if (!take(&out->vs, 8) || !take(&out->ps, 8)) return false;
    for (Color& c : out->colors) {
        c = Color{};
        if (!take(&c.format, 4)) return false;
        if (c.format && (!take(&c.write_mask, 4) || !take(c.blend, sizeof(c.blend)))) return false;
    }
    if (!take(&out->depth_format, 4) || !take(&out->samples, 4) || !take(&out->alpha_to_coverage, 4) ||
        !take(&out->discard, 4))
        return false;
    out->attributes.clear();
    if ((size_t)(end - p) % sizeof(Attribute)) return false;
    for (Attribute a; take(&a, sizeof(a));) out->attributes.push_back(a);
    return out->vs != 0 && out->samples >= 1 && out->samples <= 8 && out->attributes.size() <= 31;
}

inline bool IsIntegerFormat(MTLPixelFormat f) {
    return f == MTLPixelFormatR32Uint || f == MTLPixelFormatR32Sint || f == MTLPixelFormatRG32Uint ||
           f == MTLPixelFormatRGBA32Uint || f == MTLPixelFormatR16Uint || f == MTLPixelFormatRGBA16Uint ||
           f == MTLPixelFormatR8Uint || f == MTLPixelFormatRGBA8Uint || f == MTLPixelFormatRG16Uint ||
           f == MTLPixelFormatRG8Uint;
}

// The descriptor GetGfxPipeline makes for this state.
inline MTLRenderPipelineDescriptor* Describe(const State& s, id<MTLFunction> vs, id<MTLFunction> ps) {
    MTLRenderPipelineDescriptor* d = [MTLRenderPipelineDescriptor new];
    d.vertexFunction = vs;
    d.fragmentFunction = ps;
    for (int i = 0; i < 8; ++i) {
        const Color& c = s.colors[i];
        if (!c.format) continue;
        MTLRenderPipelineColorAttachmentDescriptor* ca = d.colorAttachments[i];
        ca.pixelFormat = (MTLPixelFormat)c.format;
        ca.writeMask = (MTLColorWriteMask)c.write_mask;
        ca.blendingEnabled = c.blend[0] != 0;
        if (c.blend[0]) {
            ca.sourceRGBBlendFactor = (MTLBlendFactor)c.blend[1];
            ca.destinationRGBBlendFactor = (MTLBlendFactor)c.blend[2];
            ca.rgbBlendOperation = (MTLBlendOperation)c.blend[3];
            ca.sourceAlphaBlendFactor = (MTLBlendFactor)c.blend[4];
            ca.destinationAlphaBlendFactor = (MTLBlendFactor)c.blend[5];
            ca.alphaBlendOperation = (MTLBlendOperation)c.blend[6];
        }
        if (IsIntegerFormat(ca.pixelFormat)) ca.blendingEnabled = NO;
    }
    if (s.depth_format) {
        const MTLPixelFormat f = (MTLPixelFormat)s.depth_format;
        d.depthAttachmentPixelFormat = f;
        if (f == MTLPixelFormatDepth32Float_Stencil8 || f == MTLPixelFormatStencil8 || f == MTLPixelFormatX32_Stencil8)
            d.stencilAttachmentPixelFormat = f;
    }
    d.rasterSampleCount = s.samples;
    d.alphaToCoverageEnabled = s.alpha_to_coverage != 0;
    d.rasterizationEnabled = !s.discard;
    if (!s.attributes.empty()) {
        MTLVertexDescriptor* vd = [MTLVertexDescriptor vertexDescriptor];
        for (const Attribute& a : s.attributes) {
            vd.attributes[a.location].format = (MTLVertexFormat)a.format;
            vd.attributes[a.location].offset = a.offset;
            vd.attributes[a.location].bufferIndex = a.buffer;
            ps4gnm_vertex::SetLayout(vd.layouts[a.buffer], a.stride, (MTLVertexStepFunction)a.step_fn, a.step_rate);
        }
        d.vertexDescriptor = vd;
    }
    return d;
}

// The keys of a pipelines.rec file's bytes; a cut-off last record is ignored.
inline std::vector<std::string> Records(const uint8_t* data, size_t n) {
    std::vector<std::string> out;
    for (size_t at = 0; n - at >= 4;) {
        uint32_t k;
        memcpy(&k, data + at, 4);
        if (k > 4096 || k > n - at - 4) break;
        out.emplace_back((const char*)data + at + 4, k);
        at += 4 + k;
    }
    return out;
}

} // namespace ps4gnm_pipeline_state
