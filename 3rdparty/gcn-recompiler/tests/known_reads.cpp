// SPDX-FileCopyrightText: Copyright 2026 PS4Recomp contributors
// SPDX-License-Identifier: GPL-2.0-or-later
//
// A draw's flattened user data while fills of its tables are queued that the GPU has not done yet
// (GnmKnownWrites of the GNM driver): through the recompiler's own pointer walk, each draw has to
// get what the fills before it in command order leave there, and none after it; and nothing but the
// GPU may write the memory. The recompiler reads memory by itself where it is given the reader of
// gcn_set_direct_guest_memory, so that one must not be it: the walk then never sees the fills.

#include <cstdio>
#include <cstdlib>
#include <cstring>
#include <deque>
#include <random>
#include <vector>

#include "api/gcn_shader_internal.h"
#include "ps4_gnm_record_writes.h"
#include "shader_recompiler/ir/passes/srt.h"

using namespace Shader;
using ps4gnm::GnmKnownWrites;

namespace {
constexpr u64 kMem = 1u << 16;
alignas(8) uint8_t g_mem[kMem];   // guest memory
alignas(8) uint8_t g_ideal[kMem]; // as it is once all that is queued so far is done
GnmKnownWrites g_known;
u64 g_completed = 0;

void Check(bool ok, const char* what) {
    if (ok) return;
    std::fprintf(stderr, "FAIL: %s\n", what);
    std::exit(1);
}

bool Read(const uint8_t* mem, uint64_t addr, void* dst, uint64_t size) {
    if (addr == 0 || addr >= kMem || size > kMem - addr) return false;
    std::memcpy(dst, mem + addr, size);
    return true;
}
bool ReadIdeal(void*, uint64_t addr, void* dst, uint64_t size) { return Read(g_ideal, addr, dst, size); }
// The driver's ReadGuest: it lays the fills over what it reads, where it is asked.
bool ReadGuest(void*, uint64_t addr, void* dst, uint64_t size) {
    if (!Read(g_mem, addr, dst, size)) return false;
    g_known.Apply(addr, dst, size, g_completed);
    return true;
}
// Its ReadGuestKnown.
__attribute__((noinline)) bool ReadGuestKnown(void* c, uint64_t addr, void* dst, uint64_t size) {
    return ReadGuest(c, addr, dst, size);
}

constexpr u64 kBlock = 0x4000;      // the constants block that is filled again and again
constexpr u32 kBlockDwords = 704;   // 2,816 bytes
constexpr u32 kPointerAt = 8;       // a pointer in it, to one of the tables below
constexpr u32 kMatrixAt = 32;       // 64 bytes of it every draw takes
constexpr u64 kTables = 0x8000;     // 16 tables of 64 bytes nothing writes
constexpr u32 kFlat = 16 + 16 + 4;

void MakeShader(gcn_shader& s, uint32_t ud[16]) {
    std::memset(ud, 0, 64);
    ud[0] = u32(kBlock);
    auto& p = s.info.srt_info.program;
    p = {u32(SrtOp::PushPtrUd), 0u};
    for (u32 i = 0; i < 16; ++i) p.insert(p.end(), {u32(SrtOp::CopyImm), kMatrixAt + i, 16 + i});
    p.insert(p.end(), {u32(SrtOp::PushPtrImm), kPointerAt});
    for (u32 i = 0; i < 4; ++i) p.insert(p.end(), {u32(SrtOp::CopyImm), i, 32 + i});
    p.insert(p.end(), {u32(SrtOp::PopPtr), u32(SrtOp::PopPtr), u32(SrtOp::End)});
    s.info.srt_info.flattened_bufsize_dw = kFlat;
}

std::vector<u32> Flat(const gcn_shader& s, const uint32_t ud[16], gcn_read_guest_fn read) {
    std::vector<u32> flat(kFlat);
    Check(gcn_shader_build_flatbuf_tracked(&s, ud, read, nullptr, flat.data(), flat.size(), nullptr, nullptr),
          "the walk reads all it is to read");
    return flat;
}

std::vector<u32> FillWords(u32 value, u32 table) {
    std::vector<u32> w(kBlockDwords);
    for (u32 i = 0; i < kBlockDwords; ++i) w[i] = value * 1000 + i;
    w[kPointerAt] = u32(kTables + table * 64);
    w[kPointerAt + 1] = 0;
    return w;
}

// fill, draw, fill, draw; the GPU has done neither.
void Order(const gcn_shader& s, const uint32_t ud[16]) {
    const auto memory = std::vector<uint8_t>(g_mem, g_mem + kMem);
    auto first = g_known.Note(kBlock, FillWords(1, 3));
    const std::vector<u32> a = Flat(s, ud, ReadGuestKnown);
    auto second = g_known.Note(kBlock, FillWords(2, 5));
    const std::vector<u32> b = Flat(s, ud, ReadGuestKnown);
    Check(a[16] == 1000 + kMatrixAt && a[31] == 1000 + kMatrixAt + 15, "the draw after the first fill has its values");
    Check(b[16] == 2000 + kMatrixAt && b[31] == 2000 + kMatrixAt + 15, "the draw after the second has the second's");
    u32 table[2];
    std::memcpy(&table[0], g_mem + kTables + 3 * 64, 4);
    std::memcpy(&table[1], g_mem + kTables + 5 * 64, 4);
    Check(a[32] == table[0] && b[32] == table[1], "and follows the pointer of its own fill");
    Check(std::memcmp(memory.data(), g_mem, kMem) == 0, "guest memory is as it was: the GPU has done nothing yet");

    // What went wrong: the reader the recompiler reads memory for by itself is never asked.
    const std::vector<u32> plain = Flat(s, ud, ReadGuest);
    u32 old;
    std::memcpy(&old, g_mem + kBlock + kMatrixAt * 4, 4);
    Check(plain[16] == old && plain[16] != b[16], "the reader given to gcn_set_direct_guest_memory misses the fills");

    // The GPU does the first one: a draw now is still after the second.
    std::memcpy(g_mem + kBlock, first->words.data(), first->Bytes());
    first->seq = g_completed = 1;
    Check(Flat(s, ud, ReadGuestKnown) == b, "the first one done in memory: still the second's values");
    std::memcpy(g_mem + kBlock, second->words.data(), second->Bytes());
    second->seq = g_completed = 2;
    g_known.Prune(g_completed);
    Check(g_known.Empty() && Flat(s, ud, ReadGuestKnown) == b, "both done: memory has them");

    // The CPU writes into what a fill is to write: no longer known, so memory is what is read (and waited for).
    g_known.Note(kBlock, FillWords(3, 1));
    Check(Flat(s, ud, ReadGuestKnown) != b, "a third fill");
    Check(g_known.Drop(kBlock + kBlockDwords * 4, 64) == 0 && g_known.Drop(kBlock - 4, 4) == 0, "a write beside it drops nothing");
    Check(g_known.Drop(kBlock + 4, 4) == 1 && g_known.Empty(), "one into it drops it");
    Check(Flat(s, ud, ReadGuestKnown) == b, "then memory is what counts");
}

// A long stream of them: the CP ahead of the GPU by a changing number of them.
void Stream(const gcn_shader& s, const uint32_t ud[16]) {
    struct Work {
        std::shared_ptr<GnmKnownWrites::Write> fill; // null: a draw
        u32 wants = 0;                                // a draw: the block's first dword, which the GPU has to find
        u64 seq = 0;
    };
    std::mt19937_64 rng(0x5107);
    std::deque<Work> gpu;
    u64 committed = g_completed, plain_wrong = 0, draws = 0;
    std::memcpy(g_ideal, g_mem, kMem);
    for (u32 step = 0, value = 10; step < 60000; ++step) {
        const u32 op = u32(rng() % 16);
        if (op < 2) {
            Work w;
            w.fill = g_known.Note(kBlock, FillWords(++value, u32(rng() % 16)));
            w.seq = committed + 1;
            std::memcpy(g_ideal + kBlock, w.fill->words.data(), w.fill->Bytes());
            w.fill->seq = w.seq;
            gpu.push_back(std::move(w));
        } else if (op < 10) {
            const std::vector<u32> want = Flat(s, ud, ReadIdeal);
            Check(Flat(s, ud, ReadGuestKnown) == want, "a draw gets the fills before it, and no other");
            plain_wrong += Flat(s, ud, ReadGuest) != want;
            Work w;
            std::memcpy(&w.wants, g_ideal + kBlock, 4);
            w.seq = committed + 1;
            gpu.push_back(std::move(w));
            ++draws;
        } else if (op < 12) {
            ++committed;
        } else if (op < 15) { // the GPU does what was given to it, in order
            const u64 upto = g_completed + rng() % (committed - g_completed + 1);
            for (; !gpu.empty() && gpu.front().seq <= upto; gpu.pop_front()) {
                const Work& w = gpu.front();
                if (w.fill) {
                    std::memcpy(g_mem + kBlock, w.fill->words.data(), w.fill->Bytes());
                } else {
                    u32 is;
                    std::memcpy(&is, g_mem + kBlock, 4);
                    Check(is == w.wants, "the GPU finds at the draw's place what is to be there");
                }
            }
            g_completed = upto;
        } else {
            g_known.Prune(g_completed);
        }
    }
    Check(draws > 10000 && plain_wrong * 4 > draws, "memory did lag behind for many of the draws");
    std::printf("PASS known reads: %llu draws right; from memory alone %llu of them would be wrong\n", (unsigned long long)draws,
                (unsigned long long)plain_wrong);
}
} // namespace

int main() {
    std::mt19937 rng(7);
    for (u64 a = 0; a + 4 <= kMem; a += 4) {
        const u32 v = u32(rng());
        std::memcpy(g_mem + a, &v, 4);
    }
    const u32 start[2] = {u32(kTables), 0}; // a pointer that can be followed before the first fill too
    std::memcpy(g_mem + kBlock + kPointerAt * 4, start, 8);
    gcn_set_direct_guest_memory(ReadGuest, nullptr, g_mem, kMem); // as the driver does
    gcn_shader s;
    uint32_t ud[16];
    MakeShader(s, ud);
    Order(s, ud);
    Stream(s, ud);
    return 0;
}
