// SPDX-License-Identifier: GPL-2.0-or-later

#ifndef RECOMP_RUNTIME_H
#define RECOMP_RUNTIME_H

#include "recomp_context.h"

#ifdef __cplusplus
extern "C" {
#endif

// Runtime initialization and memory layout
GuestContext *recomp_init_runtime(size_t guest_mem_sz, const uint8_t *elf_image, size_t image_size, const char *prog_name);
GuestContext *recomp_init_runtime_file(const char *image_filename, size_t requested_mem_sz, const char *prog_name);
void recomp_init_process_param(GuestContext *ctx, uint64_t proc_param_addr);
// One module's PT_TLS block in the process's static TLS area, as the generator laid it out
// (elfloader.TLSModule, FreeBSD rtld order, TLS variant II): module id's block is at
// FS - offset; its .tdata template is [vaddr, vaddr + filesz), the rest up to memsz is zero.
typedef struct RecompTlsModule {
  uint64_t id; // tls_index.module: 1, 2, ... (the executable is 1 when it has PT_TLS)
  uint64_t vaddr;
  uint64_t filesz;
  uint64_t memsz;
  uint64_t align;
  uint64_t offset;
} RecompTlsModule;
#define RECOMP_TLS_MAX_MODULES 64
// Registers the process's static TLS modules (mods[i].id == i + 1; the table is copied) and sets
// up the main thread's static TLS area below its TCB. Aborts on a malformed table.
void recomp_init_tls_modules(GuestContext *ctx, const RecompTlsModule *mods, size_t count);
// The offset below FS of module_id's static TLS block, or 0 when the process has no such module.
uint64_t recomp_tls_module_offset(uint64_t module_id);
void recomp_setup_entry_args(GuestContext *ctx, int argc, char **argv, uint64_t entry_addr);
void recomp_dispatch_external(GuestContext *ctx, uint64_t target);
// True when host pc is in recompiled guest code (the __recomp_guest section: recompiled
// functions, shim stubs, indirect-branch entry points). There the guest registers are live in
// the pinned host registers; in host code (shims, the bridge, helpers) the GuestContext holds
// what the last guest -> host transition stored. Async-signal-safe.
bool recomp_pc_in_guest_code(uint64_t pc);
// Called for every guest PAUSE from _recomp_spin_pause in the assembly bridge: counts consecutive
// pauses in the general register set only and returns true when the throttle is due to sleep.
bool recomp_spin_pause_impl(GuestContext *ctx);
// The sleeping half of the PAUSE throttle; the bridge saves the vector registers around this call.
void recomp_spin_pause_sleep(void);
// Guest longjmp: resumes the matching setjmp recorded by _recomp_guest_setjmp, or reports and
// aborts when there is none.
void shim_guest_nonlocal_jump(GuestContext *ctx);

// A point where guest code resumes after a non-local transfer (an exception landing pad):
// guest address, entry of the recompiled function the code belongs to, recompiled code.
typedef struct RecompResumePoint {
  uint64_t guest;
  uint64_t fn;
  uintptr_t host;
} RecompResumePoint;
// Registers a chunk's resume points, an array ended by an entry with guest 0. Called while the
// dispatch table is built, before guest code runs; the array must outlive the process.
void recomp_register_resume_points(const RecompResumePoint *points);
// The recompiled code of the resume point at guest address guest, 0 when there is none.
uintptr_t recomp_resume_point(uint64_t guest);
typedef struct RecompResumeTarget {
  uintptr_t pc;
  uintptr_t sp;
} RecompResumeTarget;
// _recomp_ret_mismatch: a RET left guest frames behind. ctx holds the guest GPRs (rsp: the RSP
// after the RET), host_sp is the host frame the RET left sp at, host_fp the frame of the
// recomp_enter_guest that runs this guest code, ret_addr the address the RET returns to.
// Returns the recompiled code of ret_addr and the host frame of the activation whose entry RSP
// is the first at or above ctx->rsp; reports and aborts when either is missing.
RecompResumeTarget recomp_resolve_nonlocal_ret(GuestContext *ctx, uintptr_t host_sp, uintptr_t host_fp,
                                               uint64_t ret_addr);
void recomp_free_runtime(GuestContext *ctx);
GuestContext *recomp_create_thread_context(GuestContext *parent, uint64_t stack_size);
// A thread context that runs on the guest's own stack [stack_addr, stack_addr + stack_size)
// (a thread attribute with a stack address); only its TLS area and TCB are allocated.
GuestContext *recomp_create_thread_context_on_stack(GuestContext *parent, uint64_t stack_addr,
                                                    uint64_t stack_size);
uint64_t recomp_vm_alloc(GuestContext *ctx, size_t size);
uint64_t recomp_vm_alloc_named(GuestContext *ctx, size_t size, int prot, int flags, const char *name);
uint64_t recomp_vm_alloc_named_aligned(GuestContext *ctx, size_t size, size_t alignment, int prot, int flags, const char *name);
uint64_t recomp_vm_alloc_fixed(GuestContext *ctx, uint64_t desired_addr, size_t size, int prot, int flags, const char *name);
int recomp_vm_free(GuestContext *ctx, uint64_t addr, size_t size);
bool recomp_vm_split_extent_at(GuestContext *proc, uint64_t at);
int recomp_vm_pool_set_committed(GuestContext *ctx, uint64_t addr, size_t size, bool committed);
GuestVMExtent *recomp_vm_find(GuestContext *ctx, uint64_t addr);
// Provably unmapped guest ranges (free extents and untouched reservations), sorted and merged,
// for readers that must not take vm_mutex per query: [out[i][0], out[i][1]). Writes at most max
// ranges and returns how many there are; *gen gets the generation they belong to.
size_t recomp_vm_unmapped_ranges(GuestContext *ctx, uint64_t (*out)[2], size_t max, uint64_t *gen);
// Changes whenever an extent becomes free or mapped or is renamed (recomp_vm_note_change, called
// with vm_mutex held by every such change).
uint64_t recomp_vm_generation(void);
void recomp_vm_note_change(void);
// Gives host pages of guest addresses with nothing mapped back to the host (recomp_vm_release.h): one step
// of at most max extents from *cursor on (0: the start; 0 again at the end). Returns the bytes. From the
// first call on, the renderer is told of every new mapping: its buffers over such a range hold old pages.
uint64_t recomp_vm_release_unmapped(GuestContext *ctx, uint64_t *cursor, size_t max);

// Unresolved Symbol Diagnostics & Core Stubs
typedef struct RecompUnresolvedSym {
    uint64_t addr;
    char *nid;
    char *sym_name;
    char *lib_name;
    struct RecompUnresolvedSym *next;
} RecompUnresolvedSym;

void recomp_register_unresolved(uint64_t addr, const char *nid, const char *sym_name, const char *lib_name);
const RecompUnresolvedSym *recomp_lookup_unresolved(uint64_t addr);
void recomp_unimplemented_shim(GuestContext *ctx, const char *shim_name);
void shim_unresolved_stub(GuestContext *ctx);
void recomp_unsupported_instruction(uint64_t rip, uint64_t fn_entry, const char *inst_str);

// Main thread and TLS context helpers
void recomp_init_main_thread(GuestContext *ctx);
GuestContext *recomp_get_current_ctx(void);
void recomp_set_current_ctx(GuestContext *ctx);

// Subsystem teardown and lifecycle
void recomp_free_thread_context(GuestContext *ctx);
void ps4_direct_mem_destroy(void);
void ps4_sync_destroy(void);
void ps4_videoout_destroy(void);
void ps4_equeue_destroy(void);
void ps4_metal_screen_destroy(void);
void ps4_host_run_main_loop(void);

// Ends the process from an exit path (window close, Cmd+Q) without running static
// destructors: game threads and Metal completion handlers still use global state.
void ps4_host_quit(int code) __attribute__((noreturn));
// A quit the user asked for (window close, Cmd+Q, SIGTERM): waits until the guest has finished a
// save it is writing (ps4_quit.h, at most PS4_QUIT_SAVE_CAP_S), then ps4_host_quit. On the main
// thread it returns at once and the wait runs on a thread of its own; elsewhere it does not return.
// Later calls while a quit is under way do nothing.
void ps4_host_quit_user(int code);
// Replaces the process by a fresh start of the same program, with the same arguments, environment
// and pid. Returns an errno value when that failed and the game goes on.
int ps4_host_restart(void);
// Nonzero once the crash handler runs (it ends the process with exit(1) so the logs flush): exit
// handlers and destructors that would wait for other threads or the GPU skip that work then.
int ps4_host_crashing(void);
// The crash handler (SIGSEGV, SIGBUS, SIGTRAP, SIGILL): installed by recomp_init_runtime; host
// tests install it on their own.
void recomp_install_crash_handler(void);
// Startup settings (libSceSystemService/ps4_settings.m): resolved once before the guest starts.
void ps4_host_settings_init(void);
void ps4_stall_watchdog_note_present(void); // frame stall diagnostics (PS4_STALL_WATCHDOG)
void ps4_stall_watchdog_arm(void);          // starts it at sceVideoOutOpen: the stall counts from the open
int ps4_host_setting_pro_mode(void);
// Presentation options: they change while the game runs, read them every frame.
int ps4_host_setting_upscale(void);
int ps4_host_setting_hud(void);
int ps4_host_setting_metal(void); // 0 = automatic, 3 = Metal 3, 4 = Metal 4
int ps4_host_setting_vibration(void); // rumble; read on every pad read
// The settings window as a sheet of the game window (NSWindow). Main thread only; closed runs on
// it once the window and the questions after it are gone. ps4_host_settings_available: false when
// PS4_NO_DIALOGS forbids the window.
void ps4_host_settings_show(void *ns_window, void (*closed)(void));
bool ps4_host_settings_available(void);
int ps4_host_ui_language(void); // Orbis code of the macOS user language, for the texts of the runtime
void ps4_keyboard_destroy(void);
void ps4_vfs_destroy(void);
void ps4_aio_destroy(void);
void ps4_gnmdriver_destroy(void);
void ps4_ajm_destroy(void);

// SIMD String helpers: see recomp_context.h

// AES-NI and PCLMULQDQ helpers
xmm_reg_t recomp_pclmulqdq(uint64_t a, uint64_t b);
xmm_reg_t recomp_vaesenc(xmm_reg_t s1, xmm_reg_t s2);
xmm_reg_t recomp_vaesenclast(xmm_reg_t s1, xmm_reg_t s2);
xmm_reg_t recomp_vaesdec(xmm_reg_t s1, xmm_reg_t s2);
xmm_reg_t recomp_vaesdeclast(xmm_reg_t s1, xmm_reg_t s2);
xmm_reg_t recomp_vaesimc(xmm_reg_t s);

#ifdef __cplusplus
}
#endif

#endif // RECOMP_RUNTIME_H
