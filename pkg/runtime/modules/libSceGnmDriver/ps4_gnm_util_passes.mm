// SPDX-License-Identifier: GPL-2.0-or-later
// PS4Recomp - utility shaders and the full-screen helper pass (ps4_gnm_util_passes.h).
#include "ps4_gnm_util_passes.h"

namespace ps4gnm {

id<MTLTexture> PresentTextureView(id<MTLTexture> src, uint32_t pixel_format) {
    MTLPixelFormat f = src.pixelFormat;
    MTLPixelFormat lin = f == MTLPixelFormatBGRA8Unorm_sRGB ? MTLPixelFormatBGRA8Unorm
                         : f == MTLPixelFormatRGBA8Unorm_sRGB ? MTLPixelFormatRGBA8Unorm : f;
    // Storage-image UINT/SINT is a shader interpretation, not the display format.
    // Sampling an integer texture as texture2d<float> gives zero on Metal.
    if (f == MTLPixelFormatRGBA8Uint || f == MTLPixelFormatRGBA8Sint) {
        if (pixel_format == 0x80000000u) lin = MTLPixelFormatBGRA8Unorm;
        else if (pixel_format == 0x80002200u) lin = MTLPixelFormatRGBA8Unorm;
    }
    const bool swap_rb = f == MTLPixelFormatRGB10A2Unorm && (pixel_format & 0xFF000000u) == 0x88000000u;
    if (swap_rb) {
        const MTLTextureSwizzleChannels sw = MTLTextureSwizzleChannelsMake(
            MTLTextureSwizzleBlue, MTLTextureSwizzleGreen, MTLTextureSwizzleRed, MTLTextureSwizzleAlpha);
        return [src newTextureViewWithPixelFormat:lin textureType:MTLTextureType2D
                                          levels:NSMakeRange(0, 1) slices:NSMakeRange(0, 1) swizzle:sw];
    }
    if (lin != f || src.textureType != MTLTextureType2D)
        return [src newTextureViewWithPixelFormat:lin textureType:MTLTextureType2D
                                          levels:NSMakeRange(0, 1) slices:NSMakeRange(0, 1)];
    return src;
}

const char* const kGnmUtilMsl = R"(
#include <metal_stdlib>
using namespace metal;
struct VOut { float4 pos [[position]]; };
vertex VOut present_vs(uint vid [[vertex_id]]) {
    VOut o;
    float2 uv = float2((vid << 1) & 2, vid & 2);
    o.pos = float4(uv * 2.0 - 1.0, 0.0, 1.0);
    return o;
}
constant uint kSampleOrder [[function_constant(0)]]; // SampleOrderOfQuad
static uint sample_at(uint2 p, uint s) { return s ^ ((kSampleOrder >> (8 * ((p.x & 1) + 2 * (p.y & 1)) + 2 * (s & 3))) & 3); }
struct DepthOutC { float depth [[depth(any)]]; };
fragment float4 depth2color_ms_fs(VOut in [[stage_in]], uint sid [[sample_id]], depth2d_ms<float> src [[texture(0)]]) {
    uint2 p = min(uint2(in.pos.xy), uint2(src.get_width() - 1, src.get_height() - 1));
    return float4(src.read(p, sample_at(p, sid)), 0.0, 0.0, 1.0);
}
fragment DepthOutC depth_from_color_fs(VOut in [[stage_in]], texture2d<float> src [[texture(0)]]) {
    uint2 p = min(uint2(in.pos.xy), uint2(src.get_width() - 1, src.get_height() - 1));
    DepthOutC o;
    o.depth = src.read(p).r;
    return o;
}
fragment float4 eqaa_resolve_f(VOut in [[stage_in]], texture2d_ms<float> src [[texture(0)]]) {
    return src.read(uint2(in.pos.xy), sample_at(uint2(in.pos.xy), 0));
}
fragment uint4 eqaa_resolve_u(VOut in [[stage_in]], texture2d_ms<uint> src [[texture(0)]]) {
    return src.read(uint2(in.pos.xy), sample_at(uint2(in.pos.xy), 0));
}
fragment int4 eqaa_resolve_i(VOut in [[stage_in]], texture2d_ms<int> src [[texture(0)]]) {
    return src.read(uint2(in.pos.xy), sample_at(uint2(in.pos.xy), 0));
}
fragment float4 eqaa_spread_f(VOut in [[stage_in]], texture2d<float> src [[texture(0)]]) {
    return src.read(uint2(in.pos.xy));
}
fragment uint4 eqaa_spread_u(VOut in [[stage_in]], texture2d<uint> src [[texture(0)]]) {
    return src.read(uint2(in.pos.xy));
}
fragment int4 eqaa_spread_i(VOut in [[stage_in]], texture2d<int> src [[texture(0)]]) {
    return src.read(uint2(in.pos.xy));
}
fragment float4 eqaa_reorder_f(VOut in [[stage_in]], uint s [[sample_id]], texture2d_ms<float> src [[texture(0)]]) {
    return src.read(uint2(in.pos.xy), sample_at(uint2(in.pos.xy), s));
}
fragment uint4 eqaa_reorder_u(VOut in [[stage_in]], uint s [[sample_id]], texture2d_ms<uint> src [[texture(0)]]) {
    return src.read(uint2(in.pos.xy), sample_at(uint2(in.pos.xy), s));
}
fragment int4 eqaa_reorder_i(VOut in [[stage_in]], uint s [[sample_id]], texture2d_ms<int> src [[texture(0)]]) {
    return src.read(uint2(in.pos.xy), sample_at(uint2(in.pos.xy), s));
}
struct StencilOut { uint stencil [[stencil]]; };
fragment StencilOut stencil_from_color_fs(VOut in [[stage_in]], texture2d<uint> src [[texture(0)]]) {
    uint2 p = min(uint2(in.pos.xy), uint2(src.get_width() - 1, src.get_height() - 1));
    StencilOut o;
    o.stencil = src.read(p).r;
    return o;
}
struct DepthOut { float depth [[depth(any)]]; };
fragment DepthOut depth_from_ms_fs(VOut in [[stage_in]], depth2d_ms<float> src [[texture(0)]]) {
    uint2 p = min(uint2(in.pos.xy), uint2(src.get_width() - 1, src.get_height() - 1));
    DepthOut o;
    o.depth = src.read(p, sample_at(p, 0));
    return o;
}
fragment DepthOut depth_to_ms_fs(VOut in [[stage_in]], depth2d<float> src [[texture(0)]]) {
    uint2 p = min(uint2(in.pos.xy), uint2(src.get_width() - 1, src.get_height() - 1));
    DepthOut o;
    o.depth = src.read(p);
    return o;
}
fragment float4 depth2color_fs(VOut in [[stage_in]], depth2d<float> src [[texture(0)]]) {
    uint2 p = min(uint2(in.pos.xy), uint2(src.get_width() - 1, src.get_height() - 1));
    return float4(src.read(p), 0.0, 0.0, 1.0);
}
// GPU texture upload: linear element i <- tiled element at byte offset map[i]
kernel void detile_gather(device const uchar* src [[buffer(0)]], device uchar* dst [[buffer(1)]],
                          device const uint* map [[buffer(2)]], constant uint4& p [[buffer(3)]],
                          uint i [[thread_position_in_grid]]) {
    if (i >= p.y) return;
    const uint o = map[i];
    if (o == 0xffffffffu) return;
    const uint bpe = p.x;
    const ulong d = ulong(i) * bpe;
    switch (bpe) {
    case 1: dst[d] = src[o]; break;
    case 2: *(device ushort*)(dst + d) = *(device const ushort*)(src + o); break;
    case 4: *(device uint*)(dst + d) = *(device const uint*)(src + o); break;
    case 8: *(device uint2*)(dst + d) = *(device const uint2*)(src + o); break;
    case 16: *(device uint4*)(dst + d) = *(device const uint4*)(src + o); break;
    default: for (uint k = 0; k < bpe; ++k) dst[d + k] = src[o + k]; break;
    }
}
// Indirect quad-list draws (ps4_gnm_draw.mm, EncodeQuadListIndirect). The guest's argument
// record: indexed {count, instances, start index, base vertex, start instance}, non-indexed
// {count, instances, start vertex, start instance}.
// quad_list_prep (one thread) writes the triangle-list draw's
// MTLDrawIndexedPrimitivesIndirectArguments; the record's base vertex (non-indexed: start vertex)
// and start instance only where flags say the CP writes them to the fetch shader's SGPRs,
// otherwise the draw's own offsets. Indexed: the quads stop at the first one wholly at or past
// max_index; their count / 4 * 6 indices go to the draw's region of the pool (region, in indices:
// reserved by the CPU for the worst case of max_index, so they always fit), indexStart is the
// region, and `conv` gets the threadgroup count (64 quads per group) and {region, quads, first
// index} for quad_list_indices. Non-indexed: the shared pattern of cap_quads quads; a draw past it
// draws nothing and is recorded in `need` ([0] the largest count, [1] such draws).
struct QuadIndirectParams {
    uint flags; // 1: indexed, 2: 32-bit indices, 4: base vertex from the record, 8: start instance from it
    uint max_index;
    uint cap_quads;
    uint base_vertex, base_instance; // otherwise
    uint region;                     // indices
    uint pad[2];
};
kernel void quad_list_prep(device const uint* rec [[buffer(0)]], device uint* args [[buffer(1)]],
                           device uint* conv [[buffer(2)]], device atomic_uint* need [[buffer(3)]],
                           constant QuadIndirectParams& p [[buffer(4)]], uint tid [[thread_position_in_grid]]) {
    if (tid != 0) return;
    const bool indexed = (p.flags & 1) != 0;
    const uint start = indexed ? rec[2] : 0;
    uint quads = rec[0] / 4, at = 0;
    if (indexed) {
        const uint avail = p.max_index > start ? p.max_index - start : 0;
        quads = min(quads, (avail + 3) / 4); // at most (max_index + 3) / 4: the region's worst case
        at = p.region;
        conv[0] = (quads + 63) / 64;
        conv[1] = 1;
        conv[2] = 1;
        conv[4] = at;
        conv[5] = quads;
        conv[6] = start;
    } else if (quads > p.cap_quads) {
        atomic_fetch_max_explicit(&need[0], quads, memory_order_relaxed);
        atomic_fetch_add_explicit(&need[1], 1u, memory_order_relaxed);
        quads = 0;
    }
    args[0] = quads * 6;
    args[1] = rec[1];
    args[2] = at;
    args[3] = (p.flags & 4) != 0 ? (indexed ? rec[3] : rec[2]) : p.base_vertex;
    args[4] = (p.flags & 8) != 0 ? (indexed ? rec[4] : rec[3]) : p.base_instance;
}
// quad q: indices start + 4q .. + 3 of the guest's index buffer (one at or past max_index reads 0)
// as triangles 0 1 2 and 0 2 3, at pool index at + 6q.
kernel void quad_list_indices(device const uint* conv [[buffer(0)]], device const uchar* src [[buffer(1)]],
                              device uint* dst [[buffer(2)]], constant QuadIndirectParams& p [[buffer(3)]],
                              uint q [[thread_position_in_grid]]) {
    const uint at = conv[4], quads = conv[5], start = conv[6];
    if (q >= quads) return;
    uint v[4];
    for (uint k = 0; k < 4; ++k) {
        const uint i = start + 4 * q + k;
        v[k] = i >= p.max_index ? 0u
             : (p.flags & 2) != 0 ? ((device const uint*)src)[i]
                                  : uint(((device const ushort*)src)[i]);
    }
    device uint* d = dst + at + 6 * q;
    d[0] = v[0];
    d[1] = v[1];
    d[2] = v[2];
    d[3] = v[0];
    d[4] = v[2];
    d[5] = v[3];
}
// Indirect RectList draws (ps4_gnm_rectlist.h): the guest's non-indexed record {count, instances,
// start vertex, start instance} as the arguments of the capture and the expansion draw and the
// capture's layout. An incomplete last rectangle is dropped. A draw whose vertices do not fit the
// capture buffer draws nothing and is counted in `overflow`.
struct RectIndirectParams {
    uint flags; // 1: start vertex from the record, 2: start instance from it
    uint vertex_start, base_instance; // otherwise
    uint max_vertices;
};
kernel void rect_list_prep(device const uint* rec [[buffer(0)]], device uint* out [[buffer(1)]],
                           device atomic_uint* overflow [[buffer(2)]], constant RectIndirectParams& p [[buffer(3)]],
                           uint tid [[thread_position_in_grid]]) {
    if (tid != 0) return;
    const uint n = rec[0] - rec[0] % 3;
    uint inst = rec[1];
    if (n == 0) inst = 0; // no instances of nothing: a wild count would keep the GPU busy
    if (n != 0 && inst > p.max_vertices / n) {
        atomic_fetch_add_explicit(overflow, 1u, memory_order_relaxed);
        inst = 0;
    }
    const uint base = (p.flags & 2) != 0 ? rec[3] : p.base_instance;
    out[0] = n;
    out[1] = inst;
    out[2] = (p.flags & 1) != 0 ? rec[2] : p.vertex_start;
    out[3] = base;
    out[4] = n / 3 * 6;
    out[5] = inst;
    out[6] = 0;
    out[7] = base;
    out[8] = n;
    out[9] = 1;
}
// Indirect triangles whose PS reads parameters per vertex (ps4_gnm_draw.mm, EncodeTriangleIndirect):
// the slots ps4gnm_rect::BuildTriangleSlots makes on the CPU for a direct draw, made here from the
// guest's record (indexed {count, instances, start index, base vertex, start instance},
// non-indexed {count, instances, start vertex, start instance}), and the arguments of the capture
// (the range of vertices the slots reach, non-indexed) and the expansion draw. One threadgroup:
// the slots, then their lowest and highest index, then the slots made relative to the lowest.
// An index at or past max_index reads 0; the triangles past max_index + 3 indices are made of
// such zeros only (degenerate) and are left out. A draw whose slots or captured vertices exceed
// their buffers draws nothing and is counted in `overflow`.
struct TriIndirectParams {
    uint flags; // 1: base vertex (non-indexed: start vertex) from the record, 2: start instance from it,
                // 4: indexed, 8: 32-bit indices
    uint how;   // ps4gnm_rect::Assembly: 0 list, 1 strip, 2 quads
    uint vertex_start, base_instance; // otherwise
    uint max_index;                   // indexed: indices readable at src
    uint max_slots, max_vertices;     // the slots' and the capture buffer's room
    uint pad;
};
static uint TriIndex(device const uchar* src, constant TriIndirectParams& p, uint start, uint avail, uint i) {
    if ((p.flags & 4) == 0) return i;
    if (i >= avail) return 0u;
    return (p.flags & 8) != 0 ? ((device const uint*)src)[start + i] : uint(((device const ushort*)src)[start + i]);
}
kernel void tri_list_prep(device const uint* rec [[buffer(0)]], device const uchar* src [[buffer(1)]],
                          device uint* out [[buffer(2)]], device uint* slots [[buffer(3)]],
                          device atomic_uint* overflow [[buffer(4)]], constant TriIndirectParams& p [[buffer(5)]],
                          uint tid [[thread_index_in_threadgroup]], uint nt [[threads_per_threadgroup]]) {
    threadgroup uint written;
    threadgroup atomic_uint lo, hi;
    const bool indexed = (p.flags & 4) != 0;
    const uint start = indexed ? rec[2] : 0u;
    const uint avail = indexed && p.max_index > start ? p.max_index - start : 0u;
    uint count = rec[0];
    if (indexed && count > avail && count - avail > 3u) count = avail + 3u;
    const ulong worst = p.how == 1 ? (count > 2u ? ulong(count - 2u) * 3ul : 0ul)
                      : p.how == 2 ? ulong(count / 4u) * 6ul
                                   : ulong(count - count % 3u);
    const bool fits = worst <= ulong(p.max_slots);
    const uint n = fits ? uint(worst) : 0u;
    if (tid == 0) {
        written = n;
        atomic_store_explicit(&lo, 0xffffffffu, memory_order_relaxed);
        atomic_store_explicit(&hi, 0u, memory_order_relaxed);
        if (!fits) atomic_fetch_add_explicit(overflow, 1u, memory_order_relaxed);
        if (fits && p.how == 1) { // a strip restarts at an index of all ones: sequential
            const uint restart = (p.flags & 8) != 0 ? 0xffffffffu : 0xffffu;
            uint w = 0;
            for (uint i = 0, first = 0; i < count; ++i) {
                const uint c = TriIndex(src, p, start, avail, i);
                if (indexed && i < avail && c == restart) {
                    first = i + 1;
                    continue;
                }
                if (i < first + 2u) continue;
                const uint t = i - 2u - first;
                const uint a = TriIndex(src, p, start, avail, i - 2u), b = TriIndex(src, p, start, avail, i - 1u);
                slots[w++] = a;
                slots[w++] = (t & 1u) != 0 ? c : b;
                slots[w++] = (t & 1u) != 0 ? b : c;
            }
            written = w;
        }
    }
    if (p.how != 1) {
        for (uint k = tid; k < n; k += nt) {
            const uint q = k / 6u, c = k % 6u; // quads: triangles 0 1 2 and 0 2 3
            const uint i = p.how == 2 ? 4u * q + (c == 0u || c == 3u ? 0u : c == 5u ? 3u : c == 4u ? 2u : c) : k;
            slots[k] = TriIndex(src, p, start, avail, i);
        }
    }
    threadgroup_barrier(mem_flags::mem_device | mem_flags::mem_threadgroup);
    const uint m = written;
    uint l = 0xffffffffu, h = 0u;
    for (uint k = tid; k < m; k += nt) {
        l = min(l, slots[k]);
        h = max(h, slots[k]);
    }
    atomic_fetch_min_explicit(&lo, l, memory_order_relaxed);
    atomic_fetch_max_explicit(&hi, h, memory_order_relaxed);
    threadgroup_barrier(mem_flags::mem_threadgroup);
    const uint low = m ? atomic_load_explicit(&lo, memory_order_relaxed) : 0u;
    const uint range = m ? atomic_load_explicit(&hi, memory_order_relaxed) - low + 1u : 0u;
    for (uint k = tid; k < m; k += nt) slots[k] -= low; // the thread's own slots of the pass above
    if (tid != 0) return;
    uint inst = m ? rec[1] : 0u; // no instances of nothing: a wild count would keep the GPU busy
    if (m && inst > p.max_vertices / range) {
        atomic_fetch_add_explicit(overflow, 1u, memory_order_relaxed);
        inst = 0;
    }
    const uint base = (p.flags & 2) != 0 ? (indexed ? rec[4] : rec[3]) : p.base_instance;
    const uint bv = (p.flags & 1) != 0 ? (indexed ? rec[3] : rec[2]) : p.vertex_start;
    out[0] = range;
    out[1] = inst;
    out[2] = bv + low;
    out[3] = base;
    out[4] = m;
    out[5] = inst;
    out[6] = 0;
    out[7] = base;
    out[8] = range;
    out[9] = 0; // the expansion reads the slots
}
// An indirect record copied with up to two fields replaced (mask bit k: field index[k] = value[k]):
// the base vertex / start instance the CP writes to no SGPR (ps4_gnm_draw.mm, IndirectRecordOffsets).
struct ArgsPatchParams {
    uint words, mask;
    uint index[2], value[2];
    uint pad[2];
};
kernel void indirect_args_patch(device const uint* rec [[buffer(0)]], device uint* out [[buffer(1)]],
                                constant ArgsPatchParams& p [[buffer(2)]], uint tid [[thread_position_in_grid]]) {
    if (tid != 0) return;
    for (uint i = 0; i < p.words; ++i) out[i] = rec[i];
    for (uint k = 0; k < 2; ++k)
        if ((p.mask >> k) & 1) out[p.index[k]] = p.value[k];
}
// MipChainFor: slices [p.z, p.z + p.w) of level 0 of src into the slices of the dst level view,
// p.x x p.y texels each (formats a float read and write reproduce exactly).
kernel void mip_level_copy(texture2d_array<float, access::read> src [[texture(0)]],
                           texture2d_array<float, access::write> dst [[texture(1)]],
                           constant uint4& p [[buffer(0)]], uint3 id [[thread_position_in_grid]]) {
    if (id.x >= p.x || id.y >= p.y || id.z >= p.w) return;
    dst.write(src.read(id.xy, id.z + p.z), id.xy, id.z);
}
fragment float4 present_fs(VOut in [[stage_in]], texture2d<float> src [[texture(0)]]) {
    uint2 p = uint2(in.pos.xy);
    p = min(p, uint2(src.get_width() - 1, src.get_height() - 1));
    return float4(src.read(p).rgb, 1.0);
}
// A display buffer with linear values: the display applies the sRGB curve.
fragment float4 present_linear_fs(VOut in [[stage_in]], texture2d<float> src [[texture(0)]]) {
    uint2 p = uint2(in.pos.xy);
    p = min(p, uint2(src.get_width() - 1, src.get_height() - 1));
    const float3 c = saturate(src.read(p).rgb);
    return float4(select(1.055 * pow(c, 1.0 / 2.4) - 0.055, 12.92 * c, c <= 0.0031308), 1.0);
}
)";

bool MakeGnmUtil(id<MTLDevice> dev, GnmUtil* out, std::string* why) {
    NSError* err = nil;
    out->lib = [dev newLibraryWithSource:[NSString stringWithUTF8String:kGnmUtilMsl] options:nil error:&err];
    if (!out->lib) {
        if (why) *why = err ? err.localizedDescription.UTF8String : "no library";
        return false;
    }
    MTLRenderPipelineDescriptor* pd = [MTLRenderPipelineDescriptor new];
    pd.vertexFunction = [out->lib newFunctionWithName:@"present_vs"];
    pd.fragmentFunction = [out->lib newFunctionWithName:@"present_fs"];
    pd.colorAttachments[0].pixelFormat = MTLPixelFormatBGRA8Unorm;
    out->present = [dev newRenderPipelineStateWithDescriptor:pd error:&err];
    if (!out->present && why) *why = std::string("present: ") + (err ? err.localizedDescription.UTF8String : "?");
    pd.fragmentFunction = [out->lib newFunctionWithName:@"present_linear_fs"];
    err = nil;
    out->present_linear = [dev newRenderPipelineStateWithDescriptor:pd error:&err];
    if (!out->present_linear && why && why->empty())
        *why = std::string("present_linear: ") + (err ? err.localizedDescription.UTF8String : "?");
    MTLRenderPipelineDescriptor* dd = [MTLRenderPipelineDescriptor new];
    dd.vertexFunction = pd.vertexFunction;
    dd.fragmentFunction = [out->lib newFunctionWithName:@"depth2color_fs"];
    dd.colorAttachments[0].pixelFormat = MTLPixelFormatR32Float;
    err = nil;
    out->depth2color = [dev newRenderPipelineStateWithDescriptor:dd error:&err];
    if (!out->depth2color && why && why->empty())
        *why = std::string("depth2color: ") + (err ? err.localizedDescription.UTF8String : "?");
    if (id<MTLFunction> f = [out->lib newFunctionWithName:@"detile_gather"]) {
        err = nil;
        out->detile = [dev newComputePipelineStateWithFunction:f error:&err];
        if (!out->detile && why && why->empty())
            *why = std::string("detile_gather: ") + (err ? err.localizedDescription.UTF8String : "?");
    }
    const struct {
        const char* name;
        __strong id<MTLComputePipelineState>* pso;
    } kernels[] = {{"quad_list_prep", &out->quad_prep}, {"quad_list_indices", &out->quad_indices},
                   {"rect_list_prep", &out->rect_prep}, {"tri_list_prep", &out->tri_prep},
                   {"indirect_args_patch", &out->args_patch}, {"mip_level_copy", &out->mip_copy}};
    for (const auto& k : kernels) {
        id<MTLFunction> f = [out->lib newFunctionWithName:[NSString stringWithUTF8String:k.name]];
        if (!f) continue;
        err = nil;
        *k.pso = [dev newComputePipelineStateWithFunction:f error:&err];
        if (!*k.pso && why && why->empty())
            *why = std::string(k.name) + ": " + (err ? err.localizedDescription.UTF8String : "?");
    }
    return true;
}

bool SampleOrderOfQuad(const uint32_t locs[4], uint32_t samples, uint32_t* out) {
    bool ok = true;
    *out = 0;
    for (uint32_t pixel = 1; pixel < 4; ++pixel) {
        for (uint32_t s = 0; s < samples && s < 4; ++s) {
            uint32_t i = 0;
            while (i < samples && i < 4 && ((locs[0] >> (8 * i)) & 0xFF) != ((locs[pixel] >> (8 * s)) & 0xFF)) ++i;
            if (i < samples && i < 4) *out |= (i ^ s) << (8 * pixel + 2 * s);
            else ok = false;
        }
    }
    return ok;
}

id<MTLFunction> SampleOrderFunction(id<MTLLibrary> lib, const char* name, uint32_t sample_order, NSError** err) {
    MTLFunctionConstantValues* c = [MTLFunctionConstantValues new];
    [c setConstantValue:&sample_order type:MTLDataTypeUInt atIndex:0];
    return [lib newFunctionWithName:@(name) constantValues:c error:err];
}

bool FullscreenPass(GnmBackend& be, const GnmPassDesc& pd, id<MTLRenderPipelineState> pso, id<MTLDepthStencilState> dss,
                    id<MTLTexture> src) {
    if (!be.BeginRender(pd)) return false;
    be.SetRenderPipeline(pso);
    if (dss) be.SetDepthStencil(dss);
    be.BindTexture(GnmStage::Fragment, 0, src);
    GnmDraw d;
    d.count = 3;
    be.Draw(d);
    be.EndEncoder();
    return true;
}

} // namespace ps4gnm
