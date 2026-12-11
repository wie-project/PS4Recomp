#ifndef PS4_DIRECT_MEM_H
#define PS4_DIRECT_MEM_H

#include "recomp_runtime.h"
#include <stdint.h>
#include <stddef.h>
#include <sys/types.h>

#ifdef __cplusplus
extern "C" {
#endif

// Memory the kernel gives a game process, in MiB. The direct memory size is derived from the
// process's SceKernelMemParam (see ps4_direct_mem_size_rule); the values are the ones shadPS4
// uses (linker.cpp, memory.cpp SetupMemoryRegions). The Naughty Dog engine of The Last of Us
// Remastered and Uncharted 4 tells a retail console from a development kit by comparing
// sceKernelGetDirectMemorySize() with exactly 4608 MiB (base) and 5120 MiB (Neo), the rule's
// values for their parameters.
#define PS4_MEM_TOTAL_MIB 5248ULL                // base mode, flexible memory included
#define PS4_MEM_TOTAL_NEO_MIB 5888ULL            // Neo (PS4 Pro) mode
#define PS4_MEM_FLEXIBLE_DEFAULT_MIB 512ULL      // flexible memory without flexible_memory_size
#define PS4_MEM_FLEXIBLE_BASE_MIB 64ULL          // added to flexible_memory_size
#define PS4_MEM_NO_EXTENDED_2_BASE_MIB 128ULL    // taken in base mode without extended memory 2
#define PS4_MEM_NO_EXTENDED_1_NEO_MIB 256ULL     // taken in Neo mode without extended memory 1
#define PS4_MEM_SDK_EXTENDED_ALWAYS 0x05000000u  // from SDK 5.00 on, both extended memories are on

// SceKernelVirtualQueryInfo (72 bytes, shadPS4 OrbisVirtualQueryInfo): the flags are one byte,
// the name follows it.
typedef struct OrbisKernelVirtualQueryInfo {
    void *start;
    void *end;
    off_t offset;
    int32_t prot;
    int32_t memoryType;
    uint8_t isFlexibleMemory : 1;
    uint8_t isDirectMemory : 1;
    uint8_t isStack : 1;
    uint8_t isPooledMemory : 1;
    uint8_t isCommitted : 1;
    char name[32];
} OrbisKernelVirtualQueryInfo;
_Static_assert(sizeof(OrbisKernelVirtualQueryInfo) == 72, "SceKernelVirtualQueryInfo is 72 bytes");
_Static_assert(__builtin_offsetof(OrbisKernelVirtualQueryInfo, name) == 0x21, "name follows the flag byte");

// SceKernelBatchMapEntry (32 bytes), the element of sceKernelBatchMap's array. `start` holds a
// guest address and is written back by the map operations.
typedef enum OrbisKernelBatchMapOp {
    ORBIS_KERNEL_BATCH_MAP_DIRECT = 0,        // sceKernelMapDirectMemory(start, length, protection, offset)
    ORBIS_KERNEL_BATCH_MAP_UNMAP = 1,         // sceKernelMunmap(start, length)
    ORBIS_KERNEL_BATCH_MAP_PROTECT = 2,       // sceKernelMprotect(start, length, protection)
    ORBIS_KERNEL_BATCH_MAP_FLEXIBLE = 3,      // sceKernelMapFlexibleMemory(start, length, protection)
    ORBIS_KERNEL_BATCH_MAP_TYPE_PROTECT = 4   // sceKernelMtypeprotect(start, length, type, protection)
} OrbisKernelBatchMapOp;

typedef struct OrbisKernelBatchMapEntry {
    uint64_t start;
    uint64_t offset;
    uint64_t length;
    int8_t protection;
    int8_t type;
    int16_t reserved;
    int32_t operation;
} OrbisKernelBatchMapEntry;

typedef struct OrbisDirectMemoryQueryInfo {
    uint64_t start;
    uint64_t end;
    int32_t memoryType;
} OrbisDirectMemoryQueryInfo;

// Direct memory size of a process with SDK version `sdk` in Neo mode `neo`. `has_flex` says
// whether the SceKernelMemParam holds a flexible_memory_size pointer, `flex` is its value in
// bytes; `ext1` and `ext2` are the param's extended memory flags (used before SDK 5.00 only).
// Returns bytes; 0 when the flexible memory leaves no direct memory.
uint64_t ps4_direct_mem_size_rule(uint32_t sdk, int neo, int has_flex, uint64_t flex, int ext1, int ext2);
// Sets the direct memory size from the guest SceProcParam at `proc_param_addr` (0: none): its size,
// sdk_version (+0x10) and mem_param (+0x40), and the SceKernelMemParam fields within its size:
// flexible_memory_size (+0x10), extended_memory_1 (+0x18), extended_memory_2 (+0x28).
// PS4_DIRECT_MEM_SIZE=<n>[k|m|g] overrides the result; that is a debugging aid, not console
// behaviour. Runs at process start, before the game allocates direct memory.
void ps4_direct_mem_configure(GuestContext *ctx, uint64_t proc_param_addr);
int ps4_direct_mem_init(void);
void ps4_direct_mem_on_unmap(GuestContext *ctx, uint64_t addr, size_t size);
void ps4_direct_mem_destroy(void);

// Direct Memory
int sceKernelAllocateDirectMemory(off_t searchStart, off_t searchEnd, size_t length, size_t alignment, int type, off_t *physAddrOut);
int sceKernelAllocateMainDirectMemory(size_t length, size_t alignment, int type, off_t *physAddrOut);
int sceKernelGetDirectMemoryType(off_t addr, int32_t *directMemoryTypeOut, void **directMemoryStartOut, void **directMemoryEndOut);
size_t sceKernelGetDirectMemorySize(void);
size_t sceKernelAvailableDirectMemorySize(void);
int sceKernelMapDirectMemory(GuestContext *ctx, void **addrInOut, size_t length, int prot, int flags, off_t physAddr, size_t alignment);
// Release direct memory [physAddr, physAddr + length) and unmap every guest mapping of it
// (shadPS4 DmemManager::Free); the checked form requires the whole range to be allocated.
int sceKernelReleaseDirectMemory(GuestContext *ctx, off_t physAddr, size_t length);
int sceKernelCheckedReleaseDirectMemory(GuestContext *ctx, off_t physAddr, size_t length);
int sceKernelDirectMemoryQuery(off_t offset, int flags, OrbisDirectMemoryQueryInfo *info, size_t infoSize);

// Flexible Memory & VMM
int sceKernelMapFlexibleMemory(GuestContext *ctx, void **addrInOut, size_t length, int prot, int flags);
int sceKernelMapNamedFlexibleMemory(GuestContext *ctx, void **addrInOut, size_t length, int prot, int flags, const char *name);
int sceKernelReserveVirtualRange(GuestContext *ctx, void **addrInOut, size_t length, int flags, size_t alignment);
int sceKernelSetVirtualRangeName(GuestContext *ctx, const void *addr, size_t len, const char *name);
int sceKernelMprotect(GuestContext *ctx, const void *addr, size_t size, int prot);
int sceKernelMtypeprotect(GuestContext *ctx, const void *addr, size_t size, int mtype, int prot);
int sceKernelConfiguredFlexibleMemorySize(GuestContext *ctx, uint64_t *sizeOut);
size_t sceKernelAvailableFlexibleMemorySize(GuestContext *ctx);
int sceKernelBatchMap(GuestContext *ctx, OrbisKernelBatchMapEntry *entries, int numEntries, int *numEntriesOut);
int sceKernelBatchMap2(GuestContext *ctx, OrbisKernelBatchMapEntry *entries, int numEntries, int *numEntriesOut,
                       int flags);
int sceKernelVirtualQuery(GuestContext *ctx, const void *addr, int flags, OrbisKernelVirtualQueryInfo *info, size_t infoSize);
int sceKernelQueryMemoryProtection(GuestContext *ctx, const void *addr, void **start, void **end, int *prot);

// Memory Pools
int sceKernelMemoryPoolReserve(GuestContext *ctx, void *addrIn, size_t len, size_t alignment, int flags, void **addrOut);
int sceKernelMemoryPoolExpand(GuestContext *ctx, off_t searchStart, off_t searchEnd, size_t len, size_t alignment, off_t *physAddrOut);
int sceKernelMemoryPoolCommit(GuestContext *ctx, void *addr, size_t len, int type, int prot, int flags);
int sceKernelMemoryPoolDecommit(GuestContext *ctx, void *addr, size_t len, int flags);

// Guest execution shims
void shim_sceKernelAllocateDirectMemory(GuestContext *ctx);
void shim_sceKernelAllocateMainDirectMemory(GuestContext *ctx);
void shim_sceKernelGetDirectMemoryType(GuestContext *ctx);
void shim_sceKernelReleaseDirectMemory(GuestContext *ctx);
void shim_sceKernelCheckedReleaseDirectMemory(GuestContext *ctx);
void shim_sceKernelDirectMemoryQuery(GuestContext *ctx);
void shim_sceKernelMapDirectMemory(GuestContext *ctx);
void shim_sceKernelMapDirectMemory2(GuestContext *ctx);
void shim_sceKernelGetDirectMemorySize(GuestContext *ctx);
void shim_sceKernelAvailableDirectMemorySize(GuestContext *ctx);
void shim_sceKernelMapFlexibleMemory(GuestContext *ctx);
void shim_sceKernelMapNamedFlexibleMemory(GuestContext *ctx);
void shim_sceKernelReserveVirtualRange(GuestContext *ctx);
void shim_sceKernelSetVirtualRangeName(GuestContext *ctx);
void shim_sceKernelMprotect(GuestContext *ctx);
void shim_sceKernelMtypeprotect(GuestContext *ctx);
void shim_sceKernelBatchMap(GuestContext *ctx);
void shim_sceKernelBatchMap2(GuestContext *ctx);
void shim_sceKernelConfiguredFlexibleMemorySize(GuestContext *ctx);
void shim_sceKernelAvailableFlexibleMemorySize(GuestContext *ctx);
void shim_sceKernelVirtualQuery(GuestContext *ctx);
void shim_sceKernelQueryMemoryProtection(GuestContext *ctx);
void shim_sceKernelMemoryPoolReserve(GuestContext *ctx);
void shim_sceKernelMemoryPoolExpand(GuestContext *ctx);
void shim_sceKernelMemoryPoolCommit(GuestContext *ctx);
void shim_sceKernelMemoryPoolDecommit(GuestContext *ctx);

#ifdef __cplusplus
}
#endif

#endif // PS4_DIRECT_MEM_H
