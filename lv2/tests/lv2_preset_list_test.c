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

/* The presets a bundle lists are read from their files ONCE per listing, however many presets a file holds: jpcima
 * miniopl3 ships 695 presets in one 2.3 MB presets.ttl, and the listing parsed it again for each, loading and unloading
 * every preset in turn, past plugin-hostd's 5 s rpc timeout (the worker was stopped as hung, preset_list -507).
 * The fixture bundle's three presets (two for the fixture, one for its CV twin) share omx-host-fixture-presets.ttl.
 *
 *   lv2_preset_list_test <build/lv2 directory>
 */

#include "lv2_core.h"
#include "lv2_test_util.h"

static char g_build[PATH_MAX];

static int count(void *ctx, const char *plugin_uri, const char *preset_uri, const char *label)
{
    (void)plugin_uri;
    (void)preset_uri;
    (void)label;
    (*(int *)ctx)++;
    return 0;
}

/* the URIs a walk or a listing gave, one line each */
static int uri_joined(void *ctx, const char *plugin_uri, const char *preset_uri)
{
    char *all = ctx;
    const size_t n = strlen(all);

    snprintf(all + n, 4096u - n, "%s %s\n", plugin_uri, preset_uri);
    return 0;
}

/* 1 when the two texts hold the same lines, each once, in any order */
static int same_lines(const char *a, const char *b)
{
    const char *line, *end;
    char one[1024];

    if (strlen(a) != strlen(b))
        return 0;
    for (line = a; (end = strchr(line, '\n')); line = end + 1)
    {
        snprintf(one, sizeof(one), "%.*s\n", (int)(end - line), line);
        if (!strstr(b, one))
            return 0;
    }
    return 1;
}

static int listed_joined(void *ctx, const char *plugin_uri, const char *preset_uri, const char *label)
{
    (void)label;
    return uri_joined(ctx, plugin_uri, preset_uri);
}

int main(int argc, char **argv)
{
    char by_listing[4096] = "", by_walk[4096] = "";
    char shim[PATH_MAX + 32], dir[PATH_MAX + 32], fixture[PATH_MAX], why[LV2_CORE_WHY_MAX] = "";
    struct lv2_core_config config = { lv2_core_provided, 1000u, 4096u, 0u, NULL, NULL };
    struct lv2_bundle *b;
    int (*parsed)(void);
    int listed, seen = 0, first;

    if (argc < 2 || abs_dir(argv[1], g_build) != 0)
    {
        printf("FAIL usage: lv2_preset_list_test <build/lv2>\n");
        return 1;
    }
    snprintf(shim, sizeof(shim), "%slilv-count.so", g_build);
    snprintf(dir, sizeof(dir), "%somx-host-fixture.lv2", g_build);
    if (abs_dir(dir, fixture) != 0)
        return 1;
    config.lilv_soname = shim;
    CHECK(lv2_core_configure(&config, why) == 0, "configured with the counting lilv %s (%s)", shim, why);
    b = lv2_bundle_ref(fixture, why);
    CHECK(b != NULL, "the fixture bundle opens (%s)", why);
    *(void **)&parsed = loaded_symbol(shim, "lilv_count_parsed");
    CHECK(parsed != NULL, "the counting lilv is the one the adapter loaded");
    if (!b || !parsed)
        return 1;
    first = parsed();
    listed = lv2_bundle_presets(b, count, &seen);
    CHECK(listed == 3 && seen == 3, "the bundle lists its three presets (%d, %d seen)", listed, seen);
    CHECK(parsed() - first == 1, "the presets file the three share is parsed once for the listing, not once a preset (%d)",
          parsed() - first);
    // the listing leaves the world as it found it: a second listing reads the file again, once, and lists the same
    first = parsed();
    seen = 0;
    listed = lv2_bundle_presets(b, count, &seen);
    CHECK(listed == 3 && seen == 3 && parsed() - first == 1,
          "a second listing lists the same three, the file parsed once again (%d)", parsed() - first);
    // the walk by URI gives the same presets and reads no file: a host that wants one finds it by it. The order is lilv's
    // own, by address, and differs between two listings too: each line of one is looked for in the other
    lv2_bundle_presets(b, listed_joined, by_listing);
    first = parsed();
    listed = lv2_bundle_preset_uris(b, uri_joined, by_walk);
    CHECK(listed == 3 && same_lines(by_listing, by_walk), "the walk by URI gives the listing's three presets (%d)", listed);
    CHECK(parsed() == first, "and reads no file (%d)", parsed() - first);
    CHECK(lv2_bundle_preset_uris(NULL, uri_joined, by_walk) == -1 && lv2_bundle_preset_uris(b, NULL, NULL) == -1,
          "no bundle, or nothing to call: -1");
    lv2_bundle_unref(b);
    printf("%s\n", g_failures == 0 ? "lv2 preset list test ok" : "lv2 preset list test FAILED");
    return g_failures == 0 ? 0 : 1;
}
