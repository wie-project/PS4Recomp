// SPDX-License-Identifier: GPL-2.0-or-later
// Indirect RectList draws on the GPU: rect_list_prep turns the guest's argument records into the
// arguments of the capture and the expansion draw, and ps4gnm_rect::Encode draws them into one
// capture buffer, with the two vertex shaders gcn_shader_rectlist_msl makes of a GCN vertex shader.
// Through the Metal 3 backend and, where the GPU supports it, the Metal 4 one.
#include "ps4_gnm_backend_metal3.h"
#include "ps4_gnm_backend_metal4.h"
#include "ps4_gnm_rectlist.h"
#include "ps4_gnm_upload_arena.h"
#include "ps4_gnm_util_passes.h"
#include "gcn_recompiler.h"
#include <atomic>
#include <cstdio>
#include <cstdlib>
#include <cstring>
#include <unistd.h>
#include <algorithm>
#include <vector>

using namespace ps4gnm;

static void Check(bool ok, const char* message) {
    if (!ok) {
        fprintf(stderr, "FAIL: %s\n", message);
        exit(1);
    }
}

constexpr uint32_t kSize = 64;

// A rectangle over a quarter of the target's width: column (vertex id & 1) + instance id, and the
// full height from vertex id & 2; vertices 0, 1, 2 are three of its corners.
static const uint32_t kVs[] = {
    0x36020081u,              // v_and_b32 v1, 1, v0
    0x36040082u,              // v_and_b32 v2, 2, v0
    0x4A020701u,              // v_add_i32 v1, vcc, v1, v3
    0x7E020D01u,              // v_cvt_f32_u32 v1, v1
    0x100202F0u,              // v_mul_f32 v1, 0.5, v1
    0x060202F3u,              // v_add_f32 v1, -1.0, v1
    0x7E040D02u,              // v_cvt_f32_u32 v2, v2
    0x060404F3u,              // v_add_f32 v2, -1.0, v2
    0x7E080280u,              // v_mov_b32 v4, 0
    0x7E0A02F2u,              // v_mov_b32 v5, 1.0
    0xF80008CFu, 0x05040201u, // exp pos0 v1, v2, v4, v5 done
    0xBF810000u,              // s_endpgm
};

static id<MTLFunction> Function(id<MTLDevice> dev, NSString* msl, NSString* name) {
    MTLCompileOptions* opt = [MTLCompileOptions new];
    opt.languageVersion = MTLLanguageVersion3_0;
    NSError* err = nil;
    id<MTLLibrary> lib = [dev newLibraryWithSource:msl options:opt error:&err];
    if (!lib) fprintf(stderr, "%s\n%s\n", msl.UTF8String, err.localizedDescription.UTF8String);
    Check(lib != nil, "shader library");
    return [lib newFunctionWithName:name];
}

static id<MTLRenderPipelineState> Pipeline(id<MTLDevice> dev, id<MTLFunction> vs, id<MTLFunction> fs) {
    MTLRenderPipelineDescriptor* d = [MTLRenderPipelineDescriptor new];
    d.vertexFunction = vs;
    d.fragmentFunction = fs;
    d.rasterizationEnabled = fs != nil;
    d.colorAttachments[0].pixelFormat = MTLPixelFormatRGBA8Unorm;
    NSError* err = nil;
    id<MTLRenderPipelineState> p = [dev newRenderPipelineStateWithDescriptor:d error:&err];
    if (!p) fprintf(stderr, "%s\n", err.localizedDescription.UTF8String);
    Check(p != nil, "render pipeline");
    return p;
}

static void Done(void* ctx, const GnmCompletion&) { static_cast<std::atomic<int>*>(ctx)->store(1); }

// The target after one pass of the draws `rec`; out_*: what the kernel wrote.
static void Run(GnmBackend& be, id<MTLComputePipelineState> prep, id<MTLRenderPipelineState> capture,
                id<MTLRenderPipelineState> expand, const gcn_rectlist_msl& m, const char* name) {
    id<MTLDevice> dev = be.Device();
    constexpr uint32_t kDraws = 5;
    // {vertices, instances, start vertex, start instance}
    static const uint32_t rec[kDraws][4] = {
        {3, 1, 0, 0},       // column 0
        {4, 1, 0, 2},       // column 2 (start instance from the record); the 4th vertex is dropped
        {3, 0, 0, 0},       // nothing
        {2, 1, 0, 0},       // no complete rectangle
        {3, 100, 0, 0},     // 300 vertices: over the capture's room
    };
    static const uint32_t flags[kDraws] = {0, 2, 0, 0, 0};
    id<MTLBuffer> recs = [dev newBufferWithBytes:rec length:sizeof(rec) options:MTLResourceStorageModeShared];
    id<MTLBuffer> args = [dev newBufferWithLength:kDraws * 256 options:MTLResourceStorageModeShared];
    id<MTLBuffer> overflow = [dev newBufferWithLength:4 options:MTLResourceStorageModeShared];
    memset(overflow.contents, 0, 4);
    id<MTLBuffer> verts = [dev newBufferWithLength:m.vertex_stride * 256 options:MTLResourceStorageModePrivate];
    MTLTextureDescriptor* td = [MTLTextureDescriptor texture2DDescriptorWithPixelFormat:MTLPixelFormatRGBA8Unorm
                                                                                  width:kSize height:kSize mipmapped:NO];
    td.usage = MTLTextureUsageRenderTarget;
    td.storageMode = MTLStorageModeShared;
    id<MTLTexture> rt = [dev newTextureWithDescriptor:td];
    for (id<MTLBuffer> b : {recs, args, overflow, verts}) be.MakeResident(b, GnmResidencyClass::Builtin);
    be.MakeResident(rt, GnmResidencyClass::Texture);

    be.BeginCmd(GnmCmdTarget::Main, @"indirect RectList test", false);
    be.UseTarget(GnmCmdTarget::Main);
    be.BeginCompute(false);
    be.SetComputePipeline(prep);
    for (uint32_t i = 0; i < kDraws; ++i) {
        const ps4gnm_rect::IndirectParams p{flags[i], 0, 0, 256};
        be.BindBuffer(GnmStage::Compute, 0, recs, i * 16);
        be.BindBuffer(GnmStage::Compute, 1, args, i * 256);
        be.BindBuffer(GnmStage::Compute, 2, overflow, 0);
        be.BindBytes(GnmStage::Compute, 3, &p, sizeof(p));
        be.DispatchThreads(MTLSizeMake(1, 1, 1), MTLSizeMake(1, 1, 1));
    }
    be.EndEncoder();

    GnmPassDesc pass;
    pass.color[0].tex = rt;
    pass.color[0].load = GnmLoad::Clear;
    pass.clear_color[0] = MTLClearColorMake(0, 0, 0, 1);
    Check(be.BeginRender(pass), "render pass");
    GnmFixedState fx;
    fx.vp = MTLViewport{0, 0, kSize, kSize, 0, 1};
    fx.sc = MTLScissorRect{0, 0, kSize, kSize};
    fx.cull = MTLCullModeNone;
    fx.winding = MTLWindingCounterClockwise;
    fx.fill = MTLTriangleFillModeFill;
    fx.clip = MTLDepthClipModeClip;
    be.SetFixed(fx, kGnmFixedViewport | kGnmFixedScissor | kGnmFixedCull | kGnmFixedWinding | kGnmFixedFill |
                        kGnmFixedClip);
    for (uint32_t i = 0; i < kDraws; ++i) {
        ps4gnm_rect::Buffers b{};
        b.vertices = verts;
        b.params = b.slots = args;
        b.params_off = b.slots_off = i * 256 + offsetof(ps4gnm_rect::IndirectRecord, params);
        b.capture_slot = m.capture_buffer;
        b.params_slot = m.params_buffer;
        b.args = args;
        b.args_off = i * 256;
        ps4gnm_rect::Encode(be, capture, expand, ps4gnm_rect::Geometry{}, b);
    }
    be.EndEncoder();
    std::atomic<int> done{0};
    be.Commit(3, Done, &done);
    for (int i = 0; i < 5000 && !done.load(); ++i) usleep(1000);
    Check(done.load() == 1, "the command buffer completes");

    const auto* r = [&](uint32_t i) {
        return reinterpret_cast<const ps4gnm_rect::IndirectRecord*>((const char*)args.contents + i * 256);
    }(1);
    Check(r->capture[0] == 3 && r->capture[1] == 1 && r->capture[3] == 2 && r->expand[0] == 6 && r->expand[3] == 2 &&
              r->params[0] == 3 && r->params[1] == 1,
          "prepared arguments");
    Check(*(const uint32_t*)overflow.contents == 1, "one draw over the capture's room");
    uint8_t px[kSize * kSize * 4];
    [rt getBytes:px bytesPerRow:kSize * 4 fromRegion:MTLRegionMake2D(0, 0, kSize, kSize) mipmapLevel:0];
    for (uint32_t y = 0; y < kSize; ++y)
        for (uint32_t x = 0; x < kSize; ++x) {
            const uint32_t col = x / (kSize / 4);
            const bool want = col == 0 || col == 2;
            if ((px[(y * kSize + x) * 4] == 255) != want) {
                fprintf(stderr, "FAIL: %s: pixel %u, %u is %s\n", name, x, y, want ? "not drawn" : "drawn");
                exit(1);
            }
        }
}

// Only the preparation of records, wild ones included: no draw, so that a wrong result is reported
// and cannot run on the GPU. An instance count is kept only with all its vertices in the capture.
static void RunPrep(GnmBackend& be, id<MTLComputePipelineState> prep, const char* name) {
    id<MTLDevice> dev = be.Device();
    constexpr uint32_t kMax = 256;
    static const uint32_t rec[][4] = {
        {0, 0xffffffffu, 0, 0}, // no vertices
        {2, 0xffffffffu, 0, 0}, // no complete rectangle
        {0xffffffffu, 0xffffffffu, 0, 0},
        {0x80000000u, 2, 0, 0}, // the product wraps to 0
        {0x55555556u, 3, 0, 0},
        {3, 86, 0, 0},          // 258 vertices: one too many
        {3, 85, 0, 0},          // 255: kept
        {255, 1, 0, 0},         // kept
    };
    constexpr uint32_t n = sizeof(rec) / sizeof(rec[0]);
    static const uint32_t want[n] = {0, 0, 0, 0, 0, 0, 85, 1};
    id<MTLBuffer> recs = [dev newBufferWithBytes:rec length:sizeof(rec) options:MTLResourceStorageModeShared];
    id<MTLBuffer> args = [dev newBufferWithLength:n * 256 options:MTLResourceStorageModeShared];
    memset(args.contents, 0xff, args.length);
    id<MTLBuffer> overflow = [dev newBufferWithLength:4 options:MTLResourceStorageModeShared];
    memset(overflow.contents, 0, 4);
    for (id<MTLBuffer> b : {recs, args, overflow}) be.MakeResident(b, GnmResidencyClass::Builtin);
    be.BeginCmd(GnmCmdTarget::Main, @"RectList preparation test", false);
    be.UseTarget(GnmCmdTarget::Main);
    be.BeginCompute(false);
    be.SetComputePipeline(prep);
    for (uint32_t i = 0; i < n; ++i) {
        const ps4gnm_rect::IndirectParams p{0, 0, 0, kMax};
        be.BindBuffer(GnmStage::Compute, 0, recs, i * 16);
        be.BindBuffer(GnmStage::Compute, 1, args, i * 256);
        be.BindBuffer(GnmStage::Compute, 2, overflow, 0);
        be.BindBytes(GnmStage::Compute, 3, &p, sizeof(p));
        be.DispatchThreads(MTLSizeMake(1, 1, 1), MTLSizeMake(1, 1, 1));
    }
    be.EndEncoder();
    std::atomic<int> done{0};
    be.Commit(1, Done, &done);
    for (int i = 0; i < 5000 && !done.load(); ++i) usleep(1000);
    Check(done.load() == 1, "the preparation completes");
    for (uint32_t i = 0; i < n; ++i) {
        const auto* r = reinterpret_cast<const ps4gnm_rect::IndirectRecord*>((const char*)args.contents + i * 256);
        if (r->capture[1] != want[i] || r->expand[1] != want[i]) {
            fprintf(stderr, "FAIL: %s: record %u: %u and %u instances, want %u\n", name, i, r->capture[1], r->expand[1],
                    want[i]);
            exit(1);
        }
    }
}

// What a draw's argument record becomes when a commit comes between its allocation and the draw:
// the chunk is recycled and the next upload overwrites it. UploadArena::taken tells (DrawEncode
// skips the draw then). No draw here.
static void ArenaCommitBetween(id<MTLDevice> dev) {
    ps4draw::UploadArena arena;
    id<MTLBuffer> b, b2;
    size_t off, off2;
    void *p, *p2;
    Check(arena.Alloc(dev, sizeof(ps4gnm_rect::IndirectRecord), 16, &b, &off, &p), "record memory");
    *static_cast<ps4gnm_rect::IndirectRecord*>(p) = {{3, 1, 0, 0}, {6, 1, 0, 0}, {3, 1, 0, 0}};
    uint64_t taken = arena.taken;
    Check(arena.Alloc(dev, 4096, 256, &b2, &off2, &p2) && p2 != p && arena.taken == taken,
          "an upload of the same command buffer leaves the record alone");

    std::vector<id<MTLBuffer>> chunks; // the commit, and the command buffer's end
    arena.Take(&chunks);
    Check(chunks.size() == 1 && chunks[0] == b && arena.cur.empty(), "the commit takes the record's chunk");
    for (id<MTLBuffer> c : chunks) Check(arena.Recycle(c), "recycled");
    Check(arena.Alloc(dev, 4096, 256, &b2, &off2, &p2) && b2 == b && off2 == off, "the next upload reuses the chunk");
    memset(p2, 0xff, 4096);
    Check(static_cast<ps4gnm_rect::IndirectRecord*>(p)->capture[0] == 0xffffffffu, "the record is overwritten");
    Check(arena.taken != taken, "a draw sees that its record is gone");

    taken = arena.taken; // a commit without uploads counts too: no allocation is older than it
    arena.Take(&chunks);
    arena.Take(&chunks);
    Check(arena.taken == taken + 2, "every commit counts");
}

// Slots of the triangle expansion (per-vertex PS parameters): lists drop an incomplete last
// triangle, strips alternate the order of odd triangles and restart at an index of all ones,
// quads make the triangles 0 1 2 and 0 2 3 and drop an incomplete last quad, and the slots count
// from the lowest index. No GPU.
static void TriangleSlots() {
    uint32_t slots[32], first = 0, range = 0;
    const uint16_t list[] = {7, 9, 8, 9, 10, 8, 4};
    using ps4gnm_rect::Assembly;
    Check(ps4gnm_rect::BuildTriangleSlots(list, false, 7, Assembly::List, slots, &first, &range) == 6 && first == 7 &&
              range == 4 && slots[0] == 0 && slots[1] == 2 && slots[2] == 1 && slots[5] == 1,
          "list slots");
    const uint16_t strip[] = {5, 6, 7, 8, 0xffff, 9, 10, 11};
    static const uint32_t want[] = {0, 1, 2, 1, 3, 2, 4, 5, 6};
    Check(ps4gnm_rect::BuildTriangleSlots(strip, false, 8, Assembly::Strip, slots, &first, &range) == 9 && first == 5 &&
              range == 7 && !memcmp(slots, want, sizeof(want)),
          "strip slots");
    Check(ps4gnm_rect::BuildTriangleSlots(nullptr, false, 2, Assembly::List, slots, &first, &range) == 0 && range == 0,
          "no triangle");
    const uint16_t quads[] = {4, 5, 6, 7, 8, 9, 10, 11, 12};
    static const uint32_t qwant[] = {0, 1, 2, 0, 2, 3, 4, 5, 6, 4, 6, 7};
    Check(ps4gnm_rect::BuildTriangleSlots(quads, false, 9, Assembly::Quads, slots, &first, &range) == 12 &&
              first == 4 && range == 8 && !memcmp(slots, qwant, sizeof(qwant)) &&
              ps4gnm_rect::MaxTriangleSlots(9, Assembly::Quads) == 12 &&
              ps4gnm_rect::IndirectTriangleSlots(0xffffffffu, Assembly::List) == 0xffffffffu, // no wrap
          "quad slots");
}

// tri_list_prep against BuildTriangleSlots: indexed (16- and 32-bit, a start index, indices past
// max_index reading 0) and non-indexed records of lists, strips with a restart and quads, one large
// enough for every thread of the group, and draws whose slots or captured vertices do not fit.
// An indexed draw that fits gets the slots the renderer gives it (IndirectTriangleSlots): it must
// not overflow them. Preparation only, no draw.
static void RunTriPrep(GnmBackend& be, id<MTLComputePipelineState> prep, const char* name) {
    using ps4gnm_rect::Assembly;
    id<MTLDevice> dev = be.Device();
    struct Case {
        Assembly how;
        bool indexed, i32;
        uint32_t flags;        // 1: base vertex from the record, 2: start instance from it
        uint32_t rec[5];       // the guest's record
        uint32_t max_index;    // indices in the index buffer
        uint32_t max_slots, max_vertices;
        bool overflow;
    };
    constexpr uint32_t kBig = 30000;
    const Case cases[] = {
        {Assembly::List, true, false, 3, {7, 2, 1, 100, 5}, 64, 4096, 4096, false},
        {Assembly::Strip, true, false, 0, {12, 1, 3, 0, 0}, 64, 4096, 4096, false},
        {Assembly::Quads, true, true, 1, {9, 3, 6, 7, 0}, 64, 4096, 1u << 20, false},
        {Assembly::Strip, true, true, 0, {9, 1, 2, 0, 0}, 64, 4096, 1u << 20, false}, // a 32-bit restart
        {Assembly::List, true, false, 0, {9, 1, 60, 0, 0}, 64, 4096, 4096, false}, // indices past max_index
        {Assembly::Strip, true, true, 0, {0xffffffffu, 1, 61, 0, 0}, 64, 4096, 4096, false}, // a wild count
        {Assembly::List, false, false, 1, {7, 1, 40, 9, 0}, 0, 4096, 4096, false},
        {Assembly::Quads, false, false, 2, {8, 1, 0, 6, 0}, 0, 4096, 4096, false},
        {Assembly::List, true, true, 0, {kBig, 1, 0, 0, 0}, kBig, kBig, 1u << 20, false},
        {Assembly::List, true, false, 0, {30, 1, 0, 0, 0}, 64, 27, 4096, true},   // slots
        {Assembly::List, true, false, 0, {30, 100, 0, 0, 0}, 64, 4096, 200, true}, // captured vertices
    };
    constexpr uint32_t n = sizeof(cases) / sizeof(cases[0]);
    std::vector<uint32_t> idx32(kBig);
    uint32_t seed = 12345;
    for (uint32_t& v : idx32) v = 1000 + ((seed = seed * 1103515245u + 12345u) >> 16) % 50000;
    idx32[5] = 0xffffffffu;
    std::vector<uint16_t> idx16(64);
    for (uint32_t i = 0; i < 64; ++i) idx16[i] = (uint16_t)(20 + (i * 37) % 41);
    idx16[8] = 0xffff; // a restart in case 1's strip
    id<MTLBuffer> i16 = [dev newBufferWithBytes:idx16.data() length:idx16.size() * 2 options:MTLResourceStorageModeShared];
    id<MTLBuffer> i32 = [dev newBufferWithBytes:idx32.data() length:idx32.size() * 4 options:MTLResourceStorageModeShared];
    id<MTLBuffer> recs = [dev newBufferWithLength:n * 32 options:MTLResourceStorageModeShared];
    id<MTLBuffer> args = [dev newBufferWithLength:n * 256 options:MTLResourceStorageModeShared];
    id<MTLBuffer> slots = [dev newBufferWithLength:(NSUInteger)n * kBig * 4 options:MTLResourceStorageModeShared];
    id<MTLBuffer> overflow = [dev newBufferWithLength:4 options:MTLResourceStorageModeShared];
    memset(args.contents, 0xff, args.length);
    memset(overflow.contents, 0, 4);
    for (uint32_t i = 0; i < n; ++i) memcpy((char*)recs.contents + i * 32, cases[i].rec, 20);
    for (id<MTLBuffer> b : {i16, i32, recs, args, slots, overflow}) be.MakeResident(b, GnmResidencyClass::Builtin);
    be.BeginCmd(GnmCmdTarget::Main, @"per-vertex preparation test", false);
    be.UseTarget(GnmCmdTarget::Main);
    be.BeginCompute(false);
    be.SetComputePipeline(prep);
    const NSUInteger threads = std::min<NSUInteger>(prep.maxTotalThreadsPerThreadgroup, 1024);
    for (uint32_t i = 0; i < n; ++i) {
        const Case& c = cases[i];
        const ps4gnm_rect::TriIndirectParams p{c.flags | (c.indexed ? 4u : 0u) | (c.i32 ? 8u : 0u), (uint32_t)c.how, 11, 13,
                                               c.max_index,
                                               c.indexed && !c.overflow
                                                   ? (uint32_t)ps4gnm_rect::IndirectTriangleSlots(c.max_index, c.how)
                                                   : c.max_slots,
                                               c.max_vertices, 0};
        be.BindBuffer(GnmStage::Compute, 0, recs, i * 32);
        be.BindBuffer(GnmStage::Compute, 1, c.i32 ? i32 : i16, 0);
        be.BindBuffer(GnmStage::Compute, 2, args, i * 256);
        be.BindBuffer(GnmStage::Compute, 3, slots, (NSUInteger)i * kBig * 4);
        be.BindBuffer(GnmStage::Compute, 4, overflow, 0);
        be.BindBytes(GnmStage::Compute, 5, &p, sizeof(p));
        be.DispatchThreads(MTLSizeMake(threads, 1, 1), MTLSizeMake(threads, 1, 1));
    }
    be.EndEncoder();
    std::atomic<int> done{0};
    be.Commit(2, Done, &done);
    for (int i = 0; i < 5000 && !done.load(); ++i) usleep(1000);
    Check(done.load() == 1, "the per-vertex preparation completes");
    uint32_t overflows = 0;
    std::vector<uint32_t> want(kBig * 3), padded(kBig + 3);
    for (uint32_t i = 0; i < n; ++i) {
        const Case& c = cases[i];
        const auto* r = reinterpret_cast<const ps4gnm_rect::IndirectRecord*>((const char*)args.contents + i * 256);
        const uint32_t* got = (const uint32_t*)slots.contents + (size_t)i * kBig;
        // the reference: the indices the GPU reads (0 at or past max_index), at most 3 past it
        uint32_t count = c.rec[0], first = 0, range = 0, m = 0;
        const uint32_t start = c.indexed ? c.rec[2] : 0, avail = c.indexed && c.max_index > start ? c.max_index - start : 0;
        if (c.indexed && count > avail + 3) count = avail + 3;
        for (uint32_t k = 0; c.indexed && k < count; ++k)
            padded[k] = k >= avail ? 0 : c.i32 ? idx32[start + k] : idx16[start + k];
        if (c.overflow) {
            overflows++;
            if (r->capture[1] != 0 || r->expand[1] != 0) {
                fprintf(stderr, "FAIL: %s: case %u draws %u instances past its room\n", name, i, r->capture[1]);
                exit(1);
            }
            continue;
        }
        if (c.indexed && !c.i32) { // 16-bit: the restart value as the GPU sees it
            std::vector<uint16_t> p16(count);
            for (uint32_t k = 0; k < count; ++k) p16[k] = (uint16_t)padded[k];
            m = ps4gnm_rect::BuildTriangleSlots(p16.data(), false, count, c.how, want.data(), &first, &range);
        } else {
            m = ps4gnm_rect::BuildTriangleSlots(c.indexed ? padded.data() : nullptr, true, count, c.how, want.data(),
                                                &first, &range);
        }
        const uint32_t bv = (c.flags & 1) ? (c.indexed ? c.rec[3] : c.rec[2]) : 11;
        const uint32_t base = (c.flags & 2) ? (c.indexed ? c.rec[4] : c.rec[3]) : 13;
        const uint32_t inst = m && c.rec[1] <= c.max_vertices / range ? c.rec[1] : 0;
        overflows += m && !inst;
        if (r->capture[0] != range || r->capture[1] != inst || r->capture[2] != bv + first || r->capture[3] != base ||
            r->expand[0] != m || r->expand[1] != inst || r->expand[2] != 0 || r->expand[3] != base ||
            r->params[0] != range || r->params[1] != 0 || memcmp(got, want.data(), (size_t)m * 4)) {
            fprintf(stderr,
                    "FAIL: %s: case %u: capture {%u %u %u %u} expand {%u %u %u %u}, want range %u, %u instances, "
                    "start %u, %u slots\n",
                    name, i, r->capture[0], r->capture[1], r->capture[2], r->capture[3], r->expand[0], r->expand[1],
                    r->expand[2], r->expand[3], range, inst, bv + first, m);
            exit(1);
        }
    }
    Check(*(const uint32_t*)overflow.contents == overflows, "every draw past its room is counted");
}

int main(int argc, char** argv) {
    const bool prep_only = argc > 1 && !strcmp(argv[1], "prep");
    TriangleSlots();
    @autoreleasepool {
        id<MTLDevice> dev = MTLCreateSystemDefaultDevice();
        if (!dev) return 77;
        ArenaCommitBetween(dev);
        GnmUtil util;
        std::string why;
        Check(MakeGnmUtil(dev, &util, &why) && util.rect_prep, "rect_list_prep");
        Metal3Backend m3;
        Check(m3.Init(dev, &why), "Metal 3 backend");
        RunPrep(m3, util.rect_prep, "Metal 3");
        Metal4Backend m4;
        const bool has4 = m4.Init(dev, &why);
        if (has4) RunPrep(m4, util.rect_prep, "Metal 4");
        Check(util.tri_prep != nil, "tri_list_prep");
        RunTriPrep(m3, util.tri_prep, "Metal 3");
        if (has4) RunTriPrep(m4, util.tri_prep, "Metal 4");
        else printf("Metal 4 part skipped: %s\n", why.c_str());
        if (prep_only) {
            puts("indirect RectList: preparation, recycled records; per-vertex parameter preparation");
            return 0;
        }

        gcn_runtime_info rt{};
        rt.hw_stage = GCN_HW_VS;
        rt.sw_stage = GCN_SW_VERTEX;
        rt.num_allocated_vgprs = 8;
        rt.num_input_vgprs = 3;
        gcn_profile profile;
        gcn_profile_default_metal(&profile);
        gcn_compile_desc d{};
        d.hw_stage = GCN_HW_VS;
        d.sw_stage = GCN_SW_VERTEX;
        d.code = kVs;
        d.code_size = sizeof(kVs);
        d.code_addr = 0x1000;
        d.runtime = &rt;
        d.profile = &profile;
        d.flags = GCN_COMPILE_EMIT_MSL | GCN_COMPILE_ALLOW_NO_FOOTER;
        gcn_shader* vs = nullptr;
        char err[256] = {};
        if (gcn_compile(&d, &vs, err, sizeof(err)) != GCN_OK) fprintf(stderr, "%s\n", err);
        Check(vs != nullptr, "vertex shader translation");
        gcn_rectlist_msl m{};
        Check(gcn_shader_rectlist_msl(vs, nullptr, &m, err, sizeof(err)) == GCN_OK, "RectList variants");
        id<MTLFunction> fs = Function(dev, @"fragment float4 fs() { return float4(1); }", @"fs");
        id<MTLRenderPipelineState> capture = Pipeline(dev, Function(dev, @(m.capture_msl), @"main0"), nil);
        id<MTLRenderPipelineState> expand = Pipeline(dev, Function(dev, @(m.expand_msl), @"main0"), fs);
        Run(m3, util.rect_prep, capture, expand, m, "Metal 3");
        if (has4) Run(m4, util.rect_prep, capture, expand, m, "Metal 4");
        gcn_rectlist_msl_free(&m);
        gcn_shader_destroy(vs);
    }
    puts("indirect RectList: arguments, rectangles, start instance, overflow");
    return 0;
}
