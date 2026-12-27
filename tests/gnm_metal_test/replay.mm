// SPDX-License-Identifier: GPL-2.0-or-later
//
// The replay thread (ps4_gnm_backend_replay.h, PS4_GNM_REPLAY) against the Metal 4 backend it
// stands in front of: random scripts of the renderer's calls (command buffers on the main, upload
// and asynchronous compute targets, dispatches, copies, fills, render passes with draws, queue
// events that split a seq, residency calls from this and another thread, objects dropped right
// after the call that used them) run once on the backend and once through the replay thread, and
// every buffer and texture must end up the same. Each commit also compares the two sides' records
// (ReplayBackend::Report). A third run changes between the replay thread and direct calls.
// Exit 77: no Metal 4 device.
#import <Metal/Metal.h>

#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <unistd.h>

#include <atomic>
#include <memory>
#include <random>
#include <string>
#include <thread>
#include <vector>

#include "ps4_gnm_backend_metal4.h"
#include "ps4_gnm_backend_replay.h"

using namespace ps4gnm;

namespace {

#define CHECK(c) \
    do { \
        if (!(c)) { \
            fprintf(stderr, "FAIL %s:%d: %s\n", __FILE__, __LINE__, #c); \
            exit(1); \
        } \
    } while (0)

const char* const kShaders = R"MSL(
#include <metal_stdlib>
using namespace metal;
kernel void mix(device uint* dst [[buffer(0)]], device const uint* src [[buffer(1)]], constant uint4& k [[buffer(2)]],
                uint i [[thread_position_in_grid]]) {
    dst[i] = dst[i] * 31u + src[(i + k.y) % k.z] + k.x;
}
kernel void tex_mix(texture2d<float, access::read> src [[texture(0)]], device uint* dst [[buffer(0)]],
                    constant uint4& k [[buffer(2)]], uint i [[thread_position_in_grid]]) {
    const float4 c = src.read(uint2(i % 32u, (i / 32u) % 32u));
    dst[i] = dst[i] * 17u + pack_float_to_unorm4x8(c) + k.x;
}
struct VOut { float4 pos [[position]]; float4 color; };
vertex VOut vs(uint v [[vertex_id]], constant float4* p [[buffer(0)]]) {
    const float2 c[3] = {float2(-1, -1), float2(1, -1), float2(-1, 1)};
    VOut o;
    o.pos = float4(c[v] * p[0].xy + p[0].zw, 0.5, 1);
    o.color = p[1];
    return o;
}
fragment float4 fs(VOut in [[stage_in]]) { return in.color; }
)MSL";

constexpr int kBuffers = 6, kTextures = 3;
constexpr uint32_t kWords = 4096, kSide = 32;
thread_local bool t_holds = false;

struct Rig {
    id<MTLDevice> dev;
    id<MTLComputePipelineState> mix, tex_mix;
    id<MTLRenderPipelineState> draw;
};

struct Result {
    std::vector<uint32_t> words;
    uint64_t asserts = 0;
    ReplayBackend::Report report{};
};

std::atomic<uint64_t> g_done{0}, g_failed{0};
void Done(void*, const GnmCompletion& c) {
    if (c.failed) g_failed.fetch_add(1);
    g_done.store(c.seq);
}

enum Mode { kPlain, kReplay, kMixed };

Result RunScript(const Rig& rig, uint32_t seed, Mode mode, int works) {
    g_done = 0;
    g_failed = 0;
    std::unique_ptr<GnmBackend> be = MakeMetal4Backend();
    ReplayBackend* rb = nullptr;
    // the smallest ring, so that it fills
    if (mode != kPlain) be.reset(rb = new ReplayBackend(std::move(be), [] { return t_holds; }, 10));
    std::string why;
    if (!be->Init(rig.dev, &why)) {
        fprintf(stderr, "Init: %s\n", why.c_str());
        exit(1);
    }
    t_holds = true;
    std::mt19937 rng(seed);
    const auto pick = [&](uint32_t n) { return (uint32_t)(rng() % n); };

    id<MTLBuffer> buf[kBuffers];
    id<MTLTexture> tex[kTextures];
    for (int i = 0; i < kBuffers; ++i) {
        buf[i] = [rig.dev newBufferWithLength:kWords * 4 options:MTLResourceStorageModeShared];
        uint32_t* w = (uint32_t*)buf[i].contents;
        for (uint32_t k = 0; k < kWords; ++k) w[k] = k * 2654435761u + (uint32_t)i;
        be->MakeResident(buf[i], GnmResidencyClass::Guest);
    }
    for (int i = 0; i < kTextures; ++i) {
        MTLTextureDescriptor* td = [MTLTextureDescriptor texture2DDescriptorWithPixelFormat:MTLPixelFormatRGBA8Unorm
                                                                                      width:kSide height:kSide mipmapped:NO];
        td.usage = MTLTextureUsageRenderTarget | MTLTextureUsageShaderRead | MTLTextureUsagePixelFormatView;
        td.storageMode = MTLStorageModeShared;
        tex[i] = [rig.dev newTextureWithDescriptor:td];
        const std::vector<uint32_t> px(kSide * kSide, 0x40302010u * (uint32_t)(i + 1));
        [tex[i] replaceRegion:MTLRegionMake2D(0, 0, kSide, kSide) mipmapLevel:0 withBytes:px.data() bytesPerRow:kSide * 4];
        be->MakeResident(tex[i], GnmResidencyClass::Texture);
    }
    id<MTLSharedEvent> ev = [rig.dev newSharedEvent];
    uint64_t ev_value = 0, seq = 0;

    const auto open_main = [&] {
        if (be->CmdOpen(GnmCmdTarget::Main)) return;
        CHECK(be->WaitForRoom(seq, 8, 10000));
        be->BeginCmd(GnmCmdTarget::Main, [NSString stringWithFormat:@"main %llu", (unsigned long long)seq], false);
    };
    const auto end = [&] {
        if (be->OpenEncoder() != GnmEncoder::None) be->EndEncoder();
    };
    const auto commit = [&] {
        end();
        be->Commit(++seq, Done, nullptr);
    };
    const auto compute = [&] {
        if (be->OpenEncoder() == GnmEncoder::Compute) return;
        end();
        be->BeginCompute(true);
    };
    const auto dispatch = [&] {
        const uint32_t d = pick(kBuffers), s = (d + 1 + pick(kBuffers - 1)) % kBuffers;
        const uint32_t k[4] = {pick(1000), pick(kWords), kWords, 0};
        be->BindBytes(GnmStage::Compute, 2, k, sizeof(k));
        be->BindBuffer(GnmStage::Compute, 0, buf[d], 0);
        if (pick(3) == 0) {
            // a view nobody keeps: the replay thread must find it alive
            @autoreleasepool {
                id<MTLTexture> view = [tex[pick(kTextures)] newTextureViewWithPixelFormat:MTLPixelFormatRGBA8Unorm];
                be->SetComputePipeline(rig.tex_mix);
                be->BindTexture(GnmStage::Compute, 0, view);
            }
        } else {
            be->SetComputePipeline(rig.mix);
            be->BindBuffer(GnmStage::Compute, 1, buf[s], 0);
            if (pick(2)) be->BindBufferOffset(GnmStage::Compute, 1, 0);
        }
        be->DispatchThreads(MTLSizeMake(kWords, 1, 1), MTLSizeMake(64, 1, 1));
    };
    for (int w = 0; w < works; ++w) {
        if (mode == kMixed && pick(40) == 0) rb->SetDirect(pick(2) != 0);
        else if (mode != kMixed && pick(40) == 0) (void)pick(2); // the same numbers in every mode
        open_main();
        switch (pick(12)) {
        case 0:
        case 1:
        case 2:
            compute();
            dispatch();
            break;
        case 3: { // copies and fills
            end();
            be->BeginCopies();
            const uint32_t d = pick(kBuffers), s = (d + 1) % kBuffers;
            be->CopyBuffer(buf[s], 256 * pick(8), buf[d], 256 * pick(8), 1024);
            be->FillBuffer(buf[(d + 2) % kBuffers], 4 * pick(100), 64, (uint8_t)pick(256));
            be->CopyTexture(tex[0], tex[1 + pick(kTextures - 1)]);
            be->CopyTextureToBuffer(tex[pick(kTextures)], MTLSizeMake(kSide, kSide, 1), buf[d], kSide * 4, 0, 0,
                                    MTLOriginMake(0, 0, 0));
            be->CopyBufferToTexture(buf[s], 0, kSide * 4, 0, MTLSizeMake(kSide / 2, kSide / 2, 1), tex[pick(kTextures)], 0, 0,
                                    MTLOriginMake(4, 4, 0));
            be->CopyTextureRegion(tex[1], 0, 0, MTLOriginMake(0, 0, 0), MTLSizeMake(8, 8, 1), tex[2], 0, 0,
                                  MTLOriginMake(pick(16), 3, 0));
            be->EndEncoder();
            break;
        }
        case 4:
        case 5: { // a render pass with draws
            end();
            GnmPassDesc d;
            d.color[0].tex = tex[pick(kTextures)];
            d.color[0].load = pick(2) ? GnmLoad::Clear : GnmLoad::Load;
            d.clear_color[0] = MTLClearColorMake(pick(256) / 255.0, 0.5, 0.25, 1);
            d.width = d.height = kSide;
            CHECK(be->BeginRender(d));
            be->SetRenderPipeline(rig.draw);
            GnmFixedState f;
            f.vp = {0, 0, (double)kSide, (double)kSide, 0, 1};
            f.sc = {0, 0, kSide, kSide};
            be->SetFixed(f, kGnmFixedViewport | kGnmFixedScissor);
            for (uint32_t n = 1 + pick(6); n--;) {
                const float p[8] = {0.1f * (float)pick(8), 0.1f * (float)pick(8), 0.1f * (float)pick(5), 0,
                                    (float)pick(256) / 255.f, (float)pick(256) / 255.f, 0, 1};
                be->BindBytes(GnmStage::Vertex, 0, p, sizeof(p));
                GnmDraw g;
                g.count = 3;
                be->Draw(g);
            }
            be->EndEncoder();
            break;
        }
        case 6: { // work on the upload target, its encoder left open for the commit to end
            const GnmCmdTarget prev = be->Target();
            end();
            if (!be->CmdOpen(GnmCmdTarget::Upload)) be->BeginCmd(GnmCmdTarget::Upload, @"upload", false);
            be->UseTarget(GnmCmdTarget::Upload);
            if (be->OpenEncoder() != GnmEncoder::Compute) be->BeginCompute(true);
            dispatch();
            be->UseTarget(prev);
            break;
        }
        case 7: // a signal, and a wait for it: after recorded work it splits the seq
            end();
            be->QueueSignal(ev, ++ev_value);
            if (pick(2)) be->QueueWait(ev, ev_value);
            break;
        case 8: // a buffer of its own, gone right after its use
            @autoreleasepool {
                id<MTLBuffer> b = [rig.dev newBufferWithLength:kWords * 4 options:MTLResourceStorageModeShared];
                memset(b.contents, (int)pick(256), kWords * 4);
                be->MakeResident(b, GnmResidencyClass::Builtin);
                end();
                be->BeginCopies();
                be->CopyBuffer(b, 0, buf[pick(kBuffers)], 0, 512);
                be->EndEncoder();
                be->Evict(b, seq + 1);
            }
            break;
        case 9: { // residency calls of a thread that does not hold the encoder's state
            std::thread([&] {
                id<MTLBuffer> b = [rig.dev newBufferWithLength:4096 options:MTLResourceStorageModeShared];
                be->MakeResident(b, GnmResidencyClass::Guest);
                be->Evict(b, 1);
            }).join();
            break;
        }
        case 10:
            commit();
            break;
        case 11:
            be->NoteFrameEnd();
            if (pick(8) == 0) { // drained, as the renderer's WaitAll
                commit();
                CHECK(be->WaitForRoom(seq, 1, 10000));
                CHECK(be->CompletedSeq() >= seq);
            }
            break;
        }
    }
    open_main();
    commit();
    CHECK(be->WaitForRoom(seq, 1, 10000));
    for (int i = 0; i < 10000 && g_done.load() < seq; ++i) usleep(1000);
    CHECK(g_done.load() == seq); // every completion ran
    CHECK(g_failed.load() == 0);

    Result r;
    for (int i = 0; i < kBuffers; ++i) {
        const uint32_t* w = (const uint32_t*)buf[i].contents;
        r.words.insert(r.words.end(), w, w + kWords);
    }
    for (int i = 0; i < kTextures; ++i) {
        std::vector<uint32_t> px(kSide * kSide);
        [tex[i] getBytes:px.data() bytesPerRow:kSide * 4 fromRegion:MTLRegionMake2D(0, 0, kSide, kSide) mipmapLevel:0];
        r.words.insert(r.words.end(), px.begin(), px.end());
    }
    r.asserts = be->Stats().residency_asserts;
    if (rb) {
        rb->DrainRing();
        r.report = rb->GetReport();
        CHECK(r.report.checked == seq); // every commit's records were compared
        CHECK(r.report.differ == 0);
    }
    be.reset();
    t_holds = false;
    return r;
}

} // namespace

int main(int argc, char** argv) {
    @autoreleasepool {
        id<MTLDevice> dev = MTLCreateSystemDefaultDevice();
        if (!dev || ![dev supportsFamily:MTLGPUFamilyMetal4]) return 77;
        Rig rig;
        rig.dev = dev;
        NSError* err = nil;
        id<MTLLibrary> lib = [dev newLibraryWithSource:[NSString stringWithUTF8String:kShaders] options:nil error:&err];
        if (!lib) {
            fprintf(stderr, "shaders: %s\n", err.localizedDescription.UTF8String);
            return 1;
        }
        rig.mix = [dev newComputePipelineStateWithFunction:[lib newFunctionWithName:@"mix"] error:&err];
        rig.tex_mix = [dev newComputePipelineStateWithFunction:[lib newFunctionWithName:@"tex_mix"] error:&err];
        MTLRenderPipelineDescriptor* pd = [MTLRenderPipelineDescriptor new];
        pd.vertexFunction = [lib newFunctionWithName:@"vs"];
        pd.fragmentFunction = [lib newFunctionWithName:@"fs"];
        pd.colorAttachments[0].pixelFormat = MTLPixelFormatRGBA8Unorm;
        rig.draw = [dev newRenderPipelineStateWithDescriptor:pd error:&err];
        CHECK(rig.mix && rig.tex_mix && rig.draw);
        const int seeds = argc > 1 ? atoi(argv[1]) : 6, works = argc > 2 ? atoi(argv[2]) : 1500;
        uint64_t commits = 0, full = 0, commands = 0;
        for (int s = 1; s <= seeds; ++s) {
            @autoreleasepool {
                const Result plain = RunScript(rig, (uint32_t)s, kPlain, works);
                // the script is deterministic: without this the comparison would prove nothing
                const Result again = RunScript(rig, (uint32_t)s, kPlain, works);
                CHECK(plain.words == again.words);
                for (Mode m : {kReplay, kMixed}) {
                    const Result r = RunScript(rig, (uint32_t)s, m, works);
                    if (r.words != plain.words) {
                        size_t n = 0, first = 0;
                        for (size_t i = plain.words.size(); i-- > 0;)
                            if (r.words[i] != plain.words[i]) ++n, first = i;
                        fprintf(stderr, "FAIL seed %d mode %d: %zu of %zu words differ, the first at %zu\n", s, m, n,
                                plain.words.size(), first);
                        return 1;
                    }
                    CHECK(r.asserts == plain.asserts);
                    commits += r.report.checked, full += r.report.ring.full_waits, commands += r.report.ring.commands;
                }
            }
        }
        CHECK(full > 0 && commits > 0);
        printf("PASS replay: %d scripts of %d works, %llu commits compared, %llu commands, ring full %llu times\n", seeds,
               works, (unsigned long long)commits, (unsigned long long)commands, (unsigned long long)full);
    }
    return 0;
}
