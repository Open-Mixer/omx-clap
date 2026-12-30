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

/* What the units of the LV2 host share among themselves and nobody else. */

#ifndef LV2_CORE_INTERNAL_H
#define LV2_CORE_INTERNAL_H

#include <stdarg.h>

#include <lv2/urid/urid.h>
#include <lv2/log/log.h>

#include "lv2_core.h"

/* the providers, in the order a feature array lists them: omx_lv2_feature_kind's order */
enum lv2_feature_kind
{
    F_MAP = OMX_LV2_F_MAP,
    F_UNMAP = OMX_LV2_F_UNMAP,
    F_OPTIONS = OMX_LV2_F_OPTIONS,
    F_BOUNDED = OMX_LV2_F_BOUNDED,
    F_WORKER = OMX_LV2_F_WORKER,
    F_DEFAULT_STATE = OMX_LV2_F_DEFAULT_STATE,
    F_LOG = OMX_LV2_F_LOG,
    F_RTMEMPOOL = OMX_LV2_F_RTMEMPOOL,
    LV2_FEATURE_KINDS = OMX_LV2_FEATURE_KINDS,
    // state:makePath: the console's instances only, offered by the configuration (its list and a state root) and never by
    // the feature options, which name the public kinds; a host of its own serves it itself
    F_MAKE_PATH = OMX_LV2_FEATURE_KINDS,
    // state:mapPath and state:freePath: the same, offered by the configuration's list alone (no root needed)
    F_MAP_PATH,
    F_FREE_PATH,
    // uri-map and event, the event extension's two features (an ev:EventPort plugin requires them): the same, offered by
    // the configuration's list alone
    F_URI_MAP,
    F_EVENT,
    LV2_INSTANCE_KINDS
};

/* the features an array may hold: the public kinds, the buf-size declarations beyond bounded, the pool's deprecated URI,
 * the three state path features, uri-map and event */
#define LV2_FEATURE_SLOTS               (OMX_LV2_FEATURE_SLOTS + 5)

/* rtmempool#Pool's provider (lv2_rtmempool.c), the one pool for the process, and the deprecated struct over it */
struct _LV2_RtMemPool_Pool;
struct _LV2_RtMemPool_Pool_Deprecated;
const struct _LV2_RtMemPool_Pool *lv2_rtmempool_feature(void);
const struct _LV2_RtMemPool_Pool_Deprecated *lv2_rtmempool_feature_v1(void);

/* the URI of a provider */
extern const char *const lv2_feature_uri[LV2_FEATURE_KINDS];

/* write `code` into `why`, NULL being no-op */
void lv2_why_set(char why[LV2_CORE_WHY_MAX], const char *code);

/* every directory of the absolute `path`, made when missing: 0, or -1 */
int lv2_mkdirs(const char *path);

/* whether the provider `kind` is on the configured list */
int lv2_feature_on(enum lv2_feature_kind kind);

/* the kinds on the configured list, as OMX_LV2_FEATURE_BIT bits */
uint32_t lv2_features_configured(void);

/** whether `o` offers `uri` among the kinds `allowed` (OMX_LV2_FEATURE_BIT bits)
 * PRE: o != NULL (a NULL uri is offered by no kind).
 * POST: 1 when a kind in `allowed` that `o` offers provides `uri`, or `uri` is a buf-size declaration `o` makes (power
 * of two admitted under a fixed block), or lv2:inPlaceBroken; 0 otherwise; nothing is changed. */
int lv2_feature_offered_within(const struct omx_lv2_feature_options *o, uint32_t allowed, const char *uri);

/* `features` and the NULL-terminated `ptrs` filled with what `o` offers among the kinds `allowed`, in the kinds' order,
 * the buf-size declarations after them, then state:makePath, state:mapPath, state:freePath, uri-map and event where
 * `allowed` holds their kind and data[] carries them, kind k carrying data[k]: the count. `features` holds
 * LV2_FEATURE_SLOTS (OMX_LV2_FEATURE_SLOTS when `allowed` has none of the five), `ptrs` one more. */
uint32_t lv2_features_fill(LV2_Feature *features, const LV2_Feature **ptrs, const struct omx_lv2_feature_options *o,
                           uint32_t allowed, void *const data[LV2_INSTANCE_KINDS]);

/** the buf-size declarations (OMX_LV2_BLOCK_*) that hold at an activation of at most `max_frames` under `o`: those it
 * declares, and power of two where it declares the fixed block and the fixed length (the options' maximum, else
 * `max_frames`) is a power of two, since every block is then that length
 * PRE: o != NULL.
 * POST: o->block.declares, with OMX_LV2_BLOCK_POW2 added exactly when the fixed block is declared and its length is a
 * nonzero power of two; `o` is unchanged. */
uint32_t lv2_block_declares_at(const struct omx_lv2_feature_options *o, uint32_t max_frames);

/** whether every buf-size declaration among `required` (NULL-terminated, NULL for none) is in `declares`; under options
 * that are not strict, or that withhold the buf-size item, always 1: the plugin degrades or refuses in its instantiate
 * PRE: o != NULL.
 * POST: 0 when `o` is strict, offers the buf-size item, and a buf-size declaration in `required` is not in `declares`;
 * 1 otherwise; nothing is changed. */
int lv2_block_required_held(const struct omx_lv2_feature_options *o, uint32_t declares, char *const *required);

/* the block lengths the options report for an activation of `min_frames` to `max_frames`: 0, or -1 when the minimum is
 * above the maximum or a length does not fit an Int */
int lv2_block_lengths(const struct omx_lv2_feature_options *o, uint32_t min_frames, uint32_t max_frames, int32_t *min,
                      int32_t *max, int32_t *nominal);

/* options:options over `rate` and the three lengths, which the options point to, ending in the empty option */
void lv2_options_fill(LV2_Options_Option opts[5], float *rate, int32_t *min, int32_t *max, int32_t *nominal);

/* the log's printf: what vsnprintf would write and answer, made with no allocation, no lock and no locale, so a plugin
   may log from its audio thread; %n writes nothing */
int omx_lv2_log_vformat(char *buf, size_t size, const char *fmt, va_list ap);

/* one log:log line, as `o` says: what printf answers (0 when silent) */
int lv2_log_emit(const struct omx_lv2_feature_options *o, LV2_URID type, const char *fmt, va_list ap);

/* the process's one URID table, lock-free for a URI already mapped */
LV2_URID lv2_urid_lookup(const char *uri);
const char *lv2_urid_unlookup(LV2_URID id);

struct omx_abi_guard;

/* state:loadDefaultState over lilv-state, with the features `instantiate` was handed, through the instance's guard ag
 * (lilv calls into the plugin): 0, or -1 */
int lv2_plugin_default_state(struct omx_abi_guard *ag, const struct lv2_plugin *p, LV2_Handle handle,
                             const LV2_Feature *const *features);

/** The state of a live handle as LV2 Turtle (malloc'd), read from its state:interface and its input controls. A file under
 * `scratch_dir` the state names is copied to `copy_dir` and named by the copy's path (NULL: no directory, every path as
 * the plugin gave it). The plugin is called through ag.
 * PRE: none (a missing argument is refused).
 * POST: the text, which does not state the plugin's own bypass port, or NULL. */
char *lv2_plugin_state_text(struct omx_abi_guard *ag, const struct lv2_plugin *p, LV2_Handle handle,
                            const float *controls, const LV2_Feature *const *features, LV2_URID_Map *map,
                            LV2_URID_Unmap *unmap, const char *scratch_dir, const char *copy_dir);

/** The state of a live handle, labelled `label`, written into the bundle `dir` (absolute) as the preset file `file` and
 * named in its manifest.ttl, both by lilv: a pset:Preset any LV2 host reads. The files the state
 * names are named by the state:mapPath of `features`; the plugin's own bypass port has the value `*bypass`, NAN for a
 * preset that does not state it. The plugin is called through ag.
 * PRE: none (an argument not as above is refused).
 * POST: 0, or -1 when the plugin's state cannot be read or the bundle cannot be written. */
int lv2_plugin_preset_save(struct omx_abi_guard *ag, const struct lv2_plugin *p, LV2_Handle handle,
                           const float *controls, float *bypass, const LV2_Feature *const *features, LV2_URID_Map *map,
                           LV2_URID_Unmap *unmap, const char *dir, const char *file, const char *label);

/** The state text restored into a live handle and its input controls, the plugin called through ag.
 * PRE: none (a missing argument is refused).
 * POST: 0, and `*bypass` has the value the text states for the plugin's own bypass port, or is as it was when it states
 * none; -1 when the text does not parse. */
int lv2_plugin_state_restore(struct omx_abi_guard *ag, const struct lv2_plugin *p, LV2_Handle handle, float *controls,
                             float *bypass, const char *text, const LV2_Feature *const *features, LV2_URID_Map *map);

/** The state of a preset (malloc'd LV2 Turtle) for this plugin. A preset file read by an earlier call is not read again
 * unless it changed on the disk (its device, inode, size, or time of last write or change); the files kept are at most
 * OMX_HOSTED_STAGE_STATE_MAX_BYTES together, the one used longest ago let go first. The text is
 * kept as well, with its state parsed for the restore, 1 MiB of text together, and given again while its files are the same.
 * PRE: none (a missing argument is refused); on the main thread, as the world has no lock.
 * POST: a text that holds a port's value or a property; NULL when the bundle holds no such preset applying to it, or one
 * that holds neither: its file is gone, cannot be read or states nothing of it, whatever an earlier call read of it. Only
 * for a plugin with no input control may the text of a file that was read hold nothing: a preset saved from one does. */
char *lv2_plugin_preset_text(const struct lv2_plugin *p, const char *uri, LV2_URID_Map *map, LV2_URID_Unmap *unmap);

/** The plugin's next preset after `after` (a URI; NULL: the first), in the order of their URIs, made ahead of its load: that
 * load then reads and parses nothing. One whose files are larger than 256 KiB together is passed over: its first load reads
 * it.
 * PRE: none (any other argument missing answers NULL); on the main thread, as the world has no lock.
 * POST: that preset's URI (malloc'd), made or passed over; NULL when there is none after it, or when the presets made hold
 * half of what they may: no more are made ahead then, and none made for a load was let go. */
char *lv2_plugin_preset_ready(const struct lv2_plugin *p, const char *after, LV2_URID_Map *map, LV2_URID_Unmap *unmap);

/** Whether the state text parses.
 * PRE: none (a missing argument is refused); on the main thread, as the world has no lock.
 * POST: 0, or -1. */
int lv2_plugin_state_check(const char *text, LV2_URID_Map *map);

#endif
