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

/** @file
 * @brief The real-time body of a hosted CLAP instance. */

/*
************************************************************************************************************************
*
* The CLAP body of the RT stage, part of libomx-clap: a plugin's process() on the consumer's own RT thread, over
* hosted_stage.h. It loads, creates, activates and destroys nothing: that is the control thread's (omx-clap/host.h).
*
* Per block (omx_clap_run):
*  1. Out of place, always. The lane is copied into private bounce inputs and the plugin writes private bounce outputs;
*     the audio buffers in and out are distinct, data64 NULL, latency 0, the input constant_mask 0. A mono lane is
*     mirrored onto a stereo plugin's R input and only L returns. An instrument has no input buffer: its lane is the
*     silence its dry body is. The direct body a chain member runs (omx_clap_run_direct_status) hands the plugin the
*     caller's own input and output, distinct, with no copy on a steady block, its guards value for value these.
*  2. Parameter events are drained from the lock-free ring the control thread fills into the stage's own preallocated
*     event array, OMX_HOSTED_STAGE_EVENTS_PER_BLOCK at most, time 0, the cookie get_info returned; a surplus stays in the ring
*     for the next block. The note events of the block, written ahead of it by omx_clap_note_in, follow them. The
*     last OMX_CLAP_NOTES_RESERVED slots of the note list are kept for releases (a note off, all notes off, all sound
*     off, a pedal let go): a flood of note ons fills the rest and is counted, and the releases after it still arrive.
*     A quiet block, one with no write in the ring and no note written ahead of it, drains nothing and hands the plugin
*     one shared empty list (omx_clap_no_events) instead of the stage's: no event is built, and no list the stage or the
*     instance keeps is read through.
*     out_events.try_push is a counting sink: a CLAP_EVENT_PARAM_VALUE from the plugin raises plugin_changed and nothing
*     is stored. libomx-clap's instance puts lists of its own in the stage's two (omx-clap/host.h): its sink also keeps
*     the plugin's values and gestures for the control thread, and its input list turns the host's modulations and
*     gestures, which ride the ring as tagged records, into their events.
*  3. process() with steady_time a running frame counter from activate, never -1, transport NULL (a processing block
*     of omx_clap_run_transport carries the host's transport; the warm-up never does). CLAP_PROCESS_ERROR
*     discards the block (the lane passes dry); SLEEP, CONTINUE_IF_NOT_QUIET and TAIL are CONTINUE: a published plugin is
*     never put to sleep.
*  4. Flush-to-zero is re-asserted after process(): the mode is per thread.
*  5. A constant output channel is expanded from its sample 0 before the scan and the clamp.
*  6. The scan for non-finite output, the clamp, the one-block crossfade on every change of body and the bit-identical
*     steady bypass are hosted_stage.h's, as the stage's guards say. A steady bypass marks the stage need_reset; the
*     body never calls reset(): the host's re-engage (omx_clap_host_bypass) does, on the control thread holding the
*     audio role, before the stage resumes.
*  7. The latency is not read on the RT: latency.get() is [main-thread]; the control thread publishes it.
*  8. start_processing and stop_processing run on the audio thread, driven by the state the control thread moves by
*     compare-and-swap: ARMED to PROCESSING on the first block after publish, STOPPING to STOPPED on the first block
*     that sees it. HELD is the control thread standing in for the audio thread: a cycle that arrives meanwhile passes
*     the lane through, and the control thread waits for the cycle under way, marked by in_cycle.
*
************************************************************************************************************************
*/

#ifndef OMX_CLAP_STAGE_H
#define OMX_CLAP_STAGE_H


/*
************************************************************************************************************************
*           INCLUDE FILES
************************************************************************************************************************
*/

#include <clap/audio-buffer.h>
#include <clap/events.h>
#include <clap/ext/note-ports.h>
#include <clap/plugin.h>
#include <clap/process.h>

#include <omx-clap/abi_guard.h>
#include <omx-clap/fault_trap.h>
#include <omx-clap/hosted_stage.h>
#include <omx-clap/midi.h>
#include <omx-clap/msgring.h>


/*
************************************************************************************************************************
*           DATA TYPES
************************************************************************************************************************
*/

/** The published state the control thread and the RT hand back and forth. */
enum omx_clap_state
{
    OMX_CLAP_IDLE = 0,          ///< not published; the control thread holds the audio role
    OMX_CLAP_ARMED,             ///< published: the RT's first block calls start_processing
    OMX_CLAP_PROCESSING,        ///< the plugin processes every block
    OMX_CLAP_STOPPING,          ///< the control thread asked: the RT's next block stops
    OMX_CLAP_STOPPED,           ///< stop_processing done; the control thread may deactivate
    OMX_CLAP_HELD               ///< the control thread stands in for the audio thread; a block passes the lane through
};

/** What a port's channels mean, from clap_audio_port_info.port_type: a type the core does not know, or none, is unknown. */
enum omx_clap_port_kind
{
    OMX_CLAP_PORT_UNKNOWN = 0,  ///< no port_type, or one the core does not know: discrete channels
    OMX_CLAP_PORT_MONO,         ///< CLAP_PORT_MONO
    OMX_CLAP_PORT_STEREO,       ///< CLAP_PORT_STEREO
    OMX_CLAP_PORT_SURROUND,     ///< CLAP_PORT_SURROUND: `map` names each channel
    OMX_CLAP_PORT_AMBISONIC     ///< CLAP_PORT_AMBISONIC: the ordering and the normalization name the channels
};

/** One audio port of a plugin as the core describes it, main or auxiliary, on either side. */
struct omx_clap_port
{
    clap_id id;                             ///< clap_audio_port_info.id
    char name[CLAP_NAME_SIZE];              ///< clap_audio_port_info.name, terminated
    uint32_t channels;                      ///< 1..OMX_HOSTED_STAGE_PORT_CHANNELS; 0 is no port
    uint32_t kind;                          ///< an omx_clap_port_kind
    uint8_t map[OMX_HOSTED_STAGE_PORT_CHANNELS];   ///< the CLAP surround ids, `channels` of them, for a surround port
    uint32_t ambisonic_ordering,            ///< clap_ambisonic_config_t.ordering, for an ambisonic port
             ambisonic_normalization;       ///< clap_ambisonic_config_t.normalization, for an ambisonic port
    clap_id in_place_pair;                  ///< clap_audio_port_info.in_place_pair: CLAP_INVALID_ID for none
    uint8_t ambisonic_assumed;              ///< 1 when the plugin did not say: no clap.ambisonic, or its get_config answered false, and the core read ACN/SN3D
};

/** the parameter ring is the hosted stage's; a record's id is the clap_id, its cookie what get_info returned */
#define omx_clap_param_record omx_hosted_param_record
#define omx_clap_param_queue omx_hosted_param_queue  ///< the parameter queue of the hosted core
#define omx_clap_queue_init omx_hosted_queue_init  ///< omx_hosted_queue_init
#define omx_clap_queue_push omx_hosted_queue_push  ///< omx_hosted_queue_push
#define omx_clap_queue_pending omx_hosted_queue_pending  ///< omx_hosted_queue_pending

/** the sysex messages one block may carry; a sysex past it is counted in sysex_dropped */
#define OMX_CLAP_SYSEX_PER_BLOCK        8u
/** the longest sysex the stage carries; a longer one is counted in notes_unmappable, never held past its block */
#define OMX_CLAP_SYSEX_MAX_BYTES        256u

/**
 * The slots at the end of a block's note list that only a release takes. A release is a message that ends sound: a note
 * off (or a note on with velocity 0), all sound off (controller 120), reset all controllers (121), all notes off and
 * the mode changes that imply it (123 to 127), and a sustain, sostenuto or hold pedal let go (64, 66, 69 below 64).
 * Every other message (a note on, an expression, a controller, a program change, a sysex) stops at
 * OMX_HOSTED_STAGE_NOTES_PER_BLOCK - OMX_CLAP_NOTES_RESERVED and is counted in notes_dropped; a release stops only when the
 * whole list is full and is counted in notes_dropped and releases_dropped. One list, written in arrival order, so the
 * plugin sees the survivors in the order and at the frames they came.
 */
#define OMX_CLAP_NOTES_RESERVED         (OMX_HOSTED_STAGE_NOTES_PER_BLOCK / 2u)

/** the pitch-bend range in semitones a stage starts with: MIDI's default, since RPN 0 (pitch bend sensitivity) is not tracked */
#define OMX_CLAP_BEND_SEMITONES_DEFAULT 2.0

/**
 * The note ids one stage holds at once. A CLAP-dialect note on takes a free id, its note off and its per-note
 * expressions carry it, and it is free again when the plugin reports CLAP_EVENT_NOTE_END for it, or, for a plugin that
 * never does, note_id_hold_frames after its note off. A note on with no free id is skipped and counted in
 * notes_skipped; its note off is then dropped, since nothing holds it.
 */
#define OMX_CLAP_NOTE_IDS               256u
/** how long after its note off an id waits for the plugin's NOTE_END before it may be taken again, in milliseconds */
#define OMX_CLAP_NOTE_ID_HOLD_MS        2000u
/** MPE's default pitch-bend range of a zone's member channels, in semitones (the MPE specification's default) */
#define OMX_CLAP_MPE_MEMBER_BEND_DEFAULT 48.0
/** MPE's default pitch-bend range of a zone's master channel, in semitones */
#define OMX_CLAP_MPE_MASTER_BEND_DEFAULT 2.0
/** key_id's mark of a key whose note on found no free id: its note off is dropped */
#define OMX_CLAP_NOTE_SKIPPED           (-2)
/** mpe_wanted's mark of a request the RT has not taken yet */
#define OMX_CLAP_MPE_WANTED             0x80000000u
/** The events of a plugin's note output one ring holds between two reads: a block's worth, the note events a block may hand
 * a plugin (OMX_HOSTED_STAGE_NOTES_PER_BLOCK); one past them is dropped and counted in the ring's `dropped`. */
#define OMX_CLAP_NOTE_OUT_DEPTH         OMX_HOSTED_STAGE_NOTES_PER_BLOCK

/** The MPE zone a CLAP-dialect input reads: none, the lower zone (master channel 1, members from 2 up) or the upper one
 * (master channel 16, members from 15 down). The MPE configuration message (RPN 6 on channel 1 or 16) sets it. */
enum omx_clap_mpe
{
    OMX_CLAP_MPE_OFF = 0,       ///< no zone: every channel is a plain MIDI channel
    OMX_CLAP_MPE_LOWER,         ///< master channel 1 (index 0), members 2 .. 1 + mpe_members
    OMX_CLAP_MPE_UPPER          ///< master channel 16 (index 15), members 15 .. 16 - mpe_members
};

/** One note id of the pool: free, held by a sounding key, or released and waiting for the plugin's NOTE_END. */
struct omx_clap_note_id
{
    uint8_t state;              ///< 0 free, 1 held (its key is down), 2 released (its note off sent)
    uint8_t channel;            ///< the channel of the note it names
    uint8_t key;                ///< the key of the note it names
    uint8_t pad;                ///< zero
    int64_t released_at;        ///< the frame its note off was sent at, in the stage's steady time
};

/** Every event the host hands a plugin ahead of a block besides the parameter writes */
union omx_clap_note
{
    clap_event_header_t header;     ///< the common header
    clap_event_note_t note;         ///< a CLAP note event
    clap_event_midi_t midi;         ///< a MIDI event
    clap_event_note_expression_t expr;  ///< a CLAP note expression: pitch bend and pressure in the CLAP dialect
    clap_event_midi_sysex_t sysex;  ///< a sysex message, its bytes in the stage's pool
    clap_event_midi2_t midi2;       ///< a MIDI 2.0 channel voice message, translated from MIDI 1.0
};

/** The RT stage of one hosted CLAP instance: the hosted core, the bound plugin, the block's events and the counters. */
struct omx_clap_stage
{
    // the hosted core, the head of the stage: the bounce, the legs, bypass, guards, fault and the counters
    struct omx_hosted_stage h;                          ///< the hosted core, at offset 0

    // bound by the control thread before publish (omx_clap_stage_init, omx_clap_bind)
    const clap_plugin_t *plugin;                        ///< the hosted plugin
    float *in_ptrs[OMX_HOSTED_STAGE_PORT_CHANNELS],            ///< what the main input buffer's data32 points at: the legs, then the rest
          *out_ptrs[OMX_HOSTED_STAGE_PORT_CHANNELS];           ///< what the main output buffer's data32 points at: the legs, then the rest
    clap_audio_buffer_t ain;                            ///< distinct from the outputs, over the bounce
    clap_audio_buffer_t *aout;                          ///< the main output, then one buffer per auxiliary output: aout_main alone
                                                        ///< until omx_clap_stage_aux_store hands it 1 + aux_cap of them (ABI 23)
    uint32_t n_aux;                                     ///< auxiliary output ports, after aout[0]
    float **aux_ptrs;                                   ///< aux_cap_channels: what each auxiliary output channel writes, the caller's
                                                        ///< buffer or its scratch block, port i's from aux_base[i]; NULL with no store
    uint32_t *aux_base;                                 ///< aux_cap: where each auxiliary output's channels start in aux_ptrs
    float **aux_scratch;                                ///< aux_cap_channels: each auxiliary output channel's own scratch block
    clap_event_param_value_t events[OMX_HOSTED_STAGE_EVENTS_PER_BLOCK];   ///< this block's parameter events
    uint32_t n_events;                                  ///< the events in `events`
    union omx_clap_note *notes;                         ///< OMX_HOSTED_STAGE_NOTES_PER_BLOCK: this block's notes, written ahead of it by
                                                        ///< the RT thread; NULL until omx_clap_stage_note_store binds them (ABI 23)
    uint32_t n_notes;                                   ///< the notes in `notes`
    uint8_t (*sysex_bytes)[OMX_CLAP_SYSEX_MAX_BYTES];   ///< OMX_CLAP_SYSEX_PER_BLOCK: the bytes this block's sysex slots point at
    uint32_t n_sysex;                                   ///< the sysex messages in `sysex_bytes`
    _Atomic uint32_t notes_visible;                     ///< 1 only while the plugin is inside process()
    uint32_t note_inputs;                               ///< 0 or 1 note input
    uint32_t note_dialect;                              ///< one CLAP_NOTE_DIALECT_*: how notes travel
    uint32_t note_dialects;                             ///< every dialect the note input's port declared, not just note_dialect
    double bend_semitones;                              ///< full-scale pitch bend as CLAP tuning, in semitones either way; the host sets it
                                                        ///< before arming, the RT reads it with no lock (default OMX_CLAP_BEND_SEMITONES_DEFAULT)
    clap_input_events_t in_events;                      ///< the input event list handed to process()
    clap_output_events_t out_events;                    ///< the counting sink handed to process()
    clap_process_t proc;                                ///< the process structure handed to the plugin
    struct omx_clap_param_queue queue;                  ///< the parameter writes waiting for the next block
    int64_t steady_time;                                ///< frames processed since activate; the RT and the warm-up advance it

    // control thread -> RT
    _Atomic uint32_t state;                             ///< enum omx_clap_state
    _Atomic uint32_t latency_frames;                    ///< published by the control thread after activate

    // RT-owned; the control thread reads them relaxed
    _Atomic uint32_t in_cycle;                          ///< 1 while omx_clap_run is under way
    uint32_t need_reset;                                ///< a steady bypass happened since the last process(): the RT marks it,
                                                        ///< the control thread resets the plugin at re-engage holding the role
    _Atomic uint32_t process_errors;                    ///< of which CLAP_PROCESS_ERROR returns
    _Atomic uint32_t constant_channels;                 ///< output channels the plugin reported constant, expanded
    _Atomic uint32_t events_delivered;                  ///< parameter events drained into process()
    _Atomic uint32_t notes_delivered;                   ///< note events handed to process()
    _Atomic uint32_t notes_dropped;                     ///< note events the block had no room for, releases included (OMX_CLAP_NOTES_RESERVED)
    _Atomic uint32_t sysex_dropped;                     ///< a sysex message past OMX_CLAP_SYSEX_PER_BLOCK
    _Atomic uint32_t notes_unmappable;                  ///< a channel message with no mapping into the plugin's dialect: counted, never silently dropped
    _Atomic uint32_t out_events_seen;                   ///< events the plugin pushed at the counting sink
    _Atomic uint32_t plugin_changed;                    ///< a CLAP_EVENT_PARAM_VALUE came back: read-back due
    _Atomic uint32_t resets;                            ///< reset() calls on re-engage, made by the control thread
    _Atomic uint32_t start_refused;                     ///< start_processing() answered false
    // ABI 5: in the stage's tail padding, so its size and every offset before it are unchanged
    _Atomic uint32_t releases_dropped;                  ///< of notes_dropped, the releases: past the whole list, OMX_HOSTED_STAGE_NOTES_PER_BLOCK

    // ABI 13: the wide bounce, bound by the control thread before publish (omx_clap_bind_wide) when a main port is wider
    // than the two legs; omx_clap_run_ports then carries every main channel through it
    float *wide_in[OMX_HOSTED_STAGE_PORT_CHANNELS],            ///< one block per main input channel: the caller's input is copied here
          *wide_out[OMX_HOSTED_STAGE_PORT_CHANNELS];           ///< one block per main output channel: the plugin writes here
    uint32_t wide;                                      ///< 1 while the wide bounce is bound: the main buffers are wide_in and wide_out
    // ABI 14: the auxiliary output channels bound to the caller's buffers (omx_clap_set_aux_out); 0 spares a block every
    // per-channel test of the auxiliary outputs' guard and silence
    uint32_t aux_bound_channels;                        ///< auxiliary output channels bound to the caller's buffers; 0 spares the guard
    // ABI 15: the pass-through placement (#270): the plugin declares no audio port, the main pair is the host's
    uint32_t passthrough;                               ///< 1: the plugin is handed no audio buffer; after it runs, the main input is
                                                        ///< copied onto the main output, so the lane passes through bit for bit
    // ABI 20, in the stage's tail padding, so its size and every offset before it are unchanged: every call into the
    // plugin goes through the guard (abi_guard.h), which puts back the callee-saved registers the plugin changed; the
    // guard that records the first change is the instance's, guard_off bytes after the stage (omx_clap_host_abi_clobber)
    uint32_t guard_off;                                 ///< bytes from the stage to the instance's guard; 0: a stage of its own,
                                                        ///< whose calls are guarded and not recorded
    // ABI 23: the stage holds only what its plugin declares (omx-clap#277). The auxiliary outputs' and the notes'
    // storage is the binder's, sized from the ports and note ports the plugin declares; a stage with none holds none
    clap_audio_buffer_t aout_main;                      ///< the main output's buffer while no auxiliary store is bound: aout points here
    uint32_t aux_cap;                                   ///< auxiliary output ports the bound store holds, 0 with none
    uint32_t aux_cap_channels;                          ///< auxiliary output channels the bound store holds, 0 with none
};

/** the guard that records the plugin's clobbers: the instance's, or NULL for a stage of its own (ABI 20) */
static inline struct omx_abi_guard *omx_clap_stage_guard(const struct omx_clap_stage *s)
{
    return s->guard_off ? (struct omx_abi_guard *)((char *)(uintptr_t)s + s->guard_off) : NULL;
}

/**
 * The bypass dry-path delay (#1, ABI 21): a commanded bypass's dry output lags the input by the published latency, so
 * bypass does not shift alignment against the rest of the chain's own compensation. One ring of `cap` frames per main
 * output channel, back to back. It lives at the instance's tail, after its guard and keeps_on, so the stage and every
 * field of the instance keep their offsets; the stage reaches it through guard_off (omx_clap_stage_bypass_delay). The
 * control thread arms it (omx_clap_bypass_delay_set); the RT only writes and reads the ring.
 * The RT writes every block into the ring, whatever state the stage is in: processed, wet or dry (omx_clap_bypass_feed,
 * omx_clap_bypass_side), held by the control thread or stopped (omx_clap_bypass_held), and silence for every block a
 * sleeping plugin skips (omx_clap_host_sleep_skip), so the block a bypass is commanded on already finds the input of the
 * frames before it there.
 * Invariant: a held stage's block reads the ring too, so the audio role alone does not keep the RT off it: `cap` does.
 * A block loads it first, inside its cycle bracket, and touches no other field while it is 0; the control thread stores
 * 0, waits the cycle under way out as it takes the role, changes the ring and stores the new `cap` last.
 * @invariant `delay-fits-its-ring`: `cap` is 0 or more than `frames`, and then `ring` holds `channels` rings of it.
 */
struct omx_clap_bypass_delay
{
    float *ring;        ///< `channels` rings of `cap` frames each, back to back; NULL while unarmed
    _Atomic uint32_t cap;   ///< frames each channel's ring holds: the delay plus one plus the slack (a block); 0 unarmed or shut
    uint32_t channels;  ///< channels the ring is sized for (the main output's)
    uint32_t frames;    ///< the delay applied, the latency last published; < cap
    uint32_t pos;       ///< RT-owned while `cap` is not 0: the next write slot, shared by every channel's ring
    uint32_t lagged;    ///< RT-owned while `cap` is not 0: 1 while the dry the stage delivered last was the delayed one
};

/** The instance's tail from its guard on (ABI 20 and 21), as omx-clap/host.h lays it out: where a stage finds its delay. */
struct omx_clap_guard_tail
{
    struct omx_abi_guard abi;                     ///< the instance's guard, guard_off bytes after its stage
    int keeps_on;                                 ///< the instance's keeps_on
    struct omx_clap_bypass_delay bypass_delay;    ///< the instance's bypass dry-path delay
    struct omx_msgring *extra_in;                 ///< the instance's property ring, NULL when it has none (ABI 22)
};

/** the input the host adds to the stage's list (its property sets), or NULL: none, or a stage of its own (ABI 22) */
static inline const struct omx_msgring *omx_clap_stage_extra_in(const struct omx_clap_stage *s)
{
    return s->guard_off ? *(struct omx_msgring *const *)((const char *)s + s->guard_off + offsetof(struct omx_clap_guard_tail, extra_in))
                        : NULL;
}

/** the bypass dry-path delay of the instance holding the stage, or NULL for a stage of its own (ABI 21) */
static inline struct omx_clap_bypass_delay *omx_clap_stage_bypass_delay(const struct omx_clap_stage *s)
{
    return s->guard_off ? (struct omx_clap_bypass_delay *)((char *)(uintptr_t)s + s->guard_off
                                                           + offsetof(struct omx_clap_guard_tail, bypass_delay))
                        : NULL;
}

/** The floats a ring for `frames` of delay on `channels` channels holds: 0 when either is 0, the delay unarmed. */
static inline size_t omx_clap_bypass_delay_floats(uint32_t channels, uint32_t frames)
{
    return frames && channels ? (size_t)(frames + 1u) * channels : 0u;
}

/**
 * The floats a ring with `slack` frames beyond the delay holds (#279): a block of up to `slack` frames is then written
 * whole and read whole, two copies per channel, because its writes cannot reach a sample its reads still need.
 */
static inline size_t omx_clap_bypass_delay_floats_slack(uint32_t channels, uint32_t frames, uint32_t slack)
{
    return frames && channels ? (size_t)(frames + 1u + slack) * channels : 0u;
}

/**
 * Control thread, holding the audio role of a delay whose `cap` it stored 0 in before it took it, or that no cycle runs on:
 * arm it on `ring`, omx_clap_bypass_delay_floats_slack(channels, frames, slack) zeroed floats the caller allocated, or
 * disarm it with NULL. Returns the ring it held, which the caller frees. Allocates and frees nothing.
 * PRE: `d` is not NULL and no block reads it.
 * POST: the delay is `ring`'s, empty, or unarmed without one or for no frame or no channel; `cap`, stored last, is what
 * lets the next block see it.
 */
static inline float *omx_clap_bypass_delay_set_slack(struct omx_clap_bypass_delay *d, float *ring, uint32_t channels, uint32_t frames,
                                                      uint32_t slack)
{
    const int armed = ring != NULL && omx_clap_bypass_delay_floats(channels, frames) != 0u;
    const uint32_t cap = armed ? frames + 1u + slack : 0u;
    float *old;

    CLAP_HOST_PRE(d != NULL, "bypass delay: one to arm");
    old = d->ring;
    atomic_store(&d->cap, 0u);
    d->ring = armed ? ring : NULL;
    d->channels = armed ? channels : 0u;
    d->frames = armed ? frames : 0u;
    d->pos = 0u;
    d->lagged = 0u;
    atomic_store(&d->cap, cap);
    CLAP_HOST_POST((d->ring != NULL) == (cap != 0u), "bypass delay: armed on a ring, or unarmed");
    return old;
}

/** omx_clap_bypass_delay_set_slack with no slack: a ring of the delay plus one, as before #280. */
static inline float *omx_clap_bypass_delay_set(struct omx_clap_bypass_delay *d, float *ring, uint32_t channels, uint32_t frames)
{
    return omx_clap_bypass_delay_set_slack(d, ring, channels, frames, 0u);
}

/** The channels of a MIDI input. */
#define OMX_CLAP_CHANNELS       16u
/** The keys of a MIDI channel. */
#define OMX_CLAP_KEYS           128u
/** A note's farthest TUNING either way, in semitones: CLAP's own range of the expression. */
#define OMX_CLAP_TUNING_MAX     120.0

/**
 * What one channel of a CLAP-dialect input last said for all its notes: a note that starts on the channel later begins
 * with it (MPE 1.0 §3.3, and a MIDI channel's own bend and pressure). Written and read by the RT; zeroed with its owner.
 * @invariant `kept-in-range`: `bend` is -1 to 1, `pressure` and `brightness` 0 to 1.
 */
struct omx_clap_channel_kept
{
    uint32_t have;                                      ///< OMX_CLAP_MPE_MASTER_*_BIT of the values below the channel has sent
    double bend;                                        ///< its last pitch bend, -1 to 1 of the range in force when a note takes it
    double pressure;                                    ///< its last channel pressure, 0 to 1
    double brightness;                                  ///< a zone's member: its last controller 74, 0 to 1
};

/**
 * Whether `k`, one channel's kept values or NULL, holds the structure's invariant.
 *
 * PRE: none
 * POST: none
 */
static inline int omx_clap_kept_holds(const struct omx_clap_channel_kept *k)
{
    return k == NULL || (k->bend >= -1.0 && k->bend <= 1.0 && k->pressure >= 0.0 && k->pressure <= 1.0 && k->brightness >= 0.0 &&
                         k->brightness <= 1.0);
}

/**
 * The note ids, the MPE zone and the note ends of one stage (ABI 6). They live beside the stage, at the end of the
 * instance, which binds them to its stage at activate (omx_clap_note_ids_bind). A stage fed through omx_clap_note_in has
 * none, and its notes go with note id -1.
 * @invariant `free-ids-within-the-pool`: `n_free` is at most OMX_CLAP_NOTE_IDS.
 */
struct omx_clap_note_ids
{
    struct omx_clap_stage *stage;                       ///< the stage whose notes carry the ids
    clap_output_events_t out_events;                    ///< the stage's sink that also reads NOTE_END; ctx is this structure
    uint32_t hold_frames;                               ///< frames after a note off an id waits for NOTE_END (the bind sets it)
    _Atomic uint32_t mpe_wanted;                        ///< ABI 6 to 8 consumers' single zone; unused from ABI 9, see struct omx_clap_mpe_zones
    uint32_t mpe;                                       ///< ABI 6 to 8: unused from ABI 9
    uint32_t mpe_members;                               ///< ABI 6 to 8: unused from ABI 9
    struct omx_clap_channel_kept *kept;                 ///< OMX_CLAP_CHANNELS channels' last values, in the owner's storage; NULL: none are kept
    double mpe_member_bend;                             ///< ABI 6 to 8: unused from ABI 9
    uint8_t rpn[16][2];                                 ///< the RPN each channel selected (controllers 101, 100); 127 none
    int32_t chan_id[16];                                ///< the id of the newest note held on each channel, -1 none: an MPE member's note
    int32_t key_id[16][128];                            ///< the id each held key sounds under; -1 none, OMX_CLAP_NOTE_SKIPPED its note on was skipped
    struct omx_clap_note_id ids[OMX_CLAP_NOTE_IDS];     ///< the pool
    uint16_t free_ids[OMX_CLAP_NOTE_IDS];               ///< the free ids, a stack
    uint32_t n_free;                                    ///< the ids on the stack: OMX_CLAP_NOTE_IDS - n_free notes sound or end
    _Atomic uint32_t notes_skipped;                     ///< note ons with no free id: skipped, and their note offs dropped
    _Atomic uint32_t notes_ended;                       ///< ids the plugin's NOTE_END freed
    _Atomic uint32_t ids_expired;                       ///< ids taken back after their hold with no NOTE_END
};

/** The two MPE zones: index 0 the lower (master channel 1, members from 2 up), 1 the upper (master channel 16, members from 15 down). */
#define OMX_CLAP_MPE_ZONES              2u
/** master_have: the zone's master has sent a pitch bend since the zone was set */
#define OMX_CLAP_MPE_MASTER_BEND_BIT    1u
/** master_have: the zone's master has sent a channel pressure since the zone was set */
#define OMX_CLAP_MPE_MASTER_PRESSURE_BIT 2u
/** master_have: the zone's master has sent a controller 74 since the zone was set */
#define OMX_CLAP_MPE_MASTER_BRIGHTNESS_BIT 4u

/** One MPE zone: its member channels (0: the zone does not exist), its bend ranges and the master's last values. */
struct omx_clap_mpe_zone
{
    uint32_t members;                                   ///< the zone's member channels, 0 none (no zone) or 1 to 15
    uint32_t master_have;                                ///< OMX_CLAP_MPE_MASTER_*_BIT of the values below the master has sent since the zone was set
    double master_bend;                                 ///< the master channel's bend range in semitones (RPN 0 on the master)
    double member_bend;                                 ///< the member channels' bend range in semitones (RPN 0 on a member)
    double master_tuning;                               ///< the master's last bend, in semitones
    double master_pressure;                             ///< the master's last channel pressure, 0 to 1
    double master_brightness;                           ///< the master's last controller 74, 0 to 1
};

/**
 * The MPE zones of one input (ABI 9): a lower and an upper zone held together. struct omx_clap_note_ids grew past its
 * place in the instance for ABI 6 and 7, so the zones live in their own structure, appended to the instance. Zeroed
 * with its owner; a zone takes its bend defaults when omx_clap_mpe_take sets it.
 */
struct omx_clap_mpe_zones
{
    _Atomic uint32_t wanted[OMX_CLAP_MPE_ZONES];        ///< control thread -> RT: a zone to take, OMX_CLAP_MPE_WANTED | members << 8
    struct omx_clap_mpe_zone zone[OMX_CLAP_MPE_ZONES];  ///< the lower zone, then the upper
};

/** One event of a plugin's note output, as its MIDI message: what omx_clap_note_out_take hands the reader. */
struct omx_clap_note_out_event
{
    int64_t frame;                                      ///< its frame since activate, in the stage's steady time: the block's first frame plus `time`
    uint32_t time;                                      ///< the frame in its block the plugin gave it, not clamped to the block
    uint8_t size;                                       ///< the bytes of the message, 1 to 3
    uint8_t data[3];                                    ///< the MIDI message
};

/**
 * A plugin's note output (ABI 7): a lock-free single-producer, single-consumer ring of MIDI messages. The plugin's
 * output event list fills it inside process() on the audio role (omx_clap_note_out_push); one reader empties it
 * (omx_clap_note_out_take), the audio role right after the block in the same cycle, or one other thread. Nothing in it
 * allocates, locks or calls out. Zeroed with its owner; never reset while either side may run.
 */
struct omx_clap_note_out
{
    _Atomic uint32_t head;                              ///< consumer: the next event to take
    _Atomic uint32_t tail;                              ///< producer: the next slot to fill
    _Atomic uint32_t dropped;                           ///< events the ring had no room for
    _Atomic uint32_t unmapped;                          ///< events with no MIDI form here: a note expression, a sysex, a MIDI 2
                                                        ///< event, another port's, a note with no single key or channel
    struct omx_clap_note_out_event ring[OMX_CLAP_NOTE_OUT_DEPTH];  ///< the events
};

_Static_assert((OMX_CLAP_NOTE_OUT_DEPTH & (OMX_CLAP_NOTE_OUT_DEPTH - 1u)) == 0, "the note output ring is a power of two");

/**
 * The audio inputs of a stage with auxiliary inputs: the process list, the main input first when the plugin has one,
 * then the auxiliary inputs in port order; a source's list starts at the first auxiliary input. The instance holds it
 * beside its stage (aux_list), and omx_clap_bind_ports_aux points the stage's process structure at it.
 */
struct omx_clap_aux_in
{
    clap_audio_buffer_t *ains;                          ///< 1 + cap: the main input (when there is one), then one per auxiliary input
    uint32_t n_aux_in;                                  ///< auxiliary input ports, after the main one
    float **aux_in_ptrs;                                ///< cap_channels: what each auxiliary input channel reads, the caller's
                                                        ///< buffer or the silence, port i's from aux_in_base[i]
    uint32_t *aux_in_base;                              ///< cap: where each auxiliary input's channels start in aux_in_ptrs
    float *aux_silence[2];                              ///< the zeroed block every unbound auxiliary input channel reads, twice
    uint32_t cap;                                       ///< auxiliary input ports the store holds (omx_clap_aux_in_store), 0 none
    uint32_t cap_channels;                              ///< auxiliary input channels the store holds, 0 none
};

/** The storage of a note input for one stage (ABI 23): a block's notes and the bytes its sysex slots point at. The binder
 * gives it to a stage whose plugin declares a note input (omx_clap_stage_note_store); a stage without one holds none. */
struct omx_clap_note_store
{
    union omx_clap_note notes[OMX_HOSTED_STAGE_NOTES_PER_BLOCK];            ///< a block's notes
    uint8_t sysex_bytes[OMX_CLAP_SYSEX_PER_BLOCK][OMX_CLAP_SYSEX_MAX_BYTES];  ///< the bytes its sysex slots point at
};

_Static_assert(offsetof(struct omx_clap_stage, h) == 0, "the hosted core heads the CLAP stage");
_Static_assert(sizeof(struct omx_clap_stage) <= 1u << 13, "stage within 8 KiB: its auxiliary ports' and note input's storage is the binder's, sized to what the plugin declares (ABI 23)");


/*
************************************************************************************************************************
*           THE EVENT LISTS
************************************************************************************************************************
*/

/** The notes the plugin sees: this block's while it is inside process(), none otherwise. */
static inline uint32_t omx_clap_notes_in_view(const struct omx_clap_stage *s)
{
    return atomic_load_explicit(&s->notes_visible, memory_order_acquire) ? s->n_notes : 0;
}

/** The input event list's size: the parameter events, then the visible notes. */
static inline uint32_t omx_clap_in_size(const struct clap_input_events *list)
{
    const struct omx_clap_stage *s = (const struct omx_clap_stage *)list->ctx;

    return s->n_events + omx_clap_notes_in_view(s);
}

/** The input event list's event at `index`: the parameter events, then the visible notes. */
static inline const clap_event_header_t *omx_clap_in_get(const struct clap_input_events *list, uint32_t index)
{
    const struct omx_clap_stage *s = (const struct omx_clap_stage *)list->ctx;

    if (index < s->n_events)
        return &s->events[index].header;
    index -= s->n_events;
    return index < omx_clap_notes_in_view(s) ? &s->notes[index].header : NULL;
}

static inline bool omx_clap_out_push(const struct clap_output_events *list, const clap_event_header_t *event)
{
    struct omx_clap_stage *s = (struct omx_clap_stage *)list->ctx;

    omx_hosted_count(&s->out_events_seen, 1);
    if (event != NULL && event->space_id == CLAP_CORE_EVENT_SPACE_ID && event->type == CLAP_EVENT_PARAM_VALUE)
        atomic_store_explicit(&s->plugin_changed, 1u, memory_order_relaxed);
    return true;    ///< accepted and counted; nothing is stored on the RT
}


/*
************************************************************************************************************************
*           NOTE IDS
************************************************************************************************************************
*/

/** PRE: no block reads `n`. POST: every id is free.
 * Control thread, holding the audio role (or before the first block): every id free and no key held; the MPE zones
 * (struct omx_clap_mpe_zones, kept beside the ids) and the channels' last values (`kept`) are not touched: a player's
 * hands have not moved. omx_clap_note_ids_bind calls it; the host calls it again when it resets the plugin,
 * whose voices are then gone. */
static inline void omx_clap_note_ids_reset(struct omx_clap_note_ids *n)
{
    uint32_t i, k;

    CLAP_HOST_PRE(n != NULL, "note ids reset: ids to free");
    for (i = 0; i < 16; i++)
    {
        n->rpn[i][0] = n->rpn[i][1] = 127;
        n->chan_id[i] = -1;
        for (k = 0; k < 128; k++)
            n->key_id[i][k] = -1;
    }
    memset(n->ids, 0, sizeof(n->ids));
    for (i = 0; i < OMX_CLAP_NOTE_IDS; i++)
        n->free_ids[i] = (uint16_t)(OMX_CLAP_NOTE_IDS - 1u - i);    // popped from the top: id 0 first
    n->n_free = OMX_CLAP_NOTE_IDS;
    CLAP_HOST_POST(n->n_free == OMX_CLAP_NOTE_IDS, "note ids reset: every id is free");
}

/** RT: forget id `id` wherever a key or a channel still names it. */
static inline void omx_clap_note_id_unmap(struct omx_clap_note_ids *n, int32_t id)
{
    const struct omx_clap_note_id *e = &n->ids[id];

    if (n->key_id[e->channel][e->key] == id)
        n->key_id[e->channel][e->key] = -1;
    if (n->chan_id[e->channel] == id)
        n->chan_id[e->channel] = -1;
}

/** RT: id `id` is free again: its voice ended, or its hold ran out. */
static inline void omx_clap_note_id_free(struct omx_clap_note_ids *n, int32_t id)
{
    if (n->ids[id].state == 0)
        return;
    omx_clap_note_id_unmap(n, id);
    n->ids[id].state = 0;
    n->free_ids[n->n_free++] = (uint16_t)id;
}

/** RT: a free id for a note on channel `channel`, key `key`, or -1 when none is free. Only when the stack is empty, a
 * released id whose hold has run out by `now` is taken back (counted in ids_expired). Bounded: one pass over the pool. */
static inline int32_t omx_clap_note_id_take(struct omx_clap_note_ids *n, uint8_t channel, uint8_t key, int64_t now)
{
    int32_t id;

    if (n->n_free == 0)
        for (uint32_t i = 0; i < OMX_CLAP_NOTE_IDS; i++)
            if (n->ids[i].state == 2 && now - n->ids[i].released_at >= (int64_t)n->hold_frames)
            {
                omx_clap_note_id_free(n, (int32_t)i);
                omx_hosted_count(&n->ids_expired, 1);
            }
    if (n->n_free == 0)
        return -1;
    id = n->free_ids[--n->n_free];
    n->ids[id].state = 1;
    n->ids[id].channel = channel;
    n->ids[id].key = key;
    return id;
}

/** RT: id `id`'s note off was sent at `now`: it no longer names its key, and waits for NOTE_END or its hold. */
static inline void omx_clap_note_id_release(struct omx_clap_note_ids *n, int32_t id, int64_t now)
{
    if (n->ids[id].state != 1)
        return;
    omx_clap_note_id_unmap(n, id);
    n->ids[id].state = 2;
    n->ids[id].released_at = now;
}

/** RT: whether `id`, in use, names the note of channel `channel` and key `key` (-1 in either: any) */
static inline int omx_clap_note_id_names(const struct omx_clap_note_id *id, int16_t channel, int16_t key)
{
    return id->state != 0 && (channel < 0 || id->channel == channel) && (key < 0 || id->key == key);
}

/** RT: whether a note the ids name may still sound at steady time `now`: one held, or released less than hold_frames
 * ago with no NOTE_END yet. A stage with no ids bound (hold_frames 0) has none. */
static inline int omx_clap_note_ids_live(const struct omx_clap_note_ids *n, int64_t now)
{
    if (!n || n->n_free == OMX_CLAP_NOTE_IDS || n->hold_frames == 0)
        return 0;
    for (uint32_t i = 0; i < OMX_CLAP_NOTE_IDS; i++)
        if (n->ids[i].state == 1 || (n->ids[i].state == 2 && now - n->ids[i].released_at < (int64_t)n->hold_frames))
            return 1;
    return 0;
}

/** RT, inside process(): the plugin's CLAP_EVENT_NOTE_END. Its id is freed when the id still names the note the event
 * names (its channel and key, -1 in either matching any): an id whose hold ran out may already name a new note, and a
 * late NOTE_END for the old voice must not take the id from the one that sounds. With no id (-1), every id of its
 * channel and key is freed (-1 in either: every channel or every key). An id the host never gave is ignored. */
static inline void omx_clap_note_end(struct omx_clap_note_ids *n, const clap_event_note_t *e)
{
    if (e->note_id >= 0)
    {
        if ((uint32_t)e->note_id < OMX_CLAP_NOTE_IDS && omx_clap_note_id_names(&n->ids[e->note_id], e->channel, e->key))
        {
            omx_clap_note_id_free(n, e->note_id);
            omx_hosted_count(&n->notes_ended, 1);
        }
        return;
    }
    for (uint32_t i = 0; i < OMX_CLAP_NOTE_IDS; i++)
    {
        if (!omx_clap_note_id_names(&n->ids[i], e->channel, e->key))
            continue;
        omx_clap_note_id_free(n, (int32_t)i);
        omx_hosted_count(&n->notes_ended, 1);
    }
}

/** The output event list of a stage with note ids: every event goes on to the stage's own sink (s->out_events, which
 * counts it, raises plugin_changed on a value, and in libomx-clap's instance also keeps the plugin's values and
 * gestures), and a CLAP_EVENT_NOTE_END frees the id it names. Nothing else is stored on the RT. */
static inline bool omx_clap_out_push_ids(const struct clap_output_events *list, const clap_event_header_t *event)
{
    struct omx_clap_note_ids *n = (struct omx_clap_note_ids *)list->ctx;
    const clap_output_events_t *sink = &n->stage->out_events;

    sink->try_push(sink, event);
    if (event != NULL && event->space_id == CLAP_CORE_EVENT_SPACE_ID && event->type == CLAP_EVENT_NOTE_END &&
        event->size >= sizeof(clap_event_note_t))
        omx_clap_note_end(n, (const clap_event_note_t *)event);
    return true;    ///< accepted and counted
}

/**
 * Control thread, after omx_clap_bind_ports (which points process() at the stage's own sink) and before the stage is
 * armed: give stage `s` the note ids `n` (zeroed before the first bind), every id free, the hold `hold_frames` long (OMX_CLAP_NOTE_ID_HOLD_MS at the
 * activated rate). process() then hands the plugin n's sink, which reads NOTE_END and passes every event on to the
 * stage's sink, so a sink put in s->out_events before the bind still sees them all; feed the stage through
 * omx_clap_note_in_ids with `n`.
 */
static inline void omx_clap_note_ids_bind(struct omx_clap_note_ids *n, struct omx_clap_stage *s, uint32_t hold_frames)
{
    omx_clap_note_ids_reset(n);
    n->stage = s;
    n->hold_frames = hold_frames;
    n->out_events.ctx = n;
    n->out_events.try_push = omx_clap_out_push_ids;
    s->proc.out_events = &n->out_events;
}

/** Any thread: ask for MPE zone `zone` (enum omx_clap_mpe) with `members` member channels (1 to 15), as an MPE
 * configuration message would set it; the RT takes it ahead of the next message it reads. The other zone is not asked
 * about, but yields channels to this one as the configuration message makes it (omx_clap_mpe_take). `members` 0 ends
 * the zone; OMX_CLAP_MPE_OFF ends both. */
static inline void omx_clap_mpe_zones_want(struct omx_clap_mpe_zones *z, uint32_t zone, uint32_t members)
{
    if (zone == OMX_CLAP_MPE_OFF || zone > OMX_CLAP_MPE_UPPER)
    {
        atomic_store_explicit(&z->wanted[0], OMX_CLAP_MPE_WANTED, memory_order_release);
        atomic_store_explicit(&z->wanted[1], OMX_CLAP_MPE_WANTED, memory_order_release);
        return;
    }
    if (members > 15)
        members = 15;
    atomic_store_explicit(&z->wanted[zone - 1u], OMX_CLAP_MPE_WANTED | members << 8, memory_order_release);
}


/*
************************************************************************************************************************
*           NOTE OUTPUT
************************************************************************************************************************
*/

/**
 * RT, inside process(): one event the plugin pushed at its output list, kept in `o` when it is note output. A note on,
 * note off or choke of note port 0 becomes its MIDI message (omx_clap_note_midi), a CLAP_EVENT_MIDI of port 0 is kept
 * at its length (omx_clap_midi_size); a note expression, a sysex, a MIDI 2 event and a note or MIDI event that has no
 * such form are counted in `unmapped`. Any other event (a NOTE_END, which tells the host a voice of its input ended, a
 * parameter's, the transport) is no note output and is left alone. `block_start` is the block's first frame in the
 * stage's steady time. A full ring drops the event and counts it: the plugin is never refused or made to wait.
 */
static inline void omx_clap_note_out_push(struct omx_clap_note_out *o, const clap_event_header_t *h, int64_t block_start)
{
    struct omx_clap_note_out_event *slot;
    uint8_t m[3] = { 0, 0, 0 };
    uint32_t size = 0, head, tail;

    if (h == NULL || h->space_id != CLAP_CORE_EVENT_SPACE_ID)
        return;
    switch (h->type)
    {
        case CLAP_EVENT_NOTE_ON:
        case CLAP_EVENT_NOTE_OFF:
        case CLAP_EVENT_NOTE_CHOKE:
            size = omx_clap_note_midi(h, m);
            break;
        case CLAP_EVENT_MIDI:
            if (h->size >= sizeof(clap_event_midi_t) && ((const clap_event_midi_t *)h)->port_index == 0)
            {
                memcpy(m, ((const clap_event_midi_t *)h)->data, sizeof(m));
                size = omx_clap_midi_size(m[0]);
            }
            break;
        case CLAP_EVENT_NOTE_EXPRESSION:
        case CLAP_EVENT_MIDI_SYSEX:
        case CLAP_EVENT_MIDI2:
            break;
        default:
            return;
    }
    if (size == 0)
    {
        omx_hosted_count(&o->unmapped, 1);
        return;
    }
    tail = atomic_load_explicit(&o->tail, memory_order_relaxed);
    head = atomic_load_explicit(&o->head, memory_order_acquire);
    if (tail - head >= OMX_CLAP_NOTE_OUT_DEPTH)
    {
        omx_hosted_count(&o->dropped, 1);
        return;
    }
    slot = &o->ring[tail & (OMX_CLAP_NOTE_OUT_DEPTH - 1u)];
    slot->frame = block_start + (int64_t)h->time;
    slot->time = h->time;
    slot->size = (uint8_t)size;
    slot->data[0] = m[0];
    slot->data[1] = m[1];
    slot->data[2] = m[2];
    atomic_store_explicit(&o->tail, tail + 1u, memory_order_release);
}

/** The ring's one reader: take up to `capacity` events of `o` into `events`, oldest first, and free their slots. Returns
 * how many; 0 when it is empty. No allocation, no lock, no call out: safe on the audio role. */
static inline uint32_t omx_clap_note_out_take(struct omx_clap_note_out *o, struct omx_clap_note_out_event *events, uint32_t capacity)
{
    uint32_t head = atomic_load_explicit(&o->head, memory_order_relaxed);
    const uint32_t tail = atomic_load_explicit(&o->tail, memory_order_acquire);
    uint32_t n = 0;

    while (head != tail && n < capacity)
        events[n++] = o->ring[head++ & (OMX_CLAP_NOTE_OUT_DEPTH - 1u)];
    atomic_store_explicit(&o->head, head, memory_order_release);
    return n;
}


/*
************************************************************************************************************************
*           THE CONTROL THREAD'S SIDE OF THE STAGE
************************************************************************************************************************
*/

/**
 * Control thread, before create_plugin: zero the stage and bind its memory. Returns -1 (stage unusable) unless the four
 * bounce buffers are present and distinct and the ring's records are a power-of-two capacity.
 */
static inline int omx_clap_stage_init(struct omx_clap_stage *s, const struct omx_hosted_bounce *bounce,
                                      struct omx_clap_param_record *recs, uint32_t rec_cap)
{
    if (omx_hosted_stage_init(s, sizeof(*s), bounce) != 0)
        return -1;
    if (omx_clap_queue_init(&s->queue, recs, rec_cap) != 0)
        return -1;
    s->passthrough = 0;
    s->aout = &s->aout_main;                // no auxiliary output store yet: the main output's buffer alone
    s->in_ptrs[0] = s->h.in_l;
    s->in_ptrs[1] = s->h.in_r;
    s->out_ptrs[0] = s->h.out_l;
    s->out_ptrs[1] = s->h.out_r;
    s->bend_semitones = OMX_CLAP_BEND_SEMITONES_DEFAULT;
    s->in_events.ctx = s;
    s->in_events.size = omx_clap_in_size;
    s->in_events.get = omx_clap_in_get;
    s->out_events.ctx = s;
    s->out_events.try_push = omx_clap_out_push;
    return 0;
}

/**
 * Control thread, after init and before omx_clap_bind_aux (ABI 23): the storage of the auxiliary outputs the plugin
 * declares, `ports` of them over `channels` channels in all: `aout` 1 + ports buffers, `ptrs` and `scratch` `channels`
 * slots each and `base` `ports`, all the caller's and alive while the stage is. Sized to what the plugin declares, never
 * to OMX_HOSTED_STAGE_AUX_OUTPUTS x OMX_HOSTED_STAGE_PORT_CHANNELS: a plugin with no auxiliary output binds none and
 * the stage keeps its main output's buffer alone. Returns -1, binding nothing, on a store with a slot missing.
 */
static inline int omx_clap_stage_aux_store(struct omx_clap_stage *s, clap_audio_buffer_t *aout, float **ptrs, float **scratch,
                                           uint32_t *base, uint32_t ports, uint32_t channels)
{
    if (s == NULL || ports > OMX_HOSTED_STAGE_AUX_OUTPUTS || channels > OMX_HOSTED_STAGE_AUX_OUTPUTS * OMX_HOSTED_STAGE_PORT_CHANNELS
        || (ports && (aout == NULL || base == NULL)) || (channels && (ptrs == NULL || scratch == NULL)))
        return -1;
    if (ports == 0)
    {
        s->aout = &s->aout_main;
        s->aux_ptrs = s->aux_scratch = NULL;
        s->aux_base = NULL;
        s->aux_cap = s->aux_cap_channels = 0;
        s->n_aux = 0;
        return 0;
    }
    aout[0] = s->aout[0];
    s->aout = aout;
    s->aux_ptrs = ptrs;
    s->aux_scratch = scratch;
    s->aux_base = base;
    s->aux_cap = ports;
    s->aux_cap_channels = channels;
    return 0;
}

/** Control thread, after init and before the first block (ABI 23): give the stage the storage of its note input, `store`,
 * the caller's and alive while the stage is, or none with NULL. A stage with a note input and no store takes no note:
 * each is counted in notes_dropped. */
static inline void omx_clap_stage_note_store(struct omx_clap_stage *s, struct omx_clap_note_store *store)
{
    s->notes = store ? store->notes : NULL;
    s->sysex_bytes = store ? store->sysex_bytes : NULL;
    s->n_notes = 0;
    s->n_sysex = 0;
}

/**
 * Control thread, after init and omx_clap_stage_aux_store: the plugin's auxiliary output ports `ports` (up to the store's aux_cap of them, each
 * 1..OMX_HOSTED_STAGE_PORT_CHANNELS channels), `scratch[k]` one block for each of their channels in port order: the plugin
 * writes its scratch and nothing reads it until the caller hands a port its own buffers (omx_clap_set_aux_out). Returns
 * -1 on a width or a count the stage cannot hold.
 */
static inline int omx_clap_bind_aux(struct omx_clap_stage *s, float *const *scratch, uint32_t count,
                                    const struct omx_clap_port *ports)
{
    uint32_t i, c, k = 0;

    if (count > s->aux_cap || (count && (scratch == NULL || ports == NULL)))
        return -1;
    for (i = 0; i < count; i++)
    {
        if (ports[i].channels == 0 || ports[i].channels > OMX_HOSTED_STAGE_PORT_CHANNELS
            || k + ports[i].channels > s->aux_cap_channels)
            return -1;
        s->aux_base[i] = k;
        for (c = 0; c < ports[i].channels; c++, k++)
        {
            if (scratch[k] == NULL)
                return -1;
            s->aux_scratch[k] = scratch[k];
            s->aux_ptrs[k] = scratch[k];
        }
        s->aout[1 + i].data32 = &s->aux_ptrs[s->aux_base[i]];
        s->aout[1 + i].data64 = NULL;
        s->aout[1 + i].channel_count = ports[i].channels;
        s->aout[1 + i].latency = 0;
        s->aout[1 + i].constant_mask = 0;
    }
    s->n_aux = count;
    s->aux_bound_channels = 0;
    return 0;
}

/**
 * Control thread, with no cycle running: point auxiliary output `port`'s `channels` channels at the caller's buffers
 * `bufs`, or back at its scratch when `bufs` is NULL. `port` and `channels` are the bound port's.
 */
static inline void omx_clap_set_aux_out(struct omx_clap_stage *s, uint32_t port, uint32_t channels, float *const *bufs)
{
    const uint32_t base = s->aux_base[port];
    uint32_t c;

    for (c = 0; c < channels; c++)
    {
        const int was = s->aux_ptrs[base + c] != s->aux_scratch[base + c];

        s->aux_ptrs[base + c] = bufs && bufs[c] ? bufs[c] : s->aux_scratch[base + c];
        s->aux_bound_channels += (uint32_t)(s->aux_ptrs[base + c] != s->aux_scratch[base + c]) - (uint32_t)was;
    }
}

/**
 * Control thread, with no cycle running: point auxiliary input `port`'s `channels` channels at the caller's buffers
 * `bufs`, or back at the silence when `bufs` is NULL. `port` and `channels` are the bound port's.
 */
static inline void omx_clap_set_aux_in(struct omx_clap_aux_in *a, uint32_t port, uint32_t channels, float *const *bufs)
{
    const uint32_t base = a->aux_in_base[port];
    uint32_t c;

    for (c = 0; c < channels; c++)
        a->aux_in_ptrs[base + c] = bufs && bufs[c] ? bufs[c] : a->aux_silence[0];
}

/**
 * Control thread, before omx_clap_bind_aux_in (ABI 23): the storage of the auxiliary inputs the plugin declares, `ports`
 * of them over `channels` channels in all: `ains` 1 + ports buffers, `ptrs` `channels` slots and `base` `ports`, all the
 * caller's and alive while the list is. A plugin with no auxiliary input binds none. Returns -1, binding nothing, on a
 * store with a slot missing.
 */
static inline int omx_clap_aux_in_store(struct omx_clap_aux_in *a, clap_audio_buffer_t *ains, float **ptrs, uint32_t *base,
                                        uint32_t ports, uint32_t channels)
{
    if (a == NULL || ports > OMX_HOSTED_STAGE_AUX_INPUTS || channels > OMX_HOSTED_STAGE_AUX_INPUTS * OMX_HOSTED_STAGE_PORT_CHANNELS
        || (ports && (ains == NULL || base == NULL)) || (channels && ptrs == NULL))
        return -1;
    a->ains = ports ? ains : NULL;
    a->aux_in_ptrs = ports ? ptrs : NULL;
    a->aux_in_base = ports ? base : NULL;
    a->cap = ports;
    a->cap_channels = ports ? channels : 0;
    a->n_aux_in = 0;
    return 0;
}

/**
 * Control thread, after omx_clap_aux_in_store and before the first block: the plugin's auxiliary input ports `ports` (up to
 * the store's cap of them, each 1..OMX_HOSTED_STAGE_PORT_CHANNELS channels). `silence` is a zeroed block every channel
 * reads until the caller binds its own; `bound` holds the caller's buffers, port i's channels from `base[i]` (NULL: none
 * bound, or a channel NULL: that one unbound), and `base` is NULL exactly when `bound` is. Returns -1 on a width or a
 * count the stage cannot hold.
 */
static inline int omx_clap_bind_aux_in(struct omx_clap_aux_in *a, float *silence, uint32_t count,
                                       const struct omx_clap_port *ports, float *const *bound, const uint32_t *base)
{
    uint32_t i, k = 0;

    if (count > a->cap || (count && ports == NULL) || silence == NULL || (bound == NULL) != (base == NULL))
        return -1;
    a->aux_silence[0] = silence;
    a->aux_silence[1] = silence;
    for (i = 0; i < count; i++)
    {
        if (ports[i].channels == 0 || ports[i].channels > OMX_HOSTED_STAGE_PORT_CHANNELS
            || k + ports[i].channels > a->cap_channels)
            return -1;
        a->aux_in_base[i] = k;
        omx_clap_set_aux_in(a, i, ports[i].channels, bound ? &bound[base[i]] : NULL);
        a->ains[1 + i].data32 = &a->aux_in_ptrs[k];
        a->ains[1 + i].data64 = NULL;
        a->ains[1 + i].channel_count = ports[i].channels;
        a->ains[1 + i].latency = 0;
        a->ains[1 + i].constant_mask = 0;
        k += ports[i].channels;
    }
    a->n_aux_in = count;
    return 0;
}

/**
 * Control thread, after init and before omx_clap_bind_ports_aux: bind the wide bounce, `ins[c]` one block of max_block
 * frames for each of the `n_in` main input channels (0 for a source) and `outs[c]` one for each of the `n_out` main
 * output channels, every block distinct from the caller's buffers. The main buffers are then these blocks and
 * omx_clap_run_ports carries every channel through them. Returns -1, binding nothing, on a width past
 * OMX_HOSTED_STAGE_PORT_CHANNELS, no output or a channel with no block.
 */
static inline int omx_clap_bind_wide(struct omx_clap_stage *s, float *const *ins, uint32_t n_in, float *const *outs, uint32_t n_out)
{
    uint32_t c;

    if (s == NULL || n_in > OMX_HOSTED_STAGE_PORT_CHANNELS || n_out < 1 || n_out > OMX_HOSTED_STAGE_PORT_CHANNELS || (n_in && ins == NULL) || outs == NULL)
        return -1;
    for (c = 0; c < n_in; c++)
        if (ins[c] == NULL)
            return -1;
    for (c = 0; c < n_out; c++)
        if (outs[c] == NULL)
            return -1;
    for (c = 0; c < n_in; c++)
        s->wide_in[c] = ins[c];
    for (c = 0; c < n_out; c++)
        s->wide_out[c] = outs[c];
    s->wide = 1;
    return 0;
}

/**
 * Control thread, after init and activate: bind the plugin and its main port widths, `n_in` 0 (a source) up to
 * OMX_HOSTED_STAGE_PORT_CHANNELS and `n_out` 1 up to OMX_HOSTED_STAGE_PORT_CHANNELS, and its auxiliary inputs `aux` as
 * omx_clap_bind_aux_in bound them (NULL: none). The first two channels of each side are the hosted core's legs, which
 * carry at most two (h.n_in, h.n_out); a channel past them is the caller's to point in_ptrs and out_ptrs at before
 * this call. A stage with the wide bounce bound (omx_clap_bind_wide) has its main buffers over wide_in and wide_out
 * instead, every channel of them bound. The audio buffers point at the bounce once, the addresses never move, and every
 * fixed field of clap_process_t is set here, so the RT writes only frames_count and steady_time. A stage marked
 * passthrough (a plugin with no audio port at all, #270) keeps the pair on the bounce as any effect but hands the plugin
 * no audio buffer: its process sees no port, and the block copies the input onto the output after it.
 */
static inline int omx_clap_bind_ports_aux(struct omx_clap_stage *s, const clap_plugin_t *plugin, uint32_t n_in, uint32_t n_out,
                                          struct omx_clap_aux_in *aux)
{
    clap_audio_buffer_t *main_in;
    float **ins, **outs;

    if (s == NULL || plugin == NULL || plugin->process == NULL)
        return -1;
    if (n_in > OMX_HOSTED_STAGE_PORT_CHANNELS || n_out < 1 || n_out > OMX_HOSTED_STAGE_PORT_CHANNELS)
        return -1;
    ins = s->wide ? s->wide_in : s->in_ptrs;
    outs = s->wide ? s->wide_out : s->out_ptrs;
    for (uint32_t c = s->wide ? 0 : 2; c < n_in; c++)
        if (ins[c] == NULL)
            return -1;
    for (uint32_t c = s->wide ? 0 : 2; c < n_out; c++)
        if (outs[c] == NULL)
            return -1;
    if (aux && aux->n_aux_in == 0)
        aux = NULL;
    main_in = aux ? &aux->ains[0] : &s->ain;
    s->plugin = plugin;
    s->h.n_in = n_in < 2 ? n_in : 2;
    s->h.n_out = n_out < 2 ? n_out : 2;
    main_in->data32 = ins;
    main_in->data64 = NULL;
    main_in->channel_count = n_in;
    main_in->latency = 0;
    main_in->constant_mask = 0;
    s->aout[0].data32 = outs;
    s->aout[0].data64 = NULL;
    s->aout[0].channel_count = n_out;
    s->aout[0].latency = 0;
    s->aout[0].constant_mask = 0;
    memset(&s->proc, 0, sizeof(s->proc));
    s->proc.transport = NULL;
    if (s->passthrough)
    {
        s->proc.audio_inputs = NULL;        // the plugin declared no audio port: none is handed to it
        s->proc.audio_outputs = NULL;
        s->proc.audio_inputs_count = 0;
        s->proc.audio_outputs_count = 0;
    }
    else
    {
        s->proc.audio_inputs = n_in ? main_in : aux ? &aux->ains[1] : NULL;
        s->proc.audio_outputs = s->aout;
        s->proc.audio_inputs_count = (n_in ? 1 : 0) + (aux ? aux->n_aux_in : 0);
        s->proc.audio_outputs_count = 1 + s->n_aux;
    }
    s->proc.in_events = &s->in_events;
    s->proc.out_events = &s->out_events;
    s->steady_time = 0;
    atomic_store_explicit(&s->h.rendered_wet, 0, memory_order_relaxed);
    s->need_reset = 0;
    return 0;
}

/** The same with no auxiliary input. */
static inline int omx_clap_bind_ports(struct omx_clap_stage *s, const clap_plugin_t *plugin, uint32_t n_in, uint32_t n_out)
{
    return omx_clap_bind_ports_aux(s, plugin, n_in, n_out, NULL);
}

/** The same for an effect: `channels` in and out, 1 or 2. */
static inline int omx_clap_bind(struct omx_clap_stage *s, const clap_plugin_t *plugin, uint32_t channels)
{
    if (channels != 1 && channels != 2)
        return -1;
    return omx_clap_bind_ports(s, plugin, channels, channels);
}

/** Control -> RT: command bypass. The next block crossfades; the block after is the dry input, bit for bit, delayed by
 * the published latency in an instance (omx_clap_bypass_dry). */
static inline void omx_clap_set_bypass(struct omx_clap_stage *s, int on)
{
    atomic_store_explicit(&s->h.bypass, on ? 1u : 0u, memory_order_release);
}

/** Control thread, after the warm-up and the latency publish: arm the stage for the RT. */
static inline void omx_clap_arm(struct omx_clap_stage *s)
{
    atomic_store_explicit(&s->state, OMX_CLAP_ARMED, memory_order_release);
}

/** Control thread: ask the RT to stop; poll omx_clap_stopped off the RT before deactivating.
 * PRE: s != NULL.
 * POST: the stage is asked to stop (STOPPING) or stopped (STOPPED: armed and never run), or as it was found: idle, stopped,
 * held. No cycle starts the plugin after this. */
static inline void omx_clap_request_stop(struct omx_clap_stage *s)
{
    uint32_t st, to;

    CLAP_HOST_PRE(s != NULL, "request stop: a stage");
    st = atomic_load_explicit(&s->state, memory_order_acquire);
    // the first cycle turns ARMED into PROCESSING at any moment: the state it left is tried again, so no stop is lost
    do
    {
        // armed and never run: nothing started, so nothing stops; idle and stopped stay as they are
        to = st == OMX_CLAP_PROCESSING ? OMX_CLAP_STOPPING : st == OMX_CLAP_ARMED ? OMX_CLAP_STOPPED : st;
    }
    while (to != st && !atomic_compare_exchange_weak_explicit(&s->state, &st, to, memory_order_acq_rel, memory_order_acquire));
    CLAP_HOST_POST(to != OMX_CLAP_PROCESSING && to != OMX_CLAP_ARMED, "request stop: asked, or nothing to stop");
}

/** Nonzero once the stage is stopped or idle. */
static inline int omx_clap_stopped(const struct omx_clap_stage *s)
{
    const uint32_t st = atomic_load_explicit(&s->state, memory_order_acquire);

    return st == OMX_CLAP_STOPPED || st == OMX_CLAP_IDLE;
}

/** Control thread: publish the latency it read with latency.get() after activate. */
static inline void omx_clap_publish_latency(struct omx_clap_stage *s, uint32_t frames)
{
    atomic_store_explicit(&s->latency_frames, frames, memory_order_relaxed);
}

/** Control thread: enqueue one parameter write for the RT to drain. -1: ring full. */
static inline int omx_clap_param_push(struct omx_clap_stage *s, clap_id id, double value, void *cookie)
{
    return omx_clap_queue_push(&s->queue, id, value, cookie);
}

/** Control thread: enqueue a record that becomes a CLAP event of `type` (CLAP_EVENT_PARAM_MOD, a gesture's begin or
 * end) carrying the plugin's `cookie`. -1: ring full. */
static inline int omx_clap_param_push_kind(struct omx_clap_stage *s, clap_id id, uint16_t type, double value, void *cookie)
{
    return omx_hosted_queue_push_typed(&s->queue, id, type, value, cookie);
}


/*
************************************************************************************************************************
*           THE RT BODY
************************************************************************************************************************
*/

/** RT: one queued record becomes one event in this block's event array: a CLAP_EVENT_PARAM_VALUE, or the kind the record
 * names (a CLAP_EVENT_PARAM_MOD, laid out as a value with the amount in `value`; a gesture, its header and id). */
static inline void omx_clap_event_sink(void *ctx, const struct omx_clap_param_record *r)
{
    struct omx_clap_stage *s = (struct omx_clap_stage *)ctx;
    clap_event_param_value_t *e = &s->events[s->n_events++];
    const uint16_t type = r->type ? (uint16_t)r->type : (uint16_t)CLAP_EVENT_PARAM_VALUE;

    e->header.size = type == CLAP_EVENT_PARAM_VALUE || type == CLAP_EVENT_PARAM_MOD ? sizeof(*e) : sizeof(clap_event_param_gesture_t);
    e->header.time = 0;
    e->header.space_id = CLAP_CORE_EVENT_SPACE_ID;
    e->header.type = type;
    e->header.flags = 0;
    e->param_id = r->id;
    e->cookie = r->cookie;
    e->note_id = -1;
    e->port_index = -1;
    e->channel = -1;
    e->key = -1;
    e->value = r->value;
}

/** RT: move up to OMX_HOSTED_STAGE_EVENTS_PER_BLOCK records into this block's event array, the surplus staying queued. */
static inline void omx_clap_drain(struct omx_clap_stage *s)
{
    uint32_t n;

    s->n_events = 0;
    n = omx_hosted_queue_drain(&s->queue, OMX_HOSTED_STAGE_EVENTS_PER_BLOCK, omx_clap_event_sink, s);
    if (n)
        omx_hosted_count(&s->events_delivered, n);
}

/** The input event list a quiet block hands the plugin: no event, one list for every stage, read by no one but the
 * plugin. */
static inline uint32_t omx_clap_none_size(const struct clap_input_events *list)
{
    (void)list;
    return 0;
}

/** The quiet list's event at any index: none. */
static inline const clap_event_header_t *omx_clap_none_get(const struct clap_input_events *list, uint32_t index)
{
    (void)list;
    (void)index;
    return NULL;
}

/** The quiet list itself. */
static inline const clap_input_events_t *omx_clap_no_events(void)
{
    static const clap_input_events_t none = { NULL, omx_clap_none_size, omx_clap_none_get };

    return &none;
}

/** RT: a quiet block, one with no parameter write waiting in the ring, no note written ahead of it, and nothing in the
 * host's extra input (a property set waiting, or the one delivered last block, popped by the next list read). */
static inline int omx_clap_block_quiet(const struct omx_clap_stage *s)
{
    const struct omx_msgring *extra = omx_clap_stage_extra_in(s);

    return s->n_notes == 0 && omx_hosted_queue_pending(&s->queue) == 0 && (!extra || omx_msgring_used(extra) == 0);
}

/** Whether a channel message of one to three bytes is a release (OMX_CLAP_NOTES_RESERVED says which). */
static inline int omx_clap_midi_is_release(const uint8_t *data, size_t size)
{
    const uint8_t type = data[0] & 0xf0;

    if (size != 3)
        return 0;
    if (type == 0x80 || (type == 0x90 && data[2] == 0))
        return 1;
    if (type != 0xb0)
        return 0;
    if (data[1] >= 120 && data[1] != 122)       // 122, local control, is the only channel mode message that ends no sound
        return 1;
    return (data[1] == 64 || data[1] == 66 || data[1] == 69) && data[2] < 64;
}

/**
 * The next note slot of this block, filled with the header. `release` is 1 for a release: it may take the last
 * OMX_CLAP_NOTES_RESERVED slots, every other event stops before them. NULL past its room, counted in notes_dropped (and a
 * release in releases_dropped too). Bounded and in place: no allocation, no lock, no call out.
 */
static inline union omx_clap_note *omx_clap_note_slot_for(struct omx_clap_stage *s, uint32_t time, uint16_t type, uint32_t size,
                                                          int release)
{
    const uint32_t room = release ? OMX_HOSTED_STAGE_NOTES_PER_BLOCK : OMX_HOSTED_STAGE_NOTES_PER_BLOCK - OMX_CLAP_NOTES_RESERVED;
    union omx_clap_note *slot;

    if (s->n_notes >= room || s->notes == NULL)
    {
        omx_hosted_count(&s->notes_dropped, 1);
        if (release)
            omx_hosted_count(&s->releases_dropped, 1);
        return NULL;
    }
    slot = &s->notes[s->n_notes++];
    memset(slot, 0, sizeof(*slot));
    slot->header.size = size;
    slot->header.time = time;
    slot->header.space_id = CLAP_CORE_EVENT_SPACE_ID;
    slot->header.type = type;
    return slot;
}

/** The next note slot of this block for a CLAP event `type`: a note off or a choke is a release, anything else is not. */
static inline union omx_clap_note *omx_clap_note_slot(struct omx_clap_stage *s, uint32_t time, uint16_t type, uint32_t size)
{
    return omx_clap_note_slot_for(s, time, type, size, type == CLAP_EVENT_NOTE_OFF || type == CLAP_EVENT_NOTE_CHOKE);
}

/** RT: fill a CLAP_EVENT_MIDI slot with one raw channel message, one to three bytes. */
static inline void omx_clap_midi_slot(struct omx_clap_stage *s, uint32_t time, const uint8_t *data, size_t size)
{
    union omx_clap_note *slot = omx_clap_note_slot_for(s, time, CLAP_EVENT_MIDI, sizeof(clap_event_midi_t),
                                                       omx_clap_midi_is_release(data, size));

    if (!slot)
        return;
    slot->midi.port_index = 0;
    slot->midi.data[0] = data[0];
    slot->midi.data[1] = size > 1 ? data[1] : 0;
    slot->midi.data[2] = size > 2 ? data[2] : 0;
}

/**
 * `value`, `src_bits` wide, scaled up to `dst_bits` (at most 32) by the MIDI 2.0 rule (min-centre-max scaling, the UMP
 * specification's default translation): 0 stays 0, the centre of the source range lands on the centre of the
 * destination, and the source's maximum on the destination's maximum, the bits below the centre repeated to fill.
 */
static inline uint32_t omx_clap_midi2_scale_up(uint32_t value, uint32_t src_bits, uint32_t dst_bits)
{
    const uint32_t scale_bits = dst_bits - src_bits;
    const uint32_t repeat_bits = src_bits - 1u;
    uint64_t shifted = (uint64_t)value << scale_bits;
    uint64_t repeat;

    if (value <= (1u << repeat_bits))
        return (uint32_t)shifted;
    repeat = value & ((1u << repeat_bits) - 1u);
    repeat = scale_bits > repeat_bits ? repeat << (scale_bits - repeat_bits) : repeat >> (repeat_bits - scale_bits);
    while (repeat)
    {
        shifted |= repeat;
        repeat >>= repeat_bits;
    }
    return (uint32_t)shifted;
}

/** The MIDI 2.0 note off a MIDI 1.0 note on of velocity 0 stands for: MIDI 1.0's release velocity, 64, scaled up. */
#define OMX_CLAP_MIDI2_RELEASE_VELOCITY 0x8000u

/**
 * One MIDI 1.0 channel message of one to three bytes as the MIDI 2.0 channel voice message (Universal MIDI Packet,
 * message type 4, group 0) the UMP specification translates it to, in `words`: a note on or off with its velocity
 * scaled from 7 to 16 bits (a note on of velocity 0 is a note off of velocity OMX_CLAP_MIDI2_RELEASE_VELOCITY) and no
 * attribute, poly and channel pressure and a controller from 7 to 32 bits, pitch bend from 14 to 32 bits, and a program
 * change with no bank. No state is kept: bank select, RPN and NRPN controllers pass as the plain controllers they are.
 * Returns 1, or 0 for a message that is not a channel voice message of its full length (`words` is then untouched).
 */
static inline int omx_clap_midi2_from_midi1(const uint8_t *data, size_t size, uint32_t words[4])
{
    const uint32_t type = data[0] & 0xf0u, channel = data[0] & 0x0fu;
    const size_t need = (type == 0xc0u || type == 0xd0u) ? 2u : 3u;
    uint32_t status = type, b2 = 0, value = 0;

    if (type < 0x80u || type > 0xe0u || size != need)
        return 0;
    switch (type)
    {
    case 0x90u:
    case 0x80u:
        b2 = data[1] & 0x7fu;
        if (type == 0x90u && (data[2] & 0x7fu) == 0)
        {
            status = 0x80u;
            value = OMX_CLAP_MIDI2_RELEASE_VELOCITY << 16;
        }
        else
            value = omx_clap_midi2_scale_up(data[2] & 0x7fu, 7, 16) << 16;
        break;
    case 0xa0u:
    case 0xb0u:
        b2 = data[1] & 0x7fu;
        value = omx_clap_midi2_scale_up(data[2] & 0x7fu, 7, 32);
        break;
    case 0xc0u:
        value = (uint32_t)(data[1] & 0x7fu) << 24;     // the program in the second word's top byte, no bank
        break;
    case 0xd0u:
        value = omx_clap_midi2_scale_up(data[1] & 0x7fu, 7, 32);
        break;
    default:                    // 0xe0
        value = omx_clap_midi2_scale_up((uint32_t)(data[2] & 0x7fu) << 7 | (data[1] & 0x7fu), 14, 32);
        break;
    }
    words[0] = 0x40000000u | (status | channel) << 16 | b2 << 8;
    words[1] = value;
    words[2] = 0;
    words[3] = 0;
    return 1;
}

/** RT: fill a CLAP_EVENT_MIDI2 slot with one MIDI 1.0 channel message, translated (omx_clap_midi2_from_midi1); a
 * message that does not translate is counted as unmappable. A release keeps its reserve, as it does as raw MIDI. */
static inline void omx_clap_midi2_slot(struct omx_clap_stage *s, uint32_t time, const uint8_t *data, size_t size)
{
    uint32_t words[4];
    union omx_clap_note *slot;

    if (!omx_clap_midi2_from_midi1(data, size, words))
    {
        omx_hosted_count(&s->notes_unmappable, 1);
        return;
    }
    slot = omx_clap_note_slot_for(s, time, CLAP_EVENT_MIDI2, sizeof(clap_event_midi2_t), omx_clap_midi_is_release(data, size));
    if (!slot)
        return;
    slot->midi2.port_index = 0;
    memcpy(slot->midi2.data, words, sizeof(words));
}

/** RT: fill a CLAP_EVENT_NOTE_EXPRESSION slot for note id `note_id` (-1: by channel and key); `key` -1 for every key
 * of the channel, `channel` -1 for every channel. */
static inline void omx_clap_expr_slot_id(struct omx_clap_stage *s, uint32_t time, int32_t expression_id, int32_t note_id,
                                         int16_t channel, int16_t key, double value)
{
    union omx_clap_note *slot = omx_clap_note_slot(s, time, CLAP_EVENT_NOTE_EXPRESSION, sizeof(clap_event_note_expression_t));

    if (!slot)
        return;
    slot->expr.expression_id = expression_id;
    slot->expr.note_id = note_id;
    slot->expr.port_index = 0;
    slot->expr.channel = channel;
    slot->expr.key = key;
    slot->expr.value = value;
}

/** RT: fill a CLAP_EVENT_NOTE_EXPRESSION slot with no note id; `key` -1 for a channel-wide expression. */
static inline void omx_clap_expr_slot(struct omx_clap_stage *s, uint32_t time, int32_t expression_id, int16_t channel,
                                      int16_t key, double value)
{
    omx_clap_expr_slot_id(s, time, expression_id, -1, channel, key, value);
}

/** RT: fill a CLAP note on or off slot. NULL past the block's room (omx_clap_note_slot). */
static inline union omx_clap_note *omx_clap_note_event(struct omx_clap_stage *s, uint32_t time, uint16_t type, int32_t note_id,
                                                       int16_t channel, int16_t key, double velocity)
{
    union omx_clap_note *slot = omx_clap_note_slot(s, time, type, sizeof(clap_event_note_t));

    if (!slot)
        return NULL;
    slot->note.note_id = note_id;
    slot->note.port_index = 0;
    slot->note.channel = channel;
    slot->note.key = key;
    slot->note.velocity = velocity;
    return slot;
}

/**
 * RT: a MIDI note on (`on`, velocity above 0) or note off as a CLAP note event. With note ids `n`, a note on takes a
 * free id (none free: skipped, counted in notes_skipped, its key marked OMX_CLAP_NOTE_SKIPPED) and a key already held
 * is first ended under its old id, so no voice is left without its note off; a note off carries the id its note on
 * took, is dropped when its note on was skipped, and goes with id -1 when the host holds no id for the key. A note off
 * with no room in the block keeps its key held, so a later one still ends it. With no `n`, every note has id -1.
 */
static inline void omx_clap_note_onoff_v(struct omx_clap_stage *s, struct omx_clap_note_ids *n, uint32_t time, uint8_t channel,
                                         uint8_t key, double v, int on)
{
    const int64_t now = s->steady_time + (int64_t)time;
    int32_t id;

    if (n == NULL)
    {
        omx_clap_note_event(s, time, on ? CLAP_EVENT_NOTE_ON : CLAP_EVENT_NOTE_OFF, -1, channel, key, v);
        return;
    }
    id = n->key_id[channel][key];
    if (!on)
    {
        if (id == OMX_CLAP_NOTE_SKIPPED)
        {
            n->key_id[channel][key] = -1;   // its note on never reached the plugin: nothing sounds
            return;
        }
        if (omx_clap_note_event(s, time, CLAP_EVENT_NOTE_OFF, id, channel, key, v) && id >= 0)
            omx_clap_note_id_release(n, id, now);
        return;
    }
    if (id >= 0)
    {
        if (!omx_clap_note_event(s, time, CLAP_EVENT_NOTE_OFF, id, channel, key, 0.0))
            return;     // no room to end the old note: the new one is not started over it
        omx_clap_note_id_release(n, id, now);
    }
    id = omx_clap_note_id_take(n, channel, key, now);
    if (id < 0)
    {
        n->key_id[channel][key] = OMX_CLAP_NOTE_SKIPPED;
        omx_hosted_count(&n->notes_skipped, 1);
        return;
    }
    if (!omx_clap_note_event(s, time, CLAP_EVENT_NOTE_ON, id, channel, key, v))
    {
        omx_clap_note_id_free(n, id);   // the block had no room: the note never started
        n->key_id[channel][key] = -1;
        return;
    }
    n->key_id[channel][key] = id;
    n->chan_id[channel] = id;
}

/** RT: omx_clap_note_onoff_v with a MIDI 1.0 velocity, 0 to 127, as CLAP's 0 to 1 (velocity / 127). The MIDI 2.0 input
 * (omx_clap_ump_in_ids) calls omx_clap_note_onoff_v with its 16-bit velocity whole. */
static inline void omx_clap_note_onoff(struct omx_clap_stage *s, struct omx_clap_note_ids *n, uint32_t time, uint8_t channel,
                                       uint8_t key, uint8_t velocity, int on)
{
    omx_clap_note_onoff_v(s, n, time, channel, key, (double)velocity / 127.0, on);
}

/** RT: every key held on `channel` is released at `now` (all notes off, all sound off). */
static inline void omx_clap_note_ids_release_channel(struct omx_clap_note_ids *n, uint8_t channel, int64_t now)
{
    for (uint32_t i = 0; i < OMX_CLAP_NOTE_IDS; i++)
        if (n->ids[i].state == 1 && n->ids[i].channel == channel)
            omx_clap_note_id_release(n, (int32_t)i, now);
    for (uint32_t k = 0; k < 128; k++)
        if (n->key_id[channel][k] == OMX_CLAP_NOTE_SKIPPED)
            n->key_id[channel][k] = -1;
}

/** Whether `channel` is a member channel of zone `zi` (0 lower, 1 upper) holding `members` member channels. */
static inline int omx_clap_mpe_is_member(uint32_t zi, uint32_t members, uint8_t channel)
{
    if (zi == 0)
        return channel >= 1 && channel <= members;
    return channel <= 14 && (uint32_t)channel + members >= 15u;
}

/** What channel `channel` is in the MPE zones: 0 outside them, 1 a zone's master, 2 a member; `*zi` is the zone (0 lower, 1 upper). */
static inline int omx_clap_mpe_role(const struct omx_clap_mpe_zones *z, uint8_t channel, uint32_t *zi)
{
    for (uint32_t i = 0; i < OMX_CLAP_MPE_ZONES; i++)
    {
        const uint32_t m = z->zone[i].members;

        if (m == 0)
            continue;
        *zi = i;
        if (channel == (i == 0 ? 0 : 15))
            return 1;
        if (omx_clap_mpe_is_member(i, m, channel))
            return 2;
    }
    return 0;
}

/**
 * RT: take zone `zi` (0 lower, 1 upper) with `members` member channels, 0 ending it. The zone's bend ranges return to
 * MPE's defaults and the master's kept values are cleared; the other zone is not touched, except for the channels
 * this one takes: with both zones the members share channels 2 to 15, so the other zone keeps 14 minus `members`
 * (none when `members` is 15, which reaches the other's master channel) and ends when none are left.
 */
static inline void omx_clap_mpe_take(struct omx_clap_mpe_zones *z, uint32_t zi, uint32_t members)
{
    struct omx_clap_mpe_zone *me = &z->zone[zi];
    struct omx_clap_mpe_zone *other = &z->zone[1u - zi];
    uint32_t room;

    if (members > 15)
        members = 15;
    memset(me, 0, sizeof(*me));
    if (members == 0)
        return;
    me->members = members;
    me->master_bend = OMX_CLAP_MPE_MASTER_BEND_DEFAULT;
    me->member_bend = OMX_CLAP_MPE_MEMBER_BEND_DEFAULT;
    room = members >= 15 ? 0u : 14u - members;
    if (other->members > room)
    {
        if (room == 0)
            memset(other, 0, sizeof(*other));
        else
            other->members = room;
    }
}

/**
 * RT: channel `channel`'s kept values, or NULL when `n` is NULL or keeps none.
 * PRE: `channel` is 0 to 15.
 * POST: what is there is in range.
 */
static inline struct omx_clap_channel_kept *omx_clap_kept_of(const struct omx_clap_note_ids *n, uint32_t channel)
{
    struct omx_clap_channel_kept *k;

    CLAP_HOST_PRE(channel < OMX_CLAP_CHANNELS, "kept of: a MIDI channel");
    CLAP_HOST_POST(n == NULL || n->n_free <= OMX_CLAP_NOTE_IDS, "INVARIANT free-ids-within-the-pool");
    k = n != NULL && n->kept != NULL ? &n->kept[channel] : NULL;
    CLAP_HOST_POST(omx_clap_kept_holds(k), "INVARIANT kept-in-range");
    return k;
}

/** RT: keep `unit`, the value of `expression` channel `channel` just sent, for the notes that start on it later.
 * PRE: `unit` is -1 to 1 for TUNING, 0 to 1 for PRESSURE and BRIGHTNESS. POST: kept, when `n` keeps values. */
static inline void omx_clap_kept_put(const struct omx_clap_note_ids *n, uint32_t channel, int32_t expression, double unit)
{
    struct omx_clap_channel_kept *k = omx_clap_kept_of(n, channel);

    CLAP_HOST_PRE(unit <= 1.0 && unit >= (expression == CLAP_NOTE_EXPRESSION_TUNING ? -1.0 : 0.0), "kept put: a value of full scale");
    if (k == NULL)
        return;
    if (expression == CLAP_NOTE_EXPRESSION_TUNING)
    {
        k->bend = unit;
        k->have |= OMX_CLAP_MPE_MASTER_BEND_BIT;
    }
    else if (expression == CLAP_NOTE_EXPRESSION_PRESSURE)
    {
        k->pressure = unit;
        k->have |= OMX_CLAP_MPE_MASTER_PRESSURE_BIT;
    }
    else
    {
        k->brightness = unit;
        k->have |= OMX_CLAP_MPE_MASTER_BRIGHTNESS_BIT;
    }
    CLAP_HOST_POST(k->have != 0u, "kept put: the channel has sent something");
}

/** RT: `channel`'s kept bend, -1 to 1; 0 when it sent none or none is kept. PRE: a channel 0 to 15. POST: in range. */
static inline double omx_clap_kept_bend(const struct omx_clap_note_ids *n, uint32_t channel)
{
    const struct omx_clap_channel_kept *k = omx_clap_kept_of(n, channel);
    double bend;

    CLAP_HOST_PRE(channel < OMX_CLAP_CHANNELS, "kept bend: a MIDI channel");
    bend = k != NULL && (k->have & OMX_CLAP_MPE_MASTER_BEND_BIT) ? k->bend : 0.0;
    CLAP_HOST_POST(bend >= -1.0 && bend <= 1.0, "kept bend: a fraction of full scale");
    return bend;
}

/**
 * RT: the TUNING of a note on a member channel of `zone` whose own bend is `bend` (-1 to 1): the member's part by the
 * members' range plus the master's by its own. MPE adds the two: a note moved by a finger and by the wheel hears both.
 * PRE: `bend` is -1 to 1.
 * POST: within CLAP's range of the expression.
 */
static inline double omx_clap_mpe_tuning(const struct omx_clap_mpe_zone *zone, double bend)
{
    double semitones;

    CLAP_HOST_PRE(bend >= -1.0 && bend <= 1.0, "mpe tuning: a fraction of full scale");
    semitones = bend * zone->member_bend;
    if (zone->master_have & OMX_CLAP_MPE_MASTER_BEND_BIT)
        semitones += zone->master_tuning;
    semitones = fmin(fmax(semitones, -OMX_CLAP_TUNING_MAX), OMX_CLAP_TUNING_MAX);
    CLAP_HOST_POST(fabs(semitones) <= OMX_CLAP_TUNING_MAX, "mpe tuning: what CLAP can carry");
    return semitones;
}

/**
 * RT: omx_clap_mpe_take, and the values kept of every channel that enters or leaves zone `zi` are gone with it (MPE 1.0
 * §2.1: a receiver resets the controls of each such channel). `n` NULL: none are kept.
 * PRE: `zi` is 0 (lower) or 1 (upper).
 * POST: the zone has at most 15 members.
 */
static inline void omx_clap_mpe_zone_set(const struct omx_clap_note_ids *n, struct omx_clap_mpe_zones *z, uint32_t zi, uint32_t members)
{
    const uint32_t before = z->zone[zi].members;

    CLAP_HOST_PRE(zi < OMX_CLAP_MPE_ZONES, "mpe zone set: the lower or the upper zone");
    omx_clap_mpe_take(z, zi, members);
    for (uint32_t c = 0; c < OMX_CLAP_CHANNELS; c++)
    {
        struct omx_clap_channel_kept *k = omx_clap_kept_of(n, c);

        if (k != NULL && (c == (zi == 0 ? 0u : 15u) || omx_clap_mpe_is_member(zi, before, (uint8_t)c) ||
                          omx_clap_mpe_is_member(zi, z->zone[zi].members, (uint8_t)c)))
            k->have = 0u;
    }
    CLAP_HOST_POST(z->zone[zi].members <= 15u, "mpe zone set: a zone's channels");
}

/**
 * RT: a controller of the RPN protocol (101 and 100 select, 6 and 38 set), tracked per channel. RPN 0 (pitch bend
 * sensitivity) on a zone's master sets that zone's master_bend, on one of its members its member_bend (semitones from
 * 6, cents from 38). RPN 6 on channel 1 or 16 is MPE's configuration message: its value is the member channel count of
 * the lower or the upper zone (0: no zone), and sets that zone alone. 1 when the controller was read: a selection, or a
 * value the zone took; a port that reads MIDI still gets it raw, a CLAP-only one does not count it unmappable.
 * PRE: `n` is bound; `channel` is 0 to 15.
 * POST: none
 */
static inline int omx_clap_rpn(struct omx_clap_note_ids *n, struct omx_clap_mpe_zones *z, uint8_t channel, uint8_t cc,
                               uint8_t value)
{
    uint32_t zi = 0;
    const int role = z ? omx_clap_mpe_role(z, channel, &zi) : 0;
    double *range;

    CLAP_HOST_PRE(n != NULL && channel < OMX_CLAP_CHANNELS, "rpn: the ids' selection of a channel");
    if (cc == 101 || cc == 100)
    {
        n->rpn[channel][cc == 101 ? 0 : 1] = value;
        return 1;
    }
    if ((cc != 6 && cc != 38) || n->rpn[channel][0] != 0)
        return 0;
    if (z && n->rpn[channel][1] == 6 && cc == 6 && (channel == 0 || channel == 15))
    {
        omx_clap_mpe_zone_set(n, z, channel == 0 ? 0u : 1u, value);
        return 1;
    }
    if (n->rpn[channel][1] != 0 || role == 0)
        return 0;
    range = role == 1 ? &z->zone[zi].master_bend : &z->zone[zi].member_bend;
    *range = cc == 6 ? (double)value : floor(*range) + (double)value / 100.0;
    return 1;
}

/**
 * RT: the MIDI 1.0 downgrade of an MPE zone for a MIDI-dialect input whose port does not declare MIDI_MPE (the engine
 * instrument hosting spec §5.4, D14: "one merged channel, the standard downgrade"). The zones are read as a CLAP input
 * reads them (omx_clap_rpn: the configuration message, RPN 0, and a zone the control thread asked for); a channel
 * message of one of a zone's MEMBER channels is copied into `out` on that zone's master channel (1 for the lower zone,
 * 16 for the upper), so a plugin that plays one channel hears every note of the zone, each member's bend, pressure and
 * controllers channel-wide. The master's own messages and every channel outside the zones pass as they are.
 * Pre: `n` and `z` bound to the input, `data` one channel message (status 0x80 to 0xef) of `size` 1 to 3 bytes.
 * Post: 1 with `out` holding the merged message (`size` bytes, the data bytes unchanged), 0 when the message passes as it is.
 */
static inline int omx_clap_mpe_merge(struct omx_clap_note_ids *n, struct omx_clap_mpe_zones *z, const uint8_t *data,
                                     size_t size, uint8_t out[3])
{
    const uint8_t type = data[0] & 0xf0, channel = data[0] & 0x0f;
    uint32_t zi = 0;

    if (type == 0xb0 && size == 3)
        (void)omx_clap_rpn(n, z, channel, data[1], data[2]);   // tracked only: the plugin still gets the controller
    if (omx_clap_mpe_role(z, channel, &zi) != 2)
        return 0;
    out[0] = (uint8_t)(type | (zi == 0 ? 0u : 15u));
    out[1] = size > 1 ? data[1] : 0;
    out[2] = size > 2 ? data[2] : 0;
    return 1;
}

/**
 * RT: the per-note half of omx_clap_mpe_in, for any resolution: `expression` (TUNING, PRESSURE or BRIGHTNESS) of a
 * message on `channel` with `unit` its value, -1 to 1 for TUNING (a bend's fraction of full scale, which the member or
 * master range of the zone turns into semitones) and 0 to 1 for the other two. The MIDI 1.0 input gives it 14 and 7
 * bits, the MIDI 2.0 input (omx_clap_ump_in_ids) 32. A member's value goes to every note held on its channel and is kept
 * for the notes that start there later; a note already released no longer hears its channel. TUNING is the sum of the
 * member's and the master's bend, whichever of the two moved. 0 when the channel is in no zone: nothing was written.
 * PRE: `n` and `z` are not NULL; `unit` is -1 to 1 for TUNING, 0 to 1 for the other two.
 * POST: none
 */
static inline int omx_clap_mpe_apply(struct omx_clap_stage *s, const struct omx_clap_note_ids *n, struct omx_clap_mpe_zones *z,
                                     uint32_t time, uint8_t channel, int32_t expression, double unit)
{
    uint32_t zi = 0;
    const int role = omx_clap_mpe_role(z, channel, &zi);
    const int bend = expression == CLAP_NOTE_EXPRESSION_TUNING;
    struct omx_clap_mpe_zone *zone = &z->zone[zi];
    double value = unit;

    CLAP_HOST_PRE(n != NULL && unit <= 1.0 && unit >= (bend ? -1.0 : 0.0), "mpe apply: a value of full scale");
    if (role == 0)
        return 0;
    if (role == 2)
    {
        omx_clap_kept_put(n, channel, expression, unit);
        if (bend)
            value = omx_clap_mpe_tuning(zone, unit);
        for (uint32_t key = 0; key < OMX_CLAP_KEYS; key++)
            if (n->key_id[channel][key] >= 0)
                omx_clap_expr_slot_id(s, time, expression, n->key_id[channel][key], (int16_t)channel, (int16_t)key, value);
        return 1;
    }
    if (bend)
    {
        zone->master_tuning = unit * zone->master_bend;
        zone->master_have |= OMX_CLAP_MPE_MASTER_BEND_BIT;
    }
    else if (expression == CLAP_NOTE_EXPRESSION_PRESSURE)
    {
        zone->master_pressure = value;
        zone->master_have |= OMX_CLAP_MPE_MASTER_PRESSURE_BIT;
    }
    else
    {
        zone->master_brightness = value;
        zone->master_have |= OMX_CLAP_MPE_MASTER_BRIGHTNESS_BIT;
    }
    for (uint32_t i = 0; i < OMX_CLAP_NOTE_IDS; i++)
        if (n->ids[i].state == 1 && n->ids[i].channel < 16 && omx_clap_mpe_is_member(zi, zone->members, (uint8_t)n->ids[i].channel))
        {
            if (bend)
                value = omx_clap_mpe_tuning(zone, omx_clap_kept_bend(n, (uint32_t)n->ids[i].channel));
            omx_clap_expr_slot_id(s, time, expression, (int32_t)i, n->ids[i].channel, n->ids[i].key, value);
        }
    return 1;
}

/** RT: the 14-bit pitch bend of `m`, a pitch bend message, as a fraction of full scale. PRE: `m` holds three bytes.
 * POST: -1 to 1. */
static inline double omx_clap_bend_unit(const uint8_t *m)
{
    int bend14;

    CLAP_HOST_PRE(m != NULL, "bend unit: a message");
    bend14 = ((m[2] & 0x7f) << 7 | (m[1] & 0x7f)) - 8192;
    CLAP_HOST_POST(bend14 >= -8192 && bend14 <= 8191, "bend unit: 14 bits");
    return (double)bend14 / 8192.0;
}

/**
 * RT: a message of a channel of an MPE zone that MPE makes per note: pitch bend (TUNING, the member or master range of
 * that zone), channel pressure (PRESSURE, 0 to 1) and controller 74 (BRIGHTNESS, 0 to 1). On a member channel it goes
 * to each note held there, on a master to each note held on the member channels of its own zone, one expression per
 * note with that note's id, channel and key; either way the value is kept for the notes that start there later
 * (omx_clap_note_start_kept). 1 when the message was taken.
 * It reads the MIDI 1.0 bytes `data` (`size` long, status `type`, on `channel`, at `time`): 14 and 7 bits; omx_clap_mpe_apply
 * does the rest for either input.
 * PRE: `data` holds `size` bytes.
 * POST: none
 */
static inline int omx_clap_mpe_in(struct omx_clap_stage *s, const struct omx_clap_note_ids *n, struct omx_clap_mpe_zones *z,
                                  uint32_t time, uint8_t type, uint8_t channel, const uint8_t *data, size_t size)
{
    CLAP_HOST_PRE(data != NULL, "mpe in: a message");
    if (type == 0xe0 && size == 3)
        return omx_clap_mpe_apply(s, n, z, time, channel, CLAP_NOTE_EXPRESSION_TUNING, omx_clap_bend_unit(data));
    if (type == 0xd0 && size == 2)
        return omx_clap_mpe_apply(s, n, z, time, channel, CLAP_NOTE_EXPRESSION_PRESSURE, (double)(data[1] & 0x7f) / 127.0);
    if (type == 0xb0 && size == 3 && data[1] == 74)
        return omx_clap_mpe_apply(s, n, z, time, channel, CLAP_NOTE_EXPRESSION_BRIGHTNESS, (double)(data[2] & 0x7f) / 127.0);
    return 0;
}

/** RT, ahead of a message it reads: take the zones the control thread asked for (omx_clap_mpe_zones_want); `z` NULL: none.
 * PRE: none. POST: none */
static inline void omx_clap_mpe_wanted_take(const struct omx_clap_note_ids *n, struct omx_clap_mpe_zones *z)
{
    if (!z)
        return;
    for (uint32_t zi = 0; zi < OMX_CLAP_MPE_ZONES; zi++)
        if (atomic_load_explicit(&z->wanted[zi], memory_order_relaxed))
        {
            const uint32_t want = atomic_exchange_explicit(&z->wanted[zi], 0u, memory_order_acquire);

            if (want & OMX_CLAP_MPE_WANTED)
                omx_clap_mpe_zone_set(n, z, zi, (want >> 8) & 0xffu);
        }
}

/**
 * RT: the note on of `key` on `channel` just started: it begins with what its channel said before it, as expressions at
 * the note on's frame. On a member of a zone the sum of its own and the master's bend, and its own pressure and
 * controller 74, or the master's where it sent none; on a plain channel its bend and pressure, unless the port reads
 * MIDI, whose plugin got them raw. `z` NULL: no zone.
 * PRE: `n` is not NULL; `channel` is 0 to 15 and `key` 0 to 127.
 * POST: none
 */
static inline void omx_clap_note_start_kept(struct omx_clap_stage *s, const struct omx_clap_note_ids *n,
                                            const struct omx_clap_mpe_zones *z, uint32_t time, uint8_t channel, uint8_t key)
{
    static const struct omx_clap_mpe_zone no_zone = { 0 };
    static const struct omx_clap_channel_kept nothing = { 0 };
    uint32_t zi = 0;
    const int role = z ? omx_clap_mpe_role(z, channel, &zi) : 0;
    const struct omx_clap_mpe_zone *zone = role == 2 ? &z->zone[zi] : &no_zone;
    const struct omx_clap_channel_kept *k = omx_clap_kept_of(n, channel);
    int32_t id;

    CLAP_HOST_PRE(n != NULL && channel < OMX_CLAP_CHANNELS && key < OMX_CLAP_KEYS, "note start: a key of a channel");
    id = n->key_id[channel][key];
    if (id < 0 || (role != 2 && (s->note_dialects & CLAP_NOTE_DIALECT_MIDI)))
        return;
    if (k == NULL)
        k = &nothing;
    if ((k->have | zone->master_have) & OMX_CLAP_MPE_MASTER_BEND_BIT)
        omx_clap_expr_slot_id(s, time, CLAP_NOTE_EXPRESSION_TUNING, id, channel, key,
                              role == 2 ? omx_clap_mpe_tuning(zone, omx_clap_kept_bend(n, channel)) : k->bend * s->bend_semitones);
    if ((k->have | zone->master_have) & OMX_CLAP_MPE_MASTER_PRESSURE_BIT)
        omx_clap_expr_slot_id(s, time, CLAP_NOTE_EXPRESSION_PRESSURE, id, channel, key,
                              k->have & OMX_CLAP_MPE_MASTER_PRESSURE_BIT ? k->pressure : zone->master_pressure);
    if ((k->have | zone->master_have) & OMX_CLAP_MPE_MASTER_BRIGHTNESS_BIT)
        omx_clap_expr_slot_id(s, time, CLAP_NOTE_EXPRESSION_BRIGHTNESS, id, channel, key,
                              k->have & OMX_CLAP_MPE_MASTER_BRIGHTNESS_BIT ? k->brightness : zone->master_brightness);
}

/** RT: pitch bend (TUNING, `unit` -1 to 1 of bend_semitones) or channel pressure (PRESSURE, 0 to 1) of a channel in no
 * zone: the whole channel's, and kept for the notes that start on it later (omx_clap_note_start_kept).
 * PRE: `unit` is in that range. POST: none */
static inline void omx_clap_channel_expr(struct omx_clap_stage *s, const struct omx_clap_note_ids *n, uint32_t time, uint8_t channel,
                                         int32_t expression, double unit)
{
    const int bend = expression == CLAP_NOTE_EXPRESSION_TUNING;

    CLAP_HOST_PRE(unit <= 1.0 && unit >= (bend ? -1.0 : 0.0), "channel expr: a value of full scale");
    omx_clap_kept_put(n, channel, expression, unit);
    omx_clap_expr_slot(s, time, expression, (int16_t)channel, -1, bend ? unit * s->bend_semitones : unit);
}

/**
 * RT: reset all controllers (controller 121) on `channel`: the bend and the pressure that reached the plugin as
 * expressions go back to none, for the notes held and for those that start later: a member channel's own, a master's
 * with those of every member of its zone, a plain channel's when the port reads no MIDI (one that does gets the
 * controller raw). Controller 74 stays, as MIDI's recommended practice has it.
 * PRE: `channel` is 0 to 15.
 * POST: the channel keeps no bend.
 */
static inline void omx_clap_controllers_reset(struct omx_clap_stage *s, const struct omx_clap_note_ids *n, struct omx_clap_mpe_zones *z,
                                              uint32_t time, uint8_t channel)
{
    uint32_t zi = 0;
    const int role = n && z ? omx_clap_mpe_role(z, channel, &zi) : 0;

    CLAP_HOST_PRE(channel < OMX_CLAP_CHANNELS, "controllers reset: a MIDI channel");
    if (role == 1)
        for (uint32_t c = 0; c < OMX_CLAP_CHANNELS; c++)
        {
            struct omx_clap_channel_kept *k = omx_clap_kept_of(n, c);

            if (k != NULL && omx_clap_mpe_is_member(zi, z->zone[zi].members, (uint8_t)c))
                k->have &= ~(OMX_CLAP_MPE_MASTER_BEND_BIT | OMX_CLAP_MPE_MASTER_PRESSURE_BIT);
        }
    if (role != 0)
    {
        (void)omx_clap_mpe_apply(s, n, z, time, channel, CLAP_NOTE_EXPRESSION_TUNING, 0.0);
        (void)omx_clap_mpe_apply(s, n, z, time, channel, CLAP_NOTE_EXPRESSION_PRESSURE, 0.0);
    }
    else if (!(s->note_dialects & CLAP_NOTE_DIALECT_MIDI))
    {
        omx_clap_channel_expr(s, n, time, channel, CLAP_NOTE_EXPRESSION_TUNING, 0.0);
        omx_clap_channel_expr(s, n, time, channel, CLAP_NOTE_EXPRESSION_PRESSURE, 0.0);
    }
    CLAP_HOST_POST(role == 1 || (s->note_dialects & CLAP_NOTE_DIALECT_MIDI) || omx_clap_kept_bend(n, channel) == 0.0,
                   "controllers reset: no bend is left");
}

/**
 * RT, ahead of the block they belong to and in the order they arrived: one MIDI message of the note input, as the event
 * the input's dialect wants.
 *  - A MIDI-dialect input: every channel message of one to three bytes, raw, as CLAP_EVENT_MIDI; a sysex (0xf0..0xf7, any
 *    length: JACK hands one complete message) the same, as CLAP_EVENT_MIDI_SYSEX.
 *  - A CLAP-dialect input: note on (velocity above 0) and note off (or a note on with velocity 0) as CLAP note events.
 *    Every other channel message and a sysex go the same way the MIDI-dialect input takes them when the port's declared
 *    dialects also include MIDI; when they do not, pitch bend and channel or poly pressure become the
 *    CLAP_NOTE_EXPRESSION_TUNING and _PRESSURE expressions (channel-wide, or one key for poly aftertouch). A bend's
 *    full scale is `bend_semitones` either way (default 2, MIDI's default range; RPN 0 is not tracked, so a host that
 *    wants another range sets the field before arming): value = (bend14 - 8192) / 8192 * bend_semitones. All sound off
 *    (controller 120) becomes CLAP_EVENT_NOTE_CHOKE and all notes off (123, and 124 to 127, which imply it)
 *    CLAP_EVENT_NOTE_OFF, both on every key of the channel (key -1). Reset all controllers (121) returns the bend and
 *    the pressure to 0 (omx_clap_controllers_reset). Anything still unmappable (another controller, a program change, a
 *    sysex) is counted, never silently dropped.
 *  - A MIDI-dialect input whose port does not also declare MIDI_MPE, with note ids and zones: the MIDI 1.0 downgrade of
 *    an MPE zone, a member channel's messages on the zone's master channel (omx_clap_mpe_merge).
 *  - A MIDI_MPE-dialect input: as the MIDI one; the plugin reads the MPE zone itself.
 *  - A MIDI2-dialect input (a port that declares MIDI 2.0 and neither CLAP nor MIDI, or prefers it): every channel
 *    message as the MIDI 2.0 channel voice message the UMP specification translates it to (omx_clap_midi2_from_midi1),
 *    as CLAP_EVENT_MIDI2; a sysex goes as it does for a CLAP input. A CLAP-dialect input whose port also declares
 *    MIDI 2.0 and not MIDI gets a controller and a program change that way too, rather than counted.
 * With note ids `n` (NULL: none, every CLAP note and expression has id -1), a CLAP-dialect input's notes carry ids
 * (omx_clap_note_onoff), poly aftertouch carries its key's id, and with MPE zones `z` (NULL: none read) the zones are
 * read: the configuration messages and RPN 0 (omx_clap_rpn), or a zone the control thread asked for
 * (omx_clap_mpe_zones_want); in a zone, a zone channel's bend, channel pressure and controller 74 become per-note
 * expressions (omx_clap_mpe_in), a master's those of its own zone's notes, whatever else the port reads. A note starts
 * with what its channel sent before it (omx_clap_note_start_kept).
 * A system byte besides sysex (0xf1 and up) is dropped; a channel message longer than three bytes is counted as unmappable.
 * The types each dialect passes, one line each (doc/reference.md repeats them; tests/dialect_doc_check.sh compares):
 * Passes, CLAP only: note on, note off, all sound off, all notes off, reset all controllers, pitch bend, channel pressure, poly pressure.
 * Counts, CLAP only: other controller, program change, sysex.
 * Passes, CLAP and MIDI: note on, note off, every other channel message, sysex.
 * Passes, MIDI: every channel message, sysex.
 * Passes, MIDI MPE: every channel message, sysex only when the port also declares MIDI.
 * Passes, MIDI 2.0: every channel message as MIDI 2.0, sysex only when the port also declares MIDI.
 * Passes, CLAP and MIDI 2.0: note on, note off, all sound off, all notes off, reset all controllers, pitch bend, channel pressure, poly pressure, other controller and program change as MIDI 2.0.
 * Counts, CLAP and MIDI 2.0: sysex.
 * A full block drops what can be lost first: past OMX_HOSTED_STAGE_NOTES_PER_BLOCK - OMX_CLAP_NOTES_RESERVED a message that is
 * not a release is counted and dropped, and a release only past OMX_HOSTED_STAGE_NOTES_PER_BLOCK (OMX_CLAP_NOTES_RESERVED);
 * past OMX_CLAP_SYSEX_PER_BLOCK a sysex is counted and dropped too. A stage with no note input takes none.
 * PRE: `data` holds `size` bytes.
 * POST: none
 */
static inline void omx_clap_note_in_ids(struct omx_clap_stage *s, struct omx_clap_note_ids *n, struct omx_clap_mpe_zones *z,
                                        uint32_t time, const uint8_t *data, size_t size)
{
    const int also_midi = (s->note_dialects & CLAP_NOTE_DIALECT_MIDI) != 0;
    const int also_midi2 = (s->note_dialects & CLAP_NOTE_DIALECT_MIDI2) != 0;
    uint8_t type, channel;
    union omx_clap_note *slot;

    CLAP_HOST_PRE(size == 0 || data != NULL, "note in: a message");
    if (!s->note_inputs || size == 0 || data[0] < 0x80)
        return;
    omx_clap_mpe_wanted_take(n, z);

    if (data[0] == 0xf0)        // sysex: one complete message, any length
    {
        if (!also_midi || size > OMX_CLAP_SYSEX_MAX_BYTES)
        {
            omx_hosted_count(&s->notes_unmappable, 1);
            return;
        }
        if (s->n_sysex >= OMX_CLAP_SYSEX_PER_BLOCK || s->sysex_bytes == NULL)
        {
            omx_hosted_count(&s->sysex_dropped, 1);
            return;
        }
        slot = omx_clap_note_slot(s, time, CLAP_EVENT_MIDI_SYSEX, sizeof(clap_event_midi_sysex_t));
        if (!slot)
            return;
        memcpy(s->sysex_bytes[s->n_sysex], data, size);
        slot->sysex.port_index = 0;
        slot->sysex.buffer = s->sysex_bytes[s->n_sysex];
        slot->sysex.size = (uint32_t)size;
        s->n_sysex++;
        return;
    }

    if (data[0] >= 0xf0)
        return;                 // a system real-time byte: not ours
    if (size > 3)
    {
        omx_hosted_count(&s->notes_unmappable, 1);  // a channel message longer than one can be: no dialect carries it
        return;
    }

    type = data[0] & 0xf0;
    channel = data[0] & 0x0f;

    if (s->note_dialect == CLAP_NOTE_DIALECT_MIDI || s->note_dialect == CLAP_NOTE_DIALECT_MIDI_MPE)
    {
        uint8_t merged[3];

        // MIDI with no MPE declared: a zone's members merged onto its master (omx_clap_mpe_merge); MIDI_MPE, or a MIDI
        // port that also declares MIDI_MPE: raw, the plugin reads the zone itself
        if (n && z && s->note_dialect == CLAP_NOTE_DIALECT_MIDI && !(s->note_dialects & CLAP_NOTE_DIALECT_MIDI_MPE) &&
            omx_clap_mpe_merge(n, z, data, size, merged))
            omx_clap_midi_slot(s, time, merged, size);
        else
            omx_clap_midi_slot(s, time, data, size);
        return;
    }
    if (s->note_dialect == CLAP_NOTE_DIALECT_MIDI2)
    {
        omx_clap_midi2_slot(s, time, data, size);    // every channel message, as its MIDI 2.0 channel voice message
        return;
    }

    if ((type == 0x80 || type == 0x90) && size == 3)
    {
        omx_clap_note_onoff(s, n, time, channel, data[1] & 0x7f, data[2] & 0x7f, type == 0x90 && data[2]);
        if (n && type == 0x90 && data[2])
            omx_clap_note_start_kept(s, n, z, time, channel, data[1] & 0x7f);
        return;
    }

    if (n && type == 0xb0 && size == 3)
    {
        if (omx_clap_rpn(n, z, channel, data[1], data[2]) && !also_midi)
            return;                             // the host read it, and the port takes no raw MIDI
        if (data[1] == 120 || data[1] >= 123)   // the plugin ends every note of the channel
            omx_clap_note_ids_release_channel(n, channel, s->steady_time + (int64_t)time);
    }
    if (type == 0xb0 && size == 3 && data[1] == 121)
    {
        omx_clap_controllers_reset(s, n, z, time, channel);
        if (!also_midi && !also_midi2)
            return;                             // the host did it, and the port takes no controller
    }
    if (n && z && omx_clap_mpe_in(s, n, z, time, type, channel, data, size))
        return;

    if (also_midi)
    {
        omx_clap_midi_slot(s, time, data, size);
        return;
    }

    if (type == 0xb0 && size == 3 && (data[1] == 120 || data[1] >= 123))   // all sound off, all notes off: every key
    {
        omx_clap_note_event(s, time, data[1] == 120 ? CLAP_EVENT_NOTE_CHOKE : CLAP_EVENT_NOTE_OFF, -1, (int16_t)channel, -1, 0.0);
        return;
    }

    if (type == 0xe0 && size == 3)              // pitch bend -> relative tuning, the whole channel
    {
        omx_clap_channel_expr(s, n, time, channel, CLAP_NOTE_EXPRESSION_TUNING, omx_clap_bend_unit(data));
        return;
    }
    if (type == 0xd0 && size == 2)              // channel pressure -> the whole channel
    {
        omx_clap_channel_expr(s, n, time, channel, CLAP_NOTE_EXPRESSION_PRESSURE, (double)(data[1] & 0x7f) / 127.0);
        return;
    }
    if (type == 0xa0 && size == 3)              // poly aftertouch -> one key of the channel, under its note's id
    {
        const int32_t held = n ? n->key_id[channel][data[1] & 0x7f] : -1;

        omx_clap_expr_slot_id(s, time, CLAP_NOTE_EXPRESSION_PRESSURE, held >= 0 ? held : -1, (int16_t)channel, (int16_t)data[1],
                              (double)data[2] / 127.0);
        return;
    }
    if (also_midi2)
    {
        omx_clap_midi2_slot(s, time, data, size);    // a controller or a program change, in the port's other dialect
        return;
    }
    omx_hosted_count(&s->notes_unmappable, 1);  // a controller or a program change: no CLAP note expression carries it
}

/** RT: omx_clap_note_in_ids with no note ids: every CLAP note and expression goes with id -1, and no MPE zone is read. */
static inline void omx_clap_note_in(struct omx_clap_stage *s, uint32_t time, const uint8_t *data, size_t size)
{
    omx_clap_note_in_ids(s, NULL, NULL, time, data, size);
}


/*
************************************************************************************************************************
*           MIDI 2.0: THE UNIVERSAL MIDI PACKET INTO THE SAME LAYER
************************************************************************************************************************
*/

/** UMP message type 2: a MIDI 1.0 channel voice message in one 32-bit word */
#define OMX_CLAP_UMP_MT_MIDI1           0x2u
/** UMP message type 4: a MIDI 2.0 channel voice message in two 32-bit words */
#define OMX_CLAP_UMP_MT_MIDI2           0x4u
/** A per-note pitch bend's full scale, in semitones either way: 48, MPE's member default. A per-note bend sensitivity a
 * device sends (a registered controller) is not read: the range stays 48 (an open question of plugin-hostd#363). */
#define OMX_CLAP_UMP_NOTE_BEND_SEMITONES 48.0
/* The registered per-note controllers read as CLAP note expressions. */
/** Registered per-note controller 1, modulation: read as VIBRATO. */
#define OMX_CLAP_UMP_PNC_MODULATION     1u
/** Registered per-note controller 7, volume: read as VOLUME. */
#define OMX_CLAP_UMP_PNC_VOLUME         7u
/** Registered per-note controller 10, pan: read as PAN. */
#define OMX_CLAP_UMP_PNC_PAN            10u
/** Registered per-note controller 11, expression: read as EXPRESSION. */
#define OMX_CLAP_UMP_PNC_EXPRESSION     11u
/** Registered per-note controller 74, sound controller 5 (brightness): read as BRIGHTNESS. */
#define OMX_CLAP_UMP_PNC_BRIGHTNESS     74u

/** The 32-bit words of a UMP whose first word is `w0`, by its message type: 1, 2, 3 or 4. */
static inline uint32_t omx_clap_ump_words(uint32_t w0)
{
    static const uint8_t words[16] = { 1, 1, 1, 2, 2, 4, 1, 1, 2, 2, 2, 3, 3, 4, 4, 4 };

    return words[w0 >> 28];
}

/** A 32-bit MIDI 2.0 value as 0 to 1, its maximum 1 exactly. */
static inline double omx_clap_ump_unit(uint32_t v)
{
    return (double)v / 4294967295.0;
}

/** A 32-bit MIDI 2.0 bend, centre 0x80000000, as -1 to 1: the centre 0 exactly, the minimum -1. */
static inline double omx_clap_ump_bend(uint32_t v)
{
    return ((double)v - 2147483648.0) / 2147483648.0;
}

/** omx_clap_midi1_from_midi2's own: one MIDI 1.0 message of `len` bytes appended to `out` and `sizes` (undefined after it) */
#define OMX_CLAP_M1(s, d1, d2, len) (out[n][0] = (uint8_t)(s), out[n][1] = (uint8_t)(d1), out[n][2] = (uint8_t)(d2), sizes[n++] = (len))

/**
 * A MIDI 2.0 channel voice message (UMP message type 4, `w` its two words) as the MIDI 1.0 messages the UMP
 * specification's default translation makes of it (the MIDI 2.0 to MIDI 1.0 direction), at most four of three bytes in `out`, the
 * length of each in `sizes`; returns how many, 0 for a message MIDI 1.0 has no form for. Velocity 16 to 7 bits (a note
 * on that would read 0, a note off, is sent with velocity 1), a controller, poly and channel pressure 32 to 7 bits, a
 * pitch bend 32 to 14 bits, a program change with its bank valid as bank select MSB and LSB before it, a registered
 * (assignable) controller as RPN (NRPN) 101/100 (99/98) then data entry 6 and 38 (14 of its 32 bits). What has no
 * MIDI 1.0 form and makes 0: the per-note controllers registered and assignable, per-note pitch bend, per-note
 * management, the relative controllers, and a note's attribute. No state: a running RPN is selected again each time.
 */
static inline uint32_t omx_clap_midi1_from_midi2(const uint32_t w[2], uint8_t out[4][3], uint8_t sizes[4])
{
    const uint32_t status = (w[0] >> 20) & 0xfu, channel = (w[0] >> 16) & 0xfu;
    const uint8_t b2 = (uint8_t)((w[0] >> 8) & 0x7fu), b3 = (uint8_t)(w[0] & 0x7fu);
    uint32_t n = 0;

    switch (status)
    {
    case 0x8:
        OMX_CLAP_M1(0x80u | channel, b2, w[1] >> 25, 3);
        break;
    case 0x9:
    {
        const uint32_t v7 = w[1] >> 25;

        OMX_CLAP_M1(0x90u | channel, b2, v7 ? v7 : 1u, 3);
        break;
    }
    case 0xa:
        OMX_CLAP_M1(0xa0u | channel, b2, w[1] >> 25, 3);
        break;
    case 0xb:
        OMX_CLAP_M1(0xb0u | channel, b2, w[1] >> 25, 3);
        break;
    case 0xc:
        if (w[0] & 1u)          // bank valid
        {
            OMX_CLAP_M1(0xb0u | channel, 0, (w[1] >> 8) & 0x7fu, 3);
            OMX_CLAP_M1(0xb0u | channel, 32, w[1] & 0x7fu, 3);
        }
        OMX_CLAP_M1(0xc0u | channel, (w[1] >> 24) & 0x7fu, 0, 2);
        break;
    case 0xd:
        OMX_CLAP_M1(0xd0u | channel, w[1] >> 25, 0, 2);
        break;
    case 0xe:
    {
        const uint32_t v14 = w[1] >> 18;

        OMX_CLAP_M1(0xe0u | channel, v14 & 0x7fu, v14 >> 7, 3);
        break;
    }
    case 0x2:                   // registered controller: RPN
    case 0x3:                   // assignable controller: NRPN
        OMX_CLAP_M1(0xb0u | channel, status == 0x2 ? 101 : 99, b2, 3);
        OMX_CLAP_M1(0xb0u | channel, status == 0x2 ? 100 : 98, b3, 3);
        OMX_CLAP_M1(0xb0u | channel, 6, w[1] >> 25, 3);
        OMX_CLAP_M1(0xb0u | channel, 38, (w[1] >> 18) & 0x7fu, 3);
        break;
    default:
        break;
    }
#undef OMX_CLAP_M1
    return n;
}

/** Whether a MIDI 2.0 channel voice message ends sound, as omx_clap_midi_is_release says of its MIDI 1.0 form: a note
 * off, all sound off, reset all controllers, all notes off and the modes that imply it, a pedal let go (below the centre). */
static inline int omx_clap_midi2_is_release(const uint32_t w[2])
{
    const uint32_t status = (w[0] >> 20) & 0xfu, index = (w[0] >> 8) & 0x7fu;

    if (status == 0x8)
        return 1;
    if (status != 0xb)
        return 0;
    if (index >= 120 && index != 122)
        return 1;
    return (index == 64 || index == 66 || index == 69) && w[1] < 0x80000000u;
}

/** Whether the note slot `e` is a release: a note off, a choke, or MIDI bytes or words of either dialect that end sound
 * (omx_clap_midi_is_release, omx_clap_midi2_is_release).
 * PRE: `e` is a slot the block wrote. POST: 1 or 0; a note on is 0. */
static inline int omx_clap_note_is_release(const union omx_clap_note *e)
{
    int release;

    CLAP_HOST_PRE(e != NULL, "note is release: a slot");
    switch (e->header.type)
    {
        case CLAP_EVENT_NOTE_OFF:
        case CLAP_EVENT_NOTE_CHOKE:
            release = 1;
            break;
        case CLAP_EVENT_MIDI:
            release = omx_clap_midi_is_release(e->midi.data, 3u);
            break;
        case CLAP_EVENT_MIDI2:
            release = omx_clap_midi2_is_release(e->midi2.data);
            break;
        default:
            release = 0;
    }
    CLAP_HOST_POST(!release || e->header.type != CLAP_EVENT_NOTE_ON, "note is release: a note on is none");
    return release;
}

/**
 * RT, the end of a block's body: the notes written for the block are forgotten, given to the plugin or passed by with it.
 * A block that ran no plugin because it is out of processing (a preset or a state is loading, with the plugin active and
 * its notes sounding) keeps the releases among them for the next block, at its frame 0 and in their order: the note that
 * went on sounding over the load still ends when its key was let go. What would start or change a sound is not kept.
 * PRE: inside the block's cycle bracket, its body done.
 * POST: no sysex is left; the notes left are releases at frame 0, and none after a block that was processing.
 */
static inline void omx_clap_notes_end(struct omx_clap_stage *s)
{
    // a block turns ARMED into PROCESSING and STOPPING into STOPPED at its start: STOPPING here was asked for while it ran
    const uint32_t st = atomic_load_explicit(&s->state, memory_order_acquire);
    const uint32_t n = st == OMX_CLAP_PROCESSING || st == OMX_CLAP_STOPPING ? 0u : s->n_notes;
    uint32_t i, kept = 0;

    CLAP_HOST_PRE(n == 0 || s->notes != NULL, "notes end: a note was written with no store bound");
    for (i = 0; i < n; i++)
    {
        if (!omx_clap_note_is_release(&s->notes[i]))
            continue;
        if (kept != i)
            s->notes[kept] = s->notes[i];
        s->notes[kept++].header.time = 0;
    }
    s->n_notes = kept;
    s->n_sysex = 0;
    CLAP_HOST_POST(s->n_notes <= n && s->n_sysex == 0, "notes end: only what was written is kept");
}

/** RT: a CLAP_EVENT_MIDI2 slot carrying the MIDI 2.0 channel voice message `w` unchanged; a release keeps its reserve. */
static inline void omx_clap_ump_slot(struct omx_clap_stage *s, uint32_t time, const uint32_t w[2])
{
    union omx_clap_note *slot = omx_clap_note_slot_for(s, time, CLAP_EVENT_MIDI2, sizeof(clap_event_midi2_t), omx_clap_midi2_is_release(w));

    if (!slot)
        return;
    slot->midi2.port_index = 0;
    slot->midi2.data[0] = w[0];
    slot->midi2.data[1] = w[1];
    slot->midi2.data[2] = 0;
    slot->midi2.data[3] = 0;
}

/** RT: the MIDI 2.0 message `w` downgraded to MIDI 1.0 (omx_clap_midi1_from_midi2) and read as those bytes are read; one
 * with no MIDI 1.0 form is counted as unmappable. */
static inline void omx_clap_ump_down(struct omx_clap_stage *s, struct omx_clap_note_ids *n, struct omx_clap_mpe_zones *z,
                                     uint32_t time, const uint32_t w[2])
{
    uint8_t m[4][3], sizes[4];
    const uint32_t count = omx_clap_midi1_from_midi2(w, m, sizes);

    if (count == 0)
        omx_hosted_count(&s->notes_unmappable, 1);
    for (uint32_t i = 0; i < count; i++)
        omx_clap_note_in_ids(s, n, z, time, m[i], sizes[i]);
}

/** RT: what CLAP cannot carry of a MIDI 2.0 message on a CLAP-dialect input: as MIDI 2.0 unchanged when the port also
 * declares it, else counted as unmappable. */
static inline void omx_clap_ump_other(struct omx_clap_stage *s, uint32_t time, const uint32_t w[2])
{
    if (s->note_dialects & CLAP_NOTE_DIALECT_MIDI2)
        omx_clap_ump_slot(s, time, w);
    else
        omx_hosted_count(&s->notes_unmappable, 1);
}

/** RT: note expression `expression` of the note sounding on `channel`, `key`: under its id when the ids hold one. */
static inline void omx_clap_ump_note_expr(struct omx_clap_stage *s, const struct omx_clap_note_ids *n, uint32_t time,
                                          int32_t expression, uint8_t channel, uint8_t key, double value)
{
    const int32_t held = n ? n->key_id[channel][key] : -1;

    omx_clap_expr_slot_id(s, time, expression, held >= 0 ? held : -1, (int16_t)channel, (int16_t)key, value);
}

/**
 * RT, ahead of the block it belongs to and in the order it arrived: one Universal MIDI Packet of the note input, `words`
 * its `count` 32-bit words (as many as omx_clap_ump_words says, or more), through the same layer as MIDI 1.0
 * (omx_clap_note_in_ids), into the dialect the input wants.
 *  - Message type 2 (MIDI 1.0 in UMP): its status and data bytes, read exactly as the same bytes from JACK MIDI are.
 *  - Message type 4 (MIDI 2.0 channel voice), by the input's dialect:
 *    - MIDI2: the message unchanged, as CLAP_EVENT_MIDI2.
 *    - MIDI and MIDI_MPE: the standard downgrade to MIDI 1.0 (omx_clap_midi1_from_midi2), then read as those bytes; what
 *      it loses is said there.
 *    - CLAP (whatever else the port declares): a note on or off with its 16-bit velocity whole (velocity / 65535; a
 *      MIDI 2.0 note on of velocity 0 is a note on, as the protocol says) and its note id; per-note pitch bend as
 *      TUNING of that note (OMX_CLAP_UMP_NOTE_BEND_SEMITONES full scale); poly pressure as PRESSURE of that note; the
 *      registered per-note controllers 1, 7, 10, 11 and 74 as VIBRATO, VOLUME, PAN, EXPRESSION and BRIGHTNESS of that
 *      note (VOLUME's 0 to 4 amplitude as twice the value's fraction: the centre 0x80000000 is unity, the top +6 dB);
 *      channel pitch bend, channel pressure and controller 74 at 32 bits, per note in an MPE zone (omx_clap_mpe_apply)
 *      and channel-wide otherwise (bend times bend_semitones), raw-equivalent MIDI 1.0 when the port also declares MIDI
 *      (as their MIDI 1.0 form would go). Every other controller, a program change and a registered or assignable
 *      controller go as their MIDI 1.0 form would (omx_clap_ump_down: RPN 0 and 6 of an MPE zone are read, all sound
 *      off and all notes off end the channel's notes), except that a port that declares MIDI 2.0 and not MIDI takes a
 *      controller or program change unchanged as MIDI 2.0. Another per-note controller (pitch 7.25, #3, among them: CLAP
 *      holds one TUNING per note, which per-note pitch bend already drives), per-note management and the relative
 *      controllers go unchanged as MIDI 2.0 when the port declares it, else are counted as unmappable. A note's
 *      attribute (pitch 7.9 among them) is counted as unmappable; the note itself plays.
 *  - Utility (0), system (1) and stream (15) messages are not ours and are dropped, as a MIDI 1.0 real-time byte is; any
 *    other type (sysex, data, flex data) is counted as unmappable.
 * The group (word 0, bits 24-27) is not read: every group's channels are the input's sixteen. No allocation, no lock.
 * The types each dialect passes, one line each (doc/reference.md repeats them; tests/dialect_doc_check.sh compares):
 * Passes, UMP to CLAP: note on and off with 16-bit velocity, per-note pitch bend, poly pressure, per-note controllers 1 7 10 11 74, channel pitch bend and pressure at 32 bits.
 * Counts, UMP to CLAP only: another per-note controller, per-note management, relative controllers, a note attribute, sysex.
 * Passes, UMP to MIDI and MIDI MPE: every channel voice message with a MIDI 1.0 form, downgraded.
 * Counts, UMP to MIDI and MIDI MPE: per-note controllers, per-note pitch bend, per-note management, relative controllers, sysex.
 * Passes, UMP to MIDI 2.0: every MIDI 2.0 channel voice message unchanged.
 * PRE: `words` holds `count` words.
 * POST: none
 */
static inline void omx_clap_ump_in_ids(struct omx_clap_stage *s, struct omx_clap_note_ids *n, struct omx_clap_mpe_zones *z,
                                       uint32_t time, const uint32_t *words, size_t count)
{
    uint32_t mt, status, channel, w[2];
    uint8_t key;

    CLAP_HOST_PRE(count == 0 || words != NULL, "ump in: a packet");
    if (!s->note_inputs || count == 0)
        return;
    mt = words[0] >> 28;
    if (mt == OMX_CLAP_UMP_MT_MIDI1)
    {
        const uint8_t m[3] = { (uint8_t)(words[0] >> 16), (uint8_t)((words[0] >> 8) & 0x7fu), (uint8_t)(words[0] & 0x7fu) };
        const uint32_t size = omx_clap_midi_size(m[0]);

        if (m[0] >= 0x80 && m[0] < 0xf0 && size)
            omx_clap_note_in_ids(s, n, z, time, m, size);
        return;
    }
    if (mt == 0x0 || mt == 0x1 || mt == 0xf)
        return;
    if (mt != OMX_CLAP_UMP_MT_MIDI2 || count < 2)
    {
        omx_hosted_count(&s->notes_unmappable, 1);
        return;
    }
    w[0] = words[0];
    w[1] = words[1];
    if (s->note_dialect == CLAP_NOTE_DIALECT_MIDI2)
    {
        omx_clap_ump_slot(s, time, w);
        return;
    }
    if (s->note_dialect == CLAP_NOTE_DIALECT_MIDI || s->note_dialect == CLAP_NOTE_DIALECT_MIDI_MPE)
    {
        omx_clap_ump_down(s, n, z, time, w);
        return;
    }

    // the CLAP dialect
    omx_clap_mpe_wanted_take(n, z);
    status = (w[0] >> 20) & 0xfu;
    channel = (w[0] >> 16) & 0xfu;
    key = (uint8_t)((w[0] >> 8) & 0x7fu);
    switch (status)
    {
    case 0x9:
    case 0x8:
        omx_clap_note_onoff_v(s, n, time, (uint8_t)channel, key, (double)(w[1] >> 16) / 65535.0, status == 0x9);
        if (w[0] & 0xffu)       // an attribute: the note plays, what it adds is counted, never silently lost
            omx_hosted_count(&s->notes_unmappable, 1);
        if (n && status == 0x9)
            omx_clap_note_start_kept(s, n, z, time, (uint8_t)channel, key);
        return;
    case 0x6:                   // per-note pitch bend
        omx_clap_ump_note_expr(s, n, time, CLAP_NOTE_EXPRESSION_TUNING, (uint8_t)channel, key,
                               omx_clap_ump_bend(w[1]) * OMX_CLAP_UMP_NOTE_BEND_SEMITONES);
        return;
    case 0xa:                   // poly pressure
        omx_clap_ump_note_expr(s, n, time, CLAP_NOTE_EXPRESSION_PRESSURE, (uint8_t)channel, key, omx_clap_ump_unit(w[1]));
        return;
    case 0x0:                   // registered per-note controller
        switch (w[0] & 0xffu)
        {
        case OMX_CLAP_UMP_PNC_MODULATION:
            omx_clap_ump_note_expr(s, n, time, CLAP_NOTE_EXPRESSION_VIBRATO, (uint8_t)channel, key, omx_clap_ump_unit(w[1]));
            return;
        case OMX_CLAP_UMP_PNC_VOLUME:
            omx_clap_ump_note_expr(s, n, time, CLAP_NOTE_EXPRESSION_VOLUME, (uint8_t)channel, key, (double)w[1] / 2147483648.0);
            return;
        case OMX_CLAP_UMP_PNC_PAN:
            omx_clap_ump_note_expr(s, n, time, CLAP_NOTE_EXPRESSION_PAN, (uint8_t)channel, key, omx_clap_ump_unit(w[1]));
            return;
        case OMX_CLAP_UMP_PNC_EXPRESSION:
            omx_clap_ump_note_expr(s, n, time, CLAP_NOTE_EXPRESSION_EXPRESSION, (uint8_t)channel, key, omx_clap_ump_unit(w[1]));
            return;
        case OMX_CLAP_UMP_PNC_BRIGHTNESS:
            omx_clap_ump_note_expr(s, n, time, CLAP_NOTE_EXPRESSION_BRIGHTNESS, (uint8_t)channel, key, omx_clap_ump_unit(w[1]));
            return;
        default:
            omx_clap_ump_other(s, time, w);
            return;
        }
    case 0xe:                   // channel pitch bend
    case 0xd:                   // channel pressure
    {
        const int bend = status == 0xe;
        const int32_t expression = bend ? CLAP_NOTE_EXPRESSION_TUNING : CLAP_NOTE_EXPRESSION_PRESSURE;
        const double unit = bend ? omx_clap_ump_bend(w[1]) : omx_clap_ump_unit(w[1]);

        if (n && z && omx_clap_mpe_apply(s, n, z, time, (uint8_t)channel, expression, unit))
            return;
        if (s->note_dialects & CLAP_NOTE_DIALECT_MIDI)
        {
            omx_clap_ump_down(s, n, z, time, w);
            return;
        }
        omx_clap_channel_expr(s, n, time, (uint8_t)channel, expression, unit);
        return;
    }
    case 0xb:                   // controller
        if (key == 74 && n && z && omx_clap_mpe_apply(s, n, z, time, (uint8_t)channel, CLAP_NOTE_EXPRESSION_BRIGHTNESS, omx_clap_ump_unit(w[1])))
            return;
        // all sound off, reset all controllers, all notes off and the RPN controllers do what they do in MIDI 1.0; the rest of a MIDI 2.0
        // port's controllers keep their 32 bits
        if ((s->note_dialects & (CLAP_NOTE_DIALECT_MIDI | CLAP_NOTE_DIALECT_MIDI2)) == CLAP_NOTE_DIALECT_MIDI2 &&
            !(key == 120 || key == 121 || key >= 123 || key == 6 || key == 38 || (key >= 98 && key <= 101)))
        {
            omx_clap_ump_slot(s, time, w);
            return;
        }
        omx_clap_ump_down(s, n, z, time, w);
        return;
    case 0xc:                   // program change
        if ((s->note_dialects & (CLAP_NOTE_DIALECT_MIDI | CLAP_NOTE_DIALECT_MIDI2)) == CLAP_NOTE_DIALECT_MIDI2)
        {
            omx_clap_ump_slot(s, time, w);
            return;
        }
        omx_clap_ump_down(s, n, z, time, w);
        return;
    case 0x2:                   // registered controller (RPN): MPE's configuration and bend range are read from it
    case 0x3:                   // assignable controller (NRPN)
        omx_clap_ump_down(s, n, z, time, w);
        return;
    default:                    // assignable per-note controller, relative controllers, per-note management
        omx_clap_ump_other(s, time, w);
        return;
    }
}

/** RT: omx_clap_ump_in_ids with no note ids and no MPE zone. */
static inline void omx_clap_ump_in(struct omx_clap_stage *s, uint32_t time, const uint32_t *words, size_t count)
{
    omx_clap_ump_in_ids(s, NULL, NULL, time, words, count);
}

/** RT: fill every main output channel the plugin reported constant from its sample 0. */
static inline void omx_clap_expand_constant(struct omx_clap_stage *s, uint32_t n)
{
    const uint64_t mask = s->aout[0].constant_mask;
    uint32_t c, i;

    if (mask == 0)
        return;
    for (c = 0; c < s->aout[0].channel_count; c++)
    {
        float *b;
        float v;

        if (!(mask & ((uint64_t)1 << c)))
            continue;
        b = s->aout[0].data32[c];
        v = b[0];
        for (i = 1; i < n; i++)
            b[i] = v;
        omx_hosted_count(&s->constant_channels, 1);
    }
}

/**
 * The stage's process call through the fault trap (fault_trap.h, src/fault_trap.c): 0 with `*status` when the plugin
 * returned; the signal when the trap contained a fault in the call, the stage then faulted OMX_HOSTED_FAULT_TRAPPED. An
 * instance's stage contains a fault inside its own bounce mapping; a stage of its own (guard_off 0) only a SIGFPE.
 * Weak: a program that links this header without libomx-clap has no trap, and its stages call the plugin directly.
 */
#if defined(OMX_CLAP_STAGE_TRAP_DEFINED)
OMX_FAULT_TRAP_EXPORT int omx_clap_stage_process_trapped(struct omx_clap_stage *s, clap_process_status *status);
/** whether the fault trap is linked: the stage then calls the plugin through omx_clap_stage_process_trapped */
#define OMX_CLAP_STAGE_TRAP_LINKED 1
#else
OMX_FAULT_TRAP_EXPORT int omx_clap_stage_process_trapped(struct omx_clap_stage *s, clap_process_status *status) __attribute__((weak));
/** whether the fault trap is linked: the stage then calls the plugin through omx_clap_stage_process_trapped */
#define OMX_CLAP_STAGE_TRAP_LINKED (omx_clap_stage_process_trapped != NULL)
#endif

/** whether the stage's plugin faulted in a call the trap contained: nothing of it is called again */
static inline int omx_clap_stage_trapped(const struct omx_clap_stage *s)
{
    return atomic_load_explicit(&((struct omx_clap_stage *)(uintptr_t)s)->h.fault, memory_order_acquire) == OMX_HOSTED_FAULT_TRAPPED;
}

/**
 * The plugin's half of a block before the scan: drain, process, flush-to-zero, expand, on the main buffers as they are
 * bound for the block. OMX_HOSTED_BLOCK_ERROR on a process error, OMX_HOSTED_BLOCK_TRAPPED when the call faulted and
 * the fault trap contained it (or the plugin faulted so before: it is not called), OMX_HOSTED_BLOCK_USABLE otherwise: the
 * caller scans the output where the plugin wrote it. `*said`, when `said` is not NULL, is the status process() returned
 * (CLAP_PROCESS_ERROR on a trapped call).
 */
static inline int omx_clap_process_block(struct omx_clap_stage *s, uint32_t n, clap_process_status *said)
{
    clap_process_status status;
    int quiet;

    if (omx_clap_stage_trapped(s))
        return OMX_HOSTED_BLOCK_TRAPPED;    // a plugin that faulted is never called again (the warm-up's later blocks)
    quiet = omx_clap_block_quiet(s);

    // a quiet block hands the plugin the empty list and drains nothing: no event is built, and neither the stage's
    // list nor the instance's around it is read
    if (quiet)
        s->proc.in_events = omx_clap_no_events();
    else
        omx_clap_drain(s);
    s->aout[0].constant_mask = 0;   ///< the plugin's to set; never carried from the last block
    // the inputs' masks are the plugin's to set too: the process list is the stage's `ain` or the instance's `ains`
    for (uint32_t i = 0; i < s->proc.audio_inputs_count; i++)
        ((clap_audio_buffer_t *)s->proc.audio_inputs)[i].constant_mask = 0;
    s->proc.steady_time = s->steady_time;
    s->proc.frames_count = n;
    if (s->note_inputs && !quiet)
        atomic_store_explicit(&s->notes_visible, 1, memory_order_release);
    {
        struct omx_abi_guard *const g = omx_clap_stage_guard(s);

        if (OMX_CLAP_STAGE_TRAP_LINKED)
        {
            if (omx_clap_stage_process_trapped(s, &status) != 0)
            {
                // a fault the trap contained: the stage is faulted for good and the plugin's output is not read. What
                // the block set up for the call is put back as a returning call leaves it
                if (g)
                    omx_abi_guard_block(g);
                if (quiet)
                    s->proc.in_events = &s->in_events;
                else if (s->note_inputs)
                    atomic_store_explicit(&s->notes_visible, 0, memory_order_release);
                omx_denormals_off();
                s->steady_time += (int64_t)n;
                s->n_events = 0;
                if (said)
                    *said = CLAP_PROCESS_ERROR;
                return OMX_HOSTED_BLOCK_TRAPPED;
            }
        }
        else
            status = (clap_process_status)(int32_t)omx_abi_g(g, "process", (const void *)s->plugin->process, OMX_ABI_A(s->plugin),
                                                             OMX_ABI_A(&s->proc), 0, 0, 0, 0);
        if (g)
            omx_abi_guard_block(g);
    }
    if (quiet)
        s->proc.in_events = &s->in_events;
    else if (s->note_inputs)
    {
        atomic_store_explicit(&s->notes_visible, 0, memory_order_release);
        omx_hosted_count(&s->notes_delivered, s->n_notes);
    }
    omx_denormals_off();
    s->steady_time += (int64_t)n;
    s->n_events = 0;
    if (said)
        *said = status;
    if (status == CLAP_PROCESS_ERROR)
        return OMX_HOSTED_BLOCK_ERROR;       // counted once, in the strike (omx_hosted_run_end_why)
    if (s->passthrough)
    {
        // the pass-through: the plugin was handed no audio, the lane's input is its output, bit for bit
        const uint32_t pair = s->ain.channel_count < s->aout[0].channel_count ? s->ain.channel_count : s->aout[0].channel_count;

        for (uint32_t c = 0; c < pair; c++)
            if (s->aout[0].data32[c] != s->ain.data32[c])
                memcpy(s->aout[0].data32[c], s->ain.data32[c], n * sizeof(float));
    }
    omx_clap_expand_constant(s, n);
    return OMX_HOSTED_BLOCK_USABLE;
}

/**
 * The plugin's half of a block: drain, process, flush-to-zero, expand, then the scan of the bounce's output legs.
 * Shared by the live body and the warm-up so the warm-up exercises exactly the path the RT will. Returns 1 when the
 * output is usable, 0 when the block must be discarded (a process error or, for a stage that scans, a non-finite
 * sample). `*said`, when `said` is not NULL, is the status process() returned.
 */
static inline int omx_clap_run_plugin_status(struct omx_clap_stage *s, uint32_t n, clap_process_status *said)
{
    const int block = omx_clap_process_block(s, n, said);

    if (block != OMX_HOSTED_BLOCK_USABLE)
        return block;
    return omx_hosted_out_finite(&s->h, n) ? OMX_HOSTED_BLOCK_USABLE : OMX_HOSTED_BLOCK_NONFINITE;
}

/** RT: omx_clap_run_plugin_status, the plugin's process status not kept. */
static inline int omx_clap_run_plugin(struct omx_clap_stage *s, uint32_t n)
{
    return omx_clap_run_plugin_status(s, n, NULL);
}

/** whether auxiliary output channel `k` (of the flat list, port by port) writes the caller's buffer, not its scratch:
 * only a bound channel is read, so only a bound channel is guarded and silenced */
static inline int omx_clap_aux_out_bound(const struct omx_clap_stage *s, uint32_t k)
{
    return s->aux_ptrs[k] != s->aux_scratch[k];
}

/**
 * RT, a live block the plugin ran with the verdict `usable` on its main output: every bound auxiliary output channel scanned
 * when the stage guards for non-finite output (one non-finite sample makes the block OMX_HOSTED_BLOCK_NONFINITE, which
 * strikes and delivers as a main one does) and, the block still usable, clamped when the stage clamps (counted in
 * clamped_samples). Returns the block's verdict.
 */
static inline int omx_clap_aux_out_guard(struct omx_clap_stage *s, int usable, uint32_t n)
{
    uint32_t i, c, moved = 0;

    if (s->aux_bound_channels == 0)
        return usable;
    if (usable == OMX_HOSTED_BLOCK_USABLE && (s->h.guards & OMX_HOSTED_GUARD_NONFINITE))
        for (i = 0; i < s->n_aux && usable == OMX_HOSTED_BLOCK_USABLE; i++)
            for (c = 0; c < s->aout[1 + i].channel_count; c++)
                if (omx_clap_aux_out_bound(s, s->aux_base[i] + c) && !omx_block_finite(s->aout[1 + i].data32[c], n))
                {
                    usable = OMX_HOSTED_BLOCK_NONFINITE;
                    break;
                }
    if (usable != OMX_HOSTED_BLOCK_USABLE || !(s->h.guards & OMX_HOSTED_GUARD_CLAMP))
        return usable;
    for (i = 0; i < s->n_aux; i++)
        for (c = 0; c < s->aout[1 + i].channel_count; c++)
            if (omx_clap_aux_out_bound(s, s->aux_base[i] + c))
                moved += omx_hosted_clamp(s->aout[1 + i].data32[c], n);
    if (moved)
        omx_hosted_count(&s->h.clamped_samples, moved);
    return usable;
}

/**
 * RT, a block whose auxiliary outputs the plugin did not write usable (not processing, a block longer than the bounce,
 * a bypass, a fault, an unusable block, a sleep): each bound auxiliary output channel silent for the block, never the
 * last block's samples again; a scratch block nothing reads is left. At most max_block frames, the length every bound
 * block has.
 */
static inline void omx_clap_aux_out_silence(struct omx_clap_stage *s, uint32_t n)
{
    const uint32_t m = n < s->h.max_block ? n : s->h.max_block;
    uint32_t i, c;

    if (s->aux_bound_channels == 0)
        return;
    for (i = 0; i < s->n_aux; i++)
        for (c = 0; c < s->aout[1 + i].channel_count; c++)
            if (omx_clap_aux_out_bound(s, s->aux_base[i] + c))
                memset(s->aout[1 + i].data32[c], 0, m * sizeof(float));
}

/**
 * The transport a host holds, as a processing block hands it to the plugin: `flags` the CLAP_TRANSPORT_* bits that
 * are valid (0: none, and the plugin gets a NULL transport), and each value under its flag. Beats and seconds are
 * CLAP's fixed point (clap_beattime, clap_sectime).
 */
struct omx_clap_transport
{
    uint32_t flags;  ///< CLAP_TRANSPORT_* bits that are valid; 0 for none
    double tempo;  ///< bpm, under CLAP_TRANSPORT_HAS_TEMPO
    clap_beattime song_pos_beats;  ///< position in beats, under CLAP_TRANSPORT_HAS_BEATS_TIMELINE
    clap_sectime song_pos_seconds;  ///< position in seconds, under CLAP_TRANSPORT_HAS_SECONDS_TIMELINE
    clap_beattime bar_start;  ///< start of the current bar, under CLAP_TRANSPORT_HAS_BEATS_TIMELINE
    int32_t bar_number;  ///< the bar at song position 0 is number 0, under CLAP_TRANSPORT_HAS_BEATS_TIMELINE
    uint16_t tsig_num;  ///< time signature numerator, under CLAP_TRANSPORT_HAS_TIME_SIGNATURE
    uint16_t tsig_denom;  ///< time signature denominator, under CLAP_TRANSPORT_HAS_TIME_SIGNATURE
};

/**
 * A host's published transport: the fields as atomic words, guarded by a sequence (odd while a publish is under way).
 * It has one writer, which publishes it whole with omx_clap_transport_publish: the control thread, or an audio thread
 * that publishes once per cycle (a console counting its song position in frames), never both. Any number of audio
 * threads read it whole with omx_clap_transport_read, in the same cycle as the writer or not, so one block never pairs
 * the fields of two publishes. Neither side allocates, locks or calls out. Its storage is the caller's and must outlive
 * the instance's publication.
 *
 * The ordering, with no standalone fence (which ThreadSanitizer cannot see): the writer makes the sequence odd, stores
 * each field with release, and makes the sequence even with release; a reader loads the sequence and each field with
 * acquire, then the sequence again. A field the reader took from a publish that had begun synchronises with that
 * publish's odd store, so the second load of the sequence cannot read the even value of the first, and the read is
 * tried again.
 */
struct omx_clap_transport_src
{
    _Atomic uint32_t seq;  ///< odd while a publish is under way
    _Atomic uint32_t flags;  ///< the CLAP_TRANSPORT_* bits that are valid
    _Atomic uint64_t tempo_bits;  ///< the bpm as the bits of a double
    _Atomic clap_beattime song_pos_beats;  ///< position in beats
    _Atomic clap_sectime song_pos_seconds;  ///< position in seconds
    _Atomic clap_beattime bar_start;  ///< start of the current bar
    _Atomic int32_t bar_number;  ///< the bar number
    _Atomic uint16_t tsig_num;  ///< time signature numerator
    _Atomic uint16_t tsig_denom;  ///< time signature denominator
};

/** The one writer, the control thread or an audio thread (RT-safe: no allocation, lock or call out): publish `t`
 * whole. Seen by the next read; the sequence is odd while it is written. */
static inline void omx_clap_transport_publish(struct omx_clap_transport_src *src, const struct omx_clap_transport *t)
{
    uint64_t bpm_bits = 0;
    uint32_t seq = atomic_load_explicit(&src->seq, memory_order_relaxed);

    memcpy(&bpm_bits, &t->tempo, sizeof bpm_bits);
    atomic_store_explicit(&src->seq, seq + 1u, memory_order_relaxed);
    atomic_store_explicit(&src->flags, t->flags, memory_order_release);
    atomic_store_explicit(&src->tempo_bits, bpm_bits, memory_order_release);
    atomic_store_explicit(&src->song_pos_beats, t->song_pos_beats, memory_order_release);
    atomic_store_explicit(&src->song_pos_seconds, t->song_pos_seconds, memory_order_release);
    atomic_store_explicit(&src->bar_start, t->bar_start, memory_order_release);
    atomic_store_explicit(&src->bar_number, t->bar_number, memory_order_release);
    atomic_store_explicit(&src->tsig_num, t->tsig_num, memory_order_release);
    atomic_store_explicit(&src->tsig_denom, t->tsig_denom, memory_order_release);
    atomic_store_explicit(&src->seq, seq + 2u, memory_order_release);
}

/**
 * RT: read the published transport into `out`, whole. Retries a few times while a publish runs over it; 0 when none of
 * the tries reads whole, and `out` is then left as the caller had it (the block keeps the last record it read).
 */
static inline int omx_clap_transport_read(const struct omx_clap_transport_src *src, struct omx_clap_transport *out)
{
    for (int tries = 0; tries < 4; tries++)
    {
        const uint32_t s1 = atomic_load_explicit(&src->seq, memory_order_acquire);
        uint64_t bpm_bits;
        struct omx_clap_transport t;

        if (s1 & 1u)
            continue;
        t.flags = atomic_load_explicit(&src->flags, memory_order_acquire);
        bpm_bits = atomic_load_explicit(&src->tempo_bits, memory_order_acquire);
        t.song_pos_beats = atomic_load_explicit(&src->song_pos_beats, memory_order_acquire);
        t.song_pos_seconds = atomic_load_explicit(&src->song_pos_seconds, memory_order_acquire);
        t.bar_start = atomic_load_explicit(&src->bar_start, memory_order_acquire);
        t.bar_number = atomic_load_explicit(&src->bar_number, memory_order_acquire);
        t.tsig_num = atomic_load_explicit(&src->tsig_num, memory_order_acquire);
        t.tsig_denom = atomic_load_explicit(&src->tsig_denom, memory_order_acquire);
        if (atomic_load_explicit(&src->seq, memory_order_relaxed) != s1)
            continue;
        memcpy(&t.tempo, &bpm_bits, sizeof t.tempo);
        *out = t;
        return 1;
    }
    return 0;
}

/**
 * The transport a processing block hands the plugin: the valid fields of `rec` under their flags, written into `t`
 * only here, inside the cycle bracket of a PROCESSING stage, and withdrawn when the block returns. A stage that is not
 * processing (idle, warming up, held by the control thread) never sees `t` written.
 */
static inline void omx_clap_transport_fill(clap_event_transport_t *t, const struct omx_clap_transport *rec)
{
    memset(t, 0, sizeof(*t));
    t->header.size = sizeof(*t);
    t->header.time = 0;
    t->header.space_id = CLAP_CORE_EVENT_SPACE_ID;
    t->header.type = CLAP_EVENT_TRANSPORT;
    t->header.flags = 0;
    t->flags = rec->flags;
    t->song_pos_beats = rec->song_pos_beats;
    t->song_pos_seconds = rec->song_pos_seconds;
    t->tempo = rec->tempo;
    t->tempo_inc = 0.0;
    t->bar_start = rec->bar_start;
    t->bar_number = rec->bar_number;
    t->tsig_num = rec->tsig_num;
    t->tsig_denom = rec->tsig_denom;
}

/** The main input's channels as the stage was bound: 0 for a source. */
static inline uint32_t omx_clap_main_in_channels(const struct omx_clap_stage *s)
{
    return !s->h.n_in ? 0 : s->passthrough ? s->ain.channel_count : s->proc.audio_inputs[0].channel_count;
}

/** The samples a dry block is folded at a time on its way through a ring (omx_clap_bypass_dry, omx_clap_bypass_feed):
 * a piece on the stack, the size omx_clap_bypass_dry holds an in-place piece in. */
#define OMX_CLAP_DRY_PIECE 256u

/** RT: is every one of the `m` samples of `out` within the largest of the `n_in` channels of `ins` at `from` it was
 * folded from, to a float's rounding? The postcondition of omx_clap_dry_fold, evaluated only by a consumer that states
 * contracts. */
static inline int omx_clap_dry_fold_bounded(const float *const *ins, uint32_t n_in, const float *out, uint32_t from, uint32_t m)
{
    uint32_t i, c;

    for (i = 0; i < m; i++)
    {
        float peak = 0.0f;

        for (c = 0; c < n_in; c++)
            if (fabsf(ins[c][from + i]) > peak)
                peak = fabsf(ins[c][from + i]);
        if (!(fabsf(out[i]) <= peak + peak * 1e-6f))
            return 0;
    }
    return 1;
}

/**
 * RT: the fold of a signal of `n_in` channels into one, the dry of a stage whose main output has one channel while its
 * input has more: `out[i]` is the mean of `ins[c][from + i]` over the channels, (L+R)/2 for a stereo signal and 1/n_in
 * of the sum for one of n_in, the law a chain gives a signal entering a mono input (docs/chain.md). What every channel
 * carries alike, a sound in the centre, keeps its level; a sound in one channel of two reaches the output 6.02 dB lower;
 * the fold never exceeds the largest channel it was made of. So a bypassed plugin of 2 in and 1 out passes (L+R)/2,
 * never L alone. Every channel of a sample is read before that sample is written, so `out` may be one of the inputs
 * offset by `from` (a block in place on an input), and `from` lets a ring fold a block a piece at a time.
 * PRE: `n_in` is 2 or more; `ins` holds `n_in` buffers of `from + m` samples and `out` `m` (CLAP_HOST_PRE: checked by a
 * consumer that states contracts, nothing on a release build's audio thread).
 * POST: `out` holds the fold, within the largest channel it was made of to a float's rounding (omx_clap_dry_fold_bounded,
 * CLAP_HOST_POST).
 * Invariant: the gain is 1/n_in, so the gain times `n_in` is 1 to a float's rounding, as the chain's fold_gain has it.
 */
static inline void omx_clap_dry_fold(const float *const *ins, uint32_t n_in, float *out, uint32_t from, uint32_t m)
{
    const float gain = 1.0f / (float)n_in;
    uint32_t i, c;

    CLAP_HOST_PRE(n_in >= 2u && ins != NULL && (m == 0u || out != NULL), "dry fold: two channels or more into one");
    CLAP_HOST_PRE(fabsf(gain * (float)n_in - 1.0f) < 1e-6f, "dry fold: the gain is 1/n");
    for (i = 0; i < m; i++)
    {
        float sum = ins[0][from + i];

        for (c = 1; c < n_in; c++)
            sum += ins[c][from + i];
        out[i] = sum * gain;
    }
    CLAP_HOST_POST(omx_clap_dry_fold_bounded(ins, n_in, out, from, m), "dry fold: within the largest channel");
}

/** RT: the dry block of the wide path: output channel `c` is input channel c, the last input past them, silence for a
 * source; and one output of two inputs or more is their fold (omx_clap_dry_fold), as a chain folds a signal into a mono
 * input, so a bypassed plugin of 2 in and 1 out passes (L+R)/2.
 * PRE: `outs` holds `n_out` buffers of `n` samples and `ins` `n_in` (not read, and may be NULL, when `n_in` is 0).
 * POST: every output holds its dry: the fold on one output of a wider input, else the channel it maps to.
 * Invariant: no buffer is copied onto itself; a fold reads every input of a sample before it writes the sample. */
static inline void omx_clap_ports_dry(const float *const *ins, uint32_t n_in, float *const *outs, uint32_t n_out, uint32_t n)
{
    uint32_t c;

    CLAP_HOST_PRE((n_out == 0u || outs != NULL) && (n_in == 0u || ins != NULL), "ports dry: the buffers");
    if (n_out == 1u && n_in >= 2u)
    {
        omx_clap_dry_fold(ins, n_in, outs[0], 0u, n);
        return;
    }
    for (c = 0; c < n_out; c++)
    {
        if (n_in == 0)
        {
            memset(outs[c], 0, n * sizeof(float));
        }
        else
        {
            const float *in = ins[c < n_in ? c : n_in - 1];

            if (outs[c] != in)
                memcpy(outs[c], in, n * sizeof(float));
        }
    }
}

/**
 * RT: the ring's block moves, each at most two memcpy/memset segments around the ring's end (#279): `n` samples of
 * `in` (silence for NULL) written from `pos`, and `n` samples read from `from` onto `out`. The same samples, in the
 * same places, as the per-sample walk they replace: the ring is a plain array and a write and a read never meet
 * inside one block (the read trails the write by `delay` < cap), so the order of the copies cannot change a value.
 */
static inline void omx_clap_ring_write(float *ring, uint32_t cap, uint32_t pos, const float *in, uint32_t n)
{
    while (n > 0u)
    {
        const uint32_t k = cap - pos < n ? cap - pos : n;

        if (in)
            memcpy(ring + pos, in, k * sizeof(float)), in += k;
        else
            memset(ring + pos, 0, k * sizeof(float));
        n -= k;
        pos = pos + k == cap ? 0u : pos + k;
    }
}

/** RT: `n` samples of the ring read from `from` onto `out`, at most two memcpy segments around the ring's end (#279). */
static inline void omx_clap_ring_read(const float *ring, uint32_t cap, uint32_t from, float *out, uint32_t n)
{
    while (n > 0u)
    {
        const uint32_t k = cap - from < n ? cap - from : n;

        memcpy(out, ring + from, k * sizeof(float));
        out += k;
        n -= k;
        from = from + k == cap ? 0u : from + k;
    }
}

/**
 * RT: the bypass dry-path delay (#1): each of the `n_out` channels gets `ins[c]` (the last input past n_in, silence
 * for a source, as omx_clap_ports_dry maps them) written into its own ring and the sample the delay's `frames` behind
 * the one just written read back onto `outs[c]`, so a commanded bypass's dry path lags the input the same as the
 * published latency the wet path would cost. Falls back to the immediate copy (omx_clap_ports_dry) while the ring is
 * unarmed (no latency published, or arm_bypass_delay's allocation failed) and for a stage of its own, which has none. `ins[c] == outs[c]` (an in-place lane) is
 * safe: the sample is read into a local before the ring it feeds is written. One output of two inputs or more has one
 * ring, which holds their fold (omx_clap_dry_fold, as omx_clap_ports_dry delivers it): a bypassed plugin of 2 in and 1
 * out passes (L+R)/2 delayed, never L. The fold is made a piece at a time (OMX_CLAP_DRY_PIECE) into a local before
 * the ring is read onto the output, so an output on one of the inputs reads every input before it is written.
 * PRE: `outs` holds `n_out` buffers of `n` samples and `ins` `n_in` (NULL allowed when `n_in` is 0); the ring, when
 * armed, has `frames` < `cap`.
 * POST: every output holds its dry `frames` behind (the fold on one output of a wider input), the ring holds this
 * block's dry after the frames before it, `pos` moved by `n`, and the stage is marked lagged.
 * Invariant: a read never reaches a sample the same piece writes, so the order of the copies cannot change a value.
 */
static inline void omx_clap_bypass_dry(struct omx_clap_stage *s, const float *const *ins, uint32_t n_in, float *const *outs, uint32_t n_out, uint32_t n)
{
    struct omx_clap_bypass_delay *const d = omx_clap_stage_bypass_delay(s);
    const uint32_t cap = d ? atomic_load(&d->cap) : 0u, delay = cap ? d->frames : 0u;
    uint32_t pos, c;

    CLAP_HOST_PRE((n_out == 0u || outs != NULL) && (n_in == 0u || ins != NULL) && (cap == 0u || delay < cap), "bypass dry: the buffers and the ring");
    if (cap == 0u || n_out == 0u)
    {
        omx_clap_ports_dry(ins, n_in, outs, n_out, n);
        return;
    }
    pos = d->pos;
    if (n_out == 1u && n_in >= 2u)
    {
        // the fold: one ring, fed a piece at a time from `held`, so an output on one of the inputs reads every input
        // before the ring is read onto it; whole when the slack holds the block, else in pieces no longer than the
        // delay, as the channels below
        float held[OMX_CLAP_DRY_PIECE];
        float *const out = outs[0];
        uint32_t done = 0u;

        if (d->channels == 0u)
            omx_clap_ports_dry(ins, n_in, outs, n_out, n);     // a ring sized for no channel: undelayed, as any channel past the ring's
        else if (n <= cap - delay - 1u)
        {
            const uint32_t from = pos + cap - delay >= cap ? pos - delay : pos + cap - delay;

            while (done < n)
            {
                const uint32_t m = n - done < OMX_CLAP_DRY_PIECE ? n - done : OMX_CLAP_DRY_PIECE;

                omx_clap_dry_fold(ins, n_in, held, done, m);
                omx_clap_ring_write(d->ring, cap, (uint32_t)(((uint64_t)pos + done) % cap), held, m);
                done += m;
            }
            omx_clap_ring_read(d->ring, cap, from, out, n);
        }
        else
            while (done < n)
            {
                const uint32_t piece = delay == 0u ? n - done : (n - done < delay ? n - done : delay);
                const uint32_t m = piece < OMX_CLAP_DRY_PIECE ? piece : OMX_CLAP_DRY_PIECE;
                const uint32_t p = (uint32_t)(((uint64_t)pos + done) % cap);
                const uint32_t from = p + cap - delay >= cap ? p - delay : p + cap - delay;

                omx_clap_dry_fold(ins, n_in, held, done, m);
                omx_clap_ring_read(d->ring, cap, from, out + done, m);
                omx_clap_ring_write(d->ring, cap, p, held, m);
                done += m;
            }
        d->pos = (uint32_t)(((uint64_t)pos + n) % cap);
        d->lagged = 1u;
        return;
    }
    for (c = 0; c < n_out && c < d->channels; c++)
    {
        float *const ring = d->ring + (size_t)c * cap;
        const float *in = n_in == 0 ? NULL : ins[c < n_in ? c : n_in - 1];
        float *const out = outs[c];
        uint32_t done = 0u;

        if (n <= cap - delay - 1u)     // the slack holds the block: write it whole, then read it whole, `delay` behind
        {
            const uint32_t from = pos + cap - delay >= cap ? pos - delay : pos + cap - delay;

            omx_clap_ring_write(ring, cap, pos, in, n);
            omx_clap_ring_read(ring, cap, from, out, n);
            continue;
        }
        // The block in pieces no longer than the delay: a piece's reads (`delay` behind its writes) then never reach
        // a sample the same piece writes, so read-then-write per piece is the per-sample walk's order, and an
        // in-place lane (`in == out`) reads each input before it is overwritten by the copy of the ring.
        while (done < n)
        {
            const uint32_t step = delay == 0u ? n - done : (n - done < delay ? n - done : delay);
            const uint32_t p = (uint32_t)(((uint64_t)pos + done) % cap);
            const uint32_t from = p + cap - delay >= cap ? p - delay : p + cap - delay;
            float held[256];
            const float *src = in ? in + done : NULL;

            if (src && src == out + done)     // in place: keep the input this piece writes into the ring
            {
                uint32_t k;

                for (k = 0; k < step; k += 256u)
                {
                    const uint32_t m = step - k < 256u ? step - k : 256u;

                    memcpy(held, src + k, m * sizeof(float));
                    omx_clap_ring_read(ring, cap, (uint32_t)(((uint64_t)from + k) % cap), out + done + k, m);
                    omx_clap_ring_write(ring, cap, (uint32_t)(((uint64_t)p + k) % cap), held, m);
                }
            }
            else
            {
                omx_clap_ring_read(ring, cap, from, out + done, step);
                omx_clap_ring_write(ring, cap, p, src, step);
            }
            done += step;
        }
    }
    for (; c < n_out; c++)     // a channel the ring was not sized for passes undelayed rather than unwritten
    {
        const float *const in = n_in == 0 ? NULL : ins[c < n_in ? c : n_in - 1];

        if (in == NULL)
            memset(outs[c], 0, n * sizeof(float));
        else if (outs[c] != in)
            memcpy(outs[c], in, n * sizeof(float));
    }
    d->pos = (uint32_t)(((uint64_t)pos + n) % cap);
    d->lagged = 1u;
    CLAP_HOST_POST(d->pos < cap, "bypass dry: the cursor stays in the ring");
}

/**
 * RT: a block that is not a commanded bypass's dry one written into the delay's ring, nothing read back: the input of
 * each of the `n_out` channels as omx_clap_bypass_dry maps them. Every block passes here or through
 * omx_clap_bypass_dry, one of a held or stopped stage too (omx_clap_bypass_held), so the ring always holds the last
 * `frames` of input and a bypass commanded on any block reads the frames before it, not silence; the one ring of a
 * mono output of a wider input holds the fold (omx_clap_dry_fold),
 * the dry such a bypass reads. Nothing to do while the ring is unarmed or for a stage of its own.
 * PRE: `ins` holds `n_in` buffers of `n` samples (NULL allowed when `n_in` is 0).
 * POST: the ring holds this block's dry after the frames before it, `pos` moved by `n`, the stage marked not lagged;
 * no output is written.
 * Invariant: what this writes is what omx_clap_bypass_dry would have written for the same block, sample for sample. */
static inline void omx_clap_bypass_feed(struct omx_clap_stage *s, const float *const *ins, uint32_t n_in, uint32_t n_out, uint32_t n)
{
    struct omx_clap_bypass_delay *const d = omx_clap_stage_bypass_delay(s);
    const uint32_t cap = d ? atomic_load(&d->cap) : 0u;
    uint32_t pos, c;

    CLAP_HOST_PRE(n_in == 0u || ins != NULL, "bypass feed: the inputs");
    if (cap == 0u || n_out == 0u)
        return;
    pos = d->pos;
    if (n_out == 1u && n_in >= 2u)
    {
        float held[OMX_CLAP_DRY_PIECE];
        uint32_t done = 0u;

        while (done < n && d->channels != 0u)     // the fold, a piece at a time, as omx_clap_bypass_dry feeds it
        {
            const uint32_t m = n - done < OMX_CLAP_DRY_PIECE ? n - done : OMX_CLAP_DRY_PIECE;

            omx_clap_dry_fold(ins, n_in, held, done, m);
            omx_clap_ring_write(d->ring, cap, (uint32_t)(((uint64_t)pos + done) % cap), held, m);
            done += m;
        }
    }
    else
        for (c = 0; c < n_out && c < d->channels; c++)
        {
            const float *const in = n_in == 0 ? NULL : ins[c < n_in ? c : n_in - 1];

            omx_clap_ring_write(d->ring + (size_t)c * cap, cap, pos, in, n);
        }
    d->pos = (uint32_t)(((uint64_t)pos + n) % cap);
    d->lagged = 0u;
    CLAP_HOST_POST(d->pos < cap, "bypass feed: the cursor stays in the ring");
}

/**
 * RT: the dry side of a block the plugin also ran, for its fade: 1 when the delayed dry was written onto `dry` (the
 * block fades into a commanded bypass, `bypassed` nonzero, or out of one, the last dry delivered being the delayed
 * one), so the fade reads the same dry the steady bypass delivers and no frame jumps at either end of it; 0 when the
 * block was only fed to the ring and its dry is the input as it stands (a steady wet block, a fault's fade, the ring
 * unarmed). `dry[c]` may be `ins[c]`.
 * PRE: `ins` holds `n_in` buffers of `n` samples (NULL allowed when `n_in` is 0) and `dry` `n_out`.
 * POST: an armed ring holds this block after the frames before it; `dry` is written only for a 1.
 */
static inline int omx_clap_bypass_side(struct omx_clap_stage *s, const float *const *ins, uint32_t n_in, float *const *dry, uint32_t n_out,
                                       uint32_t n, int bypassed)
{
    struct omx_clap_bypass_delay *const d = omx_clap_stage_bypass_delay(s);
    const uint32_t cap = d ? atomic_load(&d->cap) : 0u;

    CLAP_HOST_PRE((n_in == 0u || ins != NULL) && dry != NULL, "bypass side: the inputs and the dry");
    if (cap == 0u)
        return 0;
    if (!bypassed && !d->lagged)
    {
        omx_clap_bypass_feed(s, ins, n_in, n_out, n);
        return 0;
    }
    omx_clap_bypass_dry(s, ins, n_in, dry, n_out, n);
    d->lagged = bypassed ? 1u : 0u;
    CLAP_HOST_POST(d->pos < cap, "bypass side: the cursor stays in the ring");
    return 1;
}

/**
 * RT: the dry side of a block the plugin is not called for because the stage is not processing: held by the control
 * thread (OMX_CLAP_HELD, a flush, a reset, a state load), stopped, or not armed yet. 1 when the delayed dry was written
 * onto `dry`: for a commanded bypass, and while the dry delivered last was the delayed one, so a bypass lifted in the
 * hold stays on it until the plugin's first block fades it out. 0 when the block was only fed to the ring and its dry is
 * the input as it stands. A bypassed plugin's lane so keeps its delay whatever the control thread does with the stage,
 * and the block the stage comes back on finds the input of the held ones in the ring. `dry[c]` may be `ins[c]`.
 * PRE: `ins` holds `n_in` buffers of `n` samples (NULL allowed when `n_in` is 0) and `dry` `n_out`.
 * POST: an armed ring holds this block after the frames before it; `dry` is written only for a 1.
 */
static inline int omx_clap_bypass_held(struct omx_clap_stage *s, const float *const *ins, uint32_t n_in, float *const *dry, uint32_t n_out,
                                       uint32_t n)
{
    const struct omx_clap_bypass_delay *const d = omx_clap_stage_bypass_delay(s);
    const int late = atomic_load_explicit(&s->h.bypass, memory_order_acquire) != 0u || (d != NULL && atomic_load(&d->cap) != 0u && d->lagged != 0u);
    int wrote;

    CLAP_HOST_PRE((n_in == 0u || ins != NULL) && dry != NULL, "bypass held: the inputs and the dry");
    wrote = omx_clap_bypass_side(s, ins, n_in, dry, n_out, n, late);
    CLAP_HOST_POST(late || !wrote, "bypass held: a delayed dry only for a bypass or the one it still leaves");
    return wrote;
}

/**
 * RT: whether the two-leg lane is omx_clap_ports_right's: a stereo input to a mono output run on its ports
 * (omx_clap_run_ports, omx_clap_host_run_ports), whose right leg is the bounce's own right output, which a mono output
 * never writes, and whose caller keeps the left leg alone. The dry such a lane delivers on the left is the fold of its
 * two legs (omx_clap_lane_fold), as the wide path delivers a mono output of a wider input (omx_clap_ports_dry): a
 * bypassed plugin of 2 in and 1 out passes (L+R)/2 on its one output, never L. A caller's own lane of two legs,
 * whatever the plugin's ports, is never folded: both legs leave as they came. An oversize block of such ports comes
 * through omx_clap_run_io instead (omx_clap_ports_right hands no leg for it), whose one leg is the fold already.
 * PRE: `s` is bound; `r` is the lane's right leg or NULL.
 * POST: 1 only for a stage of 2 inputs and 1 output whose right leg is its bounce's right output.
 * Invariant: the bounce is the stage's own, so a caller's lane never has its buffer as a leg: a 1 is ports_right's.
 */
static inline int omx_clap_lane_keeps_left(const struct omx_clap_stage *s, const float *r)
{
    return r != NULL && r == s->h.out_r && s->h.n_in == 2u && s->h.n_out == 1u;
}

/**
 * RT: the dry the caller of a lane that keeps its left leg alone (omx_clap_lane_keeps_left) receives: the fold of the two
 * legs, (L+R)/2, written onto the left in place; nothing on any other lane. Called on every dry path of the two-leg
 * body once the plugin's input is in the bounce (omx_hosted_run_begin) or is not taken this block, so the plugin reads
 * L and R as they came while the ring is fed with, the fade reads, and a bypass delivers the fold.
 * PRE: `l` holds `n` samples, and `r` `n` when the lane keeps its left.
 * POST: `l` is the fold when the lane keeps its left, else untouched; `r` is never written.
 * Invariant: the fold reads both legs of a sample before writing it (omx_clap_dry_fold).
 */
static inline void omx_clap_lane_fold(const struct omx_clap_stage *s, float *l, const float *r, uint32_t n)
{
    const float *const ins[2] = { l, r };

    if (omx_clap_lane_keeps_left(s, r))
        omx_clap_dry_fold(ins, 2u, l, 0u, n);
}

/**
 * RT: the state transitions a block makes before it runs (ARMED to PROCESSING with start_processing, STOPPING to
 * STOPPED with stop_processing): the state the block runs in. The load and the cycle bracket's store before it are
 * sequentially consistent, as the control thread's store of the state and its load of `in_cycle` are
 * (omx_clap_host_take_role): of the two threads one always sees the other.
 * PRE: `s` has a plugin and the block is inside its cycle bracket (in_cycle is 1).
 * POST: never STOPPING: a stop asked for is answered by this block; ARMED only when the control thread armed it again since.
 */
static inline uint32_t omx_clap_take_state(struct omx_clap_stage *s)
{
    uint32_t st = atomic_load(&s->state);

    CLAP_HOST_PRE(s->plugin != NULL, "take state: a stage with a plugin");
    if (st == OMX_CLAP_ARMED && atomic_compare_exchange_strong(&s->state, &st, OMX_CLAP_PROCESSING))
    {
        // the first block after publish: the RT takes the audio role
        if (s->plugin->start_processing == NULL || OMX_ABI_BOOL(omx_abi_g(omx_clap_stage_guard(s), "start_processing", (const void *)s->plugin->start_processing, OMX_ABI_A(s->plugin), 0, 0, 0, 0, 0)))
        {
            st = OMX_CLAP_PROCESSING;
        }
        else
        {
            omx_hosted_count(&s->start_refused, 1);
            st = OMX_CLAP_STOPPED;
            atomic_store_explicit(&s->state, st, memory_order_release);
        }
    }
    if (st == OMX_CLAP_STOPPING && atomic_compare_exchange_strong(&s->state, &st, OMX_CLAP_STOPPED))
    {
        if (s->plugin->stop_processing && !omx_clap_stage_trapped(s))
            omx_abi_g(omx_clap_stage_guard(s), "stop_processing", (const void *)s->plugin->stop_processing, OMX_ABI_A(s->plugin), 0, 0, 0, 0, 0);
        st = OMX_CLAP_STOPPED;
    }
    CLAP_HOST_POST(st != OMX_CLAP_STOPPING, "take state: a stop asked for is answered");
    return st;
}

/**
 * RT: the two-leg body of one block, in place on the lane.
 * PRE: `s` has a plugin, `l` holds `n` samples and `r`, when not NULL, too; the block is inside its cycle bracket.
 * POST: 1 when the plugin wrote this block's auxiliary outputs usable, 0 when the caller silences them; the plugin's
 * transport is NULL again.
 */
static inline int omx_clap_run_locked_status(struct omx_clap_stage *s, float *l, float *r, uint32_t n, clap_event_transport_t *t,
                                             const struct omx_clap_transport *rec, clap_process_status *said)
{
    uint32_t want_wet;
    int usable;

    CLAP_HOST_PRE(l != NULL && n > 0u, "run: a lane");
    if (omx_clap_take_state(s) != OMX_CLAP_PROCESSING)
    {
        float *const lane[2] = { l, r };
        const float *const ins[2] = { l, r };

        // not processing: the lane carries dry (the fold on a lane that keeps its left leg), delayed while a bypass is
        // commanded, and a body that was wet fades out once
        omx_clap_lane_fold(s, l, r, n);
        omx_clap_bypass_held(s, ins, r ? 2u : 1u, lane, r ? 2u : 1u, n);
        if (atomic_load_explicit(&s->h.rendered_wet, memory_order_relaxed) && n <= s->h.max_block)
        {
            memcpy(s->h.in_l, l, n * sizeof(float));
            memcpy(s->h.in_r, r ? r : l, n * sizeof(float));
            omx_hosted_deliver(0, 1, l, r, s->h.in_l, s->h.in_r, s->h.out_l, s->h.n_out == 2 ? s->h.out_r : s->h.out_l, n);
        }
        atomic_store_explicit(&s->h.rendered_wet, 0, memory_order_release);
        return 0;
    }
    switch (omx_hosted_run_begin(&s->h, l, r, n, &want_wet))
    {
        case OMX_HOSTED_SKIP:
            return 0;
        case OMX_HOSTED_IDLE:
            s->need_reset = 1;  ///< a tail may be frozen: the control thread resets the plugin at re-engage, never this one
            omx_clap_lane_fold(s, l, r, n);     // the plugin reads nothing this block: the lane is the dry, folded where the caller keeps the left leg
            if (atomic_load_explicit(&s->h.bypass, memory_order_acquire) != 0u)
            {
                // the commanded bypass half of IDLE (the other is a sticky fault, left bit-identical): in place on the
                // lane, which already holds the dry block, so this is the one dry path that must read before it writes
                float *const outs[2] = { l, r };
                const float *const ins[2] = { l, r };

                omx_clap_bypass_dry(s, ins, r ? 2u : 1u, outs, r ? 2u : 1u, n);
            }
            else
            {
                const float *const ins[2] = { l, r };

                omx_clap_bypass_feed(s, ins, r ? 2u : 1u, r ? 2u : 1u, n);
            }
            return 0;
        case OMX_HOSTED_GO:
            break;
    }
    // the plugin's input is in the bounce now (omx_hosted_run_begin): a lane whose caller keeps the left leg alone takes
    // the dry it keeps there, the fold, which the ring is fed with below and the fade reads (omx_clap_lane_keeps_left)
    omx_clap_lane_fold(s, l, r, n);
    if (t && rec && rec->flags)
    {
        omx_clap_transport_fill(t, rec);
        s->proc.transport = t;
    }
    usable = omx_clap_aux_out_guard(s, omx_clap_run_plugin_status(s, n, said), n);
    s->proc.transport = NULL;
    {
        // the lane still holds the dry block, which the plugin never sees: the ring is fed from it, as the steady
        // bypass feeds it, and a block fading into or out of a commanded bypass has its dry delayed in place on the
        // lane, where the tail takes the dry it fades with (and the dry an unusable block leaves) from
        float *const lane[2] = { l, r };
        const float *const ins[2] = { l, r };

        omx_clap_bypass_side(s, ins, r ? 2u : 1u, lane, r ? 2u : 1u, n, atomic_load_explicit(&s->h.bypass, memory_order_acquire) != 0u);
    }
    omx_hosted_run_end_why(&s->h, usable, &s->process_errors, want_wet, l, r, n);
    CLAP_HOST_POST(s->proc.transport == NULL, "run: the next block's transport is its own");
    return usable == OMX_HOSTED_BLOCK_USABLE;
}

/** RT: omx_clap_run_locked_status, the plugin's process status not kept. */
static inline void omx_clap_run_locked(struct omx_clap_stage *s, float *l, float *r, uint32_t n,
                                       clap_event_transport_t *t, const struct omx_clap_transport *rec)
{
    if (!omx_clap_run_locked_status(s, l, r, n, t, rec, NULL))
        omx_clap_aux_out_silence(s, n);
}

/**
 * RT: the stage's body for one block, in place on the lane (`l`, and `r` or NULL for a mono lane), every guard as the
 * header comment lists them. A block longer than the bounce is passed through untouched and counted. The block marks
 * itself in_cycle, so the control thread taking the audio role waits for it, and ends its notes (omx_clap_notes_end).
 * omx_clap_run_transport is the same body handing a processing block the transport `rec` in `t` (NULL, or `rec` with no
 * flags: transport NULL); omx_clap_run hands none. `*said`, when `said` is not NULL, is the status the plugin's
 * process() returned this block, or -1 when it was not called (not processing, bypassed and idle, an oversize block).
 * PRE: the stage runs no other block (in_cycle is 0). POST: in_cycle is 0 again and no sysex is left for the next block.
 */
static inline void omx_clap_run_transport_status(struct omx_clap_stage *s, float *l, float *r, uint32_t n, clap_event_transport_t *t,
                                                 const struct omx_clap_transport *rec, clap_process_status *said)
{
    if (said)
        *said = -1;     // no process() was called
    if (s == NULL)
        return;
    if (s->plugin == NULL || l == NULL || n == 0)
    {
        s->n_notes = 0;     // no block follows these events: they must not reach the next one with their old frame times
        s->n_sysex = 0;
        return;
    }
    CLAP_HOST_PRE(!atomic_load(&s->in_cycle), "run: one block of a stage at a time");
    atomic_store(&s->in_cycle, 1);
    if (!omx_clap_run_locked_status(s, l, r, n, t, rec, said))
        omx_clap_aux_out_silence(s, n);
    omx_clap_notes_end(s);
    CLAP_HOST_POST(s->n_sysex == 0, "run: no sysex is left for the next block");
    atomic_store(&s->in_cycle, 0);
}

/** RT: omx_clap_run_transport_status, the plugin's process status not kept. */
static inline void omx_clap_run_transport(struct omx_clap_stage *s, float *l, float *r, uint32_t n,
                                          clap_event_transport_t *t, const struct omx_clap_transport *rec)
{
    omx_clap_run_transport_status(s, l, r, n, t, rec, NULL);
}

/** Run one block of `n` frames in place on `l` and `r`, with no transport. */
static inline void omx_clap_run(struct omx_clap_stage *s, float *l, float *r, uint32_t n)
{
    omx_clap_run_transport(s, l, r, n, NULL, NULL);
}

/**
 * RT, a cycle as a client with separate input and output buffers has it (JACK): the lane is the output pair, an
 * effect's input is copied onto it and an instrument's lane starts silent; one output leg of two inputs or more carries
 * their fold (omx_clap_dry_fold), so a bypassed plugin of 2 in and 1 out passes (L+R)/2 on it, and the plugin, which
 * reads a one-leg lane on every input it has, hears the fold (omx_clap_run_ports hands such a plugin both its inputs
 * instead, omx_clap_ports_right). `inputs` is not read when the stage has no audio input and may then be NULL.
 * omx_clap_run_io and omx_clap_host_run_io run the stage on the lane after it.
 * PRE: `outputs` holds the stage's output legs of `n` samples, `inputs` its input channels unless it has none.
 * POST: each output leg holds its dry: silence for a source, the fold on one leg of a wider input, else its input.
 * Invariant: no buffer is copied onto itself.
 */
static inline void omx_clap_io_lane(const struct omx_clap_stage *s, const float *const *inputs, float *const *outputs, uint32_t n)
{
    uint32_t c;

    CLAP_HOST_PRE(outputs != NULL && (s->h.n_in == 0u || inputs != NULL), "io lane: the buffers");
    if (s->h.n_out == 1u && s->h.n_in >= 2u)
    {
        omx_clap_dry_fold(inputs, s->h.n_in, outputs[0], 0u, n);
        return;
    }
    for (c = 0; c < s->h.n_out; c++)
    {
        if (s->h.n_in == 0)
        {
            memset(outputs[c], 0, n * sizeof(float));
        }
        else
        {
            const float *in = inputs[c < s->h.n_in ? c : s->h.n_in - 1];

            if (outputs[c] != in)
                memcpy(outputs[c], in, n * sizeof(float));
        }
    }
}

/** RT, a cycle as a client with separate input and output buffers has it (JACK): omx_clap_io_lane, then omx_clap_run on
 * the lane, with no transport. */
static inline void omx_clap_run_io(struct omx_clap_stage *s, const float *const *inputs, float *const *outputs, uint32_t n)
{
    omx_clap_io_lane(s, inputs, outputs, n);
    omx_clap_run(s, outputs[0], s->h.n_out == 2 ? outputs[1] : NULL, n);
}

/**
 * RT, a cycle with one buffer per main channel on the two-leg lane: the right leg of a stereo input to a mono output
 * (2 to 1), whose lane has one output buffer only. The bounce's right output, which a mono output never writes, carries
 * `ins[1]` for the block, so the plugin reads both inputs; its mono output is then delivered on both legs, of which the
 * caller keeps the left. NULL for any other pair, or a block longer than the bounce (which is passed through unrun).
 */
static inline float *omx_clap_ports_right(struct omx_clap_stage *s, const float *const *ins, uint32_t n)
{
    if (s->h.n_in != 2 || s->h.n_out != 1 || ins == NULL || n > s->h.max_block)
        return NULL;
    memcpy(s->h.out_r, ins[1], n * sizeof(float));
    return s->h.out_r;
}

/**
 * RT: the left leg of omx_clap_ports_right's lane: `ins[0]` onto `outs[0]`, the plugin's left input as it came, never
 * the fold omx_clap_io_lane makes of a mono output's one leg; the dry the caller keeps on it is folded in the body
 * (omx_clap_lane_keeps_left), once the plugin has its input.
 * PRE: `ins[0]` and `outs[0]` hold `n` samples.
 * POST: `outs[0]` equals `ins[0]`. Invariant: nothing is copied onto itself.
 */
static inline void omx_clap_ports_left(const float *const *ins, float *const *outs, uint32_t n)
{
    CLAP_HOST_PRE(ins != NULL && outs != NULL && ins[0] != NULL && outs[0] != NULL, "ports left: the buffers");
    if (outs[0] != ins[0])
        memcpy(outs[0], ins[0], n * sizeof(float));
}

/**
 * RT, the wide path's body for one block: `ins` one buffer per main input channel, `outs` one per main output channel.
 * Not processing, a block longer than the bounce (counted) or a commanded bypass or a fault carries dry, a commanded
 * bypass's delayed whether the stage is processing or not (omx_clap_bypass_held); otherwise the
 * input is copied into the wide bounce, the plugin runs, and each output channel is clamped (OMX_HOSTED_GUARD_CLAMP,
 * counted in clamped_samples) and scanned (OMX_HOSTED_GUARD_NONFINITE): an unusable block delivers dry and strikes as
 * omx_hosted_run_end_why does. Bypass switches the body hard, with no crossfade, on the block it is commanded. The
 * auxiliary outputs are guarded with the main ones (omx_clap_aux_out_guard). Returns 1 when the plugin wrote them
 * usable, 0 on every dry path, where the caller silences them (omx_clap_aux_out_silence).
 * PRE: `s` has a plugin, `ins` a buffer of `n` samples per main input channel (NULL allowed for a source), `outs` one per
 * main output channel; the block is inside its cycle bracket.
 * POST: every buffer of `outs` is written; the plugin's transport is NULL again.
 */
static inline int omx_clap_run_ports_locked(struct omx_clap_stage *s, const float *const *ins, float *const *outs, uint32_t n,
                                            clap_event_transport_t *t, const struct omx_clap_transport *rec)
{
    const uint32_t n_in = omx_clap_main_in_channels(s);
    const uint32_t n_out = s->aout[0].channel_count;
    uint32_t c, moved = 0;
    int usable, bypassed;

    CLAP_HOST_PRE(outs != NULL && (n_in == 0u || ins != NULL) && n > 0u, "run ports: the buffers");
    if (omx_clap_take_state(s) != OMX_CLAP_PROCESSING)
    {
        if (!omx_clap_bypass_held(s, ins, n_in, outs, n_out, n))
            omx_clap_ports_dry(ins, n_in, outs, n_out, n);
        atomic_store_explicit(&s->h.rendered_wet, 0, memory_order_release);
        return 0;
    }
    if (n > s->h.max_block)
    {
        omx_hosted_count(&s->h.oversize_blocks, 1);
        omx_clap_ports_dry(ins, n_in, outs, n_out, n);
        atomic_store_explicit(&s->h.rendered_wet, 0, memory_order_release);
        return 0;
    }
    bypassed = atomic_load_explicit(&s->h.bypass, memory_order_acquire) != 0u;
    if (bypassed || atomic_load_explicit(&s->h.fault, memory_order_relaxed) != OMX_HOSTED_FAULT_NONE)
    {
        if (bypassed)
            omx_clap_bypass_dry(s, ins, n_in, outs, n_out, n);
        else
        {
            omx_clap_bypass_feed(s, ins, n_in, n_out, n);
            omx_clap_ports_dry(ins, n_in, outs, n_out, n);
        }
        atomic_store_explicit(&s->h.rendered_wet, 0, memory_order_release);
        s->need_reset = 1;  ///< a tail may be frozen: the control thread resets the plugin at re-engage, never this one
        return 0;
    }
    for (c = 0; c < n_in; c++)
        memcpy(s->wide_in[c], ins[c], n * sizeof(float));
    omx_clap_bypass_feed(s, ins, n_in, n_out, n);   // the wide body switches hard: the ring only needs the input's history
    if (t && rec && rec->flags)
    {
        omx_clap_transport_fill(t, rec);
        s->proc.transport = t;
    }
    usable = omx_clap_run_plugin(s, n);
    s->proc.transport = NULL;
    if (usable == OMX_HOSTED_BLOCK_USABLE && (s->h.guards & OMX_HOSTED_GUARD_NONFINITE))
        for (c = 0; c < n_out; c++)
            if (!omx_block_finite(s->wide_out[c], n))
                usable = OMX_HOSTED_BLOCK_NONFINITE;
    usable = omx_clap_aux_out_guard(s, usable, n);
    if (usable != OMX_HOSTED_BLOCK_USABLE)
    {
        // the dry is the caller's input, which the plugin never sees: the wide input blocks it was handed it may have
        // written (in place, with no in_place_pair)
        omx_clap_ports_dry(ins, n_in, outs, n_out, n);
        omx_hosted_run_end_why(&s->h, usable, &s->process_errors, 0u, NULL, NULL, n);   // counts, strikes, marks the body dry
        return 0;
    }
    omx_hosted_count(&s->h.runs, 1);
    if (s->h.guards & OMX_HOSTED_GUARD_CLAMP)
    {
        for (c = 0; c < n_out; c++)
            moved += omx_hosted_clamp(s->wide_out[c], n);
        if (moved)
            omx_hosted_count(&s->h.clamped_samples, moved);
    }
    for (c = 0; c < n_out; c++)
        memcpy(outs[c], s->wide_out[c], n * sizeof(float));
    atomic_store_explicit(&s->h.rendered_wet, 1, memory_order_release);
    CLAP_HOST_POST(s->proc.transport == NULL, "run ports: the next block's transport is its own");
    return 1;
}

/** RT: omx_clap_run_ports_locked inside the cycle bracket, handing a processing block the transport `rec` in `t` (NULL,
 * or `rec` with no flags: transport NULL); the block ends its notes (omx_clap_notes_end).
 * PRE: the stage runs no other block (in_cycle is 0). POST: in_cycle is 0 again and no sysex is left for the next block. */
static inline void omx_clap_run_ports_transport(struct omx_clap_stage *s, const float *const *ins, float *const *outs, uint32_t n,
                                                clap_event_transport_t *t, const struct omx_clap_transport *rec)
{
    if (s == NULL)
        return;
    if (s->plugin == NULL || outs == NULL || (s->h.n_in && ins == NULL) || n == 0)
    {
        s->n_notes = 0;     // no block follows these events: they must not reach the next one with their old frame times
        s->n_sysex = 0;
        return;
    }
    CLAP_HOST_PRE(!atomic_load(&s->in_cycle), "run ports: one block of a stage at a time");
    atomic_store(&s->in_cycle, 1);
    if (!omx_clap_run_ports_locked(s, ins, outs, n, t, rec))
        omx_clap_aux_out_silence(s, n);
    omx_clap_notes_end(s);
    CLAP_HOST_POST(s->n_sysex == 0, "run ports: no sysex is left for the next block");
    atomic_store(&s->in_cycle, 0);
}

/**
 * RT, a cycle with one buffer per main channel (JACK): `ins` one per main input channel (not read for a source, and may
 * then be NULL), `outs` one per main output channel, the counts the stage was bound with. A stage without the wide
 * bounce runs the two-leg path, omx_clap_run_io, bit for bit, except a stereo input to a mono output, whose right leg
 * is omx_clap_ports_right and whose left omx_clap_ports_left, the dry the caller keeps on it the fold of both
 * (omx_clap_lane_keeps_left); a wide stage runs omx_clap_run_ports_transport with no transport.
 */
static inline void omx_clap_run_ports(struct omx_clap_stage *s, const float *const *ins, float *const *outs, uint32_t n)
{
    if (s && !s->wide)
    {
        float *r = s->plugin && outs && n ? omx_clap_ports_right(s, ins, n) : NULL;

        if (r)
        {
            omx_clap_ports_left(ins, outs, n);
            omx_clap_run(s, outs[0], r, n);
            return;
        }
        omx_clap_run_io(s, ins, outs, n);
        return;
    }
    omx_clap_run_ports_transport(s, ins, outs, n, NULL, NULL);
}

/** RT: the direct body's dry block: each of the stage's main channels from `ins` onto `outs`, which are distinct. */
static inline void omx_clap_direct_dry(const struct omx_clap_stage *s, const float *const *ins, float *const *outs, uint32_t n)
{
    for (uint32_t c = 0; c < s->h.n_out; c++)
        memcpy(outs[c], ins[c], n * sizeof(float));
}

/** Whether the direct body leaves the stage's clamp to its caller when asked to: only when it clamps and scans its
 * output for non-finite samples, so a block it delivers unclamped is finite. */
static inline int omx_clap_direct_defers(const struct omx_clap_stage *s)
{
    return (s->h.guards & (OMX_HOSTED_GUARD_CLAMP | OMX_HOSTED_GUARD_NONFINITE)) == (OMX_HOSTED_GUARD_CLAMP | OMX_HOSTED_GUARD_NONFINITE);
}

/** RT: are the `n_out` main channels at `outs` finite? 1 when the stage does not scan. */
static inline int omx_clap_outs_finite(const struct omx_clap_stage *s, float *const *outs, uint32_t n)
{
    if (!(s->h.guards & OMX_HOSTED_GUARD_NONFINITE))
        return 1;
    return omx_block_finite(outs[0], n) && omx_block_finite(s->h.n_out == 2 ? outs[1] : NULL, n);
}

/**
 * RT, the direct body of one block (a chain member's): the plugin reads `ins` and writes `outs` themselves, one buffer
 * per main channel, as many on each side (h.n_in == h.n_out, the two legs, no wide bounce), every `ins[c]` distinct
 * from every `outs[c]`. No copy is made into or out of the bounce on a steady block: the input is handed as the main
 * input and the output as the main output, for this block only, and put back after it. The guards are the two-leg
 * body's, value for value (omx_clap_run_locked_status over omx_clap_io_lane): a steady bypass, an oversize block and an
 * unusable block (a process error, non-finite output) leave the input on `outs`, the strike as there; a change of body
 * (the first block after publish, a recovery, a commanded bypass) has the plugin write the bounce's output legs and
 * crossfades between them and `ins` onto `outs`, so the fade reads the same samples it read there; a steady block copies
 * its output into the bounce, so a block the control thread holds or stops the stage for fades from it as there. The
 * plugin is never handed one buffer as both its input and its output, whatever its in_place_pair says: the input is
 * the dry the guards fall back on. On a change of body the plugin is handed a copy of `ins` in the bounce's input legs,
 * so the dry the fade reads, and the input an unusable block passes, are the input as it was before process() even
 * for a plugin that writes its input buffer; a steady block hands it `ins` itself, no copy made, and a plugin that
 * writes its input and then fails a steady block passes what it left there. `defer` nonzero leaves the clamp of the main output to the caller (the chain clamps
 * its output once, omx_clap_chain_process), save on a block the control thread holds or stops the stage for, whose fade
 * from the kept output is clamped here; the scan for non-finite output is never deferred, so no member after this one
 * is handed a NaN or an infinity of its. A stage whose guards scan nothing never defers its clamp: the clamp holds a NaN
 * at the ceiling and an infinity at either one, the only guard left between it and the next member's state
 * (omx_clap_direct_defers). Returns 1 when the plugin's output was delivered, 0 on every dry path, where
 * the caller silences the auxiliary outputs.
 * PRE: `s` has a plugin; `ins` and `outs` hold a buffer of `n` samples per main channel, as above; the block is inside its
 * cycle bracket.
 * POST: every buffer of `outs` is written; the plugin's main buffers are the bounce again and its transport is NULL.
 */
static inline int omx_clap_run_direct_locked(struct omx_clap_stage *s, const float *const *ins, float *const *outs, uint32_t n,
                                             clap_event_transport_t *t, const struct omx_clap_transport *rec,
                                             clap_process_status *said, uint32_t defer)
{
    clap_audio_buffer_t *const main_in = s->passthrough ? &s->ain : (clap_audio_buffer_t *)(uintptr_t)s->proc.audio_inputs;
    float **const bounce_in = main_in->data32, **const bounce_out = s->aout[0].data32;
    float *const *wet;
    const float *const *dry = ins;
    uint32_t want_wet, steady, c, moved = 0;
    int usable, bypassed;

    // the clamp is left to the chain only while this member scans its output: its own clamp is the one thing that makes a
    // NaN or an infinity finite before the member after it is handed the block when the scan is off
    CLAP_HOST_PRE(ins != NULL && outs != NULL && s->h.n_in == s->h.n_out && n > 0u, "run direct: the buffers");
    defer = defer && omx_clap_direct_defers(s);
    if (omx_clap_take_state(s) != OMX_CLAP_PROCESSING)
    {
        // held by the control thread or stopped: the dry, delayed while a bypass is commanded, and a body that was wet
        // fades out once, from the plugin's last output, which the bounce keeps, as the two-leg body does
        if (atomic_load_explicit(&s->h.rendered_wet, memory_order_relaxed) && n <= s->h.max_block)
        {
            if (omx_clap_bypass_held(s, ins, s->h.n_in, bounce_in, s->h.n_out, n))
                dry = (const float *const *)(uintptr_t)bounce_in;
            for (c = 0; c < s->h.n_out; c++)
            {
                omx_wetdry_xfade_block(outs[c], bounce_out[c], dry[c], n);
                // the kept output is unclamped when the chain clamps: the chain does not clamp a dry block, so this one
                // clamps its own fade
                if (defer && (s->h.guards & OMX_HOSTED_GUARD_CLAMP))
                    moved += omx_hosted_clamp(outs[c], n);
            }
            if (moved)
                omx_hosted_count(&s->h.clamped_samples, moved);
        }
        else if (!omx_clap_bypass_held(s, ins, s->h.n_in, outs, s->h.n_out, n))
            omx_clap_direct_dry(s, ins, outs, n);
        atomic_store_explicit(&s->h.rendered_wet, 0, memory_order_release);
        return 0;
    }
    if (n > s->h.max_block)
    {
        omx_hosted_count(&s->h.oversize_blocks, 1);
        omx_clap_direct_dry(s, ins, outs, n);
        atomic_store_explicit(&s->h.rendered_wet, 0, memory_order_release);
        return 0;
    }
    bypassed = atomic_load_explicit(&s->h.bypass, memory_order_acquire) != 0u;
    want_wet = !bypassed && atomic_load_explicit(&s->h.fault, memory_order_relaxed) == OMX_HOSTED_FAULT_NONE;
    steady = atomic_load_explicit(&s->h.rendered_wet, memory_order_relaxed);
    if (!want_wet && !steady)
    {
        if (bypassed)
            omx_clap_bypass_dry(s, ins, s->h.n_in, outs, s->h.n_out, n);
        else
        {
            omx_clap_bypass_feed(s, ins, s->h.n_in, s->h.n_out, n);
            omx_clap_direct_dry(s, ins, outs, n);
        }
        s->need_reset = 1;  ///< a tail may be frozen: the control thread resets the plugin at re-engage, never this one
        return 0;
    }
    steady = steady && want_wet;
    wet = steady ? outs : bounce_out;
    if (steady)
        main_in->data32 = (float **)(uintptr_t)ins;
    else
        // a change of body fades between the plugin's output and `ins`: the plugin is handed a copy of the input in the
        // bounce, so one that writes its input (in place, with no in_place_pair) leaves the dry this block fades from,
        // or falls back on, as it was, and never writes the caller's buffer on such a block
        for (c = 0; c < s->h.n_in; c++)
            memcpy(bounce_in[c], ins[c], n * sizeof(float));
    s->aout[0].data32 = (float **)(uintptr_t)wet;
    if (t && rec && rec->flags)
    {
        omx_clap_transport_fill(t, rec);
        s->proc.transport = t;
    }
    usable = omx_clap_process_block(s, n, said);
    s->proc.transport = NULL;
    main_in->data32 = bounce_in;
    s->aout[0].data32 = bounce_out;
    // the plugin has run: a block fading into or out of a commanded bypass takes its dry delayed, written over the
    // bounce's input legs, which on a change of body hold the copy the plugin read; any other block feeds the ring
    if (steady)
        omx_clap_bypass_feed(s, ins, s->h.n_in, s->h.n_out, n);
    else if (omx_clap_bypass_side(s, ins, s->h.n_in, bounce_in, s->h.n_out, n, bypassed))
        dry = (const float *const *)(uintptr_t)bounce_in;
    if (usable == OMX_HOSTED_BLOCK_USABLE && !omx_clap_outs_finite(s, wet, n))
        usable = OMX_HOSTED_BLOCK_NONFINITE;
    usable = omx_clap_aux_out_guard(s, usable, n);
    if (usable != OMX_HOSTED_BLOCK_USABLE)
    {
        // the dry the fade would have read: the delayed one on a block fading into or out of a commanded bypass, as
        // the two-leg body leaves it on its lane
        for (c = 0; c < s->h.n_out; c++)
            memcpy(outs[c], dry[c], n * sizeof(float));
        omx_hosted_run_end_why(&s->h, usable, &s->process_errors, 0u, NULL, NULL, n);  // counts, strikes, marks the body dry
        return 0;
    }
    omx_hosted_count(&s->h.runs, 1);
    if ((s->h.guards & OMX_HOSTED_GUARD_CLAMP) && !defer)
    {
        for (c = 0; c < s->h.n_out; c++)
            moved += omx_hosted_clamp(wet[c], n);
        if (moved)
            omx_hosted_count(&s->h.clamped_samples, moved);
    }
    if (!steady)
        for (c = 0; c < s->h.n_out; c++)
        {
            if (want_wet)
                omx_wetdry_xfade_block(outs[c], dry[c], wet[c], n);
            else
                omx_wetdry_xfade_block(outs[c], wet[c], dry[c], n);
        }
    else
        // the bounce keeps the plugin's last output, which the block after it fades from if the control thread holds
        // or stops the stage meanwhile (a parameter flush, a state load, a restart, an unpublish): one copy a block,
        // where the two-leg body makes three
        for (c = 0; c < s->h.n_out; c++)
            memcpy(bounce_out[c], outs[c], n * sizeof(float));
    atomic_store_explicit(&s->h.rendered_wet, want_wet, memory_order_release);
    CLAP_HOST_POST(s->proc.transport == NULL && main_in->data32 == bounce_in && s->aout[0].data32 == bounce_out, "run direct: the next block's buffers are the stage's own");
    return 1;
}

/**
 * RT: omx_clap_run_direct_locked inside the cycle bracket, handing a processing block the transport `rec` in `t` (NULL,
 * or `rec` with no flags: transport NULL), its clamp deferred as `defer` says; the block ends its notes
 * (omx_clap_notes_end).
 * With no plugin the input is passed. `*said`, when `said` is not NULL, is the status process() returned, or -1 when it
 * was not called. Returns 1 when the plugin's output was delivered.
 * PRE: the stage runs no other block (in_cycle is 0). POST: in_cycle is 0 again and no sysex is left for the next block.
 */
static inline int omx_clap_run_direct_status(struct omx_clap_stage *s, const float *const *ins, float *const *outs, uint32_t n,
                                             clap_event_transport_t *t, const struct omx_clap_transport *rec,
                                             clap_process_status *said, uint32_t defer)
{
    int wet;

    if (said)
        *said = -1;     // no process() was called
    if (s == NULL || ins == NULL || outs == NULL || n == 0)
        return 0;
    if (s->plugin == NULL)
    {
        omx_clap_direct_dry(s, ins, outs, n);
        s->n_notes = 0;     // no block follows these events: they must not reach the next one with their old frame times
        s->n_sysex = 0;
        return 0;
    }
    CLAP_HOST_PRE(!atomic_load(&s->in_cycle), "run direct: one block of a stage at a time");
    atomic_store(&s->in_cycle, 1);
    wet = omx_clap_run_direct_locked(s, ins, outs, n, t, rec, said, defer);
    if (!wet)
        omx_clap_aux_out_silence(s, n);
    omx_clap_notes_end(s);
    CLAP_HOST_POST(s->n_sysex == 0, "run direct: no sysex is left for the next block");
    atomic_store(&s->in_cycle, 0);
    return wet;
}

/** Whether the direct body can run `s` from `ins` to `outs`: the two legs (no wide bounce), as many channels in as out,
 * and no input channel's buffer an output channel's. */
static inline int omx_clap_direct_fits(const struct omx_clap_stage *s, const float *const *ins, float *const *outs)
{
    if (s->wide || s->h.n_in != s->h.n_out)
        return 0;
    for (uint32_t c = 0; c < s->h.n_out; c++)
        for (uint32_t k = 0; k < s->h.n_in; k++)
            if ((const float *)outs[c] == ins[k])
                return 0;
    return 1;
}

/**
 * Control thread, after activate and before publish, holding the audio role: start_processing, the warm-up blocks of `n`
 * frames through the same drain, process, flush-to-zero and expand path the RT takes, then reset() and stop_processing.
 * Returns the number of blocks whose output was unusable: anything but 0 means do not publish. The lane and the live
 * counters are untouched; the stage must not be published (state IDLE) while this runs.
 */
static inline int omx_clap_prime_block(void *ctx, uint32_t n)
{
    struct omx_clap_stage *s = (struct omx_clap_stage *)ctx;
    const uint32_t n_in = omx_clap_main_in_channels(s);     // a pass-through stage hands the plugin no buffer: not read through proc

    // the warm-up signal the legs carry, on every channel of a wide main input (a leg that is the bounce has it already)
    for (uint32_t c = 0; s->wide && c < n_in; c++)
        if (s->wide_in[c] != s->h.in_l)
            memcpy(s->wide_in[c], s->h.in_l, n * sizeof(float));
    return omx_clap_run_plugin(s, n);
}

/**
 * Control thread, from omx_clap_prime: every block the plugin reads or writes, a full max_block of it, made resident,
 * so no page of a channel past the legs faults in on the first live block. The stage's own blocks (a wide main input,
 * every output) are zeroed; a block that may be the caller's input (an auxiliary input, the silence, a leg) is read
 * and written back as it is.
 */
static inline void omx_clap_prime_touch(struct omx_clap_stage *s)
{
    const uint32_t frames = s->h.max_block;

    for (uint32_t i = 0; i < s->proc.audio_inputs_count; i++)
    {
        const clap_audio_buffer_t *b = &s->proc.audio_inputs[i];
        const int own = s->wide && i == 0 && s->h.n_in;

        for (uint32_t c = 0; c < b->channel_count; c++)
        {
            volatile float *v = b->data32[c];

            if (own)
                memset(b->data32[c], 0, frames * sizeof(float));
            else
                for (uint32_t k = 0; k < frames; k++)
                    v[k] = v[k];
        }
    }
    for (uint32_t i = 0; i < s->proc.audio_outputs_count; i++)
        for (uint32_t c = 0; c < s->proc.audio_outputs[i].channel_count; c++)
            memset(s->proc.audio_outputs[i].data32[c], 0, frames * sizeof(float));
}

/** Prime an idle plugin with `n` frames of the warm-up signal on every main input channel, every block it reads or writes
 * first made resident for max_block frames, then reset and stop it: the number of bad blocks, UINT32_MAX when it cannot run. */
static inline uint32_t omx_clap_prime(struct omx_clap_stage *s, uint32_t n)
{
    uint32_t bad;

    if (s == NULL || s->plugin == NULL || n == 0 || n > s->h.max_block)
        return UINT32_MAX;
    if (atomic_load_explicit(&s->state, memory_order_acquire) != OMX_CLAP_IDLE)
        return UINT32_MAX;
    if (s->plugin->start_processing && !OMX_ABI_BOOL(omx_abi_g(omx_clap_stage_guard(s), "start_processing", (const void *)s->plugin->start_processing, OMX_ABI_A(s->plugin), 0, 0, 0, 0, 0)))
        return UINT32_MAX;
    omx_clap_prime_touch(s);
    bad = omx_hosted_prime(&s->h, n, omx_clap_prime_block, s);
    if (omx_clap_stage_trapped(s))
        return UINT32_MAX;      // it faulted in the warm-up and the trap contained it: nothing of it is called again
    if (s->plugin->reset)
        omx_abi_g(omx_clap_stage_guard(s), "reset", (const void *)s->plugin->reset, OMX_ABI_A(s->plugin), 0, 0, 0, 0, 0);
    if (s->plugin->stop_processing)
        omx_abi_g(omx_clap_stage_guard(s), "stop_processing", (const void *)s->plugin->stop_processing, OMX_ABI_A(s->plugin), 0, 0, 0, 0, 0);
    return bad;
}


/*
************************************************************************************************************************
*           END HEADER
************************************************************************************************************************
*/

#endif
