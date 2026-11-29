// SPDX-FileCopyrightText: Copyright 2026 PS4Recomp contributors
// SPDX-License-Identifier: GPL-2.0-or-later
//
// Smoke test for Task 7A:
// - gcn_read_tess_ls_stride & GcnShaderInfo::tess_consts_dword_offset / tess_consts_ptr_base
// - gcn_compile_tess_shaders_msl / gcn_free_tess_shaders_msl (both <= 8 direct buffers and > 8 argument buffers)
// - gcn_compile_gs_shaders_msl / gcn_free_gs_shaders_msl (both <= 8 direct buffers and > 8 argument buffers,
//   plus pass-through VS with and without emulate_depth_negative_one_to_one)
// - Metal runtime compilation (MTLDevice newLibraryWithSource:) of every generated MSL string.

#import <Foundation/Foundation.h>
#import <Metal/Metal.h>

#include <cassert>
#include <cstdio>
#include <cstdlib>
#include <cstring>
#include <string>
#include <vector>

#include "api/gcn_msl.h"
#include "gcn_recompiler.h"

namespace {

struct Region {
    uint64_t base;
    std::vector<uint8_t> data;
};

struct FakeMem {
    std::vector<Region> regions;

    void Add(uint64_t base, const void* p, size_t n) {
        Region r{base, std::vector<uint8_t>(n)};
        std::memcpy(r.data.data(), p, n);
        regions.push_back(std::move(r));
    }

    void Add32(uint64_t base, const std::vector<uint32_t>& w) {
        Add(base, w.data(), w.size() * sizeof(uint32_t));
    }

    static bool Read(void* ctx, uint64_t addr, void* dst, uint64_t size) {
        auto* m = static_cast<FakeMem*>(ctx);
        for (const auto& r : m->regions) {
            if (addr >= r.base && addr + size <= r.base + r.data.size()) {
                std::memcpy(dst, r.data.data() + (addr - r.base), size);
                return true;
            }
        }
        return false;
    }

    static bool ReadGuestMem(void* user, uint64_t guest_va, void* dst, size_t size) {
        return Read(user, guest_va, dst, size);
    }
};

std::vector<uint32_t> WithFooter(std::vector<uint32_t> body, uint64_t hash) {
    std::vector<uint32_t> code = {0xBEEB03FFu, 0u};
    code.insert(code.end(), body.begin(), body.end());
    while (code.size() % 2) {
        code.push_back(0xBF800000u); // s_nop
    }
    code[1] = uint32_t(code.size() / 2 - 1);
    uint8_t bi[32] = {'O', 'r', 'b', 'S', 'h', 'd', 'r', 7};
    const uint32_t length = uint32_t(code.size() * 4);
    uint32_t w = (length & 0xFFFFFFu) << 8;
    std::memcpy(bi + 8, &w, 4);
    std::memcpy(bi + 16, &hash, 8);
    const size_t at = code.size();
    code.resize(at + 8);
    std::memcpy(&code[at], bi, 32);
    return code;
}

std::vector<uint32_t> MakeVSharp(uint64_t base, uint32_t stride, uint32_t num_records,
                                 uint32_t dfmt = 14 /*32_32_32_32*/, uint32_t nfmt = 7 /*float*/) {
    std::vector<uint32_t> v(4);
    v[0] = uint32_t(base);
    v[1] = uint32_t(base >> 32) | (stride << 16);
    v[2] = num_records;
    v[3] = 4u | (5u << 3) | (6u << 6) | (7u << 9) | (nfmt << 12) | (dfmt << 15);
    return v;
}

// GCN instruction encoding helpers
uint32_t EncSMRDLoadDwordx4(uint32_t sdst, uint32_t sbase_reg, uint8_t dw_offset) {
    // s_load_dwordx4 s[sdst:sdst+3], s[sbase_reg:sbase_reg+1], dw_offset
    return (0x18u << 27) | (2u << 22) | (sdst << 15) | ((sbase_reg / 2) << 9) | (1u << 8) | dw_offset;
}

uint32_t EncSMRDBufferLoadDword(uint32_t sdst, uint32_t sbase_reg, uint8_t dw_offset) {
    // s_buffer_load_dword s[sdst], s[sbase_reg:sbase_reg+3], dw_offset
    return (0x18u << 27) | (8u << 22) | (sdst << 15) | ((sbase_reg / 2) << 9) | (1u << 8) | dw_offset;
}

uint32_t EncSOPKMovkI32(uint32_t sdst, uint16_t simm) {
    // s_movk_i32 s[sdst], simm
    return (0xBu << 28) | (0u << 23) | (sdst << 16) | simm;
}

uint32_t EncSOPPSendMsg(uint16_t simm) {
    // s_sendmsg simm (op = 16)
    return (0x17Fu << 23) | (16u << 16) | simm;
}

uint32_t EncVMovB32Imm0(uint32_t vdst) {
    // v_mov_b32 v[vdst], 0 (0x80 = ConstZero)
    return (0x3Fu << 25) | (1u << 9) | (vdst << 17) | 0x80u;
}

uint32_t EncVMovB32FromSgpr(uint32_t vdst, uint32_t sgpr) {
    // v_mov_b32 v[vdst], s[sgpr]
    return (0x3Fu << 25) | (1u << 9) | (vdst << 17) | sgpr;
}

uint32_t EncVAddF32(uint32_t vdst, uint32_t src0, uint32_t vsrc1) {
    // v_add_f32 v[vdst], src0, v[vsrc1] (op = 3)
    return (3u << 25) | (vdst << 17) | (vsrc1 << 9) | src0;
}

void AppendDSWriteB32(std::vector<uint32_t>& code, uint32_t vaddr, uint32_t vdata, uint16_t offset) {
    const uint32_t w0 = (0x36u << 26) | (13u << 18) | uint32_t(offset);
    const uint32_t w1 = (vdata << 8) | vaddr;
    code.push_back(w0);
    code.push_back(w1);
}

void AppendDSReadB32(std::vector<uint32_t>& code, uint32_t vdst, uint32_t vaddr, uint16_t offset) {
    const uint32_t w0 = (0x36u << 26) | (54u << 18) | uint32_t(offset);
    const uint32_t w1 = (vdst << 24) | vaddr;
    code.push_back(w0);
    code.push_back(w1);
}

void AppendMubufLoadDword(std::vector<uint32_t>& code, uint32_t vdst, uint32_t vaddr,
                          uint32_t srsrc_quad, uint32_t soffset_code, uint16_t offset,
                          bool offen, bool glc, bool slc) {
    const uint32_t w0 = (0x38u << 26) | (12u << 18) |
                        (glc ? (1u << 14) : 0u) |
                        (offen ? (1u << 12) : 0u) |
                        (offset & 0xFFFu);
    const uint32_t w1 = (soffset_code << 24) |
                        (slc ? (1u << 22) : 0u) |
                        (srsrc_quad << 16) |
                        (vdst << 8) |
                        vaddr;
    code.push_back(w0);
    code.push_back(w1);
}

void AppendMubufStoreDword(std::vector<uint32_t>& code, uint32_t vdata, uint32_t vaddr,
                           uint32_t srsrc_quad, uint32_t soffset_code, uint16_t offset,
                           bool offen, bool glc, bool slc) {
    const uint32_t w0 = (0x38u << 26) | (28u << 18) |
                        (glc ? (1u << 14) : 0u) |
                        (offen ? (1u << 12) : 0u) |
                        (offset & 0xFFFu);
    const uint32_t w1 = (soffset_code << 24) |
                        (slc ? (1u << 22) : 0u) |
                        (srsrc_quad << 16) |
                        (vdata << 8) |
                        vaddr;
    code.push_back(w0);
    code.push_back(w1);
}

void AppendExp(std::vector<uint32_t>& code, uint32_t target, uint32_t v0, uint32_t v1,
               uint32_t v2, uint32_t v3, bool done) {
    const uint32_t w0 = (0x3Eu << 26) | (done ? (1u << 11) : 0u) | (target << 4) | 0xFu;
    const uint32_t w1 = v0 | (v1 << 8) | (v2 << 16) | (v3 << 24);
    code.push_back(w0);
    code.push_back(w1);
}

// An LS / ES kernel runs without compute stage-in (Metal 4 has none): its fetch shader is
// translated inline and its vertex range comes from the region buffer.
bool CheckTessVertexKernel(const char* label, const gcn_shader* sh, const char* msl) {
    gcn_shader_info info{};
    gcn_shader_get_info(sh, &info);
    const std::string region = "spvStageInRegion [[buffer(" + std::to_string(GCN_TESS_STAGE_IN_REGION_SLOT) + ")]]";
    if (!msl || std::strstr(msl, "[[stage_in]]") || std::strstr(msl, "[[grid_origin]]") ||
        std::strstr(msl, "[[grid_size]]") || !std::strstr(msl, region.c_str()) ||
        !std::strstr(msl, "spvStageInRegion[3]") || !info.fetch_shader_inlined || info.has_fetch_shader ||
        info.num_vertex_attribs != 0) {
        std::fprintf(stderr, "[FAIL] %s: expected an inlined fetch shader and the stage-in region from buffer %d\n",
                     label, GCN_TESS_STAGE_IN_REGION_SLOT);
        return false;
    }
    return true;
}

// The pull variant of the TessEval (for a compute tessellator): a plain vertex function reading its
// domain point at [[vertex_id]].
bool CheckTessEvalPull(const char* label, const char* msl) {
    const std::string domain = "spvTessDomain [[buffer(" + std::to_string(GCN_TESS_DOMAIN_BUFFER_SLOT) + ")]]";
    if (!msl || std::strstr(msl, "[[ patch(") || std::strstr(msl, "[[position_in_patch]]") ||
        std::strstr(msl, "[[patch_id]]") || !std::strstr(msl, domain.c_str()) ||
        !std::strstr(msl, "[[vertex_id]]") || !std::strstr(msl, "gl_TessCoord = spvTessPoint.xyz")) {
        std::fprintf(stderr, "[FAIL] %s: expected a plain vertex function reading the domain point buffer\n", label);
        return false;
    }
    return true;
}

bool ValidateMsl(id<MTLDevice> dev, const char* label, const char* src,
                 const char* fn_name = "main0") {
    if (!src || src[0] == '\0') {
        std::fprintf(stderr, "[FAIL] %s: empty MSL\n", label);
        return false;
    }
    if (!dev) {
        return true;
    }
    @autoreleasepool {
        NSError* err = nil;
        MTLCompileOptions* opts = [MTLCompileOptions new];
        opts.languageVersion = MTLLanguageVersion2_3;
        id<MTLLibrary> lib = [dev newLibraryWithSource:[NSString stringWithUTF8String:src]
                                               options:opts
                                                 error:&err];
        if (!lib) {
            std::fprintf(stderr, "[FAIL] %s Metal compile error: %s\n--- MSL ---\n%s\n-----------\n",
                         label, err ? err.localizedDescription.UTF8String : "unknown", src);
            return false;
        }
        id<MTLFunction> fn = [lib newFunctionWithName:[NSString stringWithUTF8String:fn_name]];
        if (!fn) {
            std::fprintf(stderr, "[FAIL] %s: function '%s' not found in library\n", label, fn_name);
            return false;
        }
    }
    return true;
}

bool TestTessShadersAndStride(id<MTLDevice> dev) {
    FakeMem mem;
    const uint64_t ls_addr = 0x100000;
    const uint64_t fs_addr = 0x101000;
    const uint64_t hs_addr = 0x102000;
    const uint64_t vs_addr = 0x103000;
    const uint64_t vtab_addr = 0x104000;
    const uint64_t tess_sharp_table_addr = 0x105000;
    const uint64_t tess_cb_addr = 0x106000;
    const uint64_t extra_cb_table_addr = 0x107000;
    const uint64_t extra_cb_addr = 0x108000;
    const uint64_t vb0_addr = 0x200000;

    // Fetch shader for LS: loads 1 float4 vertex attribute into v[4:7]
    const std::vector<uint32_t> fetch = {
        0xC0840300u, // s_load_dwordx4 s[8:11], s[2:3], 0x0
        0xBF8C007Fu, // s_waitcnt lgkmcnt(0)
        0xE00C2000u, 0x80020400u, // buffer_load_format_xyzw v[4:7], v0, s[8:11], 0 idxen
        0xBF8C0000u, // s_waitcnt 0
        0xBE802000u, // s_setpc_b64 s[0:1]
    };
    mem.Add32(fs_addr, fetch);
    mem.Add32(vtab_addr, MakeVSharp(vb0_addr, 16, 64, 14, 7));

    // Extra cbuffer V# and data so LS/HS/VS have guest constant buffers as well
    mem.Add32(extra_cb_table_addr, MakeVSharp(extra_cb_addr, 0, 64, 14, 7));
    mem.Add32(extra_cb_addr, std::vector<uint32_t>(16, 0x3F800000u));

    // TessellationDataConstantBuffer in guest memory (ls_stride = 16, hs_cp_stride = 16, etc.)
    const std::vector<uint32_t> tess_consts_data = {
        16u,         // [0] ls_stride = 16 bytes (1 float4 attribute)
        16u,         // [1] hs_cp_stride = 16 bytes
        1u,          // [2] num_patches = 1
        48u,         // [3] hs_output_base = 48 (non-zero => non-passthrough)
        16u,         // [4] patch_const_size = 16
        96u,         // [5] patch_const_base = 96
        48u,         // [6] patch_output_size = 48
        0x3F800000u, // [7] off_chip_tessellation_factor_threshold = 1.0f
        0u,          // [8] first_edge_tess_factor_index = 0
    };
    mem.Add32(tess_cb_addr, tess_consts_data);
    // Put the TessConstants V# at dword offset 4 inside tess_sharp_table_addr
    std::vector<uint32_t> tess_sharp_table(8, 0);
    const auto tess_vsharp = MakeVSharp(tess_cb_addr, 0, 36, 4, 4);
    std::memcpy(&tess_sharp_table[4], tess_vsharp.data(), 16);
    mem.Add32(tess_sharp_table_addr, tess_sharp_table);

    // 1. Build LS shader (GCN_HW_LS / GCN_SW_VERTEX):
    //    Calls fetch shader (v[4:7]), loads cbuffer s[12] from s[4:5], adds to v4, writes v[4:7] to LDS 0..12
    std::vector<uint32_t> ls_body = {
        0xBE802100u,                        // s_swappc_b64 s[0:1], s[0:1]
        EncSMRDLoadDwordx4(8, 4, 0),        // s_load_dwordx4 s[8:11], s[4:5], 0
        0xBF8C007Fu,                        // s_waitcnt lgkmcnt(0)
        EncSMRDBufferLoadDword(12, 8, 0),   // s_buffer_load_dword s12, s[8:11], 0
        0xBF8C007Fu,                        // s_waitcnt lgkmcnt(0)
        EncVAddF32(4, 12, 4),               // v_add_f32 v4, s12, v4
        EncVMovB32Imm0(2),                  // v_mov_b32 v2, 0
    };
    AppendDSWriteB32(ls_body, 2, 4, 0);
    AppendDSWriteB32(ls_body, 2, 5, 4);
    AppendDSWriteB32(ls_body, 2, 6, 8);
    AppendDSWriteB32(ls_body, 2, 7, 12);
    ls_body.push_back(0xBF8C0000u); // s_waitcnt 0
    ls_body.push_back(0xBF810000u); // s_endpgm
    mem.Add32(ls_addr, WithFooter(ls_body, 0xA001A002A003A004ULL));

    // 2. Build HS shader (GCN_HW_HS / GCN_SW_TESS_CONTROL):
    //    User data: s[2:3] = pointer to tess_sharp_table_addr (V# at dword offset 4),
    //               s[4:5] = pointer to extra_cb_table_addr.
    //    num_user_data = 6 -> s6 is TessFactorsBufferBase (set by EmitPrologue).
    //    Reads LsStride (dw 0), HsOutputBase (dw 3), PatchConstBase (dw 5) from TessConstants V#.
    //    Reads input CP 0 from LDS, writes output CP to LDS at HsOutputBase + 0..12,
    //    writes PatchConst0 to LDS at PatchConstBase + 0, and writes 4 triangle tess factors to factor buffer.
    std::vector<uint32_t> hs_body = {
        EncSMRDLoadDwordx4(8, 2, 4),        // s_load_dwordx4 s[8:11], s[2:3], 4 (TessConstants V#)
        EncSMRDLoadDwordx4(16, 4, 0),       // s_load_dwordx4 s[16:19], s[4:5], 0 (extra cbuf V#)
        0xBF8C007Fu,                        // s_waitcnt lgkmcnt(0)
        EncSMRDBufferLoadDword(12, 8, 0),   // s12 = TessConstants[0] (LsStride)
        EncSMRDBufferLoadDword(13, 8, 3),   // s13 = TessConstants[3] (HsOutputBase)
        EncSMRDBufferLoadDword(14, 8, 5),   // s14 = TessConstants[5] (PatchConstBase)
        EncSMRDBufferLoadDword(15, 16, 0),  // s15 = extra_cb[0]
        0xBF8C007Fu,                        // s_waitcnt lgkmcnt(0)
        EncVMovB32FromSgpr(2, 12),          // v2 = LsStride (used in InputCP LDS read address)
        EncVAddF32(2, 128 /*0*/, 2),        // keep v2 connected to s12
    };
    // InputCP reads at v2 + 0..12 (since v2 = LsStride = 16, control_point_index = 16 / 16 = 1)
    AppendDSReadB32(hs_body, 4, 2, 0);
    AppendDSReadB32(hs_body, 5, 2, 4);
    AppendDSReadB32(hs_body, 6, 2, 8);
    AppendDSReadB32(hs_body, 7, 2, 12);
    hs_body.push_back(0xBF8C0000u);         // s_waitcnt 0
    hs_body.push_back(EncVAddF32(4, 15, 4)); // v4 = s15 + v4
    // OutputCP writes at v3 = HsOutputBase (replaced by 0 in TessellationPreprocess) + 0..12
    hs_body.push_back(EncVMovB32FromSgpr(3, 13));
    AppendDSWriteB32(hs_body, 3, 4, 0);
    AppendDSWriteB32(hs_body, 3, 5, 4);
    AppendDSWriteB32(hs_body, 3, 6, 8);
    AppendDSWriteB32(hs_body, 3, 7, 12);
    // PatchConst write at v8 = PatchConstBase (replaced by 0 in TessellationPreprocess) + 0
    hs_body.push_back(EncVMovB32FromSgpr(8, 14));
    AppendDSWriteB32(hs_body, 8, 4, 0);
    // Store 4 tessellation factors (3 edge + 1 interior for Triangle domain):
    // v9 = 0 (voffset), soffset = s6 (TessFactorsBufferBase), vdata = v4
    hs_body.push_back(EncVMovB32Imm0(9));
    AppendMubufStoreDword(hs_body, 4, 9, 2 /*s[8:11]*/, 6 /*s6 = TessFactorsBufferBase*/, 0, true, false, false);
    AppendMubufStoreDword(hs_body, 5, 9, 2 /*s[8:11]*/, 6 /*s6 = TessFactorsBufferBase*/, 4, true, false, false);
    AppendMubufStoreDword(hs_body, 6, 9, 2 /*s[8:11]*/, 6 /*s6 = TessFactorsBufferBase*/, 8, true, false, false);
    AppendMubufStoreDword(hs_body, 7, 9, 2 /*s[8:11]*/, 6 /*s6 = TessFactorsBufferBase*/, 12, true, false, false);
    hs_body.push_back(0xBF8C0000u); // s_waitcnt 0
    hs_body.push_back(0xBF810000u); // s_endpgm
    mem.Add32(hs_addr, WithFooter(hs_body, 0xB001B002B003B004ULL));

    // 3. Build TES/VS shader (GCN_HW_VS / GCN_SW_TESSELLATION_EVAL):
    //    Reads HsOutputBase (dw 3) and PatchConstBase (dw 5) from TessConstants V# at s[2:3]+4,
    //    reads OutputCP[0].xyzw and PatchConst0.x from LDS, combines with domain (v0, v1) and extra_cb,
    //    and exports pos0 and param0.
    std::vector<uint32_t> vs_body = {
        EncSMRDLoadDwordx4(8, 2, 4),        // s_load_dwordx4 s[8:11], s[2:3], 4 (TessConstants V#)
        EncSMRDLoadDwordx4(16, 4, 0),       // s_load_dwordx4 s[16:19], s[4:5], 0 (extra cbuf V#)
        0xBF8C007Fu,                        // s_waitcnt lgkmcnt(0)
        EncSMRDBufferLoadDword(12, 8, 3),   // s12 = TessConstants[3] (HsOutputBase)
        EncSMRDBufferLoadDword(13, 8, 5),   // s13 = TessConstants[5] (PatchConstBase)
        EncSMRDBufferLoadDword(14, 16, 0),  // s14 = extra_cb[0]
        0xBF8C007Fu,                        // s_waitcnt lgkmcnt(0)
        EncVMovB32FromSgpr(4, 12),          // v4 = HsOutputBase
        EncVMovB32FromSgpr(5, 13),          // v5 = PatchConstBase
    };
    AppendDSReadB32(vs_body, 6, 4, 0);
    AppendDSReadB32(vs_body, 7, 4, 4);
    AppendDSReadB32(vs_body, 8, 4, 8);
    AppendDSReadB32(vs_body, 9, 4, 12);
    AppendDSReadB32(vs_body, 10, 5, 0);     // read PatchConst0.x
    vs_body.push_back(0xBF8C0000u);         // s_waitcnt 0
    vs_body.push_back(EncVAddF32(6, 256 /*v0*/, 6)); // v6 += tess_coord.x
    vs_body.push_back(EncVAddF32(7, 257 /*v1*/, 7)); // v7 += tess_coord.y
    vs_body.push_back(EncVAddF32(6, 14 /*s14*/, 6)); // v6 += extra_cb[0]
    AppendExp(vs_body, 0 /*Param0 (32)*/, 10, 7, 8, 9, false);
    // Note: in GCN EXP target, 12..15 is Pos0..Pos3, 32..63 is Param0..Param31
    vs_body.pop_back();
    vs_body.pop_back();
    AppendExp(vs_body, 32 /*Param0*/, 10, 7, 8, 9, false);
    AppendExp(vs_body, 12 /*Pos0*/, 6, 7, 8, 9, true);
    vs_body.push_back(0xBF810000u); // s_endpgm
    mem.Add32(vs_addr, WithFooter(vs_body, 0xC001C002C003C004ULL));

    gcn_profile prof;
    gcn_profile_default_metal(&prof);

    // Compile LS
    gcn_runtime_info ls_rt{};
    ls_rt.hw_stage = GCN_HW_LS;
    ls_rt.sw_stage = GCN_SW_VERTEX;
    ls_rt.num_allocated_vgprs = 16;
    ls_rt.num_user_data = 6;
    ls_rt.num_input_vgprs = 2;
    ls_rt.ls.ls_stride = 16;

    gcn_compile_desc ls_desc{};
    ls_desc.hw_stage = GCN_HW_LS;
    ls_desc.sw_stage = GCN_SW_VERTEX;
    ls_desc.code_addr = ls_addr;
    ls_desc.user_data[0] = uint32_t(fs_addr);
    ls_desc.user_data[1] = uint32_t(fs_addr >> 32);
    ls_desc.user_data[2] = uint32_t(vtab_addr);
    ls_desc.user_data[3] = uint32_t(vtab_addr >> 32);
    ls_desc.user_data[4] = uint32_t(extra_cb_table_addr);
    ls_desc.user_data[5] = uint32_t(extra_cb_table_addr >> 32);
    ls_desc.runtime = &ls_rt;
    ls_desc.profile = &prof;
    ls_desc.read_guest = FakeMem::Read;
    ls_desc.read_ctx = &mem;
    ls_desc.flags = GCN_COMPILE_EMIT_MSL;

    char err[1024] = {};
    gcn_shader* ls_sh = nullptr;
    if (gcn_compile(&ls_desc, &ls_sh, err, sizeof(err)) != GCN_OK || !ls_sh) {
        std::fprintf(stderr, "[FAIL] LS compile failed: %s\n", err);
        return false;
    }

    // Compile HS
    gcn_runtime_info hs_rt{};
    hs_rt.hw_stage = GCN_HW_HS;
    hs_rt.sw_stage = GCN_SW_TESS_CONTROL;
    hs_rt.num_allocated_vgprs = 16;
    hs_rt.num_user_data = 6;
    hs_rt.tcs.num_input_control_points = 3;
    hs_rt.tcs.num_threads = 3;
    hs_rt.tcs.tess_type = 1; // Triangle

    gcn_compile_desc hs_desc{};
    hs_desc.hw_stage = GCN_HW_HS;
    hs_desc.sw_stage = GCN_SW_TESS_CONTROL;
    hs_desc.code_addr = hs_addr;
    hs_desc.user_data[2] = uint32_t(tess_sharp_table_addr);
    hs_desc.user_data[3] = uint32_t(tess_sharp_table_addr >> 32);
    hs_desc.user_data[4] = uint32_t(extra_cb_table_addr);
    hs_desc.user_data[5] = uint32_t(extra_cb_table_addr >> 32);
    hs_desc.runtime = &hs_rt;
    hs_desc.profile = &prof;
    hs_desc.read_guest = FakeMem::Read;
    hs_desc.read_ctx = &mem;
    hs_desc.flags = GCN_COMPILE_EMIT_MSL;

    gcn_shader* hs_sh = nullptr;
    if (gcn_compile(&hs_desc, &hs_sh, err, sizeof(err)) != GCN_OK || !hs_sh) {
        std::fprintf(stderr, "[FAIL] HS compile failed: %s\n", err);
        gcn_shader_destroy(ls_sh);
        return false;
    }

    // Verify Deliverable 1: tess_consts_dword_offset, tess_consts_ptr_base, and gcn_read_tess_ls_stride
    gcn_shader_info hs_info{};
    gcn_shader_get_info(hs_sh, &hs_info);
    if (hs_info.tess_consts_dword_offset != 4 || hs_info.tess_consts_ptr_base != 2) {
        std::fprintf(stderr,
                     "[FAIL] HS info tess_consts mismatch: dword_offset=%d (expected 4), ptr_base=%u (expected 2)\n",
                     hs_info.tess_consts_dword_offset, hs_info.tess_consts_ptr_base);
        gcn_shader_destroy(hs_sh);
        gcn_shader_destroy(ls_sh);
        return false;
    }
    GcnGuestMemory guest_mem{};
    guest_mem.read = FakeMem::Read;
    guest_mem.ctx = &mem;
    const uint32_t ls_stride = gcn_read_tess_ls_stride(&hs_info, hs_desc.user_data, 16, guest_mem);
    if (ls_stride != 16) {
        std::fprintf(stderr, "[FAIL] gcn_read_tess_ls_stride returned %u (expected 16)\n", ls_stride);
        gcn_shader_destroy(hs_sh);
        gcn_shader_destroy(ls_sh);
        return false;
    }
    // Also test inline V# case and invalid (< 0x10000ULL) V# case for gcn_read_tess_ls_stride
    {
        gcn_shader_info inline_info = hs_info;
        inline_info.tess_consts_ptr_base = UINT32_MAX; // inline in user_data
        inline_info.tess_consts_dword_offset = 0;
        uint32_t inline_ud[4];
        std::memcpy(inline_ud, tess_vsharp.data(), 16);
        const uint32_t stride_inline = gcn_read_tess_ls_stride(&inline_info, inline_ud, 4, guest_mem);
        if (stride_inline != 16) {
            std::fprintf(stderr, "[FAIL] inline gcn_read_tess_ls_stride returned %u (expected 16)\n",
                         stride_inline);
            return false;
        }
        const auto bad_vsharp = MakeVSharp(0x8000ULL /* < 0x10000ULL */, 0, 36, 4, 4);
        std::memcpy(inline_ud, bad_vsharp.data(), 16);
        if (gcn_read_tess_ls_stride(&inline_info, inline_ud, 4, guest_mem) != 0) {
            std::fprintf(stderr, "[FAIL] low-address V# should return 0\n");
            return false;
        }
    }

    // Compile TES (VS)
    gcn_runtime_info vs_rt{};
    vs_rt.hw_stage = GCN_HW_VS;
    vs_rt.sw_stage = GCN_SW_TESS_EVAL;
    vs_rt.num_allocated_vgprs = 16;
    vs_rt.num_user_data = 6;
    vs_rt.tes.tess_type = 1; // Triangle
    vs_rt.tes.tess_partitioning = 0; // Integer
    vs_rt.tes.tess_topology = 2; // TriangleCw

    gcn_compile_desc vs_desc{};
    vs_desc.hw_stage = GCN_HW_VS;
    vs_desc.sw_stage = GCN_SW_TESS_EVAL;
    vs_desc.code_addr = vs_addr;
    vs_desc.user_data[2] = uint32_t(tess_sharp_table_addr);
    vs_desc.user_data[3] = uint32_t(tess_sharp_table_addr >> 32);
    vs_desc.user_data[4] = uint32_t(extra_cb_table_addr);
    vs_desc.user_data[5] = uint32_t(extra_cb_table_addr >> 32);
    vs_desc.runtime = &vs_rt;
    vs_desc.profile = &prof;
    vs_desc.read_guest = FakeMem::Read;
    vs_desc.read_ctx = &mem;
    vs_desc.flags = GCN_COMPILE_EMIT_MSL;

    gcn_shader* vs_sh = nullptr;
    if (gcn_compile(&vs_desc, &vs_sh, err, sizeof(err)) != GCN_OK || !vs_sh) {
        std::fprintf(stderr, "[FAIL] TES compile failed: %s\n", err);
        gcn_shader_destroy(hs_sh);
        gcn_shader_destroy(ls_sh);
        return false;
    }

    // Test gcn_compile_tess_shaders_msl in both direct-binding mode (<= 8 buffers)
    // and argument-buffer mode (max_buffer_slots = 1 so > max_buffer_slots triggers argbuf)
    for (int mode = 0; mode < 2; ++mode) {
        GcnMslOptions opts;
        gcn_msl_options_default(&opts);
        if (mode == 1) {
            opts.max_buffer_slots = 1; // force argument buffer for set 0 while keeping 13..18 discrete
        }
        GcnTessShaderSet set{};
        if (!gcn_compile_tess_shaders_msl(ls_sh, hs_sh, vs_sh, &opts, &set)) {
            std::fprintf(stderr, "[FAIL] gcn_compile_tess_shaders_msl failed (mode=%d): %s\n",
                         mode, set.error ? set.error : "unknown");
            gcn_free_tess_shaders_msl(&set);
            gcn_shader_destroy(vs_sh);
            gcn_shader_destroy(hs_sh);
            gcn_shader_destroy(ls_sh);
            return false;
        }
        const bool ok =
            ValidateMsl(dev, mode ? "tess_ls_argbuf" : "tess_ls_direct", set.ls_msl) &&
            ValidateMsl(dev, mode ? "tess_ls_u16_argbuf" : "tess_ls_u16_direct", set.ls_u16_msl) &&
            ValidateMsl(dev, mode ? "tess_ls_u32_argbuf" : "tess_ls_u32_direct", set.ls_u32_msl) &&
            ValidateMsl(dev, mode ? "tess_hs_argbuf" : "tess_hs_direct", set.hs_msl) &&
            ValidateMsl(dev, mode ? "tess_vs_argbuf" : "tess_vs_direct", set.vs_msl) &&
            ValidateMsl(dev, mode ? "tess_vs_pull_argbuf" : "tess_vs_pull_direct", set.vs_pull_msl) &&
            CheckTessEvalPull(mode ? "tess_vs_pull_argbuf" : "tess_vs_pull_direct", set.vs_pull_msl) &&
            CheckTessVertexKernel("tess_ls", ls_sh, set.ls_msl) &&
            CheckTessVertexKernel("tess_ls_u16", ls_sh, set.ls_u16_msl) &&
            CheckTessVertexKernel("tess_ls_u32", ls_sh, set.ls_u32_msl);
        if (!ok || set.output_control_points != 3 || set.cp_stride == 0 ||
            set.domain != GCN_TESS_DOMAIN_TRIANGLES) {
            std::fprintf(stderr,
                         "[FAIL] tess shader set validation failed (mode=%d, cp_count=%u, cp_stride=%u, domain=%u)\n",
                         mode, set.output_control_points, set.cp_stride, unsigned(set.domain));
            gcn_free_tess_shaders_msl(&set);
            gcn_shader_destroy(vs_sh);
            gcn_shader_destroy(hs_sh);
            gcn_shader_destroy(ls_sh);
            return false;
        }
        if (mode == 1) {
            if (!std::strstr(set.ls_msl, "spvDescriptorSet0") ||
                !std::strstr(set.hs_msl, "spvDescriptorSet0") ||
                !std::strstr(set.vs_msl, "spvDescriptorSet0") ||
                !std::strstr(set.ls_msl, "[[buffer(13)]]") ||
                !std::strstr(set.hs_msl, "[[buffer(13)]]") ||
                !std::strstr(set.hs_msl, "[[buffer(14)]]") ||
                !std::strstr(set.hs_msl, "[[buffer(15)]]") ||
                !std::strstr(set.vs_msl, "[[buffer(14)]]")) {
                std::fprintf(stderr,
                             "[FAIL] tess argument-buffer mode missing expected descriptor set or discrete inter-stage buffer slots\n");
                gcn_free_tess_shaders_msl(&set);
                return false;
            }
        }
        std::printf("[OK] tessellation MSL set (%s): ls_stride=%u cp_count=%u cp_stride=%u patch_stride=%u\n",
                    mode ? "argbuf" : "direct", ls_stride, set.output_control_points, set.cp_stride,
                    set.patch_stride);
        gcn_free_tess_shaders_msl(&set);
    }

    gcn_shader_destroy(vs_sh);
    gcn_shader_destroy(hs_sh);
    gcn_shader_destroy(ls_sh);
    return true;
}

// Runs the ES kernel (direct bindings) over vertices first..first+count-1 through the stage-in region
// buffer and checks what it writes: the fetch shader's float4 of each vertex, x plus extra_cb[0] (1.0),
// in both of its outputs (Position0 and Param0, es_stride bytes per vertex).
bool RunEsKernel(id<MTLDevice> dev, const gcn_shader* es, const char* msl, const uint32_t user_data[16],
                 uint64_t code_addr, FakeMem& mem, uint32_t es_stride, uint32_t first, uint32_t count) {
    NSError* error = nil;
    id<MTLLibrary> lib = [dev newLibraryWithSource:[NSString stringWithUTF8String:msl] options:nil error:&error];
    id<MTLFunction> fn = [lib newFunctionWithName:@"main0"];
    id<MTLComputePipelineState> pso = fn ? [dev newComputePipelineStateWithFunction:fn error:&error] : nil;
    if (!pso) {
        std::fprintf(stderr, "[FAIL] ES dispatch: pipeline: %s\n", error.localizedDescription.UTF8String);
        return false;
    }
    gcn_shader_info info{};
    gcn_shader_get_info(es, &info);
    std::vector<uint32_t> flat(std::max<uint32_t>(info.flatbuf_size_dw, 16));
    gcn_shader_build_flatbuf(es, user_data, FakeMem::Read, &mem, flat.data(), flat.size());
    id<MTLCommandQueue> queue = [dev newCommandQueue];
    id<MTLCommandBuffer> cb = [queue commandBuffer];
    id<MTLComputeCommandEncoder> enc = [cb computeCommandEncoder];
    [enc setComputePipelineState:pso];
    gcn_push_data push{};
    for (uint32_t i = 0; i < info.num_buffers; ++i) {
        gcn_buffer_binding bb{};
        uint32_t v[4] = {};
        gcn_buffer_desc bd{};
        if (!gcn_shader_get_buffer(es, i, &bb) || !gcn_shader_fetch_buffer_sharp(es, i, flat.data(), code_addr, v)) {
            continue;
        }
        gcn_decode_buffer(v, &bd);
        std::vector<uint8_t> bytes(std::max<uint32_t>(bd.size_bytes, 4));
        if (!FakeMem::Read(&mem, bd.base_address, bytes.data(), bd.size_bytes)) {
            continue;
        }
        id<MTLBuffer> b = [dev newBufferWithBytes:bytes.data() length:bytes.size() options:MTLResourceStorageModeShared];
        for (uint32_t k = 0; k < bb.num_msl_buffers; ++k) {
            [enc setBuffer:b offset:0 atIndex:bb.msl_buffers[k]];
        }
        if (bb.buffer_slot < GCN_MAX_BUFFERS) {
            push.buf_sizes[bb.buffer_slot] = bd.size_bytes;
        }
    }
    if (info.msl_push_constant_buffer >= 0) {
        [enc setBytes:&push length:sizeof(push) atIndex:(NSUInteger)info.msl_push_constant_buffer];
    }
    id<MTLBuffer> out = [dev newBufferWithLength:size_t(es_stride) * count options:MTLResourceStorageModeShared];
    std::memset(out.contents, 0xFF, out.length);
    [enc setBuffer:out offset:0 atIndex:GCN_TESS_OUTPUT_BUFFER_SLOT];
    const uint32_t region[6] = {first, 0, 0, count, 1, 1};
    [enc setBytes:region length:sizeof(region) atIndex:GCN_TESS_STAGE_IN_REGION_SLOT];
    [enc dispatchThreads:MTLSizeMake(count, 1, 1) threadsPerThreadgroup:MTLSizeMake(count, 1, 1)];
    [enc endEncoding];
    [cb commit];
    [cb waitUntilCompleted];
    const float* f = static_cast<const float*>(out.contents);
    for (uint32_t i = 0; i < count; ++i) {
        const float vtx = float(first + i);
        const float want[4] = {vtx + 1.0f, vtx + 0.25f, vtx + 0.5f, vtx + 0.75f};
        for (uint32_t half = 0; half < 2; ++half) {
            const float* got = f + i * (es_stride / 4) + half * 4;
            if (std::memcmp(got, want, sizeof(want)) != 0) {
                std::fprintf(stderr, "[FAIL] ES dispatch: vertex %u output %u = (%g %g %g %g), want (%g %g %g %g)\n",
                             first + i, half, got[0], got[1], got[2], got[3], want[0], want[1], want[2], want[3]);
                return false;
            }
        }
    }
    std::printf("[OK] ES kernel over vertices %u..%u from the stage-in region buffer\n", first, first + count - 1);
    return true;
}

bool TestGsShaders(id<MTLDevice> dev) {
    FakeMem mem;
    const uint64_t es_addr = 0x300000;
    const uint64_t fs_addr = 0x301000;
    const uint64_t gs_addr = 0x302000;
    const uint64_t vtab_addr = 0x304000;
    const uint64_t extra_cb_table_addr = 0x307000;
    const uint64_t extra_cb_addr = 0x308000;
    const uint64_t vb0_addr = 0x400000;

    // Fetch shader for ES: loads 1 float4 vertex attribute into v[4:7]
    const std::vector<uint32_t> fetch = {
        0xC0840300u, // s_load_dwordx4 s[8:11], s[2:3], 0x0
        0xBF8C007Fu, // s_waitcnt lgkmcnt(0)
        0xE00C2000u, 0x80020400u, // buffer_load_format_xyzw v[4:7], v0, s[8:11], 0 idxen
        0xBF8C0000u, // s_waitcnt 0
        0xBE802000u, // s_setpc_b64 s[0:1]
    };
    mem.Add32(fs_addr, fetch);
    mem.Add32(vtab_addr, MakeVSharp(vb0_addr, 16, 64, 14, 7));
    mem.Add32(extra_cb_table_addr, MakeVSharp(extra_cb_addr, 0, 64, 14, 7));
    mem.Add32(extra_cb_addr, std::vector<uint32_t>(16, 0x3F800000u));
    std::vector<float> vb0(64 * 4); // vertex k: (k, k + 0.25, k + 0.5, k + 0.75)
    for (uint32_t k = 0; k < 64; ++k) {
        for (uint32_t c = 0; c < 4; ++c) {
            vb0[k * 4 + c] = float(k) + 0.25f * float(c);
        }
    }
    mem.Add(vb0_addr, vb0.data(), vb0.size() * sizeof(float));

    // 1. Build ES shader (GCN_HW_ES / GCN_SW_VERTEX):
    //    Calls fetch shader (v[4:7]), reads extra_cb[0] into s12, adds to v4,
    //    and writes Position0 (offsets 0..12) and Param0 (offsets 16..28) to ESGS ring (glc=1, slc=1).
    std::vector<uint32_t> es_body = {
        0xBE802100u,                        // s_swappc_b64 s[0:1], s[0:1]
        EncSMRDLoadDwordx4(8, 4, 0),        // s_load_dwordx4 s[8:11], s[4:5], 0
        0xBF8C007Fu,                        // s_waitcnt lgkmcnt(0)
        EncSMRDBufferLoadDword(12, 8, 0),   // s12 = extra_cb[0]
        0xBF8C007Fu,                        // s_waitcnt lgkmcnt(0)
        EncVAddF32(4, 12, 4),               // v4 += s12
        EncVMovB32Imm0(2),                  // v2 = 0
    };
    // ESGS ring stores (glc=1, slc=1): Position0 (0..12) and Param0 (16..28)
    AppendMubufStoreDword(es_body, 4, 2, 2, 128 /*0*/, 0, true, true, true);
    AppendMubufStoreDword(es_body, 5, 2, 2, 128 /*0*/, 4, true, true, true);
    AppendMubufStoreDword(es_body, 6, 2, 2, 128 /*0*/, 8, true, true, true);
    AppendMubufStoreDword(es_body, 7, 2, 2, 128 /*0*/, 12, true, true, true);
    AppendMubufStoreDword(es_body, 4, 2, 2, 128 /*0*/, 16, true, true, true);
    AppendMubufStoreDword(es_body, 5, 2, 2, 128 /*0*/, 20, true, true, true);
    AppendMubufStoreDword(es_body, 6, 2, 2, 128 /*0*/, 24, true, true, true);
    AppendMubufStoreDword(es_body, 7, 2, 2, 128 /*0*/, 28, true, true, true);
    es_body.push_back(0xBF8C0000u); // s_waitcnt 0
    es_body.push_back(0xBF810000u); // s_endpgm
    mem.Add32(es_addr, WithFooter(es_body, 0xD001D002D003D004ULL));

    // 2. Build VS copy shader (for rt.gs.vs_copy_addr):
    //    3 output vertices -> comp_stride = 3 * 64 = 192.
    //    8 components: 0..3 -> Pos0 (offsets 0, 192, 384, 576), 4..7 -> Param0 (offsets 768, 960, 1152, 1344).
    const uint64_t copy_addr = 0x303000;
    std::vector<uint32_t> copy_body;
    for (uint32_t c = 0; c < 8; ++c) {
        AppendMubufLoadDword(copy_body, c, 0, 0, 128 /*ConstZero*/, uint16_t(c * 192), true, false, false);
    }
    copy_body.push_back(0xBF8C0000u); // s_waitcnt 0
    AppendExp(copy_body, 32 /*Param0*/, 4, 5, 6, 7, false);
    AppendExp(copy_body, 12 /*Pos0*/, 0, 1, 2, 3, true);
    copy_body.push_back(0xBF810000u); // s_endpgm
    const auto copy_shader = WithFooter(copy_body, 0xE001E002E003E004ULL);
    mem.Add32(copy_addr, copy_shader);

    // 3. Build GS shader (GCN_HW_GS / GCN_SW_GEOMETRY):
    //    Loads extra_cb[0] from s[4:5], reads Position0.xyzw and Param0.xyzw of input vertex 0
    //    from ESGS ring (glc=1, slc=1, bucket*256 in soffset), emits 3 vertices and cuts primitive.
    std::vector<uint32_t> gs_body = {
        EncSMRDLoadDwordx4(16, 4, 0),       // s_load_dwordx4 s[16:19], s[4:5], 0 (extra cbuf V#)
        0xBF8C007Fu,                        // s_waitcnt lgkmcnt(0)
        EncSMRDBufferLoadDword(20, 16, 0),  // s20 = extra_cb[0]
        0xBF8C007Fu,                        // s_waitcnt lgkmcnt(0)
    };
    for (uint32_t c = 0; c < 8; ++c) {
        gs_body.push_back(EncSOPKMovkI32(8 + c, uint16_t(c * 256)));
    }
    // v10 = 0 (vertex 0 offset: 0 >> 2 == 0)
    gs_body.push_back(EncVMovB32Imm0(10));
    for (uint32_t c = 0; c < 8; ++c) {
        AppendMubufLoadDword(gs_body, 4 + c, 10, 0, 8 + c, 0, true, true, true);
    }
    gs_body.push_back(0xBF8C0000u); // s_waitcnt 0
    gs_body.push_back(EncVAddF32(4, 20, 4)); // v4 += s20 (extra_cb[0])

    // Emit 3 vertices (comp_ofs = 3 * 4 = 12, so component c of vertex v is at offset c * 12 + v * 4)
    for (uint32_t vtx = 0; vtx < 3; ++vtx) {
        for (uint32_t c = 0; c < 8; ++c) {
            AppendMubufStoreDword(gs_body, 4 + c, 10, 0, 128 /*0*/, uint16_t(c * 12 + vtx * 4),
                                  true, true, true);
        }
        // s_sendmsg sendmsg(MSG_GS=2, GS_OP_EMIT=2) => 0x22
        gs_body.push_back(EncSOPPSendMsg(0x22));
    }
    // s_sendmsg sendmsg(MSG_GS=2, GS_OP_CUT=1) => 0x12
    gs_body.push_back(EncSOPPSendMsg(0x12));
    gs_body.push_back(0xBF810000u); // s_endpgm
    mem.Add32(gs_addr, WithFooter(gs_body, 0xF001F002F003F004ULL));

    gcn_profile prof;
    gcn_profile_default_metal(&prof);

    // Compile ES
    gcn_runtime_info es_rt{};
    es_rt.hw_stage = GCN_HW_ES;
    es_rt.sw_stage = GCN_SW_VERTEX;
    es_rt.num_allocated_vgprs = 16;
    es_rt.num_user_data = 6;
    es_rt.es.vertex_data_size = 8; // 8 dwords (Pos0 + Param0)

    gcn_compile_desc es_desc{};
    es_desc.hw_stage = GCN_HW_ES;
    es_desc.sw_stage = GCN_SW_VERTEX;
    es_desc.code_addr = es_addr;
    es_desc.user_data[0] = uint32_t(fs_addr);
    es_desc.user_data[1] = uint32_t(fs_addr >> 32);
    es_desc.user_data[2] = uint32_t(vtab_addr);
    es_desc.user_data[3] = uint32_t(vtab_addr >> 32);
    es_desc.user_data[4] = uint32_t(extra_cb_table_addr);
    es_desc.user_data[5] = uint32_t(extra_cb_table_addr >> 32);
    es_desc.runtime = &es_rt;
    es_desc.profile = &prof;
    es_desc.read_guest = FakeMem::Read;
    es_desc.read_ctx = &mem;
    es_desc.flags = GCN_COMPILE_EMIT_MSL;

    char err[1024] = {};
    gcn_shader* es_sh = nullptr;
    if (gcn_compile(&es_desc, &es_sh, err, sizeof(err)) != GCN_OK || !es_sh) {
        std::fprintf(stderr, "[FAIL] ES compile failed: %s\n", err);
        return false;
    }

    // Compile GS
    gcn_runtime_info gs_rt{};
    gs_rt.hw_stage = GCN_HW_GS;
    gs_rt.sw_stage = GCN_SW_GEOMETRY;
    gs_rt.num_allocated_vgprs = 16;
    gs_rt.num_user_data = 6;
    gs_rt.gs.output_vertices = 3;
    gs_rt.gs.num_invocations = 1;
    gs_rt.gs.in_primitive = 4; // TriangleList
    gs_rt.gs.out_primitive[0] = 2; // TriangleStrip
    gs_rt.gs.in_vertex_data_size = 8;
    gs_rt.gs.out_vertex_data_size = 8;
    gs_rt.gs.vs_copy_addr = copy_addr;
    gs_rt.gs.vs_copy_size = 0; // use OrbShdr footer

    gcn_compile_desc gs_desc{};
    gs_desc.hw_stage = GCN_HW_GS;
    gs_desc.sw_stage = GCN_SW_GEOMETRY;
    gs_desc.code_addr = gs_addr;
    gs_desc.user_data[4] = uint32_t(extra_cb_table_addr);
    gs_desc.user_data[5] = uint32_t(extra_cb_table_addr >> 32);
    gs_desc.runtime = &gs_rt;
    gs_desc.profile = &prof;
    gs_desc.read_guest = FakeMem::Read;
    gs_desc.read_ctx = &mem;
    gs_desc.flags = GCN_COMPILE_EMIT_MSL;

    gcn_shader* gs_sh = nullptr;
    if (gcn_compile(&gs_desc, &gs_sh, err, sizeof(err)) != GCN_OK || !gs_sh) {
        std::fprintf(stderr, "[FAIL] GS compile failed: %s\n", err);
        gcn_shader_destroy(es_sh);
        return false;
    }

    // Test gcn_compile_gs_shaders_msl in both direct-binding mode (<= 8 buffers)
    // and argument-buffer mode (max_buffer_slots = 1), and both depth emulation modes
    for (int mode = 0; mode < 2; ++mode) {
        GcnMslOptions opts;
        gcn_msl_options_default(&opts);
        if (mode == 1) {
            opts.max_buffer_slots = 1; // force argument buffer for set 0 while keeping set 7 (13..16) discrete
        }
        GcnGsShaderSet set{};
        const bool depth_neg_one = (mode == 1);
        if (!gcn_compile_gs_shaders_msl(es_sh, gs_sh, depth_neg_one, &opts, &set)) {
            std::fprintf(stderr, "[FAIL] gcn_compile_gs_shaders_msl failed (mode=%d): %s\n",
                         mode, set.error ? set.error : "unknown");
            gcn_free_gs_shaders_msl(&set);
            gcn_shader_destroy(gs_sh);
            gcn_shader_destroy(es_sh);
            return false;
        }
        const bool ok =
            ValidateMsl(dev, mode ? "gs_es_argbuf" : "gs_es_direct", set.es_msl) &&
            ValidateMsl(dev, mode ? "gs_es_u16_argbuf" : "gs_es_u16_direct", set.es_u16_msl) &&
            ValidateMsl(dev, mode ? "gs_es_u32_argbuf" : "gs_es_u32_direct", set.es_u32_msl) &&
            ValidateMsl(dev, mode ? "gs_kernel_argbuf" : "gs_kernel_direct", set.gs_msl) &&
            ValidateMsl(dev, mode ? "gs_passthrough_vs_depth" : "gs_passthrough_vs", set.vs_msl) &&
            ValidateMsl(dev, mode ? "gs_passthrough_vs_bb_gs_pass" : "gs_passthrough_vs_bb_gs_pass",
                        set.vs_msl, "bb_gs_pass") &&
            CheckTessVertexKernel("gs_es", es_sh, set.es_msl) &&
            CheckTessVertexKernel("gs_es_u16", es_sh, set.es_u16_msl) &&
            CheckTessVertexKernel("gs_es_u32", es_sh, set.es_u32_msl);
        if (!ok || set.input_vertices != 3 || set.max_vertices != 3 ||
            set.es_stride == 0 || set.record_stride == 0 ||
            set.input_primitive != GCN_GS_INPUT_TRIANGLES ||
            set.output_primitive != GCN_GS_OUTPUT_TRIANGLE_STRIP) {
            std::fprintf(stderr,
                         "[FAIL] GS shader set validation failed (mode=%d, in_verts=%u, max_out=%u, es_stride=%u, rec_stride=%u)\n",
                         mode, set.input_vertices, set.max_vertices, set.es_stride, set.record_stride);
            gcn_free_gs_shaders_msl(&set);
            gcn_shader_destroy(gs_sh);
            gcn_shader_destroy(es_sh);
            return false;
        }
        if (mode == 1) {
            if (!std::strstr(set.es_msl, "spvDescriptorSet0") ||
                !std::strstr(set.gs_msl, "spvDescriptorSet0") ||
                !std::strstr(set.es_msl, "[[buffer(13)]]") ||
                !std::strstr(set.gs_msl, "[[buffer(13)]]") ||
                !std::strstr(set.gs_msl, "[[buffer(14)]]") ||
                !std::strstr(set.gs_msl, "[[buffer(15)]]") ||
                !std::strstr(set.gs_msl, "[[buffer(16)]]") ||
                !std::strstr(set.vs_msl, "0.5f")) {
                std::fprintf(stderr,
                             "[FAIL] GS argument-buffer / depth-emulation mode missing expected MSL bindings\n");
                gcn_free_gs_shaders_msl(&set);
                return false;
            }
        }
        if (mode == 0 && dev &&
            !RunEsKernel(dev, es_sh, set.es_msl, es_desc.user_data, es_addr, mem, set.es_stride, 5, 4)) {
            gcn_free_gs_shaders_msl(&set);
            gcn_shader_destroy(gs_sh);
            gcn_shader_destroy(es_sh);
            return false;
        }
        std::printf("[OK] geometry MSL set (%s): in_verts=%u max_out=%u es_stride=%u rec_stride=%u\n",
                    mode ? "argbuf+depth_neg1" : "direct", set.input_vertices, set.max_vertices,
                    set.es_stride, set.record_stride);
        gcn_free_gs_shaders_msl(&set);
    }

    gcn_shader_destroy(gs_sh);
    gcn_shader_destroy(es_sh);
    return true;
}

// A geometry shader that writes the render target index: the emulation carries it to the
// rasterizer, so each primitive lands in the layer it names.
bool TestGsLayer(id<MTLDevice> dev) {
    FakeMem mem;
    const uint64_t es_addr = 0x300000, gs_addr = 0x302000, copy_addr = 0x303000;
    const uint32_t kLayer = 2, kComps = 5; // position and render target index
    auto mov_literal = [](std::vector<uint32_t>& code, uint32_t vdst, uint32_t value) {
        code.push_back((0x3Fu << 25) | (1u << 9) | (vdst << 17) | 0xFFu);
        code.push_back(value);
    };

    std::vector<uint32_t> es_body = {EncVMovB32Imm0(2), 0xBF810000u};
    mem.Add32(es_addr, WithFooter(es_body, 0x1111222233334444ULL));

    std::vector<uint32_t> copy_body;
    for (uint32_t c = 0; c < kComps; ++c) {
        AppendMubufLoadDword(copy_body, c, 0, 0, 128, uint16_t(c * 192), true, false, false);
    }
    copy_body.push_back(0xBF8C0000u);
    // Pos1.z is the render target index; Pos0 below takes v0..v3 back
    AppendExp(copy_body, 13 /*Pos1*/, 0, 1, 4, 3, false);
    AppendExp(copy_body, 12 /*Pos0*/, 0, 1, 2, 3, true);
    copy_body.push_back(0xBF810000u);
    mem.Add32(copy_addr, WithFooter(copy_body, 0x5555666677778888ULL));

    // one triangle covering the viewport: (-1,-1) (3,-1) (-1,3)
    std::vector<uint32_t> gs_body;
    mov_literal(gs_body, 10, 0);
    for (uint32_t vtx = 0; vtx < 3; ++vtx) {
        mov_literal(gs_body, 4, vtx == 1 ? 0x40400000u : 0xBF800000u);
        mov_literal(gs_body, 5, vtx == 2 ? 0x40400000u : 0xBF800000u);
        mov_literal(gs_body, 6, 0);
        mov_literal(gs_body, 7, 0x3F800000u);
        mov_literal(gs_body, 8, kLayer);
        for (uint32_t c = 0; c < kComps; ++c) {
            AppendMubufStoreDword(gs_body, 4 + c, 10, 0, 128, uint16_t(c * 12 + vtx * 4), true, true, true);
        }
        gs_body.push_back(EncSOPPSendMsg(0x22));
    }
    gs_body.push_back(EncSOPPSendMsg(0x12));
    gs_body.push_back(0xBF810000u);
    mem.Add32(gs_addr, WithFooter(gs_body, 0x9999AAAABBBBCCCCULL));

    gcn_profile prof;
    gcn_profile_default_metal(&prof);
    gcn_runtime_info es_rt{};
    es_rt.hw_stage = GCN_HW_ES;
    es_rt.sw_stage = GCN_SW_VERTEX;
    es_rt.num_allocated_vgprs = 16;
    es_rt.es.vertex_data_size = 4;
    gcn_runtime_info gs_rt{};
    gs_rt.hw_stage = GCN_HW_GS;
    gs_rt.sw_stage = GCN_SW_GEOMETRY;
    gs_rt.num_allocated_vgprs = 16;
    gs_rt.gs.num_outputs = 1;
    gs_rt.gs.outputs[0][2] = GCN_OUT_RENDER_TARGET_INDEX;
    gs_rt.gs.output_vertices = 3;
    gs_rt.gs.num_invocations = 1;
    gs_rt.gs.in_primitive = 4;
    gs_rt.gs.out_primitive[0] = 2;
    gs_rt.gs.in_vertex_data_size = 4;
    gs_rt.gs.out_vertex_data_size = kComps;
    gs_rt.gs.vs_copy_addr = copy_addr;

    char err[1024] = {};
    gcn_shader* sh[2] = {};
    for (int i = 0; i < 2; ++i) {
        gcn_compile_desc d{};
        d.hw_stage = i ? GCN_HW_GS : GCN_HW_ES;
        d.sw_stage = i ? GCN_SW_GEOMETRY : GCN_SW_VERTEX;
        d.code_addr = i ? gs_addr : es_addr;
        d.runtime = i ? &gs_rt : &es_rt;
        d.profile = &prof;
        d.read_guest = FakeMem::Read;
        d.read_ctx = &mem;
        d.flags = GCN_COMPILE_EMIT_MSL;
        if (gcn_compile(&d, &sh[i], err, sizeof(err)) != GCN_OK || !sh[i]) {
            std::fprintf(stderr, "[FAIL] layer %s compile: %s\n", i ? "GS" : "ES", err);
            return false;
        }
    }
    GcnMslOptions opts;
    gcn_msl_options_default(&opts);
    GcnGsShaderSet set{};
    if (!gcn_compile_gs_shaders_msl(sh[0], sh[1], false, &opts, &set)) {
        std::fprintf(stderr, "[FAIL] layer GS set: %s\n", set.error ? set.error : "unknown");
        return false;
    }
    gcn_shader_info info{};
    gcn_shader_get_info(sh[1], &info);
    if (!set.writes_layer || info.num_buffers != 0) {
        std::fprintf(stderr, "[FAIL] layer GS set: writes_layer %d, %u guest buffers\n", set.writes_layer,
                     info.num_buffers);
        return false;
    }
    if (!dev) return true;

    NSError* error = nil;
    auto function = [&](const char* msl) {
        id<MTLLibrary> lib = [dev newLibraryWithSource:@(msl) options:nil error:&error];
        return [lib newFunctionWithName:@"main0"];
    };
    id<MTLFunction> kernel = function(set.gs_msl);
    id<MTLComputePipelineState> cps = kernel ? [dev newComputePipelineStateWithFunction:kernel error:&error] : nil;
    MTLRenderPipelineDescriptor* rd = [MTLRenderPipelineDescriptor new];
    rd.vertexFunction = function(set.vs_msl);
    rd.fragmentFunction = [[dev newLibraryWithSource:@"fragment float4 fs() { return float4(1.0); }"
                                             options:nil
                                               error:&error] newFunctionWithName:@"fs"];
    rd.colorAttachments[0].pixelFormat = MTLPixelFormatR8Unorm;
    rd.inputPrimitiveTopology = MTLPrimitiveTopologyClassTriangle;
    id<MTLRenderPipelineState> rps = [dev newRenderPipelineStateWithDescriptor:rd error:&error];
    if (!cps || !rps) {
        std::fprintf(stderr, "[FAIL] layer pipelines: %s\n", error.localizedDescription.UTF8String);
        return false;
    }
    id<MTLBuffer> records = [dev newBufferWithLength:set.record_stride * set.max_vertices
                                             options:MTLResourceStorageModeShared];
    id<MTLBuffer> indices = [dev newBufferWithLength:4 * set.index_slots options:MTLResourceStorageModeShared];
    id<MTLBuffer> input = [dev newBufferWithLength:size_t(set.es_stride) * 3 options:MTLResourceStorageModeShared];
    gcn_push_data push{};
    const uint32_t params[2] = {1, 0}; // primitive count, first primitive
    MTLTextureDescriptor* td = [MTLTextureDescriptor new];
    td.textureType = MTLTextureType2DArray;
    td.pixelFormat = MTLPixelFormatR8Unorm;
    td.width = td.height = 4;
    td.arrayLength = 4;
    td.usage = MTLTextureUsageRenderTarget;
    td.storageMode = MTLStorageModeShared;
    id<MTLTexture> target = [dev newTextureWithDescriptor:td];

    id<MTLCommandQueue> queue = [dev newCommandQueue];
    id<MTLCommandBuffer> cb = [queue commandBuffer];
    id<MTLComputeCommandEncoder> ce = [cb computeCommandEncoder];
    [ce setComputePipelineState:cps];
    if (info.msl_push_constant_buffer >= 0) {
        [ce setBytes:&push length:sizeof(push) atIndex:(NSUInteger)info.msl_push_constant_buffer];
    }
    [ce setBuffer:input offset:0 atIndex:GCN_GEO_ES_BUFFER_SLOT];
    [ce setBuffer:records offset:0 atIndex:GCN_GEO_ES_BUFFER_SLOT + 1];
    [ce setBuffer:indices offset:0 atIndex:GCN_GEO_ES_BUFFER_SLOT + 2];
    [ce setBytes:params length:sizeof(params) atIndex:GCN_GEO_ES_BUFFER_SLOT + 3];
    [ce dispatchThreadgroups:MTLSizeMake(1, 1, 1) threadsPerThreadgroup:MTLSizeMake(set.gs_local_size[0], 1, 1)];
    [ce endEncoding];
    MTLRenderPassDescriptor* pass = [MTLRenderPassDescriptor new];
    pass.colorAttachments[0].texture = target;
    pass.colorAttachments[0].loadAction = MTLLoadActionClear;
    pass.colorAttachments[0].storeAction = MTLStoreActionStore;
    pass.renderTargetArrayLength = 4;
    id<MTLRenderCommandEncoder> re = [cb renderCommandEncoderWithDescriptor:pass];
    [re setRenderPipelineState:rps];
    [re setVertexBuffer:records offset:0 atIndex:0];
    [re drawIndexedPrimitives:MTLPrimitiveTypeTriangleStrip
                   indexCount:set.index_slots
                    indexType:MTLIndexTypeUInt32
                  indexBuffer:indices
            indexBufferOffset:0];
    [re endEncoding];
    [cb commit];
    [cb waitUntilCompleted];
    for (uint32_t layer = 0; layer < 4; ++layer) {
        uint8_t pixels[16] = {};
        [target getBytes:pixels
             bytesPerRow:4
           bytesPerImage:16
              fromRegion:MTLRegionMake2D(0, 0, 4, 4)
             mipmapLevel:0
                   slice:layer];
        int covered = 0;
        for (uint8_t p : pixels) covered += p != 0;
        if (covered != (layer == kLayer ? 16 : 0)) {
            std::fprintf(stderr, "[FAIL] layer %u: %d pixels covered\n", layer, covered);
            return false;
        }
    }
    std::printf("[OK] geometry shader draws into the layer it names\n");
    gcn_free_gs_shaders_msl(&set);
    gcn_shader_destroy(sh[0]);
    gcn_shader_destroy(sh[1]);
    return true;
}

// A compute shader that sums texel (0, 0) of `n` 2D textures (bindings 1..n) into the buffer at
// binding 0.
std::vector<uint32_t> SumTexturesSpirv(uint32_t n) {
    enum : uint32_t { kVoid = 1, kFn, kFloat, kInt, kVec4, kIvec2, kImg, kImgPtr, kArr, kBlock, kBlockPtr,
                      kFloatPtr, kZero, kOrigin, kFZero, kBuf, kMain, kLabel, kOut, kVar };
    const uint32_t img = kVar, tmp = img + n;
    std::vector<uint32_t> w{0x07230203, 0x00010300, 0, tmp + 3 * n, 0};
    const auto op = [&](uint32_t code, std::initializer_list<uint32_t> args) {
        w.push_back(uint32_t(args.size() + 1) << 16 | code);
        w.insert(w.end(), args);
    };
    op(17, {1});                       // Capability Shader
    op(14, {0, 1});                    // MemoryModel Logical GLSL450
    op(15, {5, kMain, 0x6e69616d, 0}); // EntryPoint GLCompute "main"
    op(16, {kMain, 17, 1, 1, 1});      // LocalSize
    op(71, {kArr, 6, 4});              // ArrayStride
    op(72, {kBlock, 0, 35, 0});        // Offset
    op(71, {kBlock, 2});               // Block
    op(71, {kBuf, 34, 0});
    op(71, {kBuf, 33, 0});
    for (uint32_t i = 0; i < n; ++i) {
        op(71, {img + i, 34, 0});
        op(71, {img + i, 33, 1 + i});
    }
    op(19, {kVoid});
    op(33, {kFn, kVoid});
    op(22, {kFloat, 32});
    op(21, {kInt, 32, 1});
    op(23, {kVec4, kFloat, 4});
    op(23, {kIvec2, kInt, 2});
    op(25, {kImg, kFloat, 1, 0, 0, 0, 1, 0});
    op(32, {kImgPtr, 0, kImg});
    op(29, {kArr, kFloat});
    op(30, {kBlock, kArr});
    op(32, {kBlockPtr, 12, kBlock});
    op(32, {kFloatPtr, 12, kFloat});
    op(43, {kInt, kZero, 0});
    op(44, {kIvec2, kOrigin, kZero, kZero});
    op(43, {kFloat, kFZero, 0});
    op(59, {kBlockPtr, kBuf, 12});
    for (uint32_t i = 0; i < n; ++i) op(59, {kImgPtr, img + i, 0});
    op(54, {kVoid, kMain, 0, kFn});
    op(248, {kLabel});
    uint32_t sum = kFZero;
    for (uint32_t i = 0; i < n; ++i) {
        const uint32_t id = tmp + 3 * i;
        op(61, {kImg, id, img + i});
        op(95, {kVec4, id + 1, id, kOrigin, 2, kZero}); // ImageFetch, Lod 0
        const uint32_t x = w[3]++;
        op(81, {kFloat, x, id + 1, 0});
        op(129, {kFloat, id + 2, sum, x});
        sum = id + 2;
    }
    op(65, {kFloatPtr, kOut, kBuf, kZero, kZero});
    op(62, {kOut, sum});
    op(253, {});
    op(56, {});
    return w;
}

// Image atomics are texture atomics, with no buffer slot beside the shader's own ones.
bool TestImageAtomic(id<MTLDevice> dev) {
    enum : uint32_t { kVoid = 1, kFn, kUint, kUvec2, kImg, kImgPtr, kTexPtr, kZero, kOne, kCoord, kValue, kVar,
                      kMain, kLabel, kPtr, kOld, kBound };
    std::vector<uint32_t> w{0x07230203, 0x00010300, 0, kBound, 0};
    const auto op = [&](uint32_t code, std::initializer_list<uint32_t> args) {
        w.push_back(uint32_t(args.size() + 1) << 16 | code);
        w.insert(w.end(), args);
    };
    op(17, {1});                       // Capability Shader
    op(14, {0, 1});                    // MemoryModel
    op(15, {5, kMain, 0x6e69616d, 0}); // EntryPoint GLCompute "main"
    op(16, {kMain, 17, 1, 1, 1});
    op(71, {kVar, 34, 0});
    op(71, {kVar, 33, 0});
    op(19, {kVoid});
    op(33, {kFn, kVoid});
    op(21, {kUint, 32, 0});
    op(23, {kUvec2, kUint, 2});
    op(25, {kImg, kUint, 1, 0, 0, 0, 2, 33}); // storage image, R32ui
    op(32, {kImgPtr, 0, kImg});
    op(32, {kTexPtr, 11, kUint}); // Image storage class
    op(43, {kUint, kZero, 0});
    op(43, {kUint, kOne, 1});
    op(43, {kUint, kValue, 7});
    op(44, {kUvec2, kCoord, kOne, kZero});
    op(59, {kImgPtr, kVar, 0});
    op(54, {kVoid, kMain, 0, kFn});
    op(248, {kLabel});
    op(60, {kTexPtr, kPtr, kVar, kCoord, kZero});        // ImageTexelPointer
    op(239, {kUint, kOld, kPtr, kOne, kZero, kValue});   // AtomicUMax
    op(253, {});
    op(56, {});
    gcn_msl_options opts;
    gcn_msl_options_default(&opts);
    std::string msl, err;
    GcnMsl::Bindings b;
    if (!GcnMsl::Convert(w, opts, msl, err, &b) || msl.find("_atomic [[buffer") != std::string::npos ||
        b.first_free_buffer != 0 || b.textures.size() != 1) {
        std::fprintf(stderr, "[FAIL] image atomic: %s\n%s\n", err.c_str(), msl.c_str());
        return false;
    }
    if (!dev) return true;
    NSError* error = nil;
    id<MTLLibrary> lib = [dev newLibraryWithSource:[NSString stringWithUTF8String:msl.c_str()] options:nil error:&error];
    id<MTLFunction> fn = [lib newFunctionWithName:@"main0"];
    id<MTLComputePipelineState> pso = fn ? [dev newComputePipelineStateWithFunction:fn error:&error] : nil;
    if (!pso) {
        std::fprintf(stderr, "[FAIL] image atomic: %s\n", error.localizedDescription.UTF8String);
        return false;
    }
    MTLTextureDescriptor* d = [MTLTextureDescriptor texture2DDescriptorWithPixelFormat:MTLPixelFormatR32Uint
                                                                                 width:2 height:1 mipmapped:NO];
    d.usage = MTLTextureUsageShaderRead | MTLTextureUsageShaderWrite | MTLTextureUsageShaderAtomic;
    id<MTLTexture> t = [dev newTextureWithDescriptor:d];
    uint32_t px[2] = {3, 5};
    [t replaceRegion:MTLRegionMake2D(0, 0, 2, 1) mipmapLevel:0 withBytes:px bytesPerRow:8];
    id<MTLCommandBuffer> cb = [[dev newCommandQueue] commandBuffer];
    id<MTLComputeCommandEncoder> enc = [cb computeCommandEncoder];
    [enc setComputePipelineState:pso];
    [enc setTexture:t atIndex:b.textures.begin()->second];
    [enc dispatchThreadgroups:MTLSizeMake(1, 1, 1) threadsPerThreadgroup:MTLSizeMake(1, 1, 1)];
    [enc endEncoding];
    [cb commit];
    [cb waitUntilCompleted];
    [t getBytes:px bytesPerRow:8 fromRegion:MTLRegionMake2D(0, 0, 2, 1) mipmapLevel:0];
    if (cb.status != MTLCommandBufferStatusCompleted || px[0] != 3 || px[1] != 7) {
        std::fprintf(stderr, "[FAIL] image atomic: texels %u %u\n", px[0], px[1]);
        return false;
    }
    std::printf("[OK] image atomic is a texture atomic\n");
    return true;
}

// A stage with more textures than Metal has slots reaches the rest through the argument buffer.
bool TestTextureOverflow(id<MTLDevice> dev) {
    constexpr uint32_t n = 512;
    gcn_msl_options opts;
    gcn_msl_options_default(&opts);
    std::string msl, err;
    GcnMsl::Bindings b;
    const std::vector<uint32_t> none;
    if (!GcnMsl::Convert(SumTexturesSpirv(n), opts, msl, err, &b, &none)) {
        std::fprintf(stderr, "[FAIL] texture overflow: %s\n", err.c_str());
        return false;
    }
    GcnMsl::Bindings small;
    std::string small_msl;
    if (b.num_textures != 128 || b.textures.size() != 128 || b.arg_entries.size() != n - 128 ||
        b.argument_buffer != 0 || b.num_arg_entries != n - 128 ||
        !GcnMsl::Convert(SumTexturesSpirv(128), opts, small_msl, err, &small, &none) ||
        small.argument_buffer != -1 || small.num_textures != 128) {
        std::fprintf(stderr, "[FAIL] texture overflow: %zu slots, %zu entries\n", b.textures.size(),
                     b.arg_entries.size());
        return false;
    }
    if (!dev) return true;
    NSError* error = nil;
    id<MTLLibrary> lib = [dev newLibraryWithSource:[NSString stringWithUTF8String:msl.c_str()] options:nil error:&error];
    id<MTLFunction> fn = [lib newFunctionWithName:@"main0"];
    id<MTLComputePipelineState> pso = fn ? [dev newComputePipelineStateWithFunction:fn error:&error] : nil;
    if (!pso) {
        std::fprintf(stderr, "[FAIL] texture overflow: %s\n", error.localizedDescription.UTF8String);
        return false;
    }
    id<MTLCommandBuffer> cb = [[dev newCommandQueue] commandBuffer];
    id<MTLComputeCommandEncoder> enc = [cb computeCommandEncoder];
    [enc setComputePipelineState:pso];
    uint64_t args[n - 128] = {};
    float want = 0;
    for (uint32_t i = 0; i < n; ++i) {
        if (i == 5 || i == n - 2) continue; // an unbound slot and an empty entry both read 0
        MTLTextureDescriptor* d = [MTLTextureDescriptor texture2DDescriptorWithPixelFormat:MTLPixelFormatR32Float
                                                                                      width:1 height:1 mipmapped:NO];
        id<MTLTexture> t = [dev newTextureWithDescriptor:d];
        const float v = float(i + 1);
        [t replaceRegion:MTLRegionMake2D(0, 0, 1, 1) mipmapLevel:0 withBytes:&v bytesPerRow:4];
        want += v;
        if (b.arg_entries.count(1 + i)) {
            args[b.arg_entries[1 + i]] = t.gpuResourceID._impl;
            [enc useResource:t usage:MTLResourceUsageRead];
        } else {
            [enc setTexture:t atIndex:b.textures.at(1 + i)];
        }
    }
    id<MTLBuffer> out = [dev newBufferWithLength:16 options:MTLResourceStorageModeShared];
    [enc setBytes:args length:sizeof(args) atIndex:0];
    [enc setBuffer:out offset:0 atIndex:b.buffers.at(0).at(0)];
    [enc dispatchThreadgroups:MTLSizeMake(1, 1, 1) threadsPerThreadgroup:MTLSizeMake(1, 1, 1)];
    [enc endEncoding];
    [cb commit];
    [cb waitUntilCompleted];
    const float got = *static_cast<const float*>(out.contents);
    if (cb.status != MTLCommandBufferStatusCompleted || got != want) {
        std::fprintf(stderr, "[FAIL] texture overflow: sum %g, want %g (%s)\n", got, want,
                     cb.error.localizedDescription.UTF8String);
        return false;
    }
    std::printf("[OK] %u textures: 128 slots + %u argument buffer entries\n", n, n - 128);
    return true;
}

} // namespace

int main() {
    id<MTLDevice> dev = MTLCreateSystemDefaultDevice();
    if (!dev) {
        std::printf("warning: no Metal device available; skipping MTLLibrary compilation check\n");
    }
    if (!TestImageAtomic(dev) || !TestTextureOverflow(dev) || !TestTessShadersAndStride(dev)) {
        return 1;
    }
    if (!TestGsShaders(dev) || !TestGsLayer(dev)) {
        return 1;
    }
    std::printf("ALL TESS & GS SMOKE TESTS PASSED\n");
    return 0;
}
