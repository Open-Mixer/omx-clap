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
* The LV2 host of libomx-clap-lv2, with no CLAP in it: lilv loaded lazily, one bundle at a time, its ports read and
* refused with the verdict's codes before any binary is opened, the feature providers, one instance's lifecycle on the
* main thread, its worker thread, and the LV2 half of a block on the audio thread. lv2/clap is the shim that presents it
* as a CLAP plugin. Internal to the library: nothing here is installed.
*
* The guards that surround a run (the bounce, the crossfade, the clamp, the strikes, the warm-up) are not here: they are
* the CLAP body's, hosted_stage.h.
*
* Threads. Every function runs on the main thread unless its comment says otherwise. lv2_instance_run and the control
* and output accessors it names run on the audio thread, and touch no lilv, no lock, no allocation and no system call.
* The worker thread calls the plugin's work() and the URID map, nothing else.
*
************************************************************************************************************************
*/

#ifndef LV2_CORE_H
#define LV2_CORE_H


/*
************************************************************************************************************************
*           INCLUDE FILES
************************************************************************************************************************
*/

#include <stdatomic.h>
#include <stdint.h>

#include <lv2/buf-size/buf-size.h>
#include <lv2/core/lv2.h>
#include <lv2/event/event.h>
#include <lv2/log/log.h>
#include <lv2/options/options.h>
#include <lv2/port-groups/port-groups.h>
#include <lv2/state/state.h>
#include <lv2/uri-map/uri-map.h>
#include <lv2/urid/urid.h>
#include <lv2/worker/worker.h>
#include <plugin-hostd-protocol/resource_hints.h>

#include <omx-clap/lv2_features.h>
#include "lv2_rtmempool.h"
#include <omx-clap/vocabulary.h>
#include <omx-clap/hosted_stage_limits.h>

/* The pool's URI as the specification spells it: the header's LV2_RTSAFE_MEMORY_POOL__Pool macro drops the '#'
 * ("…/rtmempoolPool"), and that is what a plugin compiled against it asks for, while a description written by hand
 * says "…/rtmempool#Pool". The host serves both, and the deprecated URI, over the one pool. */
#define LV2_RTMEMPOOL_POOL_SPELLED_URI  LV2_RTSAFE_MEMORY_POOL_PREFIX "Pool"


/*
************************************************************************************************************************
*           CONFIGURATION DEFINES
************************************************************************************************************************
*/

/* bytes a refusal code needs, with its NUL */
#define LV2_CORE_WHY_MAX                96

/* the smallest atom buffer an instance gets, whatever the configuration says: bytes, a multiple of 8 */
#define LV2_CORE_ATOM_BYTES_MIN         1024u

/* the auxiliary audio ports a side may have, the core's OMX_HOSTED_STAGE_AUX_INPUTS and OMX_HOSTED_STAGE_AUX_OUTPUTS, the CV ports of
 * that side counted with them (each is one more auxiliary port to the core); one more is refused */
#define LV2_CORE_AUX_PORTS              OMX_HOSTED_STAGE_AUX_INPUTS
_Static_assert(OMX_HOSTED_STAGE_AUX_INPUTS == OMX_HOSTED_STAGE_AUX_OUTPUTS, "a side's auxiliary ports are one limit, inputs or outputs");

/* the atom inputs that are neither MIDI, the patch input nor the time port (a control port for the plugin's GUI) a plugin
 * may have: each gets a sequence buffer of its own, emptied before every block; one more is refused */
#define LV2_CORE_ATOM_IN_PORTS          16

/* the atom outputs that are neither MIDI nor the patch output (a notify port for the plugin's GUI) a plugin may have: each
 * gets a buffer of its own, offered every block and discarded after it; one more is refused */
#define LV2_CORE_NOTIFY_PORTS           16

/* the longest string or path property value, with its NUL, the patch port carries either way */
#define LV2_CORE_TEXT_MAX               4096u

/* the library the first bundle loads unless the configuration names another */
#define LV2_CORE_LILV_SONAME            "liblilv-0.so.0"

/* every feature URI a provider here serves, NULL-terminated: what lv2_core_provided holds, for a list of the same */
#define LV2_CORE_PROVIDED_INIT \
    { LV2_URID__map, LV2_URID__unmap, LV2_OPTIONS__options, LV2_BUF_SIZE__boundedBlockLength, LV2_WORKER__schedule, \
      LV2_STATE__loadDefaultState, LV2_LOG__log, LV2_RTSAFE_MEMORY_POOL__Pool, LV2_RTMEMPOOL_POOL_SPELLED_URI, LV2_RTSAFE_MEMORY_POOL_DEPRECATED_URI, \
      LV2_STATE__makePath, LV2_STATE__mapPath, LV2_STATE__freePath, LV2_URI_MAP_URI, LV2_EVENT_URI, NULL }

/* the refusals, the verdict's spelling: each the code data/hosting/ declares, from its omx-clap/vocabulary.h */
#define LV2_CODE_NO_REALISATION         OMX_HOSTING_NO_REALISATION
#define LV2_CODE_MIDI_IN                OMX_HOSTING_FEATURES_MIDI_IN_FED_EMPTY
#define LV2_CODE_ATOM_IN                OMX_HOSTING_FEATURES_ATOM_IN_UNFED  // a non-MIDI atom input no buffer here can feed
#define LV2_CODE_FEATURES_MISSING       OMX_HOSTING_FEATURES_MISSING
#define LV2_CODE_NO_AUDIO_OUTPUT        OMX_HOSTING_TOPOLOGY_NO_AUDIO_OUTPUT
#define LV2_CODE_TOO_MANY_PORTS         OMX_HOSTING_TOPOLOGY_TOO_MANY_PORTS
#define LV2_CODE_PORT_TOO_WIDE          OMX_HOSTING_TOPOLOGY_PORT_TOO_WIDE
#define LV2_CODE_STATE_UNREADABLE       OMX_HOSTING_STATE_UNREADABLE
#define LV2_CODE_PRESET_NOT_FOUND       OMX_HOSTING_PRESET_NOT_FOUND
#define LV2_CODE_PATH_OUTSIDE           OMX_HOSTING_STATE_PATH_OUTSIDE     // makePath: empty, absolute, or a `..` component
#define LV2_CODE_PATH_SYMLINK           OMX_HOSTING_STATE_PATH_SYMLINK     // makePath: a component is a symbolic link
#define LV2_CODE_PATH_TOO_LONG          OMX_HOSTING_STATE_PATH_TOO_LONG    // makePath: PATH_MAX or more, or a long component
#define LV2_CODE_PATH_ON_AUDIO          OMX_HOSTING_STATE_PATH_ON_AUDIO    // makePath: called on the audio role
#define LV2_CODE_PATH_UNMAKEABLE        OMX_HOSTING_STATE_PATH_UNMAKEABLE  // makePath: a directory could not be made
#define LV2_CODE_NOT_A_COPY             OMX_HOSTING_STATE_NOT_A_COPY       // not a save's copy directory of the root

#define LV2_CODE_PATCH_NOT_WRITABLE     OMX_HOSTING_PATCH_NOT_WRITABLE
#define LV2_CODE_PATCH_TOO_LARGE        OMX_HOSTING_PATCH_TOO_LARGE
#define LV2_CODE_PATCH_BUSY             OMX_HOSTING_PATCH_BUSY

/* the resource hints' refusals (plugin-hostd-protocol's RESOURCE_HINTS as omxres properties) */
#define LV2_CODE_HINT_WRONG_UNIT        OMX_HOSTING_RESOURCE_HINTS_WRONG_UNIT
#define LV2_CODE_HINT_OUT_OF_RANGE      OMX_HOSTING_RESOURCE_HINTS_OUT_OF_RANGE

/* the namespace of the resource hints' LV2 properties, prefix omxres: RESOURCE_HINTS' x-extension.lv2 (plugin-hostd-protocol's
 * domain resource, share/plugin-hostd-protocol/omx-resource-hints.ttl); each hint is the property of its word in lower camel case
 * (footprint-at-rest, omxres:footprintAtRest) */
#define LV2_CORE_RESOURCE_HINTS_NS      "https://www.openmixer.org/ns/resource-hints#"

/* the MPE declaration (docs/note-dialects.md): an lv2:portProperty of the MIDI input saying the plugin reads MIDI
 * Polyphonic Expression itself, so its note port declares CLAP_NOTE_DIALECT_MIDI_MPE and the host sends a zone raw */
#define LV2_CORE_MIDI_NS                "https://www.openmixer.org/ns/midi#"
#define LV2_CORE_MIDI_MPE               LV2_CORE_MIDI_NS "mpe"

/* what a control port declares, as lv2_control.props reads it */
#define LV2_PROP_INTEGER                (1u << 0)
#define LV2_PROP_TOGGLED                (1u << 1)
#define LV2_PROP_ENUMERATION            (1u << 2)
#define LV2_PROP_ENUM_COMPLETE          (1u << 3)   // a scale point on every integer from min to max
#define LV2_PROP_NOT_ON_GUI             (1u << 4)
#define LV2_PROP_TRIGGER                (1u << 5)
#define LV2_PROP_LOGARITHMIC            (1u << 6)
#define LV2_PROP_SAMPLE_RATE            (1u << 7)   // lv2:sampleRate: the bounds, and a default between them, are fractions of the rate

/* the rate an instance's lv2:sampleRate ports are scaled at before its first activate tells it the real one, when the
 * host has not said its rate (lv2_core_rate_set): a CLAP plugin's parameters are read before activate, and the console
 * runs at 48 kHz */
#define LV2_CORE_STATED_RATE            48000.0


/*
************************************************************************************************************************
*           DATA TYPES
************************************************************************************************************************
*/

/* What the host hands the LV2 host once: the features it may provide, NULL-terminated, and the numbers it obeys. */
struct lv2_core_config
{
    const char *const *features;
    uint32_t worker_poll_us;
    uint32_t worker_ring_bytes;     // a power of two, >= 16
    uint32_t atom_buffer_bytes;
    const char *lilv_soname;        // NULL: LV2_CORE_LILV_SONAME
    const char *state_root;         // the directory state:makePath makes each instance's directory in, absolute; NULL: the
                                    // feature is not offered, whatever the list says
};

/* What a control port is to the instance. */
enum lv2_control_kind
{
    LV2_CONTROL_INPUT = 0,          // a row: written by the host
    LV2_CONTROL_BYPASS = 1,         // the plugin's own bypass (lv2:enabled, or a port whose symbol is bypass): held
    LV2_CONTROL_OUTPUT = 2,         // an output other than the latency port: the plugin writes it, the host reads it
};

struct lv2_scale_point
{
    float value;
    char *label;
};

/* One control port, in port index order. */
/* Where a parameter is listed (lv2_param_order.h): its page and its display priorities, read from its pg:group the way
 * Zynthian reads them. A control port and a numeric patch parameter carry the same. */
struct lv2_order_meta
{
    char *group;                    // the page it is listed on: its pg:group's lv2:name, else rdfs:label, else lv2:symbol;
                                    // NULL: no group
    int32_t prio, gprio;            // lv2:displayPriority of the parameter and of its group, 0 when absent
};

/** One control port as the plugin's description declares it.
 * @invariant `start-in-range`: min <= max, and min <= def <= max but for an lv2:sampleRate port, whose default may be a
 * value in Hz beside bounds that are fractions of the rate. */
struct lv2_control
{
    uint32_t port;
    enum lv2_control_kind kind;
    char *symbol;
    char *name;
    float min, max, def;            // def: lv2:default, else 0 for an input and lv2:minimum for an output; the hold value
                                    // for the bypass. With LV2_PROP_SAMPLE_RATE, fractions of the rate, which an
                                    // instance scales (lv2_instance_control_range); a default outside min..max is a port
                                    // value, which is never a fraction
    uint32_t props;                 // LV2_PROP_*
    char *unit;                     // units:unit, the local name of one of LV2's units ("hz", "db"); NULL: none, or another
    uint32_t range_steps;           // pprops:rangeSteps, 0: none
    struct lv2_scale_point *points;
    uint32_t n_points;
    struct lv2_order_meta order;    // its page and priorities (pg:group of the port)
};

/* One loaded bundle, reference-counted. */
struct lv2_bundle;

/* the map entry of a mid-side group's side channel (pg:side), which no CLAP surround id names */
#define LV2_CORE_MAP_SIDE               0xfeu

/* What an audio port carries, as its group's type says. */
enum lv2_port_kind
{
    LV2_PORT_UNKNOWN = 0,
    LV2_PORT_MONO,
    LV2_PORT_STEREO,
    LV2_PORT_SURROUND,
    LV2_PORT_AMBISONIC,
};

/* One audio port as the host sees it: a port group's members, or one ungrouped port. */
struct lv2_audio_port
{
    uint32_t n;                                     // channels, 0 for an absent main
    uint32_t port[OMX_HOSTED_STAGE_PORT_CHANNELS];          // the plugin's port index of each channel, in map order
    char *name;                                     // the group's label or name, else the port's name
    uint32_t kind;                                  // an lv2_port_kind
    uint8_t map[OMX_HOSTED_STAGE_PORT_CHANNELS];            // CLAP surround ids for a surround kind; ACN indices for ambisonic and
                                                    // a mixed-order ambisonic group (kind unknown); all 0 for a port no
                                                    // group type orders
};

/* What a port is connected to, read with the ports: the first of these, in this order, that names its index. */
enum lv2_port_role
{
    LV2_ROLE_NONE = 0,              // nothing the instance connects
    LV2_ROLE_MAIN_IN,               // a main input channel: channel
    LV2_ROLE_MAIN_OUT,              // a main output channel: channel
    LV2_ROLE_PATCH_IN,              // the patch input, when it is not the MIDI input
    LV2_ROLE_PATCH_OUT,             // the patch output, when it is not the MIDI output
    LV2_ROLE_MIDI_IN,
    LV2_ROLE_MIDI_OUT,
    LV2_ROLE_TIME,
    LV2_ROLE_NOTIFY,                // notify_out[leg]
    LV2_ROLE_ATOM_IN,               // atom_in[leg]
    LV2_ROLE_EVENT_IN,              // event_in[leg]
    LV2_ROLE_EVENT_OUT,             // event_out[leg]
    LV2_ROLE_AUX_IN,                // aux_in[leg], its channel
    LV2_ROLE_AUX_OUT,               // aux_out[leg], its channel
    LV2_ROLE_CV_IN,                 // cv_in[leg]
    LV2_ROLE_CV_OUT,                // cv_out[leg]
    LV2_ROLE_LATENCY,
    LV2_ROLE_CONTROL,               // controls[leg]
};

/* One port's role, by its index. */
struct lv2_port_bind
{
    uint16_t role;                  // an lv2_port_role
    uint16_t channel;
    uint32_t leg;
};

/** One plugin read from its bundle: its ports and required features, read before its binary is opened.
 * @invariant `midi-ports-named`: once its ports are read, midi_in_port and midi_out_port are each -1 or below n_ports,
 * never the same port, and port_symbol holds the symbol of each that is there. */
struct lv2_plugin
{
    struct lv2_bundle *bundle;
    char *uri;
    char *bundle_path;              // the directory, with its trailing '/'
    uint32_t n_ports;
    uint32_t legs;                  // the main output's channels, main_out.n (the input's for a pass-through tool)
    uint32_t in_legs;               // the main input's channels, main_in.n: 0 for a source (an instrument or a generator)
    struct lv2_audio_port main_in, main_out;        // the main port of each side; n 0: none
    uint32_t n_aux_in, n_aux_out;   // the auxiliary ports of each side, after the main one: side chains, the other groups,
                                    // ungrouped ports outside the main one
    struct lv2_audio_port *aux_in, *aux_out;        // LV2_CORE_AUX_PORTS each, the first n_aux_in and n_aux_out used
    uint32_t n_cv_in, n_cv_out;     // the CV inputs and outputs (lv2:CVPort), in port index order: one mono CLAP audio
                                    // port each, counted with the side's auxiliary ports against LV2_CORE_AUX_PORTS
    uint32_t cv_in[LV2_CORE_AUX_PORTS], cv_out[LV2_CORE_AUX_PORTS];          // the plugin's port index of each
    char *cv_in_name[LV2_CORE_AUX_PORTS], *cv_out_name[LV2_CORE_AUX_PORTS];  // lv2:name, else lv2:symbol
    int32_t latency_port;           // -1: none
    float latency_def;              // where its buffer starts: lv2:default, else lv2:minimum, else 0, as every output's
    int32_t midi_in_port;           // the one MIDI input port (an atom:Sequence or an ev:EventPort supporting
                                    // midi:MidiEvent, or an llext:MidiPort), -1: none
    int midi_time;                  // the MIDI input also supports time:Position: the transport is forged into it
    int32_t midi_out_port;          // the one MIDI output port, -1: none
    uint32_t midi_min;              // the largest rsz:minimumSize of the plain (non-patch-shared) MIDI in and out
                                    // ports, 0: none; the patch-shared case's own size is in atom_min (patch_cap)
    int midi_in_event;              // the MIDI input is an ev:EventPort: an LV2_Event_Buffer, not an atom sequence
    int midi_out_event;             // the MIDI output is an ev:EventPort
    int midi_in_ll;                 // the MIDI input is an llext:MidiPort (ll-plugins' MIDI port, zynadd's): an LV2_MIDI
                                    // (lv2_ll_midi.h), each event a double timestamp, a size_t size and the bytes
    int midi_out_ll;                // the MIDI output is an llext:MidiPort
    int midi_in_mpe;                // the MIDI input declares LV2_CORE_MIDI_MPE: it reads an MPE zone itself
    uint32_t n_event_in;            // the ev:EventPort MIDI inputs after the MIDI input: fed an empty buffer
    uint32_t event_in[LV2_CORE_ATOM_IN_PORTS];
    uint32_t n_event_out;           // the ev:EventPort MIDI outputs after the MIDI output: offered a buffer, never read
    uint32_t event_out[LV2_CORE_NOTIFY_PORTS];
    int32_t time_port;              // -1: none; the first atom input that takes time:Position, no MIDI and no patch:Message (§6.6)
    struct lv2_control *controls;   // every control port but the latency port
    uint32_t n_controls;
    int32_t patch_in, patch_out;    // the atom ports carrying patch:Message, -1: none
    int patch_time;                 // the patch input also supports time:Position: the transport is forged into it
    int passthrough;                // no audio output: hosted with the strip's audio passing through it untouched, the
                                    // host's placement (a MIDI tool, or an analyser with audio inputs); legs is then
                                    // the input count, 0 for a tool with no audio at all
    int patch_in_shared;            // the patch input IS the MIDI input: one sequence both writers fill, in frame order
    int patch_out_shared;           // the patch output IS the MIDI output: one sequence both readers read
    uint32_t atom_min;              // the largest rsz:minimumSize of those ports, 0: none
    struct lv2_patch *patches;      // the numeric patch:writable properties, in their URIs' order
    uint32_t n_patches;
    uint32_t *param_list;           // n_controls + n_patches entries: the parameter LISTED at each place, as an index into
                                    // controls (below n_controls) or patches (minus n_controls) (lv2_param_order.h); the
                                    // ids stay as they are, only the listing moves
    struct lv2_patch_text *texts;   // the string and path patch:writable properties, in their URIs' order
    uint32_t n_texts;
    uint32_t n_atom_in;             // the atom inputs that are neither MIDI, the patch input nor the time port: fed empty
    uint32_t atom_in[LV2_CORE_ATOM_IN_PORTS];
    uint32_t atom_in_min;           // the largest rsz:minimumSize of those inputs, 0: none
    uint32_t n_notify;              // the atom outputs that are neither MIDI nor the patch output, discarded
    uint32_t notify_out[LV2_CORE_NOTIFY_PORTS];
    uint32_t notify_min;            // the largest rsz:minimumSize of those outputs, 0: none
    struct lv2_port_bind *roles;    // n_ports, by port index: what the instance connects each to
    char **port_symbol;             // n_ports, by port index: the lv2:symbol of an audio, a CV or a MIDI port, NULL for any other
    char **required;                // lv2:requiredFeature, NULL-terminated
    int safe_restore;               // state:threadSafeRestore among its features: restore() may run beside run()
    int hard_rt;                    // lv2:hardRTCapable among its features: connect_port is safe on the audio thread
    int in_place_broken;            // lv2:inPlaceBroken among its features: an input and an output must not share memory
    void *binary;                   // dlopen'ed by lv2_plugin_load
    const LV2_Descriptor *desc;
    void *uri_node;                 // the lilv node of the URI, for the default state
    void *lilv_plugin;              // the LilvPlugin, owned by the world: for the state the instance saves
    omx_resource_hints_t hints;     // the omxres properties the plugin states, whole or refused: declared 0 with none
    const char *hints_why;          // NULL, or the LV2_CODE_HINT_ code the properties were refused by
};

/* One running instance of a plugin. Opaque. */
struct lv2_instance;

/* What the host supplies to say whether the calling thread holds the audio role of the instance (its RT thread, a
 * worker of a split chain, or the control thread during the warm-up). */
typedef int (*lv2_audio_role_fn)(void *ctx);

/* A numeric lv2:Parameter the plugin lists as patch:writable: a CLAP parameter with the id `id`, above the port
 * indices. The value type is the atom type the plugin's property takes. */
enum lv2_patch_type
{
    LV2_PATCH_FLOAT = 0,            // atom:Float
    LV2_PATCH_DOUBLE = 1,           // atom:Double
    LV2_PATCH_INT = 2,              // atom:Int
    LV2_PATCH_LONG = 3,             // atom:Long
    LV2_PATCH_BOOL = 4,             // atom:Bool
};

struct lv2_patch
{
    uint32_t id;                    // the CLAP id: lv2_plugin.n_ports plus the property's index in the URIs' order
    char *uri;                      // the property's URI, as the patch messages name it
    char *symbol;                   // lv2:symbol, else the URI's fragment or last segment, as a C identifier
    char *name;                     // rdfs:label, else the symbol
    enum lv2_patch_type type;
    float min, max, def;            // lv2:minimum, lv2:maximum, lv2:default; absent bounds are -1e9 and 1e9
    uint32_t props;                 // LV2_PROP_INTEGER and LV2_PROP_TOGGLED
    struct lv2_order_meta order;    // its page and priorities (pg:group of the property)
};

/* A string or path lv2:Parameter the plugin lists as patch:writable: written and read as text through the patch port. */
struct lv2_patch_text
{
    char *uri;                      // the property's URI, as the patch messages name it
    char *name;                     // rdfs:label, else the URI
    int is_path;                    // 1: atom:Path, 0: atom:String
    char *symbol;                   // lv2:symbol, else the URI's tail in the parameter symbols' grammar
    uint32_t id;                    // the port count plus its index among the patch:writable URIs: no parameter's id
    int readable;                   // 1: the plugin lists it as patch:readable too
};

/* What the instance counts, read relaxed. */
struct lv2_counters
{
    uint32_t schedule_refused;      // schedule_work on a full request ring (NO_SPACE)
    uint32_t responses_refused;     // respond on a full response ring (NO_SPACE)
    uint32_t respond_strikes;       // respond() called outside work(): refused
    uint32_t map_on_audio;          // urid:map called on the audio role: a thread violation
    uint32_t schedule_off_audio;    // schedule_work called off the audio role: a thread violation
    uint32_t log_on_audio;          // log:log called on the audio role (the sink writes nothing either way)
    uint32_t patch_dropped;         // text values the plugin reported past LV2_CORE_TEXT_MAX
    uint32_t midi_in_dropped;       // a MIDI input event with no room left in the input buffer: dropped, never waited for
    uint32_t make_path_refused;     // state:makePath answered NULL: a path outside the instance's directory, a call on the
                                    // audio role, or a directory that could not be made
    uint32_t inputs_overwritten;    // a block written over inputs a worker request may still point into: every spare
                                    // input set was held by requests not yet serviced (omx-clap#351)
};

/* One event the plugin wrote to its MIDI output: its frame, as written, and the bytes, which stay in the plugin's output
 * buffer until the next run writes over them. */
struct lv2_midi_out_event
{
    int64_t frame;
    const uint8_t *data;
    uint32_t size;
};

/* A walk over the last run's MIDI output, the caller's memory: lv2_instance_midi_out_begin sets it at the first event,
 * lv2_instance_midi_out_next reads one. Its fields are the walk's own. */
struct lv2_midi_out
{
    const struct lv2_instance *in;
    uint32_t limit;                 // the bytes of the output that may be read: the plugin's size, bounded by the buffer
    uint32_t off;                   // the next event's offset
    uint32_t k;                     // events read so far: an event buffer and an llext buffer carry a count
    uint8_t kind;                   // how the output is laid out; 0 once there is nothing left to read
};


/*
************************************************************************************************************************
*           FUNCTION PROTOTYPES
************************************************************************************************************************
*/

/* Once per process: 0, or -1 with `why`. A list naming a feature no provider serves, a ring size that is not a power
 * of two >= 16, or a poll of 0 is refused; so is a state root that is not absolute or cannot be made
 * (lv2.configure.state-root), which is made here and taken by its real path. A second call is refused unless it says
 * exactly what the first said. */
int lv2_core_configure(const struct lv2_core_config *config, char why[LV2_CORE_WHY_MAX]);

/* The feature options of the plugins opened and the instances made from now on, NULL being the defaults: 0, or -1 with
 * `why` (lv2.configure.options) when they do not check, the options then unchanged. Within the configured list: a
 * feature the list does not name is never offered, whatever the options say. The capture buffer and the sink they name
 * must outlive every instance made under them. */
int lv2_core_feature_options_set(const struct omx_lv2_feature_options *o, char why[LV2_CORE_WHY_MAX]);

/* The feature options now. */
const struct omx_lv2_feature_options *lv2_core_feature_options(void);

/* The configuration taken, or NULL before lv2_core_configure. */
const struct lv2_core_config *lv2_core_config(void);

/** The LV2 library mapped and its world made ahead of the first bundle, which would do it otherwise.
 * PRE: lv2_core_configure took a configuration.
 * POST: 0 with it loaded, or -1 with nothing mapped; the first bundle tries again. */
int lv2_core_lilv_ready(void);

/* Whether lilv is mapped into the process by this library: 0 until the first bundle is loaded, or lv2_core_lilv_ready. */
int lv2_core_lilv_loaded(void);

/* Every feature URI a provider here serves, NULL-terminated. */
extern const char *const lv2_core_provided[];

/** The bundle at `path` (an absolute directory, with or without its trailing '/'), loaded on its first reference and kept
 * loaded for the life of the process (lv2_bundle_unref drops a reference, not the bundle), lilv
 * loaded on the first bundle: all or nothing, and a failed load does not latch. A bundle lv2_world_load_data holds
 * already is taken as it is.
 * PRE: none (a path that is NULL or not absolute is refused).
 * POST: the bundle with one reference more and `why` empty; or NULL with `why` set when lilv cannot be loaded, the
 * library is not configured, or the bundle holds no plugin. */
struct lv2_bundle *lv2_bundle_ref(const char *path, char why[LV2_CORE_WHY_MAX]);
void lv2_bundle_unref(struct lv2_bundle *bundle);

/** [main] A bundle of data for the world's plugins (presets in a bundle of their own: the user's, a distribution's) at
 * `path`, an absolute directory: loaded once and kept for the life of the process, as a plugin's bundle is. Its
 * statements are the world's; no plugin of it is listed or created through it.
 * PRE: none (a path that is NULL or not absolute is refused).
 * POST: 0 with the bundle's statements in the world once, under whatever name they came; or -1 when the path is
 * refused, lilv cannot be loaded or memory runs out. */
int lv2_world_load_data(const char *path);

/* The plugins the bundle holds (its own, never another bundle's), with their URI. */
uint32_t lv2_bundle_count(const struct lv2_bundle *bundle);
const char *lv2_bundle_uri(const struct lv2_bundle *bundle, uint32_t index);
/** [main] Read the name and the class of the plugin at `index`. It is asked for a plugin that is used or listed, never
 * for all of a bundle to find one: lilv reads the files that describe the plugin to answer it (Calf: 47 plugins, a file
 * each). They are read once and kept.
 * PRE: `index` < lv2_bundle_count(bundle).
 * POST: 0, and lv2_bundle_name and lv2_bundle_instrument answer for it; -1 when memory runs out. */
int lv2_bundle_describe(struct lv2_bundle *bundle, uint32_t index);
/* its name, "" when its data has none; NULL before lv2_bundle_describe */
const char *lv2_bundle_name(const struct lv2_bundle *bundle, uint32_t index);
/* whether the plugin at `index` is an lv2:InstrumentPlugin by its data (rdf:type): its descriptor's CLAP feature is then
 * "instrument", not "audio-effect"; 0 for an index past the bundle's plugins and before lv2_bundle_describe */
int lv2_bundle_instrument(const struct lv2_bundle *bundle, uint32_t index);

/* one preset of a bundle: the plugin it applies to, its URI (the load key clap.preset-load takes) and its label; return
 * nonzero to stop the listing */
typedef int (*lv2_preset_fn)(void *ctx, const char *plugin_uri, const char *preset_uri, const char *label);

/** [main] Every pset:Preset of the bundle that applies to one of its plugins, plugin by plugin in the bundle's order:
 * the presets listed, or -1 for no bundle.
 * PRE: none (a NULL bundle, or no world loaded, answers -1).
 * POST: `fn` was called once per preset in that order until it returned nonzero; the count of presets listed, or -1
 * (no bundle, no world, or memory ran out); each preset file was parsed once, and the world holds none of the
 * presets' statements afterwards. */
int lv2_bundle_presets(const struct lv2_bundle *bundle, lv2_preset_fn fn, void *ctx);

/* one preset of a bundle by what the manifests state: the plugin it applies to and its URI; return nonzero to stop the walk */
typedef int (*lv2_preset_uri_fn)(void *ctx, const char *plugin_uri, const char *preset_uri);

/** [main] The presets lv2_bundle_presets lists, by their URIs and without their labels: what is asked to find ONE preset.
 * A label may stand in the preset's own file, so the listing reads them all; the kind, the plugin and the URI are the
 * manifest's, so this walk reads none.
 * PRE: none (a NULL bundle, no `fn`, or no world loaded, answers -1).
 * POST: `fn` was called once per preset, in no promised order, until it returned nonzero; the count of presets
 * walked, or -1; no file was read and the world is unchanged. */
int lv2_bundle_preset_uris(const struct lv2_bundle *bundle, lv2_preset_uri_fn fn, void *ctx);

/* The field dump (omx-clap-scan --fields): one predicate the dump asks a plugin and its ports about, by its absolute URI;
 * by_label: a resource it names is passed by its label, not its URI (a port group) */
struct lv2_field_ask
{
    const char *uri;
    int by_label;
};

/* how a value is passed: a URI, a number literal in %.17g, any other text (a literal, a label, a scale point), two URIs
 * joined by one space (a parameter and its range) */
enum lv2_field_kind
{
    LV2_FIELD_URI,
    LV2_FIELD_NUMBER,
    LV2_FIELD_TEXT,
    LV2_FIELD_URI_PAIR,
};

/* one value: port -1 for the plugin, else the port's lv2:index; ask the index into the asks */
typedef void (*lv2_field_fn)(void *ctx, int32_t port, uint32_t ask, enum lv2_field_kind kind, const char *value);

/* [main] Every value the plugin `uri` of `bundle` states for each ask, then every value each of its ports states, in
 * index order: read from the world alone, no binary opened and nothing instantiated, whatever the adapter would refuse.
 * A resource that is no URI (a blank node) is passed by its label (lv2:name, rdfs:label or foaf:name) and left out when
 * it has none; lv2:scalePoint as "<value> <label>"; rdfs:range, asked of the plugin only, as "<parameter> <range>" for
 * each range of each parameter the plugin names in patch:writable, then in patch:readable and not writable (a
 * LV2_FIELD_URI_PAIR). Then each numeric patch:writable property, as the control the
 * adapter presents it as: under the port number of its CLAP id (above the ports), what it states, then rdf:type
 * lv2:InputPort and lv2:ControlPort, its lv2:symbol (lilv's derivation when it states none), its lv2:name (its
 * rdfs:label) and lv2:integer or lv2:toggled by its range.
 * PRE: none (a NULL bundle, URI or fn, or no world loaded, is refused).
 * POST: 0, every value passed to fn; or -1 with `why` when the bundle holds no such plugin. */
int lv2_bundle_fields(struct lv2_bundle *bundle, const char *uri, const struct lv2_field_ask *asks, uint32_t count,
                      lv2_field_fn fn, void *ctx, char why[LV2_CORE_WHY_MAX]);

/** Read the plugin `uri` of `bundle`: its ports and its required features, refused with the verdict's code before any
 * binary is opened, including, under strict feature options, a required feature the configured list and the options do
 * not offer between them. Takes a reference on the bundle.
 * PRE: none (a NULL bundle or URI, or no world loaded, is refused with LV2_CODE_NO_REALISATION).
 * POST: the plugin, holding a reference on the bundle, `why` ""; or NULL with the refusal's code in `why`, and
 * lv2_plugin_missing_features naming the missing features when that code is LV2_CODE_FEATURES_MISSING ("" otherwise). */
struct lv2_plugin *lv2_plugin_open(struct lv2_bundle *bundle, const char *uri, char why[LV2_CORE_WHY_MAX]);

/* Open the plugin's binary RTLD_NOW and walk lv2_descriptor to its URI: 0, or -1 with `why`. */
int lv2_plugin_load(struct lv2_plugin *plugin, char why[LV2_CORE_WHY_MAX]);

/* The binary closed, the bundle's reference dropped. NULL is a no-op. */
void lv2_plugin_close(struct lv2_plugin *plugin);

/* the bytes lv2_plugin_missing_features answers at most, its NUL included */
#define LV2_CORE_MISSING_MAX            512

/** The features the last lv2_plugin_open on this thread was refused for (LV2_CODE_FEATURES_MISSING): the URI of each
 * one the plugin requires (lv2:requiredFeature, or what a port of its needs) and the configuration does not offer, in
 * URI order, separated by one space; "" after an open refused for anything else, or not refused. A URI that would
 * not fit whole is left out, never cut.
 * PRE: none.
 * POST: a NUL-terminated string of at most LV2_CORE_MISSING_MAX bytes, never NULL, valid until this thread's next
 * lv2_plugin_open. */
const char *lv2_plugin_missing_features(void);

/** An instance of a loaded plugin, nothing instantiated yet: LV2 needs the rate.
 * PRE: none (a NULL or unloaded plugin, or no configuration, answers NULL).
 * POST: a new instance the caller frees with lv2_instance_free, its controls at their defaults scaled at the rate
 * lv2_core_rate_set said; NULL when the plugin is NULL or not loaded, there is no configuration, or memory ran out. */
struct lv2_instance *lv2_instance_new(const struct lv2_plugin *plugin);

struct omx_abi_clobber;
/* the instance's first plugin call that returned with a callee-saved register changed (include/omx-clap/abi_guard.h): 1 and *out
 * filled when there was one, 0 otherwise; any thread */
int lv2_instance_abi_clobber(const struct lv2_instance *in, struct omx_abi_clobber *out);

/* First activation, a rate or a longest block that changed: instantiate with the configured features and the options
 * (rate, min, max), connect every port to the instance's own memory, restore the default state, then LV2 activate and
 * start the worker. The same rate and block as the live instance: LV2 activate and the worker only. 0, or -1 with
 * `why`. */
int lv2_instance_activate(struct lv2_instance *in, double rate, uint32_t min_frames, uint32_t max_frames,
                          char why[LV2_CORE_WHY_MAX]);

/* Whether an activate at this rate and these block lengths may keep the instance as it runs: 1 when it is still LV2
 * active (no lv2_instance_deactivate since its last activate), at the rate and the block lengths that activate told the
 * plugin (a shorter block told through options:interface included), with no state load
 * held for the next activate. The caller then skips lv2_instance_activate: no LV2 deactivate or activate, the worker left
 * running, the plugin's history whole. 0 otherwise: lv2_instance_activate, which deactivates first. */
int lv2_instance_keep(const struct lv2_instance *in, double rate, uint32_t min_frames, uint32_t max_frames);

/* Stop and join the worker, then LV2 deactivate. The instance is kept for the next activate. */
void lv2_instance_deactivate(struct lv2_instance *in);

/** [control] The re-engage after a steady bypass, called by the host's bypass-off verb holding the audio role, never
 * from process(): the worker stopped and joined, LV2 deactivate, both worker rings emptied, LV2 activate, the worker
 * started again. A state that another thread is giving the plugin is waited for. 0, or -1 when the worker cannot start
 * again: the instance is then LV2 deactivated, as a failed activate leaves it, until the next activate.
 * PRE: the caller holds the audio role, outside lv2_instance_block_enter and lv2_instance_block_leave; a NULL or
 * inactive instance answers 0, untouched.
 * POST: 0 with the instance LV2-active and its worker running; or -1 with it LV2-deactivated. */
int lv2_instance_reset(struct lv2_instance *in);

/** Deactivate when active, LV2 cleanup, free.
 * PRE: none (NULL is a no-op).
 * POST: the instance is deactivated, cleaned up and freed, `in` no longer valid; the directory it made is removed, what
 * a save copied out of it stays. */
void lv2_instance_free(struct lv2_instance *in);

/* The audio buffers the plugin's ports are connected to, `max_frames` each, valid from the activate that sized them. */
float *lv2_instance_audio_in(struct lv2_instance *in, uint32_t c);   // c < main_in.n
float *lv2_instance_audio_out(struct lv2_instance *in, uint32_t c);  // c < main_out.n

/* The buffer channel `c` of auxiliary port `port` (in plugin->aux_in and aux_out order) is connected to, as above. */
float *lv2_instance_aux_in(struct lv2_instance *in, uint32_t port, uint32_t c);
float *lv2_instance_aux_out(struct lv2_instance *in, uint32_t port, uint32_t c);

/* The buffers CV input `k` and CV output `k` (in plugin->cv_in and cv_out order) are connected to, `max_frames` each, as
 * the audio buffers are: the host writes an input before the run and reads an output after it. */
float *lv2_instance_cv_in(struct lv2_instance *in, uint32_t k);
float *lv2_instance_cv_out(struct lv2_instance *in, uint32_t k);

/* Whether the audio ports may be connected from the audio thread to memory the caller holds for the run (docs/fast-path.md):
 * a plugin stating lv2:hardRTCapable, with no worker interface. Fixed from activate to deactivate. [audio] */
int lv2_instance_direct(const struct lv2_instance *in);

/* [audio] Port index `port`, an audio port of a direct instance, on `at` for the next run: connect_port is called only when
 * that is not where the port already is. Deactivate puts every audio port back on the instance's own memory. */
void lv2_instance_port_bind(struct lv2_instance *in, uint32_t port, float *at);

/* [audio] The memory audio port `port` is connected to. */
const float *lv2_instance_port_bound(const struct lv2_instance *in, uint32_t port);

/** [audio] Write the input control `k` (the index in plugin->controls); the bypass and the outputs are not writable. After
 * a state or a preset was applied, the first value for each control reaches the plugin even when its port already holds
 * it: the port is beside the value for one run, by an amount the control reads the same, and holds the value from the
 * next (lv2_instance.c, "A value stated after a restore"). A value written between a load and the moment it is applied
 * is applied after it. Called with the plugin the caller's: in a block that was let in (lv2_instance_block_enter), or
 * where no block runs; a held-out block uses lv2_instance_control_hold.
 * PRE: in != NULL.
 * POST: lv2_instance_control_get(in, k) reads `value`, whatever the port holds meanwhile; nothing changed for a `k` that
 * is no input control. */
void lv2_instance_control_set(struct lv2_instance *in, uint32_t k, float value);

/** [audio] The same write from a block lv2_instance_block_enter held out: the value waits, untouched by the restore under
 * way, and the next block that is let in writes it; a load that comes before that block is the newer word.
 * PRE: in != NULL, and lv2_instance_block_enter answered 0 to this caller.
 * POST: lv2_instance_control_get(in, k) reads `value` until the restore has published its own, and again from the next
 * block that is let in; nothing changed for a `k` that is no input control. */
void lv2_instance_control_hold(struct lv2_instance *in, uint32_t k, float value);

/** The range and the default of control `k` in the port's own domain, as this instance's plugin reads it: the declared
 * ones, times the instance's scale rate for an lv2:sampleRate port (the LV2 spec: such bounds are multiples of the
 * sample rate, the port value is not).
 * PRE: in != NULL, k < plugin->n_controls, and min, max and def are not NULL.
 * POST: *min <= *def <= *max. */
void lv2_instance_control_range(const struct lv2_instance *in, uint32_t k, float *min, float *max, float *def);

/** The rate the lv2:sampleRate ports are scaled at: the rate lv2_core_rate_set said when the instance was made
 * (LV2_CORE_STATED_RATE when none was said) until an activate tells the real one, then that activate's rate.
 * PRE: in != NULL.
 * POST: a positive, finite rate in Hz; the instance is unchanged. */
double lv2_instance_scale_rate(const struct lv2_instance *in);

/** [main-thread] The rate the host runs at, when it knows it before any activate: the instances made from now on scale
 * their lv2:sampleRate controls at it, so an activate at that rate moves no parameter range. A rate that is not
 * positive and finite goes back to LV2_CORE_STATED_RATE.
 * PRE: none (any rate).
 * POST: instances made from now on scale at `rate`, or at LV2_CORE_STATED_RATE for one not positive and finite;
 * instances already made are unchanged. */
void lv2_core_rate_set(double rate);

/* [thread-safe] The value of control `k`: an input as last written, the bypass's hold, an output as the last run
 * published it. */
float lv2_instance_control_get(const struct lv2_instance *in, uint32_t k);

/* The transport a block hands a plugin's time:Position input, the host's own fields as LV2 names them. `frame` and
 * `playing` (time:speed, 1 or 0) are always present; each other field is present only when its LV2_TIME_HAS_* bit is
 * set in `has`. */
#define LV2_TIME_HAS_BPM                (1u << 0)   // beatsPerMinute
#define LV2_TIME_HAS_BEATS              (1u << 1)   // bar, barBeat
#define LV2_TIME_HAS_METER              (1u << 2)   // beatUnit, beatsPerBar
struct lv2_time
{
    int64_t frame;                  // time:frame: the frame at the start of the block
    int playing;                    // time:speed: 1 when playing, 0 otherwise
    uint32_t has;                   // LV2_TIME_HAS_* bits
    double bpm;                     // time:beatsPerMinute
    int64_t bar;                    // time:bar
    double bar_beat;                // time:barBeat, in beatUnit notes from the bar's start
    uint32_t beat_unit;             // time:beatUnit
    uint32_t beats_per_bar;         // time:beatsPerBar
};

/* [audio] The time:Position of the block about to run, forged into the plugin's time port (NULL: no transport, and the
 * port reads an empty sequence), and into its MIDI input when that supports time:Position too, there before the block's
 * MIDI messages (call it before lv2_instance_midi_in_add). An object is forged at frame 0 of the sequence on every block
 * while the transport plays, so the plugin reads the frame of each block; while stopped only when the transport differs
 * from the last block's (its frame aside). Does nothing for a plugin with neither. */
void lv2_instance_time(struct lv2_instance *in, const struct lv2_time *t);

/** [audio] Around everything a block does with the plugin, the ports it connects included: LV2 lets no other function of an
 * instance run beside its restore(), so a block that comes while a state is applied to the running instance, or while it
 * is activated on another thread, is held out. Wait-free: the control thread is the one that waits. Such a block hands
 * silence to its outputs and keeps what it brought: MIDI through lv2_instance_midi_in_add, a patch value through
 * lv2_instance_patch_write and a control through lv2_instance_control_hold, all for the next block that is let in.
 * PRE: in != NULL, and no block is under way.
 * POST: 1 with the plugin the caller's until lv2_instance_block_leave, the controls held-out blocks brought written; or
 * 0, and the caller calls no function that reaches the plugin. */
int lv2_instance_block_enter(struct lv2_instance *in);

/** [audio] The end of what lv2_instance_block_enter let in.
 * PRE: lv2_instance_block_enter answered 1, and this is the first leave since.
 * POST: the plugin is no longer the caller's: a state or an activate that waited goes on. */
void lv2_instance_block_leave(struct lv2_instance *in);

/* [audio] The plugin's half of a block, in two steps the caller's control writes go between, so that no function pointer
 * is on the audio path:
 *
 *     lv2_instance_run_begin(in);     // worker responses drained through work_response, every output offered empty
 *     ...                             // the caller's control writes
 *     lv2_instance_run_end(in, n);    // the patch:Set events forged, run, end_run, the flush-to-zero bits re-asserted,
 *                                     // the latency port and the outputs read
 *
 * lv2_instance_run is the two with nothing between. Without lv2_instance_block_enter around them they hold the control
 * thread out themselves, and skip the block when it has the instance. */
void lv2_instance_run_begin(struct lv2_instance *in);
void lv2_instance_run_end(struct lv2_instance *in, uint32_t n);
void lv2_instance_run(struct lv2_instance *in, uint32_t n);

/* [audio] One MIDI message for the next run, at `frame` of its block: `size` bytes at `data`. Between runs, on the audio
 * role: the input is cleared when the instance has run, so a block's messages are added before its run. 0, or -1 when the
 * plugin has no MIDI input, `size` is 0, or the buffer has no room left: that is counted in midi_in_dropped, never waited
 * for. */
int lv2_instance_midi_in_add(struct lv2_instance *in, uint32_t frame, const uint8_t *data, uint32_t size);

/* [audio] The events the plugin wrote to its MIDI output in the last run, in order, one per lv2_instance_midi_out_next
 * (1 with *e filled, 0 when there is none left):
 *
 *     struct lv2_midi_out c;
 *     struct lv2_midi_out_event e;
 *     for (lv2_instance_midi_out_begin(in, &c); lv2_instance_midi_out_next(&c, &e);)
 *         ...
 *
 * A sequence in beats, and an event whose type is not midi:MidiEvent, is not passed. The frames are the plugin's, not
 * clamped. The plugin's sizes and counts are read and bounded by the buffer it was given: an event past it is not read,
 * and the walk ends there. */
void lv2_instance_midi_out_begin(const struct lv2_instance *in, struct lv2_midi_out *c);
int lv2_instance_midi_out_next(struct lv2_midi_out *c, struct lv2_midi_out_event *e);

/* [thread-safe] The latency port's last valid reading in frames (0 without one, or before the first run). */
uint32_t lv2_instance_latency(const struct lv2_instance *in);

/* [thread-safe] The counters. */
void lv2_instance_counters(const struct lv2_instance *in, struct lv2_counters *out);

/* The host's audio-role predicate: urid:map, log:log and schedule_work are classified by it, never by a thread check of
 * the library's own. NULL classifies nothing. */
void lv2_instance_set_role(struct lv2_instance *in, lv2_audio_role_fn is_audio, void *ctx);

/* [audio] The value of patch parameter `j` (the index in plugin->patches) for the next block's patch:Set. The forged
 * event is written before the block's run; the last value written before a block is the one it carries. A state loaded
 * after it is newer and drops it. */
void lv2_instance_patch_write(struct lv2_instance *in, uint32_t j, float value);

/* [thread-safe] The value of patch parameter `j`: as last written, or as the last run's output set it. */
float lv2_instance_patch_get(const struct lv2_instance *in, uint32_t j);

/** [main] Before a property is read: after a state or a preset the plugin tells what its properties hold in the block that
 * answers the question of the load, and the first read waits for that block. Every other read waits for nothing, and an
 * instance no block comes to (bypassed, stopped) holds that one reader for four of the longest blocks and 50 ms.
 * PRE: in != NULL.
 * POST: a property of a running plugin that answers its patch:Get reads as the load left it. */
void lv2_instance_restored_wait(struct lv2_instance *in);

/* [audio] Whether the last run's output carried a patch:Set or patch:Put for patch parameter `j`; if so, *value is the
 * last such value. A run clears every flag first. */
int lv2_instance_patch_changed(const struct lv2_instance *in, uint32_t j, float *value);

/* [thread-safe] The code of the last state:makePath request the instance answered NULL, "" when none was. */
const char *lv2_instance_make_path_why(const struct lv2_instance *in);

/* The directory a state save of the instance copies its files to, "" without a state root. */
const char *lv2_instance_saved_dir(const struct lv2_instance *in);

/* Remove a save's copy directory, `<state_root>/lv2-<pid>-<n>.saved`, and everything in it, links removed as links: 0,
 * or -1 with `why` (LV2_CODE_NOT_A_COPY) for any other path, a symbolic link, or no state root. */
int lv2_saved_drop(const char *saved_dir, char why[LV2_CORE_WHY_MAX]);

/** The longest value text property values may have, without the NUL. The patch input's buffer is made to hold it, whatever
 * rsz:minimumSize the port declares.
 * PRE: none (NULL answers 0).
 * POST: LV2_CORE_TEXT_MAX - 1 for a plugin with text properties and a patch input; 0 for one with no patch input. */
uint32_t lv2_plugin_text_limit(const struct lv2_plugin *p);

/* [main] Write text property `j` (the index in plugin->texts): carried to the plugin as a patch:Set at frame 0 of the
 * next block that runs, and again to a handle made by a later activate; a state loaded after it is newer and drops it.
 * 0, or -1 with `why`: LV2_CODE_PATCH_NOT_WRITABLE for no such property, LV2_CODE_PATCH_TOO_LARGE for a value past lv2_plugin_text_limit, LV2_CODE_PATCH_BUSY while the
 * previous write waits for its block. */
int lv2_instance_text_set(struct lv2_instance *in, uint32_t j, const char *value, char why[LV2_CORE_WHY_MAX]);

/* [main] Ask the plugin for text property `j`: a patch:Get naming it at frame 0 of the next block that runs, which a
 * plugin answers with the value it holds (a patch:Set, or an object of its own type with the same patch:property and
 * patch:value). Returns the report count before the ask (lv2_instance_text_reports); a report after it changes the
 * count. Nothing waits here: a host that runs the blocks on another thread waits for the count to move. 0 past the
 * properties. */
uint32_t lv2_instance_text_ask(struct lv2_instance *in, uint32_t j);

/* [main] A count that moves with each value the plugin reports for text property `j`: 0 while it never reported one,
 * odd while a report is being copied. */
uint32_t lv2_instance_text_reports(const struct lv2_instance *in, uint32_t j);

/* [main] Text property `j` as the plugin last reported it (a patch:Set, a patch:Put, or the answer to a patch:Get),
 * else as the host last wrote it, else empty: its length without the NUL, and as much of it as fits `size` (NUL-terminated) in `buf`. */
uint32_t lv2_instance_text_get(const struct lv2_instance *in, uint32_t j, char *buf, uint32_t size);

/* Block until the worker has serviced every pending request (a test pins the schedule with it). */
void lv2_instance_worker_quiesce(struct lv2_instance *in);

/** [main] Wait until the plugin has what the host wrote: every number and text of a property taken by a block, the work
 * that block handed to the worker done, and its answer back with the plugin. A file is the plugin's only then (Sfizz names
 * it once it has loaded it), so a state or preset saved before would name the file of before. Nothing to wait for on an
 * instance that is not active; one that nothing was written to is waited for no longer than the block that runs. A step
 * that needs a block waits for four of the longest and 50 ms, so an instance no block comes to (bypassed, stopped) never
 * holds the caller for the whole time.
 * PRE: none (NULL is a no-op).
 * POST: 0 when the plugin has it all, or when it was asked four times over (a plugin that hands its worker something in
 * every block); -1 when something was still on its way after `timeout_us`, or no block took it. */
int lv2_instance_settle(struct lv2_instance *in, uint32_t timeout_us);

/* Whether the instance runs a worker thread now. */
int lv2_instance_has_worker(const struct lv2_instance *in);

/** [main] The folder the next state saves write into and the next state loads read from, as the host names it (omx-clap-host's
 * state_save <dir> and state_load <dir>); NULL or "" for none. A save abstracts a path under it relative to it, any other
 * stays absolute; a load holds it with the state, and every restore of that state resolves a relative path against it,
 * so a folder moved whole restores the same files (lv2-as-clap-adapter spec §6.5). With none, lilv's own map is used.
 * PRE: none (NULL and "" name no folder).
 * POST: the state folder is `dir`'s real path (`dir` as given when it does not resolve), or none for NULL or "". */
void lv2_core_state_folder_set(const char *dir);

/** [main] The data roots the host declares, `n` of them: `names[i]` the root's name (not empty, no '<', '>' or line break)
 * and `dirs[i]` its absolute directory. A state's save stores a path under a root as the root's token,
 * `<name>/relative/path` (the deepest root that holds it; a path under the state's folder stays relative to the folder);
 * a restore resolves a token against the directory its root names at that time, so a moved data root, or a USB stick
 * mounted under another label, gives the plugin the same file (lv2-as-clap-adapter spec §6.5, owner 2026-12-10). A token
 * of a root not declared is no path the map knows: it is resolved as any relative path, and names no file. 0 clears.
 * PRE: `n` is 0, or `names` and `dirs` each hold `n` entries.
 * POST: 0 and the roots are these; or -1 and the roots unchanged, for a name or directory not as above, or no memory. */
int lv2_core_path_roots_set(uint32_t n, const char *const *names, const char *const *dirs);

/** [main] The instance's state as LV2 Turtle, lilv's own format, malloc'd for the caller to free. NULL before the first
 * activate (there is no handle to read), or when lilv refuses.
 * PRE: none (a NULL `in` answers NULL).
 * POST: a NUL-terminated text the caller frees, or NULL; the instance's held state is unchanged. */
char *lv2_instance_state_save(struct lv2_instance *in);

/** [main] The instance's state as a standard LV2 preset: the file `file` of the bundle `dir`, labelled `label`, and the
 * bundle's manifest.ttl naming it (its other presets kept).
 * PRE: none (a NULL `in`, a `dir` not absolute, a `file` that is empty or holds a '/', an empty `label` answer -1).
 * POST: 0 and the bundle holds the preset; or -1, before the first activate too. The held state is unchanged. */
int lv2_instance_preset_save(struct lv2_instance *in, const char *dir, const char *file, const char *label);

/** [main] What the plugin's own bypass port reads in the presets saved from now on: its control is held at the processing
 * value, the bypass being the host's, so only the host knows it. NAN: the presets do not state it, and a load that
 * follows is told apart from this value (lv2_instance_bypass_stated).
 * PRE: in != NULL.
 * POST: lv2_instance_bypass_stated answers `value` until a state or a preset that states the port is applied. */
void lv2_instance_bypass_state(struct lv2_instance *in, float value);

/** [main] The value the state or the preset applied last stated for the plugin's own bypass port, for the host to follow.
 * PRE: in != NULL.
 * POST: the value; or the one lv2_instance_bypass_state gave since, NAN before both. */
float lv2_instance_bypass_stated(const struct lv2_instance *in);

/** [main] Hold a state, as lv2_instance_state_save wrote it, for the instance: restored after the default state each time
 * the instance is instantiated and at each activate that follows a load, before LV2 activate. The state is held, not
 * applied: lv2_instance_state_take is the call that gives it to an instance that runs. -1 with `why` when the text does
 * not parse; the held state is then unchanged.
 * PRE: none (a NULL `in` or `text` is refused with -1; a NULL `why` is not written).
 * POST: 0 with `why` "": a copy of `text` held with the current state folder, to restore at the next instantiation or
 * activate; -1 with `why` hosting.state.unreadable: the held state unchanged. */
int lv2_instance_state_load(struct lv2_instance *in, const char *text, char why[LV2_CORE_WHY_MAX]);

/** [main] A state restored into the running instance at once, beside the audio role's run(), for a plugin that declares
 * state:threadSafeRestore: its restore() gets the worker's schedule and finishes through it, so the new state reaches
 * the audio a block or two later and no restart is needed. The state is held as a load holds it, for a later
 * instantiation. 0, or -1 with `why` (hosting.state.unreadable) when the plugin does not declare the feature, has no
 * worker, the instance is not active, or the text does not parse: the caller then holds it for the next activate.
 * PRE: none (a NULL `in` or `text` is refused with -1; a NULL `why` is not written).
 * POST: 0 with `why` "": the state applied and held with the current state folder; -1 with `why`
 * hosting.state.unreadable: the held state unchanged. */
int lv2_instance_state_restore_live(struct lv2_instance *in, const char *text, char why[LV2_CORE_WHY_MAX]);

/** [main] A state for the plugin, in the least disturbing way it allows. An instance that runs takes it now, and is neither
 * deactivated nor activated, so a note that sounds goes on: beside run() when the plugin declares
 * state:threadSafeRestore (lv2_instance_state_restore_live), else between two blocks, with every block that comes
 * meanwhile held out (lv2_instance_block_enter) and the worker stopped, for LV2 lets no other function of the instance
 * run beside restore(). The next block then asks the plugin for its properties' values. An instance that does not run
 * holds it for its activate, as lv2_instance_state_load does.
 * PRE: none (a NULL `in` or `text` is refused with -1; a NULL `why` is not written).
 * POST: 0 with `why` "": the state applied, or held for the activate of an instance that does not run; 1 with `why` "":
 * the state held, and the running instance needs an activate to take it (its worker could not start again, or the text
 * did not restore); -1 with `why` hosting.state.unreadable: the held state unchanged. */
int lv2_instance_state_take(struct lv2_instance *in, const char *text, char why[LV2_CORE_WHY_MAX]);

/* The block lengths told to the running plugin through its options:interface since it was made: a shorter block that
 * fits its buffers is told that way instead of a new instantiation. */
uint32_t lv2_instance_options_told(const struct lv2_instance *in);

/** [main] The state of the preset `uri` (a pset:Preset that lv2:appliesTo this plugin), as lv2_instance_state_take gives a
 * state to the plugin.
 * PRE: none (a NULL `in` or `uri` is refused with -1; a NULL `why` is not written).
 * POST: 0 or 1 as lv2_instance_state_take answers, the preset's values taken or held; -1 with `why`, the held state and the
 * plugin's values unchanged: hosting.preset.not-found when the bundle holds no such preset for this plugin, or its file is
 * gone, cannot be read or holds nothing of it (lv2_plugin_preset_text). */
int lv2_instance_preset_load(struct lv2_instance *in, const char *uri, char why[LV2_CORE_WHY_MAX]);

/** [main] The plugin's next preset made ahead of its load (lv2_plugin_preset_ready); the plugin is not touched.
 * PRE: none (a NULL `in` answers 0).
 * POST: 1 when there was one; 0 when there is none left or no more are made ahead, and the next call starts anew. */
int lv2_instance_preset_ready(struct lv2_instance *in);


/*
************************************************************************************************************************
*           END HEADER
************************************************************************************************************************
*/

#endif
