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
 * The held-note fixture: an instrument whose note goes on until its note off, and which LV2 activate silences, as an
 * instrument's activate does. Its output is constant while a note sounds, the gain port times the level, a value it keeps
 * in its state and offers as a patch:writable property, answering a patch:Get with it.
 *
 * It counts the calls the host makes, and those that break the LV2 specification's threading rule: restore() is in the
 * instantiation class, so nothing else of the instance may run beside it. The test can hold restore() where it is.
 *
 * #work has a worker. A program change asks it for a level, which the answer sets: a level asked for before a state must
 * not land after it. Every run asks for work that takes a moment, so a restore beside the worker is seen.
 *
 * #through has no audio port: the host passes the audio by it.
 *
 * #safe is #work with state:threadSafeRestore: its state may come beside run().
 */

#include <stdlib.h>
#include <string.h>
#include <time.h>

#include <lv2/atom/atom.h>
#include <lv2/atom/forge.h>
#include <lv2/atom/util.h>
#include <lv2/core/lv2.h>
#include <lv2/midi/midi.h>
#include <lv2/patch/patch.h>
#include <lv2/state/state.h>
#include <lv2/urid/urid.h>
#include <lv2/worker/worker.h>

#include "lv2_held_fixture.h"

#define EXPORT __attribute__((visibility("default")))

#define WORK_IDLE -1.0f                 /* a request that sets no level */

EXPORT struct lv2_held_fixture lv2_held_fixture;

struct held
{
    const LV2_Atom_Sequence *midi_in;
    LV2_Atom_Sequence *notify;
    float *out;
    const float *gain;
    float level;
    uint8_t down[128];                  // the keys that are down
    LV2_Atom_Forge forge;
    LV2_URID midi, level_key, atom_float, atom_object, atom_urid, patch_get, patch_set, patch_put, patch_property, patch_value, patch_body;
    const LV2_Worker_Schedule *schedule;        // #work's and #safe's
    _Atomic int busy;                   // the calls other than restore() that run now
};

/* any call but restore(): counted when restore() runs */
static void enter(struct held *h)
{
    atomic_fetch_add(&h->busy, 1);
    if (atomic_load(&lv2_held_fixture.restoring))
        atomic_fetch_add(&lv2_held_fixture.beside, 1);
}

static void leave(struct held *h)
{
    if (atomic_load(&lv2_held_fixture.restoring))
        atomic_fetch_add(&lv2_held_fixture.beside, 1);
    atomic_fetch_sub(&h->busy, 1);
}

static void moment(void)
{
    const struct timespec t = { 0, 1000000 };

    nanosleep(&t, NULL);
}

static LV2_Handle instantiate(const LV2_Descriptor *d, double rate, const char *path, const LV2_Feature *const *features)
{
    const LV2_Worker_Schedule *schedule = NULL;
    LV2_URID_Map *map = NULL;
    struct held *h;
    int i;

    (void)d;
    (void)rate;
    (void)path;
    for (i = 0; features && features[i]; i++)
        if (!strcmp(features[i]->URI, LV2_URID__map))
            map = features[i]->data;
        else if (!strcmp(features[i]->URI, LV2_WORKER__schedule))
            schedule = features[i]->data;
    h = map ? calloc(1, sizeof(*h)) : NULL;
    if (!h)
        return NULL;
    lv2_atom_forge_init(&h->forge, map);
    h->midi = map->map(map->handle, LV2_MIDI__MidiEvent);
    h->level_key = map->map(map->handle, LV2_HELD_FIXTURE_URI "#level");
    h->atom_float = map->map(map->handle, LV2_ATOM__Float);
    h->atom_object = map->map(map->handle, LV2_ATOM__Object);
    h->atom_urid = map->map(map->handle, LV2_ATOM__URID);
    h->patch_get = map->map(map->handle, LV2_PATCH__Get);
    h->patch_set = map->map(map->handle, LV2_PATCH__Set);
    h->patch_put = map->map(map->handle, LV2_PATCH__Put);
    h->patch_property = map->map(map->handle, LV2_PATCH__property);
    h->patch_value = map->map(map->handle, LV2_PATCH__value);
    h->patch_body = map->map(map->handle, LV2_PATCH__body);
    h->schedule = !strcmp(d->URI, LV2_HELD_FIXTURE_URI "#work") || !strcmp(d->URI, LV2_HELD_FIXTURE_URI "#safe") ? schedule : NULL;
    h->level = 1.0f;
    atomic_store(&lv2_held_fixture.activations, 0);
    atomic_store(&lv2_held_fixture.deactivations, 0);
    atomic_store(&lv2_held_fixture.restores, 0);
    atomic_store(&lv2_held_fixture.runs, 0);
    atomic_store(&lv2_held_fixture.connects, 0);
    atomic_store(&lv2_held_fixture.beside, 0);
    atomic_store(&lv2_held_fixture.restoring, 0);
    atomic_store(&lv2_held_fixture.answers, 0);
    atomic_store(&lv2_held_fixture.hold, 0);
    atomic_store(&lv2_held_fixture.hold_run, 0);
    return h;
}

static void connect_port(LV2_Handle handle, uint32_t port, void *data)
{
    struct held *h = handle;

    enter(h);
    atomic_fetch_add(&lv2_held_fixture.connects, 1);
    switch (port)
    {
    case LV2_HELD_MIDI_IN: h->midi_in = data; break;
    case LV2_HELD_NOTIFY: h->notify = data; break;
    case LV2_HELD_OUT: h->out = data; break;
    case LV2_HELD_GAIN: h->gain = data; break;
    default: break;
    }
    leave(h);
}

static void activate(LV2_Handle handle)
{
    struct held *h = handle;

    enter(h);
    atomic_fetch_add(&lv2_held_fixture.activations, 1);
    memset(h->down, 0, sizeof(h->down));
    leave(h);
}

static void deactivate(LV2_Handle handle)
{
    enter(handle);
    atomic_fetch_add(&lv2_held_fixture.deactivations, 1);
    leave(handle);
}

/* a patch:Set of the level taken, or a patch:Get answered with a patch:Put that holds it */
static void patch_message(struct held *h, const LV2_Atom_Object *o)
{
    const LV2_Atom *property = NULL, *value = NULL;
    LV2_Atom_Forge_Frame put, body;

    if (o->body.otype == h->patch_set)
    {
        lv2_atom_object_get(o, h->patch_property, &property, h->patch_value, &value, 0);
        if (property && property->type == h->atom_urid && ((const LV2_Atom_URID *)property)->body == h->level_key
            && value && value->type == h->atom_float)
            h->level = ((const LV2_Atom_Float *)value)->body;
    }
    else if (o->body.otype == h->patch_get)
    {
        lv2_atom_forge_frame_time(&h->forge, 0);
        lv2_atom_forge_object(&h->forge, &put, 0, h->patch_put);
        lv2_atom_forge_key(&h->forge, h->patch_body);
        lv2_atom_forge_object(&h->forge, &body, 0, 0);
        lv2_atom_forge_key(&h->forge, h->level_key);
        lv2_atom_forge_float(&h->forge, h->level);
        lv2_atom_forge_pop(&h->forge, &body);
        lv2_atom_forge_pop(&h->forge, &put);
    }
}

static void midi_message(struct held *h, const uint8_t *m, uint32_t size)
{
    float asked;

    if (size == 3 && (m[0] & 0xf0) == 0x90 && m[2])
        h->down[m[1] & 0x7f] = 1;
    else if (size == 3 && ((m[0] & 0xf0) == 0x80 || (m[0] & 0xf0) == 0x90))
        h->down[m[1] & 0x7f] = 0;
    else if (size == 2 && (m[0] & 0xf0) == 0xc0 && h->schedule)
    {
        asked = (float)m[1] / 100.0f;
        h->schedule->schedule_work(h->schedule->handle, sizeof(asked), &asked);
    }
}

static void run(LV2_Handle handle, uint32_t n)
{
    const float idle = WORK_IDLE;
    struct held *h = handle;
    LV2_Atom_Forge_Frame seq;
    uint32_t i, sounding = 0;

    enter(h);
    atomic_fetch_add(&lv2_held_fixture.runs, 1);
    while (atomic_load(&lv2_held_fixture.hold_run))
        moment();
    lv2_atom_forge_set_buffer(&h->forge, (uint8_t *)h->notify, h->notify->atom.size);
    lv2_atom_forge_sequence_head(&h->forge, &seq, 0);
    LV2_ATOM_SEQUENCE_FOREACH(h->midi_in, ev)
    {
        if (ev->body.type == h->midi)
            midi_message(h, LV2_ATOM_BODY_CONST(&ev->body), ev->body.size);
        else if (ev->body.type == h->atom_object)
            patch_message(h, (const LV2_Atom_Object *)&ev->body);
    }
    lv2_atom_forge_pop(&h->forge, &seq);
    if (h->schedule)
        h->schedule->schedule_work(h->schedule->handle, sizeof(idle), &idle);
    for (i = 0; i < sizeof(h->down); i++)
        sounding |= h->down[i];
    for (i = 0; h->out && i < n; i++)
        h->out[i] = sounding ? *h->gain * h->level : 0.0f;
    leave(h);
}

static void cleanup(LV2_Handle handle)
{
    free(handle);
}

static LV2_State_Status save(LV2_Handle handle, LV2_State_Store_Function store, LV2_State_Handle sh, uint32_t flags,
                             const LV2_Feature *const *features)
{
    struct held *h = handle;

    (void)flags;
    (void)features;
    return store(sh, h->level_key, &h->level, sizeof(h->level), h->atom_float, LV2_STATE_IS_POD | LV2_STATE_IS_PORTABLE);
}

static LV2_State_Status restore(LV2_Handle handle, LV2_State_Retrieve_Function retrieve, LV2_State_Handle sh, uint32_t flags,
                                const LV2_Feature *const *features)
{
    struct held *h = handle;
    uint32_t type = 0, vflags = 0;
    size_t size = 0;
    const void *v;

    (void)flags;
    (void)features;
    atomic_store(&lv2_held_fixture.restoring, 1);
    if (atomic_load(&h->busy))
        atomic_fetch_add(&lv2_held_fixture.beside, 1);
    do
        moment();
    while (atomic_load(&lv2_held_fixture.hold));
    v = retrieve(sh, h->level_key, &size, &type, &vflags);
    if (v && type == h->atom_float && size == sizeof(float))
        h->level = *(const float *)v;
    if (atomic_load(&h->busy))
        atomic_fetch_add(&lv2_held_fixture.beside, 1);
    atomic_fetch_add(&lv2_held_fixture.restores, 1);
    atomic_store(&lv2_held_fixture.restoring, 0);
    return LV2_STATE_SUCCESS;
}

static LV2_Worker_Status work(LV2_Handle handle, LV2_Worker_Respond_Function respond, LV2_Worker_Respond_Handle rh, uint32_t size,
                              const void *data)
{
    float asked;

    enter(handle);
    moment();
    memcpy(&asked, data, sizeof(asked));
    if (size == sizeof(asked) && asked != WORK_IDLE)
        respond(rh, size, data);
    leave(handle);
    return LV2_WORKER_SUCCESS;
}

static LV2_Worker_Status work_response(LV2_Handle handle, uint32_t size, const void *data)
{
    struct held *h = handle;

    enter(h);
    if (size == sizeof(h->level))
    {
        memcpy(&h->level, data, size);
        atomic_fetch_add(&lv2_held_fixture.answers, 1);
    }
    leave(h);
    return LV2_WORKER_SUCCESS;
}

static const void *extension_data(const char *uri)
{
    static const LV2_State_Interface state = { save, restore };

    return !strcmp(uri, LV2_STATE__interface) ? &state : NULL;
}

static const void *work_extension_data(const char *uri)
{
    static const LV2_Worker_Interface worker = { work, work_response, NULL };

    return !strcmp(uri, LV2_WORKER__interface) ? &worker : extension_data(uri);
}

static const LV2_Descriptor HELD = {
    LV2_HELD_FIXTURE_URI, instantiate, connect_port, activate, run, deactivate, cleanup, extension_data
};
static const LV2_Descriptor WORK = {
    LV2_HELD_FIXTURE_URI "#work", instantiate, connect_port, activate, run, deactivate, cleanup, work_extension_data
};
static const LV2_Descriptor THROUGH = {
    LV2_HELD_FIXTURE_URI "#through", instantiate, connect_port, activate, run, deactivate, cleanup, extension_data
};
static const LV2_Descriptor SAFE = {
    LV2_HELD_FIXTURE_URI "#safe", instantiate, connect_port, activate, run, deactivate, cleanup, work_extension_data
};

EXPORT const LV2_Descriptor *lv2_descriptor(uint32_t index)
{
    return index == 0 ? &HELD : index == 1 ? &WORK : index == 2 ? &THROUGH : index == 3 ? &SAFE : NULL;
}
