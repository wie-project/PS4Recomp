// SPDX-License-Identifier: GPL-2.0-or-later
#pragma once

#include <cstddef>
#include "gcn_recompiler.h"

namespace ps4gnm {

struct CopyShaderControl {
    uint32_t dst_idx;
    uint32_t src_idx;
    uint32_t end;
};
static_assert(sizeof(CopyShaderControl) == 12);

struct CopyShaderBuffers {
    gcn_buffer_desc control, source, destination;
};

// shadPS4's ExecuteCopyShaderHLE identifies the program by its GCN hash.
template <typename ReadBuffer>
bool MatchCopyShader(uint64_t program_hash, uint32_t x, uint32_t y, uint32_t z, uint64_t indirect_addr,
                     const gcn_buffer_binding* bindings, size_t count, ReadBuffer read, CopyShaderBuffers& out) {
    if (program_hash != 0xfefebf9full || x == 0 || y != 1 || z != 1 || indirect_addr) return false;

    uint32_t indices[3];
    size_t n = 0;
    for (size_t i = 0; i < count; ++i) {
        const auto& binding = bindings[i];
        if (binding.type != GCN_BUFFER_GUEST) continue;
        const bool destination = n == 2;
        if (n == 3 || binding.is_read == destination || binding.is_written != destination) return false;
        indices[n++] = static_cast<uint32_t>(i);
    }
    if (n != 3) return false;

    gcn_buffer_desc* const descriptors[] = {&out.control, &out.source, &out.destination};
    for (size_t i = 0; i < n; ++i) {
        auto& bd = *descriptors[i];
        if (!read(indices[i], bd) || !bd.valid || !bd.base_address || (bd.base_address & 3) ||
            bd.swizzle_enable || bd.add_tid_enable || !bd.size_bytes)
            return false;
    }
    const uint32_t stride = out.source.stride;
    return out.control.stride == sizeof(CopyShaderControl) &&
           static_cast<uint64_t>(x) * sizeof(CopyShaderControl) <= out.control.size_bytes &&
           stride && (stride & 3) == 0 && stride == out.destination.stride;
}

} // namespace ps4gnm
