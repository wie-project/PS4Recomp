// SPDX-License-Identifier: GPL-2.0-or-later
// The persistent shader caches keep their bulk on disk: a translation cached in the session and by
// an earlier one comes back whole although the templates in memory carry no SPIR-V or MSL, and a
// stored Metal library still builds pipelines after its file was unlinked (it is mapped, not
// read). Run by TestMetalShaderStore (pkg/runtime): "write", then "read" in a new process.

#import <Foundation/Foundation.h>
#import <Metal/Metal.h>

#include <stdio.h>
#include <string.h>
#include <unistd.h>
#include <string>

#include "gcn_recompiler.h"
#include "ps4_gnm_library_store.h"
#include "ps4_gnm_shader_cache.h"

extern "C" int ps4_current_game_key(char* key, size_t n) {
    snprintf(key, n, "TEST00001");
    return 1;
}

namespace {

int g_failed = 0;
void Check(bool ok, const char* what) {
    if (ok) return;
    fprintf(stderr, "FAIL: %s\n", what);
    g_failed = 1;
}

// s_mov vcc_hi, <footer offset>; v_mov v1, 0; buffer_store_dword v0 (user data s[0:3]); s_endpgm; footer
alignas(8) uint32_t g_code[16] = {0xBEEB03FFu, 2u, 0x7E020280u, 0xE0701000u, 0x80000001u, 0xBF810000u};
constexpr uint64_t kAddr = 0x10000;

bool ReadGuest(void*, uint64_t addr, void* out, uint64_t n) {
    if (addr < kAddr || addr + n > kAddr + sizeof(g_code)) return false;
    memcpy(out, (const uint8_t*)g_code + (addr - kAddr), n);
    return true;
}

gcn_shader* Translate(const gcn_runtime_info& rt, const uint32_t ud[16]) {
    gcn_compile_desc d{};
    d.hw_stage = GCN_HW_CS;
    d.sw_stage = GCN_SW_COMPUTE;
    d.code_addr = kAddr;
    memcpy(d.user_data, ud, 64);
    d.runtime = &rt;
    d.read_guest = ReadGuest;
    d.flags = GCN_COMPILE_EMIT_MSL;
    gcn_shader* sh = nullptr;
    char err[256] = {0};
    if (gcn_compile(&d, &sh, err, sizeof(err)) != GCN_OK) fprintf(stderr, "compile: %s\n", err);
    return sh;
}

void TestTranslations(bool write) {
    memcpy(&g_code[6], "OrbShdr\x01", 8);
    g_code[8] = 24u << 8; // program length in bytes
    g_code[10] = 0x1234;  // program hash
    gcn_runtime_info rt{};
    rt.hw_stage = GCN_HW_CS;
    rt.sw_stage = GCN_SW_COMPUTE;
    rt.num_allocated_vgprs = 4;
    rt.num_user_data = 4;
    rt.cs.workgroup_size[0] = rt.cs.workgroup_size[1] = rt.cs.workgroup_size[2] = 1;
    const uint32_t ud[16] = {0x600000, 0, 4096, 4 | (5 << 3) | (6 << 6) | (7 << 9) | (4 << 12) | (4 << 15)};
    gcn_profile profile;
    gcn_profile_default_metal(&profile);
    gcn_msl_options msl;
    gcn_msl_options_default(&msl);
    ps4gnm_shader_cache::Start(profile, msl);
    Check(ps4gnm_shader_cache::Enabled(), "translation cache opened");
    ps4gnm_shader_cache::Key key;
    Check(ps4gnm_shader_cache::MakeKey(GCN_HW_CS, GCN_SW_COMPUTE, rt, kAddr, ReadGuest, nullptr, &key), "key");
    gcn_shader* fresh = Translate(rt, ud);
    Check(fresh && gcn_shader_msl(fresh), "translated");
    if (g_failed) return;
    if (write) {
        Check(!ps4gnm_shader_cache::Lookup(key, kAddr, ud, ReadGuest, nullptr), "nothing cached yet");
        ps4gnm_shader_cache::Store(key, fresh);
    }
    // the file is written, or read at startup, in the background
    gcn_shader* hit = nullptr;
    for (int i = 0; i < 500 && !hit; ++i) {
        hit = ps4gnm_shader_cache::Lookup(key, kAddr, ud, ReadGuest, nullptr);
        if (!hit) usleep(10000);
    }
    Check(hit != nullptr, write ? "hit in the session that stored it" : "hit in a later session");
    if (!hit) return;
    std::string why;
    Check(ps4gnm_shader_cache::SameTranslation(hit, fresh, &why), why.c_str());
    size_t words = 0;
    gcn_shader_spirv(hit, &words);
    Check(words != 0, "the hit has its SPIR-V");
    gcn_shader_release_code(hit, 0);
    gcn_shader_spirv(hit, &words);
    Check(words == 0 && gcn_shader_msl(hit), "SPIR-V released, MSL kept");
    gcn_shader_release_code(hit, 1);
    Check(!gcn_shader_msl(hit), "MSL released");
    Check(gcn_shader_is_compatible(hit, ud, &rt, ReadGuest, nullptr), "still comparable with a draw");
}

void TestLibraries(id<MTLDevice> dev, const std::string& dir, bool write) {
    const char* src = "#include <metal_stdlib>\nusing namespace metal;\n"
                      "kernel void main0(device uint* o [[buffer(0)]]) { o[0] = 4711; }\n";
    MTLCompileOptions* opt = [MTLCompileOptions new];
    const ps4gnm_lib_store::Key k = ps4gnm_lib_store::MakeKey(src, strlen(src));
    Check(ps4gnm_lib_store::Open(dev, dir, opt, 64u << 20), "library store opened");
    NSError* e = nil;
    if (write) {
        MTLComputePipelineDescriptor* d = [MTLComputePipelineDescriptor new];
        d.computeFunction = [[dev newLibraryWithSource:@(src) options:opt error:&e] newFunctionWithName:@"main0"];
        ps4gnm_lib_store::StoreCompute(k, d);
        Check(ps4gnm_lib_store::Flush(30) && ps4gnm_lib_store::Has(k), "library stored");
        return;
    }
    id<MTLFunction> fn = ps4gnm_lib_store::Load(k, ps4gnm_lib_store::kKernel, nullptr);
    Check(fn != nil, "library loaded");
    const std::string path = ps4gnm_lib_store::Dir() + "/" + ps4gnm_lib_store::FileName(k);
    Check(unlink(path.c_str()) == 0, "entry unlinked");
    id<MTLComputePipelineState> pso = fn ? [dev newComputePipelineStateWithFunction:fn error:&e] : nil;
    Check(pso != nil, "pipeline from the mapped library");
    if (!pso) return;
    id<MTLBuffer> out = [dev newBufferWithLength:16 options:MTLResourceStorageModeShared];
    id<MTLCommandBuffer> cb = [[dev newCommandQueue] commandBuffer];
    id<MTLComputeCommandEncoder> enc = [cb computeCommandEncoder];
    [enc setComputePipelineState:pso];
    [enc setBuffer:out offset:0 atIndex:0];
    [enc dispatchThreadgroups:MTLSizeMake(1, 1, 1) threadsPerThreadgroup:MTLSizeMake(1, 1, 1)];
    [enc endEncoding];
    [cb commit];
    [cb waitUntilCompleted];
    Check(*(const uint32_t*)out.contents == 4711, "its result");

    // A damaged entry is refused and deleted.
    FILE* f = fopen(path.c_str(), "wb");
    fputs("damaged", f);
    fclose(f);
    Check(ps4gnm_lib_store::Load(k, ps4gnm_lib_store::kKernel, nullptr) == nil, "damaged entry refused");
    Check(access(path.c_str(), F_OK) != 0, "damaged entry deleted");
}

} // namespace

int main(int argc, char** argv) {
    @autoreleasepool {
        if (argc != 3) return 2;
        id<MTLDevice> dev = MTLCreateSystemDefaultDevice();
        if (!dev) return 77;
        setenv("PS4RECOMP_CACHE_DIR", argv[2], 1);
        const bool write = strcmp(argv[1], "write") == 0;
        TestTranslations(write);
        TestLibraries(dev, argv[2], write);
        return g_failed;
    }
}
