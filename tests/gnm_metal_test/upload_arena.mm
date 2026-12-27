// SPDX-License-Identifier: GPL-2.0-or-later
// The renderer's upload memory (ps4_gnm_upload_arena.h): what is handed out never overlaps within a
// command buffer, and buffers come back for reuse only as far as they may be kept.
#import <Metal/Metal.h>
#include "ps4_gnm_upload_arena.h"
#include <cstdio>
#include <cstdlib>
#include <utility>

using ps4draw::UploadArena;

static int g_made = 0, g_retired = 0;

static void Check(bool ok, const char* message) {
    if (!ok) {
        fprintf(stderr, "FAIL: %s\n", message);
        exit(1);
    }
}

// What a command buffer's commit and completion do (Commit, CommitDoneFn).
static void EndCommand(UploadArena& a) {
    std::vector<id<MTLBuffer>> chunks;
    a.Take(&chunks);
    std::lock_guard<std::mutex> lk(a.free_mu);
    for (id<MTLBuffer> b : chunks)
        if (!a.Recycle(b)) a.on_retired(b, 1);
}

static id<MTLBuffer> Alloc(UploadArena& a, id<MTLDevice> dev, size_t size, size_t* off = nullptr) {
    id<MTLBuffer> b = nil;
    size_t o = 0;
    void* p = nullptr;
    Check(a.Alloc(dev, size, 16, &b, &o, &p), "allocation failed");
    Check(b && o + size <= b.length && !(o & 15) && p == (uint8_t*)b.contents + o, "offset and pointer agree");
    if (off) *off = o;
    return b;
}

int main() {
    @autoreleasepool {
        id<MTLDevice> dev = MTLCreateSystemDefaultDevice();
        if (!dev) return 77;
        constexpr size_t kMiB = 1u << 20, kChunk = UploadArena::kChunk;
        {
            UploadArena a;
            a.on_new = [](id<MTLBuffer>) { g_made++; };
            a.on_retired = [](id<MTLBuffer>, uint64_t) { g_retired++; };
            size_t o1, o2, o3, o4;
            id<MTLBuffer> small = Alloc(a, dev, 100, &o1);
            id<MTLBuffer> big = Alloc(a, dev, 6 * kMiB, &o2);
            id<MTLBuffer> small2 = Alloc(a, dev, 100, &o3);
            Check(big != small && big.length >= 6 * kMiB && o2 == 0, "a large allocation has a buffer of its own");
            Check(small2 == small && o3 >= o1 + 100, "the chunk being filled goes on being filled after it");
            Check(Alloc(a, dev, kChunk - 64, &o4) != small && o4 == 0, "an allocation that does not fit takes a new chunk");
            Check(g_made == 3 && a.made == 3 && a.taken == 0, "buffers made");
            EndCommand(a);
            Check(a.cur.empty() && a.taken == 1, "the command buffer took them");
            Check(a.free_list.size() == 2 && a.free_big.empty() && g_retired == 1, "by default large buffers are not kept");
        }
        g_made = g_retired = 0;
        UploadArena a;
        a.on_new = [](id<MTLBuffer>) { g_made++; };
        a.on_retired = [](id<MTLBuffer>, uint64_t) { g_retired++; };
        a.keep.store(UploadArena::kKeep + 1);
        id<MTLBuffer> b6 = Alloc(a, dev, 6 * kMiB), b20 = Alloc(a, dev, 20 * kMiB);
        EndCommand(a);
        Check(a.free_big.size() == 2 && g_retired == 0, "kept when more chunks are");
        Check(Alloc(a, dev, 5 * kMiB) == b6, "a large allocation reuses the smallest that holds it");
        Check(Alloc(a, dev, 5 * kMiB) != b20, "not one more than twice its size");
        Check(Alloc(a, dev, 12 * kMiB) == b20, "one up to twice its size");
        Check(g_made == 3, "one was made");
        EndCommand(a);
        // one command buffer never gets the same buffer twice
        id<MTLBuffer> x = Alloc(a, dev, 5 * kMiB), y = Alloc(a, dev, 5 * kMiB);
        Check(x != y && g_made == 3, "two large ones at once");
        EndCommand(a);
        // limits: how many, and how much memory
        for (size_t i = 0; i < UploadArena::kBigKeep + 4; ++i) Alloc(a, dev, 5 * kMiB);
        EndCommand(a);
        Check(a.free_big.size() == UploadArena::kBigKeep && g_retired > 0, "at most kBigKeep");
        g_retired = 0;
        Alloc(a, dev, UploadArena::kBigKeepBytes + kMiB);
        EndCommand(a);
        Check(g_retired == 1, "none over kBigKeepBytes");
        // the chunks' own limit
        for (size_t i = 0; i < UploadArena::kKeep + 8; ++i) Alloc(a, dev, kChunk);
        g_retired = 0;
        EndCommand(a);
        Check(a.free_list.size() == UploadArena::kKeep + 1 && g_retired == 7, "at most `keep` chunks");
        printf("upload arena: OK\n");
    }
}
