// Gives host pages at guest addresses with nothing mapped back to the host.
//
// Guest memory is one anonymous read-write mapping, so reading an address the guest has not mapped (or has
// unmapped again) is no fault: it allocates a zero page, which then stays. A title that streams textures
// maps only part of each texture's address range, while the renderer reads and binds whole ranges; that left
// 3.2 GiB of such pages after 90 s of one title (1546 ranges of 5.6 MiB, each 5.2 MiB dirty).
//
// Only a free extent and a reservation nothing was mapped into (named exactly "reserved") are given back,
// under vm_mutex: a mapping changes its extent under it before it touches the host pages, and an unmapping
// keeps its extent mapped until it is done with them. Memory shared with another mapping is never touched.
#pragma once
#include "recomp_context.h"

#include <pthread.h>
#include <stdbool.h>
#include <stdint.h>
#include <string.h>
#include <sys/mman.h>
#if defined(__APPLE__)
#include <mach/mach.h>
#include <mach/mach_vm.h>
#endif

#define RECOMP_VM_PAGE 16384ULL

// Replaces the private pages in [p, p + len) that hold memory by untouched ones; returns their bytes.
static inline uint64_t recomp_vm_drop_pages(uint8_t *p, uint64_t len) {
    uint64_t dropped = 0;
#if defined(__APPLE__)
    const mach_vm_address_t start = ((mach_vm_address_t)(uintptr_t)p + RECOMP_VM_PAGE - 1) & ~(RECOMP_VM_PAGE - 1);
    const mach_vm_address_t end = ((mach_vm_address_t)(uintptr_t)p + len) & ~(RECOMP_VM_PAGE - 1);
    for (mach_vm_address_t at = start; at < end;) {
        mach_vm_address_t addr = at;
        mach_vm_size_t size = 0;
        vm_region_extended_info_data_t info;
        mach_msg_type_number_t count = VM_REGION_EXTENDED_INFO_COUNT;
        mach_port_t obj = MACH_PORT_NULL;
        if (mach_vm_region(mach_task_self(), &addr, &size, VM_REGION_EXTENDED_INFO, (vm_region_info_t)&info, &count,
                           &obj) != KERN_SUCCESS ||
            addr >= end)
            break;
        const mach_vm_address_t a = addr > at ? addr : at, b = addr + size < end ? addr + size : end;
        const uint64_t pages = (uint64_t)info.pages_resident + info.pages_swapped_out;
        const bool own = info.share_mode == SM_PRIVATE || info.share_mode == SM_COW || info.share_mode == SM_PRIVATE_ALIASED;
        if (b > a && pages && own && info.protection == (VM_PROT_READ | VM_PROT_WRITE) &&
            mmap((void *)(uintptr_t)a, b - a, PROT_READ | PROT_WRITE, MAP_FIXED | MAP_ANON | MAP_PRIVATE, -1, 0) !=
                MAP_FAILED) {
            const uint64_t had = pages * RECOMP_VM_PAGE;
            dropped += had < b - a ? had : b - a; // a region reaching out of the range: at most the range
        }
        at = b;
    }
#else
    (void)p;
    (void)len;
#endif
    return dropped;
}

// One step: at most `max` unmapped extents from guest address *cursor on. *cursor is then where the next step
// starts, 0 when the end was reached. Returns the bytes given back. proc: the process context (the extents').
static inline uint64_t recomp_vm_release_step(GuestContext *proc, uint64_t *cursor, size_t max) {
    uint64_t dropped = 0, next = 0;
    size_t n = 0;
    pthread_mutex_lock(&proc->vm_mutex);
    for (const GuestVMExtent *e = proc->vm_extents; e; e = e->next) {
        if (e->size == 0 || e->addr < *cursor) continue;
        if (!e->is_free && strcmp(e->name, "reserved") != 0) continue;
        if (n == max) {
            next = e->addr;
            break;
        }
        n++;
        if (e->addr < 0x10000ULL || e->addr >= proc->mem_size || e->size > proc->mem_size - e->addr) continue;
        dropped += recomp_vm_drop_pages(proc->mem_base + e->addr, e->size);
    }
    *cursor = next;
    pthread_mutex_unlock(&proc->vm_mutex);
    return dropped;
}
