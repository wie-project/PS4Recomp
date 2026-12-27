// Host test of recomp_vm_release_step (pkg/runtime/core/recomp_vm_release.h): the pages of unmapped guest
// addresses go back to the host, everything mapped keeps its bytes. Build and run: tools/gnm_memory_unit.sh.
#include "recomp_vm_release.h"

#include <mach/mach.h>
#include <stdio.h>
#include <stdlib.h>

#define CHECK(c)                                                         \
    do {                                                                 \
        if (!(c)) {                                                      \
            fprintf(stderr, "FAIL %s:%d: %s\n", __FILE__, __LINE__, #c); \
            exit(1);                                                     \
        }                                                                \
    } while (0)

#define M (1ULL << 20)

static uint64_t footprint(void) {
    task_vm_info_data_t info;
    mach_msg_type_number_t n = TASK_VM_INFO_COUNT;
    CHECK(task_info(mach_task_self(), TASK_VM_INFO, (task_info_t)&info, &n) == KERN_SUCCESS);
    return info.phys_footprint;
}

static bool all(const uint8_t *p, uint64_t n, uint8_t v) {
    for (uint64_t i = 0; i < n; ++i)
        if (p[i] != v) return false;
    return true;
}

static GuestVMExtent *add(GuestVMExtent **tail, uint64_t addr, uint64_t size, bool is_free, bool is_reserved, const char *name) {
    GuestVMExtent *e = (GuestVMExtent *)calloc(1, sizeof(*e));
    e->addr = addr;
    e->size = size;
    e->is_free = is_free;
    e->is_reserved = is_reserved;
    strncpy(e->name, name, sizeof(e->name) - 1);
    if (*tail) (*tail)->next = e;
    e->prev = *tail;
    *tail = e;
    return e;
}

int main(void) {
    GuestContext *ctx = (GuestContext *)calloc(1, sizeof(*ctx));
    pthread_mutex_init(&ctx->vm_mutex, NULL);
    ctx->mem_size = 256 * M;
    ctx->mem_base = (uint8_t *)mmap(NULL, ctx->mem_size, PROT_READ | PROT_WRITE, MAP_ANON | MAP_PRIVATE, -1, 0);
    CHECK(ctx->mem_base != MAP_FAILED);
    uint8_t *const g = ctx->mem_base;

    // a texture's range as a streaming title leaves it: 48 MiB reserved, the last 128 KiB mapped direct memory
    GuestVMExtent *tail = NULL;
    ctx->vm_extents = add(&tail, 16 * M, 48 * M - 128 * 1024, false, true, "reserved");
    add(&tail, 64 * M - 128 * 1024, 128 * 1024, false, false, "direct_mem");
    add(&tail, 64 * M, 8 * M, false, true, "gnm_tess_ring_reserved"); // in use, whatever its name says
    add(&tail, 72 * M, 8 * M, false, true, "pool_reserved");
    add(&tail, 80 * M, 8 * M, false, false, "anon");
    add(&tail, 88 * M, 40 * M, true, false, "");
    // memory shared with another mapping inside a free range (a mapping the bookkeeping does not know)
    uint8_t *phys = (uint8_t *)mmap(NULL, 4 * M, PROT_READ | PROT_WRITE, MAP_ANON | MAP_PRIVATE, -1, 0);
    memset(phys, 7, 4 * M);
    mach_vm_address_t at = (mach_vm_address_t)(uintptr_t)(g + 100 * M);
    vm_prot_t cur = 0, max = 0;
    CHECK(mach_vm_remap(mach_task_self(), &at, 4 * M, 0, VM_FLAGS_FIXED | VM_FLAGS_OVERWRITE, mach_task_self(),
                        (mach_vm_address_t)(uintptr_t)phys, FALSE, &cur, &max, VM_INHERIT_SHARE) == KERN_SUCCESS);
    // outside every extent, and around the first
    memset(g + 1 * M, 3, 2 * M);

    // reading the reserved and the free range is what allocates the pages
    uint64_t sum = 0;
    for (uint64_t i = 16 * M; i < 64 * M; i += 4096) sum += g[i];
    CHECK(sum == 0);
    memset(g + 64 * M - 128 * 1024, 5, 128 * 1024);
    memset(g + 64 * M, 6, 24 * M);
    memset(g + 88 * M, 9, 12 * M);
    memset(g + 16 * M, 1, 48 * M - 128 * 1024);

    const uint64_t before = footprint();
    uint64_t cursor = 0, bytes = 0;
    int steps = 0;
    do {
        bytes += recomp_vm_release_step(ctx, &cursor, 1);
        CHECK(++steps < 10);
    } while (cursor);
    const uint64_t after = footprint();
    CHECK(steps == 2); // two extents to go through
    const uint64_t want = 48 * M - 128 * 1024 + 12 * M;
    fprintf(stderr, "given back %llu MiB of %llu, footprint -%lld MiB\n", bytes / M, want / M, (long long)(before - after) / (long long)M);
    CHECK(bytes >= want - M && bytes <= want + M);
    CHECK(before - after >= want - 2 * M);

    // mapped memory keeps its bytes; what was given back reads as zero
    CHECK(all(g + 64 * M - 128 * 1024, 128 * 1024, 5) && all(g + 64 * M, 24 * M, 6) && all(g + 100 * M, 4 * M, 7));
    CHECK(all(g + 1 * M, 2 * M, 3));
    CHECK(all(g + 16 * M, 48 * M - 128 * 1024, 0) && all(g + 88 * M, 12 * M, 0));
    g[100 * M] = 8; // still the shared pages
    CHECK(phys[0] == 8);
    // nothing to do the second time but what the checks above read
    cursor = 0;
    recomp_vm_release_step(ctx, &cursor, 100);
    CHECK(cursor == 0);
    cursor = 0;
    CHECK(recomp_vm_release_step(ctx, &cursor, 100) == 0);
    printf("vm release: ok\n");
    return 0;
}
