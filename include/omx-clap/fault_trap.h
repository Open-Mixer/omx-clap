/* SPDX-License-Identifier: GPL-3.0-or-later */
/* Copyright (C) 2026 Pau Aliagas <linuxnow@gmail.com> */
/*
 * The in-process stage's fault trap (#319): what a host that runs plugins on its own audio thread (a console's in-process
 * insert, a third-party LV2 through the adapter as much as a CLAP) needs before it may do so.
 *
 * A plugin run in the host's own process can fault on the audio thread. Most faults leave the process in a state
 * nobody knows, and for those the only safe answer is to die (the console's gig-safe restart). Two faults are known to
 * have touched nothing of the host, and only those are contained:
 *
 *   - SIGSEGV or SIGBUS at an address inside the stage's OWN bounce mapping: its guard pages (src/clap_host.c,
 *     take_bounce), which a plugin that writes past the block it was handed reaches before any other buffer;
 *   - SIGFPE (an integer division by zero), which writes nothing.
 *
 * Contained means: the process call returns into the host (siglongjmp from the handler to the frame that made it), the
 * stage is faulted for good (OMX_HOSTED_FAULT_TRAPPED), its lane carries dry from that block on, and the host makes no
 * further call into that plugin (close leaks it rather than call its destroy). Every other fault, and every fault on a
 * thread or at a moment no guarded call is in flight, goes to the handler that was installed before this one (V8's,
 * ASan's, or the default action, which kills the process by the signal): never swallowed.
 *
 * The handler allocates nothing, takes no lock and makes no call that is not async-signal-safe: it reads one
 * thread-local pointer (initial-exec, so its first read on a thread allocates nothing), compares one address, and either
 * jumps or chains. A guarded call costs one sigsetjmp with no signal mask saved (no system call) and two stores of that
 * pointer.
 *
 * Use, in this order: omx_fault_trap_install once per process (the control thread, before the first stage runs), then
 * omx_fault_trap_thread_arm on every thread that runs stages (the audio thread, before its first block: it maps the
 * signal stack, a system call, so never inside a block). From then on every instance's stage run on an armed thread
 * goes through the trap; the stage reaches it through omx_clap_stage_process_trapped (omx-clap/stage.h), which a program
 * that links the stage header alone, without the library, does not have, and its stages call the plugin directly.
 * Built with -DOMX_NO_TRAP the library installs nothing: the sabotage build, in which a contained fault kills.
 */
#ifndef OMX_CLAP_FAULT_TRAP_H
#define OMX_CLAP_FAULT_TRAP_H

#include <stddef.h>
#include <stdint.h>

#include <omx-clap/abi_guard.h>

#ifdef __cplusplus
extern "C" {
#endif

#define OMX_FAULT_TRAP_EXPORT __attribute__((visibility("default")))

/** What a contained fault was: the signal (0 none), its si_code, and the faulting address (SIGSEGV, SIGBUS) */
struct omx_fault_trap_info
{
    int signo;                  ///< SIGSEGV, SIGBUS or SIGFPE; 0 when the call returned
    int code;                   ///< siginfo's si_code (SEGV_ACCERR on a guard page)
    uintptr_t addr;             ///< siginfo's si_addr
};

/** Control thread, once per process, before the first stage runs: the SIGSEGV, SIGBUS and SIGFPE handlers
 * (SA_SIGINFO | SA_ONSTACK | SA_NODEFER), each chaining to the one it replaces. Idempotent. 0, or -1 when sigaction
 * refused (nothing is left installed). Built with -DOMX_NO_TRAP: 0 and nothing installed. */
OMX_FAULT_TRAP_EXPORT int omx_fault_trap_install(void);

/** 1 once omx_fault_trap_install installed the handlers, 0 otherwise. Any thread. */
OMX_FAULT_TRAP_EXPORT int omx_fault_trap_installed(void);

/** The calling thread, before its first guarded call (never inside a block: it maps memory): an alternate signal stack,
 * so the handler runs even when the plugin exhausted the thread's own stack. A thread that has one keeps it. The stack
 * lives as long as the process. Idempotent per thread; 0, or -1 when the stack could not be mapped or set. */
OMX_FAULT_TRAP_EXPORT int omx_fault_trap_thread_arm(void);

/**
 * The guarded call: fn(a0, a1) through the ABI guard `g` (abi_guard.h; NULL: guarded, not recorded) named `call`, with
 * a SIGSEGV or SIGBUS at an address in [lo, lo + len), or a SIGFPE, contained. Returns fn's value with info->signo 0; a
 * contained fault returns 0 with *info filled, the floating-point environment put back to the default. With the trap not
 * installed, the plain guarded call. Any thread; nests (a guarded call made from inside another restores the outer one).
 */
OMX_FAULT_TRAP_EXPORT uint64_t omx_fault_trap_call(const void *lo, size_t len, struct omx_fault_trap_info *info, struct omx_abi_guard *g,
                                                   const char *call, const void *fn, uint64_t a0, uint64_t a1);

#ifdef __cplusplus
}
#endif

#endif
