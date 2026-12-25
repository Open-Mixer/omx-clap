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
 * lv2/core's patch ports against omx-patch-fixture.lv2: the numeric patch:writable properties as patch parameters,
 * the patch:Set forged before a block's run, and the patch:Set and patch:Put read back from the output after it.
 *
 *   lv2_patch_test <build/lv2 directory>
 */
#include <math.h>
#include <stdint.h>
#include <string.h>

#include "lv2_core.h"
#include "lv2_test_util.h"

#define BLOCK 64u
#define FX_URI "urn:openmixer:test:patch-fixture"
#define FX_PREFIX FX_URI "#"
#define HELD_URI "urn:openmixer:test:held-fixture"

static char g_dir[PATH_MAX], g_build[PATH_MAX];

/* the parameter of a symbol, or its index, in the plugin's order */
static const struct lv2_patch *patch_of(const struct lv2_plugin *p, const char *symbol)
{
    uint32_t j;

    for (j = 0; j < p->n_patches; j++)
        if (strcmp(p->patches[j].symbol, symbol) == 0)
            return &p->patches[j];
    return NULL;
}

static int index_of(const struct lv2_plugin *p, const char *symbol)
{
    uint32_t j;

    for (j = 0; j < p->n_patches; j++)
        if (strcmp(p->patches[j].symbol, symbol) == 0)
            return (int)j;
    return -1;
}

/* the plugin read and its binary loaded, as the CLAP shim's init does before an instance is made */
static struct lv2_plugin *open_fx(const char *dir, const char *uri, char why[LV2_CORE_WHY_MAX])
{
    struct lv2_bundle *b = lv2_bundle_ref(dir, why);
    struct lv2_plugin *p = b ? lv2_plugin_open(b, uri, why) : NULL;

    lv2_bundle_unref(b);
    if (p && lv2_plugin_load(p, why) != 0)
    {
        lv2_plugin_close(p);
        return NULL;
    }
    return p;
}

/* one block: the input copied in, the caller's writes already made, the output copied out */
static void run_block(struct lv2_instance *in, const float *x, float *y)
{
    memcpy(lv2_instance_audio_in(in, 0), x, BLOCK * sizeof(float));
    lv2_instance_run(in, BLOCK);
    memcpy(y, lv2_instance_audio_out(in, 0), BLOCK * sizeof(float));
}

/* whether the last run echoed `symbol`, and its value when it did */
static int echoed(const struct lv2_plugin *p, struct lv2_instance *in, const char *symbol, float *value)
{
    const int j = index_of(p, symbol);

    return j >= 0 && lv2_instance_patch_changed(in, (uint32_t)j, value);
}

static float ramp_in[BLOCK], ramp_out[BLOCK], scratch[BLOCK];

/* ---- structure ---- */

static void t_structure(void)
{
    char why[LV2_CORE_WHY_MAX] = "";
    struct lv2_plugin *p = open_fx(g_dir, FX_PREFIX "midi", why);
    uint32_t j, k;
    const struct lv2_patch *g;

    CHECK(p && p->patch_in_shared && p->patch_in == 2 && p->midi_in_port == 2 && !p->midi_time,
          "patch: a port that takes MIDI and patch is one port for both, the MIDI input and the patch input (%s)", why);
    if (p)
        lv2_plugin_close(p);
    p = open_fx(g_dir, FX_URI, why);
    CHECK(p != NULL, "patch: the fixture opens and loads (%s)", why);
    if (!p)
        return;
    CHECK(p->patch_in == 2 && p->patch_out == 3, "patch: the patch input is port 2 and the patch output port 3 (%d, %d)", p->patch_in, p->patch_out);
    CHECK(p->n_patches == 4, "patch: four numeric patch:writable properties; the string one is no parameter (%u)", p->n_patches);
    for (j = 0; j < p->n_patches; j++)
        for (k = 0; k < j; k++)
            CHECK(p->patches[j].id != p->patches[k].id, "patch: the ids are distinct (%u, %u)", p->patches[j].id, p->patches[k].id);
    for (j = 0; j < p->n_patches; j++)
        CHECK(p->patches[j].id >= p->n_ports, "patch: %s id %u is above the %u port indices", p->patches[j].symbol, p->patches[j].id, p->n_ports);
    CHECK(patch_of(p, "name") == NULL, "patch: the string property has no parameter");
    g = patch_of(p, "gain");
    CHECK(g && g->type == LV2_PATCH_FLOAT && g->min == 0.0f && g->max == 2.0f && g->def == 1.0f && g->props == 0 && strcmp(g->name, "Gain") == 0,
          "patch: gain is a float over 0..2, default 1, named by its label");
    g = patch_of(p, "mode");
    CHECK(g && g->type == LV2_PATCH_INT && g->min == 0.0f && g->max == 3.0f && g->def == 0.0f && g->props == LV2_PROP_INTEGER,
          "patch: mode is an integer over 0..3, default 0, stepped");
    g = patch_of(p, "flag");
    CHECK(g && g->type == LV2_PATCH_BOOL && g->min == 0.0f && g->max == 1.0f && g->props == LV2_PROP_TOGGLED,
          "patch: flag is a boolean, toggled over 0..1");
    g = patch_of(p, "level");
    CHECK(g && g->type == LV2_PATCH_FLOAT && g->min == -1e9f && g->max == 1e9f && g->def == g->min && strcmp(g->name, "level") == 0,
          "patch: level has no lv2:symbol, so its symbol is its URI's fragment; no bounds give -1e9..1e9, default the minimum");
    lv2_plugin_close(p);
}

/* ---- the block: nothing is sent until the host writes, the echo is read back, the audio follows the gain ---- */

static void t_block(void)
{
    char why[LV2_CORE_WHY_MAX] = "";
    struct lv2_plugin *p = open_fx(g_dir, FX_URI, why);
    struct lv2_instance *in = p ? lv2_instance_new(p) : NULL;
    float v = 0.0f;
    uint32_t i;
    int gain_j = p ? index_of(p, "gain") : -1;

    CHECK(in != NULL && lv2_instance_activate(in, 48000.0, 1, BLOCK, why) == 0, "patch: an instance activates (%s)", why);
    if (!in)
        return;
    for (i = 0; i < BLOCK; i++)
        ramp_in[i] = 0.25f * sinf(0.3f * (float)i);
    run_block(in, ramp_in, ramp_out);
    CHECK(bits_equal(ramp_out, ramp_in, BLOCK), "patch: the plugin's own gain 1 passes the audio on the first block");
    CHECK(!echoed(p, in, "gain", &v) && !echoed(p, in, "mode", &v) && !echoed(p, in, "flag", &v) && !echoed(p, in, "level", &v),
          "patch: the first block carries no patch:Set: a value nobody set stays the plugin's");
    CHECK(lv2_instance_patch_get(in, (uint32_t)gain_j) == 1.0f, "patch: what the host reads before any report is the TTL's default (%g)",
          lv2_instance_patch_get(in, (uint32_t)gain_j));

    lv2_instance_patch_write(in, (uint32_t)gain_j, 0.5f);
    CHECK(lv2_instance_patch_get(in, (uint32_t)gain_j) == 0.5f, "patch: a write is the value the host reads back at once");
    run_block(in, ramp_in, ramp_out);
    for (i = 0; i < BLOCK; i++)
        scratch[i] = ramp_in[i] * 0.5f;
    CHECK(bits_equal(ramp_out, scratch, BLOCK), "patch: gain 0.5 written before the block scales the audio exactly");
    CHECK(echoed(p, in, "gain", &v) && v == 0.5f, "patch: the echo of gain 0.5 reads back from the output (%g)", v);

    lv2_instance_patch_write(in, (uint32_t)index_of(p, "mode"), 2.0f);
    lv2_instance_patch_write(in, (uint32_t)index_of(p, "flag"), 1.0f);
    lv2_instance_patch_write(in, (uint32_t)index_of(p, "level"), -3.25f);
    run_block(in, ramp_in, ramp_out);
    CHECK(echoed(p, in, "mode", &v) && v == 2.0f, "patch: an integer written is received as an integer, and echoed as patch:Put (%g)", v);
    CHECK(echoed(p, in, "flag", &v) && v == 1.0f, "patch: a boolean written is received as a boolean (%g)", v);
    CHECK(echoed(p, in, "level", &v) && v == -3.25f, "patch: a float written is received exactly (%g)", v);
    CHECK(bits_equal(ramp_out, scratch, BLOCK), "patch: the mode and the flag do not change the audio");
    CHECK(lv2_instance_patch_get(in, (uint32_t)index_of(p, "mode")) == 2.0f, "patch: the value read after the echo is the one written");

    run_block(in, ramp_in, ramp_out);
    CHECK(!echoed(p, in, "gain", &v) && !echoed(p, in, "mode", &v) && !echoed(p, in, "level", &v),
          "patch: a block without writes carries no patch:Set, so nothing is echoed");

    /* a new handle (a rate change) receives the last values again */
    CHECK(lv2_instance_activate(in, 96000.0, 1, BLOCK, why) == 0, "patch: the instance re-activates at a new rate (%s)", why);
    run_block(in, ramp_in, ramp_out);
    CHECK(echoed(p, in, "gain", &v) && v == 0.5f, "patch: a new handle is sent the last gain again (%g)", v);
    CHECK(echoed(p, in, "level", &v) && v == -3.25f, "patch: and the last level");
    CHECK(bits_equal(ramp_out, scratch, BLOCK), "patch: the new handle runs at the gain it was sent");

    CHECK(lv2_instance_patch_changed(in, 99u, &v) == 0 && lv2_instance_patch_get(in, 99u) == 0.0f,
          "patch: an index past the parameters is no parameter");
    {
        struct lv2_counters c;

        lv2_instance_counters(in, &c);
        CHECK(c.patch_dropped == 0, "patch: a block that fits drops nothing (%u)", c.patch_dropped);
    }
    lv2_instance_free(in);
    lv2_plugin_close(p);
}

/* ---- an instrument whose TTL's lv2:default is not its state: heard at its own level until the host writes ---- */

/* the peak of `blocks` blocks, in dBFS; -inf for digital silence */
static double peak_dbfs(struct lv2_instance *in, uint32_t blocks)
{
    float peak = 0.0f;
    uint32_t b, i;

    memset(ramp_in, 0, sizeof(ramp_in));
    for (b = 0; b < blocks; b++)
    {
        run_block(in, ramp_in, ramp_out);
        for (i = 0; i < BLOCK; i++)
            if (fabsf(ramp_out[i]) > peak)
                peak = fabsf(ramp_out[i]);
    }
    return peak > 0.0f ? 20.0 * log10(peak) : -INFINITY;
}

static void t_ttl_default_is_not_state(void)
{
    static const uint8_t note_on[3] = { 0x90, 60, 100 };
    char why[LV2_CORE_WHY_MAX] = "";
    struct lv2_plugin *p = open_fx(g_dir, FX_URI "#synth", why);
    struct lv2_instance *in = p ? lv2_instance_new(p) : NULL;
    const int volume = p ? index_of(p, "volume") : -1;
    double db;

    CHECK(in != NULL && volume >= 0 && p->patches[volume].def == 0.0f, "ttl default: the instrument opens, its volume's lv2:default is 0 (%s)", why);
    if (!in || volume < 0)
        return;
    CHECK(lv2_instance_activate(in, 48000.0, 1, BLOCK, why) == 0, "ttl default: an instance activates (%s)", why);
    db = peak_dbfs(in, 4);
    CHECK(isinf(db) && db < 0.0, "ttl default: no note, digital silence (%g dBFS)", db);
    CHECK(lv2_instance_midi_in_add(in, 0, note_on, 3) == 0, "ttl default: the note goes in");
    db = peak_dbfs(in, 64);
    CHECK(fabs(db - -6.0206) < 0.05, "ttl default: a held note sounds at the plugin's own volume 0.5, -6.02 dBFS (%g dBFS)", db);

    lv2_instance_patch_write(in, (uint32_t)volume, 0.25f);
    db = peak_dbfs(in, 64);
    CHECK(fabs(db - -12.0412) < 0.05, "ttl default: a volume the host writes moves it, -12.04 dBFS (%g dBFS)", db);

    /* a new handle: what the host wrote goes again, what it never wrote is left to the plugin */
    CHECK(lv2_instance_activate(in, 96000.0, 1, BLOCK, why) == 0, "ttl default: the instance re-activates at a new rate (%s)", why);
    CHECK(lv2_instance_midi_in_add(in, 0, note_on, 3) == 0, "ttl default: the note goes in again");
    db = peak_dbfs(in, 64);
    CHECK(fabs(db - -12.0412) < 0.05, "ttl default: the new handle has the written volume and its own drive, -12.04 dBFS (%g dBFS)", db);

    /* a saved state into a fresh instance: no lv2:default overwrites what it restored */
    {
        char *text = lv2_instance_state_save(in);
        struct lv2_instance *other = lv2_instance_new(p);

        CHECK(text != NULL && other != NULL && lv2_instance_state_load(other, text, why) == 0, "ttl default: the state saved at volume 0.25 loads (%s)", why);
        CHECK(lv2_instance_activate(other, 48000.0, 1, BLOCK, why) == 0, "ttl default: the fresh instance activates (%s)", why);
        CHECK(lv2_instance_midi_in_add(other, 0, note_on, 3) == 0, "ttl default: the note goes into it");
        db = peak_dbfs(other, 64);
        CHECK(fabs(db - -12.0412) < 0.05, "ttl default: the fresh instance sounds at the volume the state holds, -12.04 dBFS (%g dBFS)", db);

        /* a value written before a load does not outlive it */
        lv2_instance_patch_write(other, (uint32_t)volume, 0.125f);
        db = peak_dbfs(other, 64);
        CHECK(fabs(db - -18.0618) < 0.05, "ttl default: a written volume moves it, -18.06 dBFS (%g dBFS)", db);
        CHECK(lv2_instance_state_load(other, text, why) == 0, "ttl default: the state loads over the written volume (%s)", why);
        CHECK(lv2_instance_activate(other, 96000.0, 1, BLOCK, why) == 0, "ttl default: a new handle takes the state (%s)", why);
        CHECK(lv2_instance_midi_in_add(other, 0, note_on, 3) == 0, "ttl default: the note goes into the new handle");
        db = peak_dbfs(other, 64);
        CHECK(fabs(db - -12.0412) < 0.05, "ttl default: the state wins over the value written before it, -12.04 dBFS (%g dBFS)", db);
        lv2_instance_free(other);
        free(text);
    }
    lv2_instance_free(in);
    lv2_plugin_close(p);
}

/* ---- a value the plugin emits on its own: the host's 3 is scaled as written, the plugin echoes 2 and keeps 2 ---- */

static void t_emitted(void)
{
    char why[LV2_CORE_WHY_MAX] = "";
    struct lv2_plugin *p = open_fx(g_dir, FX_URI, why);
    struct lv2_instance *in = p ? lv2_instance_new(p) : NULL;
    int gain_j = p ? index_of(p, "gain") : -1;
    float v = 0.0f;
    uint32_t i;

    CHECK(in != NULL && lv2_instance_activate(in, 48000.0, 1, BLOCK, why) == 0, "emitted: an instance activates (%s)", why);
    if (!in)
        return;
    run_block(in, ramp_in, ramp_out);
    lv2_instance_patch_write(in, (uint32_t)gain_j, 3.0f);
    run_block(in, ramp_in, ramp_out);
    for (i = 0; i < BLOCK; i++)
        scratch[i] = ramp_in[i] * 3.0f;
    CHECK(bits_equal(ramp_out, scratch, BLOCK), "emitted: the block carries the host's gain 3, so the audio is scaled by 3");
    CHECK(echoed(p, in, "gain", &v) && v == 2.0f, "emitted: the plugin emits 2 on its own, not the 3 it received (%g)", v);
    CHECK(lv2_instance_patch_get(in, (uint32_t)gain_j) == 2.0f, "emitted: the value read back is the emitted 2 (%g)", lv2_instance_patch_get(in, (uint32_t)gain_j));

    /* a new handle is sent the value the plugin kept: 2, not the host's 3 */
    CHECK(lv2_instance_activate(in, 96000.0, 1, BLOCK, why) == 0, "emitted: the instance re-activates at a new rate (%s)", why);
    run_block(in, ramp_in, ramp_out);
    for (i = 0; i < BLOCK; i++)
        scratch[i] = ramp_in[i] * 2.0f;
    CHECK(bits_equal(ramp_out, scratch, BLOCK), "emitted: a new handle runs at the emitted gain 2, not the host's 3");
    CHECK(echoed(p, in, "gain", &v) && v == 2.0f, "emitted: and echoes it again (%g)", v);
    lv2_instance_free(in);
    lv2_plugin_close(p);
}

/* ---- the room of the property messages: the workers of omx-clap-host configure no atom buffer size, so what a port
 * holds is what the plugin's own properties need ---- */

/* one instance of the URN twin, two numeric properties and no text: the values the host wrote, all in one block */
static void t_room(void)
{
    char why[LV2_CORE_WHY_MAX] = "";
    struct lv2_plugin *p = open_fx(g_dir, FX_PREFIX "urn", why);
    struct lv2_instance *in = p ? lv2_instance_new(p) : NULL;
    const double rates[2] = { 48000.0, 96000.0 };
    struct lv2_counters c;
    uint32_t i, k;
    float v = 0.0f;

    CHECK(in != NULL && p->n_patches == 2u && p->n_texts == 0, "patch room: a plugin with two numeric properties and no text opens (%s)", why);
    if (!in)
        return;
    lv2_instance_patch_write(in, 0, 0.25f);     // the cutoff, a factor on the audio: its URI sorts first
    lv2_instance_patch_write(in, 1, 7.0f);
    // the first block of each handle: the second one, of another rate, is told every value the first one had
    for (k = 0; k < 2; k++)
    {
        CHECK(lv2_instance_activate(in, rates[k], 1, BLOCK, why) == 0, "patch room: activated at %.0f (%s)", rates[k], why);
        run_block(in, ramp_in, ramp_out);
        for (i = 0; i < BLOCK; i++)
            scratch[i] = ramp_in[i] * 0.25f;
        CHECK(bits_equal(ramp_out, scratch, BLOCK), "patch room %.0f: the first value reached the plugin", rates[k]);
        CHECK(lv2_instance_patch_changed(in, 1, &v) && v == 7.0f, "patch room %.0f: and the second one in the same block (%g)", rates[k], v);
    }
    lv2_instance_counters(in, &c);
    CHECK(c.patch_dropped == 0, "patch room: nothing is dropped (%u)", c.patch_dropped);
    lv2_instance_free(in);
    lv2_plugin_close(p);
}

/* the held fixture answers a patch:Get with one patch:Put that holds its values, as eg-params does: the value read after a
 * load is the loaded one */
static void t_answer(void)
{
    static const uint8_t control[3] = { 0xb0, 7, 100 };
    char dir[PATH_MAX + 32], why[LV2_CORE_WHY_MAX] = "", *text;
    struct lv2_plugin *p;
    struct lv2_instance *in;

    snprintf(dir, sizeof(dir), "%somx-held-fixture.lv2/", g_build);
    p = open_fx(dir, HELD_URI, why);
    in = p ? lv2_instance_new(p) : NULL;
    CHECK(in != NULL && p->n_patches == 1u && p->n_texts == 0 && lv2_instance_activate(in, 48000.0, 1, BLOCK, why) == 0,
          "patch answer: a plugin with one numeric property activates (%s)", why);
    if (!in)
        return;
    lv2_instance_patch_write(in, 0, 0.125f);
    lv2_instance_run(in, BLOCK);
    text = lv2_instance_state_save(in);
    lv2_instance_patch_write(in, 0, 0.875f);
    lv2_instance_run(in, BLOCK);
    CHECK(text && lv2_instance_patch_get(in, 0) == 0.875f && lv2_instance_state_take(in, text, why) == 0,
          "patch answer: a state with 0.125 is loaded over 0.875 (%s)", why);
    lv2_instance_run(in, BLOCK);
    CHECK(lv2_instance_patch_get(in, 0) == 0.125f, "patch answer: the value read back is the loaded one (%g)", lv2_instance_patch_get(in, 0));
    // a value no block has taken yet is older than the load: it is not put over what the load brings
    lv2_instance_patch_write(in, 0, 0.875f);
    CHECK(lv2_instance_state_take(in, text, why) == 0, "patch waiting: a state is loaded while a value waits for its block (%s)", why);
    lv2_instance_run(in, BLOCK);
    CHECK(lv2_instance_patch_get(in, 0) == 0.125f, "patch waiting: the plugin keeps the loaded value (%g)", lv2_instance_patch_get(in, 0));
    free(text);
    // its one input takes the notes too: a block with no room left beside them leaves the value to the next one
    lv2_instance_patch_write(in, 0, 0.25f);
    while (lv2_instance_midi_in_add(in, 0, control, sizeof(control)) == 0)
        ;
    lv2_instance_run(in, BLOCK);
    text = lv2_instance_state_save(in);
    CHECK(text && strstr(text, "0.125"), "patch room: a block full of MIDI takes no value beside it");
    free(text);
    lv2_instance_run(in, BLOCK);
    text = lv2_instance_state_save(in);
    CHECK(text && strstr(text, "0.25"), "patch room: the block after it brings the value");
    free(text);
    lv2_instance_free(in);
    lv2_plugin_close(p);
}

/* both with the size omx-clap-host configures: none */
static void t_sizes(void)
{
    static const struct lv2_core_config none = { lv2_core_provided, 1000u, 4096u, 0u, NULL, NULL };
    char why[LV2_CORE_WHY_MAX] = "";

    CHECK(lv2_core_configure(&none, why) == 0, "patch room: configured with no atom buffer size (%s)", why);
    t_room();
    t_answer();
}

int main(int argc, char **argv)
{
    static const struct lv2_core_config config = { lv2_core_provided, 1000u, 4096u, 4096u, NULL, NULL };
    char dir[PATH_MAX + 32], why[LV2_CORE_WHY_MAX];

    if (argc < 2 || abs_dir(argv[1], g_build) != 0)
    {
        printf("FAIL usage: lv2_patch_test <build/lv2>\n");
        return 1;
    }
    snprintf(dir, sizeof(dir), "%somx-patch-fixture.lv2", g_build);
    if (abs_dir(dir, g_dir) != 0)
        return 1;
    setenv("LV2_PATH", g_build, 1);

    in_child("sizes", t_sizes);     /* first: it configures no atom buffer size, which this process must not */
    CHECK(lv2_core_configure(&config, why) == 0, "configure every provider (%s)", why);
    t_structure();
    t_block();
    t_emitted();
    t_ttl_default_is_not_state();
    printf("%s\n", g_failures == 0 ? "lv2 patch test ok" : "lv2 patch test FAILED");
    return g_failures == 0 ? 0 : 1;
}
