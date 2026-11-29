// SPDX-License-Identifier: GPL-2.0-or-later
//
// Event queues, after shadPS4 (src/core/libraries/kernel/equeue.cpp, EqueueInternal). A queue
// holds registered events, each identified by (ident, filter), that are triggered and then
// returned by a wait: EV_CLEAR resets an event once it is returned (added to every filter but
// user and I/O ones), EV_ONESHOT removes it. Read, write and file (vnode) events check their
// descriptor whenever the queue is looked at. Timers are checked by the waits themselves against
// their next expiry; a high-resolution timer shorter than shadPS4's spinlock threshold is waited
// for by spinning, as shadPS4 does for its small timers.
//
// Deliberate differences from shadPS4:
// - A queue's handle is a descriptor reserved with a host kqueue() (shadPS4 reserves one in its
//   file table); it is released by sceKernelDeleteEqueue.
// - Deleting a queue wakes its waiters, which fail with EBADF (shadPS4 frees it under them).
// - High-resolution timers below the threshold are ordinary events of the queue (shadPS4 keeps
//   them apart, and a wait then sees only them).
// - Null event pointers in the sceKernelGetEvent* calls give 0 (shadPS4 asserts), and
//   sceKernelAddHRTimerEvent fails with EFAULT for a null timespec and EINVAL for a bad one.

#include "ps4_equeue.h"
#include "ps4_handle_table.h"
#include "ps4_net.h"
#include "ps4_vfs.h"
#include <errno.h>
#include <poll.h>
#include <pthread.h>
#include <sched.h>
#include <stdatomic.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <sys/event.h>
#include <sys/ioctl.h>
#include <sys/stat.h>
#include <unistd.h>

#define HRTIMER_SPIN_NS 1200000ull // shadPS4 HrTimerSpinlockThresholdNs
#define IO_POLL_NS 10000000ull     // waits with I/O events re-check them this often
#define NOTE_TRIGGER_FLAG 0x1000000u
#define MAX_NAME 32u

typedef struct EqEvent {
    OrbisKernelEvent ev;
    bool triggered;
    bool spin;          // a high-resolution timer below HRTIMER_SPIN_NS
    uint64_t interval;  // timers: the period (ns)
    uint64_t next;      // timers: the next expiry (ps4_mono_ns), UINT64_MAX when none
} EqEvent;

typedef struct Equeue {
    int32_t id;
    _Atomic int refs;
    bool deleted;
    char name[MAX_NAME + 1];
    pthread_mutex_t mx;
    pthread_cond_t cv;
    EqEvent *events;
    size_t n, cap;
} Equeue;

static Equeue **g_queues;
static size_t g_nqueues, g_capqueues;
static pthread_mutex_t g_tab_mx = PTHREAD_MUTEX_INITIALIZER;

// ---- The queue table.

static Equeue *queue_get(OrbisKernelEqueue id) {
    Equeue *q = NULL;
    pthread_mutex_lock(&g_tab_mx);
    for (size_t i = 0; i < g_nqueues; i++) {
        if (g_queues[i]->id == id) {
            q = g_queues[i];
            atomic_fetch_add_explicit(&q->refs, 1, memory_order_relaxed);
            break;
        }
    }
    pthread_mutex_unlock(&g_tab_mx);
    return q;
}

static void queue_put(Equeue *q) {
    if (atomic_fetch_sub_explicit(&q->refs, 1, memory_order_acq_rel) != 1) return;
    pthread_mutex_destroy(&q->mx);
    pthread_cond_destroy(&q->cv);
    free(q->events);
    free(q);
}

// Creates a queue named name: its handle, or -errno.
static int queue_create(const char *name) {
    Equeue *q = calloc(1, sizeof *q);
    if (!q) return -ENOMEM;
    q->id = kqueue();
    if (q->id < 0) {
        const int e = errno;
        free(q);
        return -e;
    }
    atomic_store_explicit(&q->refs, 1, memory_order_relaxed);
    snprintf(q->name, sizeof q->name, "%s", name);
    pthread_mutex_init(&q->mx, NULL);
    pthread_cond_init(&q->cv, NULL);
    pthread_mutex_lock(&g_tab_mx);
    if (g_nqueues == g_capqueues) {
        const size_t cap = g_capqueues ? g_capqueues * 2 : 16;
        Equeue **n = realloc(g_queues, cap * sizeof *n);
        if (!n) {
            pthread_mutex_unlock(&g_tab_mx);
            close(q->id);
            queue_put(q);
            return -ENOMEM;
        }
        g_queues = n;
        g_capqueues = cap;
    }
    g_queues[g_nqueues++] = q;
    pthread_mutex_unlock(&g_tab_mx);
    return q->id;
}

bool ps4_equeue_exists(OrbisKernelEqueue eq) {
    Equeue *q = queue_get(eq);
    if (q) queue_put(q);
    return q != NULL;
}

int sceKernelCreateEqueue(OrbisKernelEqueue *eq, const char *name) {
    if (!eq || !name) return (int)ORBIS_KERNEL_ERROR_EINVAL;
    if (strlen(name) > MAX_NAME) return (int)ORBIS_KERNEL_ERROR_ENAMETOOLONG;
    const int id = queue_create(name);
    if (id < 0) return (int)(0x80020000u + (uint32_t)-id);
    *eq = id;
    return 0;
}

int sceKernelDeleteEqueue(OrbisKernelEqueue eq) {
    Equeue *q = NULL;
    pthread_mutex_lock(&g_tab_mx);
    for (size_t i = 0; i < g_nqueues; i++) {
        if (g_queues[i]->id == eq) {
            q = g_queues[i];
            g_queues[i] = g_queues[--g_nqueues];
            break;
        }
    }
    pthread_mutex_unlock(&g_tab_mx);
    if (!q) return (int)ORBIS_KERNEL_ERROR_EBADF;
    pthread_mutex_lock(&q->mx);
    q->deleted = true;
    pthread_cond_broadcast(&q->cv);
    pthread_mutex_unlock(&q->mx);
    close(q->id);
    queue_put(q);
    return 0;
}

// Wakes every waiter at process exit; the queues stay (threads may still use them).
void ps4_equeue_destroy(void) {
    pthread_mutex_lock(&g_tab_mx);
    for (size_t i = 0; i < g_nqueues; i++) {
        Equeue *q = g_queues[i];
        pthread_mutex_lock(&q->mx);
        q->deleted = true;
        pthread_cond_broadcast(&q->cv);
        pthread_mutex_unlock(&q->mx);
    }
    pthread_mutex_unlock(&g_tab_mx);
}

// ---- Events (shadPS4 EqueueEvent).

static void ev_clear(EqEvent *e) {
    e->triggered = false;
    e->ev.fflags = 0;
    e->ev.data = 0;
    e->ev.flags &= (uint16_t) ~(ORBIS_KERNEL_EV_ERROR | ORBIS_KERNEL_EV_EOF);
}

static void ev_trigger_io(EqEvent *e, int64_t data, uint32_t fflags, uint16_t flags_add) {
    e->triggered = true;
    e->ev.data = data;
    e->ev.fflags = fflags;
    e->ev.flags |= flags_add;
}

static bool is_io_filter(int16_t f) {
    return f == ORBIS_KERNEL_EVFILT_READ || f == ORBIS_KERNEL_EVFILT_WRITE || f == ORBIS_KERNEL_EVFILT_VNODE;
}

static bool is_timer_filter(int16_t f) { return f == ORBIS_KERNEL_EVFILT_TIMER || f == ORBIS_KERNEL_EVFILT_HRTIMER; }

static EqEvent *find_event(Equeue *q, uint64_t ident, int16_t filter) {
    for (size_t i = 0; i < q->n; i++)
        if (q->events[i].ev.ident == ident && q->events[i].ev.filter == filter) return &q->events[i];
    return NULL;
}

static void erase_event(Equeue *q, size_t i) {
    memmove(&q->events[i], &q->events[i + 1], (q->n - i - 1) * sizeof q->events[0]);
    q->n--;
}

enum { FD_BAD, FD_REGULAR, FD_SOCKET, FD_OTHER };

static int fd_kind(int fd) {
    if (ps4_net_kernel_owns(fd)) return FD_SOCKET;
    struct stat st;
    if (ps4_vfs_is_virtual_fd(fd)) return ps4_vfs_fstat(fd, &st) == 0 ? FD_REGULAR : FD_BAD;
    if (fstat(fd, &st) != 0) return FD_BAD;
    if (S_ISREG(st.st_mode)) return FD_REGULAR;
    if (S_ISSOCK(st.st_mode)) return FD_SOCKET;
    return FD_OTHER;
}

// The readiness of an I/O event's descriptor (shadPS4 EqueueInternal::CheckIoEvent).
static void check_io(EqEvent *e) {
    const int16_t filter = e->ev.filter;
    if (!is_io_filter(filter)) return;
    const int fd = (int)e->ev.ident;
    const int kind = fd_kind(fd);
    if (kind == FD_BAD) {
        ev_trigger_io(e, (int64_t)ORBIS_KERNEL_ERROR_EBADF, 0, ORBIS_KERNEL_EV_ERROR);
        return;
    }
    if (filter == ORBIS_KERNEL_EVFILT_READ) {
        if (kind == FD_REGULAR) {
            struct stat st;
            const bool virt = ps4_vfs_is_virtual_fd(fd);
            const int sr = virt ? ps4_vfs_fstat(fd, &st) : fstat(fd, &st);
            const off_t pos = virt ? ps4_vfs_lseek(fd, 0, SEEK_CUR) : lseek(fd, 0, SEEK_CUR);
            if (sr == 0 && pos >= 0) {
                if (pos < st.st_size)
                    ev_trigger_io(e, (int64_t)(st.st_size - pos), 0, 0);
                else
                    ev_trigger_io(e, 0, 0, ORBIS_KERNEL_EV_EOF);
                return;
            }
        } else if (kind == FD_SOCKET) {
            int readable = 0;
            const bool have = ioctl(fd, FIONREAD, &readable) == 0;
            if (have && readable > 0) {
                ev_trigger_io(e, readable, 0, 0);
                return;
            }
            struct pollfd p = {.fd = fd, .events = POLLIN};
            const int r = poll(&p, 1, 0);
            if (r > 0 && (p.revents & POLLNVAL)) {
                ev_trigger_io(e, (int64_t)ORBIS_KERNEL_ERROR_EBADF, 0, ORBIS_KERNEL_EV_ERROR);
                return;
            }
            if (r > 0 && (p.revents & (POLLIN | POLLHUP))) {
                ev_trigger_io(e, have ? readable : 1, 0, (have && readable == 0) ? ORBIS_KERNEL_EV_EOF : 0);
                return;
            }
        }
    } else if (filter == ORBIS_KERNEL_EVFILT_WRITE) {
        if (kind == FD_REGULAR) {
            ev_trigger_io(e, 0, 0, 0);
            return;
        }
        if (kind == FD_SOCKET) {
            struct pollfd p = {.fd = fd, .events = POLLOUT};
            const int r = poll(&p, 1, 0);
            if (r > 0 && (p.revents & POLLNVAL)) {
                ev_trigger_io(e, (int64_t)ORBIS_KERNEL_ERROR_EBADF, 0, ORBIS_KERNEL_EV_ERROR);
                return;
            }
            if (r > 0 && (p.revents & POLLOUT)) {
                ev_trigger_io(e, 0, 0, 0);
                return;
            }
        }
    } else if (kind == FD_REGULAR) { // vnode
        ev_trigger_io(e, 0, e->ev.fflags, 0);
        return;
    }
    ev_clear(e);
}

// Timers that expired by now (shadPS4 TimerCallback / HrTimerCallback): each expiry counts in
// data; a periodic timer's next expiry is a period after the previous one.
static void update_timers(Equeue *q, uint64_t now) {
    for (size_t i = 0; i < q->n; i++) {
        EqEvent *e = &q->events[i];
        if (!is_timer_filter(e->ev.filter)) continue;
        while (e->next <= now) {
            e->triggered = true;
            e->ev.data++;
            if (e->ev.flags & ORBIS_KERNEL_EV_ONESHOT) {
                e->next = UINT64_MAX;
            } else if (e->interval == 0) {
                e->next = now + 1;
                break;
            } else {
                e->next += e->interval;
            }
        }
    }
}

// The earliest timer expiry, UINT64_MAX when none; *spin tells whether that timer is waited for
// by spinning.
static uint64_t next_timer(Equeue *q, bool *spin) {
    uint64_t t = UINT64_MAX;
    *spin = false;
    for (size_t i = 0; i < q->n; i++) {
        const EqEvent *e = &q->events[i];
        if (is_timer_filter(e->ev.filter) && e->next < t) {
            t = e->next;
            *spin = e->spin;
        }
    }
    return t;
}

static bool has_pending_io(Equeue *q) {
    for (size_t i = 0; i < q->n; i++)
        if (q->events[i].ev.filter == ORBIS_KERNEL_EVFILT_READ || q->events[i].ev.filter == ORBIS_KERNEL_EVFILT_WRITE)
            return true;
    return false;
}

// shadPS4 EqueueInternal::AddEvent, with q->mx held; interval is a timer's period (ns).
static int add_event_locked(Equeue *q, const OrbisKernelEvent *in, uint64_t interval, bool spin) {
    EqEvent e = {.ev = *in, .interval = interval, .spin = spin, .next = UINT64_MAX};
    const int16_t filter = e.ev.filter;
    if (!is_io_filter(filter)) e.ev.data = 0;
    e.ev.flags &= (uint16_t)~ORBIS_KERNEL_EV_ADD;
    if (filter != ORBIS_KERNEL_EVFILT_USER && !is_io_filter(filter)) e.ev.flags |= ORBIS_KERNEL_EV_CLEAR;

    EqEvent *old = find_event(q, e.ev.ident, filter);
    if (old) {
        // A timer keeps its next expiry; the new period applies after it.
        old->interval = e.interval;
        old->spin = e.spin;
        old->ev.udata = e.ev.udata;
        old->ev.flags = e.ev.flags;
        old->ev.fflags = e.ev.fflags;
        old->ev.data = e.ev.data;
        check_io(old);
        if (old->triggered) pthread_cond_broadcast(&q->cv);
        return 0;
    }
    if (q->n == q->cap) {
        const size_t cap = q->cap ? q->cap * 2 : 8;
        EqEvent *n = realloc(q->events, cap * sizeof *n);
        if (!n) return ENOMEM;
        q->events = n;
        q->cap = cap;
    }
    check_io(&e);
    if (is_timer_filter(filter)) e.next = ps4_mono_ns() + interval;
    q->events[q->n++] = e;
    pthread_cond_broadcast(&q->cv); // a new timer can be due before what a waiter sleeps for
    return 0;
}

static bool remove_event_locked(Equeue *q, uint64_t ident, int16_t filter) {
    for (size_t i = 0; i < q->n; i++) {
        if (q->events[i].ev.ident == ident && q->events[i].ev.filter == filter) {
            erase_event(q, i);
            return true;
        }
    }
    return false;
}

// shadPS4 EqueueInternal::TriggerEvent, with q->mx held.
static bool trigger_locked(Equeue *q, uint64_t ident, int16_t filter, int64_t data) {
    bool found = false;
    for (size_t i = 0; i < q->n; i++) {
        EqEvent *e = &q->events[i];
        if (e->ev.ident != ident || e->ev.filter != filter) continue;
        e->triggered = true;
        if (filter == ORBIS_KERNEL_EVFILT_USER)
            e->ev.udata = (void *)(uintptr_t)data;
        else if (is_timer_filter(filter))
            e->ev.data++;
        else
            e->ev.data = data;
        found = true;
    }
    pthread_cond_broadcast(&q->cv);
    return found;
}

// shadPS4 EqueueInternal::GetTriggeredEvents, with q->mx held.
static int get_triggered(Equeue *q, OrbisKernelEvent *out, int num, uint64_t now) {
    update_timers(q, now);
    int count = 0;
    for (size_t i = 0; i < q->n && count < num;) {
        EqEvent *e = &q->events[i];
        check_io(e);
        if (!e->triggered) {
            i++;
            continue;
        }
        out[count++] = e->ev;
        if (e->ev.flags & ORBIS_KERNEL_EV_CLEAR) ev_clear(e);
        if (e->ev.flags & ORBIS_KERNEL_EV_ONESHOT)
            erase_event(q, i);
        else
            i++;
    }
    return count;
}

// shadPS4 EqueueInternal::WaitForEvents: timo NULL waits for good, *timo == 0 polls, else waits
// that many microseconds at most. *gone is set when the queue was deleted meanwhile.
static int wait_events(Equeue *q, OrbisKernelEvent *out, int num, const uint32_t *timo, bool *gone) {
    *gone = false;
    pthread_mutex_lock(&q->mx);
    uint64_t now = ps4_mono_ns();
    if (timo && *timo == 0) {
        const int n = q->deleted ? 0 : get_triggered(q, out, num, now);
        *gone = q->deleted;
        pthread_mutex_unlock(&q->mx);
        return n;
    }
    const uint64_t deadline = timo ? now + (uint64_t)*timo * 1000ull : UINT64_MAX;
    int n = 0;
    for (;;) {
        if (q->deleted) {
            *gone = true;
            break;
        }
        now = ps4_mono_ns();
        n = get_triggered(q, out, num, now);
        if (n > 0 || now >= deadline) break;
        uint64_t wake = deadline;
        bool spin;
        const uint64_t timer = next_timer(q, &spin);
        if (timer < wake) wake = timer;
        else spin = false;
        if (has_pending_io(q) && now + IO_POLL_NS < wake) {
            wake = now + IO_POLL_NS;
            spin = false;
        }
        if (spin && wake - now < HRTIMER_SPIN_NS) {
            pthread_mutex_unlock(&q->mx);
            sched_yield();
            pthread_mutex_lock(&q->mx);
        } else if (wake == UINT64_MAX) {
            pthread_cond_wait(&q->cv, &q->mx);
        } else {
            ps4_cond_wait_until(&q->cv, &q->mx, wake);
        }
    }
    pthread_mutex_unlock(&q->mx);
    return n;
}

// ---- Library entry points.

int ps4_equeue_add_event(OrbisKernelEqueue eq, uint64_t ident, int16_t filter, uint16_t flags, uint32_t fflags,
                         int64_t data, uint64_t udata) {
    Equeue *q = queue_get(eq);
    if (!q) return (int)ORBIS_KERNEL_ERROR_EBADF;
    const OrbisKernelEvent ev = {.ident = ident, .filter = filter, .flags = flags, .fflags = fflags, .data = data,
                                 .udata = (void *)(uintptr_t)udata};
    pthread_mutex_lock(&q->mx);
    const int e = add_event_locked(q, &ev, 0, false);
    pthread_mutex_unlock(&q->mx);
    queue_put(q);
    return e ? (int)ORBIS_KERNEL_ERROR_ENOMEM : 0;
}

bool ps4_equeue_remove_event(OrbisKernelEqueue eq, uint64_t ident, int16_t filter) {
    Equeue *q = queue_get(eq);
    if (!q) return false;
    pthread_mutex_lock(&q->mx);
    const bool found = remove_event_locked(q, ident, filter);
    pthread_mutex_unlock(&q->mx);
    queue_put(q);
    return found;
}

bool ps4_equeue_trigger_event(OrbisKernelEqueue eq, uint64_t ident, int16_t filter, int64_t data) {
    Equeue *q = queue_get(eq);
    if (!q) return false;
    pthread_mutex_lock(&q->mx);
    const bool found = trigger_locked(q, ident, filter, data);
    pthread_mutex_unlock(&q->mx);
    queue_put(q);
    return found;
}

int sceKernelWaitEqueue(OrbisKernelEqueue eq, OrbisKernelEvent *ev, int num, int *out, const uint32_t *timo) {
    Equeue *q = queue_get(eq);
    if (!q) return (int)ORBIS_KERNEL_ERROR_EBADF;
    int rc = 0;
    if (!ev) {
        rc = (int)ORBIS_KERNEL_ERROR_EFAULT;
    } else if (num < 1) {
        if (out) *out = 0;
        rc = (int)ORBIS_KERNEL_ERROR_EINVAL;
    } else {
        bool gone;
        const int n = wait_events(q, ev, num, timo, &gone);
        if (out) *out = n;
        if (gone)
            rc = (int)ORBIS_KERNEL_ERROR_EBADF;
        else if (n == 0)
            rc = (int)ORBIS_KERNEL_ERROR_ETIMEDOUT;
    }
    queue_put(q);
    return rc;
}

// Adds an event made by one of the sceKernelAdd*Event calls: 0, EBADF or ENOMEM.
static int add_simple(OrbisKernelEqueue eq, const OrbisKernelEvent *ev, uint64_t interval, bool spin) {
    Equeue *q = queue_get(eq);
    if (!q) return (int)ORBIS_KERNEL_ERROR_EBADF;
    pthread_mutex_lock(&q->mx);
    const int e = add_event_locked(q, ev, interval, spin);
    pthread_mutex_unlock(&q->mx);
    queue_put(q);
    return e ? (int)ORBIS_KERNEL_ERROR_ENOMEM : 0;
}

static int remove_simple(OrbisKernelEqueue eq, uint64_t ident, int16_t filter) {
    Equeue *q = queue_get(eq);
    if (!q) return (int)ORBIS_KERNEL_ERROR_EBADF;
    pthread_mutex_lock(&q->mx);
    const bool found = remove_event_locked(q, ident, filter);
    pthread_mutex_unlock(&q->mx);
    queue_put(q);
    return found ? 0 : (int)ORBIS_KERNEL_ERROR_ENOENT;
}

static inline uint64_t id64(int id) { return (uint64_t)(int64_t)id; }

int sceKernelAddUserEvent(OrbisKernelEqueue eq, int id) {
    const OrbisKernelEvent ev = {.ident = id64(id), .filter = ORBIS_KERNEL_EVFILT_USER, .flags = ORBIS_KERNEL_EV_ADD};
    return add_simple(eq, &ev, 0, false);
}

int sceKernelAddUserEventEdge(OrbisKernelEqueue eq, int id) {
    const OrbisKernelEvent ev = {.ident = id64(id),
                                 .filter = ORBIS_KERNEL_EVFILT_USER,
                                 .flags = ORBIS_KERNEL_EV_ADD | ORBIS_KERNEL_EV_CLEAR};
    return add_simple(eq, &ev, 0, false);
}

int sceKernelTriggerUserEvent(OrbisKernelEqueue eq, int id, void *udata) {
    if (!ps4_equeue_exists(eq)) return (int)ORBIS_KERNEL_ERROR_EBADF;
    return ps4_equeue_trigger_event(eq, id64(id), ORBIS_KERNEL_EVFILT_USER, (int64_t)(uintptr_t)udata)
               ? 0
               : (int)ORBIS_KERNEL_ERROR_ENOENT;
}

int sceKernelDeleteUserEvent(OrbisKernelEqueue eq, int id) {
    return remove_simple(eq, id64(id), ORBIS_KERNEL_EVFILT_USER);
}

// A timer's period is its data in milliseconds (shadPS4 AddEvent: data = usec / 1000).
int sceKernelAddTimerEvent(OrbisKernelEqueue eq, int id, uint32_t usec, void *udata) {
    const OrbisKernelEvent ev = {.ident = id64(id),
                                 .filter = ORBIS_KERNEL_EVFILT_TIMER,
                                 .flags = ORBIS_KERNEL_EV_ADD,
                                 .data = usec / 1000,
                                 .udata = udata};
    return add_simple(eq, &ev, (uint64_t)(usec / 1000) * 1000000ull, false);
}

int sceKernelDeleteTimerEvent(OrbisKernelEqueue eq, int id) {
    return remove_simple(eq, id64(id), ORBIS_KERNEL_EVFILT_TIMER);
}

// The period of a high-resolution timer: shadPS4 passes the time as a bintime (frac =
// nsec * 0x44b82fa09) and converts it back, which rounds the nanoseconds down.
static uint64_t bintime_ns(int64_t sec, uint64_t frac) {
    const uint64_t nsec = (1000000000ull * (frac >> 32)) >> 32;
    return (uint64_t)sec * 1000000000ull + nsec;
}

int sceKernelAddHRTimerEvent(OrbisKernelEqueue eq, int id, const SceKernelTimespec *ts, void *udata) {
    if (!ps4_equeue_exists(eq)) return (int)ORBIS_KERNEL_ERROR_EBADF;
    if (!ts) return (int)ORBIS_KERNEL_ERROR_EFAULT;
    if (ts->tv_sec < 0 || ts->tv_nsec < 0 || ts->tv_nsec >= 1000000000) return (int)ORBIS_KERNEL_ERROR_EINVAL;
    const uint64_t total = (uint64_t)ts->tv_sec * 1000000000ull + (uint64_t)ts->tv_nsec;
    const OrbisKernelEvent ev = {.ident = id64(id),
                                 .filter = ORBIS_KERNEL_EVFILT_HRTIMER,
                                 .flags = ORBIS_KERNEL_EV_ADD | ORBIS_KERNEL_EV_ONESHOT,
                                 .udata = udata};
    return add_simple(eq, &ev, bintime_ns(ts->tv_sec, (uint64_t)ts->tv_nsec * 0x44b82fa09ull),
                      total < HRTIMER_SPIN_NS);
}

int sceKernelDeleteHRTimerEvent(OrbisKernelEqueue eq, int id) {
    return remove_simple(eq, id64(id), ORBIS_KERNEL_EVFILT_HRTIMER);
}

static int add_io(OrbisKernelEqueue eq, int fd, int16_t filter, uint32_t fflags, int64_t data, void *udata) {
    if (fd < 0 || !ps4_equeue_exists(eq)) return (int)ORBIS_KERNEL_ERROR_EBADF;
    const OrbisKernelEvent ev = {.ident = (uint64_t)fd,
                                 .filter = filter,
                                 .flags = ORBIS_KERNEL_EV_ADD,
                                 .fflags = fflags,
                                 .data = data,
                                 .udata = udata};
    return add_simple(eq, &ev, 0, false);
}

static int remove_io(OrbisKernelEqueue eq, int fd, int16_t filter) {
    if (fd < 0) return (int)ORBIS_KERNEL_ERROR_EBADF;
    return remove_simple(eq, (uint64_t)fd, filter);
}

int sceKernelAddReadEvent(OrbisKernelEqueue eq, int fd, size_t size, void *udata) {
    return add_io(eq, fd, ORBIS_KERNEL_EVFILT_READ, size != 0, (int64_t)size, udata);
}

int sceKernelDeleteReadEvent(OrbisKernelEqueue eq, int fd) { return remove_io(eq, fd, ORBIS_KERNEL_EVFILT_READ); }

int sceKernelAddWriteEvent(OrbisKernelEqueue eq, int fd, size_t size, void *udata) {
    return add_io(eq, fd, ORBIS_KERNEL_EVFILT_WRITE, size != 0, (int64_t)size, udata);
}

int sceKernelDeleteWriteEvent(OrbisKernelEqueue eq, int fd) { return remove_io(eq, fd, ORBIS_KERNEL_EVFILT_WRITE); }

int sceKernelAddFileEvent(OrbisKernelEqueue eq, int fd, uint32_t fflags, void *udata) {
    if (fd < 0 || !ps4_equeue_exists(eq)) return (int)ORBIS_KERNEL_ERROR_EBADF;
    if (fflags & 0xffffff90u) return (int)ORBIS_KERNEL_ERROR_EINVAL;
    return add_io(eq, fd, ORBIS_KERNEL_EVFILT_VNODE, fflags, 0, udata);
}

int sceKernelDeleteFileEvent(OrbisKernelEqueue eq, int fd) { return remove_io(eq, fd, ORBIS_KERNEL_EVFILT_VNODE); }

// ---- Shims.

static inline void *gptr(GuestContext *ctx, uint64_t addr) { return addr ? ctx->mem_base + addr : NULL; }

#define RET_SCE(expr)                                                                              \
    do {                                                                                           \
        ctx->rax = (uint64_t)(int64_t)(int32_t)(expr);                                             \
        SHIM_RETURN();                                                                             \
    } while (0)

// kqueue(): a new queue named "kqueue<handle>".
void shim_kqueue(GuestContext *ctx) {
    const int id = queue_create("");
    if (id < 0) {
        set_guest_errno(ctx, -id);
        ctx->rax = (uint64_t)-1;
        SHIM_RETURN();
        return;
    }
    Equeue *q = queue_get(id);
    if (q) {
        pthread_mutex_lock(&q->mx);
        snprintf(q->name, sizeof q->name, "kqueue%d", id);
        pthread_mutex_unlock(&q->mx);
        queue_put(q);
    }
    ctx->rax = (uint64_t)(int64_t)id;
    SHIM_RETURN();
}

// The filters kevent accepts (shadPS4 SupportedEqueueFilter).
static bool supported_filter(int16_t f) {
    return f == ORBIS_KERNEL_EVFILT_GRAPHICS_CORE || f == ORBIS_KERNEL_EVFILT_HRTIMER || f == ORBIS_KERNEL_EVFILT_TIMER ||
           f == ORBIS_KERNEL_EVFILT_USER || f == ORBIS_KERNEL_EVFILT_VIDEO_OUT || is_io_filter(f);
}

// kevent(kq, changelist, nchanges, eventlist, nevents, timeout): the number of events returned,
// or -1 with the errno.
void shim_kevent(GuestContext *ctx) {
    const int32_t handle = (int32_t)ctx->rdi;
    const OrbisKernelEvent *changes = gptr(ctx, ctx->rsi);
    const uint64_t nchanges = ctx->rdx;
    OrbisKernelEvent *events = gptr(ctx, ctx->rcx);
    const uint64_t nevents = ctx->r8;
    const SceKernelTimespec *timeout = gptr(ctx, ctx->r9);
    int err = 0;
    int64_t count = 0;
    Equeue *q = queue_get(handle);
    if (!q) {
        err = EBADF;
        goto out;
    }
    for (uint64_t i = 0; i < nchanges; i++) {
        OrbisKernelEvent ev = changes[i];
        if (!supported_filter(ev.filter)) {
            fprintf(stderr, "[ps4-equeue] kevent: unsupported filter %d\n", ev.filter);
            continue;
        }
        if (ev.flags & ORBIS_KERNEL_EV_ADD) {
            uint64_t interval = 0;
            bool spin = false;
            if (ev.filter == ORBIS_KERNEL_EVFILT_TIMER) {
                interval = (uint64_t)ev.data * 1000000ull;
            } else if (ev.filter == ORBIS_KERNEL_EVFILT_HRTIMER && ev.data) {
                // data is the address of a bintime {sec, frac}.
                const int64_t *bt = (const int64_t *)(ctx->mem_base + (uint64_t)ev.data);
                interval = bintime_ns(bt[0], (uint64_t)bt[1]);
                spin = interval < HRTIMER_SPIN_NS;
            }
            pthread_mutex_lock(&q->mx);
            const int e = add_event_locked(q, &ev, interval, spin);
            pthread_mutex_unlock(&q->mx);
            if (e) {
                err = ENOMEM;
                goto out;
            }
        }
        if (ev.flags & ORBIS_KERNEL_EV_DELETE) {
            pthread_mutex_lock(&q->mx);
            const bool found = remove_event_locked(q, ev.ident, ev.filter);
            pthread_mutex_unlock(&q->mx);
            if (!found) {
                err = ENOENT;
                goto out;
            }
        }
        if (ev.filter == ORBIS_KERNEL_EVFILT_USER && (ev.fflags & NOTE_TRIGGER_FLAG)) {
            pthread_mutex_lock(&q->mx);
            const bool found = trigger_locked(q, ev.ident, ORBIS_KERNEL_EVFILT_USER, (int64_t)(uintptr_t)ev.udata);
            pthread_mutex_unlock(&q->mx);
            if (!found) {
                err = ENOENT;
                goto out;
            }
        } else if (ev.fflags != 0 && !is_io_filter(ev.filter)) {
            fprintf(stderr, "[ps4-equeue] kevent: unhandled fflags 0x%x for filter %d\n", ev.fflags, ev.filter);
        }
    }
    if (nevents > 0) {
        bool gone;
        const int num = nevents > INT32_MAX ? INT32_MAX : (int)nevents;
        if (timeout) {
            // OrbisKernelUseconds is 32 bits wide.
            const uint32_t micros = (uint32_t)(timeout->tv_sec * 1000000 + timeout->tv_nsec / 1000);
            count = wait_events(q, events, num, &micros, &gone);
        } else {
            count = wait_events(q, events, num, NULL, &gone);
        }
        if (gone) err = EBADF;
    }
out:
    if (q) queue_put(q);
    if (err) {
        set_guest_errno(ctx, err);
        ctx->rax = (uint64_t)-1;
    } else {
        ctx->rax = (uint64_t)count;
    }
    SHIM_RETURN();
}

void shim_sceKernelCreateEqueue(GuestContext *ctx) {
    OrbisKernelEqueue eq = 0;
    const int rc = sceKernelCreateEqueue(ctx->rdi ? &eq : NULL, gptr(ctx, ctx->rsi));
    if (rc == 0) *(int64_t *)(ctx->mem_base + ctx->rdi) = eq; // OrbisKernelEqueue is 64 bits wide
    RET_SCE(rc);
}

void shim_sceKernelDeleteEqueue(GuestContext *ctx) { RET_SCE(sceKernelDeleteEqueue((int32_t)ctx->rdi)); }

void shim_sceKernelWaitEqueue(GuestContext *ctx) {
    RET_SCE(sceKernelWaitEqueue((int32_t)ctx->rdi, gptr(ctx, ctx->rsi), (int)ctx->rdx, gptr(ctx, ctx->rcx),
                                gptr(ctx, ctx->r8)));
}

// udata values are opaque guest values, copied back verbatim into the guest's events.
void shim_sceKernelAddUserEvent(GuestContext *ctx) { RET_SCE(sceKernelAddUserEvent((int32_t)ctx->rdi, (int)ctx->rsi)); }

void shim_sceKernelAddUserEventEdge(GuestContext *ctx) {
    RET_SCE(sceKernelAddUserEventEdge((int32_t)ctx->rdi, (int)ctx->rsi));
}

void shim_sceKernelTriggerUserEvent(GuestContext *ctx) {
    RET_SCE(sceKernelTriggerUserEvent((int32_t)ctx->rdi, (int)ctx->rsi, (void *)(uintptr_t)ctx->rdx));
}

void shim_sceKernelDeleteUserEvent(GuestContext *ctx) {
    RET_SCE(sceKernelDeleteUserEvent((int32_t)ctx->rdi, (int)ctx->rsi));
}

void shim_sceKernelAddTimerEvent(GuestContext *ctx) {
    RET_SCE(sceKernelAddTimerEvent((int32_t)ctx->rdi, (int)ctx->rsi, (uint32_t)ctx->rdx, (void *)(uintptr_t)ctx->rcx));
}

void shim_sceKernelDeleteTimerEvent(GuestContext *ctx) {
    RET_SCE(sceKernelDeleteTimerEvent((int32_t)ctx->rdi, (int)ctx->rsi));
}

void shim_sceKernelAddHRTimerEvent(GuestContext *ctx) {
    RET_SCE(sceKernelAddHRTimerEvent((int32_t)ctx->rdi, (int)ctx->rsi, gptr(ctx, ctx->rdx), (void *)(uintptr_t)ctx->rcx));
}

void shim_sceKernelDeleteHRTimerEvent(GuestContext *ctx) {
    RET_SCE(sceKernelDeleteHRTimerEvent((int32_t)ctx->rdi, (int)ctx->rsi));
}

void shim_sceKernelAddReadEvent(GuestContext *ctx) {
    RET_SCE(sceKernelAddReadEvent((int32_t)ctx->rdi, (int)ctx->rsi, (size_t)ctx->rdx, (void *)(uintptr_t)ctx->rcx));
}

void shim_sceKernelDeleteReadEvent(GuestContext *ctx) {
    RET_SCE(sceKernelDeleteReadEvent((int32_t)ctx->rdi, (int)ctx->rsi));
}

void shim_sceKernelAddWriteEvent(GuestContext *ctx) {
    RET_SCE(sceKernelAddWriteEvent((int32_t)ctx->rdi, (int)ctx->rsi, (size_t)ctx->rdx, (void *)(uintptr_t)ctx->rcx));
}

void shim_sceKernelDeleteWriteEvent(GuestContext *ctx) {
    RET_SCE(sceKernelDeleteWriteEvent((int32_t)ctx->rdi, (int)ctx->rsi));
}

void shim_sceKernelAddFileEvent(GuestContext *ctx) {
    RET_SCE(sceKernelAddFileEvent((int32_t)ctx->rdi, (int)ctx->rsi, (uint32_t)ctx->rdx, (void *)(uintptr_t)ctx->rcx));
}

void shim_sceKernelDeleteFileEvent(GuestContext *ctx) {
    RET_SCE(sceKernelDeleteFileEvent((int32_t)ctx->rdi, (int)ctx->rsi));
}

static const OrbisKernelEvent *guest_event(GuestContext *ctx) { return gptr(ctx, ctx->rdi); }

void shim_sceKernelGetEventId(GuestContext *ctx) {
    const OrbisKernelEvent *ev = guest_event(ctx);
    ctx->rax = ev ? ev->ident : 0;
    SHIM_RETURN();
}

void shim_sceKernelGetEventFilter(GuestContext *ctx) {
    const OrbisKernelEvent *ev = guest_event(ctx);
    ctx->rax = ev ? (uint64_t)(int64_t)ev->filter : 0;
    SHIM_RETURN();
}

void shim_sceKernelGetEventUserData(GuestContext *ctx) {
    const OrbisKernelEvent *ev = guest_event(ctx);
    ctx->rax = ev ? (uint64_t)(uintptr_t)ev->udata : 0;
    SHIM_RETURN();
}

void shim_sceKernelGetEventData(GuestContext *ctx) {
    const OrbisKernelEvent *ev = guest_event(ctx);
    ctx->rax = ev ? (uint64_t)ev->data : 0;
    SHIM_RETURN();
}

void shim_sceKernelGetEventFflags(GuestContext *ctx) {
    const OrbisKernelEvent *ev = guest_event(ctx);
    ctx->rax = ev ? ev->fflags : 0;
    SHIM_RETURN();
}

// The error of an event: 0x80020000 | fflags when fflags is set.
void shim_sceKernelGetEventError(GuestContext *ctx) {
    const OrbisKernelEvent *ev = guest_event(ctx);
    ctx->rax = (ev && ev->fflags) ? (uint64_t)(int64_t)(int32_t)(0x80020000u | ev->fflags) : 0;
    SHIM_RETURN();
}
