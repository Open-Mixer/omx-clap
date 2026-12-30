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
************************************************************************************************************************
*
* The LV2 to CLAP shim of libomx-clap-lv2 (see omx-clap/lv2.h): the entry and the factory of a bundle, and a
* clap_plugin_t over one lv2/core instance. Everything LV2 is lv2/core's; this unit maps it.
*
*   create_plugin   the URI found in THIS bundle, its ports and required features read, refused before any binary is
*                   opened: NULL, and the verdict's code on the host's clap.log
*   init            the binary opened, the instance made, the parameter table built; no LV2 instance yet
*   activate        lv2/core's activate: instantiate on the first one or a rate change, the default state, LV2
*                   activate, the worker; the latency the port last read is the one latency.get answers from here on
*   reset           the worker joined, LV2 deactivate, the rings emptied, LV2 activate, the worker again; libomx-clap
*                   calls it from the bypass-off verb on the control thread, never from process()
*   process         the host's input copied into the instance's own buffers, worker responses drained, the parameter
*                   events written into the control ports, run, end_run, the flush-to-zero bits, the output copied out
*   state.load      and a preset: an active plugin takes the state between two blocks, or beside run() where it declares
*                   state:threadSafeRestore, with no LV2 deactivate and no restart, so a note that sounds goes on; a
*                   block that comes meanwhile does not reach it, and what it brought plays in the next (process_held_out)
*   deactivate      the worker stopped and joined, LV2 deactivate
*
* Parameters. The clap_id of a control parameter is its port index. An input control port is a parameter; the plugin's
* own bypass is one flagged IS_BYPASS and held at its processing value, never written; every other output control port
* is a read-only parameter whose value is what the last process() read. A numeric patch:writable property is a
* parameter too, its clap_id its port count plus its index in the order of the properties' URIs, so the two never collide. A parameter
* write is block-rate: every CLAP_EVENT_PARAM_VALUE of a process() call lands before that call's run(), whatever its
* time. A patch:Set or patch:Put the plugin emits is an output CLAP_EVENT_PARAM_VALUE of that call, at time 0.
*
* CV. Each lv2:CVPort is a mono CLAP audio port, not main, named by its lv2:name: the CV inputs after the side chains, the
* CV outputs after the main output. Every frame is copied both ways, so a CV signal reaches the plugin as it reaches an
* audio port; an input the host hands no buffer reads silence. docs/lv2-compatibility.md says why not parameter
* modulation.
*
* MIDI. An LV2 MIDI input is one clap.note-ports input, dialects MIDI (preferred) and CLAP, and MIDI MPE (then preferred)
* when the port declares the MPE port property (docs/note-dialects.md); an LV2 MIDI output one output, dialect MIDI. Each CLAP_EVENT_MIDI and CLAP_EVENT_MIDI_SYSEX of a process() call is written into the input before
* that call's run(), at its frame, as a midi:MidiEvent of the message's length: a channel program change or channel
* pressure carries two bytes, every other channel message three, a system message the length its status says, a sysex its
* own bytes. A CLAP note on or off is the MIDI note on or off of its channel and key, a choke a note off of velocity 0; one
* with a wildcard key or channel names no MIDI message and is not taken. When the input also takes time:Position, the
* transport's object comes first, at frame 0 (lv2/core). Each midi:MidiEvent the plugin wrote is a CLAP_EVENT_MIDI
* (a message of up to three bytes, the rest zero) or a CLAP_EVENT_MIDI_SYSEX (a sysex), at its frame; a frame past the
* block is held at its last frame, and a message of more than three bytes that is not a sysex is not passed on.
*
* Latency. latency.get answers the figure taken at the last activate. A different reading is held: only once it has
* read unchanged for latency_hold_ms of blocks does the shim call host->request_restart, and the restart's activate
* takes it. A value that moves and comes back inside the hold costs nothing. That restart is CLAP's only: its deactivate
* leaves the LV2 instance active and its activate keeps it, with no LV2 deactivate or activate between, unless the rate,
* the block lengths or a state the running plugin could not take ask for the full activate.
*
* The entry. CLAP's get_factory names no entry, so each loaded bundle takes one of OMX_CLAP_LV2_BUNDLES slots, each with
* a get_factory of its own.
*
************************************************************************************************************************
*/


/*
************************************************************************************************************************
*           INCLUDE FILES
************************************************************************************************************************
*/

#include <math.h>
#include <stdatomic.h>
#include <stddef.h>
#include <assert.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>

#include <clap/clap.h>
#include <clap/ext/preset-load.h>
#include <clap/ext/state.h>
#include <clap/factory/preset-discovery.h>
#include <clap/ext/note-ports.h>

#include <omx-contract/check.h>
#include <plugin-hostd-protocol/numbers.h>

#include <omx-clap/host_limits.h>
#include <omx-clap/hosted_stage_limits.h>
#include "lv2_core.h"
#include <omx-clap/midi.h>
#include <omx-clap/abi_guard.h>
#include <omx-clap/lv2.h>
#include <omx-clap/ext.h>
// the contract's canonical serialisation and fingerprint, the library's own (internal, header-only); the face uses a few
#pragma GCC diagnostic push
#pragma GCC diagnostic ignored "-Wunused-function"
#include "param_contract.h"
#pragma GCC diagnostic pop

// an adapter's auxiliary port is one CLAP auxiliary port: the adapter admits exactly what the core's limits admit
// (LV2_CORE_AUX_PORTS and OMX_HOSTED_STAGE_PORT_CHANNELS are the core's own numbers)

/*
************************************************************************************************************************
*           LOCAL DEFINES
************************************************************************************************************************
*/

// how many bundles may be loaded at once: one entry slot each
#define OMX_CLAP_LV2_BUNDLES            64u

#define SHIM_OF(plugin)                 ((struct shim *)(plugin)->plugin_data)


/*
************************************************************************************************************************
*           LOCAL DATA TYPES
************************************************************************************************************************
*/

/** One loaded bundle's entry and factory.
 * @invariant `slot-holds-its-list`: a slot in use has its bundle and room for each of its plugins, and lists at most all of
 * them; a free one has nothing. */
struct slot
{
    clap_plugin_entry_t entry;
    clap_plugin_factory_t factory;
    clap_preset_discovery_factory_t presets;    ///< the bundle's pset:Preset, through one provider
    omx_clap_resource_hints_factory_t hints;    ///< org.openmixer.resource-hints-factory.draft/0: each plugin's TTL hints
    struct lv2_bundle *bundle;
    unsigned refs;
    clap_plugin_descriptor_t *descs;    ///< room for every plugin of the bundle, filled in the order they are listed
    _Atomic uint32_t listed;            ///< how many of them the factory presents (slot_list), any thread reads it
};

/* one CLAP plugin over one LV2 instance */
struct shim
{
    clap_plugin_t plugin;
    clap_plugin_descriptor_t desc;
    char *name;
    const clap_host_t *host;
    const clap_host_log_t *host_log;
    const clap_host_thread_check_t *host_thread;
    bool properties_granted;        // the host's clap.event-registry answered org.openmixer.properties at init
    uint16_t properties_space;      // the space id it answered, the space of an OMX_CLAP_EVENT_PROPERTY_SET
    struct lv2_plugin *lv2;
    struct lv2_instance *in;
    int32_t *control_of_port;           // port index -> control index, -1 for a port that is not a control
    int active, processing;
    int broken;                         // a reset whose worker could not start again: process() fails until activate
    uint32_t max_frames;
    // bufsz:fixedBlockLength declared at this activation: a process() of another frame count is refused, never run
    int fixed_block;
    _Atomic uint32_t fixed_refused;
    uint32_t fixed_refused_logged;
    double rate;

    // latency: the figure latency.get answers, and a different one being held
    uint32_t latency_active;
    uint32_t latency_pending;
    uint64_t latency_held_frames;
    uint64_t latency_hold_frames;
    int restart_requested;
    int lv2_kept;                       // deactivated for that restart with the LV2 instance left active
    int ran;                            // a block has run since the last LV2 activate or reset

    // the counters as the main thread last logged them
    struct lv2_counters logged;
    _Atomic uint32_t counters_moved;

    // the events of the process() under way, for the write before run(), and the block's length and output
    const clap_input_events_t *events;
    const clap_output_events_t *out_events;
    uint32_t frames;

    // org.openmixer.param-contract/1, made at init from the TTL: one entry per parameter in clap.params' order, and the
    // fingerprint; contracted 0 when a symbol does not fit the contract (the face then offers none)
    omx_clap_param_contract_entry_t *contract;
    uint32_t n_contract;
    char fingerprint[65];
    int contracted;

    // every channel of every audio and CV port has an lv2:symbol a host can name its port by (port_symbols_usable)
    int port_symbols;
};


/*
************************************************************************************************************************
*           LOCAL GLOBAL VARIABLES
************************************************************************************************************************
*/

static struct slot g_slots[OMX_CLAP_LV2_BUNDLES];
static uint32_t g_latency_hold_ms;
static int g_configured;

// the code of the last refusal of create_plugin, init or activate on this thread, "" after one that did not refuse
static __thread char g_last_refusal[OMX_CLAP_LV2_WHY_MAX];
_Static_assert(OMX_CLAP_LV2_DETAIL_MAX >= LV2_CORE_MISSING_MAX, "a refusal's detail holds every missing feature lv2/core names");
// what that refusal names beyond its code (omx_clap_lv2_last_refusal_detail), "" when it names nothing
static __thread char g_last_refusal_detail[OMX_CLAP_LV2_DETAIL_MAX];

static const char *const g_features[] = { CLAP_PLUGIN_FEATURE_AUDIO_EFFECT, NULL };
// an lv2:InstrumentPlugin's (lv2_bundle_instrument): a host takes it as a synth, a chain as a source (docs/chain.md)
static const char *const g_features_instrument[] = { CLAP_PLUGIN_FEATURE_INSTRUMENT, NULL };


/*
************************************************************************************************************************
*           GLOBAL VARIABLES
************************************************************************************************************************
*/

const char *const omx_clap_lv2_provided[] = LV2_CORE_PROVIDED_INIT;


/*
************************************************************************************************************************
*           LOCAL FUNCTIONS: THE HOST
************************************************************************************************************************
*/

static void why_set(char why[OMX_CLAP_LV2_WHY_MAX], const char *code)
{
    if (why)
        snprintf(why, OMX_CLAP_LV2_WHY_MAX, "%s", code);
}

/* a line on the host's clap.log, when it offers one */
static void host_log(const clap_host_t *host, clap_log_severity severity, const char *msg)
{
    const clap_host_log_t *log = host && host->get_extension ? host->get_extension(host, CLAP_EXT_LOG) : NULL;

    if (log && log->log)
        log->log(host, severity, msg);
}

/* a refusal of create_plugin, init or activate that names something beyond its code (`detail`, "" for nothing): the
 * code and the detail on the host's clap.log, one line, and kept for omx_clap_lv2_last_refusal and
 * omx_clap_lv2_last_refusal_detail */
static void refuse_naming(const clap_host_t *host, const char *code, const char *detail)
{
    char line[OMX_CLAP_LV2_WHY_MAX + OMX_CLAP_LV2_DETAIL_MAX];

    why_set(g_last_refusal, code);
    snprintf(g_last_refusal_detail, sizeof(g_last_refusal_detail), "%s", detail);
    snprintf(line, sizeof(line), "%s%s%s", code, detail[0] ? " " : "", detail);
    host_log(host, CLAP_LOG_ERROR, line);
}

/* a refusal of create_plugin, init or activate: the code on the host's clap.log, and kept for omx_clap_lv2_last_refusal */
static void refuse(const clap_host_t *host, const char *code)
{
    refuse_naming(host, code, "");
}

/* the host's audio role, by its own predicate: lv2/core classifies map, log and schedule_work by it */
static int shim_is_audio(void *ctx)
{
    const struct shim *s = ctx;

    return s->host_thread->is_audio_thread(s->host) ? 1 : 0;
}


/*
************************************************************************************************************************
*           LOCAL FUNCTIONS: clap.params
************************************************************************************************************************
*/

static int32_t control_of_id(const struct shim *s, clap_id id)
{
    return id < s->lv2->n_ports ? s->control_of_port[id] : -1;
}

/* the patch parameter of a clap_id, or -1: the ids above the port indices, one per numeric patch:writable property */
static int32_t patch_of_id(const struct shim *s, clap_id id)
{
    uint32_t j;

    for (j = 0; j < s->lv2->n_patches; j++)
        if (s->lv2->patches[j].id == id)
            return (int32_t)j;
    return -1;
}

/* the control parameters first, then the patch parameters, in the order the parameter list reads them */
static uint32_t params_count(const clap_plugin_t *plugin)
{
    return SHIM_OF(plugin)->lv2->n_controls + SHIM_OF(plugin)->lv2->n_patches;
}

static void patch_info(const struct lv2_patch *pp, clap_param_info_t *info)
{
    memset(info, 0, sizeof(*info));
    info->id = pp->id;
    snprintf(info->name, sizeof(info->name), "%s", pp->name);
    info->min_value = pp->min;
    info->max_value = pp->max;
    info->default_value = pp->def;
    info->flags = CLAP_PARAM_IS_AUTOMATABLE;
    if (pp->props & (LV2_PROP_INTEGER | LV2_PROP_TOGGLED))
        info->flags |= CLAP_PARAM_IS_STEPPED;
    if (pp->order.group)
        snprintf(info->module, sizeof(info->module), "%s", pp->order.group);     // the page: the standard pages group by it
}

static bool params_get_info(const clap_plugin_t *plugin, uint32_t index, clap_param_info_t *info)
{
    const struct shim *s = SHIM_OF(plugin);
    const struct lv2_control *c;
    float min, max, def;
    uint32_t at;

    if (index >= s->lv2->n_controls + s->lv2->n_patches)
        return false;
    at = s->lv2->param_list[index];     // the parameter listed at `index` (lv2_param_order.h)
    if (at >= s->lv2->n_controls)
    {
        patch_info(&s->lv2->patches[at - s->lv2->n_controls], info);
        return true;
    }
    c = &s->lv2->controls[at];
    memset(info, 0, sizeof(*info));
    if (c->order.group)
        snprintf(info->module, sizeof(info->module), "%s", c->order.group);     // the page, as a patch parameter's
    info->id = c->port;
    snprintf(info->name, sizeof(info->name), "%s", c->name);
    // the port's own domain: an lv2:sampleRate port's declared fractions times the instance's rate, so the value the
    // parameter carries is the value the plugin reads (Hz), as state and presets carry it
    lv2_instance_control_range(s->in, at, &min, &max, &def);
    info->min_value = min;
    info->max_value = max;
    info->default_value = def;
    switch (c->kind)
    {
    case LV2_CONTROL_BYPASS:
        info->flags = CLAP_PARAM_IS_BYPASS | CLAP_PARAM_IS_STEPPED;
        info->min_value = 0.0;
        info->max_value = 1.0;
        break;
    case LV2_CONTROL_OUTPUT:
        info->flags = CLAP_PARAM_IS_READONLY;
        break;
    case LV2_CONTROL_INPUT:
        info->flags = CLAP_PARAM_IS_AUTOMATABLE;
        if (c->props & (LV2_PROP_INTEGER | LV2_PROP_TOGGLED | LV2_PROP_ENUMERATION | LV2_PROP_TRIGGER))
            info->flags |= CLAP_PARAM_IS_STEPPED;
        if ((c->props & LV2_PROP_ENUMERATION) && (c->props & LV2_PROP_ENUM_COMPLETE))
            info->flags |= CLAP_PARAM_IS_ENUM;
        if (c->props & LV2_PROP_NOT_ON_GUI)
            info->flags |= CLAP_PARAM_IS_HIDDEN;
        if (c->props & LV2_PROP_TOGGLED)
        {
            info->min_value = 0.0;
            info->max_value = 1.0;
        }
        break;
    }
    return true;
}

/** clap.params get_value: what the control holds, and what the plugin says of a property, once it has answered for the
 * last load.
 * PRE: plugin is one of this factory and value is not NULL; the main thread.
 * POST: true with *value, or false for an id the plugin does not have. */
static bool params_get_value(const clap_plugin_t *plugin, clap_id id, double *value)
{
    const struct shim *s = SHIM_OF(plugin);
    const int32_t k = control_of_id(s, id), j = k < 0 ? patch_of_id(s, id) : -1;

    OMXC_PRE(plugin != NULL && value != NULL);
    if (j >= 0)
        lv2_instance_restored_wait(s->in);
    if (k >= 0 || j >= 0)
        *value = k >= 0 ? lv2_instance_control_get(s->in, (uint32_t)k) : lv2_instance_patch_get(s->in, (uint32_t)j);
    OMXC_POST(k < 0 || j < 0);
    return k >= 0 || j >= 0;
}

/** The text of a value: the label of its scale point where the control has one, else the number.
 * PRE: the plugin is an LV2 one of this library, and out holds size bytes.
 * POST: true: out is a text of fewer than size bytes. */
static bool params_value_to_text(const clap_plugin_t *plugin, clap_id id, double value, char *out, uint32_t size)
{
    const struct shim *s;
    const struct lv2_control *c;
    int32_t k;
    uint32_t i;

    OMXC_PRE(plugin != NULL && (out != NULL || size == 0));
    s = SHIM_OF(plugin);
    k = control_of_id(s, id);
    if (size == 0 || (k < 0 && patch_of_id(s, id) < 0))
        return false;
    c = k < 0 ? NULL : &s->lv2->controls[k];
    for (i = 0; c && i < c->n_points; i++)
    {
        if ((double)c->points[i].value == value)
        {
            snprintf(out, size, "%s", c->points[i].label);
            return true;
        }
    }
    (void)phd_number_print(out, size, "%g", value);
    OMXC_POST(memchr(out, '\0', size) != NULL);
    return true;
}

/** The value of a text: the scale point of that label where the control has one, else the number the text starts with.
 * PRE: the plugin is an LV2 one of this library, and value is not NULL.
 * POST: none: false is a text that starts with no number, or an unknown parameter. */
static bool params_text_to_value(const clap_plugin_t *plugin, clap_id id, const char *text, double *value)
{
    const struct shim *s;
    const struct lv2_control *c;
    int32_t k;
    char *end;
    uint32_t i;

    OMXC_PRE(plugin != NULL && value != NULL);
    s = SHIM_OF(plugin);
    k = control_of_id(s, id);
    if (!text || (k < 0 && patch_of_id(s, id) < 0))
        return false;
    c = k < 0 ? NULL : &s->lv2->controls[k];
    for (i = 0; c && i < c->n_points; i++)
    {
        if (strcmp(c->points[i].label, text) == 0)
        {
            *value = c->points[i].value;
            return true;
        }
    }
    *value = phd_number_read(text, &end);
    return end != text;
}

/* whether `text`, `size` bytes with its NUL, is UTF-8 */
static bool utf8_valid(const char *text, uint32_t size)
{
    const unsigned char *u = (const unsigned char *)text;
    uint32_t i = 0, k, more;

    while (i + 1u < size)
    {
        if (u[i] < 0x80u)
        {
            i++;
            continue;
        }
        more = (u[i] & 0xE0u) == 0xC0u ? 1u : (u[i] & 0xF0u) == 0xE0u ? 2u : (u[i] & 0xF8u) == 0xF0u ? 3u : 0u;
        if (!more || i + more >= size || (more == 1u && u[i] < 0xC2u))
            return false;
        for (k = 1; k <= more; k++)
            if ((u[i + k] & 0xC0u) != 0x80u)
                return false;
        i += more + 1u;
    }
    return true;
}

/* an OMX_CLAP_EVENT_PROPERTY_SET into the text property it names, through the core's text slot, which the next block's
 * patch:Message input forges into a patch:Set with no allocation (§9.3). A value of the wrong size, not NUL-terminated,
 * not UTF-8, or a path that is not absolute, is ignored (§9.2); so is a set the slot cannot take before its block. */
static void apply_property(struct shim *s, const omx_clap_event_property_t *e)
{
    char why[LV2_CORE_WHY_MAX];
    uint32_t j;

    if (e->header.size != sizeof(*e) || !e->value || e->size < 1u || e->size > OMX_CLAP_PROPERTY_VALUE_MAX ||
        e->value[e->size - 1u] != '\0' || !utf8_valid(e->value, e->size))
        return;
    for (j = 0; j < s->lv2->n_texts && s->lv2->texts[j].id != e->property_id; j++)
        ;
    if (j == s->lv2->n_texts || (s->lv2->texts[j].is_path && e->value[0] != '/'))
        return;
    (void)lv2_instance_text_set(s->in, j, e->value, why);
}

/** Every CLAP_EVENT_PARAM_VALUE of the list into the control or patch parameter it names, and every property set into its
 * text property; any other event is not taken.
 * PRE: s != NULL with an instance; `held` says the block or flush under way was held out (lv2_instance_block_enter).
 * POST: every such value is written, or waits for the next block that is let in. */
static void apply_events(struct shim *s, const clap_input_events_t *events, int held)
{
    const uint32_t n = events ? events->size(events) : 0;
    uint32_t i;

    OMXC_RT_PRE(s != NULL && s->in != NULL);
    for (i = 0; i < n; i++)
    {
        const clap_event_header_t *h = events->get(events, i);
        const clap_event_param_value_t *e;
        int32_t k, j;

        if (h && s->properties_granted && h->space_id == s->properties_space && h->type == OMX_CLAP_EVENT_PROPERTY_SET)
        {
            apply_property(s, (const omx_clap_event_property_t *)h);
            continue;
        }
        if (!h || h->space_id != CLAP_CORE_EVENT_SPACE_ID || h->type != CLAP_EVENT_PARAM_VALUE)
            continue;
        e = (const clap_event_param_value_t *)h;
        k = control_of_id(s, e->param_id);
        j = k < 0 ? patch_of_id(s, e->param_id) : -1;
        if (k >= 0 && held)
            lv2_instance_control_hold(s->in, (uint32_t)k, (float)e->value);
        else if (k >= 0)
            lv2_instance_control_set(s->in, (uint32_t)k, (float)e->value);
        else if (j >= 0)
            lv2_instance_patch_write(s->in, (uint32_t)j, (float)e->value);
    }
    OMXC_RT_POST(i == n);
}

/* pprops:trigger: a trigger is set for one block, then back at its default before the next; the host reads it back
 * through a CLAP_EVENT_PARAM_VALUE at the block's last frame */
static void triggers_reset(struct shim *s, const clap_output_events_t *out)
{
    for (uint32_t k = 0; k < s->lv2->n_controls; k++)
    {
        const struct lv2_control *c = &s->lv2->controls[k];
        clap_event_param_value_t e;
        float min, max, def;

        if (c->kind != LV2_CONTROL_INPUT || !(c->props & LV2_PROP_TRIGGER))
            continue;
        lv2_instance_control_range(s->in, k, &min, &max, &def);
        if (lv2_instance_control_get(s->in, k) == def)
            continue;
        lv2_instance_control_set(s->in, k, def);
        if (!out)
            continue;
        memset(&e, 0, sizeof(e));
        e.header.size = sizeof(e);
        e.header.time = s->frames ? s->frames - 1u : 0u;
        e.header.space_id = CLAP_CORE_EVENT_SPACE_ID;
        e.header.type = CLAP_EVENT_PARAM_VALUE;
        e.param_id = c->port;
        e.value = (double)def;
        out->try_push(out, &e.header);
    }
}

/* every patch:Set or patch:Put the last run's output carried, as a CLAP_EVENT_PARAM_VALUE at time 0 */
static void emit_patch_changes(struct shim *s, const clap_output_events_t *out)
{
    uint32_t j;

    for (j = 0; out && j < s->lv2->n_patches; j++)
    {
        clap_event_param_value_t e;
        float v;

        if (!lv2_instance_patch_changed(s->in, j, &v))
            continue;
        memset(&e, 0, sizeof(e));
        e.header.size = sizeof(e);
        e.header.time = 0;
        e.header.space_id = CLAP_CORE_EVENT_SPACE_ID;
        e.header.type = CLAP_EVENT_PARAM_VALUE;
        e.param_id = s->lv2->patches[j].id;
        e.value = (double)v;
        out->try_push(out, &e.header);
    }
}

/** clap.params' flush: on the audio thread when the plugin is active, where a state may be given to the plugin meanwhile, on
 * the main thread when it is not.
 * PRE: `plugin` is this shim's, and no process() call is under way.
 * POST: every value of the list is written, or waits for the next block. */
static void params_flush(const clap_plugin_t *plugin, const clap_input_events_t *in, const clap_output_events_t *out)
{
    struct shim *s = SHIM_OF(plugin);
    int entered;

    (void)out;
    OMXC_RT_PRE(s->in != NULL);
    entered = s->active && lv2_instance_block_enter(s->in);
    apply_events(s, in, s->active && !entered);
    if (entered)
        lv2_instance_block_leave(s->in);
    OMXC_RT_POST(!entered || s->active);
}

static const clap_plugin_params_t g_params =
{
    params_count, params_get_info, params_get_value, params_value_to_text, params_text_to_value, params_flush
};


/*
************************************************************************************************************************
*           LOCAL FUNCTIONS: clap.latency, clap.audio-ports
************************************************************************************************************************
*/

static uint32_t latency_get(const clap_plugin_t *plugin)
{
    // a pass-through plugin adds no latency to the audio it does not touch: its own latency applies to its MIDI alone
    return SHIM_OF(plugin)->lv2->passthrough ? 0u : SHIM_OF(plugin)->latency_active;
}

static const clap_plugin_latency_t g_latency = { latency_get };

/* the inputs before the auxiliary and the CV inputs: the main one, none for a source (an instrument or a generator) */
static uint32_t main_inputs(const struct lv2_plugin *l)
{
    return l->in_legs || l->passthrough ? 1u : 0u;
}

/* the width of a main port as the host sees it: a pass-through tool carries the strip's audio on both, its input's
 * width, or the strip's stereo pair when it has no audio of its own */
static uint32_t shim_main_width(const struct lv2_plugin *l, bool is_input)
{
    if (l->passthrough)
        return l->in_legs ? l->in_legs : 2u;
    return is_input ? l->main_in.n : l->main_out.n;
}

/* the CLAP port type of an adapter's port kind; NULL for one CLAP has no name for */
static const char *port_type_of(uint32_t kind)
{
    switch (kind)
    {
    case LV2_PORT_MONO:
        return CLAP_PORT_MONO;
    case LV2_PORT_STEREO:
        return CLAP_PORT_STEREO;
    case LV2_PORT_SURROUND:
        return CLAP_PORT_SURROUND;
    case LV2_PORT_AMBISONIC:
        return CLAP_PORT_AMBISONIC;
    default:
        return NULL;
    }
}

/* the main port each side (none in for a source), then its auxiliary ports (lv2/core's description: side chains, other
 * port groups, ungrouped ports outside the main one), then one mono port per CV port */
static uint32_t ports_count(const clap_plugin_t *plugin, bool is_input)
{
    const struct lv2_plugin *l = SHIM_OF(plugin)->lv2;

    return is_input ? main_inputs(l) + l->n_aux_in + l->n_cv_in : 1u + l->n_aux_out + l->n_cv_out;
}

static bool ports_get(const clap_plugin_t *plugin, uint32_t index, bool is_input, clap_audio_port_info_t *info)
{
    const struct shim *s = SHIM_OF(plugin);
    const struct lv2_plugin *l = s->lv2;
    const uint32_t n_aux = is_input ? l->n_aux_in : l->n_aux_out;

    if (index >= ports_count(plugin, is_input))
        return false;
    memset(info, 0, sizeof(*info));
    info->id = index;
    if (is_input)
        index += 1u - main_inputs(l);     // a source's first input is an auxiliary or a CV input
    if (index == 0)
    {
        const uint32_t width = shim_main_width(l, is_input);

        // a pass-through plugin's main pair is the host's placement, said in the port's own name
        snprintf(info->name, sizeof(info->name), "%s%s", is_input ? "in" : "out", l->passthrough ? " (passthrough: host)" : "");
        info->flags = CLAP_AUDIO_PORT_IS_MAIN;
        info->channel_count = width;
        info->port_type = l->passthrough ? (width == 2 ? CLAP_PORT_STEREO : CLAP_PORT_MONO)
                                         : port_type_of((is_input ? &l->main_in : &l->main_out)->kind);
    }
    else if (index - 1 < n_aux)
    {
        const struct lv2_audio_port *a = is_input ? &l->aux_in[index - 1] : &l->aux_out[index - 1];

        snprintf(info->name, sizeof(info->name), "%s", a->name);
        info->channel_count = a->n;
        info->port_type = port_type_of(a->kind);
    }
    else
    {
        const uint32_t k = index - 1 - n_aux;

        snprintf(info->name, sizeof(info->name), "%s", is_input ? l->cv_in_name[k] : l->cv_out_name[k]);
        info->channel_count = 1;
        info->port_type = CLAP_PORT_MONO;
    }
    info->in_place_pair = CLAP_INVALID_ID;
    return true;
}

static const clap_plugin_audio_ports_t g_audio_ports = { ports_count, ports_get };

/* the adapter's port behind CLAP audio port `index` of a side, as ports_get counts them: NULL for a pass-through main
 * pair (the host's placement, mono or stereo), a CV port or an index past the ports */
static const struct lv2_audio_port *audio_port_at(const struct lv2_plugin *l, bool is_input, uint32_t index)
{
    const uint32_t n_aux = is_input ? l->n_aux_in : l->n_aux_out;

    if (is_input)
        index += 1u - main_inputs(l);
    if (index == 0)
        return l->passthrough ? NULL : (is_input ? &l->main_in : &l->main_out);
    return index - 1 < n_aux ? (is_input ? &l->aux_in[index - 1] : &l->aux_out[index - 1]) : NULL;
}

/* the lv2:symbol behind `channel` of CLAP audio port `index` of a side, as ports_get counts them: an audio port's
 * channel is one LV2 port and a CV port is its own; NULL for a pass-through main pair (the host's placement, no port of
 * the plugin's), a channel past the port's width or an index past the ports */
static const char *port_symbol_at(const struct lv2_plugin *l, bool is_input, uint32_t index, uint32_t channel)
{
    const struct lv2_audio_port *a = audio_port_at(l, is_input, index);
    const uint32_t n_aux = is_input ? l->n_aux_in : l->n_aux_out, n_cv = is_input ? l->n_cv_in : l->n_cv_out;

    if (a)
        return channel < a->n ? l->port_symbol[a->port[channel]] : NULL;
    if (is_input)
        index += 1u - main_inputs(l);
    if (index < 1u + n_aux || index - 1u - n_aux >= n_cv || channel)
        return NULL;
    return l->port_symbol[(is_input ? l->cv_in : l->cv_out)[index - 1u - n_aux]];
}

/** @brief Whether a host can name a port of its own by this symbol as it is.
 * PRE: none (NULL is no symbol).
 * POST: 1 when it is an LV2 symbol's letters, digits and underscores, at least one and fewer than
 * OMX_CLAP_LV2_PORT_SYMBOL_SIZE; 0 otherwise. */
static int symbol_fits(const char *symbol)
{
    const size_t n = symbol ? strlen(symbol) : 0;
    const int fits = n && n < OMX_CLAP_LV2_PORT_SYMBOL_SIZE
                     && strspn(symbol, "ABCDEFGHIJKLMNOPQRSTUVWXYZabcdefghijklmnopqrstuvwxyz0123456789_") == n;

    OMXC_POST(!fits || (symbol[0] != '\0' && !strpbrk(symbol, ":/ ")));
    return fits;
}

/** @brief Whether a host can give an audio port of its own this symbol.
 * PRE: none (NULL is no symbol).
 * POST: 1 when it fits (symbol_fits) and is neither of the names the host's own note ports take when they have no
 * symbol; 0 otherwise. */
static int port_symbol_ok(const char *symbol)
{
    const int ok = symbol_fits(symbol) && strcmp(symbol, "midi_in") != 0 && strcmp(symbol, "midi_out") != 0;

    OMXC_POST(!ok || strlen(symbol) < OMX_CLAP_LV2_PORT_SYMBOL_SIZE);
    return ok;
}

/** @brief Whether `symbol` has the form of a name a host counts its audio ports by, in_1 or aux_out_1_2: such a port may
 * be there, or come later (a chain's head takes out_<n> for a wider member), whatever the plugin's own ports are named.
 * PRE: `symbol` is a text.
 * POST: 1 only when it is one of the four words with digits and underscores after it, so its last byte is one of those;
 * 0 otherwise. */
static int symbol_is_counted(const char *symbol)
{
    static const char *const prefix[] = { "in_", "out_", "aux_in_", "aux_out_" };
    uint32_t i;

    OMXC_PRE(symbol != NULL);
    for (i = 0; i < sizeof(prefix) / sizeof(prefix[0]); i++)
    {
        const size_t n = strlen(prefix[i]);

        if (strncmp(symbol, prefix[i], n) == 0 && symbol[n] && !symbol[n + strspn(symbol + n, "0123456789_")])
        {
            OMXC_POST(strlen(symbol) > n && strchr("0123456789_", symbol[strlen(symbol) - 1]) != NULL);
            return 1;
        }
    }
    return 0;
}

/** @brief The symbol a host can name the plugin's note port of a side by.
 * PRE: `l` is an open plugin, its note ports among its ports.
 * POST: what omx_clap_lv2_note_port_symbol states: a symbol that fits and meets no other port's name, or NULL. */
static const char *note_port_symbol(const struct lv2_plugin *l, bool is_input)
{
    const int32_t port = is_input ? l->midi_in_port : l->midi_out_port;
    const char *symbol = port >= 0 ? l->port_symbol[port] : NULL;
    uint32_t i;

    OMXC_PRE(port < 0 || (uint32_t)port < l->n_ports);
    if (!symbol_fits(symbol) || symbol_is_counted(symbol) || strcmp(symbol, is_input ? "midi_out" : "midi_in") == 0)
        return NULL;
    for (i = 0; i < l->n_ports; i++)
        if (i != (uint32_t)port && l->port_symbol[i] && strcmp(l->port_symbol[i], symbol) == 0)
            return NULL;
    OMXC_POST(symbol[0] != '\0' && strlen(symbol) < OMX_CLAP_LV2_PORT_SYMBOL_SIZE);
    return symbol;
}

/* whether the plugin's ports can be named by their symbols: all of them or none, so that a symbol never meets the
 * positional name of a port that has none. Every channel of every audio and CV port, both sides, has a symbol
 * port_symbol_ok takes and no two share one. A pass-through plugin's main pair is the host's, so it has none. */
static int port_symbols_usable(const struct lv2_plugin *l)
{
    const uint32_t n_in = main_inputs(l) + l->n_aux_in + l->n_cv_in, n_out = 1u + l->n_aux_out + l->n_cv_out;
    const char **seen;
    uint32_t n = 0, i, k, j;
    int ok = !l->passthrough;

    seen = ok ? calloc(l->n_ports ? l->n_ports : 1u, sizeof(*seen)) : NULL;
    if (!seen)
        return 0;
    for (i = 0; ok && i < n_in + n_out; i++)
    {
        const bool is_input = i < n_in;
        const uint32_t index = is_input ? i : i - n_in;
        const struct lv2_audio_port *a = audio_port_at(l, is_input, index);

        for (k = 0; ok && k < (a ? a->n : 1u); k++)
        {
            const char *symbol = port_symbol_at(l, is_input, index, k);

            ok = port_symbol_ok(symbol) && n < l->n_ports;
            for (j = 0; ok && j < n; j++)
                ok = strcmp(seen[j], symbol) != 0;
            if (ok)
                seen[n++] = symbol;
        }
    }
    free(seen);
    return ok;
}

/* whether any audio port, main or auxiliary, either side, is of `kind` */
static int any_port_of(const struct lv2_plugin *l, uint32_t kind)
{
    uint32_t i;

    if (!l->passthrough && ((l->in_legs && l->main_in.kind == kind) || l->main_out.kind == kind))
        return 1;
    for (i = 0; i < l->n_aux_in; i++)
        if (l->aux_in[i].kind == kind)
            return 1;
    for (i = 0; i < l->n_aux_out; i++)
        if (l->aux_out[i].kind == kind)
            return 1;
    return 0;
}


/*
************************************************************************************************************************
*           LOCAL FUNCTIONS: clap.surround, clap.ambisonic
************************************************************************************************************************
*/

/* a surround port's CLAP channel mask: one bit per surround id its map names; an id past CLAP_SURROUND_TSR has no bit
 * (lv2/core's table names none, and a shift past 63 is undefined) */
static uint64_t surround_mask_of(const struct lv2_audio_port *a)
{
    uint64_t mask = 0;

    for (uint32_t c = 0; c < a->n; c++)
        if (a->map[c] <= CLAP_SURROUND_TSR)
            mask |= 1ull << a->map[c];
    return mask;
}

/* a mask is supported when it is the one of a surround port the plugin has: an LV2 group's layout is fixed */
static bool surround_is_channel_mask_supported(const clap_plugin_t *plugin, uint64_t channel_mask)
{
    const struct lv2_plugin *l = SHIM_OF(plugin)->lv2;
    uint32_t i;

    if (!l->passthrough && l->in_legs && l->main_in.kind == LV2_PORT_SURROUND && surround_mask_of(&l->main_in) == channel_mask)
        return true;
    if (!l->passthrough && l->main_out.kind == LV2_PORT_SURROUND && surround_mask_of(&l->main_out) == channel_mask)
        return true;
    for (i = 0; i < l->n_aux_in; i++)
        if (l->aux_in[i].kind == LV2_PORT_SURROUND && surround_mask_of(&l->aux_in[i]) == channel_mask)
            return true;
    for (i = 0; i < l->n_aux_out; i++)
        if (l->aux_out[i].kind == LV2_PORT_SURROUND && surround_mask_of(&l->aux_out[i]) == channel_mask)
            return true;
    return false;
}

/* a surround port's map, the CLAP surround ids lv2/core read from the group's designations, in channel order; 0 for a
 * port that is not surround (its map, if any, is not of surround ids) */
static uint32_t surround_get_channel_map(const clap_plugin_t *plugin, bool is_input, uint32_t port_index, uint8_t *channel_map,
                                         uint32_t channel_map_capacity)
{
    const struct lv2_audio_port *a = audio_port_at(SHIM_OF(plugin)->lv2, is_input, port_index);
    uint32_t c;

    if (!a || a->kind != LV2_PORT_SURROUND)
        return 0;
    for (c = 0; c < a->n && c < channel_map_capacity; c++)
        channel_map[c] = a->map[c];
    return c;
}

static const clap_plugin_surround_t g_surround = { surround_is_channel_mask_supported, surround_get_channel_map };

/* LV2 port groups declare no normalisation: a full-order ambisonic group is ACN by its elements' order, and its
 * normalisation is unknown (docs/lv2-compatibility.md). get_config answers false, so the shim claims nothing it does not
 * know and the core reads ACN/SN3D with the port marked ambisonic_assumed; is_config_supported accepts ACN with SN3D
 * only, the one configuration the adapter carries. */
static bool ambisonic_is_config_supported(const clap_plugin_t *plugin, const clap_ambisonic_config_t *config)
{
    (void)plugin;
    return config && config->ordering == CLAP_AMBISONIC_ORDERING_ACN && config->normalization == CLAP_AMBISONIC_NORMALIZATION_SN3D;
}

static bool ambisonic_get_config(const clap_plugin_t *plugin, bool is_input, uint32_t port_index, clap_ambisonic_config_t *config)
{
    (void)plugin;
    (void)is_input;
    (void)port_index;
    (void)config;
    return false;
}

static const clap_plugin_ambisonic_t g_ambisonic = { ambisonic_is_config_supported, ambisonic_get_config };


/*
************************************************************************************************************************
*           LOCAL FUNCTIONS: clap.note-ports, MIDI
************************************************************************************************************************
*/

static uint32_t note_ports_count(const clap_plugin_t *plugin, bool is_input)
{
    const struct lv2_plugin *l = SHIM_OF(plugin)->lv2;

    return is_input ? l->midi_in_port >= 0 : l->midi_out_port >= 0;
}

/** clap.note-ports get: the one MIDI input or output. The input takes CLAP's own note events too, translated to MIDI;
 * one whose LV2 port declares the MPE port property (lv2_plugin.midi_in_mpe, docs/note-dialects.md) also takes, and
 * prefers, MIDI MPE: the host then sends a zone raw, never folded onto its master channel. The output speaks MIDI only.
 * PRE: `plugin` an adapter's plugin, `info` not NULL.
 * POST: true with `info` the port's, for index 0 of a direction that has its MIDI port; false, `info` untouched,
 * otherwise. */
static bool note_ports_get(const clap_plugin_t *plugin, uint32_t index, bool is_input, clap_note_port_info_t *info)
{
    const struct lv2_plugin *l;

    assert(plugin && info);
    if (index != 0 || !note_ports_count(plugin, is_input))
        return false;
    l = SHIM_OF(plugin)->lv2;
    memset(info, 0, sizeof(*info));
    info->id = 0;
    info->supported_dialects = is_input ? CLAP_NOTE_DIALECT_MIDI | CLAP_NOTE_DIALECT_CLAP : CLAP_NOTE_DIALECT_MIDI;
    info->preferred_dialect = CLAP_NOTE_DIALECT_MIDI;
    if (is_input && l->midi_in_mpe)
    {
        info->supported_dialects |= CLAP_NOTE_DIALECT_MIDI_MPE;
        info->preferred_dialect = CLAP_NOTE_DIALECT_MIDI_MPE;
    }
    snprintf(info->name, sizeof(info->name), "%s", is_input ? "MIDI in" : "MIDI out");
    assert((info->supported_dialects & info->preferred_dialect) != 0
           && (info->preferred_dialect == CLAP_NOTE_DIALECT_MIDI_MPE) == (is_input && l->midi_in_mpe));
    return true;
}

static const clap_plugin_note_ports_t g_note_ports = { note_ports_count, note_ports_get };

/* a frame of the block for an event's time: a time past the block is held at its last frame */
static uint32_t frame_in(const struct shim *s, uint32_t time)
{
    if (time < s->frames)
        return time;
    return s->frames ? s->frames - 1 : 0;
}

/* [audio] the MIDI of the events, in the order they came, into the MIDI input of the next run. A message the input cannot
 * carry is not written; one past the buffer is dropped and counted by the core. */
static void midi_in_events(struct shim *s, const clap_input_events_t *events)
{
    const uint32_t n = events ? events->size(events) : 0;
    uint32_t i;

    for (i = 0; i < n; i++)
    {
        const clap_event_header_t *h = events->get(events, i);

        if (!h || h->space_id != CLAP_CORE_EVENT_SPACE_ID)
            continue;
        if (h->type == CLAP_EVENT_MIDI)
        {
            const clap_event_midi_t *m = (const clap_event_midi_t *)h;
            const uint32_t size = omx_clap_midi_size(m->data[0]);

            if (size)
                lv2_instance_midi_in_add(s->in, frame_in(s, h->time), m->data, size);
        }
        else if (h->type == CLAP_EVENT_MIDI_SYSEX)
        {
            const clap_event_midi_sysex_t *x = (const clap_event_midi_sysex_t *)h;

            if (x->buffer && x->size)
                lv2_instance_midi_in_add(s->in, frame_in(s, h->time), x->buffer, x->size);
        }
        else if (h->type == CLAP_EVENT_NOTE_ON || h->type == CLAP_EVENT_NOTE_OFF || h->type == CLAP_EVENT_NOTE_CHOKE)
        {
            uint8_t m[3];

            if (omx_clap_note_midi(h, m))
                lv2_instance_midi_in_add(s->in, frame_in(s, h->time), m, 3);
        }
    }
}

/* [audio] one midi:MidiEvent the plugin wrote, as a CLAP event at its frame. A message of up to three bytes is a
 * CLAP_EVENT_MIDI, a sysex a CLAP_EVENT_MIDI_SYSEX, anything else is not a message a CLAP port carries and is not passed. */
static void midi_out_event(struct shim *s, int64_t frame, const uint8_t *data, uint32_t size)
{
    const uint32_t time = frame < 0 ? 0u : frame_in(s, (uint32_t)(frame > UINT32_MAX ? UINT32_MAX : frame));
    clap_event_midi_t m;
    clap_event_midi_sysex_t x;

    if (!size || data[0] < 0x80)
        return;
    if (data[0] == 0xf0)
    {
        memset(&x, 0, sizeof(x));
        x.header.size = sizeof(x);
        x.header.time = time;
        x.header.space_id = CLAP_CORE_EVENT_SPACE_ID;
        x.header.type = CLAP_EVENT_MIDI_SYSEX;
        // the bytes stay in the plugin's output buffer: valid for this process() call only, as CLAP gives an output
        // event's buffer; the next run() writes over them
        x.buffer = data;
        x.size = size;
        s->out_events->try_push(s->out_events, &x.header);
    }
    else if (size <= 3)
    {
        memset(&m, 0, sizeof(m));
        m.header.size = sizeof(m);
        m.header.time = time;
        m.header.space_id = CLAP_CORE_EVENT_SPACE_ID;
        m.header.type = CLAP_EVENT_MIDI;
        memcpy(m.data, data, size);
        s->out_events->try_push(s->out_events, &m.header);
    }
}


/*
************************************************************************************************************************
*           LOCAL FUNCTIONS: THE PLUGIN
************************************************************************************************************************
*/

/* the console's code of an LV2 unit, by its local name: LV2's 24 units are codes 1 to 24 (omx-clap/ext.h); 0 for none */
static uint32_t unit_code(const char *name)
{
#define UNIT_ROW(code, word) { code, word },
    static const struct { uint32_t code; const char *word; } units[] = { OMX_CLAP_PARAM_UNITS(UNIT_ROW) };
#undef UNIT_ROW

    for (size_t i = 0; name && i < sizeof(units) / sizeof(units[0]); i++)
        if (units[i].code >= 1u && units[i].code <= 24u && strcmp(units[i].word, name) == 0)
            return units[i].code;
    return 0;
}

/* a contract symbol: the port's or the property's symbol as it is, when it is one (LV2 symbols are C identifiers, and a
 * port's are unique in its plugin); 0, or -1 for one longer than the contract holds, which leaves the face with no
 * contract rather than one the host would refuse */
static int contract_symbol(char out[OMX_CLAP_PARAM_CONTRACT_SYMBOL_SIZE], const char *from)
{
    if (!from || strlen(from) >= OMX_CLAP_PARAM_CONTRACT_SYMBOL_SIZE)
        return -1;
    snprintf(out, OMX_CLAP_PARAM_CONTRACT_SYMBOL_SIZE, "%s", from);
    return pc_symbol_ok(out) ? 0 : -1;
}

/*
 * The contract the TTL states: a control port's symbol, its units:unit as the console's code, a scale stepped for a
 * stepped parameter, log for pprops:logarithmic over a positive travel, linear otherwise, and a step of 1 when stepped,
 * (max - min) / (pprops:rangeSteps - 1) when the port names its steps, 0 when continuous. A patch parameter takes its
 * symbol (lv2:symbol, else the property URI's last part) and no unit. The fingerprint is the library's canonical one over get_info and these entries.
 */
static void contract_make(struct shim *s)
{
    const uint32_t n = params_count(&s->plugin);
    struct pc_param *p;
    uint32_t i;

    s->contracted = 0;
    if (n == 0 || !(s->contract = calloc(n, sizeof(*s->contract))) || !(p = calloc(n, sizeof(*p))))
        return;
    for (i = 0; i < n; i++)
    {
        omx_clap_param_contract_entry_t *e = &s->contract[i];
        clap_param_info_t info;
        const char *from;

        if (!params_get_info(&s->plugin, i, &info))
            break;
        e->param_id = info.id;
        if (s->lv2->param_list[i] < s->lv2->n_controls)
        {
            const struct lv2_control *c = &s->lv2->controls[s->lv2->param_list[i]];

            from = c->symbol;
            e->unit = unit_code(c->unit);
            if (info.flags & CLAP_PARAM_IS_STEPPED)
                e->scale = 2;
            else if ((c->props & LV2_PROP_LOGARITHMIC) && info.min_value > 0 && info.max_value > 0)
                e->scale = 1;
            if (e->scale == 2)
                e->step = 1.0;
            else if (c->range_steps >= 2 && info.max_value > info.min_value)
                e->step = (info.max_value - info.min_value) / (double)(c->range_steps - 1u);
        }
        else
        {
            from = s->lv2->patches[s->lv2->param_list[i] - s->lv2->n_controls].symbol;
            if (info.flags & CLAP_PARAM_IS_STEPPED)
            {
                e->scale = 2;
                e->step = 1.0;
            }
        }
        if (contract_symbol(e->symbol, from) != 0)
            break;
        p[i].info = info;
        p[i].entry = *e;
    }
    if (i == n)
    {
        qsort(p, n, sizeof(*p), pc_by_id);
        s->contracted = pc_fingerprint(p, n, s->fingerprint) == 0;
    }
    s->n_contract = n;
    free(p);
}

static uint32_t contract_version(const clap_plugin_t *plugin)
{
    (void)plugin;
    return 1;
}

static const char *contract_fingerprint(const clap_plugin_t *plugin)
{
    return SHIM_OF(plugin)->fingerprint;
}

static bool contract_get(const clap_plugin_t *plugin, clap_id id, omx_clap_param_contract_entry_t *entry)
{
    const struct shim *s = SHIM_OF(plugin);

    for (uint32_t i = 0; i < s->n_contract; i++)
        if (s->contract[i].param_id == id)
        {
            *entry = s->contract[i];
            return true;
        }
    return false;
}

static const omx_clap_plugin_param_contract_ext_t g_contract = { contract_version, contract_fingerprint, contract_get };

static bool plugin_init(const clap_plugin_t *plugin)
{
    struct shim *s = SHIM_OF(plugin);
    const clap_host_event_registry_t *registry;
    char why[LV2_CORE_WHY_MAX];
    uint16_t space = UINT16_MAX;
    uint32_t k;

    g_last_refusal[0] = '\0';
    g_last_refusal_detail[0] = '\0';
    if (lv2_plugin_load(s->lv2, why) != 0)
    {
        refuse(s->host, why);
        return false;
    }
    s->control_of_port = malloc((s->lv2->n_ports ? s->lv2->n_ports : 1u) * sizeof(*s->control_of_port));
    s->in = lv2_instance_new(s->lv2);
    if (!s->control_of_port || !s->in)
    {
        refuse(s->host, LV2_CODE_NO_REALISATION);
        return false;
    }
    for (k = 0; k < s->lv2->n_ports; k++)
        s->control_of_port[k] = -1;
    for (k = 0; k < s->lv2->n_controls; k++)
        s->control_of_port[s->lv2->controls[k].port] = (int32_t)k;
    s->host_thread = s->host->get_extension ? s->host->get_extension(s->host, CLAP_EXT_THREAD_CHECK) : NULL;
    if (s->host_thread && s->host_thread->is_audio_thread)
        lv2_instance_set_role(s->in, shim_is_audio, s);
    contract_make(s);
    // org.openmixer.properties/1 needs the host's id for its event space: a host with no registry, or one that does not
    // know the space, gets no property
    registry = s->host->get_extension ? s->host->get_extension(s->host, CLAP_EXT_EVENT_REGISTRY) : NULL;
    s->properties_granted = registry && registry->query && registry->query(s->host, OMX_CLAP_EVENT_SPACE_PROPERTIES, &space);
    s->properties_space = s->properties_granted ? space : UINT16_MAX;
    return true;
}

static void plugin_destroy(const clap_plugin_t *plugin)
{
    struct shim *s = SHIM_OF(plugin);

    lv2_instance_free(s->in);
    lv2_plugin_close(s->lv2);
    free(s->control_of_port);
    free(s->contract);
    free(s->name);
    free(s);
}

/* An activate at a rate other than the one the lv2:sampleRate parameters were scaled at: their ranges and defaults
 * moved with it (lv2_instance_activate). The contract is made again over them, and the host is told through
 * params.rescan(ALL), the flag a range change takes; the plugin is not active yet, as ALL asks. Nothing for a plugin
 * with no such parameter. */
static void rate_rescan(struct shim *s)
{
    const clap_host_params_t *hp;
    uint32_t k;

    for (k = 0; k < s->lv2->n_controls; k++)
        if ((s->lv2->controls[k].props & LV2_PROP_SAMPLE_RATE) && s->lv2->controls[k].kind != LV2_CONTROL_BYPASS)
            break;
    if (k == s->lv2->n_controls)
        return;
    free(s->contract);
    s->contract = NULL;
    s->n_contract = 0;
    contract_make(s);
    hp = s->host->get_extension ? s->host->get_extension(s->host, CLAP_EXT_PARAMS) : NULL;
    if (hp && hp->rescan)
        hp->rescan(s->host, CLAP_PARAM_RESCAN_ALL | CLAP_PARAM_RESCAN_VALUES);
}

static bool plugin_activate(const clap_plugin_t *plugin, double rate, uint32_t min_frames, uint32_t max_frames)
{
    struct shim *s = SHIM_OF(plugin);
    char why[LV2_CORE_WHY_MAX];

    g_last_refusal[0] = '\0';
    g_last_refusal_detail[0] = '\0';
    // the latency restart's activate keeps the LV2 instance it left running when nothing else changed
    if (!(s->lv2_kept && lv2_instance_keep(s->in, rate, min_frames, max_frames)))
    {
        const double scaled = lv2_instance_scale_rate(s->in);

        s->ran = 0;
        if (lv2_instance_activate(s->in, rate, min_frames, max_frames, why) != 0)
        {
            s->lv2_kept = 0;
            refuse(s->host, why);
            return false;
        }
        if (lv2_instance_scale_rate(s->in) != scaled)
            rate_rescan(s);
    }
    s->lv2_kept = 0;
    s->active = 1;
    s->broken = 0;
    s->rate = rate;
    s->max_frames = max_frames;
    s->fixed_block = (lv2_core_feature_options()->block.declares & OMX_LV2_BLOCK_FIXED) != 0;
    // the restart a held latency asked for is this activation: it takes the reading
    s->latency_active = lv2_instance_latency(s->in);
    s->latency_pending = s->latency_active;
    if (s->lv2->passthrough)
    {
        char line[256];

        snprintf(line, sizeof(line), "%s: passthrough: host (no audio output: the strip's audio passes through untouched; the plugin's %u frames of latency apply to its MIDI alone)",
                 s->lv2->uri, s->latency_active);
        host_log(s->host, CLAP_LOG_INFO, line);
    }
    s->latency_held_frames = 0;
    s->latency_hold_frames = (uint64_t)(rate * (double)g_latency_hold_ms / 1000.0);
    s->restart_requested = 0;
    return true;
}

static void plugin_deactivate(const clap_plugin_t *plugin)
{
    struct shim *s = SHIM_OF(plugin);

    // the restart a held latency asked for is CLAP's alone: the LV2 instance stays active and is not reset, so the plugin's
    // history runs on through it as under a host that takes a new latency without a restart (mod-host), and two instances
    // fed the same blocks stay bit-identical wherever their restarts land. A deactivate with no block run since the last
    // LV2 activate or reset is the full one: libomx-clap's restart after its warm-up (reset, then deactivate and
    // activate for the state every plugin defines as fresh) answers a latency asked for inside the warm-up as well
    if (s->restart_requested && s->ran)
        s->lv2_kept = 1;
    else
        lv2_instance_deactivate(s->in);
    s->active = 0;
}

static bool plugin_start_processing(const clap_plugin_t *plugin)
{
    SHIM_OF(plugin)->processing = 1;
    return true;
}

static void plugin_stop_processing(const clap_plugin_t *plugin)
{
    SHIM_OF(plugin)->processing = 0;
}

static void plugin_reset(const clap_plugin_t *plugin)
{
    struct shim *s = SHIM_OF(plugin);

    s->ran = 0;
    if (lv2_instance_reset(s->in) != 0)
    {
        s->broken = 1;
        host_log(s->host, CLAP_LOG_ERROR, "reset: the LV2 worker could not start again; process fails until the next activate");
    }
}

/* [audio] the latency port's reading against the figure latency.get answers: a different one held for the hold, then
 * one restart asked for */
static void latency_watch(struct shim *s, uint32_t n)
{
    const uint32_t v = lv2_instance_latency(s->in);

    if (v == s->latency_active)
    {
        s->latency_pending = v;
        s->latency_held_frames = 0;
        return;
    }
    if (v != s->latency_pending)
    {
        s->latency_pending = v;
        s->latency_held_frames = 0;
    }
    s->latency_held_frames += n;
    if (!s->restart_requested && s->latency_held_frames >= s->latency_hold_frames)
    {
        s->restart_requested = 1;
        s->host->request_restart(s->host);
    }
}

/* The host's transport as the time:Position fields (§6.6), the frame from steady_time: 0 when there is no transport */
static int time_of(const clap_process_t *process, struct lv2_time *out)
{
    const clap_event_transport_t *t = process->transport;

    if (!t)
        return 0;
    memset(out, 0, sizeof(*out));
    out->frame = process->steady_time;
    out->playing = (t->flags & CLAP_TRANSPORT_IS_PLAYING) != 0;
    if (t->flags & CLAP_TRANSPORT_HAS_TEMPO)
    {
        out->has |= LV2_TIME_HAS_BPM;
        out->bpm = t->tempo;
    }
    if (t->flags & CLAP_TRANSPORT_HAS_BEATS_TIMELINE)
    {
        out->has |= LV2_TIME_HAS_BEATS;
        out->bar = t->bar_number;
        out->bar_beat = (double)(t->song_pos_beats - t->bar_start) / (double)CLAP_BEATTIME_FACTOR;
    }
    if (t->flags & CLAP_TRANSPORT_HAS_TIME_SIGNATURE)
    {
        out->has |= LV2_TIME_HAS_METER;
        out->beat_unit = t->tsig_denom;
        out->beats_per_bar = t->tsig_num;
    }
    return 1;
}

/* channel c of a host buffer, NULL when the host does not hand it */
static inline float *host_channel(const clap_audio_buffer_t *b, uint32_t c)
{
    return b && b->data32 && c < b->channel_count ? b->data32[c] : NULL;
}

/* one leg of n frames: src copied to dst, silence where there is no src */
static inline void leg_copy(float *dst, const float *src, uint32_t n)
{
    if (src)
        memcpy(dst, src, n * sizeof(float));
    else
        memset(dst, 0, n * sizeof(float));
}

/* A host buffer a port can run on: the instance's own memory is aligned to 16 bytes and a plugin may rely on it */
static inline int buffer_fits(const float *p)
{
    return p && ((uintptr_t)p & 15u) == 0;
}

static inline int blocks_overlap(const float *a, const float *b, uint32_t n)
{
    return a < b + n && b < a + n;
}

/* one input port: on the host's buffer when it can be, else on `own` with the samples copied or silence */
static inline void input_place(struct shim *s, int direct, uint32_t port, float *own, const float *src, uint32_t n)
{
    if (direct && buffer_fits(src))
    {
        lv2_instance_port_bind(s->in, port, (float *)src);
        return;
    }
    if (direct)
        lv2_instance_port_bind(s->in, port, own);
    leg_copy(own, src, n);
}

/* May output port `port` of a direct instance take `dst`? Not a block some input is on, except one and the same buffer as
 * the input of its own channel on a plugin not flagged lv2:inPlaceBroken (`own_in`, the port of that input, -1: none); not
 * a block an output placed before it is on (`placed`, of `n_placed`). */
static int output_takes(const struct shim *s, const float *dst, int64_t own_in, const uint32_t *placed, uint32_t n_placed, uint32_t n)
{
    const struct lv2_plugin *l = s->lv2;
    uint32_t i, c;

    for (i = 0; i < n_placed; i++)
        if (blocks_overlap(dst, lv2_instance_port_bound(s->in, placed[i]), n))
            return 0;
    for (c = 0; c < l->in_legs; c++)
    {
        const float *q = lv2_instance_port_bound(s->in, l->main_in.port[c]);

        if (blocks_overlap(dst, q, n) && (l->in_place_broken || q != dst || (int64_t)l->main_in.port[c] != own_in))
            return 0;
    }
    for (i = 0; i < l->n_aux_in; i++)
        for (c = 0; c < l->aux_in[i].n; c++)
            if (blocks_overlap(dst, lv2_instance_port_bound(s->in, l->aux_in[i].port[c]), n))
                return 0;
    return 1;
}

/* every audio output of a direct instance on the host's buffer of its channel where it can be, else on its own memory */
static void outputs_place(struct shim *s, const clap_process_t *process, uint32_t n)
{
    const struct lv2_plugin *l = s->lv2;
    const clap_audio_buffer_t *b = process->audio_outputs_count ? &process->audio_outputs[0] : NULL;
    uint32_t placed[OMX_HOSTED_STAGE_PORT_CHANNELS * (1u + LV2_CORE_AUX_PORTS)];
    uint32_t n_placed = 0, leg, c;

    for (leg = 0; leg < l->legs && !l->passthrough; leg++)
    {
        const uint32_t port = l->main_out.port[leg];
        float *dst = host_channel(b, leg);
        const int64_t own_in = leg < l->in_legs ? (int64_t)l->main_in.port[leg] : -1;

        lv2_instance_port_bind(s->in, port, buffer_fits(dst) && output_takes(s, dst, own_in, placed, n_placed, n)
                                                ? dst : lv2_instance_audio_out(s->in, leg));
        placed[n_placed++] = port;
    }
    for (leg = 0; leg < l->n_aux_out; leg++)
    {
        const clap_audio_buffer_t *a = process->audio_outputs_count > 1u + leg ? &process->audio_outputs[1u + leg] : NULL;

        for (c = 0; c < l->aux_out[leg].n; c++)
        {
            const uint32_t port = l->aux_out[leg].port[c];
            float *dst = host_channel(a, c);

            lv2_instance_port_bind(s->in, port, buffer_fits(dst) && output_takes(s, dst, -1, placed, n_placed, n)
                                                    ? dst : lv2_instance_aux_out(s->in, leg, c));
            placed[n_placed++] = port;
        }
    }
}

/* one host output channel after the run: the plugin's port wrote it already, or it is copied from where the port is */
static inline void output_collect(const struct shim *s, float *dst, uint32_t port, uint32_t n)
{
    const float *from = lv2_instance_port_bound(s->in, port);

    if (dst && dst != from)
        memcpy(dst, from, n * sizeof(float));
}

/** [audio] A pass-through plugin's main output, the host's placement and not the plugin's: the main input bit for bit,
 * silence where there is none.
 * PRE: the plugin has no audio of its own (lv2->passthrough) and the block has a main output with channels to write.
 * POST: every channel of the main output is written. */
static void passthrough_copy(const struct shim *s, const clap_process_t *process)
{
    const clap_audio_buffer_t *b = &process->audio_outputs[0];
    const clap_audio_buffer_t *a = process->audio_inputs_count ? &process->audio_inputs[0] : NULL;
    const size_t bytes = process->frames_count * sizeof(float);
    uint32_t leg;

    OMXC_RT_PRE(s->lv2->passthrough && process->audio_outputs_count && b->data32);
    for (leg = 0; leg < b->channel_count; leg++)
    {
        const float *src = a && a->data32 && a->channel_count ? a->data32[leg < a->channel_count ? leg : 0] : NULL;

        if (!src)
            memset(b->data32[leg], 0, bytes);
        else if (src != b->data32[leg])
            memcpy(b->data32[leg], src, bytes);
    }
    OMXC_RT_POST(leg == b->channel_count);
}

/** [audio] A block that came while the plugin takes a state (lv2_instance_block_enter answered 0): no function of the plugin
 * is called, no port of it connected. Its outputs are silent, except that audio a plugin without audio ports only passes
 * through goes on, and what it brought is the next block's: its values, and its MIDI at frame 0, in the order it came.
 * PRE: s is active, and lv2_instance_block_enter answered 0 for this block.
 * POST: every channel the host handed for output is written; no message or value of the block is lost. */
static void process_held_out(struct shim *s, const clap_process_t *process)
{
    const uint32_t n = process->frames_count, ports = process->audio_outputs_count;
    // a pass-through plugin's main output is the host's to write, and is written as in any block
    const uint32_t first = ports && process->audio_outputs[0].data32 && s->lv2->passthrough ? 1u : 0u;
    uint32_t p, c;

    OMXC_RT_PRE(s->active && s->in != NULL);
    if (first)
        passthrough_copy(s, process);
    apply_events(s, process->in_events, 1);
    // the frame a message is held at when its block is not the one that plays it (frame_in)
    s->frames = 1u;
    if (s->lv2->midi_in_port >= 0)
        midi_in_events(s, process->in_events);
    for (p = first; p < ports; p++)
        for (c = 0; process->audio_outputs[p].data32 && c < process->audio_outputs[p].channel_count; c++)
            if (process->audio_outputs[p].data32[c])
                memset(process->audio_outputs[p].data32[c], 0, n * sizeof(float));
    OMXC_RT_POST(s->frames == 1u && p >= ports);
}

/** [audio] One block (the head of this file): the inputs placed, the MIDI and the values written, run, the outputs collected.
 * PRE: `plugin` is this shim's, `process` names what the host handed.
 * POST: CONTINUE with every output written, by the plugin, or by process_held_out when the plugin takes a state; ERROR
 * with nothing run, for a plugin that is not active, or a block length it was not activated for. */
static clap_process_status plugin_process(const clap_plugin_t *plugin, const clap_process_t *process)
{
    struct shim *s = SHIM_OF(plugin);
    const uint32_t n = process->frames_count, legs = s->lv2->legs, m = main_inputs(s->lv2);
    struct lv2_counters c;
    uint32_t leg;
    int direct;

    OMXC_RT_PRE(plugin != NULL && process != NULL);
    if (!s->active || s->broken || n > s->max_frames)
        return CLAP_PROCESS_ERROR;
    direct = lv2_instance_direct(s->in);
    // the fixed block length the plugin was promised: a cycle of another length is the host's fault, refused here
    // and said on the main thread, and the plugin never runs on it
    if (s->fixed_block && n != s->max_frames)
    {
        atomic_fetch_add_explicit(&s->fixed_refused, 1u, memory_order_relaxed);
        if (!atomic_exchange_explicit(&s->counters_moved, 1u, memory_order_relaxed))
            s->host->request_callback(s->host);
        return CLAP_PROCESS_ERROR;
    }
    // before the first port is connected: beside restore() not even connect_port may run
    if (!lv2_instance_block_enter(s->in))
    {
        process_held_out(s, process);
        return CLAP_PROCESS_CONTINUE;
    }
    for (leg = 0; leg < s->lv2->in_legs; leg++)
    {
        const clap_audio_buffer_t *b = process->audio_inputs_count ? &process->audio_inputs[0] : NULL;

        // a channel the host does not hand reads silence, except a mono buffer on a main pair, which feeds both legs
        const float *src = !b || !b->data32 || !b->channel_count ? NULL
                         : leg < b->channel_count ? b->data32[leg]
                         : s->lv2->in_legs <= 2 ? b->data32[0] : NULL;

        input_place(s, direct, s->lv2->main_in.port[leg], lv2_instance_audio_in(s->in, leg), src, n);
    }
    for (leg = 0; leg < s->lv2->n_aux_in; leg++)
    {
        const clap_audio_buffer_t *b = process->audio_inputs_count > m + leg ? &process->audio_inputs[m + leg] : NULL;
        uint32_t c;

        for (c = 0; c < s->lv2->aux_in[leg].n; c++)
            input_place(s, direct, s->lv2->aux_in[leg].port[c], lv2_instance_aux_in(s->in, leg, c), host_channel(b, c), n);
    }
    for (leg = 0; leg < s->lv2->n_cv_in; leg++)
    {
        const uint32_t port = m + s->lv2->n_aux_in + leg;
        const clap_audio_buffer_t *b = process->audio_inputs_count > port ? &process->audio_inputs[port] : NULL;

        leg_copy(lv2_instance_cv_in(s->in, leg), host_channel(b, 0), n);
    }
    // every input is placed: the outputs can be checked against them
    if (direct)
        outputs_place(s, process, n);
    {
        struct lv2_time tm;

        lv2_instance_time(s->in, time_of(process, &tm) ? &tm : NULL);
    }
    s->events = process->in_events;
    s->out_events = process->out_events;
    s->frames = n;
    if (s->lv2->midi_in_port >= 0)
        midi_in_events(s, process->in_events);
    lv2_instance_run_begin(s->in);
    apply_events(s, s->events, 0);                  // after the worker's responses, before run()
    lv2_instance_run_end(s->in, n);
    s->ran = 1;
    s->events = NULL;
    triggers_reset(s, process->out_events);
    emit_patch_changes(s, process->out_events);
    if (s->lv2->midi_out_port >= 0 && s->out_events)
    {
        struct lv2_midi_out c;
        struct lv2_midi_out_event e;

        for (lv2_instance_midi_out_begin(s->in, &c); lv2_instance_midi_out_next(&c, &e);)
            midi_out_event(s, e.frame, e.data, e.size);
    }
    s->out_events = NULL;
    if (process->audio_outputs_count && process->audio_outputs[0].data32 && s->lv2->passthrough)
    {
        passthrough_copy(s, process);
    }
    else if (process->audio_outputs_count && process->audio_outputs[0].data32)
    {
        const clap_audio_buffer_t *b = &process->audio_outputs[0];

        // a channel past the plugin's own takes its first leg, which is where a connected output already wrote
        for (leg = 0; leg < b->channel_count; leg++)
            output_collect(s, b->data32[leg], s->lv2->main_out.port[leg < legs ? leg : 0], n);
    }
    for (leg = 0; leg < s->lv2->n_aux_out; leg++)
    {
        const clap_audio_buffer_t *b = process->audio_outputs_count > 1u + leg ? &process->audio_outputs[1u + leg] : NULL;
        uint32_t c;

        // a channel past the plugin's own is silence
        for (c = 0; b && b->data32 && c < b->channel_count; c++)
        {
            if (!b->data32[c])
                continue;
            if (c < s->lv2->aux_out[leg].n)
                output_collect(s, b->data32[c], s->lv2->aux_out[leg].port[c], n);
            else
                memset(b->data32[c], 0, n * sizeof(float));
        }
    }
    for (leg = 0; leg < s->lv2->n_cv_out; leg++)
    {
        const uint32_t port = 1u + s->lv2->n_aux_out + leg;
        float *dst = host_channel(process->audio_outputs_count > port ? &process->audio_outputs[port] : NULL, 0);

        if (dst)
            memcpy(dst, lv2_instance_cv_out(s->in, leg), n * sizeof(float));
    }
    latency_watch(s, n);
    lv2_instance_block_leave(s->in);
    lv2_instance_counters(s->in, &c);
    if (memcmp(&c, &s->logged, sizeof(c)) != 0 && !atomic_exchange_explicit(&s->counters_moved, 1u, memory_order_relaxed))
        s->host->request_callback(s->host);
    OMXC_RT_POST(s->ran && s->frames == n);
    return CLAP_PROCESS_CONTINUE;
}

/* the whole stream, read until the host returns 0: NULL-terminated, malloc'd; false when the host fails, the state runs
 * past OMX_HOSTED_STAGE_STATE_MAX_BYTES, or memory runs out */
static bool read_all(const clap_istream_t *stream, char **out)
{
    size_t cap = 4096, n = 0;
    char *buf = malloc(cap);

    if (!buf)
        return false;
    for (;;)
    {
        int64_t r;

        if (n + 1 == cap)
        {
            char *more = realloc(buf, cap * 2);

            if (!more)
            {
                free(buf);
                return false;
            }
            buf = more;
            cap *= 2;
        }
        r = stream->read(stream, buf + n, cap - 1 - n);
        if (r < 0)
        {
            free(buf);
            return false;
        }
        if (r == 0)
            break;
        n += (size_t)r;
        if (n > OMX_HOSTED_STAGE_STATE_MAX_BYTES)
        {
            free(buf);
            return false;
        }
    }
    buf[n] = '\0';
    *out = buf;
    return true;
}

/* the state as LV2 Turtle; the host's stream takes all of it or the save fails */
static bool state_save(const clap_plugin_t *plugin, const clap_ostream_t *stream)
{
    struct shim *s = SHIM_OF(plugin);
    char *text = lv2_instance_state_save(s->in);
    size_t n, done = 0;

    if (!text)
    {
        host_log(s->host, CLAP_LOG_ERROR, LV2_CODE_STATE_UNREADABLE);
        return false;
    }
    n = strlen(text);
    while (done < n)
    {
        int64_t w = stream->write(stream, text + done, n - done);

        if (w <= 0)
            break;
        done += (size_t)w;
    }
    free(text);
    return done == n;
}

/** What a state or a preset did (lv2_instance_state_take's answer), as the host is told it. An active plugin has taken it,
 * with no deactivate, so a note that sounds goes on; only one that could not take it asks for the restart that applies it.
 * PRE: rc is that answer, `why` its reason when it is -1.
 * POST: true, a restart asked for when rc is 1 and the plugin is active; false with `why` in the host's log for -1. */
static bool state_taken(struct shim *s, int rc, const char *why)
{
    OMXC_PRE(rc >= -1 && rc <= 1);
    if (rc < 0)
        host_log(s->host, CLAP_LOG_ERROR, why);
    else if (rc == 1 && s->active)
        s->host->request_restart(s->host);
    OMXC_POST(s->in != NULL);
    return rc >= 0;
}

/** clap.state's load: the text of the stream as the plugin's state, taken at once by an active plugin.
 * PRE: `plugin` is this shim's and `stream` answers read; the main thread.
 * POST: true with the state applied, or held for the next activate; false with the reason in the host's log and the
 * plugin's state unchanged. */
static bool state_load(const clap_plugin_t *plugin, const clap_istream_t *stream)
{
    struct shim *s = SHIM_OF(plugin);
    char why[LV2_CORE_WHY_MAX], *text = NULL;
    int rc;

    OMXC_PRE(plugin != NULL && stream != NULL);
    if (!read_all(stream, &text))
    {
        host_log(s->host, CLAP_LOG_ERROR, LV2_CODE_STATE_UNREADABLE);
        return false;
    }
    rc = lv2_instance_state_take(s->in, text, why);
    free(text);
    OMXC_POST(rc != 0 || why[0] == '\0');
    return state_taken(s, rc, why);
}

static const clap_plugin_state_t g_state = { state_save, state_load };

/** A preset of the bundle, named by its URI (the location is the bundle's own, so it is not read), as state_load takes a
 * state.
 * PRE: `plugin` is this shim's; the main thread.
 * POST: true with the preset applied, or held for the next activate; false with the reason in the host's log. */
static bool preset_from_location(const clap_plugin_t *plugin, uint32_t kind, const char *location, const char *key)
{
    struct shim *s = SHIM_OF(plugin);
    char why[LV2_CORE_WHY_MAX];
    int rc;

    (void)location;
    OMXC_PRE(plugin != NULL);
    if (kind != CLAP_PRESET_DISCOVERY_LOCATION_PLUGIN || !key)
    {
        host_log(s->host, CLAP_LOG_ERROR, LV2_CODE_PRESET_NOT_FOUND);
        return false;
    }
    rc = lv2_instance_preset_load(s->in, key, why);
    OMXC_POST(rc != 0 || why[0] == '\0');
    return state_taken(s, rc, why);
}

static const clap_plugin_preset_load_t g_preset_load = { preset_from_location };

/* org.openmixer.resource-hints.draft/0, from the omxres properties the TTL states: offered when it states one and
 * none was refused; a refusal leaves the face with none, its code answered by omx_clap_lv2_resource_hints_why */
static bool hints_get(const clap_plugin_t *plugin, omx_resource_hints_t *hints)
{
    const struct shim *s = SHIM_OF(plugin);

    if (s->lv2->hints_why || !s->lv2->hints.declared)
        return false;
    *hints = s->lv2->hints;
    return true;
}

static const omx_clap_plugin_resource_hints_t g_resource_hints = { hints_get };

/* org.openmixer.properties/1: the text patch:writable properties, one each, from the table the adapter's own text
 * functions read. None where the host's event registry did not answer the space at init. */
static uint32_t properties_count(const clap_plugin_t *plugin)
{
    const struct shim *s = SHIM_OF(plugin);

    return s->properties_granted ? s->lv2->n_texts : 0;
}

static bool properties_get_info(const clap_plugin_t *plugin, uint32_t index, omx_clap_property_info_t *info)
{
    const struct shim *s = SHIM_OF(plugin);
    const struct lv2_patch_text *t;

    if (!info || index >= properties_count(plugin))
        return false;
    t = &s->lv2->texts[index];
    memset(info, 0, sizeof(*info));
    info->id = t->id;
    snprintf(info->symbol, sizeof(info->symbol), "%s", t->symbol);
    snprintf(info->name, sizeof(info->name), "%s", t->name);
    info->kind = t->is_path ? OMX_CLAP_PROPERTY_PATH : OMX_CLAP_PROPERTY_STRING;
    info->flags = OMX_CLAP_PROPERTY_IS_WRITABLE | (t->readable ? OMX_CLAP_PROPERTY_IS_READABLE : 0u);
    return true;
}

/** org.openmixer.plugin-properties get_value: the text the plugin says the property holds, once it has answered for the
 * last load.
 * PRE: plugin is one of this factory; the main thread.
 * POST: the text's length, with the text in value when it fits capacity; -1 for a property that is not read back. */
static int32_t properties_get_value(const clap_plugin_t *plugin, clap_id id, char *value, uint32_t capacity)
{
    const struct shim *s = SHIM_OF(plugin);
    const uint32_t n = properties_count(plugin);
    char text[LV2_CORE_TEXT_MAX];
    uint32_t j, len;

    OMXC_PRE(plugin != NULL);
    for (j = 0; j < n && s->lv2->texts[j].id != id; j++)
        ;
    if (j == n || !s->lv2->texts[j].readable || !s->in)
        return -1;
    lv2_instance_restored_wait(s->in);
    len = lv2_instance_text_get(s->in, j, text, sizeof(text));
    if (len >= sizeof(text))
        len = sizeof(text) - 1u;
    if (value && len < capacity)
    {
        memcpy(value, text, len);
        value[len] = '\0';
    }
    OMXC_POST(len < sizeof(text));
    return (int32_t)len;
}

static const omx_clap_plugin_properties_t g_properties = { properties_count, properties_get_info, properties_get_value };

/* org.openmixer.live-load/1: lv2_instance_state_take gives a state beside run() or between two blocks, never needing the
 * host to stop the blocks */
static const char LIVE_LOAD = 1;

/** clap_plugin.get_extension: the CLAP extensions the adapter answers for this plugin, and the house's own.
 * PRE: plugin is one of this factory and id is not NULL.
 * POST: none (a pointer that lasts as long as the plugin, or NULL for an extension it does not have). */
static const void *plugin_get_extension(const clap_plugin_t *plugin, const char *id)
{
    OMXC_PRE(plugin != NULL && id != NULL);
    if (!strcmp(id, OMX_CLAP_EXT_LIVE_LOAD))
        return &LIVE_LOAD;
    if (!strcmp(id, OMX_CLAP_EXT_PROPERTIES))
        return &g_properties;
    if (!strcmp(id, OMX_CLAP_EXT_PARAM_CONTRACT))
        return SHIM_OF(plugin)->contracted ? &g_contract : NULL;
    if (!strcmp(id, OMX_CLAP_EXT_RESOURCE_HINTS_DRAFT))
        return !SHIM_OF(plugin)->lv2->hints_why && SHIM_OF(plugin)->lv2->hints.declared ? &g_resource_hints : NULL;
    if (!strcmp(id, CLAP_EXT_PARAMS))
        return &g_params;
    if (!strcmp(id, CLAP_EXT_LATENCY))
        return &g_latency;
    if (!strcmp(id, CLAP_EXT_AUDIO_PORTS))
        return &g_audio_ports;
    if (!strcmp(id, CLAP_EXT_STATE))
        return &g_state;
    if (!strcmp(id, CLAP_EXT_PRESET_LOAD))
        return &g_preset_load;
    if (!strcmp(id, CLAP_EXT_NOTE_PORTS))
        return &g_note_ports;
    // the layout extensions only where a port is of their kind: a plugin of none offers neither
    if ((!strcmp(id, CLAP_EXT_SURROUND) || !strcmp(id, CLAP_EXT_SURROUND_COMPAT)) && any_port_of(SHIM_OF(plugin)->lv2, LV2_PORT_SURROUND))
        return &g_surround;
    if ((!strcmp(id, CLAP_EXT_AMBISONIC) || !strcmp(id, CLAP_EXT_AMBISONIC_COMPAT)) && any_port_of(SHIM_OF(plugin)->lv2, LV2_PORT_AMBISONIC))
        return &g_ambisonic;
    return NULL;
}

/* the worker's counters, as clap.log lines on the main thread: CLAP has no counter extension */
static void plugin_on_main_thread(const clap_plugin_t *plugin)
{
    struct shim *s = SHIM_OF(plugin);
    struct lv2_counters c;
    char line[256];

    if (!atomic_exchange_explicit(&s->counters_moved, 0u, memory_order_relaxed))
        return;
    {
        const uint32_t refused = atomic_load_explicit(&s->fixed_refused, memory_order_relaxed);

        if (refused != s->fixed_refused_logged)
        {
            snprintf(line, sizeof(line), "lv2 fixed block: %u process() calls refused, their frame count not the activation's %u",
                     refused - s->fixed_refused_logged, s->max_frames);
            host_log(s->host, CLAP_LOG_WARNING, line);
            s->fixed_refused_logged = refused;
        }
    }
    lv2_instance_counters(s->in, &c);
    if (memcmp(&c, &s->logged, sizeof(c)) == 0)
        return;
    snprintf(line, sizeof(line),
             "lv2 counters: schedule_refused %u responses_refused %u respond_strikes %u map_on_audio %u schedule_off_audio %u log_on_audio %u patch_dropped %u midi_in_dropped %u make_path_refused %u",
             c.schedule_refused, c.responses_refused, c.respond_strikes, c.map_on_audio, c.schedule_off_audio, c.log_on_audio,
             c.patch_dropped, c.midi_in_dropped, c.make_path_refused);
    host_log(s->host, CLAP_LOG_WARNING, line);
    // a state:makePath refusal names its code, the last one's, as a refusal of its own
    if (c.make_path_refused != s->logged.make_path_refused)
        host_log(s->host, CLAP_LOG_ERROR, lv2_instance_make_path_why(s->in));
    s->logged = c;
}


/*
************************************************************************************************************************
*           LOCAL FUNCTIONS: THE FACTORY AND THE ENTRY
************************************************************************************************************************
*/

static struct slot *slot_of_factory(const clap_plugin_factory_t *factory)
{
    return (struct slot *)((const char *)factory - offsetof(struct slot, factory));
}

/* org.openmixer.resource-hints-factory.draft/0: what the TTL of the bundle's plugin `plugin_id` states, read from its
 * description, no instance made and no binary loaded. False as the instance's draft is: an unknown plugin, none stated,
 * or a refusal (its code answered by omx_clap_lv2_resource_hints_why once an instance exists). [main-thread], as
 * create_plugin is: the description is read through the one lilv world. */
static bool hints_factory_get(const omx_clap_resource_hints_factory_t *factory, const char *plugin_id, double sample_rate,
                              omx_resource_hints_t *hints)
{
    struct slot *slot = (struct slot *)((const char *)factory - offsetof(struct slot, hints));
    char why[LV2_CORE_WHY_MAX];
    struct lv2_plugin *lv2;
    bool stated;

    (void)sample_rate;  // the TTL's figures do not depend on it
    if (!plugin_id || !hints || !(lv2 = lv2_plugin_open(slot->bundle, plugin_id, why)))
        return false;
    stated = !lv2->hints_why && lv2->hints.declared;
    if (stated)
        *hints = lv2->hints;
    lv2_plugin_close(lv2);
    return stated;
}

/** The slot's invariant, for the end of every function that writes one.
 * PRE: `slot` is one of g_slots.
 * POST: none: a slot that breaks it ends the process. */
static void slot_check(const struct slot *slot)
{
    const uint32_t listed = atomic_load_explicit(&slot->listed, memory_order_relaxed);

    OMXC_PRE(slot >= g_slots && slot < g_slots + OMX_CLAP_LV2_BUNDLES);
    OMXC_INVARIANT(slot->refs ? slot->bundle && slot->descs && listed <= lv2_bundle_count(slot->bundle)
                              : !slot->bundle && !slot->descs && listed == 0);
}

/** [thread-safe] How many plugins the factory presents: those slot_list listed.
 * PRE: `factory` is a slot's.
 * POST: at most the plugins of the bundle, each with its descriptor whole. */
static uint32_t factory_count(const clap_plugin_factory_t *factory)
{
    struct slot *slot = slot_of_factory(factory);
    const uint32_t listed = atomic_load_explicit(&slot->listed, memory_order_acquire);

    OMXC_PRE(slot->bundle);
    OMXC_POST(listed <= lv2_bundle_count(slot->bundle));
    return listed;
}

/** [thread-safe] The descriptor at `index` of the list, the same one for the life of the entry.
 * PRE: `factory` is a slot's.
 * POST: NULL past the list. */
static const clap_plugin_descriptor_t *factory_descriptor(const clap_plugin_factory_t *factory, uint32_t index)
{
    struct slot *slot = slot_of_factory(factory);
    const clap_plugin_descriptor_t *desc = index < factory_count(factory) ? &slot->descs[index] : NULL;

    OMXC_PRE(slot->bundle);
    OMXC_POST(!desc || desc->id);
    return desc;
}

/** The descriptor the slot lists for `uri`, or NULL when it does not list it.
 * PRE: `slot` holds a bundle.
 * POST: one of `descs`, whose id is `uri`. */
static const clap_plugin_descriptor_t *slot_descriptor(const struct slot *slot, const char *uri)
{
    const uint32_t listed = atomic_load_explicit(&slot->listed, memory_order_acquire);
    const clap_plugin_descriptor_t *desc = NULL;
    uint32_t i;

    OMXC_PRE(slot->bundle && uri);
    for (i = 0; !desc && i < listed; i++)
        if (strcmp(slot->descs[i].id, uri) == 0)
            desc = &slot->descs[i];
    OMXC_POST(!desc || strcmp(desc->id, uri) == 0);
    return desc;
}

static void descriptor_fill(clap_plugin_descriptor_t *d, const char *uri, const char *name, int instrument)
{
    memset(d, 0, sizeof(*d));
    d->clap_version = (clap_version_t)CLAP_VERSION_INIT;
    d->id = uri;
    d->name = name;
    d->vendor = "";
    d->url = "";
    d->manual_url = "";
    d->support_url = "";
    d->version = "";
    d->description = "";
    d->features = instrument ? g_features_instrument : g_features;
}

/** [main-thread] The bundle's plugin `uri`, or every plugin of the bundle when it is NULL, into the list the slot's
 * factory presents. Listing one reads that plugin's description and no other's. The list only grows, and the count goes
 * up after the descriptor is whole, so another thread reads the list meanwhile.
 * PRE: `slot` holds a bundle and the room of `descs`.
 * POST: 0 and the plugin (each of them) is listed once; 1 when the bundle has no plugin `uri`; -1 when memory runs out. */
static int slot_list(struct slot *slot, const char *uri)
{
    const uint32_t count = lv2_bundle_count(slot->bundle);
    uint32_t i, listed = atomic_load_explicit(&slot->listed, memory_order_relaxed);
    int found = uri == NULL;

    OMXC_PRE(slot->bundle && slot->descs);
    for (i = 0; i < count && listed < count; i++)
    {
        const char *of = lv2_bundle_uri(slot->bundle, i);

        if (uri && strcmp(of, uri) != 0)
            continue;
        found = 1;
        if (slot_descriptor(slot, of))
            continue;
        if (lv2_bundle_describe(slot->bundle, i) != 0)
            return -1;
        descriptor_fill(&slot->descs[listed], of, lv2_bundle_name(slot->bundle, i), lv2_bundle_instrument(slot->bundle, i));
        atomic_store_explicit(&slot->listed, ++listed, memory_order_release);
    }
    found = found || slot_descriptor(slot, uri);
    slot_check(slot);
    OMXC_POST(uri ? !found || slot_descriptor(slot, uri) : listed == count);
    return found ? 0 : 1;
}

/** [main-thread] The bundle's plugin `id` over an LV2 instance of its own. One the factory did not list yet
 * (omx_clap_lv2_entry_of_plugin listed another) is listed.
 * PRE: `factory` is a slot's.
 * POST: the plugin, its descriptor its own and equal to the listed one; or NULL, the refusal logged to the host. */
static const clap_plugin_t *factory_create(const clap_plugin_factory_t *factory, const clap_host_t *host, const char *id)
{
    struct slot *slot = slot_of_factory(factory);
    const clap_plugin_descriptor_t *listed;
    char why[LV2_CORE_WHY_MAX];
    struct lv2_plugin *lv2;
    struct shim *s;

    OMXC_PRE(slot->bundle);
    g_last_refusal[0] = '\0';
    g_last_refusal_detail[0] = '\0';
    if (!host || !id || !clap_version_is_compatible(host->clap_version))
        return NULL;
    lv2 = lv2_plugin_open(slot->bundle, id, why);
    if (!lv2)
    {
        // a plugin refused for features it requires names them: which one is the whole question
        refuse_naming(host, why, lv2_plugin_missing_features());
        return NULL;
    }
    s = slot_list(slot, id) == 0 ? calloc(1, sizeof(*s)) : NULL;
    if (!s)
    {
        lv2_plugin_close(lv2);
        refuse(host, LV2_CODE_NO_REALISATION);
        return NULL;
    }
    listed = slot_descriptor(slot, id);
    s->lv2 = lv2;
    s->port_symbols = port_symbols_usable(lv2);
    s->host = host;
    descriptor_fill(&s->desc, lv2->uri, lv2->uri, 0);
    s->name = strdup(listed->name);
    s->desc.features = listed->features;
    if (s->name)
        s->desc.name = s->name;     // the plugin may outlive the entry: its descriptor is its own
    s->plugin.desc = &s->desc;
    s->plugin.plugin_data = s;
    s->plugin.init = plugin_init;
    s->plugin.destroy = plugin_destroy;
    s->plugin.activate = plugin_activate;
    s->plugin.deactivate = plugin_deactivate;
    s->plugin.start_processing = plugin_start_processing;
    s->plugin.stop_processing = plugin_stop_processing;
    s->plugin.reset = plugin_reset;
    s->plugin.process = plugin_process;
    s->plugin.get_extension = plugin_get_extension;
    s->plugin.on_main_thread = plugin_on_main_thread;
    OMXC_POST(strcmp(s->desc.id, id) == 0 && s->desc.features == listed->features);
    return &s->plugin;
}

/*
************************************************************************************************************************
*           LOCAL FUNCTIONS: THE PRESET-DISCOVERY FACTORY
************************************************************************************************************************
*/

/*
 * A bundle's presets as CLAP lists them: one provider whose one location is the bundle itself (a PLUGIN location, so
 * nothing is read from a path), and each pset:Preset applying to one of the bundle's plugins a preset of it, named by
 * its rdfs:label, its URI the load key clap.preset-load takes (preset_from_location), for the plugin whose descriptor id
 * is the plugin's URI.
 */
#define LV2_PRESET_PROVIDER "org.openmixer.lv2.pset"

static const clap_preset_discovery_provider_descriptor_t g_presets_desc = { CLAP_VERSION_INIT, LV2_PRESET_PROVIDER, "LV2 presets",
                                                                            "omx-clap-host" };

struct preset_provider
{
    clap_preset_discovery_provider_t provider;
    const clap_preset_discovery_indexer_t *indexer;
    struct slot *slot;
};

static struct slot *slot_of_presets(const clap_preset_discovery_factory_t *factory)
{
    return (struct slot *)((const char *)factory - offsetof(struct slot, presets));
}

static bool provider_init(const clap_preset_discovery_provider_t *provider)
{
    const struct preset_provider *p = provider->provider_data;
    const clap_preset_discovery_location_t bundle = { CLAP_PRESET_DISCOVERY_IS_FACTORY_CONTENT, "bundle",
                                                      CLAP_PRESET_DISCOVERY_LOCATION_PLUGIN, NULL };

    return p->indexer->declare_location(p->indexer, &bundle);
}

static void provider_destroy(const clap_preset_discovery_provider_t *provider)
{
    free(provider->provider_data);
}

static int provider_preset(void *ctx, const char *plugin_uri, const char *preset_uri, const char *label)
{
    const clap_preset_discovery_metadata_receiver_t *r = ctx;
    const clap_universal_plugin_id_t id = { "clap", plugin_uri };

    if (!r->begin_preset(r, label, preset_uri))
        return 1;
    r->add_plugin_id(r, &id);
    return 0;
}

static bool provider_get_metadata(const clap_preset_discovery_provider_t *provider, uint32_t kind, const char *location,
                                  const clap_preset_discovery_metadata_receiver_t *receiver)
{
    const struct preset_provider *p = provider->provider_data;

    (void)location;
    if (kind != CLAP_PRESET_DISCOVERY_LOCATION_PLUGIN || !receiver)
        return false;
    return lv2_bundle_presets(p->slot->bundle, provider_preset, (void *)receiver) >= 0;
}

static const void *provider_get_extension(const clap_preset_discovery_provider_t *provider, const char *id)
{
    (void)provider;
    (void)id;
    return NULL;
}

static uint32_t presets_count(const clap_preset_discovery_factory_t *factory)
{
    (void)factory;
    return 1;
}

static const clap_preset_discovery_provider_descriptor_t *presets_descriptor(const clap_preset_discovery_factory_t *factory, uint32_t index)
{
    (void)factory;
    return index == 0 ? &g_presets_desc : NULL;
}

static const clap_preset_discovery_provider_t *presets_create(const clap_preset_discovery_factory_t *factory,
                                                              const clap_preset_discovery_indexer_t *indexer, const char *id)
{
    struct preset_provider *p;

    if (!indexer || !id || strcmp(id, LV2_PRESET_PROVIDER) != 0 || !(p = calloc(1, sizeof(*p))))
        return NULL;
    p->indexer = indexer;
    p->slot = slot_of_presets(factory);
    p->provider = (clap_preset_discovery_provider_t){ &g_presets_desc, p, provider_init, provider_destroy, provider_get_metadata,
                                                      provider_get_extension };
    return &p->provider;
}

static bool entry_init(const char *path)
{
    (void)path;
    return true;
}

static void entry_deinit(void)
{
}

static const void *slot_factory(uint32_t index, const char *id)
{
    if (index >= OMX_CLAP_LV2_BUNDLES || !g_slots[index].refs || !id)
        return NULL;
    if (!strcmp(id, CLAP_PRESET_DISCOVERY_FACTORY_ID))
        return &g_slots[index].presets;
    if (!strcmp(id, OMX_CLAP_RESOURCE_HINTS_FACTORY_ID_DRAFT))
        return &g_slots[index].hints;
    if (strcmp(id, CLAP_PLUGIN_FACTORY_ID) != 0)
        return NULL;
    return &g_slots[index].factory;
}

/* one get_factory per slot: CLAP's names no entry */
#define GET_FACTORY(a, b) \
    static const void *get_factory_##a##_##b(const char *id) { return slot_factory(a * 8u + b, id); }
#define GET_FACTORY_ROW(a) \
    GET_FACTORY(a, 0) GET_FACTORY(a, 1) GET_FACTORY(a, 2) GET_FACTORY(a, 3) \
    GET_FACTORY(a, 4) GET_FACTORY(a, 5) GET_FACTORY(a, 6) GET_FACTORY(a, 7)
GET_FACTORY_ROW(0) GET_FACTORY_ROW(1) GET_FACTORY_ROW(2) GET_FACTORY_ROW(3)
GET_FACTORY_ROW(4) GET_FACTORY_ROW(5) GET_FACTORY_ROW(6) GET_FACTORY_ROW(7)
#define GET_FACTORY_REF(a) \
    get_factory_##a##_0, get_factory_##a##_1, get_factory_##a##_2, get_factory_##a##_3, \
    get_factory_##a##_4, get_factory_##a##_5, get_factory_##a##_6, get_factory_##a##_7
static const void *(*const g_get_factory[OMX_CLAP_LV2_BUNDLES])(const char *) =
{
    GET_FACTORY_REF(0), GET_FACTORY_REF(1), GET_FACTORY_REF(2), GET_FACTORY_REF(3),
    GET_FACTORY_REF(4), GET_FACTORY_REF(5), GET_FACTORY_REF(6), GET_FACTORY_REF(7),
};


/*
************************************************************************************************************************
*           GLOBAL FUNCTIONS
************************************************************************************************************************
*/

int omx_clap_lv2_configure(const omx_clap_lv2_config_t *cfg, char why[OMX_CLAP_LV2_WHY_MAX])
{
    struct lv2_core_config config;
    char core_why[LV2_CORE_WHY_MAX];

    if (!cfg)
    {
        why_set(why, LV2_CODE_NO_REALISATION);
        return -1;
    }
    if (g_configured && cfg->latency_hold_ms != g_latency_hold_ms)
    {
        why_set(why, "lv2.configure.once");
        return -1;
    }
    config.features = cfg->features;
    config.worker_poll_us = cfg->worker_poll_us;
    config.worker_ring_bytes = cfg->worker_ring_bytes;
    config.atom_buffer_bytes = cfg->atom_buffer_bytes;
    config.lilv_soname = cfg->lilv_soname;
    config.state_root = cfg->state_root;
    if (lv2_core_configure(&config, core_why) != 0)
    {
        why_set(why, core_why);
        return -1;
    }
    g_latency_hold_ms = cfg->latency_hold_ms;
    g_configured = 1;
    why_set(why, "");
    return 0;
}

/* lv2.h */
int omx_clap_lv2_ready(void)
{
    struct pc_sha256 s;
    char hex[65];
    int rc;

    OMXC_PRE(g_configured);
    rc = lv2_core_lilv_ready();
    pc_sha256_init(&s);
    if (pc_sha256_hex(&s, hex) != 0)
        rc = -1;
    OMXC_POST(rc != 0 || lv2_core_lilv_loaded());
    return rc;
}

int omx_clap_lv2_feature_options(const struct omx_lv2_feature_options *o, char why[OMX_CLAP_LV2_WHY_MAX])
{
    char core_why[LV2_CORE_WHY_MAX];

    if (lv2_core_feature_options_set(o, core_why) != 0)
    {
        why_set(why, core_why);
        return -1;
    }
    why_set(why, "");
    return 0;
}

/** [main-thread] The slot of the bundle at `bundle_path`, with one reference more: the one it has, or a free one that
 * lists nothing yet.
 * PRE: none (a bundle that cannot be read, or no slot left, is refused).
 * POST: the slot, or NULL with `why` naming the refusal. */
static struct slot *slot_ref(const char *bundle_path, char why[OMX_CLAP_LV2_WHY_MAX])
{
    struct slot *slot = NULL;
    struct lv2_bundle *bundle;
    char core_why[LV2_CORE_WHY_MAX];
    uint32_t i;

    if (!g_configured)
    {
        why_set(why, LV2_CODE_NO_REALISATION);
        return NULL;
    }
    bundle = lv2_bundle_ref(bundle_path, core_why);
    if (!bundle)
    {
        why_set(why, core_why);
        return NULL;
    }
    for (i = 0; i < OMX_CLAP_LV2_BUNDLES; i++)
    {
        if (g_slots[i].refs && g_slots[i].bundle == bundle)
        {
            lv2_bundle_unref(bundle);       // the slot holds the bundle once
            g_slots[i].refs++;
            slot_check(&g_slots[i]);
            return &g_slots[i];
        }
        if (!slot && !g_slots[i].refs)
            slot = &g_slots[i];
    }
    if (!slot || !(slot->descs = calloc(lv2_bundle_count(bundle), sizeof(*slot->descs))))
    {
        lv2_bundle_unref(bundle);
        why_set(why, LV2_CODE_NO_REALISATION);
        return NULL;
    }
    slot->bundle = bundle;
    slot->refs = 1;
    slot->entry.clap_version = (clap_version_t)CLAP_VERSION_INIT;
    slot->entry.init = entry_init;
    slot->entry.deinit = entry_deinit;
    slot->entry.get_factory = g_get_factory[slot - g_slots];
    slot->factory.get_plugin_count = factory_count;
    slot->factory.get_plugin_descriptor = factory_descriptor;
    slot->factory.create_plugin = factory_create;
    slot->presets.count = presets_count;
    slot->presets.get_descriptor = presets_descriptor;
    slot->presets.create = presets_create;
    slot->hints.get = hints_factory_get;
    slot_check(slot);
    OMXC_POST(slot->refs == 1 && atomic_load_explicit(&slot->listed, memory_order_relaxed) == 0);
    return slot;
}

/** The entry of a bundle whose factory lists `uri`, or all of the bundle when it is NULL: the two public calls.
 * PRE: none.
 * POST: the entry with one reference more and `why` empty; or NULL with none taken, `why` empty when the bundle is read
 * and has no plugin `uri`, a code otherwise. */
static const clap_plugin_entry_t *entry_listing(const char *bundle_path, const char *uri, char why[OMX_CLAP_LV2_WHY_MAX])
{
    struct slot *slot = slot_ref(bundle_path, why);
    int listed;

    if (!slot)
        return NULL;
    listed = slot_list(slot, uri);
    why_set(why, listed < 0 ? LV2_CODE_NO_REALISATION : "");
    if (listed != 0)
    {
        omx_clap_lv2_entry_release(&slot->entry);
        return NULL;
    }
    OMXC_POST(!uri || slot_descriptor(slot, uri));
    return &slot->entry;
}

/** [main-thread] The entry of a bundle, every plugin of it listed (lv2.h).
 * PRE: none (a bundle that cannot be read is refused).
 * POST: an entry that can be asked for its factory, or NULL with `why`. */
const clap_plugin_entry_t *omx_clap_lv2_entry(const char *bundle_path, char why[OMX_CLAP_LV2_WHY_MAX])
{
    const clap_plugin_entry_t *entry = entry_listing(bundle_path, NULL, why);

    OMXC_POST(!entry || entry->get_factory);
    return entry;
}

/** [main-thread] The entry of a bundle, its plugin `uri` listed (lv2.h).
 * PRE: `uri` is a plugin's.
 * POST: an entry that can be asked for its factory, or NULL, with `why` empty when the bundle has no such plugin. */
const clap_plugin_entry_t *omx_clap_lv2_entry_of_plugin(const char *bundle_path, const char *uri, char why[OMX_CLAP_LV2_WHY_MAX])
{
    const clap_plugin_entry_t *entry;

    OMXC_PRE(uri);
    entry = entry_listing(bundle_path, uri, why);
    OMXC_POST(!entry || entry->get_factory);
    return entry;
}

int omx_clap_lv2_entry_preset_uris(const clap_plugin_entry_t *entry, omx_clap_lv2_preset_uri_fn fn, void *ctx)
{
    int walked = -1;
    uint32_t i;

    for (i = 0; entry && i < OMX_CLAP_LV2_BUNDLES; i++)
        if (g_slots[i].refs && &g_slots[i].entry == entry)
        {
            walked = lv2_bundle_preset_uris(g_slots[i].bundle, fn, ctx);
            break;
        }
    OMXC_POST(walked >= -1);
    return walked;
}

int omx_clap_lv2_load_data(const char *bundle_path)
{
    return g_configured ? lv2_world_load_data(bundle_path) : -1;
}

/** [main-thread] One reference of the entry given back; the last one frees its slot.
 * PRE: none (NULL and an entry that is not held are left alone).
 * POST: the slot is free when nothing holds the entry. */
void omx_clap_lv2_entry_release(const clap_plugin_entry_t *entry)
{
    uint32_t i;

    OMXC_PRE(!entry || entry->get_factory);
    for (i = 0; entry && i < OMX_CLAP_LV2_BUNDLES; i++)
    {
        struct slot *slot = &g_slots[i];

        if (!slot->refs || &slot->entry != entry || --slot->refs > 0)
            continue;
        free(slot->descs);
        lv2_bundle_unref(slot->bundle);     // a plugin still open holds its own reference
        memset(slot, 0, sizeof(*slot));
        slot_check(slot);
        OMXC_POST(!slot->refs);
        return;
    }
}

void omx_clap_lv2_rate_set(double rate)
{
    lv2_core_rate_set(rate);
}

const char *omx_clap_lv2_last_refusal_detail(void)
{
    return g_last_refusal_detail;
}

const char *omx_clap_lv2_last_refusal(void)
{
    return g_last_refusal;
}

/** Whether `symbol`, the symbol of patch parameter `j`, is a control port's or an earlier patch parameter's: such a one
 * is not presented by its symbol (lv2-as-clap-adapter §9.1), so one symbol never names two parameters.
 * PRE: `s` an adapter's plugin with its lv2 plugin, `j` < its patch count, `symbol` not NULL.
 * POST: true when a control port or a patch parameter before `j` has `symbol` (so never when there is neither); false
 * otherwise. */
static bool patch_symbol_taken(const struct shim *s, uint32_t j, const char *symbol)
{
    bool taken = false;
    uint32_t i;

    assert(s && s->lv2 && symbol && j < s->lv2->n_patches);
    for (i = 0; !taken && i < s->lv2->n_controls; i++)
        taken = s->lv2->controls[i].symbol && strcmp(s->lv2->controls[i].symbol, symbol) == 0;
    for (i = 0; !taken && i < j; i++)
        taken = s->lv2->patches[i].symbol && strcmp(s->lv2->patches[i].symbol, symbol) == 0;
    assert(!taken || s->lv2->n_controls > 0 || j > 0);
    return taken;
}

/** The symbol a host names parameter `id` by (lv2.h).
 * PRE: none (a NULL plugin, one the adapter did not create, or an id that is no parameter's answers NULL).
 * POST: a control port's lv2:symbol, or a numeric patch parameter's (its lv2:symbol, else lilv's from its URI) unless
 * a control port or an earlier patch parameter has it; NULL otherwise. Owned by the adapter, alive with the plugin. */
const char *omx_clap_lv2_param_symbol(const clap_plugin_t *plugin, clap_id id)
{
    const struct shim *s = plugin && plugin->process == plugin_process && plugin->plugin_data ? SHIM_OF(plugin) : NULL;
    const int32_t k = s && s->control_of_port ? control_of_id(s, id) : -1;
    const int32_t j = s && k < 0 ? patch_of_id(s, id) : -1;
    const char *symbol = NULL;

    if (k >= 0)
        symbol = s->lv2->controls[k].symbol;
    else if (j >= 0 && s->lv2->patches[j].symbol && !patch_symbol_taken(s, (uint32_t)j, s->lv2->patches[j].symbol))
        symbol = s->lv2->patches[j].symbol;
    assert(!symbol || k >= 0 || j >= 0);
    return symbol;
}

const char *omx_clap_lv2_port_symbol(const clap_plugin_t *plugin, bool is_input, clap_id port, uint32_t channel)
{
    const struct shim *s = plugin && plugin->process == plugin_process && plugin->plugin_data ? SHIM_OF(plugin) : NULL;

    return s && s->port_symbols ? port_symbol_at(s->lv2, is_input, port, channel) : NULL;
}

/** The lv2:symbol of the plugin's MIDI port of that side, the name a host gives its note port (lv2.h).
 * PRE: none (a NULL plugin, or one the adapter did not create, answers NULL).
 * POST: a symbol that is not empty and is shorter than OMX_CLAP_LV2_PORT_SYMBOL_SIZE, or NULL. */
const char *omx_clap_lv2_note_port_symbol(const clap_plugin_t *plugin, bool is_input)
{
    const struct shim *s = plugin && plugin->process == plugin_process && plugin->plugin_data ? SHIM_OF(plugin) : NULL;
    const char *symbol = s ? note_port_symbol(s->lv2, is_input) : NULL;

    OMXC_POST(!symbol || (symbol[0] != '\0' && strlen(symbol) < OMX_CLAP_LV2_PORT_SYMBOL_SIZE));
    return symbol;
}

const char *omx_clap_lv2_resource_hints_why(const clap_plugin_t *plugin)
{
    const struct shim *s = plugin && plugin->process == plugin_process && plugin->plugin_data ? SHIM_OF(plugin) : NULL;

    if (!s || !s->lv2)
        return NULL;
    return s->lv2->hints_why ? s->lv2->hints_why : "";
}

void omx_clap_lv2_worker_quiesce(const clap_plugin_t *plugin)
{
    if (plugin && plugin->plugin_data)
        lv2_instance_worker_quiesce(SHIM_OF(plugin)->in);
}

/** The host's writes waited for, as <omx-clap/lv2.h> has it.
 * PRE: none (a plugin of another maker has nothing to wait for).
 * POST: 0 or -1. */
int omx_clap_lv2_settle(const clap_plugin_t *plugin, uint32_t timeout_us)
{
    const struct shim *s = plugin && plugin->process == plugin_process && plugin->plugin_data ? SHIM_OF(plugin) : NULL;
    const int ret = s && s->in ? lv2_instance_settle(s->in, timeout_us) : 0;

    OMXC_POST(ret == 0 || ret == -1);
    return ret;
}

uint32_t omx_clap_lv2_saved_dir(const clap_plugin_t *plugin, char *buf, uint32_t size)
{
    const struct shim *s = plugin && plugin->process == plugin_process && plugin->plugin_data ? SHIM_OF(plugin) : NULL;
    const char *dir = s && s->in ? lv2_instance_saved_dir(s->in) : "";

    if (buf && size)
        snprintf(buf, size, "%s", dir);
    return (uint32_t)strlen(dir);
}

/** The preset saved, as <omx-clap/lv2.h> has it.
 * PRE: none (a plugin of another maker and the words lv2_instance_preset_save refuses answer -1).
 * POST: 0 with the preset in the bundle, or -1. */
int omx_clap_lv2_preset_save(const clap_plugin_t *plugin, const char *bundle_dir, const char *file, const char *label)
{
    const struct shim *s = plugin && plugin->process == plugin_process && plugin->plugin_data ? SHIM_OF(plugin) : NULL;

    const int rc = s && s->in ? lv2_instance_preset_save(s->in, bundle_dir, file, label) : -1;

    OMXC_POST(rc == 0 || rc == -1);
    return rc;
}

/** The host's bypass told to the presets, as <omx-clap/lv2.h> has it.
 * PRE: none (a plugin of another maker is left alone).
 * POST: omx_clap_lv2_bypass_stated answers `value`. */
void omx_clap_lv2_bypass_state(const clap_plugin_t *plugin, float value)
{
    const struct shim *s = plugin && plugin->process == plugin_process && plugin->plugin_data ? SHIM_OF(plugin) : NULL;
    struct lv2_instance *lv2 = s ? s->in : NULL;

    if (lv2)
        lv2_instance_bypass_state(lv2, value);
    OMXC_POST(!lv2 || isnan(lv2_instance_bypass_stated(lv2)) == isnan(value));
}

/** The plugin's own bypass port as the preset applied last states it, as <omx-clap/lv2.h> has it.
 * PRE: none (a plugin of another maker answers NAN).
 * POST: the value, or NAN. */
float omx_clap_lv2_bypass_stated(const clap_plugin_t *plugin)
{
    const struct shim *s = plugin && plugin->process == plugin_process && plugin->plugin_data ? SHIM_OF(plugin) : NULL;
    const struct lv2_instance *lv2 = s ? s->in : NULL;
    const float value = lv2 ? lv2_instance_bypass_stated(lv2) : NAN;

    OMXC_POST(lv2 || isnan(value));
    return value;
}

int omx_clap_lv2_abi_clobber(const clap_plugin_t *plugin, struct omx_abi_clobber *out)
{
    const struct shim *s = plugin && plugin->process == plugin_process && plugin->plugin_data ? SHIM_OF(plugin) : NULL;

    return s && s->in ? lv2_instance_abi_clobber(s->in, out) : 0;
}

int omx_clap_lv2_preset_ready(const clap_plugin_t *plugin)
{
    const struct shim *s = plugin && plugin->process == plugin_process && plugin->plugin_data ? SHIM_OF(plugin) : NULL;
    const int there = s ? lv2_instance_preset_ready(s->in) : 0;

    OMXC_POST(there == 0 || s);
    return there;
}

int omx_clap_lv2_saved_drop(const char *saved_dir, char why[OMX_CLAP_LV2_WHY_MAX])
{
    char core_why[LV2_CORE_WHY_MAX];

    if (lv2_saved_drop(saved_dir, core_why) != 0)
    {
        why_set(why, core_why);
        return -1;
    }
    why_set(why, "");
    return 0;
}

/* the shim of a plugin this adapter created, NULL for any other */
static struct shim *shim_of_any(const clap_plugin_t *plugin)
{
    return plugin && plugin->process == plugin_process && plugin->plugin_data ? SHIM_OF(plugin) : NULL;
}

/* the index of text property `uri`, or -1 */
static int32_t text_of_uri(const struct shim *s, const char *uri)
{
    uint32_t j;

    for (j = 0; s && uri && j < s->lv2->n_texts; j++)
        if (strcmp(s->lv2->texts[j].uri, uri) == 0)
            return (int32_t)j;
    return -1;
}

void omx_clap_lv2_state_folder_set(const char *dir)
{
    lv2_core_state_folder_set(dir);
}

int omx_clap_lv2_path_roots(uint32_t n, const char *const *names, const char *const *dirs, char why[OMX_CLAP_LV2_WHY_MAX])
{
    assert(n == 0 || (names && dirs));
    if (lv2_core_path_roots_set(n, names, dirs) == 0)
        return 0;
    if (why)
        snprintf(why, OMX_CLAP_LV2_WHY_MAX, "lv2.path-roots.invalid");
    return -1;
}

bool omx_clap_lv2_patch_param_id(const clap_plugin_t *plugin, const char *uri, clap_id *id)
{
    const struct shim *s = shim_of_any(plugin);
    uint32_t j;

    for (j = 0; s && uri && id && j < s->lv2->n_patches; j++)
        if (strcmp(s->lv2->patches[j].uri, uri) == 0)
        {
            *id = s->lv2->patches[j].id;
            return true;
        }
    return false;
}

uint32_t omx_clap_lv2_patch_text_count(const clap_plugin_t *plugin)
{
    const struct shim *s = shim_of_any(plugin);

    return s ? s->lv2->n_texts : 0;
}

bool omx_clap_lv2_patch_text_info(const clap_plugin_t *plugin, uint32_t index, omx_clap_lv2_text_info_t *info)
{
    const struct shim *s = shim_of_any(plugin);

    if (!s || !info || index >= s->lv2->n_texts)
        return false;
    info->uri = s->lv2->texts[index].uri;
    info->name = s->lv2->texts[index].name;
    info->is_path = s->lv2->texts[index].is_path;
    info->max_bytes = lv2_plugin_text_limit(s->lv2);
    return true;
}

int omx_clap_lv2_patch_text_set(const clap_plugin_t *plugin, const char *uri, const char *value, char why[OMX_CLAP_LV2_WHY_MAX])
{
    struct shim *s = shim_of_any(plugin);
    const int32_t j = text_of_uri(s, uri);
    char core_why[LV2_CORE_WHY_MAX];

    if (j < 0 || !s->in)
    {
        why_set(why, LV2_CODE_PATCH_NOT_WRITABLE);
        return -1;
    }
    if (lv2_instance_text_set(s->in, (uint32_t)j, value, core_why) != 0)
    {
        why_set(why, core_why);
        return -1;
    }
    why_set(why, "");
    return 0;
}

bool omx_clap_lv2_patch_text_ask(const clap_plugin_t *plugin, const char *uri, uint32_t *reports)
{
    struct shim *s = shim_of_any(plugin);
    const int32_t j = text_of_uri(s, uri);

    if (j < 0 || !s->in)
        return false;
    if (reports)
        *reports = lv2_instance_text_ask(s->in, (uint32_t)j);
    else
        (void)lv2_instance_text_ask(s->in, (uint32_t)j);
    return true;
}

uint32_t omx_clap_lv2_patch_text_reports(const clap_plugin_t *plugin, const char *uri)
{
    const struct shim *s = shim_of_any(plugin);
    const int32_t j = text_of_uri(s, uri);

    return j < 0 || !s->in ? 0 : lv2_instance_text_reports(s->in, (uint32_t)j);
}

uint32_t omx_clap_lv2_patch_text_get(const clap_plugin_t *plugin, const char *uri, char *buf, uint32_t size)
{
    const struct shim *s = shim_of_any(plugin);
    const int32_t j = text_of_uri(s, uri);

    if (j < 0 || !s->in)
    {
        if (buf && size)
            buf[0] = '\0';
        return 0;
    }
    return lv2_instance_text_get(s->in, (uint32_t)j, buf, size);
}
