/* SPDX-License-Identifier: GPL-3.0-or-later */
/* Copyright (C) 2026 Pau Aliagas <linuxnow@gmail.com> */
/*
 * A call into a plugin that cannot break the host's frame. The calling convention gives a callee registers it must
 * hand back as it found them (aarch64: x19..x28, d8..d15, FPCR; x86-64: rbx, rbp, r12..r15, MXCSR's control bits and
 * the x87 control word). A plugin that returns with one changed corrupts whatever its host kept there across the call:
 * on a Raspberry Pi 5 the LSP limiters' run() returned with d15 changed, and the measurer that kept its sample rate in
 * d15 opened its next instance at 0 Hz.
 *
 * omx_abi_call6 (src/abi_guard.S) saves those registers, calls, compares, puts them back and says which ones changed.
 * The host's frame is safe after it; another plugin's state in the same process is not, so a plugin that changes one
 * is run only in a worker of its own.
 *
 * Installed twice: with libomx-clap's headers (omx-clap-host/), whose library exports omx_abi_call6, and with the
 * LV2 adapter's (omx-clap-lv2/), whose static archive carries its own hidden copy: a program that links only the archive
 * (plugin-qualify's measurers) defines OMX_ABI_LV2 before it includes this header, and gets that copy's names.
 */
#ifndef OMX_CLAP_ABI_GUARD_H
#define OMX_CLAP_ABI_GUARD_H

#include <stdatomic.h>
#include <stdint.h>

/* the core library exports the trampoline; the LV2 adapter's archive carries its own copy under its own name, hidden,
 * so a host links both (src/abi_guard.S) */
#if defined(OMX_ABI_LV2)
#define OMX_ABI_EXPORT __attribute__((visibility("hidden")))
#else
#define OMX_ABI_EXPORT __attribute__((visibility("default")))
#endif
#if defined(OMX_ABI_LV2)
#define omx_abi_call6 omx_lv2_abi_call6
#define omx_abi_call6d omx_lv2_abi_call6d
#define omx_abi_call6f omx_lv2_abi_call6f
#endif

#ifdef __cplusplus
extern "C" {
#endif

/* the bits of omx_abi_report's masks */
#if defined(__aarch64__)
#define OMX_ABI_X19             (1u << 0)       /* x19..x28: bits 0..9 */
#define OMX_ABI_D8              (1u << 10)      /* d8..d15: bits 10..17 */
#define OMX_ABI_FPCR            (1u << 18)
#define OMX_ABI_FP              (1u << 19)      /* x29, the frame pointer */
#define OMX_ABI_REGS            20
#define OMX_ABI_CONTROL         OMX_ABI_FPCR
#elif defined(__x86_64__)
#define OMX_ABI_RBX             (1u << 0)
#define OMX_ABI_RBP             (1u << 1)
#define OMX_ABI_R12             (1u << 2)       /* r12..r15: bits 2..5 */
#define OMX_ABI_MXCSR           (1u << 6)       /* its control bits: DAZ, the exception masks, rounding, FZ */
#define OMX_ABI_X87CW           (1u << 7)
#define OMX_ABI_DF              (1u << 8)       /* the direction flag, which a callee returns clear */
#define OMX_ABI_REGS            9
#define OMX_ABI_CONTROL         (OMX_ABI_MXCSR | OMX_ABI_X87CW | OMX_ABI_DF)
#endif

/* OMX_ABI_CONTROL: the control registers, which the guard writes back after the call like the others but which say
 * nothing of a broken frame. A library built with -ffast-math sets flush-to-zero from GCC's crtfastmath constructor
 * the moment it is loaded (Calf, the DPF and Zam plugins on aarch64): its init returns with FPCR changed and every
 * register the frame needs intact. Such a call is counted in ever and calls, but it does not take the first-clobber
 * record, which is what moves a plugin to a worker of its own: only a changed integer, vector or frame register does. */
#if !defined(OMX_ABI_CONTROL)
#define OMX_ABI_CONTROL         0u
#endif

/* What the calls made through one report changed. */
struct omx_abi_report
{
    uint32_t ever;          /* the union of every call's mask */
    uint32_t last;          /* the last call's mask: 0 when it changed nothing */
    uint64_t calls;         /* the calls that changed any */
};

/* fn(a0, ..., a5), its return value, with the callee-saved registers kept for the caller; r may be NULL. The
 * floating-point argument registers reach fn as the caller left them (omx_abi_call6d). */
OMX_ABI_EXPORT uint64_t omx_abi_call6(struct omx_abi_report *r, const void *fn, uint64_t a0, uint64_t a1, uint64_t a2, uint64_t a3,
                       uint64_t a4, uint64_t a5);

/* the same code with fn's one floating-point argument d, which reaches fn in its first floating-point register (an LV2
 * instantiate's sample rate), and with fn's double result */
OMX_ABI_EXPORT uint64_t omx_abi_call6d(struct omx_abi_report *r, const void *fn, uint64_t a0, uint64_t a1, uint64_t a2, uint64_t a3,
                        uint64_t a4, uint64_t a5, double d);
OMX_ABI_EXPORT double omx_abi_call6f(struct omx_abi_report *r, const void *fn, uint64_t a0, uint64_t a1, uint64_t a2, uint64_t a3,
                      uint64_t a4, uint64_t a5, double d);

/* One plugin's guard, shared by every thread that calls the plugin (the audio thread's process, the control thread's
 * extension calls, the thread pool's helpers). Each call keeps its mask in a report on its own stack; a call that
 * changed a register adds to the totals with relaxed atomics, and the first one claims the record with one exchange,
 * writes its call and block, and publishes its mask with a release store. No lock, no allocation, no log: the audio
 * thread may call through it. A control thread reads the record with omx_abi_guard_first. */
struct omx_abi_guard
{
    _Atomic uint64_t block;         /* the process or run calls made so far: the audio thread counts them (relaxed) */
    _Atomic uint32_t ever;          /* the union of every clobber's registers */
    _Atomic uint64_t calls;         /* the calls that changed any */
    _Atomic uint32_t claimed;       /* 1 once a clobber took the record */
    _Atomic uint32_t first_mask;    /* the first clobber's registers, 0 until its record is written */
    uint64_t first_block;           /* the block it happened in */
    const char *first_call;         /* the plugin function it happened in: "process", "run", "params.get_info", ... */
};

/* What a reader is given of the first clobber. */
struct omx_abi_clobber
{
    uint32_t mask;                  /* the registers, OMX_ABI_* bits; 0: none so far */
    uint64_t block;                 /* the block, counted from the plugin's first */
    const char *call;               /* the plugin function, a static string */
};

/* the audio thread's count of one more process or run call (relaxed: no other thread waits on it) */
static inline void omx_abi_guard_block(struct omx_abi_guard *g)
{
    atomic_fetch_add_explicit(&g->block, 1, memory_order_relaxed);
}

/* the control loop's wake (omx-clap/host.h, docs/control-loop.md), named weakly: the LV2 adapter's archive and a program
 * that links the guard without the core have none, and their first clobber is read by whoever asks, as before. The unit
 * that defines it (src/control_wake.c) names it strongly, so its definition is not made weak. Default visibility either
 * way: a hidden weak reference in the adapter's archive would bind to nothing in the program that links the core */
#if defined(OMX_CLAP_WAKE_UNIT)
extern void omx_clap_host_wake(void) __attribute__((visibility("default")));
#define OMX_ABI_GUARD_WAKE() omx_clap_host_wake()
#else
extern void omx_clap_host_wake(void) __attribute__((weak, visibility("default")));
#define OMX_ABI_GUARD_WAKE() do { if (omx_clap_host_wake) omx_clap_host_wake(); } while (0)
#endif

/* the guard's note of a call that changed `mask` */
static inline void omx_abi_guard_note(struct omx_abi_guard *g, const char *call, uint32_t mask)
{
    if (!mask)
        return;
    atomic_fetch_or_explicit(&g->ever, mask, memory_order_relaxed);
    atomic_fetch_add_explicit(&g->calls, 1, memory_order_relaxed);
    if (!(mask & ~OMX_ABI_CONTROL))
        return;                     /* only control registers, put back: counted, not a clobber of the frame */
    if (!atomic_exchange_explicit(&g->claimed, 1, memory_order_acq_rel))
    {
        g->first_call = call;
        g->first_block = atomic_load_explicit(&g->block, memory_order_relaxed);
        atomic_store_explicit(&g->first_mask, mask, memory_order_release);
        // the record is the host's to say (abi_clobber_notify): its tick is woken for it, once
        OMX_ABI_GUARD_WAKE();
    }
}

/* the first clobber of a frame register (not OMX_ABI_CONTROL alone), for any thread: 1 and *out filled when there was
 * one, 0 otherwise */
static inline int omx_abi_guard_first(const struct omx_abi_guard *g, struct omx_abi_clobber *out)
{
    const uint32_t mask = atomic_load_explicit(&((struct omx_abi_guard *)g)->first_mask, memory_order_acquire);

    if (!mask)
        return 0;
    out->mask = mask;
    out->block = g->first_block;
    out->call = g->first_call;
    return 1;
}

/* never called: a float or a double reaching an integer register is refused where it is written (omx_abi_gd passes a
 * double argument, omx_abi_gf takes a double result) */
uint64_t omx_abi_float_refused(void) __attribute__((error("a float or double cannot pass through OMX_ABI_A or OMX_ABI_CALL: use omx_abi_gd or omx_abi_gf")));

#define OMX_ABI_A(x) _Generic((x), float: omx_abi_float_refused(), double: omx_abi_float_refused(), \
                                  long double: omx_abi_float_refused(), default: (uint64_t)(uintptr_t)(x))

/* a plugin call through guard g (NULL: guarded, not recorded), named `call` for the record */
static inline uint64_t omx_abi_g(struct omx_abi_guard *g, const char *call, const void *fn, uint64_t a0, uint64_t a1,
                                 uint64_t a2, uint64_t a3, uint64_t a4, uint64_t a5)
{
    struct omx_abi_report r = { 0, 0, 0 };
    const uint64_t v = omx_abi_call6(&r, fn, a0, a1, a2, a3, a4, a5);

    if (g)
        omx_abi_guard_note(g, call, r.last);
    return v;
}

/* the same with fn's one double argument (a sample rate, a parameter value) */
static inline uint64_t omx_abi_gd(struct omx_abi_guard *g, const char *call, const void *fn, uint64_t a0, uint64_t a1,
                                  uint64_t a2, uint64_t a3, double d)
{
    struct omx_abi_report r = { 0, 0, 0 };
    const uint64_t v = omx_abi_call6d(&r, fn, a0, a1, a2, a3, 0, 0, d);

    if (g)
        omx_abi_guard_note(g, call, r.last);
    return v;
}

/* the same for fn's double result (a gain reading) */
static inline double omx_abi_gf(struct omx_abi_guard *g, const char *call, const void *fn, uint64_t a0, uint64_t a1,
                                uint64_t a2, uint64_t a3)
{
    struct omx_abi_report r = { 0, 0, 0 };
    const double v = omx_abi_call6f(&r, fn, a0, a1, a2, a3, 0, 0, 0.0);

    if (g)
        omx_abi_guard_note(g, call, r.last);
    return v;
}

/* a CLAP or LV2 bool result: only the low byte of the return register is defined */
#define OMX_ABI_BOOL(v) ((uint8_t)(v) != 0)

/* A plugin call written as the call it guards: OMX_ABI_CALL(g, "params.get_info", in->params->get_info, in->plugin, i,
 * &info) is in->params->get_info(in->plugin, i, &info) through the guard, with that call's own result type (a bool read
 * from the low byte; a pointer or an integer from the register). The call inside _Generic and __typeof__ is never
 * evaluated: fn and each argument are, once. Up to six arguments, integers or pointers; a double argument goes through
 * omx_abi_gd. OMX_ABI_VCALL is the same for a call whose result is not used. */
#define OMX_ABI_CAT_(a, b) a##b
#define OMX_ABI_CAT(a, b) OMX_ABI_CAT_(a, b)
#define OMX_ABI_N_(a, b, c, d, e, f, n, ...) n
#define OMX_ABI_N(...) OMX_ABI_N_(__VA_ARGS__, 6, 5, 4, 3, 2, 1, 0)
#define OMX_ABI_PAD1(a) OMX_ABI_A(a), 0, 0, 0, 0, 0
#define OMX_ABI_PAD2(a, b) OMX_ABI_A(a), OMX_ABI_A(b), 0, 0, 0, 0
#define OMX_ABI_PAD3(a, b, c) OMX_ABI_A(a), OMX_ABI_A(b), OMX_ABI_A(c), 0, 0, 0
#define OMX_ABI_PAD4(a, b, c, d) OMX_ABI_A(a), OMX_ABI_A(b), OMX_ABI_A(c), OMX_ABI_A(d), 0, 0
#define OMX_ABI_PAD5(a, b, c, d, e) OMX_ABI_A(a), OMX_ABI_A(b), OMX_ABI_A(c), OMX_ABI_A(d), OMX_ABI_A(e), 0
#define OMX_ABI_PAD6(a, b, c, d, e, f) OMX_ABI_A(a), OMX_ABI_A(b), OMX_ABI_A(c), OMX_ABI_A(d), OMX_ABI_A(e), OMX_ABI_A(f)
#define OMX_ABI_PAD(...) OMX_ABI_CAT(OMX_ABI_PAD, OMX_ABI_N(__VA_ARGS__))(__VA_ARGS__)
#define OMX_ABI_VCALL(g, name, fn, ...) ((void)omx_abi_g((g), (name), (const void *)(fn), OMX_ABI_PAD(__VA_ARGS__)))
#define OMX_ABI_CALL(g, name, fn, ...)                                                                                  \
    _Generic((fn)(__VA_ARGS__),                                                                                        \
        _Bool: (_Bool)OMX_ABI_BOOL(omx_abi_g((g), (name), (const void *)(fn), OMX_ABI_PAD(__VA_ARGS__))),              \
        float: omx_abi_float_refused(), double: omx_abi_float_refused(),                                               \
        default: (__typeof__((fn)(__VA_ARGS__)))(uintptr_t)omx_abi_g((g), (name), (const void *)(fn),                 \
                                                                     OMX_ABI_PAD(__VA_ARGS__)))

/* the register's name for bit `bit` of a mask, NULL past the last */
static inline const char *omx_abi_reg_name(unsigned bit)
{
#if defined(__aarch64__)
    static const char *const names[OMX_ABI_REGS] = {
        "x19", "x20", "x21", "x22", "x23", "x24", "x25", "x26", "x27", "x28",
        "d8", "d9", "d10", "d11", "d12", "d13", "d14", "d15", "fpcr", "x29",
    };
#elif defined(__x86_64__)
    static const char *const names[OMX_ABI_REGS] = { "rbx", "rbp", "r12", "r13", "r14", "r15", "mxcsr", "x87cw", "df" };
#endif
    return bit < OMX_ABI_REGS ? names[bit] : 0;
}

#ifdef __cplusplus
}
#endif

#endif
