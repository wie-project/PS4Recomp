// SPDX-License-Identifier: GPL-2.0-or-later
// PS4Recomp - PS4_GNM_MATH=relaxed (off by default): pixel and compute shaders are compiled with Metal's relaxed maths
// (MTLMathModeRelaxed: reassociation, contraction and the fast functions; NaNs and infinities are kept). The pure part, on
// the MSL's text; host test tests/gnmdriver/shader_math_unit.cpp.
//
// Not: vertex shaders (and what captures and expands their triangles), whose positions must come out alike in every pass;
// and pixel shaders that decide about depth (they export it, or draw no color and only discard), for the same reason.
//
// The text says which maths it is compiled with: a mark (a pragma, which also asks for them) is in the texts that are
// relaxed. So they have hashes of their own, and the library store, the pipeline archives and the record keep them beside
// the strict ones, which stay as they are. Tests for NaN are made of the bits: nothing the compiler may assume touches them.
#ifndef PS4_GNM_SHADER_MATH_H
#define PS4_GNM_SHADER_MATH_H

#include <stdlib.h>
#include <string.h>

#include <string>

namespace ps4gnm {

constexpr char kRelaxedMathMark[] = "#pragma METAL fp math_mode(relaxed)\n";

inline bool RelaxedMathOn() {
    static const bool on = [] {
        const char* v = getenv("PS4_GNM_MATH");
        return v && !strcmp(v, "relaxed");
    }();
    return on;
}
// Whether a text is to be compiled with relaxed maths.
inline bool HasRelaxedMath(const char* msl) { return msl && strstr(msl, kRelaxedMathMark); }

// A pixel (pixel) or compute shader's text, made relaxed; as it is if it must stay strict.
inline std::string RelaxedMath(const std::string& msl, bool pixel) {
    static const char kUsing[] = "using namespace metal;\n";
    const size_t at = msl.find(kUsing);
    if (at == std::string::npos || HasRelaxedMath(msl.c_str())) return msl;
    if (pixel && (msl.find("[[color(") == std::string::npos || msl.find("[[depth(") != std::string::npos)) return msl;
    std::string out = msl.substr(0, at + sizeof(kUsing) - 1);
    out += kRelaxedMathMark;
    out += "inline bool ps4_isnan(float x) { return (as_type<uint>(x) & 0x7fffffffu) > 0x7f800000u; }\n"
           "template <int N> inline vec<bool, N> ps4_isnan(vec<float, N> x)\n"
           "{ return (as_type<vec<uint, N>>(x) & 0x7fffffffu) > 0x7f800000u; }\n";
    const auto word = [](char c) { return (c >= 'a' && c <= 'z') || (c >= 'A' && c <= 'Z') || (c >= '0' && c <= '9') || c == '_'; };
    for (size_t i = at + sizeof(kUsing) - 1; i < msl.size();) {
        const size_t p = msl.find("isnan(", i);
        if (p == std::string::npos) {
            out.append(msl, i, std::string::npos);
            break;
        }
        out.append(msl, i, p - i);
        if (!word(msl[p - 1])) out += "ps4_";
        out += "isnan(";
        i = p + 6;
    }
    return out;
}

} // namespace ps4gnm

#endif // PS4_GNM_SHADER_MATH_H
