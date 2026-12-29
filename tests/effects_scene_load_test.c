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

/* What a scene's load and its values cost the thread that answers the commands (plugin-hostd#198), through the host's own
 * effects.c (this file includes it), against the LV2 fixture on the real core; only JACK is replaced. A tick never waits
 * for a cycle to take the queued writes, and still delivers them when none comes; a control is read without waiting for
 * another control's write; an LV2 plugin's preset is loaded with no block passed dry. */

#include "../src/effects.c"
#include "test_instances.h"
#include "test_util.h"

TEST_INSTANCES

#define FIXTURE_URI "urn:openmixer:test:host-fixture"
#define FRAMES      64
#define LOADS       40
#define BLOCKS      200
#define PRESET_A    "urn:openmixer:test:host-fixture-preset:%s"

static int g_dummy_client;
static _Atomic int g_done, g_dry, g_blocks;

static float cycle(effect_t *effect)
{
    static float in[FRAMES], out[FRAMES];
    const float *inputs[2] = { in, in };
    float *outputs[2] = { out, out };
    int i;

    for (i = 0; i < FRAMES; i++)
        in[i] = 0.5f;
    omx_clap_run_io(&effect->clap->stage, inputs, outputs, FRAMES);
    return out[FRAMES - 1];
}

/* the audio thread; no value or preset here has the gain at 0 dB, so a block that comes out as it went in was not played */
static void *audio(void *arg)
{
    const struct timespec step = { 0, 200000 };

    while (!atomic_load(&g_done))
    {
        if (cycle(arg) == 0.5f)
            atomic_fetch_add(&g_dry, 1);
        atomic_fetch_add(&g_blocks, 1);
        nanosleep(&step, NULL);
    }
    return NULL;
}

static uint32_t waiting(effect_t *effect)
{
    return omx_clap_queue_pending(&effect->clap->stage.queue);
}

int main(int argc, char **argv)
{
    char fixture[PATH_MAX + 32], why[OMX_CLAP_WHY_MAX] = "", lv2_why[OMX_CLAP_LV2_WHY_MAX] = "", quiet[80], loud[80];
    omx_clap_lv2_config_t config = { omx_clap_lv2_provided, 1000u, 4096u, 0u, 1000u, NULL, NULL };
    effect_t *effect = &g_effects[0];
    float value = 0.0f;
    int64_t from, took;
    pthread_t thread;
    int i, refused = 0;

    if (argc != 2)
    {
        fprintf(stderr, "usage: %s <omx-host-fixture.lv2>\n", argv[0]);
        return 2;
    }
    CHECK(realpath(argv[1], fixture) != NULL, "the fixture is there");
    CHECK(omx_clap_lv2_configure(&config, lv2_why) == 0, "configured (%s)", lv2_why);
    effect->jack_client = (jack_client_t *)&g_dummy_client;
    atomic_store(&effect->rate, 48000.0);
    effect->lv2_entry = omx_clap_lv2_entry(fixture, lv2_why);
    if (!effect->lv2_entry || omx_clap_host_open_entry(effect->lv2_entry, FIXTURE_URI, &effect->clap, why) != 0 ||
        lv2_params_build(effect) != 0 || layout_record(effect, "", FIXTURE_URI) != 0 ||
        omx_clap_host_activate(effect->clap, 48000.0, FRAMES, why) != 0)
    {
        printf("FAIL the fixture does not open: %s %s\n", lv2_why, why);
        return 1;
    }
    omx_clap_arm(&effect->clap->stage);
    cycle(effect);

    // no cycle comes from here on
    CHECK(effects_set_parameter(0, "gain_db", -6.0f) == SUCCESS && waiting(effect) > 0, "a value set waits for its block");
    from = monotonic_ms();
    for (i = 0; i < 5; i++)
        clap_idle(effect);
    took = monotonic_ms() - from;
    CHECK(took < 20 && waiting(effect) > 0, "five ticks do not wait for the block (%lld ms)", (long long)took);
    from = monotonic_ms();
    CHECK(effects_get_parameter(0, "enabled", &value) == SUCCESS && value == 1.0f && waiting(effect) > 0 && monotonic_ms() - from < 10,
          "another control is read with that write still waiting (%lld ms)", (long long)(monotonic_ms() - from));
    CHECK(effects_get_parameter(0, "gain_db", &value) == SUCCESS && value == -6.0f, "and the one written reads as written (%g)", value);

    CHECK(effects_set_parameter(0, "gain_db", -9.0f) == SUCCESS && waiting(effect) > 0, "another value set waits for its block");
    from = monotonic_ms();
    while (waiting(effect) > 0 && monotonic_ms() - from < 2000)
    {
        clap_idle(effect);
        usleep(2000);
    }
    took = monotonic_ms() - from;
    CHECK(waiting(effect) == 0, "with no block to take it, the ticks deliver it (%lld ms)", (long long)took);
    CHECK(effects_get_parameter(0, "gain_db", &value) == SUCCESS && value == -9.0f, "and it is the plugin's (%g)", value);

    // a preset loaded while the blocks run
    snprintf(quiet, sizeof(quiet), PRESET_A, "quiet");
    snprintf(loud, sizeof(loud), PRESET_A, "loud");
    cycle(effect);
    pthread_create(&thread, NULL, audio, effect);
    for (i = 0; i < LOADS || atomic_load(&g_blocks) < BLOCKS; i++)
        refused += effects_preset_load(0, i % 2 ? quiet : loud) != SUCCESS;
    atomic_store(&g_done, 1);
    pthread_join(thread, NULL);
    CHECK(refused == 0, "%d presets loaded while the blocks run, %d refused", i, refused);
    CHECK(atomic_load(&g_dry) == 0, "%d of %d blocks passed dry meanwhile", atomic_load(&g_dry), atomic_load(&g_blocks));

    omx_clap_host_stop(effect->clap);
    omx_clap_host_close(effect->clap);
    printf("%s\n", g_failures ? "scene load: FAILED" : "scene load: ok");
    return g_failures != 0;
}
