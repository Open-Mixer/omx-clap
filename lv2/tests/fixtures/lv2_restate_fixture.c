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
 * The restate fixture: a gain that reads its control ports as the JUCE LV2 wrapper does (TAL NoiseMaker among many). A
 * port is taken only in a run() where it differs from the value the previous run() read there; a restored state sets the
 * sound and touches neither the ports nor those remembered values. So a value the host puts back on a port it already
 * holds is not taken, and the sound stays the state's, until the port has moved. A run of no frames reads nothing.
 *
 * #live is the twin that declares state:threadSafeRestore (its worker does nothing: the host restores beside run() only
 * a plugin that has one).
 */

#include <stdlib.h>
#include <string.h>

#include <lv2/atom/atom.h>
#include <lv2/core/lv2.h>
#include <lv2/state/state.h>
#include <lv2/urid/urid.h>
#include <lv2/worker/worker.h>

#include "lv2_restate_fixture.h"

#define EXPORT __attribute__((visibility("default")))

EXPORT struct lv2_restate_fixture lv2_restate_fixture;

struct restate
{
    const float *in, *port[LV2_RESTATE_PORTS];
    float *out;
    float last[LV2_RESTATE_PORTS];      // what the previous run read, the defaults before the first
    _Atomic float gain;                 // the sound's: a port taken, or a state
    LV2_URID gain_key, atom_float;
};

static LV2_Handle instantiate(const LV2_Descriptor *d, double rate, const char *path, const LV2_Feature *const *features)
{
    const LV2_URID_Map *map = NULL;
    struct restate *r;
    int i;

    (void)d;
    (void)rate;
    (void)path;
    for (i = 0; features && features[i]; i++)
        if (!strcmp(features[i]->URI, LV2_URID__map))
            map = features[i]->data;
    r = map ? calloc(1, sizeof(*r)) : NULL;
    if (!r)
        return NULL;
    r->gain_key = map->map(map->handle, LV2_RESTATE_FIXTURE_URI "#gain");
    r->atom_float = map->map(map->handle, LV2_ATOM__Float);
    r->gain = r->last[LV2_RESTATE_GAIN] = 0.8f;
    r->last[LV2_RESTATE_STEPS] = 4.0f;
    memset(&lv2_restate_fixture, 0, sizeof(lv2_restate_fixture));
    return r;
}

static void connect_port(LV2_Handle h, uint32_t port, void *data)
{
    struct restate *r = h;

    if (port == LV2_RESTATE_IN)
        r->in = data;
    else if (port == LV2_RESTATE_OUT)
        r->out = data;
    else if (port < LV2_RESTATE_PORTS)
        r->port[port] = data;
}

static void run(LV2_Handle h, uint32_t n)
{
    struct restate *r = h;
    uint32_t i;

    if (n == 0)
        return;
    for (i = LV2_RESTATE_GAIN; i < LV2_RESTATE_PORTS; i++)
    {
        const float v = *r->port[i];

        lv2_restate_fixture.port[i] = v;
        if (v == r->last[i])
            continue;
        r->last[i] = v;
        lv2_restate_fixture.taken[i]++;
        if (i == LV2_RESTATE_GAIN)
            r->gain = v;
    }
    lv2_restate_fixture.runs++;
    for (i = 0; i < n; i++)
        r->out[i] = r->in[i] * r->gain;
}

static void cleanup(LV2_Handle h)
{
    free(h);
}

static LV2_State_Status save(LV2_Handle h, LV2_State_Store_Function store, LV2_State_Handle sh, uint32_t flags,
                             const LV2_Feature *const *features)
{
    struct restate *r = h;
    const float gain = r->gain;

    (void)flags;
    (void)features;
    return store(sh, r->gain_key, &gain, sizeof(gain), r->atom_float, LV2_STATE_IS_POD | LV2_STATE_IS_PORTABLE);
}

static LV2_State_Status restore(LV2_Handle h, LV2_State_Retrieve_Function retrieve, LV2_State_Handle sh, uint32_t flags,
                                const LV2_Feature *const *features)
{
    struct restate *r = h;
    uint32_t type = 0, vflags = 0;
    size_t size = 0;
    const void *v = retrieve(sh, r->gain_key, &size, &type, &vflags);

    (void)flags;
    (void)features;
    if (v && type == r->atom_float && size == sizeof(float))
        r->gain = *(const float *)v;
    return LV2_STATE_SUCCESS;
}

static LV2_Worker_Status work(LV2_Handle h, LV2_Worker_Respond_Function respond, LV2_Worker_Respond_Handle rh, uint32_t size,
                              const void *data)
{
    (void)h;
    (void)respond;
    (void)rh;
    (void)size;
    (void)data;
    return LV2_WORKER_SUCCESS;
}

static const void *extension_data(const char *uri)
{
    static const LV2_State_Interface state = { save, restore };

    return !strcmp(uri, LV2_STATE__interface) ? &state : NULL;
}

static const void *live_extension_data(const char *uri)
{
    static const LV2_Worker_Interface worker = { work, NULL, NULL };

    return !strcmp(uri, LV2_WORKER__interface) ? &worker : extension_data(uri);
}

static const LV2_Descriptor RESTATE = {
    LV2_RESTATE_FIXTURE_URI, instantiate, connect_port, NULL, run, NULL, cleanup, extension_data
};
static const LV2_Descriptor LIVE = {
    LV2_RESTATE_FIXTURE_URI "#live", instantiate, connect_port, NULL, run, NULL, cleanup, live_extension_data
};

EXPORT const LV2_Descriptor *lv2_descriptor(uint32_t index)
{
    return index == 0 ? &RESTATE : index == 1 ? &LIVE : NULL;
}
