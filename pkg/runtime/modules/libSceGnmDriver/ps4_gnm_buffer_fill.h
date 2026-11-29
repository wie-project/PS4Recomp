// SPDX-License-Identifier: GPL-2.0-or-later
#pragma once

#include <cstdint>

namespace ps4gnm {

// A dispatch that can be a fill: it stores to one guest buffer, reads at most one other, the value in a
// small constant buffer, and no image. A read buffer of another size is the source of a copy (The Last of
// Us copies HTILE; taken for a fill, that cleared the depth it copied to). Any other shader whose buffer
// starts where CMASK/HTILE was at some time writes memory the guest reuses (Hogwarts Legacy skins
// vertices and sorts particles there).
// `bytes_of(i)` of each buffer `is_guest(b)` accepts: the size of its V#, 0 if unknown.
constexpr uint32_t kMaxFillValueBytes = 256;

template <class Buffers, class IsGuest, class BytesOf>
bool IsBufferFill(const Buffers& buffers, bool has_images, IsGuest is_guest, BytesOf bytes_of) {
    uint32_t stored = 0, read = 0;
    for (uint32_t i = 0; i < buffers.size(); ++i) {
        if (!is_guest(buffers[i])) continue;
        if (buffers[i].is_written) ++stored;
        else if (++read > 1 || bytes_of(i) > kMaxFillValueBytes) return false;
    }
    return !has_images && stored == 1;
}

} // namespace ps4gnm
