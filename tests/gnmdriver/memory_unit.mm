// Host test of what keeps the renderer's memory down: guest windows cut back to mapped memory
// (ps4_gnm_guest_window_trim), the overlap count of the memory map line (ps4_gpumem_overlap) and archive
// files that stay closed (ps4_gnm_pipeline_archive.h), the last one with real Metal archives of a scratch
// directory. Build and run: tools/gnm_memory_unit.sh [scratch directory]; without one, no Metal.
#import <Foundation/Foundation.h>
#import <Metal/Metal.h>

#include <cstdio>
#include <cstdlib>
#include <cstring>
#include <sys/wait.h>
#include <string>
#include <unistd.h>

#include "ps4_gnm_guest_window.h"
#include "ps4_gnm_membudget.h"
#include "ps4_gnm_pipeline_archive.h"

namespace ar = ps4gnm_pso_archive;

#define CHECK(c)                                                         \
    do {                                                                 \
        if (!(c)) {                                                      \
            fprintf(stderr, "FAIL %s:%d: %s\n", __FILE__, __LINE__, #c); \
            exit(1);                                                     \
        }                                                                \
    } while (0)

static const uint64_t K = 1024, M = 1024 * K;

static void Trim(uint64_t addr, uint64_t size, const uint64_t (*u)[2], uint64_t n, uint64_t base, uint64_t end,
                 uint64_t want_base, uint64_t want_end) {
    ps4_gnm_guest_window_trim(addr, size, u, n, &base, &end);
    if (base != want_base || end != want_end)
        fprintf(stderr, "range 0x%llx+0x%llx: got [0x%llx, 0x%llx)\n", addr, size, base, end);
    CHECK(base == want_base && end == want_end);
    CHECK(base <= addr && end >= addr + size);
}

static void TestTrim() {
    const uint64_t w0 = 32 * M, w1 = 48 * M; // a 16 MiB window
    // nothing unmapped, or only elsewhere: the whole window
    Trim(33 * M, M, nullptr, 0, w0, w1, w0, w1);
    const uint64_t away[][2] = {{0, 32 * M}, {48 * M, 60 * M}};
    Trim(33 * M, M, away, 2, w0, w1, w0, w1);
    // a gap on either side: up to the nearest one
    const uint64_t gaps[][2] = {{20 * M, 33 * M}, {34 * M, 35 * M}, {40 * M, 41 * M}, {44 * M, 70 * M}};
    Trim(36 * M, M, gaps, 4, w0, w1, 35 * M, 40 * M);
    Trim(33 * M, 64 * K, gaps, 4, w0, w1, 33 * M, 34 * M);
    Trim(41 * M, 3 * M, gaps, 4, w0, w1, 41 * M, 44 * M);
    // pages that are partly mapped stay (16 KiB)
    const uint64_t odd[][2] = {{32 * M, 33 * M + 4 * K}, {35 * M + 4 * K, 48 * M}};
    Trim(33 * M + 4 * K, 64, odd, 2, w0, w1, 33 * M, 35 * M + 16 * K);
    // a gap inside the bound range cuts nothing on its own; its neighbours do
    const uint64_t in[][2] = {{32 * M, 33 * M}, {36 * M, 36 * M + 64 * K}, {46 * M, 48 * M}};
    Trim(35 * M, 4 * M, in, 3, w0, w1, 33 * M, 46 * M);
    // a range running into a gap keeps the window's end
    const uint64_t tail[][2] = {{36 * M, 48 * M}};
    Trim(35 * M, 2 * M, tail, 1, w0, w1, w0, w1);
    // many ranges: every choice of a piece [i*2, i*2+1) MiB finds its own edges
    static uint64_t many[512][2];
    for (uint64_t i = 0; i < 512; ++i) many[i][0] = (2 * i + 1) * M, many[i][1] = (2 * i + 2) * M;
    for (uint64_t i = 1; i < 512; ++i) {
        const uint64_t a = 2 * i * M, b = a & ~(16 * M - 1);
        Trim(a + 300 * K, 100 * K, many, 512, b, b + 16 * M, a, a + M);
    }
}

static void TestOverlap() {
    const uint64_t r[][2] = {{10, 20}, {30, 40}, {50, 60}};
    CHECK(ps4_gpumem_overlap(0, 100, r, 3) == 30);
    CHECK(ps4_gpumem_overlap(15, 35, r, 3) == 10);
    CHECK(ps4_gpumem_overlap(20, 30, r, 3) == 0);
    CHECK(ps4_gpumem_overlap(32, 33, r, 3) == 1);
    CHECK(ps4_gpumem_overlap(0, 100, r, 0) == 0);
}

// The map line must find memory this process made dirty, inside the "guest" range and out of it.
static void TestMapLine() {
    const uint64_t n = 64 * M;
    uint8_t* guest = (uint8_t*)mmap(nullptr, n, PROT_READ | PROT_WRITE, MAP_ANON | MAP_PRIVATE, -1, 0);
    CHECK(guest != MAP_FAILED);
    memset(guest, 1, 24 * M);
    const uint64_t un[][2] = {{0, n}};
    char line[1024];
    ps4_gpumem_map_line(line, sizeof(line), guest, n, un, 1);
    unsigned long long direct = 99, other = 0, stray = 0;
    CHECK(sscanf(line, "process map: guest direct memory %llu MiB, other guest pages %llu MiB (about %llu MiB", &direct,
                 &other, &stray) == 3);
    CHECK(direct == 0 && other == 24 && stray == 24);
    munmap(guest, n);
}

static void TestRule() {
    // a file of play is opened, whatever its number; a whole title's preparation is not
    CHECK(!ar::StaysClosed(0, 0, nullptr) && !ar::StaysClosed(81, 64, nullptr) && !ar::StaysClosed(9999, ar::kBulkKeys, nullptr));
    CHECK(ar::StaysClosed(56, 512, nullptr) && ar::StaysClosed(ar::kPreparedFirst, 64, nullptr));
    CHECK(ar::StaysClosed(56, 512, "0") && !ar::StaysClosed(56, 512, "1") && !ar::StaysClosed(ar::kPreparedFirst, 64, "1"));
    // what an open file costs: at least what was measured, and the old big files are over a quarter of 256 MiB
    CHECK(ar::EstimateBytes(43000000, 512) >= 230 * M && ar::EstimateBytes(12000000, 512) > 64 * M);
    CHECK(ar::EstimateBytes(3500000, 64) >= 7 * M && ar::EstimateBytes(3500000, 64) < 16 * M);
}

// Which pipelines are built while the frame stands still.
static void TestInFrame() {
    for (int i = 0; i < 32; ++i) {
        const bool archive = i & 1, archived = archive && (i & 2), listed = i & 4, closed = archive && !archived && (i & 8), trust = i & 16;
        // a draw that cannot be left out never waits for the background
        CHECK(ar::BuiltInFrame(false, archive, archived, listed, closed, trust));
        const bool now = ar::BuiltInFrame(true, archive, archived, listed, closed, trust);
        if (!trust && archive) CHECK(now == archived); // the list alone proves nothing (its files put aside, deleted, lost)
        else CHECK(now == (listed && !closed));        // as before; without an archive the list is all there is
        if (closed) CHECK(!now);                       // a closed file is opened in the background
    }
    CHECK(!ar::BuiltInFrame(true, true, false, true, false, false)); // the case that made the long frames
    CHECK(ar::BuiltInFrame(true, true, false, true, false, true));
}

static void TestDemand() {
    using F = std::vector<ar::DemandFile>;
    using L = std::vector<int>;
    const uint64_t s = 1000000000ull;
    CHECK(ar::DemandToClose(F{}, 100 * s, 256 * M, 60 * s).empty());
    CHECK(ar::DemandToClose(F{{1, 10 * M, 90 * s}, {2, 10 * M, 95 * s}}, 100 * s, 256 * M, 60 * s).empty());
    // idle for the time: closed, the others stay
    CHECK((ar::DemandToClose(F{{1, M, 99 * s}, {2, M, 40 * s}, {3, M, 41 * s}}, 100 * s, 256 * M, 60 * s) == L{2}));
    // over the cap: the least recently used ones, only as many as it takes
    CHECK((ar::DemandToClose(F{{1, 100 * M, 98 * s}, {2, 100 * M, 97 * s}, {3, 100 * M, 99 * s}}, 100 * s, 256 * M, 60 * s) == L{2}));
    // one that is over the cap alone does not stay open
    CHECK((ar::DemandToClose(F{{7, 300 * M, 100 * s}}, 100 * s, 256 * M, 60 * s) == L{7}));
    CHECK((ar::DemandToClose(F{{7, M, 100 * s}}, 100 * s, 0, 60 * s) == L{7}));
}

static const size_t kBulk = 140, kFew = 20, kPrepared = 16;

static MTLRenderPipelineDescriptor* Render(id<MTLDevice> dev, uint32_t i) {
    NSString* src = @"#include <metal_stdlib>\nusing namespace metal;\nconstant float k [[function_constant(0)]];\n"
                     "vertex float4 vs(uint v [[vertex_id]]) { return float4(float(v) * k, k, 0, 1); }\n"
                     "fragment float4 ps() { return float4(k); }\n";
    static id<MTLLibrary> lib = [dev newLibraryWithSource:src options:nil error:nil];
    const float f = (float)i;
    MTLFunctionConstantValues* cv = [MTLFunctionConstantValues new];
    [cv setConstantValue:&f type:MTLDataTypeFloat atIndex:0];
    MTLRenderPipelineDescriptor* d = [MTLRenderPipelineDescriptor new];
    d.vertexFunction = [lib newFunctionWithName:@"vs" constantValues:cv error:nil];
    d.fragmentFunction = [lib newFunctionWithName:@"ps" constantValues:cv error:nil];
    d.colorAttachments[0].pixelFormat = MTLPixelFormatRGBA8Unorm;
    CHECK(d.vertexFunction && d.fragmentFunction);
    return d;
}

// One process per step (the archive's state is one per process): "write", "closed", "bulk".
static int Step(const char* step, const std::string& dir) {
    @autoreleasepool {
        id<MTLDevice> dev = MTLCreateSystemDefaultDevice();
        CHECK(dev);
        CHECK(ar::Open(dev, dir, 1ull << 30));
        if (!strcmp(step, "write")) {
            NSString* src = @"#include <metal_stdlib>\nusing namespace metal;\nconstant uint k [[function_constant(0)]];\n"
                             "kernel void main0(device uint* b [[buffer(0)]], uint i [[thread_position_in_grid]]) { b[i] = i * k + k; }\n";
            NSError* e = nil;
            id<MTLLibrary> lib = [dev newLibraryWithSource:src options:nil error:&e];
            CHECK(lib);
            ar::SetSaveBatch(1000);
            for (uint32_t i = 1; i <= kBulk + kFew; ++i) {
                MTLFunctionConstantValues* cv = [MTLFunctionConstantValues new];
                [cv setConstantValue:&i type:MTLDataTypeUInt atIndex:0];
                MTLComputePipelineDescriptor* d = [MTLComputePipelineDescriptor new];
                d.computeFunction = [lib newFunctionWithName:@"main0" constantValues:cv error:&e];
                CHECK(d.computeFunction);
                ar::Add(i, d);
                if (i == kBulk) CHECK(ar::SaveNow(120)); // the first file: bulk
            }
            CHECK(ar::SaveNow(120));
            CHECK(ar::Contains(1) && !ar::InClosedFile(1));
            ar::WritePrepared();
            for (uint32_t i = 0; i < kPrepared; ++i) ar::Add(1000 + i, Render(dev, i));
            CHECK(ar::SaveNow(120));
            return 0;
        }
        const bool bulk = !strcmp(step, "bulk");
        for (uint64_t k = 1; k <= kBulk + kFew; ++k) {
            CHECK(ar::Contains(k) == (bulk || k > kBulk));
            CHECK(ar::InClosedFile(k) == (!bulk && k <= kBulk));
        }
        MTLComputePipelineDescriptor* d = [MTLComputePipelineDescriptor new];
        ar::Attach(d);
        CHECK(d.binaryArchives.count == (bulk ? 4 : 2)); // the files opened and the new one
        for (uint32_t i = 0; i < kPrepared; ++i) CHECK(ar::Contains(1000 + i) == bulk && ar::InClosedFile(1000 + i) == !bulk);
        CHECK(access((dir + "/pipelines-10000.metalar").c_str(), F_OK) == 0);
        if (!bulk) {
            CHECK(ar::GetStats().closed == kBulk + kPrepared && ar::GetStats().closed_files == 2 && ar::GetStats().asked == 0);
            // prepared ones come out of their file, which is opened once; a pipeline the file does not hold is compiled
            for (uint32_t i : {3u, 5u, 77u}) {
                dispatch_semaphore_t sem = dispatch_semaphore_create(0);
                __block bool ok = false;
                ar::BuildClosed(i == 77 ? 1000 : 1000 + i, Render(dev, i), ^(id<MTLRenderPipelineState> p, NSError*) {
                    ok = p != nil;
                    dispatch_semaphore_signal(sem);
                });
                CHECK(dispatch_semaphore_wait(sem, dispatch_time(DISPATCH_TIME_NOW, 30 * NSEC_PER_SEC)) == 0 && ok);
            }
            const ar::Stats st = ar::GetStats();
            if (st.asked != 3 || st.from_file != 2) fprintf(stderr, "asked %llu, from the file %llu\n", st.asked, st.from_file);
            CHECK(st.asked == 3 && st.from_file == 2 && st.open_files == 1 && st.open_bytes > 0);
            // once used it counts among the used ones
            ar::Add(1003, Render(dev, 3));
            CHECK(ar::Contains(1003) && !ar::InClosedFile(1003));
        }
        CHECK(access((dir + "/pipelines-0.metalar").c_str(), F_OK) == 0); // kept on disk, and in the index:
        return 0;                                                          // the "bulk" step after "closed" knows its keys
    }
}

int main(int argc, char** argv) {
    if (argc == 4 && !strcmp(argv[1], "--step")) return Step(argv[2], argv[3]);
    TestTrim();
    TestOverlap();
    TestMapLine();
    TestRule();
    TestInFrame();
    TestDemand();
    if (argc > 1) {
        for (const char* step : {"write", "closed", "bulk"}) {
            setenv("PS4_GNM_PSO_BULK", strcmp(step, "bulk") ? "0" : "1", 1);
            setenv("PS4_GNM_PSO_ARCHIVE_MAX_FILES", "2", 1); // of three files, one of play: none may be deleted
            const std::string cmd = std::string("\"") + argv[0] + "\" --step " + step + " \"" + argv[1] + "\"";
            if (system(cmd.c_str()) != 0) return fprintf(stderr, "FAIL: step %s\n", step), 1;
        }
    }
    printf("gnm memory: ok%s\n", argc > 1 ? " (with Metal archives)" : "");
    return 0;
}
