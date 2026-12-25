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


/* A preset loaded by its URI opens that preset's file and no other, through the host's own effects.c (this file includes
 * it). The key a host names a preset by is matched against the world's presets by their URIs, which the manifests state;
 * the match ran through the listing, which reads every preset's file for its label. Dexed ships 1097 presets in as many
 * files: one preset load read up to 1097 files, 4.5 s on a Pi, near plugin-hostd's 5 s for an answer. The files are
 * counted (lilv-count.so, lilv with its load of a resource counted), never the time.
 *
 * The presets are made here: a bundle of data with one file each, for the LV2 fixture, each stating its own gain.
 *
 *   effects_preset_find_test <build/lv2 directory> <a directory to write in>
 */

#include "../src/effects.c"
#include "lv2_test_util.h"

#define FIXTURE_URI "urn:openmixer:test:host-fixture"
#define PRESETS     300
#define OWN_PRESETS 2           // the fixture's own bundle: quiet and loud

static int g_dummy_client;
static int (*g_parsed)(void);

static int gain_of(int i)
{
    return -1 - i % 50;
}

/* the presets bundle at `dir`: the manifest with each preset's kind, plugin and file, and a file for each */
static int write_presets(const char *dir)
{
    char path[PATH_MAX + 128];
    FILE *manifest, *preset;
    int i, bad = 0;

    if (mkdir(dir, 0777) != 0 && errno != EEXIST)
        return -1;
    snprintf(path, sizeof(path), "%s/manifest.ttl", dir);
    if (!(manifest = fopen(path, "w")))
        return -1;
    fprintf(manifest, "@prefix lv2: <http://lv2plug.in/ns/lv2core#> .\n@prefix pset: <http://lv2plug.in/ns/ext/presets#> .\n"
                      "@prefix rdfs: <http://www.w3.org/2000/01/rdf-schema#> .\n");
    for (i = 0; i < PRESETS; i++)
    {
        fprintf(manifest, "<preset-%03d.ttl> a pset:Preset ; lv2:appliesTo <" FIXTURE_URI "> ; rdfs:seeAlso <preset-%03d.ttl> .\n", i, i);
        snprintf(path, sizeof(path), "%s/preset-%03d.ttl", dir, i);
        if (!(preset = fopen(path, "w")))
        {
            bad = 1;
            break;
        }
        fprintf(preset, "@prefix lv2: <http://lv2plug.in/ns/lv2core#> .\n@prefix pset: <http://lv2plug.in/ns/ext/presets#> .\n"
                        "@prefix rdfs: <http://www.w3.org/2000/01/rdf-schema#> .\n"
                        "<> a pset:Preset ; lv2:appliesTo <" FIXTURE_URI "> ; rdfs:label \"Preset %03d\" ;\n"
                        "    lv2:port [ lv2:symbol \"gain_db\" ; pset:value %d.0 ] .\n", i, gain_of(i));
        bad |= fclose(preset) != 0;
    }
    return fclose(manifest) != 0 || bad ? -1 : 0;
}

/* one preset load by `uri`: its answer and the gain it left, with the files read for it */
static void load_reads(const char *uri, int want, float gain, int files, const char *what)
{
    const int first = g_parsed();
    const int got = effects_preset_load(0, uri), read = g_parsed() - first;
    float value = 99.0f;

    omx_clap_host_settle(g_effects[0].clap, 200000);
    CHECK(got == want, "%s: the load answers %d (%d)", what, want, got);
    CHECK(effects_get_parameter(0, "gain_db", &value) == SUCCESS && value == gain, "%s: the gain is %g (%g)", what, gain, value);
    CHECK(read == files, "%s: %d preset files read (%d)", what, files, read);
}

int main(int argc, char **argv)
{
    char build[PATH_MAX], work[PATH_MAX], shim[PATH_MAX + 32], fixture[PATH_MAX + 32], dir[PATH_MAX + 32], link_dir[PATH_MAX + 32];
    char uri[PATH_MAX + 128], reply[1024], why[OMX_CLAP_WHY_MAX] = "", lv2_why[OMX_CLAP_LV2_WHY_MAX] = "";
    omx_clap_lv2_config_t config = { omx_clap_lv2_provided, 1000u, 4096u, 0u, 1000u, NULL, NULL };
    effect_t *effect = &g_effects[0];
    int i, listed, first, labelled = 0;

    if (argc != 3 || !realpath(argv[1], build) || !realpath(argv[2], work))
    {
        fprintf(stderr, "usage: %s <build/lv2 directory> <a directory to write in>\n", argv[0]);
        return 2;
    }
    snprintf(shim, sizeof(shim), "%s/lilv-count.so", build);
    snprintf(fixture, sizeof(fixture), "%s/omx-host-fixture.lv2", build);
    snprintf(dir, sizeof(dir), "%s/presets.lv2", work);
    snprintf(link_dir, sizeof(link_dir), "%s/linked.lv2", work);
    CHECK(write_presets(dir) == 0, "a bundle of %d presets in as many files is written to %s", PRESETS, dir);
    unlink(link_dir);
    CHECK(symlink(dir, link_dir) == 0, "and a link to it, %s", link_dir);

    config.lilv_soname = shim;
    CHECK(omx_clap_lv2_configure(&config, lv2_why) == 0, "configured with the counting lilv (%s)", lv2_why);
    effect->instance = 0;
    effect->jack_client = (jack_client_t *)&g_dummy_client;
    atomic_store(&effect->rate, 48000.0);
    effect->lv2_entry = omx_clap_lv2_entry(fixture, lv2_why);
    CHECK(effect->lv2_entry != NULL, "the fixture bundle's entry opens (%s)", lv2_why);
    *(void **)&g_parsed = loaded_symbol(shim, "lilv_count_parsed");
    CHECK(g_parsed != NULL, "the counting lilv is the one the adapter loaded");
    if (!effect->lv2_entry || !g_parsed)
        return 1;
    CHECK(effects_bundle_add(dir) == SUCCESS, "the presets bundle is added");
    CHECK(omx_clap_host_open_entry(effect->lv2_entry, FIXTURE_URI, &effect->clap, why) == 0 &&
          omx_clap_host_activate(effect->clap, 48000.0, 64, why) == 0, "the fixture opens and activates (%s)", why);
    if (!effect->clap)
        return 1;
    CHECK(lv2_params_build(effect) == 0, "its ports are named by their symbols");

    // one preset, one file: by its own URI, wherever it stands in the bundle, and by the URI another host names it by,
    // its directory reached through a link
    snprintf(uri, sizeof(uri), "file://%s/preset-000.ttl", dir);
    load_reads(uri, SUCCESS, (float)gain_of(0), 1, "the first preset by its URI");
    snprintf(uri, sizeof(uri), "file://%s/preset-%03d.ttl", dir, PRESETS - 1);
    load_reads(uri, SUCCESS, (float)gain_of(PRESETS - 1), 1, "the last preset by its URI");
    snprintf(uri, sizeof(uri), "file://%s/preset-123.ttl", link_dir);
    load_reads(uri, SUCCESS, (float)gain_of(123), 1, "a preset by a file: URI through a link");

    // a preset the user saved is found the same way, by the file: URI of the bundle the save wrote
    snprintf(dir, sizeof(dir), "%s/saved", work);
    CHECK(effects_preset_save(0, dir, "My preset", reply, sizeof(reply)) == SUCCESS, "a preset is saved (%s)", reply);
    snprintf(uri, sizeof(uri), "file://%s/preset-007.ttl", link_dir);
    load_reads(uri, SUCCESS, (float)gain_of(7), 1, "another preset after the save");
    snprintf(uri, sizeof(uri), "file://%s/saved.lv2/saved.ttl", work);
    load_reads(uri, SUCCESS, (float)gain_of(123), 1, "the saved preset by its file: URI");

    // refused, and nothing read for it: another plugin's preset, and a URI that names none
    load_reads("urn:openmixer:test:host-fixture-preset:quiet-wrong", ERR_HOST_INVALID_PRESET_URI, (float)gain_of(123), 0,
               "a preset of another plugin");
    load_reads("urn:openmixer:test:no-such-preset", ERR_HOST_INVALID_PRESET_URI, (float)gain_of(123), 0, "no preset's URI");

    // the listing reads every file, as it did: each preset with its label (and the count is one that counts)
    first = g_parsed();
    listed = effects_preset_list(0);
    CHECK(listed == PRESETS + OWN_PRESETS + 1, "the listing holds the %d presets, the fixture's %d and the saved one (%d)",
          PRESETS, OWN_PRESETS, listed);
    CHECK(g_parsed() - first >= PRESETS, "the listing reads each preset's file for its label (%d files)", g_parsed() - first);
    for (i = 0; i < listed; i++)
    {
        const char *at = strstr(effect->preset_keys[i], "/presets.lv2/preset-");
        char label[32];

        snprintf(label, sizeof(label), "Preset %.3s", at ? at + strlen("/presets.lv2/preset-") : "");
        labelled += at && strstr(effect->preset_names[i], label) != NULL;
        labelled += !at && (strstr(effect->preset_names[i], "quiet") || strstr(effect->preset_names[i], "loud") ||
                            strstr(effect->preset_names[i], "My preset"));
    }
    CHECK(labelled == listed, "every one of them with its label (%d of %d)", labelled, listed);

    omx_clap_host_close(effect->clap);
    omx_clap_lv2_entry_release(effect->lv2_entry);
    printf("%s\n", g_failures == 0 ? "effects preset find test ok" : "effects preset find test FAILED");
    return g_failures == 0 ? 0 : 1;
}
