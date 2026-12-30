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
************************************************************************************************************************
*/

#ifndef EFFECTS_H
#define EFFECTS_H


/*
************************************************************************************************************************
*           INCLUDE FILES
************************************************************************************************************************
*/

#include <stddef.h>
#include <stdint.h>

#include <plugin-hostd-protocol/errors.h>
#include <omx-clap/hosted_stage_limits.h>


/*
************************************************************************************************************************
*           CONFIGURATION DEFINES
************************************************************************************************************************
*/

/* the instance table's width is the contract's (data/hosting.json HOSTED_STAGE_LIMITS), spelled once in
 * hosted_stage_limits.h; MAX_INSTANCES is this tree's own derived total, not a declared field */
#define MAX_INSTANCES           (OMX_HOSTED_STAGE_MAX_PLUGIN_INSTANCES + OMX_HOSTED_STAGE_MAX_TOOL_INSTANCES)


/*
************************************************************************************************************************
*           FUNCTION PROTOTYPES
************************************************************************************************************************
*/

/* the state root -s names, before effects_init; NULL for the default ($XDG_STATE_HOME/omx-clap-host) */
void effects_set_state_root(const char *dir);

/* the environment variable that declares the LV2 adapter's data roots and the most it reads (PATH_ROOTS_ENV,
 * PATH_ROOTS_MAX): the domain omx-clap's OMX_CLAP_PATH_ROOTS, rendered into path_roots.h; read once, with the adapter's
 * configuration */
#include "path_roots.h"
/** The host's start, once, before the first effects_add: the note trace, the CLAP core, the chains, the LV2 adapter, the
 * windows, the xrun report, and --ump-input=alsa's sequencer client.
 * PRE: none.
 * POST: SUCCESS with no chain and no instance; ERR_INSTANCE_INVALID when the CLAP core cannot be configured;
 * ERR_JACK_CLIENT_CREATION when --ump-input=alsa's sequencer client cannot open. */
int effects_init(void);
/** The host's stop: every instance removed, the note trace closed, the UMP input stopped, the windows finished, the
 * global JACK client closed.
 * PRE: none.
 * POST: SUCCESS; no instance, no note trace, no carrier and no global JACK client remain. */
int effects_finish(void);
/** add <uri> <instance>: a CLAP plugin (clap:<path>#<id>) or an LV2 plugin (lv2:<uri>, or the URI alone) as `instance`,
 * its JACK client named `client_name` (effect_<instance> for NULL or "").
 * PRE: none (a URI of neither form, an invalid or taken instance number are refused with their code).
 * POST: `instance`, the instance live; otherwise an ERR_* code, effects_add_reason() naming its hosting.* code when it
 * has one. */
int effects_add(const char *uri, int instance, const char *client_name);
/* the hosting.* code of the last effects_add that failed with one, "" when it named none */
const char *effects_add_reason(void);

/* the bytes effects_add_reason answers at most, its NUL included: a hosting.* code and what it names after it (the
 * LV2 adapter's refusal detail, omx_clap_lv2_last_refusal_detail: up to 512 bytes of feature URIs) */
#define EFFECTS_ADD_REASON_MAX 640
int effects_pin_expect(int instance, const char *layout);
int effects_chain_expect(int instance, int chain);
int effects_chain_ports(int id, const char *client_name);
int effects_remove(int effect_id);
int effects_bypass(int effect_id, int value);
int effects_set_parameter(int effect_id, const char *control_symbol, float value);
int effects_get_parameter(int effect_id, const char *control_symbol, float *value);
/** preset_load: one preset of the instance's plugin, by a key of preset_get, a preset's URI (LV2) or a file's path. Of an
 * LV2 plugin's presets only the one loaded is read.
 * PRE: `location` is not NULL.
 * POST: SUCCESS with the preset applied; plugin-hostd-protocol's PRESET_NOT_APPLIED for one taken and not applied yet;
 * ERR_HOST_INVALID_PRESET_URI, the plugin's values as they were, for one the plugin does not offer and for an LV2 preset
 * whose file is gone, cannot be read or holds nothing of it; ERR_INVALID_OPERATION for a plugin that loads no preset;
 * ERR_INSTANCE_NON_EXISTS for no such instance. */
int effects_preset_load(int effect_id, const char *location);
/* preset_list: the count of the plugin's own presets, listed again and kept for preset_get */
int effects_pin_layout(int effect_id, char *reply, size_t size);
int effects_preset_list(int effect_id);
/* preset_get: one row of the last preset_list, "resp 0 <load_key> <name>", into `reply` */
int effects_preset_get(int effect_id, int index, char *reply, size_t size);
/** bundle_add: a bundle on disk into the LV2 adapter's world, so the presets it holds list and load without a restart.
 * PRE: `bundle` is not NULL.
 * POST: SUCCESS, or ERR_INVALID_OPERATION for a path that is not absolute, is no bundle (it holds no manifest.ttl), or
 * when this host has no LV2 adapter. */
int effects_bundle_add(const char *bundle);
/** preset_save: a CLAP instance into an org.openmixer.preset/2 file at `path`, an LV2 one into the pset bundle `path`.lv2.
 * PRE: `reply` holds `size` bytes, at least one.
 * POST: SUCCESS with "resp 0" in `reply`; or the refusal's code with its line in `reply`, or ERR_INSTANCE_NON_EXISTS
 * for no such instance. */
int effects_preset_save(int effect_id, const char *path, const char *name, char *reply, size_t size);
/** preset_save as mod-host does it: the file `file` of the directory `dir`, which for an LV2 plugin is the bundle itself.
 * PRE: `dir`, `file` and `name` are not NULL, `reply` holds `size` bytes, at least one.
 * POST: as effects_preset_save; a relative `dir`, an empty word or a `file` holding a / is PRESET_INVALID. */
int effects_preset_save_in(int effect_id, const char *dir, const char *file, const char *name, char *reply, size_t size);
/* preset_load: a preset file (an absolute path) or a key of preset_get; the reply line, a refusal's with its code */
int effects_preset_load_reply(int effect_id, const char *location, char *reply, size_t size);
/* preset_show <N> <key | file>: "resp 0 <json>" malloc'd into *reply on SUCCESS (docs/presets.md); a file that is no
 * preset file and a key the plugin does not list answer ERR_HOST_INVALID_PRESET_URI with *reply NULL */
int effects_preset_show(int effect_id, const char *location, char **reply);
/** state_save <dir>: each live plugin instance's state into its file under `dir`, an LV2 plugin's files under `dir`
 * stored relative to it.
 * PRE: `dir` is not NULL.
 * POST: `dir` exists and each instance that keeps a state has its file there (an instance that keeps none, no file);
 * SUCCESS, the last refusal's code (OMX_REPLY_HOST_STATE_SAVE_FAILED_RESP for a state the plugin would not give or a file
 * that could not be written), or OMX_REPLY_HOST_STATE_SAVE_FAILED_RESP when `dir` cannot be made, never the load's
 * ERR_HOST_CANT_LOAD_STATE; the LV2 state folder is none. */
int effects_state_save(const char *dir);
/** state_load <dir>: each live plugin instance with a file under `dir` loads it, an LV2 plugin's relative paths resolving
 * against `dir`.
 * PRE: `dir` is not NULL.
 * POST: SUCCESS, or the last refusal's code with each refusing instance and its file named on stderr; an instance with
 * no file is untouched; the LV2 state folder is none. */
int effects_state_load(const char *dir);
int effects_connect(const char *portA, const char *portB);
int effects_disconnect(const char *portA, const char *portB);
int effects_monitor_output(int effect_id, const char *symbol);
/* the rate the instance runs at, Hz, for the curve verbs: the graph's at the add, then at each change it applied;
 * ERR_INSTANCE_NON_EXISTS */
int effects_sample_rate(int effect_id, double *rate);
/* node_label: a client's label on the node's pretty-name; "" clears it (plugin-hostd#35) */
int effects_node_label(int effect_id, const char *label);
/* monitor_output_off: the output is no longer read; a monitor also ends with the connection that set it */
int effects_monitor_output_off(int effect_id, const char *symbol);
/* the descriptor of the connection the command being run came in on, given before each command */
void effects_connection(int fd);
/* the command itself, given before effects_connection: one that may use a JACK client waits for the one that opens for a
 * chain's first member (chain_expect) */
void effects_command(const char *line);
/* the values read for monitors of an instance so far (zero while nothing is monitored); -1 for no such instance */
int64_t effects_meter_reads(int effect_id);
/* 1: the plugin holds the output's meter until it is read; 0: unheld; -1: no such output */
int effects_meter_held(int effect_id, const char *symbol);
/* clears a meter's clip word, which the reader keeps lit until then */
int effects_meter_clip_clear(int effect_id, const char *symbol);
int effects_track_info(int effect_id, const char *name, const char *color, const char *kind);
/* patch_set and patch_get of an LV2 plugin's patch:writable property, by its URI: a numeric one as the adapter's
 * parameter above the port indices, a string or path one through the plugin's patch port (omx_clap_lv2_patch_text_*).
 * patch_get writes the value the plugin last reported, else the host's last write, into `buf` (a number as %.4f). A text
 * write while the previous one waits for its block waits for that block, up to 200 ms. ERR_INSTANCE_NON_EXISTS,
 * ERR_INVALID_OPERATION for a CLAP plugin or a value that is no number, ERR_HOST_INVALID_PARAM_SYMBOL for a URI the
 * plugin does not list; effects_patch_why() is then the hosting code, "" when there is none. */
/* the longest patch value, without its NUL: the adapter's 4095 */
#define OMX_PATCH_VALUE_MAX 4095
int effects_patch_set(int effect_id, const char *uri, const char *value);
int effects_patch_get(int effect_id, const char *uri, char *buf, size_t size);
const char *effects_patch_why(void);
int effects_chain(int id, const int *instances, int n);
int effects_remote_pages(int effect_id);
int effects_remote_page_get(int effect_id, int page, char *reply, size_t size);
/* org.openmixer.properties/1 (#15): property_list's count, property_info's and property_get's replies into `reply`,
 * and property_set; each a resp of HOST_REPLY_CODES on a refusal */
int effects_property_list(int effect_id);
int effects_property_info(int effect_id, int index, char *reply, size_t size);
int effects_property_get(int effect_id, const char *symbol, char *reply, size_t size);
int effects_property_set(int effect_id, const char *symbol, const char *value);
/* param_info: "resp 0 <unit> <scale> <min> <max> <default> <step> <stable_symbol>" from the plugin's parameter contract */
int effects_param_info(int effect_id, const char *symbol, char *reply, size_t size);
/* audio_ports: "resp 0", " dry" while the instance passes dry, and a record per registered audio port, inputs first and
 * each side's main port first, each "side:role:index:channels:kind[:layout][:assumed]:\"name\":jack,jack" (layout_pin.h,
 * layout_port_text), into *reply, the caller's to free; ERR_INSTANCE_NON_EXISTS, ERR_MEMORY_ALLOCATION */
int effects_audio_ports(int effect_id, char **reply);
float effects_jack_cpu_load(void);
/* note_drops: "resp 0 <dropped> <releases> <sysex> <unmappable>", the instance's note counters since add */
int effects_note_drops(int effect_id, char *reply, size_t size);
/* the host's transport: set_bpm, set_bpb and transport answer ERR_JACK_VALUE_OUT_OF_RANGE outside mod-host's ranges;
 * transport_sync answers ERR_INVALID_OPERATION for link and midi */
int effects_set_bpm(double bpm);
int effects_set_bpb(double bpb);
int effects_transport(int rolling, double bpb, double bpm);
int effects_transport_sync(const char *mode);
/* -t, before the first add: every plugin reads the JACK transport instead of the host's */
void effects_follow_jack_transport(int on);
/* --ump-input: UMP_INPUT_OFF, UMP_INPUT_ALSA or UMP_INPUT_JACK (ump_input.h), before effects_init */
void effects_set_ump_input(int mode);
/* -c, before the first add: the lane's width, 1 or 2, asked of a plugin whose main ports differ (request_layout) */
void effects_set_lane_channels(uint32_t channels);
/* the CPU idle hold's word, as --idle-hold and the idle_hold command take it: "off", or a latency in microseconds, 0 for
 * no idle state; 0 for a word that is neither */
int effects_idle_hold_word(const char *word, int32_t *target_us);
/* --idle-hold, before the first add: what /dev/cpu_dma_latency is held at while a plugin is active (#296) */
void effects_set_idle_hold(int32_t target_us);
/* idle_hold <word>: the target changed at once, ERR_INVALID_OPERATION for a word effects_idle_hold_word refuses */
int effects_idle_hold_set(const char *word);
/* idle_hold: "resp 0 <target> <held> <aggregate> <active> <code>", target and held "off" or microseconds, aggregate the
 * device's own answer or "-", active the plugins active, code the refusal or "-" */
int effects_idle_hold(char *reply, size_t size);
/* note_out_drops: "resp 0 <dropped> <unmapped> <port_full>", the instance's note output counters since add */
int effects_note_out_drops(int effect_id, char *reply, size_t size);
/* note_input: "resp 0 <port>", the name of the instance's note input (midi_in, or an LV2 plugin's own symbol for it), or
 * "resp 0 -" for an instance that takes no notes */
int effects_note_input(int effect_id, char *reply, size_t size);
/* note_on, note_off, all_notes_off: `count` 3-byte MIDI messages queued whole for the start of the next cycle; -513 for
 * an instance that takes no notes, OMX_REPLY_HOST_NOTE_QUEUE_FULL_RESP (-517) when the queue has no room for them all */
int effects_note(int effect_id, const uint8_t (*messages)[3], uint32_t count);
/* show_external_ui: the plugin's own window shown (#180): SUCCESS, ERR_INSTANCE_NON_EXISTS, or ERR_EXTERNAL_UI_UNAVAILABLE
 * with *code the hosting code that says why (CLAP_HOST_CODE_WINDOW_*) */
int effects_show_ui(int effect_id, const char **code);
/* hide_external_ui: the window off the display, kept for the next show; SUCCESS also when there is none to hide */
int effects_hide_ui(int effect_id);
/* -S, before the first add: every plugin's window shown at its add, the add answered as before whatever it shows */
void effects_show_ui_at_add(int on);
/* --thread-pool, before the first add: which plugins get the process's thread pool (#395, docs/thread-pool.md).
 * QUALIFIED, the default: those the host is told their qualification grants it, and this host is told of none yet, so
 * every plugin runs its tasks serial; ON: every plugin that asks, for a worker plugin-hostd starts for a plugin whose
 * pin grants it; OFF: none */
#define EFFECTS_THREAD_POOL_QUALIFIED   0
#define EFFECTS_THREAD_POOL_OFF         1
#define EFFECTS_THREAD_POOL_ON          2
/* the word --thread-pool takes, qualified, off or on: 1 with *mode set, 0 for any other */
int effects_thread_pool_word(const char *word, int *mode);
void effects_set_thread_pool(int mode);
/* control thread, the socket loop's idle call: the wake taken, then every instance's tick. It runs when there is work, a
 * wake (omx_clap_host_wake) or a deadline effects_next_due_ms gave, never at an interval (docs/control-loop.md) */
void effects_idle(void);
/* control thread: a command was just answered. What makes the next one wait, asking jackd for the latencies, is put off
 * while they follow one another */
void effects_command_answered(void);
/** control thread, before each wait of the socket loop: the milliseconds until the next deadline the host has work at
 * (a plugin timer, a monitored output's read, the global client's open or retire, a held xruns line, a relayout or
 * writes waiting, a plugin window), 0 for now, -1 for none: with none the loop sleeps until a command or a wake.
 * PRE: none (it takes no argument and reads only the host's own state).
 * POST: -1, or the least of those deadlines in ms, 0 when one is due now; the global client's open is due at the same
 * moment the idle tick opens it (one deadline, global_open_wait_ms); nothing is changed. */
int effects_next_due_ms(void);


/*
************************************************************************************************************************
*           END HEADER
************************************************************************************************************************
*/

#endif
