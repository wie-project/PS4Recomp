#include "recomp_runtime.h"
#include "ps4_kernel_sys.h"
#include "ps4_sysmodule.h"
#include "ps4_fiber.h"
#include "ps4_syscalls.h"
#include "ps4_threading.h"
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <sys/time.h>
#include <errno.h>
#include <uuid/uuid.h>
#if defined(__APPLE__)
#include <mach/mach.h>
#include <mach/mach_time.h>
#endif

int32_t sceKernelGetCurrentCpu(void) {
    if (g_current_ctx) {
        return (int32_t)(g_current_ctx->thread_id % 8);
    }
    return 0;
}

int32_t sceKernelGetCpumode(void) {
    return 1; // 7-core high-performance gaming mode
}

// PS4 Pro (Neo) mode: 4K checkerboard targets and Neo-only shaders. Comes from the startup
// settings (on by default; PS4_PRO=0|1 overrides; the older PS4_NEO_MODE=0|1 still works).
static int ps4_neo_mode(void) {
    static int mode = -1;
    if (mode < 0) {
        const char *e = getenv("PS4_NEO_MODE");
        mode = (e && *e) ? (e[0] == '1') : (ps4_host_setting_pro_mode() != 0);
    }
    return mode;
}

int32_t sceKernelIsNeoMode(void) {
    return ps4_neo_mode();
}

int32_t sceKernelHasNeoMode(void) {
    return ps4_neo_mode();
}

int32_t sceKernelIsAuthenticNeo(void) {
    return ps4_neo_mode();
}

uint32_t ps4_compiled_sdk_version(const GuestContext *ctx) {
    const GuestContext *proc = ctx && ctx->process_ctx ? ctx->process_ctx : ctx;
    if (!proc || !proc->mem_base || !proc->proc_param_addr || proc->proc_param_addr + 0x18 > proc->mem_size) {
        return 0;
    }
    // SceProcParam: u64 size; u32 magic; u32 entry_count; u32 sdk_version at +0x10.
    const uint8_t *pp = proc->mem_base + proc->proc_param_addr;
    if (*(const uint64_t *)pp < 0x14) return 0;
    return *(const uint32_t *)(pp + 0x10);
}

int32_t sceKernelGetCompiledSdkVersion(const GuestContext *ctx, int32_t *ver) {
    if (!ver) return (int32_t)0x80020016; // ORBIS_KERNEL_ERROR_EINVAL
    *ver = (int32_t)ps4_compiled_sdk_version(ctx);
    return 0;
}

void shim_sceKernelGetCompiledSdkVersion(GuestContext *ctx) {
    int32_t *ver = ctx->rdi && ctx->mem_base ? (int32_t *)(ctx->mem_base + ctx->rdi) : NULL;
    ctx->rax = (uint64_t)(int64_t)sceKernelGetCompiledSdkVersion(ctx, ver);
    SHIM_RETURN();
}

int32_t sceKernelGetSystemSwVersion(OrbisKernelSwVersion *version) {
    if (!version) return -EINVAL;
    version->Size = sizeof(OrbisKernelSwVersion);
    strncpy(version->VersionString, " 9.000.001", sizeof(version->VersionString) - 1);
    version->Version = PS4_SYSTEM_SW_VERSION;
    return 0;
}

int32_t sigreturn(void *context) {
    if (!context) return -1;
    return 0;
}

int __Ux86_64_setcontext(void *ucp) {
    if (!ucp) return -1;
    return 0;
}

// stubbed on non-devkit consoles
int32_t sceKernelGetGPI(void) {
    return 0; // SCE_OK
}

enum { MAX_PRT_APERTURES = 3 };

static const uint64_t PRT_AREA_START_ADDR = UINT64_C(0x1000000000);
static const uint64_t PRT_AREA_SIZE = UINT64_C(0xec00000000);

typedef struct {
    uint64_t address;
    uint64_t size;
} PrtAperture;

static PrtAperture PrtApertures[MAX_PRT_APERTURES] = {0};

int32_t sceKernelSetPrtAperture(int32_t id,uint64_t address, size_t size) {
    if (id < 0 || id >= MAX_PRT_APERTURES) {
        return -1;
    }

    if (address < PRT_AREA_START_ADDR || address + size > PRT_AREA_START_ADDR + PRT_AREA_SIZE) {
        return -1;
    }

    if (address % 4096 != 0) {
        return -1;
    }

    fprintf(stdout, "sceKernelSetPrtAperture: id=%d, address=0x%llx, size=0x%zx", id, address, size);
    
    PrtApertures[id].address = address;
    PrtApertures[id].size = size;
    
    return 0;
}

void shim_sceKernelGetCurrentCpu(GuestContext *ctx) {
    ctx->rax = (uint64_t)sceKernelGetCurrentCpu();
    SHIM_RETURN();
}

void shim_sceKernelGetCpumode(GuestContext *ctx) {
    ctx->rax = (uint64_t)sceKernelGetCpumode();
    SHIM_RETURN();
}

void shim_sceKernelIsNeoMode(GuestContext *ctx) {
    ctx->rax = (uint64_t)sceKernelIsNeoMode();
    SHIM_RETURN();
}

void shim_sceKernelHasNeoMode(GuestContext *ctx) {
    ctx->rax = (uint64_t)sceKernelHasNeoMode();
    SHIM_RETURN();
}

void shim_sceKernelIsAuthenticNeo(GuestContext *ctx) {
    ctx->rax = (uint64_t)sceKernelIsAuthenticNeo();
    SHIM_RETURN();
}

void shim_sceKernelGetSystemSwVersion(GuestContext *ctx) {
    uint64_t ver_guest = ctx->rdi;
    if (!ver_guest) {
        ctx->rax = (uint64_t)(int64_t)-EINVAL;
        SHIM_RETURN();
    }
    OrbisKernelSwVersion ver = {0};
    int32_t rc = sceKernelGetSystemSwVersion(&ver);
    if (rc == 0) {
        memcpy(ctx->mem_base + ver_guest, &ver, sizeof(ver));
    }
    ctx->rax = (uint64_t)(int64_t)rc;
    SHIM_RETURN();
}

int32_t sceKernelUuidCreate(void *uuid) {
    if (!uuid) return 0x80020016; // ORBIS_KERNEL_ERROR_EINVAL
    uuid_t u;
    uuid_generate(u);
    memcpy(uuid, u, sizeof(u));
    return 0;
}

int32_t sceKernelSetGPO(uint32_t gpo) {
    (void)gpo;
    // GPO is devkit GPIO pins; retail PS4 returns ORBIS_OK (0).
    return 0;
}

int32_t sceKernelIsProspero(void) {
    // Returns 0 (false): we are running in PS4 (Orbis) mode, not PS5 (Prospero).
    return 0;
}

void shim_sceKernelUuidCreate(GuestContext *ctx) {
    uint64_t uuidGuest = ctx->rdi;
    if (!uuidGuest || !ctx->mem_base) {
        ctx->rax = 0x80020016; // ORBIS_KERNEL_ERROR_EINVAL
        SHIM_RETURN();
    }
    uint8_t u[16];
    int32_t rc = sceKernelUuidCreate(u);
    if (rc == 0) {
        memcpy(ctx->mem_base + uuidGuest, u, sizeof(u));
    }
    ctx->rax = (uint64_t)(int64_t)rc;
    SHIM_RETURN();
}

void shim_sceKernelSetGPO(GuestContext *ctx) {
    uint32_t gpo = (uint32_t)ctx->rdi;
    ctx->rax = (uint64_t)(int64_t)sceKernelSetGPO(gpo);
    SHIM_RETURN();
}

void shim_sceKernelIsProspero(GuestContext *ctx) {
    ctx->rax = (uint64_t)(int64_t)sceKernelIsProspero();
    SHIM_RETURN();
}

void shim___pthread_cxa_finalize(GuestContext *ctx) {
    ctx->rax = 0;
    SHIM_RETURN();
}

void shim__sceKernelRtldThreadAtexitDecrement(GuestContext *ctx) {
    ctx->rax = 0;
    SHIM_RETURN();
}

void shim__sceKernelRtldThreadAtexitIncrement(GuestContext *ctx) {
    ctx->rax = 0;
    SHIM_RETURN();
}

void shim__sceKernelSetThreadAtexitReport(GuestContext *ctx) {
    ctx->rax = 0;
    SHIM_RETURN();
}

void shim__sceKernelSetThreadAtexitCount(GuestContext *ctx) {
    ctx->rax = 0;
    SHIM_RETURN();
}

// The routine every exiting thread calls (shadPS4 _sceKernelSetThreadDtors, posix_pthread_exit).
void shim__sceKernelSetThreadDtors(GuestContext *ctx) {
    ps4_thread_set_dtors(ctx->rdi);
    ctx->rax = 0;
    SHIM_RETURN();
}

static uint64_t g_app_heap_api = 0;
void shim__sceKernelRtldSetApplicationHeapAPI(GuestContext *ctx) {
    g_app_heap_api = ctx->rdi;
    fprintf(stderr, "[ps4-kernel] _sceKernelRtldSetApplicationHeapAPI: table at 0x%llx\n",
            (unsigned long long)ctx->rdi);
    if (ctx->rdi && ctx->mem_base) {
        uint64_t *table = (uint64_t *)(ctx->mem_base + ctx->rdi);
        fprintf(stderr, "[ps4-kernel] heap_malloc=0x%llx, heap_free=0x%llx\n",
                (unsigned long long)table[0], (unsigned long long)table[1]);
    }
    ctx->rax = 0;
    SHIM_RETURN();
}

void shim___elf_phdr_match_addr(GuestContext *ctx) {
    uint64_t addr = ctx->rsi;
    // Return 1 if inside guest memory space, else 0
    ctx->rax = (addr != 0) ? 1 : 0;
    SHIM_RETURN();
}

void shim__is_signal_return(GuestContext *ctx) {
    ctx->rax = 0;
    SHIM_RETURN();
}

void shim_sceKernelGetSanitizerNewReplaceExternal(GuestContext *ctx) {
    ctx->rax = 0;
    SHIM_RETURN();
}

void shim_sceKernelGetSanitizerMallocReplaceExternal(GuestContext *ctx) {
    ctx->rax = 0;
    SHIM_RETURN();
}

void shim_sceKernelIsAddressSanitizerEnabled(GuestContext *ctx) {
    ctx->rax = 0;
    SHIM_RETURN();
}

// stubbed on non-devkit consoles
void shim_sceKernelGetGPI(GuestContext *ctx) {
    ctx->rax = (uint64_t)(int64_t)sceKernelGetGPI();
    SHIM_RETURN();
}

int32_t sceKernelGetPageTableStats(void *stats) {
    if (!stats) return 0x80020016; // ORBIS_KERNEL_ERROR_EINVAL
    uint64_t size = *(uint64_t *)stats;
    if (size >= sizeof(uint64_t) && size <= 4096) {
        memset((char *)stats + sizeof(uint64_t), 0, size - sizeof(uint64_t));
    }
    return 0; // ORBIS_OK
}

void shim_sceKernelGetPageTableStats(GuestContext *ctx) {
    uint64_t stats_addr = ctx->rdi;
    if (!stats_addr) {
        ctx->rax = 0x80020016ULL;
        SHIM_RETURN();
    }
    void *stats = (void *)(ctx->mem_base + stats_addr);
    ctx->rax = (uint64_t)(int64_t)sceKernelGetPageTableStats(stats);
    SHIM_RETURN();
}

void shim_sceKernelSetPrtAperture(GuestContext *ctx) {
    int32_t id = (int32_t)ctx->rdi;
    uint64_t address = ctx->rsi;
    size_t size = (size_t)ctx->rdx;
    ctx->rax = (uint64_t)(int64_t)sceKernelSetPrtAperture(id, address, size);
    SHIM_RETURN();
}

void shim_sceKernelGetPrtAperture(GuestContext *ctx) {
  int32_t id = (int32_t)ctx->rdi;
  uint64_t address_out = ctx->rsi;
  uint64_t size_out = ctx->rdx;

  if (id < 0 || id >= MAX_PRT_APERTURES) {
      ctx->rax = (uint64_t)(int64_t)(int32_t)0x80020016; // EINVAL
      SHIM_RETURN();
  }

  if (!ctx->mem_base || !address_out || !size_out ||
      address_out > ctx->mem_size || size_out > ctx->mem_size ||
      sizeof(uint64_t) > ctx->mem_size - address_out ||
      sizeof(uint64_t) > ctx->mem_size - size_out) {
      ctx->rax = (uint64_t)(int64_t)(int32_t)0x8002000e; // EFAULT
      SHIM_RETURN();
  }

  uint64_t address = PrtApertures[id].address;
  uint64_t size = PrtApertures[id].size;
  memcpy(ctx->mem_base + address_out, &address, sizeof(address));
  memcpy(ctx->mem_base + size_out, &size, sizeof(size));

  ctx->rax = 0;
  SHIM_RETURN();
}

#define ORBIS_KERNEL_ERROR_ESRCH  0x80020003
#define ORBIS_KERNEL_ERROR_EINVAL 0x80020016
#define ORBIS_KERNEL_ERROR_EFAULT 0x8002000e

void shim_sceKernelDebugRaiseException(GuestContext *ctx) {
    uint64_t error = ctx->rdi;
    uint64_t unk = ctx->rsi;
    if (unk != 0) {
        ctx->rax = (uint64_t)(int64_t)(int32_t)ORBIS_KERNEL_ERROR_EINVAL;
        SHIM_RETURN();
        return;
    }
    if (error == 0xa0020007ULL || error == 0xa002000cULL || error == 0xa002000dULL) {
        static int s_nonfatal_logged = 0;
        if (s_nonfatal_logged < 8) {
            s_nonfatal_logged++;
            fprintf(stderr, "[ps4-kernel] Non-fatal debug exception 0x%llx (unk=0x%llx, RIP=0x%llx) ignored\n",
                    (unsigned long long)error, (unsigned long long)unk, (unsigned long long)ctx->rip);
        }
        ctx->rax = 0;
        SHIM_RETURN();
        return;
    }
    fprintf(stderr, "\n[ps4-kernel] Fatal debug exception raised: error=0x%llx (unk=0x%llx, RIP=0x%llx)\n",
            (unsigned long long)error, (unsigned long long)unk, (unsigned long long)ctx->rip);
    recomp_dump_guest_context(ctx);
    fflush(stderr);
    abort();
}

void shim_sceKernelDebugRaiseExceptionOnReleaseMode(GuestContext *ctx) {
    uint64_t error = ctx->rdi;
    uint64_t unk = ctx->rsi;
    if (unk != 0) {
        ctx->rax = (uint64_t)(int64_t)(int32_t)ORBIS_KERNEL_ERROR_EINVAL;
        SHIM_RETURN();
        return;
    }
    if (error == 0xa0020007ULL || error == 0xa002000cULL || error == 0xa002000dULL) {
        static int s_nonfatal_rel_logged = 0;
        if (s_nonfatal_rel_logged < 8) {
            s_nonfatal_rel_logged++;
            fprintf(stderr, "[ps4-kernel] Non-fatal debug exception (release mode) 0x%llx (unk=0x%llx, RIP=0x%llx) ignored\n",
                    (unsigned long long)error, (unsigned long long)unk, (unsigned long long)ctx->rip);
        }
        ctx->rax = 0;
        SHIM_RETURN();
        return;
    }
    fprintf(stderr, "\n[ps4-kernel] Fatal debug exception (release mode) raised: error=0x%llx (unk=0x%llx, RIP=0x%llx)\n",
            (unsigned long long)error, (unsigned long long)unk, (unsigned long long)ctx->rip);
    recomp_dump_guest_context(ctx);
    fflush(stderr);
    abort();
}

void shim_sceKernelPrintBacktraceWithModuleInfo(GuestContext *ctx) {
    fprintf(stderr, "[ps4-kernel] Backtrace with module info requested\n");
    ctx->rax = 0;
    SHIM_RETURN();
}

typedef struct OrbisKernelModuleSegmentInfo {
    uint64_t address;
    uint32_t size;
    int32_t prot;
} OrbisKernelModuleSegmentInfo;

typedef struct OrbisKernelModuleInfo {
    uint64_t st_size;
    char name[256];
    OrbisKernelModuleSegmentInfo segments[4];
    uint32_t num_segments;
    uint8_t fingerprint[20];
} OrbisKernelModuleInfo;

typedef struct OrbisKernelModuleInfoEx {
    uint64_t st_size;
    char name[256];
    int32_t id;
    uint32_t tls_index;
    uint64_t tls_init_addr;
    uint32_t tls_init_size;
    uint32_t tls_size;
    uint32_t tls_offset;
    uint32_t tls_align;
    uint64_t init_proc_addr;
    uint64_t fini_proc_addr;
    uint64_t reserved1;
    uint64_t reserved2;
    uint64_t eh_frame_hdr_addr;
    uint64_t eh_frame_addr;
    uint32_t eh_frame_hdr_size;
    uint32_t eh_frame_size;
    OrbisKernelModuleSegmentInfo segments[4];
    uint32_t segment_count;
} OrbisKernelModuleInfoEx;

// Copies the segments of m (recomp_module_snapshot_segments: the ones the emitter registered)
// into the console's segment-info layout; returns their number.
static uint32_t snapshot_segments_out(const RecompModuleSnapshot *m, OrbisKernelModuleSegmentInfo segs[4]) {
    RecompModuleSegment s[4];
    const uint32_t n = recomp_module_snapshot_segments(m, s);
    for (uint32_t i = 0; i < n; i++) {
        segs[i].address = s[i].addr;
        segs[i].size = (uint32_t)s[i].size;
        segs[i].prot = s[i].prot;
    }
    return n;
}

static int fill_module_info_ex(GuestContext *ctx, uint64_t addr, uint64_t info_addr) {
    if (!info_addr || !ctx->mem_base) return ORBIS_KERNEL_ERROR_EFAULT;
    RecompModuleSnapshot snap;
    if (recomp_module_info_by_addr(addr, &snap) != 0) return ORBIS_KERNEL_ERROR_ESRCH;
    OrbisKernelModuleInfoEx *info = (OrbisKernelModuleInfoEx *)(ctx->mem_base + info_addr);
    memset(info, 0, sizeof(*info));
    info->st_size = sizeof(OrbisKernelModuleInfoEx);
    snprintf(info->name, sizeof(info->name), "%s", snap.name);
    info->id = snap.handle;
    info->eh_frame_hdr_addr = snap.eh_frame_hdr_addr;
    info->eh_frame_hdr_size = (uint32_t)snap.eh_frame_hdr_size;
    info->eh_frame_addr = snap.eh_frame_addr;
    info->eh_frame_size = (uint32_t)snap.eh_frame_size;
    info->segment_count = snapshot_segments_out(&snap, info->segments);
    // Logged on the first call only (unwinding can call this for every frame).
    static int s_logged;
    if (!__atomic_exchange_n(&s_logged, 1, __ATOMIC_RELAXED)) {
        fprintf(stderr, "[ps4-kernel] GetModuleInfoFromAddr: addr=0x%llx -> mod=%s (handle %d), num_segments=%u (first call)\n",
                (unsigned long long)addr, info->name, info->id, info->segment_count);
        for (uint32_t i = 0; i < info->segment_count; i++) {
            fprintf(stderr, "    seg[%u]: addr=0x%llx, size=0x%x, prot=%d\n",
                    i, (unsigned long long)info->segments[i].address, info->segments[i].size, info->segments[i].prot);
        }
    }
    return 0;
}

// The first segment of the module containing rsi, to rdx; ESRCH if no module contains it.
void shim_sceKernelInternalMemoryGetModuleSegmentInfo(GuestContext *ctx) {
    uint64_t seg_out = ctx->rdx;
    if (!seg_out || !ctx->mem_base) {
        ctx->rax = (uint64_t)(int64_t)(int32_t)ORBIS_KERNEL_ERROR_EFAULT;
        SHIM_RETURN();
    }
    RecompModuleSnapshot snap;
    OrbisKernelModuleSegmentInfo segs[4];
    if (recomp_module_info_by_addr(ctx->rsi, &snap) != 0 || snapshot_segments_out(&snap, segs) == 0) {
        ctx->rax = (uint64_t)(int64_t)(int32_t)ORBIS_KERNEL_ERROR_ESRCH;
        SHIM_RETURN();
    }
    *(OrbisKernelModuleSegmentInfo *)(ctx->mem_base + seg_out) = segs[0];
    ctx->rax = 0;
    SHIM_RETURN();
}

// shim_sceKernelGetModuleInfo lives in ps4_kernel_modules.c (it shares the module handles of
// sceKernelGetModuleList); GetModuleInfo2 is the same call.
void shim_sceKernelGetModuleInfo2(GuestContext *ctx) {
    shim_sceKernelGetModuleInfo(ctx);
}

void shim_sceKernelGetModuleInfoInternal(GuestContext *ctx) {
    int32_t handle = (int32_t)ctx->rdi;
    uint64_t info_addr = ctx->rsi;
    if (!info_addr || !ctx->mem_base) {
        ctx->rax = (uint64_t)(int64_t)0x8002000e; // ORBIS_KERNEL_ERROR_EFAULT
        SHIM_RETURN();
    }
    RecompModuleSnapshot snap;
    if (recomp_module_info_by_handle(handle, &snap) != 0) {
        ctx->rax = (uint64_t)(int64_t)0x80020003; // ORBIS_KERNEL_ERROR_ESRCH
        SHIM_RETURN();
    }
    OrbisKernelModuleInfoEx *info = (OrbisKernelModuleInfoEx *)(ctx->mem_base + info_addr);
    memset(info, 0, sizeof(*info));
    info->st_size = sizeof(OrbisKernelModuleInfoEx);
    snprintf(info->name, sizeof(info->name), "%s", snap.name);
    info->id = handle;
    info->eh_frame_hdr_addr = snap.eh_frame_hdr_addr;
    info->eh_frame_hdr_size = (uint32_t)snap.eh_frame_hdr_size;
    info->eh_frame_addr = snap.eh_frame_addr;
    info->eh_frame_size = (uint32_t)snap.eh_frame_size;
    info->segment_count = snapshot_segments_out(&snap, info->segments);
    ctx->rax = 0;
    SHIM_RETURN();
}

int32_t sceKernelGetModuleInfoForUnwind(uint64_t addr, int32_t flags, OrbisModuleInfoForUnwind *info) {
    if (flags >= 3) {
        if (info) {
            memset(info, 0, sizeof(*info));
        }
        return (int32_t)0x80020016; // ORBIS_KERNEL_ERROR_EINVAL
    }
    if (!info) {
        return (int32_t)0x8002000e; // ORBIS_KERNEL_ERROR_EFAULT
    }

    const RecompModuleUnwindInfo *mod = recomp_module_find_by_addr(addr);
    if (!mod) {
        return (int32_t)0x80020003; // ORBIS_KERNEL_ERROR_ESRCH
    }

    memset(info, 0, sizeof(*info));
    info->st_size = sizeof(OrbisModuleInfoForUnwind);
    if (mod->name) {
        snprintf(info->name, sizeof(info->name), "%s", mod->name);
    }
    info->eh_frame_hdr_addr = mod->eh_frame_hdr_addr;
    info->eh_frame_addr = mod->eh_frame_addr;
    info->eh_frame_size = mod->eh_frame_size;
    info->seg0_addr = mod->seg0_addr ? mod->seg0_addr : mod->start_addr;
    info->seg0_size = mod->seg0_size ? mod->seg0_size : (mod->end_addr - mod->start_addr);
    fprintf(stderr, "[ps4-unwind] GetModuleInfoForUnwind: addr=0x%llx -> mod=%s, hdr=0x%llx, frame=0x%llx (size=0x%llx)\n",
            (unsigned long long)addr, mod->name ? mod->name : "(null)",
            (unsigned long long)info->eh_frame_hdr_addr,
            (unsigned long long)info->eh_frame_addr,
            (unsigned long long)info->eh_frame_size);
    return 0; // ORBIS_OK
}

void shim_sceKernelGetModuleInfoForUnwind(GuestContext *ctx) {
    OrbisModuleInfoForUnwind *info =
        ctx->rdx && ctx->mem_base ? (OrbisModuleInfoForUnwind *)(ctx->mem_base + ctx->rdx) : NULL;
    ctx->rax = (uint64_t)(int64_t)sceKernelGetModuleInfoForUnwind(ctx->rdi, (int32_t)ctx->rsi, info);
    SHIM_RETURN();
}

void shim_sceKernelGetModuleInfoFromAddr(GuestContext *ctx) {
    uint64_t addr = ctx->rdi;
    int32_t flags = (int32_t)ctx->rsi;
    uint64_t info_addr = ctx->rdx;

    if (flags >= 3) {
        if (info_addr && ctx->mem_base) {
            memset(ctx->mem_base + info_addr, 0, sizeof(OrbisKernelModuleInfoEx));
        }
        ctx->rax = (uint64_t)(int64_t)0x80020016; // ORBIS_KERNEL_ERROR_EINVAL
        SHIM_RETURN();
    }
    if (!info_addr || !ctx->mem_base) {
        ctx->rax = (uint64_t)(int64_t)0x8002000e; // ORBIS_KERNEL_ERROR_EFAULT
        SHIM_RETURN();
    }

    ctx->rax = (uint64_t)(int64_t)fill_module_info_ex(ctx, addr, info_addr);
    SHIM_RETURN();
}

void shim_getargv(GuestContext *ctx) {
    if (ctx && ctx->args_addr && ctx->mem_base) {
        ctx->rax = ctx->args_addr + 8ULL;
    } else {
        ctx->rax = 0;
    }
    SHIM_RETURN();
}

// int getargc(void): the argc that getargv's array holds, stored as an int32 just before it.
void shim_getargc(GuestContext *ctx) {
    if (ctx && ctx->args_addr && ctx->mem_base) {
        ctx->rax = (uint64_t)(int64_t)*(int32_t *)(ctx->mem_base + ctx->args_addr);
    } else {
        ctx->rax = 0;
    }
    SHIM_RETURN();
}

void shim___progname(GuestContext *ctx) {
    if (ctx && ctx->args_addr && ctx->mem_base) {
        uint64_t argv0 = *(uint64_t *)(ctx->mem_base + ctx->args_addr + 8ULL);
        if (argv0) {
            ctx->rax = argv0;
            SHIM_RETURN();
        }
    }
    ctx->rax = 0;
    SHIM_RETURN();
}

static uint64_t g_guest_heap_trace_info_buf = 0;

void shim_sceLibcHeapGetTraceInfo(GuestContext *ctx) {
    uint64_t info_guest = ctx->rdi;
    if (!info_guest || !ctx->mem_base) {
        ctx->rax = 0;
        SHIM_RETURN();
    }
    if (!g_guest_heap_trace_info_buf) {
        g_guest_heap_trace_info_buf = recomp_vm_alloc_named(ctx, 4096, 3, 0, "heap_trace_info");
    }
    // HeapInfoInfo structure:
    // +0x00: u64 size
    // +0x08: u32 flag
    // +0x0c: u32 getSegmentInfo = 0
    // +0x10: u64 mspace_atomic_id_mask
    // +0x18: u64 mstate_table
    *(uint32_t *)(ctx->mem_base + info_guest + 0x0c) = 0;
    *(uint64_t *)(ctx->mem_base + info_guest + 0x10) = g_guest_heap_trace_info_buf;
    *(uint64_t *)(ctx->mem_base + info_guest + 0x18) = g_guest_heap_trace_info_buf + 0x10;
    ctx->rax = 0;
    SHIM_RETURN();
}

void shim_Need_sceLibcInternal(GuestContext *ctx) {
    (void)ctx;
    if (ctx) ctx->rax = 0;
    SHIM_RETURN();
}


// int sceKernelSetFsstParam(uint32_t a, uint32_t b)
//
// Class N (documented no-op returning 0). The function has no public documentation and no
// shadPS4 implementation (only an aerolib name stub); its name and the values Uncharted 4
// passes at boot (0x100, 0x40, call at 0x265f2f) point to a file-system tuning knob of the
// console's own file system. The host serves guest files from the host file system through
// the VFS layer, which has nothing to tune. The only use of the result is a test against zero
// right after the call (TEST EAX, EAX / JNE at 0x265f34 to the error path), so returning 0
// is the entire observable behaviour the caller depends on.
void shim_sceKernelSetFsstParam(GuestContext *ctx) {
    ctx->rax = 0;
    SHIM_RETURN();
}

static int32_t restore_ucontext(GuestContext *ctx, uint64_t ucp_addr) {
    if (!ctx || !ctx->mem_base || !ucp_addr || ucp_addr + 0x100ULL > ctx->mem_size) {
        return -1;
    }
    const uint8_t *ucp = ctx->mem_base + ucp_addr;
    ctx->rdi = *(const uint64_t *)(ucp + 0x48ULL);
    ctx->rsi = *(const uint64_t *)(ucp + 0x50ULL);
    ctx->rdx = *(const uint64_t *)(ucp + 0x58ULL);
    ctx->rcx = *(const uint64_t *)(ucp + 0x60ULL);
    ctx->r8  = *(const uint64_t *)(ucp + 0x68ULL);
    ctx->r9  = *(const uint64_t *)(ucp + 0x70ULL);
    ctx->rax = *(const uint64_t *)(ucp + 0x78ULL);
    ctx->rbx = *(const uint64_t *)(ucp + 0x80ULL);
    ctx->rbp = *(const uint64_t *)(ucp + 0x88ULL);
    ctx->r10 = *(const uint64_t *)(ucp + 0x90ULL);
    ctx->r11 = *(const uint64_t *)(ucp + 0x98ULL);
    ctx->r12 = *(const uint64_t *)(ucp + 0xa0ULL);
    ctx->r13 = *(const uint64_t *)(ucp + 0xa8ULL);
    ctx->r14 = *(const uint64_t *)(ucp + 0xb0ULL);
    ctx->r15 = *(const uint64_t *)(ucp + 0xb8ULL);
    ctx->rip = *(const uint64_t *)(ucp + 0xe0ULL);
    ctx->rsp = *(const uint64_t *)(ucp + 0xf8ULL);
    return 0;
}

void shim_sigreturn(GuestContext *ctx) {
    uint64_t ucp_guest = ctx->rdi;
    restore_ucontext(ctx, ucp_guest);
    SHIM_RETURN();
}

void shim___Ux86_64_setcontext(GuestContext *ctx) {
    uint64_t ucp_guest = ctx->rdi;
    int rc = restore_ucontext(ctx, ucp_guest);
    ctx->rax = (uint64_t)(int64_t)rc;
    SHIM_RETURN();
}