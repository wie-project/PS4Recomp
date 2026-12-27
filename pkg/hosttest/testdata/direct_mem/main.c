// SPDX-License-Identifier: GPL-2.0-or-later

// Direct memory release (kernel/memory/ps4_direct_mem.c) against shadPS4's
// DmemManager::Free, over the real physical aliasing (mach_vm_remap) and stand-ins for the
// guest VM allocator.
//
//  release  releasing part of an allocation frees only that part: the rest stays allocated
//           and mapped, the next allocation does not reuse it (so it does not alias the memory
//           still in use), and the guest mappings of the released part are unmapped; the
//           checked form fails with ENOENT on a range not wholly allocated and both forms
//           with EINVAL on an unaligned one; releasing frees neighbouring parts together.
//  query    sceKernelVirtualQuery as shadPS4's MemoryManager::VirtualQuery: a reserved range
//           is neither committed nor accessible, direct memory is committed with its physical
//           offset (also inside the mapping) and memory type, flexible memory is committed;
//           an unmapped address is EACCES, or with flags bit 0 the next mapping; the info is
//           the 72-byte SceKernelVirtualQueryInfo with the name at 0x21.

#include "ps4_direct_mem.h"
#include <pthread.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <sys/mman.h>

#define CHECK(c)                                                                  \
    do {                                                                          \
        if (!(c)) {                                                               \
            fprintf(stderr, "%s:%d: check failed: %s\n", __FILE__, __LINE__, #c); \
            exit(1);                                                              \
        }                                                                         \
    } while (0)

#define KB(n) ((uint64_t)(n) << 10)
#define MB(n) ((uint64_t)(n) << 20)
#define EINVAL_ 0x80020016
#define ENOENT_ 0x80020002

// ---- Guest VM stand-ins: a bump allocator over a reserved guest range; recomp_vm_free records
// the ranges and detaches their direct-memory aliasing as the runtime's does.
static uint64_t s_next = 0x100000000ULL;
static uint64_t s_freed[16][2];
static int s_nfreed;

int32_t sceKernelIsNeoMode(void) { return 0; }
// Each allocation is an extent of the process's list, in address order.
uint64_t recomp_vm_alloc_named_aligned(GuestContext *ctx, size_t size, size_t alignment, int prot, int flags,
                                       const char *name) {
    s_next = (s_next + alignment - 1) & ~(uint64_t)(alignment - 1);
    const uint64_t a = s_next;
    s_next += size;
    GuestVMExtent *e = calloc(1, sizeof(*e));
    CHECK(e);
    e->addr = a;
    e->size = size;
    e->prot = prot;
    e->flags = flags;
    e->is_reserved = strcmp(name, "reserved") == 0;
    strncpy(e->name, name, sizeof(e->name) - 1);
    GuestVMExtent **pp = &ctx->vm_extents;
    while (*pp) {
        e->prev = *pp;
        pp = &(*pp)->next;
    }
    *pp = e;
    return a;
}
uint64_t recomp_vm_alloc_fixed(GuestContext *ctx, uint64_t desired_addr, size_t size, int prot, int flags,
                               const char *name) {
    return (uint64_t)-1;
}
int recomp_vm_free(GuestContext *ctx, uint64_t addr, size_t size) {
    CHECK(s_nfreed < 16);
    s_freed[s_nfreed][0] = addr;
    s_freed[s_nfreed][1] = size;
    s_nfreed++;
    ps4_direct_mem_on_unmap(ctx, addr, size);
    return 0;
}
void ps4_gnm_guest_remapped(uint64_t addr, uint64_t size) {}
void ps4_gnm_notify_cpu_write(uint64_t addr, uint64_t size) {}
uint64_t ps4_hitch_now_ns(void) { return 0; }
void ps4_hitch_add_ns(int kind, uint64_t ns) {}
bool recomp_vm_split_extent_at(GuestContext *proc, uint64_t at) { return true; }
GuestVMExtent *recomp_vm_find(GuestContext *ctx, uint64_t addr) { return NULL; }
void recomp_vm_note_change(void) {}
int recomp_vm_pool_set_committed(GuestContext *ctx, uint64_t addr, size_t size, bool committed) { return 0; }
// PS4_GUEST_DISCARD (recomp_runtime.c) off, as by default: the callers keep their own path
int recomp_guest_discard(GuestContext *ctx, uint64_t addr, uint64_t len, int site) { return 0; }

static GuestContext *g_ctx;

static uint64_t alloc_dmem(uint64_t len, uint64_t align) {
    off_t phys = -1;
    CHECK(sceKernelAllocateDirectMemory(0, 0x150000000LL, len, align, 0, &phys) == 0);
    return (uint64_t)phys;
}

static uint64_t map_dmem(uint64_t phys, uint64_t len) {
    void *va = NULL;
    CHECK(sceKernelMapDirectMemory(g_ctx, &va, len, 3, 0, (off_t)phys, KB(16)) == 0);
    return (uint64_t)va;
}

static void test_release(void) {
    // A heap-like allocation at phys 0, mapped and filled.
    const uint64_t heap = alloc_dmem(MB(256), MB(2));
    CHECK(heap == 0);
    const uint64_t heap_va = map_dmem(heap, MB(256));
    memset(g_ctx->mem_base + heap_va, 0x11, MB(20));

    // Unaligned ranges.
    CHECK((uint32_t)sceKernelCheckedReleaseDirectMemory(g_ctx, 0x1000, KB(16)) == EINVAL_);
    CHECK((uint32_t)sceKernelReleaseDirectMemory(g_ctx, 0, 0x1000) == EINVAL_);
    // A checked release of memory that is not wholly allocated.
    CHECK((uint32_t)sceKernelCheckedReleaseDirectMemory(g_ctx, (off_t)MB(255), MB(2)) == ENOENT_);
    CHECK(s_nfreed == 0);

    // Release the first 2 MiB of the allocation: only they are unmapped and freed.
    CHECK(sceKernelCheckedReleaseDirectMemory(g_ctx, 0, MB(2)) == 0);
    CHECK(s_nfreed == 1 && s_freed[0][0] == heap_va && s_freed[0][1] == MB(2));
    // Released again: no longer allocated.
    CHECK((uint32_t)sceKernelCheckedReleaseDirectMemory(g_ctx, 0, KB(64)) == ENOENT_);

    // The next allocations come from past the allocation (the freed 2 MiB are too small for
    // them), so writing them leaves the memory of the allocation still in use alone.
    for (int i = 0; i < 6; i++) {
        const uint64_t phys = alloc_dmem(MB(3), KB(16));
        CHECK(phys >= MB(256));
        const uint64_t va = map_dmem(phys, MB(3));
        memset(g_ctx->mem_base + va, 0x80, MB(3));
    }
    for (uint64_t off = MB(2); off < MB(20); off += KB(4)) {
        CHECK(g_ctx->mem_base[heap_va + off] == 0x11);
    }
    // A 64 KiB allocation reuses the released 2 MiB.
    CHECK(alloc_dmem(KB(64), KB(64)) == 0);

    // The unchecked form frees the allocated parts of a range that is partly free, and
    // neighbouring free parts merge: [64K, 2M) was free, [2M, 4M) is released with it.
    CHECK(sceKernelReleaseDirectMemory(g_ctx, (off_t)KB(64), MB(4) - KB(64)) == 0);
    CHECK(alloc_dmem(MB(4) - KB(64), KB(64)) == KB(64));
}

static void test_query(void) {
    OrbisKernelVirtualQueryInfo q;
    CHECK(sizeof(q) == 72);

    void *res = NULL;
    CHECK(sceKernelReserveVirtualRange(g_ctx, &res, KB(256), 0, KB(256)) == 0);
    memset(&q, 0xcc, sizeof(q));
    CHECK(sceKernelVirtualQuery(g_ctx, res, 0, &q, sizeof(q)) == 0);
    CHECK(q.start == res && (uint64_t)q.end == (uint64_t)res + KB(256));
    CHECK(!q.isCommitted && !q.isDirectMemory && !q.isFlexibleMemory && q.prot == 0 && q.offset == 0);
    CHECK(strcmp(q.name, "reserved") == 0);

    alloc_dmem(MB(2), KB(64)); // the mapping's offset is then not 0
    const uint64_t phys = alloc_dmem(MB(1), KB(64));
    CHECK(phys == MB(2));
    const uint64_t va = map_dmem(phys, MB(1));
    CHECK(sceKernelVirtualQuery(g_ctx, (void *)(va + KB(48)), 0, &q, sizeof(q)) == 0);
    CHECK(q.isDirectMemory && q.isCommitted && !q.isFlexibleMemory);
    CHECK((uint64_t)q.start == va && (uint64_t)q.end == va + MB(1) && (uint64_t)q.offset == phys);
    CHECK(q.memoryType == 0);

    void *flex = NULL;
    CHECK(sceKernelMapNamedFlexibleMemory(g_ctx, &flex, KB(64), 3, 0, "flex") == 0);
    CHECK(sceKernelVirtualQuery(g_ctx, flex, 0, &q, sizeof(q)) == 0);
    CHECK(q.isFlexibleMemory && q.isCommitted && !q.isDirectMemory && q.prot == 3);

    // Below every mapping: EACCES, or the first mapping with flags bit 0.
    CHECK((uint32_t)sceKernelVirtualQuery(g_ctx, (void *)0x10000, 0, &q, sizeof(q)) == 0x8002000d);
    CHECK(sceKernelVirtualQuery(g_ctx, (void *)0x10000, 1, &q, sizeof(q)) == 0);
    CHECK(q.start == res && !q.isCommitted);
}

int main(int argc, char **argv) {
    if (argc < 2) return 2;
    g_ctx = (GuestContext *)calloc(1, sizeof(GuestContext));
    g_ctx->mem_size = 1ULL << 36;
    g_ctx->mem_base = mmap(NULL, g_ctx->mem_size, PROT_NONE, MAP_ANON | MAP_PRIVATE, -1, 0);
    CHECK(g_ctx->mem_base != MAP_FAILED);
    pthread_mutex_init(&g_ctx->vm_mutex, NULL);
    CHECK(ps4_direct_mem_init() == 0);
    if (strcmp(argv[1], "release") == 0) {
        test_release();
    } else if (strcmp(argv[1], "query") == 0) {
        test_query();
    } else {
        return 2;
    }
    printf("PASS %s\n", argv[1]);
    return 0;
}
