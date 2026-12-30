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

/* An LV2 add reads the description of the plugin it adds and of no other in its bundle, through the host's own effects.c
 * (this file includes it). Calf ships 47 plugins in one bundle, each described in a file of its own: the add listed the
 * bundle with every plugin's name and class, which reads all of them, a third of the time one Calf plugin takes to load
 * on a Pi. The files are counted as the kernel sees them opened (inotify), never the time.
 *
 * The bundle is made here: the LV2 fixture's plugin, with its own binary, among others that have a file each. On the same
 * path lie bundles the add has nothing to do with and bundles of presets for the plugin: an add asks every manifest of the
 * path whether it names the plugin, and the add after it reads none of them again (src/lv2_locate.h).
 *
 *   effects_lv2_add_reads_test <build/lv2 directory> <a directory to write in>
 */

#include "../src/effects.c"
#include "test_instances.h"
#include "lv2_test_util.h"
#include <sys/inotify.h>
#include <sys/syscall.h>

TEST_INSTANCES

#define FIXTURE_URI  "urn:openmixer:test:host-fixture"
#define OTHERS       40
#define OTHER_URI    "urn:openmixer:test:other-%02d"
#define PREFIXES     "@prefix lv2: <http://lv2plug.in/ns/lv2core#> .\n@prefix rdfs: <http://www.w3.org/2000/01/rdf-schema#> .\n" \
                     "@prefix doap: <http://usefulinc.com/ns/doap#> .\n"

#define FOREIGN      12
#define PRESETS      "@prefix pset: <http://lv2plug.in/ns/ext/presets#> .\n@prefix rdfs: <http://www.w3.org/2000/01/rdf-schema#> .\n" \
                     "@prefix lv2: <http://lv2plug.in/ns/lv2core#> .\n"

/* the clock a file's age is judged by, an hour late: the files written here have settled */
int clock_gettime(clockid_t id, struct timespec *t)
{
    const long ret = syscall(SYS_clock_gettime, id, t);

    if (ret == 0 && id == CLOCK_REALTIME_COARSE)
        t->tv_sec += 3600;
    return (int)ret;
}

/* the bundle `name` in `work` with `manifest` alone, its directory watched */
static int put(int watch, const char *work, const char *name, const char *manifest)
{
    char path[PATH_MAX + 64];
    FILE *f;
    int bad;

    snprintf(path, sizeof(path), "%s/%s", work, name);
    if (mkdir(path, 0777) != 0 || inotify_add_watch(watch, path, IN_OPEN) < 0)
        return -1;
    snprintf(path, sizeof(path), "%s/%s/manifest.ttl", work, name);
    if (!(f = fopen(path, "w")))
        return -1;
    bad = fputs(manifest, f) < 0;
    return fclose(f) != 0 || bad ? -1 : 0;
}

/* the bundle at `dir`: the others around the fixture's plugin in the manifest, the first of them an instrument */
static int write_bundle(const char *dir, const char *fixture)
{
    char path[PATH_MAX + 64], target[PATH_MAX + 64];
    static const char *const own[] = { "omx-host-fixture.ttl", "omx-host-fixture.so" };
    FILE *manifest, *other;
    size_t k;
    int i, bad = 0;

    if (mkdir(dir, 0777) != 0)
        return -1;
    for (k = 0; k < sizeof(own) / sizeof(own[0]); k++)
    {
        snprintf(target, sizeof(target), "%s/%s", fixture, own[k]);
        snprintf(path, sizeof(path), "%s/%s", dir, own[k]);
        bad |= symlink(target, path) != 0;
    }
    snprintf(path, sizeof(path), "%s/manifest.ttl", dir);
    if (bad || !(manifest = fopen(path, "w")))
        return -1;
    fprintf(manifest, PREFIXES);
    for (i = 0; i < OTHERS; i++)
    {
        if (i == OTHERS / 2)
            fprintf(manifest, "<" FIXTURE_URI "> a lv2:Plugin ; lv2:binary <omx-host-fixture.so> ; rdfs:seeAlso <omx-host-fixture.ttl> .\n");
        fprintf(manifest, "<" OTHER_URI "> a lv2:Plugin ; lv2:binary <omx-host-fixture.so> ; rdfs:seeAlso <other-%02d.ttl> .\n", i, i);
        snprintf(path, sizeof(path), "%s/other-%02d.ttl", dir, i);
        if (!(other = fopen(path, "w")))
        {
            bad = 1;
            break;
        }
        fprintf(other, PREFIXES "<" OTHER_URI "> a lv2:Plugin%s ; doap:name \"Other %02d\" .\n", i, i ? "" : ", lv2:InstrumentPlugin", i);
        bad |= fclose(other) != 0;
    }
    return fclose(manifest) != 0 || bad ? -1 : 0;
}

/* the files whose name starts with `prefix` opened in the watched directory since the last call */
static int opened(int watch, const char *prefix)
{
    char buf[16384] __attribute__((aligned(__alignof__(struct inotify_event))));
    ssize_t got;
    int n = 0;

    while ((got = read(watch, buf, sizeof(buf))) > 0)
    {
        const char *at;

        for (at = buf; at < buf + got; at += sizeof(struct inotify_event) + ((const struct inotify_event *)(const void *)at)->len)
        {
            const struct inotify_event *e = (const struct inotify_event *)(const void *)at;

            n += e->len && strncmp(e->name, prefix, strlen(prefix)) == 0;
        }
    }
    return n;
}

/* the adds of a chain on one path: `watch` sees the manifests of FOREIGN bundles, half of them before the plugin's own in
 * name order, and of a bundle with a preset of the plugin */
static void path_read_once(const char *work)
{
    static const char preset[] = PRESETS "<urn:openmixer:test:preset-%s> a pset:Preset ; lv2:appliesTo <" FIXTURE_URI "> ; rdfs:label \"%s\" .\n";
    char name[32], text[1024];
    const int watch = inotify_init1(IN_NONBLOCK | IN_CLOEXEC);
    int i, n, bad = 0;

    for (i = 0; i < FOREIGN; i++)
    {
        snprintf(name, sizeof(name), "%c-foreign-%02d.lv2", i % 2 ? 'a' : 'z', i);
        snprintf(text, sizeof(text), PREFIXES "<urn:openmixer:test:foreign-%02d> a lv2:Plugin ; lv2:binary <none.so> .\n", i);
        bad |= put(watch, work, name, text) != 0;
    }
    snprintf(text, sizeof(text), preset, "one", "One");
    CHECK(watch >= 0 && !bad && put(watch, work, "presets-one.lv2", text) == 0, "%d bundles of others and one of presets are on the path", FOREIGN);
    opened(watch, "");

    CHECK(open_lv2(FIXTURE_URI, &g_effects[2], 48000.0) == SUCCESS, "the plugin is added");
    n = opened(watch, "manifest.ttl");
    // the preset's bundle is opened once more as it is loaded: that is the plugin's own data
    CHECK(n >= FOREIGN + 1 && n <= FOREIGN + 2, "the first add opens each manifest of the path once (%d of %d)", n, FOREIGN + 1);
    CHECK(open_lv2(FIXTURE_URI, &g_effects[3], 48000.0) == SUCCESS, "the plugin is added a second time");
    n = opened(watch, "manifest.ttl");
    CHECK(n == 0, "the second add opens none of them (%d)", n);
    CHECK(open_lv2("urn:openmixer:test:none", &g_effects[4], 48000.0) == ERR_HOST_INVALID_URI, "a plugin no bundle holds is refused");
    n = opened(watch, "manifest.ttl");
    CHECK(n == 0, "and none is opened for it (%d)", n);

    snprintf(text, sizeof(text), preset, "two", "Two");
    CHECK(put(watch, work, "presets-two.lv2", text) == 0, "a bundle of presets is installed while the host runs");
    opened(watch, "");
    CHECK(open_lv2(FIXTURE_URI, &g_effects[4], 48000.0) == SUCCESS, "the plugin is added after that");
    n = opened(watch, "manifest.ttl");
    CHECK(n >= 1 && n <= 2, "the add opens that bundle's manifest and no other (%d)", n);
    for (i = 2; i < 5; i++)
    {
        if (!g_effects[i].clap)
            continue;
        omx_clap_host_close(g_effects[i].clap);
        omx_clap_lv2_entry_release(g_effects[i].lv2_entry);
    }
    close(watch);
}

/* the descriptor the entry's factory lists for `uri`, or NULL */
static const clap_plugin_descriptor_t *listed(const clap_plugin_entry_t *entry, const char *uri)
{
    const clap_plugin_factory_t *factory = entry->get_factory(CLAP_PLUGIN_FACTORY_ID);
    uint32_t i;

    for (i = 0; i < factory->get_plugin_count(factory); i++)
        if (strcmp(factory->get_plugin_descriptor(factory, i)->id, uri) == 0)
            return factory->get_plugin_descriptor(factory, i);
    return NULL;
}

int main(int argc, char **argv)
{
    char build[PATH_MAX], work[PATH_MAX], fixture[PATH_MAX + 32], dir[PATH_MAX + 32], uri[64], name[16];
    char why[OMX_CLAP_LV2_WHY_MAX] = "";
    omx_clap_lv2_config_t config = { omx_clap_lv2_provided, 1000u, 4096u, 0u, 1000u, NULL, NULL };
    const clap_plugin_descriptor_t *desc;
    const clap_plugin_entry_t *entry;
    int i, n, watch, named = 0;

    if (argc != 3 || !realpath(argv[1], build) || !realpath(argv[2], work))
    {
        fprintf(stderr, "usage: %s <build/lv2 directory> <a directory to write in>\n", argv[0]);
        return 2;
    }
    snprintf(fixture, sizeof(fixture), "%s/omx-host-fixture.lv2", build);
    snprintf(dir, sizeof(dir), "%s/many.lv2", work);
    CHECK(write_bundle(dir, fixture) == 0, "a bundle of %d plugins with a file each is written to %s", OTHERS + 1, dir);
    setenv("LV2_PATH", work, 1);
    CHECK(omx_clap_lv2_configure(&config, why) == 0, "configured (%s)", why);
    g_lv2_ready = 1;
    watch = inotify_init1(IN_NONBLOCK | IN_CLOEXEC);
    CHECK(watch >= 0 && inotify_add_watch(watch, dir, IN_OPEN) >= 0, "the bundle's directory is watched");

    CHECK(open_lv2(FIXTURE_URI, &g_effects[0], 48000.0) == SUCCESS && g_effects[0].clap, "the plugin is added by its URI");
    n = opened(watch, "other-");
    CHECK(n == 0, "and the add opens 0 files of the bundle's other plugins (%d)", n);
    if (!g_effects[0].clap)
        return 1;
    CHECK(strcmp(g_effects[0].clap->desc->name, "openmixer host fixture") == 0, "the plugin has its name (%s)", g_effects[0].clap->desc->name);

    CHECK(open_lv2("urn:openmixer:test:none", &g_effects[1], 48000.0) == ERR_HOST_INVALID_URI, "a URI no bundle holds is still an invalid URI");
    n = opened(watch, "other-");
    CHECK(n == 0, "and opens none of them either (%d)", n);
    CHECK(!omx_clap_lv2_entry_of_plugin(dir, "urn:openmixer:test:none", why) && !why[0],
          "asked for a plugin it has not, a bundle that was read gives no entry and no reason (%s)", why);

    // a host that asks for the bundle's entry has every plugin, whole, whatever was added before
    entry = omx_clap_lv2_entry(dir, why);
    CHECK(entry && entry == g_effects[0].lv2_entry, "the bundle's entry is the one the add holds (%s)", why);
    if (!entry)
        return 1;
    for (i = 0; i < OTHERS; i++)
    {
        snprintf(uri, sizeof(uri), OTHER_URI, i);
        snprintf(name, sizeof(name), "Other %02d", i);
        desc = listed(entry, uri);
        named += desc && strcmp(desc->name, name) == 0 &&
                 strcmp(desc->features[0], i ? CLAP_PLUGIN_FEATURE_AUDIO_EFFECT : CLAP_PLUGIN_FEATURE_INSTRUMENT) == 0;
    }
    CHECK(named == OTHERS, "it lists the %d others, each with its name and its class (%d)", OTHERS, named);
    CHECK(listed(entry, FIXTURE_URI) == g_effects[0].clap->desc, "and the plugin added before keeps its descriptor");
    {
        const clap_plugin_factory_t *factory = entry->get_factory(CLAP_PLUGIN_FACTORY_ID);

        CHECK(factory->get_plugin_count(factory) == OTHERS + 1, "each plugin once (%u)", factory->get_plugin_count(factory));
    }
    omx_clap_lv2_entry_release(entry);
    omx_clap_host_close(g_effects[0].clap);
    omx_clap_lv2_entry_release(g_effects[0].lv2_entry);
    close(watch);
    path_read_once(work);
    printf("%s\n", g_failures == 0 ? "effects lv2 add reads test ok" : "effects lv2 add reads test FAILED");
    return g_failures == 0 ? 0 : 1;
}
