// SPDX-FileCopyrightText: Copyright 2024-2026 shadPS4 Emulator Project
// SPDX-License-Identifier: GPL-2.0-or-later

#include "common/io_file.h"
#include "common/path_util.h"
#include "core/emulator_settings.h"
#include "shader_recompiler/frontend/decode.h"
#include "shader_recompiler/frontend/fetch_shader.h"
#include "shader_recompiler/frontend/translate/translate.h"
#include "shader_recompiler/ir/passes/ir_passes.h"
#include "shader_recompiler/info.h"
#include "shader_recompiler/ir/attribute.h"
#include "shader_recompiler/ir/condition.h"
#include "shader_recompiler/ir/reg.h"
#include "shader_recompiler/ir/reinterpret.h"
#include "shader_recompiler/profile.h"
#include "shader_recompiler/runtime_info.h"
#include "video_core/amdgpu/resource.h"

#include <algorithm>
#include <numbers>
#include <magic_enum/magic_enum.hpp>

namespace Shader::Gcn {

static IR::VectorReg IterateBarycentrics(const RuntimeInfo& runtime_info, auto&& set_attribute) {
    if (runtime_info.hw_stage != HwStage::Fragment) {
        return IR::VectorReg::V0;
    }
    u32 dst_vreg{};
    const auto addr_flags = runtime_info.hw.fs.addr_flags;
    if (addr_flags.persp_sample_ena) {
        set_attribute(dst_vreg++, IR::Attribute::BaryCoordSmoothSample, 0); // I
        set_attribute(dst_vreg++, IR::Attribute::BaryCoordSmoothSample, 1); // J
    }
    if (addr_flags.persp_center_ena) {
        set_attribute(dst_vreg++, IR::Attribute::BaryCoordSmooth, 0); // I
        set_attribute(dst_vreg++, IR::Attribute::BaryCoordSmooth, 1); // J
    }
    if (addr_flags.persp_centroid_ena) {
        set_attribute(dst_vreg++, IR::Attribute::BaryCoordSmoothCentroid, 0); // I
        set_attribute(dst_vreg++, IR::Attribute::BaryCoordSmoothCentroid, 1); // J
    }
    if (addr_flags.persp_pull_model_ena) {
        set_attribute(dst_vreg++, IR::Attribute::BaryCoordPullModel, 0); // I/W
        set_attribute(dst_vreg++, IR::Attribute::BaryCoordPullModel, 1); // J/W
        set_attribute(dst_vreg++, IR::Attribute::BaryCoordPullModel, 2); // 1/W
    }
    if (addr_flags.linear_sample_ena) {
        set_attribute(dst_vreg++, IR::Attribute::BaryCoordNoPerspSample, 0); // I
        set_attribute(dst_vreg++, IR::Attribute::BaryCoordNoPerspSample, 1); // J
    }
    if (addr_flags.linear_center_ena) {
        set_attribute(dst_vreg++, IR::Attribute::BaryCoordNoPersp, 0); // I
        set_attribute(dst_vreg++, IR::Attribute::BaryCoordNoPersp, 1); // J
    }
    if (addr_flags.linear_centroid_ena) {
        set_attribute(dst_vreg++, IR::Attribute::BaryCoordNoPerspCentroid, 0); // I
        set_attribute(dst_vreg++, IR::Attribute::BaryCoordNoPerspCentroid, 1); // J
    }
    if (addr_flags.line_stipple_tex_ena) {
        ++dst_vreg;
    }
    return IR::VectorReg(dst_vreg);
}

static s8 UdRegFromShOffset(u16 sgpr_offset, HwStage hw_stage) {
    static constexpr std::array indirect_sgpr_offsets{0u, 0x4cu, 0u, 0xccu, 0u, 0x14cu};
    if (sgpr_offset) {
        const u32 ud_reg = sgpr_offset - indirect_sgpr_offsets[u32(hw_stage)];
        ASSERT_MSG(ud_reg < 16, "Out of bounds indirect SGPR copy");
        return ud_reg;
    }
    return -1;
}

Translator::Translator(Info& info_, const RuntimeInfo& runtime_info_, const Profile& profile_)
    : info{info_}, runtime_info{runtime_info_}, profile{profile_},
      next_vgpr_num{runtime_info.props.num_allocated_vgprs} {
    IterateBarycentrics(runtime_info, [this](u32 vreg, IR::Attribute attrib, u32) {
        vgpr_to_interp[vreg] = attrib;
    });
}

IR::Inst* Translator::EmitPrologue(IR::Block* first_block, u32 absent_from) {
    ir = IR::IREmitter(*first_block, first_block->begin());

    ir.Prologue();
    IR::Inst* started = nullptr;
    if (absent_from != 0) {
        const IR::U1 is_started = ir.ILessThan(ir.LaneId(), ir.Imm32(absent_from), false);
        started = is_started.Inst();
        ir.SetExec(is_started);
    } else {
        ir.SetExec(ir.Imm1(true));
    }

    // Initialize user data.
    IR::ScalarReg dst_sreg = IR::ScalarReg::S0;
    for (u32 i = 0; i < runtime_info.props.num_user_data; i++) {
        ir.SetScalarReg(dst_sreg, ir.GetUserData(dst_sreg));
        ++dst_sreg;
    }

    IR::VectorReg dst_vreg = IR::VectorReg::V0;
    switch (info.sw_stage) {
    case SwStage::Vertex: {
        const s8 base_vertex_sgpr =
            UdRegFromShOffset(runtime_info.sw.vs.vertex_sgpr_offset, info.hw_stage);
        if (base_vertex_sgpr != -1) {
            ir.SetScalarReg(IR::ScalarReg(base_vertex_sgpr),
                            ir.GetAttributeU32(IR::Attribute::BaseVertex));
        }
        const s8 base_instance_sgpr =
            UdRegFromShOffset(runtime_info.sw.vs.instance_sgpr_offset, info.hw_stage);
        if (base_instance_sgpr != -1) {
            ir.SetScalarReg(IR::ScalarReg(base_instance_sgpr),
                            ir.GetAttributeU32(IR::Attribute::BaseInstance));
        }

        const bool is_indirect = runtime_info.sw.vs.is_indirect;

        IR::U32 vertex_id = ir.GetAttributeU32(IR::Attribute::VertexId);
        if (is_indirect && (fetch_data.Empty() || fetch_data.vertex_offset_sgpr == -1)) {
            vertex_id = ir.ISub(vertex_id, ir.GetAttributeU32(IR::Attribute::BaseVertex));
        } else if (base_vertex_sgpr != -1) {
            ASSERT_MSG(fetch_data.vertex_offset_sgpr == base_vertex_sgpr,
                       "Fetch shader in indirect draw uses wrong base vertex");
        }

        IR::U32 instance_id = ir.GetAttributeU32(IR::Attribute::InstanceId);
        if (is_indirect && (fetch_data.Empty() || fetch_data.instance_offset_sgpr == -1)) {
            instance_id = ir.ISub(instance_id, ir.GetAttributeU32(IR::Attribute::BaseInstance));
        } else if (base_instance_sgpr != -1) {
            ASSERT_MSG(fetch_data.instance_offset_sgpr == base_instance_sgpr,
                       "Fetch shader in indirect draw uses wrong base instance");
        }

        // v0: vertex ID, always present
        ir.SetVectorReg(dst_vreg++, vertex_id);

        if (info.hw_stage == HwStage::Local) {
            // v1: rel patch ID
            if (runtime_info.props.num_input_vgprs > 0) {
                ir.SetVectorReg(dst_vreg++, ir.Imm32(0));
            }
            // v2: unknown
            if (runtime_info.props.num_input_vgprs > 1) {
                ++dst_vreg;
            }
        } else {
            // v1: instance ID, step rate 0
            if (runtime_info.props.num_input_vgprs > 0) {
                if (runtime_info.sw.vs.step_rate_0 != 0) {
                    ir.SetVectorReg(dst_vreg++,
                                    ir.IDiv(instance_id, ir.Imm32(runtime_info.sw.vs.step_rate_0)));
                } else {
                    ir.SetVectorReg(dst_vreg++, ir.Imm32(0));
                }
            }
            // v2: instance ID, step rate 1
            if (runtime_info.props.num_input_vgprs > 1) {
                if (runtime_info.sw.vs.step_rate_1 != 0) {
                    ir.SetVectorReg(dst_vreg++,
                                    ir.IDiv(instance_id, ir.Imm32(runtime_info.sw.vs.step_rate_1)));
                } else {
                    ir.SetVectorReg(dst_vreg++, ir.Imm32(0));
                }
            }
        }

        // v3: instance ID, plain
        if (runtime_info.props.num_input_vgprs > 2) {
            ir.SetVectorReg(dst_vreg++, instance_id);
        }
        break;
    }
    case SwStage::Fragment: {
        dst_vreg =
            IterateBarycentrics(runtime_info, [this](u32 vreg, IR::Attribute attrib, u32 comp) {
                if (profile.supports_amd_shader_explicit_vertex_parameter ||
                    profile.supports_fragment_shader_barycentric ||
                    profile.supports_expanded_vertex_params) {
                    ir.SetVectorReg(IR::VectorReg(vreg), ir.GetAttribute(attrib, comp));
                }
            });
        const auto addr_flags = runtime_info.hw.fs.addr_flags;
        const auto en_flags = runtime_info.hw.fs.en_flags;
        IR::U32 aa_mask;
        if (runtime_info.hw.fs.aa_mask_per_pixel) {
            const auto& masks = runtime_info.hw.fs.aa_mask;
            const IR::U32 x{ir.ConvertFToU(32, ir.GetAttribute(IR::Attribute::FragCoord, 0))};
            const IR::U32 y{ir.ConvertFToU(32, ir.GetAttribute(IR::Attribute::FragCoord, 1))};
            const IR::U32 row{ir.Select(ir.IEqual(ir.BitwiseAnd(y, ir.Imm32(1u)), ir.Imm32(0u)),
                                        ir.Imm32(u32{masks[0]} | (u32{masks[1]} << 16)),
                                        ir.Imm32(u32{masks[2]} | (u32{masks[3]} << 16)))};
            const IR::U32 offset{ir.ShiftLeftLogical(ir.BitwiseAnd(x, ir.Imm32(1u)), ir.Imm32(4u))};
            aa_mask = ir.BitFieldExtract(row, offset, ir.Imm32(16u));
            ir.Discard(ir.IEqual(aa_mask, ir.Imm32(0u)));
        }
        if (addr_flags.pos_x_float_ena) {
            if (en_flags.pos_x_float_ena) {
                ir.SetVectorReg(dst_vreg++, ir.GetAttribute(IR::Attribute::FragCoord, 0));
            } else {
                ir.SetVectorReg(dst_vreg++, ir.Imm32(0.0f));
            }
        }
        if (addr_flags.pos_y_float_ena) {
            if (en_flags.pos_y_float_ena) {
                ir.SetVectorReg(dst_vreg++, ir.GetAttribute(IR::Attribute::FragCoord, 1));
            } else {
                ir.SetVectorReg(dst_vreg++, ir.Imm32(0.0f));
            }
        }
        if (addr_flags.pos_z_float_ena) {
            if (en_flags.pos_z_float_ena) {
                ir.SetVectorReg(dst_vreg++, ir.GetAttribute(IR::Attribute::FragCoord, 2));
            } else {
                ir.SetVectorReg(dst_vreg++, ir.Imm32(0.0f));
            }
        }
        if (addr_flags.pos_w_float_ena) {
            if (en_flags.pos_w_float_ena) {
                ir.SetVectorReg(dst_vreg++,
                                ir.FPRecip(ir.GetAttribute(IR::Attribute::FragCoord, 3)));
            } else {
                ir.SetVectorReg(dst_vreg++, ir.Imm32(0.0f));
            }
        }
        if (addr_flags.front_face_ena) {
            if (en_flags.front_face_ena) {
                const IR::U1 front_face = ir.GetAttributeU1(IR::Attribute::IsFrontFace);
                if (runtime_info.hw.fs.front_face_all_bits) {
                    ir.SetVectorReg(dst_vreg++,
                                    IR::U32{ir.Select(front_face, ir.Imm32(1), ir.Imm32(0))});
                } else {
                    ir.SetVectorReg(dst_vreg++, IR::F32{ir.Select(front_face, ir.Imm32(1.0f),
                                                                  ir.Imm32(-1.0f))});
                }
            } else {
                ir.SetVectorReg(dst_vreg++, ir.Imm32(0));
            }
        }
        if (addr_flags.ancillary_ena) {
            if (en_flags.ancillary_ena) {
                ir.SetVectorReg(dst_vreg++, ir.GetAttributeU32(IR::Attribute::PackedAncillary));
            } else {
                ir.SetVectorReg(dst_vreg++, ir.Imm32(0));
            }
        }
        if (addr_flags.sample_coverage_ena) {
            if (en_flags.sample_coverage_ena) {
                const u32 num_samples = std::clamp<u32>(runtime_info.hw.fs.num_samples, 1U, 16U);
                IR::U32 coverage = ir.Imm32(1U);
                if (num_samples > 1) {
                    const u32 valid_samples = (1U << num_samples) - 1U;
                    coverage = ir.BitwiseAnd(ir.GetAttributeU32(IR::Attribute::SampleMask),
                                             ir.Imm32(valid_samples));
                }
                if (!aa_mask.IsEmpty()) {
                    coverage = ir.BitwiseAnd(coverage, aa_mask);
                }
                const IR::U1 is_helper = ir.GetAttributeU1(IR::Attribute::IsHelperInvocation);
                ir.SetVectorReg(dst_vreg++, IR::U32{ir.Select(is_helper, ir.Imm32(0U), coverage)});
            } else {
                ir.SetVectorReg(dst_vreg++, ir.Imm32(0));
            }
        }
        if (!aa_mask.IsEmpty()) {
            ir.SetAttribute(IR::Attribute::SampleMask, ir.BitCast<IR::F32>(aa_mask));
        }
        break;
    }
    case SwStage::TessellationControl: {
        ir.SetVectorReg(IR::VectorReg::V0, ir.GetAttributeU32(IR::Attribute::PrimitiveId));
        // Should be laid out like:
        // [0:8]: patch id within VGT
        // [8:12]: output control point id
        ir.SetVectorReg(IR::VectorReg::V1,
                        ir.GetAttributeU32(IR::Attribute::PackedHullInvocationInfo));

        if (runtime_info.sw.tcs.offchip_lds_enable) {
            // No off-chip tessellation has been observed yet. If this survives dead code elim,
            // revisit
            ir.SetScalarReg(dst_sreg++, ir.GetAttributeU32(IR::Attribute::OffChipLdsBase));
        }
        ir.SetScalarReg(dst_sreg++, ir.GetAttributeU32(IR::Attribute::TessFactorsBufferBase));

        break;
    }
    case SwStage::TessellationEval:
        ir.SetVectorReg(IR::VectorReg::V0,
                        ir.GetAttribute(IR::Attribute::TessellationEvaluationPointU));
        ir.SetVectorReg(IR::VectorReg::V1,
                        ir.GetAttribute(IR::Attribute::TessellationEvaluationPointV));
        // V2 is similar to PrimitiveID but not the same. It seems to only be used in
        // compiler-generated address calculations. Its probably the patch id within the
        // patches running locally on a given VGT (or CU, whichever is the granularity of LDS
        // memory)
        // Set to 0. See explanation in comment describing hull/domain passes
        ir.SetVectorReg(IR::VectorReg::V2, ir.Imm32(0u));
        // V3 is the actual PrimitiveID as intended by the shader author.
        ir.SetVectorReg(IR::VectorReg::V3, ir.GetAttributeU32(IR::Attribute::PrimitiveId));
        break;
    case SwStage::Compute:
        ir.SetVectorReg(dst_vreg++, ir.GetAttributeU32(IR::Attribute::LocalInvocationId, 0));
        ir.SetVectorReg(dst_vreg++, ir.GetAttributeU32(IR::Attribute::LocalInvocationId, 1));
        ir.SetVectorReg(dst_vreg++, ir.GetAttributeU32(IR::Attribute::LocalInvocationId, 2));

        if (runtime_info.hw.cs.tgid_enable[0]) {
            ir.SetScalarReg(dst_sreg++, ir.GetAttributeU32(IR::Attribute::WorkgroupId, 0));
        }
        if (runtime_info.hw.cs.tgid_enable[1]) {
            ir.SetScalarReg(dst_sreg++, ir.GetAttributeU32(IR::Attribute::WorkgroupId, 1));
        }
        if (runtime_info.hw.cs.tgid_enable[2]) {
            ir.SetScalarReg(dst_sreg++, ir.GetAttributeU32(IR::Attribute::WorkgroupId, 2));
        }
        break;
    case SwStage::Geometry:
        // The GS wave receives one ES vertex offset per input primitive vertex in V0-V6, with
        // the primitive id in V2. The offset count is a property of the input primitive type;
        // adjacency primitives carry up to 6 vertices.
        switch (runtime_info.hw.gs.in_primitive) {
        case AmdGpu::PrimitiveType::AdjTriangleList:
        case AmdGpu::PrimitiveType::AdjTriangleStrip:
            ir.SetVectorReg(IR::VectorReg::V6, ir.Imm32(5u)); // vertex 5
            ir.SetVectorReg(IR::VectorReg::V5, ir.Imm32(4u)); // vertex 4
            [[fallthrough]];
        case AmdGpu::PrimitiveType::AdjLineList:
        case AmdGpu::PrimitiveType::AdjLineStrip:
            ir.SetVectorReg(IR::VectorReg::V4, ir.Imm32(3u)); // vertex 3
            [[fallthrough]];
        case AmdGpu::PrimitiveType::TriangleList:
        case AmdGpu::PrimitiveType::TriangleStrip:
        case AmdGpu::PrimitiveType::RectList:
            ir.SetVectorReg(IR::VectorReg::V3, ir.Imm32(2u)); // vertex 2
            [[fallthrough]];
        case AmdGpu::PrimitiveType::LineList:
        case AmdGpu::PrimitiveType::LineStrip:
            ir.SetVectorReg(IR::VectorReg::V1, ir.Imm32(1u)); // vertex 1
            [[fallthrough]];
        default:
            ir.SetVectorReg(IR::VectorReg::V0, ir.Imm32(0u)); // vertex 0
            break;
        }
        ir.SetVectorReg(IR::VectorReg::V2, ir.GetAttributeU32(IR::Attribute::PrimitiveId));
        break;
    default:
        UNREACHABLE_MSG("Unknown shader stage");
    }
    return started;
}

IR::VectorReg Translator::GetScratchVgpr(u32 offset) {
    const auto [it, is_new] = vgpr_map.try_emplace(offset);
    if (is_new) {
        ASSERT_MSG(next_vgpr_num < 256, "Out of VGPRs");
        const auto new_vgpr = static_cast<IR::VectorReg>(next_vgpr_num++);
        it->second = new_vgpr;
    }
    return it->second;
}

template <typename T>
T Translator::GetSrc(const InstOperand& operand) {
    constexpr bool is_float = std::is_same_v<T, IR::F32>;

    const auto get_imm = [&](auto value) -> T {
        if constexpr (is_float) {
            return ir.Imm32(std::bit_cast<float>(value));
        } else {
            return ir.Imm32(std::bit_cast<u32>(value));
        }
    };

    T value{};
    switch (operand.field) {
    case OperandField::ScalarGPR:
        value = ir.GetScalarReg<T>(IR::ScalarReg(operand.code));
        break;
    case OperandField::VectorGPR:
        if (!operand.dpp) {
            value = ir.GetVectorReg<T>(IR::VectorReg(operand.code));
        } else if constexpr (is_float) {
            value = ir.BitCast<IR::F32>(GetSrcVgpr(operand));
        } else {
            value = GetSrcVgpr(operand);
        }
        break;
    case OperandField::ConstZero:
        value = get_imm(0U);
        break;
    case OperandField::SignedConstIntPos:
        value = get_imm(operand.code - SignedConstIntPosMin + 1);
        break;
    case OperandField::SignedConstIntNeg:
        value = get_imm(-s32(operand.code) + SignedConstIntNegMin - 1);
        break;
    case OperandField::LiteralConst:
        value = get_imm(operand.code);
        break;
    case OperandField::ConstFloatPos_1_0:
        value = get_imm(1.f);
        break;
    case OperandField::ConstFloatPos_0_5:
        value = get_imm(0.5f);
        break;
    case OperandField::ConstFloatPos_2_0:
        value = get_imm(2.0f);
        break;
    case OperandField::ConstFloatPos_4_0:
        value = get_imm(4.0f);
        break;
    case OperandField::ConstFloatNeg_0_5:
        value = get_imm(-0.5f);
        break;
    case OperandField::ConstFloatNeg_1_0:
        value = get_imm(-1.0f);
        break;
    case OperandField::ConstFloatNeg_2_0:
        value = get_imm(-2.0f);
        break;
    case OperandField::ConstFloatNeg_4_0:
        value = get_imm(-4.0f);
        break;
    case OperandField::Inv2Pi:
        value = get_imm(static_cast<float>(1.0f / (2.0f * std::numbers::pi)));
        break;
    case OperandField::Sdwa:
        UNREACHABLE_MSG("unhandled SDWA");
    case OperandField::Dpp:
        UNREACHABLE_MSG("unhandled DPP");
    case OperandField::VccLo:
        if constexpr (is_float) {
            value = ir.BitCast<IR::F32>(ir.GetVccLo());
        } else {
            value = ir.GetVccLo();
        }
        break;
    case OperandField::VccHi:
        if constexpr (is_float) {
            value = ir.BitCast<IR::F32>(ir.GetVccHi());
        } else {
            value = ir.GetVccHi();
        }
        break;
    case OperandField::M0:
        if constexpr (is_float) {
            value = ir.BitCast<IR::F32>(ir.GetM0());
        } else {
            value = ir.GetM0();
        }
        break;
    case OperandField::Scc:
        if constexpr (is_float) {
            UNREACHABLE();
        } else {
            value = IR::U32{ir.Select(ir.GetScc(), ir.Imm32(1u), ir.Imm32(0u))};
        }
        break;
    case OperandField::ExecLo:
        if constexpr (is_float) {
            value = ir.BitCast<IR::F32>(
                IR::U32{ir.CompositeExtract(ir.UnpackUint2x32(ir.Ballot(ir.GetExec())), 0)});
        } else {
            value = IR::U32{ir.CompositeExtract(ir.UnpackUint2x32(ir.Ballot(ir.GetExec())), 0)};
        }
        break;
    case OperandField::ExecHi:
        if constexpr (is_float) {
            value = ir.BitCast<IR::F32>(
                IR::U32{ir.CompositeExtract(ir.UnpackUint2x32(ir.Ballot(ir.GetExec())), 1)});
        } else {
            value = IR::U32{ir.CompositeExtract(ir.UnpackUint2x32(ir.Ballot(ir.GetExec())), 1)};
        }
        break;
    default:
        UNREACHABLE_MSG("Unexpected operand: {}", std::to_underlying(operand.field));
    }

    // SDWA source select: operate on a byte or word of the register (zero- or sign-extended;
    // a selected word of a float operand is a half float).
    if (const u32 sel = static_cast<u32>(operand.sdwa_sel); sel < static_cast<u32>(SdwaSelector::Dword)) {
        const u32 offset = sel < 4 ? sel * 8 : (sel - 4) * 16;
        const u32 count = sel < 4 ? 8 : 16;
        if constexpr (is_float) {
            const IR::U32 bits{ir.BitCast<IR::U32>(value)};
            if (count == 16) {
                value = IR::F32{ir.CompositeExtract(
                    ir.Unpack2x16(AmdGpu::NumberFormat::Float,
                                  ir.BitFieldExtract(bits, ir.Imm32(offset), ir.Imm32(16))),
                    0)};
            } else {
                value = ir.BitCast<IR::F32>(ir.BitFieldExtract(bits, ir.Imm32(offset), ir.Imm32(count),
                                                               operand.input_modifier.sext));
            }
        } else {
            value = ir.BitFieldExtract(value, ir.Imm32(offset), ir.Imm32(count),
                                       operand.input_modifier.sext);
        }
    }

    if constexpr (is_float) {
        if (operand.input_modifier.abs) {
            value = ir.FPAbs(value);
        }
        if (operand.input_modifier.neg) {
            value = ir.FPNeg(value);
        }
    } else {
        if (operand.input_modifier.abs) {
            value = ir.BitwiseAnd(value, ir.Imm32(0x7FFFFFFFu));
        }
        if (operand.input_modifier.neg) {
            value = ir.BitwiseXor(value, ir.Imm32(0x80000000u));
        }
    }
    return value;
}

template IR::U32 Translator::GetSrc<IR::U32>(const InstOperand&);
template IR::F32 Translator::GetSrc<IR::F32>(const InstOperand&);

// PS4Recomp: the dword of a VGPR operand, of another lane of the quad with a DPP quad broadcast.
IR::U32 Translator::GetSrcVgpr(const InstOperand& operand) {
    const IR::U32 value = ir.GetVectorReg<IR::U32>(IR::VectorReg(operand.code));
    if (!operand.dpp || !operand.dpp->IsQuadBroadcast()) {
        return value;
    }
    return ir.QuadBroadcast(value, ir.Imm32(u32(operand.dpp->value & 3)));
}

template <typename T, bool is_signed>
T Translator::GetSrc16(const InstOperand& operand) {
    constexpr bool is_float = std::is_same_v<T, IR::F32>;

    const auto get_imm = [&](auto value) -> T {
        if constexpr (is_float) {
            return ir.Imm32(std::bit_cast<float>(value));
        } else {
            return ir.Imm32(std::bit_cast<u32>(value));
        }
    };

    const auto number_format = []() -> AmdGpu::NumberFormat {
        if constexpr (is_float) {
            return AmdGpu::NumberFormat::Float;
        } else {
            return AmdGpu::NumberFormat::Uint;
        }
    }();

    const auto bitcast_to_u = [&](auto value) -> IR::U32 {
        if constexpr (is_float) {
            return ir.BitCast<IR::U32>(value);
        } else {
            return value;
        }
    };

    const auto cast = [&](auto value) -> T {
        if constexpr (is_float) {
            return value;
        } else {
            return ir.BitFieldExtract(ir.BitCast<IR::U32>(value), ir.Imm32(0), ir.Imm32(16),
                                      is_signed);
        }
    };

    // PS4Recomp: SDWA selects the word instead of op_sel.
    const bool op_sel = operand.op_sel.op_sel || operand.sdwa_sel == SdwaSelector::Word1;
    if (static_cast<u32>(operand.sdwa_sel) < static_cast<u32>(SdwaSelector::Word0)) {
        LOG_ERROR(Render_Recompiler, "unhandled SDWA byte select of a 16-bit operand");
        info.translation_failed = true;
    }

    T value{};
    switch (operand.field) {
    case OperandField::ScalarGPR: {
        const auto f = ir.GetScalarReg<T>(IR::ScalarReg(operand.code));
        value = cast(IR::F32{
            ir.CompositeExtract(ir.Unpack2x16(number_format, bitcast_to_u(f)), op_sel ? 1 : 0)});
        break;
    }
    case OperandField::VectorGPR: {
        value = cast(IR::F32{ir.CompositeExtract(
            ir.Unpack2x16(number_format, GetSrcVgpr(operand)), op_sel ? 1 : 0)});
        break;
    }
    case OperandField::ConstZero:
        value = get_imm(0U);
        break;
    case OperandField::SignedConstIntPos:
        value = get_imm(operand.code - SignedConstIntPosMin + 1);
        break;
    case OperandField::SignedConstIntNeg:
        value = get_imm(-s32(operand.code) + SignedConstIntNegMin - 1);
        break;
    case OperandField::LiteralConst:
        // PS4Recomp: the literal of an F16 operand is an F16 value.
        if constexpr (is_float) {
            value = IR::F32{ir.CompositeExtract(ir.Unpack2x16(number_format, ir.Imm32(operand.code)), 0)};
        } else {
            value = get_imm(operand.code);
        }
        break;
    case OperandField::ConstFloatPos_1_0:
        value = get_imm(1.f);
        break;
    case OperandField::ConstFloatPos_0_5:
        value = get_imm(0.5f);
        break;
    case OperandField::ConstFloatPos_2_0:
        value = get_imm(2.0f);
        break;
    case OperandField::ConstFloatPos_4_0:
        value = get_imm(4.0f);
        break;
    case OperandField::ConstFloatNeg_0_5:
        value = get_imm(-0.5f);
        break;
    case OperandField::ConstFloatNeg_1_0:
        value = get_imm(-1.0f);
        break;
    case OperandField::ConstFloatNeg_2_0:
        value = get_imm(-2.0f);
        break;
    case OperandField::ConstFloatNeg_4_0:
        value = get_imm(-4.0f);
        break;
    case OperandField::Inv2Pi:
        value = get_imm(static_cast<float>(1.0f / (2.0f * std::numbers::pi)));
        break;
    case OperandField::Sdwa:
        LOG_ERROR(Render_Recompiler, "unhandled SDWA");
        value = get_imm(0U);
        break;
    case OperandField::Dpp:
        LOG_ERROR(Render_Recompiler, "unhandled DPP");
        value = get_imm(0U);
        break;
    case OperandField::VccLo:
        if constexpr (is_float) {
            value = IR::F32{
                ir.CompositeExtract(ir.Unpack2x16(number_format, ir.GetVccLo()), op_sel ? 1 : 0)};
        } else {
            value = cast(IR::F32{ir.CompositeExtract(
                ir.Unpack2x16(number_format, bitcast_to_u(ir.GetVccLo())), op_sel ? 1 : 0)});
        }
        break;
    case OperandField::VccHi:
        value = cast(IR::F32{
            ir.CompositeExtract(ir.Unpack2x16(number_format, ir.GetVccHi()), op_sel ? 1 : 0)});
        break;
    default:
        UNREACHABLE_MSG("Unexpected operand: {}", std::to_underlying(operand.field));
    }

    if constexpr (is_float) {
        if (operand.input_modifier.abs) {
            value = ir.FPAbs(value);
        }
        if (operand.input_modifier.neg) {
            value = ir.FPNeg(value);
        }
    } else {
        if (operand.input_modifier.abs) {
            value = ir.BitwiseAnd(value, ir.Imm32(0x7FFFFFFFu));
        }
        if (operand.input_modifier.neg) {
            value = ir.BitwiseXor(value, ir.Imm32(0x80000000u));
        }
    }
    return value;
}

template IR::U32 Translator::GetSrc16<IR::U32, false>(const InstOperand&);
template IR::U32 Translator::GetSrc16<IR::U32, true>(const InstOperand&);
template IR::F32 Translator::GetSrc16<IR::F32, false>(const InstOperand&);

IR::F32 Translator::GetSrcMix(const InstOperand& operand) {
    const auto get_imm = [&](auto value) -> IR::F32 {
        return ir.Imm32(std::bit_cast<float>(value));
    };

    const auto extract = [&](auto value) -> IR::F32 {
        const auto getter_u = [&]() {
            if constexpr (std::same_as<decltype(value), IR::ScalarReg>) {
                return ir.GetScalarReg<IR::U32>(value);
            } else {
                return ir.GetVectorReg<IR::U32>(value);
            }
        }();
        if (!operand.op_sel.op_sel_hi) {
            if constexpr (std::same_as<decltype(value), IR::ScalarReg>) {
                return ir.GetScalarReg<IR::F32>(value);
            } else {
                return ir.GetVectorReg<IR::F32>(value);
            }
        } else if (operand.op_sel.op_sel) {
            return IR::F32{
                ir.CompositeExtract(ir.Unpack2x16(AmdGpu::NumberFormat::Float, getter_u), 1)};
        } else {
            return IR::F32{
                ir.CompositeExtract(ir.Unpack2x16(AmdGpu::NumberFormat::Float, getter_u), 0)};
        }
    };

    IR::F32 value{};
    switch (operand.field) {
    case OperandField::ScalarGPR:
        value = extract(IR::ScalarReg(operand.code));
        break;
    case OperandField::VectorGPR:
        value = extract(IR::VectorReg(operand.code));
        break;
    case OperandField::ConstZero:
        value = get_imm(0U);
        break;
    case OperandField::SignedConstIntPos:
        value = get_imm(operand.code - SignedConstIntPosMin + 1);
        break;
    case OperandField::SignedConstIntNeg:
        value = get_imm(-s32(operand.code) + SignedConstIntNegMin - 1);
        break;
    case OperandField::LiteralConst:
        value = get_imm(operand.code);
        break;
    case OperandField::ConstFloatPos_1_0:
        value = get_imm(1.f);
        break;
    case OperandField::ConstFloatPos_0_5:
        value = get_imm(0.5f);
        break;
    case OperandField::ConstFloatPos_2_0:
        value = get_imm(2.0f);
        break;
    case OperandField::ConstFloatPos_4_0:
        value = get_imm(4.0f);
        break;
    case OperandField::ConstFloatNeg_0_5:
        value = get_imm(-0.5f);
        break;
    case OperandField::ConstFloatNeg_1_0:
        value = get_imm(-1.0f);
        break;
    case OperandField::ConstFloatNeg_2_0:
        value = get_imm(-2.0f);
        break;
    case OperandField::ConstFloatNeg_4_0:
        value = get_imm(-4.0f);
        break;
    case OperandField::VccLo: {
        if (!operand.op_sel.op_sel_hi) {
            value = ir.BitCast<IR::F32>(ir.GetVccLo());
        } else if (operand.op_sel.op_sel) {
            value = IR::F32{
                ir.CompositeExtract(ir.Unpack2x16(AmdGpu::NumberFormat::Float, ir.GetVccLo()), 1)};
        } else {
            value = IR::F32{
                ir.CompositeExtract(ir.Unpack2x16(AmdGpu::NumberFormat::Float, ir.GetVccLo()), 0)};
        }
        break;
    }
    case OperandField::VccHi:
        value = !operand.op_sel.op_sel_hi
                    ? IR::F32{ir.BitCast<IR::F32>(ir.GetVccHi())}
                    : IR::F32{ir.CompositeExtract(
                          ir.Unpack2x16(AmdGpu::NumberFormat::Float, ir.GetVccHi()),
                          operand.op_sel.op_sel ? 1 : 0)};
        break;
    case OperandField::M0:
        UNREACHABLE();
        break;
    case OperandField::Scc:
        UNREACHABLE();
        break;
    case OperandField::Inv2Pi:
        value = get_imm(static_cast<float>(1.0f / (2.0f * std::numbers::pi)));
        break;
    default:
        UNREACHABLE_MSG("Unexpected operand: {}", std::to_underlying(operand.field));
    }

    if (operand.input_modifier.neg_hi) {
        value = ir.FPAbs(value);
    }
    if (operand.input_modifier.neg) {
        value = ir.FPNeg(value);
    }
    return value;
}

template <typename T>
T Translator::GetSrc64(const InstOperand& operand) {
    constexpr bool is_float = std::is_same_v<T, IR::F64>;

    const auto get_imm = [&](auto value) -> T {
        if constexpr (is_float) {
            return ir.Imm64(std::bit_cast<double>(value));
        } else {
            return ir.Imm64(std::bit_cast<u64>(value));
        }
    };

    T value{};
    switch (operand.field) {
    case OperandField::ScalarGPR: {
        const auto value_lo = ir.GetScalarReg(IR::ScalarReg(operand.code));
        const auto value_hi = ir.GetScalarReg(IR::ScalarReg(operand.code + 1));
        if constexpr (is_float) {
            value = ir.PackDouble2x32(ir.CompositeConstruct(value_lo, value_hi));
        } else {
            value = ir.PackUint2x32(ir.CompositeConstruct(value_lo, value_hi));
        }
        break;
    }
    case OperandField::VectorGPR: {
        const auto value_lo = ir.GetVectorReg(IR::VectorReg(operand.code));
        const auto value_hi = ir.GetVectorReg(IR::VectorReg(operand.code + 1));
        if constexpr (is_float) {
            value = ir.PackDouble2x32(ir.CompositeConstruct(value_lo, value_hi));
        } else {
            value = ir.PackUint2x32(ir.CompositeConstruct(value_lo, value_hi));
        }
        break;
    }
    case OperandField::ConstZero:
        value = get_imm(0ULL);
        break;
    case OperandField::SignedConstIntPos:
        value = get_imm(s64(operand.code) - SignedConstIntPosMin + 1);
        break;
    case OperandField::SignedConstIntNeg:
        value = get_imm(-s64(operand.code) + SignedConstIntNegMin - 1);
        break;
    case OperandField::LiteralConst:
        if constexpr (is_float) {
            value = get_imm(u64(operand.code) << 32);
        } else {
            value = get_imm(u64(operand.code));
        }
        break;
    case OperandField::ConstFloatPos_1_0:
        value = get_imm(1.0);
        break;
    case OperandField::ConstFloatPos_0_5:
        value = get_imm(0.5);
        break;
    case OperandField::ConstFloatPos_2_0:
        value = get_imm(2.0);
        break;
    case OperandField::ConstFloatPos_4_0:
        value = get_imm(4.0);
        break;
    case OperandField::ConstFloatNeg_0_5:
        value = get_imm(-0.5);
        break;
    case OperandField::ConstFloatNeg_1_0:
        value = get_imm(-1.0);
        break;
    case OperandField::ConstFloatNeg_2_0:
        value = get_imm(-2.0);
        break;
    case OperandField::ConstFloatNeg_4_0:
        value = get_imm(-4.0);
        break;
    case OperandField::VccLo:
        if constexpr (is_float) {
            value = ir.PackDouble2x32(ir.CompositeConstruct(ir.GetVccLo(), ir.GetVccHi()));
        } else {
            value = ir.PackUint2x32(ir.CompositeConstruct(ir.GetVccLo(), ir.GetVccHi()));
        }
        break;
    case OperandField::ExecLo:
        if constexpr (is_float) {
            UNREACHABLE();
        } else {
            value = ir.Ballot(ir.GetExec());
        }
        break;
    default:
        UNREACHABLE_MSG("Unexpected operand: {}", std::to_underlying(operand.field));
    }

    if constexpr (is_float) {
        if (operand.input_modifier.abs) {
            value = ir.FPAbs(value);
        }
        if (operand.input_modifier.neg) {
            value = ir.FPNeg(value);
        }
    } else {
        // GCN VOP3 abs/neg modifier bits operate on the sign bit (bit 63 for
        // 64-bit values). Unpack, modify the high dword's bit 31, repack.
        if (operand.input_modifier.abs) {
            const auto unpacked = ir.UnpackUint2x32(value);
            const auto lo = IR::U32{ir.CompositeExtract(unpacked, 0)};
            const auto hi = IR::U32{ir.CompositeExtract(unpacked, 1)};
            const auto hi_abs = ir.BitwiseAnd(hi, ir.Imm32(0x7FFFFFFFu));
            value = ir.PackUint2x32(ir.CompositeConstruct(lo, hi_abs));
        }
        if (operand.input_modifier.neg) {
            const auto unpacked = ir.UnpackUint2x32(value);
            const auto lo = IR::U32{ir.CompositeExtract(unpacked, 0)};
            const auto hi = IR::U32{ir.CompositeExtract(unpacked, 1)};
            const auto hi_neg = ir.BitwiseXor(hi, ir.Imm32(0x80000000u));
            value = ir.PackUint2x32(ir.CompositeConstruct(lo, hi_neg));
        }
    }
    return value;
}

template IR::U64 Translator::GetSrc64<IR::U64>(const InstOperand&);
template IR::F64 Translator::GetSrc64<IR::F64>(const InstOperand&);

template <typename T, bool is_signed>
pk_type<T> Translator::GetSrcPk(const InstOperand& operand) {
    constexpr bool is_float = std::is_same_v<T, IR::F32>;

    const auto get_imm = [&](auto value) -> pk_type<T> {
        if constexpr (is_float) {
            auto imm = ir.Imm32(std::bit_cast<float>(value));
            return {operand.op_sel.op_sel ? ir.Imm32(0.f) : imm,
                    operand.op_sel.op_sel_hi ? ir.Imm32(0.f) : imm};
        } else {
            auto imm = ir.Imm32(std::bit_cast<u32>(value));
            return {operand.op_sel.op_sel ? ir.Imm32(0U) : imm,
                    operand.op_sel.op_sel_hi ? ir.Imm32(0U) : imm};
        }
    };

    constexpr auto number_format = [&]() {
        if constexpr (is_float) {
            return AmdGpu::NumberFormat::Float;
        } else {
            return AmdGpu::NumberFormat::Uint;
        }
    }();

    const auto cast = [&](auto value) -> T {
        if constexpr (is_float) {
            return value;
        } else {
            return ir.BitFieldExtract(ir.BitCast<IR::U32>(value), ir.Imm32(0), ir.Imm32(16),
                                      is_signed);
        }
    };

    const auto extract = [&](auto value) -> pk_type<T> {
        auto v_unpacked = ir.Unpack2x16(number_format, value);
        return {cast(IR::F32{ir.CompositeExtract(v_unpacked, operand.op_sel.op_sel)}),
                cast(IR::F32{ir.CompositeExtract(v_unpacked, operand.op_sel.op_sel_hi)})};
    };

    pk_type<T> value{};
    switch (operand.field) {
    case OperandField::ScalarGPR: {
        value = extract(ir.GetScalarReg<IR::U32>(IR::ScalarReg(operand.code)));
        break;
    }
    case OperandField::VectorGPR: {
        value = extract(ir.GetVectorReg<IR::U32>(IR::VectorReg(operand.code)));
        break;
    }
    case OperandField::ConstZero: {
        value = get_imm(0U);
        break;
    }
    case OperandField::SignedConstIntPos: {
        value = get_imm(operand.code - SignedConstIntPosMin + 1);
        break;
    }
    case OperandField::SignedConstIntNeg: {
        value = get_imm(-s32(operand.code) + SignedConstIntNegMin - 1);
        break;
    }
    case OperandField::LiteralConst: {
        value = get_imm(operand.code);
        break;
    }
    case OperandField::ConstFloatPos_1_0: {
        value = get_imm(1.f);
        break;
    }
    case OperandField::ConstFloatPos_0_5: {
        value = get_imm(0.5f);
        break;
    }
    case OperandField::ConstFloatPos_2_0: {
        value = get_imm(2.0f);
        break;
    }
    case OperandField::ConstFloatPos_4_0: {
        value = get_imm(4.0f);
        break;
    }
    case OperandField::ConstFloatNeg_0_5: {
        value = get_imm(-0.5f);
        break;
    }
    case OperandField::ConstFloatNeg_1_0: {
        value = get_imm(-1.0f);
        break;
    }
    case OperandField::ConstFloatNeg_2_0: {
        value = get_imm(-2.0f);
        break;
    }
    case OperandField::ConstFloatNeg_4_0: {
        value = get_imm(-4.0f);
        break;
    }
    case OperandField::Inv2Pi: {
        value = get_imm(1.0f / (2.0f * std::numbers::pi_v<float>));
        break;
    }
    case OperandField::VccLo:
        value = extract(ir.GetVccLo());
        break;
    case OperandField::VccHi:
        value = extract(ir.GetVccHi());
        break;
    default:
        UNREACHABLE_MSG("Unexpected operand: {}", std::to_underlying(operand.field));
    }

    if constexpr (is_float) {
        if (operand.input_modifier.neg) {
            value.first = ir.FPNeg(value.first);
        }
        if (operand.input_modifier.neg_hi) {
            value.second = ir.FPNeg(value.second);
        }
    } else {
        if (operand.input_modifier.neg) {
            value.first = ir.INeg(value.first);
        }
        if (operand.input_modifier.neg_hi) {
            value.second = ir.INeg(value.second);
        }
    }
    return value;
}

template pk_type<IR::U32> Translator::GetSrcPk<IR::U32, true>(const InstOperand&);
template pk_type<IR::U32> Translator::GetSrcPk<IR::U32, false>(const InstOperand&);
template pk_type<IR::F32> Translator::GetSrcPk<IR::F32, false>(const InstOperand&);

// SDWA destination select: writes a byte or word of the VGPR; the other bits are zeroed,
// sign-extended from the field or preserved (dst_unused).
void Translator::SetDstSdwa(const InstOperand& operand, const IR::U32& bits) {
    const u32 sel = static_cast<u32>(operand.sdwa_sel);
    const u32 offset = sel < 4 ? sel * 8 : (sel - 4) * 16;
    const u32 count = sel < 4 ? 8 : 16;
    const IR::VectorReg reg{operand.code};
    IR::U32 out;
    switch (operand.sdwa_dst) {
    case SdwaDstUnused::Preserve:
        out = IR::U32{ir.BitFieldInsert(ir.GetVectorReg(reg), bits, ir.Imm32(offset), ir.Imm32(count))};
        break;
    case SdwaDstUnused::Sext:
        out = IR::U32{ir.ShiftLeftLogical(ir.BitFieldExtract(bits, ir.Imm32(0), ir.Imm32(count), true),
                                          ir.Imm32(offset))};
        break;
    default:
        out = IR::U32{ir.ShiftLeftLogical(ir.BitFieldExtract(bits, ir.Imm32(0), ir.Imm32(count)),
                                          ir.Imm32(offset))};
        break;
    }
    ir.SetVectorReg(reg, out);
}

void Translator::SetDst(const InstOperand& operand, const IR::U32F32& value) {
    IR::U32F32 result = value;
    if (value.Type() == IR::Type::F32) {
        if (operand.output_modifier.multiplier != 0.f) {
            result = ir.FPMul(result, ir.Imm32(operand.output_modifier.multiplier));
        }
        if (operand.output_modifier.clamp) {
            if (runtime_info.props.dx10_clamp) {
                result = ir.FPSaturate(result);
            } else {
                result = ir.FPClamp(result, ir.Imm32(0.f), ir.Imm32(1.f));
            }
        }
    }

    if (const u32 sel = static_cast<u32>(operand.sdwa_sel);
        operand.field == OperandField::VectorGPR && sel < static_cast<u32>(SdwaSelector::Dword)) {
        IR::U32 bits;
        if (result.Type() == IR::Type::F32) {
            bits = sel >= static_cast<u32>(SdwaSelector::Word0)
                       ? IR::U32{ir.UConvert(32, ir.BitCast<IR::U16>(IR::F16{ir.FPConvert(16, IR::F32{result})}))}
                       : ir.BitCast<IR::U32>(IR::F32{result});
        } else {
            bits = IR::U32{result};
        }
        return SetDstSdwa(operand, bits);
    }

    switch (operand.field) {
    case OperandField::ScalarGPR:
        return ir.SetScalarReg(IR::ScalarReg(operand.code), result);
    case OperandField::VectorGPR:
        return ir.SetVectorReg(IR::VectorReg(operand.code), result);
    case OperandField::VccLo:
        return ir.SetVccLo(result);
    case OperandField::VccHi:
        return ir.SetVccHi(result);
    case OperandField::M0:
        return ir.SetM0(result);
    case OperandField::ExecLo:
    case OperandField::ExecHi: {
        // PS4Recomp: a 32-bit write of one half of EXEC (e.g. s_mov_b32 exec_lo, -1 then
        // exec_hi, -1 to enable every lane): each lane of that half takes its bit, the other
        // half keeps its EXEC. Done per lane, without a ballot: Metal simdgroups are 32 wide, so
        // InverseBallot of a 64-bit mask would test the low half in both simdgroups of a wave64.
        const IR::U32 bits = result.Type() == IR::Type::F32 ? ir.BitCast<IR::U32>(IR::F32{result})
                                                            : IR::U32{result};
        const bool lo_half = operand.field == OperandField::ExecLo;
        const IR::U32 lane = Lane64();
        const IR::U1 in_half = lo_half ? ir.ILessThan(lane, ir.Imm32(32u), false)
                                       : ir.IGreaterThanEqual(lane, ir.Imm32(32u), false);
        const IR::U1 bit = ir.INotEqual(
            ir.BitFieldExtract(bits, ir.BitwiseAnd(lane, ir.Imm32(31u)), ir.Imm32(1u)), ir.Imm32(0u));
        return ir.SetExec(IR::U1{ir.Select(in_half, bit, ir.GetExec())});
    }
    default:
        UNREACHABLE_MSG("Unknown field {}", u32(operand.field));
    }
}

// PS4Recomp: the GCN lane (0..63) of this invocation. A wave64 compute shader runs as two
// 32-wide Metal simdgroups, so its GCN lane is the workgroup-local index modulo 64; elsewhere
// the subgroup lane is the GCN lane.
IR::U32 Translator::Lane64() {
    const auto [x, y, z] = runtime_info.hw.cs.workgroup_size;
    if (info.hw_stage == HwStage::Compute && profile.subgroup_size < 64 && x * y * z > 32)
        return Optimization::ComputeWaveLane(ir);
    return ir.LaneId();
}

template <bool is_signed>
void Translator::SetDst16(const InstOperand& operand, const IR::U32F32& value) {
    IR::U32F32 result = value;
    if (value.Type() == IR::Type::F32) {
        if (operand.output_modifier.multiplier != 0.f) {
            result = ir.FPMul(result, ir.Imm32(operand.output_modifier.multiplier));
        }
        if (operand.output_modifier.clamp) {
            if (runtime_info.props.dx10_clamp) {
                result = ir.FPSaturate(result);
            } else {
                result = ir.FPClamp(result, ir.Imm32(0.f), ir.Imm32(1.f));
            }
        }
    } else {
        if (operand.output_modifier.clamp) {
            if constexpr (is_signed) {
                result = ir.SClamp(result, ir.Imm32(-32768), ir.Imm32(32767));
            } else {
                result = ir.UMin(result, ir.Imm32(0xFFFF));
            }
        }
    }

    const auto cast = [&](auto value) -> IR::U32 {
        if (value.Type() == IR::Type::F32) {
            return ir.UConvert(32, ir.BitCast<IR::U16>(IR::F16{ir.FPConvert(16, value)}));
        } else if (value.Type() == IR::Type::U32) {
            return value;
        } else {
            UNREACHABLE();
        }
    };

    // PS4Recomp: SDWA selects the destination word instead of op_sel.
    if (operand.field == OperandField::VectorGPR &&
        static_cast<u32>(operand.sdwa_sel) < static_cast<u32>(SdwaSelector::Dword)) {
        return SetDstSdwa(operand, cast(result));
    }

    const auto op_sel = operand.op_sel.op_sel;

    switch (operand.field) {
    case OperandField::ScalarGPR: {
        const auto prev_dst = ir.GetScalarReg<IR::U32>(IR::ScalarReg(operand.code));
        const auto result_16 = cast(result);
        const auto new_dst =
            ir.BitFieldInsert(prev_dst, result_16, ir.Imm32(op_sel ? 16 : 0), ir.Imm32(16));
        return ir.SetScalarReg(IR::ScalarReg(operand.code), new_dst);
    }
    case OperandField::VectorGPR: {
        const auto prev_dst = ir.GetVectorReg<IR::U32>(IR::VectorReg(operand.code));
        const auto result_16 = cast(result);
        const auto new_dst =
            ir.BitFieldInsert(prev_dst, result_16, ir.Imm32(op_sel ? 16 : 0), ir.Imm32(16));
        return ir.SetVectorReg(IR::VectorReg(operand.code), new_dst);
    }
    default:
        UNREACHABLE_MSG("Unexpected operand: {}", std::to_underlying(operand.field));
    }
}

template void Translator::SetDst16<false>(const InstOperand&, const IR::U32F32& value);
template void Translator::SetDst16<true>(const InstOperand&, const IR::U32F32& value);

void Translator::SetDst64(const InstOperand& operand, const IR::U64F64& value_raw) {
    IR::U64F64 value_untyped = value_raw;

    const bool is_float = value_raw.Type() == IR::Type::F64 || value_raw.Type() == IR::Type::F32;
    if (is_float) {
        if (operand.output_modifier.multiplier != 0.f) {
            value_untyped =
                ir.FPMul(value_untyped, ir.Imm64(f64(operand.output_modifier.multiplier)));
        }
        if (operand.output_modifier.clamp) {
            if (runtime_info.props.dx10_clamp) {
                value_untyped = ir.FPSaturate(value_untyped);
            } else {
                value_untyped = ir.FPClamp(value_untyped, ir.Imm32(0.f), ir.Imm32(1.f));
            }
        }
    }

    const auto split = [&] -> std::pair<IR::U32, IR::U32> {
        const IR::Value unpacked{is_float ? ir.UnpackDouble2x32(IR::F64{value_untyped})
                                          : ir.UnpackUint2x32(IR::U64{value_untyped})};
        const IR::U32 lo{ir.CompositeExtract(unpacked, 0U)};
        const IR::U32 hi{ir.CompositeExtract(unpacked, 1U)};
        return {lo, hi};
    };
    switch (operand.field) {
    case OperandField::ScalarGPR: {
        const auto [lo, hi] = split();
        ir.SetScalarReg(IR::ScalarReg(operand.code + 1), hi);
        ir.SetScalarReg(IR::ScalarReg(operand.code), lo);
        break;
    }
    case OperandField::VectorGPR: {
        const auto [lo, hi] = split();
        ir.SetVectorReg(IR::VectorReg(operand.code + 1), hi);
        ir.SetVectorReg(IR::VectorReg(operand.code), lo);
        break;
    }
    case OperandField::VccLo: {
        const auto [lo, hi] = split();
        ir.SetVccLo(lo);
        ir.SetVccHi(hi);
        break;
    }
    case OperandField::ExecLo:
        ir.SetExec(ir.InverseBallot(value_untyped));
        break;
    default:
        UNREACHABLE_MSG("Unexpected operand: {}", std::to_underlying(operand.field));
    }
}

template <typename T, bool is_signed>
void Translator::SetDstPk(const InstOperand& operand, const pk_type<T>& value) {
    pk_type<T> v = value;

    if constexpr (std::is_same_v<T, IR::F32>) {
        if (operand.output_modifier.clamp) {
            if (runtime_info.props.dx10_clamp) {
                v = {ir.FPSaturate(v.first), ir.FPSaturate(v.second)};
            } else {
                v = {ir.FPClamp(v.first, ir.Imm32(0.f), ir.Imm32(1.f)),
                     ir.FPClamp(v.second, ir.Imm32(0.f), ir.Imm32(1.f))};
            }
        }
    } else {
        if (operand.output_modifier.clamp) {
            if constexpr (is_signed) {
                auto lower = ir.Imm32(-32768);
                auto upper = ir.Imm32(32767);
                v = {ir.SClamp(v.first, lower, upper), ir.SClamp(v.second, lower, upper)};
            } else {
                auto imm = ir.Imm32(0xFFFF);
                v = {ir.UMin(v.first, imm), ir.UMin(v.second, imm)};
            }
        }
    }

    IR::U32 value_raw{};
    if constexpr (std::is_same_v<T, IR::F32>) {
        value_raw =
            ir.Pack2x16(AmdGpu::NumberFormat::Float, ir.CompositeConstruct(v.first, v.second));
    } else {
        value_raw = ir.Pack2x16(AmdGpu::NumberFormat::Uint,
                                ir.CompositeConstruct(ir.BitCast<IR::F32, IR::U32>(v.first),
                                                      ir.BitCast<IR::F32, IR::U32>(v.second)));
    }
    SetDst(operand, value_raw);
}

template void Translator::SetDstPk<IR::U32, false>(const InstOperand& operand,
                                                   const pk_type<IR::U32>& value);
template void Translator::SetDstPk<IR::U32, true>(const InstOperand& operand,
                                                  const pk_type<IR::U32>& value);
template void Translator::SetDstPk<IR::F32, false>(const InstOperand& operand,
                                                   const pk_type<IR::F32>& value);

void Translator::EmitFetch(const GcnInst& inst) {
    const auto code_sgpr_base = inst.src[0].code;

    info.has_fetch_shader = true;
    info.fetch_shader_sgpr_base = code_sgpr_base;
    ASSERT(ParseFetchShader(info, fetch_data));

    // PS4Recomp: an attribute Metal's vertex fetch cannot read (Gcn::IsVertexFetchable) makes the
    // whole fetch shader translate inline: its s_load / buffer_load instructions read the V#s and
    // the vertex buffers like any other buffer access (stride, offsets, bounds and number formats
    // as GCN applies them), and the vertex and instance offsets reach the loads through the fetch
    // shader's own adds of its offset SGPRs. Its V#s are part of the shader's specialization
    // (VsAttribSpecialization::fetchable before, BufferSpecialization after).
    // PS4Recomp: an LS or ES runs as a compute kernel (tessellation / geometry emulation), where
    // vertex attributes would need a compute stage-in descriptor, which Metal 4 does not have: its
    // fetch shader always translates inline.
    bool inline_fetch = EmulatorSettings.IsInlineFetchShader() || info.hw_stage == HwStage::Local ||
                        info.hw_stage == HwStage::Export;
    for (u32 i = 0; i < fetch_data.attributes.size(); ++i) {
        const auto sharp = fetch_data.attributes[i].GetSharp(info);
        const u8 problems = sharp ? VertexFetchProblems(sharp) : u8(0);
        if (problems != 0 && !inline_fetch) {
            info.fetch_inline_reason = problems;
            info.fetch_inline_attrib = u8(i);
            inline_fetch = true;
        }
    }
    if (inline_fetch) {
        info.has_fetch_shader = false;
        info.fetch_shader_inlined = true;
        fetch_data = {};
        // Translate fetch shader inline using regular buffer bindings.
        const auto* code = GetFetchShaderCode(info, code_sgpr_base);
        GcnCodeSlice slice(code, code + std::numeric_limits<u32>::max());
        GcnDecodeContext decoder;

        // Decode and save instructions
        while (!slice.atEnd()) {
            const auto sub_inst = decoder.decodeInstruction(slice);
            if (sub_inst.opcode == Opcode::S_SETPC_B64) {
                // Assume we're swapping back to the main shader.
                break;
            }
            TranslateInstruction(sub_inst);
        }
        return;
    }

    if (EmulatorSettings.IsDumpShaders()) {
        using namespace Common::FS;
        const auto dump_dir = GetUserPath(PathType::ShaderDir) / "dumps";
        if (!std::filesystem::exists(dump_dir)) {
            std::filesystem::create_directories(dump_dir);
        }
        const auto filename = fmt::format("vs_{:#018x}.fetch.bin", info.pgm_hash);
        const auto file = IOFile{dump_dir / filename, FileAccessMode::Create};
        const auto* code = GetFetchShaderCode(info, code_sgpr_base);
        file.WriteRaw<u8>(code, fetch_data.size);
    }

    for (u32 semantic = 0; semantic < fetch_data.attributes.size(); ++semantic) {
        const auto& attrib = fetch_data.attributes[semantic];
        const IR::Attribute attr{IR::Attribute::Param0 + semantic};
        IR::VectorReg dst_reg{attrib.dest_vgpr};

        // Read the V# of the attribute to figure out component number and type.
        const auto buffer = attrib.GetSharp(info);
        const auto values =
            ir.CompositeConstruct(ir.GetAttribute(attr, 0), ir.GetAttribute(attr, 1),
                                  ir.GetAttribute(attr, 2), ir.GetAttribute(attr, 3));
        const auto converted =
            IR::ApplyReadNumberConversionVec4(ir, values, buffer.GetNumberConversion());
        const auto swizzled = ApplySwizzle(ir, converted, buffer.DstSelect());
        for (u32 i = 0; i < attrib.num_elements; i++) {
            ir.SetVectorReg(dst_reg++, IR::F32{ir.CompositeExtract(swizzled, i)});
        }
    }
}

void Translator::LogMissingOpcode(const GcnInst& inst) {
    LOG_ERROR(Render_Recompiler, "Unknown opcode {} ({}, category = {})",
              magic_enum::enum_name(inst.opcode), u32(inst.opcode),
              magic_enum::enum_name(inst.category));
    info.translation_failed = true;
}

namespace {
// A uniform "skip if no lane is left" branch into whole quad mode, as fragment shaders end an
// alpha test:
//     s_andn2_b64 s[n:n+1], s[n:n+1], vcc   ; SCC = (s[n:n+1] != 0)
//     s_cbranch_scc0 end
//     s_wqm_b64 exec, s[n:n+1]              ; first instruction of the fall-through block
// On GCN no lane takes the branch while one lane is left, and the lanes that run on are all
// lanes of the quads with a live lane: a killed lane next to a live one runs the block as a
// helper (its loops, ballots and the derivatives of its neighbours included). The translation
// branches per lane, so such a lane must fall through exactly when its quad has a bit set, not
// when its own bit is set. Returns the S_WQM_B64 when the block ends this way.
const GcnInst* WqmExecBranch(IR::Condition cond, std::span<const GcnInst> inst_list,
                             const GcnInst* fall_through) {
    if (cond != IR::Condition::Scc0 || !fall_through || inst_list.size() < 2) {
        return nullptr;
    }
    const GcnInst& wqm = *fall_through;
    if (wqm.opcode != Opcode::S_WQM_B64 || wqm.dst[0].field != OperandField::ExecLo ||
        wqm.src[0].field != OperandField::ScalarGPR) {
        return nullptr;
    }
    // the instruction that set SCC from the mask, right before the branch
    const GcnInst& def = inst_list[inst_list.size() - 2];
    switch (def.opcode) {
    case Opcode::S_AND_B64:
    case Opcode::S_ANDN2_B64:
    case Opcode::S_OR_B64:
    case Opcode::S_ORN2_B64:
    case Opcode::S_XOR_B64:
    case Opcode::S_NAND_B64:
    case Opcode::S_NOR_B64:
    case Opcode::S_XNOR_B64:
        break;
    default:
        return nullptr;
    }
    if (def.dst[0].field != OperandField::ScalarGPR || def.dst[0].code != wqm.src[0].code) {
        return nullptr;
    }
    return &wqm;
}
} // namespace

void Translator::Translate(IR::Block* block, u32 start_pc, IR::Condition cond,
                           std::span<const GcnInst> inst_list, const GcnInst* fall_through) {
    if (inst_list.empty()) {
        return;
    }
    ir = IR::IREmitter{*block, block->begin()};
    pc = start_pc;
    for (const auto& inst : inst_list) {
        pc += inst.length;

        // A resolved jump table's load: its value is only used by the S_SETPC_B64, which the
        // control flow graph turned into compares on the slot offset.
        if (!skipped_loads.empty() &&
            std::ranges::find(skipped_loads, pc - inst.length) != skipped_loads.end()) {
            const IR::ScalarReg dst{inst.dst[0].code};
            for (u32 i = 0; i < 2; ++i) {
                ir.SetScalarReg(dst + i, ir.Imm32(0));
            }
            continue;
        }

        // Special case for emitting fetch shader.
        if (inst.opcode == Opcode::S_SWAPPC_B64) {
            ASSERT(info.hw_stage == HwStage::Vertex || info.hw_stage == HwStage::Export ||
                   info.hw_stage == HwStage::Local);
            EmitFetch(inst);
            continue;
        }

        TranslateInstruction(inst);
    }
    if (const GcnInst* wqm = WqmExecBranch(cond, inst_list, fall_through)) {
        // taken (Scc0) by the lanes of the quads without a live lane
        const IR::U1 runs_on{ir.InverseBallot(WholeQuadMask(GetSrc64(wqm->src[0])))};
        block->branch_cond = ir.ConditionRef(ir.LogicalNot(runs_on));
    } else if (cond != IR::Condition::True && cond != IR::Condition::False &&
               cond != IR::Condition::Switch) {
        block->branch_cond = ir.ConditionRef(ir.Condition(cond));
    }
}

void Translator::EmitSwitchCondition(IR::Block* block, u32 sgpr, u32 value) {
    ir = IR::IREmitter{*block, block->end()};
    block->branch_cond =
        ir.ConditionRef(ir.IEqual(ir.GetScalarReg(IR::ScalarReg(sgpr)), ir.Imm32(value)));
}

void Translator::TranslateInstruction(const GcnInst& inst) {
    // Emit instructions for each category.
    switch (inst.category) {
    case InstCategory::DataShare:
        EmitDataShare(inst);
        break;
    case InstCategory::VectorInterpolation:
        EmitVectorInterpolation(inst);
        break;
    case InstCategory::ScalarMemory:
        EmitScalarMemory(inst);
        break;
    case InstCategory::VectorMemory:
        EmitVectorMemory(inst);
        break;
    case InstCategory::Export:
        EmitExport(inst);
        break;
    case InstCategory::FlowControl:
        EmitFlowControl(inst);
        break;
    case InstCategory::ScalarALU:
        EmitScalarAlu(inst);
        break;
    case InstCategory::VectorALU:
        EmitVectorAlu(inst);
        break;
    case InstCategory::DebugProfile:
        break;
    default:
        UNREACHABLE();
    }
}

} // namespace Shader::Gcn
