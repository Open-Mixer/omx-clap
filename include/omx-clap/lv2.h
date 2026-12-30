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
* libomx-clap-lv2: one LV2 plugin presented as one CLAP plugin, so a CLAP host runs it the way it runs any CLAP. The
* whole public surface. A host configures the adapter once, takes the entry of a bundle, and from there on uses the
* entry as it would a .clap file's: init, get_factory, create_plugin. The adapter is linked by the hosts that trust it;
* it is never installed as a .clap file a third-party host could load.
*
* Stage 1: 1x1 or 2x2 audio, the control ports as clap.params, the latency port as clap.latency, the plugin's own
* bypass held, the default state, the configured features with the LV2 worker. Everything else is refused by
* create_plugin with the verdict's code, which the adapter writes to the host's clap.log.
*
************************************************************************************************************************
*/

#ifndef OMX_CLAP_LV2_H
#define OMX_CLAP_LV2_H

#include <clap/entry.h>

#include <omx-clap/lv2_features.h>

#ifdef __cplusplus
extern "C" {
#endif

#define OMX_CLAP_LV2_WHY_MAX 96 /* a refusal code, the verdict's spelling */

/* What the host hands the adapter once, before any entry: the LV2 features it may provide (a
 * NULL-terminated URI list; a URI the adapter has no provider for refuses the configure, and the
 * adapter provides nothing outside the list), and the declared numbers it obeys. */
typedef struct omx_clap_lv2_config {
  const char *const *features;  /* the engine: OMX_INPROCESS_FEATURES; the worker: omx_clap_lv2_provided */
  uint32_t worker_poll_us;      /* the engine: HOSTED_STAGE_LIMITS.workerPollUs */
  uint32_t worker_ring_bytes;   /* the engine: HOSTED_STAGE_LIMITS.workerRingBytes; a power of two */
  uint32_t atom_buffer_bytes;   /* the smallest atom port buffer; a port's rsz:minimumSize raises it */
  uint32_t latency_hold_ms;     /* §6.7 */
  const char *lilv_soname;      /* NULL: liblilv-0.so.0 */
  const char *state_root;       /* an absolute directory, made by the configure: state:makePath makes each plugin
                                 * instance's directory in it. NULL: state:makePath is not offered */
} omx_clap_lv2_config_t;

/* [main-thread] 0, or -1 with `why` naming the refusal. Called once per process; a second call
 * with another list is refused. */
int omx_clap_lv2_configure(const omx_clap_lv2_config_t *cfg, char why[OMX_CLAP_LV2_WHY_MAX]);

/** [main-thread, or any one thread before the first plugin is asked for] What the first plugin needs that is the same
 * for every plugin, made ahead of it: the LV2 library and the digest of the parameters' contract.
 * PRE: omx_clap_lv2_configure returned 0; no other call of this header runs beside it.
 * POST: 0, or -1 when a part could not be made; the first plugin makes it then, or says why it cannot. */
int omx_clap_lv2_ready(void);

/* [main-thread] The feature options of the plugins created from now on (omx-clap/lv2_features.h), NULL being the defaults,
 * which are what the adapter did before it had options: 0, or -1 with `why` when they do not check, the options then
 * unchanged. A feature the configured list does not name is never offered, whatever the options say. The sink and the
 * capture buffer they name must outlive every plugin created under them. */
int omx_clap_lv2_feature_options(const struct omx_lv2_feature_options *o, char why[OMX_CLAP_LV2_WHY_MAX]);

/* Every feature URI the adapter can provide, NULL-terminated: what the worker hands back. */
extern const char *const omx_clap_lv2_provided[];

/* [main-thread] The entry for ONE bundle (an absolute directory), reference-counted: the bundle
 * is loaded on the first call and unloaded when the last reference is released. NULL with `why`
 * set when lilv cannot be loaded or the bundle cannot be read. The entry's factory lists the
 * bundle's plugins, each with descriptor id = its LV2 URI. */
const clap_plugin_entry_t *omx_clap_lv2_entry(const char *bundle_path, char why[OMX_CLAP_LV2_WHY_MAX]);
/** [main-thread] omx_clap_lv2_entry for a host that loads one plugin of the bundle: only `uri` is described, for the
 * others' names and classes are read from their own files (Calf: 47 plugins, a file each). It is the same entry with the
 * same reference count: its factory lists what was asked of it so far, the whole bundle once omx_clap_lv2_entry was.
 * PRE: `uri` is not NULL.
 * POST: the entry, its factory listing `uri`, to be released as omx_clap_lv2_entry's; or NULL with `why` empty when the
 * bundle has no such plugin, and with a code when omx_clap_lv2_entry would refuse. */
const clap_plugin_entry_t *omx_clap_lv2_entry_of_plugin(const char *bundle_path, const char *uri, char why[OMX_CLAP_LV2_WHY_MAX]);
void omx_clap_lv2_entry_release(const clap_plugin_entry_t *entry);
/* one preset of a bundle by its URI, for the plugin it applies to: return nonzero to stop the walk */
typedef int (*omx_clap_lv2_preset_uri_fn)(void *ctx, const char *plugin_uri, const char *preset_uri);
/** [main-thread] The URIs of the presets the entry's preset-discovery factory lists, each the load key clap.preset-load
 * takes, without their labels: what a host that holds a preset's URI asks, to load that one. The listing reads every
 * preset's file for its label (Dexed: 1097 files); this reads none.
 * PRE: none (an `entry` that is not one omx_clap_lv2_entry holds, or no `fn`, answers -1).
 * POST: `fn` was called once per preset, in no promised order, until it returned nonzero; the count walked, or -1. */
int omx_clap_lv2_entry_preset_uris(const clap_plugin_entry_t *entry, omx_clap_lv2_preset_uri_fn fn, void *ctx);
/* [main-thread] A bundle of data for a plugin (its presets in a bundle of their own) loaded into the adapter's world and
 * kept: the presets it holds list and load as the plugin's own bundle's do. 0, or -1 when the adapter is not configured,
 * lilv cannot be loaded or memory runs out. */
int omx_clap_lv2_load_data(const char *bundle_path);
/** [main-thread] The state of `plugin` (one this adapter created) saved as a standard LV2 preset: the file `file` of the
 * bundle `bundle_dir`, labelled `label`, and the bundle's manifest.ttl naming it. The directory's parent exists; the
 * bundle is made when it does not.
 * PRE: none (a plugin of another maker, a `bundle_dir` not absolute, a `file` that is empty or holds a '/' and an empty
 * `label` are refused).
 * POST: 0 and any LV2 host reads the preset from the bundle; or -1, for a plugin with no state to read yet or a bundle
 * that cannot be written. The adapter's world is unchanged: omx_clap_lv2_load_data makes the preset known to it. */
int omx_clap_lv2_preset_save(const clap_plugin_t *plugin, const char *bundle_dir, const char *file, const char *label);
/** [main-thread] The next preset of the LV2 plugin behind `plugin` made ahead of its load, so its first load reads and
 * parses nothing; the plugin is not touched. One preset a call, for a host with nothing else to do.
 * PRE: none (a plugin the adapter did not create answers 0).
 * POST: 1 when there was one: call again for the next; 0 when there is none left or no more are made ahead. */
int omx_clap_lv2_preset_ready(const clap_plugin_t *plugin);
/** [main-thread] What the plugin's own bypass port (lv2:enabled, a `bypass` port) reads in the presets saved from now on.
 * The bypass is the host's, the port is held at its processing value: a preset states it only when the host does here.
 * PRE: none (a plugin of another maker is left alone). `value` NAN: the presets do not state the port.
 * POST: omx_clap_lv2_bypass_stated answers `value` until a state or a preset that states the port is applied. */
void omx_clap_lv2_bypass_state(const clap_plugin_t *plugin, float value);
/** [main-thread] The value the preset applied last stated for that port, for the host to bypass the plugin as it says.
 * PRE: none (a plugin of another maker answers NAN).
 * POST: the value; the one omx_clap_lv2_bypass_state gave when nothing applied since states the port, NAN before both. */
float omx_clap_lv2_bypass_stated(const clap_plugin_t *plugin);

/* [main-thread] The directory a state save of `plugin` (one this adapter created) copies the files its state names to,
 * <state_root>/lv2-<pid>-<n>.saved: its length, and as much of it as `size` holds, NUL-terminated, in `buf`; 0 and ""
 * without a state root. The adapter never removes it: the saved state names the copies by their absolute path. */
uint32_t omx_clap_lv2_saved_dir(const clap_plugin_t *plugin, char *buf, uint32_t size);

struct omx_abi_clobber;
/* [any thread] The first call into the LV2 plugin behind `plugin` (one this adapter created) that returned with a
 * callee-saved register changed: its registers, its function and its run block (include/omx-clap/abi_guard.h). The adapter put them
 * back inside the shim, so the CLAP host's own guard sees nothing: a host asks here. 1 and *out filled when there was
 * one; 0 otherwise, and for a plugin the adapter did not create. Such a plugin is run only in a worker of its own. */
int omx_clap_lv2_abi_clobber(const clap_plugin_t *plugin, struct omx_abi_clobber *out);

/* [main-thread] Remove a save's copy directory and everything in it, when the host deletes the states that name it:
 * 0, or -1 with `why` hosting.state.not-a-copy for a path that is not a lv2-<pid>-<n>.saved directory directly under the
 * configured state root (a symbolic link included), or with no state root. A link inside is removed, never followed. */
int omx_clap_lv2_saved_drop(const char *saved_dir, char why[OMX_CLAP_LV2_WHY_MAX]);

/** [main-thread] The folder the next CLAP state saves of this adapter's plugins write into and the next loads read from, as
 * the host names it (omx-clap-host's state_save <dir> and state_load <dir>); NULL or "" for none, which a host sets back
 * once its saves or loads are done. A save stores a file under the folder relative to it, any other path absolute; a
 * loaded state resolves its relative paths against the folder it was loaded from, at every restore, so a folder moved
 * whole restores the same files (lv2-as-clap-adapter spec §6.5).
 * PRE: none (NULL and "" name no folder).
 * POST: lv2_core_state_folder_set(dir) holds: the adapter's next state saves and loads use that folder, or none. */
void omx_clap_lv2_state_folder_set(const char *dir);

/** [main-thread] The data roots the host declares (lv2_core_path_roots_set): a state's save stores a path under one as
 * `<name>/relative/path`, and a restore resolves the token against the root's directory as it is then, so a moved data
 * root gives the plugin the same file. Declared once, by whoever starts the host (omx-clap-host: OMX_CLAP_PATH_ROOTS),
 * never per plugin; `n` 0 clears them.
 * PRE: `n` is 0, or `names` and `dirs` each hold `n` entries.
 * POST: 0 and the roots are these; or -1 with `why` lv2.path-roots.invalid and the roots unchanged, for a name that is
 * empty or holds '<', '>' or a line break, or a directory that is not absolute. */
int omx_clap_lv2_path_roots(uint32_t n, const char *const *names, const char *const *dirs, char why[OMX_CLAP_LV2_WHY_MAX]);

/* [main-thread] The CLAP parameter that is the numeric patch:writable property `uri` of a plugin this adapter created (an
 * id above the port indices): true and *id filled; false for a URI no numeric patch property has, or for a plugin the
 * adapter did not create. A host that names a property by its URI (patch_set, patch_get) writes it as that parameter. */
bool omx_clap_lv2_patch_param_id(const clap_plugin_t *plugin, const char *uri, clap_id *id);

/* A string or path property of the plugin: an LV2 patch:writable property whose rdfs:range is atom:String or atom:Path.
 * CLAP has no text parameter, so the adapter carries these through the plugin's own patch port, with the functions
 * below. */
typedef struct omx_clap_lv2_text_info {
  const char *uri;              /* the property's URI, as omx_clap_lv2_patch_text_set names it */
  const char *name;             /* rdfs:label, else the URI */
  int is_path;                  /* 1: atom:Path, 0: atom:String */
  uint32_t max_bytes;           /* the longest value, without its NUL: 4095, whatever rsz:minimumSize the patch port
                                 * declares and whatever atom_buffer_bytes is configured */
} omx_clap_lv2_text_info_t;

/* [main-thread] The text properties of a plugin this adapter created, in the order of their URIs: their count, and the one
 * at `index` (false past the count, or for a plugin the adapter did not create). */
uint32_t omx_clap_lv2_patch_text_count(const clap_plugin_t *plugin);
bool omx_clap_lv2_patch_text_info(const clap_plugin_t *plugin, uint32_t index, omx_clap_lv2_text_info_t *info);

/* [main-thread] Write the text property `uri`: a patch:Set at frame 0 of the next block that runs, and again to the LV2
 * instance a later activate makes. 0, or -1 with `why`: hosting.patch.not-writable (the plugin lists no such property,
 * or the adapter did not create it), hosting.patch.too-large (longer than its max_bytes), hosting.patch.busy (while
 * active, the previous write still waits for its block). */
int omx_clap_lv2_patch_text_set(const clap_plugin_t *plugin, const char *uri, const char *value, char why[OMX_CLAP_LV2_WHY_MAX]);

/* [main-thread] The text property `uri` as the plugin last reported it (a patch:Set, a patch:Put, or its answer to a
 * patch:Get, on its patch output), else as the host last wrote it, else empty: its length without the NUL, and as much of
 * it as `size` holds, NUL-terminated, in `buf`. 0 and an empty `buf` for a property the plugin does not list. */
uint32_t omx_clap_lv2_patch_text_get(const clap_plugin_t *plugin, const char *uri, char *buf, uint32_t size);

/* [main-thread] Ask the plugin which value it holds for the text property `uri`: a patch:Get naming it at frame 0 of the
 * next block that runs. A plugin answers with the value it holds, which may not be the host's last write yet (Sfizz names
 * a file only once it has loaded it). True with `*reports` the plugin's report count before the ask; a report after it
 * moves omx_clap_lv2_patch_text_reports, and omx_clap_lv2_patch_text_get then reads it. False for a property the plugin
 * does not list or a plugin the adapter did not create. Nothing waits here (plugin-hostd#396). */
bool omx_clap_lv2_patch_text_ask(const clap_plugin_t *plugin, const char *uri, uint32_t *reports);

/* [main-thread] The count of the values the plugin reported for the text property `uri`: 0 while it never reported one,
 * odd while a report is being copied, and 0 for a property it does not list. */
uint32_t omx_clap_lv2_patch_text_reports(const clap_plugin_t *plugin, const char *uri);

/* [main-thread] Why the resource hints the plugin's TTL states (plugin-hostd-protocol's RESOURCE_HINTS as omxres properties) were
 * refused, for a plugin this adapter created: "" when they were read or it states none, and the plugin then offers them
 * through org.openmixer.resource-hints.draft/0 when it states any; a hosting.resource-hints.* code when one hint is not
 * in its unit (wrong-unit: a flag that is not an xsd:boolean, a size, a count or a time that is not an integer) or past
 * its member (out-of-range), and the plugin then offers no hints at all. NULL for a plugin the adapter did not
 * create. */
const char *omx_clap_lv2_resource_hints_why(const clap_plugin_t *plugin);

/* [main-thread] FOR TESTS ONLY: block the caller until the plugin's LV2 worker has serviced every pending request, so
 * a test that compares two hosts pins the worker's schedule. The real worker thread runs; only the schedule is pinned. */
void omx_clap_lv2_worker_quiesce(const clap_plugin_t *plugin);

/** [main-thread] Wait until the plugin has every property the host set (omx_clap_lv2_patch_text_set and a number's param):
 * a host that saves a state or a preset calls it first, with its cycles running on another thread. A file set just before
 * is the plugin's only when a block has taken it, the plugin's worker has read it and a further block has brought the
 * answer; a state saved earlier names the file of before, without a word. With nothing on its way it answers at once, or
 * at the end of the block that runs. A plugin no block comes to (bypassed, stopped) is waited for some 50 ms.
 * PRE: none (another maker's plugin has nothing to wait for).
 * POST: 0 when the plugin has them; -1 when one was still on its way after `timeout_us` or no block took it: a save then
 * holds what the plugin has. */
int omx_clap_lv2_settle(const clap_plugin_t *plugin, uint32_t timeout_us);

/** [main-thread] The rate the host runs at, when it knows it before it activates a plugin: a plugin created from now on
 * presents its lv2:sampleRate parameters (bounds declared as fractions of the rate, the value in Hz) scaled at it, so
 * the activate at that rate leaves their ranges as they were read. Until it is said, and for a rate that is not
 * positive and finite, 48000. An activate at another rate scales them again and calls params.rescan(ALL).
 * PRE: none (any rate; one not positive and finite means 48000).
 * POST: none: plugins created from now on scale their lv2:sampleRate parameters at `rate` (48000 for one not positive
 * and finite); plugins already created are unchanged. */
void omx_clap_lv2_rate_set(double rate);

/* [main-thread] The code of the last refusal on the calling thread: what create_plugin, init or activate of a plugin
 * this adapter makes wrote to the host's clap.log before it failed (a hosting.* code), "" when the last of those calls
 * did not fail. A host that sees create_plugin return NULL, or init or activate return false, reads the reason here
 * rather than from its log. */
const char *omx_clap_lv2_last_refusal(void);

/* the bytes omx_clap_lv2_last_refusal_detail answers at most, its NUL included */
#define OMX_CLAP_LV2_DETAIL_MAX 512

/** [main-thread] What the last refusal on the calling thread names beyond its code, "" when it names nothing: for
 * hosting.features.missing the URIs of the required features the adapter does not offer, in URI order, separated by
 * one space. The code stays omx_clap_lv2_last_refusal's alone (a contract code, matched whole); a host that says why
 * an add was refused writes this after it (omx-clap-host: "resp -102 <code> <uri> ..."). Cleared with the code.
 * PRE: none.
 * POST: a NUL-terminated string of at most OMX_CLAP_LV2_DETAIL_MAX bytes, never NULL, owned by the adapter and valid
 * until the calling thread's next create_plugin, init or activate of a plugin the adapter makes. */
const char *omx_clap_lv2_last_refusal_detail(void);

/* [main-thread] The symbol a host names the parameter `id` of a plugin this adapter created by: the lv2:symbol of the
 * control port that is the parameter (its port index), or the symbol of the numeric patch:writable property that is
 * the parameter (its lv2:symbol, else the one lilv_world_get_symbol derives from its URI, as jalv and Zynthian name it;
 * none when a control port or an earlier property has that symbol, lv2-as-clap-adapter §9.1).
 * PRE: none.
 * POST: the symbol, owned by the adapter and alive with the plugin; NULL for an id that is no such parameter's (the
 * latency port, an audio port) or for a plugin the adapter did not create. */
const char *omx_clap_lv2_param_symbol(const clap_plugin_t *plugin, clap_id id);

/* the bytes of a port symbol omx_clap_lv2_port_symbol answers, its NUL included */
#define OMX_CLAP_LV2_PORT_SYMBOL_SIZE 32

/* [main-thread] The lv2:symbol of the LV2 port behind `channel` of the audio port `port` (clap_audio_port_info.id) of a
 * side of a plugin this adapter created: what mod-host names that port, so a host that names its own port by it shows
 * the plugin's names. An audio port's channel is one LV2 audio port; a CV port is its own, channel 0. The plugin's ports
 * are named all or none: NULL for every port unless each channel of each audio and CV port has a symbol of letters,
 * digits and underscores shorter than OMX_CLAP_LV2_PORT_SYMBOL_SIZE that no other shares and that is neither midi_in
 * nor midi_out; NULL too for a pass-through plugin (its main pair is the host's placement), a channel or a port past
 * the plugin's, and a plugin the adapter did not create. The text is the plugin's, good until it is destroyed. */
const char *omx_clap_lv2_port_symbol(const clap_plugin_t *plugin, bool is_input, clap_id port, uint32_t channel);

/** @brief [main-thread] The lv2:symbol of the LV2 port that is the note port (clap.note-ports) of a side of a plugin this
 * adapter created: its MIDI input or its MIDI output, the first of them when it has more. It is what jalv and mod-host
 * name that port, so a host that names its own port by it shows the name the plugin's users know.
 * PRE: none.
 * POST: letters, digits and underscores, shorter than OMX_CLAP_LV2_PORT_SYMBOL_SIZE, that meet no other port's name:
 * no audio or CV port of the plugin and not its other note port has that symbol, and it is neither a name a host counts
 * its audio ports by (in_<n>, out_<n>, aux_in_<n>_<n>, aux_out_<n>_<n>) nor the other side's usual name (midi_out for an
 * input, midi_in for an output). NULL when the symbol is not such a one, for a side with no note port, and for a plugin
 * the adapter did not create: the host then uses a name of its own, midi_in and midi_out as omx-clap-host does. The text
 * is the plugin's, good until it is destroyed. */
const char *omx_clap_lv2_note_port_symbol(const clap_plugin_t *plugin, bool is_input);

#ifdef __cplusplus
}
#endif

#endif
