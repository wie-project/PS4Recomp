// SPDX-FileCopyrightText: Copyright 2024 shadPS4 Emulator Project
// SPDX-License-Identifier: GPL-2.0-or-later

#pragma once

#include "common/types.h"

namespace Shader {

struct Profile {
    u32 max_viewport_width{};
    u32 max_viewport_height{};
    u32 max_shared_memory_size{};
    u32 supported_spirv{0x00010000};
    u32 subgroup_size{};
    u32 sparse_page_shift{};
    bool support_int8{};
    bool support_int16{};
    bool support_int64{};
    bool support_float16{};
    bool support_float64{};
    bool supports_denorm_behavior_independence{};
    bool supports_rounding_mode_independence{};
    bool support_fp16_denorm_preserve{};
    bool support_fp16_denorm_flush{};
    bool support_fp16_round_to_zero{};
    bool support_fp32_denorm_preserve{};
    bool support_fp32_denorm_flush{};
    bool support_fp32_round_to_zero{};
    bool support_fp64_denorm_preserve{};
    bool support_fp64_denorm_flush{};
    bool support_fp64_round_to_zero{};
    bool support_fp16_signed_zero_inf_nan_preserve{};
    bool support_fp32_signed_zero_inf_nan_preserve{};
    bool support_fp64_signed_zero_inf_nan_preserve{};
    bool supports_image_load_store_lod{};
    bool supports_native_cube_calc{};
    bool supports_trinary_minmax{};
    bool supports_buffer_fp32_atomic_min_max{};
    bool supports_image_fp32_atomic_min_max{};
    bool supports_buffer_int64_atomics{};
    bool supports_shared_int64_atomics{};
    bool supports_workgroup_explicit_memory_layout{};
    bool supports_amd_shader_explicit_vertex_parameter{};
    bool supports_fragment_shader_barycentric{};
    // PS4Recomp: a pixel shader reads the three vertices of a parameter and the I/J barycentrics
    // as plain inputs that an expansion vertex shader provides (gcn_shader_vertex_params_msl):
    // flat inputs at locations L, L + 32, L + 64 and float2 inputs at 96 + qualifier.
    bool supports_expanded_vertex_params{};
    bool supports_shader_subgroup_clock{};
    bool has_broken_spirv_clamp{};
    bool lower_left_origin_mode{};
    bool needs_manual_interpolation{};
    bool needs_lds_barriers{};
    bool needs_buffer_offsets{};
    bool needs_buffer_bounds_checks{}; // PS4Recomp: no robust buffer access (Metal)
    bool needs_unorm_fixup{};
    bool needs_clip_distance_emulation{};
    // PS4Recomp: the host sampler does not apply a LOD bias (MTLSamplerDescriptor.lodBias is
    // ignored on Apple7 GPUs and absent before macOS 26): sample instructions add the S# bias
    bool needs_sampler_lod_bias{};
    bool supports_shader_stencil_export{};
    // PS4Recomp: AbsentLanesPass (a compute wave has 64 lanes, also those past a small workgroup)
    bool emulate_absent_lanes{};
    // PS4Recomp: SimplifyReadConstLaneAddress (scalar loads at an address computed in VGPRs)
    bool lower_lane_pointers{};
    // PS4Recomp: entries of a T# table bound where nothing bounds its index (LowerDynamicImageTable; 0: none)
    u8 open_table_entries{};
    bool wave64_force_fallback{}; // PS4Recomp: testing only (GCN_COMPILE_WAVE64_FALLBACK)

    template <typename Stage>
    constexpr bool NeedPositionNoContraction(Stage hw_stage) const {
        return static_cast<u32>(hw_stage) == 3u; // HwStage::Export
    }

    bool operator==(const Profile&) const = default;
};

} // namespace Shader
