// PS4_GNM_TEX_MIP_SKIP (low-memory texture quality, docs/gpu-memory-budget.md): the largest levels of big sampled
// block-compressed 2D textures are left out of their Metal textures, as LevelsLeftOut already does for the levels
// before BASE_LEVEL. One level less is a quarter of the memory. Sampling at LOD 0 then reads guest level `skip`
// (half / quarter texture detail); size queries see the smaller texture. Pure logic, tested in
// tests/gnmdriver/mipskip_unit.cpp.
#pragma once
#include <stdint.h>
#include <stdlib.h>

namespace ps4gnm_mipskip {

struct Policy {
    uint32_t skip = 0;        // levels to leave out (0 = off, at most 3)
    uint32_t min_dim = 1024;  // only textures whose larger side is at least this
};

// skip: PS4_GNM_TEX_MIP_SKIP ("1".."3", else off); min: PS4_GNM_TEX_MIP_SKIP_MIN (texels, >= 64, default 1024).
inline Policy ParsePolicy(const char* skip, const char* min) {
    Policy p;
    if (skip && skip[0] >= '1' && skip[0] <= '3' && skip[1] == 0) p.skip = (uint32_t)(skip[0] - '0');
    if (min) {
        char* end = nullptr;
        const unsigned long v = strtoul(min, &end, 10);
        if (end && *end == 0 && v >= 64 && v <= 16384) p.min_dim = (uint32_t)v;
    }
    return p;
}

// Levels to leave out of a w x h texture with `levels` levels (all of them in the Metal texture otherwise):
// at most p.skip, never the last level, never so many that the smaller side drops under 4 texels (one BC block);
// only textures whose larger side is at least p.min_dim are touched.
inline uint32_t LevelsToSkip(const Policy& p, uint32_t w, uint32_t h, uint32_t levels) {
    if (!p.skip || levels < 2) return 0;
    const uint32_t big = w > h ? w : h, small = w < h ? w : h;
    if (big < p.min_dim) return 0;
    uint32_t k = 0;
    while (k < p.skip && k + 1 < levels && (small >> (k + 1)) >= 4) ++k;
    return k;
}

// Level of the Metal texture a view of T# base level `base_level` starts at, when its first `first_level` guest
// levels were left out (levels before the first present one read the first present one).
inline uint32_t ViewBaseLevel(uint32_t base_level, uint32_t first_level) {
    return base_level > first_level ? base_level - first_level : 0;
}

} // namespace ps4gnm_mipskip
