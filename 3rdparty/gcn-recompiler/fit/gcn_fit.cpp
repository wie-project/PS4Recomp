// SPDX-FileCopyrightText: Copyright 2026 PS4Recomp contributors
// SPDX-License-Identifier: GPL-2.0-or-later
//
// The per-draw work of a renderer's command processor, done faster:
//
// gcn_shader_build_flatbuf_simple: gcn_shader_build_flatbuf_tracked for the usual SRT programs, with
// the neighbouring dwords they copy read (and reported) as one.
//
// gcn_shader_sharps_fit: whether a draw's resources (sharps in its flattened user data) are ones a
// permutation was translated for, without building the draw's Info and StageSpecialization
// (gcn_shader_find_compatible_flat copies the whole Info per call). It keeps nothing between
// calls: every answer is worked out from the draw's own flattened user data, so none can be stale.
//
// Outside src/ on purpose: the sources there are hashed into the persistent shader caches' key
// (cmake/gcn_build_id.cmake), and nothing here changes a translation.

#include "api/gcn_shader_internal.h"
#include "shader_recompiler/ir/passes/srt.h"

using namespace Shader;

namespace {
// What the resources' GetSharp reads (as gcn_recompiler.cpp's FlatView)
struct FlatView {
    std::span<const u32> flattened_ud_buf;
    VAddr pgm_base;
    template <typename T>
    T ReadUdSharp(u32 idx) const {
        T t;
        std::memcpy(&t, &flattened_ud_buf[idx], sizeof(T));
        return t;
    }
};
} // namespace

// 1: they fit (StageSpecialization::IsCompatibleWithCapacity is true if the runtime infos are
// equal, which the caller knows); 0: they do not; -1: not answered here (a stage or resource whose
// specialization needs guest memory or a table), ask gcn_shader_find_compatible_flat.
extern "C" __attribute__((visibility("default"))) int gcn_shader_sharps_fit(const gcn_shader* s, const uint32_t* flat,
                                                                            size_t flat_dw) {
    if (!s || !flat) return -1;
    const Info& info = s->info;
    const StageSpecialization& have = s->spec;
    if (!have.Valid() || flat_dw < info.srt_info.flattened_bufsize_dw) return -1;
    if (info.sw_stage != SwStage::Vertex && info.sw_stage != SwStage::Fragment && info.sw_stage != SwStage::Compute)
        return -1;
    if (s->runtime.hw_stage == HwStage::Geometry) return -1;
    if (info.has_fetch_shader || info.fetch_shader_inlined || !have.vs_attribs.empty() ||
        !have.fetch_shader_data.attributes.empty() || have.inlined_fetch_hash)
        return -1;
    if (!info.fmasks.empty() || !info.image_tables.empty() || !have.fmasks.empty() || !have.image_tables.empty())
        return -1;
    if (have.buffers.size() != info.buffers.size() || have.images.size() != info.images.size() ||
        have.samplers.size() != info.samplers.size())
        return -1;
    if (have.buffers.empty() && have.images.empty() && have.samplers.empty()) return 1;
    if (have.start != Backend::Bindings{}) return -1;

    const FlatView v{{flat, info.srt_info.flattened_bufsize_dw}, info.pgm_base};
    // Each block as StageSpecialization's constructor and Compare: an invalid V# / T# does not count.
    for (size_t i = 0; i < info.buffers.size(); ++i) {
        const auto& desc = info.buffers[i];
        const AmdGpu::Buffer sharp = desc.GetSharp(v);
        if (!sharp) continue;
        BufferSpecialization spec{};
        spec.stride = sharp.GetStride();
        spec.misalign = desc.buffer_type == BufferType::Guest ? u32(sharp.base_address & 3) : 0;
        spec.is_formatted = desc.is_formatted;
        spec.swizzle_enable = sharp.swizzle_enable;
        if (spec.is_formatted) {
            spec.data_format = static_cast<u32>(sharp.GetDataFmt());
            spec.num_format = static_cast<u32>(sharp.GetNumberFmt());
            spec.dst_select = sharp.DstSelect();
            spec.num_conversion = sharp.GetNumberConversion();
        }
        if (spec.swizzle_enable) {
            spec.index_stride = sharp.index_stride;
            spec.element_size = sharp.element_size;
        }
        if (!(have.buffers[i] == spec)) return 0;
    }
    for (size_t i = 0; i < info.images.size(); ++i) {
        const auto& desc = info.images[i];
        const AmdGpu::Image sharp = desc.GetSharp(v);
        if (!sharp) continue;
        ImageSpecialization spec{};
        FillImageSpecialization(spec, desc, sharp);
        spec.num_bindings = desc.NumBindings(v);
        if (!(have.images[i] == spec)) return 0;
    }
    for (size_t i = 0; i < info.samplers.size(); ++i) {
        SamplerSpecialization spec{};
        const AmdGpu::Sampler sharp = info.samplers[i].GetSharp(v);
        if (sharp) {
            if (sharp.border_color_type == AmdGpu::BorderColor::Custom) return -1; // a table in guest memory
            spec.force_unnormalized = sharp.force_unnormalized;
            spec.force_degamma = sharp.force_degamma;
            spec.lod_bias = s->profile.needs_sampler_lod_bias ? u16(sharp.lod_bias.Value()) : 0;
        }
        if (!(have.samplers[i] == spec)) return 0;
    }
    return 1;
}

// gcn_shader_build_flatbuf_tracked from guest memory at mem (guest addresses 1 to mem_size - 1).
// 1 / 0: what that returns; out and the bytes reported to observe are the same. -1: the program has
// an operation that is not done here; out and the reports so far are to be thrown away.
extern "C" __attribute__((visibility("default"))) int gcn_shader_build_flatbuf_simple(
    const gcn_shader* s, const uint32_t user_data[16], const uint8_t* mem, uint64_t mem_size, uint32_t* out,
    size_t out_dw, gcn_observe_read_fn observe, void* observe_ctx) {
    constexpr u64 AddrMask = 0xFFFFFFFFFFFFULL;
    if (!s || !user_data || !mem || !out || !observe) return -1;
    const u32 dw = s->info.srt_info.flattened_bufsize_dw;
    if (out_dw < dw || out_dw < NUM_USER_DATA_REGS) return -1;
    std::memset(out, 0, dw * 4);
    std::memcpy(out, user_data, NUM_USER_DATA_REGS * 4);
    const std::span<const u32> program = s->info.srt_info.program;
    const u32* p = program.data();
    const u32* const end = p + program.size();
    u64 ptr_stack[64];
    u32 psp = 0;
    u64 cur = 0;
    bool ok = true;
    const auto readable = [&](u64 addr, u64 size) {
        return addr != 0 && addr < mem_size && size <= mem_size - addr;
    };
    while (p < end) {
        switch (static_cast<SrtOp>(*p++)) {
        case SrtOp::End:
            return ok;
        case SrtOp::PushPtrUd: {
            const u32 sgpr = *p++;
            ptr_stack[psp++ & 63] = cur;
            cur = sgpr + 1 < NUM_USER_DATA_REGS ? (u64(user_data[sgpr]) | u64(user_data[sgpr + 1]) << 32) & AddrMask : 0;
            break;
        }
        case SrtOp::PushPtrImm: {
            const u64 addr = cur + u64(*p++) * 4;
            ptr_stack[psp++ & 63] = cur;
            u64 v = 0;
            observe(observe_ctx, addr, sizeof(v));
            if (readable(addr, sizeof(v))) std::memcpy(&v, mem + addr, sizeof(v));
            else ok = false;
            cur = v & AddrMask;
            break;
        }
        case SrtOp::PopPtr:
            cur = psp ? ptr_stack[--psp & 63] : 0;
            break;
        case SrtOp::CopyImm: {
            const u32 src = p[0], dst = p[1];
            u32 n = 1;
            for (p += 2; end - p >= 3 && p[0] == u32(SrtOp::CopyImm) && p[1] == src + n && p[2] == dst + n &&
                         p[1] > src; p += 3)
                ++n;
            const u64 addr = cur + u64(src) * 4;
            observe(observe_ctx, addr, u64(n) * 4);
            if (readable(addr, u64(n) * 4)) {
                std::memcpy(out + dst, mem + addr, size_t(n) * 4);
                break;
            }
            for (u32 i = 0; i < n; ++i) {
                if (readable(addr + u64(i) * 4, 4)) std::memcpy(out + dst + i, mem + addr + u64(i) * 4, 4);
                else out[dst + i] = 0, ok = false;
            }
            break;
        }
        case SrtOp::StorePtr: {
            const u32 dst = *p++;
            out[dst] = static_cast<u32>(cur);
            out[dst + 1] = static_cast<u32>(cur >> 32) & 0xFFFu;
            break;
        }
        default:
            return -1;
        }
    }
    return ok;
}
