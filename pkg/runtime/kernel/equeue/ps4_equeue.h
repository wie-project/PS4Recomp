// SPDX-License-Identifier: GPL-2.0-or-later

#ifndef PS4_EQUEUE_H
#define PS4_EQUEUE_H

#include "recomp_runtime.h"
#include <stdbool.h>
#include <stddef.h>
#include <stdint.h>

#ifdef __cplusplus
extern "C" {
#endif

// Event queues (ps4_equeue.c, after shadPS4 kernel/equeue.cpp).

// Filters (shadPS4 OrbisKernelEvent::Filter).
#define ORBIS_KERNEL_EVFILT_READ (-1)
#define ORBIS_KERNEL_EVFILT_WRITE (-2)
#define ORBIS_KERNEL_EVFILT_VNODE (-4)
#define ORBIS_KERNEL_EVFILT_TIMER (-7)
#define ORBIS_KERNEL_EVFILT_USER (-11)
#define ORBIS_KERNEL_EVFILT_VIDEO_OUT (-13)
#define ORBIS_KERNEL_EVFILT_GRAPHICS_CORE (-14)
#define ORBIS_KERNEL_EVFILT_HRTIMER (-15)

// Event flags (shadPS4 OrbisKernelEvent::Flags).
#define ORBIS_KERNEL_EV_ADD 0x0001u
#define ORBIS_KERNEL_EV_DELETE 0x0002u
#define ORBIS_KERNEL_EV_ONESHOT 0x0010u
#define ORBIS_KERNEL_EV_CLEAR 0x0020u
#define ORBIS_KERNEL_EV_ERROR 0x4000u
#define ORBIS_KERNEL_EV_EOF 0x8000u

#define ORBIS_KERNEL_ERROR_ENOENT 0x80020002
#define ORBIS_KERNEL_ERROR_EBADF 0x80020009
#define ORBIS_KERNEL_ERROR_ENOMEM 0x8002000c
#define ORBIS_KERNEL_ERROR_EFAULT 0x8002000e
#define ORBIS_KERNEL_ERROR_EINVAL 0x80020016
#define ORBIS_KERNEL_ERROR_ETIMEDOUT 0x8002003c
#define ORBIS_KERNEL_ERROR_ENAMETOOLONG 0x8002003f

// struct kevent as the guest sees it; udata is an opaque guest value.
typedef struct OrbisKernelEvent {
    uint64_t ident;
    int16_t filter;
    uint16_t flags;
    uint32_t fflags;
    int64_t data;
    void *udata;
} OrbisKernelEvent;

typedef struct SceKernelTimespec {
    int64_t tv_sec;
    int64_t tv_nsec;
} SceKernelTimespec;

// An event queue handle: a file descriptor of its own, as in shadPS4 (a host kqueue descriptor
// reserves it).
typedef int32_t OrbisKernelEqueue;

int sceKernelCreateEqueue(OrbisKernelEqueue *eq, const char *name);
int sceKernelDeleteEqueue(OrbisKernelEqueue eq);
int sceKernelWaitEqueue(OrbisKernelEqueue eq, OrbisKernelEvent *ev, int num, int *out, const uint32_t *timo);
int sceKernelAddUserEvent(OrbisKernelEqueue eq, int id);
int sceKernelAddUserEventEdge(OrbisKernelEqueue eq, int id);
int sceKernelTriggerUserEvent(OrbisKernelEqueue eq, int id, void *udata);
int sceKernelDeleteUserEvent(OrbisKernelEqueue eq, int id);
int sceKernelAddTimerEvent(OrbisKernelEqueue eq, int id, uint32_t usec, void *udata);
int sceKernelDeleteTimerEvent(OrbisKernelEqueue eq, int id);
int sceKernelAddHRTimerEvent(OrbisKernelEqueue eq, int id, const SceKernelTimespec *ts, void *udata);
int sceKernelDeleteHRTimerEvent(OrbisKernelEqueue eq, int id);
int sceKernelAddReadEvent(OrbisKernelEqueue eq, int fd, size_t size, void *udata);
int sceKernelDeleteReadEvent(OrbisKernelEqueue eq, int fd);
int sceKernelAddWriteEvent(OrbisKernelEqueue eq, int fd, size_t size, void *udata);
int sceKernelDeleteWriteEvent(OrbisKernelEqueue eq, int fd);
int sceKernelAddFileEvent(OrbisKernelEqueue eq, int fd, uint32_t fflags, void *udata);
int sceKernelDeleteFileEvent(OrbisKernelEqueue eq, int fd);

// For the libraries that own event filters (VideoOut, GnmDriver), as shadPS4's
// EqueueInternal::AddEvent / RemoveEvent / TriggerEvent:
// Whether eq names a live queue.
bool ps4_equeue_exists(OrbisKernelEqueue eq);
// Adds (or updates) the event (ident, filter) of eq: 0 or ORBIS_KERNEL_ERROR_EBADF.
int ps4_equeue_add_event(OrbisKernelEqueue eq, uint64_t ident, int16_t filter, uint16_t flags, uint32_t fflags,
                         int64_t data, uint64_t udata);
// Removes the event (ident, filter) of eq: whether it was there.
bool ps4_equeue_remove_event(OrbisKernelEqueue eq, uint64_t ident, int16_t filter);
// Triggers the event (ident, filter) of eq with data (its new event data; for a user event its
// new udata) and wakes the waiters: whether it was there.
bool ps4_equeue_trigger_event(OrbisKernelEqueue eq, uint64_t ident, int16_t filter, int64_t data);

void shim_kqueue(GuestContext *ctx);
void shim_kevent(GuestContext *ctx);
void shim_sceKernelCreateEqueue(GuestContext *ctx);
void shim_sceKernelDeleteEqueue(GuestContext *ctx);
void shim_sceKernelWaitEqueue(GuestContext *ctx);
void shim_sceKernelAddUserEvent(GuestContext *ctx);
void shim_sceKernelAddUserEventEdge(GuestContext *ctx);
void shim_sceKernelTriggerUserEvent(GuestContext *ctx);
void shim_sceKernelDeleteUserEvent(GuestContext *ctx);
void shim_sceKernelAddTimerEvent(GuestContext *ctx);
void shim_sceKernelDeleteTimerEvent(GuestContext *ctx);
void shim_sceKernelAddHRTimerEvent(GuestContext *ctx);
void shim_sceKernelDeleteHRTimerEvent(GuestContext *ctx);
void shim_sceKernelAddReadEvent(GuestContext *ctx);
void shim_sceKernelDeleteReadEvent(GuestContext *ctx);
void shim_sceKernelAddWriteEvent(GuestContext *ctx);
void shim_sceKernelDeleteWriteEvent(GuestContext *ctx);
void shim_sceKernelAddFileEvent(GuestContext *ctx);
void shim_sceKernelDeleteFileEvent(GuestContext *ctx);
void shim_sceKernelGetEventId(GuestContext *ctx);
void shim_sceKernelGetEventFilter(GuestContext *ctx);
void shim_sceKernelGetEventUserData(GuestContext *ctx);
void shim_sceKernelGetEventData(GuestContext *ctx);
void shim_sceKernelGetEventFflags(GuestContext *ctx);
void shim_sceKernelGetEventError(GuestContext *ctx);

#ifdef __cplusplus
}
#endif

#endif // PS4_EQUEUE_H
