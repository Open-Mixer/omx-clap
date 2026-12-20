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
 * lv2_host_test.c — the bundle half and the feature providers of the LV2 host against REAL bundles, offline.
 * This binary links NO lilv: the host dlopens it.
 *
 *   lazy      lilv is not in the process until the first bundle, and is after it; a library that cannot load refuses
 *             hosting.no-realisation and does not latch (a child: the library is named once per process).
 *   bundle    one bundle is loaded, never load_all: the fixture bundle does not know the worker gain, even with the
 *             worker gain's own bundle loaded beside it.
 *   fixture   a plugin that dereferences every port, needs urid:map and loadDefaultState and its own bundle path:
 *             -20 dB row + -6 dB default state reads -26.00 dB, its latency port reads 7, a -10 dB row write reads
 *             -16.00 dB, its meter output is read back.
 *   refusals  one twin per refusal code of the port reader, from the TTL alone, before the binary is opened.
 *   atom      the atom fixture's ports: the patch pair, a notify output given a buffer of its own, the string and path
 *             properties beside the numeric one; a MIDI input that takes time:Position too; an input of the plugin's own
 *             objects hosted; a fifth notify output refused hosting.features.midi-in-fed-empty.
 *   atom ui   an atom control input that takes no MIDI, in each shape the desk's effects declare (LSP's in_ui, a sequence
 *             with time:Position, nothing declared, patch:Message with time:Position, atom:String with patch:Message,
 *             the plugin's own objects): admitted, never a MIDI input, fed a valid sequence at every block, the
 *             transport's object when it takes time:Position, and the audio bit for bit; an atom input that is no
 *             sequence and a fifth control input refused hosting.features.atom-in-unfed.
 *   ll midi   the ll-plugins MIDI port fixture: an llext:MidiPort is the MIDI input (4) and output (5) over an LV2_MIDI
 *             buffer, the only MIDI port its way (a second one, or an atom or ev:EventPort MIDI port beside it in
 *             either index order, refuses the plugin hosting.features.midi-in-fed-empty), nothing of the binary opened
 *             from the TTL alone
 *   ll midi run  the echo over LV2_MIDI buffers, read as zynadd reads them: five messages at their frames and lengths,
 *             the stamp after the last event the host's +inf, nothing carried over, 53 of 61 kept and 8 counted, a block
 *             filled to exactly the capacity read whole with the slack past it, and the output spoilt one way at a
 *             time (data moved and offered afresh, an oversize event, stamps negative, NaN and 2^24, a short count, a
 *             size past the capacity) read only as far as it is sound
 *   event     the event fixture: an ev:EventPort supporting midi:MidiEvent is the MIDI input (or output) as an atom MIDI
 *             port is, a second one each way fed empty or never read, one supporting no MIDI refused
 *             hosting.features.midi-in-fed-empty; through the instance, MIDI in comes back out at its frame, a note one
 *             key up, nothing carries over, a block past the buffer keeps what fits and counts the rest; a list
 *             without uri-map refuses it hosting.features.missing before its binary is opened; an output spoilt one
 *             way at a time (data moved, an event past the buffer, stamps not frames, a short count) read only as far
 *             as it is sound; through a 128 KiB buffer a 65516-byte message kept and read back, 65517 refused; a table
 *             past 16 bits answers 0 under the event map and refuses the plugin before instantiate, and one that maps
 *             midi:MidiEvent to 0 refuses it too; an atom MIDI port and an event port each way, in both orders, the
 *             first the note path's.
 *   missing   #undeclared, the original ll-plugins' shape (no feature in its TTL, uri-map's callback called unchecked
 *             at instantiate): under a list without uri-map, without event, or without both, strict or not, refused
 *             hosting.features.missing before its binary is opened, a MIDI echo running beside it still running; and a
 *             fuzz of lists with features left out, each in a child, where the feature probe (which calls every
 *             callback it is handed) runs and #undeclared runs or is refused by name: no list kills the process.
 *   cv        the CV fixture's CV input and output read in index order with their names; sixteen CV inputs and sixteen
 *             CV outputs admitted in port order with their names (#268: no cap of their own, they count against the
 *             auxiliary limit of 64 a side, t_layouts) and each of the sixteen proven by value through run(); at every
 *             declared rate the CV input reaches run() and the CV output comes back, frame for frame, against the
 *             closed form computed here.
 *   worker    the worker gain: options carry the rate and the block lengths, ONE worker thread per instance, the gain
 *             reaches the audio only through the round trip, work() on that thread, the thread joined at deactivate.
 *   role      the host's audio-role predicate classifies urid:map and schedule_work.
 *   features  the configured list, provided whole or refused: a list without worker:schedule (or none) refuses a plugin
 *             requiring it before instantiate; a URI no provider serves refuses the configure.
 *   options   the feature options as the feature probe sees them through this host: the defaults are what the host
 *             did before it had options; each kind withheld, strict and not, the block declarations and lengths, the
 *             log routed and captured, all within the configured list.
 *
 *   lv2_host_test <build/lv2 directory> <path of liblilv-0.so.0>
 */
#include <dirent.h>
#include <pthread.h>
#include <stdatomic.h>
#include <stdint.h>

#include <lv2/buf-size/buf-size.h>
#include <lv2/midi/midi.h>
#include <lv2/options/options.h>
#include <lv2/state/state.h>
#include <lv2/urid/urid.h>
#include <lv2/worker/worker.h>

#include "lv2_core.h"
#include "fixtures/lv2_atom_probe.h"
#include "fixtures/lv2_event_fixture.h"
#include "fixtures/lv2_ll_midi_fixture.h"
#include "fixtures/lv2_feature_probe.h"
#include "fixtures/lv2_worker_gain.h"
#include "lv2_test_util.h"

#define BLOCK 64u
#define N_BLOCKS 16u
#define FIXTURE_URI "urn:openmixer:test:host-fixture"

static char g_fixture[PATH_MAX], g_wg[PATH_MAX], g_wg_so[PATH_MAX + 32], g_build[PATH_MAX], g_midi[PATH_MAX], g_sc[PATH_MAX];
static char g_ev[PATH_MAX], g_ev_so[PATH_MAX + 32];
static char g_ll[PATH_MAX], g_ll_so[PATH_MAX + 32];
static char g_atom[PATH_MAX], g_atom_so[PATH_MAX + 32];
static char g_cv[PATH_MAX];
static char g_layout[PATH_MAX];
static char g_fp[PATH_MAX], g_fp_so[PATH_MAX + 32];
static const char *g_lilv;
static pthread_t g_main;
static volatile int g_in_run;      // the main thread holds the audio role only inside a block

/* A failing allocator for the strings the core duplicates (the Makefile wraps strdup and free for this test): strdup of
 * the text in g_strdup_fail returns NULL, and every pointer strdup hands out is held until free takes it back, so the
 * pointers still held are the strings a path leaked. */
#define LIVE_MAX 256
static const char *g_strdup_fail;
static void *g_live[LIVE_MAX];
static int g_live_n;
char *__real_strdup(const char *);
void __real_free(void *);

char *__wrap_strdup(const char *s)
{
    char *r;

    if (g_strdup_fail && strcmp(s, g_strdup_fail) == 0)
        return NULL;
    r = __real_strdup(s);
    if (r && g_live_n < LIVE_MAX)
        g_live[g_live_n++] = r;
    return r;
}

void __wrap_free(void *p)
{
    for (int i = 0; p && i < g_live_n; i++)
        if (g_live[i] == p)
        {
            g_live[i] = g_live[--g_live_n];
            break;
        }
    __real_free(p);
}

static int thread_count(void)
{
    DIR *d = opendir("/proc/self/task");
    struct dirent *e;
    int n = 0;

    if (!d)
        return -1;
    while ((e = readdir(d)) != NULL)
        if (e->d_name[0] != '.')
            n++;
    closedir(d);
    return n;
}

/* the count once it reaches `want`, or after 1 s: a joined thread can stay listed a moment */
static int thread_count_reaching(int want)
{
    int n = thread_count(), i;

    for (i = 0; i < 1000 && n != want; i++)
    {
        usleep(1000);
        n = thread_count();
    }
    return n;
}

static double rms(const float *x, uint32_t n)
{
    double a = 0;
    uint32_t i;

    for (i = 0; i < n; i++)
        a += (double)x[i] * x[i];
    return sqrt(a / n);
}

/* dB of out over in across blocks [from, to) */
static double gain_db(const float *in, const float *out, uint32_t from, uint32_t to)
{
    double ei = 0, eo = 0;
    uint32_t i;

    for (i = from * BLOCK; i < to * BLOCK; i++)
    {
        ei += (double)in[i] * in[i];
        eo += (double)out[i] * out[i];
    }
    return 10.0 * log10(eo / ei);
}

static void run_block(struct lv2_instance *in, const float *x, float *y)
{
    memcpy(lv2_instance_audio_in(in, 0), x, BLOCK * sizeof(float));
    g_in_run = 1;
    lv2_instance_run(in, BLOCK);
    g_in_run = 0;
    memcpy(y, lv2_instance_audio_out(in, 0), BLOCK * sizeof(float));
}

static int control_of(const struct lv2_plugin *p, const char *symbol)
{
    uint32_t k;

    for (k = 0; k < p->n_controls; k++)
        if (strcmp(p->controls[k].symbol, symbol) == 0)
            return (int)k;
    return -1;
}

static struct lv2_plugin *open_plugin(const char *dir, const char *uri, char why[LV2_CORE_WHY_MAX])
{
    struct lv2_bundle *b = lv2_bundle_ref(dir, why);
    struct lv2_plugin *p = b ? lv2_plugin_open(b, uri, why) : NULL;

    lv2_bundle_unref(b);        // the plugin holds its own reference
    return p;
}

/* ---- lazy ---- */

static void lazy(void)
{
    char late[PATH_MAX + 32], why[LV2_CORE_WHY_MAX] = "";
    struct lv2_core_config config = { lv2_core_provided, 1000u, 4096u, 0u, NULL, NULL };
    struct lv2_bundle *b;

    snprintf(late, sizeof(late), "%slilv-late.so.0", g_build);
    unlink(late);
    config.lilv_soname = late;
    CHECK(lv2_core_configure(&config, why) == 0, "lazy: configured to load %s, which does not exist yet", late);
    CHECK(!lilv_mapped() && !lv2_core_lilv_loaded(), "lazy: no lilv in the process before the first bundle");
    b = lv2_bundle_ref(g_fixture, why);
    CHECK(b == NULL && strcmp(why, "hosting.no-realisation") == 0, "lazy: no lilv refuses the bundle with hosting.no-realisation (got '%s')", why);
    CHECK(!lilv_mapped() && !lv2_core_lilv_loaded(), "lazy: the refusal mapped nothing");
    CHECK(symlink(g_lilv, late) == 0, "lazy: the library appears at %s", late);
    b = lv2_bundle_ref(g_fixture, why);
    CHECK(b != NULL, "lazy: the failed load did not latch; the next bundle loads lilv (%s)", why);
    CHECK(lilv_mapped() && lv2_core_lilv_loaded(), "lazy: lilv is in the process after the first bundle");
    lv2_bundle_unref(b);
    unlink(late);
}

/* ---- one bundle ---- */

static void t_one_bundle(void)
{
    char why[LV2_CORE_WHY_MAX] = "";
    struct lv2_bundle *f = lv2_bundle_ref(g_fixture, why), *w;
    struct lv2_plugin *p;

    CHECK(f && lv2_bundle_count(f) == 21, "bundle: the fixture bundle lists its 21 plugins (%u)", lv2_bundle_count(f));
    p = f ? lv2_plugin_open(f, LV2_WORKER_GAIN_URI, why) : NULL;
    CHECK(!p && strcmp(why, "hosting.no-realisation") == 0, "bundle: LV2_PATH holds the worker gain, the fixture bundle does not know it: one bundle, never load_all (%s)", why);
    w = lv2_bundle_ref(g_wg, why);
    CHECK(w && lv2_bundle_count(w) == 2 && (strcmp(lv2_bundle_uri(w, 0), LV2_WORKER_GAIN_URI) == 0 || strcmp(lv2_bundle_uri(w, 1), LV2_WORKER_GAIN_URI) == 0),
          "bundle: the worker gain's own bundle lists it, and its live twin");
    p = w ? lv2_plugin_open(w, LV2_WORKER_GAIN_URI, why) : NULL;
    CHECK(p != NULL, "bundle: the worker gain's own bundle opens it (%s)", why);
    lv2_plugin_close(p);
    p = f ? lv2_plugin_open(f, LV2_WORKER_GAIN_URI, why) : NULL;
    CHECK(!p, "bundle: with the worker gain's bundle loaded too, the fixture bundle still does not hold it: the plugin must be THAT bundle's (%s)", why);
    CHECK(lv2_bundle_count(f) == 21, "bundle: and does not list it");
    lv2_bundle_unref(w);
    lv2_bundle_unref(f);
}

/* ---- the fixture ---- */

static void t_fixture(void)
{
    static float in[N_BLOCKS * BLOCK], out[N_BLOCKS * BLOCK];
    char why[LV2_CORE_WHY_MAX] = "";
    struct lv2_plugin *p = open_plugin(g_fixture, FIXTURE_URI, why);
    int needs_map = 0, needs_state = 0, gain, meter;
    uint32_t i, r, b;

    CHECK(p != NULL, "fixture: open (%s)", why);
    if (!p)
        return;
    for (i = 0; p->required[i]; i++)
    {
        needs_map |= strcmp(p->required[i], LV2_URID__map) == 0;
        needs_state |= strcmp(p->required[i], LV2_STATE__loadDefaultState) == 0;
    }
    CHECK(p->legs == 1 && p->main_in.port[0] == 0 && p->main_out.port[0] == 1 && p->latency_port == 5, "fixture: one leg 0->1, latency port 5");
    CHECK(p->n_controls == 3 && p->controls[0].port == 2 && p->controls[0].kind == LV2_CONTROL_BYPASS && p->controls[0].def == 1.0f,
          "fixture: lv2:enabled is its own bypass, held at 1");
    gain = control_of(p, "gain_db");
    meter = control_of(p, "meter");
    CHECK(gain == 1 && p->controls[1].port == 3 && p->controls[1].kind == LV2_CONTROL_INPUT && p->controls[1].def == -20.0f
          && p->controls[1].min == -60.0f && p->controls[1].max == 0.0f, "fixture: one row, gain_db at port 3, default -20 in -60..0");
    CHECK(meter == 2 && p->controls[2].port == 4 && p->controls[2].kind == LV2_CONTROL_OUTPUT, "fixture: the meter is an output the host reads");
    CHECK(needs_map && needs_state, "fixture: requires urid:map and loadDefaultState");
    CHECK(strlen(p->bundle_path) > 21 && strcmp(p->bundle_path + strlen(p->bundle_path) - 21, "omx-host-fixture.lv2/") == 0, "fixture: the bundle path instantiate is handed (%s)", p->bundle_path);
    CHECK(lv2_plugin_load(p, why) == 0 && p->desc && strcmp(p->desc->URI, FIXTURE_URI) == 0, "fixture: the descriptor walked to the URI");
    for (r = 0; r < N_RATES; r++)
    {
        struct lv2_instance *inst = lv2_instance_new(p);
        double g;

        CHECK(inst && lv2_instance_activate(inst, RATES[r], 1, BLOCK, why) == 0, "fixture %.0f Hz: instantiated and activated (%s)", RATES[r], why);
        if (!inst)
            continue;
        for (b = 0; b < N_BLOCKS; b++)
        {
            tone(in + b * BLOCK, BLOCK, 0.5f, b * BLOCK);
            run_block(inst, in + b * BLOCK, out + b * BLOCK);
        }
        g = gain_db(in, out, 2, N_BLOCKS);
        CHECK(fabs(g - -26.0) < 0.01, "fixture %.0f Hz: reads %.3f dB: the -20 dB row plus the -6 dB default state", RATES[r], g);
        CHECK(lv2_instance_latency(inst) == 7u, "fixture %.0f Hz: the latency port reads %u frames", RATES[r], lv2_instance_latency(inst));
        CHECK(fabsf(lv2_instance_control_get(inst, (uint32_t)meter) - 0.5f * powf(10.0f, -26.0f / 20.0f)) < 0.01f,
              "fixture %.0f Hz: the meter output is read back (%.4f)", RATES[r], (double)lv2_instance_control_get(inst, (uint32_t)meter));
        lv2_instance_control_set(inst, (uint32_t)gain, -10.0f);
        lv2_instance_control_set(inst, 0, 0.0f);       // the held bypass is not writable
        CHECK(lv2_instance_control_get(inst, 0) == 1.0f, "fixture %.0f Hz: the bypass stays held at 1", RATES[r]);
        for (b = 0; b < N_BLOCKS; b++)
            run_block(inst, in + b * BLOCK, out + b * BLOCK);
        g = gain_db(in, out, 1, N_BLOCKS);
        CHECK(fabs(g - -16.0) < 0.01, "fixture %.0f Hz: reads %.3f dB after the write", RATES[r], g);
        lv2_instance_free(inst);
    }
    lv2_plugin_close(p);
}

/* ---- the side chains: the main input, and one CLAP input per side chain ---- */

#define SC_URI "urn:openmixer:test:sidechain-fixture"

static void t_sidechains(void)
{
    char why[LV2_CORE_WHY_MAX] = "";
    struct lv2_plugin *p = open_plugin(g_sc, SC_URI, why);
    static const struct { const char *uri, *code; } refused[] = {
        { SC_URI "#sixty-five", "hosting.topology.too-many-ports" },
    };
    size_t i;

    CHECK(p != NULL, "side chain: the grouped stereo effect is admitted (%s)", why);
    if (p)
    {
        CHECK(p->main_in.n == 2 && p->main_in.port[0] == 0 && p->main_in.port[1] == 1 && p->main_out.n == 2
              && p->main_out.port[0] == 2 && p->main_out.port[1] == 3 && p->legs == 2 && p->in_legs == 2,
              "side chain: the main pair is the pg:mainInput group, 0 and 1 (main in %u)", p->main_in.n);
        CHECK(p->n_aux_in == 1 && p->aux_in[0].n == 2 && p->n_aux_out == 0,
              "side chain: one auxiliary input of two channels (%u ports, %u channels)", p->n_aux_in, p->aux_in[0].n);
        CHECK(p->aux_in[0].port[0] == 4 && p->aux_in[0].port[1] == 5, "side chain: its channels are ports 4 and 5, in order (%u, %u)", p->aux_in[0].port[0], p->aux_in[0].port[1]);
        CHECK(p->aux_in[0].name && strcmp(p->aux_in[0].name, "Sidechain") == 0, "side chain: named by its group's label (%s)", p->aux_in[0].name ? p->aux_in[0].name : "-");
    }
    lv2_plugin_close(p);

    p = open_plugin(g_sc, SC_URI "#mono", why);
    CHECK(p != NULL, "side chain: a mono side chain by lv2:isSideChain alone is admitted (%s)", why);
    if (p)
    {
        CHECK(p->main_in.n == 2 && p->n_aux_in == 1 && p->aux_in[0].n == 1 && p->aux_in[0].port[0] == 4,
              "side chain: one channel, port 4, beside the ungrouped main pair (%u ports, %u channels)", p->n_aux_in, p->aux_in[0].n);
        CHECK(p->aux_in[0].name && strcmp(p->aux_in[0].name, "Side") == 0, "side chain: an ungrouped one is named by its port (%s)", p->aux_in[0].name ? p->aux_in[0].name : "-");
    }
    lv2_plugin_close(p);

    p = open_plugin(g_sc, SC_URI "#port-of", why);
    CHECK(p != NULL && p->n_aux_in == 1 && p->aux_in[0].port[0] == 4 && p->main_in.n == 2,
          "side chain: pg:sideChainOf on the port alone makes it a side chain (%s)", why);
    lv2_plugin_close(p);

    p = open_plugin(g_fixture, FIXTURE_URI, why);
    CHECK(p != NULL && p->n_aux_in == 0 && p->n_aux_out == 0, "side chain: a plugin with no side chain has none");
    lv2_plugin_close(p);

    // three channels in one side chain: one auxiliary port of three channels
    p = open_plugin(g_sc, SC_URI "#wide", why);
    CHECK(p != NULL && p->main_in.n == 2 && p->n_aux_in == 1 && p->aux_in[0].n == 3 && p->aux_in[0].port[0] == 4 && p->aux_in[0].port[2] == 6,
          "side chain: a three-channel side chain is admitted, ports 4 to 6 (%s)", why);
    lv2_plugin_close(p);

    // a third ungrouped input that is no side chain: the first two are the main pair, the third one mono auxiliary port
    p = open_plugin(g_sc, SC_URI "#extra", why);
    CHECK(p != NULL && p->main_in.n == 2 && p->main_in.port[1] == 1 && p->n_aux_in == 1 && p->aux_in[0].n == 1 && p->aux_in[0].port[0] == 4,
          "side chain: an extra ungrouped input is admitted as one mono auxiliary port (%s)", why);
    lv2_plugin_close(p);

    // two mains on a side cannot be declared in LV2: pg:mainInput names one group, and an ungrouped input outside it is
    // an auxiliary port, never a second main one, so there is nothing to refuse
    p = open_plugin(g_sc, SC_URI "#main-extra", why);
    CHECK(p != NULL && p->main_in.n == 2 && p->main_in.port[0] == 0 && p->main_in.port[1] == 1 && p->n_aux_in == 1 && p->aux_in[0].port[0] == 4,
          "side chain: an input outside the main group is one mono auxiliary port (%s)", why);
    lv2_plugin_close(p);

    // the core's limit of auxiliary ports, exactly
    p = open_plugin(g_sc, SC_URI "#sixty-four", why);
    CHECK(p != NULL && p->n_aux_in == LV2_CORE_AUX_PORTS && p->aux_in[63].n == 1 && p->aux_in[63].port[0] == 67,
          "side chain: %u mono side chains are admitted (%s)", LV2_CORE_AUX_PORTS, why);
    lv2_plugin_close(p);

    for (i = 0; i < sizeof(refused) / sizeof(refused[0]); i++)
    {
        char rwhy[LV2_CORE_WHY_MAX] = "";
        struct lv2_plugin *q = open_plugin(g_sc, refused[i].uri, rwhy);

        CHECK(!q && strcmp(rwhy, refused[i].code) == 0, "side chain refusal: %s is refused %s (got '%s')", refused[i].uri, refused[i].code, rwhy);
        lv2_plugin_close(q);
    }
}

/* ---- the audio layouts: which ports are main and which auxiliary, by the port-group rules ---- */

#define LAYOUT_URI "urn:openmixer:test:layout-fixture"

static int named(const struct lv2_audio_port *a, const char *name)
{
    return a->name && strcmp(a->name, name) == 0;
}

static void t_layouts(void)
{
    static const struct { const char *uri, *code; } refused[] = {
        { LAYOUT_URI "#sixty-five", "hosting.topology.too-many-ports" },
        { LAYOUT_URI "#cv-sixty-five", "hosting.topology.too-many-ports" },
        { LAYOUT_URI "#cv-sixty-five-out", "hosting.topology.too-many-ports" },
        { LAYOUT_URI "#cv-sixty-five-only", "hosting.topology.too-many-ports" },
        { LAYOUT_URI "#cv-sixty-five-only-out", "hosting.topology.too-many-ports" },
        { LAYOUT_URI "#wide-sixty-five", "hosting.topology.port-too-wide" },
    };
    char why[LV2_CORE_WHY_MAX] = "";
    struct lv2_plugin *p;
    uint32_t k;
    size_t i;
    int ok;

    // rule 1: the main group is the main input, every other group one auxiliary port, in first-member order
    p = open_plugin(g_layout, LAYOUT_URI "#main-aux", why);
    CHECK(p != NULL, "layout main-aux: admitted (%s)", why);
    if (p)
    {
        CHECK(p->main_in.n == 2 && p->main_in.port[0] == 0 && p->main_in.port[1] == 1 && named(&p->main_in, "Main"),
              "layout main-aux: the pg:mainInput group is the main input, ports 0 and 1, named Main (%u)", p->main_in.n);
        CHECK(p->n_aux_in == 2 && p->aux_in[0].n == 2 && p->aux_in[0].port[0] == 2 && p->aux_in[0].port[1] == 3
              && named(&p->aux_in[0], "Aux One") && p->aux_in[1].n == 2 && p->aux_in[1].port[0] == 4 && named(&p->aux_in[1], "Aux Two"),
              "layout main-aux: two stereo auxiliary inputs, Aux One at 2 and Aux Two at 4 (lv2:name) (%u)", p->n_aux_in);
        CHECK(p->main_out.n == 2 && p->main_out.port[0] == 6 && p->n_aux_out == 0 && p->legs == 2 && p->in_legs == 2,
              "layout main-aux: the two ungrouped outputs are the main output (%u)", p->main_out.n);
    }
    lv2_plugin_close(p);

    // rule 2: no main group, the first group is the main input
    p = open_plugin(g_layout, LAYOUT_URI "#two-mono", why);
    CHECK(p && p->main_in.n == 1 && p->main_in.port[0] == 0 && named(&p->main_in, "A") && p->n_aux_in == 1 && p->aux_in[0].n == 1
          && p->aux_in[0].port[0] == 1 && named(&p->aux_in[0], "B") && p->main_out.n == 1,
          "layout two-mono: group A is the main input, group B one mono auxiliary input (%s)", why);
    lv2_plugin_close(p);

    // rule 3: ungrouped, as many inputs as outputs: one main port of that width each side
    p = open_plugin(g_layout, LAYOUT_URI "#four-four", why);
    CHECK(p && p->main_in.n == 4 && p->main_out.n == 4 && p->n_aux_in == 0 && p->n_aux_out == 0 && p->main_in.port[3] == 3
          && p->main_out.port[0] == 4 && p->main_out.port[3] == 7,
          "layout four-four: one main port of four each side, no auxiliary port (%s)", why);
    lv2_plugin_close(p);

    // rule 3: ungrouped, more inputs than two and than the outputs: the first two the main pair, the rest mono aux
    p = open_plugin(g_layout, LAYOUT_URI "#four-two", why);
    CHECK(p && p->main_in.n == 2 && p->main_in.port[1] == 1 && p->n_aux_in == 2 && p->aux_in[0].n == 1 && p->aux_in[0].port[0] == 2
          && named(&p->aux_in[0], "In C") && p->aux_in[1].n == 1 && p->aux_in[1].port[0] == 3 && named(&p->aux_in[1], "In D")
          && p->main_out.n == 2,
          "layout four-two: main pair 0 and 1, In C and In D mono auxiliary inputs, named by their ports (%s)", why);
    lv2_plugin_close(p);

    // rule 3 measures the other side by its main port: an output group of four (rule 2) is a main four wide, so the four
    // ungrouped inputs are one main port of four
    p = open_plugin(g_layout, LAYOUT_URI "#four-group-four", why);
    CHECK(p && p->main_in.n == 4 && p->main_in.port[0] == 0 && p->main_in.port[3] == 3 && p->n_aux_in == 0 && p->main_out.n == 4
          && p->main_out.port[0] == 4 && p->main_out.port[3] == 7 && named(&p->main_out, "Out") && p->n_aux_out == 0,
          "layout four-group-four: four inputs one main port, as wide as the output group of four (%s)", why);
    lv2_plugin_close(p);

    // the outputs are four, but their main port is the group of two: the inputs are the main pair and two mono aux ports
    p = open_plugin(g_layout, LAYOUT_URI "#four-two-two", why);
    CHECK(p && p->main_in.n == 2 && p->main_in.port[0] == 0 && p->main_in.port[1] == 1 && p->n_aux_in == 2 && p->aux_in[0].n == 1
          && p->aux_in[0].port[0] == 2 && p->aux_in[1].n == 1 && p->aux_in[1].port[0] == 3 && p->main_out.n == 2
          && p->main_out.port[0] == 4 && p->main_out.port[1] == 5 && p->n_aux_out == 2 && p->aux_out[0].port[0] == 6
          && named(&p->aux_out[0], "Out C") && p->aux_out[1].port[0] == 7,
          "layout four-two-two: the output group of two is the main the inputs measure, main pair in and two mono aux (%s)", why);
    lv2_plugin_close(p);

    // two of the four outputs are side chains, never counted: the output main is two wide, the inputs a pair and two aux
    p = open_plugin(g_layout, LAYOUT_URI "#four-side", why);
    CHECK(p && p->main_in.n == 2 && p->main_in.port[1] == 1 && p->n_aux_in == 2 && p->aux_in[0].port[0] == 2 && p->aux_in[1].port[0] == 3
          && p->main_out.n == 2 && p->main_out.port[0] == 4 && p->main_out.port[1] == 5 && p->n_aux_out == 2
          && p->aux_out[0].port[0] == 6 && named(&p->aux_out[0], "Side A") && p->aux_out[1].port[0] == 7,
          "layout four-side: side-chain outputs do not widen the output main, main pair in and two mono aux (%s)", why);
    lv2_plugin_close(p);

    // a mono input and a stereo main output group: two main ports of different widths
    p = open_plugin(g_layout, LAYOUT_URI "#mono-stereo", why);
    CHECK(p && p->main_in.n == 1 && p->main_out.n == 2 && p->main_out.port[0] == 1 && p->main_out.port[1] == 2
          && named(&p->main_out, "Out") && p->n_aux_in == 0 && p->n_aux_out == 0 && p->legs == 2 && p->in_legs == 1,
          "layout mono-stereo: main in 1, the pg:mainOutput group the main output of 2 (%s)", why);
    lv2_plugin_close(p);

    p = open_plugin(g_layout, LAYOUT_URI "#two-one", why);
    CHECK(p && p->main_in.n == 2 && p->main_out.n == 1 && p->n_aux_in == 0 && p->n_aux_out == 0,
          "layout two-one: a stereo main input and a mono main output (%s)", why);
    lv2_plugin_close(p);

    // rule 1 on the outputs: the main output group, and one auxiliary output per band group
    p = open_plugin(g_layout, LAYOUT_URI "#bands", why);
    ok = p && p->main_in.n == 2 && p->main_out.n == 2 && p->main_out.port[0] == 2 && named(&p->main_out, "Main Out") && p->n_aux_out == 3;
    for (k = 0; ok && k < 3; k++)
    {
        char band[16];

        snprintf(band, sizeof(band), "Band %u", k + 1);
        ok = p->aux_out[k].n == 2 && p->aux_out[k].port[0] == 4 + 2 * k && p->aux_out[k].port[1] == 5 + 2 * k && named(&p->aux_out[k], band);
    }
    CHECK(ok, "layout bands: the main output group and three stereo auxiliary outputs, Band 1 to 3 at 4, 6, 8 (%s)", why);
    lv2_plugin_close(p);

    // pg:mainInput names a group no port belongs to: no main group, so rule 3 reads the two ungrouped inputs
    p = open_plugin(g_layout, LAYOUT_URI "#empty-main", why);
    CHECK(p && p->main_in.n == 2 && p->main_in.port[0] == 0 && p->main_in.port[1] == 1 && p->n_aux_in == 0 && p->main_out.n == 2,
          "layout empty-main: a main group without members is no main, the two inputs the main pair (%s)", why);
    lv2_plugin_close(p);

    // the core's limit of auxiliary ports, exactly: 66 ungrouped inputs are the main pair and 64 mono aux ports
    p = open_plugin(g_layout, LAYOUT_URI "#sixty-four", why);
    CHECK(p && p->main_in.n == 2 && p->n_aux_in == LV2_CORE_AUX_PORTS && p->aux_in[63].n == 1 && p->aux_in[63].port[0] == 65,
          "layout sixty-four: %u auxiliary inputs are admitted (%s)", LV2_CORE_AUX_PORTS, why);
    lv2_plugin_close(p);

    // the CV inputs reach the core as auxiliary inputs too: 62 aux ports and 2 CV inputs are the limit
    p = open_plugin(g_layout, LAYOUT_URI "#cv-sixty-four", why);
    CHECK(p && p->n_aux_in == LV2_CORE_AUX_PORTS - 2 && p->n_cv_in == 2,
          "layout cv-sixty-four: 62 auxiliary and 2 CV inputs are admitted (%s)", why);
    lv2_plugin_close(p);
    // #268: the output side counts the same way, and CV ports alone fill the same limit, with no cap of their own
    p = open_plugin(g_layout, LAYOUT_URI "#cv-sixty-four-out", why);
    CHECK(p && p->main_out.n == 2 && p->n_aux_out == LV2_CORE_AUX_PORTS - 2 && p->n_cv_out == 2 && p->cv_out[0] == 66 && p->cv_out[1] == 67,
          "layout cv-sixty-four-out: a main pair, 62 auxiliary and 2 CV outputs (ports 66 and 67) are admitted (%s)", why);
    lv2_plugin_close(p);
    p = open_plugin(g_layout, LAYOUT_URI "#cv-sixty-four-only", why);
    CHECK(p && p->main_in.n == 2 && p->n_aux_in == 0 && p->n_cv_in == LV2_CORE_AUX_PORTS && p->cv_in[0] == 2 && p->cv_in[LV2_CORE_AUX_PORTS - 1] == 65,
          "layout cv-sixty-four-only: 64 CV inputs and no auxiliary port are admitted, ports 2 to 65 in order (%s, %u)", why, p ? p->n_cv_in : 0);
    lv2_plugin_close(p);
    p = open_plugin(g_layout, LAYOUT_URI "#cv-sixty-four-only-out", why);
    CHECK(p && p->main_out.n == 2 && p->n_aux_out == 0 && p->n_cv_out == LV2_CORE_AUX_PORTS && p->cv_out[0] == 4 && p->cv_out[LV2_CORE_AUX_PORTS - 1] == 67,
          "layout cv-sixty-four-only-out: 64 CV outputs and no auxiliary port are admitted, ports 4 to 67 in order (%s, %u)", why, p ? p->n_cv_out : 0);
    lv2_plugin_close(p);

    // the group-type table: a 5.1 group's members ordered by their designations, the map in CLAP surround ids
    p = open_plugin(g_layout, LAYOUT_URI "#five-one", why);
    {
        static const uint8_t map[6] = { 0, 2, 1, 4, 5, 3 };     // FL FC FR BL BR LFE: CLAP_SURROUND_FL 0, FR 1, FC 2, LFE 3, BL 4, BR 5
        static const uint32_t in[6] = { 1, 3, 5, 4, 0, 2 }, out[6] = { 8, 6, 7, 11, 10, 9 };

        ok = p && p->main_in.kind == LV2_PORT_SURROUND && p->main_in.n == 6 && p->main_out.kind == LV2_PORT_SURROUND && p->main_out.n == 6
             && memcmp(p->main_in.map, map, sizeof(map)) == 0 && memcmp(p->main_out.map, map, sizeof(map)) == 0
             && memcmp(p->main_in.port, in, sizeof(in)) == 0 && memcmp(p->main_out.port, out, sizeof(out)) == 0;
        CHECK(ok, "layout five-one: surround both sides, map {FL FC FR BL BR LFE} = {0 2 1 4 5 3}, ports in that order (%s)", why);
    }
    lv2_plugin_close(p);

    // a full-order ambisonic group is ambisonic, its map the ACN of each channel; a mixed-order one is unknown, its map
    // the ACN designations still
    p = open_plugin(g_layout, LAYOUT_URI "#ambi-first", why);
    {
        static const uint8_t map[4] = { 0, 1, 2, 3 };
        static const uint32_t in[4] = { 1, 0, 3, 2 };

        CHECK(p && p->main_in.kind == LV2_PORT_AMBISONIC && p->main_in.n == 4 && memcmp(p->main_in.map, map, sizeof(map)) == 0
              && memcmp(p->main_in.port, in, sizeof(in)) == 0 && p->main_out.kind == LV2_PORT_AMBISONIC && p->main_out.port[0] == 4,
              "layout ambi-first: ambisonic, map ACN {0 1 2 3}, the scrambled inputs in ACN order (%s)", why);
    }
    lv2_plugin_close(p);
    p = open_plugin(g_layout, LAYOUT_URI "#ambi-mixed", why);
    {
        static const uint8_t map[6] = { 0, 1, 2, 3, 4, 8 };

        CHECK(p && p->main_in.kind == LV2_PORT_UNKNOWN && p->main_in.n == 6 && memcmp(p->main_in.map, map, sizeof(map)) == 0
              && p->main_out.kind == LV2_PORT_UNKNOWN && p->main_out.n == 6,
              "layout ambi-mixed: a BH2P1 group is of no kind, 6 channels, map the ACN designations {0 1 2 3 4 8} (%s)", why);
    }
    lv2_plugin_close(p);

    // a stereo group with designations is stereo, a group the table lacks of two members stereo by its count
    p = open_plugin(g_layout, LAYOUT_URI "#main-aux", why);
    CHECK(p && p->main_in.kind == LV2_PORT_STEREO && p->main_in.map[0] == 0 && p->main_in.map[1] == 1 && p->main_out.kind == LV2_PORT_STEREO,
          "layout main-aux: the pg:StereoGroup main input is stereo, map {FL FR} (%s)", why);
    lv2_plugin_close(p);
    p = open_plugin(g_layout, LAYOUT_URI "#four-four", why);
    CHECK(p && p->main_in.kind == LV2_PORT_UNKNOWN && p->main_out.kind == LV2_PORT_UNKNOWN,
          "layout four-four: an ungrouped main of four is of no kind (%s)", why);
    lv2_plugin_close(p);

    // the host fixture's twins: a mono input and a stereo output, admitted; three inputs and two outputs
    p = open_plugin(g_fixture, FIXTURE_URI "#wide", why);
    CHECK(p && p->main_in.n == 1 && p->main_out.n == 2 && p->n_aux_in == 0, "layout: the host fixture's #wide, 1 in and 2 out, is admitted (%s)", why);
    lv2_plugin_close(p);
    p = open_plugin(g_fixture, FIXTURE_URI "#three-in", why);
    CHECK(p && p->main_in.n == 2 && p->n_aux_in == 1 && p->aux_in[0].port[0] == 2 && p->main_out.n == 2,
          "layout: the host fixture's #three-in, 3 in and 2 out, is a main pair and one mono auxiliary input (%s)", why);
    lv2_plugin_close(p);

    for (i = 0; i < sizeof(refused) / sizeof(refused[0]); i++)
    {
        char rwhy[LV2_CORE_WHY_MAX] = "";
        struct lv2_plugin *q = open_plugin(g_layout, refused[i].uri, rwhy);

        CHECK(!q && strcmp(rwhy, refused[i].code) == 0, "layout refusal: %s is refused %s (got '%s')", refused[i].uri, refused[i].code, rwhy);
        lv2_plugin_close(q);
    }
}

/* ---- the port shapes of omx-clap#3: mixed, CV, side chain, atom, latency-only, aux-only, each asserting the
 * classified port set read_ports and read_roles produce, from the TTL alone except the rsz arm, which needs a run */

/* aux-only: the only output is lv2:isSideChain, so read_side finds no main output; the port must stay auxiliary
 * (p->n_aux_out, p->aux_out[0]) and the plugin admitted passthrough (p->passthrough, p->legs the input's), never
 * refused hosting.no-audio-output for lacking a main pair it was never going to have */
static void t_shape_aux_only(void)
{
    char why[LV2_CORE_WHY_MAX] = "";
    struct lv2_plugin *p = open_plugin(g_fixture, FIXTURE_URI "#aux-only", why);

    CHECK(p != NULL, "shape aux-only: admitted, not refused for lacking a main output (%s)", why);
    if (!p)
        return;
    CHECK(p->main_out.n == 0, "shape aux-only: no main output (%u)", p->main_out.n);
    CHECK(p->n_aux_out == 1 && p->aux_out[0].n == 1 && p->aux_out[0].port[0] == 1,
          "shape aux-only: the side-chain output is kept as one auxiliary output, port 1 (%u aux, port %u)",
          p->n_aux_out, p->n_aux_out ? p->aux_out[0].port[0] : 99u);
    CHECK(p->passthrough && p->legs == p->in_legs, "shape aux-only: hosted passthrough, legs the input's (%d, %u, %u)",
          p->passthrough, p->legs, p->in_legs);
    CHECK(p->roles[0].role == LV2_ROLE_MAIN_IN, "shape aux-only: port 0 reads as the main input");
    CHECK(p->roles[1].role == LV2_ROLE_AUX_OUT, "shape aux-only: port 1 reads as an auxiliary output, not dropped");
    lv2_plugin_close(p);
}

/* latency-only: the sole control port is the one lv2:latency designates, read as p->latency_port and never counted
 * among p->controls; no gain, no meter, nothing else a mixed twin would also carry */
static void t_shape_latency_only(void)
{
    char why[LV2_CORE_WHY_MAX] = "";
    struct lv2_plugin *p = open_plugin(g_fixture, FIXTURE_URI "#latency-only", why);

    CHECK(p != NULL, "shape latency-only: admitted (%s)", why);
    if (!p)
        return;
    CHECK(p->n_controls == 0, "shape latency-only: the latency port is never one of p->controls (%u)", p->n_controls);
    CHECK(p->latency_port == 2, "shape latency-only: port 2 is the latency port (%d)", p->latency_port);
    CHECK(p->main_in.n == 1 && p->main_out.n == 1, "shape latency-only: a plain main pair beside it (%u in, %u out)", p->main_in.n, p->main_out.n);
    CHECK(p->roles[2].role == LV2_ROLE_LATENCY, "shape latency-only: port 2 reads as LV2_ROLE_LATENCY");
    lv2_plugin_close(p);
}

/* CV: a main pair and one CV input, read as p->cv_in and never folded into the main or auxiliary count */
static void t_shape_cv(void)
{
    char why[LV2_CORE_WHY_MAX] = "";
    struct lv2_plugin *p = open_plugin(g_fixture, FIXTURE_URI "#cv", why);

    CHECK(p != NULL, "shape CV: admitted (%s)", why);
    if (!p)
        return;
    CHECK(p->main_in.n == 1 && p->main_out.n == 1, "shape CV: a plain main pair (%u in, %u out)", p->main_in.n, p->main_out.n);
    CHECK(p->n_cv_in == 1 && p->cv_in[0] == 2, "shape CV: port 2 is the CV input (%u)", p->n_cv_in);
    CHECK(p->roles[0].role == LV2_ROLE_MAIN_IN && p->roles[1].role == LV2_ROLE_MAIN_OUT && p->roles[2].role == LV2_ROLE_CV_IN,
          "shape CV: every port's role matches its own type (%d %d %d)", p->roles[0].role, p->roles[1].role, p->roles[2].role);
    lv2_plugin_close(p);
}

/* side chain: a grouped stereo main pair (pg:mainInput) and a grouped stereo side chain beside it, each auxiliary
 * input channel read as p->aux_in, outside the main pair it is never folded into */
static void t_shape_sidechain(void)
{
    char why[LV2_CORE_WHY_MAX] = "";
    struct lv2_plugin *p = open_plugin(g_sc, SC_URI, why);

    CHECK(p != NULL, "shape side-chain: admitted (%s)", why);
    if (!p)
        return;
    CHECK(p->main_in.n == 2 && p->main_out.n == 2, "shape side-chain: the grouped main pair, 2 in and 2 out (%u, %u)", p->main_in.n, p->main_out.n);
    CHECK(p->n_aux_in == 1 && p->aux_in[0].n == 2 && p->aux_in[0].port[0] == 4 && p->aux_in[0].port[1] == 5,
          "shape side-chain: ports 4 and 5, the grouped side chain, are one stereo auxiliary input (%u ports, %u channels)",
          p->n_aux_in, p->aux_in[0].n);
    CHECK(p->roles[0].role == LV2_ROLE_MAIN_IN && p->roles[1].role == LV2_ROLE_MAIN_IN && p->roles[2].role == LV2_ROLE_MAIN_OUT
              && p->roles[3].role == LV2_ROLE_MAIN_OUT && p->roles[4].role == LV2_ROLE_AUX_IN && p->roles[5].role == LV2_ROLE_AUX_IN,
          "shape side-chain: every port's role matches its own type (%d %d %d %d %d %d)",
          p->roles[0].role, p->roles[1].role, p->roles[2].role, p->roles[3].role, p->roles[4].role, p->roles[5].role);
    lv2_plugin_close(p);
}

/* atom: a main pair and an atom:Sequence input that takes no MIDI, fed an empty sequence and read as p->atom_in,
 * never mistaken for the MIDI input (that refusal/admission path is MIDI's alone, exercised by #mixed and #atom) */
static void t_shape_atom(void)
{
    char why[LV2_CORE_WHY_MAX] = "";
    struct lv2_plugin *p = open_plugin(g_fixture, FIXTURE_URI "#atom-shape", why);

    CHECK(p != NULL, "shape atom: admitted (%s)", why);
    if (!p)
        return;
    CHECK(p->main_in.n == 1 && p->main_out.n == 1, "shape atom: a plain main pair (%u in, %u out)", p->main_in.n, p->main_out.n);
    CHECK(p->midi_in_port < 0, "shape atom: no MIDI input (%d)", p->midi_in_port);
    CHECK(p->n_atom_in == 1 && p->atom_in[0] == 2, "shape atom: port 2 is the atom input, fed empty (%u)", p->n_atom_in);
    CHECK(p->roles[0].role == LV2_ROLE_MAIN_IN && p->roles[1].role == LV2_ROLE_MAIN_OUT && p->roles[2].role == LV2_ROLE_ATOM_IN,
          "shape atom: every port's role matches its own type (%d %d %d)", p->roles[0].role, p->roles[1].role, p->roles[2].role);
    lv2_plugin_close(p);
}

/* mixed: a main pair, a CV input, a side-chain input outside the main group, a control input, the latency output and
 * a plain MIDI input, every kind on one plugin; read_ports classifies each port by its own type, not by whichever
 * kind the plugin's first port happened to be */
static void t_shape_mixed(void)
{
    char why[LV2_CORE_WHY_MAX] = "";
    struct lv2_plugin *p = open_plugin(g_fixture, FIXTURE_URI "#mixed", why);

    CHECK(p != NULL, "shape mixed: admitted (%s)", why);
    if (!p)
        return;
    CHECK(p->main_in.n == 1 && p->main_in.port[0] == 0, "shape mixed: port 0 is the main input");
    CHECK(p->main_out.n == 1 && p->main_out.port[0] == 1, "shape mixed: port 1 is the main output");
    CHECK(p->n_cv_in == 1 && p->cv_in[0] == 2, "shape mixed: port 2 is the CV input, not folded into the main or auxiliary count (%u)", p->n_cv_in);
    CHECK(p->n_aux_in == 1 && p->aux_in[0].port[0] == 3, "shape mixed: port 3, the side chain, is one auxiliary input (%u)", p->n_aux_in);
    CHECK(p->n_controls == 1 && p->controls[0].port == 4, "shape mixed: port 4 is the one control, the CV and latency ports are not counted among them (%u)", p->n_controls);
    CHECK(p->latency_port == 5, "shape mixed: port 5 is the latency port (%d)", p->latency_port);
    CHECK(p->midi_in_port == 6, "shape mixed: port 6 is the MIDI input (%d)", p->midi_in_port);
    CHECK(p->roles[0].role == LV2_ROLE_MAIN_IN && p->roles[1].role == LV2_ROLE_MAIN_OUT && p->roles[2].role == LV2_ROLE_CV_IN
              && p->roles[3].role == LV2_ROLE_AUX_IN && p->roles[4].role == LV2_ROLE_CONTROL && p->roles[5].role == LV2_ROLE_LATENCY
              && p->roles[6].role == LV2_ROLE_MIDI_IN,
          "shape mixed: every port's role matches its own type, independent of the others (%d %d %d %d %d %d %d)",
          p->roles[0].role, p->roles[1].role, p->roles[2].role, p->roles[3].role, p->roles[4].role, p->roles[5].role, p->roles[6].role);
    lv2_plugin_close(p);
}

/* the MIDI rsz twin: rsz:minimumSize 8192 on the plain (non-patch) MIDI input, well past the 1024-byte floor; 100
 * 3-byte messages (2400 bytes of body) overflow the 1016-byte default body (42 fit, #1106) but not an 8184-byte one
 * (341 fit): a host that ignores the port's own rsz:minimumSize drops 58, one that honours it drops none */
static void t_shape_midi_rsz(void)
{
    static const uint8_t note[3] = { 0x90, 0x3c, 0x64 };
    char why[LV2_CORE_WHY_MAX] = "";
    struct lv2_plugin *p = open_plugin(g_fixture, FIXTURE_URI "#midi-rsz", why);
    struct lv2_instance *in = p && lv2_plugin_load(p, why) == 0 ? lv2_instance_new(p) : NULL;
    struct lv2_counters before, after;
    uint32_t i;

    CHECK(p && p->midi_min == 8192, "shape midi-rsz: the plain MIDI input's rsz:minimumSize is read (%u)", p ? p->midi_min : 0u);
    CHECK(in && lv2_instance_activate(in, 48000.0, 1, BLOCK, why) == 0, "shape midi-rsz: instantiates and activates (%s)", why);
    if (!in)
    {
        lv2_plugin_close(p);
        return;
    }
    lv2_instance_counters(in, &before);
    for (i = 0; i < 100u; i++)
        lv2_instance_midi_in_add(in, i, note, 3);
    lv2_instance_counters(in, &after);
    CHECK(after.midi_in_dropped == before.midi_in_dropped,
          "shape midi-rsz: 100 messages fit the rsz:minimumSize buffer, none dropped (%u dropped)", after.midi_in_dropped - before.midi_in_dropped);
    lv2_instance_deactivate(in);
    lv2_instance_free(in);
    lv2_plugin_close(p);
}

static void t_port_shapes(void)
{
    t_shape_aux_only();
    t_shape_latency_only();
    t_shape_mixed();
    t_shape_midi_rsz();
    t_shape_cv();
    t_shape_sidechain();
    t_shape_atom();
}

/* The open of a plugin with two side chains when the allocator refuses the name of the second: the open is refused as
 * no realisation and the name of the first, already duplicated, is freed with the rest. Unrefused, the same open
 * holds both names and the close frees them. */
static void t_sidechain_names_oom(void)
{
    char why[LV2_CORE_WHY_MAX] = "";
    struct lv2_plugin *p;
    int base = g_live_n;

    p = open_plugin(g_sc, SC_URI "#two", why);
    CHECK(p != NULL && p->n_aux_in == 2 && strcmp(p->aux_in[0].name, "Side A") == 0 && strcmp(p->aux_in[1].name, "Side B") == 0,
          "side chain names: two side chains are named by their ports (%s)", why);
    lv2_plugin_close(p);
    CHECK(g_live_n == base, "side chain names: a closed plugin holds no duplicated string (%d held)", g_live_n - base);

    g_strdup_fail = "Side B";
    p = open_plugin(g_sc, SC_URI "#two", why);
    g_strdup_fail = NULL;
    CHECK(!p && strcmp(why, LV2_CODE_NO_REALISATION) == 0, "side chain names: a refused second name refuses the open (%s)", why);
    lv2_plugin_close(p);
    CHECK(g_live_n == base, "side chain names: a refused open frees the first name (%d strings held)", g_live_n - base);
}

/* ---- the refusals ---- */

static void t_refusals(void)
{
    static const struct { const char *uri, *code, *missing; } cases[] =
    {
        { FIXTURE_URI "#atom", "hosting.features.atom-in-unfed", "" },
        { FIXTURE_URI "#no-ports", "hosting.topology.no-audio-output", "" },
        { FIXTURE_URI "#fixed", "hosting.features.missing", LV2_BUF_SIZE__fixedBlockLength },
        { FIXTURE_URI "#pow2", "hosting.features.missing", LV2_BUF_SIZE__fixedBlockLength " " LV2_BUF_SIZE__powerOf2BlockLength },
    };
    size_t i;

    for (i = 0; i < sizeof(cases) / sizeof(cases[0]); i++)
    {
        char why[LV2_CORE_WHY_MAX] = "";
        struct lv2_plugin *p = open_plugin(g_fixture, cases[i].uri, why);

        CHECK(!p && strcmp(why, cases[i].code) == 0, "refusal: %s is refused %s from the TTL (got '%s'; the binary has no descriptor for it)", cases[i].uri, cases[i].code, why);
        CHECK(strcmp(lv2_plugin_missing_features(), cases[i].missing) == 0,
              "refusal: %s names the features it is missing, in URI order: '%s' (got '%s')", cases[i].uri, cases[i].missing,
              lv2_plugin_missing_features());
        lv2_plugin_close(p);
    }
    // an open that is not refused for a feature names none
    {
        char why[LV2_CORE_WHY_MAX] = "";
        struct lv2_plugin *p = open_plugin(g_fixture, FIXTURE_URI, why);

        CHECK(p && strcmp(lv2_plugin_missing_features(), "") == 0, "refusal: an open that succeeds names no missing feature (got '%s')",
              lv2_plugin_missing_features());
        lv2_plugin_close(p);
    }
}

/* ---- the atom ports beside MIDI ---- */

#define ATOM_URI "urn:openmixer:test:atom-fixture"

static void t_atom_ports(void)
{
    char why[LV2_CORE_WHY_MAX] = "";
    struct lv2_plugin *p = open_plugin(g_atom, ATOM_URI, why);

    CHECK(p != NULL, "atom: the atom fixture is admitted (%s)", why);
    if (p)
    {
        CHECK(p->patch_in == 2 && p->patch_out == 3 && p->n_notify == 1 && p->notify_out[0] == 4 && p->atom_min == 8192u,
              "atom: patch ports 2 and 3 of 8192 bytes, port 4 a notify output (%d, %d, %u notify)", p->patch_in, p->patch_out, p->n_notify);
        // in the URIs' order: file, gain, name; the gain's id counts the file before it
        CHECK(p->n_patches == 1 && strcmp(p->patches[0].symbol, "gain") == 0 && p->patches[0].id == 6u,
              "atom: the gain the one numeric parameter, id 6: five ports, and the file listed before it (%u, %u)", p->n_patches,
              p->n_patches ? p->patches[0].id : 0);
        CHECK(p->n_texts == 2 && strcmp(p->texts[0].uri, ATOM_URI "#file") == 0 && p->texts[0].is_path && strcmp(p->texts[0].name, "File") == 0
                  && strcmp(p->texts[1].uri, ATOM_URI "#name") == 0 && !p->texts[1].is_path && strcmp(p->texts[1].name, "Name") == 0,
              "atom: the file a path property and the name a string property, in their URIs' order (%u)", p->n_texts);
        CHECK(lv2_plugin_text_limit(p) == 4095u, "atom: a text value up to 4095 bytes (%u)", lv2_plugin_text_limit(p));
    }
    lv2_plugin_close(p);
    // the ids are the URIs' order, not lilv's: the same at every open
    {
        uint32_t k, same = 0;

        for (k = 0; k < 16; k++)
        {
            p = open_plugin(g_atom, ATOM_URI, why);
            same += p && p->n_patches == 1 && p->patches[0].id == 6u && p->n_texts == 2 && strcmp(p->texts[0].uri, ATOM_URI "#file") == 0;
            lv2_plugin_close(p);
        }
        CHECK(same == 16, "atom: sixteen opens give the gain id 6 and the file first every time (%u of 16)", same);
    }
    p = open_plugin(g_atom, ATOM_URI "#midi-time", why);
    CHECK(p && p->midi_in_port == 2 && p->midi_time && p->time_port < 0,
          "atom: a MIDI input that takes time:Position too is the MIDI input, the transport forged into it (%s)", why);
    lv2_plugin_close(p);
    p = open_plugin(g_midi, "urn:openmixer:test:midi-echo", why);
    CHECK(p && !p->midi_time && p->n_texts == 0 && lv2_plugin_text_limit(p) == 0, "atom: the MIDI echo's input takes no time:Position, and it has no text");
    lv2_plugin_close(p);
    p = open_plugin(g_atom, ATOM_URI "#notify-many", why);
    CHECK(p && p->n_notify == 5, "atom: a fifth notify output is admitted, up to %d are (%s, %u)", LV2_CORE_NOTIFY_PORTS, why, p ? p->n_notify : 0);
    lv2_plugin_close(p);
}

/* ---- the atom control inputs that take no MIDI ---- */

#define ATOM_CODE "hosting.features.atom-in-unfed"

/* each shape of a non-MIDI atom control input: admitted, no MIDI input, and over blocks of several lengths (a transport
 * on the first) the input a valid sequence at every run, the transport's object read there when the port takes
 * time:Position, and the audio out = in x 0.5 on every frame */
static void t_atom_ui(void)
{
    // where each input lands: the patch input (and whether the transport is forged into it), the time port, or fed empty
    static const struct { const char *frag; int time, patch, time_port, fed_empty; } shapes[] =
    {
        { "#ui-lsp", 1, 1, 0, 0 }, { "#ui-seq-time", 1, 0, 1, 0 }, { "#ui-none", 0, 0, 0, 1 },
        { "#ui-patch-time", 1, 1, 0, 0 }, { "#ui-string", 0, 1, 0, 0 }, { "#object-in", 0, 0, 0, 1 },
    };
    static const uint32_t lens[] = { BLOCK, 17u, 1u, BLOCK, 40u, BLOCK };
    struct lv2_atom_probe *pr;
    size_t s;

    for (s = 0; s < sizeof(shapes) / sizeof(shapes[0]); s++)
    {
        char why[LV2_CORE_WHY_MAX] = "", uri[128];
        struct lv2_plugin *p;
        struct lv2_instance *in = NULL;
        struct lv2_time t;
        uint32_t b, i, at = 0, bad = 0;

        snprintf(uri, sizeof(uri), "%s%s", ATOM_URI, shapes[s].frag);
        p = open_plugin(g_atom, uri, why);
        CHECK(p != NULL && p->midi_in_port < 0, "atom ui %s: admitted, and its atom input is no MIDI input (%s)", shapes[s].frag, why);
        CHECK(p && (p->patch_in == 2) == shapes[s].patch && p->patch_time == (shapes[s].patch && shapes[s].time)
                  && (p->time_port == 2) == shapes[s].time_port && p->n_atom_in == (uint32_t)shapes[s].fed_empty
                  && (!shapes[s].fed_empty || p->atom_in[0] == 2),
              "atom ui %s: the input is the %s (patch %d, time %d, fed empty %u)", shapes[s].frag,
              shapes[s].patch ? "patch input" : shapes[s].time_port ? "time port" : "input fed empty",
              p ? p->patch_in : -1, p ? p->time_port : -1, p ? p->n_atom_in : 0);
        if (!p || lv2_plugin_load(p, why) != 0 || !(in = lv2_instance_new(p)) || lv2_instance_activate(in, 48000.0, 1, BLOCK, why) != 0)
        {
            CHECK(0, "atom ui %s: runs (%s)", shapes[s].frag, why);
            lv2_instance_free(in);
            lv2_plugin_close(p);
            continue;
        }
        pr = loaded_symbol(g_atom_so, "lv2_atom_probe");
        CHECK(pr != NULL, "atom ui %s: the probe of the atom fixture", shapes[s].frag);
        if (!pr)
        {
            lv2_instance_free(in);
            lv2_plugin_close(p);
            continue;
        }
        memset(pr, 0, sizeof(*pr));
        memset(&t, 0, sizeof(t));
        t.playing = 1;
        t.has = LV2_TIME_HAS_BPM;
        t.bpm = 120.0;
        for (b = 0; b < sizeof(lens) / sizeof(lens[0]); b++)
        {
            const uint32_t n = lens[b];
            float x[BLOCK];

            for (i = 0; i < n; i++)
                x[i] = 0.5f * sinf(0.0613f * (float)(at + i));
            memcpy(lv2_instance_audio_in(in, 0), x, n * sizeof(float));
            t.frame = at;
            lv2_instance_time(in, b == 0 ? &t : NULL);
            g_in_run = 1;
            lv2_instance_run(in, n);
            g_in_run = 0;
            for (i = 0; i < n; i++)
            {
                const float y = x[i] * 0.5f;

                bad += memcmp(&lv2_instance_audio_out(in, 0)[i], &y, sizeof(float)) != 0;
            }
            at += n;
        }
        CHECK(pr->ui_blocks == 6 && pr->ui_valid == 6, "atom ui %s: the input is a valid sequence at every run (%u of %u)",
              shapes[s].frag, pr->ui_valid, pr->ui_blocks);
        CHECK(pr->ui_time == (uint32_t)shapes[s].time && pr->ui_other == 0,
              "atom ui %s: %s transport object read there, and nothing else (%u objects, %u other)", shapes[s].frag,
              shapes[s].time ? "the first block's" : "no", pr->ui_time, pr->ui_other);
        CHECK(bad == 0, "atom ui %s: %u frames in blocks of 64, 17, 1, 64, 40, 64: out = in x 0.5 on every frame (%u differ)",
              shapes[s].frag, at, bad);
        lv2_instance_free(in);
        lv2_plugin_close(p);
    }
    {
        char why[LV2_CORE_WHY_MAX] = "";
        struct lv2_plugin *p = open_plugin(g_atom, ATOM_URI "#value-in", why);

        CHECK(!p && strcmp(why, ATOM_CODE) == 0, "atom ui: an atom input that is no sequence is refused " ATOM_CODE ", not as MIDI (%s)", why);
        lv2_plugin_close(p);
        p = open_plugin(g_atom, ATOM_URI "#ui-many", why);
        CHECK(p && p->n_atom_in == 5, "atom ui: a fifth control input is admitted, fed empty, up to %d are (%s, %u)", LV2_CORE_ATOM_IN_PORTS, why,
              p ? p->n_atom_in : 0);
        lv2_plugin_close(p);
    }
}

/* ---- the CV ports ---- */

#define CV_URI "urn:openmixer:test:cv-fixture"

static void t_cv(void)
{
    char why[LV2_CORE_WHY_MAX] = "";
    struct lv2_plugin *p = open_plugin(g_cv, CV_URI, why);

    CHECK(p != NULL, "cv: the CV fixture is admitted (%s)", why);
    if (p)
    {
        CHECK(p->legs == 1 && p->main_in.port[0] == 0 && p->main_out.port[0] == 1 && p->n_aux_in == 0,
              "cv: its audio is one mono pair, 0 -> 1, and no CV port is read as an auxiliary port (%u)", p->n_aux_in);
        CHECK(p->n_cv_in == 1 && p->cv_in[0] == 2 && p->cv_in_name[0] && strcmp(p->cv_in_name[0], "Mod") == 0,
              "cv: one CV input, port 2, named Mod (%u, %s)", p->n_cv_in, p->cv_in_name[0] ? p->cv_in_name[0] : "-");
        CHECK(p->n_cv_out == 1 && p->cv_out[0] == 3 && p->cv_out_name[0] && strcmp(p->cv_out_name[0], "Env") == 0,
              "cv: one CV output, port 3, named Env (%u, %s)", p->n_cv_out, p->cv_out_name[0] ? p->cv_out_name[0] : "-");
        CHECK(p->n_controls == 0, "cv: a CV port is not a control (%u controls)", p->n_controls);
    }
    lv2_plugin_close(p);
    p = open_plugin(g_cv, CV_URI "#many", why);
    CHECK(p && p->n_cv_in == 16 && p->n_cv_out == 0 && p->n_aux_in == 0, "cv: sixteen CV inputs are admitted, none as an auxiliary port (%s, %u)", why,
          p ? p->n_cv_in : 0);
    if (p)
    {
        uint32_t k, bad = 0;
        char name[8];

        for (k = 0; k < 16; k++)
        {
            snprintf(name, sizeof(name), "CV %u", k);
            bad += p->cv_in[k] != 2 + k || !p->cv_in_name[k] || strcmp(p->cv_in_name[k], name) != 0;
        }
        CHECK(bad == 0, "cv: the sixteen CV inputs are ports 2 to 17 in port order, named CV 0 to CV 15 (%u wrong)", bad);
    }
    lv2_plugin_close(p);
    p = open_plugin(g_cv, CV_URI "#many-out", why);
    CHECK(p && p->n_cv_out == 16 && p->n_cv_in == 0 && p->n_aux_out == 0, "cv: sixteen CV outputs are admitted, none as an auxiliary port (%s, %u)", why,
          p ? p->n_cv_out : 0);
    if (p)
    {
        uint32_t k, bad = 0;

        for (k = 0; k < 16; k++)
            bad += p->cv_out[k] != 2 + k;
        CHECK(bad == 0, "cv: the sixteen CV outputs are ports 2 to 17 in port order (%u wrong)", bad);
    }
    lv2_plugin_close(p);
    p = open_plugin(g_fixture, FIXTURE_URI "#cv", why);
    CHECK(p && p->n_cv_in == 1 && p->cv_in[0] == 2 && p->n_cv_out == 0, "cv: the host fixture's CV twin is admitted, its CV input port 2 (%s)", why);
    lv2_plugin_close(p);
}

/* the CV fixture at `rate`: blocks of several lengths, the CV input a ramp the audio does not share; the audio output is
 * in x mod and the CV output the one-pole of its magnitude, both computed here and compared bit for bit */
static void t_cv_run(double rate)
{
    static const uint32_t lens[] = { BLOCK, 17u, 1u, BLOCK, 40u, BLOCK };
    char why[LV2_CORE_WHY_MAX] = "";
    struct lv2_plugin *p = open_plugin(g_cv, CV_URI, why);
    struct lv2_instance *in = NULL;
    uint32_t b, i, at = 0, out_bad = 0, env_bad = 0;
    float e = 0.0f;

    if (!p || lv2_plugin_load(p, why) != 0 || !(in = lv2_instance_new(p)) || lv2_instance_activate(in, rate, 1, BLOCK, why) != 0)
    {
        CHECK(0, "cv %.0f: the CV fixture runs (%s)", rate, why);
        lv2_instance_free(in);
        lv2_plugin_close(p);
        return;
    }
    for (b = 0; b < sizeof(lens) / sizeof(lens[0]); b++)
    {
        const uint32_t n = lens[b];
        float x[BLOCK], m[BLOCK];

        for (i = 0; i < n; i++)
        {
            x[i] = 0.5f * sinf(0.0613f * (float)(at + i));
            m[i] = (float)(at + i) / 256.0f - 0.25f;
        }
        memcpy(lv2_instance_audio_in(in, 0), x, n * sizeof(float));
        memcpy(lv2_instance_cv_in(in, 0), m, n * sizeof(float));
        g_in_run = 1;
        lv2_instance_run(in, n);
        g_in_run = 0;
        for (i = 0; i < n; i++)
        {
            const float y = x[i] * m[i];

            e = e + 0.125f * (fabsf(y) - e);
            out_bad += memcmp(&lv2_instance_audio_out(in, 0)[i], &y, sizeof(float)) != 0;
            env_bad += memcmp(&lv2_instance_cv_out(in, 0)[i], &e, sizeof(float)) != 0;
        }
        at += n;
    }
    CHECK(out_bad == 0, "cv %.0f: %u frames in blocks of 64, 17, 1, 64, 40, 64: the audio output is the input times the CV input on every frame (%u differ)",
          rate, at, out_bad);
    CHECK(env_bad == 0, "cv %.0f: the CV output is the one-pole of |out| on every frame, across the blocks (%u differ)", rate, env_bad);
    lv2_instance_free(in);
    lv2_plugin_close(p);
}

/* the sixteen-CV twins at 48 kHz, by value: each CV input carries a ramp of its own and the audio output is the weighted
 * sum the fixture computes (the weight k + 1 tells the ports apart); each of the sixteen CV outputs comes back as its
 * weight times the audio input. A port the adapter mis-indexed or never connected changes a value here. */
static void t_cv_many(void)
{
    static const uint32_t lens[] = { BLOCK, 17u, 1u, BLOCK };
    char why[LV2_CORE_WHY_MAX] = "";
    struct lv2_plugin *p = open_plugin(g_cv, CV_URI "#many", why);
    struct lv2_instance *in = NULL;
    uint32_t b, i, k, bad = 0, at = 0;

    if (!p || lv2_plugin_load(p, why) != 0 || !(in = lv2_instance_new(p)) || lv2_instance_activate(in, 48000.0, 1, BLOCK, why) != 0)
        CHECK(0, "cv many: the sixteen-CV-input twin runs (%s)", why);
    else
        for (b = 0; b < sizeof(lens) / sizeof(lens[0]); b++)
        {
            const uint32_t n = lens[b];
            float x[BLOCK];

            for (i = 0; i < n; i++)
                x[i] = 0.5f * sinf(0.0613f * (float)(at + i));
            memcpy(lv2_instance_audio_in(in, 0), x, n * sizeof(float));
            for (k = 0; k < 16; k++)
                for (i = 0; i < n; i++)
                    lv2_instance_cv_in(in, k)[i] = (float)(at + i) / 256.0f - (float)k * 0.125f;
            g_in_run = 1;
            lv2_instance_run(in, n);
            g_in_run = 0;
            for (i = 0; i < n; i++)
            {
                float v = x[i];

                for (k = 0; k < 16; k++)
                    v += (float)(k + 1) * ((float)(at + i) / 256.0f - (float)k * 0.125f);
                bad += memcmp(&lv2_instance_audio_out(in, 0)[i], &v, sizeof(float)) != 0;
            }
            at += n;
        }
    CHECK(bad == 0, "cv many: %u frames in blocks of 64, 17, 1, 64: the audio output is the input plus the weighted sixteen CV inputs on every frame (%u differ)",
          at, bad);
    lv2_instance_free(in);
    lv2_plugin_close(p);

    in = NULL;
    bad = 0;
    at = 0;
    p = open_plugin(g_cv, CV_URI "#many-out", why);
    if (!p || lv2_plugin_load(p, why) != 0 || !(in = lv2_instance_new(p)) || lv2_instance_activate(in, 48000.0, 1, BLOCK, why) != 0)
        CHECK(0, "cv many-out: the sixteen-CV-output twin runs (%s)", why);
    else
        for (b = 0; b < sizeof(lens) / sizeof(lens[0]); b++)
        {
            const uint32_t n = lens[b];
            float x[BLOCK];

            for (i = 0; i < n; i++)
                x[i] = 0.5f * sinf(0.0613f * (float)(at + i));
            memcpy(lv2_instance_audio_in(in, 0), x, n * sizeof(float));
            g_in_run = 1;
            lv2_instance_run(in, n);
            g_in_run = 0;
            for (k = 0; k < 16; k++)
                for (i = 0; i < n; i++)
                {
                    const float v = (float)(k + 1) * x[i];

                    bad += memcmp(&lv2_instance_cv_out(in, k)[i], &v, sizeof(float)) != 0;
                }
            at += n;
        }
    CHECK(bad == 0, "cv many-out: %u frames in blocks of 64, 17, 1, 64: each of the sixteen CV outputs is its weight times the input on every frame (%u differ)",
          at, bad);
    lv2_instance_free(in);
    lv2_plugin_close(p);
}

/* ---- the MIDI ports ---- */

/* the echo's MIDI input and output are its two atom ports, found by what they support; a twin with two MIDI inputs is
 * refused from the TTL alone, and the fixture's atom input that is no sequence is refused, but not as MIDI */
/* #184: a generator, audio outputs and no input of any kind, is admitted as a source, its outputs its main channels;
 * a MIDI source, a MIDI output and no input at all, is hosted with the strip's audio passing through it; a control
 * plugin with no port at all is nothing to host (t_refusals) */
static void t_sources(void)
{
    char why[LV2_CORE_WHY_MAX] = "";
    struct lv2_plugin *p = open_plugin(g_fixture, FIXTURE_URI "#gen", why);

    CHECK(p && p->in_legs == 0 && p->legs == 2 && p->midi_in_port < 0 && p->main_out.port[0] == 0 && p->main_out.port[1] == 1 && !p->passthrough,
          "sources: a generator, a stereo output and no input of any kind, is admitted as a source, its outputs 0 and 1 (%s)", why);
    lv2_plugin_close(p);
    p = open_plugin(g_midi, "urn:openmixer:test:midi-echo#source", why);
    CHECK(p && p->in_legs == 0 && p->midi_in_port < 0 && p->midi_out_port == 0 && p->passthrough,
          "sources: a MIDI source, a MIDI output and no input at all, is hosted with the strip's audio passing through (%s)", why);
    lv2_plugin_close(p);
}

/* one block of a pass-through plugin with the main thread named as the audio role: nothing of its own to feed or read but
 * the controls (the allocation witness is lv2_clap_test's, where both fixtures run under it) */
static void run_ctl(struct lv2_instance *in)
{
    g_in_run = 1;
    lv2_instance_run(in, BLOCK);
    g_in_run = 0;
}

/* #253: a control-only plugin (control ports alone) and a MIDI sink (a MIDI input and control ports, nothing out) are hosted
 * as pass-through tools: no leg of their own, every port connected (the fixtures dereference each one), run() every
 * block and the control outputs read after it */
static void t_control_only(void)
{
    static const uint8_t note[3] = { 0x90, 0x3c, 0x64 }, off[3] = { 0x80, 0x3c, 0x00 }, cc[3] = { 0xb0, 0x07, 0x7f };
    char why[LV2_CORE_WHY_MAX] = "";
    struct lv2_plugin *p = open_plugin(g_fixture, FIXTURE_URI "#ctl-alone", why);
    struct lv2_instance *in = NULL;
    int amount, twice, notes;

    CHECK(p && p->passthrough && p->in_legs == 0 && p->legs == 0 && p->midi_in_port < 0 && p->midi_out_port < 0 && p->n_controls == 2,
          "control only: control ports alone are admitted as a pass-through tool, no leg and no MIDI port (%s)", why);
    amount = p ? control_of(p, "amount") : -1;
    twice = p ? control_of(p, "twice") : -1;
    CHECK(amount >= 0 && twice >= 0 && p->controls[amount].kind == LV2_CONTROL_INPUT && p->controls[twice].kind == LV2_CONTROL_OUTPUT,
          "control only: `amount` is a control input, `twice` a control output (%d, %d)", amount, twice);
    if (amount >= 0 && twice >= 0 && lv2_plugin_load(p, why) == 0 && (in = lv2_instance_new(p)) && lv2_instance_activate(in, 48000.0, 1, BLOCK, why) == 0)
    {
        lv2_instance_control_set(in, (uint32_t)amount, 0.25f);
        run_ctl(in);
        CHECK(lv2_instance_control_get(in, (uint32_t)twice) == 0.5f, "control only: a block with `amount` 0.25 reads `twice` 0.5 after it (%g)",
              lv2_instance_control_get(in, (uint32_t)twice));
        lv2_instance_control_set(in, (uint32_t)amount, 0.75f);
        run_ctl(in);
        CHECK(lv2_instance_control_get(in, (uint32_t)twice) == 1.5f, "control only: the next block with `amount` 0.75 reads 1.5 (%g)",
              lv2_instance_control_get(in, (uint32_t)twice));
    }
    else
        CHECK(0, "control only: the control-only twin runs (%s)", why);
    lv2_instance_free(in);
    lv2_plugin_close(p);

    in = NULL;
    p = open_plugin(g_fixture, FIXTURE_URI "#ctl-only", why);
    CHECK(p && p->passthrough && p->in_legs == 0 && p->midi_in_port == 0 && p->midi_out_port < 0,
          "midi sink: a MIDI input and control ports, nothing out, are admitted as a pass-through tool, MIDI input port 0 (%s)", why);
    notes = p ? control_of(p, "notes") : -1;
    if (notes >= 0 && lv2_plugin_load(p, why) == 0 && (in = lv2_instance_new(p)) && lv2_instance_activate(in, 48000.0, 1, BLOCK, why) == 0)
    {
        lv2_instance_midi_in_add(in, 0, note, 3);
        lv2_instance_midi_in_add(in, 7, cc, 3);
        lv2_instance_midi_in_add(in, 40, off, 3);
        run_ctl(in);
        CHECK(lv2_instance_control_get(in, (uint32_t)notes) == 3.0f, "midi sink: a block with 3 MIDI events reads `notes` 3 (%g)",
              lv2_instance_control_get(in, (uint32_t)notes));
        run_ctl(in);
        CHECK(lv2_instance_control_get(in, (uint32_t)notes) == 0.0f, "midi sink: the next block, with none, reads 0 (%g)",
              lv2_instance_control_get(in, (uint32_t)notes));
    }
    else
        CHECK(0, "midi sink: the MIDI sink twin runs (%s)", why);
    lv2_instance_free(in);
    lv2_plugin_close(p);
}

static void t_midi_ports(void)
{
    char why[LV2_CORE_WHY_MAX] = "";
    struct lv2_plugin *p = open_plugin(g_midi, "urn:openmixer:test:midi-echo", why);

    CHECK(p && p->midi_in_port == 2 && p->midi_out_port == 3 && p->legs == 1,
          "midi: the echo's atom ports are its MIDI input (2) and MIDI output (3), its audio one mono pair (%d, %d)",
          p ? p->midi_in_port : -1, p ? p->midi_out_port : -1);
    lv2_plugin_close(p);
    p = open_plugin(g_fixture, FIXTURE_URI "#atom", why);
    CHECK(!p && strcmp(why, "hosting.features.atom-in-unfed") == 0, "midi: an atom input that is no MIDI port is not refused as MIDI (%s)", why);
    lv2_plugin_close(p);
    p = open_plugin(g_midi, "urn:openmixer:test:midi-echo#synth", why);
    CHECK(p && p->midi_in_port == 0 && p->in_legs == 0 && p->legs == 2 && p->main_out.port[0] == 1 && p->main_out.port[1] == 2,
          "midi: an instrument, a MIDI input and a stereo output with no audio input, is admitted as a source (%s)", why);
    lv2_plugin_close(p);
    p = open_plugin(g_midi, "urn:openmixer:test:midi-echo#two-in", why);
    CHECK(p && p->midi_in_port == 2 && p->n_atom_in == 1 && p->atom_in[0] == 3,
          "midi: a second MIDI input is admitted: the first is the MIDI input, the second an input fed empty (%s)", why);
    lv2_plugin_close(p);
    p = open_plugin(g_midi, "urn:openmixer:test:midi-echo#two-out", why);
    CHECK(p && p->midi_out_port == 3 && p->n_notify == 1 && p->notify_out[0] == 4,
          "midi: a second MIDI output is admitted: the first is the MIDI output, the second an output drained (%s)", why);
    lv2_plugin_close(p);
}

/* ---- the MIDI run ---- */

#define MIDI_URI "urn:openmixer:test:midi-echo"
#define MIDI_CAPACITY 42u       // a 3-byte message takes 24 bytes of a 1016-byte body after its 8-byte sequence header

struct got
{
    uint32_t n;
    int64_t frame[64];
    uint8_t data[64][8];
    uint32_t size[64];
};

/* each event of the last run's MIDI output to fn, the cursor walked the way the adapter walks it */
static void midi_out_each(const struct lv2_instance *in, void (*fn)(void *, int64_t, const uint8_t *, uint32_t), void *ctx)
{
    struct lv2_midi_out c;
    struct lv2_midi_out_event e;

    for (lv2_instance_midi_out_begin(in, &c); lv2_instance_midi_out_next(&c, &e);)
        fn(ctx, e.frame, e.data, e.size);
}

static void collect(void *ctx, int64_t frame, const uint8_t *data, uint32_t size)
{
    struct got *g = ctx;

    if (g->n < 64 && size <= 8)
    {
        g->frame[g->n] = frame;
        g->size[g->n] = size;
        memcpy(g->data[g->n], data, size);
    }
    g->n++;
}

static int same_message(const struct got *g, uint32_t i, int64_t frame, const uint8_t *data, uint32_t size)
{
    return i < g->n && i < 64 && g->frame[i] == frame && g->size[i] == size && memcmp(g->data[i], data, size) == 0;
}

/* the echo's MIDI input and output: what goes in comes out at the same frame, byte for byte, and nothing carries over */
static void t_midi_run(void)
{
    static const uint8_t note[3] = { 0x90, 0x3c, 0x64 }, pc[2] = { 0xc3, 0x05 }, sysex[6] = { 0xf0, 0x7e, 0x00, 0x06, 0x01, 0xf7 };
    static const uint8_t cc[3] = { 0xb1, 0x07, 0x7f }, rt[1] = { 0xf8 };
    char why[LV2_CORE_WHY_MAX] = "";
    struct lv2_plugin *p = open_plugin(g_midi, MIDI_URI, why);
    struct lv2_instance *in = p && lv2_plugin_load(p, why) == 0 ? lv2_instance_new(p) : NULL;
    struct lv2_counters before, after;
    struct got g;
    uint32_t i;

    CHECK(in && lv2_instance_activate(in, 48000.0, 1, BLOCK, why) == 0, "midi run: the echo instantiates and activates (%s)", why);
    if (!in)
    {
        lv2_plugin_close(p);
        return;
    }
    lv2_instance_midi_in_add(in, 0, note, 3);
    lv2_instance_midi_in_add(in, 5, pc, 2);
    lv2_instance_midi_in_add(in, 9, sysex, 6);
    lv2_instance_midi_in_add(in, 17, rt, 1);
    lv2_instance_midi_in_add(in, 63, cc, 3);
    memset(&g, 0, sizeof(g));
    lv2_instance_run(in, BLOCK);
    midi_out_each(in, collect, &g);
    CHECK(g.n == 5 && same_message(&g, 0, 0, note, 3) && same_message(&g, 1, 5, pc, 2) && same_message(&g, 2, 9, sysex, 6)
              && same_message(&g, 3, 17, rt, 1) && same_message(&g, 4, 63, cc, 3),
          "midi run: five messages in, the same five out at their frames: note, a 2-byte program change, sysex, a realtime byte, a CC (%u)", g.n);

    memset(&g, 0, sizeof(g));
    lv2_instance_run(in, BLOCK);
    midi_out_each(in, collect, &g);
    CHECK(g.n == 0, "midi run: a block with no input writes no output: nothing from the last block carries over (%u)", g.n);

    lv2_instance_counters(in, &before);
    for (i = 0; i < MIDI_CAPACITY + 8u; i++)
        lv2_instance_midi_in_add(in, i, note, 3);
    lv2_instance_counters(in, &after);
    memset(&g, 0, sizeof(g));
    lv2_instance_run(in, BLOCK);
    midi_out_each(in, collect, &g);
    CHECK(g.n == MIDI_CAPACITY && after.midi_in_dropped - before.midi_in_dropped == 8,
          "midi run: a block that does not fit keeps the first %u messages and counts the 8 it dropped (%u, %u)",
          MIDI_CAPACITY, g.n, after.midi_in_dropped - before.midi_in_dropped);
    CHECK(same_message(&g, MIDI_CAPACITY - 1u, MIDI_CAPACITY - 1u, note, 3), "midi run: the last one that fits is at its own frame");

    CHECK(lv2_instance_midi_in_add(in, 0, note, 0) == -1, "midi run: a zero-byte message is no message, and counts nothing");

    // a size whose padding wraps to zero is refused before anything is copied: the 3-byte buffer is never read
    lv2_instance_counters(in, &before);
    CHECK(lv2_instance_midi_in_add(in, 0, note, 0xFFFFFFF9u) == -1, "midi run: a 0xFFFFFFF9-byte message is refused, not copied");
    lv2_instance_counters(in, &after);
    CHECK(after.midi_in_dropped - before.midi_in_dropped == 1, "midi run: the oversize message is counted as dropped (%u)",
          after.midi_in_dropped - before.midi_in_dropped);
    memset(&g, 0, sizeof(g));
    lv2_instance_run(in, BLOCK);
    midi_out_each(in, collect, &g);
    CHECK(g.n == 0, "midi run: nothing from the refused message reaches the next block (%u)", g.n);
    lv2_instance_deactivate(in);
    lv2_instance_free(in);
    lv2_plugin_close(p);
}

/* ---- MIDI through ev:EventPort ---- */

#define EV_URI LV2_EVENT_FIXTURE_URI
#define EV_CAPACITY 64u         // a 3-byte event takes 16 bytes (12 of header, padded to 8) of the 1024-byte buffer

static struct lv2_event_fixture *ev_seen(void)
{
    return loaded_symbol(g_ev_so, "lv2_event_fixture");
}

/* the event fixture's ports as the reader reads them, from the TTL */
static void t_event_ports(void)
{
    char why[LV2_CORE_WHY_MAX] = "";
    struct lv2_plugin *p = open_plugin(g_ev, EV_URI "#echo", why);

    CHECK(p && p->midi_in_port == 4 && p->midi_in_event && p->midi_out_port == 5 && p->midi_out_event && p->legs == 2
              && p->in_legs == 2 && p->n_event_in == 0 && p->n_event_out == 0 && p->n_atom_in == 0 && p->n_notify == 0,
          "event: #echo is admitted, its ev:EventPorts its MIDI input (4) and output (5), its audio a stereo pair (%s)", why);
    lv2_plugin_close(p);
    p = open_plugin(g_ev, EV_URI "#two", why);
    CHECK(p && p->midi_in_port == 2 && p->midi_out_port == 4 && p->n_event_in == 1 && p->event_in[0] == 3
              && p->n_event_out == 1 && p->event_out[0] == 5,
          "event: #two is admitted, the first event port each way the note path's, the second fed empty or never read (%s)", why);
    lv2_plugin_close(p);
    p = open_plugin(g_ev, EV_URI "#other-type", why);
    CHECK(!p && strcmp(why, LV2_CODE_MIDI_IN) == 0,
          "event: an ev:EventPort that supports no midi:MidiEvent is refused hosting.features.midi-in-fed-empty (%s)", why);
    CHECK(ev_seen() == NULL, "event: from the TTL alone, before the binary is opened");
    lv2_plugin_close(p);
}

#define LL_URI LV2_LL_MIDI_FIXTURE_URI
#define LL_CAPACITY 53u         // a 3-byte event takes 19 bytes (a double, a size_t, the bytes) of the 1024-byte buffer

static struct lv2_ll_midi_fixture *ll_seen(void)
{
    return loaded_symbol(g_ll_so, "lv2_ll_midi_fixture");
}

/* the ll-plugins MIDI port fixture's ports as the reader reads them, from the TTL */
static void t_ll_midi_ports(void)
{
    char why[LV2_CORE_WHY_MAX] = "";
    struct lv2_plugin *p = open_plugin(g_ll, LL_URI "#echo", why);

    CHECK(p && p->midi_in_port == 4 && p->midi_in_ll && !p->midi_in_event && p->midi_out_port == 5 && p->midi_out_ll
              && !p->midi_out_event && p->legs == 2 && p->in_legs == 2 && p->n_event_in == 0 && p->n_atom_in == 0 && p->n_notify == 0,
          "ll midi: #echo is admitted, its llext:MidiPorts its MIDI input (4) and output (5), its audio a stereo pair (%s)", why);
    lv2_plugin_close(p);
    {
        static const char *const twins[6] = { "#two-in", "#two-out", "#atom-then-ll", "#ll-then-atom", "#ev-then-ll", "#ll-then-ev" };
        char uri[128];
        uint32_t i;

        for (i = 0; i < 6; i++)
        {
            snprintf(uri, sizeof(uri), LL_URI "%s", twins[i]);
            p = open_plugin(g_ll, uri, why);
            CHECK(!p && strcmp(why, LV2_CODE_MIDI_IN) == 0,
                  "ll midi: %s: an llext:MidiPort is the only MIDI port its way, in either index order: refused hosting.features.midi-in-fed-empty (%s)",
                  twins[i], why);
            lv2_plugin_close(p);
        }
    }
    CHECK(ll_seen() == NULL, "ll midi: from the TTL alone, before the binary is opened");
    p = open_plugin(g_ll, LL_URI "#echo", why);
    CHECK(p && p->n_controls == 2 && p->controls[0].port == 6 && p->controls[0].min == -1e9f && p->controls[0].max == 1e9f
              && p->controls[0].def == 0.0f,
          "ll midi: a control port that declares no range is -1e9..1e9, default 0 (%g..%g, %g)",
          p ? (double)p->controls[0].min : 0.0, p ? (double)p->controls[0].max : 0.0, p ? (double)p->controls[0].def : 0.0);
    CHECK(p && p->controls[1].port == 7 && p->controls[1].min == 0.0f && p->controls[1].max == 1e9f && p->controls[1].def == 0.0f,
          "ll midi: a control port with a minimum only keeps it, its maximum 1e9, its default the minimum (%g..%g, %g)",
          p ? (double)p->controls[1].min : 0.0, p ? (double)p->controls[1].max : 0.0, p ? (double)p->controls[1].def : 0.0);
    lv2_plugin_close(p);
}

/* the echo through the instance over LV2_MIDI buffers: what goes in comes out at its frame, a note one key up */
static void t_ll_midi_run(void)
{
    static const uint8_t on[3] = { 0x90, 0x3c, 0x64 }, off[3] = { 0x80, 0x3c, 0x00 }, cc[3] = { 0xb1, 0x07, 0x7f };
    static const uint8_t pc[2] = { 0xc3, 0x05 }, sysex[6] = { 0xf0, 0x7e, 0x00, 0x06, 0x01, 0xf7 };
    static const uint8_t on_up[3] = { 0x90, 0x3d, 0x64 }, off_up[3] = { 0x80, 0x3d, 0x00 };
    char why[LV2_CORE_WHY_MAX] = "";
    struct lv2_plugin *p = open_plugin(g_ll, LL_URI "#echo", why);
    struct lv2_instance *in = p && lv2_plugin_load(p, why) == 0 ? lv2_instance_new(p) : NULL;
    struct lv2_ll_midi_fixture *seen = ll_seen();
    struct lv2_counters before, after;
    struct got g;
    uint32_t i;

    CHECK(in && seen && lv2_instance_activate(in, 48000.0, 1, BLOCK, why) == 0, "ll midi run: #echo instantiates and activates (%s)", why);
    if (!in || !seen)
    {
        lv2_instance_free(in);
        lv2_plugin_close(p);
        return;
    }
    lv2_instance_midi_in_add(in, 0, on, 3);
    lv2_instance_midi_in_add(in, 5, pc, 2);
    lv2_instance_midi_in_add(in, 9, sysex, 6);
    lv2_instance_midi_in_add(in, 17, cc, 3);
    lv2_instance_midi_in_add(in, 63, off, 3);
    memset(&g, 0, sizeof(g));
    lv2_instance_run(in, BLOCK);
    midi_out_each(in, collect, &g);
    CHECK(seen->n == 5 && seen->frame[0] == 0 && seen->size[1] == 2 && seen->frame[2] == 9 && seen->size[2] == 6
              && seen->frame[4] == 63 && memcmp(seen->data[3], cc, 3) == 0 && seen->count_seen == 5 && seen->size_seen == 5u * 16u + 17u,
          "ll midi run: the plugin read five MIDI events at their frames and lengths, walking the buffer as zynadd does; the header's count and size agree (%u, %u, %u)",
          seen->n, seen->count_seen, seen->size_seen);
    // zynadd's step reads the stamp at data + size after the last event: on a partial block that is inside the
    // capacity, whatever bytes lie there (the fixture records it; its value is not a stamp and zynadd's loop stops on
    // the position first); the slack past the capacity is what the full block below reads
    CHECK(seen->trailing_stamp == 0.0, "ll midi run: the stamp zynadd's step reads after the last event lies inside the buffer on a partial block (%g)",
          seen->trailing_stamp);
    CHECK(g.n == 5 && same_message(&g, 0, 0, on_up, 3) && same_message(&g, 1, 5, pc, 2) && same_message(&g, 2, 9, sysex, 6)
              && same_message(&g, 3, 17, cc, 3) && same_message(&g, 4, 63, off_up, 3),
          "ll midi run: five out at their frames, the note on and off one key up, the rest byte for byte (%u)", g.n);

    memset(&g, 0, sizeof(g));
    lv2_instance_run(in, BLOCK);
    midi_out_each(in, collect, &g);
    CHECK(seen->n == 0 && g.n == 0, "ll midi run: a block with no input reads and writes nothing: nothing carries over (%u, %u)", seen->n, g.n);

    lv2_instance_counters(in, &before);
    for (i = 0; i < LL_CAPACITY + 8u; i++)
        lv2_instance_midi_in_add(in, i < BLOCK ? i : BLOCK - 1u, on, 3);
    lv2_instance_counters(in, &after);
    memset(&g, 0, sizeof(g));
    lv2_instance_run(in, BLOCK);
    midi_out_each(in, collect, &g);
    CHECK(seen->n == LL_CAPACITY && g.n == LL_CAPACITY && after.midi_in_dropped - before.midi_in_dropped == 8,
          "ll midi run: a block that does not fit keeps the first %u events and counts the 8 it dropped (%u, %u, %u)", LL_CAPACITY,
          seen->n, g.n, after.midi_in_dropped - before.midi_in_dropped);
    CHECK(same_message(&g, LL_CAPACITY - 1u, LL_CAPACITY - 1u, on_up, 3), "ll midi run: the last one that fits is at its own frame");

    // the range rule's value test (#254): a write to the unbounded port reaches the plugin and the audio, and reads back
    lv2_instance_control_set(in, 0, 2.75f);
    lv2_instance_control_set(in, 1, 1.5f);
    lv2_instance_audio_in(in, 0)[0] = 0.25f;
    lv2_instance_run(in, BLOCK);
    CHECK(seen->trim_seen == 2.75f && seen->floor_seen == 1.5f && lv2_instance_control_get(in, 0) == 2.75f
              && lv2_instance_audio_out(in, 0)[0] == 0.25f + 2.75f + 1.5f,
          "ll midi run: 2.75 written to the unbounded control and 1.5 to the minimum-only one reach the plugin, the audio and read back (%g, %g, out %g)",
          (double)seen->trim_seen, (double)seen->floor_seen, (double)lv2_instance_audio_out(in, 0)[0]);
    lv2_instance_control_set(in, 0, 0.0f);
    lv2_instance_control_set(in, 1, 0.0f);
    lv2_instance_audio_in(in, 0)[0] = 0.0f;

    // a block filled to exactly the capacity: 52 notes (19 bytes each) and 2 program changes (18 each) are 1024 bytes;
    // zynadd's step then reads the stamp at data + capacity, the slack the host keeps past it
    for (i = 0; i < 52u; i++)
        lv2_instance_midi_in_add(in, i, on, 3);
    lv2_instance_midi_in_add(in, 60, pc, 2);
    lv2_instance_midi_in_add(in, 61, pc, 2);
    lv2_instance_counters(in, &before);
    memset(&g, 0, sizeof(g));
    lv2_instance_run(in, BLOCK);
    midi_out_each(in, collect, &g);
    lv2_instance_counters(in, &after);
    CHECK(seen->size_seen == 1024u && seen->n == 54 && g.n == 54 && after.midi_in_dropped == before.midi_in_dropped,
          "ll midi run: a block filled to exactly the capacity (%u bytes) is read whole, 54 events, none dropped (%u, %u)", seen->size_seen, seen->n, g.n);
    CHECK(isinf(seen->trailing_stamp) && seen->trailing_stamp > 0,
          "ll midi run: on the full block the stamp read past the last event is the slack's +inf, inside the host's allocation (%g)", seen->trailing_stamp);

    // the plugin's output spoilt one way at a time: only what lies inside the buffer it was given, in frames, up to
    // its count, from the data the host handed it, is read
    {
        static const struct { uint32_t kind, want; const char *what; } bad[8] =
        {
            { LV2_LL_MIDI_FIXTURE_MOVED, 0, "a buffer whose data pointer the plugin moved is not read" },
            { LV2_LL_MIDI_FIXTURE_WELL, 2, "the output is offered afresh before the next run, its data pointer the host's again, and read" },
            { LV2_LL_MIDI_FIXTURE_OVERSIZE, 0, "an event whose size runs past the buffer is not read" },
            { LV2_LL_MIDI_FIXTURE_STAMP, 1, "an event whose timestamp is negative is skipped, the next one read" },
            { LV2_LL_MIDI_FIXTURE_STAMP_NAN, 1, "an event whose timestamp is NaN is skipped, the next one read" },
            { LV2_LL_MIDI_FIXTURE_STAMP_FAR, 1, "an event whose timestamp is 2^24 is skipped, the next one read" },
            { LV2_LL_MIDI_FIXTURE_COUNT, 1, "a buffer is read up to its event count, not past it" },
            { LV2_LL_MIDI_FIXTURE_SIZE_PAST, 54, "a size past the capacity with a huge count over a buffer full to its capacity reads the 54 events it holds and stops at the capacity" },
        };

        for (i = 0; i < 8; i++)
        {
            seen->misbehave = bad[i].kind;
            lv2_instance_midi_in_add(in, 3, on, 3);
            lv2_instance_midi_in_add(in, 7, off, 3);
            memset(&g, 0, sizeof(g));
            lv2_instance_run(in, BLOCK);
            midi_out_each(in, collect, &g);
            CHECK(seen->n == 2 && g.n == bad[i].want, "ll midi run: %s (%u of 2)", bad[i].what, g.n);
        }
        seen->misbehave = LV2_LL_MIDI_FIXTURE_WELL;
    }
    lv2_instance_deactivate(in);
    lv2_instance_free(in);
    lv2_plugin_close(p);
}

static const char *const *list_without(const char *uri);

/* a list without uri-map: the echo, which requires it, is refused before its binary is opened */
static void without_uri_map(void)
{
    const struct lv2_core_config config = { list_without(LV2_URI_MAP_URI), 1000u, 4096u, 0u, NULL, NULL };
    char why[LV2_CORE_WHY_MAX] = "";
    struct lv2_plugin *p;

    CHECK(lv2_core_configure(&config, why) == 0, "without uri-map: configured");
    p = open_plugin(g_ev, EV_URI "#echo", why);
    CHECK(!p && strcmp(why, LV2_CODE_FEATURES_MISSING) == 0, "without uri-map: #echo refused hosting.features.missing (%s)", why);
    CHECK(ev_seen() == NULL, "without uri-map: before its binary was opened");
    lv2_plugin_close(p);
}

/* ---- a plugin missing a host feature: refused by name, never a crash ---- */

static const char *const *list_without2(const char *a, const char *b);

/* the MIDI echo answers a note in with the same note out: the plugin already running beside a refused one */
static int echo_answers(struct lv2_instance *in)
{
    static const uint8_t note[3] = { 0x90, 0x3c, 0x64 };
    struct got g;

    memset(&g, 0, sizeof(g));
    lv2_instance_midi_in_add(in, 3, note, 3);
    lv2_instance_run(in, BLOCK);
    midi_out_each(in, collect, &g);
    return g.n == 1 && same_message(&g, 0, 3, note, 3);
}

/* #undeclared, the original ll-plugins' shape (no feature in its TTL, uri-map's callback called unchecked), under a
 * list that leaves out what its ev:EventPort needs: refused hosting.features.missing before its binary is opened, under
 * strict options or not, and the echo running beside it keeps running. Without the refusal it is instantiated and
 * jumps to address 0, and the whole process dies. */
static void undeclared_refused(const char *const *list, int strict, const char *label)
{
    const struct lv2_core_config config = { list, 1000u, 4096u, 0u, NULL, NULL };
    char why[LV2_CORE_WHY_MAX] = "";
    struct omx_lv2_feature_options o;
    struct lv2_plugin *echo, *p;
    struct lv2_instance *running, *in = NULL;

    CHECK(lv2_core_configure(&config, why) == 0, "%s: configured", label);
    omx_lv2_feature_options_init(&o);
    o.strict = strict;
    CHECK(lv2_core_feature_options_set(&o, why) == 0, "%s: strict %d", label, strict);
    echo = open_plugin(g_midi, MIDI_URI, why);
    running = echo && lv2_plugin_load(echo, why) == 0 ? lv2_instance_new(echo) : NULL;
    CHECK(running && lv2_instance_activate(running, 48000.0, 1, BLOCK, why) == 0 && echo_answers(running),
          "%s: the MIDI echo runs (%s)", label, why);
    p = open_plugin(g_ev, EV_URI "#undeclared", why);
    if (p && lv2_plugin_load(p, why) == 0 && (in = lv2_instance_new(p)) != NULL)
        lv2_instance_activate(in, 48000.0, 1, BLOCK, why);
    CHECK(!p && strcmp(why, LV2_CODE_FEATURES_MISSING) == 0, "%s: #undeclared refused hosting.features.missing (%s)", label, why);
    CHECK(ev_seen() == NULL, "%s: before its binary was opened", label);
    CHECK(running && echo_answers(running), "%s: the MIDI echo beside it still runs", label);
    lv2_instance_free(in);
    lv2_plugin_close(p);
    lv2_instance_free(running);
    lv2_plugin_close(echo);
}

static void undeclared_without_both(void)
{
    undeclared_refused(list_without2(LV2_URI_MAP_URI, LV2_EVENT_URI), 1, "undeclared, no uri-map nor event");
}

static void undeclared_without_both_lax(void)
{
    undeclared_refused(list_without2(LV2_URI_MAP_URI, LV2_EVENT_URI), 0, "undeclared, no uri-map nor event, not strict");
}

static void undeclared_without_uri_map(void)
{
    undeclared_refused(list_without(LV2_URI_MAP_URI), 1, "undeclared, no uri-map");
}

static void undeclared_without_event(void)
{
    undeclared_refused(list_without(LV2_EVENT_URI), 1, "undeclared, no event");
}

/* the fuzz: lists of the provided features with some left out (each one alone, then 48 drawn from a fixed seed). Under
 * each, the feature probe (which calls every callback it is handed) instantiates, activates and runs, and #undeclared is
 * either refused hosting.features.missing or runs: no feature reaches a plugin with NULL data or a NULL callback, and
 * no list kills the process. */
static uint32_t g_fuzz_mask;

static void fuzz_list(void)
{
    static const char *list[64];
    struct lv2_core_config config = { list, 1000u, 4096u, 0u, NULL, NULL };
    char why[LV2_CORE_WHY_MAX] = "";
    uint32_t i, k = 0;
    const char *what[2] = { LV2_FEATURE_PROBE_URI, EV_URI "#undeclared" };
    const char *dir[2] = { g_fp, g_ev };
    int j;

    for (i = 0; lv2_core_provided[i]; i++)
        if (!(g_fuzz_mask & (1u << i)))
            list[k++] = lv2_core_provided[i];
    list[k] = NULL;
    CHECK(lv2_core_configure(&config, why) == 0, "fuzz 0x%x: configured", g_fuzz_mask);
    for (j = 0; j < 2; j++)
    {
        struct lv2_plugin *p = open_plugin(dir[j], what[j], why);
        struct lv2_instance *in = p && lv2_plugin_load(p, why) == 0 ? lv2_instance_new(p) : NULL;
        int ran = in && lv2_instance_activate(in, 48000.0, 1, BLOCK, why) == 0;

        if (ran)
            lv2_instance_run(in, BLOCK);
        if (j == 0)
            CHECK(ran, "fuzz 0x%x: the probe instantiates and runs (%s)", g_fuzz_mask, why);
        else
            CHECK(ran || (!p && strcmp(why, LV2_CODE_FEATURES_MISSING) == 0),
                  "fuzz 0x%x: #undeclared runs or is refused hosting.features.missing (%s)", g_fuzz_mask, why);
        lv2_instance_free(in);
        lv2_plugin_close(p);
    }
}

static void t_missing_feature(void)
{
    uint32_t n = 0, i, seed = 0x5eedu;
    char label[64];

    in_child("undeclared, no uri-map nor event", undeclared_without_both);
    in_child("undeclared, no uri-map nor event, not strict", undeclared_without_both_lax);
    in_child("undeclared, no uri-map", undeclared_without_uri_map);
    in_child("undeclared, no event", undeclared_without_event);
    while (lv2_core_provided[n])
        n++;
    for (i = 0; i < n + 48u; i++)
    {
        seed = seed * 1664525u + 1013904223u;
        g_fuzz_mask = i < n ? 1u << i : (seed >> 8) & ((1u << n) - 1u);
        snprintf(label, sizeof(label), "fuzz 0x%x", g_fuzz_mask);
        in_child(label, fuzz_list);
    }
}

/* the echo through the instance: what goes in comes out at its frame, a note one key up, the rest as it came */
static void t_event_run(void)
{
    static const uint8_t on[3] = { 0x90, 0x3c, 0x64 }, off[3] = { 0x80, 0x3c, 0x00 }, cc[3] = { 0xb1, 0x07, 0x7f };
    static const uint8_t pc[2] = { 0xc3, 0x05 }, sysex[6] = { 0xf0, 0x7e, 0x00, 0x06, 0x01, 0xf7 };
    static const uint8_t on_up[3] = { 0x90, 0x3d, 0x64 }, off_up[3] = { 0x80, 0x3d, 0x00 };
    char why[LV2_CORE_WHY_MAX] = "";
    struct lv2_plugin *p = open_plugin(g_ev, EV_URI "#echo", why);
    struct lv2_instance *in = p && lv2_plugin_load(p, why) == 0 ? lv2_instance_new(p) : NULL;
    struct lv2_event_fixture *seen = ev_seen();
    struct lv2_counters before, after;
    struct got g;
    uint32_t i;

    CHECK(in && seen && lv2_instance_activate(in, 48000.0, 1, BLOCK, why) == 0, "event run: #echo instantiates and activates (%s)", why);
    if (!in || !seen)
    {
        lv2_instance_free(in);
        lv2_plugin_close(p);
        return;
    }
    CHECK(seen->midi_type != 0 && seen->midi_type == omx_lv2_urid_map(LV2_MIDI__MidiEvent),
          "event run: uri-map handed the plugin midi:MidiEvent's id, urid:map's (%u)", seen->midi_type);
    lv2_instance_midi_in_add(in, 0, on, 3);
    lv2_instance_midi_in_add(in, 5, pc, 2);
    lv2_instance_midi_in_add(in, 9, sysex, 6);
    lv2_instance_midi_in_add(in, 17, cc, 3);
    lv2_instance_midi_in_add(in, 63, off, 3);
    memset(&g, 0, sizeof(g));
    lv2_instance_run(in, BLOCK);
    midi_out_each(in, collect, &g);
    CHECK(seen->n == 5 && seen->other == 0 && seen->frame[0] == 0 && seen->size[1] == 2 && seen->frame[2] == 9 && seen->size[2] == 6
              && seen->frame[4] == 63 && memcmp(seen->data[3], cc, 3) == 0,
          "event run: the plugin read five MIDI events of the MIDI type at their frames and lengths (%u, other %u)", seen->n, seen->other);
    CHECK(g.n == 5 && same_message(&g, 0, 0, on_up, 3) && same_message(&g, 1, 5, pc, 2) && same_message(&g, 2, 9, sysex, 6)
              && same_message(&g, 3, 17, cc, 3) && same_message(&g, 4, 63, off_up, 3),
          "event run: five out at their frames, the note on and off one key up, the rest byte for byte (%u)", g.n);

    memset(&g, 0, sizeof(g));
    lv2_instance_run(in, BLOCK);
    midi_out_each(in, collect, &g);
    CHECK(seen->n == 0 && g.n == 0, "event run: a block with no input reads and writes nothing: nothing carries over (%u, %u)", seen->n, g.n);

    lv2_instance_counters(in, &before);
    for (i = 0; i < EV_CAPACITY + 8u; i++)
        lv2_instance_midi_in_add(in, i < BLOCK ? i : BLOCK - 1u, on, 3);
    lv2_instance_counters(in, &after);
    memset(&g, 0, sizeof(g));
    lv2_instance_run(in, BLOCK);
    midi_out_each(in, collect, &g);
    CHECK(seen->n == EV_CAPACITY && g.n == EV_CAPACITY && after.midi_in_dropped - before.midi_in_dropped == 8,
          "event run: a block that does not fit keeps the first %u events and counts the 8 it dropped (%u, %u, %u)", EV_CAPACITY,
          seen->n, g.n, after.midi_in_dropped - before.midi_in_dropped);
    CHECK(same_message(&g, EV_CAPACITY - 1u, EV_CAPACITY - 1u, on_up, 3), "event run: the last one that fits is at its own frame");

    // the plugin's output spoilt one way at a time: only what lies inside the buffer it was given, in frames, up to
    // its count, is read
    {
        static const struct { uint32_t kind, want; const char *what; } bad[4] =
        {
            { LV2_EVENT_FIXTURE_MOVED, 0, "a buffer whose data pointer the plugin moved is not read" },
            { LV2_EVENT_FIXTURE_OVERSIZE, 0, "an event whose size runs past the buffer is not read" },
            { LV2_EVENT_FIXTURE_STAMP, 0, "a buffer whose stamps are not frames is not read" },
            { LV2_EVENT_FIXTURE_COUNT, 1, "a buffer is read up to its event count, not past it" },
        };

        for (i = 0; i < 4; i++)
        {
            seen->misbehave = bad[i].kind;
            lv2_instance_midi_in_add(in, 1, on, 3);
            lv2_instance_midi_in_add(in, 2, cc, 3);
            memset(&g, 0, sizeof(g));
            lv2_instance_run(in, BLOCK);
            midi_out_each(in, collect, &g);
            CHECK(seen->n == 2 && g.n == bad[i].want, "event run: %s (%u read of 2)", bad[i].what, g.n);
        }
        seen->misbehave = LV2_EVENT_FIXTURE_WELL;
        lv2_instance_midi_in_add(in, 1, on, 3);
        memset(&g, 0, sizeof(g));
        lv2_instance_run(in, BLOCK);
        midi_out_each(in, collect, &g);
        CHECK(g.n == 1 && same_message(&g, 0, 1, on_up, 3), "event run: and the next well-formed block is read again (%u)", g.n);
    }

    lv2_instance_counters(in, &before);
    CHECK(lv2_instance_midi_in_add(in, 0, on, 0x10000u) == -1, "event run: a message past an event's 16-bit size is refused, not copied");
    lv2_instance_counters(in, &after);
    CHECK(after.midi_in_dropped - before.midi_in_dropped == 1, "event run: and counted as dropped (%u)",
          after.midi_in_dropped - before.midi_in_dropped);
    lv2_instance_deactivate(in);
    lv2_instance_free(in);
    lv2_plugin_close(p);

    // #two: the first input reads the note and the second nothing; the plugin writes it to both outputs and the host
    // reads the first alone
    p = open_plugin(g_ev, EV_URI "#two", why);
    in = p && lv2_plugin_load(p, why) == 0 ? lv2_instance_new(p) : NULL;
    seen = ev_seen();
    CHECK(in && lv2_instance_activate(in, 48000.0, 1, BLOCK, why) == 0, "event run: #two instantiates and activates (%s)", why);
    if (in && seen)
    {
        lv2_instance_midi_in_add(in, 3, on, 3);
        memset(&g, 0, sizeof(g));
        lv2_instance_run(in, BLOCK);
        midi_out_each(in, collect, &g);
        CHECK(seen->n == 1 && seen->b == 0 && seen->frame[0] == 3, "event run: #two's first input read the note, its second nothing (%u, %u)",
              seen->n, seen->b);
        CHECK(g.n == 1 && same_message(&g, 0, 3, on, 3), "event run: written to both outputs, read once from the first (%u)", g.n);
        lv2_instance_deactivate(in);
    }
    lv2_instance_free(in);
    lv2_plugin_close(p);
}

/* an atom MIDI port and an ev:EventPort MIDI port each way, in both index orders: the first each way is the note path's,
 * the second input fed empty and the second output never read */
static void t_event_mixed(void)
{
    static const uint8_t on[3] = { 0x90, 0x3c, 0x64 };
    static const struct { const char *frag; int ev_first; } twins[2] = { { "#mixed-atom-first", 0 }, { "#mixed-ev-first", 1 } };
    char why[LV2_CORE_WHY_MAX] = "", uri[96];
    struct lv2_event_fixture *seen;
    struct lv2_plugin *p;
    struct lv2_instance *in;
    struct got g;
    uint32_t t;

    for (t = 0; t < 2; t++)
    {
        const int ev = twins[t].ev_first;

        snprintf(uri, sizeof(uri), "%s%s", EV_URI, twins[t].frag);
        p = open_plugin(g_ev, uri, why);
        CHECK(p && p->midi_in_port == 2 && p->midi_in_event == ev && p->midi_out_port == 4 && p->midi_out_event == ev
                  && (ev ? p->n_atom_in == 1 && p->atom_in[0] == 3 && p->n_notify == 1 && p->notify_out[0] == 5 && p->n_event_in == 0
                         && p->n_event_out == 0
                         : p->n_event_in == 1 && p->event_in[0] == 3 && p->n_event_out == 1 && p->event_out[0] == 5 && p->n_atom_in == 0
                           && p->n_notify == 0),
              "event mixed %s: the first port each way (2 in, 4 out) is the note path's, the second (3, 5) fed empty or never read (%s)",
              twins[t].frag, why);
        in = p && lv2_plugin_load(p, why) == 0 ? lv2_instance_new(p) : NULL;
        seen = ev_seen();
        CHECK(in && seen && lv2_instance_activate(in, 48000.0, 1, BLOCK, why) == 0, "event mixed %s: activates (%s)", twins[t].frag, why);
        if (in && seen)
        {
            lv2_instance_midi_in_add(in, 3, on, 3);
            memset(&g, 0, sizeof(g));
            lv2_instance_run(in, BLOCK);
            midi_out_each(in, collect, &g);
            CHECK((ev ? seen->ev_in == 1 && seen->atom_in == 0 : seen->atom_in == 1 && seen->ev_in == 0),
                  "event mixed %s: the note reached the first input alone (atom %u, event %u)", twins[t].frag, seen->atom_in, seen->ev_in);
            CHECK(g.n == 1 && same_message(&g, 0, 3, on, 3),
                  "event mixed %s: written to both outputs, read once, from the first, at its frame (%u)", twins[t].frag, g.n);
            lv2_instance_deactivate(in);
        }
        lv2_instance_free(in);
        lv2_plugin_close(p);
    }
}

/* a table that cannot map midi:MidiEvent (its copy refused): the id is 0, the event extension's reference-counted type,
 * and an ev:EventPort plugin is refused hosting.no-realisation before it is instantiated. A child: the table is the
 * process's */
static void event_zero_id(void)
{
    const struct lv2_core_config config = { lv2_core_provided, 1000u, 4096u, 0u, NULL, NULL };
    char why[LV2_CORE_WHY_MAX] = "";
    struct lv2_event_fixture *seen;
    struct lv2_plugin *p;
    struct lv2_instance *in;

    g_strdup_fail = LV2_MIDI__MidiEvent;
    CHECK(lv2_core_configure(&config, why) == 0, "zero id: configured");
    CHECK(omx_lv2_urid_map(LV2_MIDI__MidiEvent) == 0, "zero id: midi:MidiEvent maps to 0, its copy refused");
    p = open_plugin(g_ev, EV_URI "#echo", why);
    in = p && lv2_plugin_load(p, why) == 0 ? lv2_instance_new(p) : NULL;
    seen = ev_seen();
    CHECK(in && seen && lv2_instance_activate(in, 48000.0, 1, BLOCK, why) == -1 && strcmp(why, LV2_CODE_NO_REALISATION) == 0,
          "zero id: #echo is refused hosting.no-realisation (%s)", why);
    CHECK(seen && seen->instantiated == 0, "zero id: before it was instantiated (%u)", seen ? seen->instantiated : 0u);
    lv2_instance_free(in);
    lv2_plugin_close(p);
    g_strdup_fail = NULL;
}

/* ---- the worker gain ---- */

static struct lv2_worker_gain_probe *probe(void)
{
    return loaded_symbol(g_wg_so, "lv2_worker_gain_probe");
}

/* render tone blocks until the output sits `want_db` under the input (or `max_blocks` pass), sleeping between blocks so
 * the worker thread gets the CPU the way it would between quanta: the blocks it took, or -1 */
static int render_until(struct lv2_instance *in, double want_db, int max_blocks, double *level_db)
{
    float x[BLOCK], y[BLOCK];
    int b;

    for (b = 0; b < max_blocks; b++)
    {
        tone(x, BLOCK, 0.5f, (uint32_t)b * BLOCK);
        run_block(in, x, y);
        *level_db = 20.0 * log10(rms(y, BLOCK) / rms(x, BLOCK));
        if (fabs(*level_db - want_db) < 0.01)
            return b + 1;
        usleep(200);
    }
    return -1;
}

static int is_main(void *ctx)
{
    (void)ctx;
    return g_in_run && pthread_equal(pthread_self(), g_main);
}

static int always(void *ctx)
{
    return *(const int *)ctx;
}

static void t_worker(double rate)
{
    char why[LV2_CORE_WHY_MAX] = "";
    struct lv2_plugin *p = open_plugin(g_wg, LV2_WORKER_GAIN_URI, why);
    struct lv2_worker_gain_probe *pr;
    struct lv2_instance *in;
    struct lv2_counters c;
    int threads0, threads1, blocks, gain, yes = 1, no = 0;
    unsigned works0;
    double level = 0;

    CHECK(p && lv2_plugin_load(p, why) == 0, "worker %.0f: open and load (%s)", rate, why);
    pr = p ? probe() : NULL;
    if (!pr)
    {
        lv2_plugin_close(p);
        return;
    }
    memset(pr, 0, sizeof(*pr));
    gain = control_of(p, "gain_db");
    in = lv2_instance_new(p);
    lv2_instance_set_role(in, is_main, NULL);
    // the baseline once the last rate's worker has left /proc: a joined thread can stay listed a moment
    threads0 = thread_count_reaching(1);
    CHECK(lv2_instance_activate(in, rate, 1, BLOCK, why) == 0, "worker %.0f: a plugin requiring urid:map, worker:schedule and options activates (%s)", rate, why);
    CHECK(pr->rate_option == rate, "worker %.0f: options carried param:sampleRate %.0f", rate, pr->rate_option);
    CHECK(pr->max_block_option == (int32_t)BLOCK && pr->min_block_option == 1,
          "worker %.0f: options carried bufsz:minBlockLength %d, maxBlockLength %d (the activation's)", rate, pr->min_block_option, pr->max_block_option);
    CHECK(pr->nominal_block_option == (int32_t)BLOCK, "worker %.0f: options carried bufsz:nominalBlockLength %d, the activation's max", rate, pr->nominal_block_option);
    CHECK(pr->saw_bounded, "worker %.0f: bufsz:boundedBlockLength was in the features", rate);
    CHECK(pr->unmap_round_trip, "worker %.0f: urid:unmap gave back the URI urid:map was handed", rate);
    CHECK(pr->log_answered, "worker %.0f: log:log answered the plugin's printf", rate);
    CHECK(thread_count() == threads0 + 1, "worker %.0f: the instance owns ONE worker thread (%d -> %d threads)", rate, threads0, thread_count());
    CHECK(render_until(in, 0.0, 200, &level) > 0, "worker %.0f: at the default the output is the input (%.3f dB)", rate, level);
    works0 = atomic_load(&pr->works);
    lv2_instance_control_set(in, (uint32_t)gain, -20.0f);
    blocks = render_until(in, -20.0, 20000, &level);
    CHECK(blocks > 0, "worker %.0f: the gain reached the audio through the round trip after %d blocks: %.3f dB", rate, blocks, level);
    CHECK(atomic_load(&pr->works) > works0 && atomic_load(&pr->responses) == atomic_load(&pr->works),
          "worker %.0f: work() ran %u times, every response drained (%u)", rate, atomic_load(&pr->works), atomic_load(&pr->responses));
    CHECK(!pthread_equal(pr->work_thread, g_main) && pthread_equal(pr->run_thread, g_main),
          "worker %.0f: work() ran on the instance's own thread, not the thread that runs the plugin", rate);
    CHECK(atomic_load(&pr->mapped_in_work) > 0, "worker %.0f: urid:map answers from the worker thread", rate);
    lv2_instance_counters(in, &c);
    CHECK(atomic_load(&pr->over_block) == 0 && c.schedule_refused == 0 && c.respond_strikes == 0 && c.responses_refused == 0,
          "worker %.0f: no block over maxBlockLength, no NO_SPACE, no stray respond", rate);
    CHECK(c.map_on_audio == 0 && c.schedule_off_audio == 0, "worker %.0f: the role: map off the audio role, schedule on it (%u, %u)", rate, c.map_on_audio, c.schedule_off_audio);

    // the predicate decides: told every thread is the audio role, the worker's map is counted; told none is, the
    // schedule from run() is
    lv2_instance_set_role(in, always, &yes);
    lv2_instance_control_set(in, (uint32_t)gain, -6.0f);
    render_until(in, -6.0, 20000, &level);
    lv2_instance_set_role(in, always, &no);
    lv2_instance_control_set(in, (uint32_t)gain, -12.0f);
    render_until(in, -12.0, 20000, &level);
    lv2_instance_counters(in, &c);
    CHECK(c.map_on_audio > 0 && c.schedule_off_audio > 0, "worker %.0f: the host's predicate classifies them (map on audio %u, schedule off audio %u)", rate, c.map_on_audio, c.schedule_off_audio);

    lv2_instance_deactivate(in);
    threads1 = thread_count_reaching(threads0);
    CHECK(threads1 == threads0, "worker %.0f: the worker thread was joined at deactivate (%d threads, %d before)", rate, threads1, threads0);
    CHECK(lv2_instance_activate(in, rate, 1, BLOCK, why) == 0 && atomic_load(&pr->instantiated) == 1 && atomic_load(&pr->activated) == 2,
          "worker %.0f: the same rate activates again without instantiating (%u, %u)", rate, atomic_load(&pr->instantiated), atomic_load(&pr->activated));
    CHECK(lv2_instance_activate(in, rate * 2.0, 1, BLOCK, why) == 0 && atomic_load(&pr->instantiated) == 2 && atomic_load(&pr->cleaned_up) == 1,
          "worker %.0f: a rate change instantiates anew", rate);
    lv2_instance_free(in);
    CHECK(atomic_load(&pr->cleaned_up) == 2, "worker %.0f: cleanup ran once per instance", rate);
    lv2_plugin_close(p);
}

/* a request scheduled in the last run() before deactivate (or reset) is not dropped: work() runs, work_response is told,
 * before the plugin's deactivate. One block, then the call; no block follows to drain the queue. The counts are
 * the plugin's own, read after the call and again at cleanup */
static void t_worker_drain(int via_reset)
{
    char why[LV2_CORE_WHY_MAX] = "";
    const char *what = via_reset ? "reset" : "deactivate";
    struct lv2_plugin *p = open_plugin(g_wg, LV2_WORKER_GAIN_URI, why);
    struct lv2_worker_gain_probe *pr;
    struct lv2_instance *in;
    float x[BLOCK], y[BLOCK];
    int gain;

    CHECK(p && lv2_plugin_load(p, why) == 0, "worker drain (%s): open and load (%s)", what, why);
    pr = p ? probe() : NULL;
    if (!pr)
    {
        lv2_plugin_close(p);
        return;
    }
    memset(pr, 0, sizeof(*pr));
    gain = control_of(p, "gain_db");
    in = lv2_instance_new(p);
    CHECK(lv2_instance_activate(in, 48000.0, 1, BLOCK, why) == 0, "worker drain (%s): activates (%s)", what, why);
    lv2_instance_control_set(in, (uint32_t)gain, -6.0f);
    tone(x, BLOCK, 0.5f, 0);
    run_block(in, x, y);
    CHECK(atomic_load(&pr->scheduled) == 1, "worker drain (%s): the last run() scheduled one request (%u)", what, atomic_load(&pr->scheduled));
    if (via_reset)
        CHECK(lv2_instance_reset(in) == 0, "worker drain (%s): reset succeeds", what);
    else
        lv2_instance_deactivate(in);
    CHECK(atomic_load(&pr->works) == atomic_load(&pr->scheduled),
          "worker drain (%s): every scheduled request went through work() (%u of %u)", what, atomic_load(&pr->works), atomic_load(&pr->scheduled));
    CHECK(atomic_load(&pr->responses) == atomic_load(&pr->works),
          "worker drain (%s): every response was delivered to work_response (%u of %u)", what, atomic_load(&pr->responses), atomic_load(&pr->works));
    lv2_instance_free(in);
    CHECK(atomic_load(&pr->cleaned_up) == 1 && atomic_load(&pr->responses) == atomic_load(&pr->scheduled),
          "worker drain (%s): at cleanup the counts match (scheduled %u, work %u, response %u)", what, atomic_load(&pr->scheduled), atomic_load(&pr->works), atomic_load(&pr->responses));
    lv2_plugin_close(p);
}

/* ---- lv2_instance_keep: the block lengths the plugin was told, not the buffers' ---- */

static void t_keep(void)
{
    char why[LV2_CORE_WHY_MAX] = "";
    struct lv2_plugin *p = open_plugin(g_wg, LV2_WORKER_GAIN_LIVE_URI, why);
    struct lv2_instance *in = NULL;

    CHECK(p && lv2_plugin_load(p, why) == 0 && (in = lv2_instance_new(p)) != NULL, "keep: the live twin opens (%s)", why);
    if (in)
    {
        lv2_instance_set_role(in, is_main, NULL);
        CHECK(lv2_instance_activate(in, 48000.0, 1, 512, why) == 0 && lv2_instance_keep(in, 48000.0, 1, 512) == 1,
              "keep: active at 512, an activate at 512 may keep it (%s)", why);
        CHECK(lv2_instance_keep(in, 96000.0, 1, 512) == 0 && lv2_instance_keep(in, 48000.0, 1, 1024) == 0
                  && lv2_instance_keep(in, 48000.0, 2, 512) == 0,
              "keep: another rate, a longer block or another shortest block may not");
        CHECK(lv2_instance_activate(in, 48000.0, 1, 256, why) == 0 && lv2_instance_keep(in, 48000.0, 1, 256) == 1,
              "keep: told 256 through options:interface, an activate at 256 may keep it (%s)", why);
        CHECK(lv2_instance_keep(in, 48000.0, 1, 512) == 0,
              "keep: but one at 512, the buffers' length, may not: the plugin was told 256 and would get 512-frame blocks");
        lv2_instance_deactivate(in);
        CHECK(lv2_instance_keep(in, 48000.0, 1, 256) == 0, "keep: nor once it is LV2 deactivated");
        lv2_instance_free(in);
    }
    lv2_plugin_close(p);
}

/* ---- the configured list ---- */

/* the URIs lv2_core_provided holds, its NULL not counted */
#define PROVIDED_COUNT (sizeof((const char *const[])LV2_CORE_PROVIDED_INIT) / sizeof(const char *) - 1u)

/* room for every provided URI, the one list_plus appends and the NULL */
static const char *g_list[PROVIDED_COUNT + 2u];

static const char *const *list_without(const char *uri)
{
    uint32_t k = 0, i;

    for (i = 0; lv2_core_provided[i]; i++)
        if (strcmp(lv2_core_provided[i], uri) != 0)
            g_list[k++] = lv2_core_provided[i];
    g_list[k] = NULL;
    return g_list;
}

static const char *const *list_without2(const char *a, const char *b)
{
    uint32_t k = 0, i;

    for (i = 0; lv2_core_provided[i]; i++)
        if (strcmp(lv2_core_provided[i], a) != 0 && strcmp(lv2_core_provided[i], b) != 0)
            g_list[k++] = lv2_core_provided[i];
    g_list[k] = NULL;
    return g_list;
}

static const char *const *list_plus(const char *uri)
{
    uint32_t k = 0, i;

    for (i = 0; lv2_core_provided[i]; i++)
        g_list[k++] = lv2_core_provided[i];
    g_list[k++] = uri;
    g_list[k] = NULL;
    return g_list;
}

static void refused_with(const char *const *list, const char *dir, const char *uri, const char *label)
{
    const struct lv2_core_config config = { list, 1000u, 4096u, 0u, NULL, NULL };
    char why[LV2_CORE_WHY_MAX] = "";
    struct lv2_plugin *p;

    CHECK(lv2_core_configure(&config, why) == 0, "%s: configured", label);
    p = open_plugin(dir, uri, why);
    CHECK(!p && strcmp(why, "hosting.features.missing") == 0, "%s: %s refused hosting.features.missing (%s)", label, uri, why);
    CHECK(loaded_symbol(g_wg_so, "lv2_worker_gain_probe") == NULL, "%s: before its binary was opened, so before instantiate", label);
    lv2_plugin_close(p);
}

static void without_worker(void)
{
    refused_with(list_without(LV2_WORKER__schedule), g_wg, LV2_WORKER_GAIN_URI, "without worker:schedule");
}

static void without_any(void)
{
    refused_with(NULL, g_wg, LV2_WORKER_GAIN_URI, "with no list");
}

static void without_default_state(void)
{
    refused_with(list_without(LV2_STATE__loadDefaultState), g_fixture, FIXTURE_URI, "without loadDefaultState");
}

/* ---- the feature options ---- */

#define PROBE_SEVEN (LV2_FEATURE_PROBE_MAP | LV2_FEATURE_PROBE_UNMAP | LV2_FEATURE_PROBE_OPTIONS \
                     | LV2_FEATURE_PROBE_BOUNDED | LV2_FEATURE_PROBE_WORKER | LV2_FEATURE_PROBE_DEFAULT_STATE \
                     | LV2_FEATURE_PROBE_LOG | LV2_FEATURE_PROBE_RTMEMPOOL | LV2_FEATURE_PROBE_RTMEMPOOL_V1 \
                     | LV2_FEATURE_PROBE_RTMEMPOOL_SPELLED)
/* the features the configured list adds after the eight: mapPath and freePath (makePath needs a root), uri-map and
 * event */
#define PROBE_PATHS (LV2_FEATURE_PROBE_MAP_PATH | LV2_FEATURE_PROBE_FREE_PATH | LV2_FEATURE_PROBE_URI_MAP \
                     | LV2_FEATURE_PROBE_EVENT)

static const uint32_t g_probe_bit[OMX_LV2_FEATURE_KINDS] =
{
    [OMX_LV2_F_MAP] = LV2_FEATURE_PROBE_MAP,
    [OMX_LV2_F_UNMAP] = LV2_FEATURE_PROBE_UNMAP,
    [OMX_LV2_F_OPTIONS] = LV2_FEATURE_PROBE_OPTIONS,
    [OMX_LV2_F_BOUNDED] = LV2_FEATURE_PROBE_BOUNDED,
    [OMX_LV2_F_WORKER] = LV2_FEATURE_PROBE_WORKER,
    [OMX_LV2_F_DEFAULT_STATE] = LV2_FEATURE_PROBE_DEFAULT_STATE,
    [OMX_LV2_F_LOG] = LV2_FEATURE_PROBE_LOG,
    [OMX_LV2_F_RTMEMPOOL] = LV2_FEATURE_PROBE_RTMEMPOOL | LV2_FEATURE_PROBE_RTMEMPOOL_V1 | LV2_FEATURE_PROBE_RTMEMPOOL_SPELLED,
};

/* the probe `uri` opened, instantiated by an activation of `min` to `max` under the options now, and freed: a copy of
 * what it saw (the binary is closed with the plugin), NULL when it was refused, with `why` */
static const struct lv2_feature_probe *probe_sees(const char *uri, uint32_t min, uint32_t max, char why[LV2_CORE_WHY_MAX])
{
    static struct lv2_feature_probe copy;
    struct lv2_plugin *p = open_plugin(g_fp, uri, why);
    struct lv2_feature_probe *seen;
    struct lv2_instance *in;
    int ok;

    if (!p || lv2_plugin_load(p, why) != 0)
    {
        lv2_plugin_close(p);
        return NULL;
    }
    seen = loaded_symbol(g_fp_so, "lv2_feature_probe");
    if (seen)
        memset(seen, 0, sizeof(*seen));
    in = lv2_instance_new(p);
    ok = in && lv2_instance_activate(in, 48000.0, min, max, why) == 0 && seen;
    if (ok)
        copy = *seen;
    lv2_instance_free(in);
    lv2_plugin_close(p);
    return ok ? &copy : NULL;
}

/* the longest event an event buffer carries, 65516 bytes, through a buffer that holds more: kept and read back whole; one
 * byte more refused and counted, never written; an output event that long or longer is not read. A child: the atom
 * buffer is a configuration of its own, and an alarm turns a hang into a failure */
static uint32_t g_big_n, g_big_size;

static void big_collect(void *ctx, int64_t frame, const uint8_t *data, uint32_t size)
{
    (void)ctx;
    (void)frame;
    (void)data;
    g_big_n++;
    g_big_size = size;
}

static void event_big(void)
{
    static uint8_t msg[65517];
    const struct lv2_core_config config = { lv2_core_provided, 1000u, 4096u, 131072u, NULL, NULL };
    char why[LV2_CORE_WHY_MAX] = "";
    struct lv2_plugin *p;
    struct lv2_instance *in;
    struct lv2_event_fixture *seen;
    struct lv2_counters before, after;

    alarm(30);
    CHECK(lv2_core_configure(&config, why) == 0, "event big: configured with a 128 KiB atom buffer (%s)", why);
    p = open_plugin(g_ev, EV_URI "#echo", why);
    in = p && lv2_plugin_load(p, why) == 0 ? lv2_instance_new(p) : NULL;
    seen = ev_seen();
    CHECK(in && seen && lv2_instance_activate(in, 48000.0, 1, BLOCK, why) == 0, "event big: #echo activates (%s)", why);
    if (!in || !seen)
        return;
    memset(msg, 0x11, sizeof(msg));
    msg[0] = 0xf0;
    lv2_instance_counters(in, &before);
    CHECK(lv2_instance_midi_in_add(in, 0, msg, 65516u) == 0, "event big: a 65516-byte message fits the buffer and is kept");
    CHECK(lv2_instance_midi_in_add(in, 1, msg, 65517u) == -1, "event big: a 65517-byte message is refused: its padded length is past 16 bits");
    lv2_instance_counters(in, &after);
    CHECK(after.midi_in_dropped - before.midi_in_dropped == 1, "event big: and counted as dropped (%u)", after.midi_in_dropped - before.midi_in_dropped);
    g_big_n = g_big_size = 0;
    lv2_instance_run(in, BLOCK);
    midi_out_each(in, big_collect, NULL);
    CHECK(seen->n == 1 && seen->size[0] == 65516u && g_big_n == 1 && g_big_size == 65516u,
          "event big: the plugin read one 65516-byte event and the host read it back whole (%u, %u, %u)", seen->n, g_big_n, g_big_size);
    seen->misbehave = LV2_EVENT_FIXTURE_OVERSIZE;
    lv2_instance_midi_in_add(in, 0, msg, 3u);
    g_big_n = 0;
    lv2_instance_run(in, BLOCK);
    midi_out_each(in, big_collect, NULL);
    CHECK(seen->n == 1 && g_big_n == 0, "event big: an output event of 65520 bytes inside the buffer is not read (%u)", g_big_n);
    seen->misbehave = LV2_EVENT_FIXTURE_WELL;
    lv2_instance_deactivate(in);
    lv2_instance_free(in);
    lv2_plugin_close(p);
}

/* a table past 16 bits before the first instantiate: uri-map answers 0 under the event map and the id under another,
 * and an ev:EventPort plugin, whose MIDI id is then no event type, is refused before it is instantiated. A child: the
 * table is the process's */
static void event_wide_table(void)
{
    const struct lv2_core_config config = { lv2_core_provided, 1000u, 4096u, 0u, NULL, NULL };
    char why[LV2_CORE_WHY_MAX] = "", uri[64];
    const struct lv2_feature_probe *probe;
    struct lv2_event_fixture *seen;
    struct lv2_plugin *p;
    struct lv2_instance *in;
    uint32_t i;

    CHECK(lv2_core_configure(&config, why) == 0, "wide table: configured");
    for (i = 0; i < 65536u; i++)
    {
        snprintf(uri, sizeof(uri), "urn:openmixer:test:fill#%u", i);
        omx_lv2_urid_map(uri);
    }
    CHECK(omx_lv2_urid_map(LV2_MIDI__MidiEvent) > UINT16_MAX, "wide table: midi:MidiEvent maps past 16 bits (%u)",
          omx_lv2_urid_map(LV2_MIDI__MidiEvent));
    probe = probe_sees(LV2_FEATURE_PROBE_URI, 16, BLOCK, why);
    CHECK(probe && probe->uri_map_event == 0 && probe->uri_map_other == omx_lv2_urid_map(LV2_MIDI__MidiEvent),
          "wide table: uri-map answers 0 under the event map and urid:map's id under another (%u %u)",
          probe ? probe->uri_map_event : 1u, probe ? probe->uri_map_other : 0u);
    p = open_plugin(g_ev, EV_URI "#echo", why);
    in = p && lv2_plugin_load(p, why) == 0 ? lv2_instance_new(p) : NULL;
    seen = ev_seen();
    CHECK(in && seen && lv2_instance_activate(in, 48000.0, 1, BLOCK, why) == -1 && strcmp(why, LV2_CODE_NO_REALISATION) == 0,
          "wide table: #echo is refused hosting.no-realisation (%s)", why);
    CHECK(seen && seen->instantiated == 0, "wide table: before it was instantiated (%u)", seen ? seen->instantiated : 0u);
    lv2_instance_free(in);
    lv2_plugin_close(p);
}

static void t_options(void)
{
    struct omx_lv2_feature_options o;
    const struct lv2_feature_probe *seen;
    char why[LV2_CORE_WHY_MAX] = "", buf[256] = "", want[96];
    int k, in_order = 1;

    // the defaults: what this host handed a plugin before it had options
    CHECK(lv2_core_feature_options()->features == OMX_LV2_FEATURES_ALL && lv2_core_feature_options()->strict,
          "options: the host starts at the defaults");
    seen = probe_sees(LV2_FEATURE_PROBE_URI, 16, BLOCK, why);
    CHECK(seen && seen->seen == (PROBE_SEVEN | PROBE_PATHS) && seen->n_features == OMX_LV2_FEATURE_KINDS + 6u,
          "options: by default the probe sees the eight features, the pool's two other URIs, then mapPath, freePath, uri-map "
          "and event, and nothing else (%s)", why);
    CHECK(seen && seen->n_features == OMX_LV2_FEATURE_KINDS + 6u && !strcmp(seen->order[OMX_LV2_FEATURE_KINDS + 4], LV2_URI_MAP_URI)
              && !strcmp(seen->order[OMX_LV2_FEATURE_KINDS + 5], LV2_EVENT_URI),
          "options: uri-map and event last, in that order");
    CHECK(seen && seen->pool_round_trip == 1 && seen->pool_v1_round_trip == 1 && seen->pool_spelled_round_trip == 1,
          "options: the probe makes a pool, takes and returns a chunk and destroys it, through all three entries (%d, %d, %d)",
          seen ? seen->pool_round_trip : 0, seen ? seen->pool_v1_round_trip : 0, seen ? seen->pool_spelled_round_trip : 0);
    CHECK(seen && seen->map_midi != 0 && seen->uri_map_event == seen->map_midi && seen->uri_map_other == seen->map_midi,
          "options: uri-map's uri_to_id answers urid:map's id for midi:MidiEvent under the event map and under another (%u %u %u)",
          seen ? seen->map_midi : 0u, seen ? seen->uri_map_event : 0u, seen ? seen->uri_map_other : 0u);
    CHECK(seen && seen->event_answers == 2, "options: event's lv2_event_ref and lv2_event_unref answer 0");
    for (k = 0; seen && k < OMX_LV2_FEATURE_KINDS; k++)
        in_order &= strcmp(seen->order[k], lv2_core_provided[k]) == 0;
    CHECK(seen && in_order, "options: by default in the providers' order");
    CHECK(seen && seen->min_block == 16 && seen->max_block == (int32_t)BLOCK && seen->nominal_block == (int32_t)BLOCK,
          "options: by default the activation's lengths, the nominal the maximum");
    CHECK(seen && seen->log_answer == 0, "options: by default the log formats nothing");

    // each kind withheld alone
    for (k = 0; k < OMX_LV2_FEATURE_KINDS; k++)
    {
        omx_lv2_feature_options_init(&o);
        o.features &= ~OMX_LV2_FEATURE_BIT(k);
        CHECK(lv2_core_feature_options_set(&o, why) == 0, "options: %s withheld is taken", omx_lv2_feature_uris[k]);
        seen = probe_sees(LV2_FEATURE_PROBE_URI, 16, BLOCK, why);
        CHECK(seen && seen->seen == ((PROBE_SEVEN & ~g_probe_bit[k]) | PROBE_PATHS), "options: %s withheld, the probe sees the other seven and the paths (0x%x)",
              omx_lv2_feature_uris[k], seen ? seen->seen : 0u);
    }

    // strict: the twin requiring the worker, with the worker withheld
    omx_lv2_feature_options_init(&o);
    o.features &= ~OMX_LV2_FEATURE_BIT(OMX_LV2_F_WORKER);
    lv2_core_feature_options_set(&o, why);
    seen = probe_sees(LV2_FEATURE_PROBE_WORKER_URI, 16, BLOCK, why);
    CHECK(!seen && strcmp(why, LV2_CODE_FEATURES_MISSING) == 0, "options: strict, the twin requiring the worker is refused (%s)", why);
    o.strict = 0;
    lv2_core_feature_options_set(&o, why);
    seen = probe_sees(LV2_FEATURE_PROBE_WORKER_URI, 16, BLOCK, why);
    CHECK(seen && !strcmp(seen->uri, LV2_FEATURE_PROBE_WORKER_URI) && !(seen->seen & LV2_FEATURE_PROBE_WORKER),
          "options: not strict, the twin is loaded and instantiates without the worker (%s)", why);

    // the pool under lv2dynparam's URI: a plugin requiring it (zynadd) is hosted by default and refused with the pool
    // withheld, strict (#265)
    omx_lv2_feature_options_init(&o);
    lv2_core_feature_options_set(&o, why);
    seen = probe_sees(LV2_FEATURE_PROBE_RTMEMPOOL_URI, 16, BLOCK, why);
    CHECK(seen && !strcmp(seen->uri, LV2_FEATURE_PROBE_RTMEMPOOL_URI) && seen->pool_v1_round_trip == 1,
          "options: the twin requiring the pool's deprecated URI is hosted, the pool behind it (%s)", why);
    seen = probe_sees(LV2_FEATURE_PROBE_RTMEMPOOL_SPELLED_URI, 16, BLOCK, why);
    CHECK(seen && !strcmp(seen->uri, LV2_FEATURE_PROBE_RTMEMPOOL_SPELLED_URI) && seen->pool_spelled_round_trip == 1,
          "options: the twin requiring rtmempool#Pool, the specification's spelling, is hosted, the pool behind it (%s)", why);
    o.features &= ~OMX_LV2_FEATURE_BIT(OMX_LV2_F_RTMEMPOOL);
    lv2_core_feature_options_set(&o, why);
    seen = probe_sees(LV2_FEATURE_PROBE_RTMEMPOOL_URI, 16, BLOCK, why);
    CHECK(!seen && strcmp(why, LV2_CODE_FEATURES_MISSING) == 0,
          "options: strict with the pool withheld, the twin is refused hosting.features-missing (%s)", why);
    seen = probe_sees(LV2_FEATURE_PROBE_RTMEMPOOL_SPELLED_URI, 16, BLOCK, why);
    CHECK(!seen && strcmp(why, LV2_CODE_FEATURES_MISSING) == 0,
          "options: and so is the twin requiring the '#' spelling (%s)", why);

    // the block: fixed declared admits the fixture's fixed twin, and the probe sees every declaration
    omx_lv2_feature_options_init(&o);
    lv2_core_feature_options_set(&o, why);
    CHECK(!open_plugin(g_fixture, FIXTURE_URI "#fixed", why), "options: by default the fixed twin is refused (%s)", why);
    o.block.declares = OMX_LV2_BLOCK_ALL;
    o.block.min = 1;
    o.block.nominal = 32;
    lv2_core_feature_options_set(&o, why);
    {
        struct lv2_plugin *fixed = open_plugin(g_fixture, FIXTURE_URI "#fixed", why);

        CHECK(fixed != NULL, "options: fixed declared, the fixed twin is admitted (%s)", why);
        lv2_plugin_close(fixed);
    }
    seen = probe_sees(LV2_FEATURE_PROBE_URI, 16, BLOCK, why);
    CHECK(seen && (seen->seen & (LV2_FEATURE_PROBE_FIXED | LV2_FEATURE_PROBE_POW2 | LV2_FEATURE_PROBE_BOUNDED))
                  == (LV2_FEATURE_PROBE_FIXED | LV2_FEATURE_PROBE_POW2 | LV2_FEATURE_PROBE_BOUNDED),
          "options: the probe sees bounded, fixed and power of two");
    // fixed declared, a fixed length is one number: the minimum and nominal named are overruled by the maximum
    CHECK(seen && seen->min_block == (int32_t)BLOCK && seen->max_block == (int32_t)BLOCK && seen->nominal_block == (int32_t)BLOCK,
          "options: fixed declared, the lengths are the maximum, over the minimum and nominal named (%d %d %d)",
          seen ? seen->min_block : -1, seen ? seen->max_block : -1, seen ? seen->nominal_block : -1);
    o.block.declares = OMX_LV2_BLOCK_BOUNDED | OMX_LV2_BLOCK_POW2;
    lv2_core_feature_options_set(&o, why);
    seen = probe_sees(LV2_FEATURE_PROBE_URI, 16, BLOCK, why);
    CHECK(seen && seen->min_block == 1 && seen->max_block == (int32_t)BLOCK && seen->nominal_block == 32,
          "options: not fixed, the lengths named stand over the activation's (%d %d %d)", seen ? seen->min_block : -1,
          seen ? seen->max_block : -1, seen ? seen->nominal_block : -1);

    // the log, captured
    snprintf(want, sizeof(want), LV2_FEATURE_PROBE_LINE, 48000);
    omx_lv2_feature_options_init(&o);
    o.log.mode = OMX_LV2_LOG_CAPTURE;
    o.log.capture = buf;
    o.log.capture_size = sizeof(buf);
    lv2_core_feature_options_set(&o, why);
    seen = probe_sees(LV2_FEATURE_PROBE_URI, 16, BLOCK, why);
    CHECK(seen && !strcmp(buf, want) && seen->log_answer == (int)strlen(want), "options: captured, the plugin's line is in the buffer");

    // options that do not check change nothing
    o.log.capture = NULL;
    CHECK(lv2_core_feature_options_set(&o, why) == -1 && strcmp(why, "lv2.configure.options") == 0,
          "options: a capture with no buffer is refused (%s)", why);
    CHECK(lv2_core_feature_options()->log.capture == buf, "options: and the options are unchanged");
    CHECK(lv2_core_feature_options_set(NULL, why) == 0 && lv2_core_feature_options()->log.mode == OMX_LV2_LOG_SILENT,
          "options: NULL restores the defaults");
}

/* bufsz:powerOf2BlockLength under a fixed block, as omx-clap-host declares it (every block the activation's length, a
 * change of the length an activation again): the guarantee holds where that length is a power of two, so it is handed
 * there and nowhere else, and a plugin that requires it (the MOD pitch shifters) is admitted and refused at an activation
 * of another length. An instance told a new length through options:interface keeps the features it was instantiated
 * with: one whose guarantee changes is instantiated again, never told */
#define POW2_FIXED      (LV2_FEATURE_PROBE_FIXED | LV2_FEATURE_PROBE_POW2)
static void t_pow2_under_fixed(void)
{
    struct omx_lv2_feature_options o;
    const struct lv2_feature_probe *seen;
    struct lv2_feature_probe *live;
    struct lv2_plugin *p;
    struct lv2_instance *in;
    char why[LV2_CORE_WHY_MAX] = "";

    omx_lv2_feature_options_init(&o);
    o.block.declares |= OMX_LV2_BLOCK_FIXED;
    CHECK(lv2_core_feature_options_set(&o, why) == 0, "pow2: the fixed block declared (%s)", why);
    p = open_plugin(g_fp, LV2_FEATURE_PROBE_POW2_URI, why);
    CHECK(p != NULL, "pow2: under a fixed block, the twin requiring a fixed power-of-two block is admitted (%s)", why);
    lv2_plugin_close(p);
    seen = probe_sees(LV2_FEATURE_PROBE_URI, 256, 256, why);
    CHECK(seen && (seen->seen & POW2_FIXED) == POW2_FIXED, "pow2: a fixed block of 256 is handed fixed and power of two (0x%x)",
          seen ? seen->seen : 0u);
    seen = probe_sees(LV2_FEATURE_PROBE_URI, 192, 192, why);
    CHECK(seen && (seen->seen & POW2_FIXED) == LV2_FEATURE_PROBE_FIXED, "pow2: a fixed block of 192 is handed fixed alone (0x%x)",
          seen ? seen->seen : 0u);
    seen = probe_sees(LV2_FEATURE_PROBE_POW2_URI, 16, 128, why);
    CHECK(seen && (seen->seen & POW2_FIXED) == POW2_FIXED && seen->max_block == 128,
          "pow2: the twin runs at a fixed block of 128 (%s)", why);
    seen = probe_sees(LV2_FEATURE_PROBE_POW2_URI, 192, 192, why);
    CHECK(!seen && strcmp(why, LV2_CODE_FEATURES_MISSING) == 0, "pow2: the twin is refused at a fixed block of 192 (%s)", why);

    // the length changes under a running instance: a power of two to another is told, to anything else instantiated again
    p = open_plugin(g_fp, LV2_FEATURE_PROBE_TOLD_URI, why);
    CHECK(p && lv2_plugin_load(p, why) == 0, "pow2: the told twin loads (%s)", why);
    live = loaded_symbol(g_fp_so, "lv2_feature_probe");
    in = p ? lv2_instance_new(p) : NULL;
    if (live)
        memset(live, 0, sizeof(*live));
    CHECK(in && live && lv2_instance_activate(in, 48000.0, 256, 256, why) == 0 && live->instantiate_calls == 1
              && (live->seen & POW2_FIXED) == POW2_FIXED,
          "pow2: the told twin at 256 is handed power of two (0x%x)", live ? live->seen : 0u);
    CHECK(in && live && lv2_instance_activate(in, 48000.0, 128, 128, why) == 0 && live->instantiate_calls == 1
              && live->options_set_calls == 1 && live->max_block == 128 && (live->seen & POW2_FIXED) == POW2_FIXED,
          "pow2: 256 to 128 is told, the guarantee still true (instantiated %u, told %u, max %d)", live ? live->instantiate_calls : 0u,
          live ? live->options_set_calls : 0u, live ? live->max_block : -1);
    CHECK(in && live && lv2_instance_activate(in, 48000.0, 96, 96, why) == 0 && live->instantiate_calls == 2
              && (live->seen & POW2_FIXED) == LV2_FEATURE_PROBE_FIXED && live->max_block == 96,
          "pow2: 128 to 96 instantiates it again without power of two, never tells it (instantiated %u, 0x%x)",
          live ? live->instantiate_calls : 0u, live ? live->seen : 0u);
    CHECK(in && live && lv2_instance_activate(in, 48000.0, 64, 64, why) == 0 && live->instantiate_calls == 3
              && (live->seen & POW2_FIXED) == POW2_FIXED && live->max_block == 64,
          "pow2: 96 to 64 instantiates it again with power of two (instantiated %u, 0x%x)", live ? live->instantiate_calls : 0u,
          live ? live->seen : 0u);
    lv2_instance_free(in);
    lv2_plugin_close(p);

    // and the twin that requires it, running, asked a length that is no power of two: refused, never run at it
    p = open_plugin(g_fp, LV2_FEATURE_PROBE_POW2_URI, why);
    CHECK(p && lv2_plugin_load(p, why) == 0, "pow2: the twin loads (%s)", why);
    live = loaded_symbol(g_fp_so, "lv2_feature_probe");
    in = p ? lv2_instance_new(p) : NULL;
    CHECK(in && lv2_instance_activate(in, 48000.0, 256, 256, why) == 0, "pow2: the twin activates at 256 (%s)", why);
    CHECK(in && lv2_instance_activate(in, 48000.0, 192, 192, why) == -1 && strcmp(why, LV2_CODE_FEATURES_MISSING) == 0,
          "pow2: the running twin asked 192 is refused (%s)", why);
    CHECK(in && live && lv2_instance_activate(in, 48000.0, 128, 128, why) == 0 && (live->seen & POW2_FIXED) == POW2_FIXED,
          "pow2: and taken again at 128 (%s)", why);
    lv2_instance_free(in);
    lv2_plugin_close(p);

    // with no fixed block nothing holds the length: the twin is refused at open and the probe is never handed it
    omx_lv2_feature_options_init(&o);
    CHECK(lv2_core_feature_options_set(&o, why) == 0, "pow2: the defaults again (%s)", why);
    CHECK(!open_plugin(g_fp, LV2_FEATURE_PROBE_POW2_URI, why) && strcmp(why, LV2_CODE_FEATURES_MISSING) == 0,
          "pow2: with no fixed block the twin is refused at open (%s)", why);
    seen = probe_sees(LV2_FEATURE_PROBE_URI, 256, 256, why);
    CHECK(seen && !(seen->seen & LV2_FEATURE_PROBE_POW2), "pow2: and a block of 256 is not handed power of two (0x%x)",
          seen ? seen->seen : 0u);
    lv2_core_feature_options_set(NULL, why);
}

/* the configured list bounds the options: a list without log:log hands no log, whatever the options offer */
static void options_within_list(void)
{
    const struct lv2_core_config config = { list_without(LV2_LOG__log), 1000u, 4096u, 0u, NULL, NULL };
    char why[LV2_CORE_WHY_MAX] = "";
    const struct lv2_feature_probe *seen;

    CHECK(lv2_core_configure(&config, why) == 0, "within the list: configured without log:log");
    CHECK(omx_lv2_feature_offered(lv2_core_feature_options(), LV2_LOG__log), "within the list: the options offer the log");
    seen = probe_sees(LV2_FEATURE_PROBE_URI, 16, BLOCK, why);
    CHECK(seen && seen->seen == ((PROBE_SEVEN & ~LV2_FEATURE_PROBE_LOG) | PROBE_PATHS), "within the list: the probe sees no log (0x%x)",
          seen ? seen->seen : 0u);
}

static void unknown_feature(void)
{
    struct lv2_core_config config = { list_plus("urn:openmixer:test:no-such-feature"), 1000u, 4096u, 0u, NULL, NULL };
    char why[LV2_CORE_WHY_MAX] = "";

    CHECK(lv2_core_configure(&config, why) == -1, "configure refuses a listed URI no provider serves (%s)", why);
    config.features = list_plus(LV2_BUF_SIZE__fixedBlockLength);
    CHECK(lv2_core_configure(&config, why) == -1, "configure refuses fixedBlockLength (the quantum is not pinned)");
    config.features = lv2_core_provided;
    config.worker_ring_bytes = 48u;
    CHECK(lv2_core_configure(&config, why) == -1, "configure refuses a ring that is not a power of two");
    config.worker_ring_bytes = 4096u;
    CHECK(lv2_core_configure(&config, why) == 0, "configure takes the provided list");
    CHECK(lv2_core_configure(&config, why) == 0, "a second configure that says the same is taken");
    config.worker_ring_bytes = 8192u;
    CHECK(lv2_core_configure(&config, why) == -1, "a second configure that says otherwise is refused (%s)", why);
}

int main(int argc, char **argv)
{
    static const struct lv2_core_config config = { lv2_core_provided, 1000u, 4096u, 0u, NULL, NULL };
    char dir[PATH_MAX + 32], why[LV2_CORE_WHY_MAX];
    size_t r;

    if (argc < 3 || abs_dir(argv[1], g_build) != 0)
    {
        printf("FAIL usage: lv2_host_test <build/lv2> <liblilv-0.so.0>\n");
        return 1;
    }
    g_lilv = argv[2];
    g_main = pthread_self();
    snprintf(dir, sizeof(dir), "%somx-host-fixture.lv2", g_build);
    if (abs_dir(dir, g_fixture) != 0)
        return 1;
    snprintf(dir, sizeof(dir), "%somx-worker-gain.lv2", g_build);
    if (abs_dir(dir, g_wg) != 0)
        return 1;
    snprintf(dir, sizeof(dir), "%somx-sidechain-fixture.lv2", g_build);
    if (abs_dir(dir, g_sc) != 0)
        return 1;
    snprintf(g_wg_so, sizeof(g_wg_so), "%somx-worker-gain.so", g_wg);
    snprintf(dir, sizeof(dir), "%somx-feature-probe.lv2", g_build);
    if (abs_dir(dir, g_fp) != 0)
        return 1;
    snprintf(g_fp_so, sizeof(g_fp_so), "%somx-feature-probe.so", g_fp);
    snprintf(dir, sizeof(dir), "%somx-midi-echo.lv2", g_build);
    if (abs_dir(dir, g_midi) != 0)
        return 1;
    snprintf(dir, sizeof(dir), "%somx-atom-fixture.lv2", g_build);
    if (abs_dir(dir, g_atom) != 0)
        return 1;
    snprintf(dir, sizeof(dir), "%somx-event-fixture.lv2", g_build);
    if (abs_dir(dir, g_ev) != 0)
        return 1;
    snprintf(g_ev_so, sizeof(g_ev_so), "%somx-event-fixture.so", g_ev);
    snprintf(dir, sizeof(dir), "%somx-ll-midi-fixture.lv2", g_build);
    if (abs_dir(dir, g_ll) != 0)
        return 1;
    snprintf(g_ll_so, sizeof(g_ll_so), "%somx-ll-midi-fixture.so", g_ll);
    snprintf(g_atom_so, sizeof(g_atom_so), "%somx-atom-fixture.so", g_atom);
    snprintf(dir, sizeof(dir), "%somx-cv-fixture.lv2", g_build);
    if (abs_dir(dir, g_cv) != 0)
        return 1;
    snprintf(dir, sizeof(dir), "%somx-layout-fixture.lv2", g_build);
    if (abs_dir(dir, g_layout) != 0)
        return 1;
    setenv("LV2_PATH", g_build, 1);     // what load_all would find: every bundle is there

    in_child("lazy", lazy);
    in_child("without worker:schedule", without_worker);
    in_child("with no list", without_any);
    in_child("without loadDefaultState", without_default_state);
    in_child("the configure", unknown_feature);
    in_child("options within the list", options_within_list);
    in_child("without uri-map", without_uri_map);
    in_child("event big buffer", event_big);
    in_child("event wide table", event_wide_table);
    in_child("event zero id", event_zero_id);
    t_missing_feature();
    CHECK(!lilv_mapped(), "no lilv in this process before its first bundle");
    CHECK(lv2_core_configure(&config, why) == 0, "configure every provider (%s)", why);
    t_one_bundle();
    t_fixture();
    t_refusals();
    t_sources();
    t_control_only();
    t_midi_ports();
    t_atom_ports();
    t_atom_ui();
    t_midi_run();
    t_event_ports();
    t_event_run();
    t_event_mixed();
    t_ll_midi_ports();
    t_ll_midi_run();
    t_sidechains();
    t_sidechain_names_oom();
    t_layouts();
    t_port_shapes();
    t_cv();
    t_cv_many();
    for (r = 0; r < N_RATES; r++)
    {
        t_cv_run(RATES[r]);
        t_worker(RATES[r]);
        t_worker_drain(0);
        t_worker_drain(1);
    }
    t_options();
    t_pow2_under_fixed();
    t_keep();
    printf("%s\n", g_failures == 0 ? "lv2 host test ok" : "lv2 host test FAILED");
    return g_failures == 0 ? 0 : 1;
}
