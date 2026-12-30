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
#include "test_instances.h"
#include "lv2_test_util.h"

TEST_INSTANCES

#define FIXTURE_URI "urn:openmixer:test:host-fixture"
#define PRESETS     300
#define OWN_PRESETS 2           // the fixture's own bundle: quiet and loud

static int g_dummy_client;
static int (*g_parsed)(void);
static int (*g_made)(void);
static int (*g_asked)(void);
static char g_saved_uri[PATH_MAX + 128];    // the preset the test saves

static int gain_of(int i)
{
    return -1 - i % 50;
}

/* the file of preset `i` in `dir`: its label, longer by `label` bytes, its gain, and `pad` bytes of
 * comment after them. The state a load makes of it holds the label and not the comment */
static int write_preset(const char *dir, int i, int gain, size_t label, size_t pad)
{
    static const char LINE[] = "# padding\n";
    char path[PATH_MAX + 128];
    FILE *preset;
    size_t n;

    snprintf(path, sizeof(path), "%s/preset-%03d.ttl", dir, i);
    if (!(preset = fopen(path, "w")))
        return -1;
    fprintf(preset, "@prefix lv2: <http://lv2plug.in/ns/lv2core#> .\n@prefix pset: <http://lv2plug.in/ns/ext/presets#> .\n"
                    "@prefix rdfs: <http://www.w3.org/2000/01/rdf-schema#> .\n"
                    "<> a pset:Preset ; lv2:appliesTo <" FIXTURE_URI "> ; rdfs:label \"Preset %03d", i);
    for (n = 0; n < label; n++)
        fputc('x', preset);
    fprintf(preset, "\" ;\n    lv2:port [ lv2:symbol \"gain_db\" ; pset:value %d.0 ] .\n", gain);
    for (n = 0; n < pad; n += sizeof(LINE) - 1u)
        fputs(LINE, preset);
    return fclose(preset) == 0 ? 0 : -1;
}

/* the presets bundle at `dir`: the manifest with each preset's kind, plugin and file, and a file for each */
static int write_presets(const char *dir)
{
    char path[PATH_MAX + 128];
    FILE *manifest;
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
        bad |= write_preset(dir, i, gain_of(i), 0, 0) != 0;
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

/* preset `uri` loaded again: no file read, the state made of it before applied, none made or parsed again, and the world
 * asked for it only when `asked` */
static void load_kept_asked(const char *uri, float gain, int asked, const char *what)
{
    const int first = g_made(), before = g_asked();

    load_reads(uri, SUCCESS, gain, 0, what);
    CHECK(g_made() == first, "%s: no state made again (%d made)", what, g_made() - first);
    CHECK((g_asked() > before) == asked, "%s: the world is %s", what, asked ? "asked again" : "not asked");
}

/* and the world not asked for it either */
static void load_kept(const char *uri, float gain, const char *what)
{
    load_kept_asked(uri, gain, 0, what);
}

/* a preset loaded again reads nothing while its file is the same; a file written again or removed is seen at the next
 * load, and one that gives nothing is refused; the files kept are within their bound, the one used longest
 * ago let go first. `dir` holds the presets */
static void kept_files(const char *dir)
{
    // two of these are past the bound together, and each is within it; one of the last kind is past it alone
    const size_t half = OMX_HOSTED_STAGE_STATE_MAX_BYTES / 2u + 1u, whole = OMX_HOSTED_STAGE_STATE_MAX_BYTES + 1u;
    // and so much label that the state made of one is past its own bound: only its file can be kept
    const size_t label = 1048576u;
    char uri[4][PATH_MAX + 128], more[PATH_MAX + 64], path[PATH_MAX + 128], reply[1024] = "";
    FILE *other;
    int i, first;

    for (i = 0; i < 4; i++)
        snprintf(uri[i], sizeof(uri[i]), "file://%s/preset-%03d.ttl", dir, 200 + i);
    load_reads(uri[0], SUCCESS, (float)gain_of(200), 1, "a preset the first time");
    load_reads(uri[1], SUCCESS, (float)gain_of(201), 1, "the next preset");
    load_kept(uri[0], (float)gain_of(200), "the first preset again");
    // what the world says of a preset may change with every bundle: it is asked once more, and the state still serves
    snprintf(more, sizeof(more), "%s/more.lv2", dir);
    snprintf(path, sizeof(path), "%s/manifest.ttl", more);
    CHECK((mkdir(more, 0777) == 0 || errno == EEXIST) && (other = fopen(path, "w")) &&
              fputs("<urn:other> a <urn:thing> .\n", other) > 0 && fclose(other) == 0 && effects_bundle_add(more) == SUCCESS,
          "another bundle is added");
    load_kept_asked(uri[0], (float)gain_of(200), 1, "a kept preset after another bundle");
    load_kept(uri[0], (float)gain_of(200), "the kept preset once more");

    CHECK(write_preset(dir, 200, -30, 0, 0) == 0, "its file is written again");
    load_reads(uri[0], SUCCESS, -30.0f, 1, "a preset whose file changed");
    CHECK(write_preset(dir, 200, -31, 0, 0) == 0, "and again, to the same size");
    load_reads(uri[0], SUCCESS, -31.0f, 1, "a preset whose file changed and kept its size");
    snprintf(path, sizeof(path), "%s/preset-200.ttl", dir);
    CHECK(unlink(path) == 0, "its file is removed");
    load_kept_asked(uri[1], (float)gain_of(201), 1, "the other preset, kept still");
    load_reads(uri[0], ERR_HOST_INVALID_PRESET_URI, (float)gain_of(201), 0, "a preset whose file is gone");
    CHECK(effects_preset_load_reply(0, uri[0], reply, sizeof(reply)) != SUCCESS && !strncmp(reply, "resp -104", 9),
          "and the socket is told so (%s)", reply);
    CHECK(mkdir(path, 0777) == 0, "a directory stands in its place, which opens and cannot be read");
    load_reads(uri[0], ERR_HOST_INVALID_PRESET_URI, (float)gain_of(201), 0, "a preset whose file cannot be read");
    CHECK(rmdir(path) == 0 && (other = fopen(path, "w")) && fputs("<urn:other> a <urn:thing> .\n", other) > 0 &&
              fclose(other) == 0, "a file that says nothing of the preset stands there");
    load_reads(uri[0], ERR_HOST_INVALID_PRESET_URI, (float)gain_of(201), 1, "a preset whose file holds none");
    CHECK(write_preset(dir, 200, -32, 0, 0) == 0, "and written anew");
    load_reads(uri[0], SUCCESS, -32.0f, 1, "a preset whose file came back");

    CHECK(write_preset(dir, 201, -33, label, half) == 0 && write_preset(dir, 202, -34, label, half) == 0 &&
          write_preset(dir, 203, -35, label, whole) == 0, "two files past the bound together, and one past it alone");
    load_reads(uri[1], SUCCESS, -33.0f, 1, "the first large file");
    load_reads(uri[1], SUCCESS, -33.0f, 0, "the first large file again");
    load_reads(uri[2], SUCCESS, -34.0f, 1, "the second large file");
    load_reads(uri[1], SUCCESS, -33.0f, 1, "the first large file, let go for the second");
    load_reads(uri[3], SUCCESS, -35.0f, 1, "a file past the bound alone");
    load_reads(uri[3], SUCCESS, -35.0f, 1, "a file past the bound alone is not kept");
    load_reads(uri[1], SUCCESS, -33.0f, 0, "and nothing was let go for it");

    // the states made: two within their bound together are kept, a third lets go of the one used longest ago; that one is
    // made again of its file, still kept
    for (i = 0; i < 3; i++)
        CHECK(write_preset(dir, 200 + i, -40 - i, label / 5u * 2u, 0) == 0, "preset %d has a long label", 200 + i);
    load_reads(uri[0], SUCCESS, -40.0f, 1, "the first long state");
    load_reads(uri[1], SUCCESS, -41.0f, 1, "the second long state");
    load_kept(uri[0], -40.0f, "the first long state, kept with the second");
    load_reads(uri[2], SUCCESS, -42.0f, 1, "the third long state");
    load_kept(uri[0], -40.0f, "the first long state, used before the third");
    first = g_made();
    CHECK(effects_preset_load(0, uri[1]) == SUCCESS && g_made() > first, "the second long state, let go for the third: made again");

    for (i = 200; i < 204; i++)     // small again, for the listing
        CHECK(write_preset(dir, i, gain_of(i), 0, 0) == 0, "preset %d is written as it was", i);
}

/* the presets made ahead of a load, one a tick once the commands pause: how many presets were made, the ticks counted in
 * `*ticks`. No tick makes two; lilv makes two states of a preset, of the world and of the text */
static int made_ahead(int *ticks, const char *what)
{
    const int first = g_made();
    int most = 0;

    g_effects[0].presets_ready = 0;
    g_effects[0].load_look = LOAD_LOOK_NONE;     // the loads before are not this look's
    effects_command_answered();
    presets_idle();
    CHECK(g_made() == first, "%s: none is made just after a command (%d)", what, g_made() - first);
    CHECK(instance_due_ms(&g_effects[0]) > 0, "%s: and no tick is asked for at once", what);
    usleep((PRESETS_READY_AFTER_MS + 5u) * 1000u);
    CHECK(instance_due_ms(&g_effects[0]) == 0, "%s: a tick is due for them once the commands pause", what);
    for (*ticks = 0; presets_left(&g_effects[0]) && *ticks < PRESETS; ++*ticks)
    {
        const int before = g_made();

        presets_idle();
        most = g_made() - before > most ? g_made() - before : most;
    }
    CHECK(most <= 2, "%s: a tick makes one (%d)", what, most / 2);
    CHECK(instance_due_ms(&g_effects[0]) != 0, "%s: no tick is asked for when they are done", what);
    return (g_made() - first) / 2;
}

/* a preset made ahead loads as one loaded before; so many of a plugin are, within half the bound of the presets made, and
 * none whose file is large. `dir` holds the presets, and nothing is kept of them */
static void ready_files(const char *dir)
{
    char uri[PATH_MAX + 128];
    float value;
    int i, first, made, ticks, quick = 0, right = 0;

    made = made_ahead(&ticks, "made ahead");
    CHECK(made == (int)PRESETS_READY_MAX && ticks == made, "made ahead: %u presets, one a tick (%d in %d)", PRESETS_READY_MAX, made, ticks);
    for (i = 0; i < PRESETS + OWN_PRESETS + 1; i++)
    {
        if (i < PRESETS)
            snprintf(uri, sizeof(uri), "file://%s/preset-%03d.ttl", dir, i);
        else
            snprintf(uri, sizeof(uri), "%s", i == PRESETS ? "urn:openmixer:test:host-fixture-preset:quiet" :
                                             i == PRESETS + 1 ? "urn:openmixer:test:host-fixture-preset:loud" : g_saved_uri);
        first = g_made() + g_parsed();
        if (effects_preset_load(0, uri) != SUCCESS)
            continue;
        quick += g_made() + g_parsed() == first;
        omx_clap_host_settle(g_effects[0].clap, 200000);
        right += i >= PRESETS || (effects_get_parameter(0, "gain_db", &value) == SUCCESS && value == (float)gain_of(i));
    }
    CHECK(quick == made, "made ahead: their first load reads and makes nothing (%d of %d)", quick, made);
    CHECK(right == i, "made ahead: every preset gives its own values (%d of %d)", right, i);

    for (i = 0; i < PRESETS; i++)
        CHECK(write_preset(dir, i, gain_of(i), 60000, 0) == 0, "preset %d has a long label", i);
    effects_preset_list(0);
    made = made_ahead(&ticks, "long states ahead");
    CHECK(made >= 8 && made <= 12 && ticks == made + 1, "long states ahead: made up to half the bound (%d in %d)", made, ticks);

    for (i = 0; i < PRESETS; i++)
        CHECK(write_preset(dir, i, gain_of(i), 0, 262144) == 0, "preset %d has a large file", i);
    effects_preset_list(0);
    made = made_ahead(&ticks, "large files");
    CHECK(made <= OWN_PRESETS + 1 && ticks == (int)PRESETS_READY_MAX, "large files: left to their first load (%d made in %d)", made, ticks);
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
    *(void **)&g_made = loaded_symbol(shim, "lilv_count_made");
    *(void **)&g_asked = loaded_symbol(shim, "lilv_count_asked");
    CHECK(g_parsed != NULL && g_made != NULL && g_asked != NULL, "the counting lilv is the one the adapter loaded");
    if (!effect->lv2_entry || !g_parsed || !g_made || !g_asked)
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
    snprintf(g_saved_uri, sizeof(g_saved_uri), "%s", uri);
    load_reads(uri, SUCCESS, (float)gain_of(123), 1, "the saved preset by its file: URI");

    // refused, and nothing read for it: another plugin's preset, and a URI that names none
    load_reads("urn:openmixer:test:host-fixture-preset:quiet-wrong", ERR_HOST_INVALID_PRESET_URI, (float)gain_of(123), 0,
               "a preset of another plugin");
    load_reads("urn:openmixer:test:no-such-preset", ERR_HOST_INVALID_PRESET_URI, (float)gain_of(123), 0, "no preset's URI");

    snprintf(dir, sizeof(dir), "%s/presets.lv2", work);
    kept_files(dir);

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

    live_add(&g_live, 0);
    snprintf(dir, sizeof(dir), "%s/presets.lv2", work);
    // hundreds of loads more, which say nothing when the loads above went wrong
    if (g_failures == 0)
        ready_files(dir);

    omx_clap_host_close(effect->clap);
    omx_clap_lv2_entry_release(effect->lv2_entry);
    printf("%s\n", g_failures == 0 ? "effects preset find test ok" : "effects preset find test FAILED");
    return g_failures == 0 ? 0 : 1;
}
