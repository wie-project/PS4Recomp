// SPDX-License-Identifier: GPL-2.0-or-later

// Event queues against shadPS4's kernel/equeue.cpp: queue and argument errors, user events with
// and without EV_CLEAR, periodic timers, high-resolution timers, read/write/file events on
// descriptors, the events VideoOut and GnmDriver register and trigger, kqueue/kevent, and a
// deleted queue waking its waiters.
#include "ps4_equeue.h"
#include <fcntl.h>
#include <pthread.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <sys/mman.h>
#include <sys/socket.h>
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

#define E(x) ((int)(x))
#define UD(v) ((void *)(uintptr_t)(v))

// ---- What ps4_equeue.c uses from libSceNet and the VFS: one socket of a socketpair stands for
// a libSceNet socket; there are no archive descriptors.
static int g_net_fd = -1;
bool ps4_net_kernel_owns(int32_t fd) { return fd == g_net_fd; }
bool ps4_vfs_is_virtual_fd(int fd) { return (void)fd, false; }
int ps4_vfs_fstat(int fd, struct stat *st) { return fstat(fd, st); }
off_t ps4_vfs_lseek(int fd, off_t off, int whence) { return lseek(fd, off, whence); }

static double now_s(void) {
    struct timespec ts;
    clock_gettime(CLOCK_MONOTONIC, &ts);
    return ts.tv_sec + ts.tv_nsec / 1e9;
}

static OrbisKernelEqueue new_queue(void) {
    OrbisKernelEqueue eq = -1;
    CHECK(sceKernelCreateEqueue(&eq, "test") == 0 && eq >= 0);
    return eq;
}

// Polls (timeout 0): the number of events, or -1 for ETIMEDOUT.
static int poll_q(OrbisKernelEqueue eq, OrbisKernelEvent *ev, int num) {
    int out = -7;
    const uint32_t zero = 0;
    const int rc = sceKernelWaitEqueue(eq, ev, num, &out, &zero);
    if (rc == E(ORBIS_KERNEL_ERROR_ETIMEDOUT)) {
        CHECK(out == 0);
        return -1;
    }
    CHECK(rc == 0 && out > 0);
    return out;
}

static int wait_q(OrbisKernelEqueue eq, OrbisKernelEvent *ev, int num, uint32_t usec) {
    int out = -7;
    const int rc = sceKernelWaitEqueue(eq, ev, num, &out, &usec);
    if (rc == E(ORBIS_KERNEL_ERROR_ETIMEDOUT)) return -1;
    CHECK(rc == 0);
    return out;
}

static void test_errors(void) {
    OrbisKernelEqueue eq;
    CHECK(sceKernelCreateEqueue(NULL, "x") == E(ORBIS_KERNEL_ERROR_EINVAL));
    CHECK(sceKernelCreateEqueue(&eq, NULL) == E(ORBIS_KERNEL_ERROR_EINVAL));
    CHECK(sceKernelCreateEqueue(&eq, "123456789012345678901234567890123") == E(ORBIS_KERNEL_ERROR_ENAMETOOLONG));
    CHECK(sceKernelCreateEqueue(&eq, "12345678901234567890123456789012") == 0);
    // The handle is a descriptor of its own.
    CHECK(fcntl(eq, F_GETFD) != -1);
    CHECK(sceKernelDeleteEqueue(eq) == 0);
    CHECK(sceKernelDeleteEqueue(eq) == E(ORBIS_KERNEL_ERROR_EBADF));

    eq = new_queue();
    OrbisKernelEvent ev[2];
    int out = -7;
    CHECK(sceKernelWaitEqueue(eq + 1000, ev, 1, &out, NULL) == E(ORBIS_KERNEL_ERROR_EBADF));
    CHECK(sceKernelWaitEqueue(eq, NULL, 1, &out, NULL) == E(ORBIS_KERNEL_ERROR_EFAULT));
    CHECK(sceKernelWaitEqueue(eq, ev, 0, &out, NULL) == E(ORBIS_KERNEL_ERROR_EINVAL) && out == 0);
    CHECK(sceKernelAddUserEvent(eq + 1000, 1) == E(ORBIS_KERNEL_ERROR_EBADF));
    CHECK(sceKernelTriggerUserEvent(eq, 1, NULL) == E(ORBIS_KERNEL_ERROR_ENOENT));
    CHECK(sceKernelDeleteUserEvent(eq, 1) == E(ORBIS_KERNEL_ERROR_ENOENT));
    CHECK(sceKernelAddReadEvent(eq, -1, 0, NULL) == E(ORBIS_KERNEL_ERROR_EBADF));
    CHECK(sceKernelAddWriteEvent(eq + 1000, 0, 0, NULL) == E(ORBIS_KERNEL_ERROR_EBADF));
    CHECK(sceKernelAddFileEvent(eq, 0, 0x10, NULL) == E(ORBIS_KERNEL_ERROR_EINVAL));
    CHECK(sceKernelDeleteFileEvent(eq, 0) == E(ORBIS_KERNEL_ERROR_ENOENT));
    CHECK(sceKernelAddTimerEvent(eq + 1000, 1, 1000, NULL) == E(ORBIS_KERNEL_ERROR_EBADF));
    CHECK(sceKernelDeleteTimerEvent(eq, 1) == E(ORBIS_KERNEL_ERROR_ENOENT));
    CHECK(sceKernelAddHRTimerEvent(eq, 1, NULL, NULL) == E(ORBIS_KERNEL_ERROR_EFAULT));
    const SceKernelTimespec bad = {0, 1000000000};
    CHECK(sceKernelAddHRTimerEvent(eq, 1, &bad, NULL) == E(ORBIS_KERNEL_ERROR_EINVAL));
    CHECK(sceKernelDeleteEqueue(eq) == 0);
    puts("PASS errors");
}

static void *trigger_later(void *arg) {
    usleep(20000);
    CHECK(sceKernelTriggerUserEvent((OrbisKernelEqueue)(intptr_t)arg, 7, UD(0x777)) == 0);
    return NULL;
}

static void test_user(void) {
    const OrbisKernelEqueue eq = new_queue();
    OrbisKernelEvent ev[4];
    // Without EV_CLEAR a triggered user event stays triggered until it is deleted.
    CHECK(sceKernelAddUserEvent(eq, 5) == 0);
    CHECK(poll_q(eq, ev, 4) == -1);
    CHECK(sceKernelTriggerUserEvent(eq, 5, UD(0xabc)) == 0);
    CHECK(poll_q(eq, ev, 4) == 1 && ev[0].ident == 5 && ev[0].filter == ORBIS_KERNEL_EVFILT_USER &&
          ev[0].udata == UD(0xabc) && ev[0].flags == 0 && ev[0].data == 0);
    CHECK(poll_q(eq, ev, 4) == 1);
    CHECK(sceKernelDeleteUserEvent(eq, 5) == 0);
    CHECK(poll_q(eq, ev, 4) == -1);
    // The edge variant (EV_CLEAR) is returned once per trigger.
    CHECK(sceKernelAddUserEventEdge(eq, 6) == 0);
    CHECK(sceKernelTriggerUserEvent(eq, 6, UD(1)) == 0);
    CHECK(poll_q(eq, ev, 4) == 1 && ev[0].ident == 6 && ev[0].flags == ORBIS_KERNEL_EV_CLEAR);
    CHECK(poll_q(eq, ev, 4) == -1);
    // A trigger from another thread wakes a waiter; a negative id is sign-extended.
    CHECK(sceKernelAddUserEventEdge(eq, 7) == 0);
    pthread_t th;
    pthread_create(&th, NULL, trigger_later, (void *)(intptr_t)eq);
    const double t0 = now_s();
    CHECK(wait_q(eq, ev, 4, 2000000) == 1 && ev[0].ident == 7 && ev[0].udata == UD(0x777));
    CHECK(now_s() - t0 < 1.0);
    pthread_join(th, NULL);
    CHECK(sceKernelAddUserEvent(eq, -1) == 0 && sceKernelTriggerUserEvent(eq, -1, NULL) == 0);
    CHECK(poll_q(eq, ev, 4) == 1 && ev[0].ident == UINT64_MAX);
    CHECK(sceKernelDeleteEqueue(eq) == 0);
    puts("PASS user");
}

static void test_timer(void) {
    const OrbisKernelEqueue eq = new_queue();
    OrbisKernelEvent ev[4];
    // A 10 ms periodic timer: data counts its expirations, EV_CLEAR resets them.
    // A late wakeup counts every period that passed, so the bounds come from the measured time.
    const double t0 = now_s();
    CHECK(sceKernelAddTimerEvent(eq, 42, 10000, UD(0xdeadbeef)) == 0);
    const double t1 = now_s();
    CHECK(wait_q(eq, ev, 4, 200000) == 1);
    double t2 = now_s();
    CHECK(t2 - t0 >= 0.0099);
    int64_t total = ev[0].data;
    CHECK(ev[0].ident == 42 && ev[0].filter == ORBIS_KERNEL_EVFILT_TIMER && total >= 1 &&
          total <= (int64_t)((t2 - t0) / 0.010) && ev[0].udata == UD(0xdeadbeef) && (ev[0].flags & ORBIS_KERNEL_EV_CLEAR));
    usleep(55000);
    const double t3 = now_s();
    CHECK(poll_q(eq, ev, 4) == 1);
    t2 = now_s();
    total += ev[0].data;
    CHECK(total >= (int64_t)((t3 - t1) / 0.010) && total <= (int64_t)((t2 - t0) / 0.010));
    CHECK(sceKernelDeleteTimerEvent(eq, 42) == 0);
    CHECK(sceKernelDeleteTimerEvent(eq, 42) == E(ORBIS_KERNEL_ERROR_ENOENT));
    CHECK(wait_q(eq, ev, 4, 30000) == -1);
    // The period is whole milliseconds (usec / 1000): below one it expires at every look.
    CHECK(sceKernelAddTimerEvent(eq, 43, 500, NULL) == 0);
    CHECK(poll_q(eq, ev, 4) == 1 && ev[0].data >= 1);
    CHECK(sceKernelDeleteEqueue(eq) == 0);
    puts("PASS timer");
}

static void test_hrtimer(void) {
    const OrbisKernelEqueue eq = new_queue();
    OrbisKernelEvent ev[4];
    // One-shot: returned once, then gone.
    const SceKernelTimespec ts = {0, 10000000};
    CHECK(sceKernelAddHRTimerEvent(eq, 99, &ts, UD(0xcafebabe)) == 0);
    double t0 = now_s();
    CHECK(wait_q(eq, ev, 4, 200000) == 1);
    CHECK(now_s() - t0 >= 0.0099);
    CHECK(ev[0].ident == 99 && ev[0].filter == ORBIS_KERNEL_EVFILT_HRTIMER && ev[0].data == 1 &&
          ev[0].udata == UD(0xcafebabe) && (ev[0].flags & ORBIS_KERNEL_EV_ONESHOT));
    CHECK(sceKernelDeleteHRTimerEvent(eq, 99) == E(ORBIS_KERNEL_ERROR_ENOENT));
    // Below the spin threshold the wait is precise.
    const SceKernelTimespec small = {0, 300000};
    CHECK(sceKernelAddHRTimerEvent(eq, 100, &small, NULL) == 0);
    t0 = now_s();
    CHECK(wait_q(eq, ev, 4, 200000) == 1 && ev[0].ident == 100);
    const double dt = now_s() - t0;
    // Not early, and far from the 200 ms wait timeout; the bound leaves room for the
    // scheduler on a loaded host.
    CHECK(dt >= 0.000295 && dt < 0.05);
    // Deleted before it expires: nothing comes.
    CHECK(sceKernelAddHRTimerEvent(eq, 101, &ts, NULL) == 0);
    CHECK(sceKernelDeleteHRTimerEvent(eq, 101) == 0);
    CHECK(wait_q(eq, ev, 4, 30000) == -1);
    CHECK(sceKernelDeleteEqueue(eq) == 0);
    puts("PASS hrtimer");
}

static void test_io(void) {
    OrbisKernelEqueue eq = new_queue();
    OrbisKernelEvent ev[4];
    char path[] = "/tmp/ps4_equeue_XXXXXX";
    const int fd = mkstemp(path);
    CHECK(fd >= 0);
    unlink(path);
    char buf[100] = {0};
    CHECK(write(fd, buf, sizeof buf) == (ssize_t)sizeof buf);
    CHECK(lseek(fd, 30, SEEK_SET) == 30);
    // Read: the bytes left to read, EV_EOF at the end; the event stays (no EV_CLEAR).
    CHECK(sceKernelAddReadEvent(eq, fd, 0, UD(0x11)) == 0);
    CHECK(poll_q(eq, ev, 4) == 1 && ev[0].ident == (uint64_t)fd && ev[0].filter == ORBIS_KERNEL_EVFILT_READ &&
          ev[0].data == 70 && ev[0].udata == UD(0x11) && ev[0].flags == 0);
    CHECK(lseek(fd, 0, SEEK_END) == 100);
    CHECK(poll_q(eq, ev, 4) == 1 && ev[0].data == 0 && ev[0].flags == ORBIS_KERNEL_EV_EOF);
    CHECK(sceKernelDeleteReadEvent(eq, fd) == 0 && sceKernelDeleteReadEvent(eq, fd) == E(ORBIS_KERNEL_ERROR_ENOENT));
    // Write: a regular file is always writable. File (vnode): its fflags come back.
    CHECK(sceKernelAddWriteEvent(eq, fd, 16, NULL) == 0);
    CHECK(poll_q(eq, ev, 4) == 1 && ev[0].filter == ORBIS_KERNEL_EVFILT_WRITE && ev[0].data == 0);
    CHECK(sceKernelDeleteWriteEvent(eq, fd) == 0);
    CHECK(sceKernelAddFileEvent(eq, fd, 0x2, UD(0x22)) == 0);
    CHECK(poll_q(eq, ev, 4) == 1 && ev[0].filter == ORBIS_KERNEL_EVFILT_VNODE && ev[0].fflags == 0x2);
    CHECK(sceKernelDeleteFileEvent(eq, fd) == 0);
    // A closed descriptor: an EV_ERROR event with EBADF in data.
    close(fd);
    CHECK(sceKernelAddReadEvent(eq, fd, 0, NULL) == 0);
    CHECK(poll_q(eq, ev, 4) == 1 && (ev[0].flags & ORBIS_KERNEL_EV_ERROR) &&
          (uint64_t)ev[0].data == ORBIS_KERNEL_ERROR_EBADF);
    CHECK(sceKernelDeleteEqueue(eq) == 0);

    // A socket: readable once bytes arrive; a wait re-checks it while it sleeps.
    eq = new_queue();
    int sv[2];
    CHECK(socketpair(AF_UNIX, SOCK_STREAM, 0, sv) == 0);
    g_net_fd = sv[0];
    CHECK(sceKernelAddReadEvent(eq, sv[0], 0, NULL) == 0);
    CHECK(poll_q(eq, ev, 4) == -1);
    const double t0 = now_s();
    CHECK(wait_q(eq, ev, 4, 30000) == -1);
    CHECK(now_s() - t0 >= 0.029);
    CHECK(write(sv[1], "hello", 5) == 5);
    CHECK(wait_q(eq, ev, 4, 200000) == 1 && ev[0].data == 5 && ev[0].flags == 0);
    CHECK(sceKernelAddWriteEvent(eq, sv[0], 0, NULL) == 0);
    CHECK(poll_q(eq, ev, 4) == 2);
    close(sv[1]);
    char rb[5];
    CHECK(read(sv[0], rb, 5) == 5);
    CHECK(sceKernelDeleteWriteEvent(eq, sv[0]) == 0);
    CHECK(poll_q(eq, ev, 4) == 1 && ev[0].data == 0 && ev[0].flags == ORBIS_KERNEL_EV_EOF);
    close(sv[0]);
    CHECK(sceKernelDeleteEqueue(eq) == 0);
    puts("PASS io");
}

static void test_library(void) {
    const OrbisKernelEqueue eq = new_queue();
    OrbisKernelEvent ev[4];
    // A VideoOut flip event: registered, then triggered with the event data; EV_CLEAR.
    CHECK(ps4_equeue_add_event(eq + 1000, 6, ORBIS_KERNEL_EVFILT_VIDEO_OUT, ORBIS_KERNEL_EV_ADD, 0, 0, 0x77) ==
          E(ORBIS_KERNEL_ERROR_EBADF));
    CHECK(ps4_equeue_add_event(eq, 6, ORBIS_KERNEL_EVFILT_VIDEO_OUT, ORBIS_KERNEL_EV_ADD, 0, 0, 0x77) == 0);
    CHECK(poll_q(eq, ev, 4) == -1);
    CHECK(!ps4_equeue_trigger_event(eq, 7, ORBIS_KERNEL_EVFILT_VIDEO_OUT, 1));
    CHECK(ps4_equeue_trigger_event(eq, 6, ORBIS_KERNEL_EVFILT_VIDEO_OUT, 0x1234));
    CHECK(poll_q(eq, ev, 4) == 1 && ev[0].ident == 6 && ev[0].data == 0x1234 && ev[0].udata == UD(0x77) &&
          ev[0].flags == ORBIS_KERNEL_EV_CLEAR);
    CHECK(poll_q(eq, ev, 4) == -1);
    // Adding it again updates its udata.
    CHECK(ps4_equeue_add_event(eq, 6, ORBIS_KERNEL_EVFILT_VIDEO_OUT, ORBIS_KERNEL_EV_ADD, 0, 0, 0x88) == 0);
    CHECK(ps4_equeue_trigger_event(eq, 6, ORBIS_KERNEL_EVFILT_VIDEO_OUT, 1));
    CHECK(poll_q(eq, ev, 4) == 1 && ev[0].udata == UD(0x88));
    CHECK(ps4_equeue_remove_event(eq, 6, ORBIS_KERNEL_EVFILT_VIDEO_OUT));
    CHECK(!ps4_equeue_remove_event(eq, 6, ORBIS_KERNEL_EVFILT_VIDEO_OUT));
    // A GnmDriver event: its data is the event type the interrupt passes.
    CHECK(ps4_equeue_add_event(eq, 0x40, ORBIS_KERNEL_EVFILT_GRAPHICS_CORE, ORBIS_KERNEL_EV_ADD, 0, 0x40, 9) == 0);
    CHECK(ps4_equeue_trigger_event(eq, 0x40, ORBIS_KERNEL_EVFILT_GRAPHICS_CORE, 0x40));
    CHECK(poll_q(eq, ev, 4) == 1 && ev[0].data == 0x40 && ev[0].filter == ORBIS_KERNEL_EVFILT_GRAPHICS_CORE);
    CHECK(ps4_equeue_exists(eq) && !ps4_equeue_exists(eq + 1000));
    CHECK(sceKernelDeleteEqueue(eq) == 0);
    CHECK(!ps4_equeue_exists(eq));
    puts("PASS library");
}

// ---- kqueue / kevent through their shims, on a small guest memory.

static GuestContext *g_ctx;

static uint64_t call(void (*shim)(GuestContext *), uint64_t a, uint64_t b, uint64_t c, uint64_t d, uint64_t e,
                     uint64_t f) {
    GuestContext *x = g_ctx;
    x->rdi = a, x->rsi = b, x->rdx = c, x->rcx = d, x->r8 = e, x->r9 = f;
    x->rsp = 0x8000 - 8;
    shim(x);
    CHECK(x->rsp == 0x8000);
    return x->rax;
}

static int guest_errno(void) { return *(int *)(g_ctx->mem_base + g_ctx->fs_base + RECOMP_TCB_ERRNO_SLOT); }

static void test_kevent(void) {
    g_ctx = calloc(1, sizeof *g_ctx);
    g_ctx->mem_size = 1 << 20;
    g_ctx->mem_base = mmap(NULL, g_ctx->mem_size, PROT_READ | PROT_WRITE, MAP_PRIVATE | MAP_ANON, -1, 0);
    g_ctx->fs_base = 0x1000;
    uint8_t *m = g_ctx->mem_base;
    OrbisKernelEvent *changes = (OrbisKernelEvent *)(m + 0x10000);
    OrbisKernelEvent *events = (OrbisKernelEvent *)(m + 0x11000);
    SceKernelTimespec *timeout = (SceKernelTimespec *)(m + 0x12000);

    const int kq = (int)call(shim_kqueue, 0, 0, 0, 0, 0, 0);
    CHECK(kq >= 0 && ps4_equeue_exists(kq));
    // Add a user event and trigger it (NOTE_TRIGGER) in one call; then poll for it.
    changes[0] = (OrbisKernelEvent){.ident = 1, .filter = ORBIS_KERNEL_EVFILT_USER, .flags = ORBIS_KERNEL_EV_ADD,
                                    .fflags = 0x1000000, .udata = UD(0x55)};
    *timeout = (SceKernelTimespec){0, 0};
    CHECK(call(shim_kevent, kq, 0x10000, 1, 0x11000, 4, 0x12000) == 1);
    CHECK(events[0].ident == 1 && events[0].udata == UD(0x55));
    // EV_DELETE of an unknown event: -1, ENOENT. An unknown queue: EBADF.
    changes[0] = (OrbisKernelEvent){.ident = 9, .filter = ORBIS_KERNEL_EVFILT_USER, .flags = ORBIS_KERNEL_EV_DELETE};
    CHECK((int64_t)call(shim_kevent, kq, 0x10000, 1, 0x11000, 4, 0x12000) == -1 && guest_errno() == 2);
    CHECK((int64_t)call(shim_kevent, kq + 1000, 0, 0, 0x11000, 4, 0x12000) == -1 && guest_errno() == 9);
    // An unsupported filter (signal) is skipped.
    changes[0] = (OrbisKernelEvent){.ident = 30, .filter = -6, .flags = ORBIS_KERNEL_EV_ADD};
    CHECK(call(shim_kevent, kq, 0x10000, 1, 0, 0, 0) == 0);
    // A 5 ms timer added through kevent, waited for with a 1 s timeout.
    changes[0] = (OrbisKernelEvent){.ident = 3, .filter = ORBIS_KERNEL_EVFILT_TIMER, .flags = ORBIS_KERNEL_EV_ADD,
                                    .data = 5};
    CHECK(call(shim_kevent, kq, 0x10000, 1, 0, 0, 0) == 0);
    changes[0] = (OrbisKernelEvent){.ident = 1, .filter = ORBIS_KERNEL_EVFILT_USER, .flags = ORBIS_KERNEL_EV_DELETE};
    CHECK(call(shim_kevent, kq, 0x10000, 1, 0, 0, 0) == 0);
    *timeout = (SceKernelTimespec){1, 0};
    const double t0 = now_s();
    CHECK(call(shim_kevent, kq, 0, 0, 0x11000, 4, 0x12000) == 1);
    CHECK(events[0].ident == 3 && events[0].filter == ORBIS_KERNEL_EVFILT_TIMER && events[0].data >= 1);
    CHECK(now_s() - t0 >= 0.0045 && now_s() - t0 < 0.5);
    // sceKernelCreateEqueue writes a 64-bit handle.
    *(uint64_t *)(m + 0x13000) = ~0ull;
    strcpy((char *)m + 0x13100, "q");
    CHECK(call(shim_sceKernelCreateEqueue, 0x13000, 0x13100, 0, 0, 0, 0) == 0);
    CHECK(*(int64_t *)(m + 0x13000) >= 0);
    // The event accessors.
    events[0] = (OrbisKernelEvent){.ident = 4, .filter = -11, .fflags = 0x16, .data = -5, .udata = UD(0x66)};
    CHECK(call(shim_sceKernelGetEventId, 0x11000, 0, 0, 0, 0, 0) == 4);
    CHECK((int64_t)call(shim_sceKernelGetEventFilter, 0x11000, 0, 0, 0, 0, 0) == -11);
    CHECK(call(shim_sceKernelGetEventFflags, 0x11000, 0, 0, 0, 0, 0) == 0x16);
    CHECK((int64_t)call(shim_sceKernelGetEventData, 0x11000, 0, 0, 0, 0, 0) == -5);
    CHECK(call(shim_sceKernelGetEventUserData, 0x11000, 0, 0, 0, 0, 0) == 0x66);
    CHECK((uint32_t)call(shim_sceKernelGetEventError, 0x11000, 0, 0, 0, 0, 0) == 0x80020016u);
    events[0].fflags = 0;
    CHECK(call(shim_sceKernelGetEventError, 0x11000, 0, 0, 0, 0, 0) == 0);
    CHECK(sceKernelDeleteEqueue(kq) == 0 && sceKernelDeleteEqueue((int32_t)*(int64_t *)(m + 0x13000)) == 0);
    puts("PASS kevent");
}

static OrbisKernelEqueue g_del_eq;
static int g_del_rc;

static void *wait_forever(void *arg) {
    (void)arg;
    OrbisKernelEvent ev;
    int out;
    g_del_rc = sceKernelWaitEqueue(g_del_eq, &ev, 1, &out, NULL);
    return NULL;
}

static void test_delete(void) {
    g_del_eq = new_queue();
    CHECK(sceKernelAddUserEvent(g_del_eq, 1) == 0);
    pthread_t th;
    pthread_create(&th, NULL, wait_forever, NULL);
    usleep(20000);
    CHECK(sceKernelDeleteEqueue(g_del_eq) == 0);
    pthread_join(th, NULL);
    CHECK(g_del_rc == E(ORBIS_KERNEL_ERROR_EBADF));
    puts("PASS delete");
}

int main(int argc, char **argv) {
    if (argc != 2) return 2;
    const char *c = argv[1];
    if (!strcmp(c, "errors")) test_errors();
    else if (!strcmp(c, "user")) test_user();
    else if (!strcmp(c, "timer")) test_timer();
    else if (!strcmp(c, "hrtimer")) test_hrtimer();
    else if (!strcmp(c, "io")) test_io();
    else if (!strcmp(c, "library")) test_library();
    else if (!strcmp(c, "kevent")) test_kevent();
    else if (!strcmp(c, "delete")) test_delete();
    else return 2;
    return 0;
}
