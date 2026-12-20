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
 * A plugin built for the curve verbs (curve_bind, curve_points: plugin-hostd-protocol's doc/protocol.md, Curves), which
 * the worker draws with omx-dsp's omx_curve_points over the values its parameters hold. A stereo passthrough that keeps
 * every value the host sets, by an event in process() or in flush(), and answers it back through get_value:
 *   org.omx-clap-host.test.curve   parameters, each id its index:
 *     0 threshold  -60..0 dB, default -20      2 knee    0..24 dB, default 6
 *     1 ratio      1..20, default 2            3 makeup  -12..24 dB, default 0
 *     then CURVE_BANDS (32) EQ bands, band b's five at 4 + 5b: type (stepped enumeration 0..5, the shapes bell, low
 *     shelf, high shelf, notch, all-pass 1st and 2nd, default bell), freq (20..20000 Hz, default 1000), gain (-15..15 dB,
 *     default 0), q (0.1..10, default 1) and on (stepped 0..1, default off).
 * It serves org.openmixer.param-contract/1 over all of them: the symbols threshold, ratio, knee, makeup and b<n>_type, _freq,
 * _gain, _q, _on (n from 1); dB for the levels, ratio for the ratio, Hz for a frequency, none for the rest; a frequency
 * log, a type and an on stepped (step 1), the rest linear and continuous. CONTRACT_FINGERPRINT is the SHA-256 of its
 * canonical serialisation (omx-clap/ext.h), which a host recomputes and refuses the contract on a mismatch.
 * It publishes a panel (org.openmixer.panel-description/1, family dynamics): two sections, "dynamics" and "eq";
 * threshold a fader and ratio a knob of dynamics, band 1's on a switch of eq and band 1's gain a knob of eq shown while
 * band 1 is on (visible_param_id 8, mask 2); one role, threshold; no display and no placement default. It serves no
 * clap.mini-curve-display/3 and no control layout: plugin-hostd's describe of it reads only what the panel test asks.
 * So one instance binds a dynamics transfer curve and another an 8- or a 32-band EQ response, as a real compressor and
 * a real EQ do, with no plugin of any product installed (plugin-hostd's curve test; a test lives in the repo of what it
 * checks, owner ruling 2026-12-17). The values are plain doubles, set on the thread that runs process() or flush() and
 * read on the main thread: a test fixture's values, never a real plugin's.
 */

#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <clap/clap.h>

#include <omx-clap/ext.h>

#define ID_CURVE        "org.omx-clap-host.test.curve"
#define CURVE_BANDS     32u
#define DYNAMICS        4u
#define BAND_PARAMS     5u
#define PARAM_COUNT     (DYNAMICS + CURVE_BANDS * BAND_PARAMS)

static const char *const g_features[] = { CLAP_PLUGIN_FEATURE_AUDIO_EFFECT, NULL };
static const clap_plugin_descriptor_t g_desc = { CLAP_VERSION_INIT, ID_CURVE, "curve", "omx-clap-host", "", "", "", "0", "",
                                                 g_features };

static const struct { const char *name; double min, max, def; clap_param_info_flags flags; } g_dynamics[DYNAMICS] = {
    { "threshold", -60.0, 0.0, -20.0, CLAP_PARAM_IS_AUTOMATABLE },
    { "ratio", 1.0, 20.0, 2.0, CLAP_PARAM_IS_AUTOMATABLE },
    { "knee", 0.0, 24.0, 6.0, CLAP_PARAM_IS_AUTOMATABLE },
    { "makeup", -12.0, 24.0, 0.0, CLAP_PARAM_IS_AUTOMATABLE },
};
static const struct { const char *name; double min, max, def; clap_param_info_flags flags; } g_band[BAND_PARAMS] = {
    { "type", 0.0, 5.0, 0.0, CLAP_PARAM_IS_STEPPED | CLAP_PARAM_IS_ENUM | CLAP_PARAM_IS_AUTOMATABLE },
    { "freq", 20.0, 20000.0, 1000.0, CLAP_PARAM_IS_AUTOMATABLE },
    { "gain", -15.0, 15.0, 0.0, CLAP_PARAM_IS_AUTOMATABLE },
    { "q", 0.1, 10.0, 1.0, CLAP_PARAM_IS_AUTOMATABLE },
    { "on", 0.0, 1.0, 0.0, CLAP_PARAM_IS_STEPPED | CLAP_PARAM_IS_AUTOMATABLE },
};
#define CONTRACT_FINGERPRINT "89a302e7822bc49635600cd7a0087df6f3a419650acfbf630a00d9e4b7800940"
/* the contract's unit, scale and step of each dynamics parameter and of each band parameter, by the same index */
static const struct { uint32_t unit, scale; double step; } g_dynamics_contract[DYNAMICS] = {
    { OMX_CLAP_UNIT_DB, 0u, 0.0 }, { OMX_CLAP_UNIT_RATIO, 0u, 0.0 }, { OMX_CLAP_UNIT_DB, 0u, 0.0 }, { OMX_CLAP_UNIT_DB, 0u, 0.0 },
};
static const struct { uint32_t unit, scale; double step; } g_band_contract[BAND_PARAMS] = {
    { OMX_CLAP_UNIT_NONE, 2u, 1.0 }, { OMX_CLAP_UNIT_HZ, 1u, 0.0 }, { OMX_CLAP_UNIT_DB, 0u, 0.0 }, { OMX_CLAP_UNIT_NONE, 0u, 0.0 },
    { OMX_CLAP_UNIT_NONE, 2u, 1.0 },
};
/* the panel; widget codes are omx-panel's PANEL_WIDGETS (1 knob, 2 fader, 3 switch), family 2 dynamics */
#define PANEL_FINGERPRINT "c0ffee00c0ffee00c0ffee00c0ffee00c0ffee00c0ffee00c0ffee00c0ffee00"
static const omx_clap_panel_description_section_t g_sections[] = {
    { "dynamics", "panel.section.dynamics", "Dynamics" },
    { "eq", "panel.section.eq", "EQ" },
};
static const omx_clap_panel_description_control_t g_controls[] = {
    { 0, 0, 2, "panel.threshold", "Threshold", CLAP_INVALID_ID, 0 },
    { 1, 0, 1, "panel.ratio", "Ratio", CLAP_INVALID_ID, 0 },
    { 8, 1, 3, "panel.band_on", "Band 1", CLAP_INVALID_ID, 0 },
    { 6, 1, 1, "panel.band_gain", "Band 1 gain", 8, 0x2 },
};
static const omx_clap_panel_description_role_t g_roles[] = {
    { "threshold", 0, 0 },
};
/* each table's rows and their size, by its OMX_CLAP_PANEL_TABLES code; no display, no placement default */
static const struct { const void *rows; uint32_t count; size_t size; } g_tables[] = {
    { g_sections, sizeof(g_sections) / sizeof(g_sections[0]), sizeof(g_sections[0]) },
    { g_controls, sizeof(g_controls) / sizeof(g_controls[0]), sizeof(g_controls[0]) },
    { g_roles, sizeof(g_roles) / sizeof(g_roles[0]), sizeof(g_roles[0]) },
    { NULL, 0, sizeof(omx_clap_panel_description_display_t) },
    { NULL, 0, sizeof(omx_clap_panel_description_default_t) },
};
#define TABLE_COUNT (sizeof(g_tables) / sizeof(g_tables[0]))

static const char *const g_shapes[] = { "Bell", "Low Shelf", "High Shelf", "Notch", "All-pass 1st", "All-pass 2nd" };

typedef struct FAKE_CURVE_T {
    clap_plugin_t plugin;
    double values[PARAM_COUNT];
} fake_curve_t;

/* the parameter's name, range, default and flags; false past the last one */
static bool param_row(uint32_t id, char *name, size_t size, double *min, double *max, double *def, clap_param_info_flags *flags)
{
    uint32_t b, k;

    if (id >= PARAM_COUNT)
        return false;
    if (id < DYNAMICS)
    {
        snprintf(name, size, "%s", g_dynamics[id].name);
        *min = g_dynamics[id].min, *max = g_dynamics[id].max, *def = g_dynamics[id].def, *flags = g_dynamics[id].flags;
        return true;
    }
    b = (id - DYNAMICS) / BAND_PARAMS;
    k = (id - DYNAMICS) % BAND_PARAMS;
    snprintf(name, size, "b%u_%s", b + 1, g_band[k].name);
    *min = g_band[k].min, *max = g_band[k].max, *def = g_band[k].def, *flags = g_band[k].flags;
    return true;
}

/* every parameter value event of the list taken, clamped to its range */
static void take_events(fake_curve_t *p, const clap_input_events_t *in)
{
    uint32_t i, n = in ? in->size(in) : 0;

    for (i = 0; i < n; i++)
    {
        const clap_event_header_t *h = in->get(in, i);
        const clap_event_param_value_t *e = (const clap_event_param_value_t *)h;
        char name[CLAP_NAME_SIZE];
        double min, max, def, v;
        clap_param_info_flags flags;

        if (h->space_id != CLAP_CORE_EVENT_SPACE_ID || h->type != CLAP_EVENT_PARAM_VALUE
            || !param_row(e->param_id, name, sizeof(name), &min, &max, &def, &flags))
            continue;
        v = e->value < min ? min : e->value > max ? max : e->value;
        p->values[e->param_id] = v;
    }
}

static bool plugin_init(const clap_plugin_t *plugin) { (void)plugin; return true; }
static void plugin_destroy(const clap_plugin_t *plugin) { free((void *)plugin->plugin_data); }

static bool plugin_activate(const clap_plugin_t *plugin, double rate, uint32_t min_frames, uint32_t max_frames)
{
    (void)plugin;
    (void)rate;
    (void)min_frames;
    (void)max_frames;
    return true;
}

static void plugin_deactivate(const clap_plugin_t *plugin) { (void)plugin; }
static bool plugin_start_processing(const clap_plugin_t *plugin) { (void)plugin; return true; }
static void plugin_stop_processing(const clap_plugin_t *plugin) { (void)plugin; }
static void plugin_reset(const clap_plugin_t *plugin) { (void)plugin; }

static clap_process_status plugin_process(const clap_plugin_t *plugin, const clap_process_t *process)
{
    uint32_t c;

    take_events(plugin->plugin_data, process->in_events);
    for (c = 0; c < 2; c++)
        memcpy(process->audio_outputs[0].data32[c], process->audio_inputs[0].data32[c], process->frames_count * sizeof(float));
    return CLAP_PROCESS_CONTINUE;
}

static uint32_t params_count(const clap_plugin_t *plugin) { (void)plugin; return PARAM_COUNT; }

static bool params_get_info(const clap_plugin_t *plugin, uint32_t index, clap_param_info_t *info)
{
    (void)plugin;
    memset(info, 0, sizeof(*info));
    if (!param_row(index, info->name, sizeof(info->name), &info->min_value, &info->max_value, &info->default_value,
                   &info->flags))
        return false;
    info->id = index;
    if (index >= DYNAMICS)
        snprintf(info->module, sizeof(info->module), "Band %u", (index - DYNAMICS) / BAND_PARAMS + 1);
    return true;
}

static bool params_get_value(const clap_plugin_t *plugin, clap_id id, double *value)
{
    const fake_curve_t *p = plugin->plugin_data;

    if (id >= PARAM_COUNT)
        return false;
    *value = p->values[id];
    return true;
}

static bool params_value_to_text(const clap_plugin_t *plugin, clap_id id, double value, char *text, uint32_t size)
{
    (void)plugin;
    if (id >= PARAM_COUNT)
        return false;
    if (id >= DYNAMICS && (id - DYNAMICS) % BAND_PARAMS == 0)
    {
        int k = (int)value;

        if (k < 0 || k > 5 || (double)k != value)
            return false;
        snprintf(text, size, "%s", g_shapes[k]);
        return true;
    }
    snprintf(text, size, "%g", value);
    return true;
}

static bool params_text_to_value(const clap_plugin_t *plugin, clap_id id, const char *text, double *value)
{
    (void)plugin;
    if (id >= PARAM_COUNT)
        return false;
    return sscanf(text, "%lf", value) == 1;
}

static void params_flush(const clap_plugin_t *plugin, const clap_input_events_t *in, const clap_output_events_t *out)
{
    (void)out;
    take_events(plugin->plugin_data, in);
}

static uint32_t ports_count(const clap_plugin_t *plugin, bool is_input) { (void)plugin; (void)is_input; return 1; }

static bool ports_get(const clap_plugin_t *plugin, uint32_t index, bool is_input, clap_audio_port_info_t *info)
{
    (void)plugin;
    if (index != 0)
        return false;
    memset(info, 0, sizeof(*info));
    snprintf(info->name, sizeof(info->name), "%s 0", is_input ? "in" : "out");
    info->flags = CLAP_AUDIO_PORT_IS_MAIN;
    info->channel_count = 2;
    info->port_type = CLAP_PORT_STEREO;
    info->in_place_pair = CLAP_INVALID_ID;
    return true;
}

static uint32_t contract_version(const clap_plugin_t *plugin) { (void)plugin; return 1; }
static const char *contract_fingerprint(const clap_plugin_t *plugin) { (void)plugin; return CONTRACT_FINGERPRINT; }

/* the scale codes are omx-clap/param_scales.h's: 0 linear, 1 log, 2 stepped */
static bool contract_get(const clap_plugin_t *plugin, clap_id id, omx_clap_param_contract_entry_t *entry)
{
    char name[OMX_CLAP_PARAM_CONTRACT_SYMBOL_SIZE];
    double min, max, def;
    clap_param_info_flags flags;
    uint32_t k;

    (void)plugin;
    if (!param_row(id, name, sizeof(name), &min, &max, &def, &flags))
        return false;
    memset(entry, 0, sizeof(*entry));
    entry->param_id = id;
    snprintf(entry->symbol, sizeof(entry->symbol), "%s", name);
    if (id < DYNAMICS)
    {
        entry->unit = g_dynamics_contract[id].unit, entry->scale = g_dynamics_contract[id].scale;
        entry->step = g_dynamics_contract[id].step;
        return true;
    }
    k = (id - DYNAMICS) % BAND_PARAMS;
    entry->unit = g_band_contract[k].unit, entry->scale = g_band_contract[k].scale, entry->step = g_band_contract[k].step;
    return true;
}

static const omx_clap_plugin_param_contract_ext_t g_contract = { contract_version, contract_fingerprint, contract_get };

static const char *panel_fingerprint(const clap_plugin_t *plugin) { (void)plugin; return PANEL_FINGERPRINT; }
static uint32_t panel_family(const clap_plugin_t *plugin) { (void)plugin; return 2; }

static uint32_t panel_count(const clap_plugin_t *plugin, uint32_t table)
{
    (void)plugin;
    return table < TABLE_COUNT ? g_tables[table].count : 0;
}

static bool panel_get(const clap_plugin_t *plugin, uint32_t table, uint32_t index, void *out)
{
    (void)plugin;
    if (!out || table >= TABLE_COUNT || index >= g_tables[table].count)
        return false;
    memcpy(out, (const char *)g_tables[table].rows + (size_t)index * g_tables[table].size, g_tables[table].size);
    return true;
}

static const omx_clap_plugin_panel_description_ext_t g_panel = { panel_fingerprint, panel_family, panel_count, panel_get };

static const clap_plugin_params_t g_params = { params_count, params_get_info, params_get_value, params_value_to_text,
                                               params_text_to_value, params_flush };
static const clap_plugin_audio_ports_t g_ports = { ports_count, ports_get };

static const void *plugin_get_extension(const clap_plugin_t *plugin, const char *id)
{
    (void)plugin;
    if (!strcmp(id, CLAP_EXT_PARAMS))
        return &g_params;
    if (!strcmp(id, CLAP_EXT_AUDIO_PORTS))
        return &g_ports;
    if (!strcmp(id, OMX_CLAP_EXT_PARAM_CONTRACT))
        return &g_contract;
    if (!strcmp(id, OMX_CLAP_EXT_PANEL_DESCRIPTION))
        return &g_panel;
    return NULL;
}

static void plugin_on_main_thread(const clap_plugin_t *plugin) { (void)plugin; }

static uint32_t factory_count(const clap_plugin_factory_t *factory) { (void)factory; return 1; }

static const clap_plugin_descriptor_t *factory_descriptor(const clap_plugin_factory_t *factory, uint32_t index)
{
    (void)factory;
    return index == 0 ? &g_desc : NULL;
}

static const clap_plugin_t *factory_create(const clap_plugin_factory_t *factory, const clap_host_t *host, const char *id)
{
    fake_curve_t *p;
    char name[CLAP_NAME_SIZE];
    double min, max;
    clap_param_info_flags flags;
    uint32_t i;

    (void)factory;
    (void)host;
    if (!id || strcmp(id, ID_CURVE) != 0 || !(p = calloc(1, sizeof(*p))))
        return NULL;
    for (i = 0; i < PARAM_COUNT; i++)
        param_row(i, name, sizeof(name), &min, &max, &p->values[i], &flags);
    p->plugin = (clap_plugin_t){ &g_desc, p, plugin_init, plugin_destroy, plugin_activate, plugin_deactivate,
                                 plugin_start_processing, plugin_stop_processing, plugin_reset, plugin_process,
                                 plugin_get_extension, plugin_on_main_thread };
    return &p->plugin;
}

static const clap_plugin_factory_t g_factory = { factory_count, factory_descriptor, factory_create };

static bool entry_init(const char *path) { (void)path; return true; }
static void entry_deinit(void) {}
static const void *entry_get_factory(const char *id) { return !strcmp(id, CLAP_PLUGIN_FACTORY_ID) ? &g_factory : NULL; }

CLAP_EXPORT const clap_plugin_entry_t clap_entry = { CLAP_VERSION_INIT, entry_init, entry_deinit, entry_get_factory };
