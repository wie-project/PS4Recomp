// SPDX-License-Identifier: GPL-2.0-or-later
// Cases for the GNM driver's GPU test suite (its rig.h / cases.mm; append this file to cases.mm): what a shader reads at
// an address it computes itself. Each runs also without its switch, which shows the fault.
//
// Their two programs, as llvm-mc -mcpu=bonaire assembles them:
//   # @cs_table  out (V# s[4:7]) float4 [group x] = texel (0, 0) of texture k of the T# table at byte 0x100 of the block at s[0:1], k = its dword at byte 0x40 + 4 * group x. s8 = group id x. 1 thread
//     v_mov_b32 v1, s8
//     v_lshlrev_b32 v1, 2, v1
//     v_add_i32 v1, vcc, 0x40, v1
//     v_add_i32 v2, vcc, s0, v1
//     v_mov_b32 v3, s1
//     v_addc_u32 v3, vcc, 0, v3, vcc
//     v_readfirstlane_b32 s10, v2
//     v_readfirstlane_b32 s11, v3
//     s_load_dword s12, s[10:11], 0x0
//     s_waitcnt 0
//     s_mul_i32 s13, s12, 32
//     s_add_i32 s13, s13, 0x100
//     s_add_i32 s14, s13, 16
//     s_load_dwordx4 s[16:19], s[0:1], s13
//     s_load_dwordx4 s[20:23], s[0:1], s14
//     s_waitcnt 0
//     v_mov_b32 v4, 0
//     v_mov_b32 v5, 0
//     v_mov_b32 v6, 0
//     v_mov_b32 v7, 0
//     image_load_mip v[8:11], v[4:7], s[16:23] dmask:0xf unorm
//     v_mov_b32 v12, s8
//     v_lshlrev_b32 v12, 4, v12
//     s_waitcnt 0
//     buffer_store_dwordx4 v[8:11], v12, s[4:7], 0 offen
//     s_endpgm
//
//   # @cs_pick  out (V# s[4:7]) dword [group x] = the dword at byte 0x40 + 4 * group x of the block at s[0:1]. s8 = group id x. 1 thread
//     v_mov_b32 v1, s8
//     v_lshlrev_b32 v1, 2, v1
//     v_add_i32 v1, vcc, 0x40, v1
//     v_add_i32 v2, vcc, s0, v1
//     v_mov_b32 v3, s1
//     v_addc_u32 v3, vcc, 0, v3, vcc
//     v_readfirstlane_b32 s10, v2
//     v_readfirstlane_b32 s11, v3
//     s_load_dword s12, s[10:11], 0x0
//     s_waitcnt 0
//     v_mov_b32 v8, s12
//     v_mov_b32 v12, s8
//     v_lshlrev_b32 v12, 2, v12
//     buffer_store_dword v8, v12, s[4:7], 0 offen
//     s_endpgm
namespace gcn {
inline const std::vector<uint32_t> cs_table = {
    0x7e020208, 0x34020282, 0x4a0202c0, 0x4a040200, 0x7e060201, 0x50060680, 0x7e140502, 0x7e160503,
    0xc0060b00, 0xbf8c0000, 0x930da00c, 0x810dff0d, 0x00000100, 0x810e900d, 0xc088000d, 0xc08a000e,
    0xbf8c0000, 0x7e080280, 0x7e0a0280, 0x7e0c0280, 0x7e0e0280, 0xf0041f00, 0x00040804, 0x7e180208,
    0x34181884, 0xbf8c0000, 0xe0781000, 0x8001080c, 0xbf810000};
inline const std::vector<uint32_t> cs_pick = {
    0x7e020208, 0x34020282, 0x4a0202c0, 0x4a040200, 0x7e060201, 0x50060680, 0x7e140502, 0x7e160503,
    0xc0060b00, 0xbf8c0000, 0x7e10020c, 0x7e180208, 0x34181882, 0xe0701000, 0x8001080c, 0xbf810000};
} // namespace gcn

// A table of textures behind a bare pointer, the index read from memory at an address the shader computes: nothing
// tells the driver which entries a dispatch reads (PS4_GNM_IMAGE_TABLE_CAP: the first n are bound).
static void OpenTable() {
    Target tex[4] = {NewTarget(), NewTarget(), NewTarget(), NewTarget()};
    const uint32_t color[4] = {0xFF0000FFu, 0xFF00FF00u, 0xFFFF0000u, 0xFFFFFFFFu}; // red, green, blue, white
    for (int t = 0; t < 4; ++t)
        for (int k = 0; k < 64 * 64; ++k) At<uint32_t>(tex[t].addr)[k] = color[t];
    const uint64_t block = Alloc(4096), out = Alloc(4096);
    const auto entry = [&](uint32_t k, Words t) { memcpy(At<uint32_t>(block + 0x100 + 32 * k), t.data(), 32); };
    Words placeholder = TSharp(tex[3]);
    placeholder[3] = (placeholder[3] & 0x0FFFFFFFu) | 10u << 28; // a 3D texture among 2D ones
    entry(0, TSharp(tex[0]));
    entry(1, TSharp(tex[1]));
    entry(2, placeholder);
    entry(3, TSharp(tex[2]));
    entry(4, TSharp(tex[3])); // past the entries that are bound
    entry(5, Words(8, 0x3F800000u)); // not a T#
    const uint32_t index[7] = {1, 0, 3, 2, 4, 900, 1};
    memcpy(At<uint32_t>(block + 0x40), index, sizeof(index));
    const Words ud = Cat({GuestPtr(block), {0, 0}, RawBuffer(out, 4096)});
    const Color want[7] = {kGreen, kRed, kBlue, kZero, kZero, kZero, kGreen};
    const bool on = EnvIs("PS4_GNM_IMAGE_TABLE_CAP", "4"); // off: every read gives 0, as before
    const auto check = [&](const char* when, const Color* w) {
        for (int g = 0; g < 7; ++g) {
            const float* f = At<float>(out + 16 * g);
            CHECK((Color{f[0], f[1], f[2], f[3]} == (on ? w[g] : kZero)), "%s: entry %u reads %g %g %g %g", when, index[g], f[0], f[1], f[2], f[3]);
        }
    };
    Pm4 p;
    p.Cs(gcn::cs_table, ud, 1).Dispatch(7);
    p.Submit();
    Idle();
    check("the table as it was", want);
    // a texture comes in where the placeholder was, two go
    entry(1, placeholder);
    entry(2, TSharp(tex[1]));
    entry(3, Words(8, 0u));
    const Color then[7] = {kZero, kRed, kZero, kGreen, kZero, kZero, kZero};
    p.Submit();
    Idle();
    check("the table rewritten", then);
}
CASE(table_open, "the textures of a table whose index nothing bounds are read (PS4_GNM_IMAGE_TABLE_CAP)",
     "PS4_GNM_METAL=4", "PS4_GNM_METAL=4 PS4_GNM_POINTER_READS=1", "PS4_GNM_METAL=3 PS4_GNM_IMAGE_TABLE_CAP=4 PS4_GNM_POINTER_READS=1", "PS4_GNM_METAL=4 PS4_GNM_IMAGE_TABLE_CAP=4 PS4_GNM_POINTER_READS=1",
     "PS4_GNM_METAL=4 PS4_GNM_IMAGE_TABLE_CAP=4 PS4_GNM_POINTER_READS=1 PS4_GNM_FAST_FIT=1 PS4_GNM_FLAT_FAST=2") { OpenTable(); }
// An element of an array of constants behind a pointer, at an address computed in VGPRs (v_readfirstlane, s_load).
CASE(pointer_read, "a scalar load at an address the shader computes reads there (PS4_GNM_POINTER_READS)",
     "PS4_GNM_METAL=4", "PS4_GNM_METAL=3 PS4_GNM_POINTER_READS=1", "PS4_GNM_METAL=4 PS4_GNM_POINTER_READS=1") {
    const uint64_t block = Alloc(65536 + 4096), out = Alloc(4096);
    for (uint32_t i = 0; i < 64; ++i) At<uint32_t>(block + 0x40)[i] = 0x1000 + i;
    const Words ud = Cat({GuestPtr(block), {0, 0}, RawBuffer(out, 4096)});
    const bool on = EnvIs("PS4_GNM_POINTER_READS", "1"); // off: user data dword 0, as before
    Pm4 p;
    p.Cs(gcn::cs_pick, ud, 1).Dispatch(64);
    p.Submit();
    Idle();
    for (uint32_t i = 0; i < 64; ++i)
        CHECK(At<uint32_t>(out)[i] == (on ? 0x1000 + i : uint32_t(block)), "element %u reads %x", i, At<uint32_t>(out)[i]);
    for (uint32_t i = 0; i < 64; ++i) At<uint32_t>(block + 0x40)[i] = 0x2000 + i; // the CPU writes it again
    p.Submit();
    Idle();
    for (uint32_t i = 0; i < 64 && on; ++i)
        CHECK(At<uint32_t>(out)[i] == 0x2000 + i, "rewritten element %u reads %x", i, At<uint32_t>(out)[i]);
}
