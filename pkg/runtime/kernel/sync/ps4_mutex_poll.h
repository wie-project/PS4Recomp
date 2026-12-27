// SPDX-License-Identifier: GPL-2.0-or-later
// PS4_MUTEX_POLL_US: throttles a guest thread that polls one mutex in a tight loop.
//
// Some job systems keep their idle workers in a loop of lock(queue) / look / unlock(queue) with no
// wait in between. On the PS4 each worker owns a core. On a Mac with few cores (8 on an M2: 4 fast
// ones), four such workers keep most cores busy handing one lock around (seen: 205k locks a frame
// on one mutex, 92 % contended, ~0.85 core each), and the renderer's threads run late or on the
// efficiency cores.
//
// The decision, per guest thread:
//   - a "quick relock" is a lock of the mutex this thread released last, at most gap ticks after it
//     released it (nothing else done in between: the poll loop's signature);
//   - streak counts quick relocks in a row; anything else (another mutex, a longer gap) resets it;
//   - the thread becomes armed when a lock of a streak >= streak_min is contended (another thread
//     holds the mutex: several threads poll it) or finds other threads parked on the mutex (the last
//     poller left awake does not keep spinning alone); a single thread relocking its own uncontended
//     mutex in a loop is never armed;
//   - while armed, every quick relock first parks (ps4_mpoll_park) until a thread that is not armed
//     releases the mutex (a producer that pushed work, a worker back from a job: the guarded state
//     may have changed), at most the poll time; the next gap or another mutex disarms it.
// So a worker that finds work (a gap: it runs the job) is not slowed, a polling worker sleeps until
// the queue may hold something new, and a release that nobody announces costs at most the poll time.
// (A first version slept the poll time unconditionally: one title on an 8 GB M2, 50 us: workers 81 -> 10 %
// CPU each, but frames 71 -> 102 ms: every job of the frame's graph was picked up up to a sleep late.)
//
//   PS4_MUTEX_POLL_US=<us>      longest park of an armed quick relock (default 0 = off)
//   PS4_MUTEX_POLL_STREAK=<n>   quick relocks in a row before a contended one arms (default 32)
//   PS4_MUTEX_POLL_GAP_US=<us>  longest release-to-lock gap of a quick relock (default 4)
#pragma once

#include <pthread.h>
#include <stdatomic.h>
#include <stdbool.h>
#include <stdint.h>
#include <time.h>

typedef struct ps4_mpoll_state {
  uint64_t m;      // the mutex this thread released last (0 = none)
  uint64_t rel_t;  // when (ticks)
  uint32_t streak; // quick relocks in a row
  bool armed;
} ps4_mpoll_state;

typedef struct ps4_mpoll_cfg {
  uint64_t gap;        // ticks
  uint32_t streak_min; // >= 1
} ps4_mpoll_cfg;

// At a lock of m at time now, before the first attempt: whether this is a quick relock (counted).
// Returns true when the thread is armed and the lock should sleep first.
static inline bool ps4_mpoll_on_lock(ps4_mpoll_state *s, const ps4_mpoll_cfg *c, uint64_t m, uint64_t now) {
  const bool quick = s->m == m && m != 0 && now >= s->rel_t && now - s->rel_t <= c->gap;
  if (!quick) {
    s->streak = 0;
    s->armed = false;
    return false;
  }
  if (s->streak < UINT32_MAX) s->streak++;
  return s->armed;
}

// The lock of m found it held by another thread (contended), or other threads parked on it; arms
// on a long enough streak.
static inline void ps4_mpoll_on_contended(ps4_mpoll_state *s, const ps4_mpoll_cfg *c, uint64_t m) {
  if (s->m == m && s->streak >= c->streak_min) s->armed = true;
}

// The thread released m (the last level of a recursive lock) at time now.
static inline void ps4_mpoll_on_unlock(ps4_mpoll_state *s, uint64_t m, uint64_t now) {
  s->m = m;
  s->rel_t = now;
}

// Whether the release of the mutex by this thread (state s, after its lock) should wake the parked
// pollers: only a thread that is not polling announces a change.
static inline bool ps4_mpoll_should_wake(const ps4_mpoll_state *s, uint32_t parked) { return parked && !s->armed; }

// Where the pollers of one mutex park.
typedef struct ps4_mpoll_hub {
  pthread_mutex_t lk;
  pthread_cond_t cv;
  _Atomic uint32_t parked;
  uint32_t gen; // under lk
} ps4_mpoll_hub;

#define PS4_MPOLL_HUB_INIT {PTHREAD_MUTEX_INITIALIZER, PTHREAD_COND_INITIALIZER, 0, 0}

// Parks until the next ps4_mpoll_wake or for at most ns. Returns false on the timeout. A wake that
// races with the start of the park (parked still 0 when the waker looked) is covered by the timeout.
static inline bool ps4_mpoll_park(ps4_mpoll_hub *h, long ns) {
  pthread_mutex_lock(&h->lk);
  const uint32_t gen = h->gen;
  atomic_fetch_add_explicit(&h->parked, 1, memory_order_seq_cst);
  bool woke = true;
  const struct timespec rel = {ns / 1000000000L, ns % 1000000000L};
  while (h->gen == gen) {
#if defined(__APPLE__)
    const int r = pthread_cond_timedwait_relative_np(&h->cv, &h->lk, &rel);
#else
    struct timespec abs;
    clock_gettime(CLOCK_REALTIME, &abs);
    abs.tv_sec += rel.tv_sec;
    abs.tv_nsec += rel.tv_nsec;
    if (abs.tv_nsec >= 1000000000L) { abs.tv_sec++; abs.tv_nsec -= 1000000000L; }
    const int r = pthread_cond_timedwait(&h->cv, &h->lk, &abs);
#endif
    if (r != 0 && h->gen == gen) {
      woke = false;
      break;
    }
  }
  atomic_fetch_sub_explicit(&h->parked, 1, memory_order_relaxed);
  pthread_mutex_unlock(&h->lk);
  return woke;
}

// Wakes every parked poller (call when ps4_mpoll_should_wake says so).
static inline void ps4_mpoll_wake(ps4_mpoll_hub *h) {
  pthread_mutex_lock(&h->lk);
  h->gen++;
  pthread_cond_broadcast(&h->cv);
  pthread_mutex_unlock(&h->lk);
}
