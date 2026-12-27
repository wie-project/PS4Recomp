// SPDX-License-Identifier: GPL-2.0-or-later
// Filling the library store before play (ps4_gnm_prepare.h): texts of a pack become store entries, marked
// unused until the game loads them, and a text Metal refuses fails alone. Run by TestMetalShaderPrepare
// (pkg/runtime) with a scratch directory.

#import <Foundation/Foundation.h>
#import <Metal/Metal.h>

#include <stdio.h>
#include <string.h>
#include <unistd.h>
#include <string>
#include <vector>

#include "archive_probe.h"
#include "ps4_gnm_compile_options.h"
#include "ps4_gnm_library_store.h"
#include "ps4_gnm_pipeline_archive.h"
#include "ps4_gnm_pipeline_state.h"
#include "ps4_gnm_prepare.h"

namespace {

namespace ls = ps4gnm_lib_store;
namespace pr = ps4gnm_prepare;
namespace ar = ps4gnm_pso_archive;
namespace st = ps4gnm_pipeline_state;

int g_failed = 0;
void Check(bool ok, const char* what) {
    if (ok) return;
    fprintf(stderr, "FAIL: %s\n", what);
    g_failed = 1;
}

const char* kCs = "#include <metal_stdlib>\nusing namespace metal;\n"
                  "kernel void main0(device uint* b [[buffer(0)]], uint i [[thread_position_in_grid]]) { b[i] = i; }\n";
const char* kVs = "#include <metal_stdlib>\nusing namespace metal;\nstruct main0_out\n{\n    float4 p [[position]];\n};\n"
                  "vertex main0_out main0(uint v [[vertex_id]]) { main0_out o; o.p = float4(float(v)); return o; }\n";
const char* kCapture = "#include <metal_stdlib>\nusing namespace metal;\n"
                       "vertex void main0(uint v [[vertex_id]], device float4* o [[buffer(7)]]) { o[v] = float4(float(v)); }\n";
const char* kPs = "#include <metal_stdlib>\nusing namespace metal;\n"
                  "struct main0_out\n{\n    float4 frag_color0 [[color(0)]];\n    uint4 frag_color2 [[color(2)]];\n"
                  "    float gl_FragDepth [[depth(any)]];\n};\n"
                  "struct main0_in\n{\n    float4 fs_in_attr0_v0 [[user(locn0), flat]];\n    float2 fs_bary0 [[user(locn120)]];\n};\n"
                  "fragment main0_out main0(main0_in in [[stage_in]])\n{\n    main0_out o = {};\n"
                  "    o.frag_color0 = in.fs_in_attr0_v0 + in.fs_bary0.xyxy;\n    o.frag_color2 = uint4(1u);\n"
                  "    o.gl_FragDepth = 0.5;\n    return o;\n}\n";
const char* kBad = "kernel void main0( {}\n";

void Put(std::vector<uint8_t>& pack, uint32_t kind, const char* msl) {
    const uint32_t h[3] = {0x4c534d50u, kind, (uint32_t)strlen(msl)};
    pack.insert(pack.end(), (const uint8_t*)h, (const uint8_t*)h + sizeof(h));
    pack.insert(pack.end(), msl, msl + strlen(msl));
}

void TestPack() {
    std::vector<uint8_t> pack;
    Put(pack, pr::kCompute, "abc");
    Put(pack, pr::kExpansion, "");
    size_t at = 0;
    pr::Text t;
    Check(pr::NextText(pack.data(), pack.size(), &at, &t) && t.kind == pr::kCompute && t.msl == "abc", "first text");
    Check(pr::NextText(pack.data(), pack.size(), &at, &t) && t.kind == pr::kExpansion && t.msl.empty(), "empty text");
    Check(!pr::NextText(pack.data(), pack.size(), &at, &t), "end of the pack");
    at = 0;
    Check(!pr::NextText(pack.data(), 14, &at, &t) && at == 0, "a text cut short");
    pack[4] = 9;
    Check(!pr::NextText(pack.data(), pack.size(), &at, &t), "an unknown kind");
}

void TestInterface() {
    const pr::PixelInterface p = pr::ParsePixel(kPs);
    Check(p.inputs.size() == 2 && p.inputs[0].first == "float4" && p.inputs[0].second == 0 &&
              p.inputs[1].first == "float2" && p.inputs[1].second == 120, "pixel inputs");
    Check(p.colors.size() == 2 && p.colors[0] == std::make_pair(0u, 'f') && p.colors[1] == std::make_pair(2u, 'u'),
          "pixel outputs");
    Check(p.depth && !p.stencil, "depth output");
    Check(pr::ParsePixel("fragment void main0() {}\n").inputs.empty(), "no interface");
}

id<MTLFunction> Load(const char* msl, uint32_t stage) {
    return ls::Load(ls::MakeKey(msl, strlen(msl)), stage, nullptr);
}

bool Unused(const char* msl) {
    ls::Key full;
    uint32_t stage = 0;
    bool unused = false;
    return ls::Peek(ls::MakeKey(msl, strlen(msl)), &full, &stage, &unused) && unused;
}

void TestStore(const char* dir) {
    id<MTLDevice> dev = MTLCreateSystemDefaultDevice();
    if (!dev) exit(77);
    Check(ls::Open(dev, dir, ps4gnm::ShaderCompileOptions(), 64u << 20), "store opened");
    std::vector<uint8_t> pack;
    Put(pack, pr::kCompute, kCs);
    Put(pack, pr::kVertex, kVs);
    Put(pack, pr::kCapture, kCapture);
    Put(pack, pr::kPixel, kPs);
    Put(pack, pr::kCompute, kBad);
    pr::Progress p = pr::Run(dev, pack, 2, 0, nullptr);
    Check(p.total == 5 && p.done == 5 && p.stored == 4 && p.failed == 1 && p.present == 0, "four stored, one refused");
    p = pr::Run(dev, pack, 1, 4, nullptr);
    Check(p.total == 4 && p.present == 4 && p.stored == 0, "there already");
    Check(Unused(kCs) && Unused(kVs) && Unused(kCapture) && Unused(kPs), "prepared entries are unused");
    Check(ls::Load(ls::MakeKey(kCs, strlen(kCs)), ls::kKernel, nullptr, false) && ls::Flush(10) && Unused(kCs),
          "loading one ahead does not make it used");
    id<MTLFunction> cs = Load(kCs, ls::kKernel), vs = Load(kVs, ls::kVertex), ps = Load(kPs, ls::kFragment);
    Check(cs && vs && ps && Load(kCapture, ls::kVertex), "functions load by stage");
    NSError* e = nil;
    Check([dev newComputePipelineStateWithFunction:cs error:&e] != nil, "compute pipeline");
    MTLRenderPipelineDescriptor* d = [MTLRenderPipelineDescriptor new];
    d.vertexFunction = vs;
    d.depthAttachmentPixelFormat = MTLPixelFormatDepth32Float;
    Check([dev newRenderPipelineStateWithDescriptor:d error:&e] != nil, "vertex pipeline");
    Check(ls::Flush(10), "use marks written");
    Check(!Unused(kCs) && !Unused(kVs) && !Unused(kCapture) && !Unused(kPs), "loaded entries are used");
    Check(Load(kCs, ls::kKernel) != nil, "a used entry still loads");
    // an entry the game's own pipelines write is a used one
    const char* own = "#include <metal_stdlib>\nusing namespace metal;\nkernel void main0(device uint* b [[buffer(0)]]) { *b = 7; }\n";
    id<MTLLibrary> lib = [dev newLibraryWithSource:@(own) options:ps4gnm::ShaderCompileOptions() error:&e];
    MTLComputePipelineDescriptor* c = [MTLComputePipelineDescriptor new];
    c.computeFunction = [lib newFunctionWithName:@"main0"];
    ls::StoreCompute(ls::MakeKey(own, strlen(own)), c);
    Check(ls::Flush(10) && ls::Has(ls::MakeKey(own, strlen(own))) && !Unused(own), "the game's entries are used");
}

// A pipeline key as the renderer writes it.
std::string Key(uint64_t vs, uint64_t ps, uint32_t color, bool attribute) {
    std::string k;
    const auto put = [&](const auto& v) { k.append((const char*)&v, sizeof(v)); };
    put(vs);
    put(ps);
    for (int i = 0; i < 8; ++i) {
        put(i == 0 || i == 2 ? color : 0u);
        if ((i != 0 && i != 2) || !color) continue;
        put(0xfu);
        for (uint32_t b : {1u, 4u, 5u, 0u, 1u, 0u, 0u}) put(b); // source alpha, one minus source alpha
    }
    for (uint32_t v : {(uint32_t)MTLPixelFormatDepth32Float, 1u, 0u, 0u}) put(v);
    if (attribute) for (uint32_t v : {(uint32_t)MTLVertexFormatFloat3, 4u, 9u, 16u, 1u, 1u, 3u}) put(v);
    return k;
}

void TestState() {
    st::State s;
    const std::string k = Key(1, 2, MTLPixelFormatRGBA16Uint, true);
    Check(st::Parse(k.data(), k.size(), &s), "a key parses");
    Check(s.vs == 1 && s.ps == 2 && s.colors[0].format == MTLPixelFormatRGBA16Uint && s.colors[1].format == 0 &&
              s.colors[2].blend[1] == 4 && s.depth_format == MTLPixelFormatDepth32Float && s.samples == 1,
          "its fields");
    Check(s.attributes.size() == 1 && s.attributes[0].buffer == 9 && s.attributes[0].location == 3, "its attribute");
    MTLRenderPipelineDescriptor* d = st::Describe(s, nil, nil);
    Check(d.colorAttachments[2].pixelFormat == MTLPixelFormatRGBA16Uint && !d.colorAttachments[2].blendingEnabled &&
              d.vertexDescriptor.attributes[3].offset == 4 && d.vertexDescriptor.layouts[9].stride == 16,
          "integer targets do not blend; the vertex layout");
    Check(!st::Parse(k.data(), k.size() - 1, &s) && !st::Parse(k.data(), 20, &s), "cut-off keys");
    std::string f;
    for (const std::string& r : {k, std::string(16, 'x')}) {
        const uint32_t n = (uint32_t)r.size();
        f.append((const char*)&n, 4).append(r);
    }
    f.append("\x40\0\0\0half", 8);
    const auto records = st::Records((const uint8_t*)f.data(), f.size());
    Check(records.size() == 2 && records[0] == k && records[1].size() == st::kComputeKeyBytes, "records, the last one cut off");
    Check(st::StableHash("abcdefgh", 8) != st::StableHash("abcdefgi", 8), "stable hash");
}

// After TestStore: the store holds kCs, kVs and kPs.
void TestPipelines(const char* dir) {
    id<MTLDevice> dev = MTLCreateSystemDefaultDevice();
    Check(ar::Open(dev, dir, 64u << 20), "archive opened");
    const auto h1 = [](const char* m) { return ls::MakeKey(m, strlen(m)).h1; };
    const uint64_t cs[2] = {h1(kCs), 64};
    const std::vector<std::string> states = {
        Key(h1(kVs), 0, 0, false), std::string((const char*)cs, sizeof(cs)),
        Key(h1(kVs), 12345, 0, false), // a pixel shader without an entry
        "bad",
    };
    std::vector<uint64_t> built;
    pr::Progress p = pr::RunPipelines(dev, states, 2, nullptr, &built);
    Check(p.total == 4 && p.done == 4 && p.stored == 2 && p.present == 1 && p.failed == 1 && built.size() == 2,
          "two built, one without its shader, one not a key");
    for (int i = 0; i < 2; ++i) Check(ar::Contains(st::StableHash(states[i].data(), states[i].size())), "archived");
    p = pr::RunPipelines(dev, {states[0], states[1]}, 2, nullptr, &built);
    Check(p.present == 2 && p.stored == 0 && built.size() == 2, "there already");
}

// ---- A session's libraries that did not reach the store ----

constexpr int kSession = 24;
std::string SessionText(int i) {
    return "#include <metal_stdlib>\nusing namespace metal;\nkernel void main0(device uint* b [[buffer(0)]], uint i "
           "[[thread_position_in_grid]]) { b[i] = i * " + std::to_string(i + 3) + "u; }\n";
}

// What the renderer does for each new shader: its text into the MSL cache, its library, a pipeline.
void CompileSession(id<MTLDevice> dev, const std::string& msl_dir) {
    [[NSFileManager defaultManager] createDirectoryAtPath:@(msl_dir.c_str()) withIntermediateDirectories:YES attributes:nil
                                                    error:nil];
    for (int i = 0; i < kSession; ++i) {
        const std::string t = SessionText(i);
        const ls::Key k = ls::MakeKey(t.data(), t.size());
        char name[32];
        snprintf(name, sizeof(name), "/%016llx.metal", (unsigned long long)k.h1);
        if (FILE* f = fopen((msl_dir + name).c_str(), "wb")) {
            fwrite(t.data(), 1, t.size(), f);
            fclose(f);
        }
        NSError* e = nil;
        id<MTLLibrary> lib = [dev newLibraryWithSource:@(t.c_str()) options:ps4gnm::ShaderCompileOptions() error:&e];
        MTLComputePipelineDescriptor* d = [MTLComputePipelineDescriptor new];
        d.computeFunction = [lib newFunctionWithName:@"main0"];
        ls::StoreCompute(k, d);
    }
}

int SessionStored() {
    int n = 0;
    for (int i = 0; i < kSession; ++i) {
        const std::string t = SessionText(i);
        ls::Key full;
        uint32_t stage;
        bool unused = true;
        n += ls::Peek(ls::MakeKey(t.data(), t.size()), &full, &stage, &unused) && !unused;
    }
    return n;
}

// Killed right after the compiles: nothing waits for the store's writers.
void TestKilled(id<MTLDevice> dev, const std::string& dir) {
    Check(ls::Open(dev, dir, ps4gnm::ShaderCompileOptions(), 64u << 20), "store opened");
    CompileSession(dev, dir + "/msl");
    if (!g_failed) _exit(0);
}

// The next start: all of them are there before the game draws, and only once.
void TestNextStart(id<MTLDevice> dev, const std::string& dir) {
    Check(ls::Open(dev, dir, ps4gnm::ShaderCompileOptions(), 64u << 20), "store opened");
    const std::vector<uint8_t> pack = pr::MissingTexts(dir + "/msl");
    Check(!pack.empty(), "the killed session lost libraries");
    const pr::Progress p = pr::Run(dev, pack, 4, 0, nullptr, true);
    Check(p.failed == 0 && p.stored == p.total, "lost libraries compiled");
    Check(SessionStored() == kSession, "every library of the killed session is there");
    Check(pr::MissingTexts(dir + "/msl").empty(), "nothing left for the start after that");
}

// A quit with the save budget: everything queued is written.
void TestQuit(id<MTLDevice> dev, const std::string& dir) {
    Check(ls::Open(dev, dir, ps4gnm::ShaderCompileOptions(), 64u << 20), "store opened");
    CompileSession(dev, dir + "/msl");
    ls::Hurry();
    Check(ls::Flush(20) && ls::Queued() == 0, "quit: all written");
    Check(SessionStored() == kSession, "quit: every library is there");
}

void TestKinds() {
    Check(pr::KindOf(kCs) == pr::kCompute && pr::KindOf(kVs) == pr::kVertex && pr::KindOf(kCapture) == pr::kCapture &&
              pr::KindOf(kPs) == pr::kPixel, "stages by entry point");
    Check(pr::KindOf("x\n[[ early_fragment_tests ]] fragment void main0(main0_in in [[stage_in]])\n") == pr::kPixel &&
              pr::KindOf("no shader") == 0, "a fragment attribute; no entry point");
}

} // namespace

int main(int argc, char** argv) {
    if (argc == 3) {
        @autoreleasepool {
            id<MTLDevice> dev = MTLCreateSystemDefaultDevice();
            if (!dev || !DeviceKeepsBinaryArchives(dev)) return 77;
            if (!strcmp(argv[2], "killed")) TestKilled(dev, argv[1]);
            else if (!strcmp(argv[2], "next")) TestNextStart(dev, argv[1]);
            else if (!strcmp(argv[2], "quit")) TestQuit(dev, argv[1]);
            else return 2;
        }
        return g_failed;
    }
    if (argc != 2) return 2;
    @autoreleasepool {
        if (!DeviceKeepsBinaryArchives(MTLCreateSystemDefaultDevice())) return 77;
        TestKinds();
        TestPack();
        TestInterface();
        TestStore(argv[1]);
        TestState();
        TestPipelines(argv[1]);
    }
    return g_failed;
}
