/* SPDX-License-Identifier: GPL-3.0-or-later */
/* Copyright (C) 2026 Pau Aliagas <linuxnow@gmail.com> */
/*
 * The in-process stage's fault trap (fault_trap.h): the handlers, the guarded call, and the stage's process through it.
 */

/*
************************************************************************************************************************
*           INCLUDE FILES
************************************************************************************************************************
*/

// this unit defines omx_clap_stage_process_trapped: omx-clap/stage.h declares it strong here, weak everywhere else
#define OMX_CLAP_STAGE_TRAP_DEFINED 1

#include <fenv.h>
#include <pthread.h>
#include <setjmp.h>
#include <signal.h>
#include <stdatomic.h>
#include <stddef.h>
#include <stdint.h>
#include <sys/mman.h>
#include <unistd.h>

#include <omx-clap/host.h>
#include <omx-clap/fault_trap.h>


/*
************************************************************************************************************************
*           DATA TYPES
************************************************************************************************************************
*/

/** One guarded call in flight, on the stack of the thread making it; the handler reads it through t_frame. */
struct trap_frame
{
    sigjmp_buf env;                     ///< where a contained fault returns to, in omx_fault_trap_call
    uintptr_t lo, hi;                   ///< the region whose faults are contained; empty: SIGFPE only
    struct trap_frame *prev;            ///< the call this one is nested in, NULL for none
    volatile sig_atomic_t signo;        ///< written by the handler: the contained signal
    volatile int code;                  ///< its si_code
    volatile uintptr_t addr;            ///< its si_addr
};


/*
************************************************************************************************************************
*           LOCAL VARIABLES
************************************************************************************************************************
*/

/* the signals the trap handles, and the action each replaced, which a fault it does not contain is chained to */
static const int g_signals[] = { SIGSEGV, SIGBUS, SIGFPE };
#define TRAP_SIGNALS (sizeof(g_signals) / sizeof(g_signals[0]))
static struct sigaction g_old[TRAP_SIGNALS];
static atomic_int g_installed;
static pthread_mutex_t g_install_lock = PTHREAD_MUTEX_INITIALIZER;

/* the calling thread's guarded call in flight, NULL for none. initial-exec: a read in the handler allocates nothing */
static __thread struct trap_frame *t_frame __attribute__((tls_model("initial-exec")));
static __thread int t_armed __attribute__((tls_model("initial-exec")));

/* the alternate signal stack's size: the larger of the system's minimum and 64 KiB */
#define TRAP_STACK_MIN (64u * 1024u)


/*
************************************************************************************************************************
*           LOCAL FUNCTIONS
************************************************************************************************************************
*/

/* A fault the trap does not contain goes on to the action it replaced: that handler, or the default action, which ends
 * the process by the signal. With the default restored, a fault the hardware raised is raised again when the faulting
 * instruction runs again on return; a signal sent (si_code <= 0) is sent again. Async-signal-safe: sigaction, raise. */
static void chain(int sig, siginfo_t *si, void *uc)
{
    const struct sigaction *old = NULL;
    struct sigaction dfl;

    for (size_t i = 0; i < TRAP_SIGNALS; i++)
        if (g_signals[i] == sig)
            old = &g_old[i];
    if (old && (old->sa_flags & SA_SIGINFO) && old->sa_sigaction)
    {
        old->sa_sigaction(sig, si, uc);
        return;
    }
    if (old && !(old->sa_flags & SA_SIGINFO) && old->sa_handler != SIG_DFL && old->sa_handler != SIG_IGN)
    {
        old->sa_handler(sig);
        return;
    }
    dfl.sa_handler = SIG_DFL;
    dfl.sa_flags = 0;
    sigemptyset(&dfl.sa_mask);
    sigaction(sig, &dfl, NULL);
    if (si == NULL || si->si_code <= 0)
        raise(sig);
}

/* The handler: contain a SIGFPE, or a SIGSEGV or SIGBUS inside the guarded call's region, by jumping back to the frame
 * that made the call; chain anything else. */
static void on_fault(int sig, siginfo_t *si, void *uc)
{
    struct trap_frame *const f = t_frame;

    if (f && si)
    {
        const uintptr_t a = (uintptr_t)si->si_addr;

        if (sig == SIGFPE || (a >= f->lo && a < f->hi))
        {
            f->signo = sig;
            f->code = si->si_code;
            f->addr = a;
            t_frame = f->prev;
            siglongjmp(f->env, 1);
        }
    }
    chain(sig, si, uc);
}


/*
************************************************************************************************************************
*           GLOBAL FUNCTIONS
************************************************************************************************************************
*/

int omx_fault_trap_install(void)
{
    struct sigaction sa;
    int rc = 0;
    size_t i;

#if defined(OMX_NO_TRAP)
    if (sizeof(sa))
        return 0;   // the sabotage build: nothing installed, a fault a trap would contain kills
#endif
    pthread_mutex_lock(&g_install_lock);
    if (atomic_load(&g_installed))
    {
        pthread_mutex_unlock(&g_install_lock);
        return 0;
    }
    sa.sa_sigaction = on_fault;
    sa.sa_flags = SA_SIGINFO | SA_ONSTACK | SA_NODEFER;
    sigemptyset(&sa.sa_mask);
    for (i = 0; i < TRAP_SIGNALS; i++)
        if (sigaction(g_signals[i], &sa, &g_old[i]) != 0)
        {
            rc = -1;
            break;
        }
    if (rc != 0)
        // put back what was replaced: nothing is left half-installed
        while (i-- > 0)
            sigaction(g_signals[i], &g_old[i], NULL);
    else
        atomic_store(&g_installed, 1);
    pthread_mutex_unlock(&g_install_lock);
    return rc;
}

int omx_fault_trap_installed(void)
{
    return atomic_load(&g_installed);
}

int omx_fault_trap_thread_arm(void)
{
    const long page = sysconf(_SC_PAGESIZE);
    const long min = sysconf(_SC_SIGSTKSZ);
    size_t size = TRAP_STACK_MIN;
    stack_t cur, ss;
    uint8_t *map;

    t_frame = NULL;     // the thread's first write of the variable is here, outside any block
    if (t_armed)
        return 0;
    if (sigaltstack(NULL, &cur) == 0 && !(cur.ss_flags & SS_DISABLE) && cur.ss_size >= TRAP_STACK_MIN)
    {
        t_armed = 1;    // the thread has a stack of its own: kept
        return 0;
    }
    if (min > 0 && (size_t)min > size)
        size = (size_t)min;
    size = (size + (size_t)page - 1) / (size_t)page * (size_t)page;
    // a guard page under the stack, so a handler that overflows it faults rather than writes into a neighbour
    map = mmap(NULL, size + (size_t)page, PROT_READ | PROT_WRITE, MAP_PRIVATE | MAP_ANONYMOUS | MAP_STACK, -1, 0);
    if (map == MAP_FAILED)
        return -1;
    mprotect(map, (size_t)page, PROT_NONE);
    ss.ss_sp = map + page;
    ss.ss_size = size;
    ss.ss_flags = 0;
    if (sigaltstack(&ss, NULL) != 0)
    {
        munmap(map, size + (size_t)page);
        return -1;
    }
    t_armed = 1;
    return 0;
}

uint64_t omx_fault_trap_call(const void *lo, size_t len, struct omx_fault_trap_info *info, struct omx_abi_guard *g, const char *call,
                             const void *fn, uint64_t a0, uint64_t a1)
{
    struct trap_frame f;
    uint64_t v;

    info->signo = 0;
    info->code = 0;
    info->addr = 0;
    if (!atomic_load_explicit(&g_installed, memory_order_relaxed))
        return omx_abi_g(g, call, fn, a0, a1, 0, 0, 0, 0);
    f.lo = (uintptr_t)lo;
    f.hi = lo ? (uintptr_t)lo + len : (uintptr_t)lo;
    f.prev = t_frame;
    f.signo = 0;
    f.code = 0;
    f.addr = 0;
    // no signal mask saved: the handler is SA_NODEFER, so the mask is the one the call was made with
    if (sigsetjmp(f.env, 0) != 0)
    {
        // back from the handler, which put the outer call back in t_frame: the fault was contained
        info->signo = f.signo;
        info->code = f.code;
        info->addr = f.addr;
        fesetenv(FE_DFL_ENV);   // whatever the plugin left in the control registers is not the host's
        return 0;
    }
    t_frame = &f;
    atomic_signal_fence(memory_order_seq_cst);
    v = omx_abi_g(g, call, fn, a0, a1, 0, 0, 0, 0);
    atomic_signal_fence(memory_order_seq_cst);
    t_frame = f.prev;
    return v;
}

/* omx-clap/stage.h: the stage's process call through the trap, its region the instance's own bounce mapping */
int omx_clap_stage_process_trapped(struct omx_clap_stage *s, clap_process_status *status)
{
    struct omx_fault_trap_info info;
    struct omx_clap_instance *in = NULL;
    const void *lo = NULL;
    size_t len = 0;
    uint64_t v;

    if (s->guard_off == OMX_CLAP_GUARD_OFF)
    {
        in = (struct omx_clap_instance *)(void *)((char *)s - offsetof(struct omx_clap_instance, stage));
        lo = in->bounce_map;
        len = in->bounce_map_len;
    }
    v = omx_fault_trap_call(lo, len, &info, omx_clap_stage_guard(s), "process", (const void *)s->plugin->process, OMX_ABI_A(s->plugin),
                            OMX_ABI_A(&s->proc));
    if (!info.signo)
    {
        *status = (clap_process_status)(int32_t)v;
        return 0;
    }
    if (in)
    {
        in->trap_code = info.code;
        in->trap_addr = info.addr;
        atomic_store_explicit(&in->trap_signo, info.signo, memory_order_release);
    }
    atomic_store_explicit(&s->h.fault, OMX_HOSTED_FAULT_TRAPPED, memory_order_release);
    return info.signo;
}
