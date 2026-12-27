#include "recomp_runtime.h"
#include "ps4_direct_mem.h"
#include "ps4_sysmodule.h"
#include "ps4_vfs.h"
#include "ps4_log.h"
#include "ps4_quit.h"

#include <errno.h>
#include <stdatomic.h>
#include <signal.h>
#include <stdlib.h>
#include <time.h>
#include <unistd.h>
#if defined(__APPLE__)
#include <crt_externs.h>
#include <dlfcn.h>
#include <execinfo.h>
#include <libgen.h>
#include <fcntl.h>
#include <mach-o/dyld.h>
#include <spawn.h>
#endif
#if defined(__arm64__) || defined(__aarch64__)
#include <arm_neon.h>
#endif

recomp_fn_t **g_dispatch_l1[DISPATCH_LEVEL_SIZE] = {0};
_Thread_local GuestContext *g_current_ctx = NULL;
pthread_mutex_t g_heap_mutex = PTHREAD_MUTEX_INITIALIZER;

GuestContext *recomp_get_current_ctx(void) {
  return g_current_ctx;
}

void recomp_set_current_ctx(GuestContext *ctx) {
  g_current_ctx = ctx;
}

static _Atomic int g_crashing = 0;

int ps4_host_crashing(void) { return g_crashing; }

// The host thread the crash handler runs on, and what brought the signal. A fault is delivered to
// the thread that faulted. A signal sent with kill() goes to any thread that does not block it,
// usually the main thread in its run loop, and macOS fills its siginfo like a fault at address 0
// (SIGSEGV: si_code SEGV_ACCERR, si_addr 0, si_pid 0). The exception state tells them apart: a
// fault's syndrome (ESR) has the class of the fault, and for an abort its fault address (FAR) is
// si_addr; a sent signal finds the syndrome of the thread's last exception, a system call when it
// was blocked in one.
static void crash_report_source(int sig, const siginfo_t *si, const void *ucontext) {
  char name[64] = "";
  pthread_getname_np(pthread_self(), name, sizeof name);
  uint64_t tid = 0;
  pthread_threadid_np(NULL, &tid);
  fprintf(stderr, "Signal %d on host thread %llu '%s'%s\n", sig, (unsigned long long)tid, name,
          pthread_main_np() ? " (the main thread)" : "");
#if defined(__APPLE__) && defined(__arm64__)
  const arm_exception_state64_t *es = &((const ucontext_t *)ucontext)->uc_mcontext->__es;
  const uint32_t esr = es->__esr;
  const uint32_t ec = esr >> 26;
  const uint64_t addr = (uint64_t)(uintptr_t)si->si_addr;
  int fault = 0;
  const char *kind = "";
  switch (ec) {
  case 0x20: case 0x21: kind = "instruction abort"; fault = (sig == SIGSEGV || sig == SIGBUS) && es->__far == addr; break;
  case 0x24: case 0x25: kind = "data abort"; fault = (sig == SIGSEGV || sig == SIGBUS) && es->__far == addr; break;
  case 0x22: kind = "PC alignment"; fault = sig == SIGBUS; break;
  case 0x26: kind = "SP alignment"; fault = sig == SIGBUS; break;
  case 0x00: kind = "undefined instruction"; fault = sig == SIGILL; break;
  case 0x3c: kind = "brk"; fault = sig == SIGTRAP || sig == SIGILL; break;
  case 0x15: kind = "system call"; break;
  default: kind = "other"; break;
  }
  if (fault) {
    fprintf(stderr, "Cause: a fault of this thread (ESR 0x%x: %s, FAR 0x%llx)\n", esr, kind,
            (unsigned long long)es->__far);
  } else {
    fprintf(stderr,
            "Cause: sent to the process (kill or pthread_kill), not a fault of this thread: its last exception "
            "is a %s (ESR 0x%x, FAR 0x%llx)\n",
            kind, esr, (unsigned long long)es->__far);
  }
#else
  (void)ucontext;
  fprintf(stderr, "Cause: si_code %d, si_pid %d\n", si->si_code, (int)si->si_pid);
#endif
}

// The host registers of the interrupted thread.
static void crash_report_host_registers(const void *ucontext) {
#if defined(__APPLE__) && defined(__arm64__)
  const arm_thread_state64_t *state = &((const ucontext_t *)ucontext)->uc_mcontext->__ss;
  Dl_info di;
  const int named = dladdr((void *)state->__pc, &di) && di.dli_sname;
  fprintf(stderr, "Host PC: 0x%llx (ARM64)%s%s", (unsigned long long)state->__pc, named ? " " : "",
          named ? di.dli_sname : "");
  if (named) fprintf(stderr, "+0x%llx", (unsigned long long)(state->__pc - (uint64_t)(uintptr_t)di.dli_saddr));
  fprintf(stderr, "\n");
  for (int i = 0; i < 29; i++) {
    fprintf(stderr, "x%d=0x%llx ", i, (unsigned long long)state->__x[i]);
    if ((i + 1) % 4 == 0) fprintf(stderr, "\n");
  }
  fprintf(stderr, "\nfp=0x%llx lr=0x%llx sp=0x%llx\n", (unsigned long long)state->__fp,
          (unsigned long long)state->__lr, (unsigned long long)state->__sp);
#else
  (void)ucontext;
#endif
}

static void crash_handler(int sig, siginfo_t *si, void *ucontext) {
  g_crashing = 1; // before exit(1): the exit handlers it runs skip their waits
  ps4_log_drain_sync(1.0); // pending output first, so the FATAL report below is not lost
  if (g_current_ctx) {
    fprintf(stderr,
            "\nFATAL: Signal %d at host address %p (mem_base=%p)\n"
            "RIP=0x%llx RSP=0x%llx RBP=0x%llx RAX=0x%llx RBX=0x%llx\n"
            "RCX=0x%llx RDX=0x%llx RSI=0x%llx RDI=0x%llx\n"
            "R8=0x%llx R9=0x%llx R10=0x%llx R11=0x%llx\n"
            "R12=0x%llx R13=0x%llx R14=0x%llx R15=0x%llx\n",
            sig, si->si_addr, g_current_ctx->mem_base,
            (unsigned long long)g_current_ctx->rip,
            (unsigned long long)g_current_ctx->rsp,
            (unsigned long long)g_current_ctx->rbp,
            (unsigned long long)g_current_ctx->rax,
            (unsigned long long)g_current_ctx->rbx,
            (unsigned long long)g_current_ctx->rcx,
            (unsigned long long)g_current_ctx->rdx,
            (unsigned long long)g_current_ctx->rsi,
            (unsigned long long)g_current_ctx->rdi,
            (unsigned long long)g_current_ctx->r8,
            (unsigned long long)g_current_ctx->r9,
            (unsigned long long)g_current_ctx->r10,
            (unsigned long long)g_current_ctx->r11,
            (unsigned long long)g_current_ctx->r12,
            (unsigned long long)g_current_ctx->r13,
            (unsigned long long)g_current_ctx->r14,
            (unsigned long long)g_current_ctx->r15);
    if (g_current_ctx->mem_base && g_current_ctx->rsp < g_current_ctx->mem_size) {
      fprintf(stderr, "Guest Stack at RSP=0x%llx (96 words):\n", (unsigned long long)g_current_ctx->rsp);
      uint64_t *sp = (uint64_t *)(g_current_ctx->mem_base + g_current_ctx->rsp);
      for (int i = 0; i < 96; i++) {
        if ((uint64_t)(g_current_ctx->rsp + i * 8 + 8) <= g_current_ctx->mem_size) {
          fprintf(stderr, "  [RSP+0x%03x] = 0x%016llx\n", i * 8, (unsigned long long)sp[i]);
        }
      }
    }
    if (g_current_ctx->mem_base) {
      // Guest backtrace: likely return addresses found on the stack, plus the
      // frame-pointer chain.
      fprintf(stderr, "Guest thread_id=%llu; code addresses on stack:", (unsigned long long)g_current_ctx->thread_id);
      uint64_t *sp = (uint64_t *)(g_current_ctx->mem_base + g_current_ctx->rsp);
      int shown = 0;
      for (int i = 0; i < 512 && shown < 24; i++) {
        if ((uint64_t)(g_current_ctx->rsp + i * 8 + 8) > g_current_ctx->mem_size) break;
        uint64_t v = sp[i];
        if (recomp_module_text_contains(v)) {
          // Return addresses point into the middle of a function.
          fprintf(stderr, " %llx", (unsigned long long)v);
          shown++;
        }
      }
      fprintf(stderr, "\nGuest RBP chain:");
      uint64_t bp = g_current_ctx->rbp;
      for (int k = 0; k < 16 && bp && bp + 16 <= g_current_ctx->mem_size; k++) {
        fprintf(stderr, " %llx", (unsigned long long)*(uint64_t *)(g_current_ctx->mem_base + bp + 8));
        bp = *(uint64_t *)(g_current_ctx->mem_base + bp);
      }
      fprintf(stderr, "\n");
    }
#if defined(__APPLE__) && defined(__arm64__)
    arm_thread_state64_t *state = (arm_thread_state64_t *)&(((ucontext_t *)ucontext)->uc_mcontext->__ss);
    if (recomp_pc_in_guest_code(state->__pc)) {
      // The registers above are what the last shim call stored; in guest code the pinned host
      // registers are the live guest registers (contract at recomp_enter_guest).
      Dl_info di;
      const int named = dladdr((void *)state->__pc, &di) && di.dli_sname;
      const uint64_t *x = state->__x;
      fprintf(stderr,
              "In recompiled guest code (%s+0x%llx); live guest registers:\n"
              "RSP=0x%llx RBP=0x%llx RAX=0x%llx RBX=0x%llx RCX=0x%llx RDX=0x%llx RSI=0x%llx RDI=0x%llx\n"
              "R8=0x%llx R9=0x%llx R10=0x%llx R11=0x%llx R12=0x%llx R13=0x%llx R14=0x%llx R15=0x%llx FS=0x%llx\n",
              named ? di.dli_sname : "?", named ? (unsigned long long)(state->__pc - (uint64_t)(uintptr_t)di.dli_saddr) : 0ULL,
              (unsigned long long)x[26], (unsigned long long)x[25], (unsigned long long)x[19], (unsigned long long)x[20],
              (unsigned long long)x[21], (unsigned long long)x[22], (unsigned long long)x[23], (unsigned long long)x[24],
              (unsigned long long)x[8], (unsigned long long)x[9], (unsigned long long)x[10], (unsigned long long)x[11],
              (unsigned long long)x[12], (unsigned long long)x[13], (unsigned long long)x[14], (unsigned long long)x[15],
              (unsigned long long)x[27]);
      if (x[28] == (uint64_t)(uintptr_t)g_current_ctx->mem_base && x[26] < g_current_ctx->mem_size) {
        fprintf(stderr, "Guest code addresses on the live stack:");
        const uint64_t *sp = (const uint64_t *)(g_current_ctx->mem_base + x[26]);
        for (int i = 0, shown = 0; i < 512 && shown < 24 && x[26] + (uint64_t)i * 8 + 8 <= g_current_ctx->mem_size; i++) {
          if (recomp_module_text_contains(sp[i])) {
            fprintf(stderr, " %llx", (unsigned long long)sp[i]);
            shown++;
          }
        }
        fprintf(stderr, "\n");
      }
    }
#endif
    crash_report_source(sig, si, ucontext);
    crash_report_host_registers(ucontext);
    void *callstack[64];
    int frames = backtrace(callstack, 64);
    fprintf(stderr, "Call stack (%d frames):\n", frames);
    backtrace_symbols_fd(callstack, frames, 2);
  } else {
    fprintf(stderr,
            "\nFATAL: Signal %d at host address %p (no guest context)\n", sig,
            si->si_addr);
    crash_report_source(sig, si, ucontext);
    crash_report_host_registers(ucontext);
    void *callstack[64];
    int frames = backtrace(callstack, 64);
    fprintf(stderr, "Call stack (%d frames):\n", frames);
    backtrace_symbols_fd(callstack, frames, 2);
  }
  fflush(stderr);
  exit(1);
}

#define UNRESOLVED_BUCKETS 1024
static RecompUnresolvedSym *g_unresolved_table[UNRESOLVED_BUCKETS];
static pthread_mutex_t g_unresolved_mutex = PTHREAD_MUTEX_INITIALIZER;

void recomp_register_unresolved(uint64_t addr, const char *nid,
                                const char *sym_name, const char *lib_name) {
  if (!addr)
    return;
  uint32_t bucket = (uint32_t)((addr ^ (addr >> 12)) % UNRESOLVED_BUCKETS);
  pthread_mutex_lock(&g_unresolved_mutex);
  RecompUnresolvedSym *entry =
      (RecompUnresolvedSym *)malloc(sizeof(RecompUnresolvedSym));
  if (entry) {
    entry->addr = addr;
    entry->nid = nid ? strdup(nid) : NULL;
    entry->sym_name = sym_name ? strdup(sym_name) : NULL;
    entry->lib_name = lib_name ? strdup(lib_name) : NULL;
    entry->next = g_unresolved_table[bucket];
    g_unresolved_table[bucket] = entry;
  }
  pthread_mutex_unlock(&g_unresolved_mutex);
}

const RecompUnresolvedSym *recomp_lookup_unresolved(uint64_t addr) {
  uint32_t bucket = (uint32_t)((addr ^ (addr >> 12)) % UNRESOLVED_BUCKETS);
  pthread_mutex_lock(&g_unresolved_mutex);
  RecompUnresolvedSym *curr = g_unresolved_table[bucket];
  while (curr) {
    if (curr->addr == addr) {
      pthread_mutex_unlock(&g_unresolved_mutex);
      return curr;
    }
    curr = curr->next;
  }
  pthread_mutex_unlock(&g_unresolved_mutex);
  return NULL;
}

void shim_unresolved_stub(GuestContext *ctx) {
  uint64_t caller_rip = 0;
  if (ctx && ctx->mem_base && ctx->rsp + 8 <= ctx->mem_size) {
    caller_rip = *(uint64_t *)(ctx->mem_base + ctx->rsp);
  }
  const RecompUnresolvedSym *sym = recomp_lookup_unresolved(ctx ? ctx->rip : 0);
  if (sym && sym->lib_name) {
    if (strcmp(sym->lib_name, "libSceVoiceQoS") == 0 ||
        strcmp(sym->lib_name, "libSceCoredump") == 0 ||
        strcmp(sym->lib_name, "libSceAudiodec") == 0 ||
        strcmp(sym->lib_name, "libSceNgs2") == 0) {
      fprintf(stderr,
              "[ps4-recomp] Stub: %s (NID: %s, Lib: %s) called from RIP=0x%llx -> 0\n",
              sym->sym_name ? sym->sym_name : "unknown",
              sym->nid ? sym->nid : "unknown",
              sym->lib_name,
              (unsigned long long)caller_rip);
      if (ctx) {
        ctx->rax = 0;
        ctx->rsp += 8;
      }
      return;
    }
  }
  if (sym && sym->sym_name && sym->sym_name[0]) {
    fprintf(stderr,
            "[ps4-recomp] WARN: Called unimplemented function '%s' (NID: %s, "
            "Lib: %s) at RIP=0x%llx (caller RIP=0x%llx, RSP=0x%llx)\n",
            sym->sym_name, sym->nid ? sym->nid : "unknown",
            sym->lib_name ? sym->lib_name : "unknown",
            (unsigned long long)(ctx ? ctx->rip : 0),
            (unsigned long long)caller_rip,
            (unsigned long long)(ctx ? ctx->rsp : 0));
  } else if (sym && sym->nid && sym->nid[0]) {
    fprintf(stderr,
            "[ps4-recomp] WARN: Called unimplemented function NID '%s' (Lib: "
            "%s) at RIP=0x%llx (caller RIP=0x%llx, RSP=0x%llx)\n",
            sym->nid, sym->lib_name ? sym->lib_name : "unknown",
            (unsigned long long)(ctx ? ctx->rip : 0),
            (unsigned long long)caller_rip,
            (unsigned long long)(ctx ? ctx->rsp : 0));
  } else {
    fprintf(stderr,
            "[ps4-recomp] WARN: Called unresolved function at RIP=0x%llx "
            "(caller RIP=0x%llx, RSP=0x%llx)\n",
            (unsigned long long)(ctx ? ctx->rip : 0),
            (unsigned long long)caller_rip,
            (unsigned long long)(ctx ? ctx->rsp : 0));
  }
  recomp_dump_guest_context(ctx);
  fflush(stderr);
  abort();
  if (ctx) {
    ctx->rax = 0;
    ctx->rsp += 8;
  }
}

void recomp_unimplemented_shim(GuestContext *ctx, const char *shim_name) {
  uint64_t caller_rip = 0;
  if (ctx && ctx->mem_base && ctx->rsp + 8 <= ctx->mem_size) {
    caller_rip = *(uint64_t *)(ctx->mem_base + ctx->rsp);
  }
  fprintf(stderr,
          "[ps4-recomp] WARN: Called unimplemented host shim '%s' at "
          "RIP=0x%llx (caller RIP=0x%llx, RSP=0x%llx)\n",
          shim_name ? shim_name : "unknown",
          (unsigned long long)(ctx ? ctx->rip : 0),
          (unsigned long long)caller_rip,
          (unsigned long long)(ctx ? ctx->rsp : 0));
  fflush(stderr);
  if (ctx) {
    ctx->rax = 0;
    ctx->rsp += 8;
  }
}

void recomp_register_fn(uint64_t guest_addr, recomp_fn_t fn) {
  if (guest_addr >= (1ULL << 48)) {
    return;
  }
  if (!recomp_dispatch_set(guest_addr, fn)) {
    perror("calloc dispatch table");
    abort();
  }
}

static size_t parse_mem_size_str(const char *str) {
  if (!str || !*str)
    return 0;
  char *end = NULL;
  unsigned long long val = strtoull(str, &end, 0);
  if (end && *end) {
    if (*end == 'g' || *end == 'G')
      val *= 1024ULL * 1024 * 1024;
    else if (*end == 'm' || *end == 'M')
      val *= 1024ULL * 1024;
    else if (*end == 'k' || *end == 'K')
      val *= 1024ULL;
  }
  return (size_t)val;
}

void recomp_install_crash_handler(void) {
  struct sigaction sa = {0};
  sa.sa_flags = SA_SIGINFO;
  sa.sa_sigaction = crash_handler;
  sigaction(SIGSEGV, &sa, NULL);
  sigaction(SIGBUS, &sa, NULL);
  sigaction(SIGTRAP, &sa, NULL);
  sigaction(SIGILL, &sa, NULL);
}

GuestContext *recomp_init_runtime(size_t guest_mem_sz, const uint8_t *elf_image,
                                  size_t image_size, const char *prog_name) {
  GuestContext *ctx = (GuestContext *)calloc(1, sizeof(GuestContext));
  if (!ctx) {
    perror("calloc GuestContext");
    return NULL;
  }

  g_current_ctx = ctx;
  recomp_install_crash_handler();
  ps4_quit_on_term(ps4_host_quit_user);

  // Dynamic memory size calculation without hardcoded limits
  if (guest_mem_sz == 0) {
    const char *env_mem = getenv("PS4_RECOMP_MEM");
    if (env_mem) {
      guest_mem_sz = parse_mem_size_str(env_mem);
    }
  }

  if (guest_mem_sz == 0) {
    // PS4 virtual address space:
    // System managed / flexible memory covers 0 - 32GB (0x800000000ULL).
    // User memory pools (sceKernelMemoryPoolReserve) are located in the user
    // area at 0x1000000000 (64 GB), 0x2000000000 (128 GB), 0x3000000000 (192
    // GB) up to 0x7000000000. PRT aperture and higher virtual mappings (such as
    // PRT aperture at 0x1000000000 spanning up to 0x8600000000, and direct
    // mappings up to 0xfaaaa00000 ~1002 GB) require 2 TB of virtual address space.
    // Allocate a 2048 GB (2 TB = 0x20000000000ULL) virtual address space.
    // On modern 64-bit OS (macOS/Linux), demand paging ensures uncommitted
    // address space consumes zero physical RAM until pages are touched.
    guest_mem_sz = 0x20000000000ULL; // 2 TB virtual address space (2048 GB)
  }

  if (image_size > 0 && guest_mem_sz < image_size + 0x20000ULL) {
    guest_mem_sz = image_size + 0x20000ULL;
  }

  // HLE modules tell host pointers from guest addresses by range ([mem_base, mem_base + size)
  // vs. [0, size)), so the host mapping must lie above every guest address.
  uint8_t *mem = (uint8_t *)mmap((void *)(uintptr_t)guest_mem_sz, guest_mem_sz, PROT_READ | PROT_WRITE,
                                 MAP_ANON | MAP_PRIVATE, -1, 0);
  if (mem == MAP_FAILED) {
    perror("mmap guest memory");
    free(ctx);
    return NULL;
  }
  if ((uintptr_t)mem < guest_mem_sz) {
    fprintf(stderr, "[ps4-recomp] guest memory at host %p overlaps guest addresses below 0x%llx\n",
            (void *)mem, (unsigned long long)guest_mem_sz);
    munmap(mem, guest_mem_sz);
    free(ctx);
    return NULL;
  }

  ctx->mem_base = mem;
  ctx->mem_size = guest_mem_sz;
  fprintf(stderr, "[ps4-recomp] guest memory at host %p (0x%llx bytes)\n", (void *)mem,
          (unsigned long long)guest_mem_sz);

  ctx->fpu_cw = 0x037F; // Standard x87 control word default

  // Copy initial ELF memory image if provided
  if (elf_image && image_size > 0) {
    memcpy(ctx->mem_base, elf_image, image_size);
  }

  // Dynamic memory layout positioning relative to image boundary:
  uint64_t image_end = (image_size + 0xFFFFULL) & ~0xFFFFULL;
  if (image_end < 0x10000ULL) {
    image_end = 0x10000ULL;
  }

  // Reserve 64KB for Static TLS block immediately before TCB
  uint64_t tls_area = image_end;
  uint64_t tcb_addr = tls_area + 0x10000ULL;
  ctx->fs_base = tcb_addr;
  MEM_U64(tcb_addr) = tcb_addr;
  MEM_U64(tcb_addr + 0x28ULL) = 0x595e9fbd94fda766ULL;
  MEM_U64(tcb_addr + RECOMP_TCB_CTX_SLOT) = (uint64_t)ctx;
  ctx->mxcsr = 0x1f80;
  ctx->fpu_cw = 0x037f;

  // Set up process arguments at tcb_addr + 0x10000 for _start_ps4_c
  uint64_t args_addr = tcb_addr + 0x10000ULL;
  ctx->args_addr = args_addr;
  uint64_t prog_name_addr = args_addr + 0x100ULL;
  const char *pname = "/app0/eboot.bin";
  if (prog_name && strncmp(prog_name, "/app0/", 6) == 0) {
    pname = prog_name;
  }
  strncpy((char *)(ctx->mem_base + prog_name_addr), pname, 255);

  // argc = 1
  MEM_U64(args_addr) = 1;
  // argv[0] = prog_name_addr
  MEM_U64(args_addr + 8) = prog_name_addr;
  // argv[1] = NULL
  MEM_U64(args_addr + 16) = 0;
  // envp[0] = NULL
  MEM_U64(args_addr + 24) = 0;
  // auxv[0] = AT_NULL (type = 0, val = 0)
  MEM_U64(args_addr + 32) = 0;
  MEM_U64(args_addr + 40) = 0;

  // RDI points to the argument structure
  ctx->rdi = args_addr;

  // Initialize guest heap pointer after args area
  ctx->heap_ptr = (args_addr + 0x10000ULL + 0xFFFULL) & ~0xFFFULL;

  // Set up process root context and VM extent manager
  ctx->process_ctx = ctx;
  pthread_mutex_init(&ctx->vm_mutex, NULL);

  // Set up initial free VM extent for heap
  // In PS4, system managed / flexible memory is below 32 GB (0x800000000ULL),
  // and user memory pools start at 64 GB (0x1000000000ULL).
  // Keep dynamic heap and main thread stack inside the lower 32 GB window.
  uint64_t low_mem_limit = 0x800000000ULL; // 32 GB PS4 system memory boundary
  if (low_mem_limit > guest_mem_sz) {
    low_mem_limit = guest_mem_sz;
  }
  uint64_t stack_floor = (low_mem_limit > (64ULL * 1024 * 1024))
                             ? (low_mem_limit - (64ULL * 1024 * 1024))
                             : low_mem_limit;
  uint64_t heap_start = (ctx->heap_ptr + 4095ULL) & ~4095ULL;
  if (heap_start < stack_floor) {
    GuestVMExtent *root = (GuestVMExtent *)calloc(1, sizeof(GuestVMExtent));
    root->addr = heap_start;
    root->size = stack_floor - heap_start;
    root->is_free = true;
    ctx->vm_extents = root;
  }

  // Also register the user pool area [0x1000000000 .. guest_mem_sz) as free
  // extents
  if (guest_mem_sz > 0x1000000000ULL) {
    GuestVMExtent *pool_extent =
        (GuestVMExtent *)calloc(1, sizeof(GuestVMExtent));
    pool_extent->addr = 0x1000000000ULL;
    pool_extent->size = guest_mem_sz - 0x1000000000ULL;
    pool_extent->is_free = true;
    GuestVMExtent *tail = ctx->vm_extents;
    while (tail && tail->next)
      tail = tail->next;
    if (tail) {
      tail->next = pool_extent;
      pool_extent->prev = tail;
    } else {
      ctx->vm_extents = pool_extent;
    }
  }

  // Set up guest stack at top of low memory region (growing downwards)
  ctx->stack_base = stack_floor;
  ctx->stack_alloc_size = low_mem_limit - stack_floor;
  ctx->rsp = (low_mem_limit - 0x1000ULL) & ~0xFFULL;
  ctx->rbp = ctx->rsp;

  // Register main thread stack extent in VM extents
  GuestVMExtent *stack_extent = (GuestVMExtent *)calloc(1, sizeof(GuestVMExtent));
  if (stack_extent) {
    stack_extent->addr = stack_floor;
    stack_extent->size = low_mem_limit - stack_floor;
    stack_extent->is_free = false;
    stack_extent->prot = PROT_READ | PROT_WRITE;
    strncpy(stack_extent->name, "main_stack", sizeof(stack_extent->name) - 1);
    GuestVMExtent *tail = ctx->vm_extents;
    while (tail && tail->next)
      tail = tail->next;
    if (tail) {
      tail->next = stack_extent;
      stack_extent->prev = tail;
    } else {
      ctx->vm_extents = stack_extent;
    }
  }

  ctx->thread_id = 1000;
  recomp_init_main_thread(ctx);

  return ctx;
}

// Debug aid: PS4_WATCH=<hex guest addr>[:<len>] polls that guest range from a host thread
// (~every 50 us) and logs every change with the video flip count, to find out when (and by
// whom: CPU or GPU) memory gets clobbered.
#include <pthread.h>
#include <stdatomic.h>
#include <time.h>
#include "recomp_vm_release.h"
#include "recomp_guest_discard.h"
extern volatile uint64_t g_ps4_videoout_flip_count;
static uint8_t *g_watch_ptr;
static size_t g_watch_len;
static void *watch_thread(void *arg) {
  (void)arg;
  uint8_t prev[256], cur[256];
  memcpy(prev, g_watch_ptr, g_watch_len);
  for (;;) {
    struct timespec ts = {0, 50000};
    nanosleep(&ts, NULL);
    memcpy(cur, g_watch_ptr, g_watch_len);
    if (memcmp(cur, prev, g_watch_len) != 0) {
      fprintf(stderr, "[watch] flip %llu: changed:", (unsigned long long)g_ps4_videoout_flip_count);
      for (size_t i = 0; i < g_watch_len; i += 4)
        fprintf(stderr, " %08x", *(uint32_t *)(cur + i));
      fprintf(stderr, "\n");
      memcpy(prev, cur, g_watch_len);
    }
  }
  return NULL;
}
static void start_watch(GuestContext *ctx) {
  const char *w = getenv("PS4_WATCH");
  if (!w || !ctx || !ctx->mem_base) return;
  char *end;
  uint64_t addr = strtoull(w, &end, 16);
  size_t len = 16;
  if (*end == ':') len = (size_t)strtoul(end + 1, NULL, 0);
  if (len > 256) len = 256;
  len &= ~(size_t)3;
  if (!len || addr >= ctx->mem_size) return;
  g_watch_ptr = ctx->mem_base + addr;
  g_watch_len = len;
  pthread_t t;
  pthread_create(&t, NULL, watch_thread, NULL);
  fprintf(stderr, "[watch] watching guest 0x%llx len %zu\n", (unsigned long long)addr, len);
}

GuestContext *recomp_init_runtime_file(const char *image_filename,
                                       size_t requested_mem_sz,
                                       const char *prog_name) {
  char path[1024] = {0};
  FILE *fp = NULL;

  // 1. Try relative to app_root (e.g. from VFS discovery)
  const char *app_root = ps4_vfs_get_app_root();
  if (app_root && *app_root && image_filename && image_filename[0] != '/') {
    snprintf(path, sizeof(path), "%s/%s", app_root, image_filename);
    if (access(path, R_OK) == 0) {
      fp = fopen(path, "rb");
    }
  }

  // 2. Try macOS .app bundle SharedSupport directory directly
  if (!fp && image_filename) {
#if defined(__APPLE__)
    char exec_path[1024] = {0};
    uint32_t size = sizeof(exec_path);
    if (_NSGetExecutablePath(exec_path, &size) == 0) {
      char canonical_exec[1024];
      if (realpath(exec_path, canonical_exec) != NULL) {
        char dir_buf[1024];
        strncpy(dir_buf, canonical_exec, sizeof(dir_buf) - 1);
        dir_buf[sizeof(dir_buf) - 1] = '\0';
        char *dir = dirname(dir_buf);
        snprintf(path, sizeof(path), "%s/../SharedSupport/%s", dir, image_filename);
        if (access(path, R_OK) == 0) {
          fp = fopen(path, "rb");
        }
        if (!fp) {
          snprintf(path, sizeof(path), "%s/../Resources/%s", dir, image_filename);
          if (access(path, R_OK) == 0) {
            fp = fopen(path, "rb");
          }
        }
        if (!fp) {
          snprintf(path, sizeof(path), "%s/%s", dir, image_filename);
          if (access(path, R_OK) == 0) {
            fp = fopen(path, "rb");
          }
        }
      }
    }
#endif
  }

  // 3. Try directly (e.g. current working directory or full path)
  if (!fp && image_filename && access(image_filename, R_OK) == 0) {
    strncpy(path, image_filename, sizeof(path) - 1);
    fp = fopen(path, "rb");
  }

  if (!fp) {
    fprintf(stderr, "[ps4-recomp] Failed to open guest image file: %s\n",
            image_filename ? image_filename : "(null)");
    return NULL;
  }

  fseek(fp, 0, SEEK_END);
  long sz = ftell(fp);
  fseek(fp, 0, SEEK_SET);

  size_t image_sz = (sz > 0) ? (size_t)sz : 0;
  GuestContext *ctx =
      recomp_init_runtime(requested_mem_sz, NULL, image_sz, prog_name);
  if (!ctx) {
    fclose(fp);
    return NULL;
  }

  printf("[ps4-recomp] Loading guest memory image (%zu bytes), allocated "
         "dynamic address space (%.1f MB)\n",
         image_sz, (double)ctx->mem_size / (1024.0 * 1024.0));

  if (sz > 0) {
    // Mapped, not read: pages the game does not write stay backed by the file, so macOS can drop
    // them under memory pressure instead of compressing or swapping them.
    if (mmap(ctx->mem_base, image_sz, PROT_READ | PROT_WRITE, MAP_FIXED | MAP_PRIVATE, fileno(fp), 0) ==
        MAP_FAILED) {
      fprintf(stderr, "[ps4-recomp] Failed to map %s: %s\n", path, strerror(errno));
      fclose(fp);
      return NULL;
    }
  }
  fclose(fp);

  // PS4_NULL_GUARD=1 makes guest [0, 0x10000) inaccessible, so NULL dereferences fault.
  // Off by default: the C build read zeros there and the acceptance bar is "no worse than
  // the C build"; the eboot's first segment also starts at guest address 0 in some games.
  // GPU windows never cover this range (ps4_gnm_guest_window.h), so Metal works either way.
  const char *null_guard = getenv("PS4_NULL_GUARD");
  if (null_guard && null_guard[0] == '1') {
    if (mprotect(ctx->mem_base, 0x10000, PROT_NONE) == 0) {
      fprintf(stderr, "[ps4-recomp] PS4_NULL_GUARD: guest [0, 0x10000) is PROT_NONE\n");
    } else {
      fprintf(stderr, "[ps4-recomp] PS4_NULL_GUARD: mprotect failed: %s\n", strerror(errno));
    }
  }

  // Universal non-local jump registration:
  // Dynamically resolve sigsetjmp / setjmp by PS4 standard NID or symbol name
  static const char *const s_setjmp_names[] = {
      "gNQ1V2vfXDE", // PS4 libc sigsetjmp NID
      "sigsetjmp",
      "_setjmp",
      "setjmp",
  };
  for (size_t i = 0; i < sizeof(s_setjmp_names) / sizeof(s_setjmp_names[0]); i++) {
    uint64_t addr = recomp_resolve_symbol("libc.prx", s_setjmp_names[i]);
    if (!addr) {
      addr = recomp_resolve_symbol(NULL, s_setjmp_names[i]);
    }
    if (addr) {
      recomp_register_fn(addr, (recomp_fn_t)recomp_guest_setjmp);
      fprintf(stderr, "[recomp-jmp] Hooked universal setjmp into dispatch table at 0x%llx (%s)\n",
              (unsigned long long)addr, s_setjmp_names[i]);
    }
  }

  pthread_mutex_lock(&g_unresolved_mutex);
  for (int b = 0; b < UNRESOLVED_BUCKETS; b++) {
    for (RecompUnresolvedSym *curr = g_unresolved_table[b]; curr; curr = curr->next) {
      for (size_t i = 0; i < sizeof(s_setjmp_names) / sizeof(s_setjmp_names[0]); i++) {
        if ((curr->nid && strcmp(curr->nid, s_setjmp_names[i]) == 0) ||
            (curr->sym_name && strcmp(curr->sym_name, s_setjmp_names[i]) == 0)) {
          recomp_register_fn(curr->addr, (recomp_fn_t)recomp_guest_setjmp);
          fprintf(stderr, "[recomp-jmp] Hooked unresolved setjmp stub at 0x%llx (%s)\n",
                  (unsigned long long)curr->addr, s_setjmp_names[i]);
          break;
        }
      }
    }
  }
  pthread_mutex_unlock(&g_unresolved_mutex);

  start_watch(ctx);
  return ctx;
}

void recomp_init_process_param(GuestContext *ctx, uint64_t proc_param_addr) {
  if (!ctx)
    return;
  ctx->proc_param_addr = proc_param_addr;
  if (ctx->process_ctx) {
    ctx->process_ctx->proc_param_addr = proc_param_addr;
  }
  // The kernel sizes direct memory from the process's memory parameters at process start,
  // before the game's malloc init below allocates any.
  ps4_direct_mem_configure(ctx, proc_param_addr);
  if (!ctx->mem_base || proc_param_addr == 0)
    return;
  if (proc_param_addr + 0x40 > ctx->mem_size)
    return;

  // SceKernelProcessParam structure has libc_param at offset 0x38
  uint64_t libc_param_addr =
      *(uint64_t *)(ctx->mem_base + proc_param_addr + 0x38ULL);
  if (libc_param_addr != 0 && libc_param_addr + 0x40 <= ctx->mem_size) {
    uint64_t lp_size = *(uint64_t *)(ctx->mem_base + libc_param_addr);
    uint32_t lp_maj = *(uint32_t *)(ctx->mem_base + libc_param_addr + 0x8ULL);
    uint32_t lp_min = *(uint32_t *)(ctx->mem_base + libc_param_addr + 0xcULL);
    uint64_t malloc_replace_addr =
        *(uint64_t *)(ctx->mem_base + libc_param_addr + 0x30ULL);
    uint64_t new_replace_addr =
        *(uint64_t *)(ctx->mem_base + libc_param_addr + 0x38ULL);
    printf("[ps4-mem] SceLibcParam at 0x%llx: size=0x%llx ver=%u.%u malloc_replace=0x%llx new_replace=0x%llx\n",
           (unsigned long long)libc_param_addr, (unsigned long long)lp_size, lp_maj, lp_min,
           (unsigned long long)malloc_replace_addr, (unsigned long long)new_replace_addr);

    // If libc.prx is linked as a guest module with inits, its init functions
    // (specifically __libc_init -> _malloc_init) will run in recomp_modules_start_preloaded()
    // and initialize the heap API and replacements according to the PS4 ABI.
    // We only perform fallback initialization here if libc.prx has no preloaded inits.
    if (!recomp_module_has_preloaded_inits("libc.prx")) {
      uint64_t malloc_init_addr = recomp_resolve_symbol("libc.prx", "z8GPiQwaAEY");
      if (!malloc_init_addr) {
        malloc_init_addr = recomp_resolve_symbol("libc.prx", "_malloc_init");
      }
      if (malloc_init_addr != 0) {
        printf("[ps4-recomp] Initializing libc malloc subsystem via _malloc_init at 0x%llx...\n",
               (unsigned long long)malloc_init_addr);
        recomp_call_guest(ctx, malloc_init_addr);
      } else if (malloc_replace_addr != 0 &&
                 malloc_replace_addr + 0x20 <= ctx->mem_size) {
        uint64_t mr_size = *(uint64_t *)(ctx->mem_base + malloc_replace_addr);
        uint64_t init_func =
            *(uint64_t *)(ctx->mem_base + malloc_replace_addr + 0x10ULL);
        uint64_t malloc_func = *(uint64_t *)(ctx->mem_base + malloc_replace_addr + 0x20ULL);
        printf("[ps4-mem] SceLibcMallocReplace at 0x%llx: size=0x%llx init=0x%llx malloc=0x%llx\n",
               (unsigned long long)malloc_replace_addr, (unsigned long long)mr_size,
               (unsigned long long)init_func, (unsigned long long)malloc_func);
        if (init_func != 0 && init_func < ctx->mem_size) {
          printf("[ps4-recomp] Initializing custom memory allocator via "
                 "SceLibcParam at 0x%llx...\n",
                 (unsigned long long)init_func);
          recomp_call_guest(ctx, init_func);
        }
      } else if (new_replace_addr != 0) {
        // Fallback: directly invoke _new_setup (NID KNNNbyRieqQ) if _malloc_init was not in libc exports
        uint64_t new_setup_addr = recomp_resolve_symbol("libc.prx", "KNNNbyRieqQ");
        if (!new_setup_addr) {
          new_setup_addr = recomp_resolve_symbol("libc.prx", "_new_setup");
        }
        if (new_setup_addr != 0) {
          printf("[ps4-recomp] Initializing C++ operator new replacements via _new_setup at 0x%llx...\n",
                 (unsigned long long)new_setup_addr);
          ctx->rdi = new_replace_addr;
          recomp_call_guest(ctx, new_setup_addr);
        }
      }
    }
  }
}

// x86-64 static TLS is TLS variant II: module id's block is at FS - offset (the generator lays
// the blocks out as FreeBSD's rtld does: the executable first, its block ending at FS, as its
// fs-relative accesses expect). The table is process-wide and written once, before any guest
// thread exists.
static RecompTlsModule g_tls_modules[RECOMP_TLS_MAX_MODULES];
static size_t g_tls_module_count;

uint64_t recomp_tls_module_offset(uint64_t module_id) {
  if (module_id == 0 || module_id > g_tls_module_count) return 0;
  return g_tls_modules[module_id - 1].offset;
}

// Zeroes the static TLS area [tcb - static_tls_size, tcb) and copies every module's .tdata
// template into its block.
static void tls_init_area(uint8_t *mem_base, uint64_t tcb, uint64_t static_tls_size) {
  memset(mem_base + tcb - static_tls_size, 0, static_tls_size);
  for (size_t i = 0; i < g_tls_module_count; i++) {
    const RecompTlsModule *m = &g_tls_modules[i];
    if (m->filesz) memcpy(mem_base + tcb - m->offset, mem_base + m->vaddr, m->filesz);
  }
}

void recomp_init_tls_modules(GuestContext *ctx, const RecompTlsModule *mods, size_t count) {
  if (!ctx) return;
  if (count > RECOMP_TLS_MAX_MODULES) {
    fprintf(stderr, "[ps4-recomp] FATAL: %zu static TLS modules, the runtime holds %d\n", count, RECOMP_TLS_MAX_MODULES);
    abort();
  }
  uint64_t end = 0;
  for (size_t i = 0; i < count; i++) {
    const RecompTlsModule *m = &mods[i];
    const uint64_t align = m->align ? m->align : 1;
    if (m->id != i + 1 || m->offset < m->memsz || m->offset % align != 0 || m->filesz > m->memsz ||
        (m->filesz && m->vaddr + m->filesz > ctx->mem_size)) {
      fprintf(stderr,
              "[ps4-recomp] FATAL: malformed static TLS module %zu: id %llu vaddr 0x%llx filesz 0x%llx memsz 0x%llx "
              "align 0x%llx offset 0x%llx\n",
              i, (unsigned long long)m->id, (unsigned long long)m->vaddr, (unsigned long long)m->filesz,
              (unsigned long long)m->memsz, (unsigned long long)m->align, (unsigned long long)m->offset);
      abort();
    }
    g_tls_modules[i] = *m;
    if (m->offset > end) end = m->offset;
  }
  g_tls_module_count = count;
  // At least 0x100 bytes, 16-byte aligned.
  uint64_t static_tls_size = (end + 15) & ~15ULL;
  if (static_tls_size < 0x100ULL) static_tls_size = 0x100ULL;
  ctx->static_tls_size = static_tls_size;
  if (ctx->process_ctx) ctx->process_ctx->static_tls_size = static_tls_size;

  // recomp_init_runtime reserves 64 KB below the main thread's TCB for its static TLS.
  if (static_tls_size > 0x10000ULL) {
    fprintf(stderr, "[ps4-recomp] FATAL: static TLS 0x%llx exceeds the 64 KB main thread TLS area\n",
            (unsigned long long)static_tls_size);
    abort();
  }
  if (ctx->mem_base && ctx->fs_base >= static_tls_size) {
    tls_init_area(ctx->mem_base, ctx->fs_base, static_tls_size);
    for (size_t i = 0; i < count; i++)
      printf("[ps4-recomp] TLS module %llu: vaddr=0x%llx filesz=0x%llx memsz=0x%llx align=%llu at fs-0x%llx\n",
             (unsigned long long)mods[i].id, (unsigned long long)mods[i].vaddr, (unsigned long long)mods[i].filesz,
             (unsigned long long)mods[i].memsz, (unsigned long long)mods[i].align, (unsigned long long)mods[i].offset);
    printf("[ps4-recomp] TLS initialized: %zu modules, static_tls_size=0x%llx (fs_base=0x%llx)\n", count,
           (unsigned long long)static_tls_size, (unsigned long long)ctx->fs_base);
  }
}

void recomp_setup_entry_args(GuestContext *ctx, int argc, char **argv, uint64_t entry_addr) {
  if (!ctx || !ctx->mem_base) return;

  uint64_t args_addr = ctx->args_addr;
  if (!args_addr) {
    args_addr = ctx->fs_base + 0x10000ULL;
    ctx->args_addr = args_addr;
    if (ctx->process_ctx) {
      ctx->process_ctx->args_addr = args_addr;
    }
  }

  int guest_argc = 0;
  uint64_t str_buf = args_addr + 0x120ULL;

  const char *p0 = "/app0/eboot.bin";
  if (argc > 0 && argv && argv[0] && strncmp(argv[0], "/app0/", 6) == 0) {
    p0 = argv[0];
  }

  uint64_t p0_addr = str_buf;
  strncpy((char *)(ctx->mem_base + p0_addr), p0, 255);
  *(char *)(ctx->mem_base + p0_addr + 255) = '\0';
  str_buf += (strlen(p0) + 1 + 7) & ~7ULL;

  MEM_U64(args_addr + 8ULL) = p0_addr;
  guest_argc = 1;

  for (int i = 1; i < argc && guest_argc < 32; i++) {
    if (argv && argv[i]) {
      uint64_t arg_addr = str_buf;
      strncpy((char *)(ctx->mem_base + arg_addr), argv[i], 255);
      *(char *)(ctx->mem_base + arg_addr + 255) = '\0';
      str_buf += (strlen(argv[i]) + 1 + 7) & ~7ULL;
      MEM_U64(args_addr + 8ULL + (uint64_t)guest_argc * 8ULL) = arg_addr;
      guest_argc++;
    }
  }

  MEM_U64(args_addr + 8ULL + (uint64_t)guest_argc * 8ULL) = 0;
  *(int32_t *)(ctx->mem_base + args_addr) = guest_argc;
  *(uint32_t *)(ctx->mem_base + args_addr + 4ULL) = 0;
  MEM_U64(args_addr + 0x110ULL) = entry_addr;

  // Set up RDI and RSI according to PS4 System V ABI:
  ctx->rdi = args_addr;
  ctx->rsi = 0;

  // Prepare stack according to PS4 Orbis OS entry conventions:
  // [rsp] = argc
  // [rsp + 8] = argv[0]
  uint64_t sp = ctx->rsp;
  sp &= ~15ULL;
  // Outermost frame record {saved RBP, return address} = {0, 0}: guest stack walkers follow the
  // RBP chain until a return address of 0. With RBP = 0 they would read guest address 0.
  sp -= 16;
  MEM_U64(sp) = 0;
  MEM_U64(sp + 8) = 0;
  const uint64_t frame_end = sp;
  sp -= 8;
  sp -= 8;
  MEM_U64(sp) = p0_addr;
  sp -= 8;
  MEM_U64(sp) = (uint64_t)guest_argc;

  ctx->rsp = sp;
  ctx->rbp = frame_end;
}

void shim_sceKernelGetProcParam(GuestContext *ctx) {
  GuestContext *proc = ctx->process_ctx ? ctx->process_ctx : ctx;
  ctx->rax = proc->proc_param_addr;
  SHIM_RETURN();
}

void recomp_dispatch_external(GuestContext *ctx, uint64_t target) {
  recomp_dispatch(ctx, target);
}

#if defined(__APPLE__)
// Bounds of the __TEXT,__recomp_guest section, provided by the linker (empty when there is no
// guest code, as in host tests).
extern const char g_recomp_guest_text_start[] __asm("section$start$__TEXT$__recomp_guest");
extern const char g_recomp_guest_text_end[] __asm("section$end$__TEXT$__recomp_guest");

bool recomp_pc_in_guest_code(uint64_t pc) {
  return pc >= (uint64_t)(uintptr_t)g_recomp_guest_text_start && pc < (uint64_t)(uintptr_t)g_recomp_guest_text_end;
}
#else
bool recomp_pc_in_guest_code(uint64_t pc) {
  (void)pc;
  return false;
}
#endif

void recomp_free_runtime(GuestContext *ctx) {
  if (!ctx)
    return;

  ps4_metal_screen_destroy();
  ps4_keyboard_destroy();
  ps4_videoout_destroy();
  ps4_equeue_destroy();
  ps4_direct_mem_destroy();
  ps4_sync_destroy();
  ps4_vfs_destroy();
  ps4_aio_destroy();
  ps4_gnmdriver_destroy();
  ps4_ajm_destroy();

  if (ctx->mem_base) {
    munmap(ctx->mem_base, ctx->mem_size);
  }
  GuestVMExtent *ext = ctx->vm_extents;
  while (ext) {
    GuestVMExtent *next = ext->next;
    free(ext);
    ext = next;
  }
  pthread_mutex_destroy(&ctx->vm_mutex);
  for (size_t i = 0; i < DISPATCH_LEVEL_SIZE; i++) {
    if (g_dispatch_l1[i]) {
      for (size_t j = 0; j < DISPATCH_LEVEL_SIZE; j++) {
        recomp_fn_t *l3 = g_dispatch_l1[i][j];
        for (size_t k = 0; l3 && k < DISPATCH_L3_SIZE; k++) {
          const uintptr_t e = (uintptr_t)l3[k];
          if (e & DISPATCH_LEAF_TAG)
            free((void *)(e - DISPATCH_LEAF_TAG));
        }
        free(l3);
      }
      free(g_dispatch_l1[i]);
      g_dispatch_l1[i] = NULL;
    }
  }
  free(ctx);
}

// Guest longjmp restores the registers of a setjmp and RETs to its return address, which the
// recompiled code reaches only through the host frame of the setjmp call:
// _recomp_guest_setjmp records it, shim_guest_nonlocal_jump resumes it.
static uint64_t guest_return_address(GuestContext *ctx) {
  return ctx->rsp + 8 <= ctx->mem_size ? *(uint64_t *)(ctx->mem_base + ctx->rsp) : 0;
}

static _Thread_local GuestJmpRecord s_jmp_records[RECOMP_MAX_JMP_RECORDS];
static _Thread_local int s_jmp_record_count = 0;

void recomp_save_jmp_record(GuestContext *ctx, const GuestJmpRecord *rec) {
  (void)ctx;
  if (!rec) return;
  for (int i = 0; i < s_jmp_record_count; i++) {
    if (s_jmp_records[i].env == rec->env) {
      s_jmp_records[i] = *rec;
      return;
    }
  }
  if (s_jmp_record_count < RECOMP_MAX_JMP_RECORDS) {
    s_jmp_records[s_jmp_record_count++] = *rec;
  } else {
    memmove(&s_jmp_records[0], &s_jmp_records[1], sizeof(GuestJmpRecord) * (RECOMP_MAX_JMP_RECORDS - 1));
    s_jmp_records[RECOMP_MAX_JMP_RECORDS - 1] = *rec;
  }
}

void shim_guest_nonlocal_jump(GuestContext *ctx) {
  uint64_t env = ctx->rdi;
  int val = ctx->rsi ? (int)ctx->rsi : 1;

  GuestJmpRecord *rec = NULL;
  int found_idx = -1;
  for (int i = s_jmp_record_count - 1; i >= 0; i--) {
    if (s_jmp_records[i].env == env) {
      rec = &s_jmp_records[i];
      found_idx = i;
      break;
    }
  }

  if (!rec) {
    fprintf(stderr,
            "\nFATAL: guest longjmp(env=0x%llx, val=%d) called from 0x%llx: non-local jumps are not "
            "supported without matching setjmp (no matching setjmp frame found)\n",
            (unsigned long long)env, val, (unsigned long long)guest_return_address(ctx));
    recomp_dump_guest_context(ctx);
    fflush(stderr);
    abort();
  }

  GuestJmpRecord target = *rec;
  s_jmp_record_count = found_idx;

  fprintf(stderr,
          "[recomp-jmp] guest longjmp(env=0x%llx, val=%d) -> unwinding to host_sp=0x%lx host_x30=0x%lx guest_rip=0x%llx\n",
          (unsigned long long)env, val, (unsigned long)target.host_sp, (unsigned long)target.host_x30,
          (unsigned long long)target.guest_rip);
  fflush(stderr);

  recomp_guest_do_longjmp(ctx, &target, val);
}

// ---- Resume points of non-local transfers ----------------------------------------------
// The chunks register their exception landing pads while the dispatch table is built; the
// first lookup merges them into one table sorted by guest address. A landing pad decoded in
// more than one recompiled function (overlapping extents) resumes in the code of the function
// with the greatest entry at or below it: the one whose unwind extent holds it.
#define RESUME_CHUNKS_MAX 4096
static const RecompResumePoint *s_resume_chunks[RESUME_CHUNKS_MAX];
static size_t s_resume_chunk_count;
static RecompResumePoint *s_resume_table;
static size_t s_resume_count;
static pthread_once_t s_resume_once = PTHREAD_ONCE_INIT;

void recomp_register_resume_points(const RecompResumePoint *points) {
  if (!points || !points->guest) return;
  if (s_resume_chunk_count == RESUME_CHUNKS_MAX) {
    fprintf(stderr, "FATAL: more than %d chunks register resume points\n", RESUME_CHUNKS_MAX);
    abort();
  }
  s_resume_chunks[s_resume_chunk_count++] = points;
}

static int resume_point_cmp(const void *a, const void *b) {
  const RecompResumePoint *x = a, *y = b;
  if (x->guest != y->guest) return x->guest < y->guest ? -1 : 1;
  // The function that holds the landing pad (greatest entry at or below it) first.
  const bool xin = x->fn <= x->guest, yin = y->fn <= y->guest;
  if (xin != yin) return xin ? -1 : 1;
  if (x->fn != y->fn) return x->fn > y->fn ? -1 : 1;
  return 0;
}

static void resume_table_build(void) {
  size_t n = 0;
  for (size_t c = 0; c < s_resume_chunk_count; c++) {
    for (const RecompResumePoint *p = s_resume_chunks[c]; p->guest; p++) n++;
  }
  if (!n) return;
  s_resume_table = malloc(n * sizeof *s_resume_table);
  if (!s_resume_table) {
    fprintf(stderr, "FATAL: out of memory for %zu resume points\n", n);
    abort();
  }
  n = 0;
  for (size_t c = 0; c < s_resume_chunk_count; c++) {
    for (const RecompResumePoint *p = s_resume_chunks[c]; p->guest; p++) s_resume_table[n++] = *p;
  }
  qsort(s_resume_table, n, sizeof *s_resume_table, resume_point_cmp);
  size_t out = 0;
  for (size_t i = 0; i < n; i++) {
    if (out && s_resume_table[out - 1].guest == s_resume_table[i].guest) continue;
    s_resume_table[out++] = s_resume_table[i];
  }
  s_resume_count = out;
}

uintptr_t recomp_resume_point(uint64_t guest) {
  pthread_once(&s_resume_once, resume_table_build);
  size_t lo = 0, hi = s_resume_count;
  while (lo < hi) {
    const size_t mid = lo + (hi - lo) / 2;
    if (s_resume_table[mid].guest < guest) {
      lo = mid + 1;
    } else {
      hi = mid;
    }
  }
  return lo < s_resume_count && s_resume_table[lo].guest == guest ? s_resume_table[lo].host : 0;
}

// The host frames of the active guest functions of one host entry run contiguously from the
// frame a RET left sp at up to host_fp, each {host return address, guest RSP at entry}, the
// entry RSPs increasing upwards (lifter.FunctionPrologue; contract at recomp_enter_guest).
RecompResumeTarget recomp_resolve_nonlocal_ret(GuestContext *ctx, uintptr_t host_sp, uintptr_t host_fp,
                                               uint64_t ret_addr) {
  const uint64_t rsp = ctx->rsp;
  ctx->rip = ret_addr;
  uintptr_t frame = 0;
  int skipped = 0;
  uint64_t prev = 0;
  for (uintptr_t p = host_sp; p + 16 <= host_fp; p += 16) {
    const uint64_t entry_rsp = ((const uint64_t *)p)[1];
    if (entry_rsp < prev) break; // not a guest frame: the walk left the guest frames
    if (entry_rsp >= rsp) {
      frame = p;
      break;
    }
    prev = entry_rsp;
    skipped++;
  }
  const uintptr_t pc = frame ? recomp_resume_point(ret_addr) : 0;
  if (frame && pc) return (RecompResumeTarget){pc, frame};
  if (!frame) {
    fprintf(stderr,
            "\nFATAL: guest RET to 0x%llx with RSP 0x%llx: no active guest function of this host entry "
            "owns that stack frame (%d frames walked)\n",
            (unsigned long long)ret_addr, (unsigned long long)rsp, skipped);
  } else {
    fprintf(stderr,
            "\nFATAL: guest RET to 0x%llx with RSP 0x%llx leaves %d guest frames, but 0x%llx is no resume "
            "point (exception landing pad) of the recompiled code\n",
            (unsigned long long)ret_addr, (unsigned long long)rsp, skipped, (unsigned long long)ret_addr);
  }
  recomp_dump_guest_context(ctx);
  fflush(stderr);
  abort();
}

// C backend only: recompiled C functions push UnwindFrames; assembly code never does.
void recomp_unwind_to(GuestContext *ctx, uint64_t target_ip) {
  ctx->rip = target_ip;
  UnwindFrame *f = ctx->unwind_frame;
  while (f) {
    if (target_ip >= f->fn_start && target_ip < f->fn_end) {
      ctx->unwind_frame = f;
      longjmp(f->buf, 1);
    }
    f = f->prev;
  }
  fprintf(stderr,
          "FATAL: Unwind target 0x%llx not found in active unwind frames!\n",
          (unsigned long long)target_ip);
  abort();
}

void ps4_gnm_guest_remapped(uint64_t addr, uint64_t size) __attribute__((weak));
static _Atomic bool g_vm_releasing = false; // recomp_vm_release_unmapped runs

// Memory was mapped at guest [addr, addr + size): the renderer drops its buffers over the range, which may
// hold the pages recomp_vm_release_unmapped replaced. A reservation maps nothing.
static void vm_note_mapped(uint64_t addr, uint64_t size, const char *name) {
  if (atomic_load_explicit(&g_vm_releasing, memory_order_relaxed) && ps4_gnm_guest_remapped &&
      !(name && strcmp(name, "reserved") == 0))
    ps4_gnm_guest_remapped(addr, size);
}

uint64_t recomp_vm_release_unmapped(GuestContext *ctx, uint64_t *cursor, size_t max) {
  if (!ctx || !cursor)
    return 0;
  atomic_store_explicit(&g_vm_releasing, true, memory_order_relaxed);
  return recomp_vm_release_step(ctx->process_ctx ? ctx->process_ctx : ctx, cursor, max);
}

static _Atomic int g_discard_on = -1; // PS4_GUEST_DISCARD, read once
static _Atomic uint64_t g_discard_calls[RECOMP_DISCARD_SITES], g_discard_bytes[RECOMP_DISCARD_SITES];

int recomp_guest_discard_on(void) {
  int on = atomic_load_explicit(&g_discard_on, memory_order_relaxed);
  if (on < 0) {
    on = recomp_guest_discard_word(getenv("PS4_GUEST_DISCARD"));
    atomic_store_explicit(&g_discard_on, on, memory_order_relaxed);
  }
  return on;
}

int recomp_guest_discard(GuestContext *ctx, uint64_t addr, uint64_t len, int site) {
  if (!recomp_guest_discard_on() || !ctx || site < 0 || site >= RECOMP_DISCARD_SITES)
    return 0;
  GuestContext *proc = ctx->process_ctx ? ctx->process_ctx : ctx;
  if (!proc->mem_base || len == 0 || addr >= proc->mem_size || len > proc->mem_size - addr)
    return 1; // nothing of ours to give back (the old path did nothing either)
  // from now on new mappings drop the renderer's buffers over them, as after recomp_vm_release_unmapped
  atomic_store_explicit(&g_vm_releasing, true, memory_order_relaxed);
  const uint64_t back = recomp_vm_drop_pages(proc->mem_base + addr, len);
  atomic_fetch_add_explicit(&g_discard_calls[site], 1, memory_order_relaxed);
  atomic_fetch_add_explicit(&g_discard_bytes[site], back, memory_order_relaxed);
  // a range that stays mapped (decommit, part of a mapping, madvise): the renderer's buffers over it hold old pages
  if (back && site != RECOMP_DISCARD_MUNMAP && ps4_gnm_guest_remapped)
    ps4_gnm_guest_remapped(addr, len);
  return 1;
}

void recomp_guest_discard_stats(uint64_t calls[RECOMP_DISCARD_SITES], uint64_t bytes[RECOMP_DISCARD_SITES]) {
  for (int i = 0; i < RECOMP_DISCARD_SITES; i++) {
    calls[i] = atomic_load_explicit(&g_discard_calls[i], memory_order_relaxed);
    bytes[i] = atomic_load_explicit(&g_discard_bytes[i], memory_order_relaxed);
  }
}

uint64_t recomp_vm_alloc_named_aligned(GuestContext *ctx, size_t size,
                                       size_t alignment, int prot, int flags,
                                       const char *name) {
  if (!ctx || size == 0)
    return (uint64_t)-1;
#if defined(__APPLE__)
  if (alignment < 16384)
    alignment = 16384;
#else
  if (alignment < 4096)
    alignment = 4096;
#endif
  GuestContext *proc = ctx->process_ctx ? ctx->process_ctx : ctx;
  size_t aligned_size = (size + alignment - 1) & ~(alignment - 1);

  printf("[ps4-vm] recomp_vm_alloc_named_aligned (%s): size=%zu (%.2f MB) "
         "align=%zu flags=0x%x\n",
         name ? name : "null", size, (double)size / (1024.0 * 1024.0),
         alignment, flags);
  fflush(stdout);

  pthread_mutex_lock(&proc->vm_mutex);

  GuestVMExtent *curr = proc->vm_extents;
  GuestVMExtent *best = NULL;
  uint64_t best_aligned_addr = 0;

  // Pass 1: search in preferred region
  while (curr) {
    if (curr->is_free) {
      uint64_t cand_addr = (curr->addr + alignment - 1) & ~(alignment - 1);
      if (cand_addr >= curr->addr &&
          (cand_addr + aligned_size) <= (curr->addr + curr->size)) {
        if (curr->addr < 0x800000000ULL || (flags & 0x80) ||
            (name && strstr(name, "pool"))) {
          if (!best || curr->size < best->size) {
            best = curr;
            best_aligned_addr = cand_addr;
            if (curr->size == aligned_size && cand_addr == curr->addr)
              break;
          }
        }
      }
    }
    curr = curr->next;
  }

  // Pass 2: if preferred region is exhausted, allow any free extent in virtual
  // space
  if (!best) {
    curr = proc->vm_extents;
    while (curr) {
      if (curr->is_free) {
        uint64_t cand_addr = (curr->addr + alignment - 1) & ~(alignment - 1);
        if (cand_addr >= curr->addr &&
            (cand_addr + aligned_size) <= (curr->addr + curr->size)) {
          if (!best || curr->size < best->size) {
            best = curr;
            best_aligned_addr = cand_addr;
            if (curr->size == aligned_size && cand_addr == curr->addr)
              break;
          }
        }
      }
      curr = curr->next;
    }
  }

  if (!best) {
    fprintf(stderr,
            "[vmm] ERROR: recomp_vm_alloc_named_aligned failed to find extent "
            "for size=%zu (0x%zx), align=%zu, name=%s\n",
            size, size, alignment, name ? name : "(null)");
    curr = proc->vm_extents;
    while (curr) {
      if (curr->is_free) {
        fprintf(stderr, "  [free extent] addr=0x%llx size=%zu (0x%zx)\n",
                (unsigned long long)curr->addr, curr->size, curr->size);
      }
      curr = curr->next;
    }
    pthread_mutex_unlock(&proc->vm_mutex);
    return (uint64_t)-1;
  }

  // Split leading padding if best_aligned_addr > best->addr
  if (best_aligned_addr > best->addr) {
    GuestVMExtent *prefix = (GuestVMExtent *)calloc(1, sizeof(GuestVMExtent));
    if (!prefix) {
      pthread_mutex_unlock(&proc->vm_mutex);
      return (uint64_t)-1;
    }
    prefix->addr = best->addr;
    prefix->size = best_aligned_addr - best->addr;
    prefix->is_free = true;
    prefix->prev = best->prev;
    prefix->next = best;
    if (best->prev) {
      best->prev->next = prefix;
    } else {
      proc->vm_extents = prefix;
    }
    best->prev = prefix;
    best->addr = best_aligned_addr;
    best->size -= prefix->size;
  }

  // Split trailing remainder
  if (best->size > aligned_size) {
    GuestVMExtent *split = (GuestVMExtent *)calloc(1, sizeof(GuestVMExtent));
    if (split) {
      split->addr = best->addr + aligned_size;
      split->size = best->size - aligned_size;
      split->is_free = true;
      split->prev = best;
      split->next = best->next;
      if (best->next) {
        best->next->prev = split;
      }
      best->next = split;
      best->size = aligned_size;
    }
  }

  best->is_free = false;
  best->is_reserved = (name && (strcmp(name, "reserved") == 0 || strstr(name, "reserved") != NULL));
  best->prot = prot;
  best->flags = flags;
  if (name) {
    strncpy(best->name, name, sizeof(best->name) - 1);
    best->name[sizeof(best->name) - 1] = '\0';
  } else {
    best->name[0] = '\0';
  }
  uint64_t res = best->addr;
  recomp_vm_note_change();
  pthread_mutex_unlock(&proc->vm_mutex);
  // printed after the unlock: stdout may block, and vm_mutex is also taken by the renderer
  printf("[ps4-vm] recomp_vm_alloc_named_aligned SUCCESS: addr=0x%llx\n",
         (unsigned long long)res);
  fflush(stdout);
  vm_note_mapped(res, size, name);
  return res;
}

uint64_t recomp_vm_alloc_named(GuestContext *ctx, size_t size, int prot,
                               int flags, const char *name) {
  return recomp_vm_alloc_named_aligned(ctx, size, 4096, prot, flags, name);
}

uint64_t recomp_vm_alloc(GuestContext *ctx, size_t size) {
  return recomp_vm_alloc_named(ctx, size, PROT_READ | PROT_WRITE, 0, "anon");
}

uint64_t recomp_vm_alloc_fixed(GuestContext *ctx, uint64_t desired_addr,
                               size_t size, int prot, int flags,
                               const char *name) {
  if (!ctx || size == 0)
    return (uint64_t)-1;
  GuestContext *proc = ctx->process_ctx ? ctx->process_ctx : ctx;
  uint64_t aligned_addr = desired_addr & ~4095ULL;
  size_t aligned_size = (size + 4095ULL) & ~4095ULL;

  if (aligned_addr + aligned_size > proc->mem_size ||
      aligned_addr + aligned_size < aligned_addr) {
    return (uint64_t)-1;
  }

  pthread_mutex_lock(&proc->vm_mutex);

  GuestVMExtent *curr = proc->vm_extents;
  while (curr) {
    if ((curr->is_free || curr->is_reserved || (curr->name[0] && strstr(curr->name, "reserved"))) &&
        curr->addr <= aligned_addr &&
        (curr->addr + curr->size) >= (aligned_addr + aligned_size)) {
      break;
    }
    curr = curr->next;
  }

  if (!curr) {
    pthread_mutex_unlock(&proc->vm_mutex);
    return (uint64_t)-1;
  }

  bool was_reserved = curr->is_reserved || (curr->name[0] && strstr(curr->name, "reserved") != NULL);
  char parent_name[32];
  strncpy(parent_name, curr->name, sizeof(parent_name));
  parent_name[sizeof(parent_name) - 1] = '\0';

  // Split leading part if desired_addr > curr->addr
  if (aligned_addr > curr->addr) {
    GuestVMExtent *prefix = (GuestVMExtent *)calloc(1, sizeof(GuestVMExtent));
    if (!prefix) {
      pthread_mutex_unlock(&proc->vm_mutex);
      return (uint64_t)-1;
    }
    prefix->addr = curr->addr;
    prefix->size = aligned_addr - curr->addr;
    prefix->is_free = !was_reserved;
    prefix->is_reserved = was_reserved;
    if (was_reserved) {
      strncpy(prefix->name, parent_name, sizeof(prefix->name) - 1);
    }
    prefix->prev = curr->prev;
    prefix->next = curr;
    if (curr->prev) {
      curr->prev->next = prefix;
    } else {
      proc->vm_extents = prefix;
    }
    curr->prev = prefix;
    curr->addr = aligned_addr;
    curr->size -= prefix->size;
  }

  // Split trailing part if curr->size > aligned_size
  if (curr->size > aligned_size) {
    GuestVMExtent *suffix = (GuestVMExtent *)calloc(1, sizeof(GuestVMExtent));
    if (suffix) {
      suffix->addr = curr->addr + aligned_size;
      suffix->size = curr->size - aligned_size;
      suffix->is_free = !was_reserved;
      suffix->is_reserved = was_reserved;
      if (was_reserved) {
        strncpy(suffix->name, parent_name, sizeof(suffix->name) - 1);
      }
      suffix->prev = curr;
      suffix->next = curr->next;
      if (curr->next) {
        curr->next->prev = suffix;
      }
      curr->next = suffix;
      curr->size = aligned_size;
    }
  }

  curr->is_free = false;
  curr->is_reserved = (name && (strcmp(name, "reserved") == 0 || strstr(name, "reserved") != NULL));
  curr->prot = prot;
  curr->flags = flags;
  if (name) {
    strncpy(curr->name, name, sizeof(curr->name) - 1);
    curr->name[sizeof(curr->name) - 1] = '\0';
  } else {
    curr->name[0] = '\0';
  }
  recomp_vm_note_change();

  pthread_mutex_unlock(&proc->vm_mutex);
  vm_note_mapped(aligned_addr, aligned_size, name);
  return aligned_addr;
}

GuestVMExtent *recomp_vm_find(GuestContext *ctx, uint64_t addr) {
  if (!ctx)
    return NULL;
  GuestContext *proc = ctx->process_ctx ? ctx->process_ctx : ctx;
  pthread_mutex_lock(&proc->vm_mutex);
  GuestVMExtent *curr = proc->vm_extents;
  while (curr) {
    if (addr >= curr->addr && addr < (curr->addr + curr->size)) {
      pthread_mutex_unlock(&proc->vm_mutex);
      return curr;
    }
    curr = curr->next;
  }
  pthread_mutex_unlock(&proc->vm_mutex);
  return NULL;
}

// ---- Provably unmapped guest ranges, for readers that must not take vm_mutex per query ----
// The GPU renderer treats a T# table entry whose T# starts in such a range as unbound. A range is
// provably unmapped when it is inside a free extent or inside a reservation that nothing was
// mapped into (an extent named "reserved": sceKernelReserveVirtualRange; mapping into it splits it
// and renames the mapped part). Everything else is mapped as far as this classification goes:
// module images and the other memory the runtime places outside the extent windows have no extent
// at all, and the protection of an extent (sceKernelMprotect may set PROT_NONE on a whole extent
// for one guard page) says nothing about whether memory is there.
// g_vm_generation changes, with vm_mutex held, whenever an extent becomes free or mapped or is
// renamed, so a reader can keep a copy of the ranges and refresh it only when it changed.
static _Atomic uint64_t g_vm_generation = 1;

void recomp_vm_note_change(void) {
  atomic_fetch_add_explicit(&g_vm_generation, 1, memory_order_release);
}

uint64_t recomp_vm_generation(void) {
  return atomic_load_explicit(&g_vm_generation, memory_order_acquire);
}

static bool vm_extent_unmapped(const GuestVMExtent *e) {
  return e->is_free || e->is_reserved || strcmp(e->name, "reserved") == 0;
}

size_t recomp_vm_unmapped_ranges(GuestContext *ctx, uint64_t (*out)[2], size_t max, uint64_t *gen) {
  if (!ctx)
    return 0;
  GuestContext *proc = ctx->process_ctx ? ctx->process_ctx : ctx;
  size_t n = 0;
  uint64_t cur_start = 0, cur_end = 0;
  bool open = false;
  pthread_mutex_lock(&proc->vm_mutex);
  if (gen)
    *gen = atomic_load_explicit(&g_vm_generation, memory_order_acquire);
  for (const GuestVMExtent *e = proc->vm_extents; e; e = e->next) {
    if (!vm_extent_unmapped(e) || e->size == 0)
      continue;
    if (open && e->addr == cur_end) {
      cur_end = e->addr + e->size; // adjacent: merge
      continue;
    }
    if (open) {
      if (n < max) {
        out[n][0] = cur_start;
        out[n][1] = cur_end;
      }
      n++;
    }
    cur_start = e->addr;
    cur_end = e->addr + e->size;
    open = true;
  }
  if (open) {
    if (n < max) {
      out[n][0] = cur_start;
      out[n][1] = cur_end;
    }
    n++;
  }
  pthread_mutex_unlock(&proc->vm_mutex);
  return n;
}

void ps4_direct_mem_on_unmap(GuestContext *ctx, uint64_t addr, size_t size);

// Splits the non-free extent that strictly contains `at` into [addr, at) and [at, end); both
// halves keep every attribute (name, prot, flags, mtype). Caller holds vm_mutex. Returns false
// only when memory for the second half is unavailable (nothing is changed then).
bool recomp_vm_split_extent_at(GuestContext *proc, uint64_t at) {
  for (GuestVMExtent *e = proc->vm_extents; e; e = e->next) {
    if (e->is_free || at <= e->addr || at >= e->addr + e->size)
      continue;
    GuestVMExtent *tail = (GuestVMExtent *)calloc(1, sizeof(*tail));
    if (!tail)
      return false;
    *tail = *e;
    tail->addr = at;
    tail->size = e->addr + e->size - at;
    tail->prev = e;
    e->size = at - e->addr;
    e->next = tail;
    if (tail->next)
      tail->next->prev = tail;
    return true;
  }
  return true; // no extent to split: the boundary already exists (or is in a hole)
}

// Merges free extents that touch, for the extents overlapping [start, end] plus one neighbour
// on each side. Caller holds vm_mutex.
static void vm_coalesce_free(GuestContext *proc, uint64_t start, uint64_t end) {
  GuestVMExtent *e = proc->vm_extents;
  while (e && e->addr + e->size < start)
    e = e->next;
  if (e && e->prev)
    e = e->prev;
  while (e && e->next && e->addr <= end) {
    GuestVMExtent *n = e->next;
    if (e->is_free && n->is_free && e->addr + e->size == n->addr) {
      e->size += n->size;
      e->next = n->next;
      if (n->next)
        n->next->prev = e;
      free(n);
    } else {
      e = n;
    }
  }
}

static bool vm_pool_alike(const GuestVMExtent *a, const GuestVMExtent *b) {
  return !a->is_free && !b->is_free && a->addr + a->size == b->addr && a->is_reserved == b->is_reserved &&
         a->prot == b->prot && a->flags == b->flags && a->mtype == b->mtype && strcmp(a->name, b->name) == 0 &&
         strncmp(a->name, "pool_", 5) == 0;
}

// sceKernelMemoryPoolCommit/Decommit: marks the pool memory in [addr, addr+size) committed or
// reserved again, which is what VirtualQuery names and the renderer's mapped-address check read.
// Titles commit in 64 KiB blocks, so extents that end up alike are merged again. A range outside
// every extent is left alone. Returns 0, or -1 when memory for the bookkeeping is unavailable.
int recomp_vm_pool_set_committed(GuestContext *ctx, uint64_t addr, size_t size, bool committed) {
  if (!ctx || size == 0 || addr + size < addr)
    return -1;
  GuestContext *proc = ctx->process_ctx ? ctx->process_ctx : ctx;
  const uint64_t start = addr & ~4095ULL;
  const uint64_t end = (addr + size + 4095ULL) & ~4095ULL;

  pthread_mutex_lock(&proc->vm_mutex);
  if (!recomp_vm_split_extent_at(proc, start) || !recomp_vm_split_extent_at(proc, end)) {
    pthread_mutex_unlock(&proc->vm_mutex);
    return -1;
  }
  for (GuestVMExtent *e = proc->vm_extents; e; e = e->next) {
    if (e->is_free || e->addr < start || e->addr + e->size > end ||
        (!e->is_reserved && strncmp(e->name, "pool_", 5) != 0))
      continue;
    e->is_reserved = !committed;
    snprintf(e->name, sizeof(e->name), "%s", committed ? "pool_committed" : "pool_reserved");
  }
  for (GuestVMExtent *e = proc->vm_extents; e && e->next && e->addr <= end;) {
    GuestVMExtent *n = e->next;
    if (e->addr + e->size >= start && vm_pool_alike(e, n)) {
      e->size += n->size;
      e->next = n->next;
      if (n->next)
        n->next->prev = e;
      free(n);
    } else {
      e = n;
    }
  }
  recomp_vm_note_change();
  pthread_mutex_unlock(&proc->vm_mutex);
  return 0;
}

// munmap over [addr, addr+size) (page-widened). Every mapped extent in the range is freed,
// also when the range spans several extents (a mapping that was split, e.g. by
// sceKernelMtypeprotect, is several) or crosses a hole; the parts of extents outside the range
// stay as they were with all their attributes; unmapped parts are skipped. The whole change is
// made under one vm_mutex hold per phase and no range is ever freed by address twice:
//  1. (locked) split the extents at both ends, note the mapped ranges inside;
//  2. (unlocked, the ranges are still allocated so nobody can take them) detach direct-memory
//     aliases and release the host pages, once per mapped range (ps4_direct_mem_on_unmap takes
//     the direct-memory lock, which is held while mapping calls into the allocator, so it must
//     not run under vm_mutex);
//  3. (locked) mark the ranges free and merge neighbours.
// Returns 0, or -1 for bad arguments or when memory for the bookkeeping is unavailable (the
// extents are then unchanged apart from harmless splits).
int recomp_vm_free(GuestContext *ctx, uint64_t addr, size_t size) {
  if (!ctx || addr == 0 || size == 0)
    return -1;
  GuestContext *proc = ctx->process_ctx ? ctx->process_ctx : ctx;
  const uint64_t start = addr & ~4095ULL;
  const uint64_t end = start + ((size + 4095ULL) & ~4095ULL);
  if (end < start)
    return -1;

  pthread_mutex_lock(&proc->vm_mutex);
  if (!recomp_vm_split_extent_at(proc, start) || !recomp_vm_split_extent_at(proc, end)) {
    pthread_mutex_unlock(&proc->vm_mutex);
    return -1;
  }
  size_t n = 0;
  for (GuestVMExtent *e = proc->vm_extents; e; e = e->next)
    if (!e->is_free && e->addr >= start && e->addr + e->size <= end)
      n++;
  if (n == 0) {
    pthread_mutex_unlock(&proc->vm_mutex);
    return 0;
  }
  struct Range {
    uint64_t addr, size;
  } *ranges = (struct Range *)malloc(n * sizeof(*ranges));
  if (!ranges) {
    pthread_mutex_unlock(&proc->vm_mutex);
    return -1;
  }
  size_t k = 0;
  for (GuestVMExtent *e = proc->vm_extents; e && k < n; e = e->next)
    if (!e->is_free && e->addr >= start && e->addr + e->size <= end) {
      ranges[k].addr = e->addr;
      ranges[k].size = e->size;
      k++;
    }
  pthread_mutex_unlock(&proc->vm_mutex);

  for (size_t i = 0; i < k; i++) {
    ps4_direct_mem_on_unmap(proc, ranges[i].addr, ranges[i].size);
    if (recomp_guest_discard(proc, ranges[i].addr, ranges[i].size, RECOMP_DISCARD_MUNMAP))
      continue;
    if (proc->mem_base && ranges[i].addr + ranges[i].size <= proc->mem_size) {
#if defined(__APPLE__) || defined(__linux__)
      madvise(proc->mem_base + ranges[i].addr, ranges[i].size, MADV_DONTNEED);
#endif
    }
  }

  pthread_mutex_lock(&proc->vm_mutex);
  for (size_t i = 0; i < k; i++)
    for (GuestVMExtent *e = proc->vm_extents; e; e = e->next)
      if (!e->is_free && e->addr >= ranges[i].addr && e->addr + e->size <= ranges[i].addr + ranges[i].size) {
        e->is_free = true;
        e->is_reserved = false;
        e->name[0] = '\0';
      }
  vm_coalesce_free(proc, start, end);
  recomp_vm_note_change();
  pthread_mutex_unlock(&proc->vm_mutex);
  free(ranges);
  return 0;
}

// A thread context whose stack is either allocated here (user_stack == 0: stack_size bytes
// below its TLS area and TCB) or the guest's own [user_stack, user_stack + stack_size), for a
// thread attribute with a stack address (shadPS4 ThreadState::CreateStack, RunThread). The
// context's stack_base/stack_alloc_size describe what recomp_free_thread_context releases.
static GuestContext *create_thread_context(GuestContext *parent, uint64_t stack_size,
                                           uint64_t user_stack) {
  if (!parent)
    return NULL;
  if (stack_size == 0)
    stack_size = 2 * 1024 * 1024; // 2MB default stack
  GuestContext *proc = parent->process_ctx ? parent->process_ctx : parent;

  uint64_t tls_size = proc->static_tls_size ? proc->static_tls_size : 0x1000ULL;
  tls_size = (tls_size + 0xFFFULL) & ~0xFFFULL;

  // Allocate stack (unless the guest gave one), TLS area and TCB (64KB) via VM extent allocator
  const uint64_t own_stack = user_stack ? 0 : stack_size;
  size_t alloc_total = own_stack + tls_size + 0x10000ULL;
  uint64_t stack_base = recomp_vm_alloc(proc, alloc_total);
  if (stack_base == (uint64_t)-1) {
    fprintf(stderr,
            "[ps4-recomp] FATAL: out of guest memory for new thread stack\n");
    return NULL;
  }
  uint64_t tcb_base = stack_base + own_stack + tls_size;

  // Static TLS area for the new thread [tcb_base - tls_size, tcb_base): zeroed, with every
  // module's .tdata template in its block (recomp_init_tls_modules).
  tls_init_area(parent->mem_base, tcb_base, tls_size);

  // Initialize FS TCB base and stack canary
  *(uint64_t *)(parent->mem_base + tcb_base) = tcb_base;
  *(uint64_t *)(parent->mem_base + tcb_base + 0x28ULL) = 0x595e9fbd94fda766ULL;

  GuestContext *t_ctx = (GuestContext *)calloc(1, sizeof(GuestContext));
  if (!t_ctx)
    return NULL;

  *(uint64_t *)(parent->mem_base + tcb_base + RECOMP_TCB_CTX_SLOT) = (uint64_t)t_ctx;

  t_ctx->mem_base = parent->mem_base;
  t_ctx->mem_size = parent->mem_size;
  t_ctx->heap_ptr = parent->heap_ptr;
  t_ctx->fs_base = tcb_base;
  t_ctx->process_ctx = proc;
  t_ctx->stack_base = stack_base;
  t_ctx->stack_alloc_size = alloc_total;
  if (user_stack)
    t_ctx->rsp = (user_stack + stack_size) & ~0xFULL;
  else
    t_ctx->rsp = (stack_base + stack_size - 0x100ULL) & ~0xFFULL;
  t_ctx->rbp = t_ctx->rsp;
  // The creator's control words, as FreeBSD's cpu_copy_thread copies the user FPU state at
  // thr_new; the guest entry trampoline applies mxcsr to FPCR (RMode, FZ).
  t_ctx->fpu_cw = parent->fpu_cw;
  t_ctx->mxcsr = parent->mxcsr;
  t_ctx->static_tls_size = proc->static_tls_size;

  return t_ctx;
}

GuestContext *recomp_create_thread_context(GuestContext *parent, uint64_t stack_size) {
  return create_thread_context(parent, stack_size, 0);
}

GuestContext *recomp_create_thread_context_on_stack(GuestContext *parent, uint64_t stack_addr,
                                                    uint64_t stack_size) {
  if (!stack_addr)
    return NULL;
  return create_thread_context(parent, stack_size, stack_addr);
}

void recomp_free_thread_context(GuestContext *ctx) {
  if (!ctx)
    return;
  GuestContext *proc = ctx->process_ctx ? ctx->process_ctx : ctx;
  if (ctx->stack_base && ctx->stack_alloc_size > 0 && ctx != proc) {
    recomp_vm_free(proc, ctx->stack_base, ctx->stack_alloc_size);
  }
  free(ctx);
}

// ============================================================================
// AES-NI and PCLMULQDQ Helpers
// ============================================================================

xmm_reg_t recomp_pclmulqdq(uint64_t a, uint64_t b) {
  xmm_reg_t res = {0};
#if (defined(__aarch64__) || defined(__arm64__))
  poly64_t pa = (poly64_t)a;
  poly64_t pb = (poly64_t)b;
  poly128_t r = vmull_p64(pa, pb);
  memcpy(&res, &r, 16);
#else
  uint64_t lo = 0, hi = 0;
  for (int i = 0; i < 64; i++) {
    if ((b >> i) & 1) {
      lo ^= (a << i);
      if (i > 0) {
        hi ^= (a >> (64 - i));
      }
    }
  }
  res.u64[0] = lo;
  res.u64[1] = hi;
#endif
  return res;
}

static const uint8_t aes_sbox[256] = {
  0x63, 0x7c, 0x77, 0x7b, 0xf2, 0x6b, 0x6f, 0xc5, 0x30, 0x01, 0x67, 0x2b, 0xfe, 0xd7, 0xab, 0x76,
  0xca, 0x82, 0xc9, 0x7d, 0xfa, 0x59, 0x47, 0xf0, 0xad, 0xd4, 0xa2, 0xaf, 0x9c, 0xa4, 0x72, 0xc0,
  0xb7, 0xfd, 0x93, 0x26, 0x36, 0x3f, 0xf7, 0xcc, 0x34, 0xa5, 0xe5, 0xf1, 0x71, 0xd8, 0x31, 0x15,
  0x04, 0xc7, 0x23, 0xc3, 0x18, 0x96, 0x05, 0x9a, 0x07, 0x12, 0x80, 0xe2, 0xeb, 0x27, 0xb2, 0x75,
  0x09, 0x83, 0x2c, 0x1a, 0x1b, 0x6e, 0x5a, 0xa0, 0x52, 0x3b, 0xd6, 0xb3, 0x29, 0xe3, 0x2f, 0x84,
  0x53, 0xd1, 0x00, 0xed, 0x20, 0xfc, 0xb1, 0x5b, 0x6a, 0xcb, 0xbe, 0x39, 0x4a, 0x4c, 0x58, 0xcf,
  0xd0, 0xef, 0xaa, 0xfb, 0x43, 0x4d, 0x33, 0x85, 0x45, 0xf9, 0x02, 0x7f, 0x50, 0x3c, 0x9f, 0xa8,
  0x51, 0xa3, 0x40, 0x8f, 0x92, 0x9d, 0x38, 0xf5, 0xbc, 0xb6, 0xda, 0x21, 0x10, 0xff, 0xf3, 0xd2,
  0xcd, 0x0c, 0x13, 0xec, 0x5f, 0x97, 0x44, 0x17, 0xc4, 0xa7, 0x7e, 0x3d, 0x64, 0x5d, 0x19, 0x73,
  0x60, 0x81, 0x4f, 0xdc, 0x22, 0x2a, 0x90, 0x88, 0x46, 0xee, 0xb8, 0x14, 0xde, 0x5e, 0x0b, 0xdb,
  0xe0, 0x32, 0x3a, 0x0a, 0x49, 0x06, 0x24, 0x5c, 0xc2, 0xd3, 0xac, 0x62, 0x91, 0x95, 0xe4, 0x79,
  0xe7, 0xc8, 0x37, 0x6d, 0x8d, 0xd5, 0x4e, 0xa9, 0x6c, 0x56, 0xf4, 0xea, 0x65, 0x7a, 0xae, 0x08,
  0xba, 0x78, 0x25, 0x2e, 0x1c, 0xa6, 0xb4, 0xc6, 0xe8, 0xdd, 0x74, 0x1f, 0x4b, 0xbd, 0x8b, 0x8a,
  0x70, 0x3e, 0xb5, 0x66, 0x48, 0x03, 0xf6, 0x0e, 0x61, 0x35, 0x57, 0xb9, 0x86, 0xc1, 0x1d, 0x9e,
  0xe1, 0xf8, 0x98, 0x11, 0x69, 0xd9, 0x8e, 0x94, 0x9b, 0x1e, 0x87, 0xe9, 0xce, 0x55, 0x28, 0xdf,
  0x8c, 0xa1, 0x89, 0x0d, 0xbf, 0xe6, 0x42, 0x68, 0x41, 0x99, 0x2d, 0x0f, 0xb0, 0x54, 0xbb, 0x16
};

static const uint8_t aes_inv_sbox[256] = {
  0x52, 0x09, 0x6a, 0xd5, 0x30, 0x36, 0xa5, 0x38, 0xbf, 0x40, 0xa3, 0x9e, 0x81, 0xf3, 0xd7, 0xfb,
  0x7c, 0xe3, 0x39, 0x82, 0x9b, 0x2f, 0xff, 0x87, 0x34, 0x8e, 0x43, 0x44, 0xc4, 0xde, 0xe9, 0xcb,
  0x54, 0x7b, 0x94, 0x32, 0xa6, 0xc2, 0x23, 0x3d, 0xee, 0x4c, 0x95, 0x0b, 0x42, 0xfa, 0xc3, 0x4e,
  0x08, 0x2e, 0xa1, 0x66, 0x28, 0xd9, 0x24, 0xb2, 0x76, 0x5b, 0xa2, 0x49, 0x6d, 0x8b, 0xd1, 0x25,
  0x72, 0xf8, 0xf6, 0x64, 0x86, 0x68, 0x98, 0x16, 0xd4, 0xa4, 0x5c, 0xcc, 0x5d, 0x65, 0xb6, 0x92,
  0x6c, 0x70, 0x48, 0x50, 0xfd, 0xed, 0xb9, 0xda, 0x5e, 0x15, 0x46, 0x57, 0xa7, 0x8d, 0x9d, 0x84,
  0x90, 0xd8, 0xab, 0x00, 0x8c, 0xbc, 0xd3, 0x0a, 0xf7, 0xe4, 0x58, 0x05, 0xb8, 0xb3, 0x45, 0x06,
  0xd0, 0x2c, 0x1e, 0x8f, 0xca, 0x3f, 0x0f, 0x02, 0xc1, 0xaf, 0xbd, 0x03, 0x01, 0x13, 0x8a, 0x6b,
  0x3a, 0x91, 0x11, 0x41, 0x4f, 0x67, 0xdc, 0xea, 0x97, 0xf2, 0xcf, 0xce, 0xf0, 0xb4, 0xe6, 0x73,
  0x96, 0xac, 0x74, 0x22, 0xe7, 0xad, 0x35, 0x85, 0xe2, 0xf9, 0x37, 0xe8, 0x1c, 0x75, 0xdf, 0x6e,
  0x47, 0xf1, 0x1a, 0x71, 0x1d, 0x29, 0xc5, 0x89, 0x6f, 0xb7, 0x62, 0x0e, 0xaa, 0x18, 0xbe, 0x1b,
  0xfc, 0x56, 0x3e, 0x4b, 0xc6, 0xd2, 0x79, 0x20, 0x9a, 0xdb, 0xc0, 0xfe, 0x78, 0xcd, 0x5a, 0xf4,
  0x1f, 0xdd, 0xa8, 0x33, 0x88, 0x07, 0xc7, 0x31, 0xb1, 0x12, 0x10, 0x59, 0x27, 0x80, 0xec, 0x5f,
  0x60, 0x51, 0x7f, 0xa9, 0x19, 0xb5, 0x4a, 0x0d, 0x2d, 0xe5, 0x7a, 0x9f, 0x93, 0xc9, 0x9c, 0xef,
  0xa0, 0xe0, 0x3b, 0x4d, 0xae, 0x2a, 0xf5, 0xb0, 0xc8, 0xeb, 0xbb, 0x3c, 0x83, 0x53, 0x99, 0x61,
  0x17, 0x2b, 0x04, 0x7e, 0xba, 0x77, 0xd6, 0x26, 0xe1, 0x69, 0x14, 0x63, 0x55, 0x21, 0x0c, 0x7d
};

static inline uint8_t aes_xtime(uint8_t x) {
  return (uint8_t)((x << 1) ^ ((x & 0x80) ? 0x1B : 0));
}

static inline void aes_mix_column(uint8_t *col) {
  uint8_t a0 = col[0], a1 = col[1], a2 = col[2], a3 = col[3];
  col[0] = aes_xtime(a0 ^ a1) ^ a1 ^ a2 ^ a3;
  col[1] = aes_xtime(a1 ^ a2) ^ a2 ^ a3 ^ a0;
  col[2] = aes_xtime(a2 ^ a3) ^ a3 ^ a0 ^ a1;
  col[3] = aes_xtime(a3 ^ a0) ^ a0 ^ a1 ^ a2;
}

static inline uint8_t aes_mul_gf(uint8_t a, uint8_t b) {
  uint8_t p = 0;
  for (int i = 0; i < 8; i++) {
    if (b & 1) p ^= a;
    uint8_t hi = a & 0x80;
    a <<= 1;
    if (hi) a ^= 0x1B;
    b >>= 1;
  }
  return p;
}

static inline void aes_inv_mix_column(uint8_t *col) {
  uint8_t a0 = col[0], a1 = col[1], a2 = col[2], a3 = col[3];
  col[0] = aes_mul_gf(a0, 0x0E) ^ aes_mul_gf(a1, 0x0B) ^ aes_mul_gf(a2, 0x0D) ^ aes_mul_gf(a3, 0x09);
  col[1] = aes_mul_gf(a0, 0x09) ^ aes_mul_gf(a1, 0x0E) ^ aes_mul_gf(a2, 0x0B) ^ aes_mul_gf(a3, 0x0D);
  col[2] = aes_mul_gf(a0, 0x0D) ^ aes_mul_gf(a1, 0x09) ^ aes_mul_gf(a2, 0x0E) ^ aes_mul_gf(a3, 0x0B);
  col[3] = aes_mul_gf(a0, 0x0B) ^ aes_mul_gf(a1, 0x0D) ^ aes_mul_gf(a2, 0x09) ^ aes_mul_gf(a3, 0x0E);
}

xmm_reg_t recomp_vaesenc(xmm_reg_t s1, xmm_reg_t s2) {
  xmm_reg_t state;
  state.u8[0]  = aes_sbox[s1.u8[0]];
  state.u8[4]  = aes_sbox[s1.u8[4]];
  state.u8[8]  = aes_sbox[s1.u8[8]];
  state.u8[12] = aes_sbox[s1.u8[12]];

  state.u8[1]  = aes_sbox[s1.u8[5]];
  state.u8[5]  = aes_sbox[s1.u8[9]];
  state.u8[9]  = aes_sbox[s1.u8[13]];
  state.u8[13] = aes_sbox[s1.u8[1]];

  state.u8[2]  = aes_sbox[s1.u8[10]];
  state.u8[6]  = aes_sbox[s1.u8[14]];
  state.u8[10] = aes_sbox[s1.u8[2]];
  state.u8[14] = aes_sbox[s1.u8[6]];

  state.u8[3]  = aes_sbox[s1.u8[15]];
  state.u8[7]  = aes_sbox[s1.u8[3]];
  state.u8[11] = aes_sbox[s1.u8[7]];
  state.u8[15] = aes_sbox[s1.u8[11]];

  aes_mix_column(&state.u8[0]);
  aes_mix_column(&state.u8[4]);
  aes_mix_column(&state.u8[8]);
  aes_mix_column(&state.u8[12]);

  state.u64[0] ^= s2.u64[0];
  state.u64[1] ^= s2.u64[1];
  return state;
}

xmm_reg_t recomp_vaesenclast(xmm_reg_t s1, xmm_reg_t s2) {
  xmm_reg_t state;
  state.u8[0]  = aes_sbox[s1.u8[0]];
  state.u8[4]  = aes_sbox[s1.u8[4]];
  state.u8[8]  = aes_sbox[s1.u8[8]];
  state.u8[12] = aes_sbox[s1.u8[12]];

  state.u8[1]  = aes_sbox[s1.u8[5]];
  state.u8[5]  = aes_sbox[s1.u8[9]];
  state.u8[9]  = aes_sbox[s1.u8[13]];
  state.u8[13] = aes_sbox[s1.u8[1]];

  state.u8[2]  = aes_sbox[s1.u8[10]];
  state.u8[6]  = aes_sbox[s1.u8[14]];
  state.u8[10] = aes_sbox[s1.u8[2]];
  state.u8[14] = aes_sbox[s1.u8[6]];

  state.u8[3]  = aes_sbox[s1.u8[15]];
  state.u8[7]  = aes_sbox[s1.u8[3]];
  state.u8[11] = aes_sbox[s1.u8[7]];
  state.u8[15] = aes_sbox[s1.u8[11]];

  state.u64[0] ^= s2.u64[0];
  state.u64[1] ^= s2.u64[1];
  return state;
}

xmm_reg_t recomp_vaesdec(xmm_reg_t s1, xmm_reg_t s2) {
  xmm_reg_t state;
  state.u8[0]  = aes_inv_sbox[s1.u8[0]];
  state.u8[4]  = aes_inv_sbox[s1.u8[4]];
  state.u8[8]  = aes_inv_sbox[s1.u8[8]];
  state.u8[12] = aes_inv_sbox[s1.u8[12]];

  state.u8[1]  = aes_inv_sbox[s1.u8[13]];
  state.u8[5]  = aes_inv_sbox[s1.u8[1]];
  state.u8[9]  = aes_inv_sbox[s1.u8[5]];
  state.u8[13] = aes_inv_sbox[s1.u8[9]];

  state.u8[2]  = aes_inv_sbox[s1.u8[10]];
  state.u8[6]  = aes_inv_sbox[s1.u8[14]];
  state.u8[10] = aes_inv_sbox[s1.u8[2]];
  state.u8[14] = aes_inv_sbox[s1.u8[6]];

  state.u8[3]  = aes_inv_sbox[s1.u8[7]];
  state.u8[7]  = aes_inv_sbox[s1.u8[11]];
  state.u8[11] = aes_inv_sbox[s1.u8[15]];
  state.u8[15] = aes_inv_sbox[s1.u8[3]];

  aes_inv_mix_column(&state.u8[0]);
  aes_inv_mix_column(&state.u8[4]);
  aes_inv_mix_column(&state.u8[8]);
  aes_inv_mix_column(&state.u8[12]);

  state.u64[0] ^= s2.u64[0];
  state.u64[1] ^= s2.u64[1];
  return state;
}

xmm_reg_t recomp_vaesdeclast(xmm_reg_t s1, xmm_reg_t s2) {
  xmm_reg_t state;
  state.u8[0]  = aes_inv_sbox[s1.u8[0]];
  state.u8[4]  = aes_inv_sbox[s1.u8[4]];
  state.u8[8]  = aes_inv_sbox[s1.u8[8]];
  state.u8[12] = aes_inv_sbox[s1.u8[12]];

  state.u8[1]  = aes_inv_sbox[s1.u8[13]];
  state.u8[5]  = aes_inv_sbox[s1.u8[1]];
  state.u8[9]  = aes_inv_sbox[s1.u8[5]];
  state.u8[13] = aes_inv_sbox[s1.u8[9]];

  state.u8[2]  = aes_inv_sbox[s1.u8[10]];
  state.u8[6]  = aes_inv_sbox[s1.u8[14]];
  state.u8[10] = aes_inv_sbox[s1.u8[2]];
  state.u8[14] = aes_inv_sbox[s1.u8[6]];

  state.u8[3]  = aes_inv_sbox[s1.u8[7]];
  state.u8[7]  = aes_inv_sbox[s1.u8[11]];
  state.u8[11] = aes_inv_sbox[s1.u8[15]];
  state.u8[15] = aes_inv_sbox[s1.u8[3]];

  state.u64[0] ^= s2.u64[0];
  state.u64[1] ^= s2.u64[1];
  return state;
}

xmm_reg_t recomp_vaesimc(xmm_reg_t s) {
  xmm_reg_t res = s;
  aes_inv_mix_column(&res.u8[0]);
  aes_inv_mix_column(&res.u8[4]);
  aes_inv_mix_column(&res.u8[8]);
  aes_inv_mix_column(&res.u8[12]);
  return res;
}

static inline uint32_t aes_subword(uint32_t w) {
  return ((uint32_t)aes_sbox[w & 0xFF]) |
         (((uint32_t)aes_sbox[(w >> 8) & 0xFF]) << 8) |
         (((uint32_t)aes_sbox[(w >> 16) & 0xFF]) << 16) |
         (((uint32_t)aes_sbox[(w >> 24) & 0xFF]) << 24);
}

static inline uint32_t aes_rotword(uint32_t w) {
  return (w >> 8) | ((w & 0xFF) << 24);
}

xmm_reg_t recomp_vaeskeygenassist_impl(xmm_reg_t s, uint8_t rcon) {
  xmm_reg_t res = {0};
  uint32_t x1 = s.u32[1];
  uint32_t x3 = s.u32[3];
  uint32_t sw1 = aes_subword(x1);
  uint32_t sw3 = aes_subword(x3);
  res.u32[0] = sw1;
  res.u32[1] = aes_rotword(sw1) ^ (uint32_t)rcon;
  res.u32[2] = sw3;
  res.u32[3] = aes_rotword(sw3) ^ (uint32_t)rcon;
  return res;
}

void recomp_unsupported_instruction(uint64_t rip, uint64_t fn_entry, const char *inst_str) {
  fprintf(stderr, "\n=======================================================\n");
  fprintf(stderr, "FATAL: Unsupported guest instruction executed!\n");
  fprintf(stderr, "  Guest RIP:   0x%llx\n", (unsigned long long)rip);
  if (fn_entry != 0) {
    fprintf(stderr, "  Function:    fn_0x%llx (offset +0x%llx)\n",
            (unsigned long long)fn_entry,
            (unsigned long long)(rip >= fn_entry ? rip - fn_entry : 0));
  }
  if (inst_str && (uintptr_t)inst_str > 0x1000 && inst_str[0]) {
    fprintf(stderr, "  Instruction: %s\n", inst_str);
  }
  fprintf(stderr, "=======================================================\n\n");
  fflush(stderr);
  abort();
}

// ---- Long-frame counters (ps4_hitch.h) ---------------------------------------------------
#include "ps4_hitch.h"
#include <stdatomic.h>

static _Atomic uint64_t g_hitch_ns[PS4_HITCH_KINDS];

uint64_t ps4_hitch_now_ns(void) { return clock_gettime_nsec_np(CLOCK_UPTIME_RAW); }

void ps4_hitch_add_ns(int kind, uint64_t ns) {
  if ((unsigned)kind < PS4_HITCH_KINDS) atomic_fetch_add_explicit(&g_hitch_ns[kind], ns, memory_order_relaxed);
}

uint64_t ps4_hitch_take_ns(int kind) {
  return (unsigned)kind < PS4_HITCH_KINDS ? atomic_exchange_explicit(&g_hitch_ns[kind], 0, memory_order_relaxed) : 0;
}

// ---- Quit --------------------------------------------------------------------------------
// exit() would run static destructors while game threads and Metal completion handlers keep
// using the objects being destroyed (crash in RunFences on a destroyed mutex). Nothing needs to
// be written on exit except the pipeline archive; stdio buffers are flushed.
// Mach-O static links cannot leave a weak reference undefined, so the default is an empty weak
// definition; the pipeline archive module provides the strong one.
__attribute__((weak)) void ps4_gnm_pso_archive_save_for_quit(double timeout_s) { (void)timeout_s; }
// A GNM frame capture in progress (PS4_GNM_CAPTURE_FRAME) writes what it recorded; the Metal
// driver provides the strong definition.
__attribute__((weak)) void ps4_gnm_capture_save_for_quit(double timeout_s) { (void)timeout_s; }
// Whether the guest is writing a save, and how long ago it wrote the newest one (libSceSaveData).
__attribute__((weak)) bool ps4_savedata_writing(void) { return false; }
__attribute__((weak)) double ps4_savedata_write_age(void) { return -1.0; }
// Stops the guest's GPU work for good, so that the saves get the CPU; and takes the window away.
__attribute__((weak)) void ps4_gnm_hold_for_quit(void) {}
__attribute__((weak)) void ps4_metal_screen_hide_for_quit(void) {}

// ---- Guest spin-wait throttle -------------------------------------------------------------
// x86 PAUSE carries no architectural effect: the guest thread is telling the CPU that it is
// waiting for another thread to publish work. Spinning on the host keeps a core busy for nothing,
// so after a run of consecutive PAUSEs the thread sleeps briefly instead. The run resets on the
// sleep, so a spin loop that finds work within its first few iterations (the common case when the
// guest is not idle) still polls at full speed.
//
// PS4_SPIN_SLEEP_NS sets the sleep in nanoseconds; 20000 (the default) throttles, 0 disables the
// throttle and leaves PAUSE as a plain hint. PS4_SPIN_PAUSE_STREAK sets how many PAUSEs pass
// between sleeps (default 64).
//
// recomp_spin_pause_impl is called for every guest PAUSE, so it must not run any code of its own
// that may use vector registers: the assembly bridge then has to preserve only x8 and NZCV, not the
// 32 vector registers that hold the guest's xmm/ymm state. The configuration therefore happens in a
// constructor before any guest code runs, and the sleeping call, which the C library may clobber
// them in, is a separate function that runs only when the throttle fires.
static int32_t g_spin_sleep_ns;
static int32_t g_spin_streak_limit = 64;

__attribute__((constructor)) static void recomp_spin_throttle_init(void) {
  const char *ns_env = getenv("PS4_SPIN_SLEEP_NS");
  const char *streak_env = getenv("PS4_SPIN_PAUSE_STREAK");
  g_spin_sleep_ns = ns_env ? (int32_t)atoi(ns_env) : 20000;
  if (streak_env) g_spin_streak_limit = (int32_t)atoi(streak_env);
  if (g_spin_streak_limit < 1) g_spin_streak_limit = 1;
  if (g_spin_sleep_ns > 0) {
    fprintf(stderr, "[recomp] guest PAUSE throttled: %d ns sleep every %d pauses\n", g_spin_sleep_ns,
            g_spin_streak_limit);
  }
}

__attribute__((target("general-regs-only"))) bool recomp_spin_pause_impl(GuestContext *ctx) {
  if (g_spin_sleep_ns <= 0) return false;
  if (++ctx->spin_pause_streak < (uint32_t)g_spin_streak_limit) return false;
  ctx->spin_pause_streak = 0;
  return true;
}

void recomp_spin_pause_sleep(void) {
  if (g_spin_sleep_ns <= 0) return;
  struct timespec ts = {0, g_spin_sleep_ns};
  nanosleep(&ts, NULL);
}

// PS4_QUIT_SAVE_S: the most seconds a quit waits for the shader caches (default 20). A new area just
// entered leaves dozens of libraries to write.
static double quit_save_seconds(void) {
  const char *e = getenv("PS4_QUIT_SAVE_S");
  const double s = e ? atof(e) : 0.0;
  return s > 0.0 && s <= 300.0 ? s : 20.0;
}

static void host_save_for_quit(bool ends) {
  ps4_gnm_capture_save_for_quit(2.0); // needs the command processor: before it is held
  if (ends) {
    ps4_metal_screen_hide_for_quit();
    ps4_gnm_hold_for_quit();
  }
  ps4_gnm_pso_archive_save_for_quit(quit_save_seconds());
  fflush(NULL);
  ps4_log_drain_sync(1.0);
}

void ps4_host_quit(int code) {
  host_save_for_quit(true);
  _exit(code);
}

// A quit the user asked for: the guest goes on until its save is written (ps4_quit.h), then as
// ps4_host_quit. Not for the guest's own exit: the thread that would finish the save is the caller.
static _Atomic bool g_user_quit;

static void *user_quit_thread(void *arg) {
  static const ps4_quit_saves saves = {ps4_savedata_writing, ps4_savedata_write_age};
  ps4_quit_wait_for_saves(&saves);
  ps4_host_quit((int)(intptr_t)arg);
}

void ps4_host_quit_user(int code) {
  const bool main_thread = pthread_main_np() != 0;
  if (atomic_exchange(&g_user_quit, true)) {
    if (main_thread) return; // the quit is under way on its own thread
    for (;;) pause();
  }
  if (!main_thread) user_quit_thread((void *)(intptr_t)code);
  // AppKit's thread keeps running (the window stays responsive) while the save is finished
  pthread_t t;
  if (pthread_create(&t, NULL, user_quit_thread, (void *)(intptr_t)code) != 0) ps4_host_quit(code);
  pthread_detach(t);
}

int ps4_host_restart(void) {
#if defined(__APPLE__)
  char path[4096];
  uint32_t size = sizeof(path);
  if (_NSGetExecutablePath(path, &size) != 0) return ENAMETOOLONG;
  if (access(path, X_OK) != 0) return errno;

  // Only the standard descriptors, default signals: nothing of this run reaches the next one.
  posix_spawnattr_t attr;
  posix_spawn_file_actions_t files;
  sigset_t none, all;
  sigemptyset(&none);
  sigfillset(&all);
  int err = posix_spawnattr_init(&attr);
  if (err) return err;
  if ((err = posix_spawn_file_actions_init(&files)) != 0) {
    posix_spawnattr_destroy(&attr);
    return err;
  }
  err = posix_spawnattr_setflags(&attr, POSIX_SPAWN_SETEXEC | POSIX_SPAWN_CLOEXEC_DEFAULT |
                                            POSIX_SPAWN_SETSIGMASK | POSIX_SPAWN_SETSIGDEF);
  if (!err) err = posix_spawnattr_setsigmask(&attr, &none);
  if (!err) err = posix_spawnattr_setsigdefault(&attr, &all);
  for (int fd = 0; !err && fd < 3; fd++) {
    if (fcntl(fd, F_GETFD) >= 0) err = posix_spawn_file_actions_addinherit_np(&files, fd);
  }
  if (!err) {
    host_save_for_quit(false); // the game goes on if the start fails
    err = posix_spawn(NULL, path, &files, &attr, *_NSGetArgv(), *_NSGetEnviron()); // only returns on failure
  }
  posix_spawn_file_actions_destroy(&files);
  posix_spawnattr_destroy(&attr);
  return err;
#else
  return ENOTSUP;
#endif
}

int32_t module_start(size_t args, const void *argp) {
    (void)args; (void)argp;
    return 0; // SCE_OK
}

int32_t module_stop(size_t args, const void *argp) {
    (void)args; (void)argp;
    return 0; // SCE_OK
}

void shim_module_start(GuestContext *ctx) {
    ctx->rax = 0;
    SHIM_RETURN();
}

void shim_module_stop(GuestContext *ctx) {
    ctx->rax = 0;
    SHIM_RETURN();
}