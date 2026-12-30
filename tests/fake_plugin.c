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

/* A .clap holding the port layouts the host refuses and one it accepts:
 *   org.omx-clap-host.test.wide        one main pair, 6 channels each, no port type; process() writes the channels
 *                                      reversed, in[5 - c] to out[c]
 *   org.omx-clap-host.test.sidechain   a stereo main pair and a mono auxiliary input; process() adds that input onto
 *                                      the main output's channel 1
 *   org.omx-clap-host.test.notes       a stereo main pair and a note input
 *   org.omx-clap-host.test.widen       a mono main input and a stereo main output
 *   org.omx-clap-host.test.auxout      a stereo main pair and a stereo auxiliary output; process() writes
 *                                      FAKE_AUX_OUT_LEVEL / k on its channel k, as on every auxiliary output
 *   (any of them, with FAKE_PROCESS_SLEEP set, answers CLAP_PROCESS_SLEEP from process())
 *   org.omx-clap-host.test.zero-port   a stereo main pair and an auxiliary input of 0 channels
 *   org.omx-clap-host.test.too-wide    a stereo main pair and an auxiliary output of 65 channels
 *   org.omx-clap-host.test.two-mains   a stereo main pair and a second stereo output flagged main
 *   org.omx-clap-host.test.many-aux    a stereo main pair and 65 mono auxiliary inputs
 *   org.omx-clap-host.test.aux-wide    a stereo main pair and one auxiliary input of 4 channels; process() copies
 *                                      that input's channel 4 onto the main output's channel 1
 *   org.omx-clap-host.test.aux-max     a stereo main pair, 64 auxiliary inputs and 64 auxiliary outputs of 64
 *                                      channels each; process() copies nothing
 *   org.omx-clap-host.test.mono-stereo a mono main input and a stereo main output; process() writes in[0] to out[0]
 *                                      and -in[0] to out[1]
 *   org.omx-clap-host.test.stereo-mono a stereo main input and a mono main output; process() writes in[0] + in[1]
 *                                      to out[0]
 *   org.omx-clap-host.test.surround    a 5.1 main pair, port type surround, and clap.surround: the map FL FR FC LFE SL
 *                                      SR (0 1 2 3 9 10, not index order) on both, its own mask supported; deactivate
 *                                      calls the host's surround.changed
 *                                      (with FAKE_CHANGED_ON_ACTIVATE set, activate calls it too)
 *   org.omx-clap-host.test.surround-bad the same, the map's last id 25, past CLAP_SURROUND_TSR
 *   org.omx-clap-host.test.surround-short the same, the map five ids long for six channels
 *   org.omx-clap-host.test.surround-plain a 6-channel main pair of port type surround and no clap.surround
 *                                      (with FAKE_SURROUND_PLAIN_CHANNELS set, the pair is that many channels wide)
 *   org.omx-clap-host.test.ambisonic   a first-order main pair, 4 channels of port type ambisonic, and clap.ambisonic:
 *                                      ACN, SN3D, that configuration supported; deactivate calls the host's
 *                                      ambisonic.changed (with FAKE_AMBISONIC_SILENT set, get_config answers false:
 *                                      the plugin states no configuration)
 *   org.omx-clap-host.test.ambisonic-bad the same of 5 channels, no (order+1)²
 *   org.omx-clap-host.test.configs     a mono main input and a stereo main output, and clap.audio-ports-config: config
 *                                      1 that layout, config 2 a stereo main pair; select names the main ports "in 0
 *                                      config <id>", "out 0 config <id>"; process() writes each output half its input;
 *                                      a write of parameter 0 calls the host's audio-ports rescan (NAMES) instead of a
 *                                      restart (103: and once more in the next activate; 104: in every activate), and
 *                                      101 or 102 asks for a restart whose deactivate switches to config 2 (101) or
 *                                      leaves the main input with no channels for good (102) and rescans the list
 *                                      (with FAKE_CONFIGURABLE_TOO set, it offers clap.configurable-audio-ports too,
 *                                      as configurable does; with FAKE_CONFIGS_UNTYPED its configs name no port type;
 *                                      with FAKE_CONFIGS_SIDE each config carries a mono side-chain input beside its
 *                                      main, which select declares; with FAKE_CONFIGS_NO_MAIN_IN config 1 is a
 *                                      source, no main input flagged (its stale mono input fields a host must
 *                                      ignore) and none declared once selected; with FAKE_SWITCH_ON_DEACTIVATE every
 *                                      deactivate switches to config 2 and rescans the list, as 101 does once; with
 *                                      FAKE_CONFIGS_TWIN a config 3, the stereo pair again, and select refuses 2)
 *                                      (with FAKE_CONFIGS_RESCAN set, deactivate changes the list: config 2 leaves
 *                                      it and config 3, a mono main pair, takes its place; it calls the host's
 *                                      audio-ports-config.rescan)
 *   org.omx-clap-host.test.configurable a stereo main pair and clap.configurable-audio-ports: any main of 1 or 2
 *                                      channels each side, mono or stereo or no port type, applied; apply names the main
 *                                      ports "in 0 configured", "out 0 configured" (FAKE_APPLY_FAILS: apply answers
 *                                      false; FAKE_CONFIGURABLE_ANY: any channel count and type can be applied)
 *   org.omx-clap-host.test.surround-refuses a 6-channel surround main pair, the map FL FR FC BC SL SR, and
 *                                      clap.surround whose is_channel_mask_supported answers true for that mask only
 *   org.omx-clap-host.test.passthrough stereo in to stereo out, parameter 0
 *                                      is the latency it reports; a write
 *                                      makes it ask for a restart and
 *                                      announce the change
 * Every plugin reads back three read-only parameters: 1 the calls of activate and 2 the calls of process, which is how a
 * test sees a warm-up, and 3 whether the host it was created in offers the preset-load extension.
 * FAKE_RESCAN_ON_ACTIVATE and FAKE_RESCAN_ON_DEACTIVATE make every plugin call the host's audio-ports rescan from its
 * activate (NAMES) or its deactivate (LIST); FAKE_RESCAN_ON_FIRST_ACTIVATE from its first activate only.
 * FAKE_LAYOUT_DEFAULT is the default parameter 0 declares (64 without it): the same binary with another layout.
 * FAKE_CONTRACT makes every plugin offer org.openmixer.param-contract/1 over its four parameters (0 latency, frames,
 * stepped; the read-only three, no unit, stepped), whole with "good", and with one rule broken otherwise: "fingerprint" (R4, the stated fingerprint is off by one digit), "missing" (R1,
 * no entry for parameter 3), "duplicate" (R1, two entries named activations), "symbol" (R2, a symbol starting with a
 * digit), "step" (R2, a stepped parameter whose step is 2), "info-late" (R1, clap.params answers false for the first
 * parameter read after the fingerprint, once: the host's read back in params order).
 * FAKE_PROPERTIES breaks one rule of the four properties: "same-id" (P1, the last has the first's id), "same-symbol" (P1,
 * the last has the first's symbol), "no-info" (P1, the last answers false), "symbol" (P2, a digit first), "kind" (P3) or
 * "flag" (P3); set at all, each read of a property's info is logged as "<id> property_info <index>" (FAKE_LOG).
 * FAKE_STANDARD makes every plugin describe itself through clap.params alone, twelve writable parameters (0 latency in
 * the module "Main/Timing", 1..11 in "Stats", 5 an enum), for the host to answer param_info and the pages from.
 * FAKE_LOG names a file each instance appends "<id> init", "<id> activate", "<id> process" (its first call only) and
 * "<id> destroy" to, which outlives an instance the host destroyed, and "<id> process off the audio role" once when
 * the host's thread-check says process() runs off it. With FAKE_LOG_RATE set as well, each activate appends
 * "<id> activate_rate <rate>" after its "<id> activate", the sample rate it was activated at.
 * passthrough also has clap.track-info, whose changed appends "<id> track_info <got> <flags> <a,r,g,b> <name>" with what
 * the host's get answered and, told it is on a bus, calls the host's remote_controls.changed; and clap.remote-controls
 * with two pages, a get past them appending "<id> remote_controls.get past the count". A call of either from any thread
 * but the one that ran init appends "<id> wrong thread <what>". */

#include <errno.h>
#include <pthread.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <time.h>
#include <clap/clap.h>
#include <unistd.h>

#include <omx-clap/ext.h>

#define ID_WIDE         "org.omx-clap-host.test.wide"
#define ID_SIDECHAIN    "org.omx-clap-host.test.sidechain"
#define ID_NOTES        "org.omx-clap-host.test.notes"
#define ID_PASSTHROUGH  "org.omx-clap-host.test.passthrough"
#define ID_WIDEN        "org.omx-clap-host.test.widen"
#define ID_AUXOUT       "org.omx-clap-host.test.auxout"
#define ID_ZERO_PORT    "org.omx-clap-host.test.zero-port"
#define ID_TOO_WIDE     "org.omx-clap-host.test.too-wide"
#define ID_TWO_MAINS    "org.omx-clap-host.test.two-mains"
#define ID_MANY_AUX     "org.omx-clap-host.test.many-aux"
#define ID_AUX_WIDE     "org.omx-clap-host.test.aux-wide"
#define ID_AUX_MAX      "org.omx-clap-host.test.aux-max"
#define ID_MONO_STEREO  "org.omx-clap-host.test.mono-stereo"
#define ID_STEREO_MONO  "org.omx-clap-host.test.stereo-mono"
#define ID_SURROUND     "org.omx-clap-host.test.surround"
#define ID_SURROUND_BAD "org.omx-clap-host.test.surround-bad"
#define ID_SURROUND_PLAIN "org.omx-clap-host.test.surround-plain"
#define ID_SURROUND_SHORT "org.omx-clap-host.test.surround-short"
#define ID_AMBISONIC    "org.omx-clap-host.test.ambisonic"
#define ID_AMBISONIC_BAD "org.omx-clap-host.test.ambisonic-bad"
#define ID_CONFIGS      "org.omx-clap-host.test.configs"
#define ID_CONFIGURABLE "org.omx-clap-host.test.configurable"
#define ID_SURROUND_REFUSES "org.omx-clap-host.test.surround-refuses"
#define ID_ABI_BREAKER  "org.omx-clap-host.test.abi-breaker"
#define LATENCY_DEFAULT 64.0
#define LATENCY_MAX     4096.0

typedef struct FAKE_T {
    clap_plugin_t plugin;
    const clap_host_t *host;
    int processing;                     ///< between start_processing and stop_processing
    uint32_t main_channels;
    uint32_t out_channels;
    uint32_t extra_inputs;
    uint32_t extra_outputs;
    uint32_t aux_in_channels;   // the width of every auxiliary input
    uint32_t aux_out_channels;  // the width of every auxiliary output
    uint32_t two_mains;         // the first auxiliary output is flagged main too
    uint32_t says_sleep;        // process() answers CLAP_PROCESS_SLEEP (FAKE_PROCESS_SLEEP)
    uint32_t aux_mix;           // what process() takes of auxiliary input 1 onto main output channel 1: one FAKE_AUX_*
    uint32_t copies_nothing;    // process() leaves every buffer as it is
    uint32_t mix;               // what process() writes of the main pair: one FAKE_MIX_*
    uint32_t type;              // the main pair's port type and the layout extension it offers: one FAKE_TYPE_*
    uint32_t offers;            // the layout extensions it offers: FAKE_OFFERS_* bits
    uint32_t named;             // what set the main ports' layout: 0 the declaration, a config id, or FAKE_CONFIGURED
    uint32_t apply_fails;       // apply_configuration answers false (FAKE_APPLY_FAILS)
    uint32_t configurable_any;  // any channel count and type can be applied (FAKE_CONFIGURABLE_ANY)
    uint32_t configs_untyped;   // the configs name no port type (FAKE_CONFIGS_UNTYPED)
    uint32_t configs_side;      // each config carries a mono side-chain input beside its main (FAKE_CONFIGS_SIDE)
    uint32_t configs_no_main_in;    // config 1 flags no main input (FAKE_CONFIGS_NO_MAIN_IN)
    uint32_t no_input;          // it declares no input port (config 1 selected under FAKE_CONFIGS_NO_MAIN_IN)
    uint32_t rescan_on_activate;    // activate calls the host's audio-ports rescan (FAKE_RESCAN_ON_ACTIVATE; 2, its first
                                    // activate only: FAKE_RESCAN_ON_FIRST_ACTIVATE)
    uint32_t rescan_on_deactivate;  // deactivate calls it (FAKE_RESCAN_ON_DEACTIVATE)
    uint32_t switch_on_deactivate;  // configs: the next deactivate switches to config 2 by itself and says so (101)
    uint32_t switch_always;     // configs: every deactivate does (FAKE_SWITCH_ON_DEACTIVATE)
    uint32_t configs_rescan;    // configs: deactivate changes the configuration list and says so (FAKE_CONFIGS_RESCAN)
    uint32_t configs_moved;     // configs: the list changed: config 2 is gone, config 3 (a mono pair) is in its place
    uint32_t configs_twin;      // configs: a config 3 like 2, and select refuses 2 (FAKE_CONFIGS_TWIN)
    uint32_t input_lost;        // configs: 2 its main input declares no channels from the next deactivate on (102), 1 since
    uint32_t names_on_activate; // configs: the next activate renames its ports (103), or every activate does (104)
    const clap_host_thread_check_t *thread_check;  // the host's, read at init
    int logged_off_role;        // process() ran off the audio role once and said so
    uint32_t note_inputs;
    uint32_t latency;
    double latency_param;
    uint32_t activations;
    uint32_t info_refusals;     // the next calls of params.get_info that answer false (FAKE_CONTRACT info-late)
    uint32_t process_calls;
    uint32_t host_preset_load;
    int logged_process;
    pthread_t init_thread;
    int props_granted;          // the host's clap.event-registry answered org.openmixer.properties at init
    uint16_t props_space;       // the space it answered
    char props[4][OMX_CLAP_PROPERTY_VALUE_MAX];  // the passthrough's property values, by index (FAKE_PROPS)
} fake_t;

static const char *const g_features[] = { CLAP_PLUGIN_FEATURE_AUDIO_EFFECT, NULL };

#define DESCRIPTOR(name, plugin_id) \
    { CLAP_VERSION_INIT, plugin_id, name, "omx-clap-host", "", "", "", "0", name, g_features }

static const clap_plugin_descriptor_t g_descriptors[] = {
    DESCRIPTOR("wide", ID_WIDE),
    DESCRIPTOR("sidechain", ID_SIDECHAIN),
    DESCRIPTOR("notes", ID_NOTES),
    DESCRIPTOR("passthrough", ID_PASSTHROUGH),
    DESCRIPTOR("widen", ID_WIDEN),
    DESCRIPTOR("auxout", ID_AUXOUT),
    DESCRIPTOR("zero-port", ID_ZERO_PORT),
    DESCRIPTOR("too-wide", ID_TOO_WIDE),
    DESCRIPTOR("two-mains", ID_TWO_MAINS),
    DESCRIPTOR("many-aux", ID_MANY_AUX),
    DESCRIPTOR("aux-wide", ID_AUX_WIDE),
    DESCRIPTOR("aux-max", ID_AUX_MAX),
    DESCRIPTOR("mono-stereo", ID_MONO_STEREO),
    DESCRIPTOR("stereo-mono", ID_STEREO_MONO),
    DESCRIPTOR("surround", ID_SURROUND),
    DESCRIPTOR("surround-bad", ID_SURROUND_BAD),
    DESCRIPTOR("surround-plain", ID_SURROUND_PLAIN),
    DESCRIPTOR("surround-short", ID_SURROUND_SHORT),
    DESCRIPTOR("ambisonic", ID_AMBISONIC),
    DESCRIPTOR("ambisonic-bad", ID_AMBISONIC_BAD),
    DESCRIPTOR("configs", ID_CONFIGS),
    DESCRIPTOR("configurable", ID_CONFIGURABLE),
    DESCRIPTOR("surround-refuses", ID_SURROUND_REFUSES),
    DESCRIPTOR("abi-breaker", ID_ABI_BREAKER),
};

/* what process() writes of the main pair: each output channel a copy of its input (the last one past them), the mono
 * input to the left and its negation to the right, the sum of the stereo input to the one output, the channels
 * reversed (the last input to the first output), or each output channel half its input (the first one past them) */
enum { FAKE_MIX_COPY, FAKE_MIX_NEGATE_RIGHT, FAKE_MIX_SUM, FAKE_MIX_REVERSE, FAKE_MIX_HALF };

/* the main pair's port type: mono or stereo by its width (none past two); surround with clap.surround, its map the
 * 5.1 one, one naming id 25 or one id short; surround with no extension; ambisonic with clap.ambisonic; surround with
 * clap.surround, its map the 6.0 one, refusing every other mask */
enum { FAKE_TYPE_BY_WIDTH, FAKE_TYPE_SURROUND, FAKE_TYPE_SURROUND_BAD, FAKE_TYPE_SURROUND_SHORT, FAKE_TYPE_SURROUND_PLAIN,
       FAKE_TYPE_AMBISONIC, FAKE_TYPE_SURROUND_REFUSES };

/* the layout extensions a fake offers: clap.audio-ports-config, clap.configurable-audio-ports */
#define FAKE_OFFERS_CONFIGS         1u
#define FAKE_OFFERS_CONFIGURABLE    2u
/* what process() takes of the first auxiliary input onto the main output's channel 1 */
#define FAKE_AUX_COPY_FOURTH        1u  // its channel 4, copied over
#define FAKE_AUX_ADD_FIRST          2u  // its channel 1, added
/* what process() writes on channel k of every auxiliary output: this over k */
#define FAKE_AUX_OUT_LEVEL          0.125f
/* `named` once apply_configuration set the layout */
#define FAKE_CONFIGURED             100u

/* each descriptor's ports, in the descriptors' order: the main input and output widths, the auxiliary inputs and
 * outputs and their widths, a second main output, what process() does beyond the main pair, how it writes that pair,
 * the pair's port type and the layout extensions it offers */
static const struct FAKE_LAYOUT_T {
    uint32_t main_in, main_out, aux_inputs, aux_in_channels, aux_outputs, aux_out_channels, two_mains, aux_mix, copies_nothing, mix, type,
             offers;
} g_layouts[] = {
    { 6, 6, 0, 0, 0, 0, 0, 0, 0, FAKE_MIX_REVERSE, 0, 0 },  // wide
    { 2, 2, 1, 1, 0, 0, 0, FAKE_AUX_ADD_FIRST, 0, 0, 0, 0 },      // sidechain
    { 2, 2, 0, 0, 0, 0, 0, 0, 0, 0, 0, 0 },      // notes
    { 2, 2, 0, 0, 0, 0, 0, 0, 0, 0, 0, 0 },      // passthrough
    { 1, 2, 0, 0, 0, 0, 0, 0, 0, 0, 0, 0 },      // widen
    { 2, 2, 0, 0, 1, 2, 0, 0, 0, 0, 0, 0 },      // auxout
    { 2, 2, 1, 0, 0, 0, 0, 0, 0, 0, 0, 0 },      // zero-port
    { 2, 2, 0, 0, 1, 65, 0, 0, 0, 0, 0, 0 },     // too-wide
    { 2, 2, 0, 0, 1, 2, 1, 0, 0, 0, 0, 0 },      // two-mains
    { 2, 2, 65, 1, 0, 0, 0, 0, 0, 0, 0, 0 },     // many-aux
    { 2, 2, 1, 4, 0, 0, 0, FAKE_AUX_COPY_FOURTH, 0, 0, 0, 0 },    // aux-wide
    { 2, 2, 64, 64, 64, 64, 0, 0, 1, 0, 0, 0 },  // aux-max
    { 1, 2, 0, 0, 0, 0, 0, 0, 0, FAKE_MIX_NEGATE_RIGHT, 0, 0 },  // mono-stereo
    { 2, 1, 0, 0, 0, 0, 0, 0, 0, FAKE_MIX_SUM, 0, 0 },           // stereo-mono
    { 6, 6, 0, 0, 0, 0, 0, 0, 0, 0, FAKE_TYPE_SURROUND, 0 },        // surround
    { 6, 6, 0, 0, 0, 0, 0, 0, 0, 0, FAKE_TYPE_SURROUND_BAD, 0 },    // surround-bad
    { 6, 6, 0, 0, 0, 0, 0, 0, 0, 0, FAKE_TYPE_SURROUND_PLAIN, 0 },  // surround-plain
    { 6, 6, 0, 0, 0, 0, 0, 0, 0, 0, FAKE_TYPE_SURROUND_SHORT, 0 },  // surround-short
    { 4, 4, 0, 0, 0, 0, 0, 0, 0, 0, FAKE_TYPE_AMBISONIC, 0 },       // ambisonic
    { 5, 5, 0, 0, 0, 0, 0, 0, 0, 0, FAKE_TYPE_AMBISONIC, 0 },       // ambisonic-bad
    { 1, 2, 0, 0, 0, 0, 0, 0, 0, FAKE_MIX_HALF, 0, FAKE_OFFERS_CONFIGS },  // configs
    { 2, 2, 0, 0, 0, 0, 0, 0, 0, 0, 0, FAKE_OFFERS_CONFIGURABLE },  // configurable
    { 6, 6, 0, 0, 0, 0, 0, 0, 0, 0, FAKE_TYPE_SURROUND_REFUSES, 0 },  // surround-refuses
    { 2, 2, 0, 0, 0, 0, 0, 0, 0, 0, 0, 0 },      // abi-breaker: the passthrough's
};

#define DESCRIPTOR_COUNT (sizeof(g_descriptors) / sizeof(g_descriptors[0]))
_Static_assert(sizeof(g_layouts) / sizeof(g_layouts[0]) == DESCRIPTOR_COUNT, "a layout per descriptor");

static void fake_log(const clap_plugin_t *plugin, const char *what)
{
    const char *path = getenv("FAKE_LOG");
    FILE *f;

    if (!path || !(f = fopen(path, "a")))
        return;
    fprintf(f, "%s %s\n", plugin->desc->id, what);
    fclose(f);
}

static double layout_default(void)
{
    const char *value = getenv("FAKE_LAYOUT_DEFAULT");

    return value && *value ? atof(value) : LATENCY_DEFAULT;
}

static void main_thread_only(const clap_plugin_t *plugin, const char *what);

static uint32_t audio_ports_count(const clap_plugin_t *plugin, bool is_input)
{
    const fake_t *fake = plugin->plugin_data;
    if (is_input && fake->no_input)
        return 0;
    return 1 + (is_input ? fake->extra_inputs : fake->extra_outputs);
}

static bool audio_ports_get(const clap_plugin_t *plugin, uint32_t index, bool is_input, clap_audio_port_info_t *info)
{
    const fake_t *fake = plugin->plugin_data;

    if (index >= audio_ports_count(plugin, is_input))
        return false;
    memset(info, 0, sizeof(*info));
    info->id = index;
    if (index == 0 && fake->named == FAKE_CONFIGURED)
        snprintf(info->name, sizeof(info->name), "%s 0 configured", is_input ? "in" : "out");
    else if (index == 0 && fake->named)
        snprintf(info->name, sizeof(info->name), "%s 0 config %u", is_input ? "in" : "out", fake->named);
    else
        snprintf(info->name, sizeof(info->name), "%s %u", is_input ? "in" : "out", index);
    info->flags = index == 0 || (index == 1 && !is_input && fake->two_mains) ? CLAP_AUDIO_PORT_IS_MAIN : 0;
    info->channel_count = index == 0 ? (is_input ? fake->main_channels : fake->out_channels) : (is_input ? fake->aux_in_channels : fake->aux_out_channels);
    if (index == 0 && is_input && fake->input_lost == 1)
        info->channel_count = 0;
    info->port_type = info->channel_count == 2 ? CLAP_PORT_STEREO : (info->channel_count == 1 ? CLAP_PORT_MONO : NULL);
    if (index == 0 && fake->type != FAKE_TYPE_BY_WIDTH)
        info->port_type = fake->type == FAKE_TYPE_AMBISONIC ? CLAP_PORT_AMBISONIC : CLAP_PORT_SURROUND;
    info->in_place_pair = CLAP_INVALID_ID;
    return true;
}

static const clap_plugin_audio_ports_t g_audio_ports = { audio_ports_count, audio_ports_get };

/* the 5.1 map of both main ports, its surrounds at the sides so it is not index order; surround-bad names id 25 for its
 * last channel */
static const uint8_t g_five_one[6] = { CLAP_SURROUND_FL, CLAP_SURROUND_FR, CLAP_SURROUND_FC, CLAP_SURROUND_LFE, CLAP_SURROUND_SL,
                                       CLAP_SURROUND_SR };
#define FIVE_ONE_MASK ((1u << CLAP_SURROUND_FL) | (1u << CLAP_SURROUND_FR) | (1u << CLAP_SURROUND_FC) | (1u << CLAP_SURROUND_LFE) \
                       | (1u << CLAP_SURROUND_SL) | (1u << CLAP_SURROUND_SR))

/* surround-refuses' own map, 6.0: a back centre where the 5.1 one has its LFE */
static const uint8_t g_six_zero[6] = { CLAP_SURROUND_FL, CLAP_SURROUND_FR, CLAP_SURROUND_FC, CLAP_SURROUND_BC, CLAP_SURROUND_SL,
                                       CLAP_SURROUND_SR };
#define SIX_ZERO_MASK ((1u << CLAP_SURROUND_FL) | (1u << CLAP_SURROUND_FR) | (1u << CLAP_SURROUND_FC) | (1u << CLAP_SURROUND_BC) \
                       | (1u << CLAP_SURROUND_SL) | (1u << CLAP_SURROUND_SR))

static bool surround_is_channel_mask_supported(const clap_plugin_t *plugin, uint64_t channel_mask)
{
    const fake_t *fake = plugin->plugin_data;

    main_thread_only(plugin, "surround.is_channel_mask_supported");
    return channel_mask == (fake->type == FAKE_TYPE_SURROUND_REFUSES ? SIX_ZERO_MASK : FIVE_ONE_MASK);
}

static uint32_t surround_get_channel_map(const clap_plugin_t *plugin, bool is_input, uint32_t port_index, uint8_t *channel_map,
                                         uint32_t channel_map_capacity)
{
    const fake_t *fake = plugin->plugin_data;
    uint32_t c;

    (void)is_input;
    main_thread_only(plugin, "surround.get_channel_map");
    if (port_index != 0)
        return 0;
    for (c = 0; c < 6 && c < channel_map_capacity; c++)
        channel_map[c] = fake->type == FAKE_TYPE_SURROUND_REFUSES ? g_six_zero[c] : g_five_one[c];
    if (fake->type == FAKE_TYPE_SURROUND_BAD && c == 6)
        channel_map[5] = 25;
    return fake->type == FAKE_TYPE_SURROUND_SHORT && c == 6 ? 5 : c;
}

static const clap_plugin_surround_t g_surround = { surround_is_channel_mask_supported, surround_get_channel_map };

static bool ambisonic_is_config_supported(const clap_plugin_t *plugin, const clap_ambisonic_config_t *config)
{
    (void)plugin;
    return config->ordering == CLAP_AMBISONIC_ORDERING_ACN && config->normalization == CLAP_AMBISONIC_NORMALIZATION_SN3D;
}

static bool ambisonic_get_config(const clap_plugin_t *plugin, bool is_input, uint32_t port_index, clap_ambisonic_config_t *config)
{
    (void)is_input;
    main_thread_only(plugin, "ambisonic.get_config");
    if (port_index != 0 || getenv("FAKE_AMBISONIC_SILENT"))
        return false;
    config->ordering = CLAP_AMBISONIC_ORDERING_ACN;
    config->normalization = CLAP_AMBISONIC_NORMALIZATION_SN3D;
    return true;
}

static const clap_plugin_ambisonic_t g_ambisonic = { ambisonic_is_config_supported, ambisonic_get_config };

/* configs' two configurations: 1 a mono main input and a stereo main output, 2 a stereo main pair */
static uint32_t configs_count(const clap_plugin_t *plugin)
{
    main_thread_only(plugin, "audio_ports_config.count");
    return ((const fake_t *)plugin->plugin_data)->configs_twin ? 3 : 2;    // moved: still 2, ids 1 and 3
}

static bool configs_get(const clap_plugin_t *plugin, uint32_t index, clap_audio_ports_config_t *config)
{
    const uint32_t twin = index == 2 && ((const fake_t *)plugin->plugin_data)->configs_twin;
    const uint32_t moved = index == 1 && ((const fake_t *)plugin->plugin_data)->configs_moved;

    main_thread_only(plugin, "audio_ports_config.get");
    if (index > 1 && !twin)
        return false;
    memset(config, 0, sizeof(*config));
    config->id = index + 1;
    snprintf(config->name, sizeof(config->name), index == 0 ? "mono to stereo" : twin ? "stereo again" : moved ? "mono pair" : "stereo");
    if (moved)
    {
        // the list after the change: in config 2's place, config 3, a mono main pair
        config->id = 3;
        config->input_port_count = 1;
        config->output_port_count = 1;
        config->has_main_input = true;
        config->main_input_channel_count = 1;
        config->main_input_port_type = CLAP_PORT_MONO;
        config->has_main_output = true;
        config->main_output_channel_count = 1;
        config->main_output_port_type = CLAP_PORT_MONO;
        return true;
    }
    if (twin)
        index = 1;  // the stereo pair's ports
    config->input_port_count = ((const fake_t *)plugin->plugin_data)->configs_side ? 2 : 1;
    config->output_port_count = 1;
    config->has_main_input = true;
    config->main_input_channel_count = index == 0 ? 1 : 2;
    config->main_input_port_type = index == 0 ? CLAP_PORT_MONO : CLAP_PORT_STEREO;
    config->has_main_output = true;
    config->main_output_channel_count = 2;
    config->main_output_port_type = CLAP_PORT_STEREO;
    if (index == 0 && ((const fake_t *)plugin->plugin_data)->configs_no_main_in)
    {
        // a source: no main input, the input fields left as they were, which a host reads only under has_main_input
        config->input_port_count = 0;
        config->has_main_input = false;
    }
    if (((const fake_t *)plugin->plugin_data)->configs_untyped)
    {
        config->main_input_port_type = NULL;
        config->main_output_port_type = NULL;
    }
    return true;
}

static bool configs_select(const clap_plugin_t *plugin, clap_id config_id)
{
    fake_t *fake = plugin->plugin_data;
    char line[32];

    main_thread_only(plugin, "audio_ports_config.select");
    if ((config_id != 1 && config_id != 2 && !(config_id == 3 && (fake->configs_twin || fake->configs_moved)))
        || (config_id == 2 && (fake->configs_twin || fake->configs_moved)))
        return false;
    fake->main_channels = config_id == 1 ? 1 : fake->configs_moved && config_id == 3 ? 1 : 2;
    fake->out_channels = fake->configs_moved && config_id == 3 ? 1 : 2;
    if (fake->configs_side)
    {
        fake->extra_inputs = 1;
        fake->aux_in_channels = 1;
    }
    fake->named = config_id;
    fake->no_input = fake->configs_no_main_in && config_id == 1;
    snprintf(line, sizeof(line), "select %u", config_id);
    fake_log(plugin, line);
    return true;
}

static const clap_plugin_audio_ports_config_t g_configs = { configs_count, configs_get, configs_select };

/* configurable takes a main port of 1 or 2 channels each side, mono, stereo or no port type (with FAKE_CONFIGURABLE_ANY,
 * any width and type); nothing but the main ports */
static bool configurable_can_apply(const clap_plugin_t *plugin, const clap_audio_port_configuration_request_t *requests, uint32_t count)
{
    const fake_t *fake = plugin->plugin_data;
    uint32_t i;

    main_thread_only(plugin, "configurable_audio_ports.can_apply_configuration");
    for (i = 0; i < count; i++)
    {
        const clap_audio_port_configuration_request_t *r = &requests[i];

        if (r->port_index != 0)
            return false;
        if (fake->configurable_any)
            continue;
        if (r->channel_count < 1 || r->channel_count > 2)
            return false;
        if (r->port_type && strcmp(r->port_type, r->channel_count == 1 ? CLAP_PORT_MONO : CLAP_PORT_STEREO) != 0)
            return false;
    }
    return true;
}

static bool configurable_apply(const clap_plugin_t *plugin, const clap_audio_port_configuration_request_t *requests, uint32_t count)
{
    fake_t *fake = plugin->plugin_data;
    uint32_t i;

    main_thread_only(plugin, "configurable_audio_ports.apply_configuration");
    if (fake->apply_fails || !configurable_can_apply(plugin, requests, count))
        return false;
    for (i = 0; i < count; i++)
    {
        if (requests[i].is_input)
            fake->main_channels = requests[i].channel_count;
        else
            fake->out_channels = requests[i].channel_count;
    }
    fake->named = FAKE_CONFIGURED;
    fake_log(plugin, "apply");
    return true;
}

static const clap_plugin_configurable_audio_ports_t g_configurable = { configurable_can_apply, configurable_apply };

static uint32_t note_ports_count(const clap_plugin_t *plugin, bool is_input)
{
    const fake_t *fake = plugin->plugin_data;
    return is_input ? fake->note_inputs : 0;
}

static bool note_ports_get(const clap_plugin_t *plugin, uint32_t index, bool is_input, clap_note_port_info_t *info)
{
    if (index >= note_ports_count(plugin, is_input))
        return false;
    memset(info, 0, sizeof(*info));
    info->id = index;
    info->supported_dialects = CLAP_NOTE_DIALECT_CLAP;
    info->preferred_dialect = CLAP_NOTE_DIALECT_CLAP;
    strcpy(info->name, "notes");
    return true;
}

static const clap_plugin_note_ports_t g_note_ports = { note_ports_count, note_ports_get };

/* FAKE_STANDARD: a plugin that says what it has through clap.params alone - twelve writable parameters, the first in
 * module "Main/Timing", the other eleven in "Stats" (4 continuous, 5 an enum), none of them in the contract */
static int standard_set(void)
{
    return getenv("FAKE_STANDARD") != NULL;
}

/* FAKE_ABI_BREAK=<call>: that plugin call returns with callee-saved registers changed, every time it is made, as
 * abi-breaker's process does on its third block: params.count, params.get_info, contract.version, contract.get,
 * entry.init, entry.get_factory or factory.create_plugin. Each is an assembly stub around its C body, read on every call
 * so a test may arm it after the instance is open; with the variable unset or naming another call the stub changes
 * nothing. */
__attribute__((used, visibility("hidden"))) int fake_abi_named;

static void abi_named_arm(const char *call)
{
    const char *named = getenv("FAKE_ABI_BREAK");

    fake_abi_named = named && !strcmp(named, call);
}

#if defined(__aarch64__)
/* hint #34 is `bti c`: built with -mbranch-protection the file is mapped guarded, and there a call through a pointer that
 * lands on anything else is SIGILL (an arm64 of v8.5 or later, and qemu); older ones take it for a nop */
#define FAKE_ABI_STUB(fn) \
    __asm__(".text\n.p2align 2\n.hidden " #fn "\n.globl " #fn "\n" #fn ":\n" \
            " hint #34\n stp x29, x30, [sp, #-16]!\n mov x29, sp\n bl " #fn "_c\n ldp x29, x30, [sp], #16\n" \
            " adrp x9, fake_abi_named\n ldr w9, [x9, :lo12:fake_abi_named]\n cbz w9, 1f\n" \
            " mov x10, #0x7ead\n mov x19, x10\n fmov d15, x10\n" \
            "1: ret\n")
#elif defined(__x86_64__)
#define FAKE_ABI_STUB(fn) \
    __asm__(".text\n.p2align 4\n.hidden " #fn "\n.globl " #fn "\n" #fn ":\n" \
            " subq $8, %rsp\n call " #fn "_c\n addq $8, %rsp\n" \
            " cmpl $0, fake_abi_named(%rip)\n je 1f\n" \
            " movq $0x7ead, %rbx\n movq $0x7ead, %r15\n" \
            "1: ret\n")
#endif

static uint32_t params_count(const clap_plugin_t *plugin)
{
    (void)plugin;
    return standard_set() ? 12 : 4;
}

static bool params_get_info(const clap_plugin_t *plugin, uint32_t index, clap_param_info_t *info)
{
    fake_t *fake = plugin->plugin_data;

    if (fake->info_refusals)
    {
        fake->info_refusals--;
        return false;
    }
    if (index > (standard_set() ? 11u : 3u))
        return false;
    memset(info, 0, sizeof(*info));
    info->id = index;
    if (standard_set())
    {
        info->flags = index < 4 ? CLAP_PARAM_IS_STEPPED : index == 5 ? CLAP_PARAM_IS_STEPPED | CLAP_PARAM_IS_ENUM : 0;
        info->min_value = 0.0;
        info->max_value = index == 0 ? LATENCY_MAX : index < 4 ? 1e9 : 1.0;
        info->default_value = index == 0 ? layout_default() : index < 4 ? 0.0 : 0.5;
        snprintf(info->name, sizeof(info->name), index == 0 ? "latency" : "standard %u", index);
        strcpy(info->module, index == 0 ? "Main/Timing" : "Stats");
        return true;
    }
    info->flags = CLAP_PARAM_IS_STEPPED | (index ? CLAP_PARAM_IS_READONLY : 0);
    info->min_value = 0.0;
    info->max_value = index ? 1e9 : LATENCY_MAX;
    info->default_value = index ? 0.0 : layout_default();
    strcpy(info->name, index == 0 ? "latency" : (index == 1 ? "activations" : (index == 2 ? "process calls" : "host preset-load")));
    return true;
}

static bool params_get_value(const clap_plugin_t *plugin, clap_id id, double *value)
{
    const fake_t *fake = plugin->plugin_data;
    if (id > 3)
    {
        *value = 0.0;
        return standard_set() && id < 12;
    }
    *value = id == 0 ? fake->latency_param : (id == 1 ? fake->activations : (id == 2 ? fake->process_calls : fake->host_preset_load));
    return true;
}

static bool params_value_to_text(const clap_plugin_t *plugin, clap_id id, double value, char *out, uint32_t size)
{
    (void)plugin;
    if (id != 0)
        return false;
    snprintf(out, size, "%.0f", value);
    return true;
}

static bool params_text_to_value(const clap_plugin_t *plugin, clap_id id, const char *text, double *value)
{
    (void)plugin;
    if (id != 0)
        return false;
    *value = atof(text);
    return true;
}

/* org.openmixer.properties/1 on the passthrough, for host_verbs_check: file (a path), label (text), token (written
 * only) and readonly (read only), ids 9001 to 9004; a set keeps its value, as a plugin's own property would */
static const struct
{
    clap_id id;
    const char *symbol;
    uint32_t kind, flags;
} FAKE_PROPS[4] = {
    { 9001, "file", OMX_CLAP_PROPERTY_PATH, OMX_CLAP_PROPERTY_IS_WRITABLE | OMX_CLAP_PROPERTY_IS_READABLE },
    { 9002, "label", OMX_CLAP_PROPERTY_STRING, OMX_CLAP_PROPERTY_IS_WRITABLE | OMX_CLAP_PROPERTY_IS_READABLE },
    { 9003, "token", OMX_CLAP_PROPERTY_STRING, OMX_CLAP_PROPERTY_IS_WRITABLE },
    { 9004, "readonly", OMX_CLAP_PROPERTY_STRING, OMX_CLAP_PROPERTY_IS_READABLE },
};

static void take_property(fake_t *fake, const omx_clap_event_property_t *e)
{
    uint32_t k;

    if (e->header.size != sizeof(*e) || !e->value || !e->size || e->size > OMX_CLAP_PROPERTY_VALUE_MAX || e->value[e->size - 1] != '\0')
        return;
    for (k = 0; k < 4; k++)
        if (FAKE_PROPS[k].id == e->property_id)
            memcpy(fake->props[k], e->value, e->size);
}

static void take_events(fake_t *fake, const clap_input_events_t *in)
{
    uint32_t i, n = in->size(in);

    for (i = 0; i < n; i++)
    {
        const clap_event_header_t *header = in->get(in, i);
        if (fake->props_granted && header->space_id == fake->props_space && header->type == OMX_CLAP_EVENT_PROPERTY_SET)
        {
            take_property(fake, (const omx_clap_event_property_t *)header);
            continue;
        }
        if (header->space_id == CLAP_CORE_EVENT_SPACE_ID && header->type == CLAP_EVENT_PARAM_VALUE)
        {
            const clap_event_param_value_t *event = (const clap_event_param_value_t *)header;
            if (event->param_id == 0)
            {
                fake->latency_param = event->value;
                fake->host->request_callback(fake->host);
            }
        }
    }
}

static void params_flush(const clap_plugin_t *plugin, const clap_input_events_t *in, const clap_output_events_t *out)
{
    (void)out;
    take_events(plugin->plugin_data, in);
}

__attribute__((used, visibility("hidden"))) uint32_t fake_abi_params_count_c(const clap_plugin_t *plugin);
__attribute__((used, visibility("hidden"))) bool fake_abi_params_get_info_c(const clap_plugin_t *plugin, uint32_t index,
                                                                            clap_param_info_t *info);
uint32_t fake_abi_params_count(const clap_plugin_t *plugin);
bool fake_abi_params_get_info(const clap_plugin_t *plugin, uint32_t index, clap_param_info_t *info);
FAKE_ABI_STUB(fake_abi_params_count);
FAKE_ABI_STUB(fake_abi_params_get_info);

uint32_t fake_abi_params_count_c(const clap_plugin_t *plugin)
{
    const uint32_t count = params_count(plugin);

    abi_named_arm("params.count");
    return count;
}

bool fake_abi_params_get_info_c(const clap_plugin_t *plugin, uint32_t index, clap_param_info_t *info)
{
    const bool ok = params_get_info(plugin, index, info);

    abi_named_arm("params.get_info");
    return ok;
}

static const clap_plugin_params_t g_params = {
    fake_abi_params_count, fake_abi_params_get_info, params_get_value, params_value_to_text, params_text_to_value, params_flush
};

/* org.openmixer.param-contract/1 over the four parameters: its fingerprint is node's SHA-256 of the canonical
 * serialisation (tests/param_contract_test.c names the lines), an oracle the host's own computation is held to */
#define CONTRACT_FINGERPRINT "e89aa4a2d94c1b011532ca7f054c182a34b8b13004e017fed2c231b3167a0dc5"

static const char *contract_arm(void)
{
    const char *arm = getenv("FAKE_CONTRACT");

    return arm ? arm : "";
}

static uint32_t contract_version(const clap_plugin_t *plugin)
{
    (void)plugin;
    return 1;
}

static const char *contract_fingerprint(const clap_plugin_t *plugin)
{
    fake_t *fake = plugin->plugin_data;

    // info-late: the parameter read after the fingerprint has no info, once
    if (!strcmp(contract_arm(), "info-late"))
        fake->info_refusals = 1;
    return !strcmp(contract_arm(), "fingerprint") ? "f89aa4a2d94c1b011532ca7f054c182a34b8b13004e017fed2c231b3167a0dc5"
                                                  : CONTRACT_FINGERPRINT;
}

static bool contract_get(const clap_plugin_t *plugin, clap_id id, omx_clap_param_contract_entry_t *entry)
{
    static const char *const symbols[] = { "latency", "activations", "process_calls", "host_preset_load" };
    const char *arm = contract_arm();

    (void)plugin;
    if (id > 3 || (id == 3 && !strcmp(arm, "missing")))
        return false;
    memset(entry, 0, sizeof(*entry));
    entry->param_id = id;
    snprintf(entry->symbol, sizeof(entry->symbol), "%s", symbols[id]);
    if (id == 2 && !strcmp(arm, "duplicate"))
        snprintf(entry->symbol, sizeof(entry->symbol), "activations");
    if (id == 2 && !strcmp(arm, "symbol"))
        snprintf(entry->symbol, sizeof(entry->symbol), "2process_calls");
    entry->unit = id == 0 ? 6 : 0;  // frame, none
    entry->scale = 2;  // stepped
    entry->step = id == 1 && !strcmp(arm, "step") ? 2.0 : 1.0;
    return true;
}

__attribute__((used, visibility("hidden"))) uint32_t fake_abi_contract_version_c(const clap_plugin_t *plugin);
__attribute__((used, visibility("hidden"))) bool fake_abi_contract_get_c(const clap_plugin_t *plugin, clap_id id,
                                                                         omx_clap_param_contract_entry_t *entry);
uint32_t fake_abi_contract_version(const clap_plugin_t *plugin);
bool fake_abi_contract_get(const clap_plugin_t *plugin, clap_id id, omx_clap_param_contract_entry_t *entry);
FAKE_ABI_STUB(fake_abi_contract_version);
FAKE_ABI_STUB(fake_abi_contract_get);

uint32_t fake_abi_contract_version_c(const clap_plugin_t *plugin)
{
    const uint32_t version = contract_version(plugin);

    abi_named_arm("contract.version");
    return version;
}

bool fake_abi_contract_get_c(const clap_plugin_t *plugin, clap_id id, omx_clap_param_contract_entry_t *entry)
{
    const bool ok = contract_get(plugin, id, entry);

    abi_named_arm("contract.get");
    return ok;
}

static const omx_clap_plugin_param_contract_ext_t g_contract = {
    fake_abi_contract_version, contract_fingerprint, fake_abi_contract_get
};

static uint32_t latency_get(const clap_plugin_t *plugin)
{
    const fake_t *fake = plugin->plugin_data;
    return fake->latency;
}

static const clap_plugin_latency_t g_latency = { latency_get };

static bool plugin_init(const clap_plugin_t *plugin)
{
    fake_t *fake = plugin->plugin_data;

    const char *ask = getenv("FAKE_ASK_EXTENSION");

    fake->init_thread = pthread_self();
    fake->thread_check = fake->host->get_extension(fake->host, CLAP_EXT_THREAD_CHECK);
    {
        const clap_host_event_registry_t *registry = fake->host->get_extension(fake->host, CLAP_EXT_EVENT_REGISTRY);
        uint16_t space = UINT16_MAX;

        fake->props_granted = registry && registry->query && registry->query(fake->host, OMX_CLAP_EVENT_SPACE_PROPERTIES, &space);
        fake->props_space = space;
        snprintf(fake->props[3], sizeof(fake->props[3]), "fixed");
    }
    fake_log(plugin, "init");
    // FAKE_AS_QT=1: the plugin dies as a Qt-linked one does when it makes its QApplication with no platform that can
    // open (synthv1: "Could not load the Qt platform plugin xcb", SIGABRT): no QT_QPA_PLATFORM and no display
    if (getenv("FAKE_AS_QT") && !getenv("QT_QPA_PLATFORM") && !getenv("DISPLAY") && !getenv("WAYLAND_DISPLAY"))
    {
        fprintf(stderr, "qt.qpa.plugin: Could not load the Qt platform plugin \"xcb\" (the fake, as Qt)\n");
        abort();
    }
    if (getenv("FAKE_AS_QT"))
        fake_log(plugin, getenv("QT_QPA_PLATFORM") ? getenv("QT_QPA_PLATFORM") : "qt-platform-default");
    // FAKE_ASK_EXTENSION=<id>: the plugin asks the host for that extension twice, as a plugin polling it would
    if (ask)
    {
        fake->host->get_extension(fake->host, ask);
        fake->host->get_extension(fake->host, ask);
    }
    return true;
}

static void main_thread_only(const clap_plugin_t *plugin, const char *what)
{
    const fake_t *fake = plugin->plugin_data;
    char line[64];

    if (pthread_equal(pthread_self(), fake->init_thread))
        return;
    snprintf(line, sizeof(line), "wrong thread %s", what);
    fake_log(plugin, line);
}

static void track_info_changed(const clap_plugin_t *plugin)
{
    const fake_t *fake = plugin->plugin_data;
    const clap_host_track_info_t *host_track = fake->host->get_extension(fake->host, CLAP_EXT_TRACK_INFO);
    const clap_host_remote_controls_t *host_remote = fake->host->get_extension(fake->host, CLAP_EXT_REMOTE_CONTROLS);
    clap_track_info_t info;
    char line[CLAP_NAME_SIZE + 96];
    bool got;

    main_thread_only(plugin, "track_info.changed");
    memset(&info, 0, sizeof(info));
    got = host_track && host_track->get(fake->host, &info);
    snprintf(line, sizeof(line), "track_info %d %llx %u,%u,%u,%u %s", got, (unsigned long long)info.flags, info.color.alpha,
             info.color.red, info.color.green, info.color.blue, info.name);
    fake_log(plugin, line);
    if (got && (info.flags & CLAP_TRACK_INFO_IS_FOR_BUS) && host_remote)
        host_remote->changed(fake->host);
}

static const clap_plugin_track_info_t g_track_info = { track_info_changed };

static uint32_t remote_controls_count(const clap_plugin_t *plugin)
{
    main_thread_only(plugin, "remote_controls.count");
    return 2;
}

/* page 0: a parameter, a read-only one, an empty slot and an id params does not list; page 1: one parameter, last */
static bool remote_controls_get(const clap_plugin_t *plugin, uint32_t index, clap_remote_controls_page_t *page)
{
    uint32_t i;

    main_thread_only(plugin, "remote_controls.get");
    if (index > 1)
    {
        fake_log(plugin, "remote_controls.get past the count");
        return false;
    }
    memset(page, 0, sizeof(*page));
    for (i = 0; i < CLAP_REMOTE_CONTROLS_COUNT; i++)
        page->param_ids[i] = CLAP_INVALID_ID;
    if (index == 0)
    {
        page->page_id = 7;
        strcpy(page->section_name, "Main");
        strcpy(page->page_name, "Page \"A\"\t1");
        page->param_ids[0] = 0;
        page->param_ids[1] = 1;
        page->param_ids[3] = 99;
    }
    else
    {
        page->page_id = 8;
        strcpy(page->page_name, "Two");
        page->param_ids[7] = 0;
    }
    return true;
}

static const clap_plugin_remote_controls_t g_remote_controls = { remote_controls_count, remote_controls_get };

static void plugin_destroy(const clap_plugin_t *plugin)
{
    fake_log(plugin, "destroy");
    free(plugin->plugin_data);
}

static bool plugin_activate(const clap_plugin_t *plugin, double sample_rate, uint32_t min_frames, uint32_t max_frames)
{
    fake_t *fake = plugin->plugin_data;

    (void)min_frames; (void)max_frames;
    fake->activations++;
    fake_log(plugin, "activate");
    if (getenv("FAKE_LOG_RATE"))
    {
        char line[64];

        snprintf(line, sizeof(line), "activate_rate %.0f", sample_rate);
        fake_log(plugin, line);
    }
    if (fake->names_on_activate)
    {
        const clap_host_audio_ports_t *host_ports = fake->host->get_extension(fake->host, CLAP_EXT_AUDIO_PORTS);

        if (fake->names_on_activate == 1)
            fake->names_on_activate = 0;
        if (host_ports)
            host_ports->rescan(fake->host, CLAP_AUDIO_PORTS_RESCAN_NAMES);
    }
    if (fake->rescan_on_activate)
    {
        const clap_host_audio_ports_t *host_ports = fake->host->get_extension(fake->host, CLAP_EXT_AUDIO_PORTS);

        if (fake->rescan_on_activate == 2)
            fake->rescan_on_activate = 0;

        if (host_ports)
            host_ports->rescan(fake->host, CLAP_AUDIO_PORTS_RESCAN_NAMES);
    }
    if (fake->type == FAKE_TYPE_SURROUND && getenv("FAKE_CHANGED_ON_ACTIVATE"))
    {
        const clap_host_surround_t *host_surround = fake->host->get_extension(fake->host, CLAP_EXT_SURROUND);

        if (host_surround)
            host_surround->changed(fake->host);
    }
    return true;
}

/* deactivated, a plugin with a layout extension says its layout changed, as the extensions allow only now */
static void plugin_deactivate(const clap_plugin_t *plugin)
{
    fake_t *fake = plugin->plugin_data;

    if (fake->switch_always)
        fake->switch_on_deactivate = 1;
    if (fake->switch_on_deactivate || fake->input_lost == 2)
    {
        const clap_host_audio_ports_t *host_ports = fake->host->get_extension(fake->host, CLAP_EXT_AUDIO_PORTS);

        if (fake->switch_on_deactivate)
        {
            fake->main_channels = 2;
            fake->named = 2;
        }
        fake->switch_on_deactivate = 0;
        if (fake->input_lost)
            fake->input_lost = 1;
        if (host_ports)
            host_ports->rescan(fake->host, CLAP_AUDIO_PORTS_RESCAN_LIST);
    }
    if (fake->rescan_on_deactivate)
    {
        const clap_host_audio_ports_t *host_ports = fake->host->get_extension(fake->host, CLAP_EXT_AUDIO_PORTS);

        if (host_ports)
            host_ports->rescan(fake->host, CLAP_AUDIO_PORTS_RESCAN_LIST);
    }
    if (fake->configs_rescan)
    {
        // the list changes: config 2 leaves it, config 3, a mono pair, takes its place; said to the host here, while it
        // is still being deactivated (a host that reports only while inactive drops this one and reads the list itself)
        const clap_host_audio_ports_config_t *host_configs = fake->host->get_extension(fake->host, CLAP_EXT_AUDIO_PORTS_CONFIG);

        fake->configs_moved = 1;
        if (host_configs)
            host_configs->rescan(fake->host);
    }
    if (fake->type == FAKE_TYPE_SURROUND || fake->type == FAKE_TYPE_SURROUND_BAD || fake->type == FAKE_TYPE_SURROUND_SHORT)
    {
        const clap_host_surround_t *host_surround = fake->host->get_extension(fake->host, CLAP_EXT_SURROUND);

        if (host_surround)
            host_surround->changed(fake->host);
    }
    else if (fake->type == FAKE_TYPE_AMBISONIC)
    {
        const clap_host_ambisonic_t *host_ambisonic = fake->host->get_extension(fake->host, CLAP_EXT_AMBISONIC);

        if (host_ambisonic)
            host_ambisonic->changed(fake->host);
    }
}

static bool plugin_start_processing(const clap_plugin_t *plugin)
{
    fake_t *fake = plugin->plugin_data;

    fake->processing = 1;
    return true;
}

static void plugin_stop_processing(const clap_plugin_t *plugin)
{
    fake_t *fake = plugin->plugin_data;

    fake->processing = 0;
}

static void plugin_reset(const clap_plugin_t *plugin)
{
    (void)plugin;
}

/* abi-breaker: the passthrough's process, after which the third call returns with callee-saved registers changed, as
 * the LSP limiters' run() returned on a Raspberry Pi 5 (include/omx-clap/abi_guard.h). In assembly, and after the C process has
 * returned: no C function can break the convention, and one that did would corrupt its own frame first. */
/* used: only the assembly below names them, which link-time optimisation cannot see */
__attribute__((used, visibility("hidden"))) int fake_abi_break;
__attribute__((used, visibility("hidden"))) clap_process_status fake_abi_breaker_c(const clap_plugin_t *plugin,
                                                                                   const clap_process_t *process);
clap_process_status fake_abi_breaker_process(const clap_plugin_t *plugin, const clap_process_t *process);
#if defined(__aarch64__)
__asm__(".text\n.p2align 2\n.hidden fake_abi_breaker_process\n.globl fake_abi_breaker_process\n"
        "fake_abi_breaker_process:\n"
        " hint #34\n stp x29, x30, [sp, #-16]!\n mov x29, sp\n bl fake_abi_breaker_c\n ldp x29, x30, [sp], #16\n"
        " adrp x9, fake_abi_break\n ldr w9, [x9, :lo12:fake_abi_break]\n cbz w9, 1f\n"
        " mov x10, #0x7ead\n mov x19, x10\n fmov d15, x10\n"
        "1: ret\n");
#elif defined(__x86_64__)
__asm__(".text\n.p2align 4\n.hidden fake_abi_breaker_process\n.globl fake_abi_breaker_process\n"
        "fake_abi_breaker_process:\n"
        " subq $8, %rsp\n call fake_abi_breaker_c\n addq $8, %rsp\n"
        " cmpl $0, fake_abi_break(%rip)\n je 1f\n"
        " movq $0x7ead, %rbx\n movq $0x7ead, %r15\n"
        "1: ret\n");
#endif

/* that many milliseconds, a signal or not: a plugin that hangs is not freed by the signal that tells its host to end */
static void hang_ms(int ms)
{
    struct timespec left = { ms / 1000, (long)(ms % 1000) * 1000000l };

    while (nanosleep(&left, &left) != 0 && errno == EINTR)
        ;
}

static clap_process_status plugin_process(const clap_plugin_t *plugin, const clap_process_t *process);

clap_process_status fake_abi_breaker_c(const clap_plugin_t *plugin, const clap_process_t *process)
{
    fake_t *fake = plugin->plugin_data;
    const clap_process_status status = plugin_process(plugin, process);

    fake_abi_break = fake->process_calls == 3;
    return status;
}

static clap_process_status plugin_process(const clap_plugin_t *plugin, const clap_process_t *process)
{
    fake_t *fake = plugin->plugin_data;
    const clap_audio_buffer_t *in = &process->audio_inputs[0];
    clap_audio_buffer_t *out = &process->audio_outputs[0];
    const char *slow = getenv("FAKE_SLOW_PROCESS_MS");
    uint32_t c, i;

    // FAKE_SLOW_PROCESS_MS: each block takes that long, as a plugin stuck in its process does
    if (slow)
        hang_ms(atoi(slow));

    fake->process_calls++;
    // a block before start_processing or after stop_processing is the host's fault: refused, so the host counts it
    if (!fake->processing)
        return CLAP_PROCESS_ERROR;
    if (fake->thread_check && !fake->logged_off_role && !fake->thread_check->is_audio_thread(fake->host))
    {
        fake->logged_off_role = 1;
        fake_log(plugin, "process off the audio role");
    }
    if (!fake->logged_process)
    {
        fake->logged_process = 1;
        fake_log(plugin, "process");
    }
    take_events(fake, process->in_events);
    if (process->audio_outputs_count != 1 + fake->extra_outputs)
        return CLAP_PROCESS_ERROR;
    if (fake->copies_nothing)
        return CLAP_PROCESS_CONTINUE;
    if (fake->mix == FAKE_MIX_NEGATE_RIGHT)
    {
        for (i = 0; i < process->frames_count; i++)
        {
            out->data32[0][i] = in->data32[0][i];
            out->data32[1][i] = -in->data32[0][i];
        }
    }
    else if (fake->mix == FAKE_MIX_SUM)
    {
        for (i = 0; i < process->frames_count; i++)
            out->data32[0][i] = in->data32[0][i] + in->data32[1][i];
    }
    else if (fake->mix == FAKE_MIX_HALF)
    {
        for (c = 0; c < out->channel_count; c++)
            for (i = 0; i < process->frames_count; i++)
                out->data32[c][i] = 0.5f * in->data32[c < in->channel_count ? c : 0][i];
    }
    else if (fake->mix == FAKE_MIX_REVERSE)
    {
        for (c = 0; c < out->channel_count && c < in->channel_count; c++)
            memcpy(out->data32[c], in->data32[in->channel_count - 1 - c], sizeof(float) * process->frames_count);
    }
    else
    {
        for (c = 0; c < out->channel_count; c++)
            memcpy(out->data32[c], in->data32[c < in->channel_count ? c : 0], sizeof(float) * process->frames_count);
    }
    if (fake->aux_mix == FAKE_AUX_COPY_FOURTH && process->audio_inputs_count == 2 && process->audio_inputs[1].channel_count == 4)
        memcpy(out->data32[0], process->audio_inputs[1].data32[3], sizeof(float) * process->frames_count);
    if (fake->aux_mix == FAKE_AUX_ADD_FIRST && process->audio_inputs_count == 2)
        for (i = 0; i < process->frames_count; i++)
            out->data32[0][i] += process->audio_inputs[1].data32[0][i];
    // an auxiliary output is the host's to hand over: a buffer it cannot write is a crash here
    for (c = 1; c < process->audio_outputs_count; c++)
    {
        uint32_t k;

        for (k = 0; k < process->audio_outputs[c].channel_count; k++)
            for (i = 0; i < process->frames_count; i++)
                process->audio_outputs[c].data32[k][i] = FAKE_AUX_OUT_LEVEL / (float)(k + 1);
    }
    return fake->says_sleep ? CLAP_PROCESS_SLEEP : CLAP_PROCESS_CONTINUE;
}

static uint32_t props_count(const clap_plugin_t *plugin)
{
    const fake_t *fake = plugin->plugin_data;

    return fake->props_granted ? 4u : 0u;
}

static bool props_get_info(const clap_plugin_t *plugin, uint32_t index, omx_clap_property_info_t *info)
{
    const char *arm = getenv("FAKE_PROPERTIES");
    char line[32];

    if (index >= props_count(plugin) || !info)
        return false;
    if (arm)
    {
        snprintf(line, sizeof(line), "property_info %u", index);
        fake_log(plugin, line);
    }
    memset(info, 0, sizeof(*info));
    info->id = FAKE_PROPS[index].id;
    snprintf(info->symbol, sizeof(info->symbol), "%s", FAKE_PROPS[index].symbol);
    snprintf(info->name, sizeof(info->name), "The \"%s\" property", FAKE_PROPS[index].symbol);
    info->kind = FAKE_PROPS[index].kind;
    info->flags = FAKE_PROPS[index].flags;
    if (arm && index == 3u)
    {
        if (!strcmp(arm, "no-info"))
            return false;
        if (!strcmp(arm, "same-id"))
            info->id = FAKE_PROPS[0].id;
        else if (!strcmp(arm, "same-symbol"))
            snprintf(info->symbol, sizeof(info->symbol), "%s", FAKE_PROPS[0].symbol);
        else if (!strcmp(arm, "symbol"))
            snprintf(info->symbol, sizeof(info->symbol), "3rd");
        else if (!strcmp(arm, "kind"))
            info->kind = OMX_CLAP_PROPERTY_STRING + 1u;
        else if (!strcmp(arm, "flag"))
            info->flags |= 1u << 31;
    }
    return true;
}

static int32_t props_get_value(const clap_plugin_t *plugin, clap_id id, char *value, uint32_t capacity)
{
    const fake_t *fake = plugin->plugin_data;
    uint32_t k, len;

    for (k = 0; k < props_count(plugin); k++)
        if (FAKE_PROPS[k].id == id)
        {
            if (!(FAKE_PROPS[k].flags & OMX_CLAP_PROPERTY_IS_READABLE))
                return -1;
            len = (uint32_t)strlen(fake->props[k]);
            if (!value || len >= capacity)
                return (int32_t)len;
            memcpy(value, fake->props[k], len + 1u);
            return (int32_t)len;
        }
    return -1;
}

static const omx_clap_plugin_properties_t g_properties = { props_count, props_get_info, props_get_value };

static const void *plugin_get_extension(const clap_plugin_t *plugin, const char *id)
{
    const fake_t *fake = plugin->plugin_data;

    if (!strcmp(id, CLAP_EXT_AUDIO_PORTS))
        return &g_audio_ports;
    if (!strcmp(id, CLAP_EXT_NOTE_PORTS) && fake->note_inputs)
        return &g_note_ports;
    if (!strcmp(id, CLAP_EXT_PARAMS))
        return &g_params;
    if (!strcmp(id, CLAP_EXT_LATENCY))
        return &g_latency;
    if (!strcmp(id, OMX_CLAP_EXT_PARAM_CONTRACT) && *contract_arm())
        return &g_contract;
    if (!strcmp(id, CLAP_EXT_SURROUND)
        && (fake->type == FAKE_TYPE_SURROUND || fake->type == FAKE_TYPE_SURROUND_BAD || fake->type == FAKE_TYPE_SURROUND_SHORT
            || fake->type == FAKE_TYPE_SURROUND_REFUSES))
        return &g_surround;
    if (!strcmp(id, CLAP_EXT_AUDIO_PORTS_CONFIG) && (fake->offers & FAKE_OFFERS_CONFIGS))
        return &g_configs;
    if (!strcmp(id, CLAP_EXT_CONFIGURABLE_AUDIO_PORTS) && (fake->offers & FAKE_OFFERS_CONFIGURABLE))
        return &g_configurable;
    if (!strcmp(id, CLAP_EXT_AMBISONIC) && fake->type == FAKE_TYPE_AMBISONIC)
        return &g_ambisonic;
    if (!strcmp(plugin->desc->id, ID_PASSTHROUGH) && !strcmp(id, CLAP_EXT_TRACK_INFO))
        return &g_track_info;
    if (!strcmp(plugin->desc->id, ID_PASSTHROUGH) && !strcmp(id, CLAP_EXT_REMOTE_CONTROLS))
        return &g_remote_controls;
    if (!strcmp(plugin->desc->id, ID_PASSTHROUGH) && !strcmp(id, OMX_CLAP_EXT_PROPERTIES))
        return &g_properties;
    return NULL;
}

/* the latency parameter landed: publish the new figure and ask to be restarted */
static void plugin_on_main_thread(const clap_plugin_t *plugin)
{
    fake_t *fake = plugin->plugin_data;
    const uint32_t latency = (uint32_t)fake->latency_param;
    const clap_host_latency_t *host_latency;

    if (latency == fake->latency)
        return;
    fake->latency = latency;
    if (fake->offers & FAKE_OFFERS_CONFIGS)
    {
        // configs: 101 and 102 change its layout, which CLAP has a plugin do as request_restart, then its ports in the
        // deactivate; any other write renames its ports while active, which only NAMES may say (103 once more in the
        // next activate, 104 in every activate)
        const clap_host_audio_ports_t *host_ports = fake->host->get_extension(fake->host, CLAP_EXT_AUDIO_PORTS);

        if (latency == 101 || latency == 102)
        {
            if (latency == 101)
                fake->switch_on_deactivate = 1;
            else
                fake->input_lost = 2;   // from the next deactivate on
            fake->host->request_restart(fake->host);
            return;
        }
        fake->names_on_activate = latency == 103 ? 1 : latency == 104 ? 2 : 0;
        if (host_ports)
            host_ports->rescan(fake->host, CLAP_AUDIO_PORTS_RESCAN_NAMES);
        return;
    }
    host_latency = fake->host->get_extension(fake->host, CLAP_EXT_LATENCY);
    if (host_latency)
        host_latency->changed(fake->host);
    fake->host->request_restart(fake->host);
}

static uint32_t factory_get_plugin_count(const clap_plugin_factory_t *factory)
{
    (void)factory;
    return DESCRIPTOR_COUNT;
}

static const clap_plugin_descriptor_t *factory_get_plugin_descriptor(const clap_plugin_factory_t *factory, uint32_t index)
{
    (void)factory;
    return index < DESCRIPTOR_COUNT ? &g_descriptors[index] : NULL;
}

static const clap_plugin_t *factory_create_plugin(const clap_plugin_factory_t *factory, const clap_host_t *host, const char *plugin_id)
{
    fake_t *fake;
    uint32_t i;

    (void)factory;
    for (i = 0; i < DESCRIPTOR_COUNT; i++)
        if (!strcmp(g_descriptors[i].id, plugin_id))
            break;
    if (i == DESCRIPTOR_COUNT)
        return NULL;

    fake = calloc(1, sizeof(fake_t));
    fake->host = host;
    fake->host_preset_load = host->get_extension(host, CLAP_EXT_PRESET_LOAD) != NULL;
    fake->main_channels = g_layouts[i].main_in;
    fake->out_channels = g_layouts[i].main_out;
    fake->extra_inputs = g_layouts[i].aux_inputs;
    fake->aux_in_channels = g_layouts[i].aux_in_channels;
    fake->extra_outputs = g_layouts[i].aux_outputs;
    fake->aux_out_channels = g_layouts[i].aux_out_channels;
    fake->two_mains = g_layouts[i].two_mains;
    fake->aux_mix = g_layouts[i].aux_mix;
    fake->copies_nothing = g_layouts[i].copies_nothing;
    fake->mix = g_layouts[i].mix;
    fake->type = g_layouts[i].type;
    fake->offers = g_layouts[i].offers;
    if ((fake->offers & FAKE_OFFERS_CONFIGS) && getenv("FAKE_CONFIGURABLE_TOO"))
        fake->offers |= FAKE_OFFERS_CONFIGURABLE;
    fake->apply_fails = getenv("FAKE_APPLY_FAILS") != NULL;
    fake->configurable_any = getenv("FAKE_CONFIGURABLE_ANY") != NULL;
    fake->configs_untyped = getenv("FAKE_CONFIGS_UNTYPED") != NULL;
    fake->configs_side = getenv("FAKE_CONFIGS_SIDE") != NULL;
    fake->configs_no_main_in = getenv("FAKE_CONFIGS_NO_MAIN_IN") != NULL;
    fake->switch_always = getenv("FAKE_SWITCH_ON_DEACTIVATE") != NULL && (fake->offers & FAKE_OFFERS_CONFIGS);
    fake->configs_twin = getenv("FAKE_CONFIGS_TWIN") != NULL;
    fake->configs_rescan = getenv("FAKE_CONFIGS_RESCAN") != NULL && (fake->offers & FAKE_OFFERS_CONFIGS);
    fake->rescan_on_activate = getenv("FAKE_RESCAN_ON_ACTIVATE") ? 1 : getenv("FAKE_RESCAN_ON_FIRST_ACTIVATE") ? 2 : 0;
    fake->rescan_on_deactivate = getenv("FAKE_RESCAN_ON_DEACTIVATE") != NULL;
    fake->says_sleep = getenv("FAKE_PROCESS_SLEEP") != NULL;
    if (fake->type == FAKE_TYPE_SURROUND_PLAIN && getenv("FAKE_SURROUND_PLAIN_CHANNELS"))
        fake->main_channels = fake->out_channels = (uint32_t)atoi(getenv("FAKE_SURROUND_PLAIN_CHANNELS"));
    fake->note_inputs = !strcmp(plugin_id, ID_NOTES) ? 1 : 0;
    fake->latency = (uint32_t)LATENCY_DEFAULT;
    fake->latency_param = LATENCY_DEFAULT;

    fake->plugin.desc = &g_descriptors[i];
    fake->plugin.plugin_data = fake;
    fake->plugin.init = plugin_init;
    fake->plugin.destroy = plugin_destroy;
    fake->plugin.activate = plugin_activate;
    fake->plugin.deactivate = plugin_deactivate;
    fake->plugin.start_processing = plugin_start_processing;
    fake->plugin.stop_processing = plugin_stop_processing;
    fake->plugin.reset = plugin_reset;
    fake->plugin.process = strcmp(g_descriptors[i].id, ID_ABI_BREAKER) ? plugin_process : fake_abi_breaker_process;
    fake->plugin.get_extension = plugin_get_extension;
    fake->plugin.on_main_thread = plugin_on_main_thread;
    return &fake->plugin;
}

__attribute__((used, visibility("hidden"))) const clap_plugin_t *fake_abi_create_plugin_c(const clap_plugin_factory_t *factory,
                                                                                         const clap_host_t *host, const char *plugin_id);
const clap_plugin_t *fake_abi_create_plugin(const clap_plugin_factory_t *factory, const clap_host_t *host, const char *plugin_id);
FAKE_ABI_STUB(fake_abi_create_plugin);

const clap_plugin_t *fake_abi_create_plugin_c(const clap_plugin_factory_t *factory, const clap_host_t *host, const char *plugin_id)
{
    const clap_plugin_t *plugin = factory_create_plugin(factory, host, plugin_id);

    abi_named_arm("factory.create_plugin");
    return plugin;
}

static const clap_plugin_factory_t g_factory = {
    factory_get_plugin_count, factory_get_plugin_descriptor, fake_abi_create_plugin
};

/* FAKE_SLOW_INIT_MS: a binary whose file is named slow.clap takes that long in its init, as a plugin that hangs loading
 * does (tests/open_timed_test.c); the others are not slowed */
static bool entry_init(const char *path)
{
    const char *ms = getenv("FAKE_SLOW_INIT_MS");
    const char *base = path ? strrchr(path, '/') : NULL;

    if (ms && base && !strcmp(base + 1, "slow.clap"))
        hang_ms(atoi(ms));
    return true;
}

static void entry_deinit(void)
{
}

/* with FAKE_ANY_FACTORY set, the plugin factory answers every factory id, as a plugin that misreads get_factory does
 * (SpectMorph 0.6.1 answers the preset-discovery id with it): a host must not take it for another factory */
static const void *entry_get_factory(const char *factory_id)
{
    if (getenv("FAKE_ANY_FACTORY"))
        return &g_factory;
    return !strcmp(factory_id, CLAP_PLUGIN_FACTORY_ID) ? &g_factory : NULL;
}

__attribute__((used, visibility("hidden"))) bool fake_abi_entry_init_c(const char *path);
__attribute__((used, visibility("hidden"))) const void *fake_abi_entry_get_factory_c(const char *factory_id);
bool fake_abi_entry_init(const char *path);
const void *fake_abi_entry_get_factory(const char *factory_id);
FAKE_ABI_STUB(fake_abi_entry_init);
FAKE_ABI_STUB(fake_abi_entry_get_factory);

bool fake_abi_entry_init_c(const char *path)
{
    const bool ok = entry_init(path);

    abi_named_arm("entry.init");
    return ok;
}

const void *fake_abi_entry_get_factory_c(const char *factory_id)
{
    const void *factory = entry_get_factory(factory_id);

    abi_named_arm("entry.get_factory");
    return factory;
}

CLAP_EXPORT const clap_plugin_entry_t clap_entry = {
    CLAP_VERSION_INIT, fake_abi_entry_init, entry_deinit, fake_abi_entry_get_factory
};
