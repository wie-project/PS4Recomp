// Guest memory windows for no-copy MTLBuffers (see GuestBuffer in ps4_gnm_draw.mm).
#pragma once
#include <stdint.h>

// Guest memory is exposed to Metal in 64 MiB aligned windows. The guest NULL page area
// [0, PS4_GNM_WINDOW0_BASE) may be PROT_NONE (PS4_NULL_GUARD=1), and
// newBufferWithBytesNoCopy fails on a range containing inaccessible pages, so window 0
// starts at PS4_GNM_WINDOW0_BASE (16 KiB aligned, as no-copy buffers require).
#define PS4_GNM_WINDOW_SIZE (64ull << 20)
#define PS4_GNM_WINDOW0_BASE 0x10000ull

// Computes the buffer range [*base, *end) covering guest [addr, addr + size). *base is the
// window start (PS4_GNM_WINDOW0_BASE for window 0), *end a window end clamped to
// mem_size (16 KiB aligned). *nwin is the number of windows spanned. Returns 0 when the
// range cannot be mapped (empty, out of guest memory, or inside the NULL page area).
static inline int ps4_gnm_guest_window_range(uint64_t addr, uint64_t size, uint64_t mem_size,
                                             uint64_t *base, uint64_t *end, uint64_t *nwin) {
    if (addr < PS4_GNM_WINDOW0_BASE || size == 0 || addr >= mem_size || size > mem_size - addr) return 0;
    const uint64_t aligned = addr & ~(PS4_GNM_WINDOW_SIZE - 1);
    uint64_t e = (addr + size + PS4_GNM_WINDOW_SIZE - 1) & ~(PS4_GNM_WINDOW_SIZE - 1);
    if (e > mem_size) e = mem_size & ~16383ull;
    if (e <= addr) return 0;
    *nwin = (e - aligned + PS4_GNM_WINDOW_SIZE - 1) / PS4_GNM_WINDOW_SIZE;
    *base = aligned ? aligned : PS4_GNM_WINDOW0_BASE;
    *end = e;
    return 1;
}

// The tightest no-copy window over guest [addr, addr + size): its 16 KiB pages, [*base, *end), kept
// above PS4_GNM_WINDOW0_BASE and below mem_size. GuestBuffer binds a small range through a shared
// window around it (16 MiB, or 2 MiB aligned across a boundary); when that window has holes (a
// guest that reserves address space and maps 64 KiB pieces into it leaves PROT_NONE reservations
// beside its buffers) the range's own pages may still all be mapped. Returns 0 when there is no
// such window or when it is the window [cur_base, cur_end) already tried.
static inline int ps4_gnm_guest_tight_range(uint64_t addr, uint64_t size, uint64_t mem_size, uint64_t cur_base,
                                            uint64_t cur_end, uint64_t *base, uint64_t *end) {
    if (addr < PS4_GNM_WINDOW0_BASE || size == 0 || addr >= mem_size || size > mem_size - addr) return 0;
    const uint64_t b = addr & ~16383ull;
    uint64_t e = (addr + size + 16383ull) & ~16383ull;
    if (e > (mem_size & ~16383ull)) e = mem_size & ~16383ull;
    if (e <= addr || e - addr < size) return 0;
    if (b == cur_base && e == cur_end) return 0;
    *base = b < PS4_GNM_WINDOW0_BASE ? PS4_GNM_WINDOW0_BASE : b;
    *end = e;
    return 1;
}

// Cuts the window [*base, *end) around guest [addr, addr + size) back to the memory the guest has
// mapped next to it: up to the nearest unmapped range on either side. A no-copy buffer makes the GPU
// driver wire every page it covers, which allocates a zero page for each address the guest never
// mapped; host guest memory is one anonymous mapping, so those pages stay allocated after the buffer
// is gone. `unmapped`: `n` ranges [start, end) of guest addresses with nothing mapped, sorted and
// disjoint (recomp_vm_unmapped_ranges). The window only shrinks, always covers the range and stays
// 16 KiB aligned. An unmapped range that the bound range itself touches cuts nothing.
static inline void ps4_gnm_guest_window_trim(uint64_t addr, uint64_t size, const uint64_t (*unmapped)[2],
                                             uint64_t n, uint64_t *base, uint64_t *end) {
    const uint64_t last = addr + size;
    uint64_t lo = 0, hi = n; // the first range that ends above *base
    while (lo < hi) {
        const uint64_t mid = lo + (hi - lo) / 2;
        if (unmapped[mid][1] <= *base) lo = mid + 1;
        else hi = mid;
    }
    for (uint64_t i = lo; i < n && unmapped[i][0] < *end; ++i) {
        if (unmapped[i][1] <= addr) {
            const uint64_t b = unmapped[i][1] & ~16383ull; // a page with mapped bytes stays
            if (b > *base) *base = b;
        } else if (unmapped[i][0] >= last) {
            const uint64_t e = (unmapped[i][0] + 16383ull) & ~16383ull;
            if (e < *end) *end = e;
            return;
        }
    }
}
