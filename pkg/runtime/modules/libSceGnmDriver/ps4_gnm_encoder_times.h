// SPDX-License-Identifier: GPL-2.0-or-later
// PS4Recomp - GPU time per encoder label (PS4_GNM_ENCODER_TIMES=1, debug, Metal 3). Timestamps are
// sampled at encoder boundaries only: no extra command buffers, waits or readbacks. With
// PS4_GNM_LABELS=1 every dispatch and render pass is an encoder of its own.
#pragma once

#import <Metal/Metal.h>

#include <stdint.h>
#include <stdio.h>
#include <stdlib.h>

#include <algorithm>
#include <map>
#include <memory>
#include <mutex>
#include <string>
#include <utility>
#include <vector>

namespace ps4gnm {

class EncoderTimes {
public:
    static constexpr uint32_t kMaxEncoders = 256; // per command buffer; later ones are not timed
    struct Span {
        uint64_t start, end;
        uint32_t entry;
    };
    // The time during which anything ran, split equally between the spans active at each moment:
    // the shares of concurrent work add up to the busy time.
    static std::vector<double> Share(const std::vector<Span>& spans, size_t entries) {
        std::vector<double> out(entries);
        std::vector<std::pair<uint64_t, int>> ev; // time, entry + 1 (start) or -(entry + 1) (end)
        for (const Span& s : spans) {
            if (s.end <= s.start) continue;
            ev.push_back({s.start, (int)s.entry + 1});
            ev.push_back({s.end, -(int)s.entry - 1});
        }
        std::sort(ev.begin(), ev.end());
        std::vector<int> active;
        uint64_t last = 0;
        for (const auto& [t, e] : ev) {
            for (int a : active) out[a] += (double)(t - last) / active.size();
            last = t;
            if (e > 0) active.push_back(e - 1);
            else active.erase(std::find(active.begin(), active.end(), -e - 1));
        }
        return out;
    }

    struct Cmd {
        id<MTLCounterSampleBuffer> samples;
        std::vector<std::string> labels;
        std::vector<bool> render;
    };

    // nil when off or when the device cannot sample at stage boundaries
    static std::shared_ptr<EncoderTimes> Make(id<MTLDevice> dev);
    std::shared_ptr<Cmd> Begin();
    static void Attach(Cmd& c, MTLRenderPassDescriptor* d, NSString* label);
    static void Attach(Cmd& c, MTLComputePassDescriptor* d);
    static void Attach(Cmd& c, MTLBlitPassDescriptor* d);
    // After the command buffer's work completed (any thread).
    void Finish(const std::shared_ptr<Cmd>& c);
    // A line per label with its mean over `frames` frames, the most expensive first; then starts over.
    void Print(uint64_t frames);
    double TotalNs() {
        std::lock_guard<std::mutex> lk(mu_);
        double ns = 0;
        for (const auto& s : sums_) ns += s.second.ns;
        return ns;
    }

private:
    id<MTLDevice> dev_;
    id<MTLCounterSet> set_;
    std::mutex mu_; // below
    std::vector<id<MTLCounterSampleBuffer>> free_;
    struct Sum {
        double ns = 0;
        uint64_t n = 0;
    };
    std::map<std::string, Sum> sums_;
    uint64_t untimed_ = 0;
};


inline std::shared_ptr<EncoderTimes> EncoderTimes::Make(id<MTLDevice> dev) {
    if (!getenv("PS4_GNM_ENCODER_TIMES")) return nullptr;
    auto t = std::make_shared<EncoderTimes>();
    t->dev_ = dev;
    for (id<MTLCounterSet> s in dev.counterSets)
        if ([s.name isEqualToString:MTLCommonCounterSetTimestamp]) t->set_ = s;
    if (!t->set_ || ![dev supportsCounterSampling:MTLCounterSamplingPointAtStageBoundary]) {
        fprintf(stderr, "[gnm-gpu] PS4_GNM_ENCODER_TIMES: the device samples no timestamps at stage boundaries; ignored\n");
        return nullptr;
    }
    return t;
}

inline std::shared_ptr<EncoderTimes::Cmd> EncoderTimes::Begin() {
    auto c = std::make_shared<Cmd>();
    std::lock_guard<std::mutex> lk(mu_);
    if (!free_.empty()) {
        c->samples = free_.back();
        free_.pop_back();
        return c;
    }
    MTLCounterSampleBufferDescriptor* d = [MTLCounterSampleBufferDescriptor new];
    d.counterSet = set_;
    d.storageMode = MTLStorageModeShared;
    d.sampleCount = 4 * kMaxEncoders;
    NSError* e = nil;
    c->samples = [dev_ newCounterSampleBufferWithDescriptor:d error:&e];
    if (!c->samples && !untimed_++)
        fprintf(stderr, "[gnm-gpu] no sample buffer: %s\n", e.localizedDescription.UTF8String);
    return c;
}

// Appends an encoder; its first sample index, or -1 when it cannot be timed.
inline int AddEncoder(EncoderTimes::Cmd& c, bool render, const char* label) {
    c.labels.push_back(label);
    c.render.push_back(render);
    if (!c.samples || c.labels.size() > EncoderTimes::kMaxEncoders) return -1;
    return (int)(4 * (c.labels.size() - 1));
}

inline void EncoderTimes::Attach(Cmd& c, MTLRenderPassDescriptor* d, NSString* label) {
    const int i = AddEncoder(c, true, label ? label.UTF8String : "render");
    if (i < 0) return;
    MTLRenderPassSampleBufferAttachmentDescriptor* a = d.sampleBufferAttachments[0];
    a.sampleBuffer = c.samples;
    a.startOfVertexSampleIndex = i;
    a.endOfVertexSampleIndex = i + 1;
    a.startOfFragmentSampleIndex = i + 2;
    a.endOfFragmentSampleIndex = i + 3;
}

inline void EncoderTimes::Attach(Cmd& c, MTLComputePassDescriptor* d) {
    const int i = AddEncoder(c, false, "compute");
    if (i < 0) return;
    MTLComputePassSampleBufferAttachmentDescriptor* a = d.sampleBufferAttachments[0];
    a.sampleBuffer = c.samples;
    a.startOfEncoderSampleIndex = i;
    a.endOfEncoderSampleIndex = i + 1;
}

inline void EncoderTimes::Attach(Cmd& c, MTLBlitPassDescriptor* d) {
    const int i = AddEncoder(c, false, "copy");
    if (i < 0) return;
    MTLBlitPassSampleBufferAttachmentDescriptor* a = d.sampleBufferAttachments[0];
    a.sampleBuffer = c.samples;
    a.startOfEncoderSampleIndex = i;
    a.endOfEncoderSampleIndex = i + 1;
}

inline void EncoderTimes::Finish(const std::shared_ptr<Cmd>& c) {
    const size_t n = c->labels.size(), timed = c->samples ? std::min<size_t>(n, kMaxEncoders) : 0;
    NSData* data = timed ? [c->samples resolveCounterRange:NSMakeRange(0, 4 * timed)] : nil;
    const bool ok = data.length >= 4 * timed * sizeof(MTLCounterResultTimestamp);
    const auto* r = (const MTLCounterResultTimestamp*)data.bytes;
    std::vector<Span> spans;
    for (size_t i = 0; ok && i < timed; ++i) {
        for (size_t k = 0; k < (c->render[i] ? 2u : 1u); ++k) {
            const uint64_t a = r[4 * i + 2 * k].timestamp, b = r[4 * i + 2 * k + 1].timestamp;
            // 0: the stage did not run (an encoder without commands); an error value is not a time
            if (a && b && a != MTLCounterErrorValue && b != MTLCounterErrorValue) spans.push_back({a, b, (uint32_t)i});
        }
    }
    const std::vector<double> share = Share(spans, timed);
    std::lock_guard<std::mutex> lk(mu_);
    for (size_t i = 0; i < timed; ++i) {
        Sum& s = sums_[c->labels[i]];
        s.ns += share[i];
        s.n++;
    }
    untimed_ += n - timed;
    if (c->samples) free_.push_back(c->samples);
}

inline void EncoderTimes::Print(uint64_t frames) {
    std::vector<std::pair<std::string, Sum>> v;
    uint64_t untimed;
    {
        std::lock_guard<std::mutex> lk(mu_);
        v.assign(sums_.begin(), sums_.end());
        sums_.clear();
        untimed = untimed_;
        untimed_ = 0;
    }
    std::sort(v.begin(), v.end(), [](const auto& a, const auto& b) { return a.second.ns > b.second.ns; });
    double all = 0;
    for (const auto& s : v) all += s.second.ns;
    fprintf(stderr, "[gnm-gpu] encoder times: %.2f ms per frame, %zu labels, %.2f encoders per frame not timed\n",
            all / 1e6 / frames, v.size(), (double)untimed / frames);
    for (size_t i = 0; i < std::min<size_t>(v.size(), 50); ++i)
        fprintf(stderr, "[gnm-gpu] %7.3f ms %5.1f%% %6.2f per frame: %s\n", v[i].second.ns / 1e6 / frames,
                100 * v[i].second.ns / std::max(all, 1.0), (double)v[i].second.n / frames, v[i].first.c_str());
}

} // namespace ps4gnm
