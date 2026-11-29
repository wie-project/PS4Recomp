// SPDX-License-Identifier: GPL-2.0-or-later
//
// Guest signals, after shadPS4 (src/core/libraries/kernel/threads/exception.cpp, the signal
// part of threads/pthread.cpp and the SIGUSR1 case of core/signals.cpp). Signals live in the
// guest only: every guest thread has its own pending counts and signal mask, sigaction sets a
// process-wide guest action table, and pthread_kill / raise make a signal pending on the target
// and, unless it blocks the signal, interrupt it with a host SIGUSR1. The host SIGUSR1 handler
// takes one pending unblocked signal of the thread it interrupted and runs its guest handler
// right there, on the interrupted guest context (shadPS4 DispatchPendingSignals).
// sceKernelInstallExceptionHandler is a sigaction with the SCE handler signature.
//
// The guest handler gets a FreeBSD siginfo and ucontext (0x500 bytes) below the red zone of the
// interrupted guest stack, or on the thread's alternate stack (SA_ONSTACK). The ucontext holds
// the interrupted guest registers: in recompiled code the pinned host registers, elsewhere (a
// shim, the bridge) the ones in the GuestContext. Register values the handler writes into the
// ucontext go back to the interrupted code (shadPS4 Ucontext::SyncHostFromGuest).
//
// Deliberate differences from shadPS4:
// - Hardware faults (SIGSEGV, SIGBUS, SIGILL, SIGFPE, SIGTRAP in recompiled code) are not
//   delivered to guest handlers: the runtime cannot map the faulting host instruction back to
//   its guest rip, and the crash report (recomp_runtime.c) is kept instead.
// - A handler that changes the interrupted rip in the ucontext aborts the process: recompiled
//   code can only resume where it was interrupted.
// - sigsuspend re-checks for a pending signal its new mask unblocks and interrupts itself for
//   it; shadPS4 only wakes it for signals that arrive later.
// - pthread_kill, raise and sceKernelRaiseException fail with ESRCH for an unknown thread, and
//   the set functions with EINVAL for a NULL set, where shadPS4 dereferences the pointer.
// - Signals the default action would end the process with are dropped, as in shadPS4, and
//   logged.

#include "recomp_runtime.h"
#include "ps4_signals.h"
#include "ps4_threading.h"
#include "ps4_fiber.h"
#include <errno.h>
#include <pthread.h>
#include <signal.h>
#include <stdatomic.h>
#include <stdbool.h>
#include <stddef.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <unistd.h>

#if defined(__APPLE__)
#include <mach/mach.h>
#endif

#define ORBIS_KERNEL_ERROR_ESRCH 0x80020003u
#define ORBIS_KERNEL_ERROR_EINVAL 0x80020016u
#define ORBIS_KERNEL_ERROR_EAGAIN 0x80020023u

// FreeBSD signal numbers and flags (shadPS4 exception_codes.h).
#define GSIG_HUP 1
#define GSIG_ILL 4
#define GSIG_FPE 8
#define GSIG_KILL 9
#define GSIG_BUS 10
#define GSIG_SEGV 11
#define GSIG_STOP 17
#define GSIG_USR1 30
#define GSIG_THR 32
#define GSA_ONSTACK 0x0001
#define GSA_RESTART 0x0002
#define GSA_RESETHAND 0x0004
#define GSA_NODEFER 0x0010
#define GSA_SIGINFO 0x0040
#define GSS_ONSTACK 0x0001
#define GSS_DISABLE 0x0004
#define GSIG_BLOCK 1
#define GSIG_UNBLOCK 2
#define GSIG_SETMASK 3
#define GSIG_DFL 0
#define GSIG_IGN 1
#define GSI_LWP 0x10007
#define GUEST_MINSIGSTKSZ (512 * 4) // shadPS4 POSIX_MINSIGSTKSZ

// FreeBSD ucontext_t and siginfo_t (shadPS4 Ucontext, Siginfo): sizes and field offsets.
#define UC_SIZE 0x500u
#define UC_SIGMASK 0x00u
#define UC_MC 0x40u
#define MC_ONSTACK 0x40u
#define MC_RDI 0x48u
#define MC_RSI 0x50u
#define MC_RDX 0x58u
#define MC_RCX 0x60u
#define MC_R8 0x68u
#define MC_R9 0x70u
#define MC_RAX 0x78u
#define MC_RBX 0x80u
#define MC_RBP 0x88u
#define MC_R10 0x90u
#define MC_R11 0x98u
#define MC_R12 0xa0u
#define MC_R13 0xa8u
#define MC_R14 0xb0u
#define MC_R15 0xb8u
#define MC_ADDR 0xc8u
#define MC_RIP 0xe0u
#define MC_RSP 0xf8u
#define MC_LEN 0x108u
#define MC_FSBASE 0x480u
#define MC_SIZE 0x480u
#define UC_STACK 0x4c8u
#define SI_SIZE 0x50u
#define SI_SIGNO 0x00u
#define SI_CODE 0x08u
#define SI_PID 0x0cu
#define SI_UID 0x10u
#define SI_ADDR 0x18u
#define RED_ZONE 128u

// The guest's struct sigaction (shadPS4 Sigaction): handler, flags, mask; 28 bytes are copied.
typedef struct GuestSigaction {
  uint64_t handler;
  int32_t flags;
  uint32_t mask[4];
} GuestSigaction;
#define GUEST_SIGACTION_BYTES 28u

// The process's guest actions (shadPS4 PosixActions) and the SCE exception handlers
// (sceSigactionCallbacks). sce[i] marks an action sceKernelInstallExceptionHandler set: its
// handler takes (signum, ucontext). Writers hold g_actions_mx with the host SIGUSR1 blocked, so
// a guest handler on the same thread never waits for it.
static GuestSigaction g_actions[PS4_NSIG];
static bool g_action_sce[PS4_NSIG];
static uint64_t g_sce_callbacks[PS4_NSIG];
static pthread_mutex_t g_actions_mx = PTHREAD_MUTEX_INITIALIZER;
static _Atomic uint64_t g_sigintr_addr;

static pthread_once_t g_handler_once = PTHREAD_ONCE_INIT;

void ps4_signal_set_sigintr_addr(uint64_t addr) { atomic_store_explicit(&g_sigintr_addr, addr, memory_order_release); }

static inline void *gptr(GuestContext *ctx, uint64_t addr) { return addr ? ctx->mem_base + addr : NULL; }
static inline uint64_t *g64(GuestContext *ctx, uint64_t addr) { return (uint64_t *)(ctx->mem_base + addr); }
static inline bool sig_valid(int sig) { return sig >= 1 && sig <= PS4_NSIG; }

// ---- Signal sets (FreeBSD sigset_t: four 32-bit words).

static inline bool set_has(const uint32_t set[4], int sig) {
  const int i = sig - 1;
  return (set[i >> 5] >> (i & 31)) & 1u;
}
static inline void set_add(uint32_t set[4], int sig) {
  const int i = sig - 1;
  set[i >> 5] |= 1u << (i & 31);
}

// ---- Per-thread state (shadPS4 Pthread signal methods).

static void get_mask(RecompThread *t, uint32_t m[4]) {
  for (int i = 0; i < 4; i++) m[i] = atomic_load_explicit(&t->sig_mask[i], memory_order_acquire);
}
static void set_mask(RecompThread *t, const uint32_t m[4]) {
  for (int i = 0; i < 4; i++) atomic_store_explicit(&t->sig_mask[i], m[i], memory_order_release);
}
static bool is_blocked(RecompThread *t, int sig) {
  const int i = sig - 1;
  return (atomic_load_explicit(&t->sig_mask[i >> 5], memory_order_acquire) >> (i & 31)) & 1u;
}

static void sema_signal(RecompThread *t) {
#if defined(__APPLE__)
  semaphore_signal((semaphore_t)t->sig_sema);
#endif
}

static void sema_wait(RecompThread *t) {
#if defined(__APPLE__)
  // KERN_ABORTED (a signal handler ran) is a wakeup like any other: the callers re-check.
  semaphore_wait((semaphore_t)t->sig_sema);
#endif
}

static void install_host_handler(void);

// A signal becomes pending (shadPS4 Pthread::QueueSignal). The host SIGUSR1 handler that
// delivers it is in place from the first one on.
static void queue_signal(RecompThread *t, int sig) {
  pthread_once(&g_handler_once, install_host_handler);
  atomic_fetch_add_explicit(&t->sig_pending[sig - 1], 1, memory_order_seq_cst);
  if (atomic_load_explicit(&t->in_sigwait, memory_order_seq_cst)) sema_signal(t);
}

static bool consume_signal(RecompThread *t, int sig) {
  _Atomic uint32_t *p = &t->sig_pending[sig - 1];
  uint32_t n = atomic_load_explicit(p, memory_order_acquire);
  while (n != 0) {
    if (atomic_compare_exchange_weak_explicit(p, &n, n - 1, memory_order_acq_rel, memory_order_acquire)) return true;
  }
  return false;
}

static int find_pending(RecompThread *t, const uint32_t set[4]) {
  for (int sig = 1; sig <= PS4_NSIG; sig++)
    if (set_has(set, sig) && atomic_load_explicit(&t->sig_pending[sig - 1], memory_order_acquire) != 0) return sig;
  return 0;
}

static int find_pending_unblocked(RecompThread *t) {
  const bool waiting = atomic_load_explicit(&t->in_sigwait, memory_order_acquire);
  for (int sig = 1; sig <= PS4_NSIG; sig++) {
    if (is_blocked(t, sig)) continue;
    if (waiting && set_has(t->sigwait_set, sig)) continue;
    if (atomic_load_explicit(&t->sig_pending[sig - 1], memory_order_acquire) != 0) return sig;
  }
  return 0;
}

static void host_sigusr1_handler(int sig, siginfo_t *si, void *uc);

static void install_host_handler(void) {
  struct sigaction sa;
  memset(&sa, 0, sizeof sa);
  sa.sa_sigaction = host_sigusr1_handler;
  sa.sa_flags = SA_SIGINFO | SA_RESTART;
  sigemptyset(&sa.sa_mask);
  if (sigaction(SIGUSR1, &sa, NULL) != 0) {
    fprintf(stderr, "[ps4-signals] sigaction(SIGUSR1) failed: %s\n", strerror(errno));
    abort();
  }
}

// Interrupts t with a host SIGUSR1 (shadPS4 Pthread::WakeForSignal), on the host thread that
// runs it now (a fiber's own host thread in fiber thread mode). t is the calling thread, or
// t->lock is held and t is alive, so its host thread has not ended.
static void wake_for_signal(RecompThread *t) {
  pthread_t target = t->host_thread;
  pthread_t fiber_host;
  if (t->ctx && ps4_fiber_endpoint_host_thread(t->ctx, &fiber_host)) target = fiber_host;
  pthread_kill(target, SIGUSR1);
}

// ---- Actions.

static void action_read(int sig, GuestSigaction *a, bool *sce) {
  pthread_mutex_lock(&g_actions_mx);
  *a = g_actions[sig - 1];
  *sce = g_action_sce[sig - 1];
  pthread_mutex_unlock(&g_actions_mx);
}

static void actions_lock(sigset_t *saved) {
  sigset_t usr1;
  sigemptyset(&usr1);
  sigaddset(&usr1, SIGUSR1);
  pthread_sigmask(SIG_BLOCK, &usr1, saved);
  pthread_mutex_lock(&g_actions_mx);
}

static void actions_unlock(const sigset_t *saved) {
  pthread_mutex_unlock(&g_actions_mx);
  pthread_sigmask(SIG_SETMASK, saved, NULL);
}

// posix_sigaction: 0, or EINVAL for a signal that has no action.
static int do_sigaction(int sig, const GuestSigaction *act, GuestSigaction *oact, bool sce) {
  if (!sig_valid(sig) || sig == GSIG_THR || sig == GSIG_KILL || sig == GSIG_STOP) return EINVAL;
  sigset_t saved;
  actions_lock(&saved);
  if (oact) *oact = g_actions[sig - 1];
  if (act) {
    g_actions[sig - 1] = *act;
    g_action_sce[sig - 1] = sce;
  }
  actions_unlock(&saved);
  return 0;
}

// ---- Delivery (shadPS4 Pthread::DispatchSignal, DispatchPendingSignals).

// The guest general-purpose registers and rip, laid out as at the start of GuestContext.
typedef struct GuestGprs {
  uint64_t rax, rcx, rdx, rbx, rsp, rbp, rsi, rdi, r8, r9, r10, r11, r12, r13, r14, r15, rip;
} GuestGprs;
#define GUEST_GPRS_FIELD(f)                                                                        \
  _Static_assert(offsetof(GuestGprs, f) == offsetof(GuestContext, f), "GuestGprs." #f " matches GuestContext")
GUEST_GPRS_FIELD(rax);
GUEST_GPRS_FIELD(rcx);
GUEST_GPRS_FIELD(rdx);
GUEST_GPRS_FIELD(rbx);
GUEST_GPRS_FIELD(rsp);
GUEST_GPRS_FIELD(rbp);
GUEST_GPRS_FIELD(rsi);
GUEST_GPRS_FIELD(rdi);
GUEST_GPRS_FIELD(r8);
GUEST_GPRS_FIELD(r9);
GUEST_GPRS_FIELD(r10);
GUEST_GPRS_FIELD(r11);
GUEST_GPRS_FIELD(r12);
GUEST_GPRS_FIELD(r13);
GUEST_GPRS_FIELD(r14);
GUEST_GPRS_FIELD(r15);
GUEST_GPRS_FIELD(rip);
#undef GUEST_GPRS_FIELD
_Static_assert(offsetof(GuestContext, fs_base) == sizeof(GuestGprs), "GuestGprs is the start of GuestContext");

// What running guest code changes in its GuestContext: the GPRs and rip, the flags, the vector,
// x87, MXCSR and MMX state (cf up to mmx). fs_base and gs_base in between and everything after
// mmx (memory, heap, TLS keys, unwind frames, the VM mutex) are thread state, which a guest
// signal handler may change for good.
#define GUEST_CPU_REST_BEGIN offsetof(GuestContext, cf)
#define GUEST_CPU_REST_END offsetof(GuestContext, mem_base)
_Static_assert(offsetof(GuestContext, cf) == offsetof(GuestContext, gs_base) + 8 &&
                   offsetof(GuestContext, mem_base) == offsetof(GuestContext, mmx) + sizeof(((GuestContext *)0)->mmx),
               "the guest CPU state is rax..rip and cf..mmx of GuestContext");
typedef struct GuestCpuState {
  GuestGprs gprs;
  uint8_t rest[GUEST_CPU_REST_END - GUEST_CPU_REST_BEGIN];
} GuestCpuState;

static void guest_cpu_state_save(GuestCpuState *s, const GuestContext *ctx) {
  memcpy(&s->gprs, ctx, sizeof s->gprs);
  memcpy(s->rest, (const uint8_t *)ctx + GUEST_CPU_REST_BEGIN, sizeof s->rest);
}

static void guest_cpu_state_restore(GuestContext *ctx, const GuestCpuState *s) {
  memcpy(ctx, &s->gprs, sizeof s->gprs);
  memcpy((uint8_t *)ctx + GUEST_CPU_REST_BEGIN, s->rest, sizeof s->rest);
}

// The ucontext slot of each GPR and, in recompiled code, the host register that holds it
// (contract at recomp_enter_guest: rax..rdi in x19..x24, rbp x25, rsp x26, r8..r15 x8..x15).
static const struct {
  uint32_t mc;
  uint32_t gprs_off;
  int host_reg;
} k_gpr_map[] = {
    {MC_RAX, offsetof(GuestGprs, rax), 19}, {MC_RBX, offsetof(GuestGprs, rbx), 20},
    {MC_RCX, offsetof(GuestGprs, rcx), 21}, {MC_RDX, offsetof(GuestGprs, rdx), 22},
    {MC_RSI, offsetof(GuestGprs, rsi), 23}, {MC_RDI, offsetof(GuestGprs, rdi), 24},
    {MC_RBP, offsetof(GuestGprs, rbp), 25}, {MC_RSP, offsetof(GuestGprs, rsp), 26},
    {MC_R8, offsetof(GuestGprs, r8), 8},    {MC_R9, offsetof(GuestGprs, r9), 9},
    {MC_R10, offsetof(GuestGprs, r10), 10}, {MC_R11, offsetof(GuestGprs, r11), 11},
    {MC_R12, offsetof(GuestGprs, r12), 12}, {MC_R13, offsetof(GuestGprs, r13), 13},
    {MC_R14, offsetof(GuestGprs, r14), 14}, {MC_R15, offsetof(GuestGprs, r15), 15},
};
#define GPR_COUNT (sizeof k_gpr_map / sizeof k_gpr_map[0])

static inline uint64_t *gprs_slot(GuestGprs *g, uint32_t off) { return (uint64_t *)((uint8_t *)g + off); }

// The host registers of the interruption when it hit recompiled code of ctx, else NULL.
static uint64_t *interrupted_guest_regs(GuestContext *ctx, void *host_uc) {
#if defined(__APPLE__) && (defined(__arm64__) || defined(__aarch64__))
  if (!host_uc) return NULL;
  arm_thread_state64_t *st = &((ucontext_t *)host_uc)->uc_mcontext->__ss;
  if (recomp_pc_in_guest_code((uint64_t)st->__pc) && st->__x[28] == (uint64_t)(uintptr_t)ctx->mem_base &&
      st->__x[26] >= 0x10000ULL && st->__x[26] < ctx->mem_size)
    return st->__x;
#else
  (void)ctx;
  (void)host_uc;
#endif
  return NULL;
}

static void write_str(const char *s) { (void)!write(2, s, strlen(s)); }

// Runs the guest handler of action a for sig on ctx, the context t runs on, which host_uc
// interrupted. Returns false when the stack has no room for the frame.
static bool run_guest_handler(RecompThread *t, GuestContext *ctx, int sig, const GuestSigaction *a, bool sce,
                              const uint32_t old_mask[4], void *host_uc) {
  // The guest CPU state in ctx when the signal arrived: the handler runs guest code on ctx, and
  // this comes back afterwards (only the CPU state: what the handler did to the thread's TLS,
  // heap or unwind state stays). `cur` holds the interrupted registers: in recompiled code the
  // live host registers, else the ones in ctx.
  GuestCpuState orig;
  guest_cpu_state_save(&orig, ctx);
  GuestGprs cur = orig.gprs;
  uint64_t *host_regs = interrupted_guest_regs(ctx, host_uc);
  if (host_regs)
    for (size_t i = 0; i < GPR_COUNT; i++) *gprs_slot(&cur, k_gpr_map[i].gprs_off) = host_regs[k_gpr_map[i].host_reg];

  Ps4SigAltStack *alt = &t->sigaltstack;
  const bool on_alt = (a->flags & GSA_ONSTACK) && !(alt->ss_flags & GSS_DISABLE) && !(alt->ss_flags & GSS_ONSTACK) &&
                      alt->ss_size != 0;
  const uint64_t top = on_alt ? ((alt->ss_sp + alt->ss_size) & ~0xfULL) : cur.rsp - RED_ZONE;
  const uint64_t frame = UC_SIZE + SI_SIZE + 0x20;
  if (top < 0x10000ULL + frame || top > ctx->mem_size) {
    write_str("[ps4-signals] no guest stack for a signal handler frame; signal dropped\n");
    return false;
  }
  const uint64_t uc = (top - UC_SIZE) & ~0xfULL;
  const uint64_t info = (uc - SI_SIZE) & ~0xfULL;
  memset(ctx->mem_base + info, 0, uc + UC_SIZE - info);

  memcpy(ctx->mem_base + uc + UC_SIGMASK, old_mask, 16);
  *g64(ctx, uc + MC_ONSTACK) = (alt->ss_flags & GSS_ONSTACK) ? 1 : 0;
  for (size_t i = 0; i < GPR_COUNT; i++) *g64(ctx, uc + k_gpr_map[i].mc) = *gprs_slot(&cur, k_gpr_map[i].gprs_off);
  *g64(ctx, uc + MC_RIP) = cur.rip;
  *g64(ctx, uc + MC_ADDR) = cur.rip;
  *g64(ctx, uc + MC_LEN) = MC_SIZE;
  *g64(ctx, uc + MC_FSBASE) = ctx->fs_base;
  *g64(ctx, uc + UC_STACK) = alt->ss_sp;
  *g64(ctx, uc + UC_STACK + 8) = alt->ss_size;
  *(int32_t *)(ctx->mem_base + uc + UC_STACK + 16) = (int32_t)alt->ss_flags;

  *(int32_t *)(ctx->mem_base + info + SI_SIGNO) = sig;
  *(int32_t *)(ctx->mem_base + info + SI_CODE) = GSI_LWP;
  *(int32_t *)(ctx->mem_base + info + SI_PID) = (int32_t)getpid();
  *(uint32_t *)(ctx->mem_base + info + SI_UID) = (uint32_t)getuid();
  *g64(ctx, info + SI_ADDR) = cur.rip;

  // shadPS4 CallbackWrapper: handler(sig, info, uc) with SA_SIGINFO, else handler(sig); an SCE
  // exception handler takes (sig, uc).
  ctx->rdi = (uint64_t)sig;
  if (sce) {
    ctx->rsi = uc;
  } else if (a->flags & GSA_SIGINFO) {
    ctx->rsi = info;
    ctx->rdx = uc;
  }
  ctx->rsp = info - 8; // the return address slot of a call
  *g64(ctx, ctx->rsp) = 0;
  ctx->rip = a->handler;

  if (on_alt) alt->ss_flags |= GSS_ONSTACK;
  // Guest code finds its GuestContext through the TCB slot (contract at recomp_enter_guest).
  uint64_t *slot = (uint64_t *)(ctx->mem_base + ctx->fs_base + RECOMP_TCB_CTX_SLOT);
  const uint64_t saved_slot = *slot;
  *slot = (uint64_t)(uintptr_t)ctx;
  recomp_dispatch(ctx, a->handler);
  *slot = saved_slot;
  if (on_alt) alt->ss_flags &= ~(uint32_t)GSS_ONSTACK;

  // Back to the CPU state from before the signal (not `cur`: in guest code its GPRs are the live
  // registers, which may not hold what the code wrote to ctx just before, such as a helper's rcx
  // result the lifted code has not loaded yet; the live registers come back by sigreturn), then
  // whatever the handler changed in the ucontext (shadPS4 SyncHostFromGuest).
  guest_cpu_state_restore(ctx, &orig);
  if (*g64(ctx, uc + MC_RIP) != cur.rip) {
    write_str("[ps4-signals] FATAL: a guest signal handler changed the interrupted rip; recompiled code can "
              "only resume where it was interrupted\n");
    abort();
  }
  for (size_t i = 0; i < GPR_COUNT; i++) {
    const uint64_t v = *g64(ctx, uc + k_gpr_map[i].mc);
    if (v == *gprs_slot(&cur, k_gpr_map[i].gprs_off)) continue;
    if (host_regs)
      host_regs[k_gpr_map[i].host_reg] = v;
    else
      *gprs_slot((GuestGprs *)ctx, k_gpr_map[i].gprs_off) = v;
  }
  return true;
}

// shadPS4 SigDflHandler: the signals whose default action would end the process are dropped.
static void default_action(int sig) {
  char msg[96];
  snprintf(msg, sizeof msg, "[ps4-signals] guest signal %d has the default action; dropped\n", sig);
  write_str(msg);
}

// shadPS4 Pthread::DispatchSignal: runs the action for sig on t (the calling thread), which
// host_uc interrupted. False when sig is blocked or has no handler to run.
static bool dispatch_signal(RecompThread *t, GuestContext *ctx, int sig, void *host_uc) {
  if (!sig_valid(sig) || is_blocked(t, sig)) return false;
  // The handler may change the action, so it runs from a copy.
  GuestSigaction a;
  bool sce;
  action_read(sig, &a, &sce);
  if (a.handler == GSIG_IGN) return true;
  if (a.handler == GSIG_DFL) {
    if (sig != GSIG_SEGV && sig != GSIG_BUS) default_action(sig);
    return false;
  }
  uint32_t old_mask[4], new_mask[4];
  get_mask(t, old_mask);
  for (int i = 0; i < 4; i++) new_mask[i] = old_mask[i] | a.mask[i];
  if (!(a.flags & GSA_NODEFER)) set_add(new_mask, sig);
  set_mask(t, new_mask);
  if (a.flags & GSA_RESETHAND) {
    const GuestSigaction dfl = {0};
    do_sigaction(sig, &dfl, NULL, false);
  }
  run_guest_handler(t, ctx, sig, &a, sce, old_mask, host_uc);
  set_mask(t, old_mask);
  if (atomic_load_explicit(&t->in_sigsuspend, memory_order_acquire)) {
    atomic_store_explicit(&t->sigsuspend_interrupted, true, memory_order_release);
    sema_signal(t);
  }
  return true;
}

static void dispatch_pending(RecompThread *t, GuestContext *ctx, void *host_uc) {
  const int sig = find_pending_unblocked(t);
  if (sig == 0) return;
  if (atomic_load_explicit(&t->in_sigwait, memory_order_acquire) && set_has(t->sigwait_set, sig)) {
    sema_signal(t);
    return;
  }
  if (!consume_signal(t, sig)) return;
  dispatch_signal(t, ctx, sig, host_uc);
}

static void host_sigusr1_handler(int sig, siginfo_t *si, void *host_uc) {
  (void)si;
  if (sig != SIGUSR1) return;
  const int saved_errno = errno;
  RecompThread *t = recomp_get_current_thread();
  GuestContext *ctx = g_current_ctx;
  if (!t || !ctx || !ctx->mem_base || !ctx->fs_base) {
    errno = saved_errno;
    return;
  }
  // When the TCB slot names another endpoint of this guest thread, that endpoint is what the
  // guest thread executes: in fiber thread mode it runs on its own host thread, so pass the
  // signal on; in coroutine mode this host thread is between endpoints (a hand-over in
  // progress) and the handler runs on ctx.
  const uint64_t slot = *(uint64_t *)(ctx->mem_base + ctx->fs_base + RECOMP_TCB_CTX_SLOT);
  if (slot != (uint64_t)(uintptr_t)ctx && ps4_fiber_threads_mode()) {
    pthread_t target;
    if (ps4_fiber_endpoint_host_thread((GuestContext *)(uintptr_t)slot, &target) &&
        !pthread_equal(target, pthread_self()) && pthread_kill(target, SIGUSR1) == 0) {
      errno = saved_errno;
      return;
    }
  }
  dispatch_pending(t, ctx, host_uc);
  errno = saved_errno;
}

// shadPS4 posix_pthread_kill. The calling thread's lock is released before it interrupts
// itself: the handler runs before pthread_kill returns and may look the thread up.
static int do_pthread_kill(uint64_t handle, int sig) {
  if (!sig_valid(sig)) return EINVAL;
  RecompThread *t;
  const int e = ps4_thread_find_locked(handle, &t);
  if (e) return e;
  queue_signal(t, sig);
  const bool wake = !is_blocked(t, sig);
  if (t == recomp_get_current_thread()) {
    ps4_thread_unref_locked(t);
    if (wake) wake_for_signal(t);
    return 0;
  }
  if (wake) wake_for_signal(t);
  ps4_thread_unref_locked(t);
  return 0;
}

int ps4_signal_queue(uint64_t handle, int sig) {
  if (!sig_valid(sig)) return EINVAL;
  RecompThread *t;
  const int e = ps4_thread_find_locked(handle, &t);
  if (e) return e;
  queue_signal(t, sig);
  ps4_thread_unref_locked(t);
  return 0;
}

// ---- Shims. The posix functions return 0 or -1 with the guest errno, except pthread_kill,
// raise, pthread_sigmask, sigprocmask and sigwait, which return the errno (as shadPS4).

static void ret_errno(GuestContext *ctx, int e) {
  if (e) set_guest_errno(ctx, e);
  ctx->rax = e ? (uint64_t)-1 : 0;
  SHIM_RETURN();
}
#define RET_ERRNO(e)                                                                               \
  do {                                                                                             \
    ret_errno(ctx, (e));                                                                           \
    return;                                                                                        \
  } while (0)

void shim_sigemptyset(GuestContext *ctx) {
  uint32_t *s = gptr(ctx, ctx->rdi);
  if (!s) RET_ERRNO(EINVAL);
  memset(s, 0, 16);
  ret_errno(ctx, 0);
}

void shim_sigfillset(GuestContext *ctx) {
  uint32_t *s = gptr(ctx, ctx->rdi);
  if (!s) RET_ERRNO(EINVAL);
  memset(s, 0xff, 16);
  ret_errno(ctx, 0);
}

static void set_op(GuestContext *ctx, bool add) {
  uint32_t *s = gptr(ctx, ctx->rdi);
  const int sig = (int)ctx->rsi;
  if (!s || !sig_valid(sig)) RET_ERRNO(EINVAL);
  const int i = sig - 1;
  if (add)
    s[i >> 5] |= 1u << (i & 31);
  else
    s[i >> 5] &= ~(1u << (i & 31));
  ret_errno(ctx, 0);
}

void shim_sigaddset(GuestContext *ctx) { set_op(ctx, true); }
void shim_sigdelset(GuestContext *ctx) { set_op(ctx, false); }

void shim_sigismember(GuestContext *ctx) {
  const uint32_t *s = gptr(ctx, ctx->rdi);
  const int sig = (int)ctx->rsi;
  if (!s || !sig_valid(sig)) RET_ERRNO(EINVAL);
  ctx->rax = set_has(s, sig) ? 1 : 0;
  SHIM_RETURN();
}

// sigaltstack(ss, old_ss) for the calling thread.
void shim_sigaltstack(GuestContext *ctx) {
  RecompThread *t = recomp_get_current_thread();
  if (!t) RET_ERRNO(EINVAL);
  Ps4SigAltStack *old = gptr(ctx, ctx->rsi);
  const Ps4SigAltStack *ss = gptr(ctx, ctx->rdi);
  if (old) {
    old->ss_sp = t->sigaltstack.ss_sp;
    old->ss_size = t->sigaltstack.ss_size;
    old->ss_flags = t->sigaltstack.ss_flags;
  }
  if (!ss) RET_ERRNO(0);
  const Ps4SigAltStack n = {.ss_sp = ss->ss_sp, .ss_size = ss->ss_size, .ss_flags = ss->ss_flags};
  if (n.ss_flags & ~(uint32_t)(GSS_ONSTACK | GSS_DISABLE)) RET_ERRNO(EINVAL);
  // SS_ONSTACK is what the kernel reports while the stack is in use, not a flag to set.
  if ((n.ss_flags & GSS_ONSTACK) && !(t->sigaltstack.ss_flags & GSS_ONSTACK)) RET_ERRNO(EINVAL);
  if (!(n.ss_flags & GSS_DISABLE) && n.ss_size < GUEST_MINSIGSTKSZ) RET_ERRNO(ENOMEM);
  t->sigaltstack = n;
  if (!(n.ss_flags & GSS_DISABLE)) t->sigaltstack.ss_flags &= ~(uint32_t)GSS_ONSTACK;
  ret_errno(ctx, 0);
}

static void read_action(GuestContext *ctx, uint64_t addr, GuestSigaction *a) {
  memset(a, 0, sizeof *a);
  memcpy(a, ctx->mem_base + addr, GUEST_SIGACTION_BYTES);
}

void shim_sigaction(GuestContext *ctx) {
  const int sig = (int)ctx->rdi;
  GuestSigaction act, oact;
  if (ctx->rsi) read_action(ctx, ctx->rsi, &act);
  const int e = do_sigaction(sig, ctx->rsi ? &act : NULL, ctx->rdx ? &oact : NULL, false);
  if (!e && ctx->rdx) memcpy(ctx->mem_base + ctx->rdx, &oact, GUEST_SIGACTION_BYTES);
  ret_errno(ctx, e);
}

// signal(sig, func): the old handler, or SIG_ERR (-1).
void shim_signal(GuestContext *ctx) {
  const int sig = (int)ctx->rdi;
  GuestSigaction act = {.handler = ctx->rsi};
  // SA_RESTART unless siginterrupt put sig in _sigintr (posix_sigismember != 0: a member, or an
  // invalid signal).
  bool interrupting = !sig_valid(sig);
  const uint64_t intr = atomic_load_explicit(&g_sigintr_addr, memory_order_acquire);
  if (!interrupting && intr) interrupting = set_has((const uint32_t *)(ctx->mem_base + intr), sig);
  if (!interrupting) act.flags |= GSA_RESTART;
  GuestSigaction oact;
  const int e = do_sigaction(sig, &act, &oact, false);
  if (e) {
    set_guest_errno(ctx, e);
    ctx->rax = (uint64_t)-1;
  } else {
    ctx->rax = oact.handler;
  }
  SHIM_RETURN();
}

// shadPS4 posix_pthread_sigmask (also posix_sigprocmask): returns the errno.
static int do_sigmask(GuestContext *ctx, int how, uint64_t set_addr, uint64_t oset_addr) {
  RecompThread *t = recomp_get_current_thread();
  if (!t) return EINVAL;
  uint32_t old[4];
  get_mask(t, old);
  if (oset_addr) memcpy(ctx->mem_base + oset_addr, old, 16);
  if (!set_addr) return 0;
  uint32_t set[4], n[4];
  memcpy(set, ctx->mem_base + set_addr, 16);
  for (int i = 0; i < 4; i++) {
    switch (how) {
    case GSIG_BLOCK: n[i] = old[i] | set[i]; break;
    case GSIG_UNBLOCK: n[i] = old[i] & ~set[i]; break;
    case GSIG_SETMASK: n[i] = set[i]; break;
    default: return EINVAL;
    }
  }
  set_mask(t, n);
  if (find_pending_unblocked(t)) wake_for_signal(t);
  return 0;
}

void shim_pthread_sigmask(GuestContext *ctx) {
  ctx->rax = (uint64_t)(uint32_t)do_sigmask(ctx, (int)ctx->rdi, ctx->rsi, ctx->rdx);
  SHIM_RETURN();
}

void shim_sigprocmask(GuestContext *ctx) { shim_pthread_sigmask(ctx); }

// sigpending(set): the signals pending on the calling thread, blocked or not.
void shim_sigpending(GuestContext *ctx) {
  RecompThread *t = recomp_get_current_thread();
  uint32_t *s = gptr(ctx, ctx->rdi);
  if (!t || !s) RET_ERRNO(EINVAL);
  uint32_t set[4] = {0};
  for (int sig = 1; sig <= PS4_NSIG; sig++)
    if (atomic_load_explicit(&t->sig_pending[sig - 1], memory_order_acquire) != 0) set_add(set, sig);
  memcpy(s, set, 16);
  ret_errno(ctx, 0);
}

// sigsuspend(mask): waits with mask until a handler ran; always -1 with EINTR.
void shim_sigsuspend(GuestContext *ctx) {
  RecompThread *t = recomp_get_current_thread();
  const uint32_t *m = gptr(ctx, ctx->rdi);
  if (!t || !m) RET_ERRNO(EINVAL);
  uint32_t old[4], mask[4];
  memcpy(mask, m, 16);
  get_mask(t, old);
  atomic_store_explicit(&t->sigsuspend_interrupted, false, memory_order_release);
  atomic_store_explicit(&t->in_sigsuspend, true, memory_order_release);
  set_mask(t, mask);
  if (find_pending_unblocked(t)) wake_for_signal(t);
  while (!atomic_load_explicit(&t->sigsuspend_interrupted, memory_order_acquire)) sema_wait(t);
  atomic_store_explicit(&t->in_sigsuspend, false, memory_order_release);
  set_mask(t, old);
  ret_errno(ctx, EINTR);
}

// sigwait(set, sig): takes a signal of set pending on the calling thread, waiting for one;
// returns the errno.
void shim_sigwait(GuestContext *ctx) {
  RecompThread *t = recomp_get_current_thread();
  const uint32_t *set = gptr(ctx, ctx->rdi);
  int32_t *out = gptr(ctx, ctx->rsi);
  if (!t || !set || !out) {
    ctx->rax = EINVAL;
    SHIM_RETURN();
  }
  memcpy(t->sigwait_set, set, 16);
  atomic_store_explicit(&t->in_sigwait, true, memory_order_seq_cst);
  for (;;) {
    const int sig = find_pending(t, t->sigwait_set);
    if (sig != 0 && consume_signal(t, sig)) {
      *out = sig;
      break;
    }
    sema_wait(t);
  }
  atomic_store_explicit(&t->in_sigwait, false, memory_order_release);
  memset(t->sigwait_set, 0, sizeof t->sigwait_set);
  ctx->rax = 0;
  SHIM_RETURN();
}

void shim_pthread_kill(GuestContext *ctx) {
  ctx->rax = (uint64_t)(uint32_t)do_pthread_kill(ctx->rdi, (int)ctx->rsi);
  SHIM_RETURN();
}

// raise(sig): pthread_kill on the calling thread; returns the errno.
void shim_raise(GuestContext *ctx) {
  RecompThread *self = recomp_get_current_thread();
  ctx->rax = (uint64_t)(uint32_t)(self ? do_pthread_kill((uint64_t)(uintptr_t)self, (int)ctx->rdi) : ESRCH);
  SHIM_RETURN();
}

// ---- SCE exception handlers. libkernel accepts these signals only (shadPS4
// orbis_allowed_signals).

static bool sce_allowed(int32_t signum) {
  return signum == GSIG_HUP || signum == GSIG_ILL || signum == GSIG_FPE || signum == GSIG_BUS || signum == GSIG_SEGV ||
         signum == GSIG_USR1;
}

int32_t sceKernelInstallExceptionHandler(int32_t signum, uint64_t handler) {
  if (!sce_allowed(signum)) return (int32_t)ORBIS_KERNEL_ERROR_EINVAL;
  sigset_t saved;
  actions_lock(&saved);
  if (g_sce_callbacks[signum - 1] != 0) {
    actions_unlock(&saved);
    return (int32_t)ORBIS_KERNEL_ERROR_EAGAIN;
  }
  g_sce_callbacks[signum - 1] = handler;
  g_actions[signum - 1] = (GuestSigaction){.handler = handler, .flags = GSA_SIGINFO | GSA_RESTART};
  g_action_sce[signum - 1] = true;
  actions_unlock(&saved);
  return 0;
}

int32_t sceKernelRemoveExceptionHandler(int32_t signum) {
  if (!sce_allowed(signum)) return (int32_t)ORBIS_KERNEL_ERROR_EINVAL;
  sigset_t saved;
  actions_lock(&saved);
  g_sce_callbacks[signum - 1] = 0;
  g_actions[signum - 1] = (GuestSigaction){0};
  g_action_sce[signum - 1] = false;
  actions_unlock(&saved);
  return 0;
}

int32_t sceKernelRaiseException(uint64_t thread, int32_t signum) {
  if (signum != GSIG_USR1) return (int32_t)ORBIS_KERNEL_ERROR_EINVAL;
  const int e = do_pthread_kill(thread, signum);
  return e ? (int32_t)(0x80020000u + (uint32_t)e) : 0;
}

void shim_sceKernelInstallExceptionHandler(GuestContext *ctx) {
  ctx->rax = (uint64_t)(int64_t)sceKernelInstallExceptionHandler((int32_t)ctx->rdi, ctx->rsi);
  SHIM_RETURN();
}

void shim_sceKernelRemoveExceptionHandler(GuestContext *ctx) {
  ctx->rax = (uint64_t)(int64_t)sceKernelRemoveExceptionHandler((int32_t)ctx->rdi);
  SHIM_RETURN();
}

void shim_sceKernelRaiseException(GuestContext *ctx) {
  ctx->rax = (uint64_t)(int64_t)sceKernelRaiseException(ctx->rdi, (int32_t)ctx->rsi);
  SHIM_RETURN();
}
