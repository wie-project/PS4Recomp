// Guest mutexes, condition variables, read-write locks and pthread_once, after shadPS4
// (src/core/libraries/kernel/threads/mutex.cpp, condvar.cpp, rwlock.cpp, pthread.cpp). The
// pthread_* functions return a POSIX errno and the scePthread* ones 0x80020000 + errno, as
// shadPS4 registers them (plain or through its ORBIS() wrapper).
//
// Deliberate differences from shadPS4:
// - A mutex attribute's type 0 (no type set) stays recursive; see gm_relock.
// - A destroyed mutex, condition or lock variable is reset to the static initializer, so a
//   later use initializes it again where shadPS4 reports EINVAL.
// - Contended locks spin for PS4_MUTEX_SPIN_US whatever the mutex type; the spin and yield
//   counts of pthread_mutex_setspinloops_np / setyieldloops_np are kept and reported only.
//   As in shadPS4, a priority-protocol mutex does not spin.
// - pthread_cond_signalto_np wakes every waiter of the condition when the target thread waits
//   on it (the others return as from a spurious wake-up).
// - pthread_rwlockattr_settype_np checks the new type; shadPS4 checks the attribute's old one.
#include "recomp_runtime.h"
#include "ps4_sync.h"
#include "ps4_sync_objects.h"
#include "ps4_threading.h"
#include "ps4_kernel_time.h"
#include "ps4_mutex_poll.h"
#include <errno.h>
#include <mach/mach_time.h>
#include <stdatomic.h>
#include <time.h>

// shadPS4 ORBIS(): a nonzero POSIX result becomes 0x80020000 + errno.
static inline uint64_t orbis_err(int e) { return e ? (uint64_t)(0x80020000u + (uint32_t)e) : 0; }

#define RET_POSIX(e)                                                                               \
  do {                                                                                             \
    ctx->rax = (uint64_t)(uint32_t)(e);                                                            \
    SHIM_RETURN();                                                                                 \
  } while (0)
#define RET_ORBIS(e)                                                                               \
  do {                                                                                             \
    ctx->rax = orbis_err(e);                                                                       \
    SHIM_RETURN();                                                                                 \
  } while (0)

static inline void *gptr(GuestContext *ctx, uint64_t addr) { return addr ? ctx->mem_base + addr : NULL; }

// A timespec with tv_nsec outside [0, 1e9) or a negative tv_sec is EINVAL.
static inline bool bad_timespec(const struct timespec *ts) {
  return ts->tv_sec < 0 || ts->tv_nsec < 0 || ts->tv_nsec >= 1000000000L;
}

static inline void read_timespec(GuestContext *ctx, uint64_t addr, struct timespec *ts) {
  const int64_t *g = (const int64_t *)(ctx->mem_base + addr);
  ts->tv_sec = (time_t)g[0];
  ts->tv_nsec = (long)g[1];
}

#define MUTEX_MAP_SIZE 1024

// Guest sync objects are identified by the value stored in the guest handle variable, not by
// its address: games copy handles around (e.g. Scream passes the address of a stack copy to
// scePthreadMutexUnlock). The value is the guest address of the object (ps4_sync_objects.h).
// Init stores a fresh object in the variable; an uninitialized (static initializer, 0) variable
// is given one on first use.
static pthread_mutex_t g_sync_handle_lock = PTHREAD_MUTEX_INITIALIZER;

// Misaligned handle accesses are serialized with other shim accesses. Guest code accessing
// the same bytes directly does not participate in this lock.
static bool sync_handle_aligned(const void *p) {
  return ((uintptr_t)p & (sizeof(uint64_t) - 1)) == 0;
}

// The caller holds g_sync_handle_lock when p is unaligned.
static uint64_t sync_handle_read_locked(const void *p) {
  uint64_t v;
  if (sync_handle_aligned(p)) return __atomic_load_n((const uint64_t *)p, __ATOMIC_ACQUIRE);
  memcpy(&v, p, sizeof(v));
  return v;
}

static void sync_handle_write_locked(void *p, uint64_t v) {
  if (sync_handle_aligned(p))
    __atomic_store_n((uint64_t *)p, v, __ATOMIC_RELEASE);
  else
    memcpy(p, &v, sizeof(v));
}

static uint64_t sync_handle_read(GuestContext *ctx, uint64_t addr) {
  if (!addr) return 0;
  void *p = ctx->mem_base + addr;
  if (sync_handle_aligned(p)) return sync_handle_read_locked(p);
  pthread_mutex_lock(&g_sync_handle_lock);
  uint64_t v = sync_handle_read_locked(p);
  pthread_mutex_unlock(&g_sync_handle_lock);
  return v;
}

static uint64_t sync_handle(GuestContext *ctx, uint64_t addr, int fresh) {
  if (!addr) return 0;
  void *p = ctx->mem_base + addr;
  uint64_t v = fresh ? 0 : sync_handle_read(ctx, addr);
  if (!fresh && sync_obj_slot(v) >= 0) return v;
  pthread_mutex_lock(&g_sync_handle_lock);
  v = sync_handle_read_locked(p);
  if (fresh || sync_obj_slot(v) < 0) {
    uint64_t prev = v;
    v = sync_obj_alloc(ctx);
    if (!v) {
      fprintf(stderr, "FATAL: no guest memory for sync objects (%llu in use at most)\n",
              (unsigned long long)SYNC_OBJ_SLOTS);
      abort();
    }
    int init_type = 0;
    if (prev == 1) {
      init_type = 4; // PTHREAD_ADAPTIVE_MUTEX_INITIALIZER_NP -> ADAPTIVE_NP
    }
    *(uint32_t *)(ctx->mem_base + v + SYNC_OBJ_MUTEX_FLAGS) = (uint32_t)init_type & 0xff;
    sync_handle_write_locked(p, v);
  }
  pthread_mutex_unlock(&g_sync_handle_lock);
  return v;
}

// Returns the object held by the guest variable (0 if none) and clears the variable.
static uint64_t sync_handle_take(GuestContext *ctx, uint64_t addr) {
  if (!addr) return 0;
  void *p = ctx->mem_base + addr;
  uint64_t v;
  if (sync_handle_aligned(p)) {
    v = __atomic_exchange_n((uint64_t *)p, 0, __ATOMIC_ACQ_REL);
  } else {
    pthread_mutex_lock(&g_sync_handle_lock);
    v = sync_handle_read_locked(p);
    sync_handle_write_locked(p, 0);
    pthread_mutex_unlock(&g_sync_handle_lock);
  }
  return sync_obj_slot(v) >= 0 ? v : 0;
}

// Guest mutexes track ownership by guest thread id rather than host pthread:
// a fiber adopts the thread_id of the guest thread it runs on, so a lock taken
// on a worker and released inside one of its fibers (or the reverse) must
// still be treated as the same owner.
//
// The owner word is taken with a CAS while the mutex is free and released with
// a store. A contended lock first spins for a few microseconds (Orbis mutexes
// are adaptive; the game's job queue mutex is held ~1 us at a time) and only
// then sleeps on cv under lk. `waiters` counts the threads in that slow path:
// a waiter increments it before its last CAS and an unlock clears the owner
// before reading it (both seq_cst), so either the waiter sees the mutex free
// or the unlock sees the waiter and signals it under lk.
// PS4_MUTEX_LEGACY=1 restores the previous scheme for comparison: ownership
// changes under lk, every contended lock sleeps, lookups take the global lock.
typedef struct GuestMutex {
  _Atomic uint64_t owner; // guest thread id, 0 = free
  uint32_t count;         // recursion depth, touched by the owner only
  int type;
  int protocol;               // 0 none, 1 inherit, 2 protect (shadPS4 PthreadMutexProt)
  int spinloops, yieldloops;  // pthread_mutex_setspinloops_np / setyieldloops_np
  char name[32];              // scePthreadMutexInit / pthread_mutex_setname_np
  _Atomic uint32_t waiters;
  // Statistics (ps4_sync_print_stats), written by the owner.
  uint64_t var;   // guest address of the handle variable last seen
  uint64_t acq_t; // when the current owner took it (PS4_MUTEX_STATS)
  uint64_t rel_t; // last release that had a sleeping waiter
  uint64_t st_locks, st_cont, st_wait, st_hold;
  struct GuestMutex *next_free, *next_all;
  pthread_mutex_t lk __attribute__((aligned(64)));
  pthread_cond_t cv;
  ps4_mpoll_hub poll; // PS4_MUTEX_POLL_US: where its polling threads park
} __attribute__((aligned(128))) GuestMutex;

static bool g_mutex_legacy;
static bool g_mstat_detail; // PS4_MUTEX_STATS=1: also time lookups, calls and hold times
static uint64_t g_mutex_spin_ticks;

// Mutex statistics, printed with the GNM perf line (ps4_sync_print_stats).
// Counted per thread name, one cache-line aligned slot each, so counting does
// not bounce lines between the job workers. Times are mach ticks.
#define MSTAT_SLOTS 64
#define MSTAT_BUCKETS 256 // 1 us buckets of contended waits; the last collects everything slower
typedef struct MStat {
  char name[32];
  _Atomic uint64_t locks, trylocks, contended, spun, sleeps, futile, cond_waits;
  _Atomic uint64_t wait, wake, wakes, lookup, shim, lk, lk_cont;
  _Atomic uint64_t poll_sleeps, poll_timeouts, poll_wakes; // PS4_MUTEX_POLL_US parks, of them ended by the time, wakes sent
  _Atomic uint32_t hist[MSTAT_BUCKETS];
} __attribute__((aligned(128))) MStat;
static MStat g_mstat[MSTAT_SLOTS];
static int g_mstat_used;
static pthread_mutex_t g_mstat_lock = PTHREAD_MUTEX_INITIALIZER;
static _Thread_local MStat *tl_mstat;
static _Thread_local RecompThread *tl_mstat_thread;
static double g_mticks_per_us;
// PS4_MUTEX_EXTRA_US (legacy mode): busy-wait this long (lock free meanwhile)
// after every wake-up of a contended lock, to measure what wake latency costs.
static uint64_t g_mutex_extra_ticks;
// PS4_MUTEX_POLL_US (ps4_mutex_poll.h): longest park of an armed quick relock (0 = off), and its settings.
static long g_mpoll_ns;
static ps4_mpoll_cfg g_mpoll_cfg;
static _Thread_local ps4_mpoll_state tl_mpoll;

__attribute__((constructor)) static void sync_global_init(void) {
  mach_timebase_info_data_t tb;
  mach_timebase_info(&tb);
  g_mticks_per_us = 1000.0 * tb.denom / tb.numer;
  const char *e = getenv("PS4_MUTEX_LEGACY");
  g_mutex_legacy = e && atoi(e) > 0;
  e = getenv("PS4_MUTEX_STATS");
  g_mstat_detail = e && atoi(e) > 0;
  e = getenv("PS4_MUTEX_SPIN_US");
  const int spin_us = e ? atoi(e) : 10;
  g_mutex_spin_ticks = spin_us > 0 ? (uint64_t)(spin_us * g_mticks_per_us) : 0;
  e = getenv("PS4_MUTEX_EXTRA_US");
  if (g_mutex_legacy && e && atoi(e) > 0) g_mutex_extra_ticks = (uint64_t)(atoi(e) * g_mticks_per_us);
  const char *pe = getenv("PS4_MUTEX_POLL_US");
  const long poll_us = pe ? atol(pe) : 0;
  if (poll_us > 0 && !g_mutex_legacy) {
    g_mpoll_ns = (poll_us > 100000 ? 100000 : poll_us) * 1000;
    pe = getenv("PS4_MUTEX_POLL_STREAK");
    const long streak = pe ? atol(pe) : 32;
    g_mpoll_cfg.streak_min = streak >= 1 ? (uint32_t)streak : 1;
    pe = getenv("PS4_MUTEX_POLL_GAP_US");
    const long gap_us = pe && atol(pe) > 0 ? atol(pe) : 4;
    g_mpoll_cfg.gap = (uint64_t)(gap_us * g_mticks_per_us);
    fprintf(stderr, "[ps4-mutex] poll throttle (PS4_MUTEX_POLL_US): a thread relocking a contended mutex within %ld us "
                    "of releasing it, %u times in a row, parks before each further relock until a release by a thread "
                    "that does not poll, at most %ld us\n",
            gap_us, g_mpoll_cfg.streak_min, g_mpoll_ns / 1000);
  }
  if (g_mutex_legacy)
    fprintf(stderr, "[ps4-mutex] legacy mutexes (PS4_MUTEX_LEGACY), %d us added to contended wake-ups\n",
            e && atoi(e) > 0 ? atoi(e) : 0);
  else
    fprintf(stderr, "[ps4-mutex] atomic mutexes, contended locks spin up to %d us before sleeping\n",
            spin_us > 0 ? spin_us : 0);
}

static MStat *mstat_slot_slow(RecompThread *t) {
  char name[32];
  snprintf(name, sizeof name, "%s", (t && t->name[0]) ? t->name : "(host)");
  pthread_mutex_lock(&g_mstat_lock);
  MStat *s = NULL;
  for (int i = 0; i < g_mstat_used && !s; i++)
    if (!strcmp(g_mstat[i].name, name)) s = &g_mstat[i];
  if (!s && g_mstat_used < MSTAT_SLOTS) {
    s = &g_mstat[g_mstat_used++];
    memcpy(s->name, name, sizeof name);
  }
  if (!s) s = &g_mstat[MSTAT_SLOTS - 1]; // table full: share the last slot
  pthread_mutex_unlock(&g_mstat_lock);
  tl_mstat_thread = t;
  tl_mstat = s;
  return s;
}

static inline MStat *mstat_slot(void) {
  RecompThread *t = recomp_get_current_thread();
  if (__builtin_expect(tl_mstat != NULL && tl_mstat_thread == t, 1)) return tl_mstat;
  return mstat_slot_slow(t);
}

static inline uint64_t mstat_now(void) { return g_mstat_detail ? mach_absolute_time() : 0; }

#define MSTAT_ADD(s, f, v) atomic_fetch_add_explicit(&(s)->f, (v), memory_order_relaxed)
#define GM_ADD(m, f, v) __atomic_store_n(&(m)->f, __atomic_load_n(&(m)->f, __ATOMIC_RELAXED) + (v), __ATOMIC_RELAXED)
#define GM_OWNER(m) atomic_load_explicit(&(m)->owner, memory_order_relaxed)
#define GM_SET_OWNER(m, v) atomic_store_explicit(&(m)->owner, (v), memory_order_relaxed)

static void mstat_wait(MStat *s, GuestMutex *m, uint64_t dt) {
  MSTAT_ADD(s, wait, dt);
  GM_ADD(m, st_cont, 1);
  GM_ADD(m, st_wait, dt);
  const uint64_t us = (uint64_t)((double)dt / g_mticks_per_us);
  MSTAT_ADD(s, hist[us < MSTAT_BUCKETS ? us : MSTAT_BUCKETS - 1], 1);
}

// Takes the host lock behind m, counting the time when it is contended.
static inline void gm_lk_lock(GuestMutex *m, MStat *s) {
  if (__builtin_expect(pthread_mutex_trylock(&m->lk) == 0, 1)) return;
  const uint64_t t0 = mach_absolute_time();
  pthread_mutex_lock(&m->lk);
  MSTAT_ADD(s, lk, mach_absolute_time() - t0);
  MSTAT_ADD(s, lk_cont, 1);
}

// Mutexes are found by handle id in a two-level table that is read without
// locks. Nodes are never freed while the game runs (destroyed ones are
// recycled), so a lookup racing with a destroy still sees valid memory. Ids
// past the table (never seen in practice) go to a hash map.
#define MTAB_PAGE_BITS 12
#define MTAB_PAGES 4096
#define MTAB_IDS ((uint64_t)MTAB_PAGES << MTAB_PAGE_BITS)
typedef _Atomic(GuestMutex *) MtabEntry;
static MtabEntry *_Atomic g_mtab[MTAB_PAGES];

typedef struct MutexNode {
  uint64_t guest_addr;
  GuestMutex *gm;
  struct MutexNode *next;
} MutexNode;

static MutexNode *g_mutex_map[MUTEX_MAP_SIZE] = {0};
static pthread_mutex_t g_mutex_map_lock = PTHREAD_MUTEX_INITIALIZER;
static GuestMutex *g_mutex_free, *g_mutex_all;

static uint64_t guest_owner_id(GuestContext *ctx) {
  if (ctx && ctx->thread_id) return ctx->thread_id;
  RecompThread *t = recomp_get_current_thread();
  if (t && t->thread_id) return t->thread_id;
  return (uint64_t)(uintptr_t)pthread_self() | (1ULL << 63);
}

// handle comes from sync_handle/sync_handle_take, so it was validated already.
static inline uint64_t gm_id(uint64_t handle) {
  const int64_t slot = sync_obj_index(handle);
  return slot >= 0 ? (uint64_t)slot + 1 : 0;
}

static GuestMutex *gm_alloc_locked(int type) {
  GuestMutex *m = g_mutex_free;
  if (m) {
    g_mutex_free = m->next_free;
  } else {
    void *p = NULL;
    if (posix_memalign(&p, 128, sizeof(GuestMutex))) abort();
    m = (GuestMutex *)p;
    memset(m, 0, sizeof *m);
    pthread_mutex_init(&m->lk, NULL);
    pthread_cond_init(&m->cv, NULL);
    pthread_mutex_init(&m->poll.lk, NULL);
    pthread_cond_init(&m->poll.cv, NULL);
    m->next_all = g_mutex_all;
    g_mutex_all = m;
  }
  GM_SET_OWNER(m, 0);
  m->count = 0;
  m->type = type;
  m->protocol = 0;
  m->spinloops = type == 4 ? 2000 : 0; // shadPS4 MUTEX_ADAPTIVE_SPINS for ADAPTIVE_NP
  m->yieldloops = 0;
  m->name[0] = '\0';
  atomic_store_explicit(&m->waiters, 0, memory_order_relaxed);
  m->var = m->acq_t = m->rel_t = 0;
  m->st_locks = m->st_cont = m->st_wait = m->st_hold = 0;
  m->next_free = NULL;
  return m;
}

// Finds (or creates with guest_type) the mutex for handle; g_mutex_map_lock held.
static GuestMutex *gm_get_locked(uint64_t handle, int guest_type) {
  const uint64_t id = gm_id(handle);
  if (id < MTAB_IDS) {
    MtabEntry *page = atomic_load_explicit(&g_mtab[id >> MTAB_PAGE_BITS], memory_order_relaxed);
    if (!page) {
      page = (MtabEntry *)calloc((size_t)1 << MTAB_PAGE_BITS, sizeof(MtabEntry));
      atomic_store_explicit(&g_mtab[id >> MTAB_PAGE_BITS], page, memory_order_release);
    }
    MtabEntry *e = &page[id & ((1u << MTAB_PAGE_BITS) - 1)];
    GuestMutex *m = atomic_load_explicit(e, memory_order_relaxed);
    if (!m) {
      m = gm_alloc_locked(guest_type);
      atomic_store_explicit(e, m, memory_order_release);
    }
    return m;
  }
  uint64_t bucket = sync_obj_hash(handle) % MUTEX_MAP_SIZE;
  for (MutexNode *curr = g_mutex_map[bucket]; curr; curr = curr->next)
    if (curr->guest_addr == handle) return curr->gm;
  MutexNode *node = (MutexNode *)calloc(1, sizeof(MutexNode));
  node->guest_addr = handle;
  node->gm = gm_alloc_locked(guest_type);
  node->next = g_mutex_map[bucket];
  g_mutex_map[bucket] = node;
  return node->gm;
}

static GuestMutex *get_host_mutex_with_type(uint64_t handle, int guest_type) {
  const uint64_t id = gm_id(handle);
  if (!g_mutex_legacy && id < MTAB_IDS) {
    MtabEntry *page = atomic_load_explicit(&g_mtab[id >> MTAB_PAGE_BITS], memory_order_acquire);
    if (page) {
      GuestMutex *m = atomic_load_explicit(&page[id & ((1u << MTAB_PAGE_BITS) - 1)], memory_order_acquire);
      if (m) return m;
    }
  }
  pthread_mutex_lock(&g_mutex_map_lock);
  GuestMutex *m = gm_get_locked(handle, guest_type);
  pthread_mutex_unlock(&g_mutex_map_lock);
  return m;
}

static GuestMutex *get_host_mutex(uint64_t handle) {
  return get_host_mutex_with_type(handle, 0);
}

// Mutex named by the guest handle variable at addr.
static GuestMutex *gm_lookup(GuestContext *ctx, uint64_t addr) {
  uint64_t h = sync_handle(ctx, addr, 0);
  if (!h) return NULL;
  uint32_t flags = *(uint32_t *)(ctx->mem_base + h + SYNC_OBJ_MUTEX_FLAGS);
  int type = (int)(flags & 0xff);
  GuestMutex *m = get_host_mutex_with_type(h, type);
  if (__atomic_load_n(&m->var, __ATOMIC_RELAXED) != addr) __atomic_store_n(&m->var, addr, __ATOMIC_RELAXED);
  return m;
}

// Sleeps until the absolute CLOCK_REALTIME time abs.
static void gm_sleep_until(const struct timespec *abs) {
  struct timespec now;
  clock_gettime(CLOCK_REALTIME, &now);
  int64_t ns = (int64_t)(abs->tv_sec - now.tv_sec) * 1000000000 + (abs->tv_nsec - now.tv_nsec);
  if (ns <= 0) return;
  struct timespec d = {(time_t)(ns / 1000000000), (long)(ns % 1000000000)};
  while (nanosleep(&d, &d) != 0 && errno == EINTR) {
  }
}

// Relocks by the owner, counted by mutex type (0..4; 5 = any other value). Reported with
// PS4_MUTEX_STATS, to measure what the type-0 divergence below covers.
#define RELOCK_TYPES 6
static _Atomic uint64_t g_relocks[RELOCK_TYPES];

void ps4_sync_relocks_by_type(uint64_t out[6]) {
  for (int i = 0; i < RELOCK_TYPES; i++) out[i] = atomic_load_explicit(&g_relocks[i], memory_order_relaxed);
}

// Lock of a mutex the caller already owns, by type (FreeBSD libthr mutex_self_lock):
// RECURSIVE (2) counts. ERRORCHECK (1) and ADAPTIVE_NP (4) fail with EDEADLK without
// waiting, so a caller that tracks its own nesting unlocks once. NORMAL (3) would deadlock on
// Orbis; it fails with EDEADLK here as well. With a timeout, the non-recursive types wait it
// out and fail with ETIMEDOUT.
// Type 0 (no type set: a NULL attribute, or an attribute never given a type) stays recursive.
// This is a known divergence: on Orbis that default is ERRORCHECK (shadPS4 mutex.cpp
// PthreadMutexattrDefault, used by MutexInit for a NULL attribute and by
// posix_pthread_mutexattr_init), and the static adaptive initializer gives ADAPTIVE_NP.
static int gm_relock(GuestMutex *m, const struct timespec *abs) {
  const unsigned t = (unsigned)m->type < RELOCK_TYPES - 1 ? (unsigned)m->type : RELOCK_TYPES - 1;
  atomic_fetch_add_explicit(&g_relocks[t], 1, memory_order_relaxed);
  if (m->type == 1 || m->type == 3 || m->type == 4) {
    if (!abs) return EDEADLK;
    gm_sleep_until(abs);
    return ETIMEDOUT;
  }
  m->count++;
  return 0;
}

static inline void gm_acquired(GuestMutex *m, uint64_t now) {
  m->count = 1;
  m->acq_t = now;
  GM_ADD(m, st_locks, 1);
}

// Bookkeeping when m stops being owned.
static inline void gm_released(GuestMutex *m, uint64_t now) {
  if (g_mstat_detail) GM_ADD(m, st_hold, now - m->acq_t);
}

// ---- Legacy scheme (PS4_MUTEX_LEGACY=1): ownership changes under lk.

// Wait until m is free or owned by me; m->lk held. abs == NULL waits forever.
// t0 is when the caller started waiting for m.
// The caller does not own m (gm_lock handles a relock before taking m->lk).
static int gm_acquire_locked(GuestMutex *m, uint64_t me, const struct timespec *abs, MStat *s, uint64_t t0) {
  uint64_t now = t0;
  if (GM_OWNER(m) != 0) {
    MSTAT_ADD(s, contended, 1);
    if (!t0) t0 = mach_absolute_time();
    while (GM_OWNER(m) != 0) {
      const uint64_t ts = mach_absolute_time();
      int r = 0;
      atomic_fetch_add_explicit(&m->waiters, 1, memory_order_relaxed);
      if (abs) r = pthread_cond_timedwait(&m->cv, &m->lk, abs);
      else pthread_cond_wait(&m->cv, &m->lk);
      atomic_fetch_sub_explicit(&m->waiters, 1, memory_order_relaxed);
      MSTAT_ADD(s, sleeps, 1);
      now = mach_absolute_time();
      if (GM_OWNER(m) == 0 && m->rel_t >= ts) {
        MSTAT_ADD(s, wake, now - m->rel_t);
        MSTAT_ADD(s, wakes, 1);
      }
      if (g_mutex_extra_ticks) {
        pthread_mutex_unlock(&m->lk);
        const uint64_t until = now + g_mutex_extra_ticks;
        while ((now = mach_absolute_time()) < until) {
        }
        gm_lk_lock(m, s);
      }
      if (GM_OWNER(m) != 0) {
        if (r == ETIMEDOUT) return ETIMEDOUT;
        MSTAT_ADD(s, futile, 1);
      }
    }
    now = mach_absolute_time();
    mstat_wait(s, m, now - t0);
  }
  GM_SET_OWNER(m, me);
  gm_acquired(m, now);
  return 0;
}

static int gm_unlock_locked(GuestMutex *m, uint64_t me, uint64_t now) {
  if (GM_OWNER(m) != me) return EPERM;
  if (--m->count == 0) {
    GM_SET_OWNER(m, 0);
    gm_released(m, now);
    if (atomic_load_explicit(&m->waiters, memory_order_relaxed)) m->rel_t = mach_absolute_time();
    pthread_cond_signal(&m->cv);
  }
  return 0;
}

// ---- Atomic scheme (default).

static inline bool gm_cas(GuestMutex *m, uint64_t me, memory_order mo) {
  uint64_t z = 0;
  return atomic_compare_exchange_strong_explicit(&m->owner, &z, me, mo, memory_order_relaxed);
}

// Spins until `until` for m to become free and takes it.
static bool gm_spin(GuestMutex *m, uint64_t me, uint64_t until) {
  do {
    for (int i = 0; i < 32; i++) {
      __asm__ __volatile__("isb" ::: "memory");
      if (GM_OWNER(m) == 0 && gm_cas(m, me, memory_order_acquire)) return true;
    }
  } while (mach_absolute_time() < until);
  return false;
}

// Sleeps on m->cv until m is taken; returns ETIMEDOUT if abs passes first.
static int gm_sleep(GuestMutex *m, uint64_t me, const struct timespec *abs, MStat *s) {
  gm_lk_lock(m, s);
  atomic_fetch_add_explicit(&m->waiters, 1, memory_order_seq_cst);
  int r = 0;
  bool got;
  while (!(got = gm_cas(m, me, memory_order_seq_cst))) {
    if (r == ETIMEDOUT) break;
    const uint64_t ts = mach_absolute_time();
    if (abs) r = pthread_cond_timedwait(&m->cv, &m->lk, abs);
    else pthread_cond_wait(&m->cv, &m->lk);
    MSTAT_ADD(s, sleeps, 1);
    if (GM_OWNER(m) != 0) {
      MSTAT_ADD(s, futile, 1);
    } else if (m->rel_t >= ts) {
      MSTAT_ADD(s, wake, mach_absolute_time() - m->rel_t);
      MSTAT_ADD(s, wakes, 1);
    }
  }
  atomic_fetch_sub_explicit(&m->waiters, 1, memory_order_relaxed);
  pthread_mutex_unlock(&m->lk);
  return got ? 0 : ETIMEDOUT;
}

// Clears the owner word and wakes a sleeping waiter, if any.
static inline void gm_release(GuestMutex *m) {
  atomic_store_explicit(&m->owner, 0, memory_order_seq_cst);
  if (atomic_load_explicit(&m->waiters, memory_order_seq_cst)) {
    pthread_mutex_lock(&m->lk);
    m->rel_t = mach_absolute_time();
    pthread_cond_signal(&m->cv);
    pthread_mutex_unlock(&m->lk);
  }
}

// ---- Entry points used by the shims.

static int gm_lock(GuestMutex *m, uint64_t me, const struct timespec *abs, MStat *s, uint64_t t0) {
  // Only this thread makes m owned by it or not, so the check needs no lock, and a timed
  // relock waits without holding m->lk.
  uint64_t o = GM_OWNER(m);
  if (o == me) return gm_relock(m, abs);
  if (g_mutex_legacy) {
    gm_lk_lock(m, s);
    int r = gm_acquire_locked(m, me, abs, s, t0);
    pthread_mutex_unlock(&m->lk);
    return r;
  }
  if (g_mpoll_ns) {
    const uint64_t pm = (uint64_t)(uintptr_t)m;
    bool park = ps4_mpoll_on_lock(&tl_mpoll, &g_mpoll_cfg, pm, mach_absolute_time());
    if (!park && atomic_load_explicit(&m->poll.parked, memory_order_relaxed)) {
      ps4_mpoll_on_contended(&tl_mpoll, &g_mpoll_cfg, pm); // other pollers parked: do not spin alone
      park = tl_mpoll.armed;
    }
    if (park) {
      if (!ps4_mpoll_park(&m->poll, g_mpoll_ns)) MSTAT_ADD(s, poll_timeouts, 1);
      MSTAT_ADD(s, poll_sleeps, 1);
      o = GM_OWNER(m);
    }
  }
  if (__builtin_expect(o == 0, 1) && gm_cas(m, me, memory_order_acquire)) {
    gm_acquired(m, t0);
    return 0;
  }
  if (g_mpoll_ns) ps4_mpoll_on_contended(&tl_mpoll, &g_mpoll_cfg, (uint64_t)(uintptr_t)m);
  MSTAT_ADD(s, contended, 1);
  const uint64_t ts = mach_absolute_time();
  if (g_mutex_spin_ticks && m->protocol == 0 && gm_spin(m, me, ts + g_mutex_spin_ticks)) {
    MSTAT_ADD(s, spun, 1);
  } else if (gm_sleep(m, me, abs, s) == ETIMEDOUT) {
    return ETIMEDOUT;
  }
  const uint64_t now = mach_absolute_time();
  gm_acquired(m, now);
  mstat_wait(s, m, now - ts);
  return 0;
}

static int gm_trylock(GuestMutex *m, uint64_t me, MStat *s, uint64_t t0) {
  int r;
  // PS4_MUTEX_POLL_US: a trylock is counted like a lock (so its unlock knows whether it polls), never parks
  if (g_mpoll_ns) (void)ps4_mpoll_on_lock(&tl_mpoll, &g_mpoll_cfg, (uint64_t)(uintptr_t)m, mach_absolute_time());
  if (g_mutex_legacy) gm_lk_lock(m, s);
  const uint64_t o = GM_OWNER(m);
  if (o == me) {
    r = gm_relock(m, NULL);
    if (r == EDEADLK) r = EBUSY;
  } else if (o != 0) {
    r = EBUSY;
  } else if (g_mutex_legacy) {
    GM_SET_OWNER(m, me);
    gm_acquired(m, t0);
    r = 0;
  } else if (gm_cas(m, me, memory_order_acquire)) {
    gm_acquired(m, t0);
    r = 0;
  } else {
    r = EBUSY;
  }
  if (g_mutex_legacy) pthread_mutex_unlock(&m->lk);
  return r;
}

static int gm_unlock(GuestMutex *m, uint64_t me, MStat *s, uint64_t t0) {
  if (g_mutex_legacy) {
    gm_lk_lock(m, s);
    int r = gm_unlock_locked(m, me, t0);
    pthread_mutex_unlock(&m->lk);
    return r;
  }
  if (GM_OWNER(m) != me) return EPERM;
  if (--m->count == 0) {
    gm_released(m, t0);
    gm_release(m);
    if (g_mpoll_ns) {
      if (ps4_mpoll_should_wake(&tl_mpoll, atomic_load_explicit(&m->poll.parked, memory_order_seq_cst))) {
        ps4_mpoll_wake(&m->poll);
        MSTAT_ADD(s, poll_wakes, 1);
      }
      ps4_mpoll_on_unlock(&tl_mpoll, (uint64_t)(uintptr_t)m, mach_absolute_time());
    }
  }
  return 0;
}

static void abs_from_usec(struct timespec *ts, uint64_t usec) {
  clock_gettime(CLOCK_REALTIME, ts);
  ts->tv_sec += (time_t)(usec / 1000000ULL);
  ts->tv_nsec += (long)((usec % 1000000ULL) * 1000ULL);
  if (ts->tv_nsec >= 1000000000L) {
    ts->tv_sec += 1;
    ts->tv_nsec -= 1000000000L;
  }
}

static GuestMutex *mutex_create(GuestContext *ctx, uint64_t addr, int type, int protocol, const char *name) {
  const uint64_t h = sync_handle(ctx, addr, 1);
  GuestMutex *m = get_host_mutex_with_type(h, type);
  *(uint32_t *)(ctx->mem_base + h + SYNC_OBJ_MUTEX_FLAGS) = (uint32_t)type & 0xff;
  m->protocol = protocol;
  if (name) {
    snprintf(m->name, sizeof m->name, "%s", name);
  } else {
    static _Atomic int mutex_id;
    snprintf(m->name, sizeof m->name, "Mutex%d", atomic_fetch_add(&mutex_id, 1));
  }
  return m;
}

int ps4_guest_mutex_init(GuestContext *ctx, uint64_t addr, int type) {
  if (!addr) return EINVAL;
  (void)mutex_create(ctx, addr, type, 0, NULL);
  return 0;
}

// ---- Mutex attributes. The guest's ScePthreadMutexattr variable holds the attribute itself
// (shadPS4 PthreadMutexAttr: type, protocol, ceiling) rather than a pointer to it: the type in
// bits 0-31, the protocol in bits 32-39 and the priority ceiling in bits 40-55, with
// MATTR_VALID set by pthread_mutexattr_init and cleared by destroy (shadPS4's NULL attribute).
#define MATTR_VALID (1ull << 63)
#define MATTR_TYPE(v) ((int)(uint32_t)(v))
#define MATTR_PROTOCOL(v) ((int)(((v) >> 32) & 0xff))
#define MATTR_CEILING(v) ((int)(((v) >> 40) & 0xffff))
#define MUTEX_TYPE_MAX 5 // shadPS4 PthreadMutexType::Max
#define MUTEX_PROT_PROTECT 2

static inline uint64_t mattr_pack(int type, int protocol, int ceiling) {
  return MATTR_VALID | (uint32_t)type | ((uint64_t)(protocol & 0xff) << 32) | ((uint64_t)(ceiling & 0xffff) << 40);
}

// The attribute variable at addr; NULL when addr is 0 or the variable holds no attribute.
static uint64_t *mattr_var(GuestContext *ctx, uint64_t addr) {
  uint64_t *var = (uint64_t *)gptr(ctx, addr);
  return var && (*var & MATTR_VALID) ? var : NULL;
}

// shadPS4 MutexInit: a NULL attribute (or a variable holding none) gives the default mutex; an
// attribute with an unknown type or protocol is EINVAL.
static int mutex_init(GuestContext *ctx, uint64_t mtx_addr, uint64_t attr_addr, const char *name) {
  int type = 0, protocol = 0;
  const uint64_t *attr = (const uint64_t *)gptr(ctx, attr_addr);
  if (attr && *attr) {
    type = MATTR_TYPE(*attr);
    protocol = MATTR_PROTOCOL(*attr);
    if (type < 0 || type >= MUTEX_TYPE_MAX || protocol > MUTEX_PROT_PROTECT) return EINVAL;
  }
  if (!mtx_addr) return EINVAL;
  (void)mutex_create(ctx, mtx_addr, type, protocol, name);
  return 0;
}

void shim_pthread_mutex_init(GuestContext *ctx) { RET_POSIX(mutex_init(ctx, ctx->rdi, ctx->rsi, NULL)); }

// scePthreadMutexInitForInternalLibc is shadPS4 ORBIS(posix_pthread_mutex_init).
void shim_scePthreadMutexInitForInternalLibc(GuestContext *ctx) {
  RET_ORBIS(mutex_init(ctx, ctx->rdi, ctx->rsi, NULL));
}

// scePthreadMutexInit(mutex, attr, name)
void shim_scePthreadMutexInit(GuestContext *ctx) {
  const char *name = ctx->rdx && ctx->rdx < ctx->mem_size ? (const char *)(ctx->mem_base + ctx->rdx) : NULL;
  RET_ORBIS(mutex_init(ctx, ctx->rdi, ctx->rsi, name));
}

// One lock-family call on the mutex named by ctx->rdi; with PS4_MUTEX_STATS
// it times the lookup and the whole call.
typedef struct GmCall {
  MStat *s;
  uint64_t t0, t1;
} GmCall;

static inline GuestMutex *gm_call_begin_at(GuestContext *ctx, uint64_t addr, GmCall *c) {
  c->s = mstat_slot();
  c->t0 = mstat_now();
  GuestMutex *m = gm_lookup(ctx, addr);
  c->t1 = mstat_now();
  return m;
}

static inline GuestMutex *gm_call_begin(GuestContext *ctx, GmCall *c) {
  return gm_call_begin_at(ctx, ctx->rdi, c);
}

static inline void gm_call_end(const GmCall *c) {
  if (!g_mstat_detail) return;
  MSTAT_ADD(c->s, lookup, c->t1 - c->t0);
  MSTAT_ADD(c->s, shim, mach_absolute_time() - c->t0);
}

int ps4_guest_mutex_lock(GuestContext *ctx, uint64_t addr) {
  if (!addr) return EINVAL;
  GmCall c;
  GuestMutex *m = gm_call_begin_at(ctx, addr, &c);
  const int r = gm_lock(m, guest_owner_id(ctx), NULL, c.s, c.t1);
  MSTAT_ADD(c.s, locks, 1);
  gm_call_end(&c);
  return r;
}

int ps4_guest_mutex_trylock(GuestContext *ctx, uint64_t addr) {
  if (!addr) return EINVAL;
  GmCall c;
  GuestMutex *m = gm_call_begin_at(ctx, addr, &c);
  const int r = gm_trylock(m, guest_owner_id(ctx), c.s, c.t1);
  MSTAT_ADD(c.s, trylocks, 1);
  gm_call_end(&c);
  return r;
}

int ps4_guest_mutex_unlock(GuestContext *ctx, uint64_t addr) {
  if (!addr) return EINVAL;
  GmCall c;
  GuestMutex *m = gm_call_begin_at(ctx, addr, &c);
  const int r = gm_unlock(m, guest_owner_id(ctx), c.s, c.t1);
  gm_call_end(&c);
  return r;
}

void shim_pthread_mutex_lock(GuestContext *ctx) {
  GmCall c;
  GuestMutex *m = gm_call_begin(ctx, &c);
  ctx->rax = (uint64_t)gm_lock(m, guest_owner_id(ctx), NULL, c.s, c.t1);
  MSTAT_ADD(c.s, locks, 1);
  gm_call_end(&c);
  SHIM_RETURN();
}

void shim_pthread_mutex_trylock(GuestContext *ctx) {
  GmCall c;
  GuestMutex *m = gm_call_begin(ctx, &c);
  ctx->rax = (uint64_t)gm_trylock(m, guest_owner_id(ctx), c.s, c.t1);
  MSTAT_ADD(c.s, trylocks, 1);
  gm_call_end(&c);
  SHIM_RETURN();
}

void shim_pthread_mutex_timedlock(GuestContext *ctx) {
  uint64_t abstime_addr = ctx->rsi;
  struct timespec ts;
  if (abstime_addr) {
    read_timespec(ctx, abstime_addr, &ts);
    if (bad_timespec(&ts)) RET_POSIX(EINVAL);
  }
  GmCall c;
  GuestMutex *m = gm_call_begin(ctx, &c);
  ctx->rax = (uint64_t)gm_lock(m, guest_owner_id(ctx), abstime_addr ? &ts : NULL, c.s, c.t1);
  MSTAT_ADD(c.s, locks, 1);
  gm_call_end(&c);
  SHIM_RETURN();
}

void shim_pthread_mutex_unlock(GuestContext *ctx) {
  GmCall c;
  GuestMutex *m = gm_call_begin(ctx, &c);
  ctx->rax = (uint64_t)gm_unlock(m, guest_owner_id(ctx), c.s, c.t1);
  gm_call_end(&c);
  SHIM_RETURN();
}

void shim_pthread_mutex_isowned_np(GuestContext *ctx) {
  uint64_t mtx_addr = ctx->rdi;
  if (!mtx_addr) {
    ctx->rax = 0;
    SHIM_RETURN();
  }
  uint64_t v = sync_handle_read(ctx, mtx_addr);
  if (sync_obj_slot(v) < 0) {
    ctx->rax = 0;
    SHIM_RETURN();
  }
  GmCall c;
  GuestMutex *m = gm_call_begin(ctx, &c);
  ctx->rax = (m && GM_OWNER(m) == guest_owner_id(ctx)) ? 1 : 0;
  gm_call_end(&c);
  SHIM_RETURN();
}

int ps4_guest_mutex_destroy(GuestContext *ctx, uint64_t addr) {
  // shadPS4 posix_pthread_mutex_destroy: a locked mutex is EBUSY and stays.
  if (addr && sync_obj_slot(sync_handle_read(ctx, addr)) >= 0) {
    GuestMutex *m = gm_lookup(ctx, addr);
    if (m && GM_OWNER(m) != 0) return EBUSY;
  }
  uint64_t handle = sync_handle_take(ctx, addr);
  const uint64_t id = gm_id(handle);
  GuestMutex *m = NULL;
  pthread_mutex_lock(&g_mutex_map_lock);
  if (id < MTAB_IDS) {
    MtabEntry *page = atomic_load_explicit(&g_mtab[id >> MTAB_PAGE_BITS], memory_order_relaxed);
    if (page) m = atomic_exchange_explicit(&page[id & ((1u << MTAB_PAGE_BITS) - 1)], NULL, memory_order_relaxed);
  } else {
    uint64_t bucket = sync_obj_hash(handle) % MUTEX_MAP_SIZE;
    for (MutexNode **curr = &g_mutex_map[bucket]; *curr; curr = &(*curr)->next) {
      if ((*curr)->guest_addr == handle) {
        MutexNode *to_free = *curr;
        *curr = to_free->next;
        m = to_free->gm;
        free(to_free);
        break;
      }
    }
  }
  if (m) {
    m->next_free = g_mutex_free;
    g_mutex_free = m;
  }
  pthread_mutex_unlock(&g_mutex_map_lock);
  sync_obj_free(handle);
  return 0;
}

void shim_pthread_mutex_destroy(GuestContext *ctx) {
  ctx->rax = (uint64_t)ps4_guest_mutex_destroy(ctx, ctx->rdi);
  SHIM_RETURN();
}

void ps4_sync_print_stats(int frames) {
  if (!g_mticks_per_us || frames <= 0) return;
  const double tpu = g_mticks_per_us, fr = frames;
  uint64_t locks = 0, trylocks = 0, cont = 0, spun = 0, sleeps = 0, futile = 0, cwaits = 0;
  uint64_t wait = 0, wake = 0, wakes = 0, lookup = 0, shim = 0, lk = 0, lk_cont = 0, poll_sleeps = 0;
  uint64_t poll_timeouts = 0, poll_wakes = 0;
  uint64_t hist[MSTAT_BUCKETS] = {0};
  struct {
    const char *name;
    uint64_t wait, cont;
  } top[6] = {{0}};
  pthread_mutex_lock(&g_mstat_lock);
  const int used = g_mstat_used;
  pthread_mutex_unlock(&g_mstat_lock);
  for (int i = 0; i < used; i++) {
    MStat *s = &g_mstat[i];
    locks += atomic_exchange(&s->locks, 0);
    trylocks += atomic_exchange(&s->trylocks, 0);
    const uint64_t c = atomic_exchange(&s->contended, 0);
    cont += c;
    spun += atomic_exchange(&s->spun, 0);
    sleeps += atomic_exchange(&s->sleeps, 0);
    futile += atomic_exchange(&s->futile, 0);
    cwaits += atomic_exchange(&s->cond_waits, 0);
    const uint64_t w = atomic_exchange(&s->wait, 0);
    wait += w;
    wake += atomic_exchange(&s->wake, 0);
    wakes += atomic_exchange(&s->wakes, 0);
    lookup += atomic_exchange(&s->lookup, 0);
    shim += atomic_exchange(&s->shim, 0);
    lk += atomic_exchange(&s->lk, 0);
    lk_cont += atomic_exchange(&s->lk_cont, 0);
    poll_sleeps += atomic_exchange(&s->poll_sleeps, 0);
    poll_timeouts += atomic_exchange(&s->poll_timeouts, 0);
    poll_wakes += atomic_exchange(&s->poll_wakes, 0);
    for (int b = 0; b < MSTAT_BUCKETS; b++) hist[b] += atomic_exchange(&s->hist[b], 0);
    for (int k = 0; k < 6; k++) {
      if (w <= top[k].wait) continue;
      memmove(&top[k + 1], &top[k], (5 - k) * sizeof top[0]);
      top[k].name = s->name;
      top[k].wait = w;
      top[k].cont = c;
      break;
    }
  }
  int p50 = 0, p95 = 0, p99 = 0;
  if (cont) {
    uint64_t acc = 0;
    p50 = p95 = p99 = -1;
    for (int b = 0; b < MSTAT_BUCKETS; b++) {
      acc += hist[b];
      if (p50 < 0 && acc * 100 >= cont * 50) p50 = b;
      if (p95 < 0 && acc * 100 >= cont * 95) p95 = b;
      if (p99 < 0 && acc * 100 >= cont * 99) p99 = b;
    }
  }
  char detail[160] = "";
  int dn = 0;
  if (g_mstat_detail)
    dn = snprintf(detail, sizeof detail, "; shims %.2f ms (lookup %.2f ms)", shim / tpu / 1000.0 / fr,
                  lookup / tpu / 1000.0 / fr);
  if (g_mpoll_ns && dn >= 0 && dn < (int)sizeof detail)
    snprintf(detail + dn, sizeof detail - dn, "; poll parks %.0f (%.0f timed out), wakes %.0f", poll_sleeps / fr,
             poll_timeouts / fr, poll_wakes / fr);
  fprintf(stderr, "[ps4-mutex] per frame: %.0f locks, %.0f contended (%.0f spun, %.0f sleeps, %.0f futile wakes), "
                  "%.0f trylocks, %.0f cond waits; contended wait total %.2f ms, avg %.1f us p50 %d p95 %d p99 %d%s us; "
                  "wake avg %.1f us; host-lock contention %.2f ms in %.0f%s\n",
          locks / fr, cont / fr, spun / fr, sleeps / fr, futile / fr, trylocks / fr, cwaits / fr,
          wait / tpu / 1000.0 / fr, cont ? wait / tpu / cont : 0.0, p50, p95, p99,
          p99 >= MSTAT_BUCKETS - 1 ? "+" : "", wakes ? wake / tpu / wakes : 0.0, lk / tpu / 1000.0 / fr,
          lk_cont / fr, detail);
  char line[512];
  int n = 0;
  for (int k = 0; k < 6 && top[k].name && top[k].wait; k++)
    n += snprintf(line + n, sizeof line - n, "%s%s %.2f ms/%.0f", k ? ", " : "", top[k].name,
                  top[k].wait / tpu / 1000.0 / fr, top[k].cont / fr);
  if (n) fprintf(stderr, "[ps4-mutex] waiting threads (ms/contended per frame): %s\n", line);
  if (g_mstat_detail) {
    static uint64_t prev[RELOCK_TYPES];
    uint64_t cur[RELOCK_TYPES];
    ps4_sync_relocks_by_type(cur);
    fprintf(stderr, "[ps4-mutex] relocks by the owner per frame: type 0 (none set) %.1f, 1 ERRORCHECK %.1f, "
                    "2 RECURSIVE %.1f, 3 NORMAL %.1f, 4 ADAPTIVE_NP %.1f, other %.1f\n",
            (cur[0] - prev[0]) / fr, (cur[1] - prev[1]) / fr, (cur[2] - prev[2]) / fr, (cur[3] - prev[3]) / fr,
            (cur[4] - prev[4]) / fr, (cur[5] - prev[5]) / fr);
    memcpy(prev, cur, sizeof prev);
  }

  // Busiest mutexes by contended wait.
  struct {
    uint64_t var, locks, cont, wait, hold;
  } mt[4] = {{0}};
  pthread_mutex_lock(&g_mutex_map_lock);
  for (GuestMutex *m = g_mutex_all; m; m = m->next_all) {
    const uint64_t l = __atomic_exchange_n(&m->st_locks, 0, __ATOMIC_RELAXED);
    const uint64_t c = __atomic_exchange_n(&m->st_cont, 0, __ATOMIC_RELAXED);
    const uint64_t w = __atomic_exchange_n(&m->st_wait, 0, __ATOMIC_RELAXED);
    const uint64_t h = __atomic_exchange_n(&m->st_hold, 0, __ATOMIC_RELAXED);
    for (int k = 0; k < 4; k++) {
      if (w <= mt[k].wait) continue;
      memmove(&mt[k + 1], &mt[k], (3 - k) * sizeof mt[0]);
      mt[k].var = __atomic_load_n(&m->var, __ATOMIC_RELAXED);
      mt[k].locks = l;
      mt[k].cont = c;
      mt[k].wait = w;
      mt[k].hold = h;
      break;
    }
  }
  pthread_mutex_unlock(&g_mutex_map_lock);
  n = 0;
  for (int k = 0; k < 4 && mt[k].wait; k++) {
    n += snprintf(line + n, sizeof line - n, "%s0x%llx %.0f locks %.0f contended %.2f ms wait", k ? "; " : "",
                  (unsigned long long)mt[k].var, mt[k].locks / fr, mt[k].cont / fr, mt[k].wait / tpu / 1000.0 / fr);
    if (g_mstat_detail)
      n += snprintf(line + n, sizeof line - n, ", hold %.2f ms (avg %.2f us)", mt[k].hold / tpu / 1000.0 / fr,
                    mt[k].locks ? mt[k].hold / tpu / mt[k].locks : 0.0);
  }
  if (n) fprintf(stderr, "[ps4-mutex] top mutexes per frame: %s\n", line);
}

// A shim pair: pthread_<posix> returns impl's errno, scePthread<sce> the Orbis error.
#define SYNC_SHIMS(posix, sce, impl)                                                               \
  void shim_pthread_##posix(GuestContext *ctx) { RET_POSIX(impl(ctx)); }                           \
  void shim_scePthread##sce(GuestContext *ctx) { RET_ORBIS(impl(ctx)); }

// The attribute starts with type 0, which gm_relock keeps recursive; on Orbis a fresh
// attribute is ERRORCHECK (a known divergence, see gm_relock).
static int mattr_init(GuestContext *ctx) {
  uint64_t *var = (uint64_t *)gptr(ctx, ctx->rdi);
  if (!var) return EINVAL;
  *var = mattr_pack(0, 0, 0);
  return 0;
}
SYNC_SHIMS(mutexattr_init, MutexattrInit, mattr_init)

// scePthreadMutexattrInitForInternalLibc is shadPS4 ORBIS(posix_pthread_mutexattr_init) too.
void shim_scePthreadMutexattrInitForInternalLibc(GuestContext *ctx) { RET_ORBIS(mattr_init(ctx)); }

static int mattr_destroy(GuestContext *ctx) {
  uint64_t *var = mattr_var(ctx, ctx->rdi);
  if (!var) return EINVAL;
  *var = 0;
  return 0;
}
SYNC_SHIMS(mutexattr_destroy, MutexattrDestroy, mattr_destroy)

static int mattr_settype(GuestContext *ctx) {
  uint64_t *var = mattr_var(ctx, ctx->rdi);
  const int type = (int)ctx->rsi;
  if (!var || type < 1 || type >= MUTEX_TYPE_MAX) return EINVAL;
  *var = mattr_pack(type, MATTR_PROTOCOL(*var), MATTR_CEILING(*var));
  return 0;
}
SYNC_SHIMS(mutexattr_settype, MutexattrSettype, mattr_settype)

// Type 0 (none set) is reported as ERRORCHECK, the Orbis default it stands for.
static int mattr_gettype(GuestContext *ctx) {
  const uint64_t *var = mattr_var(ctx, ctx->rdi);
  int32_t *out = (int32_t *)gptr(ctx, ctx->rsi);
  if (!var || !out || MATTR_TYPE(*var) >= MUTEX_TYPE_MAX) return EINVAL;
  *out = MATTR_TYPE(*var) ? MATTR_TYPE(*var) : 1;
  return 0;
}
SYNC_SHIMS(mutexattr_gettype, MutexattrGettype, mattr_gettype)

// pthread_mutexattr_setkind_np(attr, kind) sets any kind; a missing attribute sets the guest
// errno and returns -1.
static int mattr_setkind(GuestContext *ctx) {
  uint64_t *var = mattr_var(ctx, ctx->rdi);
  if (!var) {
    set_guest_errno(ctx, EINVAL);
    return -1;
  }
  *var = mattr_pack((int)ctx->rsi, MATTR_PROTOCOL(*var), MATTR_CEILING(*var));
  return 0;
}
SYNC_SHIMS(mutexattr_setkind_np, MutexattrSetkind, mattr_setkind)

// pthread_mutexattr_getkind_np(attr) takes the attribute itself and returns its kind.
static int mattr_getkind(GuestContext *ctx) {
  if (!(ctx->rdi & MATTR_VALID)) {
    set_guest_errno(ctx, EINVAL);
    return -1;
  }
  return MATTR_TYPE(ctx->rdi) ? MATTR_TYPE(ctx->rdi) : 1;
}
SYNC_SHIMS(mutexattr_getkind_np, MutexattrGetkind, mattr_getkind)

// A new protocol also sets the ceiling to ORBIS_KERNEL_PRIO_RR_HIGHEST.
static int mattr_setprotocol(GuestContext *ctx) {
  uint64_t *var = mattr_var(ctx, ctx->rdi);
  const int protocol = (int)ctx->rsi;
  if (!var || protocol < 0 || protocol > MUTEX_PROT_PROTECT) return EINVAL;
  *var = mattr_pack(MATTR_TYPE(*var), protocol, PS4_PRIO_FIFO_HIGHEST);
  return 0;
}
SYNC_SHIMS(mutexattr_setprotocol, MutexattrSetprotocol, mattr_setprotocol)

static int mattr_getprotocol(GuestContext *ctx) {
  const uint64_t *var = mattr_var(ctx, ctx->rdi);
  int32_t *out = (int32_t *)gptr(ctx, ctx->rsi);
  if (!var || !out) return EINVAL;
  *out = MATTR_PROTOCOL(*var);
  return 0;
}
SYNC_SHIMS(mutexattr_getprotocol, MutexattrGetprotocol, mattr_getprotocol)

// The ceiling only applies to a PTHREAD_PRIO_PROTECT attribute, within the FIFO priorities.
static int mattr_setprioceiling(GuestContext *ctx) {
  uint64_t *var = mattr_var(ctx, ctx->rdi);
  const int ceiling = (int)ctx->rsi;
  if (!var || MATTR_PROTOCOL(*var) != MUTEX_PROT_PROTECT || ceiling > PS4_PRIO_FIFO_HIGHEST ||
      ceiling < PS4_PRIO_FIFO_LOWEST) {
    return EINVAL;
  }
  *var = mattr_pack(MATTR_TYPE(*var), MATTR_PROTOCOL(*var), ceiling);
  return 0;
}
SYNC_SHIMS(mutexattr_setprioceiling, MutexattrSetprioceiling, mattr_setprioceiling)

static int mattr_getprioceiling(GuestContext *ctx) {
  const uint64_t *var = mattr_var(ctx, ctx->rdi);
  int32_t *out = (int32_t *)gptr(ctx, ctx->rsi);
  if (!var || !out || MATTR_PROTOCOL(*var) != MUTEX_PROT_PROTECT) return EINVAL;
  *out = MATTR_CEILING(*var);
  return 0;
}
SYNC_SHIMS(mutexattr_getprioceiling, MutexattrGetprioceiling, mattr_getprioceiling)

// Only PTHREAD_PROCESS_PRIVATE (0) is supported.
static int mattr_setpshared(GuestContext *ctx) {
  return mattr_var(ctx, ctx->rdi) && ctx->rsi == 0 ? 0 : EINVAL;
}
SYNC_SHIMS(mutexattr_setpshared, MutexattrSetpshared, mattr_setpshared)

static int mattr_getpshared(GuestContext *ctx) {
  int32_t *out = (int32_t *)gptr(ctx, ctx->rsi);
  if (!mattr_var(ctx, ctx->rdi) || !out) return EINVAL;
  *out = 0;
  return 0;
}
SYNC_SHIMS(mutexattr_getpshared, MutexattrGetpshared, mattr_getpshared)

// ---- Per-mutex settings (shadPS4 posix_pthread_mutex_{get,set}{spin,yield}loops_np,
// posix_pthread_mutex_setname_np). The variable is initialized first if it holds none.

static int mutex_getspinloops(GuestContext *ctx) {
  int32_t *out = (int32_t *)gptr(ctx, ctx->rsi);
  if (!ctx->rdi || !out) return EINVAL;
  *out = gm_lookup(ctx, ctx->rdi)->spinloops;
  return 0;
}
SYNC_SHIMS(mutex_getspinloops_np, MutexGetspinloops, mutex_getspinloops)

static int mutex_setspinloops(GuestContext *ctx) {
  if (!ctx->rdi) return EINVAL;
  gm_lookup(ctx, ctx->rdi)->spinloops = (int)ctx->rsi;
  return 0;
}
SYNC_SHIMS(mutex_setspinloops_np, MutexSetspinloops, mutex_setspinloops)

static int mutex_getyieldloops(GuestContext *ctx) {
  int32_t *out = (int32_t *)gptr(ctx, ctx->rsi);
  if (!ctx->rdi || !out) return EINVAL;
  *out = gm_lookup(ctx, ctx->rdi)->yieldloops;
  return 0;
}
SYNC_SHIMS(mutex_getyieldloops_np, MutexGetyieldloops, mutex_getyieldloops)

static int mutex_setyieldloops(GuestContext *ctx) {
  if (!ctx->rdi) return EINVAL;
  gm_lookup(ctx, ctx->rdi)->yieldloops = (int)ctx->rsi;
  return 0;
}
SYNC_SHIMS(mutex_setyieldloops_np, MutexSetyieldloops, mutex_setyieldloops)

// pthread_mutex_setname_np(mutex, name): a NULL name is "SceNoNameMutex"; a variable without a
// mutex is left alone.
void shim_pthread_mutex_setname_np(GuestContext *ctx) {
  const char *name = ctx->rsi && ctx->rsi < ctx->mem_size ? (const char *)(ctx->mem_base + ctx->rsi) : NULL;
  if (ctx->rdi && sync_obj_slot(sync_handle_read(ctx, ctx->rdi)) >= 0) {
    snprintf(gm_lookup(ctx, ctx->rdi)->name, sizeof(((GuestMutex *)0)->name), "%s", name ? name : "SceNoNameMutex");
  }
  RET_POSIX(0);
}

// pthread_mutex_reltimedlock_np(mutex, usec) and scePthreadMutexTimedlock: a lock that waits
// at most usec microseconds (shadPS4 Lock(THR_RELTIME, usec)); 0 only tries, and fails with
// ETIMEDOUT like a wait that ran out.
static int mutex_reltimedlock(GuestContext *ctx) {
  const uint64_t usec = ctx->rsi;
  GmCall c;
  GuestMutex *m = gm_call_begin(ctx, &c);
  int r;
  if (usec == 0) {
    r = gm_trylock(m, guest_owner_id(ctx), c.s, c.t1);
    if (r == EBUSY) r = ETIMEDOUT;
    MSTAT_ADD(c.s, trylocks, 1);
  } else {
    struct timespec ts;
    abs_from_usec(&ts, usec);
    r = gm_lock(m, guest_owner_id(ctx), &ts, c.s, c.t1);
    MSTAT_ADD(c.s, locks, 1);
  }
  gm_call_end(&c);
  return r;
}

void shim_pthread_mutex_reltimedlock_np(GuestContext *ctx) { RET_POSIX(mutex_reltimedlock(ctx)); }

void shim_scePthreadMutexTimedlock(GuestContext *ctx) { RET_ORBIS(mutex_reltimedlock(ctx)); }

// Condition variables
#define COND_MAP_SIZE 1024
typedef struct CondNode {
  uint64_t guest_addr;
  pthread_cond_t host_cond;
  _Atomic(GuestMutex *) m; // mutex of the latest wait (see gm_cond_wait)
  struct CondNode *next;
} CondNode;

static CondNode *g_cond_map[COND_MAP_SIZE] = {0};
static pthread_mutex_t g_cond_map_lock = PTHREAD_MUTEX_INITIALIZER;

static CondNode *get_host_cond(uint64_t guest_addr) {
  uint64_t bucket = sync_obj_hash(guest_addr) % COND_MAP_SIZE;
  pthread_mutex_lock(&g_cond_map_lock);
  CondNode *curr = g_cond_map[bucket];
  while (curr) {
    if (curr->guest_addr == guest_addr) {
      pthread_mutex_unlock(&g_cond_map_lock);
      return curr;
    }
    curr = curr->next;
  }
  CondNode *node = (CondNode *)calloc(1, sizeof(CondNode));
  node->guest_addr = guest_addr;
  pthread_cond_init(&node->host_cond, NULL);
  node->next = g_cond_map[bucket];
  g_cond_map[bucket] = node;
  pthread_mutex_unlock(&g_cond_map_lock);
  return node;
}

// Release m fully, wait on cn, then reacquire with the saved recursion depth.
// The waiter holds m->lk from before it gives up m until it sleeps on the
// condvar. With atomic mutexes the next owner can take m without lk, so a
// signal takes the lk of the mutex last used with the condvar (cn->m): a
// wake-up sent after the next owner took m cannot slip in before we sleep.
// A cancellation point (shadPS4 PthreadCond::Wait): a pending cancel ends the thread with m
// locked again, before or after the wait.
static int gm_cond_wait(GuestMutex *m, CondNode *cn, uint64_t me, const struct timespec *abs) {
  MStat *s = mstat_slot();
  MSTAT_ADD(s, cond_waits, 1);
  if (GM_OWNER(m) != me) return EPERM;
  ps4_thread_testcancel();
  RecompThread *self = recomp_get_current_thread();
  const uint32_t depth = m->count;
  gm_lk_lock(m, s);
  atomic_store_explicit(&cn->m, m, memory_order_relaxed);
  if (ps4_thread_cancel_wait_begin(self, &m->lk, &cn->host_cond)) {
    pthread_mutex_unlock(&m->lk);
    ps4_thread_testcancel();
    return 0;
  }
  m->count = 0;
  gm_released(m, mstat_now());
  tl_mpoll.m = 0; // a wait is not a poll
  if (g_mutex_legacy) {
    GM_SET_OWNER(m, 0);
    pthread_cond_signal(&m->cv);
  } else {
    atomic_store_explicit(&m->owner, 0, memory_order_seq_cst);
    if (atomic_load_explicit(&m->waiters, memory_order_seq_cst)) {
      m->rel_t = mach_absolute_time();
      pthread_cond_signal(&m->cv);
    }
  }
  int r = abs ? pthread_cond_timedwait(&cn->host_cond, &m->lk, abs) : pthread_cond_wait(&cn->host_cond, &m->lk);
  ps4_thread_cancel_wait_end(self);
  atomic_fetch_add_explicit(&m->waiters, 1, memory_order_seq_cst);
  if (g_mutex_legacy) {
    while (GM_OWNER(m) != 0) pthread_cond_wait(&m->cv, &m->lk);
    GM_SET_OWNER(m, me);
  } else {
    while (!gm_cas(m, me, memory_order_seq_cst)) pthread_cond_wait(&m->cv, &m->lk);
  }
  atomic_fetch_sub_explicit(&m->waiters, 1, memory_order_relaxed);
  m->count = depth;
  m->acq_t = mstat_now();
  pthread_mutex_unlock(&m->lk);
  ps4_thread_testcancel();
  return r;
}

static int gc_signal(CondNode *cn, bool all) {
  GuestMutex *m = g_mutex_legacy ? NULL : atomic_load_explicit(&cn->m, memory_order_acquire);
  if (m) pthread_mutex_lock(&m->lk);
  int r = all ? pthread_cond_broadcast(&cn->host_cond) : pthread_cond_signal(&cn->host_cond);
  if (m) pthread_mutex_unlock(&m->lk);
  return r;
}

// The guest object of a condition keeps its clock where FreeBSD's struct ucond has c_clockid.
#define SYNC_OBJ_COND_CLOCK 0x08
#define CLOCK_ID_REALTIME 0

// ---- Condition attributes: the ScePthreadCondattr variable holds the attribute itself (shadPS4
// PthreadCondAttr: the clock in bits 0-31; process-shared is always 0) with CATTR_VALID set by
// pthread_condattr_init and cleared by destroy.
#define CATTR_VALID (1ull << 63)

static uint64_t *cattr_var(GuestContext *ctx, uint64_t addr) {
  uint64_t *var = (uint64_t *)gptr(ctx, addr);
  return var && (*var & CATTR_VALID) ? var : NULL;
}

static int cattr_init(GuestContext *ctx) {
  uint64_t *var = (uint64_t *)gptr(ctx, ctx->rdi);
  if (!var) return EINVAL;
  *var = CATTR_VALID | CLOCK_ID_REALTIME;
  return 0;
}
SYNC_SHIMS(condattr_init, CondattrInit, cattr_init)

static int cattr_destroy(GuestContext *ctx) {
  uint64_t *var = cattr_var(ctx, ctx->rdi);
  if (!var) return EINVAL;
  *var = 0;
  return 0;
}
SYNC_SHIMS(condattr_destroy, CondattrDestroy, cattr_destroy)

static int cattr_getclock(GuestContext *ctx) {
  const uint64_t *var = cattr_var(ctx, ctx->rdi);
  int32_t *out = (int32_t *)gptr(ctx, ctx->rsi);
  if (!var || !out) return EINVAL;
  *out = (int32_t)(uint32_t)*var;
  return 0;
}
SYNC_SHIMS(condattr_getclock, CondattrGetclock, cattr_getclock)

// Realtime, virtual, profiling and monotonic clocks (Orbis ids 0, 1, 2, 4).
static int cattr_setclock(GuestContext *ctx) {
  uint64_t *var = cattr_var(ctx, ctx->rdi);
  const uint32_t clock = (uint32_t)ctx->rsi;
  if (!var) return EINVAL;
  if (clock != 0 && clock != 1 && clock != 2 && clock != 4) return EINVAL;
  *var = CATTR_VALID | clock;
  return 0;
}
SYNC_SHIMS(condattr_setclock, CondattrSetclock, cattr_setclock)

static int cattr_getpshared(GuestContext *ctx) {
  int32_t *out = (int32_t *)gptr(ctx, ctx->rsi);
  if (!cattr_var(ctx, ctx->rdi) || !out) return EINVAL;
  *out = 0;
  return 0;
}
SYNC_SHIMS(condattr_getpshared, CondattrGetpshared, cattr_getpshared)

static int cattr_setpshared(GuestContext *ctx) {
  if (!cattr_var(ctx, ctx->rdi)) return EINVAL;
  return ctx->rsi != 0 ? EINVAL : 0;
}
SYNC_SHIMS(condattr_setpshared, CondattrSetpshared, cattr_setpshared)

// ---- Condition variables.

// shadPS4 CondInit: the clock comes from the attribute (CLOCK_REALTIME without one).
static int cond_init(GuestContext *ctx, uint64_t addr, uint64_t attr_addr) {
  if (!addr) return EINVAL;
  const uint64_t *attr = (const uint64_t *)gptr(ctx, attr_addr);
  const uint32_t clock = attr && (*attr & CATTR_VALID) ? (uint32_t)*attr : CLOCK_ID_REALTIME;
  const uint64_t h = sync_handle(ctx, addr, 1);
  (void)get_host_cond(h);
  *(uint32_t *)(ctx->mem_base + h + SYNC_OBJ_COND_CLOCK) = clock;
  return 0;
}

int ps4_guest_cond_init(GuestContext *ctx, uint64_t addr) { return cond_init(ctx, addr, 0); }

int ps4_guest_cond_signal(GuestContext *ctx, uint64_t addr) {
  if (!addr) return EINVAL;
  return gc_signal(get_host_cond(sync_handle(ctx, addr, 0)), false);
}

int ps4_guest_cond_wait(GuestContext *ctx, uint64_t cond_addr, uint64_t mutex_addr, uint64_t usec) {
  if (!cond_addr || !mutex_addr) return EINVAL;
  CondNode *c = get_host_cond(sync_handle(ctx, cond_addr, 0));
  GuestMutex *m = get_host_mutex(sync_handle(ctx, mutex_addr, 0));
  if (usec == 0) return gm_cond_wait(m, c, guest_owner_id(ctx), NULL);
  struct timespec ts;
  abs_from_usec(&ts, usec);
  return gm_cond_wait(m, c, guest_owner_id(ctx), &ts);
}

void shim_pthread_cond_init(GuestContext *ctx) { RET_POSIX(cond_init(ctx, ctx->rdi, ctx->rsi)); }

// scePthreadCondInit(cond, attr, name)
void shim_scePthreadCondInit(GuestContext *ctx) { RET_ORBIS(cond_init(ctx, ctx->rdi, ctx->rsi)); }

// pthread_cond_setname_np(cond, name): only a NULL name is an error.
void shim_pthread_cond_setname_np(GuestContext *ctx) { RET_POSIX(ctx->rsi ? 0 : EINVAL); }

static int cond_wait(GuestContext *ctx) {
  CondNode *c = get_host_cond(sync_handle(ctx, ctx->rdi, 0));
  GuestMutex *m = get_host_mutex(sync_handle(ctx, ctx->rsi, 0));
  return gm_cond_wait(m, c, guest_owner_id(ctx), NULL);
}
SYNC_SHIMS(cond_wait, CondWait, cond_wait)

// abs on the condition's clock as the CLOCK_REALTIME deadline pthread_cond_timedwait takes
// (shadPS4 Pthread::Sleep measures the wait on that clock).
static void cond_deadline(GuestContext *ctx, uint64_t handle, const struct timespec *abs, struct timespec *out) {
  const uint32_t clock = handle ? *(const uint32_t *)(ctx->mem_base + handle + SYNC_OBJ_COND_CLOCK) : 0;
  OrbisKernelTimespec now;
  if (clock == CLOCK_ID_REALTIME || sceKernelClockGettime(clock, &now) != 0) {
    *out = *abs;
    return;
  }
  int64_t rel = (int64_t)(abs->tv_sec - now.tv_sec) * 1000000000 + (abs->tv_nsec - now.tv_nsec);
  if (rel < 0) rel = 0;
  clock_gettime(CLOCK_REALTIME, out);
  rel += out->tv_nsec;
  out->tv_sec += (time_t)(rel / 1000000000);
  out->tv_nsec = (long)(rel % 1000000000);
}

// pthread_cond_timedwait(cond, mutex, abstime): abstime on the condition's clock.
void shim_pthread_cond_timedwait(GuestContext *ctx) {
  struct timespec abs, deadline;
  if (!ctx->rdx) RET_POSIX(EINVAL);
  read_timespec(ctx, ctx->rdx, &abs);
  if (bad_timespec(&abs)) RET_POSIX(EINVAL);
  const uint64_t h = sync_handle(ctx, ctx->rdi, 0);
  CondNode *c = get_host_cond(h);
  GuestMutex *m = get_host_mutex(sync_handle(ctx, ctx->rsi, 0));
  cond_deadline(ctx, h, &abs, &deadline);
  RET_POSIX(gm_cond_wait(m, c, guest_owner_id(ctx), &deadline));
}

// pthread_cond_reltimedwait_np(cond, mutex, usec) and scePthreadCondTimedwait: a wait of at
// most usec microseconds.
static int cond_reltimedwait(GuestContext *ctx) {
  CondNode *c = get_host_cond(sync_handle(ctx, ctx->rdi, 0));
  GuestMutex *m = get_host_mutex(sync_handle(ctx, ctx->rsi, 0));
  struct timespec ts;
  abs_from_usec(&ts, ctx->rdx);
  return gm_cond_wait(m, c, guest_owner_id(ctx), &ts);
}
SYNC_SHIMS(cond_reltimedwait_np, CondTimedwait, cond_reltimedwait)

static int cond_signal(GuestContext *ctx) { return gc_signal(get_host_cond(sync_handle(ctx, ctx->rdi, 0)), false); }
SYNC_SHIMS(cond_signal, CondSignal, cond_signal)

static int cond_broadcast(GuestContext *ctx) { return gc_signal(get_host_cond(sync_handle(ctx, ctx->rdi, 0)), true); }
SYNC_SHIMS(cond_broadcast, CondBroadcast, cond_broadcast)

// pthread_cond_signalto_np(cond, thread): ESRCH for an unknown thread, 1 when it does not wait
// on the condition (shadPS4 PthreadCond::Signal).
static int cond_signalto(GuestContext *ctx) {
  CondNode *c = get_host_cond(sync_handle(ctx, ctx->rdi, 0));
  const int r = ps4_thread_waits_on(ctx->rsi, &c->host_cond);
  return r != 0 ? r : gc_signal(c, true);
}
SYNC_SHIMS(cond_signalto_np, CondSignalto, cond_signalto)

int ps4_guest_cond_destroy(GuestContext *ctx, uint64_t addr) {
  uint64_t cond_addr = sync_handle_take(ctx, addr);
  uint64_t bucket = sync_obj_hash(cond_addr) % COND_MAP_SIZE;
  pthread_mutex_lock(&g_cond_map_lock);
  CondNode **curr = &g_cond_map[bucket];
  while (*curr) {
    if ((*curr)->guest_addr == cond_addr) {
      CondNode *to_free = *curr;
      *curr = (*curr)->next;
      pthread_cond_destroy(&to_free->host_cond);
      free(to_free);
      break;
    }
    curr = &(*curr)->next;
  }
  pthread_mutex_unlock(&g_cond_map_lock);
  sync_obj_free(cond_addr);
  return 0;
}

void shim_pthread_cond_destroy(GuestContext *ctx) {
  ctx->rax = (uint64_t)ps4_guest_cond_destroy(ctx, ctx->rdi);
  SHIM_RETURN();
}

// RWLock
#define RWLOCK_MAP_SIZE 1024
typedef struct RwlockNode {
  uint64_t guest_addr;
  pthread_mutex_t mutex;
  pthread_cond_t available;
  unsigned readers;
  unsigned waiting_writers;
  pthread_t writer;
  struct RwlockNode *next;
} RwlockNode;

static RwlockNode *g_rwlock_map[RWLOCK_MAP_SIZE] = {0};
static pthread_mutex_t g_rwlock_map_lock = PTHREAD_MUTEX_INITIALIZER;
static _Thread_local unsigned g_rwlock_read_depth;

static RwlockNode *get_guest_rwlock(uint64_t guest_addr) {
  uint64_t bucket = sync_obj_hash(guest_addr) % RWLOCK_MAP_SIZE;
  pthread_mutex_lock(&g_rwlock_map_lock);
  RwlockNode *curr = g_rwlock_map[bucket];
  while (curr) {
    if (curr->guest_addr == guest_addr) {
      pthread_mutex_unlock(&g_rwlock_map_lock);
      return curr;
    }
    curr = curr->next;
  }
  RwlockNode *node = (RwlockNode *)calloc(1, sizeof(RwlockNode));
  node->guest_addr = guest_addr;
  pthread_mutex_init(&node->mutex, NULL);
  pthread_cond_init(&node->available, NULL);
  node->next = g_rwlock_map[bucket];
  g_rwlock_map[bucket] = node;
  pthread_mutex_unlock(&g_rwlock_map_lock);
  return node;
}

// FreeBSD lets threads with read locks bypass queued writers to avoid
// blocking a recursive reader behind a writer that needs it to unlock.
static int guest_rwlock_read_blocked(const RwlockNode *rw) {
  return rw->writer || (rw->waiting_writers && !g_rwlock_read_depth);
}

// shadPS4 PthreadRwlock::Rdlock: abs (CLOCK_REALTIME, NULL waits forever) is only checked when
// the lock is not free.
static int guest_rwlock_read(RwlockNode *rw, int try_only, const struct timespec *abs) {
  int cancel_state = PTHREAD_CANCEL_DISABLE;
  int ret = 0;
  pthread_mutex_lock(&rw->mutex);
  if (guest_rwlock_read_blocked(rw)) {
    if (try_only || (rw->writer && pthread_equal(rw->writer, pthread_self()))) {
      pthread_mutex_unlock(&rw->mutex);
      return try_only ? EBUSY : EDEADLK;
    }
    if (abs && bad_timespec(abs)) {
      pthread_mutex_unlock(&rw->mutex);
      return EINVAL;
    }
    // Acquiring a rwlock is not a (host) cancellation point.
    pthread_setcancelstate(PTHREAD_CANCEL_DISABLE, &cancel_state);
    do {
      const int r = abs ? pthread_cond_timedwait(&rw->available, &rw->mutex, abs)
                        : pthread_cond_wait(&rw->available, &rw->mutex);
      if (r == ETIMEDOUT && guest_rwlock_read_blocked(rw)) {
        ret = ETIMEDOUT;
        break;
      }
    } while (guest_rwlock_read_blocked(rw));
  }
  if (ret == 0) {
    ++rw->readers;
    ++g_rwlock_read_depth;
  }
  pthread_mutex_unlock(&rw->mutex);
  if (cancel_state == PTHREAD_CANCEL_ENABLE) pthread_setcancelstate(cancel_state, NULL);
  return ret;
}

static int guest_rwlock_write(RwlockNode *rw, int try_only, const struct timespec *abs) {
  pthread_t self = pthread_self();
  int cancel_state = PTHREAD_CANCEL_DISABLE;
  int ret = 0;
  pthread_mutex_lock(&rw->mutex);
  if (rw->writer || rw->readers) {
    if (try_only || (rw->writer && pthread_equal(rw->writer, self))) {
      pthread_mutex_unlock(&rw->mutex);
      return try_only ? EBUSY : EDEADLK;
    }
    if (abs && bad_timespec(abs)) {
      pthread_mutex_unlock(&rw->mutex);
      return EINVAL;
    }
    pthread_setcancelstate(PTHREAD_CANCEL_DISABLE, &cancel_state);
    ++rw->waiting_writers;
    while (rw->writer || rw->readers) {
      const int r = abs ? pthread_cond_timedwait(&rw->available, &rw->mutex, abs)
                        : pthread_cond_wait(&rw->available, &rw->mutex);
      if (r == ETIMEDOUT && (rw->writer || rw->readers)) {
        ret = ETIMEDOUT;
        break;
      }
    }
    // A writer that timed out lets the readers queued behind it go.
    if (--rw->waiting_writers == 0 && ret) pthread_cond_broadcast(&rw->available);
  }
  if (ret == 0) rw->writer = self;
  pthread_mutex_unlock(&rw->mutex);
  if (cancel_state == PTHREAD_CANCEL_ENABLE) pthread_setcancelstate(cancel_state, NULL);
  return ret;
}

static int guest_rwlock_unlock(RwlockNode *rw) {
  pthread_mutex_lock(&rw->mutex);
  if (rw->writer && pthread_equal(rw->writer, pthread_self())) {
    rw->writer = NULL;
  } else if (rw->readers && g_rwlock_read_depth) {
    --rw->readers;
    --g_rwlock_read_depth;
  } else {
    pthread_mutex_unlock(&rw->mutex);
    return EPERM;
  }
  if (!rw->readers)
    pthread_cond_broadcast(&rw->available);
  pthread_mutex_unlock(&rw->mutex);
  return 0;
}

static void free_guest_rwlock(RwlockNode *rw) {
  pthread_cond_destroy(&rw->available);
  pthread_mutex_destroy(&rw->mutex);
  free(rw);
}

static inline RwlockNode *rwlock_of(GuestContext *ctx) { return get_guest_rwlock(sync_handle(ctx, ctx->rdi, 0)); }

static int rwlock_rdlock(GuestContext *ctx) { return guest_rwlock_read(rwlock_of(ctx), 0, NULL); }
SYNC_SHIMS(rwlock_rdlock, RwlockRdlock, rwlock_rdlock)

static int rwlock_wrlock(GuestContext *ctx) { return guest_rwlock_write(rwlock_of(ctx), 0, NULL); }
SYNC_SHIMS(rwlock_wrlock, RwlockWrlock, rwlock_wrlock)

static int rwlock_tryrdlock(GuestContext *ctx) { return guest_rwlock_read(rwlock_of(ctx), 1, NULL); }
SYNC_SHIMS(rwlock_tryrdlock, RwlockTryrdlock, rwlock_tryrdlock)

static int rwlock_trywrlock(GuestContext *ctx) { return guest_rwlock_write(rwlock_of(ctx), 1, NULL); }
SYNC_SHIMS(rwlock_trywrlock, RwlockTrywrlock, rwlock_trywrlock)

static int rwlock_unlock(GuestContext *ctx) { return guest_rwlock_unlock(rwlock_of(ctx)); }
SYNC_SHIMS(rwlock_unlock, RwlockUnlock, rwlock_unlock)

// pthread_rwlock_timedrdlock / timedwrlock(rwlock, abstime): abstime on CLOCK_REALTIME.
static const struct timespec *rwlock_abs(GuestContext *ctx, struct timespec *ts) {
  if (!ctx->rsi) return NULL;
  read_timespec(ctx, ctx->rsi, ts);
  return ts;
}

void shim_pthread_rwlock_timedrdlock(GuestContext *ctx) {
  struct timespec ts;
  RET_POSIX(guest_rwlock_read(rwlock_of(ctx), 0, rwlock_abs(ctx, &ts)));
}

void shim_pthread_rwlock_timedwrlock(GuestContext *ctx) {
  struct timespec ts;
  RET_POSIX(guest_rwlock_write(rwlock_of(ctx), 0, rwlock_abs(ctx, &ts)));
}

// pthread_rwlock_reltimed{rd,wr}lock_np(rwlock, usec) and scePthreadRwlockTimed{rd,wr}lock: a
// 32-bit microsecond timeout from now (shadPS4 AbsTimeAfter).
static int rwlock_reltimedrdlock(GuestContext *ctx) {
  struct timespec ts;
  abs_from_usec(&ts, (uint32_t)ctx->rsi);
  return guest_rwlock_read(rwlock_of(ctx), 0, &ts);
}
SYNC_SHIMS(rwlock_reltimedrdlock_np, RwlockTimedrdlock, rwlock_reltimedrdlock)

static int rwlock_reltimedwrlock(GuestContext *ctx) {
  struct timespec ts;
  abs_from_usec(&ts, (uint32_t)ctx->rsi);
  return guest_rwlock_write(rwlock_of(ctx), 0, &ts);
}
SYNC_SHIMS(rwlock_reltimedwrlock_np, RwlockTimedwrlock, rwlock_reltimedwrlock)

// pthread_rwlock_setname_np(rwlock, name): only a NULL name is an error.
void shim_pthread_rwlock_setname_np(GuestContext *ctx) { RET_POSIX(ctx->rsi ? 0 : EINVAL); }

static int rwlock_init(GuestContext *ctx) {
  if (!ctx->rdi) return EINVAL;
  (void)get_guest_rwlock(sync_handle(ctx, ctx->rdi, 1));
  return 0;
}
SYNC_SHIMS(rwlock_init, RwlockInit, rwlock_init)

static int rwlock_destroy(GuestContext *ctx) {
  uint64_t rw_addr = sync_handle_take(ctx, ctx->rdi);
  uint64_t bucket = sync_obj_hash(rw_addr) % RWLOCK_MAP_SIZE;
  pthread_mutex_lock(&g_rwlock_map_lock);
  RwlockNode **curr = &g_rwlock_map[bucket];
  while (*curr) {
    if ((*curr)->guest_addr == rw_addr) {
      RwlockNode *to_free = *curr;
      *curr = (*curr)->next;
      free_guest_rwlock(to_free);
      break;
    }
    curr = &(*curr)->next;
  }
  pthread_mutex_unlock(&g_rwlock_map_lock);
  sync_obj_free(rw_addr);
  return 0;
}
SYNC_SHIMS(rwlock_destroy, RwlockDestroy, rwlock_destroy)

typedef struct GuestRwlockAttr {
  int pshared;
  int type;
} GuestRwlockAttr;

void shim_scePthreadRwlockattrInit(GuestContext *ctx) {
  uint64_t attr_addr = ctx->rdi;
  if (!attr_addr || !ctx->mem_base) {
    ctx->rax = 0x80020016; // SCE_KERNEL_ERROR_EINVAL
    SHIM_RETURN();
  }
  GuestRwlockAttr *attr = (GuestRwlockAttr *)calloc(1, sizeof(GuestRwlockAttr));
  if (!attr) {
    ctx->rax = 0x8002000c; // SCE_KERNEL_ERROR_ENOMEM
    SHIM_RETURN();
  }
  attr->pshared = 0;
  attr->type = 0;
  *(uint64_t *)(ctx->mem_base + attr_addr) = (uint64_t)(uintptr_t)attr;
  ctx->rax = 0;
  SHIM_RETURN();
}

void shim_pthread_rwlockattr_init(GuestContext *ctx) {
  uint64_t attr_addr = ctx->rdi;
  if (!attr_addr || !ctx->mem_base) {
    ctx->rax = (uint64_t)EINVAL;
    SHIM_RETURN();
  }
  GuestRwlockAttr *attr = (GuestRwlockAttr *)calloc(1, sizeof(GuestRwlockAttr));
  if (!attr) {
    ctx->rax = (uint64_t)ENOMEM;
    SHIM_RETURN();
  }
  attr->pshared = 0;
  attr->type = 0;
  *(uint64_t *)(ctx->mem_base + attr_addr) = (uint64_t)(uintptr_t)attr;
  ctx->rax = 0;
  SHIM_RETURN();
}

void shim_scePthreadRwlockattrDestroy(GuestContext *ctx) {
  uint64_t attr_addr = ctx->rdi;
  if (attr_addr && ctx->mem_base) {
    uint64_t ptr_val = *(uint64_t *)(ctx->mem_base + attr_addr);
    GuestRwlockAttr *attr = (GuestRwlockAttr *)(uintptr_t)ptr_val;
    if (attr) {
      free(attr);
      *(uint64_t *)(ctx->mem_base + attr_addr) = 0;
    }
  }
  ctx->rax = 0;
  SHIM_RETURN();
}

void shim_pthread_rwlockattr_destroy(GuestContext *ctx) {
  shim_scePthreadRwlockattrDestroy(ctx);
}

void shim_scePthreadRwlockattrSettype(GuestContext *ctx) {
  uint64_t attr_addr = ctx->rdi;
  int type = (int)ctx->rsi;
  if (!attr_addr || !ctx->mem_base) {
    ctx->rax = 0x80020016;
    SHIM_RETURN();
  }
  uint64_t ptr_val = *(uint64_t *)(ctx->mem_base + attr_addr);
  GuestRwlockAttr *attr = (GuestRwlockAttr *)(uintptr_t)ptr_val;
  if (!attr || type < 0 || type > 2) {
    ctx->rax = 0x80020016;
    SHIM_RETURN();
  }
  attr->type = type;
  ctx->rax = 0;
  SHIM_RETURN();
}

void shim_pthread_rwlockattr_settype_np(GuestContext *ctx) {
  uint64_t attr_addr = ctx->rdi;
  int type = (int)ctx->rsi;
  if (!attr_addr || !ctx->mem_base) {
    ctx->rax = (uint64_t)EINVAL;
    SHIM_RETURN();
  }
  uint64_t ptr_val = *(uint64_t *)(ctx->mem_base + attr_addr);
  GuestRwlockAttr *attr = (GuestRwlockAttr *)(uintptr_t)ptr_val;
  if (!attr || type < 0 || type > 2) {
    ctx->rax = (uint64_t)EINVAL;
    SHIM_RETURN();
  }
  attr->type = type;
  ctx->rax = 0;
  SHIM_RETURN();
}

void shim_scePthreadRwlockattrGettype(GuestContext *ctx) {
  uint64_t attr_addr = ctx->rdi;
  uint64_t out_addr = ctx->rsi;
  if (!attr_addr || !out_addr || !ctx->mem_base) {
    ctx->rax = 0x80020016;
    SHIM_RETURN();
  }
  uint64_t ptr_val = *(uint64_t *)(ctx->mem_base + attr_addr);
  GuestRwlockAttr *attr = (GuestRwlockAttr *)(uintptr_t)ptr_val;
  if (!attr) {
    ctx->rax = 0x80020016;
    SHIM_RETURN();
  }
  *(int *)(ctx->mem_base + out_addr) = attr->type;
  ctx->rax = 0;
  SHIM_RETURN();
}

void shim_pthread_rwlockattr_gettype_np(GuestContext *ctx) {
  shim_scePthreadRwlockattrGettype(ctx);
}

void shim_scePthreadRwlockattrSetpshared(GuestContext *ctx) {
  uint64_t attr_addr = ctx->rdi;
  int pshared = (int)ctx->rsi;
  if (!attr_addr || !ctx->mem_base || pshared != 0) {
    ctx->rax = 0x80020016;
    SHIM_RETURN();
  }
  uint64_t ptr_val = *(uint64_t *)(ctx->mem_base + attr_addr);
  GuestRwlockAttr *attr = (GuestRwlockAttr *)(uintptr_t)ptr_val;
  if (!attr) {
    ctx->rax = 0x80020016;
    SHIM_RETURN();
  }
  attr->pshared = pshared;
  ctx->rax = 0;
  SHIM_RETURN();
}

void shim_pthread_rwlockattr_setpshared(GuestContext *ctx) {
  shim_scePthreadRwlockattrSetpshared(ctx);
}

void shim_scePthreadRwlockattrGetpshared(GuestContext *ctx) {
  uint64_t attr_addr = ctx->rdi;
  uint64_t out_addr = ctx->rsi;
  if (!attr_addr || !out_addr || !ctx->mem_base) {
    ctx->rax = 0x80020016;
    SHIM_RETURN();
  }
  uint64_t ptr_val = *(uint64_t *)(ctx->mem_base + attr_addr);
  GuestRwlockAttr *attr = (GuestRwlockAttr *)(uintptr_t)ptr_val;
  if (!attr) {
    ctx->rax = 0x80020016;
    SHIM_RETURN();
  }
  *(int *)(ctx->mem_base + out_addr) = attr->pshared;
  ctx->rax = 0;
  SHIM_RETURN();
}

void shim_pthread_rwlockattr_getpshared(GuestContext *ctx) {
  shim_scePthreadRwlockattrGetpshared(ctx);
}

// pthread_once (shadPS4 posix_pthread_once): the control word is NeverDone (0), Done (1),
// InProgress (2) or Wait (3, a thread waits for the running initializer); any other value is
// EINVAL. An initializer that ends its thread (pthread_exit, cancellation) resets the word to
// NeverDone, so another caller runs it.
#define ONCE_NEVER_DONE 0
#define ONCE_DONE 1
#define ONCE_IN_PROGRESS 2
#define ONCE_WAIT 3

static pthread_mutex_t g_once_mutex = PTHREAD_MUTEX_INITIALIZER;
static pthread_cond_t g_once_cond = PTHREAD_COND_INITIALIZER;

static void once_cancel(void *arg) {
  pthread_mutex_lock(&g_once_mutex);
  __atomic_store_n((uint32_t *)arg, ONCE_NEVER_DONE, __ATOMIC_RELEASE);
  pthread_cond_broadcast(&g_once_cond);
  pthread_mutex_unlock(&g_once_mutex);
}

static int once(GuestContext *ctx) {
  const uint64_t once_control_addr = ctx->rdi;
  const uint64_t init_routine_addr = ctx->rsi;
  if (!once_control_addr) return EINVAL;
  uint32_t *ctrl = (uint32_t *)(ctx->mem_base + once_control_addr);
  if (__atomic_load_n(ctrl, __ATOMIC_ACQUIRE) == ONCE_DONE) return 0;

  pthread_mutex_lock(&g_once_mutex);
  for (;;) {
    const uint32_t state = __atomic_load_n(ctrl, __ATOMIC_ACQUIRE);
    if (state == ONCE_DONE) {
      pthread_mutex_unlock(&g_once_mutex);
      return 0;
    }
    if (state == ONCE_NEVER_DONE) break;
    if (state != ONCE_IN_PROGRESS && state != ONCE_WAIT) {
      pthread_mutex_unlock(&g_once_mutex);
      return EINVAL;
    }
    __atomic_store_n(ctrl, ONCE_WAIT, __ATOMIC_RELAXED);
    pthread_cond_wait(&g_once_cond, &g_once_mutex);
  }
  __atomic_store_n(ctrl, ONCE_IN_PROGRESS, __ATOMIC_RELAXED);
  pthread_mutex_unlock(&g_once_mutex);

  PthreadCleanupEntry cleanup;
  ps4_thread_cleanup_push_host(&cleanup, once_cancel, ctrl);
  ctx->rsp -= 8;
  MEM_U64(ctx->rsp) = 0xdeadbeefULL;
  recomp_dispatch(ctx, init_routine_addr);
  ps4_thread_cleanup_pop_host(&cleanup);

  pthread_mutex_lock(&g_once_mutex);
  __atomic_store_n(ctrl, ONCE_DONE, __ATOMIC_RELEASE);
  pthread_cond_broadcast(&g_once_cond);
  pthread_mutex_unlock(&g_once_mutex);
  return 0;
}
SYNC_SHIMS(once, Once, once)

void ps4_sync_destroy(void) {
  pthread_mutex_lock(&g_mutex_map_lock);
  for (int i = 0; i < MUTEX_MAP_SIZE; i++) {
    MutexNode *curr = g_mutex_map[i];
    while (curr) {
      MutexNode *next = curr->next;
      free(curr);
      curr = next;
    }
    g_mutex_map[i] = NULL;
  }
  for (int i = 0; i < MTAB_PAGES; i++) free(atomic_exchange_explicit(&g_mtab[i], NULL, memory_order_relaxed));
  for (GuestMutex *m = g_mutex_all, *next; m; m = next) {
    next = m->next_all;
    pthread_mutex_destroy(&m->lk);
    pthread_cond_destroy(&m->cv);
    pthread_mutex_destroy(&m->poll.lk);
    pthread_cond_destroy(&m->poll.cv);
    free(m);
  }
  g_mutex_all = g_mutex_free = NULL;
  pthread_mutex_unlock(&g_mutex_map_lock);

  pthread_mutex_lock(&g_cond_map_lock);
  for (int i = 0; i < COND_MAP_SIZE; i++) {
    CondNode *curr = g_cond_map[i];
    while (curr) {
      CondNode *next = curr->next;
      pthread_cond_destroy(&curr->host_cond);
      free(curr);
      curr = next;
    }
    g_cond_map[i] = NULL;
  }
  pthread_mutex_unlock(&g_cond_map_lock);

  pthread_mutex_lock(&g_rwlock_map_lock);
  for (int i = 0; i < RWLOCK_MAP_SIZE; i++) {
    RwlockNode *curr = g_rwlock_map[i];
    while (curr) {
      RwlockNode *next = curr->next;
      free_guest_rwlock(curr);
      curr = next;
    }
    g_rwlock_map[i] = NULL;
  }
  pthread_mutex_unlock(&g_rwlock_map_lock);
}

// scePthreadMutex shims (shadPS4 ORBIS() of the posix calls).
void shim_scePthreadMutexLock(GuestContext *ctx) {
  shim_pthread_mutex_lock(ctx);
  ctx->rax = orbis_err((int)ctx->rax);
}

void shim_scePthreadMutexTrylock(GuestContext *ctx) {
  shim_pthread_mutex_trylock(ctx);
  ctx->rax = orbis_err((int)ctx->rax);
}

void shim_scePthreadMutexUnlock(GuestContext *ctx) {
  shim_pthread_mutex_unlock(ctx);
  ctx->rax = orbis_err((int)ctx->rax);
}

// scePthreadMutexIsowned is ORBIS(posix_pthread_mutex_isowned_np): an owned mutex gives
// 0x80020001.
void shim_scePthreadMutexIsownedNp(GuestContext *ctx) {
  shim_pthread_mutex_isowned_np(ctx);
  ctx->rax = orbis_err((int)ctx->rax);
}

void shim_scePthreadMutexDestroy(GuestContext *ctx) {
  shim_pthread_mutex_destroy(ctx);
  ctx->rax = orbis_err((int)ctx->rax);
}


void shim_scePthreadCondDestroy(GuestContext *ctx) {
  shim_pthread_cond_destroy(ctx);
  ctx->rax = orbis_err((int)ctx->rax);
}

// C++ ABI static guard shims (matching Itanium C++ ABI with recursion prevention)
static pthread_mutex_t g_cxa_guard_mutex = PTHREAD_MUTEX_INITIALIZER;
static pthread_cond_t g_cxa_guard_cond = PTHREAD_COND_INITIALIZER;

void shim_cxa_guard_acquire(GuestContext *ctx) {
  uint64_t guard_addr = ctx->rdi;
  if (!guard_addr) {
    ctx->rax = 0;
    SHIM_RETURN();
  }
  uint8_t *guard = (uint8_t *)(ctx->mem_base + guard_addr);
  // Fast path: if byte 0 is set, initialization is already complete.
  if (*guard & 1) {
    ctx->rax = 0;
    SHIM_RETURN();
  }

  pthread_mutex_lock(&g_cxa_guard_mutex);
  while (1) {
    if (*guard & 1) {
      pthread_mutex_unlock(&g_cxa_guard_mutex);
      ctx->rax = 0;
      SHIM_RETURN();
    }
    // If byte 1 is set, initialization is in progress
    if (guard[1] != 0) {
      // Check if held by current thread (recursive static initialization).
      // We store thread_id in bytes 4..7
      uint32_t holder = *(uint32_t *)(guard + 4);
      uint32_t my_tid = (uint32_t)(ctx->thread_id ? ctx->thread_id : 1);
      if (holder == my_tid) {
        // Recursive static initialization detected on the same thread!
        // Returning 0 avoids recursive deadlock and allows caller to proceed.
        pthread_mutex_unlock(&g_cxa_guard_mutex);
        ctx->rax = 0;
        SHIM_RETURN();
      }
      // Held by another thread: wait for release/abort
      pthread_cond_wait(&g_cxa_guard_cond, &g_cxa_guard_mutex);
      continue;
    }

    // Mark as in-progress
    guard[1] = 1;
    uint32_t my_tid = (uint32_t)(ctx->thread_id ? ctx->thread_id : 1);
    *(uint32_t *)(guard + 4) = my_tid;
    pthread_mutex_unlock(&g_cxa_guard_mutex);
    ctx->rax = 1; // Proceed with initialization
    SHIM_RETURN();
  }
}

void shim_cxa_guard_release(GuestContext *ctx) {
  uint64_t guard_addr = ctx->rdi;
  if (guard_addr) {
    uint8_t *guard = (uint8_t *)(ctx->mem_base + guard_addr);
    pthread_mutex_lock(&g_cxa_guard_mutex);
    *guard = 1; // Mark completed
    guard[1] = 0; // Clear in-progress
    *(uint32_t *)(guard + 4) = 0;
    pthread_cond_broadcast(&g_cxa_guard_cond);
    pthread_mutex_unlock(&g_cxa_guard_mutex);
  }
  ctx->rax = 0;
  SHIM_RETURN();
}

void shim_cxa_guard_abort(GuestContext *ctx) {
  uint64_t guard_addr = ctx->rdi;
  if (guard_addr) {
    uint8_t *guard = (uint8_t *)(ctx->mem_base + guard_addr);
    pthread_mutex_lock(&g_cxa_guard_mutex);
    guard[1] = 0; // Clear in-progress
    *(uint32_t *)(guard + 4) = 0;
    pthread_cond_broadcast(&g_cxa_guard_cond);
    pthread_mutex_unlock(&g_cxa_guard_mutex);
  }
  ctx->rax = 0;
  SHIM_RETURN();
}

