// SPDX-License-Identifier: GPL-2.0-or-later
// PS4Recomp - the command processor's quick answer to "does this shader permutation fit this
// draw?" (PS4_GNM_FAST_FIT=1). Not a memo of draws: the resources (T#s, V#s, S#s in the draw's
// flattened user data) are compared with the permutation's every time. All that is kept is the
// register state the permutation was last found to fit in full; it counts only where the
// draw's is the same, byte for byte, and a permutation never changes.
#pragma once

#include <stddef.h>
#include <stdint.h>
#include <string.h>

#include <atomic>
#include <type_traits>

struct gcn_shader;

namespace ps4gnm {

// What GetShader knows of a permutation. CP thread.
template <class RuntimeInfo>
class FastFit {
public:
    static_assert(std::is_trivially_copyable<RuntimeInfo>::value, "compared as bytes");
    // The permutation, first in its list, was found to fit a draw with this register state.
    void Fitted(const RuntimeInfo& rt) {
        memcpy(&rt_, &rt, sizeof(rt));
        known_ = true;
    }
    // Whether the permutation's register state is known to be the draw's; resources apart.
    bool SameState(const RuntimeInfo& rt) const { return known_ && memcmp(&rt_, &rt, sizeof(rt)) == 0; }

private:
    RuntimeInfo rt_;
    bool known_ = false;
};

struct FastFitCounts {
    std::atomic<uint64_t> fit{0}, full{0}, checked{0}, differ{0};
};

} // namespace ps4gnm
