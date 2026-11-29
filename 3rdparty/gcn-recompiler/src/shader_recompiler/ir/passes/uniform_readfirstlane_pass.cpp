// SPDX-FileCopyrightText: Copyright 2026 PS4Recomp contributors
// SPDX-License-Identifier: GPL-2.0-or-later

// PS4Recomp: removes the v_readfirstlane of wave64 compute shaders (run as 32-wide subgroups)
// whose operand is the same in every lane that executes it. Without this, one such read in a
// light loop makes PredicateWave64Pass run the whole loop in lock step over the workgroup, with
// barriers at every branch.
//
// Runs on the unstructured program in SSA form, where a loop counter still is a phi. A phi in the
// header of a natural loop is the same in all lanes that run one iteration together when the loop
// is entered by one edge, the value it is entered with is uniform there, and every back edge
// brings the same uniform value. This holds only inside the loop: lanes leave it in different
// iterations, so a value computed from the phi counts only where its use is in the loop too.
//
// With EXEC empty at the read, GCN returns lane 0's register, which can be older than the value
// this leaves. No lane is active then that could use it.

#include <algorithm>
#include <unordered_map>
#include <unordered_set>
#include <vector>
#include "shader_recompiler/info.h"
#include "shader_recompiler/ir/basic_block.h"
#include "shader_recompiler/ir/passes/ir_passes.h"
#include "shader_recompiler/ir/passes/wave_uniformity.h"
#include "shader_recompiler/ir/program.h"
#include "shader_recompiler/profile.h"
#include "shader_recompiler/runtime_info.h"

namespace Shader::Optimization {
namespace {

using BlockSet = std::unordered_set<const IR::Block*>;

// The blocks that reach `from` without passing `stop` (`from` included).
BlockSet ReachedFrom(const IR::Block* from, const IR::Block* stop) {
    BlockSet seen{from};
    std::vector<const IR::Block*> work{from};
    while (!work.empty()) {
        const IR::Block* block = work.back();
        work.pop_back();
        for (const IR::Block* pred : block->ImmPredecessors()) {
            if (pred != stop && seen.insert(pred).second) {
                work.push_back(pred);
            }
        }
    }
    return seen;
}

struct Loop {
    const IR::Block* entry{}; // the one predecessor outside the loop
    std::vector<const IR::Block*> latches;
    BlockSet blocks; // the header included
};

// The natural loop with this header, entry == nullptr when there is none or it has several entries.
Loop LoopOf(const IR::Block* header, const IR::Block* start) {
    Loop loop;
    loop.blocks.insert(header);
    u32 entries = 0;
    for (const IR::Block* pred : header->ImmPredecessors()) {
        if (pred == header) {
            loop.latches.push_back(pred);
            continue;
        }
        const BlockSet above = ReachedFrom(pred, header);
        if (above.contains(start)) {
            loop.entry = pred; // reached without the header
            ++entries;
        } else {
            loop.latches.push_back(pred);
            loop.blocks.insert(above.begin(), above.end());
        }
    }
    if (entries != 1 || loop.latches.empty()) {
        loop.entry = nullptr;
    }
    return loop;
}

class UniformReads {
public:
    explicit UniformReads(const IR::Program& program) : info{program.info} {
        const IR::Block* const start = program.blocks.front();
        for (const IR::Block* block : program.blocks) {
            if (block == start || block->ImmPredecessors().size() < 2) {
                continue;
            }
            Loop loop = LoopOf(block, start);
            if (!loop.entry) {
                continue;
            }
            loops.emplace(block, std::move(loop));
            for (const IR::Inst& inst : block->Instructions()) {
                if (inst.GetOpcode() == IR::Opcode::Phi) {
                    phis.insert(&inst);
                }
            }
        }
        // All of them are taken for uniform, those that contradict it are removed until none does.
        for (bool changed = true; changed;) {
            changed = false;
            WaveUniformity uniformity{info, false, nullptr, &phis};
            std::vector<const IR::Inst*> failed;
            for (const IR::Inst* phi : phis) {
                if (!PhiHolds(*phi, uniformity)) {
                    failed.push_back(phi);
                }
            }
            for (const IR::Inst* phi : failed) {
                phis.erase(phi);
                changed = true;
            }
        }
    }

    // `value` is the same in every lane that executes `block` together.
    bool IsUniformIn(const IR::Value& value, const IR::Block* block) const {
        WaveUniformity uniformity{info, false, nullptr, &phis};
        return IsUniformIn(value, block, uniformity);
    }

private:
    bool IsUniformIn(const IR::Value& value, const IR::Block* block, WaveUniformity& uniformity) const {
        if (!uniformity.IsUniform(value)) {
            return false;
        }
        if (value.IsImmediate()) {
            return true;
        }
        std::unordered_set<const IR::Inst*> seen{value.Inst()};
        std::vector<const IR::Inst*> work{value.Inst()};
        while (!work.empty()) {
            const IR::Inst* inst = work.back();
            work.pop_back();
            if (inst->GetOpcode() == IR::Opcode::Phi) {
                // its own operands are PhiHolds' business
                if (!loops.at(inst->GetParent()).blocks.contains(block)) {
                    return false;
                }
                continue;
            }
            for (size_t i = 0; i < inst->NumArgs(); ++i) {
                const IR::Value arg = inst->Arg(i);
                if (!arg.IsImmediate() && seen.insert(arg.Inst()).second) {
                    work.push_back(arg.Inst());
                }
            }
        }
        return true;
    }

    bool PhiHolds(const IR::Inst& phi, WaveUniformity& uniformity) const {
        const Loop& loop = loops.at(phi.GetParent());
        IR::Value next{};
        for (size_t i = 0; i < phi.NumArgs(); ++i) {
            const IR::Block* pred = phi.PhiBlock(i);
            const IR::Value arg = phi.Arg(i);
            if (!IsUniformIn(arg, pred, uniformity)) {
                return false;
            }
            if (pred == loop.entry) {
                continue;
            }
            if (!next.IsEmpty() && next != arg) {
                return false;
            }
            next = arg;
        }
        return true;
    }

    const Info& info;
    std::unordered_map<const IR::Block*, Loop> loops; // by header
    std::unordered_set<const IR::Inst*> phis;
};

} // Anonymous namespace

void UniformReadFirstLanePass(IR::Program& program, const RuntimeInfo& runtime_info,
                              const Profile& profile) {
    const auto [size_x, size_y, size_z] = runtime_info.hw.cs.workgroup_size;
    if (program.info.hw_stage != HwStage::Compute || profile.subgroup_size >= 64 ||
        size_x * size_y * size_z <= 32) {
        return;
    }
    std::vector<IR::Inst*> reads;
    for (IR::Block* block : program.blocks) {
        for (IR::Inst& inst : block->Instructions()) {
            if (inst.GetOpcode() == IR::Opcode::ReadFirstLane) {
                reads.push_back(&inst);
            }
        }
    }
    if (reads.empty()) {
        return;
    }
    const UniformReads uniform{program};
    std::vector<IR::Inst*> replaced;
    for (IR::Inst* read : reads) {
        if (uniform.IsUniformIn(read->Arg(0), read->GetParent())) {
            replaced.push_back(read);
        }
    }
    for (IR::Inst* read : replaced) {
        read->ReplaceUsesWithAndRemove(read->Arg(0));
    }
}

} // namespace Shader::Optimization
