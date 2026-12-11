// SPDX-FileCopyrightText: Copyright 2026 PS4Recomp contributors
// SPDX-License-Identifier: GPL-2.0-or-later

#include <algorithm>
#include <array>
#include <cstdio>
#include <cstdlib>
#include <cstring>
#include <initializer_list>
#include <vector>

#include "shader_recompiler/ir/passes/srt.h"
#include "shader_recompiler/info.h"

namespace {
using Shader::LoopCompare;
using Shader::SrtOp;
constexpr u32 Op(SrtOp op) { return static_cast<u32>(op); }

[[noreturn]] void Fail(const char* test, const char* check) {
    std::fprintf(stderr, "FAIL: %s: %s\n", test, check);
    std::exit(EXIT_FAILURE);
}

// Explicit checks remain active in the Release/NDEBUG configuration.
void Check(bool condition, const char* test, const char* check) {
    if (!condition) Fail(test, check);
}

struct Read {
    u64 addr;
    u64 size;
    bool operator==(const Read&) const = default;
};

struct Fixture {
    const char* name;
    std::array<u8, 8192> memory{};
    std::array<u32, 16> ud{};
    std::array<u32, 2048> flat{};
    std::vector<Read> observed;
    std::vector<Read> requested;
    std::vector<u64> failures;

    explicit Fixture(const char* test) : name(test) { flat.fill(0xCCCCCCCCu); }

    template <typename T> void Put(u64 addr, T value) {
        Check(addr <= memory.size() && sizeof(T) <= memory.size() - addr,
              name, "fixture write in range");
        std::memcpy(memory.data() + addr, &value, sizeof(value));
    }

    void Pointer(u32 reg, u64 addr) {
        ud[reg] = static_cast<u32>(addr);
        ud[reg + 1] = static_cast<u32>(addr >> 32);
    }

    void Buffer(u32 vs, u64 addr, u32 size, u32 stride = 0) {
        flat[vs] = static_cast<u32>(addr);
        flat[vs + 1] = static_cast<u32>(addr >> 32) | (stride << 16);
        flat[vs + 2] = size;
        flat[vs + 3] = 0;
    }

    static void Observe(void* ctx, u64 addr, u64 size) {
        static_cast<Fixture*>(ctx)->observed.push_back({addr, size});
    }

    static bool ReadMemory(void* ctx, u64 addr, void* dst, u64 size) {
        auto& f = *static_cast<Fixture*>(ctx);
        f.requested.push_back({addr, size});
        Check(!f.observed.empty() && f.observed.back() == Read{addr, size},
              f.name, "observer runs before the memory reader");
        if (addr == 0 || addr >= f.memory.size() || size > f.memory.size() - addr ||
            std::find(f.failures.begin(), f.failures.end(), addr) != f.failures.end()) {
            // A failing reader need not preserve the destination. The walker must still return zero.
            std::memset(dst, 0xA5, static_cast<size_t>(size));
            return false;
        }
        std::memcpy(dst, f.memory.data() + addr, static_cast<size_t>(size));
        return true;
    }

    bool Run(std::initializer_list<u32> program) {
        return Shader::RunSrtProgram(std::span<const u32>(program.begin(), program.size()),
                                     ud.data(), flat.data(), ReadMemory, this, Observe, this);
    }

    void Trace(std::initializer_list<Read> expected) const {
        Check(observed == std::vector<Read>(expected), name, "exact ordered attempted-read trace");
        Check(requested == observed, name, "callback and observer traces agree");
    }
};

void ScalarAndPointers() {
    Fixture f("scalar, intermediate pointers, provenance and pointer stack");
    f.Pointer(0, 0xABCD000000000100ULL); // User pointers are masked to 48 bits.
    f.Put<u64>(0x108, 0xFFFF000000000200ULL);
    f.Put<u64>(0x20C, 0xDEAD000000000300ULL);
    f.Put<u32>(0x304, 0x11223344);
    f.Put<u32>(0x204, 0x55667788);
    f.Put<u32>(0x114, 0x99AABBCC);
    Check(f.Run({Op(SrtOp::PushPtrUd), 0,
                 Op(SrtOp::PushPtrImm), 2,
                 Op(SrtOp::Imm), 1, Op(SrtOp::Imm), 2, Op(SrtOp::Add),
                 Op(SrtOp::PushPtrDyn),
                 Op(SrtOp::Imm), 1, Op(SrtOp::CopyDyn), 32,
                 Op(SrtOp::StorePtr), 40,
                 Op(SrtOp::PopPtr), Op(SrtOp::CopyImm), 1, 33,
                 Op(SrtOp::PopPtr), Op(SrtOp::CopyImm), 5, 34,
                 Op(SrtOp::StorePtr), 40,
                 Op(SrtOp::End), Op(SrtOp::CopyImm), 0, 35}), f.name, "walker succeeds");
    Check(f.flat[32] == 0x11223344 && f.flat[33] == 0x55667788 &&
          f.flat[34] == 0x99AABBCC, f.name, "copied scalar values");
    Check(f.flat[40] == 0x100 && f.flat[41] == 0 && f.flat[35] == 0xCCCCCCCCu,
          f.name, "StorePtr and End semantics");
    // The final pointer is 0x100, not either intermediate pointer that supplied earlier reads.
    f.Trace({{0x108, 8}, {0x20C, 8}, {0x304, 4}, {0x204, 4}, {0x114, 4}});
}

void ValueOperations() {
    struct BinaryCase { SrtOp op; u32 a; u32 b; u32 expected; };
    constexpr BinaryCase cases[] = {
        {SrtOp::Add, 0xFFFFFFFFu, 3, 2}, {SrtOp::Sub, 5, 3, 2},
        {SrtOp::Mul, 2, 3, 6}, {SrtOp::Shl, 1, 33, 2},
        {SrtOp::Shr, 8, 34, 2}, {SrtOp::And, 7, 2, 2},
        {SrtOp::Or, 2, 4, 6}, {SrtOp::Xor, 7, 5, 2},
        {SrtOp::UMin, 0xFFFFFFFFu, 2, 2}, {SrtOp::UMax, 2, 6, 6},
    };
    for (const auto& c : cases) {
        Fixture f("binary dynamic offset");
        f.Pointer(0, 0x100);
        f.flat[20] = c.a;
        f.Put<u32>(0x100 + 4 * c.expected, 0x12345678);
        Check(f.Run({Op(SrtOp::PushPtrUd), 0, Op(SrtOp::LoadFlat), 20,
                     Op(SrtOp::Imm), c.b, Op(c.op), Op(SrtOp::CopyDyn), 32,
                     Op(SrtOp::End)}), f.name, "walker succeeds");
        Check(f.flat[32] == 0x12345678, f.name, "computed offset selects value");
        f.Trace({{0x100 + 4 * c.expected, 4}});
    }
    Fixture f("Not and BfeU dynamic offsets");
    f.Pointer(0, 0x100);
    f.Put<u32>(0x108, 22);
    f.Put<u32>(0x100, 11);
    Check(f.Run({Op(SrtOp::PushPtrUd), 0,
                 Op(SrtOp::Imm), 0xFFFFFFFDu, Op(SrtOp::Not), Op(SrtOp::CopyDyn), 32,
                 Op(SrtOp::Imm), 0x28, Op(SrtOp::Imm), 2, Op(SrtOp::Imm), 2,
                 Op(SrtOp::BfeU), Op(SrtOp::CopyDyn), 33,
                 Op(SrtOp::Imm), 2, Op(SrtOp::Imm), 0, Op(SrtOp::Imm), 32,
                 Op(SrtOp::BfeU), Op(SrtOp::CopyDyn), 34,
                 Op(SrtOp::Imm), 0xFFFFFFFFu, Op(SrtOp::Imm), 32, Op(SrtOp::Imm), 32,
                 Op(SrtOp::BfeU), Op(SrtOp::CopyDyn), 35, Op(SrtOp::End)}),
          f.name, "walker succeeds");
    Check(f.flat[32] == 22 && f.flat[33] == 22 && f.flat[34] == 22 && f.flat[35] == 11,
          f.name, "unary and bitfield results");
    f.Trace({{0x108, 4}, {0x108, 4}, {0x108, 4}, {0x100, 4}});
}

void BufferCopies() {
    Fixture f("buffer bounds, descriptor sizes and original provenance");
    f.Pointer(0, 0x300);
    f.Buffer(16, 0x100, 3, 4); // Three four-byte records, with non-address descriptor bits.
    f.Buffer(20, 0x200, 6);    // Stride zero means a byte size.
    f.Buffer(24, 0, 100);
    f.Put<u32>(0x104, 101);
    f.Put<u32>(0x108, 102);
    f.Put<u32>(0x200, 201);
    f.Put<u32>(0x300, 0x900);
    Check(f.Run({Op(SrtOp::CopyBufferDwords), 16, 0, 4, 3, 40, 0, 0,
                 Op(SrtOp::CopyBufferDwords), 20, 0, 0, 2, 44, 0, 0,
                 Op(SrtOp::CopyBufferDwords), 20, 4, 0, 2, 46, 0, 0,
                 Op(SrtOp::CopyBufferDwords), 24, 0, 0, 1, 48, 0, 0,
                 Op(SrtOp::PushPtrUd), 0, Op(SrtOp::CopyImm), 0, 16,
                 Op(SrtOp::End)}), f.name, "bounds exclusions do not fail reads");
    Check(f.flat[40] == 101 && f.flat[41] == 102 && f.flat[42] == 0 &&
          f.flat[44] == 201 && f.flat[45] == 0 && f.flat[46] == 201 &&
          f.flat[47] == 0 && f.flat[48] == 0 && f.flat[16] == 0x900,
          f.name, "buffer results and later descriptor overwrite");
    f.Trace({{0x104, 4}, {0x108, 4}, {0x200, 4}, {0x200, 4}, {0x300, 4}});
}

void Guards() {
    struct GuardCase { LoopCompare compare; u32 bound; u32 k; bool used; };
    constexpr GuardCase cases[] = {
        {LoopCompare::ULess, 0, 0, true}, {LoopCompare::ULess, 0, 1, false},
        {LoopCompare::ULess, 2, 1, true}, {LoopCompare::ULess, 2, 2, false},
        {LoopCompare::SLess, 0xFFFFFFFFu, 0, true},
        {LoopCompare::SLess, 0xFFFFFFFFu, 1, false},
        {LoopCompare::SLess, 2, 1, true}, {LoopCompare::SLess, 2, 2, false},
        {LoopCompare::NotEqual, 0, 0xFFFFFFFFu, true},
        {LoopCompare::NotEqual, 2, 1, true}, {LoopCompare::NotEqual, 2, 2, false},
    };
    for (const auto& c : cases) {
        Fixture f("table loop guard");
        f.Buffer(16, 0x100, 4);
        f.flat[30] = c.bound;
        f.Put<u32>(0x100, 77);
        Check(f.Run({Op(SrtOp::CopyBufferDwords), 16, 0, 0, 1, 40,
                     Shader::SrtTableGuard(30, c.compare), c.k, Op(SrtOp::End)}),
              f.name, "walker succeeds");
        Check(f.flat[40] == (c.used ? 77u : 0u), f.name, "guarded value");
        if (c.used) f.Trace({{0x100, 4}});
        else f.Trace({});
    }
}

void IndexedCopies() {
    Fixture f("collect distinct indices and copy indexed table");
    f.Buffer(16, 0x100, 4, 8);
    f.Buffer(20, 0x200, 28);
    f.Put<u32>(0x104, 2);
    f.Put<u32>(0x10C, 2);
    f.Put<u32>(0x114, 1);
    f.Put<u32>(0x11C, 0);
    f.Put<u32>(0x214, 51);
    f.Put<u32>(0x218, 52);
    Check(f.Run({Op(SrtOp::CollectIndices), 16, 0, 4, 8, 4, 40,
                 Op(SrtOp::CopyIndexedDwords), 20, 0, 1, 2, 42, 3, 320, 330,
                 // Wrap tfirst + tstride * index in 32 bits: UINT_MAX + 2 * 2 == 3.
                 Op(SrtOp::CopyIndexedDwords), 20, 16, 0xFFFFFFFFu, 2, 42, 2, 324, 331,
                 Op(SrtOp::End)}), f.name, "walker succeeds");
    Check(f.flat[40] == 3 && f.flat[41] == 0 && f.flat[42] == 2 && f.flat[43] == 1,
          f.name, "zero first, deduplication and record order");
    for (u32 i = 44; i <= 40 + Shader::SrtMaxTableIndices; ++i)
        Check(f.flat[i] == 0, f.name, "unused indices zero");
    Check(f.flat[330] == 5 && f.flat[320] == 51 && f.flat[321] == 52 && f.flat[322] == 0 &&
          f.flat[331] == 3 && f.flat[324] == 0 && f.flat[325] == 0,
          f.name, "indexed offset, integer wrap and bounds");
    f.Trace({{0x104, 4}, {0x10C, 4}, {0x114, 4}, {0x11C, 4},
             {0x214, 4}, {0x218, 4}, {0x20C, 4}});
}

void UnusedIndexedEntries() {
    Fixture f("unused indexed entries");
    f.Buffer(20, 0x400, 64);
    for (u32 i = 0; i < 16; ++i) f.Put<u32>(0x400 + i * 4, 0x100 + i);
    f.flat[40] = 0; // the scan's first index: entry 0 is used
    f.flat[41] = 2; // entry 1 is used
    f.flat[42] = 0; // past the count: entry 2 is not
    const u32 later = Shader::SrtIndexedUnusedIfZero;
    const std::vector<u32> program{Op(SrtOp::CopyIndexedDwords), 20, 0, 1, 4, 40, 2, 100, 110,
                                   Op(SrtOp::CopyIndexedDwords), 20, 0, 1, 4, 41 | later, 2, 102, 111,
                                   Op(SrtOp::CopyIndexedDwordsMasked), 20, 0, 1, 4, 42 | later, 2, 104, 112, ~0u,
                                   Op(SrtOp::End)};
    Check(Shader::RunSrtProgram(program, f.ud.data(), f.flat.data(),
                                [](void* ctx, u64 addr, void* dst, u64 size) {
                                    const auto& m = static_cast<Fixture*>(ctx)->memory;
                                    if (addr + size > m.size()) return false;
                                    std::memcpy(dst, m.data() + addr, size);
                                    return true;
                                },
                                &f),
          f.name, "program runs");
    Check(f.flat[110] == 1 && f.flat[100] == 0x101, f.name, "index 0 is the first entry");
    Check(f.flat[111] == 9 && f.flat[102] == 0x109, f.name, "a later index is read");
    Check(f.flat[112] == ~0u && f.flat[104] == 0 && f.flat[105] == 0, f.name, "an unused entry matches nothing");
    u32 reads = 0;
    Shader::ForEachSrtTableRead(program, f.flat.data(), [&](u64, u64) { ++reads; });
    Check(reads == 2, f.name, "an unused entry reads nothing");
}

void MergedIndices() {
    Fixture f("merged indices");
    std::vector<u32> flat(1024, 0xCCCCCCCCu);
    const auto scan = [&](u32 at, std::initializer_list<u32> v) {
        flat[at] = u32(v.size());
        std::fill_n(&flat[at + 1], Shader::SrtMaxTableIndices, 0u);
        std::copy(v.begin(), v.end(), &flat[at + 1]);
    };
    const std::vector<u32> program{Op(SrtOp::MergeIndices), 100, 300, 500, Op(SrtOp::End)};
    const auto run = [&] { return Shader::RunSrtProgram(program, f.ud.data(), flat.data(), nullptr, nullptr); };
    scan(100, {0, 7, 3});
    scan(300, {0, 3, 9});
    run();
    Check(flat[500] == 4 && flat[501] == 0 && flat[502] == 7 && flat[503] == 3 && flat[504] == 9 && flat[505] == 0,
          f.name, "union, the first scan's order");
    for (u32 i = 0; i < Shader::SrtMaxTableIndices; ++i) flat[101 + i] = i;
    flat[100] = Shader::SrtMaxTableIndices;
    run();
    Check(flat[500] == Shader::SrtMaxTableIndices, f.name, "a union that fits exactly");
    scan(300, {0, 1000});
    run();
    Check(flat[500] == Shader::SrtMaxTableIndices + 1, f.name, "one index too many");
    flat[300] = ~0u;
    run();
    Check(flat[500] == ~0u && flat[501] == 0, f.name, "a scan of too many records");
}

void CollectionLimits() {
    Fixture f("collection record limit and distinct-index overflow");
    constexpr u32 count = Shader::SrtMaxTableIndices + 2;
    f.Buffer(16, 0x100, count * 4);
    for (u32 i = 0; i < count; ++i) f.Put<u32>(0x100 + 4 * i, i + 1);
    const auto at = [](u32 k) { return 40 + k * (1 + Shader::SrtMaxTableIndices); };
    Check(f.Run({Op(SrtOp::CollectIndices), 16, 0, 0, 4, count - 1, 40,
                 Op(SrtOp::CollectIndices), 16, 0, 0, 4, count, at(1),
                 Op(SrtOp::CollectIndices), 16, 0, 0, 0, count, at(2),
                 Op(SrtOp::CollectIndices), 16, 3, 0, 4, count, at(3),
                 Op(SrtOp::End)}), f.name, "walker succeeds");
    Check(f.flat[40] == ~0u && f.flat[at(1)] == Shader::SrtMaxTableIndices + 1 &&
          f.flat[at(2)] == 1 && f.flat[at(3)] == 1, f.name, "limit and empty scan counts");
    for (u32 i = 0; i < Shader::SrtMaxTableIndices; ++i) {
        Check(f.flat[41 + i] == 0, f.name, "over-limit output cleared");
        Check(f.flat[at(1) + 1 + i] == i, f.name, "retained distinct indices");
        Check(f.flat[at(2) + 1 + i] == 0 && f.flat[at(3) + 1 + i] == 0, f.name, "empty output cleared");
    }
    std::vector<Read> expected;
    for (u32 i = 0; i < Shader::SrtMaxTableIndices; ++i) expected.push_back({0x100 + 4 * i, 4});
    Check(f.observed == expected && f.requested == expected, f.name, "exact attempted-read trace");
}

void BoundedIndices() {
    Fixture f("bounded descriptor indices");
    f.Buffer(16, 0x100, 13, 4);
    f.Buffer(20, 0x200, 44);
    const u32 indices[] = {1, 2, 100, 101, 102, 103, 104, 105, 106, 107, 0x08000001u, 0x07ffffffu, 1};
    for (u32 i = 0; i < 13; ++i) f.Put<u32>(0x100 + i * 4, indices[i]);
    f.Put<u32>(0x220, 71);
    f.Put<u32>(0x224, 72);
    f.Put<u32>(0x228, 73);
    Check(f.Run({Op(SrtOp::CollectBoundedIndices), 16, 0, 0, 4, 13, 40, 20, 0, 0, 8, 8, 0x3fffffffu,
                 Op(SrtOp::CopyIndexedDwordsMasked), 20, 0, 0, 8, 43, 8, 120, 130, 0x3fffffffu,
                 Op(SrtOp::End)}), f.name, "walker succeeds");
    Check(f.flat[40] == 3 && f.flat[41] == 0 && f.flat[42] == 1 && f.flat[43] == 0x08000001u,
          f.name, "out-of-range entries do not exhaust the table and wrapped offsets remain");
    Check(f.flat[130] == 8 && f.flat[120] == 71 && f.flat[121] == 72 && f.flat[122] == 73 && f.flat[123] == 0,
          f.name, "wrapped index and partially in-range descriptor are copied exactly");
    const u32 reads_program[] = {Op(SrtOp::CollectBoundedIndices), 16, 0, 0, 4, 13, 40,
                                 20, 0, 0, 8, 8, 0x3fffffffu,
                                 Op(SrtOp::CopyIndexedDwordsMasked), 20, 0, 0, 8, 43, 8, 120, 130,
                                 0x3fffffffu, Op(SrtOp::End)};
    std::vector<Read> ranges;
    Shader::ForEachSrtTableRead(reads_program, f.flat.data(), [&](u64 addr, u64 size) {
        ranges.push_back({addr, size});
    });
    Check(ranges == std::vector<Read>{{0x100, 52}, {0x220, 12}}, f.name,
          "capture sees the scan and the in-range descriptor bytes");

    Fixture wrap("bounded index with wrapped base offset");
    wrap.Buffer(16, 0x100, 1, 4);
    wrap.Buffer(20, 0x200, 4);
    wrap.Put<u32>(0x100, 0x07ffffffu);
    wrap.Put<u32>(0x200, 99);
    Check(wrap.Run({Op(SrtOp::CollectBoundedIndices), 16, 0, 0, 4, 1, 40, 20, 0, 8, 8, 8, 0x3fffffffu,
                    Op(SrtOp::CopyIndexedDwordsMasked), 20, 0, 8, 8, 42, 8, 120, 130, 0x3fffffffu,
                    Op(SrtOp::End)}), wrap.name, "walker succeeds");
    Check(wrap.flat[40] == 2 && wrap.flat[42] == 0x07ffffffu && wrap.flat[130] == 0 && wrap.flat[120] == 99,
          wrap.name, "overflowing byte offset wraps before its descriptor read");
}

void TableBuckets() {
    const std::pair<u64, u32> cases[] = {{0, 1}, {1, 1}, {2, 2}, {3, 3}, {7, 7}, {8, 8},
                                         {9, 9}, {10, 10}, {12, 12}, {13, 13}, {16, 16},
                                         {17, 17}, {64, 64}, {128, 128}, {129, 129}};
    for (auto [entries, expected] : cases)
        Check(Shader::ImageTableBucketEntries(Shader::ImageTableBucket(entries)) == expected,
              "image table buckets", "entry count is exact within the supported limit");
    Shader::ImageTableBound bound{};
    bound.kind = Shader::ImageTableKind::BitScan;
    bound.count_dw = 0;
    bound.size_imm = 32;
    u32 flat[] = {0x100};
    Check(bound.Entries(flat) == 9, "bit scan bounds", "bit 8 needs nine entries");
    flat[0] = 0x80000000u;
    Check(bound.Entries(flat) == 32, "bit scan bounds", "bit 31 needs 32 entries");
    flat[0] = 0;
    Check(bound.Entries(flat) == 32, "bit scan bounds", "zero mask is not assumed to index nothing");
}

void FailedReads() {
    Fixture f("failed reads are observed, zeroed and do not abort the walker");
    f.Pointer(0, 0x100);
    f.Buffer(16, 0x200, 8);
    f.Buffer(20, 0x300, 8);
    f.failures = {0x100, 0x108, 0x200, 0x300};
    f.Put<u32>(0x204, 9);
    f.Put<u32>(0x304, 5);
    Check(!f.Run({Op(SrtOp::PushPtrUd), 0, Op(SrtOp::CopyImm), 0, 32,
                  Op(SrtOp::PushPtrImm), 2, Op(SrtOp::StorePtr), 34,
                  Op(SrtOp::CopyImm), 0, 36, Op(SrtOp::PopPtr),
                  Op(SrtOp::Imm), 2, Op(SrtOp::PushPtrDyn), Op(SrtOp::PopPtr),
                  Op(SrtOp::CopyBufferDwords), 16, 0, 0, 2, 40, 0, 0,
                  Op(SrtOp::CollectIndices), 20, 0, 0, 4, 2, 50,
                  Op(SrtOp::CopyIndexedDwords), 16, 0, 0, 1, 51, 2, 70, 80,
                  Op(SrtOp::End)}), f.name, "any failed read makes the result false");
    Check(f.flat[32] == 0 && f.flat[34] == 0 && f.flat[35] == 0 && f.flat[36] == 0 &&
          f.flat[40] == 0 && f.flat[41] == 9 && f.flat[50] == 2 &&
          f.flat[51] == 0 && f.flat[52] == 5 && f.flat[70] == 0 && f.flat[71] == 9,
          f.name, "failed scalar, pointer, table and index reads use zero");
    f.Trace({{0x100, 4}, {0x108, 8}, {0, 4}, {0x108, 8}, {0x200, 4},
             {0x204, 4}, {0x300, 4}, {0x304, 4}, {0x200, 4}, {0x204, 4}});

    Fixture missing("null reader still observes attempted reads");
    missing.Pointer(0, 0x100);
    const u32 program[] = {Op(SrtOp::PushPtrUd), 0, Op(SrtOp::CopyImm), 0, 32,
                           Op(SrtOp::PushPtrImm), 2, Op(SrtOp::StorePtr), 34, Op(SrtOp::End)};
    Check(!Shader::RunSrtProgram(program, missing.ud.data(), missing.flat.data(), nullptr, nullptr,
                                Fixture::Observe, &missing), missing.name, "null reader fails");
    Check(missing.flat[32] == 0 && missing.flat[34] == 0 && missing.flat[35] == 0,
          missing.name, "null reader outputs zero");
    Check(missing.observed == std::vector<Read>{{0x100, 4}, {0x108, 8}},
          missing.name, "null reader observes both widths");
}

bool ForbiddenReader(void*, u64, void*, u64) {
    Fail("direct memory fast path", "matching reader callback must never execute");
}

void DirectMemory() {
    Fixture f("direct memory fast path");
    f.Pointer(0, 0x100);
    f.Put<u64>(0x108, 0x200);
    f.Put<u32>(0x204, 88);
    Shader::g_srt_direct = {ForbiddenReader, &f, f.memory.data(), f.memory.size()};
    const u32 program[] = {Op(SrtOp::PushPtrUd), 0, Op(SrtOp::PushPtrImm), 2,
                           Op(SrtOp::CopyImm), 1, 32, Op(SrtOp::End)};
    Check(Shader::RunSrtProgram(program, f.ud.data(), f.flat.data(), ForbiddenReader, &f,
                               Fixture::Observe, &f), f.name, "direct read succeeds");
    Check(f.flat[32] == 88 && f.requested.empty(), f.name, "direct memory copied without callback");
    Check(f.observed == std::vector<Read>{{0x108, 8}, {0x204, 4}},
          f.name, "direct path retains read64 and read32 observer");
    // The default observer arguments preserve the existing non-observing call contract.
    Check(Shader::RunSrtProgram(program, f.ud.data(), f.flat.data(), ForbiddenReader, &f),
          f.name, "direct path without observer");
    f.observed.clear();
    f.Pointer(0, f.memory.size() - 4);
    Check(!Shader::RunSrtProgram(program, f.ud.data(), f.flat.data(), ForbiddenReader, &f,
                                Fixture::Observe, &f), f.name, "direct unmapped reads fail");
    Check(f.flat[32] == 0 && f.observed == std::vector<Read>{{8196, 8}, {4, 4}},
          f.name, "failed direct pointer observed at original address and zeroed");
    Shader::g_srt_direct = {};
}

void TableRuns() {
    Fixture f("contiguous table descriptor runs");
    // Buffer at 0x100: 6 stride-32-byte (8-dword) slots, plus 4 trailing bytes (partially
    // in-bounds 7th slot with trailing dwords 0). Slots 0..1 identical, slot 2 all zero,
    // slots 3..5 identical.
    f.Buffer(16, 0x100, 6 * 32 + 4);
    for (u32 i = 0; i < 8; ++i) {
        f.Put<u32>(0x100 + i * 4, 0x10u + i);
        f.Put<u32>(0x120 + i * 4, 0x10u + i);
        f.Put<u32>(0x140 + i * 4, 0u);
        f.Put<u32>(0x160 + i * 4, 0x20u + i);
        f.Put<u32>(0x180 + i * 4, 0x20u + i);
        f.Put<u32>(0x1A0 + i * 4, 0x20u + i);
    }
    // Partially in-bounds 7th slot (4 bytes at 0x1C0): non-zero first dword, rest out of bounds -> 0.
    f.Put<u32>(0x1C0, 0x99u);
    const u32 prog[] = {
        Op(SrtOp::CollectTableRuns), 16, 0, 0, 8, 8, 16, 40,
        Op(SrtOp::CopyRunDwords), 16, 0, 41, 8, 200,
        Op(SrtOp::CopyRunDwords), 16, 0, 43, 8, 208,
        Op(SrtOp::CopyRunDwords), 16, 0, 45, 8, 216,
        Op(SrtOp::CopyRunDwords), 16, 0, 47, 8, 224, // unused padding slot (start=1, end=0)
        Op(SrtOp::End),
    };
    Check(Shader::RunSrtProgram(prog, f.ud.data(), f.flat.data(), Fixture::ReadMemory, &f,
                                Fixture::Observe, &f),
          f.name, "walker succeeds");
    Check(f.flat[40] == 3, f.name, "three non-zero contiguous runs found");
    Check(f.flat[41] == 0 && f.flat[42] == 8, f.name, "run 0 spans slots 0..1");
    Check(f.flat[43] == 24 && f.flat[44] == 40, f.name, "run 1 skips zero gap and spans slots 3..5");
    Check(f.flat[45] == 48 && f.flat[46] == 48, f.name, "run 2 captures partially in-bounds slot 6");
    Check(f.flat[47] == 1 && f.flat[48] == 0, f.name, "unused run slot holds empty [1, 0] range");
    for (u32 i = 0; i < 8; ++i) {
        Check(f.flat[200 + i] == 0x10u + i, f.name, "CopyRunDwords run 0");
        Check(f.flat[208 + i] == 0x20u + i, f.name, "CopyRunDwords run 1");
        Check(f.flat[224 + i] == 0u, f.name, "CopyRunDwords unused slot zeroed");
    }
    Check(f.flat[216] == 0x99u && f.flat[217] == 0u, f.name, "CopyRunDwords partial slot OOB zeroed");

    // Verify ForEachSrtTableRead covers the scanned table span and the non-empty CopyRunDwords.
    std::vector<Read> ranges;
    Shader::ForEachSrtTableRead(prog, f.flat.data(), [&](u64 addr, u64 size) {
        ranges.push_back({addr, size});
    });
    Check(ranges == std::vector<Read>{{0x100, 6 * 32 + 4}, {0x100, 32}, {0x160, 32}, {0x1C0, 4}},
          f.name, "capture reads cover scan span and active runs only");

    // Slot-limit overflow (~0u) and > SrtMaxTableIndices distinct runs (SrtMaxTableIndices + 1).
    Fixture ov("table run slot and distinct-run limits");
    ov.Buffer(16, 0x100, (Shader::SrtMaxTableIndices + 2) * 32);
    for (u32 k = 0; k < Shader::SrtMaxTableIndices + 2; ++k) {
        ov.Put<u32>(0x100 + k * 32, k + 1);
    }
    Check(ov.Run({Op(SrtOp::CollectTableRuns), 16, 0, 0, 8, 8, 4, 40,
                  Op(SrtOp::CollectTableRuns), 16, 0, 0, 8, 8, 256, 40 + 1 + 2 * Shader::SrtMaxTableIndices,
                  Op(SrtOp::End)}),
          ov.name, "walker succeeds on overflow");
    Check(ov.flat[40] == ~0u, ov.name, "slot count overflow returns ~0u");
    const u32 dst2 = 40 + 1 + 2 * Shader::SrtMaxTableIndices;
    Check(ov.flat[dst2] == Shader::SrtMaxTableIndices + 1, ov.name,
          "more runs than SrtMaxTableIndices caps at SrtMaxTableIndices + 1");
    Check(ov.flat[dst2 + 1] == 1 && ov.flat[dst2 + 2] == 0, ov.name,
          "overflowed run table resets slots to empty [1, 0]");
}

// A table of T#s whose index nothing bounds: the entries of the type most valid entries have, and the
// first of them in place of the others, with an offset no read has.
void OpenTable() {
    Fixture f("open table");
    f.Buffer(16, 0x400, 4096);
    const auto sharp = [&](u32 k, u32 type, u32 base) {
        f.Put<u32>(0x400 + (4 + 8 * k) * 4, base);
        for (u32 i = 1; i < 8; ++i) f.Put<u32>(0x400 + (4 + 8 * k + i) * 4, i == 3 ? type << 28 | k : 0x100 * i);
    };
    sharp(0, 11, 0x1000); // a cube
    sharp(1, 11, 0x2000); // another
    sharp(2, 9, 0x3000);  // a 2D placeholder
    sharp(3, 3, 0x4000);  // not a T#
    sharp(4, 11, 0);      // dword 1 gives it no address either
    f.Put<u32>(0x400 + (4 + 8 * 4 + 1) * 4, 0x10000000);
    sharp(5, 11, 0x6000); // past the table: a T# again
    const std::vector<u32> program{Op(SrtOp::CopyOpenTable), 16, 1024, 4, 8, 8, 6, 64, 200, Op(SrtOp::End)};
    Check(Shader::RunSrtProgram(program, f.ud.data(), f.flat.data(), Fixture::ReadMemory, &f, Fixture::Observe, &f),
          f.name, "walker succeeds");
    for (u32 k = 0; k < 6; ++k) {
        const bool own = k == 0 || k == 1 || k == 5;
        Check(f.flat[64 + 8 * k] == (own ? 0x1000 * (k + 1) : 0x1000u), f.name, "the T#, or entry 0's");
        Check(f.flat[64 + 8 * k + 3] == (11u << 28 | (own ? k : 0)), f.name, "its type is the table's");
        Check(f.flat[200 + k] == (own ? 4 + 8 * k : ~0u), f.name, "the offset that selects it");
    }
    std::vector<Read> ranges;
    Shader::ForEachSrtTableRead(program, f.flat.data(), [&](u64 a, u64 n) { ranges.push_back({a, n}); });
    Check(ranges == std::vector<Read>{{0x410, 6 * 32}}, f.name, "the memory it reads");
    // entry 0 empty and entry 1 a placeholder of another type: the cubes after them decide the type
    Fixture e("open table, entry 0 empty");
    e.Buffer(16, 0x400, 4096);
    const auto put = [&](u32 k, u32 type, u32 base) {
        for (u32 i = 0; i < 8; ++i) e.Put<u32>(0x400 + (4 + 8 * k + i) * 4, i == 0 ? base : i == 3 ? type << 28 | k : 0);
    };
    put(0, 0, 0);       // empty
    put(1, 9, 0x2000);  // 2D placeholder
    put(2, 11, 0x3000); // cube
    put(3, 11, 0x4000); // cube
    const std::vector<u32> empty0{Op(SrtOp::CopyOpenTable), 16, 1024, 4, 8, 8, 4, 64, 200, Op(SrtOp::End)};
    Check(Shader::RunSrtProgram(empty0, e.ud.data(), e.flat.data(), Fixture::ReadMemory, &e, Fixture::Observe, &e),
          e.name, "walker succeeds");
    for (u32 k = 0; k < 4; ++k) {
        const bool own = k >= 2;
        Check(e.flat[64 + 8 * k] == (own ? 0x1000 * (k + 1) : 0x3000u), e.name, "the cube, or the first cube");
        Check(e.flat[64 + 8 * k + 3] == (11u << 28 | (own ? k : 2)), e.name, "cube type");
        Check(e.flat[200 + k] == (own ? 4 + 8 * k : ~0u), e.name, "the offset that selects it");
    }
    // past the buffer's size: not read, 0
    Fixture g("open table, cut off");
    g.Buffer(16, 0x400, 4096);
    g.Put<u32>(0x40C, 11u << 28);
    g.Put<u32>(0x400, 5);
    const std::vector<u32> cut{Op(SrtOp::CopyOpenTable), 16, 32, 0, 8, 8, 2, 64, 200, Op(SrtOp::End)};
    Check(Shader::RunSrtProgram(cut, g.ud.data(), g.flat.data(), Fixture::ReadMemory, &g, Fixture::Observe, &g),
          g.name, "walker succeeds");
    Check(g.flat[64] == 5 && g.flat[72] == 5 && g.flat[200] == 0 && g.flat[201] == ~0u, g.name, "entry 1 is entry 0");
    Check(g.observed.size() == 8, g.name, "only entry 0 is read");
    // no table at all
    Fixture n("open table, no pointer");
    n.Buffer(16, 0, 4096);
    Check(Shader::RunSrtProgram(cut, n.ud.data(), n.flat.data(), Fixture::ReadMemory, &n, Fixture::Observe, &n),
          n.name, "walker succeeds");
    Check(n.flat[64] == 0 && n.flat[67] == 0 && n.flat[72] == 0 && n.observed.empty(), n.name, "null T#s");
}

} // namespace

int main() {
    // Restore process-global state even if this executable is embedded in a larger test runner.
    const auto saved_direct = Shader::g_srt_direct;
    Shader::g_srt_direct = {};
    ScalarAndPointers();
    ValueOperations();
    BufferCopies();
    Guards();
    IndexedCopies();
    UnusedIndexedEntries();
    MergedIndices();
    CollectionLimits();
    BoundedIndices();
    TableBuckets();
    FailedReads();
    DirectMemory();
    TableRuns();
    OpenTable();
    Shader::g_srt_direct = saved_direct;
    std::puts("SRT interpreter read regression tests passed");
    return EXIT_SUCCESS;
}
