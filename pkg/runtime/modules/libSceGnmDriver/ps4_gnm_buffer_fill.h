// SPDX-License-Identifier: GPL-2.0-or-later
#pragma once

#include <cstdint>

namespace ps4gnm {

// A dispatch that can be a fill: it stores to one guest buffer and no image, and reads only small
// constant buffers (the value, a size). A read buffer of another size is the source of a copy (The
// Last of Us copies HTILE; taken for a fill, that cleared the depth it copied to). Any other shader
// whose buffer starts where CMASK/HTILE was at some time writes memory the guest reuses (Hogwarts
// Legacy skins vertices and sorts particles there). More than one constant input is a fill only for
// a shader without XOR, shadPS4's test for a metadata write that is not a clear
// (Rasterizer::IsComputeMetaClear: tiled addressing XORs, and so do sort networks): Hollow Knight:
// Silksong clears CMASK with a shader reading a 16-byte value and a 4-byte size.
// `bytes_of(i)` of each buffer `is_guest(b)` accepts: the size of its V#, 0 if unknown.
constexpr uint32_t kMaxFillValueBytes = 256;

template <class Buffers, class IsGuest, class BytesOf>
bool IsBufferFill(const Buffers& buffers, bool has_images, bool has_xor, IsGuest is_guest, BytesOf bytes_of) {
    uint32_t stored = 0, read = 0;
    for (uint32_t i = 0; i < buffers.size(); ++i) {
        if (!is_guest(buffers[i])) continue;
        if (buffers[i].is_written) ++stored;
        else if ((++read > 1 && has_xor) || bytes_of(i) > kMaxFillValueBytes) return false;
    }
    return !has_images && stored == 1;
}

} // namespace ps4gnm
