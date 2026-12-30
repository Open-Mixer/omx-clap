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
* The bundle half of the LV2 host (see lv2_core.h): lilv, one bundle at a time, the ports, the refusals, the binary and
* the default state.
*
* lilv is NOT linked: the lilv headers give the prototypes, __typeof__ turns each into a pointer type (unevaluated, so no
* symbol reference reaches the linker), and the first bundle fills the table by dlsym from the library the
* configuration names. Main thread only; the state is one static world, unguarded, because only the main thread calls
* in.
*
************************************************************************************************************************
*/


/*
************************************************************************************************************************
*           INCLUDE FILES
************************************************************************************************************************
*/

#include <assert.h>
#include <dlfcn.h>
#include <errno.h>
#include <math.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <sys/stat.h>

#include <lilv/lilv.h>
#include <lv2/atom/atom.h>
#include <lv2/core/lv2.h>
#include <lv2/midi/midi.h>
#include <lv2/patch/patch.h>
#include <lv2/port-props/port-props.h>
#include <lv2/resize-port/resize-port.h>
#include <lv2/state/state.h>
#include <lv2/time/time.h>
#include <lv2/units/units.h>
#include <lv2/urid/urid.h>

#include <omx-contract/check.h>
#include <plugin-hostd-protocol/numbers.h>

#include <omx-clap/abi_guard.h>
#include <omx-clap/hosted_stage_limits.h>
#include "lv2_core_internal.h"
#include "lv2_param_order.h"
#include "lv2_ll_midi.h"
#include "resource_hints.h"


/*
************************************************************************************************************************
*           LOCAL DEFINES
************************************************************************************************************************
*/

#define LV2_CORE_IS_SIDECHAIN           "http://lv2plug.in/ns/lv2core#isSideChain"
#define LV2_RDFS_LABEL                  "http://www.w3.org/2000/01/rdf-schema#label"
#define LV2_RDFS_SEE_ALSO               "http://www.w3.org/2000/01/rdf-schema#seeAlso"

/* the most bytes of preset files the world keeps parsed (struct preset_file): the largest state the core loads, so what
 * is kept for later loads is never more text than one load may bring */
#define PRESET_FILES_KEPT_MAX_BYTES     ((off_t)OMX_HOSTED_STAGE_STATE_MAX_BYTES)

/* the most bytes of state text the presets made hold (struct preset_made): each holds its text and, parsed beside it, a
 * state of no more than about its size. A bank of 24 plugins' presets is under 200 KB of text */
#define PRESETS_MADE_MAX_BYTES          ((size_t)1048576u)

/* presets made ahead of a load (lv2_plugin_preset_ready) take no more than half of that, so none made for a load is let go
 * for them, and none whose files are larger than this together is: reading 256 KiB takes a few ms of the main thread */
#define PRESETS_READY_MAX_BYTES         (PRESETS_MADE_MAX_BYTES / 2u)
#define PRESET_READY_FILES_MAX_BYTES    ((off_t)262144)

/* every lilv entry point this unit calls: one list, so a call the table lacks is a build error */
#define OMX_LILV_FNS(X) \
    X(lilv_world_new) X(lilv_world_free) X(lilv_new_uri) X(lilv_new_file_uri) X(lilv_node_free) \
    X(lilv_node_equals) X(lilv_node_as_uri) X(lilv_node_as_string) X(lilv_node_as_float) X(lilv_node_is_float) \
    X(lilv_node_is_int) X(lilv_node_is_literal) X(lilv_node_is_bool) X(lilv_node_as_bool) X(lilv_world_load_bundle) X(lilv_world_unload_bundle) X(lilv_world_get_all_plugins) \
    X(lilv_plugins_get_by_uri) X(lilv_plugins_begin) X(lilv_plugins_next) X(lilv_plugins_is_end) X(lilv_plugins_get) \
    X(lilv_plugin_get_uri) X(lilv_plugin_get_name) X(lilv_plugin_get_bundle_uri) X(lilv_plugin_get_library_uri) \
    X(lilv_plugin_get_num_ports) X(lilv_plugin_get_port_by_index) X(lilv_plugin_get_required_features) \
    X(lilv_plugin_get_optional_features) X(lilv_node_as_int) X(lilv_node_is_uri) \
    X(lilv_port_is_a) X(lilv_port_get_symbol) X(lilv_port_get_name) X(lilv_port_get_range) X(lilv_port_get_value) \
    X(lilv_port_has_property) X(lilv_port_get_scale_points) X(lilv_scale_points_begin) X(lilv_scale_points_next) \
    X(lilv_port_supports_event) \
    X(lilv_scale_points_is_end) X(lilv_scale_points_get) X(lilv_scale_points_free) X(lilv_scale_point_get_label) \
    X(lilv_scale_point_get_value) X(lilv_nodes_begin) X(lilv_nodes_next) X(lilv_nodes_is_end) X(lilv_nodes_get) \
    X(lilv_nodes_contains) X(lilv_nodes_free) X(lilv_file_uri_parse) X(lilv_free) X(lilv_node_is_blank) X(lilv_nodes_size) \
    X(lilv_plugin_get_value) X(lilv_world_find_nodes) X(lilv_world_ask) X(lilv_world_get_symbol) \
    X(lilv_state_new_from_world) X(lilv_state_restore) X(lilv_state_free) X(lilv_state_new_from_instance) \
    X(lilv_state_to_string) X(lilv_state_set_label) X(lilv_state_save) X(lilv_state_new_from_string) X(lilv_world_load_resource) X(lilv_world_unload_resource) \
    X(lilv_state_get_num_properties) X(lilv_state_emit_port_values)


/*
************************************************************************************************************************
*           LOCAL DATA TYPES
************************************************************************************************************************
*/

#define OMX_LILV_PTR(name) __typeof__(name) *name;
static struct
{
    OMX_LILV_FNS(OMX_LILV_PTR)
} L;
#undef OMX_LILV_PTR

/* the URIs the port reading asks lilv about, made once per world */
enum
{
    N_AUDIO, N_CONTROL, N_CV, N_ATOM, N_EVENT, N_INPUT, N_OUTPUT, N_DESIGNATION, N_ENABLED, N_LATENCY,
    N_REPORTS_LATENCY, N_INTEGER, N_TOGGLED, N_SAMPLE_RATE, N_ENUMERATION, N_NOT_ON_GUI, N_TRIGGER, N_LOGARITHMIC,
    N_SUPPORTS, N_BUFFER_TYPE, N_SEQUENCE, N_PATCH_MESSAGE, N_RSZ_MIN, N_PATCH_WRITABLE, N_PATCH_READABLE, N_PATCH_PARAMETER,
    N_RDF_TYPE, N_RDFS_RANGE, N_RDFS_LABEL, N_RDFS_SEE_ALSO, N_SYMBOL, N_MINIMUM, N_MAXIMUM, N_DEFAULT,
    N_ATOM_FLOAT, N_ATOM_DOUBLE, N_ATOM_INT, N_ATOM_LONG, N_ATOM_BOOL, N_ATOM_STRING, N_ATOM_PATH, N_MIDI_EVENT, N_TIME_POSITION,
    N_IS_SIDECHAIN, N_PG_GROUP, N_PG_SIDECHAIN_OF, N_PG_MAIN_INPUT, N_PG_MAIN_OUTPUT, N_NAME, N_LABEL, N_PSET_PRESET, N_APPLIES_TO, N_UNIT,
    N_RANGE_STEPS, N_STATE_STATE, N_LL_MIDI, N_INSTRUMENT, N_DISPLAY_PRIORITY, N_MIDI_MPE, N_COUNT
};

static const char *const NODE_URIS[N_COUNT] =
{
    [N_AUDIO] = LV2_CORE__AudioPort,
    [N_CONTROL] = LV2_CORE__ControlPort,
    [N_CV] = LV2_CORE__CVPort,
    [N_ATOM] = LV2_ATOM__AtomPort,
    [N_EVENT] = LV2_EVENT__EventPort,
    [N_INPUT] = LV2_CORE__InputPort,
    [N_OUTPUT] = LV2_CORE__OutputPort,
    [N_DESIGNATION] = LV2_CORE__designation,
    [N_ENABLED] = LV2_CORE__enabled,
    [N_LATENCY] = LV2_CORE__latency,
    [N_REPORTS_LATENCY] = LV2_CORE__reportsLatency,
    [N_INTEGER] = LV2_CORE__integer,
    [N_TOGGLED] = LV2_CORE__toggled,
    [N_SAMPLE_RATE] = LV2_CORE__sampleRate,
    [N_ENUMERATION] = LV2_CORE__enumeration,
    [N_NOT_ON_GUI] = LV2_PORT_PROPS__notOnGUI,
    [N_TRIGGER] = LV2_PORT_PROPS__trigger,
    [N_LOGARITHMIC] = LV2_PORT_PROPS__logarithmic,
    [N_SUPPORTS] = LV2_ATOM__supports,
    [N_BUFFER_TYPE] = LV2_ATOM__bufferType,
    [N_SEQUENCE] = LV2_ATOM__Sequence,
    [N_PATCH_MESSAGE] = LV2_PATCH__Message,
    [N_RSZ_MIN] = LV2_RESIZE_PORT__minimumSize,
    [N_PATCH_WRITABLE] = LV2_PATCH__writable,
    [N_PATCH_READABLE] = LV2_PATCH__readable,
    [N_PATCH_PARAMETER] = LV2_CORE_PREFIX "Parameter",
    [N_RDF_TYPE] = "http://www.w3.org/1999/02/22-rdf-syntax-ns#type",
    [N_INSTRUMENT] = LV2_CORE__InstrumentPlugin,
    [N_RDFS_RANGE] = "http://www.w3.org/2000/01/rdf-schema#range",
    [N_RDFS_LABEL] = "http://www.w3.org/2000/01/rdf-schema#label",
    [N_RDFS_SEE_ALSO] = LV2_RDFS_SEE_ALSO,
    [N_SYMBOL] = LV2_CORE__symbol,
    [N_MINIMUM] = LV2_CORE__minimum,
    [N_MAXIMUM] = LV2_CORE__maximum,
    [N_DEFAULT] = LV2_CORE__default,
    [N_ATOM_FLOAT] = LV2_ATOM__Float,
    [N_ATOM_DOUBLE] = LV2_ATOM__Double,
    [N_ATOM_INT] = LV2_ATOM__Int,
    [N_ATOM_LONG] = LV2_ATOM__Long,
    [N_ATOM_BOOL] = LV2_ATOM__Bool,
    [N_ATOM_STRING] = LV2_ATOM__String,
    [N_ATOM_PATH] = LV2_ATOM__Path,
    [N_MIDI_EVENT] = LV2_MIDI__MidiEvent,
    [N_TIME_POSITION] = LV2_TIME__Position,
    [N_IS_SIDECHAIN] = LV2_CORE_IS_SIDECHAIN,
    [N_PG_GROUP] = LV2_PORT_GROUPS__group,
    [N_PG_SIDECHAIN_OF] = LV2_PORT_GROUPS__sideChainOf,
    [N_PG_MAIN_INPUT] = LV2_PORT_GROUPS__mainInput,
    [N_PG_MAIN_OUTPUT] = LV2_PORT_GROUPS__mainOutput,
    [N_NAME] = LV2_CORE__name,
    [N_LABEL] = LV2_RDFS_LABEL,
    [N_PSET_PRESET] = "http://lv2plug.in/ns/ext/presets#Preset",
    [N_APPLIES_TO] = LV2_CORE__appliesTo,
    [N_UNIT] = LV2_UNITS__unit,
    [N_RANGE_STEPS] = LV2_PORT_PROPS__rangeSteps,
    [N_STATE_STATE] = LV2_STATE__state,
    [N_LL_MIDI] = OMX_LV2_LL_MIDI_PORT_URI,
    [N_DISPLAY_PRIORITY] = "http://lv2plug.in/ns/lv2core#displayPriority",    // the one Zynthian reads (zynthian_lv2.py), sic: lv2core, not port-props
    [N_MIDI_MPE] = LV2_CORE_MIDI_MPE,
};

/** One loaded bundle, reference-counted across the entries and plugins that use it.
 * @invariant `bundle-lists-its-plugins`: a bundle of the world has its name and its node, and each of its `count` plugins
 * a URI and a place for its name and its class. */
struct lv2_bundle
{
    char *dir;
    LilvNode *node;
    unsigned refs;
    char **uris, **names;                   // per plugin; its name is NULL until lv2_bundle_describe reads it
    unsigned char *instrument;              // per plugin: an lv2:InstrumentPlugin (lv2_bundle_instrument), read with it
    uint32_t count;
    struct lv2_bundle *next;
};

/* A file a preset names (rdfs:seeAlso), as it stood before it was parsed. A file is the same while its device, inode,
 * size, and times of last write and last change (to the nanosecond) are. */
struct preset_file
{
    char *path;
    char *preset;       // the URI of a preset that names it: lilv unloads a file by its preset
    dev_t dev;
    ino_t ino;
    off_t size;
    struct timespec mtime, ctime;
    struct preset_file *next;
};

/* a preset as a load applies it: the state its files stated, as text and as lilv parsed that text, for the plugin and the
 * preset named. Good while each of its files is the one it was made from */
struct preset_made
{
    char *plugin;               // the URIs
    char *preset;
    struct preset_file *files;  // as they stood before the state was made: at least one
    char *text;
    size_t bytes;               // of the text
    LilvState *parsed;          // lilv_state_new_from_string of the text
    LV2_URID (*map)(LV2_URID_Map_Handle handle, const char *uri);   // the URIDs of the state are this map's
    unsigned loads;             // g.loads when the world last said the preset is the plugin's, and names these files
    struct preset_made *next;
};


/*
************************************************************************************************************************
*           LOCAL GLOBAL VARIABLES
************************************************************************************************************************
*/

static struct
{
    void *so;
    LilvWorld *world;
    LilvNode *node[N_COUNT];
    struct lv2_bundle *bundles;
    char **data;        // the data bundles loaded into the world (lv2_world_load_data), kept as a plugin's bundle is
    size_t ndata;
    struct preset_file *kept;   // the preset files left parsed in the world, the last used first
    struct preset_made *made;   // the presets made for a load, the last used first
    unsigned loads;             // the bundles loaded into the world so far: what it says of a preset stands until the next
} g;


/*
************************************************************************************************************************
*           LOCAL FUNCTIONS: LILV
************************************************************************************************************************
*/

void lv2_why_set(char why[LV2_CORE_WHY_MAX], const char *code)
{
    if (why)
        snprintf(why, LV2_CORE_WHY_MAX, "%s", code);
}

/* The lazy load: the library, every entry point, the world and its nodes; all or nothing, and a failure leaves nothing
 * mapped and nothing latched. */
static int lilv_load(void)
{
    const struct lv2_core_config *config = lv2_core_config();
    LilvWorld *world;
    int missing = 0, k;
    void *so;

    if (g.so)
        return 0;
    if (!config)
        return -1;
    so = dlopen(config->lilv_soname ? config->lilv_soname : LV2_CORE_LILV_SONAME, RTLD_NOW | RTLD_LOCAL);
    if (!so)
        return -1;
#define OMX_LILV_SYM(name) missing |= !(*(void **)&L.name = dlsym(so, #name));
    OMX_LILV_FNS(OMX_LILV_SYM)
#undef OMX_LILV_SYM
    world = missing ? NULL : L.lilv_world_new();
    if (!world)
    {
        memset(&L, 0, sizeof(L));
        dlclose(so);
        return -1;
    }
    g.so = so;
    g.world = world;
    for (k = 0; k < N_COUNT; k++)
        g.node[k] = L.lilv_new_uri(world, NODE_URIS[k]);
    return 0;
}

/* lv2_core.h */
int lv2_core_lilv_ready(void)
{
    int rc;

    OMXC_PRE(lv2_core_config() != NULL);
    rc = lilv_load();
    OMXC_POST((rc == 0) == (g.so != NULL));
    return rc;
}

int lv2_core_lilv_loaded(void)
{
    return g.so != NULL;
}


/*
************************************************************************************************************************
*           GLOBAL FUNCTIONS: BUNDLES, ONE AT A TIME, NEVER LOAD_ALL
************************************************************************************************************************
*/

static void bundle_free(struct lv2_bundle *b)
{
    uint32_t i;

    for (i = 0; i < b->count; i++)
    {
        free(b->uris[i]);
        free(b->names[i]);
    }
    free(b->uris);
    free(b->names);
    free(b->instrument);
    if (b->node)
        L.lilv_node_free(b->node);
    free(b->dir);
    free(b);
}

/** The bundle's invariant, for the end of every function that writes one of the world's.
 * PRE: `b` is a bundle.
 * POST: none: a bundle that breaks it ends the process. */
static void bundle_check(const struct lv2_bundle *b)
{
    OMXC_PRE(b);
    OMXC_INVARIANT(b->dir && b->node && b->count > 0 && b->uris && b->names && b->instrument && b->uris[b->count - 1]);
}

/** The plugins whose bundle is THIS one, by their URIs: another loaded bundle's are not listed. Nothing else of a plugin
 * is asked, for lilv answers its name or its class by reading the files that describe it, and a bundle can hold hundreds.
 * PRE: `b` has its node and no list yet, and the world holds its manifest.
 * POST: 0 with every URI of the bundle's, none described; -1 when it holds no plugin or memory runs out. */
static int bundle_list(struct lv2_bundle *b)
{
    const LilvPlugins *all = L.lilv_world_get_all_plugins(g.world);
    uint32_t n = 0;
    LilvIter *it;

    OMXC_PRE(b->node && !b->uris && b->count == 0);
    for (it = L.lilv_plugins_begin(all); !L.lilv_plugins_is_end(all, it); it = L.lilv_plugins_next(all, it))
        n += L.lilv_node_equals(L.lilv_plugin_get_bundle_uri(L.lilv_plugins_get(all, it)), b->node) ? 1u : 0u;
    if (n == 0)
        return -1;
    b->uris = calloc(n, sizeof(*b->uris));
    b->names = calloc(n, sizeof(*b->names));
    b->instrument = calloc(n, sizeof(*b->instrument));
    if (!b->uris || !b->names || !b->instrument)
        return -1;
    for (it = L.lilv_plugins_begin(all); !L.lilv_plugins_is_end(all, it); it = L.lilv_plugins_next(all, it))
    {
        const LilvPlugin *pl = L.lilv_plugins_get(all, it);

        if (!L.lilv_node_equals(L.lilv_plugin_get_bundle_uri(pl), b->node) || b->count == n)
            continue;
        if (!(b->uris[b->count] = strdup(L.lilv_node_as_uri(L.lilv_plugin_get_uri(pl)))))
            return -1;
        b->count++;
    }
    OMXC_POST(b->count == n);
    return 0;
}

/** 1 when two bundle directories are one: a world of links reaches a bundle by another name than its own.
 * PRE: `a` and `b` are absolute.
 * POST: the same name, or the same directory on disk. */
static int same_dir(const char *a, const char *b)
{
    struct stat sa, sb;
    int same;

    OMXC_PRE(a[0] == '/' && b[0] == '/');
    same = !strcmp(a, b) || (stat(a, &sa) == 0 && stat(b, &sb) == 0 && sa.st_dev == sb.st_dev && sa.st_ino == sb.st_ino);
    OMXC_POST(same || strcmp(a, b) != 0);
    return same;
}

/** The name `dir` was loaded by as data, its statements in the world already, or NULL when it was not.
 * PRE: `dir` is absolute.
 * POST: the string is the world's own, an absolute name with its trailing '/'. */
static const char *data_held(const char *dir)
{
    const char *held = NULL;
    size_t i;

    OMXC_PRE(dir[0] == '/');
    for (i = 0; !held && i < g.ndata; i++)
        if (same_dir(g.data[i], dir))
            held = g.data[i];
    OMXC_POST(!held || (held[0] == '/' && held[strlen(held) - 1] == '/'));
    return held;
}

struct lv2_bundle *lv2_bundle_ref(const char *path, char why[LV2_CORE_WHY_MAX])
{
    struct lv2_bundle *b;
    size_t n;
    char *dir;
    const char *held;

    if (!path || path[0] != '/' || lilv_load() != 0)
    {
        lv2_why_set(why, LV2_CODE_NO_REALISATION);
        return NULL;
    }
    n = strlen(path);
    dir = malloc(n + 2);
    if (!dir)
    {
        lv2_why_set(why, LV2_CODE_NO_REALISATION);
        return NULL;
    }
    memcpy(dir, path, n + 1);
    if (dir[n - 1] != '/')
    {
        dir[n] = '/';
        dir[n + 1] = '\0';
    }
    for (b = g.bundles; b; b = b->next)
    {
        if (strcmp(b->dir, dir) == 0)
        {
            free(dir);
            b->refs++;
            bundle_check(b);
            lv2_why_set(why, "");
            return b;
        }
    }
    b = calloc(1, sizeof(*b));
    if (!b)
    {
        free(dir);
        lv2_why_set(why, LV2_CODE_NO_REALISATION);
        return NULL;
    }
    b->dir = dir;
    // a bundle a bundle_add brought in as data holds its statements already, under the name it came by: they are not
    // loaded a second time, for lilv then refuses the plugin as another bundle's
    held = data_held(dir);
    b->node = L.lilv_new_file_uri(g.world, NULL, held ? held : dir);
    if (!b->node)
    {
        bundle_free(b);
        lv2_why_set(why, LV2_CODE_NO_REALISATION);
        return NULL;
    }
    if (!held)
    {
        L.lilv_world_load_bundle(g.world, b->node);
        g.loads++;
    }
    if (bundle_list(b) != 0)
    {
        if (!held)
            L.lilv_world_unload_bundle(g.world, b->node);
        bundle_free(b);
        lv2_why_set(why, LV2_CODE_NO_REALISATION);
        return NULL;
    }
    b->refs = 1;
    b->next = g.bundles;
    g.bundles = b;
    lv2_why_set(why, "");
    bundle_check(b);
    OMXC_POST(b->refs == 1 && b->uris[0] != NULL);
    return b;
}

int lv2_world_load_data(const char *path)
{
    struct lv2_bundle *b;
    LilvNode *node;
    char **grown, *dir;
    size_t n;

    if (!path || path[0] != '/' || lilv_load() != 0)
        return -1;
    n = strlen(path);
    if (!(dir = malloc(n + 2)))
        return -1;
    memcpy(dir, path, n + 1);
    if (dir[n - 1] != '/')
    {
        dir[n] = '/';
        dir[n + 1] = '\0';
    }
    // a bundle loaded already, as a plugin's or as data, is not loaded twice
    for (b = g.bundles; b; b = b->next)
        if (same_dir(b->dir, dir))
        {
            free(dir);
            return 0;
        }
    if (data_held(dir))
    {
        free(dir);
        return 0;
    }
    grown = realloc(g.data, (g.ndata + 1) * sizeof(*g.data));
    node = grown ? L.lilv_new_file_uri(g.world, NULL, dir) : NULL;
    if (grown)
        g.data = grown;
    if (!node)
    {
        free(dir);
        return -1;
    }
    L.lilv_world_load_bundle(g.world, node);
    g.loads++;
    L.lilv_node_free(node);
    g.data[g.ndata++] = dir;
    OMXC_POST(data_held(dir) != NULL);
    return 0;
}

void lv2_bundle_unref(struct lv2_bundle *b)
{
    /* The bundle stays loaded when its last reference goes, and the next reference to its directory takes it as it is.
     * lilv hands a bundle's statements to sord, whose node table is a zix hash: zix 0.8.0 marks every removal with a
     * tombstone and does not reclaim them in a small table, so a world that unloads and reloads bundles ends in a
     * zix_hash_find that probes a full table for ever. A process uses a handful of bundles and reads each once. */
    if (b && b->refs > 0)
        b->refs--;
}

uint32_t lv2_bundle_count(const struct lv2_bundle *b)
{
    return b ? b->count : 0;
}

const char *lv2_bundle_uri(const struct lv2_bundle *b, uint32_t index)
{
    return b && index < b->count ? b->uris[index] : NULL;
}

int lv2_bundle_describe(struct lv2_bundle *b, uint32_t index)
{
    LilvNode *uri, *name = NULL;
    LilvNodes *types = NULL;
    const LilvPlugin *pl;

    OMXC_PRE(b && index < b->count);
    if (b->names[index])
        return 0;
    if (!(uri = L.lilv_new_uri(g.world, b->uris[index])))
        return -1;
    pl = L.lilv_plugins_get_by_uri(L.lilv_world_get_all_plugins(g.world), uri);
    if (pl)
    {
        name = L.lilv_plugin_get_name(pl);
        // its class, as its data says it (a lv2:InstrumentPlugin, Pianoteq's and sfizz's: a synth, whatever audio
        // input it also declares)
        types = L.lilv_plugin_get_value(pl, g.node[N_RDF_TYPE]);
        b->instrument[index] = types && L.lilv_nodes_contains(types, g.node[N_INSTRUMENT]);
    }
    b->names[index] = strdup(name ? L.lilv_node_as_string(name) : "");
    if (types)
        L.lilv_nodes_free(types);
    if (name)
        L.lilv_node_free(name);
    L.lilv_node_free(uri);
    bundle_check(b);
    OMXC_POST(b->instrument[index] <= 1);
    return b->names[index] ? 0 : -1;
}

const char *lv2_bundle_name(const struct lv2_bundle *b, uint32_t index)
{
    return b && index < b->count ? b->names[index] : NULL;
}

int lv2_bundle_instrument(const struct lv2_bundle *b, uint32_t index)
{
    return b && index < b->count && b->instrument[index];
}


/*
************************************************************************************************************************
*           LOCAL FUNCTIONS: THE PORTS
************************************************************************************************************************
*/

static int port_designated(const LilvPlugin *pl, const LilvPort *port, int designation)
{
    LilvNodes *d = L.lilv_port_get_value(pl, port, g.node[N_DESIGNATION]);
    const int yes = d && L.lilv_nodes_contains(d, g.node[designation]);

    L.lilv_nodes_free(d);
    return yes;
}

/** A node's number.
 * PRE: `ok` is set.
 * POST: `*ok` 1 and a finite number; or `*ok` 0 and 0, for no node, for one that is no number and for NaN or infinity. */
static float node_float(const LilvNode *node, int *ok)
{
    float v;

    OMXC_PRE(ok);
    v = node && (L.lilv_node_is_float(node) || L.lilv_node_is_int(node)) ? L.lilv_node_as_float(node) : NAN;
    *ok = isfinite(v) ? 1 : 0;
    v = *ok ? v : 0.0f;
    OMXC_POST(isfinite(v));
    return v;
}

/** A declared range as a host can use it: the bounds in order, the default between them.
 * PRE: three finite numbers.
 * POST: `*min` <= `*def` <= `*max`; `*min` as it was. */
static void range_hold(const float *min, float *max, float *def)
{
    OMXC_PRE(isfinite(*min) && isfinite(*max) && isfinite(*def));
    *max = *max < *min ? *min : *max;
    *def = *def < *min ? *min : *def > *max ? *max : *def;
    OMXC_POST(*min <= *def && *def <= *max);
}

/** The range and the default of a control port: lv2:minimum and lv2:maximum as declared, an absent side -1e9 or 1e9 (LV2
 * leaves such a port unbounded, CLAP needs a finite pair, and a pair of [0,0] loses every write, #254). Without an
 * lv2:default an input starts at 0, held inside the range, and an output at its minimum (calf Equalizer30Band reads its
 * own gain10, -1 there). LV2 scales the bounds of an lv2:sampleRate port and not its default, but most plugins state
 * the default as a fraction too: one outside the bounds cannot be a fraction, it is a value (blop's oscillators: 440 Hz
 * beside a maximum of 0.5) and is kept as it is (control_range_at).
 * PRE: `c->props` holds the port's properties.
 * POST: the default lies between the bounds, or an lv2:sampleRate port states it: the invariant `start-in-range`. */
static void port_range(const LilvPlugin *pl, const LilvPort *port, int input, struct lv2_control *c)
{
    LilvNode *def = NULL, *min = NULL, *max = NULL;
    int has_def, has_min, has_max;
    float held;

    OMXC_PRE(pl && port && c);
    L.lilv_port_get_range(pl, port, &def, &min, &max);
    c->def = node_float(def, &has_def);
    c->min = node_float(min, &has_min);
    c->max = node_float(max, &has_max);
    if (!has_min)
        c->min = -1e9f;
    if (!has_max)
        c->max = 1e9f;
    if (!has_def)
        c->def = !input && has_min ? c->min : 0.0f;
    held = c->def;
    range_hold(&c->min, &c->max, &held);
    if (!has_def || !(c->props & LV2_PROP_SAMPLE_RATE))
        c->def = held;
    L.lilv_node_free(def);
    L.lilv_node_free(min);
    L.lilv_node_free(max);
    OMXC_POST(c->def == held || (has_def && (c->props & LV2_PROP_SAMPLE_RATE)));
    OMXC_INVARIANT(c->min <= c->max && ((c->props & LV2_PROP_SAMPLE_RATE) || (c->min <= c->def && c->def <= c->max)));
}

static uint32_t port_props(const LilvPlugin *pl, const LilvPort *port)
{
    static const struct { int node; uint32_t prop; } map[] =
    {
        { N_INTEGER, LV2_PROP_INTEGER }, { N_TOGGLED, LV2_PROP_TOGGLED }, { N_ENUMERATION, LV2_PROP_ENUMERATION },
        { N_NOT_ON_GUI, LV2_PROP_NOT_ON_GUI }, { N_TRIGGER, LV2_PROP_TRIGGER }, { N_LOGARITHMIC, LV2_PROP_LOGARITHMIC },
        { N_SAMPLE_RATE, LV2_PROP_SAMPLE_RATE },
    };
    uint32_t props = 0;
    size_t i;

    for (i = 0; i < sizeof(map) / sizeof(map[0]); i++)
        if (L.lilv_port_has_property(pl, port, g.node[map[i].node]))
            props |= map[i].prop;
    return props;
}

/* units:unit when it names one of LV2's own units: its local name ("hz"), duplicated; NULL for none, a unit of another
 * vocabulary, or one the plugin defines itself (the CLAP face maps the name to the console's code) */
static char *port_unit(const LilvPlugin *pl, const LilvPort *port)
{
    LilvNodes *v = L.lilv_port_get_value(pl, port, g.node[N_UNIT]);
    LilvIter *it = v ? L.lilv_nodes_begin(v) : NULL;
    const LilvNode *n = it && !L.lilv_nodes_is_end(v, it) ? L.lilv_nodes_get(v, it) : NULL;
    const char *uri = n && L.lilv_node_is_uri(n) ? L.lilv_node_as_uri(n) : NULL;
    char *name = NULL;

    if (uri && strncmp(uri, LV2_UNITS_PREFIX, strlen(LV2_UNITS_PREFIX)) == 0 && uri[strlen(LV2_UNITS_PREFIX)])
        name = strdup(uri + strlen(LV2_UNITS_PREFIX));
    if (v)
        L.lilv_nodes_free(v);
    return name;
}

/* pprops:rangeSteps: the positions a control has from its minimum to its maximum, 2 or more; 0 for none */
static uint32_t port_steps(const LilvPlugin *pl, const LilvPort *port)
{
    LilvNodes *v = L.lilv_port_get_value(pl, port, g.node[N_RANGE_STEPS]);
    LilvIter *it = v ? L.lilv_nodes_begin(v) : NULL;
    const LilvNode *n = it && !L.lilv_nodes_is_end(v, it) ? L.lilv_nodes_get(v, it) : NULL;
    int steps = n && L.lilv_node_is_int(n) ? L.lilv_node_as_int(n) : 0;

    if (v)
        L.lilv_nodes_free(v);
    return steps >= 2 ? (uint32_t)steps : 0u;
}

/* the scale points, in value order; a complete enumeration has one on every integer from min to max */
static int port_points(const LilvPlugin *pl, const LilvPort *port, struct lv2_control *c)
{
    LilvScalePoints *points = L.lilv_port_get_scale_points(pl, port);
    uint32_t n = 0, i, j;
    LilvIter *it;

    if (!points)
        return 0;
    for (it = L.lilv_scale_points_begin(points); !L.lilv_scale_points_is_end(points, it); it = L.lilv_scale_points_next(points, it))
        n++;
    c->points = calloc(n ? n : 1u, sizeof(*c->points));
    if (!c->points)
    {
        L.lilv_scale_points_free(points);
        return -1;
    }
    for (it = L.lilv_scale_points_begin(points); !L.lilv_scale_points_is_end(points, it); it = L.lilv_scale_points_next(points, it))
    {
        const LilvScalePoint *p = L.lilv_scale_points_get(points, it);
        const LilvNode *label = L.lilv_scale_point_get_label(p);
        int ok;
        struct lv2_scale_point sp;

        sp.value = node_float(L.lilv_scale_point_get_value(p), &ok);
        if (!ok)
            continue;
        sp.label = strdup(label ? L.lilv_node_as_string(label) : "");
        if (!sp.label)
            break;
        for (j = c->n_points; j > 0 && c->points[j - 1].value > sp.value; j--)
            c->points[j] = c->points[j - 1];
        c->points[j] = sp;
        c->n_points++;
    }
    L.lilv_scale_points_free(points);
    if ((c->props & LV2_PROP_ENUMERATION) && c->min == floorf(c->min) && c->max == floorf(c->max) && c->max >= c->min)
    {
        float v = c->min;

        for (i = 0; i < c->n_points && v <= c->max; i++)
            if (c->points[i].value == v)
                v += 1.0f;
        if (v > c->max)
            c->props |= LV2_PROP_ENUM_COMPLETE;
    }
    return 0;
}

static char *node_dup(LilvNode *node, const char *fallback)
{
    char *s = strdup(node ? L.lilv_node_as_string(node) : fallback);

    if (node)
        L.lilv_node_free(node);
    return s;
}

static uint32_t nodes_count(const LilvNodes *nodes)
{
    uint32_t n = 0;
    LilvIter *it;

    for (it = nodes ? L.lilv_nodes_begin(nodes) : NULL; nodes && !L.lilv_nodes_is_end(nodes, it); it = L.lilv_nodes_next(nodes, it))
        n++;
    return n;
}

/** The first value of `predicate` on `subject`, as a number.
 * PRE: `subject` and `v` are set.
 * POST: 1 with `*v` finite; or 0 with `*v` as it was, when there is none. */
static int world_float(const LilvNode *subject, int predicate, float *v)
{
    LilvNodes *nodes;
    LilvIter *it;
    float read = 0.0f;
    int ok = 0;

    OMXC_PRE(subject && v);
    nodes = L.lilv_world_find_nodes(g.world, subject, g.node[predicate], NULL);
    it = nodes ? L.lilv_nodes_begin(nodes) : NULL;
    if (nodes && !L.lilv_nodes_is_end(nodes, it))
        read = node_float(L.lilv_nodes_get(nodes, it), &ok);
    if (ok)
        *v = read;
    L.lilv_nodes_free(nodes);
    OMXC_POST(!ok || isfinite(*v));
    return ok;
}

/* The first value of `predicate` on `subject`, as a new string, or NULL. */
static char *world_string(const LilvNode *subject, int predicate)
{
    LilvNodes *nodes = L.lilv_world_find_nodes(g.world, subject, g.node[predicate], NULL);
    LilvIter *it = nodes ? L.lilv_nodes_begin(nodes) : NULL;
    char *s = NULL;

    if (nodes && !L.lilv_nodes_is_end(nodes, it) && L.lilv_node_as_string(L.lilv_nodes_get(nodes, it)))
        s = strdup(L.lilv_node_as_string(L.lilv_nodes_get(nodes, it)));
    L.lilv_nodes_free(nodes);
    return s;
}

/* the largest of `min` and the first rsz:minimumSize in `rsz` */
static uint32_t rsz_max(const LilvNodes *rsz, uint32_t min)
{
    LilvIter *it = rsz ? L.lilv_nodes_begin(rsz) : NULL;

    if (rsz && !L.lilv_nodes_is_end(rsz, it))
    {
        int ok = 0;
        const float v = node_float(L.lilv_nodes_get(rsz, it), &ok);

        if (ok && v > (float)min)
            return (uint32_t)v;
    }
    return min;
}

/* An atom port that is neither MIDI nor the time port, read after both. An input is a sequence (atom:bufferType
 * atom:Sequence, or none named): the first that supports patch:Message is the patch input, whatever else it lists (a
 * time:Position it also takes is forged into it); any other, up to LV2_CORE_ATOM_IN_PORTS, is fed an empty sequence at
 * every block, which the LV2 atom rules let a host do with a port it sends nothing to (LSP's in_ui, eq10q's, a GUI's
 * control port). An input that is no sequence, or one more, is refused with LV2_CODE_ATOM_IN: never the MIDI refusal,
 * since it takes no MIDI. An output is the patch output when it supports patch:Message, whatever else it lists, and the
 * first one: Sfizz's `automate` lists patch:Message and sfizz:OSCBlob, and its answer to a patch:Get of its file is
 * written there (plugin-hostd#396); the reader takes only objects with a patch:property and a patch:value. Any other is a
 * notify output, up to LV2_CORE_NOTIFY_PORTS, given a buffer and discarded; one more is refused with the MIDI refusal. */
static const char *atom_port(struct lv2_plugin *p, const LilvPlugin *pl, const LilvPort *port, int input, uint32_t index)
{
    LilvNodes *sup = L.lilv_port_get_value(pl, port, g.node[N_SUPPORTS]);
    LilvNodes *type = L.lilv_port_get_value(pl, port, g.node[N_BUFFER_TYPE]);
    LilvNodes *rsz = L.lilv_port_get_value(pl, port, g.node[N_RSZ_MIN]);
    const int patch = sup && L.lilv_nodes_contains(sup, g.node[N_PATCH_MESSAGE]);
    const int sequence = !type || nodes_count(type) == 0 || L.lilv_nodes_contains(type, g.node[N_SEQUENCE]);
    const int one_size = !rsz || nodes_count(rsz) <= 1;
    const char *refused = input ? LV2_CODE_ATOM_IN : LV2_CODE_MIDI_IN;

    if (input && sequence && one_size && patch && p->patch_in < 0)
    {
        refused = NULL;
        p->patch_in = (int32_t)index;
        p->patch_time = L.lilv_nodes_contains(sup, g.node[N_TIME_POSITION]) ? 1 : 0;
        p->atom_min = rsz_max(rsz, p->atom_min);
    }
    else if (input && sequence && one_size && p->n_atom_in < LV2_CORE_ATOM_IN_PORTS)
    {
        refused = NULL;
        p->atom_in[p->n_atom_in++] = index;
        p->atom_in_min = rsz_max(rsz, p->atom_in_min);
    }
    else if (!input && patch && sequence && p->patch_out < 0 && one_size)
    {
        refused = NULL;
        p->patch_out = (int32_t)index;
        p->atom_min = rsz_max(rsz, p->atom_min);
    }
    else if (!input && p->n_notify < LV2_CORE_NOTIFY_PORTS && one_size)
    {
        refused = NULL;
        p->notify_out[p->n_notify++] = index;
        p->notify_min = rsz_max(rsz, p->notify_min);
    }
    L.lilv_nodes_free(sup);
    L.lilv_nodes_free(type);
    L.lilv_nodes_free(rsz);
    return refused;
}

/** The symbol of a patch:writable property: its lv2:symbol, else the one lilv derives from its URI
 * (lilv_world_get_symbol: the fragment, else the query, else the last segment of the path, the scheme and authority
 * excluded, every character outside [A-Za-z0-9_] as '_' and a leading digit as '_'). jalv and Zynthian name the
 * property by that same call, so a host reading the plugin through lilv and this adapter give it one symbol: OB-Xf's
 * <urn:org.surge-synth-team.OB-Xf:AmpEnvAttack> is org_surge_synth_team_OB_Xf_AmpEnvAttack under both.
 * PRE: none (a NULL `prop`, or no world open, answers NULL).
 * POST: a malloc'd copy of the symbol lilv gives, or NULL when lilv gives none or memory runs out. */
static char *property_symbol(const LilvNode *prop)
{
    LilvNode *sym;
    char *s = NULL;

    if (!prop || !g.world)
        return NULL;
    sym = L.lilv_world_get_symbol(g.world, prop);
    if (sym && L.lilv_node_as_string(sym))
        s = strdup(L.lilv_node_as_string(sym));
    assert(!s || strcmp(s, L.lilv_node_as_string(sym)) == 0);
    L.lilv_node_free(sym);
    return s;
}

/* A patch:writable property is a numeric lv2:Parameter when it is typed so and its range is one of the numeric atoms;
 * the type it takes is the one of that range. 0 for anything else (a string or path property, or no range). */
static int patch_type_of(const LilvNode *prop, enum lv2_patch_type *type)
{
    static const struct { int node; enum lv2_patch_type type; } map[] =
    {
        { N_ATOM_FLOAT, LV2_PATCH_FLOAT }, { N_ATOM_DOUBLE, LV2_PATCH_DOUBLE }, { N_ATOM_INT, LV2_PATCH_INT },
        { N_ATOM_LONG, LV2_PATCH_LONG }, { N_ATOM_BOOL, LV2_PATCH_BOOL },
    };
    LilvNodes *range;
    size_t i;
    int found = 0;

    if (!L.lilv_world_ask(g.world, prop, g.node[N_RDF_TYPE], g.node[N_PATCH_PARAMETER]))
        return 0;
    range = L.lilv_world_find_nodes(g.world, prop, g.node[N_RDFS_RANGE], NULL);
    for (i = 0; range && !found && i < sizeof(map) / sizeof(map[0]); i++)
        if (L.lilv_nodes_contains(range, g.node[map[i].node]))
        {
            *type = map[i].type;
            found = 1;
        }
    L.lilv_nodes_free(range);
    return found;
}

/* A patch:writable property is a text property when it is an lv2:Parameter whose range is atom:String or atom:Path:
 * 1 with *is_path set, 0 for anything else. */
static int text_type_of(const LilvNode *prop, int *is_path)
{
    LilvNodes *range;
    int found = 0;

    if (!L.lilv_world_ask(g.world, prop, g.node[N_RDF_TYPE], g.node[N_PATCH_PARAMETER]))
        return 0;
    range = L.lilv_world_find_nodes(g.world, prop, g.node[N_RDFS_RANGE], NULL);
    if (range && L.lilv_nodes_contains(range, g.node[N_ATOM_PATH]))
        found = 1, *is_path = 1;
    else if (range && L.lilv_nodes_contains(range, g.node[N_ATOM_STRING]))
        found = 1, *is_path = 0;
    L.lilv_nodes_free(range);
    return found;
}

/* two patch:writable nodes by their text, for the order the ids are given in */
static int node_text_cmp(const void *a, const void *b)
{
    const char *x = L.lilv_node_as_string(*(const LilvNode *const *)a);
    const char *y = L.lilv_node_as_string(*(const LilvNode *const *)b);

    return strcmp(x ? x : "", y ? y : "");
}

/* The page and the group priority of a parameter whose pg:group is `group`, read the way Zynthian reads them
 * (zynthian_lv2.py): the group's lv2:name, else rdfs:label, else lv2:symbol; its lv2:displayPriority. */
static void group_meta_read(const LilvNode *group, struct lv2_order_meta *m)
{
    float v = 0.0f;

    m->group = world_string(group, N_NAME);
    if (!m->group)
        m->group = world_string(group, N_RDFS_LABEL);
    if (!m->group)
        m->group = world_string(group, N_SYMBOL);
    if (world_float(group, N_DISPLAY_PRIORITY, &v))
        m->gprio = (int32_t)v;
}

/* A numeric patch parameter's page and priorities: lv2:displayPriority and pg:group on the property. No group keeps
 * NULL and priority 0. */
static void patch_group_read(const LilvNode *prop, struct lv2_order_meta *m)
{
    LilvNodes *grp = L.lilv_world_find_nodes(g.world, prop, g.node[N_PG_GROUP], NULL);
    LilvIter *it = grp ? L.lilv_nodes_begin(grp) : NULL;
    float v = 0.0f;

    if (world_float(prop, N_DISPLAY_PRIORITY, &v))
        m->prio = (int32_t)v;
    if (grp && !L.lilv_nodes_is_end(grp, it))
        group_meta_read(L.lilv_nodes_get(grp, it), m);
    L.lilv_nodes_free(grp);
}

/* A control port's page and priorities: lv2:displayPriority and pg:group on the port, as on a property. */
static void control_group_read(const LilvPlugin *pl, const LilvPort *port, struct lv2_order_meta *m)
{
    LilvNodes *prio = L.lilv_port_get_value(pl, port, g.node[N_DISPLAY_PRIORITY]);
    LilvNodes *grp = L.lilv_port_get_value(pl, port, g.node[N_PG_GROUP]);
    LilvIter *it;
    int ok = 0;

    it = prio ? L.lilv_nodes_begin(prio) : NULL;
    if (prio && !L.lilv_nodes_is_end(prio, it))
    {
        const float v = node_float(L.lilv_nodes_get(prio, it), &ok);

        if (ok)
            m->prio = (int32_t)v;
    }
    it = grp ? L.lilv_nodes_begin(grp) : NULL;
    if (grp && !L.lilv_nodes_is_end(grp, it))
        group_meta_read(L.lilv_nodes_get(grp, it), m);
    L.lilv_nodes_free(prio);
    L.lilv_nodes_free(grp);
}

/** The numeric patch:writable properties of the plugin, and its text ones, in the order of their URIs: patch:writable is
 * a set, and lilv lists it in no stable order, so the order is the URIs' own. A numeric property's id is the port count
 * plus its index in that order, counting every entry, so a string property does not move the ids of the numeric ones,
 * and the same plugin gets the same ids in every instance and every process. A text property's id is given the same
 * way, so it is no parameter's id either. Versions before this one gave them in
 * lilv's order, so a plugin with two or more such properties may have had other ids there.
 * PRE: `p` the plugin being opened, its ports counted, `pl` its lilv plugin.
 * POST: NULL with at most one numeric or text entry per patch:writable property, or LV2_CODE_NO_REALISATION with the
 * entries it holds counted, so lv2_plugin_close frees them. */
static const char *read_patches(struct lv2_plugin *p, const LilvPlugin *pl)
{
    LilvNodes *writable = L.lilv_plugin_get_value(pl, g.node[N_PATCH_WRITABLE]);
    LilvNodes *readable = L.lilv_plugin_get_value(pl, g.node[N_PATCH_READABLE]);
    const uint32_t n = nodes_count(writable);
    const LilvNode **order = calloc(n ? n : 1u, sizeof(*order));
    uint32_t i = 0, k = 0;
    LilvIter *it;

    OMXC_PRE(p && pl);
    p->patches = calloc(n ? n : 1u, sizeof(*p->patches));
    p->texts = calloc(n ? n : 1u, sizeof(*p->texts));
    if (!p->patches || !p->texts || !order)
    {
        free(order);
        L.lilv_nodes_free(writable);
        L.lilv_nodes_free(readable);
        return LV2_CODE_NO_REALISATION;
    }
    for (it = writable ? L.lilv_nodes_begin(writable) : NULL; writable && !L.lilv_nodes_is_end(writable, it); it = L.lilv_nodes_next(writable, it))
        order[i++] = L.lilv_nodes_get(writable, it);
    qsort(order, i, sizeof(*order), node_text_cmp);
    for (i = 0; i < n; i++)
    {
        const LilvNode *prop = order[i];
        const char *uri = prop ? L.lilv_node_as_uri(prop) : NULL;
        struct lv2_patch *pp = &p->patches[k];
        enum lv2_patch_type type = LV2_PATCH_FLOAT;     // set by patch_type_of whenever it is read
        float min = -1e9f, max = 1e9f, def = 0.0f;      // as a control port that states none of the three
        int is_path = 0;

        if (uri && text_type_of(prop, &is_path))
        {
            struct lv2_patch_text *t = &p->texts[p->n_texts++];

            t->uri = strdup(uri);
            t->is_path = is_path;
            t->id = p->n_ports + i;
            t->readable = readable && L.lilv_nodes_contains(readable, prop) ? 1 : 0;
            t->symbol = property_symbol(prop);
            t->name = world_string(prop, N_RDFS_LABEL);
            if (!t->name)
                t->name = strdup(uri);
            if (!t->uri || !t->name || !t->symbol)
            {
                free(order);
                L.lilv_nodes_free(writable);
                L.lilv_nodes_free(readable);
                return LV2_CODE_NO_REALISATION;     // counted, so lv2_plugin_close frees what it holds
            }
            continue;
        }
        if (!uri || !patch_type_of(prop, &type))
            continue;
        pp->id = p->n_ports + i;
        pp->uri = strdup(uri);
        pp->type = type;
        pp->symbol = property_symbol(prop);
        pp->name = world_string(prop, N_RDFS_LABEL);
        if (!pp->name)
            pp->name = strdup(pp->symbol ? pp->symbol : uri);
        if (type == LV2_PATCH_BOOL)
        {
            min = 0.0f;
            max = 1.0f;
            pp->props = LV2_PROP_TOGGLED;
        }
        else if (type == LV2_PATCH_INT || type == LV2_PATCH_LONG)
            pp->props = LV2_PROP_INTEGER;
        patch_group_read(prop, &pp->order);
        world_float(prop, N_MINIMUM, &min);
        world_float(prop, N_MAXIMUM, &max);
        world_float(prop, N_DEFAULT, &def);
        range_hold(&min, &max, &def);
        pp->min = min;
        pp->max = max;
        pp->def = def;
        p->n_patches = k + 1u;
        if (!pp->uri || !pp->symbol || !pp->name)
        {
            free(order);
            L.lilv_nodes_free(writable);
            L.lilv_nodes_free(readable);
            return LV2_CODE_NO_REALISATION;     // the entry is counted, so lv2_plugin_close frees what it holds
        }
        k++;
    }
    free(order);
    L.lilv_nodes_free(writable);
    L.lilv_nodes_free(readable);
    p->n_patches = k;
    OMXC_POST(p->n_patches + p->n_texts <= n);
    return NULL;
}

/* An atom input the transport is forged into: a sequence whose atom:supports names time:Position and not patch:Message */
static int port_takes_time(const LilvPlugin *pl, const LilvPort *port)
{
    LilvNodes *s = L.lilv_port_get_value(pl, port, g.node[N_SUPPORTS]);
    LilvNodes *type = L.lilv_port_get_value(pl, port, g.node[N_BUFFER_TYPE]);
    const int sequence = !type || nodes_count(type) == 0 || L.lilv_nodes_contains(type, g.node[N_SEQUENCE]);
    const int takes = s && sequence && L.lilv_nodes_contains(s, g.node[N_TIME_POSITION])
                      && !L.lilv_nodes_contains(s, g.node[N_PATCH_MESSAGE]);

    L.lilv_nodes_free(s);
    L.lilv_nodes_free(type);
    return takes;
}

/* a node's string, duplicated, from the first of `nodes`; NULL when there is none. The nodes stay the caller's. */
static char *first_string(LilvNodes *nodes)
{
    LilvIter *it = nodes ? L.lilv_nodes_begin(nodes) : NULL;

    return it && !L.lilv_nodes_is_end(nodes, it) ? strdup(L.lilv_node_as_string(L.lilv_nodes_get(nodes, it))) : NULL;
}

/* whether a port is an audio port of the side `is_input` names */
static int audio_of(const LilvPlugin *pl, uint32_t i, int is_input)
{
    const LilvPort *port = L.lilv_plugin_get_port_by_index(pl, i);

    return L.lilv_port_is_a(pl, port, g.node[N_AUDIO]) && L.lilv_port_is_a(pl, port, g.node[is_input ? N_INPUT : N_OUTPUT]);
}

/* the group of a port, as its string, duplicated; NULL for an ungrouped port */
static char *port_group(const LilvPlugin *pl, const LilvPort *port)
{
    LilvNodes *grp = L.lilv_port_get_value(pl, port, g.node[N_PG_GROUP]);
    char *s = first_string(grp);

    L.lilv_nodes_free(grp);
    return s;
}

/* whether a port carries `pred` with a value */
static int port_has(const LilvPlugin *pl, const LilvPort *port, int pred)
{
    LilvNodes *vals = L.lilv_port_get_value(pl, port, g.node[pred]);
    const int yes = vals && !L.lilv_nodes_is_end(vals, L.lilv_nodes_begin(vals));

    L.lilv_nodes_free(vals);
    return yes;
}

/* whether the group of a port carries `pred` with a value: the group is a node of the bundle, so the world is asked */
static int group_has(const LilvPlugin *pl, const LilvPort *port, int pred)
{
    LilvNodes *grp = L.lilv_port_get_value(pl, port, g.node[N_PG_GROUP]);
    LilvIter *it = grp ? L.lilv_nodes_begin(grp) : NULL;
    int yes = 0;

    if (it && !L.lilv_nodes_is_end(grp, it))
    {
        LilvNodes *vals = L.lilv_world_find_nodes(g.world, L.lilv_nodes_get(grp, it), g.node[pred], NULL);

        yes = vals && !L.lilv_nodes_is_end(vals, L.lilv_nodes_begin(vals));
        L.lilv_nodes_free(vals);
    }
    L.lilv_nodes_free(grp);
    return yes;
}

/* the name of an audio port: its group's lv2:name, else the group's rdfs:label, else the first member's lv2:name, else
 * its symbol; duplicated. The group is read from the member's own pg:group node, so a blank-node group names it too. */
static char *port_name(const LilvPlugin *pl, int grouped, uint32_t first)
{
    const LilvPort *port = L.lilv_plugin_get_port_by_index(pl, first);
    LilvNodes *grp = grouped ? L.lilv_port_get_value(pl, port, g.node[N_PG_GROUP]) : NULL;
    LilvIter *it = grp ? L.lilv_nodes_begin(grp) : NULL;
    char *s = NULL;

    if (it && !L.lilv_nodes_is_end(grp, it))
    {
        s = world_string(L.lilv_nodes_get(grp, it), N_NAME);
        if (!s)
            s = world_string(L.lilv_nodes_get(grp, it), N_LABEL);
    }
    L.lilv_nodes_free(grp);
    if (!s)
        s = node_dup(L.lilv_port_get_name(pl, port), L.lilv_node_as_string(L.lilv_port_get_symbol(pl, port)));
    return s;
}

/* the kind a port's channel count gives it: one is mono, two stereo, more unknown */
static uint32_t kind_of_count(uint32_t n)
{
    return n == 1 ? LV2_PORT_MONO : n == 2 ? LV2_PORT_STEREO : LV2_PORT_UNKNOWN;
}

/* a member's lv2:designation, as a code: a CLAP surround id (CLAP_SURROUND_FL 0 ... CLAP_SURROUND_SR 10, named by number:
 * the LV2 host holds no CLAP), LV2_CORE_MAP_SIDE for a mid-side group's side, ACN k as DES_ACN + k */
#define DES_ACN                         0x40u
#define DES_NONE                        0xffu
#define PG                              LV2_PORT_GROUPS_PREFIX
enum { FL = 0, FR = 1, FC = 2, LFE = 3, BL = 4, BR = 5, FLC = 6, FRC = 7, BC = 8, SL = 9, SR = 10 };
#define A(k)                            (DES_ACN + (k))

static const struct
{
    const char *uri;
    uint8_t code;
} DESIGNATIONS[] =
{
    { PG "left", FL }, { PG "right", FR }, { PG "center", FC }, { PG "lowFrequencyEffects", LFE }, { PG "rearLeft", BL },
    { PG "rearRight", BR }, { PG "centerLeft", FLC }, { PG "centerRight", FRC }, { PG "rearCenter", BC },
    { PG "sideLeft", SL }, { PG "sideRight", SR }, { PG "side", LV2_CORE_MAP_SIDE },
    { PG "ACN0", A(0) }, { PG "ACN1", A(1) }, { PG "ACN2", A(2) }, { PG "ACN3", A(3) }, { PG "ACN4", A(4) },
    { PG "ACN5", A(5) }, { PG "ACN6", A(6) }, { PG "ACN7", A(7) }, { PG "ACN8", A(8) }, { PG "ACN9", A(9) },
    { PG "ACN10", A(10) }, { PG "ACN11", A(11) }, { PG "ACN12", A(12) }, { PG "ACN13", A(13) }, { PG "ACN14", A(14) },
    { PG "ACN15", A(15) },
};

/* the group types port-groups.ttl declares elements for: the kind each gives, and its elements' designations in the
 * ttl's pg:element order (which is the channel order and the map's) */
static const struct
{
    const char *uri;
    uint32_t kind;
    uint32_t n;
    uint8_t order[16];
} GROUP_TYPES[] =
{
    { PG "MonoGroup", LV2_PORT_MONO, 1, { FC } },
    { PG "StereoGroup", LV2_PORT_STEREO, 2, { FL, FR } },
    { PG "MidSideGroup", LV2_PORT_STEREO, 2, { FC, LV2_CORE_MAP_SIDE } },
    { PG "ThreePointZeroGroup", LV2_PORT_SURROUND, 3, { FL, FR, BC } },
    { PG "FourPointZeroGroup", LV2_PORT_SURROUND, 4, { FL, FC, FR, BC } },
    { PG "FivePointZeroGroup", LV2_PORT_SURROUND, 5, { FL, FC, FR, BL, BR } },
    { PG "FivePointOneGroup", LV2_PORT_SURROUND, 6, { FL, FC, FR, BL, BR, LFE } },
    { PG "SixPointOneGroup", LV2_PORT_SURROUND, 7, { FL, FC, FR, SL, SR, BC, LFE } },
    { PG "SevenPointOneGroup", LV2_PORT_SURROUND, 8, { FL, FC, FR, SL, SR, BL, BR, LFE } },
    { PG "SevenPointOneWideGroup", LV2_PORT_SURROUND, 8, { FL, FLC, FC, FRC, FR, BL, BR, LFE } },
    // full-order ambisonic streams: ACN 0 to (order+1)^2 - 1, in order
    { PG "AmbisonicBH1P1Group", LV2_PORT_AMBISONIC, 4, { A(0), A(1), A(2), A(3) } },
    { PG "AmbisonicBH2P2Group", LV2_PORT_AMBISONIC, 9, { A(0), A(1), A(2), A(3), A(4), A(5), A(6), A(7), A(8) } },
    { PG "AmbisonicBH3P3Group", LV2_PORT_AMBISONIC, 16,
      { A(0), A(1), A(2), A(3), A(4), A(5), A(6), A(7), A(8), A(9), A(10), A(11), A(12), A(13), A(14), A(15) } },
    // mixed-order streams, which a CLAP ambisonic port cannot express: discrete channels, their ACNs in the map
    { PG "AmbisonicBH1P0Group", LV2_PORT_UNKNOWN, 3, { A(0), A(1), A(3) } },
    { PG "AmbisonicBH2P0Group", LV2_PORT_UNKNOWN, 5, { A(0), A(1), A(3), A(4), A(8) } },
    { PG "AmbisonicBH2P1Group", LV2_PORT_UNKNOWN, 6, { A(0), A(1), A(2), A(3), A(4), A(8) } },
    { PG "AmbisonicBH3P0Group", LV2_PORT_UNKNOWN, 7, { A(0), A(1), A(3), A(4), A(8), A(9), A(15) } },
    { PG "AmbisonicBH3P1Group", LV2_PORT_UNKNOWN, 8, { A(0), A(1), A(2), A(3), A(4), A(8), A(9), A(15) } },
    { PG "AmbisonicBH3P2Group", LV2_PORT_UNKNOWN, 11, { A(0), A(1), A(2), A(3), A(4), A(5), A(6), A(7), A(8), A(9), A(15) } },
};

#undef A
#undef PG

/* The kind a group type gives its port, and its elements' designations in order: 1, or 0 for a type the table lacks
 * (pg:Group, pg:InputGroup, pg:OutputGroup, pg:DiscreteGroup, another vocabulary's). */
static int group_kind(const char *type_uri, uint32_t *kind, const uint8_t **order, uint32_t *n)
{
    size_t t;

    for (t = 0; type_uri && t < sizeof(GROUP_TYPES) / sizeof(GROUP_TYPES[0]); t++)
    {
        if (strcmp(type_uri, GROUP_TYPES[t].uri) == 0)
        {
            *kind = GROUP_TYPES[t].kind;
            *order = GROUP_TYPES[t].order;
            *n = GROUP_TYPES[t].n;
            return 1;
        }
    }
    return 0;
}

/* a port's lv2:designation as a code of DESIGNATIONS, DES_NONE without one the table names */
static uint8_t designation_of(const LilvPlugin *pl, uint32_t index)
{
    LilvNodes *d = L.lilv_port_get_value(pl, L.lilv_plugin_get_port_by_index(pl, index), g.node[N_DESIGNATION]);
    char *uri = first_string(d);
    uint8_t code = DES_NONE;
    size_t k;

    for (k = 0; uri && k < sizeof(DESIGNATIONS) / sizeof(DESIGNATIONS[0]); k++)
        if (strcmp(uri, DESIGNATIONS[k].uri) == 0)
            code = DESIGNATIONS[k].code;
    L.lilv_nodes_free(d);
    free(uri);
    return code;
}

/* A group's port in its type's element order: the kind and the map from the table when the group's rdf:type is in it
 * and its members carry the type's designations, one each; otherwise the port stays in port index order with the kind
 * its count gives. A mixed-order ambisonic group is ordered and mapped but of no kind. */
static void group_order(struct lv2_audio_port *a, const LilvPlugin *pl)
{
    const LilvPort *first = L.lilv_plugin_get_port_by_index(pl, a->port[0]);
    LilvNodes *grp = L.lilv_port_get_value(pl, first, g.node[N_PG_GROUP]);
    LilvIter *it = grp ? L.lilv_nodes_begin(grp) : NULL;
    LilvNodes *types = it && !L.lilv_nodes_is_end(grp, it)
                       ? L.lilv_world_find_nodes(g.world, L.lilv_nodes_get(grp, it), g.node[N_RDF_TYPE], NULL) : NULL;
    uint32_t kind = LV2_PORT_UNKNOWN, n = 0, port[OMX_HOSTED_STAGE_PORT_CHANNELS], c, e;
    const uint8_t *order = NULL;
    int typed = 0, ok;

    for (it = types ? L.lilv_nodes_begin(types) : NULL; types && !typed && !L.lilv_nodes_is_end(types, it); it = L.lilv_nodes_next(types, it))
        typed = group_kind(L.lilv_node_as_string(L.lilv_nodes_get(types, it)), &kind, &order, &n);
    L.lilv_nodes_free(types);
    L.lilv_nodes_free(grp);
    ok = typed && n == a->n;
    for (e = 0; ok && e < n; e++)
    {
        // the member designated as element e: exactly one
        uint32_t found = 0;

        for (c = 0; c < a->n; c++)
            if (designation_of(pl, a->port[c]) == order[e])
                port[e] = a->port[c], found++;
        ok = found == 1;
    }
    if (!ok)
        return;
    memcpy(a->port, port, n * sizeof(port[0]));
    for (e = 0; e < n; e++)
        a->map[e] = order[e] >= DES_ACN && order[e] < DES_ACN + 16u ? (uint8_t)(order[e] - DES_ACN) : order[e];
    a->kind = kind;
}

/* one audio port of a side, as the port-group rules read it */
struct side_port
{
    uint32_t index;                 // the plugin's port index
    char *group;                    // pg:group, NULL: ungrouped
    int side_chain;                 // lv2:isSideChain, or pg:sideChainOf on the port or on its group (rule 4)
    int main;                       // a member of the main port
};

/* The width of a side's main port, the one rule 3 compares with: the members of its main group when it has one by rule 1
 * or 2 (the declared group, when a port of the side carries it, else the first group), else its ungrouped audio ports.
 * Side chains, and every group but the main one, are never counted. */
static uint32_t side_main_width(const LilvPlugin *pl, uint32_t n, int is_input)
{
    LilvNodes *mg = L.lilv_plugin_get_value(pl, g.node[is_input ? N_PG_MAIN_INPUT : N_PG_MAIN_OUTPUT]);
    char *declared = first_string(mg), *first = NULL;
    uint32_t i, plain = 0, in_declared = 0, in_first = 0;

    L.lilv_nodes_free(mg);
    for (i = 0; i < n; i++)
    {
        const LilvPort *port = L.lilv_plugin_get_port_by_index(pl, i);
        char *group;

        if (!audio_of(pl, i, is_input) || L.lilv_port_has_property(pl, port, g.node[N_IS_SIDECHAIN])
            || port_has(pl, port, N_PG_SIDECHAIN_OF) || group_has(pl, port, N_PG_SIDECHAIN_OF))
            continue;
        group = port_group(pl, port);
        if (!group)
            plain++;
        else
        {
            in_declared += declared && strcmp(group, declared) == 0;
            if (!first)
                first = strdup(group);
            in_first += first && strcmp(group, first) == 0;
        }
        free(group);
    }
    free(declared);
    free(first);
    return in_declared ? in_declared : first ? in_first : plain;
}

/* One port of the description: its channels (the members, at most OMX_HOSTED_STAGE_PORT_CHANNELS of them: one more is too wide),
 * its name, its kind and its map. A group is ordered by its type (group_order); an ungrouped port, and a group the
 * table leaves of no kind, keeps port index order. A port of one or two channels of no kind is mono or stereo by its
 * count, the CLAP port types for those widths. */
static const char *describe(struct lv2_audio_port *a, const LilvPlugin *pl, const char *group, const uint32_t *members, uint32_t n)
{
    if (n > OMX_HOSTED_STAGE_PORT_CHANNELS)
        return LV2_CODE_PORT_TOO_WIDE;
    memcpy(a->port, members, n * sizeof(*members));
    a->n = n;
    a->kind = kind_of_count(n);
    if (group)
        group_order(a, pl);
    a->name = port_name(pl, group != NULL, members[0]);
    return a->name ? NULL : LV2_CODE_NO_REALISATION;
}

/*
 * One side's audio ports, by the port-group rules: side chains (lv2:isSideChain, pg:sideChainOf on the port or on its
 * group) are auxiliary whatever else applies (rule 4); of the rest,
 *  1. a main group declared (pg:mainInput, pg:mainOutput) that has members on this side is the main port;
 *  2. else the group of the first grouped port is;
 *  3. else, no group at all: up to two ports are the main port, more than two as many as the other side's main port is
 *     wide (`other`: its main group's members by rule 1 or 2, else its ungrouped ports; side chains and auxiliary groups
 *     never count) are one main port of that width, and otherwise the first two are the main port.
 * Every other audio port is auxiliary: the members of one pg:group one port, an ungrouped port one mono port, in the
 * order of their first member, up to LV2_CORE_AUX_PORTS of them with the side's CV ports (one more is too many ports).
 * A port of more than OMX_HOSTED_STAGE_PORT_CHANNELS channels is too wide. Fills p->main_in and p->aux_in, or p->main_out and
 * p->aux_out; returns the refusal, or NULL.
 */
static const char *read_side(struct lv2_plugin *p, const LilvPlugin *pl, int is_input)
{
    const uint32_t n = L.lilv_plugin_get_num_ports(pl), other = side_main_width(pl, n, !is_input);
    struct lv2_audio_port *main = is_input ? &p->main_in : &p->main_out;
    struct lv2_audio_port *aux = is_input ? p->aux_in : p->aux_out;
    uint32_t *n_aux = is_input ? &p->n_aux_in : &p->n_aux_out;
    const uint32_t n_cv = is_input ? p->n_cv_in : p->n_cv_out;
    struct side_port *sp = calloc(n ? n : 1u, sizeof(*sp));
    uint32_t *members = calloc(n ? n : 1u, sizeof(*members));
    LilvNodes *mg = L.lilv_plugin_get_value(pl, g.node[is_input ? N_PG_MAIN_INPUT : N_PG_MAIN_OUTPUT]);
    char *declared = first_string(mg);
    const char *main_group = NULL, *refusal = NULL;
    uint32_t ns = 0, i, j, plain = 0, grouped = 0, nm;

    L.lilv_nodes_free(mg);
    if (!sp || !members)
        refusal = LV2_CODE_NO_REALISATION;
    for (i = 0; i < n && !refusal; i++)
    {
        const LilvPort *port;

        if (!audio_of(pl, i, is_input))
            continue;
        port = L.lilv_plugin_get_port_by_index(pl, i);
        sp[ns].index = i;
        sp[ns].group = port_group(pl, port);
        sp[ns].side_chain = L.lilv_port_has_property(pl, port, g.node[N_IS_SIDECHAIN]) || port_has(pl, port, N_PG_SIDECHAIN_OF)
                            || group_has(pl, port, N_PG_SIDECHAIN_OF);
        if (!sp[ns].side_chain)
        {
            plain++;
            grouped += sp[ns].group != NULL;
            // rule 1: the declared main group, when a port of this side carries it
            if (declared && sp[ns].group && strcmp(sp[ns].group, declared) == 0)
                main_group = declared;
        }
        ns++;
    }
    // rule 2: the first group in port order
    for (i = 0; i < ns && !refusal && !main_group && grouped; i++)
        if (!sp[i].side_chain && sp[i].group)
            main_group = sp[i].group;
    // the main port's members: the main group's, or by rule 3 among ungrouped ports
    for (i = 0, nm = 0; i < ns && !refusal; i++)
    {
        if (sp[i].side_chain)
            continue;
        if (main_group)
            sp[i].main = sp[i].group && strcmp(sp[i].group, main_group) == 0;
        else
            sp[i].main = plain <= 2 || plain == other || nm < 2;
        if (sp[i].main)
            members[nm++] = sp[i].index;
    }
    if (!refusal && nm)
        refusal = describe(main, pl, main_group, members, nm);
    // the auxiliary ports, in the order of their first member. A member of the main group that carries lv2:isSideChain is
    // one of them (rule 4), named after the main group it is declared in
    for (i = 0; i < ns && !refusal; i++)
    {
        uint32_t m = 0;

        if (sp[i].main || sp[i].index == UINT32_MAX)
            continue;
        for (j = i; j < ns; j++)
        {
            if (sp[j].main || sp[j].index == UINT32_MAX)
                continue;
            if (j == i || (sp[i].group && sp[j].group && strcmp(sp[i].group, sp[j].group) == 0))
            {
                members[m++] = sp[j].index;
                if (j != i)
                    sp[j].index = UINT32_MAX;   // taken by this port
            }
        }
        if (*n_aux + n_cv >= LV2_CORE_AUX_PORTS)
            refusal = LV2_CODE_TOO_MANY_PORTS;
        else
            refusal = describe(&aux[(*n_aux)++], pl, sp[i].group, members, m);
    }
    for (i = 0; sp && i < ns; i++)
        free(sp[i].group);
    free(sp);
    free(members);
    free(declared);
    return refusal;
}

/** @brief The lv2:symbol of the plugin's MIDI input and MIDI output, whatever class of port they are (atom, event or
 * llext:MidiPort), kept as an audio port's is: the name a host gives its note port (omx_clap_lv2_note_port_symbol).
 * PRE: read_ports has read every port of `pl` into `p`.
 * POST: 0, and port_symbol holds the symbol of each of the two that the plugin has, "" for one that states none: the
 * invariant `midi-ports-named` of the plugin (lv2_core.h); -1 when memory runs out. */
static int midi_port_symbols(struct lv2_plugin *p, const LilvPlugin *pl)
{
    const int32_t in = p->midi_in_port, out = p->midi_out_port, side[2] = { in, out };
    uint32_t k;

    for (k = 0; k < 2; k++)
    {
        const char *symbol;

        if (side[k] < 0)
            continue;
        OMXC_PRE((uint32_t)side[k] < p->n_ports && !p->port_symbol[side[k]]);
        symbol = L.lilv_node_as_string(L.lilv_port_get_symbol(pl, L.lilv_plugin_get_port_by_index(pl, (uint32_t)side[k])));
        p->port_symbol[side[k]] = strdup(symbol ? symbol : "");
        if (!p->port_symbol[side[k]])
            return -1;
    }
    OMXC_POST((in < 0 || p->port_symbol[in] != NULL) && (out < 0 || p->port_symbol[out] != NULL));
    OMXC_INVARIANT(in >= -1 && in < (int64_t)p->n_ports && out >= -1 && out < (int64_t)p->n_ports && (in != out || in == -1));
    return 0;
}

/** @brief Read every port, or name the refusal, before any binary.
 * PRE: `p` is a plugin whose ports are not read yet.
 * POST: NULL with every port in `p`, its invariant `midi-ports-named` held; else a code of lv2_core.h, and `p` is only
 * good to be freed. */
static const char *read_ports(struct lv2_plugin *p, const LilvPlugin *pl)
{
    const uint32_t n = L.lilv_plugin_get_num_ports(pl);
    uint32_t nout = 0, i;
    const char *refusal;
    int has_bypass = 0;

    OMXC_PRE(!p->controls && !p->port_symbol && !p->param_list);
    p->controls = calloc(n ? n : 1u, sizeof(*p->controls));
    p->port_symbol = calloc(n ? n : 1u, sizeof(*p->port_symbol));
    if (!p->controls || !p->port_symbol)
        return LV2_CODE_NO_REALISATION;
    p->latency_port = -1;
    p->patch_in = p->patch_out = -1;
    p->midi_in_port = -1;
    p->midi_out_port = -1;
    p->time_port = -1;
    p->n_ports = n;
    for (i = 0; i < n; i++)
    {
        const LilvPort *port = L.lilv_plugin_get_port_by_index(pl, i);
        const int input = L.lilv_port_is_a(pl, port, g.node[N_INPUT]);
        struct lv2_control *c;
        const char *symbol;

        if (L.lilv_port_is_a(pl, port, g.node[N_LL_MIDI]))
        {
            // an llext:MidiPort (ll-plugins' MIDI port, the event extension's predecessor: zynadd's MIDI input) is a
            // MIDI port as the atom one is, over an LV2_MIDI buffer (lv2_ll_midi.h), and the only MIDI port in its
            // direction: beside any other MIDI port, in either index order (a second llext:MidiPort, or an atom or
            // ev:EventPort MIDI port, which the arms below refuse when the first was an ll port), the plugin is one more
            // MIDI port than the adapter feeds (#284)
            if (input ? p->midi_in_port >= 0 : p->midi_out_port >= 0)
                return LV2_CODE_MIDI_IN;
            if (input)
            {
                p->midi_in_port = (int32_t)i;
                p->midi_in_ll = 1;
            }
            else
            {
                p->midi_out_port = (int32_t)i;
                p->midi_out_ll = 1;
            }
            continue;
        }
        if (L.lilv_port_is_a(pl, port, g.node[N_EVENT]) && !L.lilv_port_is_a(pl, port, g.node[N_ATOM]))
        {
            // an ev:EventPort (the event extension, atom's predecessor: ll-plugins' rudolf556 and control2midi) that
            // supports midi:MidiEvent is a MIDI port as the atom one is, over an LV2_Event_Buffer: the first each way
            // is the note path's, one after it is fed an empty buffer every block or offered one and never read. One
            // that supports no midi:MidiEvent carries events no buffer here writes or reads
            // a port carries more than one kind when a plugin declares both the deprecated ev:EventPort and its
            // successor atom:AtomPort on the same port (a transitional declaration some hosts' generators still
            // emit): the atom arm below reads it, the modern buffer this host ever offers it
            uint32_t *count = input ? &p->n_event_in : &p->n_event_out;

            if (!L.lilv_port_supports_event(pl, port, g.node[N_MIDI_EVENT]))
                return LV2_CODE_MIDI_IN;
            if (input ? p->midi_in_port < 0 : p->midi_out_port < 0)
            {
                if (input)
                {
                    p->midi_in_port = (int32_t)i;
                    p->midi_in_event = 1;
                }
                else
                {
                    p->midi_out_port = (int32_t)i;
                    p->midi_out_event = 1;
                }
                continue;
            }
            if (input ? p->midi_in_ll : p->midi_out_ll)       // an llext:MidiPort is the only MIDI port its way
                return LV2_CODE_MIDI_IN;
            if (*count >= (input ? LV2_CORE_ATOM_IN_PORTS : LV2_CORE_NOTIFY_PORTS))
                return LV2_CODE_MIDI_IN;
            (input ? p->event_in : p->event_out)[(*count)++] = i;
            continue;
        }
        if (L.lilv_port_is_a(pl, port, g.node[N_ATOM]) && L.lilv_port_supports_event(pl, port, g.node[N_MIDI_EVENT]))
        {
            // a MIDI port is an atom:Sequence that supports midi:MidiEvent, one input and one output at most. One that
            // also takes patch:Message is the patch port too: one sequence the note path and the parameter path both
            // fill, in frame order, or both readers read (the lsp samplers, midimap, midifile); a second patch port
            // beside it is one more than the mapping carries
            // a MIDI port after the first: an input is fed an empty sequence every block, an output is offered a buffer
            // and drained, as the other atom ports are (carla's midijoin, 16 inputs; midisplit, 16 outputs); the note path
            // is the first port's in index order
            if (input ? p->midi_in_port >= 0 : p->midi_out_port >= 0)
            {
                LilvNodes *rsz;

                if (input ? p->midi_in_ll : p->midi_out_ll)   // an llext:MidiPort is the only MIDI port its way
                    return LV2_CODE_MIDI_IN;
                rsz = L.lilv_port_get_value(pl, port, g.node[N_RSZ_MIN]);

                if (input ? p->n_atom_in >= LV2_CORE_ATOM_IN_PORTS : p->n_notify >= LV2_CORE_NOTIFY_PORTS)
                {
                    L.lilv_nodes_free(rsz);
                    return LV2_CODE_MIDI_IN;
                }
                if (input)
                {
                    p->atom_in[p->n_atom_in++] = i;
                    p->atom_in_min = rsz_max(rsz, p->atom_in_min);
                }
                else
                {
                    p->notify_out[p->n_notify++] = i;
                    p->notify_min = rsz_max(rsz, p->notify_min);
                }
                L.lilv_nodes_free(rsz);
                continue;
            }
            if (L.lilv_port_supports_event(pl, port, g.node[N_PATCH_MESSAGE]))
            {
                LilvNodes *rsz = L.lilv_port_get_value(pl, port, g.node[N_RSZ_MIN]);

                if (input ? p->patch_in >= 0 : p->patch_out >= 0)
                {
                    L.lilv_nodes_free(rsz);
                    return input ? LV2_CODE_ATOM_IN : LV2_CODE_MIDI_IN;
                }
                if (input)
                {
                    p->patch_in = (int32_t)i;
                    p->patch_in_shared = 1;
                    p->patch_time = L.lilv_port_supports_event(pl, port, g.node[N_TIME_POSITION]) ? 1 : 0;
                }
                else
                {
                    p->patch_out = (int32_t)i;
                    p->patch_out_shared = 1;
                }
                p->atom_min = rsz_max(rsz, p->atom_min);
                L.lilv_nodes_free(rsz);
            }
            else
            {
                // the plain MIDI port, not shared with the patch port: its own rsz:minimumSize, read here since
                // this is the only arm that ever sees the first MIDI port before deciding what it is
                LilvNodes *rsz = L.lilv_port_get_value(pl, port, g.node[N_RSZ_MIN]);

                p->midi_min = rsz_max(rsz, p->midi_min);
                L.lilv_nodes_free(rsz);
                if (input)
                    p->midi_time = L.lilv_port_supports_event(pl, port, g.node[N_TIME_POSITION]) ? 1 : 0;
            }
            if (input)
                p->midi_in_port = (int32_t)i;
            else
                p->midi_out_port = (int32_t)i;
            continue;
        }
        if (L.lilv_port_is_a(pl, port, g.node[N_ATOM]) && input && p->time_port < 0 && port_takes_time(pl, port))
        {
            // the transport's port: a sequence input that takes time:Position and no patch:Message (§6.6); whatever else it
            // lists (atom:Sequence, the plugin's own objects) it is sent nothing of
            p->time_port = (int32_t)i;
            continue;
        }
        if (L.lilv_port_is_a(pl, port, g.node[N_ATOM]))
        {
            const char *refused = atom_port(p, pl, port, input, i);

            if (refused)
                return refused;
            continue;
        }
        if (L.lilv_port_is_a(pl, port, g.node[N_CV]))
        {
            // a CV port is a mono audio port of its own, each way, counted with the side's auxiliary ports against their
            // limit (read_side adds the auxiliary ports to this count); CV ports alone past it are refused here
            uint32_t *count = input ? &p->n_cv_in : &p->n_cv_out;
            char **name = input ? p->cv_in_name : p->cv_out_name;
            const char *sym = L.lilv_node_as_string(L.lilv_port_get_symbol(pl, port));

            if (*count >= LV2_CORE_AUX_PORTS)
                return LV2_CODE_TOO_MANY_PORTS;
            name[*count] = node_dup(L.lilv_port_get_name(pl, port), sym ? sym : "");
            p->port_symbol[i] = strdup(sym ? sym : "");
            if (!name[*count] || !p->port_symbol[i])
                return LV2_CODE_NO_REALISATION;
            (input ? p->cv_in : p->cv_out)[(*count)++] = i;
            continue;
        }
        if (L.lilv_port_is_a(pl, port, g.node[N_AUDIO]))
        {
            // the name a host that names its ports as mod-host does gives this one (omx_clap_lv2_port_symbol)
            symbol = L.lilv_node_as_string(L.lilv_port_get_symbol(pl, port));
            p->port_symbol[i] = strdup(symbol ? symbol : "");
            if (!p->port_symbol[i])
                return LV2_CODE_NO_REALISATION;
            nout += !input;
            continue;
        }
        if (!L.lilv_port_is_a(pl, port, g.node[N_CONTROL]))
            return LV2_CODE_NO_REALISATION;
        symbol = L.lilv_node_as_string(L.lilv_port_get_symbol(pl, port));
        if (!input && p->latency_port < 0
            && (port_designated(pl, port, N_LATENCY) || L.lilv_port_has_property(pl, port, g.node[N_REPORTS_LATENCY])))
        {
            struct lv2_control range = { .kind = LV2_CONTROL_OUTPUT };

            p->latency_port = (int32_t)i;
            port_range(pl, port, input, &range);
            p->latency_def = range.def;
            continue;
        }
        c = &p->controls[p->n_controls++];
        c->port = i;
        c->symbol = strdup(symbol ? symbol : "");
        c->name = node_dup(L.lilv_port_get_name(pl, port), c->symbol ? c->symbol : "");
        if (!c->symbol || !c->name)
            return LV2_CODE_NO_REALISATION;
        c->props = port_props(pl, port);
        port_range(pl, port, input, c);
        c->unit = port_unit(pl, port);
        c->range_steps = port_steps(pl, port);
        if (!input)
        {
            c->kind = LV2_CONTROL_OUTPUT;
        }
        else if (!has_bypass && port_designated(pl, port, N_ENABLED))
        {
            c->kind = LV2_CONTROL_BYPASS;
            c->def = 1.0f;      // held at the value that keeps the plugin processing
            has_bypass = 1;
        }
        else if (!has_bypass && strcmp(c->symbol, "bypass") == 0)
        {
            c->kind = LV2_CONTROL_BYPASS;
            c->def = 0.0f;
            has_bypass = 1;
        }
        else
        {
            c->kind = LV2_CONTROL_INPUT;
        }
        if (port_points(pl, port, c) != 0)
            return LV2_CODE_NO_REALISATION;
        control_group_read(pl, port, &c->order);
    }
    if (midi_port_symbols(p, pl) != 0)
        return LV2_CODE_NO_REALISATION;
    refusal = read_side(p, pl, 1);
    if (!refusal)
        refusal = read_side(p, pl, 0);
    if (refusal)
        return refusal;
    p->in_legs = p->main_in.n;
    p->legs = p->main_out.n;
    if (nout == 0)
    {
        // no audio output. A MIDI tool (a MIDI output), an analyser (audio inputs), a control-only plugin (control ports
        // alone) or a MIDI sink (a MIDI input and control ports) is hosted with the strip's audio passing through it
        // untouched, the host's placement, never the plugin's own audio (#183, #253); its control outputs read after
        // every block. A plugin with no port at all has nothing the host feeds or reads
        if (n == 0)
            return LV2_CODE_NO_AUDIO_OUTPUT;
        p->passthrough = 1;
        p->legs = p->in_legs;
    }
    else if (p->main_out.n == 0)
    {
        // every audio output is a side chain or an aux group: read_side already filled p->aux_out with them (rule 4
        // and the grouping above never depend on a main port existing), so there is nothing to refuse here, only
        // nothing to call the main pair; host it like a plugin with no audio output at all, and keep the aux outputs
        p->passthrough = 1;
        p->legs = p->in_legs;
    }
    if (p->patch_in >= 0 && (refusal = read_patches(p, pl)) != NULL)
        return refusal;                 // a property is writable only through an input port
    // the listing order of the control ports and the numeric patch parameters together (lv2_param_order.h)
    p->param_list = calloc(p->n_controls + p->n_patches ? p->n_controls + p->n_patches : 1u, sizeof(*p->param_list));
    if (!p->param_list
        || lv2_param_order(p->controls, p->n_controls, p->patches, p->n_patches, p->param_list) != 0)
        return LV2_CODE_NO_REALISATION;
    OMXC_POST(p->n_ports == n && p->param_list != NULL);
    return NULL;
}

/* the first of a port's roles, in lv2_port_role's order: a control is the next of controls[*k], and takes it */
static uint16_t port_role(const struct lv2_plugin *p, uint32_t i, uint32_t *k, uint32_t *leg, uint32_t *c)
{
    *leg = 0; /* the main legs and the patch/MIDI/time ports return early: their leg is 0, never unset */
    for (*c = 0; *c < p->main_in.n; (*c)++)
        if (p->main_in.port[*c] == i)
            return LV2_ROLE_MAIN_IN;
    for (*c = 0; *c < p->main_out.n; (*c)++)
        if (p->main_out.port[*c] == i)
            return LV2_ROLE_MAIN_OUT;
    *c = 0;
    if (p->patch_in >= 0 && !p->patch_in_shared && (uint32_t)p->patch_in == i)
        return LV2_ROLE_PATCH_IN;
    if (p->patch_out >= 0 && !p->patch_out_shared && (uint32_t)p->patch_out == i)
        return LV2_ROLE_PATCH_OUT;
    if (p->midi_in_port >= 0 && (uint32_t)p->midi_in_port == i)
        return LV2_ROLE_MIDI_IN;
    if (p->midi_out_port >= 0 && (uint32_t)p->midi_out_port == i)
        return LV2_ROLE_MIDI_OUT;
    if (p->time_port >= 0 && (uint32_t)p->time_port == i)
        return LV2_ROLE_TIME;
    for (*leg = 0; *leg < p->n_notify; (*leg)++)
        if (p->notify_out[*leg] == i)
            return LV2_ROLE_NOTIFY;
    for (*leg = 0; *leg < p->n_atom_in; (*leg)++)
        if (p->atom_in[*leg] == i)
            return LV2_ROLE_ATOM_IN;
    for (*leg = 0; *leg < p->n_event_in; (*leg)++)
        if (p->event_in[*leg] == i)
            return LV2_ROLE_EVENT_IN;
    for (*leg = 0; *leg < p->n_event_out; (*leg)++)
        if (p->event_out[*leg] == i)
            return LV2_ROLE_EVENT_OUT;
    for (*leg = 0; *leg < p->n_aux_in; (*leg)++)
        for (*c = 0; *c < p->aux_in[*leg].n; (*c)++)
            if (p->aux_in[*leg].port[*c] == i)
                return LV2_ROLE_AUX_IN;
    for (*leg = 0; *leg < p->n_aux_out; (*leg)++)
        for (*c = 0; *c < p->aux_out[*leg].n; (*c)++)
            if (p->aux_out[*leg].port[*c] == i)
                return LV2_ROLE_AUX_OUT;
    *c = 0;
    for (*leg = 0; *leg < p->n_cv_in; (*leg)++)
        if (p->cv_in[*leg] == i)
            return LV2_ROLE_CV_IN;
    for (*leg = 0; *leg < p->n_cv_out; (*leg)++)
        if (p->cv_out[*leg] == i)
            return LV2_ROLE_CV_OUT;
    *leg = 0;
    if (p->latency_port >= 0 && (uint32_t)p->latency_port == i)
        return LV2_ROLE_LATENCY;
    if (*k < p->n_controls && p->controls[*k].port == i)
    {
        *leg = (*k)++;
        return LV2_ROLE_CONTROL;
    }
    return LV2_ROLE_NONE;
}

/* every port's role, by its index: what an instance connects it to */
static const char *read_roles(struct lv2_plugin *p)
{
    uint32_t i, k, leg, c;

    p->roles = calloc(p->n_ports ? p->n_ports : 1u, sizeof(*p->roles));
    if (!p->roles)
        return LV2_CODE_NO_REALISATION;
    for (i = 0, k = 0; i < p->n_ports; i++)
    {
        p->roles[i].role = port_role(p, i, &k, &leg, &c);
        p->roles[i].leg = leg;
        p->roles[i].channel = (uint16_t)c;
    }
    return NULL;
}

/* What a port class needs of the host whether or not the plugin's TTL says so: the features the host must offer for a
 * port of the class to be realised. A plugin with such a port and one of them not offered is refused
 * hosting.features.missing from the TTL, before its binary is opened, under strict options or not: it never declared
 * the feature, so nothing says it can do without it, and a plugin that calls a host feature it was not handed takes the
 * whole process down (there is no catching a jump to address 0 in-process; a plugin that lies in its TTL in a way no
 * port betrays is for a worker of its own to contain, not this reader). A port that is also of `except` is realised
 * as that class instead and needs nothing here.
 * An ev:EventPort's event types are uri-map's ids under the event map, and the event extension's feature is the
 * port's host contract: the original ll-plugins (arpeggiator, control2midi, klaviatur) declare neither, and call
 * uri-map's callback unchecked in their instantiate. One row per port class; a class that loses its host feature
 * loses its plugins here, by this name. */
static const struct
{
    int node;
    int except;                     // N_COUNT: none
    const char *needs[3];           // NULL-terminated
} g_port_needs[] = {
    { N_EVENT, N_ATOM, { LV2_URI_MAP_URI, LV2_EVENT_URI, NULL } },
};

/* the features the open under way on this thread is missing (lv2_plugin_missing_features) */
static _Thread_local char g_missing[LV2_CORE_MISSING_MAX];

/* `uri` named among the missing features, once, only whole, and in URI order: lilv answers a plugin's features in
 * an order of its own, so the line the host logs reads the same for the same plugin whatever lilv's order */
static void missing_add(const char *uri)
{
    const size_t have = strlen(g_missing), n = strlen(uri);
    char *at = g_missing;

    if (have + (have ? 1u : 0u) + n >= sizeof(g_missing))
        return;
    // the first URI that sorts after it, or the end
    while (*at)
    {
        const size_t len = strcspn(at, " ");
        const int c = strncmp(at, uri, len < n ? len : n);

        if (c == 0 && len == n)
            return;     // named already: a port need and a requiredFeature may be one URI
        if (c > 0 || (c == 0 && len > n))
            break;
        at += len;
        at += *at == ' ';
    }
    if (*at)
    {
        memmove(at + n + 1u, at, strlen(at) + 1u);
        memcpy(at, uri, n);
        at[n] = ' ';
    }
    else
    {
        if (at != g_missing)
            *at++ = ' ';
        memcpy(at, uri, n + 1u);
    }
}

/* every port against g_port_needs: NULL, or LV2_CODE_FEATURES_MISSING when a port needs a feature not offered, each
 * such feature named (missing_add) */
static const char *read_port_needs(const LilvPlugin *pl)
{
    const uint32_t n = L.lilv_plugin_get_num_ports(pl);
    const char *refused = NULL;
    uint32_t i, r, k;

    for (i = 0; i < n; i++)
    {
        const LilvPort *port = L.lilv_plugin_get_port_by_index(pl, i);

        for (r = 0; r < sizeof(g_port_needs) / sizeof(g_port_needs[0]); r++)
        {
            if (!L.lilv_port_is_a(pl, port, g.node[g_port_needs[r].node]))
                continue;
            if (g_port_needs[r].except != N_COUNT && L.lilv_port_is_a(pl, port, g.node[g_port_needs[r].except]))
                continue;
            for (k = 0; g_port_needs[r].needs[k]; k++)
                if (!lv2_feature_offered_within(lv2_core_feature_options(), lv2_features_configured(), g_port_needs[r].needs[k]))
                {
                    missing_add(g_port_needs[r].needs[k]);
                    refused = LV2_CODE_FEATURES_MISSING;
                }
        }
    }
    return refused;
}

/* what a feature says of the plugin, required or optional alike */
static void feature_note(struct lv2_plugin *p, const char *uri)
{
    p->safe_restore |= strcmp(uri, LV2_STATE__threadSafeRestore) == 0;
    p->hard_rt |= strcmp(uri, LV2_CORE__hardRTCapable) == 0;
    p->in_place_broken |= strcmp(uri, LV2_CORE__inPlaceBroken) == 0;
}

/* lv2:requiredFeature, and the refusal of one outside the configured list, each such feature named (missing_add) */
static const char *read_required(struct lv2_plugin *p, const LilvPlugin *pl)
{
    LilvNodes *req = L.lilv_plugin_get_required_features(pl);
    uint32_t n = 0, k = 0;
    const char *refused = NULL;
    LilvIter *it;

    for (it = req ? L.lilv_nodes_begin(req) : NULL; req && !L.lilv_nodes_is_end(req, it); it = L.lilv_nodes_next(req, it))
        n++;
    p->required = calloc(n + 1u, sizeof(*p->required));
    for (it = req ? L.lilv_nodes_begin(req) : NULL; p->required && req && !L.lilv_nodes_is_end(req, it); it = L.lilv_nodes_next(req, it))
    {
        p->required[k] = strdup(L.lilv_node_as_uri(L.lilv_nodes_get(req, it)));
        if (!p->required[k])
            break;
        k++;
    }
    L.lilv_nodes_free(req);
    if (!p->required || k != n)
        return LV2_CODE_NO_REALISATION;
    // state:threadSafeRestore, required or optional: the plugin's restore() may run beside run(), so a load while active
    // needs no restart
    for (k = 0; k < n; k++)
        feature_note(p, p->required[k]);
    req = L.lilv_plugin_get_optional_features(pl);
    for (it = req ? L.lilv_nodes_begin(req) : NULL; req && !L.lilv_nodes_is_end(req, it); it = L.lilv_nodes_next(req, it))
        feature_note(p, L.lilv_node_as_uri(L.lilv_nodes_get(req, it)));
    if (req)
        L.lilv_nodes_free(req);
    for (k = 0; k < n && lv2_core_feature_options()->strict; k++)
    {
        // state:threadSafeRestore is the plugin's own declaration, not a feature to hand over
        if (strcmp(p->required[k], LV2_STATE__threadSafeRestore) == 0)
            continue;
        if (!lv2_feature_offered_within(lv2_core_feature_options(), lv2_features_configured(), p->required[k]))
        {
            missing_add(p->required[k]);
            refused = LV2_CODE_FEATURES_MISSING;
        }
    }
    return refused;
}


/*
************************************************************************************************************************
*           GLOBAL FUNCTIONS: THE PLUGIN
************************************************************************************************************************
*/

void lv2_plugin_close(struct lv2_plugin *p)
{
    uint32_t i, k;

    if (!p)
        return;
    if (p->binary)
        dlclose(p->binary);
    if (p->uri_node)
        L.lilv_node_free(p->uri_node);
    for (i = 0; p->required && p->required[i]; i++)
        free(p->required[i]);
    free(p->required);
    for (k = 0; p->controls && k < p->n_controls; k++)
    {
        for (i = 0; i < p->controls[k].n_points; i++)
            free(p->controls[k].points[i].label);
        free(p->controls[k].points);
        free(p->controls[k].symbol);
        free(p->controls[k].name);
        free(p->controls[k].unit);
        free(p->controls[k].order.group);
    }
    free(p->controls);
    for (k = 0; p->patches && k < p->n_patches; k++)
    {
        free(p->patches[k].uri);
        free(p->patches[k].symbol);
        free(p->patches[k].name);
        free(p->patches[k].order.group);
    }
    free(p->patches);
    free(p->param_list);
    for (k = 0; p->texts && k < p->n_texts; k++)
    {
        free(p->texts[k].uri);
        free(p->texts[k].name);
        free(p->texts[k].symbol);
    }
    free(p->texts);
    free(p->roles);
    for (i = 0; p->port_symbol && i < p->n_ports; i++)
        free(p->port_symbol[i]);
    free(p->port_symbol);
    free(p->main_in.name);
    free(p->main_out.name);
    for (i = 0; i < LV2_CORE_AUX_PORTS; i++)    // every slot: a refused open has named some ports, not set the counts
    {
        if (p->aux_in)
            free(p->aux_in[i].name);
        if (p->aux_out)
            free(p->aux_out[i].name);
    }
    free(p->aux_in);
    free(p->aux_out);
    for (i = 0; i < LV2_CORE_AUX_PORTS; i++)
    {
        free(p->cv_in_name[i]);
        free(p->cv_out_name[i]);
    }
    free(p->uri);
    free(p->bundle_path);
    lv2_bundle_unref(p->bundle);
    free(p);
}

/* hint `index`'s property: the namespace and its word in lower camel case, as the contract's Turtle names it */
static void hint_property(uint32_t index, char *out, size_t size)
{
    const char *w = resource_hints_table[index].word;
    size_t n = (size_t)snprintf(out, size, "%s", LV2_CORE_RESOURCE_HINTS_NS);

    for (; *w && n + 1 < size; w++)
        if (*w == '-' && w[1])
            out[n++] = (char)(w[1] >= 'a' && w[1] <= 'z' ? w[1] - 'a' + 'A' : w[1]), w++;
        else
            out[n++] = *w;
    out[n] = '\0';
}

/* the figure of one hint's value in its unit: NULL with `*figure`, or the refusal. A flag is an xsd:boolean; a size, a
 * count or a time an integer literal (xsd:integer, or the xsd:unsignedLong and xsd:unsignedInt of the contract's ranges,
 * which lilv reads as text) of decimal digits, never a boolean, a decimal or a resource */
static const char *hint_figure(const LilvNode *v, uint32_t index, uint64_t *figure)
{
    const char *text, *c;
    unsigned long long n;
    int digits = 0;

    if (!L.lilv_node_is_literal(v))
        return LV2_CODE_HINT_WRONG_UNIT;
    if (resource_hint_max(index) == 1u)
    {
        if (!L.lilv_node_is_bool(v))
            return LV2_CODE_HINT_WRONG_UNIT;
        *figure = L.lilv_node_as_bool(v) ? 1u : 0u;
        return NULL;
    }
    if (L.lilv_node_is_bool(v) || L.lilv_node_is_float(v))
        return LV2_CODE_HINT_WRONG_UNIT;
    text = L.lilv_node_as_string(v);
    c = text && (*text == '-' || *text == '+') ? text + 1 : text;
    for (; c && *c >= '0' && *c <= '9'; c++)
        digits++;
    if (!text || !digits || *c)
        return LV2_CODE_HINT_WRONG_UNIT;
    if (*text == '-')
    {
        for (c = text + 1; *c == '0'; c++)
            ;
        if (*c)
            return LV2_CODE_HINT_OUT_OF_RANGE;  // below zero; -0 is 0
    }
    errno = 0;
    n = strtoull(*text == '-' || *text == '+' ? text + 1 : text, NULL, 10);
    if (errno == ERANGE || n > resource_hint_max(index))
        return LV2_CODE_HINT_OUT_OF_RANGE;
    *figure = n;
    return NULL;
}

/* The omxres properties of the plugin, whole or refused: a hint it does not state is unknown and its bit clear; one
 * whose figure is not in its unit or past its member refuses them all with its code. Read from the bundle's data alone,
 * the binary never opened. lilv answers one value of a property however many literals the data gives it, so a hint
 * stated twice reads as the one lilv answers: there is no second figure here to refuse it by. */
static void resource_hints_read(struct lv2_plugin *p, const LilvPlugin *pl)
{
    omx_resource_hints_t h;
    char uri[160];
    uint32_t i;

    memset(&p->hints, 0, sizeof(p->hints));
    p->hints_why = NULL;
    memset(&h, 0, sizeof(h));
    // refused by the codes of HOSTING_RESOURCE_HINTS_CODES (data/hosting/resource-hints.json)
    for (i = 0; i < OMX_RESOURCE_HINT_COUNT && !p->hints_why; i++)
    {
        LilvNode *pred;
        LilvNodes *vals;
        uint64_t figure = 0;

        hint_property(i, uri, sizeof(uri));
        pred = L.lilv_new_uri(g.world, uri);
        vals = pred ? L.lilv_plugin_get_value(pl, pred) : NULL;
        if (pred)
            L.lilv_node_free(pred);
        if (!vals)
            continue;
        if (nodes_count(vals) != 0u)
        {
            p->hints_why = hint_figure(L.lilv_nodes_get(vals, L.lilv_nodes_begin(vals)), i, &figure);
            if (!p->hints_why)
            {
                h.declared |= resource_hints_table[i].bit;
                resource_hint_set(&h, i, figure);
            }
        }
        L.lilv_nodes_free(vals);
    }
    if (!p->hints_why)
        p->hints = h;
}

/** Whether the plugin's MIDI input, the note path's port, declares the MPE port property (docs/note-dialects.md): the
 * term read generically, as any port property, on whichever MIDI input read_ports took (an atom MIDI port, an
 * ev:EventPort or an llext:MidiPort). On another port it says nothing: only the port the notes reach reads them.
 * PRE: `p` read by read_ports (`midi_in_port` -1 or one of its ports), `pl` its lilv plugin.
 * POST: 1 when that input has lv2:portProperty omxmidi:mpe, 0 when it has not or there is no MIDI input. */
static int midi_in_reads_mpe(const struct lv2_plugin *p, const LilvPlugin *pl)
{
    const LilvPort *port = NULL;
    int mpe = 0;

    assert(p && pl && p->midi_in_port >= -1 && (p->midi_in_port < 0 || (uint32_t)p->midi_in_port < p->n_ports));
    if (p->midi_in_port >= 0)
        port = L.lilv_plugin_get_port_by_index(pl, (uint32_t)p->midi_in_port);
    if (port)
        mpe = L.lilv_port_has_property(pl, port, g.node[N_MIDI_MPE]) ? 1 : 0;
    assert(mpe == 0 || p->midi_in_port >= 0);
    return mpe;
}

struct lv2_plugin *lv2_plugin_open(struct lv2_bundle *bundle, const char *uri, char why[LV2_CORE_WHY_MAX])
{
    struct lv2_plugin *p;
    const LilvPlugin *pl;
    const char *refusal;

    g_missing[0] = '\0';
    if (!bundle || !uri || !g.world)
    {
        lv2_why_set(why, LV2_CODE_NO_REALISATION);
        return NULL;
    }
    p = calloc(1, sizeof(*p));
    if (!p)
    {
        lv2_why_set(why, LV2_CODE_NO_REALISATION);
        return NULL;
    }
    bundle->refs++;
    p->bundle = bundle;
    p->uri = strdup(uri);
    p->bundle_path = strdup(bundle->dir);
    p->uri_node = L.lilv_new_uri(g.world, uri);
    p->aux_in = calloc(LV2_CORE_AUX_PORTS, sizeof(*p->aux_in));
    p->aux_out = calloc(LV2_CORE_AUX_PORTS, sizeof(*p->aux_out));
    if (!p->uri || !p->bundle_path || !p->uri_node || !p->aux_in || !p->aux_out)
    {
        lv2_plugin_close(p);
        lv2_why_set(why, LV2_CODE_NO_REALISATION);
        return NULL;
    }
    // the plugin must be THIS bundle's: a URI another open bundle holds is not in this one
    pl = L.lilv_plugins_get_by_uri(L.lilv_world_get_all_plugins(g.world), p->uri_node);
    p->lilv_plugin = (void *)pl;
    refusal = !pl || !L.lilv_node_equals(L.lilv_plugin_get_bundle_uri(pl), bundle->node) ? LV2_CODE_NO_REALISATION : NULL;
    // every file a loaded manifest names for this URI (rdfs:seeAlso), a data bundle's too: lilv takes a plugin's files
    // when its own bundle loads, so a layout bundle loaded after it (lv2_world_load_data) would otherwise never be read.
    // A file read already is not read again
    if (!refusal)
        L.lilv_world_load_resource(g.world, p->uri_node);
    // before the ports are read: a port class whose host feature is not offered names that, whatever the reader makes
    // of the port
    if (!refusal)
        refusal = read_port_needs(pl);
    if (!refusal)
        refusal = read_ports(p, pl);
    if (!refusal)
        refusal = read_roles(p);
    if (!refusal)
        refusal = read_required(p, pl);
    // only a refusal for missing features names any
    if (!refusal || strcmp(refusal, LV2_CODE_FEATURES_MISSING) != 0)
        g_missing[0] = '\0';
    if (refusal)
    {
        lv2_plugin_close(p);
        lv2_why_set(why, refusal);
        return NULL;
    }
    resource_hints_read(p, pl);
    p->midi_in_mpe = midi_in_reads_mpe(p, pl);
    lv2_why_set(why, "");
    assert(p->bundle == bundle && (!why || why[0] == '\0'));
    return p;
}

/* the binary, RTLD_NOW so the first RT run() faults in no code page, walked to the URI */
const char *lv2_plugin_missing_features(void)
{
    return g_missing;
}

int lv2_plugin_load(struct lv2_plugin *p, char why[LV2_CORE_WHY_MAX])
{
    const LilvPlugin *pl = L.lilv_plugins_get_by_uri(L.lilv_world_get_all_plugins(g.world), p->uri_node);
    LV2_Descriptor_Function entry;
    char *path;
    uint32_t i;

    if (p->desc)
        return 0;
    path = pl ? L.lilv_file_uri_parse(L.lilv_node_as_uri(L.lilv_plugin_get_library_uri(pl)), NULL) : NULL;
    if (!path)
    {
        lv2_why_set(why, LV2_CODE_NO_REALISATION);
        return -1;
    }
    p->binary = dlopen(path, RTLD_NOW | RTLD_LOCAL);
    L.lilv_free(path);
    if (!p->binary)
    {
        lv2_why_set(why, LV2_CODE_NO_REALISATION);
        return -1;
    }
    *(void **)&entry = dlsym(p->binary, "lv2_descriptor");
    for (i = 0; entry && !p->desc; i++)
    {
        const LV2_Descriptor *d = entry(i);

        if (!d)
            break;
        if (strcmp(d->URI, p->uri) == 0)
            p->desc = d;
    }
    if (!p->desc)
    {
        lv2_why_set(why, LV2_CODE_NO_REALISATION);
        return -1;
    }
    return 0;
}


/*
************************************************************************************************************************
*           GLOBAL FUNCTIONS: THE DEFAULT STATE
************************************************************************************************************************
*/

/* the process's table as a map, for a plugin that was handed none */
static LV2_URID table_map(LV2_URID_Map_Handle h, const char *uri)
{
    (void)h;
    return lv2_urid_lookup(uri);
}

/* state:loadDefaultState over lilv-state, through the plugin's own URID map, or the process's table, which is the same
 * mapping, when the feature options withheld it: 0, or -1 without a world. The default state is the plugin's state:state;
 * a plugin whose description has none is restored nothing, as under mod-host: lilv would make an empty state of it, and
 * a plugin that resets what a restore does not name (calf Wavetable's modulation matrix) would lose its own defaults */
int lv2_plugin_default_state(struct omx_abi_guard *ag, const struct lv2_plugin *p, LV2_Handle handle,
                             const LV2_Feature *const *features)
{
    static LV2_URID_Map table = { NULL, table_map };
    LV2_URID_Map *map = &table;
    LilvInstance instance;
    LilvState *state;
    uint32_t i;

    for (i = 0; features && features[i]; i++)
        if (strcmp(features[i]->URI, LV2_URID__map) == 0)
            map = features[i]->data;
    if (!g.world)
        return -1;
    if (!L.lilv_world_ask(g.world, p->uri_node, g.node[N_STATE_STATE], NULL))
        return 0;
    state = L.lilv_state_new_from_world(g.world, map, p->uri_node);
    if (!state)
        return 0;       // no default state: nothing to restore
    instance.lv2_descriptor = p->desc;
    instance.lv2_handle = handle;
    instance.pimpl = NULL;
    OMX_ABI_VCALL(ag, "state.restore", L.lilv_state_restore, state, &instance, NULL, NULL, 0, features);
    L.lilv_state_free(state);
    return 0;
}

/*
************************************************************************************************************************
*           GLOBAL FUNCTIONS: THE STATE
************************************************************************************************************************
*/

/* what lilv reads and writes port values through: the plugin's input controls, by symbol, as floats */
struct state_io
{
    const struct lv2_plugin *p;
    float *controls;
    LV2_URID float_type;
    // the other number types a preset's pset:value may read as: an integer literal (pset:value 50) is an atom:Int
    LV2_URID double_type, int_type, long_type, bool_type;
    float *bypass;                  // the plugin's own bypass port as a preset states it, NAN for none; NULL: not told
};

static void state_io_types(struct state_io *io, LV2_URID_Map *map)
{
    io->float_type = map->map(map->handle, LV2_ATOM__Float);
    io->double_type = map->map(map->handle, LV2_ATOM__Double);
    io->int_type = map->map(map->handle, LV2_ATOM__Int);
    io->long_type = map->map(map->handle, LV2_ATOM__Long);
    io->bool_type = map->map(map->handle, LV2_ATOM__Bool);
}

/** Whether control k is the plugin's own bypass, of this symbol.
 * PRE: k is a control of p.
 * POST: 1 or 0. */
static int is_bypass_port(const struct lv2_plugin *p, uint32_t k, const char *symbol)
{
    int is;

    OMXC_PRE(k < p->n_controls && symbol != NULL);
    is = p->controls[k].kind == LV2_CONTROL_BYPASS && strcmp(p->controls[k].symbol, symbol) == 0;
    OMXC_POST(is == 0 || is == 1);
    return is;
}

/** The value lilv saves for a port: an input control's, and the plugin's own bypass when the host stated it for this save
 * (its control is held at the processing value, the bypass is the host's); the outputs are not in the state.
 * PRE: `user` is the save's state_io.
 * POST: a float with its size and type written, or NULL for a port the state does not have. */
static const void *state_get(const char *symbol, void *user, uint32_t *size, uint32_t *type)
{
    const struct state_io *io = user;
    const float *value = NULL;
    uint32_t k;

    OMXC_PRE(io != NULL && io->controls != NULL && symbol != NULL);
    for (k = 0; k < io->p->n_controls && !value; k++)
        if (io->p->controls[k].kind == LV2_CONTROL_INPUT && strcmp(io->p->controls[k].symbol, symbol) == 0)
            value = &io->controls[k];
        else if (io->bypass && !isnan(*io->bypass) && is_bypass_port(io->p, k, symbol))
            value = io->bypass;
    if (value)
    {
        *size = sizeof(float);
        *type = io->float_type;
    }
    OMXC_POST(!value || *size == sizeof(float));
    return value;
}

/** A port value the state carries, written to its input control as a float: a float, a double, an int, a long or a bool,
 * as lilv reads pset:value (an integer literal, mda Piano's pset:value 50, is an atom:Int); any other is ignored. The
 * plugin's own bypass is told apart, for the host.
 * PRE: `user` is the restore's state_io; `value` has `size` bytes.
 * POST: none: a port the plugin does not have changes nothing. */
static void state_set(const char *symbol, void *user, const void *value, uint32_t size, uint32_t type)
{
    const struct state_io *io = user;
    float f;
    uint32_t k;

    OMXC_PRE(io != NULL && io->controls != NULL && symbol != NULL);
    if (type == io->float_type && size == sizeof(float))
        memcpy(&f, value, sizeof(f));
    else if (type == io->double_type && size == sizeof(double))
    {
        double d;

        memcpy(&d, value, sizeof(d));
        f = (float)d;
    }
    else if ((type == io->int_type || type == io->bool_type) && size == sizeof(int32_t))
    {
        int32_t i;

        memcpy(&i, value, sizeof(i));
        f = (float)i;
    }
    else if (type == io->long_type && size == sizeof(int64_t))
    {
        int64_t l;

        memcpy(&l, value, sizeof(l));
        f = (float)l;
    }
    else
        return;
    for (k = 0; k < io->p->n_controls; k++)
        if (io->p->controls[k].kind == LV2_CONTROL_INPUT && strcmp(io->p->controls[k].symbol, symbol) == 0)
            io->controls[k] = f;
        else if (io->bypass && is_bypass_port(io->p, k, symbol))
            *io->bypass = f;
}

/* lilv_state_new_from_instance's eleven arguments in one, so the save goes through the guard as a one-argument call:
 * lilv calls the plugin's state:interface save inside it */
struct state_save_args
{
    const LilvPlugin *plugin;
    LilvInstance *instance;
    LV2_URID_Map *map;
    const char *scratch_dir;
    const char *copy_dir;
    struct state_io *io;
    const LV2_Feature *const *features;
};

static LilvState *state_save(const struct state_save_args *a)
{
    return L.lilv_state_new_from_instance(a->plugin, a->instance, a->map, a->scratch_dir, a->copy_dir, NULL, NULL,
                                          state_get, a->io, 0, a->features);
}

char *lv2_plugin_state_text(struct omx_abi_guard *ag, const struct lv2_plugin *p, LV2_Handle handle,
                            const float *controls, const LV2_Feature *const *features, LV2_URID_Map *map,
                            LV2_URID_Unmap *unmap, const char *scratch_dir, const char *copy_dir)
{
    struct state_save_args save;
    struct state_io io;
    LilvInstance instance;
    LilvState *state;
    char *text, *out;

    if (!p || !p->lilv_plugin || !g.world || !handle || !map || !unmap)
        return NULL;
    instance.lv2_descriptor = p->desc;
    instance.lv2_handle = handle;
    instance.pimpl = NULL;
    io.p = p;
    io.controls = (float *)controls;
    state_io_types(&io, map);
    io.bypass = NULL;       // the host keeps its bypass beside a state
    // the files the plugin made under its directory are copied out of it, so the state names what it held at the save
    save.plugin = p->lilv_plugin;
    save.instance = &instance;
    save.map = map;
    save.scratch_dir = scratch_dir;
    save.copy_dir = scratch_dir ? copy_dir : NULL;
    save.io = &io;
    save.features = features;
    state = OMX_ABI_CALL(ag, "state.save", state_save, &save);
    if (!state)
        return NULL;
    // lilv writes a state with a subject, and the state of this plugin is the plugin's own
    text = L.lilv_state_to_string(g.world, map, unmap, state, p->uri, NULL);
    L.lilv_state_free(state);
    if (!text)
        return NULL;
    out = strdup(text);
    OMXC_POST(!out || strcmp(out, text) == 0);
    L.lilv_free(text);
    return out;
}

int lv2_plugin_preset_save(struct omx_abi_guard *ag, const struct lv2_plugin *p, LV2_Handle handle,
                           const float *controls, float *bypass, const LV2_Feature *const *features, LV2_URID_Map *map,
                           LV2_URID_Unmap *unmap, const char *dir, const char *file, const char *label)
{
    struct state_save_args save;
    struct state_io io;
    LilvInstance instance;
    LilvState *state;
    int rc;

    if (!p || !p->lilv_plugin || !g.world || !handle || !map || !unmap || !dir || dir[0] != '/' || !file || !file[0]
        || strchr(file, '/') || !label || !label[0])
        return -1;
    instance.lv2_descriptor = p->desc;
    instance.lv2_handle = handle;
    instance.pimpl = NULL;
    io.p = p;
    io.controls = (float *)controls;
    state_io_types(&io, map);
    io.bypass = bypass;
    save.plugin = p->lilv_plugin;
    save.instance = &instance;
    save.map = map;
    save.scratch_dir = NULL;    // the features' state:mapPath keeps the files
    save.copy_dir = NULL;
    save.io = &io;
    save.features = features;
    state = OMX_ABI_CALL(ag, "state.save", state_save, &save);
    if (!state)
        return -1;
    L.lilv_state_set_label(state, label);
    // no URI: the preset is named by its file's, as every LV2 host names a preset a person saved
    rc = L.lilv_state_save(g.world, map, unmap, state, NULL, dir, file) == 0 ? 0 : -1;
    L.lilv_state_free(state);
    OMXC_POST(rc == 0 || rc == -1);
    return rc;
}

/** The preset made whose state text is `text`, its state already parsed.
 * PRE: `text` and `map` are given.
 * POST: NULL when none is, as for every text that is no kept preset's; nothing is read or parsed. */
static const struct preset_made *preset_made_of_text(const char *text, const LV2_URID_Map *map)
{
    const struct preset_made *m = g.made;
    size_t bytes;

    OMXC_PRE(text && map);
    bytes = m ? strlen(text) : 0;
    while (m && (m->bytes != bytes || m->map != map->map || memcmp(m->text, text, bytes) != 0))
        m = m->next;
    OMXC_POST(!m || m->parsed);
    return m;
}

int lv2_plugin_state_restore(struct omx_abi_guard *ag, const struct lv2_plugin *p, LV2_Handle handle, float *controls,
                             float *bypass, const char *text, const LV2_Feature *const *features, LV2_URID_Map *map)
{
    struct state_io io;
    LilvInstance instance;
    const struct preset_made *made;
    LilvState *parsed = NULL;
    const float *told;

    if (!p || !g.world || !text || !map)
        return -1;
    made = preset_made_of_text(text, map);
    if (!made && !(parsed = L.lilv_state_new_from_string(g.world, map, text)))
        return -1;
    instance.lv2_descriptor = p->desc;
    instance.lv2_handle = handle;
    instance.pimpl = NULL;
    io.p = p;
    io.controls = controls;
    state_io_types(&io, map);
    io.bypass = bypass;
    OMX_ABI_VCALL(ag, "state.restore", L.lilv_state_restore, made ? made->parsed : parsed, &instance, state_set, &io, 0, features);
    if (parsed)
        L.lilv_state_free(parsed);
    told = io.bypass;
    OMXC_POST(told == bypass);
    return 0;
}

/** A list of files freed, its names with it.
 * PRE: none (NULL is no list); the list is out of g.kept.
 * POST: none. */
static void preset_files_free(struct preset_file *f)
{
    while (f)
    {
        struct preset_file *next = f->next;

        free(f->path);
        free(f->preset);
        free(f);
        f = next;
    }
}

/** What tells the file `f->path` from another, or from itself once written, as it stands now, into `f`.
 * PRE: `f` has a path.
 * POST: 1; or 0 for a file that cannot be asked, `f` untouched. */
static int preset_file_stat(struct preset_file *f)
{
    struct stat st;
    int ok;

    OMXC_PRE(f && f->path);
    ok = stat(f->path, &st) == 0;
    if (ok)
    {
        f->dev = st.st_dev;
        f->ino = st.st_ino;
        f->size = st.st_size;
        f->mtime = st.st_mtim;
        f->ctime = st.st_ctim;
    }
    OMXC_POST(!ok || f->ino == st.st_ino);
    return ok;
}

/** The files of this disk the preset `node` names, each as it stands now. `*all` is 0 when one of them cannot be told by
 * its stat: it is missing, is no file of this disk, or memory ran out.
 * PRE: the world is loaded, `node` is a URI.
 * POST: a list for preset_files_free, each with its path and preset; NULL when there is none. */
static struct preset_file *preset_files(const LilvNode *node, int *all)
{
    LilvNodes *names;
    LilvIter *it;
    struct preset_file *files = NULL;

    OMXC_PRE(g.world && node && L.lilv_node_is_uri(node));
    *all = 1;
    names = L.lilv_world_find_nodes(g.world, node, g.node[N_RDFS_SEE_ALSO], NULL);
    for (it = names ? L.lilv_nodes_begin(names) : NULL; it && !L.lilv_nodes_is_end(names, it); it = L.lilv_nodes_next(names, it))
    {
        const LilvNode *name = L.lilv_nodes_get(names, it);
        char *path = L.lilv_node_is_uri(name) ? L.lilv_file_uri_parse(L.lilv_node_as_uri(name), NULL) : NULL;
        struct preset_file *f = path ? calloc(1, sizeof(*f)) : NULL;

        if (f && (f->path = strdup(path)) && preset_file_stat(f) && (f->preset = strdup(L.lilv_node_as_uri(node))))
        {
            f->next = files;
            files = f;
        }
        else
        {
            preset_files_free(f);
            *all = 0;
        }
        if (path)
            L.lilv_free(path);
    }
    if (names)
        L.lilv_nodes_free(names);
    OMXC_POST(!files || (files->path && files->preset));
    return files;
}

/** The sizes of the files of a list, together.
 * PRE: none (NULL is no list).
 * POST: 0 or more. */
static off_t preset_files_bytes(const struct preset_file *f)
{
    off_t sum = 0;

    for (; f; f = f->next)
        sum += f->size;
    OMXC_POST(sum >= 0);
    return sum;
}

/** 1 when two times of a file are one, to the nanosecond.
 * PRE: both are given.
 * POST: 0 or 1. */
static int same_time(const struct timespec *a, const struct timespec *b)
{
    int same;

    OMXC_PRE(a && b);
    same = a->tv_sec == b->tv_sec && a->tv_nsec == b->tv_nsec;
    OMXC_POST(same == 0 || same == 1);
    return same;
}

/** Where the kept file `path` hangs in g.kept.
 * PRE: `path` is given.
 * POST: the link that holds it, the list's last (NULL) link when it is not kept. */
static struct preset_file **kept_find(const char *path)
{
    struct preset_file **at;

    OMXC_PRE(path);
    for (at = &g.kept; *at && strcmp((*at)->path, path) != 0; at = &(*at)->next)
        ;
    OMXC_POST(!*at || strcmp((*at)->path, path) == 0);
    return at;
}

/** 1 when two readings of a file's stat are of one file, not written or changed between them.
 * PRE: both are given.
 * POST: 0 or 1; the names are not compared. */
static int same_file(const struct preset_file *a, const struct preset_file *b)
{
    int same;

    OMXC_PRE(a && b);
    same = a->dev == b->dev && a->ino == b->ino && a->size == b->size && same_time(&a->mtime, &b->mtime) &&
           same_time(&a->ctime, &b->ctime);
    OMXC_POST(same == 0 || same == 1);
    return same;
}

/** 1 when every file of `files` is kept and has not changed since it was parsed.
 * PRE: none.
 * POST: 1 for no file at all; nothing is read. */
static int preset_files_kept(const struct preset_file *files)
{
    int kept = 1;

    for (; files && kept; files = files->next)
    {
        const struct preset_file *k = *kept_find(files->path);

        if (!k || !same_file(k, files))
            kept = 0;
    }
    OMXC_POST(kept == 0 || kept == 1);
    return kept;
}

/** The files of the preset `node` taken out of the world, and out of the kept ones.
 * PRE: the world is loaded, `node` is a URI.
 * POST: the next load of a preset that names one of them reads it from the disk. */
static void preset_files_unload(const LilvNode *node)
{
    const char *uri;
    LilvNodes *names;
    LilvIter *it;
    struct preset_file **at, *gone;

    OMXC_PRE(g.world && node && L.lilv_node_is_uri(node));
    uri = L.lilv_node_as_uri(node);
    names = L.lilv_world_find_nodes(g.world, node, g.node[N_RDFS_SEE_ALSO], NULL);
    L.lilv_world_unload_resource(g.world, node);
    for (it = names ? L.lilv_nodes_begin(names) : NULL; it && !L.lilv_nodes_is_end(names, it); it = L.lilv_nodes_next(names, it))
    {
        const LilvNode *name = L.lilv_nodes_get(names, it);
        char *path = L.lilv_node_is_uri(name) ? L.lilv_file_uri_parse(L.lilv_node_as_uri(name), NULL) : NULL;

        if (path && *(at = kept_find(path)))
        {
            gone = *at;
            *at = gone->next;
            gone->next = NULL;
            preset_files_free(gone);
        }
        if (path)
            L.lilv_free(path);
    }
    if (names)
        L.lilv_nodes_free(names);
    // and what was kept by this preset's name alone
    for (at = &g.kept; *at;)
        if (!strcmp((*at)->preset, uri))
        {
            gone = *at;
            *at = gone->next;
            gone->next = NULL;
            preset_files_free(gone);
        }
        else
            at = &(*at)->next;
    OMXC_POST(!*at);
}

/** The kept files let go, the one used longest ago first, until they and `more` bytes are within `most`.
 * PRE: the world is loaded, 0 <= `more` <= `most`.
 * POST: they are within it, unless memory ran out. */
static void preset_files_trim(off_t more, off_t most)
{
    off_t bytes = preset_files_bytes(g.kept);
    int named = 1;

    OMXC_PRE(g.world && more >= 0 && more <= most);
    while (named && g.kept && bytes + more > most)
    {
        struct preset_file *last = g.kept;
        LilvNode *node;

        while (last->next)
            last = last->next;
        node = L.lilv_new_uri(g.world, last->preset);
        named = node != NULL;       // no memory for a name: they stay until the next load
        if (named)
        {
            preset_files_unload(node);
            L.lilv_node_free(node);
            bytes = preset_files_bytes(g.kept);
        }
    }
    OMXC_POST(!named || bytes + more <= most);
}

/** The statements of the preset `node` in the world, its files parsed only when they are not kept from an earlier load or
 * have changed since (struct preset_file). They stay parsed for the next load while they fit
 * PRESET_FILES_KEPT_MAX_BYTES. On the main thread, as every call of this unit.
 * PRE: the world is loaded, `node` is a URI, `whole` is given.
 * POST: 1 when its files stay in the world, 0 when the caller has to unload them once it has read the state; `*whole` is 1
 * when every file it names was read to its end, and only then does one stay. */
static int preset_files_load(const LilvNode *node, int *whole)
{
    struct preset_file *files, *f, *next, **at;
    off_t bytes;
    int all, keep, held, named = 0, parsed;

    OMXC_PRE(g.world && node && L.lilv_node_is_uri(node) && whole);
    files = preset_files(node, &all);       // before the parse: a file written during it differs at the next load
    bytes = preset_files_bytes(files);
    keep = all && bytes <= PRESET_FILES_KEPT_MAX_BYTES;
    held = all && preset_files_kept(files);
    for (f = files; f; f = f->next)
        named++;
    if (!held)
    {
        preset_files_unload(node);
        if (keep)
            preset_files_trim(bytes, PRESET_FILES_KEPT_MAX_BYTES);
    }
    // lilv parses what the world does not hold, and counts the files it read to their end: one it cannot open or parse is
    // none of them, and is not kept
    parsed = L.lilv_world_load_resource(g.world, node);
    *whole = held || (all && parsed >= named);
    keep = keep && *whole;
    for (f = keep ? files : NULL; f; f = next)
    {
        struct preset_file *old = *(at = kept_find(f->path));

        next = f->next;
        if (old)
        {
            *at = old->next;
            old->next = NULL;
            preset_files_free(old);
        }
        f->next = g.kept;
        g.kept = f;
    }
    if (!keep)
        preset_files_free(files);
    OMXC_POST((keep == 0 || keep == 1) && (!keep || *whole));
    return keep;
}

/** lilv_state_emit_port_values' receiver: each port value counted.
 * PRE: `user` is a uint32_t.
 * POST: it is one more. */
static void port_value_count(const char *symbol, void *user, const void *value, uint32_t size, uint32_t type)
{
    uint32_t *n = user;

    (void)symbol;
    (void)value;
    (void)size;
    (void)type;
    OMXC_PRE(n);
    ++*n;
    OMXC_POST(*n > 0);
}

/** 1 when a state holds something to apply: a port's value or a property.
 * PRE: `state` is given.
 * POST: 0 or 1; 0 is what lilv makes of a preset only the manifest speaks of. */
static int state_holds(const LilvState *state)
{
    uint32_t n = 0;

    OMXC_PRE(state);
    L.lilv_state_emit_port_values(state, port_value_count, &n);
    n += L.lilv_state_get_num_properties(state);
    OMXC_POST(n < UINT32_MAX);
    return n > 0;
}

/** 1 when the plugin has a control a preset can set.
 * PRE: `p` is given.
 * POST: 0 or 1; a preset saved from a plugin with none may rightly hold nothing. */
static int plugin_has_input_control(const struct lv2_plugin *p)
{
    uint32_t k;

    OMXC_PRE(p);
    for (k = 0; k < p->n_controls && p->controls[k].kind != LV2_CONTROL_INPUT; k++)
        ;
    OMXC_POST(k <= p->n_controls);
    return k < p->n_controls;
}

/** A preset made freed, whole or in part.
 * PRE: `m` is given and out of g.made.
 * POST: none. */
static void preset_made_free(struct preset_made *m)
{
    OMXC_PRE(m && m != g.made);
    preset_files_free(m->files);
    if (m->parsed)
        L.lilv_state_free(m->parsed);
    free(m->plugin);
    free(m->preset);
    free(m->text);
    free(m);
}

/** The presets made let go, the one used longest ago first, until they are within `most` bytes of text.
 * PRE: none.
 * POST: they are within it. */
static void presets_made_trim(size_t most)
{
    struct preset_made **at = &g.made, *gone;
    size_t bytes = 0;

    while (*at && bytes + (*at)->bytes <= most)
    {
        bytes += (*at)->bytes;
        at = &(*at)->next;
    }
    while ((gone = *at))
    {
        *at = gone->next;
        preset_made_free(gone);
    }
    OMXC_POST(!*at && bytes <= most);
}

/** Where the preset made of `uri` for `plugin` with `map` hangs in g.made.
 * PRE: all are given.
 * POST: the link that holds it, or the last one, which holds NULL. */
static struct preset_made **preset_made_find(const char *plugin, const char *uri, const LV2_URID_Map *map)
{
    struct preset_made **at = &g.made;

    OMXC_PRE(plugin && uri && map);
    while (*at && (strcmp((*at)->preset, uri) != 0 || strcmp((*at)->plugin, plugin) != 0 || (*at)->map != map->map))
        at = &(*at)->next;
    OMXC_POST(!*at || (*at)->map == map->map);
    return at;
}

/** The preset made at `at` used once more, for a world of g.loads bundles.
 * PRE: `at` is a link of g.made that holds one, good still.
 * POST: its text; it is the first of g.made. */
static const char *preset_made_use(struct preset_made **at)
{
    struct preset_made *m;

    OMXC_PRE(at && *at);
    m = *at;
    *at = m->next;
    m->next = g.made;
    g.made = m;
    m->loads = g.loads;
    OMXC_POST(m == g.made && m->parsed);
    return m->text;
}

/** The text of the preset made of `uri` for `plugin`, without asking the world: no bundle was loaded since it told the
 * preset's plugin and files, and each file stands as it did.
 * PRE: `plugin`, `uri` and `map` are given.
 * POST: NULL when the world has to be asked, g.made as it was; else the preset is the one used last. */
static const char *preset_made_known(const char *plugin, const char *uri, const LV2_URID_Map *map)
{
    struct preset_made **at = preset_made_find(plugin, uri, map);
    const struct preset_file *was = *at && (*at)->loads == g.loads ? (*at)->files : NULL;
    const char *text = NULL;
    int same = was != NULL;

    OMXC_PRE(plugin && uri && map);
    for (; same && was; was = was->next)
    {
        struct preset_file now = { .path = was->path };

        same = preset_file_stat(&now) && same_file(was, &now);
    }
    if (same)
        text = preset_made_use(at);
    OMXC_POST(!text || (g.made && text == g.made->text));
    return text;
}

/** The text of the preset made of `uri` for `plugin`, when `files`, its files as they stand now, are those it was made
 * from. One made from other files is let go.
 * PRE: `plugin`, `uri` and `map` are given.
 * POST: NULL when it has to be made; else the preset is the one used last, and nothing was read or parsed. */
static const char *preset_made_text(const char *plugin, const char *uri, const LV2_URID_Map *map,
                                    const struct preset_file *files)
{
    struct preset_made **at = preset_made_find(plugin, uri, map), *m = *at;
    const struct preset_file *was;
    const char *text = NULL;

    OMXC_PRE(plugin && uri && map);
    if (!m)
        return NULL;
    for (was = m->files; was && files && strcmp(was->path, files->path) == 0 && same_file(was, files); was = was->next)
        files = files->next;
    if (was || files)
    {
        *at = m->next;
        preset_made_free(m);
    }
    else
        text = preset_made_use(at);
    OMXC_POST(!text || (text == g.made->text && g.made->parsed));
    return text;
}

/** The text just made of the preset `uri` for `plugin` kept for the next load, its state parsed, within
 * PRESETS_MADE_MAX_BYTES: a larger one, or one memory ran out for, is made again at the next load.
 * PRE: `text` was made after `files`, one or more, were read as they stood; no preset of these names is kept.
 * POST: `files` is taken, kept or freed. */
static void preset_made_keep(const char *plugin, const char *uri, LV2_URID_Map *map, struct preset_file *files,
                             const char *text)
{
    const size_t bytes = strlen(text);
    struct preset_made *m;

    OMXC_PRE(plugin && uri && map && files && text[0]);
    m = bytes <= PRESETS_MADE_MAX_BYTES ? calloc(1, sizeof(*m)) : NULL;
    if (!m)
    {
        preset_files_free(files);
        return;
    }
    m->files = files;
    m->map = map->map;
    m->loads = g.loads;
    m->bytes = bytes;
    m->plugin = strdup(plugin);
    m->preset = strdup(uri);
    m->text = strdup(text);
    m->parsed = m->plugin && m->preset && m->text ? L.lilv_state_new_from_string(g.world, map, text) : NULL;
    if (m->parsed)
    {
        presets_made_trim(PRESETS_MADE_MAX_BYTES - bytes);
        m->next = g.made;
        g.made = m;
    }
    else
        preset_made_free(m);
    OMXC_POST(!g.made || g.made->parsed);
}

char *lv2_plugin_preset_text(const struct lv2_plugin *p, const char *uri, LV2_URID_Map *map, LV2_URID_Unmap *unmap)
{
    static const char APPLIES_TO[] = "http://lv2plug.in/ns/lv2core#appliesTo";
    LilvNode *node, *applies;
    LilvNodes *nodes;
    LilvState *state;
    struct preset_file *files;
    const char *made;
    char *text, *out;
    int all, ours, kept, whole, holds;

    if (!p || !p->uri_node || !g.world || !uri || !map || !unmap)
        return NULL;
    if ((made = preset_made_known(p->uri, uri, map)))
        return strdup(made);
    node = L.lilv_new_uri(g.world, uri);
    applies = L.lilv_new_uri(g.world, APPLIES_TO);
    if (!node || !applies)
    {
        if (node)
            L.lilv_node_free(node);
        if (applies)
            L.lilv_node_free(applies);
        return NULL;
    }
    // the preset must apply to THIS plugin: a preset of the bundle for another plugin is not this plugin's to load
    nodes = L.lilv_world_find_nodes(g.world, node, applies, NULL);
    ours = nodes && L.lilv_nodes_contains(nodes, p->uri_node);
    if (nodes)
        L.lilv_nodes_free(nodes);
    L.lilv_node_free(applies);
    if (!ours)
    {
        L.lilv_node_free(node);
        return NULL;
    }
    // the state made of these files before, when none of them changed: no file is read, nothing parsed or written
    files = preset_files(node, &all);
    made = all && files ? preset_made_text(p->uri, uri, map, files) : NULL;
    if (made)
    {
        preset_files_free(files);
        L.lilv_node_free(node);
        return strdup(made);
    }
    // lilv reads a preset's statements on demand: its files are loaded for the state, and kept for the next load
    kept = preset_files_load(node, &whole);
    state = L.lilv_state_new_from_world(g.world, map, node);
    if (!kept)
        preset_files_unload(node);
    L.lilv_node_free(node);
    if (!state)
    {
        preset_files_free(files);
        return NULL;
    }
    // lilv makes an empty state of the manifest's statements alone, whatever became of the file
    holds = state_holds(state);
    if (!holds && (!whole || plugin_has_input_control(p)))
    {
        L.lilv_state_free(state);
        preset_files_free(files);
        return NULL;
    }
    text = L.lilv_state_to_string(g.world, map, unmap, state, uri, NULL);
    L.lilv_state_free(state);
    out = text ? strdup(text) : NULL;
    if (text)
        L.lilv_free(text);
    if (out && all && whole && files)
        preset_made_keep(p->uri, uri, map, files, out);
    else
        preset_files_free(files);
    OMXC_POST(!out || (out[0] && (holds || (whole && !plugin_has_input_control(p)))));
    return out;
}

int lv2_plugin_state_check(const char *text, LV2_URID_Map *map)
{
    LilvState *state;
    int rc = -1;

    if (!g.world || !text || !map)
        return -1;
    if (preset_made_of_text(text, map))
        rc = 0;
    else if ((state = L.lilv_state_new_from_string(g.world, map, text)))
    {
        L.lilv_state_free(state);
        rc = 0;
    }
    OMXC_POST(rc == 0 || rc == -1);
    return rc;
}

/* a preset node the listing reads: a pset:Preset, by the manifest's statements alone */
static int is_preset(const LilvNode *node)
{
    return L.lilv_world_ask(g.world, node, g.node[N_RDF_TYPE], g.node[N_PSET_PRESET]);
}

/** The bytes of text the presets made hold together.
 * PRE: none.
 * POST: within PRESETS_MADE_MAX_BYTES. */
static size_t presets_made_bytes(void)
{
    const struct preset_made *m;
    size_t bytes = 0;

    for (m = g.made; m; m = m->next)
        bytes += m->bytes;
    OMXC_POST(bytes <= PRESETS_MADE_MAX_BYTES);
    return bytes;
}

char *lv2_plugin_preset_ready(const struct lv2_plugin *p, const char *after, LV2_URID_Map *map, LV2_URID_Unmap *unmap)
{
    const LilvNode *next = NULL;
    LilvNodes *presets;
    LilvIter *it;
    char *uri = NULL;
    int all;

    if (!p || !p->uri_node || !g.world || !map || !unmap || presets_made_bytes() >= PRESETS_READY_MAX_BYTES)
        return NULL;
    // the order of their URIs, as the world gives them in another order each time
    presets = L.lilv_world_find_nodes(g.world, NULL, g.node[N_APPLIES_TO], p->uri_node);
    for (it = presets ? L.lilv_nodes_begin(presets) : NULL; it && !L.lilv_nodes_is_end(presets, it); it = L.lilv_nodes_next(presets, it))
    {
        const LilvNode *preset = L.lilv_nodes_get(presets, it);
        const char *name = L.lilv_node_as_uri(preset);

        if (name && (!after || strcmp(name, after) > 0) && (!next || strcmp(name, L.lilv_node_as_uri(next)) < 0) && is_preset(preset))
            next = preset;
    }
    if (next && (uri = strdup(L.lilv_node_as_uri(next))))
    {
        struct preset_file *files = preset_files(next, &all);

        // one that cannot be kept would be read here for nothing
        if (files && all && preset_files_bytes(files) <= PRESET_READY_FILES_MAX_BYTES)
            free(lv2_plugin_preset_text(p, uri, map, unmap));
        preset_files_free(files);
    }
    if (presets)
        L.lilv_nodes_free(presets);
    OMXC_POST(!uri || !after || strcmp(uri, after) > 0);
    return uri;
}

/* the presets of one plugin of the bundle: every pset:Preset that lv2:appliesTo it, in the world's order, with its
 * rdfs:label (a preset with no label is named by its URI). Each preset's resource is loaded for its label and left
 * loaded: lilv parses a file once while it stays loaded, and a bundle's presets often share one (jpcima miniopl3: 695
 * in one 2.3 MB presets.ttl, parsed again for each when each was unloaded at once, past plugin-hostd's 5 s rpc
 * timeout). `*held` takes the plugin's preset nodes, for lv2_bundle_presets to unload when the whole listing is done. */
static int plugin_presets(const struct lv2_bundle *b, uint32_t index, lv2_preset_fn fn, void *ctx, int *stopped,
                          LilvNodes **held)
{
    LilvNode *plugin = L.lilv_new_uri(g.world, b->uris[index]);
    LilvNodes *presets;
    LilvIter *it;
    int listed = 0;

    *held = NULL;
    if (!plugin)
        return 0;
    presets = L.lilv_world_find_nodes(g.world, NULL, g.node[N_APPLIES_TO], plugin);
    for (it = presets ? L.lilv_nodes_begin(presets) : NULL; it && !L.lilv_nodes_is_end(presets, it) && !*stopped;
         it = L.lilv_nodes_next(presets, it))
    {
        const LilvNode *preset = L.lilv_nodes_get(presets, it);
        LilvNodes *labels;
        char *label;

        if (!is_preset(preset))
            continue;
        L.lilv_world_load_resource(g.world, preset);
        labels = L.lilv_world_find_nodes(g.world, preset, g.node[N_RDFS_LABEL], NULL);
        label = first_string(labels);
        if (labels)
            L.lilv_nodes_free(labels);
        listed++;
        if (fn && fn(ctx, b->uris[index], L.lilv_node_as_uri(preset), label ? label : L.lilv_node_as_uri(preset)) != 0)
            *stopped = 1;
        free(label);
    }
    *held = presets;
    L.lilv_node_free(plugin);
    return listed;
}

int lv2_bundle_presets(const struct lv2_bundle *b, lv2_preset_fn fn, void *ctx)
{
    LilvNodes **held;
    LilvIter *it;
    uint32_t i;
    int listed = 0, stopped = 0;

    if (!b || !g.world)
        return -1;
    held = calloc(b->count ? b->count : 1u, sizeof(*held));
    if (!held)
        return -1;
    // the files kept for preset loads go first: a listing reads every file as it is on the disk now
    preset_files_trim(0, 0);
    presets_made_trim(0);
    for (i = 0; i < b->count && !stopped; i++)
        listed += plugin_presets(b, i, fn, ctx, &stopped, &held[i]);
    // the listing done, every preset it loaded is unloaded: the world holds no preset's statements after it
    for (i = 0; i < b->count; i++)
    {
        for (it = held[i] ? L.lilv_nodes_begin(held[i]) : NULL; it && !L.lilv_nodes_is_end(held[i], it);
             it = L.lilv_nodes_next(held[i], it))
            if (is_preset(L.lilv_nodes_get(held[i], it)))
                L.lilv_world_unload_resource(g.world, L.lilv_nodes_get(held[i], it));
        if (held[i])
            L.lilv_nodes_free(held[i]);
    }
    free(held);
    OMXC_POST(listed >= 0);
    return listed;
}

int lv2_bundle_preset_uris(const struct lv2_bundle *b, lv2_preset_uri_fn fn, void *ctx)
{
    int walked = 0, stopped = 0;
    uint32_t i;

    if (!b || !g.world || !fn)
        return -1;
    for (i = 0; i < b->count && !stopped; i++)
    {
        LilvNode *plugin = L.lilv_new_uri(g.world, b->uris[i]);
        LilvNodes *presets = plugin ? L.lilv_world_find_nodes(g.world, NULL, g.node[N_APPLIES_TO], plugin) : NULL;
        LilvIter *it;

        for (it = presets ? L.lilv_nodes_begin(presets) : NULL; it && !stopped && !L.lilv_nodes_is_end(presets, it);
             it = L.lilv_nodes_next(presets, it))
        {
            const LilvNode *preset = L.lilv_nodes_get(presets, it);

            if (!is_preset(preset))
                continue;
            walked++;
            stopped = fn(ctx, b->uris[i], L.lilv_node_as_uri(preset)) != 0;
        }
        if (presets)
            L.lilv_nodes_free(presets);
        if (plugin)
            L.lilv_node_free(plugin);
    }
    OMXC_POST(walked >= stopped);
    return walked;
}


/*
************************************************************************************************************************
*           GLOBAL FUNCTIONS: THE FIELD DUMP, FROM THE WORLD ALONE
************************************************************************************************************************
*/

/* a resource's label: its lv2:name, rdfs:label or foaf:name, the first it states; NULL when it states none */
static char *resource_label(const LilvNode *node)
{
    static const char *const by[] = { LV2_CORE__name, LV2_RDFS_LABEL, "http://xmlns.com/foaf/0.1/name" };
    char *label = NULL;
    uint32_t i;

    for (i = 0; i < sizeof(by) / sizeof(by[0]) && !label; i++)
    {
        LilvNode *predicate = L.lilv_new_uri(g.world, by[i]);
        LilvNodes *values = predicate ? L.lilv_world_find_nodes(g.world, node, predicate, NULL) : NULL;

        if (values && L.lilv_nodes_size(values) > 0)
            label = strdup(L.lilv_node_as_string(L.lilv_nodes_get(values, L.lilv_nodes_begin(values))));
        L.lilv_nodes_free(values);
        if (predicate)
            L.lilv_node_free(predicate);
    }
    return label;
}

/** A number literal as the dump writes it, %.17g.
 * PRE: node is a literal, and buf holds size bytes, at least one.
 * POST: buf is a text of fewer than size bytes. */
static void number_text(const LilvNode *node, char *buf, size_t size)
{
    OMXC_PRE(node != NULL && buf != NULL && size > 0);
    (void)phd_number_print(buf, size, "%.17g", phd_number_read(L.lilv_node_as_string(node), NULL));
    OMXC_POST(memchr(buf, '\0', size) != NULL);
}

/* one value of a field, by its kind; a resource that is no URI is passed by its label, and left out when it has none */
static void field_value(const struct lv2_field_ask *ask, int32_t port, uint32_t k, const LilvNode *v, lv2_field_fn fn, void *ctx)
{
    char number[64];

    if (L.lilv_node_is_uri(v) && !ask->by_label)
        fn(ctx, port, k, LV2_FIELD_URI, L.lilv_node_as_uri(v));
    else if (L.lilv_node_is_uri(v) || L.lilv_node_is_blank(v))
    {
        char *label = resource_label(v);

        if (label)
            fn(ctx, port, k, LV2_FIELD_TEXT, label);
        free(label);
    }
    else if (L.lilv_node_is_float(v) || L.lilv_node_is_int(v))
    {
        number_text(v, number, sizeof(number));
        fn(ctx, port, k, LV2_FIELD_NUMBER, number);
    }
    else
        fn(ctx, port, k, LV2_FIELD_TEXT, L.lilv_node_as_string(v));
}

/* a port's scale points, each "<value> <label>" */
static void scale_points(const LilvPlugin *pl, const LilvPort *port, int32_t index, uint32_t k, lv2_field_fn fn, void *ctx)
{
    LilvScalePoints *points = L.lilv_port_get_scale_points(pl, port);
    LilvIter *it;

    for (it = L.lilv_scale_points_begin(points); points && !L.lilv_scale_points_is_end(points, it);
         it = L.lilv_scale_points_next(points, it))
    {
        const LilvScalePoint *sp = L.lilv_scale_points_get(points, it);
        char number[64], *text;

        number_text(L.lilv_scale_point_get_value(sp), number, sizeof(number));
        if (asprintf(&text, "%s %s", number, L.lilv_node_as_string(L.lilv_scale_point_get_label(sp))) < 0)
            continue;
        fn(ctx, index, k, LV2_FIELD_TEXT, text);
        free(text);
    }
    L.lilv_scale_points_free(points);
}

/** [main] The ranges of the parameters plugin `pl` names, each "<parameter> <range>" as ask `k`: the writable ones,
 * then the readable ones that are not also writable, each range a URI; a parameter that is a blank node, or a range
 * that is not a URI, is left out.
 * PRE: `pl` is a plugin of the loaded world and `fn` is set.
 * POST: the number of pairs handed to `fn`, none for a plugin that names no parameter. */
static uint32_t parameter_ranges(const LilvPlugin *pl, uint32_t k, lv2_field_fn fn, void *ctx)
{
    LilvNodes *writable = L.lilv_plugin_get_value(pl, g.node[N_PATCH_WRITABLE]);
    LilvNodes *readable = L.lilv_plugin_get_value(pl, g.node[N_PATCH_READABLE]);
    LilvNodes *named[2] = { writable, readable };
    uint32_t pairs = 0;
    int i;

    assert(pl && fn && g.world);

    for (i = 0; i < 2; i++)
    {
        LilvIter *it;

        for (it = L.lilv_nodes_begin(named[i]); named[i] && !L.lilv_nodes_is_end(named[i], it);
             it = L.lilv_nodes_next(named[i], it))
        {
            const LilvNode *param = L.lilv_nodes_get(named[i], it);
            LilvNodes *ranges;
            LilvIter *r;

            if (!L.lilv_node_is_uri(param) || (i == 1 && writable && L.lilv_nodes_contains(writable, param)))
                continue;
            ranges = L.lilv_world_find_nodes(g.world, param, g.node[N_RDFS_RANGE], NULL);
            for (r = L.lilv_nodes_begin(ranges); ranges && !L.lilv_nodes_is_end(ranges, r); r = L.lilv_nodes_next(ranges, r))
            {
                const LilvNode *range = L.lilv_nodes_get(ranges, r);
                char *text;

                if (!L.lilv_node_is_uri(range) ||
                    asprintf(&text, "%s %s", L.lilv_node_as_uri(param), L.lilv_node_as_uri(range)) < 0)
                    continue;
                fn(ctx, -1, k, LV2_FIELD_URI_PAIR, text);
                free(text);
                pairs++;
            }
            L.lilv_nodes_free(ranges);
        }
    }
    assert(pairs == 0 || writable || readable);
    L.lilv_nodes_free(writable);
    L.lilv_nodes_free(readable);
    return pairs;
}

/** The index of the ask whose predicate is `uri`.
 * PRE: `asks` holds `count` asks (NULL only when `count` is 0), `uri` not NULL.
 * POST: the first such index, below `count`, or `count` when none asks it. */
static uint32_t ask_index(const struct lv2_field_ask *asks, uint32_t count, const char *uri)
{
    uint32_t k;

    assert(uri && (asks || count == 0));
    for (k = 0; k < count; k++)
        if (asks[k].uri && strcmp(asks[k].uri, uri) == 0)
            break;
    assert(k <= count);
    return k;
}

/** One synthesised record of a patch parameter's scope.
 * PRE: `asks` holds `count` asks, `predicate` and `fn` not NULL.
 * POST: `value` passed to `fn` once, under the ask of `predicate`, when that predicate is asked and `value` is not
 * NULL; nothing passed otherwise. */
static void patch_record(const struct lv2_field_ask *asks, uint32_t count, int32_t id, const char *predicate,
                         enum lv2_field_kind kind, const char *value, lv2_field_fn fn, void *ctx)
{
    uint32_t k;

    assert(predicate && fn);
    k = ask_index(asks, count, predicate);
    assert(k <= count);
    if (k < count && value)
        fn(ctx, id, k, kind, value);
}

/** A property's scale points, each "<value> <label>" as a port's (scale_points): its lv2:scalePoint nodes' rdf:value and
 * rdfs:label; a point missing either is left out.
 * PRE: the world open, `prop`, `predicate` and `fn` not NULL.
 * POST: one text record passed to `fn` under ask `k` per point that states both, so never more than the points it
 * has; nothing held. */
static void patch_scale_points(const LilvNode *prop, int32_t id, uint32_t k, const LilvNode *predicate, lv2_field_fn fn, void *ctx)
{
    LilvNodes *points;
    LilvNode *rdf_value;
    LilvIter *it;
    uint32_t seen = 0, passed = 0;

    assert(g.world && prop && predicate && fn);
    points = L.lilv_world_find_nodes(g.world, prop, predicate, NULL);
    rdf_value = L.lilv_new_uri(g.world, "http://www.w3.org/1999/02/22-rdf-syntax-ns#value");

    for (it = points && rdf_value ? L.lilv_nodes_begin(points) : NULL; points && rdf_value && !L.lilv_nodes_is_end(points, it);
         it = L.lilv_nodes_next(points, it))
    {
        const LilvNode *point = L.lilv_nodes_get(points, it);
        LilvNodes *values = L.lilv_world_find_nodes(g.world, point, rdf_value, NULL);
        char *label = world_string(point, N_RDFS_LABEL), number[64], *text;
        LilvIter *vt = values ? L.lilv_nodes_begin(values) : NULL;

        seen++;
        if (values && !L.lilv_nodes_is_end(values, vt) && label)
        {
            number_text(L.lilv_nodes_get(values, vt), number, sizeof(number));
            if (asprintf(&text, "%s %s", number, label) >= 0)
            {
                fn(ctx, id, k, LV2_FIELD_TEXT, text);
                passed++;
                free(text);
            }
        }
        free(label);
        L.lilv_nodes_free(values);
    }
    L.lilv_node_free(rdf_value);
    L.lilv_nodes_free(points);
    assert(passed <= seen);
}

/** The numeric patch:writable properties of `pl`, each as the control the adapter presents it as (lv2-as-clap-adapter
 * §6.4): under the port scope of its CLAP id, the port count plus its place among the properties in their URIs' order
 * (read_patches), every value the property itself states for each ask, then the records a control port carries, which a
 * property states in its own words: rdf:type lv2:InputPort and lv2:ControlPort, its lv2:symbol (lilv's when it states
 * none, property_symbol), its lv2:name (its rdfs:label, else the symbol) and lv2:integer or lv2:toggled by its range.
 * A path or a string property is no control and is left out (org.openmixer.properties/1 names those).
 * PRE: the world open, `pl` and `fn` not NULL, `asks` and `predicates` holding `count` entries each.
 * POST: every one of the plugin's writable properties judged once, in its URI's order, the numeric ones passed to
 * `fn` (none when memory runs out); nothing held. */
static void patch_fields(const LilvPlugin *pl, uint32_t ports, const struct lv2_field_ask *asks, uint32_t count,
                         LilvNode *const *predicates, lv2_field_fn fn, void *ctx)
{
    LilvNodes *writable;
    uint32_t n, i = 0, k;
    const LilvNode **order;
    LilvIter *it;

    assert(g.world && pl && fn && (count == 0 || (asks && predicates)));
    writable = L.lilv_plugin_get_value(pl, g.node[N_PATCH_WRITABLE]);
    n = nodes_count(writable);
    order = calloc(n ? n : 1u, sizeof(*order));
    if (!order)
    {
        L.lilv_nodes_free(writable);
        return;
    }
    for (it = writable ? L.lilv_nodes_begin(writable) : NULL; writable && !L.lilv_nodes_is_end(writable, it); it = L.lilv_nodes_next(writable, it))
        order[i++] = L.lilv_nodes_get(writable, it);
    qsort(order, i, sizeof(*order), node_text_cmp);
    for (i = 0; i < n; i++)
    {
        const LilvNode *prop = order[i];
        const int32_t id = (int32_t)(ports + i);
        enum lv2_patch_type type = LV2_PATCH_FLOAT;
        char *symbol, *name;
        int stated, is_path = 0;

        if (!prop || !L.lilv_node_is_uri(prop) || text_type_of(prop, &is_path) || !patch_type_of(prop, &type))
            continue;
        for (k = 0; k < count; k++)
        {
            LilvNodes *values;

            if (strcmp(asks[k].uri, NODE_URIS[N_RDFS_RANGE]) == 0)
                continue;  // asked of the plugin only (parameter_ranges)
            if (predicates[k] && strcmp(asks[k].uri, LV2_CORE__scalePoint) == 0)
            {
                patch_scale_points(prop, id, k, predicates[k], fn, ctx);
                continue;
            }
            values = predicates[k] ? L.lilv_world_find_nodes(g.world, prop, predicates[k], NULL) : NULL;

            for (it = values ? L.lilv_nodes_begin(values) : NULL; values && !L.lilv_nodes_is_end(values, it); it = L.lilv_nodes_next(values, it))
                field_value(&asks[k], id, k, L.lilv_nodes_get(values, it), fn, ctx);
            L.lilv_nodes_free(values);
        }
        patch_record(asks, count, id, NODE_URIS[N_RDF_TYPE], LV2_FIELD_URI, LV2_CORE__InputPort, fn, ctx);
        patch_record(asks, count, id, NODE_URIS[N_RDF_TYPE], LV2_FIELD_URI, LV2_CORE__ControlPort, fn, ctx);
        stated = L.lilv_world_ask(g.world, prop, g.node[N_SYMBOL], NULL);
        symbol = property_symbol(prop);
        if (!stated)
            patch_record(asks, count, id, LV2_CORE__symbol, LV2_FIELD_TEXT, symbol, fn, ctx);
        name = world_string(prop, N_RDFS_LABEL);
        if (!L.lilv_world_ask(g.world, prop, g.node[N_NAME], NULL))
            patch_record(asks, count, id, LV2_CORE__name, LV2_FIELD_TEXT, name ? name : symbol, fn, ctx);
        if (type == LV2_PATCH_INT || type == LV2_PATCH_LONG)
            patch_record(asks, count, id, LV2_CORE__portProperty, LV2_FIELD_URI, LV2_CORE__integer, fn, ctx);
        else if (type == LV2_PATCH_BOOL)
            patch_record(asks, count, id, LV2_CORE__portProperty, LV2_FIELD_URI, LV2_CORE__toggled, fn, ctx);
        free(symbol);
        free(name);
    }
    assert(i == n);
    free(order);
    L.lilv_nodes_free(writable);
}

/** Every field the plugin and its ports state (rdfs:range as its parameters' ranges, parameter_ranges), then each numeric patch parameter as the control the adapter presents
 * (lv2_core.h).
 * PRE: none (a NULL bundle, URI or fn, or no world loaded, is refused with LV2_CODE_NO_REALISATION).
 * POST: 0 with every value passed to fn, or -1 with `why` when the bundle holds no such plugin. */
int lv2_bundle_fields(struct lv2_bundle *bundle, const char *uri, const struct lv2_field_ask *asks, uint32_t count,
                      lv2_field_fn fn, void *ctx, char why[LV2_CORE_WHY_MAX])
{
    LilvNode *uri_node, **predicates;
    const LilvPlugin *pl;
    uint32_t k, i, ports;

    if (!bundle || !uri || !g.world || !fn)
    {
        lv2_why_set(why, LV2_CODE_NO_REALISATION);
        return -1;
    }
    uri_node = L.lilv_new_uri(g.world, uri);
    pl = uri_node ? L.lilv_plugins_get_by_uri(L.lilv_world_get_all_plugins(g.world), uri_node) : NULL;
    if (uri_node)
        L.lilv_node_free(uri_node);
    // the plugin must be THIS bundle's, as lv2_plugin_open has it
    if (!pl || !L.lilv_node_equals(L.lilv_plugin_get_bundle_uri(pl), bundle->node))
    {
        lv2_why_set(why, LV2_CODE_NO_REALISATION);
        return -1;
    }
    predicates = calloc(count ? count : 1, sizeof(*predicates));
    if (!predicates)
    {
        lv2_why_set(why, LV2_CODE_NO_REALISATION);
        return -1;
    }
    for (k = 0; k < count; k++)
        predicates[k] = L.lilv_new_uri(g.world, asks[k].uri);

    for (k = 0; k < count; k++)
    {
        LilvNodes *values;
        LilvIter *it;

        if (strcmp(asks[k].uri, NODE_URIS[N_RDFS_RANGE]) == 0)
        {
            (void)parameter_ranges(pl, k, fn, ctx);
            continue;
        }
        values = predicates[k] ? L.lilv_plugin_get_value(pl, predicates[k]) : NULL;

        for (it = L.lilv_nodes_begin(values); values && !L.lilv_nodes_is_end(values, it); it = L.lilv_nodes_next(values, it))
            field_value(&asks[k], -1, k, L.lilv_nodes_get(values, it), fn, ctx);
        L.lilv_nodes_free(values);
    }
    ports = L.lilv_plugin_get_num_ports(pl);
    for (i = 0; i < ports; i++)
    {
        const LilvPort *port = L.lilv_plugin_get_port_by_index(pl, i);

        for (k = 0; port && k < count; k++)
        {
            LilvNodes *values;
            LilvIter *it;

            if (strcmp(asks[k].uri, LV2_CORE__scalePoint) == 0)
            {
                scale_points(pl, port, (int32_t)i, k, fn, ctx);
                continue;
            }
            if (strcmp(asks[k].uri, NODE_URIS[N_RDFS_RANGE]) == 0)
                continue;
            values = predicates[k] ? L.lilv_port_get_value(pl, port, predicates[k]) : NULL;
            for (it = L.lilv_nodes_begin(values); values && !L.lilv_nodes_is_end(values, it); it = L.lilv_nodes_next(values, it))
                field_value(&asks[k], (int32_t)i, k, L.lilv_nodes_get(values, it), fn, ctx);
            L.lilv_nodes_free(values);
        }
    }
    patch_fields(pl, ports, asks, count, predicates, fn, ctx);
    for (k = 0; k < count; k++)
        if (predicates[k])
            L.lilv_node_free(predicates[k]);
    free(predicates);
    lv2_why_set(why, "");
    assert(!why || why[0] == '\0');
    return 0;
}
