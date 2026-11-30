package emitter

// trampolineAsm is the ARM64 bridge between the host C runtime and recompiled guest code
// (trampoline_arm64.s). The guest-state contract is documented at _recomp_enter_guest.
const trampolineAsm = `// ARM64 assembly bridge between the host C runtime and recompiled guest code.
.text
.p2align 2

// Stores the 16 guest GPRs to the GuestContext at \c (rax, rcx, rdx, rbx, rsp, rbp, rsi,
// rdi, r8-r15 at offsets 0x00-0x78).
.macro SAVE_GPRS c
    stp  x19, x21, [\c, #0x00]   // rax, rcx
    stp  x22, x20, [\c, #0x10]   // rdx, rbx
    stp  x26, x25, [\c, #0x20]   // rsp, rbp
    stp  x23, x24, [\c, #0x30]   // rsi, rdi
    stp  x8,  x9,  [\c, #0x40]
    stp  x10, x11, [\c, #0x50]
    stp  x12, x13, [\c, #0x60]
    stp  x14, x15, [\c, #0x70]
.endm

// xmm0-7 (the System V vector argument and return registers) to and from ctx->xmm[0-7].
.macro SAVE_XMM0_7 c
    stp  q0, q1, [\c, #0xa0]
    stp  q2, q3, [\c, #0xc0]
    stp  q4, q5, [\c, #0xe0]
    stp  q6, q7, [\c, #0x100]
.endm
.macro LOAD_XMM0_7 c
    ldp  q0, q1, [\c, #0xa0]
    ldp  q2, q3, [\c, #0xc0]
    ldp  q4, q5, [\c, #0xe0]
    ldp  q6, q7, [\c, #0x100]
.endm

// Code with the guest registers live goes to __recomp_guest, host code to __text: a signal
// handler tells them apart by PC (recomp_pc_in_guest_code). Every instruction in __recomp_guest
// runs with the pinned registers holding the guest state; everywhere else ctx holds it (or the
// live registers equal ctx).
.macro GUEST_SECTION
.section __TEXT,__recomp_guest,regular,pure_instructions
.p2align 2
.endm
.macro HOST_SECTION
.text
.p2align 2
.endm

// Points x30 at label \l (in another section than the caller).
.macro RETURN_TO l
    adrp x30, \l@PAGE
    add  x30, x30, \l@PAGEOFF
.endm

// Loads the 16 guest GPRs from the GuestContext at \c.
.macro LOAD_GPRS c
    ldp  x19, x21, [\c, #0x00]
    ldp  x22, x20, [\c, #0x10]
    ldp  x26, x25, [\c, #0x20]
    ldp  x23, x24, [\c, #0x30]
    ldp  x8,  x9,  [\c, #0x40]
    ldp  x10, x11, [\c, #0x50]
    ldp  x12, x13, [\c, #0x60]
    ldp  x14, x15, [\c, #0x70]
.endm

// ---- Guest-state contract ------------------------------------------------------------
//
// While recompiled guest code runs, the x86 state is pinned in host registers:
//   rax x19, rbx x20, rcx x21, rdx x22, rsi x23, rdi x24, rbp x25, rsp x26, r8-r15 x8-x15,
//   FS base x27, guest memory base x28; xmm0-15 (low 128 bits) v0-v15, the upper halves
//   of ymm0-15 v16-v31; the flags in NZCV; MXCSR.RC/FZ in FPCR (RMode, FZ).
// x0-x7, x16 and x17 are scratch, x18 is never touched, x29 is not maintained (guest code
// builds no frame records, so a frame-pointer walk from guest code finds only the host frames
// below recomp_enter_guest; the stall profiler records just the PC there) and stays at the
// frame of the innermost recomp_enter_guest. Each active guest function keeps its host return
// address (x30) and its entry RSP in a 16-byte frame on the host stack (see "Host frames of
// guest functions" below).
// Code that runs in this state (recompiled functions, shim stubs, the indirect-branch entry
// points below) is in the __TEXT,__recomp_guest section: a host PC there means the pinned
// registers are the guest registers; anywhere else the GuestContext holds what the last
// guest -> host transition stored (recomp_pc_in_guest_code; signal handlers rely on it).
// The rest of the guest state (x87 stack, MMX, MXCSR, the direction flag) lives in the
// GuestContext of the execution context that runs, found through the TCB slot
// [x28 + x27 + 0x70]. The runtime
// keeps that slot pointing at the context that runs on the guest thread: the thread's own
// GuestContext, or the fiber's while a fiber runs (ps4_fiber.c).
//
// Host -> guest, recomp_enter_guest(ctx, fn): saves the host callee-saved x19-x30 and d8-d15
// (guest code overwrites them: they are the low halves of xmm8-15) and the host FPCR, loads the
// 16 GPRs, FS base, memory base and xmm0-7 from ctx, sets FPCR RMode/FZ from ctx->mxcsr,
// calls fn, and on return stores the 16 GPRs and xmm0-7 back to ctx (a callback's vector
// arguments and result) and restores the host FPCR.
//
// Guest -> host, _recomp_call_shim (x0 = shim, x1 = its guest address; the shim stub branches
// here in place of a guest function): ctx = the TCB slot. Stores the shim's guest address to
// ctx->rip (guest code itself never writes ctx->rip) and the 16 GPRs and xmm0-7 to ctx,
// calls shim(ctx), then reloads from that same ctx (kept in the bridge frame, not looked up
// again) all 16 GPRs, xmm0-7, the FS base and the memory base. Host code runs with
// round to nearest, FZ as the guest set it; the bridge keeps the guest FPCR in its frame and
// restores it on return. A nested callback that changes MXCSR leaves the outer guest's FPCR
// as it was: MXCSR control is callee-saved in System V, so the callback restores it. A shim reads its arguments and returns its results
// through ctx (rax/rdx, xmm0/xmm1) and may set any GPR (rsp included). xmm8-15, the ymm
// upper halves (ctx->ymmh is never written) and the flags are not synced: System V makes
// them caller-saved, so guest code does not expect them to survive a call, and no shim
// reads them.
//
// A shim that switches context (sceFiberRun/Switch/ReturnToThread) switches host stacks
// inside the shim. The bridge frame of a call lives on the host stack of the context that
// made the call, so when that context is resumed, its own frame finishes the call: it
// reloads the guest registers that context stored and its FPCR, and the FS base from
// ctx->fs_base, which the fiber runtime updates when a fiber resumes on another guest
// thread. The runtime must point the TCB slot of a guest thread at the GuestContext of the
// endpoint it switches to, before the switch.
//
// Host frames of guest functions: each recompiled function pushes 16 bytes on entry, its host
// return address and the guest RSP it was entered with (lifter.FunctionPrologue). While its
// body runs, sp stays at that frame, so the frames of the active guest functions of one host
// entry are contiguous from sp up to x29 (the frame of recomp_enter_guest). A RET whose RSP
// is not the entry RSP goes to _recomp_ret_mismatch, which resumes a guest non-local transfer
// (C++ exception unwinding) in the frame it targets. libc's longjmp is a shim that resumes a
// setjmp recorded by _recomp_guest_setjmp (shim_guest_nonlocal_jump).
// Helpers the lifter calls inside one instruction (recomp_vpcmpistri, recomp_vpcmpe_stri,
// recomp_vaeskeygenassist, recomp_x87_fcos below) keep every vector register.
// --------------------------------------------------------------------------------------

// void recomp_enter_guest(GuestContext *ctx, uint64_t target_fn)
// x0 = ctx, x1 = target_fn
.globl _recomp_enter_guest
// Frame: [sp] x29, x30; [sp+16] x19-x28; [sp+96] d8-d15; [sp+160] ctx, host FPCR.
_recomp_enter_guest:
    stp  x29, x30, [sp, #-176]!
    mov  x29, sp
    stp  x19, x20, [sp, #16]
    stp  x21, x22, [sp, #32]
    stp  x23, x24, [sp, #48]
    stp  x25, x26, [sp, #64]
    stp  x27, x28, [sp, #80]
    stp  d8,  d9,  [sp, #96]
    stp  d10, d11, [sp, #112]
    stp  d12, d13, [sp, #128]
    stp  d14, d15, [sp, #144]
    str  x0,       [sp, #160]

    // Guest FPCR: the host's with RMode and FZ from ctx->mxcsr (as the lifter's LDMXCSR maps
    // them: x86 RC bits 14:13 swapped into RMode bits 23:22, MXCSR.FZ into FPCR.FZ).
    mrs  x2, fpcr
    str  x2, [sp, #168]
    ldr  w3, [x0, #0x2e8]        // mxcsr
    and  x4, x2, #0xfffffffffe3fffff
    ubfx w5, w3, #14, #1
    bfi  x4, x5, #22, #1
    ubfx w5, w3, #13, #1
    bfi  x4, x5, #23, #1
    ubfx w5, w3, #15, #1
    bfi  x4, x5, #24, #1
    cmp  x4, x2
    b.eq 1f
    msr  fpcr, x4
1:
    LOAD_GPRS x0
    LOAD_XMM0_7 x0
    ldr  x27, [x0, #0x88]        // fs_base
    ldr  x28, [x0, #0x330]       // mem_base

    // The guest function returns to Lenter_guest_ret (guest section: its registers are live
    // there until they are stored).
    RETURN_TO Lenter_guest_ret
    br   x1

GUEST_SECTION
Lenter_guest_ret:
    ldr  x0, [sp, #160]
    SAVE_GPRS x0
    SAVE_XMM0_7 x0
    b    Lenter_guest_tail

HOST_SECTION
Lenter_guest_tail:
    ldr  x2, [sp, #168]          // host FPCR
    mrs  x3, fpcr
    cmp  x2, x3
    b.eq 2f
    msr  fpcr, x2
2:
    ldp  x19, x20, [sp, #16]
    ldp  x21, x22, [sp, #32]
    ldp  x23, x24, [sp, #48]
    ldp  x25, x26, [sp, #64]
    ldp  x27, x28, [sp, #80]
    ldp  d8,  d9,  [sp, #96]
    ldp  d10, d11, [sp, #112]
    ldp  d12, d13, [sp, #128]
    ldp  d14, d15, [sp, #144]
    ldp  x29, x30, [sp], #176
    ret

// _recomp_call_shim: calls a host C shim from guest code (see the contract above).
// x0 = shim, x1 = guest address of the shimmed function (stored to ctx->rip).
// Frame: [sp] x29, x30; [sp+16] shim, ctx; [sp+32] guest FPCR. The frame record makes host
// backtraces from inside a shim reach the guest function that called it (x30).
// The entry, up to the stores of the guest registers, is in the guest section.
GUEST_SECTION
.globl _recomp_call_shim
_recomp_call_shim:
    stp  x29, x30, [sp, #-48]!
    mov  x29, sp
    add  x2, x27, #0x70
    ldr  x2, [x28, x2]           // ctx: the TCB slot
    stp  x0, x2, [sp, #16]
    str  x1, [x2, #0x80]         // rip
    SAVE_GPRS x2
    SAVE_XMM0_7 x2
    b    Lcall_shim_host

HOST_SECTION
Lcall_shim_host:
    // Host code runs with round to nearest. FZ stays as the guest set it (flush to zero only
    // changes denormal results of host float math), so a guest with the default rounding mode
    // - TLOU's threads run with FTZ|DAZ - costs no FPCR write (msr fpcr serialises: ~12 ns).
    mrs  x3, fpcr
    str  x3, [sp, #32]
    tst  x3, #0xc00000           // RMode
    b.eq 1f
    and  x4, x3, #0xffffffffff3fffff
    msr  fpcr, x4
1:

    mov  x0, x2
    ldr  x3, [sp, #16]
    blr  x3

    // The ctx this call stored into. A context switch inside the shim may have changed the
    // TCB slot, and x27 may name another guest thread's TCB by now.
    ldr  x1, [sp, #24]
    // The guest FPCR of this call (the frame is the caller's). A context switch inside the
    // shim may have run endpoints with another FZ on this host thread, so compare.
    ldr  x2, [sp, #32]
    mrs  x3, fpcr
    cmp  x2, x3
    b.eq 2f
    msr  fpcr, x2
2:
    LOAD_GPRS x1
    LOAD_XMM0_7 x1
    ldr  x27, [x1, #0x88]        // fs_base
    ldr  x28, [x1, #0x330]       // mem_base
    ldp  x29, x30, [sp], #48
    ret

// ---- Helpers called in the middle of a guest instruction ----------------------------
// The lifter calls these with bl and keeps x8-x15 itself; every other guest register the
// instruction does not write must survive, but C code clobbers v0-v7, v16-v31, the upper
// halves of v8-v15 and NZCV. These entry points keep all 32 vector registers (and
// _recomp_vaeskeygenassist NZCV, which the lifter does not set after it). Their guest-section
// part stores the GPRs to ctx (the TCB slot), so ctx holds the guest registers while the C
// implementation runs; the host part reloads r8-r15 before returning, so every GPR is live
// again when execution is back in guest code.

// ctx (the TCB slot) into x16, then the 16 GPRs to it.
.macro HELPER_SAVE_GPRS
    add  x16, x27, #0x70
    ldr  x16, [x28, x16]
    SAVE_GPRS x16
.endm
.macro HELPER_LOAD_R8_R15
    add  x16, x27, #0x70
    ldr  x16, [x28, x16]
    ldp  x8,  x9,  [x16, #0x40]
    ldp  x10, x11, [x16, #0x50]
    ldp  x12, x13, [x16, #0x60]
    ldp  x14, x15, [x16, #0x70]
.endm

.macro SAVE_Q0_31
    sub  sp, sp, #512
    stp  q0,  q1,  [sp, #0]
    stp  q2,  q3,  [sp, #32]
    stp  q4,  q5,  [sp, #64]
    stp  q6,  q7,  [sp, #96]
    stp  q8,  q9,  [sp, #128]
    stp  q10, q11, [sp, #160]
    stp  q12, q13, [sp, #192]
    stp  q14, q15, [sp, #224]
    stp  q16, q17, [sp, #256]
    stp  q18, q19, [sp, #288]
    stp  q20, q21, [sp, #320]
    stp  q22, q23, [sp, #352]
    stp  q24, q25, [sp, #384]
    stp  q26, q27, [sp, #416]
    stp  q28, q29, [sp, #448]
    stp  q30, q31, [sp, #480]
.endm
.macro LOAD_Q0_31
    ldp  q0,  q1,  [sp, #0]
    ldp  q2,  q3,  [sp, #32]
    ldp  q4,  q5,  [sp, #64]
    ldp  q6,  q7,  [sp, #96]
    ldp  q8,  q9,  [sp, #128]
    ldp  q10, q11, [sp, #160]
    ldp  q12, q13, [sp, #192]
    ldp  q14, q15, [sp, #224]
    ldp  q16, q17, [sp, #256]
    ldp  q18, q19, [sp, #288]
    ldp  q20, q21, [sp, #320]
    ldp  q22, q23, [sp, #352]
    ldp  q24, q25, [sp, #384]
    ldp  q26, q27, [sp, #416]
    ldp  q28, q29, [sp, #448]
    ldp  q30, q31, [sp, #480]
    add  sp, sp, #512
.endm

// (V)PCMPISTRI / (V)PCMPESTRI: C signature (ctx, src2, src1, imm8); results in ctx (rcx,
// flags), which the lifter reads back.
GUEST_SECTION
.globl _recomp_vpcmpistri
_recomp_vpcmpistri:
    stp  x29, x30, [sp, #-16]!
    mov  x29, sp
    HELPER_SAVE_GPRS
    b    Lvpcmpistri_host
.globl _recomp_vpcmpe_stri
_recomp_vpcmpe_stri:
    stp  x29, x30, [sp, #-16]!
    mov  x29, sp
    HELPER_SAVE_GPRS
    b    Lvpcmpe_stri_host

HOST_SECTION
Lvpcmpistri_host:
    SAVE_Q0_31
    bl   _recomp_vpcmpistri_impl
    LOAD_Q0_31
    HELPER_LOAD_R8_R15
    ldp  x29, x30, [sp], #16
    ret
Lvpcmpe_stri_host:
    SAVE_Q0_31
    bl   _recomp_vpcmpe_stri_impl
    LOAD_Q0_31
    HELPER_LOAD_R8_R15
    ldp  x29, x30, [sp], #16
    ret

// Guest PAUSE: the lifter calls this for every PAUSE in a spin loop. The guest keeps r8-r15 in
// x8-x15, which AAPCS64 treats as caller-saved: the compiled counting half
// (recomp_spin_pause_impl) and, when the throttle fires, nanosleep may clobber any of them, and a
// job worker's scan loop keeps r9-r15 live across PAUSE. The stub therefore preserves x8-x15 and
// NZCV (the guest flags) on every call. Only when the throttle decides to sleep does it also wrap
// the C library call in SAVE_Q0_31/LOAD_Q0_31, because the guest keeps xmm0-15 and the ymm upper
// halves in v0-v31 and the counting half uses the general register set only.
GUEST_SECTION
.globl _recomp_spin_pause
_recomp_spin_pause:
    stp  x29, x30, [sp, #-96]!
    mov  x29, sp
    mrs  x16, nzcv
    str  x16, [sp, #16]
    stp  x8,  x9,  [sp, #24]
    stp  x10, x11, [sp, #40]
    stp  x12, x13, [sp, #56]
    stp  x14, x15, [sp, #72]
    b    Lspin_pause_host

HOST_SECTION
Lspin_pause_host:
    add  x0, x27, #0x70      // the running context, from the TCB slot
    ldr  x0, [x28, x0]
    bl   _recomp_spin_pause_impl
    cbz  w0, Lspin_pause_done
    SAVE_Q0_31
    bl   _recomp_spin_pause_sleep
    LOAD_Q0_31
Lspin_pause_done:
    ldp  x8,  x9,  [sp, #24]
    ldp  x10, x11, [sp, #40]
    ldp  x12, x13, [sp, #56]
    ldp  x14, x15, [sp, #72]
    ldr  x16, [sp, #16]
    msr  nzcv, x16
    ldp  x29, x30, [sp], #96
    ret

// (V)AESKEYGENASSIST as the lifter calls it: v0 = source, w0 = round constant; result in v0.
// recomp_vaeskeygenassist_impl(xmm_reg_t s, uint8_t rcon) takes s in x0:x1 and rcon in w2
// and returns in x0:x1 (AAPCS64, a 16-byte non-HFA union).
GUEST_SECTION
.globl _recomp_vaeskeygenassist
_recomp_vaeskeygenassist:
    stp  x29, x30, [sp, #-32]!
    mov  x29, sp
    mrs  x16, nzcv
    str  x16, [sp, #16]
    HELPER_SAVE_GPRS
    b    Lvaeskeygenassist_host

HOST_SECTION
Lvaeskeygenassist_host:
    SAVE_Q0_31
    and  w2, w0, #0xff
    fmov x0, d0
    mov  x1, v0.d[1]
    bl   _recomp_vaeskeygenassist_impl
    LOAD_Q0_31
    fmov d0, x0
    mov  v0.d[1], x1
    HELPER_LOAD_R8_R15
    ldr  x16, [sp, #16]
    msr  nzcv, x16
    ldp  x29, x30, [sp], #32
    ret

// FCOS: recomp_x87_fcos_impl(ctx) works on the x87 stack in ctx. FCOS changes no EFLAGS, so
// NZCV is kept. x87 arithmetic does not follow MXCSR: the C code runs with FPCR = 0 (round to
// nearest, no flush to zero), and the guest FPCR is restored afterwards.
GUEST_SECTION
.globl _recomp_x87_fcos
_recomp_x87_fcos:
    stp  x29, x30, [sp, #-32]!
    mov  x29, sp
    mrs  x17, nzcv
    str  x17, [sp, #16]
    HELPER_SAVE_GPRS
    b    Lx87_fcos_host

HOST_SECTION
Lx87_fcos_host:
    SAVE_Q0_31
    mrs  x17, fpcr
    str  x17, [sp, #512 + 24]
    msr  fpcr, xzr
    mov  x0, x16
    bl   _recomp_x87_fcos_impl
    ldr  x17, [sp, #512 + 24]
    msr  fpcr, x17
    LOAD_Q0_31
    HELPER_LOAD_R8_R15
    ldr  x16, [sp, #16]
    msr  nzcv, x16
    ldp  x29, x30, [sp], #32
    ret

// Slow path of _recomp_indirect_call/_recomp_indirect_jump: the target is not in the
// dispatch table; recomp_dispatch_external reports it. x0 = guest target RIP.
.macro DISPATCH_EXTERNAL
    stp  x29, x30, [sp, #-32]!
    mov  x29, sp
    add  x2, x27, #0x70
    ldr  x2, [x28, x2]
    stp  x0, x2, [sp, #16]
    cbz  x2, 98f
    SAVE_GPRS x2
98:
    ldr  x1, [sp, #16]
    mov  x0, x2
    bl   _recomp_dispatch_external
    ldr  x0, [sp, #24]
    cbz  x0, 97f
    LOAD_GPRS x0
    ldr  x27, [x0, #0x88]        // fs_base
    ldr  x28, [x0, #0x330]       // mem_base
97:
    ldp  x29, x30, [sp], #32
    ret
.endm

// Dispatch table lookup (recomp_context.h) of the guest RIP in x0; branches to the recompiled
// function, or falls through to 99 when the target is unknown.
.macro DISPATCH_LOOKUP
    adrp x16, _g_dispatch_l1@PAGE
    add  x16, x16, _g_dispatch_l1@PAGEOFF
    lsr  x17, x0, #32
    and  x17, x17, #0xffff
    ldr  x16, [x16, x17, lsl #3]
    cbz  x16, 99f
    lsr  x17, x0, #16
    and  x17, x17, #0xffff
    ldr  x16, [x16, x17, lsl #3]
    cbz  x16, 99f
    ubfx x17, x0, #4, #12
    ldr  x16, [x16, x17, lsl #3] // function at the 16-byte block, or a tagged leaf
    and  x17, x0, #0xf
    tbnz x16, #0, 96f
    cbnz x17, 99f
    cbz  x16, 99f
    br   x16
96:
    sub  x16, x16, #1
    ldr  x16, [x16, x17, lsl #3]
    cbz  x16, 99f
    br   x16
.endm

// The indirect-branch entry points run with the guest registers live: guest code section.
GUEST_SECTION

// _recomp_indirect_call: calls a guest function via dispatch. x0 = guest target RIP.
.globl _recomp_indirect_call
_recomp_indirect_call:
    DISPATCH_LOOKUP
99:
    DISPATCH_EXTERNAL

// _recomp_indirect_jump: jumps to a guest function via dispatch. x0 = guest target RIP.
.globl _recomp_indirect_jump
_recomp_indirect_jump:
    DISPATCH_LOOKUP
99:
    DISPATCH_EXTERNAL

// Non-local control transfer: setjmp / longjmp
.globl _recomp_guest_setjmp
_recomp_guest_setjmp:
    ldr  x17, [x28, x26]
    add  x26, x26, #8

    add  x16, x28, x24
    str  x17, [x16, #0]        // env[0] = RIP
    str  x20, [x16, #8]        // env[1] = RBX
    str  x26, [x16, #16]       // env[2] = RSP
    str  x25, [x16, #24]       // env[3] = RBP
    str  x12, [x16, #32]       // env[4] = R12
    str  x13, [x16, #40]       // env[5] = R13
    str  x14, [x16, #48]       // env[6] = R14
    str  x15, [x16, #56]       // env[7] = R15
    mov  w1, #0x037f
    strh w1, [x16, #64]        // env[8] fpu cw
    mov  w1, #0x1f80
    str  w1, [x16, #68]        // env[8] mxcsr

    stp  x29, x30, [sp, #-256]!
    mov  x29, sp

    add  x16, sp, #256         // caller's host sp
    str  x24, [sp, #16]        // env
    str  x16, [sp, #24]        // host_sp
    ldr  x16, [sp, #8]         // caller's host x30
    str  x16, [sp, #32]        // host_x30
    ldr  x16, [sp, #0]         // caller's host x29
    str  x16, [sp, #40]        // host_x29
    str  x26, [sp, #48]        // guest_rsp
    str  x25, [sp, #56]        // guest_rbp
    str  x20, [sp, #64]        // guest_rbx
    str  x12, [sp, #72]        // guest_r12
    str  x13, [sp, #80]        // guest_r13
    str  x14, [sp, #88]        // guest_r14
    str  x15, [sp, #96]        // guest_r15
    str  x17, [sp, #104]       // guest_rip

    // Save caller-saved ARM64 registers that map to guest registers (x8..x15)
    stp  x8,  x9,  [sp, #112]
    stp  x10, x11, [sp, #128]
    stp  x12, x13, [sp, #144]
    stp  x14, x15, [sp, #160]

    add  x2, x27, #0x70
    ldr  x0, [x28, x2]         // ctx
    add  x1, sp, #16           // &rec
    bl   _recomp_save_jmp_record

    // Restore guest registers x8..x15
    ldp  x8,  x9,  [sp, #112]
    ldp  x10, x11, [sp, #128]
    ldp  x12, x13, [sp, #144]
    ldp  x14, x15, [sp, #160]

    ldp  x29, x30, [sp], #256
    mov  x19, #0               // guest RAX = 0
    ret

.globl _recomp_guest_do_longjmp
_recomp_guest_do_longjmp:
    ldr  x26, [x1, #32]        // guest_rsp
    ldr  x25, [x1, #40]        // guest_rbp
    ldr  x20, [x1, #48]        // guest_rbx
    ldr  x12, [x1, #56]        // guest_r12
    ldr  x13, [x1, #64]        // guest_r13
    ldr  x14, [x1, #72]        // guest_r14
    ldr  x15, [x1, #80]        // guest_r15

    ldr  x27, [x0, #0x88]      // fs_base
    ldr  x28, [x0, #0x330]     // mem_base

    ldr  x16, [x1, #8]         // host_sp
    ldr  x30, [x1, #16]        // host_x30
    ldr  x29, [x1, #24]        // host_x29

    cmp  w2, #0
    csinc w19, w2, wzr, ne     // x19 = val ? val : 1

    mov  sp, x16
    ret

// ---- Returns to another frame ---------------------------------------------------------
// _recomp_ret_mismatch: a RET found the guest RSP (x26) different from the RSP its function
// was entered with (the second word of its host frame). Entry: the RET has popped its host
// frame (sp is past it, x30 holds its host return address), x26 points at the guest return
// address, x16 = the bytes RET imm16 releases past it; the guest registers are live.
//
// When the host frame now at sp belongs to an activation whose entry RSP is at or above the
// RSP after the RET, no guest frame is left behind: this is an ordinary return through x30
// (a function entered by a tail call from a frame that was not left, such as a cold part
// jumped to from its function's body). So is the return of the outermost guest function
// (sp at x29, the frame of recomp_enter_guest; guest code keeps x29 at it).
// Otherwise the guest switched to a frame further up (libunwind's jumpto installing a landing
// pad): recomp_resolve_nonlocal_ret finds the host frame of the activation that owns the new
// RSP and the recompiled code of the return address, which must be a registered resume point
// (an exception landing pad); execution continues there with that frame, the frames below it
// discarded. It reports and aborts when there is none.
GUEST_SECTION
.globl _recomp_ret_mismatch
_recomp_ret_mismatch:
    ldr  x0, [x28, x26]          // the guest return address
    add  x26, x26, #8
    add  x26, x26, x16           // RSP after the RET
    mov  x16, sp
    sub  x17, x29, x16
    cbz  x17, 1f
    ldr  x17, [sp, #8]           // entry RSP of the activation at sp
    sub  x17, x17, x26
    tbnz x17, #63, Lret_nonlocal
1:
    ret

Lret_nonlocal:
    // The resolver is C: keep the guest registers it may clobber (x8-x15, all vector
    // registers) below sp, where the frames being discarded were, and the GPRs in ctx.
    SAVE_Q0_31
    stp  x8,  x9,  [sp, #-64]!
    stp  x10, x11, [sp, #16]
    stp  x12, x13, [sp, #32]
    stp  x14, x15, [sp, #48]
    HELPER_SAVE_GPRS
    b    Lret_nonlocal_host

HOST_SECTION
Lret_nonlocal_host:
    mov  x3, x0                  // the guest return address
    mov  x0, x16                 // ctx (its rsp: the RSP after the RET)
    add  x1, sp, #576            // the host frame the RET left sp at
    mov  x2, x29
    bl   _recomp_resolve_nonlocal_ret
    mov  x16, x0                 // recompiled code of the resume point
    mov  x17, x1                 // host frame of the activation that owns it
    ldp  x10, x11, [sp, #16]
    ldp  x12, x13, [sp, #32]
    ldp  x14, x15, [sp, #48]
    ldp  x8,  x9,  [sp], #64
    LOAD_Q0_31
    mov  sp, x17
    br   x16

// ---- Split locks --------------------------------------------------------------------------
// _recomp_split_lock: the lock word of guest LOCK operations whose operand crosses a 16-byte
// boundary, which no ARMv8 atomic can update (the lifter's splitGuard): 0 free, 1 held. It has
// a cache line of its own.
.globl _recomp_split_lock
.zerofill __DATA,__bss,_recomp_split_lock,64,6
`
