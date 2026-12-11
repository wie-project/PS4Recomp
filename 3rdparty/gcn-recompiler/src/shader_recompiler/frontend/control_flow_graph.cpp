// SPDX-FileCopyrightText: Copyright 2024 shadPS4 Emulator Project
// SPDX-License-Identifier: GPL-2.0-or-later

#include <algorithm>
#include <magic_enum/magic_enum.hpp>
#include "common/assert.h"
#include "common/logging/log.h"
#include "shader_recompiler/frontend/control_flow_graph.h"
#include "shader_recompiler/ir/condition.h"

namespace Shader::Gcn {

struct Compare {
    bool operator()(const Block& lhs, u32 rhs) const {
        return lhs.begin < rhs;
    }

    bool operator()(u32 lhs, const Block& rhs) const {
        return lhs < rhs.begin;
    }

    bool operator()(const Block& lhs, const Block& rhs) const {
        return lhs.begin < rhs.begin;
    }
};

static IR::Condition MakeCondition(const GcnInst& inst) {
    if (inst.IsCmpx()) {
        return IR::Condition::Execnz;
    }

    switch (inst.opcode) {
    case Opcode::S_CBRANCH_SCC0:
        return IR::Condition::Scc0;
    case Opcode::S_CBRANCH_SCC1:
        return IR::Condition::Scc1;
    case Opcode::S_CBRANCH_VCCZ:
        return IR::Condition::Vccz;
    case Opcode::S_CBRANCH_VCCNZ:
        return IR::Condition::Vccnz;
    case Opcode::S_CBRANCH_EXECZ:
        return IR::Condition::Execz;
    case Opcode::S_CBRANCH_EXECNZ:
        return IR::Condition::Execnz;
    default:
        return IR::Condition::True;
    }
}

static bool IgnoresExecMask(const GcnInst& inst) {
    // EXEC mask does not affect scalar instructions or branches.
    switch (inst.category) {
    case InstCategory::ScalarALU:
    case InstCategory::ScalarMemory:
    case InstCategory::FlowControl:
        return true;
    default:
        break;
    }
    // Read/Write Lane instructions are not affected either.
    switch (inst.opcode) {
    case Opcode::V_READLANE_B32:
    case Opcode::V_WRITELANE_B32:
    case Opcode::V_READFIRSTLANE_B32:
        return true;
    default:
        break;
    }
    return false;
}

static std::optional<u32> ResolveSetPcTarget(std::span<const GcnInst> list, u32 setpc_index,
                                             std::span<const u32> pc_map) {
    if (setpc_index < 3) {
        return std::nullopt;
    }

    const auto& getpc = list[setpc_index - 3];
    const auto& arith = list[setpc_index - 2];
    const auto& setpc = list[setpc_index];

    if (getpc.opcode != Opcode::S_GETPC_B64 ||
        !(arith.opcode == Opcode::S_ADD_U32 || arith.opcode == Opcode::S_SUB_U32) ||
        setpc.opcode != Opcode::S_SETPC_B64)
        return std::nullopt;

    if (getpc.dst[0].code != setpc.src[0].code || arith.dst[0].code != setpc.src[0].code)
        return std::nullopt;

    if (arith.src_count < 2 || arith.src[1].field != OperandField::LiteralConst)
        return std::nullopt;

    const u32 imm = arith.src[1].code;

    const s32 signed_offset =
        (arith.opcode == Opcode::S_ADD_U32) ? static_cast<s32>(imm) : -static_cast<s32>(imm);

    const u32 base_pc = pc_map[setpc_index - 3] + getpc.length;

    const u32 result_pc = static_cast<u32>(static_cast<s32>(base_pc) + signed_offset);
    LOG_DEBUG(Render_Recompiler, "SetPC target: {} + {} = {}", base_pc, signed_offset, result_pc);
    return result_pc & ~0x3u;
}

namespace {

// The value of a constant operand (inline integer or literal).
std::optional<u32> ConstOperand(const InstOperand& op) {
    switch (op.field) {
    case OperandField::ConstZero:
        return 0u;
    case OperandField::SignedConstIntPos:
        return op.code - SignedConstIntPosMin + 1;
    case OperandField::LiteralConst:
        return op.code;
    default:
        return std::nullopt;
    }
}

bool IsSgpr(const InstOperand& op, u32 reg) {
    return op.field == OperandField::ScalarGPR && op.code == reg;
}

// Whether `inst` writes SGPR `reg` (also as the high half of a 64-bit or multi-dword destination).
bool WritesSgpr(const GcnInst& inst, u32 reg) {
    for (u32 d = 0; d < inst.dst_count; ++d) {
        const InstOperand& op = inst.dst[d];
        if (op.field != OperandField::ScalarGPR) {
            continue;
        }
        u32 width = 1;
        if (inst.category == InstCategory::ScalarMemory) {
            width = std::max<u32>(inst.control.smrd.count, 1u);
        } else if (inst.opcode == Opcode::S_GETPC_B64 ||
                   magic_enum::enum_name(inst.opcode).ends_with("_B64")) {
            width = 2;
        }
        if (reg >= op.code && reg < op.code + width) {
            return true;
        }
    }
    return false;
}

// The last instruction before index `from` that writes SGPR `reg`, searching at most `limit` back.
std::optional<u32> LastWriter(std::span<const GcnInst> list, u32 from, u32 reg, u32 limit = 64) {
    for (u32 n = 0; n < limit && from > 0; ++n) {
        --from;
        if (WritesSgpr(list[from], reg)) {
            return from;
        }
        if (list[from].IsUnconditionalBranch() || list[from].opcode == Opcode::S_ENDPGM) {
            return std::nullopt;
        }
    }
    return std::nullopt;
}

} // namespace

// A jump table, as NHL 24's (Frostbite) pixel shaders switch on a uniform index:
//     s_getpc_b64   s[T:T+1]
//     s_add_u32     sT, <literal>, sT          ; table = pc after that getpc + literal
//     s_addc_u32    sT+1, 0, sT+1
//     ...           sO = min(index, K) << 3     (s_min_u32 + s_lshl_b32 by 3), optionally
//                   + a constant (s_add_u32 sO, sO, c: a table that starts c bytes in)
//     s_load_dwordx2 s[B:B+1], s[T:T+1], sO    ; 64-bit offset from the table
//     s_getpc_b64   s[A:A+1]
//     s_add_u32     sA, sA, sB
//     s_addc_u32    sA+1, sA+1, sB+1
//     s_setpc_b64   s[A:A+1]                   ; target = pc after that getpc + offset
// The table lives in the shader's memory, usually right after the program. Its entries are read
// here so each one becomes a case; the translation compares sO (the slot offset) with them and
// does not translate the load (its base is a code address, not constant memory).
static std::optional<CFG::JumpTable> ResolveSetPcJumpTable(std::span<const GcnInst> list,
                                                           u32 setpc_index,
                                                           std::span<const u32> pc_map,
                                                           const CFG::CodeReader& read_code) {
    if (!read_code || setpc_index < 4) {
        return std::nullopt;
    }
    const GcnInst& setpc = list[setpc_index];
    const GcnInst& getpc = list[setpc_index - 3];
    const GcnInst& add = list[setpc_index - 2];
    const GcnInst& addc = list[setpc_index - 1];
    if (setpc.src[0].field != OperandField::ScalarGPR || getpc.opcode != Opcode::S_GETPC_B64 ||
        add.opcode != Opcode::S_ADD_U32 || addc.opcode != Opcode::S_ADDC_U32) {
        return std::nullopt;
    }
    const u32 a = setpc.src[0].code;
    if (!IsSgpr(getpc.dst[0], a) || !IsSgpr(add.dst[0], a) || !IsSgpr(addc.dst[0], a + 1)) {
        return std::nullopt;
    }
    // sA = sA + sB, sA+1 = sA+1 + sB+1 (either operand order)
    u32 b;
    if (IsSgpr(add.src[0], a) && add.src[1].field == OperandField::ScalarGPR) {
        b = add.src[1].code;
    } else if (IsSgpr(add.src[1], a) && add.src[0].field == OperandField::ScalarGPR) {
        b = add.src[0].code;
    } else {
        return std::nullopt;
    }
    if (!((IsSgpr(addc.src[0], a + 1) && IsSgpr(addc.src[1], b + 1)) ||
          (IsSgpr(addc.src[1], a + 1) && IsSgpr(addc.src[0], b + 1)))) {
        return std::nullopt;
    }
    const u32 base_pc = pc_map[setpc_index - 3] + getpc.length;

    // the load of s[B:B+1] from the table
    const auto load_index = LastWriter(list, setpc_index - 3, b);
    if (!load_index || LastWriter(list, setpc_index - 3, b + 1) != load_index) {
        return std::nullopt;
    }
    const GcnInst& load = list[*load_index];
    if (load.opcode != Opcode::S_LOAD_DWORDX2 || !IsSgpr(load.dst[0], b)) {
        return std::nullopt;
    }
    const u32 t = load.src[0].code * 2;
    const auto& smrd = load.control.smrd;

    // the table address: getpc s[T:T+1]; s_add_u32 sT, lit, sT; s_addc_u32 sT+1, 0, sT+1
    const auto add_t = LastWriter(list, *load_index, t);
    const auto addc_t = LastWriter(list, *load_index, t + 1);
    if (!add_t || !addc_t) {
        return std::nullopt;
    }
    const GcnInst& tadd = list[*add_t];
    const GcnInst& taddc = list[*addc_t];
    if (tadd.opcode != Opcode::S_ADD_U32 || taddc.opcode != Opcode::S_ADDC_U32) {
        return std::nullopt;
    }
    std::optional<u32> table_lit;
    if (IsSgpr(tadd.src[1], t)) {
        table_lit = ConstOperand(tadd.src[0]);
    } else if (IsSgpr(tadd.src[0], t)) {
        table_lit = ConstOperand(tadd.src[1]);
    }
    const bool addc_ok = (IsSgpr(taddc.src[1], t + 1) && ConstOperand(taddc.src[0]) == 0u) ||
                         (IsSgpr(taddc.src[0], t + 1) && ConstOperand(taddc.src[1]) == 0u);
    if (!table_lit || !addc_ok) {
        return std::nullopt;
    }
    const auto getpc_t = LastWriter(list, std::min(*add_t, *addc_t), t);
    if (!getpc_t || list[*getpc_t].opcode != Opcode::S_GETPC_B64 ||
        !IsSgpr(list[*getpc_t].dst[0], t) ||
        LastWriter(list, std::min(*add_t, *addc_t), t + 1) != getpc_t) {
        return std::nullopt;
    }
    u32 table_off = pc_map[*getpc_t] + list[*getpc_t].length + *table_lit;

    // the entries: a constant offset is one entry; an SGPR offset min(i, K) << 3 is K + 1
    u32 count = 0;
    u32 slot_sgpr = 0;
    u32 slot_bias = 0; // s_add_u32 sO, sO, <const> after the shift: the table starts further in
    if (smrd.imm) {
        table_off += smrd.offset * 4;
        count = 1;
    } else if (smrd.offset == 0xFF) { // SQ_SRC_LITERAL
        return std::nullopt;
    } else {
        const u32 o = smrd.offset;
        const auto o_def = LastWriter(list, *load_index, o);
        auto shl = o_def;
        if (o_def && list[*o_def].opcode == Opcode::S_ADD_U32 && IsSgpr(list[*o_def].dst[0], o)) {
            const GcnInst& bias_add = list[*o_def];
            std::optional<u32> bias;
            if (IsSgpr(bias_add.src[0], o)) {
                bias = ConstOperand(bias_add.src[1]);
            } else if (IsSgpr(bias_add.src[1], o)) {
                bias = ConstOperand(bias_add.src[0]);
            }
            if (!bias || (*bias & 7) != 0) {
                return std::nullopt;
            }
            slot_bias = *bias;
            shl = LastWriter(list, *o_def, o);
        }
        if (shl && list[*shl].opcode == Opcode::S_LSHL_B32 && IsSgpr(list[*shl].dst[0], o) &&
            list[*shl].src[0].field == OperandField::ScalarGPR &&
            ConstOperand(list[*shl].src[1]) == 3u) {
            const u32 idx = list[*shl].src[0].code;
            const auto mn = LastWriter(list, *shl, idx);
            if (mn && list[*mn].opcode == Opcode::S_MIN_U32 && IsSgpr(list[*mn].dst[0], idx)) {
                auto k = ConstOperand(list[*mn].src[1]);
                if (!k) {
                    k = ConstOperand(list[*mn].src[0]);
                }
                // sO must still hold the slot offset at the S_SETPC_B64
                if (k && *k < 256 && LastWriter(list, setpc_index, o) == o_def) {
                    count = *k + 1;
                    slot_sgpr = o;
                }
            }
        }
        if (count == 0) {
            return std::nullopt;
        }
    }

    table_off += slot_bias;
    std::vector<u64> entries(count);
    if (!read_code(table_off, entries.data(), count * 8)) {
        LOG_WARNING(Render_Recompiler, "jump table at {:#x} ({} entries) not readable", table_off,
                    count);
        return std::nullopt;
    }
    const u32 code_end = pc_map.back();
    CFG::JumpTable table{.sgpr = slot_sgpr, .load_pc = pc_map[*load_index]};
    for (u32 slot = 0; slot < count; ++slot) {
        const u64 e = entries[slot];
        const u32 target = static_cast<u32>(base_pc + e) & ~0x3u;
        if (target >= code_end || !std::ranges::binary_search(pc_map, target)) {
            LOG_WARNING(Render_Recompiler, "jump table at {:#x}: entry {:#x} is not an instruction",
                        table_off, e);
            return std::nullopt;
        }
        table.cases.emplace_back(slot_bias + slot * 8, target);
    }
    // the clamp makes the last slot the default: drop the slots before it that go to the same pc
    while (table.cases.size() > 1 &&
           table.cases[table.cases.size() - 2].second == table.cases.back().second) {
        table.cases.erase(table.cases.end() - 2);
    }
    return table;
}

static constexpr size_t LabelReserveSize = 32;

CFG::CFG(Common::ObjectPool<Block>& block_pool_, std::span<const GcnInst> inst_list_,
         CodeReader read_code_)
    : block_pool{block_pool_}, inst_list{inst_list_}, read_code{std::move(read_code_)} {
    index_to_pc.resize(inst_list.size() + 1);
    labels.reserve(LabelReserveSize);
    EmitLabels();
    EmitBlocks();
    LinkBlocks();
    SplitDivergenceScopes();
    LowerJumpTables();
    RemoveUnreachableBlocks();
}

void CFG::EmitLabels() {
    // Always set a label at entry point.
    u32 pc = 0;
    AddLabel(pc);

    // All instruction addresses first: a jump table's targets usually follow its S_SETPC_B64.
    for (u32 i = 0; i < inst_list.size(); i++) {
        index_to_pc[i] = pc;
        pc += inst_list[i].length;
    }
    index_to_pc[inst_list.size()] = pc;
    pc = 0;

    // Iterate instruction list and add labels to branch targets.
    for (u32 i = 0; i < inst_list.size(); i++) {
        index_to_pc[i] = pc;
        const GcnInst inst = inst_list[i];
        if (inst.IsUnconditionalBranch()) {
            u32 target = inst.BranchTarget(pc);
            if (inst.opcode == Opcode::S_SETPC_B64) {
                if (auto t = ResolveSetPcTarget(inst_list, i, index_to_pc)) {
                    target = *t;
                } else if (auto table =
                               ResolveSetPcJumpTable(inst_list, i, index_to_pc, read_code)) {
                    for (const auto& [value, case_pc] : table->cases) {
                        AddLabel(case_pc);
                    }
                    target = table->cases.front().second;
                    jump_tables.emplace(i, std::move(*table));
                } else {
                    ASSERT_MSG(
                        false,
                        "S_SETPC_B64 without a resolvable offset at PC {:#x} (Index {}): Involved "
                        "instructions not recognized or invalid pattern",
                        pc, i);
                }
            }
            AddLabel(target);
            // Emit this label so that the block ends with the branching instruction
            AddLabel(pc + inst.length);
        } else if (inst.IsConditionalBranch()) {
            const u32 true_label = inst.BranchTarget(pc);
            const u32 false_label = pc + inst.length;
            if (true_label != false_label) {
                AddLabel(true_label);
                AddLabel(false_label);
            }
        } else if (inst.opcode == Opcode::S_ENDPGM) {
            const u32 next_label = pc + inst.length;
            AddLabel(next_label);
        }

        pc += inst.length;
    }
    index_to_pc[inst_list.size()] = pc;

    // Sort labels to make sure block insertion is correct.
    std::ranges::sort(labels);
}

void CFG::SplitDivergenceScopes() {
    const auto is_open_scope = [](const GcnInst& inst) {
        // An open scope instruction is an instruction that modifies EXEC
        // but also saves the previous value to restore later. This indicates
        // we are entering a scope.
        return inst.opcode == Opcode::S_AND_SAVEEXEC_B64 ||
               // While this instruction does not save EXEC it is often used paired
               // with SAVEEXEC to mask the threads that didn't pass the condition
               // of initial branch.
               (inst.opcode == Opcode::S_ANDN2_B64 && inst.dst[0].field == OperandField::ExecLo) ||
               inst.IsCmpx();
    };
    const auto is_close_scope = [](const GcnInst& inst) {
        // Closing an EXEC scope can be either a branch instruction
        // (typical case when S_AND_SAVEEXEC_B64 is right before a branch)
        // or by a move instruction to EXEC that restores the backup.
        return (inst.opcode == Opcode::S_MOV_B64 && inst.dst[0].field == OperandField::ExecLo) ||
               // Sometimes compiler might insert instructions between the SAVEEXEC and the branch.
               // Those instructions need to be wrapped in the condition as well so allow branch
               // as end scope instruction.
               inst.opcode == Opcode::S_CBRANCH_EXECZ || inst.opcode == Opcode::S_ENDPGM ||
               (inst.opcode == Opcode::S_ANDN2_B64 && inst.dst[0].field == OperandField::ExecLo);
    };

    for (auto blk = blocks.begin(); blk != blocks.end(); blk++) {
        auto next_blk = std::next(blk);
        s32 curr_begin = -1;
        for (size_t index = blk->begin_index; index <= blk->end_index; index++) {
            const auto& inst = inst_list[index];
            const bool is_close = is_close_scope(inst);
            if ((is_close || index == blk->end_index) && curr_begin != -1) {
                // If there are no instructions inside scope don't do anything.
                if (index - curr_begin == 1 && is_close) {
                    curr_begin = is_open_scope(inst) ? static_cast<s32>(index) : -1;
                    continue;
                }
                // If all instructions in the scope ignore exec masking, we shouldn't insert a
                // scope.
                const auto start = inst_list.begin() + curr_begin + 1;
                if (!std::ranges::all_of(start, inst_list.begin() + index + !is_close,
                                         IgnoresExecMask)) {
                    // Determine the first instruction affected by the exec mask.
                    do {
                        ++curr_begin;
                    } while (IgnoresExecMask(inst_list[curr_begin]));

                    // Determine the last instruction affected by the exec mask.
                    s32 curr_end = index;
                    while (IgnoresExecMask(inst_list[curr_end])) {
                        --curr_end;
                    }

                    // Create a new block for the divergence scope.
                    Block* block = block_pool.Create();
                    block->begin = index_to_pc[curr_begin];
                    block->end = index_to_pc[curr_end];
                    block->begin_index = curr_begin;
                    block->end_index = curr_end;
                    block->end_inst = inst_list[curr_end];
                    block->num_predecessors = 1;
                    blocks.insert_before(next_blk, *block);

                    // If we are inside the parent block, make an epilogue block and jump to it.
                    if (curr_end != blk->end_index) {
                        Block* epi_block = block_pool.Create();
                        epi_block->begin = index_to_pc[curr_end + 1];
                        epi_block->end = blk->end;
                        epi_block->begin_index = curr_end + 1;
                        epi_block->end_index = blk->end_index;
                        epi_block->end_inst = blk->end_inst;
                        epi_block->cond = blk->cond;
                        epi_block->end_class = blk->end_class;
                        epi_block->branch_true = blk->branch_true;
                        epi_block->branch_false = blk->branch_false;
                        epi_block->num_predecessors = 2;
                        blocks.insert_before(next_blk, *epi_block);

                        // Have divergence block always jump to epilogue block.
                        block->cond = IR::Condition::True;
                        block->branch_true = epi_block;
                        block->branch_false = nullptr;

                        // If the parent block fails to enter divergence block make it jump to
                        // epilogue too
                        blk->branch_false = epi_block;
                    } else {
                        // No epilogue block is needed since the divergence block
                        // also ends the parent block. Inherit the end condition.
                        auto& parent_blk = *blk;
                        ASSERT(blk->cond == IR::Condition::True && blk->branch_true);
                        block->cond = IR::Condition::True;
                        block->branch_true = blk->branch_true;
                        block->branch_false = nullptr;

                        // If the parent block didn't enter the divergence scope
                        // have it jump directly to the next one
                        blk->branch_false = blk->branch_true;
                        blk->branch_true->num_predecessors++;
                    }

                    // Shrink parent block to end right before curr_begin
                    // and make it jump to divergence block
                    --curr_begin;
                    blk->end = index_to_pc[curr_begin];
                    blk->end_index = curr_begin;
                    blk->end_inst = inst_list[curr_begin];
                    blk->cond = IR::Condition::Execnz;
                    blk->end_class = EndClass::Branch;
                    blk->branch_true = block;
                }
                // Reset scope begin.
                curr_begin = -1;
            }
            // Mark a potential start of an exec scope.
            if (is_open_scope(inst)) {
                curr_begin = index;
            }
        }
    }
}

void CFG::EmitBlocks() {
    for (auto it = labels.cbegin(); it != labels.cend(); ++it) {
        const Label start = *it;
        const auto next_it = std::next(it);
        const bool is_last = (next_it == labels.cend());
        if (is_last) {
            // Last label is special.
            return;
        }
        // The end label is the start instruction of next block.
        // The end instruction of this block is the previous one.
        const Label end = *next_it;
        const size_t end_index = GetIndex(end) - 1;
        const auto& end_inst = inst_list[end_index];

        // Insert block between the labels using the last instruction
        // as an indicator for branching type.
        Block* block = block_pool.Create();
        block->begin = start;
        block->end = end;
        block->begin_index = GetIndex(start);
        block->end_index = end_index;
        block->end_inst = end_inst;
        block->cond = MakeCondition(end_inst);
        blocks.insert(*block);
    }
}

void CFG::LinkBlocks() {
    const auto get_block = [this](u32 address) {
        auto it = blocks.find(address, Compare{});
        ASSERT_MSG(it != blocks.cend() && it->begin == address);
        return &*it;
    };

    for (auto it = blocks.begin(); it != blocks.end(); it++) {
        auto& block = *it;
        const auto end_inst{block.end_inst};

        // If the block doesn't end with a branch we simply
        // need to link with the next block.
        if (!end_inst.IsTerminateInstruction()) {
            auto* next_block = get_block(block.end);
            block.branch_true = next_block;
            block.end_class = EndClass::Branch;
            next_block->num_predecessors++;
            continue;
        }

        // Find the branch targets from the instruction and link the blocks.
        // Note: Block end address is one instruction after end_inst.
        const u32 branch_pc = block.end - end_inst.length;
        u32 target_pc = 0;
        if (end_inst.opcode == Opcode::S_SETPC_B64 && jump_tables.contains(block.end_index)) {
            // linked by LowerJumpTables, after SplitDivergenceScopes
            block.end_class = EndClass::Branch;
            block.cond = IR::Condition::True;
            continue;
        }
        if (end_inst.opcode == Opcode::S_SETPC_B64) {
            auto tgt = ResolveSetPcTarget(inst_list, block.end_index, index_to_pc);
            ASSERT_MSG(tgt,
                       "S_SETPC_B64 without a resolvable offset at PC {:#x} (Index {}): Involved "
                       "instructions not recognized or invalid pattern",
                       branch_pc, block.end_index);
            target_pc = *tgt;
        } else {
            target_pc = end_inst.BranchTarget(branch_pc);
        }

        if (end_inst.IsUnconditionalBranch()) {
            auto* target_block = get_block(target_pc);
            block.branch_true = target_block;
            block.end_class = EndClass::Branch;
            target_block->num_predecessors++;
        } else if (end_inst.IsConditionalBranch()) {
            auto* end_block = get_block(block.end);
            block.end_class = EndClass::Branch;
            if (target_pc != block.end) {
                auto* target_block = get_block(target_pc);
                block.branch_true = target_block;
                block.branch_false = end_block;
                target_block->num_predecessors++;
            } else {
                block.branch_true = end_block;
                block.cond = IR::Condition::True;
            }
            end_block->num_predecessors++;
        } else if (end_inst.opcode == Opcode::S_ENDPGM) {
            block.end_class = EndClass::Exit;
        } else {
            UNREACHABLE();
        }
    }
}

void CFG::LowerJumpTables() {
    std::vector<Block*> pending;
    for (Block& block : blocks) {
        if (block.end_inst.opcode == Opcode::S_SETPC_B64 && !block.branch_true &&
            jump_tables.contains(block.end_index)) {
            pending.push_back(&block);
        }
    }
    for (Block* block : pending) {
        LowerJumpTable(*block, jump_tables.at(block->end_index));
    }
}

// A jump table becomes a chain of two-way branches: the block ending in S_SETPC_B64 tests the
// first case, each added (empty) block the next one, and the last added block's false edge goes
// to the last case. The added blocks hold no instructions (begin_index = end_index + 1). They must
// come right after the jump's block in the block order (the structurizer works in that order; at
// the end of the program it builds an if without a body), so their begin keys are the unused
// values just below the jump block's end: the block spans at least getpc, add, addc and setpc
// (16 bytes), and runs after SplitDivergenceScopes, which adds blocks at instruction addresses.
void CFG::LowerJumpTable(Block& block, const JumpTable& table) {
    const auto get_block = [this](u32 address) {
        auto it = blocks.find(address, Compare{});
        ASSERT_MSG(it != blocks.cend() && it->begin == address);
        return &*it;
    };
    const size_t n = table.cases.size();
    if (n == 1) {
        Block* target = get_block(table.cases[0].second);
        target->num_predecessors++;
        block.end_class = EndClass::Branch;
        block.cond = IR::Condition::True;
        block.branch_true = target;
        block.branch_false = nullptr;
        return;
    }
    // n - 1 two-way blocks: case c is taken on its compare; the last one's false edge is the last
    // case (the default). No block ends in an unconditional jump to the next block in the order:
    // the structurizer never links two adjacent blocks without a branch between them.
    Block* link = &block;
    for (size_t c = 0; c + 1 < n; ++c) {
        Block* target = get_block(table.cases[c].second);
        target->num_predecessors++;
        link->end_class = EndClass::Branch;
        link->cond = IR::Condition::Switch;
        link->switch_sgpr = static_cast<s32>(table.sgpr);
        link->switch_value = table.cases[c].first;
        link->branch_true = target;
        if (c + 2 == n) {
            Block* last = get_block(table.cases[n - 1].second);
            last->num_predecessors++;
            link->branch_false = last;
            break;
        }
        Block* next = block_pool.Create();
        const u32 key = block.end - static_cast<u32>(n - 2) + static_cast<u32>(c);
        ASSERT_MSG(key > block.begin, "jump table with {} cases in a {}-byte block", n,
                   block.end - block.begin);
        next->begin = key;
        next->end = key;
        next->begin_index = block.end_index + 1;
        next->end_index = block.end_index;
        next->end_inst = block.end_inst;
        next->num_predecessors = 1;
        const bool inserted = blocks.insert(*next).second;
        ASSERT_MSG(inserted, "jump table block key {:#x} is taken", next->begin);
        link->branch_false = next;
        link = next;
    }
}

void CFG::RemoveUnreachableBlocks() {
    // PS4Recomp: reachable from the entry, not just "has a predecessor": a block reached only
    // from removed blocks (code after a jump table's S_SETPC_B64 that no slot selects, and what
    // only it branches to) would otherwise stay, and its successors would have a predecessor
    // outside the post order (ComputeDominators crashes on it).
    if (blocks.empty()) {
        return;
    }
    std::vector<Block*> stack{&*blocks.begin()};
    std::vector<const Block*> reached;
    while (!stack.empty()) {
        Block* b = stack.back();
        stack.pop_back();
        if (std::ranges::find(reached, b) != reached.end()) {
            continue;
        }
        reached.push_back(b);
        if (b->end_class == EndClass::Branch) {
            for (Block* s : {b->branch_true, b->branch_false}) {
                if (s) {
                    stack.push_back(s);
                }
            }
        }
    }
    for (Block& b : blocks) {
        if (std::ranges::find(reached, &b) == reached.end()) {
            b.num_predecessors = 0;
        }
    }
    for (auto it = std::next(blocks.begin()); it != blocks.end();) {
        if (it->num_predecessors == 0) {
            LOG_WARNING(Render_Recompiler, "Removing unreachable block begin={:#x}", it->begin);
            it = blocks.erase(it);
        } else {
            it++;
        }
    }
}

std::string CFG::Dot() const {
    int node_uid{0};

    const auto name_of = [](const Block& block) { return fmt::format("\"{:#x}\"", block.begin); };

    std::string dot{"digraph shader {\n"};
    dot += fmt::format("\tsubgraph cluster_{} {{\n", 0);
    dot += fmt::format("\t\tnode [style=filled];\n");
    for (const Block& block : blocks) {
        const std::string name{name_of(block)};
        const auto add_branch = [&](Block* branch, bool add_label) {
            dot += fmt::format("\t\t{}->{}", name, name_of(*branch));
            if (add_label && block.cond != IR::Condition::True &&
                block.cond != IR::Condition::False) {
                dot += fmt::format(" [label=\"{}\"]", block.cond);
            }
            dot += '\n';
        };
        dot += fmt::format("\t\t{};\n", name);
        switch (block.end_class) {
        case EndClass::Branch:
            if (block.cond != IR::Condition::False) {
                add_branch(block.branch_true, true);
            }
            if (block.cond != IR::Condition::True) {
                add_branch(block.branch_false, false);
            }
            break;
        case EndClass::Exit:
            dot += fmt::format("\t\t{}->N{};\n", name, node_uid);
            dot +=
                fmt::format("\t\tN{} [label=\"Exit\"][shape=square][style=stripped];\n", node_uid);
            ++node_uid;
            break;
        }
    }
    dot += "\t\tlabel = \"main\";\n\t}\n";
    if (blocks.empty()) {
        dot += "Start;\n";
    } else {
        dot += fmt::format("\tStart -> {};\n", name_of(*blocks.begin()));
    }
    dot += fmt::format("\tStart [shape=diamond];\n");
    dot += "}\n";
    return dot;
}

} // namespace Shader::Gcn
