// SPDX-FileCopyrightText: Copyright 2026 PS4Recomp contributors
// SPDX-License-Identifier: GPL-2.0-or-later

#include <algorithm>
#include <bit>
#include <map>
#include <optional>
#include <utility>
#include <vector>
#include "common/logging/classes.h"
#include "shader_recompiler/info.h"
#include "shader_recompiler/ir/basic_block.h"
#include "shader_recompiler/ir/passes/ir_passes.h"
#include "shader_recompiler/ir/program.h"
#include "shader_recompiler/profile.h"

// PS4Recomp: Profile::emulate_absent_lanes. A GCN wave has 64 lanes whatever the workgroup's size: those
// past a small workgroup's threads exist, and are left out of EXEC when the wave starts. A program that
// makes EXEC all ones computes in them too, and may read them: the compiler's wave-wide minimum, sum, ...
//   s_orn2_saveexec_b64 vcc, exec      exec = all 64 lanes, vcc = those that were running
//   v_cndmask_b32 v5, inf, v20, vcc    the neutral value in the others
//   ds_swizzle_b32 / v_min_f32 ...     within each half of the wave
//   v_readlane_b32 s4, v5, 0; v_readlane_b32 s5, v5, 32; min of both
// On a host whose threads are exactly the workgroup's, lane 32 of a workgroup of 32 is nobody's, and the
// subgroup broadcast gives an undefined value (0 on Apple GPUs: a minimum becomes 0).
//
// The value such a lane has is known where it follows from constants and from the lane not having been
// running at the start. This pass finds it on the program before any constant is folded, when EXEC is
// still an expression (`started`, the value EmitPrologue gives EXEC), and puts it in place of the read.
// Where it is not known the read stays as it is. Nothing else changes.

namespace Shader::Optimization {

namespace {

class AbsentLane {
public:
    AbsentLane(const IR::Inst* started_, u32 num_threads_)
        : started{started_}, num_threads{num_threads_} {}

    // The value `value` has in absent lane `lane` (num_threads <= lane < 64): an immediate, or empty.
    IR::Value Get(const IR::Value& value, u32 lane) {
        budget = 20000;
        const Result r = Eval(value, lane);
        return r.self ? IR::Value{} : r.value;
    }

private:
    // self: not 0: the same as the open phi of that number (see Phi)
    struct Result {
        IR::Value value{};
        u32 self = 0;
    };
    static Result Known(const IR::Value& v) {
        return Result{v, 0};
    }

    static std::optional<bool> Bool(const Result& r) {
        if (r.self || r.value.IsEmpty()) {
            return std::nullopt;
        }
        return r.value.U1();
    }

    Result Eval(const IR::Value& value, u32 lane) {
        if (value.IsImmediate()) {
            return Known(value);
        }
        IR::Inst* const inst = value.TryInst();
        if (!inst) {
            return {};
        }
        if (inst == started) {
            return Known(IR::Value{false});
        }
        const auto key = std::make_pair(static_cast<const IR::Inst*>(inst), lane);
        if (const auto it = done.find(key); it != done.end()) {
            return it->second;
        }
        if (depth > 256 || budget == 0) {
            return {};
        }
        --budget;
        ++depth;
        const Result r = inst->GetOpcode() == IR::Opcode::Phi
                             ? Phi(*inst, lane, [&](size_t i) { return Eval(inst->Arg(i), lane); })
                             : Op(*inst, lane);
        --depth;
        if (open.empty()) { // inside a cycle a result may rest on what its phis turn out to be
            done[key] = r;
        }
        return r;
    }

    // A value that loops only carry around (EXEC saved before a loop, restored in it): every argument is
    // the same constant, or comes back to a phi that is being looked at. What an inner phi took such a
    // one to be must be what it turns out to be.
    template <class F>
    Result Phi(const IR::Inst& phi, u32 which, F&& arg) {
        for (size_t k = 0; k < open.size(); ++k) {
            if (open[k].phi == &phi && open[k].which == which) {
                return Result{{}, u32(k + 1)};
            }
        }
        if (open.size() >= 16) {
            return {};
        }
        open.push_back(Open{&phi, which, {}});
        const u32 own = u32(open.size());
        IR::Value all{};
        std::vector<u32> outer; // the phis further out that arguments come back to
        bool known = true;
        for (size_t i = 0; known && i < phi.NumArgs(); ++i) {
            const Result r = arg(i);
            if (r.self) {
                if (r.self != own && std::ranges::find(outer, r.self) == outer.end()) {
                    outer.push_back(r.self);
                }
                continue;
            }
            known = !r.value.IsEmpty() && (all.IsEmpty() || all == r.value);
            all = r.value;
        }
        for (const IR::Value& v : open.back().taken_for) {
            known = known && !all.IsEmpty() && v == all;
        }
        open.pop_back();
        if (!known) {
            return {};
        }
        if (all.IsEmpty()) {
            return outer.size() == 1 ? Result{{}, outer[0]} : Result{};
        }
        for (const u32 k : outer) {
            open[k - 1].taken_for.push_back(all);
        }
        return Known(all);
    }

    // Bit `bit` of the 32-bit or 64-bit lane mask `mask` as absent lane `lane`'s own bit of it.
    Result Bit(const IR::Value& mask, u32 bit, u32 lane) {
        if (mask.IsImmediate()) {
            const u64 v = mask.Type() == IR::Type::U64 ? mask.U64() : u64(mask.U32());
            return Known(IR::Value{bool(v >> bit & 1u)});
        }
        IR::Inst* const inst = mask.TryInst();
        if (!inst) {
            return {};
        }
        switch (inst->GetOpcode()) {
        case IR::Opcode::Ballot:
            return bit == lane ? Eval(inst->Arg(0), lane) : Result{};
        case IR::Opcode::PackUint2x32: {
            IR::Inst* const pair = inst->Arg(0).TryInst();
            if (!pair || pair->GetOpcode() != IR::Opcode::CompositeConstructU32x2) {
                return {};
            }
            // the bit keeps its number in the 64-bit mask (Ballot above wants that of the lane)
            return Half(pair->Arg(bit / 32), bit, lane);
        }
        case IR::Opcode::BitwiseNot64:
            return Not(Bit(inst->Arg(0), bit, lane));
        case IR::Opcode::BitwiseAnd64:
            return And(Bit(inst->Arg(0), bit, lane), [&] { return Bit(inst->Arg(1), bit, lane); });
        case IR::Opcode::BitwiseOr64:
            return Or(Bit(inst->Arg(0), bit, lane), [&] { return Bit(inst->Arg(1), bit, lane); });
        case IR::Opcode::SelectU64:
            return Choose(inst->Arg(0), lane, [&](u32 a) { return Bit(inst->Arg(a), bit, lane); });
        default:
            return {};
        }
    }

    // `word`: the 32-bit half of a mask that holds bit `bit` (0..63) of the whole.
    Result Half(const IR::Value& word, u32 bit, u32 lane) {
        if (word.IsImmediate()) {
            return Known(IR::Value{bool(word.U32() >> (bit & 31u) & 1u)});
        }
        IR::Inst* const inst = word.TryInst();
        if (!inst) {
            return {};
        }
        switch (inst->GetOpcode()) {
        case IR::Opcode::CompositeExtractU32x2: {
            IR::Inst* const pair = inst->Arg(0).TryInst();
            if (!pair || !inst->Arg(1).IsImmediate() || inst->Arg(1).U32() != bit / 32) {
                return {}; // the other half: not this lane's bit
            }
            if (pair->GetOpcode() == IR::Opcode::UnpackUint2x32) {
                return Bit(pair->Arg(0), bit, lane);
            }
            if (pair->GetOpcode() == IR::Opcode::CompositeConstructU32x2) {
                return Half(pair->Arg(bit / 32), bit, lane);
            }
            return {};
        }
        case IR::Opcode::BitwiseNot32:
            return Not(Half(inst->Arg(0), bit, lane));
        case IR::Opcode::BitwiseAnd32:
            return And(Half(inst->Arg(0), bit, lane), [&] { return Half(inst->Arg(1), bit, lane); });
        case IR::Opcode::BitwiseOr32:
            return Or(Half(inst->Arg(0), bit, lane), [&] { return Half(inst->Arg(1), bit, lane); });
        case IR::Opcode::Phi: // a mask carried around a loop, half by half
            return Phi(*inst, 64 + bit, [&](size_t i) { return Half(inst->Arg(i), bit, lane); });
        default:
            return {};
        }
    }

    static Result Not(const Result& a) {
        const auto v = Bool(a);
        return v ? Known(IR::Value{!*v}) : Result{};
    }
    template <class F>
    Result And(const Result& a, F&& other) {
        if (const auto v = Bool(a)) {
            return *v ? other() : a;
        }
        const Result b = other();
        return Bool(b) == false ? b : Result{};
    }
    template <class F>
    Result Or(const Result& a, F&& other) {
        if (const auto v = Bool(a)) {
            return *v ? a : other();
        }
        const Result b = other();
        return Bool(b) == true ? b : Result{};
    }
    template <class F>
    Result Choose(const IR::Value& cond, u32 lane, F&& arm) {
        const auto c = Bool(Eval(cond, lane));
        return c ? arm(*c ? 1u : 2u) : Result{};
    }

    // Another lane's value, as lane `lane` reads it: known only if that one is absent too.
    Result Other(const IR::Value& value, u32 lane) {
        return lane >= num_threads && lane < 64 ? Eval(value, lane) : Result{};
    }

    Result Op(IR::Inst& inst, u32 lane) {
        const auto arg = [&](size_t i) { return Eval(inst.Arg(i), lane); };
        const auto f32s = [&](auto&& fn) -> Result {
            const Result a = arg(0), b = arg(1);
            if (a.self || b.self || a.value.IsEmpty() || b.value.IsEmpty()) {
                return {};
            }
            return Known(IR::Value{f32(fn(a.value.F32(), b.value.F32()))});
        };
        const auto u32s = [&](auto&& fn) -> Result {
            const Result a = arg(0), b = arg(1);
            if (a.self || b.self || a.value.IsEmpty() || b.value.IsEmpty()) {
                return {};
            }
            return Known(IR::Value{u32(fn(a.value.U32(), b.value.U32()))});
        };
        switch (inst.GetOpcode()) {
        case IR::Opcode::ConditionRef:
            return arg(0);
        case IR::Opcode::LaneId:
            return Known(IR::Value{lane});
        case IR::Opcode::BitCastU32F32: {
            const Result a = arg(0);
            return a.self || a.value.IsEmpty() ? Result{} : Known(IR::Value{std::bit_cast<u32>(a.value.F32())});
        }
        case IR::Opcode::BitCastF32U32: {
            const Result a = arg(0);
            return a.self || a.value.IsEmpty() ? Result{} : Known(IR::Value{std::bit_cast<f32>(a.value.U32())});
        }
        case IR::Opcode::SelectU1:
        case IR::Opcode::SelectU32:
        case IR::Opcode::SelectF32:
            return Choose(inst.Arg(0), lane, arg);
        case IR::Opcode::InverseBallot:
            return Bit(inst.Arg(0), lane, lane);
        case IR::Opcode::LogicalNot:
            return Not(arg(0));
        case IR::Opcode::LogicalAnd:
            return And(arg(0), [&] { return arg(1); });
        case IR::Opcode::LogicalOr:
            return Or(arg(0), [&] { return arg(1); });
        case IR::Opcode::FPMin32:
            return f32s([](f32 a, f32 b) { return std::min(a, b); });
        case IR::Opcode::FPMax32:
            return f32s([](f32 a, f32 b) { return std::max(a, b); });
        case IR::Opcode::FPAdd32:
            return f32s([](f32 a, f32 b) { return a + b; });
        case IR::Opcode::FPMul32:
            return f32s([](f32 a, f32 b) { return a * b; });
        case IR::Opcode::IAdd32:
            return u32s([](u32 a, u32 b) { return a + b; });
        case IR::Opcode::BitwiseAnd32:
            return u32s([](u32 a, u32 b) { return a & b; });
        case IR::Opcode::BitwiseOr32:
            return u32s([](u32 a, u32 b) { return a | b; });
        case IR::Opcode::BitwiseXor32:
            return u32s([](u32 a, u32 b) { return a ^ b; });
        case IR::Opcode::UMin32:
            return u32s([](u32 a, u32 b) { return std::min(a, b); });
        case IR::Opcode::UMax32:
            return u32s([](u32 a, u32 b) { return std::max(a, b); });
        case IR::Opcode::SMin32:
            return u32s([](u32 a, u32 b) { return u32(std::min(s32(a), s32(b))); });
        case IR::Opcode::SMax32:
            return u32s([](u32 a, u32 b) { return u32(std::max(s32(a), s32(b))); });
        case IR::Opcode::ShuffleXor:
            return inst.Arg(1).IsImmediate() ? Other(inst.Arg(0), lane ^ inst.Arg(1).U32()) : Result{};
        case IR::Opcode::Shuffle: {
            const Result i = arg(1);
            return i.self || i.value.IsEmpty() ? Result{} : Other(inst.Arg(0), i.value.U32());
        }
        case IR::Opcode::QuadBroadcast:
            return inst.Arg(1).IsImmediate() ? Other(inst.Arg(0), (lane & ~3u) | (inst.Arg(1).U32() & 3u))
                                             : Result{};
        case IR::Opcode::ReadLane:
            return inst.Arg(1).IsImmediate() ? Other(inst.Arg(0), inst.Arg(1).U32() & 63u) : Result{};
        default:
            return {};
        }
    }

    const IR::Inst* started;
    u32 num_threads;
    u32 depth = 0, budget = 0;
    struct Open {
        const IR::Inst* phi;
        u32 which; // the lane, or 64 + the bit of a mask
        std::vector<IR::Value> taken_for;
    };
    std::vector<Open> open; // the phis being looked at, outermost first
    std::map<std::pair<const IR::Inst*, u32>, Result> done;
};

// The lanes a ShuffleXor by `mask` reads are absent for every running lane of a workgroup of `n`.
bool ShufflesToAbsent(u32 mask, u32 n) {
    return std::has_single_bit(n) && mask < 32 && (mask & ~(n - 1)) != 0;
}

} // namespace

u32 AbsentLanesRead(const IR::Program& program, const RuntimeInfo& runtime_info, const Profile& profile) {
    if (!profile.emulate_absent_lanes || program.info.hw_stage != HwStage::Compute) {
        return 0;
    }
    const auto [x, y, z] = runtime_info.hw.cs.workgroup_size;
    const u32 n = x * y * z;
    if (n == 0 || n >= 64) {
        return 0;
    }
    for (const Gcn::GcnInst& inst : program.ins_list) {
        if (inst.opcode == Gcn::Opcode::V_READLANE_B32) {
            const auto& lane = inst.src[1];
            if (lane.field == Gcn::OperandField::SignedConstIntPos &&
                lane.code - Gcn::SignedConstIntPosMin + 1 >= n) {
                return n;
            }
        } else if (inst.opcode == Gcn::Opcode::DS_SWIZZLE_B32) {
            const u32 o0 = inst.control.ds.offset0, o1 = inst.control.ds.offset1;
            if (!(o1 & 0x80) && (o0 & 0x1f) == 0x1f && (o0 >> 5) == 0 && (o1 & 3) == 0 &&
                ShufflesToAbsent(o1 >> 2, n)) {
                return n;
            }
        }
    }
    return 0;
}

void AbsentLanesPass(IR::Program& program, IR::Inst* started, u32 num_threads) {
    AbsentLane absent{started, num_threads};
    u32 replaced = 0, unknown = 0;
    for (IR::Block* const block : program.blocks) {
        for (IR::Inst& inst : block->Instructions()) {
            IR::Value value{};
            if (inst.GetOpcode() == IR::Opcode::ReadLane && inst.Arg(1).IsImmediate()) {
                const u32 lane = inst.Arg(1).U32() & 63u;
                if (lane < num_threads) {
                    continue;
                }
                value = absent.Get(inst.Arg(0), lane);
            } else if (inst.GetOpcode() == IR::Opcode::ShuffleXor && inst.Arg(1).IsImmediate() &&
                       ShufflesToAbsent(inst.Arg(1).U32(), num_threads)) {
                const u32 mask = inst.Arg(1).U32();
                for (u32 lane = 0; lane < num_threads; ++lane) { // every running lane must read the same
                    const IR::Value v = absent.Get(inst.Arg(0), lane ^ mask);
                    if (v.IsEmpty() || (lane != 0 && !(v == value))) {
                        value = IR::Value{};
                        break;
                    }
                    value = v;
                }
            } else {
                continue;
            }
            if (value.IsEmpty()) {
                ++unknown;
                continue;
            }
            inst.ReplaceUsesWith(value);
            ++replaced;
        }
    }
    // A minimum or maximum over the wave: the absent lanes' part is its neutral value, an infinity. It goes:
    // the host's fast minimum and maximum are not defined for one.
    for (IR::Block* const block : program.blocks) {
        for (IR::Inst& inst : block->Instructions()) {
            const bool is_min = inst.GetOpcode() == IR::Opcode::FPMin32;
            if (replaced == 0 || (!is_min && inst.GetOpcode() != IR::Opcode::FPMax32)) {
                continue;
            }
            for (size_t i = 0; i < 2; ++i) {
                IR::Value v = inst.Arg(i);
                if (const IR::Inst* const cast = v.TryInst();
                    cast && cast->GetOpcode() == IR::Opcode::BitCastF32U32 && cast->Arg(0).IsImmediate()) {
                    v = IR::Value{std::bit_cast<f32>(cast->Arg(0).U32())};
                }
                if (v.IsImmediate() && std::bit_cast<u32>(v.F32()) == (is_min ? 0x7F800000u : 0xFF800000u)) {
                    inst.ReplaceUsesWith(inst.Arg(1 - i));
                    break;
                }
            }
        }
    }
    LOG_INFO(Render_Recompiler,
             "workgroup of {}: {} reads of lanes past it given the value the lane has, {} left (value not known)",
             num_threads, replaced, unknown);
    started->ReplaceUsesWithAndRemove(IR::Value{true});
}

} // namespace Shader::Optimization
