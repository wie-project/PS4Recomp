// SPDX-License-Identifier: GPL-2.0-or-later
// Host test of ps4_gnm_shader_math.h. tools/shader_math_unit.sh
#include "ps4_gnm_shader_math.h"

#include <cstdio>

using namespace ps4gnm;

static void Check(bool ok, const char* message) {
    if (!ok) {
        std::fprintf(stderr, "FAIL: %s\n", message);
        std::exit(1);
    }
}

int main() {
    const std::string head = "#include <metal_stdlib>\n#include <simd/simd.h>\n\nusing namespace metal;\n\n";
    const std::string ps = head + "struct main0_out\n{\n    float4 mrt0 [[color(0)]];\n};\nfragment main0_out main0()\n{\n"
                                  "    bool a = isnan(x), b = my_isnan(x) || ps4_isnan(y) || (isnan(1.0 / z));\n}\n";
    const std::string r = RelaxedMath(ps, true);
    Check(HasRelaxedMath(r.c_str()) && !HasRelaxedMath(ps.c_str()), "a pixel shader is marked");
    Check(r.find(kRelaxedMathMark) == head.size() - 1, "behind the library's headers");
    Check(r.find("a = ps4_isnan(x), b = my_isnan(x) || ps4_isnan(y) || (ps4_isnan(1.0 / z))") != std::string::npos,
          "tests for NaN go by the bits; names that end alike stay");
    Check(RelaxedMath(r, true) == r, "once");
    const std::string cs = head + "kernel void main0()\n{\n}\n";
    Check(HasRelaxedMath(RelaxedMath(cs, false).c_str()), "a kernel is");
    // what decides about depth stays strict
    const std::string exports = head + "struct main0_out\n{\n    float4 mrt0 [[color(0)]];\n    float gl_FragDepth [[depth(any)]];\n};\n";
    const std::string discards = head + "fragment void main0()\n{\n    discard_fragment();\n}\n";
    Check(RelaxedMath(exports, true) == exports, "a pixel shader that exports depth is not");
    Check(RelaxedMath(discards, true) == discards, "nor one that draws no color");
    Check(RelaxedMath("kernel void main0() {}", false) == "kernel void main0() {}", "nor a text of another kind");
    std::printf("PASS shader math\n");
}
