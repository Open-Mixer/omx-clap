// SPDX-License-Identifier: GPL-3.0-or-later
// Copyright (C) 2026 Pau Aliagas <linuxnow@gmail.com>
//
// The feature-probe test plugin (lv2_feature_probe.h): instantiate records what the host handed it and never refuses,
// so a host's feature options are measured from the plugin's side.

#include <stdlib.h>
#include <string.h>

#include <lv2/atom/atom.h>
#include <lv2/buf-size/buf-size.h>
#include <lv2/core/lv2.h>
#include <lv2/event/event.h>
#include <lv2/log/log.h>
#include <lv2/midi/midi.h>
#include <lv2/options/options.h>
#include <lv2/parameters/parameters.h>
#include <lv2/state/state.h>
#include <lv2/uri-map/uri-map.h>
#include <lv2/urid/urid.h>
#include <lv2/worker/worker.h>

#include "../../core/lv2_rtmempool.h"
#include "lv2_feature_probe.h"

// uri-map and event are deprecated upstream: the probe reads them as the plugins written to them do
LV2_DISABLE_DEPRECATION_WARNINGS

#define EXPORT __attribute__((visibility("default")))

EXPORT struct lv2_feature_probe lv2_feature_probe;

struct fp
{
    const float *in;
    float *out;
    const LV2_URID_Map *map;
};

static const struct
{
    const char *uri;
    uint32_t bit;
} g_known[] =
{
    { LV2_URID__map, LV2_FEATURE_PROBE_MAP },
    { LV2_URID__unmap, LV2_FEATURE_PROBE_UNMAP },
    { LV2_OPTIONS__options, LV2_FEATURE_PROBE_OPTIONS },
    { LV2_BUF_SIZE__boundedBlockLength, LV2_FEATURE_PROBE_BOUNDED },
    { LV2_WORKER__schedule, LV2_FEATURE_PROBE_WORKER },
    { LV2_STATE__loadDefaultState, LV2_FEATURE_PROBE_DEFAULT_STATE },
    { LV2_LOG__log, LV2_FEATURE_PROBE_LOG },
    { LV2_BUF_SIZE__fixedBlockLength, LV2_FEATURE_PROBE_FIXED },
    { LV2_BUF_SIZE__powerOf2BlockLength, LV2_FEATURE_PROBE_POW2 },
    { LV2_STATE__mapPath, LV2_FEATURE_PROBE_MAP_PATH },
    { LV2_STATE__freePath, LV2_FEATURE_PROBE_FREE_PATH },
    { LV2_STATE__makePath, LV2_FEATURE_PROBE_MAKE_PATH },
    { LV2_URI_MAP_URI, LV2_FEATURE_PROBE_URI_MAP },
    { LV2_EVENT_URI, LV2_FEATURE_PROBE_EVENT },
    { LV2_RTSAFE_MEMORY_POOL__Pool, LV2_FEATURE_PROBE_RTMEMPOOL },
    { LV2_RTSAFE_MEMORY_POOL_DEPRECATED_URI, LV2_FEATURE_PROBE_RTMEMPOOL_V1 },
    { LV2_RTSAFE_MEMORY_POOL_PREFIX "Pool", LV2_FEATURE_PROBE_RTMEMPOOL_SPELLED },
};

/* a pool of two 32-byte chunks through the current struct: created, a chunk taken atomically and given back, destroyed */
static int pool_round_trip(const LV2_RtMemPool_Pool *pool)
{
    LV2_RtMemPool_Handle h = NULL;
    void *chunk;

    if (!pool->create(&h, "probe", 32, 2, 4) || !h)
        return 0;
    chunk = pool->allocate_atomic(h);
    if (chunk)
    {
        memset(chunk, 0x5a, 32);
        pool->deallocate(h, chunk);
    }
    pool->destroy(h);
    return chunk != NULL;
}

/* the same through the deprecated struct, whose create takes the handle last */
static int pool_v1_round_trip(const LV2_RtMemPool_Pool_Deprecated *pool)
{
    LV2_RtMemPool_Handle h = NULL;
    void *chunk;

    if (!pool->create("probe-v1", 32, 2, 4, &h) || !h)
        return 0;
    chunk = pool->allocate_atomic(h);
    if (chunk)
    {
        memset(chunk, 0xa5, 32);
        pool->deallocate(h, chunk);
    }
    pool->destroy(h);
    return chunk != NULL;
}

static void *feature(const LV2_Feature *const *features, const char *uri)
{
    for (int i = 0; features && features[i]; i++)
        if (!strcmp(features[i]->URI, uri))
            return features[i]->data;
    return NULL;
}

static void read_options(struct lv2_feature_probe *p, const LV2_URID_Map *map, const LV2_Options_Option *o)
{
    const LV2_URID rate = map->map(map->handle, LV2_PARAMETERS__sampleRate);
    const LV2_URID min = map->map(map->handle, LV2_BUF_SIZE__minBlockLength);
    const LV2_URID max = map->map(map->handle, LV2_BUF_SIZE__maxBlockLength);
    const LV2_URID nominal = map->map(map->handle, LV2_BUF_SIZE__nominalBlockLength);

    for (; o && o->key; o++)
    {
        if (o->key == rate && o->size == sizeof(float))
            p->has_rate = 1, p->rate = *(const float *)o->value;
        else if (o->key == min && o->size == sizeof(int32_t))
            p->has_min = 1, p->min_block = *(const int32_t *)o->value;
        else if (o->key == max && o->size == sizeof(int32_t))
            p->has_max = 1, p->max_block = *(const int32_t *)o->value;
        else if (o->key == nominal && o->size == sizeof(int32_t))
            p->has_nominal = 1, p->nominal_block = *(const int32_t *)o->value;
    }
}

static LV2_Handle instantiate(const LV2_Descriptor *d, double rate, const char *path, const LV2_Feature *const *features)
{
    struct lv2_feature_probe *p = &lv2_feature_probe;
    const LV2_URID_Map *map = feature(features, LV2_URID__map);
    const LV2_URID_Unmap *unmap = feature(features, LV2_URID__unmap);
    const LV2_Log_Log *log = feature(features, LV2_LOG__log);
    const LV2_URI_Map_Feature *uri_map = feature(features, LV2_URI_MAP_URI);
    const LV2_Event_Feature *event = feature(features, LV2_EVENT_URI);
    const unsigned calls = p->instantiate_calls + 1u;

    (void)path;
    memset(p, 0, sizeof(*p));
    p->instantiate_calls = calls;
    strncpy(p->uri, d->URI, sizeof(p->uri) - 1);
    for (int i = 0; features && features[i]; i++)
    {
        uint32_t bit = LV2_FEATURE_PROBE_UNKNOWN;

        for (size_t k = 0; k < sizeof(g_known) / sizeof(g_known[0]); k++)
            if (!strcmp(features[i]->URI, g_known[k].uri))
                bit = g_known[k].bit;
        p->seen |= bit;
        if (i < 16)
            strncpy(p->order[i], features[i]->URI, sizeof(p->order[i]) - 1);
        p->n_features++;
    }
    if (map)
        read_options(p, map, feature(features, LV2_OPTIONS__options));
    if (map && unmap)
    {
        const char *back = unmap->unmap(unmap->handle, map->map(map->handle, "urn:openmixer:test:feature-probe#round"));

        p->unmap_round_trip = back && !strcmp(back, "urn:openmixer:test:feature-probe#round");
    }
    if (map)
        p->map_midi = map->map(map->handle, LV2_MIDI__MidiEvent);
    if (uri_map)
    {
        p->uri_map_event = uri_map->uri_to_id(uri_map->callback_data, LV2_EVENT_URI, LV2_MIDI__MidiEvent);
        p->uri_map_other = uri_map->uri_to_id(uri_map->callback_data, "urn:openmixer:test:feature-probe#map", LV2_MIDI__MidiEvent);
    }
    p->event_answers = -1;
    if (event)
        p->event_answers = (event->lv2_event_ref(event->callback_data, NULL) == 0)
                           + (event->lv2_event_unref(event->callback_data, NULL) == 0);
    p->log_answer = -1;
    if (log)
        p->log_answer = log->printf(log->handle, map ? map->map(map->handle, LV2_LOG__Note) : 0, LV2_FEATURE_PROBE_LINE,
                                    (int)rate);
    {
        const LV2_RtMemPool_Pool *pool = feature(features, LV2_RTSAFE_MEMORY_POOL__Pool);
        const LV2_RtMemPool_Pool_Deprecated *pool_v1 = feature(features, LV2_RTSAFE_MEMORY_POOL_DEPRECATED_URI);
        const LV2_RtMemPool_Pool *pool_spelled = feature(features, LV2_RTSAFE_MEMORY_POOL_PREFIX "Pool");

        p->pool_round_trip = pool ? pool_round_trip(pool) : -1;
        p->pool_v1_round_trip = pool_v1 ? pool_v1_round_trip(pool_v1) : -1;
        p->pool_spelled_round_trip = pool_spelled ? pool_round_trip(pool_spelled) : -1;
    }
    {
        struct fp *f = calloc(1, sizeof(struct fp));

        if (f)
            f->map = map;
        return f;
    }
}

static void connect_port(LV2_Handle h, uint32_t port, void *data)
{
    struct fp *f = h;

    if (port == 0)
        f->in = data;
    else if (port == 1)
        f->out = data;
}

static void run(LV2_Handle h, uint32_t n)
{
    struct fp *f = h;

    if (f->in && f->out)
        memmove(f->out, f->in, n * sizeof(float));
}

static void cleanup(LV2_Handle h)
{
    free(h);
}

static const LV2_Descriptor g_probe =
{
    LV2_FEATURE_PROBE_URI, instantiate, connect_port, NULL, run, NULL, cleanup, NULL
};

static const LV2_Descriptor g_needs_worker =
{
    LV2_FEATURE_PROBE_WORKER_URI, instantiate, connect_port, NULL, run, NULL, cleanup, NULL
};

static const LV2_Descriptor g_needs_rtmempool =
{
    LV2_FEATURE_PROBE_RTMEMPOOL_URI, instantiate, connect_port, NULL, run, NULL, cleanup, NULL
};

static const LV2_Descriptor g_needs_rtmempool_spelled =
{
    LV2_FEATURE_PROBE_RTMEMPOOL_SPELLED_URI, instantiate, connect_port, NULL, run, NULL, cleanup, NULL
};

/* options:interface of the twins that have it: a new block length told to the running instance, read as instantiate
 * reads it, and counted */
static uint32_t options_get(LV2_Handle h, LV2_Options_Option *options)
{
    (void)h;
    (void)options;
    return LV2_OPTIONS_ERR_UNKNOWN;
}

static uint32_t options_set(LV2_Handle h, const LV2_Options_Option *options)
{
    struct fp *f = h;

    lv2_feature_probe.options_set_calls++;
    if (f->map)
        read_options(&lv2_feature_probe, f->map, options);
    return LV2_OPTIONS_SUCCESS;
}

static const void *told_extension_data(const char *uri)
{
    static const LV2_Options_Interface options = { options_get, options_set };

    return !strcmp(uri, LV2_OPTIONS__interface) ? &options : NULL;
}

static const LV2_Descriptor g_needs_pow2 =
{
    LV2_FEATURE_PROBE_POW2_URI, instantiate, connect_port, NULL, run, NULL, cleanup, told_extension_data
};

static const LV2_Descriptor g_told =
{
    LV2_FEATURE_PROBE_TOLD_URI, instantiate, connect_port, NULL, run, NULL, cleanup, told_extension_data
};

EXPORT const LV2_Descriptor *lv2_descriptor(uint32_t index)
{
    return index == 0 ? &g_probe : index == 1 ? &g_needs_worker : index == 2 ? &g_needs_rtmempool
         : index == 3 ? &g_needs_rtmempool_spelled : index == 4 ? &g_needs_pow2 : index == 5 ? &g_told : NULL;
}

LV2_RESTORE_WARNINGS
