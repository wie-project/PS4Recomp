// SPDX-License-Identifier: GPL-2.0-or-later

// File syscalls of kernel/syscalls/ps4_syscalls.c against shadPS4's kernel/file_system.cpp,
// on real host files.
//
//  futimes  posix_futimes and sceKernelFutimes return to the guest caller exactly once (the
//           guest stack pointer moves by the one return address; The Order: 1886 smashed its
//           stack when sceKernelFutimes popped two), set the given access and modification
//           times or the current time for NULL, reject a tv_usec outside [0, 1000000) with
//           EINVAL and a closed descriptor with EBADF: -1 and errno for the POSIX form, the
//           ORBIS kernel error code for the sce form.

#include "../host_guest_mem.h"
#include "ps4_syscalls.h"
#include "ps4_hitch.h"
#include "ps4_net.h"
#include "ps4_net_core.h"
#include "recomp_runtime.h"
#include <fcntl.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <sys/mman.h>
#include <sys/stat.h>
#include <time.h>
#include <unistd.h>

#define CHECK(c)                                                                  \
    do {                                                                          \
        if (!(c)) {                                                               \
            fprintf(stderr, "%s:%d: check failed: %s\n", __FILE__, __LINE__, #c); \
            exit(1);                                                              \
        }                                                                         \
    } while (0)

// ---- Stand-ins for the runtime pieces the file syscalls do not reach here.
uint64_t ps4_hitch_now_ns(void) { return 0; }
void ps4_hitch_add_ns(int kind, uint64_t ns) {}
void ps4_host_quit(int code) { exit(code); }
bool ps4_net_kernel_owns(int32_t fd) { return false; }
int32_t ps4_net_kernel_close(GuestContext *ctx, int32_t fd) { abort(); }
int64_t ps4_net_kernel_read(GuestContext *ctx, int32_t fd, void *buf, uint64_t nbytes) { abort(); }
int64_t ps4_net_kernel_write(GuestContext *ctx, int32_t fd, const void *buf, uint64_t nbytes) { abort(); }
int32_t ps4_net_kernel_fcntl(GuestContext *ctx, int32_t fd, int32_t cmd, int64_t arg) { abort(); }
Ps4NetObjectKind ps4_net_object_kind(int32_t id) { return PS4_NET_OBJ_NONE; }
uint64_t recomp_vm_alloc_named_aligned(GuestContext *ctx, size_t size, size_t alignment, int prot, int flags,
                                       const char *name) { abort(); }
uint64_t recomp_vm_alloc_fixed(GuestContext *ctx, uint64_t desired_addr, size_t size, int prot, int flags,
                               const char *name) { abort(); }
int recomp_vm_free(GuestContext *ctx, uint64_t addr, size_t size) { abort(); }
// PS4_GUEST_DISCARD (recomp_runtime.c) off, as by default: madvise keeps its own path
int recomp_guest_discard(GuestContext *ctx, uint64_t addr, uint64_t len, int site) { return 0; }
GuestVMExtent *recomp_vm_find(GuestContext *ctx, uint64_t addr) { abort(); }
void shim_clock_gettime(GuestContext *ctx) { abort(); }
void shim_gettimeofday(GuestContext *ctx) { abort(); }

static uint64_t g_stack[64];
static _Alignas(16) uint8_t g_tcb[0x200];

// Calls a shim as the guest does: the return address is on the guest stack.
static int64_t call(void (*shim)(GuestContext *), uint64_t a0, uint64_t a1) {
    GuestContext ctx;
    memset(&ctx, 0, sizeof(ctx));
    ctx.mem_base = GUEST_MEM;
    ctx.mem_size = ~0ull >> 1;
    ctx.fs_base = A(g_tcb);
    ctx.rsp = A(&g_stack[32]);
    ctx.rdi = a0;
    ctx.rsi = a1;
    const uint64_t rsp = ctx.rsp;
    shim(&ctx);
    CHECK(ctx.rsp == rsp + 8);
    return (int64_t)ctx.rax;
}

static int guest_errno(void) { return *(int *)(g_tcb + RECOMP_TCB_ERRNO_SLOT); }

static void futimes_case(void) {
    const char *dir = getenv("TMPDIR");
    char path[1024];
    snprintf(path, sizeof(path), "%s/ps4recomp-futimes-XXXXXX", dir && *dir ? dir : "/tmp");
    const int fd = mkstemp(path);
    CHECK(fd >= 0);
    struct stat st;

    // PS4 OrbisKernelTimeval: int64 tv_sec, int64 tv_usec (access, then modification)
    int64_t tv[4] = {1000000000, 250000, 1100000000, 500000};
    CHECK(call(shim_sceKernelFutimes, (uint64_t)fd, A(tv)) == 0);
    CHECK(fstat(fd, &st) == 0);
    CHECK(st.st_atimespec.tv_sec == 1000000000 && st.st_mtimespec.tv_sec == 1100000000);
    CHECK(st.st_mtimespec.tv_nsec == 500000000);

    tv[1] = 0;
    tv[2] = 1200000000;
    CHECK(call(shim_futimes, (uint64_t)fd, A(tv)) == 0);
    CHECK(fstat(fd, &st) == 0);
    CHECK(st.st_mtimespec.tv_sec == 1200000000);

    // NULL: the current time
    const time_t before = time(NULL);
    CHECK(call(shim_sceKernelFutimes, (uint64_t)fd, 0) == 0);
    CHECK(fstat(fd, &st) == 0);
    CHECK(st.st_mtimespec.tv_sec >= before - 1);
    CHECK(call(shim_futimes, (uint64_t)fd, 0) == 0);

    // tv_usec out of range
    tv[3] = 1000000;
    CHECK(call(shim_sceKernelFutimes, (uint64_t)fd, A(tv)) == (int64_t)(int32_t)0x80020016);
    CHECK(call(shim_futimes, (uint64_t)fd, A(tv)) == -1 && guest_errno() == 22);
    tv[3] = 0;
    tv[1] = -1;
    CHECK(call(shim_sceKernelFutimes, (uint64_t)fd, A(tv)) == (int64_t)(int32_t)0x80020016);

    // a closed descriptor
    CHECK(close(fd) == 0);
    CHECK(unlink(path) == 0);
    CHECK(call(shim_sceKernelFutimes, (uint64_t)fd, 0) == (int64_t)(int32_t)0x80020009);
    CHECK(call(shim_futimes, (uint64_t)fd, 0) == -1 && guest_errno() == 9);
}

static void munlock_case(void) {
    size_t page = (size_t)getpagesize();
    void *p = mmap(NULL, page, PROT_READ | PROT_WRITE, MAP_ANON | MAP_PRIVATE, -1, 0);
    CHECK(p != MAP_FAILED);
    CHECK(mlock(p, page) == 0);
    CHECK(call(shim_sceKernelMunlock, A(p), page) == 0);
    CHECK(call(shim_sceKernelMunlock, 0, page) == (int64_t)(int32_t)0x80020016);
    CHECK(call(shim_sceKernelMunlock, A(p), 0) == (int64_t)(int32_t)0x80020016);
    CHECK(call(shim_sceKernelMunlock, A(p), UINT64_MAX) == (int64_t)(int32_t)0x80020016);
    CHECK(munmap(p, page) == 0);
    CHECK(call(shim_sceKernelMunlock, A(p), page) != 0);
}

int main(int argc, char **argv) {
    if (argc != 2) return 2;
    if (!strcmp(argv[1], "futimes")) {
        futimes_case();
    } else if (!strcmp(argv[1], "munlock")) {
        munlock_case();
    } else {
        return 2;
    }
    printf("PASS %s\n", argv[1]);
    return 0;
}
