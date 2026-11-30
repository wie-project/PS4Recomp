// SPDX-License-Identifier: GPL-2.0-or-later
#include "ps4_direct_mem.h"
#include <assert.h>
#include <stdint.h>
#include <stdlib.h>
#include <string.h>
#include <sys/mman.h>

int32_t sceKernelIsNeoMode(void) { return 0; }
void ps4_gnm_guest_remapped(uint64_t addr, uint64_t size) { (void)addr; (void)size; }

static void check_query(GuestContext *ctx, uint64_t addr, uint64_t start, uint64_t end,
                        int pooled, int committed) {
    OrbisKernelVirtualQueryInfo info;
    memset(&info, 0xa5, sizeof(info));
    assert(sceKernelVirtualQuery(ctx, (void *)(uintptr_t)addr, 0, &info, sizeof(info)) == 0);
    assert((uint64_t)(uintptr_t)info.start == start);
    assert((uint64_t)(uintptr_t)info.end == end);
    assert((int)info.isPooledMemory == pooled);
    assert((int)info.isCommitted == committed);
}

// Unmapping direct memory keeps its contents; releasing it returns its pages to the host.
static void check_direct_release(void) {
    const size_t len = 64u << 20;
    GuestContext ctx = {0};
    assert(pthread_mutex_init(&ctx.vm_mutex, NULL) == 0);
    ctx.mem_size = 256u << 20;
    ctx.mem_base = mmap(NULL, ctx.mem_size, PROT_READ | PROT_WRITE, MAP_ANON | MAP_PRIVATE, -1, 0);
    assert(ctx.mem_base != MAP_FAILED);
    ctx.vm_extents = calloc(1, sizeof(*ctx.vm_extents));
    assert(ctx.vm_extents);
    ctx.vm_extents->addr = 0x10000;
    ctx.vm_extents->size = ctx.mem_size - 0x10000;
    ctx.vm_extents->is_free = true;

    off_t phys = -1;
    assert(sceKernelAllocateMainDirectMemory(len, 0x10000, 0, &phys) == 0);
    void *a = NULL;
    assert(sceKernelMapDirectMemory(&ctx, &a, len, 3, 0, phys, 0x10000) == 0);
    memset(ctx.mem_base + (uintptr_t)a, 7, len);
    assert(recomp_vm_free(&ctx, (uint64_t)(uintptr_t)a, len) == 0);
    void *b = NULL;
    assert(sceKernelMapDirectMemory(&ctx, &b, len, 3, 0, phys, 0x10000) == 0);
    assert(ctx.mem_base[(uintptr_t)b] == 7 && ctx.mem_base[(uintptr_t)b + len - 1] == 7);
    // half of the block: the other half stays
    assert(sceKernelReleaseDirectMemory(&ctx, phys, len / 2) == 0);
    assert(ctx.mem_base[(uintptr_t)b + len / 2] == 7);
    // The footprint does not count unmapped aliases, so the proof is that the pages are fresh.
    off_t again = -1;
    void *c = NULL;
    assert(sceKernelAllocateMainDirectMemory(len / 2, 0x10000, 0, &again) == 0 && again == phys);
    assert(sceKernelMapDirectMemory(&ctx, &c, len / 2, 3, 0, again, 0x10000) == 0);
    for (size_t i = 0; i < len / 2; i += 0x4000) assert(ctx.mem_base[(uintptr_t)c + i] == 0);
    assert(sceKernelReleaseDirectMemory(&ctx, phys, len) == 0);

    while (ctx.vm_extents) {
        GuestVMExtent *next = ctx.vm_extents->next;
        free(ctx.vm_extents);
        ctx.vm_extents = next;
    }
    munmap(ctx.mem_base, ctx.mem_size);
    assert(pthread_mutex_destroy(&ctx.vm_mutex) == 0);
}

int main(void) {
    check_direct_release();
    GuestContext ctx = {0};
    assert(pthread_mutex_init(&ctx.vm_mutex, NULL) == 0);
    ctx.mem_size = 0x100000;
    ctx.vm_extents = calloc(1, sizeof(*ctx.vm_extents));
    assert(ctx.vm_extents);
    ctx.vm_extents->addr = 0x10000;
    ctx.vm_extents->size = 0x40000;
    ctx.vm_extents->is_free = true;

    void *pool = NULL;
    assert(sceKernelMemoryPoolReserve(&ctx, NULL, 0x30000, 0x10000, 0, &pool) == 0);
    uint64_t base = (uint64_t)(uintptr_t)pool;
    check_query(&ctx, base, base, base + 0x30000, 0, 0);
    assert(sceKernelMemoryPoolCommit(&ctx, (void *)(uintptr_t)(base + 0x10000), 0x10000, 0, 0, 0) == 0);
    check_query(&ctx, base, base, base + 0x10000, 0, 0);
    check_query(&ctx, base + 0x10000, base + 0x10000, base + 0x20000, 1, 1);
    check_query(&ctx, base + 0x20000, base + 0x20000, base + 0x30000, 0, 0);
    assert(sceKernelMemoryPoolDecommit(&ctx, (void *)(uintptr_t)(base + 0x10000), 0x10000, 0) == 0);
    check_query(&ctx, base + 0x10000, base, base + 0x30000, 0, 0);
    OrbisKernelVirtualQueryInfo info; // free memory has no mapping to report
    assert(sceKernelVirtualQuery(&ctx, (void *)(uintptr_t)(base + 0x30000), 0, &info, sizeof(info)) == (int)0x8002000d);
    uint64_t mapped = recomp_vm_alloc_named_aligned(&ctx, 0x4000, 0x4000, PROT_NONE, 0, "flexible");
    assert(mapped == base + 0x30000);
    check_query(&ctx, mapped, mapped, mapped + 0x4000, 0, 1);
    void *reserved = NULL;
    assert(sceKernelReserveVirtualRange(&ctx, &reserved, 0x4000, 0, 0x4000) == 0);
    uint64_t reserved_addr = (uint64_t)(uintptr_t)reserved;
    check_query(&ctx, reserved_addr, reserved_addr, reserved_addr + 0x4000, 0, 0);

    while (ctx.vm_extents) {
        GuestVMExtent *next = ctx.vm_extents->next;
        free(ctx.vm_extents);
        ctx.vm_extents = next;
    }
    assert(pthread_mutex_destroy(&ctx.vm_mutex) == 0);
    return 0;
}
