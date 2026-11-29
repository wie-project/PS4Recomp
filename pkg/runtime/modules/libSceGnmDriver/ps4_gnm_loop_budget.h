// SPDX-License-Identifier: GPL-2.0-or-later
// PS4Recomp - iteration budget for the loops of translated guest shaders.
//
// A guest loop that never ends on the host (wrong data or a translation error) hangs the GPU,
// and with it the whole Mac. Every invocation of a translated shader therefore gets a budget of
// loop iterations; a loop that finds it used up is left, and the shader is named in the log.
#pragma once

#include <stdint.h>
#include <stdio.h>

#include <string>
#include <vector>

namespace ps4gnm {

// shortcut: one fixed budget per invocation, far above what the shaders seen so far need; a title
// that legitimately loops longer needs PS4_GNM_LOOP_BUDGET (0: no budget).
constexpr uint32_t kShaderLoopBudget = 1u << 16;

// msl (as SPIRV-Cross writes it: braces on their own lines) with the budget added to every loop.
// log: also report an exhausted budget with os_log (compile with enableLogging). Loops with a
// threadgroup barrier count on their own: all threads run them in step, so they leave together,
// and a loop the threads run differently must not change when that happens.
// The budget is spent on the back edge (before the loop's `continue`s and at the end of its body), so
// that the compiler still sees which loops run once (EXEC waterfalls on a uniform value) and drops
// their back edge with the check: at the head, the check made Hogwarts Legacy's tile lighting three
// times as slow. A `break` inside a switch would not leave the loop: such a loop is checked at its
// head.
inline std::string AddLoopBudget(const std::string& msl, uint32_t budget, bool log, uint64_t id) {
    if (!budget) return msl;
    std::vector<std::string> lines;
    for (size_t at = 0; at < msl.size();) {
        size_t end = msl.find('\n', at);
        if (end == std::string::npos) end = msl.size();
        lines.push_back(msl.substr(at, end - at));
        at = end + 1;
    }
    auto code = [&](size_t i) {
        const size_t p = lines[i].find_first_not_of(' ');
        return p == std::string::npos ? std::string() : lines[i].substr(p);
    };
    std::vector<std::string> add(lines.size()); // appended after line i
    std::vector<std::string> before(lines.size());
    unsigned loops = 0; // numbered in source order, to name the one that ran out
    size_t function_open = 0; // the "{" in column 0 of the current top-level block
    bool declared[2] = {};
    for (size_t i = 0; i + 1 < lines.size(); ++i) {
        if (lines[i] == "{") {
            function_open = i;
            declared[0] = declared[1] = false;
            continue;
        }
        const std::string head = code(i);
        if (head != "do" && head.rfind("for (", 0) != 0 && head.rfind("while (", 0) != 0) continue;
        if (code(i + 1) != "{") continue; // the "while (...);" closing a do loop
        const std::string close = lines[i + 1].substr(0, lines[i + 1].find('{')) + "}";
        // a do loop closes with "} while (...);"
        const auto closes = [&](size_t k) { return lines[k].compare(0, close.size(), close) == 0; };
        bool sync = false, has_switch = false;
        size_t end = i + 2;
        for (; end < lines.size() && !closes(end); ++end) {
            if (lines[end].find("threadgroup_barrier(") != std::string::npos) sync = true;
            if (code(end).rfind("switch (", 0) == 0) has_switch = true;
        }
        const std::string var = sync ? "ps4SyncBudget" : "ps4LoopBudget";
        if (!declared[sync]) {
            add[function_open] += "    uint " + var + " = " + std::to_string(budget) + "u;\n";
            declared[sync] = true;
        }
        const unsigned loop = loops++;
        std::string check = "if (" + var + " <= 1u) { ";
        if (log) {
            char msg[112];
            snprintf(msg, sizeof(msg), "shader loop budget exhausted (msl %016llx loop %u)",
                     (unsigned long long)id, loop);
            check += "if (" + var + " == 1u) { os_log_default.log(\"" + msg + "\"); } ";
        }
        check += var + " = 0u; break; } " + var + "--;\n";
        if (has_switch || end == lines.size()) {
            add[i + 1] += check;
            continue;
        }
        before[end] = check + before[end];
        // a nested loop, later in the source, replaces the check of the continues in it
        for (size_t k = i + 2; k < end; ++k) {
            if (code(k) == "continue;") before[k] = check;
        }
    }
    if (!loops) return msl;
    std::string out;
    out.reserve(msl.size() + 512);
    for (size_t i = 0; i < lines.size(); ++i) {
        out += before[i];
        out += lines[i];
        out += '\n';
        out += add[i];
        if (log && lines[i] == "#include <metal_stdlib>") out += "#include <metal_logging>\n";
    }
    return out;
}

} // namespace ps4gnm
