// SPDX-License-Identifier: GPL-2.0-or-later
/*
 * PS4Recomp - the identity of a guest shader: what the game itself says, nothing this program makes.
 *
 * A translated shader used to be known by the hash of its Metal text only, so every list of shaders
 * and pipelines was worth nothing to a build whose translator writes the same program differently.
 * The guest identity is made of the program's bytes and of the guest state that selects the
 * permutation (gcn_runtime_info and the specialization); it stays the same over translator changes,
 * builds, macOS updates and source trees, and the Metal text is a result below it.
 *
 *   guest id -> (translator build: the "ABI") -> hash of the Metal text -> library, pipeline
 *
 * Not part of it: guest addresses (the border color table, the GS copy shader's program: its hash is)
 * and what the stage does not use (ForEachField skips it), so leftovers there cannot make a new key.
 */
#pragma once
#include <cstdint>
#include <cstdio>
#include <cstring>
#include <string>
#include <vector>

#include "gcn_recompiler.h"

namespace ps4gnm_guest {

// Bump when the identity's inputs change (every recorded list starts again then).
constexpr uint32_t kIdVersion = 1;

struct Id {
    uint64_t a = 0, b = 0;
    bool operator==(const Id& o) const { return a == o.a && b == o.b; }
    bool operator!=(const Id& o) const { return !(*this == o); }
    bool operator<(const Id& o) const { return a != o.a ? a < o.a : b < o.b; }
    explicit operator bool() const { return a || b; }
};
struct IdHash {
    size_t operator()(const Id& i) const { return (size_t)(i.a ^ (i.b * 0x9E3779B97F4A7C15ull)); }
};

// Two independent 64-bit hashes over a stream of bytes.
struct Hasher {
    uint64_t a = 1469598103934665603ull, b = 0x9E3779B97F4A7C15ull;
    void Bytes(const void* p, size_t n) {
        const uint8_t* c = (const uint8_t*)p;
        for (size_t i = 0; i < n; ++i) {
            a = (a ^ c[i]) * 1099511628211ull;
            b = (b ^ c[i]) * 0x94D049BB133111EBull;
            b ^= b >> 29;
        }
    }
    void U64(uint64_t v) { Bytes(&v, sizeof(v)); }
    Id Done() const {
        Id r{a, b};
        r.b ^= r.b >> 30;
        r.b *= 0xBF58476D1CE4E5B9ull;
        r.b ^= r.b >> 27;
        if (!r) r.a = 1; // {0,0} means "none"
        return r;
    }
};

// Fields not every recompiler version has: the id is the same without them while they are 0 (ShaderId), so
// source trees with different recompilers share their records.
template <class Rt, class F>
auto NeoFields(Rt& rt, F&& f, int) -> decltype((void)rt.fs.obj_prim_id) {
    f("fs.obj_prim_id", rt.fs.obj_prim_id);
}
template <class Rt, class F>
void NeoFields(Rt&, F&&, long) {}
template <class Rt>
auto BorderTable(Rt& rt, int) -> decltype(&rt.ta_bc_base) {
    return &rt.ta_bc_base;
}
template <class Rt>
uint64_t* BorderTable(Rt&, long) {
    return nullptr;
}

// Calls f(name, field) for every field of rt the stage uses and that is no guest address. `field` is
// the integer or bool itself (by reference, so the same walk reads, writes, hashes and compares).
// Fields are stored and hashed by name, so a tree with a field more or less still shares its lists.
template <class Rt, class F>
void ForEachField(Rt& rt, F&& f) {
    char name[48];
    f("hw_stage", rt.hw_stage);
    f("sw_stage", rt.sw_stage);
    f("fp_denorm_mode32", rt.fp_denorm_mode32);
    f("fp_denorm_mode16_64", rt.fp_denorm_mode16_64);
    f("fp_round_mode32", rt.fp_round_mode32);
    f("fp_round_mode16_64", rt.fp_round_mode16_64);
    f("num_allocated_vgprs", rt.num_allocated_vgprs);
    f("num_user_data", rt.num_user_data);
    f("num_input_vgprs", rt.num_input_vgprs);
    f("dx10_clamp", rt.dx10_clamp);
    if (rt.sw_stage == GCN_SW_VERTEX) {
        f("vs_sw.step_rate_0", rt.vs_sw.step_rate_0);
        f("vs_sw.step_rate_1", rt.vs_sw.step_rate_1);
        f("vs_sw.vertex_sgpr_offset", rt.vs_sw.vertex_sgpr_offset);
        f("vs_sw.instance_sgpr_offset", rt.vs_sw.instance_sgpr_offset);
        f("vs_sw.is_indirect", rt.vs_sw.is_indirect);
        f("vs_sw.tess_emulated_primitive", rt.vs_sw.tess_emulated_primitive);
    }
    if (rt.hw_stage == GCN_HW_VS) {
        f("vs.num_outputs", rt.vs.num_outputs);
        for (int i = 0; i < 3; ++i)
            for (int k = 0; k < 4; ++k) {
                snprintf(name, sizeof(name), "vs.outputs[%d][%d]", i, k);
                f(name, rt.vs.outputs[i][k]);
            }
        f("vs.emulate_depth_negative_one_to_one", rt.vs.emulate_depth_negative_one_to_one);
        f("vs.clip_disable", rt.vs.clip_disable);
        f("vs.user_clip_plane_mask", rt.vs.user_clip_plane_mask);
    }
    if (rt.hw_stage == GCN_HW_PS) {
        f("fs.en_flags", rt.fs.en_flags);
        f("fs.addr_flags", rt.fs.addr_flags);
        f("fs.num_inputs", rt.fs.num_inputs);
        for (uint32_t i = 0; i < 32 && i < rt.fs.num_inputs; ++i) {
            snprintf(name, sizeof(name), "fs.inputs[%u].param_index", i);
            f(name, rt.fs.inputs[i].param_index);
            snprintf(name, sizeof(name), "fs.inputs[%u].is_default", i);
            f(name, rt.fs.inputs[i].is_default);
            snprintf(name, sizeof(name), "fs.inputs[%u].is_flat", i);
            f(name, rt.fs.inputs[i].is_flat);
            snprintf(name, sizeof(name), "fs.inputs[%u].default_value", i);
            f(name, rt.fs.inputs[i].default_value);
        }
        for (int i = 0; i < 8; ++i) {
            auto& c = rt.fs.color_buffers[i];
            snprintf(name, sizeof(name), "fs.color[%d].data_format", i);
            f(name, c.data_format);
            snprintf(name, sizeof(name), "fs.color[%d].num_format", i);
            f(name, c.num_format);
            snprintf(name, sizeof(name), "fs.color[%d].num_conversion", i);
            f(name, c.num_conversion);
            snprintf(name, sizeof(name), "fs.color[%d].export_format", i);
            f(name, c.export_format);
            snprintf(name, sizeof(name), "fs.color[%d].blend_self_scale", i);
            f(name, c.blend_self_scale);
            for (int k = 0; k < 4; ++k) {
                snprintf(name, sizeof(name), "fs.color[%d].swizzle[%d]", i, k);
                f(name, c.swizzle[k]);
            }
        }
        f("fs.z_export_format", rt.fs.z_export_format);
        f("fs.num_samples", rt.fs.num_samples);
        f("fs.mrtz_mask", rt.fs.mrtz_mask);
        f("fs.front_face_all_bits", rt.fs.front_face_all_bits);
        f("fs.dual_source_blending", rt.fs.dual_source_blending);
        f("fs.clip_distance_emulation", rt.fs.clip_distance_emulation);
        f("fs.depth_before_shader", rt.fs.depth_before_shader);
        NeoFields(rt, f, 0);
    }
    if (rt.hw_stage == GCN_HW_CS) {
        f("cs.shared_memory_size", rt.cs.shared_memory_size);
        for (int i = 0; i < 3; ++i) {
            snprintf(name, sizeof(name), "cs.workgroup_size[%d]", i);
            f(name, rt.cs.workgroup_size[i]);
            snprintf(name, sizeof(name), "cs.tgid_enable[%d]", i);
            f(name, rt.cs.tgid_enable[i]);
        }
    }
}

// The stages this identity (and the record of it) covers: those with a text of their own.
inline bool Covered(uint32_t hw, uint32_t sw) {
    return (hw == GCN_HW_VS && sw == GCN_SW_VERTEX) || hw == GCN_HW_PS || hw == GCN_HW_CS;
}

// The program (its bytes), the state and the specialization of a shader.
inline Id ShaderId(const uint64_t code_hash[2], uint32_t code_size, const gcn_runtime_info& rt, uint64_t spec,
                   uint32_t alt = 0) {
    Hasher h;
    h.U64(kIdVersion);
    h.U64(code_hash[0]);
    h.U64(code_hash[1]);
    h.U64(code_size);
    ForEachField(rt, [&](const char* name, const auto& v) {
        // name and value, only where set: a field an older tree does not have leaves the id as it was
        if (!v) return;
        h.Bytes(name, strlen(name));
        h.U64((uint64_t)v);
    });
    h.U64(spec);
    h.U64(alt);
    return h.Done();
}

// A vertex shader the renderer makes of another, for primitives Metal does not have or pixel shaders that
// read parameters per vertex (ps4_gnm_rectlist.h): the capture of its outputs, or the expansion that
// draws them. locations and barycentrics: what the pixel shader reads (0: RectList).
inline Id VariantId(const Id& base, bool expand, bool triangles, uint64_t locations, uint32_t barycentrics) {
    Hasher h;
    h.U64(kIdVersion);
    h.U64(base.a), h.U64(base.b);
    h.U64((uint64_t)expand | (uint64_t)triangles << 1 | 4);
    h.U64(locations);
    h.U64(barycentrics);
    return h.Done();
}

// The state of a pipeline with its shaders named by guest ids: `rest` is the pipeline key after the two
// shader hashes (ps4_gnm_pipeline_state.h). kind 'r' render, 'c' compute (rest: threads per group).
inline Id PipelineId(char kind, const Id& vs, const Id& ps, const void* rest, size_t n) {
    Hasher h;
    h.U64(kIdVersion);
    h.U64((uint64_t)kind);
    h.U64(vs.a), h.U64(vs.b), h.U64(ps.a), h.U64(ps.b);
    h.Bytes(rest, n);
    return h.Done();
}

// "fs.mrtz_mask 1 -> 0, ..." where b differs from a (at most 6 fields named), "" if nothing does.
inline std::string FieldDiff(const gcn_runtime_info& a, const gcn_runtime_info& b) {
    std::vector<std::pair<std::string, uint64_t>> av, bv;
    ForEachField(a, [&](const char* n, const auto& v) { av.emplace_back(n, (uint64_t)v); });
    ForEachField(b, [&](const char* n, const auto& v) { bv.emplace_back(n, (uint64_t)v); });
    std::string out;
    int shown = 0, more = 0;
    const auto find = [](const std::vector<std::pair<std::string, uint64_t>>& l, const std::string& n) {
        for (const auto& e : l)
            if (e.first == n) return e.second;
        return (uint64_t)0;
    };
    const auto note = [&](const std::string& n, uint64_t x, uint64_t y) {
        if (x == y) return;
        if (shown == 6) {
            ++more;
            return;
        }
        out += (shown++ ? ", " : "") + n + " " + std::to_string(x) + " -> " + std::to_string(y);
    };
    for (const auto& e : bv) note(e.first, find(av, e.first), e.second);
    for (const auto& e : av) {
        bool in_b = false;
        for (const auto& g : bv) in_b |= g.first == e.first;
        if (!in_b) note(e.first, e.second, 0);
    }
    if (more) out += " (+" + std::to_string(more) + ")";
    return out;
}

} // namespace ps4gnm_guest
