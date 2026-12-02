// SPDX-FileCopyrightText: Copyright 2024 shadPS4 Emulator Project
// SPDX-License-Identifier: GPL-2.0-or-later
// Modified for PS4Recomp gcn-recompiler: guest memory reads go through compat/guest_memory.h and
// the SRT walker is the portable RunSrtProgram() interpreter.

#pragma once

#include <bit>
#include <span>
#include <vector>
#include <boost/container/small_vector.hpp>
#include "common/assert.h"
#include "common/types.h"
#include "compat/guest_memory.h"
#include "shader_recompiler/backend/bindings.h"
#include "shader_recompiler/frontend/copy_shader.h"
#include "shader_recompiler/frontend/tessellation.h"
#include "shader_recompiler/ir/attribute.h"
#include "shader_recompiler/ir/passes/srt.h"
#include "shader_recompiler/ir/reg.h"
#include "shader_recompiler/ir/type.h"
#include "shader_recompiler/params.h"
#include "shader_recompiler/resource.h"
#include "shader_recompiler/runtime_info.h"

namespace Serialization {
struct Archive;
}

namespace Shader {

enum class Qualifier : u8 {
    None,
    Smooth,
    NoPerspective,
    PerVertex,
    Flat,
    Centroid,
    Sample,
};

// PS4Recomp: T# tables a shader indexes at run time (LowerDynamicImageTable). The T# of a site
// is read at dword offset first + stride * index of a buffer; the entries a draw can reach are
// copied into the flattened user data by the SRT program and bound as ordinary images.
enum class ImageTableKind : u8 {
    None,    // no bound fits (more than MaxImageTableEntries entries): the sites read the null image
    Records, // the table buffer's V# bounds it: entries k = 0.. with dword first + stride * k in it
    Indexed, // the index is read from a record of a bounded buffer: one entry per distinct index
             // its records hold, and index 0 (what an index read past that buffer returns)
    Loop,    // the index is a loop counter 0, 1, ... N - 1, N read from the flattened user data
    BitScan, // the index is a bit position from FindILsb32, bounded by a bitmask or 32 bits
    ScalarIndex, // one index loaded from a scalar float constant and converted by the SRT program
    Runs,        // contiguous runs of identical T# entries across the full table buffer
};

// Entries bound per table at most (the discrete form: one sample per entry, then a select)
constexpr u32 MaxImageTableEntries = SrtMaxTableIndices;
// A bound with more entries is taken only when every bound of the table has more.
constexpr u32 PreferredImageTableEntries = 64;
constexpr u32 MaxImageTableBounds = 3;
// Each valid lowered table consumes at least one of the stage's image slots.
constexpr u32 MaxImageTables = 128;
// Records of an index buffer the SRT program scans for an Indexed table at most
constexpr u32 MaxImageTableIndexRecords = 4096;
// Slots of a table buffer the SRT program scans for contiguous descriptor runs at most
constexpr u32 MaxImageTableRunRecords = 8192;

// How many entries of a table a draw reaches, from the draw's flattened user data.
struct ImageTableBound {
    ImageTableKind kind{};
    // Records: the elements (first + stride * k) of the table buffer whose first dword lies
    // below its size (an s_buffer_load past that reads 0): the buffer's V# at flat[vs]
    SharpLocation vs{};
    u32 size_imm{};
    u32 first_dw{};
    u32 stride_dw{};
    // Loop: N = flat[count_dw], compared with the counter as `compare`. Indexed / Runs: flat[count_dw]
    // is the number of distinct entries/runs (~0u: too many records). ScalarIndex:
    // flat[count_dw] is the single index loaded and converted by the SRT program.
    SharpLocation count_dw{};
    LoopCompare compare{};

    u64 Entries(const u32* flat) const {
        if (kind == ImageTableKind::Loop) {
            return DynamicLoopEntries(flat[count_dw], compare);
        }
        if (kind == ImageTableKind::Indexed || kind == ImageTableKind::Runs) {
            return flat[count_dw];
        }
        if (kind == ImageTableKind::ScalarIndex) {
            return 1;
        }
        if (kind == ImageTableKind::BitScan) {
            if (count_dw != UNKNOWN_LOCATION) {
                const u32 mask = flat[count_dw];
                if (mask == 0) {
                    return 32;
                }
                const u32 max_bit = 31 - std::countl_zero(mask);
                const u32 limit = size_imm ? size_imm : 32;
                return std::min(u64(max_bit + 1), u64(limit));
            }
            return size_imm ? size_imm : 32;
        }
        const u64 size = SrtBufferBytes(flat + vs, size_imm);
        const u64 first_end = (u64(first_dw) + 1) * 4;
        return size < first_end ? 0 : (size - first_end) / (u64(stride_dw) * 4) + 1;
    }
};

// Specialize on the exact reachable count, with one separate bucket for unsupported overflow.
inline u8 ImageTableBucket(u64 entries) {
    return entries <= MaxImageTableEntries ? static_cast<u8>(entries == 0 ? 0 : entries - 1)
                                           : static_cast<u8>(MaxImageTableEntries);
}
inline u32 ImageTableBucketEntries(u8 bucket) {
    return bucket < MaxImageTableEntries ? u32(bucket) + 1 : MaxImageTableEntries + 1;
}

struct ImageTableResource {
    ImageTableKind kind{}; // the bound the entries were made for (None: none fits, no entries)
    u32 table_buffer{};    // Info::buffers index of the buffer the T#s are read from
    u32 first_dw{};        // T# dword i at first + i + stride * index
    u32 stride_dw{};
    u32 num_dwords{};      // 8, or 4 for r128
    u32 index_buffer = ~0u; // Indexed: Info::buffers index of the buffer holding the indices
    u32 num_entries{};     // images bound (ImageResource::table == this table)
    u32 reached{};         // entries the compiling draw reaches (`kind`'s bound)
    u32 num_sites{};       // image instructions reading the table
    u32 num_bounds{};
    std::array<ImageTableBound, MaxImageTableBounds> bounds{}; // every bound the table's form allows

    bool SameTable(const ImageTableResource& o) const {
        return kind == o.kind && table_buffer == o.table_buffer && first_dw == o.first_dw &&
               stride_dw == o.stride_dw && num_dwords == o.num_dwords &&
               index_buffer == o.index_buffer;
    }
};
using ImageTableList = boost::container::small_vector<ImageTableResource, 8>;

// The kinds whose entries past a draw's count are unused (no offset selects them), so that a table
// may have more entries than the draw it is made for reaches.
constexpr bool PoolsTableCapacity(ImageTableKind kind) {
    return kind == ImageTableKind::Indexed || kind == ImageTableKind::Runs;
}
// The entries to make each table with during a translation (gcn_compile_desc::pool): in the order
// of Info::image_tables, taken by the tables of the same form (SameTable). nullptr: none.
inline thread_local const ImageTableList* t_table_capacity = nullptr;

// PS4Recomp: what the permutations of a program that exist already (gcn_compile_desc::pool) were
// translated with, for LowerImageVariants: per permutation, the SRT program the flatten pass made
// (Info::srt_base_size) and the T# of each image slot it reads directly from that program's
// flatbuf, or of each variant of such a slot.
struct ImageVariantSeen {
    u32 src{};                // flatbuf dword of the slot's T# dword 0
    u32 flags{};              // SrtImageFlags
    std::array<u32, 8> sharp{}; // the T# it was translated with
    u32 variant{};              // a variant of the slot (the slot has variants there); u32: no padding
};
struct ImageVariantPool {
    std::vector<u32> base_program; // without its End
    u32 base_flat_dw{};
    std::vector<ImageVariantSeen> seen;
};
// nullptr: no pool
inline thread_local const std::vector<ImageVariantPool>* t_image_variant_pool = nullptr;

/**
 * Contains general information generated by the shader recompiler for an input program.
 */
// PS4Recomp: Profile::supports_expanded_vertex_params. Vertex k (0..2) of a per-vertex pixel
// shader parameter is the flat input at its location + k * VertexParamStride; the I/J barycentrics
// of each qualifier are a float2 input at BaryInputLocation + BaryInput. The same numbers are
// GCN_VERTEX_PARAM_STRIDE / GCN_BARY_INPUT_LOCATION in gcn_recompiler.h.
constexpr u32 VertexParamStride = 40;
constexpr u32 BaryInputLocation = 120;
static_assert(VertexParamStride > 32, "input location 32 (param 31 behind clip distances)");
enum class BaryInput : u32 {
    Smooth,
    SmoothCentroid,
    SmoothSample,
    NoPersp,
    NoPerspCentroid,
    NoPerspSample,
};

struct InfoPersistent {
    BufferResourceList buffers;
    ImageResourceList images;
    SamplerResourceList samplers;
    FMaskResourceList fmasks;

    u32 fetch_shader_sgpr_base{};
    u32 shared_memory_scratch_size{};

    u64 pgm_hash{};

    s32 tess_consts_dword_offset = -1;
    IR::ScalarReg tess_consts_ptr_base = IR::ScalarReg::Max;
    HwStage hw_stage;
    SwStage sw_stage;

    u8 mrt_mask{};
    bool has_fetch_shader{};
    // PS4Recomp: the VS calls a fetch shader whose instructions are translated into it (its
    // buffer loads read the vertex buffers; has_fetch_shader is false: no vertex attributes).
    // Translator::EmitFetch does it when an attribute's V# is not Gcn::IsVertexFetchable.
    bool fetch_shader_inlined{};
    // PS4Recomp: why (Gcn::VertexFetchProblem bits of the first attribute Metal cannot fetch) and
    // which attribute that is, when fetch_shader_inlined
    u8 fetch_inline_reason{};
    u8 fetch_inline_attrib{};
    bool has_bitwise_xor{};
    bool uses_dma{};
    // PS4Recomp: buffer accesses through V#s loaded at run time read and write guest memory
    // through the guest page table (GCN_BUFFER_BDA_PAGETABLE) and report to the fault buffer
    bool uses_guest_memory{};
    // PS4Recomp: image reads through a T# loaded at run time that read the null image
    u32 null_image_reads{};
    // PS4Recomp: T# tables the shader indexes at run time (their entries are images)
    ImageTableList image_tables;
    // PS4Recomp: always 0 (v_writelane was emitted as 0; now a per-lane select), kept for the API
    u32 zeroed_write_lanes{};
    // PS4Recomp: wave64 EXEC-divergent ifs and loops that needed the whole wave but were left per
    // subgroup (predicate_wave64_pass.cpp fell back), and cross-lane reads (v_readlane,
    // v_readfirstlane, v_mbcnt) left per subgroup in non-uniform control flow (known gaps)
    u32 unpredicated_wave_regions{};
    u32 per_subgroup_lane_ops{};
    // PS4Recomp: s_endpgm (or an unreachable end) in EXEC-divergent code kept as an end of the
    // lanes that reach it, because nothing after it needs the whole wave (predicate_wave64_pass.cpp,
    // EndsNeedTheWave). GCN ends the whole wave there; the wave's other lanes run on (known gap).
    u32 per_lane_ends{};

    InfoPersistent() = default;
    InfoPersistent(HwStage hw_stage_, SwStage sw_stage_, u64 pgm_hash_)
        : hw_stage{hw_stage_}, sw_stage{sw_stage_}, pgm_hash{pgm_hash_} {}
};

struct Info : InfoPersistent {
    struct AttributeFlags {
        bool Get(IR::Attribute attrib, u32 comp = 0) const {
            return flags[Index(attrib)] & (1 << comp);
        }

        bool GetAny(IR::Attribute attrib) const {
            return flags[Index(attrib)];
        }

        void Set(IR::Attribute attrib, u32 comp = 0) {
            flags[Index(attrib)] |= (1 << comp);
        }

        u32 NumComponents(IR::Attribute attrib) const {
            return 4;
        }

        static size_t Index(IR::Attribute attrib) {
            return static_cast<size_t>(attrib);
        }

        std::array<u8, IR::NumAttributes> flags;
    };

    enum class ReadConstType {
        None = 0,
        Immediate = 1 << 0,
        Dynamic = 1 << 1,
    };

    struct Interpolation {
        Qualifier primary;
        Qualifier auxiliary;
    };

    std::span<const u32> user_data;
    std::vector<u32> flattened_ud_buf;
    PersistentSrtInfo srt_info;
    // PS4Recomp: the SRT program size (with its End) and flatbuf size the flatten pass made,
    // before the resource patching appended to them. Image slots are told apart by their flatbuf
    // dwords in it across the permutations of a program (LowerImageVariants).
    u32 srt_base_size{};
    u32 srt_base_flat_dw{};
    // PS4Recomp: the T# dwords each image was translated with, in the order of `images`: the
    // translating draw's (0 if not a single load), or for a variant (ImageResource::variant) the
    // one it is made for (FillImageVariants)
    std::vector<std::array<u32, 8>> image_sharps;
    // PS4Recomp: every key of every image variant slot (LowerImageVariants) with a T# of it, also
    // those of a class that has another key's T# and of the FMask class that has no image
    // binding: what the next permutations of the program learn from this one
    std::vector<ImageVariantSeen> variant_keys_seen;

    AttributeFlags loads{};
    AttributeFlags stores{};

    ReadConstType readconst_types{};
    CopyShaderData gs_copy_data;
    u32 uses_patches{};

    VAddr pgm_base;
    bool has_storage_images{};
    bool has_discard{};
    bool has_image_gather{};
    bool has_image_query{};
    bool has_flatbuf{};
    bool uses_buffer_atomic_float_min_max{};
    bool uses_image_atomic_float_min_max{};
    bool uses_lane_id{};
    bool uses_shader_clock{};
    bool uses_group_quad{};
    bool uses_group_shuffle{};
    bool uses_group_ballot{};
    IR::Type shared_types{};
    bool uses_fp16{};
    bool uses_fp64{};
    bool uses_pack_10_11_11{};
    bool uses_unpack_10_11_11{};
    bool uses_buffer_int64_atomics{};
    bool uses_shared_int64_atomics{};
    bool stores_tess_level_outer{};
    bool stores_tess_level_inner{};
    bool translation_failed{};

    std::array<Interpolation, IR::NumParams> fs_interpolation{};

    Info() = default;
    Info(HwStage stage_, SwStage l_stage_, ShaderParams params)
        : InfoPersistent(stage_, l_stage_, params.hash), pgm_base{params.Base()},
          user_data{params.user_data} {}

    template <typename T>
    inline T ReadUdSharp(u32 sharp_idx) const {
        return *reinterpret_cast<const T*>(&flattened_ud_buf[sharp_idx]);
    }

    static constexpr VAddr MinTableAddress = 0x10000ULL;

    template <typename T>
    T ReadUdReg(u32 ptr_index, u32 dword_offset) const {
        T data{};
        const size_t byte_offset = size_t{dword_offset} * sizeof(u32);
        if (ptr_index != IR::NumScalarRegs && ptr_index != 0xFFFFFFFFu) {
            if (ptr_index >= user_data.size() ||
                sizeof(u64) > (user_data.size() - ptr_index) * sizeof(u32)) {
                return data;
            }
            u64 base = user_data[ptr_index] | (static_cast<u64>(user_data[ptr_index + 1]) << 32);
            base &= 0xFFFFFFFFFFFFULL;
            if (base < MinTableAddress) {
                return data;
            }
            GcnShim::ReadGuest(base + byte_offset, &data, sizeof(T));
            return data;
        }
        if (byte_offset <= user_data.size_bytes() &&
            sizeof(T) <= user_data.size_bytes() - byte_offset) {
            std::memcpy(&data, user_data.data() + dword_offset, sizeof(T));
        }
        return data;
    }

    void AddBindings(Backend::Bindings& bnd) const {
        bnd.buffer += buffers.size();
        bnd.unified += buffers.size() + images.size() + samplers.size();
    }

    void RefreshFlatBuf() {
        flattened_ud_buf.resize(srt_info.flattened_bufsize_dw);
        ASSERT(user_data.size() <= NUM_USER_DATA_REGS);
        std::memcpy(flattened_ud_buf.data(), user_data.data(), user_data.size_bytes());
        if (!srt_info.program.empty()) {
            const auto& gm = GcnShim::CurrentGuestMemory();
            RunSrtProgram(srt_info.program, user_data.data(), flattened_ud_buf.data(), gm.read,
                          gm.ctx);
        }
    }

    // During translation: an entry of a table this draw leaves unused gets the T# of the first
    // used one, so that the shader (and its specialization) has its image type and can be used
    // for draws that reach the entry. RefreshFlatBuf undoes it.
    void PadTableEntries() {
        boost::container::small_vector<const ImageResource*, 8> used(image_tables.size(), nullptr);
        for (const ImageResource& image : images) {
            if (image.table != NoImageTable && !used[image.table] && image.GetSharp(*this)) {
                used[image.table] = &image;
            }
        }
        for (const ImageResource& image : images) {
            if (image.table == NoImageTable || !used[image.table] ||
                !PoolsTableCapacity(image_tables[image.table].kind) || image.GetSharp(*this)) {
                continue;
            }
            for (u32 i = 0; i < image_tables[image.table].num_dwords; ++i) {
                flattened_ud_buf[image.sharp_fetch.offsets[i]] =
                    flattened_ud_buf[used[image.table]->sharp_fetch.offsets[i]];
            }
        }
    }

    // During translation: each variant of an image slot (LowerImageVariants) holds the T# it is
    // made for, so that the shader and its specialization are that variant's. RefreshFlatBuf
    // undoes it (the draw's T# is in the variant it selects only).
    void FillImageVariants() {
        for (size_t i = 0; i < images.size() && i < image_sharps.size(); ++i) {
            const ImageResource& image = images[i];
            if (image.variant == NoImageVariant) {
                continue;
            }
            const u32 nd = image.is_r128 ? 4 : 8;
            for (u32 k = 0; k < nd; ++k) {
                flattened_ud_buf[image.sharp_fetch.offsets[0] + k] = image_sharps[i][k];
            }
        }
    }

    // After translation: the T# of every image that is not a variant, from the flatbuf.
    void KeepImageSharps() {
        image_sharps.resize(images.size());
        for (size_t i = 0; i < images.size(); ++i) {
            const ImageResource& image = images[i];
            if (image.variant != NoImageVariant) {
                continue;
            }
            image_sharps[i] = {};
            if (image.sharp_fetch.summary == SharpFetch<AmdGpu::Image>::Summary::SingleLoad) {
                const u32 nd = image.is_r128 ? 4 : 8;
                for (u32 k = 0; k < nd && image.sharp_fetch.offsets[0] + k < flattened_ud_buf.size(); ++k) {
                    image_sharps[i][k] = flattened_ud_buf[image.sharp_fetch.offsets[0] + k];
                }
            }
        }
    }

    void ReadTessConstantBuffer(TessellationDataConstantBuffer& tess_constants) const {
        tess_constants = {};
        ASSERT(tess_consts_dword_offset >= 0); // We've already tracked the V# UD
        auto buf = ReadUdReg<AmdGpu::Buffer>(static_cast<u32>(tess_consts_ptr_base),
                                             static_cast<u32>(tess_consts_dword_offset));
        VAddr base = buf.base_address;
        if (base < MinTableAddress) {
            return;
        }
        GcnShim::ReadGuest(base, &tess_constants, sizeof(tess_constants));
    }

    void Serialize(Serialization::Archive& ar) const;
    bool Deserialize(Serialization::Archive& ar);
};
DECLARE_ENUM_FLAG_OPERATORS(Info::ReadConstType);

} // namespace Shader
