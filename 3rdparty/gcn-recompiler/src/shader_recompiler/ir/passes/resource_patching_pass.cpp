// SPDX-FileCopyrightText: Copyright 2024-2026 shadPS4 Emulator Project
// SPDX-License-Identifier: GPL-2.0-or-later

#include <algorithm>
#include <bit>
#include <cmath>
#include <cstdlib>
#include <limits>
#include <map>
#include <optional>
#include <span>
#include <string>
#include <stdexcept>
#include <unordered_map>
#include <vector>
#include "shader_recompiler/info.h"
#include "shader_recompiler/specialization.h"
#include "shader_recompiler/ir/basic_block.h"
#include "shader_recompiler/ir/dominance.h"
#include "shader_recompiler/ir/ir_emitter.h"
#include "shader_recompiler/ir/opcodes.h"
#include "shader_recompiler/ir/operand_helper.h"
#include "shader_recompiler/ir/passes/ir_passes.h"
#include "shader_recompiler/ir/passes/resource_pass.h"
#include "shader_recompiler/ir/passes/srt.h"
#include "shader_recompiler/frontend/control_flow_graph.h"
#include "shader_recompiler/ir/reinterpret.h"
#include "shader_recompiler/profile.h"
#include "shader_recompiler/resource.h"
#include "video_core/amdgpu/resource.h"

namespace Shader::Optimization {
namespace {

IR::Type BufferDataType(const IR::Inst& inst, const Profile& profile) {
    switch (inst.GetOpcode()) {
    case IR::Opcode::LoadBufferU8:
    case IR::Opcode::StoreBufferU8:
        return IR::Type::U8;
    case IR::Opcode::LoadBufferU16:
    case IR::Opcode::StoreBufferU16:
        return IR::Type::U16;
    case IR::Opcode::LoadBufferU64:
    case IR::Opcode::StoreBufferU64:
    case IR::Opcode::BufferAtomicIAdd64:
    case IR::Opcode::BufferAtomicSMax64:
    case IR::Opcode::BufferAtomicSMin64:
    case IR::Opcode::BufferAtomicUMax64:
    case IR::Opcode::BufferAtomicUMin64:
        return IR::Type::U64;
    case IR::Opcode::BufferAtomicFMax32:
    case IR::Opcode::BufferAtomicFMin32:
        return profile.supports_buffer_fp32_atomic_min_max ? IR::Type::F32 : IR::Type::U32;
    case IR::Opcode::LoadBufferFormatF32:
    case IR::Opcode::StoreBufferFormatF32:
        // Formatted buffer loads can use a variety of types.
        return IR::Type::U32 | IR::Type::F32 | IR::Type::U16 | IR::Type::U8;
    default:
        return IR::Type::U32;
    }
}

u32 BufferAddressShift(const IR::Inst& inst, AmdGpu::DataFormat data_format) {
    switch (inst.GetOpcode()) {
    case IR::Opcode::LoadBufferU8:
    case IR::Opcode::StoreBufferU8:
        return 0;
    case IR::Opcode::LoadBufferU16:
    case IR::Opcode::StoreBufferU16:
        return 1;
    case IR::Opcode::LoadBufferU64:
    case IR::Opcode::StoreBufferU64:
    case IR::Opcode::BufferAtomicIAdd64:
    case IR::Opcode::BufferAtomicSMax64:
    case IR::Opcode::BufferAtomicSMin64:
    case IR::Opcode::BufferAtomicUMax64:
    case IR::Opcode::BufferAtomicUMin64:
        return 3;
    case IR::Opcode::LoadBufferFormatF32:
    case IR::Opcode::StoreBufferFormatF32: {
        switch (data_format) {
        case AmdGpu::DataFormat::Format8:
            return 0;
        case AmdGpu::DataFormat::Format8_8:
        case AmdGpu::DataFormat::Format16:
            return 1;
        case AmdGpu::DataFormat::Format8_8_8_8:
        case AmdGpu::DataFormat::Format16_16:
        case AmdGpu::DataFormat::Format10_11_11:
        case AmdGpu::DataFormat::Format2_10_10_10:
        case AmdGpu::DataFormat::Format16_16_16_16:
        case AmdGpu::DataFormat::Format32:
        case AmdGpu::DataFormat::Format32_32:
        case AmdGpu::DataFormat::Format32_32_32:
        case AmdGpu::DataFormat::Format32_32_32_32:
            return 2;
        default:
            return 0;
        }
        break;
    }
    case IR::Opcode::ReadConstBuffer:
        // Provided address is already in dwords
        return 0;
    default:
        return 2;
    }
}

class Descriptors {
public:
    explicit Descriptors(Info& info_)
        : info{info_}, buffer_resources{info_.buffers}, image_resources{info_.images},
          sampler_resources{info_.samplers}, fmask_resources(info_.fmasks) {}

    u32 Add(const BufferResource& desc) {
        const u32 index{Add(buffer_resources, desc, [&desc](const auto& existing) {
            return desc.sharp_fetch == existing.sharp_fetch && desc.post_op == existing.post_op &&
                   desc.post_op_dw1_mask == existing.post_op_dw1_mask &&
                   desc.buffer_type == existing.buffer_type;
        }, NUM_BUFFERS)};
        auto& buffer = buffer_resources[index];
        buffer.used_types |= desc.used_types;
        buffer.is_written |= desc.is_written;
        buffer.is_read |= desc.is_read;
        buffer.is_formatted |= desc.is_formatted;
        return index;
    }

    u32 Add(const ImageResource& desc) {
        const u32 index{Add(image_resources, desc, [&desc](const auto& existing) {
            return desc.sharp_fetch == existing.sharp_fetch && desc.is_array == existing.is_array &&
                   desc.mip_fallback_mode == existing.mip_fallback_mode &&
                   desc.constant_mip_index == existing.constant_mip_index &&
                   desc.post_op == existing.post_op;
        }, NUM_IMAGES)};
        auto& image = image_resources[index];
        image.is_atomic |= desc.is_atomic;
        image.is_written |= desc.is_written;
        return index;
    }

    u32 Add(const SamplerResource& desc) {
        const u32 index{Add(sampler_resources, desc, [this, &desc](const auto& existing) {
            return desc.sharp_fetch == existing.sharp_fetch && desc.post_op == existing.post_op &&
                   desc.post_op_tsharp_dw3_off == existing.post_op_tsharp_dw3_off &&
                   desc.is_depth == existing.is_depth;
        }, NUM_SAMPLERS)};
        return index;
    }

    u32 Add(const FMaskResource& desc) {
        u32 index = Add(fmask_resources, desc, [&desc](const auto& existing) {
            return desc.sharp_idx == existing.sharp_idx;
        }, NUM_FMASKS);
        return index;
    }

private:
    template <typename Descriptors, typename Descriptor, typename Func>
    static u32 Add(Descriptors& descriptors, const Descriptor& desc, Func&& pred,
                   size_t max_count) {
        const auto it{std::ranges::find_if(descriptors, pred)};
        if (it != descriptors.end()) {
            return static_cast<u32>(std::distance(descriptors.begin(), it));
        }
        if (descriptors.size() >= max_count) {
            throw std::length_error("shader resource count exceeds its stage limit");
        }
        descriptors.push_back(desc);
        return static_cast<u32>(descriptors.size()) - 1;
    }

    const Info& info;
    BufferResourceList& buffer_resources;
    ImageResourceList& image_resources;
    SamplerResourceList& sampler_resources;
    FMaskResourceList& fmask_resources;
};

} // Anonymous namespace

using SharpSources = boost::container::small_vector<const IR::Inst*, 4>;

SharpLocation SharpLocationFromSource(const IR::Inst* inst) {
    while (inst && inst->GetOpcode() != IR::Opcode::GetUserData &&
           inst->GetOpcode() != IR::Opcode::ReadConst &&
           inst->GetOpcode() != IR::Opcode::ReadConstBuffer) {
        if (inst->GetOpcode() == IR::Opcode::BitwiseAnd32 ||
            inst->GetOpcode() == IR::Opcode::BitwiseOr32 ||
            inst->GetOpcode() == IR::Opcode::ShiftLeftLogical32 ||
            inst->GetOpcode() == IR::Opcode::ShiftRightLogical32) {
            if (auto* a0 = inst->Arg(0).TryInst()) {
                inst = a0;
                continue;
            } else if (inst->NumArgs() > 1 && inst->Arg(1).TryInst()) {
                inst = inst->Arg(1).TryInst();
                continue;
            }
        }
        break;
    }
    if (!inst || (inst->GetOpcode() != IR::Opcode::GetUserData && inst->GetOpcode() != IR::Opcode::ReadConst &&
                  inst->GetOpcode() != IR::Opcode::ReadConstBuffer)) {
        // PS4Recomp: a value the shader computes (its flags are not a flatbuf offset)
        return UNKNOWN_LOCATION;
    }
    SharpLocation location{};
    if (inst->GetOpcode() == IR::Opcode::GetUserData) {
        return static_cast<SharpLocation>(inst->Arg(0).ScalarReg());
    } else if (inst->GetOpcode() == IR::Opcode::ReadConstBuffer) {
        location = inst->Flags<IR::BufferInstInfo>().flatbuf_off_dw;
    } else {
        location = inst->Flags<SharpLocation>();
    }
    if (location == 0) {
        LOG_WARNING(Render_Recompiler, "Sharp source was not flatenned");
        return UNKNOWN_LOCATION;
    }
    return location;
}

template <typename T>
SharpFetch<T> ConstructSharpFetch(const SharpReference& sharp) {
    using Summary = SharpFetch<T>::Summary;
    SharpFetch<T> sharp_fetch{};
    for (u32 i = 0; i < sharp.num_dwords; i++) {
        auto dword = sharp.dwords[i];
        if (dword.IsImmediate()) {
            sharp_fetch.immediates[i] = dword.U32();
        } else {
            sharp_fetch.offsets[i] = SharpLocationFromSource(dword.Inst());
            sharp_fetch.load_mask |= (1 << i);
            if (sharp_fetch.offsets[i] == UNKNOWN_LOCATION) {
                sharp_fetch.summary = Summary::Invalid;
            }
        }
    }
    if (sharp_fetch.summary != Summary::Invalid) {
        const u32 base = sharp_fetch.offsets[0];
        for (u32 i = 1; i < sharp.num_dwords; ++i) {
            if (sharp_fetch.offsets[i] - base != i) {
                return sharp_fetch;
            }
        }
        sharp_fetch.summary = Summary::SingleLoad;
    }
    return sharp_fetch;
}

// PS4Recomp: true if the V# dword is an immediate or is read from the flattened user data (the
// renderer then fetches the sharp before the draw); false for a value only the shader knows: a
// V# loaded at an offset computed in the shader (s_load_dwordx4 s[4:7], s[0:1], s2 in a loop),
// or computed from such a load.
static bool IsFlattenedSharpDword(const IR::Value& dword) {
    if (dword.IsImmediate()) {
        return true;
    }
    const IR::Inst* inst = dword.Inst();
    while (inst && inst->GetOpcode() != IR::Opcode::GetUserData &&
           inst->GetOpcode() != IR::Opcode::ReadConst &&
           inst->GetOpcode() != IR::Opcode::ReadConstBuffer) {
        if (inst->GetOpcode() == IR::Opcode::BitwiseAnd32 ||
            inst->GetOpcode() == IR::Opcode::BitwiseOr32 ||
            inst->GetOpcode() == IR::Opcode::ShiftLeftLogical32 ||
            inst->GetOpcode() == IR::Opcode::ShiftRightLogical32) {
            if (auto* a0 = inst->Arg(0).TryInst()) {
                inst = a0;
                continue;
            } else if (inst->NumArgs() > 1 && inst->Arg(1).TryInst()) {
                inst = inst->Arg(1).TryInst();
                continue;
            }
        }
        break;
    }
    if (!inst) {
        return false;
    }
    switch (inst->GetOpcode()) {
    case IR::Opcode::GetUserData:
        return true;
    case IR::Opcode::ReadConst:
        return inst->Flags<u16>() != 0;
    case IR::Opcode::ReadConstBuffer: {
        const auto f = inst->Flags<IR::BufferInstInfo>();
        return f.sharp_source != 0 && f.flatbuf_off_dw != 0;
    }
    default:
        return false;
    }
}

// "dword i: producer" for the dwords of a sharp that are not flattened (error messages)
static std::string DescribeUnflattened(const SharpReference& sharp) {
    std::string out;
    for (u32 i = 0; i < sharp.num_dwords; ++i) {
        if (IsFlattenedSharpDword(sharp.dwords[i])) {
            continue;
        }
        const IR::Inst* inst = sharp.dwords[i].Inst();
        out += fmt::format("{}dword {}: {}", out.empty() ? "" : ", ", i, IR::NameOf(inst->GetOpcode()));
        if (inst->GetOpcode() == IR::Opcode::ReadConst || inst->GetOpcode() == IR::Opcode::Void) {
            out += fmt::format(" (offset {})", inst->GetOpcode() == IR::Opcode::ReadConst && inst->Arg(1).IsImmediate()
                                                   ? fmt::format("{}", inst->Arg(1).U32())
                                                   : std::string("computed"));
        }
    }
    return out;
}

static bool IsFlattenedSharp(const SharpReference& sharp) {
    for (u32 i = 0; i < sharp.num_dwords; ++i) {
        if (!IsFlattenedSharpDword(sharp.dwords[i])) {
            return false;
        }
    }
    return true;
}

// PS4Recomp: a buffer access through a V# the shader loads at run time (IsFlattenedSharp false),
// or any MUBUF/MTBUF access with ADDR64. No binding can stand for it: it becomes guest memory
// loads and stores (LoadGuestU32 / StoreGuestU32) addressed from the V# dwords as the shader
// holds them, with GCN's addressing and range check (address = base + index * stride + offset; a
// dword is accessed only when it lies below stride * num_records bytes, num_records bytes when
// stride is 0, and the V# type is 0). With ADDR64 the offset is the 64-bit VGPR address plus
// soffset and inst_offset, without the num_records check (see in_range below). Compute shaders
// load and store; draw stages only load (their stores fail the translation). Formatted accesses
// convert 32-bit data formats (no conversion: the dwords are moved as they are) with dst_sel
// applied to loads; a V# with another data or number format, a swizzled V#, an
// unaligned dword or an address past 40 bits is reported to the renderer through the fault
// buffer and that access is not made. Accesses that cannot be lowered (8/16/64-bit, atomics, a
// tbuffer format other than 32-bit) fail the translation.
static void LowerDynamicBufferAccess(IR::Inst& inst, Info& info) {
    namespace G = GuestMemory;
    const IR::Opcode op = inst.GetOpcode();
    const auto flags = inst.Flags<IR::BufferInstInfo>();
    const u32 pc = static_cast<u32>(flags.pc.Value());

    bool is_store = false;
    bool is_format = false;
    u32 num_dwords = 1;
    bool f32_data = false;
    switch (op) {
    case IR::Opcode::ReadConstBuffer:
    case IR::Opcode::LoadBufferU32:
        break;
    case IR::Opcode::LoadBufferU32x2:
        num_dwords = 2;
        break;
    case IR::Opcode::LoadBufferU32x3:
        num_dwords = 3;
        break;
    case IR::Opcode::LoadBufferU32x4:
        num_dwords = 4;
        break;
    case IR::Opcode::LoadBufferF32:
    case IR::Opcode::LoadBufferF32x2:
    case IR::Opcode::LoadBufferF32x3:
    case IR::Opcode::LoadBufferF32x4:
        num_dwords = 1 + u32(op) - u32(IR::Opcode::LoadBufferF32);
        f32_data = true;
        break;
    case IR::Opcode::StoreBufferU32:
    case IR::Opcode::StoreBufferU32x2:
    case IR::Opcode::StoreBufferU32x3:
    case IR::Opcode::StoreBufferU32x4:
        num_dwords = 1 + u32(op) - u32(IR::Opcode::StoreBufferU32);
        is_store = true;
        break;
    case IR::Opcode::StoreBufferF32:
    case IR::Opcode::StoreBufferF32x2:
    case IR::Opcode::StoreBufferF32x3:
    case IR::Opcode::StoreBufferF32x4:
        num_dwords = 1 + u32(op) - u32(IR::Opcode::StoreBufferF32);
        is_store = true;
        f32_data = true;
        break;
    case IR::Opcode::LoadBufferFormatF32:
        is_format = true;
        num_dwords = 4;
        break;
    case IR::Opcode::StoreBufferFormatF32:
        is_format = true;
        is_store = true;
        num_dwords = 4;
        break;
    default:
        UNREACHABLE_MSG("{} at pc {:#x}: buffer access through a V# loaded at run time is not "
                        "implemented for this operation",
                        IR::NameOf(op), pc);
    }
    // Draw stages reach guest memory for loads only (the renderer's draw path binds the page
    // table and a fault slot that never probes; see GmDrawSlot in ps4_gnm_draw.mm).
    if (is_store && info.sw_stage != SwStage::Compute) {
        UNREACHABLE_MSG("{} at pc {:#x}: buffer store to guest memory ({}) in a non-compute shader "
                        "(guest memory stores are only implemented for compute)",
                        IR::NameOf(op), pc, flags.addr64 ? "ADDR64" : "a V# loaded at run time");
    }
    static_assert(u32(IR::Opcode::LoadBufferF32x4) - u32(IR::Opcode::LoadBufferF32) == 3);
    static_assert(u32(IR::Opcode::StoreBufferU32x4) - u32(IR::Opcode::StoreBufferU32) == 3);
    static_assert(u32(IR::Opcode::StoreBufferF32x4) - u32(IR::Opcode::StoreBufferF32) == 3);

    const bool inst_typed = is_format && flags.inst_data_fmt != AmdGpu::DataFormat::FormatInvalid;
    u32 inst_components = 0;
    if (inst_typed) {
        const auto dfmt = flags.inst_data_fmt.Value();
        const auto nfmt = flags.inst_num_fmt.Value();
        const bool fmt_ok = dfmt == AmdGpu::DataFormat::Format32 || dfmt == AmdGpu::DataFormat::Format32_32 ||
                            dfmt == AmdGpu::DataFormat::Format32_32_32 ||
                            dfmt == AmdGpu::DataFormat::Format32_32_32_32;
        const bool nfmt_ok = nfmt == AmdGpu::NumberFormat::Uint || nfmt == AmdGpu::NumberFormat::Sint ||
                             nfmt == AmdGpu::NumberFormat::Float;
        if (!fmt_ok || !nfmt_ok) {
            UNREACHABLE_MSG("{} at pc {:#x}: tbuffer format {}/{} through a V# loaded at run time "
                            "(only 32-bit uint/sint/float formats are implemented)",
                            IR::NameOf(op), pc, dfmt, nfmt);
        }
        inst_components = AmdGpu::NumComponents(dfmt);
    }

    IR::IREmitter ir{*inst.GetParent(), IR::Block::InstructionList::s_iterator_to(inst)};
    IR::Inst* handle = inst.Arg(0).Inst();
    ASSERT_MSG(handle->NumArgs() == 4, "V# of {} with {} dwords", IR::NameOf(op), handle->NumArgs());
    const IR::U32 dw0{handle->Arg(0)};
    const IR::U32 dw1{handle->Arg(1)};
    const IR::U32 dw2{handle->Arg(2)};
    const IR::U32 dw3{handle->Arg(3)};
    const auto field = [&](const IR::U32& dw, u32 offset, u32 count) {
        return ir.BitFieldExtract(dw, ir.Imm32(offset), ir.Imm32(count));
    };
    // base bits 0..39: the GPU ignores bits 40..47 of the V# (games leave other values there;
    // Uncharted 4's async compute does), as AmdGpu::Buffer::base_address does
    const IR::U64 base = ir.PackUint2x32(ir.CompositeConstruct(dw0, ir.BitwiseAnd(dw1, ir.Imm32(0xFFu))));
    const IR::U32 stride = field(dw1, 16, 14);
    const IR::U1 swizzled = ir.INotEqual(field(dw1, 31, 1), ir.Imm32(0u));
    const IR::U32 num_records = dw2;
    const IR::U1 is_buffer = ir.IEqual(field(dw3, 30, 2), ir.Imm32(0u));
    const IR::U64 size = IR::U64{ir.Select(ir.IEqual(stride, ir.Imm32(0u)), ir.UConvert(64, num_records),
                                           ir.IMul(ir.UConvert(64, stride), ir.UConvert(64, num_records)))};

    // byte offset of the access in the buffer, in 64 bits (index * stride does not wrap)
    IR::U64 offset;
    if (flags.addr64) {
        // ADDR64 (CI ISA, MUBUF/MTBUF): address = V#.base + VGPR[vaddr:vaddr+1] (64 bits) +
        // soffset + inst_offset; idxen and offen are not used.
        // the address args hold (VGPR[vaddr], VGPR[vaddr + 1], soffset) (Translator::BufferAddress)
        const IR::U64 vaddr64 = ir.PackUint2x32(
            ir.CompositeConstruct(IR::GetBufferIndexArg(&inst), IR::GetBufferVOffsetArg(&inst)));
        const IR::U32 rest = ir.IAdd(ir.Imm32(u32(flags.inst_offset.Value())), IR::GetBufferSOffsetArg(&inst));
        offset = ir.IAdd(vaddr64, ir.UConvert(64, rest));
    } else if (op == IR::Opcode::ReadConstBuffer) {
        offset = ir.ShiftLeftLogical(ir.UConvert(64, IR::U32{inst.Arg(1)}), ir.Imm32(2u));
    } else {
        IR::U32 index = flags.index_enable ? IR::GetBufferIndexArg(&inst) : ir.Imm32(0u);
        // ADD_TID_ENABLE: thread_id[5:0] of the wave (compute only, see ComputeWaveLane)
        const IR::U1 add_tid = ir.INotEqual(field(dw3, 23, 1), ir.Imm32(0u));
        index = ir.IAdd(index, IR::U32{ir.Select(add_tid, ComputeWaveLane(ir), ir.Imm32(0u))});
        IR::U32 voffset = ir.IAdd(ir.Imm32(u32(flags.inst_offset.Value())), IR::GetBufferSOffsetArg(&inst));
        if (flags.voffset_enable) {
            voffset = ir.IAdd(voffset, IR::GetBufferVOffsetArg(&inst));
        }
        offset = ir.IAdd(ir.IMul(ir.UConvert(64, index), ir.UConvert(64, stride)), ir.UConvert(64, voffset));
    }
    // ADDR64 is not range checked against num_records: the 64-bit VGPR address is a pointer, not
    // an offset into the V#'s records (CI ISA: idxen/offen and the record index are not used with
    // it). TLOU's hair and foliage shaders read their shadow cascades through a V# of base 0,
    // stride 4, num_records 0xFFFFFFFF (16 GiB) at addresses near 0x11_2006_xxxx (68 GiB): a range
    // check would return 0, and the PS4 frame shows those surfaces shadowed (Task 7 of the TLOU
    // colour plan). The page table still checks the 40-bit address and the mapping.
    const auto in_range = [&](const IR::U64& byte) {
        if (flags.addr64) {
            return ir.Imm1(true);
        }
        return ir.ILessThanEqual(ir.IAdd(byte, ir.Imm64(u64(4))), size, false);
    };
    // Reports only for an access that reaches the buffer: through a null V# (num_records 0, as
    // in a zeroed copy table entry) or past its end an access is a no-op, as on GCN.
    const IR::U1 reaches = ir.LogicalAnd(is_buffer, in_range(offset));
    const IR::U1 unaligned =
        ir.INotEqual(ir.BitwiseAnd(IR::U32{ir.CompositeExtract(ir.UnpackUint2x32(offset), 0)}, ir.Imm32(3u)), ir.Imm32(0u));
    ir.GuestReportStatus(ir.LogicalAnd(reaches, swizzled), G::StatusSwizzle);
    ir.GuestReportStatus(ir.LogicalAnd(reaches, unaligned), G::StatusUnaligned);
    IR::U1 usable = ir.LogicalAnd(is_buffer, ir.LogicalNot(ir.LogicalOr(swizzled, unaligned)));

    // data and number format of a formatted access, dst_sel
    IR::U32 components = ir.Imm32(num_dwords); // dwords accessed
    IR::U1 int_format = ir.Imm1(false);
    std::array<IR::U32, 4> dst_sel{};
    if (is_format && !inst_typed) {
        const IR::U32 dfmt = field(dw3, 15, 4);
        const IR::U32 nfmt = field(dw3, 12, 3);
        const auto eq = [&](const IR::U32& v, u32 k) { return ir.IEqual(v, ir.Imm32(k)); };
        components = IR::U32{ir.Select(eq(dfmt, u32(AmdGpu::DataFormat::Format32)), ir.Imm32(1u),
            ir.Select(eq(dfmt, u32(AmdGpu::DataFormat::Format32_32)), ir.Imm32(2u),
            ir.Select(eq(dfmt, u32(AmdGpu::DataFormat::Format32_32_32)), ir.Imm32(3u),
            ir.Select(eq(dfmt, u32(AmdGpu::DataFormat::Format32_32_32_32)), ir.Imm32(4u), ir.Imm32(0u)))))};
        int_format = ir.LogicalOr(eq(nfmt, u32(AmdGpu::NumberFormat::Uint)), eq(nfmt, u32(AmdGpu::NumberFormat::Sint)));
        const IR::U1 fmt_ok = ir.LogicalAnd(ir.INotEqual(components, ir.Imm32(0u)),
                                            ir.LogicalOr(int_format, eq(nfmt, u32(AmdGpu::NumberFormat::Float))));
        for (u32 i = 0; i < 4; ++i) {
            dst_sel[i] = field(dw3, 3 * i, 3);
        }
        IR::U1 bad = ir.LogicalNot(fmt_ok);
        if (is_store) {
            // stores move the components as they are: dst_sel must be the identity for them
            for (u32 c = 0; c < 4; ++c) {
                const IR::U1 stored = ir.ILessThan(ir.Imm32(c), components, false);
                bad = ir.LogicalOr(bad, ir.LogicalAnd(stored, ir.INotEqual(dst_sel[c], ir.Imm32(4u + c))));
            }
        }
        ir.GuestReportStatus(ir.LogicalAnd(reaches, bad), G::StatusFormat);
        usable = ir.LogicalAnd(usable, ir.LogicalNot(bad));
    } else if (inst_typed) {
        components = ir.Imm32(inst_components);
        const auto nfmt = flags.inst_num_fmt.Value();
        int_format = ir.Imm1(nfmt == AmdGpu::NumberFormat::Uint || nfmt == AmdGpu::NumberFormat::Sint);
    }

    // dword c of the access: its guest address and whether it is accessed
    const auto dword_addr = [&](u32 c) {
        const IR::U64 byte = c == 0 ? offset : IR::U64{ir.IAdd(offset, ir.Imm64(u64(4 * c)))};
        const IR::U1 enable = ir.LogicalAnd(ir.LogicalAnd(usable, in_range(byte)),
                                            ir.ILessThan(ir.Imm32(c), components, false));
        return std::pair{IR::U64{ir.IAdd(base, byte)}, enable};
    };

    info.uses_guest_memory = true;
    if (is_store) {
        const IR::Value data = inst.Arg(2);
        for (u32 c = 0; c < num_dwords; ++c) {
            IR::Value v = num_dwords == 1 ? data : ir.CompositeExtract(data, c);
            const IR::U32 value = (f32_data || is_format) ? ir.BitCast<IR::U32>(IR::F32{v}) : IR::U32{v};
            const auto [addr, enable] = dword_addr(c);
            ir.StoreGuestU32(addr, enable, value);
        }
        inst.Invalidate();
        return;
    }
    std::array<IR::U32, 4> loaded{};
    for (u32 c = 0; c < num_dwords; ++c) {
        const auto [addr, enable] = dword_addr(c);
        loaded[c] = ir.LoadGuestU32(addr, enable);
    }
    IR::Value result;
    if (is_format) {
        std::array<IR::F32, 4> out;
        const IR::U32 one = IR::U32{ir.Select(int_format, ir.Imm32(1u), ir.Imm32(0x3F800000u))};
        for (u32 i = 0; i < 4; ++i) {
            IR::U32 v = loaded[i];
            if (!inst_typed) {
                // dst_sel: 0 zero, 1 one, 4..7 component x..w
                const IR::U32& sel = dst_sel[i];
                v = ir.Imm32(0u);
                v = IR::U32{ir.Select(ir.IEqual(sel, ir.Imm32(1u)), one, v)};
                for (u32 c = 0; c < 4; ++c) {
                    v = IR::U32{ir.Select(ir.IEqual(sel, ir.Imm32(4u + c)), loaded[c], v)};
                }
            }
            out[i] = ir.BitCast<IR::F32>(v);
        }
        result = ir.CompositeConstruct(out[0], out[1], out[2], out[3]);
    } else if (num_dwords == 1) {
        result = f32_data ? IR::Value{ir.BitCast<IR::F32>(loaded[0])} : IR::Value{loaded[0]};
    } else {
        boost::container::static_vector<IR::Value, 4> parts;
        for (u32 c = 0; c < num_dwords; ++c) {
            parts.push_back(f32_data ? IR::Value{ir.BitCast<IR::F32>(loaded[c])} : IR::Value{loaded[c]});
        }
        result = ir.CompositeConstruct(parts);
    }
    inst.ReplaceUsesWithAndRemove(result);
}

void PatchBufferSharp(const ResourceDiscovery& resource, Info& info, Descriptors& descriptors,
                      const Profile& profile) {
    IR::Inst& inst = *resource.user;

    const u32 buffer_binding = descriptors.Add(BufferResource{
        .sharp_fetch = ConstructSharpFetch<AmdGpu::Buffer>(resource.sharps[0]),
        .used_types = BufferDataType(inst, profile),
        .buffer_type = BufferType::Guest,
        .is_written = IsBufferStore(inst),
        .is_read = !IsBufferStore(inst),
        .is_formatted = inst.GetOpcode() == IR::Opcode::LoadBufferFormatF32 ||
                        inst.GetOpcode() == IR::Opcode::StoreBufferFormatF32,
        .post_op = resource.sharps[0].post_op,
        .post_op_dw1_mask = resource.sharps[0].post_op_data.dw1_mask,
        .post_op_dw2_shift = resource.sharps[0].post_op_data.dw2_shift,
    });

    // Replace handle with binding index in buffer resource list.
    IR::IREmitter ir{*inst.GetParent(), IR::Block::InstructionList::s_iterator_to(inst)};
    inst.SetArg(0, ir.Imm32(buffer_binding));
}

// PS4Recomp: the image type that lays out the instruction's address VGPRs. It is the view type,
// except for an image read as 2D of height 1 (Image::Is1DAs2D): its instructions still carry 1D
// addresses (x [, slice]), which the patching widens to the 2D view's (x, y [, slice]).
AmdGpu::ImageType AddressType(const AmdGpu::Image& image, bool is_array) {
    if (image.Is1DArrayAs2D()) {
        return AmdGpu::ImageType::Color2D;
    }
    if (image.Is1DAs2D()) {
        return image.GetType() == AmdGpu::ImageType::Color1DArray && is_array
                   ? AmdGpu::ImageType::Color1DArray
                   : AmdGpu::ImageType::Color1D;
    }
    return image.GetViewType(is_array);
}

// PS4Recomp: a read through a T# the shader loads at run time (Invalid fetch) is deferred
// (returns false, nothing patched) when `defer_dynamic` is set: LowerDynamicImageTable gets it
// once every buffer has its binding.
bool PatchImageSharp(const ResourceDiscovery& resource, Info& info, Descriptors& descriptors,
                     const Profile& profile, bool defer_dynamic = false) {
    IR::Inst& inst = *resource.user;
    if (defer_dynamic && !IsImageAtomicInstruction(inst) && inst.GetOpcode() != IR::Opcode::ImageWrite &&
        ConstructSharpFetch<AmdGpu::Image>(resource.sharps[0]).summary ==
            SharpFetch<AmdGpu::Image>::Summary::Invalid) {
        return false;
    }

    // Read image sharp.
    const auto inst_info = inst.Flags<IR::TextureInstInfo>();
    const bool is_atomic = IsImageAtomicInstruction(inst);
    const bool is_written = inst.GetOpcode() == IR::Opcode::ImageWrite || is_atomic;
    // ImageRead with !is_written gets emitted as OpImageFetch with LOD operand, doesn't
    // need fallback (TODO is this 100% true?)
    const bool needs_mip_storage_fallback =
        inst_info.has_lod && is_written && !profile.supports_image_load_store_lod;
    ImageResource image_res = {
        .sharp_fetch = ConstructSharpFetch<AmdGpu::Image>(resource.sharps[0]),
        .is_depth = bool(inst_info.is_depth),
        .is_atomic = is_atomic,
        .is_array = bool(inst_info.is_array),
        .is_written = is_written,
        .is_r128 = bool(inst_info.is_r128),
        .post_op = resource.sharps[0].post_op,
    };

    if (image_res.sharp_fetch.summary == SharpFetch<AmdGpu::Image>::Summary::Invalid) {
        // PS4Recomp: a T# the shader loads at run time has no binding. A write or atomic through
        // it would be dropped: the translation fails. A read of a T# loaded with s_buffer_load
        // through a V# the SRT walker cannot follow (or one loaded at run time) gets the null
        // image (reads 0), as before:
        // logged here and counted (Info::null_image_reads, logged by the renderer per shader).
        // Any other source fails the translation.
        const IR::Inst* handle = inst.Arg(0).Inst();
        bool from_buffer_loads = true;
        u32 k = 0;
        for (u32 part = 0; part < 2 && from_buffer_loads; ++part) {
            const IR::Inst* dwords = handle->Arg(part).TryInst();
            if (!dwords) {
                continue;
            }
            for (size_t i = 0; i < dwords->NumArgs(); ++i, ++k) {
                if (k < resource.sharps[0].num_dwords && IsFlattenedSharpDword(resource.sharps[0].dwords[k])) {
                    continue;
                }
                // s_buffer_load through a V# the walker cannot follow, kept as a buffer read or
                // lowered to guest memory loads (a V# loaded at run time)
                const IR::Value v = dwords->Arg(i);
                const IR::Inst* v_inst = v.TryInst();
                while (v_inst && v_inst->GetOpcode() != IR::Opcode::ReadConstBuffer &&
                       v_inst->GetOpcode() != IR::Opcode::LoadGuestU32) {
                    if (v_inst->GetOpcode() == IR::Opcode::BitwiseAnd32 ||
                        v_inst->GetOpcode() == IR::Opcode::BitwiseOr32 ||
                        v_inst->GetOpcode() == IR::Opcode::ShiftLeftLogical32 ||
                        v_inst->GetOpcode() == IR::Opcode::ShiftRightLogical32) {
                        if (auto* a0 = v_inst->Arg(0).TryInst()) {
                            v_inst = a0;
                            continue;
                        } else if (v_inst->NumArgs() > 1 && v_inst->Arg(1).TryInst()) {
                            v_inst = v_inst->Arg(1).TryInst();
                            continue;
                        }
                    }
                    break;
                }
                if (v.IsImmediate() || !v_inst || (v_inst->GetOpcode() != IR::Opcode::ReadConstBuffer &&
                                                   v_inst->GetOpcode() != IR::Opcode::LoadGuestU32)) {
                    from_buffer_loads = false;
                    break;
                }
            }
        }
        if (is_written) {
            UNREACHABLE_MSG("{} at pc {:#x}: image store or atomic through a T# loaded at run time is not implemented ({})",
                            IR::NameOf(inst.GetOpcode()), u32(inst_info.pc.Value()),
                            DescribeUnflattened(resource.sharps[0]));
        }
        LOG_ERROR(Render_Recompiler,
                  "{} at pc {:#x}: image read through a T# loaded at run time reads the null image ({})",
                  IR::NameOf(inst.GetOpcode()), u32(inst_info.pc.Value()), DescribeUnflattened(resource.sharps[0]));
        info.null_image_reads++;
    }
    auto image = image_res.GetSharp(info);
    ASSERT(image.GetType() != AmdGpu::ImageType::Invalid);

    if (needs_mip_storage_fallback) {
        // If the mip level to IMAGE_(LOAD/STORE)_MIP is a constant, set up ImageResource
        // so that we will only bind a single level.
        // If index is dynamic, we will bind levels as an array
        const auto view_type = AddressType(image, image_res.is_array);

        IR::Inst* body = inst.Arg(1).Inst();
        const auto lod_arg = [&] -> IR::Value {
            switch (view_type) {
            case AmdGpu::ImageType::Color1D: // x, [lod]
                return body->Arg(1);
            case AmdGpu::ImageType::Color1DArray: // x, slice, [lod]
            case AmdGpu::ImageType::Color2D:      // x, y, [lod]
                return body->Arg(2);
            case AmdGpu::ImageType::Color2DArray: // x, y, slice, [lod]
            case AmdGpu::ImageType::Cube:         // x, y, face, [lod]
            case AmdGpu::ImageType::Color3D:      // x, y, z, [lod]
                return body->Arg(3);
            case AmdGpu::ImageType::Color2DMsaa:
            case AmdGpu::ImageType::Color2DMsaaArray:
            default:
                UNREACHABLE_MSG("Invalid image type {}", view_type);
            }
        }();

        if (lod_arg.IsImmediate()) {
            image_res.mip_fallback_mode = MipStorageFallbackMode::ConstantIndex;
            image_res.constant_mip_index = lod_arg.U32();
        } else {
            image_res.mip_fallback_mode = MipStorageFallbackMode::DynamicIndex;
        }
    }

    // Patch image instruction if image is FMask.
    if (AmdGpu::IsFmask(image.GetDataFmt())) {
        ASSERT_MSG(!is_written, "FMask storage instructions are not supported");

        IR::IREmitter ir{*inst.GetParent(), IR::Block::InstructionList::s_iterator_to(inst)};
        switch (inst.GetOpcode()) {
        case IR::Opcode::ImageRead:
        case IR::Opcode::ImageSampleRaw: {
            IR::F32 fmaskx = ir.BitCast<IR::F32>(ir.Imm32(0x76543210));
            IR::F32 fmasky = ir.BitCast<IR::F32>(ir.Imm32(0xfedcba98));
            inst.ReplaceUsesWith(ir.CompositeConstruct(fmaskx, fmasky));
            return true;
        }
        case IR::Opcode::ImageQueryLod:
            inst.ReplaceUsesWith(ir.Imm32(1));
            return true;
        case IR::Opcode::ImageQueryDimensions: {
            IR::Value dims = ir.CompositeConstruct(ir.Imm32(static_cast<u32>(image.width)),  // x
                                                   ir.Imm32(static_cast<u32>(image.height)), // y
                                                   ir.Imm32(1), ir.Imm32(1)); // depth, mip
            inst.ReplaceUsesWith(dims);

            // Track FMask resource to do specialization.
            descriptors.Add(FMaskResource{
                .sharp_idx = SharpLocationFromSource(resource.sharps[0].dwords[0].Inst()),
            });
            return true;
        }
        default:
            UNREACHABLE_MSG("Can't patch fmask instruction {}", inst.GetOpcode());
        }
    }

    u32 image_binding = descriptors.Add(image_res);

    IR::IREmitter ir{*inst.GetParent(), IR::Block::InstructionList::s_iterator_to(inst)};

    if (inst.GetOpcode() == IR::Opcode::ImageSampleRaw) {
        auto& lod_prod = resource.sharps[1].post_op_data.lod_prod;
        const u32 sampler_binding = descriptors.Add(SamplerResource{
            .sharp_fetch = ConstructSharpFetch<AmdGpu::Sampler>(resource.sharps[1]),
            .post_op = resource.sharps[1].post_op,
            .post_op_tsharp_dw3_off =
                lod_prod.IsEmpty() ? UNKNOWN_LOCATION : SharpLocationFromSource(lod_prod.Inst()),
            .is_depth = bool(inst_info.is_depth), // true for the _C (compare) opcodes
        });
        inst.SetArg(0, ir.Imm32(image_binding | sampler_binding << 16));
    } else {
        inst.SetArg(0, ir.Imm32(image_binding));
    }
    return true;
}

// PS4Recomp: value = mul * leaf + add (mod 2^32) for one value `leaf` only the shader knows
// (leaf == nullptr: the constant add).
struct AffineU32 {
    const IR::Inst* leaf{};
    u32 mul{};
    u32 add{};
};

static std::optional<AffineU32> EvalAffine(const IR::Value& v, u32 depth = 0) {
    if (v.IsImmediate()) {
        if (v.Type() != IR::Type::U32) {
            return std::nullopt;
        }
        return AffineU32{nullptr, 0, v.U32()};
    }
    const IR::Inst* inst = v.Inst();
    const auto as_leaf = AffineU32{inst, 1, 0};
    if (depth >= 16) {
        return as_leaf;
    }
    const auto combine = [](AffineU32 a, AffineU32 b, bool sub) -> std::optional<AffineU32> {
        if (a.leaf && b.leaf && a.leaf != b.leaf) {
            return std::nullopt;
        }
        return AffineU32{a.leaf ? a.leaf : b.leaf, sub ? a.mul - b.mul : a.mul + b.mul,
                         sub ? a.add - b.add : a.add + b.add};
    };
    switch (inst->GetOpcode()) {
    case IR::Opcode::IAdd32:
    case IR::Opcode::ISub32: {
        const auto a = EvalAffine(inst->Arg(0), depth + 1);
        const auto b = EvalAffine(inst->Arg(1), depth + 1);
        if (!a || !b) {
            return as_leaf;
        }
        const auto r = combine(*a, *b, inst->GetOpcode() == IR::Opcode::ISub32);
        return r ? r : std::optional<AffineU32>{as_leaf};
    }
    case IR::Opcode::IMul32: {
        const auto a = EvalAffine(inst->Arg(0), depth + 1);
        const auto b = EvalAffine(inst->Arg(1), depth + 1);
        if (a && b && !b->leaf) {
            return AffineU32{a->leaf, a->mul * b->add, a->add * b->add};
        }
        if (a && b && !a->leaf) {
            return AffineU32{b->leaf, b->mul * a->add, b->add * a->add};
        }
        return as_leaf;
    }
    case IR::Opcode::ShiftLeftLogical32: {
        const auto a = EvalAffine(inst->Arg(0), depth + 1);
        if (a && inst->Arg(1).IsImmediate() && inst->Arg(1).U32() < 32) {
            const u32 n = inst->Arg(1).U32();
            return AffineU32{a->leaf, a->mul << n, a->add << n};
        }
        return as_leaf;
    }
    case IR::Opcode::ShiftRightLogical32: {
        // (mul * leaf + add) >> n == (mul >> n) * leaf + (add >> n) only when mul and add are
        // multiples of 2^n and the sum does not wrap: the T# offsets of a table are dword
        // offsets of byte offsets (byte offset >> 2) far below 2^32. A multiplier of 2^31 or more
        // is a negative one (first - s * index): the sum wraps for every index past 0
        const auto a = EvalAffine(inst->Arg(0), depth + 1);
        if (a && inst->Arg(1).IsImmediate() && inst->Arg(1).U32() < 32) {
            const u32 n = inst->Arg(1).U32();
            const u32 m = (1u << n) - 1;
            if ((a->mul & m) == 0 && (a->add & m) == 0 && a->mul < 0x80000000u) {
                return AffineU32{a->leaf, a->mul >> n, a->add >> n};
            }
        }
        return as_leaf;
    }
    default:
        return as_leaf;
    }
}

// The flattened V# (or SRT pointer) an SRT program reads a guest buffer through, as
// CopyBufferDwords takes it: V# at flat[vs] (SingleLoad), or the buffer of reads through an SRT
// pointer at an offset only the shader knows (LowerDynamicReadConst: dwords 0-1 the pointer,
// size_imm bytes).
struct TableBufferSource {
    SharpLocation vs{};
    u32 size_imm{};
};

static std::optional<TableBufferSource> BufferSource(const Info& info, u32 buffer) {
    if (buffer >= info.buffers.size()) {
        return std::nullopt;
    }
    const BufferResource& b = info.buffers[buffer];
    if (b.buffer_type != BufferType::Guest || b.post_op != SharpFetchPostOp::None) {
        return std::nullopt;
    }
    const auto& f = b.sharp_fetch;
    if (f.summary == SharpFetch<AmdGpu::Buffer>::Summary::SingleLoad) {
        return TableBufferSource{f.offsets[0], 0};
    }
    if (f.summary == SharpFetch<AmdGpu::Buffer>::Summary::MultiLoad && f.load_mask == 0b0011 &&
        f.offsets[1] == f.offsets[0] + 1 && f.immediates[2] != 0) {
        return TableBufferSource{f.offsets[0], f.immediates[2]};
    }
    return std::nullopt;
}

// A T# whose dword i the shader reads at dword offset first + i + stride * L of buffer
// `buffer` (s_buffer_load / s_load through a flattened V# or SRT pointer), L a value only the
// shader knows.
struct TableSite {
    u32 buffer{};
    u32 first{};
    u32 stride{};
    u32 num_dwords{};
    const IR::Inst* leaf{};
    IR::Value offset0; // the dword offset of T# dword 0 as the shader computes it
};

static std::optional<TableSite> MatchTableSite(const SharpReference& tsharp) {
    if (tsharp.num_dwords != 4 && tsharp.num_dwords != 8) {
        return std::nullopt;
    }
    TableSite site{};
    site.num_dwords = tsharp.num_dwords;
    for (u32 i = 0; i < tsharp.num_dwords; ++i) {
        const IR::Inst* rd = tsharp.dwords[i].TryInst();
        while (rd && rd->GetOpcode() != IR::Opcode::ReadConstBuffer) {
            if (rd->GetOpcode() == IR::Opcode::BitwiseAnd32 ||
                rd->GetOpcode() == IR::Opcode::BitwiseOr32 ||
                rd->GetOpcode() == IR::Opcode::ShiftLeftLogical32 ||
                rd->GetOpcode() == IR::Opcode::ShiftRightLogical32) {
                if (auto* a0 = rd->Arg(0).TryInst()) {
                    rd = a0;
                    continue;
                } else if (rd->NumArgs() > 1 && rd->Arg(1).TryInst()) {
                    rd = rd->Arg(1).TryInst();
                    continue;
                }
            }
            break;
        }
        if (!rd || rd->GetOpcode() != IR::Opcode::ReadConstBuffer || !rd->Arg(0).IsImmediate()) {
            return std::nullopt;
        }
        const auto a = EvalAffine(rd->Arg(1));
        // a multiplier of 2^31 or more is a negative stride (first - s * index) mod 2^32: no
        // table form (the bound and the entry offsets assume a growing index)
        if (!a || !a->leaf || a->mul == 0 || a->mul >= 0x80000000u) {
            return std::nullopt;
        }
        if (i == 0) {
            site.buffer = rd->Arg(0).U32();
            site.leaf = a->leaf;
            site.stride = a->mul;
            site.first = a->add;
            site.offset0 = rd->Arg(1);
        } else if (rd->Arg(0).U32() != site.buffer || a->leaf != site.leaf ||
                   a->mul != site.stride || a->add != site.first + i) {
            return std::nullopt;
        }
    }
    return site;
}

// A flattened scalar: its flatbuf dword, or nullopt.
static std::optional<SharpLocation> FlattenedDword(const IR::Value& v) {
    const IR::Inst* inst = v.TryInst();
    if (!inst) {
        return std::nullopt;
    }
    switch (inst->GetOpcode()) {
    case IR::Opcode::GetUserData:
        return static_cast<SharpLocation>(inst->Arg(0).ScalarReg());
    case IR::Opcode::ReadConst:
        if (const u16 off = inst->Flags<u16>(); off != 0) {
            return off;
        }
        return std::nullopt;
    case IR::Opcode::ReadConstBuffer: {
        const auto f = inst->Flags<IR::BufferInstInfo>();
        if (f.sharp_source != 0 && f.flatbuf_off_dw != 0) {
            return static_cast<SharpLocation>(f.flatbuf_off_dw.Value());
        }
        return std::nullopt;
    }
    default:
        return std::nullopt;
    }
}

// A four-dword V# whose dwords are already available contiguously in the flattened user data.
static std::optional<SharpLocation> FlattenedVSharp(const IR::Value& v) {
    const IR::Inst* inst = v.TryInst();
    if (!inst || inst->GetOpcode() != IR::Opcode::CompositeConstructU32x4 || inst->NumArgs() != 4) {
        return std::nullopt;
    }
    const auto base = FlattenedDword(inst->Arg(0));
    if (!base) {
        return std::nullopt;
    }
    for (u32 i = 1; i < 4; ++i) {
        const auto dword = FlattenedDword(inst->Arg(i));
        if (!dword || *dword != *base + i) {
            return std::nullopt;
        }
    }
    return base;
}

struct ScalarIndexSource {
    SharpLocation vs{};
    u32 size_imm{};
    u32 byte_off{};
    u32 byte_stride{};
    u32 binding = ~0u;
};

// Only accept a wave-read of a scalar-loaded float. Arg(1) of ReadLane is a lane selector, never
// the descriptor-array index; the value is traced through Arg(0) instead.
static std::optional<ScalarIndexSource> MatchScalarFloatIndex(const IR::Inst* leaf,
                                                              const Info& info) {
    if (!leaf || (leaf->GetOpcode() != IR::Opcode::ReadLane &&
                  leaf->GetOpcode() != IR::Opcode::ReadFirstLane)) {
        return std::nullopt;
    }
    const IR::Inst* convert = leaf->Arg(0).TryInst();
    if (!convert || convert->GetOpcode() != IR::Opcode::ConvertU32F32) {
        return std::nullopt;
    }
    const IR::Inst* bits = convert->Arg(0).TryInst();
    if (bits && bits->GetOpcode() == IR::Opcode::BitCastF32U32) {
        bits = bits->Arg(0).TryInst();
    }
    if (!bits || bits->GetOpcode() != IR::Opcode::ReadConstBuffer) {
        return std::nullopt;
    }
    std::optional<TableBufferSource> source;
    u32 binding = ~0u;
    if (bits->Arg(0).IsImmediate()) {
        // Buffer resources are patched before dynamic image tables are lowered. Recover the
        // flattened V# from that binding instead of expecting the original CompositeConstruct.
        binding = bits->Arg(0).U32();
        source = BufferSource(info, binding);
    } else if (const auto vs = FlattenedVSharp(bits->Arg(0))) {
        source = TableBufferSource{*vs, 0};
    }
    if (!source) {
        return std::nullopt;
    }
    if (bits->Arg(1).IsImmediate()) {
        if (bits->Arg(1).U32() > ~0u / 4) {
            return std::nullopt;
        }
        return ScalarIndexSource{source->vs, source->size_imm, bits->Arg(1).U32() * 4, 0,
                                 binding};
    }

    // Match dword offsets of the form ((index * byte_stride + byte_base) >> 2) + field.
    // For a power-of-two stride, every in-bounds scalar source at the resulting residue is
    // reachable under the shader's 32-bit arithmetic, so the SRT scan can conservatively collect
    // all candidate indices without trying to evaluate the lane/LDS expression on the host.
    const IR::Inst* offset_add = bits->Arg(1).TryInst();
    if (!offset_add || offset_add->GetOpcode() != IR::Opcode::IAdd32) {
        return std::nullopt;
    }
    const IR::Inst* shift = nullptr;
    u32 field = 0;
    for (u32 i = 0; i < 2; ++i) {
        const IR::Inst* candidate = offset_add->Arg(i).TryInst();
        const IR::Value& other = offset_add->Arg(1 - i);
        if (candidate && candidate->GetOpcode() == IR::Opcode::ShiftRightLogical32 &&
            candidate->Arg(1).IsImmediate() && candidate->Arg(1).U32() == 2 &&
            other.IsImmediate()) {
            shift = candidate;
            field = other.U32();
            break;
        }
    }
    if (!shift) {
        return std::nullopt;
    }
    const IR::Inst* byte_add = shift->Arg(0).TryInst();
    if (!byte_add || byte_add->GetOpcode() != IR::Opcode::IAdd32) {
        return std::nullopt;
    }
    const IR::Inst* multiply = nullptr;
    IR::Value base{};
    for (u32 i = 0; i < 2; ++i) {
        const IR::Inst* candidate = byte_add->Arg(i).TryInst();
        if (candidate && candidate->GetOpcode() == IR::Opcode::IMul32 &&
            byte_add->Arg(1 - i).IsImmediate()) {
            multiply = candidate;
            base = byte_add->Arg(1 - i);
            break;
        }
    }
    if (!multiply || !base.IsImmediate() || (base.U32() & 3u) != 0) {
        return std::nullopt;
    }
    u32 byte_stride = 0;
    for (u32 i = 0; i < 2; ++i) {
        if (multiply->Arg(i).IsImmediate() && !multiply->Arg(1 - i).IsImmediate()) {
            byte_stride = multiply->Arg(i).U32();
            break;
        }
    }
    if (byte_stride < 4 || !std::has_single_bit(byte_stride)) {
        return std::nullopt;
    }
    const u32 stride_dw = byte_stride / 4;
    if (field >= stride_dw) {
        return std::nullopt;
    }
    const u32 first_dw = ((base.U32() / 4) & (stride_dw - 1)) + field;
    if (first_dw > ~0u / 4) {
        return std::nullopt;
    }
    return ScalarIndexSource{source->vs, source->size_imm, first_dw * 4, byte_stride,
                             binding};
}

// A wave-selected index loaded as raw bits through a formatted 32-bit buffer. Only accept an
// aligned, unswizzled power-of-two stride: every in-bounds address the 32-bit index arithmetic
// can produce then lies in the scanned residue, including after wraparound.
static std::optional<ScalarIndexSource> MatchFormattedRawIndex(const IR::Inst* leaf,
                                                               const Info& info) {
    if (!leaf || (leaf->GetOpcode() != IR::Opcode::ReadLane &&
                  leaf->GetOpcode() != IR::Opcode::ReadFirstLane) || info.uses_guest_memory) {
        return std::nullopt;
    }
    if (std::any_of(info.buffers.begin(), info.buffers.end(),
                    [](const auto& buffer) { return buffer.is_written; })) return std::nullopt;
    const IR::Inst* bits = leaf->Arg(0).TryInst();
    if (!bits || bits->GetOpcode() != IR::Opcode::BitCastU32F32) return std::nullopt;
    const IR::Inst* extract = bits->Arg(0).TryInst();
    if (!extract || extract->GetOpcode() != IR::Opcode::CompositeExtractF32x4 ||
        !extract->Arg(1).IsImmediate() || extract->Arg(1).U32() != 0) return std::nullopt;
    const IR::Inst* load = extract->Arg(0).TryInst();
    if (!load || load->GetOpcode() != IR::Opcode::LoadBufferFormatF32 ||
        !load->Arg(0).IsImmediate()) return std::nullopt;
    const u32 binding = load->Arg(0).U32();
    const auto source = BufferSource(info, binding);
    if (!source || info.buffers[binding].is_written) return std::nullopt;
    const auto flags = load->Flags<IR::BufferInstInfo>();
    if (!flags.index_enable || flags.voffset_enable || flags.addr64) return std::nullopt;
    const IR::Inst* address = load->Arg(1).TryInst();
    if (!address || address->GetOpcode() != IR::Opcode::CompositeConstructU32x3 ||
        !address->Arg(2).IsImmediate()) return std::nullopt;
    const AmdGpu::Buffer sharp = info.buffers[binding].GetSharp(info);
    const u32 stride = sharp.GetStride();
    if (sharp.swizzle_enable || (sharp.base_address & 3u) != 0 || stride < 4 ||
        !std::has_single_bit(stride)) return std::nullopt;
    const bool typed = flags.inst_data_fmt != AmdGpu::DataFormat::FormatInvalid;
    const auto format = typed ? AmdGpu::RemapDataFormat(flags.inst_data_fmt.Value())
                              : sharp.GetDataFmt();
    const auto number = typed ? AmdGpu::RemapNumberFormat(flags.inst_num_fmt.Value(), format)
                              : sharp.GetNumberFmt();
    const auto conversion = typed ? AmdGpu::MapNumberConversion(flags.inst_num_fmt.Value(), format)
                                  : sharp.GetNumberConversion();
    if ((format != AmdGpu::DataFormat::Format32 && format != AmdGpu::DataFormat::Format32_32 &&
         format != AmdGpu::DataFormat::Format32_32_32 &&
         format != AmdGpu::DataFormat::Format32_32_32_32) ||
        (number != AmdGpu::NumberFormat::Float && number != AmdGpu::NumberFormat::Uint &&
         number != AmdGpu::NumberFormat::Sint) || conversion != AmdGpu::NumberConversion::None ||
        (!typed && sharp.DstSelect().r != AmdGpu::CompSwizzle::Red)) return std::nullopt;
    const u32 offset = address->Arg(2).U32() + u32(flags.inst_offset.Value());
    if ((offset & 3u) != 0) return std::nullopt;
    return ScalarIndexSource{source->vs, source->size_imm, offset & (stride - 1), stride, binding};
}

static const IR::Inst* StripConditionRef(const IR::Value& v) {
    const IR::Inst* inst = v.TryInst();
    while (inst && inst->GetOpcode() == IR::Opcode::ConditionRef) {
        inst = inst->Arg(0).TryInst();
    }
    return inst;
}

// The loop bound of a counter k = Phi(0, k + 1): the block feeding k + 1 back ends in a branch
// on a compare of k + 1 with a flattened N that takes the back edge while k + 1 < N (signed or
// unsigned) or k + 1 != N. Uncharted 4's T# tables indexed by a loop counter: a do-while over
// N entries, N loaded from the SRT.
static std::optional<ImageTableBound> MatchLoopCounter(const IR::Inst* phi) {
    if (phi->GetOpcode() != IR::Opcode::Phi) {
        return std::nullopt;
    }
    const IR::Inst* inc = nullptr;
    const IR::Block* latch = nullptr;
    bool init = false;
    for (size_t i = 0; i < phi->NumArgs(); ++i) {
        const IR::Value v = phi->Arg(i);
        if (v.IsImmediate()) {
            if (v.Type() != IR::Type::U32 || v.U32() != 0 || init) {
                return std::nullopt;
            }
            init = true;
            continue;
        }
        const IR::Inst* a = v.Inst();
        const bool is_inc = a->GetOpcode() == IR::Opcode::IAdd32 &&
                            ((a->Arg(0).TryInst() == phi && a->Arg(1).IsImmediate() &&
                              a->Arg(1).U32() == 1) ||
                             (a->Arg(1).TryInst() == phi && a->Arg(0).IsImmediate() &&
                              a->Arg(0).U32() == 1));
        if (!is_inc || (inc && inc != a) || (latch && latch != phi->PhiBlock(i))) {
            return std::nullopt;
        }
        inc = a;
        latch = phi->PhiBlock(i);
    }
    if (!init || !inc || !latch || latch->imm_successors.size() != 2) {
        return std::nullopt;
    }
    const IR::Block* header = phi->GetParent();
    const IR::Inst* cond = StripConditionRef(latch->branch_cond);
    bool back_when_true = true;
    while (cond && cond->GetOpcode() == IR::Opcode::LogicalNot) {
        back_when_true = !back_when_true;
        cond = StripConditionRef(cond->Arg(0));
    }
    if (!cond || cond->NumArgs() != 2) {
        return std::nullopt;
    }
    // the compare as "continue while": (opcode, counter operand, whether it means continue)
    const IR::Value lhs = cond->Arg(0), rhs = cond->Arg(1);
    const bool lhs_inc = lhs.TryInst() == inc, rhs_inc = rhs.TryInst() == inc;
    if (lhs_inc == rhs_inc) {
        return std::nullopt;
    }
    const IR::Value n = lhs_inc ? rhs : lhs;
    std::optional<LoopCompare> compare;
    bool continue_when_true = true;
    switch (cond->GetOpcode()) {
    case IR::Opcode::ULessThan32: // inc < N, or N < inc (exit when true... not a count)
        if (lhs_inc) compare = LoopCompare::ULess;
        break;
    case IR::Opcode::SLessThan32:
        if (lhs_inc) compare = LoopCompare::SLess;
        break;
    case IR::Opcode::UGreaterThan32: // N > inc
        if (rhs_inc) compare = LoopCompare::ULess;
        break;
    case IR::Opcode::SGreaterThan32:
        if (rhs_inc) compare = LoopCompare::SLess;
        break;
    case IR::Opcode::UGreaterThanEqual32: // inc >= N: exit
        if (lhs_inc) compare = LoopCompare::ULess, continue_when_true = false;
        break;
    case IR::Opcode::SGreaterThanEqual32:
        if (lhs_inc) compare = LoopCompare::SLess, continue_when_true = false;
        break;
    case IR::Opcode::ULessThanEqual32: // N <= inc: exit
        if (rhs_inc) compare = LoopCompare::ULess, continue_when_true = false;
        break;
    case IR::Opcode::SLessThanEqual32:
        if (rhs_inc) compare = LoopCompare::SLess, continue_when_true = false;
        break;
    case IR::Opcode::INotEqual32:
        compare = LoopCompare::NotEqual;
        break;
    case IR::Opcode::IEqual32:
        compare = LoopCompare::NotEqual, continue_when_true = false;
        break;
    default:
        break;
    }
    if (!compare) {
        return std::nullopt;
    }
    // imm_successors[0] is the block taken when the condition holds
    const bool back_on_true = continue_when_true == back_when_true;
    if (latch->imm_successors[back_on_true ? 0 : 1] != header ||
        latch->imm_successors[back_on_true ? 1 : 0] == header) {
        return std::nullopt;
    }
    const auto n_dw = FlattenedDword(n);
    if (!n_dw) {
        return std::nullopt;
    }
    ImageTableBound bound{};
    bound.kind = ImageTableKind::Loop;
    bound.count_dw = *n_dw;
    bound.compare = *compare;
    return bound;
}

// Bounded by FindILsb32 (bit scan): the index is a bit position, bounded by an immediate mask,
// a mask from flattened user data, or all 32 possible bit positions.
static std::optional<ImageTableBound> MatchBitScanBound(const IR::Inst* leaf) {
    if (!leaf) {
        return std::nullopt;
    }
    while (leaf && (leaf->GetOpcode() == IR::Opcode::BitCastU32F32 ||
                    leaf->GetOpcode() == IR::Opcode::BitCastF32U32)) {
        leaf = leaf->Arg(0).TryInst();
    }
    if (leaf->GetOpcode() != IR::Opcode::FindILsb32) {
        return std::nullopt;
    }
    ImageTableBound bound{};
    bound.kind = ImageTableKind::BitScan;
    bound.count_dw = UNKNOWN_LOCATION;
    bound.size_imm = 32;

    const IR::Value arg = leaf->Arg(0);
    // Immediate bitmask: e.g. BitwiseAnd32(x, imm)
    if (const IR::Inst* inst = arg.TryInst()) {
        if (inst->GetOpcode() == IR::Opcode::BitwiseAnd32) {
            u32 imm_mask = 0;
            if (inst->Arg(0).IsImmediate()) {
                imm_mask = inst->Arg(0).U32();
            } else if (inst->Arg(1).IsImmediate()) {
                imm_mask = inst->Arg(1).U32();
            }
            if (imm_mask != 0) {
                const u32 max_bit = 31 - std::countl_zero(imm_mask);
                bound.size_imm = max_bit + 1;
            }
        }
    }
    // Dynamic bitmask in flattened user data (e.g. constant buffer)
    if (const auto flat_dw = FlattenedDword(arg)) {
        bound.count_dw = *flat_dw;
    } else if (const IR::Inst* inst = arg.TryInst()) {
        if (inst->GetOpcode() == IR::Opcode::BitwiseAnd32) {
            if (const auto flat_dw = FlattenedDword(inst->Arg(0))) {
                bound.count_dw = *flat_dw;
            } else if (const auto flat_dw2 = FlattenedDword(inst->Arg(1))) {
                bound.count_dw = *flat_dw2;
            }
        }
    }
    return bound;
}

// Known 0/1 bits of a 32-bit IR value (zero bit i = 1 => bit i is provably 0;
// one bit i = 1 => bit i is provably 1).
struct KnownBits {
    u32 zero{};
    u32 one{};
};

static KnownBits EvalKnownBits(const IR::Value& v, u32 depth = 0) {
    if (v.IsImmediate()) {
        if (v.Type() != IR::Type::U32) {
            return {};
        }
        const u32 imm = v.U32();
        return {~imm, imm};
    }
    const IR::Inst* inst = v.Inst();
    if (depth >= 16) {
        return {};
    }
    switch (inst->GetOpcode()) {
    case IR::Opcode::ShiftLeftLogical32: {
        if (!inst->Arg(1).IsImmediate() || inst->Arg(1).U32() >= 32) {
            return {};
        }
        const u32 s = inst->Arg(1).U32();
        if (s == 0) {
            return EvalKnownBits(inst->Arg(0), depth + 1);
        }
        const KnownBits x = EvalKnownBits(inst->Arg(0), depth + 1);
        return {(x.zero << s) | ((1u << s) - 1u), x.one << s};
    }
    case IR::Opcode::ShiftRightLogical32: {
        if (!inst->Arg(1).IsImmediate() || inst->Arg(1).U32() >= 32) {
            return {};
        }
        const u32 s = inst->Arg(1).U32();
        if (s == 0) {
            return EvalKnownBits(inst->Arg(0), depth + 1);
        }
        const KnownBits x = EvalKnownBits(inst->Arg(0), depth + 1);
        return {(x.zero >> s) | (~0u << (32 - s)), x.one >> s};
    }
    case IR::Opcode::BitwiseAnd32: {
        const KnownBits a = EvalKnownBits(inst->Arg(0), depth + 1);
        const KnownBits b = EvalKnownBits(inst->Arg(1), depth + 1);
        return {a.zero | b.zero, a.one & b.one};
    }
    case IR::Opcode::BitwiseOr32: {
        const KnownBits a = EvalKnownBits(inst->Arg(0), depth + 1);
        const KnownBits b = EvalKnownBits(inst->Arg(1), depth + 1);
        return {a.zero & b.zero, a.one | b.one};
    }
    case IR::Opcode::BitwiseXor32: {
        const KnownBits a = EvalKnownBits(inst->Arg(0), depth + 1);
        const KnownBits b = EvalKnownBits(inst->Arg(1), depth + 1);
        return {(a.zero & b.zero) | (a.one & b.one), (a.zero & b.one) | (a.one & b.zero)};
    }
    case IR::Opcode::BitwiseNot32: {
        const KnownBits a = EvalKnownBits(inst->Arg(0), depth + 1);
        return {a.one, a.zero};
    }
    case IR::Opcode::BitFieldUExtract: {
        if (!inst->Arg(1).IsImmediate() || !inst->Arg(2).IsImmediate()) {
            return {};
        }
        const u32 off = inst->Arg(1).U32();
        const u32 cnt = inst->Arg(2).U32();
        if (off >= 32 || cnt == 0) {
            return {~0u, 0u};
        }
        const KnownBits x = EvalKnownBits(inst->Arg(0), depth + 1);
        u32 z = (x.zero >> off) | (off ? (~0u << (32 - off)) : 0u);
        u32 o = x.one >> off;
        if (cnt < 32) {
            const u32 high_mask = ~0u << cnt;
            z |= high_mask;
            o &= ~high_mask;
        }
        return {z, o};
    }
    case IR::Opcode::IAdd32: {
        const KnownBits a = EvalKnownBits(inst->Arg(0), depth + 1);
        const KnownBits b = EvalKnownBits(inst->Arg(1), depth + 1);
        KnownBits out{};
        for (u32 bit = 0; bit < 32; ++bit) {
            const u32 m = 1u << bit;
            if ((a.zero & m) && (b.zero & m)) {
                out.zero |= m;
            } else if (((a.zero & m) && (b.one & m)) || ((a.one & m) && (b.zero & m))) {
                out.one |= m;
            } else if (!((a.zero & m) || (b.zero & m))) {
                // Both inputs could be 1 here, so carry out to bit + 1 is unknown.
                break;
            }
        }
        return out;
    }
    case IR::Opcode::IMul32: {
        const KnownBits a = EvalKnownBits(inst->Arg(0), depth + 1);
        const KnownBits b = EvalKnownBits(inst->Arg(1), depth + 1);
        const u32 tz = std::min<u32>(32, std::countr_one(a.zero) + std::countr_one(b.zero));
        return {tz == 32 ? ~0u : ((1u << tz) - 1u), 0u};
    }
    default:
        return {};
    }
}

static bool IsIAddWithImm(const IR::Value& val, IR::Value& base_out, u32& imm_out) {
    const IR::Inst* inst = val.TryInst();
    if (!inst || inst->GetOpcode() != IR::Opcode::IAdd32) {
        return false;
    }
    if (inst->Arg(1).IsImmediate()) {
        base_out = inst->Arg(0);
        imm_out = inst->Arg(1).U32();
        return true;
    }
    if (inst->Arg(0).IsImmediate()) {
        base_out = inst->Arg(1);
        imm_out = inst->Arg(0).U32();
        return true;
    }
    return false;
}

static bool CanLowerAsTableRuns(const TableSite& site, const SharpReference& tsharp,
                                const Info& info) {
    if (info.uses_guest_memory || site.buffer >= info.buffers.size() ||
        info.buffers[site.buffer].is_written) {
        return false;
    }
    if (site.stride < site.num_dwords || !std::has_single_bit(site.stride)) {
        return false;
    }
    const u32 mask = site.stride - 1;
    const u32 rem = site.first & mask;
    if (rem + site.num_dwords > site.stride) {
        return false;
    }
    IR::Value offset0_base{};
    u32 offset0_imm = 0;
    const bool offset0_is_add = IsIAddWithImm(site.offset0, offset0_base, offset0_imm);
    for (u32 i = 0; i < site.num_dwords; ++i) {
        const IR::Inst* rd = tsharp.dwords[i].TryInst();
        if (!rd || rd->GetOpcode() != IR::Opcode::ReadConstBuffer || !rd->Arg(0).IsImmediate() ||
            rd->Arg(0).U32() != site.buffer) {
            return false;
        }
        if (i == 0) {
            continue;
        }
        const IR::Value off = rd->Arg(1);
        IR::Value off_base{};
        u32 off_imm = 0;
        const bool direct = IsIAddWithImm(off, off_base, off_imm) && off_base == site.offset0 &&
                            off_imm == i;
        const bool same_add = offset0_is_add && IsIAddWithImm(off, off_base, off_imm) &&
                              off_base == offset0_base && off_imm == offset0_imm + i;
        const bool wrapped_to_base = offset0_is_add && offset0_imm + i == 0 && off == offset0_base;
        if (!direct && !same_add && !wrapped_to_base) {
            return false;
        }
    }
    const KnownBits kb = EvalKnownBits(site.offset0);
    return ((kb.zero | kb.one) & mask) == mask && (kb.one & mask) == rem;
}

// Tables already lowered in this shader, by their form.
struct TableKey {
    ImageTableKind kind{};
    u32 buffer, first, stride, num_dwords;
    u32 index_buffer, index_first, index_stride; // Indexed (else ~0u)
    u32 count_dw, compare;                       // Loop / BitScan / Runs (else ~0u)
    u32 offset_mask;
    u32 scalar_index_flat;                       // ScalarIndex or float index scan (else ~0u)
    u32 image_flags;
    auto operator<=>(const TableKey&) const = default;
};
// One entry of a lowered table: its flatbuf dwords and the offset that selects it.
struct TableEntry {
    u32 dst{};          // flatbuf dword of T# dword 0
    u32 cmp_imm{};      // the T# dword offset that selects the entry, or
    u32 cmp_flat{};     // the flatbuf dword holding it (Indexed/Runs; 0: cmp_imm)
    u32 cmp_end_flat{}; // Runs: upper bound flatbuf dword for [cmp_flat, cmp_end_flat]
};
struct LoweredTable {
    u32 index{}; // into Info::image_tables
    std::vector<TableEntry> entries;
};
struct DynamicImageTables {
    std::map<TableKey, LoweredTable> tables;
    // A bounded scan also depends on the T# table and its offset arithmetic.
    std::map<std::array<u32, 8>, u32> index_scans;
    // Float-index scans depend on both the scalar source sequence and the bounded T# table.
    std::map<std::array<u32, 10>, u32> float_index_scans;
    // (flat V# dword, source dword byte offset) -> flatbuf dword of the converted scalar index.
    std::map<std::array<u32, 3>, u32> scalar_indices;
    // (flat V# dword, size_imm, rem_dw, stride_dw, num_dwords) -> flatbuf dword of run scan.
    std::map<std::array<u32, 5>, u32> table_run_scans;
    // Sites that read the same T# records (buffer, first, stride, dwords, offset mask, image flags)
    // through different index scans share one table over the union of their indices: the scans
    // found by the planning pass, then the flatbuf dword of their union.
    std::map<std::array<u32, 6>, std::vector<u32>> group_scans;
    std::map<std::array<u32, 6>, u32> group_union;
    bool allow_large = false; // tables with more than PreferredImageTableEntries entries
    u32 open_entries = 0;     // Profile::open_table_entries
};

// Appends ops to the SRT program (before its End) and refreshes the compile-time flatbuf.
static void AppendSrtOps(Info& info, std::initializer_list<u32> ops, u32 new_flat_dwords) {
    auto& program = info.srt_info.program;
    if (!program.empty()) {
        ASSERT(program.back() == static_cast<u32>(SrtOp::End));
        program.pop_back();
    }
    program.insert(program.end(), ops);
    program.push_back(static_cast<u32>(SrtOp::End));
    info.srt_info.flattened_bufsize_dw += new_flat_dwords;
}

// PS4Recomp: an image read through a T# the shader loads from a table at run time: s_buffer_load
// / s_load of T# dword i at dword offset c + i + s * L of a buffer whose V# (or SRT pointer) is
// flattened, L a value only the shader knows (Uncharted 4: lights, records of 396 bytes indexed
// by the tile's light list; reflection probes, indexed by a probe record's texture index; a loop
// over N entries). The entries a draw can reach are copied into the flattened user data by the
// SRT program (SrtOp::CopyBufferDwords / CopyIndexedDwords), each an ordinary image binding: the
// renderer fetches, uploads, tracks and captures it like any other, and the shader is specialized
// to it. Which entries a draw reaches comes from a bound (ImageTableBound): the table buffer's V#
// (Records), the bounded buffer the index is read from (Indexed: one entry per distinct index its
// records hold, scanned by the SRT program, and the entry of index 0 that an index read past that
// buffer returns), or the count of the loop whose counter the index is (Loop). The bucket of every bound's entry count is part of the
// specialization (StageSpecialization::image_tables), so a draw reaching more entries gets
// another permutation. The shader runs the instruction once per entry and keeps the result of the
// entry whose offset equals the one it loaded the T# from: an exact address compare, so any other
// offset gives 0, the null image, as the all-zero T# an s_buffer_load past num_records returns.
// `plan`: only finds the site's bound and records its index scan (group_scans), changes no code.
// Returns false if the T# does not have that form, or no bound gives at most
// MaxImageTableEntries entries for this draw: the caller then binds the null image (logged and
// counted, Info::null_image_reads).
bool LowerDynamicImageTable(const ResourceDiscovery& resource, Info& info, Descriptors& descriptors,
                            DynamicImageTables& lowering,
                            std::vector<std::pair<IR::Inst*, IR::U1>>& clones, bool plan) {
    auto& tables = lowering.tables;
    IR::Inst& inst = *resource.user;
    const auto inst_info = inst.Flags<IR::TextureInstInfo>();
    const u32 pc = u32(inst_info.pc.Value());
    const IR::Opcode op = inst.GetOpcode();
    const bool is_sample = op == IR::Opcode::ImageSampleRaw;
    if (!is_sample && op != IR::Opcode::ImageRead) {
        return false;
    }
    const SharpReference& tsharp = resource.sharps[0];
    const auto site = MatchTableSite(tsharp);
    if (!site) {
        return false;
    }
    const auto table_src = BufferSource(info, site->buffer);
    if (!table_src) {
        return false;
    }
    u32 offset_mask = ~0u;
    if (const IR::Inst* offset = site->offset0.TryInst();
        offset && offset->GetOpcode() == IR::Opcode::ShiftRightLogical32 &&
        offset->Arg(1).IsImmediate() && offset->Arg(1).U32() < 32) {
        offset_mask >>= offset->Arg(1).U32();
    }
    // The S#: static (the same for every entry), or derived from T# dword 3 (aniso off for
    // single-level images): then one S# per entry, reading that entry's dword 3.
    const SharpReference& ssharp = resource.sharps[1];
    const bool sampler_per_entry =
        is_sample && ssharp.post_op == SharpFetchPostOp::DisableAnisoIfSingleLod;
    SamplerResource sampler_res{};
    if (is_sample) {
        sampler_res = SamplerResource{
            .sharp_fetch = ConstructSharpFetch<AmdGpu::Sampler>(ssharp),
            .post_op = ssharp.post_op,
            .post_op_tsharp_dw3_off = UNKNOWN_LOCATION,
            .is_depth = bool(inst_info.is_depth),
        };
        if (sampler_res.sharp_fetch.summary == SharpFetch<AmdGpu::Sampler>::Summary::Invalid) {
            return false;
        }
        if (sampler_per_entry && !(ssharp.post_op_data.lod_prod == tsharp.dwords[3])) {
            return false;
        }
    }

    // The bounds the table's form allows, in order of preference, until one fits this draw. The
    // table keeps only the bound it was made for (its bucket must stay the same for the shader to
    // be reused; the bounds before it do not matter once it fits), or every bound when none fits
    // (so that a draw one of them fits re-specializes).
    std::array<ImageTableBound, MaxImageTableBounds> bounds{};
    u32 num_bounds = 0;
    u32 chosen = ~0u, num_entries = 0, reached = 0;
    u32 scalar_index_flat = ~0u;
    const auto try_bound = [&](const ImageTableBound& b) {
        bounds[num_bounds] = b;
        const u64 n = b.Entries(info.flattened_ud_buf.data());
        // A bound of many entries takes the slots of other tables: a later one may be tighter.
        if (n <= PreferredImageTableEntries) {
            chosen = num_bounds;
            num_entries = ImageTableBucketEntries(ImageTableBucket(n));
            reached = static_cast<u32>(n);
        }
        ++num_bounds;
        return chosen != ~0u;
    };
    bool fits = false;
    {
        ImageTableBound b{};
        b.kind = ImageTableKind::Records;
        b.vs = table_src->vs;
        b.size_imm = table_src->size_imm;
        b.first_dw = site->first;
        b.stride_dw = site->stride;
        fits = try_bound(b);
    }
    std::optional<TableBufferSource> index_src;
    u32 index_buffer = ~0u, index_first = 0, index_stride = 0;
    if (const IR::Inst* rd = site->leaf; !fits && rd->GetOpcode() == IR::Opcode::ReadConstBuffer &&
                                         rd->Arg(0).IsImmediate()) {
        const auto a = EvalAffine(rd->Arg(1));
        if (a && a->leaf && a->mul != 0 && a->mul < 0x80000000u) {
            index_src = BufferSource(info, rd->Arg(0).U32());
        }
        if (index_src) {
            index_buffer = rd->Arg(0).U32();
            index_first = a->add;
            index_stride = a->mul;
            // the distinct indices the buffer's records hold, found by the SRT program
            const std::array<u32, 8> scan{index_buffer, index_first, index_stride,
                offset_mask == ~0u ? ~0u : site->buffer, site->first, site->stride,
                site->num_dwords, offset_mask};
            auto it = lowering.index_scans.find(scan);
            if (it == lowering.index_scans.end()) {
                const u32 dst = info.srt_info.flattened_bufsize_dw;
                if (offset_mask != ~0u) {
                    AppendSrtOps(info,
                                 {static_cast<u32>(SrtOp::CollectBoundedIndices), u32(index_src->vs),
                                  index_src->size_imm, index_first * 4, index_stride * 4,
                                  MaxImageTableIndexRecords, dst, u32(table_src->vs), table_src->size_imm,
                                  site->first, site->stride, site->num_dwords, offset_mask},
                                 1 + SrtMaxTableIndices);
                } else {
                    AppendSrtOps(info,
                                 {static_cast<u32>(SrtOp::CollectIndices), u32(index_src->vs),
                                  index_src->size_imm, index_first * 4, index_stride * 4,
                                  MaxImageTableIndexRecords, dst},
                                 1 + SrtMaxTableIndices);
                }
                info.RefreshFlatBuf();
                it = lowering.index_scans.emplace(scan, dst).first;
            }
            ImageTableBound b{};
            b.kind = ImageTableKind::Indexed;
            b.count_dw = static_cast<SharpLocation>(it->second);
            fits = try_bound(b);
        }
    }
    if (!fits) {
        if (const auto source = MatchFormattedRawIndex(site->leaf, info)) {
            index_buffer = source->binding;
            index_first = source->byte_off / 4;
            index_stride = source->byte_stride / 4;
            const std::array<u32, 8> scan{index_buffer, index_first, index_stride, site->buffer,
                                          site->first, site->stride, site->num_dwords, offset_mask};
            auto it = lowering.index_scans.find(scan);
            if (it == lowering.index_scans.end()) {
                const u32 dst = info.srt_info.flattened_bufsize_dw;
                AppendSrtOps(info,
                             {static_cast<u32>(SrtOp::CollectBoundedIndices), u32(source->vs),
                              source->size_imm, source->byte_off, source->byte_stride,
                              MaxImageTableIndexRecords, dst, u32(table_src->vs), table_src->size_imm,
                              site->first, site->stride, site->num_dwords, offset_mask},
                             1 + SrtMaxTableIndices);
                info.RefreshFlatBuf();
                it = lowering.index_scans.emplace(scan, dst).first;
            }
            scalar_index_flat = it->second;
            ImageTableBound b{};
            b.kind = ImageTableKind::Indexed;
            b.count_dw = static_cast<SharpLocation>(it->second);
            fits = try_bound(b);
        }
    }
    if (!fits) {
        if (const auto source = MatchScalarFloatIndex(site->leaf, info)) {
            if (source->byte_stride != 0) {
                const std::array<u32, 10> scan{
                    u32(source->vs), source->size_imm, source->byte_off, source->byte_stride,
                    u32(table_src->vs), table_src->size_imm, site->first, site->stride,
                    site->num_dwords, offset_mask};
                auto it = lowering.float_index_scans.find(scan);
                if (it == lowering.float_index_scans.end()) {
                    const u32 dst = info.srt_info.flattened_bufsize_dw;
                    AppendSrtOps(info,
                                 {static_cast<u32>(SrtOp::CollectBoundedFloatIndices),
                                  u32(source->vs), source->size_imm, source->byte_off,
                                  source->byte_stride, MaxImageTableIndexRecords, dst,
                                  u32(table_src->vs), table_src->size_imm, site->first,
                                  site->stride, site->num_dwords, offset_mask},
                                 1 + SrtMaxTableIndices);
                    info.RefreshFlatBuf();
                    it = lowering.float_index_scans.emplace(scan, dst).first;
                }
                scalar_index_flat = it->second;
                index_buffer = source->binding;
                index_first = source->byte_off / 4;
                index_stride = source->byte_stride / 4;
                ImageTableBound b{};
                b.kind = ImageTableKind::Indexed;
                b.count_dw = static_cast<SharpLocation>(scalar_index_flat);
                fits = try_bound(b);
            } else {
                const std::array<u32, 3> scalar_key{u32(source->vs), source->size_imm,
                                                    source->byte_off};
                auto it = lowering.scalar_indices.find(scalar_key);
                if (it == lowering.scalar_indices.end()) {
                    const u32 raw_dw = info.srt_info.flattened_bufsize_dw;
                    const u32 index_dw = raw_dw + 1;
                    if (index_dw >= UNKNOWN_LOCATION) {
                        return false;
                    }
                    AppendSrtOps(info,
                                 {static_cast<u32>(SrtOp::CopyBufferDwords), u32(source->vs),
                                  source->size_imm,
                                  source->byte_off, 1, raw_dw, 0, 0,
                                  static_cast<u32>(SrtOp::F32ToU32), raw_dw, index_dw},
                                 2);
                    info.RefreshFlatBuf();
                    it = lowering.scalar_indices.emplace(scalar_key, index_dw).first;
                }
                scalar_index_flat = it->second;
                ImageTableBound b{};
                b.kind = ImageTableKind::ScalarIndex;
                b.count_dw = static_cast<SharpLocation>(scalar_index_flat);
                fits = try_bound(b);
            }
        }
    }
    if (!fits) {
        if (const auto loop = MatchLoopCounter(site->leaf)) {
            fits = try_bound(*loop);
        }
    }
    if (!fits) {
        if (const auto bitscan = MatchBitScanBound(site->leaf)) {
            fits = try_bound(*bitscan);
        }
    }
    if (!fits && num_bounds < bounds.size() && CanLowerAsTableRuns(*site, tsharp, info)) {
        const u32 rem = site->first & (site->stride - 1);
        const std::array<u32, 5> run_key{u32(table_src->vs), table_src->size_imm, rem,
                                         site->stride, site->num_dwords};
        auto it = lowering.table_run_scans.find(run_key);
        if (it == lowering.table_run_scans.end()) {
            const u32 dst = info.srt_info.flattened_bufsize_dw;
            AppendSrtOps(info,
                         {static_cast<u32>(SrtOp::CollectTableRuns), u32(table_src->vs),
                          table_src->size_imm, rem, site->stride, site->num_dwords,
                          MaxImageTableRunRecords, dst},
                         1 + 2 * SrtMaxTableIndices);
            info.RefreshFlatBuf();
            it = lowering.table_run_scans.emplace(run_key, dst).first;
        }
        ImageTableBound b{};
        b.kind = ImageTableKind::Runs;
        b.vs = table_src->vs;
        b.size_imm = table_src->size_imm;
        b.first_dw = rem;
        b.stride_dw = site->stride;
        b.count_dw = static_cast<SharpLocation>(it->second);
        fits = try_bound(b);
    }
    if (!fits && num_bounds != 0 && !lowering.allow_large) {
        return false; // after the sites with a small bound: their tables get the image slots first
    }
    for (u32 i = 0; !fits && i < num_bounds; ++i) { // none is small: the smallest that can be bound
        const u64 n = bounds[i].Entries(info.flattened_ud_buf.data());
        if (n <= MaxImageTableEntries && (chosen == ~0u || n < num_entries)) {
            chosen = i;
            num_entries = ImageTableBucketEntries(ImageTableBucket(n));
            reached = static_cast<u32>(n);
        }
    }
    // PS4Recomp: a table behind a bare pointer, its index read from memory at an address only the shader
    // knows (reflection cubes: the cube number in a probe's record): nothing bounds it.
    // Its first entries, as many as the profile says; a read past them gives 0.
    const bool open = chosen == ~0u && lowering.open_entries != 0 && table_src->size_imm != 0 &&
                      (site->leaf->GetOpcode() == IR::Opcode::ReadConst ||
                       site->leaf->GetOpcode() == IR::Opcode::ReadConstBuffer) &&
                      site->num_dwords == 8;
    if (open) {
        ImageTableBound b{};
        b.kind = ImageTableKind::Records;
        b.vs = table_src->vs;
        b.size_imm = (site->first + site->stride * (lowering.open_entries - 1) + 1) * 4;
        b.first_dw = site->first;
        b.stride_dw = site->stride;
        bounds[0] = b;
        chosen = 0;
        num_entries = reached = lowering.open_entries;
    }
    fits = chosen != ~0u;
    if (num_bounds == 0) {
        LOG_ERROR(Render_Recompiler,
                  "{} at pc {:#x}: T# table in buffer {} (dword {} + {} * index): no bound for its "
                  "index ({})",
                  IR::NameOf(op), pc, site->buffer, site->first, site->stride,
                  IR::NameOf(site->leaf->GetOpcode()));
        return false;
    }
    if (fits) {
        // only the bound the entries are made for
        bounds[0] = bounds[chosen];
        num_bounds = 1;
        chosen = 0;
    }
    const ImageTableKind kind = fits ? bounds[chosen].kind : ImageTableKind::None;
    const u32 table_first =
        kind == ImageTableKind::Runs ? (site->first & (site->stride - 1)) : site->first;
    const u32 image_flags = u32(inst_info.is_depth) | (u32(inst_info.is_array) << 1) |
                            (u32(inst_info.is_r128) << 2) | (u32(tsharp.post_op) << 3);
    TableKey key{kind, site->buffer, table_first, site->stride, site->num_dwords, ~0u, ~0u, ~0u,
                 ~0u, ~0u, offset_mask, ~0u, image_flags};
    const std::array<u32, 6> group{site->buffer, table_first, site->stride, site->num_dwords,
                                   offset_mask, image_flags};
    if (plan) {
        if (kind == ImageTableKind::Indexed && reached <= PreferredImageTableEntries) {
            auto& scans = lowering.group_scans[group];
            if (std::ranges::find(scans, u32(bounds[0].count_dw)) == scans.end()) {
                scans.push_back(bounds[0].count_dw);
            }
        }
        return false;
    }
    const auto merged = kind == ImageTableKind::Indexed ? lowering.group_union.find(group)
                                                        : lowering.group_union.end();
    if (merged != lowering.group_union.end()) {
        bounds[0].count_dw = static_cast<SharpLocation>(merged->second);
        const u64 n = bounds[0].Entries(info.flattened_ud_buf.data());
        num_entries = ImageTableBucketEntries(ImageTableBucket(n));
        reached = static_cast<u32>(n);
        key.count_dw = merged->second;
    } else if (kind == ImageTableKind::Indexed) {
        key.count_dw = bounds[0].count_dw;
        key.index_buffer = index_buffer;
        key.index_first = index_first;
        key.index_stride = index_stride;
        key.scalar_index_flat = scalar_index_flat;
    } else if (kind == ImageTableKind::Loop) {
        key.count_dw = bounds[chosen].count_dw;
        key.compare = static_cast<u32>(bounds[chosen].compare);
    } else if (kind == ImageTableKind::BitScan) {
        key.count_dw = bounds[chosen].count_dw;
        key.compare = bounds[chosen].size_imm;
    } else if (kind == ImageTableKind::ScalarIndex) {
        key.scalar_index_flat = scalar_index_flat;
    } else if (kind == ImageTableKind::Runs) {
        key.count_dw = bounds[chosen].count_dw;
    } else if (open) {
        key.compare = num_entries;
    }

    // The table: found (another site reads it) or added, its entries copied by the SRT program.
    const u32 nd = site->num_dwords;
    auto it = tables.find(key);
    if (it != tables.end() && kind == ImageTableKind::None) {
        // a gap table: every bound of its sites, so that a draw one of them fits re-specializes
        ImageTableResource& t = info.image_tables[it->second.index];
        const auto same = [](const ImageTableBound& x, const ImageTableBound& y) {
            return x.kind == y.kind && x.vs == y.vs && x.size_imm == y.size_imm &&
                   x.first_dw == y.first_dw && x.stride_dw == y.stride_dw &&
                   x.count_dw == y.count_dw && x.compare == y.compare;
        };
        for (u32 i = 0; i < num_bounds; ++i) {
            bool have = false;
            for (u32 j = 0; j < t.num_bounds; ++j) {
                have |= same(t.bounds[j], bounds[i]);
            }
            if (!have && t.num_bounds < t.bounds.size()) {
                t.bounds[t.num_bounds++] = bounds[i];
            }
        }
    }
    if (it == tables.end()) {
        if (info.image_tables.size() >= MaxImageTables) {
            LOG_ERROR(Render_Recompiler, "{} at pc {:#x}: too many T# tables (limit {})",
                      IR::NameOf(op), pc, MaxImageTables);
            return false;
        }
        ImageTableResource t{};
        t.kind = kind;
        t.table_buffer = site->buffer;
        t.first_dw = table_first;
        t.stride_dw = site->stride;
        t.num_dwords = nd;
        t.index_buffer = kind == ImageTableKind::Indexed ? index_buffer : ~0u;
        t.reached = reached;
        t.num_bounds = num_bounds;
        t.bounds = bounds;
        t.num_entries = num_entries;
        if (const auto* pool = t_table_capacity; pool && info.image_tables.size() < pool->size()) {
            // a further permutation of the program: room for what the others reached
            const ImageTableResource& p = (*pool)[info.image_tables.size()];
            if (PoolsTableCapacity(kind) && p.SameTable(t)) {
                t.num_entries = std::max(t.num_entries, p.num_entries);
            }
        }
        if (kind != ImageTableKind::None && info.images.size() + t.num_entries > NUM_IMAGES) {
            LOG_ERROR(Render_Recompiler, "{} at pc {:#x}: no image slots left for a T# table",
                      IR::NameOf(op), pc);
            t.kind = ImageTableKind::None;
            t.num_entries = 0;
        }
        if (t.kind != ImageTableKind::None && sampler_per_entry &&
            info.samplers.size() + t.num_entries > NUM_SAMPLERS) {
            LOG_ERROR(Render_Recompiler, "{} at pc {:#x}: no sampler slots left for a T# table",
                      IR::NameOf(op), pc);
            t.kind = ImageTableKind::None;
            t.num_entries = 0;
        }
        if (t.kind != ImageTableKind::None && t.kind != ImageTableKind::Indexed &&
            t.kind != ImageTableKind::Runs &&
            (u64(site->first) + u64(site->stride) * (t.num_entries - 1) + nd) * 4 > 0xFFFFFFFFull) {
            // the byte offset of a record the entries copy does not fit the 32 bits the SRT
            // program (and s_buffer_load) offsets have
            LOG_ERROR(Render_Recompiler,
                      "{} at pc {:#x}: T# table in buffer {} (dword {} + {} * index): entry {} lies "
                      "past 4 GiB",
                      IR::NameOf(op), pc, site->buffer, site->first, site->stride, t.num_entries - 1);
            t.kind = ImageTableKind::None;
            t.num_entries = 0;
        }
        LoweredTable lowered{static_cast<u32>(info.image_tables.size()), {}};
        if (t.kind != ImageTableKind::None) {
            const u32 dst0 = info.srt_info.flattened_bufsize_dw;
            u32 next_cmp = dst0 + t.num_entries * nd;
            if (open) {
                AppendSrtOps(info,
                             {static_cast<u32>(SrtOp::CopyOpenTable), u32(table_src->vs), table_src->size_imm,
                              site->first, site->stride, nd, t.num_entries, dst0, next_cmp},
                             0);
            }
            for (u32 k = 0; k < t.num_entries; ++k) {
                if (open) {
                    lowered.entries.push_back(TableEntry{dst0 + k * nd, 0, next_cmp++, 0});
                    continue;
                }
                const u32 dst = dst0 + k * nd;
                if (kind == ImageTableKind::Runs) {
                    const u32 run_info_dw = bounds[chosen].count_dw + 1 + 2 * k;
                    AppendSrtOps(info,
                                 {static_cast<u32>(SrtOp::CopyRunDwords), u32(table_src->vs),
                                  table_src->size_imm, run_info_dw, nd, dst},
                                 0);
                    lowered.entries.push_back(TableEntry{dst, 0, run_info_dw, run_info_dw + 1});
                    continue;
                }
                if (kind == ImageTableKind::Indexed || kind == ImageTableKind::ScalarIndex) {
                    // Indexed: distinct index k (index 0 first; past the count: unused).
                    // ScalarIndex: the single converted index is already in this flat dword.
                    const u32 idx = kind == ImageTableKind::Indexed
                                        ? (bounds[chosen].count_dw + 1 + k) |
                                              (k ? SrtIndexedUnusedIfZero : 0)
                                        : bounds[chosen].count_dw;
                    if (offset_mask != ~0u) {
                        AppendSrtOps(info,
                                     {static_cast<u32>(SrtOp::CopyIndexedDwordsMasked), u32(table_src->vs),
                                      table_src->size_imm, site->first, site->stride, idx, nd, dst,
                                      next_cmp, offset_mask}, 0);
                    } else {
                        AppendSrtOps(info,
                                     {static_cast<u32>(SrtOp::CopyIndexedDwords), u32(table_src->vs),
                                      table_src->size_imm, site->first, site->stride, idx, nd, dst,
                                      next_cmp}, 0);
                    }
                    lowered.entries.push_back(TableEntry{dst, 0, next_cmp++, 0});
                    continue;
                }
                const u32 guard = kind == ImageTableKind::Loop
                                      ? SrtTableGuard(bounds[chosen].count_dw, bounds[chosen].compare)
                                      : 0;
                AppendSrtOps(info,
                             {static_cast<u32>(SrtOp::CopyBufferDwords), u32(table_src->vs),
                              table_src->size_imm, (site->first + site->stride * k) * 4, nd, dst,
                              guard, k},
                             0);
                lowered.entries.push_back(TableEntry{dst, site->first + site->stride * k, 0, 0});
            }
            info.srt_info.flattened_bufsize_dw = next_cmp;
            info.RefreshFlatBuf();
        }
        info.image_tables.push_back(t);
        it = tables.emplace(key, std::move(lowered)).first;
    }
    const u32 table_index = it->second.index;
    ImageTableResource& table = info.image_tables[table_index];
    table.num_sites++;
    if (table.kind == ImageTableKind::None) {
        LOG_ERROR(Render_Recompiler,
                  "{} at pc {:#x}: T# table in buffer {} (dword {} + {} * index): no bound gives at "
                    "most {} entries for this draw ({} by its first bound, index leaf {}, {} candidates), "
                    "not bound",
                  IR::NameOf(op), pc, site->buffer, site->first, site->stride, MaxImageTableEntries,
                    bounds[0].Entries(info.flattened_ud_buf.data()),
                    IR::NameOf(site->leaf->GetOpcode()), num_bounds);
          for (u32 i = 0; i < num_bounds; ++i) {
              LOG_ERROR(Render_Recompiler, "T# bound candidate {} kind {} gives {} entries", i,
                        static_cast<u32>(bounds[i].kind),
                        bounds[i].Entries(info.flattened_ud_buf.data()));
          }
        return false;
    }
    const auto entry_image = [&](u32 k) {
        const TableEntry& e = it->second.entries[k];
        SharpFetch<AmdGpu::Image> fetch{};
        fetch.summary = SharpFetch<AmdGpu::Image>::Summary::SingleLoad;
        for (u32 i = 0; i < nd; ++i) {
            fetch.offsets[i] = static_cast<SharpLocation>(e.dst + i);
            fetch.load_mask |= u8(1u << i);
        }
        return ImageResource{
            .sharp_fetch = fetch,
            .is_depth = bool(inst_info.is_depth),
            .is_array = bool(inst_info.is_array),
            .is_r128 = bool(inst_info.is_r128),
            .post_op = tsharp.post_op,
            .table = static_cast<u8>(table_index),
            .table_entry = static_cast<u8>(k),
        };
    };
    const u32 n = static_cast<u32>(it->second.entries.size());

    // One instruction per entry, then the result of the entry the shader's offset selects.
    IR::IREmitter ir{*inst.GetParent(), IR::Block::InstructionList::s_iterator_to(inst)};
    const u32 shared_sampler = is_sample && !sampler_per_entry ? descriptors.Add(sampler_res) : 0;
    const IR::F32 zero = ir.Imm32(0.0f);
    std::array<IR::F32, 4> result{zero, zero, zero, zero};
    for (u32 k = 0; k < n; ++k) {
        const TableEntry& e = it->second.entries[k];
        const u32 image_binding = descriptors.Add(entry_image(k));
        u32 sampler_binding = shared_sampler;
        if (sampler_per_entry) {
            SamplerResource s = sampler_res;
            s.post_op_tsharp_dw3_off = static_cast<SharpLocation>(e.dst + 3);
            sampler_binding = descriptors.Add(s);
        }
        IR::U1 hit;
        if (e.cmp_end_flat != 0) {
            IR::U32 cmp_start =
                ir.ReadConst(ir.CompositeConstruct(ir.Imm32(0u), ir.Imm32(0u)), ir.Imm32(0u));
            cmp_start.Inst()->SetFlags<u16>(static_cast<u16>(e.cmp_flat));
            IR::U32 cmp_end =
                ir.ReadConst(ir.CompositeConstruct(ir.Imm32(0u), ir.Imm32(0u)), ir.Imm32(0u));
            cmp_end.Inst()->SetFlags<u16>(static_cast<u16>(e.cmp_end_flat));
            hit = ir.LogicalAnd(
                ir.IGreaterThanEqual(IR::U32{site->offset0}, cmp_start, false),
                ir.ILessThanEqual(IR::U32{site->offset0}, cmp_end, false));
        } else {
            IR::U32 cmp = ir.Imm32(e.cmp_imm);
            if (e.cmp_flat != 0) {
                IR::U32 flat =
                    ir.ReadConst(ir.CompositeConstruct(ir.Imm32(0u), ir.Imm32(0u)), ir.Imm32(0u));
                flat.Inst()->SetFlags<u16>(static_cast<u16>(e.cmp_flat));
                cmp = flat;
            }
            hit = ir.IEqual(IR::U32{site->offset0}, cmp);
        }
        IR::Inst* clone = &*inst.GetParent()->PrependNewInst(
            IR::Block::InstructionList::s_iterator_to(inst), inst);
        clone->SetArg(0, ir.Imm32(is_sample ? (image_binding | sampler_binding << 16) : image_binding));
        clones.emplace_back(clone, hit);
        for (u32 c = 0; c < 4; ++c) {
            result[c] = IR::F32{ir.Select(hit, ir.CompositeExtract(IR::Value{clone}, c), result[c])};
        }
    }
    LOG_INFO(Render_Recompiler,
             "{} at pc {:#x}: T# table {} in buffer {} (dword {} + {} * index), {} entries bound ({}, "
             "{} reached by this draw)",
             IR::NameOf(op), pc, table_index, site->buffer, table.first_dw, site->stride, n,
             table.kind == ImageTableKind::Records       ? "records"
             : table.kind == ImageTableKind::Indexed     ? "indexed"
             : table.kind == ImageTableKind::ScalarIndex ? "scalar-index"
             : table.kind == ImageTableKind::BitScan     ? "bitscan"
             : table.kind == ImageTableKind::Runs        ? "runs"
                                                         : "loop",
             table.reached);
    inst.ReplaceUsesWith(ir.CompositeConstruct(result[0], result[1], result[2], result[3]));
    return true;
}

static std::pair<IR::Value, bool> IsMbcntWithExec(IR::Value value, IR::U1 exec) {
    if (value.IsImmediate()) {
        return {};
    }
    const IR::Inst* inst = value.Inst();
    if (inst->GetOpcode() != IR::Opcode::MaskedBitCount32 || inst->Arg(0).IsImmediate()) {
        return {};
    }
    const bool is_hi = inst->Arg(2).U1();
    IR::Inst* prod = inst->Arg(0).Inst();
    if (prod->GetOpcode() != IR::Opcode::CompositeExtractU32x2 || prod->Arg(0).IsImmediate() ||
        prod->Arg(1).U32() != is_hi) {
        return {};
    }
    prod = prod->Arg(0).Inst();
    if (prod->GetOpcode() != IR::Opcode::UnpackUint2x32 || prod->Arg(0).IsImmediate()) {
        return {};
    }
    prod = prod->Arg(0).Inst();
    if (prod->GetOpcode() != IR::Opcode::Ballot || (prod->Arg(0) != exec && !is_hi)) {
        return {};
    }
    return std::make_pair(inst->Arg(1), is_hi);
}

static IR::Use FindUniqueUser(IR::Inst* inst, auto&& pred) {
    IR::Use picked{};
    for (auto& use : inst->Uses()) {
        if (pred(use.user)) {
            ASSERT(!picked.user);
            picked = use;
        }
    }
    ASSERT(picked.user);
    return picked;
}

static void RemoveAppendBufferLaneOffset(IR::Inst& vx) {
    // Attempt to detect either of the following patterns and
    // remove the lane id addition/subtraction to ds instruction.
    //
    // ds_append       vX gds
    // v_mbcnt_hi_u32_b32 vY, exec_hi, vX
    // v_mbcnt_lo_u32_b32 idx, exec_lo, vY
    //
    // v_mbcnt_hi_u32_b32 vY, exec_hi, 0
    // v_mbcnt_lo_u32_b32 vZ, exec_lo, vY
    // ds_append       vX gds
    // v_add_i32       idx, vcc, vX, vZ
    //
    // ds_consume      vX gds
    // v_mbcnt_hi_u32_b32 vY, exec_hi, 0
    // v_mbcnt_lo_u32_b32 vZ, exec_lo, vY
    // v_sub_i32       vK, vcc, vX, vZ
    // v_subrev_i32    idx, vcc, 1, vK / v_add_i32    idx, vcc, -1, vK
    //
    // ds_consume      vX gds
    // v_mbcnt_hi_u32_b32 vY, exec_hi, 0
    // v_mbcnt_lo_u32_b32 vZ, exec_lo, vY
    // v_add_i32       vK, vcc, -1, vX
    // v_sub_i32       idx, vcc, vK, vZ

    IR::U1 exec{vx.Arg(1)};
    const auto uses = vx.Uses();
    for (auto use : uses) {
        const auto& [user, operand] = use;
        if (user->GetOpcode() == IR::Opcode::MaskedBitCount32) {
            // First pattern
            ASSERT(vx.GetOpcode() == IR::Opcode::DataAppend);
            IR::Inst* vy = user;
            auto [vx_2, is_hi_1] = IsMbcntWithExec(IR::Value{vy}, exec);
            ASSERT(!vx_2.IsEmpty() && vx_2 == IR::Value{&vx});
            const auto [idx, operand] = FindUniqueUser(vy, [](const IR::Inst* inst) {
                return inst->GetOpcode() == IR::Opcode::MaskedBitCount32;
            });
            auto [vy_2, is_hi_2] = IsMbcntWithExec(IR::Value{idx}, exec);
            ASSERT(!vy_2.IsEmpty() && vy_2 == IR::Value{vy});
            ASSERT(is_hi_1 != is_hi_2);
            idx->ReplaceUsesWithAndRemove(IR::Value{&vx});
            continue;
        }
        if (user->GetOpcode() != IR::Opcode::IAdd32 && user->GetOpcode() != IR::Opcode::ISub32) {
            continue;
        }
        const auto other = user->Arg(1 - operand);
        if (other.IsImmediate()) {
            ASSERT_MSG(other.U32() == 1u || other.U32() == std::numeric_limits<u32>::max() &&
                                                vx.GetOpcode() == IR::Opcode::DataConsume,
                       "Unexpected constant offset {} to DataConsume result", other.U32());
            use = FindUniqueUser(user, [](const IR::Inst* inst) {
                return inst->GetOpcode() == IR::Opcode::IAdd32 ||
                       inst->GetOpcode() == IR::Opcode::ISub32;
            });
        }

        // Other patterns
        auto vz = user->Arg(1 - operand);
        auto [vy, is_hi_1] = IsMbcntWithExec(vz, exec);
        ASSERT(!vy.IsEmpty() && !vy.IsImmediate());
        auto [zero_const, is_hi_2] = IsMbcntWithExec(vy, exec);
        ASSERT(!zero_const.IsEmpty() && zero_const.IsImmediate() && zero_const.U32() == 0u);
        ASSERT(is_hi_1 != is_hi_2);
        user->SetArg(1 - operand, IR::Value{u32{0u}});
    }
}

void PatchGlobalDataShareAccess(IR::Inst& inst, Info& info, Descriptors& descriptors,
                                const Profile& profile) {
    const u32 binding = descriptors.Add(BufferResource{
        .used_types = IR::Type::U32,
        .buffer_type = BufferType::GdsBuffer,
        .is_written = true,
    });

    IR::IREmitter ir{*inst.GetParent(), IR::Block::InstructionList::s_iterator_to(inst)};

    if (inst.GetOpcode() == IR::Opcode::DataAppend || inst.GetOpcode() == IR::Opcode::DataConsume) {
        RemoveAppendBufferLaneOffset(inst);
        const IR::Value replacement =
            inst.GetOpcode() == IR::Opcode::DataAppend
                ? ir.BufferAtomicIAdd(ir.Imm32(binding), inst.Arg(0), ir.Imm32(1u), {})
                : ir.BufferAtomicISub(ir.Imm32(binding), inst.Arg(0), ir.Imm32(1u), {});
        inst.ReplaceUsesWithAndRemove(replacement);
        return;
    }

    // Convert shared memory opcode to storage buffer atomic to GDS buffer.
    auto& buffer = info.buffers[binding];
    const IR::U32 offset = IR::U32{inst.Arg(0)};
    const IR::U32 address_words = ir.ShiftRightLogical(offset, ir.Imm32(1));
    const IR::U32 address_dwords = ir.ShiftRightLogical(offset, ir.Imm32(2));
    const IR::U32 address_qwords = ir.ShiftRightLogical(offset, ir.Imm32(3));
    const IR::U32 handle = ir.Imm32(binding);
    switch (inst.GetOpcode()) {
    case IR::Opcode::SharedAtomicIAdd32:
        inst.ReplaceUsesWith(ir.BufferAtomicIAdd(handle, address_dwords, inst.Arg(1), {}));
        break;
    case IR::Opcode::SharedAtomicIAdd64:
        inst.ReplaceUsesWith(ir.BufferAtomicIAdd(handle, address_qwords, IR::U64{inst.Arg(1)}, {}));
        break;
    case IR::Opcode::SharedAtomicISub32:
        inst.ReplaceUsesWith(ir.BufferAtomicISub(handle, address_dwords, inst.Arg(1), {}));
        break;
    case IR::Opcode::SharedAtomicSMin32:
    case IR::Opcode::SharedAtomicUMin32: {
        const bool is_signed = inst.GetOpcode() == IR::Opcode::SharedAtomicSMin32;
        inst.ReplaceUsesWith(
            ir.BufferAtomicIMin(handle, address_dwords, inst.Arg(1), is_signed, {}));
        break;
    }
    case IR::Opcode::SharedAtomicSMax32:
    case IR::Opcode::SharedAtomicUMax32: {
        const bool is_signed = inst.GetOpcode() == IR::Opcode::SharedAtomicSMax32;
        inst.ReplaceUsesWith(
            ir.BufferAtomicIMax(handle, address_dwords, inst.Arg(1), is_signed, {}));
        break;
    }
    case IR::Opcode::SharedAtomicInc32:
        inst.ReplaceUsesWith(ir.BufferAtomicInc(handle, address_dwords, {}));
        break;
    case IR::Opcode::SharedAtomicDec32:
        inst.ReplaceUsesWith(ir.BufferAtomicDec(handle, address_dwords, {}));
        break;
    case IR::Opcode::SharedAtomicAnd32:
        inst.ReplaceUsesWith(ir.BufferAtomicAnd(handle, address_dwords, inst.Arg(1), {}));
        break;
    case IR::Opcode::SharedAtomicOr32:
        inst.ReplaceUsesWith(ir.BufferAtomicOr(handle, address_dwords, inst.Arg(1), {}));
        break;
    case IR::Opcode::SharedAtomicXor32:
        inst.ReplaceUsesWith(ir.BufferAtomicXor(handle, address_dwords, inst.Arg(1), {}));
        break;
    case IR::Opcode::SharedAtomicCmpSwap32:
        // Args are (address, value, cmp_value)
        inst.ReplaceUsesWith(
            ir.BufferAtomicCmpSwap(handle, address_dwords, inst.Arg(1), inst.Arg(2), {}));
        break;
    case IR::Opcode::LoadSharedU16: {
        inst.ReplaceUsesWith(ir.LoadBufferU16(handle, address_words, {}));
        buffer.used_types |= IR::Type::U16;
        break;
    }
    case IR::Opcode::LoadSharedU32:
        inst.ReplaceUsesWith(ir.LoadBufferU32(1, handle, address_dwords, {}));
        break;
    case IR::Opcode::LoadSharedU64: {
        inst.ReplaceUsesWith(ir.LoadBufferU64(handle, address_qwords, {}));
        buffer.used_types |= IR::Type::U64;
        break;
    }
    case IR::Opcode::WriteSharedU16: {
        ir.StoreBufferU16(handle, address_words, IR::U16{inst.Arg(1)}, {});
        inst.Invalidate();
        buffer.used_types |= IR::Type::U16;
        break;
    }
    case IR::Opcode::WriteSharedU32:
        ir.StoreBufferU32(1, handle, address_dwords, inst.Arg(1), {});
        inst.Invalidate();
        break;
    case IR::Opcode::WriteSharedU64: {
        ir.StoreBufferU64(handle, address_qwords, IR::U64{inst.Arg(1)}, {});
        inst.Invalidate();
        buffer.used_types |= IR::Type::U64;
        break;
    }
    default:
        UNREACHABLE_MSG("Unexpected opcode {}", inst.GetOpcode());
    }
}

IR::U32 CalculateBufferAddress(IR::IREmitter& ir, const IR::Inst& inst, const Info& info,
                               const AmdGpu::Buffer& buffer, u32 stride) {
    const auto inst_info = inst.Flags<IR::BufferInstInfo>();
    const u32 inst_offset = inst_info.inst_offset.Value();
    const auto is_inst_typed = inst_info.inst_data_fmt != AmdGpu::DataFormat::FormatInvalid;
    const auto data_format = is_inst_typed
                                 ? AmdGpu::RemapDataFormat(inst_info.inst_data_fmt.Value())
                                 : buffer.GetDataFmt();
    const u32 shift = BufferAddressShift(inst, data_format);
    const u32 mask = (1 << shift) - 1;
    const IR::U32 soffset = IR::GetBufferSOffsetArg(&inst);

    // If address calculation is of the form "index * const_stride + offset" with offset constant
    // and both const_stride and offset are divisible with the element size, apply shift directly.
    if (inst_info.index_enable && !inst_info.voffset_enable && soffset.IsImmediate() &&
        !buffer.swizzle_enable && !buffer.add_tid_enable && (stride & mask) == 0) {
        const u32 total_offset = soffset.U32() + inst_offset;
        if ((total_offset & mask) == 0) {
            // buffer_offset = index * (const_stride >> shift) + (offset >> shift)
            const IR::U32 index = IR::GetBufferIndexArg(&inst);
            return ir.IAdd(ir.IMul(index, ir.Imm32(stride >> shift)),
                           ir.Imm32(total_offset >> shift));
        }
    }

    // index = (inst_idxen ? vgpr_index : 0) + (const_add_tid_enable ? thread_id[5:0] : 0)
    IR::U32 index = ir.Imm32(0U);
    if (inst_info.index_enable) {
        const IR::U32 vgpr_index = IR::GetBufferIndexArg(&inst);
        index = ir.IAdd(index, vgpr_index);
    }
    // PS4Recomp (FIX 38): outside compute, ADD_TID_ENABLE has been seen only on null V#s (base 0,
    // NHL 24 vertex shaders), whose dword3 is not a real buffer word. Those reads are out of range
    // whatever the index, so the bit is dropped there instead of failing the whole shader.
    if (buffer.add_tid_enable && info.sw_stage != SwStage::Compute && buffer.base_address == 0) {
        LOG_WARNING(Render_Recompiler, "ignoring ADD_TID_ENABLE on a null V# outside compute");
    } else if (buffer.add_tid_enable) {
        ASSERT_MSG(info.sw_stage == SwStage::Compute,
                   "Thread ID buffer addressing is not supported outside of compute (V# base {:#x} "
                   "stride {} num_records {:#x} dword3 {:#010x}).",
                   u64(buffer.base_address), buffer.GetStride(), buffer.num_records,
                   reinterpret_cast<const u32*>(&buffer)[3]);
        const IR::U32 thread_id{ComputeWaveLane(ir)};
        index = ir.IAdd(index, thread_id);
    }
    // offset = (inst_offen ? vgpr_offset : 0) + inst_offset
    IR::U32 offset = ir.Imm32(inst_offset);
    offset = ir.IAdd(offset, soffset);
    if (inst_info.voffset_enable) {
        const IR::U32 voffset = IR::GetBufferVOffsetArg(&inst);
        offset = ir.IAdd(offset, voffset);
    }
    const IR::U32 const_stride = ir.Imm32(stride);
    IR::U32 buffer_offset;
    if (buffer.swizzle_enable) {
        const IR::U32 const_index_stride = ir.Imm32(buffer.GetIndexStride());
        const IR::U32 const_element_size = ir.Imm32(buffer.GetElementSize());
        // index_msb = index / const_index_stride
        const IR::U32 index_msb{ir.IDiv(index, const_index_stride)};
        // index_lsb = index % const_index_stride
        const IR::U32 index_lsb{ir.IMod(index, const_index_stride)};
        // offset_msb = offset / const_element_size
        const IR::U32 offset_msb{ir.IDiv(offset, const_element_size)};
        // offset_lsb = offset % const_element_size
        const IR::U32 offset_lsb{ir.IMod(offset, const_element_size)};
        // buffer_offset =
        //     (index_msb * const_stride + offset_msb * const_element_size) * const_index_stride
        //     + index_lsb * const_element_size + offset_lsb
        const IR::U32 buffer_offset_msb = ir.IMul(
            ir.IAdd(ir.IMul(index_msb, const_stride), ir.IMul(offset_msb, const_element_size)),
            const_index_stride);
        const IR::U32 buffer_offset_lsb =
            ir.IAdd(ir.IMul(index_lsb, const_element_size), offset_lsb);
        buffer_offset = ir.IAdd(buffer_offset_msb, buffer_offset_lsb);
    } else {
        // buffer_offset = index * const_stride + offset
        buffer_offset = ir.IAdd(ir.IMul(index, const_stride), offset);
    }
    if (shift != 0) {
        buffer_offset = ir.ShiftRightLogical(buffer_offset, ir.Imm32(shift));
    }
    return buffer_offset;
}

void PatchBufferArgs(IR::Inst& inst, Info& info) {
    const auto handle = inst.Arg(0);
    const auto buffer_res = info.buffers[handle.U32()];
    const auto buffer = buffer_res.GetSharp(info);

    // Address of constant buffer reads can be calculated at IR emission time.
    if (inst.GetOpcode() == IR::Opcode::ReadConstBuffer) {
        return;
    }

    IR::IREmitter ir{*inst.GetParent(), IR::Block::InstructionList::s_iterator_to(inst)};
    inst.SetArg(IR::LoadBufferArgs::Address,
                CalculateBufferAddress(ir, inst, info, buffer, buffer.stride));
}

// PS4Recomp: D16 results of float data are half floats: the translator gets the half bits and
// packs the low 16 bits of two components into one VGPR.
IR::Value HalfBitsVec4(IR::IREmitter& ir, const IR::Value& texel) {
    std::array<IR::Value, 4> halves;
    for (u32 i = 0; i < 4; ++i) {
        const IR::F32 c{ir.CompositeExtract(texel, i)};
        halves[i] = ir.BitCast<IR::F32>(
            IR::U32{ir.UConvert(32, ir.BitCast<IR::U16>(IR::F16{ir.FPConvert(16, c)}))});
    }
    return ir.CompositeConstruct(halves[0], halves[1], halves[2], halves[3]);
}

// PS4Recomp: how a variant of an image slot whose class holds several keys (LowerImageVariants)
// converts what it reads when `cond` (its key is the selected one): the key's number conversion
// and sRGB-ness, run-time choices of one shader there.
struct VariantPostOp {
    AmdGpu::NumberConversion conversion;
    bool srgb;
    IR::U1 cond;
};

// The texel converted as the selected key of `ops` converts it (a sampler's force_degamma
// linearizes a non-sRGB image, like PatchImageSampleArgs does for one T#).
IR::Value ConvertVariantRead(IR::IREmitter& ir, const IR::Value& texel,
                             std::span<const VariantPostOp> ops, bool force_degamma) {
    IR::Value out;
    for (size_t i = 0; i < ops.size(); ++i) {
        IR::Value c = ApplyReadNumberConversionVec4(ir, texel, ops[i].conversion);
        if (force_degamma && !ops[i].srgb) {
            c = ApplyForceDegamma(ir, texel);
        }
        if (i == 0) {
            out = c;
            continue;
        }
        std::array<IR::Value, 4> comps;
        for (u32 k = 0; k < 4; ++k) {
            comps[k] = ir.Select(ops[i].cond, IR::F32{ir.CompositeExtract(c, k)},
                                 IR::F32{ir.CompositeExtract(out, k)});
        }
        out = ir.CompositeConstruct(comps[0], comps[1], comps[2], comps[3]);
    }
    return out;
}

void PatchImageSampleArgs(IR::Inst& inst, Info& info, const ImageResource& image_res,
                          const AmdGpu::Image& image, const Profile& profile, u64 ta_bc_base,
                          IR::U1 cond = {}, std::span<const VariantPostOp> post_ops = {}) {
    const auto handle = inst.Arg(0);
    const auto& sampler_res = info.samplers[(handle.U32() >> 16) & 0xFFFF];
    const auto sampler = sampler_res.GetSharp(info);

    IR::IREmitter ir{*inst.GetParent(), IR::Block::InstructionList::s_iterator_to(inst)};
    const auto inst_info = inst.Flags<IR::TextureInstInfo>();
    const auto view_type = image.GetViewType(image_res.is_array);
    // PS4Recomp: the address VGPRs follow the instruction's type; a 1D image read as 2D of height
    // 1 gets y = 0.5 (the centre of its one row), a zero y offset and zero y derivatives
    const auto addr_type = AddressType(image, image_res.is_array);
    const bool as_2d = image.Is1DAs2D();

    IR::Inst* body1 = inst.Arg(2).Inst();
    IR::Inst* body2 = inst.Arg(3).Inst();
    IR::Inst* body3 = inst.Arg(4).Inst();
    IR::F32 body4 = IR::F32{inst.Arg(5)};
    const auto get_addr_reg = [&](u32 index) -> IR::F32 {
        if (index <= 3) {
            return IR::F32{body1->Arg(index)};
        }
        if (index >= 4 && index <= 7) {
            return IR::F32{body2->Arg(index - 4)};
        }
        if (index >= 8 && index <= 11) {
            return IR::F32{body3->Arg(index - 8)};
        }
        if (index == 12) {
            return body4;
        }
        UNREACHABLE();
    };
    u32 addr_reg = 0;

    // Load first address components as denoted in 8.2.4 VGPR Usage Sea Islands Series Instruction
    // Set Architecture
    const IR::Value offset = [&] -> IR::Value {
        if (!inst_info.has_offset) {
            return IR::U32{};
        }

        // The offsets are six-bit signed integers: X=[5:0], Y=[13:8], and Z=[21:16].
        IR::Value arg = get_addr_reg(addr_reg++);
        if (const IR::Inst* offset_inst = arg.TryInst()) {
            ASSERT(offset_inst->GetOpcode() == IR::Opcode::BitCastF32U32);
            arg = offset_inst->Arg(0);
        }

        const auto read = [&](u32 off) -> IR::U32 {
            if (arg.IsImmediate()) {
                const u32 imm =
                    arg.Type() == IR::Type::F32 ? std::bit_cast<u32>(arg.F32()) : arg.U32();
                const u16 comp = (imm >> off) & 0x3F;
                return ir.Imm32(s32(comp << 26) >> 26);
            }
            return ir.BitFieldExtract(IR::U32{arg}, ir.Imm32(off), ir.Imm32(6), true);
        };

        switch (addr_type) {
        case AmdGpu::ImageType::Color1D:
        case AmdGpu::ImageType::Color1DArray:
            return as_2d ? ir.CompositeConstruct(read(0), ir.Imm32(0u)) : IR::Value{read(0)};
        case AmdGpu::ImageType::Color2D:
        case AmdGpu::ImageType::Color2DMsaa:
        case AmdGpu::ImageType::Color2DArray:
        case AmdGpu::ImageType::Color2DMsaaArray:
        case AmdGpu::ImageType::Cube:
            return ir.CompositeConstruct(read(0), read(8));
        case AmdGpu::ImageType::Color3D:
            return ir.CompositeConstruct(read(0), read(8), read(16));
        default:
            UNREACHABLE();
        }
    }();
    // PS4Recomp: on a host whose sampler applies no LOD bias (Profile::needs_sampler_lod_bias) the
    // instruction adds the S# LOD_BIAS, where shadPS4 sets VkSamplerCreateInfo::mipLodBias: Vulkan
    // adds it to the implicit LOD and to an explicit one. Derivatives are scaled by 2^bias, which
    // moves the LOD they give by the bias; a gather reads one level and is not affected. The bias
    // is part of the specialization (SamplerSpecialization::lod_bias).
    const float sampler_bias = profile.needs_sampler_lod_bias ? sampler.LodBias() : 0.f;
    const IR::F32 instr_bias = inst_info.has_bias ? get_addr_reg(addr_reg++) : IR::F32{};
    const IR::F32 dref = inst_info.is_depth ? get_addr_reg(addr_reg++) : IR::F32{};
    const auto add_sampler_bias = [&](const IR::F32& value) -> IR::F32 {
        if (sampler_bias == 0.f || inst_info.is_gather) {
            return value;
        }
        if (value.IsEmpty()) {
            return ir.Imm32(sampler_bias);
        }
        return IR::F32{ir.FPAdd(value, ir.Imm32(sampler_bias))};
    };
    const float derivative_scale = std::exp2(sampler_bias);
    const auto get_derivative = [&](u32 index) -> IR::F32 {
        const IR::F32 d = get_addr_reg(index);
        if (derivative_scale == 1.f) {
            return d;
        }
        return IR::F32{ir.FPMul(d, ir.Imm32(derivative_scale))};
    };
    const auto [derivatives_dx, derivatives_dy] = [&] -> std::pair<IR::Value, IR::Value> {
        if (!inst_info.has_derivatives) {
            return {};
        }
        switch (addr_type) {
        case AmdGpu::ImageType::Color1D:
        case AmdGpu::ImageType::Color1DArray:
            // du/dx, du/dy
            addr_reg = addr_reg + 2;
            if (as_2d) {
                return {ir.CompositeConstruct(get_derivative(addr_reg - 2), ir.Imm32(0.f)),
                        ir.CompositeConstruct(get_derivative(addr_reg - 1), ir.Imm32(0.f))};
            }
            return {get_derivative(addr_reg - 2), get_derivative(addr_reg - 1)};
        case AmdGpu::ImageType::Color2D:
        case AmdGpu::ImageType::Color2DMsaa:
        case AmdGpu::ImageType::Color2DArray:
        case AmdGpu::ImageType::Color2DMsaaArray:
        case AmdGpu::ImageType::Cube:
            // (du/dx, dv/dx), (du/dy, dv/dy)
            addr_reg = addr_reg + 4;
            return {ir.CompositeConstruct(get_derivative(addr_reg - 4), get_derivative(addr_reg - 3)),
                    ir.CompositeConstruct(get_derivative(addr_reg - 2), get_derivative(addr_reg - 1))};
        case AmdGpu::ImageType::Color3D:
            // (du/dx, dv/dx, dw/dx), (du/dy, dv/dy, dw/dy)
            addr_reg = addr_reg + 6;
            return {ir.CompositeConstruct(get_derivative(addr_reg - 6), get_derivative(addr_reg - 5),
                                          get_derivative(addr_reg - 4)),
                    ir.CompositeConstruct(get_derivative(addr_reg - 3), get_derivative(addr_reg - 2),
                                          get_derivative(addr_reg - 1))};
        default:
            UNREACHABLE();
        }
    }();

    const bool is_msaa = view_type == AmdGpu::ImageType::Color2DMsaa ||
                         view_type == AmdGpu::ImageType::Color2DMsaaArray;
    const bool explicit_lod = inst_info.has_lod || inst_info.force_level0;
    const bool can_guard =
        !cond.IsEmpty() && (is_msaa || inst_info.is_gather || (!inst_info.has_derivatives && explicit_lod));
    const IR::U1 sample_cond = can_guard ? cond : IR::U1{};
    const bool unnormalized = sampler.force_unnormalized || inst_info.is_unnormalized;
    const bool needs_dimentions = (!is_msaa && unnormalized) || (is_msaa && !unnormalized);
    const auto dimensions =
        needs_dimentions
            ? ir.ImageQueryDimension(handle, ir.Imm32(0u), ir.Imm1(false), inst_info, sample_cond)
            : IR::Value{};
    const auto get_coord = [&](u32 coord_idx, u32 dim_idx) -> IR::Value {
        const auto coord = get_addr_reg(coord_idx);
        if (is_msaa) {
            // For MSAA images preserve the unnormalized coord or manually unnormalize it
            if (unnormalized) {
                return ir.ConvertFToU(32, coord);
            } else {
                const auto dim =
                    ir.ConvertUToF(32, 32, IR::U32{ir.CompositeExtract(dimensions, dim_idx)});
                return ir.ConvertFToU(32, ir.FPMul(coord, dim));
            }
        }
        if (image.Is1DArrayAs2D() && dim_idx == 1) {
            // PS4Recomp: 1D array mapped to 2D height. Unnormalized slice index -> normalized Y coord.
            const auto height = ir.Imm32(float(u32(image.depth) + 1));
            const auto slice_center = ir.FPAdd(coord, ir.Imm32(0.5f));
            return ir.FPDiv(slice_center, height);
        }
        if (unnormalized) {
            // Normalize the coordinate for sampling, dividing by its corresponding dimension.
            const auto dim =
                ir.ConvertUToF(32, 32, IR::U32{ir.CompositeExtract(dimensions, dim_idx)});
            return ir.FPDiv(coord, dim);
        }
        return coord;
    };

    // Now we can load body components as noted in Table 8.9 Image Opcodes with Sampler
    const IR::Value coords = [&] -> IR::Value {
        switch (addr_type) {
        case AmdGpu::ImageType::Color1D: // x
            addr_reg = addr_reg + 1;
            if (as_2d) {
                return ir.CompositeConstruct(get_coord(addr_reg - 1, 0), ir.Imm32(0.5f));
            }
            return get_coord(addr_reg - 1, 0);
        case AmdGpu::ImageType::Color1DArray: // x, slice
            addr_reg = addr_reg + 2;
            if (as_2d) {
                // the slice is the 2D array's third coordinate (and dimension)
                return ir.CompositeConstruct(get_coord(addr_reg - 2, 0), ir.Imm32(0.5f),
                                             get_coord(addr_reg - 1, 2));
            }
            return ir.CompositeConstruct(get_coord(addr_reg - 2, 0), get_coord(addr_reg - 1, 1));
        case AmdGpu::ImageType::Color2D:      // x, y
        case AmdGpu::ImageType::Color2DMsaa:  // x, y
            addr_reg = addr_reg + 2;
            return ir.CompositeConstruct(get_coord(addr_reg - 2, 0), get_coord(addr_reg - 1, 1));
        case AmdGpu::ImageType::Color2DMsaaArray: // x, y, slice
            // PS4Recomp (FIX 38): a sample of a multisampled array is a fetch of sample 0 (like
            // Color2DMsaa); the slice is an index, never normalized: round it to the nearest layer.
            addr_reg = addr_reg + 3;
            return ir.CompositeConstruct(get_coord(addr_reg - 3, 0), get_coord(addr_reg - 2, 1),
                                         ir.ConvertFToU(32, ir.FPRoundEven(get_addr_reg(addr_reg - 1))));
        case AmdGpu::ImageType::Color2DArray: // x, y, slice
        case AmdGpu::ImageType::Cube:         // x, y, face
        case AmdGpu::ImageType::Color3D:      // x, y, z
            addr_reg = addr_reg + 3;
            return ir.CompositeConstruct(get_coord(addr_reg - 3, 0), get_coord(addr_reg - 2, 1),
                                         get_coord(addr_reg - 1, 2));
        default:
            UNREACHABLE();
        }
    }();

    ASSERT(!inst_info.has_lod || !inst_info.has_lod_clamp);
    const IR::F32 lod = add_sampler_bias(inst_info.has_lod        ? get_addr_reg(addr_reg++)
                                         : inst_info.force_level0 ? ir.Imm32(0.0f)
                                                                  : IR::F32{});
    // the implicit LOD of a sample without derivatives (with derivatives the scale applies)
    const IR::F32 bias = explicit_lod || inst_info.has_derivatives ? instr_bias
                                                                   : add_sampler_bias(instr_bias);
    const IR::F32 lod_clamp = inst_info.has_lod_clamp ? get_addr_reg(addr_reg++) : IR::F32{};

    auto texel = [&] -> IR::Value {
        if (is_msaa) {
            return ir.ImageRead(handle, coords, {}, ir.Imm32(0U), inst_info, sample_cond);
        }
        if (inst_info.is_gather) {
            if (inst_info.is_depth) {
                return ir.ImageGatherDref(handle, coords, offset, dref, inst_info, sample_cond);
            }
            return ir.ImageGather(handle, coords, offset, inst_info, sample_cond);
        }
        if (inst_info.has_derivatives) {
            return ir.ImageGradient(handle, coords, derivatives_dx, derivatives_dy, offset,
                                    lod_clamp, inst_info);
        }
        if (inst_info.is_depth) {
            if (explicit_lod) {
                return ir.ImageSampleDrefExplicitLod(handle, coords, dref, lod, offset, inst_info,
                                                     sample_cond);
            }
            return ir.ImageSampleDrefImplicitLod(handle, coords, dref, bias, offset, inst_info);
        }
        if (explicit_lod) {
            return ir.ImageSampleExplicitLod(handle, coords, lod, offset, inst_info, sample_cond);
        }
        return ir.ImageSampleImplicitLod(handle, coords, bias, offset, inst_info);
    }();

    auto converted = ApplyReadNumberConversionVec4(ir, texel, image.GetNumberConversion());
    if (sampler.force_degamma && image.GetNumberFmt() != AmdGpu::NumberFormat::Srgb) {
        converted = ApplyForceDegamma(ir, texel);
    }
    if (!post_ops.empty()) {
        converted = ConvertVariantRead(ir, texel, post_ops, sampler.force_degamma);
    }
    // PS4Recomp: the border color of the table, see CustomBorder
    if (const CustomBorder border{sampler, ta_bc_base};
        border.axes && !is_msaa && !inst_info.is_depth && !AmdGpu::IsInteger(image.GetNumberFmt()) &&
        (addr_type == AmdGpu::ImageType::Color2D || addr_type == AmdGpu::ImageType::Color2DArray)) {
        IR::U1 outside = ir.Imm1(false);
        for (u32 axis = 0; axis < 2; ++axis) {
            if (border.axes & (1u << axis)) {
                const IR::F32 c{ir.CompositeExtract(coords, axis)};
                outside = ir.LogicalOr(outside, ir.LogicalOr(ir.FPLessThan(c, ir.Imm32(0.f)),
                                                             ir.FPGreaterThan(c, ir.Imm32(1.f))));
            }
        }
        std::array<IR::Value, 4> comps;
        for (u32 i = 0; i < 4; ++i) {
            comps[i] = ir.Select(outside, ir.Imm32(std::bit_cast<float>(border.color[i])),
                                 IR::F32{ir.CompositeExtract(converted, i)});
        }
        converted = ir.CompositeConstruct(comps[0], comps[1], comps[2], comps[3]);
    }
    if (inst_info.is_d16 && !AmdGpu::IsInteger(image.GetNumberFmt())) {
        converted = HalfBitsVec4(ir, converted);
    }
    inst.ReplaceUsesWith(converted);
}

void PatchImageArgs(IR::Inst& inst, Info& info, const Profile& profile, u64 ta_bc_base,
                    IR::U1 cond = {}, std::span<const VariantPostOp> post_ops = {}) {
    const auto image_handle = inst.Arg(0);
    const auto binding_index = image_handle.U32() & 0xFFFF;
    const auto& image_res = info.images[binding_index];
    auto image = image_res.GetSharp(info);

    if (inst.GetOpcode() == IR::Opcode::ImageQueryDimensions) {
        // PS4Recomp: a 1D image read as 2D of height 1 answers as a 1D image: (width, 0, 0,
        // levels), (width, layers, 0, levels) for an array, where the 2D query gives (width, 1,
        // 0, levels) and (width, 1, layers, levels). Nothing to patch for the others.
        if (!image.Is1DAs2D()) {
            return;
        }
        IR::IREmitter ir{*inst.GetParent(), IR::Block::InstructionList::s_iterator_to(inst)};
        const IR::Value dims = ir.ImageQueryDimension(image_handle, IR::U32{inst.Arg(1)},
                                                      IR::U1{inst.Arg(2)},
                                                      inst.Flags<IR::TextureInstInfo>(), cond);
        const bool array = image.GetViewType(image_res.is_array) == AmdGpu::ImageType::Color2DArray;
        const IR::Value zero{ir.Imm32(0u)};
        inst.ReplaceUsesWith(ir.CompositeConstruct(
            ir.CompositeExtract(dims, 0), array ? ir.CompositeExtract(dims, 2) : zero,
            zero, ir.CompositeExtract(dims, 3)));
        return;
    }

    // Sample instructions must be handled separately using address register data.
    if (inst.GetOpcode() == IR::Opcode::ImageSampleRaw) {
        return PatchImageSampleArgs(inst, info, image_res, image, profile, ta_bc_base, cond, post_ops);
    }

    IR::IREmitter ir{*inst.GetParent(), IR::Block::InstructionList::s_iterator_to(inst)};
    auto inst_info = inst.Flags<IR::TextureInstInfo>();
    const auto view_type = image.GetViewType(image_res.is_array);
    // PS4Recomp: the address VGPRs follow the instruction's type; a 1D image read as 2D of height
    // 1 gets y = 0 (its one row; 0.5, the row's centre, for the float coordinates of a LOD query)
    const auto addr_type = AddressType(image, image_res.is_array);
    const bool as_2d = image.Is1DAs2D();
    const IR::Value row = inst.GetOpcode() == IR::Opcode::ImageQueryLod ? IR::Value{ir.Imm32(0.5f)}
                                                                        : IR::Value{ir.Imm32(0u)};

    // Now that we know the image type, adjust texture coordinate vector.
    IR::Inst* body = inst.Arg(1).Inst();
    const auto [coords, arg] = [&] -> std::pair<IR::Value, IR::Value> {
        switch (addr_type) {
        case AmdGpu::ImageType::Color1D: // x, [lod]
            if (as_2d) {
                return {ir.CompositeConstruct(body->Arg(0), row), body->Arg(1)};
            }
            return {body->Arg(0), body->Arg(1)};
        case AmdGpu::ImageType::Color1DArray: // x, slice, [lod]
            if (as_2d) {
                return {ir.CompositeConstruct(body->Arg(0), row, body->Arg(1)), body->Arg(2)};
            }
            return {ir.CompositeConstruct(body->Arg(0), body->Arg(1)), body->Arg(2)};
        case AmdGpu::ImageType::Color2D:      // x, y, [lod]
            return {ir.CompositeConstruct(body->Arg(0), body->Arg(1)), body->Arg(2)};
        case AmdGpu::ImageType::Color2DMsaa: // x, y. (sample is passed on different argument)
        {
            auto skip_lod = false;
            if (inst_info.has_lod) {
                const auto mipid = body->Arg(2);
                if (mipid.IsImmediate() && mipid.U32() == 0) {
                    // if image_x_mip refers to a MSAA image, and mipid is 0, it is safe to be
                    // skipped and fragid is taken from the next arg
                    LOG_WARNING(Render_Recompiler, "Encountered a _mip instruction with MSAA "
                                                   "image, and mipid is 0, skipping LoD");
                    inst_info.has_lod.Assign(false);
                    skip_lod = true;
                } else {
                    UNREACHABLE_MSG(
                        "Encountered a _mip instruction with MSAA image, and mipid is non-zero");
                }
            }
            return {ir.CompositeConstruct(body->Arg(0), body->Arg(1)), body->Arg(skip_lod ? 3 : 2)};
        }
        case AmdGpu::ImageType::Color2DArray:     // x, y, slice, [lod]
        case AmdGpu::ImageType::Color2DMsaaArray: // x, y, slice. (sample is passed on different
                                                  // argument)
        case AmdGpu::ImageType::Cube:             // x, y, face, [lod]
        case AmdGpu::ImageType::Color3D:          // x, y, z, [lod]
            return {ir.CompositeConstruct(body->Arg(0), body->Arg(1), body->Arg(2)), body->Arg(3)};
        default:
            UNREACHABLE_MSG("Unknown image type {}", view_type);
        }
    }();

    const auto has_ms = view_type == AmdGpu::ImageType::Color2DMsaa ||
                        view_type == AmdGpu::ImageType::Color2DMsaaArray;
    ASSERT(!inst_info.has_lod || !has_ms);
    // If we are binding a single mip level as fallback, drop the argument
    const auto lod =
        (inst_info.has_lod && image_res.mip_fallback_mode != MipStorageFallbackMode::ConstantIndex)
            ? IR::U32{arg}
            : IR::U32{};
    const auto ms = has_ms ? IR::U32{arg} : IR::U32{};

    const auto is_storage = image_res.is_written;
    if (inst.GetOpcode() == IR::Opcode::ImageRead) {
        auto texel = ir.ImageRead(image_handle, coords, lod, ms, inst_info, cond);
        if (is_storage) {
            // Storage image requires shader swizzle.
            texel = ApplySwizzle(ir, texel, image.DstSelect());
        }
        auto converted = post_ops.empty()
                             ? ApplyReadNumberConversionVec4(ir, texel, image.GetNumberConversion())
                             : ConvertVariantRead(ir, texel, post_ops, false);
        if (inst_info.is_d16 && !AmdGpu::IsInteger(image.GetNumberFmt())) {
            converted = HalfBitsVec4(ir, converted);
        }
        inst.ReplaceUsesWith(converted);
    } else {
        inst.SetArg(1, coords);
        if (inst.GetOpcode() == IR::Opcode::ImageWrite) {
            inst.SetArg(2, lod);
            inst.SetArg(3, ms);

            auto texel = inst.Arg(4);
            if (is_storage) {
                // Storage image requires shader swizzle.
                texel = ApplySwizzle(ir, texel, image.DstSelect().Inverse());
            }
            const auto converted =
                ApplyWriteNumberConversionVec4(ir, texel, image.GetNumberConversion());
            inst.SetArg(4, converted);
        }
    }
}

// PS4Recomp: image slots whose T# changes its specialization between draws. The Order: 1886's
// tile lighting (CS 0x64689600) and its lit vertex shaders read a T# slot pair per light from a
// descriptor area the game fills for the lights a draw has; the slots of the other lights keep
// the T#s of earlier uses (2D, 3D, cube and 2D MSAA images, some of them integer). Nearly every
// draw had another combination of slot types, each made a permutation, and past the renderer's
// cap of 48 the draws were skipped. The hardware reads the T# when an instruction runs; here such
// a slot gets one variant per specialization the program's permutations have seen in slots of
// its kind (SrtImageFlags): an image binding of its own that the SRT program fills only when the
// draw's T# has that specialization (SrtOp::SelectImageVariant), and a copy of each instruction
// reading the slot, of which the shader keeps the result of the variant the draw selected.
namespace {

struct VariantKeySharp {
    u32 key;
    std::array<u32, 8> sharp;
};

struct VariantSlot {
    bool invalid_seen = false; // a permutation or the draw has no valid T# in it
    bool was_variant = false;  // a permutation has variants of it
    std::vector<VariantKeySharp> keys; // the valid specializations seen, in the order seen
    bool group = false;
    u32 sel_dw = 0;
    std::vector<u32> dsts; // flatbuf dword 0 of each class of variants (LowerImageVariants)
};

struct ImageVariants {
    std::map<std::pair<u32, u32>, VariantSlot> slots; // (src, flags)
    std::vector<std::pair<u32, u32>> site_slot;       // per resource; first == ~0u: none
    std::map<u32, std::vector<VariantKeySharp>> variants; // flags -> the variants of such slots
};

ImageResource VariantSlotDesc(u32 src, u32 flags) {
    ImageResource desc{
        .is_depth = bool(flags & 1),
        .is_array = bool((flags >> 1) & 1),
        .is_r128 = bool((flags >> 2) & 1),
        .post_op = static_cast<SharpFetchPostOp>(flags >> 3),
    };
    desc.sharp_fetch.summary = SharpFetch<AmdGpu::Image>::Summary::SingleLoad;
    desc.sharp_fetch.offsets[0] = static_cast<SharpLocation>(src);
    return desc;
}

// The variant key (ImageVariantKey) of T# dwords read as `flags` says, as the SRT program
// computes it; 0: no valid T#.
u32 VariantKeyOf(const std::array<u32, 8>& sharp, u32 flags) {
    const ImageResource desc = VariantSlotDesc(0, flags);
    const struct {
        std::span<const u32> flattened_ud_buf;
    } view{sharp};
    const AmdGpu::Image image = desc.GetSharp(view);
    return image ? ImageVariantKey(desc, image) : 0;
}

void AddVariantKey(std::vector<VariantKeySharp>& keys, u32 key, const std::array<u32, 8>& sharp) {
    if (std::ranges::none_of(keys, [key](const VariantKeySharp& k) { return k.key == key; })) {
        keys.push_back({key, sharp});
    }
}

void AppendSrtOpList(Info& info, std::span<const u32> ops, u32 new_flat_dwords);

// PS4Recomp: T# slots read only under conditions the CPU can evaluate. The Order: 1886's tile
// lighting kernel reads light k's T# slots only if k < flat[659] (its light count) and bit k of
// flat[657] is set; the slots of the other lights hold stale T#s of earlier uses. The hardware
// never reads a T# whose instructions do not run, so such a slot is cleared (unbound) for a draw
// whose conditions are false (SrtOp::ClearUnless): its stale specialization neither makes
// permutations nor variants. Sound because every condition used is a function of flatbuf values
// alone, the same values the shader reads, and every IR value read from the slot's dwords ends
// in one of the image instructions under them.

// The flatbuf dword an IR value reads (a flattened ReadConst or a user data SGPR), if any.
std::optional<u32> FlatDwordOf(const IR::Value& v) {
    const IR::Inst* inst = v.TryInst();
    if (!inst) {
        return std::nullopt;
    }
    if (inst->GetOpcode() == IR::Opcode::ReadConst && inst->Flags<u32>() != 0) {
        return inst->Flags<u32>();
    }
    if (inst->GetOpcode() == IR::Opcode::GetUserData) {
        return static_cast<u32>(inst->Arg(0).ScalarReg());
    }
    return std::nullopt;
}

// SRT value ops pushing `v` (a U1 as 0 or 1); false if it is not a function of flatbuf values.
bool CompileSrtValue(const IR::Value& v, std::vector<u32>& ops, u32 depth) {
    constexpr size_t MaxOps = 256;
    if (depth > 24 || ops.size() > MaxOps) {
        return false;
    }
    const auto op = [&](SrtOp o) { ops.push_back(static_cast<u32>(o)); };
    const auto imm = [&](u32 x) {
        op(SrtOp::Imm);
        ops.push_back(x);
    };
    if (v.IsImmediate()) {
        if (v.Type() == IR::Type::U1) {
            imm(v.U1() ? 1 : 0);
            return true;
        }
        if (v.Type() == IR::Type::U32) {
            imm(v.U32());
            return true;
        }
        return false;
    }
    if (const auto dw = FlatDwordOf(v)) {
        op(SrtOp::LoadFlat);
        ops.push_back(*dw);
        return true;
    }
    const IR::Inst& inst = *v.Inst();
    const auto arg = [&](u32 i) { return CompileSrtValue(inst.Arg(i), ops, depth + 1); };
    const auto binary = [&](SrtOp o, bool swap = false) {
        if (!arg(swap ? 1 : 0) || !arg(swap ? 0 : 1)) {
            return false;
        }
        op(o);
        return true;
    };
    const auto negated = [&](bool ok) {
        if (ok) {
            imm(1);
            op(SrtOp::Xor);
        }
        return ok;
    };
    switch (inst.GetOpcode()) {
    case IR::Opcode::ConditionRef:
        return arg(0);
    case IR::Opcode::BitwiseAnd32:
    case IR::Opcode::LogicalAnd:
        return binary(SrtOp::And);
    case IR::Opcode::BitwiseOr32:
    case IR::Opcode::LogicalOr:
        return binary(SrtOp::Or);
    case IR::Opcode::BitwiseXor32:
    case IR::Opcode::LogicalXor:
        return binary(SrtOp::Xor);
    case IR::Opcode::IAdd32:
        return binary(SrtOp::Add);
    case IR::Opcode::ISub32:
        return binary(SrtOp::Sub);
    case IR::Opcode::IMul32:
        return binary(SrtOp::Mul);
    case IR::Opcode::ShiftLeftLogical32:
        return binary(SrtOp::Shl);
    case IR::Opcode::ShiftRightLogical32:
        return binary(SrtOp::Shr);
    case IR::Opcode::BitwiseNot32:
        if (!arg(0)) {
            return false;
        }
        op(SrtOp::Not);
        return true;
    case IR::Opcode::LogicalNot:
        return negated(arg(0));
    case IR::Opcode::BitFieldUExtract:
        if (!arg(0) || !arg(1) || !arg(2)) {
            return false;
        }
        op(SrtOp::BfeU);
        return true;
    case IR::Opcode::INotEqual32:
    case IR::Opcode::IEqual32: {
        // a != b: min(a ^ b, 1)
        if (!binary(SrtOp::Xor)) {
            return false;
        }
        imm(1);
        op(SrtOp::UMin);
        return inst.GetOpcode() == IR::Opcode::INotEqual32 || negated(true);
    }
    case IR::Opcode::ULessThan32:
        return binary(SrtOp::ULt);
    case IR::Opcode::UGreaterThan32:
        return binary(SrtOp::ULt, true);
    case IR::Opcode::UGreaterThanEqual32:
        return negated(binary(SrtOp::ULt));
    case IR::Opcode::ULessThanEqual32:
        return negated(binary(SrtOp::ULt, true));
    case IR::Opcode::SLessThan32:
        return binary(SrtOp::SLt);
    case IR::Opcode::SGreaterThan32:
        return binary(SrtOp::SLt, true);
    case IR::Opcode::SGreaterThanEqual32:
        return negated(binary(SrtOp::SLt));
    case IR::Opcode::SLessThanEqual32:
        return negated(binary(SrtOp::SLt, true));
    case IR::Opcode::SelectU1:
        // (c & a) | (!c & b)
        if (!arg(0) || !arg(1)) {
            return false;
        }
        op(SrtOp::And);
        if (!negated(arg(0)) || !arg(2)) {
            return false;
        }
        op(SrtOp::And);
        op(SrtOp::Or);
        return true;
    default:
        return false;
    }
}

// The conjuncts of a branch condition: a block reached only when it is true runs only if each is.
void Conjuncts(const IR::Value& v, std::vector<IR::Value>& out, u32 depth) {
    const IR::Inst* inst = v.TryInst();
    if (inst && depth < 24) {
        switch (inst->GetOpcode()) {
        case IR::Opcode::ConditionRef:
            return Conjuncts(inst->Arg(0), out, depth + 1);
        case IR::Opcode::LogicalAnd:
            Conjuncts(inst->Arg(0), out, depth + 1);
            return Conjuncts(inst->Arg(1), out, depth + 1);
        case IR::Opcode::SelectU1: // c ? a : false
            if (inst->Arg(2).IsImmediate() && !inst->Arg(2).U1()) {
                Conjuncts(inst->Arg(0), out, depth + 1);
                return Conjuncts(inst->Arg(1), out, depth + 1);
            }
            break;
        default:
            break;
        }
    }
    out.push_back(v);
}

// Whether every value read from flatbuf dword `inst` ends in an image instruction of `sites`
// (through the T# composites and the image handle); register writes left by the SSA rewrite do
// not read it.
bool OnlyFeedsSites(const IR::Inst& inst, const std::vector<const IR::Inst*>& sites, u32 depth) {
    if (depth > 8) {
        return false;
    }
    for (const IR::Use& use : inst.Uses()) {
        const IR::Inst& user = *use.user;
        switch (user.GetOpcode()) {
        case IR::Opcode::SetScalarRegister:
        case IR::Opcode::SetVectorRegister:
            continue;
        case IR::Opcode::CompositeConstructU32x2:
        case IR::Opcode::CompositeConstructU32x3:
        case IR::Opcode::CompositeConstructU32x4:
        case IR::Opcode::ImageHandle:
            if (!OnlyFeedsSites(user, sites, depth + 1)) {
                return false;
            }
            continue;
        default:
            if (std::ranges::find(sites, &user) == sites.end()) {
                return false;
            }
        }
    }
    return true;
}

// Appends SrtOp::ClearUnless for every T# slot read only under conditions of flatbuf values
// (see above); true if it appended any.
bool GuardImageSlots(const ResourceDiscoveryList& resources, Info& info,
                     const IR::BlockList& post_order) {
    // The control flow is not structured yet. A block runs only if each of its dominators ran;
    // a dominator whose one predecessor ends in a conditional branch is entered only along one
    // edge of it, so the branch condition (or its negation) held.
    IR::ComputeDominators(post_order);
    const auto conds_of = [](IR::Block* block, std::vector<IR::Value>& conjuncts) {
        for (IR::Block* d = block;; d = d->immediate_dominator) {
            if (d->imm_predecessors.size() == 1) {
                const IR::Block* p = d->imm_predecessors[0];
                if (p->imm_successors.size() == 2 && !p->branch_cond.IsEmpty() && p->cfg_block &&
                    p->cfg_block->branch_true && p->cfg_block->branch_false &&
                    p->cfg_block->branch_true != p->cfg_block->branch_false) {
                    const bool on_true = p->cfg_block->branch_true->ir_block == d;
                    if (on_true) {
                        Conjuncts(p->branch_cond, conjuncts, 0);
                    } else {
                        conjuncts.push_back(IR::Value{}); // marker: the negation follows
                        conjuncts.push_back(p->branch_cond);
                    }
                }
            }
            if (!d->immediate_dominator || d->immediate_dominator == d) {
                break;
            }
        }
    };
    // which resources read each flatbuf dword
    const u32 base_flat = info.srt_info.flattened_bufsize_dw;
    std::unordered_map<u32, std::vector<size_t>> readers;
    for (size_t i = 0; i < resources.size(); ++i) {
        for (const auto& sharp : resources[i].sharps) {
            for (u32 j = 0; j < sharp.num_dwords; ++j) {
                if (const auto dw = FlatDwordOf(sharp.dwords[j])) {
                    readers[*dw].push_back(i);
                }
            }
        }
    }
    // the image instructions of each slot (by its first dword) and its size
    std::map<u32, std::pair<u32, std::vector<const IR::Inst*>>> slots;
    for (size_t i = 0; i < resources.size(); ++i) {
        const IR::Inst& inst = *resources[i].user;
        if (!IsImageInstruction(inst)) {
            continue;
        }
        const auto fetch = ConstructSharpFetch<AmdGpu::Image>(resources[i].sharps[0]);
        if (fetch.summary != SharpFetch<AmdGpu::Image>::Summary::SingleLoad) {
            continue;
        }
        const u32 src = fetch.offsets[0];
        const u32 nd = inst.Flags<IR::TextureInstInfo>().is_r128 ? 4u : 8u;
        if (src + nd > base_flat) {
            continue;
        }
        auto& slot = slots[src];
        slot.first = std::max(slot.first, nd);
        slot.second.push_back(&inst);
    }
    // the instructions reading each flatbuf dword
    std::unordered_map<u32, std::vector<const IR::Inst*>> flat_reads;
    for (const IR::Block* block : post_order) {
        for (const IR::Inst& inst : *block) {
            if (const auto dw = FlatDwordOf(IR::Value{const_cast<IR::Inst*>(&inst)})) {
                flat_reads[*dw].push_back(&inst);
            }
        }
    }
    std::vector<u32> ops;
    for (const auto& [src, slot] : slots) {
        const auto& [nd, sites] = slot;
        // no other resource reads the slot's dwords
        bool alone = true;
        for (u32 d = src; d < src + nd && alone; ++d) {
            if (const auto it = readers.find(d); it != readers.end()) {
                alone = std::ranges::all_of(it->second, [&](size_t r) {
                    return std::ranges::find(sites, resources[r].user) != sites.end();
                });
            }
        }
        // nothing but those image instructions uses the values read from them
        for (u32 d = src; d < src + nd && alone; ++d) {
            if (const auto it = flat_reads.find(d); it != flat_reads.end()) {
                alone = std::ranges::all_of(it->second, [&](const IR::Inst* inst) {
                    return OnlyFeedsSites(*inst, sites, 0);
                });
            }
        }
        if (!alone) {
            continue;
        }
        // the OR over the sites of the AND of each site's conditions that the CPU can evaluate
        std::vector<std::vector<u32>> site_guards;
        for (const IR::Inst* site : sites) {
            std::vector<IR::Value> conjuncts;
            conds_of(site->GetParent(), conjuncts);
            std::vector<u32> guard;
            u32 terms = 0;
            for (size_t k = 0; k < conjuncts.size(); ++k) {
                std::vector<u32> term;
                const bool negate = conjuncts[k].IsEmpty();
                if (negate) {
                    ++k;
                }
                if (!CompileSrtValue(conjuncts[k], term, 0)) {
                    continue;
                }
                if (negate) {
                    term.insert(term.end(), {static_cast<u32>(SrtOp::Imm), 1u,
                                             static_cast<u32>(SrtOp::Xor)});
                }
                guard.insert(guard.end(), term.begin(), term.end());
                if (terms++ != 0) {
                    guard.push_back(static_cast<u32>(SrtOp::And));
                }
            }
            if (terms == 0) {
                site_guards.clear();
                break; // a site that may run in every draw
            }
            if (std::ranges::find(site_guards, guard) == site_guards.end()) {
                site_guards.push_back(std::move(guard));
            }
        }
        if (site_guards.empty()) {
            continue;
        }
        for (size_t k = 0; k < site_guards.size(); ++k) {
            ops.insert(ops.end(), site_guards[k].begin(), site_guards[k].end());
            if (k != 0) {
                ops.push_back(static_cast<u32>(SrtOp::Or));
            }
        }
        ops.insert(ops.end(), {static_cast<u32>(SrtOp::ClearUnless), src, nd});
    }
    if (ops.empty()) {
        return false;
    }
    LOG_INFO(Render_Recompiler, "{} of {} T# slots read only under flatbuf conditions",
             std::ranges::count(ops, static_cast<u32>(SrtOp::ClearUnless)), slots.size());
    AppendSrtOpList(info, ops, 0);
    return true;
}

// Which slots get variants: the sample and read sites of T#s the flatten pass's SRT program puts
// at a fixed flatbuf place, read only by samples and reads, of which the permutations in the pool
// (t_image_variant_pool, those made from the same SRT program) and this draw have seen more than
// one specialization, or one and also no valid T#, or that have variants in a permutation already,
// and all other such slots read with the same flags. Without a pool (the first permutation of a
// program) no slot gets variants.
void PlanImageVariants(const ResourceDiscoveryList& resources, const Info& info, ImageVariants& out) {
    out.site_slot.assign(resources.size(), {~0u, 0u});
    const auto* pool = t_image_variant_pool;
    if (!pool || pool->empty()) {
        return;
    }
    const u32 base_flat = info.srt_info.flattened_bufsize_dw;
    std::vector<u32> ineligible;
    for (size_t i = 0; i < resources.size(); ++i) {
        IR::Inst& inst = *resources[i].user;
        if (!IsImageInstruction(inst)) {
            continue;
        }
        const auto fetch = ConstructSharpFetch<AmdGpu::Image>(resources[i].sharps[0]);
        if (fetch.summary != SharpFetch<AmdGpu::Image>::Summary::SingleLoad) {
            continue;
        }
        const auto inst_info = inst.Flags<IR::TextureInstInfo>();
        const u32 src = fetch.offsets[0];
        if (src + (inst_info.is_r128 ? 4u : 8u) > base_flat) {
            continue;
        }
        const IR::Opcode op = inst.GetOpcode();
        if (op != IR::Opcode::ImageSampleRaw && op != IR::Opcode::ImageRead) {
            ineligible.push_back(src); // a write, atomic or query reads it as one image
            continue;
        }
        const u32 flags = SrtImageFlags(inst_info.is_depth, inst_info.is_array, inst_info.is_r128,
                                        u32(resources[i].sharps[0].post_op));
        out.site_slot[i] = {src, flags};
        out.slots[{src, flags}];
    }
    std::erase_if(out.slots, [&](const auto& s) {
        return std::ranges::find(ineligible, s.first.first) != ineligible.end();
    });
    if (out.slots.empty()) {
        return;
    }
    const auto& program = info.srt_info.program;
    const std::span<const u32> base_program(program.data(), program.empty() ? 0 : program.size() - 1);
    const auto see = [&](VariantSlot& slot, const std::array<u32, 8>& sharp, u32 flags) {
        const u32 key = VariantKeyOf(sharp, flags);
        if (key == 0) {
            slot.invalid_seen = true;
        } else {
            AddVariantKey(slot.keys, key, sharp);
        }
    };
    for (auto& [at, slot] : out.slots) {
        std::array<u32, 8> draw{};
        const u32 nd = (at.second >> 2) & 1 ? 4 : 8;
        std::copy_n(info.flattened_ud_buf.begin() + at.first, nd, draw.begin());
        see(slot, draw, at.second);
        for (const ImageVariantPool& p : *pool) {
            if (p.base_flat_dw != base_flat || !std::ranges::equal(p.base_program, base_program)) {
                continue;
            }
            for (const ImageVariantSeen& s : p.seen) {
                if (s.src == at.first && s.flags == at.second) {
                    see(slot, s.sharp, s.flags);
                    slot.was_variant |= s.variant;
                }
            }
        }
        if (slot.was_variant || slot.keys.size() >= 2 || (slot.keys.size() == 1 && slot.invalid_seen)) {
            out.variants[at.second];
        }
    }
    // Slots of one kind are alike (the per-light slots of one descriptor area): once one of them
    // changes, all get variants, so the program converges in one permutation per specialization
    // instead of one per slot and specialization.
    for (auto& [at, slot] : out.slots) {
        if (!out.variants.contains(at.second)) {
            continue;
        }
        slot.group = true;
        auto& variants = out.variants[at.second];
        for (const VariantKeySharp& k : slot.keys) {
            AddVariantKey(variants, k.key, k.sharp);
        }
    }
    std::erase_if(out.variants, [](const auto& v) { return v.second.empty(); });
    for (auto& [flags, variants] : out.variants) {
        std::ranges::sort(variants, {}, &VariantKeySharp::key);
    }
}

// Appends ops of any length to the SRT program (before its End); see AppendSrtOps.
void AppendSrtOpList(Info& info, std::span<const u32> ops, u32 new_flat_dwords) {
    auto& program = info.srt_info.program;
    if (!program.empty()) {
        ASSERT(program.back() == static_cast<u32>(SrtOp::End));
        program.pop_back();
    }
    program.insert(program.end(), ops.begin(), ops.end());
    program.push_back(static_cast<u32>(SrtOp::End));
    info.srt_info.flattened_bufsize_dw += new_flat_dwords;
}

// The image instruction of resource `site` becomes one copy per class of its slot's variants
// (ImageVariantClass: one image binding each, none for the FMask class, whose reads are the
// FMask constant), each guarded by its class holding the selected key and patched later with
// `clones`; a class of several keys converts what it reads as the selected one does
// (`post_ops`). False if the variants do not fit the stage's image slots: the caller binds the
// slot as one image.
bool LowerImageVariants(const ResourceDiscovery& resource, std::pair<u32, u32> at, Info& info,
                        Descriptors& descriptors, ImageVariants& variants,
                        std::vector<std::pair<IR::Inst*, IR::U1>>& clones,
                        std::unordered_map<const IR::Inst*, std::vector<VariantPostOp>>& post_ops) {
    VariantSlot& slot = variants.slots.at(at);
    const std::vector<VariantKeySharp>& list = variants.variants.at(at.second);
    const u32 n = static_cast<u32>(list.size());
    std::vector<u32> class_of(n);
    std::vector<u32> class_first; // the first key of each class
    for (u32 v = 0; v < n; ++v) {
        const u32 cls = ImageVariantClass(list[v].key);
        const auto it = std::ranges::find_if(
            class_first, [&](u32 f) { return ImageVariantClass(list[f].key) == cls; });
        class_of[v] = static_cast<u32>(it - class_first.begin());
        if (it == class_first.end()) {
            class_first.push_back(v);
        }
    }
    const u32 nc = static_cast<u32>(class_first.size());
    if (n > MaxImageVariantKeys || nc > MaxImageVariants ||
        std::ranges::all_of(list, [](const VariantKeySharp& k) { return k.key == ImageVariantKeyFmask; })) {
        std::string keys;
        for (const VariantKeySharp& k : list) {
            keys += fmt::format(" {:#x}", k.key);
        }
        LOG_ERROR(Render_Recompiler, "T# slot at flatbuf dword {}: {} image specializations (keys{}) "
                  "in {} classes, more than {} or {}, or FMask only; bound as one image", at.first,
                  n, keys, nc, MaxImageVariantKeys, MaxImageVariants);
        return false;
    }
    IR::Inst& inst = *resource.user;
    const auto inst_info = inst.Flags<IR::TextureInstInfo>();
    if (slot.dsts.empty()) {
        if (info.images.size() + nc > NUM_IMAGES ||
            info.srt_info.flattened_bufsize_dw + 1 + 8 * nc >= UNKNOWN_LOCATION) {
            LOG_ERROR(Render_Recompiler, "T# slot at flatbuf dword {}: no room for {} variants; "
                      "bound as one image", at.first, nc);
            return false;
        }
        slot.sel_dw = info.srt_info.flattened_bufsize_dw;
        for (u32 c = 0; c < nc; ++c) {
            slot.dsts.push_back(slot.sel_dw + 1 + 8 * c);
        }
        std::vector<u32> ops{static_cast<u32>(SrtOp::SelectImageVariant), at.first, at.second,
                             slot.sel_dw, n};
        for (u32 v = 0; v < n; ++v) {
            ops.push_back(list[v].key);
            ops.push_back(slot.dsts[class_of[v]]);
            info.variant_keys_seen.push_back({at.first, at.second, list[v].sharp, 1});
        }
        AppendSrtOpList(info, ops, 1 + 8 * nc);
        info.RefreshFlatBuf();
    }
    const bool is_sample = inst.GetOpcode() == IR::Opcode::ImageSampleRaw;
    u32 sampler_binding = 0;
    if (is_sample) {
        const auto& lod_prod = resource.sharps[1].post_op_data.lod_prod;
        sampler_binding = descriptors.Add(SamplerResource{
            .sharp_fetch = ConstructSharpFetch<AmdGpu::Sampler>(resource.sharps[1]),
            .post_op = resource.sharps[1].post_op,
            .post_op_tsharp_dw3_off =
                lod_prod.IsEmpty() ? UNKNOWN_LOCATION : SharpLocationFromSource(lod_prod.Inst()),
            .is_depth = bool(inst_info.is_depth),
        });
    }
    IR::IREmitter ir{*inst.GetParent(), IR::Block::InstructionList::s_iterator_to(inst)};
    IR::U32 selected = ir.ReadConst(ir.CompositeConstruct(ir.Imm32(0u), ir.Imm32(0u)), ir.Imm32(0u));
    selected.Inst()->SetFlags<u16>(static_cast<u16>(slot.sel_dw));
    std::vector<IR::U1> is_key;
    is_key.reserve(n);
    for (u32 v = 0; v < n; ++v) {
        is_key.push_back(ir.IEqual(selected, ir.Imm32(v)));
    }
    const IR::F32 zero = ir.Imm32(0.0f);
    std::array<IR::F32, 4> result{zero, zero, zero, zero};
    for (u32 c = 0; c < nc; ++c) {
        const VariantKeySharp& first = list[class_first[c]];
        IR::U1 hit = ir.Imm1(false);
        u16 subkeys = 0;
        for (u32 v = 0; v < n; ++v) {
            if (class_of[v] == c) {
                hit = ir.LogicalOr(hit, is_key[v]);
                subkeys |= u16(1u << ImageVariantSubkey(list[v].key));
            }
        }
        if (first.key == ImageVariantKeyFmask) {
            // the FMask path of PatchImageSharp: the identity FMask, no texture
            result[0] = IR::F32{ir.Select(hit, ir.BitCast<IR::F32>(ir.Imm32(0x76543210u)), result[0])};
            result[1] = IR::F32{ir.Select(hit, ir.BitCast<IR::F32>(ir.Imm32(0xfedcba98u)), result[1])};
            continue;
        }
        ImageResource image = VariantSlotDesc(slot.dsts[c], at.second);
        image.variant = static_cast<u8>(c);
        image.variant_src = static_cast<SharpLocation>(at.first);
        image.variant_subkeys = subkeys;
        const u32 image_binding = descriptors.Add(image);
        if (info.image_sharps.size() <= image_binding) {
            info.image_sharps.resize(image_binding + 1);
        }
        info.image_sharps[image_binding] = first.sharp;
        IR::Inst* clone = &*inst.GetParent()->PrependNewInst(
            IR::Block::InstructionList::s_iterator_to(inst), inst);
        clone->SetArg(0, ir.Imm32(is_sample ? (image_binding | sampler_binding << 16) : image_binding));
        clones.emplace_back(clone, hit);
        if (std::popcount(subkeys) > 1) {
            auto& ops = post_ops[clone];
            for (u32 v = 0; v < n; ++v) {
                if (class_of[v] == c) {
                    const u32 key = list[v].key;
                    ops.push_back({static_cast<AmdGpu::NumberConversion>((key >> 8) & 7),
                                   bool((key >> 5) & 1), is_key[v]});
                }
            }
        }
        for (u32 k = 0; k < 4; ++k) {
            result[k] = IR::F32{ir.Select(hit, ir.CompositeExtract(IR::Value{clone}, k), result[k])};
        }
    }
    inst.ReplaceUsesWith(ir.CompositeConstruct(result[0], result[1], result[2], result[3]));
    return true;
}

} // namespace

void ResourcePatchingPass(Shader::Info& info, const ResourceDiscoveryList& resources,
                          const Profile& profile, u64 ta_bc_base,
                          const IR::BlockList& post_order) {
    // PS4Recomp: slots read only under conditions of flatbuf values, cleared when those are false
    if (GuardImageSlots(resources, info, post_order)) {
        info.RefreshFlatBuf();
    }
    // PS4Recomp: the SRT program as the flatten pass made it, with those guards (LowerImageVariants
    // identifies slots in it across the permutations of the program)
    info.srt_base_size = static_cast<u32>(info.srt_info.program.size());
    info.srt_base_flat_dw = info.srt_info.flattened_bufsize_dw;
    ImageVariants image_variants;
    PlanImageVariants(resources, info, image_variants);
    const auto variant_slot = [&](size_t i) -> std::optional<std::pair<u32, u32>> {
        const auto at = image_variants.site_slot[i];
        if (at.first == ~0u || !image_variants.slots.contains(at) || !image_variants.slots.at(at).group) {
            return std::nullopt;
        }
        return at;
    };
    // Iterate over discovered resources and patch them after finding the sharp.
    // Pass 1: Track resource sharps
    Descriptors descriptors{info};
    // PS4Recomp: accesses through V#s loaded at run time become guest memory accesses
    boost::container::small_vector<bool, 32> lowered(resources.size(), false);
    boost::container::small_vector<size_t, 8> deferred;
    for (size_t i = 0; i < resources.size(); ++i) {
        const auto& usage = resources[i];
        IR::Inst& inst = *usage.user;
        if (IsBufferInstruction(inst)) {
            // ADDR64 accesses address guest memory through a 64-bit VGPR pointer: no binding
            // stands for them either
            const bool addr64 = inst.GetOpcode() != IR::Opcode::ReadConstBuffer &&
                                inst.Flags<IR::BufferInstInfo>().addr64;
            if (addr64 || !IsFlattenedSharp(usage.sharps[0])) {
                LowerDynamicBufferAccess(inst, info);
                lowered[i] = true;
                continue;
            }
            PatchBufferSharp(usage, info, descriptors, profile);
        } else if (IsImageInstruction(inst)) {
            if (variant_slot(i)) {
                continue; // LowerImageVariants, below
            }
            if (!PatchImageSharp(usage, info, descriptors, profile, true)) {
                deferred.push_back(i);
            }
        }
    }
    // PS4Recomp: reads through T#s the shader loads from a table at run time, once every buffer
    // has its binding (the table's); the others read the null image (PatchImageSharp)
    std::vector<std::pair<IR::Inst*, IR::U1>> table_clones;
    DynamicImageTables tables;
    tables.open_entries = profile.open_table_entries;
    for (const size_t i : deferred) {
        LowerDynamicImageTable(resources[i], info, descriptors, tables, table_clones, true);
    }
    for (const auto& [group, scans] : tables.group_scans) {
        if (scans.size() < 2) {
            continue;
        }
        u32 all = scans[0];
        for (size_t k = 1; k < scans.size(); ++k) {
            const u32 dst = info.srt_info.flattened_bufsize_dw;
            AppendSrtOps(info, {static_cast<u32>(SrtOp::MergeIndices), all, scans[k], dst},
                         1 + SrtMaxTableIndices);
            all = dst;
        }
        info.RefreshFlatBuf();
        // more indices together than a table may have entries: a table per scan
        if (info.flattened_ud_buf[all] <= PreferredImageTableEntries) {
            tables.group_union.emplace(group, all);
        }
    }
    for (const bool large : {false, true}) {
        tables.allow_large = large;
        for (const size_t i : deferred) {
            if (!lowered[i] &&
                LowerDynamicImageTable(resources[i], info, descriptors, tables, table_clones, false)) {
                lowered[i] = true;
            }
        }
    }
    for (const size_t i : deferred) {
        if (!lowered[i]) {
            PatchImageSharp(resources[i], info, descriptors, profile);
        }
    }
    // PS4Recomp: slots whose T# specialization changes between draws
    bool has_variants = false;
    std::unordered_map<const IR::Inst*, std::vector<VariantPostOp>> variant_post_ops;
    for (size_t i = 0; i < resources.size(); ++i) {
        if (const auto at = variant_slot(i)) {
            if (LowerImageVariants(resources[i], *at, info, descriptors, image_variants, table_clones,
                                   variant_post_ops)) {
                lowered[i] = true;
                has_variants = true;
            } else {
                PatchImageSharp(resources[i], info, descriptors, profile);
            }
        }
    }

    // Pass 2: Patch instruction args
    for (size_t i = 0; i < resources.size(); ++i) {
        const auto& usage = resources[i];
        IR::Inst& inst = *usage.user;
        if (lowered[i]) {
            continue;
        }
        if (IsBufferInstruction(inst)) {
            PatchBufferArgs(inst, info);
        } else if (IsImageInstruction(inst)) {
            PatchImageArgs(inst, info, profile, ta_bc_base);
        } else if (IsDataRingInstruction(inst)) {
            PatchGlobalDataShareAccess(inst, info, descriptors, profile);
        }
    }
    if (!info.image_tables.empty()) {
        info.PadTableEntries();
    }
    if (has_variants) {
        info.FillImageVariants();
    }
    for (const auto& [clone, cond] : table_clones) {
        const auto ops = variant_post_ops.find(clone);
        PatchImageArgs(*clone, info, profile, ta_bc_base, cond,
                       ops == variant_post_ops.end() ? std::span<const VariantPostOp>{} : ops->second);
    }
}

} // namespace Shader::Optimization
