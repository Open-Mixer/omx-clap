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
* One instance of an LV2 plugin (see lv2_core.h): instantiate, the ports connected once to the instance's own memory,
* the default state, activate, the worker thread and its two rings, and the LV2 half of a block.
*
* Every port is connected to memory the instance owns, on the main thread, before activate: an LV2 plugin may dereference
* any port it declares. A plugin stating lv2:hardRTCapable promises connect_port is safe on the audio thread, and its
* audio ports may then move onto the host's buffers for a block (lv2_instance_port_bind, docs/fast-path.md); what keeps a
* plugin flagged lv2:inPlaceBroken apart from its own inputs is the caller's check. Every other port, and every port of
* any other plugin, stays where it was connected.
*
* state:makePath. An instance of a host configured with a state root has a directory of its own under it,
* <root>/lv2-<pid>-<n>, named at creation (an n no directory of the root holds) and made on the plugin's first request; a path is made only inside it, never
* on the audio role. A state save copies the files of it the state names to <root>/lv2-<pid>-<n>.saved (lilv's scratch
* and copy directories), and the instance's directory is removed when the instance is freed: the copies stay.
*
* The worker. One non-RT thread per instance whose plugin has a worker interface, started at the end of activate and
* joined at deactivate, before LV2 deactivate. Two rings (omx-clap/msgring.h), requests and responses. schedule_work never waits:
* a full request ring answers LV2_WORKER_ERR_NO_SPACE and is counted. respond is legal only inside work(), which a
* thread-local marker says; a stray one is refused and struck. schedule_work wakes the worker with a semaphore post, which
* neither allocates nor waits, so a request is worked at once and its response lands on the next block. The worker sleeps
* on that semaphore until a post; worker_poll_us is the longest it sleeps unwoken only when the semaphore could not be made.
*
* The inputs a request may point into. A request's bytes are copied into the ring, but a plugin may put a POINTER in
* them, into the input its run() read: drumkv1 and samplv1 send their worker the address of the path inside the
* patch:Set they were handed, and read it only when work() runs (omx-clap#351). So the input buffers a run
* scheduled work from (the MIDI input, which carries a shared port's patch messages, and the patch input) are kept as
* they are until the worker has serviced every request that run pushed: the next block is written into one of
* INPUT_SPARES spare sets, its ports connected there (connect_port is an audio-class call, as run() is). A spare is free
* again once the worker's tail passed the head its run left. With every spare still held the block writes over the
* oldest-pinned set and counts it (inputs_overwritten): never a wait on the audio thread.
*
************************************************************************************************************************
*/


/*
************************************************************************************************************************
*           INCLUDE FILES
************************************************************************************************************************
*/

#include <assert.h>
#include <errno.h>
#include <fcntl.h>
#include <ftw.h>
#include <limits.h>
#include <math.h>
#include <stdarg.h>
#include <stdio.h>
#include <pthread.h>
#include <semaphore.h>
#include <stdlib.h>
#include <string.h>
#include <sys/stat.h>
#include <sched.h>
#include <time.h>
#include <unistd.h>

#include <lv2/atom/atom.h>
#include <lv2/atom/util.h>
#include <lv2/atom/forge.h>
#include <lv2/buf-size/buf-size.h>
#include <lv2/event/event-helpers.h>
#include <lv2/midi/midi.h>
#include <lv2/options/options.h>
#include <lv2/parameters/parameters.h>
#include <lv2/patch/patch.h>
#include <lv2/state/state.h>
#include <lv2/time/time.h>
#include <lv2/worker/worker.h>

#include <omx-contract/check.h>

#include <omx-clap/hosted_stage.h>
#include <omx-clap/msgring.h>
#include "lv2_core_internal.h"
#include "lv2_ll_midi.h"
#include <omx-clap/abi_guard.h>

// the audio path's checks (OMXC_RT_PRE, OMXC_RT_POST) belong to the debug builds (make DEBUG=1, the sanitizer tests): the
// header drops them under NDEBUG, which no build of this tree defines, and only the header sees it here
#if defined(DEBUG) || defined(NDEBUG)
#include <omx-contract/check.h>
#else
#define NDEBUG
#include <omx-contract/check.h>
#undef NDEBUG
#endif

// the event and uri-map extensions are deprecated upstream, and the plugins written to them (ll-plugins) are hosted as
// they are: their types are used here without the deprecation warning
LV2_DISABLE_DEPRECATION_WARNINGS

/*
************************************************************************************************************************
*           LOCAL DEFINES
************************************************************************************************************************
*/

// the longest event an event buffer carries: its header and padding still count in 16 bits (lv2_event_pad_size)
#define EVENT_SIZE_MAX                  (UINT16_MAX - (uint32_t)sizeof(LV2_Event) - 7u)

// an event buffer's header rounded up to 8 bytes, its data after it: each buffer of a run of them, and its data, start
// 8-aligned on every ABI (the header is 24 bytes on LP64, 20 on ILP32)
#define EVENT_HEADER_BYTES              ((((uint32_t)sizeof(LV2_Event_Buffer)) + 7u) & ~7u)
// an llext:MidiPort's buffer: the LV2_MIDI header, padded to 8, its data after it; an event is a double timestamp, a
// size_t size and the bytes, no padding (lv2_ll_midi.h)
#define LL_HEADER_BYTES                 ((((uint32_t)sizeof(LV2_MIDI)) + 7u) & ~7u)
#define LL_EVENT_HEAD                   ((uint32_t)(sizeof(double) + sizeof(size_t)))
#define LL_DATA(buf)                    ((uint8_t *)(buf) + LL_HEADER_BYTES)
#define LL_SLACK                        ((uint32_t)sizeof(double))   // past the capacity: the stamp zynadd reads after the last event
_Static_assert(EVENT_HEADER_BYTES % 8u == 0 && EVENT_HEADER_BYTES >= sizeof(LV2_Event_Buffer),
               "an event buffer's data starts 8-aligned after its header");

/* the data of an event buffer of this host's: right after its rounded header */
#define EVENT_DATA(buf)                 ((uint8_t *)(buf) + EVENT_HEADER_BYTES)

// how often a quiesce looks at the request ring
#define QUIESCE_POLL_US                 50u
// a settle: how often it looks, how long it waits for a block beyond SETTLE_BLOCKS of the longest (none comes to a plugin
// that is bypassed or stopped), and how many times the worker is asked and answers (Sfizz: once a file) before a plugin that
// hands it something in every block is taken as settled
#define SETTLE_POLL_US                  200u
#define SETTLE_BLOCKS                   4u
#define SETTLE_BLOCK_US                 50000u
#define SETTLE_ROUNDS                   4u
#define WORKER_DRAIN_ROUNDS            1024u
#define INPUT_SPARES                    3u      // the input sets a run that scheduled work hands the next block to

// the atom sequence header: the atom's own 8 bytes, and the sequence body's unit and pad
#define SEQ_HEADER_BYTES                16u

// one patch:Set or patch:Put on the wire: the event's frame and atom header (16), the object's id and type (8), and its
// two properties, patch:property (an atom:URID) and patch:value (up to 8 bytes), 24 bytes each
#define PATCH_PROP_BYTES                24u
#define PATCH_EVENT_BYTES               (16u + 8u + 2u * PATCH_PROP_BYTES)

// what one patch:Put of all a plugin's values takes beside PATCH_PROP_BYTES a value, as eg-params answers a patch:Get: the
// event's frame and atom header (16), the object's id and type (8), patch:subject and patch:sequenceNumber, and patch:body's
// key, context and atom header (16) with its object's id and type (8)
#define PATCH_PUT_BYTES                 (16u + 8u + 2u * PATCH_PROP_BYTES + 16u + 8u)

// the smallest time:Position buffer: an object with every field is about 300 bytes, so one always fits
#define TIME_MIN_BYTES                  512u

// one text patch:Set on the wire, beside its value: the event's frame and atom header (16), the object's id and type (8),
// patch:property (24) and patch:value's key, context and atom header (16); the value follows, padded to 8
#define TEXT_EVENT_BYTES                (16u + 8u + PATCH_PROP_BYTES + 16u)


/*
************************************************************************************************************************
*           LOCAL DATA TYPES
************************************************************************************************************************
*/

/* the URIDs the patch ports are written and read with, mapped once at creation */
struct patch_urids
{
    LV2_URID set, put, get, property, value, object, sequence, urid, time_frame;
    LV2_URID blank, body, string, path;
    LV2_URID types[5];              // by enum lv2_patch_type
};

/* One text property's three values, LV2_CORE_TEXT_MAX bytes each: the write the next block carries (the main thread
 * fills it while pending_full is 0, the audio thread forges it and clears the flag, a load drops it), the host's last
 * write since the last load (main thread
 * only), and the value the plugin last reported (the audio thread writes it under out_seq, odd while it writes). */
struct text_slot
{
    char *pending, *host, *out;
    uint32_t pending_len, host_len, out_len;
    int host_have;
    _Atomic int pending_full;       // 0: empty, 1: a write waits, 2: the block that runs is reading it
    _Atomic int ask;                // 1: the next block asks the plugin for this property (a patch:Get naming it)
    _Atomic uint32_t out_seq;       // 0: the plugin never reported a value
};

// the URIDs a time:Position object is forged with, mapped at instantiate
struct lv2_time_urids
{
    LV2_URID frame_time, position, frame, speed, bar, bar_beat, beat_unit, beats_per_bar, bpm;
};

/** One plugin of the host, from lv2_instance_new to lv2_instance_free.
 * @invariant `waiting-load-has-its-state`: plugin is set, and a load that waits (state_dirty) holds its state (state_text). */
struct lv2_instance
{
    struct omx_abi_guard abi;           // every call into the plugin goes through it (abi_guard.h); abi.block counts runs
    const struct lv2_plugin *plugin;
    LV2_Handle handle;
    const LV2_Worker_Interface *worker;     // NULL: the plugin has no worker, or the list provides none
    int lv2_active;
    double rate;
    double scale_rate;                      // the rate the lv2:sampleRate controls are scaled at (lv2_instance_scale_rate)
    uint32_t min_frames, told_max_frames;   // the block lengths of the last activate that succeeded: the plugin was told
                                            // these, max_frames being the buffers', which a shorter block leaves as they are
    uint32_t max_frames;

    // the instance's own memory every port is connected to
    float *audio;                           // one block per channel: the main input's, the main output's, each
                                            // auxiliary input's, each auxiliary output's, one per CV input, then one per
                                            // CV output; max_frames each
    uint32_t blocks;                        // the blocks of audio
    uint32_t at_out, at_cv_in, at_cv_out;   // the first block of the main output, the CV inputs, the CV outputs
    uint32_t at_aux_in[LV2_CORE_AUX_PORTS], at_aux_out[LV2_CORE_AUX_PORTS];    // the first block of each auxiliary port
    float *controls;                        // one per plugin->controls
    float host_bypass;                      // the plugin's own bypass port as a preset states it, NAN for none
    _Atomic uint32_t *shown;                // the same as bits, for a reader on another thread
    // a value stated after a restore that equals what its port already holds (restate_set): one of each per control
    float *ran;                             // the port as the handle's last run of a frame or more read it
    uint8_t *stated;                        // 1: the next run is the one that takes the value, `want` on the port after it
    float *want;
    atomic_uchar *restate;                  // 1 from a restore until the first value stated after it
    atomic_uchar *late;                     // 1: stated since the load no activate has applied, `want` applied after it
    // [audio] the controls a held-out block brought (lv2_instance_control_hold), for the next block that is let in. The
    // mark alone is shared: a load clears it. kept_any spares a block the walk
    atomic_uchar *kept;
    float *kept_value;
    int kept_any;
    int ran_known;                          // `ran` holds: 0 until the handle has run
    float latency_port;
    _Atomic uint32_t latency_frames;        // the latency port's last valid reading

    // the MIDI ports' buffers, each midi_bytes long: [0] the input the host writes between runs, [1] the output the
    // plugin writes; NULL where the plugin has no such port. An atom sequence, or for an ev:EventPort an LV2_Event_Buffer
    // whose data, midi_bytes long, follows its header, or for an llext:MidiPort an LV2_MIDI, the same way
    uint8_t *midi[2];
    uint32_t midi_bytes;
    LV2_URID urid_sequence, urid_midi;
    _Atomic uint32_t midi_in_dropped;
    // the ev:EventPort MIDI ports after the first: one LV2_Event_Buffer each, of event_stride bytes, the inputs then the
    // outputs, reset at every block
    uint8_t *event_bufs;
    uint32_t event_stride;

    // the features `instantiate` got, each the instance's own over the process's table, so a call names its instance
    LV2_URID_Map map;
    LV2_URID_Unmap unmap;
    LV2_Log_Log log;
    LV2_URI_Map_Feature uri_map;            // uri-map: urid:map's ids, the map argument ignored
    LV2_Event_Feature event;                // event: no event of this host's is reference-counted
    _Atomic(lv2_audio_role_fn) is_audio;
    _Atomic(void *) role_ctx;
    _Atomic uint32_t map_on_audio;
    _Atomic uint32_t schedule_off_audio;
    _Atomic uint32_t log_on_audio;
    struct
    {
        float rate;
        int32_t min_block, max_block, nominal_block;
        LV2_Options_Option opts[5];
    } options;
    LV2_Worker_Schedule schedule;
    // the feature options the instance was made under (lv2_core_feature_options), within the configured list
    struct omx_lv2_feature_options fopts;
    // the buf-size declarations its handle was instantiated with (lv2_block_declares_at its length): a new length whose
    // declarations differ instantiates it again, never tells it
    uint32_t block_declares;
    LV2_Feature features[LV2_FEATURE_SLOTS];
    const LV2_Feature *feature_ptrs[LV2_FEATURE_SLOTS + 1];
    // the same less state:mapPath and state:freePath, for the state calls: lilv hands save and restore its own, which
    // copy a saved file and name it by the copy, and a plugin takes the first it finds
    const LV2_Feature *state_ptrs[LV2_FEATURE_SLOTS + 1];

    // the worker
    uint8_t *ring_mem;                      // 2 x worker_ring_bytes; NULL: the list provides no worker
    sem_t wake;                             // posted by schedule_work and at stop; made with the rings
    int wake_made;
    struct omx_msgring requests, responses;
    pthread_t thread;
    int worker_running;
    _Atomic int worker_quit;
    _Atomic uint32_t schedule_refused;
    _Atomic uint32_t responses_refused;
    _Atomic uint32_t respond_strikes;
    // the input sets a request may still point into (the note at the top): the MIDI input's and the patch input's
    // buffers each, swapped with midi[0] and atom_in; `mark` the request ring's head the run that last read it left,
    // `held` 1 until the worker's tail passed it. Made after instantiate for a plugin with a worker, NULL otherwise
    struct
    {
        uint8_t *midi, *atom;
        uint32_t mark;
        int held;
    } spare[INPUT_SPARES];
    uint32_t midi_in_alloc;                 // the bytes midi[0] was allocated with, and each spare's MIDI buffer
    _Atomic uint32_t inputs_overwritten;

    // the state held for the next activate: LV2 Turtle, NULL for none; dirty until an activate has applied a load
    char *state_text;
    char *preset_ready;                     // the preset made last ahead of its load; NULL: none yet, or all are
    _Atomic int state_dirty;
    // the folder the held state was loaded from (lv2_core_state_folder_set at the load), NULL for none: its relative
    // paths are resolved against it at every restore (state_features)
    char *state_folder;
    // the folder the map below abstracts against while a state call runs (state_features): its handle is the instance
    const char *map_folder;
    int map_lost;               // a preset save could not copy a file of the instance into the bundle (main thread only)
    LV2_State_Map_Path folder_map;
    const LV2_Feature *folder_ptrs[LV2_FEATURE_SLOTS + 2];
    LV2_Feature folder_feature;
    // the patch ports: one atom buffer each of atom_cap bytes, connected at instantiate and written at every block
    uint8_t *atom_in, *atom_out;
    uint32_t atom_cap;
    struct patch_urids urids;
    LV2_URID *patch_key;            // per patch parameter: the URID of its property
    float *patch_pending;           // the value a host write carries into the next block
    atomic_uchar *patch_dirty;      // 1 when the next block carries patch_pending; a load clears it
    atomic_uchar *patch_known;      // 1 once the host wrote the value or the plugin reported it: only such a value goes
                                    // to a new handle. lv2:default says nothing of a new handle's state, the plugin's own.
    _Atomic uint32_t *patch_shown;  // per patch parameter, as bits: the host's value, or the last output's
    uint8_t *patch_out_flag;        // the last run's output set the parameter
    float *patch_out_value;
    _Atomic uint32_t patch_dropped;
    // the time:Position input: a sequence buffer of its own, the forge over it, and the transport last forged, so an
    // unchanged transport forges nothing. The forge maps through lv2_urid_lookup, which every URID it names was mapped by
    // at instantiate, so the audio role never maps one
    LV2_Atom_Sequence *time_buf;            // NULL: the plugin has no time port
    void **bound;                           // n_ports, by port index: the memory each is connected to now
    uint32_t time_bytes;
    LV2_URID_Map time_map;
    LV2_Atom_Forge time_forge;
    struct lv2_time_urids time_urid;
    struct lv2_time time_last;
    int time_have;
    // state:makePath: the instance's directory and where a save copies its files, NULL without a state root; the
    // directory is made on the first request, under the lock, from whichever non-RT thread the plugin calls on
    char *dir, *saved_dir;
    int dir_made;
    pthread_mutex_t dir_lock;
    // held across lv2_instance_activate, lv2_instance_reset and a state's settling: they take turns. A host whose first
    // process() races its activate() (the restart path's own thread, or a non-conformant caller) is kept off
    // in->handle, in->audio and the rings by run_ready and in_run below, never by a lock on the audio thread (#63)
    pthread_mutex_t activate_lock;
    // the run path's half of that serialisation, a Dekker handshake on sequentially consistent atomics: the control
    // thread clears run_ready, waits until in_run is 0, does its work and publishes run_ready; a block sets in_run, and
    // is held out when run_ready is clear. Each side stores before it loads the other's word, so neither ever runs
    // beside the other. The block's side is lv2_instance_block_enter, around everything the block does with the plugin,
    // or lv2_instance_run_begin on its own (run_skipped then)
    _Atomic int run_ready, in_run;
    int run_skipped;
    int in_block;                   // [audio] between lv2_instance_block_enter and lv2_instance_block_leave
    LV2_State_Make_Path make_path;
    // state:mapPath and state:freePath: a path under the state root is abstracted relative to it, any other kept whole
    LV2_State_Map_Path map_path;
    LV2_State_Free_Path free_path;
    // options:interface: the plugin's own, through which a block length that shrinks is told rather than re-instantiated
    const LV2_Options_Interface *options_iface;
    _Atomic uint32_t options_told;          // block lengths told through it
    _Atomic uint32_t make_path_refused;
    _Atomic int make_path_why;              // enum make_path_why of the last refusal
    // the notify outputs: one buffer each of notify_bytes, offered at every block and never read
    uint8_t *notify;
    uint32_t notify_bytes;
    // the atom inputs fed empty: one sequence buffer each of atom_in_bytes, emptied before every block
    uint8_t *atom_in_seq;
    uint32_t atom_in_bytes;
    // the text properties, one slot each, their URIDs mapped at creation
    struct text_slot *texts;
    _Atomic int text_get_pending;   // 1: the next block asks the plugin for its readable text properties (one patch:Get)
    int restored_unread;            // main thread: a load moved the properties, and no reader has waited for the answer
    char *text_mem;
    LV2_URID *text_key;
};


/*
************************************************************************************************************************
*           LOCAL GLOBAL VARIABLES
************************************************************************************************************************
*/

/* the instance whose work() runs on THIS thread: the only context in which respond is legal */
static _Thread_local const struct lv2_instance *g_in_work;

/* the instance whose restore() runs on THIS thread beside run() (state:threadSafeRestore): its schedule_work is the
 * restore's, not a stray call off the audio role */
static _Thread_local const struct lv2_instance *g_in_restore;

/* the instances' directories made in this process so far: the n of lv2-<pid>-<n> */
static _Atomic uint32_t g_dir_serial;

/* the rate the host said it runs at (lv2_core_rate_set), the scale rate of every instance made from then on */
static double g_host_rate = LV2_CORE_STATED_RATE;


/*
************************************************************************************************************************
*           LOCAL FUNCTIONS: THE WORKER
************************************************************************************************************************
*/

static uint32_t float_bits(float v)
{
    uint32_t u;

    memcpy(&u, &v, sizeof(u));
    return u;
}

static float bits_float(uint32_t u)
{
    float v;

    memcpy(&v, &u, sizeof(v));
    return v;
}

/* the size of each MIDI atom buffer: the configuration's, at least LV2_CORE_ATOM_BYTES_MIN, rounded up to 8 */
static uint32_t atom_bytes(void)
{
    const uint32_t b = lv2_core_config()->atom_buffer_bytes;
    const uint32_t n = b > LV2_CORE_ATOM_BYTES_MIN ? b : LV2_CORE_ATOM_BYTES_MIN;

    return (n + 7u) & ~7u;
}

/* an empty sequence in `seq`: its size is its body alone, the events are appended after it */
static void sequence_clear(LV2_Atom_Sequence *seq, LV2_URID type)
{
    seq->atom.size = sizeof(LV2_Atom_Sequence_Body);
    seq->atom.type = type;
    seq->body.unit = 0;             // time in frames
    seq->body.pad = 0;
}

/* an output sequence offered to a plugin: its size is the capacity it may fill, which the plugin reads before it clears */
static void sequence_offer(LV2_Atom_Sequence *seq, LV2_URID type, uint32_t capacity)
{
    seq->atom.size = capacity;
    seq->atom.type = type;
    seq->body.unit = 0;
    seq->body.pad = 0;
}

/* [audio] one event at the end of `seq`, whose body is `capacity` bytes at most: 0, or -1 with no room left */
static int sequence_append(LV2_Atom_Sequence *seq, uint32_t capacity, int64_t frame, LV2_URID type, const uint8_t *data, uint32_t size)
{
    LV2_Atom_Event e;
    uint8_t *at;
    uint32_t total;

    // a message bigger than the buffer is refused before its padding is computed: the padding of a size near 2^32 wraps
    if (size > capacity)
        return -1;
    total = (uint32_t)sizeof(LV2_Atom_Event) + lv2_atom_pad_size(size);
    if (capacity - seq->atom.size < total)
        return -1;
    // written through the buffer's bytes, not through seq->body: the event lies past that member, and a compiler that
    // follows the member (GCC's LTO with _FORTIFY_SOURCE) reads the copy as overflowing it
    at = (uint8_t *)seq + sizeof(LV2_Atom) + seq->atom.size;
    e.time.frames = frame;
    e.body.size = size;
    e.body.type = type;
    memcpy(at, &e, sizeof(e));
    memcpy(at + sizeof(e), data, size);
    memset(at + sizeof(e) + size, 0, lv2_atom_pad_size(size) - size);
    seq->atom.size += total;
    return 0;
}

/* an empty event buffer of `capacity` data bytes, its data after its rounded header, frames its stamps: what an input
 * holds at every block and an output is offered */
static void event_reset(LV2_Event_Buffer *buf, uint32_t capacity)
{
    buf->capacity = capacity;
    lv2_event_buffer_reset(buf, LV2_EVENT_AUDIO_STAMP, EVENT_DATA(buf));
}

/* [audio] an llext:MidiPort's buffer emptied, its capacity in its header, its data pointer the host's; the slack past
 * the capacity holds +inf: zynadd's reader (lv2-midifunctions.h's lv2midi_step) reads the stamp after the last event
 * before it checks the size, so on a block filled to the capacity it reads the slack, and +inf is a stamp no block
 * reaches: no further event */
static void ll_reset(LV2_MIDI *buf, uint32_t capacity)
{
    const double past = HUGE_VAL;

    buf->event_count = 0;
    buf->capacity = capacity;
    buf->size = 0;
    buf->data = LL_DATA(buf);
    memcpy(LL_DATA(buf) + capacity, &past, sizeof(past));
}

/* [audio] one MIDI message appended to an llext:MidiPort's buffer: -1 when it does not fit */
static int ll_append(LV2_MIDI *buf, uint32_t capacity, uint32_t frame, const uint8_t *data, uint32_t size)
{
    const double stamp = frame;
    const size_t bytes = size;
    uint8_t *at = LL_DATA(buf) + buf->size;

    if (size > capacity || LL_EVENT_HEAD + size > capacity - buf->size)
        return -1;
    memcpy(at, &stamp, sizeof(stamp));
    memcpy(at + sizeof(stamp), &bytes, sizeof(bytes));
    memcpy(at + LL_EVENT_HEAD, data, size);
    buf->size += LL_EVENT_HEAD + size;
    buf->event_count++;
    return 0;
}

/* [audio] one event at the end of `buf`, of `capacity` data bytes: 0, or -1 with no room left */
static int event_append(LV2_Event_Buffer *buf, uint32_t capacity, uint32_t frame, uint16_t type, const uint8_t *data,
                        uint32_t size)
{
    LV2_Event_Iterator it;

    // an event's size is 16 bits, and its padded length too: a longer message is never written
    if (size > EVENT_SIZE_MAX || buf->size > capacity)
        return -1;
    it.buf = buf;
    it.offset = buf->size;
    return lv2_event_write(&it, frame, 0, type, (uint16_t)size, data) ? 0 : -1;
}

/* the host's audio-role predicate and its context: called through its field, which omx-dsp-rt-gate's omx-clap-core.abi
   declares audio (ruled 2026-11-15) */
struct lv2_audio_role
{
    lv2_audio_role_fn is_audio;
    void *ctx;
};

/* whether the calling thread holds the instance's audio role, by the host's predicate; -1 without one */
static int on_audio(const struct lv2_instance *in)
{
    struct lv2_audio_role role;

    role.is_audio = atomic_load_explicit(&in->is_audio, memory_order_acquire);
    role.ctx = atomic_load_explicit(&in->role_ctx, memory_order_relaxed);
    return role.is_audio ? role.is_audio(role.ctx) != 0 : -1;
}

/* urid:map and urid:unmap over the process's table; a map on the audio role is counted */
static LV2_URID inst_map(LV2_URID_Map_Handle h, const char *uri)
{
    struct lv2_instance *in = h;

    if (on_audio(in) == 1)
        omx_hosted_count(&in->map_on_audio, 1);
    return lv2_urid_lookup(uri);
}

static const char *inst_unmap(LV2_URID_Unmap_Handle h, LV2_URID id)
{
    (void)h;
    return lv2_urid_unlookup(id);
}

/* uri-map: the id urid:map answers, counted the same on the audio role, whatever map the plugin names; under the event
 * map an id is an event type of 16 bits, and one past it is 0, uri-map's "no mapping" */
static uint32_t inst_uri_to_id(LV2_URI_Map_Callback_Data data, const char *map, const char *uri)
{
    const uint32_t id = inst_map(data, uri);

    if (map && strcmp(map, LV2_EVENT_URI) == 0 && id > UINT16_MAX)
        return 0;
    return id;
}

/* event: the events this host writes are plain MIDI, none of them reference-counted */
static uint32_t inst_event_ref(LV2_Event_Callback_Data data, LV2_Event *event)
{
    (void)data;
    (void)event;
    return 0;
}

/* whether the instance has the provider `kind`: on the configured list and offered by its options */
static int inst_on(const struct lv2_instance *in, enum lv2_feature_kind kind)
{
    return lv2_feature_on(kind) && (in->fopts.features & OMX_LV2_FEATURE_BIT(kind)) != 0;
}

/* log:log as the instance's options say; on the audio role it is counted and formats nothing and writes nothing, so a
 * line from run() never reaches a system call */
static int inst_log_vprintf(LV2_Log_Handle h, LV2_URID type, const char *fmt, va_list ap)
{
    struct lv2_instance *in = h;

    if (on_audio(in) == 1)
    {
        omx_hosted_count(&in->log_on_audio, 1);
        return 0;
    }
    return lv2_log_emit(&in->fopts, type, fmt, ap);
}

static int inst_log_printf(LV2_Log_Handle h, LV2_URID type, const char *fmt, ...)
{
    va_list ap;
    int n;

    va_start(ap, fmt);
    n = inst_log_vprintf(h, type, fmt, ap);
    va_end(ap);
    return n;
}

/* the makePath refusals, by the code each writes */
enum make_path_why { MP_NONE, MP_OUTSIDE, MP_SYMLINK, MP_TOO_LONG, MP_ON_AUDIO, MP_UNMAKEABLE };

static const char *const MP_CODE[] =
{
    [MP_NONE] = "", [MP_OUTSIDE] = LV2_CODE_PATH_OUTSIDE, [MP_SYMLINK] = LV2_CODE_PATH_SYMLINK,
    [MP_TOO_LONG] = LV2_CODE_PATH_TOO_LONG, [MP_ON_AUDIO] = LV2_CODE_PATH_ON_AUDIO, [MP_UNMAKEABLE] = LV2_CODE_PATH_UNMAKEABLE,
};

/* whether a relative path stays inside the directory it is joined to, read as text: not empty, not absolute, no `..`
 * component (even one that comes back inside). The filesystem's side, the links, is dirs_under's. */
static int path_inside(const char *path)
{
    const char *c = path;

    if (!path || !*path || path[0] == '/')
        return 0;
    while (*c)
    {
        const size_t n = strcspn(c, "/");

        if (n == 2 && c[0] == '.' && c[1] == '.')
            return 0;
        c += n;
        while (*c == '/')
            c++;
    }
    return 1;
}

/* the refusal of a component that openat could not open as a directory without following a link */
static enum make_path_why open_refusal(int dirfd, const char *name, int err)
{
    struct stat st;

    if (err == ELOOP || (fstatat(dirfd, name, &st, AT_SYMLINK_NOFOLLOW) == 0 && S_ISLNK(st.st_mode)))
        return MP_SYMLINK;
    return err == ENAMETOOLONG ? MP_TOO_LONG : MP_UNMAKEABLE;
}

/* `base` (a directory of the instance's own under the real root) made, then each directory component of `rel` made and
 * opened under it with O_NOFOLLOW, so that no link leads out; with `last`, the last component must not be a link either.
 * MP_NONE, or the refusal. */
static enum make_path_why dirs_under(const char *base, const char *rel, int last)
{
    enum make_path_why why = MP_NONE;
    const char *c = rel;
    int fd;

    if (lv2_mkdirs(base) != 0)
        return MP_UNMAKEABLE;
    fd = open(base, O_RDONLY | O_DIRECTORY | O_NOFOLLOW | O_CLOEXEC);
    if (fd < 0)
        return errno == ELOOP ? MP_SYMLINK : MP_UNMAKEABLE;
    while (*c && why == MP_NONE)
    {
        const size_t n = strcspn(c, "/");
        char name[NAME_MAX + 1];
        int next;

        if (n > NAME_MAX)
        {
            why = MP_TOO_LONG;
            break;
        }
        memcpy(name, c, n);
        name[n] = '\0';
        c += n;
        while (*c == '/')
            c++;
        if (n == 0 || (n == 1 && name[0] == '.'))
            continue;
        if (!*c)
        {
            // the file itself: not made, but never a link the plugin would write through
            struct stat st;

            if (last && fstatat(fd, name, &st, AT_SYMLINK_NOFOLLOW) == 0 && S_ISLNK(st.st_mode))
                why = MP_SYMLINK;
            break;
        }
        if (mkdirat(fd, name, 0755) != 0 && errno != EEXIST)
        {
            why = errno == ENAMETOOLONG ? MP_TOO_LONG : MP_UNMAKEABLE;
            break;
        }
        next = openat(fd, name, O_RDONLY | O_DIRECTORY | O_NOFOLLOW | O_CLOEXEC);
        if (next < 0)
        {
            why = open_refusal(fd, name, errno);
            break;
        }
        close(fd);
        fd = next;
    }
    close(fd);
    return why;
}

/* a makePath request answered NULL: counted, its code kept for the host */
static char *make_path_refused(struct lv2_instance *in, enum make_path_why why)
{
    atomic_store_explicit(&in->make_path_why, (int)why, memory_order_relaxed);
    omx_hosted_count(&in->make_path_refused, 1);
    return NULL;
}

/* state:makePath: `path` joined to the instance's directory, which is made on the first call, and the directories the
 * path names made with it, the same ones under the save's copy directory; malloc'd, the plugin frees it with free().
 * NULL, counted with its code, for a path that would leave the directory as text or through a link, one too long, a
 * call on the audio role, or a directory that cannot be made. */
static char *inst_make_path(LV2_State_Make_Path_Handle h, const char *path)
{
    struct lv2_instance *in = h;
    enum make_path_why why;
    char *full;
    size_t n;

    if (on_audio(in) == 1)
        return make_path_refused(in, MP_ON_AUDIO);
    if (!in->dir || !path_inside(path))
        return make_path_refused(in, MP_OUTSIDE);
    n = strlen(in->saved_dir) + 1u + strlen(path) + 1u;        // the longer of the two trees
    if (n > PATH_MAX)
        return make_path_refused(in, MP_TOO_LONG);
    full = malloc(n);
    if (!full)
        return make_path_refused(in, MP_UNMAKEABLE);
    snprintf(full, n, "%s/%s", in->dir, path);
    pthread_mutex_lock(&in->dir_lock);
    why = dirs_under(in->dir, path, 1);
    in->dir_made = 1;           // made, or at least tried: the removal at free is safe either way
    // the copy directory's tree too: lilv copies a file into it but makes nothing below its top
    if (why == MP_NONE)
        why = dirs_under(in->saved_dir, path, 0);
    pthread_mutex_unlock(&in->dir_lock);
    if (why != MP_NONE)
    {
        free(full);
        return make_path_refused(in, why);
    }
    return full;
}

/* one entry of the instance's directory, removed deepest first */
static int dir_entry_remove(const char *path, const struct stat *st, int flag, struct FTW *ftw)
{
    (void)st;
    (void)flag;
    (void)ftw;
    remove(path);
    return 0;
}

/* one directory of the copies, removed when nothing was copied into it; a file keeps it */
static int dir_empty_remove(const char *path, const struct stat *st, int flag, struct FTW *ftw)
{
    (void)st;
    (void)ftw;
    if (flag == FTW_DP)
        rmdir(path);
    return 0;
}

/* [audio] the LV2 schedule_work callback */
static LV2_Worker_Status schedule_work(LV2_Worker_Schedule_Handle h, uint32_t size, const void *data)
{
    struct lv2_instance *in = h;

    if (!in || !in->ring_mem)
        return LV2_WORKER_ERR_UNKNOWN;
    if (on_audio(in) == 0 && g_in_restore != in)
        omx_hosted_count(&in->schedule_off_audio, 1);
    if (omx_msgring_push(&in->requests, data, size) != 0)
    {
        omx_hosted_count(&in->schedule_refused, 1);
        return LV2_WORKER_ERR_NO_SPACE;
    }
    if (in->wake_made)
        sem_post(&in->wake);
    return LV2_WORKER_SUCCESS;
}

/* [worker] the respond callback handed to work() */
static LV2_Worker_Status respond(LV2_Worker_Respond_Handle h, uint32_t size, const void *data)
{
    struct lv2_instance *in = h;

    if (!in || g_in_work != in)
    {
        if (in)
            omx_hosted_count(&in->respond_strikes, 1);
        return LV2_WORKER_ERR_UNKNOWN;
    }
    if (omx_msgring_push(&in->responses, data, size) != 0)
    {
        omx_hosted_count(&in->responses_refused, 1);
        return LV2_WORKER_ERR_NO_SPACE;
    }
    return LV2_WORKER_SUCCESS;
}

/* [worker] every queued request through work(); how many. omx-dsp-rt-gate's view (make test-rt-gate defines
   OMX_RT_GATE_VIEW; never a build): work() called through its field, so the gate sees respond handed to it as
   parameter 1 and judges respond as the worker root lv2.abi declares. The build calls it through omx_abi_g, whose
   trampoline the gate cannot read (src/thread_pool.c, run_task's note) */
static uint32_t worker_service(struct lv2_instance *in)
{
    uint32_t done = 0, size;
    const void *p;

    while ((p = omx_msgring_peek(&in->requests, &size)) != NULL)
    {
        g_in_work = in;
#ifdef OMX_RT_GATE_VIEW
        in->worker->work(in->handle, respond, in, size, p);   // the gate's view: see the note above
#else
        omx_abi_g(&in->abi, "work", (const void *)in->worker->work, OMX_ABI_A(in->handle), OMX_ABI_A(respond), OMX_ABI_A(in),
                  OMX_ABI_A(size), OMX_ABI_A(p), 0);
#endif
        g_in_work = NULL;
        omx_msgring_pop(&in->requests);
        done++;
    }
    return done;
}

/* the worker thread: services the request ring each time schedule_work wakes it. Every push to the ring posts the
 * semaphore (schedule_work, and worker_stop after it sets worker_quit), and a post is counted, never lost, so with the
 * semaphore made the thread sleeps until a post: a timer would only wake it to find the ring empty, worker_poll_us a
 * time, about a thousand times a second for each LV2 instance with a worker (plugin-hostd#377). Only an instance whose
 * semaphore could not be made polls, at worst every worker_poll_us.
 * pre: in is started by worker_start (ring_mem set); post: worker_quit was set, and every request pushed before it was
 * serviced or is left for worker_drain */
static void *worker_main(void *arg)
{
    struct lv2_instance *in = arg;
    const uint32_t us = lv2_core_config()->worker_poll_us;

    assert(in && in->ring_mem);
    while (!atomic_load_explicit(&in->worker_quit, memory_order_acquire))
    {
        struct timespec until;

        if (worker_service(in) != 0)
            continue;
        if (in->wake_made)
        {
            while (sem_wait(&in->wake) != 0 && errno == EINTR)
                ;
            continue;
        }
        clock_gettime(CLOCK_REALTIME, &until);
        until.tv_sec += (time_t)(us / 1000000u);
        until.tv_nsec += (long)(us % 1000000u) * 1000L;
        if (until.tv_nsec >= 1000000000L)
        {
            until.tv_sec++;
            until.tv_nsec -= 1000000000L;
        }
        while (sem_timedwait(&in->wake, &until) != 0 && errno == EINTR)
            ;
    }
    return NULL;
}

/* [audio, or the control thread at deactivate] every queued response through work_response; how many */
static uint32_t worker_deliver(struct lv2_instance *in)
{
    uint32_t size, done = 0;
    const void *msg;

    if (!in->worker || !in->worker->work_response)
        return 0;
    while ((msg = omx_msgring_peek(&in->responses, &size)) != NULL)
    {
        omx_abi_g(&in->abi, "work_response", (const void *)in->worker->work_response, OMX_ABI_A(in->handle), OMX_ABI_A(size),
                  OMX_ABI_A(msg), 0, 0, 0);
        omx_msgring_pop(&in->responses);
        done++;
    }
    return done;
}

/* [control] every request and response that returned SUCCESS is delivered (worker.h): at deactivate and reset the
 * worker thread is already joined, so its last work() has finished and no run() can be in progress (CLAP's deactivate
 * rule). The queue is therefore drained synchronously on the control thread, which is the only thread left: the
 * requests through work(), the responses through work_response, then end_run once, before the plugin's deactivate.
 * A response may schedule more work, so it loops; the cap bounds a plugin that schedules without end */
static void worker_drain(struct lv2_instance *in)
{
    uint32_t round, delivered = 0;

    if (!in->worker || !in->ring_mem || in->worker_running)
        return;
    for (round = 0; round < WORKER_DRAIN_ROUNDS; round++)
    {
        uint32_t worked = worker_service(in), told = worker_deliver(in);

        delivered += told;
        if (worked == 0 && told == 0)
            break;
    }
    if (delivered != 0 && in->worker->end_run)
        omx_abi_g(&in->abi, "end_run", (const void *)in->worker->end_run, OMX_ABI_A(in->handle), 0, 0, 0, 0, 0);
}

static int worker_start(struct lv2_instance *in)
{
    if (!in->worker || in->worker_running)
        return 0;
    atomic_store_explicit(&in->worker_quit, 0, memory_order_relaxed);
    if (pthread_create(&in->thread, NULL, worker_main, in) != 0)
        return -1;
    pthread_setname_np(in->thread, "omx-lv2-worker");
    in->worker_running = 1;
    return 0;
}

static void worker_stop(struct lv2_instance *in)
{
    if (!in->worker_running)
        return;
    atomic_store_explicit(&in->worker_quit, 1, memory_order_release);
    if (in->wake_made)
        sem_post(&in->wake);
    pthread_join(in->thread, NULL);
    in->worker_running = 0;
}


/*
************************************************************************************************************************
*           LOCAL FUNCTIONS: THE PATCH PORTS
************************************************************************************************************************
*/

static void put32(uint8_t *at, uint32_t v)
{
    memcpy(at, &v, sizeof(v));
}

static void put64(uint8_t *at, uint64_t v)
{
    memcpy(at, &v, sizeof(v));
}

static uint32_t get32(const uint8_t *at)
{
    uint32_t v;

    memcpy(&v, at, sizeof(v));
    return v;
}

static uint32_t pad8(uint32_t n)
{
    return (n + 7u) & ~7u;
}

/* one property of a patch object: the key, no context, and the value atom (its size and type, then the data) */
static void put_prop(uint8_t *at, LV2_URID key, LV2_URID type, const void *data, uint32_t size)
{
    put32(at, key);
    put32(at + 4, 0);
    put32(at + 8, size);
    put32(at + 12, type);
    memset(at + 16, 0, PATCH_PROP_BYTES - 16u);
    memcpy(at + 16, data, size);
}

/* The value a host write carries, in the type the plugin's property takes. */
static void patch_value_bytes(enum lv2_patch_type type, float v, int64_t *i64, int32_t *i32, double *f64, float *f32, uint32_t *size)
{
    switch (type)
    {
    case LV2_PATCH_FLOAT: *f32 = v; *size = sizeof(*f32); break;
    case LV2_PATCH_DOUBLE: *f64 = (double)v; *size = sizeof(*f64); break;
    case LV2_PATCH_INT: *i32 = (int32_t)lrintf(v); *size = sizeof(*i32); break;
    case LV2_PATCH_LONG: *i64 = (int64_t)llrintf(v); *size = sizeof(*i64); break;
    case LV2_PATCH_BOOL: *i32 = v != 0.0f ? 1 : 0; *size = sizeof(*i32); break;
    }
}

/** [audio] How long the block's patch sequence may get: its buffer, and on an input the MIDI shares no more than the room
 * that block's messages left there (patch_splice_into_midi).
 * PRE: atom_in is made; on a shared input the block's MIDI is appended.
 * POST: at least the sequence's header, at most atom_cap. */
static uint32_t patch_room(const struct lv2_instance *in)
{
    const LV2_Atom_Sequence *midi = (const LV2_Atom_Sequence *)in->midi[0];
    uint32_t room = in->atom_cap, left;

    OMXC_RT_PRE(in->atom_in != NULL && in->atom_cap >= SEQ_HEADER_BYTES);
    if (in->plugin->patch_in_shared && midi)
    {
        left = in->midi_bytes - (uint32_t)sizeof(LV2_Atom) - midi->atom.size;
        if (room - SEQ_HEADER_BYTES > left)
            room = SEQ_HEADER_BYTES + left;
    }
    OMXC_RT_POST(room >= SEQ_HEADER_BYTES && room <= in->atom_cap);
    return room;
}

/** Forge the block's input sequence: one patch:Set for every parameter written since the last block, at frame 0, in
 * parameter order. Each block rewrites the whole sequence, so an empty block is an empty sequence. An event that does
 * not fit, a number's or a text's, is the next block's; the sequence never waits.
 * PRE: none (an instance with no patch input forges nothing).
 * POST: the sequence, its header and every event whole, is within patch_room bytes. */
static void patch_forge_inputs(struct lv2_instance *in)
{
    const struct lv2_plugin *p = in->plugin;
    uint8_t *buf = in->atom_in;
    uint32_t used = SEQ_HEADER_BYTES, room, j;

    if (!buf)
        return;
    room = patch_room(in);
    put32(buf, 0);
    put32(buf + 4, in->urids.sequence);
    put32(buf + 8, in->urids.time_frame);
    put32(buf + 12, 0);
    // a patch input that takes time:Position too gets the block's transport object first, as lv2_instance_time forged
    // it: copied whole when it fits, never cut
    if (p->patch_time && in->time_buf)
    {
        LV2_ATOM_SEQUENCE_FOREACH(in->time_buf, tev)
        {
            const uint32_t size = (uint32_t)sizeof(LV2_Atom_Event) + tev->body.size;
            const uint32_t total = pad8(size);

            if (used + total > room)
                break;
            memcpy(buf + used, tev, size);
            memset(buf + used + size, 0, total - size);
            used += total;
        }
    }
    for (j = 0; j < p->n_patches; j++)
    {
        const struct lv2_patch *pp = &p->patches[j];
        uint8_t *ev = buf + used;
        int64_t i64 = 0;
        int32_t i32 = 0;
        double f64 = 0.0;
        float f32 = 0.0f;
        uint32_t size = 0;

        if (!atomic_load_explicit(&in->patch_dirty[j], memory_order_acquire))
            continue;
        if (used + PATCH_EVENT_BYTES > room)
            break;
        // released: a settle that sees it taken sees in_run set, and waits for this block to end
        atomic_store_explicit(&in->patch_dirty[j], 0, memory_order_release);
        patch_value_bytes(pp->type, in->patch_pending[j], &i64, &i32, &f64, &f32, &size);
        put64(ev, 0);
        put32(ev + 8, 8u + 2u * PATCH_PROP_BYTES);
        put32(ev + 12, in->urids.object);
        put32(ev + 16, 0);
        put32(ev + 20, in->urids.set);
        put_prop(ev + 24, in->urids.property, in->urids.urid, &in->patch_key[j], sizeof(LV2_URID));
        put_prop(ev + 24 + PATCH_PROP_BYTES, in->urids.value, in->urids.types[pp->type],
                 pp->type == LV2_PATCH_FLOAT ? (const void *)&f32 : pp->type == LV2_PATCH_DOUBLE ? (const void *)&f64
                 : pp->type == LV2_PATCH_LONG ? (const void *)&i64 : (const void *)&i32, size);
        used += PATCH_EVENT_BYTES;
    }
    // then each text write the host made since the last block: one held for a later block when the numeric events took
    // the room it needs, never cut
    for (j = 0; j < p->n_texts; j++)
    {
        struct text_slot *t = &in->texts[j];
        uint8_t *ev = buf + used, *v;
        uint32_t size, total;
        int full = 1;

        if (atomic_load_explicit(&t->pending_full, memory_order_relaxed) != 1
            || !atomic_compare_exchange_strong_explicit(&t->pending_full, &full, 2, memory_order_acquire, memory_order_relaxed))
            continue;
        size = t->pending_len + 1u;
        total = TEXT_EVENT_BYTES + pad8(size);
        if (used + total > room)
        {
            atomic_store_explicit(&t->pending_full, 1, memory_order_release);
            continue;
        }
        put64(ev, 0);
        put32(ev + 8, total - 16u);
        put32(ev + 12, in->urids.object);
        put32(ev + 16, 0);
        put32(ev + 20, in->urids.set);
        put_prop(ev + 24, in->urids.property, in->urids.urid, &in->text_key[j], sizeof(LV2_URID));
        v = ev + 24 + PATCH_PROP_BYTES;
        put32(v, in->urids.value);
        put32(v + 4, 0);
        put32(v + 8, size);
        put32(v + 12, p->texts[j].is_path ? in->urids.path : in->urids.string);
        memcpy(v + 16, t->pending, t->pending_len);
        memset(v + 16 + t->pending_len, 0, pad8(size) - t->pending_len);
        used += total;
        atomic_store_explicit(&t->pending_full, 0, memory_order_release);
    }
    // a patch:Get of each text property the host asked about (lv2_instance_text_ask): the plugin answers with the value
    // it holds, which a host reads instead of its own last write (plugin-hostd#396)
    for (j = 0; j < p->n_texts; j++)
    {
        uint8_t *ev = buf + used;

        if (!atomic_load_explicit(&in->texts[j].ask, memory_order_acquire) || used + 24u + PATCH_PROP_BYTES > room)
            continue;
        put64(ev, 0);
        put32(ev + 8, 8u + PATCH_PROP_BYTES);
        put32(ev + 12, in->urids.object);
        put32(ev + 16, 0);
        put32(ev + 20, in->urids.get);
        put_prop(ev + 24, in->urids.property, in->urids.urid, &in->text_key[j], sizeof(LV2_URID));
        used += 24u + PATCH_PROP_BYTES;
        atomic_store_explicit(&in->texts[j].ask, 0, memory_order_release);
    }
    // a patch:Get after an activate, when a text property is readable: the plugin answers with its own values (a state it
    // restored, its defaults), which become what get_value reads (lv2-as-clap-adapter spec §9.3)
    if (atomic_load_explicit(&in->text_get_pending, memory_order_acquire) && used + 24u <= room)
    {
        uint8_t *ev = buf + used;

        put64(ev, 0);
        put32(ev + 8, 8u);
        put32(ev + 12, in->urids.object);
        put32(ev + 16, 0);
        put32(ev + 20, in->urids.get);
        used += 24u;
        atomic_store_explicit(&in->text_get_pending, 0, memory_order_release);
    }
    OMXC_RT_POST(used >= SEQ_HEADER_BYTES && used <= room);
    put32(buf, used - 8u);
}

/* The value of an output patch:value at the type its parameter takes: 1, or 0 when the atom has another type or size. */
static int patch_read_value(enum lv2_patch_type type, uint32_t atom_type, uint32_t expect_type, uint32_t size, const uint8_t *data, float *out)
{
    if (atom_type != expect_type)
        return 0;
    switch (type)
    {
    case LV2_PATCH_FLOAT:
        if (size != 4u)
            return 0;
        memcpy(out, data, 4u);
        return 1;
    case LV2_PATCH_DOUBLE:
    {
        double d;

        if (size != 8u)
            return 0;
        memcpy(&d, data, 8u);
        *out = (float)d;
        return 1;
    }
    case LV2_PATCH_INT:
    {
        int32_t i;

        if (size != 4u)
            return 0;
        memcpy(&i, data, 4u);
        *out = (float)i;
        return 1;
    }
    case LV2_PATCH_LONG:
    {
        int64_t l;

        if (size != 8u)
            return 0;
        memcpy(&l, data, 8u);
        *out = (float)l;
        return 1;
    }
    case LV2_PATCH_BOOL:
    {
        int32_t b;

        if (size != 4u)
            return 0;
        memcpy(&b, data, 4u);
        *out = b ? 1.0f : 0.0f;
        return 1;
    }
    }
    return 0;
}

/* The properties of one patch object: the patch:property URID, the patch:value atom and the patch:body object's
 * properties (`*body`, `*body_len`), each when present. Returns 0 when the object's properties run past its size. */
static int patch_object_props(const struct lv2_instance *in, const uint8_t *props, uint32_t plen, LV2_URID *prop, uint32_t *vtype,
                              uint32_t *vsize, const uint8_t **value, const uint8_t **body, uint32_t *body_len)
{
    uint32_t q = 0;

    *prop = 0;
    *value = NULL;
    *body = NULL;
    *body_len = 0;
    while (q + 16u <= plen)
    {
        const uint8_t *pb = props + q;
        const uint32_t key = get32(pb), size = get32(pb + 8), type = get32(pb + 12);
        uint32_t step;

        if (size > plen - q - 16u)      // the value runs past the object: the object is refused, never read further
            return 0;
        step = 16u + pad8(size);
        if (key == in->urids.property && type == in->urids.urid && size == sizeof(LV2_URID))
            *prop = get32(pb + 16);
        else if (key == in->urids.value)
        {
            *vtype = type;
            *vsize = size;
            *value = pb + 16;
        }
        else if (key == in->urids.body && (type == in->urids.object || type == in->urids.blank) && size >= 8u)
        {
            *body = pb + 24;            // past the object's id and type: its properties
            *body_len = size - 8u;
        }
        q += step;
    }
    return 1;
}

/* [audio] A value the plugin reported for text property `j`: copied under the slot's sequence count, or dropped and counted
 * when its text, up to its NUL or the atom's end, is LV2_CORE_TEXT_MAX bytes or more: the slot holds that less its NUL */
static void text_report(struct lv2_instance *in, uint32_t j, const uint8_t *value, uint32_t size)
{
    struct text_slot *t = &in->texts[j];
    const uint32_t seq = atomic_load_explicit(&t->out_seq, memory_order_relaxed);
    uint32_t len = 0;

    while (len < size && len < LV2_CORE_TEXT_MAX && value[len] != 0)
        len++;
    if (len >= LV2_CORE_TEXT_MAX)
    {
        atomic_fetch_add_explicit(&in->patch_dropped, 1u, memory_order_relaxed);
        return;
    }
    atomic_store_explicit(&t->out_seq, seq + 1u, memory_order_relaxed);
    atomic_thread_fence(memory_order_release);
    memcpy(t->out, value, len);
    t->out[len] = '\0';
    t->out_len = len;
    atomic_store_explicit(&t->out_seq, seq + 2u, memory_order_release);
}

/* [audio] One property the plugin reported, `key` to a value atom: a numeric parameter's flag and value, or a text
 * property's value, when the atom has the type the property takes; anything else is ignored. `texts_only`: an object of
 * the plugin's own type (patch_read_outputs), read for a text property alone */
static void patch_out_value(struct lv2_instance *in, LV2_URID key, uint32_t vtype, uint32_t vsize, const uint8_t *value,
                            int texts_only)
{
    const struct lv2_plugin *p = in->plugin;
    uint32_t j;

    for (j = 0; !texts_only && j < p->n_patches; j++)
    {
        float v;

        if (in->patch_key[j] != key)
            continue;
        if (patch_read_value(p->patches[j].type, vtype, in->urids.types[p->patches[j].type], vsize, value, &v))
        {
            in->patch_out_flag[j] = 1;
            in->patch_out_value[j] = v;
            in->patch_pending[j] = v;
            atomic_store_explicit(&in->patch_known[j], 1, memory_order_relaxed);
            atomic_store_explicit(&in->patch_shown[j], float_bits(v), memory_order_relaxed);
        }
        return;
    }
    for (j = 0; j < p->n_texts; j++)
        if (in->text_key[j] == key)
        {
            if (vtype == (p->texts[j].is_path ? in->urids.path : in->urids.string))
                text_report(in, j, value, vsize);
            return;
        }
}

/* Read the output sequence the plugin wrote: every patch:Set or patch:Put, as an atom:Object or an atom:Blank, of a
 * numeric parameter lands in its flag and value, the last one of a block winning, and of a text property in its
 * reported value; a patch:Put's patch:body is read property by property. An object of another type (not a patch:Get)
 * carrying a patch:property and a patch:value is read for a text property only: Sfizz answers a patch:Get of its file
 * with sfizz:Notify, the same property and value (plugin-hostd#396). Other objects, other properties and values of
 * another type are ignored. */
static void patch_read_outputs(struct lv2_instance *in)
{
    const int shared = in->plugin->patch_out_shared;
    const uint8_t *buf = shared ? in->midi[1] : in->atom_out;
    const uint32_t cap = shared ? in->midi_bytes : in->atom_cap;
    uint32_t end, off;

    if (!buf || in->plugin->patch_out < 0 || get32(buf + 4) != in->urids.sequence)
        return;
    end = get32(buf) + 8u;
    if (end > cap)
        end = cap;
    for (off = SEQ_HEADER_BYTES; off + 16u <= end; )
    {
        const uint8_t *body = buf + off + 8u;
        const uint32_t size = get32(body), type = get32(body + 4);
        uint32_t next, otype;
        LV2_URID prop = 0;
        uint32_t vtype = 0, vsize = 0, body_len = 0;
        const uint8_t *value = NULL, *pbody = NULL;

        if (size < 8u || size > end - off - 16u)     // the event runs past the sequence: the rest is not read
            break;
        next = off + 16u + pad8(size);
        otype = get32(body + 12);
        if ((type == in->urids.object || type == in->urids.blank) && otype != in->urids.get
            && patch_object_props(in, body + 16u, size - 8u, &prop, &vtype, &vsize, &value, &pbody, &body_len))
        {
            uint32_t q = 0;

            if (value)
                patch_out_value(in, prop, vtype, vsize, value, otype != in->urids.set && otype != in->urids.put);
            // a patch:Put's body: each property a key and a value atom, the same layout as the object's own
            while (otype == in->urids.put && pbody && q + 16u <= body_len)
            {
                const uint8_t *pb = pbody + q;
                const uint32_t bsize = get32(pb + 8);

                if (bsize > body_len - q - 16u)
                    break;
                patch_out_value(in, get32(pb), get32(pb + 12), bsize, pb + 16, 0);
                q += 16u + pad8(bsize);
            }
        }
        off = next;
    }
}

/*
************************************************************************************************************************
*           LOCAL FUNCTIONS: INSTANTIATE
************************************************************************************************************************
*/

/** The size of each patch port's atom buffer: the largest of the configured atom_buffer_bytes, the port's
 * rsz:minimumSize and what one block can need: the sequence's header, an event for each numeric property (a new handle is
 * told every value, a plugin may answer a patch:Get one by one) and one that holds them all (a patch:Put), one text event
 * of LV2_CORE_TEXT_MAX bytes for a plugin with text properties, and a transport object when the input takes time:Position
 * too. An output port says its size less the sequence's own atom header, and a plugin may take that for the whole
 * buffer: 8 more. rsz:minimumSize is a minimum (resize-port: the smallest buffer the port works with), so a plugin that
 * declares a smaller one is given the larger buffer too, and one that declares none (eg-params) is not held to a number's
 * room.
 * PRE: `p` is not NULL and its properties are read.
 * POST: a multiple of 8, >= p->atom_min; a set of every numeric property fits, and a value of lv2_plugin_text_limit
 * bytes and its NUL. */
static uint32_t patch_cap(const struct lv2_plugin *p)
{
    const struct lv2_core_config *config = lv2_core_config();
    const uint32_t least = SEQ_HEADER_BYTES + p->n_patches * PATCH_EVENT_BYTES + PATCH_PUT_BYTES + (uint32_t)sizeof(LV2_Atom)
                           + (p->n_texts ? TEXT_EVENT_BYTES + LV2_CORE_TEXT_MAX : 0u) + (p->patch_time ? TIME_MIN_BYTES : 0u);
    uint32_t cap = config->atom_buffer_bytes > p->atom_min ? config->atom_buffer_bytes : p->atom_min;

    OMXC_PRE(p->atom_min <= UINT32_MAX - 7u);
    if (cap < least)
        cap = least;
    cap = (cap + 7u) & ~7u;
    OMXC_POST(cap % 8u == 0 && cap >= p->atom_min && (cap - SEQ_HEADER_BYTES) / PATCH_EVENT_BYTES >= p->n_patches);
    return cap;
}

/* The two atom buffers of the patch ports, patch_cap bytes each, zeroed. They are sized here, at instantiate, and never
 * again on the audio thread. 0 when a buffer cannot be had. */
static int patch_buffers(struct lv2_instance *in)
{
    const struct lv2_plugin *p = in->plugin;
    const uint32_t cap = patch_cap(p);

    free(in->atom_in);
    free(in->atom_out);
    in->atom_in = in->atom_out = NULL;
    in->atom_cap = 0;
    if (p->patch_in < 0 && p->patch_out < 0)
        return 1;
    in->atom_cap = cap;
    if (p->patch_in >= 0 && !(in->atom_in = calloc(1, cap)))
        return 0;
    // a shared output is the MIDI output's buffer: read there, never a buffer of its own
    if (p->patch_out >= 0 && !p->patch_out_shared && !(in->atom_out = calloc(1, cap)))
        return 0;
    return 1;
}

/** A shared input port: the patch events forged into the scratch (atom_in) go to the HEAD of the MIDI input sequence,
 * at frame 0 before every message the host appended, so the sequence stays in frame order.
 * PRE: patch_forge_inputs forged them for this block, within the room its MIDI left.
 * POST: the sequence holds both and is within midi_bytes. */
static void patch_splice_into_midi(struct lv2_instance *in)
{
    LV2_Atom_Sequence *seq = (LV2_Atom_Sequence *)in->midi[0];
    const uint32_t capacity = in->midi_bytes - (uint32_t)sizeof(LV2_Atom);
    uint32_t events, have;
    uint8_t *body;

    if (!in->atom_in || !seq)
        return;
    events = get32(in->atom_in) + 8u - SEQ_HEADER_BYTES;
    have = seq->atom.size;
    if (events == 0)
        return;
    OMXC_RT_PRE(have + events <= capacity);
    body = (uint8_t *)&seq->body + sizeof(LV2_Atom_Sequence_Body);
    memmove(body + events, body, have - (uint32_t)sizeof(LV2_Atom_Sequence_Body));
    memcpy(body, in->atom_in + SEQ_HEADER_BYTES, events);
    seq->atom.size = have + events;
    OMXC_RT_POST(seq->atom.size <= capacity);
}

/* options:options: the rate, and the block lengths as the instance's options report this activation's min and max (by
 * default exactly those, the nominal the max, the block the host runs): 0, or -1 when they do not fit */
static int options_build(struct lv2_instance *in, double rate, uint32_t min_frames, uint32_t max_frames)
{
    if (lv2_block_lengths(&in->fopts, min_frames, max_frames, &in->options.min_block, &in->options.max_block,
                          &in->options.nominal_block) != 0)
        return -1;
    in->options.rate = (float)rate;
    lv2_options_fill(in->options.opts, &in->options.rate, &in->options.min_block, &in->options.max_block,
                     &in->options.nominal_block);
    return 0;
}

/* [main] the block lengths of a new activation told through the plugin's options:interface, the handle kept: 0 (also
 * when they are the ones it holds already), or -1 when they do not fit or the plugin refuses them */
static int options_tell(struct lv2_instance *in, double rate, uint32_t min_frames, uint32_t max_frames)
{
    int32_t min, max, nominal;

    if (lv2_block_lengths(&in->fopts, min_frames, max_frames, &min, &max, &nominal) != 0)
        return -1;
    if (min == in->options.min_block && max == in->options.max_block && nominal == in->options.nominal_block)
        return 0;
    if (options_build(in, rate, min_frames, max_frames) != 0)
        return -1;
    if (OMX_ABI_CALL(&in->abi, "options.set", in->options_iface->set, in->handle, in->options.opts)
        != LV2_OPTIONS_SUCCESS)
        return -1;
    atomic_fetch_add_explicit(&in->options_told, 1u, memory_order_relaxed);
    return 0;
}

/* the data roots the host declared (lv2_core_path_roots_set): a path under one is stored as the root's token,
 * `<name>/relative/path`, and a token is resolved against the root's directory as it is at the restore, so a sample in
 * a data directory that moved, or on a USB stick mounted under another label, is found again (lv2-as-clap-adapter
 * spec §6.5, owner 2026-12-10; the scheme of zynthian-ui's zynthian_portable_path.py). Deepest first; main thread only */
struct data_root
{
    char *name;
    char *dir;      // as the host named it, without a trailing '/'
    char *real;     // its real path when it resolves, else NULL: a plugin may name the file through either
};

static struct data_root *g_roots;
static uint32_t g_n_roots;

/* the length of `dir` without its trailing '/' (a lone "/" kept) */
static size_t dir_len(const char *dir)
{
    size_t n = strlen(dir);

    while (n > 1 && dir[n - 1] == '/')
        n--;
    return n;
}

/* the part of `absolute` under `dir`, after its '/'; NULL when it is not under it (or names `dir` itself) */
static const char *rest_under(const char *dir, const char *absolute)
{
    size_t n;

    if (!dir || !dir[0] || !absolute)
        return NULL;
    n = dir_len(dir);
    if (strncmp(absolute, dir, n) == 0 && absolute[n] == '/' && absolute[n + 1] != '\0')
        return absolute + n + 1;
    return NULL;
}

/* `absolute` as the token of the deepest declared root that holds it, malloc'd; NULL under no root */
static char *root_token(const char *absolute)
{
    uint32_t i;

    for (i = 0; absolute && i < g_n_roots; i++)
    {
        const char *rest = rest_under(g_roots[i].dir, absolute);
        char *out;

        if (!rest)
            rest = rest_under(g_roots[i].real, absolute);
        if (!rest)
            continue;
        out = malloc(strlen(g_roots[i].name) + strlen(rest) + 4u);
        if (out)
            sprintf(out, "<%s>/%s", g_roots[i].name, rest);
        return out;
    }
    return NULL;
}

/* a token of a declared root resolved against the root's directory now, malloc'd; NULL for any other text */
static char *root_resolve(const char *abstract)
{
    uint32_t i;

    if (!abstract || abstract[0] != '<')
        return NULL;
    for (i = 0; i < g_n_roots; i++)
    {
        const size_t n = strlen(g_roots[i].name);
        const char *rest = abstract + 1 + n + 2;
        char *out;

        if (strncmp(abstract + 1, g_roots[i].name, n) != 0 || abstract[1 + n] != '>' || abstract[2 + n] != '/')
            continue;
        out = malloc(dir_len(g_roots[i].dir) + strlen(rest) + 2u);
        if (out)
            sprintf(out, "%.*s/%s", (int)dir_len(g_roots[i].dir), g_roots[i].dir, rest);
        return out;
    }
    return NULL;
}

static void roots_free(struct data_root *roots, uint32_t n)
{
    for (uint32_t i = 0; roots && i < n; i++)
    {
        free(roots[i].name);
        free(roots[i].dir);
        free(roots[i].real);
    }
    free(roots);
}

/* deepest first: the longer directory before the shorter, so a root inside another wins */
static int root_deeper_first(const void *a, const void *b)
{
    const size_t la = dir_len(((const struct data_root *)a)->dir), lb = dir_len(((const struct data_root *)b)->dir);

    return la < lb ? 1 : la > lb ? -1 : 0;
}

/* a root's name: not empty, and no '<', '>' or line break, so its token reads back as the one it is */
static int root_name_ok(const char *name)
{
    return name && name[0] && !strpbrk(name, "<>\n\r");
}

int lv2_core_path_roots_set(uint32_t n, const char *const *names, const char *const *dirs)
{
    struct data_root *roots = NULL;
    char real[PATH_MAX];
    uint32_t i;

    assert(n == 0 || (names && dirs));
    for (i = 0; i < n; i++)
        if (!root_name_ok(names[i]) || !dirs[i] || dirs[i][0] != '/')
            return -1;
    if (n)
    {
        roots = calloc(n, sizeof(*roots));
        if (!roots)
            return -1;
    }
    for (i = 0; i < n; i++)
    {
        roots[i].name = strdup(names[i]);
        roots[i].dir = strndup(dirs[i], dir_len(dirs[i]));
        roots[i].real = realpath(dirs[i], real) && strcmp(real, roots[i].dir ? roots[i].dir : "") != 0 ? strdup(real) : NULL;
        if (!roots[i].name || !roots[i].dir)
        {
            roots_free(roots, n);
            return -1;
        }
    }
    if (n > 1)
        qsort(roots, n, sizeof(*roots), root_deeper_first);
    roots_free(g_roots, g_n_roots);
    g_roots = roots;
    g_n_roots = n;
    return 0;
}

/** The name a path keeps in a state or a preset when no folder and no root holds it: the path itself, but a file of an LV2
 * bundle that the path reaches through a link is named by the bundle's real path, as lilv's own map names it. A host may
 * run in a world of links made for one run (a worker of plugin-hostd does), which is gone when the state is loaded.
 * PRE: `absolute` is not NULL.
 * POST: malloc'd, never empty for a path that is not; or NULL when memory runs out. */
static char *path_whole(const char *absolute)
{
    char dir[PATH_MAX], real[PATH_MAX], *out = NULL;
    const char *end;
    struct stat st;

    OMXC_PRE(absolute != NULL);
    for (end = absolute[0] == '/' ? strchr(absolute + 1, '/') : NULL; end && !out; end = strchr(end + 1, '/'))
    {
        // the outermost link on the way that leads to a bundle: a directory with a manifest
        if (snprintf(dir, sizeof(dir), "%.*s", (int)(end - absolute), absolute) >= (int)sizeof(dir))
            break;
        if (lstat(dir, &st) != 0 || !S_ISLNK(st.st_mode) || !realpath(dir, real) ||
            snprintf(dir, sizeof(dir), "%s/manifest.ttl", real) >= (int)sizeof(dir) || access(dir, F_OK) != 0)
            continue;
        if (!(out = malloc(strlen(real) + strlen(end) + 1u)))
            return NULL;
        sprintf(out, "%s%s", real, end);
    }
    if (!out)
        out = strdup(absolute);
    OMXC_POST(!out || !absolute[0] || out[0] != '\0');
    return out;
}

/** `absolute` relative to `root` when it is under it, else the token of a declared data root that holds it, else whole
 * (path_whole). The one abstraction both maps use, the instance's (the state root) and a state's (its folder).
 * PRE: none (`root` and `absolute` may be NULL).
 * POST: malloc'd; or NULL for no path or when memory runs out. */
static char *path_under(const char *root, const char *absolute)
{
    const char *rest = rest_under(root, absolute);
    char *out;

    if (!absolute)
        return NULL;
    if (rest)
        out = strdup(rest);
    else if (!(out = root_token(absolute)))
        out = path_whole(absolute);
    OMXC_POST(!out || rest || out[0] != '\0' || !absolute[0]);
    return out;
}

/* `abstract` back: a declared root's token resolved against the root now, a relative path joined to `root`, an absolute
 * one (or any, with no root) kept */
static char *path_from(const char *root, const char *abstract)
{
    char *out;

    if (!abstract)
        return NULL;
    if ((out = root_resolve(abstract)))
        return out;
    if (abstract[0] == '/' || !root || !root[0])
        return strdup(abstract);
    out = malloc(strlen(root) + strlen(abstract) + 2u);
    if (out)
        sprintf(out, "%s/%s", root, abstract);
    return out;
}

/* state:mapPath: a path under the state root is abstracted relative to it, so a state names its files the same way from
 * any instance of the root; one under a declared data root as the root's token; any other path is kept whole, which
 * the feature allows */
static char *inst_abstract_path(LV2_State_Map_Path_Handle h, const char *absolute)
{
    const struct lv2_core_config *config = lv2_core_config();

    (void)h;
    return path_under(config ? config->state_root : NULL, absolute);
}

/* state:mapPath back: a relative path is under the state root (as it is with no root), an absolute one is kept */
static char *inst_absolute_path(LV2_State_Map_Path_Handle h, const char *abstract)
{
    const struct lv2_core_config *config = lv2_core_config();

    (void)h;
    return path_from(config ? config->state_root : NULL, abstract);
}

/* the folder a state is saved into or loaded from, as the host named it (lv2_core_state_folder_set): main thread only,
 * "" for none. Its real path when it has one, so a path the plugin resolved through a link still falls under it */
static char g_state_folder[PATH_MAX];

void lv2_core_state_folder_set(const char *dir)
{
    char real[PATH_MAX];

    if (!dir || !dir[0])
        g_state_folder[0] = '\0';
    else
        snprintf(g_state_folder, sizeof(g_state_folder), "%s", realpath(dir, real) ? real : dir);
}

/* 1 when the files `a` and `b` hold the same bytes, else 0 (either unreadable included) */
static int files_same(const char *a, const char *b)
{
    FILE *fa = fopen(a, "rb"), *fb = fopen(b, "rb");
    int same = fa && fb;

    while (same)
    {
        const int ca = getc(fa), cb = getc(fb);

        if (ca != cb)
            same = 0;
        else if (ca == EOF)
            break;
    }
    if (fa)
        fclose(fa);
    if (fb)
        fclose(fb);
    return same;
}

/* `from` copied whole to `to`, made new (never over a file): 0, or -1 with no file left at `to` */
static int file_copy_new(const char *from, const char *to)
{
    char buf[8192];
    FILE *in = fopen(from, "rb"), *out = NULL;
    int fd, rc = in ? 0 : -1;
    size_t n;

    fd = rc == 0 ? open(to, O_WRONLY | O_CREAT | O_EXCL | O_NOFOLLOW | O_CLOEXEC, 0644) : -1;
    if (fd < 0 || !(out = fdopen(fd, "wb")))
        rc = -1;
    while (rc == 0 && (n = fread(buf, 1, sizeof(buf), in)) > 0)
        if (fwrite(buf, 1, n, out) != n)
            rc = -1;
    if (in && ferror(in))
        rc = -1;
    if (out && fclose(out) != 0)
        rc = -1;
    else if (!out && fd >= 0)
        close(fd);
    if (in)
        fclose(in);
    if (rc != 0 && fd >= 0)
        unlink(to);
    return rc;
}

/** The part of `real` under the instance's own directory, malloc'd.
 * PRE: `real` is a real path, so absolute.
 * POST: not empty; or NULL when the file is elsewhere, the instance has no directory or memory runs out. */
static char *scratch_rest(const struct lv2_instance *in, const char *real)
{
    char dir[PATH_MAX];
    const char *rest;
    char *out;

    OMXC_PRE(real[0] == '/');
    rest = in->dir && realpath(in->dir, dir) ? rest_under(dir, real) : NULL;
    out = rest ? strdup(rest) : NULL;
    OMXC_POST(!out || out[0] != '\0');
    return out;
}

/** A save's copy of a file the plugin made in the instance's own directory (lilv's copy_dir rule, which a state:mapPath of
 * our own replaces), so the state names what the file held at the save.
 * PRE: `real` is a real path, so absolute; `to` is the instance's copy directory or a preset's bundle, or NULL.
 * POST: the malloc'd path of a copy under `to`, the directories between made, holding the same bytes (an identical one
 * reused, else a new one at the first free name, `name`, `name.2`, ...); NULL for a file outside the instance's
 * directory, a NULL `to`, or a copy that failed. */
static char *scratch_copy(const struct lv2_instance *in, const char *real, const char *to)
{
    char *rel = to ? scratch_rest(in, real) : NULL, *cpath, *dst = NULL;
    unsigned v;

    OMXC_PRE(real[0] == '/');
    if (!rel)
        return NULL;
    cpath = dirs_under(to, rel, 0) == MP_NONE ? path_from(to, rel) : NULL;
    free(rel);
    for (v = 1; cpath && !dst && v < 1000u; v++)
    {
        char cand[PATH_MAX];

        if (snprintf(cand, sizeof(cand), v == 1 ? "%s" : "%s.%u", cpath, v) >= (int)sizeof(cand))
            break;
        if (access(cand, F_OK) == 0)
        {
            if (files_same(real, cand))
                dst = strdup(cand);
        }
        else if (file_copy_new(real, cand) == 0)
            dst = strdup(cand);
        else
            break;
    }
    free(cpath);
    assert(!dst || files_same(real, dst));
    return dst;
}

/** A state's state:mapPath, its handle the instance (its map_folder the folder): a file the plugin made in its own
 * directory is copied out first, as lilv's map does; then a path under the folder is stored relative (portable with the
 * folder, owner 2026-12-04), one under a declared data root as the root's token (portable with the root, owner
 * 2026-12-10), any other kept whole (path_whole).
 * PRE: `h` is an instance whose map_folder is the folder; `absolute` is the plugin's word, NULL included.
 * POST: the malloc'd stored name, or NULL for a NULL `absolute` or no memory. */
static char *folder_abstract_path(LV2_State_Map_Path_Handle h, const char *absolute)
{
    const struct lv2_instance *in = h;
    char real[PATH_MAX];
    const int resolved = absolute && realpath(absolute, real) != NULL;
    char *copy = resolved ? scratch_copy(in, real, in->saved_dir) : NULL;
    const char *src = copy ? copy : absolute;
    // the folder first, as the plugin named the file and then (the plugin's own path may name the folder through a link
    // the folder's real path does not) as it resolves; then a declared data root the same two ways; else the path whole
    const char *rest = rest_under(in->map_folder, src);
    char *out;

    OMXC_PRE(in->map_folder != NULL);
    if (!rest && !copy && resolved)
        rest = rest_under(in->map_folder, real);
    if (rest)
        out = strdup(rest);
    else if (!(out = root_token(src)) && !copy && resolved)
        out = root_token(real);
    if (!rest && !out && src)
        out = path_whole(src);
    free(copy);
    OMXC_POST(absolute || !out);
    return out;
}

static char *folder_absolute_path(LV2_State_Map_Path_Handle h, const char *abstract)
{
    const struct lv2_instance *in = h;

    return path_from(in->map_folder, abstract);
}

/** A saved preset's state:mapPath, its handle the instance and its map_folder the bundle. lilv's own cannot serve: it makes
 * the bundle but no directory in it, so a file the plugin keeps in one is named and never copied.
 * PRE: `h` is an instance whose map_folder is the bundle; `absolute` is the plugin's word, NULL included.
 * POST: NULL for a NULL `absolute` or no memory; else malloc'd: a file of the instance's own directory is copied into
 * the bundle and stored relative to it, as is one already in the bundle, so the bundle can be moved; any other path is
 * stored whole (path_whole), never as a token, since any LV2 host reads the preset. A file that could not be copied sets
 * map_lost, and the save fails. */
static char *bundle_abstract_path(LV2_State_Map_Path_Handle h, const char *absolute)
{
    struct lv2_instance *in = h;
    char real[PATH_MAX], *copy = NULL, *own = NULL, *out;
    const char *rest;

    OMXC_PRE(in->map_folder != NULL);
    if (absolute && realpath(absolute, real) && (own = scratch_rest(in, real)))
    {
        copy = scratch_copy(in, real, in->map_folder);
        if (!copy)
            in->map_lost = 1;
    }
    rest = rest_under(in->map_folder, copy ? copy : absolute);
    out = rest ? strdup(rest) : absolute ? path_whole(absolute) : NULL;
    free(own);
    free(copy);
    OMXC_POST(absolute || !out);
    return out;
}

/** The features a state call is handed: the instance's state features, and with a folder a state:mapPath of that folder
 * (`abstract` its way in) ahead of lilv's own, which lilv then does not add (it adds a map only to a list that has none).
 * PRE: `abstract` is not NULL; `folder`, when there is one, outlives the call the list is for.
 * POST: a list that ends in NULL, the instance's own: with no folder (NULL or empty) its state features as they are. */
static const LV2_Feature *const *mapped_features(struct lv2_instance *in, const char *folder,
                                                 char *(*abstract)(LV2_State_Map_Path_Handle, const char *))
{
    uint32_t k;

    OMXC_PRE(abstract != NULL);
    if (!folder || !folder[0])
        return in->state_ptrs;
    in->map_folder = folder;
    in->folder_map.handle = (LV2_State_Map_Path_Handle)in;
    in->folder_map.abstract_path = abstract;
    in->folder_map.absolute_path = folder_absolute_path;
    in->folder_feature.URI = LV2_STATE__mapPath;
    in->folder_feature.data = &in->folder_map;
    for (k = 0; in->state_ptrs[k]; k++)
        in->folder_ptrs[k] = in->state_ptrs[k];
    in->folder_ptrs[k++] = &in->folder_feature;
    in->folder_ptrs[k] = NULL;
    OMXC_POST(k > 0 && k < sizeof(in->folder_ptrs) / sizeof(in->folder_ptrs[0]));
    return in->folder_ptrs;
}

/** The features of a state saved into or loaded from `folder`.
 * PRE: `in` is not NULL; `folder`, when there is one, outlives the call the list is for.
 * POST: mapped_features' list, never NULL. */
static const LV2_Feature *const *state_features(struct lv2_instance *in, const char *folder)
{
    const LV2_Feature *const *list;

    OMXC_PRE(in != NULL);
    list = mapped_features(in, folder, folder_abstract_path);
    OMXC_POST(list != NULL);
    return list;
}

/* state:freePath: a path the two above, or makePath, handed out */
static void inst_free_path(LV2_State_Free_Path_Handle h, char *path)
{
    (void)h;
    free(path);
}

/* the feature array, in the providers' order, exactly the configured kinds the instance's options offer */
static void features_build(struct lv2_instance *in)
{
    void *data[LV2_INSTANCE_KINDS] = { NULL };

    data[F_MAP] = &in->map;
    data[F_UNMAP] = &in->unmap;
    data[F_OPTIONS] = in->options.opts;
    data[F_WORKER] = &in->schedule;
    data[F_LOG] = &in->log;
    data[F_RTMEMPOOL] = (void *)lv2_rtmempool_feature();
    data[F_MAKE_PATH] = in->dir ? &in->make_path : NULL;
    data[F_MAP_PATH] = &in->map_path;
    data[F_FREE_PATH] = &in->free_path;
    data[F_URI_MAP] = &in->uri_map;
    data[F_EVENT] = &in->event;
    {
        struct omx_lv2_feature_options at = in->fopts;

        at.block.declares = in->block_declares;
        lv2_features_fill(in->features, in->feature_ptrs, &at, lv2_features_configured(), data);
    }
    {
        uint32_t i, k = 0;

        for (i = 0; in->feature_ptrs[i]; i++)
            if (strcmp(in->feature_ptrs[i]->URI, LV2_STATE__mapPath) != 0 && strcmp(in->feature_ptrs[i]->URI, LV2_STATE__freePath) != 0)
                in->state_ptrs[k++] = in->feature_ptrs[i];
        in->state_ptrs[k] = NULL;
    }
}

/* the forge's map, over the process's table: every URID here is mapped before the audio role runs */
static LV2_URID time_map_fn(LV2_URID_Map_Handle h, const char *uri)
{
    (void)h;
    return lv2_urid_lookup(uri);
}

/* the time port's buffer, its URIDs and its forge, made on the main thread at instantiate: 0, or -1 */
static int time_make(struct lv2_instance *in)
{
    const struct lv2_core_config *config = lv2_core_config();

    free(in->time_buf);
    in->time_buf = NULL;
    in->time_have = 0;
    if (in->plugin->time_port < 0 && !in->plugin->midi_time && !in->plugin->patch_time)
        return 0;
    in->time_bytes = config->atom_buffer_bytes > TIME_MIN_BYTES ? config->atom_buffer_bytes : TIME_MIN_BYTES;
    in->time_buf = calloc(1, in->time_bytes);
    if (!in->time_buf)
        return -1;
    // a run before the first lv2_instance_time reads an empty sequence, never a zeroed atom
    sequence_clear(in->time_buf, lv2_urid_lookup(LV2_ATOM__Sequence));
    in->time_map.handle = NULL;
    in->time_map.map = time_map_fn;
    in->time_urid.frame_time = lv2_urid_lookup(LV2_ATOM__frameTime);
    in->time_urid.position = lv2_urid_lookup(LV2_TIME__Position);
    in->time_urid.frame = lv2_urid_lookup(LV2_TIME__frame);
    in->time_urid.speed = lv2_urid_lookup(LV2_TIME__speed);
    in->time_urid.bar = lv2_urid_lookup(LV2_TIME__bar);
    in->time_urid.bar_beat = lv2_urid_lookup(LV2_TIME__barBeat);
    in->time_urid.beat_unit = lv2_urid_lookup(LV2_TIME__beatUnit);
    in->time_urid.beats_per_bar = lv2_urid_lookup(LV2_TIME__beatsPerBar);
    in->time_urid.bpm = lv2_urid_lookup(LV2_TIME__beatsPerMinute);
    lv2_atom_forge_init(&in->time_forge, &in->time_map);
    return 0;
}

static void instance_drop(struct lv2_instance *in)
{
    if (!in->handle)
        return;
    lv2_instance_deactivate(in);
    omx_abi_g(&in->abi, "cleanup", (const void *)in->plugin->desc->cleanup, OMX_ABI_A(in->handle), 0, 0, 0, 0, 0);
    in->handle = NULL;
    in->worker = NULL;
}

/* the spare input sets freed, none held */
static void spares_free(struct lv2_instance *in)
{
    uint32_t k;

    for (k = 0; k < INPUT_SPARES; k++)
    {
        free(in->spare[k].midi);
        free(in->spare[k].atom);
        in->spare[k].midi = in->spare[k].atom = NULL;
        in->spare[k].held = 0;
    }
}

/* [main] the spare input sets, each the size of midi[0] and atom_in, for a plugin with a worker and an input a request
 * may point into: -1 when one is not allocated. Made after instantiate (the worker is known then) and buffers_make */
static int spares_make(struct lv2_instance *in)
{
    uint32_t k;

    spares_free(in);
    if (!in->worker || (!in->midi[0] && !in->atom_in))
        return 0;
    for (k = 0; k < INPUT_SPARES; k++)
    {
        if (in->midi[0] && !(in->spare[k].midi = calloc(1, in->midi_in_alloc)))
            return -1;
        if (in->atom_in && !(in->spare[k].atom = calloc(1, in->atom_cap)))
            return -1;
    }
    return 0;
}

/* the ring was made empty (activate, reset): no request is waiting, so no input set is held */
static void spares_release(struct lv2_instance *in)
{
    uint32_t k;

    for (k = 0; k < INPUT_SPARES; k++)
        in->spare[k].held = 0;
}

/* [audio] the input buffers' ports connected to midi[0] and atom_in as they are now */
static void inputs_connect(struct lv2_instance *in)
{
    const struct lv2_plugin *p = in->plugin;
    uint32_t i;

    for (i = 0; i < p->n_ports; i++)
    {
        const uint32_t role = p->roles[i].role;
        void *at = role == LV2_ROLE_MIDI_IN ? (void *)in->midi[0] : role == LV2_ROLE_PATCH_IN ? (void *)in->atom_in : NULL;

        if (!at || in->bound[i] == at)
            continue;
        in->bound[i] = at;
        omx_abi_g(&in->abi, "connect_port", (const void *)p->desc->connect_port, OMX_ABI_A(in->handle), OMX_ABI_A(i),
                  OMX_ABI_A(at), 0, 0, 0);
    }
}

/* [audio] after a run: when it pushed requests (the ring's head moved from `before`), its input set is held until the
 * worker passed them, and the next block gets a free spare set; with none free, the oldest held is written over and
 * counted. Requests are serviced in order, so a set is free once the tail reached its mark */
static void inputs_hold(struct lv2_instance *in, uint32_t before)
{
    const uint32_t head = atomic_load_explicit(&in->requests.head, memory_order_relaxed);
    const uint32_t tail = atomic_load_explicit(&in->requests.tail, memory_order_acquire);
    uint32_t k, pick = INPUT_SPARES, oldest = INPUT_SPARES;
    uint8_t *swap;

    if (head == before || (!in->spare[0].midi && !in->spare[0].atom))
        return;
    for (k = 0; k < INPUT_SPARES; k++)
    {
        if (in->spare[k].held && (int32_t)(tail - in->spare[k].mark) >= 0)
            in->spare[k].held = 0;
        if (!in->spare[k].held && pick == INPUT_SPARES)
            pick = k;
        if (in->spare[k].held && (oldest == INPUT_SPARES || (int32_t)(in->spare[k].mark - in->spare[oldest].mark) < 0))
            oldest = k;
    }
    if (pick == INPUT_SPARES)
    {
        atomic_fetch_add_explicit(&in->inputs_overwritten, 1u, memory_order_relaxed);
        pick = oldest;
    }
    swap = in->midi[0];
    in->midi[0] = in->spare[pick].midi;
    in->spare[pick].midi = swap;
    swap = in->atom_in;
    in->atom_in = in->spare[pick].atom;
    in->spare[pick].atom = swap;
    in->spare[pick].mark = head;
    in->spare[pick].held = 1;
    inputs_connect(in);
}

/** The MIDI, event, notify and atom buffers, each port's own, at the size its kind takes.
 * PRE: `in` has its plugin, and no run is under way.
 * POST: 0 with every buffer made, midi_bytes a multiple of 8; or -1 when one is not allocated. */
static int buffers_make(struct lv2_instance *in)
{
    const struct lv2_plugin *p = in->plugin;
    uint32_t k;

    OMXC_PRE(p != NULL);
    in->midi_bytes = atom_bytes();
    // a shared port carries a block's patch messages and its MIDI: room for both, so neither drops the other
    if (p->patch_in_shared || p->patch_out_shared)
        in->midi_bytes += patch_cap(p);
    // the plain MIDI port's own rsz:minimumSize, rounded up to the alignment every buffer here keeps
    if (p->midi_min > in->midi_bytes)
        in->midi_bytes = (p->midi_min + 7u) & ~7u;
    in->urid_sequence = lv2_urid_lookup(LV2_ATOM__Sequence);
    for (k = 0; k < 2; k++)
    {
        const int32_t port = k ? p->midi_out_port : p->midi_in_port;
        const int event = k ? p->midi_out_event : p->midi_in_event;

        free(in->midi[k]);
        in->midi[k] = NULL;
        const uint32_t bytes = port < 0 ? 0u
                               : (k ? p->midi_out_ll : p->midi_in_ll) ? LL_HEADER_BYTES + in->midi_bytes + LL_SLACK
                               : event ? EVENT_HEADER_BYTES + in->midi_bytes
                               : in->midi_bytes;

        if (bytes)
            in->midi[k] = calloc(1, bytes);
        if (k == 0)
            in->midi_in_alloc = bytes;
        if (port >= 0 && !in->midi[k])
            return -1;
    }
    if (in->midi[0] && p->midi_in_ll)
        ll_reset((LV2_MIDI *)in->midi[0], in->midi_bytes);
    else if (in->midi[0] && p->midi_in_event)
        event_reset((LV2_Event_Buffer *)in->midi[0], in->midi_bytes);
    else if (in->midi[0])
        sequence_clear((LV2_Atom_Sequence *)in->midi[0], in->urid_sequence);
    free(in->event_bufs);
    in->event_bufs = NULL;
    in->event_stride = EVENT_HEADER_BYTES + in->midi_bytes;      // both multiples of 8: every buffer 8-aligned
    if ((p->n_event_in || p->n_event_out) && !(in->event_bufs = calloc(p->n_event_in + p->n_event_out, in->event_stride)))
        return -1;
    for (k = 0; k < p->n_event_in + p->n_event_out; k++)
        event_reset((LV2_Event_Buffer *)(in->event_bufs + k * (size_t)in->event_stride), in->midi_bytes);
    free(in->notify);
    in->notify = NULL;
    in->notify_bytes = p->notify_min > in->midi_bytes ? (p->notify_min + 7u) & ~7u : in->midi_bytes;
    if (p->n_notify && !(in->notify = calloc(p->n_notify, in->notify_bytes)))
        return -1;
    free(in->atom_in_seq);
    in->atom_in_seq = NULL;
    in->atom_in_bytes = p->atom_in_min > in->midi_bytes ? (p->atom_in_min + 7u) & ~7u : in->midi_bytes;
    if (p->n_atom_in && !(in->atom_in_seq = calloc(p->n_atom_in, in->atom_in_bytes)))
        return -1;
    for (k = 0; k < p->n_atom_in; k++)
        sequence_clear((LV2_Atom_Sequence *)(in->atom_in_seq + k * (size_t)in->atom_in_bytes), in->urid_sequence);
    OMXC_POST(in->midi_bytes % 8u == 0);
    return 0;
}

/* the instance's own memory for port index `i`, as its role names it (lv2_plugin.roles); NULL: a port of no memory */
static void *port_home(struct lv2_instance *in, uint32_t i)
{
    const struct lv2_plugin *p = in->plugin;
    const struct lv2_port_bind *b = &p->roles[i];

    switch (b->role)
    {
    case LV2_ROLE_MAIN_IN:
        return in->audio + b->channel * (size_t)in->max_frames;
    case LV2_ROLE_MAIN_OUT:
        return in->audio + (in->at_out + b->channel) * (size_t)in->max_frames;
    case LV2_ROLE_PATCH_IN:
        return in->atom_in;
    case LV2_ROLE_PATCH_OUT:
        return in->atom_out;
    case LV2_ROLE_MIDI_IN:
        return in->midi[0];
    case LV2_ROLE_MIDI_OUT:
        return in->midi[1];
    case LV2_ROLE_TIME:
        return in->time_buf;
    case LV2_ROLE_NOTIFY:
        return in->notify + b->leg * (size_t)in->notify_bytes;
    case LV2_ROLE_ATOM_IN:
        return in->atom_in_seq + b->leg * (size_t)in->atom_in_bytes;
    case LV2_ROLE_EVENT_IN:
        return in->event_bufs + b->leg * (size_t)in->event_stride;
    case LV2_ROLE_EVENT_OUT:
        return in->event_bufs + (p->n_event_in + b->leg) * (size_t)in->event_stride;
    case LV2_ROLE_AUX_IN:
        return in->audio + (in->at_aux_in[b->leg] + b->channel) * (size_t)in->max_frames;
    case LV2_ROLE_AUX_OUT:
        return in->audio + (in->at_aux_out[b->leg] + b->channel) * (size_t)in->max_frames;
    case LV2_ROLE_CV_IN:
        return in->audio + (in->at_cv_in + b->leg) * (size_t)in->max_frames;
    case LV2_ROLE_CV_OUT:
        return in->audio + (in->at_cv_out + b->leg) * (size_t)in->max_frames;
    case LV2_ROLE_LATENCY:
        return &in->latency_port;
    case LV2_ROLE_CONTROL:
        return &in->controls[b->leg];
    default:
        return NULL;
    }
}

/* every port in index order, to the instance's own memory */
static void ports_connect(struct lv2_instance *in)
{
    uint32_t i;

    for (i = 0; i < in->plugin->n_ports; i++)
    {
        void *at = port_home(in, i);

        in->bound[i] = at;
        if (at)
            omx_abi_g(&in->abi, "connect_port", (const void *)in->plugin->desc->connect_port, OMX_ABI_A(in->handle), OMX_ABI_A(i),
                      OMX_ABI_A(at), 0, 0, 0);
    }
}

/* [main] every audio port the run moved, back on the instance's own memory: the host's buffers need not outlive it */
static void ports_home(struct lv2_instance *in)
{
    uint32_t i;

    for (i = 0; i < in->plugin->n_ports; i++)
        if (in->bound[i] != port_home(in, i))
            lv2_instance_port_bind(in, i, port_home(in, i));
}

/** Control k's range and default at `rate`: the declared ones, an lv2:sampleRate port's times the rate. A default such a
 * port states outside its bounds is no fraction: it is the value itself, held inside the range at this rate (the bypass
 * is held at its own value, never scaled).
 * PRE: `k` is one of the plugin's controls; `rate` > 0.
 * POST: `*min` <= `*max`, and the default between them unless k is the bypass. */
static void control_range_at(const struct lv2_plugin *p, uint32_t k, double rate, float *min, float *max, float *def)
{
    const struct lv2_control *c;
    double f = 1.0;

    OMXC_PRE(p && k < p->n_controls && rate > 0.0);
    c = &p->controls[k];
    if ((c->props & LV2_PROP_SAMPLE_RATE) && c->kind != LV2_CONTROL_BYPASS)
        f = rate;
    *min = (float)(c->min * f);
    *max = (float)(c->max * f);
    if (c->kind == LV2_CONTROL_BYPASS || (c->min <= c->def && c->def <= c->max))
        *def = (float)(c->def * f);
    else
        *def = c->def < *min ? *min : c->def > *max ? *max : c->def;
    OMXC_POST(*min <= *max && (c->kind == LV2_CONTROL_BYPASS || (*min <= *def && *def <= *max)));
}

/* the lv2:sampleRate controls moved to `rate` before an instantiation at it. Their bounds are fractions of the rate
 * (control_range_at), their values are not: a value is a frequency, kept as it is and held inside the new range, as a
 * state or a preset (port values) carries it. A value still at the old default is no frequency anybody chose: it takes
 * the default at the rate the plugin now runs at. */
static void scale_to(struct lv2_instance *in, double rate)
{
    const struct lv2_plugin *p = in->plugin;
    uint32_t k;

    if (rate <= 0.0 || rate == in->scale_rate)
        return;
    for (k = 0; k < p->n_controls; k++)
    {
        float min, max, def, old_def;

        if (!(p->controls[k].props & LV2_PROP_SAMPLE_RATE) || p->controls[k].kind == LV2_CONTROL_BYPASS)
            continue;
        control_range_at(p, k, in->scale_rate, &min, &max, &old_def);
        control_range_at(p, k, rate, &min, &max, &def);
        if (in->controls[k] == old_def)
            in->controls[k] = def;
        in->controls[k] = in->controls[k] < min ? min : in->controls[k] > max ? max : in->controls[k];
        atomic_store_explicit(&in->shown[k], float_bits(in->controls[k]), memory_order_relaxed);
    }
    in->scale_rate = rate;
}

/** Instantiate, connect every port, restore the default state.
 * PRE: the instance has no handle; `max_frames` > 0.
 * POST: 0 with a handle at `rate` for blocks of up to `max_frames`; or -1 with `why` and nothing left instantiated. */
static int instance_make(struct lv2_instance *in, double rate, uint32_t min_frames, uint32_t max_frames, char why[LV2_CORE_WHY_MAX])
{
    const struct lv2_plugin *p = in->plugin;
    const LV2_Descriptor *d = p->desc;
    float *audio;
    uint32_t k;

    OMXC_PRE(!in->handle && max_frames > 0);
    audio = calloc((in->blocks ? in->blocks : 1u) * (size_t)max_frames, sizeof(*audio));
    if (!audio)
        goto refuse;
    free(in->audio);
    in->audio = audio;
    if (!patch_buffers(in))
        goto refuse;
    in->max_frames = max_frames;
    in->rate = rate;
    if (options_build(in, rate, min_frames, max_frames) != 0)
        goto refuse;
    in->block_declares = lv2_block_declares_at(&in->fopts, max_frames);
    features_build(in);
    if (time_make(in) != 0)
        goto refuse;
    // an event's type is 16 bits and 0 is the event extension's reference-counted type: an ev:EventPort's MIDI id must
    // be neither 0 (a table that could not map it) nor past 16 bits, or the plugin is refused before it is instantiated
    in->urid_midi = lv2_urid_lookup(LV2_MIDI__MidiEvent);
    if ((p->midi_in_event || p->midi_out_event || p->n_event_in || p->n_event_out)
        && (in->urid_midi == 0 || in->urid_midi > UINT16_MAX))
        goto refuse;
    in->handle = (LV2_Handle)(uintptr_t)omx_abi_gd(&in->abi, "instantiate", (const void *)d->instantiate, OMX_ABI_A(d),
                                                   OMX_ABI_A(p->bundle_path), OMX_ABI_A(in->feature_ptrs), 0, rate);
    if (!in->handle)
        goto refuse;
    in->worker = in->ring_mem && d->extension_data
                     ? OMX_ABI_CALL(&in->abi, "extension_data", d->extension_data, LV2_WORKER__interface)
                     : NULL;
    in->options_iface = d->extension_data ? OMX_ABI_CALL(&in->abi, "extension_data", d->extension_data,
                                                         LV2_OPTIONS__interface)
                                          : NULL;
    if (in->options_iface && !in->options_iface->set)
        in->options_iface = NULL;
    if (in->worker && !in->worker->work)
        goto drop;
    // every port in index order, to the instance's own memory: an LV2 plugin may dereference ANY port it declares, its
    // own bypass held at the value that keeps it processing, the rows at their values, every other output into memory
    // the host reads
    in->latency_port = p->latency_def;
    if (buffers_make(in) != 0 || spares_make(in) != 0)
        goto refuse;
    ports_connect(in);
    if (inst_on(in, F_DEFAULT_STATE) && lv2_plugin_default_state(&in->abi, p, in->handle, in->state_ptrs) != 0)
        goto drop;
    // a new handle has never seen a patch value: the first block sends each value the host wrote or the plugin reported,
    // and every text the host wrote. A value nobody has set stays the plugin's: a TTL's lv2:default need not be its state
    // (a generated TTL can say 0 for every parameter, the volume among them), and sending it would mute the plugin.
    for (k = 0; k < p->n_patches; k++)
        atomic_store_explicit(&in->patch_dirty[k], atomic_load_explicit(&in->patch_known[k], memory_order_relaxed), memory_order_relaxed);
    for (k = 0; k < p->n_texts; k++)
    {
        struct text_slot *t = &in->texts[k];

        if (!t->host_have)
            continue;
        memcpy(t->pending, t->host, t->host_len + 1u);
        t->pending_len = t->host_len;
        atomic_store_explicit(&t->pending_full, 1, memory_order_release);
    }
    for (k = 0; k < p->n_texts; k++)
        if (p->texts[k].readable)
        {
            atomic_store_explicit(&in->text_get_pending, 1, memory_order_release);
            break;
        }
    OMXC_POST(in->handle != NULL);
    return 0;
drop:
    omx_abi_g(&in->abi, "cleanup", (const void *)d->cleanup, OMX_ABI_A(in->handle), 0, 0, 0, 0, 0);
    in->handle = NULL;
    in->worker = NULL;
refuse:
    OMXC_POST(!in->handle);
    lv2_why_set(why, LV2_CODE_NO_REALISATION);
    return -1;
}


/*
************************************************************************************************************************
*           GLOBAL FUNCTIONS
************************************************************************************************************************
*/

struct lv2_instance *lv2_instance_new(const struct lv2_plugin *p)
{
    const struct lv2_core_config *config = lv2_core_config();
    struct lv2_instance *in;
    uint32_t k, n;

    if (!p || !p->desc || !config)
        return NULL;
    in = calloc(1, sizeof(*in));
    if (!in)
        return NULL;
    pthread_mutex_init(&in->dir_lock, NULL);
    pthread_mutex_init(&in->activate_lock, NULL);
    in->plugin = p;
    // the audio blocks, one per channel in the order the buffer comment names
    in->at_out = p->main_in.n;
    in->blocks = p->main_in.n + p->main_out.n;
    for (k = 0; k < p->n_aux_in; k++)
    {
        in->at_aux_in[k] = in->blocks;
        in->blocks += p->aux_in[k].n;
    }
    for (k = 0; k < p->n_aux_out; k++)
    {
        in->at_aux_out[k] = in->blocks;
        in->blocks += p->aux_out[k].n;
    }
    in->at_cv_in = in->blocks;
    in->at_cv_out = in->at_cv_in + p->n_cv_in;
    in->blocks = in->at_cv_out + p->n_cv_out;
    in->fopts = *lv2_core_feature_options();
    n = p->n_controls ? p->n_controls : 1u;
    in->bound = calloc(p->n_ports ? p->n_ports : 1u, sizeof(*in->bound));
    in->controls = calloc(n, sizeof(*in->controls));
    in->host_bypass = NAN;
    in->shown = calloc(n, sizeof(*in->shown));
    in->ran = calloc(n, sizeof(*in->ran));
    in->stated = calloc(n, sizeof(*in->stated));
    in->want = calloc(n, sizeof(*in->want));
    in->restate = calloc(n, sizeof(*in->restate));
    in->late = calloc(n, sizeof(*in->late));
    in->kept = calloc(n, sizeof(*in->kept));
    in->kept_value = calloc(n, sizeof(*in->kept_value));
    if (inst_on(in, F_WORKER))
    {
        in->ring_mem = malloc(2u * (size_t)config->worker_ring_bytes);
        in->wake_made = in->ring_mem && sem_init(&in->wake, 0, 0) == 0;
    }
    in->patch_key = calloc(p->n_patches ? p->n_patches : 1u, sizeof(*in->patch_key));
    in->patch_pending = calloc(p->n_patches ? p->n_patches : 1u, sizeof(*in->patch_pending));
    in->patch_dirty = calloc(p->n_patches ? p->n_patches : 1u, sizeof(*in->patch_dirty));
    in->patch_known = calloc(p->n_patches ? p->n_patches : 1u, sizeof(*in->patch_known));
    in->patch_shown = calloc(p->n_patches ? p->n_patches : 1u, sizeof(*in->patch_shown));
    in->patch_out_flag = calloc(p->n_patches ? p->n_patches : 1u, sizeof(*in->patch_out_flag));
    in->patch_out_value = calloc(p->n_patches ? p->n_patches : 1u, sizeof(*in->patch_out_value));
    in->texts = calloc(p->n_texts ? p->n_texts : 1u, sizeof(*in->texts));
    in->text_key = calloc(p->n_texts ? p->n_texts : 1u, sizeof(*in->text_key));
    in->text_mem = calloc(p->n_texts ? 3u * (size_t)p->n_texts : 1u, LV2_CORE_TEXT_MAX);
    if (!in->controls || !in->shown || !in->ran || !in->stated || !in->want || !in->restate || !in->late
        || !in->kept || !in->kept_value
        || (inst_on(in, F_WORKER) && !in->ring_mem) || !in->patch_key
        || !in->patch_pending || !in->patch_dirty || !in->patch_known || !in->patch_shown || !in->patch_out_flag || !in->patch_out_value
        || !in->texts || !in->text_key || !in->text_mem)
    {
        lv2_instance_free(in);
        return NULL;
    }
    in->urids.set = lv2_urid_lookup(LV2_PATCH__Set);
    in->urids.get = lv2_urid_lookup(LV2_PATCH__Get);
    in->urids.put = lv2_urid_lookup(LV2_PATCH__Put);
    in->urids.property = lv2_urid_lookup(LV2_PATCH__property);
    in->urids.value = lv2_urid_lookup(LV2_PATCH__value);
    in->urids.object = lv2_urid_lookup(LV2_ATOM__Object);
    in->urids.sequence = lv2_urid_lookup(LV2_ATOM__Sequence);
    in->urids.urid = lv2_urid_lookup(LV2_ATOM__URID);
    in->urids.time_frame = lv2_urid_lookup(LV2_ATOM__frameTime);   // the unit the atom spec names; time:frame is a property
    in->urids.blank = lv2_urid_lookup(LV2_ATOM__Blank);
    in->urids.body = lv2_urid_lookup(LV2_PATCH__body);
    in->urids.string = lv2_urid_lookup(LV2_ATOM__String);
    in->urids.path = lv2_urid_lookup(LV2_ATOM__Path);
    for (k = 0; k < p->n_texts; k++)
    {
        in->texts[k].pending = in->text_mem + (3u * k) * (size_t)LV2_CORE_TEXT_MAX;
        in->texts[k].host = in->texts[k].pending + LV2_CORE_TEXT_MAX;
        in->texts[k].out = in->texts[k].host + LV2_CORE_TEXT_MAX;
        in->text_key[k] = lv2_urid_lookup(p->texts[k].uri);
    }
    in->urids.types[LV2_PATCH_FLOAT] = lv2_urid_lookup(LV2_ATOM__Float);
    in->urids.types[LV2_PATCH_DOUBLE] = lv2_urid_lookup(LV2_ATOM__Double);
    in->urids.types[LV2_PATCH_INT] = lv2_urid_lookup(LV2_ATOM__Int);
    in->urids.types[LV2_PATCH_LONG] = lv2_urid_lookup(LV2_ATOM__Long);
    in->urids.types[LV2_PATCH_BOOL] = lv2_urid_lookup(LV2_ATOM__Bool);
    for (k = 0; k < p->n_patches; k++)
    {
        in->patch_key[k] = lv2_urid_lookup(p->patches[k].uri);
        in->patch_pending[k] = p->patches[k].def;
        atomic_store_explicit(&in->patch_shown[k], float_bits(p->patches[k].def), memory_order_relaxed);
    }
    in->scale_rate = g_host_rate;
    for (k = 0; k < p->n_controls; k++)
    {
        float lo, hi;

        // an output as well: a plugin may read its own output port before it writes it, and mod-host starts each control
        // port at lv2:default, else lv2:minimum (calf Equalizer30Band reads its gain10, -1 there, x its 18 dB scale); an
        // lv2:sampleRate port at that default times the stated rate
        lv2_instance_control_range(in, k, &lo, &hi, &in->controls[k]);
        atomic_store_explicit(&in->shown[k], float_bits(in->controls[k]), memory_order_relaxed);
    }
    in->schedule.handle = in;
    in->schedule.schedule_work = schedule_work;
    in->map.handle = in;
    in->map.map = inst_map;
    in->unmap.handle = in;
    in->unmap.unmap = inst_unmap;
    in->log.handle = in;
    in->log.printf = inst_log_printf;
    in->log.vprintf = inst_log_vprintf;
    in->make_path.handle = in;
    in->make_path.path = inst_make_path;
    in->map_path.handle = in;
    in->map_path.abstract_path = inst_abstract_path;
    in->map_path.absolute_path = inst_absolute_path;
    in->free_path.handle = in;
    in->free_path.free_path = inst_free_path;
    in->uri_map.callback_data = in;
    in->uri_map.uri_to_id = inst_uri_to_id;
    in->event.callback_data = in;
    in->event.lv2_event_ref = inst_event_ref;
    in->event.lv2_event_unref = inst_event_ref;
    if (lv2_feature_on(F_MAKE_PATH) && config->state_root)
    {
        const size_t n = strlen(config->state_root) + 64u;

        in->dir = malloc(n);
        in->saved_dir = malloc(n);
        if (!in->dir || !in->saved_dir)
        {
            lv2_instance_free(in);
            return NULL;
        }
        // a name neither a directory nor a save's copies hold yet, from this process or an earlier one of the same pid
        do
        {
            struct stat st;

            k = atomic_fetch_add_explicit(&g_dir_serial, 1u, memory_order_relaxed) + 1u;
            snprintf(in->dir, n, "%s/lv2-%ld-%u", config->state_root, (long)getpid(), k);
            snprintf(in->saved_dir, n, "%s.saved", in->dir);
            if (stat(in->dir, &st) != 0 && stat(in->saved_dir, &st) != 0)
                break;
        } while (k < UINT32_MAX);
    }
    OMXC_POST(in->plugin == p && !in->handle && !in->lv2_active);
    return in;
}

/*
 * A value stated after a restore. A plugin may take a control port only in a run() where it differs from what its last
 * run() read there (the JUCE wrapper, so TAL NoiseMaker), and a restore changes its sound behind that comparison: a value
 * equal to the port's is then never taken, and the state's sound stays under a parameter that reads something else. LV2
 * has no call that says "take it again", so the port moves instead: the first value stated for each control after a
 * restore, when it equals what the last run() read, is put beside itself for one run() (beside_of) and is on the port
 * exactly from the next. A value that moves its port by itself is written as it is, and so is every value stated later.
 */

/** [audio] The value next to `value` control k reads the same: past both a float's equality and a comparison within FLT_EPSILON,
 * and a millionth of the range at most where the range is not that small. A switch stays on its side of zero (on is
 * above it), a step truncates and rounds to itself, a continuous value stays inside its range.
 * PRE: k < plugin->n_controls.
 * POST: for a finite `value`, a value other than it. */
static float beside_of(const struct lv2_instance *in, uint32_t k, float value)
{
    const uint32_t props = in->plugin->controls[k].props;
    float min, max, def, step = 0x1p-22f, to;
    int up;

    OMXC_RT_PRE(k < in->plugin->n_controls);
    lv2_instance_control_range(in, k, &min, &max, &def);
    if (props & LV2_PROP_TOGGLED)
        up = value > 0.0f;
    else if (props & (LV2_PROP_INTEGER | LV2_PROP_ENUMERATION))
        up = value >= 0.0f;
    else
    {
        const float span = max - min;

        up = value < max;
        if (span > 0.0f)
        {
            step = fmaxf(step, span * 0x1p-20f);
            step = fminf(step, span * 0.25f);
        }
    }
    to = up ? value + step : value - step;
    if (to == value)
        to = nextafterf(value, up ? INFINITY : -INFINITY);
    OMXC_RT_POST(!isfinite(value) || to != value);
    return to;
}

/** [audio] A value for control k, an input that is no trigger: beside itself where its port would not move.
 * PRE: k < plugin->n_controls.
 * POST: `value` is held for the port at the run's end, and a finite one moves the port from what the last run read. */
static void restate_set(struct lv2_instance *in, uint32_t k, float value)
{
    float port;

    OMXC_RT_PRE(k < in->plugin->n_controls);
    in->stated[k] = 1;
    in->want[k] = value;
    port = !in->ran_known || value == in->ran[k] ? beside_of(in, k, value) : value;
    in->controls[k] = port;
    // the value written, not the port read back: a restore beside run() may write the port meanwhile
    OMXC_RT_POST(!isfinite(value) || !in->ran_known || port != in->ran[k]);
}

/** A restore was just applied: the first value stated for each control from here reaches the plugin whatever it equals. A
 * trigger is not marked: it is back at its default after its block, and that write asks nothing of the plugin.
 * PRE: in != NULL.
 * POST: every such input was marked; a value stated beside this may have taken its mark already. */
static void restate_mark(struct lv2_instance *in)
{
    uint32_t k;

    OMXC_PRE(in != NULL);
    for (k = 0; k < in->plugin->n_controls; k++)
        if (in->plugin->controls[k].kind == LV2_CONTROL_INPUT && !(in->plugin->controls[k].props & LV2_PROP_TRIGGER))
            atomic_store_explicit(&in->restate[k], 1, memory_order_release);
    OMXC_POST(k == in->plugin->n_controls);
}

/** A load is the newer word: no value stated before it is applied after it.
 * PRE: in != NULL.
 * POST: every control was cleared; a value stated beside this may be held again already. */
static void late_forget(struct lv2_instance *in)
{
    uint32_t k;

    OMXC_PRE(in != NULL);
    for (k = 0; k < in->plugin->n_controls; k++)
    {
        atomic_store_explicit(&in->late[k], 0, memory_order_relaxed);
        atomic_store_explicit(&in->kept[k], 0, memory_order_relaxed);
    }
    OMXC_POST(k == in->plugin->n_controls);
}

/** The held state into the live handle, and the values it sets into the instance's controls and their shown copies, then
 * each value stated since the load that this applies. No block runs meanwhile.
 * PRE: the instance has a handle and holds a state.
 * POST: 0 with the state applied and no load waiting; or -1, the plugin or its text refused. */
static int state_apply(struct lv2_instance *in)
{
    uint32_t k;

    OMXC_PRE(in->handle && in->state_text);
    if (lv2_plugin_state_restore(&in->abi, in->plugin, in->handle, in->controls, &in->host_bypass, in->state_text,
                                 state_features(in, in->state_folder), &in->map) != 0)
        return -1;
    for (k = 0; k < in->plugin->n_controls; k++)
        atomic_store_explicit(&in->shown[k], float_bits(in->controls[k]), memory_order_relaxed);
    in->state_dirty = 0;
    memset(in->stated, 0, in->plugin->n_controls * sizeof(*in->stated));
    restate_mark(in);
    for (k = 0; k < in->plugin->n_controls; k++)
        if (atomic_exchange_explicit(&in->late[k], 0, memory_order_relaxed))
            lv2_instance_control_set(in, k, in->want[k]);
    // omx-contract: atomic read: the main thread alone writes it, and this is that thread
    OMXC_POST(!in->state_dirty);
    return 0;
}

/** The next block asks the plugin what its properties hold now, with one patch:Get: a state just restored moved them.
 * PRE: the instance has a handle.
 * POST: the question waits for the next block, when the plugin has a patch input and a property that can be read back. */
static void patch_ask_all(struct lv2_instance *in)
{
    const struct lv2_plugin *p = in->plugin;
    uint32_t k;
    int asks;

    OMXC_PRE(in->handle != NULL);
    for (k = 0; k < p->n_texts && !p->texts[k].readable; k++)
        ;
    asks = in->atom_in && (p->n_patches || k < p->n_texts);
    if (asks)
    {
        in->restored_unread = 1;
        atomic_store_explicit(&in->text_get_pending, 1, memory_order_release);
    }
    OMXC_POST(!asks || in->restored_unread);
}

/** [main] The state a load holds, into the running instance: blocks are held out and the worker is stopped while
 * restore() runs, for LV2 lets no other function of the instance run beside it, and then both go on. The plugin is
 * neither deactivated nor activated, so what sounds goes on sounding.
 * PRE: the instance is LV2-active and holds a state no activate has applied.
 * POST: 0 with the state applied and blocks let in again; or -1, the instance waits for an activate to apply it. */
static int state_settle(struct lv2_instance *in)
{
    int rc;

    OMXC_PRE(in->lv2_active && in->handle && in->state_dirty && in->state_text);
    pthread_mutex_lock(&in->activate_lock);
    // no block starts from here, and one already running is waited for: a control thread, never the audio one
    atomic_store(&in->run_ready, 0);
    while (atomic_load(&in->in_run))
        sched_yield();
    // what the plugin asked its worker before the state is answered before the state, so no late answer undoes it
    worker_stop(in);
    worker_drain(in);
    g_in_restore = in;
    rc = state_apply(in);
    g_in_restore = NULL;
    if (rc == 0)
        patch_ask_all(in);
    // an instance whose worker cannot start is not left active with nothing to answer its requests
    if (worker_start(in) != 0)
    {
        lv2_instance_deactivate(in);
        rc = -1;
    }
    else
        atomic_store(&in->run_ready, 1);
    OMXC_POST(rc != 0 || (!in->state_dirty && in->lv2_active));
    pthread_mutex_unlock(&in->activate_lock);
    return rc;
}

/** Activate (lv2_core.h): instantiate when the rate or the longest block changed, LV2 activate, start the worker.
 * PRE: none (a NULL `in`, a zero `max_frames` or a `min_frames` above it is refused with -1 and `why`).
 * POST: 0 with the instance LV2-active, its worker running, its rings empty and no input set held (#351); or -1 with
 * `why`, the instance not active. */
int lv2_instance_activate(struct lv2_instance *in, double rate, uint32_t min_frames, uint32_t max_frames, char why[LV2_CORE_WHY_MAX])
{
    const struct lv2_core_config *config = lv2_core_config();
    uint32_t declares;
    int created, rc = 0;

    if (!in || max_frames == 0 || min_frames > max_frames)
    {
        lv2_why_set(why, LV2_CODE_NO_REALISATION);
        return -1;
    }
    // held for the whole call: another activate, a reset or a state's settling takes its turn. A block that comes
    // meanwhile takes no lock: run_ready holds it out
    pthread_mutex_lock(&in->activate_lock);
    // no block may start from here, and one already running is waited for: a control thread, never the audio one
    atomic_store(&in->run_ready, 0);
    while (atomic_load(&in->in_run))
        sched_yield();
    if (in->lv2_active)
        lv2_instance_deactivate(in);
    // what this length guarantees (power of two under a fixed block): a plugin that requires a guarantee it does not
    // hold is refused, never run at it
    declares = lv2_block_declares_at(&in->fopts, max_frames);
    if (!lv2_block_required_held(&in->fopts, declares, in->plugin->required))
    {
        lv2_why_set(why, LV2_CODE_FEATURES_MISSING);
        rc = -1;
    }
    // a block length that fits the buffers is told through the plugin's options:interface, if it has one, rather than
    // re-instantiating it; a new rate, a longer block, a plugin that cannot be told, or a length whose guarantees are
    // not the ones it was instantiated with is instantiated again
    else if (in->handle && rate == in->rate && max_frames <= in->max_frames && in->options_iface
             && declares == in->block_declares)
    {
        if (options_tell(in, rate, min_frames, max_frames) != 0)
            instance_drop(in);
    }
    else if (in->handle && (rate != in->rate || max_frames != in->max_frames || declares != in->block_declares))
        instance_drop(in);
    // both ends of the rings are stopped: they start empty
    if (rc == 0 && in->ring_mem
        && (omx_msgring_init(&in->requests, in->ring_mem, config->worker_ring_bytes) != 0
            || omx_msgring_init(&in->responses, in->ring_mem + config->worker_ring_bytes, config->worker_ring_bytes) != 0))
    {
        lv2_why_set(why, LV2_CODE_NO_REALISATION);
        rc = -1;
    }
    spares_release(in);
    created = rc == 0 && in->handle == NULL;
    if (rc == 0 && created)
    {
        in->ran_known = 0;
        scale_to(in, rate);
    }
    if (rc == 0 && created && instance_make(in, rate, min_frames, max_frames, why) != 0)
        rc = -1;
    // the held state after the default state, before LV2 activate: on a new handle, and on one a load has changed since
    if (rc == 0 && (created || in->state_dirty) && in->state_text && state_apply(in) != 0)
    {
        lv2_why_set(why, LV2_CODE_STATE_UNREADABLE);
        rc = -1;
    }
    if (rc == 0)
    {
        if (in->plugin->desc->activate)
            omx_abi_g(&in->abi, "activate", (const void *)in->plugin->desc->activate, OMX_ABI_A(in->handle), 0, 0, 0, 0, 0);
        in->lv2_active = 1;
        if (worker_start(in) != 0)
        {
            lv2_instance_deactivate(in);
            lv2_why_set(why, LV2_CODE_NO_REALISATION);
            rc = -1;
        }
    }
    if (rc == 0)
    {
        in->min_frames = min_frames;
        in->told_max_frames = max_frames;
        lv2_why_set(why, "");
        // what activate set up is the run path's from here: a failed activate leaves every block skipped
        atomic_store(&in->run_ready, 1);
    }
    OMXC_POST(rc == 0 ? in->handle && in->lv2_active : !in->lv2_active);
    pthread_mutex_unlock(&in->activate_lock);
    return rc;
}

int lv2_instance_keep(const struct lv2_instance *in, double rate, uint32_t min_frames, uint32_t max_frames)
{
    return in && in->lv2_active && in->handle && rate == in->rate && min_frames == in->min_frames
           && max_frames == in->told_max_frames && !in->state_dirty;
}

void lv2_instance_deactivate(struct lv2_instance *in)
{
    if (!in || !in->lv2_active)
        return;
    // LV2 runs only between activate and deactivate: no block starts from here, and one running is waited for
    atomic_store(&in->run_ready, 0);
    while (atomic_load(&in->in_run))
        sched_yield();
    worker_stop(in);
    worker_drain(in);
    ports_home(in);
    if (in->plugin->desc->deactivate)
        omx_abi_g(&in->abi, "deactivate", (const void *)in->plugin->desc->deactivate, OMX_ABI_A(in->handle), 0, 0, 0, 0, 0);
    in->lv2_active = 0;
}

/** The re-engage after a steady bypass (lv2_core.h): worker stopped and drained, LV2 deactivate, rings emptied, activate.
 * PRE: a NULL or inactive instance answers 0, untouched; otherwise no block is under way on the caller's thread.
 * POST: 0 with the instance LV2-active again, its worker running, its rings empty and no input set held (#351); or -1,
 * the worker could not start, and the instance LV2-deactivated. */
int lv2_instance_reset(struct lv2_instance *in)
{
    const struct lv2_core_config *config = lv2_core_config();
    const LV2_Descriptor *d;
    int rc = 0;

    if (!in || !in->lv2_active)
        return 0;
    OMXC_PRE(!in->in_block);
    d = in->plugin->desc;
    // the caller holds the audio role, so no block runs; a state settling on the main thread is waited for
    pthread_mutex_lock(&in->activate_lock);
    atomic_store(&in->run_ready, 0);
    while (atomic_load(&in->in_run))
        sched_yield();
    // deactivate and activate are LV2 instantiation-class calls: no work() may run beside them, so the worker is
    // stopped and joined first, then the queue is drained (nothing that returned SUCCESS is dropped); the rings start
    // empty, as at activate
    worker_stop(in);
    worker_drain(in);
    ports_home(in);
    if (d->deactivate)
        omx_abi_g(&in->abi, "deactivate", (const void *)d->deactivate, OMX_ABI_A(in->handle), 0, 0, 0, 0, 0);
    if (in->ring_mem)
    {
        omx_msgring_init(&in->requests, in->ring_mem, config->worker_ring_bytes);
        omx_msgring_init(&in->responses, in->ring_mem + config->worker_ring_bytes, config->worker_ring_bytes);
    }
    spares_release(in);
    if (d->activate)
        omx_abi_g(&in->abi, "activate", (const void *)d->activate, OMX_ABI_A(in->handle), 0, 0, 0, 0, 0);
    // as at activate: an instance whose worker cannot start is not left active with nothing to answer its requests
    if (worker_start(in) != 0)
    {
        lv2_instance_deactivate(in);
        rc = -1;
    }
    else
        atomic_store(&in->run_ready, 1);
    OMXC_POST(rc != 0 || in->lv2_active);
    pthread_mutex_unlock(&in->activate_lock);
    return rc;
}

void lv2_instance_free(struct lv2_instance *in)
{
    if (!in)
        return;
    instance_drop(in);
    OMXC_POST(!in->handle && !in->lv2_active);
    // the instance's directory goes with it; what a save copied out of it stays
    if (in->dir && in->dir_made)
    {
        nftw(in->dir, dir_entry_remove, 16, FTW_DEPTH | FTW_PHYS);
        nftw(in->saved_dir, dir_empty_remove, 16, FTW_DEPTH | FTW_PHYS);
    }
    free(in->dir);
    free(in->saved_dir);
    pthread_mutex_destroy(&in->dir_lock);
    pthread_mutex_destroy(&in->activate_lock);
    free(in->audio);
    free(in->controls);
    free(in->bound);
    free(in->shown);
    free(in->ran);
    free(in->stated);
    free(in->want);
    free(in->restate);
    free(in->late);
    free(in->kept);
    free(in->kept_value);
    if (in->wake_made)
        sem_destroy(&in->wake);
    free(in->ring_mem);
    free(in->state_text);
    free(in->preset_ready);
    free(in->state_folder);
    free(in->atom_in);
    free(in->atom_out);
    free(in->patch_key);
    free(in->patch_pending);
    free(in->patch_dirty);
    free(in->patch_known);
    free(in->patch_shown);
    free(in->patch_out_flag);
    free(in->patch_out_value);
    spares_free(in);
    free(in->midi[0]);
    free(in->midi[1]);
    free(in->event_bufs);
    free(in->time_buf);
    free(in->notify);
    free(in->atom_in_seq);
    free(in->texts);
    free(in->text_key);
    free(in->text_mem);
    free(in);
}

/** The preset `uri` as lv2_instance_state_take takes a state (lv2_core.h).
 * PRE: none (a NULL `in` or `uri` is refused with -1; a NULL `why` is not written).
 * POST: 0, 1 or -1 as lv2_instance_state_take answers; -1 with `why` hosting.preset.not-found for no such preset, or one
 * whose file gives nothing to apply; the held state is the one before for every -1. */
int lv2_instance_preset_load(struct lv2_instance *in, const char *uri, char why[LV2_CORE_WHY_MAX])
{
    const char *before;
    char *text;
    int rc;

    if (!in || !uri)
    {
        lv2_why_set(why, LV2_CODE_PRESET_NOT_FOUND);
        return -1;
    }
    before = in->state_text;
    text = lv2_plugin_preset_text(in->plugin, uri, &in->map, &in->unmap);
    if (!text)
        lv2_why_set(why, LV2_CODE_PRESET_NOT_FOUND);
    rc = text ? lv2_instance_state_take(in, text, why) : -1;
    free(text);
    OMXC_POST(rc >= -1 && rc <= 1 && (rc != -1 || in->state_text == before));
    return rc;
}

int lv2_instance_preset_ready(struct lv2_instance *in)
{
    char *uri = in ? lv2_plugin_preset_ready(in->plugin, in->preset_ready, &in->map, &in->unmap) : NULL;

    if (in)
    {
        free(in->preset_ready);
        in->preset_ready = uri;
    }
    OMXC_POST(!in || in->preset_ready == uri);
    return uri != NULL;
}

char *lv2_instance_state_save(struct lv2_instance *in)
{
    const char *held;
    float *values;
    char *text;
    uint32_t k;

    if (!in || !in->handle)
        return NULL;
    held = in->state_text;
    // the values as stated: a port may hold the one beside its own for a run (restate_set)
    values = malloc((in->plugin->n_controls ? in->plugin->n_controls : 1u) * sizeof(*values));
    if (!values)
        return NULL;
    for (k = 0; k < in->plugin->n_controls; k++)
        values[k] = lv2_instance_control_get(in, k);
    text = lv2_plugin_state_text(&in->abi, in->plugin, in->handle, values, state_features(in, g_state_folder),
                                 &in->map, &in->unmap, in->dir, in->saved_dir);
    free(values);
    OMXC_POST(in->state_text == held);
    return text;
}

void lv2_instance_bypass_state(struct lv2_instance *in, float value)
{
    OMXC_PRE(in != NULL);
    in->host_bypass = value;
    OMXC_POST(isnan(value) ? isnan(in->host_bypass) : in->host_bypass == value);
}

float lv2_instance_bypass_stated(const struct lv2_instance *in)
{
    float value;

    OMXC_PRE(in != NULL);
    value = in->host_bypass;
    OMXC_POST(isnan(value) == isnan(in->host_bypass));
    return value;
}

int lv2_instance_preset_save(struct lv2_instance *in, const char *dir, const char *file, const char *label)
{
    int rc;

    if (!in || !in->handle || !dir || dir[0] != '/')
        return -1;
    in->map_lost = 0;
    rc = lv2_plugin_preset_save(&in->abi, in->plugin, in->handle, in->controls, &in->host_bypass,
                                mapped_features(in, dir, bundle_abstract_path), &in->map, &in->unmap, dir, file, label);
    // a preset that names a file the bundle does not hold is no preset
    if (in->map_lost)
        rc = -1;
    OMXC_POST(rc == 0 || rc == -1);
    return rc;
}

/* a state holds the plugin's values: no value set before it goes to the handle it is applied to */
static void patch_forget_known(struct lv2_instance *in)
{
    uint32_t j;

    for (j = 0; j < in->plugin->n_patches; j++)
        atomic_store_explicit(&in->patch_known[j], 0, memory_order_relaxed);
}

/** [main] No property value set before a load goes to the plugin after it: what waits for a block is dropped, and a text the
 * host set is not told to a later handle over the state that handle is given. A block copying a text out is waited for.
 * PRE: in != NULL.
 * POST: every numeric property and every text was passed; one set beside this may wait again already. */
static void patch_forget_waiting(struct lv2_instance *in)
{
    uint32_t j, k;

    OMXC_PRE(in != NULL);
    for (j = 0; j < in->plugin->n_patches; j++)
        atomic_store_explicit(&in->patch_dirty[j], 0, memory_order_relaxed);
    for (k = 0; k < in->plugin->n_texts; k++)
    {
        struct text_slot *t = &in->texts[k];
        int full = 1;

        while (!atomic_compare_exchange_weak_explicit(&t->pending_full, &full, 0, memory_order_acquire, memory_order_acquire) && full)
        {
            if (full == 2)
                sched_yield();
            full = 1;
        }
        t->host_have = 0;
    }
    OMXC_POST(j == in->plugin->n_patches && k == in->plugin->n_texts);
}

/* the folder named now held with the state just held: its relative paths resolve against it at every later restore */
static void state_folder_hold(struct lv2_instance *in)
{
    free(in->state_folder);
    in->state_folder = g_state_folder[0] ? strdup(g_state_folder) : NULL;
}

int lv2_instance_state_restore_live(struct lv2_instance *in, const char *text, char why[LV2_CORE_WHY_MAX])
{
    char *copy;
    uint32_t k;
    int rc;

    if (!in || !text || !in->plugin->safe_restore || !in->lv2_active || !in->handle || !in->worker
        || lv2_plugin_state_check(text, &in->map) != 0 || !(copy = strdup(text)))
    {
        lv2_why_set(why, LV2_CODE_STATE_UNREADABLE);
        return -1;
    }
    patch_forget_waiting(in);
    // restore() beside run(), as the plugin declared it may be; it finishes through the worker its features carry
    g_in_restore = in;
    rc = lv2_plugin_state_restore(&in->abi, in->plugin, in->handle, in->controls, &in->host_bypass, text,
                                  state_features(in, g_state_folder), &in->map);
    g_in_restore = NULL;
    if (rc != 0)
    {
        free(copy);
        lv2_why_set(why, LV2_CODE_STATE_UNREADABLE);
        return -1;
    }
    for (k = 0; k < in->plugin->n_controls; k++)
        atomic_store_explicit(&in->shown[k], float_bits(in->controls[k]), memory_order_relaxed);
    late_forget(in);
    restate_mark(in);
    patch_forget_known(in);
    // the state stays held, applied already: a later instantiation (a new rate) applies it again, from the same folder
    free(in->state_text);
    in->state_text = copy;
    state_folder_hold(in);
    in->state_dirty = 0;
    patch_ask_all(in);
    lv2_why_set(why, "");
    // omx-contract: atomic read: the main thread alone writes it, and this is that thread
    OMXC_POST(in->state_text == copy && !in->state_dirty);
    return 0;
}

uint32_t lv2_instance_options_told(const struct lv2_instance *in)
{
    return in ? atomic_load_explicit(&in->options_told, memory_order_relaxed) : 0;
}

int lv2_instance_state_load(struct lv2_instance *in, const char *text, char why[LV2_CORE_WHY_MAX])
{
    char *copy;

    if (!in || !text || lv2_plugin_state_check(text, &in->map) != 0)
    {
        lv2_why_set(why, LV2_CODE_STATE_UNREADABLE);
        return -1;
    }
    copy = strdup(text);
    if (!copy)
    {
        lv2_why_set(why, LV2_CODE_STATE_UNREADABLE);
        return -1;
    }
    patch_forget_waiting(in);
    patch_forget_known(in);
    free(in->state_text);
    in->state_text = copy;
    state_folder_hold(in);
    late_forget(in);
    in->state_dirty = 1;
    lv2_why_set(why, "");
    OMXC_POST(in->state_text == copy && in->state_dirty);
    return 0;
}

/** A state for the plugin, in the least disturbing way it allows (lv2_core.h).
 * PRE: none (a NULL `in` or `text` is refused with -1; a NULL `why` is not written).
 * POST: 0 with the state applied to a running instance, or held for the activate of one that does not run; 1 with it held
 * for an activate a running instance now needs; -1 with `why`, the held state unchanged. */
int lv2_instance_state_take(struct lv2_instance *in, const char *text, char why[LV2_CORE_WHY_MAX])
{
    int rc, waits;

    if (lv2_instance_state_restore_live(in, text, why) == 0)
        return 0;
    if (lv2_instance_state_load(in, text, why) != 0)
        return -1;
    rc = in->lv2_active && state_settle(in) != 0 ? 1 : 0;
    waits = in->state_dirty;
    OMXC_INVARIANT(in->plugin && (!waits || in->state_text));
    OMXC_POST(rc == 1 || !in->lv2_active || !in->state_dirty);
    return rc;
}

int lv2_instance_direct(const struct lv2_instance *in)
{
    return in->plugin->hard_rt && !in->worker;
}

void lv2_instance_port_bind(struct lv2_instance *in, uint32_t port, float *at)
{
    if (in->bound[port] == at)
        return;
    in->bound[port] = at;
    omx_abi_g(&in->abi, "connect_port", (const void *)in->plugin->desc->connect_port, OMX_ABI_A(in->handle), OMX_ABI_A(port),
              OMX_ABI_A(at), 0, 0, 0);
}

const float *lv2_instance_port_bound(const struct lv2_instance *in, uint32_t port)
{
    return in->bound[port];
}

float *lv2_instance_audio_in(struct lv2_instance *in, uint32_t c)
{
    return in->audio + c * (size_t)in->max_frames;
}

float *lv2_instance_audio_out(struct lv2_instance *in, uint32_t c)
{
    return in->audio + (in->at_out + c) * (size_t)in->max_frames;
}

float *lv2_instance_aux_in(struct lv2_instance *in, uint32_t port, uint32_t c)
{
    return in->audio + (in->at_aux_in[port] + c) * (size_t)in->max_frames;
}

float *lv2_instance_aux_out(struct lv2_instance *in, uint32_t port, uint32_t c)
{
    return in->audio + (in->at_aux_out[port] + c) * (size_t)in->max_frames;
}

float *lv2_instance_cv_in(struct lv2_instance *in, uint32_t k)
{
    return in->audio + (in->at_cv_in + k) * (size_t)in->max_frames;
}

float *lv2_instance_cv_out(struct lv2_instance *in, uint32_t k)
{
    return in->audio + (in->at_cv_out + k) * (size_t)in->max_frames;
}

void lv2_instance_control_set(struct lv2_instance *in, uint32_t k, float value)
{
    OMXC_RT_PRE(in != NULL);
    if (k >= in->plugin->n_controls || in->plugin->controls[k].kind != LV2_CONTROL_INPUT)
        return;
    atomic_store_explicit(&in->shown[k], float_bits(value), memory_order_relaxed);
    if (in->plugin->controls[k].props & LV2_PROP_TRIGGER)
        in->controls[k] = value;
    else if (in->state_dirty)
    {
        // a load waits for its activate: the plugin runs on in its old state with this value, and takes it again after
        in->controls[k] = in->want[k] = value;
        atomic_store_explicit(&in->late[k], 1, memory_order_relaxed);
    }
    else if (atomic_exchange_explicit(&in->restate[k], 0, memory_order_acquire) || in->stated[k])
        restate_set(in, k, value);
    else
        in->controls[k] = value;
    // on the audio thread's own fields: a restore beside run() may write the port and its shown copy meanwhile
    OMXC_RT_POST(!in->stated[k] || float_bits(in->want[k]) == float_bits(value));
}

/** [audio] A value a held-out block brought (lv2_core.h): nothing a restore touches is touched here but the shown copy.
 * PRE: in != NULL, and the block under way is held out, or a flush came where lv2_instance_block_enter answered 0.
 * POST: an input control's value waits for the next block that is let in; any other k is a no-op. */
void lv2_instance_control_hold(struct lv2_instance *in, uint32_t k, float value)
{
    OMXC_RT_PRE(in != NULL && !in->in_block);
    if (k >= in->plugin->n_controls || in->plugin->controls[k].kind != LV2_CONTROL_INPUT)
        return;
    atomic_store_explicit(&in->shown[k], float_bits(value), memory_order_relaxed);
    in->kept_value[k] = value;
    atomic_store_explicit(&in->kept[k], 1, memory_order_relaxed);
    in->kept_any = 1;
    OMXC_RT_POST(float_bits(in->kept_value[k]) == float_bits(value));
}

void lv2_instance_control_range(const struct lv2_instance *in, uint32_t k, float *min, float *max, float *def)
{
    assert(in && k < in->plugin->n_controls && min && max && def);
    control_range_at(in->plugin, k, in->scale_rate, min, max, def);
}

double lv2_instance_scale_rate(const struct lv2_instance *in)
{
    assert(in);
    return in->scale_rate;
}

void lv2_core_rate_set(double rate)
{
    g_host_rate = rate > 0.0 && isfinite(rate) ? rate : LV2_CORE_STATED_RATE;
}

float lv2_instance_control_get(const struct lv2_instance *in, uint32_t k)
{
    if (k >= in->plugin->n_controls)
        return 0.0f;
    return bits_float(atomic_load_explicit(&in->shown[k], memory_order_relaxed));
}

/** Property `j` is `value` from the next block on (lv2_core.h).
 * PRE: in != NULL; no block runs beside this but the one that calls it.
 * POST: none (a `j` out of range is not taken). */
void lv2_instance_patch_write(struct lv2_instance *in, uint32_t j, float value)
{
    OMXC_RT_PRE(in != NULL);
    if (j >= in->plugin->n_patches)
        return;
    in->patch_pending[j] = value;
    atomic_store_explicit(&in->patch_dirty[j], 1, memory_order_release);
    atomic_store_explicit(&in->patch_known[j], 1, memory_order_relaxed);
    atomic_store_explicit(&in->patch_shown[j], float_bits(value), memory_order_relaxed);
}

float lv2_instance_patch_get(const struct lv2_instance *in, uint32_t j)
{
    if (j >= in->plugin->n_patches)
        return 0.0f;
    return bits_float(atomic_load_explicit(&in->patch_shown[j], memory_order_relaxed));
}

int lv2_instance_patch_changed(const struct lv2_instance *in, uint32_t j, float *value)
{
    if (j >= in->plugin->n_patches || !in->patch_out_flag[j])
        return 0;
    *value = in->patch_out_value[j];
    return 1;
}

/* whether two transports read the same, every field but the frame, which the object carries at each block */
static int time_same(const struct lv2_time *a, const struct lv2_time *b)
{
    return a->playing == b->playing && a->has == b->has && a->bpm == b->bpm && a->bar == b->bar && a->bar_beat == b->bar_beat
           && a->beat_unit == b->beat_unit && a->beats_per_bar == b->beats_per_bar;
}

/* one time:Position object at frame 0 of the open sequence: 0 when it does not fit */
static int time_object(struct lv2_instance *in, const struct lv2_time *t)
{
    LV2_Atom_Forge *f = &in->time_forge;
    const struct lv2_time_urids *u = &in->time_urid;
    LV2_Atom_Forge_Frame obj;

    if (!lv2_atom_forge_frame_time(f, 0) || !lv2_atom_forge_object(f, &obj, 0, u->position))
        return 0;
    if (!lv2_atom_forge_key(f, u->frame) || !lv2_atom_forge_long(f, t->frame))
        return 0;
    if (!lv2_atom_forge_key(f, u->speed) || !lv2_atom_forge_float(f, t->playing ? 1.0f : 0.0f))
        return 0;
    if ((t->has & LV2_TIME_HAS_BEATS)
        && (!lv2_atom_forge_key(f, u->bar) || !lv2_atom_forge_long(f, t->bar)
            || !lv2_atom_forge_key(f, u->bar_beat) || !lv2_atom_forge_float(f, (float)t->bar_beat)))
        return 0;
    if ((t->has & LV2_TIME_HAS_METER)
        && (!lv2_atom_forge_key(f, u->beat_unit) || !lv2_atom_forge_int(f, (int32_t)t->beat_unit)
            || !lv2_atom_forge_key(f, u->beats_per_bar) || !lv2_atom_forge_float(f, (float)t->beats_per_bar)))
        return 0;
    if ((t->has & LV2_TIME_HAS_BPM) && (!lv2_atom_forge_key(f, u->bpm) || !lv2_atom_forge_float(f, (float)t->bpm)))
        return 0;
    lv2_atom_forge_pop(f, &obj);
    return 1;
}

void lv2_instance_time(struct lv2_instance *in, const struct lv2_time *t)
{
    LV2_Atom_Forge *f = &in->time_forge;
    LV2_Atom_Forge_Frame seq;
    // an object at every block while the transport plays, so the plugin reads the frame and the beat of each block; while
    // stopped only when something changed
    const int forge = t && (!in->time_have || !time_same(t, &in->time_last) || t->playing);

    if (!in->time_buf)
        return;
    in->time_have = t != NULL;
    if (t)
        in->time_last = *t;
    lv2_atom_forge_set_buffer(f, (uint8_t *)in->time_buf, in->time_bytes);
    if (lv2_atom_forge_sequence_head(f, &seq, in->time_urid.frame_time) && (!forge || time_object(in, t)))
    {
        lv2_atom_forge_pop(f, &seq);
    }
    else
    {
        // no room for the object (it never happens at TIME_MIN_BYTES): an empty sequence, never half of an object
        lv2_atom_forge_set_buffer(f, (uint8_t *)in->time_buf, in->time_bytes);
        if (lv2_atom_forge_sequence_head(f, &seq, in->time_urid.frame_time))
            lv2_atom_forge_pop(f, &seq);
    }
    // a MIDI input that takes time:Position too gets the same object, at the head of the block's sequence
    if (in->plugin->midi_time && in->midi[0])
    {
        LV2_ATOM_SEQUENCE_FOREACH(in->time_buf, ev)
            if (sequence_append((LV2_Atom_Sequence *)in->midi[0], in->midi_bytes - (uint32_t)sizeof(LV2_Atom), ev->time.frames,
                                ev->body.type, (const uint8_t *)LV2_ATOM_BODY_CONST(&ev->body), ev->body.size) != 0)
                omx_hosted_count(&in->midi_in_dropped, 1);
    }
}

/** [audio] A block, or a flush, wants the plugin (lv2_core.h). No lock on the audio thread (#63): the block says it runs,
 * then reads whether it may; the control thread waits for in_run to clear.
 * PRE: in != NULL, and no block is under way.
 * POST: 1 with the plugin the caller's until lv2_instance_block_leave, every value held-out blocks brought stated; or 0,
 * and the caller calls nothing of the plugin. */
int lv2_instance_block_enter(struct lv2_instance *in)
{
    uint32_t k;

    OMXC_RT_PRE(in != NULL && !in->in_block);
    atomic_store(&in->in_run, 1);
    if (!atomic_load(&in->run_ready))
    {
        atomic_store(&in->in_run, 0);
        return 0;
    }
    in->in_block = 1;
    for (k = 0; in->kept_any && k < in->plugin->n_controls; k++)
        if (atomic_exchange_explicit(&in->kept[k], 0, memory_order_relaxed))
            lv2_instance_control_set(in, k, in->kept_value[k]);
    in->kept_any = 0;
    OMXC_RT_POST(in->in_block && atomic_load(&in->in_run));
    return 1;
}

/** [audio] The block is done with the plugin (lv2_core.h).
 * PRE: lv2_instance_block_enter answered 1 and this is the first leave since.
 * POST: a control thread that waits has the instance; the caller calls nothing of the plugin until it enters again. */
void lv2_instance_block_leave(struct lv2_instance *in)
{
    OMXC_RT_PRE(in != NULL && in->in_block && atomic_load(&in->in_run));
    in->in_block = 0;
    OMXC_RT_POST(!in->in_block);
    // last: from here an activate or a state waiting on in_run has the instance
    atomic_store(&in->in_run, 0);
}

/** [audio] The block's first half (lv2_core.h): the worker's answers, then every buffer offered as LV2 states it.
 * PRE: in != NULL, the audio role.
 * POST: the plugin may run; or run_skipped, the block outside lv2_instance_block_enter came beside an activate or a
 * state's settling and is skipped whole, run_end included. */
void lv2_instance_run_begin(struct lv2_instance *in)
{
    const struct lv2_plugin *p;
    uint32_t k;

    OMXC_RT_PRE(in != NULL);
    p = in->plugin;
    if (!in->in_block)
        atomic_store(&in->in_run, 1);
    if (!in->in_block && !atomic_load(&in->run_ready))
    {
        in->run_skipped = 1;
        atomic_store(&in->in_run, 0);
        return;
    }
    in->run_skipped = 0;
    worker_deliver(in);
    memset(in->patch_out_flag, 0, p->n_patches);
    // the output is offered with its capacity: the plugin reads that, clears the sequence and appends to it; an event
    // buffer, or an llext:MidiPort's, is offered empty, its capacity in its header
    if (in->midi[1] && p->midi_out_ll)
        ll_reset((LV2_MIDI *)in->midi[1], in->midi_bytes);
    else if (in->midi[1] && p->midi_out_event)
        event_reset((LV2_Event_Buffer *)in->midi[1], in->midi_bytes);
    else if (in->midi[1])
        sequence_offer((LV2_Atom_Sequence *)in->midi[1], in->urid_sequence, in->midi_bytes - (uint32_t)sizeof(LV2_Atom));
    // the event ports after the first, inputs and outputs: an empty buffer at every block, whatever the plugin left
    for (k = 0; k < p->n_event_in + p->n_event_out; k++)
        event_reset((LV2_Event_Buffer *)(in->event_bufs + k * (size_t)in->event_stride), in->midi_bytes);
    for (k = 0; k < p->n_notify; k++)
        sequence_offer((LV2_Atom_Sequence *)(in->notify + k * (size_t)in->notify_bytes), in->urid_sequence,
                       in->notify_bytes - (uint32_t)sizeof(LV2_Atom));
    // an input the adapter sends nothing to is an empty sequence at every block, whatever the plugin left in it
    for (k = 0; k < p->n_atom_in; k++)
        sequence_clear((LV2_Atom_Sequence *)(in->atom_in_seq + k * (size_t)in->atom_in_bytes), in->urid_sequence);
    OMXC_RT_POST(!in->run_skipped && atomic_load(&in->in_run));
}

/** [audio] The block's second half (lv2_core.h): patch inputs forged, run, end_run, the outputs read.
 * PRE: none (a NULL `in`, or a block lv2_instance_run_begin skipped, is a no-op).
 * POST: the plugin ran `n` frames; when that run pushed worker requests, the inputs it read are held until the worker
 * has serviced them and the next block's inputs are written elsewhere (#351); a run that had frames is what the next stated value is
 * compared with; in_run is clear, or lv2_instance_block_leave clears it. */
void lv2_instance_run_end(struct lv2_instance *in, uint32_t n)
{
    const struct lv2_plugin *p;
    uint32_t k, before;

    if (!in || in->run_skipped)
        return;
    p = in->plugin;
    patch_forge_inputs(in);
    if (p->patch_in_shared)
        patch_splice_into_midi(in);
    if (in->atom_out)
    {
        put32(in->atom_out, in->atom_cap - 8u);
        put32(in->atom_out + 4, in->urids.sequence);
        put32(in->atom_out + 8, in->urids.time_frame);
        put32(in->atom_out + 12, 0);
    }
    before = in->ring_mem ? atomic_load_explicit(&in->requests.head, memory_order_relaxed) : 0u;
    omx_abi_g(&in->abi, "run", (const void *)p->desc->run, OMX_ABI_A(in->handle), OMX_ABI_A(n), 0, 0, 0, 0);
    omx_abi_guard_block(&in->abi);
    if (in->worker && in->worker->end_run)
        omx_abi_g(&in->abi, "end_run", (const void *)in->worker->end_run, OMX_ABI_A(in->handle), 0, 0, 0, 0, 0);
    // the inputs this run read stay as they are while a request it pushed may point into them (the note at the top)
    if (in->worker)
        inputs_hold(in, before);
    patch_read_outputs(in);
    omx_denormals_off();
    // the input's messages were this run's: the next block starts empty
    if (in->midi[0] && p->midi_in_ll)
        ll_reset((LV2_MIDI *)in->midi[0], in->midi_bytes);
    else if (in->midi[0] && p->midi_in_event)
        event_reset((LV2_Event_Buffer *)in->midi[0], in->midi_bytes);
    else if (in->midi[0])
        sequence_clear((LV2_Atom_Sequence *)in->midi[0], in->urid_sequence);
    if (p->latency_port >= 0)
    {
        const float v = in->latency_port;

        if (isfinite(v) && v >= 0.0f && v < 16777216.0f)       // 2^24: exact in a float
            atomic_store_explicit(&in->latency_frames, (uint32_t)lrintf(v), memory_order_relaxed);
    }
    for (k = 0; k < p->n_controls; k++)
        if (p->controls[k].kind == LV2_CONTROL_OUTPUT)
            atomic_store_explicit(&in->shown[k], float_bits(in->controls[k]), memory_order_relaxed);
    // a run of no frames may have read no port: only one that had frames took what they hold
    if (n > 0)
    {
        for (k = 0; k < p->n_controls; k++)
        {
            in->ran[k] = in->controls[k];
            if (in->stated[k])
                in->controls[k] = in->want[k];
            in->stated[k] = 0;
        }
        in->ran_known = 1;
    }
    // before the store: from there an activate waiting on in_run has the instance
    OMXC_RT_POST(atomic_load(&in->in_run) && (n == 0 || in->ran_known));
    if (!in->in_block)
        atomic_store(&in->in_run, 0);
}

void lv2_instance_run(struct lv2_instance *in, uint32_t n)
{
    lv2_instance_run_begin(in);
    lv2_instance_run_end(in, n);
}

int lv2_instance_midi_in_add(struct lv2_instance *in, uint32_t frame, const uint8_t *data, uint32_t size)
{
    int rc;

    if (!in || !in->midi[0] || size == 0)
        return -1;
    if (in->plugin->midi_in_ll)
        rc = ll_append((LV2_MIDI *)in->midi[0], in->midi_bytes, frame, data, size);
    else if (in->plugin->midi_in_event)
        rc = event_append((LV2_Event_Buffer *)in->midi[0], in->midi_bytes, frame, (uint16_t)in->urid_midi, data, size);
    else
        rc = sequence_append((LV2_Atom_Sequence *)in->midi[0], in->midi_bytes - (uint32_t)sizeof(LV2_Atom), frame,
                             in->urid_midi, data, size);
    if (rc != 0)
    {
        omx_hosted_count(&in->midi_in_dropped, 1);
        return -1;
    }
    return 0;
}

/* how the walk reads the output the plugin wrote: nothing (0), an atom sequence, an ev:EventPort buffer, an llext:MidiPort */
enum { MIDI_OUT_NONE, MIDI_OUT_SEQUENCE, MIDI_OUT_EVENT, MIDI_OUT_LL };

void lv2_instance_midi_out_begin(const struct lv2_instance *in, struct lv2_midi_out *c)
{
    const uint32_t capacity = in && in->midi[1] ? in->midi_bytes - (uint32_t)sizeof(LV2_Atom) : 0;

    c->in = in;
    c->limit = 0;
    c->off = 0;
    c->k = 0;
    c->kind = MIDI_OUT_NONE;
    if (!capacity)
        return;
    if (in->plugin->midi_out_ll)
    {
        // an llext:MidiPort output's messages: read only inside the buffer the plugin was given, from the data the host
        // handed it, up to its event count and its size, each event's size inside what is left, each stamp a frame
        const LV2_MIDI *buf = (const LV2_MIDI *)in->midi[1];

        if (buf->data != LL_DATA(buf))
            return;
        c->limit = buf->size < in->midi_bytes ? buf->size : in->midi_bytes;
        c->kind = MIDI_OUT_LL;
        return;
    }
    if (in->plugin->midi_out_event)
    {
        // each midi:MidiEvent of the event buffer the plugin wrote. The plugin's size and count are read and bounded by
        // the buffer it was given: an event past it, or past the count, is not read, and a buffer whose data the plugin
        // moved, or whose stamps are not frames, is not read at all
        LV2_Event_Buffer *buf = (LV2_Event_Buffer *)in->midi[1];
        LV2_Event_Iterator it;

        if (buf->data != EVENT_DATA(buf) || buf->stamp_type != LV2_EVENT_AUDIO_STAMP || !lv2_event_begin(&it, buf))
            return;
        c->limit = buf->size < in->midi_bytes ? buf->size : in->midi_bytes;
        c->off = it.offset;
        c->kind = MIDI_OUT_EVENT;
        return;
    }
    {
        const LV2_Atom_Sequence *seq = (const LV2_Atom_Sequence *)in->midi[1];

        if (seq->body.unit != 0)
            return;
        // the plugin's own size is read, and bounded by the buffer it was given: an event past it is not read
        c->limit = seq->atom.size < capacity ? seq->atom.size : capacity;
        c->off = (uint32_t)sizeof(LV2_Atom_Sequence_Body);
        c->kind = MIDI_OUT_SEQUENCE;
    }
}

int lv2_instance_midi_out_next(struct lv2_midi_out *c, struct lv2_midi_out_event *e)
{
    const struct lv2_instance *in = c->in;

    if (c->kind == MIDI_OUT_SEQUENCE)
    {
        const LV2_Atom_Sequence *seq = (const LV2_Atom_Sequence *)in->midi[1];

        while (c->off + sizeof(LV2_Atom_Event) <= c->limit)
        {
            const LV2_Atom_Event *ev = (const LV2_Atom_Event *)((const uint8_t *)&seq->body + c->off);

            if (ev->body.size > c->limit - c->off - sizeof(LV2_Atom_Event))
                break;
            c->off += (uint32_t)sizeof(LV2_Atom_Event) + lv2_atom_pad_size(ev->body.size);
            if (ev->body.type == in->urid_midi)
            {
                e->frame = ev->time.frames;
                e->data = LV2_ATOM_BODY_CONST(&ev->body);
                e->size = ev->body.size;
                return 1;
            }
        }
    }
    else if (c->kind == MIDI_OUT_EVENT)
    {
        LV2_Event_Buffer *buf = (LV2_Event_Buffer *)in->midi[1];
        LV2_Event_Iterator it = { buf, c->off };

        while (c->k < buf->event_count && lv2_event_is_valid(&it) && it.offset + sizeof(LV2_Event) <= c->limit)
        {
            uint8_t *data;
            const LV2_Event *ev = lv2_event_get(&it, &data);

            if (ev->size > c->limit - it.offset - sizeof(LV2_Event) || ev->size > EVENT_SIZE_MAX)
                break;
            lv2_event_increment(&it);
            c->off = it.offset;
            c->k++;
            if (ev->type == in->urid_midi)
            {
                e->frame = (int64_t)ev->frames;
                e->data = data;
                e->size = ev->size;
                return 1;
            }
        }
    }
    else if (c->kind == MIDI_OUT_LL)
    {
        const LV2_MIDI *buf = (const LV2_MIDI *)in->midi[1];

        while (c->k < buf->event_count && c->off + LL_EVENT_HEAD <= c->limit)
        {
            const uint8_t *at = LL_DATA(buf) + c->off;
            double stamp;
            size_t size;

            memcpy(&stamp, at, sizeof(stamp));
            memcpy(&size, at + sizeof(stamp), sizeof(size));
            if (size == 0 || size > c->limit - c->off - LL_EVENT_HEAD)      // no message is empty: stale zeros end the walk
                break;
            c->off += LL_EVENT_HEAD + (uint32_t)size;
            c->k++;
            if (isfinite(stamp) && stamp >= 0.0 && stamp < 16777216.0)       // 2^24: a frame, exact in a float
            {
                e->frame = (int64_t)stamp;
                e->data = at + LL_EVENT_HEAD;
                e->size = (uint32_t)size;
                return 1;
            }
        }
    }
    c->kind = MIDI_OUT_NONE;
    return 0;
}

uint32_t lv2_instance_latency(const struct lv2_instance *in)
{
    return atomic_load_explicit(&in->latency_frames, memory_order_relaxed);
}

/** [thread-safe] The counters (lv2_core.h).
 * PRE: none (a NULL `in` or `out` is a no-op).
 * POST: `out` holds each counter as last stored, inputs_overwritten (#351) among them. */
void lv2_instance_counters(const struct lv2_instance *in, struct lv2_counters *out)
{
    if (!in || !out)
        return;
    out->schedule_refused = atomic_load_explicit(&in->schedule_refused, memory_order_relaxed);
    out->responses_refused = atomic_load_explicit(&in->responses_refused, memory_order_relaxed);
    out->respond_strikes = atomic_load_explicit(&in->respond_strikes, memory_order_relaxed);
    out->map_on_audio = atomic_load_explicit(&in->map_on_audio, memory_order_relaxed);
    out->schedule_off_audio = atomic_load_explicit(&in->schedule_off_audio, memory_order_relaxed);
    out->log_on_audio = atomic_load_explicit(&in->log_on_audio, memory_order_relaxed);
    out->patch_dropped = atomic_load_explicit(&in->patch_dropped, memory_order_relaxed);
    out->midi_in_dropped = atomic_load_explicit(&in->midi_in_dropped, memory_order_relaxed);
    out->make_path_refused = atomic_load_explicit(&in->make_path_refused, memory_order_relaxed);
    out->inputs_overwritten = atomic_load_explicit(&in->inputs_overwritten, memory_order_relaxed);
}

void lv2_instance_set_role(struct lv2_instance *in, lv2_audio_role_fn is_audio, void *ctx)
{
    atomic_store_explicit(&in->role_ctx, ctx, memory_order_relaxed);
    atomic_store_explicit(&in->is_audio, is_audio, memory_order_release);
}

void lv2_instance_worker_quiesce(struct lv2_instance *in)
{
    const struct timespec poll = { 0, (long)QUIESCE_POLL_US * 1000L };

    // the worker pops a request only after its work() returned and responded: an empty ring is a serviced one
    while (in && in->worker_running && omx_msgring_used(&in->requests) != 0)
        nanosleep(&poll, NULL);
}

/* what a settle waits for: a block has taken every property the host wrote, a block has asked the plugin for its
 * properties, that block is over, the worker has done the requests up to a mark, the plugin has been given the answers up
 * to a mark */
enum settle_step { SETTLE_TAKEN, SETTLE_ASKED, SETTLE_BLOCK_OVER, SETTLE_WORKED, SETTLE_ANSWERED };

/** [main] Whether `step` of a settle is over; `mark` is the ring position the last two are measured by.
 * PRE: in != NULL.
 * POST: 0 or 1; nothing is changed. */
static int settle_over(const struct lv2_instance *in, enum settle_step step, uint32_t mark)
{
    uint32_t j;
    int over = 1;

    OMXC_PRE(in != NULL);
    switch (step)
    {
    case SETTLE_TAKEN:
        for (j = 0; over && j < in->plugin->n_patches; j++)
            over = !atomic_load_explicit(&in->patch_dirty[j], memory_order_acquire);
        for (j = 0; over && j < in->plugin->n_texts; j++)
            over = !atomic_load_explicit(&in->texts[j].pending_full, memory_order_acquire);
        break;
    case SETTLE_ASKED:
        over = !atomic_load_explicit(&in->text_get_pending, memory_order_acquire);
        break;
    case SETTLE_BLOCK_OVER:
        over = !atomic_load(&in->in_run);
        break;
    case SETTLE_WORKED:
        over = (int32_t)(atomic_load_explicit(&in->requests.tail, memory_order_acquire) - mark) >= 0;
        break;
    case SETTLE_ANSWERED:
        over = (int32_t)(atomic_load_explicit(&in->responses.tail, memory_order_acquire) - mark) >= 0;
        break;
    }
    OMXC_POST(over == 0 || over == 1);
    return over;
}

/** Microseconds on the clock that never steps.
 * PRE: none.
 * POST: none (a count that only grows). */
static uint64_t monotonic_us(void)
{
    struct timespec t;

    clock_gettime(CLOCK_MONOTONIC, &t);
    return (uint64_t)t.tv_sec * 1000000u + (uint64_t)t.tv_nsec / 1000u;
}

/** [main] `step` of a settle waited for until `until` on monotonic_us; one that is over already costs no wait.
 * PRE: in != NULL.
 * POST: 0 when it is over, -1 when it was not at `until`. */
static int settle_wait(const struct lv2_instance *in, enum settle_step step, uint32_t mark, uint64_t until)
{
    const struct timespec poll = { 0, (long)SETTLE_POLL_US * 1000L };
    int over;

    OMXC_PRE(in != NULL);
    while (!(over = settle_over(in, step, mark)) && monotonic_us() < until)
        nanosleep(&poll, NULL);
    OMXC_POST(over || monotonic_us() >= until);
    return over ? 0 : -1;
}

/** Until when, on monotonic_us, a step that needs a block waits: `blocks_us` from now, never past `until`.
 * PRE: none.
 * POST: at most `until`. */
static uint64_t settle_block_until(uint64_t until, uint64_t blocks_us)
{
    const uint64_t t = monotonic_us() + blocks_us;
    const uint64_t ret = t < until ? t : until;

    OMXC_POST(ret <= until);
    return ret;
}

/** How long a step that needs a block may take: SETTLE_BLOCKS of the longest and SETTLE_BLOCK_US.
 * PRE: in != NULL and its rate is not 0.
 * POST: at least SETTLE_BLOCK_US. */
static uint64_t settle_blocks_us(const struct lv2_instance *in)
{
    const double rate = in ? in->rate : 0.0;
    uint64_t us;

    OMXC_PRE(rate > 0.0);
    us = SETTLE_BLOCK_US + (uint64_t)(SETTLE_BLOCKS * 1e6 * in->max_frames / rate);
    OMXC_POST(us >= SETTLE_BLOCK_US);
    return us;
}

/** The properties of a load waited for (lv2_core.h).
 * PRE: in != NULL.
 * POST: no later reader waits for this load. */
void lv2_instance_restored_wait(struct lv2_instance *in)
{
    uint64_t until;

    OMXC_PRE(in != NULL);
    if (in->restored_unread && in->lv2_active)
    {
        until = monotonic_us() + settle_blocks_us(in);
        if (settle_wait(in, SETTLE_ASKED, 0, until) == 0)
            settle_wait(in, SETTLE_BLOCK_OVER, 0, until);
        in->restored_unread = 0;
    }
    OMXC_POST(!in->restored_unread || !in->lv2_active);
}

/** The host's writes waited for (lv2_core.h).
 * PRE: none (NULL is a no-op).
 * POST: 0 or -1, as lv2_core.h has them. */
int lv2_instance_settle(struct lv2_instance *in, uint32_t timeout_us)
{
    const uint64_t until = monotonic_us() + timeout_us;
    uint64_t blocks;
    uint32_t round;
    int ret;

    if (!in || !in->lv2_active)
        return 0;
    blocks = settle_blocks_us(in);
    ret = settle_wait(in, SETTLE_TAKEN, 0, settle_block_until(until, blocks));
    if (ret == 0)
        ret = settle_wait(in, SETTLE_BLOCK_OVER, 0, settle_block_until(until, blocks));
    // a block's work is on the request ring once that block is over, and its answer on the other once the request is off
    // the first: marks, not empty rings, so a plugin that streams through its worker holds nobody up
    for (round = 0; ret == 0 && in->worker_running && round < SETTLE_ROUNDS; round++)
    {
        const int answers = in->worker->work_response != NULL;

        if (omx_msgring_used(&in->requests) == 0 && (!answers || omx_msgring_used(&in->responses) == 0))
            break;
        ret = settle_wait(in, SETTLE_WORKED, atomic_load_explicit(&in->requests.head, memory_order_acquire), until);
        if (ret == 0 && answers)
            ret = settle_wait(in, SETTLE_ANSWERED, atomic_load_explicit(&in->responses.head, memory_order_acquire),
                              settle_block_until(until, blocks));
        if (ret == 0)
            ret = settle_wait(in, SETTLE_BLOCK_OVER, 0, settle_block_until(until, blocks));
    }
    OMXC_POST(ret == 0 || ret == -1);
    return ret;
}

int lv2_instance_has_worker(const struct lv2_instance *in)
{
    return in && in->worker_running;
}

const char *lv2_instance_make_path_why(const struct lv2_instance *in)
{
    const int why = in ? atomic_load_explicit(&in->make_path_why, memory_order_relaxed) : MP_NONE;

    return why > MP_NONE && why <= MP_UNMAKEABLE ? MP_CODE[why] : "";
}

const char *lv2_instance_saved_dir(const struct lv2_instance *in)
{
    return in && in->saved_dir ? in->saved_dir : "";
}

int lv2_saved_drop(const char *saved_dir, char why[LV2_CORE_WHY_MAX])
{
    const struct lv2_core_config *config = lv2_core_config();
    const char *root = config ? config->state_root : NULL;
    const size_t rn = root ? strlen(root) : 0;
    const char *name;
    struct stat st;
    size_t nn;

    // <root>/lv2-<digits>-<digits>.saved, a real directory, and nothing else
    if (!root || !saved_dir || strncmp(saved_dir, root, rn) != 0 || saved_dir[rn] != '/')
        goto refused;
    name = saved_dir + rn + 1u;
    nn = strlen(name);
    if (strchr(name, '/') || strncmp(name, "lv2-", 4) != 0 || nn < 4u + 9u || strcmp(name + nn - 6u, ".saved") != 0
        || strspn(name + 4, "0123456789-") != nn - 4u - 6u)
        goto refused;
    if (lstat(saved_dir, &st) != 0 || !S_ISDIR(st.st_mode))
        goto refused;
    nftw(saved_dir, dir_entry_remove, 16, FTW_DEPTH | FTW_PHYS);
    lv2_why_set(why, "");
    return 0;
refused:
    lv2_why_set(why, LV2_CODE_NOT_A_COPY);
    return -1;
}

uint32_t lv2_plugin_text_limit(const struct lv2_plugin *p)
{
    uint32_t cap, room, limit;

    if (!p || p->patch_in < 0)
        return 0;
    cap = patch_cap(p);
    // the sequence's header and one text event around the value and its NUL
    room = cap > SEQ_HEADER_BYTES + TEXT_EVENT_BYTES ? cap - SEQ_HEADER_BYTES - TEXT_EVENT_BYTES : 0;
    if (room > LV2_CORE_TEXT_MAX)
        room = LV2_CORE_TEXT_MAX;
    limit = room ? room - 1u : 0;
    OMXC_POST(!p->n_texts || limit == LV2_CORE_TEXT_MAX - 1u);
    return limit;
}

int lv2_instance_text_set(struct lv2_instance *in, uint32_t j, const char *value, char why[LV2_CORE_WHY_MAX])
{
    struct text_slot *t;
    size_t len;

    if (!in || !value || j >= in->plugin->n_texts)
    {
        lv2_why_set(why, LV2_CODE_PATCH_NOT_WRITABLE);
        return -1;
    }
    t = &in->texts[j];
    len = strlen(value);
    if (len > lv2_plugin_text_limit(in->plugin))
    {
        lv2_why_set(why, LV2_CODE_PATCH_TOO_LARGE);
        return -1;
    }
    // while active, the audio thread owns a full slot until its block takes it; inactive, nothing runs a block
    if (in->lv2_active && atomic_load_explicit(&t->pending_full, memory_order_acquire))
    {
        lv2_why_set(why, LV2_CODE_PATCH_BUSY);
        return -1;
    }
    memcpy(t->pending, value, len + 1u);
    t->pending_len = (uint32_t)len;
    memcpy(t->host, value, len + 1u);
    t->host_len = (uint32_t)len;
    t->host_have = 1;
    atomic_store_explicit(&t->pending_full, 1, memory_order_release);
    lv2_why_set(why, "");
    return 0;
}

uint32_t lv2_instance_text_ask(struct lv2_instance *in, uint32_t j)
{
    if (!in || j >= in->plugin->n_texts)
        return 0;
    atomic_store_explicit(&in->texts[j].ask, 1, memory_order_release);
    return atomic_load_explicit(&in->texts[j].out_seq, memory_order_acquire);
}

uint32_t lv2_instance_text_reports(const struct lv2_instance *in, uint32_t j)
{
    return in && j < in->plugin->n_texts ? atomic_load_explicit(&in->texts[j].out_seq, memory_order_acquire) : 0;
}

uint32_t lv2_instance_text_get(const struct lv2_instance *in, uint32_t j, char *buf, uint32_t size)
{
    const struct text_slot *t;
    uint32_t s1, s2 = 0, len;

    if (!in || j >= in->plugin->n_texts)
    {
        if (buf && size)
            buf[0] = '\0';
        return 0;
    }
    t = &in->texts[j];
    if (atomic_load_explicit(&t->out_seq, memory_order_acquire) == 0)
    {
        // the plugin never reported one: the host's last write, else empty
        len = t->host_have ? t->host_len : 0;
        if (buf && size)
        {
            const uint32_t n = len < size - 1u ? len : size - 1u;

            memcpy(buf, t->host, n);
            buf[n] = '\0';
        }
        return len;
    }
    do
    {
        s1 = atomic_load_explicit(&t->out_seq, memory_order_acquire);
        if (s1 & 1u)
            continue;
        len = t->out_len;
        if (len >= LV2_CORE_TEXT_MAX)
            len = LV2_CORE_TEXT_MAX - 1u;       // only a torn read could say so; the count below retries it
        if (buf && size)
        {
            const uint32_t n = len < size - 1u ? len : size - 1u;

            memcpy(buf, t->out, n);
            buf[n] = '\0';
        }
        atomic_thread_fence(memory_order_acquire);
        s2 = atomic_load_explicit(&t->out_seq, memory_order_relaxed);
    } while ((s1 & 1u) || s1 != s2);
    return len;
}

LV2_RESTORE_WARNINGS

int lv2_instance_abi_clobber(const struct lv2_instance *in, struct omx_abi_clobber *out)
{
    return in && out ? omx_abi_guard_first(&in->abi, out) : 0;
}
