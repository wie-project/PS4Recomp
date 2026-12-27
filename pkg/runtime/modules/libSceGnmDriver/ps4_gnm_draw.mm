// SPDX-License-Identifier: GPL-2.0-or-later
/*
 * PS4Recomp - native Metal rendering backend for the GNM command processor (see ps4_gnm_draw.h).
 *
 * The draw / dispatch logic follows shadPS4's Vulkan renderer:
 *   src/video_core/renderer_vulkan/vk_rasterizer.cpp      (Draw, DispatchDirect, BindResources,
 *                                                          BindBuffers, BindTextures,
 *                                                          BeginRendering, FilterDraw,
 *                                                          UpdateViewportScissorState)
 *   src/video_core/renderer_vulkan/vk_pipeline_cache.cpp  (shader permutations, runtime info)
 *   src/video_core/renderer_vulkan/vk_graphics_pipeline.cpp (vertex inputs, pipeline state)
 *   src/video_core/renderer_vulkan/liverpool_to_vk.cpp    (ColorBufferClearValue, quad lists)
 *   src/video_core/amdgpu/regs.cpp                        (Regs::SetDefaults)
 * SPDX-FileCopyrightText: Copyright 2024-2026 shadPS4 Emulator Project
 * SPDX-License-Identifier: GPL-2.0-or-later
 *
 * Environment:
 *   PS4_GNM_METAL_DRAW=0     disable GPU work (fences/interrupts still produced)
 *   PS4_GNM_TRACE=<n>        log every draw/dispatch of the first n submits that contain work
 *   PS4_GNM_MSL_DUMP=<dir>   write the generated MSL of every compiled shader
 *   PS4_GNM_GPU_TIMEOUT=<ms> command buffer watchdog (default 4000)
 *   PS4_GNM_NO_DEPTH_COMPANION_MERGE=1  retain conservative guest-range splits (A/B diagnosis)
 */

#import <Foundation/Foundation.h>
#import <Metal/Metal.h>
#import <ImageIO/ImageIO.h>
#import <CoreGraphics/CoreGraphics.h>

#include <dispatch/dispatch.h>
#include <dirent.h>
#include <time.h>
#include <stdarg.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <pthread.h>
#include <sys/mman.h>
#include <sys/stat.h>
#include <sys/sysctl.h>
#include <unistd.h>

#include <algorithm>
#include <array>
#include <atomic>
#include <deque>
#include <memory>
#include <optional>
#include <condition_variable>
#include <deque>
#include <mutex>
#include <thread>
#include <string>
#include <unordered_map>
#include <unordered_set>
#include <vector>
#include <unistd.h>

#include <map>
#include <set>

#include <mach/mach.h>
#include <mach/mach_vm.h>
#include <mach-o/dyld.h>
#include <mach-o/loader.h>

#include "gcn_recompiler.h"
#include "ps4_gnm_draw.h"
#include "ps4_gnm_lod_stats.h"
#include "ps4_gnm_completion_fence.h"
#include "ps4_gnm_depth_companion.h"
#include "ps4_gnm_compute_hazard.h"
#include "ps4_gnm_flat_hazard.h"
#include "ps4_gnm_guest_window.h"
#include "ps4_gnm_membudget.h"
#include "ps4_gnm_frame_gaps.h"
#include "ps4_gnm_fast_fit.h"
#include "ps4_gnm_pending_writes.h"
#include "ps4_gnm_record_writes.h"
#include "ps4_gnm_buffer_fill.h"
#include "ps4_gnm_copy_shader.h"
#include "ps4_gnm_fill_check.h"
#include "ps4_gnm_prep_pool.h"
#include "ps4_gnm_rectlist.h"
#include "ps4_gnm_push_data.h"
#include "ps4_gnm_clear_color.h"
#include "ps4_gnm_resources.h"
#include "ps4_gnm_shader_cache.h"
#include "ps4_gnm_expansions.h"
#include "ps4_gnm_pipeline_archive.h"
#include "ps4_gnm_pipeline_state.h"
#include "ps4_gnm_prepare.h"
#include "ps4_gnm_guest_record.h"
#include "ps4_gnm_compile_options.h"
#include "ps4_gnm_library_store.h"
#include "ps4_gnm_loop_budget.h"
#include "ps4_gnm_capture.h"
#include "ps4_gnm_kernel_compile.h"
#include "ps4_gnm_compile_status.h"
#include "ps4_gnm_backend.h"
#include "ps4_gnm_backend_metal3.h"
#include "ps4_gnm_backend_replay.h"
#include "ps4_gnm_tessellator.h"
#include "ps4_gnm_upload_arena.h"
#include "ps4_gnm_util_passes.h"
#include "ps4_gnm_vertex_layout.h"
#include "ps4_metal_screen.h"
#include "ps4_hitch.h"

extern "C" uint64_t ps4_gnm_take_cp_ns(void);
extern "C" void ps4_gnm_print_sync_stats(void);
extern "C" uint64_t ps4_gnm_sync_total(void);
extern "C" uint64_t ps4_gnm_peek_cp_ns(void);
extern "C" void ps4_fiber_print_stats(int frames);
extern "C" void ps4_sync_print_stats(int frames);

// Debug request from PS4_PAD_CTL: bit 0 = dump render targets of the next present, bit 1 =
// dump the color target after every draw of the next present (needs PS4_SCREENSHOT_DIR),
// bit 2 = trace the work of the next present ([gnm-trace] lines).
extern "C" volatile int g_ps4_gnm_dump_request;
volatile int g_ps4_gnm_dump_request;

extern "C" void ps4_host_quit(int code) __attribute__((noreturn));
extern "C" int32_t sceKernelIsNeoMode(void);

// gcn-recompiler's fit/gcn_fit.cpp. The definitions here are for a library without it: -2, and
// PS4_GNM_FAST_FIT and PS4_GNM_FLAT_FAST=2 stay off.
extern "C" __attribute__((weak, visibility("default"))) int gcn_shader_sharps_fit(const gcn_shader*, const uint32_t*, size_t) {
    return -2;
}
extern "C" __attribute__((weak, visibility("default"))) int gcn_shader_build_flatbuf_simple(
    const gcn_shader*, const uint32_t*, const uint8_t*, uint64_t, uint32_t*, size_t, gcn_observe_read_fn, void*) {
    return -2;
}

namespace ps4draw {
using namespace ps4gnm;

struct DrawRec;

namespace {

// =====================================================================================
// Logging (rate limited per key: first 8 occurrences, then at powers of two)
// =====================================================================================
std::mutex g_log_mu;
std::unordered_map<std::string, uint64_t> g_log_counts;

void RLog(const char* key, const char* fmt, ...) __attribute__((format(printf, 2, 3)));
void RLog(const char* key, const char* fmt, ...) {
    uint64_t n;
    {
        std::lock_guard<std::mutex> lk(g_log_mu);
        n = ++g_log_counts[key];
    }
    if (n > 8 && (n & (n - 1)) != 0) return;
    char buf[2048];
    va_list ap;
    va_start(ap, fmt);
    vsnprintf(buf, sizeof(buf), fmt, ap);
    va_end(ap);
    if (n > 8)
        fprintf(stderr, "[gnm-draw] %s (x%llu)\n", buf, (unsigned long long)n);
    else
        fprintf(stderr, "[gnm-draw] %s\n", buf);
}

// The registers a draw / dispatch reads after it is handed to the encoder thread: the CP keeps
// changing the live register file meanwhile. Reads outside these ranges are logged.
struct RegSnapRange {
    uint16_t lo, hi;
};
constexpr RegSnapRange kRegSnapRanges[] = {
    {0xA000, 0xA020}, {0xA100, 0xA190}, {0xA200, 0xA210}, {0xA280, 0xA282}, {0xA290, 0xA2B0}, {0xA2D0, 0xA310}};
// index in RegSnap::a of the context registers 0xA000..0xA30F (0xFFFF: not captured)
struct RegSnapIndex {
    uint16_t at[0x310];
    constexpr RegSnapIndex() : at() {
        for (uint32_t i = 0; i < 0x310; ++i) at[i] = 0xFFFF;
        uint32_t o = 0;
        for (const RegSnapRange& g : kRegSnapRanges) {
            for (uint32_t r = g.lo; r < g.hi; ++r) at[r - 0xA000] = (uint16_t)(o + r - g.lo);
            o += g.hi - g.lo;
        }
    }
};
constexpr RegSnapIndex kRegSnapIndex{};

struct RegSnap {
    using Range = RegSnapRange;
    static constexpr const auto& kRanges = kRegSnapRanges;
    static constexpr uint32_t kSize = [] {
        uint32_t size = 0;
        for (const auto& range : kRegSnapRanges) size += range.hi - range.lo;
        return size;
    }();
    uint32_t a[kSize];
    uint32_t cs_num_thread[3]; // COMPUTE_NUM_THREAD_X/Y/Z
    uint32_t object_id;        // Neo object ID (its public name is not known)
    void Capture(const uint32_t* r) {
        uint32_t o = 0;
        for (const Range& g : kRanges) {
            memcpy(a + o, r + g.lo, (g.hi - g.lo) * 4u);
            o += g.hi - g.lo;
        }
        memcpy(cs_num_thread, r + 0x2E07, sizeof(cs_num_thread));
        object_id = r[0xC248];
    }
    uint32_t operator[](uint32_t reg) const {
        if (reg - 0xA000u < 0x310u) {
            const uint16_t o = kRegSnapIndex.at[reg - 0xA000u];
            if (o != 0xFFFF) return a[o];
        }
        if (reg >= 0x2E07 && reg < 0x2E0A) return cs_num_thread[reg - 0x2E07];
        if (reg == 0xC248) return object_id;
        RLog("regsnap", "register 0x%x read after the draw left the CP (not in the snapshot); read as 0", reg);
        return 0;
    }
};

// =====================================================================================
// Guest memory dispatch tickets (see "Guest memory dispatches" below). A guest memory dispatch
// encoded without a CPU wait is ticket t: the GPU signals ev = 2t - 1 once it ran, the CPU
// signals 2t once the dispatch's result is final, and work encoded after it waits for 2t. Every
// wait of the CPU for the GPU sleeps on cv, fed by the command buffer completion handlers and
// the ticket listener (state changes are published with GmNotify).
// =====================================================================================
// Callbacks on Metal's completion threads (command buffer completions, shared-event listeners)
// reach this file's static objects. After a crash the backend outlives exit(1) (BackendDelete),
// so its command buffers keep completing while static destruction runs: a late callback locked
// a destroyed std::mutex ("mutex lock failed: Invalid argument", CommitDoneFn). ReleaseBackend
// closes the gate on a crash's way out and waits for the callbacks inside; later ones return at
// once. Atomics only: the gate itself is never destroyed in a way a late callback could see.
// Function-local statics with destructors are heap objects that are never destroyed in this file
// and ps4_gnm_metal.mm (`static T& x = *new T;`): constructed at first use, possibly after the
// exit handlers (ReleaseBackend, StopGfxWatchdog) were registered, they would be destroyed before
// those handlers run, while the queue wait thread, the encoder or a completion still uses them.
struct CompletionGate {
    std::atomic<bool> closed{false};
    std::atomic<int> inside{0};
    bool Enter() {
        inside.fetch_add(1); // seq_cst with closed: either Close sees it, or it sees closed
        if (!closed.load()) return true;
        inside.fetch_sub(1);
        return false;
    }
    void Leave() { inside.fetch_sub(1); }
    // bounded: a callback stuck behind a lock the crashed thread holds must not hang exit
    void Close() {
        closed.store(true);
        for (int i = 0; i < 2000 && inside.load() != 0; ++i) usleep(500);
        if (inside.load() != 0) fprintf(stderr, "[gnm-draw] exit: %d GPU completion callbacks still running\n", inside.load());
    }
};
CompletionGate g_completion_gate;
struct CompletionScope {
    const bool in = g_completion_gate.Enter();
    ~CompletionScope() {
        if (in) g_completion_gate.Leave();
    }
};

struct GmTicket;
struct GmSync {
    id<MTLSharedEvent> ev = nil;
    MTLSharedEventListener* listener = nil;
    std::mutex mu;
    std::condition_variable cv;
    std::mutex signal_mu;           // the CPU's signals of ev
    std::atomic<bool> miss{false};  // a ticket waits for the encoder (GmService)
    std::atomic<bool> released{false}; // the GPU was given up on: every ticket is final
    std::atomic<bool> withhold_next{false}; // tests: TestWithholdNextTicket
    std::atomic<bool> fail_next_chain{false}; // tests: TestFailNextChain
    // the CPU's last signal of ev (2t: ticket t final), stored after the signal with release:
    // what happened before a ticket was published (its queued texture invalidations) happens
    // before whatever a thread does after it saw the ticket final (GmResolved, acquire). The GPU
    // only signals 2t - 1, which publishes nothing.
    std::atomic<uint64_t> cpu_signaled{0};
    uint64_t encoded = 0;           // encoder thread: last ticket encoded
    uint64_t committed = 0;         // encoder thread: last ticket in a committed command buffer
    std::vector<std::shared_ptr<GmTicket>> cmd_tickets; // encoder thread: tickets in the open main command buffer
    std::atomic<uint64_t> issued{0}; // CP thread: last ticket handed out
    // encoder thread: fast dispatches are encoded back to back into the open compute encoder as
    // a chain, whose signal and wait are encoded by GmCloseChain, before any other work
    bool chain_open = false;
    bool chain_member = false;  // a chain member is being encoded (its encoders do not close it)
    bool chain_closing = false;
};
GmSync g_gms;

void GmNotify() {
    const CompletionScope gate;
    if (!gate.in) return;
    { std::lock_guard<std::mutex> lk(g_gms.mu); }
    g_gms.cv.notify_all();
}

// Last ticket whose result is final (every ticket while there is no event yet).
uint64_t GmResolved() {
    if (!g_gms.ev || g_gms.released.load(std::memory_order_acquire)) return ~0ull;
    return g_gms.cpu_signaled.load(std::memory_order_acquire) / 2;
}

// Raises ev to v (any thread; never lowers it).
void GmSignal(uint64_t v);
// Encoder state: every unfinished ticket counts as final and skipped (the GPU was given up on).
void GmReleaseAll();
// Encoder state: logs where the guest memory tickets stand (GPU watchdogs).
void GmLogState();

// Encoder thread: re-runs missed tickets and finishes resolved ones (defined below).
void GmService();
// Encoder state: aborts if it is released (encq::Unlocked) inside a guest memory dispatch's encoding.
void GmCheckUnlockable();
// Encoder thread: ends the open chain of fast guest memory dispatches (their signal and the wait
// of everything after them); due before any other work is encoded. EndEncoders, BeginPass and
// ComputeEncoder (but for a chain member) call it: no other encoder can start before.
void GmCloseChain();

// =====================================================================================
// Encoder thread. The CP thread parses the command stream and prepares draws and dispatches
// (render state, shader lookup, resource table walks: work that only reads registers and guest
// memory); everything that touches Metal or the texture cache runs here, in stream order.
// Operations whose result the CP or the guest observes (waits, CPU writes of guest memory,
// presents) wait for the queue to drain. PS4_GNM_SYNC_ENCODE=1 runs everything inline.
// =====================================================================================
namespace encq {
// GuestWrite: the renderer's bookkeeping of a CPU write to guest memory (NotifyGuestWriteImpl); the CP
// writes the bytes before it queues any later job.
enum class JobKind : uint8_t { Break, Draw, PassTransparent, GuestWrite };
struct Job {
    std::function<void()> fn;
    DrawRec* draw = nullptr; // non-null only for queued VsPs DrawEncode jobs
    JobKind kind = JobKind::Break;
};
std::mutex mu;
std::condition_variable cv_work, cv_idle;
std::vector<Job> q;
bool busy = false, sleeping = false;
std::atomic<uint64_t> pushed{0}, done{0}, busy_ns{0};
// busy_ns split (the perf line): the encoder thread's CPU time while running jobs, and the wall time
// of the blocking calls it makes (EnsureCmd: the command buffer throttle, the backend's in-flight
// limit, opening the command buffer, where Metal 3's queue blocks at its command buffer limit)
std::atomic<uint64_t> cpu_ns{0}, throttle_ns{0}, room_ns{0}, begin_ns{0};
std::atomic<bool> async{false};
thread_local bool t_worker = false;
thread_local bool t_in_job = false; // running encoder work inline (PS4_GNM_SYNC_ENCODE)
thread_local const std::vector<Job>* t_batch = nullptr;
thread_local size_t t_batch_idx = 0;
thread_local uint64_t t_batch_gen = 0; // counts the batches t_batch held (it is reused)
constexpr size_t kMaxQueued = 16384;

// The encoder's state (S, g_gmem: everything encoder work touches) belongs to whoever holds
// this lock: the encoder thread while it runs a chunk of jobs, the CP thread while it runs one inline
// (PS4_GNM_SYNC_ENCODE), the guest memory service thread while it re-runs missed dispatches
// (GmServiceThread). Recursive per thread. Released (Unlocked) only while its holder blocks in
// a wait that may need a re-run to end (WaitAll, the command buffer throttle).
std::mutex state_mu;
thread_local int t_depth = 0;
struct Locked {
    Locked() {
        if (t_depth++ == 0) state_mu.lock();
    }
    ~Locked() {
        if (--t_depth == 0) state_mu.unlock();
    }
    Locked(const Locked&) = delete;
    Locked& operator=(const Locked&) = delete;
};
// Where it is released mid-operation (Unlocked): WaitAll's and the command buffer throttle's
// waits (PresentImpl does not wait for the display: a frame without a slot is held, see
// docs/present-pacing.md).
// None of them is inside the encoding of a guest memory dispatch (a slot bound as the fault
// buffer, a chain member being encoded): checked (GmCheckUnlockable).
struct Unlocked {
    int depth = t_depth;
    Unlocked() {
        if (depth) GmCheckUnlockable();
        if (depth) {
            t_depth = 0;
            state_mu.unlock();
        }
    }
    ~Unlocked() {
        if (depth) {
            state_mu.lock();
            t_depth = depth;
        }
    }
    Unlocked(const Unlocked&) = delete;
    Unlocked& operator=(const Unlocked&) = delete;
};

inline bool Inline() {
    return t_worker || !async.load(std::memory_order_relaxed);
}

void Worker() {
    t_worker = true;
    pthread_setname_np("GNM Encoder");
    // on the frame's critical path: keep it off the efficiency cores
    pthread_set_qos_class_self_np(QOS_CLASS_USER_INTERACTIVE, 0);
    std::vector<Job> batch; // swapped with q: both keep their capacity
    for (;;) {
        batch.clear();
        {
            std::unique_lock<std::mutex> lk(mu);
            while (q.empty()) {
                sleeping = true;
                cv_work.wait(lk);
                sleeping = false;
            }
            batch.swap(q);
            busy = true;
        }
        cv_idle.notify_all(); // room for producers waiting on kMaxQueued
        const double t0 = CFAbsoluteTimeGetCurrent();
        const uint64_t c0 = clock_gettime_nsec_np(CLOCK_THREAD_CPUTIME_ID);
        size_t n = 0;
        t_batch = &batch;
        ++t_batch_gen;
        while (n < batch.size()) {
            @autoreleasepool {
                Locked lk; // free for the service thread between chunks of jobs
                for (size_t k = 0; k < 64 && n < batch.size(); ++k, ++n) {
                    t_batch_idx = n;
                    batch[n].fn();
                    batch[n].fn = nullptr;
                    batch[n].draw = nullptr;
                    batch[n].kind = JobKind::Break;
                    if (g_gms.miss.load(std::memory_order_relaxed)) GmService();
                }
            }
        }
        t_batch = nullptr;
        t_batch_idx = 0;
        busy_ns.fetch_add((uint64_t)((CFAbsoluteTimeGetCurrent() - t0) * 1e9), std::memory_order_relaxed);
        cpu_ns.fetch_add(clock_gettime_nsec_np(CLOCK_THREAD_CPUTIME_ID) - c0, std::memory_order_relaxed);
        {
            std::lock_guard<std::mutex> lk(mu);
            done.fetch_add(n, std::memory_order_release);
            if (q.empty()) busy = false;
        }
        cv_idle.notify_all();
    }
}

// Guest memory service thread: re-runs a missed dispatch as soon as the encoder's state is free
// (between chunks of jobs, while the encoder is idle or blocked in WaitAll / the throttle, or, inline,
// while the CP is not encoding), instead of after the encoder's next job (which may be long, or
// not come at all while the CP waits for the guest).
void ServiceLoop() {
    pthread_setname_np("GNM Guest Memory");
    pthread_set_qos_class_self_np(QOS_CLASS_USER_INTERACTIVE, 0);
    for (;;) {
        {
            std::unique_lock<std::mutex> lk(g_gms.mu);
            g_gms.cv.wait(lk, [] { return g_gms.miss.load(std::memory_order_acquire); });
        }
        Locked lk;
        GmService();
    }
}

void Start() {
    std::thread(ServiceLoop).detach();
    if (getenv("PS4_GNM_SYNC_ENCODE")) {
        fprintf(stderr, "[gnm-draw] encoder thread disabled (PS4_GNM_SYNC_ENCODE)\n");
        return;
    }
    std::thread th(Worker);
    // the encoder is on the frame's critical path like the CP thread
    th.detach();
    async.store(true, std::memory_order_release);
    fprintf(stderr, "[gnm-draw] encoder thread started\n");
}

void DeferDraw(std::function<void()> f, DrawRec* draw, JobKind kind = JobKind::Break) {
    const JobKind k = draw ? JobKind::Draw : kind;
    if (Inline()) {
        Locked lk;
        const bool was = t_in_job;
        t_in_job = true;
        f();
        t_in_job = was;
        if (g_gms.miss.load(std::memory_order_relaxed)) GmService();
        return;
    }
    bool wake;
    {
        std::unique_lock<std::mutex> lk(mu);
        if (q.size() >= kMaxQueued) cv_idle.wait(lk, [] { return q.size() < kMaxQueued; });
        q.push_back(Job{std::move(f), draw, k});
        pushed.fetch_add(1, std::memory_order_relaxed);
        wake = sleeping;
    }
    if (wake) cv_work.notify_one(); // a running worker takes the new work with its next batch
}

void Defer(std::function<void()> f) { DeferDraw(std::move(f), nullptr, JobKind::Break); }
void DeferTransparent(std::function<void()> f) { DeferDraw(std::move(f), nullptr, JobKind::PassTransparent); }

// Waits until everything queued so far has run.
void Sync() {
    if (Inline()) return;
    const uint64_t t0 = ps4_hitch_now_ns();
    {
        std::unique_lock<std::mutex> lk(mu);
        cv_idle.wait(lk, [] { return q.empty() && !busy; });
    }
    ps4_hitch_add_ns(PS4_HITCH_CP_WAIT, ps4_hitch_now_ns() - t0);
}

// Wakes the encoder thread (any thread): it services guest memory tickets after every job.
void Nudge() {
    if (!async.load(std::memory_order_relaxed) || t_worker) return;
    {
        std::lock_guard<std::mutex> lk(mu);
        q.push_back(Job{[] {}, nullptr, JobKind::PassTransparent});
        pushed.fetch_add(1, std::memory_order_relaxed);
    }
    cv_work.notify_one();
}

// Runs f on the encoder after the queued work and returns once it ran.
void Run(const std::function<void()>& f) {
    if (Inline()) {
        Locked lk;
        const bool was = t_in_job;
        t_in_job = true;
        f();
        t_in_job = was;
        if (g_gms.miss.load(std::memory_order_relaxed)) GmService();
        return;
    }
    Defer(f);
    Sync();
}

// Work handed to the encoder that has not run yet.
bool Pending() {
    return !Inline() && pushed.load(std::memory_order_relaxed) != done.load(std::memory_order_acquire);
}
} // namespace encq

inline uint64_t Fnv(const void* data, size_t n, uint64_t h = 1469598103934665603ull) {
    const uint8_t* p = (const uint8_t*)data;
    for (size_t i = 0; i < n; ++i) {
        h ^= p[i];
        h *= 1099511628211ull;
    }
    return h;
}

void TraceVertexStream(uint64_t addr);
inline float AsF(uint32_t v) {
    float f;
    memcpy(&f, &v, 4);
    return f;
}

// =====================================================================================
// Global state
// =====================================================================================

struct Shader {
    gcn_shader* sh = nullptr;
    gcn_shader_info info{};
    uint32_t hw = 0;
    uint64_t code_addr = 0;
    uint64_t uid = 0;
    uint64_t msl_hash = 0;    // hash of the final MSL (stable across sessions)
    ps4gnm_lib_store::Key lib_key; // the MSL's key in the library store (lib_key.h1 == msl_hash)
    uint32_t lib_stage = 0;        // ps4gnm_lib_store::Stage of the function, 0: not stored
    bool from_store = false;       // fn was loaded from the library store
    ps4gnm_guest::Id guest;        // what the game calls it (ps4_gnm_guest_key.h); none: not recorded
    bool live_lib = false;         // its library had to be compiled in this session
    std::string variant_msl;       // RectList variants (no sh) loaded from the store: their MSL
    // RectList variants whose MSL was not made (ps4_gnm_expansions.h): what it is made from (VariantMsl)
    struct VariantOf {
        const Shader* vs = nullptr;
        uint64_t locations = 0;
        uint32_t barycentrics = 0;
        bool triangles = false, expand = false;
    } variant_of;
    ps4gnm_lib_store::Key text_key; // VS: its own MSL's key (lib_key may be that of a text that compiles to the same)
    // Translated on the worker thread from the draw's guest memory read later than the draw, so
    // its specialization may describe another draw: never the base of the permutation lookup.
    bool from_worker = false;
    ps4gnm::FastFit<gcn_runtime_info> fast_fit; // PS4_GNM_FAST_FIT; CP thread
    // PS4_GNM_FLAT_FAST=2: its SRT program is none gcn_shader_build_flatbuf_simple runs
    mutable std::atomic<bool> flat_not_simple{false};
    id<MTLFunction> fn = nil;
    bool pending = false;     // Metal library still compiling (fn not yet available)
    // Compute kernel compiling in the background (fn stays nil): the encoder waits for it at the
    // shader's first dispatch (ps4_gnm_kernel_compile.h)
    std::shared_ptr<ps4gnm_kernels::Job> kjob;
    uint64_t key = 0;         // the program's key in S.shaders
    // Compute pipeline built (encoder thread) or built in the background and waiting in
    // S.cs_pipes_bg (CsVariantFallback); read on the CP thread.
    std::atomic<bool> pso_ready{false};
    bool bg_pso_started = false; // CP thread
    std::atomic<bool> bg_pso_failed{false};
    uint64_t fail_key = 0;    // permutation key recorded in shader_fail if compilation fails
    std::vector<gcn_buffer_binding> bufs;
    std::vector<gcn_image_binding> imgs;
    std::vector<gcn_sampler_binding> samps;
    std::vector<gcn_vertex_attrib> attrs;
    std::vector<gcn_image_table> tables; // T# tables indexed at run time (imgs[i].table)
    mutable std::atomic<bool> tables_logged{false}; // their entries were logged at the first binding
    // VS only: the two vertex shaders of RectList draws (ps4_gnm_rectlist.h), made by the first
    // RectList draw that uses this shader. They only carry fn / uid / msl_hash / code_addr.
    // compiling / failed (ps4gnm_rect::LibraryStatus): Metal libraries still compiling (their fn
    // is set before the count drops), and whether one failed.
    // The same pair draws triangles for a PS that reads parameters per vertex (triangles: one per
    // set of the PS's locations and barycentrics, in `tris`; nullptr there: it failed).
    struct RectList : ps4gnm_rect::LibraryStatus {
        Shader* capture = nullptr;
        Shader* expand = nullptr;
        uint32_t vertex_stride = 0, capture_slot = 0, params_slot = 0;
        bool triangles = false;
    };
    RectList* rect = nullptr;
    bool rect_failed = false;
    std::unordered_map<uint64_t, RectList*> tris;
};

struct PassKey {
    __unsafe_unretained id<MTLTexture> color[8] = {};
    uint32_t color_slice[8] = {}; // CB_COLOR_VIEW.SLICE_START
    uint64_t color_addr[8] = {};
    uint64_t color_size[8] = {};
    __unsafe_unretained id<MTLTexture> depth = nil;
    uint32_t depth_slice = 0; // DB_DEPTH_VIEW.SLICE_START
    uint64_t depth_addr = 0;
    uint64_t depth_size = 0;
    uint64_t stencil_addr = 0;
    uint64_t stencil_size = 0;
    uint32_t width = 0, height = 0;
    uint32_t samples = 1;
    uint32_t sample_locs = 0; // PA_SC_AA_SAMPLE_LOCS_PIXEL_X0Y0_0 of multisampled passes
    uint32_t sample_order = 0; // ps4gnm::SampleOrderOfQuad
    bool layered = false; // the draw picks the layer of each primitive (render target index)
    bool has_hazard = false;
    bool operator==(const PassKey& o) const {
        for (int i = 0; i < 8; ++i)
            if (color[i] != o.color[i] || color_slice[i] != o.color_slice[i]) return false;
        return depth == o.depth && depth_slice == o.depth_slice && width == o.width && height == o.height &&
               samples == o.samples && sample_locs == o.sample_locs && sample_order == o.sample_order &&
               layered == o.layered;
    }
    bool operator!=(const PassKey& o) const { return !(*this == o); }
    bool CanSubsume(const PassKey& child, bool allow_depth_omit = false) const {
        if (child.has_hazard) return false;
        if (child.layered && !layered) return false;
        if (sample_locs != child.sample_locs || sample_order != child.sample_order || samples != child.samples) return false;
        bool parent_has_rt = (depth != nil);
        bool child_has_rt = (child.depth != nil);
        for (int i = 0; i < 8; ++i) {
            if (color[i]) parent_has_rt = true;
            if (child.color[i]) child_has_rt = true;
        }
        if (parent_has_rt != child_has_rt) return false;
        if (!parent_has_rt) return width == child.width && height == child.height;
        if (allow_depth_omit && depth && !child.depth) {
            // Retain open depth only while all active attachments remain consistent.
        } else if (depth != child.depth || depth_slice != child.depth_slice) {
            return false;
        }
        for (int i = 0; i < 8; ++i) {
            if (child.color[i]) {
                if (!color[i] || color[i] != child.color[i] || color_slice[i] != child.color_slice[i])
                    return false;
            } else if (!allow_depth_omit && color[i]) {
                return false;
            }
        }
        return true;
    }
};

struct MetaState {
    bool cleared = false;
    uint64_t cleared_seq = 0; // command buffer the clear (CMASK/HTILE fill) belongs to
    // Bytes the clear wrote from the metadata's base (kAllMeta: not known, all of it), and the
    // slices whose draws already took the clear. A metadata surface holds every slice of an
    // array: one clear of an HTILE of 3 slices clears all 3, each taken by its first draw.
    uint64_t cleared_bytes = 0;
    uint64_t taken_slices = 0;
};
constexpr uint64_t kAllMeta = ~0ull;

// A clear arms the metadata at its base for every slice it covers. A second clear at the same
// base before all covered slices were drawn resets the pending slices: the later clear wins, as
// it rewrites the same HTILE/CMASK bytes on the GPU.
void ArmMetaClear(MetaState& m, uint64_t bytes, uint64_t seq) {
    m.cleared = true;
    m.cleared_seq = seq;
    m.cleared_bytes = bytes;
    m.taken_slices = 0;
}

// Compact record of the work encoded into a command buffer, printed when it fails or hangs
// (formatting text for every draw would cost more than encoding the draw).
struct WorkRec {
    const char* what = "";
    uint64_t a = 0, b = 0;     // draw: VS / PS address; dispatch: CS address
    uint32_t n = 0, inst = 0;  // draw: count / instances; dispatch: groups x / y
    uint32_t extra = 0;        // dispatch: groups z
    bool dispatch = false;
    uint64_t pgm = 0;          // dispatch: program hash (gcn_shader_info::pgm_hash, as in captures)
    uint64_t ticket = 0;       // dispatch: guest memory ticket (fast path), 0 if none
    uint8_t gm = 0;            // dispatch: 0 plain, 1 guest memory waited for, 2 guest memory fast
};
struct WorkLog {
    // The most recent records are kept: 64, or 512 with the debug options that print whole
    // command buffers (PS4_GNM_ENCODER_STATUS, PS4_GNM_HANG_REPORT_MS, PS4_GNM_COMMIT_EACH).
    static constexpr size_t kAll = ~size_t(0); // Print(): every record kept
    static size_t Capacity() {
        static const size_t cap = getenv("PS4_GNM_ENCODER_STATUS") || getenv("PS4_GNM_HANG_REPORT_MS") ||
                                          getenv("PS4_GNM_COMMIT_EACH") ? 512 : 64;
        return cap;
    }
    std::vector<WorkRec> rec = std::vector<WorkRec>(Capacity());
    uint64_t count = 0;
    void Add(const WorkRec& r) { rec[count++ % rec.size()] = r; }
    void Print(const char* prefix, size_t last) const {
        const uint64_t kCap = rec.size();
        const uint64_t first = count > std::min<uint64_t>(last, kCap) ? count - std::min<uint64_t>(last, kCap) : 0;
        for (uint64_t i = first; i < count; ++i) {
            const WorkRec& r = rec[i % kCap];
            if (r.dispatch && r.gm == 2)
                fprintf(stderr, "[gnm-draw]   %s[%llu]: %s dispatch CS=0x%llx groups=%ux%ux%u pgm 0x%llx, guest memory ticket %llu\n",
                        prefix, (unsigned long long)i, r.what, (unsigned long long)r.a, r.n, r.inst, r.extra,
                        (unsigned long long)r.pgm, (unsigned long long)r.ticket);
            else if (r.dispatch)
                fprintf(stderr, "[gnm-draw]   %s[%llu]: %s dispatch CS=0x%llx groups=%ux%ux%u pgm 0x%llx%s\n", prefix,
                        (unsigned long long)i, r.what, (unsigned long long)r.a, r.n, r.inst, r.extra,
                        (unsigned long long)r.pgm, r.gm == 1 ? ", guest memory (waited for)" : "");
            else if (r.a)
                fprintf(stderr, "[gnm-draw]   %s[%llu]: %s VS=0x%llx PS=0x%llx n=%u inst=%u\n", prefix,
                        (unsigned long long)i, r.what, (unsigned long long)r.a, (unsigned long long)r.b, r.n, r.inst);
            else
                fprintf(stderr, "[gnm-draw]   %s[%llu]: %s\n", prefix, (unsigned long long)i, r.what);
        }
    }
};

// Guest memory written by GPU work; epochs order the writes against GPU texture uploads.
using GpuWrite = TextureCache::WriteRange;

// A no-copy MTLBuffer over guest windows and the time it was last bound (g_mem.tick).
struct AliasState;
struct GuestWin {
    id<MTLBuffer> buf = nil;
    uint64_t last_use = 0;
    std::shared_ptr<AliasState> alias; // Metal 3: the accesses through it (FlushAliasOrders)
};

struct InflightLog {
    uint64_t seq, cmd_index;
    std::shared_ptr<WorkLog> log;
};

// Deletes the backend, except after a crash (ps4_host_crashing): its destructor waits for the
// GPU's completions, which a crashed process must not do on its way out (static destruction
// after the crash handler's exit(1)); the process ends with it alive.
struct BackendDelete {
    void operator()(GnmBackend* b) const {
        if (!ps4_host_crashing()) delete b;
    }
};

// The targets whose command buffers hold guest work, by index: the main command buffer and the
// asynchronous compute one (GnmCmdTarget::Main / AsyncCompute).
enum { kTgtMain = 0, kTgtAsync = 1 };

struct State {
    std::unique_ptr<GnmBackend, BackendDelete> be; // the backend chosen by Init (ps4_gnm_backend.h)
    uint64_t cmd_index = 0;         // label number of the open main command buffer ("gnm-<n>")
    bool init_tried = false;
    // the renderer runs: set by Init after everything is set up (release), cleared by ReleaseBackend
    // before the backend goes (release); read by every thread (acquire: a reader that sees true
    // sees what Init set up)
    std::atomic<bool> enabled{false};
    std::atomic<bool> hung{false}; // set by any thread (GPU watchdogs), read by all
    GuestContext* ctx = nullptr;
    id<MTLDevice> dev = nil;
    TextureCache* tex = nullptr;
    gcn_profile profile{};
    gcn_msl_options msl{};
    id<MTLBuffer> dummy = nil;
    id<MTLBuffer> gds_buf = nil;
    uint8_t* gds = nullptr;

    // recording
    PassKey pass;
    PassUse pass_use; // what the draws did to its attachments
    id<MTLTexture> pass_hold[9]; // keeps the textures of `pass` alive
    std::shared_ptr<WorkLog> cmd_log;
    std::vector<ps4_metal_screen_present_op> present_ops; // present signals in the open command buffer
    std::vector<uint32_t> flat_scratch[7]; // per-stage flattened user data (VS, PS, CS, GS, ES, HS, LS)
    std::vector<std::array<uint64_t, 2>> flat_reads[7];
    // flat_scratch[i] already holds this draw's flattened user data, built by GetShader with
    // the SRT program of the shader recorded here (all permutations of a program share it)
    const Shader* flat_from[7] = {};
    bool pending = false;
    struct CopyWriteSpan {
        uint64_t lo = 0, hi = 0;
    };
    std::vector<CopyWriteSpan> copy_writes;
    UploadArena arena;
    std::vector<GpuWrite> gpu_written; // guest ranges written by work in `cmd`
    uint32_t gpu_written_slot[64] = {}; // NoteGpuWrite: index of a range in gpu_written, by hash
    // Asynchronous compute (g_async_compute): the AsyncCompute target's command buffer, and what
    // belongs to it: arena chunks, written ranges, work log and label number, swapped with the
    // fields above while it is the current target (AsyncScope). Encoder thread.
    struct AsyncTarget {
        bool open = false;     // its command buffer is open
        bool in_scope = false; // it is the current target (its fields are swapped in)
        uint64_t cmd_index = 0;
        std::vector<UploadArena::Chunk> arena_cur;
        std::vector<GpuWrite> gpu_written;
        uint32_t gpu_written_slot[64] = {};
        std::shared_ptr<WorkLog> cmd_log;
        // the compute rings' work goes to Main until the end of the submission (JoinQueues: a wait
        // met by graphics work), for this reason (AsyncJoin)
        bool compute_joined = false;
        uint8_t joined_reason = 0;
        uint64_t main_compute_gen = 0; // the Main generation that holds the latest compute-ring work on Main
        uint64_t main_waited = 0;      // the AsyncCompute generation Main waits for already (main_ev)
        uint64_t waited_main = 0;      // the Main generation AsyncCompute waits for already
        uint64_t ring_main_until[64] = {}; // per compute ring: on Main until this present (gfx-consumed)
        bool marked_surfaces = false;  // AsyncCompute buffer stores marked GPU surfaces guest newer
        // signalled with each target's generation at its commit (cross-queue waits)
        id<MTLSharedEvent> main_ev = nil, async_ev = nil;
    } async;
    // ranges written by committed command buffers, by sequence number (dropped once completed)
    std::deque<std::pair<uint64_t, std::vector<GpuWrite>>> inflight_written;
    // gpu_written and inflight_written by range, latest write only: what OverlapsPendingWrite asks,
    // and the CP thread (IndirectRecordSettled)
    GnmSharedPendingWrites pending_writes;
    // The same, kept for the T# table hazard check (ResolveFlatHazards) until no draw or dispatch
    // whose tables the CP copied before they completed is left to encode (PruneTableWrites).
    // One index per queue: an open write on one queue must survive the other's commit.
    GnmPendingWrites table_writes[2];
    // Instead of table_writes: the writes whose result the CP knew when it copied tables after them
    // (g_known_writes), which are no hazard for such a copy; for a table read again (ResolveFlatHazards).
    GnmPendingWrites fill_writes[2];
    // The dispatch being encoded is such a write (EncodeCs): all it writes.
    const GnmKnownWrites::Write* known_write = nullptr;
    // PS4_GNM_FILL_HLE=3: table_writes without the fills that mode 1 would know (check_write: the
    // dispatch being encoded is one)
    GnmPendingWrites other_writes[2];
    bool check_write = false;
    // completed_seq when the CP copied the tables of the draw or dispatch encoded last
    // (TableReadEncoded): every one still to be encoded copied them later
    uint64_t table_floor = 0;
    uint64_t write_epoch = 0; // last epoch handed out by NoteGpuWrite
    // exactly known buffer stores of the draw or dispatch being bound (NoteBufferStore), handed to
    // the texture cache once its work is really encoded (FlushBufferStores)
    std::vector<std::pair<uint64_t, uint64_t>> buffer_stores;
    // GPU write sites of color surfaces (RefreshGuestNewer with write_site) noted for the texture cache
    // while fast guest memory dispatches with buffer stores are unfinished (store_tickets): the
    // stores of such a dispatch are known only once its result is in, and must not mark a surface
    // written after the dispatch was encoded (TextureCache::NoteWriteSite)
    uint64_t write_site_seq = 0;
    uint32_t store_tickets = 0;
    // first write epoch of the work recorded since the last Commit (the main command buffer): copies in the upload one
    // run before all of it, so they are current only for writes with smaller epochs
    uint64_t cmd_start_epoch = 1;
    // GPU texture uploads: detile maps and staging buffers per surface layout
    id<MTLComputePipelineState> detile_pso = nil;
    std::unordered_map<uint64_t, id<MTLBuffer>> detile_maps;
    std::unordered_map<uint32_t, id<MTLBuffer>> detile_staging; // by size class (log2 of the length)
    // indirect quad-list draws (EncodeQuadListIndirect): the conversion kernel; the shared quad
    // pattern of the non-indexed ones (quad_pattern_quads quads) and the largest quad count a
    // draw asked of it (written by the kernel, read by the encoder to grow the pattern)
    // quad_prep_pso: arguments and the indexed conversion's dispatch size from the record;
    // quad_indices_pso: the indexed conversion, dispatched from that size; args_patch_pso: the
    // corrected offsets of an indirect triangle-list record (IndirectRecordOffsets)
    id<MTLComputePipelineState> quad_prep_pso = nil, quad_indices_pso = nil, args_patch_pso = nil;
    // Indirect RectList draws: rect_list_prep, the capture buffer they share (kRectCaptureBytes,
    // made by the first one) and their overflow count. Encoder thread.
    id<MTLComputePipelineState> rect_prep_pso = nil;
    id<MTLBuffer> rect_capture = nil, rect_overflow = nil;
    // Indirect triangles whose PS reads parameters per vertex: tri_list_prep and the slots buffer
    // they share (kTriSlotBytes, made by the first one); they capture into rect_capture.
    id<MTLComputePipelineState> tri_prep_pso = nil;
    id<MTLBuffer> tri_slots = nil;
    id<MTLComputePipelineState> mip_copy_pso = nil; // MipChainFor's copies inside a compute encoder
    id<MTLBuffer> quad_pattern = nil, quad_need = nil;
    uint32_t quad_pattern_quads = 0;
    // the open seq's current pool of converted quad indices (QuadRegion): a region of each draw's
    // worst case is reserved on the CPU, so a draw never finds it full
    id<MTLBuffer> quad_pool = nil;
    size_t quad_pool_off = 0;
    uint64_t quad_pool_seq = 0, quad_pool_used = 0, quad_pool_bytes = 0;
    uint64_t quad_seq_demand = 0; // the regions reserved in the open seq
    uint64_t quad_pool_hint = 0;  // the size of the next first pool of a seq (grows, and decays)
    uint32_t quad_hint_idle = 0;  // seqs since the hint last grew

    // caches
    std::unordered_map<uint64_t, std::vector<Shader*>> shaders;
    std::unordered_set<uint64_t> shader_fail;
    std::unordered_set<uint64_t> async_retry; // fail_keys whose worker translation failed: retried on the CP thread
    std::unordered_map<uint64_t, id<MTLLibrary>> libs;
    // Asynchronous shader/pipeline compilation: Metal completion handlers push results here and
    // the submitting thread applies them (DrainAsyncCompiles) before each draw/dispatch.
    struct AsyncLib { uint64_t mh; id<MTLLibrary> lib; NSString* err; };
    // retry_vs/retry_ps: the pipeline failed with a function from the library store; the encoder
    // compiles that shader's MSL and builds the pipeline again instead of keeping the failure.
    struct AsyncPso {
        std::string key;
        id<MTLRenderPipelineState> pso;
        NSString* err;
        const Shader* retry_vs = nullptr;
        const Shader* retry_ps = nullptr;
    };
    std::mutex async_mu;
    std::vector<AsyncLib> async_libs_done;
    std::vector<AsyncPso> async_psos_done;
    // results waiting in async_*_done (checked without taking async_mu on every draw)
    std::atomic<uint32_t> async_shaders_ready{0}, async_psos_ready{0};
    std::unordered_map<uint64_t, std::vector<Shader*>> libs_pending;   // mh -> waiting shaders
    std::unordered_set<std::string> psos_pending;
    struct GcnJob {
        gcn_hw_stage hw;
        gcn_sw_stage sw;
        gcn_runtime_info rt;
        uint64_t code_addr = 0, key = 0, fail_key = 0, pend_key = 0;
        uint32_t ud[16];
        gcn_shader* sh = nullptr;
        std::string err;
        int status = 0;
        bool cache_store = false; // store the translation in the on-disk cache under cache_key
        ps4gnm_shader_cache::Key cache_key;
        ps4gnm_guest::Tracer trace; // the guest memory the translation read
    };
    std::vector<std::shared_ptr<GcnJob>> async_gcn_done;
    std::unordered_set<uint64_t> gcn_pending;
    // programs (GetShader key) with a worker translation in flight: one per program, see GetShader
    std::unordered_set<uint64_t> gcn_pending_prog;
    Shader pending_shader; // returned while a translation is in flight (fn == nil)
    // Shaders made ready ahead of time by the warm-up threads, by MSL hash: functions loaded from
    // the library store (fn) or libraries compiled from the on-disk MSL cache (lib). h2 is the
    // second hash of the store key (0 for a compiled library, whose source hash is h1 itself).
    struct Prewarmed {
        uint64_t h2 = 0;
        id<MTLLibrary> lib = nil;
        id<MTLFunction> fn = nil;
    };
    std::unordered_map<uint64_t, Prewarmed> prewarmed;
    // MSL hashes the CP thread resolved without the warm-up: the warm-up skips them (async_mu).
    std::unordered_set<uint64_t> prewarm_taken;
    // Functions loaded from the library store, by MSL hash (CP thread).
    std::unordered_map<uint64_t, id<MTLFunction>> store_fns;
    // Functions compiled from MSL for shaders whose stored function failed in a pipeline, by MSL
    // hash (encoder thread only: pipelines are built there; see PipelineFn).
    std::unordered_map<uint64_t, id<MTLFunction>> fallback_fns;
    // Pipelines built in earlier sessions (hashes in <cache>/pipelines.bin): Metal's own
    // pipeline cache makes rebuilding them cheap, so they are built synchronously.
    std::unordered_set<uint64_t> known_psos;
    std::string pso_list_path;
    std::unordered_set<uint64_t> msl_on_disk; // hashes of <msl_cache_dir>/<hash>.metal (CP thread)
    std::string msl_cache_dir;
    bool async_compile = true;
    std::unordered_map<std::string, id<MTLRenderPipelineState>> gfx_pipes;
    std::unordered_map<uint64_t, id<MTLComputePipelineState>> cs_pipes;
    // compute pipelines built in the background for CsVariantFallback, by Shader::uid (async_mu)
    std::unordered_map<uint64_t, id<MTLComputePipelineState>> cs_pipes_bg;
    // compute kernels compiled in the background (null: on the CP thread, PS4_GNM_SYNC_KERNELS=1)
    std::unique_ptr<ps4gnm_kernels::Compiler> kernels;
    // kernels of dispatches handed to the encoder in the current command stream run that were
    // still compiling (CP thread; WaitKernelCompiles)
    std::vector<std::shared_ptr<ps4gnm_kernels::Job>> kernels_open;
    std::unordered_map<uint64_t, id<MTLDepthStencilState>> ds_states;
    std::unordered_map<uint64_t, id<MTLSamplerState>> samplers;
    std::unordered_map<uint64_t, GuestWin> guest_bufs; // key: window base | windows << 48
    std::unordered_map<uint64_t, MetaState> meta; // cmask / htile address -> state
    // CMASK of fast-clear color targets drawn into since that CMASK was last written by the guest
    // (address -> bytes). Metal draws do not update CMASK in guest memory as the CB does on the
    // console; a dispatch that reads it (NHL 24 builds its UI coverage mask from the UI target's
    // CMASK) first gets it filled with 0xFF ("not cleared"), see MaterializeDrawnCmask.
    std::unordered_map<uint64_t, uint64_t> cmask_drawn;
    std::unordered_map<uint64_t, ColorTarget> dcc; // DCC address -> the color target last drawn with it
    // fills with a DCC clear code of memory that is no known target's DCC (ClearUndrawnDcc)
    struct DccFill {
        uint64_t size;
        uint32_t code;
    };
    std::unordered_map<uint64_t, DccFill> dcc_fills;
    uint64_t next_uid = 1;
    // textures with mip chains whose levels were rendered as separate render targets
    struct MipChain {
        id<MTLTexture> tex;
        id<MTLTexture> sample_view;
        CompMapping sample_swizzle{};
        uint64_t built_submit = ~0ull;
        std::array<std::pair<uint64_t, uint64_t>, kMaxMips> versions{};
        // the compute copy's views: level m of tex, and level 0 of the source of level m as a 2D
        // array (its parentTexture; ForgetTexture drops it with the source)
        id<MTLTexture> dst_views[kMaxMips];
        id<MTLTexture> src_views[kMaxMips];
    };
    std::unordered_map<uint64_t, MipChain> mip_chains; // key: hash of T# identity
    std::unordered_set<uint64_t> mip_chain_addrs;      // the image addresses of mip_chains' entries
    uint32_t cb_extent[8] = {};
    uint32_t db_extent = 0;

    // depth surfaces read as color (R32F companions) and depth-copy tracking. The maps keyed by a
    // texture pointer here (depth_comp, depth_version, depth_last_write, eqaa_twin, eqaa_orig) are
    // erased by ForgetTexture when the texture cache drops the texture: add any new one there.
    struct Companion {
        id<MTLTexture> tex;
        uint64_t version = ~0ull;
    };
    std::unordered_map<void*, Companion> depth_comp;
    std::unordered_map<void*, uint64_t> depth_version;
    // order of the last depth write per depth texture (for copies between sample counts)
    // EQAA emulation: multisampled stand-ins ("twins") of single-sample targets, and the twins
    // of the open render pass that are written back when it ends
    std::unordered_map<void*, id<MTLTexture>> eqaa_twin;     // target -> twin
    std::unordered_map<void*, id<MTLTexture>> eqaa_orig;     // twin -> target
    std::vector<std::pair<id<MTLTexture>, id<MTLTexture>>> eqaa_open; // (twin, target)
    uint32_t eqaa_sample_order = 0; // PassKey::sample_order of the pass they are open in
    std::unordered_map<uint64_t, id<MTLRenderPipelineState>> eqaa_psos;
    // storage images bound by the current dispatch (address, texture)
    std::vector<std::pair<uint64_t, id<MTLTexture>>> storage_bound;
    // linear storage images of the dispatch being encoded: their guest memory gets the result
    std::vector<std::pair<LinearStore, id<MTLTexture>>> linear_stores;
    // Small color targets drawn to in this frame or the last one, by address: a shader that binds
    // their memory as a buffer gets their texels first (CopySmallTargets).
    struct SmallTarget {
        ColorTarget c;
        id<MTLTexture> tex;
        uint64_t size;    // guest bytes
        uint64_t present; // of the last draw
        bool copied;
    };
    std::map<uint64_t, SmallTarget> small_targets;
    std::unordered_map<uint32_t, id<MTLRenderPipelineState>> depth_from_color_psos;
    std::unordered_map<void*, uint64_t> depth_last_write;
    // Multisampled color targets drawn with a PassKey::sample_order (SampleOrderCopy)
    struct OrderedColor {
        uint32_t order = 0;
        uint64_t version = 0, copied = 0; // of the target's passes; the one the copy holds
        id<MTLTexture> copy;
    };
    std::unordered_map<void*, OrderedColor> color_sample_order;
    // SingleMipTarget: swizzled views of a target
    std::unordered_map<void*, std::vector<std::pair<CompMapping, id<MTLTexture>>>> mip_target_views;
    std::unordered_map<void*, uint32_t> depth_sample_order; // PassKey::sample_order it was drawn with, if not 0
    uint64_t depth_write_clock = 0;
    std::unordered_map<uint64_t, id<MTLRenderPipelineState>> depth_copy_psos;
    id<MTLDepthStencilState> depth_copy_dss = nil;
    id<MTLLibrary> util_lib = nil;
    std::unordered_map<uint64_t, uint64_t> stencil_to_z;
    id<MTLRenderPipelineState> depth2color_pso = nil;

    // present
    id<MTLRenderPipelineState> present_pso = nil, present_linear_pso = nil;
    id<MTLTexture> present_tex = nil;
    // display buffers that are not GPU targets, copied from guest memory (GuestDisplayTexture)
    id<MTLTexture> guest_display_tex = nil;
    CompMapping guest_display_swizzle;

    // stats
    uint64_t submit_idx = 0;
    uint64_t present_idx = 0;    // presents so far
    bool trace_by_present = false;
    uint64_t trace_start = 0, trace_count = 0;
    std::deque<InflightLog> inflight_logs; // committed, not known complete (pruned at commits, cleared by WaitAll)
    uint64_t n_draws = 0, n_dispatches = 0, n_cmdbufs = 0;
    // Draws and dispatches skipped (both threads, see EncodeQueue; relaxed), in all and by reason
    // (NoteSkip). skipped_by[PendingCompile] is the part deferred because a shader or pipeline
    // they need is still compiling in the background (a cold cache effect: the next frames draw
    // them); the rest is work really lost.
    std::atomic<uint64_t> n_skipped{0};
    std::atomic<uint64_t> skipped_by[(size_t)SkipReason::Count] = {};
    // draws skipped by PS4_GNM_MTL4_ONLY_CLEARS after their pass began (not in n_skipped); encoder
    // thread, read by OnlyClearsSkippedCount
    std::atomic<uint64_t> n_clear_only{0};
    std::atomic<uint64_t> n_bind_uploads{0}; // GPU texture uploads encoded while binding (SampledTexture)
    double gpu_timeout_ms = 4000;
    uint64_t n_waits = 0, n_commits = 0;
    std::atomic<uint64_t> n_waits_total{0}; // CPU waits for the GPU (never reset; read by any thread)
    // GPU-timeline fence actions. Each command buffer that holds guest work is committed with the
    // next seq (one numbering for every target) and the next generation of its target (Main,
    // AsyncCompute: kTgtMain, kTgtAsync). completed_seq is the longest completed prefix of the
    // seqs, whatever their targets; completed_gen the generations completed per target, in its
    // queue's order. A fence action belongs to the GNM queue that issued it (fence_q[kQueueGfx /
    // kQueueCompute]) and needs a generation of each target (Fence::need); RunFences runs the ready
    // action issued first.
    std::mutex fence_mu;
    std::recursive_mutex fence_run_mu;
    struct Fence {
        uint64_t issue = 0;
        uint64_t need[2] = {}; // generations of kTgtMain, kTgtAsync
        std::function<void()> fn;
    };
    std::deque<Fence> fence_q[2]; // by GNM queue, in issue order
    uint64_t fence_issued = 0;
    uint64_t committed_seq = 0;            // guarded by fence_mu
    uint64_t completed_seq = 0;            // guarded by fence_mu
    std::vector<uint64_t> completed_ahead; // completed seqs past completed_seq + 1, sorted (fence_mu)
    uint64_t committed_gen[2] = {}, completed_gen[2] = {}; // per target (fence_mu)
    std::atomic<uint64_t> completed_pub{0}; // completed_seq, for readers without fence_mu (TableReadBegin)
    double wait_ms = 0;
    std::atomic<uint64_t> gpu_ns{0}; // GPU busy time (union of command buffer execution intervals)
    std::atomic<uint64_t> gpu_ns_tgt[2] = {}; // the same per target (kTgtMain, kTgtAsync)
    std::mutex gpu_time_mu;
    double gpu_last_end = 0, gpu_last_end_tgt[2] = {};
    uint64_t n_passes = 0, n_depth_loads = 0, n_cencs = 0, n_cbarriers = 0, n_cdisp = 0; // per stats period
    uint64_t n_occl_splits = 0; // render passes ended by an occlusion query event (per stats period)
    uint64_t n_occl_events = 0, n_occl_draws = 0; // ZPASS_DONE events; draws counted for a query (per period)
    uint64_t n_occl_missed = 0; // draws while a query is open in a pass without a visibility buffer (per period)
    uint64_t cencs_total = 0, cbarriers_total = 0; // since Init (GetEncodeCounts)
    uint64_t passes_total = 0, occl_splits_total = 0; // since Init (GetEncodeCounts)
    double screen_ms = 0; // time spent handing frames to the window (drawable acquisition)
};

State S;
// GPU work queued so far whose result the CP knows (KnownFill): what the CP reads from guest memory
// to prepare a draw or dispatch (a KnownReads scope) shows it as done. CP thread.
GnmKnownWrites& g_known_writes = *new GnmKnownWrites;
thread_local bool t_known_reads = false;
// PS4_GNM_FILL_HLE=3 (debug, ps4_gnm_fill_check.h): known writes are noted but not used. Everything
// is done as without PS4_GNM_FILL_HLE; CheckFill compares.
static const bool g_fill_check = [] {
    const char* v = getenv("PS4_GNM_FILL_HLE");
    return v && atoi(v) == 3;
}();
struct KnownReads {
    const bool was = std::exchange(t_known_reads, !g_fill_check);
    ~KnownReads() { t_known_reads = was; }
};
struct FillCheckStats { // per stats window
    std::atomic<uint64_t> seen{0};       // draws and dispatches with a table a pending fill writes
    std::atomic<uint64_t> again{0};      // whose tables are read again anyway (a write the CP does not know)
    std::atomic<uint64_t> right{0};      // where the CP's values are right
    std::atomic<uint64_t> wrong{0};      // where they are not (logged: the first 200)
    std::atomic<uint64_t> wrong_kept{0}; // of those: without a drain or a second reading, so the picture had the CP's plain copy
    std::atomic<uint64_t> drains_fill{0}, drains_both{0}; // drains only fills asked for; that others asked for too
    std::atomic<uint64_t> indices{0};    // draws whose indices the CPU would read before the GPU wrote them
} g_fill_stats;
std::atomic<uint32_t> g_fill_diffs_logged{0}, g_fill_indices_logged{0};
GnmSparedWrites& g_fill_spared = *new GnmSparedWrites; // encoder
bool g_fill_only_drain = false;                        // encoder: in a drain only fills asked for
static uint64_t HostNs() { return clock_gettime_nsec_np(CLOCK_UPTIME_RAW); }
// The latest seq a command buffer being recorded will get (asynchronous compute: either target).
uint64_t OpenSeqMax();

// Asynchronous compute (Task 10.2.1): compute-ring work that is eligible runs on its own command
// queue (GnmCmdTarget::AsyncCompute), beside graphics as on GCN; the rest joins Main. Off: every
// GNM queue on the main command queue. Encoder state after Init.
bool g_async_compute = false;
// Why a compute-ring job ran on Main with asynchronous compute on (the counters' line).
enum class AsyncJoin : uint8_t { GuestMemory, Images, Preparation, WaitOther, WaitUnknown, MainHeld, GfxConsumed, Count };
const char* AsyncJoinName(AsyncJoin j) {
    switch (j) {
    case AsyncJoin::GuestMemory: return "guest-memory";
    case AsyncJoin::Images: return "images";
    case AsyncJoin::Preparation: return "preparation";
    case AsyncJoin::WaitOther: return "wait-other-queue";
    case AsyncJoin::WaitUnknown: return "wait-unknown";
    case AsyncJoin::MainHeld: return "main-held";
    case AsyncJoin::GfxConsumed: return "gfx-consumed";
    default: return "?";
    }
}
struct AsyncComputeStats {
    std::atomic<uint64_t> eligible{0}, cross_waits{0};
    std::atomic<uint64_t> alias_skipped{0}; // alias-window waits left out: the access is on the other queue
    std::atomic<uint64_t> joined[(size_t)AsyncJoin::Count] = {};
} g_async_stats;

// The counters' line with the perf line (asynchronous compute on): since the last one.
std::string TakeAsyncComputeLine() {
    static uint64_t last_e = 0, last_x = 0, last_a = 0, last_j[(size_t)AsyncJoin::Count] = {}, last_ns[2] = {};
    char b[224];
    const uint64_t e = g_async_stats.eligible.load(std::memory_order_relaxed);
    const uint64_t x = g_async_stats.cross_waits.load(std::memory_order_relaxed);
    const uint64_t al = g_async_stats.alias_skipped.load(std::memory_order_relaxed);
    std::string joins;
    for (size_t i = 0; i < (size_t)AsyncJoin::Count; ++i) {
        const uint64_t j = g_async_stats.joined[i].load(std::memory_order_relaxed);
        if (j != last_j[i]) {
            snprintf(b, sizeof(b), "%s%s %llu", joins.empty() ? "" : ", ", AsyncJoinName((AsyncJoin)i),
                     (unsigned long long)(j - last_j[i]));
            joins += b;
        }
        last_j[i] = j;
    }
    uint64_t ns[2];
    for (int t = 0; t < 2; ++t) ns[t] = S.gpu_ns_tgt[t].load(std::memory_order_relaxed);
    snprintf(b, sizeof(b),
             "eligible %llu, joined %s, cross waits %llu, alias waits across queues left out %llu; GPU busy main %.1f ms, "
             "async %.1f ms per frame",
             (unsigned long long)(e - last_e), joins.empty() ? "0" : joins.c_str(), (unsigned long long)(x - last_x),
             (unsigned long long)(al - last_a), (ns[0] - last_ns[0]) / 1e6 / 300.0, (ns[1] - last_ns[1]) / 1e6 / 300.0);
    last_e = e, last_x = x, last_a = al, last_ns[0] = ns[0], last_ns[1] = ns[1];
    return b;
}
void CommitAsync();
void JoinMainAfterAsync();
// The compute ring the CP thread processes (SetCpComputeRing); -1: the graphics ring.
thread_local int g_cp_ring = -1;
// NHL24 fix 42: async-read snapshots (see AsyncSnapWrite). Encoder thread: the dispatch being bound
// came from a compute ring.
thread_local bool g_bind_async = false;
id<MTLTexture> AsyncSnapRead(const ImageDesc& img);
constexpr uint64_t kGfxConsumedPresents = 120;
// A compute ring whose results the graphics ring waited for lately runs on Main (JoinQueues).
bool RingGfxConsumed(int ring) { return ring >= 0 && ring < 64 && S.async.ring_main_until[ring] > S.present_idx; }

// A draw or dispatch skipped: counted in all and for its reason (State::n_skipped).
inline void NoteSkip(SkipReason r) {
    S.n_skipped.fetch_add(1, std::memory_order_relaxed);
    S.skipped_by[(size_t)r].fetch_add(1, std::memory_order_relaxed);
}
inline uint64_t SkippedFor(SkipReason r) { return S.skipped_by[(size_t)r].load(std::memory_order_relaxed); }
// A draw deferred because a shader or pipeline it needs is still compiling (State::n_skipped).
inline void NoteDrawPendingCompile() { NoteSkip(SkipReason::PendingCompile); }
// True while the background translation or compile of `s` is in flight (not once it failed).
inline bool ShaderCompiling(const Shader* s) { return s == &S.pending_shader || s->pending; }
// S.be for the hooks that run off the encoder thread (CommitDoneFn's arena recycling on a Metal
// completion thread, the presenter's texture hooks): set by Init, cleared by ReleaseBackend before
// it resets S.be. A hook that loaded it before the clear still finds the backend alive: its
// destructor first waits for every completion handler (and the presenter's hooks are unset first).
std::atomic<GnmBackend*> g_hook_be{nullptr};

// PS4_GNM_MTL4_ONLY_CLEARS=1 on the Metal 4 backend (debug, set by Init): draws are skipped once
// their render pass has begun, so the pass's clears and loads happen and the draw does not.
bool g_only_clears = false;
// The backend is Metal 4 (set by Init with the backend; read by completion handlers, which must not
// touch S.be: see g_hook_be)
std::atomic<bool> g_backend_metal4{false};
// PS4_GNM_ENCODER_STATUS=1 on the Metal 3 backend (set by Init; see EncoderStatusEnabled)
bool g_encoder_status = false;

// The backend runs the renderer's work of these kinds (ps4_gnm_backend.h, GnmCap*). Metal 4 lacks
// some until the renderer keeps everything that work touches resident; it runs only with
// PS4_GNM_MTL4_ONLY_CLEARS=1, and the work it lacks is skipped (counted, logged under `what`) or
// done on the CPU. The present's copy into the presenter's slot is not gated: both textures are
// resident (texture hooks), and without it no frame reaches the screen.
bool BackendHas(uint32_t caps, const char* what = nullptr) {
    if ((S.be->Caps() & caps) == caps) return true;
    if (what)
        RLog(what, "%s: the %s backend lacks it (PS4_GNM_MTL4_ONLY_CLEARS); not done on the GPU", what,
             BackendName(S.be->Kind()));
    return false;
}


// Frame pacing diagnostics: CPU time spent in operations that can stall a frame,
// accumulated between presents and reported for long frames (hitches).
struct HitchStats {
    double shader_ms = 0, gcn_ms = 0, mtl_ms = 0, pso_ms = 0, upload_ms = 0, wait_ms = 0;
    double lookup_ms = 0, fn_ms = 0; // translation cache lookup; MTLFunction creation
    // blocked on background kernel compiles: the CP at the end of a submission, the encoder at a
    // dispatch (both may wait for the same compile at the same time)
    double kernel_wait_ms = 0, kernel_enc_wait_ms = 0;
    uint32_t kernel_waits = 0;
    double kernel_enc_max_ms = 0; // the longest encoder wait and its kernel
    uint64_t kernel_enc_max_addr = 0;
    uint32_t shaders = 0, psos = 0, uploads = 0, gpu_uploads = 0, pending_draws = 0;
};
HitchStats g_hitch;

// Session totals of Metal compile work by where it ran (printed with the frame-time lines):
// synchronous work runs on the CP or encoder thread inside a frame and is what hitches.
struct CompileCounter {
    std::atomic<uint64_t> n{0}, us{0}, max_us{0}, over8{0};
    void Add(double ms) {
        const uint64_t u = (uint64_t)(ms * 1000.0);
        n.fetch_add(1, std::memory_order_relaxed);
        us.fetch_add(u, std::memory_order_relaxed);
        if (u > 8000) over8.fetch_add(1, std::memory_order_relaxed);
        for (uint64_t m = max_us.load(std::memory_order_relaxed);
             u > m && !max_us.compare_exchange_weak(m, u, std::memory_order_relaxed);) {
        }
    }
};
struct CompileStats {
    CompileCounter lib_sync, lib_store, pso_sync, cpso_sync;
    // dispatches whose kernel was still compiling when the encoder reached them (time blocked)
    CompileCounter kernel_wait;
    // command stream runs whose end waited for kernels still compiling (time blocked, CP thread)
    CompileCounter kernel_cp_wait;
    std::atomic<uint64_t> kernel_ready{0}; // first dispatches whose kernel was compiled in time
    std::atomic<uint64_t> lib_async{0}, lib_prewarmed{0}, pso_async{0}, store_fallbacks{0};
    // pipelines built in play that the archive did not hold (their GPU code was compiled)
    std::atomic<uint64_t> live_render{0}, live_compute{0};
};
CompileStats g_compile;

// The shaders and pipelines the title used (<title cache>/guest.rec); never destroyed.
ps4gnm_guest::Recorder& g_guest = *new ps4gnm_guest::Recorder;

// One line per thing play had to compile, with what it lacks from what is recorded (at most 200).
void ReportLive(const char* what, uint64_t hash, const std::string& why) {
    static std::atomic<int> n{0};
    if (n.fetch_add(1) < 200)
        fprintf(stderr, "[gnm-live-key] %s %016llx: %s\n", what, (unsigned long long)hash, why.c_str());
}

// The capture and expansion shaders of earlier sessions (ps4_gnm_expansions.h). PS4_GNM_EXPANSIONS: unset or 0:
// made from their vertex shader in every session; 1: not where their libraries are in the store; record: made, and
// noted for later sessions; check: as 1, and each one taken is made in the background too and compared.
enum class Expansions : uint8_t { Off, Use, Record, Check };
Expansions ExpansionsMode() {
    static const Expansions mode = [] {
        const char* e = getenv("PS4_GNM_EXPANSIONS");
        if (!e || !*e || !strcmp(e, "0")) return Expansions::Off;
        if (!strcmp(e, "record")) return Expansions::Record;
        return strcmp(e, "check") ? Expansions::Use : Expansions::Check;
    }();
    return mode;
}
ps4gnm_expansions::Table& g_expansions = *new ps4gnm_expansions::Table; // opened by Init
struct ExpansionStats {
    std::atomic<uint64_t> taken{0}, made{0}, made_us{0}, checked{0}, different{0};
} g_expansion_stats;

// How long a frame's draws may wait for pipelines that build in the background, before they are left
// out of the picture. PS4_GNM_PSO_WAIT_MS (default 6; 0: not at all). Encoder thread but for `frame`.
struct PsoWait {
    std::atomic<uint64_t> frame{0}; // presents
    uint64_t of = 0;
    double spent_ms = 0;
    std::atomic<uint64_t> waits{0}, met{0}, total_us{0};
    double Left() {
        static const double limit = [] {
            const char* e = getenv("PS4_GNM_PSO_WAIT_MS");
            return e && *e ? atof(e) : 6.0;
        }();
        const uint64_t f = frame.load(std::memory_order_relaxed);
        if (f != of) {
            of = f;
            spent_ms = 0;
        }
        return limit - spent_ms;
    }
    // True if `done` was signalled within what the frame has left.
    bool For(dispatch_semaphore_t done) {
        const double left = Left();
        if (left < 0.1) return false;
        const double t0 = CFAbsoluteTimeGetCurrent();
        const bool ok = dispatch_semaphore_wait(done, dispatch_time(DISPATCH_TIME_NOW, (int64_t)(left * NSEC_PER_MSEC))) == 0;
        const double ms = (CFAbsoluteTimeGetCurrent() - t0) * 1000.0;
        spent_ms += ms;
        waits++;
        met += ok;
        total_us += (uint64_t)(ms * 1000.0);
        return ok;
    }
};
PsoWait g_pso_wait;

// For scripts (tools/shader_gate.sh), name=value: what play compiled (*live: how much), what it found ready,
// and the time its frames stood still for a compile.
std::string GateLine(uint64_t* live) {
    const uint64_t libs = g_compile.lib_sync.n.load() + g_compile.lib_async.load() +
                          (S.kernels ? S.kernels->Started(ps4gnm_kernels::Compiler::kDispatch) : 0);
    const uint64_t render = g_compile.live_render.load(), compute = g_compile.live_compute.load();
    const uint64_t in_frame_us = g_compile.lib_sync.us.load() + g_compile.pso_sync.us.load() +
                                 g_compile.cpso_sync.us.load() + g_compile.kernel_wait.us.load() + g_pso_wait.total_us.load();
    char b[400];
    snprintf(b, sizeof(b),
             "[gnm-gate] live=%llu live_libs=%llu live_render=%llu live_compute=%llu ready_libs=%llu skipped_draws=%llu "
             "compile_ms_in_frames=%.0f pso_waits=%llu pso_waits_met=%llu verdict=%s",
             (unsigned long long)(libs + render + compute), (unsigned long long)libs, (unsigned long long)render,
             (unsigned long long)compute, (unsigned long long)(g_compile.lib_prewarmed.load() + g_compile.lib_store.n.load()),
             (unsigned long long)SkippedFor(SkipReason::PendingCompile), in_frame_us / 1000.0,
             (unsigned long long)g_pso_wait.waits.load(), (unsigned long long)g_pso_wait.met.load(),
             libs + render + compute ? "FAIL" : "PASS");
    if (live) *live = libs + render + compute;
    return b;
}

void PrintCompileStats() {
    auto c = [](const CompileCounter& k, char* out, size_t n) {
        snprintf(out, n, "%llu (%.0f ms, max %.1f ms, %llu over 8 ms)", (unsigned long long)k.n.load(),
                 k.us.load() / 1000.0, k.max_us.load() / 1000.0, (unsigned long long)k.over8.load());
    };
    char a[96], b[96], d[96], l[96];
    c(g_compile.lib_sync, a, sizeof(a));
    c(g_compile.lib_store, l, sizeof(l));
    c(g_compile.pso_sync, b, sizeof(b));
    c(g_compile.cpso_sync, d, sizeof(d));
    fprintf(stderr, "[gnm-compile] session: libraries in frame %s, loaded from the store in frame %s, in background %llu, "
                    "from warm-up %llu; render pipelines in frame %s, in background %llu; compute pipelines in frame %s; "
                    "stored libraries replaced after a pipeline failure %llu\n",
            a, l, (unsigned long long)g_compile.lib_async.load(), (unsigned long long)g_compile.lib_prewarmed.load(), b,
            (unsigned long long)g_compile.pso_async.load(), d, (unsigned long long)g_compile.store_fallbacks.load());
    if (S.kernels) {
        char w[96], cw[96];
        c(g_compile.kernel_wait, w, sizeof(w));
        c(g_compile.kernel_cp_wait, cw, sizeof(cw));
        using KC = ps4gnm_kernels::Compiler;
        fprintf(stderr, "[gnm-compile] session: compute kernels compiled in the background %llu (%.0f ms, %llu failed), "
                        "%llu ready at their first dispatch, waited for by the encoder %s, by the CP at the end of a "
                        "submission %s; draw shaders through the same queue %llu (%.0f ms, %llu failed); %llu compiles "
                        "at once at most\n",
                (unsigned long long)S.kernels->Started(KC::kDispatch), S.kernels->CompileMs(KC::kDispatch),
                (unsigned long long)S.kernels->Failed(KC::kDispatch), (unsigned long long)g_compile.kernel_ready.load(), w,
                cw, (unsigned long long)S.kernels->Started(KC::kDraw), S.kernels->CompileMs(KC::kDraw),
                (unsigned long long)S.kernels->Failed(KC::kDraw), (unsigned long long)S.kernels->PeakRunning());
    }
    ps4gnm_lib_store::PrintStats();
    // What play had to compile: 0 after a complete preparation (gnm-prepare).
    const uint64_t libs = g_compile.lib_sync.n.load() + g_compile.lib_async.load() +
                          (S.kernels ? S.kernels->Started(ps4gnm_kernels::Compiler::kDispatch) : 0);
    const uint64_t render = g_compile.live_render.load(), compute = g_compile.live_compute.load();
    fprintf(stderr, "[gnm-live] session: %llu live compiles: %llu libraries, %llu render pipelines, %llu compute pipelines; "
                    "%llu draws skipped for them\n",
            (unsigned long long)(libs + render + compute), (unsigned long long)libs, (unsigned long long)render,
            (unsigned long long)compute, (unsigned long long)SkippedFor(SkipReason::PendingCompile));
    fprintf(stderr, "%s\n", GateLine(nullptr).c_str());
    const ExpansionStats& x = g_expansion_stats;
    fprintf(stderr, "[gnm-draw] triangle expansions: %llu pairs known from earlier sessions, %llu made (%.1f ms); checked %llu, different %llu\n",
            (unsigned long long)x.taken.load(), (unsigned long long)x.made.load(), x.made_us.load() / 1000.0,
            (unsigned long long)x.checked.load(), (unsigned long long)x.different.load());
}

bool g_trace_reads = false;
bool ReadGuest(void* c, uint64_t addr, void* dst, uint64_t size) {
    GuestContext* ctx = (GuestContext*)c;
    if (!ctx || !ctx->mem_base || addr == 0 || addr >= ctx->mem_size || size > ctx->mem_size - addr)
        return false;
    // (the completed seq first: a write it counts as done is in memory by then)
    const uint64_t completed = t_known_reads ? S.completed_pub.load() : 0;
    memcpy(dst, ctx->mem_base + addr, size);
    if (t_known_reads) g_known_writes.Apply(addr, dst, size, completed);
    if (g_trace_reads) fprintf(stderr, "[gnm-trace]      read 0x%llx +%llu\n", (unsigned long long)addr, (unsigned long long)size);
    return true;
}

using GmPages = std::vector<uint32_t>; // sorted page numbers
// The textures a dispatch bound (Metal slot, texture), for a re-run that must bind the same ones.
using GmTextures = std::vector<std::pair<uint32_t, id<MTLTexture>>>;

// Counters (since the start; the perf line prints the change per frame).
struct GmStats {
    std::atomic<uint64_t> sync{0}, fast{0}, reruns{0}, refused{0}, mispredicted{0};
    std::atomic<uint64_t> cp_waits{0}, cp_wait_us{0};
    std::atomic<uint64_t> chains{0};          // signal-and-wait points of fast dispatches
    // from a miss's verdict (the listener) to the start of the first re-run it made due: the
    // time a re-run waits for someone to run it; summed, and the longest (reset by the perf line)
    std::atomic<uint64_t> rerun_wait_us{0};
    std::atomic<uint64_t> rerun_wait_max_us{0};
    // from that verdict to the end of the last re-run it made due (a chain's members after the
    // missed one re-run too, one after the other): the longest (reset by the perf line)
    std::atomic<uint64_t> rerun_chain_max_us{0};
    std::atomic<uint64_t> no_slot{0};         // dispatches without a fault buffer (skipped)
    std::atomic<uint64_t> draw_mapped{0};     // 64 MiB pages mapped after draws met them unmapped
    std::atomic<uint64_t> draw_harvests{0};   // harvests of the draws' fault slot (GmDrawSlot)
    std::atomic<uint64_t> draw_unmappable{0}; // tries to map a page for draws that failed (GmMapPages)
    std::atomic<uint64_t> no_indirect{0};     // passes whose indirect arguments had no buffer (skipped)
    std::atomic<uint64_t> pass_failed{0};     // passes whose binding failed after their probe ran
} g_gm_stats;

// ---- Sampled textures over guest memory a fast dispatch's pass wrote outside its prediction ----
// (its predicted pages were noted as pending GPU writes of its command buffer when it was
// encoded). Found once its result is known, before the result is published (2t): by the ticket
// listener or the re-run. They must not take the texture cache's lock there (it is held while
// the cache waits for the GPU, which may be waiting for that very 2t), so the ranges are queued
// and the encoder applies them before it looks up any sampled texture (GmApplyInvalidations):
// work ordered after the dispatch is encoded only after its 2t.
// The exact buffer stores of a fast dispatch's pass (NoteBufferStore) are queued the same way once
// the pass is known to have run, and handed to the texture cache there (NoteBufferWrite): the
// cache's guest-newer marks then come from work that really ran, as on the sync path.
// Stores carry the write-site sequence their dispatch was encoded at (TextureCache::NoteBufferWrite's
// encoded_at): a surface the GPU writes later in stream order keeps its texture, whatever the order
// in which the store becomes known.
struct GmStore {
    uint64_t addr, size, encoded_at;
};
struct GmInvalidations {
    std::mutex mu; // held only to append or take the lists
    std::vector<GpuWrite> ranges;
    std::vector<GmStore> stores;
    std::atomic<bool> any{false};
} g_gm_inval;

struct GmResult;
void GmInvalidateOutside(const GmResult& res, const GmPages* pred);

// Encoder: applies the queued invalidations. The ranges of a ticket are queued (any = true,
// under mu) before its result is published (GmSignal, release); work ordered after the ticket is
// encoded after its CP saw the ticket final (GmResolved, acquire) and handed the work over
// through encq's queue: so this load sees them. A load that misses ranges queued later only
// misses tickets the work is not ordered after.
void GmApplyInvalidations() {
    if (!g_gm_inval.any.load(std::memory_order_acquire) || !S.tex) return;
    thread_local std::vector<GpuWrite> w;
    thread_local std::vector<GmStore> st;
    {
        std::lock_guard<std::mutex> lk(g_gm_inval.mu);
        w.swap(g_gm_inval.ranges);
        st.swap(g_gm_inval.stores);
        g_gm_inval.any.store(false, std::memory_order_relaxed);
    }
    if (!w.empty()) S.tex->InvalidateWrites(w);
    for (const GmStore& x : st) S.tex->NoteBufferWrite(x.addr, x.size, S.write_epoch, x.encoded_at);
    w.clear();
    st.clear();
}

// Queues the exact buffer stores of a fast dispatch's pass that ran (any thread; never blocks on
// the texture cache), before its result is published. encoded_at: S.write_site_seq when the
// dispatch was encoded.
void GmQueueStores(const std::vector<std::pair<uint64_t, uint64_t>>& stores, uint64_t encoded_at) {
    if (stores.empty()) return;
    std::lock_guard<std::mutex> lk(g_gm_inval.mu);
    for (const auto& [a, n] : stores) g_gm_inval.stores.push_back({a, n, encoded_at});
    g_gm_inval.any.store(true, std::memory_order_release);
}

// ---- CP thread: ordering of the CP's reads after fast guest memory dispatches ----
// The CP reads guest memory for later draws and dispatches (resource table walks, the choice of
// a shader permutation, vertex fetch sharps) and the encoder uploads sampled textures from it.
// On GCN all of that is read on the GPU, after the dispatches the queue synchronized with. Here
// it is read on the CPU when the work is prepared, and what it read is encoded: a later re-run
// cannot undo it. So once a synchronization (ComputeBarrier) made pending tickets visible to a
// queue, the first draw or dispatch prepared for that queue that reads guest memory on the CPU
// waits for all of them, whatever pages they predicted: a pass can write pages outside its
// prediction (its probe could not know them), and its result is known only once it ran.
// Without a synchronization the two are not ordered on GCN either, and the CP goes on.
struct GmCpState {
    std::deque<uint64_t> pending; // tickets handed out and not yet final, oldest first
    uint64_t visible[2] = {};     // per queue (kQueueGfx / kQueueCompute): tickets it waits for
    int queue = kQueueGfx;        // the queue of the draw / dispatch being prepared
} g_gm_cp;

// CP thread: the draw / dispatch prepared next is for this queue.
void GmCpQueue(int queue) {
    g_gm_cp.queue = queue;
}

void GmCpPrune() {
    auto& c = g_gm_cp;
    if (c.pending.empty()) return;
    const uint64_t done = GmResolved();
    while (!c.pending.empty() && c.pending.front() <= done) c.pending.pop_front();
}

// The renderer gives up on the GPU (any thread): every ticket counts as final (and skipped), the
// waits for them end and the existing hang handling (S.hung) takes over.
void GmGiveUp(const char* why) {
    fprintf(stderr, "[gnm-draw] GPU watchdog: %s; disabling GPU rendering\n", why);
    S.hung = true;
    ps4_metal_screen_release_held(); // as in WaitAll's watchdog: held frames' flips complete
    g_gms.released.store(true, std::memory_order_release);
    if (g_gms.ev) GmSignal(1ull << 62);
    GmNotify();
}

// CP thread: waits until ticket t's result is final. Gives up on the GPU (GmGiveUp) when no
// ticket becomes final within the GPU timeout.
void GmCpWait(uint64_t t) {
    const double t0 = CFAbsoluteTimeGetCurrent();
    g_gm_stats.cp_waits++;
    Flush(false); // the dispatch may still be in the open command buffer
    const auto timeout = std::chrono::duration<double, std::milli>(S.gpu_timeout_ms);
    uint64_t seen = GmResolved();
    auto deadline = std::chrono::steady_clock::now() + timeout;
    // re-runs due are made by the service thread (and the encoder); inline (no encoder thread)
    // this thread services them too while it waits
    const bool inline_enc = encq::Inline();
    while (GmResolved() < t && !S.hung) {
        if (inline_enc) {
            encq::Locked lk;
            GmService();
        }
        {
            std::unique_lock<std::mutex> lk(g_gms.mu);
            g_gms.cv.wait_until(lk, deadline, [&] {
                return GmResolved() >= t || (inline_enc && g_gms.miss.load(std::memory_order_acquire)) || S.hung;
            });
        }
        const uint64_t now = GmResolved();
        if (now != seen) {
            seen = now;
            deadline = std::chrono::steady_clock::now() + timeout;
        } else if (now < t && std::chrono::steady_clock::now() >= deadline) {
            char why[160];
            snprintf(why, sizeof(why), "the CP waited %.0f ms for guest memory dispatch %llu (final up to %llu)",
                     S.gpu_timeout_ms, (unsigned long long)t, (unsigned long long)now);
            GmGiveUp(why);
        }
    }
    g_gm_stats.cp_wait_us += (uint64_t)((CFAbsoluteTimeGetCurrent() - t0) * 1e6);
    GmCpPrune();
}

// CP thread: the draw / dispatch being prepared reads guest memory on the CPU (or has the encoder
// read it: sampled textures). Waits for the tickets visible to its queue (see GmCpState).
void GmCpOrder() {
    auto& c = g_gm_cp;
    if (encq::t_worker || encq::t_in_job) return; // encoder work: ordered by the encoder
    GmCpPrune();
    if (c.pending.empty() || c.pending.front() > c.visible[c.queue]) return;
    uint64_t t = 0; // the newest pending ticket visible to the queue (they become final in order)
    for (auto it = c.pending.rbegin(); it != c.pending.rend(); ++it)
        if (*it <= c.visible[c.queue]) {
            t = *it;
            break;
        }
    GmCpWait(t);
}

// CP thread: runs f(reader) with a reader of guest memory, ordered after the tickets the queue
// synchronized with.
template <class F>
auto GmCpGuarded(F&& f) {
    GmCpOrder();
    return f(&ReadGuest);
}


// gcn_set_image_address_check: false only for an address that is provably unmapped (in a free
// extent or an untouched reservation, recomp_vm_unmapped_ranges, or past guest memory). The check
// runs for every table entry of every specialization and binding, on the CP and encoder threads:
// each thread keeps its own copy of the unmapped ranges and refreshes it only when the VM
// generation changed, so a query is an atomic load and a binary search, without vm_mutex.
struct UnmappedRanges {
    uint64_t gen = 0;
    std::vector<std::array<uint64_t, 2>> r; // sorted, disjoint [start, end)
};
const UnmappedRanges& GuestUnmappedRanges(GuestContext* ctx) {
    static thread_local UnmappedRanges u;
    const uint64_t gen = recomp_vm_generation();
    if (gen != u.gen) {
        for (;;) {
            uint64_t got = 0;
            const size_t n = recomp_vm_unmapped_ranges(ctx, reinterpret_cast<uint64_t(*)[2]>(u.r.data()), u.r.size(), &got);
            if (n <= u.r.size()) {
                u.r.resize(n);
                u.gen = got;
                break;
            }
            u.r.resize(n + 16); // grew since the count: ask again
        }
    }
    return u;
}
bool GuestAddressMapped(void* c, uint64_t addr) {
    GuestContext* ctx = (GuestContext*)c;
    if (!ctx || addr == 0 || addr >= ctx->mem_size) return false;
    const UnmappedRanges& u = GuestUnmappedRanges(ctx);
    auto it = std::upper_bound(u.r.begin(), u.r.end(), addr,
                               [](uint64_t a, const std::array<uint64_t, 2>& x) { return a < x[0]; });
    return it == u.r.begin() || addr >= (it - 1)->at(1);
}

// =====================================================================================
// Guest memory as MTLBuffers (UMA, zero copy). Guest memory is one 512 GiB anonymous
// mapping, far larger than a Metal buffer may be, so it is exposed in 64 MiB aligned windows
// (created lazily with newBufferWithBytesNoCopy). A range crossing windows gets a buffer
// spanning all windows it touches. Window 0 starts at PS4_GNM_WINDOW0_BASE, above the guest
// NULL page area (ps4_gnm_guest_window.h).
// =====================================================================================
const uint64_t kWindow = PS4_GNM_WINDOW_SIZE;
const uint64_t kSubWindow = 16ull << 20;
const uint64_t kCrossWindowAlign = 2ull << 20;
const uint64_t kAcctWindow = 2ull << 20;

// Guest ranges whose host pages were replaced (direct memory remapped/unmapped by the
// kernel layer). A no-copy MTLBuffer keeps referencing the pages it was created over,
// so windows overlapping such a range are dropped and re-created on next use.
std::mutex g_remap_mutex;
std::vector<std::pair<uint64_t, uint64_t>> g_remapped;
std::atomic<bool> g_remap_pending{false};

// The windows looked up last: most draws hit the same few.
struct GuestBufMru {
    uint64_t base = 0;
    uint64_t end = 0;
    GuestWin* win = nullptr; // into S.guest_bufs (the MRU is cleared whenever entries are erased)
};
GuestBufMru g_guest_buf_mru[4];
uint32_t g_guest_buf_mru_next = 0;
// Behind them, the window last used for a 16 MiB piece of guest memory (by its number modulo 64): the
// draws of a scene bind buffers from more places than four. Cleared with the MRU.
GuestBufMru g_guest_buf_slot[64];
GuestBufMru& GuestBufSlot(uint64_t addr) { return g_guest_buf_slot[(addr >> 24) & 63]; }
void ForgetGuestBufs(const GuestWin* win) { // nullptr: all of them
    for (auto& m : g_guest_buf_mru)
        if (!win || m.win == win) m = GuestBufMru{};
    for (auto& m : g_guest_buf_slot)
        if (!win || m.win == win) m = GuestBufMru{};
}

// GPU memory telemetry and budget (ps4_gnm_membudget.h, docs/gpu-memory-budget.md). A sampler
// thread measures wired memory, the process footprint, MTLDevice.currentAllocatedSize and the
// live no-copy guest buffers once a second and keeps the budget state; it runs apart from the
// renderer so it keeps reporting while the GPU or the encoder is stuck. PS4_GNM_MEM_LOG=<seconds>:
// one "[gnm-mem]" line per period (default 10, 0 = off) and whenever a value grew by 256 MiB.
// The encoder thread releases idle windows (and, over budget, every window not bound in the last
// 250 ms plus the transient staging caches) in SweepGuestWindows.
struct GpuMem {
    ps4_gpumem_policy policy{};
    ps4_gpumem_windows wins{};
    uint64_t wired_base = 0;
    bool on = false;
    std::atomic<bool> over{false};          // charged > budget (with hysteresis), set by the sampler
    std::atomic<uint64_t> charged{0};       // latest charged total, set by the sampler
    uint64_t tick = 0;                      // encoder thread: time of the current Commit
    uint64_t last_sweep = 0, last_refused_clear = 0; // encoder thread
    ps4_gpumem_purge_state purge{};         // encoder thread
    // Released buffers stay alive while a command buffer in flight references them, so their
    // accounting is removed only once every command buffer up to `seq` has completed.
    struct Pending {
        uint64_t key, length, seq;
    };
    std::deque<Pending> pending;            // encoder thread, in seq order
    // Window spans refused at creation (key -> ps4_gpumem_admit), so later binds neither walk the
    // VM regions again nor retry; cleared on remaps and every policy.idle_ns.
    std::unordered_map<uint64_t, uint8_t> refused;
    // 64 MiB pages draws met unmapped that could not be mapped (GmMapPages): not tried again by
    // every harvest; cleared with `refused`.
    std::unordered_set<uint32_t> draw_unmappable;
    // Read-only copies made in the open command buffer (they live in its upload chunks), keyed by
    // the exact guest range: one copy per range and command buffer.
    struct Copy {
        uint64_t addr, size;
        id<MTLBuffer> buf;
        uint64_t off;
    };
    std::unordered_map<uint64_t, Copy> copies_open;
    std::atomic<uint64_t> released{0}, released_bytes{0}, purges{0}, large{0};
    // Texture cache eviction (EvictTextures, encoder thread)
    ps4_texcache_policy texpol{};
    uint64_t last_tex_evict = 0, last_gpu_evict = 0;
    bool tex_purge = false; // the over-budget sweep purged: evict idle sampled textures too
    // time Commit spends in SweepGuestWindows + EvictTextures (encoder thread writes, sampler reads)
    std::atomic<uint64_t> sweep_ns{0}, sweep_max_ns{0};
    std::atomic<uint64_t> refused_large{0}, refused_holes{0}, refused_written{0}, copies{0}, copy_bytes{0};
};
GpuMem g_mem;
// The texture cache as seen by the sampler thread (set once the cache exists).
std::atomic<TextureCache*> g_mem_tex{nullptr};

// Packed span key for guest_bufs: both base and length are 16 KiB aligned (low 14 bits zero).
inline uint64_t PackGuestWinKey(uint64_t base, uint64_t end) {
    return (base >> 14) | (((end - base) >> 14) << 36);
}
inline void KeySpan(uint64_t key, uint64_t* base, uint64_t* end) {
    const uint64_t b = (key & ((1ull << 36) - 1)) << 14;
    *base = b;
    *end = b + ((key >> 36) << 14);
}
inline void KeySlotRange(uint64_t key, uint64_t grain, uint64_t* first, uint64_t* n) {
    uint64_t base, end;
    KeySpan(key, &base, &end);
    *first = base / grain;
    *n = (end > base) ? ((end - 1) / grain - *first + 1) : 0;
}

void TakeGpuMemSample(ps4_gpumem_sample* s) {
    memset(s, 0, sizeof(*s));
    s->t_ns = clock_gettime_nsec_np(CLOCK_UPTIME_RAW);
    s->wired = ps4_gpumem_wired_bytes();
    s->footprint = ps4_gpumem_footprint_bytes();
    s->device = S.dev ? (uint64_t)S.dev.currentAllocatedSize : 0;
    ps4_gpumem_windows_read(&g_mem.wins, s);
}

void StartGpuMemSampler(uint64_t mem_size) {
    // the policy is needed by GuestBuffer even if the accounting below cannot start
    ps4_gpumem_policy_init(&g_mem.policy, ps4_gpumem_mem_total(), getenv("PS4_GNM_GPU_BUDGET_PCT"),
                           getenv("PS4_GNM_GPU_BUDGET_MB"), getenv("PS4_GNM_GPU_WINDOW_IDLE_S"));
    ps4_texcache_policy_init(&g_mem.texpol, &g_mem.policy, getenv("PS4_GNM_TEX_CACHE_MB"), getenv("PS4_GNM_TEX_KEEP_MS"));
    g_mem.tick = clock_gettime_nsec_np(CLOCK_UPTIME_RAW);
    if (!ps4_gpumem_windows_init(&g_mem.wins, mem_size, kAcctWindow)) return;
    g_mem.wired_base = ps4_gpumem_wired_bytes();
    g_mem.on = true;
    const char* lv = getenv("PS4_GNM_MEM_LOG");
    const uint64_t period_s = lv ? strtoull(lv, nullptr, 10) : 10;
    // PS4_GNM_MEM_MAP=<seconds>: what the process memory consists of, one line per period (default 0, off:
    // reading it holds up page faults of the game for some milliseconds).
    const char* mv = getenv("PS4_GNM_MEM_MAP");
    const uint64_t map_s = mv ? strtoull(mv, nullptr, 10) : 0;
    const char* sv = getenv("PS4_GNM_MEM_SCRUB");
    const uint64_t scrub_s = sv ? strtoull(sv, nullptr, 10) : 0;
    std::thread([period_s, map_s, scrub_s] {
        pthread_setname_np("gnm-mem");
        uint64_t map_last = 0, scrub_last = 0, scrub_bytes = 0;
        ps4_gpumem_log_state log{};
        ps4_gpumem_budget_state budget{};
        uint64_t peak_charged = 0, peak_wired = 0, peak_tex = 0;
        const uint64_t t_start = clock_gettime_nsec_np(CLOCK_UPTIME_RAW);
        for (;;) {
            ps4_gpumem_sample s;
            @autoreleasepool {
                TakeGpuMemSample(&s);
            }
            const uint64_t charged = ps4_gpumem_charged(&s);
            peak_charged = std::max(peak_charged, charged);
            peak_wired = std::max(peak_wired, s.wired);
            TextureCache* tc = g_mem_tex.load(std::memory_order_acquire);
            const TextureCache::MemStats ts = tc ? tc->GetMemStats() : TextureCache::MemStats{};
            peak_tex = std::max(peak_tex, ts.sampled_bytes);
            char line[512];
            const int change = ps4_gpumem_budget_update(&budget, &g_mem.policy, charged);
            g_mem.charged.store(charged, std::memory_order_relaxed);
            g_mem.over.store(budget.over != 0, std::memory_order_release);
            if (change) {
                ps4_gpumem_format(line, sizeof(line), &s, g_mem.wired_base, &g_mem.policy);
                if (change > 0 && budget.times_over == 1)
                    fprintf(stderr, "[gnm-mem] WARNING: over the GPU memory budget (%llu%% of RAM): releasing "
                                    "guest windows not in use and purging staging caches; %s\n",
                            (unsigned long long)(g_mem.policy.budget * 100 / std::max<uint64_t>(1, g_mem.policy.mem_total)),
                            line);
                else if (change > 0)
                    RLog("gpumem-over", "[gnm-mem] over the GPU memory budget again (%llu times): %s",
                         (unsigned long long)budget.times_over, line);
                else
                    RLog("gpumem-under", "[gnm-mem] back under the GPU memory budget: %s", line);
            }
            if (period_s && ps4_gpumem_log_due(&log, &s, period_s * 1000000000ull, 256ull << 20)) {
                ps4_gpumem_format(line, sizeof(line), &s, g_mem.wired_base, &g_mem.policy);
                fprintf(stderr, "[gnm-mem] %s; peak charged %llu MiB, peak wired %llu MiB; released %llu windows "
                                "(%llu MiB), purges %llu, large %llu, refused %llu too large / %llu with holes / %llu "
                                "written, copies %llu (%llu MiB)%s\n",
                        line, (unsigned long long)(peak_charged >> 20), (unsigned long long)(peak_wired >> 20),
                        (unsigned long long)g_mem.released.load(), (unsigned long long)(g_mem.released_bytes.load() >> 20),
                        (unsigned long long)g_mem.purges.load(), (unsigned long long)g_mem.large.load(),
                        (unsigned long long)g_mem.refused_large.load(), (unsigned long long)g_mem.refused_holes.load(),
                        (unsigned long long)g_mem.refused_written.load(), (unsigned long long)g_mem.copies.load(),
                        (unsigned long long)(g_mem.copy_bytes.load() >> 20), budget.over ? "; OVER BUDGET" : "");
                if (tc) {
                    fprintf(stderr, "[gnm-mem] texture cache at %llu s: sampled %llu (%llu MiB, peak %llu MiB, budget %llu MiB), "
                                    "GPU-owned %llu (%llu MiB); evicted %llu (%llu MiB), superseded GPU-owned %llu (%llu MiB), "
                                    "unchanged uploads skipped %llu\n",
                            (unsigned long long)((s.t_ns - t_start) / 1000000000ull),
                            (unsigned long long)ts.sampled_count, (unsigned long long)(ts.sampled_bytes >> 20),
                            (unsigned long long)(peak_tex >> 20),
                            (unsigned long long)(g_mem.texpol.budget == UINT64_MAX ? 0 : g_mem.texpol.budget >> 20),
                            (unsigned long long)ts.gpu_count, (unsigned long long)(ts.gpu_bytes >> 20),
                            (unsigned long long)tc->EvictedCount(), (unsigned long long)(tc->EvictedBytes() >> 20),
                            (unsigned long long)tc->EvictedGpuCount(), (unsigned long long)(tc->EvictedGpuBytes() >> 20),
                            (unsigned long long)ts.cpu_uploads_skipped);
                }
                if (tc) {
                    const TextureCache::GpuOwnedStats go = tc->GetGpuOwnedStats(10000000000ull);
                    fprintf(stderr, "[gnm-mem] GPU-owned surfaces: %llu (%llu MiB) overlapped by newer surfaces, %llu (%llu MiB) "
                                    "unused for 10 s\n",
                            (unsigned long long)go.superseded_count, (unsigned long long)(go.superseded_bytes >> 20),
                            (unsigned long long)go.idle_count, (unsigned long long)(go.idle_bytes >> 20));
                }
                fprintf(stderr, "[gnm-mem] sweeps: %.1f ms total, longest %.2f ms since the last line\n",
                        g_mem.sweep_ns.exchange(0, std::memory_order_relaxed) / 1e6,
                        g_mem.sweep_max_ns.exchange(0, std::memory_order_relaxed) / 1e6);
                if (ps4gnm_pso_archive::Enabled()) {
                    const ps4gnm_pso_archive::Stats ps = ps4gnm_pso_archive::GetStats();
                    fprintf(stderr, "[gnm-mem] pipelines: %zu in memory's archives, %zu left on disk in %zu files; %llu of these asked for "
                                    "(%llu loaded from their file), %zu files open for them (%llu MiB)\n",
                            ps.known, ps.closed, ps.closed_files, (unsigned long long)ps.asked,
                            (unsigned long long)ps.from_file, ps.open_files, (unsigned long long)(ps.open_bytes >> 20));
                }
            }
            // PS4_GNM_MEM_SCRUB=<seconds>: zero pages that reads of unmapped guest addresses left (recomp_vm_release.h)
            if (scrub_s && s.t_ns - scrub_last >= scrub_s * 1000000000ull && S.ctx) {
                scrub_last = s.t_ns;
                uint64_t cursor = 0, bytes = 0, most = 0;
                do { // in small steps: the game's own mappings wait for each
                    const uint64_t t0 = clock_gettime_nsec_np(CLOCK_UPTIME_RAW);
                    bytes += recomp_vm_release_unmapped(S.ctx, &cursor, 8);
                    most = std::max(most, clock_gettime_nsec_np(CLOCK_UPTIME_RAW) - t0);
                    usleep(200);
                } while (cursor);
                scrub_bytes += bytes;
                if (bytes >= (64ull << 20))
                    fprintf(stderr, "[gnm-mem] gave back %llu MiB of pages at unmapped guest addresses (%llu MiB in all; "
                                    "longest step %.2f ms)\n",
                            (unsigned long long)(bytes >> 20), (unsigned long long)(scrub_bytes >> 20), most / 1e6);
            }
            if (map_s && s.t_ns - map_last >= map_s * 1000000000ull) {
                map_last = s.t_ns;
                if (GuestContext* ctx = S.ctx) {
                    const UnmappedRanges& u = GuestUnmappedRanges(ctx);
                    char map[1024];
                    ps4_gpumem_map_line(map, sizeof(map), ctx->mem_base, ctx->mem_size,
                                        reinterpret_cast<const uint64_t(*)[2]>(u.r.data()), u.r.size());
                    fprintf(stderr, "[gnm-mem] %s\n", map);
                }
            }
            usleep(1000000);
        }
    }).detach();
}

uint64_t CompletedSeq();

void AliasWindowReleased(GuestWin& w, uint64_t key);
void AliasPruneReleased();

// Drops a window from guest_bufs; its accounting goes when the GPU can no longer use it.
std::unordered_map<uint64_t, GuestWin>::iterator ReleaseWindow(std::unordered_map<uint64_t, GuestWin>::iterator it) {
    GuestWin* wptr = &it->second;
    ForgetGuestBufs(wptr);
    S.be->Evict(it->second.buf, OpenSeqMax()); // the open command buffer may still use it
    AliasWindowReleased(it->second, it->first);
    if (g_mem.on) g_mem.pending.push_back({it->first, (uint64_t)it->second.buf.length, OpenSeqMax()});
    return S.guest_bufs.erase(it);
}

// Removes the accounting of released windows whose command buffers have all completed.
void RetirePendingWindows() {
    if (g_mem.pending.empty()) return;
    const uint64_t done = CompletedSeq();
    while (!g_mem.pending.empty() && g_mem.pending.front().seq <= done) {
        const GpuMem::Pending& p = g_mem.pending.front();
        uint64_t first, n;
        KeySlotRange(p.key, kAcctWindow, &first, &n);
        ps4_gpumem_windows_remove(&g_mem.wins, first, n, p.length);
        g_mem.pending.pop_front();
    }
}

void DropRemappedWindows() {
    const uint64_t mb_t0 = ps4_hitch_now_ns();
    std::vector<std::pair<uint64_t, uint64_t>> ranges;
    {
        std::lock_guard<std::mutex> lk(g_remap_mutex);
        ranges.swap(g_remapped);
        g_remap_pending.store(false, std::memory_order_release);
    }
    for (auto it = S.guest_bufs.begin(); it != S.guest_bufs.end();) {
        uint64_t base, end;
        KeySpan(it->first, &base, &end);
        bool hit = false;
        for (auto& r : ranges)
            if (r.first < end && r.first + r.second > base) { hit = true; break; }
        if (hit) it = ReleaseWindow(it);
        else ++it;
    }
    if (!ranges.empty()) { // the new mapping may have no holes
        g_mem.refused.clear();
        g_mem.draw_unmappable.clear();
    }
    ForgetGuestBufs(nullptr);
    ps4_hitch_add_ns(PS4_HITCH_MTLBUF, ps4_hitch_now_ns() - mb_t0);
}

// Lazy residency and the budget (encoder thread, from Commit): releases windows not bound for
// policy.idle_ns, and while over budget every window not bound for policy.press_ns plus the
// transient staging caches (with a back-off once purging stops helping). A released buffer still
// referenced by a command buffer in flight lives (and stays wired) until that command buffer
// completes; the next use re-creates it.
// Drops the detile map and staging caches (SweepGuestWindows' purge); the open seq may still use them.
void EvictDetileCaches() {
    for (auto& [k, b] : S.detile_maps) S.be->Evict(b, OpenSeqMax());
    for (auto& [k, b] : S.detile_staging) S.be->Evict(b, OpenSeqMax());
    S.detile_maps.clear();
    S.detile_staging.clear();
}

void SweepGuestWindows() {
    g_mem.copies_open.clear(); // their upload chunks are recycled once this command buffer is done
    if (!g_mem.on) return;
    RetirePendingWindows();
    const bool over = g_mem.over.load(std::memory_order_acquire);
    const uint64_t now = g_mem.tick;
    // once a second; over budget at every commit until a sweep has run in this state
    static bool swept_over = false;
    if (now - g_mem.last_sweep < 1000000000ull && !(over && !swept_over)) return;
    g_mem.last_sweep = now;
    swept_over = over;
    if (g_mem.policy.idle_ns && now - g_mem.last_refused_clear >= g_mem.policy.idle_ns) {
        g_mem.refused.clear();
        g_mem.draw_unmappable.clear();
        g_mem.last_refused_clear = now;
    }
    uint64_t n_rel = 0, bytes = 0;
    for (auto it = S.guest_bufs.begin(); it != S.guest_bufs.end();) {
        if (ps4_gpumem_should_release(&g_mem.policy, now, it->second.last_use, over)) {
            bytes += it->second.buf.length;
            it = ReleaseWindow(it);
            n_rel++;
        } else {
            ++it;
        }
    }
    if (n_rel) {
        ForgetGuestBufs(nullptr);
        g_mem.released.fetch_add(n_rel, std::memory_order_relaxed);
        g_mem.released_bytes.fetch_add(bytes, std::memory_order_relaxed);
        RLog("gpumem-release", "[gnm-mem] released %llu guest window buffers (%llu MiB)%s", (unsigned long long)n_rel,
             (unsigned long long)(bytes >> 20), over ? " (over budget)" : " (idle)");
    }
    if (ps4_gpumem_purge_due(&g_mem.purge, over, g_mem.charged.load(std::memory_order_relaxed))) {
        // staging caches are re-created on demand (they leave the residency sets after the open seq)
        EvictDetileCaches();
        std::lock_guard<std::mutex> lk(S.arena.free_mu);
        for (id<MTLBuffer> b : S.arena.free_list) S.arena.on_drop(b); // free chunks: no work uses them
        S.arena.free_list.clear();
        for (id<MTLBuffer> b : S.arena.free_big) S.arena.on_drop(b);
        S.arena.free_big.clear();
        g_mem.purges.fetch_add(1, std::memory_order_relaxed);
        g_mem.tex_purge = true;
    } else if (over && g_mem.purge.futile == 10) {
        RLog("gpumem-futile", "[gnm-mem] purging does not lower the charged total (%llu MiB): the memory over "
                              "budget is the device's own (textures); purges paused",
             (unsigned long long)(g_mem.charged.load() >> 20));
    }
}

// Texture cache eviction (encoder thread, from Commit, after SweepGuestWindows): while the
// sampled textures exceed their budget, at most every 100 ms, least recently used first among
// those not used for texpol.keep_ns; when the over-budget sweep purged the transient caches (with
// its back-off), every sampled texture not used for texpol.press_ns. Only textures whose last
// command buffer has completed are evicted (TextureCache::EvictSampled).
// Renderer state keyed by a texture pointer must not outlive the texture: a new texture can get
// the same address. Every such map is erased here (keep this list complete when adding one).
// The renderer's own textures (depth companions, mip chains of render targets, depth textures
// made from memory, EQAA stand-ins): resident in the Texture set from creation (Metal 4) until
// replaced or forgotten, plus the open seq that may still use them. Encoder thread.
void OwnTextureMade(id<MTLTexture> t) {
    if (t && S.be) S.be->MakeResident(t, GnmResidencyClass::Texture);
}
void OwnTextureDropped(id<MTLTexture> t) {
    if (t && S.be) S.be->Evict(t, OpenSeqMax());
}

void ForgetTexture(void* key) {
    for (auto& [k, mc] : S.mip_chains)
        for (auto& v : mc.src_views)
            if (v && (__bridge void*)v.parentTexture == key) v = nil;
    if (auto dc = S.depth_comp.find(key); dc != S.depth_comp.end()) OwnTextureDropped(dc->second.tex);
    S.depth_comp.erase(key);
    S.depth_version.erase(key);
    S.depth_last_write.erase(key);
    S.depth_sample_order.erase(key);
    S.mip_target_views.erase(key);
    if (auto o = S.color_sample_order.find(key); o != S.color_sample_order.end()) {
        OwnTextureDropped(o->second.copy);
        S.color_sample_order.erase(o);
    }
    auto tw = S.eqaa_twin.find(key);
    if (tw != S.eqaa_twin.end()) {
        OwnTextureDropped(tw->second);
        S.eqaa_orig.erase((__bridge void*)tw->second);
        S.eqaa_twin.erase(tw);
    }
}

// Textures the cache dropped (superseded evictions, grown depth arrays): forget them, then let
// them go (command buffers that still use them keep them alive).
void ForgetRetiredTextures(TextureCache* tc) {
    std::vector<id<MTLTexture>> gone;
    tc->TakeRetired(&gone);
    for (id<MTLTexture> t : gone) ForgetTexture((__bridge void*)t);
}

void EvictTextures() {
    TextureCache* tc = S.tex;
    if (!tc) return;
    ForgetRetiredTextures(tc);
    const bool over = g_mem.over.load(std::memory_order_relaxed);
    const bool gpu_purge = g_mem.tex_purge || over;
    g_mem.tex_purge = false;
    const uint64_t now = g_mem.tick;
    // superseded GPU-owned surfaces: once a second (with the purge too), idle 10 s (2 s over budget)
    if (gpu_purge || now - g_mem.last_gpu_evict >= 1000000000ull) {
        g_mem.last_gpu_evict = now;
        const TextureCache::EvictResult gr =
            tc->EvictSuperseded(gpu_purge ? 2000000000ull : 10000000000ull, now, CompletedSeq());
        if (gr.count)
            RLog("tex-evict-gpu", "[gnm-mem] evicted %llu superseded GPU-owned surfaces (%llu MiB)",
                 (unsigned long long)gr.count, (unsigned long long)(gr.bytes >> 20));
        ForgetRetiredTextures(tc);
    }
    if (!gpu_purge && (now - g_mem.last_tex_evict < 100000000ull ||
                       !ps4_texcache_evict_due(&g_mem.texpol, tc->GetMemStats().sampled_bytes, 0)))
        return;
    g_mem.last_tex_evict = now;
    const TextureCache::EvictResult r = tc->EvictSampled(g_mem.texpol, gpu_purge, now, CompletedSeq());
    if (r.count)
        RLog("tex-evict", "[gnm-mem] evicted %llu sampled textures (%llu MiB)%s", (unsigned long long)r.count,
             (unsigned long long)(r.bytes >> 20), gpu_purge ? " (over the GPU budget)" : " (over the cache budget)");
}

// How a binding uses guest memory. A GPU-written binding must be the guest memory itself: a copy
// would drop its writes.
enum class GuestAccess { Read, Write };

// Read-only stand-in for a range no no-copy buffer may cover (one with unmapped or unreadable
// pages): a copy of its readable bytes in upload memory, holes as zero, made once per range and
// command buffer (guest writes after the first bind in that command buffer are not seen, as with
// any snapshot). 256 zero bytes follow it, since shader bounds round the size up to the V# end
// (debug bounds modes PS4_GNM_BOUNDS=raw/off can still read past that). The caller decides
// (ps4_gpumem_refused_copy) which ranges may be copied.
bool GuestCopy(uint64_t addr, uint64_t size, __strong id<MTLBuffer>* out, uint64_t* offset) {
    const uint64_t ck = addr ^ (size * 0x9E3779B97F4A7C15ull);
    auto cit = g_mem.copies_open.find(ck);
    if (cit != g_mem.copies_open.end() && cit->second.addr == addr && cit->second.size == size) {
        *out = cit->second.buf;
        *offset = cit->second.off;
        return true;
    }
    void* ptr = nullptr;
    size_t off = 0;
    id<MTLBuffer> b = nil;
    if (!S.arena.Alloc(S.dev, size + 256, 256, &b, &off, &ptr)) return false;
    memset(ptr, 0, size + 256);
    struct Ctx {
        uint8_t* dst;
        const uint8_t* src;
    } c = {(uint8_t*)ptr, S.ctx->mem_base + addr};
    ps4_gpumem_for_each_readable(c.src, size, [](void* p, uint64_t o, uint64_t n) {
        Ctx* x = (Ctx*)p;
        memcpy(x->dst + o, x->src + o, n);
    }, &c);
    g_mem.copies.fetch_add(1, std::memory_order_relaxed);
    g_mem.copy_bytes.fetch_add(size, std::memory_order_relaxed);
    g_mem.copies_open[ck] = {addr, size, b, off};
    *out = b;
    *offset = off;
    return true;
}

// A guest range whose window span got no no-copy buffer (adm: why). Reads of ranges with holes
// get a copy; GPU-written ranges and spans over policy.nocopy_max are not bound (false), as
// before the budget existed. allow_copy false (GuestPageWindow: only the window itself will do):
// nothing is copied and nothing logged here (the caller reports it).
bool RefusedGuestBuffer(uint64_t addr, uint64_t size, uint64_t base, uint64_t end, enum ps4_gpumem_admit adm,
                        GuestAccess access, __strong id<MTLBuffer>* out, uint64_t* offset, bool allow_copy) {
    const bool holes = adm == PS4_GPUMEM_REFUSE_HOLES;
    if (!allow_copy) return false;
    const bool copied =
        ps4_gpumem_refused_copy(adm, access == GuestAccess::Write, size) && GuestCopy(addr, size, out, offset);
    if (holes && access == GuestAccess::Write) g_mem.refused_written.fetch_add(1, std::memory_order_relaxed);
    RLog(!holes ? "guestbuf-big" : access == GuestAccess::Write ? "guestbuf-holes-written" : "guestbuf-holes",
         "[gnm-mem] no no-copy buffer over guest 0x%llx+0x%llx (for 0x%llx+0x%llx): %s; %s",
         (unsigned long long)base, (unsigned long long)(end - base), (unsigned long long)addr,
         (unsigned long long)size, holes ? "range has holes" : "larger than 2 GiB",
         copied ? "bound a read-only copy"
         : !holes ? "not bound"
         : access == GuestAccess::Write ? "not bound (GPU-written: a copy would drop the writes)"
                                        : "not bound (over 64 MiB)");
    return copied;
}

// Guest windows that alias (docs/gnm-ordering.md, "Aliasing guest windows"). Windows are keyed by base and
// window count, so a range crossing a 64 MiB boundary and a range inside one of its windows get two
// MTLBuffers over the same memory, and Metal 3 orders encoders by object only. Each window has an
// AliasState: the accesses through it that may still run, as the AccessFence of their encoder.
// - writes: the last writing encoder's fence and the hull of the bytes written while one is in
//   flight, and of the bytes read by the readers it replaced (Metal orders the encoders that write
//   through one window after every earlier access through it, so the last one's end follows them
//   all);
// - reads since the last write, one entry per encoder (reads are not ordered among themselves).
// Every window access a renderer job binds is listed (NoteWindowUse, one use per window per job,
// its byte range the hull of the job's ranges: a V#'s exact range, a page-table window's whole
// window). Before each command (the backend's BeforeCommand hook, FlushAliasOrders), for each use
// the open encoder has not ordered yet, it waits for the overlapping accesses through the other
// windows over those 64 MiB slots that may still run (a read waits for writes, a write for writes
// and reads: RAW, WAW and WAR), then records its own access with its fence. A job's uses stay
// listed until it ends (AliasJob): every command of a job (its uploads, detiles, the draw itself)
// orders them, which is conservative. The guest memory re-run queue's encoders (queue2, raw
// Metal encoders without the backend) are not ordered by this: the events between the queues
// order them against the main queue (GmCloseChain); their binds' uses go to the job's next
// backend command. Metal 3 only: Metal 4 orders every encoder after all earlier ones (the barrier
// at each encoder start), which keeps these dependencies (see Metal4Backend). Encoder thread.
struct AliasReader {
    uint64_t fence, seq, lo, hi;
};
struct AliasState {
    uint64_t w_fence = 0, w_seq = 0, w_lo = 0, w_hi = 0; // writes in flight (w_seq 0: none)
    std::deque<AliasReader> readers;                      // reads in flight since them, in seq order
    bool released = false;                                // the window was released (ReleaseWindow)
    uint64_t job = 0;                                     // uses[idx] is its use while job is the current one
    uint32_t idx = 0;
    uint64_t stamp = 0; // visited by the use being ordered (FlushAliasOrders)
    bool listed[2] = {}; // in AliasOrder::open[target]: accesses of that target's open command buffer
    void Prune(uint64_t done) {
        if (w_seq && w_seq <= done) w_seq = 0;
        while (!readers.empty() && readers.front().seq <= done) readers.pop_front();
    }
    bool Idle() const { return !w_seq && readers.empty(); }
};
struct AliasUse {
    AliasState* st; // alive for the job: its window's, or kept in its slots while the job uses it
    std::shared_ptr<AliasState> keep; // st, for the open command buffer's list (AliasOrder::open)
    uint64_t lo, hi;
    bool written;
    uint64_t serial; // the encoder that last ordered it (EncoderSerial << 1 | Upload), 0: none yet
};
struct AliasOrder {
    bool on = false; // Metal 3
    int depth = 0;   // AliasJob nesting
    uint64_t job = 1, stamp = 0;
    std::vector<AliasUse> uses;
    // per 64 MiB slot: the states of the windows over it, live or released with accesses in flight
    std::vector<std::vector<std::shared_ptr<AliasState>>> cover;
    std::vector<std::pair<std::shared_ptr<AliasState>, uint64_t>> released; // with their window base | windows << 48
    uint64_t waits = 0; // waits asked for (the backend counts those it encodes)
    // Asynchronous compute: the states with accesses recorded in each target's open command buffer
    // (seq kOpen[target] until its commit gives them the seq: StampAliasAccesses). The waits left out
    // because the access is on the other command queue: g_async_stats.alias_skipped (FlushAliasOrders).
    static constexpr uint64_t kOpen[2] = {UINT64_MAX, UINT64_MAX - 1};
    std::vector<std::shared_ptr<AliasState>> open[2];
};
AliasOrder g_alias;

// The accesses target tgt recorded in its open command buffer belong to `seq`, now committed.
void StampAliasAccesses(int tgt, uint64_t seq) {
    for (const std::shared_ptr<AliasState>& a : g_alias.open[tgt]) {
        if (a->w_seq == AliasOrder::kOpen[tgt]) a->w_seq = seq;
        for (AliasReader& r : a->readers)
            if (r.seq == AliasOrder::kOpen[tgt]) r.seq = seq;
        a->listed[tgt] = false;
    }
    g_alias.open[tgt].clear();
}

// A window was created: its state joins the slots it covers.
void AliasWindowCreated(GuestWin& w, uint64_t key) {
    if (!g_alias.on) return;
    w.alias = std::make_shared<AliasState>();
    uint64_t first, n;
    KeySlotRange(key, kWindow, &first, &n);
    if (g_alias.cover.size() < first + n) g_alias.cover.resize(first + n);
    for (uint64_t s = first; s < first + n; ++s) g_alias.cover[s].push_back(w.alias);
}

// Drops a released state from its slots once nothing through it may still run.
bool AliasDropIfIdle(const std::shared_ptr<AliasState>& a, uint64_t key, uint64_t done) {
    a->Prune(done);
    if (!a->Idle() || a->job == g_alias.job) return false;
    uint64_t first, n;
    KeySlotRange(key, kWindow, &first, &n);
    for (uint64_t s = first; s < first + n && s < g_alias.cover.size(); ++s) {
        auto& c = g_alias.cover[s];
        for (size_t i = 0; i < c.size(); ++i)
            if (c[i] == a) {
                c[i] = std::move(c.back());
                c.pop_back();
                break;
            }
    }
    return true;
}

uint64_t CompletedSeq();

// A window was released: its state stays in its slots while accesses through it may still run.
void AliasWindowReleased(GuestWin& w, uint64_t key) {
    if (!w.alias) return;
    w.alias->released = true;
    if (!AliasDropIfIdle(w.alias, key, CompletedSeq())) g_alias.released.push_back({w.alias, key});
    w.alias.reset();
}

// At each Commit: released states whose accesses completed leave their slots.
void AliasPruneReleased() {
    if (g_alias.released.empty()) return;
    const uint64_t done = CompletedSeq();
    size_t k = 0;
    for (size_t i = 0; i < g_alias.released.size(); ++i)
        if (!AliasDropIfIdle(g_alias.released[i].first, g_alias.released[i].second, done))
            g_alias.released[k++] = std::move(g_alias.released[i]);
    g_alias.released.resize(k);
}

void NoteWindowUse(GuestWin& w, uint64_t addr, uint64_t size, GuestAccess access) {
    if (!w.alias) return; // Metal 4 (g_alias.on), or a window made before
    AliasState& a = *w.alias;
    const bool written = access == GuestAccess::Write;
    if (a.job == g_alias.job && a.idx < g_alias.uses.size() && g_alias.uses[a.idx].st == &a) {
        AliasUse& u = g_alias.uses[a.idx];
        if (addr < u.lo || addr + size > u.hi || (written && !u.written)) {
            u.lo = std::min(u.lo, addr);
            u.hi = std::max(u.hi, addr + size);
            u.written |= written;
            u.serial = 0; // more than the encoder that ordered it knows of
        }
        return;
    }
    a.job = g_alias.job;
    a.idx = (uint32_t)g_alias.uses.size();
    g_alias.uses.push_back({&a, w.alias, addr, addr + size, written, 0});
}

// Asynchronous compute: the accesses of each target are recorded with their command buffer's seq
// (given at its commit). An access recorded by the other command queue is not waited for: a fence
// orders one queue only, and GCN orders accesses of two GNM queues only where the guest waits for
// the other queue, which JoinQueues orders (and the two targets of one compute ring are ordered by
// the events between them, ComputeOnMain / AsyncAfterMainCompute); counted (cross_skipped).
void FlushAliasOrders(void*) {
    if (g_alias.uses.empty()) return;
    // serials are unique across targets; the Upload bit as before
    const uint64_t serial = S.be->EncoderSerial() << 1 | (S.be->Target() == GnmCmdTarget::Upload);
    const uint64_t done = CompletedSeq();
    const int tgt = S.be->Target() == GnmCmdTarget::AsyncCompute ? kTgtAsync : kTgtMain; // Upload: Main's seq
    const uint64_t seq = AliasOrder::kOpen[tgt];
    const auto wait = [](uint64_t f) {
        if (S.be->AccessFenceOtherQueue(f)) {
            g_async_stats.alias_skipped.fetch_add(1, std::memory_order_relaxed);
            return;
        }
        S.be->WaitAccessFence(f);
        g_alias.waits++;
    };
    uint64_t fence = 0;
    for (AliasUse& u : g_alias.uses) {
        if (u.serial == serial) continue; // this encoder ordered it already
        u.serial = serial;
        AliasState& a = *u.st;
        a.stamp = ++g_alias.stamp;
        for (uint64_t s = u.lo / kWindow; s <= (u.hi - 1) / kWindow && s < g_alias.cover.size(); ++s) {
            for (const std::shared_ptr<AliasState>& xp : g_alias.cover[s]) {
                AliasState& x = *xp;
                if (x.stamp == a.stamp) continue; // this window, or one seen in an earlier slot
                x.stamp = a.stamp;
                x.Prune(done);
                if (x.w_seq && x.w_lo < u.hi && u.lo < x.w_hi) wait(x.w_fence);
                if (u.written)
                    for (const AliasReader& r : x.readers)
                        if (r.lo < u.hi && u.lo < r.hi) wait(r.fence);
            }
        }
        if (!fence) fence = S.be->AccessFence();
        a.Prune(done);
        if (!a.listed[tgt]) {
            a.listed[tgt] = true;
            g_alias.open[tgt].push_back(u.keep);
        }
        if (u.written) {
            uint64_t lo = a.w_seq ? std::min(a.w_lo, u.lo) : u.lo, hi = a.w_seq ? std::max(a.w_hi, u.hi) : u.hi;
            // the readers still in flight end before this write does (Metal orders it after them: the
            // same window), so its fence covers them: their bytes join the hull, and a later write
            // through another window over them waits for it
            // (written uses are never on the Upload target)
            for (const AliasReader& r : a.readers) lo = std::min(lo, r.lo), hi = std::max(hi, r.hi);
            a.w_lo = lo;
            a.w_hi = hi;
            a.w_fence = fence;
            a.w_seq = seq;
            a.readers.clear();
        } else if (!a.readers.empty() && a.readers.back().fence == fence) {
            a.readers.back().lo = std::min(a.readers.back().lo, u.lo);
            a.readers.back().hi = std::max(a.readers.back().hi, u.hi);
        } else {
            a.readers.push_back({fence, seq, u.lo, u.hi});
        }
    }
}

// A renderer job (a draw, a dispatch, a DMA): its window uses are ordered by all its commands.
struct AliasJob {
    AliasJob() { g_alias.depth++; }
    ~AliasJob() {
        if (--g_alias.depth == 0) {
            g_alias.uses.clear();
            g_alias.job++;
        }
    }
    AliasJob(const AliasJob&) = delete;
    AliasJob& operator=(const AliasJob&) = delete;
};

// `out` is a strong pointer: an (implicitly autoreleasing) plain one would retain and autorelease
// the buffer on every call. `access`: whether the GPU writes the range (a written range is only
// ever bound in place). allow_copy false: a span refused a no-copy buffer gets no read-only copy
// either (false).
bool GuestBuffer(uint64_t addr, uint64_t size, GuestAccess access, __strong id<MTLBuffer>* out, uint64_t* offset,
                 bool allow_copy = true) {
    GuestContext* ctx = S.ctx;
    if (g_remap_pending.load(std::memory_order_acquire)) DropRemappedWindows();
    if (!ctx) return false;
    uint64_t base64, end64, nwin64;
    if (!ps4_gnm_guest_window_range(addr, size, ctx->mem_size, &base64, &end64, &nwin64)) return false;

    if (allow_copy) {
        for (int i = 0; i < 4; ++i) {
            const GuestBufMru& m = g_guest_buf_mru[i];
            if (m.win && addr >= m.base && addr <= m.end && size <= m.end - addr) {
                m.win->last_use = g_mem.tick;
                *out = m.win->buf;
                *offset = addr - m.base;
                NoteWindowUse(*m.win, addr, size, access);
                return true;
            }
        }
        const GuestBufMru& m = GuestBufSlot(addr);
        if (m.win && addr >= m.base && addr <= m.end && size <= m.end - addr) {
            m.win->last_use = g_mem.tick;
            *out = m.win->buf;
            *offset = addr - m.base;
            NoteWindowUse(*m.win, addr, size, access);
            return true;
        }
    } else {
        for (int i = 0; i < 4; ++i) {
            const GuestBufMru& m = g_guest_buf_mru[i];
            if (m.win && m.base == base64 && m.end == end64) {
                m.win->last_use = g_mem.tick;
                *out = m.win->buf;
                *offset = addr - base64;
                NoteWindowUse(*m.win, addr, size, access);
                return true;
            }
        }
    }

    uint64_t base = base64, end = end64;
    auto it = S.guest_bufs.end();
    if (allow_copy) {
        if (nwin64 == 1) it = S.guest_bufs.find(PackGuestWinKey(base64, end64));
        if (it == S.guest_bufs.end()) {
            const uint64_t mem_end = ctx->mem_size & ~16383ull;
            if ((addr & ~(kSubWindow - 1)) == ((addr + size - 1) & ~(kSubWindow - 1))) {
                const uint64_t aligned = addr & ~(kSubWindow - 1);
                base = std::max<uint64_t>(aligned, PS4_GNM_WINDOW0_BASE);
                end = std::min<uint64_t>(aligned + kSubWindow, mem_end);
            } else if (size <= (32ull << 20)) {
                const uint64_t aligned = addr & ~(kCrossWindowAlign - 1);
                base = std::max<uint64_t>(aligned, PS4_GNM_WINDOW0_BASE);
                end = std::min<uint64_t>((addr + size + kCrossWindowAlign - 1) & ~(kCrossWindowAlign - 1), mem_end);
            }
            if (end <= addr || end - addr < size) {
                base = base64;
                end = end64;
            }
            // PS4_GNM_WINDOW_TRIM=1: not over guest addresses with nothing mapped (ps4_gnm_guest_window_trim)
            static const bool trim = [] {
                const char* v = getenv("PS4_GNM_WINDOW_TRIM");
                return v && strcmp(v, "1") == 0;
            }();
            if (trim) {
                const UnmappedRanges& u = GuestUnmappedRanges(ctx);
                ps4_gnm_guest_window_trim(addr, size, reinterpret_cast<const uint64_t(*)[2]>(u.r.data()), u.r.size(),
                                          &base, &end);
            }
        }
    }
    uint64_t key = PackGuestWinKey(base, end);
    if (it == S.guest_bufs.end()) it = S.guest_bufs.find(key);
    // A shared window with holes is refused; the range's own pages may all be mapped (a guest that
    // maps 64 KiB pieces into reserved address space): then the tightest window over them is tried
    // once (ps4_gnm_guest_tight_range). allow_copy false (GuestPageWindow) asks for this window only.
    for (bool tight_tried = false; it == S.guest_bufs.end();) {
        auto rit = g_mem.refused.find(key);
        const uint64_t mb_t0 = ps4_hitch_now_ns();
        enum ps4_gpumem_admit adm;
        if (rit != g_mem.refused.end()) {
            adm = (enum ps4_gpumem_admit)rit->second;
        } else {
            // size first: a too large span is refused without walking its VM regions
            adm = ps4_gpumem_admit_nocopy(&g_mem.policy, end - base, 0);
            if (adm != PS4_GPUMEM_REFUSE_TOO_LARGE)
                adm = ps4_gpumem_admit_nocopy(&g_mem.policy, end - base,
                                              ps4_gpumem_range_has_holes(ctx->mem_base + base, end - base));
            if (adm == PS4_GPUMEM_REFUSE_TOO_LARGE || adm == PS4_GPUMEM_REFUSE_HOLES) {
                ps4_hitch_add_ns(PS4_HITCH_MTLBUF, ps4_hitch_now_ns() - mb_t0);
                (adm == PS4_GPUMEM_REFUSE_TOO_LARGE ? g_mem.refused_large : g_mem.refused_holes)
                    .fetch_add(1, std::memory_order_relaxed);
                g_mem.refused[key] = (uint8_t)adm;
            }
        }
        if (adm == PS4_GPUMEM_REFUSE_TOO_LARGE || adm == PS4_GPUMEM_REFUSE_HOLES) {
            uint64_t tb, te;
            if (adm == PS4_GPUMEM_REFUSE_HOLES && allow_copy && !tight_tried &&
                ps4_gnm_guest_tight_range(addr, size, ctx->mem_size, base, end, &tb, &te)) {
                tight_tried = true;
                RLog("guestbuf-tight", "[gnm-mem] guest window 0x%llx+0x%llx has holes: trying the range's own pages "
                                       "0x%llx+0x%llx (for 0x%llx+0x%llx)",
                     (unsigned long long)base, (unsigned long long)(end - base), (unsigned long long)tb,
                     (unsigned long long)(te - tb), (unsigned long long)addr, (unsigned long long)size);
                base = tb;
                end = te;
                key = PackGuestWinKey(base, end);
                it = S.guest_bufs.find(key);
                continue;
            }
            return RefusedGuestBuffer(addr, size, base, end, adm, access, out, offset, allow_copy);
        }
        if (adm == PS4_GPUMEM_ADMIT_LARGE) {
            g_mem.large.fetch_add(1, std::memory_order_relaxed);
            RLog("guestbuf-large", "[gnm-mem] no-copy buffer over guest 0x%llx+0x%llx is larger than 1 GiB: it pins "
                                   "(and wires) all of it while bound",
                 (unsigned long long)base, (unsigned long long)(end - base));
        }
        id<MTLBuffer> b = [S.dev newBufferWithBytesNoCopy:ctx->mem_base + base
                                                   length:end - base
                                                  options:MTLResourceStorageModeShared
                                              deallocator:nil];
        ps4_hitch_add_ns(PS4_HITCH_MTLBUF, ps4_hitch_now_ns() - mb_t0);
        if (!b) {
            RLog("guestbuf", "newBufferWithBytesNoCopy failed for 0x%llx+0x%llx",
                 (unsigned long long)base, (unsigned long long)(end - base));
            return false;
        }
        it = S.guest_bufs.emplace(key, GuestWin{b, 0, nullptr}).first;
        AliasWindowCreated(it->second, key);
        S.be->MakeResident(b, GnmResidencyClass::Guest); // until ReleaseWindow
        if (g_mem.on) {
            uint64_t first, nw;
            KeySlotRange(key, kAcctWindow, &first, &nw);
            ps4_gpumem_windows_add(&g_mem.wins, first, nw, end - base);
        }
    }
    it->second.last_use = g_mem.tick;
    bool in_mru = false;
    for (int i = 0; i < 4; ++i) {
        if (g_guest_buf_mru[i].win == &it->second) {
            in_mru = true;
            break;
        }
    }
    if (!in_mru) g_guest_buf_mru[g_guest_buf_mru_next++ & 3] = GuestBufMru{base, end, &it->second};
    GuestBufSlot(addr) = GuestBufMru{base, end, &it->second};
    *out = it->second.buf;
    *offset = addr - base;
    NoteWindowUse(it->second, addr, size, access);
    return true;
}

bool ShouldTrace();
void BuildFlat(const struct Shader* s, const uint32_t ud[16], std::vector<uint32_t>* flat,
               std::vector<std::array<uint64_t, 2>>* reads);
id<MTLTexture> DepthCompanion(id<MTLTexture> dt, bool encode);
bool HasStencil(MTLPixelFormat f);
id<MTLTexture> DepthFromMemory(const ImageDesc& img, bool encode);
// Occlusion queries (ZpassDone): the visibility buffer for a pass about to begin (nil: not a game
// pass, or no ZPASS_DONE seen yet), the pass begun, and the visibility mode before each game draw
// (DB_COUNT_CONTROL, the draw's context register 0xA001).
id<MTLBuffer> OcclPassBuffer(bool game_draw);
void OcclPassBegun();
void OcclBeforeDraw(uint32_t count_control);
// The GPU depth surface a T# at `address` reads: the last written one with the T#'s sample count
// (a 1x surface and its 2x checkerboard twin share the memory), else the last written one.
id<MTLTexture> DepthTargetFor(uint64_t address, const ImageDesc& img);
id<MTLTexture> DepthTargetAsColor(const ImageDesc& img);
id<MTLTexture> MipChainFor(ImageDesc& img, bool encode);
// A multisampled color target with the samples in the guest's order (the copy of one whose passes had
// a PassKey::sample_order); others unchanged.
id<MTLTexture> SampleOrderCopy(id<MTLTexture> t, bool encode);
id<MTLTexture> EqaaTwin(id<MTLTexture> t, uint32_t samples);
void EqaaCopy(id<MTLTexture> src, id<MTLTexture> dst, uint32_t sample_order);
// The color target at `address` for a level of `w` x `h`: the last written one of that size, else
// the last written one.
id<MTLTexture> ColorTargetFor(uint64_t address, uint32_t w, uint32_t h);
// The Depth32Float_Stencil8 depth target whose stencil plane `img` (an 8-bit image at the stencil
// address of a known depth surface, stencil_to_z) reads; nil if none.
id<MTLTexture> StencilPlaneDepth(const ImageDesc& img);
uint32_t MipChainSources(const ImageDesc& img, id<MTLTexture> base, __strong id<MTLTexture> (&srcs)[kMaxMips],
                         uint64_t* addrs = nullptr);
void ComputeEncoder();
id<MTLTexture> SampledTexture(const ImageDesc& img);

// The draw or dispatch being bound stores exactly guest [addr, addr + size) as a buffer (a written
// V# with a known size): GPU-owned color surfaces such stores cover completely are refreshed from
// guest memory before their next GPU use (TextureCache::NoteBufferWrite). Recorded here and handed
// to the cache only once the work is encoded (FlushBufferStores): a bind that fails later, a draw
// whose pixel shader does not bind, a guest memory probe pass or a skipped dispatch write nothing.
// Stores through V#s a guest memory dispatch loads at run time are only known as the 1 MiB pages
// they touch (GCN_GUEST_WRITTEN), not as exact ranges: they never mark a surface.
void NoteBufferStore(uint64_t addr, uint64_t size) {
    if (size) S.buffer_stores.emplace_back(addr, size);
}

void FlushBufferStores() {
    if (S.tex) {
        const size_t marked = S.async.in_scope ? S.tex->GuestNewerCount() : 0;
        for (const auto& [a, n] : S.buffer_stores) S.tex->NoteBufferWrite(a, n, S.write_epoch);
        // GPU surfaces marked guest newer by AsyncCompute work: their refresh (RefreshGuestNewer, on
        // Main) waits for it
        if (S.async.in_scope && S.tex->GuestNewerCount() > marked) S.async.marked_surfaces = true;
    }
    S.buffer_stores.clear();
}

bool EncodeGpuUploadAt(uint64_t address, const SurfaceDesc& sd, const TextureCache::GpuUpload& up,
                       bool upload_target);

// Before a GPU use of the color surface at `address` (texture `tex`, or nil: any surface there):
// a surface marked guest newer gets guest memory copied into its texture on the GPU, behind the
// writing work and before the use is encoded. Must run while no encoder of the use is open.
// write_site: the use writes the surface (render-target or storage bind, fast clear, resolve or
// copy destination); a copy that cannot be encoded then drops the mark (FinishGuestNewer).
void RefreshGuestNewer(uint64_t address, id<MTLTexture> tex, bool write_site) {
    GmApplyInvalidations(); // marks from fast guest memory dispatches that ran (GmQueueStores)
    // a GPU write encoded while stores of unfinished fast dispatches may still come in: those were
    // encoded before it, run before it on the GPU, and must not mark the surface once they are known
    if (write_site && S.store_tickets && S.tex) S.tex->NoteWriteSite(address, tex, ++S.write_site_seq);
    if (!S.tex || !S.tex->GuestNewerCount()) return;
    // surfaces marked by AsyncCompute work: its writes land in guest memory before the copy reads it
    // (the copy runs on Main, which Metal does not order after the other queue)
    if (S.async.marked_surfaces && !S.async.in_scope) {
        JoinMainAfterAsync(); // the copy below is encoded into the main command buffer, behind the wait
        S.async.marked_surfaces = false;
    }
    TextureCache::GpuUpload up;
    // tex nil: every marked surface at the address (several surfaces can share it)
    while (S.tex->TakeGuestNewer(address, tex, &up)) {
        const bool ok = EncodeGpuUploadAt(address, up.surf, up, false);
        S.tex->FinishGuestNewer(address, up.tex, ok, write_site);
        if (!ok) {
            RLog("guest-newer", "GPU target 0x%llx (%ux%u) written by buffer stores: the copy from guest memory could "
                 "not be encoded; %s", (unsigned long long)address, up.width, up.height,
                 write_site ? "the GPU write that follows supersedes it (unmarked)" : "it stays marked");
            if (!write_site) return; // the surface is still marked: TakeGuestNewer would hand it out again
        }
        if (tex) return;
    }
}

void MarkEncodedPages(uint64_t addr, uint64_t size);

// known: the CP knows the result (State::fill_writes)
void NoteGpuWrite(uint64_t addr, uint64_t size, bool known = false) {
    if (!size) return;
    MarkEncodedPages(addr, size);
    // the same range written again by this command buffer: only its latest write matters (the
    // hazard check and the texture invalidation both take the latest epoch of a range)
    uint32_t& slot = S.gpu_written_slot[((addr >> 8) ^ size) & 63];
    const int target = S.be->Target() == GnmCmdTarget::AsyncCompute ? kTgtAsync : kTgtMain;
    S.pending_writes.Note(addr, size, S.write_epoch + 1, target);
    (known ? S.fill_writes : S.table_writes)[target].Note(addr, size, S.write_epoch + 1);
    if (g_fill_check && !S.check_write) S.other_writes[target].Note(addr, size, S.write_epoch + 1);
    if (slot < S.gpu_written.size() && S.gpu_written[slot].addr == addr && S.gpu_written[slot].size == size) {
        S.gpu_written[slot].epoch = ++S.write_epoch;
        return;
    }
    slot = (uint32_t)S.gpu_written.size();
    S.gpu_written.push_back({addr, size, ++S.write_epoch});
}

uint64_t CompletedSeq() {
    std::lock_guard<std::mutex> lk(S.fence_mu);
    return S.completed_seq;
}

// True if GPU work that has not completed yet writes guest memory in [addr, addr + size).
void PruneCompletedWrites() {
    if (S.inflight_written.empty()) return;
    const uint64_t done = CompletedSeq();
    while (!S.inflight_written.empty() && S.inflight_written.front().first <= done) S.inflight_written.pop_front();
    S.pending_writes.Prune(done);
}

// ---- What GPU work was pending when the CP copied a draw's or dispatch's T# tables ----
// The CP copies the tables (the flattened user data) when it prepares the draw; the hazard check
// (ResolveFlatHazards) runs when the encoder encodes it, which can be much later: with the
// encoder thread the CP runs ahead, and in a captured frame every pass starts its encoding with
// the GPU drained. So the check judges a write by whether it had completed when the CP read the
// tables: a draw or dispatch takes completed_seq first (TableReadBegin), and every write of a
// command buffer committed after that (or still being recorded) counts, completed since or not.
// S.table_writes keeps those writes until no draw or dispatch that may need them is left: while
// some are open, back to the snapshot of the last one encoded (later ones took theirs later: CP
// calls are serialized and encoded in order). Ordering: the CP counts itself open, then reads
// completed_pub; PruneTableWrites reads completed_pub, then the open count. If it sees none open,
// a CP that opens later reads a completed_pub at least as new as the one it pruned to.
std::atomic<uint64_t> g_table_reads_open{0};

uint64_t TableReadBegin() {
    g_table_reads_open.fetch_add(1);
    return S.completed_pub.load();
}
// CP thread: the draw or dispatch is not handed to the encoder after all.
struct TableReadCp {
    bool armed = true;
    ~TableReadCp() {
        if (armed) g_table_reads_open.fetch_sub(1);
    }
};
// Encoder thread, for the draw or dispatch being encoded: on every return path.
struct TableReadEncoded {
    uint64_t snap;
    explicit TableReadEncoded(uint64_t s) : snap(s) {}
    ~TableReadEncoded() {
        if (snap > S.table_floor) S.table_floor = snap;
        g_table_reads_open.fetch_sub(1);
    }
};

void PruneTableWrites() {
    if (S.table_writes[kTgtMain].Empty() && S.table_writes[kTgtAsync].Empty()) return;
    uint64_t floor = S.completed_pub.load();
    if (g_table_reads_open.load() != 0) floor = std::min(floor, S.table_floor);
    for (auto& writes : S.table_writes) writes.Prune(floor);
    if (g_fill_check)
        for (auto& writes : S.other_writes) writes.Prune(floor);
}

// A write to [addr, addr + size) the CP could not have seen when it took `snap`: one recorded
// in the open command buffer, or of a command buffer committed after `snap` completed. *hit:
// one of them; *pending_seq: the newest command buffer among them (UINT64_MAX: the open one).
bool OverlapsWriteAfter(uint64_t addr, uint64_t size, uint64_t snap, GpuWrite* hit, uint64_t* pending_seq) {
    bool any = false;
    for (const auto& writes : S.table_writes) {
        GnmPendingWrites::Range r;
        uint64_t seq;
        if (!writes.OverlapsAfter(addr, size, snap, &r, &seq)) continue;
        if (!any) *hit = GpuWrite{r.addr, r.size, r.epoch};
        any = true;
        *pending_seq = std::max(*pending_seq, seq);
    }
    return any;
}

// `hit` (optional) receives an overlapping write with the latest epoch among the overlaps.
// (The writes of gpu_written and inflight_written, by range: S.pending_writes.)
bool OverlapsPendingWrite(uint64_t addr, uint64_t size, GpuWrite* hit = nullptr) {
    GnmPendingWrites::Range r;
    if (!S.pending_writes.Overlaps(addr, size, hit ? &r : nullptr)) return false;
    if (hit) *hit = GpuWrite{r.addr, r.size, r.epoch};
    return true;
}

// =====================================================================================
// Command buffer management
// =====================================================================================
void ResolveEqaaPass();

void EndEncoders() {
    if (g_gms.chain_open && !g_gms.chain_closing) {
        GmCloseChain(); // ends the encoders itself
        return;
    }
    const GnmEncoder open = S.be->OpenEncoder();
    if (open != GnmEncoder::None) S.be->EndEncoder();
    S.copy_writes.clear();
    if (open == GnmEncoder::Render) ResolveEqaaPass();
    S.pass = PassKey{};
    for (auto& t : S.pass_hold) t = nil;
}

std::atomic<bool> g_cmd_open{false}; // S.be->CmdOpen(Main), readable from the CP thread
std::atomic<bool> g_async_open{false}; // S.be->CmdOpen(AsyncCompute), readable from the CP thread
// S.be->CmdOpen(GnmCmdTarget::Main) without a virtual call, for the per-dispatch and per-fence
// paths of the encoder thread (which writes g_cmd_open itself).
inline bool MainCmdOpen() { return g_cmd_open.load(std::memory_order_relaxed); }
// PS4_GNM_LABEL_TRACE's records of each seq (AfterGpuLabel)
void LabelSeqOpened(int tgt, uint64_t gen);
void LabelSeqCommitted(int tgt, uint64_t gen);
void LabelSeqDone(int tgt, uint64_t gen, double gpu_start, double gpu_end);

// PS4_GNM_ENCODER_STATUS=1 (debug): command buffers report per-encoder execution status, and
// every encoder is labelled with the index of its first work record, so a failed command buffer
// names the encoder that faulted (see LogEncoderStatus). Costs GPU time; off by default. Metal 3
// only: Metal 4 command buffers have no per-encoder status (Init warns and leaves it off).
bool EncoderStatusEnabled() {
    return g_encoder_status;
}

NSString* WorkLabel(const char* kind) {
    const uint64_t first = S.cmd_log ? S.cmd_log->count : 0;
    return [NSString stringWithFormat:@"%s from work[%llu]", kind, (unsigned long long)first];
}

void LogEncoderStatus(NSError* error) {
    NSArray* infos = error.userInfo[MTLCommandBufferEncoderInfoErrorKey];
    for (id<MTLCommandBufferEncoderInfo> info in infos) {
        const MTLCommandEncoderErrorState st = info.errorState;
        if (st != MTLCommandEncoderErrorStateFaulted && st != MTLCommandEncoderErrorStateAffected) continue;
        fprintf(stderr, "[gnm-draw]   encoder '%s': %s\n", (info.label ?: @"unlabelled").UTF8String,
                st == MTLCommandEncoderErrorStateFaulted ? "FAULTED" : "affected");
    }
}

// The Metal 3 queue holds at most kMaxCommandBuffers command buffers that have not completed; creating
// one more blocks until one completes. While a missed guest memory dispatch holds the GPU at its
// 2t, none completes until it was re-run: so while committed tickets are not final, the encoder
// never blocks there but waits here, with its state free for the re-run (encq::Unlocked) and
// re-running missed dispatches itself too. (Upload command buffers, at most one per main one, are
// within the margin.) Without such tickets nothing needs the CPU, and the queue's own limit
// applies as before (TLOU measured: a throttle at all times cost 8 % fps, the encoder waiting
// here with GPU work to spare). No command buffer completing within the GPU timeout: the GPU is
// given up on (GmGiveUp).
constexpr uint64_t kMaxCommandBuffers = kGnmMaxCommandBuffers;
constexpr uint64_t kThrottleAt = kMaxCommandBuffers / 2 - 4;
void ThrottleCommandBuffers() {
    const auto completed = [] {
        std::lock_guard<std::mutex> lk(S.fence_mu);
        return S.completed_seq;
    };
    const auto outstanding = [] {
        std::lock_guard<std::mutex> lk(S.fence_mu);
        return S.committed_seq - std::min(S.completed_seq, S.committed_seq);
    };
    const auto pending = [] { return g_gms.committed && GmResolved() < g_gms.committed; };
    if (outstanding() < kThrottleAt || !pending()) return;
    const auto timeout = std::chrono::duration<double, std::milli>(S.gpu_timeout_ms);
    uint64_t seen = completed();
    auto deadline = std::chrono::steady_clock::now() + timeout;
    while (!S.hung && outstanding() >= kThrottleAt && pending()) {
        GmService();
        {
            encq::Unlocked free_state;
            std::unique_lock<std::mutex> lk(g_gms.mu);
            g_gms.cv.wait_until(lk, deadline, [&] {
                return g_gms.miss.load(std::memory_order_relaxed) || outstanding() < kThrottleAt || !pending() || S.hung;
            });
        }
        if (completed() != seen) {
            seen = completed();
            deadline = std::chrono::steady_clock::now() + timeout;
        } else if (std::chrono::steady_clock::now() >= deadline && outstanding() >= kThrottleAt && pending()) {
            char why[128];
            snprintf(why, sizeof(why), "no command buffer of %llu outstanding completed in %.0f ms",
                     (unsigned long long)outstanding(), S.gpu_timeout_ms);
            GmGiveUp(why);
            GmLogState();
            GmReleaseAll();
        }
    }
}

// A new command buffer starts after the result of every guest memory dispatch committed so far
// is final: the current target's stream waits for 2 * committed. (A ticket encoded into the open
// main command buffer is waited for there, right after it: a wait here for a ticket of a command
// buffer committed later would never end.)
// Work that belongs to the main command buffer (the guest memory chain's events, a new main
// command buffer's ticket wait, the GPU stall test hook) is sent to the current target: it must be
// Main there. Only UploadTargetScope switches, and nothing inside one reaches these; one that
// did would put the event into the upload command buffer, so it stops here instead.
void RequireMainTarget(const char* where) {
    if (S.be->Target() == GnmCmdTarget::Main) return;
    fprintf(stderr, "[gnm-draw] FATAL: %s with the upload command buffer as the current target\n", where);
    abort();
}

void GmWaitForCommitted() {
    if (!g_gms.committed || GmResolved() >= g_gms.committed) return;
    S.be->QueueWait(g_gms.ev, 2 * g_gms.committed);
}

// The GPU made no progress within S.gpu_timeout_ms (WaitAll, EnsureCmd): rendering stops, fences
// keep being signalled. `what` names what did not complete; `hung`: the work log of the stuck
// command buffer, printed in full.
void GiveUpGpu(const char* what, const WorkLog* hung = nullptr) {
    fprintf(stderr, "[gnm-draw] GPU watchdog: %s did not complete in %.0f ms; disabling GPU rendering (fences keep "
                    "being signaled)\n", what, S.gpu_timeout_ms);
    S.hung = true;
    // frames held for the display wait on conversions that may never complete: their
    // flips complete now, so CompleteFlip does not queue every later flip behind them
    ps4_metal_screen_release_held();
    GmLogState();
    if (hung) hung->Print("hung work", WorkLog::kAll);
    GmReleaseAll();
}

// Wall time of a blocking call on the encoder thread, for the perf line's encoder split.
struct EncWaitTimer {
    std::atomic<uint64_t>& to;
    const uint64_t t0 = encq::t_worker ? clock_gettime_nsec_np(CLOCK_UPTIME_RAW) : 0;
    explicit EncWaitTimer(std::atomic<uint64_t>& a) : to(a) {}
    ~EncWaitTimer() {
        if (t0) to.fetch_add(clock_gettime_nsec_np(CLOCK_UPTIME_RAW) - t0, std::memory_order_relaxed);
    }
};

void EnsureCmd() {
    if (MainCmdOpen()) return;
    {
        EncWaitTimer w(encq::throttle_ns);
        ThrottleCommandBuffers();
    }
    // The backend's own limit on command buffers in flight (kMaxCommandBuffers): a GPU that
    // completes none of them within the GPU timeout is given up on, instead of blocking forever.
    if (!S.hung) {
        uint64_t committed;
        {
            std::lock_guard<std::mutex> lk(S.fence_mu);
            committed = S.committed_seq;
        }
        bool room;
        {
            EncWaitTimer w(encq::room_ns);
            room = S.be->WaitForRoom(committed, kMaxCommandBuffers, S.gpu_timeout_ms);
        }
        if (!room) {
            char what[96];
            snprintf(what, sizeof(what), "the oldest of %llu outstanding command buffers",
                     (unsigned long long)kMaxCommandBuffers);
            GiveUpGpu(what);
        }
    }
    S.cmd_index = S.n_cmdbufs++;
    {
        EncWaitTimer w(encq::begin_ns);
        S.be->BeginCmd(GnmCmdTarget::Main, [NSString stringWithFormat:@"gnm-%llu", (unsigned long long)S.cmd_index],
                       EncoderStatusEnabled());
    }
    g_cmd_open.store(true, std::memory_order_release);
    LabelSeqOpened(kTgtMain, S.committed_gen[kTgtMain] + 1);
    S.cmd_log = std::make_shared<WorkLog>();
    // the wait goes into the new main command buffer: Main must be the current target here
    RequireMainTarget("EnsureCmd");
    GmWaitForCommitted();
}

void LogWork(const WorkRec& r) {
    if (S.cmd_log) S.cmd_log->Add(r);
}
// PS4_GNM_PASS_CENSUS=<present> (debug): that present's passes, helper work and command buffers are
// logged now (CensusPass, LogWork, CommitDoneFn).
static std::atomic<bool> g_pass_census{false};
void LogWork(const char* what) {
    if (g_pass_census.load(std::memory_order_relaxed)) fprintf(stderr, "[gnm-pass] helper: %s\n", what);
    WorkRec r;
    r.what = what;
    LogWork(r);
}

// fence_mu held: a fence action's needs are met.
bool FenceReady(const State::Fence& f) {
    return f.need[kTgtMain] <= S.completed_gen[kTgtMain] && f.need[kTgtAsync] <= S.completed_gen[kTgtAsync];
}

// Completion of the seq `seq`, generation `gen` of target `tgt` (fence_mu held).
void NoteSeqDoneLocked(uint64_t seq, int tgt, uint64_t gen) {
    S.completed_gen[tgt] = std::max(S.completed_gen[tgt], gen);
    if (seq <= S.completed_seq) return;
    if (seq != S.completed_seq + 1) {
        S.completed_ahead.insert(std::upper_bound(S.completed_ahead.begin(), S.completed_ahead.end(), seq), seq);
        return;
    }
    S.completed_seq = seq;
    size_t n = 0;
    while (n < S.completed_ahead.size() && S.completed_ahead[n] == S.completed_seq + 1) S.completed_seq = S.completed_ahead[n++];
    S.completed_ahead.erase(S.completed_ahead.begin(), S.completed_ahead.begin() + n);
    S.completed_pub.store(S.completed_seq);
}

// Everything committed has completed (WaitAll; a hung GPU: fences keep being signalled).
void NoteAllDone() {
    std::lock_guard<std::mutex> lk(S.fence_mu);
    S.completed_seq = std::max(S.completed_seq, S.committed_seq);
    S.completed_ahead.clear();
    for (int t = 0; t < 2; ++t) S.completed_gen[t] = std::max(S.completed_gen[t], S.committed_gen[t]);
    S.completed_pub.store(S.completed_seq);
}

// Runs the queued fence actions whose needs are met: of the ready heads of the GNM queues, the one
// issued first, until none is ready (so actions of one queue run in their order, and with every
// action on Main they run in issue order).
void RunFences() {
    std::lock_guard<std::recursive_mutex> run(S.fence_run_mu);
    for (;;) {
        std::function<void()> fn;
        {
            std::lock_guard<std::mutex> lk(S.fence_mu);
            int pick = -1;
            for (int q = 0; q < 2; ++q)
                if (!S.fence_q[q].empty() && FenceReady(S.fence_q[q].front()) &&
                    (pick < 0 || S.fence_q[q].front().issue < S.fence_q[pick].front().issue))
                    pick = q;
            if (pick < 0) return;
            fn = std::move(S.fence_q[pick].front().fn);
            S.fence_q[pick].pop_front();
        }
        if (fn) fn();
    }
}

void GmCommandBufferFailed(const std::vector<std::shared_ptr<GmTicket>>& tickets);

// What the completion of one seq needs (the former addCompletedHandler block's captures).
struct CommitDone {
    uint64_t seq = 0, cmd_index = 0;
    int tgt = kTgtMain;
    uint64_t gen = 0; // the target's generation
    std::shared_ptr<std::vector<GpuWrite>> written;
    TextureCache* tex_cache = nullptr;
    std::shared_ptr<WorkLog> log;
    std::shared_ptr<std::vector<std::shared_ptr<GmTicket>>> tickets;
    std::vector<id<MTLBuffer>> chunks; // upload arena chunks, recycled now
    UploadArena* arena = nullptr;
    // PS4_GNM_HANG_REPORT_MS only: set at completion, read by the report timer (which may outlive S)
    std::shared_ptr<std::atomic<bool>> completed;
    std::vector<ps4_metal_screen_present_op> present_fail; // present events raised if the seq fails
    uint32_t census_draws = 0, census_dispatches = 0; // PS4_GNM_PASS_CENSUS: what the seq holds
    bool census = false;
};

void NoteSeqCompleted();

void CommitDoneFn(void* p, const GnmCompletion& c) {
    const CompletionScope gate;
    if (!gate.in) return; // a crash's exit: its CommitDone is left (its members are this file's)
    std::unique_ptr<CommitDone> d(static_cast<CommitDone*>(p));
    // first, as the present's own completed handler ran before this one: a failed command buffer
    // may not have reached its present signals, and the presenter must not wait for them forever
    if (c.failed)
        for (const ps4_metal_screen_present_op& op : d->present_fail) ps4_metal_screen_present_failed(&op);
    if (d->completed) d->completed->store(true, std::memory_order_release);
    if (d->written && d->tex_cache) d->tex_cache->InvalidateWrites(*d->written);
    {
        // GPU busy time: union of the command buffers' execution intervals (they may overlap), in all
        // and per target
        std::lock_guard<std::mutex> lk(S.gpu_time_mu);
        const double from = std::max(c.gpu_start, S.gpu_last_end);
        if (c.gpu_end > from) S.gpu_ns.fetch_add((uint64_t)((c.gpu_end - from) * 1e9), std::memory_order_relaxed);
        if (d->census)
            fprintf(stderr, "[gnm-pass] seq %llu: GPU %.3f ms after the one before (%.3f in all), idle %.3f before; %u draws, %u dispatches\n",
                    (unsigned long long)d->seq, std::max(0.0, c.gpu_end - from) * 1e3, (c.gpu_end - c.gpu_start) * 1e3,
                    std::max(0.0, c.gpu_start - S.gpu_last_end) * 1e3, d->census_draws, d->census_dispatches);
        S.gpu_last_end = std::max(S.gpu_last_end, c.gpu_end);
        const double from_t = std::max(c.gpu_start, S.gpu_last_end_tgt[d->tgt]);
        if (c.gpu_end > from_t)
            S.gpu_ns_tgt[d->tgt].fetch_add((uint64_t)((c.gpu_end - from_t) * 1e9), std::memory_order_relaxed);
        S.gpu_last_end_tgt[d->tgt] = std::max(S.gpu_last_end_tgt[d->tgt], c.gpu_end);
    }
    LabelSeqDone(d->tgt, d->gen, c.gpu_start, c.gpu_end);
    {
        std::lock_guard<std::mutex> lk(S.fence_mu);
        NoteSeqDoneLocked(d->seq, d->tgt, d->gen);
    }
    RunFences();
    NoteSeqCompleted();
    if (c.failed) {
        // how long the seq ran on the GPU tells a hang (about the system's time limit) from a fault
        // (cut short); the error's userInfo carries what Metal says beyond its generic description
        fprintf(stderr, "[gnm-draw] command buffer gnm-%llu failed after %.1f ms on the GPU: %s\n",
                (unsigned long long)d->cmd_index, c.gpu_end > c.gpu_start ? (c.gpu_end - c.gpu_start) * 1e3 : 0.0,
                c.error.localizedDescription.UTF8String);
        if (c.error.userInfo.count)
            fprintf(stderr, "[gnm-draw]   error info: %s\n", c.error.userInfo.description.UTF8String);
        if (EncoderStatusEnabled()) LogEncoderStatus(c.error);
        // Metal 4 has no per-encoder status: the whole log kept for the command buffer (64 records,
        // 512 with the debug options) is the only account of what it held
        const bool all = EncoderStatusEnabled() || g_backend_metal4.load(std::memory_order_relaxed);
        if (d->log) d->log->Print("work", all ? WorkLog::kAll : 12);
        // its guest memory dispatches may not have signaled: they count as skipped
        if (d->tickets) GmCommandBufferFailed(*d->tickets);
    }
    GmNotify();
    std::lock_guard<std::mutex> lk(d->arena->free_mu);
    for (auto& b : d->chunks)
        if (!d->arena->Recycle(b) && d->arena->on_retired) d->arena->on_retired(b, d->seq); // its seq has completed
}

// Batched compute commits (FlushCompute, docs/compute-batching.md). The CP ends every compute
// submission with a flush; while the GPU is behind (kHoldBacklog seqs or more in flight), the
// commit is held instead and the next submissions' work goes into the same command buffer and
// compute encoder (guest sync packets still become barriers in it: ComputeBarrierImpl). Any
// Commit releases it; so does the release thread, kHoldNs after the work was first held or as
// soon as the backlog drops (a completion wakes it).
constexpr uint64_t kHoldBacklog = 2, kHoldNs = 500000; // kHoldNs: the bound (DebugSetComputeHoldNs)
// PS4_GNM_COMPUTE_BATCH=0 (read in Init): no hold, every compute submission is committed at its end
// (the behaviour before batching, docs/compute-batching.md)
bool g_compute_batch = true;

struct ComputeHold {
    std::mutex mu;
    std::condition_variable cv;
    std::atomic<uint64_t> since{0}; // when the held work was first held (ns), 0: none (encoder state writes it)
    bool queued = false;            // a release is queued on the encoder (mu)
    bool woken = false;             // a seq completed since the release thread looked at the backlog (mu)
    bool started = false;           // the release thread runs (mu)
    std::atomic<uint64_t> held{0}, by_time{0}, by_backlog{0};
    std::atomic<uint64_t> bound_ns{kHoldNs};
};
ComputeHold g_hold;

uint64_t SeqsInFlight() {
    std::lock_guard<std::mutex> lk(S.fence_mu);
    return S.committed_seq - S.completed_seq;
}

// A part of the long-frame line (ps4_hitch.h): the time until the end of the scope.
struct HitchScope {
    const int kind;
    const uint64_t t0 = ps4_hitch_now_ns();
    explicit HitchScope(int k) : kind(k) {}
    ~HitchScope() { ps4_hitch_add_ns(kind, ps4_hitch_now_ns() - t0); }
    HitchScope(const HitchScope&) = delete;
    HitchScope& operator=(const HitchScope&) = delete;
};

void Commit();
void FlushPendingTess();
void FlushDeferredHleCopies();
bool HasDeferredHleCopies();

// Encoder: commits held work once its bound or the backlog says so.
void ReleaseHeldCompute() {
    {
        std::lock_guard<std::mutex> lk(g_hold.mu);
        g_hold.queued = false;
        g_hold.cv.notify_one(); // held still (not released below): the release thread waits again
    }
    const uint64_t since = g_hold.since.load(std::memory_order_relaxed);
    if (!since || !S.enabled.load(std::memory_order_acquire) || !S.be) return;
    const bool late = clock_gettime_nsec_np(CLOCK_UPTIME_RAW) - since >= g_hold.bound_ns.load(std::memory_order_relaxed);
    if (!late && SeqsInFlight() >= kHoldBacklog) return; // woken early: the release thread waits again
    (late ? g_hold.by_time : g_hold.by_backlog).fetch_add(1, std::memory_order_relaxed);
    Commit();
}

void HoldReleaseLoop() {
    pthread_setname_np("GNM Compute Hold");
    pthread_set_qos_class_self_np(QOS_CLASS_USER_INTERACTIVE, 0);
    std::unique_lock<std::mutex> lk(g_hold.mu);
    for (;;) {
        g_hold.cv.wait(lk, [] { return g_hold.since.load(std::memory_order_relaxed) != 0 && !g_hold.queued; });
        const uint64_t since = g_hold.since.load(std::memory_order_relaxed);
        if (!since) continue;
        const uint64_t now = clock_gettime_nsec_np(CLOCK_UPTIME_RAW);
        const uint64_t bound = g_hold.bound_ns.load(std::memory_order_relaxed);
        g_hold.woken = false; // a completion from here on wakes the wait below
        lk.unlock();
        const bool drained = SeqsInFlight() < kHoldBacklog;
        lk.lock();
        if (now - since < bound && !drained) {
            // until the bound or a completion (NoteSeqCompleted), or a new hold's notify that finds
            // `since` changed (Commit clears it without the lock or a notify: a commit meanwhile
            // is seen only when the wait ends)
            g_hold.cv.wait_for(lk, std::chrono::nanoseconds(since + bound - now), [since] {
                return g_hold.woken || g_hold.since.load(std::memory_order_relaxed) != since;
            });
            continue;
        }
        if (g_hold.since.load(std::memory_order_relaxed) != since) continue; // committed meanwhile
        g_hold.queued = true;
        lk.unlock();
        encq::Defer([] {
            @autoreleasepool {
                ReleaseHeldCompute();
            }
        });
        lk.lock();
    }
}

// Completion thread: a held commit may go now that fewer seqs are in flight.
void NoteSeqCompleted() {
    if (!g_hold.since.load(std::memory_order_relaxed)) return;
    std::lock_guard<std::mutex> lk(g_hold.mu);
    g_hold.woken = true;
    g_hold.cv.notify_one();
}

void FlushComputeImpl() {
    if (!S.enabled.load(std::memory_order_acquire)) return;
    // the end of a compute submission: its AsyncCompute work is committed at once (its labels wait
    // for nothing else), and a join of its compute work to Main ends
    if (g_async_compute) {
        CommitAsync();
        S.async.compute_joined = false;
    }
    if (!g_compute_batch || !MainCmdOpen() || SeqsInFlight() < kHoldBacklog) {
        Commit();
        return;
    }
    if (g_hold.since.load(std::memory_order_relaxed)) return; // already held: its bound stands
    g_hold.since.store(clock_gettime_nsec_np(CLOCK_UPTIME_RAW), std::memory_order_relaxed);
    g_hold.held.fetch_add(1, std::memory_order_relaxed);
    std::lock_guard<std::mutex> lk(g_hold.mu);
    if (!g_hold.started) {
        g_hold.started = true;
        std::thread(HoldReleaseLoop).detach();
    }
    g_hold.cv.notify_one();
}

// Draws and dispatches encoded (S.n_draws + S.n_dispatches) when the main command buffer was last
// committed (encoder thread).
uint64_t g_works_at_commit = 0;
// CommitAtJobStart commits the main command buffer once this much work is encoded since the last
// commit. Measured on Driveclub: 100 was faster than one commit per frame; 50 was not measurably better.
constexpr uint64_t kCommitWorks = 100;
// The same while the GPU has nothing left to run: it waits for the encoder then. (Hogwarts Legacy
// submits its most expensive passes only once the GPU finished the ones before them.)
constexpr uint64_t kCommitWorksIdleGpu = 16;

void Commit() {
    const HitchScope timed(PS4_HITCH_COMMIT);
    FlushPendingTess();
    FlushDeferredHleCopies();
    g_hold.since.store(0, std::memory_order_relaxed); // held compute work goes with this commit
    EndEncoders();
    g_mem.tick = clock_gettime_nsec_np(CLOCK_UPTIME_RAW);
    SweepGuestWindows();
    AliasPruneReleased();
    EvictTextures();
    {
        const uint64_t d = clock_gettime_nsec_np(CLOCK_UPTIME_RAW) - g_mem.tick;
        g_mem.sweep_ns.fetch_add(d, std::memory_order_relaxed);
        if (d > g_mem.sweep_max_ns.load(std::memory_order_relaxed)) g_mem.sweep_max_ns.store(d, std::memory_order_relaxed);
    }
    if (!S.be->CmdOpen(GnmCmdTarget::Main)) {
        // texture copies for later work: they run before the next seq (same queue); later lookups
        // belong to the next command buffer
        S.be->CommitUpload();
        if (S.tex) S.tex->SetUse(S.committed_seq + 1, g_mem.tick);
        if (MainCmdOpen()) {
            // EnsureCmd got no command buffer from Metal: the next work asks again. Left set, the flag
            // would say for ever that one is open, and the labels and flips after it would never complete.
            g_cmd_open.store(false, std::memory_order_release);
            static uint64_t lost = 0;
            if (++lost <= 8)
                fprintf(stderr, "[gnm-draw] Metal gave no command buffer (%llu times): its work is lost\n", (unsigned long long)lost);
        }
        return;
    }
    S.cmd_start_epoch = S.write_epoch + 1; // writes noted from now on belong to the next command buffer
    g_cmd_open.store(false, std::memory_order_release);
    auto* done = new CommitDone;
    done->cmd_index = S.cmd_index;
    // recycle upload chunks when the GPU is done with them
    done->arena = &S.arena;
    S.arena.Take(&done->chunks);
    done->log = std::move(S.cmd_log);
    S.cmd_log.reset();
    uint64_t seq, gen;
    {
        std::lock_guard<std::mutex> lk(S.fence_mu);
        seq = ++S.committed_seq;
        gen = ++S.committed_gen[kTgtMain];
    }
    LabelSeqCommitted(kTgtMain, gen);
    StampAliasAccesses(kTgtMain, seq);
    {
        static uint64_t draws0, dispatches0;
        done->census = g_pass_census.load(std::memory_order_relaxed);
        done->census_draws = (uint32_t)(S.n_draws - draws0);
        done->census_dispatches = (uint32_t)(S.n_dispatches - dispatches0);
        draws0 = S.n_draws, dispatches0 = S.n_dispatches;
    }
    done->seq = seq;
    done->gen = gen;
    // textures looked up from now on are used by the next command buffer
    if (S.tex) S.tex->SetUse(seq + 1, g_mem.tick);
    // Guest memory written by this command buffer: sampled textures created from it are stale
    // once the GPU is done (TextureCache is thread-safe).
    if (!S.gpu_written.empty()) {
        done->written = std::make_shared<std::vector<GpuWrite>>(S.gpu_written);
        S.inflight_written.push_back({seq, std::move(S.gpu_written)});
        S.gpu_written.clear();
    }
    S.pending_writes.Commit(seq);
    S.table_writes[kTgtMain].Commit(seq);
    S.fill_writes[kTgtMain].Commit(seq);
    S.other_writes[kTgtMain].Commit(seq);
    PruneTableWrites();
    done->tex_cache = S.tex;
    done->present_fail.swap(S.present_ops);
    if (!g_gms.cmd_tickets.empty()) {
        done->tickets = std::make_shared<std::vector<std::shared_ptr<GmTicket>>>(std::move(g_gms.cmd_tickets));
        g_gms.cmd_tickets.clear();
    }
    std::shared_ptr<WorkLog> log = done->log;
    const uint64_t cmd_index = S.cmd_index;
    // PS4_GNM_HANG_REPORT_MS=<ms> (debug): name the work of a command buffer that has not
    // completed that long after its commit. A shader that never ends shows no error until
    // something else needs the GPU (then macOS kills it as "Impacting Interactivity").
    static const long hang_ms = getenv("PS4_GNM_HANG_REPORT_MS") ? atol(getenv("PS4_GNM_HANG_REPORT_MS")) : 0;
    std::shared_ptr<std::atomic<bool>> completed;
    if (hang_ms > 0) done->completed = completed = std::make_shared<std::atomic<bool>>(false);
    // asynchronous compute work may wait for this generation (AsyncAfterMainCompute)
    if (g_async_compute) S.be->QueueSignal(S.async.main_ev, gen);
    // the upload command buffer (texture copies used by this work) is committed first: same queue
    S.be->Commit(seq, CommitDoneFn, done); // done is deleted by CommitDoneFn
    g_works_at_commit = S.n_draws + S.n_dispatches;
    g_gms.committed = g_gms.encoded;
    S.n_commits++;
    if (hang_ms > 0) {
        dispatch_after(dispatch_time(DISPATCH_TIME_NOW, hang_ms * NSEC_PER_MSEC),
                       dispatch_get_global_queue(QOS_CLASS_UTILITY, 0), ^{
            if (completed->load(std::memory_order_acquire)) return;
            fprintf(stderr, "[gnm-draw] GPU hang report: command buffer gnm-%llu not complete %ld ms after commit\n",
                    (unsigned long long)cmd_index, hang_ms);
            if (log) log->Print("pending work", WorkLog::kAll);
        });
    }
    // drop the logs of completed command buffers
    if (S.inflight_logs.size() >= 8) {
        const uint64_t c = S.be->CompletedSeq();
        while (!S.inflight_logs.empty() && S.inflight_logs.front().seq <= c) S.inflight_logs.pop_front();
    }
    S.inflight_logs.push_back({seq, cmd_index, log});
}

// ---- Asynchronous compute (g_async_compute, Task 10.2.1; docs/gnm-ordering.md). Compute-ring
// work that is eligible (DispatchEncode, GpuDmaImpl) is encoded into the AsyncCompute target's
// command buffer, on its own command queue, beside the main one; its generations are committed
// with seqs of the same numbering (CommitAsync). Metal orders nothing between the two queues: what
// the guest orders between its queues (a WAIT_REG_MEM on the other queue's label) is ordered by
// JoinQueues, and the compute rings' own order across the targets by the waits below on each
// target's event (main_ev, async_ev: signalled with the generation at each commit). The signalling
// target is always committed before a wait for it is encoded, so a wait never waits for a command
// buffer still being recorded. Encoder thread.

// The fields of the target being recorded and of the AsyncCompute one trade places (AsyncScope).
void SwapAsyncFields() {
    std::swap(S.arena.cur, S.async.arena_cur);
    std::swap(S.gpu_written, S.async.gpu_written);
    std::swap(S.gpu_written_slot, S.async.gpu_written_slot);
    std::swap(S.cmd_log, S.async.cmd_log);
    std::swap(S.cmd_index, S.async.cmd_index);
}

void EnsureAsyncCmd() {
    if (S.async.open) return;
    S.cmd_index = S.n_cmdbufs++; // the AsyncCompute fields are swapped in
    S.be->BeginCmd(GnmCmdTarget::AsyncCompute,
                   [NSString stringWithFormat:@"gnm-async-%llu", (unsigned long long)S.cmd_index], EncoderStatusEnabled());
    S.async.open = true;
    g_async_open.store(true, std::memory_order_release);
    S.cmd_log = std::make_shared<WorkLog>();
    LabelSeqOpened(kTgtAsync, S.committed_gen[kTgtAsync] + 1);
}

// AsyncCompute as the current target, its fields swapped in, for the scope. open: its command
// buffer is opened if it is not. Main's open encoder (a render pass) stays open meanwhile: the
// two command buffers are recorded independently. A guest memory chain is Main's: closed first.
struct AsyncScope {
    GnmCmdTarget prev;
    bool entered = false;
    explicit AsyncScope(bool open = true) : prev(S.be->Target()) {
        if (S.async.in_scope) return;
        if (g_gms.chain_open && !g_gms.chain_closing) GmCloseChain();
        prev = S.be->Target();
        SwapAsyncFields();
        S.async.in_scope = entered = true;
        S.be->UseTarget(GnmCmdTarget::AsyncCompute);
        if (open) EnsureAsyncCmd();
    }
    ~AsyncScope() {
        if (!entered) return;
        S.be->UseTarget(prev);
        SwapAsyncFields();
        S.async.in_scope = false;
    }
    AsyncScope(const AsyncScope&) = delete;
    AsyncScope& operator=(const AsyncScope&) = delete;
};

// Commits the AsyncCompute command buffer, if open, as the next seq and generation.
void CommitAsync() {
    if (!S.async.open) return;
    AsyncScope scope(false);
    if (S.be->OpenEncoder() != GnmEncoder::None) S.be->EndEncoder();
    auto* done = new CommitDone;
    done->cmd_index = S.cmd_index;
    done->tgt = kTgtAsync;
    done->arena = &S.arena;
    S.arena.Take(&done->chunks);
    done->log = std::move(S.cmd_log);
    S.cmd_log.reset();
    uint64_t seq, gen;
    {
        std::lock_guard<std::mutex> lk(S.fence_mu);
        seq = ++S.committed_seq;
        gen = ++S.committed_gen[kTgtAsync];
    }
    LabelSeqCommitted(kTgtAsync, gen);
    StampAliasAccesses(kTgtAsync, seq);
    done->seq = seq;
    done->gen = gen;
    if (!S.gpu_written.empty()) {
        done->written = std::make_shared<std::vector<GpuWrite>>(S.gpu_written);
        S.inflight_written.push_back({seq, std::move(S.gpu_written)});
        S.gpu_written.clear();
    }
    S.pending_writes.Commit(seq, kTgtAsync);
    S.table_writes[kTgtAsync].Commit(seq);
    S.fill_writes[kTgtAsync].Commit(seq);
    S.other_writes[kTgtAsync].Commit(seq);
    PruneTableWrites();
    done->tex_cache = S.tex;
    std::shared_ptr<WorkLog> log = done->log;
    const uint64_t cmd_index = S.cmd_index;
    S.be->QueueSignal(S.async.async_ev, gen);
    S.be->CommitAsync(seq, CommitDoneFn, done); // done is deleted by CommitDoneFn
    S.async.open = false;
    g_async_open.store(false, std::memory_order_release);
    S.n_commits++;
    S.inflight_logs.push_back({seq, cmd_index, log});
}

// The AsyncCompute generations committed and not complete (any thread may complete them).
bool AsyncPending() {
    if (S.async.open) return true;
    std::lock_guard<std::mutex> lk(S.fence_mu);
    return S.completed_gen[kTgtAsync] < S.committed_gen[kTgtAsync];
}

// Main's work from here on runs after all AsyncCompute work so far (on the GPU: an event wait in
// the main command buffer; its open encoder is ended).
// The upload command buffer (committed right before Main's) needs no wait: its bind-time uploads
// skip guest memory with GPU writes pending on either queue (SampledTexture: OverlapsPendingWrite;
// those go through GpuUploadTexture on Main), and its alias copies read textures, which
// AsyncCompute work does not write (Images makes a job join Main).
void JoinMainAfterAsync() {
    if (!AsyncPending()) return;
    CommitAsync();
    const uint64_t gen = S.committed_gen[kTgtAsync];
    if (gen <= S.async.main_waited) return;
    EndEncoders();
    EnsureCmd();
    S.be->QueueWait(S.async.async_ev, gen);
    S.async.main_waited = gen;
    g_async_stats.cross_waits.fetch_add(1, std::memory_order_relaxed);
}

// Before an AsyncCompute job (current target AsyncCompute, nothing open on it but its command
// buffer): it runs after the compute rings' work that went to Main. That generation is committed
// first (the caller, before the scope: Commit is Main's) and waited for here.
void AsyncAfterMainCompute() {
    const uint64_t gen = S.async.main_compute_gen;
    if (!gen || gen <= S.async.waited_main) return;
    {
        std::lock_guard<std::mutex> lk(S.fence_mu);
        if (gen <= S.completed_gen[kTgtMain]) return;
    }
    if (S.be->OpenEncoder() != GnmEncoder::None) S.be->EndEncoder();
    S.be->QueueWait(S.async.main_ev, gen);
    S.async.waited_main = gen;
    g_async_stats.cross_waits.fetch_add(1, std::memory_order_relaxed);
}

// A compute-ring job encoded on Main with asynchronous compute on: after the AsyncCompute work so far
// (the compute rings run in order), and fence actions of the compute rings wait for this Main
// generation too (FenceNeeds). Counted under `why`.
void ComputeOnMain(AsyncJoin why) {
    JoinMainAfterAsync();
    EnsureCmd();
    S.async.main_compute_gen = S.committed_gen[kTgtMain] + 1;
    g_async_stats.joined[(size_t)why].fetch_add(1, std::memory_order_relaxed);
}

// The open main command buffer holds compute-ring work: the compute rings' next jobs stay on Main
// until it is committed in its own time (an AsyncCompute job would have to wait for it, and
// committing it for that splits graphics work).
bool MainHoldsCompute() { return S.async.main_compute_gen > S.committed_gen[kTgtMain]; }

// Commit() if the open main command buffer holds compute-ring work that an AsyncCompute job must
// wait for (outside AsyncScope). (Routing sends such jobs to Main instead: MainHoldsCompute.)
void CommitMainComputeForAsync() {
    if (MainHoldsCompute()) Commit();
}

// The latest seq a command buffer being recorded will get: what is used now is released only after
// it (Evict, the memory budget), whichever target uses it.
uint64_t OpenSeqMax() {
    return S.committed_seq + std::max<uint64_t>(1, (MainCmdOpen() ? 1 : 0) + (S.async.open ? 1 : 0));
}

// Waits until every committed command buffer has completed and the guest memory dispatches in
// them have final results (re-running missed ones meanwhile). Sleeps on g_gms.cv, which the
// completion handlers and the ticket listener notify. Watchdog: S.gpu_timeout_ms without any
// command buffer completing (a GPU hang can never block the guest forever).
void WaitAll() {
    if (g_fill_check && !g_fill_only_drain) g_fill_spared.Clear();
    CommitAsync(); // everything encoded, on both queues
    const double t0 = CFAbsoluteTimeGetCurrent();
    if (!S.inflight_logs.empty()) S.n_waits++, S.n_waits_total++;
    const auto committed = [] {
        std::lock_guard<std::mutex> lk(S.fence_mu);
        return S.committed_seq;
    };
    while (!S.hung) {
        GmService();
        const uint64_t target = committed();
        const uint64_t done = S.be->CompletedSeq();
        const auto finished = [&] { return done >= target && GmResolved() >= g_gms.committed; };
        if (finished()) break;
        bool progressed;
        {
            encq::Unlocked free_state; // a re-run may be what it waits for
            std::unique_lock<std::mutex> lk(g_gms.mu);
            progressed = g_gms.cv.wait_for(lk, std::chrono::duration<double, std::milli>(S.gpu_timeout_ms), [&] {
                return g_gms.miss.load(std::memory_order_relaxed) || S.be->CompletedSeq() != done ||
                       (done >= target && GmResolved() >= g_gms.committed);
            });
        }
        if (progressed) continue;
        const InflightLog* stuck = nullptr;
        for (const InflightLog& l : S.inflight_logs)
            if (l.seq > done) {
                stuck = &l;
                break;
            }
        char label[64] = "command buffer (guest memory dispatch result)";
        if (done < target && stuck)
            snprintf(label, sizeof(label), "command buffer gnm-%llu", (unsigned long long)stuck->cmd_index);
        GiveUpGpu(label, stuck ? stuck->log.get() : nullptr);
    }
    S.inflight_logs.clear();
    NoteAllDone();
    RunFences();
    // everything committed has completed; its completion handlers may still be pending, so
    // drop stale sampled textures here as well
    if (S.tex && !S.inflight_written.empty()) {
        std::vector<GpuWrite> all;
        for (auto& w : S.inflight_written) all.insert(all.end(), w.second.begin(), w.second.end());
        S.tex->InvalidateWrites(all);
    }
    S.inflight_written.clear();
    // everything committed has completed (committed_seq is written by this thread only: Commit)
    S.pending_writes.Prune(S.committed_seq);
    S.pending = false;
    GmService(); // finish the guest memory dispatches whose results came in
    g_hitch.wait_ms += (CFAbsoluteTimeGetCurrent() - t0) * 1000.0;
    S.wait_ms += (CFAbsoluteTimeGetCurrent() - t0) * 1000.0;
}

// =====================================================================================
// Shaders
// =====================================================================================
void DumpMsl(const Shader* s, const char* msl) {
    static const char* dir = getenv("PS4_GNM_MSL_DUMP");
    if (!dir || !msl) return;
    char path[1024];
    snprintf(path, sizeof(path), "%s/%s_%llx_%llu.metal", dir,
             s->hw == GCN_HW_VS ? "vs" : s->hw == GCN_HW_PS ? "ps" : s->hw == GCN_HW_CS ? "cs" : "xx",
             (unsigned long long)s->code_addr, (unsigned long long)s->uid);
    FILE* f = fopen(path, "w");
    if (!f) return;
    fputs(msl, f);
    fclose(f);
    // the GCN binary next to it (for gcn_dis)
    if (s->info.code_size && s->info.code_size <= (1u << 22)) {
        std::vector<uint8_t> code(s->info.code_size);
        if (ReadGuest(S.ctx, s->code_addr, code.data(), code.size())) {
            snprintf(path + strlen(path) - 6, 8, ".bin");
            if (FILE* b = fopen(path, "wb")) {
                fwrite(code.data(), 1, code.size(), b);
                fclose(b);
            }
        }
    }
}

// ---- On-disk MSL cache + warm-up -------------------------------------------------------
// Every MSL source compiled is stored as <cache>/<fnv64>.metal. At startup background threads
// compile the cached sources so shaders seen in earlier sessions are ready (and the system Metal
// shader cache is warm) before the game needs them.
// Returns true if the MSL was new (not in the disk cache yet).
bool StoreMslInDiskCache(uint64_t mh, const char* msl) {
    if (S.msl_cache_dir.empty()) return true;
    const uint64_t fs_t0 = ps4_hitch_now_ns();
    char path[1200];
    snprintf(path, sizeof(path), "%s/%016llx.metal", S.msl_cache_dir.c_str(), (unsigned long long)mh);
    bool is_new; // the CP thread, and the encoder thread for the stages of GS and tessellated draws
    {
        static std::mutex& mu = *new std::mutex;
        std::lock_guard<std::mutex> lk(mu);
        is_new = S.msl_on_disk.insert(mh).second; // filled at startup
    }
    if (!is_new) {
        ps4gnm_shader_cache::MarkUsed(path); // asynchronous
    } else {
        // The frame does not wait for the disk. A write still pending at quit is lost; the
        // shader is then translated again in the next session.
        // Utility QoS: otherwise the queue would run at the QoS of the CP thread that submits.
        static dispatch_queue_t writer = dispatch_queue_create(
            "ps4.gnm.msl_cache.writer", dispatch_queue_attr_make_with_qos_class(DISPATCH_QUEUE_SERIAL, QOS_CLASS_UTILITY, 0));
        auto* job = new std::pair<std::string, std::string>(path, msl);
        dispatch_async(writer, ^{
            char tmp[1300];
            snprintf(tmp, sizeof(tmp), "%s.tmp%d", job->first.c_str(), (int)getpid());
            bool ok = false;
            if (FILE* f = fopen(tmp, "w")) {
                const bool put_ok = fputs(job->second.c_str(), f) >= 0;
                const bool close_ok = fclose(f) == 0;
                ok = put_ok && close_ok;
            }
            if (ok && rename(tmp, job->first.c_str()) != 0) ok = false;
            if (!ok) {
                const int err = errno;
                unlink(tmp);
                fprintf(stderr, "[gnm-draw] msl cache write failed: %s: %s\n", job->first.c_str(), strerror(err));
            }
            delete job;
        });
    }
    ps4_hitch_add_ns(PS4_HITCH_SHADER_FS, ps4_hitch_now_ns() - fs_t0);
    return is_new;
}

MTLCompileOptions* CompileOptions() {
    return ps4gnm::ShaderCompileOptions();
}

uint32_t StoreStage(uint32_t hw) {
    return hw == GCN_HW_VS ? ps4gnm_lib_store::kVertex
           : hw == GCN_HW_PS ? ps4gnm_lib_store::kFragment
           : hw == GCN_HW_CS ? ps4gnm_lib_store::kKernel
                             : 0;
}

// Work done before the game draws: one phase of it, counted by the card in the window's corner.
template <class RunFn>
void PreparePhase(const char* what, RunFn run) {
    auto& st = ps4gnm_compile::g_status;
    const double t0 = CFAbsoluteTimeGetCurrent();
    size_t total = 0, done = 0;
    const ps4gnm_prepare::Progress p = run([&](const ps4gnm_prepare::Progress& q) {
        const size_t t = q.total - q.present, d = q.stored + q.failed;
        st.warm_total.fetch_add((uint32_t)t - (uint32_t)total, std::memory_order_relaxed);
        st.warm_done.fetch_add((uint32_t)d - (uint32_t)done, std::memory_order_relaxed);
        total = t;
        done = d;
    });
    if (p.stored || p.failed)
        fprintf(stderr, "[gnm-draw] prepared before play: %zu %s (%zu failed) in %.1f s\n", p.stored, what, p.failed,
                CFAbsoluteTimeGetCurrent() - t0);
}

bool PrepareOff() {
    const char* e = getenv("PS4_GNM_NO_PREPARE");
    return (e && strcmp(e, "1") == 0) || !ps4gnm_lib_store::Enabled();
}

// The fast cores but two.
unsigned PrepareJobs() {
    int fast = 0;
    size_t n = sizeof(fast);
    if (sysctlbyname("hw.perflevel0.physicalcpu", &fast, &n, nullptr, 0) != 0 || fast <= 0)
        fast = (int)[[NSProcessInfo processInfo] activeProcessorCount];
    return (unsigned)std::max(2, fast - 2);
}

// Names this build's translator and what the renderer does to its output: the executable's UUID (a hash of
// its contents) and the settings of both. Another build translates the recorded shaders again, once (a
// second or two, before play); a text that came out as before costs nothing more.
uint64_t GuestAbi() {
    ps4gnm_guest::Hasher h;
    const auto* mh = (const struct mach_header_64*)_dyld_get_image_header(0);
    const auto* lc = mh ? (const struct load_command*)(mh + 1) : nullptr;
    for (uint32_t i = 0; mh && i < mh->ncmds; ++i, lc = (const struct load_command*)((const char*)lc + lc->cmdsize))
        if (lc->cmd == LC_UUID) h.Bytes(((const struct uuid_command*)lc)->uuid, 16);
    const char* id = gcn_shader_cache_id();
    h.Bytes(id, strlen(id));
    h.Bytes(&S.profile, sizeof(S.profile));
    h.Bytes(&S.msl, sizeof(S.msl));
    // PS4_GNM_GUEST_ABI (tests): as if it were another build
    for (const char* e : {"PS4_GNM_LOOP_BUDGET", "PS4_GNM_KEEP_OPTNONE", "PS4_GNM_GUEST_ABI"})
        if (const char* v = getenv(e)) h.Bytes(v, strlen(v) + 1);
    return h.Done().a;
}

std::string FinalMsl(const gcn_shader* sh, uint32_t hw);
gcn_compile_desc ShaderCompileDesc(gcn_hw_stage hw, gcn_sw_stage sw, const gcn_runtime_info& rt,
                                   uint64_t code_addr, const uint32_t ud[16], bool emit_msl);

// Opens the record of guest shaders, and keeps what it names from the caches' size limits.
void OpenGuestRecord(const std::string& title_dir) {
    const char* e = getenv("PS4_GNM_NO_GUEST_RECORD");
    if (e && strcmp(e, "1") == 0) return;
    if (!g_guest.Open(title_dir + "/guest.rec", GuestAbi())) return;
    const ps4gnm_guest::Contents c = g_guest.Snapshot();
    std::unordered_set<uint64_t> h1;
    for (const auto& [abi, m] : c.texts)
        for (const auto& [id, t] : m) h1.insert(t.h1);
    std::vector<uint8_t> rec;
    std::unordered_set<uint64_t> pipes;
    ps4gnm_prepare::ReadFile(title_dir + "/msl/pipelines.rec", &rec);
    for (const std::string& r : ps4gnm_pipeline_state::Records(rec.data(), rec.size())) {
        pipes.insert(ps4gnm_pipeline_state::StableHash(r.data(), r.size()));
        uint64_t k[2];
        if (r.size() < sizeof(k)) continue;
        memcpy(k, r.data(), sizeof(k));
        h1.insert(k[0]);
        if (r.size() != ps4gnm_pipeline_state::kComputeKeyBytes) h1.insert(k[1]);
    }
    fprintf(stderr, "[gnm-guest] record: %zu shaders, %zu pipelines, %zu programs (%zu damaged bytes)\n", c.shaders.size(),
            c.pipelines.size(), c.code.size(), c.damaged_bytes);
    ps4gnm_lib_store::SetProtected(std::move(h1));
    ps4gnm_pso_archive::SetProtected(std::move(pipes));
}

// Before the game draws: translates the recorded shaders this build has not translated yet (a new build, or
// sessions of another machine or source tree merged into the record), and compiles the texts that are new.
void PrepareGuestTexts() {
    namespace pg = ps4gnm_guest;
    namespace sc = ps4gnm_shader_cache;
    if (PrepareOff() || !g_guest.Enabled()) return;
    const double t0 = CFAbsoluteTimeGetCurrent();
    const pg::Contents c = g_guest.Snapshot();
    const auto have = c.texts.find(g_guest.abi());
    // the programs with something to translate; all of a program's permutations then, in order: one may have
    // been translated beside the earlier ones (gcn_compile_desc.pool)
    std::map<pg::Id, std::vector<size_t>> by_program;
    std::vector<pg::Item> programs;
    for (size_t i = 0; i < c.shaders.size(); ++i) {
        const pg::Shader& s = c.shaders[i];
        if (s.code_addr && c.Code(s)) by_program[pg::Id{s.code_hash[0], s.code_hash[1]}].push_back(i);
    }
    std::unordered_map<pg::Id, std::vector<const pg::Variant*>, pg::IdHash> variants; // by what they are made of
    for (const pg::Variant& v : c.variants) variants[v.base].push_back(&v);
    const auto variants_of = [&](const pg::Id& id) -> const std::vector<const pg::Variant*>& {
        static const std::vector<const pg::Variant*>& none = *new std::vector<const pg::Variant*>;
        auto it = variants.find(id);
        return it == variants.end() ? none : it->second;
    };
    std::vector<const std::vector<size_t>*> work;
    for (const auto& [prog, list] : by_program) {
        // translated by this build, and its library is there (a record copied to another cache: it is not)
        const auto ready = [&](const pg::Id& id) {
            if (have == c.texts.end()) return false;
            auto t = have->second.find(id);
            if (t == have->second.end()) return false;
            if (t->second.stage == pg::kFailed) return true; // not tried again by this build
            ps4gnm_lib_store::Key k;
            k.h1 = t->second.h1;
            k.h2 = t->second.h2;
            k.len = t->second.len;
            return ps4gnm_lib_store::Has(k);
        };
        bool all = true;
        for (size_t i : list) {
            all = all && ready(c.shaders[i].id);
            for (const pg::Variant* v : variants_of(c.shaders[i].id)) all = all && ready(v->id);
        }
        if (all) continue;
        work.push_back(&list);
        programs.push_back({c.shaders[list[0]].id, c.shaders[list[0]].code_size});
    }
    if (work.empty()) return;
    const std::vector<size_t> order = pg::Order(programs, c.uses);
    std::atomic<size_t> next{0};
    std::atomic<size_t> translated{0}, failed{0};
    std::vector<std::vector<uint8_t>> packs(work.size());
    std::vector<std::vector<std::pair<pg::Id, ps4gnm_lib_store::Key>>> texts(work.size()); // of packs
    std::vector<std::thread> threads;
    for (unsigned j = 0; j < PrepareJobs(); ++j)
        threads.emplace_back([&] {
            for (size_t at; (at = next.fetch_add(1)) < order.size();) {
                @autoreleasepool {
                    std::map<pg::Id, gcn_shader*> made;
                    for (size_t i : *work[order[at]]) {
                        const pg::Shader& s = c.shaders[i];
                        pg::Replay rp;
                        rp.s = &s;
                        rp.code = c.Code(s);
                        gcn_compile_desc d = ShaderCompileDesc((gcn_hw_stage)s.rt.hw_stage, (gcn_sw_stage)s.rt.sw_stage, s.rt,
                                                               s.code_addr, s.ud, true);
                        d.read_guest = pg::Replay::Fn;
                        d.read_ctx = &rp;
                        std::vector<const gcn_shader*> pool;
                        for (const pg::Id& p : s.pool)
                            if (auto m = made.find(p); m != made.end()) pool.push_back(m->second);
                        d.pool = pool.data();
                        d.pool_count = (uint32_t)pool.size();
                        gcn_shader* sh = nullptr;
                        char err[256] = {0};
                        if (gcn_compile(&d, &sh, err, sizeof(err)) != GCN_OK || !sh) {
                            if (sh) gcn_shader_destroy(sh);
                            g_guest.SetFailed(s.id, true);
                            failed++;
                            continue;
                        }
                        made[s.id] = sh;
                        translated++;
                        const auto text = [&](const pg::Id& id, const std::string& msl, uint32_t stage, uint32_t kind) {
                            const ps4gnm_lib_store::Key k = ps4gnm_lib_store::Resolve(msl.data(), msl.size(), stage);
                            g_guest.SetText(id, {k.h1, k.h2, k.len, stage});
                            if (ps4gnm_lib_store::Has(k)) return;
                            ps4gnm_prepare::PutText(&packs[at], kind, msl);
                            texts[at].push_back({id, k});
                        };
                        text(s.id, FinalMsl(sh, s.rt.hw_stage), StoreStage(s.rt.hw_stage),
                             s.rt.hw_stage == GCN_HW_PS   ? ps4gnm_prepare::kPixel
                             : s.rt.hw_stage == GCN_HW_CS ? ps4gnm_prepare::kCompute
                                                          : ps4gnm_prepare::kVertex);
                        for (const pg::Variant* v : variants_of(s.id)) {
                            gcn_rectlist_msl m{};
                            const gcn_status vst =
                                v->triangles ? gcn_shader_vertex_params_msl(sh, &S.msl, v->locations, v->barycentrics, &m,
                                                                            err, sizeof(err))
                                             : gcn_shader_rectlist_msl(sh, &S.msl, &m, err, sizeof(err));
                            if (vst != GCN_OK) {
                                g_guest.SetFailed(v->id, true);
                                failed++;
                                continue;
                            }
                            text(v->id, ps4gnm_rect::PrepareMsl(v->expand ? m.expand_msl : m.capture_msl, v->expand),
                                 ps4gnm_lib_store::kVertex,
                                 v->expand ? ps4gnm_prepare::kExpansion : ps4gnm_prepare::kCapture);
                            gcn_rectlist_msl_free(&m);
                        }
                        sc::Key ck;
                        if (sc::Enabled() && sc::MakeKey((gcn_hw_stage)s.rt.hw_stage, (gcn_sw_stage)s.rt.sw_stage, s.rt,
                                                         s.code_addr, pg::Replay::Fn, &rp, &ck))
                            sc::Store(ck, sh);
                    }
                    for (auto& [id, sh] : made) gcn_shader_destroy(sh);
                }
            }
        });
    for (std::thread& t : threads) t.join();
    std::vector<uint8_t> pack; // in the order they are needed
    for (const std::vector<uint8_t>& b : packs) pack.insert(pack.end(), b.begin(), b.end());
    fprintf(stderr, "[gnm-guest] %zu recorded shaders translated by this build (%zu failed) in %.1f s\n", translated.load(),
            failed.load(), CFAbsoluteTimeGetCurrent() - t0);
    if (!pack.empty())
        PreparePhase("recorded shaders",
                     [&](auto tick) { return ps4gnm_prepare::Run(S.dev, pack, PrepareJobs(), 0, tick, true); });
    for (const auto& list : texts)
        for (const auto& [id, k] : list)
            if (!ps4gnm_lib_store::Has(k)) g_guest.SetFailed(id, true); // Metal refused it
}

// The recorded pipelines as this build names their shaders (ps4_gnm_pipeline_state.h), those needed first
// in front; pipelines with a shader this build did not translate are left out.
std::vector<std::string> GuestPipelineStates(std::vector<ps4gnm_guest::Id>* ids) {
    namespace pg = ps4gnm_guest;
    std::vector<std::string> out;
    if (!g_guest.Enabled()) return out;
    const pg::Contents c = g_guest.Snapshot();
    auto t = c.texts.find(g_guest.abi());
    if (t == c.texts.end()) return out;
    std::vector<pg::Item> items;
    for (const pg::Pipeline& p : c.pipelines) {
        auto v = t->second.find(p.vs);
        items.push_back({p.id, v == t->second.end() ? 0 : v->second.len});
    }
    for (size_t i : pg::Order(items, c.uses)) {
        const pg::Pipeline& p = c.pipelines[i];
        auto v = t->second.find(p.vs);
        if (v == t->second.end()) continue;
        if (auto f = t->second.find(p.id); f != t->second.end() && f->second.stage == pg::kFailed) continue;
        std::string state((const char*)&v->second.h1, 8);
        if (p.kind == 'r') {
            uint64_t ph = 0;
            if (p.ps) {
                auto f = t->second.find(p.ps);
                if (f == t->second.end()) continue;
                ph = f->second.h1;
            }
            state.append((const char*)&ph, 8);
        }
        out.push_back(state + p.rest);
        ids->push_back(p.id);
    }
    return out;
}

// Before the game draws, with the calling thread waiting: compiles the libraries of shaders earlier
// sessions met whose library never reached the store (a killed process, a quit that ran out of time;
// without this they are compiled in the next session's frames, and lost again), then those of the pack
// <title cache>/prepare.pack (ps4_gnm_prepare.h). Nothing to do costs listing two directories.
// PS4_GNM_NO_PREPARE=1: not at all.
void PrepareTexts(const std::string& title_dir) {
    if (PrepareOff()) return;
    std::vector<uint8_t> pack = ps4gnm_prepare::MissingTexts(S.msl_cache_dir);
    if (!pack.empty())
        PreparePhase("shaders of earlier sessions",
                     [&](auto tick) { return ps4gnm_prepare::Run(S.dev, pack, PrepareJobs(), 0, tick, true); });
    if (ps4gnm_prepare::ReadFile(title_dir + "/prepare.pack", &pack) && !pack.empty())
        PreparePhase("shaders", [&](auto tick) { return ps4gnm_prepare::Run(S.dev, pack, PrepareJobs(), 0, tick); });
}

// The same for the pipelines of <msl cache>/pipelines.rec that the pipeline archive does not hold.
void PreparePipelines() {
    if (PrepareOff() || !ps4gnm_pso_archive::Enabled() || ps4gnm_pso_archive::LookupOnly()) return;
    // those of the guest record (in order of use), then the others
    std::vector<ps4gnm_guest::Id> ids;
    std::vector<std::string> states = GuestPipelineStates(&ids);
    std::unordered_set<std::string> listed(states.begin(), states.end());
    std::vector<uint8_t> rec;
    ps4gnm_prepare::ReadFile(S.msl_cache_dir + "/pipelines.rec", &rec);
    for (std::string& r : ps4gnm_pipeline_state::Records(rec.data(), rec.size()))
        if (listed.insert(r).second) states.push_back(std::move(r));
    if (states.empty()) return;
    std::vector<uint64_t> built, refused;
    PreparePhase("pipelines", [&](auto tick) {
        return ps4gnm_prepare::RunPipelines(S.dev, states, PrepareJobs(), tick, &built, &refused);
    });
    if (!refused.empty()) {
        const std::unordered_set<uint64_t> no(refused.begin(), refused.end());
        for (size_t i = 0; i < ids.size(); ++i) // not tried again at every start
            if (no.count(ps4gnm_pipeline_state::StableHash(states[i].data(), states[i].size()))) g_guest.SetFailed(ids[i], true);
    }
    for (uint64_t k : built)
        if (S.known_psos.insert(k).second)
            if (FILE* f = fopen(S.pso_list_path.c_str(), "ab")) {
                fwrite(&k, sizeof(k), 1, f);
                fclose(f);
            }
}

// Warm-up: background threads make the shaders of earlier sessions ready before the game asks
// for them. Libraries in the store are loaded first (about a millisecond each), then cached MSL
// without a store entry is compiled (hundreds of ms each when the system Metal cache misses).
// Within each group the shaders the game met first in its history (oldest file creation time:
// title screen and menus) come first.
void StartShaderWarmup() {
    if (getenv("PS4_GNM_NO_SHADER_CACHE")) return;
    const std::string title_dir = ps4gnm_shader_cache::TitleDir();
    if (title_dir.empty()) return;
    S.msl_cache_dir = title_dir + "/msl";
    [[NSFileManager defaultManager] createDirectoryAtPath:[NSString stringWithUTF8String:S.msl_cache_dir.c_str()]
                              withIntermediateDirectories:YES attributes:nil error:nil];
    S.pso_list_path = S.msl_cache_dir + "/pipelines.bin";
    // MSL of older recompiler builds is never asked for again; the size limit drops it
    ps4gnm_shader_cache::PruneDir(S.msl_cache_dir, ".metal", ps4gnm_shader_cache::BudgetBytes(256), "MSL");
    if (FILE* pf = fopen(S.pso_list_path.c_str(), "rb")) {
        uint64_t h;
        while (fread(&h, sizeof(h), 1, pf) == 1) S.known_psos.insert(h);
        fclose(pf);
    }
    {
        // PS4_GNM_LIB_STORE_MB: size budget of the library store; not a positive number -> 1024
        const char* mb = getenv("PS4_GNM_LIB_STORE_MB");
        char* end = nullptr;
        long long v = mb ? strtoll(mb, &end, 10) : 0;
        if (!mb || end == mb || *end || v <= 0 || v > (1ll << 20)) v = 1024;
        OpenGuestRecord(title_dir);
        // the configuration is derived from these options (ps4gnm_lib_store::OptionsTag)
        ps4gnm_lib_store::Open(S.dev, title_dir, CompileOptions(), (uint64_t)v << 20);
        PrepareTexts(title_dir);
    }
    struct Item {
        std::string path;
        ps4gnm_lib_store::Key key; // store entries: h1/h2 from the file name
        bool store = false;
        struct timespec born;
    };
    auto by_birth = [](const Item& a, const Item& b) {
        return a.born.tv_sec != b.born.tv_sec ? a.born.tv_sec < b.born.tv_sec : a.born.tv_nsec < b.born.tv_nsec;
    };
    std::vector<Item> stored, sources;
    std::unordered_set<uint64_t> stored_h1;
    struct stat st;
    if (ps4gnm_lib_store::Enabled()) {
        const std::string& sd = ps4gnm_lib_store::Dir();
        if (DIR* d = opendir(sd.c_str())) {
            while (dirent* de = readdir(d)) {
                Item it;
                if (!ps4gnm_lib_store::ParseFileName(de->d_name, &it.key)) continue;
                it.path = sd + "/" + de->d_name;
                if (stat(it.path.c_str(), &st) != 0) continue;
                it.store = true;
                it.born = st.st_birthtimespec;
                stored_h1.insert(it.key.h1);
                stored.push_back(it);
            }
            closedir(d);
        }
    }
    if (DIR* d = opendir(S.msl_cache_dir.c_str())) {
        while (dirent* de = readdir(d)) {
            const size_t n = strlen(de->d_name);
            if (n != 22 || strcmp(de->d_name + 16, ".metal") != 0) continue;
            char* end = nullptr;
            const uint64_t h = strtoull(de->d_name, &end, 16);
            if (end != de->d_name + 16) continue;
            S.msl_on_disk.insert(h);
            if (stored_h1.count(h)) continue; // loaded from the store instead
            Item it;
            it.path = S.msl_cache_dir + "/" + de->d_name;
            if (stat(it.path.c_str(), &st) != 0) continue;
            it.key.h1 = h;
            it.born = st.st_birthtimespec;
            sources.push_back(it);
        }
        closedir(d);
    }
    std::sort(stored.begin(), stored.end(), by_birth);
    std::sort(sources.begin(), sources.end(), by_birth);
    const size_t n_stored = stored.size();
    auto items = std::make_shared<std::vector<Item>>(std::move(stored));
    items->insert(items->end(), sources.begin(), sources.end());
    if (items->empty()) return;
    fprintf(stderr, "[gnm-draw] warming up %zu cached shaders in the background (%zu from the library store, %zu from MSL)\n",
            items->size(), n_stored, items->size() - n_stored);
    ps4gnm_compile::g_status.warm_total.fetch_add((uint32_t)items->size(), std::memory_order_relaxed);
    id<MTLDevice> dev = S.dev;
    const NSUInteger workers = std::max<NSUInteger>(1, [[NSProcessInfo processInfo] activeProcessorCount] / 2);
    auto next = std::make_shared<std::atomic<size_t>>(0);
    auto done = std::make_shared<std::atomic<size_t>>(0);
    auto store_done = std::make_shared<std::atomic<size_t>>(0);
    struct Later {
        std::mutex mu;
        std::vector<std::pair<ps4gnm_lib_store::Key, uint32_t>> entries; // key, stage
    };
    auto later = std::make_shared<Later>();
    // PS4_GNM_WARM_PREPARED=0: prepared libraries are loaded only when the game asks for them
    const char* const wp = getenv("PS4_GNM_WARM_PREPARED");
    const bool warm_prepared = !wp || strcmp(wp, "0") != 0;
    const double t0 = CFAbsoluteTimeGetCurrent();
    for (NSUInteger w = 0; w < workers; ++w) {
        dispatch_async(dispatch_get_global_queue(QOS_CLASS_UTILITY, 0), ^{
            for (size_t i; (i = next->fetch_add(1)) < items->size();) {
                const Item& it = (*items)[i];
                @autoreleasepool {
                    bool skip;
                    {
                        std::lock_guard<std::mutex> lk(S.async_mu);
                        skip = S.prewarm_taken.count(it.key.h1) != 0;
                    }
                    if (skip) {
                    } else if (it.store) {
                        ps4gnm_lib_store::Key full;
                        uint32_t stage = 0;
                        id<MTLFunction> fn = nil;
                        bool unused = false; // prepared before play, not used so far: after the others
                        if (ps4gnm_lib_store::Peek(it.key, &full, &stage, &unused)) {
                            if (unused) {
                                std::lock_guard<std::mutex> lk(later->mu);
                                if (warm_prepared) later->entries.push_back({full, stage});
                            } else {
                                fn = ps4gnm_lib_store::Load(full, stage, nullptr);
                            }
                        }
                        if (fn) {
                            std::lock_guard<std::mutex> lk(S.async_mu);
                            if (!S.prewarm_taken.count(full.h1)) S.prewarmed[full.h1] = {full.h2, nil, fn};
                        }
                    } else {
                        NSString* src = [NSString stringWithContentsOfFile:[NSString stringWithUTF8String:it.path.c_str()]
                                                                  encoding:NSUTF8StringEncoding error:nil];
                        const char* c = src ? src.UTF8String : nullptr;
                        const uint64_t mh = c ? Fnv(c, strlen(c)) : 0;
                        id<MTLLibrary> lib = c ? [dev newLibraryWithSource:src options:CompileOptions() error:nil] : nil;
                        if (lib) {
                            std::lock_guard<std::mutex> lk(S.async_mu);
                            if (!S.prewarm_taken.count(mh)) S.prewarmed[mh] = {0, lib, nil};
                        }
                    }
                }
                if (i < n_stored && store_done->fetch_add(1) + 1 == n_stored)
                    fprintf(stderr, "[gnm-draw] shader warm-up: %zu libraries from the store ready in %.2f s\n", n_stored,
                            CFAbsoluteTimeGetCurrent() - t0);
                ps4gnm_compile::g_status.warm_done.fetch_add(1, std::memory_order_relaxed);
                if (done->fetch_add(1) + 1 == items->size())
                    fprintf(stderr, "[gnm-draw] shader warm-up finished: %zu shaders in %.1f s\n", items->size(),
                            CFAbsoluteTimeGetCurrent() - t0);
            }
            // The prepared entries: a new area asks for hundreds in one frame, 0.3 ms each when loaded
            // there. They cost little here (the files stay mapped: 12,600 entries are 31 MB).
            for (;;) {
                std::pair<ps4gnm_lib_store::Key, uint32_t> e;
                size_t left;
                {
                    std::lock_guard<std::mutex> lk(later->mu);
                    if (later->entries.empty()) break;
                    e = later->entries.back();
                    later->entries.pop_back();
                    left = later->entries.size();
                }
                @autoreleasepool {
                    id<MTLFunction> fn = ps4gnm_lib_store::Load(e.first, e.second, nullptr, false);
                    std::lock_guard<std::mutex> lk(S.async_mu);
                    if (fn && !S.prewarm_taken.count(e.first.h1)) S.prewarmed[e.first.h1] = {e.first.h2, nil, fn};
                }
                if (!left)
                    fprintf(stderr, "[gnm-draw] shader warm-up: prepared libraries ready in %.1f s\n",
                            CFAbsoluteTimeGetCurrent() - t0);
            }
        });
    }
}

static id<MTLFunction> NewSpecializedFunction(id<MTLLibrary> lib, NSString* name) {
    if (!lib || !name) return nil;
    MTLFunctionConstantValues* cv = [MTLFunctionConstantValues new];
    NSError* err = nil;
    id<MTLFunction> fn = [lib newFunctionWithName:name constantValues:cv error:&err];
    if (!fn) {
        fn = [lib newFunctionWithName:name];
    }
    return fn;
}

// Applies finished background compilations (called on the submitting thread).
Shader* FinishShader(gcn_shader* sh, gcn_hw_stage hw, uint64_t code_addr, uint64_t key, uint64_t fail_key,
                     bool allow_async, double t0);

void NoteGuestShader(Shader* s, const ps4gnm_shader_cache::Key& key, uint64_t code_addr, const uint32_t ud[16],
                     ps4gnm_guest::Tracer* trace, std::vector<ps4gnm_guest::Id> pool = {});

void DrainAsyncCompiles() {
    // shader side (CP thread); finished pipelines are taken by DrainAsyncPsos (encoder)
    std::vector<State::AsyncLib> libs;
    std::vector<State::AsyncPso> psos;
    std::vector<std::shared_ptr<State::GcnJob>> jobs;
    if (S.async_shaders_ready.load(std::memory_order_acquire) == 0) return;
    {
        std::lock_guard<std::mutex> lk(S.async_mu);
        S.async_shaders_ready.store(0, std::memory_order_relaxed);
        if (S.async_libs_done.empty() && S.async_gcn_done.empty()) return;
        libs.swap(S.async_libs_done);
        jobs.swap(S.async_gcn_done);
    }
    for (auto& j : jobs) {
        S.gcn_pending.erase(j->pend_key);
        S.gcn_pending_prog.erase(j->key);
        if (!j->sh) {
            // The worker read the draw's memory later than the draw (it may hold another draw's
            // sharps by then): translate it again on the CP thread at the next draw, and only
            // give up if that fails too.
            RLog("compile-fail-async", "shader 0x%llx (hw %u) failed to compile on the worker: status %d: %s",
                 (unsigned long long)j->code_addr, j->hw, j->status, j->err.c_str());
            S.async_retry.insert(j->fail_key);
            continue;
        }
        if (Shader* fs = FinishShader(j->sh, j->hw, j->code_addr, j->key, j->fail_key, true, CFAbsoluteTimeGetCurrent())) {
            fs->from_worker = true;
            if (j->cache_store) NoteGuestShader(fs, j->cache_key, j->code_addr, j->ud, &j->trace);
        }
    }
    for (auto& r : libs) {
        auto it = S.libs_pending.find(r.mh);
        if (it == S.libs_pending.end()) continue;
        if (r.lib) S.libs[r.mh] = r.lib;
        for (Shader* sh : it->second) {
            sh->pending = false;
            if (r.lib) sh->fn = NewSpecializedFunction(r.lib, @"main0");
            if (!sh->fn) {
                RLog("msl-fail", "Metal rejected MSL of shader 0x%llx (hw %u): %s", (unsigned long long)sh->code_addr,
                     sh->hw, r.err ? r.err.UTF8String : "no main0");
                S.shader_fail.insert(sh->fail_key);
            }
        }
        S.libs_pending.erase(it);
    }
}

bool UsesStoredFn(const Shader* s);
bool ReplaceStoredFns(const Shader* vs, const Shader* ps);

// Pipelines that build in the background: signalled when done (encoder thread).
std::unordered_map<std::string, dispatch_semaphore_t>& g_pso_sems = *new std::unordered_map<std::string, dispatch_semaphore_t>;

void DrainAsyncPsos() {
    std::vector<State::AsyncPso> psos;
    if (S.async_psos_ready.load(std::memory_order_acquire) == 0) return;
    {
        std::lock_guard<std::mutex> lk(S.async_mu);
        S.async_psos_ready.store(0, std::memory_order_relaxed);
        if (S.async_psos_done.empty()) return;
        psos.swap(S.async_psos_done);
    }
    for (auto& r : psos) {
        S.psos_pending.erase(r.key);
        g_pso_sems.erase(r.key);
        if (!r.pso && (r.retry_vs || r.retry_ps)) {
            // built with a stored function: compile its MSL; the next draw builds the pipeline again
            if (ReplaceStoredFns(r.retry_vs, r.retry_ps)) continue;
        }
        if (!r.pso)
            RLog("pso-fail", "render pipeline failed: %s", r.err ? r.err.UTF8String : "unknown error");
        S.gfx_pipes[r.key] = r.pso;
    }
}

bool StoreMslInDiskCache(uint64_t mh, const char* msl);

// The MSL that is compiled for a translated shader: the recompiler's output after the renderer's
// post-processing (its hash keys the MSL cache, the library store and the pipelines).
std::string FinalMslStr(const char* raw_msl, bool invariant_pos) {
    if (!raw_msl) return {};
    static const bool keep_optnone = getenv("PS4_GNM_KEEP_OPTNONE") != nullptr;
    std::string msl_str = raw_msl;
    if (!keep_optnone) {
        const std::string tag = "[[clang::optnone]] ";
        for (size_t pos; (pos = msl_str.find(tag)) != std::string::npos;) msl_str.erase(pos, tag.size());
    }
    // Vertex positions must be bit-identical between pipelines that draw the same geometry
    // (depth pre-pass followed by a depth-EQUAL pass), like invariant/precise positions on the
    // console: mark the position output invariant (compiled with preserveInvariance).
    if (invariant_pos) {
        const std::string pos = "[[position]]";
        for (size_t at = 0; (at = msl_str.find(pos, at)) != std::string::npos; at += 23)
            msl_str.replace(at, pos.size(), "[[position, invariant]]");
    }
    // a guest loop that never ends would hang the GPU (ps4_gnm_loop_budget.h)
    static const uint32_t budget = [] {
        const char* e = getenv("PS4_GNM_LOOP_BUDGET");
        return e ? (uint32_t)strtoul(e, nullptr, 0) : ps4gnm::kShaderLoopBudget;
    }();
    bool log = false;
    if (@available(macOS 15.0, *)) log = true;
    return ps4gnm::AddLoopBudget(msl_str, budget, log, Fnv(msl_str.data(), msl_str.size()));
}

std::string FinalMsl(const gcn_shader* sh, uint32_t hw) {
    return FinalMslStr(gcn_shader_msl(sh), hw == GCN_HW_VS);
}

// The function a pipeline is built with (encoder thread): the shader's own, or the one compiled
// from MSL after its stored function failed in a pipeline.
id<MTLFunction> PipelineFn(const Shader* s) {
    if (!s) return nil;
    if (s->kjob) return s->kjob->Wait(); // DispatchEncode waited for it already
    if (s->from_store)
        if (auto it = S.fallback_fns.find(s->msl_hash); it != S.fallback_fns.end()) return it->second;
    return s->fn;
}

// True if the shader's pipelines are built with a function loaded from the library store.
bool UsesStoredFn(const Shader* s) {
    return s && s->from_store && !S.fallback_fns.count(s->msl_hash);
}

// The MSL of a capture or expansion shader, as it is compiled.
std::string VariantMsl(const Shader* s) {
    const Shader::VariantOf& of = s->variant_of;
    if (!s->variant_msl.empty() || !of.vs) return s->variant_msl;
    gcn_rectlist_msl m{};
    char err[256] = {0};
    const gcn_status st = of.triangles ? gcn_shader_vertex_params_msl(of.vs->sh, &S.msl, of.locations, of.barycentrics, &m, err, sizeof(err))
                                       : gcn_shader_rectlist_msl(of.vs->sh, &S.msl, &m, err, sizeof(err));
    if (st != GCN_OK) return {};
    std::string msl = ps4gnm_rect::PrepareMsl(of.expand ? m.expand_msl : m.capture_msl, of.expand);
    gcn_rectlist_msl_free(&m);
    return msl;
}

// Compiles a shader's MSL for its pipelines (encoder thread); false if it does not compile.
bool CompileFallbackFn(const Shader* s) {
    ps4gnm_compile::Scope compiling;
    const std::string msl = s->sh ? FinalMsl(s->sh, s->hw) : VariantMsl(s);
    NSError* e = nil;
    const double t0 = CFAbsoluteTimeGetCurrent();
    id<MTLLibrary> lib = [S.dev newLibraryWithSource:@(msl.c_str()) options:CompileOptions() error:&e];
    g_compile.lib_sync.Add((CFAbsoluteTimeGetCurrent() - t0) * 1000.0);
    id<MTLFunction> fn = NewSpecializedFunction(lib, @"main0");
    S.fallback_fns[s->msl_hash] = fn; // nil too: the shader is not retried again
    g_compile.store_fallbacks++;
    if (!fn)
        RLog("msl-fail", "shader 0x%llx: MSL of a failed stored library does not compile: %s",
             (unsigned long long)s->code_addr, e ? e.localizedDescription.UTF8String : "no main0");
    return fn != nil;
}

// One pipeline failed (encoder thread). Of its shaders, those whose pipelines are built with a
// stored function get their MSL compiled instead, and their store entries are deleted and
// reported as one failure toward the store's session circuit breaker
// (ps4gnm_lib_store::ReportPipelineFailure). False if no shader used a stored function (the
// failure is not the store's) or an MSL does not compile; true: build the pipeline again.
bool ReplaceStoredFns(const Shader* vs, const Shader* ps) {
    const bool v = UsesStoredFn(vs), f = UsesStoredFn(ps);
    if (!v && !f) return false;
    ps4gnm_lib_store::ReportPipelineFailure(v ? &vs->lib_key : nullptr, f ? &ps->lib_key : nullptr);
    bool ok = true;
    if (v) ok = CompileFallbackFn(vs) && ok;
    if (f) ok = CompileFallbackFn(ps) && ok;
    return ok;
}

// Second half of shader creation: reflection, MSL post-processing and the Metal library
// (from the cache, the warm-up set, a background compile, or synchronously).
Shader* FinishShader(gcn_shader* sh, gcn_hw_stage hw, uint64_t code_addr, uint64_t key, uint64_t fail_key,
                     bool allow_async, double t0) {
    auto& vec = S.shaders[key];
    Shader* s = new Shader();
    s->sh = sh;
    s->hw = hw;
    s->code_addr = code_addr;
    s->uid = S.next_uid++;
    s->key = key;
    gcn_shader_get_info(sh, &s->info);
    if (s->info.null_image_reads) {
        // translated now or loaded from the shader cache: the translator's own log line is not
        // repeated for a cached shader
        char k[64];
        snprintf(k, sizeof(k), "null-image-%llx-%u", (unsigned long long)code_addr, (unsigned)hw);
        RLog(k, "shader 0x%llx (hw %u): %u image read(s) through a T# loaded at run time read the null image",
             (unsigned long long)code_addr, (unsigned)hw, s->info.null_image_reads);
    }
    if (s->info.zeroed_write_lanes) {
        // known translator gap: v_writelane results are emitted as 0 (see EmitWriteLane)
        char k[64];
        snprintf(k, sizeof(k), "zero-writelane-%llx-%u", (unsigned long long)code_addr, (unsigned)hw);
        RLog(k, "shader 0x%llx (hw %u): %u v_writelane result(s) emitted as 0 (known translator gap)",
             (unsigned long long)code_addr, (unsigned)hw, s->info.zeroed_write_lanes);
    }
    if (s->info.unpredicated_wave_regions || s->info.per_subgroup_lane_ops || s->info.per_lane_ends) {
        // known translator gaps of wave64 compute shaders on 32-wide simdgroups
        char k[64];
        snprintf(k, sizeof(k), "wave64-gap-%llx-%u", (unsigned long long)code_addr, (unsigned)hw);
        RLog(k, "shader 0x%llx (hw %u): %u EXEC-divergent if/loop(s) and %u cross-lane read(s) left per "
                "32-wide subgroup, %u end(s) in divergent code ending only their lanes (known translator gap)",
             (unsigned long long)code_addr, (unsigned)hw, s->info.unpredicated_wave_regions,
             s->info.per_subgroup_lane_ops, s->info.per_lane_ends);
    }
    s->bufs.resize(s->info.num_buffers);
    for (uint32_t i = 0; i < s->info.num_buffers; ++i) gcn_shader_get_buffer(sh, i, &s->bufs[i]);
    s->imgs.resize(s->info.num_images);
    for (uint32_t i = 0; i < s->info.num_images; ++i) gcn_shader_get_image(sh, i, &s->imgs[i]);
    s->samps.resize(s->info.num_samplers);
    for (uint32_t i = 0; i < s->info.num_samplers; ++i) gcn_shader_get_sampler(sh, i, &s->samps[i]);
    s->tables.resize(s->info.num_image_tables);
    for (uint32_t i = 0; i < s->info.num_image_tables; ++i) gcn_shader_get_image_table(sh, i, &s->tables[i]);
    s->attrs.resize(s->info.num_vertex_attribs);
    for (uint32_t i = 0; i < s->info.num_vertex_attribs; ++i)
        gcn_shader_get_vertex_attrib(sh, i, &s->attrs[i]);

    const bool standalone_msl = (hw == GCN_HW_VS && s->info.sw_stage == GCN_SW_VERTEX) ||
                                hw == GCN_HW_PS || hw == GCN_HW_CS;
    if (!standalone_msl) {
        // Multi-stage tessellation (LS, HS, TES) and geometry (ES, GS) shaders emit linked MSL in
        // GetTessPipelines / GetGsPipelines via gcn_compile_tess_shaders_msl / gcn_compile_gs_shaders_msl.
        const double ms = (CFAbsoluteTimeGetCurrent() - t0) * 1000.0;
        g_hitch.shader_ms += ms;
        g_hitch.shaders++;
        RLog("compiled", "compiled %s shader 0x%llx perm %zu: %u bufs %u imgs %u samplers %u attribs%s (%.0f ms)",
             hw == GCN_HW_VS ? "TES" : hw == GCN_HW_GS ? "GS" : hw == GCN_HW_ES ? "ES" :
             hw == GCN_HW_HS ? "HS" : hw == GCN_HW_LS ? "LS" : "??",
             (unsigned long long)code_addr, vec.size(), s->info.num_buffers, s->info.num_images,
             s->info.num_samplers, s->info.num_vertex_attribs,
             s->info.translation_failed ? " [translation incomplete]" : "", ms);
        vec.push_back(s);
        return s;
    }

    // Linking with other stages and RectList shaders need a vertex shader's SPIR-V; those of
    // pixel and compute shaders are not needed again.
    if (hw != GCN_HW_VS) gcn_shader_release_code(sh, 0);
    const std::string msl_str = FinalMsl(sh, hw);
    const char* msl = msl_str.c_str();
    DumpMsl(s, msl);
    s->lib_stage = StoreStage(hw);
    // (the key of a stored text that differs in nothing that is compiled, if there is one)
    bool aliased = false;
    s->lib_key = ps4gnm_lib_store::Resolve(msl, msl_str.size(), s->lib_stage, &aliased);
    if (hw == GCN_HW_VS) s->text_key = aliased ? ps4gnm_lib_store::MakeKey(msl, msl_str.size()) : s->lib_key;
    const uint64_t mh = s->lib_key.h1;
    s->msl_hash = mh;
    s->fail_key = fail_key;
    // The function, in this order: built earlier in the session, made ready by the warm-up, loaded
    // from the library store (about a millisecond, no compiler), compiled from the MSL.
    id<MTLLibrary> lib = nil;
    id<MTLFunction> stored_fn = nil;
    const bool store_on = ps4gnm_lib_store::Enabled(); // false once its circuit breaker tripped
    if (auto fit = S.store_fns.find(mh); store_on && fit != S.store_fns.end()) {
        stored_fn = fit->second;
    } else if (auto lit = S.libs.find(mh); lit != S.libs.end()) {
        lib = lit->second;
    } else {
        {
            std::lock_guard<std::mutex> lk(S.async_mu);
            auto pit = S.prewarmed.find(mh);
            if (pit != S.prewarmed.end()) {
                if (pit->second.fn ? store_on && pit->second.h2 == s->lib_key.h2 : pit->second.lib != nil) {
                    lib = pit->second.lib;
                    stored_fn = pit->second.fn;
                    g_compile.lib_prewarmed++;
                }
                S.prewarmed.erase(pit);
            }
        }
        if (!lib && !stored_fn && s->lib_stage && ps4gnm_lib_store::Has(s->lib_key)) {
            const double ld_t0 = CFAbsoluteTimeGetCurrent();
            stored_fn = ps4gnm_lib_store::Load(s->lib_key, s->lib_stage, nullptr);
            const double ld_ms = (CFAbsoluteTimeGetCurrent() - ld_t0) * 1000.0;
            g_hitch.mtl_ms += ld_ms;
            g_compile.lib_store.Add(ld_ms);
        }
        if (stored_fn) {
            S.store_fns[mh] = stored_fn;
        } else if (lib) {
            S.libs[mh] = lib;
        }
        {
            std::lock_guard<std::mutex> lk(S.async_mu);
            S.prewarm_taken.insert(mh);
        }
        if (lib || stored_fn) {
            char path[1200];
            snprintf(path, sizeof(path), "%s/%016llx.metal", S.msl_cache_dir.c_str(), (unsigned long long)mh);
            ps4gnm_shader_cache::MarkUsed(path);
        }
    }
    bool msl_known = false;
    if (!lib && !stored_fn) msl_known = !StoreMslInDiskCache(mh, msl);
    // MSL compiled in an earlier session is cheap to compile again (Metal's shader cache), so
    // only new shaders are compiled in the background. The same MSL already compiling in the
    // background (another permutation or address of the program, in this session) waits for
    // that compile instead of compiling it again inside the frame.
    const bool compiling = !lib && !stored_fn && S.libs_pending.count(mh) != 0;
    if (!lib && !stored_fn && allow_async && S.async_compile && (!msl_known || compiling)) {
        // Compile the Metal library in the background; draws using this shader are skipped
        // until it is ready instead of stalling the frame (a cold Metal compile can take
        // 100+ ms per shader, and new areas bring dozens at once).
        s->pending = true;
        s->live_lib = true;
        auto& waiters = S.libs_pending[mh];
        const bool first = waiters.empty();
        waiters.push_back(s);
        if (first) {
            g_compile.lib_async++;
            auto done = [mh](id<MTLLibrary> l, NSString* err) {
                std::lock_guard<std::mutex> lk(S.async_mu);
                S.async_libs_done.push_back({mh, l, l ? nil : err});
                S.async_shaders_ready.fetch_add(1, std::memory_order_release);
            };
            if (S.kernels) {
                // the shared compile queue: bounded, behind the kernels dispatches wait for
                bool started = false;
                auto job = S.kernels->Start(mh, msl_str, &started, ps4gnm_kernels::Compiler::kDraw,
                                            [done](const ps4gnm_kernels::Job& j) {
                                                id<MTLLibrary> l = j.Library();
                                                done(l, l ? nil : @(j.Error().c_str()));
                                            });
                // compiled before in this session (a failed library is not cached in S.libs):
                // the waiters take that result (the job of an MSL is never in flight here,
                // libs_pending holds its waiters until it is done)
                if (!started && job->Done()) {
                    done(job->Library(), job->Library() ? nil : @(job->Error().c_str()));
                } else if (!started) {
                    // not expected (see above); its draws would wait for a callback that never comes
                    RLog("msl-fail", "shader MSL %016llx: compile job of another caller still in flight; draws skipped",
                         (unsigned long long)mh);
                }
            } else {
                ps4gnm_compile::Begin();
                [S.dev newLibraryWithSource:[NSString stringWithUTF8String:msl]
                                    options:CompileOptions()
                          completionHandler:^(id<MTLLibrary> l, NSError* e) {
                              ps4gnm_compile::End();
                              done(l, l ? nil : e.localizedDescription);
                          }];
            }
        }
    } else if (!lib && !stored_fn && hw == GCN_HW_CS && S.kernels) {
        // A dispatch is not optional (later passes read its results), so it is not skipped
        // while its kernel compiles: the compile starts here, and the encoder waits for it when
        // it reaches the dispatch. The CP thread goes on with the command stream meanwhile, and
        // kernels met before the encoder catches up compile in parallel.
        s->live_lib = true;
        s->kjob = S.kernels->Start(mh, msl_str);
        if (s->kjob->Done() && !s->kjob->Wait()) {
            // the same MSL failed before in this session
            RLog("msl-fail", "Metal rejected MSL of shader 0x%llx (hw %u): %s", (unsigned long long)code_addr, hw,
                 s->kjob->Error().c_str());
            gcn_shader_destroy(sh);
            delete s;
            S.shader_fail.insert(fail_key);
            return nullptr;
        }
    } else if (!lib && !stored_fn) {
        NSError* e = nil;
        s->live_lib = true;
        ps4gnm_compile::Scope in_frame;
        const double mtl_t0 = CFAbsoluteTimeGetCurrent();
        lib = [S.dev newLibraryWithSource:[NSString stringWithUTF8String:msl] options:CompileOptions() error:&e];
        g_hitch.mtl_ms += (CFAbsoluteTimeGetCurrent() - mtl_t0) * 1000.0;
        g_compile.lib_sync.Add((CFAbsoluteTimeGetCurrent() - mtl_t0) * 1000.0);
        if (!lib) {
            RLog("msl-fail", "Metal rejected MSL of shader 0x%llx (hw %u): %s",
                 (unsigned long long)code_addr, hw, e.localizedDescription.UTF8String);
            gcn_shader_destroy(sh);
            delete s;
            S.shader_fail.insert(fail_key);
            return nullptr;
        }
        S.libs[mh] = lib;
    }
    if (stored_fn) {
        s->fn = stored_fn;
        s->from_store = true;
    } else if (lib) {
        const double fn_t0 = CFAbsoluteTimeGetCurrent();
        s->fn = NewSpecializedFunction(lib, @"main0");
        g_hitch.fn_ms += (CFAbsoluteTimeGetCurrent() - fn_t0) * 1000.0;
    }
    if (!s->fn && !s->pending && !s->kjob) {
        RLog("msl-fail", "shader 0x%llx: no main0", (unsigned long long)code_addr);
        gcn_shader_destroy(sh);
        delete s;
        S.shader_fail.insert(fail_key);
        return nullptr;
    }
    const double ms = (CFAbsoluteTimeGetCurrent() - t0) * 1000.0;
    g_hitch.shader_ms += ms;
    g_hitch.shaders++;
    RLog("compiled", "compiled %s shader 0x%llx perm %zu: %u bufs %u imgs %u samplers %u attribs%s "
                     "(%.0f ms)",
         hw == GCN_HW_VS ? "VS" : hw == GCN_HW_PS ? "PS" : hw == GCN_HW_CS ? "CS" : "??",
         (unsigned long long)code_addr, vec.size(), s->info.num_buffers, s->info.num_images,
         s->info.num_samplers, s->info.num_vertex_attribs,
         s->info.translation_failed ? " [translation incomplete]" : "", ms);
    if (s->info.fetch_shader_inlined) {
        // a VS whose vertex V#s Metal's vertex fetch cannot read (stride, address or format):
        // its fetch shader's loads run in the shader (gcn Translator::EmitFetch)
        // (RLog counts them: "(xN)" on the powers of two)
        const uint32_t why = s->info.fetch_inline_reason & 7;
        // counted per reason (RLog's "(xN)"): one key per combination
        static const char* const kKeys[8] = {"fetch-inlined", "fetch-inlined-s", "fetch-inlined-a", "fetch-inlined-sa",
                                             "fetch-inlined-f", "fetch-inlined-sf", "fetch-inlined-af",
                                             "fetch-inlined-saf"};
        RLog(kKeys[why], "VS 0x%llx perm %zu reads its vertices in the shader (fetch shader inlined): attribute "
             "%u has %s%s%s", (unsigned long long)code_addr, vec.size(), s->info.fetch_inline_attrib,
             why & GCN_FETCH_INLINE_STRIDE ? "[stride not a multiple of 4]" : "",
             why & GCN_FETCH_INLINE_ADDRESS ? "[address not a multiple of 4]" : "",
             why & GCN_FETCH_INLINE_FORMAT ? "[no Metal vertex format]" : "");
    }
    vec.push_back(s);
    return s;
}

// The hash of the specialization a shader was translated for (over every slot).
uint64_t SpecOf(const gcn_shader* sh) {
    uint64_t all[GCN_STAGE_RESOURCE_MASK_WORDS];
    for (uint64_t& w : all) w = ~0ull;
    return gcn_shader_spec_hash(sh, all);
}

// Records a shader that was just made by what the game says it is (ps4_gnm_guest_record.h). key: of the
// translation cache. trace: the guest memory its translation read, or nullptr if it came from the cache: a
// shader not recorded yet is then translated again in the background, which counts if it gives the same text.
void NoteGuestShader(Shader* s, const ps4gnm_shader_cache::Key& key, uint64_t code_addr, const uint32_t ud[16],
                     ps4gnm_guest::Tracer* trace, std::vector<ps4gnm_guest::Id> pool) {
    namespace pg = ps4gnm_guest;
    if (!s || !s->sh || !g_guest.Enabled() || !pg::Covered(key.hw, key.sw)) return;
    pg::Shader g;
    g.code_hash[0] = key.code_hash[0];
    g.code_hash[1] = key.code_hash[1];
    g.code_size = key.code_size;
    g.rt = key.rt;
    g.rt.hw_stage = key.hw;
    g.rt.sw_stage = key.sw;
    g.spec = SpecOf(s->sh);
    g.code_addr = code_addr;
    memcpy(g.ud, ud, sizeof(g.ud));
    g.pool = std::move(pool);
    const pg::TextKey text = {s->lib_key.h1, s->lib_key.h2, s->lib_key.len, s->lib_stage};
    for (g.alt = 0; g.alt < 16; ++g.alt) {
        g.id = pg::ShaderId(g.code_hash, g.code_size, g.rt, g.spec, g.alt);
        pg::TextKey t;
        if (!g_guest.Text(g.id, &t) || t.stage == pg::kFailed || (t.h1 == text.h1 && t.h2 == text.h2)) break;
    }
    if (s->live_lib) ReportLive("library", s->msl_hash, g_guest.Nearest(g));
    s->guest = g.id;
    g_guest.SetText(g.id, text);
    g_guest.Used('s', g.id);
    if (g_guest.Known(g.id)) return;
    const auto code_of = [](const pg::Shader& x, gcn_read_guest_fn read, std::vector<uint8_t>* out) {
        out->resize(x.code_size);
        return read(S.ctx, x.code_addr, out->data(), out->size());
    };
    if (trace) {
        std::vector<uint8_t> code;
        if (trace->over || !code_of(g, ReadGuest, &code)) return;
        g.reads = trace->Take(g.code_addr, g.code_size);
        g_guest.Add(g, code.data(), code.size());
        return;
    }
    // the copy through the kernel fails where the game has unmapped the memory meanwhile
    static const gcn_read_guest_fn later = [](void* c, uint64_t addr, void* dst, uint64_t size) {
        GuestContext* ctx = (GuestContext*)c;
        if (!ctx || !ctx->mem_base || addr == 0 || addr >= ctx->mem_size || size > ctx->mem_size - addr) return false;
        mach_vm_size_t got = 0;
        return mach_vm_read_overwrite(mach_task_self(), (mach_vm_address_t)(ctx->mem_base + addr), size,
                                      (mach_vm_address_t)dst, &got) == KERN_SUCCESS && got == size;
    };
    static dispatch_queue_t q = dispatch_queue_create(
        "ps4.gnm.guest_record", dispatch_queue_attr_make_with_qos_class(DISPATCH_QUEUE_SERIAL, QOS_CLASS_UTILITY, 0));
    const auto job = std::make_shared<pg::Shader>(std::move(g));
    dispatch_async(q, ^{
        pg::Tracer tr;
        tr.read = later;
        tr.ctx = S.ctx;
        gcn_compile_desc d = ShaderCompileDesc((gcn_hw_stage)job->rt.hw_stage, (gcn_sw_stage)job->rt.sw_stage, job->rt,
                                               job->code_addr, job->ud, true);
        d.read_guest = pg::Tracer::Fn;
        d.read_ctx = &tr;
        gcn_shader* sh = nullptr;
        char err[128] = {0};
        std::vector<uint8_t> code;
        if (gcn_compile(&d, &sh, err, sizeof(err)) == GCN_OK && sh && !tr.over && code_of(*job, later, &code)) {
            const std::string msl = FinalMsl(sh, job->rt.hw_stage);
            const ps4gnm_lib_store::Key k = ps4gnm_lib_store::Resolve(msl.data(), msl.size(), text.stage);
            if (k.h1 == text.h1 && k.h2 == text.h2) {
                job->reads = tr.Take(job->code_addr, job->code_size);
                g_guest.Add(*job, code.data(), code.size());
            }
        }
        if (sh) gcn_shader_destroy(sh);
    });
}

// A pipeline of recorded shaders, for the record (encoder thread); no id: not all of them are.
ps4gnm_guest::Pipeline GuestPipeline(char kind, const Shader* vs, const Shader* ps, const void* rest, size_t n) {
    ps4gnm_guest::Pipeline p;
    if (!vs || !vs->guest || (ps && !ps->guest)) return p;
    p.kind = kind;
    p.vs = vs->guest;
    if (ps) p.ps = ps->guest;
    p.rest.assign((const char*)rest, n);
    p.id = ps4gnm_guest::PipelineId(kind, p.vs, p.ps, rest, n);
    return p;
}

// When the pipeline is asked for (encoder thread): one that still builds at the quit is prepared by the next
// start.
void NoteGuestPipeline(const ps4gnm_guest::Pipeline& p) {
    if (!p.id) return;
    g_guest.AddPipeline(p);
    g_guest.Used('p', p.id);
}

// Identifies the program currently stored at a shader address. Games reuse shader memory for
// different programs (e.g. when they switch render paths), so the address alone is not a key.
// Compiled PS4 shaders start with "s_mov_b32 vcc_hi, <offset>" pointing at the OrbShdr binary
// info, which holds the shader hash; other code is identified by its first 64 bytes.
uint64_t CodeSignature(uint64_t code_addr) {
    uint32_t head[2];
    if (!ReadGuest(S.ctx, code_addr, head, sizeof(head))) return 0;
    if (head[0] == 0xBEEB03FFu) {
        uint32_t size = 0;
        uint64_t hash = 0;
        if (gcn_find_binary_info(ReadGuest, S.ctx, code_addr, &size, &hash) && hash)
            return hash ^ ((uint64_t)size << 32);
    }
    uint8_t prefix[64];
    if (!ReadGuest(S.ctx, code_addr, prefix, sizeof(prefix))) return 0;
    return Fnv(prefix, sizeof(prefix));
}

// A PS Z export only reaches a bound depth surface (DB ignores it when depth/stencil testing is
// off). Metal rejects a pipeline whose fragment function writes depth without a depth
// attachment, and keeps rejecting it for that function afterwards, so the export is left out of
// the translation when the draw binds no depth target.
void DropUnboundZExport(gcn_runtime_info& rt, const RenderState& rs) {
    if (!rs.ds.depth_test && !rs.ds.stencil_test) rt.fs.mrtz_mask &= ~1u;
}

gcn_compile_desc ShaderCompileDesc(gcn_hw_stage hw, gcn_sw_stage sw, const gcn_runtime_info& rt,
                                   uint64_t code_addr, const uint32_t ud[16], bool emit_msl) {
    gcn_compile_desc desc{};
    desc.hw_stage = hw;
    desc.sw_stage = sw;
    desc.code_addr = code_addr;
    memcpy(desc.user_data, ud, sizeof(desc.user_data));
    desc.runtime = &rt;
    desc.profile = &S.profile;
    desc.read_guest = ReadGuest;
    desc.read_ctx = S.ctx;
    desc.flags = emit_msl ? GCN_COMPILE_EMIT_MSL : 0;
    desc.msl = &S.msl;
    return desc;
}

// PS4_GNM_FAST_FIT=1: the permutation lookup of a draw first asks gcn_shader_sharps_fit whether the
// program's last permutation fits (ps4_gnm_fast_fit.h); anything but a yes takes the full lookup.
// PS4_GNM_FAST_FIT_CHECK=<n>: every n-th yes is checked with the full lookup, which then counts.
ps4gnm::FastFitCounts g_fast_fit, g_flat_simple; // (g_flat_simple: PS4_GNM_FLAT_FAST=2, BuildFlat)
const bool g_fast_fit_on = [] {
    const char* v = getenv("PS4_GNM_FAST_FIT");
    if (!v || v[0] != '1') return false;
    const bool linked = gcn_shader_sharps_fit(nullptr, nullptr, 0) != -2;
    fprintf(stderr, "[gnm-draw] PS4_GNM_FAST_FIT: %s\n", linked ? "on" : "not linked in (gcn_fit), off");
    return linked;
}();
const uint32_t g_fast_fit_check = [] {
    const char* v = getenv("PS4_GNM_FAST_FIT_CHECK");
    return v ? (uint32_t)strtoul(v, nullptr, 10) : 0u;
}();

Shader* GetShader(gcn_hw_stage hw, gcn_sw_stage sw, const gcn_runtime_info& rt, uint64_t code_addr,
                  const uint32_t ud[16], bool allow_async = false) {
    if (code_addr == 0 || code_addr >= S.ctx->mem_size) return nullptr;
    const uint64_t sig = CodeSignature(code_addr);
    const uint64_t sw_tag = (hw == GCN_HW_VS && sw == GCN_SW_TESS_EVAL) ? (1ull << 57) : 0ull;
    const uint64_t key = Fnv(&sig, sizeof(sig), code_addr ^ ((uint64_t)hw << 58) ^ sw_tag);
    auto& vec = S.shaders[key];
    const int fi = hw == GCN_HW_VS ? 0 : hw == GCN_HW_PS ? 1 : hw == GCN_HW_CS ? 2 :
                   hw == GCN_HW_GS ? 3 : hw == GCN_HW_ES ? 4 : hw == GCN_HW_HS ? 5 :
                   hw == GCN_HW_LS ? 6 : -1;
    if (fi >= 0) S.flat_from[fi] = nullptr;
    if (!vec.empty()) {
        // The lookup builds the draw's specialization from list[0]: a permutation translated on
        // this thread from the draw's own memory, not one from the worker (see from_worker).
        const uint32_t n = (uint32_t)std::min<size_t>(vec.size(), 64);
        uint32_t base = 0;
        while (base + 1 < n && vec[base]->from_worker) ++base;
        const gcn_shader* list[64];
        uint32_t order[64];
        order[0] = base;
        for (uint32_t i = 0, k = 1; i < n; ++i)
            if (i != base) order[k++] = i;
        for (uint32_t i = 0; i < n; ++i) list[i] = vec[order[i]]->sh;
        int hit;
        if (fi >= 0) {
            // walk the pointer chains once: the flattened user data serves the check here and
            // the binding of the draw
            BuildFlat(vec[base], ud, &S.flat_scratch[fi], &S.flat_reads[fi]);
            S.flat_from[fi] = vec[base];
            const bool fast = g_fast_fit_on;
            const bool quick = fast && vec[base]->fast_fit.SameState(rt) &&
                               gcn_shader_sharps_fit(vec[base]->sh, S.flat_scratch[fi].data(),
                                                     S.flat_scratch[fi].size()) == 1;
            const bool check = quick && g_fast_fit_check &&
                               g_fast_fit.fit.load(std::memory_order_relaxed) % g_fast_fit_check == 0;
            if (quick) g_fast_fit.fit.fetch_add(1, std::memory_order_relaxed);
            if (quick && !check) {
                hit = 0;
            } else {
                hit = GmCpGuarded([&](gcn_read_guest_fn read) {
                    return gcn_shader_find_compatible_flat(list, n, ud, S.flat_scratch[fi].data(),
                                                           S.flat_scratch[fi].size(), &rt, read, S.ctx);
                });
                if (fast) g_fast_fit.full.fetch_add(1, std::memory_order_relaxed);
                if (fast && hit == 0) vec[base]->fast_fit.Fitted(rt);
                if (check) {
                    g_fast_fit.checked.fetch_add(1, std::memory_order_relaxed);
                    if (hit != 0 && g_fast_fit.differ.fetch_add(1, std::memory_order_relaxed) < 16)
                        fprintf(stderr, "[gnm-draw] fast fit: shader 0x%llx (hw %u): quick yes, full lookup %d of %u\n",
                                (unsigned long long)code_addr, hw, hit, n);
                }
            }
        } else {
            hit = GmCpGuarded([&](gcn_read_guest_fn read) {
                return gcn_shader_find_compatible(list, n, ud, &rt, read, S.ctx);
            });
        }
        if (hit >= 0) {
            Shader* found = vec[order[hit]];
            // looked at first (and used as the base) by the next draw
            if (!found->from_worker) std::swap(vec[0], vec[order[hit]]);
            return found;
        }
        static std::set<uint64_t>& explained = *new std::set<uint64_t>; // once per program and count
        // PS4_GNM_EXPLAIN=<shader address>: explain every miss of that program
        static const uint64_t explain_addr = [] {
            const char* e = getenv("PS4_GNM_EXPLAIN");
            return e ? strtoull(e, nullptr, 0) : 0ull;
        }();
        if ((explain_addr && code_addr == explain_addr) ||
            ((n == 8 || n == 16 || n == 32 || n == 47) && explained.insert(key * 64 + n).second)) {
            // Many permutations of one program: say why the first and the latest do not fit.
            char why0[4096], why1[4096];
            gcn_shader_explain_mismatch(vec[base]->sh, ud, &rt, ReadGuest, S.ctx, why0, sizeof(why0));
            gcn_shader_explain_mismatch(vec[n - 1]->sh, ud, &rt, ReadGuest, S.ctx, why1, sizeof(why1));
            fprintf(stderr, "[gnm-draw] shader 0x%llx (hw %u) has %u permutations; no fit: base %u%s: %s; latest%s: %s\n",
                    (unsigned long long)code_addr, hw, n, base, vec[base]->from_worker ? " (worker)" : "", why0,
                    vec[n - 1]->from_worker ? " (worker)" : "", why1);
        }
    }
    const uint64_t fail_key = Fnv(&rt, sizeof(rt), key * 1000003ull);
    if (S.shader_fail.count(fail_key)) return nullptr;
    if (vec.size() >= 48) {
        RLog("perm", "too many permutations for shader 0x%llx stage %u", (unsigned long long)code_addr, hw);
        return nullptr;
    }

    // A translation of this permutation is already in flight.
    const uint64_t pend_key = Fnv(ud, 64, Fnv(&rt, sizeof(rt), key));
    if (allow_async && S.async_compile && S.gcn_pending.count(pend_key)) return &S.pending_shader;

    // Persistent translation cache: a permutation translated in an earlier session that is
    // compatible with this draw replaces the translation (synchronously, it is cheap).
    const bool emit_msl = (hw == GCN_HW_VS && sw == GCN_SW_VERTEX) || hw == GCN_HW_PS || hw == GCN_HW_CS;
    namespace sc = ps4gnm_shader_cache;
    sc::Key ckey;
    const bool cacheable = emit_msl && sc::Enabled() && sc::MakeKey(hw, sw, rt, code_addr, ReadGuest, S.ctx, &ckey);
    if (cacheable) {
        const double t0 = CFAbsoluteTimeGetCurrent();
        gcn_shader* sh = sc::Lookup(ckey, code_addr, ud, ReadGuest, S.ctx);
        g_hitch.lookup_ms += (CFAbsoluteTimeGetCurrent() - t0) * 1000.0;
        if (sh) {
            if (sc::VerifyMode()) {
                // Debug: the cached shader must equal a fresh translation of this draw.
                static double cache_ms = 0, gcn_ms = 0;
                const double t1 = CFAbsoluteTimeGetCurrent();
                cache_ms += (t1 - t0) * 1000.0;
                const gcn_compile_desc vd = ShaderCompileDesc(hw, sw, rt, code_addr, ud, true);
                char verr[256] = {0};
                gcn_shader* fresh = nullptr;
                std::string why;
                const gcn_status vst = gcn_compile(&vd, &fresh, verr, sizeof(verr));
                gcn_ms += (CFAbsoluteTimeGetCurrent() - t1) * 1000.0;
                if (vst != GCN_OK)
                    why = std::string("fresh translation failed: ") + verr;
                else if (!sc::SameTranslation(sh, fresh, &why))
                    why = "differs in " + why;
                if (fresh) gcn_shader_destroy(fresh);
                if (why.empty())
                    RLog("gcn-cache-verify",
                         "cached %s shader 0x%llx matches a fresh translation (so far: cache %.1f ms, "
                         "translation %.1f ms)",
                         hw == GCN_HW_VS ? "VS" : hw == GCN_HW_PS ? "PS" : hw == GCN_HW_CS ? "CS" : "??",
                         (unsigned long long)code_addr, cache_ms, gcn_ms);
                else
                    fprintf(stderr, "[gnm-draw] gcn cache verify: shader 0x%llx (hw %u): %s\n",
                            (unsigned long long)code_addr, hw, why.c_str());
            }
            Shader* made = FinishShader(sh, hw, code_addr, key, fail_key, allow_async, t0);
            NoteGuestShader(made, ckey, code_addr, ud, nullptr);
            return made;
        }
    }

    // A further permutation of a program is translated here, for this draw. Translated on the
    // worker, Uncharted 4's UI vertex shader got permutations that did not fit the draws that
    // asked for them (buffer stride 12 for a stride 32 draw): one new permutation per draw up to
    // the cap of 48, then its draws were skipped (~60 per frame at the first-boot menu). A
    // translation specializes on sharps read through the draw's pointer chains, in memory the
    // game rewrites per draw, so read later they likely belong to another draw (a copy of the
    // existing permutation's SRT reads did not cover them). New programs, the bulk of a new
    // area, still go to the worker.
    if (allow_async && S.async_compile && vec.empty() && !S.async_retry.count(fail_key)) {
        // One worker translation per program: the draws of a new program differ in user data,
        // and one job per draw (cold cache, a busy first frame) made dozens of permutations from
        // memory read after their draws; none fitted, and Uncharted 4's UI vertex shader hit
        // the cap of 48 ("too many permutations", ~400 skipped draws per frame). The other draws
        // wait for the first translation; further permutations are then made on this thread.
        if (!S.gcn_pending_prog.insert(key).second) return &S.pending_shader;
        // Translate GCN -> MSL on a worker thread (1-2 ms per shader, but new areas bring
        // hundreds at once); draws using it are skipped until the result is applied.
        S.gcn_pending.insert(pend_key);
        auto job = std::make_shared<State::GcnJob>();
        job->hw = hw;
        job->sw = sw;
        job->rt = rt;
        job->code_addr = code_addr;
        memcpy(job->ud, ud, 64);
        job->key = key;
        job->fail_key = fail_key;
        job->pend_key = pend_key;
        job->cache_store = cacheable;
        if (cacheable) job->cache_key = ckey;
        dispatch_async(dispatch_get_global_queue(QOS_CLASS_USER_INITIATED, 0), ^{
            gcn_compile_desc jd = ShaderCompileDesc(job->hw, job->sw, job->rt, job->code_addr, job->ud, true);
            job->trace.read = jd.read_guest;
            job->trace.ctx = jd.read_ctx;
            jd.read_guest = ps4gnm_guest::Tracer::Fn;
            jd.read_ctx = &job->trace;
            char jerr[1024] = {0};
            gcn_status st = gcn_compile(&jd, &job->sh, jerr, sizeof(jerr));
            if (st != GCN_OK) {
                if (job->sh) gcn_shader_destroy(job->sh);
                job->sh = nullptr;
                job->err = jerr;
                job->status = (int)st;
            } else if (job->cache_store) {
                ps4gnm_shader_cache::Store(job->cache_key, job->sh);
            }
            std::lock_guard<std::mutex> lk(S.async_mu);
            S.async_gcn_done.push_back(job);
            S.async_shaders_ready.fetch_add(1, std::memory_order_release);
        });
        return &S.pending_shader;
    }

    gcn_compile_desc d = ShaderCompileDesc(hw, sw, rt, code_addr, ud, emit_msl);
    const gcn_shader* pool[48]; // the cap on permutations above
    std::vector<ps4gnm_guest::Id> pool_ids;
    for (const Shader* p : vec) {
        pool[d.pool_count++] = p->sh;
        pool_ids.push_back(p->guest);
    }
    d.pool = sc::VerifyMode() ? nullptr : pool; // a fresh translation there has no pool
    ps4gnm_guest::Tracer trace;
    if (cacheable) {
        trace.read = d.read_guest;
        trace.ctx = d.read_ctx;
        d.read_guest = ps4gnm_guest::Tracer::Fn;
        d.read_ctx = &trace;
    }
    char err[1024] = {0};
    gcn_shader* sh = nullptr;
    const double t0 = CFAbsoluteTimeGetCurrent();
    const gcn_status st = gcn_compile(&d, &sh, err, sizeof(err));
    g_hitch.gcn_ms += (CFAbsoluteTimeGetCurrent() - t0) * 1000.0;
    if (st != GCN_OK) {
        RLog("compile-fail", "shader 0x%llx (hw %u) failed to compile: status %d: %s",
             (unsigned long long)code_addr, hw, (int)st, err);
        if (sh) gcn_shader_destroy(sh);
        S.shader_fail.insert(fail_key);
        return nullptr;
    }
    if (cacheable) sc::Store(ckey, sh);
    Shader* made = FinishShader(sh, hw, code_addr, key, fail_key, allow_async, t0);
    if (cacheable) NoteGuestShader(made, ckey, code_addr, ud, &trace, std::move(pool_ids));
    return made;
}


// The function of a RectList variant (lib_key and lib_stage set) from the library store, as
// FinishShader gets a translated shader's: loaded earlier in the session (many vertex shaders share
// one expansion), made ready by the warm-up, or loaded now. nil: it has no entry. CP thread.
static id<MTLFunction> StoredVariantFn(const Shader* s) {
    if (!ps4gnm_lib_store::Enabled()) return nil;
    if (auto it = S.store_fns.find(s->msl_hash); it != S.store_fns.end()) return it->second;
    id<MTLFunction> fn = nil;
    {
        std::lock_guard<std::mutex> lk(S.async_mu);
        S.prewarm_taken.insert(s->msl_hash);
        if (auto it = S.prewarmed.find(s->msl_hash); it != S.prewarmed.end()) {
            if (it->second.fn && it->second.h2 == s->lib_key.h2) {
                fn = it->second.fn;
                g_compile.lib_prewarmed++;
            }
            S.prewarmed.erase(it);
        }
    }
    if (!fn && ps4gnm_lib_store::Has(s->lib_key)) {
        const double t0 = CFAbsoluteTimeGetCurrent();
        fn = ps4gnm_lib_store::Load(s->lib_key, s->lib_stage, nullptr);
        const double ms = (CFAbsoluteTimeGetCurrent() - t0) * 1000.0;
        g_hitch.mtl_ms += ms;
        g_compile.lib_store.Add(ms);
    }
    if (fn) S.store_fns[s->msl_hash] = fn;
    return fn;
}

// A RectList vertex shader of `vs` without its function yet (StartRectListShader, StoredVariant).
static Shader* NewVariant(const Shader::RectList* r, const Shader* vs, const ps4gnm_lib_store::Key& lib_key, bool expand,
                          uint64_t locations, uint32_t barycentrics) {
    Shader* s = new Shader();
    s->hw = GCN_HW_VS;
    s->code_addr = vs->code_addr;
    s->uid = S.next_uid++;
    s->lib_stage = ps4gnm_lib_store::kVertex; // their pipelines put them into the store
    s->lib_key = lib_key;
    s->msl_hash = s->lib_key.h1;
    if (vs->guest && g_guest.Enabled()) {
        ps4gnm_guest::Variant v;
        v.base = vs->guest;
        v.expand = expand;
        v.triangles = r->triangles;
        v.locations = locations;
        v.barycentrics = barycentrics;
        v.id = s->guest = ps4gnm_guest::VariantId(v.base, v.expand, v.triangles, v.locations, v.barycentrics);
        g_guest.AddVariant(v);
        g_guest.SetText(v.id, {s->lib_key.h1, s->lib_key.h2, s->lib_key.len, s->lib_stage});
        g_guest.Used('s', v.id);
    }
    return s;
}

// One of the two RectList vertex shaders of the VS at code_addr (capture, or expansion if
// `expand`), its Metal library from the library store or compiling in the background
// (ps4gnm_rect::CompileLibrary). The
// completion runs after RectListShaders has returned: it only reaches the heap objects r and the
// returned Shader, never this function's or its caller's stack.
// locations, barycentrics: VertexParamShaders'.
static Shader* StartRectListShader(Shader::RectList* r, const Shader* vs, const char* src, bool expand,
                                   uint64_t locations = 0, uint32_t barycentrics = 0) {
    const uint64_t code_addr = vs->code_addr;
    const std::string msl = ps4gnm_rect::PrepareMsl(src, expand);
    const ps4gnm_lib_store::Key lib_key = ps4gnm_lib_store::Resolve(msl.data(), msl.size(), ps4gnm_lib_store::kVertex);
    Shader* s = NewVariant(r, vs, lib_key, expand, locations, barycentrics);
    DumpMsl(s, msl.c_str());
    s->fn = StoredVariantFn(s);
    if (s->fn) {
        s->from_store = true;
        s->variant_msl = msl;
        r->compiling.fetch_sub(1, std::memory_order_release);
        return s;
    }
    s->pending = true;
    g_compile.lib_async++;
    ReportLive("library", s->msl_hash, expand ? "an expansion vertex shader" : "a capture vertex shader");
    StoreMslInDiskCache(s->msl_hash, msl.c_str()); // (PrepareTexts: a library lost in this session)
    if (S.async_compile)
        ps4gnm_rect::CompileLibrary(S.dev, msl, &s->fn, &s->pending, r, code_addr, expand);
    else
        ps4gnm_rect::CompileLibraryNow(S.dev, msl, &s->fn, &s->pending, r, code_addr, expand);
    return s;
}

// The capture or expansion shader of `vs` whose text's key is known, without the text; nullptr if its library is
// not in the store.
static Shader* StoredVariant(Shader::RectList* r, const Shader* vs, const ps4gnm_expansions::Text& text, bool expand,
                             uint64_t locations, uint32_t barycentrics) {
    static const bool dumps = getenv("PS4_GNM_MSL_DUMP") != nullptr; // wants the text
    const ps4gnm_lib_store::Key key{text.h1, text.h2, (uint32_t)text.len};
    if (dumps || (!S.store_fns.count(key.h1) && !ps4gnm_lib_store::Has(key))) return nullptr;
    Shader* s = NewVariant(r, vs, key, expand, locations, barycentrics);
    s->fn = StoredVariantFn(s);
    if (!s->fn) {
        delete s;
        return nullptr;
    }
    s->from_store = true;
    s->variant_of = {vs, locations, barycentrics, r->triangles, expand};
    return s;
}

// PS4_GNM_EXPANSIONS=check: makes a pair that was taken as known, in the background, and compares.
// (by value: a block would keep a reference, not what it refers to)
static void CheckExpansion(const Shader* vs, const ps4gnm_expansions::Key k, const ps4gnm_expansions::Pair known) {
    static dispatch_queue_t q = dispatch_queue_create(
        "ps4.gnm.expansions", dispatch_queue_attr_make_with_qos_class(DISPATCH_QUEUE_SERIAL, QOS_CLASS_UTILITY, 0));
    dispatch_async(q, ^{
        gcn_rectlist_msl m{};
        char err[256] = {0};
        const gcn_status st = k.triangles ? gcn_shader_vertex_params_msl(vs->sh, &S.msl, k.locations, k.barycentrics, &m, err, sizeof(err))
                                          : gcn_shader_rectlist_msl(vs->sh, &S.msl, &m, err, sizeof(err));
        ps4gnm_expansions::Pair p;
        if (st == GCN_OK) {
            const auto text = [](const char* src, bool expand) {
                const std::string msl = ps4gnm_rect::PrepareMsl(src, expand);
                const ps4gnm_lib_store::Key t = ps4gnm_lib_store::Resolve(msl.data(), msl.size(), ps4gnm_lib_store::kVertex);
                return ps4gnm_expansions::Text{t.h1, t.h2, t.len};
            };
            p = {text(m.capture_msl, false), text(m.expand_msl, true), m.vertex_stride, m.capture_buffer, m.params_buffer};
            gcn_rectlist_msl_free(&m);
        }
        g_expansion_stats.checked++;
        if (st == GCN_OK && p == known) return;
        // (a text alone may differ: of two that compile to the same code, the store has had either)
        if (g_expansion_stats.different++ < 16)
            fprintf(stderr, "[gnm-draw] VS 0x%llx: the expansion (triangles %u) known from an earlier session is not the one made now: capture "
                            "%016llx %016llx, expansion %016llx %016llx, stride %u %u, slots %u %u, %u %u %s\n",
                    (unsigned long long)vs->code_addr, k.triangles, (unsigned long long)known.capture.h1, (unsigned long long)p.capture.h1,
                    (unsigned long long)known.expand.h1, (unsigned long long)p.expand.h1, known.vertex_stride, p.vertex_stride,
                    known.capture_slot, p.capture_slot, known.params_slot, p.params_slot, st == GCN_OK ? "" : err);
    });
}

// Makes or looks up the pair of `vs` (CP thread); nullptr, and why in err: the shader cannot be expanded.
static Shader::RectList* MakeRectList(const Shader* vs, bool triangles, uint64_t locations, uint32_t barycentrics, char* err,
                                      size_t err_size) {
    namespace x = ps4gnm_expansions;
    const Expansions mode = ExpansionsMode();
    const x::Key key{{vs->text_key.h1, vs->text_key.h2, vs->text_key.len}, locations, barycentrics, triangles};
    auto* r = new Shader::RectList();
    r->triangles = triangles;
    if (x::Pair p; (mode == Expansions::Use || mode == Expansions::Check) && vs->text_key.len && g_expansions.Find(key, &p)) {
        Shader* capture = StoredVariant(r, vs, p.capture, false, locations, barycentrics);
        Shader* expand = capture ? StoredVariant(r, vs, p.expand, true, locations, barycentrics) : nullptr;
        if (expand) {
            r->vertex_stride = p.vertex_stride;
            r->capture_slot = p.capture_slot;
            r->params_slot = p.params_slot;
            r->capture = capture;
            r->expand = expand;
            r->compiling.store(0, std::memory_order_release);
            g_expansion_stats.taken++;
            if (mode == Expansions::Check) CheckExpansion(vs, key, p);
            return r;
        }
        delete capture; // one of the libraries is gone: from the text, then
    }
    const uint64_t t0 = ps4_hitch_now_ns();
    gcn_rectlist_msl m{};
    const gcn_status st = triangles ? gcn_shader_vertex_params_msl(vs->sh, &S.msl, locations, barycentrics, &m, err, err_size)
                                    : gcn_shader_rectlist_msl(vs->sh, &S.msl, &m, err, err_size);
    if (st != GCN_OK) {
        delete r;
        return nullptr;
    }
    r->vertex_stride = m.vertex_stride;
    r->capture_slot = m.capture_buffer;
    r->params_slot = m.params_buffer;
    r->capture = StartRectListShader(r, vs, m.capture_msl, false, locations, barycentrics);
    r->expand = StartRectListShader(r, vs, m.expand_msl, true, locations, barycentrics);
    gcn_rectlist_msl_free(&m);
    g_expansion_stats.made++;
    const uint64_t ns = ps4_hitch_now_ns() - t0;
    g_expansion_stats.made_us += ns / 1000;
    ps4_hitch_add_ns(PS4_HITCH_EXPAND, ns);
    if (mode != Expansions::Off && vs->text_key.len) {
        const auto text = [](const Shader* s) { return x::Text{s->lib_key.h1, s->lib_key.h2, s->lib_key.len}; };
        g_expansions.Put(key, {text(r->capture), text(r->expand), r->vertex_stride, r->capture_slot, r->params_slot});
    }
    return r;
}

// GetShader for a draw. A draw without depth is mostly one the game makes once and keeps the result
// of (a virtual texture page, an atlas tile, a lookup table), so it is never skipped: it waits for
// its shaders here (and for its pipeline in GetGfxPipeline). Depth-tested draws repeat every frame.
Shader* GetDrawShader(gcn_hw_stage hw, gcn_sw_stage sw, const gcn_runtime_info& rt, uint64_t addr, const uint32_t* ud,
                      bool has_depth) {
    Shader* s = GetShader(hw, sw, rt, addr, ud, has_depth);
    while (!has_depth && s && !s->fn && ShaderCompiling(s)) { // compiling for an earlier draw
        usleep(500);
        DrainAsyncCompiles();
        s = GetShader(hw, sw, rt, addr, ud, false);
    }
    return s;
}

// The RectList vertex shaders of `vs` (gcn_shader_rectlist_msl), made once per shader on the CP
// thread. Their Metal libraries compile in the background like any new shader's (a synchronous
// compile stalls the CP thread for tens of ms); draws are skipped until both are ready. The call
// that starts the compiles checks at once whether both are done (it used to skip its draw
// unconditionally), so when Metal finishes both at once (its own cache) that first draw
// is drawn. With PS4_GNM_SYNC_COMPILE=1 they compile here and the first draw is never skipped.
// Returns nullptr (logged once per shader) if the shader cannot be expanded, and sets *pending
// while the libraries compile.
Shader::RectList* RectListShaders(Shader* vs, bool* pending) {
    *pending = false;
    if (vs->rect_failed) return nullptr;
    if (!vs->rect) {
        // (VertexParamShaders makes the triangle pairs the same way)
        char err[512] = {0};
        vs->rect = MakeRectList(vs, false, 0, 0, err, sizeof(err));
        if (!vs->rect) {
            RLog("rect-fail", "VS 0x%llx: no RectList variant: %s", (unsigned long long)vs->code_addr, err);
            vs->rect_failed = true;
            return nullptr;
        }
    }
    Shader::RectList* r = vs->rect;
    if (r->compiling.load(std::memory_order_acquire) > 0) {
        *pending = true;
        return nullptr;
    }
    if (r->failed.load(std::memory_order_relaxed)) {
        RLog("rect-fail", "VS 0x%llx: Metal rejected its RectList shaders", (unsigned long long)vs->code_addr);
        vs->rect_failed = true;
        return nullptr;
    }
    return r;
}

// The capture and triangle expansion vertex shaders of `vs` for the pixel shader `ps`, which reads
// parameters per vertex or the I/J barycentrics (gcn_shader_vertex_params_msl); made once per
// VS and set of PS inputs, compiled like RectListShaders'. nullptr (logged once) if the shader
// cannot be expanded; *pending while the libraries compile.
Shader::RectList* VertexParamShaders(Shader* vs, const Shader* ps, bool* pending) {
    *pending = false;
    const uint64_t pv = ps->info.vertex_param_locations;
    const uint32_t bary = ps->info.barycentric_inputs;
    const uint64_t key = Fnv(&bary, sizeof(bary), pv);
    auto [it, made] = vs->tris.try_emplace(key, nullptr);
    if (made) {
        char err[512] = {0};
        it->second = MakeRectList(vs, true, pv, bary, err, sizeof(err));
        if (!it->second) {
            RLog("pv-fail", "VS 0x%llx: no triangle expansion for PS 0x%llx: %s", (unsigned long long)vs->code_addr,
                 (unsigned long long)ps->code_addr, err);
            return nullptr;
        }
    }
    Shader::RectList* r = it->second;
    if (!r) return nullptr;
    if (r->compiling.load(std::memory_order_acquire) > 0) {
        *pending = true;
        return nullptr;
    }
    if (r->failed.load(std::memory_order_relaxed)) {
        RLog("pv-fail", "VS 0x%llx: Metal rejected its triangle expansion", (unsigned long long)vs->code_addr);
        return nullptr;
    }
    return r;
}

// =====================================================================================
// Resource binding (shadPS4 Rasterizer::BindBuffers / BindTextures)
// =====================================================================================
using Stage = GnmStage; // Vertex, Fragment, Compute (indexes the per-stage arrays)

// The state last set on the open render / compute encoder (GnmBackend::EncoderSerial), so that draws and
// dispatches skip identical calls: each is an Objective-C message into the driver, and resource
// bindings also add the resource to the command buffer's list. Reset when the encoder is
// created and by code that sets state on it directly. The objects compared by address are
// alive: the command buffer retains everything bound to its encoders.
struct EncoderState {
    struct Slot {
        const void* p = nullptr;
        NSUInteger off = 0;
        uint32_t gen = 0;
    };
    uint64_t enc = 0; // GnmBackend::EncoderSerial of the encoder described (0: none)
    uint32_t gen = 1; // slots of other generations are unknown
    Slot buf[3][31], tex[3][128], samp[3][16];
    Slot pso, dss;
    using Fixed = GnmFixedState; // fixed-function state of a render encoder
    Fixed fixed;
    uint32_t fixed_gen = 0;
    bool fixed_stencil = false; // fixed.stencil_ref is set
    struct Used {
        const void* p;
        uint32_t how;
    } used[32];
    uint32_t n_used = 0;

    void Reset(uint64_t serial) {
        enc = serial;
        ++gen;
        n_used = 0;
    }
    bool Tracks(uint64_t serial) const { return serial && serial == enc; }
    // true if the slot already holds p; records p otherwise
    bool Same(Slot& sl, const void* p) {
        if (sl.gen == gen && sl.p == p) return true;
        sl.p = p;
        sl.gen = gen;
        return false;
    }
};
EncoderState g_rstate, g_cstate;

// PS4_GNM_TRI_BATCH=<n> (0: off): the triangle-expanded draws (ps4_gnm_rectlist.h) of a render pass
// are encoded n at a time. Each needs a vertex-to-vertex barrier between its capture, which only
// fills a buffer of its own, and its expansion, which draws; one barrier behind the captures of
// several does for all of them. So such a draw's capture is encoded at once, and the rest of it, what
// the expansion and the pixel shader need, is kept here in draw order until FlushLater: before any
// other draw of the pass (BeginPass), at the end of the encoder, and every n draws. Encoder state.
struct LaterCmds {
    enum class Op : uint8_t { Buffer, Offset, Bytes, Texture, Sampler, Pipeline, DepthStencil, Fixed, Draw };
    struct Cmd {
        Op op;
        GnmStage st;
        uint32_t slot;
        uint32_t n;  // Bytes: how many; Fixed, Draw: index in fixed, draws
        uint64_t off;
        id obj;
    };
    std::vector<Cmd> cmds;
    std::vector<uint8_t> bytes;
    std::vector<std::pair<GnmFixedState, uint32_t>> fixed;
    std::vector<GnmDraw> draws; // non-indexed and direct: no buffers
    uint64_t serial = 0;        // the encoder they are for (GnmBackend::EncoderSerial)

    void Add(Op op, GnmStage st = GnmStage::Vertex, uint32_t slot = 0, id obj = nil, uint64_t off = 0, uint32_t n = 0) {
        cmds.push_back({op, st, slot, n, off, obj});
    }
    void AddBytes(GnmStage st, uint32_t slot, const void* p, size_t n) {
        Add(Op::Bytes, st, slot, nil, bytes.size(), (uint32_t)n);
        bytes.insert(bytes.end(), (const uint8_t*)p, (const uint8_t*)p + n);
    }
    void Clear() {
        cmds.clear();
        bytes.clear();
        fixed.clear();
        draws.clear();
    }
};
LaterCmds g_later;
bool g_later_keep = false; // BeginPass: the draw that asks goes into g_later too

uint32_t TriBatch() {
    static const uint32_t n = [] {
        const char* v = getenv("PS4_GNM_TRI_BATCH");
        return v ? (uint32_t)strtoul(v, nullptr, 10) : 0u;
    }();
    return n;
}

void FlushLater() {
    LaterCmds& l = g_later;
    if (l.cmds.empty()) return;
    if (S.be->OpenEncoder() != GnmEncoder::Render || S.be->EncoderSerial() != l.serial) {
        // what a draw given up after its encoder ended had kept (EndEncoder flushes the others first)
        l.Clear();
        return;
    }
    if (!l.draws.empty()) S.be->Barrier(kGnmStageVertex, kGnmStageVertex, kGnmScopeBuffers);
    for (const LaterCmds::Cmd& c : l.cmds) {
        switch (c.op) {
        case LaterCmds::Op::Buffer: S.be->BindBuffer(c.st, c.slot, (id<MTLBuffer>)c.obj, c.off); break;
        case LaterCmds::Op::Offset: S.be->BindBufferOffset(c.st, c.slot, c.off); break;
        case LaterCmds::Op::Bytes: S.be->BindBytes(c.st, c.slot, l.bytes.data() + c.off, c.n); break;
        case LaterCmds::Op::Texture: S.be->BindTexture(c.st, c.slot, (id<MTLTexture>)c.obj); break;
        case LaterCmds::Op::Sampler: S.be->BindSampler(c.st, c.slot, (id<MTLSamplerState>)c.obj); break;
        case LaterCmds::Op::Pipeline: S.be->SetRenderPipeline((id<MTLRenderPipelineState>)c.obj); break;
        case LaterCmds::Op::DepthStencil: S.be->SetDepthStencil((id<MTLDepthStencilState>)c.obj); break;
        case LaterCmds::Op::Fixed: S.be->SetFixed(l.fixed[c.n].first, l.fixed[c.n].second); break;
        case LaterCmds::Op::Draw: S.be->Draw(l.draws[c.n]); break;
        }
    }
    if (g_rstate.Tracks(l.serial)) { // the expansions' own vertex buffers and pipeline are bound now
        for (uint32_t k = 0; k < 3; ++k) g_rstate.buf[(int)GnmStage::Vertex][k].gen = 0;
        g_rstate.pso.gen = 0;
    }
    l.Clear();
}

constexpr uint32_t kMaxTextureSlots = 128;

struct Binder {
    Stage stage;
    // a Metal 3 compute encoder of the guest memory re-run queue (queue2), which g_cstate does not
    // describe (its object may even reuse the address of a tracked one); nil: the backend's open encoder
    id<MTLComputeCommandEncoder> raw = nil;
    // GnmBackend::EncoderSerial of the encoder this binder was made for: g_rstate / g_cstate describe
    // it only while they were reset with it (an encoder opened later resets them anew). Kept here
    // so that a bind costs no virtual call.
    uint64_t serial = 0;
    GmTextures* textures_out = nullptr;      // records every texture bound
    const GmTextures* textures_in = nullptr; // BindStage binds these instead of looking images up
    LaterCmds* later = nullptr; // what would be bound is kept there instead (a fragment stage's)
    EncoderState* Tracked() const {
        if (raw) return nullptr;
        EncoderState& es = stage == Stage::Compute ? g_cstate : g_rstate;
        return es.Tracks(serial) ? &es : nullptr;
    }
    void Buffer(id<MTLBuffer> b, NSUInteger off, uint32_t slot) {
        if (slot > 30) return;
        if (raw) {
            [raw setBuffer:b offset:off atIndex:slot];
            return;
        }
        if (EncoderState* es = Tracked()) {
            EncoderState::Slot& sl = es->buf[(int)stage][slot];
            if (sl.gen == es->gen && sl.p == (__bridge const void*)b) {
                if (sl.off == off || !b) return;
                sl.off = off;
                if (later) later->Add(LaterCmds::Op::Offset, stage, slot, nil, off);
                else S.be->BindBufferOffset(stage, slot, off);
                return;
            }
            sl.p = (__bridge const void*)b;
            sl.off = off;
            sl.gen = es->gen;
        }
        if (later) later->Add(LaterCmds::Op::Buffer, stage, slot, b, off);
        else S.be->BindBuffer(stage, slot, b, off);
    }
    // Residency (+ hazard tracking on Metal 3) of a resource reached through an argument buffer.
    void Use(id<MTLResource> b, bool written) {
        if (raw) { // queue2 encoders are compute encoders
            [raw useResource:b usage:written ? (MTLResourceUsageRead | MTLResourceUsageWrite) : MTLResourceUsageRead];
            return;
        }
        if (EncoderState* es = Tracked()) {
            // MTLResourceUsageRead (1) or Read | Write (3), and the stage
            const uint32_t how = (written ? 3u : 1u) | ((uint32_t)stage << 8);
            for (uint32_t i = 0; i < es->n_used; ++i)
                if (es->used[i].p == (__bridge const void*)b && es->used[i].how == how) return;
            if (es->n_used < 32) es->used[es->n_used++] = {(__bridge const void*)b, how};
        }
        S.be->UseResource(stage, b, written);
    }
    void Bytes(const void* p, size_t n, uint32_t slot) {
        if (slot > 30) return;
        if (EncoderState* es = Tracked()) es->buf[(int)stage][slot].gen = 0; // replaced by the bytes
        if (n > 4096) {
            id<MTLBuffer> b;
            size_t off;
            void* ptr;
            if (!S.arena.Alloc(S.dev, n, 256, &b, &off, &ptr)) return;
            memcpy(ptr, p, n);
            Buffer(b, off, slot);
            return;
        }
        if (raw) [raw setBytes:p length:n atIndex:slot];
        else if (later) later->AddBytes(stage, slot, p, n);
        else S.be->BindBytes(stage, slot, p, n);
    }
    // A texture past Metal's slots: entry `index` of the stage's argument buffer. textures_out
    // keeps it as slot kMaxTextureSlots + index.
    void ArgTexture(id<MTLTexture> t, uint32_t index, std::vector<uint64_t>& argtab) {
        if (index >= argtab.size()) return;
        if (textures_out) textures_out->push_back({kMaxTextureSlots + index, t});
        argtab[index] = t ? t.gpuResourceID._impl : 0;
        if (t) Use(t, false);
    }
    void Texture(id<MTLTexture> t, uint32_t slot) {
        if (slot >= kMaxTextureSlots) return;
        if (textures_out) textures_out->push_back({slot, t});
        if (raw) {
            [raw setTexture:t atIndex:slot];
            return;
        }
        if (EncoderState* es = Tracked(); es && es->Same(es->tex[(int)stage][slot], (__bridge const void*)t)) return;
        if (later) later->Add(LaterCmds::Op::Texture, stage, slot, t);
        else S.be->BindTexture(stage, slot, t);
    }
    void Sampler(id<MTLSamplerState> s, uint32_t slot) {
        if (slot > 15) return;
        if (raw) {
            [raw setSamplerState:s atIndex:slot];
            return;
        }
        if (EncoderState* es = Tracked(); es && es->Same(es->samp[(int)stage][slot], (__bridge const void*)s)) return;
        if (later) later->Add(LaterCmds::Op::Sampler, stage, slot, s);
        else S.be->BindSampler(stage, slot, s);
    }
};

MTLTextureType ShaderTextureType(const gcn_image_binding& b) {
    switch (b.view_type) {
    // Color1D / Color1DArray: the translator declares 1D images as 2D ones of height 1
    // (DecodeImageUncached makes 1D T#s such textures)
    case 8: return MTLTextureType2D;
    case 9: return MTLTextureType2D;
    case 12: return MTLTextureType2DArray;
    case 10: return MTLTextureType3D;
    // Cube: the translator declares every cube image as a 2D array of its faces (a GCN cube
    // sample names its face; spirv_emit_context ImageType), so the shader gets a 2D array view
    case 11: return MTLTextureType2DArray;
    case 13: return MTLTextureType2DArray;
    case 14: return MTLTextureType2DMultisample;
    case 15: return MTLTextureType2DMultisampleArray;
    default: return b.is_array ? MTLTextureType2DArray : MTLTextureType2D;
    }
}

id<MTLTexture> AdaptTextureUncached(id<MTLTexture> t, MTLTextureType want, const ImageDesc& img,
                                    uint32_t level, uint32_t nlevels) {
    if (!t) return nil;
    const bool type_ok = t.textureType == want;
    const bool level_ok = (level == 0 && (nlevels == 0 || nlevels >= t.mipmapLevelCount));
    // T# BASE_ARRAY / LAST_ARRAY select the slices of a 2D array the shader sees (e.g. one
    // layer of a shadow map array sampled as a plain 2D texture), and the faces of a cube (array)
    // the shader sees as a 2D array of faces (ShaderTextureType: cubes are declared that way). A
    // cube T#'s BASE_ARRAY / LAST_ARRAY count faces, as shadPS4's views take them: TLOU's and
    // Uncharted 4's single cubes carry 0..5, inFAMOUS Second Son's 256-cube array 0..1535.
    const bool cube_src = t.textureType == MTLTextureTypeCube || t.textureType == MTLTextureTypeCubeArray;
    const NSUInteger all_slices = cube_src ? (t.textureType == MTLTextureTypeCube ? 6 : t.arrayLength * 6) : t.arrayLength;
    const bool arr = (t.textureType == MTLTextureType2DArray &&
                      (want == MTLTextureType2D || want == MTLTextureType2DArray)) ||
                     (cube_src && want == MTLTextureType2DArray);
    const NSUInteger first = arr ? std::min<NSUInteger>(img.base_array, all_slices - 1) : 0;
    const NSUInteger last = arr ? std::min<NSUInteger>(std::max(img.last_array, img.base_array), all_slices - 1) : 0;
    const bool slices_ok = !arr || (first == 0 && last == all_slices - 1);
    if (type_ok && level_ok && slices_ok) return t;
    // compatible view types (Metal texture view rules)
    auto compatible = [&](MTLTextureType from, MTLTextureType to) {
        if (from == to) return true;
        const bool from2d = from == MTLTextureType2D || from == MTLTextureType2DArray ||
                            from == MTLTextureTypeCube || from == MTLTextureTypeCubeArray;
        const bool to2d = to == MTLTextureType2D || to == MTLTextureType2DArray ||
                          to == MTLTextureTypeCube || to == MTLTextureTypeCubeArray;
        if (from2d && to2d) {
            const NSUInteger nslices = (from == MTLTextureTypeCube || from == MTLTextureTypeCubeArray)
                                           ? t.arrayLength * 6 : t.arrayLength;
            if ((to == MTLTextureTypeCube || to == MTLTextureTypeCubeArray) && nslices < 6) return false;
            return true;
        }
        const bool from1d = from == MTLTextureType1D || from == MTLTextureType1DArray;
        const bool to1d = to == MTLTextureType1D || to == MTLTextureType1DArray;
        return from1d && to1d;
    };
    if (!compatible(t.textureType, want)) {
        RLog("tex-type", "texture type mismatch: have %lu want %lu (T# type %u, %ux%u)",
             (unsigned long)t.textureType, (unsigned long)want, (uint32_t)img.type, img.width, img.height);
        return nil;
    }
    NSUInteger slices = t.textureType == MTLTextureTypeCube ? 6
                        : t.textureType == MTLTextureTypeCubeArray ? t.arrayLength * 6
                                                                    : t.arrayLength;
    if (want == MTLTextureType2D || want == MTLTextureType1D) slices = 1;
    if (want == MTLTextureTypeCube) slices = 6;
    if (want == MTLTextureTypeCubeArray) slices = (slices / 6) * 6;
    if (slices == 0) return nil;
    if (arr) slices = want == MTLTextureType2D ? 1 : last - first + 1;
    const NSUInteger lv = std::min<NSUInteger>(level, t.mipmapLevelCount - 1);
    const NSUInteger nl = nlevels ? std::min<NSUInteger>(nlevels, t.mipmapLevelCount - lv) : t.mipmapLevelCount - lv;
    id<MTLTexture> v = [t newTextureViewWithPixelFormat:t.pixelFormat
                                            textureType:want
                                                 levels:NSMakeRange(lv, nl)
                                                 slices:NSMakeRange(first, slices)
                                                swizzle:t.swizzle];
    return v;
}

// AdaptTexture results by (texture, view type, levels, T# slice range): creating a view on every
// draw shows up in profiles. Cached views keep their textures alive, so the cache is emptied
// every 60 presents (and when it grows large) to let evicted textures go.
struct ViewKey {
    void* tex;
    uint32_t want, level, nlevels, base_array, last_array;
    bool operator==(const ViewKey& o) const {
        return tex == o.tex && want == o.want && level == o.level && nlevels == o.nlevels &&
               base_array == o.base_array && last_array == o.last_array;
    }
};
struct ViewKeyHash {
    size_t operator()(const ViewKey& k) const { return (size_t)Fnv(&k, sizeof(k)); }
};
void ClearTexMemo();
std::unordered_map<ViewKey, id<MTLTexture>, ViewKeyHash> g_view_cache;
uint64_t g_view_cache_gen = 0, g_present_gen = 0;

id<MTLTexture> AdaptTexture(id<MTLTexture> t, MTLTextureType want, const ImageDesc& img, uint32_t level,
                            uint32_t nlevels) {
    if (!t) return nil;
    if (g_present_gen - g_view_cache_gen >= 60 || g_view_cache.size() > 4096) {
        g_view_cache.clear();
        ClearTexMemo(); // it holds such views
        g_view_cache_gen = g_present_gen;
    }
    ViewKey k;
    memset(&k, 0, sizeof(k)); // padding is hashed
    k.tex = (__bridge void*)t;
    k.want = (uint32_t)want;
    k.level = level;
    k.nlevels = nlevels;
    k.base_array = img.base_array;
    k.last_array = img.last_array;
    auto it = g_view_cache.find(k);
    if (it != g_view_cache.end()) return it->second;
    id<MTLTexture> v = AdaptTextureUncached(t, want, img, level, nlevels);
    if (v) g_view_cache.emplace(k, v);
    return v;
}

id<MTLSamplerState> GetSampler(const uint32_t ss[4], bool compare) {
    uint64_t h = Fnv(ss, 16, compare ? 7 : 3);
    auto it = S.samplers.find(h);
    if (it != S.samplers.end()) return it->second;
    SamplerDesc sd;
    DecodeSampler(ss, &sd);
    // the shaders add the bias where the sampler state cannot (gcn_profile::needs_sampler_lod_bias)
    if (S.profile.needs_sampler_lod_bias) sd.lod_bias = 0.f;
    MTLSamplerDescriptor* d = MakeSamplerDescriptor(sd, compare);
    id<MTLSamplerState> st = [S.dev newSamplerStateWithDescriptor:d];
    S.samplers[h] = st;
    return st;
}

// Image descriptor i of a stage (see StageImages below): the installed table's entry, or *scratch
// decoded when no table is installed. nullptr: the T# could not be fetched or decoded.
const ImageDesc* StageImage(const Shader* s, const std::vector<uint32_t>& flat, uint32_t i, ImageDesc* scratch,
                            uint64_t* approx = nullptr);

struct BindCtx {
    const RegSnap* regs;
    uint32_t num_workgroups = 1; // compute: for the LDS-spill buffer
};

bool IsBufferFill(const Shader* s, const std::vector<uint32_t>& flat) {
    return ps4gnm::IsBufferFill(s->bufs, !s->imgs.empty(), s->info.has_bitwise_xor,
                                [](const auto& b) { return b.type == GCN_BUFFER_GUEST; },
                                [&](uint32_t i) {
                                    uint32_t v[4];
                                    gcn_buffer_desc bd{};
                                    if (gcn_shader_fetch_buffer_sharp(s->sh, i, flat.data(), s->code_addr, v))
                                        gcn_decode_buffer(v, &bd);
                                    return bd.size_bytes;
                                });
}

// The T# of image i of a stage whose table is installed (StageImages), 8 dwords; nullptr: none.
const uint32_t* StageImageRaw(const Shader* s, const std::vector<uint32_t>& flat, uint32_t i);
// ApproxImageBytes of that image; 0: no table.
uint64_t StageImageBytes(const Shader* s, const std::vector<uint32_t>& flat, uint32_t i);

// PS4_GNM_TEX_MEMO=1: BindStage's texture for a T#, so that the same one is not looked up again for
// every draw (the hazard-free case only, see BindStage). Valid while TextureCache::LookupVersion is
// what it was then. Emptied with the view cache (AdaptTexture), so evicted textures can go. Encoder state.
struct TexMemo {
    uint32_t raw[8] = {};
    uint32_t want = 0; // the shader's texture type << 1 | is_r128
    uint64_t version = 0; // 0: empty
    const void* entry = nullptr; // the cache's
    id<MTLTexture> view = nil;
};
constexpr uint32_t kTexMemoBits = 12;
TexMemo g_tex_memo[1u << kTexMemoBits];
uint64_t g_tex_memo_hits = 0, g_tex_memo_misses = 0;
bool TexMemoEnabled() {
    const char* v = getenv("PS4_GNM_TEX_MEMO");
    return v && v[0] == '1';
}
TexMemo& TexMemoSlot(const uint32_t raw[8], uint32_t want) {
    uint64_t w[4];
    memcpy(w, raw, sizeof(w));
    uint64_t h = want;
    for (uint64_t x : w) h = (h ^ x) * 0x9e3779b97f4a7c15ull, h ^= h >> 29;
    return g_tex_memo[h >> (64 - kTexMemoBits)];
}
void ClearTexMemo() {
    for (TexMemo& m : g_tex_memo) m = TexMemo{};
}

// Returns false if the draw/dispatch must be skipped.
// Flattened user data of a shader stage for the current draw/dispatch (user SGPRs plus the
// values its SRT program fetches from guest memory). Built once per stage and shared by the
// hazard check, depth companions and binding.
void BuildFlat(const Shader* s, const uint32_t ud[16], std::vector<uint32_t>* flat,
               std::vector<std::array<uint64_t, 2>>* reads);

// BuildFlat for the shader chosen by GetShader, unless GetShader already built it.
int FlatFast() {
    const char* v = getenv("PS4_GNM_FLAT_FAST");
    return v ? atoi(v) : 0;
}
// S.flat_scratch[fi] and S.flat_reads[fi], into a draw's or dispatch's record. PS4_GNM_FLAT_FAST=1: the
// storage changes places with the record's (a pooled one) instead of being copied. Nothing reads
// them after that: S.flat_from[fi] is null once StageFlat or CsVariantFallback ran.
void TakeFlat(int fi, std::vector<uint32_t>* flat, std::vector<std::array<uint64_t, 2>>* reads) {
    static const bool fast = FlatFast() > 0;
    if (fast) {
        S.flat_from[fi] = nullptr;
        flat->swap(S.flat_scratch[fi]);
        reads->swap(S.flat_reads[fi]);
    } else {
        *flat = S.flat_scratch[fi];
        *reads = S.flat_reads[fi];
    }
}
void StageFlat(int fi, const Shader* s, const uint32_t ud[16]) {
    const Shader* from = S.flat_from[fi];
    S.flat_from[fi] = nullptr;
    // Reused only if built with the same SRT program: another permutation's program may place
    // the flattened dwords elsewhere even with the same size.
    if (from && gcn_shader_same_srt(from->sh, s->sh) &&
        S.flat_scratch[fi].size() == std::max<uint32_t>(s->info.flatbuf_size_dw, 16) && !ShouldTrace())
        return;
    BuildFlat(s, ud, &S.flat_scratch[fi], &S.flat_reads[fi]);
}

void NoteFlatRead(void* ctx, uint64_t addr, uint64_t size) {
    auto& reads = *static_cast<std::vector<std::array<uint64_t, 2>>*>(ctx);
    if (!reads.empty()) {
        auto& last = reads.back();
        if (addr <= last[0] + last[1] && last[0] <= addr + size) {
            const uint64_t end = std::max(last[0] + last[1], addr + size);
            last[0] = std::min(last[0], addr);
            last[1] = end - last[0];
            return;
        }
    }
    reads.push_back({addr, size});
}

void BuildFlat(const Shader* s, const uint32_t ud[16], std::vector<uint32_t>* flat,
               std::vector<std::array<uint64_t, 2>>* reads) {
    static const bool dumpflat = getenv("PS4_GNM_TRACE_BUFS") != nullptr;
    g_trace_reads = dumpflat && ShouldTrace();
    // PS4_GNM_FLAT_FAST=1: no second zeroing. gcn_shader_build_flatbuf_tracked itself zeroes the
    // first flatbuf_size_dw dwords, then writes the 16 user SGPRs: together, all of `flat`.
    // 2: and gcn_shader_build_flatbuf_simple, which reads neighbouring dwords as one; guest memory
    // is read again for every draw as before. PS4_GNM_FLAT_FAST_CHECK=<n>: every n-th of those is
    // built both ways and compared (the game writing the table in between also counts as a difference).
    static const int flat_fast = FlatFast();
    static const uint32_t flat_check = [] {
        const char* v = getenv("PS4_GNM_FLAT_FAST_CHECK");
        return v ? (uint32_t)strtoul(v, nullptr, 10) : 0u;
    }();
    const uint32_t dw = std::max<uint32_t>(s->info.flatbuf_size_dw, 16);
    GmCpGuarded([&](gcn_read_guest_fn read) {
        reads->clear();
        const bool fast = flat_fast > 0;
        if (fast) flat->resize(dw);
        else flat->assign(dw, 0);
        if (fast && flat_fast > 1 && !g_trace_reads && !s->flat_not_simple.load(std::memory_order_relaxed)) {
            if (gcn_shader_build_flatbuf_simple(s->sh, ud, S.ctx->mem_base, S.ctx->mem_size, flat->data(), flat->size(),
                                                NoteFlatRead, reads) >= 0) {
                const uint64_t n = g_flat_simple.fit.fetch_add(1, std::memory_order_relaxed);
                if (flat_check && n % flat_check == 0) {
                    std::vector<uint32_t> full(dw, 0);
                    std::vector<std::array<uint64_t, 2>> full_reads;
                    gcn_shader_build_flatbuf_tracked(s->sh, ud, read, S.ctx, full.data(), dw, NoteFlatRead, &full_reads);
                    g_flat_simple.checked.fetch_add(1, std::memory_order_relaxed);
                    if (full != *flat && g_flat_simple.differ.fetch_add(1, std::memory_order_relaxed) < 16)
                        fprintf(stderr, "[gnm-draw] flat fast: shader 0x%llx (hw %u): %u dwords differ from a second reading\n",
                                (unsigned long long)s->code_addr, s->hw, dw);
                }
                return true;
            }
            s->flat_not_simple.store(true, std::memory_order_relaxed);
            reads->clear();
            flat->assign(dw, 0);
        }
        if (flat_fast > 1) g_flat_simple.full.fetch_add(1, std::memory_order_relaxed);
        gcn_shader_build_flatbuf_tracked(s->sh, ud, read, S.ctx, flat->data(), flat->size(), NoteFlatRead, reads);
        return true;
    });
    g_trace_reads = false;
}

uint64_t ApproxImageBytes(const ImageDesc& img);

// =====================================================================================
// Frame capture (ps4_gnm_capture.h). PS4_GNM_CAPTURE_FRAME=<present index> records every draw
// and dispatch of that frame. Needs PS4_GNM_SYNC_ENCODE=1 (the CP side and the encoder side of
// a pass then run on one thread, back to back). Every captured pass commits and waits before and
// after its encoding, so its inputs and outputs can be read; nothing here runs when the
// variable is unset (cap::g_writer stays null, cap::g_pass stays null).
// PS4_GNM_CAPTURE_DIR=<dir>      default ./gnm_captures; the frame goes to <dir>/frame_<n>
// PS4_GNM_CAPTURE_REPLAY=<a>-<b>[,<c>-<d>...] | all   passes stored replayable (guest inputs,
//                                raw texture contents before and after); default none
// PS4_GNM_CAPTURE_REPLAY_SHADER=<addr>|pgm:<hash>[,...]  also stored replayable: the passes with
//                                a stage at one of these code addresses or with one of these
//                                program hashes (StageRec::pgm_hash), and the passes of the frame
//                                that may have written what they read (ShaderSelection); the frame before
//                                the captured one is then a learning frame (recorded, not written)
// PS4_GNM_CAPTURE_RAW_MB=<n>     budget of the raw texture files (default 8192); textures that do
//                                not fit have no raw file ("budget") but keep their view PNG;
//                                guest memory blobs are not counted
// PS4_GNM_CAPTURE_THUMB=<px>     width of the view PNGs of passes that are not replayable
//                                (default 480; replayable passes get full size)
// =====================================================================================
namespace cap {
using namespace ps4gnm_capture;

// Every MtlFormat value of ps4_gnm_capture.h is the MTLPixelFormat of the same name.
constexpr bool SameFormat(uint32_t a, MTLPixelFormat b) { return a == (uint32_t)b; }
static_assert(SameFormat(kR8Unorm, MTLPixelFormatR8Unorm) &&
              SameFormat(kR8Snorm, MTLPixelFormatR8Snorm) &&
              SameFormat(kR8Uint, MTLPixelFormatR8Uint) &&
              SameFormat(kR8Sint, MTLPixelFormatR8Sint) &&
              SameFormat(kR16Unorm, MTLPixelFormatR16Unorm) &&
              SameFormat(kR16Snorm, MTLPixelFormatR16Snorm) &&
              SameFormat(kR16Uint, MTLPixelFormatR16Uint) &&
              SameFormat(kR16Sint, MTLPixelFormatR16Sint) &&
              SameFormat(kR16Float, MTLPixelFormatR16Float) &&
              SameFormat(kRG8Unorm, MTLPixelFormatRG8Unorm) &&
              SameFormat(kRG8Snorm, MTLPixelFormatRG8Snorm) &&
              SameFormat(kRG8Uint, MTLPixelFormatRG8Uint) &&
              SameFormat(kR32Uint, MTLPixelFormatR32Uint) &&
              SameFormat(kR32Sint, MTLPixelFormatR32Sint) &&
              SameFormat(kR32Float, MTLPixelFormatR32Float) &&
              SameFormat(kRG16Unorm, MTLPixelFormatRG16Unorm) &&
              SameFormat(kRG16Snorm, MTLPixelFormatRG16Snorm) &&
              SameFormat(kRG16Uint, MTLPixelFormatRG16Uint) &&
              SameFormat(kRG16Float, MTLPixelFormatRG16Float) &&
              SameFormat(kRGBA8Unorm, MTLPixelFormatRGBA8Unorm) &&
              SameFormat(kRGBA8Unorm_sRGB, MTLPixelFormatRGBA8Unorm_sRGB) &&
              SameFormat(kRGBA8Snorm, MTLPixelFormatRGBA8Snorm) &&
              SameFormat(kRGBA8Uint, MTLPixelFormatRGBA8Uint) &&
              SameFormat(kBGRA8Unorm, MTLPixelFormatBGRA8Unorm) &&
              SameFormat(kBGRA8Unorm_sRGB, MTLPixelFormatBGRA8Unorm_sRGB) &&
              SameFormat(kRGB10A2Unorm, MTLPixelFormatRGB10A2Unorm) &&
              SameFormat(kRG11B10Float, MTLPixelFormatRG11B10Float) &&
              SameFormat(kRGB9E5Float, MTLPixelFormatRGB9E5Float) &&
              SameFormat(kRG32Uint, MTLPixelFormatRG32Uint) &&
              SameFormat(kRG32Float, MTLPixelFormatRG32Float) &&
              SameFormat(kRGBA16Unorm, MTLPixelFormatRGBA16Unorm) &&
              SameFormat(kRGBA16Snorm, MTLPixelFormatRGBA16Snorm) &&
              SameFormat(kRGBA16Uint, MTLPixelFormatRGBA16Uint) &&
              SameFormat(kRGBA16Float, MTLPixelFormatRGBA16Float) &&
              SameFormat(kRGBA32Uint, MTLPixelFormatRGBA32Uint) &&
              SameFormat(kRGBA32Float, MTLPixelFormatRGBA32Float) &&
              SameFormat(kDepth16Unorm, MTLPixelFormatDepth16Unorm) &&
              SameFormat(kDepth32Float, MTLPixelFormatDepth32Float) &&
              SameFormat(kStencil8, MTLPixelFormatStencil8) &&
              SameFormat(kDepth32Float_Stencil8, MTLPixelFormatDepth32Float_Stencil8) &&
              SameFormat(kX32_Stencil8, MTLPixelFormatX32_Stencil8),
              "ps4_gnm_capture.h MtlFormat values differ from Metal's");

std::unique_ptr<Writer> g_writer;
std::vector<std::pair<uint32_t, uint32_t>> g_replay; // pass index ranges stored replayable
bool g_replay_all = false;
RawBudget g_budget; // raw texture files (PS4_GNM_CAPTURE_RAW_MB)
uint32_t g_thumb = 480;
PassRec* g_pass = nullptr;                          // the pass being recorded
bool g_encoded = false;                             // g_pass reached its draw / dispatch call
std::vector<std::pair<uint64_t, uint64_t>> g_reads; // guest ranges g_pass reads
std::vector<id<MTLTexture>> g_tex;                  // texture of g_pass->textures[i]
// storage textures g_pass binds (BindStage): index of their ImageRec in g_pass->images, texture
std::vector<std::pair<size_t, id<MTLTexture>>> g_storage;
uint32_t g_next = 0;
// PS4_GNM_CAPTURE_REPLAY_SHADER: g_learning while g_pass belongs to the learning frame (nothing
// is written, committed or waited for); g_keyed once g_pass has its SelectKey
ShaderSelection g_select;
bool g_learning = false, g_keyed = false;
SelectKey g_learn_key;
uint32_t g_unknown = 0; // selected passes of the captured frame whose key the learning frame had not
std::vector<ShaderSelection::Range> g_learn_reads, g_learn_writes;
// a guest memory dispatch (GmRunSync): its inputs were stored after its probe, before
// it ran; the guest ranges it wrote are outputs
bool g_inputs_taken = false;
std::vector<std::pair<uint64_t, uint64_t>> g_guest_written;

// The frame before the captured one, when passes are selected by shader address.
bool LearnFrame() { return g_writer && !g_select.Empty() && g_writer->Frame() > 0 && S.present_idx + 1 == g_writer->Frame(); }
bool InFrame() { return g_writer && (S.present_idx == g_writer->Frame() || LearnFrame()); }

const char* StageName(Stage st) { return st == Stage::Vertex ? "vs" : st == Stage::Fragment ? "ps" : "cs"; }

// Guest reads of the recompiler's SRT walks and fetches, recorded (not the direct path).
bool RecordRead(void*, uint64_t addr, void* dst, uint64_t size) {
    if (!ReadGuest(S.ctx, addr, dst, size)) return false;
    g_reads.push_back({addr, size});
    return true;
}

void Setup(uint64_t frame, uint64_t mem_size) {
    if (!getenv("PS4_GNM_SYNC_ENCODE")) {
        fprintf(stderr, "[gnm-capture] PS4_GNM_CAPTURE_FRAME needs PS4_GNM_SYNC_ENCODE=1; capture disabled\n");
        return;
    }
    const char* dir = getenv("PS4_GNM_CAPTURE_DIR");
    const std::string base = dir && *dir ? dir : "gnm_captures";
    if (const char* r = getenv("PS4_GNM_CAPTURE_REPLAY")) {
        if (!strcmp(r, "all")) g_replay_all = true;
        for (const char* c = r; *c && !g_replay_all;) {
            char* e = nullptr;
            const uint32_t a = (uint32_t)strtoul(c, &e, 10);
            const uint32_t b = (e && *e == '-') ? (uint32_t)strtoul(e + 1, &e, 10) : a;
            g_replay.push_back({a, b});
            c = (e && *e == ',') ? e + 1 : "";
        }
    }
    if (const char* sh = getenv("PS4_GNM_CAPTURE_REPLAY_SHADER"); sh && *sh) {
        std::string err;
        if (!g_select.Parse(sh, &err))
            fprintf(stderr, "[gnm-capture] PS4_GNM_CAPTURE_REPLAY_SHADER: %s; no passes selected by shader\n", err.c_str());
        else if (frame == 0)
            fprintf(stderr, "[gnm-capture] PS4_GNM_CAPTURE_REPLAY_SHADER: frame 0 has no learning frame; only the passes "
                            "using the shaders are selected, not their producers\n");
    }
    if (const char* mb = getenv("PS4_GNM_CAPTURE_RAW_MB")) g_budget.limit = strtoull(mb, nullptr, 10) << 20;
    if (const char* t = getenv("PS4_GNM_CAPTURE_THUMB")) g_thumb = (uint32_t)strtoul(t, nullptr, 10);
    mkdir(base.c_str(), 0755);
    auto w = std::make_unique<Writer>(base + "/frame_" + std::to_string(frame), frame, mem_size,
                                      sceKernelIsNeoMode() != 0, gcn_shader_cache_id());
    std::string err;
    if (!w->Begin(&err)) {
        fprintf(stderr, "[gnm-capture] %s; capture disabled\n", err.c_str());
        return;
    }
    fprintf(stderr, "[gnm-capture] capturing frame %llu into %s\n", (unsigned long long)frame, w->Dir().c_str());
    g_writer = std::move(w);
}

bool Replayable(uint32_t idx) {
    if (g_replay_all) return true;
    for (auto& r : g_replay)
        if (idx >= r.first && idx <= r.second) return true;
    return false;
}

// CP thread, start of Draw / Dispatch (a pass of the captured frame).
void Begin(const char* type, const char* queue, const char* name, const uint32_t* regs) {
    g_pass = new PassRec();
    g_learning = S.present_idx != g_writer->Frame();
    g_keyed = false;
    g_pass->type = type;
    g_pass->queue = queue;
    g_pass->name = name;
    if (!g_learning) {
        g_pass->index = g_next++;
        g_pass->replayable = Replayable(g_pass->index);
        g_pass->regs_file = g_writer->SaveRegs(regs, &g_pass->regs_hash);
    }
    g_encoded = false;
    g_reads.clear();
    g_tex.clear();
    g_storage.clear();
    g_inputs_taken = false;
    g_guest_written.clear();
}

void SetSkipped(const char* why) {
    if (g_pass && g_pass->skipped.empty()) g_pass->skipped = why;
}

// CP thread: a stage's shader, the guest memory its translation and resource tables read.
void NoteStage(const char* stage, const Shader* s, const uint32_t ud[16]) {
    StageRec r;
    r.stage = stage;
    r.code_addr = s->code_addr;
    r.code_size = s->info.code_size;
    r.pgm_hash = s->info.pgm_hash;
    r.msl_hash = s->msl_hash;
    memcpy(r.user_data, ud, sizeof(r.user_data));
    g_pass->stages.push_back(r);
    g_reads.push_back({s->code_addr, std::max<uint32_t>(s->info.code_size, 4)});
    // the translation finds the program's length and hash in its OrbShdr footer, which is not part
    // of code_size and, for a program without the header that points at it, is searched for:
    // record what that search reads (CodeSignature and gcn_compile run the same one)
    uint32_t footer_size = 0;
    uint64_t footer_hash = 0;
    gcn_find_binary_info(RecordRead, nullptr, s->code_addr, &footer_size, &footer_hash);
    if ((s->info.has_fetch_shader || s->info.fetch_shader_inlined) && s->info.fetch_shader_sgpr_base < 15) {
        const uint64_t fs = ((uint64_t)ud[s->info.fetch_shader_sgpr_base + 1] << 32 | ud[s->info.fetch_shader_sgpr_base]) &
                            ((1ull << 40) - 1);
        g_reads.push_back({fs, 4096}); // fetch shaders are a few dozen dwords; their length is not recorded
    }
    std::vector<uint32_t> flat(std::max<uint32_t>(s->info.flatbuf_size_dw, 16));
    gcn_shader_build_flatbuf(s->sh, ud, RecordRead, nullptr, flat.data(), flat.size());
    for (uint32_t i = 0; i < s->attrs.size(); ++i) {
        uint32_t v[4] = {};
        gcn_shader_fetch_vertex_attrib_sharp(s->sh, i, ud, RecordRead, nullptr, v);
        BufferDesc bd;
        DecodeBuffer(v, &bd);
        if (bd.address && bd.size) g_reads.push_back({bd.address, bd.size});
    }
}

// CP thread: the draw's arguments and the index / argument memory it reads.
void NoteDraw(const DrawArgs& a) {
    PassRec& p = *g_pass;
    p.indexed = a.indexed;
    p.index_base = a.index_base;
    p.index_type = a.index_type;
    p.index_offset = a.index_offset;
    p.count = a.count;
    p.max_index = a.max_index;
    p.num_instances = a.num_instances;
    p.base_vertex_ud = a.base_vertex_ud;
    p.start_instance_ud = a.start_instance_ud;
    const uint64_t isz = a.index_type == 1 ? 4 : 2;
    if (a.indexed && a.index_base)
        g_reads.push_back(a.indirect_addr ? std::make_pair(a.index_base, (uint64_t)a.max_index * isz)
                                          : std::make_pair(a.index_base + a.index_offset * isz, (uint64_t)a.count * isz));
    if (a.indirect_addr) g_reads.push_back({a.indirect_addr, 20});
}

void NoteDispatch(uint32_t x, uint32_t y, uint32_t z, uint64_t indirect_addr) {
    g_pass->dim[0] = x;
    g_pass->dim[1] = y;
    g_pass->dim[2] = z;
    if (indirect_addr) g_reads.push_back({indirect_addr, 12});
}

// Raw contents of a texture of the pass, within the budget.
bool ReadForPass(id<MTLTexture> t, TextureRec* tr, std::vector<uint8_t>* raw) {
    if (t.sampleCount > 1) return tr->readback = "msaa", false;
    if (!BytesPerTexel((uint32_t)t.pixelFormat)) return tr->readback = "format", false;
    if (!S.tex->ReadRaw(t, raw)) return tr->readback = "readback failed", false;
    return true;
}

// The GPU-owned entry `gid` (texture t) used by the pass; its contents before the pass when the
// pass is replayable. Returns its index in g_pass->textures.
int AddTexture(const GpuTextureId& gid, id<MTLTexture> t, const char* role, bool written) {
    for (size_t i = 0; i < g_tex.size(); ++i)
        if (g_tex[i] == t) {
            g_pass->textures[i].written |= written;
            return (int)i;
        }
    TextureRec tr;
    tr.role = "t" + std::to_string(g_tex.size()) + "_" + role;
    tr.written = written;
    tr.id = gid;
    if (g_pass->replayable) {
        std::vector<uint8_t> raw;
        if (!g_budget.Fits(RawSize(gid))) tr.readback = kReadbackBudget; // not read at all
        else if (ReadForPass(t, &tr, &raw)) g_writer->SavePre(g_pass->index, &tr, raw, &g_budget);
    }
    g_pass->textures.push_back(std::move(tr));
    g_tex.push_back(t);
    return (int)g_tex.size() - 1;
}

// The pass's SelectKey, once its stages are noted (StartEncode, or Finish for a pass that never
// reached the encoder); in the captured frame, a pass ShaderSelection selects becomes replayable
// (before any of its textures is recorded).
void KeyPass(PassRec* p) {
    if (g_select.Empty() || g_keyed) return;
    g_keyed = true;
    uint64_t code[2] = {}, pgm[2] = {};
    for (size_t i = 0; i < p->stages.size() && i < 2; ++i) {
        code[i] = p->stages[i].code_addr;
        pgm[i] = p->stages[i].pgm_hash;
    }
    const SelectKey k = g_select.Next(code[0], code[1], pgm[0], pgm[1]);
    if (g_learning) {
        g_learn_key = k;
    } else if (g_select.Selects(k)) {
        p->replayable = true;
        if (!g_select.Known(k)) g_unknown++;
    }
}

// Encoder thread, top of DrawEncode / DispatchEncode: everything before the pass has completed.
void StartEncode() {
    KeyPass(g_pass);
    if (g_learning) return;
    Commit();
    WaitAll();
}

// DrawEncode, after the targets are chosen and before anything of the pass is encoded.
// An EQAA twin (a multisampled stand-in the renderer draws into): not a cache entry, not replayable.
void AddTwin(id<MTLTexture> t, const std::string& role, bool written) {
    TextureRec tr;
    tr.role = "t" + std::to_string(g_tex.size()) + "_" + role;
    tr.written = written;
    tr.readback = "not a texture-cache entry (EQAA twin)";
    g_pass->textures.push_back(tr);
    g_tex.push_back(t);
}

void NoteTargets(const PassKey& key, const RenderState& rs, bool clear_depth, bool clear_stencil) {
    if (!g_learning) {
        Commit(); // e.g. the slice copy of a grown depth array (encoded above) is part of the "before"
        WaitAll();
    }
    for (int i = 0; i < 8; ++i) {
        if (!key.color[i]) continue;
        GpuTextureId gid;
        if (S.tex->DescribeGpuTexture(key.color[i], &gid))
            AddTexture(gid, key.color[i], ("color" + std::to_string(i)).c_str(), true);
        else
            AddTwin(key.color[i], "color" + std::to_string(i), true);
    }
    if (key.depth) {
        const bool written = DepthTargetWritten(rs.ds.depth_write, rs.ds.stencil_test, clear_depth, clear_stencil);
        GpuTextureId gid;
        if (S.tex->DescribeGpuTexture(key.depth, &gid))
            AddTexture(gid, key.depth, "depth", written);
        else
            AddTwin(key.depth, "depth", written);
    }
    for (int i = 0; i < 8; ++i) g_pass->cb_extent[i] = rs.color[i].extent_width | rs.color[i].extent_height << 16;
    g_pass->db_extent = rs.depth.extent_width | rs.depth.extent_height << 16;
    StateRec& s = g_pass->state;
    s.prim = (uint32_t)rs.raster.prim;
    s.color_mode = rs.color_mode;
    for (int i = 0; i < 8; ++i) {
        s.blend_enable[i] = rs.blend[i].enable;
        s.blend_raw[i] = rs.blend[i].raw;
        s.write_mask[i] = rs.color[i].mtl_write_mask;
    }
    s.depth_test = rs.ds.depth_test;
    s.depth_write = rs.ds.depth_write;
    s.depth_compare = rs.ds.depth_compare;
    s.stencil_test = rs.ds.stencil_test;
    s.stencil_ref_front = rs.ds.front.reference;
    s.stencil_ref_back = rs.ds.back.reference;
    const Viewport& vp = rs.viewports[0];
    const double v[6] = {vp.origin_x, vp.origin_y, vp.width, vp.height, vp.znear, vp.zfar};
    memcpy(s.viewport, v, sizeof(v));
    s.scissor[0] = rs.scissor.x;
    s.scissor[1] = rs.scissor.y;
    s.scissor[2] = rs.scissor.width;
    s.scissor[3] = rs.scissor.height;
}

// BindStage: a guest buffer as bound (base aligned down, bound_bytes covering the V#).
void NoteBuffer(Stage st, uint32_t index, const uint32_t v[4], uint64_t base, uint32_t bound_bytes, uint32_t stride,
                bool written) {
    BufferRec b;
    b.stage = StageName(st);
    b.index = index;
    b.addr = base;
    b.size = bound_bytes;
    b.stride = stride;
    b.written = written;
    memcpy(b.vsharp, v, sizeof(b.vsharp));
    g_pass->buffers.push_back(b);
    g_reads.push_back({base, bound_bytes});
}

// BindStage: an image before the renderer resolves it to a texture.
void NoteImage(Stage st, uint32_t index, const ImageDesc& img, bool storage, bool depth_image, int32_t table,
               int32_t entry) {
    ImageRec r;
    r.stage = StageName(st);
    r.index = index;
    r.table = table;
    r.entry = entry;
    r.addr = img.address;
    memcpy(r.tsharp, img.raw, sizeof(r.tsharp));
    r.dfmt = img.raw_dfmt;
    r.nfmt = img.raw_nfmt;
    r.width = img.width;
    r.height = img.height;
    r.depth = img.depth;
    r.levels = img.num_levels;
    r.layers = img.num_layers;
    r.type = (uint32_t)img.type;
    r.tile_mode = (uint32_t)img.tile_mode;
    r.storage = storage;
    r.depth_image = depth_image;
    std::vector<GpuTextureId> ids;
    S.tex->DescribeGpuTextures(img.address, &ids);
    for (const GpuTextureId& gid : ids) {
        id<MTLTexture> t = S.tex->FindGpuTexture(gid, false);
        // written: only the entry the renderer binds as the storage image (NoteStorage, Finish)
        if (t) r.textures.push_back(AddTexture(gid, t, storage ? "storage" : "sampled", false));
    }
    // a mip chain assembled from render targets (MipChainFor) also reads the targets of its levels
    id<MTLTexture> mips[kMaxMips];
    uint32_t nmips = 0;
    if (!storage && !depth_image && !ids.empty() && !S.tex->FindDepthTarget(img.address)) {
        id<MTLTexture> base = img.pixel.compressed ? nil : ColorTargetFor(img.address, img.width, img.height);
        nmips = MipChainSources(img, base, mips);
    }
    for (uint32_t m = 1; m < nmips; ++m) {
        GpuTextureId gid;
        if (mips[m] && S.tex->DescribeGpuTexture(mips[m], &gid))
            r.textures.push_back(AddTexture(gid, mips[m], "sampled", false));
    }
    if (ids.empty()) { // read from guest memory (or created there by GetStorageTexture)
        r.guest_bytes = ApproxImageBytes(img);
        g_reads.push_back({img.address, r.guest_bytes});
    }
    g_pass->images.push_back(std::move(r));
}

// BindStage, right after NoteImage of the same image: the GPU-owned texture the storage image
// resolved to (it may have been created from guest memory just now; S.storage_bound is consumed
// by SyncStorageToDepth before the pass ends).
void NoteStorage(id<MTLTexture> t) {
    if (!g_pass->images.empty()) g_storage.push_back({g_pass->images.size() - 1, t});
}

// DispatchEncode binds a stage again after a hazard flush: the first binding's records go.
void ForgetBindings(Stage st) {
    const std::string name = StageName(st);
    auto drop = [&](auto& v) {
        v.erase(std::remove_if(v.begin(), v.end(), [&](const auto& r) { return r.stage == name; }), v.end());
    };
    drop(g_pass->buffers);
    drop(g_pass->images);
    drop(g_pass->samplers);
    if (st == Stage::Compute) g_storage.clear(); // the rebind notes them again (image indices changed)
}

void NoteSampler(Stage st, uint32_t index, const uint32_t ss[4]) {
    SamplerRec r;
    r.stage = StageName(st);
    r.index = index;
    memcpy(r.ssharp, ss, sizeof(r.ssharp));
    g_pass->samplers.push_back(r);
}

// Next to the draw / dispatch call of DrawEncode / DispatchEncode.
void Encoded(uint64_t indirect_addr) {
    g_encoded = true;
    g_pass->indirect_addr = indirect_addr;
    if (indirect_addr) ReadGuest(S.ctx, indirect_addr, g_pass->indirect_args, sizeof(g_pass->indirect_args));
}

// Finish of a learning-frame pass, for ShaderSelection: what it read (guest ranges; sampled and
// storage textures it does not write) and wrote. A guest memory dispatch's probed writes are
// exact; a written texture or bound V# range is a write that may cover only part of the range.
// The pass's own render and depth targets are not followed: their contents before the pass are
// its "pre" contents, and every earlier draw into them would be a producer.
void Learn(PassRec* p) {
    g_learn_reads.assign(g_reads.begin(), g_reads.end());
    g_learn_writes.clear();
    for (const TextureRec& t : p->textures) {
        if (!t.id.size) continue; // EQAA twin
        if (t.written) g_learn_writes.push_back({t.id.address, t.id.size});
        else if (t.role.find("_color") == std::string::npos && t.role.find("_depth") == std::string::npos)
            g_learn_reads.push_back({t.id.address, t.id.size});
    }
    for (const BufferRec& b : p->buffers)
        if (b.written) g_learn_writes.push_back({b.addr, b.size});
    if (g_keyed) g_select.Learn(g_learn_key, g_learn_reads, g_guest_written, g_learn_writes);
    delete p;
    g_inputs_taken = false;
    g_guest_written.clear();
    g_tex.clear();
    g_reads.clear();
    g_storage.clear();
}

// End of the pass: inputs (before the GPU runs it), then its outputs once it completed.
void Finish() {
    PassRec* p = g_pass;
    g_pass = nullptr;
    if (!g_encoded && p->skipped.empty()) p->skipped = "not encoded (see the [gnm-draw] log)";
    // the textures storage images resolved to are written; ones this pass created
    // (GetStorageTexture with no entry before) are added, and linked from their image
    for (auto& [ii, t] : g_storage) {
        int k = -1;
        for (size_t i = 0; i < g_tex.size(); ++i)
            if (g_tex[i] == t) k = (int)i;
        GpuTextureId gid;
        if (k < 0 && S.tex->DescribeGpuTexture(t, &gid)) {
            TextureRec tr;
            tr.role = "t" + std::to_string(g_tex.size()) + "_storage";
            tr.id = gid;
            p->textures.push_back(std::move(tr)); // pre_file "": created from guest memory
            g_tex.push_back(t);
            k = (int)g_tex.size() - 1;
        }
        if (k < 0) continue;
        p->textures[k].written = true;
        if (ii < p->images.size()) {
            std::vector<int>& links = p->images[ii].textures;
            if (std::find(links.begin(), links.end(), k) == links.end()) links.push_back(k);
        }
    }
    KeyPass(p);
    if (g_learning) {
        Learn(p);
        return;
    }
    // estimated lengths (fetch shaders, ApproxImageBytes) may reach into guard pages: only readable
    // guest memory is stored
    if (p->replayable && !g_inputs_taken)
        for (auto& [a, n] : ClampReadable(S.ctx->mem_base, CoalescePages(g_reads, S.ctx->mem_size)))
            p->inputs.push_back(g_writer->Snapshot(S.ctx->mem_base, a, n));
    Commit();
    WaitAll();
    if (p->replayable) {
        for (const BufferRec& b : p->buffers)
            if (b.written)
                for (auto& [a, n] : ClampReadable(S.ctx->mem_base, {{b.addr, b.size}}))
                    p->outputs.push_back(g_writer->Snapshot(S.ctx->mem_base, a, n));
        for (auto& [a, n] : ClampReadable(S.ctx->mem_base, CoalescePages(g_guest_written, S.ctx->mem_size)))
            p->outputs.push_back(g_writer->Snapshot(S.ctx->mem_base, a, n));
    }
    g_inputs_taken = false;
    g_guest_written.clear();
    if (p->replayable) {
        // the pass has completed: what it read must still be what was stored (a guest thread
        // rewriting a buffer, or other GPU work writing a sampled texture, would make the stored
        // pass differ from the one that ran)
        p->unstable = ChangedInputs(S.ctx->mem_base, p->inputs, p->outputs);
        for (size_t i = 0; i < p->textures.size(); ++i) {
            TextureRec& tr = p->textures[i];
            std::vector<uint8_t> again;
            if (tr.written || tr.pre_file.empty() || !ReadForPass(g_tex[i], &tr, &again)) continue;
            if (Fnv64(again.data(), again.size()) != tr.pre_hash) p->unstable.push_back("texture " + tr.role);
        }
        for (const std::string& u : p->unstable)
            fprintf(stderr, "[gnm-capture] pass %u: %s changed while the pass ran\n", p->index, u.c_str());
    }
    for (size_t i = 0; i < p->textures.size(); ++i) {
        TextureRec& tr = p->textures[i];
        // contents that cannot be read (msaa, format, EQAA twin) have no view either; the budget only
        // limits the raw files: the view is always made
        if (!tr.written || (!tr.readback.empty() && tr.readback != kReadbackBudget)) continue;
        std::vector<uint8_t> raw;
        if (!ReadForPass(g_tex[i], &tr, &raw)) continue;
        g_writer->SavePost(p->index, p->replayable, &tr, raw, &g_budget, g_thumb);
    }
    g_writer->AddPass(std::move(*p));
    delete p;
    g_tex.clear();
    g_reads.clear();
    g_storage.clear();
}

// GmRunSync, after the probe found every page the dispatch accesses and before the
// dispatch runs: what it reads (resource tables and buffers noted so far, the guest ranges it
// reads or writes, read before it writes them) is stored now; what it writes is stored as its
// output in Finish.
void NoteGuestMemory(const std::vector<std::pair<uint64_t, uint64_t>>& accessed,
                     const std::vector<std::pair<uint64_t, uint64_t>>& written) {
    if (!g_pass) return;
    if (g_pass->replayable) {
        std::vector<std::pair<uint64_t, uint64_t>> in = g_reads;
        in.insert(in.end(), accessed.begin(), accessed.end());
        for (auto& [a, n] : ClampReadable(S.ctx->mem_base, CoalescePages(in, S.ctx->mem_size)))
            g_pass->inputs.push_back(g_writer->Snapshot(S.ctx->mem_base, a, n));
        g_inputs_taken = true;
    }
    g_guest_written = written;
}

// PresentImpl, before S.present_idx moves past the captured frame.
void EndFrame() {
    if (LearnFrame()) {
        g_select.FinishLearning();
        g_select.BeginFrame();
        fprintf(stderr, "[gnm-capture] learning frame %llu: %zu passes use the selected shaders, %zu producers selected\n",
                (unsigned long long)S.present_idx, g_select.NumReaders(), g_select.NumProducers());
        return;
    }
    if (!g_writer || S.present_idx != g_writer->Frame()) return;
    if (g_unknown)
        fprintf(stderr, "[gnm-capture] frame %llu: %u selected passes had no matching pass in the learning frame (the "
                        "frames differ: occurrences shifted, producers of those passes may be missing or wrong)\n",
                (unsigned long long)g_writer->Frame(), g_unknown);
    std::string err;
    if (g_writer->Finish(&err))
        fprintf(stderr, "[gnm-capture] frame %llu: %zu passes written to %s (%llu MiB raw, %llu write failures)\n",
                (unsigned long long)g_writer->Frame(), g_writer->NumPasses(), g_writer->Dir().c_str(),
                (unsigned long long)(g_budget.used >> 20), (unsigned long long)g_writer->Failures());
    else
        fprintf(stderr, "[gnm-capture] %s\n", err.c_str());
    g_writer.reset();
}

// Shutdown: the captured frame never presented (the game quit during it); what was recorded is
// written. A pass in progress is dropped.
void AtShutdown() {
    if (!g_writer) return;
    delete g_pass;
    g_pass = nullptr;
    if (S.present_idx != g_writer->Frame()) { // the captured frame never started
        fprintf(stderr, "[gnm-capture] quit before frame %llu started; nothing written\n",
                (unsigned long long)g_writer->Frame());
        g_writer.reset();
        return;
    }
    std::string err;
    if (g_writer->Finish(&err))
        fprintf(stderr, "[gnm-capture] frame %llu did not present: %zu passes written to %s at shutdown (%llu MiB raw, "
                        "%llu write failures)\n",
                (unsigned long long)g_writer->Frame(), g_writer->NumPasses(), g_writer->Dir().c_str(),
                (unsigned long long)(g_budget.used >> 20), (unsigned long long)g_writer->Failures());
    else
        fprintf(stderr, "[gnm-capture] %s\n", err.c_str());
    g_writer.reset();
}

// Draw / Dispatch: records a pass of the captured frame; finishes it if it never reached the
// encoder (skipped on the CP thread).
struct CpScope {
    bool on;
    CpScope(const char* type, const char* queue, const char* name, const uint32_t* regs) : on(InFrame()) {
        if (on) Begin(type, queue, name, regs);
    }
    ~CpScope() {
        if (on && g_pass) Finish();
    }
};
// DrawEncode / DispatchEncode: the pass ends with the function, on every return path.
struct EncodeScope {
    bool on;
    EncodeScope() : on(g_pass != nullptr) {
        if (on) StartEncode();
    }
    ~EncodeScope() {
        if (on && g_pass) Finish();
    }
};
} // namespace cap

// =====================================================================================
// Guest memory dispatches (gcn_shader_info.uses_guest_memory; GCN_GUEST_* in gcn_recompiler.h).
// A compute shader that reads or writes buffers through V#s it loads at run time (Uncharted 4's
// GPU copy shader: a table of source and destination V#s) cannot have them bound: it reaches
// guest memory through a page table of 64 MiB guest windows (the no-copy MTLBuffers of
// GuestBuffer). Which windows it needs is only known in the shader, so every such dispatch is
// four kernels in one compute encoder, with buffer barriers between them, using a fault buffer
// slot of its own (GmSlot):
//  1. the probe: the shader with the slot in mode 1. It writes nothing and records the unmapped
//     64 MiB pages it would access, the 1 MiB pages it would read and write, and the accesses it
//     could not make (GCN_GUEST_STATUS_*);
//  2. the gate (gm_gate): it passes if the probe found every page mapped, no status bit and
//     (fast path) no written page outside the prediction. Then it switches the slot to mode 0
//     and writes the dispatch's size as indirect arguments; otherwise a size of zero;
//  3. the pass: the shader again, dispatched with the gate's arguments, so a refused dispatch
//     runs no thread and has no effect;
//  4. the harvest (gm_harvest): moves the slot's non-zero fault words into its summary and
//     resets the slot, so the CPU neither clears nor scans it.
// Sync path (no prediction for the shader yet, a shader with storage or depth images, a captured
// frame): commit and wait once. A dispatch refused for unmapped pages has them mapped and runs again (up to 8
// times); one refused for another status is skipped (logged). The CP thread waits for it, as
// it reads guest memory for later draws (resource tables) that the dispatch may have written.
// Fast path (the 1 MiB pages the shader writes are predicted from its earlier dispatches): the
// dispatch is ticket t (GmSync). Nothing waits for it on the CPU:
//  - fast dispatches encoded back to back form a chain in the open compute encoder; the gate of
//    each also refuses it when the one before it is to run again. Before any other work
//    (GmCloseChain) the GPU signals 2t - 1 of the chain's last ticket and waits for 2t;
//  - a listener reads the gates' verdicts and signals 2t. If a probe met an unmapped page or a
//    written page outside the prediction, the encoder thread instead maps the pages and runs that
//    dispatch and the ones after it again, in order, on a second queue (the GPU holds every later
//    work at 2t), then signals 2t;
//  - the predicted pages are pending GPU writes for the texture hazard checks, and the CP thread
//    waits for t only before it reads one of them for a queue that synchronized after t was
//    handed out (GmCpGuarded), as GCN orders such reads.
// A shader with storage or depth images, or without a prediction yet, takes the sync path.
// =====================================================================================
struct GmSlot {
    id<MTLBuffer> buf = nil;
    uint32_t* f = nullptr;
};

// The slot's summary, after its GCN_GUEST_FAULT_DWORDS fault dwords (written by gm_gate and
// gm_harvest).
constexpr uint32_t kGmSum = GCN_GUEST_FAULT_DWORDS;
constexpr uint32_t kGmGate = 0;     // 0: no gate ran, 1: passed, 2: refused (kGmWhy* bits in kGmWhy)
constexpr uint32_t kGmWhy = 1;
constexpr uint32_t kGmStatus = 2;   // GCN_GUEST_STATUS after the pass (after the probe if refused)
constexpr uint32_t kGmCount = 3;    // non-zero fault words the harvest found
constexpr uint32_t kGmOverflow = 4; // 1: more than kGmMaxEntries (the rest stays in the slot)
constexpr uint32_t kGmArgs = 8;     // the pass's threadgroups x, y, z (indirect dispatch arguments)
constexpr uint32_t kGmEntries = 12; // (fault dword index, value) pairs
constexpr uint32_t kGmMaxEntries = 4096;
constexpr uint32_t kGmSlotDwords = kGmSum + kGmEntries + 2 * kGmMaxEntries;
constexpr uint32_t kGmWhyUnmapped = 1, kGmWhyStatus = 2, kGmWhyWritten = 4, kGmWhyForced = 8, kGmWhyChain = 16;
// refusals that make the dispatch run again (the others skip it, as on the sync path)
constexpr uint32_t kGmWhyRerun = kGmWhyUnmapped | kGmWhyWritten | kGmWhyChain;
// gm_gate flags
constexpr uint32_t kGmGateIndirect = 1, kGmGateCheckWritten = 2, kGmGateRefuse = 4, kGmGateChain = 8;
// Predicted pages per shader (gm_gate gets them as bytes: at most 4 KiB).
constexpr uint32_t kGmMaxPredicted = 1024;
static_assert(kGmSum % 4 == 0, "the indirect arguments must be 16-byte aligned");

// A dispatch's result, read from its slot's summary.
struct GmResult {
    uint32_t gate = 0, why = 0, status = 0;
    GmPages unmapped;      // 64 MiB pages
    GmPages read, written; // 1 MiB pages
};

struct GuestMemoryState {
    // GCN_GUEST_PAGES uint64 (shared). Once bound it is not changed but replaced (a dispatch that
    // has not run yet may use it); replaced tables are kept until their command buffers completed.
    id<MTLBuffer> table = nil;
    bool table_bound = false;
    std::vector<std::pair<uint64_t, id<MTLBuffer>>> old_tables; // (command buffer sequence, table)
    std::vector<uint32_t> pages;     // mapped 64 MiB pages
    std::vector<uint64_t> last_used; // per page: g_mem.tick timestamp of its last access (0: not mapped)
    uint64_t wrong_guesses = 0;      // passes that met a page their probe had not reported
    id<MTLComputePipelineState> gate_pso = nil, harvest_pso = nil;
    id<MTLCommandQueue> queue2 = nil; // re-runs of missed tickets
    id<MTLBuffer> cur_slot = nil;     // the slot BindStage binds as the fault buffer
    std::vector<GmSlot> free_slots;
    std::deque<std::shared_ptr<GmTicket>> tickets; // encoded, not finished (ticket order)
    std::vector<std::shared_ptr<GmTicket>> chain;  // the open chain (g_gms.chain_open)
    id<MTLBuffer> chain_prev = nil;                // the slot of its last dispatch
    bool servicing = false;
    // Draw stages (GmDrawSlot): one fault slot for every draw, always in pass mode
    GmSlot draw_slot;
    uint64_t draw_harvested = ~0ull; // present index of the last harvest of draw_slot
} g_gmem;


// One threadgroup each; fault words and summary as above. GM_* come from GmLibrarySource.
static const char* kGmKernels = R"(
#include <metal_stdlib>
using namespace metal;
struct GateParams { uint dims[3]; uint flags; uint npred; };
// Passes the dispatch if its probe found every page mapped, no status bit and (flag 2) no
// written page outside pred (sorted). Refused (or flag 4): the pass gets zero threadgroups.
// Flag 8: also refused if the previous dispatch of the chain (prev) is to run again.
kernel void gm_gate(device uint* f [[buffer(0)]], constant GateParams& p [[buffer(1)]],
                    constant uint* pred [[buffer(2)]], device const uint* guest_args [[buffer(3)]],
                    device const uint* prev [[buffer(4)]],
                    uint tid [[thread_index_in_threadgroup]], uint nt [[threads_per_threadgroup]]) {
    threadgroup atomic_uint bad;
    if (tid == 0) atomic_store_explicit(&bad, 0u, memory_order_relaxed);
    threadgroup_barrier(mem_flags::mem_threadgroup);
    uint b = 0;
    for (uint i = tid; i < GM_PAGES / 32; i += nt)
        if (f[GM_UNMAPPED + i]) b |= 1u;
    if ((p.flags & 2u) != 0) {
        for (uint i = tid; i < GM_TRACK / 32 && (b & 4u) == 0; i += nt) {
            for (uint w = f[GM_WRITTEN + i]; w != 0; w &= w - 1) {
                const uint page = i * 32 + ctz(w);
                uint lo = 0, hi = p.npred;
                while (lo < hi) {
                    const uint mid = (lo + hi) / 2;
                    if (pred[mid] < page) lo = mid + 1;
                    else hi = mid;
                }
                if (lo == p.npred || pred[lo] != page) {
                    b |= 4u;
                    break;
                }
            }
        }
    }
    if (b != 0) atomic_fetch_or_explicit(&bad, b, memory_order_relaxed);
    threadgroup_barrier(mem_flags::mem_threadgroup);
    if (tid != 0) return;
    uint why = atomic_load_explicit(&bad, memory_order_relaxed);
    if (f[GM_STATUS] != 0) why |= 2u;
    if ((p.flags & 4u) != 0) why |= 8u;
    if ((p.flags & 8u) != 0 && prev[GM_SUM + GM_S_GATE] == 2 && (prev[GM_SUM + GM_S_WHY] & GM_WHY_RERUN) != 0)
        why |= 16u;
    device uint* s = f + GM_SUM;
    s[GM_S_WHY] = why;
    if (why == 0) {
        const bool ind = (p.flags & 1u) != 0;
        s[GM_S_ARGS + 0] = ind ? guest_args[0] : p.dims[0];
        s[GM_S_ARGS + 1] = ind ? guest_args[1] : p.dims[1];
        s[GM_S_ARGS + 2] = ind ? guest_args[2] : p.dims[2];
        f[GM_MODE] = 0;
        s[GM_S_GATE] = 1;
    } else {
        s[GM_S_ARGS + 0] = 0;
        s[GM_S_ARGS + 1] = 0;
        s[GM_S_ARGS + 2] = 0;
        s[GM_S_GATE] = 2;
    }
}
// Moves the non-zero fault words (bitmaps) into the summary list and zeroes them, copies the
// status, and resets the slot to a probe.
kernel void gm_harvest(device uint* f [[buffer(0)]], uint tid [[thread_index_in_threadgroup]],
                       uint nt [[threads_per_threadgroup]]) {
    device uint* s = f + GM_SUM;
    device atomic_uint* count = reinterpret_cast<device atomic_uint*>(s + GM_S_COUNT);
    if (tid == 0) {
        s[GM_S_STATUS] = f[GM_STATUS];
        s[GM_S_OVERFLOW] = 0;
        atomic_store_explicit(count, 0u, memory_order_relaxed);
    }
    threadgroup_barrier(mem_flags::mem_device);
    for (uint i = GM_UNMAPPED + tid; i < GM_SUM; i += nt) {
        const uint w = f[i];
        if (w == 0) continue;
        const uint k = atomic_fetch_add_explicit(count, 1u, memory_order_relaxed);
        if (k < GM_MAX_ENTRIES) {
            s[GM_S_ENTRIES + 2 * k] = i;
            s[GM_S_ENTRIES + 2 * k + 1] = w;
            f[i] = 0;
        } else {
            s[GM_S_OVERFLOW] = 1;
        }
    }
    if (tid == 0) {
        f[GM_MODE] = 1;
        f[GM_STATUS] = 0;
    }
}
)";

std::string GmLibrarySource() {
    char defs[1024];
    snprintf(defs, sizeof(defs),
             "#define GM_PAGES %uu\n#define GM_TRACK %uu\n#define GM_MODE %uu\n#define GM_STATUS %uu\n"
             "#define GM_UNMAPPED %uu\n#define GM_WRITTEN %uu\n#define GM_SUM %uu\n#define GM_S_GATE %uu\n"
             "#define GM_S_WHY %uu\n#define GM_S_STATUS %uu\n#define GM_S_COUNT %uu\n#define GM_S_OVERFLOW %uu\n"
             "#define GM_S_ARGS %uu\n#define GM_S_ENTRIES %uu\n#define GM_MAX_ENTRIES %uu\n#define GM_WHY_RERUN %uu\n",
             GCN_GUEST_PAGES, GCN_GUEST_TRACK_PAGES, GCN_GUEST_MODE, GCN_GUEST_STATUS, GCN_GUEST_UNMAPPED,
             GCN_GUEST_WRITTEN, kGmSum, kGmGate, kGmWhy, kGmStatus, kGmCount, kGmOverflow, kGmArgs, kGmEntries,
             kGmMaxEntries, kGmWhyRerun);
    return std::string(defs) + kGmKernels;
}

bool EnsureGuestMemoryState() {
    if (g_gmem.table) return true;
    if (!g_gms.ev) return false;
    NSError* err = nil;
    id<MTLLibrary> lib = [S.dev newLibraryWithSource:[NSString stringWithUTF8String:GmLibrarySource().c_str()]
                                             options:nil
                                               error:&err];
    id<MTLFunction> gate = [lib newFunctionWithName:@"gm_gate"], harvest = [lib newFunctionWithName:@"gm_harvest"];
    if (gate) g_gmem.gate_pso = [S.dev newComputePipelineStateWithFunction:gate error:&err];
    if (harvest) g_gmem.harvest_pso = [S.dev newComputePipelineStateWithFunction:harvest error:&err];
    if (!g_gmem.gate_pso || !g_gmem.harvest_pso) {
        fprintf(stderr, "[gnm-draw] guest memory kernels failed: %s\n",
                err ? err.localizedDescription.UTF8String : "no function");
        g_gmem.gate_pso = g_gmem.harvest_pso = nil;
        return false;
    }
    g_gmem.table = [S.dev newBufferWithLength:GCN_GUEST_PAGES * sizeof(uint64_t) options:MTLResourceStorageModeShared];
    if (!g_gmem.table) return false;
    S.be->MakeResident(g_gmem.table, GnmResidencyClass::Builtin);
    memset(g_gmem.table.contents, 0, g_gmem.table.length);
    g_gmem.last_used.assign(GCN_GUEST_PAGES, 0);
    return true;
}

GmSlot GmAcquireSlot() {
    if (!g_gmem.free_slots.empty()) {
        GmSlot s = g_gmem.free_slots.back();
        g_gmem.free_slots.pop_back();
        return s;
    }
    GmSlot s;
    s.buf = [S.dev newBufferWithLength:kGmSlotDwords * sizeof(uint32_t) options:MTLResourceStorageModeShared];
    if (!s.buf) return s;
    S.be->MakeResident(s.buf, GnmResidencyClass::Builtin); // slots are pooled for the process lifetime
    s.f = (uint32_t*)s.buf.contents;
    memset(s.f, 0, kGmSlotDwords * sizeof(uint32_t));
    s.f[GCN_GUEST_MODE] = 1;
    return s;
}

// Back to the pool once the GPU is done with it (its harvest ran) and its summary was read.
void GmReleaseSlot(GmSlot& s) {
    if (s.buf) g_gmem.free_slots.push_back(s);
    s = GmSlot{};
}

// Reads a slot's summary after its harvest ran, and makes the slot ready for reuse.
void GmReadSlot(const GmSlot& slot, GmResult* r) {
    uint32_t* f = slot.f;
    uint32_t* s = f + kGmSum;
    r->gate = s[kGmGate];
    r->why = s[kGmWhy];
    r->status = s[kGmStatus];
    r->unmapped.clear();
    r->read.clear();
    r->written.clear();
    const auto add = [r](uint32_t i, uint32_t w) {
        GmPages* to = nullptr;
        uint32_t base = 0;
        if (i >= GCN_GUEST_WRITTEN) to = &r->written, base = GCN_GUEST_WRITTEN;
        else if (i >= GCN_GUEST_READ) to = &r->read, base = GCN_GUEST_READ;
        else if (i >= GCN_GUEST_UNMAPPED) to = &r->unmapped, base = GCN_GUEST_UNMAPPED;
        if (!to) return;
        for (; w; w &= w - 1) to->push_back((i - base) * 32 + (uint32_t)__builtin_ctz(w));
    };
    const uint32_t n = std::min(s[kGmCount], kGmMaxEntries);
    for (uint32_t k = 0; k < n; ++k) add(s[kGmEntries + 2 * k], s[kGmEntries + 2 * k + 1]);
    if (s[kGmOverflow]) {
        // the harvest's list was full: the rest is still in the bitmaps
        for (uint32_t i = GCN_GUEST_UNMAPPED; i < kGmSum; ++i)
            if (f[i]) {
                add(i, f[i]);
                f[i] = 0;
            }
    }
    for (GmPages* v : {&r->unmapped, &r->read, &r->written}) {
        std::sort(v->begin(), v->end());
        v->erase(std::unique(v->begin(), v->end()), v->end());
    }
    s[kGmGate] = s[kGmWhy] = s[kGmStatus] = s[kGmCount] = s[kGmOverflow] = 0;
}

// Consecutive pages as (address, bytes) ranges.
std::vector<std::pair<uint64_t, uint64_t>> GmRanges(const GmPages& pages, uint32_t shift) {
    std::vector<std::pair<uint64_t, uint64_t>> out;
    for (uint32_t p : pages) {
        const uint64_t a = (uint64_t)p << shift;
        if (!out.empty() && out.back().first + out.back().second == a) out.back().second += 1ull << shift;
        else out.push_back({a, 1ull << shift});
    }
    return out;
}

bool GmSubset(const GmPages& a, const GmPages& b) {
    return std::includes(b.begin(), b.end(), a.begin(), a.end());
}

// Queues the invalidation of sampled textures over the pages res's pass wrote outside pred (all
// it wrote without one: the sync path). Any thread; never blocks on the texture cache.
void GmInvalidateOutside(const GmResult& res, const GmPages* pred) {
    if (res.written.empty()) return;
    thread_local GmPages extra;
    extra.clear();
    if (pred) std::set_difference(res.written.begin(), res.written.end(), pred->begin(), pred->end(), std::back_inserter(extra));
    const GmPages& stale = pred ? extra : res.written;
    if (stale.empty()) return;
    std::lock_guard<std::mutex> lk(g_gm_inval.mu);
    for (auto [a, n] : GmRanges(stale, GCN_GUEST_TRACK_SHIFT)) g_gm_inval.ranges.push_back({a, n, ~0ull});
    g_gm_inval.any.store(true, std::memory_order_release);
}

// The no-copy window holding guest page p and the table entry for it: the GPU address of guest
// address p << GCN_GUEST_PAGE_SHIFT. Page 0's window starts at PS4_GNM_WINDOW0_BASE
// (= GCN_GUEST_FIRST_MAPPED, below which the shader never accesses). `access`: Write for compute
// (guest memory stores), Read for draw stages, which only load through guest memory (the
// translator refuses their stores): a window noted written orders every later encoder that uses
// it after this one (alias waits on Metal 3).
static_assert(PS4_GNM_WINDOW0_BASE == GCN_GUEST_FIRST_MAPPED, "page 0's first mapped address");
bool GuestPageWindow(uint32_t p, __strong id<MTLBuffer>* mb, uint64_t* entry, GuestAccess access) {
    const uint64_t start = (uint64_t)p << GCN_GUEST_PAGE_SHIFT;
    const uint64_t first = p == 0 ? PS4_GNM_WINDOW0_BASE : start;
    const uint64_t end = start + (1ull << GCN_GUEST_PAGE_SHIFT);
    if (first >= S.ctx->mem_size) return false;
    uint64_t off = 0;
    // only the no-copy window itself: no read-only copy of a page with holes (it would be made,
    // 64 MiB of it, only to be dropped)
    if (!GuestBuffer(first, std::min<uint64_t>(end, S.ctx->mem_size) - first, access, mb, &off, false) || off != 0)
        return false;
    if ((const uint8_t*)(*mb).contents != (const uint8_t*)S.ctx->mem_base + first) return false;
    *entry = (*mb).gpuAddress - (first - start);
    return true;
}

// Adds the 64 MiB pages to the mapped set (their table entries are written by the next bind).
// queue nullptr: for draws (GmDrawSlot), which are not re-run: they read 0 from such a page. A page
// draws could not map is remembered (g_mem.draw_unmappable, cleared with g_mem.refused) and not
// tried again by every later harvest; it is logged once. For draws the other pages are still mapped
// and *mapped (if not null) counts the pages mapped; for dispatches the first failure ends it (false).
bool GmMapPages(const GmPages& pages, const char* queue, uint64_t code_addr, size_t* mapped = nullptr) {
    static std::unordered_set<uint32_t> draw_logged; // encoder thread
    bool ok = true;
    // a remap clears draw_unmappable (DropRemappedWindows): apply it before that is consulted
    if (!queue && g_remap_pending.load(std::memory_order_acquire)) DropRemappedWindows();
    for (uint32_t p : pages) {
        if (!queue && g_mem.draw_unmappable.count(p)) {
            ok = false;
            continue;
        }
        id<MTLBuffer> mb = nil;
        uint64_t entry = 0;
        if (!GuestPageWindow(p, &mb, &entry, queue ? GuestAccess::Write : GuestAccess::Read)) {
            const unsigned long long a = (unsigned long long)((uint64_t)p << GCN_GUEST_PAGE_SHIFT);
            if (!queue) {
                g_mem.draw_unmappable.insert(p);
                g_gm_stats.draw_unmappable.fetch_add(1, std::memory_order_relaxed);
                if (draw_logged.insert(p).second)
                    RLog("guestmem-draw", "guest page 0x%llx (64 MiB) cannot be mapped: draws read 0 there", a);
                ok = false;
                continue;
            }
            RLog("guestmem", "%s CS 0x%llx skipped: guest page 0x%llx (64 MiB) cannot be mapped", queue,
                 (unsigned long long)code_addr, a);
            return false;
        }
        if (!g_gmem.last_used[p]) g_gmem.pages.push_back(p);
        g_gmem.last_used[p] = g_mem.tick ? g_mem.tick : 1;
        if (mapped) ++*mapped;
    }
    return ok;
}

// The page table with an entry for every mapped page; each window is (re)created through
// GuestBuffer (windows idle for a while are released) and made resident on the encoder. Idle pages
// are dropped first by time so stale loading/menu windows do not remain pinned for 30s at low fps.
// A table that changes after it was bound is copied first (passes encoded earlier keep theirs).
bool BindGuestPageTable(Binder& b, __strong id<MTLBuffer>* out) {
    if (!EnsureGuestMemoryState()) return false;
    // draw stages only load through guest memory: their windows are used read-only
    const bool written = b.stage == Stage::Compute;
    {
        const uint64_t done = CompletedSeq();
        size_t k = 0;
        for (auto& t : g_gmem.old_tables)
            if (t.first > done) g_gmem.old_tables[k++] = t;
        g_gmem.old_tables.resize(k);
    }
    static std::vector<std::pair<uint32_t, uint64_t>>& want = *new std::vector<std::pair<uint32_t, uint64_t>>; // (page, entry); encoder thread only
    static std::vector<id<MTLBuffer>>& windows = *new std::vector<id<MTLBuffer>>;
    want.clear();
    windows.clear();
    const uint64_t* cur = (const uint64_t*)g_gmem.table.contents;
    const uint64_t now = g_mem.tick;
    const uint64_t page_idle_ns =
        g_mem.over.load(std::memory_order_relaxed) ? 4000000000ull : g_mem.policy.idle_ns;
    bool change = false;
    size_t n = 0;
    for (uint32_t p : g_gmem.pages) {
        if (page_idle_ns && now > g_gmem.last_used[p] && now - g_gmem.last_used[p] >= page_idle_ns) {
            g_gmem.last_used[p] = 0;
            want.push_back({p, 0});
            change |= cur[p] != 0;
            continue;
        }
        g_gmem.pages[n++] = p;
        id<MTLBuffer> mb = nil;
        uint64_t entry = 0;
        if (!GuestPageWindow(p, &mb, &entry, written ? GuestAccess::Write : GuestAccess::Read))
            entry = 0; // the next probe reports it again
        else windows.push_back(mb);
        want.push_back({p, entry});
        change |= cur[p] != entry;
    }
    g_gmem.pages.resize(n);
    if (change) {
        if (g_gmem.table_bound) {
            id<MTLBuffer> t = [S.dev newBufferWithLength:g_gmem.table.length options:MTLResourceStorageModeShared];
            if (!t) return false;
            memcpy(t.contents, g_gmem.table.contents, g_gmem.table.length);
            S.be->MakeResident(t, GnmResidencyClass::Builtin);
            // passes encoded so far (up to the open seq) keep reading the old table
            S.be->Evict(g_gmem.table, OpenSeqMax());
            g_gmem.old_tables.push_back({S.committed_seq + 1, g_gmem.table});
            g_gmem.table = t;
            g_gmem.table_bound = false;
        }
        uint64_t* table = (uint64_t*)g_gmem.table.contents;
        for (auto [p, e] : want) table[p] = e;
    }
    for (id<MTLBuffer> mb : windows) b.Use(mb, written);
    windows.clear();
    g_gmem.table_bound = true;
    *out = g_gmem.table;
    return true;
}

std::string GuestStatusText(uint32_t st) {
    std::string t;
    const auto add = [&](uint32_t bit, const char* what) {
        if (!(st & bit)) return;
        if (!t.empty()) t += ", ";
        t += what;
    };
    add(GCN_GUEST_STATUS_UNMAPPED, "an unmapped guest page");
    add(GCN_GUEST_STATUS_FORMAT, "a V# format other than 32-bit uint/sint/float");
    add(GCN_GUEST_STATUS_SWIZZLE, "a swizzled V#");
    add(GCN_GUEST_STATUS_RANGE, "an address past 40 bits or in the first 64 KiB");
    add(GCN_GUEST_STATUS_UNALIGNED, "an unaligned dword");
    return t;
}

// Marks the 64 MiB pages of the 1 MiB pages read / written as used now.
void TouchGuestPages(const GmResult& r) {
    const uint64_t now = g_mem.tick ? g_mem.tick : 1;
    for (const GmPages* v : {&r.read, &r.written})
        for (uint32_t t : *v) {
            const uint32_t p = t >> (GCN_GUEST_PAGE_SHIFT - GCN_GUEST_TRACK_SHIFT);
            if (g_gmem.last_used[p]) g_gmem.last_used[p] = now;
        }
}

// ---- Predictions: the 1 MiB pages each shader (permutation) wrote so far ----
struct GmPredictions {
    std::mutex mu;
    std::unordered_map<uint64_t, std::shared_ptr<const GmPages>> by_shader;
} g_gm_pred;

std::shared_ptr<const GmPages> GmPredict(uint64_t uid) {
    std::lock_guard<std::mutex> lk(g_gm_pred.mu);
    auto it = g_gm_pred.by_shader.find(uid);
    return it == g_gm_pred.by_shader.end() ? nullptr : it->second;
}

// Adds pages a dispatch of the shader wrote (a union that only grows; it starts over from these
// pages if it would exceed kGmMaxPredicted).
void GmLearn(uint64_t uid, const GmPages& written) {
    std::lock_guard<std::mutex> lk(g_gm_pred.mu);
    auto& cur = g_gm_pred.by_shader[uid];
    if (cur && GmSubset(written, *cur)) return;
    auto next = std::make_shared<GmPages>();
    if (cur) std::set_union(cur->begin(), cur->end(), written.begin(), written.end(), std::back_inserter(*next));
    else *next = written;
    if (next->size() > kGmMaxPredicted) *next = written;
    if (next->size() > kGmMaxPredicted) next->resize(kGmMaxPredicted + 1); // too many: no fast path
    cur = std::move(next);
}

uint64_t GuestMemoryWrongGuesses() { return g_gmem.wrong_guesses; }

} // namespace

GuestMemoryStats GetGuestMemoryStats() {
    GuestMemoryStats st;
    st.sync = g_gm_stats.sync.load();
    st.fast = g_gm_stats.fast.load();
    st.reruns = g_gm_stats.reruns.load();
    st.refused = g_gm_stats.refused.load();
    st.mispredicted = g_gm_stats.mispredicted.load();
    st.cp_waits = g_gm_stats.cp_waits.load();
    st.cp_wait_us = g_gm_stats.cp_wait_us.load();
    st.chains = g_gm_stats.chains.load();
    st.rerun_wait_us = g_gm_stats.rerun_wait_us.load();
    st.rerun_wait_max_us = g_gm_stats.rerun_wait_max_us.load();
    st.no_slot = g_gm_stats.no_slot.load();
    st.draw_mapped = g_gm_stats.draw_mapped.load();
    st.draw_harvests = g_gm_stats.draw_harvests.load();
    st.draw_unmappable = g_gm_stats.draw_unmappable.load();
    st.no_indirect = g_gm_stats.no_indirect.load();
    st.pass_failed = g_gm_stats.pass_failed.load();
    st.waits = S.n_waits_total.load();
    st.final_ticket = std::min<uint64_t>(GmResolved(), g_gms.issued.load());
    return st;
}

bool Hung() { return S.hung; }

void TestWithholdNextTicket() { g_gms.withhold_next.store(true); }

void TestFailNextChain() { g_gms.fail_next_chain.store(true); }

void TestHoldTextureCacheLock(bool hold) {
    if (!S.tex) return;
    if (hold) S.tex->TestMutex().lock();
    else S.tex->TestMutex().unlock();
}

namespace {

// ---- T# tables a shader indexes at run time (gcn_image_table) ----
// Written by the encoder thread, read by GetImageTableStats from any thread.
struct AtomicTableStats {
    std::atomic<uint64_t> bound{0}, empty{0}, rejected{0}, unmapped{0}, hazard_drains{0}, hazard_completed{0},
        hazard_skips{0};
} g_table_stats;
bool g_address_check = false; // gcn_set_image_address_check installed (Init)
struct StageImages;
void DecodeStageImages(const Shader* s, const std::vector<uint32_t>& flat, StageImages* out);

// Entries of the tables of one binding of a stage, per table (bound / empty / rejected /
// unmapped, with the first unmapped T# address).
struct TableEntryCounts {
    static constexpr uint32_t kMax = 128;
    uint32_t bound[kMax] = {}, empty[kMax] = {}, rejected[kMax] = {}, unmapped[kMax] = {};
    uint64_t first_unmapped[kMax] = {};
};

// One table entry as BindStage bound it: a texture, an all-zero T# (past the table, or a loop
// entry the draw does not reach), or a T# for which no texture could be bound. c: the shader's counts
// for LogTableEntries, nullptr once they were logged (only the totals are counted then).
void NoteTableEntry(const Shader* s, const std::vector<uint32_t>& flat, uint32_t i, bool bound, TableEntryCounts* c) {
    const gcn_image_binding& ib = s->imgs[i];
    const uint32_t t = std::min(ib.table, TableEntryCounts::kMax - 1);
    if (bound) {
        if (c) c->bound[t]++;
        g_table_stats.bound.fetch_add(1, std::memory_order_relaxed);
        return;
    }
    // the raw dwords the SRT program copied (SingleLoad: consecutive flatbuf dwords)
    bool zero = true;
    const uint32_t nd = ib.is_r128 ? 4 : 8;
    for (uint32_t k = 0; k < nd; ++k) {
        const uint32_t at = ib.sharp.offsets[k];
        if (at < flat.size() && flat[at] != 0) zero = false;
    }
    if (zero) {
        if (c) c->empty[t]++;
        g_table_stats.empty.fetch_add(1, std::memory_order_relaxed);
        return;
    }
    // a T# at a provably unmapped address (gcn_set_image_address_check) is told apart from one no
    // texture could be made of, so a real texture hidden by the address check would show
    const uint32_t d0 = ib.sharp.offsets[0] < flat.size() ? flat[ib.sharp.offsets[0]] : 0;
    const uint32_t d1 = ib.sharp.offsets[1] < flat.size() ? flat[ib.sharp.offsets[1]] : 0;
    // base_address is T# bits 0-37 (dword 1 bits 6-7: mtype_l2, then min_lod)
    const uint64_t addr = ((uint64_t)d0 | (uint64_t)(d1 & 0x3F) << 32) << 8;
    if (g_address_check && !GuestAddressMapped(S.ctx, addr)) {
        if (c && !c->unmapped[t]) c->first_unmapped[t] = addr;
        if (c) c->unmapped[t]++;
        g_table_stats.unmapped.fetch_add(1, std::memory_order_relaxed);
    } else {
        if (c) c->rejected[t]++;
        g_table_stats.rejected.fetch_add(1, std::memory_order_relaxed);
    }
}

// Once per shader, at its first binding: what its tables' entries held.
void LogTableEntries(const Shader* s, const TableEntryCounts& c) {
    if (s->tables_logged.exchange(true, std::memory_order_relaxed)) return;
    static const char* const kinds[] = {"none", "records", "indexed", "loop", "bitscan", "scalar-index", "runs"};
    for (uint32_t t = 0; t < s->tables.size(); ++t) {
        const gcn_image_table& tb = s->tables[t];
        const uint32_t k = std::min(t, TableEntryCounts::kMax - 1);
        fprintf(stderr,
                "[gnm-draw] shader 0x%llx (hw %u) T# table %u (%s, buffer %u dword %u + %u * index, %u site(s)): "
                "%u entries bound for %u reached: %u texture(s), %u empty, %u rejected, %u unmapped (first 0x%llx)\n",
                (unsigned long long)s->code_addr, s->hw, t, kinds[tb.kind < 7 ? tb.kind : 0], tb.table_buffer,
                tb.first_dw, tb.stride_dw, tb.num_sites, tb.num_entries, tb.reached, c.bound[k], c.empty[k],
                c.rejected[k], c.unmapped[k], (unsigned long long)c.first_unmapped[k]);
    }
}

// Read ranges belong to the original CP snapshot, including every intermediate pointer.
// Rediscovering them here could follow a pointer the GPU already replaced and miss the hazard.
// A completed-since-snapshot write still invalidates the copy; draining only currently pending
// writes is insufficient. Rebuild every stage after a hit so no stage keeps pre-drain data.
const char* const kCapFlatHazardSkip = "GPU-written flattened shader data no longer fits the permutation";

struct FlatStage {
    const Shader* s = nullptr; // nullptr: no such stage
    const uint32_t* ud = nullptr;
    const gcn_runtime_info* rt = nullptr;
    std::vector<uint32_t>* flat = nullptr;
    StageImages* img = nullptr;
    std::vector<std::array<uint64_t, 2>>* reads = nullptr;
};

// PS4_GNM_FILL_HLE=3: the encoder is about to drain the GPU for a draw's or dispatch's tables. True if
// only fills ask for it, which PS4_GNM_FILL_HLE=1 knows: what is pending now would go on pending.
static bool NoteFillDrain(const FlatStage* st, uint32_t n, uint64_t snap) {
    const uint64_t done = CompletedSeq();
    for (uint32_t k = 0; k < n; ++k) {
        if (!st[k].s || !st[k].reads) continue;
        for (const auto& read : *st[k].reads)
            for (const auto& writes : S.other_writes) {
                uint64_t seq = 0;
                if (!writes.OverlapsAfter(read[0], read[1], snap, nullptr, &seq) || seq <= done) continue;
                g_fill_stats.drains_both.fetch_add(1, std::memory_order_relaxed);
                return false;
            }
    }
    g_fill_stats.drains_fill.fetch_add(1, std::memory_order_relaxed);
    const uint64_t ns = HostNs();
    for (const GpuWrite& w : S.gpu_written) g_fill_spared.Add(w.addr, w.size, ns);
    for (const auto& f : S.inflight_written)
        if (f.first > done)
            for (const GpuWrite& w : f.second) g_fill_spared.Add(w.addr, w.size, ns);
    return true;
}

bool ResolveFlatHazards(const FlatStage* st, uint32_t n, uint64_t snap, bool* refreshed = nullptr) {
    if (refreshed) *refreshed = false;
    PruneTableWrites();
    if (S.table_writes[kTgtMain].Empty() && S.table_writes[kTgtAsync].Empty()) return true;
    GpuWrite hit{};
    // Only a write that has not completed yet needs the GPU drained: one that completed after the
    // CP's snapshot is already in guest memory, so reading the data again (below) is enough.
    // Draining on a completed write stalled the encoder once per draw of a batch that reads the
    // same range, which is what the open-sea chapter's per-frame compute-written constants do.
    // Every read of every stage is judged (JudgeFlatHazard): other stages or ranges may depend on
    // later writes than the first hit, on either queue.
    const auto judge = [&] {
        return JudgeFlatHazard(st, n, CompletedSeq(), [&](uint64_t a, uint64_t size, uint64_t* newest) {
            GpuWrite w{};
            if (!OverlapsWriteAfter(a, size, snap, &w, newest)) return false;
            if (!hit.size) hit = w;
            return true;
        });
    };
    const FlatHazard hazard = judge();
    if (!hazard.hit) return true;
    const Shader* hit_s = st[hazard.stage].s;
    const std::array<uint64_t, 2> hit_read = hazard.read;
    // Reading the data again loses what the CP knew of writes the GPU has not done (g_known_writes).
    const auto fills_pending = [&] {
        const uint64_t done = CompletedSeq();
        for (auto& writes : S.fill_writes) writes.Prune(done);
        for (uint32_t k = 0; k < n; ++k) {
            if (!st[k].s || !st[k].reads) continue;
            for (const auto& read : *st[k].reads)
                for (const auto& writes : S.fill_writes)
                    if (writes.Overlaps(read[0], read[1])) return true;
        }
        return false;
    };
    bool pending = hazard.pending || fills_pending();
    g_table_stats.hazard_drains.fetch_add(1, std::memory_order_relaxed);
    char key[64];
    snprintf(key, sizeof(key), "flat-hazard-%llx", (unsigned long long)hit_s->code_addr);
    RLog(key, "shader 0x%llx: flattened read 0x%llx+0x%llx written by GPU work pending when the CP read it "
              "(0x%llx+0x%llx): %s, shader data read again",
         (unsigned long long)hit_s->code_addr, (unsigned long long)hit_read[0], (unsigned long long)hit_read[1],
         (unsigned long long)hit.addr, (unsigned long long)hit.size,
         pending ? "draining" : "the write completed since");
    for (;;) {
        if (pending) {
            g_fill_only_drain = g_fill_check && NoteFillDrain(st, n, snap);
            Commit();
            WaitAll();
            g_fill_only_drain = false;
            if (S.hung) return false;
        }
        for (uint32_t k = 0; k < n; ++k) {
            const Shader* s = st[k].s;
            if (!s) continue;
            BuildFlat(s, st[k].ud, st[k].flat, st[k].reads);
            if (st[k].img) DecodeStageImages(s, *st[k].flat, st[k].img);
        }
        // Read again without a drain, the data may name other ranges than the CP's copy did (a
        // pointer the completed write changed), and a write of one of those may still be pending.
        if (pending) break;
        pending = judge().pending || fills_pending();
        if (!pending) break;
    }
    if (!pending) g_table_stats.hazard_completed.fetch_add(1, std::memory_order_relaxed);
    for (uint32_t k = 0; k < n; ++k) {
        const Shader* s = st[k].s;
        if (!s) continue;
        const gcn_shader* shaders[] = {s->sh};
        if (gcn_shader_find_compatible_flat(shaders, 1, st[k].ud, st[k].flat->data(),
                                            st[k].flat->size(), st[k].rt, ReadGuest, S.ctx) == 0) continue;
        g_table_stats.hazard_skips.fetch_add(1, std::memory_order_relaxed);
        char why[256];
        gcn_shader_explain_mismatch(s->sh, st[k].ud, st[k].rt, ReadGuest, S.ctx, why, sizeof(why));
        snprintf(key, sizeof(key), "flat-hazard-skip-%llx", (unsigned long long)s->code_addr);
        RLog(key, "shader 0x%llx: GPU-written shader data no longer fits its permutation (%s): skipped",
             (unsigned long long)s->code_addr, why);
        return false;
    }
    if (refreshed) *refreshed = true;
    return true;
}

// Draw stages that load through guest memory (gcn_shader_info.uses_guest_memory in a VS or PS:
// ADDR64 loads, loads through V#s loaded at run time; the translator refuses guest memory stores
// outside compute). They bind the page table like a dispatch, and as their fault buffer one slot
// shared by every such draw that stays in pass mode (GCN_GUEST_MODE 0): a draw is not probed and
// not run again, so a load from a 64 MiB page that is not mapped yet reads 0 and sets the page's
// bit and GCN_GUEST_STATUS_UNMAPPED. Each such draw first reads the status dword the GPU wrote
// so far (before its page table is bound): with a status bit, the pages met unmapped are mapped
// for this draw and the later ones. The GPU sets the bits and only this clears them; a
// bit set while it is cleared is set again by the next draw that meets the page. Once per present
// the 64 MiB pages whose 1 MiB pages the draws read keep their last use (kGuestPageIdlePresents).
// Draws of shaders without guest memory never come here.
id<MTLBuffer> GmDrawSlot() {
    if (!EnsureGuestMemoryState()) return nil;
    GmSlot& slot = g_gmem.draw_slot;
    if (!slot.buf) {
        // Not hazard tracked: the draws only set bits in it (atomic ORs, in any order) and the CPU
        // reads and clears them; tracked, every render pass with such a draw would wait for the
        // previous one (Metal 3), as the slot is the one buffer these draws write.
        slot.buf = [S.dev newBufferWithLength:kGmSlotDwords * sizeof(uint32_t)
                                      options:MTLResourceStorageModeShared | MTLResourceHazardTrackingModeUntracked];
        if (!slot.buf) return nil;
        S.be->MakeResident(slot.buf, GnmResidencyClass::Builtin); // kept for the process lifetime
        slot.f = (uint32_t*)slot.buf.contents;
        memset(slot.f, 0, kGmSlotDwords * sizeof(uint32_t));
        slot.f[GCN_GUEST_MODE] = 0;
    }
    uint32_t* f = slot.f;
    if (__atomic_load_n(&f[GCN_GUEST_STATUS], __ATOMIC_RELAXED)) {
        const uint32_t status = __atomic_exchange_n(&f[GCN_GUEST_STATUS], 0u, __ATOMIC_RELAXED);
        if (status & ~GCN_GUEST_STATUS_UNMAPPED)
            RLog("guestmem-draw", "a draw's guest memory access was not made (status 0x%x: format, swizzle, "
                                  "range or alignment; GCN_GUEST_STATUS_*)", status & ~GCN_GUEST_STATUS_UNMAPPED);
        GmPages unmapped;
        for (uint32_t i = 0; i < GCN_GUEST_PAGES / 32; ++i) {
            if (!__atomic_load_n(&f[GCN_GUEST_UNMAPPED + i], __ATOMIC_RELAXED)) continue;
            for (uint32_t w = __atomic_exchange_n(&f[GCN_GUEST_UNMAPPED + i], 0u, __ATOMIC_RELAXED); w; w &= w - 1)
                unmapped.push_back(i * 32 + (uint32_t)__builtin_ctz(w));
        }
        g_gm_stats.draw_harvests.fetch_add(1, std::memory_order_relaxed);
        size_t mapped = 0;
        if (!unmapped.empty()) GmMapPages(unmapped, nullptr, 0, &mapped);
        if (mapped) g_gm_stats.draw_mapped.fetch_add(mapped, std::memory_order_relaxed);
    }
    if (g_gmem.draw_harvested != S.present_idx) {
        g_gmem.draw_harvested = S.present_idx;
        const uint64_t now = g_mem.tick ? g_mem.tick : 1;
        constexpr uint32_t kTrackPerPage = 1u << (GCN_GUEST_PAGE_SHIFT - GCN_GUEST_TRACK_SHIFT); // 64
        for (uint32_t i = 0; i < GCN_GUEST_TRACK_PAGES / 32; ++i) {
            if (!__atomic_load_n(&f[GCN_GUEST_READ + i], __ATOMIC_RELAXED)) continue;
            // exchange, as the UNMAPPED loop: a bit the GPU sets between a load and a store is kept
            if (!__atomic_exchange_n(&f[GCN_GUEST_READ + i], 0u, __ATOMIC_RELAXED)) continue;
            const uint32_t p = i * 32 / kTrackPerPage;
            if (g_gmem.last_used[p]) g_gmem.last_used[p] = now;
        }
    }
    return slot.buf;
}

bool BindStage(const Shader* s, const uint32_t ud[16], const std::vector<uint32_t>& flat, Binder& b,
               const BindCtx& bc, const gcn_push_data& push, std::string* why) {
    (void)ud;
    static const bool dumpflat = getenv("PS4_GNM_TRACE_BUFS") != nullptr;
    if (ShouldTrace()) {
        if (dumpflat) {
            fprintf(stderr, "[gnm-trace]    flatbuf (%u dw):", s->info.flatbuf_size_dw);
            for (uint32_t k = 0; k < flat.size() && k < 128; ++k)
                fprintf(stderr, "%s%08x", (k % 16) ? " " : "\n[gnm-trace]      ", flat[k]);
            fprintf(stderr, "\n");
        }
    }

    // Per-stage copy: buf_sizes holds this shader's guest buffer sizes. The shaders range
    // check every buffer access against them like GCN does (OOB stores/atomics dropped, OOB
    // loads return 0) - games rely on it, e.g. compute dispatches rounded up to whole thread
    // groups whose extra threads store past the end of the buffer (TLOU cloth simulation
    // clobbering the next heap block's header -> crash on world reload).
    gcn_push_data pd = push;
    static const char* bounds_mode = getenv("PS4_GNM_BOUNDS"); // debug: off | raw
    const bool bounds_off = bounds_mode && !strcmp(bounds_mode, "off");
    memset(pd.buf_sizes, bounds_off ? 0xff : 0, sizeof(pd.buf_sizes));
    // Shaders with more buffers than Metal slots reach their guest buffers through an argument
    // buffer: a table of GPU addresses (gcn_shader_info.msl_argument_buffer).
    static std::vector<uint64_t>& argtab = *new std::vector<uint64_t>; // encoder state
    const size_t argtab_n = s->info.msl_argument_buffer >= 0 ? s->info.msl_argument_buffer_entries : 0;
    if (argtab_n) {
        argtab.assign(argtab_n, S.dummy.gpuAddress);
        b.Use(S.dummy, false);
    } else {
        argtab.clear();
    }
    for (uint32_t i = 0; i < s->bufs.size(); ++i) {
        const gcn_buffer_binding& bb = s->bufs[i];
        if (bb.num_msl_buffers == 0 && bb.msl_arg_index >= argtab.size()) continue;
        id<MTLBuffer> mb = nil;
        uint64_t off = 0;
        switch (bb.type) {
        case GCN_BUFFER_GUEST: {
            uint32_t v[4];
            gcn_buffer_desc bd{};
            if (gcn_shader_fetch_buffer_sharp(s->sh, i, flat.data(), s->code_addr, v)) {
                gcn_decode_buffer(v, &bd);
            }
            if (bd.base_address == 0 || bd.size_bytes == 0) {
                mb = S.dummy;
                break;
            }
            uint64_t base = bd.base_address;
            if (static const bool lb = getenv("PS4_GNM_LOG_BIGBUF") != nullptr; lb && bd.size_bytes > (1u << 20)) {
                static std::set<uint64_t>& seen = *new std::set<uint64_t>;
                if (seen.insert(s->code_addr * 64 + i).second)
                    fprintf(stderr, "[gnm-bigbuf] shader 0x%llx buf %u: base 0x%llx size 0x%x stride %u nrec 0x%x%s\n",
                            (unsigned long long)s->code_addr, i, (unsigned long long)bd.base_address, bd.size_bytes,
                            bd.stride, bd.num_records, bb.is_written ? " written" : "");
            }
            const bool unbounded = bd.size_bytes >= 0x80000000u;
            if (unbounded) bd.size_bytes = 64u << 20; // "unbounded" V#: a guess, never an exact write
            if (base & 3) {
                // Bound at the dword below: the shader is specialized on base & 3 and reads its
                // dwords shifted by that many bytes (gcn BufferSpecialization::misalign); the
                // bounds limit below includes the bytes below the base.
                base &= ~3ull;
            }
            // misaligned: the binding also covers the partial dword holding the buffer's last
            // bytes (the shader reads guest dword i from bound dwords i and i+1)
            const uint32_t bound_bytes = base == bd.base_address
                                             ? bd.size_bytes
                                             : (bd.size_bytes + (uint32_t)(bd.base_address - base) + 3) & ~3u;
            if (!GuestBuffer(base, bound_bytes, bb.is_written ? GuestAccess::Write : GuestAccess::Read, &mb, &off)) {
                RLog("buf-range", "shader 0x%llx: buffer %u out of range (0x%llx+0x%x)",
                     (unsigned long long)s->code_addr, i, (unsigned long long)base, bd.size_bytes);
                mb = S.dummy;
                off = 0;
                break;
            }
            if (cap::g_pass) cap::NoteBuffer(b.stage, i, v, base, bound_bytes, bd.stride, bb.is_written);
            if (ShouldTrace()) {
                fprintf(stderr, "[gnm-trace]    buf[%u] 0x%llx size %u stride %u%s\n", i, (unsigned long long)base,
                        bd.size_bytes, bd.stride, bb.is_written ? " written" : "");
                if (bd.stride == 32 && bd.size_bytes > 4096) TraceVertexStream(bd.base_address);
                static const bool dumpbufs = getenv("PS4_GNM_TRACE_BUFS") != nullptr;
                if (dumpbufs && bd.size_bytes <= 512) {
                    const uint32_t* w = (const uint32_t*)(S.ctx->mem_base + base);
                    for (uint32_t k = 0; k < bd.size_bytes / 4; k += 8) {
                        fprintf(stderr, "[gnm-trace]      %3u:", k);
                        for (uint32_t j = k; j < k + 8 && j < bd.size_bytes / 4; ++j) fprintf(stderr, " %08x(%g)", w[j], AsF(w[j]));
                        fprintf(stderr, "\n");
                    }
                }
            }
            if (bb.buffer_slot < GCN_MAX_BUFFERS) {
                // the exact guest bytes from the bound base (the shader derives its dword limits)
                uint32_t lim = bd.size_bytes + (uint32_t)(bd.base_address - base);
                if (bounds_off) lim = 0xffffffffu;
                else if (bounds_mode && !strcmp(bounds_mode, "raw") && bd.stride != 0) lim = 64u << 20;
                pd.buf_sizes[bb.buffer_slot] = lim;
            }
            if (static const char* ww = getenv("PS4_GNM_WATCH_WRITES"); ww && bb.is_written) {
                // debug: which shaders write a buffer containing (or ending right below) addr
                static const uint64_t wa = strtoull(ww, nullptr, 16);
                static int nlog = 0;
                if (nlog < 200 && wa >= bd.base_address && wa < bd.base_address + bd.size_bytes + 0x100000) {
                    nlog++;
                    fprintf(stderr, "[gnm-watchw] submit %llu shader 0x%llx (pgm 0x%llx) buf %u: base 0x%llx size 0x%x stride %u "
                            "nrec %u swz %d tid %d groups %u thr %u%s\n", (unsigned long long)S.submit_idx,
                            (unsigned long long)s->code_addr, (unsigned long long)s->info.pgm_hash, i,
                            (unsigned long long)bd.base_address, bd.size_bytes,
                            bd.stride, bd.num_records, (int)bd.swizzle_enable, (int)bd.add_tid_enable,
                            bc.num_workgroups, (*bc.regs)[0x2E07] & 0xffff, wa < bd.base_address + bd.size_bytes ? " (inside)" : " (just past end)");
                }
            }
            if (bb.is_written) {
                if (const auto* known = b.stage == Stage::Compute ? S.known_write : nullptr) {
                    NoteGpuWrite(known->addr, known->Bytes(), true);
                    NoteBufferStore(known->addr, known->Bytes());
                } else {
                    NoteGpuWrite(base, bd.size_bytes);
                    if (!unbounded) NoteBufferStore(bd.base_address, bd.size_bytes);
                }
                // a fill of CMASK/HTILE is a fast clear; a read-modify-write is not
                auto mit = S.meta.find(base);
                if (mit != S.meta.end() && b.stage == Stage::Compute && !bb.is_read && IsBufferFill(s, flat))
                    ArmMetaClear(mit->second, bd.size_bytes, S.committed_seq + 1);
            }
            break;
        }
        case GCN_BUFFER_FLATBUF:
            for (uint32_t k = 0; k < bb.num_msl_buffers; ++k)
                b.Bytes(flat.data(), flat.size() * 4, bb.msl_buffers[k]);
            continue;
        case GCN_BUFFER_GDS:
            mb = S.gds_buf;
            break;
        case GCN_BUFFER_BDA_PAGETABLE:
            // a draw stage: map the pages earlier draws met unmapped before the table is bound
            if (b.stage != Stage::Compute && !GmDrawSlot()) {
                if (why) *why = "no guest memory fault buffer for draws";
                return false;
            }
            if (!BindGuestPageTable(b, &mb)) {
                if (why) *why = "no guest memory page table";
                return false;
            }
            break;
        case GCN_BUFFER_FAULT_BUFFER:
            if (!(mb = b.stage == Stage::Compute ? g_gmem.cur_slot : GmDrawSlot())) {
                if (why) *why = "no guest memory fault buffer";
                return false;
            }
            break;
        case GCN_BUFFER_SHARED_MEMORY: {
            // shadPS4: lds_size = SharedMemSize * NumWorkgroups, zero filled
            uint32_t lds = s->info.shared_memory_size ? s->info.shared_memory_size : 32768;
            size_t sz = (size_t)lds * std::max(1u, bc.num_workgroups);
            if (sz > (256u << 20)) {
                if (why) *why = "LDS spill buffer too large";
                return false;
            }
            void* ptr;
            size_t aoff;
            if (!S.arena.Alloc(S.dev, sz, 256, &mb, &aoff, &ptr)) return false;
            memset(ptr, 0, sz);
            off = aoff;
            break;
        }
        case GCN_BUFFER_CLIP_PLANES: {
            float planes[24];
            for (int k = 0; k < 24; ++k) planes[k] = AsF((*bc.regs)[0xA16F + k]);
            for (uint32_t k = 0; k < bb.num_msl_buffers; ++k) b.Bytes(planes, sizeof(planes), bb.msl_buffers[k]);
            continue;
        }
        default:
            mb = S.dummy;
            break;
        }
        for (uint32_t k = 0; k < bb.num_msl_buffers; ++k) b.Buffer(mb, off, bb.msl_buffers[k]);
        if (bb.msl_arg_index < argtab.size() && mb) {
            argtab[bb.msl_arg_index] = mb.gpuAddress + off;
            if (mb != S.dummy) b.Use(mb, bb.is_written);
        }
    }

    // the counts (3 KB) only for a shader whose tables are logged at this binding
    std::optional<TableEntryCounts> table_counts;
    if (!s->tables.empty() && !b.textures_in && !s->tables_logged.load(std::memory_order_relaxed)) table_counts.emplace();
    // textures_in (the pass of every guest memory dispatch, which binds what its probe bound, and a
    // re-run): no image lookups; the table entries were counted where they were looked up (at the
    // probe, so a guest memory dispatch counts them once per probe)
    if (b.textures_in)
        for (auto& [slot, t] : *b.textures_in) {
            if (slot < kMaxTextureSlots) b.Texture(t, slot);
            else b.ArgTexture(t, slot - kMaxTextureSlots, argtab);
        }
    static const bool tex_memo_on = TexMemoEnabled();
    const bool memo_stage = tex_memo_on && !cap::g_pass && !ShouldTrace();
    for (uint32_t i = 0; !b.textures_in && i < s->imgs.size(); ++i) {
        const gcn_image_binding& ib = s->imgs[i];
        const uint32_t nb = std::max(1u, ib.num_bindings);
        // a plain sampled image whose T# was looked up before (TexMemo)
        TexMemo* memo = nullptr;
        uint64_t memo_version = 0;
        if (memo_stage && nb == 1 && !ib.is_depth && !ib.is_storage && ib.table == UINT32_MAX && ib.mip_fallback_mode == 0) {
            if (const uint32_t* raw = StageImageRaw(s, flat, i)) {
                GmApplyInvalidations(); // as the lookup does (SampledTexture)
                memo_version = S.tex->LookupVersion();
                const uint32_t want = (uint32_t)ShaderTextureType(ib) << 1 | (ib.is_r128 ? 1u : 0u);
                memo = &TexMemoSlot(raw, want);
                if (memo->version == memo_version && memo->want == want && memcmp(memo->raw, raw, sizeof(memo->raw)) == 0) {
                    g_tex_memo_hits++;
                    S.tex->TouchSampled(memo->entry);
                    if (ib.msl_arg_index != UINT32_MAX) b.ArgTexture(memo->view, ib.msl_arg_index, argtab);
                    else b.Texture(memo->view, ib.msl_texture);
                    continue;
                }
                g_tex_memo_misses++;
                memcpy(memo->raw, raw, sizeof(memo->raw)); // taken by this lookup; complete once version is set
                memo->want = want;
                memo->version = 0;
            }
        }
        bool memo_store = false;
        id<MTLTexture> tex = nil;
        ImageDesc img;
        const ImageDesc* staged = StageImage(s, flat, i, &img);
        if (staged && staged != &img) img = *staged; // a copy: SelectMipLevel and MipChainFor change it
        const bool have = staged && img.valid && img.address && img.address < S.ctx->mem_size;
        if (cap::g_pass && have)
            cap::NoteImage(b.stage, i, img, ib.is_storage, ib.is_depth,
                           ib.table == UINT32_MAX ? -1 : (int32_t)ib.table,
                           ib.table == UINT32_MAX ? -1 : (int32_t)ib.table_entry);
        if (have) {
            if (ib.is_depth) {
                tex = DepthTargetFor(img.address, img);
                if (!tex) tex = DepthFromMemory(img, false);
                if (!tex) RLog("depth-tex", "depth texture at 0x%llx (fmt %u/%u %ux%u tile %u) not a known depth target",
                               (unsigned long long)img.address, img.raw_dfmt, img.raw_nfmt, img.width, img.height,
                               (uint32_t)img.tile_mode);
            } else if (ib.is_storage) {
                SelectMipLevel(&img); // MipChainSources reads the levels back
                tex = S.tex->GetStorageTexture(img);
                if (tex) {
                    // storage writes go to a GPU-owned texture
                    S.storage_bound.emplace_back(img.address, tex);
                    if (LinearStore ls; b.stage == Stage::Compute && LinearStoreLayout(img, &ls))
                        S.linear_stores.emplace_back(ls, tex);
                    if (cap::g_pass) cap::NoteStorage(tex);
                } else {
                    RLog("storage-tex", "storage image unsupported (fmt %u/%u %ux%u type %u)",
                         img.raw_dfmt, img.raw_nfmt, img.width, img.height, (uint32_t)img.type);
                }
            } else if (id<MTLTexture> as = b.stage == Stage::Compute && g_bind_async ? AsyncSnapRead(img) : nil) {
                tex = as; // fix 42: the surface as it was before graphics overwrote it
            } else if (id<MTLTexture> dt = StencilPlaneDepth(img)) {
                // the stencil plane of a depth target, read as an 8-bit integer image
                tex = [dt newTextureViewWithPixelFormat:MTLPixelFormatX32_Stencil8];
            } else if (id<MTLTexture> dt = DepthTargetAsColor(img)) {
                tex = DepthCompanion(dt, false);
                if (!tex) RLog("depth-as-color", "depth surface 0x%llx sampled as color: no companion",
                               (unsigned long long)img.address);
            } else if (id<MTLTexture> mc = MipChainFor(img, false)) {
                tex = mc;
            } else {
                tex = SampleOrderCopy(SampledTexture(img), false);
                // Kept when the lookup found a CPU texture and no GPU-owned surface overlaps its
                // memory: then every branch above depends on nothing but what LookupVersion covers.
                // A slot is complete only if that did not change during the lookup.
                if (memo && tex && (memo->entry = S.tex->LastSampled()) && S.tex->LookupVersion() == memo_version &&
                    !S.tex->OverlapsGpuTexture(img.address, std::max<uint64_t>(StageImageBytes(s, flat, i), 1)))
                    memo_store = true;
                static const bool texdbg3d = getenv("PS4_GNM_TEXDBG3D") != nullptr;
                if (texdbg3d && tex && tex.textureType == MTLTextureType3D && tex.storageMode == MTLStorageModeShared) {
                    static std::unordered_set<uint64_t>& seen3d = *new std::unordered_set<uint64_t>;
                    if (seen3d.insert(img.address).second) {
                        const size_t w = tex.width, h = tex.height, d = tex.depth;
                        std::vector<uint8_t> px(w * h * d * 4);
                        [tex getBytes:px.data() bytesPerRow:w * 4 bytesPerImage:w * h * 4
                           fromRegion:MTLRegionMake3D(0, 0, 0, w, h, d) mipmapLevel:0 slice:0];
                        uint64_t sum = 0;
                        for (uint8_t v : px) sum += v;
                        fprintf(stderr, "[gnm-draw] 3D tex 0x%llx %zux%zux%zu fmt %lu: avg byte %.2f first px %02x%02x%02x%02x last %02x%02x%02x%02x\n",
                                (unsigned long long)img.address, w, h, d, (unsigned long)tex.pixelFormat, (double)sum / px.size(),
                                px[0], px[1], px[2], px[3], px[px.size() - 4], px[px.size() - 3], px[px.size() - 2], px[px.size() - 1]);
                        const uint8_t* g = S.ctx->mem_base + img.address;
                        fprintf(stderr, "[gnm-draw]   guest bytes: %02x%02x%02x%02x %02x%02x%02x%02x ...\n", g[0], g[1], g[2], g[3], g[4], g[5], g[6], g[7]);
                    }
                }
                if (!tex) RLog("tex-fail", "texture unsupported (fmt %u/%u %ux%u type %u tile %u)",
                               img.raw_dfmt, img.raw_nfmt, img.width, img.height, (uint32_t)img.type,
                               (uint32_t)img.tile_mode);
            }
        }
        if (ShouldTrace())
            fprintf(stderr, "[gnm-trace]    %s img[%u] slot %u %s%s addr=0x%llx fmt=%u/%u %ux%u type=%u tile=%u -> %s\n",
                    b.stage == Stage::Vertex ? "VS" : b.stage == Stage::Fragment ? "PS" : "CS", i, ib.msl_texture,
                    ib.is_storage ? "storage" : "sampled", ib.is_depth ? " depth" : "", (unsigned long long)img.address,
                    img.raw_dfmt, img.raw_nfmt, img.width, img.height, (uint32_t)img.type, (uint32_t)img.tile_mode,
                    tex ? "ok" : "nil");
        if (ib.table != UINT32_MAX) NoteTableEntry(s, flat, i, tex != nil, table_counts ? &*table_counts : nullptr);
        const MTLTextureType want = ShaderTextureType(ib);
        if (want == MTLTextureType2DMultisample && tex && tex.textureType == MTLTextureType2D) {
            id<MTLTexture> source = S.tex->FindColorTarget(img.address);
            auto it = S.eqaa_twin.find((__bridge void*)source);
            if (it != S.eqaa_twin.end()) tex = it->second;
        }
        for (uint32_t k = 0; k < nb; ++k) {
            id<MTLTexture> v = nil;
            if (tex) {
                const uint32_t base = img.base_level - img.first_level; // in the Metal texture
                uint32_t level = base, nlevels = img.NumViewLevels();
                if (ib.mip_fallback_mode == 1) {
                    level = base + k;
                    nlevels = 1;
                } else if (ib.mip_fallback_mode == 2) {
                    level = base + ib.constant_mip_index;
                    nlevels = 1;
                } else if (ib.is_storage) {
                    nlevels = 1;
                }
                v = AdaptTexture(tex, want, img, level, nlevels);
            }
            if (memo_store && v) {
                memo->view = v;
                memo->version = memo_version;
            }
            if (ib.msl_arg_index != UINT32_MAX) b.ArgTexture(v, ib.msl_arg_index, argtab);
            else b.Texture(v, ib.msl_texture + k);
        }
    }
    if (!argtab.empty()) b.Bytes(argtab.data(), argtab.size() * sizeof(uint64_t), (uint32_t)s->info.msl_argument_buffer);

    if (table_counts) LogTableEntries(s, *table_counts);
    for (uint32_t i = 0; i < s->samps.size(); ++i) {
        const gcn_sampler_binding& sb = s->samps[i];
        uint32_t ss[4] = {};
        if (!gcn_shader_fetch_sampler_sharp(s->sh, i, flat.data(), ss)) {
            // an S# the shader loads at run time (or an invalid one): the zero S# is bound
            char k[64];
            snprintf(k, sizeof(k), "sampler-unfetched-%llx-%u", (unsigned long long)s->code_addr, i);
            RLog(k, "shader 0x%llx sampler %u: no S# to fetch (loaded at run time or invalid); bound the zero S#",
                 (unsigned long long)s->code_addr, i);
        }
        if (cap::g_pass) cap::NoteSampler(b.stage, i, ss);
        b.Sampler(GetSampler(ss, sb.is_depth), sb.msl_sampler);
    }

    if (s->info.msl_push_constant_buffer >= 0) {
        const ps4gnm_push::Padded padded(pd);
        b.Bytes(padded.bytes, sizeof(padded.bytes), (uint32_t)s->info.msl_push_constant_buffer);
    }
    return true;
}

// Guest bytes a T# covers: the exact surface layout (as uploaded by TextureCache), or a
// conservative estimate if it cannot be computed.
uint64_t ApproxImageBytes(const ImageDesc& img);

// The image descriptors of a stage, decoded by the CP thread while preparing the draw /
// dispatch, so the encoder's hazard check, depth companions and binding do not decode them
// again. StageImage() falls back to decoding when no table of the stage is installed.
struct StageImages {
    const Shader* s = nullptr;
    const uint32_t* flat = nullptr;
    std::vector<ImageDesc> img;
    std::vector<uint8_t> ok;      // fetch and decode succeeded (img.valid is checked by the users)
    std::vector<uint64_t> approx; // ApproxImageBytes
    std::vector<std::array<uint32_t, 8>> raw; // the T# (4 dwords and zeros: an R128 one)
    void Clear() {
        s = nullptr;
        flat = nullptr;
        raw.clear();
        img.clear();
        ok.clear();
        approx.clear();
    }
};
thread_local const StageImages* t_stage_images[4] = {};

void DecodeStageImages(const Shader* s, const std::vector<uint32_t>& flat, StageImages* out) {
    out->s = s;
    out->flat = flat.data();
    const size_t n = s->imgs.size();
    out->img.resize(n);
    out->ok.assign(n, 0);
    out->approx.assign(n, 0);
    out->raw.resize(n);
    ps4gnm_lod::Stats* const lod = ps4gnm_lod::Get();
    for (uint32_t i = 0; i < n; ++i) {
        uint32_t* t = out->raw[i].data();
        memset(t, 0, sizeof(out->raw[i]));
        if (!gcn_shader_fetch_image_sharp(s->sh, i, flat.data(), t)) continue;
        if (!DecodeImage(t, s->imgs[i].is_r128 ? 4 : 8, &out->img[i])) continue;
        out->ok[i] = 1;
        if (!out->img[i].valid) continue;
        if (lod && !s->imgs[i].is_r128 && ps4gnm_lod::Counted(t)) lod->Bound(t);
        // ApproxImageBytes of recent T#s (a function of the T# alone, like the decode)
        struct Bytes {
            std::array<uint32_t, 8> raw;
            uint64_t bytes;
            bool r128, used;
        };
        static thread_local Bytes recent[512];
        uint64_t w[4];
        memcpy(w, t, sizeof(w));
        uint64_t h = s->imgs[i].is_r128;
        for (uint64_t x : w) h = (h ^ x) * 0x9e3779b97f4a7c15ull, h ^= h >> 29;
        Bytes& b = recent[h >> 55];
        if (!b.used || b.r128 != s->imgs[i].is_r128 || b.raw != out->raw[i])
            b = Bytes{out->raw[i], ApproxImageBytes(out->img[i]), s->imgs[i].is_r128, true};
        out->approx[i] = b.bytes;
    }
}

const ImageDesc* StageImage(const Shader* s, const std::vector<uint32_t>& flat, uint32_t i, ImageDesc* scratch,
                            uint64_t* approx) {
    for (const StageImages* p : t_stage_images) {
        if (p && p->s == s && p->flat == flat.data() && i < p->img.size()) {
            if (!p->ok[i]) return nullptr;
            if (approx) *approx = p->approx[i];
            return &p->img[i];
        }
    }
    uint32_t t[8] = {};
    if (!gcn_shader_fetch_image_sharp(s->sh, i, flat.data(), t)) return nullptr;
    if (!DecodeImage(t, s->imgs[i].is_r128 ? 4 : 8, scratch)) return nullptr;
    if (approx) *approx = scratch->valid ? ApproxImageBytes(*scratch) : 0;
    return scratch;
}

static const StageImages* InstalledImages(const Shader* s, const std::vector<uint32_t>& flat, uint32_t i) {
    for (const StageImages* p : t_stage_images)
        if (p && p->s == s && p->flat == flat.data() && i < p->img.size()) return p;
    return nullptr;
}

const uint32_t* StageImageRaw(const Shader* s, const std::vector<uint32_t>& flat, uint32_t i) {
    const StageImages* p = InstalledImages(s, flat, i);
    return p && p->ok[i] ? p->raw[i].data() : nullptr;
}

uint64_t StageImageBytes(const Shader* s, const std::vector<uint32_t>& flat, uint32_t i) {
    const StageImages* p = InstalledImages(s, flat, i);
    return p ? p->approx[i] : 0;
}

// Installs the tables of a draw / dispatch for the encoder while it is being encoded.
struct StageImagesScope {
    const StageImages* prev_[4];
    StageImagesScope(const StageImages* a, const StageImages* b, const StageImages* c,
                     const StageImages* d = nullptr) {
        for (int i = 0; i < 4; ++i) prev_[i] = t_stage_images[i];
        t_stage_images[0] = a;
        t_stage_images[1] = b;
        t_stage_images[2] = c;
        t_stage_images[3] = d;
    }
    ~StageImagesScope() {
        for (int i = 0; i < 4; ++i) t_stage_images[i] = prev_[i];
    }
};

uint64_t ApproxImageBytes(const ImageDesc& img) {
    SurfaceLayout layout;
    if (ComputeSurfaceLayout(img.ToSurfaceDesc(), &layout) && layout.total_size) return layout.total_size;
    return (uint64_t)img.pitch * std::max(1u, img.height) * std::max(1u, NumBitsPerElement(img.dfmt)) / 8 *
               std::max(1u, img.num_layers) * std::max(1u, img.depth) * 2 + 65536;
}

void BumpDepthVersion(id<MTLTexture> t) {
    if (!t) return;
    S.depth_version[(__bridge void*)t]++;
    S.depth_last_write[(__bridge void*)t] = ++S.depth_write_clock;
}

// A draw that may change the values of depth texture t. Its companion copy (R32F) is outdated from
// the draw on; a draw that also samples it gets the values from before itself, so a copy made for it
// is outdated again once it is encoded.
struct DepthWriteScope {
    id<MTLTexture> t = nil;
    void Writes(id<MTLTexture> depth) {
        t = depth;
        S.depth_version[(__bridge void*)t]++;
    }
    ~DepthWriteScope() {
        if (!t) return;
        const auto c = S.depth_comp.find((__bridge void*)t);
        uint64_t& v = S.depth_version[(__bridge void*)t];
        if (c != S.depth_comp.end() && ps4gnm::CompanionCurrent(c->second.tex != nil, c->second.version, v)) v++;
    }
};

bool HasStencil(MTLPixelFormat f);
id<MTLTexture> DepthFromMemory(const ImageDesc& img, bool encode);

// Depth copy between sample counts: a fullscreen triangle writing [[depth(any)]] from sample 0 of
// a multisampled depth texture (to 1x) or from a 1x depth texture to every sample (to Nx).
id<MTLRenderPipelineState> DepthCopyPso(MTLPixelFormat fmt, NSUInteger samples, bool from_ms, uint32_t sample_order) {
    const uint64_t key = ((uint64_t)sample_order << 32) | ((uint64_t)fmt << 16) | (samples << 1) | (from_ms ? 1 : 0);
    auto it = S.depth_copy_psos.find(key);
    if (it != S.depth_copy_psos.end()) return it->second;
    id<MTLRenderPipelineState> pso = nil;
    if (S.util_lib) {
        MTLRenderPipelineDescriptor* pd = [MTLRenderPipelineDescriptor new];
        pd.vertexFunction = [S.util_lib newFunctionWithName:@"present_vs"];
        NSError* err = nil;
        pd.fragmentFunction =
            ps4gnm::SampleOrderFunction(S.util_lib, from_ms ? "depth_from_ms_fs" : "depth_to_ms_fs", sample_order, &err);
        pd.depthAttachmentPixelFormat = fmt;
        if (HasStencil(fmt)) pd.stencilAttachmentPixelFormat = fmt;
        pd.rasterSampleCount = samples;
        pso = [S.dev newRenderPipelineStateWithDescriptor:pd error:&err];
        if (!pso) RLog("depth-copy", "depth copy pipeline failed: %s", err.localizedDescription.UTF8String);
    }
    S.depth_copy_psos[key] = pso;
    return pso;
}

uint32_t DepthSampleOrder(id<MTLTexture> t) {
    const auto it = S.depth_sample_order.find((__bridge void*)t);
    return it == S.depth_sample_order.end() ? 0 : it->second;
}

// Before rendering with depth texture t: if the same depth memory was last written through a
// texture of another sample count, copy that depth into t first.
void SyncDepthSibling(const DepthTarget& db, id<MTLTexture> t) {
    id<MTLTexture> sib = S.tex->FindDepthSibling(db, t);
    if (!sib) return;
    const uint64_t sw = S.depth_last_write[(__bridge void*)sib];
    uint64_t& tw = S.depth_last_write[(__bridge void*)t];
    if (sw <= tw) return;
    const bool from_ms = sib.sampleCount > 1;
    if (from_ms == (t.sampleCount > 1)) return;
    id<MTLRenderPipelineState> pso = DepthCopyPso(t.pixelFormat, t.sampleCount, from_ms, from_ms ? DepthSampleOrder(sib) : 0);
    if (!pso) return;
    if (!S.depth_copy_dss) {
        MTLDepthStencilDescriptor* dd = [MTLDepthStencilDescriptor new];
        dd.depthCompareFunction = MTLCompareFunctionAlways;
        dd.depthWriteEnabled = YES;
        S.depth_copy_dss = [S.dev newDepthStencilStateWithDescriptor:dd];
    }
    EndEncoders();
    EnsureCmd();
    GnmPassDesc pd;
    pd.depth = {t, nil, 0, GnmLoad::DontCare, GnmStore::Store};
    if (HasStencil(t.pixelFormat)) pd.stencil = {t, nil, 0, GnmLoad::Load, GnmStore::Store};
    pd.width = (uint32_t)t.width;
    pd.height = (uint32_t)t.height;
    FullscreenPass(*S.be, pd, pso, S.depth_copy_dss, sib);
    S.pending = true;
    tw = sw;
    S.depth_version[(__bridge void*)t]++;
    LogWork("depth sample-count copy");
}

// A compute shader wrote a depth surface's memory through a 32-bit float storage image (e.g. the
// PS4 Pro resolve of the 2x checkerboard depth into a 1x depth buffer): move the values into the
// depth target used for rendering.
void SyncStorageToStencil(uint64_t z_addr, id<MTLTexture> src) {
    // the 1x surface (not a 2x twin bound later: SyncDepthSibling copies from the 1x one)
    id<MTLTexture> dt = S.tex->FindDepthTarget(z_addr, 1);
    if (!dt || dt.sampleCount > 1 || dt.textureType != MTLTextureType2D || !HasStencil(dt.pixelFormat)) return;
    static std::unordered_map<uint32_t, id<MTLRenderPipelineState>>& psos = *new std::unordered_map<uint32_t, id<MTLRenderPipelineState>>;
    static __strong id<MTLDepthStencilState>& dss = *new __strong id<MTLDepthStencilState>(nil);
    __strong id<MTLRenderPipelineState>& pso = psos[(uint32_t)dt.pixelFormat];
    if (!pso && S.util_lib) {
        MTLRenderPipelineDescriptor* pd = [MTLRenderPipelineDescriptor new];
        pd.vertexFunction = [S.util_lib newFunctionWithName:@"present_vs"];
        pd.fragmentFunction = [S.util_lib newFunctionWithName:@"stencil_from_color_fs"];
        pd.depthAttachmentPixelFormat = dt.pixelFormat;
        pd.stencilAttachmentPixelFormat = dt.pixelFormat;
        NSError* err = nil;
        pso = [S.dev newRenderPipelineStateWithDescriptor:pd error:&err];
        if (!pso) RLog("stencil-from-color", "pipeline failed: %s", err.localizedDescription.UTF8String);
    }
    if (!pso) return;
    if (!dss) {
        MTLStencilDescriptor* sd = [MTLStencilDescriptor new];
        sd.stencilCompareFunction = MTLCompareFunctionAlways;
        sd.depthStencilPassOperation = MTLStencilOperationReplace;
        sd.readMask = 0xFF;
        sd.writeMask = 0xFF;
        MTLDepthStencilDescriptor* dd = [MTLDepthStencilDescriptor new];
        dd.depthCompareFunction = MTLCompareFunctionAlways;
        dd.depthWriteEnabled = NO;
        dd.frontFaceStencil = sd;
        dd.backFaceStencil = sd;
        dss = [S.dev newDepthStencilStateWithDescriptor:dd];
    }
    EndEncoders();
    EnsureCmd();
    GnmPassDesc pd;
    pd.depth = {dt, nil, 0, GnmLoad::Load, GnmStore::Store};
    pd.stencil = {dt, nil, 0, GnmLoad::Load, GnmStore::Store};
    pd.width = (uint32_t)std::min(dt.width, src.width);
    pd.height = (uint32_t)std::min(dt.height, src.height);
    FullscreenPass(*S.be, pd, pso, dss, src);
    S.pending = true;
    BumpDepthVersion(dt);
    LogWork("storage -> stencil copy");
}

// R32F values written to depth surface memory at addr through a color texture: move them into the
// 1x depth target there (the surface the next depth bind or depth sample uses).
void SyncR32fToDepth(uint64_t addr, id<MTLTexture> src) {
    if (src.pixelFormat != MTLPixelFormatR32Float || src.sampleCount > 1) return;
    id<MTLTexture> dt = S.tex->FindDepthTarget(addr, 1); // the 1x surface, as above
    if (!dt || dt.textureType != MTLTextureType2D) return;
    __strong id<MTLRenderPipelineState>& pso = S.depth_from_color_psos[(uint32_t)dt.pixelFormat];
    if (!pso && S.util_lib) {
        MTLRenderPipelineDescriptor* pd = [MTLRenderPipelineDescriptor new];
        pd.vertexFunction = [S.util_lib newFunctionWithName:@"present_vs"];
        pd.fragmentFunction = [S.util_lib newFunctionWithName:@"depth_from_color_fs"];
        pd.depthAttachmentPixelFormat = dt.pixelFormat;
        if (HasStencil(dt.pixelFormat)) pd.stencilAttachmentPixelFormat = dt.pixelFormat;
        NSError* err = nil;
        pso = [S.dev newRenderPipelineStateWithDescriptor:pd error:&err];
        if (!pso) RLog("depth-from-color", "pipeline failed: %s", err.localizedDescription.UTF8String);
    }
    if (!pso) return;
    if (!S.depth_copy_dss) {
        MTLDepthStencilDescriptor* dd = [MTLDepthStencilDescriptor new];
        dd.depthCompareFunction = MTLCompareFunctionAlways;
        dd.depthWriteEnabled = YES;
        S.depth_copy_dss = [S.dev newDepthStencilStateWithDescriptor:dd];
    }
    EndEncoders();
    EnsureCmd();
    GnmPassDesc pd;
    pd.depth = {dt, nil, 0, GnmLoad::Load, GnmStore::Store};
    if (HasStencil(dt.pixelFormat)) pd.stencil = {dt, nil, 0, GnmLoad::Load, GnmStore::Store};
    pd.width = (uint32_t)std::min(dt.width, src.width);
    pd.height = (uint32_t)std::min(dt.height, src.height);
    FullscreenPass(*S.be, pd, pso, S.depth_copy_dss, src);
    S.pending = true;
    BumpDepthVersion(dt);
    LogWork("storage -> depth copy");
}

// Copies what the dispatch stored to linear images into guest memory, where the hardware writes it
// and the CPU reads it behind a fence.
// shortcut: the whole image is copied (the CPU must not write other texels of it meanwhile), and
// stores by draws are not copied.
void WriteLinearStores() {
    EndEncoders();
    EnsureCmd();
    for (auto& [ls, tex] : S.linear_stores) {
        const uint64_t size = ls.slice_bytes * ls.slices;
        id<MTLBuffer> db = nil;
        uint64_t off = 0;
        if (ls.width > tex.width || ls.height > tex.height || ls.slices > tex.arrayLength ||
            !GuestBuffer(ls.address, size, GuestAccess::Write, &db, &off)) {
            RLog("linear-store", "0x%llx (%ux%ux%u) not written to guest memory", (unsigned long long)ls.address,
                 ls.width, ls.height, ls.slices);
            continue;
        }
        S.be->BeginCopies();
        for (uint32_t z = 0; z < ls.slices; ++z)
            S.be->CopyTextureToBuffer(tex, MTLSizeMake(ls.width, ls.height, 1), db, ls.row_bytes, off + z * ls.slice_bytes, z);
        S.be->EndEncoder();
        S.pending = true;
        NoteGpuWrite(ls.address, size);
        LogWork("storage -> guest memory");
    }
    S.linear_stores.clear();
}

void SyncStorageToDepth() {
    for (auto& [addr, src] : S.storage_bound) {
        if (src.pixelFormat == MTLPixelFormatR8Uint && src.sampleCount == 1) {
            if (auto sz = S.stencil_to_z.find(addr); sz != S.stencil_to_z.end()) SyncStorageToStencil(sz->second, src);
            continue;
        }
        SyncR32fToDepth(addr, src);
    }
    S.storage_bound.clear();
}

// R32F copy of a depth target for shaders that sample the depth surface as a color texture.
// Encodes a conversion pass into the current command buffer when the depth changed.
id<MTLRenderPipelineState> Depth2ColorMsPso(NSUInteger samples, uint32_t sample_order) {
    static std::unordered_map<uint64_t, id<MTLRenderPipelineState>>& psos = *new std::unordered_map<uint64_t, id<MTLRenderPipelineState>>;
    const uint64_t key = ((uint64_t)sample_order << 8) | samples;
    auto it = psos.find(key);
    if (it != psos.end()) return it->second;
    id<MTLRenderPipelineState> pso = nil;
    if (S.util_lib) {
        MTLRenderPipelineDescriptor* pd = [MTLRenderPipelineDescriptor new];
        pd.vertexFunction = [S.util_lib newFunctionWithName:@"present_vs"];
        NSError* err = nil;
        pd.fragmentFunction = ps4gnm::SampleOrderFunction(S.util_lib, "depth2color_ms_fs", sample_order, &err);
        pd.colorAttachments[0].pixelFormat = MTLPixelFormatR32Float;
        pd.rasterSampleCount = samples;
        pso = [S.dev newRenderPipelineStateWithDescriptor:pd error:&err];
        if (!pso) RLog("depth-ms", "MSAA depth companion pipeline failed: %s", err.localizedDescription.UTF8String);
    }
    psos[key] = pso;
    return pso;
}

id<MTLTexture> DepthCompanion(id<MTLTexture> dt, bool encode) {
    if (!dt || !S.depth2color_pso) return nil;
    const bool ms = dt.sampleCount > 1;
    if (ms && dt.textureType != MTLTextureType2DMultisample) return nil;
    if (!ms && dt.textureType != MTLTextureType2D && dt.textureType != MTLTextureType2DArray) return nil;
    void* key = (__bridge void*)dt;
    auto& c = S.depth_comp[key];
    const uint64_t ver = S.depth_version[key];
    if (c.tex && c.version == ver) return c.tex;
    if (!encode) return c.tex;
    id<MTLRenderPipelineState> pso = ms ? Depth2ColorMsPso(dt.sampleCount, DepthSampleOrder(dt)) : S.depth2color_pso;
    if (!pso) return nil;
    if (!c.tex) {
        MTLTextureDescriptor* td = [MTLTextureDescriptor texture2DDescriptorWithPixelFormat:MTLPixelFormatR32Float
                                                                                      width:dt.width
                                                                                     height:dt.height
                                                                                  mipmapped:NO];
        td.usage = MTLTextureUsageRenderTarget | MTLTextureUsageShaderRead;
        td.storageMode = MTLStorageModePrivate;
        if (ms) {
            // per-sample copy (the fragment shader reads [[sample_id]]) for texture2d_ms reads
            td.textureType = MTLTextureType2DMultisample;
            td.sampleCount = dt.sampleCount;
        }
        c.tex = [S.dev newTextureWithDescriptor:td];
        if (!c.tex) return nil;
        OwnTextureMade(c.tex);
    }
    id<MTLTexture> src = dt;
    if (!ms && dt.textureType != MTLTextureType2D)
        src = [dt newTextureViewWithPixelFormat:dt.pixelFormat textureType:MTLTextureType2D
                                         levels:NSMakeRange(0, 1) slices:NSMakeRange(0, 1)];
    EndEncoders();
    EnsureCmd();
    GnmPassDesc pd;
    pd.color[0] = {c.tex, nil, 0, GnmLoad::DontCare, GnmStore::Store};
    FullscreenPass(*S.be, pd, pso, nil, src);
    c.version = ver;
    S.pending = true;
    LogWork("depth->color companion");
    return c.tex;
}

static bool IsMipChainType(uint32_t mtl_type) {
    return mtl_type == MTLTextureType2D || mtl_type == MTLTextureType2DArray ||
           mtl_type == MTLTextureTypeCube || mtl_type == MTLTextureTypeCubeArray;
}

static uint32_t TextureTotalSlices(id<MTLTexture> t) {
    if (!t) return 0;
    return (t.textureType == MTLTextureTypeCube || t.textureType == MTLTextureTypeCubeArray)
               ? (uint32_t)(t.arrayLength * 6)
               : (uint32_t)t.arrayLength;
}

void ClearUndrawnDcc(const ImageDesc& img);

uint64_t MipChainKey(const ImageDesc& img, uint32_t first_slice, uint32_t slices) {
    const uint64_t layout = ((uint64_t)img.pitch << 32) | ((uint64_t)img.bank_swizzle << 2) |
                            ((uint64_t)img.alt_tile_mode << 1) | img.pow2pad;
    uint64_t k[] = {img.address, ((uint64_t)img.width << 32) | img.height,
                    ((uint64_t)img.pixel.mtl_format << 32) | img.num_levels,
                    ((uint64_t)img.tile_mode << 32) | img.mtl_texture_type,
                    ((uint64_t)img.depth << 32) | img.num_layers, ((uint64_t)first_slice << 32) | slices, layout};
    return Fnv(k, sizeof(k));
}

id<MTLTexture> DepthTargetFor(uint64_t address, const ImageDesc& img) {
    id<MTLTexture> t = S.tex->FindDepthTarget(address, img.num_samples);
    return t ? t : S.tex->FindDepthTarget(address);
}

// The depth target a color image of `img` reads.
id<MTLTexture> DepthTargetAsColor(const ImageDesc& img) {
    return S.tex->DepthHoldsImage(img) ? DepthTargetFor(img.address, img) : nil;
}

id<MTLTexture> StencilPlaneDepth(const ImageDesc& img) {
    auto sz = S.stencil_to_z.find(img.address);
    if (sz == S.stencil_to_z.end() || !S.tex->StencilHoldsImage(img, sz->second)) return nil;
    id<MTLTexture> dt = DepthTargetFor(sz->second, img);
    return dt && dt.pixelFormat == MTLPixelFormatDepth32Float_Stencil8 ? dt : nil;
}

id<MTLTexture> ColorTargetFor(uint64_t address, uint32_t w, uint32_t h) {
    id<MTLTexture> t = S.tex->FindColorTarget(address, w, h);
    return t ? t : S.tex->FindColorTarget(address);
}

// Whether `img` is assembled although it has one level: it declares more layers than its render
// target has, so the target itself cannot stand for it, but the target has the layers it sees.
static bool IsPartialArray(const ImageDesc& img, id<MTLTexture> base) {
    const uint32_t layers = std::max(1u, img.num_layers), last = std::max(img.last_array, img.base_array);
    return img.mtl_texture_type == MTLTextureType2DArray && TextureTotalSlices(base) < layers &&
           last < TextureTotalSlices(base);
}

// The render targets a mip chain of `img` is assembled from (MipChainFor). For uncompressed
// images, `base` is level 0 and a smaller level's source can be nil. Packed chains require a
// target at every level. Returns the number of levels, or zero if not assembled from targets.
uint32_t MipChainSources(const ImageDesc& img, id<MTLTexture> base, __strong id<MTLTexture> (&srcs)[kMaxMips],
                         uint64_t* addrs) {
    if (img.pixel.compressed) return S.tex->FindPackedMipTargets(img, srcs, addrs);
    if (img.mtl_texture_type == MTLTextureType3D) return S.tex->FindVolumeMips(img, srcs, addrs);
    if (!IsMipChainType(img.mtl_texture_type) || (img.num_levels < 2 && !IsPartialArray(img, base))) return 0;
    if (!base || base.sampleCount > 1 || base.width != img.width || base.height != img.height) return 0;
    SurfaceLayout layout;
    if (!ComputeSurfaceLayout(img.ToSurfaceDesc(), &layout)) return 0;
    SurfaceLayout unpadded_layout{};
    bool have_unpadded = false;
    if (img.layout_layers != img.num_layers) {
        SurfaceDesc usd = img.ToSurfaceDesc();
        usd.layers = img.num_layers;
        have_unpadded = ComputeSurfaceLayout(usd, &unpadded_layout);
    }
    const uint32_t levels = std::min<uint32_t>(std::min<uint32_t>(img.num_levels, layout.num_mips), kMaxMips);
    srcs[0] = base;
    if (addrs) addrs[0] = img.address;
    for (uint32_t m = 1; m < levels; ++m) {
        const uint32_t mw = std::max(1u, img.width >> m), mh = std::max(1u, img.height >> m);
        uint64_t maddr = img.address + layout.mips[m].offset;
        id<MTLTexture> st = ColorTargetFor(maddr, mw, mh);
        if (!st && have_unpadded && m < unpadded_layout.num_mips) {
            const uint64_t uaddr = img.address + unpadded_layout.mips[m].offset;
            if (id<MTLTexture> ust = ColorTargetFor(uaddr, mw, mh)) {
                st = ust;
                maddr = uaddr;
            }
        }
        srcs[m] = st;
        if (addrs) addrs[m] = maddr;
    }
    // A layer can start at a smaller level (Wipeout Omega Collection's shadow cascade n is layer n, drawn
    // from level n on): it is enough that one level has the layers the T# sees.
    const uint32_t layers = img.mtl_texture_type == MTLTextureType2D ? 1u : std::max(1u, img.num_layers);
    const uint32_t last = std::min(std::max(img.last_array, img.base_array), layers - 1);
    for (uint32_t m = 0; m < levels; ++m)
        if (TextureTotalSlices(srcs[m]) > last) return levels;
    return 0;
}

id<MTLBuffer> TextureStaging(uint64_t bytes, GnmCmdTarget target) {
    uint32_t cls = 16; // 64 KiB minimum
    while (cls < 40 && (1ull << cls) < bytes) ++cls;
    if ((1ull << cls) < bytes) return nil;
    // Main and Upload share a queue; the async compute queue needs its own scratch buffers.
    const uint32_t key = cls + (target == GnmCmdTarget::AsyncCompute ? 64 : 0);
    const auto it = S.detile_staging.find(key);
    if (it != S.detile_staging.end()) return it->second;
    id<MTLBuffer> staging = [S.dev newBufferWithLength:(NSUInteger)(1ull << cls) options:MTLResourceStorageModePrivate];
    if (!staging) return nil;
    S.be->MakeResident(staging, GnmResidencyClass::Builtin);
    S.detile_staging.emplace(key, staging);
    return staging;
}

// Formats whose texels a float read and write in a shader reproduce bit for bit (NaN payloads
// aside): no sRGB or snorm conversion, no integer formats.
bool FloatCopyExact(MTLPixelFormat f) {
    switch (f) {
    case MTLPixelFormatR8Unorm: case MTLPixelFormatRG8Unorm: case MTLPixelFormatRGBA8Unorm:
    case MTLPixelFormatBGRA8Unorm: case MTLPixelFormatRGB10A2Unorm: case MTLPixelFormatR16Unorm:
    case MTLPixelFormatRG16Unorm: case MTLPixelFormatRGBA16Unorm: case MTLPixelFormatR16Float:
    case MTLPixelFormatRG16Float: case MTLPixelFormatRGBA16Float: case MTLPixelFormatR32Float:
    case MTLPixelFormatRG32Float: case MTLPixelFormatRGBA32Float: case MTLPixelFormatRG11B10Float:
        return true;
    default:
        return false;
    }
}

// A sampled 2D / array / cube / 3D texture with several mip levels whose base level is a GPU render
// target: the game rendered each level separately (bloom/downsample/IBL chains). Assemble a
// mipmapped copy from the render targets found at the mip addresses (blits encoded into the
// current command buffer).
// The render target of the one level `img` sees, when it can stand for it: `img` becomes that level.
// Downsampling passes read a level each, and a chain would be copied again for every one of them.
static id<MTLTexture> SingleMipTarget(ImageDesc& img, id<MTLTexture> base, uint32_t last_slice, bool encode) {
    const uint32_t level = img.base_level;
    if (!level || img.NumViewLevels() != 1 || img.last_level < level || img.pixel.mtl_format != (uint32_t)base.pixelFormat)
        return nil;
    id<MTLTexture> srcs[kMaxMips];
    uint64_t addrs[kMaxMips] = {};
    if (level >= MipChainSources(img, base, srcs, addrs)) return nil;
    id<MTLTexture> src = srcs[level];
    const uint32_t w = std::max(1u, img.width >> level), h = std::max(1u, img.height >> level);
    if (!src || src.sampleCount > 1 || src.width != w || src.height != h || src.pixelFormat != base.pixelFormat ||
        TextureTotalSlices(src) <= last_slice)
        return nil;
    if (encode) RefreshGuestNewer(addrs[level], src, false);
    SelectMipLevel(&img);
    if (encode || img.view_swizzle == CompMapping{}) return src;
    auto& views = S.mip_target_views[(__bridge void*)src]; // few swizzles per target
    for (const auto& [swizzle, view] : views)
        if (swizzle == img.view_swizzle) return view;
    id<MTLTexture> view = [src newTextureViewWithPixelFormat:src.pixelFormat
                                                 textureType:src.textureType
                                                      levels:NSMakeRange(0, src.mipmapLevelCount)
                                                      slices:NSMakeRange(0, TextureTotalSlices(src))
                                                     swizzle:ToMTLSwizzle(img.view_swizzle)];
    views.emplace_back(img.view_swizzle, view);
    return view;
}

id<MTLTexture> MipChainFor(ImageDesc& img, bool encode) {
    const bool packed = img.pixel.compressed;
    const bool volume = img.mtl_texture_type == MTLTextureType3D;
    if ((!volume && !IsMipChainType(img.mtl_texture_type)) || (!packed && img.num_levels < 2 && img.mtl_texture_type != MTLTextureType2DArray))
        return nil;
    if (packed && (img.mtl_texture_type != MTLTextureType2D || (img.pixel.bytes_per_block != 16 && img.pixel.bytes_per_block != 8) ||
                   (img.tile_mode != TileMode::Thin1DThin && img.tile_mode != TileMode::Thin2DThin)))
        return nil;
    const uint32_t total_slices =
        volume || img.mtl_texture_type == MTLTextureType2D ? 1u : std::max(1u, img.num_layers);
    id<MTLTexture> base = nil;
    if (volume) {
        id<MTLTexture> chain[kMaxMips];
        if (!S.tex->FindVolumeMips(img, chain)) return nil;
        base = chain[0];
    } else if (!packed) {
        base = ColorTargetFor(img.address, img.width, img.height);
        if (!base || base.sampleCount > 1 || base.width != img.width || base.height != img.height)
            return nil;
        if (img.num_levels < 2 && !IsPartialArray(img, base)) return nil;
    }
    // Cube shaders use 2D face arrays; assemble only the faces (or array layers) the T# can see.
    const uint32_t first_slice = std::min(img.base_array, total_slices - 1);
    const uint32_t last_slice = std::min(std::max(img.last_array, first_slice), total_slices - 1);
    const uint32_t want_slices = last_slice - first_slice + 1;
    if (!packed && !volume)
        if (id<MTLTexture> t = SingleMipTarget(img, base, last_slice, encode)) return t;
    const bool compact = want_slices < total_slices;
    const MTLTextureType type = compact ? MTLTextureType2DArray : (MTLTextureType)img.mtl_texture_type;
    // Nearly all sampled images are no chain (Driveclub: ~9000 compressed images per frame): the key
    // and the lookup are only needed where a chain was made before.
    const bool known = S.mip_chain_addrs.count(img.address) != 0;
    uint64_t key = known ? MipChainKey(img, first_slice, want_slices) : 0;
    auto it = known ? S.mip_chains.find(key) : S.mip_chains.end();
    if (!encode) {
        if (it == S.mip_chains.end() || !it->second.tex || it->second.built_submit == ~0ull) return nil;
        if (compact) {
            img.base_array = 0;
            img.last_array = want_slices - 1;
        }
        State::MipChain& mc = it->second;
        if (!mc.sample_view || !(mc.sample_swizzle == img.view_swizzle)) {
            mc.sample_view = [mc.tex newTextureViewWithPixelFormat:(MTLPixelFormat)img.pixel.mtl_format
                                                       textureType:mc.tex.textureType
                                                            levels:NSMakeRange(0, mc.tex.mipmapLevelCount)
                                                            slices:NSMakeRange(0, TextureTotalSlices(mc.tex))
                                                           swizzle:ToMTLSwizzle(img.view_swizzle)];
            mc.sample_swizzle = img.view_swizzle;
        }
        return mc.sample_view ? mc.sample_view : mc.tex;
    }
    if (!BackendHas(kGnmCapCopies, "mip chain of render targets")) return nil;
    const uint64_t stamp = S.submit_idx + (S.n_draws << 20) + (S.n_dispatches << 40);
    if (it != S.mip_chains.end() && it->second.tex && it->second.built_submit == stamp) return it->second.tex;
    id<MTLTexture> srcs[kMaxMips];
    uint64_t addrs[kMaxMips] = {};
    const uint32_t levels = MipChainSources(img, base, srcs, addrs);
    if (!levels) {
        if (it != S.mip_chains.end()) it->second.built_submit = ~0ull;
        return nil;
    }
    if (!known) {
        key = MipChainKey(img, first_slice, want_slices);
        S.mip_chain_addrs.insert(img.address);
    }
    State::MipChain& mc = S.mip_chains[key];
    // the targets of the other levels are read by the blits below (level 0: ResolveTextureHazards)
    for (uint32_t m = 1; m < levels; ++m)
        if (srcs[m]) RefreshGuestNewer(addrs[m], srcs[m], false);
    const MTLPixelFormat fmt = packed ? (MTLPixelFormat)img.pixel.mtl_format : base.pixelFormat;
    // Probe filtering alternates dispatches that store one level with dispatches that sample the
    // chain: between compute dispatches the levels are copied by a dispatch in the open encoder,
    // without the blit encoder's encoder switches and per-copy texture views.
    const bool compute_copy = S.mip_copy_pso && !g_async_compute && S.be->OpenEncoder() == GnmEncoder::Compute &&
                              type != MTLTextureType3D && FloatCopyExact(fmt);
    const bool allocate = !mc.tex || mc.tex.mipmapLevelCount != levels || mc.tex.pixelFormat != fmt ||
                          mc.tex.textureType != type || TextureTotalSlices(mc.tex) != want_slices ||
                          (volume && mc.tex.depth != img.depth) ||
                          (compute_copy && !(mc.tex.usage & MTLTextureUsageShaderWrite));
    std::array<std::pair<uint64_t, uint64_t>, kMaxMips> versions{};
    // Probe generation often updates one mip at a time. Refresh only the changed subresources.
    const bool track_versions = !g_async_compute;
    static_assert(kMaxMips <= 32);
    uint32_t dirty = 0;
    for (uint32_t m = 0; m < levels; ++m) {
        if (!srcs[m]) continue;
        if (m < img.base_level || m > std::max(img.last_level, img.base_level)) { // not read: copied when it is
            if (!allocate) versions[m] = mc.versions[m];
            continue;
        }
        if (track_versions) versions[m] = S.tex->ColorTargetVersion(addrs[m], srcs[m]);
        if (allocate || !versions[m].first || versions[m] != mc.versions[m]) dirty |= 1u << m;
    }
    if (!allocate && !dirty) {
        mc.built_submit = stamp;
        mc.versions = versions;
        return mc.tex;
    }
    if (allocate) {
        MTLTextureDescriptor* td = [MTLTextureDescriptor new];
        td.textureType = type;
        td.pixelFormat = fmt;
        td.width = img.width;
        td.height = img.height;
        if (volume) td.depth = img.depth;
        td.mipmapLevelCount = levels;
        if (type == MTLTextureTypeCube) td.arrayLength = 1;
        else if (type == MTLTextureTypeCubeArray) td.arrayLength = want_slices / 6;
        else td.arrayLength = want_slices;
        td.usage = MTLTextureUsageShaderRead | MTLTextureUsagePixelFormatView;
        if (FloatCopyExact(fmt)) td.usage |= MTLTextureUsageShaderWrite; // the compute copy
        td.storageMode = MTLStorageModePrivate;
        mc.sample_view = nil;
        for (auto& v : mc.dst_views) v = nil;
        OwnTextureDropped(mc.tex); // the chain with another level count
        mc.tex = [S.dev newTextureWithDescriptor:td];
        if (!mc.tex) return nil;
        OwnTextureMade(mc.tex);
    }
    if (compute_copy) {
        const uint32_t chain_slices = TextureTotalSlices(mc.tex);
        ComputeEncoder(); // the open one; closes an open guest memory chain, as other work does
        S.be->Barrier(kGnmStageDispatch, kGnmStageDispatch, kGnmScopeTextures); // after the stores before it
        S.be->SetComputePipeline(S.mip_copy_pso);
        for (uint32_t m = 0; m < levels; ++m) {
            if (!(dirty & (1u << m))) continue;
            const uint32_t w = std::max(1u, img.width >> m), h = std::max(1u, img.height >> m);
            id<MTLTexture> src = srcs[m];
            if (!src || src.sampleCount > 1 || src.width < w || src.height < h || src.textureType == MTLTextureType3D)
                continue;
            const uint32_t available = TextureTotalSlices(src);
            if (available <= first_slice) continue;
            const uint32_t copy_slices = std::min(want_slices, available - first_slice);
            if (!mc.src_views[m] || mc.src_views[m].parentTexture != src || mc.src_views[m].pixelFormat != fmt)
                mc.src_views[m] = MipCopySourceView(src, fmt, available);
            if (!mc.dst_views[m])
                mc.dst_views[m] = [mc.tex newTextureViewWithPixelFormat:mc.tex.pixelFormat
                                                            textureType:MTLTextureType2DArray
                                                                 levels:NSMakeRange(m, 1)
                                                                 slices:NSMakeRange(0, chain_slices)];
            if (!mc.src_views[m] || !mc.dst_views[m]) continue;
            const uint32_t p[4] = {w, h, first_slice, copy_slices};
            S.be->BindTexture(GnmStage::Compute, 0, mc.src_views[m]);
            S.be->BindTexture(GnmStage::Compute, 1, mc.dst_views[m]);
            S.be->BindBytes(GnmStage::Compute, 0, p, sizeof(p));
            S.be->DispatchThreads(MTLSizeMake(w, h, copy_slices), MTLSizeMake(8, 8, 1));
        }
        S.be->Barrier(kGnmStageDispatch, kGnmStageDispatch, kGnmScopeTextures); // the dispatch sampling the chain
        g_cstate.Reset(S.be->EncoderSerial());
        S.pending = true;
        mc.built_submit = stamp;
        mc.versions = versions;
        LogWork("mip chain assembly (compute)");
        return mc.tex;
    }
    id<MTLBuffer> staging = nil;
    if (packed) {
        staging = TextureStaging(srcs[0].width * srcs[0].height * img.pixel.bytes_per_block, S.be->Target());
        if (!staging) {
            mc.built_submit = ~0ull;
            return nil;
        }
    }
    EndEncoders();
    EnsureCmd();
    S.be->BeginCopies();
    for (uint32_t m = 0; m < levels; ++m) {
        if (!(dirty & (1u << m))) continue;
        const uint32_t w = std::max(1u, img.width >> m), h = std::max(1u, img.height >> m);
        id<MTLTexture> src = srcs[m];
        if (packed) {
            S.be->CopyPackedMipLevel(src, staging, mc.tex, m, MTLSizeMake(w, h, 1));
            continue;
        }
        if (!src || src.sampleCount > 1 || src.width < w || src.height < h) continue;
        // Storage writes through the UNORM view can feed an sRGB chain (or vice versa).
        // Reinterpret the encoded bytes rather than applying a color conversion.
        if (src.pixelFormat != fmt) {
            src = MipCopySourceView(src, fmt);
            if (!src) continue;
        }
        const uint32_t available = TextureTotalSlices(src);
        if (available <= first_slice) continue;
        const uint32_t copy_slices = std::min(want_slices, available - first_slice);
        if (volume) {
            S.be->CopyTextureRegion(src, 0, 0, MTLOriginMake(0, 0, 0), MTLSizeMake(w, h, std::max(1u, img.depth >> m)),
                                    mc.tex, 0, m, MTLOriginMake(0, 0, 0));
            continue;
        }
        if (copy_slices > 1 && src.width == w && src.height == h && src.textureType != MTLTextureType3D) {
            S.be->CopyTextureSlices(src, first_slice, mc.tex, m, copy_slices);
            continue;
        }
        for (uint32_t sl = 0; sl < copy_slices; ++sl)
            S.be->CopyTextureRegion(src, first_slice + sl, 0, MTLOriginMake(0, 0, 0), MTLSizeMake(w, h, 1), mc.tex, sl, m,
                                    MTLOriginMake(0, 0, 0));
    }
    S.be->EndEncoder();
    S.pending = true;
    mc.built_submit = stamp;
    mc.versions = versions;
    LogWork("mip chain assembly");
    return mc.tex;
}

// A depth texture (sampled with depth compare) that is not a GPU depth target: 16/32-bit data
// the game loaded or wrote itself. Metal needs a depth pixel format for depth2d bindings, so
// the sampled texture from guest memory is converted into a depth texture (once per frame).
id<MTLTexture> DepthFromMemory(const ImageDesc& img, bool encode) {
    GmApplyInvalidations();
    static std::unordered_map<uint64_t, std::pair<id<MTLTexture>, uint64_t>>& cache = *new std::unordered_map<uint64_t, std::pair<id<MTLTexture>, uint64_t>>;
    const uint64_t key = img.address ^ ((uint64_t)img.width << 40) ^ ((uint64_t)img.height << 52) ^
                         ((uint64_t)img.raw_dfmt << 32);
    auto& ent = cache[key];
    if (ent.first && (ent.second == S.present_idx || !encode)) return ent.first;
    if (!encode) return nil;
    MTLPixelFormat df;
    if (img.raw_dfmt == 2) df = MTLPixelFormatDepth16Unorm;      // Format16
    else if (img.raw_dfmt == 4) df = MTLPixelFormatDepth32Float; // Format32
    else return nil;
    id<MTLTexture> src = S.tex->GetTexture(img);
    if (!src || src.textureType != MTLTextureType2D) return nil;
    if (!ent.first || ent.first.width != src.width || ent.first.height != src.height || ent.first.pixelFormat != df) {
        MTLTextureDescriptor* td = [MTLTextureDescriptor texture2DDescriptorWithPixelFormat:df width:src.width
                                                                                     height:src.height mipmapped:NO];
        td.usage = MTLTextureUsageRenderTarget | MTLTextureUsageShaderRead;
        td.storageMode = MTLStorageModePrivate;
        OwnTextureDropped(ent.first); // the one of another size or format
        ent.first = [S.dev newTextureWithDescriptor:td];
        if (!ent.first) return nil;
        OwnTextureMade(ent.first);
    }
    __strong id<MTLRenderPipelineState>& pso = S.depth_from_color_psos[(uint32_t)df];
    if (!pso && S.util_lib) {
        MTLRenderPipelineDescriptor* pd = [MTLRenderPipelineDescriptor new];
        pd.vertexFunction = [S.util_lib newFunctionWithName:@"present_vs"];
        pd.fragmentFunction = [S.util_lib newFunctionWithName:@"depth_from_color_fs"];
        pd.depthAttachmentPixelFormat = df;
        NSError* err = nil;
        pso = [S.dev newRenderPipelineStateWithDescriptor:pd error:&err];
        if (!pso) RLog("depth-from-color", "pipeline failed: %s", err.localizedDescription.UTF8String);
    }
    if (!pso) return nil;
    if (!S.depth_copy_dss) {
        MTLDepthStencilDescriptor* dd = [MTLDepthStencilDescriptor new];
        dd.depthCompareFunction = MTLCompareFunctionAlways;
        dd.depthWriteEnabled = YES;
        S.depth_copy_dss = [S.dev newDepthStencilStateWithDescriptor:dd];
    }
    EndEncoders();
    EnsureCmd();
    GnmPassDesc pd;
    pd.depth = {ent.first, nil, 0, GnmLoad::DontCare, GnmStore::Store};
    FullscreenPass(*S.be, pd, pso, S.depth_copy_dss, src);
    S.pending = true;
    ent.second = S.present_idx;
    LogWork("depth texture from memory");
    return ent.first;
}

// Before encoding a draw/dispatch: refresh R32F companions of depth targets that the shader
// samples as color textures, and depth copies of depth textures that live in guest memory.
void PrepareDepthCompanions(const Shader* s, const std::vector<uint32_t>& flat) {
    if (s->imgs.empty()) return;
    ImageDesc scratch; // decoded into only without the stage's table
    for (uint32_t i = 0; i < s->imgs.size(); ++i) {
        if (s->imgs[i].is_storage) continue;
        const ImageDesc* staged = StageImage(s, flat, i, &scratch);
        if (!staged || !staged->valid) continue;
        const ImageDesc& img = *staged;
        if (s->imgs[i].is_depth) {
            if (!S.tex->FindDepthTarget(img.address)) DepthFromMemory(img, true);
            continue;
        }
        if (id<MTLTexture> dt = DepthTargetAsColor(img)) {
            DepthCompanion(dt, true);
        } else if (s->imgs[i].view_type == 14 && img.num_samples == 1) {
            // A Metal texture2d_ms cannot alias a 1x render target. Spread its value to
            // every sample before binding it to the multisample shader.
            id<MTLTexture> src = S.tex->FindColorTarget(img.address);
            if (src && src.textureType == MTLTextureType2D && src.width == img.width && src.height == img.height) {
                id<MTLTexture> twin = EqaaTwin(src, 2);
                if (twin) {
                    EndEncoders();
                    EqaaCopy(src, twin, 0);
                }
            }
        } else if (img.num_samples > 1) {
            SampleOrderCopy(S.tex->FindColorTarget(img.address), true);
        } else {
            ImageDesc mc = img; // MipChainFor changes it
            MipChainFor(mc, true);
        }
    }
}

// The texture-upload command buffer as the backend's current target for this scope (opened if
// needed; its work is committed right before the main command buffer, see Commit).
struct UploadTargetScope {
    GnmCmdTarget prev;
    UploadTargetScope() : prev(S.be->Target()) {
        const bool opened = !S.be->CmdOpen(GnmCmdTarget::Upload);
        if (opened) S.be->BeginCmd(GnmCmdTarget::Upload, @"texture uploads", false);
        S.be->UseTarget(GnmCmdTarget::Upload);
        if (opened) GmWaitForCommitted();
    }
    ~UploadTargetScope() { S.be->UseTarget(prev); }
    UploadTargetScope(const UploadTargetScope&) = delete;
    UploadTargetScope& operator=(const UploadTargetScope&) = delete;
};

// Encodes the copy of a texture's guest memory into up.tex on the GPU: compute detile for tiled
// surfaces, then blit. upload_target false: into the main command buffer (ends the open encoders;
// a barrier orders the detile after the writing dispatches). true: into the upload command buffer
// with its own encoders; the main encoders stay open (and Main's encoder serial is unchanged).
bool EncodeGpuUpload(const ImageDesc& img, const TextureCache::GpuUpload& up, bool upload_target) {
    return EncodeGpuUploadAt(img.address, img.ToSurfaceDesc(), up, upload_target);
}

// The copy itself: guest memory at `address` with surface `sd` (a T#'s, or the cached surface's
// own for a refresh) into up.tex.
bool EncodeGpuUploadAt(uint64_t address, const SurfaceDesc& sd, const TextureCache::GpuUpload& up,
                       bool upload_target) {
    const HitchScope timed(PS4_HITCH_TEX_COPY);
    if (!S.detile_pso || !up.tex || address >= S.ctx->mem_size) return false;
    if (!BackendHas(kGnmCapCompute | kGnmCapCopies, "GPU texture upload")) return false;
    SurfaceLayout layout;
    if (sd.bpp == 0 || (sd.bpp & 7) || !ComputeSurfaceLayout(sd, &layout) || !layout.total_size) return false;
    const uint64_t avail = std::min<uint64_t>(layout.total_size, S.ctx->mem_size - address);
    id<MTLBuffer> gbuf = nil;
    uint64_t goff = 0;
    if (!GuestBuffer(address, avail, GuestAccess::Read, &gbuf, &goff)) return false;
    const bool tiled = sd.tile_mode != TileMode::DisplayLinearAligned && sd.tile_mode != TileMode::DisplayLinearGeneral;
    const uint32_t bpe = sd.bpp / 8;
    id<MTLTexture> tex = up.tex;
    if (up.surf.bpp != sd.bpp || up.layout.total_size != layout.total_size) {
        RLog("gpu-upload", "texture 0x%llx: cached layout differs from the T#", (unsigned long long)address);
    }
    // validate every copy before encoding anything: a surface the copies cannot cover completely
    // is left to the CPU path (the caller marks the texture stale) instead of being marked
    // current with partial contents
    const bool is3d = up.tex_type == MTLTextureType3D;
    const bool is1d = up.tex_type == MTLTextureType1D || up.tex_type == MTLTextureType1DArray;
    const NSUInteger tex_slices = (tex.textureType == MTLTextureTypeCube || tex.textureType == MTLTextureTypeCubeArray)
                                      ? tex.arrayLength * 6 : tex.arrayLength;
    const uint64_t src_size = tiled ? up.layout.total_size : avail; // bytes readable from the copy source
    for (uint32_t m = up.first_level; m < up.levels; ++m) {
        bool bad = m >= up.layout.num_mips;
        uint64_t row = 0, rows = 0, rowbytes = 0, need = 0;
        if (!bad) {
            const MipLayout& ml = up.layout.mips[m];
            const uint32_t w = std::max(1u, up.width >> m), h = is1d ? 1u : std::max(1u, up.height >> m);
            row = (uint64_t)ml.pitch * bpe;
            const uint64_t image = row * ml.height;
            rowbytes = (uint64_t)((w + up.block_width - 1) / up.block_width) * up.bytes_per_block;
            rows = (h + up.block_height - 1) / up.block_height;
            const uint32_t d = is3d ? std::max(1u, up.depth >> m) : 1u;
            const uint32_t slices = is3d ? 1u : std::min<uint32_t>(std::min(up.layers, ml.slices), (uint32_t)tex_slices);
            need = slices ? ml.offset + (uint64_t)(slices - 1) * image + (uint64_t)(d - 1) * image + (rows - 1) * row + rowbytes
                          : 0;
            bad = rowbytes > row || !rows || need > src_size;
        }
        if (bad) {
            static int warned = 0;
            if (warned++ < 16)
                fprintf(stderr, "[gnm-tex] GPU upload of 0x%llx mip %u out of bounds (fmt %u %ux%u levels %u/%u row %llu "
                                "rowbytes %llu rows %llu need %llu have %llu); CPU upload\n",
                        (unsigned long long)address, m, (unsigned)up.tex.pixelFormat, up.width, up.height, up.levels,
                        up.layout.num_mips, (unsigned long long)row, (unsigned long long)rowbytes,
                        (unsigned long long)rows, (unsigned long long)need, (unsigned long long)src_size);
            return false;
        }
    }
    id<MTLBuffer> src = gbuf;
    uint64_t src_base = goff;
    if (tiled) {
        const SurfaceDesc& u = up.surf;
        const uint32_t kf[15] = {(uint32_t)u.tile_mode, u.bpp, u.num_samples, u.width, u.height, u.depth, u.pitch,
                                 u.levels, u.layers, (uint32_t)u.is_block | ((uint32_t)u.is_pow2 << 1) |
                                 ((uint32_t)u.alt_tile << 2), u.bank_swizzle, up.levels, (uint32_t)avail,
                                 (uint32_t)(avail >> 32), up.first_level};
        uint64_t key = Fnv(kf, sizeof(kf));
        id<MTLBuffer> map = nil;
        auto mit = S.detile_maps.find(key);
        if (mit != S.detile_maps.end()) {
            map = mit->second;
        } else {
            std::vector<uint32_t> m;
            if (!BuildDetileMap(up.surf, up.layout, avail, up.first_level, up.levels - up.first_level, &m) || m.empty())
                return false;
            if (S.detile_maps.size() >= 64) {
                for (auto& [k, b] : S.detile_maps) S.be->Evict(b, OpenSeqMax());
                S.detile_maps.clear();
            }
            map = [S.dev newBufferWithBytes:m.data() length:m.size() * 4 options:MTLResourceStorageModeShared];
            if (!map) return false;
            S.be->MakeResident(map, GnmResidencyClass::Builtin);
            S.detile_maps[key] = map;
        }
        // one private staging buffer per power-of-two size class, shared by all surfaces of that
        // class: every use (detile write, blit read) is ordered by Metal's hazard tracking (same
        // tracked buffer, same queue), also between the upload command buffer and the current command buffer
        id<MTLBuffer> staging = TextureStaging(up.layout.total_size,
                                               upload_target ? GnmCmdTarget::Upload : S.be->Target());
        if (!staging) return false;
        const uint32_t count = (uint32_t)(map.length / 4);
        const uint32_t params[4] = {bpe, count, (uint32_t)avail, 0};
        std::optional<UploadTargetScope> on_upload;
        if (upload_target) {
            on_upload.emplace();
            if (S.be->OpenEncoder() != GnmEncoder::None) S.be->EndEncoder();
            S.be->BeginCompute(true); // the serial dispatch type, as [cb computeCommandEncoder]
        } else {
            ComputeEncoder();
            S.be->Barrier(kGnmStageDispatch, kGnmStageDispatch, kGnmScopeBuffers); // after the writing dispatches
        }
        S.be->SetComputePipeline(S.detile_pso);
        S.be->BindBuffer(GnmStage::Compute, 0, gbuf, goff);
        S.be->BindBuffer(GnmStage::Compute, 1, staging, 0);
        S.be->BindBuffer(GnmStage::Compute, 2, map, 0);
        S.be->BindBytes(GnmStage::Compute, 3, params, sizeof(params));
        S.be->DispatchThreads(MTLSizeMake(count, 1, 1), MTLSizeMake(256, 1, 1));
        if (upload_target) S.be->EndEncoder();
        else g_cstate.Reset(S.be->EncoderSerial()); // state set behind the dispatches' back
        on_upload.reset();
        src = staging;
        src_base = 0;
    }
    std::optional<UploadTargetScope> on_upload;
    if (upload_target) {
        on_upload.emplace();
        if (S.be->OpenEncoder() != GnmEncoder::None) S.be->EndEncoder();
    } else {
        EndEncoders();
        EnsureCmd();
    }
    S.be->BeginCopies();
    for (uint32_t m = up.first_level; m < up.levels; ++m) { // bounds validated above
        const MipLayout& ml = up.layout.mips[m];
        const uint32_t w = std::max(1u, up.width >> m), h = is1d ? 1u : std::max(1u, up.height >> m);
        const uint64_t row = (uint64_t)ml.pitch * bpe, image = row * ml.height;
        const uint64_t rowbytes = (uint64_t)((w + up.block_width - 1) / up.block_width) * up.bytes_per_block;
        const uint64_t rows = (h + up.block_height - 1) / up.block_height;
        const uint32_t d = is3d ? std::max(1u, up.depth >> m) : 1u;
        const uint32_t slices = is3d ? 1u : std::min<uint32_t>(std::min(up.layers, ml.slices), (uint32_t)tex_slices);
        for (uint32_t sl = 0; sl < slices; ++sl) {
            const uint64_t off = src_base + ml.offset + (uint64_t)sl * image;
            S.be->CopyBufferToTexture(src, off, row, is3d ? image : 0, MTLSizeMake(w, h, d), tex, sl,
                                      m - up.first_level, MTLOriginMake(0, 0, 0));
        }
    }
    S.be->EndEncoder();
    on_upload.reset();
    if (!upload_target) {
        S.pending = true;
        LogWork("GPU texture upload");
    }
    return true;
}

// Hazard path: the texture's guest memory is written by GPU work that has not completed yet,
// so the copy goes into the current command buffer behind that work. Returns false if nothing
// was encoded and the caller must fall back to draining the GPU.
bool GpuUploadTexture(const ImageDesc& img, uint64_t write_epoch) {
    if (!S.detile_pso || img.address >= S.ctx->mem_size) return false;
    // the caller drains the GPU, then uploads on the CPU (not reached with PS4_GNM_MTL4_ONLY_CLEARS:
    // draws skip ResolveTextureHazards there, dispatches are skipped)
    if (!BackendHas(kGnmCapCompute | kGnmCapCopies)) return false;
    TextureCache::GpuUpload up;
    if (!S.tex->GetTextureForGpuUpload(img, write_epoch, S.write_epoch + 1, &up)) return false;
    if (!up.tex) return true; // already current (or a GPU-owned surface)
    if (EncodeGpuUpload(img, up, false)) return true;
    S.tex->MarkStale(img.address, up.tex);
    return false;
}

const bool g_verify_gpu_upload = getenv("PS4_GNM_VERIFY_GPU_UPLOAD") != nullptr;

// Debug: compares a GPU copy with a CPU upload of the same guest memory once the GPU is done,
// over every mip level and every array/cube/depth slice the uploads write. The game rewriting
// the memory between encoding and execution also shows as a difference, so a single report at
// an address needs a second look.
void VerifyGpuUpload(const ImageDesc& img, const TextureCache::GpuUpload& up) {
    if (up.first_level) return; // it compares the levels of a whole surface
    id<MTLTexture> tex = up.tex;
    MTLTextureDescriptor* td = [MTLTextureDescriptor new];
    td.textureType = tex.textureType;
    td.pixelFormat = tex.pixelFormat;
    td.width = tex.width;
    td.height = tex.height;
    td.depth = tex.depth;
    td.mipmapLevelCount = tex.mipmapLevelCount;
    td.arrayLength = tex.arrayLength;
    td.usage = MTLTextureUsageShaderRead;
    td.storageMode = MTLStorageModeShared;
    id<MTLTexture> ref = [S.dev newTextureWithDescriptor:td];
    if (!ref || !S.tex->DebugCpuUploadInto(img, ref)) return;
    // subresources written by both uploads (same limits as EncodeGpuUpload / UploadLockedImpl)
    const NSUInteger tex_slices = (tex.textureType == MTLTextureTypeCube || tex.textureType == MTLTextureTypeCubeArray)
                                      ? tex.arrayLength * 6 : tex.arrayLength;
    std::vector<uint32_t> slices_per_level;
    for (uint32_t m = 0; m < up.levels && m < up.layout.num_mips && m < tex.mipmapLevelCount; ++m)
        slices_per_level.push_back(up.tex_type == MTLTextureType3D
                                       ? 1u
                                       : std::min<uint32_t>(std::min(up.layers, up.layout.mips[m].slices),
                                                            (uint32_t)tex_slices));
    const uint64_t addr = img.address;
    const uint32_t bpb = img.pixel.bytes_per_block, bw = std::max(1u, img.pixel.block_width),
                   bh = std::max(1u, img.pixel.block_height);
    const uint32_t fmt = img.pixel.mtl_format, tile = (uint32_t)img.tile_mode, type = (uint32_t)up.tex_type;
    AfterGpu([tex, ref, addr, bpb, bw, bh, fmt, tile, type, slices_per_level] {
        static std::atomic<uint32_t> n_same{0}, n_diff{0};
        static std::atomic<uint64_t> n_sub{0};
        const bool is3d = tex.textureType == MTLTextureType3D;
        const bool is1d = tex.textureType == MTLTextureType1D || tex.textureType == MTLTextureType1DArray;
        uint32_t bad_subs = 0, first_m = 0, first_sl = 0, subs = 0;
        uint64_t bad_bytes = 0;
        std::vector<uint8_t> a, b;
        for (uint32_t m = 0; m < slices_per_level.size(); ++m) {
            const NSUInteger w = std::max<NSUInteger>(1, tex.width >> m), h = is1d ? 1 : std::max<NSUInteger>(1, tex.height >> m);
            const NSUInteger d = is3d ? std::max<NSUInteger>(1, tex.depth >> m) : 1;
            const NSUInteger row = (w + bw - 1) / bw * bpb, image = row * ((h + bh - 1) / bh);
            a.resize(image * d);
            b.resize(image * d);
            const MTLRegion r = MTLRegionMake3D(0, 0, 0, w, h, d);
            for (uint32_t sl = 0; sl < slices_per_level[m]; ++sl) {
                [tex getBytes:a.data() bytesPerRow:row bytesPerImage:image fromRegion:r mipmapLevel:m slice:sl];
                [ref getBytes:b.data() bytesPerRow:row bytesPerImage:image fromRegion:r mipmapLevel:m slice:sl];
                ++subs;
                if (a == b) continue;
                if (!bad_subs++) first_m = m, first_sl = sl;
                for (size_t i = 0; i < a.size(); ++i) bad_bytes += a[i] != b[i];
            }
        }
        n_sub += subs;
        if (!bad_subs) {
            n_same++;
        } else {
            n_diff++;
            fprintf(stderr, "[gnm-verify] GPU upload of 0x%llx differs from the CPU upload: fmt %u tile %u type %u "
                            "%lux%lux%lu (depth or array length) levels %zu, %u of %u subresources (first: mip %u slice %u), %llu bytes\n",
                    (unsigned long long)addr, fmt, tile, type, (unsigned long)tex.width, (unsigned long)tex.height,
                    (unsigned long)(is3d ? tex.depth : tex.arrayLength), slices_per_level.size(), bad_subs, subs,
                    first_m, first_sl, (unsigned long long)bad_bytes);
        }
        if ((n_same + n_diff) % 50 == 0)
            fprintf(stderr, "[gnm-verify] GPU uploads checked: %u equal, %u different (%llu subresources)\n",
                    n_same.load(), n_diff.load(), (unsigned long long)n_sub.load());
    });
}

// Sampled texture for BindStage. A large texture that needs an upload from guest memory is
// copied on the GPU in the upload command buffer (committed before the current one): the CPU
// detile of a big texture costs milliseconds on the encoder thread. Small textures, and copies
// that cannot be encoded, keep the CPU upload. PS4_GNM_GPU_UPLOAD_MIN_KB: threshold (default
// 256; 0: every size; -1: off). -1 turns off only this bind-time GPU path: the hazard path
// (GpuUploadTexture, for memory with GPU writes still pending) still copies on the GPU through
// the shared staging pool (S.detile_staging) with EncodeGpuUpload's up-front bounds check.
id<MTLTexture> SampledTexture(const ImageDesc& img) {
    GmApplyInvalidations();
    static const int64_t min_kb = [] {
        const char* v = getenv("PS4_GNM_GPU_UPLOAD_MIN_KB");
        return v ? (int64_t)atoll(v) : (int64_t)256;
    }();
    if (min_kb < 0 || !S.detile_pso || !BackendHas(kGnmCapCompute | kGnmCapCopies)) return S.tex->GetTexture(img);
    // the upload command buffer runs before all of the main one: the copy is current only for the
    // writes before it, so every write recorded in the main one (also earlier in this draw) still invalidates it
    TextureCache::GpuUpload up;
    id<MTLTexture> tex =
        S.tex->GetTextureForGpuRefresh(img, S.cmd_start_epoch, std::max<uint64_t>(1, (uint64_t)min_kb << 10), &up);
    if (!up.tex) return tex;
    // guest memory with GPU writes not yet executed (encoded or in flight), or overlapping a
    // GPU-owned surface: keep the CPU upload at bind time, as before the GPU path
    if (OverlapsPendingWrite(img.address, up.layout.total_size) ||
        S.tex->OverlapsGpuTexture(img.address, up.layout.total_size)) {
        S.tex->MarkStale(img.address, up.tex);
        return S.tex->GetTexture(img);
    }
    if (EncodeGpuUpload(img, up, true)) {
        g_hitch.gpu_uploads++;
        S.n_bind_uploads.fetch_add(1, std::memory_order_relaxed);
        if (g_verify_gpu_upload) VerifyGpuUpload(img, up);
        return tex;
    }
    S.tex->MarkStale(img.address, up.tex);
    return S.tex->GetTexture(img);
}

// Small color targets whose memory the stage reads as a buffer: their texels are copied there
// first. The hardware has them in memory; here they are only in the target's texture.
// shortcut: targets of at most kSmallTargetTexels texels (blits of one texel each), drawn by VS/PS
// draws; a larger one read as a buffer needs a retile on the GPU.
void CopySmallTargets(const Shader* s, const std::vector<uint32_t>& flat) {
    for (uint32_t i = 0; i < s->bufs.size() && !S.small_targets.empty(); ++i) {
        uint32_t v[4];
        gcn_buffer_desc bd{};
        if (s->bufs[i].type != GCN_BUFFER_GUEST ||
            !gcn_shader_fetch_buffer_sharp(s->sh, i, flat.data(), s->code_addr, v))
            continue;
        gcn_decode_buffer(v, &bd);
        // after a frame without a draw its memory may have another use
        for (auto it = S.small_targets.begin(); it != S.small_targets.end();)
            it = it->second.present + 1 < S.present_idx ? S.small_targets.erase(it) : std::next(it);
        for (auto& [address, t] : S.small_targets) {
            if (t.copied || address >= bd.base_address + bd.size_bytes || address + t.size <= bd.base_address) continue;
            t.copied = true;
            static std::vector<TexelAt>& texels = *new std::vector<TexelAt>;
            id<MTLBuffer> db = nil;
            uint64_t off = 0;
            if (!SmallTargetTexelsAt(t.c, (uint32_t)t.tex.width, (uint32_t)t.tex.height, &texels) ||
                !GuestBuffer(address, t.size, GuestAccess::Write, &db, &off)) {
                RLog("small-target", "0x%llx not written to guest memory", (unsigned long long)address);
                continue;
            }
            EndEncoders();
            EnsureCmd();
            S.be->BeginCopies();
            for (const TexelAt& x : texels)
                S.be->CopyTextureToBuffer(t.tex, MTLSizeMake(1, 1, 1), db, t.c.bpp / 8, off + x.offset, 0,
                                          MTLOriginMake(x.x, x.y, 0));
            S.be->EndEncoder();
            S.pending = true;
            NoteGpuWrite(address, t.size);
            LogWork("color target -> guest memory");
        }
    }
}

// Sampled textures are uploaded from guest memory by the CPU when bound. If encoded (not yet
// executed) GPU work writes that memory, the texture is copied on the GPU instead (or, if that
// is not possible, the GPU is drained first). Must run before encoding starts.
void ResolveTextureHazards(const Shader* s, const std::vector<uint32_t>& flat) {
    CopySmallTargets(s, flat);
    if (s->imgs.empty()) return;
    GmApplyInvalidations();
    // sampled and storage images of a GPU-owned surface that buffer stores overwrote; and, while
    // stores of fast guest memory dispatches may still come in, the storage images as GPU write
    // sites (RefreshGuestNewer). Also lazily upgrade compressed GPU color render targets if they
    // are bound as storage images or cross-family pixel format views.
    const bool check_guest_newer = S.tex->GuestNewerCount() || S.store_tickets;
    const bool lean = S.tex->AnyLean();
    ImageDesc scratch; // decoded into only without the stage's table
    for (uint32_t i = 0; i < s->imgs.size(); ++i) {
        if (s->imgs[i].is_depth) continue;
        // a volume rendered into layers is copied into a 3D texture before it is sampled
        const bool volume = !s->imgs[i].is_storage && s->imgs[i].view_type == (uint32_t)ps4gnm::ImageType::Color3D;
        if (!check_guest_newer && !s->imgs[i].is_storage && !volume && S.dcc_fills.empty() && !lean) continue;
        const ImageDesc* staged = StageImage(s, flat, i, &scratch);
        if (!staged || !staged->valid) continue;
        const ImageDesc& img = *staged;
        if (lean && !s->imgs[i].is_storage) S.tex->EnsureViewUsage(img);
        ClearUndrawnDcc(img);
        if (check_guest_newer) RefreshGuestNewer(img.address, nil, s->imgs[i].is_storage);
        if (s->imgs[i].is_storage) {
            if (img.mtl_texture_type == MTLTextureType3D) {
                ImageDesc level = img;
                SelectMipLevel(&level);
                S.tex->PrepareVolumeStorage(level);
            }
            S.tex->EnsureColorTargetUsage(img, true);
        }
        if (volume) S.tex->PrepareVolume(img);
    }
    PruneCompletedWrites();
    if (S.pending_writes.Empty()) return;
    for (uint32_t i = 0; i < s->imgs.size(); ++i) {
        if (s->imgs[i].is_depth) continue;
        if (s->imgs[i].is_storage) {
            uint64_t approx = 0;
            const ImageDesc* staged = StageImage(s, flat, i, &scratch, &approx);
            if (!staged || !staged->valid) continue;
            const ImageDesc& img = *staged;
            if (OverlapsPendingWrite(img.address, approx) && !S.tex->OverlapsGpuTexture(img.address, 1)) {
                const bool can_gpu = S.detile_pso != nil && BackendHas(kGnmCapCompute | kGnmCapCopies);
                if (id<MTLTexture> st = S.tex->GetStorageTexture(img, can_gpu))
                    RefreshGuestNewer(img.address, st, true);
            }
            continue;
        }
        uint64_t approx = 0;
        const ImageDesc* staged = StageImage(s, flat, i, &scratch, &approx);
        if (!staged || !staged->valid) continue;
        const ImageDesc& img = *staged;
        GpuWrite hit{};
        if (OverlapsPendingWrite(img.address, approx, &hit)) {
            if (S.tex->OverlapsGpuTexture(img.address, 1)) continue; // GPU-owned: no CPU upload
            // copy the texture on the GPU behind the writing work; drain only if that fails
            if (GpuUploadTexture(img, hit.epoch)) continue;
            RLog("hazard", "texture 0x%llx (fmt %u/%u %ux%ux%u pitch %u levels %u layers %u tile %u type %u) written by pending GPU work (0x%llx+0x%llx): draining",
                 (unsigned long long)img.address, img.raw_dfmt, img.raw_nfmt, img.width, img.height, img.depth, img.pitch,
                 img.num_levels, img.num_layers, (uint32_t)img.tile_mode, (uint32_t)img.type,
                 (unsigned long long)hit.addr, (unsigned long long)hit.size);
            Commit();
            WaitAll();
            return;
        }
    }
}

template <class Regs>
gcn_push_data MakePushData(const Regs& regs) {
    // shadPS4 MakeUserData
    gcn_push_data p{};
    const uint32_t vte = regs[0xA206];
    p.xscale = (vte & 1) ? AsF(regs[0xA10F]) : 1.f;
    p.xoffset = (vte & 2) ? AsF(regs[0xA110]) : 0.f;
    p.yscale = (vte & 4) ? AsF(regs[0xA111]) : 1.f;
    p.yoffset = (vte & 8) ? AsF(regs[0xA112]) : 0.f;
    // PA_SU_POINT_SIZE: width in bits 31:16, 1/8 pixel units; PA_SU_POINT_MINMAX: min 15:0, max 31:16
    const uint32_t mm = regs[0xA281];
    const float lo = float(mm & 0xffff) / 8.f, hi = float(mm >> 16) / 8.f;
    p.point_size = std::min(std::max(float(regs[0xA280] >> 16) / 8.f, lo), hi);
    p.object_id = regs[0xC248];
    return p;
}

static bool SameTextureOrView(id<MTLTexture> a, id<MTLTexture> b) {
    return a == b || (a.parentTexture && a.parentTexture == b) || (b.parentTexture && a == b.parentTexture);
}

// The pass's attachments (PassUse's bits, depth and stencil together) an image at [address,
// address + size) aliases, by guest address range or by the render target texture found at its
// address. `all`: every one; otherwise the first found.
static uint32_t ImageHitsAttachment(const PassKey& pass, uint64_t address, uint64_t size, bool all) {
    constexpr uint32_t kDs = PassUse::kDepth | PassUse::kStencil;
    const uint64_t end = address + size;
    const auto overlaps = [&](uint64_t a, uint64_t n) { return a && address < a + std::max<uint64_t>(n, 1) && end > a; };
    uint32_t hits = 0;
    if (pass.depth && (overlaps(pass.depth_addr, pass.depth_size) || overlaps(pass.stencil_addr, pass.stencil_size))) {
        hits |= kDs;
        if (!all) return hits;
    }
    bool any_color = false;
    for (int c = 0; c < 8; ++c) {
        if (!pass.color[c]) continue;
        any_color = true;
        if (overlaps(pass.color_addr[c], pass.color_size[c])) {
            hits |= 1u << c;
            if (!all) return hits;
        }
    }
    if (!S.tex) return hits;
    if (pass.depth && !(hits & kDs)) {
        if (id<MTLTexture> dt = S.tex->FindDepthTarget(address))
            if (SameTextureOrView(dt, pass.depth)) {
                hits |= kDs;
                if (!all) return hits;
            }
    }
    if (any_color) {
        if (id<MTLTexture> ct = S.tex->FindColorTarget(address))
            for (int c = 0; c < 8; ++c)
                if (pass.color[c] && SameTextureOrView(ct, pass.color[c])) {
                    hits |= 1u << c;
                    if (!all) return hits;
                }
    }
    return hits;
}

// The pass's attachments an image of the stage reads (all: every one, and PassUse::kStored if an
// image it stores to is among them; otherwise the first found).
uint32_t StageAttachmentHits(const PassKey& pass, const Shader* s, const std::vector<uint32_t>& flat, bool all) {
    if (!s || s->imgs.empty()) return 0;
    uint32_t hits = 0;
    static const bool no_companion_merge = getenv("PS4_GNM_NO_DEPTH_COMPANION_MERGE") != nullptr;
    ImageDesc scratch; // decoded into only without the stage's table
    for (uint32_t i = 0; i < s->imgs.size(); ++i) {
        uint64_t approx = 0;
        const ImageDesc* staged = StageImage(s, flat, i, &scratch, &approx);
        if (!staged || !staged->valid || !staged->address) continue;
        const ImageDesc& img = *staged;
        const uint32_t hit = ImageHitsAttachment(pass, img.address, std::max<uint64_t>(approx, 1), all);
        if (!hit) continue;
        // BindStage samples a separate R32F companion for non-shadow depth reads. Its
        // guest address still names the depth attachment, but the Metal texture does not.
        // Only exempt a prepared, current companion; PrepareDepthCompanions ends the
        // encoder and refreshes it whenever the source depth version changes.
        // Checked only after a hit: these lookups are the expensive part, and hits are rare.
        if (!no_companion_merge && !s->imgs[i].is_depth && !s->imgs[i].is_storage && S.tex && !StencilPlaneDepth(img)) {
            if (id<MTLTexture> dt = DepthTargetFor(img.address, img)) {
                void* depth_key = (__bridge void*)dt;
                auto c = S.depth_comp.find(depth_key);
                auto v = S.depth_version.find(depth_key);
                if (c != S.depth_comp.end() && v != S.depth_version.end() &&
                    IndependentDepthCompanion(c->second.tex, c->second.version, v->second, pass.depth, pass.color))
                    continue;
            }
        }
        hits |= hit;
        if (s->imgs[i].is_storage) hits |= PassUse::kStored;
        if (!all) return hits;
    }
    return hits;
}
bool StageHasAttachmentHazard(const PassKey& pass, const Shader* s, const std::vector<uint32_t>& flat) {
    return StageAttachmentHits(pass, s, flat, false) != 0;
}

bool HasPassAttachmentHazard(const PassKey& pass, const Shader* vs, const std::vector<uint32_t>& vs_flat,
                             const Shader* ps, const std::vector<uint32_t>& ps_flat) {
    if (!pass.depth && !pass.color[0] && !pass.color[1] && !pass.color[2] && !pass.color[3] &&
        !pass.color[4] && !pass.color[5] && !pass.color[6] && !pass.color[7])
        return false;
    if (StageHasAttachmentHazard(pass, vs, vs_flat)) return true;
    if (StageHasAttachmentHazard(pass, ps, ps_flat)) return true;
    return false;
}

// The attachments of the open render pass the draw samples (StageAttachmentHits), 0 with none open.
uint32_t OpenPassHits(const Shader* vs, const std::vector<uint32_t>& vs_flat, const Shader* ps,
                      const std::vector<uint32_t>& ps_flat) {
    if (S.be->OpenEncoder() != GnmEncoder::Render) return 0;
    return StageAttachmentHits(S.pass, vs, vs_flat, true) | StageAttachmentHits(S.pass, ps, ps_flat, true);
}

// The attachments (PassUse's bits) a draw into `key` with these colour write masks writes.
uint32_t DrawWrites(const PassKey& key, const uint32_t (&write_mask)[8], const RenderState& rs) {
    uint32_t w = 0;
    for (uint32_t i = 0; i < 8; ++i)
        if (key.color[i] && write_mask[i]) w |= 1u << i;
    if (key.depth && rs.ds.depth_write) w |= PassUse::kDepth;
    if (key.depth && rs.ds.stencil_test && (rs.ds.front.write_mask || rs.ds.back.write_mask)) w |= PassUse::kStencil;
    return w;
}

// Draws that sampled an attachment of the open pass, per stats period: one the pass had written (or
// the draw itself writes), and one it had only loaded (depth, or colour only)
struct HazardStats {
    uint64_t written = 0, loaded_depth = 0, loaded_color = 0;
};
HazardStats g_hazards;

// Whether the draw needs a new pass because of what it samples and writes of the open one.
bool OpenPassSplits(uint32_t hits, uint32_t writes) {
    return g_gpu_opt.On(kGpuOptReadOnly) ? S.pass_use.Splits(hits, writes) : hits != 0;
}

// =====================================================================================
// Render passes
// =====================================================================================
struct ClearReq {
    bool color[8] = {};
    MTLClearColor color_value[8];
    bool depth = false;
    double depth_value = 0;
    bool stencil = false;
    uint32_t stencil_value = 0;
    bool any() const {
        for (bool c : color)
            if (c) return true;
        return depth || stencil;
    }
};

bool HasStencil(MTLPixelFormat f) {
    return f == MTLPixelFormatDepth32Float_Stencil8 || f == MTLPixelFormatStencil8 ||
           f == MTLPixelFormatX32_Stencil8;
}

// ---- EQAA (PA_SC_AA_CONFIG multisampled rasterization into single-sample targets) ----------
// The console evaluates coverage and depth of such a pass at sample 0 of the programmed sample
// pattern. PS4 Pro checkerboard rendering depends on that being bit-exact: a 2x depth pre-pass
// is copied (sample 0) into a 1x buffer and the G-buffer pass then tests depth EQUAL against
// it. Metal cannot rasterize a single-sample pass at a custom position with the same depth
// interpolation as a multisampled one, so the pass is drawn into multisampled stand-ins of
// its targets with the same sample positions, and sample 0 is written back afterwards.

static bool IsUintFormat(MTLPixelFormat f) {
    switch (f) {
    case MTLPixelFormatR8Uint: case MTLPixelFormatRG8Uint: case MTLPixelFormatRGBA8Uint:
    case MTLPixelFormatR16Uint: case MTLPixelFormatRG16Uint: case MTLPixelFormatRGBA16Uint:
    case MTLPixelFormatR32Uint: case MTLPixelFormatRG32Uint: case MTLPixelFormatRGBA32Uint:
    case MTLPixelFormatRGB10A2Uint:
        return true;
    default:
        return false;
    }
}

static bool IsSintFormat(MTLPixelFormat f) {
    switch (f) {
    case MTLPixelFormatR8Sint: case MTLPixelFormatRG8Sint: case MTLPixelFormatRGBA8Sint:
    case MTLPixelFormatR16Sint: case MTLPixelFormatRG16Sint: case MTLPixelFormatRGBA16Sint:
    case MTLPixelFormatR32Sint: case MTLPixelFormatRG32Sint: case MTLPixelFormatRGBA32Sint:
        return true;
    default:
        return false;
    }
}

static bool IsDepthFormat(MTLPixelFormat f) {
    return f == MTLPixelFormatDepth16Unorm || f == MTLPixelFormatDepth32Float ||
           f == MTLPixelFormatDepth32Float_Stencil8;
}

id<MTLRenderPipelineState> DepthCopyPso(MTLPixelFormat fmt, NSUInteger samples, bool from_ms, uint32_t sample_order);

// Multisampled stand-in of a single-sample color or depth target.
id<MTLTexture> EqaaTwin(id<MTLTexture> t, uint32_t samples) {
    auto it = S.eqaa_twin.find((__bridge void*)t);
    if (it != S.eqaa_twin.end() && it->second.sampleCount == samples) return it->second;
    MTLTextureDescriptor* td = [MTLTextureDescriptor texture2DDescriptorWithPixelFormat:t.pixelFormat width:t.width
                                                                                 height:t.height mipmapped:NO];
    td.textureType = MTLTextureType2DMultisample;
    td.sampleCount = samples;
    td.usage = MTLTextureUsageRenderTarget | MTLTextureUsageShaderRead;
    td.storageMode = MTLStorageModePrivate;
    id<MTLTexture> twin = [S.dev newTextureWithDescriptor:td];
    if (!twin) return nil;
    OwnTextureMade(twin);
    if (it != S.eqaa_twin.end()) {
        OwnTextureDropped(it->second); // the stand-in with another sample count
        S.eqaa_orig.erase((__bridge void*)it->second);
    }
    S.eqaa_twin[(__bridge void*)t] = twin;
    S.eqaa_orig[(__bridge void*)twin] = t;
    return twin;
}

// Copies src into dst where one of them is multisampled (both: the samples reordered by sample_order,
// colors only): every sample from the single-sample
// texture, or sample 0 of the multisampled one (sample_order: ps4gnm::SampleOrderOfQuad).
void EqaaCopy(id<MTLTexture> src, id<MTLTexture> dst, uint32_t sample_order) {
    const bool to_ms = dst.sampleCount > 1;
    const MTLPixelFormat f = dst.pixelFormat;
    id<MTLRenderPipelineState> pso = nil;
    if (IsDepthFormat(f)) {
        pso = DepthCopyPso(f, dst.sampleCount, !to_ms, sample_order);
    } else {
        const int kind = IsUintFormat(f) ? 1 : IsSintFormat(f) ? 2 : 0;
        const int op = !to_ms ? 0 : src.sampleCount > 1 ? 2 : 1;
        const uint64_t key = ((uint64_t)sample_order << 32) | ((uint64_t)f << 12) | (dst.sampleCount << 4) | (op << 2) | kind;
        __strong id<MTLRenderPipelineState>& p = S.eqaa_psos[key];
        if (!p && S.util_lib) {
            static const char* names[3][3] = {{"eqaa_resolve_f", "eqaa_resolve_u", "eqaa_resolve_i"},
                                              {"eqaa_spread_f", "eqaa_spread_u", "eqaa_spread_i"},
                                              {"eqaa_reorder_f", "eqaa_reorder_u", "eqaa_reorder_i"}};
            MTLRenderPipelineDescriptor* pd = [MTLRenderPipelineDescriptor new];
            pd.vertexFunction = [S.util_lib newFunctionWithName:@"present_vs"];
            NSError* err = nil;
            pd.fragmentFunction = ps4gnm::SampleOrderFunction(S.util_lib, names[op][kind], sample_order, &err);
            pd.colorAttachments[0].pixelFormat = f;
            pd.rasterSampleCount = dst.sampleCount;
            p = [S.dev newRenderPipelineStateWithDescriptor:pd error:&err];
            if (!p) RLog("eqaa-pso", "EQAA copy pipeline failed: %s", err.localizedDescription.UTF8String);
        }
        pso = p;
    }
    if (!pso) return;
    EnsureCmd();
    GnmPassDesc pd;
    if (IsDepthFormat(f)) {
        if (!S.depth_copy_dss) {
            MTLDepthStencilDescriptor* dd = [MTLDepthStencilDescriptor new];
            dd.depthCompareFunction = MTLCompareFunctionAlways;
            dd.depthWriteEnabled = YES;
            S.depth_copy_dss = [S.dev newDepthStencilStateWithDescriptor:dd];
        }
        pd.depth = {dst, nil, 0, GnmLoad::DontCare, GnmStore::Store};
        if (HasStencil(f)) pd.stencil = {dst, nil, 0, GnmLoad::Load, GnmStore::Store};
    } else {
        pd.color[0] = {dst, nil, 0, GnmLoad::DontCare, GnmStore::Store};
    }
    FullscreenPass(*S.be, pd, pso, IsDepthFormat(f) ? S.depth_copy_dss : nil, src);
    S.pending = true;
}

id<MTLTexture> SampleOrderCopy(id<MTLTexture> t, bool encode) {
    if (!t || t.sampleCount < 2 || S.color_sample_order.empty()) return t;
    id<MTLTexture> src = t.parentTexture ? t.parentTexture : t;
    auto it = S.color_sample_order.find((__bridge void*)src);
    if (it == S.color_sample_order.end() || !it->second.order || src.textureType != MTLTextureType2DMultisample) return t;
    State::OrderedColor& o = it->second;
    if (encode && o.copied != o.version) {
        if (!o.copy) {
            MTLTextureDescriptor* td = [MTLTextureDescriptor texture2DDescriptorWithPixelFormat:src.pixelFormat width:src.width
                                                                                         height:src.height mipmapped:NO];
            td.textureType = MTLTextureType2DMultisample;
            td.sampleCount = src.sampleCount;
            td.usage = MTLTextureUsageRenderTarget | MTLTextureUsageShaderRead | MTLTextureUsagePixelFormatView;
            td.storageMode = MTLStorageModePrivate;
            o.copy = [S.dev newTextureWithDescriptor:td];
            if (!o.copy) return t;
            OwnTextureMade(o.copy);
        }
        EndEncoders(); // the stand-ins of an open pass are written back
        EqaaCopy(src, o.copy, o.order);
        LogWork("sample order copy");
        o.copied = o.version;
    }
    if (!o.copy || o.copied != o.version) return t;
    if (t == src) return o.copy;
    return [o.copy newTextureViewWithPixelFormat:t.pixelFormat textureType:t.textureType levels:NSMakeRange(0, 1)
                                          slices:NSMakeRange(0, 1) swizzle:t.swizzle];
}

// Writes sample 0 of the stand-ins of the render pass that just ended back to their targets.
void ResolveEqaaPass() {
    if (S.eqaa_open.empty()) return;
    auto open = std::move(S.eqaa_open);
    S.eqaa_open.clear();
    for (auto& [twin, target] : open) {
        EqaaCopy(twin, target, S.eqaa_sample_order);
        if (IsDepthFormat(target.pixelFormat)) BumpDepthVersion(target);
    }
    LogWork("EQAA write-back");
}

// Samples a pass is rasterized with: PA_SC_AA_CONFIG.MSAA_NUM_SAMPLES, which counts only with
// PA_SC_MODE_CNTL_0.MSAA_ENABLE (games leave the sample count of the last multisampled pass behind).
template <class Regs>
uint32_t AaSamples(const Regs& regs) {
    return regs[0xA292] & 1 ? 1u << (regs[0xA2F8] & 7) : 1u;
}

// The sample locations of a multisampled pass. Metal has one pattern for all pixels of a pass: that
// of the quad's first pixel.
// The others' order of the samples is put right where single samples are read: the write-back of
// stand-ins and the copies of multisampled depth buffers and color targets.
// shortcut: EQAA passes without stand-ins (stencil test) keep the first pixel's order, until a title
// with such a pattern has them.
template <class Regs>
void SetSampleLocs(PassKey& key, const Regs& regs, uint32_t samples, uint32_t aa_samples) {
    if (samples <= 1 || aa_samples <= 1) return;
    key.sample_locs = regs[0xA2FE];
    const uint32_t locs[4] = {regs[0xA2FE], regs[0xA302], regs[0xA306], regs[0xA30A]};
    if (!ps4gnm::SampleOrderOfQuad(locs, samples, &key.sample_order))
        RLog("sample-locs", "sample locations %08x %08x %08x %08x: the pixels of a quad do not share them", locs[0],
             locs[1], locs[2], locs[3]);
}

struct PassSplitStats {
    uint64_t clr_any = 0;
    uint64_t depth_diff = 0;
    uint64_t color_subset = 0;
    uint64_t color_diff = 0;
    uint64_t dim_diff = 0;
    uint64_t hazard = 0;
    uint64_t la_calls = 0;
    uint64_t la_no_next = 0;
    uint64_t la_added = 0;
    uint64_t la_stop_nondraw = 0;
    uint64_t la_stop_clr = 0;
    uint64_t la_stop_pend = 0;
    uint64_t la_stop_diff = 0;
    uint64_t la_stop_sc = 0;
    uint64_t la_stop_haz = 0;
};
static PassSplitStats g_pass_splits;

// The memory traffic of the passes' attachments per stats period, as uncompressed texels
// (perf line "attachments"); lean: the part of it in textures lossless compression may act on.
struct AttachmentTraffic {
    uint64_t load = 0, store = 0, lean = 0, clear = 0;
};
static AttachmentTraffic g_attachments;

static uint32_t TexelBytes(MTLPixelFormat f) {
    switch (f) {
    case MTLPixelFormatR8Unorm: case MTLPixelFormatR8Uint: case MTLPixelFormatR8Snorm: case MTLPixelFormatStencil8: return 1;
    case MTLPixelFormatRG8Unorm: case MTLPixelFormatRG8Snorm: case MTLPixelFormatR16Float: case MTLPixelFormatR16Unorm:
    case MTLPixelFormatR16Uint: case MTLPixelFormatDepth16Unorm: return 2;
    case MTLPixelFormatRGBA16Float: case MTLPixelFormatRGBA16Unorm: case MTLPixelFormatRGBA16Snorm:
    case MTLPixelFormatRGBA16Uint: case MTLPixelFormatRG32Float: case MTLPixelFormatRG32Uint: return 8;
    case MTLPixelFormatDepth32Float_Stencil8: return 5;
    case MTLPixelFormatRGBA32Float: case MTLPixelFormatRGBA32Uint: return 16;
    default: return 4;
    }
}

static void CensusPass(const GnmPassDesc& pd, const PassKey& key) {
    std::string line;
    const bool log = g_pass_census.load(std::memory_order_relaxed);
    const auto add = [&](const GnmAttachment& a, const char* name, uint64_t address) {
        if (!a.tex) return;
        const uint64_t n = (uint64_t)a.tex.width * a.tex.height * std::max<uint64_t>(1, a.tex.sampleCount) *
                           std::max(1u, pd.array_length) * TexelBytes(a.tex.pixelFormat);
        const bool lean = !(a.tex.usage & (MTLTextureUsagePixelFormatView | MTLTextureUsageShaderWrite));
        (a.load == GnmLoad::Load ? g_attachments.load : g_attachments.clear) += n;
        g_attachments.store += n;
        if (lean) g_attachments.lean += a.load == GnmLoad::Load ? 2 * n : n;
        if (!log) return;
        char b[160];
        snprintf(b, sizeof(b), " %s 0x%llx %lux%lu s%lu fmt %lu usage 0x%lx %s%s;", name, (unsigned long long)address,
                 (unsigned long)a.tex.width, (unsigned long)a.tex.height, (unsigned long)a.tex.sampleCount,
                 (unsigned long)a.tex.pixelFormat, (unsigned long)a.tex.usage,
                 a.load == GnmLoad::Load ? "load" : a.load == GnmLoad::Clear ? "clear" : "any",
                 a.tex.storageMode == MTLStorageModeShared ? " shared" : "");
        line += b;
    };
    for (int i = 0; i < 8; ++i) add(pd.color[i], "color", key.color_addr[i]);
    add(pd.depth, "depth", key.depth_addr);
    static uint64_t draws0, disp0;
    const uint64_t draws = S.n_draws, disp = S.n_dispatches;
    if (log)
        fprintf(stderr, "[gnm-pass] %llu draws, %llu dispatches since; pass in seq %llu:%s\n",
                (unsigned long long)(draws - draws0), (unsigned long long)(disp - disp0),
                (unsigned long long)S.committed_seq + 1, line.c_str());
    draws0 = draws, disp0 = disp;
}

// game_draw: the pass is begun for a game draw (it may count for an occlusion query), not for a
// clear alone.
bool BeginPass(const PassKey& key, const ClearReq& clr, id<MTLTexture> const* hold, bool game_draw,
               bool allow_depth_omit = false) {
    if (g_gms.chain_open) GmCloseChain();
    const GnmEncoder open = S.be->OpenEncoder();
    if (open != GnmEncoder::None && open != GnmEncoder::Render) {
        S.be->EndEncoder();
        S.copy_writes.clear();
    }
    if (open == GnmEncoder::Render && S.pass.CanSubsume(key, allow_depth_omit) && !clr.any() &&
        !HasDeferredHleCopies()) {
        if (hold) {
            for (int i = 0; i < 9; ++i) {
                if (hold[i] && !S.pass_hold[i]) S.pass_hold[i] = hold[i];
            }
        }
        if (!g_later_keep) FlushLater(); // the expanded draws before this one
        return true;
    }
    if (open == GnmEncoder::Render) {
        if (clr.any()) {
            g_pass_splits.clr_any++;
        } else if (key.has_hazard) {
            g_pass_splits.hazard++;
        } else if (key.depth != S.pass.depth || key.depth_slice != S.pass.depth_slice) {
            g_pass_splits.depth_diff++;
        } else if (key.sample_locs != S.pass.sample_locs || (!key.depth && !S.pass.depth && (key.width != S.pass.width || key.height != S.pass.height))) {
            g_pass_splits.dim_diff++;
        } else {
            bool is_subset = true;
            bool is_diff = false;
            for (int i = 0; i < 8; ++i) {
                if (key.color[i] != S.pass.color[i] || key.color_slice[i] != S.pass.color_slice[i]) {
                    if (key.color[i] != nil && S.pass.color[i] != nil) is_diff = true;
                    if (key.color[i] != nil && S.pass.color[i] == nil) is_subset = false;
                }
            }
            if (is_diff || !is_subset) g_pass_splits.color_diff++;
            else g_pass_splits.color_subset++;
        }
        S.be->EndEncoder();
        ResolveEqaaPass();
        S.pass = PassKey{};
        for (auto& t : S.pass_hold) t = nil;
        FlushDeferredHleCopies();
        if (S.be->OpenEncoder() != GnmEncoder::None) S.be->EndEncoder();
    }
    // EQAA stand-ins start with the contents of their targets (unless cleared by this pass)
    for (int i = 0; i < 9; ++i) {
        id<MTLTexture> t = i < 8 ? key.color[i] : key.depth;
        if (!t) continue;
        auto it = S.eqaa_orig.find((__bridge void*)t);
        if (it == S.eqaa_orig.end()) continue;
        const bool cleared = i < 8 ? clr.color[i] : clr.depth;
        if (!cleared) EqaaCopy(it->second, t, 0);
        S.eqaa_open.emplace_back(t, it->second);
        S.eqaa_sample_order = key.sample_order;
    }
    for (id<MTLTexture> t : key.color) {
        if (!t || t.sampleCount < 2 || S.eqaa_orig.count((__bridge void*)t)) continue;
        if (!key.sample_order && !S.color_sample_order.count((__bridge void*)t)) continue;
        State::OrderedColor& o = S.color_sample_order[(__bridge void*)t];
        o.order = key.sample_order;
        o.version++;
    }
    if (key.depth && key.depth.sampleCount > 1 && !S.eqaa_orig.count((__bridge void*)key.depth)) {
        if (key.sample_order) S.depth_sample_order[(__bridge void*)key.depth] = key.sample_order;
        else S.depth_sample_order.erase((__bridge void*)key.depth);
    }
    EnsureCmd();
    GnmPassDesc pd;
    bool any = false;
    for (int i = 0; i < 8; ++i) {
        if (!key.color[i]) continue;
        any = true;
        pd.color[i].tex = key.color[i];
        pd.color[i].slice = key.color_slice[i];
        pd.color[i].load = clr.color[i] ? GnmLoad::Clear : GnmLoad::Load;
        if (clr.color[i]) pd.clear_color[i] = clr.color_value[i];
    }
    if (key.depth) {
        any = true;
        pd.depth.tex = key.depth;
        pd.depth.slice = key.depth_slice;
        pd.depth.load = clr.depth ? GnmLoad::Clear : GnmLoad::Load;
        pd.clear_depth = std::min(1.0, std::max(0.0, clr.depth_value));
        if (HasStencil(key.depth.pixelFormat)) {
            pd.stencil.tex = key.depth;
            pd.stencil.slice = key.depth_slice;
            pd.stencil.load = clr.stencil ? GnmLoad::Clear : GnmLoad::Load;
            pd.clear_stencil = clr.stencil_value;
        }
    }
    // A layered pass reaches the layers every attachment has beyond its first slice. A clear on load
    // then covers all of them.
    // shortcut: a CMASK clear of only some slices of the array would clear the others too
    if (key.layered) {
        NSUInteger layers = NSUIntegerMax;
        for (int i = 0; i < 8; ++i)
            if (key.color[i]) layers = std::min(layers, key.color[i].arrayLength - key.color_slice[i]);
        if (key.depth) layers = std::min(layers, key.depth.arrayLength - key.depth_slice);
        if (any && layers > 1) pd.array_length = (uint32_t)layers;
    }
    if (!any) {
        pd.width = std::max(1u, key.width);
        pd.height = std::max(1u, key.height);
        pd.default_samples = 1;
    }
    // Programmable sample locations (PA_SC_AA_SAMPLE_LOCS): e.g. PS4 Pro checkerboard rendering
    // places the two samples of a 2x target side by side, which later passes rely on.
    if (key.sample_locs && S.dev.programmableSamplePositionsSupported) {
        id<MTLTexture> t = key.depth;
        for (int i = 0; !t && i < 8; ++i) t = key.color[i];
        const NSUInteger n = t ? t.sampleCount : 1;
        if (n > 1 && n <= 4) {
            for (NSUInteger i = 0; i < n; ++i) {
                const uint32_t b = (key.sample_locs >> (8 * i)) & 0xFF;
                const int sx = (int)((b & 0xF) ^ 8) - 8, sy = (int)(((b >> 4) & 0xF) ^ 8) - 8;
                pd.sample_positions[i] =
                    MTLSamplePositionMake(std::min(15, 8 + sx) / 16.0f, std::min(15, 8 + sy) / 16.0f);
            }
            pd.num_sample_positions = (uint32_t)n;
        }
    }
    static const bool labels = getenv("PS4_GNM_LABELS") != nullptr;
    NSString* label = nil; // pd.label is unretained: this keeps it alive through BeginRender
    if (labels) {
        // profiling aid: name passes after their targets (shown by Metal System Trace)
        id<MTLTexture> t0 = key.color[0] ? key.color[0] : key.depth;
        int ncol = 0;
        for (int i = 0; i < 8; ++i) ncol += key.color[i] != nil;
        label = [NSString stringWithFormat:@"pass 0x%llx: %d color%s %lux%lu fmt %lu depth %s%s",
                                           (unsigned long long)(key.color[0] ? key.color_addr[0] : key.depth_addr), ncol, ncol == 1 ? "" : "s",
                                           (unsigned long)(t0 ? t0.width : key.width),
                                           (unsigned long)(t0 ? t0.height : key.height),
                                           (unsigned long)(key.color[0] ? key.color[0].pixelFormat : 0),
                                           key.depth ? (clr.depth ? "clear" : "load") : "none",
                                           t0 && t0.sampleCount > 1 ? " msaa" : ""];
    } else if (EncoderStatusEnabled()) {
        label = WorkLabel("render");
    }
    pd.label = label;
    // (not for the stand-ins of EQAA targets, which are copied back when the pass ends)
    pd.tracks_writes = g_gpu_opt.On(kGpuOptReadOnly) && S.eqaa_open.empty();
    pd.visibility = OcclPassBuffer(game_draw); // held by the occlusion state while the pass is open
    if (!S.be->BeginRender(pd)) return false;
    OcclPassBegun();
    g_rstate.Reset(S.be->EncoderSerial());
    S.n_passes++;
    S.passes_total++;
    if (key.depth && !clr.depth) S.n_depth_loads++;
    CensusPass(pd, key);
    uint32_t cleared = 0;
    for (uint32_t i = 0; i < 8; ++i)
        if (clr.color[i]) cleared |= 1u << i;
    if (clr.depth) cleared |= PassUse::kDepth;
    if (clr.stencil) cleared |= PassUse::kStencil;
    // without tracks_writes everything is stored, so nothing may be sampled meanwhile
    S.pass_use.Begin(pd.tracks_writes ? cleared : PassUse::kAll);
    S.pass = key;
    for (int i = 0; i < 9; ++i) S.pass_hold[i] = hold ? hold[i] : nil;
    return true;
}

void ComputeEncoder() {
    if (S.async.in_scope) {
        // AsyncCompute: its own command buffer and compute encoder; Main's encoders stay as they are
        EnsureAsyncCmd();
        if (S.be->OpenEncoder() != GnmEncoder::Compute) {
            if (S.be->OpenEncoder() != GnmEncoder::None) S.be->EndEncoder();
            static const bool serial = getenv("PS4_GNM_SERIAL_COMPUTE") != nullptr;
            S.be->BeginCompute(serial);
            if (EncoderStatusEnabled()) S.be->SetEncoderLabel(WorkLabel("async compute"));
            g_cstate.Reset(S.be->EncoderSerial());
            S.n_cencs++;
            S.cencs_total++;
        }
        return;
    }
    if (g_gms.chain_open && !g_gms.chain_member) GmCloseChain();
    if (S.be->OpenEncoder() == GnmEncoder::Render) {
        S.be->EndEncoder();
        ResolveEqaaPass(); // EQAA stand-ins write sample 0 back before compute reads the targets
        S.pass = PassKey{};
        for (auto& t : S.pass_hold) t = nil;
    } else if (S.be->OpenEncoder() != GnmEncoder::None && S.be->OpenEncoder() != GnmEncoder::Compute) {
        S.be->EndEncoder();
        S.copy_writes.clear();
    }
    EnsureCmd();
    if (S.be->OpenEncoder() != GnmEncoder::Compute) {
        static const bool serial = getenv("PS4_GNM_SERIAL_COMPUTE") != nullptr;
        S.be->BeginCompute(serial);
        if (EncoderStatusEnabled()) S.be->SetEncoderLabel(WorkLabel("compute"));
        g_cstate.Reset(S.be->EncoderSerial());
        S.n_cencs++;
        S.cencs_total++;
    }
}


using ps4gnm_clear::ClearColorFor; // raw clear words -> MTLClearColor (ps4_gnm_clear_color.h)

void RegisterMeta(uint64_t addr) {
    if (addr) S.meta.emplace(addr, MetaState{});
}

// shortcut: a DCC memory later reused by another surface keeps naming this target until one with
// DCC is drawn there
void RegisterDcc(const ColorTarget& c) {
    if (c.dcc && c.dcc_address) S.dcc[c.dcc_address] = c;
}

uint64_t CmaskSliceBytesOf(const ColorTarget& c) {
    const uint32_t tile_max = c.regs[8] & 0x3fffu; // CB_COLOR_CMASK_SLICE.TILE_MAX
    return tile_max ? (uint64_t)(tile_max + 1u) * 128ull : 0;
}

// A draw renders into fast-clear color target c: on the console the CB marks the CMASK tiles it
// touches as not cleared. Remembered for MaterializeDrawnCmask (only the first slice).
void MarkCmaskDrawn(const ColorTarget& c) {
    if (!c.fast_clear || !c.cmask_address || c.base_slice != 0) return;
    const uint64_t bytes = CmaskSliceBytesOf(c);
    if (!bytes || bytes > (4ull << 20)) return;
    uint64_t& n = S.cmask_drawn[c.cmask_address];
    if (bytes > n) n = bytes;
}

// seq (optional): the command buffer the clear belongs to. slice / slice_bytes: the draw's
// slice of an array whose metadata holds slice_bytes per slice (0: not known, one slice).
// The clear covers cleared_bytes / slice_bytes slices from the base. That count does not depend on
// the Metal texture's current array length (which grows only as later slices are drawn) nor on
// the draw's DB_DEPTH_VIEW (a slice-0 view says nothing about slices 1..n): the slice-0 draw of a
// frame whose array has not grown yet must leave the clear pending for slices 1..n. Each covered
// slice takes the clear once; it stays pending until all of them have (as the HTILE of a slice
// no draw touched stays cleared on the GPU). The slice size of a depth surface is decoded from its
// tile mode (base and Neo alternate tiling); when it is 0 the metadata layout is unknown and the
// clear covers the first slice only.
bool IsMetaClearedPending(uint64_t addr, uint32_t slice = 0, uint64_t slice_bytes = 0) {
    auto it = S.meta.find(addr);
    if (it == S.meta.end() || !it->second.cleared) return false;
    const MetaState& m = it->second;
    uint64_t covered = 1;
    if (slice_bytes)
        covered = std::max<uint64_t>(1, std::min<uint64_t>(64, m.cleared_bytes == kAllMeta ? 64 : m.cleared_bytes / slice_bytes));
    else if (m.cleared_bytes == kAllMeta)
        covered = 64;
    return slice < covered && !(m.taken_slices >> slice & 1);
}

bool TakeMetaCleared(uint64_t addr, uint64_t* seq = nullptr, uint32_t slice = 0, uint64_t slice_bytes = 0) {
    auto it = S.meta.find(addr);
    if (it == S.meta.end() || !it->second.cleared) return false;
    MetaState& m = it->second;
    uint64_t covered = 1;
    if (slice_bytes)
        covered = std::max<uint64_t>(1, std::min<uint64_t>(64, m.cleared_bytes == kAllMeta ? 64 : m.cleared_bytes / slice_bytes));
    else if (m.cleared_bytes == kAllMeta)
        covered = 64;
    if (slice_bytes && m.cleared_bytes != kAllMeta && m.cleared_bytes % slice_bytes) {
        // A metadata clear covers whole slices; a remainder means the lay-out this run decodes is
        // not the one the guest cleared (logged once, the count above is then a lower bound).
        static std::atomic<bool> logged{false};
        if (!logged.exchange(true))
            RLog("meta-clear-size",
                 "metadata clear of 0x%llx wrote %llu bytes, not a multiple of the %llu-byte slice size: the "
                 "covered slice count is a lower bound",
                 (unsigned long long)addr, (unsigned long long)m.cleared_bytes, (unsigned long long)slice_bytes);
    }
    if (slice >= covered || (m.taken_slices >> slice & 1)) return false;
    m.taken_slices |= 1ull << slice;
    if ((uint64_t)__builtin_popcountll(m.taken_slices) >= covered) m.cleared = false;
    if (cap::g_pass) { // replay re-arms the fast clear for this slice
        cap::g_pass->meta_cleared.push_back(addr);
        cap::g_pass->meta_cleared_slices.push_back(slice);
    }
    if (seq) *seq = it->second.cleared_seq;
    return true;
}

// The fast clears a draw took (TakeMetaCleared) before its render pass began: a draw skipped
// before BeginPass encoded them (a pipeline that failed, an empty scissor, a table hazard, ...)
// gives them back, so the slice's next draw still clears. Once the pass began they are in its
// load actions (a later BindStage failure skips only the draw, not the clear): Keep().
struct MetaTakeUndo {
    struct Taken {
        uint64_t addr, seq;
        uint32_t slice;
    };
    Taken taken[9];
    int n = 0;
    void Add(uint64_t addr, uint32_t slice, uint64_t seq) {
        if (n < 9) taken[n++] = {addr, seq, slice};
    }
    void Keep() { n = 0; }
    ~MetaTakeUndo() {
        for (int i = 0; i < n; ++i) {
            auto it = S.meta.find(taken[i].addr);
            // not when another clear re-armed it since (ArmMetaClear: a new seq)
            if (it == S.meta.end() || it->second.cleared_seq != taken[i].seq) continue;
            it->second.taken_slices &= ~(1ull << taken[i].slice);
            it->second.cleared = true;
        }
    }
    MetaTakeUndo() = default;
    MetaTakeUndo(const MetaTakeUndo&) = delete;
    MetaTakeUndo& operator=(const MetaTakeUndo&) = delete;
};

// HTILE bytes per slice of a depth target (0: metadata layout not known, a clear then covers the
// first slice only; logged once)
uint64_t HtileSliceBytesOf(const DepthTarget& db) {
    static const bool neo = sceKernelIsNeoMode() != 0;
    const uint64_t b = DepthHtileSliceBytes(db, neo);
    static std::atomic<bool> logged{false};
    if (!b && !logged.exchange(true))
        RLog("htile-size",
             "HTILE slice size not known (tile mode %u): a metadata clear of a depth array covers its first "
             "slice only", (uint32_t)db.tile_mode);
    return b;
}

// =====================================================================================
// Pipelines
// =====================================================================================
struct VertexAttr {
    uint32_t format, offset, buffer, stride, step_fn, step_rate;
};

// Puts the shader libraries of a pipeline that was just built into the library store, unless
// they are there already (any thread).
void StoreLibraries(const ps4gnm_lib_store::Key* vs, const ps4gnm_lib_store::Key* ps, MTLRenderPipelineDescriptor* d) {
    if (!ps4gnm_lib_store::Enabled()) return;
    if (vs && ps4gnm_lib_store::Has(*vs)) vs = nullptr;
    if (ps && ps4gnm_lib_store::Has(*ps)) ps = nullptr;
    if (vs || ps) ps4gnm_lib_store::StoreRender(vs, ps, d);
}

// Appends a pipeline hash to the list of pipelines built so far (any thread).
void RememberPipeline(uint64_t stable) {
    static std::mutex& mu = *new std::mutex;
    std::lock_guard<std::mutex> lk(mu);
    if (S.pso_list_path.empty()) return;
    if (FILE* f = fopen(S.pso_list_path.c_str(), "ab")) {
        fwrite(&stable, sizeof(stable), 1, f);
        fclose(f);
    }
}

// Appends the state of a pipeline that was built to <msl cache>/pipelines.rec, once per state
// (ps4_gnm_pipeline_state.h): the list gnm-prepare builds pipelines from before play. Any thread.
void RecordPipelineState(const void* key, size_t n) {
    static std::mutex& mu = *new std::mutex;
    std::lock_guard<std::mutex> lk(mu);
    if (S.msl_cache_dir.empty()) return;
    const std::string path = S.msl_cache_dir + "/pipelines.rec";
    static std::unordered_set<uint64_t>& seen = *new std::unordered_set<uint64_t>; // of earlier sessions too
    static bool read = false;
    if (!read) {
        read = true;
        std::vector<uint8_t> b;
        ps4gnm_prepare::ReadFile(path, &b);
        for (const std::string& r : ps4gnm_pipeline_state::Records(b.data(), b.size()))
            seen.insert(ps4gnm_pipeline_state::StableHash(r.data(), r.size()));
    }
    if (!seen.insert(ps4gnm_pipeline_state::StableHash(key, n)).second) return;
    if (FILE* f = fopen(path.c_str(), "ab")) {
        // one write: a process that is killed here leaves no half record in front of later ones
        std::string r(4 + n, 0);
        const uint32_t k = (uint32_t)n;
        memcpy(&r[0], &k, 4);
        memcpy(&r[4], key, n);
        fwrite(r.data(), 1, r.size(), f);
        fclose(f);
    }
}

// What sets a pipeline that had to be built apart from the recorded ones with its shaders, or with its
// vertex shader.
std::string NearestPipeline(const std::string& key) {
    namespace st = ps4gnm_pipeline_state;
    st::State want, s;
    if (!st::Parse(key.data(), key.size(), &want)) return "not a pipeline key";
    static std::vector<st::State>& known = *new std::vector<st::State>; // of earlier sessions
    static bool read = false;
    if (!read) {
        read = true;
        std::vector<uint8_t> b;
        ps4gnm_prepare::ReadFile(S.msl_cache_dir + "/pipelines.rec", &b);
        for (const std::string& r : st::Records(b.data(), b.size()))
            if (st::Parse(r.data(), r.size(), &s)) known.push_back(s);
    }
    std::string best;
    size_t best_n = SIZE_MAX, with_vs = 0;
    for (const st::State& o : known) {
        if (o.vs != want.vs) continue;
        ++with_vs;
        if (o.ps != want.ps) continue;
        std::string d;
        size_t n = 0;
        const auto diff = [&](const std::string& name, bool differs) {
            if (!differs) return;
            d += (n++ ? ", " : "") + name;
        };
        for (int i = 0; i < 8; ++i) {
            const std::string c = "color" + std::to_string(i);
            diff(c + ".format", o.colors[i].format != want.colors[i].format);
            diff(c + ".write_mask", o.colors[i].write_mask != want.colors[i].write_mask);
            diff(c + ".blend", memcmp(o.colors[i].blend, want.colors[i].blend, sizeof(want.colors[i].blend)) != 0);
        }
        diff("depth_format", o.depth_format != want.depth_format);
        diff("samples", o.samples != want.samples);
        diff("alpha_to_coverage", o.alpha_to_coverage != want.alpha_to_coverage);
        diff("rasterizer_discard", o.discard != want.discard);
        diff("vertex layout", o.attributes.size() != want.attributes.size() ||
                                  (!want.attributes.empty() && memcmp(o.attributes.data(), want.attributes.data(),
                                                                      want.attributes.size() * sizeof(want.attributes[0])) != 0));
        if (n < best_n) {
            best_n = n;
            best = d;
        }
    }
    if (best_n != SIZE_MAX) return best.empty() ? "recorded, not prepared" : "nearest recorded one differs in " + best;
    return with_vs ? "new pixel shader for a known vertex shader" : "new vertex shader";
}

// True if the last GetGfxPipeline call returned nil because the pipeline builds in the
// background (a nil for a pipeline whose build failed is a lost draw). Encoder thread.
bool g_gfx_pipe_building = false;
bool PipelineCompiling() { return g_gfx_pipe_building; }

id<MTLRenderPipelineState> GetGfxPipeline(const Shader* vs, const Shader* ps, const RenderState& rs,
                                          const uint32_t color_fmt[8], const uint32_t write_mask[8],
                                          uint32_t depth_fmt, uint32_t samples,
                                          const std::vector<VertexAttr>& attrs,
                                          const std::vector<uint32_t>& attr_locs, bool alpha_to_cov) {
    // only the encoder looks pipelines up (S.gfx_pipes is not locked either)
    g_gfx_pipe_building = false;
    static std::string& key = *new std::string; // reused: no allocation per draw
    // sized up front and filled with fixed-size copies (one append call per field cost more)
    size_t key_size = 8 + 8 + 4 * 4 + attrs.size() * (sizeof(VertexAttr) + 4);
    for (int i = 0; i < 8; ++i) key_size += color_fmt[i] ? 4 + 4 + 7 * 4 : 4;
    key.resize(key_size);
    char* key_at = &key[0];
    auto put = [&](const void* p, size_t n) {
        memcpy(key_at, p, n);
        key_at += n;
    };
    put(&vs->uid, 8);
    uint64_t psu = ps ? ps->uid : 0;
    put(&psu, 8);
    for (int i = 0; i < 8; ++i) {
        put(&color_fmt[i], 4);
        if (!color_fmt[i]) continue;
        put(&write_mask[i], 4);
        const BlendState& b = rs.blend[i];
        uint32_t bl[7] = {b.enable, b.src_rgb, b.dst_rgb, b.op_rgb, b.src_alpha, b.dst_alpha, b.op_alpha};
        put(bl, sizeof(bl));
    }
    put(&depth_fmt, 4);
    put(&samples, 4);
    uint32_t a2c = alpha_to_cov, rd = rs.raster.rasterizer_discard;
    put(&a2c, 4);
    put(&rd, 4);
    for (size_t i = 0; i < attrs.size(); ++i) {
        put(&attrs[i], sizeof(VertexAttr));
        put(&attr_locs[i], 4);
    }
    // consecutive draws mostly use the same pipeline
    static std::string& last_key = *new std::string;
    static __strong id<MTLRenderPipelineState>& last_pso = *new __strong id<MTLRenderPipelineState>(nil);
    if (last_pso && key == last_key) return last_pso;
    auto it = S.gfx_pipes.find(key);
    if (it != S.gfx_pipes.end()) {
        if (it->second) {
            last_key = key;
            last_pso = it->second;
        }
        return it->second;
    }
    // One that builds in the background: the draw waits for a little while (PsoWait), then it is skipped
    // until the pipeline is there.
    const auto building = [&]() -> id<MTLRenderPipelineState> {
        if (auto w = g_pso_sems.find(key); w != g_pso_sems.end()) {
            dispatch_semaphore_t done = w->second;
            if (g_pso_wait.For(done)) {
                DrainAsyncPsos(); // (the completion handler queued the result before it signalled)
                if (auto p = S.gfx_pipes.find(key); p != S.gfx_pipes.end()) return p->second;
            }
        }
        g_gfx_pipe_building = true;
        return nil;
    };
    if (S.psos_pending.count(key)) return building();
    // the same key with the shaders' MSL hashes instead of their session ids
    std::string stable_key = key;
    memcpy(&stable_key[0], &vs->msl_hash, 8);
    const uint64_t ps_mh = ps ? ps->msl_hash : 0;
    memcpy(&stable_key[8], &ps_mh, 8);
    const uint64_t stable = Fnv(stable_key.data(), stable_key.size());
    const bool known = S.known_psos.count(stable) != 0, archived = ps4gnm_pso_archive::Contains(stable),
               closed = ps4gnm_pso_archive::InClosedFile(stable);
    static const bool trust_list = [] {
        const char* e = getenv("PS4_GNM_PSO_TRUST_LIST");
        return e && e[0] == '1';
    }();
    const bool build_now = ps4gnm_pso_archive::BuiltInFrame(S.async_compile && depth_fmt, // without depth: GetDrawShader
                                                            ps4gnm_pso_archive::Enabled(), archived, known, closed, trust_list);

    MTLRenderPipelineDescriptor* d = [MTLRenderPipelineDescriptor new];
    d.vertexFunction = PipelineFn(vs);
    d.fragmentFunction = ps ? PipelineFn(ps) : nil;
    // the shaders' MSL hashes, for profilers and GPU captures (as the compute pipelines' label)
    d.label = [NSString stringWithFormat:@"vs %016llx ps %016llx", (unsigned long long)vs->msl_hash,
                                         (unsigned long long)ps_mh];
    for (int i = 0; i < 8; ++i) {
        if (!color_fmt[i]) continue;
        MTLRenderPipelineColorAttachmentDescriptor* ca = d.colorAttachments[i];
        BlendState b = rs.blend[i];
        if (b.unsupported) b.enable = false;
        ApplyBlend(b, color_fmt[i], ca);
        ca.writeMask = (MTLColorWriteMask)write_mask[i];
        // integer formats cannot blend
        if (ca.pixelFormat == MTLPixelFormatR32Uint || ca.pixelFormat == MTLPixelFormatR32Sint ||
            ca.pixelFormat == MTLPixelFormatRG32Uint || ca.pixelFormat == MTLPixelFormatRGBA32Uint ||
            ca.pixelFormat == MTLPixelFormatR16Uint || ca.pixelFormat == MTLPixelFormatRGBA16Uint ||
            ca.pixelFormat == MTLPixelFormatR8Uint || ca.pixelFormat == MTLPixelFormatRGBA8Uint ||
            ca.pixelFormat == MTLPixelFormatRG16Uint || ca.pixelFormat == MTLPixelFormatRG8Uint)
            ca.blendingEnabled = NO;
    }
    if (depth_fmt) {
        d.depthAttachmentPixelFormat = (MTLPixelFormat)depth_fmt;
        if (HasStencil((MTLPixelFormat)depth_fmt)) d.stencilAttachmentPixelFormat = (MTLPixelFormat)depth_fmt;
    }
    d.rasterSampleCount = samples;
    d.alphaToCoverageEnabled = alpha_to_cov;
    d.rasterizationEnabled = !rs.raster.rasterizer_discard;
    if (!attrs.empty()) {
        MTLVertexDescriptor* vd = [MTLVertexDescriptor vertexDescriptor];
        for (size_t i = 0; i < attrs.size(); ++i) {
            const VertexAttr& a = attrs[i];
            const uint32_t loc = attr_locs[i];
            vd.attributes[loc].format = (MTLVertexFormat)a.format;
            vd.attributes[loc].offset = a.offset;
            vd.attributes[loc].bufferIndex = a.buffer;
            ps4gnm_vertex::SetLayout(vd.layouts[a.buffer], a.stride, (MTLVertexStepFunction)a.step_fn, a.step_rate);
        }
        d.vertexDescriptor = vd;
    }
    ps4gnm_pso_archive::Attach(d);
    const ps4gnm_guest::Pipeline guest = GuestPipeline('r', vs, ps, stable_key.data() + 16, stable_key.size() - 16);
    NoteGuestPipeline(guest);
    const ps4gnm_guest::Id guest_id = guest.id;
    if (!archived && !closed) {
        g_compile.live_render++;
        ReportLive("render pipeline", stable, NearestPipeline(stable_key));
    }
    if (!build_now) {
        // Build a new pipeline in the background; the draw is skipped until it is ready.
        if (S.psos_pending.insert(key).second) {
            const std::string k = key, sk = stable_key;
            const ps4gnm_lib_store::Key vk = vs->lib_key, pk = ps ? ps->lib_key : ps4gnm_lib_store::Key{};
            const bool vstore = vs->lib_stage != 0, pstore = ps && ps->lib_stage != 0;
            const Shader* rvs = UsesStoredFn(vs) ? vs : nullptr;
            const Shader* rps = UsesStoredFn(ps) ? ps : nullptr;
            ps4gnm_compile::Begin();
            dispatch_semaphore_t sem = dispatch_semaphore_create(0);
            g_pso_sems[key] = sem;
            void (^built)(id<MTLRenderPipelineState>, NSError*) = ^(id<MTLRenderPipelineState> ps_, NSError* err) {
                ps4gnm_compile::End();
                if (ps_) {
                    if (!known) RememberPipeline(stable);
                    RecordPipelineState(sk.data(), sk.size());
                    g_guest.SetFailed(guest_id, false);
                    ps4gnm_pso_archive::Add(stable, d);
                    StoreLibraries(vstore ? &vk : nullptr, pstore ? &pk : nullptr, d);
                }
                std::lock_guard<std::mutex> lk(S.async_mu);
                S.async_psos_done.push_back(
                    {k, ps_, ps_ ? nil : err.localizedDescription, ps_ ? nullptr : rvs, ps_ ? nullptr : rps});
                S.async_psos_ready.fetch_add(1, std::memory_order_release);
                dispatch_semaphore_signal(sem);
            };
            if (ps4gnm_pso_archive::InClosedFile(stable)) ps4gnm_pso_archive::BuildClosed(stable, d, built);
            else [S.dev newRenderPipelineStateWithDescriptor:d completionHandler:built];
            g_hitch.psos++;
            g_compile.pso_async++;
        }
        return building();
    }
    NSError* e = nil;
    ps4gnm_compile::Scope in_frame;
    const double pso_t0 = CFAbsoluteTimeGetCurrent();
    id<MTLRenderPipelineState> p = [S.dev newRenderPipelineStateWithDescriptor:d error:&e];
    if (!p) {
        // built with a stored function: compile the MSL of the stored shader(s) and retry once
        if (ReplaceStoredFns(vs, ps)) {
            d.vertexFunction = PipelineFn(vs);
            d.fragmentFunction = ps ? PipelineFn(ps) : nil;
            e = nil;
            p = [S.dev newRenderPipelineStateWithDescriptor:d error:&e];
        }
    }
    const double pso_ms = (CFAbsoluteTimeGetCurrent() - pso_t0) * 1000.0;
    g_hitch.pso_ms += pso_ms;
    g_hitch.psos++;
    g_compile.pso_sync.Add(pso_ms);
    if (pso_ms > 20.0) // why it was built in the frame, and whether the archive should have served it
        fprintf(stderr, "[gnm-draw] slow render pipeline: %.1f ms, vs %016llx ps %016llx; built before %d, in the archive %d, "
                        "depth target %d, vs from the store %d, ps from the store %d\n",
                pso_ms, (unsigned long long)vs->msl_hash, (unsigned long long)ps_mh, (int)known,
                (int)ps4gnm_pso_archive::Contains(stable), (int)(depth_fmt != 0), (int)vs->from_store,
                (int)(ps && ps->from_store));
    if (p && !known) RememberPipeline(stable);
    if (p) {
        RecordPipelineState(stable_key.data(), stable_key.size());
        g_guest.SetFailed(guest_id, false);
    }
    // known pipelines missing from the archive are added once (the next session loads them fast)
    if (p && !ps4gnm_pso_archive::Contains(stable)) ps4gnm_pso_archive::Add(stable, d);
    if (p) StoreLibraries(vs->lib_stage ? &vs->lib_key : nullptr, ps && ps->lib_stage ? &ps->lib_key : nullptr, d);
    if (!p) {
        RLog("pso-fail", "render pipeline (VS 0x%llx PS 0x%llx) failed: %s",
             (unsigned long long)vs->code_addr, (unsigned long long)(ps ? ps->code_addr : 0),
             e.localizedDescription.UTF8String);
    }
    S.gfx_pipes[key] = p;
    return p;
}

void RefreshShaderBindings(Shader* s) {
    if (!s || !s->sh) return;
    gcn_shader_get_info(s->sh, &s->info);
    s->bufs.resize(s->info.num_buffers);
    for (uint32_t i = 0; i < s->info.num_buffers; ++i) gcn_shader_get_buffer(s->sh, i, &s->bufs[i]);
    s->imgs.resize(s->info.num_images);
    for (uint32_t i = 0; i < s->info.num_images; ++i) gcn_shader_get_image(s->sh, i, &s->imgs[i]);
    s->samps.resize(s->info.num_samplers);
    for (uint32_t i = 0; i < s->info.num_samplers; ++i) gcn_shader_get_sampler(s->sh, i, &s->samps[i]);
    s->tables.resize(s->info.num_image_tables);
    for (uint32_t i = 0; i < s->info.num_image_tables; ++i) gcn_shader_get_image_table(s->sh, i, &s->tables[i]);
    s->attrs.resize(s->info.num_vertex_attribs);
    for (uint32_t i = 0; i < s->info.num_vertex_attribs; ++i)
        gcn_shader_get_vertex_attrib(s->sh, i, &s->attrs[i]);
}

id<MTLFunction> CompileStageFn(const char* raw_msl, bool invariant_pos, const char* entry_name,
                               const char* tag, uint64_t code_addr) {
    if (!raw_msl || !raw_msl[0]) return nil;
    const std::string msl_str = FinalMslStr(raw_msl, invariant_pos);
    const uint64_t mh = Fnv(msl_str.data(), msl_str.size());
    id<MTLLibrary> lib = nil;
    if (auto it = S.libs.find(mh); it != S.libs.end()) {
        lib = it->second;
    } else {
        StoreMslInDiskCache(mh, msl_str.c_str());
        NSError* e = nil;
        ps4gnm_compile::Scope in_frame;
        const double t0 = CFAbsoluteTimeGetCurrent();
        lib = [S.dev newLibraryWithSource:[NSString stringWithUTF8String:msl_str.c_str()]
                                  options:CompileOptions()
                                    error:&e];
        g_hitch.mtl_ms += (CFAbsoluteTimeGetCurrent() - t0) * 1000.0;
        g_compile.lib_sync.Add((CFAbsoluteTimeGetCurrent() - t0) * 1000.0);
        if (!lib) {
            RLog("msl-fail", "Metal rejected %s MSL of shader 0x%llx: %s", tag,
                 (unsigned long long)code_addr, e ? e.localizedDescription.UTF8String : "unknown");
            return nil;
        }
        S.libs[mh] = lib;
    }
    id<MTLFunction> fn = NewSpecializedFunction(lib, [NSString stringWithUTF8String:entry_name]);
    return fn;
}

struct TessShaderCacheEntry {
    id<MTLFunction> ls_fn = nil;
    id<MTLFunction> ls_u16_fn = nil;
    id<MTLFunction> ls_u32_fn = nil;
    id<MTLFunction> hs_fn = nil;
    id<MTLFunction> ds_fn = nil;      // post-tessellation vertex function (kGnmCapPatchDraws)
    id<MTLFunction> ds_pull_fn = nil; // the same as a plain vertex function (compute tessellation)
    uint32_t ls_stride = 0;
    uint32_t hs_cp_stride = 0;
    uint32_t hs_patch_stride = 0;
    uint32_t output_control_points = 0;
    uint32_t domain = 0;
    uint32_t spacing = 0;
    bool winding_cw = false;
    bool point_mode = false;
    uint32_t patch_first = 0;
    uint32_t patch_end = 0;
    uint32_t hs_local_size[3] = {1, 1, 1};
    bool valid = false;
};

struct TessPipelineState {
    id<MTLComputePipelineState> ls_pso = nil;
    id<MTLComputePipelineState> hs_pso = nil;
    id<MTLRenderPipelineState> ds_ps_pso = nil;
    uint32_t ls_stride = 0;
    uint32_t hs_cp_stride = 0;
    uint32_t hs_patch_stride = 0;
    uint32_t output_control_points = 0;
    uint32_t domain = 0;
    uint32_t hs_local_size[3] = {1, 1, 1};
    // Compute tessellation (no kGnmCapPatchDraws): ds_ps_pso draws the tessellator's indices with
    // the pull variant of the DS (ps4_gnm_tessellator.h).
    bool compute_tess = false;
    ps4gnm_tess::Params tess{};  // domain, partitioning, output; the rest is set per draw
    MTLPrimitiveType tess_prim = MTLPrimitiveTypeTriangle;
    // What this pipeline's draws needed at most (written by the GPU, read when sizing a draw) and
    // the capacities sized from it: they only grow.
    id<MTLBuffer> tess_feedback = nil;
    mutable uint32_t tess_points = 0, tess_indices = 0;
};

static std::unordered_map<uint64_t, TessShaderCacheEntry>& s_tess_shaders =
    *new std::unordered_map<uint64_t, TessShaderCacheEntry>;
static std::unordered_map<std::string, TessPipelineState>& s_tess_pipelines =
    *new std::unordered_map<std::string, TessPipelineState>;

const TessPipelineState* GetTessPipelines(Shader* ls, Shader* hs, Shader* vs, Shader* ps,
                                          const RenderState& rs, const uint32_t color_fmt[8],
                                          const uint32_t write_mask[8], uint32_t depth_fmt,
                                          uint32_t samples, bool alpha_to_cov, uint32_t index_mode) {
    if (!ls || !hs || !vs) return nullptr;

    std::string key;
    key.reserve(256);
    auto put = [&](const void* p, size_t n) { key.append((const char*)p, n); };
    put(&ls->uid, 8);
    put(&hs->uid, 8);
    put(&vs->uid, 8);
    const uint64_t ps_id = ps ? ps->uid : 0;
    put(&ps_id, 8);
    put(&index_mode, 4);
    for (int i = 0; i < 8; ++i) {
        put(&color_fmt[i], 4);
        if (!color_fmt[i]) continue;
        put(&write_mask[i], 4);
        const BlendState& b = rs.blend[i];
        uint32_t bl[7] = {b.enable, b.src_rgb, b.dst_rgb, b.op_rgb, b.src_alpha, b.dst_alpha, b.op_alpha};
        put(bl, sizeof(bl));
    }
    put(&depth_fmt, 4);
    put(&samples, 4);
    uint32_t a2c = alpha_to_cov, rd = rs.raster.rasterizer_discard;
    put(&a2c, 4);
    put(&rd, 4);

    auto pit = s_tess_pipelines.find(key);
    if (pit != s_tess_pipelines.end()) {
        return pit->second.ds_ps_pso ? &pit->second : nullptr;
    }

    const uint64_t sh_ids[3] = {ls->uid, hs->uid, vs->uid};
    const uint64_t sh_key = Fnv(sh_ids, sizeof(sh_ids));
    auto sit = s_tess_shaders.find(sh_key);
    if (sit == s_tess_shaders.end()) {
        TessShaderCacheEntry entry{};
        GcnTessShaderSet tset{};
        if (gcn_compile_tess_shaders_msl(ls->sh, hs->sh, vs->sh, &S.msl, &tset)) {
            RefreshShaderBindings(ls);
            RefreshShaderBindings(hs);
            RefreshShaderBindings(vs);
            entry.ls_fn = CompileStageFn(tset.ls_msl, false, "main0", "Tess LS", ls->code_addr);
            entry.ls_u16_fn = CompileStageFn(tset.ls_u16_msl, false, "main0", "Tess LS u16", ls->code_addr);
            entry.ls_u32_fn = CompileStageFn(tset.ls_u32_msl, false, "main0", "Tess LS u32", ls->code_addr);
            entry.hs_fn = CompileStageFn(tset.hs_msl, false, "main0", "Tess HS", hs->code_addr);
            if (BackendHas(kGnmCapPatchDraws))
                entry.ds_fn = CompileStageFn(tset.vs_msl, true, "main0", "Tess DS", vs->code_addr);
            else
                entry.ds_pull_fn = CompileStageFn(tset.vs_pull_msl, true, "main0", "Tess DS (compute tessellation)",
                                                  vs->code_addr);
            entry.ls_stride = tset.ls_stride;
            entry.hs_cp_stride = tset.cp_stride;
            entry.hs_patch_stride = tset.patch_stride;
            entry.output_control_points = tset.output_control_points;
            entry.domain = tset.domain;
            entry.spacing = tset.spacing;
            entry.winding_cw = tset.clockwise;
            entry.point_mode = tset.point_mode;
            entry.patch_first = tset.patch_first;
            entry.patch_end = tset.patch_end;
            entry.hs_local_size[0] = std::max(1u, tset.hs_local_size[0]);
            entry.hs_local_size[1] = std::max(1u, tset.hs_local_size[1]);
            entry.hs_local_size[2] = std::max(1u, tset.hs_local_size[2]);
            entry.valid = entry.ls_fn != nil && entry.hs_fn != nil && (entry.ds_fn != nil || entry.ds_pull_fn != nil);
        } else {
            RLog("tess-fail", "gcn_compile_tess_shaders_msl failed (LS=0x%llx HS=0x%llx DS=0x%llx): %s",
                 (unsigned long long)ls->code_addr, (unsigned long long)hs->code_addr,
                 (unsigned long long)vs->code_addr, tset.error ? tset.error : "unknown");
        }
        gcn_free_tess_shaders_msl(&tset);
        sit = s_tess_shaders.emplace(sh_key, entry).first;
    }
    const TessShaderCacheEntry& tsh = sit->second;
    if (!tsh.valid) {
        s_tess_pipelines.emplace(key, TessPipelineState{});
        return nullptr;
    }

    id<MTLFunction> ls_fn = index_mode == 1 ? tsh.ls_u16_fn : index_mode == 2 ? tsh.ls_u32_fn : tsh.ls_fn;
    if (!ls_fn) {
        s_tess_pipelines.emplace(key, TessPipelineState{});
        return nullptr;
    }

    NSError* err = nil;
    ps4gnm_compile::Scope in_frame;
    MTLComputePipelineDescriptor* ls_desc = [[MTLComputePipelineDescriptor alloc] init];
    ls_desc.computeFunction = ls_fn;
    id<MTLComputePipelineState> ls_pso =
        [S.dev newComputePipelineStateWithDescriptor:ls_desc
                                             options:MTLPipelineOptionNone
                                          reflection:nil
                                               error:&err];
    if (!ls_pso) {
        RLog("pso-fail", "Tess LS compute pipeline failed: %s",
             err ? err.localizedDescription.UTF8String : "unknown");
        s_tess_pipelines.emplace(key, TessPipelineState{});
        return nullptr;
    }

    err = nil;
    id<MTLComputePipelineState> hs_pso = [S.dev newComputePipelineStateWithFunction:tsh.hs_fn error:&err];
    if (!hs_pso) {
        RLog("pso-fail", "Tess HS compute pipeline failed: %s",
             err ? err.localizedDescription.UTF8String : "unknown");
        s_tess_pipelines.emplace(key, TessPipelineState{});
        return nullptr;
    }

    MTLRenderPipelineDescriptor* d = [MTLRenderPipelineDescriptor new];
    const bool compute_tess = tsh.ds_fn == nil;
    d.vertexFunction = compute_tess ? tsh.ds_pull_fn : tsh.ds_fn;
    d.fragmentFunction = (ps && !rs.raster.rasterizer_discard) ? PipelineFn(ps) : nil;
    for (int i = 0; i < 8; ++i) {
        if (!color_fmt[i]) continue;
        MTLRenderPipelineColorAttachmentDescriptor* ca = d.colorAttachments[i];
        BlendState b = rs.blend[i];
        if (b.unsupported) b.enable = false;
        ApplyBlend(b, color_fmt[i], ca);
        ca.writeMask = (MTLColorWriteMask)write_mask[i];
        if (ca.pixelFormat == MTLPixelFormatR32Uint || ca.pixelFormat == MTLPixelFormatR32Sint ||
            ca.pixelFormat == MTLPixelFormatRG32Uint || ca.pixelFormat == MTLPixelFormatRGBA32Uint ||
            ca.pixelFormat == MTLPixelFormatR16Uint || ca.pixelFormat == MTLPixelFormatRGBA16Uint ||
            ca.pixelFormat == MTLPixelFormatR8Uint || ca.pixelFormat == MTLPixelFormatRGBA8Uint ||
            ca.pixelFormat == MTLPixelFormatRG16Uint || ca.pixelFormat == MTLPixelFormatRG8Uint)
            ca.blendingEnabled = NO;
    }
    if (depth_fmt) {
        d.depthAttachmentPixelFormat = (MTLPixelFormat)depth_fmt;
        if (HasStencil((MTLPixelFormat)depth_fmt)) d.stencilAttachmentPixelFormat = (MTLPixelFormat)depth_fmt;
    }
    d.rasterSampleCount = samples;
    d.alphaToCoverageEnabled = alpha_to_cov && !rs.raster.rasterizer_discard && ps != nullptr;
    d.rasterizationEnabled = !rs.raster.rasterizer_discard;
    if (compute_tess) {
        if (tsh.point_mode) d.inputPrimitiveTopology = MTLPrimitiveTopologyClassPoint;
    } else {
        d.maxTessellationFactor = 64;
        d.tessellationFactorScaleEnabled = NO;
        d.tessellationFactorFormat = MTLTessellationFactorFormatHalf;
        d.tessellationControlPointIndexType = MTLTessellationControlPointIndexTypeNone;
        d.tessellationFactorStepFunction = MTLTessellationFactorStepFunctionPerPatch;
        d.tessellationOutputWindingOrder = tsh.winding_cw ? MTLWindingCounterClockwise : MTLWindingClockwise;
        switch (tsh.spacing) {
            case GCN_TESS_SPACING_FRACTIONAL_ODD:
                d.tessellationPartitionMode = MTLTessellationPartitionModeFractionalOdd;
                break;
            case GCN_TESS_SPACING_FRACTIONAL_EVEN:
                d.tessellationPartitionMode = MTLTessellationPartitionModeFractionalEven;
                break;
            default:
                d.tessellationPartitionMode = MTLTessellationPartitionModeInteger;
                break;
        }
    }

    err = nil;
    id<MTLRenderPipelineState> ds_ps_pso = [S.dev newRenderPipelineStateWithDescriptor:d error:&err];
    if (!ds_ps_pso && ps && ReplaceStoredFns(nullptr, ps)) {
        d.fragmentFunction = PipelineFn(ps);
        err = nil;
        ds_ps_pso = [S.dev newRenderPipelineStateWithDescriptor:d error:&err];
    }
    if (!ds_ps_pso) {
        RLog("pso-fail", "Tess DS+PS render pipeline failed: %s",
             err ? err.localizedDescription.UTF8String : "unknown");
        s_tess_pipelines.emplace(key, TessPipelineState{});
        return nullptr;
    }

    TessPipelineState out{};
    out.ls_pso = ls_pso;
    out.hs_pso = hs_pso;
    out.ds_ps_pso = ds_ps_pso;
    out.ls_stride = tsh.ls_stride;
    out.hs_cp_stride = tsh.hs_cp_stride;
    out.hs_patch_stride = tsh.hs_patch_stride;
    out.output_control_points = tsh.output_control_points;
    out.domain = tsh.domain;
    out.hs_local_size[0] = tsh.hs_local_size[0];
    out.hs_local_size[1] = tsh.hs_local_size[1];
    out.hs_local_size[2] = tsh.hs_local_size[2];
    if (compute_tess) {
        out.compute_tess = true;
        out.tess.domain = tsh.domain == GCN_TESS_DOMAIN_QUADS ? ps4gnm_tess::kQuad : ps4gnm_tess::kTriangle;
        out.tess.partitioning = tsh.spacing == GCN_TESS_SPACING_FRACTIONAL_ODD    ? ps4gnm_tess::kFractionalOdd
                                : tsh.spacing == GCN_TESS_SPACING_FRACTIONAL_EVEN ? ps4gnm_tess::kFractionalEven
                                                                                  : ps4gnm_tess::kInteger;
        // the same triangles as the hardware path's tessellationOutputWindingOrder above: Metal's
        // MTLWindingCounterClockwise output is the reference tessellator's TRIANGLE_CW (and the reverse),
        // which tests/gnm_metal_test/tessellator.mm checks
        out.tess.output = tsh.point_mode   ? ps4gnm_tess::kPoints
                          : tsh.winding_cw ? ps4gnm_tess::kTrianglesCw
                                           : ps4gnm_tess::kTrianglesCcw;
        out.tess_prim = tsh.point_mode ? MTLPrimitiveTypePoint : MTLPrimitiveTypeTriangle;
        out.tess_feedback = [S.dev newBufferWithLength:sizeof(ps4gnm_tess::Feedback) options:MTLResourceStorageModeShared];
        if (!out.tess_feedback) {
            RLog("pso-fail", "Tess: no compute tessellation feedback buffer");
            s_tess_pipelines.emplace(key, TessPipelineState{});
            return nullptr;
        }
        memset(out.tess_feedback.contents, 0, sizeof(ps4gnm_tess::Feedback));
        S.be->MakeResident(out.tess_feedback, GnmResidencyClass::Builtin);
    }
    auto ins = s_tess_pipelines.emplace(key, out);
    return &ins.first->second;
}

// A stage of a geometry shader set, compiled once a draw needs it.
struct GsStage {
    std::string msl; // FinalMslStr
    std::shared_ptr<ps4gnm_kernels::Job> job;
    id<MTLFunction> fn = nil;
    bool failed = false;
};

struct GsShaderCacheEntry {
    GsStage es[3]; // by index mode: none, u16, u32
    GsStage gs, vs;
    uint32_t es_stride = 0;
    uint32_t record_stride = 0;
    uint32_t index_slots = 0;
    uint32_t input_primitive = 0;
    uint32_t input_vertices = 0;
    uint32_t output_primitive = 0;
    uint32_t max_vertices = 0;
    uint32_t num_varyings = 0;
    uint32_t gs_local_size[3] = {64, 1, 1};
    bool writes_layer = false;
    bool valid = false;
};

struct GsPipelineState {
    id<MTLComputePipelineState> es_pso = nil;
    id<MTLComputePipelineState> gs_pso = nil;
    id<MTLRenderPipelineState> vs_ps_pso = nil;
    uint32_t es_stride = 0;
    uint32_t record_stride = 0;
    uint32_t index_slots = 0;
    uint32_t input_primitive = 0;
    uint32_t input_vertices = 0;
    uint32_t output_primitive = 0;
    uint32_t max_vertices = 0;
    uint32_t num_varyings = 0;
    uint32_t gs_local_size[3] = {64, 1, 1};
    bool writes_layer = false;
};

static std::unordered_map<uint64_t, GsShaderCacheEntry>& s_gs_shaders =
    *new std::unordered_map<uint64_t, GsShaderCacheEntry>;
static std::unordered_map<std::string, GsPipelineState>& s_gs_pipelines =
    *new std::unordered_map<std::string, GsPipelineState>;

void StartGsStage(GsStage& g) {
    if (g.fn || g.failed || g.job || g.msl.empty() || !S.kernels) return;
    const uint64_t mh = Fnv(g.msl.data(), g.msl.size());
    StoreMslInDiskCache(mh, g.msl.c_str());
    g.job = S.kernels->Start(mh, g.msl, nullptr, ps4gnm_kernels::Compiler::kDraw);
}

// Waits for the stage's compile (compiles it here with PS4_GNM_SYNC_COMPILE / _KERNELS).
bool FinishGsStage(GsStage& g, uint64_t gs_addr) {
    if (g.fn || g.failed || g.msl.empty()) return g.fn != nil;
    id<MTLLibrary> lib = nil;
    NSError* e = nil;
    const double t0 = CFAbsoluteTimeGetCurrent();
    if (g.job) {
        g.job->Wait();
        lib = g.job->Library();
    } else {
        lib = [S.dev newLibraryWithSource:@(g.msl.c_str()) options:CompileOptions() error:&e];
        g_compile.lib_sync.Add((CFAbsoluteTimeGetCurrent() - t0) * 1000.0);
    }
    g_hitch.mtl_ms += (CFAbsoluteTimeGetCurrent() - t0) * 1000.0;
    if (lib) {
        g.fn = NewSpecializedFunction(lib, @"main0");
        if (!g.fn) g.fn = NewSpecializedFunction(lib, @"bb_gs_pass"); // the pass-through VS
    }
    if (!g.fn) {
        g.failed = true;
        RLog("msl-fail", "Metal rejected a stage of geometry shader 0x%llx: %s", (unsigned long long)gs_addr,
             g.job ? g.job->Error().c_str() : e ? e.localizedDescription.UTF8String : "no main0");
    }
    return g.fn != nil;
}

// *compiling: nullptr was returned because the shaders are still compiling in the background.
const GsPipelineState* GetGsPipelines(Shader* es, Shader* gs, Shader* ps,
                                      const RenderState& rs, const uint32_t color_fmt[8],
                                      const uint32_t write_mask[8], uint32_t depth_fmt,
                                      uint32_t samples, bool alpha_to_cov, uint32_t index_mode,
                                      bool emulate_depth_neg_one_to_one, bool* compiling) {
    if (!es || !gs) return nullptr;

    std::string key;
    key.reserve(256);
    auto put = [&](const void* p, size_t n) { key.append((const char*)p, n); };
    put(&es->uid, 8);
    put(&gs->uid, 8);
    const uint64_t ps_id = ps ? ps->uid : 0;
    put(&ps_id, 8);
    const uint32_t flags = (index_mode & 3u) | (emulate_depth_neg_one_to_one ? 4u : 0u);
    put(&flags, 4);
    for (int i = 0; i < 8; ++i) {
        put(&color_fmt[i], 4);
        if (!color_fmt[i]) continue;
        put(&write_mask[i], 4);
        const BlendState& b = rs.blend[i];
        uint32_t bl[7] = {b.enable, b.src_rgb, b.dst_rgb, b.op_rgb, b.src_alpha, b.dst_alpha, b.op_alpha};
        put(bl, sizeof(bl));
    }
    put(&depth_fmt, 4);
    put(&samples, 4);
    uint32_t a2c = alpha_to_cov, rd = rs.raster.rasterizer_discard;
    put(&a2c, 4);
    put(&rd, 4);

    auto pit = s_gs_pipelines.find(key);
    if (pit != s_gs_pipelines.end()) {
        return pit->second.vs_ps_pso ? &pit->second : nullptr;
    }

    const uint64_t sh_ids[3] = {es->uid, gs->uid, (uint64_t)(emulate_depth_neg_one_to_one ? 1 : 0)};
    const uint64_t sh_key = Fnv(sh_ids, sizeof(sh_ids));
    auto sit = s_gs_shaders.find(sh_key);
    if (sit == s_gs_shaders.end()) {
        GsShaderCacheEntry entry{};
        GcnGsShaderSet gset{};
        if (gcn_compile_gs_shaders_msl(es->sh, gs->sh, emulate_depth_neg_one_to_one, &S.msl, &gset)) {
            RefreshShaderBindings(es);
            RefreshShaderBindings(gs);
            entry.es[0].msl = FinalMslStr(gset.es_msl, false);
            entry.es[1].msl = FinalMslStr(gset.es_u16_msl, false);
            entry.es[2].msl = FinalMslStr(gset.es_u32_msl, false);
            entry.gs.msl = FinalMslStr(gset.gs_msl, false);
            entry.vs.msl = FinalMslStr(gset.vs_msl, true);
            entry.es_stride = gset.es_stride;
            entry.record_stride = gset.record_stride;
            entry.index_slots = gset.index_slots;
            entry.input_primitive = gset.input_primitive;
            entry.input_vertices = gset.input_vertices;
            entry.output_primitive = gset.output_primitive;
            entry.max_vertices = gset.max_vertices;
            entry.num_varyings = gset.num_varyings;
            entry.writes_layer = gset.writes_layer;
            entry.gs_local_size[0] = std::max(1u, gset.gs_local_size[0]);
            entry.gs_local_size[1] = std::max(1u, gset.gs_local_size[1]);
            entry.gs_local_size[2] = std::max(1u, gset.gs_local_size[2]);
            entry.valid = true;
        } else {
            RLog("gs-fail", "gcn_compile_gs_shaders_msl failed (ES=0x%llx GS=0x%llx): %s",
                 (unsigned long long)es->code_addr, (unsigned long long)gs->code_addr,
                 gset.error ? gset.error : "unknown");
        }
        gcn_free_gs_shaders_msl(&gset);
        sit = s_gs_shaders.emplace(sh_key, entry).first;
    }
    GsShaderCacheEntry& gsh = sit->second;
    if (!gsh.valid) {
        s_gs_pipelines.emplace(key, GsPipelineState{});
        return nullptr;
    }

    // ES and GS start before either is waited for: they compile in parallel. As in GetGfxPipeline, a draw
    // with depth is skipped meanwhile, one without waits.
    GsStage* const stages[3] = {&gsh.es[index_mode == 1 ? 1 : index_mode == 2 ? 2 : 0], &gsh.gs, &gsh.vs};
    StartGsStage(*stages[0]);
    StartGsStage(*stages[1]);
    // not queued: the pass-through VS is a few lines (about 4 ms), and its entry point is not main0
    for (GsStage* g : stages) {
        if (g->job && !g->job->Done() && depth_fmt) {
            *compiling = true;
            return nullptr;
        }
    }
    bool compiled = true;
    for (GsStage* g : stages) compiled &= FinishGsStage(*g, gs->code_addr);
    if (!compiled) {
        s_gs_pipelines.emplace(key, GsPipelineState{});
        return nullptr;
    }
    id<MTLFunction> es_fn = stages[0]->fn;

    NSError* err = nil;
    ps4gnm_compile::Scope in_frame;
    MTLComputePipelineDescriptor* es_desc = [[MTLComputePipelineDescriptor alloc] init];
    es_desc.computeFunction = es_fn;
    id<MTLComputePipelineState> es_pso =
        [S.dev newComputePipelineStateWithDescriptor:es_desc
                                             options:MTLPipelineOptionNone
                                          reflection:nil
                                               error:&err];
    if (!es_pso) {
        RLog("pso-fail", "GS ES compute pipeline failed: %s",
             err ? err.localizedDescription.UTF8String : "unknown");
        s_gs_pipelines.emplace(key, GsPipelineState{});
        return nullptr;
    }

    err = nil;
    id<MTLComputePipelineState> gs_pso = [S.dev newComputePipelineStateWithFunction:gsh.gs.fn error:&err];
    if (!gs_pso) {
        RLog("pso-fail", "GS compute pipeline failed: %s",
             err ? err.localizedDescription.UTF8String : "unknown");
        s_gs_pipelines.emplace(key, GsPipelineState{});
        return nullptr;
    }

    MTLRenderPipelineDescriptor* d = [MTLRenderPipelineDescriptor new];
    d.vertexFunction = gsh.vs.fn;
    d.fragmentFunction = (ps && !rs.raster.rasterizer_discard) ? PipelineFn(ps) : nil;
    for (int i = 0; i < 8; ++i) {
        if (!color_fmt[i]) continue;
        MTLRenderPipelineColorAttachmentDescriptor* ca = d.colorAttachments[i];
        BlendState b = rs.blend[i];
        if (b.unsupported) b.enable = false;
        ApplyBlend(b, color_fmt[i], ca);
        ca.writeMask = (MTLColorWriteMask)write_mask[i];
        if (ca.pixelFormat == MTLPixelFormatR32Uint || ca.pixelFormat == MTLPixelFormatR32Sint ||
            ca.pixelFormat == MTLPixelFormatRG32Uint || ca.pixelFormat == MTLPixelFormatRGBA32Uint ||
            ca.pixelFormat == MTLPixelFormatR16Uint || ca.pixelFormat == MTLPixelFormatRGBA16Uint ||
            ca.pixelFormat == MTLPixelFormatR8Uint || ca.pixelFormat == MTLPixelFormatRGBA8Uint ||
            ca.pixelFormat == MTLPixelFormatRG16Uint || ca.pixelFormat == MTLPixelFormatRG8Uint)
            ca.blendingEnabled = NO;
    }
    if (depth_fmt) {
        d.depthAttachmentPixelFormat = (MTLPixelFormat)depth_fmt;
        if (HasStencil((MTLPixelFormat)depth_fmt)) d.stencilAttachmentPixelFormat = (MTLPixelFormat)depth_fmt;
    }
    // Metal wants the topology of a pipeline that picks the render target layer
    if (gsh.writes_layer) {
        d.inputPrimitiveTopology = gsh.output_primitive == GCN_GS_OUTPUT_LINE_STRIP ? MTLPrimitiveTopologyClassLine
                                                                                    : MTLPrimitiveTopologyClassTriangle;
    }
    d.rasterSampleCount = samples;
    d.alphaToCoverageEnabled = alpha_to_cov && !rs.raster.rasterizer_discard && ps != nullptr;
    d.rasterizationEnabled = !rs.raster.rasterizer_discard;

    err = nil;
    id<MTLRenderPipelineState> vs_ps_pso = [S.dev newRenderPipelineStateWithDescriptor:d error:&err];
    if (!vs_ps_pso && ps && ReplaceStoredFns(nullptr, ps)) {
        d.fragmentFunction = PipelineFn(ps);
        err = nil;
        vs_ps_pso = [S.dev newRenderPipelineStateWithDescriptor:d error:&err];
    }
    if (!vs_ps_pso) {
        RLog("pso-fail", "GS VS+PS render pipeline failed: %s",
             err ? err.localizedDescription.UTF8String : "unknown");
        s_gs_pipelines.emplace(key, GsPipelineState{});
        return nullptr;
    }

    GsPipelineState out{};
    out.es_pso = es_pso;
    out.gs_pso = gs_pso;
    out.vs_ps_pso = vs_ps_pso;
    out.es_stride = gsh.es_stride;
    out.record_stride = gsh.record_stride;
    out.index_slots = gsh.index_slots;
    out.input_primitive = gsh.input_primitive;
    out.input_vertices = gsh.input_vertices;
    out.output_primitive = gsh.output_primitive;
    out.max_vertices = gsh.max_vertices;
    out.num_varyings = gsh.num_varyings;
    out.writes_layer = gsh.writes_layer;
    out.gs_local_size[0] = gsh.gs_local_size[0];
    out.gs_local_size[1] = gsh.gs_local_size[1];
    out.gs_local_size[2] = gsh.gs_local_size[2];
    auto ins = s_gs_pipelines.emplace(key, out);
    return &ins.first->second;
}

struct GsIndirectKernels {
    id<MTLComputePipelineState> prep = nil;
    id<MTLComputePipelineState> copy = nil;
    id<MTLComputePipelineState> multi_copy = nil;
    bool tried = false;
};

static GsIndirectKernels& GetGsIndirectKernels() {
    static GsIndirectKernels k;
    if (k.tried) return k;
    k.tried = true;
    static const char* kGsIndirectMsl = R"(#include <metal_stdlib>
using namespace metal;

struct Config {
    uint input_vertices;
    uint capacity;
    uint index_slots;
    uint index_limit;
    uint index_size;
};

kernel void bb_gs_prep(const device uint* args [[buffer(0)]], device uint* c [[buffer(1)]],
                       constant Config& cfg [[buffer(2)]]) {
    const bool indexed = cfg.index_size != 0;
    const uint count = args[0];
    const uint instances = args[1];
    const uint first = args[2];
    const uint base_vertex = indexed ? args[3] : 0u;
    const uint first_instance = indexed ? args[4] : args[3];
    const uint n = max(cfg.input_vertices, 1u);
    uint prims = count / n;
    if (instances == 0u) {
        prims = 0u;
    }
    if (indexed) {
        const uint avail = cfg.index_limit > first ? cfg.index_limit - first : 0u;
        prims = min(prims, avail / n);
    }
    if (prims > cfg.capacity) {
        prims = cfg.capacity;
    }
    const uint verts = prims * n;
    // kControlCopyGroups (offset 0 = word 0)
    c[0] = (verts + 63u) / 64u;
    c[1] = 1u;
    c[2] = 1u;
    // kControlEsGroups (offset 16 = word 4)
    c[4] = verts;
    c[5] = 1u;
    c[6] = 1u;
    // kControlGsGroups (offset 32 = word 8)
    c[8] = (prims + 63u) / 64u;
    c[9] = 1u;
    c[10] = 1u;
    // kControlStageIn (offset 48 = word 12)
    c[12] = indexed ? base_vertex : first;
    c[13] = first_instance;
    c[14] = 0u;
    c[15] = max(verts, 1u);
    c[16] = 1u;
    c[17] = 1u;
    // kControlDraw (offset 80 = word 20)
    c[20] = prims * cfg.index_slots;
    c[21] = prims != 0u ? 1u : 0u;
    c[22] = 0u;
    c[23] = 0u;
    c[24] = 0u;
    // kControlCopyInfo (offset 112 = word 28)
    c[28] = first;
    c[29] = verts;
    c[30] = cfg.index_size;
    // kControlParams (offset 256 = word 64)
    c[64] = prims;
    c[65] = 0u;
}

kernel void bb_gs_copy_indices(const device uchar* src [[buffer(0)]],
                               device uint* dst [[buffer(1)]],
                               const device uint* c [[buffer(2)]],
                               uint i [[thread_position_in_grid]]) {
    const uint count = c[29];
    if (i >= count) {
        return;
    }
    const uint size = c[30];
    const ulong at = (ulong(c[28]) + i) * size;
    uint v = src[at];
    if (size >= 2u) {
        v |= uint(src[at + 1]) << 8;
    }
    if (size == 4u) {
        v |= (uint(src[at + 2]) << 16) | (uint(src[at + 3]) << 24);
    }
    dst[i] = v;
}

struct CopyRegion {
    uint src_dword_off;
    uint dst_dword_off;
    uint dword_count;
    uint pad;
};

kernel void bb_buffer_multi_copy(const device uint* src [[buffer(0)]],
                                 device uint* dst [[buffer(1)]],
                                 const device CopyRegion* regions [[buffer(2)]],
                                 constant uint& num_regions [[buffer(3)]],
                                 uint2 tid [[thread_position_in_grid]]) {
    if (tid.y >= num_regions) return;
    const CopyRegion r = regions[tid.y];
    if (tid.x >= r.dword_count) return;
    dst[r.dst_dword_off + tid.x] = src[r.src_dword_off + tid.x];
}
)";
    NSError* err = nil;
    MTLCompileOptions* opts = [MTLCompileOptions new];
    opts.languageVersion = MTLLanguageVersion3_0;
    id<MTLLibrary> lib = [S.dev newLibraryWithSource:[NSString stringWithUTF8String:kGsIndirectMsl]
                                             options:opts
                                               error:&err];
    if (!lib) {
        RLog("gs-ind-fail", "GS indirect kernels library failed: %s",
             err ? err.localizedDescription.UTF8String : "unknown");
        return k;
    }
    id<MTLFunction> prep_fn = [lib newFunctionWithName:@"bb_gs_prep"];
    id<MTLFunction> copy_fn = [lib newFunctionWithName:@"bb_gs_copy_indices"];
    id<MTLFunction> mcopy_fn = [lib newFunctionWithName:@"bb_buffer_multi_copy"];
    if (prep_fn) k.prep = [S.dev newComputePipelineStateWithFunction:prep_fn error:nil];
    if (copy_fn) k.copy = [S.dev newComputePipelineStateWithFunction:copy_fn error:nil];
    if (mcopy_fn) k.multi_copy = [S.dev newComputePipelineStateWithFunction:mcopy_fn error:nil];
    return k;
}

struct HleCopyRegion {
    uint32_t src_dword_off;
    uint32_t dst_dword_off;
    uint32_t dword_count;
    uint32_t pad;
};

struct DeferredHleCopyBatch {
    id<MTLBuffer> sb = nil;
    uint64_t soff = 0;
    id<MTLBuffer> db = nil;
    uint64_t doff = 0;
    id<MTLBuffer> regions_buf = nil;
    size_t regions_off = 0;
    uint32_t num_regions = 0;
    uint32_t max_dwords = 0;
};

static std::vector<DeferredHleCopyBatch>& g_deferred_hle_copies = *new std::vector<DeferredHleCopyBatch>;
bool g_flushing_hle_copies = false;
bool HasDeferredHleCopies() { return !g_deferred_hle_copies.empty(); }

void FlushDeferredHleCopies() {
    if (g_deferred_hle_copies.empty() || g_flushing_hle_copies) return;
    g_flushing_hle_copies = true;
    static std::vector<DeferredHleCopyBatch>& batches = *new std::vector<DeferredHleCopyBatch>;
    batches.swap(g_deferred_hle_copies);

    GsIndirectKernels& gsk = GetGsIndirectKernels();
    if (gsk.multi_copy && !S.async.in_scope) {
        ComputeEncoder();
        const uint64_t cserial = S.be->EncoderSerial();
        if (!g_cstate.Tracks(cserial) || !g_cstate.Same(g_cstate.pso, (__bridge const void*)gsk.multi_copy))
            S.be->SetComputePipeline(gsk.multi_copy);
        for (const DeferredHleCopyBatch& b : batches) {
            if (!b.num_regions || !b.max_dwords) continue;
            S.be->BindBuffer(GnmStage::Compute, 0, b.sb, b.soff);
            S.be->BindBuffer(GnmStage::Compute, 1, b.db, b.doff);
            S.be->BindBuffer(GnmStage::Compute, 2, b.regions_buf, b.regions_off);
            S.be->BindBytes(GnmStage::Compute, 3, &b.num_regions, sizeof(b.num_regions));
            const uint32_t tg_x = std::min<uint32_t>(64u, std::max<uint32_t>(1u, b.max_dwords));
            const uint32_t tg_y = std::max<uint32_t>(1u, std::min<uint32_t>(64u / tg_x, b.num_regions));
            S.be->DispatchThreads(MTLSizeMake(b.max_dwords, b.num_regions, 1), MTLSizeMake(tg_x, tg_y, 1));
        }
        S.be->Barrier(kGnmStageDispatch, kGnmStageDispatch, kGnmScopeBuffers);
        g_cstate.Reset(S.be->EncoderSerial());
        S.pending = true;
    } else {
        if (S.be->OpenEncoder() != GnmEncoder::None) S.be->EndEncoder();
        EnsureCmd();
        S.be->BeginCopies();
        for (const DeferredHleCopyBatch& b : batches) {
            const auto* regs = reinterpret_cast<const HleCopyRegion*>((const uint8_t*)b.regions_buf.contents + b.regions_off);
            for (uint32_t i = 0; i < b.num_regions; ++i) {
                S.be->CopyBuffer(b.sb, b.soff + (uint64_t)regs[i].src_dword_off * 4,
                                 b.db, b.doff + (uint64_t)regs[i].dst_dword_off * 4,
                                 (uint64_t)regs[i].dword_count * 4);
            }
        }
        S.be->EndEncoder();
        S.pending = true;
    }
    batches.clear();
    g_flushing_hle_copies = false;
}

id<MTLDepthStencilState> GetDepthStencil(const DepthStencilState& ds, bool has_depth, bool has_stencil) {
    DepthStencilState k = ds;
    if (!has_depth) {
        k.depth_test = false;
        k.depth_write = false;
    }
    if (!has_stencil) k.stencil_test = false;
    uint32_t raw[16] = {k.depth_test, k.depth_write, k.depth_compare, k.stencil_test,
                        k.front.compare, k.front.fail, k.front.depth_fail, k.front.pass,
                        (uint32_t)k.front.read_mask | ((uint32_t)k.front.write_mask << 8),
                        k.back.compare, k.back.fail, k.back.depth_fail, k.back.pass,
                        (uint32_t)k.back.read_mask | ((uint32_t)k.back.write_mask << 8), 0, 0};
    const uint64_t h = Fnv(raw, sizeof(raw));
    auto it = S.ds_states.find(h);
    if (it != S.ds_states.end()) return it->second;
    id<MTLDepthStencilState> st = [S.dev newDepthStencilStateWithDescriptor:MakeDepthStencilDescriptor(k)];
    S.ds_states[h] = st;
    return st;
}

// =====================================================================================
// Primitive emulation (quad lists -> triangle lists), cf. shadPS4 liverpool_to_vk.cpp
// =====================================================================================
// ---- Indirect draws the CP cannot hand to the GPU path (it then drains the GPU, reads the
// arguments on the CPU and draws directly), by reason: counted on the CP thread, printed with the
// perf line ("[gnm-draw] indirect fallbacks:").
std::atomic<uint64_t> g_indirect_fallbacks[(size_t)IndirectFallback::Count];
std::atomic<uint64_t> g_indirect_emulation[32]; // IndirectFallback::Emulation by primitive type
std::atomic<uint64_t> g_record_unchecked{0};     // IndirectRecordOffsets: GPU-written records used as they are
std::atomic<uint64_t> g_quad_pool_reserved{0};   // quad index pool bytes allocated so far (QuadRegion)
std::atomic<uint64_t> g_quad_region_max{0};      // the largest region in the current perf window
std::atomic<uint64_t> g_args_patched{0}, g_args_copied{0}; // IndirectRecordOffsets: on the GPU, on the CPU
// PS4_GNM_INDIRECT_SGPR: user-SGPR draws on the GPU (the indirect permutation), and those that took
// the CPU path while it was not ready
std::atomic<uint64_t> g_indirect_sgpr_gpu{0}, g_indirect_sgpr_pending{0}, g_indirect_sgpr_tri{0};
const volatile uint32_t* QuadNeed();             // the kernel's records of non-indexed draws that did not fit

const char* IndirectFallbackName(IndirectFallback r) {
    switch (r) {
    case IndirectFallback::UserSgpr: return "user-sgpr";
    case IndirectFallback::IndxOffset: return "indx-offset";
    case IndirectFallback::NoMaxIndex: return "no-max-index";
    case IndirectFallback::Emulation: return "needs-emulation";
    case IndirectFallback::Range: return "range";
    case IndirectFallback::QuadSize: return "quad-size";
    case IndirectFallback::Count: break;
    }
    return "?";
}

void NoteIndirectFallback(IndirectFallback r, PrimitiveType prim) {
    g_indirect_fallbacks[(size_t)r].fetch_add(1, std::memory_order_relaxed);
    if (r == IndirectFallback::Emulation) g_indirect_emulation[(uint32_t)prim & 31].fetch_add(1, std::memory_order_relaxed);
}

// The counts since the previous call, as "<reason> <n>, needs-emulation:<prim> <n>, ..." ("none").
std::string TakeIndirectFallbacks() {
    static uint64_t last[(size_t)IndirectFallback::Count], last_emu[32];
    std::string out;
    char item[96];
    for (size_t i = 0; i < (size_t)IndirectFallback::Count; ++i) {
        if ((IndirectFallback)i == IndirectFallback::Emulation) {
            for (uint32_t p = 0; p < 32; ++p) {
                const uint64_t v = g_indirect_emulation[p].load(std::memory_order_relaxed);
                if (v == last_emu[p]) continue;
                snprintf(item, sizeof(item), "%sneeds-emulation:%s %llu", out.empty() ? "" : ", ",
                         NameOf((PrimitiveType)p), (unsigned long long)(v - last_emu[p]));
                out += item;
                last_emu[p] = v;
            }
            continue;
        }
        const uint64_t v = g_indirect_fallbacks[i].load(std::memory_order_relaxed);
        if (v == last[i]) continue;
        snprintf(item, sizeof(item), "%s%s %llu", out.empty() ? "" : ", ", IndirectFallbackName((IndirectFallback)i),
                 (unsigned long long)(v - last[i]));
        out += item;
        last[i] = v;
    }
    {
        const uint64_t gpu = g_indirect_sgpr_gpu.exchange(0), pending = g_indirect_sgpr_pending.exchange(0);
        const uint64_t tri = g_indirect_sgpr_tri.exchange(0);
        if (gpu || pending || tri) {
            snprintf(item, sizeof(item), "%suser-sgpr draws on the GPU %llu (CPU: while compiling %llu, triangle expansion %llu)",
                     out.empty() ? "" : "; ", (unsigned long long)gpu, (unsigned long long)pending, (unsigned long long)tri);
            out += item;
        }
    }
    static uint64_t last_reserved = 0, last_patched = 0, last_copied = 0;
    const uint64_t reserved = g_quad_pool_reserved.load(std::memory_order_relaxed);
    const uint64_t region_max = g_quad_region_max.exchange(0, std::memory_order_relaxed);
    if (reserved != last_reserved) {
        snprintf(item, sizeof(item), "%squad index pools %llu KiB (largest draw region %llu bytes)", out.empty() ? "" : "; ",
                 (unsigned long long)((reserved - last_reserved) >> 10), (unsigned long long)region_max);
        out += item;
        last_reserved = reserved;
    }
    const uint64_t patched = g_args_patched.load(std::memory_order_relaxed), copied = g_args_copied.load(std::memory_order_relaxed);
    if (patched != last_patched || copied != last_copied) {
        snprintf(item, sizeof(item), "%sargs-patched %llu (on the CPU %llu)", out.empty() ? "" : "; ",
                 (unsigned long long)(patched - last_patched), (unsigned long long)(copied - last_copied));
        out += item;
        last_patched = patched, last_copied = copied;
    }
    static uint64_t last_unchecked = 0;
    const uint64_t unchecked = g_record_unchecked.load(std::memory_order_relaxed);
    if (unchecked != last_unchecked) {
        snprintf(item, sizeof(item), "%srecord offsets unchecked (GPU-written) %llu", out.empty() ? "" : "; ",
                 (unsigned long long)(unchecked - last_unchecked));
        out += item;
        last_unchecked = unchecked;
    }
    return out.empty() ? "none" : out;
}

// ---- Indices the CPU reads for a draw: a triangle expansion's slots (BuildTriangleSlots), an
// emulated primitive's index list, the copy of an unaligned index buffer. They are read when the
// draw is encoded, so GPU work that still has to write them (compute that compacts index buffers)
// must complete first: unlike a draw whose index buffer the GPU reads, nothing orders the read
// behind it. Encoder thread, before the draw takes arena memory (its commit recycles it).
// PS4_GNM_CPU_INDEX=off: not checked (the previous behaviour); check: counted only.
void SettleCpuIndices(const DrawArgs& a) {
    static const int mode = [] { // 0 off, 1 counted, 2 drained
        const char* v = getenv("PS4_GNM_CPU_INDEX");
        return v && strcmp(v, "off") == 0 ? 0 : v && strcmp(v, "check") == 0 ? 1 : 2;
    }();
    if (!mode || !a.indexed || !a.index_base) return;
    const uint64_t isz = a.index_type == 1 ? 4 : 2;
    const uint64_t addr = a.index_base + (uint64_t)a.index_offset * isz;
    PruneCompletedWrites();
    if (g_fill_check) {
        constexpr uint64_t kFillSparedNs = 10'000'000; // about what GPU work takes to complete
        if (const auto* w = g_fill_spared.Find(addr, (uint64_t)a.count * isz, HostNs(), kFillSparedNs)) {
            g_fill_stats.indices.fetch_add(1, std::memory_order_relaxed);
            if (g_fill_indices_logged.fetch_add(1, std::memory_order_relaxed) < 60)
                fprintf(stderr, "[gnm-fillcheck] %s: the CPU reads indices 0x%llx (%u, %llu-bit); without the drains for fills "
                                "the GPU work writing 0x%llx+0x%llx would still be pending\n",
                        a.name, (unsigned long long)addr, a.count, (unsigned long long)isz * 8, (unsigned long long)w->addr,
                        (unsigned long long)w->size);
            g_fill_spared.Clear(); // it would drain here (below)
        }
    }
    GpuWrite hit{};
    if (!OverlapsPendingWrite(addr, (uint64_t)a.count * isz, &hit)) return;
    RLog("cpu-index", "%s: indices 0x%llx (%u, %llu-bit) the CPU reads are written by pending GPU work (0x%llx+0x%llx)%s",
         a.name, (unsigned long long)addr, a.count, (unsigned long long)isz * 8, (unsigned long long)hit.addr,
         (unsigned long long)hit.size, mode == 2 ? ": draining" : "");
    if (mode != 2) return;
    Commit();
    WaitAll();
}

// ---- Indirect quad-list draws on the GPU. Kernels (ps4_gnm_util_passes) on the GPU timeline,
// after the work that wrote the guest's argument record, in one compute pass:
//   quad_list_prep (one thread) writes the MTLDrawIndexedPrimitivesIndirectArguments of the
//   triangle-list draw: indexCount = count / 4 * 6, and base vertex / base instance from the
//   record only where the CP writes them to the fetch shader's SGPRs (as on GCN, whose index
//   generator starts at 0), the direct path's offsets otherwise. For an indexed draw, indexStart
//   is its region of the seq's quad index pool, and it writes the threadgroup count of the
//   conversion;
//   quad_list_indices, dispatched from that count, converts quad q of the record's range, indices
//   start + 4q .. start + 4q + 3, as triangles 0 1 2 and 0 2 3 (BuildQuadListIndices's order); an
//   index at or past max_index (INDEX_BUFFER_SIZE) reads 0, so a quad wholly past it is degenerate
//   and the count stops there.
// The GPU work follows the record's count. The region is the draw's worst case,
// QuadListIndexBytes(max_index), reserved on the CPU (QuadRegion): no draw can find it full. A
// pool is at most one upload arena chunk, so an index buffer whose quads could exceed that keeps
// the CP fallback (quad-size). A non-indexed draw indexes the shared quad pattern (its start vertex
// is a base vertex, under the same rule); one that finds the pattern too small draws nothing: the
// kernel records it, the encoder counts it as skipped (quad-indices, at its next quad-list draw and
// at each perf line) and grows the pattern for the next draws.
constexpr uint64_t kQuadIndirectMaxBytes = UploadArena::kChunk;
// The most quad index pool memory one command buffer may reserve (the sum of its draws' worst
// cases). Draw counts the worst cases on the CP thread since its last Flush call and refuses a draw
// past this (quad-size): the fallback's drain flushes, so the draws after it start a new count.
// A Flush from another thread can reset the count while the CP thread's draw is still being
// queued; QuadRegion enforces the same bound on the encoder's own per-seq sum, so such a draw is
// skipped and counted (indirect-args) rather than exceeding it.
constexpr uint64_t kQuadSeqMaxBytes = 64ull << 20;
std::atomic<uint64_t> g_quad_cp_demand{0}; // worst cases Draw accepted since the last Flush call
constexpr uint64_t kQuadPoolFirstBytes = 64u << 10;
constexpr uint32_t kQuadHintDecaySeqs = 256; // seqs with quad draws and no larger demand before the hint halves
constexpr uint32_t kQuadPatternMaxQuads = 2u << 20;     // BuildQuadListIndices's 8M vertices
constexpr uint32_t kQuadPatternFirstQuads = 64u << 10;
// quad_need: [0] the largest quad count a non-indexed draw asked of the pattern, [1] such draws
// that found it too small. Written by quad_list_prep.
constexpr uint32_t kQuadNeedWords = 4;

// The GPU path's kernels exist (compiled, compute on this backend) and are not turned off by the
// test hook. Any thread (S.be and the pipelines are fixed after Init).
std::atomic<bool> g_indirect_kernels_off{false};
bool QuadIndirectAvailable() {
    return S.quad_prep_pso && S.quad_indices_pso && BackendHas(kGnmCapCompute) &&
           !g_indirect_kernels_off.load(std::memory_order_relaxed);
}
bool ArgsPatchAvailable() {
    return S.args_patch_pso && BackendHas(kGnmCapCompute) && !g_indirect_kernels_off.load(std::memory_order_relaxed);
}

uint64_t QuadListIndexBytes(uint32_t max_index) { return ((uint64_t)max_index + 3) / 4 * 6 * 4; }

// The smallest power of two >= n (n >= 1, at most 2^63).
uint64_t PowerOfTwoAtLeast(uint64_t n) { return n <= 1 ? 1 : 1ull << (64 - __builtin_clzll(n - 1)); }

const volatile uint32_t* QuadNeed() { return S.quad_need ? (const volatile uint32_t*)S.quad_need.contents : nullptr; }

// ---- The base vertex and start instance of an indirect triangle-list draw. Metal applies the
// record's (indexed: baseVertex, baseInstance; non-indexed: vertexStart, baseInstance) to the
// draw, GCN only through the user SGPRs the CP writes them to (base_vertex_ud / start_instance_ud):
// without one, the index generator starts at 0 and the draw has the direct path's offsets. A
// record no pending GPU work writes is final on the CPU: when a field without an SGPR differs from
// the direct path's offset there, args_patch (a compute pass, so a render pass split, only for
// such draws; counted as args-patched) copies the live record on the GPU with those two fields
// replaced, and the draw uses the copy; the other fields are the record's own, as the GPU reads it.
// Without the kernel the copy is made on the CPU from the final record (counted as on the CPU). A
// record that pending GPU work writes, or one that cannot be copied (no arena memory), is used as
// it is and counted ("record offsets unchecked"): such a draw is never skipped for this.
void IndirectRecordOffsets(const DrawArgs& a, uint32_t vertex_offset, uint32_t instance_offset, __strong id<MTLBuffer>* buf,
                           uint64_t* off) {
    const uint32_t n = a.indexed ? 5 : 4;
    if (OverlapsPendingWrite(a.indirect_addr, n * 4)) {
        g_record_unchecked.fetch_add(1, std::memory_order_relaxed);
        return;
    }
    uint32_t rec[5] = {};
    if (!ReadGuest(S.ctx, a.indirect_addr, rec, n * 4)) return; // GuestBuffer found it: the window reads it
    const uint32_t bv = a.indexed ? 3 : 2, si = a.indexed ? 4 : 3;
    const bool fix_bv = a.base_vertex_ud < 0 && rec[bv] != vertex_offset;
    const bool fix_si = a.start_instance_ud < 0 && rec[si] != instance_offset;
    if (!fix_bv && !fix_si) return;
    void* p;
    size_t aoff;
    id<MTLBuffer> b = nil;
    if (!S.arena.Alloc(S.dev, 20, 16, &b, &aoff, &p)) {
        g_record_unchecked.fetch_add(1, std::memory_order_relaxed);
        return;
    }
    if (!ArgsPatchAvailable()) {
        if (fix_bv) rec[bv] = vertex_offset;
        if (fix_si) rec[si] = instance_offset;
        memcpy(p, rec, n * 4);
        g_args_copied.fetch_add(1, std::memory_order_relaxed);
    } else {
        struct {
            uint32_t words, mask, index[2], value[2], pad[2];
        } params = {n, (fix_bv ? 1u : 0u) | (fix_si ? 2u : 0u), {bv, si}, {vertex_offset, instance_offset}, {}};
        ComputeEncoder();
        S.be->Barrier(kGnmStageDispatch, kGnmStageDispatch, kGnmScopeBuffers); // after the dispatches before it
        S.be->SetComputePipeline(S.args_patch_pso);
        S.be->BindBuffer(GnmStage::Compute, 0, *buf, *off);
        S.be->BindBuffer(GnmStage::Compute, 1, b, aoff);
        S.be->BindBytes(GnmStage::Compute, 2, &params, sizeof(params));
        S.be->DispatchThreads(MTLSizeMake(1, 1, 1), MTLSizeMake(1, 1, 1));
        g_cstate.Reset(S.be->EncoderSerial());
        S.be->EndEncoder();
        g_args_patched.fetch_add(1, std::memory_order_relaxed);
        LogWork("args-patch");
    }
    *buf = b;
    *off = aoff;
}

// Non-indexed draws the kernel found too large for the pattern since the last call: counted as
// skipped (they drew nothing). Called before each quad-list conversion and with each perf line.
// Encoder thread only (as QuadRegion and EncodeQuadListIndirect): its static needs no lock.
void TakeQuadOverflows() {
    const volatile uint32_t* need = QuadNeed();
    if (!need) return;
    static uint32_t taken = 0; // encoder thread only
    for (const uint32_t n = need[1]; taken != n; ++taken) NoteSkip(SkipReason::QuadIndices);
}

// The captured vertices of one RectList draw at most, direct or indirect.
constexpr uint64_t kRectCaptureBytes = 64ull << 20;
// Non-indexed indirect RectList draws go to the GPU path when its kernel exists. Any thread.
bool RectIndirectAvailable() {
    return S.rect_prep_pso && BackendHas(kGnmCapCompute) && !g_indirect_kernels_off.load(std::memory_order_relaxed);
}

// Indirect RectList and per-vertex parameter draws whose captured vertices exceeded kRectCaptureBytes
// (or whose slots kTriSlotBytes) since the last call:
// counted as skipped (they drew nothing), as the direct path skips them. Encoder thread.
void TakeRectOverflows() {
    if (!S.rect_overflow) return;
    static uint32_t taken = 0; // encoder thread only
    for (const uint32_t n = *(const volatile uint32_t*)S.rect_overflow.contents; taken != n; ++taken) {
        RLog("rect-size", "indirect RectList or per-vertex draw skipped: its captured vertices exceed %llu MiB "
             "(or its slots 16 MiB)",
             (unsigned long long)(kRectCaptureBytes >> 20));
        NoteSkip(SkipReason::RectSize);
    }
}

// Encodes the preparation of the non-indexed indirect RectList draw `a` (rect_list_prep, behind the
// work that wrote its record) and fills *out. All these draws capture into one buffer as large as
// the largest draw allowed, so no record can find it too small where the direct path would draw;
// ps4gnm_rect::Encode orders them within a pass, hazard tracking (Metal 3) and the encoder barriers
// (Metal 4) between passes. Ends the open render pass. False: nothing encoded. Encoder thread.
bool EncodeRectListIndirect(const DrawArgs& a, const Shader::RectList& rect, uint32_t vertex_offset,
                            uint32_t instance_offset, ps4gnm_rect::Buffers* out) {
    id<MTLBuffer> rec = nil, abuf = nil;
    uint64_t rec_off = 0;
    size_t aoff = 0;
    void* p;
    if (!GuestBuffer(a.indirect_addr, 16, GuestAccess::Read, &rec, &rec_off) || (rec_off & 3)) return false;
    if (!S.rect_capture) {
        S.rect_capture = [S.dev newBufferWithLength:kRectCaptureBytes options:MTLResourceStorageModePrivate];
        S.rect_overflow = [S.dev newBufferWithLength:4 options:MTLResourceStorageModeShared];
        if (!S.rect_capture || !S.rect_overflow) {
            S.rect_capture = S.rect_overflow = nil;
            return false;
        }
        memset(S.rect_overflow.contents, 0, 4);
        S.be->MakeResident(S.rect_capture, GnmResidencyClass::Builtin); // kept for the process lifetime
        S.be->MakeResident(S.rect_overflow, GnmResidencyClass::Builtin);
    }
    TakeRectOverflows();
    if (!S.arena.Alloc(S.dev, sizeof(ps4gnm_rect::IndirectRecord), 16, &abuf, &aoff, &p)) return false;
    const ps4gnm_rect::IndirectParams params = {
        (a.base_vertex_ud >= 0 ? 1u : 0u) | (a.start_instance_ud >= 0 ? 2u : 0u), vertex_offset, instance_offset,
        (uint32_t)(kRectCaptureBytes / rect.vertex_stride)};
    ComputeEncoder();
    S.be->Barrier(kGnmStageDispatch, kGnmStageDispatch, kGnmScopeBuffers); // after the dispatches that wrote the record
    S.be->SetComputePipeline(S.rect_prep_pso);
    S.be->BindBuffer(GnmStage::Compute, 0, rec, rec_off);
    S.be->BindBuffer(GnmStage::Compute, 1, abuf, aoff);
    S.be->BindBuffer(GnmStage::Compute, 2, S.rect_overflow, 0);
    S.be->BindBytes(GnmStage::Compute, 3, &params, sizeof(params));
    S.be->DispatchThreads(MTLSizeMake(1, 1, 1), MTLSizeMake(1, 1, 1));
    g_cstate.Reset(S.be->EncoderSerial()); // state set behind the dispatches' back
    S.be->EndEncoder();
    S.pass = PassKey{};
    for (auto& t : S.pass_hold) t = nil;
    out->vertices = S.rect_capture;
    out->vertices_off = 0;
    out->params = abuf;
    out->params_off = aoff + offsetof(ps4gnm_rect::IndirectRecord, params);
    out->slots = out->params; // not read (sequential), but the shader declares it
    out->slots_off = out->params_off;
    out->args = abuf;
    out->args_off = aoff;
    out->capture_slot = rect.capture_slot;
    out->params_slot = rect.params_slot;
    LogWork("rect-prep");
    return true;
}

// The slots of the indirect per-vertex parameter draws of one compute pass (4 M, 1.4 M triangles),
// of one draw at most.
constexpr uint64_t kTriSlotBytes = 16ull << 20;
// Indirect triangles whose PS reads parameters per vertex go to the GPU path when its kernel
// exists. Any thread.
bool TriIndirectAvailable() {
    return S.tri_prep_pso && BackendHas(kGnmCapCompute) && !g_indirect_kernels_off.load(std::memory_order_relaxed);
}

// The preparation (tri_list_prep) of an indirect draw of triangles whose PS reads parameters per
// vertex: the indirect form of the direct path's capture of the range its indices reach and
// expansion by slots. The draws share the capture buffer of indirect RectLists and one slots buffer
// (S.tri_slots, each draw a region of it), ordered as EncodeRectListIndirect describes.
struct TriPrep {
    size_t job = 0; // the draw's index in encq::t_batch
    id<MTLBuffer> rec, src, abuf;
    uint64_t rec_off = 0, src_off = 0;
    size_t aoff = 0;
    ps4gnm_rect::TriIndirectParams params{};
    ps4gnm_rect::Buffers bufs{};
};
// The preparations of one compute pass: a draw's and those of the draws queued behind it
// (EncodeTriangleIndirect), so the render pass stays open between them. Valid for the encoder
// batch gen (encq::t_batch_gen) while no commit gave the records' arena memory to a command
// buffer (S.arena.taken) and no guest memory dispatch ran again (GmRerun). Encoder thread.
struct TriPrepAhead {
    static constexpr uint32_t kMax = 128;
    uint64_t gen = 0, arena_taken = 0;
    uint32_t n = 0, next = 0; // staged, the first not taken by its draw
    TriPrep p[kMax];
};
TriPrepAhead& g_tri_ahead = *new TriPrepAhead;

// The slots buffer and the capture buffer, made by the first draw that needs them. Encoder thread.
bool TriPrepBuffers() {
    if (!S.rect_capture) {
        S.rect_capture = [S.dev newBufferWithLength:kRectCaptureBytes options:MTLResourceStorageModePrivate];
        S.rect_overflow = [S.dev newBufferWithLength:4 options:MTLResourceStorageModeShared];
        if (!S.rect_capture || !S.rect_overflow) {
            S.rect_capture = S.rect_overflow = nil;
            return false;
        }
        memset(S.rect_overflow.contents, 0, 4);
        S.be->MakeResident(S.rect_capture, GnmResidencyClass::Builtin); // kept for the process lifetime
        S.be->MakeResident(S.rect_overflow, GnmResidencyClass::Builtin);
    }
    if (!S.tri_slots) {
        S.tri_slots = [S.dev newBufferWithLength:kTriSlotBytes options:MTLResourceStorageModePrivate];
        if (!S.tri_slots) return false;
        S.be->MakeResident(S.tri_slots, GnmResidencyClass::Builtin); // kept for the process lifetime
    }
    return true;
}

ps4gnm_rect::Assembly TriAssembly(PrimitiveType prim) {
    return prim == PrimitiveType::TriangleStrip ? ps4gnm_rect::Assembly::Strip
           : prim == PrimitiveType::QuadList    ? ps4gnm_rect::Assembly::Quads
                                                : ps4gnm_rect::Assembly::List;
}

// The slots region the indirect draw `a` needs: what tri_list_prep writes at most for an indexed
// draw, the whole buffer otherwise (the record's count).
uint64_t TriSlotRegion(const DrawArgs& a, ps4gnm_rect::Assembly how) {
    constexpr uint64_t all = kTriSlotBytes / 4;
    return a.indexed ? std::min(all, ps4gnm_rect::IndirectTriangleSlots(a.max_index, how)) : all;
}

// Stages the preparation of the indirect draw `a` (`how`), its slots in [first, first + slots) of
// S.tri_slots: the guest buffers it reads (Draw checked the record's and an indexed draw's index
// buffer's guest ranges) and its record in arena memory. False: nothing staged.
bool StageTriPrep(const DrawArgs& a, const Shader::RectList& rect, ps4gnm_rect::Assembly how, uint32_t vertex_offset,
                  uint32_t instance_offset, uint64_t first, uint64_t slots, TriPrep* t) {
    void* p;
    if (!GuestBuffer(a.indirect_addr, a.indexed ? 20 : 16, GuestAccess::Read, &t->rec, &t->rec_off) || (t->rec_off & 3))
        return false;
    const uint64_t isz = a.index_type == 1 ? 4 : 2;
    t->src = nil;
    t->src_off = 0;
    if (a.indexed && (!a.index_base || !GuestBuffer(a.index_base, (uint64_t)a.max_index * isz, GuestAccess::Read, &t->src,
                                                    &t->src_off) || (t->src_off % isz)))
        return false;
    if (!S.arena.Alloc(S.dev, sizeof(ps4gnm_rect::IndirectRecord), 16, &t->abuf, &t->aoff, &p)) return false;
    t->params = {(a.base_vertex_ud >= 0 ? 1u : 0u) | (a.start_instance_ud >= 0 ? 2u : 0u) | (a.indexed ? 4u : 0u) |
                     (a.index_type == 1 ? 8u : 0u),
                 (uint32_t)how, vertex_offset, instance_offset, a.indexed ? a.max_index : 0u, (uint32_t)slots,
                 (uint32_t)(kRectCaptureBytes / rect.vertex_stride), 0};
    ps4gnm_rect::Buffers& out = t->bufs;
    out.vertices = S.rect_capture;
    out.vertices_off = 0;
    out.params = t->abuf;
    out.params_off = t->aoff + offsetof(ps4gnm_rect::IndirectRecord, params);
    out.slots = S.tri_slots;
    out.slots_off = (NSUInteger)(first * 4);
    out.args = t->abuf;
    out.args_off = t->aoff;
    out.capture_slot = rect.capture_slot;
    out.params_slot = rect.params_slot;
    return true;
}

// Encodes the staged preparations in one compute pass (behind the work that wrote their records
// and indices). Ends the open render pass. Encoder thread.
void EncodeTriPreps(const TriPrep* t, uint32_t n) {
    const NSUInteger threads = std::min<NSUInteger>(S.tri_prep_pso.maxTotalThreadsPerThreadgroup, 1024);
    ComputeEncoder();
    S.be->Barrier(kGnmStageDispatch, kGnmStageDispatch, kGnmScopeBuffers); // after the dispatches that wrote the records
    S.be->SetComputePipeline(S.tri_prep_pso);
    S.be->BindBuffer(GnmStage::Compute, 4, S.rect_overflow, 0);
    for (uint32_t i = 0; i < n; ++i) {
        const bool indexed = (t[i].params.flags & 4) != 0;
        S.be->BindBuffer(GnmStage::Compute, 0, t[i].rec, t[i].rec_off);
        S.be->BindBuffer(GnmStage::Compute, 1, indexed ? t[i].src : t[i].rec, indexed ? t[i].src_off : t[i].rec_off); // not read non-indexed
        S.be->BindBuffer(GnmStage::Compute, 2, t[i].abuf, t[i].aoff);
        S.be->BindBuffer(GnmStage::Compute, 3, S.tri_slots, t[i].bufs.slots_off);
        S.be->BindBytes(GnmStage::Compute, 5, &t[i].params, sizeof(t[i].params));
        S.be->DispatchThreads(MTLSizeMake(threads, 1, 1), MTLSizeMake(threads, 1, 1)); // one threadgroup
        LogWork("tri-prep");
    }
    g_cstate.Reset(S.be->EncoderSerial()); // state set behind the dispatches' back
    S.be->EndEncoder();
    S.pass = PassKey{};
    for (auto& h : S.pass_hold) h = nil;
}

// The shared pattern covering at least `quads` quads (up to kQuadPatternMaxQuads). Encoder thread.
bool QuadPattern(uint32_t quads) {
    quads = std::min(std::max(quads, kQuadPatternFirstQuads), kQuadPatternMaxQuads);
    if (S.quad_pattern && S.quad_pattern_quads >= quads) return true;
    uint32_t n = S.quad_pattern_quads ? S.quad_pattern_quads : kQuadPatternFirstQuads;
    while (n < quads) n *= 2;
    id<MTLBuffer> b = [S.dev newBufferWithLength:(NSUInteger)n * 6 * 4 options:MTLResourceStorageModeShared];
    if (!b) return false;
    uint32_t* d = (uint32_t*)b.contents;
    for (uint32_t q = 0; q < n; ++q) {
        const uint32_t v = 4 * q;
        d[6 * q + 0] = v, d[6 * q + 1] = v + 1, d[6 * q + 2] = v + 2;
        d[6 * q + 3] = v, d[6 * q + 4] = v + 2, d[6 * q + 5] = v + 3;
    }
    S.be->MakeResident(b, GnmResidencyClass::Builtin);
    if (S.quad_pattern) S.be->Evict(S.quad_pattern, OpenSeqMax()); // drawn by the open seq at most
    S.quad_pattern = b;
    S.quad_pattern_quads = n;
    return true;
}

// A region of `bytes` (a draw's worst case, at most one arena chunk) in the open seq's quad index
// pool: the current pool when it has room, else a new pool (an upload arena allocation, recycled
// with the seq's command buffer). The first pool of a seq is sized by the hint: the largest seq
// demand seen (up to one chunk), halved after kQuadHintDecaySeqs seqs that convert quad lists
// without a larger one, never below 64 KiB. Encoder thread.
bool QuadRegion(uint64_t bytes, __strong id<MTLBuffer>* pool, uint64_t* pool_off, uint64_t* region_off) {
    bytes = (bytes + 15) & ~15ull;
    if (bytes > kQuadIndirectMaxBytes) return false; // Draw refuses these (quad-size)
    const uint64_t seq = S.committed_seq + 1;
    if (S.quad_pool_seq != seq) {
        // a new seq: the previous one's demand moves the hint
        if (S.quad_seq_demand > S.quad_pool_hint) {
            S.quad_pool_hint = std::min<uint64_t>(PowerOfTwoAtLeast(S.quad_seq_demand), kQuadIndirectMaxBytes);
            S.quad_hint_idle = 0;
        } else if (S.quad_pool_hint > kQuadPoolFirstBytes && ++S.quad_hint_idle >= kQuadHintDecaySeqs) {
            S.quad_pool_hint /= 2;
            S.quad_hint_idle = 0;
        }
        S.quad_seq_demand = 0;
        S.quad_pool = nil;
    }
    if (S.quad_seq_demand + bytes > kQuadSeqMaxBytes) {
        RLog("quad-seq-cap", "indirect quad list skipped: the command buffer's quad index pools would pass %llu MiB",
             (unsigned long long)(kQuadSeqMaxBytes >> 20));
        return false;
    }
    if (!S.quad_pool || S.quad_pool_used + bytes > S.quad_pool_bytes) {
        uint64_t size = std::max<uint64_t>(S.quad_pool_hint, kQuadPoolFirstBytes);
        if (S.quad_pool) size = kQuadPoolFirstBytes; // a further pool of the seq: what this draw needs
        size = std::min<uint64_t>(std::max<uint64_t>(size, PowerOfTwoAtLeast(bytes)), kQuadIndirectMaxBytes);
        if (size < bytes) return false; // not reached: bytes <= kQuadIndirectMaxBytes above
        void* p;
        id<MTLBuffer> b = nil;
        size_t boff;
        if (!S.arena.Alloc(S.dev, size, 16, &b, &boff, &p)) return false;
        S.quad_pool = b, S.quad_pool_off = boff, S.quad_pool_used = 0, S.quad_pool_bytes = size, S.quad_pool_seq = seq;
        g_quad_pool_reserved.fetch_add(size, std::memory_order_relaxed);
    }
    *pool = S.quad_pool;
    *pool_off = S.quad_pool_off;
    *region_off = S.quad_pool_used;
    S.quad_pool_used += bytes;
    S.quad_seq_demand += bytes;
    uint64_t m = g_quad_region_max.load(std::memory_order_relaxed);
    while (bytes > m && !g_quad_region_max.compare_exchange_weak(m, bytes, std::memory_order_relaxed)) {}
    return true;
}

// Encodes the conversion of the indirect quad-list draw `a` (CP checks passed: aligned record and
// index buffer in guest memory, max_index for indexed draws, its worst case within one chunk) and
// sets *ib / *args to the draw's index buffer and argument record. Ends the open render pass (the
// kernels are a compute pass). False: nothing encoded (no pipeline, no memory). Encoder thread.
bool EncodeQuadListIndirect(const DrawArgs& a, uint32_t vertex_offset, uint32_t instance_offset, __strong id<MTLBuffer>* ib,
                            uint64_t* ib_off, uint64_t* ib_len, __strong id<MTLBuffer>* args, uint64_t* args_off) {
    if (!S.quad_prep_pso || !S.quad_indices_pso || !BackendHas(kGnmCapCompute)) return false;
    id<MTLBuffer> rec = nil, src = nil;
    uint64_t rec_off = 0, src_off = 0;
    if (!GuestBuffer(a.indirect_addr, a.indexed ? 20 : 16, GuestAccess::Read, &rec, &rec_off) || (rec_off & 3)) return false;
    const uint64_t isz = a.index_type == 1 ? 4 : 2;
    if (a.indexed && (!GuestBuffer(a.index_base, (uint64_t)a.max_index * isz, GuestAccess::Read, &src, &src_off) ||
                      (src_off & 3)))
        return false;
    if (!S.quad_need) {
        S.quad_need = [S.dev newBufferWithLength:kQuadNeedWords * 4 options:MTLResourceStorageModeShared];
        if (!S.quad_need) return false;
        memset(S.quad_need.contents, 0, kQuadNeedWords * 4);
        S.be->MakeResident(S.quad_need, GnmResidencyClass::Builtin);
    }
    TakeQuadOverflows();
    id<MTLBuffer> pool = nil;
    uint64_t pool_off = 0, region = 0;
    const uint64_t worst = QuadListIndexBytes(a.max_index);
    if (a.indexed) {
        static uint32_t max_seen = 0; // encoder thread only; logged at each new power of two
        if (a.max_index > max_seen) {
            if (!max_seen || __builtin_clz(a.max_index) < __builtin_clz(max_seen))
                fprintf(stderr, "[gnm-draw] indirect quad list: largest INDEX_BUFFER_SIZE so far %u\n", a.max_index);
            max_seen = a.max_index;
        }
        if (!QuadRegion(worst, &pool, &pool_off, &region)) return false;
    } else {
        const uint32_t need = QuadNeed()[0]; // a count an earlier draw asked for
        if (need > S.quad_pattern_quads && S.quad_pattern_quads)
            RLog("quad-pattern", "indirect quad list of %u quads: pattern grown from %u quads", need, S.quad_pattern_quads);
        if (!QuadPattern(need)) return false;
    }
    // per draw: the draw's arguments (20 bytes), the conversion's threadgroup count and its
    // parameters (region start, quads, first index: 32 bytes)
    void* p;
    size_t aoff, coff = 0;
    id<MTLBuffer> abuf = nil, cbuf = nil;
    if (!S.arena.Alloc(S.dev, 20, 16, &abuf, &aoff, &p)) return false;
    if (a.indexed && !S.arena.Alloc(S.dev, 32, 16, &cbuf, &coff, &p)) return false;
    // The record's base vertex and start instance reach the shader only through the user SGPRs the
    // CP writes them to (base_vertex_ud / start_instance_ud, which Draw checked are the fetch
    // shader's offsets); without one, the draw has the direct path's offsets, as on the CPU path.
    struct {
        uint32_t flags, max_index, cap_quads, base_vertex, base_instance, region, pad[2];
    } params = {(a.indexed ? 1u : 0u) | (a.index_type == 1 ? 2u : 0u) | (a.base_vertex_ud >= 0 ? 4u : 0u) |
                    (a.start_instance_ud >= 0 ? 8u : 0u),
                a.max_index, S.quad_pattern_quads, vertex_offset, instance_offset, (uint32_t)(region / 4), {}};
    ComputeEncoder();
    S.be->Barrier(kGnmStageDispatch, kGnmStageDispatch, kGnmScopeBuffers); // after the dispatches that wrote the record
    S.be->SetComputePipeline(S.quad_prep_pso);
    S.be->BindBuffer(GnmStage::Compute, 0, rec, rec_off);
    S.be->BindBuffer(GnmStage::Compute, 1, abuf, aoff);
    S.be->BindBuffer(GnmStage::Compute, 2, a.indexed ? cbuf : abuf, a.indexed ? coff : aoff);
    S.be->BindBuffer(GnmStage::Compute, 3, S.quad_need, 0);
    S.be->BindBytes(GnmStage::Compute, 4, &params, sizeof(params));
    S.be->DispatchThreads(MTLSizeMake(1, 1, 1), MTLSizeMake(1, 1, 1));
    if (a.indexed) {
        S.be->Barrier(kGnmStageDispatch, kGnmStageDispatch, kGnmScopeBuffers); // the size and parameters written
        S.be->SetComputePipeline(S.quad_indices_pso);
        S.be->BindBuffer(GnmStage::Compute, 0, cbuf, coff);
        S.be->BindBuffer(GnmStage::Compute, 1, src, src_off);
        S.be->BindBuffer(GnmStage::Compute, 2, pool, pool_off);
        S.be->BindBytes(GnmStage::Compute, 3, &params, sizeof(params));
        S.be->DispatchIndirect(cbuf, coff, MTLSizeMake(64, 1, 1));
    }
    g_cstate.Reset(S.be->EncoderSerial()); // state set behind the dispatches' back
    S.be->EndEncoder();
    S.pass = PassKey{};
    for (auto& t : S.pass_hold) t = nil;
    if (a.indexed) {
        *ib = pool;
        *ib_off = pool_off;
        *ib_len = S.quad_pool_bytes; // the pool holding the region (indexStart is the region)
    } else {
        *ib = S.quad_pattern;
        *ib_off = 0;
        *ib_len = (uint64_t)S.quad_pattern_quads * 6 * 4;
    }
    *args = abuf;
    *args_off = aoff;
    LogWork("quad-indirect");
    return true;
}

// Indexed draws with a known max_index (INDEX_BUFFER_SIZE) read the indices at or past it as 0,
// as the GPU path's kernel does (quad_list_indices): a quad wholly past it is degenerate, so the
// quads stop at the first one that is.
bool BuildQuadListIndices(const DrawArgs& a, uint32_t count, __strong id<MTLBuffer>* out, size_t* off,
                          uint32_t* out_count) {
    uint32_t quads = count / 4;
    // indices from index_offset that lie before max_index (all of them when max_index is unknown)
    uint32_t avail = count;
    if (a.indexed && a.max_index) {
        avail = a.max_index > a.index_offset ? std::min(count, a.max_index - a.index_offset) : 0;
        quads = std::min(quads, (uint32_t)(((uint64_t)avail + 3) / 4));
    }
    if (quads == 0) return false;
    if (count > (8u << 20)) {
        RLog("quad-count", "quad list with %u vertices rejected", count);
        return false;
    }
    const uint32_t n = quads * 6;
    void* ptr;
    if (!S.arena.Alloc(S.dev, (size_t)n * 4, 16, out, off, &ptr)) return false;
    uint32_t* dst = (uint32_t*)ptr;
    const bool i32 = a.index_type == 1;
    const uint8_t* src = nullptr;
    if (a.indexed) {
        const uint64_t isz = i32 ? 4 : 2;
        const uint64_t addr = a.index_base + (uint64_t)a.index_offset * isz;
        if (!a.index_base || addr >= S.ctx->mem_size || (uint64_t)avail * isz > S.ctx->mem_size - addr)
            return false;
        src = S.ctx->mem_base + addr;
    }
    auto idx = [&](uint32_t i) -> uint32_t {
        if (!src) return i;
        if (i >= avail) return 0;
        return i32 ? ((const uint32_t*)src)[i] : ((const uint16_t*)src)[i];
    };
    for (uint32_t q = 0; q < quads; ++q) {
        const uint32_t v0 = idx(q * 4 + 0), v1 = idx(q * 4 + 1), v2 = idx(q * 4 + 2), v3 = idx(q * 4 + 3);
        dst[q * 6 + 0] = v0;
        dst[q * 6 + 1] = v1;
        dst[q * 6 + 2] = v2;
        dst[q * 6 + 3] = v0;
        dst[q * 6 + 4] = v2;
        dst[q * 6 + 5] = v3;
    }
    *out_count = n;
    return true;
}

bool BuildQuadStripIndices(const DrawArgs& a, uint32_t count, __strong id<MTLBuffer>* out, size_t* off,
                           uint32_t* out_count) {
    if (count < 4) return false;
    uint32_t quads = (count - 2) / 2;
    uint32_t avail = count;
    if (a.indexed && a.max_index) {
        avail = a.max_index > a.index_offset ? std::min(count, a.max_index - a.index_offset) : 0;
        quads = avail >= 4 ? std::min(quads, (avail - 2) / 2) : 0;
    }
    if (quads == 0) return false;
    if (count > (8u << 20)) {
        RLog("quad-strip-count", "quad strip with %u vertices rejected", count);
        return false;
    }
    const uint32_t n = quads * 6;
    void* ptr;
    if (!S.arena.Alloc(S.dev, (size_t)n * 4, 16, out, off, &ptr)) return false;
    uint32_t* dst = (uint32_t*)ptr;
    const bool i32 = a.index_type == 1;
    const uint8_t* src = nullptr;
    if (a.indexed) {
        const uint64_t isz = i32 ? 4 : 2;
        const uint64_t addr = a.index_base + (uint64_t)a.index_offset * isz;
        if (!a.index_base || addr >= S.ctx->mem_size || (uint64_t)avail * isz > S.ctx->mem_size - addr)
            return false;
        src = S.ctx->mem_base + addr;
    }
    auto idx = [&](uint32_t i) -> uint32_t {
        if (!src) return i;
        if (i >= avail) return 0;
        return i32 ? ((const uint32_t*)src)[i] : ((const uint16_t*)src)[i];
    };
    for (uint32_t q = 0; q < quads; ++q) {
        const uint32_t v0 = idx(q * 2 + 0), v1 = idx(q * 2 + 1), v2 = idx(q * 2 + 2), v3 = idx(q * 2 + 3);
        dst[q * 6 + 0] = v0;
        dst[q * 6 + 1] = v1;
        dst[q * 6 + 2] = v3;
        dst[q * 6 + 3] = v0;
        dst[q * 6 + 4] = v3;
        dst[q * 6 + 5] = v2;
    }
    *out_count = n;
    return true;
}

bool BuildTriangleFanIndices(const DrawArgs& a, uint32_t count, __strong id<MTLBuffer>* out, size_t* off,
                             uint32_t* out_count) {
    if (count < 3) return false;
    uint32_t tris = count - 2;
    uint32_t avail = count;
    if (a.indexed && a.max_index) {
        avail = a.max_index > a.index_offset ? std::min(count, a.max_index - a.index_offset) : 0;
        tris = avail >= 3 ? std::min(tris, avail - 2) : 0;
    }
    if (tris == 0 || count > (8u << 20)) return false;
    const uint32_t n = tris * 3;
    void* ptr;
    if (!S.arena.Alloc(S.dev, (size_t)n * 4, 16, out, off, &ptr)) return false;
    uint32_t* dst = (uint32_t*)ptr;
    const bool i32 = a.index_type == 1;
    const uint8_t* src = nullptr;
    if (a.indexed) {
        const uint64_t isz = i32 ? 4 : 2;
        const uint64_t addr = a.index_base + (uint64_t)a.index_offset * isz;
        if (!a.index_base || addr >= S.ctx->mem_size || (uint64_t)avail * isz > S.ctx->mem_size - addr)
            return false;
        src = S.ctx->mem_base + addr;
    }
    auto idx = [&](uint32_t i) -> uint32_t {
        if (!src) return i;
        if (i >= avail) return 0;
        return i32 ? ((const uint32_t*)src)[i] : ((const uint16_t*)src)[i];
    };
    const uint32_t v0 = idx(0);
    for (uint32_t t = 0; t < tris; ++t) {
        dst[t * 3 + 0] = v0;
        dst[t * 3 + 1] = idx(t + 1);
        dst[t * 3 + 2] = idx(t + 2);
    }
    *out_count = n;
    return true;
}

bool BuildLineLoopIndices(const DrawArgs& a, uint32_t count, __strong id<MTLBuffer>* out, size_t* off,
                          uint32_t* out_count) {
    if (count < 2) return false;
    uint32_t avail = count;
    if (a.indexed && a.max_index) {
        avail = a.max_index > a.index_offset ? std::min(count, a.max_index - a.index_offset) : 0;
    }
    if (avail < 2 || count > (8u << 20)) return false;
    const uint32_t n = avail * 2;
    void* ptr;
    if (!S.arena.Alloc(S.dev, (size_t)n * 4, 16, out, off, &ptr)) return false;
    uint32_t* dst = (uint32_t*)ptr;
    const bool i32 = a.index_type == 1;
    const uint8_t* src = nullptr;
    if (a.indexed) {
        const uint64_t isz = i32 ? 4 : 2;
        const uint64_t addr = a.index_base + (uint64_t)a.index_offset * isz;
        if (!a.index_base || addr >= S.ctx->mem_size || (uint64_t)avail * isz > S.ctx->mem_size - addr)
            return false;
        src = S.ctx->mem_base + addr;
    }
    auto idx = [&](uint32_t i) -> uint32_t {
        if (!src) return i;
        if (i >= avail) return 0;
        return i32 ? ((const uint32_t*)src)[i] : ((const uint16_t*)src)[i];
    };
    for (uint32_t i = 0; i < avail; ++i) {
        dst[i * 2 + 0] = idx(i);
        dst[i * 2 + 1] = idx((i + 1) % avail);
    }
    *out_count = n;
    return true;
}

// =====================================================================================
// Fast clear elimination / resolve passes (shadPS4 Rasterizer::FilterDraw)
// =====================================================================================
// A clear writes every byte of the cleared slices of a color target: an exactly known write
// (TextureCache::NoteExactWrite). Only the first slice of the view (base_slice) is credited, which
// is always a subset of what the PS4 clears.
// seq: the command buffer of the CMASK clear, which can precede the draw that resolves it.
void NoteClearedColor(const ColorTarget& c, id<MTLTexture> t, uint64_t seq) {
    if (!c.slice_bytes || !seq) return;
    const uint64_t lo = c.address + (uint64_t)c.base_slice * c.slice_bytes;
    S.tex->NoteExactWrite(c.address, t, lo, lo + c.slice_bytes, seq);
}

// The texture of a color target that is about to be cleared outside a draw.
id<MTLTexture> ColorTextureForClear(const ColorTarget& c) {
    id<MTLTexture> grown_from = nil;
    id<MTLTexture> t = S.tex->GetColorTarget(c, true, true, false, &grown_from);
    if (!t) return nil;
    if (grown_from && BackendHas(kGnmCapCopies, "copy of a grown color array's slices")) {
        EndEncoders();
        EnsureCmd();
        S.be->BeginCopies();
        for (NSUInteger sl = 0; sl < grown_from.arrayLength && sl < t.arrayLength; ++sl)
            S.be->CopyTextureRegion(grown_from, (uint32_t)sl, 0, MTLOriginMake(0, 0, 0),
                                    MTLSizeMake(t.width, t.height, 1), t, (uint32_t)sl, 0, MTLOriginMake(0, 0, 0));
        S.be->EndEncoder();
    }
    RefreshGuestNewer(c.address, t, true); // the clear of a slice keeps the rest
    return t;
}

// A fill of a color target's DCC memory with a clear code is a fast clear of the target. The code
// says the color, and such a target may be sampled without ever being drawn to again, so the clear
// is encoded where the fill is. False: not such a fill.
bool ClearByDccFill(uint64_t addr, uint64_t size, uint32_t code) {
    auto it = S.dcc.find(addr);
    if (it == S.dcc.end()) {
        // The memory may be the DCC of a target not drawn to yet: its T# will tell (ClearUndrawnDcc)
        MTLClearColor color;
        if (!ps4gnm_clear::DccClearColorFor(MTLPixelFormatInvalid, code, 0, 0, &color)) S.dcc_fills.erase(addr);
        else S.dcc_fills[addr] = {size, code};
        return false;
    }
    if (!S.tex) return false;
    const ColorTarget c = it->second;
    const uint64_t dcc_slice = c.slice_bytes / 256; // one DCC byte per 256 bytes of color
    if (!dcc_slice || size < dcc_slice) return false;
    ClearReq clr;
    if (!ps4gnm_clear::DccClearColorFor((MTLPixelFormat)c.mtl_format, code, c.clear_word0, c.clear_word1,
                                        &clr.color_value[0]))
        return false;
    FlushPendingTess();
    FlushDeferredHleCopies();
    id<MTLTexture> t = ColorTextureForClear(c);
    if (!t) return false;
    clr.color[0] = true;
    // the fill starts at the DCC base: it covers the array from its first slice
    const uint32_t slices = t.textureType == MTLTextureType2DArray
                                ? (uint32_t)std::min<uint64_t>(size / dcc_slice, t.arrayLength)
                                : 1u;
    for (uint32_t sl = 0; sl < slices; ++sl) {
        PassKey k;
        k.color[0] = t;
        k.color_slice[0] = sl;
        id<MTLTexture> hold[9] = {t};
        if (!BeginPass(k, clr, hold, false)) return false;
        EndEncoders();
    }
    if (c.base_slice < slices) NoteClearedColor(c, t, S.committed_seq + 1);
    S.pending = true;
    LogWork("dcc-fast-clear");
    return true;
}

// A sampled image with DCC that was filled with a clear code before anything was drawn to the
// surface: its memory holds no pixels, the GPU reads the clear color. The target is made and cleared
// here; from then on its fills are seen as they come (ClearByDccFill).
void ClearUndrawnDcc(const ImageDesc& img) {
    if (S.dcc_fills.empty() || !(img.raw[6] >> 21 & 1)) return;
    auto it = S.dcc_fills.find((uint64_t)img.raw[7] << 8);
    ColorTarget c;
    if (it == S.dcc_fills.end() || S.tex->OverlapsGpuTexture(img.address, 1) || !DccTargetOfImage(img, &c)) return;
    const auto fill = it->second;
    const uint64_t addr = it->first;
    S.dcc_fills.erase(it);
    RegisterDcc(c);
    ClearByDccFill(addr, fill.size, fill.code);
}

void EliminateFastClear(const RenderState& rs) {
    FlushPendingTess();
    const ColorTarget& c = rs.color[0];
    if (!c.bound || !c.fast_clear) return;
    RegisterMeta(c.cmask_address);
    uint64_t clear_seq = 0;
    const uint32_t cmask_slice = std::min<uint32_t>(c.base_slice, 63);
    const uint64_t cmask_sb = CmaskSliceBytesOf(c);
    if (!TakeMetaCleared(c.cmask_address, &clear_seq, cmask_slice, cmask_sb)) return;
    id<MTLTexture> t = ColorTextureForClear(c);
    if (!t) return;
    ClearReq clr;
    if (!ClearColorFor(t.pixelFormat, c.clear_word0, c.clear_word1, &clr.color_value[0])) {
        RLog("clear-fmt", "fast clear: unsupported format %lu", (unsigned long)t.pixelFormat);
        return;
    }
    clr.color[0] = true;
    NoteClearedColor(c, t, clear_seq);
    const uint32_t slice_end = t.textureType == MTLTextureType2DArray
                                   ? std::min<uint32_t>(c.num_slices, (uint32_t)t.arrayLength)
                                   : (c.base_slice + 1u);
    for (uint32_t sl = c.base_slice; sl < slice_end; ++sl) {
        if (sl > c.base_slice) TakeMetaCleared(c.cmask_address, nullptr, std::min<uint32_t>(sl, 63), cmask_sb);
        PassKey k;
        k.color[0] = t;
        k.color_slice[0] = t.textureType == MTLTextureType2DArray
                               ? std::min<uint32_t>(sl, (uint32_t)t.arrayLength - 1)
                               : 0;
        id<MTLTexture> hold[9] = {t};
        BeginPass(k, clr, hold, false);
        EndEncoders();
    }
    S.pending = true;
    LogWork("fast-clear-elim");
}

void ResolvePass(const RenderState& rs) {
    FlushPendingTess();
    const ColorTarget& src = rs.color[0];
    const ColorTarget& dst = rs.color[1];
    if (!src.bound || !dst.bound) return;
    id<MTLTexture> s = S.tex->GetColorTarget(src, true, false); // read by the resolve
    id<MTLTexture> d = S.tex->GetColorTarget(dst);
    if (!s || !d) return;
    RefreshGuestNewer(src.address, s, false);
    RefreshGuestNewer(dst.address, d, true);
    EndEncoders();
    EnsureCmd();
    if (s.sampleCount > 1 && d.sampleCount == 1 && s.pixelFormat == d.pixelFormat) {
        GnmPassDesc pd;
        pd.color[0] = {s, d, 0, GnmLoad::Load, GnmStore::MultisampleResolve};
        if (S.be->BeginRender(pd)) S.be->EndEncoder();
    } else if (s.sampleCount == d.sampleCount && s.pixelFormat == d.pixelFormat) {
        if (!BackendHas(kGnmCapCopies, "resolve by copy")) return;
        S.be->BeginCopies();
        S.be->CopyTextureRegion(s, 0, 0, MTLOriginMake(0, 0, 0),
                                MTLSizeMake(std::min(s.width, d.width), std::min(s.height, d.height), 1), d, 0, 0,
                                MTLOriginMake(0, 0, 0));
        S.be->EndEncoder();
    } else {
        RLog("resolve", "resolve between incompatible targets skipped");
        return;
    }
    S.pending = true;
    LogWork("resolve");
}

void DepthDecompressCopy(const DepthTarget& db) {
    FlushPendingTess();
    if (!db.bound || !db.z_read_address || !db.z_write_address || db.z_read_address == db.z_write_address) return;
    if (!BackendHas(kGnmCapCopies, "DB depth decompress copy")) return;
    id<MTLTexture> src = nil, dst = nil;
    int kind = 0;
    if (!S.tex->CloneGpuTexture(db.z_read_address, db.z_write_address, db.slice_bytes, &src, &dst, &kind)) return;
    EndEncoders();
    EnsureCmd();
    S.be->BeginCopies();
    S.be->CopyTexture(src, dst);
    S.be->EndEncoder();
    S.pending = true;
    if (kind == 2) BumpDepthVersion(dst);
    if (db.stencil_write_address) S.stencil_to_z[db.stencil_write_address] = db.z_write_address;
    LogWork("db-decompress-copy");
}

bool WriteTexturePng(id<MTLTexture> t, const char* path) {
    std::vector<uint8_t> px;
    if (!S.tex->ReadTextureBGRA8(t, DataFormat::FormatInvalid, NumberFormat::Unorm, CompMapping{}, &px)) return false;
    const size_t w = t.width, h = t.height;
    CGColorSpaceRef cs = CGColorSpaceCreateDeviceRGB();
    CGContextRef bc = CGBitmapContextCreate(px.data(), w, h, 8, w * 4, cs, kCGImageAlphaNoneSkipFirst | kCGBitmapByteOrder32Little);
    CGImageRef img = bc ? CGBitmapContextCreateImage(bc) : NULL;
    bool ok = false;
    if (img) {
        CGImageDestinationRef dst = CGImageDestinationCreateWithURL(
            (__bridge CFURLRef)[NSURL fileURLWithPath:[NSString stringWithUTF8String:path]], CFSTR("public.png"), 1, NULL);
        if (dst) {
            CGImageDestinationAddImage(dst, img, NULL);
            ok = CGImageDestinationFinalize(dst);
            CFRelease(dst);
        }
        CGImageRelease(img);
    }
    if (bc) CGContextRelease(bc);
    CGColorSpaceRelease(cs);
    return ok;
}

// PS4_GNM_DUMP_DRAWS=<submit>: after every draw/dispatch of that submit, write the bound
// color target 0 (draws) as PNG (slow; debugging).
// Present whose draws / render targets were requested at runtime (PS4_PAD_CTL "dumpdraws" /
// "dumprt" debug commands, see g_ps4_gnm_dump_request), UINT64_MAX = none.
static uint64_t s_req_draws_present = UINT64_MAX, s_req_rt_present = UINT64_MAX;

void DumpAfterWork(id<MTLTexture> rt, const char* what) {
    static const char* env = getenv("PS4_GNM_DUMP_DRAWS");
    static const char* dir = getenv("PS4_SCREENSHOT_DIR");
    if (!dir || !rt) return;
    const bool requested = S.present_idx == s_req_draws_present;
    if (!env && !requested) return;
    if (!requested) {
        const bool by_present = env[0] == 'p';
        const uint64_t first = strtoull(env + (by_present ? 1 : 0), nullptr, 0);
        const char* c = strchr(env, ':');
        const uint64_t count = c ? strtoull(c + 1, nullptr, 0) : 1;
        const uint64_t idx = by_present ? S.present_idx : S.submit_idx;
        if (idx < first || idx >= first + count) return;
    }
    static int n = 0;
    Commit();
    WaitAll();
    char path[1024];
    snprintf(path, sizeof(path), "%s/draw_%llu_%03d_%s.png", dir, (unsigned long long)S.submit_idx, n++, what);
    if (!WriteTexturePng(rt, path)) fprintf(stderr, "[gnm-draw] dump draw: cannot write %s\n", path);
}

// PS4_GNM_DUMP_RT=<present index>: write every GPU color target as PNG (debugging)
// traced indirect draws: argument address and a label, printed with their final arguments
// when the targets are dumped (after the GPU finished the frame)
static std::vector<std::pair<uint64_t, std::string>> s_traced_indirect;
// vertex-like streams (stride 32) bound by traced work; their first vertices are printed with
// the dumped targets (PS4_GNM_DUMP_RT after the traced present)
static std::set<uint64_t> s_traced_streams;
void TraceVertexStream(uint64_t addr) { s_traced_streams.insert(addr); }

void DumpTargets(uint64_t present_idx) {
    static const char* env = getenv("PS4_GNM_DUMP_RT");
    static const char* dir = getenv("PS4_SCREENSHOT_DIR");
    if (const int req = g_ps4_gnm_dump_request) {
        g_ps4_gnm_dump_request = 0;
        if (req & 1) s_req_rt_present = present_idx + 1;
        if (req & 2) s_req_draws_present = present_idx + 1;
        if (req & 4) { // trace the work of the next present (like PS4_GNM_TRACE=p<next>:1)
            S.trace_by_present = true;
            S.trace_start = present_idx + 1;
            S.trace_count = 1;
        }
    }
    if (!dir || (present_idx != s_req_rt_present && (!env || strtoull(env, nullptr, 0) != present_idx))) return;
    Commit();
    WaitAll();
    for (const auto& [addr, what] : s_traced_indirect) {
        uint32_t a[5] = {};
        ReadGuest(S.ctx, addr, a, sizeof(a));
        fprintf(stderr, "[gnm-draw] indirect args 0x%llx %s: count %u inst %u first %u base %u start %u\n",
                (unsigned long long)addr, what.c_str(), a[0], a[1], a[2], a[3], a[4]);
    }
    s_traced_indirect.clear();
    for (uint64_t a : s_traced_streams) {
        float f[16] = {};
        ReadGuest(S.ctx, a, f, sizeof(f));
        fprintf(stderr, "[gnm-draw] stream 0x%llx: v0 (%g %g %g | %g %g %g %g %g) v1 (%g %g %g | %g %g %g %g %g)\n",
                (unsigned long long)a, f[0], f[1], f[2], f[3], f[4], f[5], f[6], f[7], f[8], f[9], f[10], f[11], f[12],
                f[13], f[14], f[15]);
    }
    s_traced_streams.clear();
    // PS4_GNM_DUMP_MEM=<addr>:<bytes>[,<addr>:<bytes>...]: print guest memory as floats (debugging)
    if (const char* dm = getenv("PS4_GNM_DUMP_MEM")) {
        for (const char* c = dm; c && *c;) {
            char* e = nullptr;
            const uint64_t a = strtoull(c, &e, 0);
            const uint64_t n = (e && *e == ':') ? strtoull(e + 1, &e, 0) : 64;
            std::vector<uint32_t> w((n + 3) / 4);
            ReadGuest(S.ctx, a, w.data(), w.size() * 4);
            for (size_t k = 0; k < w.size(); k += 8) {
                fprintf(stderr, "[gnm-mem] 0x%llx:", (unsigned long long)(a + k * 4));
                for (size_t j = k; j < k + 8 && j < w.size(); ++j) fprintf(stderr, " %08x(%g)", w[j], AsF(w[j]));
                fprintf(stderr, "\n");
            }
            c = (e && *e == ',') ? e + 1 : nullptr;
        }
    }
    TextureCache* tc = S.tex;
    tc->ForEachGpuTexture(^(uint64_t addr, int kind, id<MTLTexture> t) {
        if (t.sampleCount > 1) return;
        if (kind != 1 && (t.pixelFormat == MTLPixelFormatDepth16Unorm || t.pixelFormat == MTLPixelFormatDepth32Float ||
                          t.pixelFormat == MTLPixelFormatDepth32Float_Stencil8)) {
            // depth targets as grayscale, normalized to their value range
            const size_t w = t.width, h = t.height;
            const bool d16 = t.pixelFormat == MTLPixelFormatDepth16Unorm;
            const size_t bpp = d16 ? 2 : 4;
            std::vector<uint8_t> raw; // level 0 / slice 0 of the depth plane come first (ReadRaw)
            if (!tc->ReadRaw(t, &raw) || raw.size() < w * h * bpp) {
                fprintf(stderr, "[gnm-draw] dump: cannot read depth 0x%llx fmt %lu\n", (unsigned long long)addr,
                        (unsigned long)t.pixelFormat);
                return;
            }
            std::vector<float> v(w * h);
            for (size_t i = 0; i < w * h; ++i)
                v[i] = d16 ? ((const uint16_t*)raw.data())[i] / 65535.f : ((const float*)raw.data())[i];
            float lo = 1e30f, hi = -1e30f;
            size_t n1 = 0, n0 = 0;
            for (float f : v) {
                lo = std::min(lo, f), hi = std::max(hi, f);
                n1 += f >= 1.f;
                n0 += f <= 0.f;
            }
            fprintf(stderr, "[gnm-draw] dump depth 0x%llx kind %d type %lu layers %lu %zux%zu fmt %lu: min %g max %g, %.1f%% at 1, %.1f%% at 0\n",
                    (unsigned long long)addr, kind, (unsigned long)t.textureType, (unsigned long)t.arrayLength, w, h, (unsigned long)t.pixelFormat, lo, hi, 100.0 * n1 / v.size(),
                    100.0 * n0 / v.size());
            std::vector<uint8_t> g(w * h);
            const float sc = hi > lo ? 255.f / (hi - lo) : 0.f;
            for (size_t i = 0; i < w * h; ++i) g[i] = (uint8_t)((v[i] - lo) * sc);
            CGColorSpaceRef cs = CGColorSpaceCreateDeviceGray();
            CGContextRef bc = CGBitmapContextCreate(g.data(), w, h, 8, w, cs, kCGImageAlphaNone);
            CGImageRef img = bc ? CGBitmapContextCreateImage(bc) : NULL;
            if (img) {
                NSString* path = [NSString stringWithFormat:@"%s/depth_%llu_%llx_%zux%zu.png", dir,
                                                            (unsigned long long)present_idx, (unsigned long long)addr, w, h];
                CGImageDestinationRef dst = CGImageDestinationCreateWithURL(
                    (__bridge CFURLRef)[NSURL fileURLWithPath:path], CFSTR("public.png"), 1, NULL);
                if (dst) {
                    CGImageDestinationAddImage(dst, img, NULL);
                    CGImageDestinationFinalize(dst);
                    CFRelease(dst);
                }
                CGImageRelease(img);
            }
            if (bc) CGContextRelease(bc);
            CGColorSpaceRelease(cs);
            return;
        }
        if (kind != 1) return;
        std::vector<uint8_t> px;
        if (!tc->ReadTextureBGRA8(t, DataFormat::FormatInvalid, NumberFormat::Unorm, CompMapping{}, &px)) {
            // integer formats: write the raw texels (rt_<present>_<addr>_f<fmt>_<w>x<h>_<bpp>.raw)
            size_t bpp = 0;
            switch (t.pixelFormat) {
            case MTLPixelFormatR8Uint: bpp = 1; break;
            case MTLPixelFormatR16Uint: case MTLPixelFormatRG8Uint: bpp = 2; break;
            case MTLPixelFormatR32Uint: case MTLPixelFormatRG16Uint: case MTLPixelFormatRGBA8Uint: bpp = 4; break;
            case MTLPixelFormatRG32Uint: case MTLPixelFormatRGBA16Uint: case MTLPixelFormatRG32Float: bpp = 8; break;
            case MTLPixelFormatR32Float: bpp = 4; break;
            case MTLPixelFormatRGBA32Uint: case MTLPixelFormatRGBA32Float: bpp = 16; break;
            default: break;
            }
            if (!bpp || t.textureType != MTLTextureType2D) {
                fprintf(stderr, "[gnm-draw] dump: cannot read 0x%llx fmt %lu\n", (unsigned long long)addr, (unsigned long)t.pixelFormat);
                return;
            }
            const size_t w = t.width, h = t.height;
            std::vector<uint8_t> raw; // level 0 / slice 0 come first in ReadRaw's layout
            if (!tc->ReadRaw(t, &raw) || raw.size() < w * h * bpp) {
                fprintf(stderr, "[gnm-draw] dump: cannot read 0x%llx fmt %lu\n", (unsigned long long)addr, (unsigned long)t.pixelFormat);
                return;
            }
            char path[1024];
            snprintf(path, sizeof(path), "%s/rt_%llu_%llx_f%lu_%zux%zu_%zu.raw", dir, (unsigned long long)present_idx,
                     (unsigned long long)addr, (unsigned long)t.pixelFormat, w, h, bpp);
            if (FILE* f = fopen(path, "wb")) {
                fwrite(raw.data(), 1, w * h * bpp, f);
                fclose(f);
            }
            return;
        }
        const size_t w = t.width, h = t.height;
        CGColorSpaceRef cs = CGColorSpaceCreateDeviceRGB();
        CGContextRef bc = CGBitmapContextCreate(px.data(), w, h, 8, w * 4, cs,
                                                kCGImageAlphaNoneSkipFirst | kCGBitmapByteOrder32Little);
        CGImageRef img = bc ? CGBitmapContextCreateImage(bc) : NULL;
        if (img) {
            NSString* path = [NSString stringWithFormat:@"%s/rt_%llu_%llx_f%lu_%zux%zu.png", dir,
                                                        (unsigned long long)present_idx, (unsigned long long)addr,
                                                        (unsigned long)t.pixelFormat, w, h];
            CGImageDestinationRef dst = CGImageDestinationCreateWithURL((__bridge CFURLRef)[NSURL fileURLWithPath:path],
                                                                        CFSTR("public.png"), 1, NULL);
            if (dst) {
                CGImageDestinationAddImage(dst, img, NULL);
                CGImageDestinationFinalize(dst);
                CFRelease(dst);
            }
            CGImageRelease(img);
        }
        if (bc) CGContextRelease(bc);
        CGColorSpaceRelease(cs);
    });
    fprintf(stderr, "[gnm-draw] dumped render targets of present %llu\n", (unsigned long long)present_idx);
    if (const char* peek = getenv("PS4_GNM_PEEK")) { // hex address: print 16 floats there
        const uint64_t a = strtoull(peek, nullptr, 16);
        float f[16];
        if (ReadGuest(S.ctx, a, f, sizeof(f))) {
            fprintf(stderr, "[gnm-draw] peek 0x%llx:", (unsigned long long)a);
            for (float v : f) fprintf(stderr, " %g", v);
            fprintf(stderr, "\n");
        }
    }
}

bool ShouldTrace() {
    const uint64_t idx = S.trace_by_present ? S.present_idx : S.submit_idx;
    return S.trace_count && idx >= S.trace_start && idx < S.trace_start + S.trace_count;
}

} // namespace

// =====================================================================================
// Public API
// =====================================================================================
// The residency of the textures the texture cache and the presenter create (Metal 4; Metal 3's
// MakeResident / Evict do nothing). A texture let go now may still be used by the open command
// buffer: it leaves its set once that seq (committed + 1) completed. committed_seq is read without
// fence_mu: these run on the encoder thread, its only writer (the presenter's hooks too: the
// renderer creates slot and held textures from Present). The texture cache's hooks are checked: one
// on a thread that does not hold the encoder's state (encq::Locked) is FATAL, as its committed_seq
// read would race. The presenter's hooks run wherever its public functions are called (the
// renderer's Present; tests/host/gnm_submit_flip_nonblocking_test.mm takes a slot from its own
// thread): they read committed_seq under fence_mu instead. After ReleaseBackend there is no
// residency left to keep.
ps4gnm::ReplayBackend* g_replay = nullptr; // PS4_GNM_REPLAY: S.be, as what it is. Encoder state.
void RequireEncoderState(const char* hook) {
    if (encq::t_depth > 0) return;
    fprintf(stderr, "[gnm-draw] FATAL: texture hook %s on a thread that does not hold the encoder's state\n", hook);
    abort();
}
void ResidentTexture(void*, id<MTLTexture> t) {
    RequireEncoderState("created");
    if (S.be) S.be->MakeResident(t, GnmResidencyClass::Texture);
}
void ReleasedTexture(void*, id<MTLTexture> t) {
    RequireEncoderState("released");
    if (S.be) S.be->Evict(t, OpenSeqMax());
}
void ScreenTextureCreated(void*, void* t) {
    if (GnmBackend* be = g_hook_be.load(std::memory_order_acquire))
        be->MakeResident((__bridge id<MTLTexture>)t, GnmResidencyClass::Texture);
}
void ScreenTextureReleased(void*, void* t) {
    GnmBackend* be = g_hook_be.load(std::memory_order_acquire);
    if (!be) return;
    uint64_t committed;
    {
        std::lock_guard<std::mutex> lk(S.fence_mu);
        committed = S.committed_seq;
    }
    be->Evict((__bridge id<MTLTexture>)t, committed + 1); // a seq not yet committed may use it
}

// TextureCache alias copies (GpuCopyHook): in the upload command buffer, which runs after every
// committed seq and before the open one, as the cache's own command buffer did on Metal 3's queue
// (on Metal 4 the cache's queue is not the renderer's: the copy would not be ordered with its work).
void AliasCopy(void*, id<MTLTexture> src, id<MTLTexture> dst, MTLSize size) {
    if (S.be->Target() == GnmCmdTarget::Main && S.be->OpenEncoder() == GnmEncoder::None) {
        EndEncoders();
        EnsureCmd();
        S.be->BeginCopies();
        if (src.width == dst.width && src.height == dst.height && src.depth == dst.depth &&
            src.arrayLength == dst.arrayLength && src.mipmapLevelCount == dst.mipmapLevelCount) {
            S.be->CopyTexture(src, dst);
        } else {
            S.be->CopyTextureRegion(src, 0, 0, MTLOriginMake(0, 0, 0), size, dst, 0, 0, MTLOriginMake(0, 0, 0));
        }
        S.be->EndEncoder();
        S.pending = true;
        return;
    }
    UploadTargetScope on_upload;
    if (S.be->OpenEncoder() != GnmEncoder::None) S.be->EndEncoder();
    S.be->BeginCopies();
    if (src.width == dst.width && src.height == dst.height && src.depth == dst.depth &&
        src.arrayLength == dst.arrayLength && src.mipmapLevelCount == dst.mipmapLevelCount) {
        S.be->CopyTexture(src, dst);
    } else {
        S.be->CopyTextureRegion(src, 0, 0, MTLOriginMake(0, 0, 0), size, dst, 0, 0, MTLOriginMake(0, 0, 0));
    }
    S.be->EndEncoder();
}

// A layered color target sampled as a volume (TextureCache::PrepareVolume): after the encoded writes
// of its layers, like PreserveTexture.
void LayersToVolume(void*, id<MTLTexture> src, id<MTLTexture> dst) {
    RequireMainTarget("volume copy");
    EndEncoders();
    EnsureCmd();
    S.be->BeginCopies();
    for (uint32_t z = 0; z < dst.depth; ++z)
        S.be->CopyTextureRegion(src, z, 0, MTLOriginMake(0, 0, 0), MTLSizeMake(dst.width, dst.height, 1), dst, 0, 0,
                                MTLOriginMake(0, 0, z));
    S.be->EndEncoder();
    S.pending = true;
}

// A volume drawn to layer by layer (TextureCache::VolumeToLayersLocked), after its encoded stores.
void VolumeToLayers(void*, id<MTLTexture> src, id<MTLTexture> dst, uint32_t layers) {
    RequireMainTarget("volume layer copy");
    EndEncoders();
    EnsureCmd();
    S.be->BeginCopies();
    for (uint32_t z = 0; z < layers; ++z)
        S.be->CopyTextureRegion(src, 0, 0, MTLOriginMake(0, 0, z), MTLSizeMake(dst.width, dst.height, 1), dst, z, 0,
                                MTLOriginMake(0, 0, 0));
    S.be->EndEncoder();
    S.pending = true;
}

// Lazy usage upgrades replace the producer's texture. Copy after its encoded writes on Main,
// rather than on Upload (which executes before all of the open Main command buffer).
// Called with the cache lock held, so this must not perform texture-cache lookups.
void PreserveTexture(void*, id<MTLTexture> src, id<MTLTexture> dst, MTLSize) {
    RequireMainTarget("texture usage preservation");
    EndEncoders();
    EnsureCmd();
    S.be->BeginCopies();
    S.be->CopyTexture(src, dst);
    S.be->EndEncoder();
    S.pending = true;
}

void ReleaseBackend();

bool Init(GuestContext* ctx) {
    if (S.init_tried) return S.enabled.load(std::memory_order_acquire);
    S.init_tried = true;
    g_gpu_opt.Init(getenv("PS4_GNM_GPU_OPT"), getenv("PS4_GNM_GPU_AB"));
    const char* e = getenv("PS4_GNM_METAL_DRAW");
    if (e && strcmp(e, "0") == 0) {
        fprintf(stderr, "[gnm-draw] GPU rendering disabled (PS4_GNM_METAL_DRAW=0)\n");
        return false;
    }
    if (!ctx || !ctx->mem_base) return false;
    if (const char* b = getenv("PS4_GNM_COMPUTE_BATCH")) {
        if (strcmp(b, "0") && strcmp(b, "1")) {
            fprintf(stderr, "[gnm-draw] FATAL: PS4_GNM_COMPUTE_BATCH=%s (0: commit every compute submission at "
                            "once, 1 or unset: batched compute commits)\n", b);
            abort();
        }
        g_compute_batch = b[0] == '1';
        if (!g_compute_batch) fprintf(stderr, "[gnm-draw] batched compute commits off (PS4_GNM_COMPUTE_BATCH=0)\n");
    }
    if (const char* a = getenv("PS4_GNM_ASYNC_COMPUTE")) {
        if (strcmp(a, "0") && strcmp(a, "1")) {
            fprintf(stderr, "[gnm-draw] FATAL: PS4_GNM_ASYNC_COMPUTE=%s (1: eligible compute-ring work on its own "
                            "command queue, 0 or unset: one queue)\n", a);
            abort();
        }
        g_async_compute = a[0] == '1';
    }
    GuestContext* proc = ctx->process_ctx ? ctx->process_ctx : ctx;
    S.ctx = proc;
    // ReadGuest is a bounds-checked copy from mem_base: let the recompiler read directly
    // (pointer walks of resource tables run for every draw); not while tracing the reads
    if (!getenv("PS4_GNM_TRACE_BUFS")) gcn_set_direct_guest_memory(ReadGuest, proc, proc->mem_base, proc->mem_size);
    // the unused records of T# tables hold data that is no T#: an entry starting at an unmapped
    // address is unbound (Uncharted 4's light records: floats decoding to 1D textures at
    // 0x3f2b800000 and the like, each a new shader permutation otherwise)
    // A process without a VM extent list (a harness that sets up guest memory by itself) has no
    // mapping to consult: every address counts as mapped there.
    if (proc->vm_extents) {
        gcn_set_image_address_check(GuestAddressMapped, proc);
        g_address_check = true;
    }
    @autoreleasepool {
        S.dev = (__bridge id<MTLDevice>)ps4_metal_screen_get_device();
        if (!S.dev) S.dev = MTLCreateSystemDefaultDevice();
        // New shaders and pipelines are built in the background and draws using them are
        // skipped until they are ready (building them inline stalls for seconds when an area
        // is entered for the first time). Shaders and pipelines seen in an earlier session are
        // cheap to rebuild and are built inline, so work the game renders only once (e.g. its
        // static shadow cache) is not lost once the caches are warm. PS4_GNM_SYNC_COMPILE=1
        // builds everything inline.
        S.async_compile = getenv("PS4_GNM_SYNC_COMPILE") == nullptr;
        if (!S.dev) return false;
        // Compute kernels compile in the background and their dispatches wait for them on the
        // encoder thread (ps4_gnm_kernel_compile.h); PS4_GNM_SYNC_KERNELS=1 (or
        // PS4_GNM_SYNC_COMPILE=1) compiles them on the CP thread as before.
        if (S.async_compile && !getenv("PS4_GNM_SYNC_KERNELS"))
        {
            // PS4_GNM_KERNEL_COMPILES: compiles at once (default 4)
            const char* e = getenv("PS4_GNM_KERNEL_COMPILES");
            const int n = e ? atoi(e) : 0;
            S.kernels = std::make_unique<ps4gnm_kernels::Compiler>(S.dev, CompileOptions,
                                                                   n > 0 && n <= 64 ? (unsigned)n : 4u);
        }
        StartGpuMemSampler(proc->mem_size);
        {
            const char *env = getenv("PS4_GNM_METAL");
            const char *setting = ps4_host_setting_metal() == 4 ? "4"
                                : ps4_host_setting_metal() == 3 ? "3" : nullptr;
            const char *choice = (env && *env) ? env : setting;
            const bool only_clears = getenv("PS4_GNM_MTL4_ONLY_CLEARS") && !strcmp(getenv("PS4_GNM_MTL4_ONLY_CLEARS"), "1");
            const GnmBackendChoice ch = ChooseBackend(choice, [S.dev supportsFamily:MTLGPUFamilyMetal4],
                                                      kMetal4BackendCaps, only_clears, DefaultPrefersMetal4());
            if (!ch.ok) {
                fprintf(stderr, "[gnm-draw] FATAL: %s\n", ch.why.c_str());
                ps4_host_quit(2);
            }
            {
                std::unique_ptr<GnmBackend> made =
                    ch.kind == GnmBackendKind::Metal4 ? MakeMetal4Backend() : MakeMetal3Backend();
                if (const char* v = getenv("PS4_GNM_REPLAY"); v && !strcmp(v, "1")) {
                    if (ch.kind == GnmBackendKind::Metal4) {
                        g_replay = new ps4gnm::ReplayBackend(std::move(made), [] { return encq::t_depth > 0; });
                        made.reset(g_replay);
                        fprintf(stderr, "[gnm-draw] Metal calls on a replay thread (PS4_GNM_REPLAY=1)\n");
                    } else {
                        fprintf(stderr, "[gnm-draw] PS4_GNM_REPLAY is Metal 4 only; ignored\n");
                    }
                }
                S.be.reset(made.release());
            }
            std::string why;
            if (!S.be->Init(S.dev, &why)) {
                fprintf(stderr, "[gnm-draw] FATAL: the %s backend did not start: %s\n", BackendName(ch.kind), why.c_str());
                ps4_host_quit(2);
            }
            fprintf(stderr, "[gnm-draw] backend %s (%s)\n", BackendName(S.be->Kind()), ch.why.c_str());
            g_alias.on = S.be->Kind() == GnmBackendKind::Metal3;
            if (g_async_compute && !BackendHas(kGnmCapAsyncCompute)) {
                fprintf(stderr, "[gnm-draw] asynchronous compute requested (PS4_GNM_ASYNC_COMPUTE=1); the %s backend has "
                                "no second queue: every queue on the main one\n", BackendName(S.be->Kind()));
                g_async_compute = false;
            }
            if (g_async_compute) {
                S.async.main_ev = [S.dev newSharedEvent];
                S.async.async_ev = [S.dev newSharedEvent];
                S.async.main_ev.label = @"gnm main generations";
                S.async.async_ev.label = @"gnm async compute generations";
                fprintf(stderr, "[gnm-draw] asynchronous compute on (PS4_GNM_ASYNC_COMPUTE=1): eligible compute-ring "
                                "work on its own command queue\n");
            }
            if (g_alias.on) S.be->SetBeforeCommand(FlushAliasOrders, nullptr);
            S.be->SetBeforeRenderEnd([](void*) { FlushLater(); }, nullptr);
            // before S and this file's globals are destroyed (see ReleaseBackend)
            atexit(ReleaseBackend);
            // the upload arena's chunks are resident from creation until their release
            S.arena.on_new = [](id<MTLBuffer> b) { if (S.be) S.be->MakeResident(b, GnmResidencyClass::Guest); };
            S.arena.on_drop = [](id<MTLBuffer> b) { if (S.be) S.be->Evict(b, OpenSeqMax()); };
            // from CommitDoneFn (a Metal completion thread): through g_hook_be, not S.be
            S.arena.on_retired = [](id<MTLBuffer> b, uint64_t seq) {
                if (GnmBackend* be = g_hook_be.load(std::memory_order_acquire)) be->Evict(b, seq);
            };
            g_hook_be.store(S.be.get(), std::memory_order_release);
            const bool metal4 = S.be->Kind() == GnmBackendKind::Metal4;
            g_backend_metal4.store(metal4, std::memory_order_relaxed);
            g_only_clears = only_clears && metal4;
            g_encoder_status = getenv("PS4_GNM_ENCODER_STATUS") != nullptr && !metal4;
            if (metal4 && getenv("PS4_GNM_ENCODER_STATUS"))
                fprintf(stderr, "[gnm-draw] PS4_GNM_ENCODER_STATUS is Metal 3 only (Metal 4 has no per-encoder "
                                "status); ignored. Bisect with PS4_GNM_COMMIT_EACH=1 instead\n");
        }
        // guest memory dispatch tickets (GmSync); the listener runs on its own serial queue
        g_gms.ev = [S.dev newSharedEvent];
        g_gms.listener = [[MTLSharedEventListener alloc]
            initWithDispatchQueue:dispatch_queue_create("gnm.guest-memory", dispatch_queue_attr_make_with_qos_class(
                                                                                  DISPATCH_QUEUE_SERIAL,
                                                                                  QOS_CLASS_USER_INTERACTIVE, 0))];
        S.tex = new TextureCache(S.dev, S.be->SideQueue(), proc->mem_base, proc->mem_size);
        S.tex->SetHooks(TextureCache::TextureHooks{nullptr, ResidentTexture, ReleasedTexture});
        S.tex->SetGpuCopyHook(TextureCache::GpuCopyHook{nullptr, AliasCopy, PreserveTexture, LayersToVolume, VolumeToLayers});
        if (ps4_metal_screen_get_device()) { // not under the replay: it never presents
            ps4_metal_screen_set_texture_hooks(ScreenTextureCreated, ScreenTextureReleased, nullptr);
            // the performance overlay names the backend
            ps4_metal_screen_set_backend_label(S.be->Kind() == GnmBackendKind::Metal4 ? "Metal 4" : "Metal 3");
            // the notice of shader compiles in the window's corner
            ps4_metal_screen_set_compile_source([](ps4_compile_counts* out) {
                const auto& st = ps4gnm_compile::g_status;
                out->in_flight = st.in_flight.load(std::memory_order_relaxed);
                out->warm_total = st.warm_total.load(std::memory_order_relaxed);
                out->warm_done = st.warm_done.load(std::memory_order_relaxed);
                out->draws_waiting = st.draws_waiting.load(std::memory_order_relaxed);
            });
        }
        g_mem_tex.store(S.tex, std::memory_order_release);
        S.dummy = [S.dev newBufferWithLength:65536 options:MTLResourceStorageModeShared];
        S.gds = (uint8_t*)mmap(nullptr, 0x10000, PROT_READ | PROT_WRITE, MAP_ANON | MAP_PRIVATE, -1, 0);
        if (S.gds == MAP_FAILED) S.gds = nullptr;
        if (S.gds)
            S.gds_buf = [S.dev newBufferWithBytesNoCopy:S.gds length:0x10000
                                                options:MTLResourceStorageModeShared deallocator:nil];
        if (!S.gds_buf) S.gds_buf = S.dummy;
        S.be->MakeResident(S.dummy, GnmResidencyClass::Builtin);
        if (S.gds_buf != S.dummy) S.be->MakeResident(S.gds_buf, GnmResidencyClass::Builtin);
        gcn_profile_default_metal(&S.profile);
        // per-vertex PS parameters through the triangle expansion (VertexParamShaders)
        S.profile.supports_expanded_vertex_params = true;
        S.profile.needs_sampler_lod_bias = !SamplerAppliesLodBias(S.dev);
        if (S.profile.needs_sampler_lod_bias)
            fprintf(stderr, "[gnm-draw] the GPU ignores the sampler LOD bias: the shaders apply it\n");
        // PS4_GNM_QUIT_AFTER_S=<s> (benchmarks): quit through the normal quit path after <s>
        // seconds, so the caches are saved as when the player quits (a killed process loses the
        // pipeline archive additions since its last save).
        if (const char* q = getenv("PS4_GNM_QUIT_AFTER_S"); q && atof(q) > 0) {
            const double secs = atof(q);
            dispatch_after(dispatch_time(DISPATCH_TIME_NOW, (int64_t)(secs * NSEC_PER_SEC)),
                           dispatch_get_global_queue(QOS_CLASS_USER_INITIATED, 0), ^{
                               fprintf(stderr, "[gnm-draw] PS4_GNM_QUIT_AFTER_S: quitting after %.0f s\n", secs);
                               PrintCompileStats();
                               ps4_host_quit(0);
                           });
        }
        // These change what is translated (the profile is part of the shader caches' names and of GuestAbi).
        // PS4_GNM_LANE_PAST_END=1: a compute workgroup of fewer than 64 threads reads the lanes of its wave
        // that it leaves out as the console does (gcn_profile::emulate_absent_lanes).
        // PS4_GNM_POINTER_READS=1: a scalar load at an address the shader computes (an element of an array
        // of constants) reads there, not user data dword 0 (gcn_profile::lower_lane_pointers).
        // PS4_GNM_IMAGE_TABLE_CAP=<n>: the first n textures of a table whose index nothing bounds are bound,
        // instead of none (gcn_profile::open_table_entries).
        if (const char* e = getenv("PS4_GNM_LANE_PAST_END")) S.profile.emulate_absent_lanes = e[0] == '1';
        if (const char* e = getenv("PS4_GNM_POINTER_READS")) S.profile.lower_lane_pointers = e[0] == '1';
        if (const char* e = getenv("PS4_GNM_IMAGE_TABLE_CAP"); e && atoi(e) > 0)
            S.profile.open_table_entries = (uint32_t)std::min(atoi(e), 64);

        if (getenv("PS4_GNM_NO_BOUNDS_EMIT")) S.profile.needs_buffer_bounds_checks = false; // debug A/B
        gcn_msl_options_default(&S.msl);
        StartShaderWarmup();
        if (!S.msl_cache_dir.empty()) {
            // PS4_GNM_PSO_ARCHIVE_MB: archive size budget; not a positive number -> 384
            const char* mb = getenv("PS4_GNM_PSO_ARCHIVE_MB");
            char* mb_end = nullptr;
            long long mb_v = mb ? strtoll(mb, &mb_end, 10) : 0;
            if (!mb || mb_end == mb || *mb_end || mb_v <= 0 || mb_v > (1ll << 20)) mb_v = 384;
            const uint64_t budget = (uint64_t)mb_v << 20;
            if (ps4gnm_pso_archive::Open(S.dev, S.msl_cache_dir, budget)) ps4gnm_pso_archive::StartPeriodicSave(300);
        }
        ps4gnm_shader_cache::Start(S.profile, S.msl);
        // (named as a file of the translation cache: it goes when the cache of this build goes)
        if (ExpansionsMode() != Expansions::Off && !ps4gnm_shader_cache::Dir().empty())
            fprintf(stderr, "[gnm-draw] triangle expansions: %zu pairs known from earlier sessions\n",
                    g_expansions.Open(ps4gnm_shader_cache::Dir() + "/expansions.gsc"));
        PrepareGuestTexts();
        if (!S.msl_cache_dir.empty()) PreparePipelines();
        gcn_set_log_level(4);
        if (const char* cf = getenv("PS4_GNM_CAPTURE_FRAME"); cf && *cf) cap::Setup(strtoull(cf, nullptr, 0), proc->mem_size);
        if (const char* t = getenv("PS4_GNM_TRACE")) {
            // "<count>", "<first_submit>:<count>" or "p<first_present>:<count>" (present indices)
            if (t[0] == 'p') {
                S.trace_by_present = true;
                t++;
            }
            const char* c = strchr(t, ':');
            if (c) {
                S.trace_start = strtoull(t, nullptr, 0);
                S.trace_count = strtoull(c + 1, nullptr, 0);
            } else {
                S.trace_count = strtoull(t, nullptr, 0);
            }
        }
        if (const char* t = getenv("PS4_GNM_GPU_TIMEOUT")) S.gpu_timeout_ms = std::max(100, atoi(t));

        // the utility shaders: present conversion, depth and stencil copies, depth companions,
        // EQAA copies, GPU texture detile (ps4_gnm_util_passes.h)
        GnmUtil util;
        std::string uwhy;
        if (MakeGnmUtil(S.dev, &util, &uwhy)) {
            S.util_lib = util.lib;
            S.present_pso = util.present;
            S.present_linear_pso = util.present_linear;
            S.depth2color_pso = util.depth2color;
            S.detile_pso = util.detile;
            S.quad_prep_pso = util.quad_prep;
            S.rect_prep_pso = util.rect_prep;
            S.tri_prep_pso = util.tri_prep;
            S.quad_indices_pso = util.quad_indices;
            S.args_patch_pso = util.args_patch;
            S.mip_copy_pso = util.mip_copy;
        }
        if (!S.present_pso) fprintf(stderr, "[gnm-draw] present pipeline failed: %s\n", uwhy.c_str());
    }
    S.enabled.store(true, std::memory_order_release);
    fprintf(stderr, "[gnm-draw] native Metal renderer enabled on %s (%s)\n", S.dev.name.UTF8String,
            gcn_version());
    encq::Start();
    return true;
}

bool Enabled() {
    return S.enabled.load(std::memory_order_acquire) && !S.hung;
}

uint8_t* Gds() {
    static uint8_t fallback[0x10000];
    return S.gds ? S.gds : fallback;
}

void ComputeBarrierImpl(int queue) {
    // also reached before Init (the CP's first command buffers): no backend yet, nothing open
    if (!S.enabled.load(std::memory_order_acquire)) return;
    // a compute ring's barrier goes where its work goes: AsyncCompute's open compute encoder
    std::optional<AsyncScope> scope;
    if (g_async_compute && queue == kQueueCompute && !S.async.compute_joined && S.async.open) scope.emplace(false);
    if (S.be->OpenEncoder() != GnmEncoder::Compute || !S.be->EncoderDirty()) return;
    S.be->Barrier(kGnmStageDispatch | kGnmStageBlit, kGnmStageDispatch | kGnmStageBlit,
                  kGnmScopeBuffers | kGnmScopeTextures);
    S.be->ClearEncoderDirty();
    S.n_cbarriers++;
    S.cbarriers_total++;
}

// CP thread: the queue synchronizes (ComputeBarrier).
void GmCpSync(int queue) {
    g_gm_cp.visible[queue] = g_gms.issued.load(std::memory_order_relaxed);
}

void ComputeBarrier(int queue) {
    GmCpSync(queue);
    encq::DeferTransparent([queue] { ComputeBarrierImpl(queue); });
}

// The GPU half of ComputeBarrier alone (PS4_GNM_STRICT_BARRIERS=gpu): the memory barrier in the
// open concurrent compute encoder, without moving the CP's guest memory ticket watermark.
void ComputeBarrierGpuHalf(int queue) {
    encq::DeferTransparent([queue] { ComputeBarrierImpl(queue); });
}

bool StageMayWrite(const Shader* s);

namespace {
// PS4_GNM_BARRIER_CENSUS=1: per queue (gfx, compute) and sync packet kind (EOP, RELEASE_MEM, EOS,
// WRITE_DATA): the packets, and those at which each half of ComputeBarrier had work to do (GPU: an
// open concurrent compute encoder with a dispatch since its last barrier; CP: a guest memory
// dispatch ticket issued since the queue's last GmCpSync and not final yet).
std::atomic<uint64_t> g_bc_packets[2][4], g_bc_gpu_work[2][4], g_bc_cp_work[2][4];
// PS4_GNM_INDIRECT_CPU_FINAL: indirect records judged on the CPU (IndirectRecordFinal)
std::atomic<uint64_t> g_ind_final{0}, g_ind_written{0}, g_ind_tickets{0}, g_ind_clean{0}, g_ind_settled{0};
std::atomic<uint64_t> g_ind_direct{0}, g_ind_empty{0}; // NoteIndirectDirect
} // namespace

// CP thread: whether GmCpSync(queue) now would order later CP reads after a guest memory dispatch
// its last sync did not cover.
static bool GmCpSyncWouldOrder(int queue) {
    GmCpPrune();
    const auto& c = g_gm_cp;
    return !c.pending.empty() && c.pending.back() > c.visible[queue];
}

void BarrierCensus(int queue, int kind) {
    const int q = queue == kQueueCompute ? 1 : 0, k = kind & 3;
    g_bc_packets[q][k].fetch_add(1, std::memory_order_relaxed);
    if (GmCpSyncWouldOrder(queue)) g_bc_cp_work[q][k].fetch_add(1, std::memory_order_relaxed);
    encq::DeferTransparent([q, k] {
        if (!S.enabled.load(std::memory_order_acquire) || g_async_compute) return;
        if (S.be->OpenEncoder() == GnmEncoder::Compute && S.be->EncoderDirty())
            g_bc_gpu_work[q][k].fetch_add(1, std::memory_order_relaxed);
    });
}

std::string TakeBarrierCensus() {
    static const char* const kq[2] = {"gfx", "compute"};
    static const char* const kk[4] = {"eop", "release_mem", "eos", "write_data"};
    std::string out;
    for (int q = 0; q < 2; ++q)
        for (int k = 0; k < 4; ++k) {
            const uint64_t n = g_bc_packets[q][k].exchange(0);
            const uint64_t g = g_bc_gpu_work[q][k].exchange(0), c = g_bc_cp_work[q][k].exchange(0);
            if (!n) continue;
            char item[96];
            snprintf(item, sizeof(item), "%s%s %s %llu (gpu %llu, cp %llu)", out.empty() ? "" : ", ", kq[q], kk[k],
                     (unsigned long long)n, (unsigned long long)g, (unsigned long long)c);
            out += item;
        }
    return out.empty() ? "none" : out;
}

// Guest pages (4 KiB) GPU work ever wrote, a bit each, in two maps: the writes the CP knows when it
// queues the work (a dispatch's written buffers, a CP DMA's destination: MarkGpuPages) and every
// write the encoder notes (NoteGpuWrite). Never cleared: memory unmapped later keeps its bits, which
// only makes IndirectRecordFinal look closer there.
enum GpuPageMap { kPagesQueued = 0, kPagesEncoded = 1 };
std::atomic<std::atomic<uint64_t>*> g_gpu_pages[2] = {};
std::atomic<uint64_t> g_gpu_page_words{0}; // 64 pages each; the same value from every thread that sets it

// The writes of queued work (MarkGpuPages), for IndirectRecordSettled. CP thread.
static const bool g_indirect_final_on = getenv("PS4_GNM_INDIRECT_CPU_FINAL") != nullptr;
static GnmQueuedWrites& g_queued_writes = *new GnmQueuedWrites;

static std::atomic<uint64_t>* GpuPages(GpuPageMap map) {
    auto& slot = g_gpu_pages[map];
    auto* w = slot.load(std::memory_order_acquire);
    if (w || !S.ctx || !S.ctx->mem_size) return w;
    const uint64_t words = (S.ctx->mem_size + 0x3FFFF) >> 18;
    auto* fresh = (std::atomic<uint64_t>*)calloc(words, sizeof(std::atomic<uint64_t>));
    if (!fresh) return nullptr;
    g_gpu_page_words = words;
    std::atomic<uint64_t>* expected = nullptr;
    if (!slot.compare_exchange_strong(expected, fresh, std::memory_order_acq_rel)) {
        free(fresh);
        return expected;
    }
    return fresh;
}

static void MarkPages(GpuPageMap map, uint64_t addr, uint64_t size) {
    auto* w = GpuPages(map);
    if (!w || !size || addr + size < addr) return;
    const uint64_t first = addr >> 12, last = (addr + size - 1) >> 12;
    for (uint64_t i = first >> 6; i <= last >> 6 && i < g_gpu_page_words; ++i) {
        uint64_t m = ~0ull;
        if (i == first >> 6) m &= ~0ull << (first & 63);
        if (i == last >> 6) m &= ~0ull >> (63 - (last & 63));
        if ((w[i].load(std::memory_order_relaxed) & m) != m) w[i].fetch_or(m, std::memory_order_release);
    }
}

namespace {
void MarkEncodedPages(uint64_t addr, uint64_t size) { MarkPages(kPagesEncoded, addr, size); }
} // namespace

void MarkGpuPages(uint64_t addr, uint64_t size) {
    MarkPages(kPagesQueued, addr, size);
    if (g_indirect_final_on && size && addr + size > addr) g_queued_writes.Note(addr, size);
}

// What GPU work did with the pages of [addr, addr + size): Clean, it never wrote one; Queued, the CP
// knew every write of them when it queued the work; Other, the encoder noted a write of one the CP
// did not know of (a draw's buffer stores, a store through a V# the GPU wrote, ...).
enum class GpuPageUse { Clean, Queued, Other };
static GpuPageUse GpuPagesOf(uint64_t addr, uint64_t size) {
    auto* q = GpuPages(kPagesQueued);
    auto* e = GpuPages(kPagesEncoded);
    if (!q || !e || !size || addr + size < addr) return GpuPageUse::Other;
    const uint64_t first = addr >> 12, last = (addr + size - 1) >> 12;
    if (last >> 6 >= g_gpu_page_words) return GpuPageUse::Other;
    uint64_t any = 0;
    for (uint64_t i = first >> 6; i <= last >> 6; ++i) {
        uint64_t m = ~0ull;
        if (i == first >> 6) m &= ~0ull << (first & 63);
        if (i == last >> 6) m &= ~0ull >> (63 - (last & 63));
        const uint64_t qb = q[i].load(std::memory_order_acquire) & m, eb = e[i].load(std::memory_order_acquire) & m;
        if (eb & ~qb) return GpuPageUse::Other;
        any |= qb;
    }
    return any ? GpuPageUse::Queued : GpuPageUse::Clean;
}

// CP thread: whether no GPU work that is queued, encoded or in flight writes guest [addr, addr + n),
// where that needs no word from the encoder thread. No: not known here. Pages whose writes the CP
// knew when it queued them are checked exactly: no queued job the encoder has not run yet writes
// the range, and neither does an encoded one that has not completed (the job count and the completed
// seq are read first, see ps4_gnm_record_writes.h).
enum class Settled { No, Clean, Checked };
static Settled GuestRangeSettled(uint64_t addr, uint64_t n) {
    if (!S.enabled.load(std::memory_order_acquire) || S.hung) return Settled::No;
    GmCpPrune();
    if (!g_gm_cp.pending.empty()) return Settled::No;
    switch (GpuPagesOf(addr, n)) {
    case GpuPageUse::Clean: return Settled::Clean;
    case GpuPageUse::Other: return Settled::No;
    case GpuPageUse::Queued: break;
    }
    static const bool settle = [] {
        const char* v = getenv("PS4_GNM_INDIRECT_SETTLE"); // 0: the encoder is asked, as before
        return !v || strcmp(v, "0") != 0;
    }();
    if (!settle || !g_indirect_final_on) return Settled::No;
    const uint64_t done = encq::done.load(std::memory_order_acquire), completed = S.completed_pub.load();
    if (g_queued_writes.Overlaps(addr, n, encq::pushed.load(std::memory_order_relaxed), done)) return Settled::No;
    if (S.pending_writes.OverlapsShared(addr, n, completed)) return Settled::No;
    return Settled::Checked;
}

// CP thread: IndirectRecordFinal's answer where it needs no word from the encoder thread.
bool IndirectRecordSettled(uint64_t addr, uint32_t n) {
    const Settled s = GuestRangeSettled(addr, n);
    if (s == Settled::No) return false;
    (s == Settled::Clean ? g_ind_clean : g_ind_settled).fetch_add(1, std::memory_order_relaxed);
    return true;
}

// CP thread: true when no GPU work that is queued, encoded or in flight writes the indirect draw
// record [addr, addr + n): its CPU copy is what the GPU would read, so a draw made from the CPU
// copy (DrawIndirectRecord's fallback) needs no drain first. Where IndirectRecordSettled does not
// know, the encoder first runs the work queued so far, so every write it encodes is in
// S.pending_writes. A guest memory dispatch that is not final counts as writing the record (its
// write set is a prediction).
bool IndirectRecordFinal(uint64_t addr, uint32_t n) {
    if (!S.enabled.load(std::memory_order_acquire) || S.hung) return false;
    if (IndirectRecordSettled(addr, n)) return true;
    bool written = true;
    encq::Run([&] {
        PruneCompletedWrites();
        written = OverlapsPendingWrite(addr, n);
    });
    GmCpPrune();
    const bool tickets = !g_gm_cp.pending.empty();
    if (written) g_ind_written.fetch_add(1, std::memory_order_relaxed);
    else if (tickets) g_ind_tickets.fetch_add(1, std::memory_order_relaxed);
    else g_ind_final.fetch_add(1, std::memory_order_relaxed);
    return !written && !tickets;
}

std::string TakeIndirectFinalCensus() {
    char out[320];
    snprintf(out, sizeof(out),
             "in pages the GPU never wrote %llu, settled without the encoder %llu, final on the CPU (checked) %llu, "
             "written by pending GPU work %llu, guest memory tickets pending %llu; drawn from the CPU copy at once "
             "%llu (empty: %llu)",
             (unsigned long long)g_ind_clean.exchange(0), (unsigned long long)g_ind_settled.exchange(0),
             (unsigned long long)g_ind_final.exchange(0), (unsigned long long)g_ind_written.exchange(0),
             (unsigned long long)g_ind_tickets.exchange(0), (unsigned long long)g_ind_direct.exchange(0),
             (unsigned long long)g_ind_empty.exchange(0));
    return out;
}

void NoteIndirectDirect(bool empty) {
    g_ind_direct.fetch_add(1, std::memory_order_relaxed);
    if (empty) g_ind_empty.fetch_add(1, std::memory_order_relaxed);
}

// GPU surfaces marked guest newer by AsyncCompute work's write of [addr, addr + n) (FlushBufferStores)
void NoteBufferWriteMarking(uint64_t addr, uint64_t n) {
    if (!S.tex) return;
    const size_t marked = S.async.in_scope ? S.tex->GuestNewerCount() : 0;
    S.tex->NoteBufferWrite(addr, n, S.write_epoch);
    if (S.async.in_scope && S.tex->GuestNewerCount() > marked) S.async.marked_surfaces = true;
}

static bool CopyOverlapsOpenWrites(uint64_t lo, uint64_t hi) {
    for (const auto& w : S.copy_writes) {
        if (lo < w.hi && w.lo < hi) return true;
    }
    return false;
}

// A fill of a surface's CMASK / HTILE is the surface's fast clear, whoever makes it: the CPU (NotifyGuestWriteImpl), a
// dispatch (BindStage) or, here, a GPU fill of the CP's.
static void NoteMetaFill(uint64_t addr, uint64_t n) {
    auto it = S.meta.find(addr);
    if (it != S.meta.end()) ArmMetaClear(it->second, n, S.committed_seq + 1);
}

bool GpuDmaImpl(bool src_gds, bool src_fill, uint64_t src, uint32_t fill_value, bool dst_gds, uint64_t dst, uint32_t n,
                int queue, int ring) {
    FlushPendingTess();
    FlushDeferredHleCopies();
    const AliasJob alias_job;
    if (!S.enabled.load(std::memory_order_acquire) || S.hung || !S.gds || n == 0 || (n & 3) || (dst & 3) || (!src_fill && (src & 3))) return false;
    // Metal blits on macOS need 4-byte aligned offsets and sizes
    id<MTLBuffer> db = nil, sb = nil;
    uint64_t doff = 0, soff = 0;
    if (dst_gds) {
        if (dst + n > 0x10000) return false;
        db = S.gds_buf;
        doff = dst;
    } else if (!GuestBuffer(dst, n, GuestAccess::Write, &db, &doff)) {
        return false;
    }
    if (src_fill) {
        const uint8_t b0 = fill_value & 0xFF;
        const bool bytes_equal = fill_value == b0 * 0x01010101u;
        if (!bytes_equal) {
            if (n > 0x10000) return false;
            std::vector<uint32_t> pat(n / 4, fill_value);
            sb = [S.dev newBufferWithBytes:pat.data() length:n options:MTLResourceStorageModeShared];
            if (!sb) return false;
            S.be->MakeResident(sb, GnmResidencyClass::Builtin); // until the copy below has run
        }
    } else if (src_gds) {
        if (src + n > 0x10000) return false;
        sb = S.gds_buf;
        soff = src;
    } else if (!GuestBuffer(src, n, GuestAccess::Read, &sb, &soff)) {
        return false;
    }
    if (src_fill && !dst_gds) ClearByDccFill(dst, n, fill_value);
    // a compute ring's DMA goes where its work goes (asynchronous compute)
    if (g_async_compute && queue == kQueueCompute) {
        const AsyncJoin why = S.async.compute_joined ? (AsyncJoin)S.async.joined_reason
                              : RingGfxConsumed(ring) ? AsyncJoin::GfxConsumed
                              : MainHoldsCompute()   ? AsyncJoin::MainHeld
                                                     : AsyncJoin::Count;
        if (why == AsyncJoin::Count) {
            CommitMainComputeForAsync();
            AsyncScope scope;
            AsyncAfterMainCompute();
            if (S.be->OpenEncoder() != GnmEncoder::None) S.be->EndEncoder();
            S.be->BeginCopies();
            if (src_fill && !sb) S.be->FillBuffer(db, doff, n, (uint8_t)(fill_value & 0xFF));
            else S.be->CopyBuffer(sb, soff, db, doff, n);
            S.be->EndEncoder();
            if (src_fill && sb) S.be->Evict(sb, OpenSeqMax());
            LogWork("dma");
            if (!dst_gds) {
                NoteGpuWrite(dst, n);
                NoteBufferWriteMarking(dst, n);
                if (src_fill) NoteMetaFill(dst, n);
            }
            g_async_stats.eligible.fetch_add(1, std::memory_order_relaxed);
            return true;
        }
        ComputeOnMain(why);
    }
    constexpr uint64_t kGdsAddrSpace = 1ULL << 60;
    const uint64_t dst_lo = dst_gds ? (kGdsAddrSpace + dst) : dst;
    const uint64_t dst_hi = dst_lo + n;
    const uint64_t src_lo = src_gds ? (kGdsAddrSpace + src) : src;
    const uint64_t src_hi = src_lo + n;
    bool reuse_copy = S.be->OpenEncoder() == GnmEncoder::Copy && S.copy_writes.size() < 64 &&
                      !CopyOverlapsOpenWrites(dst_lo, dst_hi) &&
                      (src_fill || !CopyOverlapsOpenWrites(src_lo, src_hi));
    if (!reuse_copy) {
        EndEncoders();
        EnsureCmd();
        S.be->BeginCopies();
    }
    if (src_fill && !sb) S.be->FillBuffer(db, doff, n, (uint8_t)(fill_value & 0xFF));
    else S.be->CopyBuffer(sb, soff, db, doff, n);
    S.copy_writes.push_back({dst_lo, dst_hi});
    S.pending = true;
    if (src_fill && sb) S.be->Evict(sb, OpenSeqMax()); // the pattern: used by the open seq only
    LogWork("dma");
    if (!dst_gds) {
        NoteGpuWrite(dst, n);
        if (S.tex) S.tex->NoteBufferWrite(dst, n, S.write_epoch); // encoded above
        if (src_fill) NoteMetaFill(dst, n);
    }
    return true;
}

bool GuestRangeOk(uint64_t addr, uint64_t size);

// Decides on the CP thread (the caller falls back to a CPU copy) whether GpuDmaImpl can do it.
bool GpuDma(bool src_gds, bool src_fill, uint64_t src, uint32_t fill_value, bool dst_gds, uint64_t dst, uint32_t n,
            int queue) {
    if (!S.enabled.load(std::memory_order_acquire) || S.hung || !S.gds || n == 0 || (n & 3) || (dst & 3) || (!src_fill && (src & 3))) return false;
    if (!BackendHas(kGnmCapCopies)) return false; // the CP copies on the CPU (CP thread: S.be is fixed after Init)
    if (dst_gds ? (uint64_t)dst + n > 0x10000 : !GuestRangeOk(dst, n)) return false;
    if (src_fill) {
        if (fill_value != (fill_value & 0xFF) * 0x01010101u && n > 0x10000) return false;
    } else if (src_gds ? (uint64_t)src + n > 0x10000 : !GuestRangeOk(src, n)) {
        return false;
    }
    const int ring = queue == kQueueCompute ? g_cp_ring : -1;
    encq::Defer([=] {
        if (!GpuDmaImpl(src_gds, src_fill, src, fill_value, dst_gds, dst, n, queue, ring))
            RLog("dma-fail", "GPU DMA 0x%llx -> 0x%llx (%u bytes) failed on the encoder", (unsigned long long)src,
                 (unsigned long long)dst, n);
    });
    return true;
}

// shadPS4 src/video_core/amdgpu/regs.cpp: Regs::SetDefaults (values from fpPS4)
void SetRegDefaults(uint32_t* regs) {
    static const uint32_t kDefaults[] = {
        0x00000000u, 0x80000000u, 0x40004000u, 0xdeadbeefu, 0x00000000u, 0x40004000u, 0x00000000u,
        0x40004000u, 0x00000000u, 0x40004000u, 0x00000000u, 0x40004000u, 0xaa99aaaau, 0x00000000u,
        0xdeadbeefu, 0xdeadbeefu, 0x80000000u, 0x40004000u, 0x00000000u, 0x00000000u, 0x80000000u,
        0x40004000u, 0x80000000u, 0x40004000u, 0x80000000u, 0x40004000u, 0x80000000u, 0x40004000u,
        0x80000000u, 0x40004000u, 0x80000000u, 0x40004000u, 0x80000000u, 0x40004000u, 0x80000000u,
        0x40004000u, 0x80000000u, 0x40004000u, 0x80000000u, 0x40004000u, 0x80000000u, 0x40004000u,
        0x80000000u, 0x40004000u, 0x80000000u, 0x40004000u, 0x80000000u, 0x40004000u, 0x80000000u,
        0x40004000u, 0x80000000u, 0x40004000u, 0x00000000u, 0x3f800000u, 0x00000000u, 0x3f800000u,
        0x00000000u, 0x3f800000u, 0x00000000u, 0x3f800000u, 0x00000000u, 0x3f800000u, 0x00000000u,
        0x3f800000u, 0x00000000u, 0x3f800000u, 0x00000000u, 0x3f800000u, 0x00000000u, 0x3f800000u,
        0x00000000u, 0x3f800000u, 0x00000000u, 0x3f800000u, 0x00000000u, 0x3f800000u, 0x00000000u,
        0x3f800000u, 0x00000000u, 0x3f800000u, 0x00000000u, 0x3f800000u, 0x00000000u, 0x3f800000u,
        0x2a00161au,
    };
    // CLEAR_STATE resets the context registers only (SH/uconfig state persists on hardware;
    // shadPS4 clears the whole array, which loses shader programs set before the clear).
    memset(&regs[0xA000], 0, 0x2000 * sizeof(uint32_t));
    memcpy(&regs[0xA000 + 0x80], kDefaults, sizeof(kDefaults));
    regs[0xA000 + 0x000d] = 0x40004000u;
    regs[0xA000 + 0x01b6] = 0x00000002u;
    regs[0xA000 + 0x0204] = 0x00090000u;
    regs[0xA000 + 0x0205] = 0x00000004u;
    regs[0xA000 + 0x0295] = 0x00000100u;
    regs[0xA000 + 0x0296] = 0x00000080u;
    regs[0xA000 + 0x0297] = 0x00000002u;
    regs[0xA000 + 0x02aa] = 0x00001000u;
    regs[0xA000 + 0x02f7] = 0x00001000u;
    regs[0xA000 + 0x02f9] = 0x00000005u;
    regs[0xA000 + 0x02fa] = 0x3f800000u;
    regs[0xA000 + 0x02fb] = 0x3f800000u;
    regs[0xA000 + 0x02fc] = 0x3f800000u;
    regs[0xA000 + 0x02fd] = 0x3f800000u;
    regs[0xA000 + 0x0316] = 0x0000000eu;
    regs[0xA000 + 0x0317] = 0x00000010u;
}

// ---- PS4_GNM_LABEL_TRACE=<guest address> (diagnostics): the label writes (EOP / RELEASE_MEM /
// EOS) to that qword are logged with where their time goes: CP -> encoder, encoder -> commit of the
// command buffer the write waits for (and the work encoded into it after the label), commit -> GPU
// start, the command buffer's GPU time, and GPU end -> the write. Nothing is recorded without it.
namespace {
struct LabelSeq {
    uint64_t gen = 0, works_open = 0, works_commit = 0;
    double t_commit = 0, gpu_start = 0, gpu_end = 0;
};
const uint64_t g_label_trace_addr = [] {
    const char* e = getenv("PS4_GNM_LABEL_TRACE");
    return e && *e ? (strtoull(e, nullptr, 0) & ~7ull) : 0ull;
}();
std::mutex g_label_mu;
LabelSeq g_label_seqs[2][64]; // by target and generation % 64, under g_label_mu
uint64_t EncodedWorks() { return S.n_draws + S.n_dispatches; } // encoder thread
// host seconds in MTLCommandBuffer GPUStartTime's base (mach_absolute_time)
double HostSeconds() { return clock_gettime_nsec_np(CLOCK_UPTIME_RAW) * 1e-9; }
void LabelSeqOpened(int tgt, uint64_t gen) {
    if (!g_label_trace_addr) return;
    std::lock_guard<std::mutex> lk(g_label_mu);
    g_label_seqs[tgt][gen % 64] = LabelSeq{gen, EncodedWorks()};
}
void LabelSeqCommitted(int tgt, uint64_t gen) {
    if (!g_label_trace_addr) return;
    std::lock_guard<std::mutex> lk(g_label_mu);
    LabelSeq& l = g_label_seqs[tgt][gen % 64];
    if (l.gen != gen) l = LabelSeq{gen};
    l.works_commit = EncodedWorks();
    l.t_commit = HostSeconds();
}
void LabelSeqDone(int tgt, uint64_t gen, double gpu_start, double gpu_end) {
    if (!g_label_trace_addr) return;
    std::lock_guard<std::mutex> lk(g_label_mu);
    LabelSeq& l = g_label_seqs[tgt][gen % 64];
    if (l.gen != gen) return;
    l.gpu_start = gpu_start;
    l.gpu_end = gpu_end;
}
} // namespace

// What a fence action issued now by GNM queue `queue` waits for (encoder thread): the generation of
// each target that holds that queue's work encoded so far (the open command buffer's: the next
// one). *tgt: the target whose generation decides (the trace's).
// With asynchronous compute, a compute ring's action waits for its work on both targets: the
// AsyncCompute generation being recorded (or the last one), and the Main generation that holds its
// latest work there (main_compute_gen); a graphics action for Main's work only.
void FenceNeeds(int queue, uint64_t need[2], int* tgt = nullptr) {
    need[kTgtMain] = S.committed_gen[kTgtMain] + (MainCmdOpen() ? 1 : 0);
    need[kTgtAsync] = 0;
    if (tgt) *tgt = kTgtMain;
    if (!g_async_compute || queue != kQueueCompute) return;
    need[kTgtMain] = std::min(need[kTgtMain], S.async.main_compute_gen);
    need[kTgtAsync] = S.committed_gen[kTgtAsync] + (S.async.open ? 1 : 0);
    if (tgt && need[kTgtAsync]) *tgt = kTgtAsync; // the trace's: the AsyncCompute generation
}

void AfterGpuImpl(std::function<void()> fn, int queue) {
    if (queue == kQueueGfx) {
        FlushPendingTess();
        FlushDeferredHleCopies();
    }
    if (!S.enabled.load(std::memory_order_acquire) || S.hung) {
        if (S.hung) {
            NoteAllDone();
            RunFences();
        }
        fn();
        return;
    }
    // The action belongs to the end of everything its queue encoded so far. Work still being
    // recorded goes into an open command buffer, which gets its target's next generation when it
    // is committed; the action is tagged with that instead of committing right away, so a stream
    // with many fences (one per compute dispatch, occlusion query, ...) still ends up in a few
    // command buffers. Every CP entry point commits the open buffers before returning
    // (ps4_gnm_metal.mm), or, at the end of a compute submission, holds Main's for 0.5 ms at most
    // plus the encoder jobs queued before the release (FlushCompute), so the action cannot be
    // stranded.
    bool now = false;
    {
        std::lock_guard<std::mutex> lk(S.fence_mu);
        State::Fence f;
        f.issue = ++S.fence_issued;
        FenceNeeds(queue, f.need);
        // in issue order with every queued action (an earlier one of either queue runs first)
        if (S.fence_q[0].empty() && S.fence_q[1].empty() && FenceReady(f)) {
            now = true;
        } else {
            f.fn = std::move(fn);
            S.fence_q[queue].push_back(std::move(f));
        }
    }
    if (now) {
        std::lock_guard<std::recursive_mutex> run(S.fence_run_mu);
        fn();
        return;
    }
    // the command buffers may already have completed before the push (otherwise the completion
    // handler of the last one runs the action)
    RunFences();
}

// Fence actions belong behind the work handed to the encoder before them.
void AfterGpu(std::function<void()> fn, int queue) {
    if (encq::Inline()) {
        AfterGpuImpl(std::move(fn), queue);
        return;
    }
    encq::DeferTransparent([f = std::move(fn), queue]() mutable { AfterGpuImpl(std::move(f), queue); });
}
void AfterGpu(std::function<void()> fn) { AfterGpu(std::move(fn), kQueueGfx); }

bool LabelTraced(uint64_t addr) { return g_label_trace_addr && (addr & ~7ull) == g_label_trace_addr; }

void AfterGpuLabel(uint64_t addr, uint64_t value, const char* packet, int queue, std::function<void()> fn) {
    if (!LabelTraced(addr)) {
        AfterGpu(std::move(fn), queue);
        return;
    }
    const double t_cp = HostSeconds();
    auto at_encoder = [=, fn = std::move(fn)]() mutable {
        // the command buffer the action waits for (FenceNeeds), and the work encoded before the label
        uint64_t need[2];
        int tgt;
        FenceNeeds(queue, need, &tgt);
        const uint64_t gen = need[tgt];
        const uint64_t works = EncodedWorks();
        const double t_enc = HostSeconds();
        AfterGpuImpl([=, fn = std::move(fn)]() {
            fn();
            const double t_write = HostSeconds();
            LabelSeq l;
            {
                std::lock_guard<std::mutex> lk(g_label_mu);
                l = g_label_seqs[tgt][gen % 64];
            }
            if (l.gen != gen || !l.t_commit) {
                fprintf(stderr, "[gnm-label] 0x%llx = 0x%llx (%s): cp->write %.2f ms (%s generation %llu, no record)\n",
                        (unsigned long long)addr, (unsigned long long)value, packet, (t_write - t_cp) * 1e3,
                        tgt == kTgtMain ? "main" : "async", (unsigned long long)gen);
                return;
            }
            fprintf(stderr,
                    "[gnm-label] 0x%llx = 0x%llx (%s): cp->encoder %.2f ms, encoder->commit %.2f ms (works after it %llu of "
                    "%llu), commit->gpu start %.2f ms, gpu %.2f ms, gpu end->write %.2f ms; cp->write %.2f ms\n",
                    (unsigned long long)addr, (unsigned long long)value, packet, (t_enc - t_cp) * 1e3,
                    (l.t_commit - t_enc) * 1e3, (unsigned long long)(l.works_commit - works),
                    (unsigned long long)(l.works_commit - l.works_open), (l.gpu_start - l.t_commit) * 1e3,
                    (l.gpu_end - l.gpu_start) * 1e3, (t_write - l.gpu_end) * 1e3, (t_write - t_cp) * 1e3);
        }, queue);
    };
    if (encq::Inline()) at_encoder();
    else encq::DeferTransparent(std::move(at_encoder));
}

// ---- occlusion queries (ZpassDone, ps4_gnm_draw.h)
// The guest layout, per shadPS4 src/video_core/amdgpu/liverpool.cpp (EventWrite, PixelPipeStatDump
// with EventIndex::ZpassDone: one u64 per counter pair, `results += 2`, num_counter_pairs 8, 16 in
// Neo mode, valid bit 0x8000000000000000) and the SDK's Gnm::OcclusionQueryResults (per render
// backend a begin and an end u64, the end written by the event at the begin field + 8).
// Counting: between two ZPASS_DONE events every game draw of a pass, while a query is open, counts
// into one 8-byte slot of that pass's visibility buffer (an interval); each event closes the
// interval, and after the GPU its slots are added to the running count it writes. Once the process
// has seen a ZPASS_DONE, every game pass gets a visibility buffer (its draws in Disabled mode while
// no query is open), so a query beginning inside a pass does not end it. Clear-only passes get none.
// Nothing here allocates per event or per pass once the pools are warm: buffers and event records
// are pooled for the process lifetime, the fence actions capture one pointer (std::function's small
// buffer), and the open queries are a fixed array.
namespace {
constexpr uint32_t kOcclSlots = 4096; // 8-byte slots per visibility buffer (32 KiB)
struct OcclBuf {
    id<MTLBuffer> buf = nil;
    uint32_t used = 0;              // slots handed out in its pass (encoder side, while the pass is open)
    std::atomic<uint32_t> refs{0}; // its pass while open, and every interval slot in it not yet read
};
struct OcclSlotRef {
    OcclBuf* buf;
    uint32_t slot;
};
// One ZPASS_DONE event: the slots of the interval it closes (chained when there are more) and the
// guest counters it writes after the GPU.
struct OcclEvent {
    static constexpr uint32_t kSlots = 30;
    GuestContext* ctx = nullptr;
    uint64_t addr = 0;
    uint32_t backends = 0;
    uint32_t n = 0;
    OcclSlotRef slots[kSlots];
    OcclEvent* next = nullptr;
};
struct OcclPool {
    std::mutex mu;
    std::vector<OcclBuf*> bufs;
    OcclEvent* events = nullptr; // free list through next
};
OcclPool& Pool() {
    static OcclPool* p = [] {
        OcclPool* q = new OcclPool;
        q->bufs.reserve(256);
        return q;
    }();
    return *p;
}
// A buffer for a new pass (refs 1: the pass), resident once.
OcclBuf* OcclTake() {
    OcclBuf* b = nullptr;
    {
        std::lock_guard<std::mutex> lk(Pool().mu);
        if (!Pool().bufs.empty()) {
            b = Pool().bufs.back();
            Pool().bufs.pop_back();
        }
    }
    if (!b) {
        id<MTLBuffer> m = [S.dev newBufferWithLength:kOcclSlots * 8 options:MTLResourceStorageModeShared];
        if (!m) return nullptr;
        memset(m.contents, 0, kOcclSlots * 8);
        S.be->MakeResident(m, GnmResidencyClass::Builtin);
        b = new OcclBuf;
        b->buf = m;
    }
    b->used = 0;
    b->refs.store(1, std::memory_order_relaxed);
    return b;
}
// Back to the pool, its used slots zeroed, once its pass and every slot read let it go. Only ever
// after the GPU (fence actions), so a later pass cannot reuse it while one still writes it.
void OcclRelease(OcclBuf* b) {
    if (b->refs.fetch_sub(1, std::memory_order_acq_rel) != 1) return;
    memset(b->buf.contents, 0, (size_t)b->used * 8);
    std::lock_guard<std::mutex> lk(Pool().mu);
    Pool().bufs.push_back(b);
}
OcclEvent* OcclEventTake() {
    OcclEvent* e = nullptr;
    {
        std::lock_guard<std::mutex> lk(Pool().mu);
        if ((e = Pool().events)) Pool().events = e->next;
    }
    if (!e) e = new OcclEvent;
    e->n = 0;
    e->next = nullptr;
    return e;
}
void OcclEventFree(OcclEvent* e) {
    std::lock_guard<std::mutex> lk(Pool().mu);
    OcclEvent* last = e;
    while (last->next) last = last->next;
    last->next = Pool().events;
    Pool().events = e;
}

constexpr uint32_t kOcclOpen = 256;        // queries open at once (more: logged, not counted)
constexpr uint64_t kOcclOpenPresents = 2; // a query not ended within this many presents is dropped
struct OcclOpenQuery {
    uint64_t addr;    // its begin address
    uint64_t present; // S.present_idx at its begin
};
struct OcclState {
    bool seen = false;     // a ZPASS_DONE has been seen: every game pass gets a visibility buffer
    bool counting = false; // a query is open
    OcclOpenQuery open[kOcclOpen];
    uint32_t n_open = 0;
    OcclBuf* pass = nullptr; // the visibility buffer of the last game pass (null: none)
    uint64_t pass_serial = 0; // the encoder serial of that pass
    int64_t slot = -1;        // the current interval's slot in `pass` (-1: none yet)
    OcclEvent* interval = nullptr; // the slots counted since the last event (head, tail)
    OcclEvent* tail = nullptr;
    uint64_t mode_serial = 0; // the encoder and offset the mode was last set for
    int64_t mode_offset = -1; // (-1: disabled, the mode a render pass begins with)
    uint32_t cc_logged[4] = {};
    uint32_t n_cc_logged = 0;
};
OcclState g_occl; // encoder side

// The last game pass has ended (or is ending): its buffer goes back after the GPU.
void OcclPassEnded() {
    OcclState& o = g_occl;
    if (!o.pass) return;
    OcclBuf* b = o.pass;
    o.pass = nullptr;
    o.slot = -1;
    AfterGpuImpl([b] { OcclRelease(b); }, kQueueGfx);
}

id<MTLBuffer> OcclPassBuffer(bool game_draw) {
    OcclState& o = g_occl;
    OcclPassEnded(); // BeginPass has ended the previous pass
    if (!game_draw || !o.seen) return nil;
    o.pass = OcclTake();
    return o.pass ? o.pass->buf : nil;
}

void OcclPassBegun() {
    if (g_occl.pass) g_occl.pass_serial = S.be->EncoderSerial();
}

// DB_COUNT_CONTROL (GFX7: ZPASS_INCREMENT_DISABLE bit 0, PERFECT_ZPASS_COUNTS bit 1, SAMPLE_RATE
// bits 4-6 = log2 of the samples counted per pixel, as radeonsi programs it from the framebuffer's
// sample count). Metal counts every sample that passes, which is what the DB counts when
// SAMPLE_RATE matches the target's sample count; the first distinct values are logged so a
// mismatch shows.
void OcclNoteCountControl(uint32_t cc) {
    OcclState& o = g_occl;
    for (uint32_t i = 0; i < o.n_cc_logged; ++i)
        if (o.cc_logged[i] == cc) return;
    if (o.n_cc_logged == 4) return;
    o.cc_logged[o.n_cc_logged++] = cc;
    unsigned long samples = 1;
    for (int i = 0; i < 9; ++i) {
        id<MTLTexture> t = i < 8 ? S.pass.color[i] : S.pass.depth;
        if (t) {
            samples = (unsigned long)t.sampleCount;
            break;
        }
    }
    fprintf(stderr,
            "[gnm-draw] occlusion queries: DB_COUNT_CONTROL 0x%x (increment disable %u, perfect counts %u, "
            "sample rate %u = %ux) on a %lux pass (first 4 values logged)\n",
            cc, cc & 1, (cc >> 1) & 1, (cc >> 4) & 7, 1u << ((cc >> 4) & 7),
            samples);
}

void OcclBeforeDraw(uint32_t count_control) {
    OcclState& o = g_occl;
    if (o.pass && o.pass_serial != S.be->EncoderSerial()) OcclPassEnded(); // that pass ended
    if (!o.pass) { // a pass without a visibility buffer: the draw cannot count
        S.n_occl_missed += o.counting && !(count_control & 1);
        return;
    }
    const uint64_t serial = o.pass_serial;
    if (o.mode_serial != serial) { // a new pass begins with visibility results disabled
        o.mode_serial = serial;
        o.mode_offset = -1;
    }
    int64_t off = -1;
    if (o.counting) {
        OcclNoteCountControl(count_control);
        if (!(count_control & 1)) { // ZPASS_INCREMENT_DISABLE: the draw does not count
            if (o.slot < 0) {
                // ZpassDoneImpl ends a pass whose slots are used up, so one is free here
                o.slot = o.pass->used++;
                if (!o.tail || o.tail->n == OcclEvent::kSlots) {
                    OcclEvent* e = OcclEventTake();
                    (o.tail ? o.tail->next : o.interval) = e;
                    o.tail = e;
                }
                o.tail->slots[o.tail->n++] = {o.pass, (uint32_t)o.slot};
                o.pass->refs.fetch_add(1, std::memory_order_relaxed);
            }
            off = o.slot * 8;
            S.n_occl_draws++;
        }
    }
    if (o.mode_offset == off) return;
    FlushLater(); // the expanded draws before this one keep their mode
    S.be->SetVisibilityResultMode(off < 0 ? MTLVisibilityResultModeDisabled : MTLVisibilityResultModeCounting,
                                  off < 0 ? 0 : (uint64_t)off);
    o.mode_offset = off;
}

// After the GPU: the interval's slots added to the running count, the guest counters written.
void OcclEventDone(OcclEvent* ev) {
    static uint64_t total = 0; // the DB's running ZPASS count (backend 0); fence actions run in order
    for (OcclEvent* e = ev; e; e = e->next) {
        for (uint32_t i = 0; i < e->n; ++i) {
            total += ((const uint64_t*)e->slots[i].buf->buf.contents)[e->slots[i].slot];
            OcclRelease(e->slots[i].buf);
        }
    }
    GuestContext* ctx = ev->ctx;
    const uint64_t addr = ev->addr, bytes = (uint64_t)ev->backends * 16;
    if (ctx && ctx->mem_base && addr != 0 && addr < ctx->mem_size && bytes <= ctx->mem_size - addr) {
        uint64_t* r = (uint64_t*)(ctx->mem_base + addr);
        constexpr uint64_t kValid = 0x8000000000000000ull;
        r[0] = (total & ~kValid) | kValid;
        for (uint32_t i = 1; i < ev->backends; ++i) r[i * 2] = kValid;
    }
    OcclEventFree(ev);
}

void ZpassDoneImpl(uint64_t addr, uint32_t backends) {
    FlushPendingTess();
    OcclState& o = g_occl;
    o.seen = true;
    S.n_occl_events++;
    // queries never ended stop counting after kOcclOpenPresents presents
    const uint64_t now = S.present_idx;
    uint32_t kept = 0;
    for (uint32_t i = 0; i < o.n_open; ++i)
        if (now <= o.open[i].present + kOcclOpenPresents) o.open[kept++] = o.open[i];
    if (kept != o.n_open) {
        static bool logged = false;
        if (!logged) {
            logged = true;
            fprintf(stderr, "[gnm-draw] occlusion queries: %u never ended within %llu presents, dropped (logged once)\n",
                    o.n_open - kept, (unsigned long long)kOcclOpenPresents);
        }
        o.n_open = kept;
    }
    // an end (the begin address + 8 of an open query), or a begin
    bool ended = false;
    for (uint32_t i = o.n_open; i-- > 0;) {
        if (o.open[i].addr == addr - 8) {
            o.open[i] = o.open[--o.n_open];
            ended = true;
            break;
        }
    }
    if (!ended) {
        if (o.n_open < kOcclOpen) {
            o.open[o.n_open++] = {addr, now};
        } else {
            static bool logged = false;
            if (!logged) {
                logged = true;
                fprintf(stderr, "[gnm-draw] occlusion queries: more than %u open at once; the query at 0x%llx does "
                                "not count (logged once)\n", kOcclOpen, (unsigned long long)addr);
            }
        }
    }
    OcclEvent* ev = o.interval ? o.interval : OcclEventTake();
    o.interval = o.tail = nullptr;
    o.slot = -1;
    ev->ctx = S.ctx;
    ev->addr = addr;
    ev->backends = backends;
    const bool counting = o.n_open != 0;
    if (o.pass && o.pass_serial != S.be->EncoderSerial()) OcclPassEnded();
    // a render pass open without a buffer when counting starts (one begun before the first
    // ZPASS_DONE), or one whose slots are used up, ends here: the next draw begins a pass with one
    if (counting && S.be->OpenEncoder() == GnmEncoder::Render && (!o.pass || o.pass->used >= kOcclSlots)) {
        EndEncoders();
        OcclPassEnded();
        S.n_occl_splits++;
        S.occl_splits_total++;
    }
    o.counting = counting;
    AfterGpuImpl([ev] { OcclEventDone(ev); }, kQueueGfx);
}

} // namespace

void ZpassDone(uint64_t addr, uint32_t backends) {
    static std::atomic<bool> logged{false};
    if (!logged.exchange(true))
        fprintf(stderr, "[gnm-draw] occlusion queries: first ZPASS_DONE at 0x%llx, %u backends (logged once)\n",
                (unsigned long long)addr, backends);
    if (!S.enabled.load(std::memory_order_acquire)) {
        // no renderer: the event's counts are 0 (valid), as for a query over nothing
        AfterGpu([addr, backends] {
            GuestContext* ctx = S.ctx;
            if (!ctx || !ctx->mem_base || addr == 0 || addr >= ctx->mem_size || (uint64_t)backends * 16 > ctx->mem_size - addr)
                return;
            uint64_t* r = (uint64_t*)(ctx->mem_base + addr);
            for (uint32_t i = 0; i < backends; ++i) r[i * 2] = 0x8000000000000000ull;
        });
        return;
    }
    encq::Defer([=] { ZpassDoneImpl(addr, backends); });
}

void SetExtentHints(const uint32_t cb[8], uint32_t db) {
    memcpy(S.cb_extent, cb, sizeof(S.cb_extent));
    S.db_extent = db;
}

// The submit-side bit controls the encoder drain that prevents the CPU from overwriting guest
// inputs while the background encoder still reads them. A completion label only permits omitting
// the per-present GPU drain; it does not remove that submit-side protection.
static ps4gnm::CompletionFenceState g_gpu_fence_state;
void NoteGpuFence() { g_gpu_fence_state.NoteSubmitFence(); }
void NoteGpuCompletionLabel() { g_gpu_fence_state.NoteCompletionLabel(); }

void OnSubmit() {
    S.submit_idx++;
    // CPU stores into guest memory bypass the renderer's GPU write tracking. Copies of
    // CPU-backed images must therefore be refreshed for the next submission. Keep GPU-owned
    // targets intact: their guest bytes can be stale. This is queued after this submission's
    // work so it cannot invalidate an upload before the draws that consume it.
    encq::Defer([] {
        if (S.tex && S.ctx) S.tex->InvalidateRange(0, S.ctx->mem_size, false);
    });
    // Games that never emit EOP/RELEASE_MEM fences (e.g. double-buffered ring allocators without
    // GPU fences) can overwrite guest vertex/constant memory immediately after sceGnmSubmit*
    // returns while the background encoder thread is still reading it.
    static const ps4gnm::EncoderSync sync_mode = ps4gnm::ParseAsyncNoFence(getenv("PS4_GNM_ASYNC_NO_FENCE"));
    if (ps4gnm::SyncEncoderAtSubmit(sync_mode, g_gpu_fence_state.HasSubmitSideFence())) encq::Sync();
    if (g_indirect_final_on)
        g_queued_writes.Prune(encq::pushed.load(std::memory_order_relaxed), encq::done.load(std::memory_order_acquire));
    g_known_writes.Prune(S.completed_pub.load());
}

// The test hooks' wait: the open command buffer waits on the GPU until ev reaches value, and
// everything encoded after it waits too.
void DebugGpuWaitImpl(id<MTLSharedEvent> ev, uint64_t value) {
    EndEncoders();
    EnsureCmd();
    RequireMainTarget("DebugStallGpu");
    S.be->QueueWait(ev, value);
    S.pending = true;
}

// Test hook (tests/host/gnm_submit_flip_nonblocking_test.mm): an event nothing signals, as with a
// hung GPU, until the watchdog (WaitAll, PS4_GNM_GPU_TIMEOUT) gives the renderer up.
static id<MTLSharedEvent> g_stall_event; // created by the first DebugStallGpu, signaled by DebugReleaseGpu

void DebugStallGpu() {
    encq::Run([] {
        if (!S.enabled.load(std::memory_order_acquire)) return;
        if (!g_stall_event) g_stall_event = [S.dev newSharedEvent];
        DebugGpuWaitImpl(g_stall_event, 1);
    });
}

// Test hook: the event DebugStallGpu waits for is signaled, so the stalled command buffers run to
// their end and complete. A test that stalled the GPU calls it when it is done: otherwise the
// stalled work only ends when the system's GPU timeout kills it, at a time the system chooses.
void DebugReleaseGpu() {
    id<MTLSharedEvent> ev = g_stall_event;
    if (ev) ev.signaledValue = 1;
}

void FlushImpl(bool wait);

// Test hook (tests/host/gnm_replay_test.mm TestArenaGpuWrite): the GPU writes an arena chunk.
bool DebugArenaGpuFill(uint8_t value, size_t n, std::vector<uint8_t>* out) {
    bool ok = false;
    encq::Run([&] {
        if (!S.enabled.load(std::memory_order_acquire)) return;
        id<MTLBuffer> b = nil;
        size_t off = 0;
        void* ptr = nullptr;
        const size_t size = UploadArena::kChunk + 4096; // over a chunk: a buffer of its own, never a recycled one
        if (n > size || !S.arena.Alloc(S.dev, size, 256, &b, &off, &ptr)) return;
        memset(ptr, 0, size);
        EndEncoders();
        EnsureCmd();
        S.be->BeginCopies();
        S.be->FillBuffer(b, off, size, value);
        S.be->EndEncoder();
        FlushImpl(true);
        out->assign((const uint8_t*)ptr, (const uint8_t*)ptr + n);
        ok = true;
    });
    return ok;
}

bool DebugTwoEncoderCopy(uint64_t src, uint64_t dst, uint32_t n) {
    bool ok = false;
    encq::Run([&] {
        if (!S.enabled.load(std::memory_order_acquire)) return;
        const AliasJob alias_job;
        id<MTLBuffer> sb = nil, db = nil, ab = nil;
        uint64_t soff = 0, doff = 0;
        size_t aoff = 0;
        void* ptr = nullptr;
        if (!GuestBuffer(src, n, GuestAccess::Read, &sb, &soff) || !GuestBuffer(dst, n, GuestAccess::Write, &db, &doff) ||
            !S.arena.Alloc(S.dev, 256, 256, &ab, &aoff, &ptr))
            return;
        EndEncoders();
        EnsureCmd();
        S.be->BeginCopies();
        S.be->FillBuffer(ab, aoff, 256, 0);
        S.be->EndEncoder();
        S.be->BeginCopies();
        S.be->CopyBuffer(sb, soff, db, doff, n);
        S.be->EndEncoder();
        S.pending = true;
        ok = true;
    });
    return ok;
}

// Test hook (tests/host/gnm_exit_test.mm): an event the test signals.
void DebugGpuWait(void* shared_event, uint64_t value) {
    id<MTLSharedEvent> ev = (__bridge id<MTLSharedEvent>)shared_event;
    encq::Run([=] {
        if (S.enabled.load(std::memory_order_acquire)) DebugGpuWaitImpl(ev, value);
    });
}

bool HasPendingWork() {
    if (encq::Pending() || g_cmd_open.load(std::memory_order_acquire) || g_async_open.load(std::memory_order_acquire))
        return true;
    std::lock_guard<std::mutex> lk(S.fence_mu);
    return S.completed_seq < S.committed_seq;
}

bool AsyncComputeOn() { return g_async_compute; }

void JoinQueuesImpl(int waiting_queue, bool unknown_producer, int other_ring) {
    if (!g_async_compute || !S.enabled.load(std::memory_order_acquire) || S.hung) return;
    if (waiting_queue == kQueueGfx) {
        if (other_ring >= 0 && other_ring < 64) S.async.ring_main_until[other_ring] = S.present_idx + kGfxConsumedPresents;
        // graphics after the compute rings' work so far: Main (and its uploads) wait for it on the
        // GPU. Its writes are pending writes until it completed, so what Main copies from that
        // memory meanwhile (texture refreshes) is encoded behind the wait.
        if (!AsyncPending()) return;
        JoinMainAfterAsync();
        return;
    }
    // a compute ring after graphics: the rest of its submission runs on Main (ComputeOnMain)
    S.async.compute_joined = true;
    S.async.joined_reason = (uint8_t)(unknown_producer ? AsyncJoin::WaitUnknown : AsyncJoin::WaitOther);
}

void JoinQueues(int waiting_queue, bool unknown_producer, int other_ring) {
    if (!g_async_compute) return;
    if (encq::Inline()) {
        JoinQueuesImpl(waiting_queue, unknown_producer, other_ring);
        return;
    }
    encq::Defer([=] { JoinQueuesImpl(waiting_queue, unknown_producer, other_ring); });
}

void SetCpComputeRing(int ring) { g_cp_ring = ring; }

AsyncComputeCounts GetAsyncComputeCounts() {
    AsyncComputeCounts c;
    c.on = g_async_compute;
    c.eligible = g_async_stats.eligible.load(std::memory_order_relaxed);
    for (const auto& j : g_async_stats.joined) c.joined += j.load(std::memory_order_relaxed);
    c.cross_waits = g_async_stats.cross_waits.load(std::memory_order_relaxed);
    c.alias_skipped = g_async_stats.alias_skipped.load(std::memory_order_relaxed);
    return c;
}

void DebugGpuWaitQueue(void* shared_event, uint64_t value, int queue) {
    if (queue != kQueueCompute || !g_async_compute) {
        DebugGpuWait(shared_event, value);
        return;
    }
    id<MTLSharedEvent> ev = (__bridge id<MTLSharedEvent>)shared_event;
    encq::Run([=] {
        if (!S.enabled.load(std::memory_order_acquire)) return;
        AsyncScope scope;
        if (S.be->OpenEncoder() != GnmEncoder::None) S.be->EndEncoder();
        S.be->QueueWait(ev, value);
    });
}

void FlushImpl(bool wait) {
    if (!S.enabled.load(std::memory_order_acquire)) return;
    @autoreleasepool {
        CommitAsync();
        Commit();
        if (wait) {
            WaitAll();
        }
    }
}

// Flush(true) returns once the GPU finished everything submitted so far (CPU reads follow).
void Flush(bool wait) {
    g_quad_cp_demand.store(0, std::memory_order_relaxed); // the draws before this end their command buffer
    if (wait) encq::Run([] { FlushImpl(true); });
    else encq::Defer([] { FlushImpl(false); });
}

void FlushCompute() {
    encq::Defer([] { FlushComputeImpl(); });
}

void DebugSetComputeHoldNs(uint64_t ns) {
    g_hold.bound_ns.store(ns ? ns : kHoldNs);
}

ComputeHoldStats GetComputeHoldStats() {
    ComputeHoldStats s;
    s.held = g_hold.held.load();
    s.by_time = g_hold.by_time.load();
    s.by_backlog = g_hold.by_backlog.load();
    s.holding = g_hold.since.load() != 0;
    return s;
}

EncodeCounts GetEncodeCounts() {
    EncodeCounts c;
    encq::Run([&] {
        std::lock_guard<std::mutex> lk(S.fence_mu);
        c.committed = S.committed_seq;
        c.compute_encoders = S.cencs_total;
        c.compute_barriers = S.cbarriers_total;
        c.render_passes = S.passes_total;
        c.occlusion_splits = S.occl_splits_total;
    });
    return c;
}

void NotifyGuestWriteImpl(uint64_t addr, uint64_t size, bool is_fill, uint32_t fill_value, bool cp_dma);

// The guest memory was just written by the CPU: the texture cache must see it before any
// later draw, and after the earlier ones.
void NotifyGuestWrite(uint64_t addr, uint64_t size, bool is_fill, uint32_t fill_value, bool cp_dma) {
    encq::DeferDraw([=] { NotifyGuestWriteImpl(addr, size, is_fill, fill_value, cp_dma); }, nullptr,
                    encq::JobKind::GuestWrite);
}

void NotifyGuestWriteImpl(uint64_t addr, uint64_t size, bool is_fill, uint32_t fill_value, bool cp_dma) {
    if (!S.enabled.load(std::memory_order_acquire)) return;
    if (cp_dma) {
        FlushPendingTess();
        FlushDeferredHleCopies();
    }
    // a CP DMA done on the CPU is GPU work writing exactly these bytes, as on the GPU path (GpuDmaImpl)
    if (cp_dma && S.tex) S.tex->NoteBufferWrite(addr, size, ++S.write_epoch);
    if (is_fill) {
        ClearByDccFill(addr, size, fill_value);
        auto it = S.meta.find(addr);
        if (it != S.meta.end()) {
            FlushPendingTess();
            ArmMetaClear(it->second, size, S.committed_seq + 1);
        }
    }
    if (S.tex) S.tex->InvalidateRange(addr, size, false);
}

// A draw prepared by the CP thread (Draw) for the encoder thread (DrawEncode).
struct VtxIn {
    BufferDesc bd;
    VertexFormatInfo vf;
};
// ---- PS4_GNM_PAR=<1-4> (off by default): preparation workers (ps4_gnm_prep_pool.h).
// First job: the slots of a triangle-expanded draw (ps4gnm_rect::BuildTriangleSlots), which need
// nothing but the draw's index memory. The CP queues it with the draw (QueueTriPrep) when no GPU work
// that is queued, encoded or in flight writes those indices (GuestRangeSettled: the bytes are then
// the ones the encoder would read), a worker builds the slots into the ticket's own memory, and the
// encoder copies them into the arena where it would have built them (DrawEncode); it builds them
// itself when no worker has started on them, when the inputs it works out differ from the ticket's,
// or when the draw has no ticket. Nothing else changes: arena memory, Metal calls and every write the
// guest can see stay on the encoder thread, in the queue's order.
// What the threads share:
//   the ticket (state word; job inputs and outputs)   ps4_gnm_prep_pool.h's hand-over rule, no lock
//   DrawRec::prep                                      the CP until the draw is queued, then the encoder
//   guest index memory                                 read only (as the encoder reads it, earlier)
//   g_par_stats                                        relaxed atomic counters
// A worker never touches S, the arena, the texture cache, Metal or the log.
// PS4_GNM_PAR_CHECK=<n> (debug): the encoder also builds the slots of every n-th prepared draw itself
// and counts the ones that differ (the [gnm-par] line's "differ").
struct TriSlotJob {
    const void* src = nullptr; // index memory, null for a non-indexed draw
    bool i32 = false;
    uint32_t count = 0;
    ps4gnm_rect::Assembly how = ps4gnm_rect::Assembly::List;
    std::vector<uint32_t> slots; // only grows: no fill per job
    uint32_t n = 0, first = 0, range = 0;
    void Run() {
        const size_t need = (size_t)ps4gnm_rect::MaxTriangleSlots(count, how) + 1;
        if (slots.size() < need) slots.resize(need);
        n = ps4gnm_rect::BuildTriangleSlots(src, i32, count, how, slots.data(), &first, &range);
    }
};
using TriPrepPool = ps4gnm::PrepPool<TriSlotJob>;
constexpr uint64_t kParMaxSlots = 32768; // per ticket: 128 KiB at most, kept
constexpr size_t kParTickets = 1024;
struct ParStats {
    std::atomic<uint64_t> used{0}, input_miss{0}, unsettled{0}, too_big{0}, checked{0}, differ{0};
} g_par_stats;
std::atomic<uint32_t> g_par_check{0}; // every n-th prepared draw, 0: none
// The pool, or null (off). Never destroyed: its workers sleep until the process ends.
TriPrepPool* ParPool() {
    static TriPrepPool* const pool = []() -> TriPrepPool* {
        const char* v = getenv("PS4_GNM_PAR");
        if (!v || !*v || !strcmp(v, "0")) return nullptr;
        if (v[1] || v[0] < '1' || v[0] > '4') {
            fprintf(stderr, "[gnm-draw] FATAL: PS4_GNM_PAR=%s (1-4: preparation workers, 0 or unset: none)\n", v);
            abort();
        }
        if (const char* c = getenv("PS4_GNM_PAR_CHECK"))
            g_par_check.store(std::max(1u, (uint32_t)strtoul(c, nullptr, 10)), std::memory_order_relaxed);
        TriPrepPool* p = new TriPrepPool(kParTickets);
        p->Start((unsigned)(v[0] - '0'), [](unsigned i) {
            char name[32];
            snprintf(name, sizeof(name), "GNM Prep %u", i);
            pthread_setname_np(name);
            pthread_set_qos_class_self_np(QOS_CLASS_USER_INTERACTIVE, 0);
        });
        fprintf(stderr, "[gnm-draw] preparation workers on (PS4_GNM_PAR=%s): triangle slots%s\n", v,
                g_par_check.load(std::memory_order_relaxed) ? ", results checked (PS4_GNM_PAR_CHECK)" : "");
        return p;
    }();
    return pool;
}

// PS4_GNM_FILL_HLE=3: what the CP would have used for a draw or dispatch, with the fills it knows laid
// over its reads. Taken when it is prepared, compared when it is encoded (CheckFill).
struct FillCheck {
    struct Stage {
        std::vector<uint32_t> flat;
        std::vector<std::array<uint64_t, 2>> reads;
        std::vector<uint8_t> used, before; // the bytes of `reads`: with the fills; as in memory
    } stage[2];
    std::vector<std::array<uint32_t, 4>> sharps; // of the vertex attributes (stage 0)
    std::shared_ptr<GnmKnownWrites::Write> fill; // the last one among what it reads
    uint64_t ns = 0, job = 0, fills = 0;         // when; the jobs and fills so far
};

// CP thread. Null: no table of the stages (null: no such stage) is written by a fill still pending.
static std::unique_ptr<FillCheck> TakeFillCheck(const Shader* const (&s)[2], const uint32_t* const (&ud)[2],
                                                const std::vector<std::array<uint64_t, 2>>* const (&reads)[2], bool vertex) {
    if (g_known_writes.Empty()) return nullptr;
    const uint64_t completed = S.completed_pub.load();
    std::shared_ptr<GnmKnownWrites::Write> fill;
    for (int k = 0; k < 2; ++k) {
        if (!s[k]) continue;
        for (const auto& read : *reads[k])
            if (auto w = g_known_writes.Last(read[0], read[1], completed); w && (!fill || fill->number < w->number))
                fill = std::move(w);
    }
    if (!fill) return nullptr;
    auto c = std::make_unique<FillCheck>();
    c->fill = std::move(fill);
    c->ns = HostNs();
    c->job = encq::pushed.load(std::memory_order_relaxed);
    c->fills = g_known_writes.Noted();
    t_known_reads = true;
    for (int k = 0; k < 2; ++k)
        if (s[k]) BuildFlat(s[k], ud[k], &c->stage[k].flat, &c->stage[k].reads);
    if (vertex) {
        c->sharps.resize(s[0]->attrs.size());
        for (uint32_t i = 0; i < c->sharps.size(); ++i)
            gcn_shader_fetch_vertex_attrib_sharp(s[0]->sh, i, ud[0], ReadGuest, S.ctx, c->sharps[i].data());
    }
    t_known_reads = false;
    for (FillCheck::Stage& g : c->stage)
        for (const auto& read : g.reads) {
            const size_t at = g.before.size();
            g.before.resize(at + read[1]);
            if (!ReadGuest(S.ctx, read[0], g.before.data() + at, read[1])) memset(g.before.data() + at, 0, read[1]);
            g.used.insert(g.used.end(), g.before.begin() + (ptrdiff_t)at, g.before.end());
            g_known_writes.Apply(read[0], g.used.data() + at, read[1], completed);
        }
    return c;
}

// Encoder, after ResolveFlatHazards (refreshed: it read the tables again): the tables are now what
// the draw or dispatch has to use. name, at, count: to tell it apart (its indices or its program).
static void CheckFill(const FillCheck& c, const FlatStage* st, uint32_t n, uint64_t snap, bool refreshed, const char* name,
                      uint64_t at, uint32_t count) {
    g_fill_stats.seen.fetch_add(1, std::memory_order_relaxed);
    // A write the CP does not know of: PS4_GNM_FILL_HLE=1 would read the tables again too.
    for (const FillCheck::Stage& g : c.stage)
        for (const auto& read : g.reads)
            for (const auto& writes : S.other_writes)
                if (writes.OverlapsAfter(read[0], read[1], snap)) {
                    g_fill_stats.again.fetch_add(1, std::memory_order_relaxed);
                    return;
                }
    const double ms = (double)(HostNs() - c.ns) / 1e6;
    const uint64_t jobs = encq::done.load(std::memory_order_acquire);
    const auto log = [&](uint32_t k, const char* what, uint64_t addr, uint32_t now, uint32_t used, uint32_t before) {
        if (g_fill_diffs_logged.fetch_add(1, std::memory_order_relaxed) >= 200) return;
        fprintf(stderr, "[gnm-fillcheck] %s 0x%llx (%u), stage %u shader 0x%llx program 0x%llx: %s 0x%llx is 0x%x, the CP would use "
                        "0x%x (%s; memory held 0x%x then); last fill among its tables 0x%llx+0x%llx, %llu fills before it; "
                        "prepared %.2f ms and %lld jobs ago%s\n",
                name, (unsigned long long)at, count, k, (unsigned long long)st[k].s->code_addr,
                (unsigned long long)st[k].s->info.pgm_hash, what, (unsigned long long)addr, now, used,
                used != before ? "a fill's value" : "what memory held", before, (unsigned long long)c.fill->addr,
                (unsigned long long)c.fill->Bytes(), (unsigned long long)(c.fills - c.fill->number), ms,
                (long long)(jobs - c.job), refreshed ? "" : "; not read again: the picture has the CP's plain copy");
    };
    uint32_t wrong = 0;
    std::vector<uint8_t> now;
    for (uint32_t k = 0; k < n; ++k) {
        if (!st[k].s) continue;
        const FillCheck::Stage& g = c.stage[k];
        if (!refreshed) { // the CP's copy without the fills stands
            const size_t size = std::min(g.flat.size(), st[k].flat->size());
            for (size_t i = 0; i < size; ++i)
                if (g.flat[i] != (*st[k].flat)[i]) {
                    if (!wrong++) log(k, "user data dword", i, (*st[k].flat)[i], g.flat[i], (*st[k].flat)[i]);
                }
            continue;
        }
        size_t from = 0;
        for (const auto& read : g.reads) {
            now.resize(read[1]);
            if (ReadGuest(S.ctx, read[0], now.data(), read[1]))
                wrong += GnmFillDiffs(read[0], read[1], g.used.data() + from, g.before.data() + from, now.data(),
                                      [&](const GnmFillDiff& d) { log(k, "word", d.addr, d.now, d.used, d.before); });
            from += read[1];
        }
    }
    if (refreshed && st[0].s)
        for (uint32_t i = 0; i < c.sharps.size(); ++i) {
            uint32_t v[4] = {};
            gcn_shader_fetch_vertex_attrib_sharp(st[0].s->sh, i, st[0].ud, ReadGuest, S.ctx, v);
            for (uint32_t d = 0; d < 4; ++d)
                if (v[d] != c.sharps[i][d]) {
                    ++wrong;
                    log(0, "vertex attribute (number * 4 + dword)", i * 4 + d, v[d], c.sharps[i][d], c.sharps[i][d]);
                }
        }
    (wrong ? g_fill_stats.wrong : g_fill_stats.right).fetch_add(1, std::memory_order_relaxed);
    if (wrong && !refreshed) g_fill_stats.wrong_kept.fetch_add(1, std::memory_order_relaxed);
}

struct DrawRec {
    DrawArgs args;
    RenderState rs;
    RegSnap regs;
    bool trace = false;
    uint8_t stage_mode = 0; // 0: VsPs, 1: Tess (LsHsVsPs), 2: Gs (EsGsVsPs)
    Shader* vs = nullptr;
    Shader* ps = nullptr;
    // the PS reads parameters per vertex: the VS's capture and triangle expansion (VertexParamShaders)
    const Shader::RectList* tri = nullptr;
    TriPrepPool::Ticket* prep = nullptr; // PS4_GNM_PAR: its slots are being prepared (QueueTriPrep)
    Shader* ls_es = nullptr;
    Shader* hs_gs = nullptr;
    uint64_t vs_addr = 0, ps_addr = 0;
    uint64_t ls_es_addr = 0, hs_gs_addr = 0;
    uint32_t vs_ud[16] = {}, ps_ud[16] = {};
    uint32_t ls_es_ud[16] = {}, hs_gs_ud[16] = {};
    gcn_runtime_info vs_rt{}, ps_rt{};       // the stages' runtime state (ResolveFlatHazards)
    gcn_runtime_info ls_es_rt{}, hs_gs_rt{}; // LS/ES and HS/GS runtime state when stage_mode != 0
    uint64_t table_snap = 0;                 // TableReadBegin when the CP read guest memory for it
    std::vector<uint32_t> vs_flat, ps_flat;
    std::vector<uint32_t> ls_es_flat, hs_gs_flat;
    std::vector<std::array<uint64_t, 2>> vs_reads, ps_reads, ls_es_reads, hs_gs_reads;
    std::vector<VtxIn> vtx;
    StageImages vs_img, ps_img;
    StageImages ls_es_img, hs_gs_img;
    std::unique_ptr<FillCheck> check; // PS4_GNM_FILL_HLE=3
    // ready for the next draw, keeping the capacity of the vectors. Draw() sets everything else
    // (rs is reset by DecodeRenderState, regs entirely written by Capture).
    void Recycle() {
        args = DrawArgs{};
        trace = false;
        vs = ps = nullptr;
        vs_addr = ps_addr = 0;
        memset(vs_ud, 0, sizeof(vs_ud));
        memset(ps_ud, 0, sizeof(ps_ud));
        vs_flat.clear();
        ps_flat.clear();
        vs_reads.clear();
        ps_reads.clear();
        ls_es_reads.clear();
        hs_gs_reads.clear();
        vtx.clear();
        vs_img.Clear();
        ps_img.Clear();
        check.reset();
        if (stage_mode != 0) {
            stage_mode = 0;
            ls_es = hs_gs = nullptr;
            ls_es_addr = hs_gs_addr = 0;
            memset(ls_es_ud, 0, sizeof(ls_es_ud));
            memset(hs_gs_ud, 0, sizeof(hs_gs_ud));
            ls_es_flat.clear();
            hs_gs_flat.clear();
            ls_es_img.Clear();
            hs_gs_img.Clear();
        }
    }
};
void DrawEncode(DrawRec& r);

// CP thread, as the last thing before the draw is queued (r is complete): PS4_GNM_PAR's ticket for
// the slots of a triangle-expanded draw, where a worker would read what the encoder would.
void QueueTriPrep(TriPrepPool* pool, DrawRec& r) {
    const DrawArgs& a = r.args;
    const ps4gnm_rect::Assembly how = TriAssembly(r.rs.raster.prim);
    if (!a.count) return;
    if (ps4gnm_rect::MaxTriangleSlots(a.count, how) > kParMaxSlots) {
        g_par_stats.too_big.fetch_add(1, std::memory_order_relaxed);
        return;
    }
    const uint8_t* src = nullptr;
    if (a.indexed) {
        const uint64_t isz = a.index_type == 1 ? 4 : 2;
        const uint64_t addr = a.index_base + (uint64_t)a.index_offset * isz, bytes = (uint64_t)a.count * isz;
        if (!a.index_base || !S.ctx || addr < a.index_base || addr >= S.ctx->mem_size || bytes > S.ctx->mem_size - addr ||
            !GuestAddressMapped(S.ctx, addr) || !GuestAddressMapped(S.ctx, addr + bytes - 1))
            return; // the encoder skips or reports it
        if (GuestRangeSettled(addr, bytes) == Settled::No) {
            g_par_stats.unsettled.fetch_add(1, std::memory_order_relaxed);
            return;
        }
        src = S.ctx->mem_base + addr;
    }
    TriPrepPool::Ticket* t = pool->Begin();
    if (!t) return;
    t->job.src = src;
    t->job.i32 = a.index_type == 1;
    t->job.count = a.count;
    t->job.how = how;
    r.prep = t;
    pool->Queue(t);
}

// Encoder: a draw that ended before it took its ticket (skipped, or no expansion after all).
void DropTriPrep(DrawRec& r) {
    TriPrepPool::Ticket* t = r.prep;
    if (!t) return;
    r.prep = nullptr;
    if (ParPool()->Take(t)) ParPool()->Release(t);
}

bool RefreshVertexInputs(DrawRec& r, const Shader* s, const uint32_t ud[16]) {
    r.vtx.resize(s->attrs.size());
    for (uint32_t i = 0; i < s->attrs.size(); ++i) {
        uint32_t sharp[4] = {};
        gcn_shader_fetch_vertex_attrib_sharp(s->sh, i, ud, ReadGuest, S.ctx, sharp);
        VtxIn& vi = r.vtx[i];
        DecodeBuffer(sharp, &vi.bd);
        vi.vf = GetVertexFormat(vi.bd.raw_dfmt, vi.bd.raw_nfmt);
        if (s->info.msl_first_free_buffer + i > 30 || !vi.vf.mtl_vertex_format) {
            NoteSkip(SkipReason::VertexFormat);
            return false;
        }
        if ((vi.bd.stride & 3) || (vi.bd.address & 3)) {
            NoteSkip(SkipReason::VertexAlign);
            return false;
        }
    }
    return true;
}

// Draw and dispatch records are reused, so preparing and retiring one does not allocate. Taken
// by the CP thread, returned by the encoder.
template <class T>
struct RecPool {
    static constexpr size_t kBatch = 64;
    std::mutex mu;
    std::vector<T*> free; // batches returned by Put
    T* Get() {
        static thread_local std::vector<T*> mine;
        if (mine.empty()) {
            std::lock_guard<std::mutex> lk(mu);
            mine.swap(free);
        }
        if (mine.empty()) return new T();
        T* p = mine.back();
        mine.pop_back();
        return p;
    }
    void Put(T* p) {
        p->Recycle();
        static thread_local std::vector<T*> back;
        back.push_back(p);
        if (back.size() < kBatch) return;
        std::lock_guard<std::mutex> lk(mu);
        if (free.size() < 8 * kBatch) free.insert(free.end(), back.begin(), back.end());
        else
            for (T* q : back) delete q;
        back.clear();
    }
    // returns a record that did not reach the encoder
    struct Back {
        RecPool* pool;
        void operator()(T* p) const { pool->Put(p); }
    };
};
RecPool<DrawRec> g_draw_recs;

bool GuestRangeOk(uint64_t addr, uint64_t size) {
    const GuestContext* ctx = S.ctx;
    return ctx && addr && size && addr < ctx->mem_size && size <= ctx->mem_size - addr;
}

// Frame capture: an indirect draw the GPU path cannot take; the caller reads its arguments and
// issues it again as a direct draw (the next pass of the capture).
constexpr const char* kCapIndirectFallback = "indirect draw replaced by a direct draw (next pass)";

bool PrepareTessDraw(const uint32_t* regs, const DrawArgs& args,
                     std::unique_ptr<DrawRec, RecPool<DrawRec>::Back> rp,
                     TableReadCp& table_read) {
    DrawRec& r = *rp;
    RenderState& rs = r.rs;
    if (rs.raster.cull_front_and_back) return true;
    if (args.indirect_addr != 0) {
        NoteIndirectFallback(IndirectFallback::Emulation, rs.raster.prim);
        cap::SetSkipped(kCapIndirectFallback);
        return false;
    }

    DrainAsyncCompiles();

    gcn_stage_from_regs(regs, 0x10000, GCN_HW_LS, &r.ls_es_addr, r.ls_es_ud);
    gcn_stage_from_regs(regs, 0x10000, GCN_HW_HS, &r.hs_gs_addr, r.hs_gs_ud);
    gcn_stage_from_regs(regs, 0x10000, GCN_HW_VS, &r.vs_addr, r.vs_ud);
    gcn_stage_from_regs(regs, 0x10000, GCN_HW_PS, &r.ps_addr, r.ps_ud);

    // 1. Translate HS first so its tessellation constant buffer V# provides ls_stride for LS.
    gcn_runtime_info_from_regs(regs, 0x10000, GCN_HW_HS, GCN_SW_TESS_CONTROL, &S.profile, &r.hs_gs_rt);
    Shader* hs = GetShader(GCN_HW_HS, GCN_SW_TESS_CONTROL, r.hs_gs_rt, r.hs_gs_addr, r.hs_gs_ud, false);
    if (!hs) {
        NoteSkip(SkipReason::ShaderStages);
        RLog("skip-hs", "%s skipped: HS 0x%llx unavailable", args.name, (unsigned long long)r.hs_gs_addr);
        return true;
    }

    // 2. Read ls_stride from the HS tessellation constant buffer V# and translate LS.
    gcn_runtime_info_from_regs(regs, 0x10000, GCN_HW_LS, GCN_SW_VERTEX, &S.profile, &r.ls_es_rt);
    uint32_t ls_stride = GmCpGuarded([&](gcn_read_guest_fn read) {
        GcnGuestMemory mem{};
        mem.read = read;
        mem.ctx = S.ctx;
        return gcn_read_tess_ls_stride(&hs->info, r.hs_gs_ud, 16, mem);
    });
    if (ls_stride != 0) r.ls_es_rt.ls.ls_stride = ls_stride;
    Shader* ls = GetShader(GCN_HW_LS, GCN_SW_VERTEX, r.ls_es_rt, r.ls_es_addr, r.ls_es_ud, false);
    if (!ls) {
        NoteSkip(SkipReason::VsUnavailable);
        RLog("skip-ls", "%s skipped: LS 0x%llx unavailable", args.name, (unsigned long long)r.ls_es_addr);
        return true;
    }

    // 3. Translate DS (HW VS running as SW TessEval).
    gcn_runtime_info_from_regs(regs, 0x10000, GCN_HW_VS, GCN_SW_TESS_EVAL, &S.profile, &r.vs_rt);
    Shader* vs = GetShader(GCN_HW_VS, GCN_SW_TESS_EVAL, r.vs_rt, r.vs_addr, r.vs_ud, false);
    if (!vs) {
        NoteSkip(SkipReason::VsUnavailable);
        RLog("skip-ds", "%s skipped: DS 0x%llx unavailable", args.name, (unsigned long long)r.vs_addr);
        return true;
    }

    // 4. Translate PS if bound.
    Shader* ps = nullptr;
    if (r.ps_addr) {
        gcn_runtime_info_from_regs(regs, 0x10000, GCN_HW_PS, GCN_SW_FRAGMENT, &S.profile, &r.ps_rt);
        for (int i = 0; i < 8; ++i) {
            if (!r.ps_rt.fs.color_buffers[i].data_format) continue;
            const CompMapping& ex = rs.color[i].export_swizzle;
            for (int k = 0; k < 4; ++k) r.ps_rt.fs.color_buffers[i].swizzle[k] = (uint8_t)ex[k];
        }
        DropUnboundZExport(r.ps_rt, rs);
        ps = GetDrawShader(GCN_HW_PS, GCN_SW_FRAGMENT, r.ps_rt, r.ps_addr, r.ps_ud, rs.depth.bound);
        if (ps && !ps->fn && ShaderCompiling(ps)) {
            NoteDrawPendingCompile();
            g_hitch.pending_draws++;
            return true;
        }
        if (!ps || !ps->fn) {
            NoteSkip(SkipReason::PsUnavailable);
            RLog("skip-ps", "%s skipped: PS 0x%llx unavailable", args.name, (unsigned long long)r.ps_addr);
            return true;
        }
    }

    // 5. Build flattened user data and decode stage images for LS, HS, DS, PS.
    StageFlat(6, ls, r.ls_es_ud);
    r.ls_es_flat = S.flat_scratch[6];
    r.ls_es_reads = S.flat_reads[6];
    StageFlat(5, hs, r.hs_gs_ud);
    r.hs_gs_flat = S.flat_scratch[5];
    r.hs_gs_reads = S.flat_reads[5];
    StageFlat(0, vs, r.vs_ud);
    r.vs_flat = S.flat_scratch[0];
    r.vs_reads = S.flat_reads[0];
    if (ps) {
        StageFlat(1, ps, r.ps_ud);
        r.ps_flat = S.flat_scratch[1];
        r.ps_reads = S.flat_reads[1];
    }
    DecodeStageImages(ls, r.ls_es_flat, &r.ls_es_img);
    DecodeStageImages(hs, r.hs_gs_flat, &r.hs_gs_img);
    DecodeStageImages(vs, r.vs_flat, &r.vs_img);
    if (ps) DecodeStageImages(ps, r.ps_flat, &r.ps_img);

    r.stage_mode = 1;
    r.ls_es = ls;
    r.hs_gs = hs;
    r.vs = vs;
    r.ps = ps;
    if (cap::g_pass) {
        cap::NoteStage("vs", vs, r.vs_ud);
        if (ps) cap::NoteStage("ps", ps, r.ps_ud);
    }
    r.regs.Capture(regs);
    table_read.armed = false;
    encq::Defer([rec = rp.release()] {
        DrawEncode(*rec);
        g_draw_recs.Put(rec);
    });
    return true;
}

bool PrepareGsDraw(const uint32_t* regs, const DrawArgs& args,
                   std::unique_ptr<DrawRec, RecPool<DrawRec>::Back> rp,
                   TableReadCp& table_read) {
    DrawRec& r = *rp;
    RenderState& rs = r.rs;
    if (rs.raster.cull_front_and_back) return true;
    if (args.indirect_addr != 0) {
        const uint64_t isz = args.index_type == 1 ? 4 : 2;
        if (!GuestRangeOk(args.indirect_addr, args.indexed ? 20 : 16) || (args.indirect_addr & 3) ||
            (args.indexed && (!args.index_base || !args.max_index ||
                              !GuestRangeOk(args.index_base, (uint64_t)args.max_index * isz)))) {
            NoteIndirectFallback(IndirectFallback::Range, rs.raster.prim);
            cap::SetSkipped(kCapIndirectFallback);
            return false;
        }
    }

    DrainAsyncCompiles();

    gcn_stage_from_regs(regs, 0x10000, GCN_HW_ES, &r.ls_es_addr, r.ls_es_ud);
    gcn_stage_from_regs(regs, 0x10000, GCN_HW_GS, &r.hs_gs_addr, r.hs_gs_ud);
    gcn_stage_from_regs(regs, 0x10000, GCN_HW_VS, &r.vs_addr, r.vs_ud);
    gcn_stage_from_regs(regs, 0x10000, GCN_HW_PS, &r.ps_addr, r.ps_ud);

    // 1. Translate ES (HW ES running as SW Vertex).
    gcn_runtime_info_from_regs(regs, 0x10000, GCN_HW_ES, GCN_SW_VERTEX, &S.profile, &r.ls_es_rt);
    r.ls_es_rt.vs_sw.tess_emulated_primitive = false;
    Shader* es = GetShader(GCN_HW_ES, GCN_SW_VERTEX, r.ls_es_rt, r.ls_es_addr, r.ls_es_ud, false);
    if (!es) {
        NoteSkip(SkipReason::VsUnavailable);
        RLog("skip-es", "%s skipped: ES 0x%llx unavailable", args.name, (unsigned long long)r.ls_es_addr);
        return true;
    }

    // 2. Translate GS (with copy VS metadata from HW VS).
    gcn_runtime_info_from_regs(regs, 0x10000, GCN_HW_GS, GCN_SW_GEOMETRY, &S.profile, &r.hs_gs_rt);
    if (r.hs_gs_rt.gs.vs_copy_addr != 0) {
        uint32_t copy_size = 0;
        uint64_t copy_hash = 0;
        if (gcn_find_binary_info(ReadGuest, S.ctx, r.hs_gs_rt.gs.vs_copy_addr, &copy_size, &copy_hash)) {
            r.hs_gs_rt.gs.vs_copy_size = copy_size;
            r.hs_gs_rt.gs.vs_copy_hash = copy_hash;
        }
    }
    Shader* gs = GetShader(GCN_HW_GS, GCN_SW_GEOMETRY, r.hs_gs_rt, r.hs_gs_addr, r.hs_gs_ud, false);
    if (!gs) {
        NoteSkip(SkipReason::ShaderStages);
        RLog("skip-gs", "%s skipped: GS 0x%llx unavailable", args.name, (unsigned long long)r.hs_gs_addr);
        return true;
    }

    // 3. Translate PS if bound.
    Shader* ps = nullptr;
    if (r.ps_addr) {
        gcn_runtime_info_from_regs(regs, 0x10000, GCN_HW_PS, GCN_SW_FRAGMENT, &S.profile, &r.ps_rt);
        for (int i = 0; i < 8; ++i) {
            if (!r.ps_rt.fs.color_buffers[i].data_format) continue;
            const CompMapping& ex = rs.color[i].export_swizzle;
            for (int k = 0; k < 4; ++k) r.ps_rt.fs.color_buffers[i].swizzle[k] = (uint8_t)ex[k];
        }
        DropUnboundZExport(r.ps_rt, rs);
        ps = GetDrawShader(GCN_HW_PS, GCN_SW_FRAGMENT, r.ps_rt, r.ps_addr, r.ps_ud, rs.depth.bound);
        if (ps && !ps->fn && ShaderCompiling(ps)) {
            NoteDrawPendingCompile();
            g_hitch.pending_draws++;
            return true;
        }
        if (!ps || !ps->fn) {
            NoteSkip(SkipReason::PsUnavailable);
            RLog("skip-ps", "%s skipped: PS 0x%llx unavailable", args.name, (unsigned long long)r.ps_addr);
            return true;
        }
    }

    // 4. Build flattened user data and decode stage images for ES, GS, PS.
    StageFlat(4, es, r.ls_es_ud);
    r.ls_es_flat = S.flat_scratch[4];
    r.ls_es_reads = S.flat_reads[4];
    StageFlat(3, gs, r.hs_gs_ud);
    r.hs_gs_flat = S.flat_scratch[3];
    r.hs_gs_reads = S.flat_reads[3];
    if (ps) {
        StageFlat(1, ps, r.ps_ud);
        r.ps_flat = S.flat_scratch[1];
        r.ps_reads = S.flat_reads[1];
    }
    DecodeStageImages(es, r.ls_es_flat, &r.ls_es_img);
    DecodeStageImages(gs, r.hs_gs_flat, &r.hs_gs_img);
    if (ps) DecodeStageImages(ps, r.ps_flat, &r.ps_img);

    r.stage_mode = 2;
    r.ls_es = es;
    r.hs_gs = gs;
    r.ps = ps;
    if (cap::g_pass && ps) cap::NoteStage("ps", ps, r.ps_ud);
    r.regs.Capture(regs);
    table_read.armed = false;
    encq::Defer([rec = rp.release()] {
        DrawEncode(*rec);
        g_draw_recs.Put(rec);
    });
    return true;
}

bool Draw(GuestContext* ctx, const uint32_t* regs, const DrawArgs& args) {
    if (!Init(ctx) || S.hung) return true;
    GmCpQueue(kQueueGfx);
    // a draw reads guest memory on the CPU (resource tables, vertex fetch sharps, index buffers,
    // indirect arguments, sampled textures): after the tickets its queue synchronized with
    GmCpOrder();
    @autoreleasepool {
        cap::CpScope cap_scope("draw", "gfx", args.name, regs);
        if (cap::g_pass) cap::NoteDraw(args);
        std::unique_ptr<DrawRec, RecPool<DrawRec>::Back> rp(g_draw_recs.Get(), {&g_draw_recs});
        DrawRec& r = *rp;
        TableReadCp table_read; // before anything here reads guest memory
        const KnownReads known_reads;
        r.table_snap = TableReadBegin();
        r.args = args;
        RenderState& rs = r.rs;
        static RenderStateMemo& rs_memo = *new RenderStateMemo; // CP thread
        rs_memo.Decode(regs, &rs);
        for (int i = 0; i < 8; ++i) {
            rs.color[i].extent_width = S.cb_extent[i] & 0xFFFF;
            rs.color[i].extent_height = S.cb_extent[i] >> 16;
        }
        rs.depth.extent_width = S.db_extent & 0xFFFF;
        rs.depth.extent_height = S.db_extent >> 16;
        if (rs.scissor_empty)
            RLog("scissor-input",
                 "%s: empty scissor raw screen=%08x/%08x window=%08x/%08x generic=%08x/%08x offset=%08x "
                 "mode=%08x vp0=%08x/%08x scale=%08x target=%ux%u viewports=%u",
                 args.name, regs[reg::PA_SC_SCREEN_SCISSOR_TL], regs[reg::PA_SC_SCREEN_SCISSOR_BR],
                 regs[reg::PA_SC_WINDOW_SCISSOR_TL], regs[reg::PA_SC_WINDOW_SCISSOR_BR],
                 regs[reg::PA_SC_GENERIC_SCISSOR_TL], regs[reg::PA_SC_GENERIC_SCISSOR_BR],
                 regs[reg::PA_SC_WINDOW_OFFSET], regs[reg::PA_SC_MODE_CNTL_0],
                 regs[reg::PA_SC_VPORT_SCISSOR_0_TL], regs[reg::PA_SC_VPORT_SCISSOR_0_TL + 1],
                 regs[reg::PA_CL_VPORT_XSCALE], rs.render_width, rs.render_height, rs.num_viewports);
        const bool trace = r.trace = ShouldTrace();

        // ---- FilterDraw
        if (trace && rs.color_mode != 1)
            fprintf(stderr, "[gnm-trace] %s color_mode=%u cb0=0x%llx %ux%u s%u fmt %u/%u fc=%d cmask=0x%llx cb1=0x%llx %ux%u s%u\n",
                    args.name, rs.color_mode, (unsigned long long)rs.color[0].address, rs.color[0].pitch,
                    rs.color[0].height, rs.color[0].num_samples, rs.color[0].raw_format, rs.color[0].raw_number_type,
                    rs.color[0].fast_clear, (unsigned long long)rs.color[0].cmask_address,
                    (unsigned long long)rs.color[1].address, rs.color[1].pitch, rs.color[1].height,
                    rs.color[1].num_samples);
        if (rs.color_mode == 2 || rs.color_mode == 5) { // EliminateFastClear / FmaskDecompress
            cap::SetSkipped("fast-clear elimination / FMASK decompress (renderer operation, not a shader pass)");
            encq::Defer([rec = rp.release()] {
                EliminateFastClear(rec->rs);
                g_draw_recs.Put(rec);
            });
            return true;
        }
        if (rs.color_mode == 3) {
            cap::SetSkipped("MSAA resolve (renderer operation, not a shader pass)");
            encq::Defer([rec = rp.release()] {
                ResolvePass(rec->rs);
                g_draw_recs.Put(rec);
            });
            return true;
        }
        if (rs.color_mode == 0 && (regs[0xA000] & 0x60) != 0 && !rs.ds.depth_test && !rs.ds.stencil_test &&
            rs.depth.bound && regs[0x2C08] == 0 && (regs[0x2C09] & 0xFF) == 0) {
            cap::SetSkipped("DB depth/stencil decompress (renderer operation, not a shader pass)");
            if (rs.depth.z_read_address && rs.depth.z_write_address &&
                rs.depth.z_read_address != rs.depth.z_write_address) {
                encq::Defer([rec = rp.release()] {
                    DepthDecompressCopy(rec->rs.depth);
                    g_draw_recs.Put(rec);
                });
            }
            return true;
        }
        const bool indirect = args.indirect_addr != 0;
        if (rs.raster.prim == PrimitiveType::None || (!indirect && args.count == 0)) return true;
        if (args.count > (16u << 20) || args.num_instances > (1u << 20)) {
            RLog("draw-count", "%s: implausible draw (count %u instances %u); skipped", args.name, args.count,
                 args.num_instances);
            NoteSkip(SkipReason::DrawCount);
            return true;
        }
        const uint32_t stages = regs[0xA2D5]; // VGT_SHADER_STAGES_EN
        if (stages & 0x3Fu) {
            const uint32_t ls_en = stages & 0x03u;
            const uint32_t hs_en = (stages >> 2) & 0x01u;
            const uint32_t es_en = (stages >> 3) & 0x03u;
            const uint32_t gs_en = (stages >> 5) & 0x01u;
            if (ls_en && hs_en && !es_en && !gs_en) {
                return PrepareTessDraw(regs, args, std::move(rp), table_read);
            }
            if (es_en && gs_en && !ls_en && !hs_en) {
                return PrepareGsDraw(regs, args, std::move(rp), table_read);
            }
            RLog("stages", "%s: unsupported shader stages enabled (VGT_SHADER_STAGES_EN=0x%x)", args.name, stages);
            NoteSkip(SkipReason::ShaderStages);
            return true;
        }
        if (rs.raster.cull_front_and_back) return true;

        // ---- shaders
        gcn_runtime_info vs_rt{}, ps_rt{};
        gcn_runtime_info_from_regs(regs, 0x10000, GCN_HW_VS, GCN_SW_VERTEX, &S.profile, &vs_rt);
        vs_rt.vs_sw.tess_emulated_primitive = false; // quad lists are expanded to triangles here
        uint64_t& vs_addr = r.vs_addr;
        uint64_t& ps_addr = r.ps_addr;
        uint32_t* const vs_ud = r.vs_ud;
        uint32_t* const ps_ud = r.ps_ud;
        gcn_stage_from_regs(regs, 0x10000, GCN_HW_VS, &vs_addr, vs_ud);
        gcn_stage_from_regs(regs, 0x10000, GCN_HW_PS, &ps_addr, ps_ud);
        DrainAsyncCompiles();
        Shader* vs = GetDrawShader(GCN_HW_VS, GCN_SW_VERTEX, vs_rt, vs_addr, vs_ud, rs.depth.bound);
        if (vs && !vs->fn && ShaderCompiling(vs)) { // still compiling in the background
            NoteDrawPendingCompile();
            g_hitch.pending_draws++;
            return true;
        }
        if (!vs || !vs->fn) {
            NoteSkip(SkipReason::VsUnavailable);
            RLog("skip-vs", "%s skipped: VS 0x%llx unavailable", args.name, (unsigned long long)vs_addr);
            return true;
        }
        if (indirect) {
            // The GPU path cannot write baseVertex / startInstance into user SGPRs. It is exact
            // when those SGPRs only feed the fetch shader's index offsets, which the recompiled
            // shader takes from Metal's base vertex / base instance instead.
            const auto& in = vs->info;
            IndirectFallback why = IndirectFallback::Count;
            const bool bv_sgpr = args.base_vertex_ud >= 0 && (!in.has_fetch_shader || args.base_vertex_ud != in.vertex_offset_sgpr);
            const bool si_sgpr =
                args.start_instance_ud >= 0 && (!in.has_fetch_shader || args.start_instance_ud != in.instance_offset_sgpr);
            bool sgpr_by_gpu = false;
            // PS4_GNM_INDIRECT_SGPR=1 (lane C): shadPS4's indirect draw permutation instead
            // (RuntimeInfo vs.is_indirect, vertex/instance_sgpr_offset): the recompiled shader sets
            // those user SGPRs from Metal's base vertex / base instance, which the GPU takes from
            // the record, and takes them off the vertex / instance index when no fetch shader
            // offset adds them. The recompiler requires a fetch shader offset, if there is one, to
            // be that same SGPR. While the permutation compiles, the draw takes the CPU path. Only
            // the plain indirect path draws the record as it is (Metal's base vertex / instance =
            // the record's); RectLists, quad lists, emulated primitives and triangle expansions
            // (r.tri, below) draw through kernels with offsets of their own, so they take the CPU path.
            static const bool indirect_sgpr = getenv("PS4_GNM_INDIRECT_SGPR") != nullptr;
            if (indirect_sgpr && (bv_sgpr || si_sgpr) && !rs.raster.needs_emulation &&
                rs.raster.prim != PrimitiveType::RectList && rs.raster.prim != PrimitiveType::QuadList &&
                (!bv_sgpr || !in.has_fetch_shader || in.vertex_offset_sgpr < 0) &&
                (!si_sgpr || !in.has_fetch_shader || in.instance_offset_sgpr < 0)) {
                gcn_runtime_info ind_rt = vs_rt;
                ind_rt.vs_sw.is_indirect = true;
                ind_rt.vs_sw.vertex_sgpr_offset = args.base_vertex_ud >= 0 ? (uint16_t)(0x4C + args.base_vertex_ud) : 0;
                ind_rt.vs_sw.instance_sgpr_offset =
                    args.start_instance_ud >= 0 ? (uint16_t)(0x4C + args.start_instance_ud) : 0;
                Shader* ivs = GetDrawShader(GCN_HW_VS, GCN_SW_VERTEX, ind_rt, vs_addr, vs_ud, rs.depth.bound);
                if (ivs && ivs->fn) {
                    vs = ivs;
                    vs_rt = ind_rt;
                    sgpr_by_gpu = true;
                } else {
                    g_indirect_sgpr_pending.fetch_add(1, std::memory_order_relaxed);
                }
            }
            if ((bv_sgpr || si_sgpr) && !sgpr_by_gpu)
                why = IndirectFallback::UserSgpr;
            else if (regs[0xA102] != 0)
                why = IndirectFallback::IndxOffset;
            else if (args.indexed && !args.max_index)
                why = IndirectFallback::NoMaxIndex;
            if (why != IndirectFallback::Count) {
                NoteIndirectFallback(why, rs.raster.prim);
                cap::SetSkipped(kCapIndirectFallback);
                return false;
            }
        }
        if (rs.raster.prim == PrimitiveType::RectList && (!indirect || (!args.indexed && RectIndirectAvailable()))) {
            bool pending = false;
            while (!RectListShaders(vs, &pending) && pending && !rs.depth.bound) usleep(500); // GetDrawShader
            if (!RectListShaders(vs, &pending)) {
                if (pending) {
                    NoteDrawPendingCompile();
                    g_hitch.pending_draws++;
                } else {
                    NoteSkip(SkipReason::RectVariant);
                    RLog("rect-skip", "%s skipped: VS 0x%llx has no RectList variant", args.name,
                         (unsigned long long)vs_addr);
                }
                return true;
            }
        }
        Shader* ps = nullptr;
        if (ps_addr) {
            gcn_runtime_info_from_regs(regs, 0x10000, GCN_HW_PS, GCN_SW_FRAGMENT, &S.profile, &ps_rt);
            // Metal attachments absorb BGRA component swaps; only the remainder is applied by
            // the shader export.
            for (int i = 0; i < 8; ++i) {
                if (!ps_rt.fs.color_buffers[i].data_format) continue;
                const CompMapping& ex = rs.color[i].export_swizzle;
                for (int k = 0; k < 4; ++k) ps_rt.fs.color_buffers[i].swizzle[k] = (uint8_t)ex[k];
            }
            DropUnboundZExport(ps_rt, rs);
            ps = GetDrawShader(GCN_HW_PS, GCN_SW_FRAGMENT, ps_rt, ps_addr, ps_ud, rs.depth.bound);
            if (ps && !ps->fn && ShaderCompiling(ps)) { // still compiling in the background
                NoteDrawPendingCompile();
                g_hitch.pending_draws++;
                return true;
            }
            if (!ps || !ps->fn) {
                NoteSkip(SkipReason::PsUnavailable);
                RLog("skip-ps", "%s skipped: PS 0x%llx unavailable", args.name, (unsigned long long)ps_addr);
                return true;
            }
        }
        // A PS that reads parameters per vertex (v_interp_mov P0/P10/P20) or the I/J barycentrics
        // gets them from the triangle expansion of the VS (ps4_gnm_rectlist.h): Metal before
        // Apple10 GPUs has no access to the vertices of the primitive in a fragment shader.
        r.tri = nullptr;
        if (ps && (ps->info.vertex_param_locations || ps->info.barycentric_inputs)) {
            const PrimitiveType p = rs.raster.prim;
            if ((p != PrimitiveType::TriangleList && p != PrimitiveType::TriangleStrip &&
                 p != PrimitiveType::QuadList) ||
                (indirect && !TriIndirectAvailable())) {
                // shortcut: other primitives have no triangle expansion yet
                RLog("pv-skip", "%s skipped: PS 0x%llx reads parameters per vertex; no expansion of %s%s draws",
                     args.name, (unsigned long long)ps_addr, indirect ? "indirect " : "", NameOf(p));
                NoteSkip(SkipReason::VertexParams);
                return true;
            }
            bool pending = false;
            const Shader::RectList* tri = nullptr;
            while (!(tri = VertexParamShaders(vs, ps, &pending)) && pending && !rs.depth.bound) usleep(500);
            if (!tri) {
                if (pending) {
                    NoteDrawPendingCompile();
                    g_hitch.pending_draws++;
                } else {
                    NoteSkip(SkipReason::VertexParams);
                }
                return true;
            }
            r.tri = tri;
        }
        if (indirect && vs_rt.vs_sw.is_indirect) {
            // PS4_GNM_INDIRECT_SGPR's permutation draws only on the plain indirect path (above)
            if (r.tri) {
                g_indirect_sgpr_tri.fetch_add(1, std::memory_order_relaxed);
                NoteIndirectFallback(IndirectFallback::UserSgpr, rs.raster.prim);
                cap::SetSkipped(kCapIndirectFallback);
                return false;
            }
            g_indirect_sgpr_gpu.fetch_add(1, std::memory_order_relaxed);
        }

        if (indirect) {
            // what the encoder's GuestBuffer calls need (CPU fallback otherwise)
            // Quad lists are drawn on the GPU path too: a kernel converts their arguments and indices
            // behind the work that wrote them (EncodeQuadListIndirect); other emulated primitives
            // need the CPU's conversion of a known count.
            const uint64_t isz = args.index_type == 1 ? 4 : 2;
            const bool quads = rs.raster.prim == PrimitiveType::QuadList;
            // non-indexed RectLists too (EncodeRectListIndirect)
            const bool rects = rs.raster.prim == PrimitiveType::RectList && !args.indexed;
            IndirectFallback why = IndirectFallback::Count;
            if (rs.raster.needs_emulation && !(quads && QuadIndirectAvailable()) && !(rects && RectIndirectAvailable()) &&
                !r.tri)
                why = IndirectFallback::Emulation;
            else if (!GuestRangeOk(args.indirect_addr, args.indexed ? 20 : 16) || (args.indirect_addr & 3))
                why = IndirectFallback::Range;
            else if (args.indexed && (!args.index_base || !GuestRangeOk(args.index_base, (uint64_t)args.max_index * isz) ||
                                      (args.index_base & 3)))
                why = IndirectFallback::Range;
            else if (quads && !r.tri && args.indexed && QuadListIndexBytes(args.max_index) > kQuadIndirectMaxBytes)
                why = IndirectFallback::QuadSize;
            else if (quads && !r.tri && args.indexed) { // r.tri: EncodeTriangleIndirect, no quad pool
                // the command buffer's pools (kQuadSeqMaxBytes); CP thread only adds
                const uint64_t worst = (QuadListIndexBytes(args.max_index) + 15) & ~15ull;
                if (g_quad_cp_demand.load(std::memory_order_relaxed) + worst > kQuadSeqMaxBytes)
                    why = IndirectFallback::QuadSize;
                else
                    g_quad_cp_demand.fetch_add(worst, std::memory_order_relaxed);
            }
            if (why != IndirectFallback::Count) {
                NoteIndirectFallback(why, rs.raster.prim);
                cap::SetSkipped(kCapIndirectFallback);
                return false;
            }
        }

        // ---- vertex input sharps (guest memory; the encoder binds the buffers)
        const uint32_t vb_first = vs->info.msl_first_free_buffer;
        r.vtx.resize(vs->attrs.size());
        for (uint32_t i = 0; i < vs->attrs.size(); ++i) {
            VtxIn& vi = r.vtx[i];
            uint32_t v[4] = {};
            GmCpGuarded([&](gcn_read_guest_fn read) {
                return gcn_shader_fetch_vertex_attrib_sharp(vs->sh, i, vs_ud, read, S.ctx, v);
            });
            DecodeBuffer(v, &vi.bd);
            vi.vf = GetVertexFormat(vi.bd.raw_dfmt, vi.bd.raw_nfmt);
            const uint32_t slot = vb_first + i;
            // (gcn IsVertexFormatFetchable mirrors the format table: such a V# is read in the shader)
            if (slot > 30 || !vi.vf.mtl_vertex_format) {
                RLog("vtx-fmt", "%s: VS 0x%llx attribute %u unsupported (fmt %u/%u slot %u)", args.name,
                     (unsigned long long)vs->code_addr, i, vi.bd.raw_dfmt, vi.bd.raw_nfmt, slot);
                NoteSkip(SkipReason::VertexFormat);
                return true;
            }
            // Metal's vertex fetch needs dword multiples; the translator reads any other V# from
            // the buffer in the shader (fetch_shader_inlined), and the permutation lookup never
            // pairs such a V# with a shader that has vertex attributes. Reaching this is a bug.
            if ((vi.bd.stride & 3) || (vi.bd.address & 3)) {
                RLog("vtx-stride", "%s: VS 0x%llx (program 0x%llx%s) attribute %u: stride %u / address 0x%llx not a "
                     "multiple of 4 in a shader with vertex attributes", args.name, (unsigned long long)vs->code_addr,
                     (unsigned long long)vs->info.pgm_hash, vs->from_worker ? ", translated on the worker" : "", i,
                     vi.bd.stride, (unsigned long long)vi.bd.address);
                NoteSkip(SkipReason::VertexAlign);
                return true;
            }
        }

        // ---- resource tables (flattened user data)
        StageFlat(0, vs, vs_ud);
        TakeFlat(0, &r.vs_flat, &r.vs_reads);
        if (ps) {
            StageFlat(1, ps, ps_ud);
            TakeFlat(1, &r.ps_flat, &r.ps_reads);
        }
        if (g_fill_check) r.check = TakeFillCheck({vs, ps}, {vs_ud, ps_ud}, {&r.vs_reads, &r.ps_reads}, true);
        DecodeStageImages(vs, r.vs_flat, &r.vs_img);
        if (ps) DecodeStageImages(ps, r.ps_flat, &r.ps_img);
        r.vs = vs;
        r.vs_rt = vs_rt;
        r.ps_rt = ps_rt;
        r.ps = ps;
        if (cap::g_pass) {
            cap::NoteStage("vs", vs, vs_ud);
            if (ps) cap::NoteStage("ps", ps, ps_ud);
        }
        r.regs.Capture(regs);
        table_read.armed = false; // DrawEncode ends it
        if (r.tri && !args.indirect_addr && r.stage_mode == 0)
            if (TriPrepPool* pool = ParPool()) QueueTriPrep(pool, r);
        DrawRec* raw_rec = rp.release();
        encq::DeferDraw([raw_rec] {
            DrawEncode(*raw_rec);
            DropTriPrep(*raw_rec);
            g_draw_recs.Put(raw_rec);
        }, raw_rec);
    }
    return true;
}

// At the start of a draw or dispatch job, before its preparation: once kCommitWorks draws and
// dispatches (fewer while the GPU is idle) are encoded since the last commit and no render pass is open (none is split), commit
// them, so the GPU starts on them while the encoder goes on with the frame (otherwise the GPU waits
// for the frame's last commit). Never later in a job: what a job prepares before its commands (arena
// memory, texture uses, guest windows) belongs to the command buffer being recorded, and a commit in
// between gives it to that one while the commands go to the next (its arena chunks were recycled
// once that one completed, under a draw still reading them: DRIVECLUB's black wedges on Metal 3).
// PS4_GNM_COMMIT_EACH=1 (debug): one command buffer per draw or dispatch, so a failing or hanging
// command buffer (PS4_GNM_HANG_REPORT_MS, PS4_GNM_ENCODER_STATUS) names one shader.
void CommitAtJobStart() {
    static const bool each = getenv("PS4_GNM_COMMIT_EACH") != nullptr;
    // PS4_GNM_COMMIT_WORKS=<n>: n instead of kCommitWorks (a commit costs the encoder thread some
    // 50 us: the command buffer, the window and texture sweeps, its completion)
    static const uint64_t commit_works = [] {
        const char* v = getenv("PS4_GNM_COMMIT_WORKS");
        const uint64_t n = v ? strtoull(v, nullptr, 10) : 0;
        return n ? n : kCommitWorks;
    }();
    if (!MainCmdOpen()) return;
    const uint64_t works_at = commit_works;
    const uint64_t works = S.n_draws + S.n_dispatches - g_works_at_commit;
    const auto gpu_idle = [] {
        std::lock_guard<std::mutex> lk(S.fence_mu);
        return S.completed_seq >= S.committed_seq;
    };
    if (each || (S.be->OpenEncoder() != GnmEncoder::Render &&
                 (works >= works_at || (works >= kCommitWorksIdleGpu && gpu_idle()))))
        Commit();
}

namespace {
struct TessTargetSig {
    uint32_t mrt_mask = 0;
    uint64_t color_addr[8] = {};
    uint32_t color_slice[8] = {};
    uint32_t color_fmt[8] = {};
    bool want_depth = false;
    uint64_t z_addr = 0;
    uint64_t stencil_addr = 0;
    uint32_t depth_slice = 0;
    uint32_t depth_fmt = 0;
    uint32_t aa_samples = 0;
    uint32_t sample_locs = 0;
    bool operator==(const TessTargetSig& o) const { return memcmp(this, &o, sizeof(*this)) == 0; }
    bool operator!=(const TessTargetSig& o) const { return !(*this == o); }
};

TessTargetSig MakeTessTargetSig(const DrawRec& r) {
    TessTargetSig sig{};
    const RenderState& rs = r.rs;
    const uint32_t mrt_mask = r.ps ? r.ps->info.mrt_mask : 0;
    sig.mrt_mask = mrt_mask;
    for (int i = 0; i < 8; ++i) {
        const ColorTarget& c = rs.color[i];
        if (!c.enabled || !(mrt_mask & (1u << i)) || !c.mtl_format) continue;
        sig.color_addr[i] = c.address;
        sig.color_slice[i] = c.base_slice;
        sig.color_fmt[i] = c.mtl_format;
    }
    const DepthTarget& db = rs.depth;
    const bool want_depth = rs.ds.depth_test || rs.ds.stencil_test;
    if (want_depth && db.bound && db.mtl_format) {
        sig.want_depth = true;
        sig.z_addr = db.z_read_address;
        sig.stencil_addr = db.stencil_read_address;
        sig.depth_slice = db.base_slice;
        sig.depth_fmt = db.mtl_format;
    }
    sig.aa_samples = AaSamples(r.regs);
    sig.sample_locs = sig.aa_samples > 1 ? r.regs[0xA2FE] : 0;
    return sig;
}

struct PendingTessDraw {
    TessTargetSig sig;
    PassKey key;
    id<MTLTexture> hold[9] = {};
    ClearReq clr;
    const TessPipelineState* tpipe = nullptr;
    uint32_t depth_fmt = 0;
    MTLViewport vp{};
    MTLScissorRect sc{};
    RenderState rs;
    RegSnap regs;
    Shader* vs = nullptr;
    Shader* ps = nullptr;
    uint64_t vs_addr = 0;
    uint64_t ps_addr = 0;
    uint32_t vs_ud[16] = {};
    uint32_t ps_ud[16] = {};
    std::vector<uint32_t> vs_flat;
    std::vector<uint32_t> ps_flat;
    StageImages vs_img;
    StageImages ps_img;
    id<MTLBuffer> hs_cp_buf = nil;
    id<MTLBuffer> hs_patch_buf = nil;
    id<MTLBuffer> tf_buf = nil;
    size_t hs_cp_off = 0;
    size_t hs_patch_off = 0;
    size_t tf_off = 0;
    size_t hs_cp_inst_bytes = 0;
    size_t hs_patch_inst_bytes = 0;
    size_t tf_inst_bytes = 0;
    uint32_t out_cp = 0;
    uint32_t patch_count = 0;
    uint32_t inst = 0;
    uint32_t instance_offset = 0;
    uint32_t count = 0;
    uint64_t indirect_addr = 0;
    const char* name = "";
    bool hazards_resolved = false;
    // compute tessellation (TessPipelineState::compute_tess): per instance, the tessellator's
    // domain points and indices and the indexed indirect draw arguments (Result::draw)
    struct TessOut {
        id<MTLBuffer> points = nil, indices = nil, result = nil;
        size_t points_off = 0, indices_off = 0, result_off = 0;
        uint64_t indices_len = 0;
    };
    std::vector<TessOut> tess_out;
};

// The compute tessellator's kernels, made at the first compute tessellation (nullptr: they failed).
const ps4gnm_tess::Kernels* TessKernels() {
    static ps4gnm_tess::Kernels kernels;
    static int state = 0; // 0: not tried, 1: made, -1: failed
    if (state == 0) {
        std::string why;
        state = ps4gnm_tess::MakeKernels(S.dev, &kernels, &why) ? 1 : -1;
        if (state < 0) RLog("tess-kernels", "compute tessellator kernels failed: %s", why.c_str());
    }
    return state > 0 ? &kernels : nullptr;
}

// The capacities (points, indices) of one compute tessellation of patch_count patches: what the
// pipeline's draws needed so far (Feedback, written by earlier draws' GPU work), rounded up to a
// power of two and never shrinking, at most the patches' worst case. A draw that needed more than
// it had dropped patches (logged once per growth).
void TessCapacities(const TessPipelineState& tp, uint32_t patch_count, uint32_t* points, uint32_t* indices) {
    constexpr uint32_t kMinPoints = 1u << 16, kMinIndices = 1u << 18;
    constexpr uint32_t kMaxPoints = 1u << 24, kMaxIndices = 1u << 26; // 256 MiB each
    const auto* fb = static_cast<const ps4gnm_tess::Feedback*>(tp.tess_feedback.contents);
    const uint32_t need_points = fb->max_points, need_indices = fb->max_indices;
    auto grow = [](uint32_t have, uint32_t need, uint32_t lo, uint32_t hi) {
        uint32_t v = std::max(have, lo);
        while (v < need && v < hi) v <<= 1;
        return std::min(v, hi);
    };
    const uint32_t old_points = tp.tess_points, old_indices = tp.tess_indices;
    tp.tess_points = grow(old_points, need_points, kMinPoints, kMaxPoints);
    tp.tess_indices = grow(old_indices, need_indices, kMinIndices, kMaxIndices);
    if (old_points && (tp.tess_points != old_points || tp.tess_indices != old_indices))
        RLog("tess-grow", "compute tessellation needed %u points / %u indices (had %u / %u): patches of earlier "
             "draws were dropped; now %u / %u", need_points, need_indices, old_points, old_indices, tp.tess_points,
             tp.tess_indices);
    const uint64_t worst_points = (uint64_t)patch_count * ps4gnm_tess::kMaxPointsPerPatch;
    const uint64_t worst_indices = (uint64_t)patch_count * ps4gnm_tess::kMaxIndicesPerPatch;
    *points = (uint32_t)std::min<uint64_t>(tp.tess_points, worst_points);
    *indices = (uint32_t)std::min<uint64_t>(tp.tess_indices, worst_indices);
}

static std::vector<PendingTessDraw>& g_pending_tess = *new std::vector<PendingTessDraw>;
static bool g_flushing_tess = false;

void FlushPendingTess() {
    if (g_pending_tess.empty() || g_flushing_tess) return;
    g_flushing_tess = true;
    static std::vector<PendingTessDraw>& batch = *new std::vector<PendingTessDraw>;
    batch.swap(g_pending_tess);

    if (!g_only_clears) {
        for (PendingTessDraw& p : batch) {
            if (p.hazards_resolved) continue;
            p.vs_img.flat = p.vs_flat.data();
            p.ps_img.flat = p.ps_flat.data();
            StageImagesScope images(&p.vs_img, &p.ps_img, nullptr);
            ResolveTextureHazards(p.vs, p.vs_flat);
            if (p.ps) ResolveTextureHazards(p.ps, p.ps_flat);
            PrepareDepthCompanions(p.vs, p.vs_flat);
            if (p.ps) PrepareDepthCompanions(p.ps, p.ps_flat);
            p.hazards_resolved = true;
        }
    }

    for (PendingTessDraw& p : batch) {
        const AliasJob alias_job;
        p.vs_img.flat = p.vs_flat.data();
        p.ps_img.flat = p.ps_flat.data();
        StageImagesScope images(&p.vs_img, &p.ps_img, nullptr);
        if (S.be->OpenEncoder() == GnmEncoder::Render) {
            p.key.has_hazard = HasPassAttachmentHazard(S.pass, p.vs, p.vs_flat, p.ps, p.ps_flat);
        }
        if (!BeginPass(p.key, p.clr, p.hold, true)) {
            NoteSkip(SkipReason::PassBegin);
            continue;
        }
        if (StageMayWrite(p.ps)) S.be->NoteFragmentStores();
        S.be->NoteVertexStores(); // (not looked into)
        S.pass_use.Draw(0, PassUse::kAll);
        S.be->NotePassWrites(PassUse::kAll);
        if (g_only_clears) {
            S.n_clear_only++;
            continue;
        }
        const uint64_t enc_serial = S.be->EncoderSerial();
        EncoderState* es = g_rstate.Tracks(enc_serial) ? &g_rstate : nullptr;
        if (!es || !es->Same(es->pso, (__bridge const void*)p.tpipe->ds_ps_pso))
            S.be->SetRenderPipeline(p.tpipe->ds_ps_pso);
        const bool has_depth = p.depth_fmt != 0;
        const bool has_stencil = has_depth && HasStencil((MTLPixelFormat)p.depth_fmt);
        id<MTLDepthStencilState> dss = GetDepthStencil(p.rs.ds, has_depth, has_stencil);
        if (!es || !es->Same(es->dss, (__bridge const void*)dss)) S.be->SetDepthStencil(dss);
        {
            EncoderState::Fixed f;
            memset(&f, 0, sizeof(f));
            f.vp = p.vp;
            f.sc = p.sc;
            f.stencil_ref[0] = p.rs.ds.front.reference;
            f.stencil_ref[1] = p.rs.ds.back.reference;
            f.cull = (uint32_t)p.rs.raster.cull_mode;
            f.winding = (uint32_t)p.rs.raster.winding;
            f.fill = (uint32_t)p.rs.raster.fill_mode;
            f.clip = p.rs.raster.depth_clip ? (uint32_t)MTLDepthClipModeClip : (uint32_t)MTLDepthClipModeClamp;
            if (p.rs.raster.depth_bias) {
                f.bias[0] = p.rs.raster.bias_constant;
                f.bias[1] = p.rs.raster.bias_slope;
                f.bias[2] = p.rs.raster.bias_clamp;
            }
            for (int i = 0; i < 4; ++i) f.blend[i] = p.rs.blend_constants[i];
            const bool known = es && es->fixed_gen == es->gen;
            const EncoderState::Fixed* o = known ? &es->fixed : nullptr;
            uint32_t changed = 0;
            if (has_stencil && (!o || !es->fixed_stencil || memcmp(o->stencil_ref, f.stencil_ref, sizeof(f.stencil_ref))))
                changed |= kGnmFixedStencilRef;
            if (!o || memcmp(&o->vp, &f.vp, sizeof(f.vp))) changed |= kGnmFixedViewport;
            if (!o || memcmp(&o->sc, &f.sc, sizeof(f.sc))) changed |= kGnmFixedScissor;
            if (!o || o->cull != f.cull) changed |= kGnmFixedCull;
            if (!o || o->winding != f.winding) changed |= kGnmFixedWinding;
            if (!o || o->fill != f.fill) changed |= kGnmFixedFill;
            if (!o || o->clip != f.clip) changed |= kGnmFixedClip;
            if (!o || memcmp(o->bias, f.bias, sizeof(f.bias))) changed |= kGnmFixedBias;
            if (!o || memcmp(o->blend, f.blend, sizeof(f.blend))) changed |= kGnmFixedBlend;
            if (changed) S.be->SetFixed(f, changed);
            if (es) {
                if (!has_stencil && known && es->fixed_stencil) {
                    f.stencil_ref[0] = es->fixed.stencil_ref[0];
                    f.stencil_ref[1] = es->fixed.stencil_ref[1];
                }
                es->fixed_stencil = has_stencil || (known && es->fixed_stencil);
                es->fixed = f;
                es->fixed_gen = es->gen;
            }
        }

        const gcn_push_data push = MakePushData(p.regs);
        BindCtx bc{&p.regs, 1};
        std::string why;
        Binder vb{.stage = Stage::Vertex, .serial = enc_serial};
        S.buffer_stores.clear();
        if (!BindStage(p.vs, p.vs_ud, p.vs_flat, vb, bc, push, &why)) {
            RLog("bind", "%s: DS bind failed: %s", p.name, why.c_str());
            NoteSkip(SkipReason::VsBind);
            continue;
        }
        if (p.ps) {
            Binder fb{.stage = Stage::Fragment, .serial = enc_serial};
            if (!BindStage(p.ps, p.ps_ud, p.ps_flat, fb, bc, push, &why)) {
                RLog("bind", "%s: PS bind failed: %s", p.name, why.c_str());
                NoteSkip(SkipReason::PsBind);
                continue;
            }
        }
        if (S.be->OpenEncoder() != GnmEncoder::Render || S.be->EncoderSerial() != enc_serial) {
            NoteSkip(SkipReason::Reencode);
            continue;
        }

        OcclBeforeDraw(p.regs[0xA001]);
        for (uint32_t inst_idx = 0; inst_idx < p.inst; ++inst_idx) {
            const size_t hs_cp_inst_off = p.hs_cp_off + inst_idx * p.hs_cp_inst_bytes;
            const size_t hs_patch_inst_off = p.hs_patch_off + inst_idx * p.hs_patch_inst_bytes;
            const size_t tf_inst_off = p.tf_off + inst_idx * p.tf_inst_bytes;
            vb.Buffer(p.hs_cp_buf, hs_cp_inst_off, GCN_TESS_INPUT_BUFFER_SLOT);
            vb.Buffer(p.hs_patch_buf, hs_patch_inst_off, GCN_TESS_PATCH_BUFFER_SLOT);
            vb.Buffer(p.tf_buf, tf_inst_off, GCN_TESS_FACTOR_BUFFER_SLOT);
            if (p.tpipe->compute_tess) {
                // the tessellator's indices over its domain points (EncodeTessDraw)
                const PendingTessDraw::TessOut& t = p.tess_out[inst_idx];
                vb.Buffer(t.points, t.points_off, GCN_TESS_DOMAIN_BUFFER_SLOT);
                GnmDraw d;
                d.kind = GnmDrawKind::IndexedIndirect;
                d.prim = p.tpipe->tess_prim;
                d.index_type = MTLIndexTypeUInt32;
                d.index_buffer = t.indices;
                d.index_offset = t.indices_off;
                d.index_length = t.indices_len;
                d.indirect_buffer = t.result;
                d.indirect_offset = t.result_off;
                S.be->Draw(d);
            } else {
                S.be->SetTessellationFactorBuffer(p.tf_buf, tf_inst_off, 0);
                S.be->DrawPatches(p.out_cp, 0, p.patch_count, nil, 0, 1, p.instance_offset + inst_idx);
            }
        }
        S.pending = true;
        S.n_draws++;
        FlushBufferStores();
        if (cap::g_pass) cap::Encoded(p.indirect_addr);
        {
            WorkRec wr;
            wr.what = p.name;
            wr.a = p.vs_addr;
            wr.b = p.ps_addr;
            wr.n = p.count;
            wr.inst = p.inst;
            LogWork(wr);
        }
    }
    batch.clear();
    g_flushing_tess = false;
}
} // namespace

// A draw with a compute pre-pass (LS + HS of a tessellated draw, ES + GS of a geometry shader draw)
// into the render pass already open on Main would end that pass and begin it again right after
// (Bloodborne's deferred lighting pass 43 times per frame on interleaved tessellated light volumes,
// Gravity Rush's scene pass once per outlined mesh). When none of the pre-pass's inputs was written
// in the current Main command buffer, it can run in the Upload command buffer (which executes right
// before Main on the queue) while Main's render encoder stays open. The caller checks that the
// draw continues the open pass. first, second: LS and HS, or ES and GS.
bool CanHoistPrePass(const DrawArgs& args, const DrawRec& r, const Shader& first, const std::vector<uint32_t>& first_flat,
                     const Shader& second, const std::vector<uint32_t>& second_flat) {
    static const bool enabled = getenv("PS4_GNM_NO_HOIST_TESS") == nullptr;
    if (!enabled || g_only_clears || S.be->Target() != GnmCmdTarget::Main ||
        S.be->OpenEncoder() != GnmEncoder::Render || cap::g_pass || args.indirect_addr)
        return false;
    auto WrittenInCurCmd = [](uint64_t a, uint64_t sz) {
        if (!a || !sz) return false;
        GpuWrite hit{};
        return OverlapsPendingWrite(a, sz, &hit) && hit.epoch >= S.cmd_start_epoch;
    };
    if (args.indexed) {
        const uint64_t isz = args.index_type == 1 ? 4 : 2;
        if (WrittenInCurCmd(args.index_base + (uint64_t)args.index_offset * isz, (uint64_t)args.count * isz)) return false;
    }
    for (size_t i = 0; i < first.attrs.size(); ++i)
        if (WrittenInCurCmd(r.vtx[i].bd.address, r.vtx[i].bd.size)) return false;
    const Shader* shs[2] = {&first, &second};
    const std::vector<uint32_t>* flats[2] = {&first_flat, &second_flat};
    for (int si = 0; si < 2; ++si) {
        const Shader* s = shs[si];
        if (s->info.uses_guest_memory || !s->imgs.empty()) return false;
        for (uint32_t bi = 0; bi < s->bufs.size(); ++bi) {
            const gcn_buffer_binding& bb = s->bufs[bi];
            if (bb.type == GCN_BUFFER_GDS) return false; // its order with Main's GDS accesses counts
            if (bb.type != GCN_BUFFER_GUEST) continue;
            if (bb.is_written) return false;
            uint32_t v[4];
            if (!gcn_shader_fetch_buffer_sharp(s->sh, bi, flats[si]->data(), s->code_addr, v)) continue;
            gcn_buffer_desc bd{};
            gcn_decode_buffer(v, &bd);
            if (WrittenInCurCmd(bd.base_address, std::max<uint64_t>(bd.size_bytes, 4))) return false;
        }
    }
    return true;
}

// The compute encoder of a pre-pass: Main's, or (hoisted, with Upload as the target) Upload's.
void PrePassEncoder(bool hoisted) {
    if (!hoisted) {
        ComputeEncoder();
        return;
    }
    if (S.be->OpenEncoder() == GnmEncoder::Compute) return;
    if (S.be->OpenEncoder() != GnmEncoder::None) S.be->EndEncoder();
    static const bool serial = getenv("PS4_GNM_SERIAL_COMPUTE") != nullptr;
    S.be->BeginCompute(serial);
    g_cstate.Reset(S.be->EncoderSerial());
}

void EncodeTessDraw(DrawRec& r) {
    const DrawArgs& args = r.args;
    RenderState& rs = r.rs;
    const RegSnap& regs = r.regs;
    Shader* const ls = r.ls_es;
    Shader* const hs = r.hs_gs;
    Shader* const vs = r.vs;
    Shader* const ps = r.ps;
    if (!ls || !hs || !vs) return;

    const TessTargetSig sig = MakeTessTargetSig(r);
    const bool has_reg_clear = sig.want_depth && (rs.depth.depth_clear_enable || rs.depth.stencil_clear_enable);
    if (!g_pending_tess.empty() &&
        (g_pending_tess.back().sig != sig || has_reg_clear || g_pending_tess.size() >= 64)) {
        FlushPendingTess();
    }
    if (!g_deferred_hle_copies.empty()) {
        FlushPendingTess();
        FlushDeferredHleCopies();
    }

    StageImagesScope images(&r.ls_es_img, &r.hs_gs_img, &r.vs_img, &r.ps_img);
    const FlatStage table_stages[4] = {
        {ls, r.ls_es_ud, &r.ls_es_rt, &r.ls_es_flat, &r.ls_es_img, &r.ls_es_reads},
        {hs, r.hs_gs_ud, &r.hs_gs_rt, &r.hs_gs_flat, &r.hs_gs_img, &r.hs_gs_reads},
        {vs, r.vs_ud, &r.vs_rt, &r.vs_flat, &r.vs_img, &r.vs_reads},
        {ps, r.ps_ud, &r.ps_rt, &r.ps_flat, &r.ps_img, &r.ps_reads},
    };
    bool refreshed = false;
    if (!ResolveFlatHazards(table_stages, 4, r.table_snap, &refreshed)) {
        cap::SetSkipped(kCapFlatHazardSkip);
        NoteSkip(SkipReason::TableHazard);
        return;
    }
    if (refreshed && !RefreshVertexInputs(r, ls, r.ls_es_ud)) return;

    PassKey key;
    id<MTLTexture> hold[9] = {};
    uint32_t color_fmt[8] = {}, write_mask[8] = {};
    ClearReq clr;
    MetaTakeUndo meta_undo;
    DepthWriteScope depth_written;
    uint32_t rt_w = 16384, rt_h = 16384, samples = 0;
    bool any_rt = false;
    const uint32_t mrt_mask = ps ? ps->info.mrt_mask : 0;
    for (int i = 0; i < 8; ++i) {
        const ColorTarget& c = rs.color[i];
        if (!c.enabled || !(mrt_mask & (1u << i))) continue;
        if (!c.mtl_format) continue;
        if (c.fast_clear || c.compression) RegisterMeta(c.cmask_address);
        MarkCmaskDrawn(c);
        RegisterDcc(c);
        const bool pending_write = c.num_samples == 1 && S.detile_pso != nil &&
                                   BackendHas(kGnmCapCompute | kGnmCapCopies) &&
                                   OverlapsPendingWrite(c.address, std::max<uint64_t>(c.slice_bytes, 1));
        id<MTLTexture> grown_from = nil;
        id<MTLTexture> t = S.tex->GetColorTarget(c, true, c.mtl_write_mask != 0, pending_write, &grown_from);
        if (!t) continue;
        if (grown_from && BackendHas(kGnmCapCopies, "copy of a grown color array's slices")) {
            EndEncoders();
            EnsureCmd();
            S.be->BeginCopies();
            for (NSUInteger sl = 0; sl < grown_from.arrayLength && sl < t.arrayLength; ++sl)
                S.be->CopyTextureRegion(grown_from, (uint32_t)sl, 0, MTLOriginMake(0, 0, 0),
                                        MTLSizeMake(t.width, t.height, 1), t, (uint32_t)sl, 0, MTLOriginMake(0, 0, 0));
            S.be->EndEncoder();
        }
        if (samples && t.sampleCount != samples) continue;
        samples = (uint32_t)t.sampleCount;
        key.color[i] = t;
        key.color_slice[i] = t.textureType == MTLTextureType2DArray
                                 ? std::min<uint32_t>(c.base_slice, (uint32_t)t.arrayLength - 1)
                                 : 0;
        key.color_addr[i] = c.address;
        key.color_size[i] = c.slice_bytes ? (uint64_t)c.slice_bytes * std::max(1u, c.num_slices)
                                          : (uint64_t)c.pitch * c.height * 4;
        hold[i] = t;
        color_fmt[i] = (uint32_t)t.pixelFormat;
        write_mask[i] = c.mtl_write_mask;
        rt_w = std::min<uint32_t>(rt_w, (uint32_t)t.width);
        rt_h = std::min<uint32_t>(rt_h, (uint32_t)t.height);
        any_rt = true;
        uint64_t clear_seq = 0;
        const uint32_t cmask_slice = std::min<uint32_t>(c.base_slice, 63);
        if (c.fast_clear && TakeMetaCleared(c.cmask_address, &clear_seq, cmask_slice, CmaskSliceBytesOf(c))) {
            meta_undo.Add(c.cmask_address, cmask_slice, clear_seq);
            if (ClearColorFor(t.pixelFormat, c.clear_word0, c.clear_word1, &clr.color_value[i])) {
                clr.color[i] = true;
                NoteClearedColor(c, t, clear_seq);
            }
        }
    }

    uint32_t depth_fmt = 0;
    const DepthTarget& db = rs.depth;
    const bool want_depth = rs.ds.depth_test || rs.ds.stencil_test;
    if (want_depth && db.bound && db.mtl_format) {
        if (db.htile_enable) RegisterMeta(db.htile_address);
        id<MTLTexture> grown_from = nil;
        const auto stencil_writes = [](const StencilFace& f) {
            return f.write_mask != 0 && (f.fail != MTLStencilOperationKeep || f.depth_fail != MTLStencilOperationKeep ||
                                         f.pass != MTLStencilOperationKeep);
        };
        const bool ds_written = rs.ds.depth_write || db.depth_clear_enable || db.stencil_clear_enable ||
                                (rs.ds.stencil_test && (stencil_writes(rs.ds.front) || stencil_writes(rs.ds.back)));
        id<MTLTexture> t = S.tex->GetDepthTarget(db, &grown_from, ds_written);
        if (t && grown_from && BackendHas(kGnmCapCopies, "copy of a grown depth array's slices")) {
            EndEncoders();
            EnsureCmd();
            S.be->BeginCopies();
            for (NSUInteger sl = 0; sl < grown_from.arrayLength && sl < t.arrayLength; ++sl)
                S.be->CopyTextureRegion(grown_from, (uint32_t)sl, 0, MTLOriginMake(0, 0, 0),
                                        MTLSizeMake(t.width, t.height, 1), t, (uint32_t)sl, 0, MTLOriginMake(0, 0, 0));
            S.be->EndEncoder();
        }
        if (t && (!samples || t.sampleCount == samples)) {
            SyncDepthSibling(db, t);
            samples = (uint32_t)t.sampleCount;
            key.depth = t;
            key.depth_slice = t.textureType == MTLTextureType2DArray
                                  ? std::min<uint32_t>(db.base_slice, (uint32_t)t.arrayLength - 1)
                                  : 0;
            key.depth_addr = db.z_read_address;
            key.depth_size = db.slice_bytes ? (uint64_t)db.slice_bytes * std::max(1u, db.num_slices)
                                            : (uint64_t)db.pitch * db.height * 4;
            key.stencil_addr = db.stencil_read_address;
            key.stencil_size = db.StencilBytes();
            hold[8] = t;
            depth_fmt = (uint32_t)t.pixelFormat;
            rt_w = std::min<uint32_t>(rt_w, (uint32_t)t.width);
            rt_h = std::min<uint32_t>(rt_h, (uint32_t)t.height);
            any_rt = true;
            if (db.stencil_read_address) S.stencil_to_z[db.stencil_read_address] = db.z_read_address;
            const uint32_t dc = regs[0xA200];
            const bool depth_enable = (dc >> 1) & 1, depth_write = (dc >> 2) & 1;
            if (depth_write || rs.ds.stencil_test || db.depth_clear_enable || db.stencil_clear_enable)
                S.depth_last_write[(__bridge void*)t] = ++S.depth_write_clock; // SyncDepthSibling
            uint64_t htile_seq = 0;
            const uint32_t htile_slice = std::min<uint32_t>(db.base_slice, 63);
            const bool htile_clear =
                db.htile_enable && TakeMetaCleared(db.htile_address, &htile_seq, htile_slice, HtileSliceBytesOf(db));
            if (htile_clear) meta_undo.Add(db.htile_address, htile_slice, htile_seq);
            if ((db.depth_clear_enable && depth_enable && depth_write) || htile_clear) {
                clr.depth = true;
                clr.depth_value = db.depth_clear;
                const uint64_t za = db.z_read_address ? db.z_read_address : db.stencil_read_address;
                const uint64_t seq = (db.depth_clear_enable && depth_enable && depth_write) ? S.committed_seq + 1
                                                                                              : htile_seq;
                if (db.z_read_address && db.slice_bytes && seq)
                    S.tex->NoteExactWrite(za, t, za + (uint64_t)db.base_slice * db.slice_bytes,
                                          za + (uint64_t)(db.base_slice + 1) * db.slice_bytes, seq);
            }
            if (ps4gnm::DepthValuesChange(rs.ds.depth_test, rs.ds.depth_write, clr.depth)) depth_written.Writes(t);
            if (db.stencil_clear_enable && HasStencil(t.pixelFormat)) {
                clr.stencil = true;
                clr.stencil_value = db.stencil_clear;
            }
        }
    }
    if (!samples) samples = 1;
    const uint32_t aa_samples = AaSamples(regs);
    SetSampleLocs(key, regs, samples, aa_samples);
    if (!any_rt) {
        if (!ps) {
            rt_w = 16;
            rt_h = 16;
        } else {
            rt_w = std::max(1u, std::min(16384u, rs.scissor.x + rs.scissor.width));
            rt_h = std::max(1u, std::min(16384u, rs.scissor.y + rs.scissor.height));
        }
    }
    key.width = any_rt ? 0 : rt_w;
    key.height = any_rt ? 0 : rt_h;

    const uint32_t index_mode = args.indexed ? (args.index_type == 1 ? 2u : 1u) : 0u;
    id<MTLBuffer> ib = nil;
    uint64_t ib_off = 0;
    if (args.indexed) {
        const uint64_t isz = args.index_type == 1 ? 4 : 2;
        const uint64_t addr = args.index_base + (uint64_t)args.index_offset * isz;
        const uint64_t bytes = (uint64_t)args.count * isz;
        if (!args.index_base || !GuestBuffer(addr, bytes, GuestAccess::Read, &ib, &ib_off)) {
            RLog("ib", "%s: index buffer 0x%llx unavailable", args.name, (unsigned long long)addr);
            NoteSkip(SkipReason::IndexBuffer);
            return;
        }
        if (ib_off & 3) {
            void* ptr;
            size_t aoff;
            if (!S.arena.Alloc(S.dev, bytes, 16, &ib, &aoff, &ptr)) {
                NoteSkip(SkipReason::Arena);
                return;
            }
            memcpy(ptr, S.ctx->mem_base + addr, bytes);
            ib_off = aoff;
        }
    }

    const bool a2c = (regs[0xA2DC] & 1) != 0;
    const TessPipelineState* tpipe =
        GetTessPipelines(ls, hs, vs, ps, rs, color_fmt, write_mask, depth_fmt, samples, a2c, index_mode);
    if (!tpipe) {
        NoteSkip(SkipReason::PipelineFailed);
        return;
    }

    MTLViewport vp;
    MTLScissorRect sc;
    const uint32_t pw = any_rt ? rt_w : key.width, ph = any_rt ? rt_h : key.height;
    if (rs.num_viewports > 0) {
        const Viewport& v = rs.viewports[0];
        vp = ToMTLViewport(v);
        vp.znear = std::min(1.0, std::max(0.0, vp.znear));
        vp.zfar = std::min(1.0, std::max(0.0, vp.zfar));
        sc = ToMTLScissor(rs.scissors[0], pw, ph);
    } else {
        vp = MTLViewport{0, 0, (double)pw, (double)ph, 0, 1};
        sc = ToMTLScissor(rs.scissor, pw, ph);
    }
    if (sc.width == 0 || sc.height == 0) {
        NoteSkip(SkipReason::ScissorEmpty);
        return;
    }

    uint32_t vertex_offset = regs[0xA102];
    uint32_t instance_offset = 0;
    if (ls->info.has_fetch_shader) {
        if (vertex_offset == 0 && ls->info.vertex_offset_sgpr >= 0 && ls->info.vertex_offset_sgpr < 16)
            vertex_offset = r.ls_es_ud[ls->info.vertex_offset_sgpr];
        if (ls->info.instance_offset_sgpr >= 0 && ls->info.instance_offset_sgpr < 16)
            instance_offset = r.ls_es_ud[ls->info.instance_offset_sgpr];
    }

    const uint32_t ls_hs_config = regs[0xA2E6]; // VGT_LS_HS_CONFIG
    uint32_t num_cp = r.hs_gs_rt.tcs.num_input_control_points ? r.hs_gs_rt.tcs.num_input_control_points
                                                              : (ls_hs_config & 0x3Fu);
    if (num_cp == 0) num_cp = 3;
    const uint32_t out_cp = std::max(1u, tpipe->output_control_points);
    const uint32_t patch_count = args.count / num_cp;
    if (patch_count == 0) return;

    const uint32_t inst = std::max(1u, args.num_instances);
    const uint32_t ls_vertices_per_inst = patch_count * num_cp;
    const size_t ls_out_inst_bytes =
        ((size_t)patch_count * num_cp * std::max(4u, tpipe->ls_stride) + 255u) & ~size_t(255u);
    const size_t hs_cp_inst_bytes =
        ((size_t)patch_count * out_cp * std::max(4u, tpipe->hs_cp_stride) + 255u) & ~size_t(255u);
    const size_t hs_patch_inst_bytes =
        ((size_t)patch_count * std::max(4u, tpipe->hs_patch_stride) + 255u) & ~size_t(255u);
    const size_t tf_elem_bytes = (tpipe->domain == GCN_TESS_DOMAIN_QUADS) ? 12 : 8;
    const size_t tf_inst_bytes = ((size_t)patch_count * tf_elem_bytes + 255u) & ~size_t(255u);

    const size_t ls_out_bytes = std::max<size_t>(256, ls_out_inst_bytes * inst);
    const size_t hs_cp_bytes = std::max<size_t>(256, hs_cp_inst_bytes * inst);
    const size_t hs_patch_bytes = std::max<size_t>(256, hs_patch_inst_bytes * inst);
    const size_t tf_bytes = std::max<size_t>(256, tf_inst_bytes * inst);

    id<MTLBuffer> ls_out_buf = nil, hs_cp_buf = nil, hs_patch_buf = nil, tf_buf = nil;
    size_t ls_out_off = 0, hs_cp_off = 0, hs_patch_off = 0, tf_off = 0;
    void* unused_ptr = nullptr;
    if (!S.arena.Alloc(S.dev, ls_out_bytes, 256, &ls_out_buf, &ls_out_off, &unused_ptr) ||
        !S.arena.Alloc(S.dev, hs_cp_bytes, 256, &hs_cp_buf, &hs_cp_off, &unused_ptr) ||
        !S.arena.Alloc(S.dev, hs_patch_bytes, 256, &hs_patch_buf, &hs_patch_off, &unused_ptr) ||
        !S.arena.Alloc(S.dev, tf_bytes, 256, &tf_buf, &tf_off, &unused_ptr)) {
        NoteSkip(SkipReason::Arena);
        return;
    }

    for (int i = 0; i < 8; ++i)
        if (key.color[i]) RefreshGuestNewer(rs.color[i].address, key.color[i], true);
    if (cap::g_pass) cap::NoteTargets(key, rs, clr.depth, clr.stencil);

    if (!g_pending_tess.empty() && (g_pending_tess.back().key != key || clr.any())) {
        FlushPendingTess();
    }
    if (!g_only_clears) {
        for (int si = 0; si < 4; ++si) {
            if (!table_stages[si].s) continue;
            ResolveTextureHazards(table_stages[si].s, *table_stages[si].flat);
            PrepareDepthCompanions(table_stages[si].s, *table_stages[si].flat);
        }
    }

    const bool can_hoist =
        S.pass == key && !clr.any() && g_pending_tess.empty() &&
        CanHoistPrePass(args, r, *ls, r.ls_es_flat, *hs, r.hs_gs_flat);

    const gcn_push_data push = MakePushData(regs);
    BindCtx bc{&regs, 1};
    std::string why;

    // Compute tessellation (no hardware tessellation): the kernels and this draw's capacities
    const ps4gnm_tess::Kernels* tess_kernels = nullptr;
    uint32_t tess_points = 0, tess_indices = 0;
    std::vector<PendingTessDraw::TessOut> tess_out;
    if (tpipe->compute_tess && !g_only_clears) {
        tess_kernels = TessKernels();
        if (!tess_kernels) {
            NoteSkip(SkipReason::PipelineFailed);
            return;
        }
        TessCapacities(*tpipe, patch_count, &tess_points, &tess_indices);
        tess_out.reserve(inst);
    }

    // ---- Step 1: Compute Pre-Pass (LS + HS, and with compute tessellation the tessellator)
    if (!g_only_clears) {
        std::optional<UploadTargetScope> hoist_scope;
        if (can_hoist) hoist_scope.emplace();
        for (uint32_t inst_idx = 0; inst_idx < inst; ++inst_idx) {
            const size_t ls_out_inst_off = ls_out_off + inst_idx * ls_out_inst_bytes;
            const size_t hs_cp_inst_off = hs_cp_off + inst_idx * hs_cp_inst_bytes;
            const size_t hs_patch_inst_off = hs_patch_off + inst_idx * hs_patch_inst_bytes;
            const size_t tf_inst_off = tf_off + inst_idx * tf_inst_bytes;

            PrePassEncoder(can_hoist);
            uint64_t cserial = S.be->EncoderSerial();
            if (!g_cstate.Tracks(cserial) || !g_cstate.Same(g_cstate.pso, (__bridge const void*)tpipe->ls_pso))
                S.be->SetComputePipeline(tpipe->ls_pso);
            S.storage_bound.clear();
            S.buffer_stores.clear();
            Binder lb{.stage = Stage::Compute, .serial = cserial};
            if (!BindStage(ls, r.ls_es_ud, r.ls_es_flat, lb, bc, push, &why)) {
                RLog("bind", "%s: LS bind failed: %s", args.name, why.c_str());
                NoteSkip(SkipReason::VsBind);
                return;
            }
            if (S.be->OpenEncoder() != GnmEncoder::Compute || S.be->EncoderSerial() != cserial) {
                PrePassEncoder(can_hoist);
                cserial = S.be->EncoderSerial();
                if (!g_cstate.Tracks(cserial) || !g_cstate.Same(g_cstate.pso, (__bridge const void*)tpipe->ls_pso))
                    S.be->SetComputePipeline(tpipe->ls_pso);
                S.storage_bound.clear();
                S.buffer_stores.clear();
                lb = Binder{.stage = Stage::Compute, .serial = cserial};
                if (!BindStage(ls, r.ls_es_ud, r.ls_es_flat, lb, bc, push, &why)) {
                    NoteSkip(SkipReason::VsBind);
                    return;
                }
            }
            lb.Buffer(ls_out_buf, ls_out_inst_off, GCN_TESS_OUTPUT_BUFFER_SLOT);
            if (args.indexed) lb.Buffer(ib, ib_off, GCN_TESS_INDEX_BUFFER_SLOT);
            // the vertex range (gcn_recompiler.h GCN_TESS_STAGE_IN_REGION_SLOT): origin, then size
            const uint32_t region[6] = {vertex_offset, instance_offset + inst_idx, 0, ls_vertices_per_inst, 1, 1};
            lb.Bytes(region, sizeof(region), GCN_TESS_STAGE_IN_REGION_SLOT);

            const uint32_t ls_tg_x =
                std::max<uint32_t>(1u, std::min<uint32_t>(64u, (uint32_t)tpipe->ls_pso.maxTotalThreadsPerThreadgroup));
            S.be->DispatchThreads(MTLSizeMake(ls_vertices_per_inst, 1, 1), MTLSizeMake(ls_tg_x, 1, 1));
            FlushBufferStores();

            S.be->Barrier(kGnmStageDispatch, kGnmStageDispatch, kGnmScopeBuffers);
            S.n_cbarriers++;
            S.cbarriers_total++;

            if (!g_cstate.Tracks(cserial) || !g_cstate.Same(g_cstate.pso, (__bridge const void*)tpipe->hs_pso))
                S.be->SetComputePipeline(tpipe->hs_pso);
            S.storage_bound.clear();
            S.buffer_stores.clear();
            Binder hb{.stage = Stage::Compute, .serial = cserial};
            if (!BindStage(hs, r.hs_gs_ud, r.hs_gs_flat, hb, bc, push, &why)) {
                RLog("bind", "%s: HS bind failed: %s", args.name, why.c_str());
                NoteSkip(SkipReason::VsBind);
                return;
            }
            if (S.be->OpenEncoder() != GnmEncoder::Compute || S.be->EncoderSerial() != cserial) {
                PrePassEncoder(can_hoist);
                cserial = S.be->EncoderSerial();
                if (!g_cstate.Tracks(cserial) || !g_cstate.Same(g_cstate.pso, (__bridge const void*)tpipe->hs_pso))
                    S.be->SetComputePipeline(tpipe->hs_pso);
                S.storage_bound.clear();
                S.buffer_stores.clear();
                hb = Binder{.stage = Stage::Compute, .serial = cserial};
                if (!BindStage(hs, r.hs_gs_ud, r.hs_gs_flat, hb, bc, push, &why)) {
                    NoteSkip(SkipReason::VsBind);
                    return;
                }
            }
            hb.Buffer(hs_cp_buf, hs_cp_inst_off, GCN_TESS_OUTPUT_BUFFER_SLOT);
            hb.Buffer(hs_patch_buf, hs_patch_inst_off, GCN_TESS_PATCH_BUFFER_SLOT);
            hb.Buffer(tf_buf, tf_inst_off, GCN_TESS_FACTOR_BUFFER_SLOT);
            const uint32_t hs_params[2] = {num_cp, patch_count};
            hb.Bytes(hs_params, sizeof(hs_params), GCN_TESS_PARAMS_BUFFER_SLOT);
            hb.Buffer(ls_out_buf, ls_out_inst_off, GCN_TESS_INPUT_BUFFER_SLOT);

            const uint32_t hs_tg_x =
                std::max<uint32_t>(1u, std::min<uint32_t>(64u, (uint32_t)tpipe->hs_pso.maxTotalThreadsPerThreadgroup));
            S.be->DispatchThreads(MTLSizeMake((uint64_t)patch_count * out_cp, 1, 1), MTLSizeMake(hs_tg_x, 1, 1));
            FlushBufferStores();

            if (tess_kernels) {
                // the HS's factors -> count -> offsets and draw arguments -> points and indices
                PendingTessDraw::TessOut t;
                id<MTLBuffer> counts = nil, offsets = nil;
                size_t counts_off = 0, offsets_off = 0;
                const size_t per_patch = (size_t)patch_count * sizeof(uint32_t) * 2;
                if (!S.arena.Alloc(S.dev, per_patch, 256, &counts, &counts_off, &unused_ptr) ||
                    !S.arena.Alloc(S.dev, per_patch, 256, &offsets, &offsets_off, &unused_ptr) ||
                    !S.arena.Alloc(S.dev, sizeof(ps4gnm_tess::Result), 256, &t.result, &t.result_off, &unused_ptr) ||
                    !S.arena.Alloc(S.dev, (size_t)tess_points * 16, 256, &t.points, &t.points_off, &unused_ptr) ||
                    !S.arena.Alloc(S.dev, (size_t)tess_indices * 4, 256, &t.indices, &t.indices_off, &unused_ptr)) {
                    NoteSkip(SkipReason::Arena);
                    return;
                }
                t.indices_len = (uint64_t)tess_indices * 4;
                ps4gnm_tess::Params tp = tpipe->tess;
                tp.patch_count = patch_count;
                tp.point_capacity = tess_points;
                tp.index_capacity = tess_indices;
                tp.base_instance = instance_offset + inst_idx; // as the hardware path's DrawPatches
                S.be->Barrier(kGnmStageDispatch, kGnmStageDispatch, kGnmScopeBuffers); // the HS's factors
                S.be->BindBytes(GnmStage::Compute, ps4gnm_tess::kParamsSlot, &tp, sizeof(tp));
                S.be->BindBuffer(GnmStage::Compute, ps4gnm_tess::kFactorsSlot, tf_buf, tf_inst_off);
                S.be->BindBuffer(GnmStage::Compute, ps4gnm_tess::kCountsSlot, counts, counts_off);
                S.be->BindBuffer(GnmStage::Compute, ps4gnm_tess::kOffsetsSlot, offsets, offsets_off);
                S.be->BindBuffer(GnmStage::Compute, ps4gnm_tess::kResultSlot, t.result, t.result_off);
                S.be->BindBuffer(GnmStage::Compute, ps4gnm_tess::kPointsSlot, t.points, t.points_off);
                S.be->BindBuffer(GnmStage::Compute, ps4gnm_tess::kIndicesSlot, t.indices, t.indices_off);
                S.be->BindBuffer(GnmStage::Compute, ps4gnm_tess::kFeedbackSlot, tpipe->tess_feedback, 0);
                S.be->SetComputePipeline(tess_kernels->count);
                S.be->DispatchThreads(MTLSizeMake(patch_count, 1, 1), MTLSizeMake(64, 1, 1));
                S.be->Barrier(kGnmStageDispatch, kGnmStageDispatch, kGnmScopeBuffers);
                S.be->SetComputePipeline(tess_kernels->offsets);
                S.be->DispatchThreads(MTLSizeMake(1, 1, 1), MTLSizeMake(1, 1, 1));
                S.be->Barrier(kGnmStageDispatch, kGnmStageDispatch, kGnmScopeBuffers);
                S.be->SetComputePipeline(tess_kernels->emit);
                S.be->DispatchThreads(MTLSizeMake(patch_count, 1, 1), MTLSizeMake(64, 1, 1));
                S.n_cbarriers += 3;
                S.cbarriers_total += 3;
                g_cstate.Reset(S.be->EncoderSerial()); // the kernels' bindings replaced the tracked ones
                tess_out.push_back(t);
            }
        }
    }

    // ---- Step 2: Queue DS + PS Render Pass for Batched Execution (FlushPendingTess)
    meta_undo.Keep();
    PendingTessDraw p{};
    p.sig = sig;
    p.key = key;
    for (int i = 0; i < 9; ++i) p.hold[i] = hold[i];
    p.clr = clr;
    p.tpipe = tpipe;
    p.depth_fmt = depth_fmt;
    p.vp = vp;
    p.sc = sc;
    p.rs = rs;
    p.regs = regs;
    p.vs = vs;
    p.ps = ps;
    p.vs_addr = r.vs_addr;
    p.ps_addr = r.ps_addr;
    memcpy(p.vs_ud, r.vs_ud, sizeof(p.vs_ud));
    memcpy(p.ps_ud, r.ps_ud, sizeof(p.ps_ud));
    p.vs_flat = std::move(r.vs_flat);
    p.ps_flat = std::move(r.ps_flat);
    p.vs_img = std::move(r.vs_img);
    p.ps_img = std::move(r.ps_img);
    p.hs_cp_buf = hs_cp_buf;
    p.hs_patch_buf = hs_patch_buf;
    p.tf_buf = tf_buf;
    p.hs_cp_off = hs_cp_off;
    p.hs_patch_off = hs_patch_off;
    p.tf_off = tf_off;
    p.hs_cp_inst_bytes = hs_cp_inst_bytes;
    p.hs_patch_inst_bytes = hs_patch_inst_bytes;
    p.tf_inst_bytes = tf_inst_bytes;
    p.out_cp = out_cp;
    p.patch_count = patch_count;
    p.inst = inst;
    p.instance_offset = instance_offset;
    p.count = args.count;
    p.indirect_addr = args.indirect_addr;
    p.name = args.name;
    p.hazards_resolved = true;
    p.tess_out = std::move(tess_out);
    g_pending_tess.push_back(std::move(p));
    if (can_hoist) FlushPendingTess();
}

void EncodeGsDraw(DrawRec& r) {
    const DrawArgs& args = r.args;
    RenderState& rs = r.rs;
    const RegSnap& regs = r.regs;
    Shader* const es = r.ls_es;
    Shader* const gs = r.hs_gs;
    Shader* const ps = r.ps;
    if (!es || !gs) return;

    StageImagesScope images(&r.ls_es_img, &r.hs_gs_img, &r.ps_img, nullptr);
    const FlatStage table_stages[3] = {
        {es, r.ls_es_ud, &r.ls_es_rt, &r.ls_es_flat, &r.ls_es_img, &r.ls_es_reads},
        {gs, r.hs_gs_ud, &r.hs_gs_rt, &r.hs_gs_flat, &r.hs_gs_img, &r.hs_gs_reads},
        {ps, r.ps_ud, &r.ps_rt, &r.ps_flat, &r.ps_img, &r.ps_reads},
    };
    bool refreshed = false;
    if (!ResolveFlatHazards(table_stages, 3, r.table_snap, &refreshed)) {
        cap::SetSkipped(kCapFlatHazardSkip);
        NoteSkip(SkipReason::TableHazard);
        return;
    }
    if (refreshed && !RefreshVertexInputs(r, es, r.ls_es_ud)) return;

    PassKey key;
    id<MTLTexture> hold[9] = {};
    uint32_t color_fmt[8] = {}, write_mask[8] = {};
    ClearReq clr;
    MetaTakeUndo meta_undo;
    DepthWriteScope depth_written;
    uint32_t rt_w = 16384, rt_h = 16384, samples = 0;
    bool any_rt = false;
    const uint32_t mrt_mask = ps ? ps->info.mrt_mask : 0;
    for (int i = 0; i < 8; ++i) {
        const ColorTarget& c = rs.color[i];
        if (!c.enabled || !(mrt_mask & (1u << i))) continue;
        if (!c.mtl_format) continue;
        if (c.fast_clear || c.compression) RegisterMeta(c.cmask_address);
        MarkCmaskDrawn(c);
        RegisterDcc(c);
        const bool pending_write = c.num_samples == 1 && S.detile_pso != nil &&
                                   BackendHas(kGnmCapCompute | kGnmCapCopies) &&
                                   OverlapsPendingWrite(c.address, std::max<uint64_t>(c.slice_bytes, 1));
        id<MTLTexture> grown_from = nil;
        id<MTLTexture> t = S.tex->GetColorTarget(c, true, c.mtl_write_mask != 0, pending_write, &grown_from);
        if (!t) continue;
        if (grown_from && BackendHas(kGnmCapCopies, "copy of a grown color array's slices")) {
            EndEncoders();
            EnsureCmd();
            S.be->BeginCopies();
            for (NSUInteger sl = 0; sl < grown_from.arrayLength && sl < t.arrayLength; ++sl)
                S.be->CopyTextureRegion(grown_from, (uint32_t)sl, 0, MTLOriginMake(0, 0, 0),
                                        MTLSizeMake(t.width, t.height, 1), t, (uint32_t)sl, 0, MTLOriginMake(0, 0, 0));
            S.be->EndEncoder();
        }
        if (samples && t.sampleCount != samples) continue;
        samples = (uint32_t)t.sampleCount;
        key.color[i] = t;
        key.color_slice[i] = t.textureType == MTLTextureType2DArray
                                 ? std::min<uint32_t>(c.base_slice, (uint32_t)t.arrayLength - 1)
                                 : 0;
        key.color_addr[i] = c.address;
        key.color_size[i] = c.slice_bytes ? (uint64_t)c.slice_bytes * std::max(1u, c.num_slices)
                                          : (uint64_t)c.pitch * c.height * 4;
        hold[i] = t;
        color_fmt[i] = (uint32_t)t.pixelFormat;
        write_mask[i] = c.mtl_write_mask;
        rt_w = std::min<uint32_t>(rt_w, (uint32_t)t.width);
        rt_h = std::min<uint32_t>(rt_h, (uint32_t)t.height);
        any_rt = true;
        uint64_t clear_seq = 0;
        const uint32_t cmask_slice = std::min<uint32_t>(c.base_slice, 63);
        if (c.fast_clear && TakeMetaCleared(c.cmask_address, &clear_seq, cmask_slice, CmaskSliceBytesOf(c))) {
            meta_undo.Add(c.cmask_address, cmask_slice, clear_seq);
            if (ClearColorFor(t.pixelFormat, c.clear_word0, c.clear_word1, &clr.color_value[i])) {
                clr.color[i] = true;
                NoteClearedColor(c, t, clear_seq);
            }
        }
    }

    uint32_t depth_fmt = 0;
    const DepthTarget& db = rs.depth;
    const bool want_depth = rs.ds.depth_test || rs.ds.stencil_test;
    if (want_depth && db.bound && db.mtl_format) {
        if (db.htile_enable) RegisterMeta(db.htile_address);
        id<MTLTexture> grown_from = nil;
        const auto stencil_writes = [](const StencilFace& f) {
            return f.write_mask != 0 && (f.fail != MTLStencilOperationKeep || f.depth_fail != MTLStencilOperationKeep ||
                                         f.pass != MTLStencilOperationKeep);
        };
        const bool ds_written = rs.ds.depth_write || db.depth_clear_enable || db.stencil_clear_enable ||
                                (rs.ds.stencil_test && (stencil_writes(rs.ds.front) || stencil_writes(rs.ds.back)));
        id<MTLTexture> t = S.tex->GetDepthTarget(db, &grown_from, ds_written);
        if (t && grown_from && BackendHas(kGnmCapCopies, "copy of a grown depth array's slices")) {
            EndEncoders();
            EnsureCmd();
            S.be->BeginCopies();
            for (NSUInteger sl = 0; sl < grown_from.arrayLength && sl < t.arrayLength; ++sl)
                S.be->CopyTextureRegion(grown_from, (uint32_t)sl, 0, MTLOriginMake(0, 0, 0),
                                        MTLSizeMake(t.width, t.height, 1), t, (uint32_t)sl, 0, MTLOriginMake(0, 0, 0));
            S.be->EndEncoder();
        }
        if (t && (!samples || t.sampleCount == samples)) {
            SyncDepthSibling(db, t);
            samples = (uint32_t)t.sampleCount;
            key.depth = t;
            key.depth_slice = t.textureType == MTLTextureType2DArray
                                  ? std::min<uint32_t>(db.base_slice, (uint32_t)t.arrayLength - 1)
                                  : 0;
            key.depth_addr = db.z_read_address;
            key.depth_size = db.slice_bytes ? (uint64_t)db.slice_bytes * std::max(1u, db.num_slices)
                                            : (uint64_t)db.pitch * db.height * 4;
            key.stencil_addr = db.stencil_read_address;
            key.stencil_size = db.StencilBytes();
            hold[8] = t;
            depth_fmt = (uint32_t)t.pixelFormat;
            rt_w = std::min<uint32_t>(rt_w, (uint32_t)t.width);
            rt_h = std::min<uint32_t>(rt_h, (uint32_t)t.height);
            any_rt = true;
            if (db.stencil_read_address) S.stencil_to_z[db.stencil_read_address] = db.z_read_address;
            const uint32_t dc = regs[0xA200];
            const bool depth_enable = (dc >> 1) & 1, depth_write = (dc >> 2) & 1;
            if (depth_write || rs.ds.stencil_test || db.depth_clear_enable || db.stencil_clear_enable)
                S.depth_last_write[(__bridge void*)t] = ++S.depth_write_clock; // SyncDepthSibling
            uint64_t htile_seq = 0;
            const uint32_t htile_slice = std::min<uint32_t>(db.base_slice, 63);
            const bool htile_clear =
                db.htile_enable && TakeMetaCleared(db.htile_address, &htile_seq, htile_slice, HtileSliceBytesOf(db));
            if (htile_clear) meta_undo.Add(db.htile_address, htile_slice, htile_seq);
            if ((db.depth_clear_enable && depth_enable && depth_write) || htile_clear) {
                clr.depth = true;
                clr.depth_value = db.depth_clear;
                const uint64_t za = db.z_read_address ? db.z_read_address : db.stencil_read_address;
                const uint64_t seq = (db.depth_clear_enable && depth_enable && depth_write) ? S.committed_seq + 1
                                                                                              : htile_seq;
                if (db.z_read_address && db.slice_bytes && seq)
                    S.tex->NoteExactWrite(za, t, za + (uint64_t)db.base_slice * db.slice_bytes,
                                          za + (uint64_t)(db.base_slice + 1) * db.slice_bytes, seq);
            }
            if (ps4gnm::DepthValuesChange(rs.ds.depth_test, rs.ds.depth_write, clr.depth)) depth_written.Writes(t);
            if (db.stencil_clear_enable && HasStencil(t.pixelFormat)) {
                clr.stencil = true;
                clr.stencil_value = db.stencil_clear;
            }
        }
    }
    if (!samples) samples = 1;
    const uint32_t aa_samples = AaSamples(regs);
    SetSampleLocs(key, regs, samples, aa_samples);
    if (!any_rt) {
        if (!ps) {
            rt_w = 16;
            rt_h = 16;
        } else {
            rt_w = std::max(1u, std::min(16384u, rs.scissor.x + rs.scissor.width));
            rt_h = std::max(1u, std::min(16384u, rs.scissor.y + rs.scissor.height));
        }
    }
    key.width = any_rt ? 0 : rt_w;
    key.height = any_rt ? 0 : rt_h;

    const bool indirect = args.indirect_addr != 0;
    const uint32_t index_mode = args.indexed ? (indirect ? 2u : (args.index_type == 1 ? 2u : 1u)) : 0u;
    id<MTLBuffer> ib = nil;
    uint64_t ib_off = 0;
    uint64_t ib_limit = 0;
    if (args.indexed) {
        const uint64_t isz = args.index_type == 1 ? 4 : 2;
        if (indirect) {
            const uint64_t bytes = (uint64_t)args.max_index * isz;
            if (!args.index_base || !GuestBuffer(args.index_base, bytes, GuestAccess::Read, &ib, &ib_off)) {
                NoteSkip(SkipReason::IndexBuffer);
                return;
            }
            ib_limit = args.max_index;
        } else {
            const uint64_t addr = args.index_base + (uint64_t)args.index_offset * isz;
            const uint64_t bytes = (uint64_t)args.count * isz;
            if (!args.index_base || !GuestBuffer(addr, bytes, GuestAccess::Read, &ib, &ib_off)) {
                RLog("ib", "%s: index buffer 0x%llx unavailable", args.name, (unsigned long long)addr);
                NoteSkip(SkipReason::IndexBuffer);
                return;
            }
            if (ib_off & 3) {
                void* ptr;
                size_t aoff;
                if (!S.arena.Alloc(S.dev, bytes, 16, &ib, &aoff, &ptr)) {
                    NoteSkip(SkipReason::Arena);
                    return;
                }
                memcpy(ptr, S.ctx->mem_base + addr, bytes);
                ib_off = aoff;
            }
        }
    }
    id<MTLBuffer> ind_arg_buf = nil;
    uint64_t ind_arg_off = 0;
    if (indirect) {
        if (!GuestBuffer(args.indirect_addr, args.indexed ? 20 : 16, GuestAccess::Read, &ind_arg_buf, &ind_arg_off) ||
            (ind_arg_off & 3)) {
            NoteSkip(SkipReason::IndirectArgs);
            return;
        }
    }

    const bool a2c = (regs[0xA2DC] & 1) != 0;
    const bool emulate_depth_neg_one_to_one =
        ((regs[0xA204] >> 19) & 1u) == 0 && !S.profile.supports_depth_clip_control;
    bool gs_compiling = false;
    const GsPipelineState* gpipe =
        GetGsPipelines(es, gs, ps, rs, color_fmt, write_mask, depth_fmt, samples, a2c, index_mode,
                       emulate_depth_neg_one_to_one, &gs_compiling);
    if (!gpipe && gs_compiling) {
        NoteDrawPendingCompile();
        return;
    }
    if (!gpipe) {
        NoteSkip(SkipReason::PipelineFailed);
        return;
    }

    MTLViewport vp;
    MTLScissorRect sc;
    const uint32_t pw = any_rt ? rt_w : key.width, ph = any_rt ? rt_h : key.height;
    if (rs.num_viewports > 0) {
        const Viewport& v = rs.viewports[0];
        vp = ToMTLViewport(v);
        vp.znear = std::min(1.0, std::max(0.0, vp.znear));
        vp.zfar = std::min(1.0, std::max(0.0, vp.zfar));
        sc = ToMTLScissor(rs.scissors[0], pw, ph);
    } else {
        vp = MTLViewport{0, 0, (double)pw, (double)ph, 0, 1};
        sc = ToMTLScissor(rs.scissor, pw, ph);
    }
    if (sc.width == 0 || sc.height == 0) {
        NoteSkip(SkipReason::ScissorEmpty);
        return;
    }

    uint32_t vertex_offset = regs[0xA102];
    uint32_t instance_offset = 0;
    if (es->info.has_fetch_shader) {
        if (vertex_offset == 0 && es->info.vertex_offset_sgpr >= 0 && es->info.vertex_offset_sgpr < 16)
            vertex_offset = r.ls_es_ud[es->info.vertex_offset_sgpr];
        if (es->info.instance_offset_sgpr >= 0 && es->info.instance_offset_sgpr < 16)
            instance_offset = r.ls_es_ud[es->info.instance_offset_sgpr];
    }

    uint32_t prim_count = 0;
    uint32_t gs_prim_type = 0; // 0=list, 1=strip, 2=fan, 3=adj_list, 4=adj_strip, 5=patch
    uint32_t verts_per_prim = std::max(1u, gpipe->input_vertices);
    const uint32_t index_count = args.count;
    if (!indirect) {
        switch (rs.raster.prim) {
            case PrimitiveType::PointList:
                prim_count = index_count;
                gs_prim_type = 0;
                verts_per_prim = 1;
                break;
            case PrimitiveType::LineList:
                prim_count = index_count / 2;
                gs_prim_type = 0;
                verts_per_prim = 2;
                break;
            case PrimitiveType::LineStrip:
                prim_count = index_count >= 2 ? index_count - 1 : 0;
                gs_prim_type = 1;
                verts_per_prim = 2;
                break;
            case PrimitiveType::TriangleList:
                prim_count = index_count / 3;
                gs_prim_type = 0;
                verts_per_prim = 3;
                break;
            case PrimitiveType::TriangleFan:
                prim_count = index_count >= 3 ? index_count - 2 : 0;
                gs_prim_type = 2;
                verts_per_prim = 3;
                break;
            case PrimitiveType::TriangleStrip:
                prim_count = index_count >= 3 ? index_count - 2 : 0;
                gs_prim_type = 1;
                verts_per_prim = 3;
                break;
            case PrimitiveType::AdjLineList:
                prim_count = index_count / 4;
                gs_prim_type = 3;
                verts_per_prim = 4;
                break;
            case PrimitiveType::AdjLineStrip:
                prim_count = index_count >= 4 ? index_count - 3 : 0;
                gs_prim_type = 4;
                verts_per_prim = 4;
                break;
            case PrimitiveType::AdjTriangleList:
                prim_count = index_count / 6;
                gs_prim_type = 3;
                verts_per_prim = 6;
                break;
            case PrimitiveType::AdjTriangleStrip:
                prim_count = index_count >= 6 ? (index_count - 4) / 2 : 0;
                gs_prim_type = 4;
                verts_per_prim = 6;
                break;
            default:
                prim_count = index_count / verts_per_prim;
                gs_prim_type = 0;
                break;
        }
        if (prim_count == 0) return;
    }
    (void)gs_prim_type;

    const uint32_t inst = indirect ? 1u : std::max(1u, args.num_instances);
    const uint32_t max_out_verts = std::max(1u, gpipe->max_vertices);
    const uint32_t idx_slots = std::max(1u, gpipe->index_slots);

    constexpr size_t kGsControlCopyGroups = 0;
    constexpr size_t kGsControlEsGroups = 16;
    constexpr size_t kGsControlGsGroups = 32;
    constexpr size_t kGsControlStageIn = 48;
    constexpr size_t kGsControlDraw = 80;
    constexpr size_t kGsControlParams = 256;
    constexpr size_t kGsControlSize = 512;

    uint32_t ind_capacity = 0;
    id<MTLBuffer> ind_ctrl_buf = nil, ind_copy_ib = nil;
    size_t ind_ctrl_off = 0, ind_copy_off = 0;
    if (indirect) {
        const size_t per_prim = (size_t)verts_per_prim * std::max(4u, gpipe->es_stride) +
                                (size_t)max_out_verts * std::max(16u, gpipe->record_stride) +
                                (size_t)idx_slots * sizeof(uint32_t) +
                                (args.indexed ? (size_t)verts_per_prim * sizeof(uint32_t) : 0);
        constexpr size_t kBudget = 4ull << 20; // 4 MiB max per indirect GS draw
        ind_capacity = (uint32_t)std::clamp<size_t>(kBudget / std::max<size_t>(per_prim, 1), 1, 65536);
        prim_count = ind_capacity;
    }

    const uint32_t total_prims = prim_count * inst;
    const uint32_t es_verts_per_inst = indirect ? prim_count * verts_per_prim : index_count;
    const uint32_t total_es_verts = es_verts_per_inst * inst;

    const size_t es_out_bytes = std::max<size_t>(256, (size_t)total_es_verts * std::max(4u, gpipe->es_stride));
    const size_t gs_rec_bytes =
        std::max<size_t>(256, (size_t)total_prims * max_out_verts * std::max(16u, gpipe->record_stride));
    const size_t gs_idx_bytes = std::max<size_t>(256, (size_t)total_prims * idx_slots * sizeof(uint32_t));

    id<MTLBuffer> es_out_buf = nil, gs_rec_buf = nil, gs_idx_buf = nil;
    size_t es_out_off = 0, gs_rec_off = 0, gs_idx_off = 0;
    void* unused_ptr = nullptr;
    if (!S.arena.Alloc(S.dev, es_out_bytes, 256, &es_out_buf, &es_out_off, &unused_ptr) ||
        !S.arena.Alloc(S.dev, gs_rec_bytes, 256, &gs_rec_buf, &gs_rec_off, &unused_ptr) ||
        !S.arena.Alloc(S.dev, gs_idx_bytes, 256, &gs_idx_buf, &gs_idx_off, &unused_ptr)) {
        NoteSkip(SkipReason::Arena);
        return;
    }
    if (indirect) {
        if (!S.arena.Alloc(S.dev, kGsControlSize, 256, &ind_ctrl_buf, &ind_ctrl_off, &unused_ptr)) {
            NoteSkip(SkipReason::Arena);
            return;
        }
        if (args.indexed) {
            const size_t copy_bytes = std::max<size_t>(256, (size_t)total_es_verts * sizeof(uint32_t));
            if (!S.arena.Alloc(S.dev, copy_bytes, 256, &ind_copy_ib, &ind_copy_off, &unused_ptr)) {
                NoteSkip(SkipReason::Arena);
                return;
            }
        }
    }

    for (int i = 0; i < 8; ++i)
        if (key.color[i]) RefreshGuestNewer(rs.color[i].address, key.color[i], true);
    if (cap::g_pass) cap::NoteTargets(key, rs, clr.depth, clr.stencil);

    if (!g_only_clears) {
        for (int si = 0; si < 3; ++si) {
            if (!table_stages[si].s) continue;
            ResolveTextureHazards(table_stages[si].s, *table_stages[si].flat);
            PrepareDepthCompanions(table_stages[si].s, *table_stages[si].flat);
        }
    }

    const gcn_push_data push = MakePushData(regs);
    BindCtx bc{&regs, 1};
    std::string why;

    // ---- Step 1: Compute Pre-Pass (ES + GS)
    key.layered = gpipe->writes_layer;
    const bool can_hoist = S.pass.CanSubsume(key) && !clr.any() &&
                           CanHoistPrePass(args, r, *es, r.ls_es_flat, *gs, r.hs_gs_flat);
    if (!g_only_clears) {
        std::optional<UploadTargetScope> hoist_scope;
        if (can_hoist) hoist_scope.emplace();
        PrePassEncoder(can_hoist);
        if (indirect) {
            const GsIndirectKernels& ind_k = GetGsIndirectKernels();
            if (!ind_k.prep || !ind_k.copy) {
                NoteSkip(SkipReason::PipelineFailed);
                return;
            }
            S.be->Barrier(kGnmStageDispatch, kGnmStageDispatch, kGnmScopeBuffers);
            S.be->SetComputePipeline(ind_k.prep);
            S.be->BindBuffer(GnmStage::Compute, 0, ind_arg_buf, ind_arg_off);
            S.be->BindBuffer(GnmStage::Compute, 1, ind_ctrl_buf, ind_ctrl_off);
            const uint32_t cfg[5] = {
                verts_per_prim,
                ind_capacity,
                idx_slots,
                (uint32_t)std::min<uint64_t>(ib_limit, ~0u),
                args.indexed ? (args.index_type == 1 ? 4u : 2u) : 0u,
            };
            S.be->BindBytes(GnmStage::Compute, 2, cfg, sizeof(cfg));
            S.be->Dispatch(MTLSizeMake(1, 1, 1), MTLSizeMake(1, 1, 1));
            S.be->Barrier(kGnmStageDispatch, kGnmStageDispatch, kGnmScopeBuffers);
            S.n_cbarriers++;
            S.cbarriers_total++;
            if (args.indexed) {
                S.be->SetComputePipeline(ind_k.copy);
                S.be->BindBuffer(GnmStage::Compute, 0, ib, ib_off);
                S.be->BindBuffer(GnmStage::Compute, 1, ind_copy_ib, ind_copy_off);
                S.be->BindBuffer(GnmStage::Compute, 2, ind_ctrl_buf, ind_ctrl_off);
                S.be->DispatchIndirect(ind_ctrl_buf, ind_ctrl_off + kGsControlCopyGroups, MTLSizeMake(64, 1, 1));
                S.be->Barrier(kGnmStageDispatch, kGnmStageDispatch, kGnmScopeBuffers);
                S.n_cbarriers++;
                S.cbarriers_total++;
            }
            g_cstate.Reset(S.be->EncoderSerial());
        }

        uint64_t cserial = S.be->EncoderSerial();
        if (!g_cstate.Tracks(cserial) || !g_cstate.Same(g_cstate.pso, (__bridge const void*)gpipe->es_pso))
            S.be->SetComputePipeline(gpipe->es_pso);
        S.storage_bound.clear();
        S.buffer_stores.clear();
        Binder eb{.stage = Stage::Compute, .serial = cserial};
        if (!BindStage(es, r.ls_es_ud, r.ls_es_flat, eb, bc, push, &why)) {
            RLog("bind", "%s: ES bind failed: %s", args.name, why.c_str());
            NoteSkip(SkipReason::VsBind);
            return;
        }
        if (S.be->OpenEncoder() != GnmEncoder::Compute || S.be->EncoderSerial() != cserial) {
            PrePassEncoder(can_hoist);
            cserial = S.be->EncoderSerial();
            if (!g_cstate.Tracks(cserial) || !g_cstate.Same(g_cstate.pso, (__bridge const void*)gpipe->es_pso))
                S.be->SetComputePipeline(gpipe->es_pso);
            S.storage_bound.clear();
            S.buffer_stores.clear();
            eb = Binder{.stage = Stage::Compute, .serial = cserial};
            if (!BindStage(es, r.ls_es_ud, r.ls_es_flat, eb, bc, push, &why)) {
                NoteSkip(SkipReason::VsBind);
                return;
            }
        }
        eb.Buffer(es_out_buf, es_out_off, GCN_TESS_OUTPUT_BUFFER_SLOT);
        if (args.indexed) {
            if (indirect)
                eb.Buffer(ind_copy_ib, ind_copy_off, GCN_TESS_INDEX_BUFFER_SLOT);
            else
                eb.Buffer(ib, ib_off, GCN_TESS_INDEX_BUFFER_SLOT);
        }
        // the vertex range (gcn_recompiler.h GCN_TESS_STAGE_IN_REGION_SLOT): origin, then size; the
        // indirect one as bb_gs_prep wrote it
        if (indirect) {
            eb.Buffer(ind_ctrl_buf, ind_ctrl_off + kGsControlStageIn, GCN_TESS_STAGE_IN_REGION_SLOT);
            S.be->DispatchIndirect(ind_ctrl_buf, ind_ctrl_off + kGsControlEsGroups, MTLSizeMake(1, 1, 1));
        } else {
            const uint32_t region[6] = {vertex_offset, instance_offset, 0, es_verts_per_inst, inst, 1};
            eb.Bytes(region, sizeof(region), GCN_TESS_STAGE_IN_REGION_SLOT);
            const uint32_t es_tg_x =
                std::max<uint32_t>(1u, std::min<uint32_t>(64u, (uint32_t)gpipe->es_pso.maxTotalThreadsPerThreadgroup));
            S.be->DispatchThreads(MTLSizeMake(es_verts_per_inst, inst, 1), MTLSizeMake(es_tg_x, 1, 1));
        }
        FlushBufferStores();

        S.be->Barrier(kGnmStageDispatch, kGnmStageDispatch, kGnmScopeBuffers);
        S.n_cbarriers++;
        S.cbarriers_total++;

        if (!g_cstate.Tracks(cserial) || !g_cstate.Same(g_cstate.pso, (__bridge const void*)gpipe->gs_pso))
            S.be->SetComputePipeline(gpipe->gs_pso);
        S.storage_bound.clear();
        S.buffer_stores.clear();
        Binder gb{.stage = Stage::Compute, .serial = cserial};
        if (!BindStage(gs, r.hs_gs_ud, r.hs_gs_flat, gb, bc, push, &why)) {
            RLog("bind", "%s: GS bind failed: %s", args.name, why.c_str());
            NoteSkip(SkipReason::VsBind);
            return;
        }
        if (S.be->OpenEncoder() != GnmEncoder::Compute || S.be->EncoderSerial() != cserial) {
            PrePassEncoder(can_hoist);
            cserial = S.be->EncoderSerial();
            if (!g_cstate.Tracks(cserial) || !g_cstate.Same(g_cstate.pso, (__bridge const void*)gpipe->gs_pso))
                S.be->SetComputePipeline(gpipe->gs_pso);
            S.storage_bound.clear();
            S.buffer_stores.clear();
            gb = Binder{.stage = Stage::Compute, .serial = cserial};
            if (!BindStage(gs, r.hs_gs_ud, r.hs_gs_flat, gb, bc, push, &why)) {
                NoteSkip(SkipReason::VsBind);
                return;
            }
        }
        gb.Buffer(es_out_buf, es_out_off, GCN_GEO_ES_BUFFER_SLOT);
        gb.Buffer(gs_rec_buf, gs_rec_off, GCN_GEO_RECORD_BUFFER_SLOT);
        gb.Buffer(gs_idx_buf, gs_idx_off, GCN_GEO_INDEX_BUFFER_SLOT);
        const uint32_t gs_tg_x =
            std::max<uint32_t>(1u, std::min<uint32_t>(64u, (uint32_t)gpipe->gs_pso.maxTotalThreadsPerThreadgroup));
        if (indirect) {
            gb.Buffer(ind_ctrl_buf, ind_ctrl_off + kGsControlParams, GCN_GEO_PARAMS_BUFFER_SLOT);
            S.be->DispatchIndirect(ind_ctrl_buf, ind_ctrl_off + kGsControlGsGroups, MTLSizeMake(gs_tg_x, 1, 1));
        } else {
            const uint32_t gs_params[2] = {total_prims, 0u};
            gb.Bytes(gs_params, sizeof(gs_params), GCN_GEO_PARAMS_BUFFER_SLOT);
            S.be->DispatchThreads(MTLSizeMake(total_prims, 1, 1), MTLSizeMake(gs_tg_x, 1, 1));
        }
        FlushBufferStores();
    }

    // ---- Step 2: Render Pass (Pass-Through VS + PS)
    if (key.layered && key.color[0]) {
        RLog("gs-layered", "layered draw into 0x%llx: %lux%lu, %lu layers",
             (unsigned long long)key.color_addr[0], (unsigned long)key.color[0].width,
             (unsigned long)key.color[0].height, (unsigned long)key.color[0].arrayLength);
    }
    if (S.be->OpenEncoder() == GnmEncoder::Render) {
        key.has_hazard = HasPassAttachmentHazard(S.pass, es, r.ls_es_flat, ps, r.ps_flat);
    }
    if (!BeginPass(key, clr, hold, true)) {
        NoteSkip(SkipReason::PassBegin);
        return;
    }
    if (StageMayWrite(ps)) S.be->NoteFragmentStores();
    S.be->NoteVertexStores(); // (not looked into)
    S.pass_use.Draw(0, PassUse::kAll);
    S.be->NotePassWrites(PassUse::kAll);
    meta_undo.Keep();
    if (g_only_clears) {
        S.n_clear_only++;
        return;
    }

    const uint64_t enc_serial = S.be->EncoderSerial();
    EncoderState* est = g_rstate.Tracks(enc_serial) ? &g_rstate : nullptr;
    if (!est || !est->Same(est->pso, (__bridge const void*)gpipe->vs_ps_pso))
        S.be->SetRenderPipeline(gpipe->vs_ps_pso);
    const bool has_depth = depth_fmt != 0;
    const bool has_stencil = has_depth && HasStencil((MTLPixelFormat)depth_fmt);
    id<MTLDepthStencilState> dss = GetDepthStencil(rs.ds, has_depth, has_stencil);
    if (!est || !est->Same(est->dss, (__bridge const void*)dss)) S.be->SetDepthStencil(dss);
    {
        EncoderState::Fixed f;
        memset(&f, 0, sizeof(f));
        f.vp = vp;
        f.sc = sc;
        f.stencil_ref[0] = rs.ds.front.reference;
        f.stencil_ref[1] = rs.ds.back.reference;
        f.cull = (uint32_t)rs.raster.cull_mode;
        f.winding = (uint32_t)rs.raster.winding;
        f.fill = (uint32_t)rs.raster.fill_mode;
        f.clip = rs.raster.depth_clip ? (uint32_t)MTLDepthClipModeClip : (uint32_t)MTLDepthClipModeClamp;
        if (rs.raster.depth_bias) {
            f.bias[0] = rs.raster.bias_constant;
            f.bias[1] = rs.raster.bias_slope;
            f.bias[2] = rs.raster.bias_clamp;
        }
        for (int i = 0; i < 4; ++i) f.blend[i] = rs.blend_constants[i];
        uint32_t changed = kGnmFixedViewport | kGnmFixedScissor | kGnmFixedCull | kGnmFixedWinding |
                           kGnmFixedFill | kGnmFixedClip | kGnmFixedBias | kGnmFixedBlend;
        if (has_stencil) changed |= kGnmFixedStencilRef;
        S.be->SetFixed(f, changed);
        if (est) {
            est->fixed_stencil = has_stencil;
            est->fixed = f;
            est->fixed_gen = est->gen;
        }
    }

    S.buffer_stores.clear();
    if (ps) {
        Binder fb{.stage = Stage::Fragment, .serial = enc_serial};
        if (!BindStage(ps, r.ps_ud, r.ps_flat, fb, bc, push, &why)) {
            RLog("bind", "%s: PS bind failed: %s", args.name, why.c_str());
            NoteSkip(SkipReason::PsBind);
            return;
        }
    }
    if (S.be->OpenEncoder() != GnmEncoder::Render || S.be->EncoderSerial() != enc_serial) {
        NoteSkip(SkipReason::Reencode);
        return;
    }
    Binder vb{.stage = Stage::Vertex, .serial = enc_serial};
    // The pass-through vertex shader generated by RewriteGeometryShader reads `records [[buffer(0)]]`.
    vb.Buffer(gs_rec_buf, gs_rec_off, 0);

    OcclBeforeDraw(regs[0xA001]);
    const uint32_t gs_out_type = regs[0xA29B] & 0x3u; // VGT_GS_OUT_PRIM_TYPE: 0=PointList, 1=LineStrip, 2=TriStrip
    GnmDraw d;
    if (gs_out_type == 0)
        d.prim = MTLPrimitiveTypePoint;
    else if (gs_out_type == 1 || gpipe->output_primitive == GCN_GS_OUTPUT_LINE_STRIP)
        d.prim = MTLPrimitiveTypeLineStrip;
    else
        d.prim = MTLPrimitiveTypeTriangleStrip;
    d.index_type = MTLIndexTypeUInt32;
    d.index_buffer = gs_idx_buf;
    d.index_offset = gs_idx_off;
    d.index_length = gs_idx_bytes;
    if (indirect) {
        d.kind = GnmDrawKind::IndexedIndirect;
        d.indirect_buffer = ind_ctrl_buf;
        d.indirect_offset = ind_ctrl_off + kGsControlDraw;
    } else {
        d.kind = GnmDrawKind::Indexed;
        d.count = total_prims * idx_slots;
        d.instances = 1;
    }
    S.be->Draw(d);
    S.pending = true;
    S.n_draws++;
    FlushBufferStores();
    if (cap::g_pass) cap::Encoded(args.indirect_addr);
    {
        WorkRec wr;
        wr.what = args.name;
        wr.a = r.hs_gs_addr;
        wr.b = r.ps_addr;
        wr.n = args.count;
        wr.inst = inst;
        LogWork(wr);
    }
}

// A stage of the draw may write memory (guest memory access, a stored buffer, GDS, a storage image).
bool StageMayWrite(const Shader* s) {
    if (!s) return false;
    if (s->info.uses_guest_memory) return true;
    for (const gcn_buffer_binding& bb : s->bufs)
        if (bb.type == GCN_BUFFER_GDS || (bb.type == GCN_BUFFER_GUEST && bb.is_written)) return true;
    for (const gcn_image_binding& ib : s->imgs)
        if (ib.is_storage) return true;
    return false;
}

// The draw's vertex and instance offsets (shadPS4 GetDrawOffsets).
void DrawOffsets(const DrawRec& r, uint32_t* vertex_offset, uint32_t* instance_offset) {
    *vertex_offset = r.regs[0xA102]; // VGT_INDX_OFFSET
    *instance_offset = 0;
    const Shader* vs = r.vs;
    if (!vs->info.has_fetch_shader) return;
    if (*vertex_offset == 0 && vs->info.vertex_offset_sgpr >= 0 && vs->info.vertex_offset_sgpr < 16)
        *vertex_offset = r.vs_ud[vs->info.vertex_offset_sgpr];
    if (vs->info.instance_offset_sgpr >= 0 && vs->info.instance_offset_sgpr < 16)
        *instance_offset = r.vs_ud[vs->info.instance_offset_sgpr];
}

// Encodes the preparation of the indirect draw r of triangles (`how`) whose PS reads parameters per
// vertex (TriPrep) and fills *out. The indexed ones queued behind it (encq::t_batch) up to a job that
// may write memory or need every slot are prepared in the same compute pass, each in a slots region
// of its own: their draws take their preparation (g_tri_ahead) and the render pass stays open
// between them (a preparation pass of each would split it). Ends the open render pass unless the
// preparation was made with an earlier draw's. False: nothing encoded. Encoder thread.
bool EncodeTriangleIndirect(const DrawRec& r, ps4gnm_rect::Assembly how, uint32_t vertex_offset,
                            uint32_t instance_offset, ps4gnm_rect::Buffers* out) {
    static const bool no_batch = getenv("PS4_GNM_NO_TRI_PREP_BATCH") != nullptr;
    TriPrepAhead& b = g_tri_ahead;
    if (b.next < b.n && encq::t_batch && b.gen == encq::t_batch_gen && b.arena_taken == S.arena.taken) {
        for (uint32_t i = b.next; i < b.n; ++i) // a draw skipped before its preparation leaves its own
            if (b.p[i].job == encq::t_batch_idx) {
                *out = b.p[i].bufs;
                b.next = i + 1;
                return true;
            }
    }
    b.n = b.next = 0;
    if (!TriPrepBuffers()) return false;
    TakeRectOverflows();
    b.gen = encq::t_batch_gen;
    b.arena_taken = S.arena.taken; // a commit from here on recycles the staged records
    constexpr uint64_t all = kTriSlotBytes / 4;
    uint64_t used = TriSlotRegion(r.args, how);
    if (!StageTriPrep(r.args, *r.tri, how, vertex_offset, instance_offset, 0, used, &b.p[0])) return false;
    b.p[0].job = encq::t_batch_idx;
    b.n = 1;
    if (!no_batch && encq::t_batch && used < all) {
        const std::vector<encq::Job>& q = *encq::t_batch;
        const size_t end = std::min(q.size(), encq::t_batch_idx + 1 + 256);
        for (size_t i = encq::t_batch_idx + 1; i < end && b.n < TriPrepAhead::kMax; ++i) {
            const encq::Job& job = q[i];
            // a guest write's bytes are in memory already: the preparation reads them where it is
            if (job.kind == encq::JobKind::PassTransparent || job.kind == encq::JobKind::GuestWrite) continue;
            const DrawRec* nx = job.draw;
            // the record and indices of a later draw stay as they are up to a job that may write memory
            if (job.kind != encq::JobKind::Draw || !nx || nx->stage_mode != 0 || StageMayWrite(nx->vs) ||
                StageMayWrite(nx->ps))
                break;
            if (!nx->args.indirect_addr || !nx->tri) continue;
            const ps4gnm_rect::Assembly nhow = TriAssembly(nx->rs.raster.prim);
            const uint64_t first = (used + 63) & ~63ull; // 256-byte aligned regions
            const uint64_t slots = TriSlotRegion(nx->args, nhow);
            if (first + slots > all) break; // (a non-indexed draw needs every slot)
            uint32_t vo, io;
            DrawOffsets(*nx, &vo, &io);
            if (!StageTriPrep(nx->args, *nx->tri, nhow, vo, io, first, slots, &b.p[b.n])) break;
            b.p[b.n++].job = i;
            used = first + slots;
        }
    }
    EncodeTriPreps(b.p, b.n);
    *out = b.p[0].bufs;
    b.next = 1;
    return true;
}

// Peeks ahead through contiguous single-pass VsPs draws queued in encq::t_batch so a pass
// opening on a subset of attachments (e.g., Z-only prepass or depthless color draw) can pre-attach
// upcoming color/depth targets with write_mask = 0 (or depth_test = false) and merge subsequent
// draws into one Metal RenderPass without mid-frame load/store splits.
void ApplyPassLookahead(const DrawRec& cur, PassKey& key, __strong id<MTLTexture> hold[9], uint32_t color_fmt[8],
                        uint32_t& depth_fmt, const MTLScissorRect& cur_sc, uint32_t max_lookahead = 16) {
    static const bool no_lookahead = getenv("PS4_GNM_NO_PASS_LOOKAHEAD") != nullptr;
    if (no_lookahead) return;
    g_pass_splits.la_calls++;
    if (!encq::t_batch || encq::t_batch_idx + 1 >= encq::t_batch->size()) {
        g_pass_splits.la_no_next++;
        return;
    }
    static const bool eqaa_twins = getenv("PS4_GNM_EQAA_VIEWPORT") == nullptr;

    const size_t end = std::min(encq::t_batch->size(), encq::t_batch_idx + 1 + (size_t)max_lookahead);
    for (size_t i = encq::t_batch_idx + 1; i < end; ++i) {
        const encq::Job& job = (*encq::t_batch)[i];
        if (job.kind == encq::JobKind::PassTransparent) continue;
        const DrawRec* nx = job.draw;
        if (job.kind != encq::JobKind::Draw || !nx || nx->stage_mode != 0 ||
            (nx->args.indirect_addr && (nx->rs.raster.prim == PrimitiveType::QuadList ||
                                        nx->rs.raster.prim == PrimitiveType::RectList))) {
            g_pass_splits.la_stop_nondraw++;
            break;
        }

        const RenderState& nrs = nx->rs;
        const uint32_t nx_mrt = nx->ps ? nx->ps->info.mrt_mask : 0;

        PassKey cand{};
        id<MTLTexture> cand_color[8] = {};
        uint32_t cand_cslice[8] = {};
        uint64_t cand_caddr[8] = {}, cand_csize[8] = {};
        id<MTLTexture> cand_depth = nil;
        uint32_t cand_dslice = 0;
        uint64_t cand_daddr = 0, cand_saddr = 0, cand_dsize = 0, cand_ssize = 0;
        bool nx_any_rt = false;
        bool stop = false;

        for (int c = 0; c < 8; ++c) {
            const ColorTarget& ct = nrs.color[c];
            if (!ct.enabled || !(nx_mrt & (1u << c)) || !ct.mtl_format) continue;
            if (ct.num_samples > 1) {
                g_pass_splits.la_stop_diff++;
                stop = true;
                break;
            }
            const uint32_t cmask_sl = std::min<uint32_t>(ct.base_slice, 63);
            if (ct.fast_clear && IsMetaClearedPending(ct.cmask_address, cmask_sl, CmaskSliceBytesOf(ct))) {
                g_pass_splits.la_stop_clr++;
                stop = true;
                break;
            }
            const bool pending_write = S.detile_pso != nil && BackendHas(kGnmCapCompute | kGnmCapCopies) &&
                                       OverlapsPendingWrite(ct.address, std::max<uint64_t>(ct.slice_bytes, 1));
            id<MTLTexture> grown_from = nil;
            id<MTLTexture> t = S.tex->GetColorTarget(ct, true, false, pending_write, &grown_from);
            if (!t || grown_from || t.sampleCount != 1) {
                g_pass_splits.la_stop_diff++;
                stop = true;
                break;
            }
            const uint32_t sl =
                t.textureType == MTLTextureType2DArray ? std::min<uint32_t>(ct.base_slice, (uint32_t)t.arrayLength - 1) : 0;
            nx_any_rt = true;
            if (key.color[c]) {
                if (key.color[c] != t || key.color_slice[c] != sl) {
                    g_pass_splits.la_stop_diff++;
                    stop = true;
                    break;
                }
            } else {
                if (cur_sc.x + cur_sc.width > t.width || cur_sc.y + cur_sc.height > t.height) {
                    g_pass_splits.la_stop_sc++;
                    stop = true;
                    break;
                }
                cand_color[c] = t;
                cand_cslice[c] = sl;
                cand_caddr[c] = ct.address;
                cand_csize[c] =
                    ct.slice_bytes ? (uint64_t)ct.slice_bytes * std::max(1u, ct.num_slices) : (uint64_t)ct.pitch * ct.height * 4;
                cand.color[c] = t;
                cand.color_slice[c] = sl;
                cand.color_addr[c] = cand_caddr[c];
                cand.color_size[c] = cand_csize[c];
            }
        }
        if (stop) break;

        const bool nx_want_depth = nrs.ds.depth_test || nrs.ds.stencil_test;
        if (nx_want_depth && nrs.depth.bound && nrs.depth.mtl_format) {
            const DepthTarget& ndb = nrs.depth;
            if (ndb.num_samples > 1) {
                g_pass_splits.la_stop_diff++;
                break;
            }
            const uint32_t nx_aa = AaSamples(nx->regs);
            if (eqaa_twins && nx_aa > 1 && nx_aa <= 4 && !nrs.ds.stencil_test && S.dev.programmableSamplePositionsSupported) {
                g_pass_splits.la_stop_diff++;
                break;
            }
            id<MTLTexture> grown_from = nil;
            id<MTLTexture> dt = S.tex->GetDepthTarget(ndb, &grown_from, false);
            if (!dt || grown_from || dt.sampleCount != 1) {
                g_pass_splits.la_stop_diff++;
                break;
            }
            const uint32_t dc = nx->regs[0xA200];
            const bool d_en = (dc >> 1) & 1, d_wr = (dc >> 2) & 1;
            const uint32_t htile_sl = std::min<uint32_t>(ndb.base_slice, 63);
            const bool htile_pending =
                ndb.htile_enable && IsMetaClearedPending(ndb.htile_address, htile_sl, HtileSliceBytesOf(ndb));
            if ((ndb.depth_clear_enable && d_en && d_wr) || htile_pending ||
                (ndb.stencil_clear_enable && HasStencil(dt.pixelFormat))) {
                g_pass_splits.la_stop_clr++;
                break;
            }
            const uint32_t dsl = dt.textureType == MTLTextureType2DArray
                                     ? std::min<uint32_t>(ndb.base_slice, (uint32_t)dt.arrayLength - 1)
                                     : 0;
            nx_any_rt = true;
            if (key.depth) {
                if (key.depth != dt || key.depth_slice != dsl) {
                    g_pass_splits.la_stop_diff++;
                    break;
                }
            } else {
                if (cur_sc.x + cur_sc.width > dt.width || cur_sc.y + cur_sc.height > dt.height) {
                    g_pass_splits.la_stop_sc++;
                    break;
                }
                cand_depth = dt;
                cand_dslice = dsl;
                cand_daddr = ndb.z_read_address;
                cand_saddr = ndb.stencil_read_address;
                cand_ssize = ndb.StencilBytes();
                cand_dsize = ndb.slice_bytes ? (uint64_t)ndb.slice_bytes * std::max(1u, ndb.num_slices)
                                             : (uint64_t)ndb.pitch * ndb.height * 4;
                cand.depth = dt;
                cand.depth_slice = dsl;
                cand.depth_addr = cand_daddr;
                cand.depth_size = cand_dsize;
                cand.stencil_addr = cand_saddr;
                cand.stencil_size = cand_ssize;
            }
        }
        if (!nx_any_rt) {
            g_pass_splits.la_stop_nondraw++;
            break;
        }

        {
            StageImagesScope nx_images(&nx->vs_img, &nx->ps_img, nullptr);
            if (HasPassAttachmentHazard(key, nx->vs, nx->vs_flat, nx->ps, nx->ps_flat)) {
                g_pass_splits.la_stop_haz++;
                break;
            }
        }

        const bool has_new = cand_depth != nil || cand.color[0] || cand.color[1] || cand.color[2] || cand.color[3] ||
                             cand.color[4] || cand.color[5] || cand.color[6] || cand.color[7];
        if (has_new) {
            bool conflict = false;
            for (size_t j = encq::t_batch_idx; j <= i; ++j) {
                const DrawRec* dj = (j == encq::t_batch_idx) ? &cur : (*encq::t_batch)[j].draw;
                if (!dj) continue;
                StageImagesScope dj_images(&dj->vs_img, &dj->ps_img, nullptr);
                if (HasPassAttachmentHazard(cand, dj->vs, dj->vs_flat, dj->ps, dj->ps_flat)) {
                    conflict = true;
                    break;
                }
            }
            if (conflict) {
                g_pass_splits.la_stop_haz++;
                break;
            }
            for (int c = 0; c < 8; ++c) {
                if (!cand_color[c]) continue;
                key.color[c] = cand_color[c];
                key.color_slice[c] = cand_cslice[c];
                key.color_addr[c] = cand_caddr[c];
                key.color_size[c] = cand_csize[c];
                hold[c] = cand_color[c];
                color_fmt[c] = (uint32_t)cand_color[c].pixelFormat;
                g_pass_splits.la_added++;
            }
            if (cand_depth) {
                key.depth = cand_depth;
                key.depth_slice = cand_dslice;
                key.depth_addr = cand_daddr;
                key.depth_size = cand_dsize;
                key.stencil_addr = cand_saddr;
                key.stencil_size = cand_ssize;
                hold[8] = cand_depth;
                depth_fmt = (uint32_t)cand_depth.pixelFormat;
                g_pass_splits.la_added++;
            }
        }
    }
}

void DrawEncode(DrawRec& r) {
    const AliasJob alias_job;
    const TableReadEncoded table_read(r.table_snap);
    CommitAtJobStart();
    if (S.hung) return;
    cap::EncodeScope cap_scope;
    DrainAsyncPsos();
    if (r.stage_mode != 0) {
        if (r.stage_mode == 1) {
            EncodeTessDraw(r);
        } else if (r.stage_mode == 2) {
            FlushPendingTess();
            FlushDeferredHleCopies();
            EncodeGsDraw(r);
        }
        return;
    }
    FlushPendingTess();
    const DrawArgs& args = r.args;
    RenderState& rs = r.rs;
    const RegSnap& regs = r.regs;
    const bool trace = r.trace;
    Shader* const vs = r.vs;
    Shader* const ps = r.ps;
    const uint64_t vs_addr = r.vs_addr, ps_addr = r.ps_addr;
    const uint32_t* const vs_ud = r.vs_ud;
    const uint32_t* const ps_ud = r.ps_ud;
    const bool indirect = args.indirect_addr != 0;
    char desc[512];
    StageImagesScope images(&r.vs_img, &r.ps_img, nullptr);
    FlushDeferredHleCopies();
    const FlatStage table_stages[2] = {{vs, vs_ud, &r.vs_rt, &r.vs_flat, &r.vs_img, &r.vs_reads},
                                      {ps, ps_ud, &r.ps_rt, &r.ps_flat, &r.ps_img, &r.ps_reads}};
    bool refreshed = false;
    if (!ResolveFlatHazards(table_stages, 2, r.table_snap, &refreshed)) {
        cap::SetSkipped(kCapFlatHazardSkip);
        NoteSkip(SkipReason::TableHazard);
        return;
    }
    if (r.check) CheckFill(*r.check, table_stages, 2, r.table_snap, refreshed, args.name, args.index_base, args.count);
    if (refreshed && !RefreshVertexInputs(r, vs, vs_ud)) return;
    {

        PassKey key;
        id<MTLTexture> hold[9] = {};
        uint32_t color_fmt[8] = {}, write_mask[8] = {};
        ClearReq clr;
        MetaTakeUndo meta_undo; // the fast clears taken below, given back if the pass does not begin
        DepthWriteScope depth_written;
        uint32_t rt_w = 16384, rt_h = 16384, samples = 0;
        bool any_rt = false;
        const uint32_t mrt_mask = ps ? ps->info.mrt_mask : 0;
        for (int i = 0; i < 8; ++i) {
            const ColorTarget& c = rs.color[i];
            if (!c.enabled || !(mrt_mask & (1u << i))) continue;
            if (!c.mtl_format) {
                RLog("rt-fmt", "%s: color target %d format %u/%u unsupported", args.name, i, c.raw_format, c.raw_number_type);
                continue;
            }
            if (c.fast_clear || c.compression) RegisterMeta(c.cmask_address);
        MarkCmaskDrawn(c);
            RegisterDcc(c);
            const bool pending_write = c.num_samples == 1 && S.detile_pso != nil &&
                                       BackendHas(kGnmCapCompute | kGnmCapCopies) &&
                                       OverlapsPendingWrite(c.address, std::max<uint64_t>(c.slice_bytes, 1));
            id<MTLTexture> grown_from = nil;
            id<MTLTexture> t = S.tex->GetColorTarget(c, true, c.mtl_write_mask != 0, pending_write, &grown_from);
            if (!t) continue;
            if (grown_from && BackendHas(kGnmCapCopies, "copy of a grown color array's slices")) {
                EndEncoders();
                EnsureCmd();
                S.be->BeginCopies();
                for (NSUInteger sl = 0; sl < grown_from.arrayLength && sl < t.arrayLength; ++sl)
                    S.be->CopyTextureRegion(grown_from, (uint32_t)sl, 0, MTLOriginMake(0, 0, 0),
                                            MTLSizeMake(t.width, t.height, 1), t, (uint32_t)sl, 0, MTLOriginMake(0, 0, 0));
                S.be->EndEncoder();
            }
            // Single-sample targets may join multisampled ones (EQAA, see EqaaTwin below).
            if (samples > 1 && t.sampleCount > 1 && t.sampleCount != samples) {
                RLog("rt-samples", "%s: mixed sample counts", args.name);
                continue;
            }
            samples = std::max(samples, (uint32_t)t.sampleCount);
            key.color[i] = t;
            key.color_slice[i] = t.textureType == MTLTextureType2DArray
                                     ? std::min<uint32_t>(c.base_slice, (uint32_t)t.arrayLength - 1)
                                     : 0;
            key.color_addr[i] = c.address;
            key.color_size[i] = c.slice_bytes ? (uint64_t)c.slice_bytes * std::max(1u, c.num_slices)
                                              : (uint64_t)c.pitch * c.height * 4;
            hold[i] = t;
            color_fmt[i] = (uint32_t)t.pixelFormat;
            write_mask[i] = c.mtl_write_mask;
            rt_w = std::min<uint32_t>(rt_w, (uint32_t)t.width);
            rt_h = std::min<uint32_t>(rt_h, (uint32_t)t.height);
            any_rt = true;
            if (t.width * t.height <= kSmallTargetTexels && t.textureType == MTLTextureType2D)
                S.small_targets[c.address] = {c, t, key.color_size[i], S.present_idx, false};
            uint64_t clear_seq = 0;
            const uint32_t cmask_slice = std::min<uint32_t>(c.base_slice, 63);
            if (c.fast_clear && TakeMetaCleared(c.cmask_address, &clear_seq, cmask_slice, CmaskSliceBytesOf(c))) {
                meta_undo.Add(c.cmask_address, cmask_slice, clear_seq);
                if (ClearColorFor(t.pixelFormat, c.clear_word0, c.clear_word1, &clr.color_value[i])) {
                    clr.color[i] = true;
                    NoteClearedColor(c, t, clear_seq);
                }
            }
        }
        uint32_t depth_fmt = 0;
        const DepthTarget& db = rs.depth;
        const bool want_depth = rs.ds.depth_test || rs.ds.stencil_test;
        if (trace)
            fprintf(stderr, "[gnm-trace]    AA config 0x%08x locs %08x %08x %08x %08x %08x %08x %08x %08x mask %08x %08x\n",
                    regs[0xA2F8], regs[0xA2FE], regs[0xA2FF], regs[0xA302], regs[0xA303], regs[0xA306], regs[0xA307],
                    regs[0xA30A], regs[0xA30B], regs[0xA30E], regs[0xA30F]);
        if (trace && ((regs[0xA000] & 0xC) || regs[0xA012] != regs[0xA014]))
            fprintf(stderr, "[gnm-trace]    DB copy: render_control 0x%08x z_info 0x%08x z_read 0x%llx z_write 0x%llx eqaa 0x%08x\n",
                    regs[0xA000], regs[0xA010], (unsigned long long)regs[0xA012] << 8,
                    (unsigned long long)regs[0xA014] << 8, regs[0xA201]);
        if (want_depth && db.bound && db.mtl_format) {
            if (db.htile_enable) RegisterMeta(db.htile_address);
            id<MTLTexture> grown_from = nil;
            // a pass that only tests depth/stencil reads the surface: not a write (LastWrittenLocked)
            const auto stencil_writes = [](const StencilFace& f) {
                return f.write_mask != 0 && (f.fail != MTLStencilOperationKeep || f.depth_fail != MTLStencilOperationKeep ||
                                             f.pass != MTLStencilOperationKeep);
            };
            const bool ds_written = rs.ds.depth_write || db.depth_clear_enable || db.stencil_clear_enable ||
                                    (rs.ds.stencil_test && (stencil_writes(rs.ds.front) || stencil_writes(rs.ds.back)));
            id<MTLTexture> t = S.tex->GetDepthTarget(db, &grown_from, ds_written);
            if (t && grown_from && BackendHas(kGnmCapCopies, "copy of a grown depth array's slices")) {
                // The array grew (a view selected a later slice): keep the slices written so far.
                EndEncoders();
                EnsureCmd();
                S.be->BeginCopies();
                for (NSUInteger sl = 0; sl < grown_from.arrayLength && sl < t.arrayLength; ++sl)
                    S.be->CopyTextureRegion(grown_from, (uint32_t)sl, 0, MTLOriginMake(0, 0, 0),
                                            MTLSizeMake(t.width, t.height, 1), t, (uint32_t)sl, 0, MTLOriginMake(0, 0, 0));
                S.be->EndEncoder();
            }
            if (trace)
                fprintf(stderr, "[gnm-trace]    depth target z=0x%llx s=0x%llx %ux%u zfmt %u sfmt %u samples %u htile %d (0x%llx) "
                                "func %u test %d write %d clear %d -> %s\n",
                        (unsigned long long)db.z_read_address, (unsigned long long)db.stencil_read_address, db.pitch,
                        db.height, (uint32_t)db.z_format, (uint32_t)db.stencil_format, db.num_samples, db.htile_enable,
                        (unsigned long long)db.htile_address, (regs[0xA200] >> 4) & 7, (regs[0xA200] >> 1) & 1,
                        (regs[0xA200] >> 2) & 1, db.depth_clear_enable, t ? "ok" : "nil");
            if (trace)
                fprintf(stderr, "[gnm-trace]    stencil enable %u depth_control 0x%08x stencil_control 0x%08x refmask 0x%08x 0x%08x clear %d\n",
                        regs[0xA200] & 1, regs[0xA200], regs[0xA10B], regs[0xA10C], regs[0xA10D], db.stencil_clear_enable);
            if (t && (samples <= 1 || t.sampleCount == samples)) {
                SyncDepthSibling(db, t);
                samples = std::max(samples, (uint32_t)t.sampleCount);
                key.depth = t;
                key.depth_slice = t.textureType == MTLTextureType2DArray
                                      ? std::min<uint32_t>(db.base_slice, (uint32_t)t.arrayLength - 1)
                                      : 0;
                key.depth_addr = db.z_read_address;
                key.depth_size = db.slice_bytes ? (uint64_t)db.slice_bytes * std::max(1u, db.num_slices)
                                                : (uint64_t)db.pitch * db.height * 4;
                key.stencil_addr = db.stencil_read_address;
                key.stencil_size = db.StencilBytes();
                hold[8] = t;
                depth_fmt = (uint32_t)t.pixelFormat;
                rt_w = std::min<uint32_t>(rt_w, (uint32_t)t.width);
                rt_h = std::min<uint32_t>(rt_h, (uint32_t)t.height);
                any_rt = true;
                if (db.stencil_read_address) S.stencil_to_z[db.stencil_read_address] = db.z_read_address;
                const uint32_t dc = regs[0xA200];
                const bool depth_enable = (dc >> 1) & 1, depth_write = (dc >> 2) & 1;
                if (depth_write || rs.ds.stencil_test || db.depth_clear_enable || db.stencil_clear_enable)
                    S.depth_last_write[(__bridge void*)t] = ++S.depth_write_clock; // SyncDepthSibling
                uint64_t htile_seq = 0;
                const uint32_t htile_slice = std::min<uint32_t>(db.base_slice, 63);
                const bool htile_clear =
                    db.htile_enable && TakeMetaCleared(db.htile_address, &htile_seq, htile_slice, HtileSliceBytesOf(db));
                if (htile_clear) meta_undo.Add(db.htile_address, htile_slice, htile_seq);
                if ((db.depth_clear_enable && depth_enable && depth_write) || htile_clear) {
                    clr.depth = true;
                    clr.depth_value = db.depth_clear;
                    // a clear writes every depth byte of the bound slice (the stencil plane is its
                    // own surface on the PS4); only that slice is credited
                    const uint64_t za = db.z_read_address ? db.z_read_address : db.stencil_read_address;
                    // the register clear belongs to this draw; an HTILE clear to its fill
                    const uint64_t seq = (db.depth_clear_enable && depth_enable && depth_write) ? S.committed_seq + 1
                                                                                                 : htile_seq;
                    if (db.z_read_address && db.slice_bytes && seq)
                        S.tex->NoteExactWrite(za, t, za + (uint64_t)db.base_slice * db.slice_bytes,
                                              za + (uint64_t)(db.base_slice + 1) * db.slice_bytes, seq);
                }
                if (ps4gnm::DepthValuesChange(rs.ds.depth_test, rs.ds.depth_write, clr.depth)) depth_written.Writes(t);
                if (db.stencil_clear_enable && HasStencil(t.pixelFormat)) {
                    clr.stencil = true;
                    clr.stencil_value = db.stencil_clear;
                }
            }
        }
        if (!samples) samples = 1;
        const uint32_t aa_samples = AaSamples(regs); // PA_SC_AA_CONFIG.MSAA_NUM_SAMPLES
        static const bool eqaa_twins = getenv("PS4_GNM_EQAA_VIEWPORT") == nullptr;
        if (eqaa_twins && aa_samples > 1 && aa_samples <= 4 && samples == 1 && key.depth && !rs.ds.stencil_test &&
            S.dev.programmableSamplePositionsSupported) {
            // EQAA: draw into multisampled stand-ins (see EqaaTwin)
            bool ok = true;
            id<MTLTexture> tw[9] = {};
            for (int i = 0; i < 9 && ok; ++i) {
                id<MTLTexture> t = i < 8 ? key.color[i] : key.depth;
                if (!t) continue;
                if (t.textureType != MTLTextureType2D) ok = false;
                else if (!(tw[i] = EqaaTwin(t, aa_samples))) ok = false;
            }
            if (ok) {
                for (int i = 0; i < 8; ++i)
                    if (tw[i]) key.color[i] = hold[i] = tw[i];
                key.depth = hold[8] = tw[8];
                samples = aa_samples;
            }
        }
        // EQAA: a target with one color fragment in a multisampled pass keeps sample 0's color, so it
        // is drawn as a stand-in with the samples of the pass.
        for (int i = 0; i < 8 && samples > 1; ++i) {
            id<MTLTexture> t = key.color[i];
            if (!t || t.sampleCount == samples || S.eqaa_orig.count((__bridge void*)t)) continue;
            id<MTLTexture> tw = t.textureType == MTLTextureType2D ? EqaaTwin(t, samples) : nil;
            if (!tw) RLog("rt-samples", "%s: mixed sample counts", args.name);
            key.color[i] = hold[i] = tw;
            if (!tw) {
                color_fmt[i] = 0;
                clr.color[i] = false;
            }
        }
        // MSAA passes use the game's sample locations (PA_SC_AA_SAMPLE_LOCS)
        SetSampleLocs(key, regs, samples, aa_samples);
        if (!any_rt) {
            if (!ps) {
                // Vertex-only pass with no attachments and no fragment shader: clamp to 16x16 so
                // Apple Silicon's TBDR tiler does not bin up to 262,144 tiles on dummy passes.
                rt_w = 16;
                rt_h = 16;
            } else {
                // UAV-only rendering: size the pass from the screen scissor
                rt_w = std::max(1u, std::min(16384u, rs.scissor.x + rs.scissor.width));
                rt_h = std::max(1u, std::min(16384u, rs.scissor.y + rs.scissor.height));
            }
        }
        key.samples = samples;
        key.width = any_rt ? 0 : rt_w;
        key.height = any_rt ? 0 : rt_h;

        // ---- viewport / scissor
        MTLViewport vp;
        MTLScissorRect sc;
        const uint32_t pw = any_rt ? rt_w : key.width, ph = any_rt ? rt_h : key.height;
        if (rs.num_viewports > 0) {
            const Viewport& v = rs.viewports[0];
            if (v.flip_y) RLog("flip-y", "%s: positive viewport yscale (y flip) not supported; drawn mirrored", args.name);
            vp = ToMTLViewport(v);
            vp.znear = std::min(1.0, std::max(0.0, vp.znear));
            vp.zfar = std::min(1.0, std::max(0.0, vp.zfar));
            sc = ToMTLScissor(rs.scissors[0], pw, ph);
        } else {
            vp = MTLViewport{0, 0, (double)pw, (double)ph, 0, 1};
            sc = ToMTLScissor(rs.scissor, pw, ph);
        }
        // EQAA (multisampled rasterization, single-sample targets): coverage and depth are
        // evaluated at the location of sample 0, so rasterize the single-sample pass there
        // (Metal has no custom sample positions for single-sample passes).
        if (aa_samples > 1 && samples == 1) {
            const uint32_t b = regs[0xA2FE] & 0xFF;
            const int sx = (int)((b & 0xF) ^ 8) - 8, sy = (int)(((b >> 4) & 0xF) ^ 8) - 8;
            vp.originX -= sx / 16.0;
            vp.originY -= sy / 16.0;
        }
        if (sc.width == 0 || sc.height == 0) {
            RLog("scissor-empty", "%s: empty scissor (%u,%u %ux%u) on %ux%u target; skipped", args.name,
                 rs.scissor.x, rs.scissor.y, rs.scissor.width, rs.scissor.height, pw, ph);
            NoteSkip(SkipReason::ScissorEmpty);
            return;
        }

        bool allow_depth_omit = false;
        if (any_rt && S.be->OpenEncoder() == GnmEncoder::Render) {
            uint32_t pass_w = UINT32_MAX, pass_h = UINT32_MAX;
            bool pass_has_rt = false;
            for (int i = 0; i < 8; ++i) {
                if (S.pass.color[i]) {
                    pass_w = std::min<uint32_t>(pass_w, (uint32_t)S.pass.color[i].width);
                    pass_h = std::min<uint32_t>(pass_h, (uint32_t)S.pass.color[i].height);
                    pass_has_rt = true;
                }
            }
            if (S.pass.depth) {
                pass_w = std::min<uint32_t>(pass_w, (uint32_t)S.pass.depth.width);
                pass_h = std::min<uint32_t>(pass_h, (uint32_t)S.pass.depth.height);
                pass_has_rt = true;
            }
            allow_depth_omit = !pass_has_rt || (sc.x + sc.width <= pass_w && sc.y + sc.height <= pass_h);
        }
        const uint32_t draw_writes = DrawWrites(key, write_mask, rs);
        const bool can_subsume_open =
            allow_depth_omit && S.be->OpenEncoder() == GnmEncoder::Render && S.pass.CanSubsume(key, true) &&
            !clr.any() && !HasDeferredHleCopies() &&
            !OpenPassSplits(OpenPassHits(vs, r.vs_flat, ps, r.ps_flat), draw_writes);
        if (can_subsume_open) {
            for (int i = 0; i < 8; ++i) {
                if (!color_fmt[i] && S.pass.color[i]) color_fmt[i] = (uint32_t)S.pass.color[i].pixelFormat;
            }
            if (!depth_fmt && S.pass.depth) depth_fmt = (uint32_t)S.pass.depth.pixelFormat;
        } else if (any_rt && samples == 1 && !key.sample_locs) {
            ApplyPassLookahead(r, key, hold, color_fmt, depth_fmt, sc);
        }

        // ---- vertex inputs (shadPS4 GraphicsPipeline::GetVertexInputs / BindVertexBuffers)
        // reused from draw to draw (only the encoder runs DrawEncode)
        static std::vector<VertexAttr>& vattrs = *new std::vector<VertexAttr>;
        static std::vector<uint32_t>& vlocs = *new std::vector<uint32_t>;
        static std::vector<std::pair<id<MTLBuffer>, uint64_t>>& vbufs = *new std::vector<std::pair<id<MTLBuffer>, uint64_t>>;
        vattrs.clear();
        vlocs.clear();
        vbufs.clear();
        const uint32_t vb_first = vs->info.msl_first_free_buffer;
        for (uint32_t i = 0; i < vs->attrs.size(); ++i) {
            const gcn_vertex_attrib& a = vs->attrs[i];
            const BufferDesc& bd = r.vtx[i].bd; // read and checked by Draw
            const VertexFormatInfo& vf = r.vtx[i].vf;
            const uint32_t slot = vb_first + i;
            VertexAttr va{};
            va.format = vf.mtl_vertex_format;
            va.offset = 0;
            va.buffer = slot;
            uint32_t stride = bd.stride;
            id<MTLBuffer> mb = S.dummy;
            uint64_t off = 0;
            if (bd.address && bd.size) {
                if (!GuestBuffer(bd.address & ~3ull, bd.size + 4, GuestAccess::Read, &mb, &off)) {
                    mb = S.dummy;
                    off = 0;
                }
            }
            if (a.step_rate == 0) {
                va.step_fn = stride ? MTLVertexStepFunctionPerVertex : MTLVertexStepFunctionConstant;
                va.step_rate = stride ? 1 : 0;
            } else {
                va.step_fn = MTLVertexStepFunctionPerInstance;
                va.step_rate = std::max(1u, a.divisor);
            }
            if (stride == 0) va.step_fn = MTLVertexStepFunctionConstant, va.step_rate = 0;
            va.stride = stride;
            vattrs.push_back(va);
            vlocs.push_back(a.location);
            vbufs.push_back({mb, off});
            if (trace && getenv("PS4_GNM_TRACE_BUFS")) {
                const uint32_t* vw = (bd.address && bd.address + 16 <= S.ctx->mem_size)
                                         ? (const uint32_t*)(S.ctx->mem_base + (bd.address & ~3ull))
                                         : nullptr;
                fprintf(stderr, "[gnm-trace]    vtx[%u] loc=%u addr=0x%llx size=%u stride=%u fmt=%u/%u slot=%u off=0x%llx%s",
                        i, a.location, (unsigned long long)bd.address, bd.size, stride, bd.raw_dfmt, bd.raw_nfmt,
                        slot, (unsigned long long)off, mb == S.dummy ? " DUMMY" : "");
                if (vw) fprintf(stderr, " d0=[%08x %08x %08x %08x]", vw[0], vw[1], vw[2], vw[3]);
                fprintf(stderr, "\n");
            }
        }

        // ---- pipeline
        const bool a2c = (regs[0xA2DC] & 1) != 0; // DB_ALPHA_TO_MASK
        // RectList (ps4_gnm_rectlist.h): the VS's capture variant with the draw's vertex inputs
        // and no rasterization, then the expansion VS with the PS and the draw's state. The same
        // for triangles whose PS reads parameters per vertex (r.tri, Draw).
        const Shader::RectList* rect =
            r.tri ? r.tri
                  : rs.raster.prim == PrimitiveType::RectList && !(indirect && args.indexed) ? vs->rect : nullptr;
        id<MTLRenderPipelineState> rect_capture = nil;
        if (rect) {
            RenderState crs = rs;
            crs.raster.rasterizer_discard = true;
            rect_capture = GetGfxPipeline(rect->capture, nullptr, crs, color_fmt, write_mask, depth_fmt, samples,
                                          vattrs, vlocs, false);
            if (!rect_capture) {
                if (PipelineCompiling()) {
                    NoteDrawPendingCompile();
                    g_hitch.pending_draws++;
                } else {
                    NoteSkip(SkipReason::PipelineFailed);
                }
                return;
            }
        }
        static const std::vector<VertexAttr>& no_attrs = *new std::vector<VertexAttr>;
        static const std::vector<uint32_t>& no_locs = *new std::vector<uint32_t>;
        id<MTLRenderPipelineState> pso =
            GetGfxPipeline(rect ? rect->expand : vs, ps, rs, color_fmt, write_mask, depth_fmt, samples,
                           rect ? no_attrs : vattrs, rect ? no_locs : vlocs, a2c);
        if (!pso) {
            if (PipelineCompiling()) {
                NoteDrawPendingCompile();
                g_hitch.pending_draws++;
            } else {
                NoteSkip(SkipReason::PipelineFailed); // its build failed (logged)
            }
            return;
        }

        // ---- vertex / instance offsets
        uint32_t vertex_offset, instance_offset;
        DrawOffsets(r, &vertex_offset, &instance_offset);

        // ---- hazards
        // Before anything of the draw takes arena memory: what may commit here (a drain, a capture)
        // gives that memory to the committed command buffer, and it is recycled under the draw. An
        // indirect draw would then run with arbitrary counts and hang the GPU.
        std::vector<uint32_t>& vs_flat = r.vs_flat;
        std::vector<uint32_t>& ps_flat = r.ps_flat;
        for (int i = 0; i < 8; ++i)
            if (key.color[i]) {
                const bool written_by_r =
                    rs.color[i].enabled && (mrt_mask & (1u << i)) && rs.color[i].mtl_format &&
                    key.color_addr[i] == rs.color[i].address;
                RefreshGuestNewer(key.color_addr[i], key.color[i], written_by_r);
            }
        if (cap::g_pass) cap::NoteTargets(key, rs, clr.depth, clr.stencil);
        // the textures the draw samples. PS4_GNM_MTL4_ONLY_CLEARS skips them: the draw is skipped, and
        // the depth companions are renderer textures the Metal 4 backend does not keep resident yet.
        // Their shared bookkeeping (GmApplyInvalidations, RefreshGuestNewer of sampled surfaces) is
        // not lost: the next site that calls it does it (e.g. the render-target refresh above).
        if (!g_only_clears) {
            const uint64_t upgrades = S.tex->GetUsageStats().upgrades;
            ResolveTextureHazards(vs, vs_flat);
            if (ps) ResolveTextureHazards(ps, ps_flat);
            // a target of this very draw was made again (it is sampled in another format, or stored to)
            for (int i = 0; i < 8 && S.tex->GetUsageStats().upgrades != upgrades; ++i) {
                if (!key.color[i] || !rs.color[i].bound || rs.color[i].address != key.color_addr[i]) continue;
                id<MTLTexture> grown = nil, t = S.tex->GetColorTarget(rs.color[i], true, false, false, &grown);
                if (t && !grown && t != key.color[i] && t.pixelFormat == key.color[i].pixelFormat) key.color[i] = hold[i] = t;
            }
            PrepareDepthCompanions(vs, vs_flat);
            if (ps) PrepareDepthCompanions(ps, ps_flat);
        }
        if (!indirect && args.indexed &&
            (rect || rs.raster.needs_emulation ||
             ((args.index_base + (uint64_t)args.index_offset * (args.index_type == 1 ? 4 : 2)) & 3)))
            SettleCpuIndices(args);
        const uint64_t arena_taken = S.arena.taken; // of the argument, index and capture memory below
        // ---- index data / primitive emulation
        MTLPrimitiveType prim = (MTLPrimitiveType)rs.raster.mtl_primitive;
        id<MTLBuffer> ib = nil;
        uint64_t ib_off = 0;
        uint64_t ib_len = 0; // index bytes readable at ib_off
        uint32_t draw_count = args.count;
        MTLIndexType itype = args.index_type == 1 ? MTLIndexTypeUInt32 : MTLIndexTypeUInt16;
        bool indexed = args.indexed;
        id<MTLBuffer> arg_buf = nil;
        uint64_t arg_off = 0;
        ps4gnm_rect::Buffers rect_bufs{};
        if (indirect && rect) {
            if (!(rect->triangles ? EncodeTriangleIndirect(r, TriAssembly(rs.raster.prim), vertex_offset, instance_offset,
                                                           &rect_bufs)
                                  : EncodeRectListIndirect(args, *rect, vertex_offset, instance_offset, &rect_bufs))) {
                NoteSkip(SkipReason::IndirectArgs);
                return;
            }
        } else if (indirect && rs.raster.prim == PrimitiveType::QuadList) {
            if (!EncodeQuadListIndirect(args, vertex_offset, instance_offset, &ib, &ib_off, &ib_len, &arg_buf, &arg_off)) {
                NoteSkip(SkipReason::IndirectArgs);
                return;
            }
            itype = MTLIndexTypeUInt32;
            indexed = true;
            prim = MTLPrimitiveTypeTriangle;
        } else if (indirect) {
            const uint64_t isz = args.index_type == 1 ? 4 : 2;
            if (rs.raster.needs_emulation ||
                !GuestBuffer(args.indirect_addr, indexed ? 20 : 16, GuestAccess::Read, &arg_buf, &arg_off) || (arg_off & 3))
                { NoteSkip(SkipReason::IndirectArgs); return; }
            if (indexed &&
                (!args.index_base || !GuestBuffer(args.index_base, (uint64_t)args.max_index * isz, GuestAccess::Read, &ib, &ib_off) ||
                 (ib_off & 3)))
                { NoteSkip(SkipReason::IndirectArgs); return; }
            if (indexed) ib_len = (uint64_t)args.max_index * isz;
            if (args.base_vertex_ud < 0 || args.start_instance_ud < 0)
                IndirectRecordOffsets(args, vertex_offset, instance_offset, &arg_buf, &arg_off);
        } else if (rs.raster.needs_emulation && !rect) {
            size_t aoff = 0;
            bool ok = false;
            MTLPrimitiveType emu_prim = MTLPrimitiveTypeTriangle;
            if (rs.raster.prim == PrimitiveType::QuadList) {
                ok = BuildQuadListIndices(args, args.count, &ib, &aoff, &draw_count);
            } else if (rs.raster.prim == PrimitiveType::QuadStrip) {
                ok = BuildQuadStripIndices(args, args.count, &ib, &aoff, &draw_count);
            } else if (rs.raster.prim == PrimitiveType::TriangleFan ||
                       rs.raster.prim == PrimitiveType::Polygon) {
                ok = BuildTriangleFanIndices(args, args.count, &ib, &aoff, &draw_count);
            } else if (rs.raster.prim == PrimitiveType::LineLoop) {
                ok = BuildLineLoopIndices(args, args.count, &ib, &aoff, &draw_count);
                emu_prim = MTLPrimitiveTypeLine;
            } else {
                RLog("prim", "%s: primitive type %s not supported yet; skipped (VS 0x%llx PS 0x%llx n=%u)", args.name,
                     NameOf(rs.raster.prim), (unsigned long long)vs_addr, (unsigned long long)ps_addr, args.count);
                NoteSkip(SkipReason::Primitive);
                return;
            }
            if (!ok) {
                NoteSkip(SkipReason::QuadIndices);
                return;
            }
            ib_off = aoff;
            ib_len = (uint64_t)draw_count * 4;
            itype = MTLIndexTypeUInt32;
            indexed = true;
            prim = emu_prim;
        } else if (indexed) {
            const uint64_t isz = args.index_type == 1 ? 4 : 2;
            const uint64_t addr = args.index_base + (uint64_t)args.index_offset * isz;
            const uint64_t bytes = (uint64_t)args.count * isz;
            if (!args.index_base || !GuestBuffer(addr, bytes, GuestAccess::Read, &ib, &ib_off)) {
                RLog("ib", "%s: index buffer 0x%llx unavailable", args.name, (unsigned long long)addr);
                NoteSkip(SkipReason::IndexBuffer);
                return;
            }
            if (ib_off & 3) { // Metal wants 4 byte aligned index buffer offsets
                void* ptr;
                size_t aoff;
                if (!S.arena.Alloc(S.dev, bytes, 16, &ib, &aoff, &ptr)) {
                    NoteSkip(SkipReason::Arena);
                    return;
                }
                memcpy(ptr, S.ctx->mem_base + addr, bytes);
                ib_off = aoff;
            }
            ib_len = bytes;
        }
        const uint32_t inst = std::max(1u, args.num_instances);
        uint32_t rect_vertices = 0; // the vertices of the complete rectangles
        uint32_t tri_first = 0, tri_slots = 0; // triangles: the captured vertex range's start, the expansion's vertices
        if (rect && rect->triangles && !indirect) { // indirect: EncodeTriangleIndirect
            const uint8_t* src = nullptr;
            if (indexed) {
                const uint64_t isz = args.index_type == 1 ? 4 : 2;
                src = S.ctx->mem_base + args.index_base + (uint64_t)args.index_offset * isz; // checked above
            }
            const ps4gnm_rect::Assembly how = TriAssembly(rs.raster.prim);
            const uint64_t max_slots = ps4gnm_rect::MaxTriangleSlots(args.count, how);
            void* sp;
            void* pp;
            void* vp_;
            size_t soff, poff, voff;
            if (!S.arena.Alloc(S.dev, (size_t)max_slots * 4 + 4, 16, &rect_bufs.slots, &soff, &sp) ||
                !S.arena.Alloc(S.dev, 8, 16, &rect_bufs.params, &poff, &pp)) {
                NoteSkip(SkipReason::Arena);
                return;
            }
            uint32_t range = 0;
            bool prepared = false;
            if (TriPrepPool::Ticket* t = r.prep) { // PS4_GNM_PAR: a worker has them, or is at it
                r.prep = nullptr;
                TriPrepPool* pool = ParPool();
                if (pool->Take(t)) {
                    const TriSlotJob& j = t->job;
                    if (j.src == (const void*)src && j.i32 == (args.index_type == 1) && j.count == args.count &&
                        j.how == how && j.n <= max_slots) {
                        memcpy(sp, j.slots.data(), (size_t)j.n * 4);
                        tri_slots = j.n;
                        tri_first = j.first;
                        range = j.range;
                        prepared = true;
                        g_par_stats.used.fetch_add(1, std::memory_order_relaxed);
                        static uint32_t check_n = 0; // encoder state
                        const uint32_t check_every = g_par_check.load(std::memory_order_relaxed);
                        if (check_every && ++check_n % check_every == 0) {
                            g_par_stats.checked.fetch_add(1, std::memory_order_relaxed);
                            static std::vector<uint32_t> own; // encoder state
                            own.resize((size_t)max_slots + 1);
                            uint32_t f = 0, rg = 0;
                            const uint32_t n = ps4gnm_rect::BuildTriangleSlots(src, args.index_type == 1, args.count, how,
                                                                               own.data(), &f, &rg);
                            if (n != j.n || f != j.first || rg != j.range || memcmp(own.data(), j.slots.data(), (size_t)n * 4))
                                g_par_stats.differ.fetch_add(1, std::memory_order_relaxed);
                        }
                    } else {
                        g_par_stats.input_miss.fetch_add(1, std::memory_order_relaxed);
                    }
                    pool->Release(t);
                }
            }
            if (!prepared)
                tri_slots = ps4gnm_rect::BuildTriangleSlots(src, args.index_type == 1, args.count, how, (uint32_t*)sp,
                                                            &tri_first, &range);
            if (!tri_slots) return; // no complete triangle: nothing to draw
            ((uint32_t*)pp)[0] = range; // captured vertices per instance
            ((uint32_t*)pp)[1] = 0;     // the expansion reads the slots
            const uint64_t bytes = (uint64_t)range * inst * rect->vertex_stride;
            if (bytes > kRectCaptureBytes) {
                RLog("pv-size", "%s: %u vertices x %u instances need %llu bytes of capture; skipped (VS 0x%llx, indices 0x%llx + "
                     "%u, %u of type %u)", args.name, range, inst, (unsigned long long)bytes, (unsigned long long)vs->code_addr,
                     (unsigned long long)args.index_base, args.index_offset, args.count, args.index_type);
                NoteSkip(SkipReason::RectSize);
                return;
            }
            if (!S.arena.Alloc(S.dev, (size_t)bytes, 16, &rect_bufs.vertices, &voff, &vp_)) {
                RLog("pv-arena", "%s: no arena memory for the %llu bytes of a triangle capture; skipped", args.name,
                     (unsigned long long)bytes);
                NoteSkip(SkipReason::Arena);
                return;
            }
            rect_bufs.slots_off = soff;
            rect_bufs.params_off = poff;
            rect_bufs.vertices_off = voff;
            rect_bufs.capture_slot = rect->capture_slot;
            rect_bufs.params_slot = rect->params_slot;
            rect_vertices = range;
        } else if (rect && !indirect) {
            // capture index of every vertex, and room for every captured vertex
            // The VGT assembles a rectangle from every 3 vertices and drops an incomplete last one
            // (Driveclub draws its fullscreen rectangle with 4).
            rect_vertices = args.count - args.count % 3;
            const uint32_t n = rect_vertices;
            if (!n) {
                RLog("rect-count", "%s: RectList with %u vertices (no complete rectangle); skipped", args.name,
                     args.count);
                NoteSkip(SkipReason::RectCount);
                return;
            }
            const uint8_t* src = nullptr;
            if (indexed) {
                const uint64_t isz = args.index_type == 1 ? 4 : 2;
                src = S.ctx->mem_base + args.index_base + (uint64_t)args.index_offset * isz; // checked above
            }
            void* sp;
            void* pp;
            void* vp_;
            size_t soff, poff, voff;
            if (!S.arena.Alloc(S.dev, (size_t)n * 4, 16, &rect_bufs.slots, &soff, &sp) ||
                !S.arena.Alloc(S.dev, 8, 16, &rect_bufs.params, &poff, &pp)) {
                NoteSkip(SkipReason::Arena);
                return;
            }
            const uint32_t per_instance = ps4gnm_rect::BuildSlots(src, args.index_type == 1, n, (uint32_t*)sp);
            ((uint32_t*)pp)[0] = per_instance;
            ((uint32_t*)pp)[1] = 0; // the expansion reads the slots
            const uint64_t bytes = (uint64_t)per_instance * inst * rect->vertex_stride;
            if (bytes > kRectCaptureBytes) {
                RLog("rect-size", "%s: RectList of %u vertices x %u instances needs %llu bytes; skipped", args.name, n,
                     inst, (unsigned long long)bytes);
                NoteSkip(SkipReason::RectSize);
                return;
            }
            if (!S.arena.Alloc(S.dev, (size_t)bytes, 16, &rect_bufs.vertices, &voff, &vp_)) {
                RLog("rect-arena", "%s: no arena memory for the %llu bytes of a RectList capture; skipped", args.name,
                     (unsigned long long)bytes);
                NoteSkip(SkipReason::Arena);
                return;
            }
            rect_bufs.slots_off = soff;
            rect_bufs.params_off = poff;
            rect_bufs.vertices_off = voff;
            rect_bufs.capture_slot = rect->capture_slot;
            rect_bufs.params_slot = rect->params_slot;
        }

        uint32_t pass_hits = OpenPassHits(vs, vs_flat, ps, ps_flat);
        if (pass_hits) {
            const bool written = pass_hits & (S.pass_use.Written() | draw_writes | PassUse::kStored);
            (written ? g_hazards.written : pass_hits & PassUse::kDepth ? g_hazards.loaded_depth : g_hazards.loaded_color)++;
        }
        if (S.be->OpenEncoder() == GnmEncoder::Render) key.has_hazard = OpenPassSplits(pass_hits, draw_writes);
        const uint64_t open_serial = S.be->EncoderSerial();
        // a triangle-expanded draw may join those kept for later (g_later) instead of ending them; one
        // whose shaders write memory does not (their order matters)
        const uint32_t tri_batch = rect && rect->triangles && !indirect && !cap::g_pass && !g_only_clears && !trace &&
                                           !StageMayWrite(vs) && !StageMayWrite(ps)
                                       ? TriBatch()
                                       : 0;
        g_later_keep = tri_batch != 0;
        const bool began = BeginPass(key, clr, hold, true, allow_depth_omit);
        g_later_keep = false;
        if (!began) {
            NoteSkip(SkipReason::PassBegin);
            return;
        }
        if (StageMayWrite(ps)) S.be->NoteFragmentStores();
        if (StageMayWrite(vs)) S.be->NoteVertexStores();
        if (S.be->EncoderSerial() != open_serial) pass_hits = OpenPassHits(vs, vs_flat, ps, ps_flat); // of the new pass
        S.pass_use.Draw(pass_hits, draw_writes);
        S.be->NotePassWrites(draw_writes);
        meta_undo.Keep(); // the pass's load actions hold the clears now
        if (!g_only_clears && S.be->OpenEncoder() == GnmEncoder::Render) {
            bool fmt_changed = false;
            for (int i = 0; i < 8; ++i) {
                const uint32_t af = S.pass.color[i] ? (uint32_t)S.pass.color[i].pixelFormat : 0;
                if (af != color_fmt[i]) {
                    color_fmt[i] = af;
                    fmt_changed = true;
                }
            }
            const uint32_t adf = S.pass.depth ? (uint32_t)S.pass.depth.pixelFormat : 0;
            if (adf != depth_fmt) {
                depth_fmt = adf;
                fmt_changed = true;
            }
            if (fmt_changed) {
                if (rect) {
                    RenderState crs = rs;
                    crs.raster.rasterizer_discard = true;
                    rect_capture = GetGfxPipeline(rect->capture, nullptr, crs, color_fmt, write_mask, depth_fmt,
                                                  samples, vattrs, vlocs, false);
                    if (!rect_capture) {
                        if (PipelineCompiling()) {
                            NoteDrawPendingCompile();
                            g_hitch.pending_draws++;
                        } else {
                            NoteSkip(SkipReason::PipelineFailed);
                        }
                        return;
                    }
                }
                pso = GetGfxPipeline(rect ? rect->expand : vs, ps, rs, color_fmt, write_mask, depth_fmt, samples,
                                     rect ? no_attrs : vattrs, rect ? no_locs : vlocs, a2c);
                if (!pso) {
                    if (PipelineCompiling()) {
                        NoteDrawPendingCompile();
                        g_hitch.pending_draws++;
                    } else {
                        NoteSkip(SkipReason::PipelineFailed);
                    }
                    return;
                }
            }
        }
        if (g_only_clears) { // debug (Metal 4 without draws): the pass's clears happen, the draw does not
            S.n_clear_only++;
            return;
        }
        const uint64_t enc_serial = S.be->EncoderSerial();
        EncoderState* es = g_rstate.Tracks(enc_serial) ? &g_rstate : nullptr;
        LaterCmds* const later = tri_batch && es ? &g_later : nullptr;
        if (!later) {
            FlushLater();
        } else if (g_later.serial != enc_serial) { // the first one in this encoder
            g_later.Clear();
            g_later.serial = enc_serial;
        }
        if (!later && (!es || !es->Same(es->pso, (__bridge const void*)pso))) S.be->SetRenderPipeline(pso);
        const bool has_depth = depth_fmt != 0;
        const bool has_stencil = has_depth && HasStencil((MTLPixelFormat)depth_fmt);
        static const int dbg_nodepth = getenv("PS4_GNM_DBG_NODEPTH") ? atoi(getenv("PS4_GNM_DBG_NODEPTH")) : 0;
        id<MTLDepthStencilState> dss;
        if (dbg_nodepth) {
            DepthStencilState d0 = rs.ds;
            d0.depth_test = false;
            d0.depth_write = false;
            d0.stencil_test = false;
            dss = GetDepthStencil(d0, has_depth, has_stencil);
        } else {
            dss = GetDepthStencil(rs.ds, has_depth, has_stencil);
        }
        if (!es || !es->Same(es->dss, (__bridge const void*)dss)) {
            if (later) later->Add(LaterCmds::Op::DepthStencil, Stage::Vertex, 0, dss);
            else S.be->SetDepthStencil(dss);
        }
        {
            EncoderState::Fixed f;
            memset(&f, 0, sizeof(f)); // padding is compared
            f.vp = vp;
            f.sc = sc;
            f.stencil_ref[0] = rs.ds.front.reference;
            f.stencil_ref[1] = rs.ds.back.reference;
            f.cull = dbg_nodepth >= 2 ? (uint32_t)MTLCullModeNone : (uint32_t)rs.raster.cull_mode;
            f.winding = (uint32_t)rs.raster.winding;
            f.fill = (uint32_t)rs.raster.fill_mode;
            f.clip = rs.raster.depth_clip ? (uint32_t)MTLDepthClipModeClip : (uint32_t)MTLDepthClipModeClamp;
            if (rs.raster.depth_bias) {
                f.bias[0] = rs.raster.bias_constant;
                f.bias[1] = rs.raster.bias_slope;
                f.bias[2] = rs.raster.bias_clamp;
            }
            for (int i = 0; i < 4; ++i) f.blend[i] = rs.blend_constants[i];
            const bool known = es && es->fixed_gen == es->gen;
            const EncoderState::Fixed* o = known ? &es->fixed : nullptr;
            uint32_t changed = 0;
            if (has_stencil && (!o || !es->fixed_stencil || memcmp(o->stencil_ref, f.stencil_ref, sizeof(f.stencil_ref))))
                changed |= kGnmFixedStencilRef;
            if (!o || memcmp(&o->vp, &f.vp, sizeof(f.vp))) changed |= kGnmFixedViewport;
            if (!o || memcmp(&o->sc, &f.sc, sizeof(f.sc))) changed |= kGnmFixedScissor;
            if (!o || o->cull != f.cull) changed |= kGnmFixedCull;
            if (!o || o->winding != f.winding) changed |= kGnmFixedWinding;
            if (!o || o->fill != f.fill) changed |= kGnmFixedFill;
            if (!o || o->clip != f.clip) changed |= kGnmFixedClip;
            if (!o || memcmp(o->bias, f.bias, sizeof(f.bias))) changed |= kGnmFixedBias;
            if (!o || memcmp(o->blend, f.blend, sizeof(f.blend))) changed |= kGnmFixedBlend;
            if (changed && later) {
                later->Add(LaterCmds::Op::Fixed, Stage::Vertex, 0, nil, 0, (uint32_t)later->fixed.size());
                later->fixed.emplace_back(f, changed);
            } else if (changed) {
                S.be->SetFixed(f, changed); // sent in the order of the checks above
            }
            if (es) {
                if (!has_stencil && known && es->fixed_stencil) {
                    // keep the reference values last set on the encoder
                    f.stencil_ref[0] = es->fixed.stencil_ref[0];
                    f.stencil_ref[1] = es->fixed.stencil_ref[1];
                }
                es->fixed_stencil = has_stencil || (known && es->fixed_stencil);
                es->fixed = f;
                es->fixed_gen = es->gen;
            }
        }

        const gcn_push_data push = MakePushData(regs);
        BindCtx bc{&regs, 1};
        std::string why;
        Binder vb{.stage = Stage::Vertex, .serial = enc_serial};
        S.buffer_stores.clear();
        if (!BindStage(vs, vs_ud, vs_flat, vb, bc, push, &why)) {
            RLog("bind", "%s: VS bind failed: %s", args.name, why.c_str());
            NoteSkip(SkipReason::VsBind);
            return;
        }
        if (ps) {
            Binder fb{.stage = Stage::Fragment, .serial = enc_serial, .later = later};
            if (!BindStage(ps, ps_ud, ps_flat, fb, bc, push, &why)) {
                RLog("bind", "%s: PS bind failed: %s", args.name, why.c_str());
                NoteSkip(SkipReason::PsBind);
                return;
            }
        }
        // BindStage may have flushed (texture hazard) and closed the encoder
        if (S.be->OpenEncoder() != GnmEncoder::Render || S.be->EncoderSerial() != enc_serial) {
            RLog("reencode", "%s: encoder restarted after a hazard flush; skipped this draw", args.name);
            NoteSkip(SkipReason::Reencode);
            return;
        }
        // With recycled argument memory an indirect draw would run with arbitrary counts (a GPU hang).
        if (S.arena.taken != arena_taken) {
            RLog("arena-taken", "%s: a commit took the draw's upload memory; skipped this draw", args.name);
            NoteSkip(SkipReason::Reencode);
            return;
        }
        for (size_t i = 0; i < vbufs.size(); ++i) vb.Buffer(vbufs[i].first, vbufs[i].second, vattrs[i].buffer);

        OcclBeforeDraw(regs[0xA001]); // the draw's visibility mode (an open occlusion query counts it)
        GnmDraw d;
        d.prim = prim;
        d.index_type = itype;
        d.index_buffer = ib;
        d.index_offset = ib_off;
        d.index_length = ib_len;
        if (indirect && !rect) {
            d.kind = indexed ? GnmDrawKind::IndexedIndirect : GnmDrawKind::Indirect;
            d.indirect_buffer = arg_buf;
            d.indirect_offset = arg_off;
            S.be->Draw(d);
        } else if (rect) {
            ps4gnm_rect::Geometry g;
            g.count = rect_vertices;
            g.instances = inst;
            g.base_instance = instance_offset;
            g.vertex_start = vertex_offset;
            g.base_vertex = (int32_t)vertex_offset;
            g.index_buffer = indexed ? ib : nil;
            g.index_offset = ib_off;
            g.index_type = itype;
            g.index_length = ib_len;
            if (rect->triangles) { // the captured range, non-indexed (ps4_gnm_rectlist.h)
                g.vertex_start = vertex_offset + tri_first;
                g.index_buffer = nil;
                g.expand_count = tri_slots;
            }
            ps4gnm_rect::needless_barrier = false;
            if (later) { // the capture now, the expansion with those of the next draws (FlushLater)
                if (!es->Same(es->pso, (__bridge const void*)rect_capture)) S.be->SetRenderPipeline(rect_capture);
                ps4gnm_rect::EncodeCapture(*S.be, g, rect_bufs);
                es->buf[(int)Stage::Vertex][rect_bufs.capture_slot].gen = 0;
                es->buf[(int)Stage::Vertex][rect_bufs.params_slot].gen = 0;
                later->Add(LaterCmds::Op::Pipeline, Stage::Vertex, 0, pso);
                later->Add(LaterCmds::Op::Buffer, Stage::Vertex, 0, rect_bufs.vertices, rect_bufs.vertices_off);
                later->Add(LaterCmds::Op::Buffer, Stage::Vertex, 1, rect_bufs.slots, rect_bufs.slots_off);
                later->Add(LaterCmds::Op::Buffer, Stage::Vertex, 2, rect_bufs.params, rect_bufs.params_off);
                later->Add(LaterCmds::Op::Draw, Stage::Vertex, 0, nil, 0, (uint32_t)later->draws.size());
                later->draws.push_back(ps4gnm_rect::ExpandDraw(g));
                if (later->draws.size() >= tri_batch) FlushLater();
            } else {
                ps4gnm_rect::Encode(*S.be, rect_capture, pso, g, rect_bufs);
            }
            if (es && !later) { // Encode bound these vertex buffers itself; the pipeline it leaves is pso
                for (uint32_t k : {0u, 1u, 2u, rect_bufs.capture_slot, rect_bufs.params_slot})
                    es->buf[(int)Stage::Vertex][k].gen = 0;
            }
        } else if (indexed) {
            d.kind = GnmDrawKind::Indexed;
            d.count = draw_count;
            d.instances = inst;
            d.base_vertex = (int32_t)vertex_offset;
            d.base_instance = instance_offset;
            S.be->Draw(d);
        } else {
            d.vertex_start = vertex_offset;
            d.count = draw_count;
            d.instances = inst;
            d.base_instance = instance_offset;
            S.be->Draw(d);
        }
        S.pending = true;
        S.n_draws++;
        FlushBufferStores(); // the draw is encoded: its buffer stores happen
        if (cap::g_pass) cap::Encoded(args.indirect_addr);
        {
            WorkRec wr;
            wr.what = args.name;
            wr.a = vs_addr;
            wr.b = ps_addr;
            wr.n = args.count;
            wr.inst = inst;
            LogWork(wr);
        }
        if (trace)
            snprintf(desc, sizeof(desc),
                     "%s VS=0x%llx PS=0x%llx prim=%s n=%u inst=%u rt0=%s 0x%llx %ux%u depth=%s vp=(%.0f,%.0f %.0fx%.0f) sc=(%lu,%lu %lux%lu)%s%s",
                     args.name, (unsigned long long)vs_addr, (unsigned long long)ps_addr, NameOf(rs.raster.prim),
                     args.count, inst, key.color[0] ? "yes" : "no", (unsigned long long)rs.color[0].address,
                     key.color[0] ? (uint32_t)key.color[0].width : 0, key.color[0] ? (uint32_t)key.color[0].height : 0,
                     key.depth ? "yes" : "no", vp.originX, vp.originY, vp.width, vp.height,
                     (unsigned long)sc.x, (unsigned long)sc.y, (unsigned long)sc.width, (unsigned long)sc.height,
                     clr.any() ? " CLEAR" : "", rs.raster.clip_disabled ? " clipdis" : "");
        static const bool dump_draws = getenv("PS4_GNM_DUMP_DRAWS") != nullptr;
        static const uint64_t dump_rt = getenv("PS4_GNM_DUMP_DRAWS_RT") ? strtoull(getenv("PS4_GNM_DUMP_DRAWS_RT"), nullptr, 0) : 0;
        if (dump_draws && key.color[0] && (!dump_rt || dump_rt == rs.color[0].address)) {
            char what[64];
            snprintf(what, sizeof(what), "ps%llx_rt%llx", (unsigned long long)ps_addr, (unsigned long long)rs.color[0].address);
            DumpAfterWork(key.color[0], what);
        }
        if (trace) {
            fprintf(stderr, "[gnm-trace] %s\n", desc);
            if (indirect) {
                uint32_t a[5] = {};
                ReadGuest(S.ctx, args.indirect_addr, a, sizeof(a));
                fprintf(stderr, "[gnm-trace]    indirect 0x%llx at encode: count %u inst %u first %u base %u\n",
                        (unsigned long long)args.indirect_addr, a[0], a[1], a[2], a[3]);
                char what[64];
                snprintf(what, sizeof(what), "VS=0x%llx PS=0x%llx", (unsigned long long)vs_addr, (unsigned long long)ps_addr);
                s_traced_indirect.emplace_back(args.indirect_addr, what);
            }
            for (int i = 0; i < 8; ++i) {
                const ColorTarget& c = rs.color[i];
                if (!c.bound) continue;
                fprintf(stderr, "[gnm-trace]    MRT%d 0x%llx %ux%u s%u fmt %u/%u swap %u mask %x enabled %d ps_exports %d bound_tex %s blend %d\n",
                        i, (unsigned long long)c.address, c.pitch, c.height, c.num_samples, c.raw_format,
                        c.raw_number_type, c.comp_swap, c.target_mask, c.enabled, (mrt_mask >> i) & 1,
                        key.color[i] ? "yes" : "no", rs.blend[i].enable);
            }
        }
    }
    return;
}


// A dispatch prepared by the CP thread for the encoder thread.
struct DispatchRec {
    gcn_runtime_info rt{};
    uint64_t table_snap = 0; // TableReadBegin when the CP read guest memory for it
    RegSnap regs;
    uint64_t addr = 0;
    uint32_t ud[16] = {};
    Shader* cs = nullptr;
    uint32_t dim_x = 0, dim_y = 0, dim_z = 0;
    uint64_t indirect_addr = 0;
    const char* queue = "";
    int queue_kind = kQueueGfx; // the GNM queue: kQueueGfx, or kQueueCompute (a compute ring)
    int ring = -1;              // the compute ring (CP slot), -1: graphics
    std::vector<uint32_t> flat;
    std::vector<std::array<uint64_t, 2>> reads;
    StageImages img;
    std::shared_ptr<GnmKnownWrites::Write> known; // all it writes, where the CP knows that (KnownFill)
    bool known_only_checked = false;              // PS4_GNM_FILL_HLE=3: but that is not used
    std::unique_ptr<FillCheck> check;             // the same
    // guest memory fast path (GmPlan): the ticket and the shader's predicted written pages
    uint64_t gm_ticket = 0;
    std::shared_ptr<const GmPages> gm_pred;
    // ready for the next dispatch (Dispatch() sets rt, addr, ud, regs), keeping the vectors
    void Recycle() {
        cs = nullptr;
        dim_x = dim_y = dim_z = 0;
        indirect_addr = 0;
        queue = "";
        flat.clear();
        reads.clear();
        img.Clear();
        known.reset();
        known_only_checked = false;
        check.reset();
        gm_ticket = 0;
        gm_pred.reset();
    }
};
void DispatchEncode(DispatchRec*& rp);
RecPool<DispatchRec> g_dispatch_recs;

namespace { // with the declarations of the guest memory section above
// ---- Guest memory dispatches: encoding, the sync and fast paths, tickets (see above) ----
void PutDispatchRec(DispatchRec* r) { g_dispatch_recs.Put(r); }

constexpr int kGmEncoded = 0, kGmFinal = 1, kGmMiss = 2; // GmTicket::state

struct GmTicket {
    uint64_t t = 0;
    GmSlot slot;                // no buffer: a ticket consumed without a dispatch
    DispatchRec* rec = nullptr; // owned until GmFinish
    id<MTLComputePipelineState> pso = nil;
    MTLSize tg{};
    std::shared_ptr<const GmPages> pred;
    GmTextures textures; // what the dispatch bound (a re-run binds the same)
    std::vector<std::pair<uint64_t, uint64_t>> stores; // its pass's exact buffer stores (GmQueueStores once it ran)
    uint64_t encoded_at = 0;      // S.write_site_seq when it was encoded (its stores' encoded_at)
    bool counts_stores = false;   // counted in S.store_tickets until GmFinish
    std::atomic<int> state{kGmEncoded};
    std::atomic<bool> failed{false}; // its command buffer failed or the GPU hung: counts as skipped
    bool rerun = false;       // re-run after a miss (res holds the re-run's result)
    bool ran = false;         // the re-run's pass ran
    bool pass_failed = false; // the pass could not be bound (EncodeCs counted it as skipped)
    bool withhold = false;    // tests (TestWithholdNextTicket): never made final
    double miss_at = 0;       // when the listener found it missed (CFAbsoluteTime)
    GmResult res;             // its result (read by the listener once final, or by the re-run)
    bool have_res = false;
};

void GmSignal(uint64_t v) {
    std::lock_guard<std::mutex> lk(g_gms.signal_mu);
    // given up on: the GPU's own 2t - 1 signals (of command buffers committed before) may have
    // lowered it; the waits on 2t of the work after them must still end
    if (g_gms.released.load(std::memory_order_acquire)) v = std::max<uint64_t>(v, 1ull << 62);
    if (g_gms.ev.signaledValue < v) g_gms.ev.signaledValue = v;
    if (g_gms.cpu_signaled.load(std::memory_order_relaxed) < v) g_gms.cpu_signaled.store(v, std::memory_order_release);
}

void GmCheckUnlockable() {
    if (!g_gmem.cur_slot && !g_gms.chain_member) return;
    fprintf(stderr, "[gnm-draw] FATAL: the encoder's state released while a guest memory dispatch is encoded "
                    "(fault buffer bound %d, chain member %d)\n", g_gmem.cur_slot != nil, (int)g_gms.chain_member);
    abort();
}

void GmLogState() {
    const GmTicket* k = g_gmem.tickets.empty() ? nullptr : g_gmem.tickets.front().get();
    fprintf(stderr, "[gnm-draw] guest memory tickets: event %llu (final up to %llu), issued %llu, encoded %llu, committed %llu, "
                    "%zu unfinished (oldest %llu, state %d), re-run due %d, chain open %d\n",
            g_gms.ev ? (unsigned long long)g_gms.ev.signaledValue : 0ull, (unsigned long long)GmResolved(),
            (unsigned long long)g_gms.issued.load(), (unsigned long long)g_gms.encoded, (unsigned long long)g_gms.committed,
            g_gmem.tickets.size(), k ? (unsigned long long)k->t : 0ull, k ? k->state.load() : -1, (int)g_gms.miss.load(),
            (int)g_gms.chain_open);
}

void GmReleaseAll() {
    g_gms.released.store(true, std::memory_order_release);
    if (g_gms.ev) GmSignal(1ull << 62);
    for (auto& k : g_gmem.tickets) {
        k->failed = true;
        k->state.store(kGmFinal, std::memory_order_release);
    }
    GmNotify();
}

// Completion handler of a failed command buffer (any thread).
void GmCommandBufferFailed(const std::vector<std::shared_ptr<GmTicket>>& tickets) {
    fprintf(stderr, "[gnm-draw] the failed command buffer had guest memory dispatches %llu..%llu (states %d..%d); "
                    "final up to %llu, a re-run pending: %d\n",
            (unsigned long long)tickets.front()->t, (unsigned long long)tickets.back()->t,
            tickets.front()->state.load(), tickets.back()->state.load(), (unsigned long long)GmResolved(),
            (int)g_gms.miss.load());
    for (auto& k : tickets) {
        if (k->state.load(std::memory_order_acquire) == kGmFinal) continue;
        k->failed = true;
        k->state.store(kGmFinal, std::memory_order_release);
    }
    if (!tickets.empty()) GmSignal(2 * tickets.back()->t);
    GmNotify();
}

// ---- Dispatches of one concurrent compute encoder that touch the same guest memory. Metal runs
// them at once unless a barrier is between them. The guest's sync packets put one there
// (ComputeBarrier); a dependency none of them marks is found here, by guest address: the buffers
// and images a dispatch uses against those used since the encoder's last barrier. The rule:
// ps4_gnm_compute_hazard.h.
// PS4_GNM_COMPUTE_HAZARDS=1: a barrier before a dispatch that reads what an earlier one writes, or
// writes what it reads, or stores to an image it stores to; all: also before one that writes a
// buffer an earlier one writes; count: only counted and named (PrintComputeHazards); unset: off.
// Dispatches through guest memory (uses_guest_memory) are not known by range and not judged.
// Encoder thread.
struct ComputeHazardState {
    uint64_t serial = 0, barriers = 0; // of the encoder and ComputeBarrierImpl the rule's list is for
    ps4gnm::ComputeHazards rule;
    std::vector<ps4gnm::ComputeAccess> now;
    struct Pair {
        uint64_t n = 0, lo = 0;
        const char* kind = "";
    };
    std::map<std::pair<uint64_t, uint64_t>, Pair> pairs; // (earlier shader, this one)
    uint64_t dispatches = 0, overlaps = 0, inserted = 0, full = 0;
};
ComputeHazardState& g_chaz = *new ComputeHazardState;

void SettleComputeHazards(const DispatchRec& r) {
    enum { Off, Count, Data, All };
    static const int mode = [] {
        const char* v = getenv("PS4_GNM_COMPUTE_HAZARDS");
        return !v ? Off : !strcmp(v, "count") ? Count : !strcmp(v, "all") ? All : v[0] == '1' ? Data : Off;
    }();
    if (mode == Off) return;
    ComputeHazardState& h = g_chaz;
    const uint64_t serial = S.be->EncoderSerial();
    if (h.serial != serial || h.barriers != S.cbarriers_total) {
        h.rule.Barrier();
        h.serial = serial;
        h.barriers = S.cbarriers_total;
    }
    h.now.clear();
    h.dispatches++;
    const Shader* s = r.cs;
    for (uint32_t i = 0; i < s->bufs.size(); ++i) {
        const gcn_buffer_binding& bb = s->bufs[i];
        if (bb.type == GCN_BUFFER_GDS) { // one range of its own, above every guest address
            h.now.push_back({1ull << 60, (1ull << 60) + 0x10000, r.addr, true, true, false});
            continue;
        }
        uint32_t v[4];
        gcn_buffer_desc d{};
        if (bb.type != GCN_BUFFER_GUEST || !gcn_shader_fetch_buffer_sharp(s->sh, i, r.flat.data(), s->code_addr, v)) continue;
        gcn_decode_buffer(v, &d);
        const uint64_t n = d.size_bytes >= 0x80000000u ? 64u << 20 : d.size_bytes; // as BindStage binds it
        if (d.base_address && n)
            h.now.push_back({d.base_address, d.base_address + n, r.addr, bb.is_read || !bb.is_written, bb.is_written, false});
    }
    ImageDesc scratch;
    for (uint32_t i = 0; i < s->imgs.size(); ++i) {
        uint64_t n = 0;
        const ImageDesc* img = StageImage(s, r.flat, i, &scratch, &n);
        if (img && img->valid && img->address && n)
            h.now.push_back({img->address, img->address + n, r.addr, !s->imgs[i].is_storage, s->imgs[i].is_storage, true});
    }
    if (r.indirect_addr) h.now.push_back({r.indirect_addr, r.indirect_addr + 12, r.addr, true, false, false});
    const ps4gnm::ComputeHazards::Verdict v =
        h.rule.Judge(h.now, mode == All ? ps4gnm::ComputeHazards::Rule::All : ps4gnm::ComputeHazards::Rule::Data);
    const bool overlap = v.hazard != ps4gnm::ComputeHazard::None;
    if (overlap) {
        h.overlaps++;
        auto& p = h.pairs[{v.was.shader, r.addr}];
        p.n++;
        p.lo = std::max(v.was.lo, v.is.lo);
        p.kind = v.Kind();
    }
    if (mode != Count && v.NeedsBarrier()) {
        S.be->Barrier(kGnmStageDispatch | kGnmStageBlit, kGnmStageDispatch | kGnmStageBlit, kGnmScopeBuffers | kGnmScopeTextures);
        S.n_cbarriers++;
        h.barriers = ++S.cbarriers_total;
        h.rule.Barrier();
        (overlap ? h.inserted : h.full)++;
    } else if (v.full) {
        h.rule.Barrier(); // counting only
    }
    h.rule.Add(h.now);
}

// With each PS4_GNM_FPS_EVERY line: how many dispatches depended on an earlier one with no barrier
// between them, and the most frequent pairs.
void PrintComputeHazards() {
    ComputeHazardState& h = g_chaz;
    if (!h.dispatches) return;
    fprintf(stderr, "[gnm-hazard] dispatches %llu, depending on an earlier one without a barrier %llu (barriers put in %llu, for a long list %llu)\n",
            (unsigned long long)h.dispatches, (unsigned long long)h.overlaps, (unsigned long long)h.inserted, (unsigned long long)h.full);
    std::vector<std::pair<uint64_t, std::string>> top;
    for (const auto& [k, p] : h.pairs) {
        char t[160];
        snprintf(t, sizeof(t), "CS 0x%llx -> 0x%llx %s at 0x%llx", (unsigned long long)k.first, (unsigned long long)k.second, p.kind,
                 (unsigned long long)p.lo);
        top.emplace_back(p.n, t);
    }
    std::sort(top.begin(), top.end(), [](const auto& a, const auto& b) { return a.first > b.first; });
    for (size_t i = 0; i < top.size() && i < 8; ++i)
        fprintf(stderr, "[gnm-hazard]   %llu x %s\n", (unsigned long long)top[i].first, top[i].second.c_str());
    h.pairs.clear();
    h.dispatches = h.overlaps = h.inserted = h.full = 0;
}

// Binds and encodes one dispatch of r's shader: on `forced` (a re-run on the second queue) or on
// the open compute encoder (nil). args: indirect arguments to dispatch with instead of r's size
// (a guest memory pass: the gate's). tex_out: records the textures bound; tex_in: binds these
// textures instead of looking the images up.
bool EncodeCs(DispatchRec& r, id<MTLComputePipelineState> pso, MTLSize tg, id<MTLComputeCommandEncoder> forced,
              id<MTLBuffer> args, NSUInteger args_off, GmTextures* tex_out = nullptr,
              const GmTextures* tex_in = nullptr) {
    static const bool labels = getenv("PS4_GNM_LABELS") != nullptr;
    const RegSnap& regs = r.regs;
    struct KnownWrite {
        explicit KnownWrite(const DispatchRec& r) {
            S.known_write = r.known_only_checked ? nullptr : r.known.get();
            S.check_write = r.known_only_checked;
        }
        ~KnownWrite() { S.known_write = nullptr, S.check_write = false; }
    } const known_write(r);
    // profiling aid: one encoder per dispatch, named after the shader
    if (!forced && labels && S.be->OpenEncoder() == GnmEncoder::Compute) S.be->EndEncoder();
    if (!forced) ComputeEncoder();
    const GnmComputeSink enc{S.be.get(), forced}; // forced: a queue2 encoder; nil: the backend's
    uint64_t serial = forced ? 0 : S.be->EncoderSerial();
    if (!forced && labels)
        S.be->SetEncoderLabel([NSString stringWithFormat:@"CS 0x%llx %ux%ux%u x %lux%lux%lu%s", (unsigned long long)r.addr, r.dim_x,
                                               r.dim_y, r.dim_z, (unsigned long)tg.width, (unsigned long)tg.height,
                                               (unsigned long)tg.depth, r.indirect_addr ? " indirect" : ""]);
    if (forced) [forced setComputePipelineState:pso];
    else if (!g_cstate.Tracks(serial) || !g_cstate.Same(g_cstate.pso, (__bridge const void*)pso))
        S.be->SetComputePipeline(pso);
    gcn_push_data push = MakePushData(regs);
    BindCtx bc{&regs, r.indirect_addr ? 1024u : r.dim_x * r.dim_y * r.dim_z};
    Binder b{.stage = Stage::Compute, .raw = forced, .serial = serial, .textures_out = tex_out, .textures_in = tex_in};
    std::string why;
    if (!forced) S.storage_bound.clear(), S.linear_stores.clear();
    S.buffer_stores.clear();
    if (cap::g_pass) cap::ForgetBindings(Stage::Compute);
    if (!BindStage(r.cs, r.ud, r.flat, b, bc, push, &why)) {
        RLog("bind", "%s CS 0x%llx bind failed: %s", r.queue, (unsigned long long)r.addr, why.c_str());
        NoteSkip(SkipReason::CsBind);
        return false;
    }
    if (!forced && (S.be->OpenEncoder() != GnmEncoder::Compute || S.be->EncoderSerial() != serial)) {
        // hazard flush inside BindStage
        ComputeEncoder();
        serial = S.be->EncoderSerial();
        if (!g_cstate.Tracks(serial) || !g_cstate.Same(g_cstate.pso, (__bridge const void*)pso))
            S.be->SetComputePipeline(pso);
        if (tex_out) tex_out->clear();
        Binder b2{.stage = Stage::Compute, .serial = serial, .textures_out = tex_out, .textures_in = tex_in};
        if (cap::g_pass) cap::ForgetBindings(Stage::Compute);
        S.buffer_stores.clear();
        if (!BindStage(r.cs, r.ud, r.flat, b2, bc, push, &why)) {
            RLog("bind", "%s CS 0x%llx bind failed: %s", r.queue, (unsigned long long)r.addr, why.c_str());
            NoteSkip(SkipReason::CsBind);
            return false;
        }
    }
    if (!forced && !r.cs->info.uses_guest_memory) SettleComputeHazards(r);
    if (args) {
        enc.DispatchIndirect(args, args_off, tg);
    } else if (r.indirect_addr) {
        id<MTLBuffer> ab;
        uint64_t off;
        if (!GuestBuffer(r.indirect_addr, 12, GuestAccess::Read, &ab, &off)) {
            RLog("bind", "%s CS 0x%llx skipped: no buffer for its indirect arguments at 0x%llx", r.queue,
                 (unsigned long long)r.addr, (unsigned long long)r.indirect_addr);
            NoteSkip(SkipReason::CsIndirectArgs);
            return false;
        }
        enc.DispatchIndirect(ab, off, tg);
    } else {
        enc.Dispatch(MTLSizeMake(r.dim_x, r.dim_y, r.dim_z), tg);
    }
    if (!forced) S.pending = true;
    // the dispatch is encoded: its buffer stores happen. A guest memory dispatch's stores happen
    // only if its pass ran (the gate's verdict): GmRunSync and GmDispatchFast hand them on then.
    if (!r.cs->info.uses_guest_memory) FlushBufferStores();
    return true;
}

NSUInteger GmThreads(id<MTLComputePipelineState> pso) {
    return std::min<NSUInteger>(1024, pso.maxTotalThreadsPerThreadgroup);
}

// gm_gate for r's dispatch. pred: check the probe's written pages against it (fast path).
// refuse: refuse in any case (a captured frame: its inputs are stored between probe and pass).
bool GmEncodeGate(const GnmComputeSink& enc, const GmSlot& slot, const DispatchRec& r, const GmPages* pred,
                  bool refuse, id<MTLBuffer> prev) {
    struct {
        uint32_t dims[3];
        uint32_t flags;
        uint32_t npred;
    } p = {{r.dim_x, r.dim_y, r.dim_z}, 0, 0};
    id<MTLBuffer> ab = S.dummy;
    uint64_t aoff = 0;
    if (r.indirect_addr) {
        if (!GuestBuffer(r.indirect_addr, 12, GuestAccess::Read, &ab, &aoff)) {
            // no gate: no pass (counted as refused with the reason by the caller)
            g_gm_stats.no_indirect++;
            RLog("guestmem", "%s CS 0x%llx: no buffer for its indirect arguments at 0x%llx", r.queue,
                 (unsigned long long)r.cs->code_addr, (unsigned long long)r.indirect_addr);
            return false;
        }
        p.flags |= kGmGateIndirect;
    }
    if (pred) {
        p.flags |= kGmGateCheckWritten;
        p.npred = (uint32_t)pred->size();
    }
    if (refuse) p.flags |= kGmGateRefuse;
    if (prev) p.flags |= kGmGateChain;
    static const uint32_t none = 0;
    enc.Pipeline(g_gmem.gate_pso);
    enc.Buffer(0, slot.buf, 0);
    enc.Bytes(1, &p, sizeof(p));
    if (pred && !pred->empty()) enc.Bytes(2, pred->data(), pred->size() * sizeof(uint32_t));
    else enc.Bytes(2, &none, sizeof(none));
    enc.Buffer(3, ab, aoff);
    enc.Buffer(4, prev ? prev : slot.buf, 0);
    enc.Dispatch(MTLSizeMake(1, 1, 1), MTLSizeMake(GmThreads(g_gmem.gate_pso), 1, 1));
    return true;
}

void GmEncodeHarvest(const GnmComputeSink& enc, const GmSlot& slot) {
    enc.Pipeline(g_gmem.harvest_pso);
    enc.Buffer(0, slot.buf, 0);
    enc.Dispatch(MTLSizeMake(1, 1, 1), MTLSizeMake(GmThreads(g_gmem.harvest_pso), 1, 1));
}

// Where a guest memory dispatch is encoded: the main command buffer, or a command buffer of the second queue.
struct GmTarget {
    bool second = false;
    id<MTLCommandBuffer> cb = nil;
    id<MTLComputeCommandEncoder> enc = nil;
};

GnmComputeSink GmEncoder(GmTarget& t) {
    if (!t.second) {
        ComputeEncoder();
        return GnmComputeSink{S.be.get(), nil};
    }
    if (!t.enc) {
        if (!g_gmem.queue2) {
            g_gmem.queue2 = [S.dev newCommandQueue];
            g_gmem.queue2.label = @"gnm guest memory re-runs";
        }
        t.cb = [g_gmem.queue2 commandBuffer];
        t.cb.label = @"guest memory re-run";
        t.enc = [t.cb computeCommandEncoderWithDispatchType:MTLDispatchTypeConcurrent];
    }
    return GnmComputeSink{S.be.get(), t.enc};
}

// Probe, gate, pass and harvest of r's dispatch with `slot`. False: nothing was encoded (the
// probe could not be bound; logged). textures: filled with the probe's textures (the pass binds
// the same); replay: textures recorded earlier, bound by both (a re-run). pass_ok: false if the
// pass could not be bound (EncodeCs logged and counted it as skipped).
bool GmEncodeDispatch(GmTarget& t, DispatchRec& r, id<MTLComputePipelineState> pso, MTLSize tg, GmSlot& slot,
                      const GmPages* pred, bool refuse, bool* pass_ok, GmTextures* textures = nullptr,
                      const GmTextures* replay = nullptr, id<MTLBuffer> prev = nil) {
    *pass_ok = true;
    const auto barrier = [&](const GnmComputeSink& e) {
        e.Barrier();
        if (!t.second) S.n_cbarriers++, S.cbarriers_total++;
    };
    // the main command buffer first: creating it may wait in the command buffer throttle with the encoder's state
    // free (encq::Unlocked), which must not happen once the slot is bound or a chain member is
    // being encoded (GmCheckUnlockable)
    if (!t.second) EnsureCmd();
    GnmComputeSink enc = GmEncoder(t);
    barrier(enc); // the probe sees what the work before it wrote, as the pass does
    g_gmem.cur_slot = slot.buf;
    if (textures) textures->clear();
    if (!EncodeCs(r, pso, tg, enc.raw, nil, 0, replay ? nullptr : textures, replay)) {
        g_gmem.cur_slot = nil;
        return false;
    }
    const GmTextures* same = replay ? replay : textures;
    enc = GmEncoder(t);
    barrier(enc);
    const bool gate = GmEncodeGate(enc, slot, r, pred, refuse, prev);
    if (!t.second) g_cstate.Reset(S.be->EncoderSerial());
    if (gate) {
        barrier(enc);
        *pass_ok = EncodeCs(r, pso, tg, enc.raw, slot.buf, (kGmSum + kGmArgs) * sizeof(uint32_t), nullptr, same);
        enc = GmEncoder(t);
    }
    barrier(enc);
    GmEncodeHarvest(enc, slot);
    if (!t.second) g_cstate.Reset(S.be->EncoderSerial());
    g_gmem.cur_slot = nil;
    return true;
}

// Commits t and waits for it. False: the GPU failed or hung.
bool GmSubmitWait(GmTarget& t) {
    if (!t.second) {
        EndEncoders();
        Commit();
        WaitAll();
        return !S.hung;
    }
    if (!t.cb) return true;
    [t.enc endEncoding];
    id<MTLCommandBuffer> cb = t.cb;
    t.cb = nil;
    t.enc = nil;
    [cb addCompletedHandler:^(id<MTLCommandBuffer>) { GmNotify(); }];
    [cb commit];
    S.n_waits++, S.n_waits_total++;
    const double t0 = CFAbsoluteTimeGetCurrent();
    bool done;
    {
        std::unique_lock<std::mutex> lk(g_gms.mu);
        done = g_gms.cv.wait_for(lk, std::chrono::duration<double, std::milli>(S.gpu_timeout_ms),
                                 [&] { return cb.status >= MTLCommandBufferStatusCompleted; });
    }
    S.wait_ms += (CFAbsoluteTimeGetCurrent() - t0) * 1000.0;
    if (!done) {
        fprintf(stderr, "[gnm-draw] GPU watchdog: guest memory re-run did not complete in %.0f ms; "
                        "disabling GPU rendering\n", S.gpu_timeout_ms);
        S.hung = true;
        ps4_metal_screen_release_held(); // as in WaitAll's watchdog: held frames' flips complete
        GmReleaseAll();
        return false;
    }
    if (cb.status == MTLCommandBufferStatusError) {
        fprintf(stderr, "[gnm-draw] guest memory re-run failed: %s\n", cb.error.localizedDescription.UTF8String);
        return false;
    }
    return true;
}

// The dispatch, waited for: maps the pages its probe reports missing (res: the result of an
// earlier run, or empty) and runs it again until no page is missing (up to 8 times). True: the
// pass ran (res is its result; stores, if given: the pass's exact buffer stores, NoteBufferStore).
// False: skipped (logged, counted) or the GPU failed.
bool GmRunSync(bool second, DispatchRec& r, id<MTLComputePipelineState> pso, MTLSize tg, GmSlot& slot,
               GmResult* res, const GmTextures* replay = nullptr,
               std::vector<std::pair<uint64_t, uint64_t>>* stores = nullptr) {
    constexpr int kMaxRuns = 8;
    const bool capture = !second && cap::g_pass;
    for (int run = 0;; ++run) {
        if (!res->unmapped.empty()) {
            if (run == kMaxRuns) {
                RLog("guestmem", "%s CS 0x%llx skipped: guest pages still missing after %d probes", r.queue,
                     (unsigned long long)r.cs->code_addr, kMaxRuns);
                NoteSkip(SkipReason::GmPages);
                return false;
            }
            if (!GmMapPages(res->unmapped, r.queue, r.cs->code_addr)) {
                NoteSkip(SkipReason::GmPages);
                return false;
            }
        }
        GmTarget t;
        t.second = second;
        bool pass_ok;
        const bool encoded = GmEncodeDispatch(t, r, pso, tg, slot, nullptr, capture, &pass_ok, nullptr, replay);
        // the pass's stores (its EncodeCs bound last), noted only if the gate let it run
        std::vector<std::pair<uint64_t, uint64_t>> st;
        st.swap(S.buffer_stores);
        if (!encoded) {
            if (t.second) GmSubmitWait(t);
            return false;
        }
        if (!GmSubmitWait(t)) return false;
        GmReadSlot(slot, res);
        if (res->gate == 1) {
            if (!pass_ok) g_gm_stats.pass_failed++; // skipped (counted), nothing learned
            else if (stores) stores->swap(st);
            return pass_ok;
        }
        // what else a probe that met missing pages reported may come from values it read as 0
        // from them (a V# loaded from one, say): judged only once every page is mapped
        if (!res->unmapped.empty()) continue;
        if (res->status) {
            RLog("guestmem", "%s CS 0x%llx skipped: it accesses guest memory through %s", r.queue,
                 (unsigned long long)r.cs->code_addr, GuestStatusText(res->status).c_str());
            NoteSkip(SkipReason::GmStatus);
            return false;
        }
        if (capture && res->why == kGmWhyForced) {
            // a captured pass: its inputs are stored now, before the pass runs (mode 0, direct)
            auto accessed = GmRanges(res->read, GCN_GUEST_TRACK_SHIFT);
            const auto written = GmRanges(res->written, GCN_GUEST_TRACK_SHIFT);
            accessed.insert(accessed.end(), written.begin(), written.end());
            cap::NoteGuestMemory(accessed, written);
            slot.f[GCN_GUEST_MODE] = 0;
            g_gmem.cur_slot = slot.buf;
            const bool ok = EncodeCs(r, pso, tg, nil, nil, 0, nullptr, replay);
            st.clear();
            st.swap(S.buffer_stores);
            ComputeEncoder();
            const GnmComputeSink enc{S.be.get(), nil};
            enc.Barrier(); // memoryBarrierWithScope:Buffers on Metal 3
            GmEncodeHarvest(enc, slot);
            g_cstate.Reset(S.be->EncoderSerial());
            g_gmem.cur_slot = nil;
            GmTarget t2;
            if (!GmSubmitWait(t2)) return false;
            GmReadSlot(slot, res);
            res->gate = ok ? 1 : 0;
            if (ok && stores) stores->swap(st);
            return ok;
        }
        RLog("guestmem", "%s CS 0x%llx skipped: its indirect dispatch size cannot be read", r.queue,
             (unsigned long long)r.cs->code_addr);
        NoteSkip(SkipReason::GmIndirectSize);
        return false;
    }
}

// After a pass ran: page use, the stale sampled textures over the written pages (sync path; the
// fast path's were invalidated before its result was published, GmInvalidateOutside) and what
// the shader's prediction learns. pred: the fast path's prediction.
void GmAfterPass(const DispatchRec& r, const GmResult& res, const GmPages* pred) {
    TouchGuestPages(res);
    if (res.status) {
        // the probe predicted other pages than the pass accessed (an address depending on a
        // value the probe could not produce, e.g. an atomic's result)
        if (res.status & GCN_GUEST_STATUS_UNMAPPED) g_gmem.wrong_guesses++;
        RLog("guestmem", "%s CS 0x%llx: accesses through %s were not made (wrong probe guesses so far: %llu)", r.queue,
             (unsigned long long)r.cs->code_addr, GuestStatusText(res.status).c_str(),
             (unsigned long long)g_gmem.wrong_guesses);
    }
    if (!pred) {
        GmInvalidateOutside(res, nullptr);
    } else if (!GmSubset(res.written, *pred)) {
        // written outside the prediction (its probe could not know the pages): the CP's reads
        // after it waited for its result all the same (GmCpOrder); the prediction learns them
        g_gm_stats.mispredicted++;
        size_t n = 0;
        uint32_t first = 0;
        for (uint32_t p : res.written)
            if (!std::binary_search(pred->begin(), pred->end(), p)) {
                if (!n++) first = p;
            }
        char key[64];
        snprintf(key, sizeof(key), "guestmem-pred-%llx", (unsigned long long)r.cs->code_addr);
        RLog(key, "%s CS 0x%llx wrote %zu MiB outside its predicted pages (first 0x%llx); learned", r.queue,
             (unsigned long long)r.cs->code_addr, n, (unsigned long long)((uint64_t)first << GCN_GUEST_TRACK_SHIFT));
    }
    GmLearn(r.cs->uid, res.written);
}

// Debug request from PS4_PAD_CTL "gpucapture": the next sync-path guest memory dispatch (probe,
// gate, pass, harvest and any re-runs, nothing else) is written as a Metal GPU trace to
// PS4_SCREENSHOT_DIR/gm_<CS address>_<n>.gputrace, for Xcode's shader profiler. Needs
// MTL_CAPTURE_ENABLED=1 in the environment.
extern "C" volatile int g_ps4_gnm_gpu_capture_request;
volatile int g_ps4_gnm_gpu_capture_request;

// Starts the requested capture: true if a capture is running (stop it with StopGpuCapture).
bool StartGpuCapture(uint64_t cs_addr) {
    if (!g_ps4_gnm_gpu_capture_request) return false;
    g_ps4_gnm_gpu_capture_request = 0;
    const char* dir = getenv("PS4_SCREENSHOT_DIR");
    MTLCaptureManager* cm = [MTLCaptureManager sharedCaptureManager];
    if (!dir || !*dir || ![cm supportsDestination:MTLCaptureDestinationGPUTraceDocument]) {
        fprintf(stderr, "[gnm-capture] gpucapture needs PS4_SCREENSHOT_DIR and MTL_CAPTURE_ENABLED=1\n");
        return false;
    }
    static int n = 0;
    char path[1024];
    snprintf(path, sizeof(path), "%s/gm_%llx_%d.gputrace", dir, (unsigned long long)cs_addr, n++);
    // the work encoded before the dispatch goes out first, so the trace holds only the dispatch
    EndEncoders();
    Commit();
    MTLCaptureDescriptor* d = [MTLCaptureDescriptor new];
    d.captureObject = S.dev;
    d.destination = MTLCaptureDestinationGPUTraceDocument;
    d.outputURL = [NSURL fileURLWithPath:@(path)];
    NSError* e = nil;
    if (![cm startCaptureWithDescriptor:d error:&e]) {
        fprintf(stderr, "[gnm-capture] gpucapture failed: %s\n", e.localizedDescription.UTF8String);
        return false;
    }
    fprintf(stderr, "[gnm-capture] capturing guest memory dispatch CS 0x%llx to %s\n", (unsigned long long)cs_addr,
            path);
    return true;
}

// Sync path (the CP thread waits for it in encq::Run).
bool GmDispatchSync(DispatchRec& r, id<MTLComputePipelineState> pso, MTLSize tg) {
    g_gm_stats.sync++;
    GmSlot slot = GmAcquireSlot();
    if (!slot.buf) {
        g_gm_stats.no_slot++;
        RLog("guestmem", "%s CS 0x%llx skipped: no fault buffer", r.queue, (unsigned long long)r.cs->code_addr);
        NoteSkip(SkipReason::GmNoSlot);
        return false;
    }
    GmResult res;
    std::vector<std::pair<uint64_t, uint64_t>> stores;
    const bool capturing = StartGpuCapture(r.cs->code_addr);
    const bool ran = GmRunSync(false, r, pso, tg, slot, &res, nullptr, &stores);
    if (capturing) [[MTLCaptureManager sharedCaptureManager] stopCapture]; // GmRunSync waited for the GPU
    if (!S.hung) GmReleaseSlot(slot);
    if (ran) {
        GmAfterPass(r, res, nullptr);
        S.buffer_stores.swap(stores);
        FlushBufferStores(); // the pass ran: its buffer stores happened
    }
    return ran;
}

// The listener: the GPU ran a chain of tickets (2t - 1 of its last). Final up to the first one
// whose gate refused it for a re-run (an unmapped page, a written page outside the prediction,
// or a re-run of the dispatch before it); that one and those after it are re-run by the encoder.
void GmListenChain(const std::shared_ptr<std::vector<std::shared_ptr<GmTicket>>>& members) {
    std::shared_ptr<std::vector<std::shared_ptr<GmTicket>>> m = members;
    [g_gms.ev notifyListener:g_gms.listener
                     atValue:2 * m->back()->t - 1
                       block:^(id<MTLSharedEvent>, uint64_t) {
                           const CompletionScope gate;
                           if (!gate.in) return;
                           // members up to `end` (tests: a withheld one ends the chain unfinished)
                           size_t end = m->size(), miss;
                           for (size_t i = 0; i < m->size(); ++i)
                               if ((*m)[i]->withhold) {
                                   end = i;
                                   break;
                               }
                           miss = end;
                           for (size_t i = 0; i < end && miss == end; ++i) {
                               const GmTicket& k = *(*m)[i];
                               if (!k.slot.f) continue;
                               const uint32_t* s = k.slot.f + kGmSum;
                               if (s[kGmGate] == 2 && (s[kGmWhy] & kGmWhyRerun)) miss = i;
                           }
                           const double now = CFAbsoluteTimeGetCurrent();
                           for (size_t i = 0; i < end; ++i) {
                               GmTicket& k = *(*m)[i];
                               if (i < miss && k.slot.f) {
                                   GmReadSlot(k.slot, &k.res);
                                   k.have_res = true;
                                   if (k.res.gate == 1) {
                                       GmInvalidateOutside(k.res, k.pred.get());
                                       // a failed command buffer (GmCommandBufferFailed marks its
                                       // tickets before it signals, which may be what fired this):
                                       // the pass may have stopped anywhere, it counts as skipped
                                       // (GmFinish), so its stores mark nothing
                                       if (!k.failed.load(std::memory_order_acquire)) GmQueueStores(k.stores, k.encoded_at);
                                   }
                               }
                               if (i >= miss) k.miss_at = now;
                               k.state.store(i < miss ? kGmFinal : kGmMiss, std::memory_order_release);
                           }
                           if (miss) GmSignal(2 * (*m)[miss - 1]->t);
                           if (miss < end) {
                               g_gms.miss.store(true, std::memory_order_release);
                               encq::Nudge();
                           }
                           GmNotify();
                       }];
}

// Appends a ticket to the chain in the main command buffer (its dispatch, if any, is encoded).
void GmEncodeTicket(const std::shared_ptr<GmTicket>& k) {
    EnsureCmd();
    g_gmem.chain.push_back(k);
    if (k->slot.buf) g_gmem.chain_prev = k->slot.buf;
    g_gms.chain_open = true;
    g_gms.encoded = k->t;
    g_gms.cmd_tickets.push_back(k);
    g_gmem.tickets.push_back(k);
    S.pending = true;
}

// Tests (TestFailNextChain): the GPU runs the chain and then faults, before the chain's signal: the
// failure is reported (GmCommandBufferFailed, as the completion handler of a failed command buffer
// does) once the GPU is past the chain, instead of the GPU's 2t - 1.
void GmTestFailChain(const std::shared_ptr<std::vector<std::shared_ptr<GmTicket>>>& members) {
    static id<MTLSharedEvent> past = [S.dev newSharedEvent];
    static uint64_t n = 0;
    S.be->QueueSignal(past, ++n);
    std::shared_ptr<std::vector<std::shared_ptr<GmTicket>>> m = members;
    [past notifyListener:g_gms.listener
                 atValue:n
                   block:^(id<MTLSharedEvent>, uint64_t) {
                       GmCommandBufferFailed(*m);
                   }];
}

void GmCloseChain() {
    if (!g_gms.chain_open || g_gms.chain_closing) return;
    g_gms.chain_closing = true;
    EndEncoders();
    auto members = std::make_shared<std::vector<std::shared_ptr<GmTicket>>>(std::move(g_gmem.chain));
    g_gmem.chain.clear();
    g_gmem.chain_prev = nil;
    const uint64_t t = members->back()->t;
    RequireMainTarget("GmCloseChain");
    if (g_gms.fail_next_chain.exchange(false)) GmTestFailChain(members);
    else S.be->QueueSignal(g_gms.ev, 2 * t - 1);
    S.be->QueueWait(g_gms.ev, 2 * t);
    GmListenChain(members);
    g_gm_stats.chains++;
    g_gms.chain_open = false;
    g_gms.chain_closing = false;
}

// A ticket whose dispatch was not encoded (skipped): it still gets a final result, in order.
void GmConsumeEmpty(uint64_t t) {
    if (S.hung || !g_gms.ev) return;
    auto k = std::make_shared<GmTicket>();
    k->t = t;
    GmEncodeTicket(k);
}

// Fast path. Takes over rp (null afterwards) when it encoded the dispatch.
bool GmDispatchFast(DispatchRec*& rp, id<MTLComputePipelineState> pso, MTLSize tg) {
    DispatchRec& r = *rp;
    GmService();
    GmSlot slot = GmAcquireSlot();
    if (!slot.buf) {
        g_gm_stats.no_slot++;
        RLog("guestmem", "%s CS 0x%llx skipped: no fault buffer", r.queue, (unsigned long long)r.cs->code_addr);
        NoteSkip(SkipReason::GmNoSlot);
        return false;
    }
    GmTarget t;
    auto k = std::make_shared<GmTicket>();
    k->withhold = g_gms.withhold_next.exchange(false);
    EnsureCmd(); // before chain_member: it may wait in the throttle (see GmEncodeDispatch)
    if (S.hung) { // the throttle gave up on the GPU
        GmReleaseSlot(slot);
        return false;
    }
    g_gms.chain_member = true;
    bool pass_ok;
    const bool encoded = GmEncodeDispatch(t, r, pso, tg, slot, r.gm_pred.get(), false, &pass_ok, &k->textures, nullptr,
                                          g_gms.chain_open ? g_gmem.chain_prev : nil);
    g_gms.chain_member = false;
    k->pass_failed = !pass_ok;
    if (pass_ok) k->stores.swap(S.buffer_stores);
    S.buffer_stores.clear();
    if (!encoded) {
        GmReleaseSlot(slot);
        return false;
    }
    for (auto [a, n] : GmRanges(*r.gm_pred, GCN_GUEST_TRACK_SHIFT)) NoteGpuWrite(a, n);
    k->t = r.gm_ticket;
    k->slot = slot;
    k->rec = rp;
    k->pso = pso;
    k->tg = tg;
    k->pred = r.gm_pred;
    k->encoded_at = S.write_site_seq;
    if (!k->stores.empty()) k->counts_stores = true, S.store_tickets++;
    GmEncodeTicket(k);
    rp = nullptr;
    g_gm_stats.fast++;
    return true;
}

// A missed ticket: the GPU holds every later work at 2t, so the dispatch runs again now as on
// the sync path, on the second queue, before 2t is signaled.
void GmStatMax(std::atomic<uint64_t>& m, uint64_t v) {
    uint64_t cur = m.load(std::memory_order_relaxed);
    while (v > cur && !m.compare_exchange_weak(cur, v)) {}
}

void GmRerun(GmTicket& k) {
    g_tri_ahead.n = 0; // the re-run may write what the preparations read
    g_gm_stats.reruns++;
    static double last_verdict = 0; // the listener's time of the verdict re-run last
    if (k.miss_at > 0 && k.miss_at != last_verdict) {
        last_verdict = k.miss_at;
        const uint64_t us = (uint64_t)std::max(0.0, (CFAbsoluteTimeGetCurrent() - k.miss_at) * 1e6);
        g_gm_stats.rerun_wait_us += us;
        GmStatMax(g_gm_stats.rerun_wait_max_us, us);
    }
    if (!S.hung && k.rec && k.slot.buf && !k.failed) {
        GmReadSlot(k.slot, &k.res); // the fast run's probe: its unmapped pages
        k.have_res = true;
        k.rerun = true;
        std::vector<std::pair<uint64_t, uint64_t>> stores;
        k.ran = GmRunSync(true, *k.rec, k.pso, k.tg, k.slot, &k.res, &k.textures, &stores);
        if (k.ran) {
            GmInvalidateOutside(k.res, k.pred.get());
            GmQueueStores(stores, k.encoded_at); // it runs in the original's place (before 2t)
        }
    }
    if (k.miss_at > 0)
        GmStatMax(g_gm_stats.rerun_chain_max_us, (uint64_t)std::max(0.0, (CFAbsoluteTimeGetCurrent() - k.miss_at) * 1e6));
    GmSignal(2 * k.t);
    k.state.store(kGmFinal, std::memory_order_release);
    GmNotify();
}

void GmFinish(GmTicket& k) {
    if (k.counts_stores) k.counts_stores = false, S.store_tickets--;
    if (k.slot.buf) {
        if (!k.have_res) GmReadSlot(k.slot, &k.res);
        if (k.failed) {
            NoteSkip(SkipReason::GmCmdFailed);
            RLog("guestmem", "%s CS 0x%llx skipped: its command buffer failed", k.rec->queue,
                 (unsigned long long)k.rec->cs->code_addr);
        } else if (k.pass_failed && !k.rerun) {
            // its binding failed after the probe ran (EncodeCs counted it as skipped): what the
            // slot reports is not the pass's, nothing is learned from it
            g_gm_stats.pass_failed++;
        } else if (k.rerun ? k.ran : k.res.gate == 1) {
            GmAfterPass(*k.rec, k.res, k.pred.get());
        } else if (!k.rerun) {
            // refused for a status (GmRunSync logs and counts its own skips)
            g_gm_stats.refused++;
            const bool status = k.res.gate == 2 && (k.res.why & kGmWhyStatus);
            NoteSkip(status ? SkipReason::GmStatus : SkipReason::GmIndirectSize);
            if (status)
                RLog("guestmem", "%s CS 0x%llx skipped: it accesses guest memory through %s", k.rec->queue,
                     (unsigned long long)k.rec->cs->code_addr, GuestStatusText(k.res.status).c_str());
            else
                RLog("guestmem", "%s CS 0x%llx skipped: its indirect dispatch size cannot be read", k.rec->queue,
                     (unsigned long long)k.rec->cs->code_addr);
        }
        if (!k.failed) GmReleaseSlot(k.slot); // a failed command buffer may have left it dirty
    }
    if (k.rec) {
        PutDispatchRec(k.rec);
        k.rec = nullptr;
    }
}

void GmService() {
    if (g_gmem.servicing) return;
    g_gmem.servicing = true;
    // Taken with acquire: the listener stores the missed tickets' states, then miss (release).
    // A plain store could land after the listener's and still read the states from before, so
    // the miss was cleared and never serviced (the CP then waited for it until the watchdog:
    // "the CP waited 4000 ms for guest memory dispatch 68267 (final up to 68250)").
    g_gms.miss.exchange(false, std::memory_order_acq_rel);
    if (g_gms.released.load(std::memory_order_acquire)) { // given up on (GmGiveUp)
        static bool logged = false;
        if (!logged) logged = true, GmLogState();
        GmReleaseAll();
    }
    while (!g_gmem.tickets.empty()) {
        std::shared_ptr<GmTicket> k = g_gmem.tickets.front();
        const int st = k->state.load(std::memory_order_acquire);
        if (st == kGmMiss) {
            GmRerun(*k);
            continue;
        }
        if (st != kGmFinal) break;
        g_gmem.tickets.pop_front();
        GmSignal(2 * k->t); // (final: its result is; a chain may end with it after a re-run)
        GmFinish(*k);
    }
    g_gmem.servicing = false;
}

// CP thread: the fast path for a guest memory dispatch whose shader has a prediction.
// Opt-in: PS4_GNM_GUEST_MEMORY_FAST=1. By default every guest memory dispatch takes the sync path
// (waited for): in U4 soak runs the fast path showed anomalies the sync path did not (a guest
// indirect call through a non-code pointer, a ticket stall, a GPU memory blow-up; 3 in about 35
// runs against 0 in about 30 sync / base runs), not yet explained. PS4_GNM_GUEST_MEMORY_SYNC=1
// forces the sync path even with the fast path requested (A/B runs).
void GmPlan(DispatchRec& r) {
    static const bool sync_only = [] {
        const char* fast = getenv("PS4_GNM_GUEST_MEMORY_FAST");
        const char* sync = getenv("PS4_GNM_GUEST_MEMORY_SYNC");
        return !(fast && fast[0] == '1') || (sync && sync[0] == '1');
    }();
    if (sync_only || cap::g_pass || !g_gms.ev) return;
    // Sampled images only: a re-run binds the textures the dispatch bound (their uploads ran
    // before it). Storage and depth images have effects after the pass on the CPU side
    // (SyncStorageToDepth, depth companions) that a later re-run could not redo in place.
    char key[64];
    uint32_t storage = 0, depth = 0;
    for (const gcn_image_binding& ib : r.cs->imgs) storage += ib.is_storage, depth += ib.is_depth;
    if (storage || depth) {
        snprintf(key, sizeof(key), "guestmem-sync-img-%llx", (unsigned long long)r.cs->code_addr);
        RLog(key, "%s CS 0x%llx: guest memory dispatch waited for (the shader has %u storage, %u depth images)",
             r.queue, (unsigned long long)r.cs->code_addr, storage, depth);
        return;
    }
    std::shared_ptr<const GmPages> pred = GmPredict(r.cs->uid);
    if (!pred) return; // its first dispatch
    if (pred->size() > kGmMaxPredicted) {
        snprintf(key, sizeof(key), "guestmem-sync-big-%llx", (unsigned long long)r.cs->code_addr);
        RLog(key, "%s CS 0x%llx: guest memory dispatch waited for (it wrote more than %u MiB)", r.queue,
             (unsigned long long)r.cs->code_addr, kGmMaxPredicted);
        return;
    }
    r.gm_ticket = g_gms.issued.fetch_add(1, std::memory_order_relaxed) + 1;
    r.gm_pred = pred;
    g_gm_cp.pending.push_back(r.gm_ticket);
}
} // namespace

namespace {
// A compute pipeline CsVariantFallback had built in the background (encoder thread), nil if none.
id<MTLComputePipelineState> TakeBgComputePso(uint64_t uid) {
    std::lock_guard<std::mutex> lk(S.async_mu);
    auto it = S.cs_pipes_bg.find(uid);
    if (it == S.cs_pipes_bg.end()) return nil;
    id<MTLComputePipelineState> pso = it->second;
    S.cs_pipes_bg.erase(it);
    return pso;
}

// Builds a kernel's compute pipeline off the encoder thread once its library compiled, as
// DispatchEncode would (same descriptor, archive and library store), and marks it ready.
void StartComputePsoAsync(Shader* cs, uint64_t wg) {
    if (cs->bg_pso_started) return;
    cs->bg_pso_started = true;
    const std::shared_ptr<ps4gnm_kernels::Job> kjob = cs->kjob;
    const uint64_t uid = cs->uid, msl_hash = cs->msl_hash;
    const ps4gnm_guest::Pipeline guest = GuestPipeline('c', cs, nullptr, &wg, sizeof(wg));
    NoteGuestPipeline(guest);
    const ps4gnm_guest::Id guest_id = guest.id;
    const bool store = cs->lib_stage == ps4gnm_lib_store::kKernel;
    const ps4gnm_lib_store::Key lib_key = cs->lib_key;
    dispatch_async(dispatch_get_global_queue(QOS_CLASS_USER_INITIATED, 0), ^{
        id<MTLFunction> fn = kjob->Wait();
        if (!fn) { // the encoder reports it when the dispatch that needs it comes
            cs->bg_pso_failed.store(true, std::memory_order_release);
            return;
        }
        MTLComputePipelineDescriptor* cpd = [MTLComputePipelineDescriptor new];
        cpd.computeFunction = fn;
        if (wg > 0 && wg <= 1024) cpd.maxTotalThreadsPerThreadgroup = (NSUInteger)wg;
        cpd.label = [NSString stringWithFormat:@"cs %016llx", (unsigned long long)msl_hash];
        const uint64_t ck[2] = {msl_hash, wg};
        const uint64_t cstable = Fnv(ck, sizeof(ck), 0x5ca1ab1e5ca1ab1eull);
        ps4gnm_pso_archive::Attach(cpd);
        if (!ps4gnm_pso_archive::Contains(cstable)) g_compile.live_compute++;
        ps4gnm_compile::Begin();
        [S.dev newComputePipelineStateWithDescriptor:cpd
                                             options:MTLPipelineOptionNone
                                   completionHandler:^(id<MTLComputePipelineState> pso,
                                                       MTLComputePipelineReflection*, NSError*) {
                                       ps4gnm_compile::End();
                                       if (!pso) {
                                           cs->bg_pso_failed.store(true, std::memory_order_release);
                                           return;
                                       }
                                       if (!ps4gnm_pso_archive::Contains(cstable)) ps4gnm_pso_archive::Add(cstable, cpd);
                                       const uint64_t rk[2] = {msl_hash, wg};
                                       RecordPipelineState(rk, sizeof(rk));
                                       g_guest.SetFailed(guest_id, false);
                                       if (store && !ps4gnm_lib_store::Has(lib_key))
                                           ps4gnm_lib_store::StoreCompute(lib_key, cpd);
                                       {
                                           std::lock_guard<std::mutex> lk(S.async_mu);
                                           S.cs_pipes_bg[uid] = pso;
                                       }
                                       cs->pso_ready.store(true, std::memory_order_release);
                                   }];
    });
}

// A dispatch whose permutation `cs` was translated for T#s that no built permutation of its
// program has a variant for (resource_patching_pass.cpp LowerImageVariants: stale per-light T#s
// in The Order: 1886's lighting kernel; each new permutation's Metal pipeline took 1.5-13 s on
// the encoder) runs on a built permutation with those image slots unbound while cs's pipeline
// builds in the background: it reads zeros there instead of the draw's T#. Which slots the
// hardware reads depends on GPU data, so a slot the dispatch does read samples 0 for those
// dispatches. Returns that permutation, with its flattened user data in S.flat_scratch[2] and
// S.flat_reads[2]; nullptr: cs runs (the encoder waits for its pipeline, as before).
Shader* CsVariantFallback(Shader* cs, const gcn_runtime_info& rt, const uint32_t ud[16]) {
    if (!S.async_compile || !cs->kjob || cs->pso_ready.load(std::memory_order_acquire) ||
        cs->bg_pso_failed.load(std::memory_order_acquire))
        return nullptr;
    auto it = S.shaders.find(cs->key);
    if (it == S.shaders.end()) return nullptr;
    static std::vector<uint32_t>& flat = *new std::vector<uint32_t>;
    static std::vector<std::array<uint64_t, 2>>& reads = *new std::vector<std::array<uint64_t, 2>>;
    for (Shader* p : it->second) {
        if (p == cs || !p->pso_ready.load(std::memory_order_acquire)) continue;
        BuildFlat(p, ud, &flat, &reads);
        const uint32_t unbound = GmCpGuarded([&](gcn_read_guest_fn read) {
            return gcn_shader_fit_unbinding_variant_misses(p->sh, ud, flat.data(), flat.size(), &rt, read, S.ctx);
        });
        if (!unbound) continue;
        const uint64_t wg = (uint64_t)std::max(1u, rt.cs.workgroup_size[0]) * std::max(1u, rt.cs.workgroup_size[1]) *
                            std::max(1u, rt.cs.workgroup_size[2]);
        StartComputePsoAsync(cs, wg);
        char key[64];
        snprintf(key, sizeof(key), "cs-variant-fallback-%llx", (unsigned long long)cs->code_addr);
        RLog(key, "CS 0x%llx: dispatch runs on a built permutation with %u image slot(s) unbound while the "
             "permutation for its T#s compiles", (unsigned long long)cs->code_addr, unbound);
        S.flat_scratch[2].swap(flat);
        S.flat_reads[2].swap(reads);
        S.flat_from[2] = nullptr;
        return p;
    }
    return nullptr;
}
} // namespace

// ---- PS4_GNM_FILL_HLE: a small "replicate fill" compute kernel whose result the CP works out too ----
// Program hash 0x50784801: for each thread i of one row of 64-thread groups below ctl[0], user
// SGPR 6 (dword 6 of the flattened user data) and the destination's dwords:
//   dst[i] = src[i % ctl[1]]   (0 past the source)
// A title refills its small resource tables with it every frame and the CP reads them (the
// flattened user data of the draws after it): the GPU's write could only reach the CP through a
// drain (ResolveFlatHazards). The GPU still does the fill, at its place among the GPU's work, so
// whatever else reads the destination there is not affected; the CP lays the values over its own
// reads from the dispatch on (GnmKnownWrites), so it needs no drain. Not known to the CP, and then
// a GPU write like any other: an indirect dispatch, more than one row of groups, another group
// size, a fill over 64 KiB, a zero modulus, buffers that are not plain dword buffers, a control or
// source range overlapping the destination, and a control or source that pending GPU work writes.
// PS4_GNM_FILL_HLE=1: the first kFillChecks fills are only compared with the GPU's result; from then
// on the CP uses the values if all matched. One fill in kFillCheckEvery is compared later too.
// PS4_GNM_FILL_HLE=2: from the start. PS4_GNM_FILL_HLE=3 (debug): nothing is done with the values,
// but what mode 1 would have used for the draws and dispatches is compared with what they do use.
namespace {
constexpr uint64_t kFillHash = 0x50784801;
constexpr uint32_t kFillMaxBytes = 64 * 1024, kFillChecks = 128, kFillCheckEvery = 16;
std::atomic<int> g_fill_state{0};   // 0 checking, 1 the CP uses the values, -1 it does not
std::atomic<uint32_t> g_fill_checked{0}, g_fill_ok{0};
std::atomic<uint64_t> g_fill_known{0}, g_fill_checks{0}, g_fill_refused{0}, g_fill_drains{0}; // per stats window
thread_local std::function<void()> t_fill_check; // the check of the dispatch just handed to the encoder
// How often each destination was filled so far (a check runs on another thread, after the GPU).
std::mutex g_fill_mu;
std::unordered_map<uint64_t, uint64_t>& g_fill_numbers = *new std::unordered_map<uint64_t, uint64_t>;
uint64_t NextFill(uint64_t dst) {
    std::lock_guard<std::mutex> lk(g_fill_mu);
    return ++g_fill_numbers[dst];
}
uint64_t LastFill(uint64_t dst) {
    std::lock_guard<std::mutex> lk(g_fill_mu);
    const auto it = g_fill_numbers.find(dst);
    return it == g_fill_numbers.end() ? 0 : it->second;
}
} // namespace

static int FillHleMode() {
    static const int mode = [] {
        const char* v = getenv("PS4_GNM_FILL_HLE");
        return v ? atoi(v) : 0;
    }();
    return mode;
}

std::string TakeFillCensus() {
    char out[800];
    if (g_fill_check) {
        FillCheckStats& f = g_fill_stats;
        snprintf(out, sizeof(out), "check: known %llu, not known %llu; draws and dispatches that read a pending fill's table %llu: read "
                                   "again anyway %llu, the CP's values right %llu, wrong %llu (%llu of them not read again); GPU "
                                   "drains for fills alone %llu, for others too %llu; CPU index reads before the GPU wrote them "
                                   "without those %llu (fills checked since the start: %u, right: %u)",
                 (unsigned long long)g_fill_known.exchange(0), (unsigned long long)g_fill_refused.exchange(0),
                 (unsigned long long)f.seen.exchange(0), (unsigned long long)f.again.exchange(0),
                 (unsigned long long)f.right.exchange(0), (unsigned long long)f.wrong.exchange(0),
                 (unsigned long long)f.wrong_kept.exchange(0), (unsigned long long)f.drains_fill.exchange(0),
                 (unsigned long long)f.drains_both.exchange(0), (unsigned long long)f.indices.exchange(0), g_fill_checked.load(),
                 g_fill_ok.load());
        return out;
    }
    snprintf(out, sizeof(out), "result used by the CP %llu, only checked %llu, not known %llu, encoder drains %llu (checks since the start: %u, right: %u)",
             (unsigned long long)g_fill_known.exchange(0), (unsigned long long)g_fill_checks.exchange(0),
             (unsigned long long)g_fill_refused.exchange(0), (unsigned long long)g_fill_drains.exchange(0),
             g_fill_checked.load(), g_fill_ok.load());
    return out;
}

// CP thread, for a dispatch about to be queued: what it writes, noted in g_known_writes, or null.
// Where its result is to be checked, t_fill_check is set: run it after the dispatch is queued.
static std::shared_ptr<GnmKnownWrites::Write> KnownFill(GuestContext* ctx, const Shader* cs, const std::vector<uint32_t>& flat,
                                                        const uint32_t* regs, uint32_t dim_x, uint32_t dim_y, uint32_t dim_z,
                                                        uint64_t indirect_addr) {
    const int mode = FillHleMode();
    if (!mode || cs->info.pgm_hash != kFillHash || g_fill_state.load() < 0) return nullptr;
    const auto refuse = [&](const char* why) -> std::shared_ptr<GnmKnownWrites::Write> {
        g_fill_refused.fetch_add(1, std::memory_order_relaxed);
        static std::atomic<uint32_t> logged{0};
        if (logged.fetch_add(1, std::memory_order_relaxed) < 12)
            fprintf(stderr, "[gnm-draw] fill kernel left to the GPU: %s (%u x %u x %u groups)\n", why, dim_x, dim_y, dim_z);
        return nullptr;
    };
    if (indirect_addr || dim_y != 1 || dim_z != 1 || !dim_x || dim_x > 4096 || (regs[0x2E07] & 0xFFFF) != 64 ||
        (regs[0x2E08] & 0xFFFF) != 1 || (regs[0x2E09] & 0xFFFF) != 1)
        return refuse("not one row of 64-thread groups");
    gcn_buffer_desc in[2]{}, dst{};
    uint32_t in_slot[2] = {~0u, ~0u}, n_in = 0, n_out = 0;
    for (uint32_t i = 0; i < cs->bufs.size(); ++i) {
        const gcn_buffer_binding& b = cs->bufs[i];
        if (b.type != GCN_BUFFER_GUEST) continue;
        uint32_t v[4];
        gcn_buffer_desc d{};
        if (!gcn_shader_fetch_buffer_sharp(cs->sh, i, flat.data(), cs->code_addr, v)) return refuse("null buffer");
        gcn_decode_buffer(v, &d);
        // (the ranges the fill touches are checked below; a V# may describe a whole heap)
        // (the stride of the control buffer, the first one read, does not matter: only dwords 0 and 1 are read)
        const bool stride_ok = d.stride == 0 || d.stride == 4 || (!b.is_written && b.buffer_slot == 0);
        if (!d.valid || d.swizzle_enable || d.add_tid_enable || !stride_ok || (d.base_address & 3) || !d.size_bytes) {
            static std::atomic<uint32_t> vlogged{0};
            if (vlogged.fetch_add(1, std::memory_order_relaxed) < 8)
                fprintf(stderr, "[gnm-draw] fill kernel: buffer %u (%s) base 0x%llx size 0x%x stride %u records %u valid %d "
                                "swizzle %d tid %d (V# %08x %08x %08x %08x)\n",
                        i, b.is_written ? "written" : "read", (unsigned long long)d.base_address, d.size_bytes, d.stride,
                        d.num_records, (int)d.valid, (int)d.swizzle_enable, (int)d.add_tid_enable, v[0], v[1], v[2], v[3]);
            return refuse("a buffer that is not plain dwords");
        }
        if (b.is_written) {
            if (n_out++) return refuse("two written buffers");
            dst = d;
        } else {
            if (n_in == 2) return refuse("three read buffers");
            in[n_in] = d;
            in_slot[n_in++] = b.buffer_slot;
        }
    }
    if (n_in != 2 || n_out != 1) return refuse("not two read buffers and one written");
    if (in_slot[0] > in_slot[1]) std::swap(in[0], in[1]);
    const gcn_buffer_desc& ctl = in[0];
    const gcn_buffer_desc& src = in[1];
    if (!GuestRangeOk(ctl.base_address, std::min<uint64_t>(ctl.size_bytes, 8))) return refuse("control not mapped");
    const auto* mem = (const uint8_t*)ctx->mem_base;
    const auto rd = [&](uint64_t a) { return __atomic_load_n((const uint32_t*)(mem + a), __ATOMIC_RELAXED); };
    const uint32_t c0 = ctl.size_bytes >= 4 ? rd(ctl.base_address) : 0;
    const uint32_t c1 = ctl.size_bytes >= 8 ? rd(ctl.base_address + 4) : 0;
    const uint32_t ud6 = flat.size() > 6 ? flat[6] : 0;
    const uint64_t n = std::min<uint64_t>({c0, ud6, (uint64_t)dim_x * 64, dst.size_bytes / 4});
    if (!c1 || !n || n * 4 > kFillMaxBytes) return refuse(!c1 ? "zero modulus" : !n ? "empty fill" : "over 64 KiB");
    const uint64_t fill = NextFill(dst.base_address); // also if it is refused below
    const uint64_t src_dw = src.size_bytes / 4, dst_bytes = n * 4;
    const uint64_t src_used = std::min<uint64_t>(src.size_bytes, (uint64_t)c1 * 4);
    const auto overlap = [](uint64_t a, uint64_t an, uint64_t b, uint64_t bn) { return a < b + bn && b < a + an; };
    if (overlap(ctl.base_address, 8, dst.base_address, dst_bytes) ||
        overlap(src.base_address, src_used, dst.base_address, dst_bytes))
        return refuse("a source overlaps the destination");
    if (!GuestRangeOk(src.base_address, src_used) || !GuestRangeOk(dst.base_address, dst_bytes))
        return refuse("source or destination not mapped");
    // No GPU work that is queued, encoded or in flight may write the control or the source: where
    // the CP knows that without the encoder (IndirectRecordSettled), nothing waits.
    if (!(IndirectRecordSettled(ctl.base_address, 8) && IndirectRecordSettled(src.base_address, (uint32_t)src_used))) {
        bool pending = false;
        encq::Run([&] {
            PruneCompletedWrites();
            pending = OverlapsPendingWrite(ctl.base_address, 8) || OverlapsPendingWrite(src.base_address, src_used);
        });
        GmCpPrune();
        g_fill_drains.fetch_add(1, std::memory_order_relaxed);
        if (pending || !g_gm_cp.pending.empty()) return refuse("pending GPU writes");
    }
    std::vector<uint32_t> words(n);
    for (uint64_t i = 0; i < n; ++i) {
        const uint64_t k = i % c1;
        words[i] = k < src_dw ? rd(src.base_address + k * 4) : 0;
    }
    const bool check_only = mode != 2 && g_fill_state.load() == 0;
    static uint64_t n_fills = 0; // CP thread
    if (check_only || n_fills++ % kFillCheckEvery == 0) {
        g_fill_checks.fetch_add(check_only, std::memory_order_relaxed);
        t_fill_check = [w = words, at = dst.base_address, fill] {
            std::vector<uint32_t> got(w.size());
            if (!ReadGuest(S.ctx, at, got.data(), got.size() * 4)) return;
            if (LastFill(at) != fill) return; // filled again since (several times a frame): not this fill's result
            const bool ok = memcmp(got.data(), w.data(), got.size() * 4) == 0;
            const uint32_t right = g_fill_ok.fetch_add(ok) + ok, checked = g_fill_checked.fetch_add(1) + 1;
            if (!ok && checked - right <= 8) {
                size_t i = 0;
                while (i < got.size() && got[i] == w[i]) ++i;
                fprintf(stderr, "[gnm-draw] fill check %u: 0x%llx+0x%zx: dword %zu is 0x%x, the formula gives 0x%x\n", checked,
                        (unsigned long long)at, got.size() * 4, i, got[i], w[i]);
            }
            if (checked == kFillChecks && g_fill_state.load() == 0) {
                const int st = right == checked ? 1 : -1;
                g_fill_state.store(st);
                fprintf(stderr, "[gnm-draw] fill kernel 0x%llx: %u of %u checks right: %s\n", (unsigned long long)kFillHash, right,
                        checked, st > 0 ? "the CP uses its results from now on" : "left to the GPU");
            }
        };
        if (check_only) return nullptr;
    }
    g_fill_known.fetch_add(1, std::memory_order_relaxed);
    return g_known_writes.Note(dst.base_address, std::move(words));
}

// PS4_GNM_WORK_CENSUS=1 (debug): the compute programs dispatched most, every 300 presents.
static const bool g_work_census_on = getenv("PS4_GNM_WORK_CENSUS") != nullptr;
namespace {
struct DispatchCensus {
    uint64_t n = 0, groups = 0, indirect = 0, async_ring = 0;
    uint32_t x = 0, y = 0, z = 0; // of the last one
};
std::mutex g_census_mu;
std::unordered_map<uint64_t, DispatchCensus>& g_census = *new std::unordered_map<uint64_t, DispatchCensus>;
} // namespace

static void NoteDispatchCensus(uint64_t hash, uint32_t x, uint32_t y, uint32_t z, uint64_t indirect, int queue_kind) {
    std::lock_guard<std::mutex> lk(g_census_mu);
    DispatchCensus& c = g_census[hash];
    c.n++;
    if (indirect) c.indirect++;
    else c.groups += (uint64_t)x * y * z, c.x = x, c.y = y, c.z = z;
    if (queue_kind == kQueueCompute) c.async_ring++;
}

void PrintDispatchCensus(double frames) {
    if (!g_work_census_on) return;
    std::lock_guard<std::mutex> lk(g_census_mu);
    std::vector<std::pair<uint64_t, DispatchCensus>> v(g_census.begin(), g_census.end());
    std::sort(v.begin(), v.end(), [](const auto& a, const auto& b) { return a.second.n > b.second.n; });
    uint64_t total = 0;
    for (const auto& e : v) total += e.second.n;
    fprintf(stderr, "[gnm-draw] dispatches per frame by program (%.1f in all, %zu programs):\n", total / frames, v.size());
    for (size_t i = 0; i < v.size() && i < 14; ++i) {
        const DispatchCensus& c = v[i].second;
        fprintf(stderr, "[gnm-draw]   program 0x%llx: %.1f (%.1f indirect, %.1f on a compute ring), %.0f groups, last %u x %u x %u\n",
                (unsigned long long)v[i].first, c.n / frames, c.indirect / frames, c.async_ring / frames,
                c.groups / frames, c.x, c.y, c.z);
    }
    g_census.clear();
}

void Dispatch(GuestContext* ctx, const uint32_t* regs, uint32_t dim_x, uint32_t dim_y, uint32_t dim_z,
              uint64_t indirect_addr, const char* queue, int queue_kind) {
    if (!Init(ctx) || S.hung) return;
    GmCpQueue(queue_kind);
    // a dispatch reads guest memory on the CPU (the translation of a new shader specializes on
    // sharps it reads, the permutation choice, resource tables, sampled textures): after the
    // tickets its queue synchronized with
    GmCpOrder();
    @autoreleasepool {
        if (!indirect_addr && (dim_x == 0 || dim_y == 0 || dim_z == 0)) return;
        cap::CpScope cap_scope("dispatch", queue, queue, regs);
        if (cap::g_pass) cap::NoteDispatch(dim_x, dim_y, dim_z, indirect_addr);
        std::unique_ptr<DispatchRec, RecPool<DispatchRec>::Back> rp(g_dispatch_recs.Get(), {&g_dispatch_recs});
        DispatchRec& r = *rp;
        TableReadCp table_read; // before anything here reads guest memory
        const KnownReads known_reads;
        r.table_snap = TableReadBegin();
        gcn_runtime_info& rt = r.rt;
        gcn_runtime_info_from_regs(regs, 0x10000, GCN_HW_CS, GCN_SW_COMPUTE, &S.profile, &rt);
        uint64_t& addr = r.addr;
        uint32_t* const ud = r.ud;
        gcn_stage_from_regs(regs, 0x10000, GCN_HW_CS, &addr, ud);
        DrainAsyncCompiles();
        Shader* cs = GetShader(GCN_HW_CS, GCN_SW_COMPUTE, rt, addr, ud);
        if (!cs) {
            NoteSkip(SkipReason::CsUnavailable);
            RLog("skip-cs", "%s dispatch skipped: CS 0x%llx unavailable", queue, (unsigned long long)addr);
            return;
        }
        if (Shader* fb = CsVariantFallback(cs, rt, ud)) cs = fb;
        else StageFlat(2, cs, ud);
        if (cap::g_pass) cap::NoteStage("cs", cs, ud);
        TakeFlat(2, &r.flat, &r.reads);
        DecodeStageImages(cs, r.flat, &r.img);
        r.cs = cs;
        if (g_work_census_on) NoteDispatchCensus(cs->info.pgm_hash, dim_x, dim_y, dim_z, indirect_addr, queue_kind);
        // before its own writes are noted as queued below
        t_fill_check = nullptr;
        if (g_fill_check) r.check = TakeFillCheck({cs, nullptr}, {ud, nullptr}, {&r.reads, nullptr}, false);
        r.known = KnownFill(ctx, cs, r.flat, regs, dim_x, dim_y, dim_z, indirect_addr);
        r.known_only_checked = g_fill_check && r.known;
        // PS4_GNM_INDIRECT_CPU_FINAL: the buffers this dispatch writes, before the encoder notes
        // them (IndirectRecordFinal's page check runs on this thread meanwhile)
        static const bool mark_pages = getenv("PS4_GNM_INDIRECT_CPU_FINAL") != nullptr;
        if (mark_pages && r.known && !r.known_only_checked)
            MarkGpuPages(r.known->addr, r.known->Bytes());
        else if (mark_pages)
            for (uint32_t i = 0; i < cs->bufs.size(); ++i) {
                uint32_t v[4];
                gcn_buffer_desc d{};
                if (!cs->bufs[i].is_written || !gcn_shader_fetch_buffer_sharp(cs->sh, i, r.flat.data(), cs->code_addr, v))
                    continue;
                gcn_decode_buffer(v, &d);
                if (d.base_address && d.size_bytes) MarkGpuPages(d.base_address, d.size_bytes);
            }
        r.dim_x = dim_x;
        r.dim_y = dim_y;
        r.dim_z = dim_z;
        r.indirect_addr = indirect_addr;
        r.queue = queue;
        r.queue_kind = queue_kind;
        r.ring = queue_kind == kQueueCompute ? g_cp_ring : -1;
        r.regs.Capture(regs);
        if (cs->kjob && !cs->kjob->Done()) S.kernels_open.push_back(cs->kjob);
        const bool guest_memory = cs->info.uses_guest_memory;
        if (guest_memory) GmPlan(r);
        const bool cp_waits = guest_memory && !r.gm_ticket;
        auto job = [rec = rp.release()] {
            DispatchRec* p = rec;
            const auto known = rec->known;
            DispatchEncode(p); // a guest memory ticket may keep the record
            if (known) known->seq.store(OpenSeqMax(), std::memory_order_release); // (also where it was skipped)
            if (!p) return;
            if (p->gm_ticket) GmConsumeEmpty(p->gm_ticket);
            g_dispatch_recs.Put(p);
        };
        // A guest memory dispatch may write any guest memory. Sync path: the CP goes on (and
        // reads resource tables for the next draws) once it ran. Fast path: the CP goes on; it
        // waits for the result before it reads guest memory for work ordered after it (GmCpOrder).
        table_read.armed = false; // DispatchEncode ends it
        if (cp_waits) encq::Run(job);
        else encq::Defer(std::move(job));
        if (t_fill_check) AfterGpu(std::exchange(t_fill_check, nullptr), queue_kind);
    }
}

// End of a command stream run (CP thread): waits for the kernels its dispatches still compile.
// Within the run the CP thread went on while they compiled in parallel; it does not go on into
// the next submission, so it never gets further ahead of the encoder (and of the GPU's writes to
// guest memory, which the CP reads for resource tables) than without background kernels.
// Measured without this: in a TLOU loading burst the CP ran seconds ahead and met twice the
// shader permutations.
void WaitKernelCompiles() {
    if (S.kernels_open.empty()) return;
    double total = 0;
    for (auto& j : S.kernels_open) {
        double w = 0;
        j->Wait(&w);
        total += w;
    }
    S.kernels_open.clear();
    if (total > 0) {
        g_compile.kernel_cp_wait.Add(total);
        g_hitch.kernel_wait_ms += total;
        g_hitch.kernel_waits++;
    }
}

// Where encoded work stands on Main and Upload (serials and command counts): preparation for an
// asynchronous compute job that encoded something there sends the job to Main.
struct MainMark {
    uint64_t v[4];
    static MainMark Now() {
        return {{S.be->EncoderSerialOf(GnmCmdTarget::Main), S.be->EncoderSerialOf(GnmCmdTarget::Upload),
                 S.be->CommandsOf(GnmCmdTarget::Main), S.be->CommandsOf(GnmCmdTarget::Upload)}};
    }
    bool operator!=(const MainMark& o) const { return memcmp(v, o.v, sizeof(v)) != 0; }
};

// Copy only the written regions. Binding the whole destination V# for a translated
// dispatch would mark unrelated render targets in the same heap as guest-written.
static bool TryHleBufferCopy(const DispatchRec& r, bool async_route) {
    const Shader& cs = *r.cs;
    CopyShaderBuffers buffers{};
    if (!MatchCopyShader(cs.info.pgm_hash, r.dim_x, r.dim_y, r.dim_z, r.indirect_addr, cs.bufs.data(), cs.bufs.size(),
                         [&](uint32_t index, gcn_buffer_desc& desc) {
                             uint32_t v[4];
                             if (!gcn_shader_fetch_buffer_sharp(cs.sh, index, r.flat.data(), cs.code_addr, v))
                                 return false;
                             gcn_decode_buffer(v, &desc);
                             return true;
                         }, buffers))
        return false;

    const auto& src = buffers.source;
    const auto& dst = buffers.destination;
    const uint64_t ctl_bytes = static_cast<uint64_t>(r.dim_x) * sizeof(CopyShaderControl);
    if (!GuestRangeOk(buffers.control.base_address, ctl_bytes)) return false;
    const auto* ctl = reinterpret_cast<const CopyShaderControl*>(S.ctx->mem_base + buffers.control.base_address);

    struct CopyRange { uint64_t src_off, dst_off, size; };
    static std::vector<CopyRange> copies;
    copies.clear();
    for (uint32_t i = 0; i < r.dim_x; ++i) {
        const uint64_t src_off = static_cast<uint64_t>(ctl[i].src_idx) * src.stride;
        const uint64_t dst_off = static_cast<uint64_t>(ctl[i].dst_idx) * dst.stride;
        if (src_off >= src.size_bytes || dst_off >= dst.size_bytes) continue;
        const uint64_t count = static_cast<uint64_t>(ctl[i].end) + 1;
        const uint64_t size = std::min({count * src.stride, src.size_bytes - src_off, dst.size_bytes - dst_off}) & ~3ull;
        if (!GuestRangeOk(src.base_address + src_off, size) || !GuestRangeOk(dst.base_address + dst_off, size))
            continue;
        copies.push_back({src_off, dst_off, size});
    }
    if (copies.empty()) return false;

    // Prepare every batch before queueing work. If a buffer or arena allocation
    // fails, the regular dispatch can still run the entire shader once.
    struct PreparedBatch {
        DeferredHleCopyBatch copy;
        uint64_t dst_addr, dst_size;
    };
    static std::vector<PreparedBatch> prepared;
    constexpr uint64_t kMaxMerge = 64u * 1024u;
    for (size_t start = 0; start < copies.size();) {
        size_t end = start + 1;
        uint64_t src_min = copies[start].src_off, src_max = src_min + copies[start].size;
        uint64_t dst_min = copies[start].dst_off, dst_max = dst_min + copies[start].size;
        for (; end < copies.size(); ++end) {
            const CopyRange& c = copies[end];
            const uint64_t next_src_min = std::min(src_min, c.src_off);
            const uint64_t next_src_max = std::max(src_max, c.src_off + c.size);
            const uint64_t next_dst_min = std::min(dst_min, c.dst_off);
            const uint64_t next_dst_max = std::max(dst_max, c.dst_off + c.size);
            if (next_src_max - next_src_min > kMaxMerge || next_dst_max - next_dst_min > kMaxMerge) break;
            src_min = next_src_min;
            src_max = next_src_max;
            dst_min = next_dst_min;
            dst_max = next_dst_max;
        }

        DeferredHleCopyBatch batch;
        batch.num_regions = static_cast<uint32_t>(end - start);
        const uint64_t src_addr = src.base_address + src_min, dst_addr = dst.base_address + dst_min;
        const uint64_t src_size = src_max - src_min, dst_size = dst_max - dst_min;
        void* regions = nullptr;
        if (!GuestBuffer(src_addr, src_size, GuestAccess::Read, &batch.sb, &batch.soff) ||
            !GuestBuffer(dst_addr, dst_size, GuestAccess::Write, &batch.db, &batch.doff) ||
            !S.arena.Alloc(S.dev, static_cast<size_t>(batch.num_regions) * sizeof(HleCopyRegion), 16,
                           &batch.regions_buf, &batch.regions_off, &regions)) {
            prepared.clear();
            RLog("hle-copy-buffer", "copy shader buffers unavailable; running the translated dispatch");
            return false;
        }
        auto* out = static_cast<HleCopyRegion*>(regions);
        for (size_t i = start; i < end; ++i) {
            const CopyRange& c = copies[i];
            const uint32_t dw = static_cast<uint32_t>(c.size >> 2);
            out[i - start] = {static_cast<uint32_t>((c.src_off - src_min) >> 2),
                              static_cast<uint32_t>((c.dst_off - dst_min) >> 2), dw, 0};
            batch.max_dwords = std::max(batch.max_dwords, dw);
        }
        prepared.push_back({std::move(batch), dst_addr, dst_size});
        start = end;
    }
    for (auto& batch : prepared) {
        g_deferred_hle_copies.push_back(std::move(batch.copy));
        NoteGpuWrite(batch.dst_addr, batch.dst_size);
    }
    prepared.clear();
    if (async_route) {
        ComputeOnMain(AsyncJoin::Preparation);
        FlushPendingTess();
        FlushDeferredHleCopies();
    } else if (S.be->OpenEncoder() != GnmEncoder::Render && g_pending_tess.empty()) {
        FlushDeferredHleCopies();
    }
    S.n_dispatches++;
    if (cap::g_pass) cap::Encoded(r.indirect_addr);
    S.n_cdisp++;
    LogWork("HLE buffer copy (compute copy shader)");
    return true;
}

// NHL24 fix 42: async-read snapshots (PS4_GNM_NO_ASYNC_SNAPSHOT=1 turns them off). On the console
// an async compute job (NHL 24's SSAO and its temporal filter, Pro mode off) runs in the middle of
// the frame, after the G-buffer and before graphics reuses that memory (the HDR scene is written
// over the normals as a storage image). Here a graphics submission is encoded whole at submit, so
// the job runs after the whole frame and reads what graphics wrote last: dark ice before faceoffs,
// speckle trailing behind players. Surfaces a compute-ring dispatch samples are learned; when a
// graphics dispatch is about to write one of them as a storage image, its contents are copied
// first, and the compute ring reads that copy (one frame late; what it would have read).
// Encoder thread only.
namespace { // the anonymous namespace AsyncSnapRead is declared in
namespace asnap {
const bool g_on = !getenv("PS4_GNM_NO_ASYNC_SNAPSHOT");
struct Entry {
    uint64_t addr = 0;
    uint32_t w = 0, h = 0;
    ImageDesc read;          // how the compute ring reads it
    id<MTLTexture> copy = nil;
    uint64_t taken = 0;      // present index of the copy
    uint64_t last_read = 0;  // present index of the compute ring's last read
    bool valid = false, armed = false, used_logged = false;
};
std::vector<Entry> g_entries;
Entry* Find(uint64_t addr) {
    for (Entry& e : g_entries)
        if (e.addr == addr) return &e;
    return nullptr;
}
bool Eligible(const ImageDesc& img) {
    return !img.pixel.compressed && img.mtl_texture_type == MTLTextureType2D && img.num_levels <= 1 &&
           !img.base_level && img.num_samples <= 1 && img.width >= 256 && img.height >= 128 && img.num_layers <= 1;
}
} // namespace asnap

id<MTLTexture> AsyncSnapRead(const ImageDesc& img) {
    using namespace asnap;
    if (!g_on || !Eligible(img)) return nil;
    Entry* e = Find(img.address);
    if (!e) {
        // surfaces the compute ring stopped reading (another screen) make room
        for (size_t k = 0; k < g_entries.size();)
            if (g_entries[k].last_read + 60 < S.present_idx) {
                if (g_entries[k].copy) OwnTextureDropped(g_entries[k].copy);
                g_entries.erase(g_entries.begin() + k);
            } else {
                ++k;
            }
        if (g_entries.size() >= 16) return nil;
        g_entries.push_back(Entry{img.address, img.width, img.height, img});
        static int n = 0;
        if (n++ < 200)
            fprintf(stderr, "[gnm-asnap] compute ring reads %ux%u surface 0x%llx (fmt %u/%u): copied before graphics "
                            "overwrites it (fix 42)\n",
                    img.width, img.height, (unsigned long long)img.address, img.raw_dfmt, img.raw_nfmt);
        e = &g_entries.back();
    }
    if (e->w != img.width || e->h != img.height) return nil;
    e->read = img;
    e->armed = true;
    e->last_read = S.present_idx;
    if (!e->valid || !e->copy || e->taken + 3 < S.present_idx) return nil;
    if (!e->used_logged) {
        e->used_logged = true;
        fprintf(stderr, "[gnm-asnap] 0x%llx: the compute ring reads the copy (fix 42)\n", (unsigned long long)e->addr);
    }
    return e->copy;
}

// A graphics-queue dispatch about to run: copy the learned surfaces its storage images overwrite.
void AsyncSnapWrite(const Shader* s, const std::vector<uint32_t>& flat) {
    using namespace asnap;
    if (!g_on || g_entries.empty() || !s || !S.be || !BackendHas(kGnmCapCopies, "async snapshot")) return;
    bool open = false;
    for (uint32_t i = 0; i < s->imgs.size(); ++i) {
        if (!s->imgs[i].is_storage) continue;
        ImageDesc scratch;
        const ImageDesc* staged = StageImage(s, flat, i, &scratch);
        if (!staged || !staged->valid) continue;
        const ImageDesc& img = *staged;
        Entry* e = Find(img.address);
        if (!e || !e->armed) continue;
        e->armed = false;
        id<MTLTexture> src = SampledTexture(e->read);
        if (!src || src.textureType != MTLTextureType2D || src.sampleCount > 1 || src.arrayLength > 1 ||
            src.mipmapLevelCount != 1) {
            e->valid = false;
            continue;
        }
        if (!e->copy || e->copy.pixelFormat != src.pixelFormat || e->copy.width != src.width ||
            e->copy.height != src.height) {
            MTLTextureDescriptor* td = [MTLTextureDescriptor texture2DDescriptorWithPixelFormat:src.pixelFormat
                                                                                         width:src.width
                                                                                        height:src.height
                                                                                     mipmapped:NO];
            td.usage = MTLTextureUsageShaderRead;
            td.storageMode = MTLStorageModePrivate;
            if (e->copy) OwnTextureDropped(e->copy);
            e->copy = [S.dev newTextureWithDescriptor:td];
            if (!e->copy) {
                e->valid = false;
                continue;
            }
            OwnTextureMade(e->copy);
        }
        if (!open) {
            EndEncoders();
            EnsureCmd();
            S.be->BeginCopies();
            open = true;
        }
        S.be->CopyTexture(src, e->copy);
        e->valid = true;
        e->taken = S.present_idx;
    }
    if (open) {
        S.be->EndEncoder();
        S.pending = true;
        LogWork("async snapshot");
    }
}
} // namespace

// Before a dispatch: the CMASK of a fast-clear color target that draws rendered into since the
// guest last wrote that CMASK is filled with 0xFF on the GPU when the dispatch reads it, as the
// console's CB would have marked the drawn tiles (the whole slice is marked: tiles no draw touched
// hold the clear color, so a reader that treats them as drawn sees the same pixels). A dispatch
// that writes it (the per-frame CMASK clear) makes it the guest's again.
// NHL 24 (Frostbite) builds the UI coverage mask its final composite uses from the UI target's
// CMASK; left all zero, no UI was ever composited (menus invisible).
static void MaterializeDrawnCmask(const Shader* cs, const std::vector<uint32_t>& flat) {
    if (!cs) return;
    for (uint32_t i = 0; i < cs->bufs.size() && !S.cmask_drawn.empty(); ++i) {
        const gcn_buffer_binding& bb = cs->bufs[i];
        if (bb.type != GCN_BUFFER_GUEST) continue;
        uint32_t v[4];
        gcn_buffer_desc bd{};
        if (!gcn_shader_fetch_buffer_sharp(cs->sh, i, flat.data(), cs->code_addr, v)) continue;
        gcn_decode_buffer(v, &bd);
        if (!bd.base_address || !bd.size_bytes || bd.size_bytes >= 0x80000000u) continue;
        const uint64_t lo = bd.base_address, hi = lo + bd.size_bytes;
        for (auto it = S.cmask_drawn.begin(); it != S.cmask_drawn.end();) {
            const uint64_t a = it->first, n = it->second;
            if (!(lo < a + n && hi > a)) { ++it; continue; }
            if (bb.is_written) { // the guest rewrites it (a clear): drawn state starts over
                it = S.cmask_drawn.erase(it);
                continue;
            }
            if (S.async.in_scope) { ++it; continue; } // not on asynchronous compute
            id<MTLBuffer> mb = nil;
            uint64_t off = 0;
            if (GuestBuffer(a, n, GuestAccess::Write, &mb, &off)) {
                static int logged;
                if (logged < 8) {
                    logged++;
                    fprintf(stderr, "[gnm-cmask] shader 0x%llx reads drawn CMASK 0x%llx (%llu bytes): marked not cleared\n",
                            (unsigned long long)cs->code_addr, (unsigned long long)a, (unsigned long long)n);
                }
                EndEncoders();
                EnsureCmd();
                S.be->BeginCopies();
                S.be->FillBuffer(mb, off, n, 0xFF);
                S.be->EndEncoder();
                S.pending = true;
                NoteGpuWrite(a, n);
            }
            it = S.cmask_drawn.erase(it);
        }
    }
}

void DispatchEncode(DispatchRec*& rp) {
    const AliasJob alias_job;
    DispatchRec& r = *rp;
    struct AsyncBindScope { // fix 42
        explicit AsyncBindScope(bool a) { g_bind_async = a; }
        ~AsyncBindScope() { g_bind_async = false; }
    } async_bind_scope(r.queue_kind == kQueueCompute);
    const TableReadEncoded table_read(r.table_snap);
    CommitAtJobStart();
    if (S.hung) return;
    cap::EncodeScope cap_scope;
    if (!BackendHas(kGnmCapCompute)) {
        cap::SetSkipped("backend without compute (PS4_GNM_MTL4_ONLY_CLEARS)");
        NoteSkip(SkipReason::NoCompute);
        return;
    }
    const RegSnap& regs = r.regs;
    const gcn_runtime_info& rt = r.rt;
    const uint64_t addr = r.addr;
    Shader* const cs = r.cs;
    const uint32_t dim_x = r.dim_x, dim_y = r.dim_y, dim_z = r.dim_z;
    const uint64_t indirect_addr = r.indirect_addr;
    const char* const queue = r.queue;
    StageImagesScope images(nullptr, nullptr, &r.img);
    FlushPendingTess();
    FlushDeferredHleCopies();
    const FlatStage table_stage = {cs, r.ud, &r.rt, &r.flat, &r.img, &r.reads};
    bool refreshed = false;
    if (!ResolveFlatHazards(&table_stage, 1, r.table_snap, &refreshed)) {
        cap::SetSkipped(kCapFlatHazardSkip);
        NoteSkip(SkipReason::CsTableHazard);
        return;
    }
    if (r.check) CheckFill(*r.check, &table_stage, 1, r.table_snap, refreshed, queue, cs->info.pgm_hash, dim_x);
    // asynchronous compute: a compute-ring job, and what Main and Upload held before its preparation
    const bool async_route = g_async_compute && r.queue_kind == kQueueCompute;
    const MainMark mark = async_route ? MainMark::Now() : MainMark{};
    {
        id<MTLComputePipelineState> pso = nil;
        auto it = S.cs_pipes.find(cs->uid);
        if (it != S.cs_pipes.end()) {
            pso = it->second;
        } else if (cs->pso_ready.load(std::memory_order_acquire) && (pso = TakeBgComputePso(cs->uid))) {
            S.cs_pipes[cs->uid] = pso; // built in the background (CsVariantFallback)
        } else {
            NSError* e = nil;
            // Ask the Metal compiler to fit the full GCN workgroup (up to 1024 threads); without
            // the hint register-heavy kernels get a lower limit and the dispatch had to be skipped.
            const uint64_t wg = (uint64_t)std::max(1u, rt.cs.workgroup_size[0]) * std::max(1u, rt.cs.workgroup_size[1]) *
                                std::max(1u, rt.cs.workgroup_size[2]);
            if (cs->kjob) {
                // first dispatch of a kernel compiled in the background: wait for it here, in
                // stream order (the dispatch's results are read by the work after it)
                double waited = 0;
                id<MTLFunction> kfn = cs->kjob->Wait(&waited);
                if (waited > 0) {
                    g_compile.kernel_wait.Add(waited);
                    g_hitch.kernel_enc_wait_ms += waited;
                    if (waited > g_hitch.kernel_enc_max_ms) {
                        g_hitch.kernel_enc_max_ms = waited;
                        g_hitch.kernel_enc_max_addr = addr;
                    }
                } else {
                    g_compile.kernel_ready++;
                }
                if (!kfn) {
                    RLog("msl-fail", "Metal rejected MSL of shader 0x%llx (hw %u): %s", (unsigned long long)addr,
                         cs->hw, cs->kjob->Error().c_str());
                    S.cs_pipes[cs->uid] = nil;
                    NoteSkip(SkipReason::CsLibrary);
                    return;
                }
            }
            MTLComputePipelineDescriptor* cpd = [MTLComputePipelineDescriptor new];
            cpd.computeFunction = PipelineFn(cs);
            if (wg > 0 && wg <= 1024) cpd.maxTotalThreadsPerThreadgroup = (NSUInteger)wg;
            // Names the kernel by its MSL hash (<hash>.metal in the MSL cache) in Instruments' Shader
            // Timeline and GPU captures, which otherwise show every guest shader as "main0".
            // Binary archive lookups ignore pipeline labels.
            cpd.label = [NSString stringWithFormat:@"cs %016llx", (unsigned long long)cs->msl_hash];
            const uint64_t ck[2] = {cs->msl_hash, wg};
            const uint64_t cstable = Fnv(ck, sizeof(ck), 0x5ca1ab1e5ca1ab1eull);
            ps4gnm_pso_archive::Attach(cpd);
            const bool cpso_archived = ps4gnm_pso_archive::Contains(cstable);
            if (!cpso_archived) g_compile.live_compute++;
            ps4gnm_compile::Scope in_frame;
            const double cpso_t0 = CFAbsoluteTimeGetCurrent();
            pso = [S.dev newComputePipelineStateWithDescriptor:cpd options:MTLPipelineOptionNone reflection:nil error:&e];
            if (!pso && ReplaceStoredFns(cs, nullptr)) {
                // built with a stored function: retry once with the function compiled from MSL
                cpd.computeFunction = PipelineFn(cs);
                e = nil;
                pso = [S.dev newComputePipelineStateWithDescriptor:cpd options:MTLPipelineOptionNone reflection:nil error:&e];
            }
            if (pso && !ps4gnm_pso_archive::Contains(cstable)) ps4gnm_pso_archive::Add(cstable, cpd);
            if (pso && cs->lib_stage == ps4gnm_lib_store::kKernel && !ps4gnm_lib_store::Has(cs->lib_key))
                ps4gnm_lib_store::StoreCompute(cs->lib_key, cpd);
            if (!pso) pso = [S.dev newComputePipelineStateWithFunction:PipelineFn(cs) error:&e];
            const double cpso_ms = (CFAbsoluteTimeGetCurrent() - cpso_t0) * 1000.0;
            g_hitch.pso_ms += cpso_ms;
            g_hitch.psos++;
            g_compile.cpso_sync.Add(cpso_ms);
            if (cpso_ms > 20.0)
                fprintf(stderr, "[gnm-draw] slow compute pipeline: %.1f ms, cs %016llx from the store %d, in the archive %d\n",
                        cpso_ms, (unsigned long long)cs->msl_hash, (int)cs->from_store, (int)cpso_archived);
            if (!pso)
                RLog("cpso-fail", "compute pipeline 0x%llx failed: %s", (unsigned long long)addr,
                     e.localizedDescription.UTF8String);
            const ps4gnm_guest::Pipeline guest = GuestPipeline('c', cs, nullptr, &wg, sizeof(wg));
            NoteGuestPipeline(guest);
            if (pso) {
                RecordPipelineState(ck, sizeof(ck));
                g_guest.SetFailed(guest.id, false);
            }
            S.cs_pipes[cs->uid] = pso;
            if (pso) cs->pso_ready.store(true, std::memory_order_release);
        }
        if (!pso) {
            NoteSkip(SkipReason::CsPipeline);
            return;
        }
        const uint32_t wx = std::max(1u, rt.cs.workgroup_size[0]), wy = std::max(1u, rt.cs.workgroup_size[1]),
                       wz = std::max(1u, rt.cs.workgroup_size[2]);
        static std::unordered_map<void*, NSUInteger>& max_threads = *new std::unordered_map<void*, NSUInteger>; // per pipeline (an Objective-C call)
        auto mt = max_threads.find((__bridge void*)pso);
        if (mt == max_threads.end()) mt = max_threads.emplace((__bridge void*)pso, pso.maxTotalThreadsPerThreadgroup).first;
        if ((uint64_t)wx * wy * wz > mt->second) {
            RLog("cs-wg", "%s CS 0x%llx workgroup %ux%ux%u exceeds Metal limit %lu (NUM_THREAD regs %08x %08x %08x, dims %u %u %u)",
                 queue, (unsigned long long)addr, wx, wy, wz, (unsigned long)pso.maxTotalThreadsPerThreadgroup,
                 regs[0x2E07], regs[0x2E08], regs[0x2E09], dim_x, dim_y, dim_z);
            NoteSkip(SkipReason::CsWorkgroup);
            return;
        }

        if (TryHleBufferCopy(r, async_route)) return;
        std::vector<uint32_t>& flat = r.flat;
        if (!S.cmask_drawn.empty()) MaterializeDrawnCmask(cs, flat);
        // A compute fill of DCC memory: one written buffer there and one constant buffer with the value.
        if (!indirect_addr) {
            int n_guest = 0;
            gcn_buffer_desc value{}, fill{};
            for (uint32_t i = 0; i < cs->bufs.size(); ++i) {
                if (cs->bufs[i].type != GCN_BUFFER_GUEST) continue;
                uint32_t v[4];
                gcn_buffer_desc bd{};
                n_guest++;
                if (!gcn_shader_fetch_buffer_sharp(cs->sh, i, flat.data(), cs->code_addr, v)) continue;
                gcn_decode_buffer(v, &bd);
                if (cs->bufs[i].is_written && !cs->bufs[i].is_read) fill = bd;
                else if (!cs->bufs[i].is_written) value = bd;
            }
            if (n_guest == 2 && fill.base_address && cs->imgs.empty() && value.base_address && value.size_bytes >= 4 &&
                value.size_bytes <= 16 && GuestRangeOk(value.base_address, 4)) {
                uint32_t code;
                memcpy(&code, S.ctx->mem_base + value.base_address, 4);
                if (async_route && S.dcc.count(fill.base_address)) ComputeOnMain(AsyncJoin::Preparation); // the clear is Main's
                // The fill itself runs too: the target may be gone and its DCC memory reused for a buffer.
                if (ClearByDccFill(fill.base_address, fill.size_bytes, code) && ShouldTrace())
                    fprintf(stderr, "[gnm-trace] %s CS 0x%llx: DCC clear 0x%llx code 0x%08x\n", queue,
                            (unsigned long long)addr, (unsigned long long)fill.base_address, code);
            }
        }
        {
            // Surface copies through buffers (shadPS4 Rasterizer::IsComputeImageCopy): one read and
            // one written buffer of the same size, the source being a GPU-owned surface.
            {
                int n_read = 0, n_written = 0;
                gcn_buffer_desc rd{}, wr{};
                for (uint32_t i = 0; i < cs->bufs.size(); ++i) {
                    if (cs->bufs[i].type != GCN_BUFFER_GUEST) continue;
                    uint32_t v[4];
                    gcn_buffer_desc bd{};
                    if (!gcn_shader_fetch_buffer_sharp(cs->sh, i, flat.data(), cs->code_addr, v)) continue;
                    gcn_decode_buffer(v, &bd);
                    if (cs->bufs[i].is_written) n_written++, wr = bd;
                    else n_read++, rd = bd;
                }
                if (n_read == 1 && n_written == 1 && rd.size_bytes == wr.size_bytes && rd.base_address &&
                    wr.base_address && rd.size_bytes > 4096) {
                    FlushPendingTess();
                    FlushDeferredHleCopies();
                    id<MTLTexture> src = nil, dst = nil;
                    int kind = 0;
                    RefreshGuestNewer(rd.base_address, nil, false); // the copy reads the source surface
                    RefreshGuestNewer(wr.base_address, nil, true);
                    if (S.tex->CloneGpuTexture(rd.base_address, wr.base_address, wr.size_bytes, &src, &dst, &kind)) {
                        if (async_route) ComputeOnMain(AsyncJoin::Preparation); // a blit of GPU surfaces: Main
                        EndEncoders();
                        EnsureCmd();
                        S.be->BeginCopies();
                        S.be->CopyTexture(src, dst);
                        S.be->EndEncoder();
                        S.pending = true;
                        if (kind == 2) BumpDepthVersion(dst);
                        // A copied R32F surface (e.g. the Pro's resolved checkerboard depth, written by a
                        // compute shader) lands on depth memory: the 1x depth target there needs it too.
                        else SyncR32fToDepth(wr.base_address, dst);
                        LogWork("surface copy (compute copy shader)");
                        cap::SetSkipped("surface copy (compute copy shader): a blit, not a shader pass");
                        if (ShouldTrace())
                            fprintf(stderr, "[gnm-trace] %s CS 0x%llx: surface copy 0x%llx -> 0x%llx (%s)\n", queue,
                                    (unsigned long long)addr, (unsigned long long)rd.base_address,
                                    (unsigned long long)wr.base_address, kind == 2 ? "depth" : "color");
                        // remember the stencil plane of the copied depth so its copy is skipped too
                        return;
                    }
                    // a copy of HTILE/CMASK metadata, or of what reuses its memory: it runs
                    if (S.meta.count(rd.base_address)) S.meta.emplace(wr.base_address, MetaState{});
                    if (S.stencil_to_z.count(rd.base_address)) { // copied with its depth texture
                        cap::SetSkipped("stencil copy (skipped by the renderer)");
                        if (ShouldTrace())
                            fprintf(stderr, "[gnm-trace] %s CS 0x%llx: stencil copy 0x%llx -> 0x%llx skipped\n",
                                    queue, (unsigned long long)addr, (unsigned long long)rd.base_address,
                                    (unsigned long long)wr.base_address);
                        return;
                    }
                }
                // Surface clears through buffers (shadPS4 Rasterizer::IsComputeImageClear):
                // 2 buffers (buf0 = 16-byte float4 clear color, buf1 = written surface buffer),
                // 64 threads per group, tgid_enable[0] set, no images, each thread clears 2 texels (128 * bpp bytes per group).
                if (n_read == 1 && n_written == 1 && rd.size_bytes == 16 && rd.base_address && wr.base_address &&
                    wr.size_bytes > 4096 && wx == 64 && wy == 1 && wz == 1 && rt.cs.tgid_enable[0] &&
                    cs->imgs.empty() && !indirect_addr && GuestRangeOk(rd.base_address, 16)) {
                    DataFormat dfmt{};
                    NumberFormat nfmt{};
                    id<MTLTexture> dst = S.tex->FindColorTargetForClear(wr.base_address, wr.size_bytes, &dfmt, &nfmt);
                    if (dst) {
                        const PixelFormatInfo pf = GetPixelFormat(dfmt, nfmt);
                        const uint64_t bpp = pf.bytes_per_block ? pf.bytes_per_block : 0;
                        if (bpp > 0 && (uint64_t)dim_x * 128ull * bpp == wr.size_bytes) {
                            FlushPendingTess();
                            FlushDeferredHleCopies();
                            if (async_route) ComputeOnMain(AsyncJoin::Preparation);
                            if (S.store_tickets && S.tex) S.tex->NoteWriteSite(wr.base_address, dst, ++S.write_site_seq);
                            const float* cv = reinterpret_cast<const float*>(S.ctx->mem_base + rd.base_address);
                            PassKey ckey{};
                            ckey.color[0] = dst;
                            ClearReq cclr{};
                            cclr.color[0] = true;
                            cclr.color_value[0] = MTLClearColorMake(cv[0], cv[1], cv[2], cv[3]);
                            id<MTLTexture> chold[9] = {dst};
                            if (BeginPass(ckey, cclr, chold, 1)) {
                                S.pending = true;
                                LogWork("surface clear (compute clear shader)");
                                cap::SetSkipped("surface clear (compute clear shader): a render pass clear");
                                if (ShouldTrace())
                                    fprintf(stderr, "[gnm-trace] %s CS 0x%llx: surface clear 0x%llx (%llu bytes)\n",
                                            queue, (unsigned long long)addr, (unsigned long long)wr.base_address,
                                            (unsigned long long)wr.size_bytes);
                                return;
                            }
                        }
                    }
                }
            }
        }

        FlushPendingTess();
        FlushDeferredHleCopies();
        if (r.queue_kind != kQueueCompute) AsyncSnapWrite(cs, flat); // fix 42
        ResolveTextureHazards(cs, flat);
        PrepareDepthCompanions(cs, flat);
        const MTLSize tg = MTLSizeMake(wx, wy, wz);
        const uint64_t ticket = r.gm_ticket; // (GmDispatchFast takes the record)
        bool encoded = false;
        if (async_route) {
            AsyncJoin why = AsyncJoin::Count;
            if (S.async.compute_joined) why = (AsyncJoin)S.async.joined_reason;
            else if (RingGfxConsumed(r.ring)) why = AsyncJoin::GfxConsumed;
            else if (MainHoldsCompute()) why = AsyncJoin::MainHeld;
            else if (cs->info.uses_guest_memory) why = AsyncJoin::GuestMemory;
            else if (!cs->imgs.empty()) why = AsyncJoin::Images;
            else if (MainMark::Now() != mark) why = AsyncJoin::Preparation;
            if (why == AsyncJoin::Count) {
                CommitMainComputeForAsync();
                bool ok;
                {
                    AsyncScope scope;
                    AsyncAfterMainCompute();
                    ok = EncodeCs(r, pso, tg, nil, nil, 0);
                }
                if (!ok) return; // skipped (EncodeCs counted it)
                g_async_stats.eligible.fetch_add(1, std::memory_order_relaxed);
                encoded = true;
            } else {
                ComputeOnMain(why);
            }
        }
        if (encoded) {
        } else if (cs->info.uses_guest_memory) {
            if (!EnsureGuestMemoryState()) {
                RLog("guestmem", "%s CS 0x%llx skipped: no guest memory state", queue, (unsigned long long)addr);
                NoteSkip(SkipReason::GmNoState);
                return;
            }
            if (r.gm_ticket) {
                if (!GmDispatchFast(rp, pso, tg)) return;
            } else if (!GmDispatchSync(r, pso, tg)) {
                return;
            }
        } else if (!EncodeCs(r, pso, tg, nil, nil, 0)) {
            return;
        }
        S.n_dispatches++;
        if (cap::g_pass) cap::Encoded(indirect_addr);
        S.n_cdisp++;
        WorkRec wr;
        wr.what = queue;
        wr.a = addr;
        wr.n = dim_x;
        wr.inst = dim_y;
        wr.extra = dim_z;
        wr.dispatch = true;
        wr.pgm = cs->info.pgm_hash;
        wr.gm = cs->info.uses_guest_memory ? (ticket ? 2 : 1) : 0;
        wr.ticket = ticket;
        LogWork(wr);
        if (!S.linear_stores.empty()) WriteLinearStores();
        if (!S.storage_bound.empty()) SyncStorageToDepth();
        if (ShouldTrace()) {
            fprintf(stderr, "[gnm-trace] %s dispatch CS=0x%llx groups=%ux%ux%u wg=%ux%ux%u%s\n", queue,
                    (unsigned long long)addr, dim_x, dim_y, dim_z, wx, wy, wz, indirect_addr ? " indirect" : "");
            if (indirect_addr) {
                char what[64];
                snprintf(what, sizeof(what), "CS=0x%llx (dispatch)", (unsigned long long)addr);
                s_traced_indirect.emplace_back(indirect_addr, what);
            }
        }
    }
}

bool PresentImpl(GuestContext* ctx, uint64_t addr, uint32_t width, uint32_t height, uint32_t pitch,
                 uint32_t tiling_mode, uint32_t pixel_format, std::function<void()> on_done);

// Without a GPU target for the display buffer the caller would show the guest memory itself;
// with the encoder thread that happens there instead (the CP does not wait for the answer):
// the same CPU detile as VideoOut's fallback, then the flip is completed.
extern "C" int ps4_gnm_read_display_cpu(GuestContext* ctx, uint64_t addr, uint32_t width, uint32_t height,
                                        uint32_t pitch, uint32_t tiling_mode, uint32_t pixel_format, uint8_t* out_bgra);

// Fallback when the renderer cannot present (disabled or hung): detile on the CPU.
void PresentFromGuestMemory(GuestContext* ctx, uint64_t addr, uint32_t width, uint32_t height, uint32_t pitch,
                            uint32_t tiling_mode, uint32_t pixel_format) {
    thread_local std::vector<uint8_t> buf;
    buf.resize((size_t)width * height * 4);
    if (ps4_gnm_read_display_cpu(ctx, addr, width, height, pitch, tiling_mode, pixel_format, buf.data()))
        ps4_metal_screen_present_frame(buf.data(), (size_t)width * 4, (int)width, (int)height);
    else
        ps4_metal_screen_present_frame(ctx->mem_base + addr, (size_t)pitch * 4, (int)width, (int)height);
}

// ---- Flip order.
// Every flip the renderer takes completes through CompleteFlip, in the order of the Present
// calls. On the PS4, SubmitAndFlip only enqueues the flip and the flip completes when the
// display takes the buffer; nothing here waits for the display (docs/present-pacing.md). A
// frame that gets a present slot at once completes when the GPU has executed its conversion
// (AfterGpu). A frame held for a slot (ps4_metal_screen_queue_held) completes when the Metal
// screen has copied it into a slot, on the screen's own queue, independent of the renderer's
// stream. So a later frame can complete first; its flip then waits here for the earlier ones.
std::mutex g_flip_mu;
uint64_t g_flip_next = 0;  // sequence number of the next flip (renderer context: encoder or CP lock)
uint64_t g_flip_done = 0;  // flips completed, in order (g_flip_mu)
std::map<uint64_t, std::function<void()>> g_flip_ready; // completed before an earlier one (g_flip_mu)

void CompleteFlip(uint64_t seq, std::function<void()> fn) {
    std::lock_guard<std::mutex> lk(g_flip_mu);
    g_flip_ready.emplace(seq, std::move(fn));
    while (!g_flip_ready.empty() && g_flip_ready.begin()->first == g_flip_done) {
        std::function<void()> f = std::move(g_flip_ready.begin()->second);
        g_flip_ready.erase(g_flip_ready.begin());
        ++g_flip_done;
        // under the lock, so flips run one at a time and in order (the VideoOut flip completion
        // takes only VideoOut's own locks)
        if (f) f();
    }
}

struct HeldFlip {
    uint64_t seq;
    std::function<void()> on_done;
};

void HeldFlipDone(void* arg, int shown) {
    (void)shown; // a dropped frame's flip completes too, as on the PS4 when a newer flip replaces it
    std::unique_ptr<HeldFlip> h(static_cast<HeldFlip*>(arg));
    CompleteFlip(h->seq, std::move(h->on_done));
}

// A display buffer that is not a GPU render target (written by the CPU, or by compute shaders
// through guest memory) is copied from guest memory into a texture on the GPU, behind the
// frame's work in the current command buffer (compute detile for a tiled buffer), and then
// presented like a render target. Nothing waits for the GPU. nil if the copy cannot be encoded.
id<MTLTexture> GuestDisplayTexture(uint64_t addr, uint32_t width, uint32_t height, uint32_t pitch,
                                   uint32_t tiling_mode, uint32_t pixel_format) {
    if (!BackendHas(kGnmCapCompute | kGnmCapCopies)) return nil; // the CPU path (PresentImpl)
    // the buffer's memory as an image resource (T#): format and component order of the VideoOut
    // pixel format, linear or Display2DThin with the VideoOut pitch (as the CPU path reads it)
    uint32_t dfmt = (uint32_t)DataFormat::Format8_8_8_8, nfmt = (uint32_t)NumberFormat::Unorm;
    uint32_t sel_x = 6, sel_y = 5, sel_z = 4; // ARGB in memory: x = B, y = G, z = R
    switch (pixel_format) {
    case kVideoOutA8B8G8R8Srgb: sel_x = 4, sel_y = 5, sel_z = 6; break;
    case kVideoOutA2R10G10B10:
    case kVideoOutA2R10G10B10Srgb:
    case kVideoOutA2R10G10B10Bt2020Pq: dfmt = (uint32_t)DataFormat::Format2_10_10_10; break;
    case kVideoOutA16R16G16B16Float:
        dfmt = (uint32_t)DataFormat::Format16_16_16_16;
        nfmt = (uint32_t)NumberFormat::Float;
        break;
    default: break; // A8R8G8B8, also every format the CPU path reads as BGRA8
    }
    const bool tiled = tiling_mode == 0;
    const uint32_t p = tiled ? ((std::max(pitch, width) + 127) & ~127u) : std::max(pitch, width);
    const uint64_t base = addr >> 8;
    uint32_t raw[8] = {};
    raw[0] = (uint32_t)base;
    raw[1] = (uint32_t)((base >> 32) & 0x3F) | (dfmt << 20) | (nfmt << 26);
    raw[2] = (width - 1) | ((height - 1) << 14);
    raw[3] = sel_x | (sel_y << 3) | (sel_z << 6) | (7u << 9) /* w = A */ |
             ((uint32_t)(tiled ? TileMode::Display2DThin : TileMode::DisplayLinearAligned) << 20) |
             ((uint32_t)ImageType::Color2D << 28);
    raw[4] = (p - 1) << 13;
    ImageDesc img;
    if (!DecodeImage(raw, 8, &img) || !img.valid || !img.pixel.mtl_format) return nil;
    TextureCache::GpuUpload up;
    up.surf = img.ToSurfaceDesc();
    if (!ComputeSurfaceLayout(up.surf, &up.layout)) return nil;
    id<MTLTexture> t = S.guest_display_tex;
    if (!t || t.width != width || t.height != height || t.pixelFormat != (MTLPixelFormat)img.pixel.mtl_format ||
        S.guest_display_swizzle != img.view_swizzle) {
        MTLTextureDescriptor* td = [MTLTextureDescriptor texture2DDescriptorWithPixelFormat:(MTLPixelFormat)img.pixel.mtl_format
                                                                                      width:width
                                                                                     height:height
                                                                                  mipmapped:NO];
        td.usage = MTLTextureUsageShaderRead;
        td.storageMode = MTLStorageModePrivate;
        td.swizzle = ToMTLSwizzle(img.view_swizzle);
        t = [S.dev newTextureWithDescriptor:td];
        if (S.guest_display_tex) ReleasedTexture(nullptr, S.guest_display_tex);
        if (t) ResidentTexture(nullptr, t);
        S.guest_display_tex = t;
        S.guest_display_swizzle = img.view_swizzle;
        if (!t) return nil;
    }
    // one texture for every such frame: the next frame's copy is ordered after this frame's
    // conversion pass by Metal's hazard tracking (same queue)
    up.tex = t;
    up.width = width;
    up.height = height;
    up.tex_type = MTLTextureType2D;
    up.bytes_per_block = img.pixel.bytes_per_block;
    up.block_width = img.pixel.block_width ? img.pixel.block_width : 1;
    up.block_height = img.pixel.block_height ? img.pixel.block_height : 1;
    return EncodeGpuUpload(img, up, false) ? t : nil;
}

// Every present, from a GPU target or read by the CPU (PresentFromGuestMemory): the per-300-presents
// perf, backend and guest memory lines, and every 300th the "present #" totals line
// (tools/metal4_route_report.py reads all of them). describe(buf, size) names the source of this
// present; it is called only for that line.
FlipWaitCounters& FlipWaits() {
    static FlipWaitCounters c;
    return c;
}

template <class Describe> void PresentStats(Describe&& describe) {
    static uint64_t presents = 0;
    ps4gnm_compile::NoteFrame(SkippedFor(SkipReason::PendingCompile));
    g_pso_wait.frame.fetch_add(1, std::memory_order_relaxed);
    S.be->NoteFrameEnd(); // the allocator trim's frame (Metal 4)
    static double last_t = CFAbsoluteTimeGetCurrent();
    // PS4_GNM_FPS_EVERY=<n> (debug, a divisor of 300): a short fps line every n presents, for runs
    // too slow or too short for the 300-present perf line. t: seconds since the first present.
    static const uint64_t fps_every = [] {
        const char* v = getenv("PS4_GNM_FPS_EVERY");
        return v ? strtoull(v, nullptr, 10) : 0ull;
    }();
    static uint64_t fw_commits0, fw_waits0, fw_syncs0, fw_gpu0, fw_cp0, fw_enc0, fw_enc_cpu0;
    static double fw_wait0, fw_t0, fw_first;
    static uint32_t fw_gpu_opt; // PS4_GNM_GPU_AB: the mask of the window being counted
    static FrameGaps& gaps = *new FrameGaps;
    if (fps_every) gaps.Present(CFAbsoluteTimeGetCurrent() * 1000.0);
    const bool fps_reset = fps_every && (presents + 1) % 300 == 0;
    if (fps_every && (presents + 1) % fps_every == 0) {
        const double now = CFAbsoluteTimeGetCurrent();
        if (!fw_first) fw_first = now;
        const uint64_t syncs = ps4_gnm_sync_total();
        const uint64_t gpu = S.gpu_ns.load(std::memory_order_relaxed), cp = ps4_gnm_peek_cp_ns();
        const uint64_t enc = encq::busy_ns.load(std::memory_order_relaxed), enc_cpu = encq::cpu_ns.load(std::memory_order_relaxed);
        const double n = (double)fps_every;
        const FrameGaps::Stats gs = gaps.Take();
        static uint64_t fw_made0, fw_made_bytes0, fw_used0;
        const UploadArena& ar = S.arena;
        char arm[240];
        int an = snprintf(arm, sizeof(arm), "; arena %.1f MiB, %.1f new (%.1f MiB)", (double)(ar.used_bytes - fw_used0) / 1048576.0 / n,
                          (double)(ar.made - fw_made0) / n, (double)(ar.made_bytes - fw_made_bytes0) / 1048576.0 / n);
        fw_made0 = ar.made, fw_made_bytes0 = ar.made_bytes, fw_used0 = ar.used_bytes;
        static uint64_t fw_works0;
        an += snprintf(arm + an, sizeof(arm) - (size_t)an, ", %.0f works", (double)(S.n_draws + S.n_dispatches - fw_works0) / n);
        fw_works0 = S.n_draws + S.n_dispatches;
        if (g_tex_memo_hits + g_tex_memo_misses)
            an += snprintf(arm + an, sizeof(arm) - (size_t)an, ", tex memo %.0f hit %.0f miss", (double)g_tex_memo_hits / n,
                           (double)g_tex_memo_misses / n);
        g_tex_memo_hits = g_tex_memo_misses = 0;
        if (g_replay) {
            static uint64_t cpu0, full0, wakes0;
            const ps4gnm::ReplayBackend::Report r = g_replay->GetReport();
            an += snprintf(arm + an, sizeof(arm) - (size_t)an, ", replay %.1f ms CPU, %.0f wakes, %.1f full",
                           (double)(r.cpu_ns - cpu0) / 1e6 / n, (double)(r.ring.wakes - wakes0) / n,
                           (double)(r.ring.full_waits - full0) / n);
            cpu0 = r.cpu_ns, full0 = r.ring.full_waits, wakes0 = r.ring.wakes;
        }
        if (g_gpu_opt.Ab()) snprintf(arm + an, sizeof(arm) - (size_t)an, "; gpu 0x%x", fw_gpu_opt);
        if (fw_t0 > 0)
            fprintf(stderr, "[gnm-fps] t=%.1f s present %llu: %.1f fps over %llu presents; per frame %.1f commits, %.1f waits, "
                            "%.1f ms waiting, %.1f GPU syncs for the CP, %.1f ms GPU busy, %.1f ms CP, %.1f ms encoder "
                            "(%.1f ms CPU); gap p50 %.1f p95 %.1f max %.1f step %.1f ms%s\n",
                    now - fw_first, (unsigned long long)presents + 1, n / (now - fw_t0), (unsigned long long)fps_every,
                    (double)(S.n_commits - fw_commits0) / n, (double)(S.n_waits - fw_waits0) / n, (S.wait_ms - fw_wait0) / n,
                    (double)(syncs - fw_syncs0) / n, (double)(gpu - fw_gpu0) / 1e6 / n, (double)(cp - fw_cp0) / 1e6 / n,
                    (double)(enc - fw_enc0) / 1e6 / n, (double)(enc_cpu - fw_enc_cpu0) / 1e6 / n, gs.p50, gs.p95, gs.max,
                    gs.step, arm);
        fw_t0 = now, fw_commits0 = S.n_commits, fw_waits0 = S.n_waits, fw_wait0 = S.wait_ms, fw_syncs0 = syncs;
        fw_gpu0 = gpu, fw_cp0 = cp, fw_enc0 = enc, fw_enc_cpu0 = enc_cpu;
        PrintComputeHazards();
    }
    if (fps_every && (presents + 1) % (fps_every * 10) == 0) {
        if (g_replay) { // totals since the start
            const ps4gnm::ReplayBackend::Report r = g_replay->GetReport();
            fprintf(stderr, "[gnm-replay] present %llu: %llu commands, %.1f MiB, ring full %llu times, wake-ups %llu, drains "
                            "%llu; commits compared %llu, differ %llu\n",
                    (unsigned long long)presents + 1, (unsigned long long)r.ring.commands,
                    (double)r.ring.words * 8.0 / 1048576.0, (unsigned long long)r.ring.full_waits,
                    (unsigned long long)r.ring.wakes, (unsigned long long)r.ring.drains, (unsigned long long)r.checked,
                    (unsigned long long)r.differ);
        }
        if (TriPrepPool* pool = ParPool()) { // totals since the start
            const TriPrepPool::Counts c = pool->GetCounts();
            fprintf(stderr, "[gnm-par] present %llu: tickets %llu, prepared and used %llu, built by the encoder first %llu, "
                            "encoder waited for a worker %llu, other inputs %llu, no ticket free %llu, indices not settled "
                            "%llu, too big %llu, checked %llu, differ %llu\n",
                    (unsigned long long)presents + 1, (unsigned long long)c.queued,
                    (unsigned long long)g_par_stats.used.load(), (unsigned long long)c.stolen, (unsigned long long)c.waited,
                    (unsigned long long)g_par_stats.input_miss.load(), (unsigned long long)c.no_ticket,
                    (unsigned long long)g_par_stats.unsettled.load(), (unsigned long long)g_par_stats.too_big.load(),
                    (unsigned long long)g_par_stats.checked.load(), (unsigned long long)g_par_stats.differ.load());
        }
    }
    if (g_replay) g_replay->SetDirect(false);
    // PS4_GNM_ARENA_KEEP=<n>: free 4 MiB upload chunks kept, instead of UploadArena::kKeep
    static const size_t arena_keep = [] {
        const char* v = getenv("PS4_GNM_ARENA_KEEP");
        const size_t n = v ? (size_t)strtoull(v, nullptr, 10) : 0;
        return n ? n : UploadArena::kKeep;
    }();
    S.arena.keep.store(arena_keep, std::memory_order_relaxed);
    g_gpu_opt.Present(presents + 1);
    fw_gpu_opt = g_gpu_opt.Mask();
    static const uint64_t census_at = [] {
        const char* v = getenv("PS4_GNM_PASS_CENSUS");
        return v ? strtoull(v, nullptr, 10) : 0ull;
    }();
    if (census_at) g_pass_census.store(presents + 1 == census_at, std::memory_order_relaxed);
    if ((presents + 1) % 300 == 0) {
        const double now = CFAbsoluteTimeGetCurrent();
        static uint64_t fw_s0, fw_t0, fw_w0, skip0, pend0;
        TakeQuadOverflows(); // the pattern overflows of completed command buffers, in this window's skips
        TakeRectOverflows();
        const uint64_t skip_now = S.n_skipped.load(std::memory_order_relaxed);
        const uint64_t pend_now = SkippedFor(SkipReason::PendingCompile);
        const uint64_t fw_s = FlipWaits().suspends.load(std::memory_order_relaxed);
        const uint64_t fw_t = FlipWaits().timeouts.load(std::memory_order_relaxed);
        const uint64_t fw_w = FlipWaits().wakes.load(std::memory_order_relaxed);
        fprintf(stderr, "[gnm-draw] perf: %.1f fps over last 300 presents; per frame: %.1f commits, %.1f waits, %.1f ms waiting, %.1f ms GPU busy, %.1f ms CP (CPU), %.1f ms encoder, %.1f ms screen; "
                        "encoder %.1f ms CPU, blocked %.1f ms throttle, %.1f ms in-flight limit, %.1f ms opening command buffers; "
                        "flip-label waits %llu (given up %llu, woken %llu; totals %llu, %llu, %llu); "
                        "skipped %llu (pending compile %llu) in 300 presents\n",
                300.0 / (now - last_t), S.n_commits / 300.0, S.n_waits / 300.0, S.wait_ms / 300.0,
                S.gpu_ns.exchange(0) / 1e6 / 300.0, ps4_gnm_take_cp_ns() / 1e6 / 300.0, encq::busy_ns.exchange(0) / 1e6 / 300.0, S.screen_ms / 300.0,
                encq::cpu_ns.exchange(0) / 1e6 / 300.0, encq::throttle_ns.exchange(0) / 1e6 / 300.0, encq::room_ns.exchange(0) / 1e6 / 300.0,
                encq::begin_ns.exchange(0) / 1e6 / 300.0, (unsigned long long)(fw_s - fw_s0),
                (unsigned long long)(fw_t - fw_t0), (unsigned long long)(fw_w - fw_w0), (unsigned long long)fw_s,
                (unsigned long long)fw_t, (unsigned long long)fw_w, (unsigned long long)(skip_now - skip0),
                (unsigned long long)(pend_now - pend0));
        fw_s0 = fw_s, fw_t0 = fw_t, fw_w0 = fw_w, skip0 = skip_now, pend0 = pend_now;
        S.be->PrintEncoderTimes(300);
        fprintf(stderr, "[gnm-draw] indirect fallbacks: %s in 300 presents\n", TakeIndirectFallbacks().c_str());
        if (g_fast_fit_on)
            fprintf(stderr, "[gnm-draw] fast fit, so far: %llu lookups answered at once, %llu looked up in full, %llu checked, %llu differ\n",
                    (unsigned long long)g_fast_fit.fit.load(), (unsigned long long)g_fast_fit.full.load(),
                    (unsigned long long)g_fast_fit.checked.load(), (unsigned long long)g_fast_fit.differ.load());
        if (g_flat_simple.fit.load() + g_flat_simple.full.load())
            fprintf(stderr, "[gnm-draw] flat fast, so far: %llu tables read the quick way, %llu in full, %llu checked, %llu differ\n",
                    (unsigned long long)g_flat_simple.fit.load(), (unsigned long long)g_flat_simple.full.load(),
                    (unsigned long long)g_flat_simple.checked.load(), (unsigned long long)g_flat_simple.differ.load());
        if (g_async_compute)
            fprintf(stderr, "[gnm-draw] async compute: %s in 300 presents\n", TakeAsyncComputeLine().c_str());
        S.screen_ms = 0;
        {
            static uint64_t held0, time0, backlog0;
            const uint64_t held = g_hold.held.load(), by_time = g_hold.by_time.load(), by_backlog = g_hold.by_backlog.load();
            fprintf(stderr, "[gnm-draw] per frame: %.1f render passes (%.1f loading depth, %.2f split by occlusion queries), "
                            "%.1f ZPASS_DONE events, %.1f draws counted for queries (%.1f missed), %.1f compute encoders, %.1f dispatches, "
                            "%.1f compute barriers; compute commits held %.1f (released by the bound %.1f, the backlog %.1f)\n",
                    S.n_passes / 300.0, S.n_depth_loads / 300.0, S.n_occl_splits / 300.0, S.n_occl_events / 300.0,
                    S.n_occl_draws / 300.0, S.n_occl_missed / 300.0, S.n_cencs / 300.0, S.n_cdisp / 300.0, S.n_cbarriers / 300.0,
                    (held - held0) / 300.0, (by_time - time0) / 300.0, (by_backlog - backlog0) / 300.0);
            held0 = held, time0 = by_time, backlog0 = by_backlog;
        }
        fprintf(stderr, "[gnm-draw] pass splits per frame: clr=%.1f, depth=%.1f, color_subset=%.1f, color_diff=%.1f, dim=%.1f, hazard=%.1f\n",
                g_pass_splits.clr_any / 300.0, g_pass_splits.depth_diff / 300.0,
                g_pass_splits.color_subset / 300.0, g_pass_splits.color_diff / 300.0,
                g_pass_splits.dim_diff / 300.0, g_pass_splits.hazard / 300.0);
        fprintf(stderr, "[gnm-draw] lookahead per frame: calls=%.1f no_next=%.1f added=%.1f stop(nondraw=%.1f clr=%.1f pend=%.1f diff=%.1f sc=%.1f haz=%.1f)\n",
                g_pass_splits.la_calls / 300.0, g_pass_splits.la_no_next / 300.0, g_pass_splits.la_added / 300.0,
                g_pass_splits.la_stop_nondraw / 300.0, g_pass_splits.la_stop_clr / 300.0,
                g_pass_splits.la_stop_pend / 300.0, g_pass_splits.la_stop_diff / 300.0,
                g_pass_splits.la_stop_sc / 300.0, g_pass_splits.la_stop_haz / 300.0);
        {
            const double mib = 1048576.0 * 300.0;
            const TextureCache::UsageStats u = S.tex ? S.tex->GetUsageStats() : TextureCache::UsageStats{};
            fprintf(stderr, "[gnm-draw] attachments per frame: %.0f MiB loaded, %.0f MiB stored, %.0f MiB cleared; %.0f MiB of "
                            "the loads and stores in lean targets; lean targets %lld, made again %llu, views refused %llu\n",
                    g_attachments.load / mib, g_attachments.store / mib, g_attachments.clear / mib, g_attachments.lean / mib,
                    (long long)u.lean, (unsigned long long)u.upgrades, (unsigned long long)u.late_views);
            static uint64_t unstored0;
            const uint64_t unstored = S.be->Stats().unstored;
            fprintf(stderr, "[gnm-draw] draws per frame that sampled an attachment of the open pass: %.1f one it had written, %.1f a "
                            "depth and %.1f a colour it had only loaded; attachments not stored: %.1f\n",
                    g_hazards.written / 300.0, g_hazards.loaded_depth / 300.0, g_hazards.loaded_color / 300.0,
                    (unstored - unstored0) / 300.0);
            unstored0 = unstored;
            g_hazards = {};
            g_attachments = {};
        }
        g_pass_splits = {};
        S.n_passes =S.n_depth_loads = S.n_cencs = S.n_cbarriers = S.n_cdisp = S.n_occl_splits = 0;
        S.n_occl_events = S.n_occl_draws = S.n_occl_missed = 0;
        {
            static GnmBackendStats last{};
            const GnmBackendStats b = S.be->Stats();
            fprintf(stderr, "[gnm-draw] backend %s: split commits per frame %.1f; allocators %llu (%llu KiB; "
                            "created %llu, released %llu in 300 frames); "
                            "resident %llu (%llu MiB, %llu textures); draws skipped by PS4_GNM_MTL4_ONLY_CLEARS %llu; "
                            "res_assert=%llu; per frame: alias waits %.2f, access fences %.1f\n",
                    BackendName(S.be->Kind()), (b.split_commits - last.split_commits) / 300.0,
                    (unsigned long long)b.allocators, (unsigned long long)(b.allocator_bytes >> 10),
                    (unsigned long long)(b.allocators_created - last.allocators_created),
                    (unsigned long long)(b.allocators_released - last.allocators_released),
                    (unsigned long long)b.resident, (unsigned long long)(b.resident_bytes >> 20),
                (unsigned long long)b.resident_textures,
                    (unsigned long long)S.n_clear_only.load(), (unsigned long long)b.residency_asserts,
                    (b.alias_waits - last.alias_waits) / 300.0, (b.access_fences - last.access_fences) / 300.0);
            last = b;
        }
        {
            // GPU targets fully overwritten by buffer stores (TextureCache::NoteBufferWrite)
            static TextureCache::GuestNewerStats last;
            const TextureCache::GuestNewerStats g = S.tex->GetGuestNewerStats();
            fprintf(stderr, "[gnm-draw] buffer writes over GPU targets in 300 presents: %llu marked, %llu refreshed, "
                            "%llu partial (not refreshed), %llu refreshes not encoded, %llu superseded by a later GPU "
                            "write; %zu marked now\n",
                    (unsigned long long)(g.marked - last.marked), (unsigned long long)(g.refreshed - last.refreshed),
                    (unsigned long long)(g.partial - last.partial), (unsigned long long)(g.failed - last.failed),
                    (unsigned long long)(g.superseded - last.superseded), S.tex->GuestNewerCount());
            last = g;
        }
        {
            static GuestMemoryStats last{};
            const GuestMemoryStats now_gm = GetGuestMemoryStats();
            const auto d = [](uint64_t a, uint64_t b) { return (a - b) / 300.0; };
            if (now_gm.fast + now_gm.sync != last.fast + last.sync)
                fprintf(stderr, "[gnm-draw] guest memory per frame: %.1f dispatches (%.1f without a CPU wait, %.1f GPU waits for the CPU), "
                                "%.2f re-runs (longest wait for one %.2f ms, longest until a chain's re-runs ended %.2f ms), %.2f refused, %.2f mispredicted, %.2f CP waits (%.2f ms), "
                                "%.2f skipped (no buffer, binding)\n",
                        d(now_gm.fast + now_gm.sync, last.fast + last.sync), d(now_gm.fast, last.fast), d(now_gm.chains, last.chains),
                        d(now_gm.reruns, last.reruns), g_gm_stats.rerun_wait_max_us.exchange(0) / 1000.0,
                        g_gm_stats.rerun_chain_max_us.exchange(0) / 1000.0,
                        d(now_gm.refused, last.refused), d(now_gm.mispredicted, last.mispredicted),
                        d(now_gm.cp_waits, last.cp_waits), d(now_gm.cp_wait_us, last.cp_wait_us) / 1000.0,
                        d(now_gm.no_slot + now_gm.no_indirect + now_gm.pass_failed, last.no_slot + last.no_indirect + last.pass_failed));
            last = now_gm;
        }
        last_t = now;
        S.n_commits = S.n_waits = 0;
        ps4_gnm_print_sync_stats();
        PrintDispatchCensus(300.0);
        ps4_fiber_print_stats(300);
        ps4_sync_print_stats(300);
        S.wait_ms = 0;
        // the perf line above took (exchanged) these counters
        if (fps_reset) fw_commits0 = fw_waits0 = fw_gpu0 = fw_cp0 = fw_enc0 = fw_enc_cpu0 = 0, fw_wait0 = 0;
    }
    if (++presents % 300 == 1) {
        char from[96];
        describe(from, sizeof(from));
        fprintf(stderr, "[gnm-draw] present #%llu from %s; totals: draws %llu dispatches %llu skipped %llu (pending compile %llu) "
                        "shaders %zu pipelines %zu submit %llu\n",
                (unsigned long long)presents, from, (unsigned long long)S.n_draws, (unsigned long long)S.n_dispatches,
                (unsigned long long)S.n_skipped.load(std::memory_order_relaxed), (unsigned long long)SkippedFor(SkipReason::PendingCompile),
                S.shaders.size(), S.gfx_pipes.size(), (unsigned long long)S.submit_idx);
        // the totals' skips by reason (tools/metal4_route_report.py reads the line)
        char line[2048];
        int n = snprintf(line, sizeof(line), "[gnm-draw] skipped by reason:");
        bool any = false;
        for (size_t i = 0; i < (size_t)SkipReason::Count && n > 0 && (size_t)n < sizeof(line); ++i) {
            const uint64_t c = SkippedFor((SkipReason)i);
            if (!c) continue;
            n += snprintf(line + n, sizeof(line) - n, "%s %s %llu", any ? "," : "", SkipReasonName((SkipReason)i),
                          (unsigned long long)c);
            any = true;
        }
        fprintf(stderr, "%s%s\n", line, any ? "" : " none");
    }
}

bool Present(GuestContext* ctx, uint64_t addr, uint32_t width, uint32_t height, uint32_t pitch,
             uint32_t tiling_mode, uint32_t pixel_format, std::function<void()> on_done, uint64_t pace_word) {
    static const bool dbg_cpu_present = getenv("PS4_GNM_DBG_CPU_PRESENT") != nullptr; // tests the fallback
    // PresentImpl returns false only when the renderer cannot present at all; the CPU then reads
    // the buffer, and the flip still completes in order behind the renderer's flips
    auto run = [=](std::function<void()> f) {
        ps4_metal_screen_next_frame(g_flip_next, pace_word);
        if (!dbg_cpu_present && PresentImpl(ctx, addr, width, height, pitch, tiling_mode, pixel_format, f)) return;
        PresentFromGuestMemory(ctx, addr, width, height, pitch, tiling_mode, pixel_format);
        CompleteFlip(g_flip_next++, std::move(f));
        if (S.enabled.load(std::memory_order_acquire))
            PresentStats([&](char* b, size_t n) {
                snprintf(b, n, "guest memory 0x%llx (%ux%u fmt 0x%x, read by the CPU)", (unsigned long long)addr, width,
                         height, pixel_format);
            });
    };
    if (encq::Inline()) {
        if (!S.enabled.load(std::memory_order_acquire)) return false; // no renderer: the caller presents and completes the flip
        encq::Locked lk; // the encoder's state, as for the encoder thread's jobs (encq::Defer)
        run(std::move(on_done));
        return true;
    }
    encq::Defer([run, f = std::move(on_done)]() mutable { run(std::move(f)); });
    // PS4_GNM_ASYNC_NO_FENCE=frame: the one wait per frame (ps4_gnm_completion_fence.h)
    static const ps4gnm::EncoderSync sync_mode = ps4gnm::ParseAsyncNoFence(getenv("PS4_GNM_ASYNC_NO_FENCE"));
    if (ps4gnm::SyncEncoderAtPresent(sync_mode, g_gpu_fence_state.HasSubmitSideFence())) encq::Sync();
    return true;
}

bool PresentImpl(GuestContext* ctx, uint64_t addr, uint32_t width, uint32_t height, uint32_t pitch,
                 uint32_t tiling_mode, uint32_t pixel_format, std::function<void()> on_done) {
    g_present_gen++;
    (void)ctx;
    if (!S.enabled.load(std::memory_order_acquire) || S.hung || !S.present_pso || !width || !height) return false;
    @autoreleasepool {
        FlushPendingTess();
        FlushDeferredHleCopies();
        RefreshGuestNewer(addr, nil, false); // a display buffer last written by buffer stores
        id<MTLTexture> src = S.tex->FindColorTarget(addr, width, height);
        if (!src) src = S.tex->FindColorTarget(addr);
        if (src && (src.sampleCount > 1 ||
                    (src.textureType != MTLTextureType2D && src.textureType != MTLTextureType2DArray)))
            src = nil;
        // A render target of another size at the display address is a stale surface that
        // shared the memory earlier (e.g. a 3200x1800 scene target before a 3840x2160 flip
        // buffer that is written by compute shaders): the display buffer itself is not a GPU
        // target then, so take the guest-memory path below.
        if (src && (src.width != width || src.height != height)) {
            RLog("present-size", "GPU target at display buffer 0x%llx is %lux%lu, the display buffer is %ux%u",
                 (unsigned long long)addr, (unsigned long)src.width, (unsigned long)src.height, width, height);
            src = nil;
        }
        id<MTLTexture> view = nil;
        if (!src) {
            RLog("present-miss", "display buffer 0x%llx is not a GPU target (draws %llu dispatches %llu skipped %llu)",
                 (unsigned long long)addr, (unsigned long long)S.n_draws, (unsigned long long)S.n_dispatches,
                 (unsigned long long)S.n_skipped);
            view = GuestDisplayTexture(addr, width, height, pitch, tiling_mode, pixel_format);
            if (!view) {
                // last resort: the CPU reads the buffer once all GPU work has landed
                RLog("present-guest", "display buffer 0x%llx (%ux%u fmt 0x%x) cannot be copied on the GPU; read on the CPU",
                     (unsigned long long)addr, width, height, pixel_format);
                Commit();
                WaitAll();
                return false;
            }
        } else {
            view = PresentTextureView(src, pixel_format);
            if (!view) {
                RLog("present-view", "cannot view display texture format %lu as VideoOut format 0x%x",
                     (unsigned long)src.pixelFormat, pixel_format);
                Commit();
                WaitAll();
                return false;
            }
        }
        // Convert into a present slot of the window's presenter and queue it behind the frame's
        // work: the CPU does not wait for the GPU, so the next frame's command processing
        // overlaps this frame's GPU execution and the presenter's wait for a drawable. While
        // every slot is queued or on screen (back-pressure from the display), or while frames
        // before this one are held, the frame is converted into a held texture and handed over
        // by the Metal screen when a slot frees: no thread waits for the display.
        const double tp0 = CFAbsoluteTimeGetCurrent();
        const uint64_t seq = g_flip_next++;
        id<MTLTexture> dst = nil;
        const bool behind_held = ps4_metal_screen_frames_held();
        if (!behind_held)
            dst = (__bridge id<MTLTexture>)ps4_metal_screen_try_acquire_frame((int)width, (int)height);
        bool hold = false;
        if (!dst) {
            dst = (__bridge id<MTLTexture>)ps4_metal_screen_hold_texture((int)width, (int)height);
            hold = dst != nil;
        }
        const bool drop = !dst && (behind_held || ps4_metal_screen_frames_held());
        if (drop) {
            // no texture to hold it in while earlier frames are held: shown directly it would
            // overtake them, so it is dropped; its flip completes in order behind theirs
            ps4_metal_screen_note_held_drop();
            AfterGpu([seq, f = std::move(on_done)]() mutable { CompleteFlip(seq, std::move(f)); });
        }
        if (!dst && !drop) { // no texture to hold it in: the presenter copies this one if it can, or drops the frame
            if (!S.present_tex || S.present_tex.width != width || S.present_tex.height != height) {
                MTLTextureDescriptor* td = [MTLTextureDescriptor texture2DDescriptorWithPixelFormat:MTLPixelFormatBGRA8Unorm
                                                                                              width:width
                                                                                             height:height
                                                                                          mipmapped:NO];
                td.usage = MTLTextureUsageRenderTarget | MTLTextureUsageShaderRead;
                td.storageMode = MTLStorageModePrivate;
                id<MTLTexture> old = S.present_tex;
                S.present_tex = [S.dev newTextureWithDescriptor:td];
                if (old) ReleasedTexture(nullptr, old);
                if (S.present_tex) ResidentTexture(nullptr, S.present_tex);
            }
            dst = S.present_tex;
        }
        if (!drop) {
            EndEncoders();
            EnsureCmd();
            GnmPassDesc pd;
            pd.color[0] = {dst, nil, 0, GnmLoad::DontCare, GnmStore::Store};
            const bool linear = IsLinearVideoOut(pixel_format) && S.present_linear_pso;
            FullscreenPass(*S.be, pd, linear ? S.present_linear_pso : S.present_pso, nil, view);
            LogWork("present");
            HeldFlip* held = hold ? new HeldFlip{seq, std::move(on_done)} : nullptr;
            ps4_metal_screen_present_op op{};
            if (held && ps4_metal_screen_held_begin((__bridge void*)dst, &HeldFlipDone, held, &op) != 0) {
                on_done = std::move(held->on_done); // not taken: shown like an unheld frame below
                delete held;
                held = nullptr;
            } else if (held) {
                S.be->QueueSignal((__bridge id<MTLSharedEvent>)op.event, op.value);
                S.present_ops.push_back(op);
            }
            if (!held) {
                const int r = ps4_metal_screen_present_begin((__bridge void*)dst, &op);
                if (r < 0) RLog("present-screen", "the Metal screen could not take the frame");
                if (r == 0) {
                    if (op.copy_dst) {
                        S.be->BeginCopies();
                        S.be->CopyTexture(dst, (__bridge id<MTLTexture>)op.copy_dst);
                        S.be->EndEncoder();
                    }
                    S.be->QueueSignal((__bridge id<MTLSharedEvent>)op.event, op.value);
                    S.present_ops.push_back(op);
                    ps4_metal_screen_present_commit(&op);
                }
                ps4_metal_screen_note_backpressure(0.0);
                AfterGpu([seq, f = std::move(on_done)]() mutable { CompleteFlip(seq, std::move(f)); });
            }
        }
        S.screen_ms += (CFAbsoluteTimeGetCurrent() - tp0) * 1000.0;
        Commit();
        static const bool wait_on_present = getenv("PS4_GNM_WAIT_ON_PRESENT") != nullptr;
        static const bool async_no_fence = getenv("PS4_GNM_ASYNC_NO_FENCE") != nullptr;
        static const bool writeback_all = getenv("PS4_GNM_WRITEBACK_ALL") != nullptr;
        const bool no_fence_wait = !async_no_fence && !g_gpu_fence_state.CanSkipPresentDrain();
        if ((wait_on_present || no_fence_wait) && !writeback_all) WaitAll();
        if (writeback_all) { // experiment: make every GPU surface CPU-visible
            WaitAll();
            TextureCache* tc = S.tex;
            tc->ForEachGpuTexture(^(uint64_t a, int kind, id<MTLTexture> t) {
                if (kind == 1 && t.sampleCount == 1) tc->WriteBackColorTarget(a);
            });
        }
        {
            // Frame-time distribution (present-to-present on the submitting thread) and a
            // breakdown of every hitch (> 50 ms) so stutter causes are visible in the log.
            static double last_present = 0;
            // the threads' work since the last present: what is left of a long frame is the game's
            static uint64_t last_cp_ns = 0, last_enc_ns = 0, last_enc_cpu_ns = 0;
            const uint64_t cp_ns = ps4_gnm_peek_cp_ns(), enc_ns = encq::busy_ns.load(std::memory_order_relaxed),
                           enc_cpu_ns = encq::cpu_ns.load(std::memory_order_relaxed);
            // (the perf line takes the counters back to 0)
            auto since = [](uint64_t now, uint64_t last) { return (now >= last ? now - last : now) / 1e6; };
            static std::vector<float>& intervals = *new std::vector<float>;
            const double now_t = CFAbsoluteTimeGetCurrent();
            if (last_present > 0) {
                const double dt = (now_t - last_present) * 1000.0;
                intervals.push_back((float)dt);
                // PS4_GNM_LOG_LONG_FRAMES=<ms>: one line per frame longer than <ms> (walking
                // benchmark: counts long frames inside its own time window)
                static const double long_ms = [] {
                    const char* v = getenv("PS4_GNM_LOG_LONG_FRAMES");
                    return v ? atof(v) : 0.0;
                }();
                if (long_ms > 0 && dt > long_ms)
                    fprintf(stderr, "[gnm-draw] long frame %.1f ms (present %llu)\n", dt,
                            (unsigned long long)S.present_idx + 1);
                double host_ms[PS4_HITCH_KINDS];
                for (int k = 0; k < PS4_HITCH_KINDS; ++k) host_ms[k] = ps4_hitch_take_ns(k) / 1e6;
                if (dt > (long_ms > 0 && long_ms < 50.0 ? long_ms : 50.0))
                    fprintf(stderr, "[gnm-draw] hitch: frame %.1f ms; shaders %u (%.1f ms: gcn %.1f, metal %.1f, lookup %.1f, fn %.1f), pipelines %u (%.1f ms), "
                                    "texture uploads %u (%.1f ms), gpu uploads %u, gpu waits %.1f ms, draws waiting for shaders %u, "
                                    "kernel waits %u (%.1f ms CP, %.1f ms encoder, longest %.1f ms 0x%llx); io %.1f, vm %.1f, mtlbuf %.1f, texlock %.1f, shader_fs %.1f ms; "
                                    "all CP work %.1f, all encoder work %.1f (%.1f CPU) ms; CP waiting for the encoder %.1f, "
                                    "textures made %.1f, hashed %.1f, copied %.1f, commits %.1f, expansions %.1f ms\n",
                            dt, g_hitch.shaders, g_hitch.shader_ms, g_hitch.gcn_ms, g_hitch.mtl_ms, g_hitch.lookup_ms, g_hitch.fn_ms, g_hitch.psos, g_hitch.pso_ms, g_hitch.uploads,
                            g_hitch.upload_ms, g_hitch.gpu_uploads, g_hitch.wait_ms, g_hitch.pending_draws, g_hitch.kernel_waits,
                            g_hitch.kernel_wait_ms, g_hitch.kernel_enc_wait_ms, g_hitch.kernel_enc_max_ms,
                            (unsigned long long)g_hitch.kernel_enc_max_addr, host_ms[PS4_HITCH_IO], host_ms[PS4_HITCH_VM],
                            host_ms[PS4_HITCH_MTLBUF], host_ms[PS4_HITCH_TEXLOCK], host_ms[PS4_HITCH_SHADER_FS],
                            since(cp_ns, last_cp_ns), since(enc_ns, last_enc_ns), since(enc_cpu_ns, last_enc_cpu_ns),
                            host_ms[PS4_HITCH_CP_WAIT], host_ms[PS4_HITCH_TEX_NEW], host_ms[PS4_HITCH_TEX_HASH],
                            host_ms[PS4_HITCH_TEX_COPY], host_ms[PS4_HITCH_COMMIT], host_ms[PS4_HITCH_EXPAND]);
            } else {
                for (int k = 0; k < PS4_HITCH_KINDS; ++k) ps4_hitch_take_ns(k);
            }
            last_present = now_t;
            last_cp_ns = cp_ns, last_enc_ns = enc_ns, last_enc_cpu_ns = enc_cpu_ns;
            g_hitch = HitchStats{};
            if (intervals.size() >= 600) {
                std::vector<float> v = intervals;
                std::sort(v.begin(), v.end());
                auto pct = [&](double q) { return v[std::min(v.size() - 1, (size_t)(q * v.size()))]; };
                size_t over33 = 0, over50 = 0, over100 = 0;
                for (float x : v) {
                    over33 += x > 33.4f;
                    over50 += x > 50.0f;
                    over100 += x > 100.0f;
                }
                fprintf(stderr, "[gnm-draw] frame times over %zu frames: p50 %.1f p95 %.1f p99 %.1f max %.1f ms; "
                                ">33ms %zu, >50ms %zu, >100ms %zu\n",
                        v.size(), pct(0.50), pct(0.95), pct(0.99), v.back(), over33, over50, over100);
                ps4gnm_shader_cache::PrintStats();
                PrintCompileStats();
                intervals.clear();
            }
        }
        static uint64_t presents = 0; // from GPU targets: the frame number of captures and idle tracking
        cap::EndFrame();
        S.present_idx = presents + 1;
        DumpTargets(++presents);
        PresentStats([&](char* b, size_t n) {
            snprintf(b, n, "GPU target 0x%llx (%lux%lu fmt %lu)", (unsigned long long)addr, (unsigned long)src.width,
                     (unsigned long)src.height, (unsigned long)src.pixelFormat);
        });
        return true;
    }
}

// The texture cache belongs to the encoder: both run as encoder work (a created texture is reported
// to the residency hooks there).
bool ReplayAdoptTexture(const ps4gnm_capture::GpuTextureId& gid, const std::vector<uint8_t>* raw) {
    if (!S.enabled.load(std::memory_order_acquire) || !S.tex) return false;
    bool ok = false;
    encq::Run([&] {
        id<MTLTexture> t = S.tex->FindGpuTexture(gid, true);
        ok = t && (!raw || S.tex->WriteRaw(t, *raw));
    });
    return ok;
}

bool ReplayReadTexture(const ps4gnm_capture::GpuTextureId& gid, std::vector<uint8_t>* raw) {
    if (!S.enabled.load(std::memory_order_acquire) || !S.tex) return false;
    bool ok = false;
    encq::Run([&] {
        id<MTLTexture> t = S.tex->FindGpuTexture(gid, false);
        ok = t && S.tex->ReadRaw(t, raw);
    });
    return ok;
}

void ReplaySetMetaCleared(uint64_t cmask_address, int slice) {
    if (!S.enabled.load(std::memory_order_acquire)) return;
    // S.meta belongs to the encoder (NotifyGuestWriteImpl): set it there, behind queued work
    encq::Run([=] {
        MetaState& m = S.meta[cmask_address];
        ArmMetaClear(m, kAllMeta, S.committed_seq + 1);
        // only the slice that took it: every other slice counts as taken (slice < 0, a capture
        // without meta_cleared_slices: every slice, until ReplayDisarmMetaCleared after the pass)
        if (slice >= 0 && slice < 64) m.taken_slices = ~(1ull << slice);
    });
}

void ReplayDisarmMetaCleared(uint64_t cmask_address) {
    if (!S.enabled.load(std::memory_order_acquire)) return;
    encq::Run([=] {
        auto it = S.meta.find(cmask_address);
        if (it != S.meta.end()) it->second.cleared = false;
    });
}

uint64_t QuadIndexPoolBytes() { return g_quad_pool_reserved.load(std::memory_order_relaxed); }

uint64_t IndirectRecordOffsetsUnchecked() { return g_record_unchecked.load(std::memory_order_relaxed); }

void TestSetIndirectKernels(bool available) { g_indirect_kernels_off.store(!available, std::memory_order_relaxed); }

uint64_t ArgsPatched(bool on_cpu) { return (on_cpu ? g_args_copied : g_args_patched).load(std::memory_order_relaxed); }

uint64_t IndirectFallbacks(IndirectFallback reason, uint32_t prim) {
    if (reason >= IndirectFallback::Count) return 0;
    if (reason == IndirectFallback::Emulation) return g_indirect_emulation[prim & 31].load(std::memory_order_relaxed);
    return g_indirect_fallbacks[(size_t)reason].load(std::memory_order_relaxed);
}

uint64_t SkippedCount() { return S.n_skipped.load(std::memory_order_relaxed); }
uint64_t PendingCompileCount() { return SkippedFor(SkipReason::PendingCompile); }
uint64_t SkippedCount(SkipReason r) { return r < SkipReason::Count ? SkippedFor(r) : 0; }
const char* SkipReasonName(SkipReason r) {
    static constexpr const char* kNames[] = {
#define PS4_GNM_SKIP_NAME(e, n) n,
        PS4_GNM_SKIP_REASONS(PS4_GNM_SKIP_NAME)
#undef PS4_GNM_SKIP_NAME
    };
    static_assert(sizeof(kNames) / sizeof(kNames[0]) == (size_t)SkipReason::Count, "a name per reason");
    return r < SkipReason::Count ? kNames[(size_t)r] : "?";
}
uint64_t OnlyClearsSkippedCount() { return S.n_clear_only.load(); }

uint64_t BindUploadCount() { return S.n_bind_uploads.load(std::memory_order_relaxed); }

ImageTableStats GetImageTableStats() {
    ImageTableStats r;
    r.bound = g_table_stats.bound.load(std::memory_order_relaxed);
    r.empty = g_table_stats.empty.load(std::memory_order_relaxed);
    r.rejected = g_table_stats.rejected.load(std::memory_order_relaxed);
    r.unmapped = g_table_stats.unmapped.load(std::memory_order_relaxed);
    r.hazard_drains = g_table_stats.hazard_drains.load(std::memory_order_relaxed);
    r.hazard_completed = g_table_stats.hazard_completed.load(std::memory_order_relaxed);
    r.hazard_skips = g_table_stats.hazard_skips.load(std::memory_order_relaxed);
    return r;
}

// Destroys the backend while everything its completion handlers use is alive: the open work is
// committed and all committed work completes first (FlushImpl: Commit, WaitAll), then the
// renderer stops (S.enabled cleared; its entry points then do nothing, as before Init). Shutdown calls
// it, and so does an exit handler Init registers, for programs that return from main without
// Shutdown (gnm_replay, host tests): exit handlers registered after this file's static objects
// were constructed run before those objects are destroyed. Without it, static destruction would
// destroy the State members after `be` and the globals declared after S first, and the backend's
// destructor (Metal 4 waits for the feedback of every commit) would run the remaining
// CommitDoneFn calls against them.
//
// After a crash (the crash handler's exit(1) runs the exit handlers) it only closes the completion
// gate (CompletionGate): committing, waiting for the GPU or taking the encoder's state from a
// crashed thread can hang or fault again; BackendDelete keeps static destruction from destroying
// the backend too.
void ReleaseBackend() {
    if (ps4_host_crashing()) {
        g_completion_gate.Close();
        return;
    }
    encq::Run([] {
        if (!S.be) return;
        if (S.enabled.load(std::memory_order_acquire)) FlushImpl(true);
        S.enabled.store(false, std::memory_order_release);
        // the presenter's texture hooks go first: a late slot or held texture must not reach a dead backend
        if (ps4_metal_screen_get_device()) ps4_metal_screen_set_texture_hooks(nullptr, nullptr, nullptr);
        g_hook_be.store(nullptr, std::memory_order_release);
        // the cache's alias copies: back to its own queue, which it holds (AliasCopy needs S.be)
        if (S.tex) S.tex->SetGpuCopyHook(TextureCache::GpuCopyHook{});
        g_alias = AliasOrder{}; // its windows, and the hook goes with the backend
        S.be.reset();
    });
}

void Shutdown() {
    if (!S.enabled.load(std::memory_order_acquire)) return;
    Flush(true);
    cap::AtShutdown();
    ReleaseBackend();
}

void CaptureAtQuit() { cap::AtShutdown(); }

} // namespace ps4draw

extern "C" void ps4_gnm_guest_remapped(uint64_t addr, uint64_t size) {
    std::lock_guard<std::mutex> lk(ps4draw::g_remap_mutex);
    ps4draw::g_remapped.push_back({addr, size});
    ps4draw::g_remap_pending.store(true, std::memory_order_release);
}

// Test accessors (tests/host/gnm_guest_memory_test.mm, mode remap): the backend; the windows the
// idle sweep released; the guest window buffers alive; the upload arena's chunks (in use by the
// open command buffer plus its free list).
// The counts are read on the encoder's side (encq::Run), where the renderer changes them.
extern "C" void* ps4_gnm_debug_backend(void) { return ps4draw::S.be.get(); }
// windows the idle sweep released since startup (SweepGuestWindows; remaps are not counted)
extern "C" uint64_t ps4_gnm_debug_sweep_released(void) { return ps4draw::g_mem.released.load(); }
// Tests: maps the 64 MiB guest pages as a draw's harvest does (GmMapPages for draws); returns the
// pages mapped. *copies: read-only copies made so far (g_mem.copies).
extern "C" uint32_t ps4_gnm_debug_map_draw_pages(const uint32_t* pages, uint32_t n, uint64_t* copies) {
    size_t mapped = 0;
    ps4draw::encq::Run([&] {
        if (!ps4draw::EnsureGuestMemoryState()) return;
        ps4draw::GmMapPages(ps4draw::GmPages(pages, pages + n), nullptr, 0, &mapped);
    });
    if (copies) *copies = ps4draw::g_mem.copies.load();
    return (uint32_t)mapped;
}
extern "C" uint32_t ps4_gnm_debug_window_count(void) {
    uint32_t n = 0;
    ps4draw::encq::Run([&] { n = (uint32_t)ps4draw::S.guest_bufs.size(); });
    return n;
}
extern "C" uint32_t ps4_gnm_debug_arena_chunks(void) {
    uint32_t n = 0;
    ps4draw::encq::Run([&] {
        std::lock_guard<std::mutex> lk(ps4draw::S.arena.free_mu);
        n = (uint32_t)(ps4draw::S.arena.cur.size() + ps4draw::S.arena.free_list.size());
    });
    return n;
}

// CPU-side producers (e.g. the video decoder) report guest memory they rewrote so sampled
// textures created from it are re-uploaded. Thread-safe (TextureCache has its own lock).
extern "C" void ps4_gnm_notify_cpu_write(uint64_t addr, uint64_t size) {
    if (ps4draw::S.enabled.load(std::memory_order_acquire) && ps4draw::S.tex) ps4draw::S.tex->InvalidateRange(addr, size, false);
}

// Called by the texture cache (ps4_gnm_resources.mm) for every CPU texture upload.
extern "C" void ps4_gnm_hitch_note_upload(double ms) {
    ps4draw::g_hitch.upload_ms += ms;
    ps4draw::g_hitch.uploads++;
}

// The compile totals of the session so far as one line (GateLine); returns the number of live compiles.
extern "C" uint64_t ps4_gnm_compile_gate(char* out, size_t n) {
    uint64_t live = 0;
    const std::string s = ps4draw::GateLine(&live);
    if (out && n) snprintf(out, n, "%s", s.c_str());
    return live;
}
