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

/* bypass_delay_race_test: a plugin that changes its latency while it runs has the ring of its bypass dry delay replaced
 * and the old one freed on the control thread, under cycles that go on. Two kinds of cycle read the ring without the
 * plugin being called: the one a sleeping plugin skips, and the one of a bypassed plugin, whose stage the change holds
 * for a moment. Each round has cycles of its kind pass, then the ring changed, then cycles of its kind again. Built with
 * -fsanitize=thread (make test-transport-tsan): a cycle that reads the ring while it is changed or after it is freed is a
 * report, and the run halts on it. Nothing here orders the two threads but the host itself: the counts they share are
 * relaxed.
 *
 * usage: bypass_delay_race_test <fake.clap> */

#include <pthread.h>
#include <stdatomic.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <unistd.h>

#include <omx-clap/host.h>

#define BLOCK       64u
#define SAMPLE_RATE 48000.0
#define ROUNDS      40u
#define PASSTHROUGH "org.omx-clap-host.test.passthrough"
#define LATENCY_ID  0u          /* its parameter that is its latency, 64 as it opens */
#define WAIT_US     5000000u    /* a thing waited for that never comes ends the test */

static _Atomic int g_stop;
static _Atomic uint64_t g_cycles;

static void *cycles(void *arg)
{
    struct omx_clap_instance *in = arg;
    float l[BLOCK], r[BLOCK];

    while (!atomic_load_explicit(&g_stop, memory_order_relaxed))
    {
        memset(l, 0, sizeof(l));
        memset(r, 0, sizeof(r));
        omx_clap_host_run(in, l, r, BLOCK);
        atomic_fetch_add_explicit(&g_cycles, 1u, memory_order_relaxed);
    }
    return NULL;
}

/* wait until `*count` has moved on by `more`: 1, or 0 when it never did */
static int moved_on(_Atomic uint64_t *count, unsigned more)
{
    const uint64_t from = atomic_load_explicit(count, memory_order_relaxed);
    unsigned waited;

    for (waited = 0; waited < WAIT_US; waited += 50u)
    {
        if (atomic_load_explicit(count, memory_order_relaxed) - from >= more)
            return 1;
        usleep(50);
    }
    return 0;
}

/* the ring changed ROUNDS times, cycles that move `count` on before and after each: the changes made */
static unsigned changes(struct omx_clap_instance *in, _Atomic uint64_t *count, const char *scene)
{
    const char *failed = NULL;
    unsigned i;

    for (i = 0; i < ROUNDS && !failed; i += !failed)
    {
        const uint32_t frames = i & 1u ? 64u : 96u;

        if (omx_clap_host_param_write(in, LATENCY_ID, frames) != 0)
            failed = "the value was refused";
        omx_clap_host_param_deliver(in);
        if (!moved_on(count, 2u))
            failed = "no cycle of its kind before the change";
        omx_clap_host_tick(in);     // the plugin says its new latency, and the host changes the ring
        if (omx_clap_host_latency(in) != frames || in->bypass_delay.frames != frames)
            failed = "the latency did not follow";
        if (!moved_on(count, 2u))
            failed = "no cycle of its kind after the change";
    }
    if (failed)
        fprintf(stderr, "%s, round %u: %s\n", scene, i, failed);
    return i;
}

int main(int argc, char **argv)
{
    struct omx_clap_host_config config;
    struct omx_clap_instance *in = NULL;
    char why[OMX_CLAP_WHY_MAX] = "";
    pthread_t t;
    unsigned asleep, bypassed;
    int ok;

    if (argc < 2)
    {
        fprintf(stderr, "usage: %s <fake.clap>\n", argv[0]);
        return 2;
    }
    setenv("FAKE_PROCESS_SLEEP", "1", 1);
    omx_clap_host_config_default(&config);
    if (omx_clap_host_configure(&config) != 0 || omx_clap_host_open(argv[1], PASSTHROUGH, &in, why) != 0 || !in ||
        omx_clap_host_activate(in, SAMPLE_RATE, BLOCK, why) != 0)
    {
        fprintf(stderr, "cannot open %s: %s\n", PASSTHROUGH, why);
        return 1;
    }
    if (pthread_create(&t, NULL, cycles, in) != 0)
        return 1;
    omx_clap_host_publish(in, t);

    asleep = changes(in, &in->sleep.skipped, "asleep");
    omx_clap_host_bypass(in, 1);
    bypassed = changes(in, &g_cycles, "bypassed");

    ok = asleep == ROUNDS && bypassed == ROUNDS && omx_clap_host_unpublish(in, 1000u, WAIT_US) == 0;
    atomic_store(&g_stop, 1);
    pthread_join(t, NULL);
    omx_clap_host_deactivate(in);
    omx_clap_host_close(in);
    printf("%s bypass delay race test: the ring changed %u times under a sleeping plugin, %u under a bypassed one, %u each asked\n",
           ok ? "ok" : "FAIL", asleep, bypassed, ROUNDS);
    return !ok;
}
