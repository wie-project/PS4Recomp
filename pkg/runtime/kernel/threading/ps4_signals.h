// SPDX-License-Identifier: GPL-2.0-or-later

#ifndef PS4_SIGNALS_H
#define PS4_SIGNALS_H

#include "recomp_context.h"
#include <stdint.h>

#ifdef __cplusplus
extern "C" {
#endif

// Guest signals (ps4_signals.c, after shadPS4 kernel/threads/exception.cpp).

// The guest address of the image's _sigintr (libkernel's LIB_OBJ, the set of signals
// siginterrupt made interrupting; posix_signal reads it). main.c sets it when the image imports
// the symbol from the host data page; without it the set is empty.
void ps4_signal_set_sigintr_addr(uint64_t addr);

// Makes sig pending on the thread with this handle without waking it (shadPS4
// Pthread::QueueSignal): 0, EINVAL for a bad signal or ESRCH.
int ps4_signal_queue(uint64_t handle, int sig);

// sceKernelInstallExceptionHandler, sceKernelRemoveExceptionHandler and
// sceKernelRaiseException; they return the Orbis kernel error.
int32_t sceKernelInstallExceptionHandler(int32_t signum, uint64_t handler);
int32_t sceKernelRemoveExceptionHandler(int32_t signum);
int32_t sceKernelRaiseException(uint64_t thread, int32_t signum);

void shim_sigemptyset(GuestContext *ctx);
void shim_sigfillset(GuestContext *ctx);
void shim_sigaddset(GuestContext *ctx);
void shim_sigdelset(GuestContext *ctx);
void shim_sigismember(GuestContext *ctx);
void shim_sigaltstack(GuestContext *ctx);
void shim_sigaction(GuestContext *ctx);
void shim_signal(GuestContext *ctx);
void shim_pthread_sigmask(GuestContext *ctx);
void shim_sigprocmask(GuestContext *ctx);
void shim_sigpending(GuestContext *ctx);
void shim_sigsuspend(GuestContext *ctx);
void shim_sigwait(GuestContext *ctx);
void shim_pthread_kill(GuestContext *ctx);
void shim_raise(GuestContext *ctx);
void shim_sceKernelInstallExceptionHandler(GuestContext *ctx);
void shim_sceKernelRemoveExceptionHandler(GuestContext *ctx);
void shim_sceKernelRaiseException(GuestContext *ctx);

#ifdef __cplusplus
}
#endif

#endif // PS4_SIGNALS_H
