// RectList draws on Metal (GCN primitive type 17: three vertices per rectangle, the GPU makes
// the fourth). Metal has no such primitive and no stage between the vertex and the fragment
// shader, so a RectList draw is encoded as two draws in the open render pass (see
// gcn_shader_rectlist_msl in gcn_recompiler.h for the two vertex shaders):
//  1. the guest vertex shader's capture variant (rasterization disabled) runs the draw as given
//     and stores every vertex's outputs in a buffer;
//  2. after a vertex-to-vertex memory barrier, the expansion vertex shader emits two triangles per
//     rectangle from those vertices, with the guest fragment shader and the draw's state.
// Shared by the renderer (ps4_gnm_draw.mm) and its host test (tests/host/gnm_rectlist_test.mm).
#pragma once

#import <Metal/Metal.h>

#include <atomic>
#include <cstddef>
#include <cstdint>
#include <cstdio>
#include <string>

#include "ps4_gnm_backend.h"
#include "ps4_gnm_compile_status.h"

namespace ps4gnm_rect {

// Capture index of every vertex of a RectList draw of `count` vertices (3 per rectangle):
// the index buffer values of an indexed draw (indices != nullptr; 32-bit if i32), 0..count-1
// otherwise. Returns the number of capture slots per instance (largest index + 1), or 0 if
// count is not a positive multiple of 3.
inline uint32_t BuildSlots(const void* indices, bool i32, uint32_t count, uint32_t* slots) {
    if (count == 0 || count % 3) return 0;
    uint32_t n = 0;
    for (uint32_t i = 0; i < count; ++i) {
        const uint32_t v = !indices ? i : i32 ? static_cast<const uint32_t*>(indices)[i]
                                             : static_cast<const uint16_t*>(indices)[i];
        slots[i] = v;
        if (v >= n) n = v + 1;
    }
    return n;
}

// Triangles whose pixel shader reads parameters per vertex (gcn_shader_vertex_params_msl) take the
// same two draws: the capture runs the vertex shader once per vertex of the range the draw's
// indices reach (non-indexed, from the lowest index), and the expansion draws 3 vertices per
// triangle, reading the captured vertices at slots (index - lowest index).
//
// How the vertices of a draw make triangles.
enum class Assembly { List, Strip, Quads };

// The most slots BuildTriangleSlots writes for `count` vertices.
inline uint64_t MaxTriangleSlots(uint32_t count, Assembly how) {
    return how == Assembly::Strip ? (uint64_t)(count > 2 ? count : 2) * 3
           : how == Assembly::Quads ? (uint64_t)(count / 4) * 6
                                    : count;
}

// The most slots tri_list_prep writes for an indexed draw whose index buffer holds max_index
// indices: it reads at most 3 past them (as 0).
inline uint64_t IndirectTriangleSlots(uint32_t max_index, Assembly how) {
    return MaxTriangleSlots(max_index > 0xfffffffcu ? 0xffffffffu : max_index + 3, how);
}

// The slots of a list of n indices: out[i] = in[i] - the lowest, which is returned (n > 0; *hi the
// highest). Plain loops over arrays that do not overlap, which the compiler vectorizes: in one scene
// the renderer makes some 2,000 of these a frame.
template <class Index>
inline uint32_t ListSlots(const Index* __restrict in, uint32_t n, uint32_t* __restrict out, uint32_t* hi) {
    Index lo = in[0], top = in[0];
    for (uint32_t i = 0; i < n; ++i) {
        lo = in[i] < lo ? in[i] : lo;
        top = in[i] > top ? in[i] : top;
    }
    const uint32_t base = lo;
    for (uint32_t i = 0; i < n; ++i) out[i] = (uint32_t)in[i] - base;
    *hi = top;
    return base;
}

// Slots of a TriangleList, TriangleStrip or QuadList of `count` vertices (the index buffer values
// of an indexed draw, 0..count-1 otherwise): 3 per complete triangle, in the order the vertices
// make it. A strip's odd triangle n is (n, n+2, n+1), the winding of its even neighbours with n
// first as in D3D and Vulkan; an index of all ones restarts the strip of an indexed draw (Metal
// restarts strips there too). A quad's 4 vertices make the triangles 0 1 2 and 0 2 3, as the
// renderer's other QuadList draws (BuildQuadListIndices); an incomplete last quad is dropped.
// Returns the number of slots written; *first is the lowest index and *range the number of
// vertices from it the slots reach (0 when there is no triangle).
inline uint32_t BuildTriangleSlots(const void* indices, bool i32, uint32_t count, Assembly how, uint32_t* slots,
                                   uint32_t* first, uint32_t* range) {
    const uint32_t restart = i32 ? 0xffffffffu : 0xffffu;
    auto at = [&](uint32_t i) {
        return !indices ? i : i32 ? static_cast<const uint32_t*>(indices)[i] : static_cast<const uint16_t*>(indices)[i];
    };
    uint32_t n = 0;
    if (how == Assembly::List) {
        n = count - count % 3; // an incomplete last one is dropped
        uint32_t lo = 0, hi = n ? n - 1 : 0;
        if (!n || !indices)
            for (uint32_t i = 0; i < n; ++i) slots[i] = i;
        else if (i32)
            lo = ListSlots(static_cast<const uint32_t*>(indices), n, slots, &hi);
        else
            lo = ListSlots(static_cast<const uint16_t*>(indices), n, slots, &hi);
        *first = lo;
        *range = n ? hi - lo + 1 : 0;
        return n;
    } else if (how == Assembly::Quads) {
        for (uint32_t q = 0; q + 4 <= count; q += 4) {
            const uint32_t a = at(q), b = at(q + 1), c = at(q + 2), d = at(q + 3);
            slots[n++] = a;
            slots[n++] = b;
            slots[n++] = c;
            slots[n++] = a;
            slots[n++] = c;
            slots[n++] = d;
        }
    } else {
        // start of the current strip and the triangle's number in it
        for (uint32_t i = 0, start = 0; i < count; ++i) {
            if (indices && at(i) == restart) {
                start = i + 1;
                continue;
            }
            if (i < start + 2) continue;
            const uint32_t t = i - 2 - start;
            const uint32_t a = at(i - 2), b = at(i - 1), c = at(i);
            slots[n++] = a;
            slots[n++] = t & 1 ? c : b;
            slots[n++] = t & 1 ? b : c;
        }
    }
    uint32_t lo = 0xffffffffu, hi = 0;
    for (uint32_t i = 0; i < n; ++i) {
        lo = slots[i] < lo ? slots[i] : lo;
        hi = slots[i] > hi ? slots[i] : hi;
    }
    if (!n) lo = hi = 0;
    for (uint32_t i = 0; i < n; ++i) slots[i] -= lo;
    *first = lo;
    *range = n ? hi - lo + 1 : 0;
    return n;
}

// The guest draw as Metal parameters.
struct Geometry {
    uint32_t count = 0;         // vertices (indices of an indexed draw), 3 per rectangle
    uint32_t instances = 1;
    uint32_t base_instance = 0;
    uint32_t vertex_start = 0;  // non-indexed draws
    int32_t base_vertex = 0;    // indexed draws
    id<MTLBuffer> index_buffer = nil; // nil: non-indexed
    NSUInteger index_offset = 0;
    uint64_t index_length = 0; // bytes readable at index_offset (Metal 4 needs it)
    MTLIndexType index_type = MTLIndexTypeUInt16;
    uint32_t expand_count = 0; // vertices of the expansion draw (0: 6 per rectangle of `count`)
};

// What rect_list_prep (ps4_gnm_util_passes) writes for an indirect draw.
struct IndirectRecord {
    uint32_t capture[4]; // MTLDrawPrimitivesIndirectArguments of draw 1
    uint32_t expand[4];  // and of draw 2
    uint32_t params[4];  // [0] per_instance, [1] sequential = 1
};
struct IndirectParams {
    uint32_t flags; // 1: start vertex from the record, 2: start instance from it
    uint32_t vertex_start, base_instance; // otherwise
    uint32_t max_vertices;                // the capture buffer's room
};

// What tri_list_prep (ps4_gnm_util_passes) reads besides the record; it writes an IndirectRecord.
struct TriIndirectParams {
    uint32_t flags; // 1: base vertex (non-indexed: start vertex) from the record, 2: start instance
                    // from it, 4: indexed, 8: 32-bit indices
    uint32_t how;   // Assembly
    uint32_t vertex_start, base_instance; // otherwise
    uint32_t max_index;                   // indexed: indices readable
    uint32_t max_slots, max_vertices;     // the slots' and the capture buffer's room
    uint32_t pad;
};

// Buffers of the two draws.
struct Buffers {
    id<MTLBuffer> vertices; // per_instance * instances * vertex_stride bytes, written by draw 1
    NSUInteger vertices_off;
    id<MTLBuffer> slots;    // uint32 per vertex of the draw (BuildSlots)
    NSUInteger slots_off;
    id<MTLBuffer> params;   // uint32 per_instance (BuildSlots' result), uint32 sequential
    NSUInteger params_off;
    uint32_t capture_slot, params_slot; // gcn_rectlist_msl capture_buffer / params_buffer
    // Indirect draw (rect_list_prep): the argument records of both draws and the params written by
    // the GPU. nil: a draw whose Geometry the CPU knows.
    id<MTLBuffer> args = nil;
    NSUInteger args_off = 0;
};

// Measurement only : one more barrier per draw, which nothing needs, to see what the
// GPU pays for one.
inline bool needless_barrier = false;

// The first of the two draws, with its pipeline set and everything the guest vertex shader reads
// bound (Encode): fills b.vertices.
inline void EncodeCapture(ps4gnm::GnmBackend& be, const Geometry& g, const Buffers& b) {
    using namespace ps4gnm;
    be.BindBuffer(GnmStage::Vertex, b.capture_slot, b.vertices, b.vertices_off);
    be.BindBuffer(GnmStage::Vertex, b.params_slot, b.params, b.params_off);
    GnmDraw d;
    d.prim = MTLPrimitiveTypePoint;
    d.count = g.count;
    d.instances = g.instances;
    d.base_instance = g.base_instance;
    if (g.index_buffer) {
        d.kind = GnmDrawKind::Indexed;
        d.index_type = g.index_type;
        d.index_buffer = g.index_buffer;
        d.index_offset = g.index_offset;
        d.index_length = g.index_length;
        d.base_vertex = g.base_vertex;
    } else {
        d.vertex_start = g.vertex_start;
    }
    if (b.args) {
        // every indirect draw captures into the same buffer: after the expansion that read it last
        be.Barrier(kGnmStageVertex, kGnmStageVertex, kGnmScopeBuffers);
        d.kind = GnmDrawKind::Indirect;
        d.indirect_buffer = b.args;
        d.indirect_offset = b.args_off + offsetof(IndirectRecord, capture);
    }
    if (needless_barrier && !b.args) be.Barrier(kGnmStageVertex, kGnmStageVertex, kGnmScopeBuffers);
    be.Draw(d);
}

// The second one, for a Geometry the CPU knows (no Buffers::args).
inline ps4gnm::GnmDraw ExpandDraw(const Geometry& g) {
    ps4gnm::GnmDraw e;
    e.count = g.expand_count ? g.expand_count : g.count / 3 * 6;
    e.instances = g.instances;
    e.base_instance = g.base_instance;
    return e;
}

// Encodes both draws on the backend's open render encoder. Before the call the caller has bound
// everything the guest vertex shader reads on the vertex stage (resources and vertex buffers) and
// the fragment shader's resources, and set the draw's fixed-function state. Afterwards the
// encoder's pipeline is `expand` and vertex buffer slots 0, 1, 2, capture_slot and params_slot
// hold `b`.
inline void Encode(ps4gnm::GnmBackend& be, id<MTLRenderPipelineState> capture, id<MTLRenderPipelineState> expand,
                   const Geometry& g, const Buffers& b) {
    using namespace ps4gnm;
    be.SetRenderPipeline(capture);
    EncodeCapture(be, g, b);
    // The expansion's vertex shader reads what the capture's vertex shader wrote.
    be.Barrier(kGnmStageVertex, kGnmStageVertex, kGnmScopeBuffers);
    be.SetRenderPipeline(expand);
    be.BindBuffer(GnmStage::Vertex, 0, b.vertices, b.vertices_off);
    be.BindBuffer(GnmStage::Vertex, 1, b.slots, b.slots_off);
    be.BindBuffer(GnmStage::Vertex, 2, b.params, b.params_off);
    GnmDraw e = ExpandDraw(g);
    if (b.args) {
        e.kind = GnmDrawKind::Indirect;
        e.indirect_buffer = b.args;
        e.indirect_offset = b.args_off + offsetof(IndirectRecord, expand);
    }
    be.Draw(e);
}

// The Metal libraries of a RectList draw's two vertex shaders (capture and expansion), compiled in
// the background by CompileLibrary: how many are still compiling, and whether Metal rejected one.
struct LibraryStatus {
    std::atomic<int> compiling{2};
    std::atomic<bool> failed{false};
};

// The edits the renderer makes to every translated shader's MSL (FinishShader): no optnone
// helpers, and for the expansion shader (the one that is rasterized) an invariant position.
inline std::string PrepareMsl(const char* src, bool expand) {
    std::string msl = src;
    const std::string tag = "[[clang::optnone]] ";
    for (size_t pos; (pos = msl.find(tag)) != std::string::npos;) msl.erase(pos, tag.size());
    if (expand) {
        const std::string pos = "[[position]]", inv = "[[position, invariant]]";
        for (size_t at = 0; (at = msl.find(pos, at)) != std::string::npos; at += inv.size())
            msl.replace(at, pos.size(), inv);
    }
    return msl;
}

// The end of a RectList library compile (CompileLibrary, CompileLibraryNow): *fn holds the
// library's main0 (nil if Metal rejected it: logged and status->failed set), *pending is false,
// and then status->compiling drops by one (release: who reads it at 0 sees *fn).
inline void LibraryDone(id<MTLLibrary> lib, NSError* e, __strong id<MTLFunction>* fn, bool* pending,
                        LibraryStatus* status, uint64_t code_addr, bool expand) {
    if (lib) {
        MTLFunctionConstantValues* cv = [MTLFunctionConstantValues new];
        *fn = [lib newFunctionWithName:@"main0" constantValues:cv error:nil];
        if (!*fn) *fn = [lib newFunctionWithName:@"main0"];
    } else {
        *fn = nil;
    }
    if (!*fn) {
        std::fprintf(stderr, "[gnm-draw] VS 0x%llx: Metal rejected its RectList %s shader: %s\n",
                     (unsigned long long)code_addr, expand ? "expansion" : "capture",
                     e ? e.localizedDescription.UTF8String : "no main0");
        status->failed.store(true, std::memory_order_relaxed);
    }
    *pending = false;
    status->compiling.fetch_sub(1, std::memory_order_release);
}

inline MTLCompileOptions* LibraryOptions() {
    MTLCompileOptions* opt = [MTLCompileOptions new];
#pragma clang diagnostic push
#pragma clang diagnostic ignored "-Wdeprecated-declarations"
    opt.fastMathEnabled = NO;
#pragma clang diagnostic pop
    if (@available(macOS 11.0, *)) opt.preserveInvariance = YES;
    return opt;
}

// Starts compiling `msl` (the capture or, if `expand`, the expansion shader of the guest vertex
// shader at code_addr) and returns at once. When Metal is done, on one of its threads, the
// library is finished as LibraryDone describes.
//
// The completion runs after this function and its caller have returned, so the block captures
// only the values passed here, by value: fn, pending and status must point into objects that live
// until the compile is done (the caller's heap objects), never into a stack frame.
inline void CompileLibrary(id<MTLDevice> dev, const std::string& msl, __strong id<MTLFunction>* fn, bool* pending,
                           LibraryStatus* status, uint64_t code_addr, bool expand) {
    ps4gnm_compile::Begin();
    [dev newLibraryWithSource:[NSString stringWithUTF8String:msl.c_str()]
                      options:LibraryOptions()
            completionHandler:^(id<MTLLibrary> lib, NSError* e) {
                ps4gnm_compile::End();
                LibraryDone(lib, e, fn, pending, status, code_addr, expand);
            }];
}

// The same compile on the calling thread (PS4_GNM_SYNC_COMPILE=1, which builds everything
// inline): the library is finished as LibraryDone describes when this returns.
inline void CompileLibraryNow(id<MTLDevice> dev, const std::string& msl, __strong id<MTLFunction>* fn, bool* pending,
                              LibraryStatus* status, uint64_t code_addr, bool expand) {
    NSError* e = nil;
    id<MTLLibrary> lib = [dev newLibraryWithSource:[NSString stringWithUTF8String:msl.c_str()]
                                           options:LibraryOptions()
                                             error:&e];
    LibraryDone(lib, e, fn, pending, status, code_addr, expand);
}

} // namespace ps4gnm_rect
