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

/*
 * The chain of libomx-clap (omx-clap/chain.h, docs/chain.md, #311), by value: the fake plugins of this tree
 * (tests/fake.clap's passthrough and sidechain, tests/fake_compressor.clap's compressor) and stages of the test's own
 * (a gain, a one-pole low-pass and a delay that reports its length as its latency), each set of members built twice,
 * fresh, so one runs as a chain and the other in series, each member into a buffer of its own as one client each would.
 *
 *   clap_chain_test <fake.clap> <fake_compressor.clap>
 */

#include <pthread.h>
#include <stdatomic.h>
#include <stdint.h>
#include <stdlib.h>

#include <omx-clap/chain.h>
#include "test_util.h"

#define COMPRESSOR      "org.omx-clap-host.test.compressor"
#define CH              2u
#define FRAMES          OMX_CLAP_CHAIN_FRAMES_MAX
#define DELAY_MAX       64u
#define SETTLE_US       50000
#define SET_MAX         8u
#define LATENCY_PASS    64u     // the passthrough's default
#define LATENCY_PASS_B  100u    // the passthrough whose parameter 0 is written before it is published
#define LATENCY_NEXT    128u    // the passthrough's after a write of its parameter 0

/* what a member of a set is */
enum kind { K_PASS, K_PASS_B, K_SIDECHAIN, K_COMP, K_GAIN, K_LOWPASS, K_DELAY };

struct spec
{
    enum kind kind;
    float value;                // the gain, the low-pass coefficient, the delay in frames
};

/* a stage of the test's own, and what it saw */
struct stage
{
    enum kind kind;
    float value;
    float z[CH];                // the low-pass's state
    float ring[CH][DELAY_MAX];  // the delay's
    uint32_t pos;
    uint32_t calls;
    uint32_t aliased;           // calls handed an input that is its output
    const float *const *last_in;
    float *const *last_out;
};

struct member
{
    struct spec spec;
    struct omx_clap_instance *instance;
    struct stage stage;
    float *out[CH];             // the member's own output in series
};

struct set
{
    uint32_t n;
    struct member m[SET_MAX];
};

static const char *g_fake, *g_comp;

/* the latencies latency_changed was told */
struct told
{
    uint32_t calls;
    uint32_t last;
};

static void on_latency(void *ctx, uint32_t frames)
{
    struct told *told = ctx;

    told->calls++;
    told->last = frames;
}

static void stage_process(void *ctx, const float *const *in, float *const *out, uint32_t n)
{
    struct stage *s = ctx;
    uint32_t c, i;

    s->calls++;
    s->last_in = in;
    s->last_out = out;
    for (c = 0; c < CH; c++)
    {
        if ((const float *)out[c] == in[c])
            s->aliased++;
        for (i = 0; i < n; i++)
        {
            const float x = in[c][i];

            switch (s->kind)
            {
            case K_GAIN:
                out[c][i] = x * s->value;
                break;
            case K_LOWPASS:
                s->z[c] += s->value * (x - s->z[c]);
                out[c][i] = s->z[c];
                break;
            default:    // K_DELAY: each channel's ring advances together, so the position moves once per frame
                out[c][i] = s->ring[c][(s->pos + i) % (uint32_t)s->value];
                s->ring[c][(s->pos + i) % (uint32_t)s->value] = x;
                break;
            }
        }
    }
    if (s->kind == K_DELAY)
        s->pos = (s->pos + n) % (uint32_t)s->value;
}

static float *block_new(void)
{
    void *p = NULL;

    if (posix_memalign(&p, OMX_CLAP_CHAIN_ALIGN, (FRAMES + 64) * sizeof(float)) != 0)
        abort();
    memset(p, 0, (FRAMES + 64) * sizeof(float));
    return p;
}

/* the passthrough's latency parameter written and the restart it asks for run, the instance not published */
static void latency_to(struct omx_clap_instance *in, uint32_t frames)
{
    omx_clap_host_param_write(in, 0, frames);
    omx_clap_host_param_deliver(in);
    if (omx_clap_host_tick(in) && in->active)
        omx_clap_host_restart(in);
    omx_clap_host_settle(in, SETTLE_US);
}

static struct omx_clap_instance *instance_new(enum kind kind, int publish)
{
    struct omx_clap_instance *in = NULL;
    char why[OMX_CLAP_WHY_MAX] = "";
    const char *path = kind == K_COMP ? g_comp : g_fake;
    const char *id = kind == K_COMP ? COMPRESSOR : kind == K_SIDECHAIN ? FAKE_SIDECHAIN : FAKE_PASSTHROUGH;

    if (omx_clap_host_open(path, id, &in, why) != 0 || !in || omx_clap_host_activate(in, SAMPLE_RATE, FRAMES, why) != 0)
    {
        printf("FAIL %s cannot be opened and activated: %s\n", id, why);
        exit(1);
    }
    if (kind == K_PASS_B)
        latency_to(in, LATENCY_PASS_B);
    if (publish)
        omx_clap_host_publish(in, pthread_self());
    return in;
}

/* the members of `specs` but the ones `skip` has a bit for, each fresh */
static void set_new(struct set *set, const struct spec *specs, uint32_t n, uint32_t skip)
{
    uint32_t i, c;

    memset(set, 0, sizeof(*set));
    for (i = 0; i < n; i++)
    {
        struct member *m;

        if (skip & (1u << i))
            continue;
        m = &set->m[set->n++];
        m->spec = specs[i];
        if (specs[i].kind <= K_COMP)
            m->instance = instance_new(specs[i].kind, 1);
        else
        {
            m->stage.kind = specs[i].kind;
            m->stage.value = specs[i].value;
        }
        for (c = 0; c < CH; c++)
            m->out[c] = block_new();
    }
}

static void set_free(struct set *set)
{
    uint32_t i, c;

    for (i = 0; i < set->n; i++)
    {
        if (set->m[i].instance)
            omx_clap_host_close(set->m[i].instance);
        for (c = 0; c < CH; c++)
            free(set->m[i].out[c]);
    }
    set->n = 0;
}

static void member_desc(struct member *m, struct omx_clap_chain_member *d)
{
    omx_clap_chain_member_init(d);
    if (m->instance)
        d->instance = m->instance;
    else
    {
        d->process = stage_process;
        d->ctx = &m->stage;
        d->in_channels = d->out_channels = CH;
        d->latency = m->spec.kind == K_DELAY ? (uint32_t)m->spec.value : 0u;
    }
}

/* a chain of the set's members in order, the ones `bypassed` has a bit for added bypassed; their ids in `ids` */
static struct omx_clap_chain *chain_of(struct set *set, uint32_t bypassed, uint32_t *ids, struct told *told)
{
    struct omx_clap_chain_config config;
    struct omx_clap_chain *chain = NULL;
    uint32_t i, id;

    omx_clap_chain_config_init(&config);
    config.channels = CH;
    config.latency_changed = told ? on_latency : NULL;
    config.ctx = told;
    if (omx_clap_chain_create(&config, &chain) != OMX_CLAP_CHAIN_OK)
    {
        printf("FAIL a chain of %u channels cannot be created\n", CH);
        exit(1);
    }
    for (i = 0; i < set->n; i++)
    {
        struct omx_clap_chain_member d;

        member_desc(&set->m[i], &d);
        d.bypass = (bypassed >> i) & 1u;
        if (omx_clap_chain_add(chain, &d, OMX_CLAP_CHAIN_END, &id) != OMX_CLAP_CHAIN_OK)
        {
            printf("FAIL member %u cannot be added\n", i);
            exit(1);
        }
        if (ids)
            ids[i] = id;
    }
    return chain;
}

/* the set in series: each member from the one before it into its own buffer, the last one's copied to `out` */
static void series(struct set *set, const float *const *in, float *const *out, uint32_t n)
{
    const float *const *from = in;
    uint32_t i, c;

    for (i = 0; i < set->n; i++)
    {
        struct member *m = &set->m[i];

        if (m->instance)
            omx_clap_host_run_ports(m->instance, from, m->out, n);
        else
            stage_process(&m->stage, from, m->out, n);
        from = (const float *const *)m->out;
    }
    for (c = 0; c < CH; c++)
        memcpy(out[c], from[c], n * sizeof(float));
}

/* block `b` of the input: deterministic noise, its level stepping so the compressor acts on some blocks only */
static void input_block(float *const *in, uint32_t n, uint32_t b)
{
    static const float level[] = { 0.05f, 0.3f, 0.02f, 0.5f, 0.033f };
    static uint32_t seed = 12345u;
    uint32_t c, i;

    for (i = 0; i < n; i++)
        for (c = 0; c < CH; c++)
        {
            seed = seed * 1664525u + 1013904223u;
            in[c][i] = level[b % 5u] * ((float)(seed >> 8) / 8388608.0f - 1.0f);
        }
}

static const uint32_t g_sizes[] = { 256, 1, 64, 333, 4096, FRAMES, 128, 256, 7, 512 };
#define SIZES (sizeof(g_sizes) / sizeof(g_sizes[0]))

struct io
{
    float *in[CH], *a[CH], *b[CH];
};

static void io_new(struct io *io)
{
    uint32_t c;

    for (c = 0; c < CH; c++)
    {
        io->in[c] = block_new();
        io->a[c] = block_new();
        io->b[c] = block_new();
    }
}

static void io_free(struct io *io)
{
    uint32_t c;

    for (c = 0; c < CH; c++)
    {
        free(io->in[c]);
        free(io->a[c]);
        free(io->b[c]);
    }
}

static int same(float *const *a, float *const *b, uint32_t n)
{
    uint32_t c;

    for (c = 0; c < CH; c++)
        if (memcmp(a[c], b[c], n * sizeof(float)) != 0)
            return 0;
    return 1;
}

static struct omx_clap_chain_report report_of(struct omx_clap_chain *chain)
{
    struct omx_clap_chain_report r;

    omx_clap_chain_report_init(&r);
    if (omx_clap_chain_report(chain, &r) != OMX_CLAP_CHAIN_OK)
        printf("FAIL the report is refused\n");
    return r;
}

/* the fixture the identity, the bypass and the latency are read on: every kind of member, stateful ones among them */
static const struct spec g_ident[] = {
    { K_GAIN, 3.0f }, { K_COMP, 0 }, { K_LOWPASS, 0.25f }, { K_PASS, 0 }, { K_DELAY, 10 }, { K_COMP, 0 }, { K_SIDECHAIN, 0 },
};
#define IDENT_N 7u
// the passthrough's and the sidechain's 64 frames each (every effect of fake.clap reports its parameter 0) and the delay's 10
#define IDENT_LATENCY (2u * LATENCY_PASS + 10u)

/* a chain's output equals its members in series, bit for bit, over blocks of every size up to the blocks' */
static void t_identity(void)
{
    struct set a, b;
    struct io io;
    struct omx_clap_chain *chain;
    struct omx_clap_chain_report r;
    uint32_t k, ok = 0, equal = 0, moved = 0, runs[2], total = 0;

    set_new(&a, g_ident, IDENT_N, 0);
    set_new(&b, g_ident, IDENT_N, 0);
    io_new(&io);
    chain = chain_of(&a, 0, NULL, NULL);
    for (k = 0; k < 3u * SIZES; k++)
    {
        const uint32_t n = g_sizes[k % SIZES];

        input_block(io.in, n, k);
        ok += omx_clap_chain_process(chain, (const float *const *)io.in, io.a, n) == OMX_CLAP_CHAIN_OK;
        series(&b, (const float *const *)io.in, io.b, n);
        equal += same(io.a, io.b, n);
        moved += memcmp(io.a[0], io.in[0], n * sizeof(float)) != 0;
        total++;
    }
    CHECK(equal == total, "a chain of %u members (gain, compressor, low-pass, passthrough, delay, compressor, sidechain) equals them in series bit for bit: %u of %u blocks of 1 to %u frames",
          IDENT_N, equal, total, FRAMES);
    runs[0] = atomic_load(&a.m[1].instance->stage.h.runs);
    runs[1] = atomic_load(&a.m[6].instance->stage.h.runs);
    CHECK(ok == total && moved == total && runs[0] == total && runs[1] == total,
          "and the members acted: every cycle OMX_CLAP_CHAIN_OK (%u), every block differs from the input (%u of %u), the first compressor and the sidechain ran every cycle (%u, %u)",
          ok, moved, total, runs[0], runs[1]);
    r = report_of(chain);
    CHECK(r.members == IDENT_N && r.running == IDENT_N && r.channels == CH && r.latency == IDENT_LATENCY,
          "the report: %u members, %u running, %u channels, %u frames of latency (passthrough %u, sidechain %u, delay 10)", r.members, r.running, r.channels,
          r.latency, omx_clap_host_latency(a.m[3].instance), omx_clap_host_latency(a.m[6].instance));
    CHECK(a.m[2].stage.aliased == 0 && a.m[4].stage.aliased == 0, "no member is handed its input as its output (%u, %u)", a.m[2].stage.aliased, a.m[4].stage.aliased);
    omx_clap_chain_destroy(chain);
    set_free(&a);
    set_free(&b);

    // the oracle sees order: the same two members the other way round are not the chain
    {
        static const struct spec gc[] = { { K_GAIN, 3.0f }, { K_COMP, 0 } }, cg[] = { { K_COMP, 0 }, { K_GAIN, 3.0f } };
        uint32_t differ = 0;

        set_new(&a, gc, 2, 0);
        set_new(&b, cg, 2, 0);
        chain = chain_of(&a, 0, NULL, NULL);
        for (k = 0; k < SIZES; k++)
        {
            input_block(io.in, g_sizes[k], k);
            omx_clap_chain_process(chain, (const float *const *)io.in, io.a, g_sizes[k]);
            series(&b, (const float *const *)io.in, io.b, g_sizes[k]);
            differ += !same(io.a, io.b, g_sizes[k]);
        }
        CHECK(differ > 0, "the comparison sees order: gain then compressor differs from compressor then gain on %u of %u blocks", differ, (unsigned)SIZES);
        omx_clap_chain_destroy(chain);
        set_free(&a);
        set_free(&b);
    }

    // a chain of one member hands it the caller's own buffers and equals it alone
    {
        static const struct spec one[] = { { K_COMP, 0 } }, lp[] = { { K_LOWPASS, 0.5f } };
        uint32_t eq = 0;

        set_new(&a, one, 1, 0);
        set_new(&b, one, 1, 0);
        chain = chain_of(&a, 0, NULL, NULL);
        for (k = 0; k < SIZES; k++)
        {
            input_block(io.in, g_sizes[k], k);
            omx_clap_chain_process(chain, (const float *const *)io.in, io.a, g_sizes[k]);
            omx_clap_host_run_ports(b.m[0].instance, (const float *const *)io.in, io.b, g_sizes[k]);
            eq += same(io.a, io.b, g_sizes[k]);
        }
        CHECK(eq == SIZES, "a chain of one compressor equals the compressor alone, bit for bit: %u of %u blocks", eq, (unsigned)SIZES);
        omx_clap_chain_destroy(chain);
        set_free(&a);
        set_free(&b);
        set_new(&a, lp, 1, 0);
        chain = chain_of(&a, 0, NULL, NULL);
        omx_clap_chain_process(chain, (const float *const *)io.in, io.a, 64);
        CHECK(a.m[0].stage.last_in == (const float *const *)io.in && a.m[0].stage.last_out == io.a,
              "and is handed the caller's own input and output, no block between");
        omx_clap_chain_destroy(chain);
        set_free(&a);
    }
    io_free(&io);
}

/* the latency is the non-bypassed members' sum, told on every change and only on a change */
static void t_latency(void)
{
    static const struct spec lat[] = { { K_PASS, 0 }, { K_PASS_B, 0 }, { K_DELAY, 10 } };
    struct set a;
    struct told told = { 0, 0 };
    struct omx_clap_chain *chain;
    struct omx_clap_chain_member d;
    struct omx_clap_chain_report r;
    struct omx_clap_instance *pass;
    uint32_t ids[3], id;
    double value;

    set_new(&a, lat, 3, 0);
    CHECK(omx_clap_host_latency(a.m[0].instance) == LATENCY_PASS && omx_clap_host_latency(a.m[1].instance) == LATENCY_PASS_B,
          "the two passthroughs report %u and %u frames", omx_clap_host_latency(a.m[0].instance), omx_clap_host_latency(a.m[1].instance));
    chain = chain_of(&a, 0, ids, &told);
    r = report_of(chain);
    CHECK(r.latency == LATENCY_PASS + LATENCY_PASS_B + 10u && told.last == r.latency && told.calls == 3,
          "the chain's latency is the sum, %u + %u + 10 = %u frames, told at each of the 3 adds (%u, last %u)", LATENCY_PASS, LATENCY_PASS_B, r.latency,
          told.calls, told.last);

    CHECK(omx_clap_chain_member_latency_set(chain, ids[2], 20) == OMX_CLAP_CHAIN_OK && report_of(chain).latency == LATENCY_PASS + LATENCY_PASS_B + 20u
          && told.calls == 4 && told.last == LATENCY_PASS + LATENCY_PASS_B + 20u,
          "a stage's latency stated again, 20 frames: the sum %u, told (%u calls)", told.last, told.calls);
    CHECK(omx_clap_chain_member_latency_set(chain, ids[2], 20) == OMX_CLAP_CHAIN_OK && told.calls == 4,
          "the same latency stated again tells nothing (%u calls)", told.calls);
    CHECK(omx_clap_chain_member_latency_set(chain, ids[0], 5) == OMX_CLAP_CHAIN_ERR_ARG, "an instance's latency is not stated: it is read");
    CHECK(omx_clap_chain_member_latency_set(chain, 999, 5) == OMX_CLAP_CHAIN_ERR_NO_MEMBER, "a member that is not there is no member");

    // a bypassed member counts nothing, and counts again when it runs again
    CHECK(omx_clap_chain_bypass(chain, ids[1], 1) == OMX_CLAP_CHAIN_OK && report_of(chain).latency == LATENCY_PASS + 20u && told.last == LATENCY_PASS + 20u
          && report_of(chain).running == 2,
          "the passthrough of %u frames bypassed: the sum %u, %u running", LATENCY_PASS_B, told.last, report_of(chain).running);
    CHECK(omx_clap_chain_bypass(chain, ids[1], 0) == OMX_CLAP_CHAIN_OK && told.last == LATENCY_PASS + LATENCY_PASS_B + 20u,
          "and running again: %u", told.last);
    CHECK(omx_clap_chain_remove(chain, ids[0]) == OMX_CLAP_CHAIN_OK && told.last == LATENCY_PASS_B + 20u && report_of(chain).members == 2,
          "a member removed takes its latency with it: %u", told.last);

    // an instance whose latency changes (a write of the passthrough's parameter 0 and the restart it asks for), read
    // again by refresh: not published, so no cycle runs it while it restarts
    pass = instance_new(K_PASS, 0);
    omx_clap_chain_member_init(&d);
    d.instance = pass;
    CHECK(omx_clap_chain_add(chain, &d, 0, &id) == OMX_CLAP_CHAIN_OK && told.last == LATENCY_PASS_B + 20u + LATENCY_PASS,
          "an instance added at the head: %u", told.last);
    latency_to(pass, LATENCY_NEXT);
    CHECK(omx_clap_host_param_read(pass, 0, &value) == 0 && value == LATENCY_NEXT && omx_clap_host_latency(pass) == LATENCY_NEXT,
          "the instance restarted at %u frames", omx_clap_host_latency(pass));
    CHECK(report_of(chain).latency == LATENCY_PASS_B + 20u + LATENCY_PASS, "the chain has not read it yet: %u", report_of(chain).latency);
    CHECK(omx_clap_chain_refresh(chain) == OMX_CLAP_CHAIN_OK && told.last == LATENCY_PASS_B + 20u + LATENCY_NEXT
          && report_of(chain).latency == told.last,
          "refresh reads it and tells the new sum, %u", told.last);
    omx_clap_chain_destroy(chain);
    omx_clap_host_close(pass);
    set_free(&a);
}

/* a bypassed member adds nothing: no call, no latency, and the output of a chain built without it */
static void t_bypass(void)
{
    struct set a, b;
    struct io io;
    struct omx_clap_chain *with, *without;
    uint32_t k, eq = 0;
    // the low-pass and the delay, stateful both, bypassed
    const uint32_t skip = (1u << 2) | (1u << 4);

    set_new(&a, g_ident, IDENT_N, 0);
    set_new(&b, g_ident, IDENT_N, skip);
    io_new(&io);
    with = chain_of(&a, skip, NULL, NULL);
    without = chain_of(&b, 0, NULL, NULL);
    for (k = 0; k < 2u * SIZES; k++)
    {
        const uint32_t n = g_sizes[k % SIZES];

        input_block(io.in, n, k);
        omx_clap_chain_process(with, (const float *const *)io.in, io.a, n);
        omx_clap_chain_process(without, (const float *const *)io.in, io.b, n);
        eq += same(io.a, io.b, n);
    }
    CHECK(eq == 2u * SIZES, "the chain with the low-pass and the delay bypassed equals the chain built without them, bit for bit: %u of %u blocks", eq,
          2u * (unsigned)SIZES);
    CHECK(a.m[2].stage.calls == 0 && a.m[4].stage.calls == 0, "the bypassed members are never called (%u, %u)", a.m[2].stage.calls, a.m[4].stage.calls);
    CHECK(report_of(with).latency == report_of(without).latency && report_of(with).latency == IDENT_LATENCY - 10u && report_of(with).running == IDENT_N - 2u,
          "and add no latency: %u frames, as the chain without them (%u), %u of %u running", report_of(with).latency, report_of(without).latency,
          report_of(with).running, report_of(with).members);
    omx_clap_chain_destroy(with);
    omx_clap_chain_destroy(without);
    set_free(&a);
    set_free(&b);
    io_free(&io);
}

/* the removal's fixture: the member taken out (the low-pass, 2) has only memoryless members after it, so a chain built
 * without it, fed the same input from the start, holds the same state in every member the removal keeps */
static const struct spec g_remove[] = {
    { K_DELAY, 10 }, { K_GAIN, 3.0f }, { K_LOWPASS, 0.25f }, { K_COMP, 0 }, { K_PASS, 0 }, { K_COMP, 0 }, { K_SIDECHAIN, 0 },
};
#define REMOVE_N 7u
#define REMOVED 2u

/* a member removed, or bypassed while the cycles run: the chain closes around it, and the cycle after the call equals a
 * chain built without it, bit for bit */
static void t_remove(int by_bypass)
{
    struct set a, c;
    struct io io;
    struct omx_clap_chain *chain, *without;
    uint32_t ids[REMOVE_N], k, before = 0, after = 0, calls;
    const char *what = by_bypass ? "bypassed" : "removed";

    set_new(&a, g_remove, REMOVE_N, 0);
    set_new(&c, g_remove, REMOVE_N, 1u << REMOVED);
    io_new(&io);
    chain = chain_of(&a, 0, ids, NULL);
    without = chain_of(&c, 0, NULL, NULL);
    for (k = 0; k < SIZES; k++)
    {
        input_block(io.in, g_sizes[k], k);
        omx_clap_chain_process(chain, (const float *const *)io.in, io.a, g_sizes[k]);
        omx_clap_chain_process(without, (const float *const *)io.in, io.b, g_sizes[k]);
        before += !same(io.a, io.b, g_sizes[k]);
    }
    CHECK(before == SIZES, "before it is %s the low-pass moves every block (%u of %u differ from the chain without it)", what, before, (unsigned)SIZES);
    if (by_bypass)
        CHECK(omx_clap_chain_bypass(chain, ids[REMOVED], 1) == OMX_CLAP_CHAIN_OK, "the low-pass bypassed while the chain runs");
    else
        CHECK(omx_clap_chain_remove(chain, ids[REMOVED]) == OMX_CLAP_CHAIN_OK, "the low-pass removed while the chain runs");
    calls = a.m[REMOVED].stage.calls;
    for (k = 0; k < 2u * SIZES; k++)
    {
        const uint32_t n = g_sizes[k % SIZES];

        input_block(io.in, n, k);
        omx_clap_chain_process(chain, (const float *const *)io.in, io.a, n);
        omx_clap_chain_process(without, (const float *const *)io.in, io.b, n);
        after += same(io.a, io.b, n);
    }
    CHECK(after == 2u * SIZES, "from the cycle after it is %s the chain equals the chain built without it, bit for bit: %u of %u blocks", what, after,
          2u * (unsigned)SIZES);
    CHECK(a.m[REMOVED].stage.calls == calls, "and the %s member is not called again (%u calls)", what, a.m[REMOVED].stage.calls);
    CHECK(report_of(chain).running == REMOVE_N - 1u && report_of(chain).members == (by_bypass ? REMOVE_N : REMOVE_N - 1u),
          "the report: %u members, %u running", report_of(chain).members, report_of(chain).running);
    omx_clap_chain_destroy(chain);
    omx_clap_chain_destroy(without);
    set_free(&a);
    set_free(&c);
    io_free(&io);
}

/* the head and the tail taken out, then the last one: the chain closes at either end, and an empty chain passes dry */
static void t_ends(void)
{
    static const struct spec g3[] = { { K_GAIN, 2.0f }, { K_GAIN, 3.0f }, { K_GAIN, 5.0f } };
    struct set a, b;
    struct io io;
    struct omx_clap_chain *chain;
    uint32_t ids[3];

    io_new(&io);
    set_new(&a, g3, 3, 0);
    chain = chain_of(&a, 0, ids, NULL);
    input_block(io.in, 256, 1);

    set_new(&b, g3, 3, 1u << 0);
    CHECK(omx_clap_chain_remove(chain, ids[0]) == OMX_CLAP_CHAIN_OK, "the head removed");
    omx_clap_chain_process(chain, (const float *const *)io.in, io.a, 256);
    series(&b, (const float *const *)io.in, io.b, 256);
    CHECK(same(io.a, io.b, 256) && io.a[0][5] == (io.in[0][5] * 3.0f) * 5.0f, "the chain is x 3 then x 5: %g from %g", (double)io.a[0][5], (double)io.in[0][5]);
    set_free(&b);

    set_new(&b, g3, 3, (1u << 0) | (1u << 2));
    CHECK(omx_clap_chain_remove(chain, ids[2]) == OMX_CLAP_CHAIN_OK, "the tail removed");
    omx_clap_chain_process(chain, (const float *const *)io.in, io.a, 256);
    series(&b, (const float *const *)io.in, io.b, 256);
    CHECK(same(io.a, io.b, 256) && io.a[1][7] == io.in[1][7] * 3.0f, "the chain is x 3: %g from %g", (double)io.a[1][7], (double)io.in[1][7]);
    set_free(&b);

    CHECK(omx_clap_chain_remove(chain, ids[1]) == OMX_CLAP_CHAIN_OK && report_of(chain).members == 0, "the last member removed");
    omx_clap_chain_process(chain, (const float *const *)io.in, io.a, 256);
    CHECK(same(io.a, io.in, 256), "an empty chain copies its input to its output");
    CHECK(omx_clap_chain_process(chain, (const float *const *)io.in, io.in, 256) == OMX_CLAP_CHAIN_OK && same(io.a, io.in, 256),
          "and leaves it as it is in place");
    CHECK(omx_clap_chain_remove(chain, ids[1]) == OMX_CLAP_CHAIN_ERR_NO_MEMBER, "a member removed twice is no member the second time");
    omx_clap_chain_destroy(chain);
    set_free(&a);
    io_free(&io);
}

/* a cycle longer than the blocks passes: the input copied dry, no member run, said and counted */
static void t_long_cycle(void)
{
    static const struct spec g1[] = { { K_GAIN, 2.0f }, { K_GAIN, 0.5f } };
    struct set a;
    struct io io;
    struct omx_clap_chain *chain;
    uint32_t calls;
    int ret;

    io_new(&io);
    set_new(&a, g1, 2, 0);
    chain = chain_of(&a, 0, NULL, NULL);
    input_block(io.in, FRAMES + 1, 3);
    ret = omx_clap_chain_process(chain, (const float *const *)io.in, io.a, FRAMES);
    CHECK(ret == OMX_CLAP_CHAIN_OK && a.m[0].stage.calls == 1 && io.a[0][FRAMES - 1] == (io.in[0][FRAMES - 1] * 2.0f) * 0.5f,
          "a cycle of %u frames, the blocks' length, runs the members (%d)", FRAMES, ret);
    calls = a.m[0].stage.calls;
    memset(io.a[0], 0, (FRAMES + 1) * sizeof(float));
    memset(io.a[1], 0, (FRAMES + 1) * sizeof(float));
    io.in[0][FRAMES] = 0.123f;
    ret = omx_clap_chain_process(chain, (const float *const *)io.in, io.a, FRAMES + 1);
    CHECK(ret == OMX_CLAP_CHAIN_PASSED, "a cycle of %u frames passes: OMX_CLAP_CHAIN_PASSED (%d)", FRAMES + 1, ret);
    CHECK(same(io.a, io.in, FRAMES + 1) && a.m[0].stage.calls == calls && a.m[1].stage.calls == calls,
          "its input is its output, dry, every one of the %u frames, and no member ran (%u calls)", FRAMES + 1, a.m[0].stage.calls);
    CHECK(report_of(chain).passed == 1, "the report counts it: %llu", (unsigned long long)report_of(chain).passed);
    omx_clap_chain_destroy(chain);
    set_free(&a);
    io_free(&io);
}

/* every structure of another ABI or size is refused, nothing read and nothing written */
static void t_abi(void)
{
    struct omx_clap_chain_config config;
    struct omx_clap_chain_member d;
    struct omx_clap_chain_report r, canary_r;
    struct omx_clap_chain_member_info info, canary_i;
    struct omx_clap_chain *chain = (struct omx_clap_chain *)&config, *ok = NULL;
    struct stage st = { K_GAIN, 1.0f, { 0 }, { { 0 } }, 0, 0, 0, NULL, NULL };
    static const int32_t abi_delta[] = { 1, -1 };
    static const int32_t size_delta[] = { -4, 4, -1 };
    uint32_t i, refused = 0, tries = 0, untouched = 0;

    omx_clap_chain_config_init(&config);
    config.channels = CH;
    CHECK(config.abi == OMX_CLAP_CHAIN_ABI && config.size == sizeof(config), "the configuration says its ABI and its size (%u, %u)", config.abi, config.size);
    for (i = 0; i < 5; i++)
    {
        struct omx_clap_chain_config bad = config;

        if (i < 2)
            bad.abi = (uint32_t)((int32_t)config.abi + abi_delta[i]);
        else
            bad.size = (uint32_t)((int32_t)config.size + size_delta[i - 2]);
        chain = (struct omx_clap_chain *)&config;
        refused += omx_clap_chain_create(&bad, &chain) == OMX_CLAP_CHAIN_ERR_ABI && chain == NULL;
        tries++;
    }
    CHECK(refused == tries, "a configuration of another ABI (newer, 0) or size (smaller, larger, odd) is refused: %u of %u", refused, tries);
    CHECK(omx_clap_chain_create(&config, &ok) == OMX_CLAP_CHAIN_OK && ok, "this header's is created");

    refused = tries = 0;
    for (i = 0; i < 5; i++)
    {
        omx_clap_chain_member_init(&d);
        d.process = stage_process;
        d.ctx = &st;
        d.in_channels = d.out_channels = CH;
        if (i < 2)
            d.abi = (uint32_t)((int32_t)d.abi + abi_delta[i]);
        else
            d.size = (uint32_t)((int32_t)d.size + size_delta[i - 2]);
        refused += omx_clap_chain_add(ok, &d, OMX_CLAP_CHAIN_END, NULL) == OMX_CLAP_CHAIN_ERR_ABI;
        tries++;
    }
    CHECK(refused == tries && report_of(ok).members == 0, "a member of another ABI or size is refused, nothing added: %u of %u, %u members", refused, tries,
          report_of(ok).members);
    omx_clap_chain_member_init(&d);
    d.process = stage_process;
    d.ctx = &st;
    d.in_channels = d.out_channels = CH;
    CHECK(omx_clap_chain_add(ok, &d, OMX_CLAP_CHAIN_END, NULL) == OMX_CLAP_CHAIN_OK, "this header's is added");

    refused = tries = 0;
    for (i = 0; i < 5; i++)
    {
        memset(&r, 0xa5, sizeof(r));
        omx_clap_chain_report_init(&r);
        if (i < 2)
            r.abi = (uint32_t)((int32_t)r.abi + abi_delta[i]);
        else
            r.size = (uint32_t)((int32_t)r.size + size_delta[i - 2]);
        memset((char *)&r + 2 * sizeof(uint32_t), 0xa5, sizeof(r) - 2 * sizeof(uint32_t));
        canary_r = r;
        refused += omx_clap_chain_report(ok, &r) == OMX_CLAP_CHAIN_ERR_ABI;
        untouched += memcmp(&r, &canary_r, sizeof(r)) == 0;
        memset(&info, 0xa5, sizeof(info));
        omx_clap_chain_member_info_init(&info);
        if (i < 2)
            info.abi = (uint32_t)((int32_t)info.abi + abi_delta[i]);
        else
            info.size = (uint32_t)((int32_t)info.size + size_delta[i - 2]);
        memset((char *)&info + 2 * sizeof(uint32_t), 0xa5, sizeof(info) - 2 * sizeof(uint32_t));
        canary_i = info;
        refused += omx_clap_chain_member_info(ok, 0, &info) == OMX_CLAP_CHAIN_ERR_ABI;
        untouched += memcmp(&info, &canary_i, sizeof(info)) == 0;
        tries += 2;
    }
    CHECK(refused == tries && untouched == tries, "a report or a member's info of another ABI or size is refused and not written to: %u of %u refused, %u untouched",
          refused, tries, untouched);
    omx_clap_chain_member_info_init(&info);
    CHECK(omx_clap_chain_member_info(ok, 0, &info) == OMX_CLAP_CHAIN_OK && info.id != 0 && info.ctx == &st && info.in_channels == CH && info.out_channels == CH
          && info.position == 0 && info.instance == NULL && info.bypass == 0,
          "this header's info is written: id %u, position %u, %u in, %u out", info.id, info.position, info.in_channels, info.out_channels);
    omx_clap_chain_destroy(ok);
}

/* what the chain refuses besides the ABI */
static void t_refusals(void)
{
    struct omx_clap_chain_config config;
    struct omx_clap_chain_member d;
    struct omx_clap_chain *chain = NULL;
    struct stage st = { K_GAIN, 1.0f, { 0 }, { { 0 } }, 0, 0, 0, NULL, NULL };
    struct omx_clap_instance *wide = NULL;
    char why[OMX_CLAP_WHY_MAX];
    uint32_t i, added = 0;

    omx_clap_chain_config_init(&config);
    config.channels = 0;
    CHECK(omx_clap_chain_create(&config, &chain) == OMX_CLAP_CHAIN_ERR_WIDTH && !chain, "a chain of no channel is refused");
    config.channels = OMX_HOSTED_STAGE_PORT_CHANNELS + 1u;
    CHECK(omx_clap_chain_create(&config, &chain) == OMX_CLAP_CHAIN_ERR_WIDTH && !chain, "and one of %u", OMX_HOSTED_STAGE_PORT_CHANNELS + 1u);
    config.channels = CH;
    CHECK(omx_clap_chain_create(&config, &chain) == OMX_CLAP_CHAIN_OK, "a chain of %u channels", CH);

    omx_clap_chain_member_init(&d);
    CHECK(omx_clap_chain_add(chain, &d, OMX_CLAP_CHAIN_END, NULL) == OMX_CLAP_CHAIN_ERR_ARG, "a member that is neither an instance nor a stage is refused");
    d.process = stage_process;
    d.ctx = &st;
    d.instance = (struct omx_clap_instance *)&st;
    CHECK(omx_clap_chain_add(chain, &d, OMX_CLAP_CHAIN_END, NULL) == OMX_CLAP_CHAIN_ERR_ARG, "and one that is both");
    d.instance = NULL;
    // a width wider than the chain's blocks is refused, and so is a member that writes nothing: a width change between
    // neighbours never is (t_mixed_widths), nor a member that reads nothing (t_source_head)
    d.in_channels = CH + 1u;
    d.out_channels = CH;
    CHECK(omx_clap_chain_add(chain, &d, OMX_CLAP_CHAIN_END, NULL) == OMX_CLAP_CHAIN_ERR_WIDTH, "a stage of %u channels in, %u out is refused", CH + 1u, CH);
    d.in_channels = CH;
    d.out_channels = CH + 1u;
    CHECK(omx_clap_chain_add(chain, &d, OMX_CLAP_CHAIN_END, NULL) == OMX_CLAP_CHAIN_ERR_WIDTH, "and one of %u in, %u out", CH, CH + 1u);
    // a member of no channel in is a source, an instrument, and joins (t_source_head); one of no channel out is refused
    d.in_channels = CH;
    d.out_channels = 0;
    CHECK(omx_clap_chain_add(chain, &d, OMX_CLAP_CHAIN_END, NULL) == OMX_CLAP_CHAIN_ERR_WIDTH, "and one of no channel out");
    if (omx_clap_host_open(g_fake, FAKE_WIDE, &wide, why) == 0 && wide)
    {
        omx_clap_chain_member_init(&d);
        d.instance = wide;
        CHECK(omx_clap_chain_add(chain, &d, OMX_CLAP_CHAIN_END, NULL) == OMX_CLAP_CHAIN_ERR_WIDTH,
              "an instance of %u channels in, %u out is refused by its own widths", wide->main_in.channels, wide->main_out.channels);
        omx_clap_host_close(wide);
    }
    else
        CHECK(0, "%s opens: %s", FAKE_WIDE, why);
    omx_clap_chain_member_init(&d);
    d.process = stage_process;
    d.ctx = &st;
    d.in_channels = d.out_channels = CH;
    CHECK(omx_clap_chain_add(chain, &d, 1, NULL) == OMX_CLAP_CHAIN_ERR_ARG, "a position past the end is refused");
    for (i = 0; i < OMX_CLAP_CHAIN_MEMBERS_MAX + 1u; i++)
        added += omx_clap_chain_add(chain, &d, 0, NULL) == OMX_CLAP_CHAIN_OK;
    CHECK(added == OMX_CLAP_CHAIN_MEMBERS_MAX && omx_clap_chain_add(chain, &d, 0, NULL) == OMX_CLAP_CHAIN_ERR_FULL,
          "%u members are added and the next one is refused, full", added);
    CHECK(omx_clap_chain_bypass(chain, 999, 1) == OMX_CLAP_CHAIN_ERR_NO_MEMBER && omx_clap_chain_remove(chain, 0) == OMX_CLAP_CHAIN_ERR_NO_MEMBER,
          "a bypass or a removal of an id the chain never gave is no member");
    CHECK(omx_clap_chain_process(NULL, NULL, NULL, 64) == OMX_CLAP_CHAIN_ERR_ARG && omx_clap_chain_create(&config, NULL) == OMX_CLAP_CHAIN_ERR_ARG,
          "NULLs are refused");
    omx_clap_chain_destroy(chain);
}

/* the cycles run on a thread of their own while the control thread changes the chain: every block is one whole walk,
 * never half of the old one and half of the new, and no cycle waits */
struct rt
{
    struct omx_clap_chain *chain;
    _Atomic int stop;
    uint32_t blocks, torn, seen[4];
};

static void *rt_thread(void *arg)
{
    struct rt *rt = arg;
    static float in_l[64], in_r[64], out_l[64], out_r[64];
    const float *in[CH] = { in_l, in_r };
    float *out[CH] = { out_l, out_r };
    static const float values[4] = { 3.0f, 6.0f, 15.0f, 30.0f };
    uint32_t i, v;

    for (i = 0; i < 64; i++)
        in_l[i] = in_r[i] = 1.0f;
    while (!atomic_load(&rt->stop))
    {
        omx_clap_chain_process(rt->chain, in, out, 64);
        for (v = 0; v < 4; v++)
            if (out_l[0] == values[v])
                break;
        for (i = 0; i < 64; i++)
            if (out_l[i] != out_l[0] || out_r[i] != out_l[0])
                break;
        if (v == 4 || i < 64)
            rt->torn++;
        else
            rt->seen[v]++;
        rt->blocks++;
    }
    return NULL;
}

static void t_concurrent(void)
{
    static const struct spec g2[] = { { K_GAIN, 3.0f }, { K_GAIN, 2.0f } }, five = { K_GAIN, 5.0f };
    struct set a;
    struct member m5;
    struct omx_clap_chain_member d;
    struct rt rt;
    pthread_t thread;
    uint32_t ids[2], id5, i, changes = 0;

    memset(&rt, 0, sizeof(rt));
    set_new(&a, g2, 2, 0);
    rt.chain = chain_of(&a, 0, ids, NULL);
    memset(&m5, 0, sizeof(m5));
    m5.spec = five;
    m5.stage.kind = K_GAIN;
    m5.stage.value = 5.0f;
    member_desc(&m5, &d);
    pthread_create(&thread, NULL, rt_thread, &rt);
    for (i = 0; i < 400; i++)
    {
        changes += omx_clap_chain_bypass(rt.chain, ids[1], (int)(i & 1u)) == OMX_CLAP_CHAIN_OK;
        if (i % 4 == 0)
            changes += omx_clap_chain_add(rt.chain, &d, i % 8 ? 0 : OMX_CLAP_CHAIN_END, &id5) == OMX_CLAP_CHAIN_OK;
        else if (i % 4 == 2)
            changes += omx_clap_chain_remove(rt.chain, id5) == OMX_CLAP_CHAIN_OK;
        usleep(200);
    }
    atomic_store(&rt.stop, 1);
    pthread_join(thread, NULL);
    CHECK(changes == 600 && rt.torn == 0 && rt.blocks > 0, "%u changes while %u cycles ran: none torn (%u), each a whole walk", changes, rt.blocks, rt.torn);
    CHECK(rt.seen[0] && rt.seen[1] && rt.seen[2] && rt.seen[3], "and every walk was seen: x3 %u, x6 %u, x15 %u, x30 %u", rt.seen[0], rt.seen[1], rt.seen[2],
          rt.seen[3]);
    omx_clap_chain_destroy(rt.chain);
    set_free(&a);
}

/* a new order in one walk: refused when it is not every member once, the chain as it was; else the cycle after it runs
 * the members in that order, bit for bit as the members in series in it */
static void t_order(void)
{
    // the compressor cuts a block by its level, so the gain before it and after it are two outputs
    static const struct spec g3[] = { { K_GAIN, 3.0f }, { K_DELAY, 10 }, { K_COMP, 0 } };
    static const uint32_t order[3] = { 2, 0, 1 };
    struct set a, b;
    struct io io;
    struct omx_clap_chain *chain;
    uint32_t ids[3], bad[3], k, rev, matched = 0;
    struct omx_clap_chain_member_info info;

    io_new(&io);
    set_new(&a, g3, 3, 0);
    chain = chain_of(&a, 0, ids, NULL);
    rev = report_of(chain).revision;
    bad[0] = ids[0], bad[1] = ids[0], bad[2] = ids[1];
    CHECK(omx_clap_chain_order(chain, bad, 3) == OMX_CLAP_CHAIN_ERR_ARG, "an order naming a member twice is refused");
    bad[1] = 999;
    CHECK(omx_clap_chain_order(chain, bad, 3) == OMX_CLAP_CHAIN_ERR_NO_MEMBER, "an order naming an id the chain never gave is no member");
    CHECK(omx_clap_chain_order(chain, ids, 2) == OMX_CLAP_CHAIN_ERR_ARG && omx_clap_chain_order(NULL, ids, 3) == OMX_CLAP_CHAIN_ERR_ARG
          && omx_clap_chain_order(chain, NULL, 3) == OMX_CLAP_CHAIN_ERR_ARG, "an order of another count, a NULL chain or list, is refused");
    omx_clap_chain_member_info_init(&info);
    CHECK(report_of(chain).revision == rev && omx_clap_chain_member_info(chain, 0, &info) == OMX_CLAP_CHAIN_OK && info.id == ids[0],
          "and the refusals published nothing: revision %u, the first member id %u", report_of(chain).revision, info.id);

    // fresh members of the same kinds in series in the new order, fed the same blocks from the first
    {
        const struct spec g3_ordered[] = { g3[order[0]], g3[order[1]], g3[order[2]] };

        set_new(&b, g3_ordered, 3, 0);
    }
    bad[0] = ids[order[0]], bad[1] = ids[order[1]], bad[2] = ids[order[2]];
    CHECK(omx_clap_chain_order(chain, bad, 3) == OMX_CLAP_CHAIN_OK, "the compressor, the gain, the delay: the order taken");
    CHECK(report_of(chain).revision == rev + 1u, "in one walk: revision %u to %u", rev, report_of(chain).revision);
    for (k = 0; k < SIZES; k++)
    {
        input_block(io.in, g_sizes[k], k);
        omx_clap_chain_process(chain, (const float *const *)io.in, io.a, g_sizes[k]);
        series(&b, (const float *const *)io.in, io.b, g_sizes[k]);
        matched += same(io.a, io.b, g_sizes[k]);
    }
    CHECK(matched == SIZES, "from the cycle after it the chain is the members in series in that order, bit for bit: %u of %u blocks", matched,
          (unsigned)SIZES);
    omx_clap_chain_member_info_init(&info);
    CHECK(omx_clap_chain_member_info(chain, 0, &info) == OMX_CLAP_CHAIN_OK && info.id == ids[2] && info.position == 0,
          "the member at position 0 is the compressor: id %u", info.id);
    omx_clap_chain_destroy(chain);
    set_free(&a);
    set_free(&b);
    io_free(&io);
}

/* a member moved while the cycles run on a thread of their own: x2, x3 and x5 multiply to 30 in any order, so a cycle
 * whose walk misses a member answers 6, 10 or 15. A move made of a removal and an add publishes the walk without the
 * member in between: its cycles are counted, the gap a move made that way leaves. A move by omx_clap_chain_order is one
 * walk: no cycle misses the member. */
struct gap
{
    struct omx_clap_chain *chain;
    _Atomic int stop;
    _Atomic uint32_t blocks, short_walk;
};

static void *gap_thread(void *arg)
{
    struct gap *g = arg;
    static float in_l[16], in_r[16], out_l[16], out_r[16];
    const float *in[CH] = { in_l, in_r };
    float *out[CH] = { out_l, out_r };
    uint32_t i;

    for (i = 0; i < 16; i++)
        in_l[i] = in_r[i] = 1.0f;
    while (!atomic_load(&g->stop))
    {
        omx_clap_chain_process(g->chain, in, out, 16);
        if (out_l[0] != 30.0f || out_r[15] != 30.0f)
            atomic_fetch_add(&g->short_walk, 1u);
        atomic_fetch_add(&g->blocks, 1u);
    }
    return NULL;
}

/* PRE: g's thread runs cycles. POST: every cycle that began before the call is counted in g->blocks and, if it missed
 * the member, in g->short_walk. A change of the chain waits for the cycle that reads the old walk to leave, not for the
 * thread to count it: a thread that loses its core between the two counts it later, in the half that must have none. */
static void gap_counted(struct gap *g)
{
    const uint32_t from = atomic_load(&g->blocks);

    // the first cycle counted after `from` may have begun before the call, the second cannot
    while (atomic_load(&g->blocks) - from < 2u)
        usleep(20);
}

static void t_move_gap(void)
{
    static const struct spec g3[] = { { K_GAIN, 2.0f }, { K_GAIN, 3.0f }, { K_GAIN, 5.0f } };
    struct set a;
    struct gap g;
    struct omx_clap_chain_member d;
    pthread_t thread;
    uint32_t ids[3], order[3], i, moves = 0, by_pair, by_order, blocks_pair, blocks_order;

    memset(&g, 0, sizeof(g));
    set_new(&a, g3, 3, 0);
    g.chain = chain_of(&a, 0, ids, NULL);
    pthread_create(&thread, NULL, gap_thread, &g);
    // the x5 moved from the end to the front and back, 2000 times, each by a removal and an add at its new place
    for (i = 0; i < 2000; i++)
    {
        member_desc(&a.m[2], &d);
        moves += omx_clap_chain_remove(g.chain, ids[2]) == OMX_CLAP_CHAIN_OK
                 && omx_clap_chain_add(g.chain, &d, i & 1u ? OMX_CLAP_CHAIN_END : 0u, &ids[2]) == OMX_CLAP_CHAIN_OK;
        usleep(20);
    }
    gap_counted(&g);
    by_pair = atomic_load(&g.short_walk);
    blocks_pair = atomic_load(&g.blocks);
    // and the same 2000 moves by one order each
    for (i = 0; i < 2000; i++)
    {
        if (i & 1u)
            order[0] = ids[0], order[1] = ids[1], order[2] = ids[2];
        else
            order[0] = ids[2], order[1] = ids[0], order[2] = ids[1];
        moves += omx_clap_chain_order(g.chain, order, 3) == OMX_CLAP_CHAIN_OK;
        usleep(20);
    }
    atomic_store(&g.stop, 1);
    pthread_join(thread, NULL);
    by_order = atomic_load(&g.short_walk) - by_pair;
    blocks_order = atomic_load(&g.blocks) - blocks_pair;
    CHECK(moves == 4000, "4000 moves while the cycles ran (%u)", moves);
    // the measure's own check: it sees the gap a removal and an add leave, or a zero below proves nothing
    CHECK(by_pair > 0, "a move by a removal and an add: %u of %u cycles ran without the member", by_pair, blocks_pair);
    CHECK(by_order == 0 && blocks_order > 0, "a move by one order: %u of %u cycles ran without the member", by_order, blocks_order);
    omx_clap_chain_destroy(g.chain);
    set_free(&a);
}

/* a stage of one channel in and out, the test's low-pass: what a mono plugin is to a stereo chain */
static void mono_process(void *ctx, const float *const *in, float *const *out, uint32_t n)
{
    struct stage *s = ctx;
    uint32_t i;

    s->calls++;
    for (i = 0; i < n; i++)
    {
        s->z[0] += s->value * (in[0][i] - s->z[0]);
        out[0][i] = s->z[0];
    }
}

/* a mono member (1 in, 1 out) inside a stereo chain: both channels folded into its one input, (L+R)/2, and its one
 * output given to both channels. The chain equals the members so routed, bit for bit, over blocks of every size;
 * bypassed, the member passes the fold to both.
 * PRE: none. POST: every check is printed and a failed one counted */
static void t_mono_member(void)
{
    struct omx_clap_chain_config config;
    struct omx_clap_chain *chain = NULL;
    struct omx_clap_chain_member d;
    struct stage gain = { .kind = K_GAIN, .value = 0.5f }, mono = { .kind = K_LOWPASS, .value = 0.25f },
                 delay = { .kind = K_DELAY, .value = 10 };
    struct stage r_gain = gain, r_mono = mono, r_delay = delay;
    struct io io;
    float *g[CH], *m_in, *m_out, *dup[CH], *want[CH];
    uint32_t b, c, i, id, mono_id = 0, equal;
    int bypassed;

    io_new(&io);
    for (c = 0; c < CH; c++)
    {
        g[c] = block_new();
        dup[c] = block_new();
        want[c] = block_new();
    }
    m_in = block_new();
    m_out = block_new();
    for (bypassed = 0; bypassed < 2; bypassed++)
    {
        memset(&gain.z, 0, sizeof(gain.z)), memset(&mono.z, 0, sizeof(mono.z)), memset(&delay.ring, 0, sizeof(delay.ring));
        gain.pos = mono.pos = delay.pos = 0;
        r_gain = gain, r_mono = mono, r_delay = delay;
        omx_clap_chain_config_init(&config);
        config.channels = CH;
        CHECK(omx_clap_chain_create(&config, &chain) == OMX_CLAP_CHAIN_OK, "mono: a stereo chain is created");
        omx_clap_chain_member_init(&d);
        d.process = stage_process, d.ctx = &gain, d.in_channels = d.out_channels = CH;
        CHECK(omx_clap_chain_add(chain, &d, OMX_CLAP_CHAIN_END, &id) == OMX_CLAP_CHAIN_OK, "mono: the stereo gain joins");
        omx_clap_chain_member_init(&d);
        d.process = mono_process, d.ctx = &mono, d.in_channels = d.out_channels = 1;
        d.bypass = (uint32_t)bypassed;
        CHECK(omx_clap_chain_add(chain, &d, OMX_CLAP_CHAIN_END, &mono_id) == OMX_CLAP_CHAIN_OK,
              "mono: a member of 1 channel in and out joins a stereo chain%s", bypassed ? ", bypassed" : "");
        omx_clap_chain_member_init(&d);
        d.process = stage_process, d.ctx = &delay, d.in_channels = d.out_channels = CH, d.latency = 10;
        CHECK(omx_clap_chain_add(chain, &d, OMX_CLAP_CHAIN_END, &id) == OMX_CLAP_CHAIN_OK, "mono: the stereo delay joins");
        for (b = 0, equal = 0; b < SIZES; b++)
        {
            const uint32_t n = g_sizes[b];

            input_block(io.in, n, b);
            omx_clap_chain_process(chain, (const float *const *)io.in, io.a, n);
            // the members routed one by one: the gain, its two channels folded into the mono member, its output to both
            stage_process(&r_gain, (const float *const *)io.in, g, n);
            for (i = 0; i < n; i++)
                m_in[i] = 0.5f * (g[0][i] + g[1][i]);
            if (bypassed)
                memcpy(m_out, m_in, n * sizeof(float));
            else
                mono_process(&r_mono, (const float *const *)&m_in, &m_out, n);
            for (c = 0; c < CH; c++)
                memcpy(dup[c], m_out, n * sizeof(float));
            stage_process(&r_delay, (const float *const *)dup, want, n);
            equal += same(io.a, want, n);
        }
        CHECK(equal == SIZES, "mono: the chain equals the members routed one by one, bit for bit: %u of %u blocks of 1 to %u frames%s",
              equal, (uint32_t)SIZES, FRAMES, bypassed ? ", the mono member bypassed" : "");
        omx_clap_chain_destroy(chain);
        chain = NULL;
    }
    // a member of 1 channel in and 2 out, or 2 in and 1 out, joins: a width change is never refused (t_mixed_widths)
    omx_clap_chain_config_init(&config);
    config.channels = CH;
    CHECK(omx_clap_chain_create(&config, &chain) == OMX_CLAP_CHAIN_OK, "mono: a stereo chain is created again");
    omx_clap_chain_member_init(&d);
    d.process = mono_process, d.ctx = &mono, d.in_channels = 1, d.out_channels = 2;
    CHECK(omx_clap_chain_add(chain, &d, OMX_CLAP_CHAIN_END, &id) == OMX_CLAP_CHAIN_OK, "mono: a member of 1 in, 2 out joins");
    d.in_channels = 2, d.out_channels = 1;
    CHECK(omx_clap_chain_add(chain, &d, OMX_CLAP_CHAIN_END, &id) == OMX_CLAP_CHAIN_OK, "mono: a member of 2 in, 1 out joins");
    omx_clap_chain_destroy(chain);
    for (c = 0; c < CH; c++)
    {
        free(g[c]);
        free(dup[c]);
        free(want[c]);
    }
    free(m_in);
    free(m_out);
    io_free(&io);
}

/* a stage of `in` channels in and `out` out, each output `gain` times its input: the same channel when the widths are
 * equal, the one input to every output (1 in), the sum of every input (1 out) */
struct wstage
{
    uint32_t in, out;
    float gain;
};

static void wstage_process(void *ctx, const float *const *in, float *const *out, uint32_t n)
{
    const struct wstage *w = ctx;
    uint32_t c, k, i;

    for (c = 0; c < w->out; c++)
        for (i = 0; i < n; i++)
        {
            float x = 0.0f;

            if (w->in == w->out)
                x = in[c][i];
            else if (w->in == 1u)
                x = in[0][i];
            else
                for (k = 0; k < w->in; k++)
                    x += in[k][i];
            out[c][i] = w->gain * x;
        }
}

static int wstage_add(struct omx_clap_chain *chain, struct wstage *w, uint32_t bypass)
{
    struct omx_clap_chain_member d;

    omx_clap_chain_member_init(&d);
    d.process = wstage_process, d.ctx = w, d.in_channels = w->in, d.out_channels = w->out, d.bypass = bypass;
    return omx_clap_chain_add(chain, &d, OMX_CLAP_CHAIN_END, NULL);
}

static int instance_add(struct omx_clap_chain *chain, struct omx_clap_instance *in)
{
    struct omx_clap_chain_member d;

    omx_clap_chain_member_init(&d);
    d.instance = in;
    return omx_clap_chain_add(chain, &d, OMX_CLAP_CHAIN_END, NULL);
}

static struct omx_clap_instance *instance_of(const char *id)
{
    struct omx_clap_instance *in = NULL;
    char why[OMX_CLAP_WHY_MAX] = "";

    if (omx_clap_host_open(g_fake, id, &in, why) != 0 || !in || omx_clap_host_activate(in, SAMPLE_RATE, FRAMES, why) != 0)
    {
        printf("FAIL %s cannot be opened and activated: %s\n", id, why);
        exit(1);
    }
    omx_clap_host_publish(in, pthread_self());
    return in;
}

/* the largest |got - want * ref| over n frames */
static float off_by(const float *got, const float *ref, float want, uint32_t n)
{
    float worst = 0.0f;
    uint32_t i;

    for (i = 0; i < n; i++)
    {
        const float d = fabsf(got[i] - want * ref[i]);

        if (d > worst)
            worst = d;
    }
    return worst;
}

/* a chain joins members of different widths and never refuses a width change between neighbours (the guitar board of
 * #232: a mono tuner at the head of stereo effects): a mono output feeds both channels of a stereo input,
 * a stereo output is folded into a mono input, (L+R)/2, and a chain of a stereo width hands its caller every channel.
 * Each level is asserted on a steady block of a 1 kHz tone.
 * PRE: none. POST: every check is printed and a failed one counted */
static void t_mixed_widths(void)
{
    struct omx_clap_chain_config config;
    struct omx_clap_chain *chain = NULL;
    struct omx_clap_instance *to_mono, *to_stereo;
    struct wstage mono = { 1, 1, 0.5f }, stereo = { 2, 2, 1.0f }, unity = { 1, 1, 1.0f };
    float *tone, *in[CH], *out[CH];
    const uint32_t n = 256;
    uint32_t c, b;
    float l, r;

    tone = block_new();
    fill_tone(tone, n, 0, 1.0f);
    for (c = 0; c < CH; c++)
    {
        in[c] = block_new();
        out[c] = block_new();
    }
    // the chain's stereo input, L at 0.5 and R at 0.25 of the tone
    for (b = 0; b < n; b++)
        in[0][b] = 0.5f * tone[b], in[1][b] = 0.25f * tone[b];

    // mono -> stereo: the mono member (x 0.5) reads (L+R)/2, 0.375, and its output reaches both channels of the stereo one
    omx_clap_chain_config_init(&config);
    config.channels = CH;
    CHECK(omx_clap_chain_create(&config, &chain) == OMX_CLAP_CHAIN_OK, "widths: a chain is created");
    CHECK(wstage_add(chain, &mono, 0) == OMX_CLAP_CHAIN_OK, "widths: a mono member (1 in, 1 out) heads the chain");
    CHECK(wstage_add(chain, &stereo, 0) == OMX_CLAP_CHAIN_OK, "widths: a stereo member (2 in, 2 out) follows it");
    omx_clap_chain_process(chain, (const float *const *)in, out, n);
    l = off_by(out[0], tone, 0.1875f, n), r = off_by(out[1], tone, 0.1875f, n);
    CHECK(l == 0.0f && r == 0.0f, "widths: mono -> stereo reaches both outputs at 0.1875 of the tone, (0.5 + 0.25) / 2 x 0.5: off by %g left, %g right", l, r);
    omx_clap_chain_destroy(chain);

    // stereo -> mono: the stereo member's L and R folded into the mono one (x 1), its output to both channels
    CHECK(omx_clap_chain_create(&config, &chain) == OMX_CLAP_CHAIN_OK, "widths: a chain is created");
    CHECK(wstage_add(chain, &stereo, 0) == OMX_CLAP_CHAIN_OK, "widths: a stereo member heads the chain");
    CHECK(wstage_add(chain, &unity, 0) == OMX_CLAP_CHAIN_OK, "widths: a mono member follows it");
    omx_clap_chain_process(chain, (const float *const *)in, out, n);
    l = off_by(out[0], tone, 0.375f, n), r = off_by(out[1], tone, 0.375f, n);
    CHECK(l == 0.0f && r == 0.0f, "widths: stereo -> mono is the fold, (0.5 + 0.25) / 2 = 0.375 of the tone: off by %g left, %g right", l, r);
    omx_clap_chain_destroy(chain);

    // plugins that change width themselves: stereo-mono (out = L + R) then mono-stereo (out = in, -in), as the board's
    // mono tuner feeds the stereo effects; the instances run their own fades first, so the level is read after them
    to_mono = instance_of(FAKE_STEREO_MONO);
    to_stereo = instance_of(FAKE_MONO_STEREO);
    CHECK(omx_clap_chain_create(&config, &chain) == OMX_CLAP_CHAIN_OK, "widths: a chain is created");
    CHECK(instance_add(chain, to_mono) == OMX_CLAP_CHAIN_OK, "widths: an instance of 2 in, 1 out heads the chain");
    CHECK(instance_add(chain, to_stereo) == OMX_CLAP_CHAIN_OK, "widths: an instance of 1 in, 2 out follows it");
    for (b = 0; b < 8; b++)
        omx_clap_chain_process(chain, (const float *const *)in, out, n);
    l = off_by(out[0], tone, 0.75f, n), r = off_by(out[1], tone, -0.75f, n);
    CHECK(l < 1e-6f && r < 1e-6f, "widths: stereo-mono then mono-stereo: left +0.75, right -0.75 of the tone: off by %g, %g", l, r);
    omx_clap_chain_destroy(chain);

    // and the other way: mono-stereo heads (it reads the fold of the chain's input), the stereo stage after it
    CHECK(omx_clap_chain_create(&config, &chain) == OMX_CLAP_CHAIN_OK, "widths: a chain is created");
    CHECK(instance_add(chain, to_stereo) == OMX_CLAP_CHAIN_OK, "widths: an instance of 1 in, 2 out heads the chain");
    CHECK(wstage_add(chain, &stereo, 0) == OMX_CLAP_CHAIN_OK, "widths: a stereo member follows it");
    for (b = 0; b < 8; b++)
        omx_clap_chain_process(chain, (const float *const *)in, out, n);
    l = off_by(out[0], tone, 0.375f, n), r = off_by(out[1], tone, -0.375f, n);
    CHECK(l < 1e-6f && r < 1e-6f, "widths: mono-stereo then stereo: left +0.375, right -0.375 of the tone: off by %g, %g", l, r);
    omx_clap_chain_destroy(chain);
    omx_clap_host_close(to_mono);
    omx_clap_host_close(to_stereo);

    // the board itself, between ports of the widths its ends have (omx_clap_chain_process_ports): one input, the mono
    // tuner's (x 1), two outputs, the stereo effect's; the tone at 1.0 arrives on both at 1.0
    CHECK(omx_clap_chain_create(&config, &chain) == OMX_CLAP_CHAIN_OK, "widths: a chain is created");
    CHECK(wstage_add(chain, &unity, 0) == OMX_CLAP_CHAIN_OK, "widths: a mono member heads the chain");
    CHECK(wstage_add(chain, &stereo, 0) == OMX_CLAP_CHAIN_OK, "widths: a stereo member ends it");
    memset(out[1], 0, n * sizeof(float));
    CHECK(omx_clap_chain_process_ports(chain, (const float *const *)&tone, 1, out, 2, n) == OMX_CLAP_CHAIN_OK,
          "widths: a cycle of one input and two outputs runs");
    l = off_by(out[0], tone, 1.0f, n), r = off_by(out[1], tone, 1.0f, n);
    CHECK(l == 0.0f && r == 0.0f, "widths: mono in, stereo out: the tone at 1.0 on both outputs: off by %g left, %g right", l, r);
    CHECK(omx_clap_chain_process_ports(chain, (const float *const *)&tone, 1, out, CH + 1u, n) == OMX_CLAP_CHAIN_ERR_ARG
              && omx_clap_chain_process_ports(chain, (const float *const *)&tone, 1, out, 0, n) == OMX_CLAP_CHAIN_ERR_ARG,
          "widths: a cycle of no output channel, or more outputs than the chain's width, is refused");
    omx_clap_chain_destroy(chain);

    // the reverse: two inputs into a stereo head, one output from the mono member at the end, (L+R)/2
    CHECK(omx_clap_chain_create(&config, &chain) == OMX_CLAP_CHAIN_OK, "widths: a chain is created");
    CHECK(wstage_add(chain, &stereo, 0) == OMX_CLAP_CHAIN_OK, "widths: a stereo member heads the chain");
    CHECK(wstage_add(chain, &unity, 0) == OMX_CLAP_CHAIN_OK, "widths: a mono member ends it");
    CHECK(omx_clap_chain_process_ports(chain, (const float *const *)in, 2, out, 1, n) == OMX_CLAP_CHAIN_OK,
          "widths: a cycle of two inputs and one output runs");
    l = off_by(out[0], tone, 0.375f, n);
    CHECK(l == 0.0f, "widths: stereo in, mono out: (L+R)/2, 0.375 of the tone: off by %g", l);
    omx_clap_chain_destroy(chain);

    // a bypassed member that changes width keeps its ports, as it would routed alone: 1 -> 2 gives its input to both
    // channels, 2 -> 1 folds them; a bypassed member never takes the width change away from its neighbours
    {
        struct wstage widen = { 1, 2, 4.0f }, narrow = { 2, 1, 4.0f };

        CHECK(omx_clap_chain_create(&config, &chain) == OMX_CLAP_CHAIN_OK, "widths: a chain is created");
        CHECK(wstage_add(chain, &unity, 0) == OMX_CLAP_CHAIN_OK && wstage_add(chain, &widen, 1) == OMX_CLAP_CHAIN_OK
                  && wstage_add(chain, &stereo, 0) == OMX_CLAP_CHAIN_OK,
              "widths: mono, a bypassed 1 -> 2 (x 4), stereo");
        omx_clap_chain_process_ports(chain, (const float *const *)&tone, 1, out, 2, n);
        l = off_by(out[0], tone, 1.0f, n), r = off_by(out[1], tone, 1.0f, n);
        CHECK(l == 0.0f && r == 0.0f, "widths: the bypassed 1 -> 2 gives the tone to both at 1.0, its gain not run: off by %g, %g", l, r);
        omx_clap_chain_destroy(chain);
        CHECK(omx_clap_chain_create(&config, &chain) == OMX_CLAP_CHAIN_OK, "widths: a chain is created");
        CHECK(wstage_add(chain, &stereo, 0) == OMX_CLAP_CHAIN_OK && wstage_add(chain, &narrow, 1) == OMX_CLAP_CHAIN_OK
                  && wstage_add(chain, &unity, 0) == OMX_CLAP_CHAIN_OK,
              "widths: stereo, a bypassed 2 -> 1 (x 4), mono");
        omx_clap_chain_process_ports(chain, (const float *const *)in, 2, out, 1, n);
        l = off_by(out[0], tone, 0.375f, n);
        CHECK(l == 0.0f, "widths: the bypassed 2 -> 1 folds its two inputs, 0.375 of the tone, its gain not run: off by %g", l);
        omx_clap_chain_destroy(chain);
    }

    for (c = 0; c < CH; c++)
    {
        free(in[c]);
        free(out[c]);
    }
    free(tone);
}

/* a source of the test's own: no input, `out` channels, each `gain` x the tone; what it was handed as input recorded */
struct source
{
    uint32_t out;
    float gain;
    const float *tone;
    uint32_t calls;
    float right;                            // the second channel's gain, 0 for `gain` as on the first
};

static void source_process(void *ctx, const float *const *in, float *const *out, uint32_t n)
{
    struct source *s = ctx;
    uint32_t c, i;

    (void)in;
    s->calls++;
    for (c = 0; c < s->out; c++)
        for (i = 0; i < n; i++)
            out[c][i] = (c == 1 && s->right != 0.0f ? s->right : s->gain) * s->tone[i];
}

static int source_add(struct omx_clap_chain *chain, struct source *s, uint32_t bypass, uint32_t position)
{
    struct omx_clap_chain_member d;

    omx_clap_chain_member_init(&d);
    d.process = source_process, d.ctx = s, d.in_channels = 0, d.out_channels = s->out, d.bypass = bypass;
    return omx_clap_chain_add(chain, &d, position, NULL);
}

/* the largest |x| over n frames */
static float peak_of(const float *x, uint32_t n)
{
    float worst = 0.0f;
    uint32_t i;

    for (i = 0; i < n; i++)
        if (fabsf(x[i]) > worst)
            worst = fabsf(x[i]);
    return worst;
}

/* the largest |got - want * ref - dc| over n frames */
static float off_by_dc(const float *got, const float *ref, float want, float dc, uint32_t n)
{
    float worst = 0.0f;
    uint32_t i;

    for (i = 0; i < n; i++)
    {
        const float d = fabsf(got[i] - want * ref[i] - dc);

        if (d > worst)
            worst = d;
    }
    return worst;
}

/* an instrument heads a chain (#300, the Zynthian chain: a synth, then its effects): a member of no main input is a
 * source, its output summed with what reaches it as JACK sums two links into one port, and the members after it are
 * matched to its width as every width change is. At a chain's head nothing reaches it: the head's client has no input
 * port, so the cycle is handed none (n_in 0, no buffers). A source after another is a layer, both heard (Sfizz and
 * Pianoteq in one chain). Bypassed, a source passes what reaches it, silence at the head. Each level is asserted on a
 * steady block of a 1 kHz tone, and on a constant 0.125 for a chain input.
 * PRE: none. POST: every check is printed and a failed one counted */
static void t_source_head(void)
{
    struct omx_clap_chain_config config;
    struct omx_clap_chain *chain = NULL;
    struct wstage stereo = { 2, 2, 0.5f }, unity = { 1, 1, 1.0f };
    struct source mono_src = { 1, 0.5f, NULL, 0, 0.0f }, stereo_src = { 2, 0.25f, NULL, 0, 0.0f };
    struct omx_clap_chain_member_info info;
    float *tone, *in[CH], *out[CH];
    const uint32_t n = 256;
    uint32_t c, b;
    float l, r;

    tone = block_new();
    fill_tone(tone, n, 0, 1.0f);
    mono_src.tone = stereo_src.tone = tone;
    for (c = 0; c < CH; c++)
    {
        in[c] = block_new();
        out[c] = block_new();
        for (b = 0; b < n; b++)
            in[c][b] = 0.125f;
    }
    omx_clap_chain_config_init(&config);
    config.channels = CH;

    // a mono source (0 in, 1 out, 0.5 of the tone) heads, a stereo member (x 0.5) follows: 0.25 on both outputs
    CHECK(omx_clap_chain_create(&config, &chain) == OMX_CLAP_CHAIN_OK, "source: a chain is created");
    CHECK(source_add(chain, &mono_src, 0, OMX_CLAP_CHAIN_END) == OMX_CLAP_CHAIN_OK,
          "source: a member of no channel in (an instrument) heads the chain");
    omx_clap_chain_member_info_init(&info);
    CHECK(omx_clap_chain_member_info(chain, 0, &info) == OMX_CLAP_CHAIN_OK && info.in_channels == 0 && info.out_channels == 1,
          "source: the head reads back 0 in, 1 out (%u, %u)", info.in_channels, info.out_channels);
    CHECK(wstage_add(chain, &stereo, 0) == OMX_CLAP_CHAIN_OK, "source: a stereo member follows the source");
    CHECK(omx_clap_chain_process_ports(chain, NULL, 0, out, 2, n) == OMX_CLAP_CHAIN_OK,
          "source: a cycle of no input port runs (the head's client registers none)");
    l = off_by(out[0], tone, 0.25f, n), r = off_by(out[1], tone, 0.25f, n);
    CHECK(l == 0.0f && r == 0.0f && mono_src.calls == 1,
          "source: the source's output feeds the stereo member, 0.5 x 0.5 = 0.25 of the tone on both: off by %g left, %g right",
          l, r);
    // a caller that hands an input anyway: a chain headed by a source has none, as the head's client has no input port,
    // so it is not heard
    CHECK(omx_clap_chain_process(chain, (const float *const *)in, out, n) == OMX_CLAP_CHAIN_OK, "source: a cycle with an input runs");
    l = off_by(out[0], tone, 0.25f, n), r = off_by(out[1], tone, 0.25f, n);
    CHECK(l == 0.0f && r == 0.0f, "source: the chain's input is not heard ahead of a source head, 0.25 of the tone: off by %g, %g", l, r);
    // a source after an effect, over one buffer list for the caller's input and output: the effect's output (0.125 x
    // 0.5) and the mono source's (0.5 of the tone, to both channels) summed, 0.5 of the tone + 0.0625 on each
    {
        struct omx_clap_chain *mid = NULL;
        float *io[CH];

        for (c = 0; c < CH; c++)
        {
            io[c] = block_new();
            for (b = 0; b < n; b++)
                io[c][b] = 0.125f;
        }
        CHECK(omx_clap_chain_create(&config, &mid) == OMX_CLAP_CHAIN_OK && wstage_add(mid, &stereo, 0) == OMX_CLAP_CHAIN_OK
                  && source_add(mid, &mono_src, 0, OMX_CLAP_CHAIN_END) == OMX_CLAP_CHAIN_OK,
              "source: a stereo effect (x 0.5), then a mono source");
        omx_clap_chain_process(mid, (const float *const *)io, io, n);
        l = off_by_dc(io[0], tone, 0.5f, 0.0625f, n), r = off_by_dc(io[1], tone, 0.5f, 0.0625f, n);
        CHECK(l < 1e-7f && r < 1e-7f,
              "source: a source after an effect is summed with it, 0.5 of the tone + 0.0625 on both, over one buffer list, to a float's rounding: off by %g, %g", l, r);
        omx_clap_chain_destroy(mid);
        for (c = 0; c < CH; c++)
            free(io[c]);
    }

    // bypassed, the source passes what reaches it: at the head, nothing, so silence
    CHECK(omx_clap_chain_bypass(chain, 1, 1) == OMX_CLAP_CHAIN_OK, "source: the source is bypassed");
    for (c = 0; c < CH; c++)
        for (b = 0; b < n; b++)
            out[c][b] = 1.0f;
    omx_clap_chain_process_ports(chain, NULL, 0, out, 2, n);
    l = peak_of(out[0], n), r = peak_of(out[1], n);
    CHECK(l == 0.0f && r == 0.0f && mono_src.calls == 3,
          "source: a bypassed source at the head of a chain of no input gives silence and is not called: peak %g, %g", l, r);
    omx_clap_chain_process(chain, (const float *const *)in, out, n);
    l = peak_of(out[0], n), r = peak_of(out[1], n);
    CHECK(l == 0.0f && r == 0.0f, "source: and with an input handed, still silence: peak %g, %g", l, r);
    omx_clap_chain_destroy(chain);

    // two instruments in one chain, a layer (Sfizz and Pianoteq): the mono source (0.5), the stereo source (0.25) after
    // it, the stereo member (x 0.5): (0.5 + 0.25) x 0.5 = 0.375; each instrument's share heard alone by bypassing the
    // other, 0.25 and 0.125
    mono_src.calls = 0;
    CHECK(omx_clap_chain_create(&config, &chain) == OMX_CLAP_CHAIN_OK, "source: a chain is created");
    CHECK(source_add(chain, &mono_src, 0, OMX_CLAP_CHAIN_END) == OMX_CLAP_CHAIN_OK
              && source_add(chain, &stereo_src, 0, OMX_CLAP_CHAIN_END) == OMX_CLAP_CHAIN_OK
              && wstage_add(chain, &stereo, 0) == OMX_CLAP_CHAIN_OK,
          "source: two sources and a stereo member");
    omx_clap_chain_process_ports(chain, NULL, 0, out, 2, n);
    l = off_by(out[0], tone, 0.375f, n), r = off_by(out[1], tone, 0.375f, n);
    CHECK(l == 0.0f && r == 0.0f, "source: two instruments layered, (0.5 + 0.25) x 0.5 = 0.375 of the tone: off by %g, %g", l, r);
    omx_clap_chain_bypass(chain, 2, 1);
    omx_clap_chain_process_ports(chain, NULL, 0, out, 2, n);
    l = off_by(out[0], tone, 0.25f, n), r = off_by(out[1], tone, 0.25f, n);
    CHECK(l == 0.0f && r == 0.0f, "source: the second bypassed, the first alone, 0.25: off by %g, %g", l, r);
    omx_clap_chain_bypass(chain, 2, 0);
    omx_clap_chain_bypass(chain, 1, 1);
    omx_clap_chain_process_ports(chain, NULL, 0, out, 2, n);
    l = off_by(out[0], tone, 0.125f, n), r = off_by(out[1], tone, 0.125f, n);
    CHECK(l == 0.0f && r == 0.0f, "source: the first bypassed, the second alone, 0.125: off by %g, %g", l, r);
    omx_clap_chain_destroy(chain);

    // a mono source (0.5) after a stereo one (0.25 left, 0.125 right), a layer: the walk stays stereo, 0.75 and 0.625,
    // never folded into mono (0.6875 on both); then x 0.5, 0.375 and 0.3125
    CHECK(omx_clap_chain_create(&config, &chain) == OMX_CLAP_CHAIN_OK, "source: a chain is created");
    CHECK(source_add(chain, &stereo_src, 0, OMX_CLAP_CHAIN_END) == OMX_CLAP_CHAIN_OK
              && source_add(chain, &mono_src, 0, OMX_CLAP_CHAIN_END) == OMX_CLAP_CHAIN_OK
              && wstage_add(chain, &stereo, 0) == OMX_CLAP_CHAIN_OK,
          "source: a stereo source, a mono source, a stereo member");
    stereo_src.right = 0.125f;
    omx_clap_chain_process_ports(chain, NULL, 0, out, 2, n);
    stereo_src.right = 0.0f;
    l = off_by(out[0], tone, 0.375f, n), r = off_by(out[1], tone, 0.3125f, n);
    CHECK(l == 0.0f && r == 0.0f, "source: a mono layer after a stereo one keeps the walk stereo, (0.25 + 0.5) x 0.5 = 0.375 left, 0.3125 right: off by %g, %g", l, r);
    omx_clap_chain_destroy(chain);

    // a stereo source (0.25 of the tone) into a mono member (x 1): folded, its own level on the one output
    CHECK(omx_clap_chain_create(&config, &chain) == OMX_CLAP_CHAIN_OK, "source: a chain is created");
    CHECK(source_add(chain, &stereo_src, 0, OMX_CLAP_CHAIN_END) == OMX_CLAP_CHAIN_OK && wstage_add(chain, &unity, 0) == OMX_CLAP_CHAIN_OK,
          "source: a stereo source, a mono member after it");
    CHECK(omx_clap_chain_process_ports(chain, NULL, 0, out, 1, n) == OMX_CLAP_CHAIN_OK, "source: no input, one output");
    l = off_by(out[0], tone, 0.25f, n);
    CHECK(l == 0.0f, "source: a stereo source into a mono member keeps its level, 0.25 of the tone: off by %g", l);
    omx_clap_chain_destroy(chain);

    // an empty chain of no input port gives silence; an input channel with no buffers is refused
    CHECK(omx_clap_chain_create(&config, &chain) == OMX_CLAP_CHAIN_OK, "source: a chain is created");
    for (c = 0; c < CH; c++)
        for (b = 0; b < n; b++)
            out[c][b] = 1.0f;
    CHECK(omx_clap_chain_process_ports(chain, NULL, 0, out, 2, n) == OMX_CLAP_CHAIN_OK
              && peak_of(out[0], n) == 0.0f && peak_of(out[1], n) == 0.0f,
          "source: an empty chain of no input port writes silence");
    CHECK(omx_clap_chain_process_ports(chain, NULL, 1, out, 2, n) == OMX_CLAP_CHAIN_ERR_ARG,
          "source: an input channel with no buffers is refused");
    omx_clap_chain_destroy(chain);

    for (c = 0; c < CH; c++)
    {
        free(in[c]);
        free(out[c]);
    }
    free(tone);
}

/* the fold law: the channels of ONE signal meet in a mono input as their mean, and two signals that meet there are added
 * as they are. A tone alike on every channel reaches the mono member at its own level (0 dB); on one channel of two it
 * reaches it at a half (-6.02 dB); of four channels each carries a quarter; opposite channels cancel; two mono sources
 * of 0.5 are 1.0. Each level is printed in dB beside its check.
 * PRE: none. POST: every check is printed and a failed one counted */
static void t_fold(void)
{
    static const struct
    {
        const char *name;
        uint32_t channels;
        float in[4], want;
    } fold[] = {
        { "a tone alike on both channels of two keeps its level", 2, { 1.0f, 1.0f }, 1.0f },
        { "a tone on the left channel alone is a half", 2, { 1.0f, 0.0f }, 0.5f },
        { "a tone on the right channel alone is a half", 2, { 0.0f, 1.0f }, 0.5f },
        { "opposite channels cancel", 2, { 1.0f, -1.0f }, 0.0f },
        { "a tone alike on four channels keeps its level", 4, { 1.0f, 1.0f, 1.0f, 1.0f }, 1.0f },
        { "a tone on the last channel of four is a quarter", 4, { 0.0f, 0.0f, 0.0f, 1.0f }, 0.25f },
    };
    struct omx_clap_chain_config config;
    struct omx_clap_chain *chain = NULL;
    struct wstage unity = { 1, 1, 1.0f };
    struct source a = { 1, 0.5f, NULL, 0, 0.0f }, b = { 1, 0.5f, NULL, 0, 0.0f };
    float *tone, *in[4], *out;
    const uint32_t n = 256;
    uint32_t c, i, k;
    float off;

    tone = block_new();
    out = block_new();
    for (c = 0; c < 4; c++)
        in[c] = block_new();
    fill_tone(tone, n, 0, 1.0f);
    omx_clap_chain_config_init(&config);
    for (k = 0; k < sizeof(fold) / sizeof(fold[0]); k++)
    {
        config.channels = fold[k].channels;
        CHECK(omx_clap_chain_create(&config, &chain) == OMX_CLAP_CHAIN_OK && wstage_add(chain, &unity, 0) == OMX_CLAP_CHAIN_OK,
              "fold: a chain of %u channels with a mono member (x 1)", fold[k].channels);
        for (c = 0; c < fold[k].channels; c++)
            for (i = 0; i < n; i++)
                in[c][i] = fold[k].in[c] * tone[i];
        omx_clap_chain_process_ports(chain, (const float *const *)in, fold[k].channels, &out, 1, n);
        off = off_by(out, tone, fold[k].want, n);
        CHECK(off == 0.0f, "fold: %s: %.2f dB, wanted %.2f dB, off by %g", fold[k].name,
              20.0 * log10((double)(peak_of(out, n) / peak_of(tone, n))), 20.0 * log10((double)fold[k].want), off);
        omx_clap_chain_destroy(chain);
    }

    // two signals at one input: two mono sources of 0.5 of the tone, then the mono member; nothing is lowered
    a.tone = b.tone = tone;
    config.channels = CH;
    CHECK(omx_clap_chain_create(&config, &chain) == OMX_CLAP_CHAIN_OK && source_add(chain, &a, 0, OMX_CLAP_CHAIN_END) == OMX_CLAP_CHAIN_OK
              && source_add(chain, &b, 0, OMX_CLAP_CHAIN_END) == OMX_CLAP_CHAIN_OK && wstage_add(chain, &unity, 0) == OMX_CLAP_CHAIN_OK,
          "fold: two mono sources and a mono member");
    omx_clap_chain_process_ports(chain, NULL, 0, &out, 1, n);
    off = off_by(out, tone, 1.0f, n);
    CHECK(off == 0.0f, "fold: two mono sources that meet are a plain sum, 0.5 + 0.5 = 1.0 of the tone: off by %g", off);
    omx_clap_chain_destroy(chain);
    for (c = 0; c < 4; c++)
        free(in[c]);
    free(out);
    free(tone);
}

/* the buffers each wrapped plugin's process() was handed, its last call: the plugin is the stage's copy of it whose
 * process records them and calls the plugin's own */
#define WRAP_MAX 4u

struct wrap
{
    clap_plugin_t plugin;           // the copy the stage calls; first, so the pointer the stage hands back finds this
    const clap_plugin_t *own;
    const float *in[CH], *out[CH];
    uint32_t calls;
    uint32_t scribble;              // 1: after the plugin's own process(), its main input is written over, as a plugin
                                    // that processes in place without declaring an in_place_pair does
    uint32_t fail_call;             // the call (1 the first) that answers CLAP_PROCESS_ERROR; 0 none
};

static struct wrap g_wrap[WRAP_MAX];

static clap_process_status wrap_process(const clap_plugin_t *plugin, const clap_process_t *process)
{
    struct wrap *w = (struct wrap *)(uintptr_t)plugin;
    uint32_t c;

    w->calls++;
    for (c = 0; c < CH; c++)
    {
        w->in[c] = process->audio_inputs_count ? process->audio_inputs[0].data32[c] : NULL;
        w->out[c] = process->audio_outputs[0].data32[c];
    }
    clap_process_status said = w->own->process(w->own, process);
    if (w->scribble && process->audio_inputs_count)
        for (c = 0; c < CH; c++)
            for (uint32_t i = 0; i < process->frames_count; i++)
                process->audio_inputs[0].data32[c][i] = 12345.0f;
    return w->calls == w->fail_call ? CLAP_PROCESS_ERROR : said;
}

static void wrap(struct omx_clap_instance *in, uint32_t k)
{
    memset(&g_wrap[k], 0, sizeof(g_wrap[k]));
    g_wrap[k].own = in->stage.plugin;
    g_wrap[k].plugin = *in->stage.plugin;
    g_wrap[k].plugin.process = wrap_process;
    in->stage.plugin = &g_wrap[k].plugin;
}

static void unwrap(struct omx_clap_instance *in, uint32_t k)
{
    in->stage.plugin = g_wrap[k].own;
}

/* a member reads the buffer the member before it wrote and writes its own: no copy between them, and the plugin never
 * handed its input as its output (none of the fakes declares an in_place_pair) */
static void t_no_copy(void)
{
    static const struct spec three[] = { { K_PASS, 0 }, { K_COMP, 0 }, { K_PASS, 0 } };
    struct set a, b;
    struct io io;
    struct omx_clap_chain *chain;
    uint32_t k, c, chained = 1, distinct = 1, ends, equal = 0;

    set_new(&a, three, 3, 0);
    set_new(&b, three, 3, 0);
    io_new(&io);
    chain = chain_of(&a, 0, NULL, NULL);
    for (k = 0; k < 3; k++)
        wrap(a.m[k].instance, k);
    // the first block fades each member in from its dry input; the steady blocks after it are the ones read
    for (k = 0; k < 4; k++)
    {
        input_block(io.in, 128, k);
        omx_clap_chain_process(chain, (const float *const *)io.in, io.a, 128);
        series(&b, (const float *const *)io.in, io.b, 128);
        equal += same(io.a, io.b, 128);
    }
    for (k = 0; k < 3; k++)
        for (c = 0; c < CH; c++)
        {
            distinct &= g_wrap[k].in[c] != g_wrap[k].out[c];
            if (k > 0)
                chained &= g_wrap[k].in[c] == g_wrap[k - 1].out[c];
        }
    ends = g_wrap[0].in[0] == io.in[0] && g_wrap[0].in[1] == io.in[1] && g_wrap[2].out[0] == io.a[0] && g_wrap[2].out[1] == io.a[1];
    CHECK(ends && chained, "no copy between members: the first plugin reads the chain's input, each next one the buffer the one before it wrote, the last writes the chain's output");
    CHECK(distinct, "and no plugin is handed its input as its output");
    CHECK(equal == 4 && g_wrap[0].calls == 4 && g_wrap[1].calls == 4 && g_wrap[2].calls == 4,
          "and the chain still equals the members in series bit for bit (%u of 4 blocks)", equal);
    for (k = 0; k < 3; k++)
        unwrap(a.m[k].instance, k);
    omx_clap_chain_destroy(chain);
    set_free(&a);
    set_free(&b);
    io_free(&io);
}

/* a plugin that writes its own input (in place, without an in_place_pair) as the chain's first member: a block that
 * falls back on the dry input (a process error) and a block that fades in from it read the input as it was before the
 * plugin ran, never what the plugin left there, and the chain's input is not written on either; the chain equals the
 * same members in series whose plugin leaves its input alone, bit for bit. The same members in series whose plugin
 * writes its input (each run alone, by the two-leg body) equal them too */
static void t_input_written(void)
{
    static const struct spec two[] = { { K_PASS, 0 }, { K_COMP, 0 } };
    struct set a, b, s;
    struct io io;
    struct omx_clap_chain *chain;
    float *kept[CH], *alone[CH];
    uint32_t k, c, equal = 0, kept_in = 0, equal_alone = 0;

    set_new(&a, two, 2, 0);
    set_new(&b, two, 2, 0);
    set_new(&s, two, 2, 0);
    io_new(&io);
    for (c = 0; c < CH; c++)
    {
        kept[c] = block_new();
        alone[c] = block_new();
    }
    chain = chain_of(&a, 0, NULL, NULL);
    wrap(a.m[0].instance, 0);
    wrap(b.m[0].instance, 1);
    wrap(s.m[0].instance, 2);
    g_wrap[0].scribble = g_wrap[2].scribble = 1;    // the chain's plugin and the one alone write their input
    g_wrap[0].fail_call = g_wrap[1].fail_call = g_wrap[2].fail_call = 1;
    // block 0: the plugin's process error, its input passed; block 1: the fade back in from the dry input; then steady
    for (k = 0; k < 4; k++)
    {
        input_block(io.in, 128, k);
        for (c = 0; c < CH; c++)
            memcpy(kept[c], io.in[c], 128 * sizeof(float));
        omx_clap_chain_process(chain, (const float *const *)io.in, io.a, 128);
        if (k < 2)
            kept_in += same(io.in, kept, 128);
        series(&b, (const float *const *)kept, io.b, 128);
        series(&s, (const float *const *)kept, alone, 128);
        equal += same(io.a, io.b, 128);
        equal_alone += same(alone, io.b, 128);
    }
    CHECK(g_wrap[0].calls == 4 && atomic_load(&a.m[0].instance->stage.process_errors) == 1,
          "a plugin that writes its input ran every block, the first an error (%u calls)", g_wrap[0].calls);
    CHECK(equal == 4, "and its dry fallback and its fade in read the input as it was, not what it wrote there: the chain equals the members in series, whose plugin leaves its input alone, bit for bit (%u of 4 blocks)",
          equal);
    CHECK(kept_in == 2, "and the chain's input is not written on either block (%u of 2)", kept_in);
    CHECK(equal_alone == 4, "and run alone by the two-leg body, the same plugin's fallback and fade in read the input as it was: equal to the plugin that leaves its input alone, bit for bit (%u of 4 blocks)",
          equal_alone);
    unwrap(a.m[0].instance, 0);
    unwrap(b.m[0].instance, 1);
    unwrap(s.m[0].instance, 2);
    omx_clap_chain_destroy(chain);
    set_free(&a);
    set_free(&b);
    set_free(&s);
    for (c = 0; c < CH; c++)
    {
        free(kept[c]);
        free(alone[c]);
    }
    io_free(&io);
}

/* a chained member taken out of processing mid-signal by its control thread fades to dry over one block, as alone: held
 * for one cycle (a parameter flush, a state load, a restart: the control thread holding the audio role) and then
 * stopped (an unpublish, a deactivate), the chain equal to the members in series, each moved the same way, bit for bit */
static void t_held_fades(void)
{
    static const struct spec three[] = { { K_PASS, 0 }, { K_COMP, 0 }, { K_PASS, 0 } };
    struct set a, b;
    struct io io;
    struct omx_clap_chain *chain;
    struct omx_clap_role ra, rb;
    uint32_t k, equal = 0, faded = 1, held = 0, stopped = 0;

    set_new(&a, three, 3, 0);
    set_new(&b, three, 3, 0);
    io_new(&io);
    chain = chain_of(&a, 0, NULL, NULL);
    for (k = 0; k < 10; k++)
    {
        input_block(io.in, 128, k);
        if (k == 3)
        {
            omx_clap_host_take_role(a.m[1].instance, &ra);
            omx_clap_host_take_role(b.m[1].instance, &rb);
        }
        if (k == 7)
        {
            omx_clap_request_stop(&a.m[1].instance->stage);
            omx_clap_request_stop(&b.m[1].instance->stage);
        }
        omx_clap_chain_process(chain, (const float *const *)io.in, io.a, 128);
        series(&b, (const float *const *)io.in, io.b, 128);
        equal += same(io.a, io.b, 128);
        if (k == 3 || k == 7)
        {
            // the block that leaves the plugin starts on its last output, not on the dry input: the compressor's
            // input is the passthrough's output, the chain's input here
            faded &= io.a[0][0] != io.in[0][0] || io.a[1][0] != io.in[1][0];
            held += k == 3 && atomic_load(&a.m[1].instance->stage.state) == OMX_CLAP_HELD;
            stopped += k == 7 && omx_clap_stopped(&a.m[1].instance->stage);
        }
        if (k == 3)
        {
            omx_clap_host_release_role(a.m[1].instance, &ra, ra.state);
            omx_clap_host_release_role(b.m[1].instance, &rb, rb.state);
        }
    }
    CHECK(held == 1 && stopped == 1, "a member held for a cycle, then stopped, mid-signal");
    CHECK(equal == 10 && faded,
          "and it fades to dry over the block that leaves it, as alone: the chain equals the members in series bit for bit (%u of 10 blocks), neither block cut to the dry input",
          equal);
    omx_clap_chain_destroy(chain);
    set_free(&a);
    set_free(&b);
    io_free(&io);
}

int main(int argc, char **argv)
{
    if (argc < 3)
    {
        fprintf(stderr, "usage: %s <fake.clap> <fake_compressor.clap>\n", argv[0]);
        return 2;
    }
    g_fake = argv[1];
    g_comp = argv[2];

    t_identity();
    t_latency();
    t_bypass();
    t_remove(0);
    t_remove(1);
    t_ends();
    t_long_cycle();
    t_abi();
    t_refusals();
    t_concurrent();
    t_order();
    t_move_gap();
    t_mono_member();
    t_mixed_widths();
    t_source_head();
    t_fold();
    t_no_copy();
    t_held_fades();
    t_input_written();
    CHECK(omx_clap_host_binaries_open() == 0, "every binary closed (%u open)", omx_clap_host_binaries_open());
    if (g_failures)
    {
        printf("FAIL chain test: %d failures\n", g_failures);
        return 1;
    }
    printf("chain test ok\n");
    return 0;
}
