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

/* The core in the isolated host's configuration against a real plugin, on this thread, no jack:
 * open, activate, parameters by id, a tone through process, state to a buffer and back into a second instance, close.
 * Written for omx-delay.clap (parameter 0 = time in ms, 2 = mix, 5 = its own bypass). A second argument names
 * tests/fake.clap, whose layouts the core must refuse with the hosting code, and whose passthrough reports a latency.
 * A third argument names tests/fake_synth.clap: the instrument layouts the core admits and refuses, and the notes it
 * makes from MIDI, to the sample. */

#include <dlfcn.h>
#include <limits.h>
#include <pthread.h>
#include <sched.h>
#include <stdlib.h>
#include <time.h>
#include <unistd.h>
#include <sys/stat.h>

#include <omx-dsp/definitions.h>
#include <omx-clap/host.h>
#include "../src/layout_pin.h"
#include <omx-clap/param_units.h>
#include <omx-clap/param_unit_ids.h>
#include "test_util.h"

#define PLUGIN_ID       "org.openmixer.delay"
#define BLOCKS          64
/* the delay's parameters as the plugin itself names them (delay_params_named, after the first open): its ids are the
 * plugin's own, never a fixture's numbering */
static clap_id g_param_time_ms = CLAP_INVALID_ID, g_param_mix = CLAP_INVALID_ID, g_param_bypass = CLAP_INVALID_ID;
#define PARAM_TIME_MS   g_param_time_ms
#define PARAM_MIX       g_param_mix
#define PARAM_BYPASS    g_param_bypass
#define FAKE_LATENCY        64
#define FAKE_LATENCY_NEXT   128
#define SETTLE_US       50000

/* every allocation of the process while g_count_allocs is set, the core's and a plugin's included: exported (the build
 * hides everything by default), so the shared library and the .clap files bind to these and not to libc's */
static volatile int g_count_allocs;
static volatile unsigned g_allocs;
extern void *__libc_malloc(size_t);
extern void *__libc_calloc(size_t, size_t);
extern void *__libc_realloc(void *, size_t);
extern void __libc_free(void *);
__attribute__((visibility("default"))) void *malloc(size_t n) { g_allocs += g_count_allocs; return __libc_malloc(n); }
__attribute__((visibility("default"))) void *calloc(size_t a, size_t b) { g_allocs += g_count_allocs; return __libc_calloc(a, b); }
__attribute__((visibility("default"))) void *realloc(void *p, size_t n) { g_allocs += g_count_allocs; return __libc_realloc(p, n); }
__attribute__((visibility("default"))) void free(void *p) { g_allocs += g_count_allocs; __libc_free(p); }

typedef struct MIDI_AT_T {
    uint32_t time;
    uint8_t data[3];
    uint8_t size;
} midi_at_t;

/* what omx-clap-host sets, as effects.c does */
static int configure(void)
{
    struct omx_clap_host_config config;

    omx_clap_host_config_default(&config);
    config.clamp = 0;
    config.nonfinite = 0;
    config.warmup = 0;
    config.note_inputs = 1;
    config.preset_load = 1;
    config.name = "omx-clap-host";
    config.vendor = "Pau Aliagas";
    config.url = "";
    return omx_clap_host_configure(&config);
}

static double now_ms(void)
{
    struct timespec ts;

    clock_gettime(CLOCK_MONOTONIC, &ts);
    return (double)ts.tv_sec * 1000.0 + (double)ts.tv_nsec / 1e6;
}

/* the delay's bypass by its CLAP_PARAM_IS_BYPASS flag (the parameter the host hides), its time and its mix by the names
 * its clap.params gives them; each found exactly once, or the plugin is not the delay these checks are written for */
static int delay_params_named(struct omx_clap_instance *instance)
{
    const uint32_t n = instance->params ? instance->params->count(instance->plugin) : 0;
    unsigned bypass = 0, time_ms = 0, mix = 0;

    for (uint32_t i = 0; i < n; i++)
    {
        clap_param_info_t info;

        if (!instance->params->get_info(instance->plugin, i, &info))
            return 0;
        if (info.flags & CLAP_PARAM_IS_BYPASS)
        {
            g_param_bypass = info.id;
            bypass++;
        }
        else if (strcmp(info.name, "Time") == 0)
        {
            g_param_time_ms = info.id;
            time_ms++;
        }
        else if (strcmp(info.name, "Mix") == 0)
        {
            g_param_mix = info.id;
            mix++;
        }
    }
    return bypass == 1 && time_ms == 1 && mix == 1;
}

/* the writes and the tick the way the host's verbs make them: a write no cycle drains yet is delivered by the control thread */
static int param_set(struct omx_clap_instance *instance, clap_id id, double value)
{
    uint32_t state;

    if (omx_clap_host_param_write(instance, id, value) != 0)
        return -1;
    state = atomic_load(&instance->stage.state);
    if (state == OMX_CLAP_IDLE || state == OMX_CLAP_ARMED)
        omx_clap_host_param_deliver(instance);
    return 0;
}

static int param_get(struct omx_clap_instance *instance, clap_id id, double *value)
{
    omx_clap_host_settle(instance, SETTLE_US);
    return omx_clap_host_param_read(instance, id, value);
}

static void idle(struct omx_clap_instance *instance)
{
    const int restart = omx_clap_host_tick(instance);

    if (restart && instance->active)
        omx_clap_host_restart(instance);
    omx_clap_host_settle(instance, SETTLE_US);
}

static void check_refused(const char *path, const char *id, const char *code)
{
    struct omx_clap_instance *instance = NULL;
    char why[OMX_CLAP_WHY_MAX];
    int ret = omx_clap_host_open(path, id, &instance, why);

    CHECK(ret == -1 && instance == NULL, "%s refused (%i)", id, ret);
    CHECK(strcmp(why, code) == 0, "%s names the code %s (%s)", id, code, why);
    if (instance)
        omx_clap_host_close(instance);
}

static int open_ok(const char *path, const char *id, struct omx_clap_instance **instance)
{
    char why[OMX_CLAP_WHY_MAX];

    return omx_clap_host_open(path, id, instance, why) == 0 && *instance != NULL;
}

static int activate(struct omx_clap_instance *instance)
{
    char why[OMX_CLAP_WHY_MAX];

    return omx_clap_host_activate(instance, SAMPLE_RATE, BLOCK, why) == 0;
}

/*
 * On a lane of any width, omx_clap_host_run_ports carries every main channel: the 6-channel pair binds the wide bounce
 * and output c is input 5 - c (the fake reverses them, so a dry block would differ), a mono-in, stereo-out pair binds
 * none and runs the two-leg path, the right leg the plugin's second output, and a stereo-in, mono-out pair reads both
 * inputs.
 */
static void t_run_ports(const char *path)
{
    struct omx_clap_instance *in = NULL;
    static float bufs[2][6][BLOCK];
    const float *ins[6];
    float *outs[6];
    int wet = 1;

    for (int c = 0; c < 6; c++)
    {
        ins[c] = bufs[0][c];
        outs[c] = bufs[1][c];
        for (int i = 0; i < BLOCK; i++)
            bufs[0][c][i] = (float)c * 0.1f;
    }
    CHECK(open_ok(path, FAKE_WIDE, &in) && activate(in), "run_ports: %s activates on a lane of any width", FAKE_WIDE);
    if (!in)
        return;
    CHECK(in->stage.wide == 1, "run_ports: the 6-channel pair binds the wide bounce");
    omx_clap_host_publish(in, pthread_self());
    omx_clap_host_run_ports(in, ins, outs, BLOCK);
    for (int c = 0; c < 6; c++)
        wet = wet && memcmp(bufs[1][c], bufs[0][5 - c], sizeof(bufs[0][c])) == 0;
    CHECK(wet && atomic_load(&in->stage.h.runs) == 1, "run_ports: output c carries input 5 - c, the plugin's own map (%g, %g)",
          (double)bufs[1][0][0], (double)bufs[1][5][0]);
    omx_clap_host_close(in);
    in = NULL;

    CHECK(open_ok(path, FAKE_MONO_STEREO, &in) && activate(in), "run_ports: %s activates", FAKE_MONO_STEREO);
    if (!in)
        return;
    CHECK(in->stage.wide == 0, "run_ports: one channel in and two out bind no wide bounce");
    omx_clap_host_publish(in, pthread_self());
    for (int i = 0; i < BLOCK; i++)
        bufs[0][0][i] = 0.5f;
    omx_clap_host_run_ports(in, ins, outs, BLOCK);
    omx_clap_host_run_ports(in, ins, outs, BLOCK);
    CHECK(bufs[1][0][0] == 0.5f && bufs[1][0][BLOCK - 1] == 0.5f && bufs[1][1][0] == -0.5f && bufs[1][1][BLOCK - 1] == -0.5f,
          "run_ports: the two-leg path, the left leg the input and the right its negation (%g, %g)", (double)bufs[1][0][0], (double)bufs[1][1][0]);
    omx_clap_host_close(in);
    in = NULL;

    CHECK(open_ok(path, FAKE_STEREO_MONO, &in) && activate(in), "run_ports: %s activates", FAKE_STEREO_MONO);
    if (!in)
        return;
    CHECK(in->stage.wide == 0, "run_ports: two channels in and one out bind no wide bounce");
    omx_clap_host_publish(in, pthread_self());
    for (int i = 0; i < BLOCK; i++)
        bufs[0][0][i] = 0.5f, bufs[0][1][i] = 0.25f;
    omx_clap_host_run_ports(in, ins, outs, BLOCK);
    omx_clap_host_run_ports(in, ins, outs, BLOCK);
    CHECK(bufs[1][0][0] == 0.75f && bufs[1][0][BLOCK - 1] == 0.75f,
          "run_ports: the plugin reads both inputs, 0.5 and 0.25, and its mono output is their sum (%g)", (double)bufs[1][0][0]);
    omx_clap_host_bypass(in, 1);
    omx_clap_host_run_ports(in, ins, outs, BLOCK);
    omx_clap_host_run_ports(in, ins, outs, BLOCK);
    CHECK(bufs[1][0][0] == 0.375f && bufs[1][0][BLOCK - 1] == 0.375f, "run_ports: bypassed, the mono output carries the mean of both inputs (%g)",
          (double)bufs[1][0][0]);
    omx_clap_host_close(in);
}

/*
 * A plugin whose deactivate says its layout changed (`what`, the host's surround or ambisonic changed), CLAP's sequence
 * for a layout change: a restart leaves it inactive with the rescan reported once and its audio role kept, and
 * request_layout (nothing asked) reads the description again and answers it, so after the activate the next tick shows
 * none; a plain deactivate's changed is reported once by the tick, then cleared, and asks for no restart, and one
 * request_layout answered before the tick is not reported at all; the host's clap.audio-ports rescan, by names while
 * active and of the list while inactive, is reported the same way.
 */
static void rescan_checks(struct omx_clap_instance *in, const char *id, const char *what)
{
    const clap_host_audio_ports_t *ports = in->host.get_extension(&in->host, CLAP_EXT_AUDIO_PORTS);
    char why[OMX_CLAP_WHY_MAX];

    CHECK(omx_clap_host_activate(in, SAMPLE_RATE, BLOCK, why) == 0, "%s activates on a lane of any width (%s)", id, why);
    CHECK(omx_clap_host_tick(in) == 0 && omx_clap_host_ports_rescanned(in) == 0, "%s: the first tick after activate: no restart, no rescan", id);
    {
        const pthread_t thread = in->audio_thread;
        const int held = in->audio_role_held;

        CHECK(omx_clap_host_restart(in) == OMX_CLAP_RESTART_RESCANNED && !in->active,
              "%s: a restart whose deactivate calls %s answers OMX_CLAP_RESTART_RESCANNED, not a failure, and leaves it inactive", id, what);
        CHECK(pthread_equal(in->audio_thread, thread) && in->audio_role_held == held, "%s: with its audio role as it was", id);
    }
    CHECK(omx_clap_host_tick(in) == 0 && omx_clap_host_ports_rescanned(in) == 1 && omx_clap_host_ports_rescanned(in) == 0,
          "%s: the rescan its deactivate made is reported once, no restart", id);
    CHECK(omx_clap_host_activate(in, SAMPLE_RATE, BLOCK, why) == 0, "%s activates again", id);
    CHECK(omx_clap_host_restart(in) == OMX_CLAP_RESTART_RESCANNED && !in->active, "%s: restarted again, rescanned and inactive again", id);
    CHECK(omx_clap_host_request_layout(in, NULL, 0, why) == OMX_CLAP_LAYOUT_DECLARED && omx_clap_host_ports_rescanned(in) == 0,
          "%s: request_layout, nothing asked, reads the description again and answers the reported rescan", id);
    CHECK(omx_clap_host_activate(in, SAMPLE_RATE, BLOCK, why) == 0, "%s: and it activates (%s)", id, why);
    CHECK(omx_clap_host_tick(in) == 0 && omx_clap_host_ports_rescanned(in) == 0, "%s: the next tick shows no rescan, no restart", id);
    CHECK(ports != NULL, "the host offers clap.audio-ports");
    if (ports)
    {
        ports->rescan(&in->host, CLAP_AUDIO_PORTS_RESCAN_NAMES);
        CHECK(omx_clap_host_tick(in) == 0 && in->active, "%s: audio-ports.rescan(NAMES) while active asks for no restart", id);
        CHECK(omx_clap_host_ports_rescanned(in) == 1 && omx_clap_host_ports_rescanned(in) == 0, "%s: and is reported once, then cleared", id);
    }
    omx_clap_host_deactivate(in);
    CHECK(omx_clap_host_tick(in) == 0, "%s: %s after a plain deactivate asks for no restart", id, what);
    CHECK(omx_clap_host_ports_rescanned(in) == 1, "%s: the tick reports %s as a ports rescan", id, what);
    CHECK(omx_clap_host_tick(in) == 0 && omx_clap_host_ports_rescanned(in) == 0, "%s: reported once, then cleared", id);
    CHECK(omx_clap_host_activate(in, SAMPLE_RATE, BLOCK, why) == 0, "%s activates once more", id);
    omx_clap_host_deactivate(in);
    CHECK(omx_clap_host_request_layout(in, NULL, 0, why) == OMX_CLAP_LAYOUT_DECLARED, "%s: deactivated, the description read again", id);
    CHECK(omx_clap_host_tick(in) == 0 && omx_clap_host_ports_rescanned(in) == 0,
          "%s: the %s of that deactivate, answered by the read before the tick, is not reported", id, what);
    if (ports)
    {
        ports->rescan(&in->host, CLAP_AUDIO_PORTS_RESCAN_LIST);
        CHECK(omx_clap_host_tick(in) == 0 && omx_clap_host_ports_rescanned(in) == 1 && omx_clap_host_ports_rescanned(in) == 0,
              "%s: audio-ports.rescan(LIST) while inactive is reported once, no restart", id);
    }
}

/*
 * Surround and ambisonic ports, described through their extensions: the 5.1 pair's map read by clap.surround, a map
 * naming an id past CLAP_SURROUND_TSR or one id short refused, a surround port with no clap.surround mapped in index
 * order; the first-order pair's ordering and normalisation read by clap.ambisonic, five ambisonic channels (no (order+1)²)
 * refused. Deactivated, each says its layout changed through the host's surround or ambisonic changed, and the tick
 * reports it as a ports rescan, once, with no restart (rescan_checks).
 */
static void t_surround_ambisonic(const char *path)
{
    static const uint8_t five_one[6] = { CLAP_SURROUND_FL, CLAP_SURROUND_FR, CLAP_SURROUND_FC, CLAP_SURROUND_LFE, CLAP_SURROUND_SL,
                                         CLAP_SURROUND_SR };
    struct omx_clap_instance *in = NULL;
    uint32_t c;
    int same;

    CHECK(open_ok(path, FAKE_SURROUND, &in), "open %s", FAKE_SURROUND);
    if (in)
    {
        CHECK(in->main_out.kind == OMX_CLAP_PORT_SURROUND && in->main_in.kind == OMX_CLAP_PORT_SURROUND && in->main_out.channels == 6,
              "%s: a surround main pair of six channels (%u, %u)", FAKE_SURROUND, in->main_in.kind, in->main_out.kind);
        CHECK(in->main_out.map[3] == CLAP_SURROUND_LFE && in->main_out.map[4] == CLAP_SURROUND_SL && in->main_out.map[5] == CLAP_SURROUND_SR,
              "%s: the output's fourth channel is the LFE, its fifth and sixth SL and SR, as clap.surround names them (%u %u %u)",
              FAKE_SURROUND, in->main_out.map[3], in->main_out.map[4], in->main_out.map[5]);
        for (same = 1, c = 0; c < 6; c++)
            same = same && in->main_in.map[c] == five_one[c] && in->main_out.map[c] == five_one[c];
        CHECK(same, "%s: both maps are FL FR FC LFE SL SR", FAKE_SURROUND);
        CHECK(omx_clap_host_tick(in) == 0 && omx_clap_host_ports_rescanned(in) == 0, "%s: no rescan before the plugin says its layout changed",
              FAKE_SURROUND);
        CHECK(in->host.get_extension(&in->host, CLAP_EXT_SURROUND) != NULL
                  && in->host.get_extension(&in->host, CLAP_EXT_SURROUND_COMPAT) == in->host.get_extension(&in->host, CLAP_EXT_SURROUND)
                  && in->host.get_extension(&in->host, CLAP_EXT_AMBISONIC) != NULL
                  && in->host.get_extension(&in->host, CLAP_EXT_AMBISONIC_COMPAT) == in->host.get_extension(&in->host, CLAP_EXT_AMBISONIC),
              "the host answers clap.surround/4 and clap.ambisonic/3 under their draft ids too");
        CHECK(in->host.get_extension(&in->host, CLAP_EXT_GUI) == NULL, "a host that offers no clap.gui answers none (omx_clap_host_offer_gui)");
        rescan_checks(in, FAKE_SURROUND, "surround.changed");
        omx_clap_host_close(in);
        in = NULL;
    }
    // a rescan the plugin raises inside its own activate() is its own: the first tick reports it, once
    setenv("FAKE_CHANGED_ON_ACTIVATE", "1", 1);
    CHECK(open_ok(path, FAKE_SURROUND, &in) && omx_clap_host_activate(in, SAMPLE_RATE, BLOCK, NULL) == 0,
          "%s opens and activates, calling surround.changed from its activate", FAKE_SURROUND);
    if (in)
    {
        CHECK(omx_clap_host_tick(in) == 0 && omx_clap_host_ports_rescanned(in) == 1 && omx_clap_host_ports_rescanned(in) == 0,
              "%s: the first tick reports the rescan made inside activate once, no restart", FAKE_SURROUND);
        omx_clap_host_close(in);
        in = NULL;
    }
    unsetenv("FAKE_CHANGED_ON_ACTIVATE");
    check_refused(path, FAKE_SURROUND_BAD, "hosting.topology.channel-map-unknown");
    check_refused(path, FAKE_SURROUND_SHORT, CLAP_HOST_CODE_CHANNEL_MAP_UNKNOWN);

    CHECK(open_ok(path, FAKE_SURROUND_PLAIN, &in), "open %s", FAKE_SURROUND_PLAIN);
    if (in)
    {
        for (same = 1, c = 0; c < 6; c++)
            same = same && in->main_out.map[c] == c;
        CHECK(in->main_out.kind == OMX_CLAP_PORT_SURROUND && same, "%s: no clap.surround, the surround port mapped in index order",
              FAKE_SURROUND_PLAIN);
        omx_clap_host_close(in);
        in = NULL;
    }
    // with no clap.surround the index-order map names ids 0 to channels - 1: past CLAP_SURROUND_TSR it names none
    setenv("FAKE_SURROUND_PLAIN_CHANNELS", "21", 1);   // ids 0 to 20, one past TSR (19)
    check_refused(path, FAKE_SURROUND_PLAIN, CLAP_HOST_CODE_CHANNEL_MAP_UNKNOWN);
    setenv("FAKE_SURROUND_PLAIN_CHANNELS", "20", 1);
    CHECK(open_ok(path, FAKE_SURROUND_PLAIN, &in), "open %s, twenty channels: ids 0 to TSR", FAKE_SURROUND_PLAIN);
    if (in)
    {
        CHECK(in->main_out.channels == 20 && in->main_out.map[19] == CLAP_SURROUND_TSR, "%s: the twentieth channel is TSR (%u)",
              FAKE_SURROUND_PLAIN, in->main_out.map[19]);
        omx_clap_host_close(in);
        in = NULL;
    }
    setenv("FAKE_SURROUND_PLAIN_CHANNELS", "6", 1);
    CHECK(open_ok(path, FAKE_SURROUND_PLAIN, &in), "open %s, six channels set by the knob", FAKE_SURROUND_PLAIN);
    unsetenv("FAKE_SURROUND_PLAIN_CHANNELS");
    if (in)
    {
        for (same = 1, c = 0; c < 6; c++)
            same = same && in->main_in.map[c] == c && in->main_out.map[c] == c;
        CHECK(in->main_out.channels == 6 && same, "%s: six channels, admitted, both maps in index order", FAKE_SURROUND_PLAIN);
        omx_clap_host_close(in);
        in = NULL;
    }

    CHECK(open_ok(path, FAKE_AMBISONIC, &in), "open %s", FAKE_AMBISONIC);
    if (in)
    {
        CHECK(in->main_in.kind == OMX_CLAP_PORT_AMBISONIC && in->main_out.kind == OMX_CLAP_PORT_AMBISONIC && in->main_out.channels == 4,
              "%s: an ambisonic main pair of four channels", FAKE_AMBISONIC);
        CHECK(in->main_out.ambisonic_ordering == CLAP_AMBISONIC_ORDERING_ACN && in->main_out.ambisonic_normalization == CLAP_AMBISONIC_NORMALIZATION_SN3D
                  && in->main_in.ambisonic_ordering == CLAP_AMBISONIC_ORDERING_ACN && in->main_in.ambisonic_normalization == CLAP_AMBISONIC_NORMALIZATION_SN3D,
              "%s: ACN and SN3D (%u, %u)", FAKE_AMBISONIC, in->main_out.ambisonic_ordering, in->main_out.ambisonic_normalization);
        CHECK(in->main_in.ambisonic_assumed == 0 && in->main_out.ambisonic_assumed == 0, "%s: ACN and SN3D as get_config stated them, not assumed",
              FAKE_AMBISONIC);
        rescan_checks(in, FAKE_AMBISONIC, "ambisonic.changed");
        omx_clap_host_close(in);
        in = NULL;
    }
    setenv("FAKE_AMBISONIC_SILENT", "1", 1);
    CHECK(open_ok(path, FAKE_AMBISONIC, &in), "open %s, its get_config silent", FAKE_AMBISONIC);
    unsetenv("FAKE_AMBISONIC_SILENT");
    if (in)
    {
        CHECK(in->main_out.ambisonic_ordering == CLAP_AMBISONIC_ORDERING_ACN && in->main_out.ambisonic_normalization == CLAP_AMBISONIC_NORMALIZATION_SN3D
                  && in->main_in.ambisonic_assumed == 1 && in->main_out.ambisonic_assumed == 1,
              "%s, get_config answering false: ACN and SN3D, assumed (%u, %u, %u)", FAKE_AMBISONIC, in->main_out.ambisonic_ordering,
              in->main_out.ambisonic_normalization, in->main_out.ambisonic_assumed);
        omx_clap_host_close(in);
        in = NULL;
    }
    check_refused(path, FAKE_AMBISONIC_BAD, "hosting.topology.port-too-wide");
}

/* configured with lane_channels 0, as a carrier of any width: the 6-channel main pair activates and runs a block on the
 * two legs, its other channels the wide bounce's (silent: nothing fills them on that path), and run_ports carries any
 * width; the exit status is the failures */
static int lane_any_checks(const char *path)
{
    struct omx_clap_host_config config;
    struct omx_clap_instance *in = NULL;
    char why[OMX_CLAP_WHY_MAX];
    float in_l[BLOCK], in_r[BLOCK], out_l[BLOCK], out_r[BLOCK];
    const float *inputs[2] = { in_l, in_r };
    float *outputs[2] = { out_l, out_r };

    omx_clap_host_config_default(&config);
    CHECK(config.lane_channels == 2, "the default lane is two channels wide (%u)", config.lane_channels);
    config.warmup = 0;
    config.lane_channels = 0;
    CHECK(omx_clap_host_configure(&config) == 0, "configured for a lane of any width");
    CHECK(open_ok(path, FAKE_WIDE, &in), "open %s on a lane of any width", FAKE_WIDE);
    if (!in)
        return 1;
    CHECK(omx_clap_host_activate(in, SAMPLE_RATE, BLOCK, why) == 0, "the 6-channel main pair activates (%s)", why);
    CHECK(in->bounce_blocks == 4 + 1 + 4 + 4, "the bounce: the legs, the silence and the four main outputs and inputs past the legs (%u)",
          in->bounce_blocks);
    omx_clap_host_publish(in, pthread_self());
    fill_tone(in_l, BLOCK, 0, 0.5f);
    memcpy(in_r, in_l, sizeof(in_l));
    omx_clap_run_io(&in->stage, inputs, outputs, BLOCK);
    omx_clap_run_io(&in->stage, inputs, outputs, BLOCK);
    CHECK(atomic_load(&in->stage.process_errors) == 0 && atomic_load(&in->stage.h.runs) == 2 && is_silent(out_l, 0, BLOCK) && is_silent(out_r, 0, BLOCK),
          "and runs a block on the legs: the reversing fake's first two outputs are its silent sixth and fifth inputs");
    omx_clap_host_close(in);
    t_run_ports(path);
    t_surround_ambisonic(path);
    return g_failures;
}

static void guard_checks(struct omx_clap_instance *instance)
{
    CHECK(activate(instance), "activate for the guard pages");
    CHECK(!dies_writing(&instance->stage.h.out_r[BLOCK - 1]), "the last sample of the bounce is writable");
    CHECK(dies_writing(&instance->stage.h.out_r[BLOCK]), "the first sample past the bounce faults on the guard page");
    CHECK(dies_writing(instance->bounce_map), "the guard page below the bounce faults");
}

/* three threads of their own, each asking the plugin's clap.thread-check once the test lets them go */
struct role_probes
{
    struct omx_clap_instance *instance;
    pthread_barrier_t go;
    pthread_t threads[3];
    int audio[3];
};

struct role_probe
{
    struct role_probes *all;
    int index;
};

static void *probe_role(void *arg)
{
    const struct role_probe *probe = arg;
    struct omx_clap_instance *instance = probe->all->instance;
    const clap_host_thread_check_t *check = instance->host.get_extension(&instance->host, CLAP_EXT_THREAD_CHECK);

    pthread_barrier_wait(&probe->all->go);
    probe->all->audio[probe->index] = check->is_audio_thread(&instance->host);
    return NULL;
}

/* the walk split across a driver and two workers: the first two probes are the workers */
static int workers_role(void *ctx, pthread_t self)
{
    const struct role_probes *probes = ctx;

    return pthread_equal(self, probes->threads[0]) || pthread_equal(self, probes->threads[1]);
}

/* a running instance whose workers changed: the third probe alone */
static int third_role(void *ctx, pthread_t self)
{
    const struct role_probes *probes = ctx;

    return pthread_equal(self, probes->threads[2]);
}

enum role_call { ROLE_PUBLISH, ROLE_SET_THREAD, ROLE_PUBLISH_PREDICATE, ROLE_SET_PREDICATE };

/* start the probes, name the audio role with `call`, let them ask: their answers in `probes->audio`, this thread's returned */
static int ask_role(struct omx_clap_instance *instance, enum role_call call, struct role_probes *probes)
{
    const clap_host_thread_check_t *check = instance->host.get_extension(&instance->host, CLAP_EXT_THREAD_CHECK);
    struct role_probe probe[3];
    int i;

    probes->instance = instance;
    pthread_barrier_init(&probes->go, NULL, 4);
    for (i = 0; i < 3; i++)
    {
        probe[i].all = probes;
        probe[i].index = i;
        probes->audio[i] = -1;
        pthread_create(&probes->threads[i], NULL, probe_role, &probe[i]);
    }
    switch (call)
    {
    case ROLE_PUBLISH:
        omx_clap_host_publish(instance, probes->threads[0]);
        break;
    case ROLE_SET_THREAD:
        omx_clap_host_set_audio_thread(instance, probes->threads[0]);
        break;
    case ROLE_PUBLISH_PREDICATE:
        omx_clap_host_publish_role(instance, pthread_self(), workers_role, probes);
        break;
    case ROLE_SET_PREDICATE:
        omx_clap_host_set_audio_role(instance, pthread_self(), third_role, probes);
        break;
    }
    pthread_barrier_wait(&probes->go);
    for (i = 0; i < 3; i++)
        pthread_join(probes->threads[i], NULL);
    pthread_barrier_destroy(&probes->go);
    return check->is_audio_thread(&instance->host);
}

/* the audio role as the plugin reads it: one thread named, or a driver and the workers a predicate names */
static void role_checks(const char *path)
{
    struct omx_clap_instance *instance = NULL;
    struct role_probes probes;
    int self;

    CHECK(open_ok(path, FAKE_PASSTHROUGH, &instance), "open %s for the audio role", FAKE_PASSTHROUGH);
    if (!instance)
        return;
    CHECK(activate(instance), "activate for the audio role");

    // the one-thread calls: the thread named reads true, every other false
    self = ask_role(instance, ROLE_PUBLISH, &probes);
    CHECK(probes.audio[0] == 1 && probes.audio[1] == 0 && probes.audio[2] == 0 && self == 0,
          "publish names one thread: %i %i %i, this one %i", probes.audio[0], probes.audio[1], probes.audio[2], self);
    CHECK(omx_clap_host_unpublish(instance, 100, 100000) == 0, "unpublished");
    self = ask_role(instance, ROLE_SET_THREAD, &probes);
    CHECK(probes.audio[0] == 1 && probes.audio[1] == 0 && probes.audio[2] == 0 && self == 0,
          "set_audio_thread names one thread: %i %i %i, this one %i", probes.audio[0], probes.audio[1], probes.audio[2], self);
    omx_clap_host_arm(instance);
    CHECK(omx_clap_host_unpublish(instance, 100, 100000) == 0, "unpublished");

    // the split walk: the driver and the two workers the predicate names read true, the third thread false
    self = ask_role(instance, ROLE_PUBLISH_PREDICATE, &probes);
    CHECK(probes.audio[0] == 1 && probes.audio[1] == 1 && probes.audio[2] == 0 && self == 1,
          "publish_role: both workers %i %i, the third %i, the driver %i", probes.audio[0], probes.audio[1], probes.audio[2], self);
    self = ask_role(instance, ROLE_SET_PREDICATE, &probes);
    CHECK(probes.audio[0] == 0 && probes.audio[1] == 0 && probes.audio[2] == 1 && self == 1,
          "set_audio_role on a running instance: %i %i %i, the driver %i", probes.audio[0], probes.audio[1], probes.audio[2], self);
    CHECK(omx_clap_host_unpublish(instance, 100, 100000) == 0 && atomic_load(&instance->audio_role_is) == NULL,
          "unpublish clears the predicate");

    // a one-thread publish after a predicate names that thread alone
    self = ask_role(instance, ROLE_PUBLISH_PREDICATE, &probes);
    CHECK(omx_clap_host_unpublish(instance, 100, 100000) == 0, "unpublished");
    omx_clap_host_publish_role(instance, pthread_self(), workers_role, &probes);
    omx_clap_host_publish(instance, probes.threads[2]);
    CHECK(atomic_load(&instance->audio_role_is) == NULL, "publish clears the predicate");
    omx_clap_host_set_audio_role(instance, pthread_self(), workers_role, &probes);
    omx_clap_host_set_audio_thread(instance, probes.threads[2]);
    CHECK(atomic_load(&instance->audio_role_is) == NULL, "set_audio_thread clears the predicate");
    CHECK(omx_clap_host_unpublish(instance, 100, 100000) == 0, "unpublished");
    CHECK(atomic_load(&instance->thread_violations) == 0, "%u thread-check violations", atomic_load(&instance->thread_violations));
    omx_clap_host_close(instance);
}

/* a carrier thread that names itself in a slot (omx-clap-host's JACK thread-init callback) and then runs cycles: each
 * cycle's run counted, and the thread's own thread-check asked after it */
struct slot_carrier
{
    struct omx_clap_instance *instance;
    _Atomic(pthread_t) *slot;
    uint32_t cycles;
    _Atomic int named, go;      // it stored itself; the test lets its cycles start
    int on_role_named;          // its thread-check right after the store, before any cycle
    uint32_t first_runs;        // the stage's runs after its first cycle
    uint32_t processed;         // the cycles that ran the plugin
    uint32_t on_role;           // the cycles after which it was on the audio role
};

static void *slot_carrier_run(void *arg)
{
    struct slot_carrier *c = arg;
    const clap_host_thread_check_t *check = c->instance->host.get_extension(&c->instance->host, CLAP_EXT_THREAD_CHECK);
    float in_l[BLOCK] = { 0 }, in_r[BLOCK] = { 0 }, out_l[BLOCK], out_r[BLOCK];
    const float *inputs[2] = { in_l, in_r };
    float *outputs[2] = { out_l, out_r };
    uint32_t b;

    atomic_store_explicit(c->slot, pthread_self(), memory_order_release);
    c->on_role_named = check->is_audio_thread(&c->instance->host);
    atomic_store(&c->named, 1);
    while (!atomic_load(&c->go))
        usleep(100);
    for (b = 0; b < c->cycles; b++)
    {
        const uint32_t runs = atomic_load(&c->instance->stage.h.runs);

        omx_clap_run_io(&c->instance->stage, inputs, outputs, BLOCK);
        c->processed += atomic_load(&c->instance->stage.h.runs) != runs;
        c->on_role += check->is_audio_thread(&c->instance->host) ? 1u : 0u;
        if (b == 0)
            c->first_runs = atomic_load(&c->instance->stage.h.runs);
    }
    return NULL;
}

/* start a carrier on `slot` for `cycles`; `hold`: the control thread holds the audio role (a bypass's, a parameter
 * delivery's) while the carrier names itself, and gives back what it saved before the carrier's cycles start */
static void slot_carrier_go(struct slot_carrier *c, struct omx_clap_instance *instance, _Atomic(pthread_t) *slot,
                            uint32_t cycles, int hold)
{
    struct omx_clap_role role;
    pthread_t t;

    memset(c, 0, sizeof(*c));
    c->instance = instance;
    c->slot = slot;
    c->cycles = cycles;
    if (hold)
        omx_clap_host_take_role(instance, &role);
    pthread_create(&t, NULL, slot_carrier_run, c);
    while (!atomic_load(&c->named))
        usleep(100);
    if (hold)
        omx_clap_host_release_role(instance, &role, role.state);
    atomic_store(&c->go, 1);
    pthread_join(t, NULL);
}

/* the audio role named in a carrier's slot, wait-free: the plugin runs on the role from the carrier's first cycle, every
 * cycle processed and counted from that one, with nothing else naming the thread (no set_audio_thread, no lock); and a
 * thread named while the control thread holds the role keeps it after the control thread gives back what it saved,
 * which a write to the role's own fields would lose */
static void slot_checks(const char *path)
{
    struct omx_clap_instance *instance = NULL;
    struct slot_carrier c;
    _Atomic(pthread_t) slot = (pthread_t)0;
    const uint32_t cycles = 64;

    CHECK(open_ok(path, FAKE_PASSTHROUGH, &instance), "open %s for the named slot", FAKE_PASSTHROUGH);
    if (!instance)
        return;
    CHECK(activate(instance), "activate for the named slot");
    omx_clap_host_name_slot(instance, &slot);
    omx_clap_host_arm(instance);
    CHECK(atomic_load(&instance->stage.h.runs) == 0 && !instance->audio_role_held, "armed, no cycle yet, no thread named");

    slot_carrier_go(&c, instance, &slot, cycles, 0);
    CHECK(c.on_role_named, "the store alone puts the carrier on the audio role, before its first cycle");
    CHECK(c.first_runs == 1, "its first cycle runs the plugin: %u run after it", c.first_runs);
    CHECK(c.processed == cycles && c.on_role == cycles,
          "every cycle from the first processed on the audio role: %u of %u processed, %u on the role", c.processed, cycles,
          c.on_role);

    // another thread named while the control thread holds the role: the role given back keeps it
    slot_carrier_go(&c, instance, &slot, cycles, 1);
    CHECK(c.on_role_named, "a thread named while the control thread holds the role is on it at once");
    CHECK(c.processed == cycles && c.on_role == cycles,
          "after the role is given back it processes every cycle on the role: %u of %u processed, %u on the role",
          c.processed, cycles, c.on_role);

    // the slot cleared: the role names that thread no more
    omx_clap_host_name_slot(instance, NULL);
    slot_carrier_go(&c, instance, &slot, 1, 0);
    CHECK(!c.on_role_named && c.on_role == 0, "the slot cleared, the thread is off the role (%d, %u)", c.on_role_named, c.on_role);
    CHECK(atomic_load(&instance->thread_violations) == 0, "%u thread-check violations", atomic_load(&instance->thread_violations));
    omx_clap_host_close(instance);
}

/* the configuration is the isolated host's: nothing is clamped, nothing scanned, nothing warmed up */
static void configuration_checks(const char *path)
{
    struct omx_clap_instance *instance = NULL;
    float in_l[BLOCK], in_r[BLOCK], out_l[BLOCK], out_r[BLOCK];
    const float *inputs[2] = { in_l, in_r };
    float *outputs[2] = { out_l, out_r };
    double value;
    uint32_t b;

    CHECK(open_ok(path, FAKE_PASSTHROUGH, &instance), "open %s", FAKE_PASSTHROUGH);
    if (!instance)
        return;
    CHECK(strcmp(instance->host.name, "omx-clap-host") == 0 && strcmp(instance->host.vendor, "Pau Aliagas") == 0,
          "the plugin is told which host it is in (%s, %s)", instance->host.name, instance->host.vendor);
    CHECK(activate(instance), "activate");
    CHECK(omx_clap_host_param_read(instance, FAKE_PARAM_ACTIVATIONS, &value) == 0 && value == 1.0, "no warm-up restart: activated %g time", value);
    CHECK(omx_clap_host_param_read(instance, FAKE_PARAM_PROCESS_CALLS, &value) == 0 && value == 0.0, "no warm-up: %g process calls before the first cycle", value);
    CHECK(omx_clap_host_param_read(instance, FAKE_PARAM_HOST_PRESET, &value) == 0 && value == 1.0, "the preset-load host extension is offered");
    omx_clap_host_publish(instance, pthread_self());

    // +40 dBFS and then a non-finite block: the isolated host passes both, as mod-host does for an LV2 plugin
    fill_tone(in_l, BLOCK, 0, 100.0f);
    memcpy(in_r, in_l, sizeof(in_l));
    for (b = 0; b < 3; b++)
        omx_clap_run_io(&instance->stage, inputs, outputs, BLOCK);
    CHECK(max_abs(out_l, BLOCK) > 90.0f && memcmp(out_l, in_l, sizeof(in_l)) == 0 && atomic_load(&instance->stage.h.clamped_samples) == 0,
          "no clamp: +40 dBFS passes unchanged (peak %g)", (double)max_abs(out_l, BLOCK));
    in_l[3] = NAN;
    in_r[3] = INFINITY;
    for (b = 0; b < 4; b++)
        omx_clap_run_io(&instance->stage, inputs, outputs, BLOCK);
    CHECK(isnan(out_l[3]) && atomic_load(&instance->stage.h.fault) == OMX_HOSTED_FAULT_NONE && atomic_load(&instance->stage.h.nonfinite_blocks) == 0,
          "no scan: a non-finite block passes and strikes nothing");
    omx_clap_host_close(instance);

    // once set, and after a binary was opened, a second configuration is refused
    CHECK(configure() == -1, "the process is configured once");
}

/* open must fail with the hosting code */
/* the fake's org.openmixer.param-contract/1 as FAKE_CONTRACT arms it: trusted whole, or not at all, naming the rule */
static void contract_open(const char *path, const char *arm, struct omx_clap_instance **instance)
{
    if (arm)
        setenv("FAKE_CONTRACT", arm, 1);
    else
        unsetenv("FAKE_CONTRACT");
    *instance = NULL;
    CHECK(open_ok(path, FAKE_PASSTHROUGH, instance), "open %s with FAKE_CONTRACT %s", FAKE_PASSTHROUGH, arm ? arm : "unset");
}

static void contract_refused(const char *path, const char *arm, const char *rule)
{
    struct omx_clap_instance *instance;
    struct omx_clap_param_meaning m;
    const char *why = NULL;
    uint32_t version = 99;

    contract_open(path, arm, &instance);
    if (!instance)
        return;
    CHECK(omx_clap_host_param_contract(instance, &version, &why) == 0 && version == 0, "%s: uncontracted", arm);
    CHECK(why && strncmp(why, rule, strlen(rule)) == 0, "%s: the reason names %s (%s)", arm, rule, why ? why : "NULL");
    CHECK(omx_clap_host_param_meaning(instance, 0, &m) == -1, "%s: no meaning for parameter 0, not even its sound half", arm);
    omx_clap_host_tick(instance);
    why = omx_clap_host_log_take(instance);
    CHECK(why && strstr(why, "parameter contract is not trusted") && strstr(why, rule), "%s: said in the log (%s)", arm, why ? why : "NULL");
    omx_clap_host_close(instance);
}

/* the lines of the host's log over `ticks` ticks that start with `prefix`, the last such line in `last` */
static unsigned unoffered_said(struct omx_clap_instance *instance, unsigned ticks, const char *prefix, char *last, size_t last_size)
{
    unsigned n = 0;
    const char *said;

    while (ticks--)
    {
        omx_clap_host_tick(instance);
        said = omx_clap_host_log_take(instance);
        if (said && strncmp(said, prefix, strlen(prefix)) == 0)
        {
            n++;
            if (last)
                snprintf(last, last_size, "%s", said);
        }
    }
    return n;
}

/* more instances than the table has slots, each opened, asking, closed: every one is said, so a close frees its slots */
static void unoffered_cycles(const char *path)
{
    struct omx_clap_instance *instance;
    unsigned cycle, said_each = 0;

    setenv("FAKE_ASK_EXTENSION", "clap.omx-test-cycle", 1);
    for (cycle = 0; cycle < 300; cycle++)
    {
        instance = NULL;
        if (!open_ok(path, FAKE_PASSTHROUGH, &instance))
            break;
        said_each += unoffered_said(instance, 4, "extension not offered: clap.omx-test-cycle", NULL, 0) == 1;
        omx_clap_host_close(instance);
    }
    unsetenv("FAKE_ASK_EXTENSION");
    CHECK(said_each == 300, "300 instances opened and closed, each asking: said once for each (%u)", said_each);
}

/* a plugin that logs every tick: the unoffered id still has its turn, and the plugin's lines still come */
static void unoffered_starve(const char *path)
{
    struct omx_clap_instance *instance = NULL;
    const clap_host_log_t *log;
    const char *said;
    unsigned ticks, unoffered = 0, plugin = 0;

    if (!open_ok(path, FAKE_PASSTHROUGH, &instance))
    {
        CHECK(0, "open %s for the chatty plugin", FAKE_PASSTHROUGH);
        return;
    }
    log = instance->host.get_extension(&instance->host, CLAP_EXT_LOG);
    instance->host.get_extension(&instance->host, "clap.omx-test-chatty");
    for (ticks = 0; ticks < 8; ticks++)
    {
        log->log(&instance->host, CLAP_LOG_INFO, "every tick");
        omx_clap_host_tick(instance);
        said = omx_clap_host_log_take(instance);
        unoffered += said && strcmp(said, "extension not offered: clap.omx-test-chatty") == 0;
        plugin += said && strcmp(said, "every tick") == 0;
    }
    CHECK(unoffered == 1 && plugin == 7, "a plugin that logs every tick: the unoffered id said once (%u), the plugin's line on the other ticks (%u)",
          unoffered, plugin);
    omx_clap_host_close(instance);
}

struct unoffered_asker
{
    struct omx_clap_instance *instance;
    pthread_barrier_t start;    ///< every thread asks each id at the same moment
};

static void *unoffered_ask(void *arg)
{
    struct unoffered_asker *a = arg;
    char id[64];
    unsigned i;

    for (i = 0; i < 200; i++)
    {
        snprintf(id, sizeof(id), "clap.omx-test-thread/%u", i);
        pthread_barrier_wait(&a->start);
        a->instance->host.get_extension(&a->instance->host, id);
    }
    return NULL;
}

/* four threads ask the same 200 ids at once: each id is said exactly once */
static void unoffered_threads(const char *path)
{
    struct omx_clap_instance *instance = NULL;
    struct unoffered_asker asker;
    pthread_t threads[4];
    unsigned i, said;

    if (!open_ok(path, FAKE_PASSTHROUGH, &instance))
    {
        CHECK(0, "open %s for the threads", FAKE_PASSTHROUGH);
        return;
    }
    asker.instance = instance;
    pthread_barrier_init(&asker.start, NULL, 4);
    for (i = 0; i < 4; i++)
        pthread_create(&threads[i], NULL, unoffered_ask, &asker);
    for (i = 0; i < 4; i++)
        pthread_join(threads[i], NULL);
    pthread_barrier_destroy(&asker.start);
    said = unoffered_said(instance, 400, "extension not offered: clap.omx-test-thread/", NULL, 0);
    CHECK(said == 200, "200 ids asked from four threads at once: each said once (%u lines)", said);
    omx_clap_host_close(instance);
}

/* more ids than the table holds: the table's worth said, the rest counted unsaid and said once as a count */
static void unoffered_overflow(const char *path)
{
    struct omx_clap_instance *instance = NULL;
    char id[64], last[OMX_HOSTED_STAGE_LOG_BYTES] = "";
    const char *line;
    unsigned i, ticks, said = 0, counts = 0;

    if (!open_ok(path, FAKE_PASSTHROUGH, &instance))
    {
        CHECK(0, "open %s for the overflow", FAKE_PASSTHROUGH);
        return;
    }
    for (i = 0; i < 300; i++)
    {
        snprintf(id, sizeof(id), "clap.omx-test-overflow/%u", i);
        instance->host.get_extension(&instance->host, id);
    }
    for (ticks = 0; ticks < 300; ticks++)
    {
        omx_clap_host_tick(instance);
        line = omx_clap_host_log_take(instance);
        said += line && strncmp(line, "extension not offered: clap.omx-test-overflow/", 46) == 0;
        if (line && strstr(line, "unsaid"))
        {
            counts++;
            snprintf(last, sizeof(last), "%s", line);
        }
    }
    CHECK(said == 256, "300 ids into a table of 256: 256 said (%u)", said);
    CHECK(counts == 1 && strcmp(last, "44 unoffered ids unsaid, table full or busy") == 0, "and the 44 past it said once as a count (%u lines, \"%s\")",
          counts, last);
    omx_clap_host_close(instance);
}

/* an extension the host does not offer, asked twice by the plugin's init: the log says it once, with its id, and an
 * offered one asked for is never said */
static void unoffered_checks(const char *path)
{
    struct omx_clap_instance *instance = NULL;
    const char *said;
    unsigned ticks, unoffered = 0, offered = 0;

    setenv("FAKE_ASK_EXTENSION", "clap.omx-test-unoffered", 1);
    CHECK(open_ok(path, FAKE_PASSTHROUGH, &instance), "open %s with FAKE_ASK_EXTENSION", FAKE_PASSTHROUGH);
    unsetenv("FAKE_ASK_EXTENSION");
    if (!instance)
        return;
    instance->host.get_extension(&instance->host, CLAP_EXT_LOG);
    for (ticks = 0; ticks < 32; ticks++)
    {
        omx_clap_host_tick(instance);
        said = omx_clap_host_log_take(instance);
        unoffered += said && strcmp(said, "extension not offered: clap.omx-test-unoffered") == 0;
        offered += said && strstr(said, "extension not offered: clap.log") != NULL;
    }
    CHECK(unoffered == 1, "an unoffered extension asked twice: said once in the log (%u times)", unoffered);
    CHECK(offered == 0, "an offered extension: never said (%u times)", offered);
    omx_clap_host_close(instance);
    unoffered_cycles(path);
    unoffered_starve(path);
    unoffered_threads(path);
    unoffered_overflow(path);
}

/* a plugin without our extensions, described by clap.params alone (FAKE_STANDARD): param_described answers the standard
 * meaning, one with the contract answers the contract's, one whose contract broke a rule answers nothing; the pages are
 * made of the module paths, 8 rows to a page */
static void standard_checks(const char *path)
{
    struct omx_clap_instance *instance;
    struct omx_clap_param_meaning m, c;
    clap_remote_controls_page_t page;

    setenv("FAKE_STANDARD", "1", 1);
    contract_open(path, NULL, &instance);
    if (instance)
    {
        CHECK(omx_clap_host_param_described(instance, 0, &m) == OMX_CLAP_PARAM_FROM_STANDARD && m.id == 0
              && strcmp(m.symbol, "param_0") == 0 && m.unit == 0 && m.scale == 2 && m.step == 1.0 && m.min == 0.0
              && m.max == 4096.0 && m.def == 64.0 && (m.flags & CLAP_PARAM_IS_STEPPED),
              "standard: parameter 0 is stepped, step 1, 0..4096, default 64, unit none");
        CHECK(omx_clap_host_param_described(instance, 4, &m) == OMX_CLAP_PARAM_FROM_STANDARD && m.scale == 0 && m.step == 0.0
              && m.min == 0.0 && m.max == 1.0 && m.def == 0.5 && strcmp(m.symbol, "param_4") == 0,
              "standard: parameter 4 is linear, step 0, 0..1, default 0.5");
        CHECK(omx_clap_host_param_described(instance, 5, &m) == OMX_CLAP_PARAM_FROM_STANDARD && m.scale == 2 && m.step == 1.0,
              "standard: an enum is stepped");
        CHECK(omx_clap_host_param_described(instance, 99, &m) == -1, "standard: nothing for an id clap.params does not list");
        CHECK(omx_clap_host_param_meaning(instance, 0, &m) == -1, "standard: the contract's own reading still says none");
        CHECK(omx_clap_host_standard_pages(instance) == 3, "standard: three pages (%u)", omx_clap_host_standard_pages(instance));
        CHECK(omx_clap_host_standard_page(instance, 0, &page) == 0 && page.page_id == 0 && strcmp(page.section_name, "Main") == 0
              && strcmp(page.page_name, "Timing") == 0 && page.param_ids[0] == 0 && page.param_ids[1] == CLAP_INVALID_ID
              && page.param_ids[7] == CLAP_INVALID_ID,
              "standard: page 0 is Main/Timing, parameter 0 alone");
        CHECK(omx_clap_host_standard_page(instance, 1, &page) == 0 && page.page_id == 1 && strcmp(page.section_name, "") == 0
              && strcmp(page.page_name, "Stats") == 0 && page.param_ids[0] == 1 && page.param_ids[7] == 8,
              "standard: page 1 is Stats, parameters 1 to 8");
        CHECK(omx_clap_host_standard_page(instance, 2, &page) == 0 && strcmp(page.page_name, "Stats 2") == 0
              && page.param_ids[0] == 9 && page.param_ids[2] == 11 && page.param_ids[3] == CLAP_INVALID_ID,
              "standard: page 2 is Stats 2, parameters 9 to 11");
        CHECK(omx_clap_host_standard_page(instance, 3, &page) == -1, "standard: no page 3");
        omx_clap_host_close(instance);
    }

    // a plugin with our contract answers exactly what its contract says, whatever clap.params also holds
    unsetenv("FAKE_STANDARD");
    contract_open(path, "good", &instance);
    if (instance)
    {
        CHECK(omx_clap_host_param_described(instance, 0, &m) == OMX_CLAP_PARAM_FROM_CONTRACT
              && omx_clap_host_param_meaning(instance, 0, &c) == 0 && memcmp(&m, &c, sizeof(m)) == 0
              && strcmp(m.symbol, "latency") == 0,
              "contracted: described is the contract's meaning, byte for byte");
        omx_clap_host_close(instance);
    }
    // and one whose contract broke a rule is not read from clap.params in its place
    contract_open(path, "fingerprint", &instance);
    if (instance)
    {
        CHECK(omx_clap_host_param_described(instance, 0, &m) == -1, "broken contract: no description, not even a standard one");
        omx_clap_host_close(instance);
    }
    unsetenv("FAKE_CONTRACT");
}

static void contract_checks(const char *path)
{
    struct omx_clap_instance *instance;
    struct omx_clap_param_meaning m;
    const char *why = NULL;
    uint32_t version = 0;
    char text[64];

    contract_open(path, NULL, &instance);
    if (instance)
    {
        CHECK(omx_clap_host_param_contract(instance, &version, &why) == 0 && why && strcmp(why, "absent") == 0,
              "no extension: uncontracted, \"absent\" (%s)", why ? why : "NULL");
        CHECK(omx_clap_host_param_meaning(instance, 0, &m) == -1, "no extension: no meaning");
        omx_clap_host_tick(instance);
        CHECK(omx_clap_host_log_take(instance) == NULL, "no extension: nothing said in the log");
        omx_clap_host_close(instance);
    }

    contract_open(path, "good", &instance);
    if (instance)
    {
        CHECK(omx_clap_host_param_contract(instance, &version, &why) == 1 && version == 1 && why == NULL,
              "good: contracted, version %u", version);
        CHECK(omx_clap_host_param_meaning(instance, 0, &m) == 0 && m.id == 0 && strcmp(m.symbol, "latency") == 0
              && m.unit == 6 && m.scale == 2 && m.step == 1.0 && m.min == 0.0 && m.max == 4096.0 && m.def == 64.0
              && (m.flags & CLAP_PARAM_IS_STEPPED),
              "good: parameter 0 is latency, frame, stepped, step 1, 0..4096, default 64");
        CHECK(strcmp(omx_clap_param_unit_name(m.unit), "frame") == 0 && strcmp(omx_clap_param_scale_name(m.scale), "stepped") == 0,
              "good: named frame and stepped");
        CHECK(omx_clap_host_param_meaning(instance, FAKE_PARAM_PROCESS_CALLS, &m) == 0 && strcmp(m.symbol, "process_calls") == 0
              && m.unit == 0 && (m.flags & CLAP_PARAM_IS_READONLY), "good: a read-only parameter has its meaning too");
        CHECK(omx_clap_host_param_meaning(instance, 99, &m) == -1, "good: no meaning for an id clap.params does not list");
        omx_clap_host_close(instance);
    }

    standard_checks(path);

    contract_refused(path, "fingerprint", "R4");
    contract_refused(path, "missing", "R1");
    contract_refused(path, "duplicate", "R1");
    contract_refused(path, "symbol", "R2");
    contract_refused(path, "step", "R2");
    contract_refused(path, "info-late", "R1");
    unsetenv("FAKE_CONTRACT");

    CHECK(omx_clap_param_unit_name(0x103) && strcmp(omx_clap_param_unit_name(0x103), "lufs") == 0
          && omx_clap_param_unit_name(25) == NULL && omx_clap_param_scale_name(3) == NULL, "the unit and scale tables");
    /* plugin-hostd#215 D1: param_info's unit word is the standard id, a PARAM_UNITS const, never the code's token */
    CHECK(omx_clap_param_unit_id(OMX_CLAP_UNIT_PC) && strcmp(omx_clap_param_unit_id(OMX_CLAP_UNIT_PC), "percent") == 0
          && strcmp(omx_clap_param_unit_id(OMX_CLAP_UNIT_DB), "dB") == 0 && strcmp(omx_clap_param_unit_id(OMX_CLAP_UNIT_FRAME), "frames") == 0
          && strcmp(omx_clap_param_unit_id(0x103), "LUFS") == 0 && strcmp(omx_clap_param_unit_id(OMX_CLAP_UNIT_NONE), "none") == 0
          && omx_clap_param_unit_id(25) == NULL, "the standard unit id of a code: pc percent, db dB, frame frames, lufs LUFS");
#define UNIT_ID_ROW(code, token, id) CHECK(omx_clap_param_unit_id(code) && strcmp(omx_clap_param_unit_id(code), id) == 0, \
                                           "the code of %s stands for %s", token, id);
    OMX_PARAM_UNIT_IDS(UNIT_ID_ROW)
#undef UNIT_ID_ROW
    CHECK(omx_clap_param_number(0.10000000149011612, text, sizeof(text)) > 0 && strcmp(text, "0.10000000149011612") == 0,
          "a float's travel in the shortest decimal that reads back (%s)", text);
    CHECK(omx_clap_param_number(NAN, text, sizeof(text)) == -1 && omx_clap_param_number(1.0, text, 1) == -1,
          "no number for NaN, nor in a buffer too small");
}

/*
 * Every port described, and the refusals of a description: a port of no channels, one past the limit, a second main
 * output, one auxiliary input past the limit. The 6-channel main pair opens and is refused at activation by the lane of
 * two this process is configured with (lane_any_checks activates it in a process configured for any width). An
 * auxiliary input of four channels reads the caller's four buffers; an auxiliary output writes the caller's two.
 */
static void t_layout_description(const char *path)
{
    struct omx_clap_instance *in = NULL;
    char why[OMX_CLAP_WHY_MAX];
    static float side[4][BLOCK], aux[2][BLOCK];
    float *bufs[4] = { side[0], side[1], side[2], side[3] }, *auxbufs[2] = { aux[0], aux[1] };
    float in_l[BLOCK], in_r[BLOCK], out_l[BLOCK], out_r[BLOCK];
    const float *inputs[2] = { in_l, in_r };
    float *outputs[2] = { out_l, out_r };
    uint32_t i;

    check_refused(path, FAKE_ZERO_PORT, "hosting.topology.port-without-channels");
    check_refused(path, FAKE_TOO_WIDE, "hosting.topology.port-too-wide");
    check_refused(path, FAKE_TWO_MAINS, "hosting.topology.too-many-ports");
    check_refused(path, FAKE_MANY_AUX, "hosting.topology.too-many-ports");
    CHECK(omx_clap_host_binaries_open() == 0, "nothing stays loaded after the description's refusals");

    CHECK(open_ok(path, FAKE_SIDECHAIN, &in), "open %s for its description", FAKE_SIDECHAIN);
    if (in)
    {
        CHECK(in->main_in.channels == 2 && in->main_in.kind == OMX_CLAP_PORT_STEREO && in->main_in.id == 0 && !strcmp(in->main_in.name, "in 0")
                  && in->main_in.in_place_pair == CLAP_INVALID_ID,
              "the main input: id 0, \"in 0\", stereo, two channels, no in-place pair (%u, %u, %s)", in->main_in.channels, in->main_in.kind, in->main_in.name);
        CHECK(in->main_out.channels == 2 && in->main_out.kind == OMX_CLAP_PORT_STEREO && !strcmp(in->main_out.name, "out 0"),
              "the main output: \"out 0\", stereo, two channels");
        CHECK(in->aux_inputs == 1 && in->aux_in[0].id == 1 && in->aux_in[0].channels == 1 && in->aux_in[0].kind == OMX_CLAP_PORT_MONO
                  && !strcmp(in->aux_in[0].name, "in 1"),
              "the side chain: id 1, \"in 1\", mono (%u, %u)", in->aux_in[0].channels, in->aux_in[0].kind);
        omx_clap_host_close(in);
        in = NULL;
    }

    CHECK(open_ok(path, FAKE_WIDE, &in) && in->main_in.channels == 6 && in->main_out.channels == 6 && in->channels == 6 && in->in_channels == 6,
          "%s opens: a main pair of six channels", FAKE_WIDE);
    if (in)
    {
        CHECK(in->main_in.kind == OMX_CLAP_PORT_UNKNOWN && in->main_out.kind == OMX_CLAP_PORT_UNKNOWN, "of no port type: kind unknown");
        CHECK(omx_clap_host_activate(in, SAMPLE_RATE, BLOCK, why) == -1 && strcmp(why, "hosting.topology.wider-than-strip") == 0,
              "a lane of two refuses it at activation (%s)", why);
        CHECK(!in->active && in->bounce_map == NULL, "and leaves it inactive, holding no bounce");
        omx_clap_host_close(in);
        in = NULL;
    }

    CHECK(open_ok(path, FAKE_AUX_WIDE, &in), "open %s", FAKE_AUX_WIDE);
    if (in)
    {
        CHECK(in->aux_inputs == 1 && in->aux_in[0].channels == 4 && in->aux_in[0].kind == OMX_CLAP_PORT_UNKNOWN,
              "one auxiliary input of four channels (%u, %u)", in->aux_inputs, in->aux_in[0].channels);
        for (i = 0; i < BLOCK; i++)
            side[0][i] = side[1][i] = side[2][i] = 0.0f, side[3][i] = 0.25f;
        CHECK(omx_clap_host_bind_aux_input(in, 0, bufs, 4, 0) == 0 && omx_clap_host_activate(in, SAMPLE_RATE, BLOCK, why) == -1,
              "buffers bound while inactive with no frames refuse an activation at any block");
        CHECK(omx_clap_host_bind_aux_input(in, 0, bufs, 4, BLOCK) == 0 && omx_clap_host_bind_aux_input(in, 0, bufs, 2, BLOCK) == -1,
              "four buffers bind it; two do not");
        CHECK(omx_clap_host_bind_aux_input(in, 1, bufs, 4, BLOCK) == -1, "a port past the auxiliary inputs is refused");
        CHECK(activate(in), "activate with the wide side chain");
        CHECK(in->bounce_blocks == 4 + 1, "the bounce: the four legs and the silence (%u)", in->bounce_blocks);
        omx_clap_host_publish(in, pthread_self());
        memset(in_l, 0, sizeof(in_l));
        memset(in_r, 0, sizeof(in_r));
        omx_clap_run_io(&in->stage, inputs, outputs, BLOCK);
        omx_clap_run_io(&in->stage, inputs, outputs, BLOCK);
        CHECK(out_l[0] == 0.25f && out_l[BLOCK - 1] == 0.25f && out_r[0] == 0.0f, "the plugin read the side chain's fourth channel (%g, %g)",
              (double)out_l[0], (double)out_r[0]);
        CHECK(omx_clap_host_bind_aux_input(in, 0, NULL, 4, 0) == -1, "a binding while it runs is refused");
        omx_clap_host_close(in);
        in = NULL;
    }

    CHECK(open_ok(path, FAKE_AUXOUT, &in), "open %s to bind its output", FAKE_AUXOUT);
    if (in)
    {
        for (i = 0; i < BLOCK; i++)
            aux[0][i] = aux[1][i] = 1.0f;
        CHECK(omx_clap_host_bind_aux_output(in, 0, auxbufs, 1, BLOCK) == -1 && omx_clap_host_bind_aux_output(in, 1, auxbufs, 2, BLOCK) == -1,
              "an output bound with the wrong width, or past the outputs, is refused");
        CHECK(omx_clap_host_bind_aux_output(in, 0, auxbufs, 2, BLOCK) == 0, "two buffers bind the stereo auxiliary output");
        CHECK(activate(in), "activate with the bound output");
        CHECK(in->bounce_blocks == 4 + 1 + 2, "the bounce: the legs, the silence and the output's two scratch blocks (%u)", in->bounce_blocks);
        omx_clap_host_publish(in, pthread_self());
        fill_tone(in_l, BLOCK, 0, 0.5f);
        memcpy(in_r, in_l, sizeof(in_l));
        omx_clap_run_io(&in->stage, inputs, outputs, BLOCK);
        CHECK(aux[0][0] == 0.125f && aux[0][BLOCK - 1] == 0.125f && aux[1][0] == 0.0625f && aux[1][BLOCK - 1] == 0.0625f,
              "the plugin wrote the caller's buffers, 0.125 and 0.0625 (%g, %g)", (double)aux[0][0], (double)aux[1][BLOCK - 1]);
        CHECK(omx_clap_host_bind_aux_output(in, 0, NULL, 2, 0) == -1, "an output binding while it runs is refused");
        omx_clap_host_close(in);
        in = NULL;
    }

    // asleep, the plugin writes nothing: a bound auxiliary output reads silence, never its last block again
    setenv("FAKE_PROCESS_SLEEP", "1", 1);
    CHECK(open_ok(path, FAKE_AUXOUT, &in), "open %s answering SLEEP", FAKE_AUXOUT);
    unsetenv("FAKE_PROCESS_SLEEP");
    if (in)
    {
        CHECK(omx_clap_host_bind_aux_output(in, 0, auxbufs, 2, BLOCK) == 0 && activate(in), "bind its stereo auxiliary output and activate");
        omx_clap_host_publish(in, pthread_self());
        in->sleep.quiet_min_frames = 0;
        memset(in_l, 0, sizeof(in_l));
        memset(in_r, 0, sizeof(in_r));
        omx_clap_host_run_io(in, inputs, outputs, BLOCK);
        CHECK(aux[0][0] == 0.125f && in->sleep.asleep, "a silent block: the plugin wrote 0.125 and said SLEEP (%g, asleep %d)",
              (double)aux[0][0], in->sleep.asleep);
        omx_clap_host_run_io(in, inputs, outputs, BLOCK);
        CHECK(in->sleep.asleep && atomic_load(&in->sleep.skipped) >= 1 && aux[0][0] == 0.0f && aux[0][BLOCK - 1] == 0.0f
                  && aux[1][0] == 0.0f && aux[1][BLOCK - 1] == 0.0f,
              "the next block it sleeps through: its auxiliary output reads silence (%g, %llu skipped)", (double)aux[0][0],
              (unsigned long long)atomic_load(&in->sleep.skipped));
        omx_clap_host_close(in);
    }
    CHECK(omx_clap_host_binaries_open() == 0, "the fake binary is closed after the descriptions");
}

/*
 * A plugin that sleeps and the bypass dry path (#1): the blocks slept through are silent input the dry delay must hold
 * like any other, or a bypass commanded within the latency of the waking would read the input from before the sleep in
 * their place. A ramp, one silent block processed (the quiet period, shorter than the latency), one slept through, then
 * the bypass with the ramp resumed: the block it is commanded on fades from the plugin's output to the input of the
 * latency before, and the steady blocks after it are that delayed input bit for bit, the slept block's silence in it.
 */
static void sleep_bypass_checks(const char *path, double rate)
{
    enum { N = 16, TOTAL = 20 * N };
    struct omx_clap_instance *in = NULL;
    char why[OMX_CLAP_WHY_MAX];
    float hist[2][TOTAL], l[N], r[N], d[2][N], want[2][N], k = 1.0f;
    uint32_t fed = 0, lat = 0;
    uint64_t skipped = 0;
    int at = -1, fade_at = -1, b;

    setenv("FAKE_PROCESS_SLEEP", "1", 1);
    CHECK(open_ok(path, FAKE_PASSTHROUGH, &in), "@%.0f: open %s answering SLEEP", rate, FAKE_PASSTHROUGH);
    unsetenv("FAKE_PROCESS_SLEEP");
    if (!in)
        return;
    CHECK(omx_clap_host_activate(in, rate, BLOCK, why) == 0, "@%.0f: and activate it", rate);
    omx_clap_host_publish(in, pthread_self());
    lat = omx_clap_host_latency(in);
    in->sleep.quiet_min_frames = N;     // one silent block is the whole quiet period
    for (b = 0; b < 16; b++)
    {
        const int sounds = b < 8 || b >= 10;    // blocks 8 and 9 are silent: 8 is processed, 9 slept through

        if (b == 9)
            skipped = atomic_load(&in->sleep.skipped);
        if (b == 10)
        {
            CHECK(in->sleep.asleep && atomic_load(&in->sleep.skipped) == skipped + 1,
                  "@%.0f: one silent block (%d frames, under the latency of %u) put it to sleep and the next was slept through (asleep %d, %llu skipped)",
                  rate, N, lat, in->sleep.asleep, (unsigned long long)(atomic_load(&in->sleep.skipped) - skipped));
            omx_clap_host_bypass(in, 1);    // commanded on the block that wakes it
        }
        for (int i = 0; i < N; i++, k += sounds ? 1.0f : 0.0f)
        {
            hist[0][fed + (uint32_t)i] = l[i] = sounds ? k : 0.0f;
            hist[1][fed + (uint32_t)i] = r[i] = sounds ? -0.5f * k : 0.0f;
        }
        for (int c = 0; c < 2; c++)
            for (uint32_t i = 0; i < N; i++)
                d[c][i] = fed + i >= lat ? hist[c][fed + i - lat] : 0.0f;
        fed += N;
        if (b == 10)
        {
            omx_wetdry_xfade_block(want[0], l, d[0], N);    // the passthrough's output is the block itself
            omx_wetdry_xfade_block(want[1], r, d[1], N);
        }
        omx_clap_host_run(in, l, r, N);
        for (int i = 0; i < N; i++)
        {
            if (b == 10 && fade_at < 0 && (l[i] != want[0][i] || r[i] != want[1][i]))
                fade_at = i;
            if (b > 10 && at < 0 && (l[i] != d[0][i] || r[i] != d[1][i]))
                at = (b - 11) * N + i;
        }
    }
    CHECK(lat > N && lat < 5 * N, "@%.0f: the latency (%u frames) is longer than the quiet period and the sleep, and the bypassed blocks read past both", rate, lat);
    CHECK(fade_at < 0, "@%.0f: the bypass commanded on the waking block fades to the input %u frames earlier, the slept block's silence in it (first frame off %d)",
          rate, lat, fade_at);
    CHECK(at < 0, "@%.0f: the steady bypass after a sleep is the input %u frames earlier bit for bit, the slept block's silence in it (first frame off %d)",
          rate, lat, at);
    omx_clap_host_close(in);
}

static void t_sleep_bypass(const char *path)
{
    static const int rates[] = OMX_ORACLE_FULL_RATES_INIT;

    for (size_t r = 0; r < sizeof(rates) / sizeof(rates[0]); r++)
        sleep_bypass_checks(path, (double)rates[r]);
}

/*
 * Values set on a plugin whose sound is off (its bypass, #119) and faster than its blocks take them (#120). The plugin has to
 * hold every last value, an accepted one is never lost and none is refused for a full queue. The fixture's parameter 0
 * keeps whatever it was given.
 */
#define VALUE_PLUGIN "org.omx-clap-host.test.mono-stereo"

static void value_blocks(struct omx_clap_instance *in, int n)
{
    float l[BLOCK], r[BLOCK];

    while (n--)
    {
        for (int i = 0; i < BLOCK; i++)
            l[i] = 0.5f, r[i] = 0.25f;
        omx_clap_host_run(in, l, r, BLOCK);
    }
}

/* the blocks on a thread of their own, one a millisecond, and how many of them the plugin did not render */
struct value_cycles
{
    struct omx_clap_instance *in;
    _Atomic int stop;
    uint32_t blocks, dry;
};

static void *value_cycles_run(void *arg)
{
    struct value_cycles *c = arg;

    omx_clap_host_publish(c->in, pthread_self());
    while (!atomic_load(&c->stop))
    {
        value_blocks(c->in, 1);
        c->blocks++;
        c->dry += atomic_load(&c->in->stage.h.rendered_wet) == 0u;
        usleep(1000);
    }
    return NULL;
}

static double value_held(struct omx_clap_instance *in)
{
    double v = -1.0;

    return omx_clap_host_param_read(in, 0, &v) == 0 ? v : -1.0;
}

static double value_told(struct omx_clap_instance *in)
{
    double v = -1.0;

    return omx_clap_host_param_value(in, 0, &v) == 0 ? v : -1.0;
}

/* `n` writes, 1 to `n`: how many were refused */
static int value_writes(struct omx_clap_instance *in, int n)
{
    int refused = 0;

    for (int i = 1; i <= n; i++)
        refused += omx_clap_host_param_write(in, 0, (double)i) != 0;
    return refused;
}

static struct omx_clap_instance *value_open(const char *path, const char *scene)
{
    struct omx_clap_instance *in = NULL;

    CHECK(open_ok(path, VALUE_PLUGIN, &in) && activate(in), "%s: open and activate %s", scene, VALUE_PLUGIN);
    return in;
}

static void t_values_while_dry(const char *path)
{
    struct omx_clap_instance *in = value_open(path, "bypassed");
    uint32_t runs;
    int refused;

    if (!in)
        return;
    omx_clap_host_publish(in, pthread_self());
    value_blocks(in, 3);

    omx_clap_host_bypass(in, 1);
    value_blocks(in, 3);
    runs = atomic_load(&in->stage.h.runs);
    CHECK(omx_clap_host_param_write(in, 0, 77.0) == 0 && omx_clap_queue_pending(&in->stage.queue) == 0u && value_held(in) == 77.0,
          "bypassed: the plugin has a value the moment it is set, before any block (it has %g)", value_held(in));
    refused = value_writes(in, 1000);
    CHECK(refused == 0 && value_held(in) == 1000.0, "bypassed: 1000 values, none refused (%d) and the plugin has the last (%g)", refused, value_held(in));
    value_blocks(in, 3);
    CHECK(value_told(in) == 1000.0 && atomic_load(&in->stage.h.runs) == runs, "bypassed: the host tells it (%g) and the plugin was run for none of it (%u blocks)",
          value_told(in), atomic_load(&in->stage.h.runs) - runs);
    omx_clap_host_bypass(in, 0);
    value_blocks(in, 3);

    // the block that fades to the dry takes 64 of them; what is left is the tick's, or the bypass's end
    omx_clap_host_bypass(in, 1);
    refused = value_writes(in, 200);
    value_blocks(in, 1);
    omx_clap_host_tick(in);
    CHECK(refused == 0 && value_held(in) == 200.0, "fading: 200 values set before the block that fades, the last is there after one block and a tick (%g)", value_held(in));
    omx_clap_host_bypass(in, 0);
    value_blocks(in, 3);
    omx_clap_host_bypass(in, 1);
    refused = value_writes(in, 150);
    value_blocks(in, 1);
    omx_clap_host_bypass(in, 0);
    CHECK(refused == 0 && value_held(in) == 150.0, "fading: the bypass's end gives the plugin the last of 150 before it sounds (%g)", value_held(in));
    value_blocks(in, 3);

    // a playing plugin takes 64 a block: until the last is in, the host tells the last one set
    refused = value_writes(in, 100);
    value_blocks(in, 1);
    CHECK(refused == 0 && value_held(in) == 64.0 && value_told(in) == 100.0, "playing: 100 values and one block, the plugin has %g and the host tells %g",
          value_held(in), value_told(in));
    value_blocks(in, 1);
    CHECK(value_held(in) == 100.0 && value_told(in) == 100.0, "playing: a block later the plugin has the last (%g)", value_held(in));

    // no block comes at all: the queue holds 256, and the values past them reach the plugin all the same
    refused = value_writes(in, 1000);
    omx_clap_host_settle(in, SETTLE_US);
    CHECK(refused == 0 && value_held(in) == 1000.0, "no block runs: 1000 values, none refused (%d) and the plugin has the last (%g)", refused, value_held(in));
    omx_clap_host_close(in);
}

/* the settle's end is the end of the block that took the value: a plugin that is 20 ms in its block has it in the read
 * after the settle (#91) */
static void t_settle_ends_with_the_block(const char *path)
{
    struct value_cycles c = { NULL, 0, 0, 0 };
    pthread_t t;
    double t0;
    int old = 0;

    setenv("FAKE_SLOW_PROCESS_MS", "20", 1);
    c.in = value_open(path, "settle");
    if (!c.in)
    {
        unsetenv("FAKE_SLOW_PROCESS_MS");
        return;
    }
    pthread_create(&t, NULL, value_cycles_run, &c);
    for (t0 = now_ms(); atomic_load(&c.in->stage.h.runs) < 1u && now_ms() - t0 < 5000.0;)
        usleep(1000);
    for (int i = 1; i <= 10; i++)
    {
        CHECK(omx_clap_host_param_write(c.in, 0, (double)i) == 0, "settle: %d is written", i);
        omx_clap_host_settle(c.in, 2000000u);
        old += value_held(c.in) != (double)i;
    }
    t0 = now_ms() - t0;
    atomic_store(&c.stop, 1);
    pthread_join(t, NULL);
    unsetenv("FAKE_SLOW_PROCESS_MS");       // the plugin reads it at every block
    CHECK(old == 0, "settle: 10 values into a plugin 20 ms in each block, the read after the settle was an old one %d times (%.0f ms, %u blocks)", old, t0, c.blocks);
    omx_clap_host_close(c.in);
}

/* the table of a plugin's properties at load: each property read once, whatever their number, and a table that breaks a
 * rule read as none, with the rule. The property at fault is the last and its twin the first, so only a look at every pair
 * finds the two */
static void t_properties_at_load(const char *path)
{
    static const struct
    {
        const char *arm, *rule;
    } broken[] = { { "same-id", "P1: two" }, { "same-symbol", "P1: two" }, { "no-info", "P1: a property" }, { "symbol", "P2" }, { "kind", "P3" }, { "flag", "P3" } };
    char log[] = "/tmp/clap-host-test-properties.XXXXXX", line[128];
    const int fd = mkstemp(log);
    struct omx_clap_instance *in = NULL;
    unsigned reads = 0;
    size_t k;
    FILE *f;

    CHECK(fd >= 0, "properties at load: a log");
    if (fd < 0)
        return;
    close(fd);
    setenv("FAKE_LOG", log, 1);
    setenv("FAKE_PROPERTIES", "good", 1);
    if (open_ok(path, FAKE_PASSTHROUGH, &in) && in)
    {
        CHECK(in->n_properties == 4 && !in->properties_why[0], "properties at load: the four are presented (%u, %s)", in->n_properties, in->properties_why);
        omx_clap_host_close(in);
    }
    if ((f = fopen(log, "r")))
    {
        while (fgets(line, sizeof(line), f))
            reads += strstr(line, " property_info ") != NULL;
        fclose(f);
    }
    CHECK(reads == 4, "properties at load: the plugin is asked for each property once (%u reads of 4)", reads);
    for (k = 0; k < sizeof(broken) / sizeof(*broken); k++)
    {
        setenv("FAKE_PROPERTIES", broken[k].arm, 1);
        in = NULL;
        CHECK(open_ok(path, FAKE_PASSTHROUGH, &in) && in, "properties at load: %s opens", broken[k].arm);
        if (!in)
            continue;
        CHECK(in->n_properties == 0 && !strncmp(in->properties_why, broken[k].rule, strlen(broken[k].rule)),
              "properties at load: %s is refused by its rule (%u, \"%s\")", broken[k].arm, in->n_properties, in->properties_why);
        omx_clap_host_close(in);
    }
    unsetenv("FAKE_PROPERTIES");
    unsetenv("FAKE_LOG");
    unlink(log);
}

/* a property set on a bypassed plugin: more sets than the ring holds, and the plugin has the last with no block between */
static void t_properties_while_dry(const char *path)
{
    struct omx_clap_instance *in = NULL;
    char why[OMX_CLAP_WHY_MAX] = "", label[OMX_CLAP_PROPERTY_VALUE_MAX] = "", got[OMX_CLAP_PROPERTY_VALUE_MAX] = "";
    int refused = 0;

    CHECK(open_ok(path, "org.omx-clap-host.test.passthrough", &in) && activate(in), "bypassed properties: open and activate");
    if (!in)
        return;
    omx_clap_host_publish(in, pthread_self());
    value_blocks(in, 3);
    omx_clap_host_bypass(in, 1);
    CHECK(omx_clap_host_property_set(in, 9002, "before the fade", why) == 0, "bypassed properties: one set before the block that fades (%s)", why);
    value_blocks(in, 3);
    for (int i = 0; i < 40; i++)
    {
        memset(label, 'a' + i % 26, sizeof(label) - 1u);
        snprintf(label, sizeof(label), "%d", i);
        label[strlen(label)] = '-';     // the whole length, so the ring is full after a few
        refused += omx_clap_host_property_set(in, 9002, label, why) != 0;
    }
    CHECK(refused == 0 && omx_clap_host_property_get(in, 9002, got, sizeof(got)) == (int32_t)strlen(label) && strcmp(got, label) == 0,
          "bypassed properties: 40 long sets, none refused (%d) and the plugin has the last (\"%.12s\")", refused, got);
    omx_clap_host_bypass(in, 0);
    value_blocks(in, 3);
    CHECK(omx_clap_host_property_get(in, 9002, got, sizeof(got)) > 0 && strcmp(got, label) == 0, "bypassed properties: and keeps it when it is engaged again");
    omx_clap_host_close(in);
}

/* the same with the blocks running: the values wait for room in the queue, and the plugin is never held out of a block */
static void t_values_while_playing(const char *path)
{
    struct value_cycles c = { value_open(path, "playing"), 0, 0, 0 };
    pthread_t t;
    double t0;
    int refused, settled = 0;

    if (!c.in)
        return;
    pthread_create(&t, NULL, value_cycles_run, &c);
    for (t0 = now_ms(); atomic_load(&c.in->stage.h.runs) < 3u && now_ms() - t0 < 5000.0;)
        usleep(1000);
    refused = value_writes(c.in, 2000);
    omx_clap_host_settle(c.in, 1000000u);
    settled = value_held(c.in) == 2000.0;
    atomic_store(&c.stop, 1);
    pthread_join(t, NULL);
    CHECK(refused == 0 && settled, "playing: 2000 values as fast as they can be written, none refused (%d) and the plugin has the last (%g)", refused, value_held(c.in));
    CHECK(c.dry == 0u, "playing: the plugin rendered every one of the %u blocks meanwhile (%u it did not)", c.blocks, c.dry);
    omx_clap_host_close(c.in);
}

/*
 * The bounce at the limits: 64 auxiliary inputs and 64 auxiliary outputs of 64 channels each, activated at blocks of
 * 4096 frames, map one silence block, one scratch block per auxiliary output channel and the four legs, once, at
 * activation; 64 blocks then run with no allocation anywhere in the process. The counter's witness: an open, which
 * allocates inside the shared library, is counted.
 */
static void t_bounce_at_limits(const char *path)
{
    enum { MAX_BLOCK = 4096 };
    struct omx_clap_instance *in = NULL;
    char why[OMX_CLAP_WHY_MAX];
    static float in_l[BLOCK], in_r[BLOCK], out_l[BLOCK], out_r[BLOCK];
    const float *inputs[2] = { in_l, in_r };
    float *outputs[2] = { out_l, out_r };
    unsigned before;
    uint32_t b;

    before = g_allocs;
    g_count_allocs = 1;
    open_ok(path, FAKE_AUX_MAX, &in);
    g_count_allocs = 0;
    CHECK(in != NULL, "open %s", FAKE_AUX_MAX);
    CHECK(g_allocs > before, "the counter sees the shared library's allocations (%u in the open)", g_allocs - before);
    if (!in)
        return;
    CHECK(in->aux_inputs == OMX_HOSTED_STAGE_AUX_INPUTS && in->aux_outputs == OMX_HOSTED_STAGE_AUX_OUTPUTS && in->aux_in[63].channels == 64 &&
              in->aux_out[63].channels == 64 && in->aux_out_base[63] == 63 * 64,
          "64 auxiliary inputs and 64 auxiliary outputs of 64 channels each");
    CHECK(omx_clap_host_activate(in, SAMPLE_RATE, MAX_BLOCK, why) == 0, "activate at blocks of %u frames (%s)", MAX_BLOCK, why);
    CHECK(in->bounce_blocks == 4 + 1 + 64 * 64, "the bounce: the legs, the silence and 4096 scratch blocks (%u)", in->bounce_blocks);
    CHECK(in->bounce_map_len >= (size_t)in->bounce_blocks * MAX_BLOCK * sizeof(float), "and its mapping holds them (%zu bytes)", in->bounce_map_len);
    CHECK(in->stage.aout[64].channel_count == 64 && in->stage.aout[64].data32[63] == in->stage.aux_scratch[64 * 64 - 1] &&
              (const uint8_t *)in->stage.aout[64].data32[63] > (const uint8_t *)in->bounce_map &&
              (const uint8_t *)(in->stage.aout[64].data32[63] + MAX_BLOCK) <= (const uint8_t *)in->bounce_map + in->bounce_map_len,
          "the last output's last channel writes its own block inside the mapping");
    omx_clap_host_publish(in, pthread_self());
    memset(in_l, 0, sizeof(in_l));
    memset(in_r, 0, sizeof(in_r));
    before = g_allocs;
    g_count_allocs = 1;
    for (b = 0; b < 64; b++)
        omx_clap_run_io(&in->stage, inputs, outputs, BLOCK);
    g_count_allocs = 0;
    CHECK(g_allocs == before, "64 blocks at the limits allocate nothing (%u)", g_allocs - before);
    CHECK(atomic_load(&in->stage.h.runs) == 64 && atomic_load(&in->stage.process_errors) == 0, "and every block ran the plugin (%u runs)",
          atomic_load(&in->stage.h.runs));
    omx_clap_host_close(in);
}

/* `blocks` blocks in place on the legs, each refilled with `l` and `r` constant first */
static void run_constant(struct omx_clap_instance *in, float *l, float *r, float lv, float rv, int blocks)
{
    for (int b = 0; b < blocks; b++)
    {
        for (int i = 0; i < BLOCK; i++)
            l[i] = lv, r[i] = rv;
        omx_clap_host_run(in, l, r, BLOCK);
    }
}

static int legs_are(const float *l, const float *r, float lv, float rv)
{
    for (int i = 0; i < BLOCK; i++)
        if (l[i] != lv || r[i] != rv)
            return 0;
    return 1;
}

/* one request for a main port of `channels`, of `type` (a CLAP_PORT_* id, or NULL) with its `details` */
/* clap.audio-ports-config's rescan called off the main thread */
static void *rescan_from_thread(void *arg)
{
    struct omx_clap_instance *in = arg;
    const clap_host_audio_ports_config_t *host_configs = in->host.get_extension(&in->host, CLAP_EXT_AUDIO_PORTS_CONFIG);

    if (host_configs)
        host_configs->rescan(&in->host);
    return NULL;
}

static clap_audio_port_configuration_request_t main_request(bool is_input, uint32_t channels, const char *type, const void *details)
{
    clap_audio_port_configuration_request_t r;

    memset(&r, 0, sizeof(r));
    r.is_input = is_input;
    r.port_index = 0;
    r.channel_count = channels;
    r.port_type = type;
    r.port_details = details;
    return r;
}

/* open `id` with the fake's environment knob `knob` set (NULL: none), the knob unset again after the create read it */
static int open_with(const char *path, const char *id, const char *knob, struct omx_clap_instance **in)
{
    int ok;

    if (knob)
        setenv(knob, "1", 1);
    ok = open_ok(path, id, in);
    if (knob)
        unsetenv(knob);
    return ok;
}

/*
 * omx_clap_host_request_layout asks an inactive plugin for the carrier's layout: configurable-audio-ports first, then
 * the audio-ports-config list, then OMX_CLAP_LAYOUT_DECLARED (the declared layout stands); after an applied request
 * the description is read again, and its refusals refuse the request. A plugin's is_channel_mask_supported or
 * is_config_supported refusing the carrier's surround mask or ambisonic configuration is -1 with its code; an active
 * instance is -1 with nothing applied.
 */
static void t_request_layout(const char *path)
{
    static const uint8_t five_one[6] = { CLAP_SURROUND_FL, CLAP_SURROUND_FR, CLAP_SURROUND_FC, CLAP_SURROUND_LFE, CLAP_SURROUND_SL,
                                         CLAP_SURROUND_SR };
    static const uint8_t six_zero[6] = { CLAP_SURROUND_FL, CLAP_SURROUND_FR, CLAP_SURROUND_FC, CLAP_SURROUND_BC, CLAP_SURROUND_SL,
                                         CLAP_SURROUND_SR };
    static const uint8_t unknown_id[6] = { CLAP_SURROUND_FL, CLAP_SURROUND_FR, CLAP_SURROUND_FC, CLAP_SURROUND_LFE, CLAP_SURROUND_SL, 25 };
    const clap_ambisonic_config_t fuma = { CLAP_AMBISONIC_ORDERING_FUMA, CLAP_AMBISONIC_NORMALIZATION_MAXN };
    const clap_ambisonic_config_t ambix = { CLAP_AMBISONIC_ORDERING_ACN, CLAP_AMBISONIC_NORMALIZATION_SN3D };
    struct omx_clap_instance *in = NULL;
    clap_audio_port_configuration_request_t reqs[2] = { 0 };
    char why[OMX_CLAP_WHY_MAX];
    int ret;

    CHECK(omx_clap_host_request_layout(NULL, reqs, 0, why) == -1, "request_layout: no instance is -1");
    CHECK(open_ok(path, FAKE_CONFIGS, &in), "open %s", FAKE_CONFIGS);
    if (in)
    {
        strcpy(why, "untouched");
        CHECK(omx_clap_host_request_layout(in, NULL, 1, why) == -1 && why[0] == '\0' && in->in_channels == 1,
              "request_layout: requests counted but none given is -1, why emptied, nothing applied");
        omx_clap_host_close(in);
        in = NULL;
    }

    // audio-ports-config: the stereo pair selected, a layout no config offers left as it is
    CHECK(open_ok(path, FAKE_CONFIGS, &in) && in->in_channels == 1 && in->channels == 2, "%s opens as it declares: one channel in, two out",
          FAKE_CONFIGS);
    if (in)
    {
        reqs[0] = main_request(true, 2, CLAP_PORT_STEREO, NULL);
        reqs[1] = main_request(false, 2, CLAP_PORT_STEREO, NULL);
        ret = omx_clap_host_request_layout(in, reqs, 2, why);
        CHECK(ret == 0 && in->in_channels == 2 && in->main_in.channels == 2 && in->channels == 2,
              "%s: a stereo pair asked, config 2 selected and the description read again (%d, %u in)", FAKE_CONFIGS, ret, in->in_channels);
        CHECK(strcmp(in->main_in.name, "in 0 config 2") == 0 && in->main_in.kind == OMX_CLAP_PORT_STEREO,
              "%s: the main input is the selected config's (\"%s\")", FAKE_CONFIGS, in->main_in.name);
        reqs[0] = main_request(true, 6, CLAP_PORT_SURROUND, five_one);
        ret = omx_clap_host_request_layout(in, reqs, 1, why);
        CHECK(ret == OMX_CLAP_LAYOUT_DECLARED && in->in_channels == 2 && in->channels == 2 && strcmp(in->main_in.name, "in 0 config 2") == 0,
              "%s: a 5.1 input no config offers is DECLARED, the description as it was (%d, %u in)", FAKE_CONFIGS, ret, in->in_channels);
        reqs[0] = main_request(true, 1, CLAP_PORT_MONO, NULL);
        reqs[1] = main_request(false, 1, CLAP_PORT_MONO, NULL);
        ret = omx_clap_host_request_layout(in, reqs, 2, why);
        CHECK(ret == OMX_CLAP_LAYOUT_DECLARED && in->in_channels == 2 && in->channels == 2,
              "%s: a mono pair, which no config offers, is DECLARED (%d)", FAKE_CONFIGS, ret);
        omx_clap_host_close(in);
        in = NULL;
    }

    // audio-ports-config's host half (#263): the plugin's rescan (its configuration list changed) is reported as a ports
    // rescan while the plugin is inactive, when the list is what the next request_layout chooses from, and dropped
    // while it is active, where the configuration in use stands
    CHECK(open_with(path, FAKE_CONFIGS, "FAKE_CONFIGS_RESCAN", &in), "%s opens, its deactivate changing its configuration list", FAKE_CONFIGS);
    if (in)
    {
        const clap_host_audio_ports_config_t *host_configs = in->host.get_extension(&in->host, CLAP_EXT_AUDIO_PORTS_CONFIG);
        uint32_t violations;
        pthread_t other;

        CHECK(host_configs != NULL && host_configs->rescan != NULL, "the host offers clap.audio-ports-config, its rescan");
        reqs[0] = main_request(true, 2, CLAP_PORT_STEREO, NULL);
        reqs[1] = main_request(false, 2, CLAP_PORT_STEREO, NULL);
        ret = omx_clap_host_request_layout(in, reqs, 2, why);
        CHECK(ret == 0 && strcmp(in->main_in.name, "in 0 config 2") == 0, "%s: config 2 selected before the list changes (%d, \"%s\")",
              FAKE_CONFIGS, ret, in->main_in.name);
        reqs[0] = main_request(true, 1, CLAP_PORT_MONO, NULL);
        reqs[1] = main_request(false, 1, CLAP_PORT_MONO, NULL);
        ret = omx_clap_host_request_layout(in, reqs, 2, why);
        CHECK(ret == OMX_CLAP_LAYOUT_DECLARED && strcmp(in->main_in.name, "in 0 config 2") == 0,
              "%s: a mono pair is DECLARED, no config offers it yet (%d)", FAKE_CONFIGS, ret);
        CHECK(omx_clap_host_activate(in, SAMPLE_RATE, BLOCK, why) == 0, "%s activates on config 2 (%s)", FAKE_CONFIGS, why);
        CHECK(omx_clap_host_tick(in) == 0 && omx_clap_host_ports_rescanned(in) == 0, "%s: no rescan before the plugin says so", FAKE_CONFIGS);
        if (host_configs)
        {
            host_configs->rescan(&in->host);
            CHECK(omx_clap_host_tick(in) == 0 && in->active && omx_clap_host_ports_rescanned(in) == 0,
                  "%s: audio-ports-config.rescan while active is dropped: no report, no restart, the configuration in use stands", FAKE_CONFIGS);
        }
        CHECK(omx_clap_host_restart(in) == 0 && in->active,
              "%s: a restart whose deactivate calls audio-ports-config.rescan (the plugin still active in that call) restarts plainly", FAKE_CONFIGS);
        CHECK(omx_clap_host_tick(in) == 0 && omx_clap_host_ports_rescanned(in) == 0, "%s: and nothing is reported", FAKE_CONFIGS);
        omx_clap_host_deactivate(in);
        if (host_configs)
        {
            host_configs->rescan(&in->host);
            CHECK(omx_clap_host_tick(in) == 0 && omx_clap_host_ports_rescanned(in) == 1 && omx_clap_host_ports_rescanned(in) == 0,
                  "%s: audio-ports-config.rescan while inactive is reported once as a ports rescan, no restart", FAKE_CONFIGS);
        }
        ret = omx_clap_host_request_layout(in, reqs, 2, why);
        CHECK(ret == 0 && in->in_channels == 1 && in->channels == 1 && strcmp(in->main_in.name, "in 0 config 3") == 0,
              "%s: the mono pair asked again is chosen from the new list: config 3 (%d, \"%s\", %u in, %u out)", FAKE_CONFIGS, ret,
              in->main_in.name, in->in_channels, in->channels);
        reqs[0] = main_request(true, 2, CLAP_PORT_STEREO, NULL);
        reqs[1] = main_request(false, 2, CLAP_PORT_STEREO, NULL);
        ret = omx_clap_host_request_layout(in, reqs, 2, why);
        CHECK(ret == OMX_CLAP_LAYOUT_DECLARED && strcmp(in->main_in.name, "in 0 config 3") == 0,
              "%s: the stereo pair is DECLARED now, config 2 left the list (%d, \"%s\")", FAKE_CONFIGS, ret, in->main_in.name);
        CHECK(omx_clap_host_activate(in, SAMPLE_RATE, BLOCK, why) == 0, "%s activates on config 3 (%s)", FAKE_CONFIGS, why);
        omx_clap_host_deactivate(in);
        // from another thread: dropped and counted, as every main-thread host call is
        violations = atomic_load(&in->thread_violations);
        if (host_configs && pthread_create(&other, NULL, rescan_from_thread, in) == 0)
        {
            pthread_join(other, NULL);
            CHECK(omx_clap_host_tick(in) == 0 && omx_clap_host_ports_rescanned(in) == 0 && atomic_load(&in->thread_violations) == violations + 1,
                  "%s: audio-ports-config.rescan from another thread is dropped and counted a thread violation (%u)", FAKE_CONFIGS,
                  atomic_load(&in->thread_violations) - violations);
        }
        omx_clap_host_close(in);
        in = NULL;
    }

    // a config naming no port type: a stereo request of two channels matches it
    CHECK(open_with(path, FAKE_CONFIGS, "FAKE_CONFIGS_UNTYPED", &in), "%s opens, its configs naming no port type", FAKE_CONFIGS);
    if (in)
    {
        reqs[0] = main_request(true, 2, CLAP_PORT_STEREO, NULL);
        reqs[1] = main_request(false, 2, CLAP_PORT_STEREO, NULL);
        ret = omx_clap_host_request_layout(in, reqs, 2, why);
        CHECK(ret == 0 && in->in_channels == 2 && strcmp(in->main_in.name, "in 0 config 2") == 0,
              "%s: an untyped config of two channels matches a stereo request (%d, \"%s\")", FAKE_CONFIGS, ret, in->main_in.name);
        reqs[0] = main_request(true, 2, CLAP_PORT_SURROUND, NULL);
        reqs[1] = main_request(false, 2, CLAP_PORT_SURROUND, NULL);
        ret = omx_clap_host_request_layout(in, reqs, 2, why);
        CHECK(ret == OMX_CLAP_LAYOUT_DECLARED, "%s: but not a surround request of two (%d)", FAKE_CONFIGS, ret);
        omx_clap_host_close(in);
        in = NULL;
    }

    // a config carrying a side chain beside its main input matches a mains-only request by its mains; the side chain is
    // described after, when the description is read again
    CHECK(open_with(path, FAKE_CONFIGS, "FAKE_CONFIGS_SIDE", &in), "%s opens, its configs carrying a side chain", FAKE_CONFIGS);
    if (in)
    {
        reqs[0] = main_request(true, 2, CLAP_PORT_STEREO, NULL);
        reqs[1] = main_request(false, 2, CLAP_PORT_STEREO, NULL);
        ret = omx_clap_host_request_layout(in, reqs, 2, why);
        CHECK(ret == 0 && in->in_channels == 2 && strcmp(in->main_in.name, "in 0 config 2") == 0,
              "%s: a config with a side chain matches the mains-only request by its mains (%d, \"%s\")", FAKE_CONFIGS, ret, in->main_in.name);
        CHECK(in->aux_inputs == 1 && in->aux_in[0].channels == 1, "%s: and its side chain is described after (%u aux in)", FAKE_CONFIGS,
              in->aux_inputs);
        omx_clap_host_close(in);
        in = NULL;
    }

    // a side not asked takes a config with no main there, and a side asked never takes one: a source's output-only
    // request matches no config carrying a main input, and the source config, flagging no main input, matches no
    // request with one, its stale input fields (one channel, mono) notwithstanding
    CHECK(open_ok(path, FAKE_CONFIGS, &in), "open %s", FAKE_CONFIGS);
    if (in)
    {
        reqs[0] = main_request(false, 2, CLAP_PORT_STEREO, NULL);
        ret = omx_clap_host_request_layout(in, reqs, 1, why);
        CHECK(ret == OMX_CLAP_LAYOUT_DECLARED && in->in_channels == 1,
              "%s: an output-only request matches no config with a main input: DECLARED (%d, %u in)", FAKE_CONFIGS, ret, in->in_channels);
        omx_clap_host_close(in);
        in = NULL;
    }
    CHECK(open_with(path, FAKE_CONFIGS, "FAKE_CONFIGS_NO_MAIN_IN", &in), "%s opens, its config 1 a source", FAKE_CONFIGS);
    if (in)
    {
        reqs[0] = main_request(true, 1, CLAP_PORT_MONO, NULL);
        reqs[1] = main_request(false, 2, CLAP_PORT_STEREO, NULL);
        ret = omx_clap_host_request_layout(in, reqs, 2, why);
        CHECK(ret == OMX_CLAP_LAYOUT_DECLARED && in->in_channels == 1 && strcmp(in->main_in.name, "in 0") == 0,
              "%s: a mono input asked never takes the source config flagging no main input: DECLARED (%d, \"%s\")", FAKE_CONFIGS, ret,
              in->main_in.name);
        reqs[0] = main_request(false, 2, CLAP_PORT_STEREO, NULL);
        ret = omx_clap_host_request_layout(in, reqs, 1, why);
        CHECK(ret == 0 && in->in_channels == 0 && strcmp(in->main_out.name, "out 0 config 1") == 0,
              "%s: the output-only request selects the source config (%d, %u in, \"%s\")", FAKE_CONFIGS, ret, in->in_channels,
              in->main_out.name);
        omx_clap_host_close(in);
        in = NULL;
    }

    // a refused request still reads the description again: a plugin whose deactivate switched it to the stereo pair
    // (a restart answered RESCANNED, the report taken) asked for a map it cannot name is -1 with the map's code, and
    // the description is the new one, never the old one left to activate on
    CHECK(open_with(path, FAKE_CONFIGS, "FAKE_SWITCH_ON_DEACTIVATE", &in), "%s opens, switching to config 2 in every deactivate",
          FAKE_CONFIGS);
    if (in)
    {
        static const uint8_t past_tsr[2] = { CLAP_SURROUND_FL, 25 };

        CHECK(omx_clap_host_activate(in, SAMPLE_RATE, BLOCK, why) == 0 && in->in_channels == 1, "%s activates, one channel in (%s)",
              FAKE_CONFIGS, why);
        CHECK(omx_clap_host_restart(in) == OMX_CLAP_RESTART_RESCANNED && omx_clap_host_ports_rescanned(in) == 1,
              "%s: its restart stops on the rescan, reported", FAKE_CONFIGS);
        reqs[0] = main_request(true, 2, CLAP_PORT_SURROUND, past_tsr);
        ret = omx_clap_host_request_layout(in, reqs, 1, why);
        CHECK(ret == -1 && strcmp(why, CLAP_HOST_CODE_CHANNEL_MAP_UNKNOWN) == 0, "%s: a map past TSR is refused with its code (%d, %s)",
              FAKE_CONFIGS, ret, why);
        CHECK(in->in_channels == 2 && in->main_in.channels == 2 && strcmp(in->main_in.name, "in 0 config 2") == 0,
              "%s: and the description is read again all the same: the stereo pair (%u in, \"%s\")", FAKE_CONFIGS, in->in_channels,
              in->main_in.name);
        omx_clap_host_close(in);
        in = NULL;
    }

    // a rate change whose deactivate raised a rescan stops there as a restart does: inactive, reported once, and the
    // caller re-describes and activates at the new rate
    CHECK(open_with(path, FAKE_CONFIGS, "FAKE_SWITCH_ON_DEACTIVATE", &in), "%s opens for a rate change", FAKE_CONFIGS);
    if (in)
    {
        CHECK(omx_clap_host_activate(in, SAMPLE_RATE, BLOCK, why) == 0, "%s activates (%s)", FAKE_CONFIGS, why);
        ret = omx_clap_host_set_rate(in, 2 * SAMPLE_RATE, BLOCK, why);
        CHECK(ret == OMX_CLAP_RESTART_RESCANNED && !in->active && in->in_channels == 1,
              "%s: a rate change whose deactivate rescanned answers RESCANNED, inactive, the description not yet read (%d)", FAKE_CONFIGS,
              ret);
        CHECK(omx_clap_host_ports_rescanned(in) == 1 && omx_clap_host_ports_rescanned(in) == 0, "%s: the rescan is reported once",
              FAKE_CONFIGS);
        CHECK(omx_clap_host_request_layout(in, NULL, 0, why) >= 0 && in->in_channels == 2
                  && omx_clap_host_activate(in, 2 * SAMPLE_RATE, BLOCK, why) == 0 && in->rate == 2 * SAMPLE_RATE,
              "%s: re-described, the stereo pair activates at the new rate (%s)", FAKE_CONFIGS, why);
        omx_clap_host_close(in);
        in = NULL;
    }

    // a match select refuses is passed over: the next matching config is selected
    CHECK(open_with(path, FAKE_CONFIGS, "FAKE_CONFIGS_TWIN", &in), "%s opens with a second stereo config, select refusing the first",
          FAKE_CONFIGS);
    if (in)
    {
        reqs[0] = main_request(true, 2, CLAP_PORT_STEREO, NULL);
        reqs[1] = main_request(false, 2, CLAP_PORT_STEREO, NULL);
        ret = omx_clap_host_request_layout(in, reqs, 2, why);
        CHECK(ret == 0 && in->in_channels == 2 && strcmp(in->main_in.name, "in 0 config 3") == 0,
              "%s: config 2's select refused, config 3 is selected (%d, \"%s\")", FAKE_CONFIGS, ret, in->main_in.name);
        omx_clap_host_close(in);
        in = NULL;
    }

    // configurable-audio-ports: applied
    CHECK(open_ok(path, FAKE_CONFIGURABLE, &in) && in->in_channels == 2, "%s opens: a stereo pair", FAKE_CONFIGURABLE);
    if (in)
    {
        reqs[0] = main_request(true, 1, CLAP_PORT_MONO, NULL);
        reqs[1] = main_request(false, 2, CLAP_PORT_STEREO, NULL);
        ret = omx_clap_host_request_layout(in, reqs, 2, why);
        CHECK(ret == 0 && in->main_in.channels == 1 && in->in_channels == 1 && in->main_out.channels == 2
                  && strcmp(in->main_in.name, "in 0 configured") == 0,
              "%s: one in, two out asked and applied, the description read again (%d, %u in, \"%s\")", FAKE_CONFIGURABLE, ret,
              in->main_in.channels, in->main_in.name);
        omx_clap_host_close(in);
        in = NULL;
    }

    // a plugin offering both: configurable-audio-ports is asked first
    CHECK(open_with(path, FAKE_CONFIGS, "FAKE_CONFIGURABLE_TOO", &in), "%s opens offering configurable-audio-ports too", FAKE_CONFIGS);
    if (in)
    {
        reqs[0] = main_request(true, 2, CLAP_PORT_STEREO, NULL);
        reqs[1] = main_request(false, 2, CLAP_PORT_STEREO, NULL);
        ret = omx_clap_host_request_layout(in, reqs, 2, why);
        CHECK(ret == 0 && in->in_channels == 2 && strcmp(in->main_in.name, "in 0 configured") == 0,
              "%s: offering both, the request is applied through configurable-audio-ports, not a config (%d, \"%s\")", FAKE_CONFIGS, ret,
              in->main_in.name);
        omx_clap_host_close(in);
        in = NULL;
    }

    // apply_configuration answering false after can_apply_configuration said it could
    CHECK(open_with(path, FAKE_CONFIGURABLE, "FAKE_APPLY_FAILS", &in), "%s opens, its apply answering false", FAKE_CONFIGURABLE);
    if (in)
    {
        reqs[0] = main_request(true, 1, CLAP_PORT_MONO, NULL);
        reqs[1] = main_request(false, 2, CLAP_PORT_STEREO, NULL);
        ret = omx_clap_host_request_layout(in, reqs, 2, why);
        CHECK(ret == OMX_CLAP_LAYOUT_DECLARED && in->main_in.channels == 2 && strcmp(in->main_in.name, "in 0") == 0,
              "%s: apply_configuration false and no config list to fall back to is DECLARED, the declared pair stands (%d, %u in)", FAKE_CONFIGURABLE, ret, in->main_in.channels);
        omx_clap_host_close(in);
        in = NULL;
    }

    // offering both, apply_configuration refusing: the config list is asked before DECLARED, and its match selected
    setenv("FAKE_APPLY_FAILS", "1", 1);
    CHECK(open_with(path, FAKE_CONFIGS, "FAKE_CONFIGURABLE_TOO", &in), "%s opens offering both, its apply answering false", FAKE_CONFIGS);
    unsetenv("FAKE_APPLY_FAILS");
    if (in)
    {
        reqs[0] = main_request(true, 2, CLAP_PORT_STEREO, NULL);
        reqs[1] = main_request(false, 2, CLAP_PORT_STEREO, NULL);
        ret = omx_clap_host_request_layout(in, reqs, 2, why);
        CHECK(ret == 0 && in->in_channels == 2 && strcmp(in->main_in.name, "in 0 config 2") == 0,
              "%s: apply refused, the request falls back to the config list and config 2 is selected (%d, \"%s\")", FAKE_CONFIGS, ret,
              in->main_in.name);
        omx_clap_host_close(in);
        in = NULL;
    }

    // applied, but the layout read again is one open refuses: refused with its code, and the instance cannot activate
    CHECK(open_with(path, FAKE_CONFIGURABLE, "FAKE_CONFIGURABLE_ANY", &in), "%s opens, applying any width", FAKE_CONFIGURABLE);
    if (in)
    {
        reqs[0] = main_request(true, 65, NULL, NULL);
        reqs[1] = main_request(false, 65, NULL, NULL);
        ret = omx_clap_host_request_layout(in, reqs, 2, why);
        CHECK(ret == -1 && strcmp(why, "hosting.topology.port-too-wide") == 0,
              "%s: 65 channels applied, the description read again refuses it port-too-wide (%d, %s)", FAKE_CONFIGURABLE, ret, why);
        ret = omx_clap_host_activate(in, SAMPLE_RATE, BLOCK, why);
        CHECK(ret == -1 && strcmp(why, "hosting.topology.no-audio-output") == 0 && in->main_out.channels == 0,
              "%s: and an instance left with no description does not activate (%d, %s)", FAKE_CONFIGURABLE, ret, why);
        omx_clap_host_close(in);
        in = NULL;
    }

    // no layout extension at all
    CHECK(open_ok(path, FAKE_WIDE, &in), "open %s", FAKE_WIDE);
    if (in)
    {
        reqs[0] = main_request(true, 2, CLAP_PORT_STEREO, NULL);
        reqs[1] = main_request(false, 2, CLAP_PORT_STEREO, NULL);
        ret = omx_clap_host_request_layout(in, reqs, 2, why);
        CHECK(ret == OMX_CLAP_LAYOUT_DECLARED && in->in_channels == 6 && in->channels == 6,
              "%s: no layout extension, DECLARED and its six channels stand (%d)", FAKE_WIDE, ret);
        omx_clap_host_close(in);
        in = NULL;
    }

    // the carrier's surround mask, asked of clap.surround
    CHECK(open_ok(path, FAKE_SURROUND_REFUSES, &in), "open %s", FAKE_SURROUND_REFUSES);
    if (in)
    {
        reqs[0] = main_request(true, 6, CLAP_PORT_SURROUND, five_one);
        reqs[1] = main_request(false, 6, CLAP_PORT_SURROUND, five_one);
        ret = omx_clap_host_request_layout(in, reqs, 2, why);
        CHECK(ret == -1 && strcmp(why, "hosting.topology.channel-map-unknown") == 0,
              "%s: the 5.1 mask it does not support refused channel-map-unknown (%d, %s)", FAKE_SURROUND_REFUSES, ret, why);
        CHECK(in->main_in.map[3] == CLAP_SURROUND_BC, "%s: and the description is its own 6.0 one", FAKE_SURROUND_REFUSES);
        reqs[0] = main_request(true, 6, CLAP_PORT_SURROUND, six_zero);
        reqs[1] = main_request(false, 6, CLAP_PORT_SURROUND, six_zero);
        ret = omx_clap_host_request_layout(in, reqs, 2, why);
        CHECK(ret == OMX_CLAP_LAYOUT_DECLARED, "%s: its own 6.0 mask is supported, and with no layout extension DECLARED (%d)",
              FAKE_SURROUND_REFUSES, ret);
        reqs[0] = main_request(true, 6, CLAP_PORT_SURROUND, unknown_id);
        ret = omx_clap_host_request_layout(in, reqs, 1, why);
        CHECK(ret == -1 && strcmp(why, CLAP_HOST_CODE_CHANNEL_MAP_UNKNOWN) == 0, "%s: a carrier's map naming id 25 is refused (%d, %s)",
              FAKE_SURROUND_REFUSES, ret, why);
        omx_clap_host_close(in);
        in = NULL;
    }

    // the carrier's ambisonic configuration, asked of clap.ambisonic
    CHECK(open_ok(path, FAKE_AMBISONIC, &in), "open %s", FAKE_AMBISONIC);
    if (in)
    {
        reqs[0] = main_request(true, 4, CLAP_PORT_AMBISONIC, &fuma);
        reqs[1] = main_request(false, 4, CLAP_PORT_AMBISONIC, &fuma);
        ret = omx_clap_host_request_layout(in, reqs, 2, why);
        CHECK(ret == -1 && strcmp(why, "hosting.topology.ambisonic-config") == 0,
              "%s: FuMa and maxN, which it does not support, refused ambisonic-config (%d, %s)", FAKE_AMBISONIC, ret, why);
        reqs[0] = main_request(true, 4, CLAP_PORT_AMBISONIC, &ambix);
        reqs[1] = main_request(false, 4, CLAP_PORT_AMBISONIC, &ambix);
        ret = omx_clap_host_request_layout(in, reqs, 2, why);
        CHECK(ret == OMX_CLAP_LAYOUT_DECLARED, "%s: ACN and SN3D supported, and with no layout extension DECLARED (%d)", FAKE_AMBISONIC, ret);
        omx_clap_host_close(in);
        in = NULL;
    }

    // active: refused, nothing asked, nothing applied
    CHECK(open_ok(path, FAKE_CONFIGS, &in) && activate(in), "%s opens and activates", FAKE_CONFIGS);
    if (in)
    {
        reqs[0] = main_request(true, 2, CLAP_PORT_STEREO, NULL);
        reqs[1] = main_request(false, 2, CLAP_PORT_STEREO, NULL);
        strcpy(why, "stale");
        ret = omx_clap_host_request_layout(in, reqs, 2, why);
        CHECK(ret == -1 && why[0] == '\0' && in->in_channels == 1 && strcmp(in->main_in.name, "in 0") == 0,
              "%s: asked while active, -1 with why emptied and nothing applied (%d, %u in, \"%s\")", FAKE_CONFIGS, ret, in->in_channels,
              in->main_in.name);
        omx_clap_host_deactivate(in);
        ret = omx_clap_host_request_layout(in, reqs, 2, why);
        CHECK(ret == 0 && in->in_channels == 2, "%s: deactivated, the same request is applied (%d)", FAKE_CONFIGS, ret);
        CHECK(activate(in) && in->bounce_blocks > 0, "%s: and activates into the stereo pair", FAKE_CONFIGS);
        omx_clap_host_close(in);
    }
}

/*
 * A main pair of different widths on the two-leg lane: a mono input reads the left leg and a stereo output writes both
 * (the right leg is the plugin's second output, never the dry right); a stereo input reads both legs and a mono output
 * is carried to both. Bypassed, both legs carry the dry pair.
 */
static void t_main_widths(const char *path)
{
    struct omx_clap_instance *in = NULL;
    float l[BLOCK], r[BLOCK];

    CHECK(open_ok(path, FAKE_MONO_STEREO, &in) && in->in_channels == 1 && in->channels == 2, "%s opens: one channel in, two out", FAKE_MONO_STEREO);
    if (in)
    {
        CHECK(activate(in), "and activates on the two-leg lane");
        omx_clap_host_publish(in, pthread_self());
        run_constant(in, l, r, 0.5f, 0.25f, 2);
        CHECK(legs_are(l, r, 0.5f, -0.5f), "the left leg is the plugin's first output, the right its second (%g, %g)", (double)l[0], (double)r[0]);
        omx_clap_host_bypass(in, 1);
        run_constant(in, l, r, 0.5f, 0.25f, 2);
        CHECK(legs_are(l, r, 0.5f, 0.25f), "bypassed: both legs dry (%g, %g)", (double)l[0], (double)r[0]);
        omx_clap_host_close(in);
        in = NULL;
    }
    CHECK(open_ok(path, FAKE_STEREO_MONO, &in) && in->in_channels == 2 && in->channels == 1, "%s opens: two channels in, one out", FAKE_STEREO_MONO);
    if (in)
    {
        CHECK(activate(in), "and activates on the two-leg lane");
        omx_clap_host_publish(in, pthread_self());
        run_constant(in, l, r, 0.5f, 0.25f, 2);
        CHECK(legs_are(l, r, 0.75f, 0.75f), "the plugin read both legs and its mono output is on both (%g, %g)", (double)l[0], (double)r[0]);
        omx_clap_host_bypass(in, 1);
        run_constant(in, l, r, 0.5f, 0.25f, 2);
        CHECK(legs_are(l, r, 0.5f, 0.25f), "bypassed: both legs dry (%g, %g)", (double)l[0], (double)r[0]);
        {
            /* a ramp through wet blocks, the block the bypass is commanded on and a bypassed one: each leg's dry is
             * its input of the latency before, the first frames of the bypassed block those the block before it read */
            const uint32_t lat = omx_clap_host_latency(in);
            float k = 0.0f;
            int at = -1;

            omx_clap_host_bypass(in, 0);
            for (int b = 0; b < 5; b++)
            {
                if (b == 3)
                    omx_clap_host_bypass(in, 1);
                for (int i = 0; i < BLOCK; i++, k += 1.0f)
                    l[i] = k, r[i] = -k;
                omx_clap_host_run(in, l, r, BLOCK);
            }
            for (int i = 0; i < BLOCK && at < 0; i++)
                if (l[i] != 4.0f * BLOCK + (float)i - (float)lat || r[i] != -l[i])
                    at = i;
            CHECK(lat > 0 && lat < BLOCK && at < 0, "bypassed after wet blocks: each leg is its input %u frames back, across the block's edge (first frame off %d: %g, %g)",
                  lat, at, (double)l[at < 0 ? 0 : at], (double)r[at < 0 ? 0 : at]);
        }
        omx_clap_host_close(in);
    }
}

static void fake_plugin_checks(const char *path)
{
    struct omx_clap_instance *instance = NULL;
    float in_l[BLOCK], in_r[BLOCK], out_l[BLOCK], out_r[BLOCK];
    const float *inputs[2] = { in_l, in_r };
    float *outputs[2] = { out_l, out_r };
    double value;

    CHECK(OMX_HOSTED_STAGE_PORT_CHANNELS == 64, "OMX_HOSTED_STAGE_PORT_CHANNELS is %u", OMX_HOSTED_STAGE_PORT_CHANNELS);
    CHECK(open_ok(path, FAKE_WIDEN, &instance) && instance->in_channels == 1 && instance->channels == 2,
          "open %s: a main pair of different widths is admitted", FAKE_WIDEN);
    if (instance)
        omx_clap_host_close(instance);
    instance = NULL;
    CHECK(omx_clap_host_binaries_open() == 0, "the fake binary is closed after it (%u open)", omx_clap_host_binaries_open());

    CHECK(open_ok(path, FAKE_SIDECHAIN, &instance), "open %s: a side chain is admitted", FAKE_SIDECHAIN);
    if (instance)
    {
        CHECK(instance->aux_inputs == 1 && instance->aux_in[0].channels == 1, "one mono side chain (%u inputs, %u channels)",
              instance->aux_inputs, instance->aux_in[0].channels);
        CHECK(instance->in_channels == 2 && instance->channels == 2, "beside the effect's audio pair (%u in, %u out)", instance->in_channels, instance->channels);
        omx_clap_host_close(instance);
        instance = NULL;
    }
    CHECK(omx_clap_host_binaries_open() == 0, "the side chain's binary is closed again (%u open)", omx_clap_host_binaries_open());

    CHECK(open_ok(path, FAKE_NOTES, &instance), "open %s: a note input is admitted", FAKE_NOTES);
    if (instance)
    {
        CHECK(instance->note_inputs == 1 && instance->note_dialect == CLAP_NOTE_DIALECT_CLAP, "one note input, fed the CLAP dialect");
        CHECK(instance->in_channels == 2 && instance->channels == 2, "and the effect's audio pair is kept (%u in, %u out)",
              instance->in_channels, instance->channels);
        omx_clap_host_close(instance);
    }

    role_checks(path);
    slot_checks(path);

    CHECK(open_ok(path, FAKE_PASSTHROUGH, &instance), "open %s for the guard pages", FAKE_PASSTHROUGH);
    if (instance)
    {
        guard_checks(instance);
        omx_clap_host_close(instance);
    }

    CHECK(open_ok(path, FAKE_AUXOUT, &instance), "open %s: an auxiliary output is admitted", FAKE_AUXOUT);
    if (instance)
    {
        fill_tone(in_l, BLOCK, 0, 0.5f);
        memcpy(in_r, in_l, sizeof(in_l));
        CHECK(instance->aux_outputs == 1 && instance->aux_out[0].channels == 2, "one auxiliary output of two channels (%u, %u)", instance->aux_outputs, instance->aux_out[0].channels);
        CHECK(activate(instance), "activate with the auxiliary output");
        omx_clap_host_publish(instance, pthread_self());
        omx_clap_run_io(&instance->stage, inputs, outputs, BLOCK);
        omx_clap_run_io(&instance->stage, inputs, outputs, BLOCK);
        CHECK(atomic_load(&instance->stage.process_errors) == 0 && memcmp(out_l, in_l, sizeof(in_l)) == 0,
              "the plugin was handed the auxiliary buffers (%u process errors) and the main output is its input", atomic_load(&instance->stage.process_errors));
        omx_clap_host_close(instance);
    }

    CHECK(open_ok(path, FAKE_PASSTHROUGH, &instance), "open %s", FAKE_PASSTHROUGH);
    if (!instance)
        return;
    CHECK(instance->latency != NULL, "latency extension");
    CHECK(activate(instance), "activate");
    CHECK(omx_clap_host_latency(instance) == FAKE_LATENCY, "latency %u frames read at activate", omx_clap_host_latency(instance));

    CHECK(param_set(instance, 0, FAKE_LATENCY_NEXT) == 0, "param_set 0 = %i while idle", FAKE_LATENCY_NEXT);
    CHECK(param_get(instance, 0, &value) == 0 && value == FAKE_LATENCY_NEXT, "param_get 0 = %g", value);
    idle(instance);
    CHECK(atomic_load(&instance->restart_requested) == 0 && instance->active, "the restart it asked for ran on idle");
    CHECK(omx_clap_host_latency(instance) == FAKE_LATENCY_NEXT, "latency %u frames after the change", omx_clap_host_latency(instance));

    omx_clap_host_close(instance);
    CHECK(omx_clap_host_binaries_open() == 0, "fake binary closed");
}

/* one block of a synth on this thread: the MIDI messages first, at the frames given, then the cycle */
static void run_block(struct omx_clap_instance *instance, const midi_at_t *messages, uint32_t count, float *out_l, float *out_r)
{
    float *outputs[2] = { out_l, out_r };
    uint32_t i;

    for (i = 0; i < count; i++)
        omx_clap_host_note_in(instance, messages[i].time, messages[i].data, messages[i].size);
    omx_clap_run_io(&instance->stage, NULL, outputs, BLOCK);
}

static float sine_at(double velocity, int key, uint32_t age)
{
    const double hz = 440.0 * pow(2.0, ((double)key - 69.0) / 12.0);

    return (float)(velocity * sin(2.0 * M_PI * hz * (double)age / SAMPLE_RATE));
}

/* the samples in [from, to) are the synth's sine, `age` frames in when `from` is, within float rounding */
static int is_sine(const float *buffer, uint32_t from, uint32_t to, double velocity, int key, uint32_t age)
{
    uint32_t i;

    for (i = from; i < to; i++)
        if (fabsf(buffer[i] - sine_at(velocity, key, age + i - from)) > 1e-6f)
            return 0;
    return 1;
}

static struct omx_clap_instance *open_synth(const char *path, const char *id, uint32_t outputs, uint32_t dialect)
{
    struct omx_clap_instance *instance = NULL;
    float prime_l[BLOCK], prime_r[BLOCK];

    CHECK(open_ok(path, id, &instance), "open %s", id);
    if (!instance)
        return NULL;
    CHECK(instance->in_channels == 0 && instance->channels == outputs, "no main input, %u output channels (%u, %u)",
          outputs, instance->in_channels, instance->channels);
    CHECK(instance->note_inputs == 1 && instance->note_dialect == dialect, "one note input, dialect %u (%u, %u)", dialect,
          instance->note_inputs, instance->note_dialect);
    CHECK(activate(instance), "activate %s", id);
    omx_clap_host_publish(instance, pthread_self());
    // the first cycle after arming fades the plugin in over the block, as it does for an effect
    run_block(instance, NULL, 0, prime_l, prime_r);
    return instance;
}

/* the same notes through either dialect make the same samples: on at frame 100, off at frame 50 of the next block */
static void synth_notes_checks(const char *path, const char *id, uint32_t outputs, uint32_t dialect)
{
    static const midi_at_t on[] = { { 100, { 0x90, 69, 100 }, 3 } };
    static const midi_at_t off[] = { { 50, { 0x80, 69, 64 }, 3 } };
    const double velocity = 100.0 / 127.0;
    float out_l[BLOCK], out_r[BLOCK];
    struct omx_clap_instance *synth = open_synth(path, id, outputs, dialect);

    if (!synth)
        return;
    run_block(synth, NULL, 0, out_l, out_r);
    CHECK(is_silent(out_l, 0, BLOCK), "%s: silence before a note", id);
    run_block(synth, on, 1, out_l, out_r);
    CHECK(is_silent(out_l, 0, 100), "%s: silent up to the frame the note on arrived on", id);
    CHECK(is_sine(out_l, 100, BLOCK, velocity, 69, 0), "%s: the sine starts on frame 100, phase 0, amplitude %.4f", id, velocity);
    CHECK(outputs == 1 || is_sine(out_r, 100, BLOCK, velocity, 69, 0), "%s: on every output channel", id);
    run_block(synth, off, 1, out_l, out_r);
    CHECK(is_sine(out_l, 0, 50, velocity, 69, BLOCK - 100), "%s: the note sounds up to the frame of the note off", id);
    CHECK(is_silent(out_l, 50, BLOCK), "%s: silence from the note off on", id);
    run_block(synth, NULL, 0, out_l, out_r);
    CHECK(is_silent(out_l, 0, BLOCK), "%s: and stays silent", id);
    CHECK(atomic_load(&synth->stage.notes_delivered) == 2 && atomic_load(&synth->stage.notes_dropped) == 0, "%s: two notes delivered, none dropped (%u, %u)", id,
          atomic_load(&synth->stage.notes_delivered), atomic_load(&synth->stage.notes_dropped));
    CHECK(atomic_load(&synth->stage.process_errors) == 0 && atomic_load(&synth->thread_violations) == 0, "%s: no process error, no thread violation", id);
    omx_clap_host_close(synth);
}

/* What synth-poly saw: the fake's own counters, read through the symbol fake_synth.clap exports (the core holds the
 * file open, so this dlopen shares it). */
typedef struct
{
    uint32_t notes_on, ids_reused, no_id, ended, end_refused, voices, voices_max;
    uint32_t host_dialects, voice_count, ports_gone, renamed;
    char last_preset[512];
    int32_t status;
    uint32_t process_calls;
    uint32_t exprs, exprs_on_voice, exprs_channels;
} poly_stats_t;

static const poly_stats_t *poly_stats(const char *path)
{
    void *file = dlopen(path, RTLD_NOW | RTLD_NOLOAD);
    const poly_stats_t *(*stats)(void) = file ? (const poly_stats_t *(*)(void))dlsym(file, "fake_synth_poly_stats") : NULL;
    const poly_stats_t *answer = stats ? stats() : NULL;

    if (file)
        dlclose(file);
    return answer;
}

/*
 * Note ids through the core, against synth-poly, a voice per id that pushes NOTE_END FAKE_SYNTH_RELEASE frames after
 * its note off. 40 blocks of 32 note ons, each block ending the previous block's 32: 1280 notes, five times the pool,
 * and up to 32 held and 160 in their release at once. The core frees an id only on its NOTE_END (the hold is far longer
 * than the run), so no note is skipped, no id is handed out while its voice still sounds, and every id is free at the end.
 */
#define POLY_PER_BLOCK  32u
#define POLY_BLOCKS     40u
static void synth_ids_checks(const char *path)
{
    midi_at_t m[2 * POLY_PER_BLOCK];
    float out_l[BLOCK], out_r[BLOCK];
    struct omx_clap_instance *synth = open_synth(path, SYNTH_POLY, 2, CLAP_NOTE_DIALECT_CLAP);
    const poly_stats_t *seen;
    uint32_t b, k, n, note = 0;

    if (!synth)
        return;
    seen = poly_stats(path);
    CHECK(seen != NULL, "synth-poly's counters are read through fake_synth_poly_stats");
    if (!seen)
    {
        omx_clap_host_close(synth);
        return;
    }
    CHECK(synth->note_ids->hold_frames == (uint32_t)(SAMPLE_RATE * OMX_CLAP_NOTE_ID_HOLD_MS / 1000.0) &&
          synth->note_ids->hold_frames > (POLY_BLOCKS + 8) * BLOCK,
          "the hold is %u ms at the activated rate, %u frames, longer than the run", OMX_CLAP_NOTE_ID_HOLD_MS, synth->note_ids->hold_frames);
    for (b = 0; b < POLY_BLOCKS + 8; b++)
    {
        n = 0;
        for (k = 0; b > 0 && b <= POLY_BLOCKS && k < POLY_PER_BLOCK; k++)    // the previous block's notes end
        {
            const uint32_t prev = note - POLY_PER_BLOCK + k;

            m[n++] = (midi_at_t){ k, { (uint8_t)(0x80 | (prev / 128 % 16)), (uint8_t)(prev % 128), 0 }, 3 };
        }
        for (k = 0; b < POLY_BLOCKS && k < POLY_PER_BLOCK; k++, note++)
            m[n++] = (midi_at_t){ 64 + k, { (uint8_t)(0x90 | (note / 128 % 16)), (uint8_t)(note % 128), 100 }, 3 };
        run_block(synth, m, n, out_l, out_r);
    }
    CHECK(seen->notes_on == POLY_BLOCKS * POLY_PER_BLOCK && seen->no_id == 0, "%u notes reached the synth, each with an id (%u, %u without)",
          POLY_BLOCKS * POLY_PER_BLOCK, seen->notes_on, seen->no_id);
    CHECK(seen->ids_reused == 0, "no id was handed out while a voice still sounded under it (%u)", seen->ids_reused);
    CHECK(atomic_load(&synth->note_ids->notes_skipped) == 0 && atomic_load(&synth->note_ids->ids_expired) == 0,
          "no note skipped and no hold ran out: NOTE_END alone freed the ids (%u skipped, %u expired)",
          atomic_load(&synth->note_ids->notes_skipped), atomic_load(&synth->note_ids->ids_expired));
    CHECK(seen->ended == POLY_BLOCKS * POLY_PER_BLOCK && seen->end_refused == 0 &&
          atomic_load(&synth->note_ids->notes_ended) == POLY_BLOCKS * POLY_PER_BLOCK,
          "every voice ended with NOTE_END and the core freed its id (%u pushed, %u freed)", seen->ended,
          atomic_load(&synth->note_ids->notes_ended));
    CHECK(synth->note_ids->n_free == OMX_CLAP_NOTE_IDS && seen->voices == 0, "every id is free again (%u of %u)",
          synth->note_ids->n_free, OMX_CLAP_NOTE_IDS);
    CHECK(seen->voices_max > POLY_PER_BLOCK, "voices overlapped: up to %u at once", seen->voices_max);
    omx_clap_host_close(synth);
}

/*
 * MPE through the core, against synth-poly: the lower zone, master channel 1 and 15 members, channels 2 to 16, asked for
 * through omx_clap_host_set_mpe. A note on channel 2 and one on channel 16 each reach the plugin with an id of their
 * own; a member's bend, pressure and controller 74 reach the note of its channel under that note's id, and the master's
 * bend reaches both notes, each under its own. The note offs start the voices' release, and the plugin's NOTE_END
 * frees both ids, with no hold run out.
 */
static void synth_mpe_checks(const char *path)
{
    static const midi_at_t notes[] = {
        { 0, { 0x91, 60, 100 }, 3 },    // note on, channel 2, the first member
        { 1, { 0x9f, 64, 100 }, 3 },    // note on, channel 16, the last member
        { 2, { 0xef, 0x7f, 0x7f }, 3 }, // channel 16's bend
        { 3, { 0xd1, 64, 0 }, 2 },      // channel 2's pressure
        { 4, { 0xbf, 74, 127 }, 3 },    // channel 16's controller 74
        { 5, { 0xe0, 0, 0 }, 3 },       // the master's bend: one expression per note of the zone
    };
    static const midi_at_t offs[] = { { 0, { 0x81, 60, 0 }, 3 }, { 1, { 0x8f, 64, 0 }, 3 } };
    float out_l[BLOCK], out_r[BLOCK];
    struct omx_clap_instance *synth = open_synth(path, SYNTH_POLY, 2, CLAP_NOTE_DIALECT_CLAP);
    const poly_stats_t *seen;
    uint32_t b;

    if (!synth)
        return;
    seen = poly_stats(path);
    CHECK(seen != NULL, "synth-poly's counters are read through fake_synth_poly_stats");
    if (!seen)
    {
        omx_clap_host_close(synth);
        return;
    }
    omx_clap_host_set_mpe(synth, OMX_CLAP_MPE_LOWER, 15);
    run_block(synth, notes, sizeof(notes) / sizeof(notes[0]), out_l, out_r);
    CHECK(synth->mpe_zones.zone[0].members == 15 && synth->mpe_zones.zone[1].members == 0,
          "MPE: the lower zone, master channel 1 and 15 members, no upper zone (%u, %u)", synth->mpe_zones.zone[0].members,
          synth->mpe_zones.zone[1].members);
    CHECK(seen->notes_on == 2 && seen->no_id == 0 && seen->voices == 2, "MPE: the notes on channels 2 and 16 reach the synth, each with an id (%u, %u without)",
          seen->notes_on, seen->no_id);
    CHECK(seen->exprs == 5 && seen->exprs_on_voice == 5,
          "MPE: three member expressions and the master's bend on both notes, each under its note's id, channel and key (%u of %u)",
          seen->exprs_on_voice, seen->exprs);
    CHECK(seen->exprs_channels == (1u << 1 | 1u << 15), "MPE: channel 2 and channel 16 are both members of the lower zone (%#x)",
          seen->exprs_channels);
    run_block(synth, offs, sizeof(offs) / sizeof(offs[0]), out_l, out_r);
    for (b = 0; b <= 1024u / BLOCK; b++)     /* the fake's FAKE_SYNTH_RELEASE, in blocks, and one more */
        run_block(synth, NULL, 0, out_l, out_r);
    CHECK(seen->ended == 2 && atomic_load(&synth->note_ids->notes_ended) == 2 && atomic_load(&synth->note_ids->ids_expired) == 0,
          "MPE: both voices end with NOTE_END and the core frees their ids, no hold ran out (%u pushed, %u freed, %u expired)",
          seen->ended, atomic_load(&synth->note_ids->notes_ended), atomic_load(&synth->note_ids->ids_expired));
    CHECK(synth->note_ids->n_free == OMX_CLAP_NOTE_IDS && seen->voices == 0, "MPE: every id is free again (%u of %u)",
          synth->note_ids->n_free, OMX_CLAP_NOTE_IDS);
    omx_clap_host_close(synth);
}

/*
 * clap.voice-info through the core: synth-poly declares 4 of 8 voices with overlapping notes, and answers only while
 * active, so the declaration is read at activate and nothing is read before it; it is kept across a deactivate. synth
 * offers no voice-info and reads as no declaration, every output 0, never a count of 0 voices.
 */
#define POLY_VOICE_COUNT     4u     /* the fake's FAKE_SYNTH_VOICE_COUNT */
#define POLY_VOICE_CAPACITY  8u     /* the fake's FAKE_SYNTH_VOICE_CAPACITY */
static void synth_voice_checks(const char *path)
{
    struct omx_clap_instance *synth = NULL;
    uint32_t count = 99, capacity = 99;
    uint64_t flags = 99;

    CHECK(open_ok(path, SYNTH_POLY, &synth), "open %s", SYNTH_POLY);
    if (!synth)
        return;
    CHECK(omx_clap_host_voice_info(synth, &count, &capacity, &flags) == 0 && count == 0 && capacity == 0 && flags == 0,
          "%s before activate: no voice info, all 0 (%u, %u, %llu)", SYNTH_POLY, count, capacity, (unsigned long long)flags);
    CHECK(activate(synth), "activate %s", SYNTH_POLY);
    CHECK(omx_clap_host_voice_info(synth, &count, &capacity, &flags) == 1 && count == POLY_VOICE_COUNT &&
              capacity == POLY_VOICE_CAPACITY && flags == CLAP_VOICE_INFO_SUPPORTS_OVERLAPPING_NOTES,
          "%s after activate: %u of %u voices, overlapping notes (%u, %u, %llu)", SYNTH_POLY, POLY_VOICE_COUNT,
          POLY_VOICE_CAPACITY, count, capacity, (unsigned long long)flags);
    CHECK(omx_clap_host_voice_info(synth, NULL, &capacity, NULL) == 1 && capacity == POLY_VOICE_CAPACITY,
          "the capacity alone, the other pointers NULL (%u)", capacity);
    omx_clap_host_deactivate(synth);
    CHECK(omx_clap_host_voice_info(synth, &count, &capacity, NULL) == 1 && count == POLY_VOICE_COUNT && capacity == POLY_VOICE_CAPACITY,
          "the last activate's declaration is kept across a deactivate (%u, %u)", count, capacity);
    omx_clap_host_close(synth);

    synth = open_synth(path, SYNTH, 2, CLAP_NOTE_DIALECT_CLAP);
    if (!synth)
        return;
    count = capacity = 99;
    flags = 99;
    CHECK(omx_clap_host_voice_info(synth, &count, &capacity, &flags) == 0 && count == 0 && capacity == 0 && flags == 0,
          "%s offers no voice-info: absent, all 0 (%u, %u, %llu)", SYNTH, count, capacity, (unsigned long long)flags);
    omx_clap_host_close(synth);
    CHECK(omx_clap_host_voice_info(NULL, &count, NULL, NULL) == 0 && count == 0, "no instance: no voice info");
}

/* one of synth-poly's hooks into its host (fake_synth_poly_rescan, _rename, _revoice), through the file the core holds */
static void *poly_hook(const char *path, const char *name)
{
    void *file = dlopen(path, RTLD_NOW | RTLD_NOLOAD);
    void *hook = file ? dlsym(file, name) : NULL;

    if (file)
        dlclose(file);
    return hook;
}

/*
 * The host's side of an instrument's details, against synth-poly: its clap.note-ports asks what the host can feed and
 * hears every dialect a note input is fed in; its three note names read through the core, the third refused by the
 * plugin, and again after it says they changed; a voice count it says changed is asked again by the tick while active;
 * a rescan of the note names is no restart, a rescan of every note port while active is, and the restart reads the
 * note ports again, refusing ports open would have refused.
 */
#define NOTE_PORTS_GONE (1u << 31)      /* the fake's FAKE_SYNTH_PORTS_GONE */
static void synth_host_details_checks(const char *path)
{
    struct omx_clap_instance *synth = NULL;
    int (*rescan)(uint32_t);
    int (*rename)(void);
    int (*revoice)(uint32_t);
    const poly_stats_t *seen;
    clap_note_name_t name;
    uint32_t count = 0;
    char why[OMX_CLAP_WHY_MAX];

    CHECK(open_ok(path, SYNTH_POLY, &synth), "open %s", SYNTH_POLY);
    if (!synth)
        return;
    seen = poly_stats(path);
    rescan = (int (*)(uint32_t))poly_hook(path, "fake_synth_poly_rescan");
    rename = (int (*)(void))poly_hook(path, "fake_synth_poly_rename");
    revoice = (int (*)(uint32_t))poly_hook(path, "fake_synth_poly_revoice");
    CHECK(seen && rescan && rename && revoice, "synth-poly's counters and hooks are read through its exports");
    if (!seen || !rescan || !rename || !revoice)
    {
        omx_clap_host_close(synth);
        return;
    }
    CHECK(seen->host_dialects == OMX_CLAP_HOST_NOTE_DIALECTS &&
              seen->host_dialects == (CLAP_NOTE_DIALECT_CLAP | CLAP_NOTE_DIALECT_MIDI | CLAP_NOTE_DIALECT_MIDI_MPE | CLAP_NOTE_DIALECT_MIDI2),
          "the host's note-ports answers CLAP, MIDI, MIDI MPE and MIDI 2.0 (%#x)", seen->host_dialects);

    CHECK(omx_clap_host_note_name_count(synth) == 3, "three note names are counted (%u)", omx_clap_host_note_name_count(synth));
    CHECK(omx_clap_host_note_name(synth, 0, &name) == 0 && !strcmp(name.name, "Kick") && name.port == -1 && name.key == 36 &&
              name.channel == -1,
          "note name 0: Kick, key 36, every port and channel (%s %d %d %d)", name.name, name.port, name.key, name.channel);
    CHECK(omx_clap_host_note_name(synth, 1, &name) == 0 && !strcmp(name.name, "Snare \"rim\"") && name.port == 0 && name.key == 38 &&
              name.channel == 9,
          "note name 1: the snare on key 38 of channel 9, port 0 (%s %d %d %d)", name.name, name.port, name.key, name.channel);
    CHECK(omx_clap_host_note_name(synth, 2, &name) == -1 && omx_clap_host_note_name(synth, 3, &name) == -1 &&
              omx_clap_host_note_name(synth, 0, NULL) == -1,
          "a name the plugin refuses, an index past the count and no output answer -1");
    CHECK(omx_clap_host_note_names_changed(synth) == 0, "no change said yet");
    CHECK(rename() == 0, "the plugin says its note names changed, through the host's clap.note-name");
    CHECK(omx_clap_host_note_names_changed(synth) == 1 && omx_clap_host_note_names_changed(synth) == 0, "the change reads once");
    CHECK(omx_clap_host_note_name(synth, 0, &name) == 0 && !strcmp(name.name, "Bass drum"), "and the new name reads (%s)", name.name);

    CHECK(activate(synth), "activate %s", SYNTH_POLY);
    CHECK(omx_clap_host_voice_info(synth, &count, NULL, NULL) == 1 && count == POLY_VOICE_COUNT, "%u voices at activate (%u)",
          POLY_VOICE_COUNT, count);
    CHECK(revoice(6) == 0, "the plugin says its voice info changed, through the host's clap.voice-info");
    CHECK(omx_clap_host_voice_info(synth, &count, NULL, NULL) == 1 && count == POLY_VOICE_COUNT, "nothing is asked before the tick (%u)", count);
    CHECK(omx_clap_host_tick(synth) == 0, "the tick asks for no restart for it");
    CHECK(omx_clap_host_voice_info(synth, &count, NULL, NULL) == 1 && count == 6, "the tick asked again: 6 voices (%u)", count);

    CHECK(rescan(CLAP_NOTE_PORTS_RESCAN_NAMES) == 0 && omx_clap_host_tick(synth) == 0, "a rescan of the note names is no restart");
    CHECK(omx_clap_host_note_ports_rescanned(synth) == CLAP_NOTE_PORTS_RESCAN_NAMES && omx_clap_host_note_ports_rescanned(synth) == 0,
          "the names rescan reads once");
    CHECK(rescan(CLAP_NOTE_PORTS_RESCAN_ALL) == 0 && omx_clap_host_tick(synth) != 0, "a rescan of every note port while active asks for a restart");
    CHECK(omx_clap_host_note_ports_rescanned(synth) == CLAP_NOTE_PORTS_RESCAN_ALL, "and reads as RESCAN_ALL");
    CHECK(omx_clap_host_restart(synth) == 0 && synth->note_inputs == 1 && synth->note_dialect == CLAP_NOTE_DIALECT_CLAP &&
              omx_clap_host_tick(synth) == 0,
          "the restart reads the same note input again and asks for no other (%u, %u)", synth->note_inputs, synth->note_dialect);

    CHECK(rescan(CLAP_NOTE_PORTS_RESCAN_ALL | NOTE_PORTS_GONE) == 0 && omx_clap_host_tick(synth) != 0,
          "the plugin takes its note input away and rescans every port");
    omx_clap_host_deactivate(synth);
    why[0] = '\0';
    CHECK(omx_clap_host_activate(synth, 48000.0, BLOCK, why) == -1 && !strcmp(why, CLAP_HOST_CODE_NOTE_INPUT) && synth->note_inputs == 1,
          "an instrument left with no note input is refused at activate: %s, the old reading kept (%s)", CLAP_HOST_CODE_NOTE_INPUT, why);
    omx_clap_host_close(synth);
}

/* the presets a listing handed its callback, copied: each pointer of a preset lives only for its call */
#define PRESETS_KEPT 16
struct kept_preset
{
    char name[256], location[512], key[64], provider[64], plugin[128], description[64];
    uint32_t kind, flags, plugins;
    int has_location, has_key;
};
struct kept
{
    struct kept_preset p[PRESETS_KEPT];
    int n, stop_after;
};

static int keep_preset(void *ctx, const struct omx_clap_preset *p)
{
    struct kept *k = ctx;
    struct kept_preset *e;

    if (k->n < PRESETS_KEPT)
    {
        e = &k->p[k->n];
        snprintf(e->name, sizeof(e->name), "%s", p->name);
        snprintf(e->location, sizeof(e->location), "%s", p->location ? p->location : "");
        snprintf(e->key, sizeof(e->key), "%s", p->load_key ? p->load_key : "");
        snprintf(e->provider, sizeof(e->provider), "%s", p->provider_id);
        snprintf(e->plugin, sizeof(e->plugin), "%s", p->plugin_count ? p->plugin_ids[0] : "");
        snprintf(e->description, sizeof(e->description), "%s", p->description);
        e->kind = p->location_kind;
        e->flags = p->flags;
        e->plugins = p->plugin_count;
        e->has_location = p->location != NULL;
        e->has_key = p->load_key != NULL;
    }
    k->n++;
    return k->stop_after && k->n >= k->stop_after;
}

static void write_file(const char *path, const char *text)
{
    FILE *f = fopen(path, "w");

    if (f)
    {
        fputs(text, f);
        fclose(f);
    }
}

/*
 * Preset listing through the core, against the fake file's preset-discovery factory: the PLUGIN location's two presets
 * (a favourite with a description, a plugin id of another format left out), then a directory of preset files walked in
 * name order: a file naming its preset, one that names none (the file's name), a container of two by key, a .txt file
 * of no declared filetype skipped, and a link back to the directory not followed. A callback that stops the listing
 * stops it; a file with no factory lists nothing. preset_load_key loads by kind, location and key.
 */
static void synth_presets_checks(const char *path, const char *fake)
{
    char dir[] = "/tmp/clap_host_presets_XXXXXX", sub[600], file[700], want[700];
    struct omx_clap_binary *binary, *plain;
    struct omx_clap_instance *synth = NULL;
    struct kept k;
    const clap_plugin_entry_t *entry;
    const poly_stats_t *seen;
    void *so;
    char reason[256];
    int listed;

    CHECK(mkdtemp(dir) != NULL, "a scratch preset directory");
    snprintf(sub, sizeof(sub), "%s/sub", dir);
    mkdir(sub, 0700);
    snprintf(file, sizeof(file), "%s/a.fspreset", dir);
    write_file(file, "Warm\n");
    snprintf(file, sizeof(file), "%s/c.txt", dir);
    write_file(file, "Not a preset\n");
    snprintf(file, sizeof(file), "%s/b.fspreset", sub);
    write_file(file, "\n");
    snprintf(file, sizeof(file), "%s/box.fspreset", sub);
    write_file(file, "#container\nOne=1\nTwo=2\n");
    snprintf(file, sizeof(file), "%s/loop", sub);
    CHECK(symlink(dir, file) == 0, "a link from the subdirectory back to the directory");
    setenv("FAKE_SYNTH_PRESET_DIR", dir, 1);

    binary = omx_clap_host_binary_open(path, reason, sizeof(reason));
    CHECK(binary != NULL, "fake_synth.clap opens as a binary (%s)", binary ? "" : reason);
    if (!binary)
        return;
    memset(&k, 0, sizeof(k));
    listed = omx_clap_host_presets(binary, keep_preset, &k);
    CHECK(listed == 6 && k.n == 6, "six presets are listed: the .txt is skipped, the link back not followed (%d, %d)", listed, k.n);
    CHECK(!strcmp(k.p[0].name, "Init") && k.p[0].kind == CLAP_PRESET_DISCOVERY_LOCATION_PLUGIN && !k.p[0].has_location &&
              !strcmp(k.p[0].key, "init") && !strcmp(k.p[0].provider, "org.omx-clap-host.test.presets") && k.p[0].plugins == 1 &&
              !strcmp(k.p[0].plugin, SYNTH_POLY) && k.p[0].flags == CLAP_PRESET_DISCOVERY_IS_FACTORY_CONTENT,
          "preset 0: Init in the PLUGIN location, key init, for synth-poly, its location's factory flag (%s %s %u)", k.p[0].name,
          k.p[0].key, k.p[0].flags);
    CHECK(!strcmp(k.p[1].name, "Bright \"pad\"") && !strcmp(k.p[1].key, "bright") && k.p[1].plugins == 1 &&
              k.p[1].flags == (CLAP_PRESET_DISCOVERY_IS_FACTORY_CONTENT | CLAP_PRESET_DISCOVERY_IS_FAVORITE) &&
              !strcmp(k.p[1].description, "A pad"),
          "preset 1: its own flags and description, the other format's plugin id left out (%u plugins, %u)", k.p[1].plugins, k.p[1].flags);
    snprintf(want, sizeof(want), "%s/a.fspreset", dir);
    CHECK(!strcmp(k.p[2].name, "Warm") && k.p[2].kind == CLAP_PRESET_DISCOVERY_LOCATION_FILE && !strcmp(k.p[2].location, want) &&
              !k.p[2].has_key && k.p[2].flags == CLAP_PRESET_DISCOVERY_IS_USER_CONTENT,
          "preset 2: Warm, a file of one preset, no key, the user location's flag (%s %s)", k.p[2].name, k.p[2].location);
    snprintf(want, sizeof(want), "%s/b.fspreset", sub);
    CHECK(!strcmp(k.p[3].name, "b.fspreset") && !strcmp(k.p[3].location, want),
          "preset 3: a file that names none takes the file's name (%s)", k.p[3].name);
    snprintf(want, sizeof(want), "%s/box.fspreset", sub);
    CHECK(!strcmp(k.p[4].name, "One") && !strcmp(k.p[4].key, "1") && !strcmp(k.p[5].name, "Two") && !strcmp(k.p[5].key, "2") &&
              !strcmp(k.p[4].location, want) && !strcmp(k.p[5].location, want),
          "presets 4 and 5: a container's two by key, the file as their location");

    // the declared location may itself be a link to the directory: it is followed, the link inside still is not
    snprintf(want, sizeof(want), "%s-link", dir);
    CHECK(symlink(dir, want) == 0, "a link to the preset directory");
    setenv("FAKE_SYNTH_PRESET_DIR", want, 1);
    memset(&k, 0, sizeof(k));
    CHECK(omx_clap_host_presets(binary, keep_preset, &k) == 6 && !strncmp(k.p[2].location, want, strlen(want)),
          "a location that is a link to the directory lists the same six, under the link's path (%d, %s)", k.n, k.p[2].location);
    unlink(want);
    setenv("FAKE_SYNTH_PRESET_DIR", dir, 1);

    memset(&k, 0, sizeof(k));
    k.stop_after = 3;
    CHECK(omx_clap_host_presets(binary, keep_preset, &k) == 3 && k.n == 3, "a callback that stops at three stops the listing (%d)", k.n);

    so = dlopen(path, RTLD_NOW | RTLD_NOLOAD);
    entry = so ? (const clap_plugin_entry_t *)dlsym(so, "clap_entry") : NULL;
    memset(&k, 0, sizeof(k));
    CHECK(entry && omx_clap_host_entry_presets(entry, keep_preset, &k) == 6, "the same listing through the file's entry (%d)", k.n);
    if (so)
        dlclose(so);

    plain = omx_clap_host_binary_open(fake, reason, sizeof(reason));
    CHECK(plain && omx_clap_host_presets(plain, keep_preset, &k) == -1, "fake.clap has no preset-discovery factory: -1");
    setenv("FAKE_ANY_FACTORY", "1", 1);
    CHECK(plain && omx_clap_host_presets(plain, keep_preset, &k) == -1,
          "a plugin factory handed back for the preset-discovery id is no preset factory: -1, and no plugin is created");
    unsetenv("FAKE_ANY_FACTORY");
    if (plain)
        omx_clap_host_binary_close(plain);
    CHECK(omx_clap_host_presets(NULL, keep_preset, &k) == -1 && omx_clap_host_entry_presets(NULL, keep_preset, &k) == -1, "no file: -1");

    CHECK(open_ok(path, SYNTH_POLY, &synth), "open %s", SYNTH_POLY);
    seen = poly_stats(path);
    if (synth && seen)
    {
        CHECK(omx_clap_host_preset_load_key(synth, CLAP_PRESET_DISCOVERY_LOCATION_PLUGIN, "ignored", "bright") == 0 &&
                  !strcmp(seen->last_preset, "1|-|bright"),
              "a PLUGIN preset loads by its key, no location handed on (%s)", seen->last_preset);
        snprintf(want, sizeof(want), "0|%s/box.fspreset|2", sub);
        snprintf(file, sizeof(file), "%s/box.fspreset", sub);
        CHECK(omx_clap_host_preset_load_key(synth, CLAP_PRESET_DISCOVERY_LOCATION_FILE, file, "2") == 0 && !strcmp(seen->last_preset, want),
              "a container's preset loads by its file and key (%s)", seen->last_preset);
        CHECK(omx_clap_host_preset_load_key(synth, CLAP_PRESET_DISCOVERY_LOCATION_PLUGIN, NULL, "missing") == -1 &&
                  omx_clap_host_preset_load_key(synth, CLAP_PRESET_DISCOVERY_LOCATION_FILE, NULL, "1") == -1 &&
                  omx_clap_host_preset_load_key(synth, 7, file, "1") == -1,
              "a refused key, a FILE location with no path and an unknown kind answer -1");
    }
    if (synth)
        omx_clap_host_close(synth);
    omx_clap_host_binary_close(binary);
    unsetenv("FAKE_SYNTH_PRESET_DIR");
    snprintf(file, sizeof(file), "rm -rf '%s'", dir);
    CHECK(system(file) == 0, "the scratch preset directory removed");
}

/*
 * The sleep never takes a voice: synth-poly answers SLEEP on every block, which would put it to sleep on its silent lane,
 * but while a note the host gave an id to is held, and inside the hold after its note off until the plugin's NOTE_END,
 * every block is processed; once its voices have ended, it sleeps.
 */
/* one block as a host runs an instance: its notes, then omx_clap_host_run_io, where the sleep is */
static void host_block(struct omx_clap_instance *instance, const midi_at_t *messages, uint32_t count, float *out_l, float *out_r)
{
    float *outputs[2] = { out_l, out_r };

    for (uint32_t i = 0; i < count; i++)
        omx_clap_host_note_in(instance, messages[i].time, messages[i].data, messages[i].size);
    omx_clap_host_run_io(instance, NULL, outputs, BLOCK);
}

static void synth_sleep_checks(const char *path)
{
    static const midi_at_t on[] = { { 0, { 0x90, 60, 100 }, 3 } };
    static const midi_at_t off[] = { { 0, { 0x80, 60, 0 }, 3 } };
    float out_l[BLOCK], out_r[BLOCK];
    struct omx_clap_instance *synth = open_synth(path, SYNTH_POLY, 2, CLAP_NOTE_DIALECT_CLAP);
    poly_stats_t *seen = (poly_stats_t *)poly_stats(path);
    uint32_t calls, b;

    if (!synth || !seen)
        return;
    synth->sleep.quiet_min_frames = 0;
    seen->status = CLAP_PROCESS_SLEEP;
    host_block(synth, on, 1, out_l, out_r);
    calls = seen->process_calls;
    for (b = 0; b < 4; b++)
        host_block(synth, NULL, 0, out_l, out_r);
    CHECK(seen->process_calls == calls + 4 && !synth->sleep.asleep, "a held note keeps a plugin that says SLEEP awake (%u)",
          seen->process_calls - calls);
    host_block(synth, off, 1, out_l, out_r);
    calls = seen->process_calls;
    for (b = 0; b < 1024u / BLOCK; b++)     /* the fake's FAKE_SYNTH_RELEASE, in blocks */
        host_block(synth, NULL, 0, out_l, out_r);
    CHECK(seen->process_calls == calls + 1024u / BLOCK - 1u, "the release after the note off is processed until its NOTE_END, the off block and three more (%u)",
          seen->process_calls - calls);
    for (b = 0; b < 2; b++)
        host_block(synth, NULL, 0, out_l, out_r);
    CHECK(synth->sleep.asleep && atomic_load(&synth->sleep.sleeps) >= 1, "once its voice has ended it sleeps (%u)",
          atomic_load(&synth->sleep.sleeps));
    seen->status = CLAP_PROCESS_CONTINUE;
    omx_clap_host_close(synth);
}

/*
 * Note output through the core, against synth-arp: a note on of key 60 on channel 2 at frame 100 sends 60, 64 and 67, a
 * step of FAKE_ARP_STEP_MS apart, each at its own frame across the blocks it falls in; the note off sends their three
 * note offs at its own frame, and the NOTE_END the arpeggiator pushes for the input note is not note output. Read after
 * every block as the audio role reads it, at every rate the contract declares, through the CLAP dialect and through
 * CLAP_EVENT_MIDI (synth-arp-midi): the same bytes at the same frames.
 */
#define ARP_STEP_MS     2.0     /* the fake's FAKE_ARP_STEP_MS */
#define ARP_OUT_MAX     16u
static uint32_t arp_blocks(struct omx_clap_instance *arp, const midi_at_t *messages, uint32_t count, uint32_t blocks,
                           struct omx_clap_note_out_event *got, uint32_t have)
{
    float out_l[BLOCK], out_r[BLOCK];
    uint32_t b;

    for (b = 0; b < blocks; b++)
    {
        run_block(arp, b == 0 ? messages : NULL, b == 0 ? count : 0, out_l, out_r);
        have += omx_clap_host_notes_out(arp, got + have, ARP_OUT_MAX - have);
    }
    return have;
}

static void synth_out_checks(const char *path, const char *id, double rate)
{
    static const midi_at_t on[] = { { 100, { 0x91, 60, 100 }, 3 } };
    static const midi_at_t off[] = { { 10, { 0x81, 60, 0 }, 3 } };
    static const uint8_t keys[] = { 60, 64, 67 };
    const int64_t step = (int64_t)lround(rate * ARP_STEP_MS / 1000.0);
    const uint32_t blocks = (uint32_t)(2 * step / BLOCK) + 2;
    struct omx_clap_note_out_event got[ARP_OUT_MAX];
    struct omx_clap_instance *arp = NULL;
    char why[OMX_CLAP_WHY_MAX];
    float out_l[BLOCK], out_r[BLOCK];
    int64_t start;
    uint32_t n, k, ok;

    CHECK(open_ok(path, id, &arp), "open %s", id);
    if (!arp)
        return;
    CHECK(arp->note_outputs == 1 && arp->note_inputs == 1, "%s: one note output read at open, beside its note input (%u, %u)", id,
          arp->note_outputs, arp->note_inputs);
    CHECK(omx_clap_host_activate(arp, rate, BLOCK, why) == 0, "%s: activate at %.0f (%s)", id, rate, why);
    omx_clap_host_publish(arp, pthread_self());
    run_block(arp, NULL, 0, out_l, out_r);
    CHECK(omx_clap_host_notes_out(arp, got, ARP_OUT_MAX) == 0, "%s @%.0f: nothing sent out before a note", id, rate);

    start = arp->stage.steady_time;
    n = arp_blocks(arp, on, 1, blocks, got, 0);
    ok = n == 3;
    for (k = 0; ok && k < 3; k++)
        ok = got[k].frame == start + 100 + (int64_t)k * step && got[k].time == (uint32_t)((100 + k * step) % BLOCK) && got[k].size == 3 &&
             got[k].data[0] == 0x91 && got[k].data[1] == keys[k] && got[k].data[2] == 100;
    CHECK(ok, "%s @%.0f: one note on gives 60, 64 and 67 at frames +100, +%lld and +%lld, each in its block (%u events; first %lld %02x %u %u)",
          id, rate, (long long)(100 + step), (long long)(100 + 2 * step), n, n ? (long long)(got[0].frame - start) : -1LL,
          n ? got[0].data[0] : 0, n ? got[0].data[1] : 0, n ? got[0].data[2] : 0);

    start = arp->stage.steady_time;
    n = arp_blocks(arp, off, 1, 1, got, 0);
    ok = n == 3;
    for (k = 0; ok && k < 3; k++)
        ok = got[k].frame == start + 10 && got[k].time == 10 && got[k].size == 3 && got[k].data[0] == 0x81 && got[k].data[1] == keys[k] &&
             got[k].data[2] == 0;
    CHECK(ok, "%s @%.0f: its note off gives their three note offs at its own frame, and the plugin's NOTE_END goes nowhere (%u events)",
          id, rate, n);
    CHECK(atomic_load(&arp->note_out->dropped) == 0 && atomic_load(&arp->note_out->unmapped) == 0,
          "%s @%.0f: nothing dropped, nothing unmapped (%u, %u)", id, rate, atomic_load(&arp->note_out->dropped),
          atomic_load(&arp->note_out->unmapped));
    omx_clap_host_close(arp);
}

static void synth_out_all(const char *path)
{
    static const int rates[] = OMX_ORACLE_FULL_RATES_INIT;
    size_t r;

    for (r = 0; r < sizeof(rates) / sizeof(rates[0]); r++)
    {
        synth_out_checks(path, SYNTH_ARP, (double)rates[r]);
        synth_out_checks(path, SYNTH_ARP_MIDI, (double)rates[r]);
    }
    CHECK(omx_clap_host_binaries_open() == 0, "the arpeggiator's binary is closed (%u open)", omx_clap_host_binaries_open());
}

static void synth_checks(const char *path)
{
    static const midi_at_t running_off[] = { { 10, { 0x90, 69, 127 }, 3 }, { 20, { 0x90, 60, 0 }, 3 }, { 40, { 0x90, 69, 0 }, 3 } };
    static const midi_at_t others[] = { { 0, { 0xb0, 1, 64 }, 3 }, { 1, { 0xe0, 0, 64 }, 3 }, { 2, { 0xc0, 5, 0 }, 2 }, { 3, { 0xf8, 0, 0 }, 1 } };
    static const midi_at_t held[] = { { 0, { 0x90, 69, 127 }, 3 } };
    midi_at_t flood[OMX_HOSTED_STAGE_NOTES_PER_BLOCK + 45];
    float out_l[BLOCK], out_r[BLOCK];
    float stop_l[BLOCK], stop_r[BLOCK];
    struct omx_clap_instance *synth;
    uint32_t i;

    CHECK(open_ok(path, SYNTH_WIDE, &synth), "%s opens: four output channels are described", SYNTH_WIDE);
    if (synth)
    {
        char why[OMX_CLAP_WHY_MAX];

        CHECK(synth->main_out.channels == 4 && synth->main_in.channels == 0, "a source of four channels");
        CHECK(omx_clap_host_activate(synth, SAMPLE_RATE, BLOCK, why) == -1 && strcmp(why, CLAP_HOST_CODE_WIDER_THAN_STRIP) == 0,
              "and the lane of two refuses it at activation (%s)", why);
        omx_clap_host_close(synth);
    }
    check_refused(path, SYNTH_NOTES, CLAP_HOST_CODE_NOTE_INPUT);
    CHECK(omx_clap_host_binaries_open() == 0, "the synth binary is closed after the refusals (%u open)", omx_clap_host_binaries_open());

    // #184: a generator, no main input and no note input, is admitted as a source: no input channel, its outputs its own
    synth = NULL;
    CHECK(open_ok(path, SILENT, &synth), "a generator with no input of any kind is admitted (%s)", SILENT);
    if (synth)
    {
        CHECK(synth->in_channels == 0 && synth->channels == 2 && synth->note_inputs == 0,
              "the generator: no main input, a stereo output, no note input (%u, %u, %u)", synth->in_channels, synth->channels, synth->note_inputs);
        CHECK(activate(synth), "the generator activates");
        omx_clap_host_publish(synth, pthread_self());
        run_block(synth, NULL, 0, out_l, out_r);
        run_block(synth, NULL, 0, out_l, out_r);
        CHECK(is_silent(out_l, 0, BLOCK) && is_silent(out_r, 0, BLOCK), "a block with no input runs; this one renders silence");
        omx_clap_host_close(synth);
    }

    synth = open_synth(path, SYNTH_AUX, 2, CLAP_NOTE_DIALECT_CLAP);
    if (synth)
    {
        CHECK(synth->aux_inputs == 1 && synth->aux_in[0].channels == 1, "an instrument's side chain is admitted, one mono input (%u inputs, %u channels)",
              synth->aux_inputs, synth->aux_in[0].channels);
        omx_clap_request_stop(&synth->stage);
        run_block(synth, NULL, 0, stop_l, stop_r);
        CHECK(omx_clap_host_unpublish(synth, 10, 1000000) == 0, "unpublish the instrument with a side chain");
        omx_clap_host_close(synth);
    }

    synth_notes_checks(path, SYNTH, 2, CLAP_NOTE_DIALECT_CLAP);
    synth_notes_checks(path, SYNTH_MIDI, 1, CLAP_NOTE_DIALECT_MIDI);
    // a port that prefers MIDI with MPE reads raw MIDI, the MPE dialect set: the synth plays from CLAP_EVENT_MIDI alone
    synth_notes_checks(path, SYNTH_MPE, 2, CLAP_NOTE_DIALECT_MIDI_MPE);
    // a port that speaks only MIDI 2.0 gets CLAP_EVENT_MIDI2: the synth plays from the translated channel voice messages;
    // so does one that also speaks CLAP and prefers MIDI 2.0
    synth_notes_checks(path, SYNTH_MIDI2, 1, CLAP_NOTE_DIALECT_MIDI2);
    synth_notes_checks(path, SYNTH_MIDI2_PREF, 2, CLAP_NOTE_DIALECT_MIDI2);
    synth_ids_checks(path);
    synth_mpe_checks(path);
    synth_voice_checks(path);
    synth_host_details_checks(path);
    synth_sleep_checks(path);

    synth = open_synth(path, SYNTH, 2, CLAP_NOTE_DIALECT_CLAP);
    if (!synth)
        return;
    run_block(synth, running_off, 3, out_l, out_r);
    CHECK(is_sine(out_l, 10, 40, 1.0, 69, 0) && is_silent(out_l, 40, BLOCK), "a note on with velocity 0 is a note off, of its own key only");
    for (i = 0; i < sizeof(others) / sizeof(others[0]); i++)
        omx_clap_host_note_in(synth, others[i].time, others[i].data, others[i].size);
    omx_clap_run_io(&synth->stage, NULL, (float *[]){ out_l, out_r }, BLOCK);
    CHECK(atomic_load(&synth->stage.notes_delivered) == 6 && atomic_load(&synth->stage.notes_unmappable) == 0,
          "controllers, bend and program change reach a note port that also declares the MIDI dialect, as CLAP_EVENT_MIDI; the clock does not (%u delivered, %u unmappable)",
          atomic_load(&synth->stage.notes_delivered), atomic_load(&synth->stage.notes_unmappable));

    // the bypass is silence for a plugin with nothing to pass through: one block of fade, then the plugin idles
    run_block(synth, held, 1, out_l, out_r);
    omx_clap_host_bypass(synth, 1);
    CHECK(omx_clap_host_bypassed(synth) == 1, "bypass 1");
    run_block(synth, NULL, 0, out_l, out_r);
    CHECK(!is_silent(out_l, 0, BLOCK) && out_l[BLOCK - 1] != 0.0f, "the block after bypass fades from the note (out[%u] = %g)", BLOCK - 1, (double)out_l[BLOCK - 1]);
    run_block(synth, NULL, 0, out_l, out_r);
    CHECK(is_silent(out_l, 0, BLOCK) && is_silent(out_r, 0, BLOCK), "steady bypass: silence");
    omx_clap_host_bypass(synth, 0);
    CHECK(omx_clap_host_bypassed(synth) == 0, "bypass 0");
    omx_clap_host_close(synth);

    // more messages than a cycle takes: the surplus is counted, never written past the array
    synth = open_synth(path, SYNTH, 2, CLAP_NOTE_DIALECT_CLAP);
    if (!synth)
        return;
    // each note on a key of its own (128 keys a channel), so no note on ends an earlier one under its id
    for (i = 0; i < OMX_HOSTED_STAGE_NOTES_PER_BLOCK + 44; i++)
    {
        flood[i].time = i % BLOCK;
        flood[i].data[0] = (uint8_t)(0x90 | (i / 128));
        flood[i].data[1] = (uint8_t)(i % 128);
        flood[i].data[2] = 100;
        flood[i].size = 3;
    }
    // the last message a note off: the note ons stop OMX_CLAP_NOTES_RESERVED short of the end, the note off arrives
    flood[OMX_HOSTED_STAGE_NOTES_PER_BLOCK + 44].time = BLOCK - 1;
    flood[OMX_HOSTED_STAGE_NOTES_PER_BLOCK + 44].data[0] = 0x80;
    flood[OMX_HOSTED_STAGE_NOTES_PER_BLOCK + 44].data[1] = 69;
    flood[OMX_HOSTED_STAGE_NOTES_PER_BLOCK + 44].data[2] = 0;
    flood[OMX_HOSTED_STAGE_NOTES_PER_BLOCK + 44].size = 3;
    run_block(synth, flood, OMX_HOSTED_STAGE_NOTES_PER_BLOCK + 45, out_l, out_r);
    CHECK(atomic_load(&synth->stage.notes_delivered) == OMX_HOSTED_STAGE_NOTES_PER_BLOCK - OMX_CLAP_NOTES_RESERVED + 1 &&
          atomic_load(&synth->stage.notes_dropped) == OMX_CLAP_NOTES_RESERVED + 44 && atomic_load(&synth->stage.releases_dropped) == 0,
          "%u note ons and a note off: %u delivered, the note off with them, %u dropped, %u of them releases", OMX_HOSTED_STAGE_NOTES_PER_BLOCK + 44,
          atomic_load(&synth->stage.notes_delivered), atomic_load(&synth->stage.notes_dropped), atomic_load(&synth->stage.releases_dropped));
    omx_clap_host_close(synth);
    CHECK(omx_clap_host_binaries_open() == 0, "synth binary closed");
}

#define MOVER           "org.omx-clap-host.test.mover"
#define MOVER_LEVEL     0
#define MOVER_MOD       1
#define MOVER_GESTURES  2
#define MOVER_TRIM      3

/* `blocks` cycles of the mover on a thread of their own, the audio role's, as a host's RT thread runs them: this thread
 * stays the main thread, never the audio role */
struct mover_cycles
{
    struct omx_clap_instance *instance;
    uint32_t blocks;
    _Atomic int go;
};

/* A cycle during a re-activation. The host's buffer-size path (omx-clap-host, effects.c) stops, deactivates and
 * activates the instance again on JACK's notification thread, under a lock of its own; the audio role never takes that
 * lock, and a cycle that lands while the instance is deactivated returns at once, runs nothing and writes nothing (the
 * stage is unbound: no lane to copy onto), so the host passes the cycle dry itself around it (effects.c process). */
struct cycle_timed { struct omx_clap_instance *instance; double ms; int dry; };
static void *cycle_timed_run(void *arg)
{
    struct cycle_timed *c = arg;
    float in_l[BLOCK], in_r[BLOCK], out_l[BLOCK], out_r[BLOCK];
    const float *inputs[2] = { in_l, in_r };
    float *outputs[2] = { out_l, out_r };
    const double t0 = now_ms();
    uint32_t i;

    for (i = 0; i < BLOCK; i++)
        in_l[i] = (float)i / BLOCK, in_r[i] = -(float)i / BLOCK, out_l[i] = out_r[i] = 7.0f;
    omx_clap_run_io(&c->instance->stage, inputs, outputs, BLOCK);
    c->ms = now_ms() - t0;
    c->dry = out_l[0] == 7.0f && out_r[0] == 7.0f;     // untouched: nothing written, nothing run
    return NULL;
}
static void test_cycle_while_deactivated(const char *path)
{
    struct omx_clap_instance *instance = NULL;
    struct cycle_timed c = { NULL, 0.0, 0 };
    pthread_t t;

    if (!open_ok(path, FAKE_PASSTHROUGH, &instance) || !activate(instance))
    {
        CHECK(0, "cycle while deactivated: the fake opens and activates");
        return;
    }
    omx_clap_host_stop(instance);
    omx_clap_host_deactivate(instance);
    c.instance = instance;
    CHECK(pthread_create(&t, NULL, cycle_timed_run, &c) == 0, "cycle while deactivated: a cycle runs on another thread");
    pthread_join(t, NULL);
    CHECK(c.ms < 100.0 && c.dry && atomic_load(&instance->stage.h.runs) == 0,
          "cycle while deactivated: it returns at once (%.1f ms), writes nothing (%d) and runs nothing (%u runs)", c.ms, c.dry,
          atomic_load(&instance->stage.h.runs));
    omx_clap_host_close(instance);
}

static void *mover_cycles_run(void *arg)
{
    struct mover_cycles *c = arg;
    float in_l[BLOCK] = { 0 }, in_r[BLOCK] = { 0 }, out_l[BLOCK], out_r[BLOCK];
    const float *inputs[2] = { in_l, in_r };
    float *outputs[2] = { out_l, out_r };
    uint32_t b;

    while (!atomic_load(&c->go))
        usleep(100);
    for (b = 0; b < c->blocks; b++)
        omx_clap_run_io(&c->instance->stage, inputs, outputs, BLOCK);
    return NULL;
}

static void mover_blocks(struct omx_clap_instance *instance, uint32_t blocks)
{
    struct mover_cycles c = { instance, blocks, 0 };
    pthread_t t;

    if (pthread_create(&t, NULL, mover_cycles_run, &c) != 0)
        return;
    if (atomic_load(&instance->stage.state) == OMX_CLAP_IDLE)
        omx_clap_host_publish(instance, t);
    else
        omx_clap_host_set_audio_thread(instance, t);
    atomic_store(&c.go, 1);
    pthread_join(t, NULL);
}

/* abi-breaker's third process returns with callee-saved registers changed: the guard puts them back, so the audio
 * thread's own loop runs all its blocks, and the first clobber is read on this thread: its registers, process, block 2 */
static void test_abi_breaker(const char *path)
{
    struct omx_clap_instance *instance = NULL;
    struct omx_abi_clobber c = { 0, 0, NULL };

    if (!open_ok(path, FAKE_ABI_BREAKER, &instance) || !activate(instance))
    {
        CHECK(0, "abi-breaker: the fake opens and activates");
        return;
    }
    CHECK(!omx_clap_host_abi_clobber(instance, &c), "abi-breaker: nothing recorded before it runs");
    mover_blocks(instance, 6);
    CHECK(atomic_load(&instance->stage.h.runs) == 6, "abi-breaker: the audio thread ran its 6 blocks (%u)",
          atomic_load(&instance->stage.h.runs));
#if defined(__aarch64__)
    const uint32_t want = OMX_ABI_X19 | (OMX_ABI_D8 << 7);
#else
    const uint32_t want = OMX_ABI_RBX | (OMX_ABI_R12 << 3);
#endif
    CHECK(omx_clap_host_abi_clobber(instance, &c) && c.mask == want && c.block == 2 && c.call && !strcmp(c.call, "process"),
          "abi-breaker: the first clobber is %#x in %s at block %llu (want %#x in process at block 2)", c.mask,
          c.call ? c.call : "-", (unsigned long long)c.block, want);
    omx_clap_host_stop(instance);
    omx_clap_host_deactivate(instance);
    CHECK(omx_clap_host_abi_clobber(instance, &c) && c.block == 2, "abi-breaker: and it is still read after a deactivate");
    omx_clap_host_close(instance);
}

/* a block that outlasts the role's timeout (FAKE_SLOW_PROCESS_MS): take_role waits until the cycle under way has left
 * the plugin, since the control thread calling the plugin then would make two threads call it at once, and says so once
 * in the log */
static void test_role_waits(const char *path)
{
    struct omx_clap_instance *instance = NULL;
    struct mover_cycles c;
    struct omx_clap_role role;
    const char *said;
    pthread_t t;
    unsigned waited;
    double t0, took;
    int in_cycle;

    if (!open_ok(path, FAKE_PASSTHROUGH, &instance) || !activate(instance))
    {
        CHECK(0, "role wait: the fake opens and activates");
        return;
    }
    c = (struct mover_cycles){ instance, 1, 0 };
    setenv("FAKE_SLOW_PROCESS_MS", "400", 1);
    if (pthread_create(&t, NULL, mover_cycles_run, &c) != 0)
    {
        unsetenv("FAKE_SLOW_PROCESS_MS");
        omx_clap_host_close(instance);
        return;
    }
    omx_clap_host_publish(instance, t);
    atomic_store(&c.go, 1);
    for (waited = 0; waited < 1000 && !atomic_load(&instance->stage.in_cycle); waited++)
        usleep(1000);
    CHECK(atomic_load(&instance->stage.in_cycle), "role wait: a 400 ms block is under way");
    t0 = now_ms();
    omx_clap_host_take_role(instance, &role);
    took = now_ms() - t0;
    in_cycle = atomic_load(&instance->stage.in_cycle);
    CHECK(!in_cycle, "role wait: take_role returns only once that block has left the plugin, past the %u us timeout (%.0f ms)",
          OMX_HOSTED_STAGE_ROLE_TIMEOUT_US, took);
    omx_clap_host_release_role(instance, &role, role.state);
    pthread_join(t, NULL);
    unsetenv("FAKE_SLOW_PROCESS_MS");
    omx_clap_host_tick(instance);
    said = omx_clap_host_log_take(instance);
    CHECK(said && strstr(said, "process") && strstr(said, "waited"), "role wait: and the wait is said in the log (%s)",
          said ? said : "NULL");
    omx_clap_host_stop(instance);
    omx_clap_host_close(instance);
}

/* an unpublish no cycle answers lasts its timeout on the monotonic clock, not the sum of its nominal sleeps (a usleep of
 * 10 us lasts 60 to 80 us, so the sum made a 1 s wait last 8 s), and leaves the plugin as it was: the cycles that come
 * later run it (they stopped it, and nothing armed it again); and one a cycle answers returns at once */
#define UNPUBLISH_CLOCK_TIMEOUT_US 200000u
static void test_unpublish_clock(const char *path)
{
    struct omx_clap_instance *instance = NULL;
    float in_l[BLOCK] = { 0 }, in_r[BLOCK] = { 0 }, out_l[BLOCK], out_r[BLOCK];
    const float *inputs[2] = { in_l, in_r };
    float *outputs[2] = { out_l, out_r };
    double t0, took;
    uint32_t runs;
    int rc;

    if (!open_ok(path, FAKE_PASSTHROUGH, &instance) || !activate(instance))
    {
        CHECK(0, "unpublish clock: the fake opens and activates");
        return;
    }
    // this thread is the audio thread: one cycle turns the armed stage PROCESSING, then no cycle runs during the wait
    omx_clap_host_publish(instance, pthread_self());
    omx_clap_run_io(&instance->stage, inputs, outputs, BLOCK);
    CHECK(atomic_load(&instance->stage.state) == OMX_CLAP_PROCESSING, "unpublish clock: the stage is processing");
    t0 = now_ms();
    rc = omx_clap_host_unpublish(instance, 10, UNPUBLISH_CLOCK_TIMEOUT_US);
    took = now_ms() - t0;
    CHECK(rc == -1, "unpublish clock: no cycle answers, so the unpublish times out (%d)", rc);
    CHECK(took >= UNPUBLISH_CLOCK_TIMEOUT_US / 1000.0 && took < 2.0 * UNPUBLISH_CLOCK_TIMEOUT_US / 1000.0,
          "unpublish clock: %u us asked with 10 us polls lasts that on the clock, under twice it (%.1f ms)", UNPUBLISH_CLOCK_TIMEOUT_US,
          took);
    runs = atomic_load(&instance->stage.h.runs);
    omx_clap_run_io(&instance->stage, inputs, outputs, BLOCK);
    omx_clap_run_io(&instance->stage, inputs, outputs, BLOCK);
    runs = atomic_load(&instance->stage.h.runs) - runs;
    CHECK(runs == 2, "unpublish clock: the 2 cycles after an unpublish that timed out run the plugin, as before it (%u did)", runs);
    // the property test's way of stopping: the stop requested, one cycle run, the unpublish answered at once
    omx_clap_request_stop(&instance->stage);
    omx_clap_run_io(&instance->stage, inputs, outputs, BLOCK);
    t0 = now_ms();
    rc = omx_clap_host_unpublish(instance, 10, 1000000);
    took = now_ms() - t0;
    CHECK(rc == 0 && took < 50.0, "unpublish clock: a cycle ran after the stop, the unpublish returns 0 at once (%d, %.1f ms)", rc, took);
    omx_clap_host_close(instance);
}

/* a carrier that does nothing but the stage's cycle, one after the other without a pause, so that what the control thread
 * asks of the stage meets one at every point of it */
struct storm
{
    struct omx_clap_instance *instance;
    _Atomic int stop;
    _Atomic uint32_t cycles;
};

static void *storm_run(void *arg)
{
    struct storm *s = arg;
    float l[BLOCK] = { 0 }, r[BLOCK] = { 0 };

    while (!atomic_load(&s->stop))
    {
        omx_clap_run(&s->instance->stage, l, r, BLOCK);
        atomic_fetch_add(&s->cycles, 1u);
    }
    return NULL;
}

/* spin until `cycles` more have ended, or `until` on the clock; nonzero when they have */
static int storm_more(struct storm *s, uint32_t cycles, double until)
{
    const uint32_t from = atomic_load(&s->cycles);

    while (atomic_load(&s->cycles) - from < cycles)
        if (now_ms() > until)
            return 0;
    return 1;
}

/* what the control thread asks while cycles run, at the moments only a second thread makes. A loop ends when its moment
 * came STORM_MET times, after STORM_ROUNDS or after STORM_MS. A promise found broken is red whether or not the moment was
 * counted; one kept is ok when its moment came, and when it never came (a machine with no processor free for the carrier)
 * the loop judged nothing, which is a SKIP that says so and no failure */
#define STORM_MET 20u
#define STORM_ROUNDS 100000u
#define STORM_MS 10000.0
#define STORM_CHECK(kept, came, ...) \
    do { \
        if (!(kept) || (came)) CHECK(kept, "role storm: " __VA_ARGS__); \
        else { printf("SKIP role storm: its moment never came, nothing is judged: " __VA_ARGS__); printf("\n"); } \
    } while (0)
static void test_role_storm(const char *path)
{
    struct omx_clap_instance *instance = NULL;
    struct storm s;
    struct omx_clap_role role;
    cpu_set_t cpus;
    pthread_t t;
    uint32_t rounds, met, called, unanswered, before, ran, idle;
    double t0;

    CPU_ZERO(&cpus);
    if (sched_getaffinity(0, sizeof(cpus), &cpus) == 0 && CPU_COUNT(&cpus) < 2)
    {
        printf("SKIP role storm: one processor, where no cycle runs beside the control thread\n");
        return;
    }
    if (!open_ok(path, FAKE_PASSTHROUGH, &instance) || !activate(instance))
    {
        CHECK(0, "role storm: the fake opens and activates");
        return;
    }
    s = (struct storm){ instance, 0, 0 };
    if (pthread_create(&t, NULL, storm_run, &s) != 0)
    {
        CHECK(0, "role storm: the carrier starts");
        omx_clap_host_close(instance);
        return;
    }

    // the role taken: the cycles go on and pass the lane through, none calls the plugin until it is given back
    omx_clap_host_publish(instance, t);
    t0 = now_ms();
    for (rounds = met = called = 0; met < STORM_MET && rounds < STORM_ROUNDS && now_ms() - t0 < STORM_MS; rounds++)
    {
        omx_clap_host_take_role(instance, &role);
        met += atomic_load(&instance->stage.in_cycle);
        before = atomic_load(&instance->stage.h.runs);
        (void)storm_more(&s, 2, t0 + STORM_MS);
        called += atomic_load(&instance->stage.h.runs) != before;
        omx_clap_host_release_role(instance, &role, role.state);
    }
    STORM_CHECK(!called, met > 0, "%u takings, %u of them with a cycle passing at once, and the plugin called in %u", rounds, met, called);

    // the stop asked with no time to wait: answered by the cycle that was there, or taken back, and then the cycles go on
    // running the plugin: never one left stopped that nothing arms, never one run after its stop_processing
    CHECK(omx_clap_host_unpublish(instance, 10, 1000000) == 0, "role storm: the stage stops");
    t0 = now_ms();
    for (rounds = met = idle = unanswered = 0;
         (met < STORM_MET || rounds < 100 * STORM_MET) && rounds < STORM_ROUNDS && now_ms() - t0 < STORM_MS; rounds++)
    {
        omx_clap_host_publish(instance, t);
        (void)storm_more(&s, 2, t0 + STORM_MS);
        if (omx_clap_host_unpublish(instance, 0, 0) == 0)
        {
            met++;
            continue;
        }
        before = atomic_load(&instance->stage.h.runs);
        idle += storm_more(&s, 2, t0 + STORM_MS) && atomic_load(&instance->stage.h.runs) == before;
        unanswered += omx_clap_host_unpublish(instance, 10, 1000000) != 0;
    }
    called = atomic_load(&instance->stage.process_errors);
    STORM_CHECK(!idle && !unanswered && !called, met > 0 && met < rounds,
                "%u stops with no time given, %u answered, the others taken back: %u left the plugin stopped, %u never answered after "
                "it, %u blocks ran after stop_processing", rounds, met, idle, unanswered, called);

    // the stop asked while the first cycle turns the armed stage PROCESSING: found armed, found running, never lost between
    t0 = now_ms();
    for (rounds = ran = idle = unanswered = 0;
         (ran < 100 * STORM_MET || idle < 100 * STORM_MET) && !unanswered && rounds < STORM_ROUNDS && now_ms() - t0 < STORM_MS; rounds++)
    {
        before = atomic_load(&instance->stage.h.runs);
        omx_clap_host_publish(instance, t);
        unanswered += omx_clap_host_unpublish(instance, 10, 1000000) != 0;
        if (atomic_load(&instance->stage.h.runs) != before)
            ran++;
        else
            idle++;
    }
    STORM_CHECK(!unanswered, ran > 0 && idle > 0,
                "%u stops asked at once after the arm, %u found the plugin started, %u not yet, %u lost", rounds, ran, idle, unanswered);

    atomic_store(&s.stop, 1);
    pthread_join(t, NULL);
    omx_clap_host_stop(instance);
    omx_clap_host_close(instance);
}

/* the plugin's log slot, written from two threads at once while the control thread drains it: every line taken is one
 * of the lines written, whole, never two mixed or cut */
#define LOG_ROUNDS 20000u
struct log_writer { struct omx_clap_instance *instance; char line[OMX_HOSTED_STAGE_LOG_BYTES]; _Atomic int *stop; };
static void *log_writer_run(void *arg)
{
    struct log_writer *w = arg;
    const clap_host_log_t *log = w->instance->host.get_extension(&w->instance->host, CLAP_EXT_LOG);
    unsigned i;

    for (i = 0; i < LOG_ROUNDS && !atomic_load(w->stop); i++)
        log->log(&w->instance->host, CLAP_LOG_INFO, w->line);
    return NULL;
}

static void test_log_slot(const char *path)
{
    struct omx_clap_instance *instance = NULL;
    struct log_writer w[2];
    _Atomic int stop = 0;
    pthread_t t[2];
    unsigned taken = 0, mixed = 0, i;
    char bad[OMX_HOSTED_STAGE_LOG_BYTES] = "";

    if (!open_ok(path, FAKE_PASSTHROUGH, &instance))
    {
        CHECK(0, "log slot: the fake opens");
        return;
    }
    for (i = 0; i < 2; i++)
    {
        w[i].instance = instance;
        w[i].stop = &stop;
        memset(w[i].line, i ? 'b' : 'a', sizeof(w[i].line) - 1);
        w[i].line[sizeof(w[i].line) - 1] = '\0';
        if (pthread_create(&t[i], NULL, log_writer_run, &w[i]) != 0)
            atomic_store(&stop, 1);
    }
    for (i = 0; i < 4 * LOG_ROUNDS; i++)
    {
        const char *said;

        omx_clap_host_tick(instance);
        said = omx_clap_host_log_take(instance);
        if (!said)
            continue;
        taken++;
        if (strcmp(said, w[0].line) && strcmp(said, w[1].line))
        {
            if (!mixed++)
                snprintf(bad, sizeof(bad), "%.40s", said);
        }
    }
    atomic_store(&stop, 1);
    pthread_join(t[0], NULL);
    pthread_join(t[1], NULL);
    CHECK(taken > 0 && mixed == 0, "log slot: %u lines taken while two threads logged, each whole (%u mixed or cut: %s)", taken, mixed,
          bad);
    omx_clap_host_close(instance);
}

/* the registers the fake's breakers change (abi-breaker's process, FAKE_ABI_BREAK's calls) */
#if defined(__aarch64__)
#define ABI_BROKEN (OMX_ABI_X19 | (OMX_ABI_D8 << 7))
#else
#define ABI_BROKEN (OMX_ABI_RBX | (OMX_ABI_R12 << 3))
#endif

/* a copy of the fake under a path of its own, so its binary is loaded and its entry called afresh */
static int fake_copy(const char *path, char *copy, size_t size)
{
    char dir[] = "/tmp/omx-clap-abi.XXXXXX";
    FILE *from, *to;
    char buf[65536];
    size_t n;
    int ok = 1;

    if (!mkdtemp(dir))
        return 0;
    snprintf(copy, size, "%s/fake.clap", dir);
    from = fopen(path, "rb");
    to = fopen(copy, "wb");
    if (!from || !to)
        ok = 0;
    while (ok && (n = fread(buf, 1, sizeof(buf), from)) > 0)
        ok = fwrite(buf, 1, n, to) == n;
    if (from)
        fclose(from);
    if (to && fclose(to) != 0)
        ok = 0;
    return ok;
}

static void fake_copy_remove(const char *copy)
{
    char dir[PATH_MAX];
    char *slash;

    snprintf(dir, sizeof(dir), "%s", copy);
    unlink(copy);
    if ((slash = strrchr(dir, '/')))
        *slash = '\0';
    rmdir(dir);
}

/* the instance's first clobber is `call` with the breakers' registers */
static void abi_named_recorded(struct omx_clap_instance *instance, const char *call, const char *what)
{
    struct omx_abi_clobber c = { 0, 0, NULL };

    CHECK(omx_clap_host_abi_clobber(instance, &c) && c.mask == ABI_BROKEN && c.call && !strcmp(c.call, call),
          "abi %s: recorded in the instance's guard as %s (%#x in %s, want %#x)", what, call, c.mask, c.call ? c.call : "-",
          ABI_BROKEN);
}

/* FAKE_ABI_BREAK names a plugin call that returns with callee-saved registers changed: every call the host makes of the
 * plugin is guarded and recorded in the instance's guard under its own name, the parameter contract's at the open and
 * the layout pin's on the control thread; the binary's entry, called before any instance exists, and the factory's
 * create_plugin are recorded in each instance made from it */
static void test_abi_named(const char *path)
{
    static const struct { const char *arm, *call; int fresh; } at_open[] = {
        { "contract.version", "contract.version", 0 },
        { "contract.get", "contract.get", 0 },
        { "factory.create_plugin", "factory.create_plugin", 0 },
        { "entry.init", "entry.init", 1 },
        { "entry.get_factory", "entry.get_factory", 1 },
    };
    static const char *const in_pin[] = { "params.count", "params.get_info" };
    struct omx_clap_instance *instance;
    char hex[PHD_SHA256_HEX_LEN + 1];
    char copy[PATH_MAX];
    size_t i;

    setenv("FAKE_CONTRACT", "good", 1);
    for (i = 0; i < sizeof(at_open) / sizeof(at_open[0]); i++)
    {
        const char *open_path = path;

        if (at_open[i].fresh)
        {
            if (!fake_copy(path, copy, sizeof(copy)))
            {
                CHECK(0, "abi %s: a copy of the fake for a fresh entry", at_open[i].arm);
                continue;
            }
            open_path = copy;
        }
        instance = NULL;
        setenv("FAKE_ABI_BREAK", at_open[i].arm, 1);
        CHECK(open_ok(open_path, FAKE_PASSTHROUGH, &instance), "abi %s: the fake opens, the call broken", at_open[i].arm);
        unsetenv("FAKE_ABI_BREAK");
        if (instance)
        {
            abi_named_recorded(instance, at_open[i].call, at_open[i].arm);
            omx_clap_host_close(instance);
        }
        if (at_open[i].fresh)
            fake_copy_remove(copy);
    }
    for (i = 0; i < sizeof(in_pin) / sizeof(in_pin[0]); i++)
    {
        instance = NULL;
        if (!open_ok(path, FAKE_PASSTHROUGH, &instance))
        {
            CHECK(0, "abi %s: the fake opens", in_pin[i]);
            continue;
        }
        setenv("FAKE_ABI_BREAK", in_pin[i], 1);
        CHECK(layout_pin_write(OMX_ABI_GUARD_OF(instance), instance->plugin, instance->params, NULL, NULL, hex) == 0,
              "abi %s: the layout is pinned, the call broken", in_pin[i]);
        unsetenv("FAKE_ABI_BREAK");
        abi_named_recorded(instance, in_pin[i], in_pin[i]);
        omx_clap_host_close(instance);
    }
    unsetenv("FAKE_CONTRACT");
}

static void mover_block(struct omx_clap_instance *instance)
{
    mover_blocks(instance, 1);
}

/* the mover opened under FAKE_MOVER `action` and FAKE_MOVER_FLOOD `flood` (NULL: unset), activated and run `blocks` blocks */
static struct omx_clap_instance *mover_run(const char *path, const char *action, const char *flood, uint32_t blocks)
{
    struct omx_clap_instance *instance = NULL;

    if (action)
        setenv("FAKE_MOVER", action, 1);
    else
        unsetenv("FAKE_MOVER");
    if (flood)
        setenv("FAKE_MOVER_FLOOD", flood, 1);
    else
        unsetenv("FAKE_MOVER_FLOOD");
    CHECK(open_ok(path, MOVER, &instance), "open %s (FAKE_MOVER %s, FAKE_MOVER_FLOOD %s)", MOVER, action ? action : "unset",
          flood ? flood : "unset");
    if (!instance)
        return NULL;
    CHECK(activate(instance), "activate the mover");
    mover_blocks(instance, blocks);
    return instance;
}

/* a plugin with no audio port at all (tests/fault-17.clap: a note input, a note output, no clap.audio-ports) is hosted as
 * a pass-through tool, the host's placement: a stereo main pair named for it, the strip's audio through the stage bit for
 * bit, in place and on a lane with separate buffers, the plugin handed no audio and run for its notes alone, its
 * latency none (#270) */
static void tool_checks(const char *path)
{
    static const midi_at_t on[] = { { 10, { 0x90, 60, 100 }, 3 } };
    struct omx_clap_instance *in = NULL;
    float in_l[BLOCK], in_r[BLOCK], out_l[BLOCK], out_r[BLOCK], l[BLOCK], r[BLOCK];
    const float *inputs[2] = { in_l, in_r };
    float *outputs[2] = { out_l, out_r };
    double value = -1.0;
    uint32_t i, b;

    CHECK(open_ok(path, "org.openmixer.fault.17", &in), "a plugin with no audio port at all opens: a pass-through tool");
    if (!in)
        return;
    CHECK(in->passthrough == 1 && in->in_channels == 2 && in->channels == 2,
          "the host's placement: a stereo pair on both sides (passthrough %u, %u in, %u out)", in->passthrough, in->in_channels, in->channels);
    CHECK(strcmp(in->main_in.name, "in (passthrough: host)") == 0 && strcmp(in->main_out.name, "out (passthrough: host)") == 0
          && in->main_in.kind == OMX_CLAP_PORT_STEREO && in->main_out.kind == OMX_CLAP_PORT_STEREO,
          "the pair is named for it, stereo (\"%s\", \"%s\")", in->main_in.name, in->main_out.name);
    CHECK(in->audio_ports == NULL && in->note_inputs == 1 && in->aux_inputs == 0 && in->aux_outputs == 0,
          "no audio-ports extension, one note input, nothing auxiliary");
    CHECK(activate(in), "the tool activates");
    CHECK(in->latency && in->latency->get(in->plugin) == 64 && omx_clap_host_latency(in) == 0,
          "its latency is none: the 64 frames it declares apply to its notes, the audio it does not touch has none (%u)", omx_clap_host_latency(in));
    omx_clap_host_tick(in);
    {
        const char *line = omx_clap_host_log_take(in);

        CHECK(line && strstr(line, "passthrough: host") && strstr(line, "64 frames"),
              "the activation says so on the log (\"%s\")", line ? line : "");
    }
    CHECK(in->stage.proc.audio_inputs_count == 0 && in->stage.proc.audio_outputs_count == 0,
          "the plugin is handed no audio buffer (%u in, %u out)", in->stage.proc.audio_inputs_count, in->stage.proc.audio_outputs_count);
    omx_clap_host_publish(in, pthread_self());
    memset(in_l, 0, sizeof(in_l));
    memset(in_r, 0, sizeof(in_r));
    omx_clap_host_run_io(in, inputs, outputs, BLOCK);    // the arming cycle: the stage is processing from here on
    CHECK(atomic_load(&in->stage.state) == OMX_CLAP_PROCESSING, "the stage processes: what follows is the plugin's path, not the dry one");
    for (b = 0; b < 4; b++)
    {
        for (i = 0; i < BLOCK; i++)
        {
            in_l[i] = (float)(b * BLOCK + i) * 1e-3f - 0.5f;
            in_r[i] = -in_l[i] * 0.75f;
        }
        omx_clap_host_run_io(in, inputs, outputs, BLOCK);
        if (memcmp(out_l, in_l, sizeof(in_l)) != 0 || memcmp(out_r, in_r, sizeof(in_r)) != 0)
            break;
    }
    CHECK(b == 4, "a lane with separate buffers: the input is on the output bit for bit, four blocks (%u of them matched)", b);
    memcpy(l, in_l, sizeof(l));
    memcpy(r, in_r, sizeof(r));
    omx_clap_host_run(in, l, r, BLOCK);
    CHECK(memcmp(l, in_l, sizeof(l)) == 0 && memcmp(r, in_r, sizeof(r)) == 0, "in place: the lane is untouched bit for bit");
    omx_clap_host_note_in(in, on[0].time, on[0].data, on[0].size);
    omx_clap_host_run_io(in, inputs, outputs, BLOCK);
    CHECK(omx_clap_host_param_value(in, 1, &value) == 0 && value == 1.0,
          "the plugin runs for its notes: the note on reached it (notes %g)", value);
    CHECK(atomic_load(&in->stage.notes_delivered) == 1 && atomic_load(&in->stage.notes_dropped) == 0,
          "one note delivered, none dropped (%u, %u)", atomic_load(&in->stage.notes_delivered), atomic_load(&in->stage.notes_dropped));
    CHECK(memcmp(out_l, in_l, sizeof(in_l)) == 0 && memcmp(out_r, in_r, sizeof(in_r)) == 0, "and the audio still passes through untouched");
    CHECK(atomic_load(&in->stage.h.rendered_wet) != 0, "the block was the plugin's, rendered wet (the pass-through is the stage's, not the dry path's)");
    omx_clap_host_close(in);
}

/* the same tool under the defaults, the warm-up on (as the openmixer engine keeps it): a process of its own, since the
 * configuration is once per process. The warm-up primes the stage through the same block the RT runs, on a stage that
 * hands the plugin no buffer. Returns the failures. */
static int tool_warmup_checks(const char *path)
{
    struct omx_clap_host_config config;
    struct omx_clap_instance *in = NULL;
    float in_l[BLOCK], in_r[BLOCK], out_l[BLOCK], out_r[BLOCK];
    const float *inputs[2] = { in_l, in_r };
    float *outputs[2] = { out_l, out_r };
    uint32_t i;

    omx_clap_host_config_default(&config);
    CHECK(config.warmup == 1, "the default configuration warms up");
    config.note_inputs = 1;
    CHECK(omx_clap_host_configure(&config) == 0, "configured with the warm-up on");
    CHECK(open_ok(path, "org.openmixer.fault.17", &in), "warm-up on: the pass-through tool opens");
    if (!in)
        return 1;
    CHECK(activate(in), "warm-up on: the tool activates, the warm-up primed through a stage with no plugin buffer");
    omx_clap_host_publish(in, pthread_self());
    for (i = 0; i < BLOCK; i++)
    {
        in_l[i] = (float)i * 1e-3f;
        in_r[i] = -in_l[i];
    }
    omx_clap_host_run_io(in, inputs, outputs, BLOCK);
    omx_clap_host_run_io(in, inputs, outputs, BLOCK);
    CHECK(memcmp(out_l, in_l, sizeof(in_l)) == 0 && memcmp(out_r, in_r, sizeof(in_r)) == 0, "warm-up on: the lane passes through bit for bit");
    omx_clap_host_close(in);
    return g_failures;
}

/* the plugin's own parameter events, the host's modulation and gestures, rescans, clears and the plugin's text */
static void mover_checks(const char *path)
{
    struct omx_clap_instance *instance;
    struct omx_clap_param_event ev[OMX_CLAP_PARAM_OUT_DEPTH + 8];
    struct omx_clap_param_row row;
    char text[32];
    double value, applied;
    uint32_t n;

    instance = mover_run(path, NULL, NULL, 7);
    if (!instance)
        return;
    CHECK(omx_clap_host_param_events_take(instance, ev, 8) == 0, "nothing to take before the plugin moves");
    mover_block(instance);
    n = omx_clap_host_param_events_take(instance, ev, 8);
    CHECK(n == 3 && ev[0].kind == OMX_CLAP_PARAM_EVENT_GESTURE_BEGIN && ev[0].id == MOVER_LEVEL
          && ev[1].kind == OMX_CLAP_PARAM_EVENT_VALUE && ev[1].id == MOVER_LEVEL && ev[1].value == 0.75
          && ev[2].kind == OMX_CLAP_PARAM_EVENT_GESTURE_END && ev[2].id == MOVER_LEVEL,
          "the plugin's move, in order: gesture begin, the value 0.75, gesture end (%u events)", n);
    CHECK(omx_clap_host_param_events_take(instance, ev, 8) == 0 && omx_clap_host_param_events_dropped(instance) == 0,
          "taken once, none dropped");
    CHECK(omx_clap_host_param_read(instance, MOVER_LEVEL, &value) == 0 && value == 0.75, "the plugin holds 0.75 (%g)", value);
    CHECK(atomic_load(&instance->stage.plugin_changed) == 1 && atomic_load(&instance->stage.out_events_seen) == 3,
          "the stage still counts the events (%u) and marks the read-back due", atomic_load(&instance->stage.out_events_seen));

    // modulation: the plugin hears the amount, its set value stays
    CHECK(omx_clap_host_param_modulate(instance, MOVER_LEVEL, 0.25) == 0, "modulate level by 0.25");
    CHECK(omx_clap_host_param_modulate(instance, MOVER_TRIM, 0.25) == -1, "trim is not modulatable: refused");
    CHECK(omx_clap_host_param_modulate(instance, MOVER_MOD, 0.25) == -1, "a read-only parameter: refused");
    CHECK(omx_clap_host_param_modulate(instance, MOVER_LEVEL, NAN) == -1, "a NaN amount: refused");
    mover_block(instance);
    CHECK(omx_clap_host_param_read(instance, MOVER_MOD, &value) == 0 && value == 0.25, "the plugin heard the amount 0.25 (%g)", value);
    CHECK(omx_clap_host_param_read(instance, MOVER_LEVEL, &value) == 0 && value == 0.75,
          "and its set value is what it was, 0.75 (%g)", value);
    CHECK(omx_clap_host_param_compare(instance, MOVER_LEVEL, &applied) == -1,
          "a modulation writes no read-back shadow: nothing was delivered to compare");

    // the host's own gesture around a write: the plugin sees begin, the value, end
    CHECK(omx_clap_host_param_gesture(instance, MOVER_LEVEL, 1) == 0 && omx_clap_host_param_write(instance, MOVER_LEVEL, 0.6) == 0
          && omx_clap_host_param_gesture(instance, MOVER_LEVEL, 0) == 0, "a host gesture around a write, queued");
    CHECK(omx_clap_host_param_gesture(instance, MOVER_MOD, 1) == -1, "no gesture on a read-only parameter");
    mover_block(instance);
    CHECK(omx_clap_host_param_read(instance, MOVER_GESTURES, &value) == 0 && value == 2.0
          && omx_clap_host_param_read(instance, MOVER_LEVEL, &applied) == 0 && applied == 0.6,
          "the plugin saw two gestures (%g) and the value between them (%g)", value, applied);

    // the plugin's text
    CHECK(omx_clap_host_param_text(instance, MOVER_LEVEL, 0.75, text, sizeof(text)) == 0 && strcmp(text, "75%") == 0,
          "the plugin's text for 0.75 is %s", text);
    CHECK(omx_clap_host_param_parse(instance, MOVER_LEVEL, "40%", &value) == 0 && value == 0.4, "and it reads 40%% as %g", value);
    CHECK(omx_clap_host_param_text(instance, MOVER_TRIM, 0.5, text, sizeof(text)) == -1
          && omx_clap_host_param_parse(instance, MOVER_LEVEL, "loud", &value) == -1 && omx_clap_host_param_text(instance, 99, 0.5, text, sizeof(text)) == -1,
          "no text where the plugin has none, nor for an unknown id");
    idle(instance);
    CHECK(omx_clap_host_params_rescanned(instance) == 0, "no rescan without FAKE_MOVER");
    CHECK(atomic_load(&instance->thread_violations) == 0, "no host call off its thread (%u)", atomic_load(&instance->thread_violations));
    omx_clap_host_close(instance);

    // a rescan of the info: the row answers the new name, the flag is there once
    instance = mover_run(path, "info", NULL, 8);
    if (instance)
    {
        idle(instance);     // on_main_thread: the rename and the rescan
        CHECK(omx_clap_host_tick(instance) == 0 && omx_clap_host_params_rescanned(instance) == CLAP_PARAM_RESCAN_INFO,
              "params.rescan(INFO) is seen once, and asks for no restart");
        CHECK(omx_clap_host_params_rescanned(instance) == 0, "and read once");
        CHECK(omx_clap_host_param_row_of(instance, MOVER_LEVEL, &row) == 0 && strcmp(row.name, "gain") == 0,
              "the row answers the new name (%s)", row.name);
        omx_clap_host_close(instance);
    }

    // R3: the contract a rescan finds is the one the open trusted, or the instance is uncontracted from then on
    setenv("FAKE_MOVER_CONTRACT", "keep", 1);
    instance = mover_run(path, "info", NULL, 8);
    if (instance)
    {
        uint32_t version = 0;
        const char *why = NULL;
        struct omx_clap_param_meaning m;

        CHECK(omx_clap_host_param_contract(instance, &version, &why) == 1 && version == 1, "keep: the mover is contracted at open");
        idle(instance);     // on_main_thread: the rename and the rescan
        omx_clap_host_tick(instance);
        CHECK(omx_clap_host_param_contract(instance, &version, &why) == 1 && version == 1,
              "keep: a rescan that renames only the display name keeps the contract (%s)", why ? why : "NULL");
        CHECK(omx_clap_host_param_meaning(instance, MOVER_LEVEL, &m) == 0 && strcmp(m.symbol, "level") == 0,
              "keep: level's meaning is still level (%s)", m.symbol);
        omx_clap_host_close(instance);
    }
    setenv("FAKE_MOVER_CONTRACT", "follow", 1);
    instance = mover_run(path, "info", NULL, 8);
    if (instance)
    {
        uint32_t version = 0;
        const char *why = NULL, *said;
        struct omx_clap_param_meaning m;

        CHECK(omx_clap_host_param_contract(instance, &version, &why) == 1 && version == 1, "follow: the mover is contracted at open");
        idle(instance);     // on_main_thread: the rename, the symbol with it, and the rescan
        omx_clap_host_tick(instance);
        CHECK(omx_clap_host_param_contract(instance, &version, &why) == 0 && version == 0 && why && strncmp(why, "R3", 2) == 0,
              "follow: a rescan that changes a parameter's identity is refused, R3 (%s)", why ? why : "NULL");
        CHECK(omx_clap_host_param_meaning(instance, MOVER_LEVEL, &m) == -1, "follow: no meaning for level any more, old or new");
        omx_clap_host_tick(instance);
        said = omx_clap_host_log_take(instance);
        CHECK(said && strstr(said, "parameter contract is not trusted") && strstr(said, "R3"), "follow: said in the log (%s)",
              said ? said : "NULL");
        omx_clap_host_close(instance);
    }
    unsetenv("FAKE_MOVER_CONTRACT");

    // a rescan of everything while active: a restart
    instance = mover_run(path, "all", NULL, 8);
    if (instance)
    {
        omx_clap_host_tick(instance);       // on_main_thread: the rescan
        CHECK(omx_clap_host_tick(instance) == 1, "params.rescan(ALL) while active asks for a restart");
        CHECK(omx_clap_host_params_rescanned(instance) == CLAP_PARAM_RESCAN_ALL, "and is seen");
        CHECK(omx_clap_host_restart(instance) == 0 && omx_clap_host_tick(instance) == 0 && instance->active, "the restart ran");
        omx_clap_host_close(instance);
    }

    // a clear of everything: the host drops its read-back of the parameter
    instance = mover_run(path, "clear", NULL, 2);
    if (instance)
    {
        CHECK(param_set(instance, MOVER_LEVEL, 0.3) == 0, "write level 0.3 before the clear");
        mover_block(instance);
        CHECK(omx_clap_host_param_compare(instance, MOVER_LEVEL, &applied) == 1, "its read-back holds");
        mover_blocks(instance, 6);
        omx_clap_host_tick(instance);       // on_main_thread: the clear
        CHECK(omx_clap_host_param_compare(instance, MOVER_LEVEL, &applied) == -1, "params.clear(ALL): the host's read-back is gone");
        omx_clap_host_close(instance);
    }

    // more events than the ring holds: the surplus is dropped and counted, the ring keeps the first
    instance = mover_run(path, NULL, "300", 8);
    if (instance)
    {
        n = omx_clap_host_param_events_take(instance, ev, OMX_CLAP_PARAM_OUT_DEPTH + 8);
        CHECK(n == OMX_CLAP_PARAM_OUT_DEPTH && omx_clap_host_param_events_dropped(instance) == 303 - OMX_CLAP_PARAM_OUT_DEPTH,
              "303 events into a ring of %u: %u taken, %u dropped", OMX_CLAP_PARAM_OUT_DEPTH, n,
              omx_clap_host_param_events_dropped(instance));
        CHECK(ev[0].kind == OMX_CLAP_PARAM_EVENT_GESTURE_BEGIN && ev[3].kind == OMX_CLAP_PARAM_EVENT_VALUE && ev[3].id == MOVER_TRIM,
              "in order from the first");
        omx_clap_host_close(instance);
    }
    unsetenv("FAKE_MOVER_FLOOD");
    CHECK(omx_clap_host_binaries_open() == 0, "mover binary closed");
}

/* a value that is not a number never reaches the plugin: refused, the held value untouched, the stage still sounding, and a
 * valid write after it lands */
static void nonfinite_write_checks(const char *path)
{
    struct omx_clap_instance *in = NULL;
    float l[BLOCK], r[BLOCK], ol[BLOCK], or_[BLOCK];
    const float *inputs[2] = { l, r };
    float *outputs[2] = { ol, or_ };
    double value = 0.0, held;
    uint32_t delivered, b;

    CHECK(open_ok(path, PLUGIN_ID, &in) && activate(in), "open and activate for the non-finite writes");
    if (!in)
        return;
    omx_clap_host_publish(in, pthread_self());
    CHECK(param_set(in, PARAM_TIME_MS, 7.0) == 0, "param_set %u = 7.0", PARAM_TIME_MS);
    fill_tone(l, BLOCK, 0, 0.5f);
    memcpy(r, l, sizeof(l));
    omx_clap_run_io(&in->stage, inputs, outputs, BLOCK);
    CHECK(param_get(in, PARAM_TIME_MS, &held) == 0 && held == 7.0, "held at %g", held);
    delivered = atomic_load(&in->stage.events_delivered);

    CHECK(omx_clap_host_param_write(in, PARAM_TIME_MS, NAN) == -1, "a NaN write is refused");
    CHECK(omx_clap_host_param_write(in, PARAM_TIME_MS, INFINITY) == -1 && omx_clap_host_param_write(in, PARAM_TIME_MS, -INFINITY) == -1,
          "and so are both infinities");
    CHECK(param_get(in, PARAM_TIME_MS, &value) == 0 && value == 7.0, "param_get %u = %g: the refused writes left it at 7", PARAM_TIME_MS, value);
    for (b = 0; b < 8; b++)
    {
        fill_tone(l, BLOCK, b * BLOCK, 0.5f);
        memcpy(r, l, sizeof(l));
        omx_clap_run_io(&in->stage, inputs, outputs, BLOCK);
        CHECK(all_finite(ol, BLOCK) && all_finite(or_, BLOCK), "block %u after the refused NaN: output finite", b);
    }
    CHECK(atomic_load(&in->stage.state) == OMX_CLAP_PROCESSING, "the stage keeps processing after the refused NaN (state %u)", atomic_load(&in->stage.state));
    CHECK(atomic_load(&in->stage.events_delivered) == delivered, "no event was made of the refused writes (%u delivered)", atomic_load(&in->stage.events_delivered));
    CHECK(param_set(in, PARAM_TIME_MS, 9.0) == 0, "a valid write after them is accepted");
    omx_clap_run_io(&in->stage, inputs, outputs, BLOCK);
    CHECK(param_get(in, PARAM_TIME_MS, &value) == 0 && value == 9.0 && atomic_load(&in->stage.events_delivered) == delivered + 1,
          "param_get %u = %g, %u delivered", PARAM_TIME_MS, value, atomic_load(&in->stage.events_delivered));
    omx_clap_host_close(in);
}

/* what the fake plugin proves, with a real plugin beside it or none */
static void fake_checks(const char *path)
{
    configuration_checks(path);
    fake_plugin_checks(path);
    t_layout_description(path);
    t_main_widths(path);
    t_sleep_bypass(path);
    t_values_while_dry(path);
    t_settle_ends_with_the_block(path);
    t_properties_at_load(path);
    t_properties_while_dry(path);
    t_values_while_playing(path);
    t_request_layout(path);
    t_bounce_at_limits(path);
}

int main(int argc, char **argv)
{
    const char *path = argc > 1 ? argv[1] : NULL;
    const char *fake_path = argc > 2 ? argv[2] : NULL;
    const char *synth_path = argc > 3 ? argv[3] : NULL;
    const char *mover_path = argc > 4 ? argv[4] : NULL;
    const char *tool_path = argc > 5 ? argv[5] : NULL;
    struct omx_clap_instance *first = NULL, *second = NULL;
    float in_l[BLOCK], in_r[BLOCK], out_l[BLOCK], out_r[BLOCK];
    const float *inputs[2] = { in_l, in_r };
    float *outputs[2] = { out_l, out_r };
    float max_diff = 0.0f;
    double elapsed;
    int finite = 1;
    uint32_t b, i;
    double value;
    static uint8_t state[OMX_HOSTED_STAGE_STATE_MAX_BYTES];
    size_t state_length = 0;

    setvbuf(stdout, NULL, _IOLBF, 0);   // a contract that ends the program leaves the lines before it in the log
    if (!path)
    {
        fprintf(stderr, "usage: %s <omx-delay.clap | -> [fake.clap [fake_synth.clap [fake_mover.clap [fault-17.clap]]]]\n", argv[0]);
        return 2;
    }
    if (fake_path)
    {
        // a process of its own, configured once, for a lane of any width
        int status = 0;
        pid_t pid;

        fflush(stdout);
        pid = fork();
        if (pid == 0)
        {
            const int failures = lane_any_checks(fake_path);

            fflush(stdout);
            _exit(failures ? 1 : 0);
        }
        waitpid(pid, &status, 0);
        CHECK(WIFEXITED(status) && WEXITSTATUS(status) == 0, "a process configured for a lane of any width activates the wide pair (status %d)", status);
    }
    if (tool_path)
    {
        // a process of its own with the warm-up on: the pass-through tool through the warm-up's block
        int status = 0;
        pid_t pid;

        fflush(stdout);
        pid = fork();
        if (pid == 0)
        {
            const int failures = tool_warmup_checks(tool_path);

            fflush(stdout);
            _exit(failures ? 1 : 0);
        }
        waitpid(pid, &status, 0);
        CHECK(WIFEXITED(status) && WEXITSTATUS(status) == 0,
              "a process with the warm-up on activates and runs the pass-through tool (status %d)", status);
    }
    CHECK(configure() == 0, "the process is configured as the isolated host");
    if (strcmp(path, "-") == 0)
    {
        if (!fake_path)
        {
            fprintf(stderr, "%s: '-' needs the fake plugin\n", argv[0]);
            return 2;
        }
        fake_checks(fake_path);
        test_cycle_while_deactivated(fake_path);
        test_abi_breaker(fake_path);
        test_role_waits(fake_path);
        test_unpublish_clock(fake_path);
        test_role_storm(fake_path);
        test_log_slot(fake_path);
        test_abi_named(fake_path);
        contract_checks(fake_path);
        unoffered_checks(fake_path);
        if (synth_path)
        {
            synth_checks(synth_path);
            synth_out_all(synth_path);
            synth_presets_checks(synth_path, fake_path);
        }
        if (mover_path)
            mover_checks(mover_path);
        if (tool_path)
            tool_checks(tool_path);
        return report("clap host test ok");
    }

    CHECK(open_ok(path, PLUGIN_ID, &first), "open %s#%s", path, PLUGIN_ID);
    if (!first)
        return 1;

    CHECK(first->params != NULL, "params extension");
    CHECK(delay_params_named(first), "the plugin names one bypass (CLAP_PARAM_IS_BYPASS, id %u), one Time (id %u), one Mix (id %u)",
          PARAM_BYPASS, PARAM_TIME_MS, PARAM_MIX);
    CHECK(first->audio_ports != NULL, "audio-ports extension");
    CHECK(first->state != NULL, "state extension");
    CHECK(first->latency != NULL, "latency extension");
    printf("     preset-load extension: %s\n", first->preset_load ? "present" : "absent");
    CHECK(first->in_channels == 2 && first->channels == 2, "main ports: %u in, %u out", first->in_channels, first->channels);

    CHECK(activate(first), "activate at %.0f / %u", SAMPLE_RATE, BLOCK);
    printf("     latency: %u frames\n", omx_clap_host_latency(first));

    CHECK(param_set(first, 99, 1.0) == -1, "unknown id 99 refused");
    CHECK(param_set(first, PARAM_BYPASS, 1.0) == -1, "the bypass id is not a param_set target");
    CHECK(!omx_clap_host_param_is_row(first, PARAM_BYPASS) && omx_clap_host_param_readable(first, PARAM_BYPASS), "and is no row, though readable");

    omx_clap_host_publish(first, pthread_self());

    CHECK(param_set(first, PARAM_MIX, 1.0) == 0, "param_set %u = 1.0", PARAM_MIX);
    CHECK(param_set(first, PARAM_TIME_MS, 5.0) == 0, "param_set %u = 5.0", PARAM_TIME_MS);
    CHECK(param_get(first, PARAM_MIX, &value) == 0 && value == 1.0, "param_get %u = %g before any cycle ran", PARAM_MIX, value);

    for (b = 0; b < BLOCKS; b++)
    {
        fill_tone(in_l, BLOCK, b * BLOCK, 0.5f);
        memcpy(in_r, in_l, sizeof(in_l));
        omx_clap_run_io(&first->stage, inputs, outputs, BLOCK);
        finite = finite && all_finite(out_l, BLOCK) && all_finite(out_r, BLOCK);
        for (i = 0; i < BLOCK; i++)
        {
            const float d = fabsf(out_l[i] - in_l[i]);
            if (d > max_diff)
                max_diff = d;
        }
    }
    CHECK(finite, "%u blocks of %u frames: every output sample finite", BLOCKS, BLOCK);
    CHECK(max_diff > 1e-3f, "output differs from input (max |out - in| = %g)", (double)max_diff);
    CHECK(atomic_load(&first->stage.h.runs) == BLOCKS, "process called %u times", atomic_load(&first->stage.h.runs));
    CHECK(atomic_load(&first->stage.events_delivered) == 2, "%u parameter events delivered", atomic_load(&first->stage.events_delivered));
    CHECK(atomic_load(&first->stage.process_errors) == 0, "%u process errors", atomic_load(&first->stage.process_errors));
    CHECK(atomic_load(&first->thread_violations) == 0, "%u thread-check violations", atomic_load(&first->thread_violations));

    CHECK(param_get(first, PARAM_MIX, &value) == 0 && value == 1.0, "param_get %u = %g", PARAM_MIX, value);
    CHECK(param_get(first, PARAM_TIME_MS, &value) == 0 && value == 5.0, "param_get %u = %g", PARAM_TIME_MS, value);

    idle(first);
    CHECK(param_set(first, PARAM_TIME_MS, 7.0) == 0, "param_set %u = 7.0 while processing", PARAM_TIME_MS);
    elapsed = now_ms();
    CHECK(param_get(first, PARAM_TIME_MS, &value) == 0 && value == 7.0, "param_get %u = %g with no cycle running", PARAM_TIME_MS, value);
    elapsed = now_ms() - elapsed;
    CHECK(elapsed < 100.0, "answered in %.1f ms with no cycle coming", elapsed);
    elapsed = now_ms();
    idle(first);
    elapsed = now_ms() - elapsed;
    CHECK(elapsed < 100.0, "the idle tick returns in %.1f ms with no cycle coming", elapsed);
    fill_tone(in_l, BLOCK, 0, 0.5f);
    memcpy(in_r, in_l, sizeof(in_l));
    omx_clap_run_io(&first->stage, inputs, outputs, BLOCK);
    CHECK(atomic_load(&first->stage.state) == OMX_CLAP_PROCESSING && atomic_load(&first->stage.h.runs) == BLOCKS + 1, "the next cycle processes again (state %u, %u runs)",
          atomic_load(&first->stage.state), atomic_load(&first->stage.h.runs));
    CHECK(atomic_load(&first->stage.events_delivered) == 3, "%u parameter events delivered", atomic_load(&first->stage.events_delivered));
    CHECK(atomic_load(&first->thread_violations) == 0, "%u thread-check violations", atomic_load(&first->thread_violations));

    // bypass is the host's one-block crossfade to the dry input, the plugin's own bypass parameter untouched
    omx_clap_host_bypass(first, 1);
    fill_tone(in_l, BLOCK, BLOCK, 0.5f);
    memcpy(in_r, in_l, sizeof(in_l));
    omx_clap_run_io(&first->stage, inputs, outputs, BLOCK);
    CHECK(memcmp(out_l, in_l, sizeof(in_l)) != 0, "the block after bypass fades from wet (out[0] = %g, in[0] = %g)", (double)out_l[0], (double)in_l[0]);
    fill_tone(in_l, BLOCK, 2 * BLOCK, 0.5f);
    memcpy(in_r, in_l, sizeof(in_l));
    omx_clap_run_io(&first->stage, inputs, outputs, BLOCK);
    CHECK(memcmp(out_l, in_l, sizeof(in_l)) == 0 && memcmp(out_r, in_r, sizeof(in_r)) == 0, "steady bypass: output bit-identical to the input");
    CHECK(atomic_load(&first->stage.h.runs) == BLOCKS + 2, "the plugin idles under a steady bypass (%u runs)", atomic_load(&first->stage.h.runs));
    CHECK(param_get(first, PARAM_BYPASS, &value) == 0 && value == 0.0, "the plugin's own bypass parameter stays %g", value);
    CHECK(omx_clap_host_bypassed(first) == 1, ":bypass reads 1");
    omx_clap_host_bypass(first, 0);
    fill_tone(in_l, BLOCK, 3 * BLOCK, 0.5f);
    memcpy(in_r, in_l, sizeof(in_l));
    omx_clap_run_io(&first->stage, inputs, outputs, BLOCK);
    CHECK(out_l[0] == in_l[0] && memcmp(out_l, in_l, sizeof(in_l)) != 0, "the block after unbypass fades from dry (out[0] = %g)", (double)out_l[0]);
    CHECK(atomic_load(&first->stage.h.runs) == BLOCKS + 3, "the plugin runs again (%u runs)", atomic_load(&first->stage.h.runs));
    CHECK(omx_clap_host_bypassed(first) == 0, ":bypass reads 0");

    omx_clap_host_settle(first, SETTLE_US);
    CHECK(omx_clap_host_state_save(first, state, sizeof(state), &state_length) == 0 && state_length > 0, "state_save (%zu bytes)", state_length);
    CHECK(omx_clap_host_state_save(first, state, 4, &state_length) == -1, "a state past the buffer is refused, never truncated");
    CHECK(omx_clap_host_state_save(first, state, sizeof(state), &state_length) == 0, "and saved again whole");

    CHECK(open_ok(path, PLUGIN_ID, &second), "open a second instance");
    if (second)
    {
        CHECK(omx_clap_host_binaries_open() == 1, "one dlopen shared by two instances (%u open)", omx_clap_host_binaries_open());
        CHECK(activate(second), "activate the second instance");
        CHECK(param_get(second, PARAM_MIX, &value) == 0 && value != 1.0, "second instance starts at its default (%g)", value);
        CHECK(omx_clap_host_state_load(second, state, state_length) == 0, "state_load into the second instance");
        CHECK(param_get(second, PARAM_MIX, &value) == 0 && value == 1.0, "second instance param %u = %g after load", PARAM_MIX, value);
        CHECK(param_get(second, PARAM_TIME_MS, &value) == 0 && value == 7.0, "second instance param %u = %g after load", PARAM_TIME_MS, value);
    }

    omx_clap_host_stop(first);
    CHECK(atomic_load(&first->stage.state) == OMX_CLAP_IDLE, "stopped");
    omx_clap_host_close(first);
    if (second)
        omx_clap_host_close(second);
    CHECK(omx_clap_host_binaries_open() == 0, "binary closed after the last instance");

    nonfinite_write_checks(path);
    if (fake_path)
    {
        fake_checks(fake_path);
    }
    if (synth_path)
    {
        synth_checks(synth_path);
        synth_out_all(synth_path);
        if (fake_path)
            synth_presets_checks(synth_path, fake_path);
    }

    return report("clap host test ok");
}
