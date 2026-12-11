// SPDX-License-Identifier: GPL-2.0-or-later
// PS4Recomp - PS4_GNM_FILL_HLE=1 with PS4_GNM_FILL_COMMIT=2 (ps4_gnm_draw.mm): the order on the GPU
// that the wait for a known fill also gave.
#ifndef PS4_GNM_FILL_ORDER_H
#define PS4_GNM_FILL_ORDER_H

#include <stdint.h>

#include <vector>

namespace ps4gnm {

// The wait for a fill came before the first work that reads, on the CPU, a table the fill writes; and
// all the work before it was then done before any after it. Without the wait, the dispatches of one
// concurrent compute encoder run at once unless a barrier is between them. So a barrier goes where the
// wait was: whatever the waits kept in order stays in order. (A barrier put in meanwhile for another
// reason does not count: it was not where the wait was. Every encoder starts with a barrier after all
// work before it, so across encoders nothing is needed.) Encoder thread. encoder: the open one's serial.
class GnmFillOrder {
public:
    // A known fill of [addr, addr + size) is encoded. True: put a barrier before it, it fills what an
    // earlier one did with nothing in between.
    bool Fill(uint64_t encoder, uint64_t addr, uint64_t size) {
        Open(encoder);
        const bool again = Overlaps(addr, size);
        if (size && !again) fills_.push_back({addr, size});
        return again;
    }
    // Work that reads [addr, addr + size) on the CPU is encoded. True: the wait was here, put a
    // barrier before it.
    bool Read(uint64_t encoder, uint64_t addr, uint64_t size) {
        Open(encoder);
        if (!Overlaps(addr, size)) return false;
        fills_.clear(); // the wait waited for all of them
        return true;
    }

private:
    struct Range {
        uint64_t addr, size;
    };
    void Open(uint64_t encoder) {
        if (encoder == encoder_) return;
        encoder_ = encoder;
        fills_.clear();
    }
    bool Overlaps(uint64_t addr, uint64_t size) const {
        for (const Range& f : fills_)
            if (f.addr < addr + size && addr < f.addr + f.size) return true;
        return false;
    }
    uint64_t encoder_ = UINT64_MAX;
    std::vector<Range> fills_; // since the last place a wait was
};

} // namespace ps4gnm

#endif // PS4_GNM_FILL_ORDER_H
