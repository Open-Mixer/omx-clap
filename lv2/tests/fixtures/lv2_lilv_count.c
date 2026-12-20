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

/* lilv as the adapter loads it, with one entry point counted: lilv_world_load_resource, the files each call parses (its
 * return). The adapter is configured with this library's path as its lilv (lv2_core_config.lilv_soname); the rest of
 * lilv is found through it, its DT_NEEDED, as dlsym on its handle searches its dependencies. */

#include <dlfcn.h>
#include <lilv/lilv.h>

int lilv_count_parsed(void);

static int g_parsed;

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
