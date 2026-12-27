// SPDX-License-Identifier: GPL-2.0-or-later
/*
 * PS4Recomp - how many shader compiles are in flight now, for the notice in the window's corner
 * (ps4_compile_notice.h). Counters only: any thread, no lock, touched once per compile.
 *
 * Counted: Metal libraries, render and compute pipelines (asynchronous ones from their start to
 * their completion handler, kernels from when they are queued, synchronous ones while the call
 * runs). Not counted: GCN to MSL translations (about a millisecond each, a library follows), and
 * the renderer's own built-in shaders.
 */
#pragma once

#include <atomic>
#include <cstdint>

namespace ps4gnm_compile {

struct Status {
    std::atomic<int32_t> in_flight{0};
    std::atomic<uint32_t> warm_done{0}, warm_total{0}; // the start-up warm-up's shaders
    std::atomic<uint32_t> draws_waiting{0};            // draws of the last frame skipped: shader pending
    std::atomic<uint64_t> draws_seen{0};               // such draws up to the last frame
};
inline Status g_status;

// One asynchronous compile: Begin before it starts, End once in its completion.
inline void Begin() { g_status.in_flight.fetch_add(1, std::memory_order_relaxed); }
inline void End() { g_status.in_flight.fetch_sub(1, std::memory_order_relaxed); }

// A frame was presented; `skipped` draws were skipped for a pending compile since the start.
inline void NoteFrame(uint64_t skipped) {
    const uint64_t before = g_status.draws_seen.exchange(skipped, std::memory_order_relaxed);
    g_status.draws_waiting.store((uint32_t)(skipped - before), std::memory_order_relaxed);
}

// A compile on the calling thread.
struct Scope {
    Scope() { Begin(); }
    ~Scope() { End(); }
    Scope(const Scope&) = delete;
    Scope& operator=(const Scope&) = delete;
};

} // namespace ps4gnm_compile
