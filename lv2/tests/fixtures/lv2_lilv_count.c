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

/* lilv as the adapter loads it, with four entry points counted: lilv_world_load_resource, the files each call parses (its
 * return), the two that make a state, of the world or of a text, and
 * lilv_nodes_contains, by which the world is asked whether a preset is the plugin's. The adapter is configured with this library's path as its lilv (lv2_core_config.lilv_soname); the rest of
 * lilv is found through it, its DT_NEEDED, as dlsym on its handle searches its dependencies. */

#include <dlfcn.h>
#include <lilv/lilv.h>

int lilv_count_parsed(void);
int lilv_count_made(void);
int lilv_count_asked(void);

static int g_parsed;
static int g_made;
static int g_asked;

int lilv_world_load_resource(LilvWorld *world, const LilvNode *resource)
{
    static int (*real)(LilvWorld *, const LilvNode *);
    int n;

    if (!real)
        *(void **)&real = dlsym(RTLD_NEXT, "lilv_world_load_resource");
    n = real ? real(world, resource) : -1;
    if (n > 0)
        g_parsed += n;
    return n;
}

/* the files lilv_world_load_resource parsed in this process so far */
int lilv_count_parsed(void)
{
    return g_parsed;
}

LilvState *lilv_state_new_from_world(LilvWorld *world, LV2_URID_Map *map, const LilvNode *subject)
{
    static LilvState *(*real)(LilvWorld *, LV2_URID_Map *, const LilvNode *);

    if (!real)
        *(void **)&real = dlsym(RTLD_NEXT, "lilv_state_new_from_world");
    g_made++;
    return real ? real(world, map, subject) : NULL;
}

LilvState *lilv_state_new_from_string(LilvWorld *world, LV2_URID_Map *map, const char *str)
{
    static LilvState *(*real)(LilvWorld *, LV2_URID_Map *, const char *);

    if (!real)
        *(void **)&real = dlsym(RTLD_NEXT, "lilv_state_new_from_string");
    g_made++;
    return real ? real(world, map, str) : NULL;
}

/* the states made in this process so far, of the world or of a text */
int lilv_count_made(void)
{
    return g_made;
}

bool lilv_nodes_contains(const LilvNodes *nodes, const LilvNode *value)
{
    static bool (*real)(const LilvNodes *, const LilvNode *);

    if (!real)
        *(void **)&real = dlsym(RTLD_NEXT, "lilv_nodes_contains");
    g_asked++;
    return real ? real(nodes, value) : false;
}

/* the times a preset's plugin was looked for among the world's answers in this process so far */
int lilv_count_asked(void)
{
    return g_asked;
}
