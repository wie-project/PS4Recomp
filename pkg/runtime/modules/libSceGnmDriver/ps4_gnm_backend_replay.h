// SPDX-License-Identifier: GPL-2.0-or-later
// PS4Recomp - PS4_GNM_REPLAY=1: the Metal 4 backend on a thread of its own.
//
// ReplayBackend stands where the renderer's backend stands. The encoder thread keeps everything the
// renderer decides (hazards, pending writes, the upload arena, the texture cache, its own record of
// what is bound) and each backend call becomes a command in a ring; the replay thread makes the
// calls on the real backend, in the same order. One owner per structure: the renderer never looks
// into the backend's, the backend never into the renderer's.
//
// What the renderer asks the backend is answered here without waiting:
//   OpenEncoder / EncoderSerial / CommandsOf / ...   GnmBackend's own record, kept on this side
//   CmdOpen / Target                                 EncoderShadow
//   CompletedSeq / Stats                             the backend's, which any thread may ask. A seq
//                                                    whose commit has not been replayed is not complete.
// WaitForRoom waits for the replay of the commits it counts first. Nothing else waits for the
// replay thread: a wait for the GPU is a wait for a seq committed before, and every commit and queue
// event wakes it.
//
// Lifetime: the renderer may drop an object once its call returns. Textures (and labels, events,
// allocations of residency calls) are retained in the command and released after its replay. Buffers
// are not: each is in a residency set from before its first use until its Evict, and both are
// commands of this stream, so the set still holds it when a command that uses it is replayed.
// Pipelines, samplers and depth-stencil states are not: no Metal 4 command buffer retains them, so
// the renderer already keeps them until the GPU is done.
//
// Residency calls may come from other threads (completion handlers, the presenter). The producer is
// the holder of the encoder's state (holds_state); anyone else's call goes on a list with the
// stream's position, applied at the first commit replayed after it.
//
// Direct mode (SetDirect): the calls go straight to the backend from this
// thread, for a comparison inside one run. The same bookkeeping runs in both.
#pragma once

#include <pthread.h>
#include <string.h>
#include <time.h>

#include <atomic>
#include <mutex>
#include <thread>
#include <type_traits>
#include <vector>

#include "ps4_gnm_backend.h"
#include "ps4_gnm_replay_ring.h"

namespace ps4gnm {

class ReplayBackend final : public GnmBackend {
public:
    // holds_state: whether the calling thread may record (nullptr: every call comes from one thread)
    ReplayBackend(std::unique_ptr<GnmBackend> inner, bool (*holds_state)(), unsigned log2_words = 19)
        : inner_(std::move(inner)), holds_state_(holds_state), ring_(log2_words) {
        ops_.buffer = OpBuffer;
        ops_.buffer_offset = OpBufferOffset;
        ops_.bytes = OpBytes;
        ops_.texture = OpTexture;
        ops_.sampler = OpSampler;
        ops_.use = OpUse;
    }
    ~ReplayBackend() override {
        ring_.Drain();
        ring_.Stop();
        if (thread_.joinable()) thread_.join();
        ApplyForeign(UINT64_MAX);
    }

    GnmBackendKind Kind() const override { return inner_->Kind(); }
    uint32_t Caps() const override { return inner_->Caps(); }
    bool Init(id<MTLDevice> dev, std::string* why) override {
        if (!inner_->Init(dev, why)) return false;
        thread_ = std::thread([this] { Replay(); });
        return true;
    }
    id<MTLDevice> Device() const override { return inner_->Device(); }
    id<MTLCommandQueue> SideQueue() const override { return inner_->SideQueue(); }

    // ---- statistics (the producer)
    struct Report {
        ReplayRing::Counts ring;
        uint64_t cpu_ns = 0;  // the replay thread's CPU time
        uint64_t differ = 0;  // commits where the two sides' records did not agree
        uint64_t checked = 0; // commits compared
    };
    Report GetReport() const {
        Report r;
        r.ring = ring_.GetCounts();
        r.cpu_ns = cpu_ns_.load(std::memory_order_relaxed);
        r.differ = differ_.load(std::memory_order_relaxed);
        r.checked = checked_.load(std::memory_order_relaxed);
        return r;
    }
    // Whether calls go straight to the backend (the producer; drains the ring when it changes)
    void SetDirect(bool direct) {
        if (direct == direct_) return;
        ring_.Drain();
        direct_ = direct;
    }
    // Until everything recorded has been replayed (tests).
    void DrainRing() { ring_.Drain(); }

    // ---- command buffers
    void BeginCmd(GnmCmdTarget t, NSString* label, bool encoder_status) override {
        shadow_.Begin((int)t);
        if (direct_) return inner_->BeginCmd(t, label, encoder_status);
        uint64_t* p = ring_.Reserve(kBeginCmd, (uint8_t)t, encoder_status, 1);
        p[0] = Retained(label);
    }
    bool CmdOpen(GnmCmdTarget t) const override { return shadow_.open[(int)t]; }
    void UseTarget(GnmCmdTarget t) override {
        shadow_.cur = (int)t;
        NoteEncoderTarget(t);
        if (direct_) return inner_->UseTarget(t);
        ring_.Reserve(kUseTarget, (uint8_t)t, 0, 0);
    }
    GnmCmdTarget Target() const override { return (GnmCmdTarget)shadow_.cur; }
    void CommitUpload() override {
        shadow_.CommitUpload();
        Settle();
        if (direct_) return inner_->CommitUpload();
        ring_.Reserve(kCommitUpload, 0, 0, 0);
        ring_.Wake();
    }
    void Commit(uint64_t seq, GnmCompletionFn done, void* ctx) override { CommitOn(kCommit, seq, done, ctx); }
    void CommitAsync(uint64_t seq, GnmCompletionFn done, void* ctx) override { CommitOn(kCommitAsync, seq, done, ctx); }
    uint64_t CompletedSeq() const override { return inner_->CompletedSeq(); }
    bool WaitForRoom(uint64_t committed, uint64_t max_outstanding, double timeout_ms) override {
        // The backend knows only the commits replayed so far. (The commit woke the replay thread; the
        // ring is not touched here, the caller may have let go of the encoder's state to wait.)
        if (committed >= max_outstanding) {
            const uint64_t need = committed - max_outstanding + 1;
            for (unsigned i = 0; replayed_seq_.load(std::memory_order_acquire) < need; ++i) ReplayRing::Pause(i);
        }
        return inner_->WaitForRoom(committed, max_outstanding, timeout_ms);
    }
    void QueueSignal(id<MTLSharedEvent> ev, uint64_t value) override {
        shadow_.Signal();
        Settle();
        if (direct_) return inner_->QueueSignal(ev, value);
        Event(kQueueSignal, ev, value);
    }
    void QueueWait(id<MTLSharedEvent> ev, uint64_t value) override {
        shadow_.Wait();
        Settle();
        if (direct_) return inner_->QueueWait(ev, value);
        Event(kQueueWait, ev, value);
    }

    // ---- encoders
    bool BeginRender(const GnmPassDesc& d) override {
        shadow_.BeforeWork();
        Settle();
        if (direct_) {
            if (!inner_->BeginRender(d)) return false;
            NoteEncoderOpened(GnmEncoder::Render);
            return true;
        }
        static_assert(std::is_trivially_copyable<GnmPassDesc>::value, "copied into the ring");
        uint64_t* p = ring_.Reserve(kBeginRender, 0, 0, Words(sizeof(d)));
        memcpy(p, &d, sizeof(d));
        for (const GnmAttachment& a : d.color) (void)Retained(a.tex), (void)Retained(a.resolve);
        (void)Retained(d.depth.tex);
        (void)Retained(d.stencil.tex);
        (void)Retained(d.visibility);
        (void)Retained(d.label);
        NoteEncoderOpened(GnmEncoder::Render);
        return true;
    }
    void BeginCompute(bool serial) override {
        shadow_.BeforeWork();
        Settle();
        if (direct_) inner_->BeginCompute(serial);
        else ring_.Reserve(kBeginCompute, serial, 0, 0);
        NoteEncoderOpened(GnmEncoder::Compute);
    }
    void BeginCopies() override {
        shadow_.BeforeWork();
        Settle();
        if (direct_) inner_->BeginCopies();
        else ring_.Reserve(kBeginCopies, 0, 0, 0);
        NoteEncoderOpened(GnmEncoder::Copy);
    }
    void EndEncoder() override {
        BeforeEnd(); // the renderer's last commands of a render encoder
        if (direct_) inner_->EndEncoder();
        else {
            ring_.Reserve(kEndEncoder, 0, 0, 0);
            ring_.Publish();
        }
        NoteEncoderEnded();
    }
    void SetEncoderLabel(NSString* label) override {
        if (direct_) return inner_->SetEncoderLabel(label);
        ring_.Reserve(kLabel, 0, 0, 1)[0] = Retained(label);
    }
    void Barrier(uint32_t after, uint32_t before, uint8_t scope) override {
        if (direct_) return inner_->Barrier(after, before, scope);
        ring_.Reserve(kBarrier, scope, 0, 1)[0] = (uint64_t)after << 32 | before;
    }
    // What the open pass's shaders store and its draws write (Metal 4 decides store actions and the
    // next pass's waits from them): in order with the draws, so through the ring.
    void NoteFragmentStores() override {
        if (direct_) return inner_->NoteFragmentStores();
        ring_.Reserve(kNoteFragmentStores, 0, 0, 0);
    }
    void NoteVertexStores() override {
        if (direct_) return inner_->NoteVertexStores();
        ring_.Reserve(kNoteVertexStores, 0, 0, 0);
    }
    void NotePassWrites(uint32_t bits) override {
        if (direct_) return inner_->NotePassWrites(bits);
        ring_.Reserve(kNotePassWrites, 0, 0, 1)[0] = bits;
    }
    // Metal 4 orders guest windows that alias by its encoder-start barriers: no fence (Metal4Backend).
    uint64_t AccessFence() override { return 0; }
    void WaitAccessFence(uint64_t) override {}

    // ---- pipeline and fixed-function state
    void SetRenderPipeline(id<MTLRenderPipelineState> o) override {
        if (direct_) return inner_->SetRenderPipeline(o);
        ring_.Reserve(kRenderPipeline, 0, 0, 1)[0] = Bits(o);
    }
    void SetDepthStencil(id<MTLDepthStencilState> o) override {
        if (direct_) return inner_->SetDepthStencil(o);
        ring_.Reserve(kDepthStencil, 0, 0, 1)[0] = Bits(o);
    }
    void SetComputePipeline(id<MTLComputePipelineState> o) override {
        if (direct_) return inner_->SetComputePipeline(o);
        ring_.Reserve(kComputePipeline, 0, 0, 1)[0] = Bits(o);
    }
    void SetFixed(const GnmFixedState& f, uint32_t changed) override {
        if (direct_) return inner_->SetFixed(f, changed);
        uint64_t* p = ring_.Reserve(kFixed, 0, (uint16_t)changed, Words(sizeof(f)));
        memcpy(p, &f, sizeof(f));
    }
    void SetVisibilityResultMode(MTLVisibilityResultMode mode, uint64_t offset) override {
        if (direct_) return inner_->SetVisibilityResultMode(mode, offset);
        ring_.Reserve(kVisibility, (uint8_t)mode, 0, 1)[0] = offset;
    }

    // ---- work
    void Draw(const GnmDraw& d) override {
        BeforeCommand();
        if (direct_) return inner_->Draw(d);
        static_assert(std::is_trivially_copyable<GnmDraw>::value, "copied into the ring");
        memcpy(ring_.Reserve(kDraw, 0, 0, Words(sizeof(d))), &d, sizeof(d));
        Worked();
    }
    void SetTessellationFactorBuffer(id<MTLBuffer> buf, uint64_t offset, uint64_t stride) override {
        ring_.Drain(); // Metal 4 has none: FATAL there
        inner_->SetTessellationFactorBuffer(buf, offset, stride);
    }
    void DrawPatches(uint32_t points, uint32_t start, uint32_t count, id<MTLBuffer> ib, uint64_t ib_off,
                     uint32_t instances, uint32_t base_instance) override {
        ring_.Drain();
        inner_->DrawPatches(points, start, count, ib, ib_off, instances, base_instance);
    }
    void Dispatch(MTLSize groups, MTLSize tpt) override {
        BeforeCommand();
        if (direct_) return inner_->Dispatch(groups, tpt);
        Sizes(kDispatch, groups, tpt);
    }
    void DispatchThreads(MTLSize threads, MTLSize tpt) override {
        BeforeCommand();
        if (direct_) return inner_->DispatchThreads(threads, tpt);
        Sizes(kDispatchThreads, threads, tpt);
    }
    void DispatchIndirect(id<MTLBuffer> args, uint64_t off, MTLSize tpt) override {
        BeforeCommand();
        if (direct_) return inner_->DispatchIndirect(args, off, tpt);
        uint64_t* p = ring_.Reserve(kDispatchIndirect, 0, 0, 2 + Words(sizeof(tpt)));
        p[0] = Bits(args);
        p[1] = off;
        memcpy(p + 2, &tpt, sizeof(tpt));
        Worked();
    }
    void CopyBuffer(id<MTLBuffer> src, uint64_t src_off, id<MTLBuffer> dst, uint64_t dst_off, uint64_t n) override {
        BeforeCommand();
        if (direct_) return inner_->CopyBuffer(src, src_off, dst, dst_off, n);
        uint64_t* p = ring_.Reserve(kCopyBuffer, 0, 0, 5);
        p[0] = Bits(src), p[1] = src_off, p[2] = Bits(dst), p[3] = dst_off, p[4] = n;
        Worked();
    }
    void FillBuffer(id<MTLBuffer> dst, uint64_t off, uint64_t n, uint8_t value) override {
        BeforeCommand();
        if (direct_) return inner_->FillBuffer(dst, off, n, value);
        uint64_t* p = ring_.Reserve(kFillBuffer, value, 0, 3);
        p[0] = Bits(dst), p[1] = off, p[2] = n;
        Worked();
    }
    void CopyTexture(id<MTLTexture> src, id<MTLTexture> dst) override {
        BeforeCommand();
        if (direct_) return inner_->CopyTexture(src, dst);
        uint64_t* p = ring_.Reserve(kCopyTexture, 0, 0, 2);
        p[0] = Retained(src), p[1] = Retained(dst);
        Worked();
    }
    void CopyTextureSlices(id<MTLTexture> src, uint32_t src_slice, id<MTLTexture> dst, uint32_t dst_level,
                           uint32_t slices) override {
        BeforeCommand();
        if (direct_) return inner_->CopyTextureSlices(src, src_slice, dst, dst_level, slices);
        Copy c;
        c.src_slice = src_slice, c.dst_level = dst_level, c.slices = slices;
        TextureCopy(kCopySlices, src, dst, c);
    }
    void CopyTextureRegion(id<MTLTexture> src, uint32_t src_slice, uint32_t src_level, MTLOrigin src_origin,
                           MTLSize size, id<MTLTexture> dst, uint32_t dst_slice, uint32_t dst_level,
                           MTLOrigin dst_origin) override {
        BeforeCommand();
        if (direct_)
            return inner_->CopyTextureRegion(src, src_slice, src_level, src_origin, size, dst, dst_slice, dst_level,
                                             dst_origin);
        Copy c;
        c.src_slice = src_slice, c.src_level = src_level, c.src_origin = src_origin, c.size = size;
        c.dst_slice = dst_slice, c.dst_level = dst_level, c.dst_origin = dst_origin;
        TextureCopy(kCopyRegion, src, dst, c);
    }
    void CopyTextureToBuffer(id<MTLTexture> src, MTLSize size, id<MTLBuffer> dst, uint64_t row_bytes, uint64_t dst_off,
                             uint32_t src_slice, MTLOrigin origin) override {
        BeforeCommand();
        if (direct_) return inner_->CopyTextureToBuffer(src, size, dst, row_bytes, dst_off, src_slice, origin);
        Copy c;
        c.size = size, c.buf = Bits(dst), c.row_bytes = row_bytes, c.buf_off = dst_off, c.src_slice = src_slice;
        c.src_origin = origin;
        TextureCopy(kCopyToBuffer, src, nil, c);
    }
    void CopyBufferToTexture(id<MTLBuffer> src, uint64_t src_off, uint64_t row_bytes, uint64_t image_bytes, MTLSize size,
                             id<MTLTexture> dst, uint32_t slice, uint32_t level, MTLOrigin origin) override {
        BeforeCommand();
        if (direct_)
            return inner_->CopyBufferToTexture(src, src_off, row_bytes, image_bytes, size, dst, slice, level, origin);
        Copy c;
        c.buf = Bits(src), c.buf_off = src_off, c.row_bytes = row_bytes, c.image_bytes = image_bytes, c.size = size;
        c.dst_slice = slice, c.dst_level = level, c.dst_origin = origin;
        TextureCopy(kCopyFromBuffer, nil, dst, c);
    }

    // ---- residency
    void MakeResident(id<MTLAllocation> a, GnmResidencyClass c) override {
        if (!a) return;
        if (Foreign(a, 0, (int)c)) return;
        if (direct_) return inner_->MakeResident(a, c);
        ring_.Reserve(kMakeResident, (uint8_t)c, 0, 1)[0] = Retained(a);
    }
    void Evict(id<MTLAllocation> a, uint64_t after_seq) override {
        if (!a) return;
        if (Foreign(a, after_seq, -1)) return;
        if (direct_) return inner_->Evict(a, after_seq);
        uint64_t* p = ring_.Reserve(kEvict, 0, 0, 2);
        p[0] = Retained(a);
        p[1] = after_seq;
    }
    bool IsResident(id<MTLAllocation> a) const override { return inner_->IsResident(a); } // as far as replayed

    GnmBackendStats Stats() const override { return inner_->Stats(); }
    void NoteFrameEnd() override {
        if (direct_) return inner_->NoteFrameEnd();
        ring_.Reserve(kFrameEnd, 0, 0, 0);
    }

private:
    enum Op : uint8_t {
        kBeginCmd = 1, kUseTarget, kCommitUpload, kCommit, kCommitAsync, kQueueSignal, kQueueWait,
        kBeginRender, kBeginCompute, kBeginCopies, kEndEncoder, kLabel, kBarrier,
        kRenderPipeline, kDepthStencil, kComputePipeline, kFixed, kVisibility,
        kDraw, kDispatch, kDispatchThreads, kDispatchIndirect, kCopyBuffer, kFillBuffer, kCopyTexture, kCopySlices,
        kCopyRegion, kCopyToBuffer, kCopyFromBuffer,
        kMakeResident, kEvict, kFrameEnd,
        kBindBuffer, kBindBufferOffset, kBindBytes, kBindTexture, kBindSampler, kUseResource,
        kNoteFragmentStores, kNoteVertexStores, kNotePassWrites,
    };
    struct Copy {
        MTLOrigin src_origin{}, dst_origin{};
        MTLSize size{};
        uint64_t buf = 0, buf_off = 0, row_bytes = 0, image_bytes = 0;
        uint32_t src_slice = 0, src_level = 0, dst_slice = 0, dst_level = 0, slices = 0, pad = 0;
    };
    // What both sides must agree on when a commit is replayed.
    struct Check {
        uint64_t commands[3];
        uint64_t serial[3];
        uint8_t open[3], target;
        uint32_t pad;
    };
    struct CommitCmd {
        uint64_t seq;
        GnmCompletionFn fn;
        void* ctx;
        Check check;
    };
    static constexpr size_t Words(size_t bytes) { return (bytes + 7) / 8; }
    // an object as a word: as it is, or with a reference of its own (Release takes it back)
    static uint64_t Bits(__unsafe_unretained id o) { return (uint64_t)(uintptr_t)(__bridge void*)o; }
    static uint64_t Retained(__unsafe_unretained id o) {
        if (o) CFRetain((__bridge CFTypeRef)o);
        return Bits(o);
    }
    static id Obj(uint64_t w) { return (__bridge id)(void*)(uintptr_t)w; }
    static void Release(uint64_t w) {
        if (w) CFRelease((CFTypeRef)(void*)(uintptr_t)w);
    }
    static void Release(__unsafe_unretained id o) { Release(Bits(o)); }

    // The backend ends an upload encoder that a commit finds open (EncoderShadow).
    void Settle() {
        if (!shadow_.upload_encoder_ended) return;
        shadow_.upload_encoder_ended = false;
        NoteEncoderTarget(GnmCmdTarget::Upload);
        if (OpenEncoder() != GnmEncoder::None) NoteEncoderEnded();
        NoteEncoderTarget((GnmCmdTarget)shadow_.cur);
    }
    // A draw or dispatch was recorded: seen by a replay thread that is running; one that sleeps is
    // woken every kWakeEvery.
    void Worked() {
        if (++works_ % kWakeEvery == 0) ring_.Wake();
        else if (works_ % 8 == 0) ring_.Publish();
    }
    void Event(Op op, id<MTLSharedEvent> ev, uint64_t value) {
        uint64_t* p = ring_.Reserve(op, 0, 0, 2);
        p[0] = Retained(ev);
        p[1] = value;
        ring_.Wake();
    }
    void Sizes(Op op, MTLSize a, MTLSize b) {
        uint64_t* p = ring_.Reserve(op, 0, 0, Words(sizeof(a)) * 2);
        memcpy(p, &a, sizeof(a));
        memcpy(p + Words(sizeof(a)), &b, sizeof(b));
        Worked();
    }
    void TextureCopy(Op op, id<MTLTexture> src, id<MTLTexture> dst, const Copy& c) {
        uint64_t* p = ring_.Reserve(op, 0, 0, 2 + Words(sizeof(c)));
        p[0] = Retained(src), p[1] = Retained(dst);
        memcpy(p + 2, &c, sizeof(c));
        Worked();
    }
    static Check Look(const GnmBackend& b, int target) {
        Check c{};
        for (int t = 0; t < 3; ++t) {
            c.commands[t] = b.CommandsOf((GnmCmdTarget)t);
            c.serial[t] = b.EncoderSerialOf((GnmCmdTarget)t);
            c.open[t] = b.CmdOpen((GnmCmdTarget)t);
        }
        c.target = (uint8_t)target;
        return c;
    }
    void CommitOn(Op op, uint64_t seq, GnmCompletionFn done, void* ctx) {
        const Check check = Look(*this, shadow_.cur);
        if (op == kCommit) shadow_.Commit();
        else shadow_.CommitAsync();
        Settle();
        if (direct_) return RunCommit(op, CommitCmd{seq, done, ctx, check}, UINT64_MAX);
        const CommitCmd c{seq, done, ctx, check};
        memcpy(ring_.Reserve(op, 0, 0, Words(sizeof(c))), &c, sizeof(c));
        ring_.Wake();
    }
    // (the replay thread, or the producer in direct mode)
    void RunCommit(Op op, const CommitCmd& c, uint64_t pos) {
        const Check now = Look(*inner_, (int)inner_->Target());
        checked_.fetch_add(1, std::memory_order_relaxed);
        if (memcmp(&now, &c.check, sizeof(now)) && differ_.fetch_add(1, std::memory_order_relaxed) < 8)
            fprintf(stderr, "[gnm-replay] seq %llu: the two sides differ: recorded commands %llu %llu %llu serials %llu "
                            "%llu %llu open %d%d%d target %d, replayed %llu %llu %llu, %llu %llu %llu, %d%d%d, %d\n",
                    (unsigned long long)c.seq, (unsigned long long)c.check.commands[0],
                    (unsigned long long)c.check.commands[1], (unsigned long long)c.check.commands[2],
                    (unsigned long long)c.check.serial[0], (unsigned long long)c.check.serial[1],
                    (unsigned long long)c.check.serial[2], c.check.open[0], c.check.open[1], c.check.open[2],
                    c.check.target, (unsigned long long)now.commands[0], (unsigned long long)now.commands[1],
                    (unsigned long long)now.commands[2], (unsigned long long)now.serial[0],
                    (unsigned long long)now.serial[1], (unsigned long long)now.serial[2], now.open[0], now.open[1],
                    now.open[2], now.target);
        ApplyForeign(pos);
        if (op == kCommit) inner_->Commit(c.seq, c.fn, c.ctx);
        else inner_->CommitAsync(c.seq, c.fn, c.ctx);
        replayed_seq_.store(c.seq, std::memory_order_release);
    }

    // ---- residency calls of other threads
    struct ForeignCall {
        uint64_t pos;
        id<MTLAllocation> a;
        uint64_t after_seq;
        int cls; // GnmResidencyClass, -1: Evict
    };
    bool Foreign(id<MTLAllocation> a, uint64_t after_seq, int cls) {
        if (!holds_state_ || holds_state_()) return false;
        std::lock_guard<std::mutex> lk(foreign_mu_);
        foreign_.push_back({ring_.Published(), a, after_seq, cls});
        foreign_n_.store(foreign_.size(), std::memory_order_release);
        return true;
    }
    void ApplyForeign(uint64_t pos) {
        if (!foreign_n_.load(std::memory_order_acquire)) return;
        std::lock_guard<std::mutex> lk(foreign_mu_);
        size_t k = 0;
        for (; k < foreign_.size() && foreign_[k].pos <= pos; ++k) {
            const ForeignCall& f = foreign_[k];
            if (f.cls < 0) inner_->Evict(f.a, f.after_seq);
            else inner_->MakeResident(f.a, (GnmResidencyClass)f.cls);
        }
        foreign_.erase(foreign_.begin(), foreign_.begin() + (ptrdiff_t)k);
        foreign_n_.store(foreign_.size(), std::memory_order_release);
    }

    // ---- the bind operations
    static ReplayBackend* Self(GnmBackend* b) { return static_cast<ReplayBackend*>(b); }
    static void OpBuffer(GnmBackend* b, GnmStage st, uint32_t slot, __unsafe_unretained id<MTLBuffer> buf, uint64_t off) {
        ReplayBackend* r = Self(b);
        if (r->direct_) return r->inner_->BindBuffer(st, slot, buf, off);
        uint64_t* p = r->ring_.Reserve(kBindBuffer, (uint8_t)st, (uint16_t)slot, 2);
        p[0] = Bits(buf);
        p[1] = off;
    }
    static void OpBufferOffset(GnmBackend* b, GnmStage st, uint32_t slot, uint64_t off) {
        ReplayBackend* r = Self(b);
        if (r->direct_) return r->inner_->BindBufferOffset(st, slot, off);
        r->ring_.Reserve(kBindBufferOffset, (uint8_t)st, (uint16_t)slot, 1)[0] = off;
    }
    static void OpBytes(GnmBackend* b, GnmStage st, uint32_t slot, const void* src, size_t n) {
        ReplayBackend* r = Self(b);
        if (r->direct_) return r->inner_->BindBytes(st, slot, src, n);
        uint64_t* p = r->ring_.Reserve(kBindBytes, (uint8_t)st, (uint16_t)slot, 1 + Words(n));
        p[0] = n;
        memcpy(p + 1, src, n);
    }
    static void OpTexture(GnmBackend* b, GnmStage st, uint32_t slot, __unsafe_unretained id<MTLTexture> t) {
        ReplayBackend* r = Self(b);
        if (r->direct_) return r->inner_->BindTexture(st, slot, t);
        r->ring_.Reserve(kBindTexture, (uint8_t)st, (uint16_t)slot, 1)[0] = Retained(t);
    }
    static void OpSampler(GnmBackend* b, GnmStage st, uint32_t slot, __unsafe_unretained id<MTLSamplerState> s) {
        ReplayBackend* r = Self(b);
        if (r->direct_) return r->inner_->BindSampler(st, slot, s);
        r->ring_.Reserve(kBindSampler, (uint8_t)st, (uint16_t)slot, 1)[0] = Bits(s);
    }
    static void OpUse(GnmBackend* b, GnmStage st, __unsafe_unretained id<MTLResource> o, bool written) {
        ReplayBackend* r = Self(b);
        if (r->direct_) return r->inner_->UseResource(st, o, written);
        r->ring_.Reserve(kUseResource, (uint8_t)st, written, 1)[0] = Retained(o);
    }

    // ---- the replay thread
    void Replay() {
        pthread_setname_np("GNM Replay");
        // on the frame's critical path, as the encoder thread
        pthread_set_qos_class_self_np(QOS_CLASS_USER_INTERACTIVE, 0);
        while (ring_.WaitForWork()) {
            @autoreleasepool {
                ring_.Run([this](const ReplayRing::Cmd& c, const uint64_t* p, uint64_t pos) { Exec(c, p, pos); });
            }
        }
    }
    template <class T>
    static T Read(const uint64_t* p) {
        T v;
        memcpy(&v, p, sizeof(v));
        return v;
    }
    void Exec(const ReplayRing::Cmd& c, const uint64_t* p, uint64_t pos) {
        GnmBackend& be = *inner_;
        const GnmStage st = (GnmStage)c.a;
        switch ((Op)c.op) {
        case kBindBuffer: be.BindBuffer(st, c.b, Obj(p[0]), p[1]); break;
        case kBindBufferOffset: be.BindBufferOffset(st, c.b, p[0]); break;
        case kBindBytes: be.BindBytes(st, c.b, p + 1, (size_t)p[0]); break;
        case kBindTexture:
            be.BindTexture(st, c.b, Obj(p[0]));
            Release(p[0]);
            break;
        case kBindSampler: be.BindSampler(st, c.b, Obj(p[0])); break;
        case kUseResource:
            be.UseResource(st, Obj(p[0]), c.b != 0);
            Release(p[0]);
            break;
        case kDraw: be.Draw(Read<GnmDraw>(p)); break;
        case kRenderPipeline: be.SetRenderPipeline(Obj(p[0])); break;
        case kDepthStencil: be.SetDepthStencil(Obj(p[0])); break;
        case kComputePipeline: be.SetComputePipeline(Obj(p[0])); break;
        case kFixed: be.SetFixed(Read<GnmFixedState>(p), c.b); break;
        case kVisibility: be.SetVisibilityResultMode((MTLVisibilityResultMode)c.a, p[0]); break;
        case kDispatch: be.Dispatch(Read<MTLSize>(p), Read<MTLSize>(p + Words(sizeof(MTLSize)))); break;
        case kDispatchThreads: be.DispatchThreads(Read<MTLSize>(p), Read<MTLSize>(p + Words(sizeof(MTLSize)))); break;
        case kDispatchIndirect: be.DispatchIndirect(Obj(p[0]), p[1], Read<MTLSize>(p + 2)); break;
        case kBarrier: be.Barrier((uint32_t)(p[0] >> 32), (uint32_t)p[0], c.a); break;
        case kNoteFragmentStores: be.NoteFragmentStores(); break;
        case kNoteVertexStores: be.NoteVertexStores(); break;
        case kNotePassWrites: be.NotePassWrites((uint32_t)p[0]); break;
        case kBeginCmd:
            be.BeginCmd((GnmCmdTarget)c.a, Obj(p[0]), c.b != 0);
            Release(p[0]);
            break;
        case kUseTarget: be.UseTarget((GnmCmdTarget)c.a); break;
        case kCommitUpload: be.CommitUpload(); break;
        case kCommit:
        case kCommitAsync: {
            RunCommit((Op)c.op, Read<CommitCmd>(p), pos);
            cpu_ns_.store(clock_gettime_nsec_np(CLOCK_THREAD_CPUTIME_ID), std::memory_order_relaxed);
            break;
        }
        case kQueueSignal:
            be.QueueSignal(Obj(p[0]), p[1]);
            Release(p[0]);
            break;
        case kQueueWait:
            be.QueueWait(Obj(p[0]), p[1]);
            Release(p[0]);
            break;
        case kBeginRender: {
            const GnmPassDesc d = Read<GnmPassDesc>(p);
            if (!be.BeginRender(d)) fprintf(stderr, "[gnm-replay] a render encoder could not be made\n");
            for (const GnmAttachment& a : d.color) Release(a.tex), Release(a.resolve);
            Release(d.depth.tex);
            Release(d.stencil.tex);
            Release(d.visibility);
            Release(d.label);
            break;
        }
        case kBeginCompute: be.BeginCompute(c.a != 0); break;
        case kBeginCopies: be.BeginCopies(); break;
        case kEndEncoder: be.EndEncoder(); break;
        case kLabel:
            be.SetEncoderLabel(Obj(p[0]));
            Release(p[0]);
            break;
        case kCopyBuffer: be.CopyBuffer(Obj(p[0]), p[1], Obj(p[2]), p[3], p[4]); break;
        case kFillBuffer: be.FillBuffer(Obj(p[0]), p[1], p[2], c.a); break;
        case kCopyTexture:
            be.CopyTexture(Obj(p[0]), Obj(p[1]));
            Release(p[0]);
            Release(p[1]);
            break;
        case kCopySlices:
        case kCopyRegion:
        case kCopyToBuffer:
        case kCopyFromBuffer: {
            const Copy k = Read<Copy>(p + 2);
            __unsafe_unretained id src = Obj(p[0]);
            __unsafe_unretained id dst = Obj(p[1]);
            if (c.op == kCopySlices) be.CopyTextureSlices(src, k.src_slice, dst, k.dst_level, k.slices);
            else if (c.op == kCopyRegion)
                be.CopyTextureRegion(src, k.src_slice, k.src_level, k.src_origin, k.size, dst, k.dst_slice, k.dst_level,
                                     k.dst_origin);
            else if (c.op == kCopyToBuffer)
                be.CopyTextureToBuffer(src, k.size, Obj(k.buf), k.row_bytes, k.buf_off, k.src_slice, k.src_origin);
            else
                be.CopyBufferToTexture(Obj(k.buf), k.buf_off, k.row_bytes, k.image_bytes, k.size, dst, k.dst_slice,
                                       k.dst_level, k.dst_origin);
            Release(p[0]);
            Release(p[1]);
            break;
        }
        case kMakeResident:
            be.MakeResident(Obj(p[0]), (GnmResidencyClass)c.a);
            Release(p[0]);
            break;
        case kEvict:
            be.Evict(Obj(p[0]), p[1]);
            Release(p[0]);
            break;
        case kFrameEnd: be.NoteFrameEnd(); break;
        default:
            fprintf(stderr, "[gnm-draw] FATAL: ReplayBackend: command %u in the ring\n", c.op);
            abort();
        }
    }

    static constexpr uint64_t kWakeEvery = 128;
    std::unique_ptr<GnmBackend> inner_;
    bool (*const holds_state_)();
    ReplayRing ring_;
    // the producer's
    EncoderShadow shadow_;
    bool direct_ = false;
    uint64_t works_ = 0;
    // written by the side that runs the commits
    std::atomic<uint64_t> replayed_seq_{0}, cpu_ns_{0}, differ_{0}, checked_{0};
    std::mutex foreign_mu_; // a leaf, but for the backend's own locks
    std::vector<ForeignCall> foreign_;
    std::atomic<size_t> foreign_n_{0};
    std::thread thread_;
};

} // namespace ps4gnm
