// SPDX-FileCopyrightText: Copyright 2024 shadPS4 Emulator Project
// SPDX-License-Identifier: GPL-2.0-or-later

#pragma once

#include <bitset>

#include "common/types.h"
#include "shader_recompiler/backend/bindings.h"
#include "shader_recompiler/frontend/fetch_shader.h"
#include "shader_recompiler/info.h"
#include "shader_recompiler/profile.h"

namespace Shader {

struct VsAttribSpecialization {
    u32 divisor{};
    AmdGpu::NumberClass num_class{};
    AmdGpu::CompMapping dst_select{};
    // PS4Recomp: Gcn::IsVertexFetchable of the V#: a shader translated with Metal vertex
    // attributes is not one for a draw whose V# needs the fetch shader translated inline
    bool fetchable{};

    bool operator==(const VsAttribSpecialization&) const = default;
};

struct BufferSpecialization {
    u32 stride : 14;
    u32 is_formatted : 1;
    u32 swizzle_enable : 1;
    u32 data_format : 6;
    u32 num_format : 4;
    u32 index_stride : 2;
    u32 element_size : 2;
    // PS4Recomp: base address & 3. Metal binds buffers at dword-aligned offsets; the shader
    // reads such a buffer from the dword below and shifts (see EmitLoadBufferB32xN).
    u32 misalign : 2;
    AmdGpu::CompMapping dst_select{};
    AmdGpu::NumberConversion num_conversion{};

    bool operator==(const BufferSpecialization& other) const {
        return stride == other.stride && is_formatted == other.is_formatted &&
               misalign == other.misalign &&
               swizzle_enable == other.swizzle_enable &&
               (!is_formatted ||
                (data_format == other.data_format && num_format == other.num_format &&
                 dst_select == other.dst_select && num_conversion == other.num_conversion)) &&
               (!swizzle_enable ||
                (index_stride == other.index_stride && element_size == other.element_size));
    }
};

struct ImageSpecialization {
    AmdGpu::ImageType type = AmdGpu::ImageType::Color2D;
    bool is_integer = false;
    bool is_storage = false;
    bool is_srgb = false;
    // PS4Recomp: a 1D image read as 2D (Image::Is1DAs2D): its view type is Color2D(Array) like a
    // 2D image's, but its instructions' address VGPRs are 1D ones
    bool is_1d_as_2d = false;
    // PS4Recomp: an FMask surface; a sample or read of it is the FMask path's constant (see
    // PatchImageSharp), not a texture read
    bool is_fmask = false;
    // PS4Recomp: a variant of a T# slot (LowerImageVariants) holds a T# whose number conversion
    // and sRGB-ness are none the shader selects at run time (ImageResource::variant_subkeys); a
    // variant's specialization has neither field, they are run-time choices there
    bool variant_miss = false;
    AmdGpu::CompMapping dst_select{};
    AmdGpu::NumberConversion num_conversion{};
    // FIXME any pipeline cache changes needed?
    u32 num_bindings = 0;

    bool operator==(const ImageSpecialization&) const = default;
};

// PS4Recomp: the specialization of the T# `sharp` read through `desc`, but for the binding count
// (StageSpecialization sets it). The variant keys (ImageVariantKey) are made from it too.
inline void FillImageSpecialization(ImageSpecialization& spec, const ImageResource& desc,
                                    const AmdGpu::Image& sharp) {
    spec.type = sharp.GetViewType(desc.is_array);
    spec.is_1d_as_2d = sharp.Is1DAs2D();
    spec.is_integer = AmdGpu::IsInteger(sharp.GetNumberFmt());
    spec.is_storage = desc.is_written;
    if (spec.is_storage) {
        spec.dst_select = sharp.DstSelect();
    } else {
        spec.is_srgb = sharp.GetNumberFmt() == AmdGpu::NumberFormat::Srgb;
        spec.is_fmask = AmdGpu::IsFmask(sharp.GetDataFmt());
    }
    spec.num_conversion = sharp.GetNumberConversion();
    if (desc.variant != NoImageVariant) {
        static_assert(u32(AmdGpu::NumberConversion::SrgbToNorm) < 8);
        const u32 subkey = u32(spec.is_srgb) | u32(spec.num_conversion) << 1;
        spec.variant_miss = !((desc.variant_subkeys >> subkey) & 1);
        spec.is_srgb = false;
        spec.num_conversion = {};
    }
}

// PS4Recomp: the specialization of a valid T# a read-only image slot holds, as one number (the
// variant keys of LowerImageVariants): equal keys, equal specializations (a read-only image has
// one binding). An FMask surface has one key: its reads are a constant whatever its format. Never
// 0 (a valid view type is at least Color1D = 8).
constexpr u32 ImageVariantKeyFmask = 1u << 7; // ImageSpecialization::is_fmask in a variant key
inline u32 ImageVariantKey(const ImageResource& desc, const AmdGpu::Image& sharp) {
    ImageSpecialization s{};
    FillImageSpecialization(s, desc, sharp);
    static_assert(u32(AmdGpu::ImageType::Color2DMsaaArray) < 16);
    if (s.is_fmask) {
        return ImageVariantKeyFmask;
    }
    return u32(s.type) | u32(s.is_integer) << 4 | u32(s.is_srgb) << 5 | u32(s.is_1d_as_2d) << 6 |
           u32(s.num_conversion) << 8;
}
// The parts of a key that are run-time choices in a variant (ImageSpecialization::variant_miss):
// the keys of one class share an image binding and a texture read.
constexpr u32 ImageVariantSubkeyBits = (1u << 5) | (7u << 8);
constexpr u32 ImageVariantClass(u32 key) {
    return key & ~ImageVariantSubkeyBits;
}
// sRGB-ness and number conversion as a bit index of ImageResource::variant_subkeys
constexpr u32 ImageVariantSubkey(u32 key) {
    return ((key >> 5) & 1) | ((key >> 8) & 7) << 1;
}

struct FMaskSpecialization {
    u32 width;
    u32 height;

    bool operator==(const FMaskSpecialization&) const = default;
};

// PS4Recomp: a border color of the table (TA_BC_BASE_ADDR). Metal samplers have fixed ones, so the
// shader returns the color for coordinates outside of [0, 1] on the axes that clamp to the border
// (the sampler clamps those to the edge).
// shortcut: filtering does not blend the last half texel with the border; the table is read when a
// draw's resources are, a title that rewrites only the table is not noticed.
struct CustomBorder {
    u32 axes{}; // bit 0 x, bit 1 y; 0: no custom border
    std::array<u32, 4> color{};

    CustomBorder() = default;
    CustomBorder(const AmdGpu::Sampler& sampler, u64 table) {
        if (sampler.border_color_type != AmdGpu::BorderColor::Custom || !table) {
            return;
        }
        const auto is_border = [](AmdGpu::ClampMode mode) {
            return mode == AmdGpu::ClampMode::ClampHalfBorder ||
                   mode == AmdGpu::ClampMode::ClampBorder;
        };
        axes = u32(is_border(sampler.clamp_x)) | u32(is_border(sampler.clamp_y)) << 1;
        if (axes) {
            GcnShim::ReadGuest(table + sampler.border_color_ptr.Value() * 16, color.data(),
                               sizeof(color));
        }
    }

    bool operator==(const CustomBorder&) const = default;
};

struct SamplerSpecialization {
    u8 force_unnormalized : 1;
    u8 force_degamma : 1;
    // PS4Recomp: the raw S# LOD_BIAS field, with Profile::needs_sampler_lod_bias only (the
    // shader adds it then); 0 otherwise, so other hosts do not specialize on it
    u16 lod_bias;
    // PS4Recomp: the border the shader applies, see CustomBorder
    CustomBorder border;

    bool operator==(const SamplerSpecialization&) const = default;
};

/**
 * Alongside runtime information, this structure also checks bound resources
 * for compatibility. Can be used as a key for storing shader permutations.
 * Is separate from runtime information, because resource layout can only be deduced
 * after the first compilation of a module.
 */
struct StageSpecialization {
    static constexpr size_t MaxStageResources =
        ((NUM_BUFFERS + NUM_IMAGES + 63) / 64) * 64;

    const Info* info{};
    RuntimeInfo runtime_info{};
    std::bitset<MaxStageResources> bitset{};
    Gcn::FetchShaderData fetch_shader_data{};
    // PS4Recomp: Gcn::InlinedFetchShaderHash of a VS with Info::fetch_shader_inlined, else 0
    u64 inlined_fetch_hash{};
    SmallVector<VsAttribSpecialization, 32> vs_attribs;
    SmallVector<BufferSpecialization, 16> buffers;
    SmallVector<ImageSpecialization, 16> images;
    SmallVector<FMaskSpecialization, 8> fmasks;
    SmallVector<SamplerSpecialization, 16> samplers;
    // PS4Recomp: the entry-count bucket (ImageTableBucket) of every bound of every T# table
    // (Info::image_tables), in order: the entries the SRT program copies depend on it
    SmallVector<u8, 8> image_tables;
    Backend::Bindings start{};

    StageSpecialization() = default;
    StageSpecialization(const Info& info_, RuntimeInfo runtime_info_, const Profile& profile_,
                        Backend::Bindings start_)
        : info{&info_}, runtime_info{runtime_info_}, start{start_} {
        if (info_.sw_stage == SwStage::Vertex && Gcn::ParseFetchShader(info_, fetch_shader_data)) {
            // Specialize shader on VS input number types to follow spec.
            ForEachSharp(vs_attribs, fetch_shader_data.attributes,
                         [this](auto& spec, const auto& desc, AmdGpu::Buffer sharp) {
                             using InstanceIdType = Shader::Gcn::VertexAttribute::InstanceIdType;
                             if (const auto step_rate = desc.GetStepRate();
                                 step_rate != InstanceIdType::None) {
                                 spec.divisor = step_rate == InstanceIdType::OverStepRate0
                                                    ? runtime_info.sw.vs.step_rate_0
                                                    : (step_rate == InstanceIdType::OverStepRate1
                                                           ? runtime_info.sw.vs.step_rate_1
                                                           : 1);
                             }
                             spec.num_class = AmdGpu::GetNumberClass(sharp.GetNumberFmt());
                             spec.dst_select = sharp.DstSelect();
                             spec.fetchable = Gcn::IsVertexFetchable(sharp);
                         });
        }
        if (info_.sw_stage == SwStage::Vertex && info_.fetch_shader_inlined) {
            inlined_fetch_hash = Gcn::InlinedFetchShaderHash(info_);
        }
        u32 binding{};
        ForEachSharp(binding, buffers, info->buffers,
                     [](auto& spec, const auto& desc, AmdGpu::Buffer sharp) {
                         spec.stride = sharp.GetStride();
                         spec.misalign = desc.buffer_type == BufferType::Guest
                                             ? u32(sharp.base_address & 3) : 0;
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
                     });
        ForEachSharp(binding, images, info->images,
                     [&](auto& spec, const auto& desc, AmdGpu::Image sharp) {
                         FillImageSpecialization(spec, desc, sharp);
                         spec.num_bindings = desc.NumBindings(*info);
                     });
        ForEachSharp(binding, fmasks, info->fmasks,
                     [](auto& spec, const auto& desc, AmdGpu::Image sharp) {
                         spec.width = sharp.width;
                         spec.height = sharp.height;
                     });
        ForEachSharp(samplers, info->samplers,
                     [&](auto& spec, const auto& desc, AmdGpu::Sampler sharp) {
                         spec.border = CustomBorder{sharp, runtime_info.ta_bc_base};
                         spec.force_unnormalized = sharp.force_unnormalized;
                         spec.force_degamma = sharp.force_degamma;
                         spec.lod_bias =
                             profile_.needs_sampler_lod_bias ? u16(sharp.lod_bias.Value()) : 0;
                     });
        for (const auto& table : info->image_tables) {
            for (u32 i = 0; i < table.num_bounds; ++i) {
                image_tables.push_back(
                    ImageTableBucket(table.bounds[i].Entries(info->flattened_ud_buf.data())));
            }
        }

        // Initialize runtime_info fields that rely on analysis in tessellation passes
        if (info->sw_stage == SwStage::TessellationControl ||
            info->sw_stage == SwStage::TessellationEval) {
            TessellationDataConstantBuffer tess_constants{};
            info->ReadTessConstantBuffer(tess_constants);
            runtime_info.InitFromTessConstants(tess_constants);
        }
    }

    void ForEachSharp(auto& spec_list, auto& desc_list, auto&& func) {
        for (const auto& desc : desc_list) {
            auto& spec = spec_list.emplace_back();
            const auto sharp = desc.GetSharp(*info);
            if (!sharp) {
                continue;
            }
            func(spec, desc, sharp);
        }
    }

    void ForEachSharp(u32& binding, auto& spec_list, auto& desc_list, auto&& func) {
        for (const auto& desc : desc_list) {
            auto& spec = spec_list.emplace_back();
            const auto sharp = desc.GetSharp(*info);
            if (!sharp) {
                binding++;
                continue;
            }
            bitset[binding++] = true;
            func(spec, desc, sharp);
        }
    }

    [[nodiscard]] bool Valid() const {
        return info != nullptr;
    }

    bool Compare(const StageSpecialization& other, bool allow_table_capacity) const {
        if (!Valid() || !other.Valid()) {
            return false;
        }

        if (vs_attribs != other.vs_attribs) {
            return false;
        }

        if (runtime_info != other.runtime_info) {
            return false;
        }

        if (fetch_shader_data != other.fetch_shader_data) {
            return false;
        }

        if (inlined_fetch_hash != other.inlined_fetch_hash) {
            return false;
        }

        if (fmasks != other.fmasks) {
            return false;
        }

        if (!allow_table_capacity) {
            if (image_tables != other.image_tables) return false;
        } else {
            if (info->image_tables.size() != other.info->image_tables.size() ||
                image_tables.size() != other.image_tables.size()) return false;
            size_t bound = 0;
            for (const auto& table : info->image_tables) {
                if (table.kind == ImageTableKind::None) {
                    // An unsupported table must be retranslated when any of its bounds changes.
                    for (u32 i = 0; i < table.num_bounds; ++i, ++bound) {
                        if (image_tables[bound] != other.image_tables[bound]) return false;
                    }
                } else {
                    if (table.num_bounds != 1 ||
                        table.bounds[0].Entries(other.info->flattened_ud_buf.data()) > table.num_entries)
                        return false;
                    ++bound;
                }
            }
        }

        // For VS which only generates geometry and doesn't have any inputs, its start
        // bindings still may change as they depend on previously processed FS. The check below
        // handles this case and prevents generation of redundant permutations. This is also safe
        // for other types of shaders with no bindings.
        if (buffers.empty() && images.empty() && samplers.empty()) {
            return true;
        }

        if (start != other.start) {
            return false;
        }

        u32 binding{};
        for (u32 i = 0; i < buffers.size(); i++) {
            if (other.bitset[binding++] && buffers[i] != other.buffers[i]) {
                return false;
            }
        }
        for (u32 i = 0; i < images.size(); i++) {
            if (other.bitset[binding++] && images[i] != other.images[i]) {
                return false;
            }
        }

        for (u32 i = 0; i < samplers.size(); i++) {
            if (samplers[i] != other.samplers[i]) {
                return false;
            }
        }
        return true;
    }

    bool operator==(const StageSpecialization& other) const { return Compare(other, false); }

    // A larger lowered table may serve a draw with fewer entries. Resource and sampler
    // specializations are still compared for every slot; this deliberately rejects uncertain
    // cases rather than assuming that padded descriptors have compatible types.
    bool IsCompatibleWithCapacity(const StageSpecialization& other) const {
        return Compare(other, true);
    }

    void Serialize(Serialization::Archive& ar) const;
    bool Deserialize(Serialization::Archive& ar);
};

} // namespace Shader
