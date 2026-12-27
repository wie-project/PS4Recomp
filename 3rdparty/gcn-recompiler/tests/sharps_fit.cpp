// SPDX-FileCopyrightText: Copyright 2026 PS4Recomp contributors
// SPDX-License-Identifier: GPL-2.0-or-later
//
// gcn_shader_sharps_fit against gcn_shader_find_compatible_flat on made-up shaders and draws: a
// "fits" must be one of the full lookup's too, a "does not fit" a miss there. With "bench": the
// time of one call of each.

#include <chrono>
#include <cstdio>
#include <cstdlib>
#include <cstring>
#include <random>

#include "api/gcn_shader_internal.h"
#include "shader_recompiler/ir/passes/srt.h"

using namespace Shader;
extern "C" int gcn_shader_sharps_fit(const gcn_shader* s, const uint32_t* flat, size_t flat_dw);
extern "C" int gcn_shader_build_flatbuf_simple(const gcn_shader* s, const uint32_t user_data[16], const uint8_t* mem,
                                               uint64_t mem_size, uint32_t* out, size_t out_dw,
                                               gcn_observe_read_fn observe, void* observe_ctx);

namespace {
std::mt19937 rng(20261210);
u32 R(u32 n) { return u32(rng() % n); }
bool P(u32 percent) { return R(100) < percent; }

void PutBuffer(u32* d) {
    if (P(6)) { // none
        std::memset(d, 0, 16);
        return;
    }
    static const u32 kFmt[][2] = {{4, 7}, {10, 0}, {11, 7}, {14, 7}, {14, 4}, {12, 7}};
    const auto& f = kFmt[R(6)];
    d[0] = R(1u << 20) * 256 + (P(5) ? R(4) : 0);
    d[1] = R(16) | (P(50) ? 16u : R(64) * 4) << 16 | u32(P(5)) << 31;
    d[2] = 1 + R(4096);
    d[3] = (P(80) ? 0xFACu : R(4096)) | f[1] << 12 | f[0] << 15 | R(4) << 19 | R(4) << 21;
}
void PutImage(u32* d) {
    if (P(6)) {
        std::memset(d, 0, 32);
        return;
    }
    static const u32 kFmt[][2] = {{10, 0}, {10, 9}, {12, 7}, {14, 7}, {4, 7}, {4, 4}, {35, 0}, {2, 0}, {14, 4}};
    static const u32 kType[] = {9, 9, 9, 10, 11, 13, 13, 8, 12, 14};
    const auto& f = kFmt[R(9)];
    d[0] = 0x1000 + R(1u << 24);
    d[1] = R(4) | f[0] << 20 | f[1] << 26;
    d[2] = 255 | 255u << 14;
    d[3] = (P(80) ? 0xFACu : R(4096)) | R(2) << 12 | R(4) << 16 | kType[R(10)] << 28;
    d[4] = R(8) | 255u << 13;
    d[5] = R(4);
    d[6] = d[7] = 0;
}
void PutSampler(u32* d, bool custom) {
    if (P(5)) {
        std::memset(d, 0, 16);
        return;
    }
    d[0] = R(512) | u32(P(10)) << 15 | u32(P(5)) << 20;
    d[1] = R(1u << 12);
    d[2] = P(80) ? 0 : R(1u << 14);
    d[3] = (custom && P(10) ? 3u : R(3)) << 30;
}

// A made-up shader: its resources' places in the flattened user data, in this order.
struct Made {
    gcn_shader s;
    std::vector<u32> flat;
    void Fill(std::vector<u32>& f, bool custom) const {
        u32 at = 16;
        for (size_t i = 0; i < s.info.buffers.size(); ++i, at += 4) PutBuffer(&f[at]);
        for (size_t i = 0; i < s.info.images.size(); ++i, at += 8) PutImage(&f[at]);
        for (size_t i = 0; i < s.info.samplers.size(); ++i, at += 4) PutSampler(&f[at], custom);
    }
};
template <class F>
void At(F& f, u32 at) {
    f.summary = F::Summary::SingleLoad;
    f.immediates = {};
    f.offsets = {};
    f.offsets[0] = at;
    f.load_mask = 0xFF;
    if (P(20)) { // the same place, a dword at a time
        f.summary = F::Summary::MultiLoad;
        for (u32 i = 0; i < f.offsets.size(); ++i) f.offsets[i] = at + i;
    }
}
RuntimeInfo Runtime(HwStage hw, SwStage sw) {
    RuntimeInfo r{};
    r.Initialize(hw, sw);
    return r;
}
void Make(Made& m, u32 nb, u32 ni, u32 ns, SwStage sw, HwStage hw) {
    gcn_shader& s = m.s;
    u32 at = 16;
    s.info.sw_stage = sw;
    s.info.hw_stage = hw;
    s.info.pgm_base = 0x10000;
    s.profile.needs_sampler_lod_bias = P(50);
    for (u32 i = 0; i < nb; ++i, at += 4) {
        BufferResource b{};
        At(b.sharp_fetch, at);
        b.is_formatted = P(50);
        b.buffer_type = P(8) ? BufferType::Flatbuf : BufferType::Guest;
        b.post_op = P(8) ? SharpFetchPostOp::OffsetByProgramBase : SharpFetchPostOp::None;
        s.info.buffers.push_back(b);
    }
    for (u32 i = 0; i < ni; ++i, at += 8) {
        ImageResource r{};
        At(r.sharp_fetch, at);
        r.is_array = P(20);
        r.is_written = P(15);
        r.is_depth = P(10);
        r.is_r128 = P(5);
        r.mip_fallback_mode = P(15) ? MipStorageFallbackMode::DynamicIndex : MipStorageFallbackMode::None;
        if (P(5)) r.post_op = SharpFetchPostOp::ConvertCubeTo2DArray;
        s.info.images.push_back(r);
    }
    for (u32 i = 0; i < ns; ++i, at += 4) {
        SamplerResource r{};
        At(r.sharp_fetch, at);
        if (P(10)) r.post_op = SharpFetchPostOp::ForceRepeatXyzClamp;
        s.info.samplers.push_back(r);
    }
    s.info.srt_info.flattened_bufsize_dw = at;
    m.flat.assign(at, 0);
    m.Fill(m.flat, false);
    s.info.user_data = std::span<const u32>(s.user_data);
    s.info.flattened_ud_buf = m.flat;
    s.runtime = Runtime(hw, sw);
    s.spec = StageSpecialization(s.info, s.runtime, s.profile, Backend::Bindings{});
}
bool NoMemory(void*, uint64_t, void*, uint64_t) { return false; }

// ---- gcn_shader_build_flatbuf_simple
constexpr u64 kMem = 1u << 16;
alignas(8) uint8_t g_mem[kMem];
bool ReadMem(void*, uint64_t addr, void* dst, uint64_t size) {
    if (addr == 0 || addr >= kMem || size > kMem - addr) return false;
    std::memcpy(dst, g_mem + addr, size);
    return true;
}
void NoteBytes(void* c, uint64_t addr, uint64_t size) {
    auto& seen = *static_cast<std::vector<uint8_t>*>(c);
    for (u64 i = addr; i < addr + size && i < seen.size(); ++i) seen[i] = 1;
}
void CountReads(void* c, uint64_t, uint64_t) { ++*static_cast<u64*>(c); }
// tables: how many pointers into memory, each with a run of dwords copied; far: some point outside
void MakeProgram(gcn_shader& s, uint32_t ud[16], u32 tables, bool far) {
    auto& p = s.info.srt_info.program;
    p.clear();
    u32 dst = 16;
    const auto pointer = [&] { return u32(far && P(15) ? R(1u << 17) : R(kMem / 4) * 4); };
    for (u32 i = 0; i < 16; i += 2) ud[i] = pointer(), ud[i + 1] = far && P(5) ? R(1u << 16) : 0;
    for (u64 a = 0; a + 8 <= kMem; a += 8) {
        const u64 v = P(50) ? pointer() : rng();
        std::memcpy(g_mem + a, &v, 8);
    }
    for (u32 t = 0; t < tables; ++t) {
        p.insert(p.end(), {u32(SrtOp::PushPtrUd), R(17)});
        const bool deep = P(40);
        if (deep) p.insert(p.end(), {u32(SrtOp::PushPtrImm), R(32)});
        for (u32 runs = 1 + R(3); runs; --runs) {
            u32 src = R(64);
            for (u32 n = 1 + R(12); n; --n) p.insert(p.end(), {u32(SrtOp::CopyImm), src++, dst++});
            if (P(20)) ++dst;
        }
        if (P(10)) p.insert(p.end(), {u32(SrtOp::StorePtr), dst}), dst += 2;
        if (deep) p.push_back(u32(SrtOp::PopPtr));
        p.push_back(u32(SrtOp::PopPtr));
    }
    if (P(50)) p.push_back(u32(SrtOp::End));
    s.info.srt_info.flattened_bufsize_dw = dst;
}
int TestFlat() {
    u64 same = 0, failed_reads = 0, wrong = 0;
    for (int k = 0; k < 20000; ++k) {
        gcn_shader s;
        uint32_t ud[16];
        MakeProgram(s, ud, R(6), P(50));
        const u32 dw = s.info.srt_info.flattened_bufsize_dw;
        std::vector<u32> a(dw, 0xAAAAAAAA), b(dw, 0xBBBBBBBB);
        std::vector<uint8_t> seen_a(kMem + 256), seen_b(kMem + 256);
        const bool ra = gcn_shader_build_flatbuf_tracked(&s, ud, ReadMem, nullptr, a.data(), dw, NoteBytes, &seen_a);
        const int rb = gcn_shader_build_flatbuf_simple(&s, ud, g_mem, kMem, b.data(), dw, NoteBytes, &seen_b);
        if (rb != int(ra) || a != b || seen_a != seen_b) ++wrong;
        else ++same;
        failed_reads += !ra;
        s.info.srt_info.program.insert(s.info.srt_info.program.begin(), {u32(SrtOp::Imm), 1u, u32(SrtOp::PushPtrDyn)});
        if (gcn_shader_build_flatbuf_simple(&s, ud, g_mem, kMem, b.data(), dw, NoteBytes, &seen_b) != -1) ++wrong;
    }
    std::printf("flattened user data: %llu the same (%llu with failed reads), %llu wrong\n", (unsigned long long)same,
                (unsigned long long)failed_reads, (unsigned long long)wrong);
    return wrong || !same || !failed_reads;
}
void BenchFlat() {
    for (const u32 tables : {2u, 4u}) {
        gcn_shader s;
        uint32_t ud[16];
        MakeProgram(s, ud, tables, false);
        const u32 dw = s.info.srt_info.flattened_bufsize_dw;
        std::vector<u32> a(dw);
        constexpr int kN = 400000;
        u64 ra = 0, rb = 0;
        const auto t0 = std::chrono::steady_clock::now();
        for (int i = 0; i < kN; ++i) gcn_shader_build_flatbuf_tracked(&s, ud, ReadMem, nullptr, a.data(), dw, CountReads, &ra);
        const auto t1 = std::chrono::steady_clock::now();
        for (int i = 0; i < kN; ++i) gcn_shader_build_flatbuf_simple(&s, ud, g_mem, kMem, a.data(), dw, CountReads, &rb);
        const auto t2 = std::chrono::steady_clock::now();
        std::printf("%3u dwords copied: as before %6.1f ns (%llu reads), simple %6.1f ns (%llu)\n", dw - 16,
                    std::chrono::duration<double, std::nano>(t1 - t0).count() / kN, (unsigned long long)(ra / kN),
                    std::chrono::duration<double, std::nano>(t2 - t1).count() / kN, (unsigned long long)(rb / kN));
    }
}

gcn_runtime_info CRuntime(const gcn_shader& s) {
    gcn_runtime_info c{};
    c.hw_stage = (decltype(c.hw_stage))s.runtime.hw_stage;
    c.sw_stage = (decltype(c.sw_stage))s.runtime.sw_stage;
    return c;
}
} // namespace

int main(int argc, char** argv) {
    static const std::pair<SwStage, HwStage> kStages[] = {{SwStage::Vertex, HwStage::Vertex},
                                                          {SwStage::Fragment, HwStage::Fragment},
                                                          {SwStage::Compute, HwStage::Compute}};
    if (argc > 1 && !std::strcmp(argv[1], "bench")) {
        struct Shape { u32 nb, ni, ns; };
        for (const Shape sh : {Shape{6, 0, 0}, Shape{3, 6, 4}, Shape{5, 12, 8}}) {
            Made* m = new Made;
            do {
                delete m;
                m = new Made;
                Make(*m, sh.nb, sh.ni, sh.ns, SwStage::Fragment, HwStage::Fragment);
            } while (gcn_shader_sharps_fit(&m->s, m->flat.data(), m->flat.size()) != 1);
            const gcn_runtime_info c = CRuntime(m->s);
            const gcn_shader* list[] = {&m->s};
            const uint32_t ud[16] = {};
            constexpr int kN = 400000;
            long sum = 0;
            const auto t0 = std::chrono::steady_clock::now();
            for (int i = 0; i < kN; ++i)
                sum += gcn_shader_find_compatible_flat(list, 1, ud, m->flat.data(), m->flat.size(), &c, NoMemory, nullptr);
            const auto t1 = std::chrono::steady_clock::now();
            for (int i = 0; i < kN; ++i) sum += gcn_shader_sharps_fit(&m->s, m->flat.data(), m->flat.size());
            const auto t2 = std::chrono::steady_clock::now();
            std::printf("%u buffers %2u images %u samplers: full lookup %6.1f ns, sharps_fit %6.1f ns (%ld)\n", sh.nb, sh.ni,
                        sh.ns, std::chrono::duration<double, std::nano>(t1 - t0).count() / kN,
                        std::chrono::duration<double, std::nano>(t2 - t1).count() / kN, sum);
        }
        BenchFlat();
        return 0;
    }
    const int flat_failed = TestFlat();
    u64 fits = 0, misses = 0, unanswered = 0, wrong = 0;
    for (int shader = 0; shader < 2000; ++shader) {
        Made m;
        const auto& st = kStages[R(3)];
        Make(m, R(8), R(10), R(6), st.first, st.second);
        const gcn_runtime_info c = CRuntime(m.s);
        const gcn_shader* list[] = {&m.s};
        uint32_t ud[16] = {};
        for (int draw = 0; draw < 200; ++draw) {
            std::vector<u32> f = m.flat, other(f.size());
            m.Fill(other, true);
            if (P(70)) { // a draw like the first one, but for some dwords of some resources
                for (u32 n = R(5); n; --n)
                    if (f.size() > 16) {
                        const u32 at = 16 + R(u32(f.size()) - 16);
                        f[at] = P(50) ? other[at] : f[at] ^ 1u << R(32);
                    }
            } else {
                std::copy(other.begin() + 16, other.end(), f.begin() + 16);
            }
            const int q = gcn_shader_sharps_fit(&m.s, f.data(), f.size());
            const int full = gcn_shader_find_compatible_flat(list, 1, ud, f.data(), f.size(), &c, NoMemory, nullptr);
            if (q == 1) ++fits;
            else if (q == 0) ++misses;
            else ++unanswered;
            if (q >= 0 && (q == 1) != (full == 0)) {
                if (++wrong < 10)
                    std::fprintf(stderr, "FAIL: shader %d draw %d (stage %u): sharps_fit %d, full lookup %d\n", shader, draw,
                                 u32(st.first), q, full);
            }
        }
        // not its business
        if (gcn_shader_sharps_fit(&m.s, m.flat.data(), m.flat.size() - 1) != -1 && ++wrong)
            std::fprintf(stderr, "FAIL: too little flattened user data answered\n");
        if (st.first == SwStage::Vertex) {
            m.s.info.has_fetch_shader = true;
            if (gcn_shader_sharps_fit(&m.s, m.flat.data(), m.flat.size()) != -1 && ++wrong)
                std::fprintf(stderr, "FAIL: a fetch shader's draw answered\n");
        }
        m.s.info.image_tables.emplace_back();
        if (gcn_shader_sharps_fit(&m.s, m.flat.data(), m.flat.size()) != -1 && ++wrong)
            std::fprintf(stderr, "FAIL: a T# table's draw answered\n");
    }
    std::printf("%llu fit, %llu do not, %llu left to the full lookup, %llu wrong\n", (unsigned long long)fits,
                (unsigned long long)misses, (unsigned long long)unanswered, (unsigned long long)wrong);
    return flat_failed || wrong || !fits || !misses || !unanswered;
}
