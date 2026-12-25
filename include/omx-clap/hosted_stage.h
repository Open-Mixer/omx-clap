/* SPDX-License-Identifier: GPL-3.0-or-later */
/*
 * This file is part of omx-clap-host.
 *
 * omx-clap-host is free software: you can redistribute it and/or modify
 * it under the terms of the GNU General Public License as published by
 * the Free Software Foundation, either version 3 of the License, or
 * (at your option) any later version.
 *
 * omx-clap-host is distributed in the hope that it will be useful,
 * but WITHOUT ANY WARRANTY; without even the implied warranty of
 * MERCHANTABILITY or FITNESS FOR A PARTICULAR PURPOSE.  See the
 * GNU General Public License for more details.
 *
 * You should have received a copy of the GNU General Public License
 * along with omx-clap-host.  If not, see <http://www.gnu.org/licenses/>.
 *
 * Copyright (C) 2026 Pau Aliagas <linuxnow@gmail.com>
 */

/** @file
 * @brief The format-independent core of a hosted stage: the bounce, bypass, fault and counters. */

/*
************************************************************************************************************************
*
* The format-free RT stage of a hosted plugin, part of libomx-clap: the private bounce, the commanded bypass, the
* one-block constant-gain crossfade and the deliver, the clamp, the non-finite strike, the finite scan, the preamble
* and the tail of a run, the warm-up drive and the parameter queue. omx-clap/stage.h is the CLAP body over it.
*
* Every function here is called from the RT body of a stage and from nowhere else: no allocation, no lock, no system
* call, pure arithmetic over the caller's buffers. The functions are inline so the consumer's own RT thread runs them
* without a call through the library; the layout of the structures is what a consumer and the library agree on.
*
************************************************************************************************************************
*/

#ifndef OMX_CLAP_HOSTED_STAGE_H
#define OMX_CLAP_HOSTED_STAGE_H


/*
************************************************************************************************************************
*           INCLUDE FILES
************************************************************************************************************************
*/

#include <math.h>
#include <stdatomic.h>
#include <stddef.h>
#include <stdint.h>
#include <string.h>

#include <omx-dsp/laws.h>
#include <omx-dsp/denormal.h>
#include <omx-dsp/units.h>
#include <omx-dsp/wetdry.h>

#include <omx-clap/host_limits.h>
#include <omx-clap/hosted_stage_limits.h>


/*
************************************************************************************************************************
*           CONFIGURATION DEFINES
************************************************************************************************************************
*/

/* A consumer that states contracts defines these before including the library's headers: the condition is a
 * precondition or a postcondition of the function that evaluates it, the label its name. Without them nothing is
 * evaluated, so a release build's audio thread pays nothing; tests/clap_stage_test.c is the consumer that evaluates
 * them, a failed one a FAIL line of its own. */
#ifndef CLAP_HOST_PRE
#define CLAP_HOST_PRE(cond, label) ((void)0)  ///< states the precondition `cond` under `label` when the consumer defines it, nothing otherwise
#endif
#ifndef CLAP_HOST_POST
#define CLAP_HOST_POST(cond, label) ((void)0)  ///< states the postcondition `cond` under `label` when the consumer defines it, nothing otherwise
#endif

/** what a stage guards, per stage: the clamp at OMX_HOSTED_STAGE_CLAMP_DBFS and the scan for non-finite output with its strike */
#define OMX_HOSTED_GUARD_CLAMP          1u
#define OMX_HOSTED_GUARD_NONFINITE      2u  ///< scan the output for non-finite samples
#define OMX_HOSTED_GUARDS_ALL           (OMX_HOSTED_GUARD_CLAMP | OMX_HOSTED_GUARD_NONFINITE)  ///< every guard


/*
************************************************************************************************************************
*           DATA TYPES
************************************************************************************************************************
*/

/** Why a hosted stage stopped running its plugin for good. Sticky; the control thread reads it. */
enum omx_hosted_fault
{
    OMX_HOSTED_FAULT_NONE = 0,
    OMX_HOSTED_FAULT_NONFINITE = 1,     ///< non-finite output blocks struck the counter out
    OMX_HOSTED_FAULT_PROCESS_ERROR = 2, ///< CLAP_PROCESS_ERROR blocks struck the counter out: the plugin did not run
                                        ///< the block (its own refusal, or a host fault its log names), never its output
    OMX_HOSTED_FAULT_TRAPPED = 3        ///< the plugin faulted inside its process call and the fault trap contained it
                                        ///< (fault_trap.h): at once, no strike count; the host calls nothing of it again
};

/** What one block was, for omx_hosted_run_end_why. */
enum omx_hosted_block
{
    OMX_HOSTED_BLOCK_USABLE = 1,        ///< finite output: delivered
    OMX_HOSTED_BLOCK_NONFINITE = 0,     ///< non-finite output: discarded, struck
    OMX_HOSTED_BLOCK_ERROR = -1,        ///< CLAP_PROCESS_ERROR: discarded, struck apart
    OMX_HOSTED_BLOCK_TRAPPED = -2       ///< the process call faulted and the trap contained it: discarded, the stage
                                        ///< already faulted OMX_HOSTED_FAULT_TRAPPED, nothing struck
};

/**
 * The core of a hosted stage, embedded by each format's stage as `h` at offset 0: the private bounce, the legs, the
 * commanded bypass, the body the lane carried, the sticky fault and the counters every hosted body keeps. The
 * format's own state lives beside it, never in it.
 */
struct omx_hosted_stage
{
    // bound by the control thread before publish
    uint32_t n_in,                      ///< input legs: 0, 1 or 2 (0 is an instrument)
             n_out;                     ///< output legs: 1 or 2
    uint32_t max_block;                 ///< the bounce capacity, in frames
    float *in_l,                        ///< the private bounce's left input, max_block frames
          *in_r,                        ///< the right input, max_block frames
          *out_l,                       ///< the left output, max_block frames
          *out_r;                       ///< the right output, max_block frames
    uint32_t guards;                    ///< OMX_HOSTED_GUARD_*, set before publish

    // control thread -> RT
    _Atomic uint32_t bypass;            ///< commanded bypass: nonzero = the lane carries dry

    // RT-owned; the control thread reads them relaxed
    _Atomic uint32_t rendered_wet;      ///< the body the lane carried on the last block
    _Atomic uint32_t fault;             ///< enum omx_hosted_fault
    _Atomic uint32_t runs;              ///< live plugin calls
    _Atomic uint32_t nonfinite_blocks;  ///< discarded blocks: non-finite output (a CLAP_PROCESS_ERROR block is the
                                        ///< format's own counter, struck through omx_hosted_run_end_why)
    _Atomic uint32_t clamped_samples;   ///< samples clamped at OMX_HOSTED_STAGE_CLAMP_DBFS
    _Atomic uint32_t oversize_blocks;   ///< a block longer than the bounce: passed through, not run
};

/** The private bounce a hosted stage is bound to: four distinct buffers of `max_block` frames. */
struct omx_hosted_bounce
{
    float *in_l,                ///< the left input
          *in_r,                ///< the right input
          *out_l,               ///< the left output
          *out_r;               ///< the right output
    uint32_t max_block;         ///< the capacity of each buffer, in frames
};

/** What the RT body does with a block: omx_hosted_run_begin's verdict. */
enum omx_hosted_verdict
{
    OMX_HOSTED_SKIP = 0,    ///< oversize: passed through untouched and counted; the lane carried dry
    OMX_HOSTED_IDLE = 1,    ///< steady bypass: plugin idle, lane bit-identical
    OMX_HOSTED_GO = 2       ///< the dry block is in the bounce: run the plugin, then omx_hosted_run_end
};

/** One queued parameter write: a CLAP param id (or an LV2 control's index), its value in the plugin's own units, the
 * cookie get_info returned for the id, and the kind of event it becomes. */
struct omx_hosted_param_record
{
    uint32_t id;                ///< the CLAP param id, or the LV2 control's index
    uint32_t type;              ///< 0, a plain value; else the CLAP event type it becomes (a modulation, a gesture)
    double value;               ///< the value in the plugin's own units
    void *cookie;               ///< what get_info returned for the id
};

/** Lock-free single producer (control thread), single consumer (RT); cap a power of two; owns no memory. */
struct omx_hosted_param_queue
{
    struct omx_hosted_param_record *recs;   ///< the record storage
    uint32_t cap;                           ///< the capacity in records, a power of two
    _Atomic uint32_t head;              ///< consumer: the next record to pop
    _Atomic uint32_t tail;              ///< producer: the next slot to push
};


/*
************************************************************************************************************************
*           THE STAGE
************************************************************************************************************************
*/

/** The counter store: one writer, so a relaxed load-add-store needs no read-modify-write. */
static inline void omx_hosted_count(_Atomic uint32_t *c, uint32_t by)
{
    atomic_store_explicit(c, atomic_load_explicit(c, memory_order_relaxed) + by, memory_order_relaxed);
}

/** 1 when every sample of the leg lies inside [-c, c] (a NaN does not): a read-only scan, nothing written. On the bits:
 * |x| <= c exactly when the magnitude's bits are at most c's (a NaN's and an infinity's are above any finite c's), and
 * both below 2^31, so c's bits less the sample's borrow into bit 31 for every sample outside. Integer and, sub and or in
 * fixed runs of 16: an engine's -O2 vectorizes it. */
static inline int omx_hosted_within(const float *b, uint32_t n, float c)
{
    enum { RUN = 16 };
    uint32_t cb;
    uint32_t out = 0;
    uint32_t i = 0;
    uint32_t j;

    memcpy(&cb, &c, sizeof cb);
    for (; i + RUN <= n; i += RUN)
        for (j = 0; j < RUN; j++)
        {
            uint32_t u;
            memcpy(&u, &b[i + j], sizeof u);
            out |= cb - (u & 0x7fffffffu);
        }
    for (; i < n; i++)
    {
        uint32_t u;
        memcpy(&u, &b[i], sizeof u);
        out |= cb - (u & 0x7fffffffu);
    }
    return (out >> 31) == 0u;
}

/** Clamp one leg to the ceiling, returning how many samples it moved. Branch-free: fminf(fmaxf(x, -c), c) bit for bit
 * with no libm call a sample (a NaN, which the non-finite guard strikes first, reads a ceiling). Fixed runs of 16, which an engine's -O2 vectorizes.
 * A leg already inside the ceiling, every block of a sane plugin, is only read (omx_hosted_within): the clamp would
 * write each sample back as it was and move none. */
static inline uint32_t omx_hosted_clamp(float *b, uint32_t n)
{
    enum { RUN = 16 };
    const float c = omx_db_to_lin(OMX_HOSTED_STAGE_CLAMP_DBFS);
    const float low = -c;
    uint32_t moved = 0;
    uint32_t i = 0;
    uint32_t j;

    if (omx_hosted_within(b, n, c))
        return 0;
    for (; i + RUN <= n; i += RUN)
    {
        float *const run = b + i;
        int32_t over = 0;

        for (j = 0; j < RUN; j++)
        {
            const float x = run[j];
            const float top = x < c ? x : c;

            over += (int32_t)(x > c) + (int32_t)(x < low);
            run[j] = top > low ? top : low;
        }
        moved += (uint32_t)over;
    }
    for (; i < n; i++)
    {
        const float x = b[i];
        const float top = x < c ? x : c;

        moved += (uint32_t)(x > c) + (uint32_t)(x < low);
        b[i] = top > low ? top : low;
    }
    return moved;
}

/** A discarded block: count it, and at the strike count fault the stage for good. The lane already holds the dry
 * block; the caller marks the body dry so the next usable block fades back in. */
static inline void omx_hosted_strike_as(_Atomic uint32_t *blocks, _Atomic uint32_t *fault, uint32_t kind)
{
    omx_hosted_count(blocks, 1);
    if (atomic_load_explicit(blocks, memory_order_relaxed) >= OMX_HOSTED_STAGE_NON_FINITE_STRIKES)
        atomic_store_explicit(fault, kind, memory_order_relaxed);
}

/** A discarded block of non-finite output: omx_hosted_strike_as with the non-finite fault, the strike every host knew. */
static inline void omx_hosted_strike(_Atomic uint32_t *blocks, _Atomic uint32_t *fault)
{
    omx_hosted_strike_as(blocks, fault, OMX_HOSTED_FAULT_NONFINITE);
}

/**
 * Deliver the block onto the lane, choosing the body: a steady wet block is copied, and every change of body, wet after
 * dry (the first block after publish, a recovery) or dry after wet (a commanded bypass), is one crossfade between the dry
 * input (in_*) and the wet output (out_l, wet_r). `r` is NULL on a mono lane, and then only `l` is written.
 */
static inline void omx_hosted_deliver(int want_wet, int was_wet, float *l, float *r, const float *in_l, const float *in_r,
                                      const float *out_l, const float *wet_r, uint32_t n)
{
    if (want_wet && was_wet)
    {
        memcpy(l, out_l, n * sizeof(float));
        if (r)
            memcpy(r, wet_r, n * sizeof(float));
    }
    else if (want_wet)
    {
        omx_wetdry_xfade_block(l, in_l, out_l, n);
        if (r)
            omx_wetdry_xfade_block(r, in_r, wet_r, n);
    }
    else
    {
        omx_wetdry_xfade_block(l, out_l, in_l, n);
        if (r)
            omx_wetdry_xfade_block(r, wet_r, in_r, n);
    }
}

/**
 * Control thread, before the plugin exists: zero the whole format stage (`size` bytes, of which the hosted core is the
 * head: every format header asserts offsetof(..., h) == 0), bind its bounce and guard everything. Returns -1 (stage
 * unusable) unless the four buffers are present and distinct, out-of-place being the stage's first guarantee, and the
 * capacity is non-zero.
 */
static inline int omx_hosted_stage_init(void *stage, size_t size, const struct omx_hosted_bounce *bounce)
{
    struct omx_hosted_stage *h;
    const float *b[4];
    int i, j;

    if (stage == NULL || bounce == NULL)
        return -1;
    memset(stage, 0, size);
    b[0] = bounce->in_l;
    b[1] = bounce->in_r;
    b[2] = bounce->out_l;
    b[3] = bounce->out_r;
    for (i = 0; i < 4; i++)
    {
        if (b[i] == NULL)
            return -1;
        for (j = 0; j < i; j++)
            if (b[i] == b[j])
                return -1;
    }
    if (bounce->max_block == 0)
        return -1;
    h = (struct omx_hosted_stage *)stage;
    h->in_l = bounce->in_l;
    h->in_r = bounce->in_r;
    h->out_l = bounce->out_l;
    h->out_r = bounce->out_r;
    h->max_block = bounce->max_block;
    h->guards = OMX_HOSTED_GUARDS_ALL;
    return 0;
}

/** RT: are the plugin's output legs finite? A mono body writes only out_l. */
static inline int omx_hosted_out_finite(const struct omx_hosted_stage *h, uint32_t n)
{
    if (!(h->guards & OMX_HOSTED_GUARD_NONFINITE))
        return 1;
    return omx_block_finite(h->out_l, n) && omx_block_finite(h->n_out == 2 ? h->out_r : NULL, n);
}

/**
 * RT, the preamble both bodies share: a block longer than the bounce is passed through untouched and counted (the
 * plugin never sees a block it was not sized for); `want_wet` reads the commanded bypass and the sticky fault; a steady
 * bypass touches nothing; otherwise the dry block is copied into the bounce (in_r the dry R, or the mono mirror).
 */
static inline enum omx_hosted_verdict omx_hosted_run_begin(struct omx_hosted_stage *h, const float *l, const float *r,
                                                           uint32_t n, uint32_t *want_wet)
{
    if (n > h->max_block)
    {
        omx_hosted_count(&h->oversize_blocks, 1);
        atomic_store_explicit(&h->rendered_wet, 0, memory_order_release);   ///< the lane carried dry: the next block fades back in
        return OMX_HOSTED_SKIP;
    }
    *want_wet = atomic_load_explicit(&h->bypass, memory_order_acquire) == 0u
                && atomic_load_explicit(&h->fault, memory_order_relaxed) == OMX_HOSTED_FAULT_NONE;
    if (!*want_wet && !atomic_load_explicit(&h->rendered_wet, memory_order_relaxed))
        return OMX_HOSTED_IDLE;
    memcpy(h->in_l, l, n * sizeof(float));
    memcpy(h->in_r, r ? r : l, n * sizeof(float));
    return OMX_HOSTED_GO;
}

/**
 * RT, the tail both bodies share: count the run; an unusable block is discarded (the lane already holds the dry block:
 * counted, and struck when the stage guards for non-finite output); a usable one is clamped on both legs when the stage
 * clamps, counted, and delivered as the body `want_wet` names, one crossfade on every change of body; the lane is finite
 * afterwards.
 */
/**
 * End a block knowing what it was: usable blocks are delivered as omx_hosted_run_end does; a non-finite block strikes
 * `nonfinite_blocks`; a CLAP_PROCESS_ERROR block strikes `errors`, the format's own counter (omx_clap_stage.process_errors),
 * counted once here, with its own fault, so the plugin not running a block is never reported as its output. `errors`
 * NULL falls back to the non-finite counter.
 */
static inline void omx_hosted_run_end_why(struct omx_hosted_stage *h, int block, _Atomic uint32_t *errors, uint32_t want_wet, float *l,
                                          float *r, uint32_t n)
{
    const float *wet_r;

    omx_hosted_count(&h->runs, 1);
    if (block == OMX_HOSTED_BLOCK_TRAPPED)
    {
        // the trap faulted the stage already: the lane holds the dry block, and the body is dry from here on
        atomic_store_explicit(&h->rendered_wet, 0, memory_order_release);
        return;
    }
    if (block != OMX_HOSTED_BLOCK_USABLE)
    {
        // a process error is counted and struck apart from non-finite output: the plugin did not run the block, so
        // nothing of it was its output, and the fault says so
        const int error = block == OMX_HOSTED_BLOCK_ERROR && errors != NULL;
        _Atomic uint32_t *blocks = error ? errors : &h->nonfinite_blocks;
        const uint32_t kind = error ? OMX_HOSTED_FAULT_PROCESS_ERROR : OMX_HOSTED_FAULT_NONFINITE;

        if (h->guards & OMX_HOSTED_GUARD_NONFINITE)
            omx_hosted_strike_as(blocks, &h->fault, kind);
        else
            omx_hosted_count(blocks, 1);
        atomic_store_explicit(&h->rendered_wet, 0, memory_order_release);
        return;
    }
    if (h->guards & OMX_HOSTED_GUARD_CLAMP)
    {
        uint32_t moved = omx_hosted_clamp(h->out_l, n);

        if (h->n_out == 2)
            moved += omx_hosted_clamp(h->out_r, n);
        if (moved)
            omx_hosted_count(&h->clamped_samples, moved);
    }
    wet_r = h->n_out == 2 ? h->out_r : h->out_l;
    if (l != NULL && (!want_wet || !atomic_load_explicit(&h->rendered_wet, memory_order_relaxed)))
    {
        // a change of body fades between the plugin's output and the dry in the bounce's input legs, which the plugin
        // was handed and may have written (in place, with no in_place_pair): they are taken again from the lane, which
        // the plugin never sees. A steady block reads no dry and copies nothing. A caller that hands no lane (the wide
        // and direct bodies, on an unusable block only) never reaches here
        memcpy(h->in_l, l, n * sizeof(float));
        memcpy(h->in_r, r ? r : l, n * sizeof(float));
    }
    omx_hosted_deliver((int)want_wet, (int)atomic_load_explicit(&h->rendered_wet, memory_order_relaxed), l, r, h->in_l,
                       h->in_r, h->out_l, wet_r, n);
    atomic_store_explicit(&h->rendered_wet, want_wet, memory_order_release);
    CLAP_HOST_POST((omx_block_finite(l, n) && omx_block_finite(r, n)) || !(h->guards & OMX_HOSTED_GUARD_NONFINITE), "finite");
}

/** The entry point a host that knows only whether the block was usable keeps: not usable is non-finite output. */
static inline void omx_hosted_run_end(struct omx_hosted_stage *h, int usable, uint32_t want_wet, float *l, float *r, uint32_t n)
{
    omx_hosted_run_end_why(h, usable ? OMX_HOSTED_BLOCK_USABLE : OMX_HOSTED_BLOCK_NONFINITE, NULL, want_wet, l, r, n);
}

/**
 * Control thread, the warm-up: OMX_HOSTED_STAGE_WARMUP_BLOCKS blocks of `n` frames through `block`, the format's own drain, run
 * and MXCSR path, the first half held at OMX_HOSTED_STAGE_WARMUP_LEVEL_DBFS, the second half silent, touching every bounce page.
 * Returns how many blocks `block` reported unusable (anything but 0 means do not publish), or UINT32_MAX when `n` does
 * not fit the bounce. The live counters are untouched.
 */
static inline uint32_t omx_hosted_prime(struct omx_hosted_stage *h, uint32_t n, int (*block)(void *ctx, uint32_t n), void *ctx)
{
    uint32_t bad = 0;
    uint32_t b, i;

    if (n == 0 || n > h->max_block)
        return UINT32_MAX;
    for (b = 0; b < OMX_HOSTED_STAGE_WARMUP_BLOCKS; b++)
    {
        const float v = b < OMX_HOSTED_STAGE_WARMUP_BLOCKS / 2u ? omx_db_to_lin(OMX_HOSTED_STAGE_WARMUP_LEVEL_DBFS) : 0.0f;

        for (i = 0; i < n; i++)
            h->in_l[i] = h->in_r[i] = v;
        if (!block(ctx, n))
            bad++;
    }
    return bad;
}

/** Bind the queue `q` to the `cap` records at `recs`, `cap` a power of two: 0, or -1 for a bad argument. */
static inline int omx_hosted_queue_init(struct omx_hosted_param_queue *q, struct omx_hosted_param_record *recs, uint32_t cap)
{
    if (q == NULL || recs == NULL || cap == 0 || (cap & (cap - 1u)) != 0)
        return -1;
    q->recs = recs;
    q->cap = cap;
    atomic_store_explicit(&q->head, 0, memory_order_relaxed);
    atomic_store_explicit(&q->tail, 0, memory_order_relaxed);
    return 0;
}

/** Control thread: enqueue one record of `type` (0, a plain value; else the CLAP event type it becomes). -1 when the
 * ring is full or unbound. */
static inline int omx_hosted_queue_push_typed(struct omx_hosted_param_queue *q, uint32_t id, uint32_t type, double value,
                                              void *cookie)
{
    const uint32_t tail = atomic_load_explicit(&q->tail, memory_order_relaxed);
    const uint32_t head = atomic_load_explicit(&q->head, memory_order_acquire);
    struct omx_hosted_param_record *r;

    if (q->recs == NULL || tail - head >= q->cap)
        return -1;
    r = &q->recs[tail & (q->cap - 1u)];
    r->id = id;
    r->type = type;
    r->value = value;
    r->cookie = cookie;
    atomic_store_explicit(&q->tail, tail + 1u, memory_order_release);
    return 0;
}

/** Control thread: enqueue one plain write. -1 when the ring is full or unbound. */
static inline int omx_hosted_queue_push(struct omx_hosted_param_queue *q, uint32_t id, double value, void *cookie)
{
    return omx_hosted_queue_push_typed(q, id, 0u, value, cookie);
}

/** RT: pop up to `max` records, handing each to `sink(ctx, record)` in order. Returns how many were handed over; the
 * surplus stays queued. One load of tail, one store of head. An unbound ring drains nothing. */
static inline uint32_t omx_hosted_queue_drain(struct omx_hosted_param_queue *q, uint32_t max,
                                              void (*sink)(void *ctx, const struct omx_hosted_param_record *r), void *ctx)
{
    uint32_t head, tail, n = 0;

    if (q->recs == NULL)
        return 0;
    head = atomic_load_explicit(&q->head, memory_order_relaxed);
    tail = atomic_load_explicit(&q->tail, memory_order_acquire);
    while (head != tail && n < max)
    {
        sink(ctx, &q->recs[head & (q->cap - 1u)]);
        head++;
        n++;
    }
    atomic_store_explicit(&q->head, head, memory_order_release);
    return n;
}

/** How many records wait in the ring (either thread, advisory). */
static inline uint32_t omx_hosted_queue_pending(const struct omx_hosted_param_queue *q)
{
    if (q->recs == NULL)
        return 0;
    return atomic_load_explicit(&q->tail, memory_order_acquire) - atomic_load_explicit(&q->head, memory_order_acquire);
}


/*
************************************************************************************************************************
*           END HEADER
************************************************************************************************************************
*/

#endif
