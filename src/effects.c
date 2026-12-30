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


/*
************************************************************************************************************************
*           INCLUDE FILES
************************************************************************************************************************
*/

#include <assert.h>
#include <ctype.h>
#include <fcntl.h>
#include <spawn.h>
#include <sys/wait.h>
#include <poll.h>
#include <signal.h>
#include <errno.h>
#include <float.h>
#include <limits.h>
#include <math.h>
#include <pthread.h>
#include <stdint.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <sys/stat.h>
#include <time.h>
#include <unistd.h>
#include <jack/jack.h>
#include <jack/metadata.h>
#include <jack/session.h>
#include <jack/uuid.h>
#include <jack/midiport.h>
#include <jack/thread.h>
#include <clap/ext/draft/gain-adjustment-metering.h>
#include <clap/factory/preset-discovery.h>

#include "effects.h"
#include "live_list.h"
#include "rack_order.h"
#include <omx-clap/host.h>
#include <omx-clap/chain.h>
#include <omx-clap/meters.h>
#include "meter_reader.h"
#include "cycle_gate.h"
#include <omx-clap/hosted_stage_limits.h>
#include "state_root.h"
#include "host_transport.h"
#include "host_verbs.h"
#include "layout_pin.h"
#include <omx-clap/vocabulary.h>
#include <plugin-hostd-protocol/vocabulary.h>
#include "lv2_locate.h"
#include "ump_input.h"
#include "window.h"
#include "xrun_report.h"
#include "wait_ready.h"
#include "slot_table.h"
#include <omx-clap/msgring.h>
#include "preset_file.h"
#include <omx-clap/lv2.h>
#include <omx-contract/check.h>
#include <plugin-hostd-protocol/dispatch.h>
/* a remote page on the wire has the protocol's slots, and a CLAP page has as many */
_Static_assert(HOST_REMOTE_PAGE_SLOTS == CLAP_REMOTE_CONTROLS_COUNT, "a remote page has CLAP's slots");
#include <plugin-hostd-protocol/numbers.h>
#include <plugin-hostd-protocol/socket.h>
#include <plugin-hostd-protocol/surface.h>
#include <plugin-hostd-protocol/utils.h>


/*
************************************************************************************************************************
*           LOCAL DEFINES
************************************************************************************************************************
*/

#define REMOVE_ALL              (-1)
#define URI_SCHEME              "clap:"
#define LV2_URI_SCHEME          "lv2:"
#define BYPASS_PORT_SYMBOL      ":bypass"
/* the JACK names of the note ports of a plugin whose format names none (note_port_name) */
#define MIDI_PORT_NAME          "midi_in"
#define MIDI_OUT_PORT_NAME      "midi_out"
/* the bytes of the ring the note verbs fill for the audio thread: 512 messages of up to three bytes, a header each */
#define NOTE_RING_BYTES         4096u
/* THE NOTE TRACE (#322, the engine instrument hosting stage 2): with OMX_CLAP_NOTE_TRACE naming a file, every
 * event a plugin with a note input is handed (a note, a note expression, a MIDI or MIDI 2.0 message) is copied by the
 * audio thread into the instance's own ring, NOTE_TRACE_RING_BYTES of it, and written to the file by the control thread's
 * tick, one line each: what a proof reads to know which note id an expression reached. A full ring counts the record
 * (note_trace_dropped) and never waits. Off when the variable is unset: no ring, no copy, no file. */
#define NOTE_TRACE_ENV          "OMX_CLAP_NOTE_TRACE"
#define NOTE_TRACE_RING_BYTES   65536u
// the note output events one take reads off the library's ring on the audio thread
#define NOTES_OUT_CHUNK         64u
#define STATE_FILE_SUFFIX       ".clapstate"
#define INSTANCE_IS_VALID(id)   ((id) >= 0 && (unsigned)(id) < MAX_INSTANCES)
#define REQUESTED_CLIENT_NAME_BUF_SIZE  256

// a write waits for the next cycle this long before the control thread delivers it itself
#define QUEUE_SETTLE_US         50000
/* how long a state_save or preset_save waits in all for files its plugins still load: four fifths of plugin-hostd's rpc
 * timeout, the time a worker has to answer before the daemon kills it with every instance it holds */
#define SAVE_SETTLE_MS          (PHD_DEFAULT_RPC_TIMEOUT_MS * 8 / 10)
#define RELAYOUT_UNCHANGED_MAX  8       // relayouts in a row with the main layout unchanged before the reports go unanswered

// the chains plugin-hostd's chain line declares, each run in its head's JACK client (#104, docs/chain.md); plugin-hostd
// gives every chain a worker of its own, so a host runs one, and holds this many
#define CHAINS_MAX              64

// what a chain with a port for each member (chain_ports) owes its next tick: its links moved; its latencies are to be
// asked again
#define RACK_LINKS              1u
#define RACK_LATENCY            2u
// the cycles after a link in the graph before such a chain reads links and latencies: a link is taken at the next cycle,
// and a client that asks jackd for either before that sleeps 1.1 cycles in the call (rack_settle_ms)
#define RACK_SETTLE_CYCLES      2u
// the cycles what such a chain owes waits at most, while a graph whose links never rest keeps telling of new ones
#define RACK_SETTLE_MOST_CYCLES 20u
_Static_assert(OMX_CLAP_CHAIN_MEMBERS_MAX <= RACK_ORDER_MAX, "a member of such a chain is one bit of rack_order's word");

// a chain line's refusal of one member, by name (member_fits), on stderr
#define CHAIN_WHY_MAX           128

// the output the gain adjustment of clap.gain-adjustment-metering answers to
#define GAIN_ADJUSTMENT_SYMBOL  "gain_adjustment_metering"
#define METER_CHANNELS_MAX      64
#define OUTPUT_SYMBOL_SIZE      (CLAP_NAME_SIZE + 16)

// the LV2 adapter's numbers: its worker's poll and ring are the hosted stage's declared ones (data/hosting.json), the
// same the console's in-process adapter is handed; the smallest atom buffer (0: the adapter's own); the latency hold
#define LV2_ATOM_BUFFER_BYTES   0u


/*
************************************************************************************************************************
*           LOCAL DATA TYPES
************************************************************************************************************************
*/

/* one value a plugin reports, answered to by its symbol: a channel of a clap.meters/1 meter, or the gain adjustment of
 * clap.gain-adjustment-metering/0 */
typedef struct OUTPUT_T {
    char symbol[OUTPUT_SYMBOL_SIZE];
    char name[CLAP_NAME_SIZE];  // the meter's, for a refusal to name
    int gain_adjustment;        // the standard value, not a meter
    int param;                  // a read-only parameter, an LV2 output control port: `meter` is its id
    clap_id meter;
    uint32_t channel;
    uint32_t channels;          // the meter's: what get_values fills
    uint32_t capacity;          // what a read asks get_values for: the channels, and the clip word after them
    int monitored;
    int notified;               // a value went out since monitor_output
    float value;                // the last value that went out
    meter_tap_t tap;            // what the reader keeps of the value between two reads (meter_reader.h)
} output_t;

/* an LV2 plugin's control port, as param_set, param_get and monitor_output name it: its lv2:symbol, its CLAP id (the port
 * index), its flags, and, for the plugin's own bypass, the value that keeps it processing */
typedef struct LV2_PARAM_T {
    const char *symbol;         // the adapter's, alive as long as the plugin
    clap_id id;
    uint32_t flags;
    double hold;
} lv2_param_t;

struct CHAIN_T;

/** A row's value as the controllers know it: what the plugin held when the table was made, then what the last line or
 * the last param_set said. NaN is a value they were never told. */
typedef struct PARAM_TOLD_T {
    clap_id id;                             ///< the row's parameter
    double value;                           ///< the value as they know it
} param_told_t;

/** An instance: its client, its plugin and what the host keeps for it.
 * @invariant `told-rows`: a table with no row has no memory, one with rows has it. */
typedef struct EFFECT_T {
    int instance;
    jack_client_t *jack_client;             // a chain member's is its head's, borrowed: the frame clock, the rate, the block
    char client_name[REQUESTED_CLIENT_NAME_BUF_SIZE];   // its own client's name as JACK gave it, for a member that leaves
    char node_label[PHD_NODE_LABEL_MAX + 1];            // a client's label on its pretty-name (node_label), "" for none
    /* the chain (docs/chain.md): the one this instance is in, the head too, and its id in the library's chain, NULL
     * for an instance in a client of its own (the control thread's); the one a head's cycle runs instead of the
     * instance alone, changed only with chain_gate closed, which the cycle enters around reading it */
    struct CHAIN_T *chain;
    uint32_t chain_member;
    /* a member of a chain with a port for each member (chain_ports): its ports, main, auxiliary and note, are its own on
     * the chain's client, "<client_name>:<port>", and it reads and writes them itself (rack_stage) */
    int rack_member;
    jack_latency_range_t rack_range[2];     // the latency its ports answer with, by jack_latency_callback_mode_t: rack_member_latency's
    int rack_done;                          // this pass of rack_latency has given it its figure; under g_chain_members
    uint64_t rack_arrival;                  // its place in the order the members arrived, the rule of rack_order
    struct CHAIN_T *_Atomic chain_run;
    struct omx_cycle_gate chain_gate;
    /* the main output ports a chain's cycle writes on its head's client: the head's own, then those registered after
     * them while the chain's last member is wider (chain_outputs). Changed by the control thread with chain_gate closed
     * and under g_chain_members; read by the cycle inside chain_gate and by the latency callback under g_chain_members */
    _Atomic uint32_t chain_outputs;
    jack_port_t *input_ports[OMX_HOSTED_STAGE_PORT_CHANNELS];
    jack_port_t *output_ports[OMX_HOSTED_STAGE_PORT_CHANNELS];
    uint32_t in_ports, out_ports;           // the main ports registered at add: what each cycle reads and writes
    int instrument;                         // its descriptor's "instrument" feature, read at add (chain_source)
    /* a JACK port per auxiliary channel, registered at add in the description's order (port by port, channel by
     * channel), and the block each is bound to: one aux_frames long per channel, the JACK buffer size, made again when
     * that changes. Each cycle copies an input's JACK buffer into its block and a block onto an output's JACK buffer:
     * JACK's buffers move, a binding does not. */
    jack_port_t **aux_in_ports, **aux_out_ports;
    float **aux_in_bufs, **aux_out_bufs;
    float *aux_in_buf, *aux_out_buf;
    uint32_t aux_in_count, aux_out_count;   // the auxiliary channels registered, each side
    uint32_t *aux_in_widths, *aux_out_widths;   // each auxiliary port's channels as registered
    uint32_t aux_in_n, aux_out_n;           // the auxiliary ports registered, each side
    uint32_t aux_frames;                    // the frames of each block: 0 is none made
    /* a relayout whose activation waits for the buffer-size callback: its blocks were shorter than the new block, and
     * the callback makes them and activates with the audio role the relayout saved */
    struct omx_cycle_gate_pending pending;
    int relayout_pending;                   // a reported ports rescan not yet answered (ports_relayout)
    uint32_t relayout_tick;                 // the idle tick of the last relayout
    uint32_t relayouts_unchanged;           // relayouts on consecutive ticks that found the main layout unchanged
    struct omx_cycle_gate gate;             // the cycles shut out of the instance while a restart or relayout deactivates it
    /* the audio thread its client's cycle named (cycle_thread_name): the slot the core reads the audio role from
     * (omx_clap_host_name_slot), its own instance's and, as a head, its members', stored with no lock, so every cycle
     * from the first runs the plugin on the audio role */
    _Atomic(pthread_t) thread_named;
    /* the block size a head's buffer-size callback could not walk its members with while g_chain_members was held,
     * which it never waits on (0: none), for the control thread to apply under the lock (chain_members_reconcile) */
    _Atomic uint32_t resize_named;
    jack_port_t *midi_port;
    struct omx_msgring note_ring;           // control thread -> audio thread: the note verbs' MIDI messages
    void *note_ring_buf;                    // its NOTE_RING_BYTES, NULL for a plugin that takes no notes
    struct omx_msgring trace_ring;          // audio thread -> control thread: the events handed, OMX_CLAP_NOTE_TRACE on
    void *trace_ring_buf;                   // its NOTE_TRACE_RING_BYTES, NULL with the trace off or no note input
    uint64_t trace_frames;                  // owner: the audio thread | the frames of the cycles it ran the plugin in
    _Atomic uint32_t trace_dropped;         // records the full ring had no room for
    struct omx_msgring ump_ring;            // --ump-input=alsa: the sequencer's reader thread -> audio thread, its packets
    void *ump_ring_buf;                     // its UMP_RING_BYTES, NULL with no sequencer port
    int ump_port;                           // the instance's port on the host's sequencer client, while ump_ring_buf is set
    struct ump_cycle_packet *ump_cycle;     // --ump-input=alsa, a chain's head: this cycle's packets, for its layers (#300)
    uint32_t ump_cycle_count;               // how many ump_cycle holds; the audio thread's alone
    uint32_t ump_cycle_lost;                // this cycle's packets ump_cycle had no room for: they reached the head alone
    jack_port_t *midi_out_port;             // the plugin's note output, when it has one
    _Atomic uint32_t midi_out_full;         // messages midi_out had no room for
    struct omx_clap_instance *clap;
    // the plugin's own, read by JACK's threads. omx-contract: one writer: the control thread
    _Atomic uint32_t latency_published;
    // between its client's ports: its own, or as a head the chain's sum. omx-contract: one writer: the control thread
    _Atomic uint32_t latency_run;
    const clap_plugin_meters_t *meters;
    const clap_plugin_gain_adjustment_metering_t *gain_adjustment;
    _Atomic uint32_t gain_adjustment_bits;  // the float the audio thread published after its last cycle
    output_t *outputs;
    uint32_t outputs_count;
    _Atomic uint64_t meter_reads;           // values the control thread read for a monitor, since the instance was added
    const clap_plugin_entry_t *lv2_entry;   // an LV2 plugin: the adapter's entry of its bundle; NULL for a CLAP plugin
    char *clap_path;                        // a CLAP plugin: its file, the one omx-clap-scan lists the presets of
    lv2_param_t *lv2_params;
    uint32_t lv2_params_count;
    char **preset_keys, **preset_names;     // the last preset_list, the rows preset_get answers, encoded keys
    uint32_t presets_count;
    int presets_listed;                     // a preset_list has made the rows: preset_show reads them, never lists again
    uint32_t param_events_dropped;          // the library's count of dropped parameter events, as last seen
    uint32_t abi_said;                      // 1 once the feedback port was told this plugin changed a callee-saved register
    uint32_t pool_late_seen;                // its thread-pool late count the last tick saw (pool_late_note)
    clap_id *gestures_open;                 // the parameters whose gesture begin went out on the feedback port, no end yet
    uint32_t gestures_open_count, gestures_open_cap;
    param_told_t *told;                     // the rows' values as the controllers know them, told_n of them
    uint32_t told_n;
    int told_made;                          // the table was made: a plugin with no row has none and is not asked again
    int64_t queued_since;                   // when a tick first saw the queued writes that wait for a cycle, 0 for none
    uint32_t queued_runs;                   // the cycles run by then: one more has taken them
    int load_look;                          // LOAD_LOOK_*: a load whose values are still to be looked at
    uint32_t load_run, load_seen;           // the blocks the plugin had run at the load, and at the last look since
    int64_t load_until;                     // no tick is asked for that load any more past this moment (monotonic_ms)
    uint32_t presets_ready;                 // the presets of an LV2 plugin made ahead of a load; PRESETS_READY_MAX: no more
    _Atomic double rate;                    // the graph's rate: at the add, then at each tick that applied a change
    struct host_transport_intent intent;    // the host's transport as this instance's audio thread last read it whole
    struct omx_clap_transport_src transport_src;  // the record the audio thread works out each block and the plugin reads
    int own_active;                         // its own client is active: it can carry the host's xruns and frame clock
    char layout[PHD_SHA256_HEX_LEN + 1];    // its layout's digest after init, before activate: the plugin a pin and a
                                            // preset name, never its patched state ("" when it could not be read)
} effect_t;

static void presets_forget(effect_t *effect);

/** A chain the chain line declared: the library's chain the head's cycle runs, and its members in order, the head first,
 * changed by the control thread and read by the head's buffer-size callback on JACK's thread, both under
 * g_chain_members.
 * @invariant `members-in-table`: count is at most OMX_CLAP_CHAIN_MEMBERS_MAX */
typedef struct CHAIN_T {
    int id;                                 // plugin-hostd's number of the chain; -1 for a free slot
    struct omx_clap_chain *walk;
    effect_t *head;
    effect_t *_Atomic members[OMX_CLAP_CHAIN_MEMBERS_MAX]; // omx-contract: one writer: the control thread
    _Atomic uint32_t count;
    /* a chain with a port for each member (chain_ports), declared before its first member and until the host ends. Its
     * head is no instance: a carrier of the chain's client (instance -1, no plugin, in no table), open while the chain
     * has a member. The rest is the control thread's, but `moved`, RACK_* bits any thread sets, and
     * `latency_asked`, a bit for each jack_latency_callback_mode_t the tick sets and JACK's thread takes */
    int member_ports;
    _Atomic uint32_t moved;
    _Atomic uint32_t latency_asked;         // the tick asks for the latencies: they are worked out, new links or not
    uint64_t moved_ms;                      // when the control thread first saw `moved` set; 0 when it is not
    uint64_t arrivals;                      // the members that ever joined
} chain_t;

/* a client of its own made ready for a member that leaves its chain, before the chain changes (client_ready) */
typedef struct {
    jack_client_t *client;
    jack_port_t *inputs[OMX_HOSTED_STAGE_PORT_CHANNELS];
    jack_port_t *outputs[OMX_HOSTED_STAGE_PORT_CHANNELS];
    jack_port_t *midi_in, *midi_out;    // the note ports of a plugin that has them
} own_client_t;

/* a client of its own a chain line stopped (members_stop): the instance and its main ports' links as they were, pairs of
 * an output and an input, for members_start to make again, since a client JACK stops loses every link of its ports */
typedef struct {
    effect_t *effect;
    char **links;
    uint32_t n_links;
} stopped_t;


/*
************************************************************************************************************************
*           LOCAL GLOBAL VARIABLES
************************************************************************************************************************
*/

// a slot is open from its first add on (slot_table.h); before, it reads as zeroes
static effect_t *g_effects;
// the layout digest pin_expect named for the next add of an instance, empty when none
static char g_layout_pins[MAX_INSTANCES][PHD_SHA256_HEX_LEN + 1];
// the chain chain_expect named for the next add of an instance, plus one: 0 when none
static int g_chain_expects[MAX_INSTANCES];
/* The client that carries the host's xrun count and frame clock: an instance's own client while the host runs one,
 * else the host's global client "omx-clap-host", which has no port and exists only while no instance client can carry
 * them. Every client the host owns registers the xrun callback before it is active, and only the carrier's counts; the
 * role moves to a client already active before the one that carried it stops, so while the host runs an instance the
 * count and the clock have no gap. A host whose controller is there opens the global client once it has had no instance
 * for GLOBAL_AFTER_MS, since its first tick or since its last instance left, or at once when a verb needs the clock: a
 * worker plugin-hostd starts, or kept started, is sent its add first and never opens one, and neither does one that ends
 * after its last remove, whose answer would else wait for a client nobody asks. */
#define GLOBAL_AFTER_MS 200

/* an LV2 plugin's presets made ahead of a load (presets_idle): so many of each plugin, once no command came for so long */
#define PRESETS_READY_MAX       32u
#define PRESETS_READY_AFTER_MS  20u
static jack_client_t *g_jack_global_client;
static jack_client_t *g_kept_client;        // the control thread's, once the wait is over (waited)
static _Atomic int g_kept_gone;             // its server ended: closed at the next command or tick, before another client opens
static _Atomic(jack_client_t *) g_carrier; // omx-contract: one writer: the control thread

/* The client of a chain with a port for each member while it opens ahead of its first member (rack_open_begin), on a
 * thread of its own: the sound server takes a cycle or two to answer, and the add that follows opens its plugin in that
 * time. While it opens the control thread uses none of the host's other clients: when their server has ended, libjack
 * closes and frees them all in this open. A line that is no add ends the opening first (effects_command), a tick waits
 * for its end. The control thread's; the thread reads `name`, sets `done` and answers with the client. */
static struct
{
    chain_t *chain;                 // the chain it opens for, NULL when none does
    pthread_t thread;
    char name[REQUESTED_CLIENT_NAME_BUF_SIZE];
    double rate;                    // the graph's when it began, 0 when the host had no client that knows it
    atomic_int done;                // omx-contract: one writer at a time: the thread while it runs, else the control thread
} g_opening;

/* the client of one instance while it opens beside its plugin, inside the one add (own_open_begin, own_open_end) */
typedef struct
{
    int instance;
    const char *asked;              // the name the controller asked for, or none
    pthread_t thread;
    bool beside;                    // a thread opens it
    char given[REQUESTED_CLIENT_NAME_BUF_SIZE];
    jack_client_t *client;          // the thread's until it is joined
} own_open_t;
static int xrun_cb(void *arg);
static void client_started(effect_t *effect);
static void client_stopping(effect_t *effect);
static int g_global_retire;     // the global client is closed at the next idle tick, an instance client carrying
/* since when the host has had no client of an instance: its first tick, for the control loop ticks only while a controller
 * is connected, and then each time the last one left (client_stopping); 0 before the first tick */
static uint64_t g_no_instance_since_ms;
static FILE *g_note_trace;               // OMX_CLAP_NOTE_TRACE's file, NULL with the trace off (note_trace_drain)
// the xruns JACK reported to this worker, and what of them the feedback port has been told (#371)
static xrun_report_t g_xruns;
// the hosting.* code of the last add that failed with one, "" otherwise: the add reply carries it
static char g_add_reason[EFFECTS_ADD_REASON_MAX];
_Static_assert(EFFECTS_ADD_REASON_MAX >= OMX_CLAP_LV2_WHY_MAX + OMX_CLAP_LV2_DETAIL_MAX && EFFECTS_ADD_REASON_MAX >= OMX_CLAP_WHY_MAX,
               "an add's reason holds the adapter's code and its detail");
// the LV2 adapter took its configuration: an LV2 add can be tried
static int g_lv2_ready;
/* the state root the LV2 adapter makes each instance's state:makePath directory in: -s, else the XDG default */
static const char *g_state_root_given;
/* the host's one transport: what set_bpm, set_bpb and transport asked for, the control thread's copy and the published
 * one every audio thread reads; and -t, follow the JACK transport instead, set before the first add */
static struct host_transport_intent g_intent = { 0, 0, 0.0, HOST_TRANSPORT_BPB_DEFAULT, 0, 0.0, 0.0 };
static struct host_transport g_transport;
static int g_follow_jack;
/* -c: the lane's width, 1 or 2, asked of a plugin whose main ports differ */
static uint32_t g_lane_channels = 2;
static int32_t g_idle_hold = INT32_MIN;      // --idle-hold; INT32_MIN until given, the core's default then
static int g_idle_hold_said;                 // the refusal, said on stderr once
static int g_show_ui;                        // -S: every plugin's own window shown at its add (#180)
static int g_thread_pool = EFFECTS_THREAD_POOL_QUALIFIED;  // --thread-pool: which plugins get the thread pool (#395)
static int g_ump_input = UMP_INPUT_OFF;      // --ump-input: where the instances' notes come from (plugin-hostd#363)
static uint64_t g_pool_late_seen;             // the pool's late count the last tick added to the xruns
static int g_pool_late_moved;                 // an instance's late count moved since: the pool is asked (pool_late_note)
/* the control thread's idle ticks, counted by effects_idle */
static uint32_t g_idle_ticks;
/* the chains the chain line declared; a slot whose id is -1 is free (effects_init) */
static chain_t g_chains[CHAINS_MAX];


/*
************************************************************************************************************************
*           LOCAL FUNCTIONS
************************************************************************************************************************
*/

static int instance_exist(int effect_id)
{
    return INSTANCE_IS_VALID(effect_id) && g_effects[effect_id].jack_client != NULL;
}

/* The live instances, plugins and tools alike: the ids whose jack_client is set (live_list.h). The control thread owns
 * it: every writer (effect_client_set, reached from effects_add, effects_remove and the chain commands) and every
 * reader (effects_idle, the state, remove-all, port-name and carrier walks) runs on the thread that serves the socket;
 * JACK's threads and the plugins' never touch it. */
static int g_live_ids[MAX_INSTANCES];
static struct live_list g_live = { g_live_ids, 0 };

#define LIVE_EACH_INSTANCE(id)  LIVE_EACH(&g_live, id)

/** The one place an instance's client is set: the live list follows the slot's client between none and some.
 * PRE: effect is a slot of g_effects, or the carrier of a chain with a port for each member (instance -1).
 * POST: its client is `client`; a slot is in the live list while it has one, a carrier never is. */
static void effect_client_set(effect_t *effect, jack_client_t *client)
{
    const int was = effect->jack_client != NULL, now = client != NULL;
    int id;

    OMXC_PRE(effect != NULL);
    effect->jack_client = client;
    OMXC_POST(effect->jack_client == client);
    if (was == now || effect->instance < 0)
        return;
    id = (int)(effect - g_effects);
    if (now)
        live_add(&g_live, id);
    else
        live_remove(&g_live, id);
}

/* "clap:<absolute path>#<plugin id>" */
static int parse_uri(const char *uri, char *path, size_t path_size, const char **id)
{
    const char *rest, *hash;
    size_t len;

    if (!uri || strncmp(uri, URI_SCHEME, strlen(URI_SCHEME)) != 0)
        return -1;

    rest = uri + strlen(URI_SCHEME);
    hash = strchr(rest, '#');
    if (rest[0] != '/' || !hash || hash[1] == '\0')
        return -1;

    len = (size_t)(hash - rest);
    if (len >= path_size)
        return -1;

    memcpy(path, rest, len);
    path[len] = '\0';
    *id = hash + 1;
    return 0;
}

static void sanitize_client_name(char *dst, size_t dst_size, const char *src, size_t max_len)
{
    size_t i, n = 0;

    for (i = 0; src[i] != '\0' && n < max_len && n + 1 < dst_size; i++)
    {
        char c = src[i];
        if (c == ':')
            c = '_';
        dst[n++] = c;
    }
    dst[n] = '\0';
}

/** After an open: a kept client whose server ended is forgotten, not closed. libjack closes and frees the clients of a server
 * that ended in the next open, and tells each of its end first; one it did not free is closed by it in a later open.
 * PRE: the control thread, with no open running.
 * POST: a client kept is one whose server had not ended, and is there. */
static void kept_forget(void)
{
    const int gone = g_kept_client && atomic_exchange(&g_kept_gone, 0);

    OMXC_PRE(!g_opening.chain);
    if (gone)
        g_kept_client = NULL;
    OMXC_POST(!gone || !g_kept_client);
}

/* a client opened under name, and the name it has copied to given (when not NULL) at the open: the one asked for, or the
 * one JACK made unique when it says so (JackNameNotUnique, never under JackUseExactName). The name is never read from
 * the client later: PipeWire's libjack rewrites the client's name on its own thread when the client's node appears,
 * which can be after jack_client_open returns, so a later jack_get_client_name races that write. */
static jack_client_t *open_as(const char *name, jack_options_t options, jack_status_t *status, char *given, size_t given_size)
{
    jack_client_t *jack_client = jack_client_open(name, options, status);

    if (jack_client && given)
        snprintf(given, given_size, "%s", (*status & JackNameNotUnique) ? jack_get_client_name(jack_client) : name);
    return jack_client;
}

static jack_client_t *open_jack_client(int instance, const char *client_name, char *given, size_t given_size)
{
    char effect_name[32];
    char requested_name[REQUESTED_CLIENT_NAME_BUF_SIZE];
    jack_client_t *jack_client;
    jack_status_t jack_status;
    size_t name_limit;

    snprintf(effect_name, sizeof(effect_name), "effect_%i", instance);

    if (!client_name || client_name[0] == '\0')
        return open_as(effect_name, JackNoStartServer, &jack_status, given, given_size);

    name_limit = (size_t)jack_client_name_size() - 1;
    sanitize_client_name(requested_name, sizeof(requested_name), client_name, name_limit);
    if (requested_name[0] == '\0')
        return open_as(effect_name, JackNoStartServer, &jack_status, given, given_size);

    jack_client = open_as(requested_name, JackNoStartServer | JackUseExactName, &jack_status, given, given_size);
    if (!jack_client && (jack_status & JackNameNotUnique))
    {
        char suffixed_name[REQUESTED_CLIENT_NAME_BUF_SIZE];
        char id_suffix[16];
        size_t base_len, suffix_len, keep;

        snprintf(id_suffix, sizeof(id_suffix), "_%i", instance);
        base_len = strlen(requested_name);
        suffix_len = strlen(id_suffix);
        keep = (base_len + suffix_len <= name_limit) ? base_len
             : (name_limit > suffix_len ? name_limit - suffix_len : 0);
        memcpy(suffixed_name, requested_name, keep);
        memcpy(suffixed_name + keep, id_suffix, suffix_len + 1);

        jack_client = open_as(suffixed_name, JackNoStartServer | JackUseExactName, &jack_status, given, given_size);
    }
    if (!jack_client)
        jack_client = open_as(effect_name, JackNoStartServer, &jack_status, given, given_size);

    return jack_client;
}

/** The uuid of an open client, asked of the client, which knows it: a jackd asked for it by name answers after a cycle of
 * the graph, and the add would wait for it. By name only with a libjack that has no jack_client_get_uuid.
 * PRE: client is open under `name`.
 * POST: 0 with *uuid set, 1 when what the library gave is no uuid, -1 when it gave nothing. */
static int client_uuid(jack_client_t *client, const char *name, jack_uuid_t *uuid)
{
    char *text;
    int ret;

    OMXC_PRE(client != NULL && name != NULL && uuid != NULL);
    text = jack_client_get_uuid ? jack_client_get_uuid(client) : jack_get_uuid_for_client_name(client, name);
    ret = !text ? -1 : jack_uuid_parse(text, uuid) != 0;
    if (text)
        jack_free(text);
    OMXC_POST(ret >= -1 && ret <= 1);
    return ret;
}

/**
 * Names an effect's own client for every graph client, in the JACK metadata on the client's uuid that the protocol
 * declares (PHD_NODE_METADATA): the pretty name, labelled when a client gave the node a label (node_label), and the
 * instance key. The client's name stays the one it opened under. A server that
 * keeps no metadata (a PipeWire with no session manager) refuses both; the node keeps its name and stderr says so once.
 * Called after each activation of the client, which on PipeWire makes a new node.
 * PRE: client is effect's own, open.
 * POST: none: a server that keeps no metadata is no error, and stderr says it once.
 */
static void client_name_node(jack_client_t *client, const effect_t *effect)
{
    static bool said;
    const char *plugin = effect->clap && effect->clap->desc && effect->clap->desc->name && effect->clap->desc->name[0]
                       ? effect->clap->desc->name : "effect";
    char pretty[256], instance[16];
    jack_uuid_t uuid;
    int failed;

    OMXC_PRE(client != NULL && effect->client_name[0]);
    failed = client_uuid(client, effect->client_name, &uuid);
    if (failed < 0)
        return;
    if (effect->node_label[0])
        snprintf(pretty, sizeof(pretty), PHD_NODE_METADATA_LABELLED_NAME_FORMAT, effect->node_label, plugin,
                 effect->instance);
    else
        snprintf(pretty, sizeof(pretty), PHD_NODE_METADATA_PRETTY_NAME_FORMAT, plugin, effect->instance);
    snprintf(instance, sizeof(instance), PHD_NODE_METADATA_INSTANCE_FORMAT, effect->instance);
    if (!failed)
        failed = jack_set_property(client, uuid, PHD_NODE_METADATA_PRETTY_NAME_KEY, pretty, "text/plain") != 0;
    if (!failed)
        failed = jack_set_property(client, uuid, PHD_NODE_METADATA_INSTANCE_KEY, instance, "text/plain") != 0;
    if (failed && !said)
    {
        said = true;
        fprintf(stderr, "effect_%d: the server keeps no metadata; hosted nodes carry no name but their client's\n",
                effect->instance);
    }
}

/* the chains' members as JACK's buffer-size callback walks them: the control thread changes a chain's members, and
 * frees a member's instance, holding this; the callback is not the process callback, which never takes it. A member
 * that has just left has a client of its own, whose callback does the same for it. JACK's thread never waits on it: the
 * callback tries it, and a block size it records while the control thread holds it (resize_named) the control thread
 * applies once it has let it go (chain_members_reconcile). No JACK thread writes an audio role: each cycle names the
 * thread that runs it in its instance's slot (thread_named, process), which the core reads with no lock. */
static pthread_mutex_t g_chain_members = PTHREAD_MUTEX_INITIALIZER;
// an instance's resize_named waits for chain_members_reconcile
static _Atomic uint32_t g_named_pending;
// whose, a bit for each slot of the instances' table: a carrier of a chain is no slot and is looked at always
static _Atomic uint32_t g_named_slots[(MAX_INSTANCES + 31) / 32];

/** Under g_chain_members: `fn` on each member after the head of the chain `effect` heads; on every one when the head is
 * the carrier of a chain with a port for each member, which is none of them.
 * PRE: g_chain_members is held.
 * POST: every such member was handed to fn; none for an instance that heads no chain. */
static void chain_followers_walk(const effect_t *effect, void (*fn)(effect_t *member, void *arg), void *arg)
{
    const chain_t *chain = atomic_load_explicit(&effect->chain_run, memory_order_relaxed);
    uint32_t count, i;

    OMXC_PRE(effect != NULL && fn != NULL);
    if (!chain)
        return;
    count = atomic_load_explicit(&chain->count, memory_order_relaxed);
    for (i = chain->member_ports ? 0 : 1; i < count && i < OMX_CLAP_CHAIN_MEMBERS_MAX; i++)
    {
        effect_t *member = atomic_load_explicit(&chain->members[i], memory_order_relaxed);

        if (member && member->clap)
            fn(member, arg);
    }
    OMXC_POST(i >= count || i == OMX_CLAP_CHAIN_MEMBERS_MAX);
}

static void follower_resize(effect_t *member, void *arg)
{
    omx_cycle_gate_resize_record(&member->gate, *(const jack_nframes_t *)arg);
}

/** Under g_chain_members: the block size JACK's thread named for `effect` and has not applied, recorded for its chain's
 * members, which run at its head's block.
 * PRE: effect is a slot of the instances' table.
 * POST: none (JACK's thread may name another at any moment). */
static void named_apply(effect_t *effect)
{
    jack_nframes_t nframes;

    OMXC_PRE(effect != NULL);
    // looked at before it is taken: a slot no instance ever had cannot be written (slot_table.h)
    if (!atomic_load_explicit(&effect->resize_named, memory_order_relaxed))
        return;
    nframes = atomic_exchange_explicit(&effect->resize_named, 0u, memory_order_acquire);
    if (nframes)
        chain_followers_walk(effect, follower_resize, &nframes);
}

/** The control thread, each tick and after each instance's restart, resize and relayout: what JACK's threads named while
 * g_chain_members was held, applied under it, so the caller does not hold it. Only the slots named are looked at: the
 * whole table is as many pages as it has slots, and reading them for the first time held the first tick after an add for
 * 3 to 8 ms. A name published after the flag is taken sets it again, for the next: JACK's thread may name one at any
 * moment, so nothing stands still to be checked after.
 * PRE: none
 * POST: none */
static void chain_members_reconcile(void)
{
    uint32_t bits;
    unsigned i;

    if (!atomic_exchange(&g_named_pending, 0u))
        return;
    pthread_mutex_lock(&g_chain_members);
    // a slot that is no longer live may still hold a name, so the bits are asked and not the live list
    for (i = 0; i < sizeof(g_named_slots) / sizeof(g_named_slots[0]); i++)
        for (bits = atomic_exchange(&g_named_slots[i], 0u); bits; bits &= bits - 1u)
            named_apply(&g_effects[i * 32u + (unsigned)__builtin_ctz(bits)]);
    for (i = 0; i < CHAINS_MAX; i++)
        if (g_chains[i].member_ports)
            named_apply(g_chains[i].head);
    pthread_mutex_unlock(&g_chain_members);
}

/** JACK's thread, its buffer-size callback: the chain's members, when `effect` heads one, run at its block. The size is
 * published first and the members walked under g_chain_members when it is free; when it is not, the control thread
 * walks them (chain_members_reconcile).
 * PRE: effect, when not NULL, is a slot of the instances' table or the carrier of a chain.
 * POST: none (the control thread may take the name at any moment). */
static void chain_followers_each(effect_t *effect, jack_nframes_t nframes)
{
    const uintptr_t slot = ((uintptr_t)effect - (uintptr_t)g_effects) / sizeof(*g_effects);

    OMXC_PRE(g_effects != NULL);
    if (!effect || !atomic_load_explicit(&effect->chain_run, memory_order_relaxed))
        return;
    atomic_store_explicit(&effect->resize_named, nframes, memory_order_release);
    if (slot < MAX_INSTANCES)
        atomic_fetch_or(&g_named_slots[slot / 32u], 1u << (slot % 32u));
    atomic_store(&g_named_pending, 1u);
    if (pthread_mutex_trylock(&g_chain_members) == 0)
    {
        named_apply(effect);
        pthread_mutex_unlock(&g_chain_members);
    }
}

/* a thread of the client's, before it runs a callback: denormals off. It names no audio thread: jack2's libjack calls it
 * on every thread of the client, its notification thread too and in no fixed order, so the last thread it ran on need
 * not be the one that runs the cycles (Odin2's CLAP build, which asks its host whether start_processing runs on the
 * audio thread, ended the host on jackd); the cycle names its own (cycle_thread_name) */
static void jack_thread_init(void *arg)
{
    (void)arg;
    omx_denormals_off();
}

/* the client's cycle, first of all: the thread that runs it named in its instance's slot, the one its role and its
 * chain's members' roles read (callbacks_set, chain_insert), with one atomic store when it changed. No lock and no wait,
 * so every cycle runs the plugin on the audio role from the first, whatever the control thread holds meanwhile, and on
 * whichever thread JACK runs it */
static inline void cycle_thread_name(effect_t *effect)
{
    const pthread_t self = pthread_self();

    if (!pthread_equal(atomic_load_explicit(&effect->thread_named, memory_order_relaxed), self))
        atomic_store_explicit(&effect->thread_named, self, memory_order_release);
}

/* audio thread, right after the cycle: get() is [audio-thread] and reads the block process() just ran. A cycle that did
 * not call process() publishes 0, what the extension answers for a plugin that is not processing. */
static void publish_gain_adjustment(effect_t *effect, uint32_t runs_before)
{
    float value = 0.0f;
    uint32_t bits;

    if (atomic_load_explicit(&effect->clap->stage.h.runs, memory_order_relaxed) != runs_before)
        value = (float)omx_abi_gf(OMX_ABI_GUARD_OF(effect->clap), "gain_adjustment.get", (const void *)effect->gain_adjustment->get,
                                  OMX_ABI_A(effect->clap->plugin), 0, 0, 0);
    memcpy(&bits, &value, sizeof(bits));
    atomic_store_explicit(&effect->gain_adjustment_bits, bits, memory_order_relaxed);
}

/* audio thread, ahead of the block: the transport the plugin reads in it, worked out of the host's transport at the
 * block's first frame, or out of the JACK transport with -t, and published for the instance's run on this same thread */
static void transport_block(effect_t *effect)
{
    struct omx_clap_transport rec;

    host_transport_read(&g_transport, &effect->intent);
    if (g_follow_jack)
    {
        jack_position_t pos;
        const jack_transport_state_t state = jack_transport_query(effect->jack_client, &pos);
        const struct host_jack_position at = {
            state == JackTransportRolling, pos.frame, (pos.valid & JackPositionBBT) != 0, pos.bar, pos.beat, pos.tick,
            pos.ticks_per_beat, pos.beats_per_minute, pos.beats_per_bar, pos.beat_type
        };

        host_transport_follow(&at, &effect->intent,
                              pos.frame_rate ? (double)pos.frame_rate : atomic_load_explicit(&effect->rate, memory_order_relaxed),
                              &rec);
    }
    else
    {
        host_transport_own(&effect->intent, jack_last_frame_time(effect->jack_client),
                          atomic_load_explicit(&effect->rate, memory_order_relaxed), &rec);
    }
    omx_clap_transport_publish(&effect->transport_src, &rec);
}

/* audio thread, right after the cycle: what the plugin sent out in it, on midi_out at its frame. A time past the cycle
 * is written on its last frame, a time before the previous message's on that message's frame, since a jack MIDI buffer
 * holds its events in order; a message the buffer has no room for is counted. */
static void notes_out(effect_t *effect, jack_nframes_t nframes)
{
    struct omx_clap_note_out_event events[NOTES_OUT_CHUNK];
    void *midi = jack_port_get_buffer(effect->midi_out_port, nframes);
    jack_nframes_t last = 0;
    uint32_t n, i;

    jack_midi_clear_buffer(midi);
    while ((n = omx_clap_host_notes_out(effect->clap, events, NOTES_OUT_CHUNK)) > 0)
    {
        for (i = 0; i < n; i++)
        {
            jack_nframes_t time = events[i].time < nframes ? events[i].time : nframes - 1;

            if (time < last)
                time = last;
            if (jack_midi_event_write(midi, time, events[i].data, events[i].size) != 0)
                atomic_fetch_add_explicit(&effect->midi_out_full, 1u, memory_order_relaxed);
            last = time;
        }
    }
}

/* JACK's clock for the sequencer's reader thread: it needs no client */
static uint64_t ump_clock(void)
{
    return (uint64_t)jack_get_time();
}

/* the chain's head whose walk this thread runs (NULL outside one). With --ump-input=alsa a member hears what the head
 * hears, as with JACK MIDI it hears the head's midi_in (#300): the packets the head kept this cycle (ump_cycle), never
 * its own sequencer port while it is a member */
static __thread effect_t *t_chain_head;

/* audio thread: one packet of the sequencer's ring into the instance, at its frame of the cycle; a chain's head keeps it
 * for its members too. No allocation, no lock */
static void ump_in(void *ctx, uint32_t frame, const uint32_t *words, size_t count)
{
    effect_t *effect = ctx;

    omx_clap_host_ump_in(effect->clap, frame, words, count);
    if (t_chain_head == effect && effect->ump_cycle && count <= UMP_WORDS_MAX)
    {
        if (effect->ump_cycle_count < UMP_CYCLE_PACKETS)
        {
            struct ump_cycle_packet *p = &effect->ump_cycle[effect->ump_cycle_count++];

            p->frame = frame;
            p->count = (uint32_t)count;
            memcpy(p->words, words, count * sizeof(uint32_t));
        }
        else
            effect->ump_cycle_lost++;
    }
}

/* audio thread: a packet of a member's own sequencer port, which it does not read while it is a member (ump_in) */
static void ump_unread(void *ctx, uint32_t frame, const uint32_t *words, size_t count)
{
    (void)ctx, (void)frame, (void)words, (void)count;
}

/* what an instrument of a chain is handed as its main input (#300): silence, never the walk, as Zynthian links no audio
 * into a synth. A walk runs at most OMX_CLAP_CHAIN_FRAMES_MAX frames a cycle (a longer one passes dry, no member run) */
static const float g_silence[OMX_CLAP_CHAIN_FRAMES_MAX];
static const float *const g_silence_ports[OMX_HOSTED_STAGE_PORT_CHANNELS] = {
    [0 ... OMX_HOSTED_STAGE_PORT_CHANNELS - 1] = g_silence,
};

/* whether a CLAP feature list (NULL-terminated) holds `feature` */
static int clap_plugin_features_has(const char *const *features, const char *feature)
{
    for (; *features; features++)
        if (strcmp(*features, feature) == 0)
            return 1;
    return 0;
}

/* whether a chain takes `effect` as a source (#300, docs/chain.md Sources): a plugin of no main input, or one that
 * declares itself an instrument and has a note input, whatever audio input it also declares (Pianoteq's LV2 has one and
 * plays nothing from it). After the head a source's output is summed with what reaches it, it is handed silence as its
 * input (a layer), and it hears the chain's notes; at the head it hears its own input ports, as alone (#310). Pre: `effect` holds an instance. No allocation, no lock: the audio thread asks it too */
static int chain_source(const effect_t *effect)
{
    return effect->in_ports == 0u || (effect->instrument && effect->clap->note_inputs);
}

/* the note input of the chain whose head's cycle this thread runs, the head's midi_in buffer for the cycle (NULL outside
 * a chain's walk, or a head with no note input): every instrument of the chain after its head hears the notes the head
 * hears, as Zynthian feeds a chain's MIDI to each of its synths. One JACK thread per head, the members on it */
static __thread void *t_chain_notes;

/* one event of the note trace: the frame from the instance's first traced cycle, and what the plugin is handed */
struct note_trace_rec
{
    uint64_t frame;             // trace_frames at the block's start plus the event's time
    uint16_t type;              // the CLAP event type
    int16_t channel, key;       // a note's and an expression's; -1 for a MIDI message
    int32_t note_id;            // a note's and an expression's id; -1 none
    int32_t expression;         // an expression's id
    double value;               // a note's velocity, an expression's value
    uint32_t words[4];          // a MIDI message's three bytes, or a MIDI 2.0 message's words
};

/* audio thread, the cycle's events just before the plugin's process(): each copied into the trace ring, a full ring
 * counted. Pre: effect->trace_ring_buf. No allocation, no lock, no syscall: one bounded loop over the block's notes */
static void note_trace_block(effect_t *effect, jack_nframes_t nframes)
{
    const struct omx_clap_stage *s = &effect->clap->stage;
    uint32_t i, k;

    for (i = 0; i < s->n_notes; i++)
    {
        const union omx_clap_note *e = &s->notes[i];
        struct note_trace_rec r = { effect->trace_frames + e->header.time, e->header.type, -1, -1, -1, 0, 0.0, { 0, 0, 0, 0 } };

        if (e->header.type == CLAP_EVENT_NOTE_ON || e->header.type == CLAP_EVENT_NOTE_OFF || e->header.type == CLAP_EVENT_NOTE_CHOKE)
            r.channel = e->note.channel, r.key = e->note.key, r.note_id = e->note.note_id, r.value = e->note.velocity;
        else if (e->header.type == CLAP_EVENT_NOTE_EXPRESSION)
            r.channel = e->expr.channel, r.key = e->expr.key, r.note_id = e->expr.note_id, r.expression = e->expr.expression_id,
            r.value = e->expr.value;
        else if (e->header.type == CLAP_EVENT_MIDI)
            for (k = 0; k < 3; k++)
                r.words[k] = e->midi.data[k];
        else if (e->header.type == CLAP_EVENT_MIDI2)
            for (k = 0; k < 4; k++)
                r.words[k] = e->midi2.data[k];
        if (omx_msgring_push(&effect->trace_ring, &r, sizeof(r)) != 0)
            atomic_fetch_add_explicit(&effect->trace_dropped, 1u, memory_order_relaxed);
    }
    effect->trace_frames += nframes;
}

static const char *note_trace_expression(int32_t id)
{
    static const char *const names[] = { "volume", "pan", "tuning", "vibrato", "expression", "brightness", "pressure" };

    return id >= 0 && id < (int32_t)(sizeof(names) / sizeof(names[0])) ? names[id] : "?";
}

/** Every record the audio thread left, one line each to the trace file, then the file flushed: control thread, the
 * instance's tick. Lines: "<instance> <frame> on|off|choke id <id> ch <c> key <k> vel <v>", "<instance> <frame> expr
 * <name> id <id> ch <c> key <k> value <v>", "<instance> <frame> midi <b0> <b1> <b2>" (hex), "<instance> <frame> midi2
 * <w0> .. <w3>" (hex); "<instance> dropped <n>" when the ring was full since the last tick.
 * PRE: the instance has its trace ring, and the trace file is open.
 * POST: none: the audio thread may leave another record meanwhile. */
static void note_trace_drain(effect_t *effect)
{
    const struct note_trace_rec *r;
    char number[320];   // %.6f of any double fits
    uint32_t size, dropped;

    OMXC_PRE(effect != NULL && effect->trace_ring_buf != NULL && g_note_trace != NULL);
    dropped = atomic_exchange_explicit(&effect->trace_dropped, 0u, memory_order_relaxed);
    while ((r = omx_msgring_peek(&effect->trace_ring, &size)) != NULL)
    {
        const unsigned long long f = (unsigned long long)r->frame;

        (void)phd_number_print(number, sizeof(number), "%.6f", r->value);
        if (r->type == CLAP_EVENT_NOTE_ON || r->type == CLAP_EVENT_NOTE_OFF || r->type == CLAP_EVENT_NOTE_CHOKE)
            fprintf(g_note_trace, "%d %llu %s id %d ch %d key %d vel %s\n", effect->instance, f,
                    r->type == CLAP_EVENT_NOTE_ON ? "on" : r->type == CLAP_EVENT_NOTE_OFF ? "off" : "choke", r->note_id,
                    r->channel, r->key, number);
        else if (r->type == CLAP_EVENT_NOTE_EXPRESSION)
            fprintf(g_note_trace, "%d %llu expr %s id %d ch %d key %d value %s\n", effect->instance, f,
                    note_trace_expression(r->expression), r->note_id, r->channel, r->key, number);
        else if (r->type == CLAP_EVENT_MIDI)
            fprintf(g_note_trace, "%d %llu midi %02x %02x %02x\n", effect->instance, f, r->words[0], r->words[1], r->words[2]);
        else if (r->type == CLAP_EVENT_MIDI2)
            fprintf(g_note_trace, "%d %llu midi2 %08x %08x %08x %08x\n", effect->instance, f, r->words[0], r->words[1],
                    r->words[2], r->words[3]);
        else
            fprintf(g_note_trace, "%d %llu event %u\n", effect->instance, f, r->type);
        omx_msgring_pop(&effect->trace_ring);
    }
    if (dropped)
        fprintf(g_note_trace, "%d dropped %u\n", effect->instance, dropped);
    fflush(g_note_trace);
}

/* one cycle inside the gate, from `inputs` to `outputs` (the main ports' channels: the JACK buffers of its own client,
 * a chain's blocks for a member and for an instance a member follows): `open` zero when the control thread shut it, and
 * the instance is then not read at all */
static void process_gated(effect_t *effect, const float *const *inputs, float *const *outputs, jack_nframes_t nframes, int open)
{
    uint32_t c, runs = 0;

    if (open && effect->note_ring_buf)
    {
        // the note verbs first, at the cycle's first frame, ahead of what midi_in carries in it
        const void *m;
        uint32_t size;

        while ((m = omx_msgring_peek(&effect->note_ring, &size)) != NULL)
        {
            omx_clap_host_note_in(effect->clap, 0, m, size);
            omx_msgring_pop(&effect->note_ring);
        }
    }
    if (open && effect->ump_ring_buf && effect->jack_client)
    {
        // --ump-input=alsa: the packets the sequencer's reader dated, each on the frame of this cycle it falls on, one
        // period late so their spacing is kept (ump_input_place); one not yet due waits for the next cycle. A member
        // empties its port unread: it hears the head's, as a member's midi_in goes with its client
        jack_nframes_t cycle_frames;
        jack_time_t cycle_usecs, next_usecs;
        float period_usecs;

        if (jack_get_cycle_times(effect->jack_client, &cycle_frames, &cycle_usecs, &next_usecs, &period_usecs) == 0)
            ump_input_drain(&effect->ump_ring, cycle_frames, cycle_usecs, next_usecs, nframes,
                            t_chain_head && t_chain_head != effect ? ump_unread : ump_in, effect);
    }
    if (open && t_chain_head && t_chain_head != effect && t_chain_head->ump_cycle && effect->clap->note_inputs
        && chain_source(effect))
    {
        // an instrument the walk runs after its head (a layer, #300) with --ump-input=alsa: the packets the head heard,
        // at the frames it heard them, as it would hear the head's midi_in
        const effect_t *head = t_chain_head;
        uint32_t i;

        for (i = 0; i < head->ump_cycle_count; i++)
            omx_clap_host_ump_in(effect->clap, head->ump_cycle[i].frame, head->ump_cycle[i].words, head->ump_cycle[i].count);
        // what the head kept no room for is this layer's dropped notes, as note_drops counts a full block's
        if (head->ump_cycle_lost)
            atomic_fetch_add_explicit(&effect->clap->stage.notes_dropped, head->ump_cycle_lost, memory_order_relaxed);
    }
    // its own midi_in, or, an instrument a chain runs after its head (#300, a layer), the chain's: the head's midi_in,
    // which the head's cycle names for the members it runs (t_chain_notes)
    if (open && (effect->midi_port || (t_chain_notes && effect->clap->note_inputs && chain_source(effect))))
    {
        void *midi = effect->midi_port ? jack_port_get_buffer(effect->midi_port, nframes) : t_chain_notes;
        jack_nframes_t count = jack_midi_get_event_count(midi);
        jack_midi_event_t event;
        jack_nframes_t e;

        for (e = 0; e < count; e++)
        {
            if (jack_midi_event_get(&event, midi, e) != 0)
                continue;
            if (g_ump_input == UMP_INPUT_JACK)
            {
                // PipeWire's raw UMP port: one packet per event, 32-bit words in the machine's order
                uint32_t words[UMP_WORDS_MAX];

                if (event.size < sizeof(uint32_t) || event.size > sizeof(words) || event.size % sizeof(uint32_t))
                    continue;
                memcpy(words, event.buffer, event.size);
                omx_clap_host_ump_in(effect->clap, event.time, words, event.size / sizeof(uint32_t));
            }
            else
                omx_clap_host_note_in(effect->clap, event.time, event.buffer, event.size);
        }
    }

    // a cycle with the gate shut (a restart, a relayout or a resize deactivating the instance), the instance deactivated
    // (a relayout or a resize that left it inactive), a block size JACK changed to that the tick has not applied yet
    // (the instance is activated for the old one), or a cycle longer than the auxiliary blocks: the audio passes dry, a
    // source's output silent, and the plugin is not run. The flag and the blocks are read inside the open gate, where no
    // control thread writes them
    if (!open || !__atomic_load_n(&effect->clap->active, __ATOMIC_ACQUIRE) || omx_cycle_gate_resizing(&effect->gate)
        || ((effect->aux_in_count || effect->aux_out_count) && nframes > effect->aux_frames))
    {
        for (c = 0; c < effect->out_ports; c++)
        {
            if (effect->in_ports == 0)
                memset(outputs[c], 0, nframes * sizeof(float));
            else if (outputs[c] != inputs[c < effect->in_ports ? c : effect->in_ports - 1])
                memcpy(outputs[c], inputs[c < effect->in_ports ? c : effect->in_ports - 1], nframes * sizeof(float));
        }
        for (c = 0; c < effect->aux_out_count; c++)
            if (effect->aux_out_ports[c])
                memset(jack_port_get_buffer(effect->aux_out_ports[c], nframes), 0, nframes * sizeof(float));
        // the note output says nothing this cycle: JACK hands the buffer back as the last cycle left it
        if (effect->midi_out_port)
            jack_midi_clear_buffer(jack_port_get_buffer(effect->midi_out_port, nframes));
        return;
    }
    // an auxiliary input whose port JACK would not make on a chain's client reads silence, as an unconnected port would
    for (c = 0; c < effect->aux_in_count; c++)
        if (effect->aux_in_ports[c])
            memcpy(effect->aux_in_bufs[c], jack_port_get_buffer(effect->aux_in_ports[c], nframes), nframes * sizeof(float));
        else
            memset(effect->aux_in_bufs[c], 0, nframes * sizeof(float));

    if (effect->gain_adjustment)
        runs = atomic_load_explicit(&effect->clap->stage.h.runs, memory_order_relaxed);
    transport_block(effect);
    if (effect->trace_ring_buf)
        note_trace_block(effect, nframes);
    omx_clap_host_run_ports(effect->clap, inputs, outputs, nframes);
    for (c = 0; c < effect->aux_out_count; c++)
        if (effect->aux_out_ports[c])
            memcpy(jack_port_get_buffer(effect->aux_out_ports[c], nframes), effect->aux_out_bufs[c], nframes * sizeof(float));
    if (effect->gain_adjustment)
        publish_gain_adjustment(effect, runs);
    if (effect->midi_out_port)
        notes_out(effect, nframes);
    else if (effect->clap->note_outputs)
    {
        // a chain member's note output has no port: what the plugin sent out is dropped
        struct omx_clap_note_out_event dropped[NOTES_OUT_CHUNK];

        while (omx_clap_host_notes_out(effect->clap, dropped, NOTES_OUT_CHUNK) > 0)
            ;
    }
}

/* a chain's member, in the head's cycle: the instance inside its own gate, as its own client's cycle runs it */
static void chain_stage(void *ctx, const float *const *inputs, float *const *outputs, uint32_t frames)
{
    effect_t *effect = ctx;

    process_gated(effect, inputs, outputs, frames, omx_cycle_gate_enter(&effect->gate));
    omx_cycle_gate_leave(&effect->gate);
}

/* an instrument of a chain after its head that declares an audio input (chain_source, a layer), in the head's cycle: the
 * library hands a source no input, so its own input reads silence, as it does in a client of its own with nothing linked
 * to it. The head is never one: its input ports are the chain's and it hears them (#310) */
static void chain_stage_source(void *ctx, const float *const *inputs, float *const *outputs, uint32_t frames)
{
    (void)inputs;
    chain_stage(ctx, g_silence_ports, outputs, frames);
}

/* the client's cycle: the instance from its JACK input ports to its output ports, or, when it heads a chain, the
 * library's chain between those ports, every member a chain_stage. The chain is read inside the head's chain gate,
 * which the control thread closes to change it: a cycle that finds it closed runs the head alone, what the chain is
 * then (a chain of the head alone, before its first member joins and after its last one leaves) */
static int process(jack_nframes_t nframes, void *arg)
{
    effect_t *effect = arg;
    const float *inputs[OMX_HOSTED_STAGE_PORT_CHANNELS];
    float *outputs[OMX_HOSTED_STAGE_PORT_CHANNELS];
    const chain_t *chain;
    uint32_t c;

    if (!effect || !effect->clap)
        return 0;
    cycle_thread_name(effect);
    // the ports registered at add, never the description: a relayout reads that again while this cycle runs, and the
    // instance is active only while its main ports are these
    for (c = 0; c < effect->in_ports; c++)
        inputs[c] = jack_port_get_buffer(effect->input_ports[c], nframes);
    for (c = 0; c < effect->out_ports; c++)
        outputs[c] = jack_port_get_buffer(effect->output_ports[c], nframes);
    if (omx_cycle_gate_enter(&effect->chain_gate) && (chain = atomic_load_explicit(&effect->chain_run, memory_order_relaxed)))
    {
        // a chain's ports: the head's input and its own outputs, then those its last member's wider output needs
        const uint32_t n_out = atomic_load_explicit(&effect->chain_outputs, memory_order_relaxed);

        for (c = effect->out_ports; c < n_out; c++)
            outputs[c] = jack_port_get_buffer(effect->output_ports[c], nframes);
        t_chain_notes = effect->midi_port ? jack_port_get_buffer(effect->midi_port, nframes) : NULL;
        effect->ump_cycle_count = effect->ump_cycle_lost = 0;
        t_chain_head = effect;
        omx_clap_chain_process_ports(chain->walk, inputs, effect->in_ports, outputs, n_out > effect->out_ports ? n_out : effect->out_ports,
                                     nframes);
        t_chain_notes = NULL;
        t_chain_head = NULL;
    }
    else
        chain_stage(effect, inputs, outputs, nframes);
    omx_cycle_gate_leave(&effect->chain_gate);
    return 0;
}

/* the frames of the cycle this thread runs a chain with a port for each member in: the library's walk carries one float
 * from stage to stage there, never the sound, which goes from port to port */
static __thread jack_nframes_t t_rack_frames;

/** A member with ports of its own, in its chain's cycle: the instance from its own input ports to its own output ports,
 * inside its own gate. An input's buffer is asked for here and not before the walk: JACK mixes it from the ports linked
 * to it as they are at the call, so a member the walk ran earlier in this cycle is heard in this cycle.
 * PRE: ctx is a member with its ports registered, called from rack_process.
 * POST: its output ports carry this cycle. */
static void rack_stage(void *ctx, const float *const *inputs, float *const *outputs, uint32_t frames)
{
    effect_t *effect = ctx;
    const jack_nframes_t nframes = t_rack_frames;
    const float *in[OMX_HOSTED_STAGE_PORT_CHANNELS];
    float *out[OMX_HOSTED_STAGE_PORT_CHANNELS];
    uint32_t c;

    OMXC_RT_PRE(effect->rack_member && nframes > 0);
    (void)inputs, (void)outputs, (void)frames;
    for (c = 0; c < effect->in_ports; c++)
        in[c] = jack_port_get_buffer(effect->input_ports[c], nframes);
    for (c = 0; c < effect->out_ports; c++)
        out[c] = jack_port_get_buffer(effect->output_ports[c], nframes);
    process_gated(effect, in, out, nframes, omx_cycle_gate_enter(&effect->gate));
    omx_cycle_gate_leave(&effect->gate);
    OMXC_RT_POST(!effect->out_ports || out[effect->out_ports - 1]);
}

/** The cycle of the client of a chain with a port for each member: the library's walk, every member a rack_stage.
 * PRE: arg is the chain's carrier.
 * POST: every member in the walk ran once, in the walk's order. */
static int rack_process(jack_nframes_t nframes, void *arg)
{
    effect_t *carrier = arg;
    const chain_t *chain = atomic_load_explicit(&carrier->chain_run, memory_order_relaxed);
    const float nothing = 0.0f;
    float dropped = 0.0f;
    const float *in[1] = { &nothing };
    float *out[1] = { &dropped };
    int ret;

    OMXC_RT_PRE(chain && chain->member_ports);
    cycle_thread_name(carrier);
    t_rack_frames = nframes;
    ret = omx_clap_chain_process_ports(chain->walk, in, 1, out, 1, 1);
    (void)ret;
    OMXC_RT_POST(ret == OMX_CLAP_CHAIN_OK);
    return 0;
}

/** What a chain with a port for each member owes its next tick (rack_tick), noted from any thread, and the control
 * thread's loop woken for it. That thread may take the bits before this returns, so they are not looked for again.
 * PRE: bits are RACK_* bits.
 * POST: none */
static void rack_moved(chain_t *chain, uint32_t bits)
{
    OMXC_PRE(chain->member_ports && bits && !(bits & ~(RACK_LINKS | RACK_LATENCY)));
    atomic_fetch_or(&chain->moved, bits);
    omx_clap_host_wake();
}

/** The monotonic clock in milliseconds.
 * PRE: none
 * POST: none */
static uint64_t now_ms(void)
{
    struct timespec t;

    clock_gettime(CLOCK_MONOTONIC, &t);
    return (uint64_t)t.tv_sec * 1000u + (uint64_t)t.tv_nsec / 1000000u;
}

/** The time of some of the graph's cycles.
 * PRE: the client is open.
 * POST: the milliseconds, rounded up, never 0; 0 only for a graph that states no rate. */
static uint64_t cycles_ms(jack_client_t *client, uint32_t cycles)
{
    OMXC_PRE(client != NULL);
    const uint64_t rate = jack_get_sample_rate(client);
    const uint64_t ms = rate ? cycles * 1000u * (uint64_t)jack_get_buffer_size(client) / rate + 1 : 0;

    OMXC_POST(!rate == !ms);
    return ms;
}

// when the graph last changed as this process knows it: JACK told a client of a link, or a chain's client was activated;
// now_ms's clock
static _Atomic uint64_t g_graph_ms;
// when the last command was answered (effects_command_answered); the control thread's
static uint64_t g_command_ms;

/** The milliseconds until the graph's last change is surely taken (RACK_SETTLE_CYCLES), so that links made one after another
 * are read once, after the last, and no read waits for a cycle. Any client's link counts, so a graph that never rests
 * has no end here: the control thread's wait has one (rack_due_ms), and JACK's thread follows it (latency_asked).
 * PRE: the chain is one with a port for each member, its client open.
 * POST: 0 when it is, else at most the cycles' own time rounded up. */
static int rack_settle_ms(const chain_t *chain)
{
    const uint64_t settle = cycles_ms(chain->head->jack_client, RACK_SETTLE_CYCLES);
    // the stamp first, then the clock: a link told of in between is no time to come
    const uint64_t linked = atomic_load(&g_graph_ms), since = now_ms() - linked;
    const int wait = since < settle ? (int)(settle - since) : 0;

    OMXC_PRE(chain->member_ports);
    OMXC_POST(wait >= 0 && (uint64_t)wait <= settle);
    return wait;
}

/** JACK's thread: two ports of the graph were linked or their link ended. JACK tells every client of every link, and each
 * is waited for (rack_settle_ms); one with an end that is not the chain's moves nothing else here; for any other the tick
 * reads the links again (rack_moved). A port already gone cannot be asked and counts as the chain's.
 * PRE: arg is the carrier of a chain with a port for each member.
 * POST: none */
static void rack_port_connect(jack_port_id_t a, jack_port_id_t b, int connected, void *arg)
{
    const effect_t *carrier = arg;
    const jack_port_t *from = jack_port_by_id(carrier->jack_client, a), *to = jack_port_by_id(carrier->jack_client, b);

    chain_t *chain = atomic_load_explicit(&carrier->chain_run, memory_order_relaxed);

    OMXC_PRE(chain != NULL);
    (void)connected;
    atomic_store(&g_graph_ms, now_ms());
    if ((!from || jack_port_is_mine(carrier->jack_client, from)) && (!to || jack_port_is_mine(carrier->jack_client, to)))
        rack_moved(chain, RACK_LINKS);
}

/** The member of a chain with a port for each member that a port of the graph belongs to.
 * PRE: name is a port's full name, the caller is the control thread or holds g_chain_members.
 * POST: the member, or NULL for a port of another client. */
static effect_t *rack_member_of(const chain_t *chain, const char *name)
{
    const char *client = chain->head->client_name;
    const size_t client_len = strlen(client);
    const uint32_t count = atomic_load_explicit(&chain->count, memory_order_relaxed);
    effect_t *found = NULL;
    uint32_t i;

    OMXC_PRE(chain->member_ports && name);
    if (strncmp(name, client, client_len) || name[client_len] != ':')
        return NULL;
    for (i = 0; i < count && !found; i++)
    {
        effect_t *member = atomic_load_explicit(&chain->members[i], memory_order_relaxed);
        const size_t len = strlen(member->client_name);

        if (!strncmp(name + client_len + 1, member->client_name, len) && name[client_len + 1 + len] == ':')
            found = member;
    }
    OMXC_POST(!found || found->rack_member);
    return found;
}

/** A range widened by another, which any client may have stated: its two ends are put in order first.
 * PRE: total is empty (min UINT32_MAX, max 0) or in order.
 * POST: total is in order and holds both ends. */
static void range_widen(jack_latency_range_t *total, jack_latency_range_t each)
{
    const uint32_t low = each.min < each.max ? each.min : each.max, high = each.min < each.max ? each.max : each.min;

    OMXC_PRE(total->min <= total->max || (total->min == UINT32_MAX && total->max == 0));
    if (low < total->min)
        total->min = low;
    if (high > total->max)
        total->max = high;
    OMXC_POST(total->min <= low && total->max >= high && total->min <= total->max);
}

/** What a range becomes behind a plugin's own latency: the one place that adds them, whatever another client stated.
 * PRE: total is empty (min UINT32_MAX, max 0) or in order.
 * POST: the range in order, own added to both ends and none past UINT32_MAX; an empty one counts as 0. */
static jack_latency_range_t range_behind(jack_latency_range_t total, uint32_t own)
{
    const uint32_t room = UINT32_MAX - own;

    OMXC_PRE(total.min <= total.max || (total.min == UINT32_MAX && total.max == 0));
    if (total.min > total.max)
        total.min = 0;
    total.min = total.min < room ? total.min + own : UINT32_MAX;
    total.max = total.max < room ? total.max + own : UINT32_MAX;
    OMXC_POST(total.min >= own && total.min <= total.max);
    return total;
}

/** What reaches a member's port: the range JACK worked out for it, or, linked to a port of the chain's own client, the
 * widest over all its peers. A peer inside answers with the figure this pass gave its member, never with the one read
 * back from JACK: PipeWire takes a range set here only once the callback has returned. One this pass has not reached
 * is the way back of a loop and counts for nothing: its figure of the pass before holds this port's own.
 * PRE: port is a port of a member of the chain, g_chain_members held.
 * POST: range holds it, in order; for a port with a peer inside, the port does too. */
static void rack_port_range(const chain_t *chain, jack_port_t *port, jack_latency_callback_mode_t mode, jack_latency_range_t *range)
{
    jack_client_t *client = chain->head->jack_client;
    const char **peers = jack_port_get_connections(port);
    jack_latency_range_t each;
    int inside = 0, i;

    OMXC_PRE(client && port && range);
    *range = (jack_latency_range_t){ UINT32_MAX, 0 };
    for (i = 0; peers && peers[i]; i++)
    {
        const effect_t *member = rack_member_of(chain, peers[i]);
        jack_port_t *peer = member ? NULL : jack_port_by_name(client, peers[i]);

        inside |= member != NULL;
        if (member && member->rack_done)
            each = member->rack_range[mode];
        else if (peer)
            jack_port_get_latency_range(peer, mode, &each);
        else
            continue;
        range_widen(range, each);
    }
    jack_free(peers);
    if (inside)
    {
        *range = range_behind(*range, 0);
        jack_port_set_latency_range(port, mode, range);
    }
    else
    {
        jack_port_get_latency_range(port, mode, &each);
        *range = (jack_latency_range_t){ UINT32_MAX, 0 };
        range_widen(range, each);
    }
    OMXC_POST(range->min <= range->max);
}

/** One member's latencies in one direction: what reaches its main ports on one side (its note port when it has none
 * there), its own latency added, on every port of the other side.
 * PRE: effect is a member of a chain with a port for each member, g_chain_members held.
 * POST: the ports of the other side answer with the sum, and rack_range holds it for the members after this one,
 * which count it (rack_done). */
static void rack_member_latency(const chain_t *chain, effect_t *effect, jack_latency_callback_mode_t mode)
{
    const int capture = mode == JackCaptureLatency;
    jack_port_t *const *from = capture ? effect->input_ports : effect->output_ports;
    jack_port_t *const *to = capture ? effect->output_ports : effect->input_ports;
    jack_port_t *const *to_aux = capture ? effect->aux_out_ports : effect->aux_in_ports;
    jack_port_t *from_note = capture ? effect->midi_port : effect->midi_out_port;
    jack_port_t *to_note = capture ? effect->midi_out_port : effect->midi_port;
    const uint32_t n_from = capture ? effect->in_ports : effect->out_ports, n_to = capture ? effect->out_ports : effect->in_ports;
    const uint32_t n_aux = capture ? effect->aux_out_count : effect->aux_in_count;
    const uint32_t own = atomic_load_explicit(&effect->latency_published, memory_order_relaxed);
    jack_latency_range_t range, total = { UINT32_MAX, 0 };
    uint32_t c;

    OMXC_PRE(effect->rack_member && chain->member_ports);
    for (c = 0; c < n_from || (c == 0 && from_note); c++)
    {
        rack_port_range(chain, n_from ? from[c] : from_note, mode, &range);
        range_widen(&total, range);
    }
    total = range_behind(total, own);
    effect->rack_range[mode] = total;
    effect->rack_done = 1;
    for (c = 0; c < n_to; c++)
        jack_port_set_latency_range(to[c], mode, &total);
    for (c = 0; c < n_aux; c++)
        jack_port_set_latency_range(to_aux[c], mode, &total);
    if (to_note)
        jack_port_set_latency_range(to_note, mode, &total);
    OMXC_POST(effect->rack_done && total.min >= own);
}

/** The latencies of a chain with a port for each member: member by member in the walk's order, from the last one back
 * for the way to the playback, so that each finds its givers' figures already new. JACK's thread never waits: while the
 * control thread changes the members, or a link is not taken yet, it leaves the figures as they are and has them asked
 * again; asked by the tick itself (latency_asked), it waits for no more links, or a graph that never rests would never
 * have its latencies. The server holds its own lock over this call, so a wait here is one for whoever links next.
 * PRE: arg is the chain's carrier.
 * POST: every member's ports answer, none having come or gone meanwhile, or RACK_LATENCY is noted. */
static void rack_latency(jack_latency_callback_mode_t mode, void *arg)
{
    const effect_t *carrier = arg;
    chain_t *chain = atomic_load_explicit(&carrier->chain_run, memory_order_relaxed);
    const uint32_t asked = 1u << mode;
    uint32_t count, i;

    OMXC_PRE(chain && chain->member_ports);
    if ((!(atomic_load(&chain->latency_asked) & asked) && rack_settle_ms(chain) > 0) || pthread_mutex_trylock(&g_chain_members) != 0)
    {
        rack_moved(chain, RACK_LATENCY);
        return;
    }
    atomic_fetch_and(&chain->latency_asked, ~asked);
    count = atomic_load_explicit(&chain->count, memory_order_relaxed);
    for (i = 0; i < count; i++)
        atomic_load_explicit(&chain->members[i], memory_order_relaxed)->rack_done = 0;
    for (i = 0; i < count; i++)
        rack_member_latency(chain, atomic_load_explicit(&chain->members[mode == JackCaptureLatency ? i : count - 1 - i], memory_order_relaxed),
                            mode);
    // omx-contract: atomic read: the control thread writes a rack's count under g_chain_members, which this thread holds
    OMXC_POST(count == atomic_load_explicit(&chain->count, memory_order_relaxed));
    pthread_mutex_unlock(&g_chain_members);
}

/** JACK's thread: the plugin's latency on top of what reaches the ports of the other direction.
 * PRE: arg is the instance whose client it is.
 * POST: the ports of the other side answer with a range in order, its own latency in it; none without a plugin. */
static void latency(jack_latency_callback_mode_t mode, void *arg)
{
    effect_t *effect = arg;
    jack_port_t **from, **to;
    jack_latency_range_t range, total;
    uint32_t c, from_count, to_count, own;

    OMXC_PRE(effect != NULL);
    if (!effect->clap)
        return;

    if (mode == JackCaptureLatency)
    {
        from = effect->input_ports;
        from_count = effect->in_ports;
        to = effect->output_ports;
        to_count = effect->out_ports;
    }
    else
    {
        from = effect->output_ports;
        from_count = effect->out_ports;
        to = effect->input_ports;
        to_count = effect->in_ports;
    }

    total.min = UINT32_MAX;
    total.max = 0;
    for (c = 0; c < from_count; c++)
    {
        jack_port_get_latency_range(from[c], mode, &range);
        range_widen(&total, range);
    }

    // a chain's head answers for every member, itself too: the library's sum of their latencies, between its ports
    own = atomic_load_explicit(&effect->latency_run, memory_order_relaxed);
    total = range_behind(total, own);
    for (c = 0; c < to_count; c++)
        jack_port_set_latency_range(to[c], mode, &total);
    // a chain's head: the outputs registered after its own for the chain's last member carry the same latency; skipped
    // while the control thread holds the lock, which asks JACK for the latencies again once it lets go (chain_outputs)
    if (mode == JackCaptureLatency && pthread_mutex_trylock(&g_chain_members) == 0)
    {
        const uint32_t n_out = atomic_load_explicit(&effect->chain_outputs, memory_order_relaxed);

        for (c = to_count; c < n_out; c++)
            jack_port_set_latency_range(effect->output_ports[c], mode, &total);
        pthread_mutex_unlock(&g_chain_members);
    }
    OMXC_POST(total.min >= own && total.min <= total.max);
}

/** Control thread: the figure the latency callback answers with, and a recompute so the graph asks. A client that has no
 * link yet and adds no latency asks for none: nothing in the graph changed by it, the graph asks by itself when the first
 * link is made, and a recompute holds the answer of the add for 7 ms among 24 plugins. A chain's member
 * states it to the chain instead, whose sum the head's ports answer with (chain_latency_changed); one with ports of its
 * own answers on them, asked at the next tick (rack_tick).
 * PRE: the instance has its plugin; `unlinked` says that its client was just made and has no link.
 * POST: latency_published is the plugin's figure, and in a client of its own the one its ports answer with. */
static void publish_latency(effect_t *effect, bool unlinked)
{
    uint32_t before;

    OMXC_PRE(effect->clap != NULL);
    effect->latency_published = omx_clap_host_latency(effect->clap);
    fprintf(stderr, "effect_%i: latency %u frames\n", effect->instance, effect->latency_published);
    if (effect->rack_member)
    {
        if (effect->chain)
            rack_moved(effect->chain, RACK_LATENCY);
        return;
    }
    if (effect->chain)
    {
        omx_clap_chain_member_latency_set(effect->chain->walk, effect->chain_member, effect->latency_published);
        return;
    }
    before = atomic_exchange_explicit(&effect->latency_run, effect->latency_published, memory_order_relaxed);
    // `before` too: a member that comes back to a client of its own may have answered the server with an older figure
    if (!unlinked || before || effect->latency_published)
        jack_recompute_total_latencies(effect->jack_client);
    OMXC_POST(atomic_load_explicit(&effect->latency_run, memory_order_relaxed) == effect->latency_published);
}

/* one side's auxiliary ports bound to its blocks, `frames` long each, or unbound with `frames` 0: 0, or -1 when a
 * binding is refused, the side then unbound (its ports read silence and write their scratch). Nothing is allocated or
 * freed. Control thread or the buffer-size callback, the instance not running. */
static int aux_side_bind(effect_t *effect, bool is_input, uint32_t frames)
{
    struct omx_clap_instance *clap = effect->clap;
    const uint32_t ports = is_input ? effect->aux_in_n : effect->aux_out_n;
    const uint32_t *widths = is_input ? effect->aux_in_widths : effect->aux_out_widths;
    float **bufs = is_input ? effect->aux_in_bufs : effect->aux_out_bufs;
    uint32_t p, base;

    for (p = 0, base = 0; p < ports; base += widths[p], p++)
    {
        float *const *b = frames ? &bufs[base] : NULL;
        const int bound = is_input ? omx_clap_host_bind_aux_input(clap, p, b, widths[p], frames)
                                   : omx_clap_host_bind_aux_output(clap, p, b, widths[p], frames);

        if (bound != 0)
        {
            if (frames)
                aux_side_bind(effect, is_input, 0);
            return -1;
        }
    }
    return 0;
}

/* one side's blocks made again `frames` long each and bound to its auxiliary ports, the old ones unbound and freed
 * first: 0, or -1 when memory runs out or a binding is refused, the side then unbound and holding no block */
static int aux_side_blocks(effect_t *effect, bool is_input, uint32_t frames)
{
    const uint32_t count = is_input ? effect->aux_in_count : effect->aux_out_count;
    float **bufs = is_input ? effect->aux_in_bufs : effect->aux_out_bufs;
    float **block = is_input ? &effect->aux_in_buf : &effect->aux_out_buf;
    uint32_t c;

    aux_side_bind(effect, is_input, 0);
    free(*block);
    *block = NULL;
    if (count == 0 || frames == 0)
        return 0;
    *block = calloc((size_t)count * frames, sizeof(float));
    if (!*block)
        return -1;
    for (c = 0; c < count; c++)
        bufs[c] = *block + (size_t)c * frames;
    if (aux_side_bind(effect, is_input, frames) != 0)
    {
        free(*block);
        *block = NULL;
        return -1;
    }
    return 0;
}

/* both sides' blocks `frames` long, bound (aux_side_blocks); aux_frames is `frames` when both are, 0 otherwise, and a
 * cycle longer than aux_frames passes dry */
static int aux_blocks(effect_t *effect, uint32_t frames)
{
    effect->aux_frames = 0;
    if (aux_side_blocks(effect, true, frames) != 0 || aux_side_blocks(effect, false, frames) != 0)
    {
        aux_side_blocks(effect, true, 0);
        aux_side_blocks(effect, false, 0);
        return -1;
    }
    effect->aux_frames = frames;
    return 0;
}

/* The lv2:symbol of the LV2 port behind channel `k` of a port of the instance's plugin (`aux` LAYOUT_PORT_MAIN: the
 * side's main port), for a plugin the LV2 adapter made and names by symbol (omx_clap_lv2_port_symbol: every port of the
 * plugin or none); NULL for any other plugin and for a port the description does not hold. Control thread. */
static const char *port_symbol(const effect_t *effect, bool is_input, uint32_t aux, uint32_t k)
{
    const struct omx_clap_instance *clap = effect->clap;
    const struct omx_clap_port *port = aux == LAYOUT_PORT_MAIN ? (is_input ? &clap->main_in : &clap->main_out)
                                     : aux < (is_input ? clap->aux_inputs : clap->aux_outputs) ? (is_input ? &clap->aux_in[aux] : &clap->aux_out[aux])
                                     : NULL;

    return port && k < port->channels ? omx_clap_lv2_port_symbol(clap->plugin, is_input, port->id, k) : NULL;
}

/* the JACK name of channel `k` of a port of the instance: an LV2 plugin's port symbol, the name mod-host gives the port
 * (port_symbol), and layout_port_name's for a plugin that has none */
static void port_jack_name(const effect_t *effect, char buf[LAYOUT_PORT_NAME_SIZE], bool is_input, uint32_t aux, uint32_t k)
{
    layout_port_jack_name(buf, port_symbol(effect, is_input, aux, k), is_input, aux, k);
}

/** @brief The JACK name of the instance's note port of a side: the lv2:symbol of an LV2 plugin's MIDI port, the name jalv and
 * mod-host give it (omx_clap_lv2_note_port_symbol), and midi_in or midi_out for any other plugin and for a symbol that
 * would meet another port's name. The same name at every registration and in note_input's answer. Control thread.
 * PRE: the instance has its plugin.
 * POST: a name of at least one byte, good until the plugin is destroyed. */
static const char *note_port_name(const effect_t *effect, bool is_input)
{
    const char *symbol, *name;

    OMXC_PRE(effect->clap != NULL && effect->clap->plugin != NULL);
    symbol = omx_clap_lv2_note_port_symbol(effect->clap->plugin, is_input);
    name = symbol ? symbol : is_input ? MIDI_PORT_NAME : MIDI_OUT_PORT_NAME;
    OMXC_POST(name[0] != '\0');
    return name;
}

/* the bytes a port's name takes on its client, a member's own name before it */
#define CLIENT_PORT_NAME_SIZE   (REQUESTED_CLIENT_NAME_BUF_SIZE + LAYOUT_PORT_NAME_SIZE + 1)

/** The name the instance's port `name` has on its client: `name`, or "<member>:<name>" for a member with ports of its own
 * on its chain's client, as the same plugin's ports read in a client of its own.
 * PRE: name is the port's own name.
 * POST: the name, in buf when it is longer than the port's own. */
static const char *client_port_name(const effect_t *effect, const char *name, char buf[CLIENT_PORT_NAME_SIZE])
{
    OMXC_PRE(name && name[0]);
    if (!effect->rack_member)
        return name;
    snprintf(buf, CLIENT_PORT_NAME_SIZE, "%s:%s", effect->client_name, name);
    OMXC_POST(buf[0] != '\0');
    return buf;
}

/** One side's auxiliary ports as aux_register kept them registered on the instance's client, a JACK port per channel
 * named by port_jack_name.
 * PRE: no cycle runs the instance yet.
 * POST: SUCCESS with every port made, or ERR_JACK_PORT_REGISTER. */
static int aux_ports_register(effect_t *effect, bool is_input)
{
    const uint32_t n = is_input ? effect->aux_in_n : effect->aux_out_n;
    const uint32_t *widths = is_input ? effect->aux_in_widths : effect->aux_out_widths;
    jack_port_t **jack = is_input ? effect->aux_in_ports : effect->aux_out_ports;
    uint32_t p, k, c = 0;
    char name[LAYOUT_PORT_NAME_SIZE], full[CLIENT_PORT_NAME_SIZE];

    OMXC_PRE(effect->jack_client != NULL);
    for (p = 0; p < n; p++)
        for (k = 0; k < widths[p]; k++)
        {
            port_jack_name(effect, name, is_input, p, k);
            jack[c] = jack_port_register(effect->jack_client, client_port_name(effect, name, full), JACK_DEFAULT_AUDIO_TYPE,
                                         is_input ? JackPortIsInput : JackPortIsOutput, 0);
            if (!jack[c++])
                return ERR_JACK_PORT_REGISTER;
        }
    OMXC_POST(!c || jack[c - 1]);
    return SUCCESS;
}

/* A chain's member has no client of its own, so its auxiliary ports go on the head's: <client>_aux_in_<p>_<k>, or
 * <client>_<symbol> for an LV2 plugin's (port_jack_name), so that two members' never meet. Control thread, before the member enters the walk. A port JACK will not make stays NULL, said
 * on stderr: its channel reads silence and writes nothing, and the member runs. */
static void aux_ports_on_head(effect_t *effect, jack_client_t *head)
{
    int side;

    for (side = 0; side < 2; side++)
    {
        const bool is_input = side == 0;
        const uint32_t n = is_input ? effect->aux_in_n : effect->aux_out_n;
        const uint32_t *widths = is_input ? effect->aux_in_widths : effect->aux_out_widths;
        jack_port_t **jack = is_input ? effect->aux_in_ports : effect->aux_out_ports;
        uint32_t p, k, c = 0;

        for (p = 0; p < n; p++)
            for (k = 0; k < widths[p]; k++, c++)
            {
                char short_name[LAYOUT_PORT_NAME_SIZE], name[sizeof(effect->client_name) + sizeof(short_name) + 1];

                port_jack_name(effect, short_name, is_input, p, k);
                snprintf(name, sizeof(name), "%s_%s", effect->client_name, short_name);
                jack[c] = jack_port_register(head, name, JACK_DEFAULT_AUDIO_TYPE, is_input ? JackPortIsInput : JackPortIsOutput, 0);
                if (!jack[c])
                    fprintf(stderr, "effect_%d: its auxiliary port %s cannot be made on its chain's client\n", effect->instance, name);
            }
    }
}

/** Whether the JACK this host runs on is PipeWire's: its library names itself so in its version, JACK's own does not.
 * PRE: none.
 * POST: none. */
static bool jack_is_pipewire(void)
{
    const char *version = jack_get_version_string();

    return version && strstr(version, "PipeWire");
}

/** A port that leaves its client while the client runs on, on PipeWire its links first and by themselves. PipeWire tells
 * the client to take or let go of each link's buffers, and the client answers for a port already gone with an error; the
 * server keeps the error and takes it for the failure of the node's next start, the one a change of the buffer size makes.
 * The node then stays suspended in the server's book: no other JACK client sees a port of it, a port may not be made, and
 * its cycle may stop, until the graph is reckoned again. The client cannot tell: its own view of itself says running.
 * JACK's own server has no such fault, and each unlinking there waits for a cycle: it takes the links with the port.
 * PRE: port is one of client's.
 * POST: none; a refusal is JACK's own to say. */
static void port_leave(jack_client_t *client, jack_port_t *port)
{
    OMXC_PRE(client && port && jack_port_is_mine(client, port));
    if (jack_is_pipewire() && jack_port_connected(port) > 0)
        jack_port_disconnect(client, port);
    jack_port_unregister(client, port);
}

/** A member's auxiliary ports given up by the head's client: the walk no longer runs it.
 * PRE: the ports the member holds are head's.
 * POST: none; the member still names them, aux_ports_forget ends that. */
static void aux_ports_off_head(effect_t *effect, jack_client_t *head)
{
    uint32_t c;

    OMXC_PRE(effect && head);
    for (c = 0; c < effect->aux_in_count; c++)
        if (effect->aux_in_ports[c])
            port_leave(head, effect->aux_in_ports[c]);
    for (c = 0; c < effect->aux_out_count; c++)
        if (effect->aux_out_ports[c])
            port_leave(head, effect->aux_out_ports[c]);
}

/* the instance holds no auxiliary port any more: the client they were on closed, or gave them up */
static void aux_ports_forget(effect_t *effect)
{
    if (effect->aux_in_ports)
        memset(effect->aux_in_ports, 0, effect->aux_in_count * sizeof(*effect->aux_in_ports));
    if (effect->aux_out_ports)
        memset(effect->aux_out_ports, 0, effect->aux_out_count * sizeof(*effect->aux_out_ports));
}

/* one side's auxiliary ports of the description kept, their widths and a JACK port each, then registered on the
 * instance's own client (aux_ports_register) when it has one; a member added into a chain gets them on the head's as it
 * joins (aux_ports_on_head): SUCCESS, ERR_MEMORY_ALLOCATION or ERR_JACK_PORT_REGISTER. Before jack_activate: no cycle
 * runs. */
static int aux_register(effect_t *effect, bool is_input, bool own_client)
{
    const struct omx_clap_instance *clap = effect->clap;
    const uint32_t n = is_input ? clap->aux_inputs : clap->aux_outputs;
    const struct omx_clap_port *ports = is_input ? clap->aux_in : clap->aux_out;
    jack_port_t **jack;
    uint32_t *widths;
    uint32_t p, count = 0;

    for (p = 0; p < n; p++)
        count += ports[p].channels;
    jack = calloc(count ? count : 1, sizeof(*jack));
    widths = calloc(n ? n : 1, sizeof(*widths));
    if (is_input)
    {
        effect->aux_in_ports = jack;
        effect->aux_in_widths = widths;
        effect->aux_in_bufs = calloc(count ? count : 1, sizeof(float *));
    }
    else
    {
        effect->aux_out_ports = jack;
        effect->aux_out_widths = widths;
        effect->aux_out_bufs = calloc(count ? count : 1, sizeof(float *));
    }
    if (!jack || !widths || !(is_input ? effect->aux_in_bufs : effect->aux_out_bufs))
        return ERR_MEMORY_ALLOCATION;
    for (p = 0; p < n; p++)
        widths[p] = ports[p].channels;
    if (is_input)
        effect->aux_in_count = count, effect->aux_in_n = n;
    else
        effect->aux_out_count = count, effect->aux_out_n = n;
    return own_client ? aux_ports_register(effect, is_input) : SUCCESS;
}

/* whether the description's auxiliary ports are still the ones registered at add, port by port and width by width */
static int aux_carried(const effect_t *effect)
{
    const struct omx_clap_instance *clap = effect->clap;
    uint32_t p;

    if (clap->aux_inputs != effect->aux_in_n || clap->aux_outputs != effect->aux_out_n)
        return 0;
    for (p = 0; p < effect->aux_in_n; p++)
        if (clap->aux_in[p].channels != effect->aux_in_widths[p])
            return 0;
    for (p = 0; p < effect->aux_out_n; p++)
        if (clap->aux_out[p].channels != effect->aux_out_widths[p])
            return 0;
    return 1;
}

/* A re-activation (a resize, a relayout, a restart) is a main-thread call of the plugin (CLAP's own rule) and, for an LV2
 * plugin, a lilv call on the adapter's one world (the default state is loaded at activate), and neither bears two
 * threads at a time: two effects re-activating together crashed in sord's node table (jack_lv2_e2e, the shrink). All of
 * them run on the control thread under this lock, which audio_ports takes too to read what they write. */
static pthread_mutex_t g_reactivate = PTHREAD_MUTEX_INITIALIZER;

/* omx_cycle_gate_resize's view of the auxiliary blocks: stale when an instance with auxiliary ports has them at another
 * length, made again by aux_blocks */
static int aux_stale(void *ctx, uint32_t nframes)
{
    const effect_t *effect = ctx;

    return (effect->aux_in_count || effect->aux_out_count) && nframes != effect->aux_frames;
}

static int aux_reblock(void *ctx, uint32_t nframes)
{
    return aux_blocks(ctx, nframes);
}

/* JACK's thread, its process cycle stopped while this runs: the new size recorded for the control thread's next tick
 * (resize_apply), and nothing of the plugin done here, since a deactivate and an activate are main-thread calls. Until
 * the tick applies it the cycles pass dry (process_gated): the instance is still activated for the old size. */
static int buffer_size(jack_nframes_t nframes, void *arg)
{
    effect_t *effect = arg;

    if (effect && effect->clap)
        omx_cycle_gate_resize_record(&effect->gate, nframes);
    // a chain's members run at its head's block
    chain_followers_each(effect, nframes);
    omx_clap_host_wake();       // the tick applies it (resize_apply, chain_members_reconcile)
    return 0;
}

/* JACK's thread, its process cycle stopped while this runs: the graph's rate changed. The instance is still activated at
 * the old one, so the block it runs at is recorded as buffer_size records a new one: the control thread's next tick
 * (resize_apply) activates it again at the rate JACK then reads, through the same gate; a chain's members with their
 * head. The call PipeWire's JACK makes at the client's activation, at the rate the instance was activated at, records
 * a change the tick finds nothing to do for. */
static int sample_rate(jack_nframes_t rate, void *arg)
{
    effect_t *effect = arg;
    jack_nframes_t nframes;

    (void)rate;
    if (!effect)
        return 0;
    nframes = jack_get_buffer_size(effect->jack_client);
    if (effect->clap)
        omx_cycle_gate_resize_record(&effect->gate, nframes);
    chain_followers_each(effect, nframes);
    omx_clap_host_wake();
    return 0;
}

/* the control thread's tick, before the relayout: a size buffer_size recorded applied by the gate's resize, under the
 * lock every restart and relayout holds, with the cycles shut out. Any change, a shrink too: the adapter promised the
 * plugin the activation's length (bufsz:fixedBlockLength) and refuses a cycle of another one. The auxiliary blocks,
 * which a cycle copies, are made again at the new size; an active instance, or one whose relayout waits for these blocks
 * (pending), is activated at it; one a relayout left inactive otherwise is the relayout's to activate; a plugin that
 * rescans its ports in the deactivate stays inactive, the rescan reported, for the relayout that follows. */
static void resize_apply(effect_t *effect)
{
    const struct omx_cycle_gate_blocks blocks = { aux_stale, aux_reblock, effect };
    char why[OMX_CLAP_WHY_MAX] = "";
    const double rate = jack_get_sample_rate(effect->jack_client);
    uint32_t nframes;
    int ret;

    ret = omx_cycle_gate_resize_tick(&effect->gate, effect->clap, &g_reactivate, rate, OMX_HOSTED_STAGE_ROLE_POLL_US, &blocks,
                                     &effect->pending, why, &nframes);
    // a change applied: the transport reads time at the graph's rate from now on
    if (nframes)
        atomic_store_explicit(&effect->rate, rate, memory_order_relaxed);
    switch (ret)
    {
    case OMX_CYCLE_GATE_REBLOCK_FAILED:
        fprintf(stderr, "effect_%i: its auxiliary blocks cannot be made for %u frames; it passes dry until %s\n", effect->instance,
                nframes, effect->pending.set ? "the next change of the buffer size" : "it is added again");
        break;
    case OMX_CYCLE_GATE_RESCANNED:
        // its ports changed in the deactivate: the rescan is reported (omx_clap_host_ports_rescanned), and the relayout
        // right after reads the description again and activates
        fprintf(stderr, "%s: its ports changed in the deactivate at %u frames; its relayout answers it\n", effect->clap->desc->id,
                nframes);
        break;
    case OMX_CYCLE_GATE_REFUSED:
        fprintf(stderr, "%s: it does not activate again at %u frames: %s; it passes dry\n", effect->clap->desc->id, nframes, why);
        break;
    default:
        break;
    }
}

/* a chain's member other than its head runs in the head's client, which it does not own */
static int client_borrowed(const effect_t *effect)
{
    return effect->chain && effect->chain->head != effect;
}

/** The end of an instance: its client, its plugin and what the host kept for it.
 * PRE: effect is not NULL, and no command reaches it any more.
 * POST: nothing of it is left: the slot is empty. */
static void instance_free(effect_t *effect)
{
    OMXC_PRE(effect != NULL);
    // the client goes first: no cycle can run the stage while the plugin is stopped and destroyed. A chain member's is
    // its head's: it left the chain's walk first (chain_drop)
    if (effect->jack_client && !client_borrowed(effect))
    {
        client_stopping(effect);
        jack_client_close(effect->jack_client);
    }
    if (effect->clap)
    {
        // the plugin's window goes before the plugin: clap.gui's destroy, then the host's window
        window_close(effect->clap);
        omx_clap_host_stop(effect->clap);
        omx_clap_host_close(effect->clap);
    }
    // the entry outlives the plugin made from it
    if (effect->lv2_entry)
        omx_clap_lv2_entry_release(effect->lv2_entry);
    presets_forget(effect);
    free(effect->aux_in_ports);
    free(effect->aux_out_ports);
    free(effect->aux_in_bufs);
    free(effect->aux_out_bufs);
    free(effect->aux_in_buf);
    free(effect->aux_out_buf);
    free(effect->aux_in_widths);
    free(effect->aux_out_widths);
    free(effect->outputs);
    free(effect->lv2_params);
    free(effect->clap_path);
    free(effect->gestures_open);
    free(effect->told);
    free(effect->note_ring_buf);
    if (effect->trace_ring_buf && g_note_trace)
        note_trace_drain(effect);   // what its last cycles were handed, before the ring goes
    free(effect->trace_ring_buf);
    // the port first: once it is closed the sequencer's reader no longer writes the ring
    if (effect->ump_ring_buf)
        ump_input_port_close(effect->ump_port);
    free(effect->ump_ring_buf);
    free(effect->ump_cycle);
    effect_client_set(effect, NULL);
    memset(effect, 0, sizeof(effect_t));
    OMXC_POST(effect->clap == NULL && effect->told == NULL);
}

/* the file and the plugin in it, then the core's judgment of the layout: a file or an id that isn't there is an invalid
 * URI, anything the core refuses an instantiation error, with its hosting code on stderr */
static int open_clap(const char *path, const char *id, struct omx_clap_instance **clap)
{
    struct omx_clap_binary *binary;
    char reason[256], why[OMX_CLAP_WHY_MAX];
    uint32_t count, i;
    int ret;

    binary = omx_clap_host_binary_open(path, reason, sizeof(reason));
    if (!binary)
    {
        fprintf(stderr, "%s\n", reason);
        return ERR_HOST_INVALID_URI;
    }
    count = omx_clap_host_binary_count(binary);
    for (i = 0; i < count; i++)
    {
        const clap_plugin_descriptor_t *desc = omx_clap_host_binary_descriptor(binary, i);

        if (desc && desc->id && strcmp(desc->id, id) == 0)
            break;
    }
    if (i == count)
    {
        fprintf(stderr, "no plugin %s in %s\n", id, path);
        omx_clap_host_binary_close(binary);
        return ERR_HOST_INVALID_URI;
    }
    ret = omx_clap_host_open(path, id, clap, why);
    omx_clap_host_binary_close(binary);
    if (ret != 0)
    {
        fprintf(stderr, "%s: %s\n", id, why);
        snprintf(g_add_reason, sizeof(g_add_reason), "%s", why);
        return ERR_HOST_INSTANTIATION;
    }
    return SUCCESS;
}

/* what an LV2 add looks for on the LV2 path: the bundle whose entry lists the URI, and the refusal of a bundle the
 * adapter could not read */
struct lv2_search {
    const char *uri;
    const clap_plugin_entry_t *entry;
    char why[OMX_CLAP_LV2_WHY_MAX];
};

/** A candidate bundle: its entry when it holds the plugin that is searched, whose description alone is read.
 * PRE: `ctx` is a struct lv2_search with its URI.
 * POST: 1 with the entry in the search, or 0; a bundle that could not be read leaves its code in the search. */
static int lv2_candidate(const char *bundle, void *ctx)
{
    struct lv2_search *search = ctx;
    char why[OMX_CLAP_LV2_WHY_MAX];

    OMXC_PRE(search->uri && !search->entry);
    search->entry = omx_clap_lv2_entry_of_plugin(bundle, search->uri, why);
    if (!search->entry && why[0])
    {
        fprintf(stderr, "%s: %s\n", bundle, why);
        snprintf(search->why, sizeof(search->why), "%s", why);
    }
    OMXC_POST(search->entry || !why[0] || search->why[0]);
    return search->entry != NULL;
}

/* the reason a refusal of the core names, or the adapter's own when the core saw only the plugin fail, with what the
 * adapter's names beyond its code after it ("hosting.features.missing <uri> ...": which features) */
static void lv2_reason(char why[OMX_CLAP_WHY_MAX])
{
    const char *adapter = omx_clap_lv2_last_refusal(), *detail = omx_clap_lv2_last_refusal_detail();

    if (strcmp(why, CLAP_HOST_CODE_HEADLESS_FAILED) == 0 && adapter[0])
    {
        snprintf(why, OMX_CLAP_WHY_MAX, "%s", adapter);
        snprintf(g_add_reason, sizeof(g_add_reason), "%s%s%s", adapter, detail[0] ? " " : "", detail);
    }
    else
        snprintf(g_add_reason, sizeof(g_add_reason), "%s", why);
}

/* a data bundle of the plugin's (lv2_locate_data): into the adapter's world; one that cannot be loaded is said and
 * passed over */
static int lv2_data_bundle(const char *bundle, void *ctx)
{
    (void)ctx;
    if (omx_clap_lv2_load_data(bundle) != 0)
        fprintf(stderr, "%s: the presets bundle could not be loaded\n", bundle);
    return 0;
}

/* the rate the LV2 adapter was last told, its own figure before it is told one (omx_clap_lv2_rate_set) */
static double g_lv2_rate = 48000.0;

/** The bundle on the LV2 path that holds `uri`, and the plugin in it through the adapter, judged as a CLAP plugin is. The
 * path is looked at here, once an add, so a bundle installed since the last add is found; what the look before read of a
 * manifest that has not changed since is not read again (lv2_locate.h).
 * PRE: a URI, and an effect with no plugin yet; `rate` is the graph's, or 0 when no client of this host knows it
 * (rate_known). No client of the host is used.
 * POST: SUCCESS with the plugin open in the effect; else ERR_HOST_INVALID_URI for a URI no bundle holds, or
 * ERR_HOST_INSTANTIATION for anything the path, the adapter or the core refuses, with its code on stderr and in the reply. */
static int open_lv2(const char *uri, effect_t *effect, double rate)
{
    struct lv2_search search;
    char why[OMX_CLAP_WHY_MAX];

    OMXC_PRE(uri && effect && !effect->clap);
    memset(&search, 0, sizeof(search));
    search.uri = uri;
    if (!g_lv2_ready)
    {
        fprintf(stderr, "%s: %s: the LV2 adapter is not configured\n", uri, OMX_HOSTING_NO_REALISATION);
        snprintf(g_add_reason, sizeof(g_add_reason), "%s", OMX_HOSTING_NO_REALISATION);
        return ERR_HOST_INSTANTIATION;
    }
    switch (lv2_locate_look(NULL) == 0 ? lv2_locate(uri, lv2_candidate, &search) : LV2_LOCATE_READ_FAILED)
    {
    case LV2_LOCATE_READ_FAILED:
        // a manifest's own allocation failed: a read failure, never that no bundle holds the URI
        fprintf(stderr, "%s: a manifest on the LV2 path could not be read\n", uri);
        snprintf(g_add_reason, sizeof(g_add_reason), "a manifest on the LV2 path could not be read");
        return ERR_HOST_INSTANTIATION;
    case 0:
        if (search.why[0])
        {
            // a bundle that may hold it could not be read: lilv missing, or the bundle broken
            fprintf(stderr, "%s: %s\n", uri, search.why);
            snprintf(g_add_reason, sizeof(g_add_reason), "%s", search.why);
            return ERR_HOST_INSTANTIATION;
        }
        fprintf(stderr, "%s: no bundle on the LV2 path holds it\n", uri);
        return ERR_HOST_INVALID_URI;
    default:
        break;
    }
    effect->lv2_entry = search.entry;
    // the plugin's presets in bundles of their own (the user's, a distribution's) join the world before any is listed
    if (lv2_locate_data(uri, lv2_data_bundle, NULL) == LV2_LOCATE_READ_FAILED)
        fprintf(stderr, "%s: a manifest on the LV2 path could not be read: some of its presets may not list\n", uri);
    // the rate the graph runs at, when a client of this host already knows it: an lv2:sampleRate parameter is then
    // presented at the rate the plugin is activated at, with no rescan after the activate
    if (rate > 0.0)
        omx_clap_lv2_rate_set(g_lv2_rate = rate);
    if (omx_clap_host_open_entry(search.entry, uri, &effect->clap, why) != 0)
    {
        lv2_reason(why);
        fprintf(stderr, "%s: %s\n", uri, g_add_reason);
        return ERR_HOST_INSTANTIATION;
    }
    omx_clap_host_hidden_inputs(effect->clap, 1);
    OMXC_POST(effect->clap && effect->lv2_entry);
    return SUCCESS;
}

/** An LV2 plugin opened again at the graph's rate, when it was opened before any client knew that rate and at another: its
 * lv2:sampleRate parameters are read right after this, and the rescan its activate would else ask for restarts it once it
 * runs. The first plugin of a host whose graph does not run at 48000 only.
 * PRE: open_lv2 opened it and nothing was read from it; `rate` is the graph's.
 * POST: SUCCESS with the plugin opened at `rate`, or open_lv2's error with none. */
static int lv2_at_rate(const char *uri, effect_t *effect, double rate)
{
    int error;

    OMXC_PRE(effect->clap && effect->lv2_entry && !effect->lv2_params && rate > 0.0);
    if (rate == g_lv2_rate)
        return SUCCESS;
    omx_clap_host_stop(effect->clap);
    omx_clap_host_close(effect->clap);
    omx_clap_lv2_entry_release(effect->lv2_entry);
    effect->clap = NULL;
    effect->lv2_entry = NULL;
    error = open_lv2(uri, effect, rate);
    OMXC_POST(error != SUCCESS || g_lv2_rate == rate);
    return error;
}

/* an LV2 plugin's parameters by their symbols, read once at the add: its control ports and its numeric patch:writable
 * properties (omx_clap_lv2_param_symbol), so param_set, param_get and param_info name either by its symbol */
static int lv2_params_build(effect_t *effect)
{
    struct omx_clap_instance *clap = effect->clap;
    uint32_t i, count = clap->params ? OMX_ABI_CALL(OMX_ABI_GUARD_OF(clap), "params.count", clap->params->count, clap->plugin) : 0;

    effect->lv2_params = count ? calloc(count, sizeof(lv2_param_t)) : NULL;
    if (count && !effect->lv2_params)
        return -1;
    for (i = 0; i < count; i++)
    {
        clap_param_info_t info;
        const char *symbol;
        lv2_param_t *param;

        memset(&info, 0, sizeof(info));
        if (!OMX_ABI_CALL(OMX_ABI_GUARD_OF(clap), "params.get_info", clap->params->get_info, clap->plugin, i, &info))
            return -1;
        symbol = omx_clap_lv2_param_symbol(clap->plugin, info.id);
        if (!symbol)
            continue;
        param = &effect->lv2_params[effect->lv2_params_count++];
        param->symbol = symbol;
        param->id = info.id;
        param->flags = info.flags;
        param->hold = info.default_value;
    }
    return 0;
}

static const lv2_param_t *lv2_param_by_symbol(const effect_t *effect, const char *symbol)
{
    uint32_t i;

    for (i = 0; i < effect->lv2_params_count; i++)
        if (strcmp(effect->lv2_params[i].symbol, symbol) == 0)
            return &effect->lv2_params[i];
    return NULL;
}

static const lv2_param_t *lv2_param_by_id(const effect_t *effect, clap_id id)
{
    uint32_t i;

    for (i = 0; i < effect->lv2_params_count; i++)
        if (effect->lv2_params[i].id == id)
            return &effect->lv2_params[i];
    return NULL;
}

/* the plugin's own bypass of an LV2 plugin (lv2:enabled, a bypass port) is the host's: the value that keeps the plugin
 * processing is the host's bypass off, any other value on */
static int lv2_bypass_param(const lv2_param_t *param)
{
    return param && (param->flags & CLAP_PARAM_IS_BYPASS);
}

/** The host's bypass from a value of the plugin's own bypass port, whose processing side is `lv2`'s hold.
 * PRE: `lv2` is a bypass row of `effect`, which holds a plugin.
 * POST: the host's bypass is off when `value` is on the hold's side, else on. */
static void lv2_bypass_write(const effect_t *effect, const lv2_param_t *lv2, float value)
{
    OMXC_PRE(effect->clap != NULL && lv2_bypass_param(lv2));
    omx_clap_host_bypass(effect->clap, (value > 0.5f) != (lv2->hold > 0.5));
    OMXC_POST(omx_clap_host_bypassed(effect->clap) == ((value > 0.5f) != (lv2->hold > 0.5)));
}

/** The value the plugin's own bypass port has by the host's bypass.
 * PRE: `lv2` is a bypass row of `effect`, which holds a plugin.
 * POST: the hold's side of 0 and 1 while the host's bypass is off, else the other. */
static float lv2_bypass_read(const effect_t *effect, const lv2_param_t *lv2)
{
    const int processing = lv2->hold > 0.5;
    int value;

    OMXC_PRE(effect->clap != NULL && lv2_bypass_param(lv2));
    value = omx_clap_host_bypassed(effect->clap) ? !processing : processing;
    OMXC_POST(value == 0 || value == 1);
    return value;
}

/** The plugin's own bypass port, when it has one.
 * PRE: effect is not NULL.
 * POST: a row lv2_bypass_param holds of, or NULL. */
static const lv2_param_t *lv2_bypass_of(const effect_t *effect)
{
    const lv2_param_t *own = NULL;
    uint32_t i;

    OMXC_PRE(effect != NULL);
    for (i = 0; i < effect->lv2_params_count && !own; i++)
        if (lv2_bypass_param(&effect->lv2_params[i]))
            own = &effect->lv2_params[i];
    OMXC_POST(!own || lv2_bypass_param(own));
    return own;
}

/* a write on a plugin no cycle drains yet reaches it through params.flush; one a cycle runs waits for the cycle */
static int clap_param_set(struct omx_clap_instance *clap, clap_id id, double value)
{
    struct omx_clap_param_row row;
    uint32_t state;

    if (omx_clap_host_param_row_of(clap, id, &row) != 0)
        return ERR_HOST_INVALID_PARAM_SYMBOL;
    if (!isfinite(value))
        return ERR_INVALID_OPERATION;   // both comparisons below are false for NaN: it would go through unclamped
    if (value < row.min)
        value = row.min;
    else if (value > row.max)
        value = row.max;
    if (omx_clap_host_param_write(clap, id, value) != 0)
        return ERR_INVALID_OPERATION;
    state = atomic_load(&clap->stage.state);
    if (state == OMX_CLAP_IDLE || state == OMX_CLAP_ARMED)
        omx_clap_host_param_deliver(clap);
    return SUCCESS;
}

static int clap_param_get(struct omx_clap_instance *clap, clap_id id, double *value)
{
    if (!omx_clap_host_param_readable(clap, id))
        return ERR_HOST_INVALID_PARAM_SYMBOL;
    omx_clap_host_settle(clap, QUEUE_SETTLE_US);
    if (omx_clap_host_param_read(clap, id, value) != 0)
        return ERR_HOST_INVALID_PARAM_SYMBOL;
    return SUCCESS;
}

/** A state's or a preset's file written whole or not at all: beside its name first, then moved onto it, so a disk that
 * fills up or a host that dies on the way leaves the file of the save before.
 * PRE: `path` and `data` are not NULL.
 * POST: 0, and `path` is a file of the `size` bytes of `data`; or -1, and `path` is what it was. */
static int file_replace(const char *path, const void *data, size_t size)
{
    char tmp[PATH_MAX];
    size_t written;
    FILE *file;
    int length, ret;

    OMXC_PRE(path != NULL && data != NULL);
    length = snprintf(tmp, sizeof(tmp), "%s.tmp", path);
    if (length < 0 || (size_t)length >= sizeof(tmp) || !(file = fopen(tmp, "wb")))
        return -1;
    written = fwrite(data, 1, size, file);
    ret = fclose(file) == 0 && written == size && rename(tmp, path) == 0 ? 0 : -1;
    if (ret != 0)
        unlink(tmp);
    OMXC_POST(ret != 0 || written == size);
    return ret;
}

/** Milliseconds on the clock that never steps.
 * PRE: none.
 * POST: none (a count that only grows). */
static int64_t monotonic_ms(void)
{
    struct timespec t;

    clock_gettime(CLOCK_MONOTONIC, &t);
    return (int64_t)t.tv_sec * 1000 + t.tv_nsec / 1000000;
}

/** Wait until `clap` has what the host wrote, so a save holds it: the queued parameters, and for an LV2 plugin a file or
 * value set just before (a block, the plugin's worker, its answer: Sfizz's state names a kit once it is loaded). One not
 * done at `until` on monotonic_ms is saved as the plugin has it, and stderr names it: a save that waited longer would be
 * cut off by the daemon, with the plugin's worker.
 * PRE: `clap` is not NULL.
 * POST: none (the instance is what it was; how far it came is the plugin's). */
static void save_settle(struct omx_clap_instance *clap, int effect_id, int64_t until)
{
    int64_t left;

    OMXC_PRE(clap != NULL);
    omx_clap_host_settle(clap, QUEUE_SETTLE_US);
    left = until - monotonic_ms();
    if (omx_clap_lv2_settle(clap->plugin, left > 0 ? (uint32_t)left * 1000u : 0u) != 0)
        fprintf(stderr, "effect_%d has not taken the file or value set last: saved as the plugin has it now\n", effect_id);
}

/** The plugin's state in the file `filename`. A state the plugin would not give, or a file that could not be written: the
 * save's own code, never the load's, and the file of the save before stays.
 * PRE: `clap` and `filename` are not NULL.
 * POST: SUCCESS and the file is the state; ERR_INVALID_OPERATION for a plugin without state; else
 *       OMX_REPLY_HOST_STATE_SAVE_FAILED_RESP; the file is what it was but on SUCCESS. */
static int clap_state_save(struct omx_clap_instance *clap, const char *filename)
{
    size_t length = 0;
    uint8_t *buffer;
    int ret;

    OMXC_PRE(clap != NULL && filename != NULL);
    if (!clap->state)
        return ERR_INVALID_OPERATION;

    buffer = malloc(OMX_HOSTED_STAGE_STATE_MAX_BYTES);
    if (!buffer || omx_clap_host_state_save(clap, buffer, OMX_HOSTED_STAGE_STATE_MAX_BYTES, &length) != 0)
    {
        free(buffer);
        return OMX_REPLY_HOST_STATE_SAVE_FAILED_RESP;
    }

    ret = file_replace(filename, buffer, length) == 0 ? SUCCESS : OMX_REPLY_HOST_STATE_SAVE_FAILED_RESP;
    free(buffer);
    OMXC_POST(ret == SUCCESS || ret == OMX_REPLY_HOST_STATE_SAVE_FAILED_RESP);
    return ret;
}

static int clap_state_load(struct omx_clap_instance *clap, const char *filename)
{
    size_t length;
    uint8_t *buffer;
    FILE *file;
    int ok;

    if (!clap->state)
        return ERR_INVALID_OPERATION;

    file = fopen(filename, "rb");
    if (!file)
        return ERR_HOST_CANT_LOAD_STATE;

    // one byte past the largest state: a file of exactly that many loads, as clap_state_save writes it, and a longer one
    // is refused rather than loaded cut
    buffer = malloc(OMX_HOSTED_STAGE_STATE_MAX_BYTES + 1u);
    if (!buffer)
    {
        fclose(file);
        return ERR_HOST_CANT_LOAD_STATE;
    }
    length = fread(buffer, 1, OMX_HOSTED_STAGE_STATE_MAX_BYTES + 1u, file);
    ok = !ferror(file) && length <= OMX_HOSTED_STAGE_STATE_MAX_BYTES;
    fclose(file);

    if (ok)
        ok = omx_clap_host_state_load(clap, buffer, length) == 0;
    free(buffer);
    return ok ? SUCCESS : ERR_HOST_CANT_LOAD_STATE;
}

/* The lane's width asked of an inactive plugin (request_layout): -c channels on each main port, mono or stereo, the
 * input asked only when `has_input` (the plugin declared one at add; its JACK inputs after). 0 applied,
 * OMX_CLAP_LAYOUT_DECLARED when the plugin keeps its declared layout (the ports carry it as it is), -1 refused with
 * `why`; the description is read again either way. */
static int lane_request(struct omx_clap_instance *clap, int has_input, char why[OMX_CLAP_WHY_MAX])
{
    clap_audio_port_configuration_request_t reqs[2];
    const char *type = g_lane_channels == 1 ? CLAP_PORT_MONO : CLAP_PORT_STEREO;
    uint32_t n = 0;

    memset(reqs, 0, sizeof(reqs));
    if (has_input)
    {
        reqs[n].is_input = true;
        reqs[n].channel_count = g_lane_channels;
        reqs[n].port_type = type;
        n++;
    }
    reqs[n].is_input = false;
    reqs[n].channel_count = g_lane_channels;
    reqs[n].port_type = type;
    n++;
    return omx_clap_host_request_layout(clap, reqs, n, why);
}

/*
 * A ports rescan the tick reported, once per report: the plugin's layout may have moved, and only an inactive plugin
 * is asked. The instance is unpublished and deactivated, its cycles shut out of it until it is armed again or left
 * inactive (omx_cycle_gate_deactivate; a restart whose deactivate made the rescan left it inactive
 * already), the lane's width asked again (lane_request, which reads the description again whatever the plugin
 * answers), and the instance activated again with its audio role as it was when its main ports are still the JACK
 * ports registered at add. A description those ports do not carry, or one refused, leaves it deactivated, its audio
 * passing dry, said on stderr; its next rescan asks again. Relayouts on consecutive ticks that find the main layout
 * unchanged (a plugin rescanning in every activate) stop at RELAYOUT_UNCHANGED_MAX, said once, while the instance is
 * active; an inactive one is always answered. An RT that does not stop in time leaves the report for the next tick.
 */
static void ports_relayout(effect_t *effect)
{
    struct omx_clap_instance *clap = effect->clap;
    char why[OMX_CLAP_WHY_MAX] = "";
    pthread_t thread;
    int held, unchanged;
    uint32_t in_channels, channels, in_kind, out_kind;

    if (omx_clap_host_ports_rescanned(clap))
        effect->relayout_pending = 1;
    if (!effect->relayout_pending)
        return;
    if (effect->relayout_tick + 1 != g_idle_ticks)
        effect->relayouts_unchanged = 0;
    effect->relayout_tick = g_idle_ticks;
    if (clap->active && effect->relayouts_unchanged >= RELAYOUT_UNCHANGED_MAX)
    {
        if (effect->relayouts_unchanged++ == RELAYOUT_UNCHANGED_MAX)
            fprintf(stderr, "%s: %u relayouts in a row found its layout unchanged; its ports rescans go unanswered while it "
                    "keeps making them\n", clap->desc->id, RELAYOUT_UNCHANGED_MAX);
        effect->relayout_pending = 0;
        return;
    }
    // the audio role this thread gives back: only the control thread writes it (JACK's thread names its own in the
    // slot, which the role keeps whatever is given back); read again after the stop below, when one set since holds it
    thread = clap->audio_thread;
    held = clap->audio_role_held;
    in_channels = clap->in_channels;
    channels = clap->channels;
    in_kind = clap->main_in.kind;
    out_kind = clap->main_out.kind;
    pthread_mutex_lock(&g_reactivate);
    // the cycles stop the stage, then are shut out of the instance until it is armed again or left inactive
    if (omx_cycle_gate_deactivate(&effect->gate, clap, OMX_HOSTED_STAGE_ROLE_POLL_US, OMX_HOSTED_STAGE_ROLE_TIMEOUT_US) != 0)
    {
        pthread_mutex_unlock(&g_reactivate);
        return;
    }
    effect->relayout_pending = 0;
    // from here to the arm the audio role is this thread's to give back; the stop released it, so a role held now is
    // one set since, the newest
    // a relayout still waiting on its blocks keeps the audio role it saved; every outcome below decides again, and only
    // the short-block one waits again
    if (clap->audio_role_held)
    {
        thread = clap->audio_thread;
        held = 1;
    }
    else if (effect->pending.set)
    {
        thread = effect->pending.thread;
        held = effect->pending.held;
    }
    effect->pending.set = 0;
    if (lane_request(clap, effect->in_ports != 0, why) < 0)
        fprintf(stderr, "%s: its layout after the ports rescan is refused: %s; it passes dry\n", clap->desc->id, why);
    else if (clap->in_channels != effect->in_ports || clap->channels != effect->out_ports)
        fprintf(stderr, "%s: its main ports are now %u in and %u out, not the %u and %u it was added with; it passes dry until it "
                "is added again\n", clap->desc->id, clap->in_channels, clap->channels, effect->in_ports, effect->out_ports);
    else if (!aux_carried(effect))
        fprintf(stderr, "%s: its auxiliary ports are now %u in and %u out, not the ones it was added with; it passes dry until "
                "it is added again\n", clap->desc->id, clap->aux_inputs, clap->aux_outputs);
    // a description read again drops the bindings of a side whose auxiliary ports moved: the blocks are bound again
    else if (aux_side_bind(effect, true, effect->aux_frames) != 0 || aux_side_bind(effect, false, effect->aux_frames) != 0)
        fprintf(stderr, "%s: its auxiliary ports refuse their blocks after the ports rescan; it passes dry\n", clap->desc->id);
    else if ((effect->aux_in_count || effect->aux_out_count) && effect->aux_frames < jack_get_buffer_size(effect->jack_client))
    {
        // the buffer size grew and its callback has not made the blocks yet: an activation now is refused for them, the
        // callback activates once it has
        effect->pending.set = 1;
        effect->pending.thread = thread;
        effect->pending.held = held;
    }
    else if (omx_clap_host_activate(clap, jack_get_sample_rate(effect->jack_client), jack_get_buffer_size(effect->jack_client), why) != 0)
        fprintf(stderr, "%s: it does not activate again after the ports rescan: %s; it passes dry\n", clap->desc->id, why);
    else
    {
        // unpublish and stop released the audio role: the process thread's is given back
        if (held)
            omx_clap_host_set_audio_thread(clap, thread);
        omx_clap_host_arm(clap);
    }
    unchanged = clap->in_channels == in_channels && clap->channels == channels && clap->main_in.kind == in_kind
                && clap->main_out.kind == out_kind;
    effect->relayouts_unchanged = unchanged ? effect->relayouts_unchanged + 1 : 0;
    omx_cycle_gate_open(&effect->gate);
    pthread_mutex_unlock(&g_reactivate);
}

/** Queued writes no cycle takes: delivered by this thread once QUEUE_SETTLE_US has passed without one. The tick never
 * waits for the cycle: a controller that sets many plugins would pay one sound period for each (plugin-hostd#198).
 * PRE: effect is not NULL and holds a plugin.
 * POST: queued_since is 0 with nothing queued, else when the writes no cycle has run on since were first seen. */
static void queued_writes_tick(effect_t *effect)
{
    struct omx_clap_instance *clap;
    uint32_t runs;
    int64_t now;

    OMXC_PRE(effect != NULL && effect->clap != NULL);
    clap = effect->clap;
    if (!clap->active || omx_clap_queue_pending(&clap->stage.queue) == 0)
    {
        effect->queued_since = 0;
        return;
    }
    runs = atomic_load(&clap->stage.h.runs);
    now = monotonic_ms();
    if (effect->queued_since == 0 || runs != effect->queued_runs)
    {
        effect->queued_since = now;
        effect->queued_runs = runs;
    }
    else if (now - effect->queued_since >= QUEUE_SETTLE_US / 1000)
    {
        omx_clap_host_settle(clap, 0);
        effect->queued_since = 0;
    }
    OMXC_POST(effect->queued_since >= 0);
}

/** The control thread's tick of one effect: what the plugin asked of the host, its log, a block size JACK changed to
 * (resize_apply), a restart, the writes no cycle took. A restart or a resize stopped by a ports rescan is the relayout's
 * to answer (ports_relayout, right after, which so sees the new size); a failed restart is said on stderr.
 * PRE: effect has its plugin.
 * POST: none (the plugin may ask again at any moment). */
static void clap_idle(effect_t *effect)
{
    struct omx_clap_instance *clap = effect->clap;
    const char *log;
    int restart;

    OMXC_PRE(clap != NULL);
    restart = omx_clap_host_tick(clap);
    log = omx_clap_host_log_take(clap);
    if (effect->trace_ring_buf)
        note_trace_drain(effect);

    if (log)
        fprintf(stderr, "%s: %s\n", clap->desc->id, log);
    resize_apply(effect);
    if (restart && clap->active)
    {
        int restarted;

        // the cycles keep running: they stop the stage, then are shut out across the deactivate (omx_cycle_gate_restart),
        // and a buffer-size re-activation waits
        pthread_mutex_lock(&g_reactivate);
        restarted = omx_cycle_gate_restart(&effect->gate, clap, OMX_HOSTED_STAGE_ROLE_POLL_US, OMX_HOSTED_STAGE_ROLE_TIMEOUT_US);
        pthread_mutex_unlock(&g_reactivate);
        if (restarted == OMX_CLAP_RESTART_RESCANNED)
            effect->relayout_pending = 1;
        else if (restarted != 0)
            fprintf(stderr, "%s: its restart failed\n", clap->desc->id);
    }
    queued_writes_tick(effect);
}

static int parse_param_id(const char *control_symbol, clap_id *id)
{
    char *end;
    unsigned long value;

    if (!control_symbol || control_symbol[0] < '0' || control_symbol[0] > '9')
        return -1;
    value = strtoul(control_symbol, &end, 10);
    if (*end != '\0' || value >= CLAP_INVALID_ID)
        return -1;
    *id = (clap_id)value;
    return 0;
}

/* the symbol an output answers to: the name with every character outside [A-Za-z0-9_] mapped to '_', a '_' before a
 * leading digit, and _<channel> from 0 when the meter has more than one channel (`channel` -1 when it has one) */
static void output_symbol(char *symbol, size_t size, const char *name, int channel)
{
    size_t i, n = 0;

    if (name[0] >= '0' && name[0] <= '9')
        symbol[n++] = '_';
    for (i = 0; name[i] != '\0' && n + 1 < size; i++)
    {
        const char c = name[i];
        const int keep = (c >= 'A' && c <= 'Z') || (c >= 'a' && c <= 'z') || (c >= '0' && c <= '9') || c == '_';

        symbol[n++] = keep ? c : '_';
    }
    symbol[n] = '\0';
    if (channel >= 0)
        snprintf(symbol + n, size - n, "_%d", channel);
}

/* whatever else answers to `symbol` on this instance: a parameter, by its id or :bypass, or an output derived already */
static int symbol_owner(const effect_t *effect, const char *symbol, char *owner, size_t size)
{
    clap_id id;
    uint32_t i;

    if (strcmp(symbol, BYPASS_PORT_SYMBOL) == 0 ||
        (parse_param_id(symbol, &id) == 0 && omx_clap_host_param_readable(effect->clap, id)))
    {
        snprintf(owner, size, "parameter %s", symbol);
        return 1;
    }
    for (i = 0; i < effect->outputs_count; i++)
    {
        const output_t *output = &effect->outputs[i];

        if (strcmp(output->symbol, symbol) != 0)
            continue;
        if (output->gain_adjustment)
            snprintf(owner, size, "the gain adjustment");
        else
            snprintf(owner, size, "meter %u \"%s\" channel %u", output->meter, output->name, output->channel);
        return 1;
    }
    return 0;
}

static int output_add(effect_t *effect, const char *name, int gain_adjustment, clap_id meter, uint32_t channel, uint32_t channels,
                      const meter_tap_t *tap)
{
    char symbol[OUTPUT_SYMBOL_SIZE], owner[CLAP_NAME_SIZE + 64];
    output_t *outputs, *output;

    if (gain_adjustment)
        snprintf(symbol, sizeof(symbol), "%s", GAIN_ADJUSTMENT_SYMBOL);
    else
        output_symbol(symbol, sizeof(symbol), name, channels > 1 ? (int)channel : -1);

    if (symbol_owner(effect, symbol, owner, sizeof(owner)))
    {
        if (gain_adjustment)
            fprintf(stderr, "%s: the gain adjustment derives %s, the symbol of %s\n", effect->clap->desc->id, symbol, owner);
        else
            fprintf(stderr, "%s: meter %u \"%s\" channel %u derives %s, the symbol of %s\n",
                    effect->clap->desc->id, meter, name, channel, symbol, owner);
        return -1;
    }

    outputs = realloc(effect->outputs, (effect->outputs_count + 1) * sizeof(output_t));
    if (!outputs)
        return -1;
    effect->outputs = outputs;
    output = &outputs[effect->outputs_count++];
    memset(output, 0, sizeof(output_t));
    memcpy(output->symbol, symbol, sizeof(symbol));
    snprintf(output->name, sizeof(output->name), "%s", name);
    output->gain_adjustment = gain_adjustment;
    output->meter = meter;
    output->channel = channel;
    output->channels = channels;
    if (tap)
        output->tap = *tap;
    return 0;
}

/* an LV2 plugin's read-only parameter, an output control port, monitored by its lv2:symbol */
static int output_param_add(effect_t *effect, const lv2_param_t *param)
{
    output_t *outputs, *output;

    outputs = realloc(effect->outputs, (effect->outputs_count + 1) * sizeof(output_t));
    if (!outputs)
        return -1;
    effect->outputs = outputs;
    output = &outputs[effect->outputs_count++];
    memset(output, 0, sizeof(output_t));
    snprintf(output->symbol, sizeof(output->symbol), "%s", param->symbol);
    snprintf(output->name, sizeof(output->name), "%s", param->symbol);
    output->param = 1;
    output->meter = param->id;
    output->channels = 1;
    return 0;
}

/* control thread, at load: the plugin's clap.meters/1, else its clap.gain-adjustment-metering/0, each value an output
 * symbol (docs/meters.md). A meter that can't be read or a symbol that is taken refuses the plugin. */
static int outputs_build(effect_t *effect)
{
    const clap_plugin_t *plugin = effect->clap->plugin;
    const clap_plugin_meters_t *meters = OMX_ABI_CALL(NULL, "get_extension", plugin->get_extension, plugin, CLAP_EXT_METERS);
    const clap_plugin_gain_adjustment_metering_t *gain_adjustment;
    clap_meter_info_t info;
    uint32_t count, i, c;

    if (meters && meters->count && meters->get_info && meters->get_values)
    {
        effect->meters = meters;
        count = OMX_ABI_CALL(NULL, "meters.count", meters->count, plugin);
        for (i = 0; i < count; i++)
        {
            memset(&info, 0, sizeof(info));
            if (!OMX_ABI_CALL(NULL, "meters.get_info", meters->get_info, plugin, i, &info))
            {
                fprintf(stderr, "%s: meter %u has no info\n", effect->clap->desc->id, i);
                return -1;
            }
            info.name[sizeof(info.name) - 1] = '\0';
            if (info.name[0] == '\0' || info.channel_count == 0 || info.channel_count > METER_CHANNELS_MAX)
            {
                fprintf(stderr, "%s: meter %u \"%s\" has %u channels\n", effect->clap->desc->id, info.id, info.name, info.channel_count);
                return -1;
            }
            {
                meter_tap_t tap;

                memset(&tap, 0, sizeof(tap));
                tap.gain_reduction = info.kind == CLAP_METER_KIND_GAIN_REDUCTION;
                tap.held = (info.flags & OMX_CLAP_METER_IS_HELD) != 0;
                for (c = 0; c < info.channel_count; c++)
                    if (output_add(effect, info.name, 0, info.id, c, info.channel_count, &tap) != 0)
                        return -1;
                // the plugin's clip word, one more value of the read after the channels: an output of its own, lit until cleared
                if ((info.flags & OMX_CLAP_METER_HAS_CLIP) && info.kind == CLAP_METER_KIND_LEVEL)
                {
                    char clip_name[CLAP_NAME_SIZE + 8];

                    snprintf(clip_name, sizeof(clip_name), "%s clip", info.name);
                    tap.clip_word = 1;
                    if (output_add(effect, clip_name, 0, info.id, info.channel_count, 1, &tap) != 0)
                        return -1;
                }
                for (c = 0; c < effect->outputs_count; c++)
                    if (!effect->outputs[c].gain_adjustment && !effect->outputs[c].param && effect->outputs[c].meter == info.id)
                        effect->outputs[c].capacity = info.channel_count + (tap.clip_word ? 1u : 0u);
            }
        }
        return 0;
    }

    if (effect->lv2_entry)
    {
        // an LV2 plugin's output control ports, by their symbols, as mod-host monitors them
        for (i = 0; i < effect->lv2_params_count; i++)
            if ((effect->lv2_params[i].flags & CLAP_PARAM_IS_READONLY) && output_param_add(effect, &effect->lv2_params[i]) != 0)
                return -1;
        return 0;
    }

    gain_adjustment = OMX_ABI_CALL(NULL, "get_extension", plugin->get_extension, plugin, CLAP_EXT_GAIN_ADJUSTMENT_METERING);
    if (gain_adjustment && gain_adjustment->get)
    {
        if (output_add(effect, GAIN_ADJUSTMENT_SYMBOL, 1, CLAP_INVALID_ID, 0, 1, NULL) != 0)
            return -1;
        effect->gain_adjustment = gain_adjustment;
    }
    return 0;
}

/* the connection the command being run came in on (effects_connection) */
static meter_conn_t g_connection = { -1, 0 };

static int floats_differ(float a, float b)
{
    return fabsf(a - b) >= FLT_EPSILON;
}

/* the feedback words for what a plugin does with its parameters by itself: mod-host's param_set line for a value it
 * moved, and param_gesture <N> <param> begin|end for its user's hold of a control, the shape FreeMixer/plugin-hostd#47
 * proposes for plugin-hostd's vocabulary */
#define PARAM_SET_FEEDBACK      "param_set %i %s %f"
#define PARAM_GESTURE_FEEDBACK  "param_gesture %i %s %s"
/* the parameter events taken per batch, and the values one batch holds back to send the last of each */
#define PARAM_EVENTS_BATCH      64
/* the least move a param_set line shows: half of the last digit it carries (%f) */
#define PARAM_LINE_STEP         5e-7
/* a load's values are looked at in the next tick, and again as the plugin runs: one that takes a load in its next block
 * and has its worker's answer in the two after holds it all once it has run this many. A tick is asked for that long,
 * LOAD_LOOK_MS at most: past that no block runs, and the look waits for the tick that finds one has */
#define LOAD_LANDS_RUNS         4u
#define LOAD_LOOK_MS            2000
enum { LOAD_LOOK_NONE, LOAD_LOOK_NOW, LOAD_LOOK_AGAIN };

/* what a feedback line names a parameter by: an LV2 control port's symbol, else the CLAP id in decimal */
static const char *param_name(const effect_t *effect, clap_id id, char *buf, size_t size)
{
    const lv2_param_t *lv2 = effect->lv2_entry ? lv2_param_by_id(effect, id) : NULL;

    if (lv2 && lv2->symbol)
        return lv2->symbol;
    snprintf(buf, size, "%u", id);
    return buf;
}

/** Tell the controllers on the feedback port a value that moved.
 * PRE: effect is not NULL.
 * POST: none: there may be no controller. */
static void param_set_feedback(const effect_t *effect, clap_id id, double value)
{
    char line[128], name[16];

    OMXC_PRE(effect != NULL);
    (void)phd_number_print(line, sizeof(line), PARAM_SET_FEEDBACK, effect->instance, param_name(effect, id, name, sizeof(name)), value);
    socket_send_feedback(line);
}

/** The table's row of a parameter, `at` tried first: a walk in the roster's own order finds each at once.
 * PRE: effect is not NULL.
 * POST: the row, or NULL when the parameter is none of the table's. */
static param_told_t *param_told_of(effect_t *effect, clap_id id, uint32_t at)
{
    uint32_t i;

    OMXC_PRE(effect != NULL);
    if (at < effect->told_n && effect->told[at].id == id)
        return &effect->told[at];
    for (i = 0; i < effect->told_n && effect->told[i].id != id; i++)
        ;
    OMXC_POST(i == effect->told_n || effect->told[i].id == id);
    return i < effect->told_n ? &effect->told[i] : NULL;
}

/** The controllers know this value of a row: a line told it, or one of them set it.
 * PRE: effect is not NULL.
 * POST: none: a parameter that is no row has no value here. */
static void param_told(effect_t *effect, clap_id id, double value)
{
    param_told_t *row;

    OMXC_PRE(effect != NULL);
    row = param_told_of(effect, id, UINT32_MAX);
    if (row)
        row->value = value;
}

/** Make the table of the rows' values, or make it again after the plugin's rows changed: one walk of the plugin's
 * parameters. A row it had keeps its value; a new row was never told, and neither was any when events were dropped
 * before the first table. A plugin whose parameters do not read keeps the table it had.
 * PRE: effect is not NULL and holds a plugin.
 * POST: the table is made. */
static void param_told_make(effect_t *effect)
{
    struct omx_clap_param_row *rows = NULL;
    param_told_t *made;
    int n, i, known;

    OMXC_PRE(effect != NULL && effect->clap != NULL);
    known = !effect->told_made && omx_clap_host_param_events_dropped(effect->clap) == effect->param_events_dropped;
    n = omx_clap_host_param_roster(effect->clap, &rows, NULL);
    made = n > 0 ? calloc((size_t)n, sizeof(*made)) : NULL;
    if (made || n == 0)
    {
        for (i = 0; i < n; i++)
        {
            const param_told_t *had = param_told_of(effect, rows[i].id, (uint32_t)i);

            made[i].id = rows[i].id;
            if (had)
                made[i].value = had->value;
            else if (!known || omx_clap_host_param_read(effect->clap, rows[i].id, &made[i].value) != 0)
                made[i].value = NAN;
        }
        free(effect->told);
        effect->told = made;
        effect->told_n = (uint32_t)n;
    }
    free(rows);
    effect->told_made = 1;
    OMXC_POST(effect->told_made);
}

/** A value the plugin moved by itself, told as it says it.
 * PRE: effect is not NULL.
 * POST: none: there may be no controller. */
static void param_moved(effect_t *effect, clap_id id, double value)
{
    OMXC_PRE(effect != NULL);
    param_set_feedback(effect, id, value);
    param_told(effect, id, value);
}

/** Tell the controllers each row whose value is no longer the one they know, as the plugin reads it now.
 * PRE: effect is not NULL and holds a plugin.
 * POST: none: there may be no controller. */
static void param_values_tell(effect_t *effect)
{
    double value;
    uint32_t i;

    OMXC_PRE(effect != NULL && effect->clap != NULL);
    OMXC_INVARIANT((effect->told != NULL) == (effect->told_n > 0));
    for (i = 0; i < effect->told_n; i++)
    {
        if (omx_clap_host_param_read(effect->clap, effect->told[i].id, &value) != 0 || !isfinite(value) ||
            fabs(value - effect->told[i].value) < PARAM_LINE_STEP)
            continue;
        param_set_feedback(effect, effect->told[i].id, value);
        effect->told[i].value = value;
    }
}

/** A state or a preset is about to be loaded: from here on a value that differs from what the controllers know is told.
 * PRE: effect is not NULL and holds a plugin.
 * POST: the table is made and the next tick looks at the values. */
static void param_values_load(effect_t *effect)
{
    OMXC_PRE(effect != NULL && effect->clap != NULL);
    if (!effect->told_made)
        param_told_make(effect);
    effect->load_look = LOAD_LOOK_NOW;
    effect->load_run = atomic_load_explicit(&effect->clap->stage.h.runs, memory_order_relaxed);
    effect->load_until = monotonic_ms() + LOAD_LOOK_MS;
    OMXC_POST(effect->told_made && effect->load_look == LOAD_LOOK_NOW);
}

/** Control thread, at the idle rate, after the plugin's own events: the values nothing told yet. A load moved them, or
 * the plugin asked for its values to be read again (params.rescan), which is all it says of a program its user picked in
 * its own window.
 * PRE: effect is not NULL and holds a plugin.
 * POST: a load past its first look waits only for blocks the plugin has not run yet. */
static void param_values_notify(effect_t *effect)
{
    uint32_t rescan, runs;
    int look;

    OMXC_PRE(effect != NULL && effect->clap != NULL);
    rescan = omx_clap_host_params_rescanned(effect->clap);
    runs = atomic_load_explicit(&effect->clap->stage.h.runs, memory_order_relaxed);
    look = (rescan & (CLAP_PARAM_RESCAN_VALUES | CLAP_PARAM_RESCAN_ALL)) != 0;
    if (rescan & (CLAP_PARAM_RESCAN_INFO | CLAP_PARAM_RESCAN_ALL))
        param_told_make(effect);
    if (effect->load_look == LOAD_LOOK_NOW || (effect->load_look == LOAD_LOOK_AGAIN && runs != effect->load_seen))
    {
        look = 1;
        effect->load_seen = runs;
        effect->load_look = runs - effect->load_run < LOAD_LANDS_RUNS ? LOAD_LOOK_AGAIN : LOAD_LOOK_NONE;
    }
    if (look)
        param_values_tell(effect);
    OMXC_POST(effect->load_look != LOAD_LOOK_NOW);
}

static void param_gesture_feedback(const effect_t *effect, clap_id id, int begin)
{
    char line[128], name[16];

    snprintf(line, sizeof(line), PARAM_GESTURE_FEEDBACK, effect->instance, param_name(effect, id, name, sizeof(name)),
             begin ? "begin" : "end");
    socket_send_feedback(line);
}

/* a gesture of the plugin as the feedback port carries it: a begin and its end, always in pairs. A begin opens the
 * parameter's gesture (a second begin on one already open says nothing more), an end closes it; an end with no open
 * gesture says nothing, since the begin it answers never went out or its end did already. A begin that cannot be
 * kept for want of memory is not sent, so its end is not either. */
static void param_gesture_notify(effect_t *effect, clap_id id, int begin)
{
    uint32_t j;

    for (j = 0; j < effect->gestures_open_count && effect->gestures_open[j] != id; j++)
        ;
    if (begin)
    {
        if (j < effect->gestures_open_count)
            return;
        if (effect->gestures_open_count == effect->gestures_open_cap)
        {
            const uint32_t cap = effect->gestures_open_cap ? 2u * effect->gestures_open_cap : 8u;
            clap_id *grown = realloc(effect->gestures_open, cap * sizeof(*grown));

            if (!grown)
                return;
            effect->gestures_open = grown;
            effect->gestures_open_cap = cap;
        }
        effect->gestures_open[effect->gestures_open_count++] = id;
    }
    else
    {
        if (j == effect->gestures_open_count)
            return;
        effect->gestures_open[j] = effect->gestures_open[--effect->gestures_open_count];
    }
    param_gesture_feedback(effect, id, begin);
}

/** Control thread, at the idle rate: the values the plugin moved by itself, the last of each parameter per batch, and its
 * gestures, in order (a value held back goes out before a gesture on the same parameter). Only a row is reported: a
 * read-only parameter is an output, monitor_output's. When the library dropped events for want of room, every value the
 * controllers do not know goes out as the plugin reads it now, so they miss no final value, and every gesture still
 * open is ended, so a controller is not left holding one whose end was among the dropped (a gesture the plugin still
 * holds reads as let go; the plugin's next begin opens it again). An instance's first tick makes the table of what the
 * controllers know, before it tells anything.
 * PRE: effect is not NULL and holds a plugin.
 * POST: the table is made. */
static void param_events_notify(effect_t *effect)
{
    struct omx_clap_param_event ev[PARAM_EVENTS_BATCH];
    param_told_t held[PARAM_EVENTS_BATCH];
    uint32_t dropped, n, i, j, k;

    OMXC_PRE(effect != NULL && effect->clap != NULL);
    dropped = omx_clap_host_param_events_dropped(effect->clap);
    if (!effect->told_made)
        param_told_make(effect);
    while ((n = omx_clap_host_param_events_take(effect->clap, ev, PARAM_EVENTS_BATCH)) > 0)
    {
        k = 0;
        for (i = 0; i < n; i++)
        {
            if (!omx_clap_host_param_is_row(effect->clap, ev[i].id))
                continue;
            if (ev[i].kind == OMX_CLAP_PARAM_EVENT_VALUE)
            {
                for (j = 0; j < k && held[j].id != ev[i].id; j++)
                    ;
                held[j].id = ev[i].id;
                held[j].value = ev[i].value;
                k += j == k;
                continue;
            }
            for (j = 0; j < k && held[j].id != ev[i].id; j++)
                ;
            if (j < k)
            {
                param_moved(effect, held[j].id, held[j].value);
                held[j] = held[--k];
            }
            param_gesture_notify(effect, ev[i].id, ev[i].kind == OMX_CLAP_PARAM_EVENT_GESTURE_BEGIN);
        }
        for (j = 0; j < k; j++)
            param_moved(effect, held[j].id, held[j].value);
    }
    if (dropped != effect->param_events_dropped)
    {
        effect->param_events_dropped = dropped;
        param_values_tell(effect);
        while (effect->gestures_open_count > 0)
            param_gesture_notify(effect, effect->gestures_open[effect->gestures_open_count - 1], 0);
    }
    OMXC_POST(effect->told_made);
}

/* control thread: a monitor that ends. Nothing reads it again, and what the reader kept of it (a held reduction, a lit clip
 * word) starts again if it is ever set */
static void output_stop(output_t *output)
{
    output->monitored = 0;
    output->notified = 0;
    meter_tap_reset(&output->tap);
}

/* control thread, at the idle rate: each monitored output whose value moved, and the first value of one just monitored,
 * goes out as output_set on the feedback socket; a move is mod-host's for an output port, FLT_EPSILON or more.
 * Only a monitored output is read, once per tick (METER_READ_HZ, omx-dsp's declared host read rate): the plugin holds
 * its meter between two reads and the reader steps and latches what it got (meter_reader.h). A monitor whose
 * connection has ended is stopped before it is read. */
static void outputs_notify_at(effect_t *effect, double now_s)
{
    double values[METER_CHANNELS_MAX + 1];
    clap_id read_meter = CLAP_INVALID_ID;
    uint32_t have = 0;
    int read = 0;
    uint32_t i;
    const double rate = atomic_load_explicit(&effect->rate, memory_order_relaxed);

    for (i = 0; i < effect->outputs_count; i++)
    {
        output_t *output = &effect->outputs[i];
        float value;

        if (!output->monitored)
            continue;
        if (!meter_conn_alive(&output->tap.owner))
        {
            output_stop(output);
            continue;
        }
        if (output->gain_adjustment)
        {
            const uint32_t bits = atomic_load_explicit(&effect->gain_adjustment_bits, memory_order_relaxed);

            atomic_fetch_add_explicit(&effect->meter_reads, 1, memory_order_relaxed);
            memcpy(&value, &bits, sizeof(value));
        }
        else if (output->param)
        {
            double v;

            atomic_fetch_add_explicit(&effect->meter_reads, 1, memory_order_relaxed);
            if (omx_clap_host_param_read(effect->clap, output->meter, &v) != 0)
                continue;
            value = (float)v;
        }
        else
        {
            if (!read || output->meter != read_meter)
            {
                atomic_fetch_add_explicit(&effect->meter_reads, 1, memory_order_relaxed);
                read = 1;
                read_meter = output->meter;
                have = OMX_ABI_CALL(OMX_ABI_GUARD_OF(effect->clap), "meters.get_values", effect->meters->get_values,
                                    effect->clap->plugin, output->meter, values, output->capacity);
            }
            if (output->channel >= have)
                continue;
            value = meter_tap_value(&output->tap, values[output->channel], now_s, rate);
        }
        if (output->notified && !floats_differ(output->value, value))
            continue;
        if (host_dispatch_output_set(effect->instance, output->symbol, value) < 0)
            continue;
        output->value = value;
        output->notified = 1;
    }
}

static void outputs_notify(effect_t *effect)
{
    outputs_notify_at(effect, meter_reader_now_s());
}

static void state_filename(char *buffer, size_t size, const char *dir, int instance)
{
    snprintf(buffer, size, "%s/effect_%i%s", dir, instance, STATE_FILE_SUFFIX);
}


/* one-contract 10.1 step 3: the layout of an instance after init and before activate, recorded on it, against its pin;
 * 0 when it matches or no pin was expected. The record is what the instance's presets and pin_layout name it by: the
 * plugin, which a patch it loads later does not change (plugin-hostd#27: a plugin may rename its parameters with its
 * patch). A layout that cannot be read is refused only when a pin was expected. */
static int layout_record(effect_t *effect, const char *pin, const char *id)
{
    if (layout_pin_write(OMX_ABI_GUARD_OF(effect->clap), effect->clap->plugin, effect->clap->params, NULL, NULL,
                         effect->layout) != 0)
    {
        effect->layout[0] = '\0';
        if (!pin[0])
            return 0;
        fprintf(stderr, "%s: its parameter layout cannot be read\n", id);
        return -1;
    }
    if (pin[0] && strcmp(effect->layout, pin) != 0)
    {
        fprintf(stderr, "%s: layout %s:%s, pinned %s:%s\n", id, PHD_PIN_LAYOUT_SCHEME, effect->layout, PHD_PIN_LAYOUT_SCHEME, pin);
        return -1;
    }
    return 0;
}

/** The instance's main ports, in_ports inputs and out_ports outputs named by port_jack_name, registered on `client`
 * into `inputs` and `outputs`.
 * PRE: no cycle runs the instance on that client yet.
 * POST: SUCCESS with every port made, or ERR_JACK_PORT_REGISTER. */
static int main_ports_register_on(const effect_t *effect, jack_client_t *client, jack_port_t **inputs, jack_port_t **outputs)
{
    const uint32_t in_ports = effect->in_ports, out_ports = effect->out_ports;
    char port_name[LAYOUT_PORT_NAME_SIZE], full[CLIENT_PORT_NAME_SIZE];
    uint32_t c;

    OMXC_PRE(client != NULL);
    for (c = 0; c < in_ports; c++)
    {
        port_jack_name(effect, port_name, true, LAYOUT_PORT_MAIN, c);
        inputs[c] = jack_port_register(client, client_port_name(effect, port_name, full), JACK_DEFAULT_AUDIO_TYPE, JackPortIsInput, 0);
        if (!inputs[c])
            return ERR_JACK_PORT_REGISTER;
    }
    for (c = 0; c < out_ports; c++)
    {
        port_jack_name(effect, port_name, false, LAYOUT_PORT_MAIN, c);
        outputs[c] = jack_port_register(client, client_port_name(effect, port_name, full), JACK_DEFAULT_AUDIO_TYPE, JackPortIsOutput, 0);
        if (!outputs[c])
            return ERR_JACK_PORT_REGISTER;
    }
    OMXC_POST((!in_ports || inputs[in_ports - 1]) && (!out_ports || outputs[out_ports - 1]));
    return SUCCESS;
}

/* the instance's main ports registered on its client, as many each side as were registered at add */
static int main_ports_register(effect_t *effect)
{
    return main_ports_register_on(effect, effect->jack_client, effect->input_ports, effect->output_ports);
}

/* the callbacks of the instance's own client, before it is activated: its role reads its own slot, which names no
 * thread until the client's first cycle stores its own (cycle_thread_name) */
static void callbacks_set(effect_t *effect)
{
    atomic_store_explicit(&effect->thread_named, (pthread_t)0, memory_order_relaxed);
    omx_clap_host_name_slot(effect->clap, &effect->thread_named);
    jack_set_thread_init_callback(effect->jack_client, jack_thread_init, effect);
    jack_set_process_callback(effect->jack_client, process, effect);
    jack_set_buffer_size_callback(effect->jack_client, buffer_size, effect);
    jack_set_sample_rate_callback(effect->jack_client, sample_rate, effect);
    jack_set_latency_callback(effect->jack_client, latency, effect);
    // every client the host owns hears every xrun; the carrier's alone counts (xrun_cb)
    jack_set_xrun_callback(effect->jack_client, xrun_cb, effect->jack_client);
}

/** @brief The instance's note input on `client`, named by note_port_name: of MIDI 1.0 bytes or with --ump-input=jack of
 * PipeWire's raw UMP type; with --ump-input=alsa none, the instance's notes come from its sequencer port.
 * PRE: the instance's plugin has a note input; the client is not activated yet, or is the instance's.
 * POST: 0 with *port the port, or NULL with --ump-input=alsa; -1 with *port NULL when JACK will not make it (a server
 * without the UMP type among them: jack2 has none). */
static int note_port_register(const effect_t *effect, jack_client_t *client, jack_port_t **port)
{
    char full[CLIENT_PORT_NAME_SIZE];

    OMXC_PRE(effect->clap->note_inputs > 0 && client != NULL);
    *port = NULL;
    if (g_ump_input == UMP_INPUT_ALSA)
        return 0;
    *port = jack_port_register(client, client_port_name(effect, note_port_name(effect, true), full),
                               g_ump_input == UMP_INPUT_JACK ? UMP_JACK_PORT_TYPE : JACK_DEFAULT_MIDI_TYPE, JackPortIsInput, 0);
    if (!*port && g_ump_input == UMP_INPUT_JACK)
        fprintf(stderr, "effect_%d: the JACK server makes no port of type \"%s\" (--ump-input=jack needs PipeWire's JACK)\n",
                effect->instance, UMP_JACK_PORT_TYPE);
    OMXC_POST(!*port || jack_port_name(*port) != NULL);
    return *port ? 0 : -1;
}

/** @brief A client of its own made ready for a chain's member, under the name the instance had.
 * PRE: the instance has its plugin.
 * POST: SUCCESS with own->client open and its main and note ports registered, but neither activated nor the instance's
 * yet, so the head's cycle may still run the member meanwhile: its auxiliary ports, which that cycle reads, come over in
 * client_take. Else the error, with own->client NULL and nothing left open. */
static int client_ready(const effect_t *effect, own_client_t *own)
{
    int error;

    OMXC_PRE(effect->clap != NULL && own != NULL);
    memset(own, 0, sizeof(*own));
    own->client = open_jack_client(effect->instance, effect->client_name, NULL, 0);
    kept_forget();
    if (!own->client)
        return ERR_JACK_CLIENT_CREATION;
    error = main_ports_register_on(effect, own->client, own->inputs, own->outputs);
    if (error == SUCCESS && effect->clap->note_inputs && note_port_register(effect, own->client, &own->midi_in) != 0)
        error = ERR_JACK_PORT_REGISTER;
    if (error == SUCCESS && effect->clap->note_outputs
        && !(own->midi_out = jack_port_register(own->client, note_port_name(effect, false), JACK_DEFAULT_MIDI_TYPE, JackPortIsOutput, 0)))
        error = ERR_JACK_PORT_REGISTER;
    if (error != SUCCESS)
    {
        jack_client_close(own->client);
        own->client = NULL;
    }
    OMXC_POST((error == SUCCESS) == (own->client != NULL));
    return error;
}

/* a ready client given up unused */
static void client_drop(own_client_t *own)
{
    if (own->client)
        jack_client_close(own->client);
    own->client = NULL;
}

/** A ready client made the instance's: its ports and callbacks, then activated and its latency published.
 * PRE: own's client is open and not active, and no walk runs the instance any more.
 * POST: own holds no client; SUCCESS with the instance in that client, or ERR_JACK_CLIENT_ACTIVATION with that client
 * closed and the instance in none. */
static int client_take(effect_t *effect, own_client_t *own)
{
    OMXC_PRE(own->client != NULL && effect->instance >= 0);
    effect_client_set(effect, own->client);
    own->client = NULL;
    memcpy(effect->input_ports, own->inputs, sizeof(effect->input_ports));
    memcpy(effect->output_ports, own->outputs, sizeof(effect->output_ports));
    effect->midi_port = own->midi_in;
    effect->midi_out_port = own->midi_out;
    aux_ports_forget(effect);
    // a port JACK will not make stays NULL: its channel reads silence and writes nothing
    if (aux_ports_register(effect, true) != SUCCESS || aux_ports_register(effect, false) != SUCCESS)
        fprintf(stderr, "effect_%d: an auxiliary port cannot be made on its own client\n", effect->instance);
    callbacks_set(effect);
    if (jack_activate(effect->jack_client) != 0)
    {
        jack_client_close(effect->jack_client);
        effect_client_set(effect, NULL);
        effect->midi_port = effect->midi_out_port = NULL;
        aux_ports_forget(effect);
        memset(effect->input_ports, 0, sizeof(effect->input_ports));
        memset(effect->output_ports, 0, sizeof(effect->output_ports));
        return ERR_JACK_CLIENT_ACTIVATION;
    }
    client_name_node(effect->jack_client, effect);
    client_started(effect);
    publish_latency(effect, true);
    OMXC_POST(!own->client && effect->jack_client);
    return SUCCESS;
}

/* a client of its own again for a member no walk runs any more: `own` when one was made ready, else one made now.
 * SUCCESS, or the error with the instance freed, since it has no client left to run in. */
static int client_back(effect_t *effect, own_client_t *own)
{
    own_client_t made;
    int error = SUCCESS;

    if (!own)
    {
        own = &made;
        error = client_ready(effect, own);
    }
    if (error == SUCCESS && (error = client_take(effect, own)) == SUCCESS)
        return SUCCESS;
    fprintf(stderr, "effect_%d: no client of its own can be made again (%d); it is removed\n", effect->instance, error);
    instance_free(effect);
    return error;
}

/* the width of the library's chain a head's walk runs on: at least stereo, and as wide as the head's main ports, so a
 * mono head takes stereo members (#232: a mono tuner at the head of stereo effects) */
static uint32_t walk_width(const effect_t *head)
{
    uint32_t width = 2u;

    if (head->in_ports > width)
        width = head->in_ports;
    if (head->out_ports > width)
        width = head->out_ports;
    return width;
}

/* whether `effect` may run in a walk whose head is `head`: a main output of one channel or more, and its main ports no
 * wider than the walk. A source (chain_source: no main input, or an instrument with a note input) (#300): at the head
 * the walk starts at its output,
 * after it its output is summed with what reaches it (a layer, two synths in one chain), and it hears the chain's notes,
 * the head's midi_in. Its widths need not be its neighbours': the library matches each width change, a mono output to
 * both channels of a stereo input and a stereo output folded into a mono one, (L+R)/2 (clap_chain.c, docs/chain.md). A
 * change of width is never a refusal.
 * Pre: `effect` and `head` are instances this host holds. Post: nothing changed; nonzero when it fits, and when it does
 * not, `why` (CHAIN_WHY_MAX) names the reason */
static int member_fits(const effect_t *effect, const effect_t *head, char *why)
{
    const uint32_t width = walk_width(head);

    if (effect->out_ports == 0u)
        snprintf(why, CHAIN_WHY_MAX, "has no main output");
    else if (effect->in_ports > width || effect->out_ports > width)
        snprintf(why, CHAIN_WHY_MAX, "is wider than effect_%d's walk (%u)", head->instance, width);
    else
        return 1;
    return 0;
}

/** The main outputs of `head`'s client a chain's cycle writes made `n` (never fewer than its own): the ports past its own
 * registered (out_<k>, the names a head that wide would have) before the cycles may write them, or, fewer, the cycles
 * kept from them before they are unregistered. A port JACK will not register stops the count there, said on stderr: the
 * library then matches the last member's output to the ports there are. JACK is asked for the latencies again.
 * PRE: head is a chain's head, with a client of its own.
 * POST: after a change every output the cycles write has its port, and none is left past them. */
static void head_outputs_set(effect_t *head, uint32_t n)
{
    char port_name[LAYOUT_PORT_NAME_SIZE];
    uint32_t c, was = atomic_load_explicit(&head->chain_outputs, memory_order_relaxed);

    OMXC_PRE(head && head->jack_client);
    if (was < head->out_ports)
        was = head->out_ports;
    if (n < head->out_ports)
        n = head->out_ports;
    for (c = was; c < n; c++)
    {
        layout_port_name(port_name, false, LAYOUT_PORT_MAIN, c);
        head->output_ports[c] = jack_port_register(head->jack_client, port_name, JACK_DEFAULT_AUDIO_TYPE, JackPortIsOutput, 0);
        if (!head->output_ports[c])
        {
            fprintf(stderr, "chain: effect_%d's client cannot register %s for its chain's output\n", head->instance, port_name);
            n = c;
            break;
        }
    }
    if (n == was)
        return;
    omx_cycle_gate_close(&head->chain_gate, OMX_HOSTED_STAGE_ROLE_POLL_US);
    pthread_mutex_lock(&g_chain_members);
    atomic_store_explicit(&head->chain_outputs, n, memory_order_relaxed);
    pthread_mutex_unlock(&g_chain_members);
    omx_cycle_gate_open(&head->chain_gate);
    for (c = n; c < was; c++)
    {
        port_leave(head->jack_client, head->output_ports[c]);
        head->output_ports[c] = NULL;
    }
    jack_recompute_total_latencies(head->jack_client);
    OMXC_POST((n == 0u || head->output_ports[n - 1u]) && (n >= was || !head->output_ports[n]));
}

/* control thread, after every change of a chain's members: its output is as wide as the head's own output, or its
 * last member's when that is wider (a mono head, a stereo member last: the chain's node has out_1 and out_2) */
static void chain_outputs(chain_t *chain)
{
    const uint32_t count = atomic_load_explicit(&chain->count, memory_order_relaxed);
    const effect_t *last = count ? atomic_load_explicit(&chain->members[count - 1], memory_order_relaxed) : chain->head;

    head_outputs_set(chain->head, last->out_ports);
}

/** Control thread: a chain as it stands, on stderr, after every change: the read-back of a chain (docs/chain.md); its
 * output ports made as wide as its last member's output first (chain_outputs), a chain whose members have ports of their
 * own having none.
 * PRE: the chain runs.
 * POST: one line on stderr; the library's walk and the host's table have the same members. */
static void chain_say(chain_t *chain)
{
    struct omx_clap_chain_report report;
    const uint32_t count = atomic_load_explicit(&chain->count, memory_order_relaxed);
    const effect_t *head = chain->head;
    uint32_t i;

    OMXC_PRE(chain->walk != NULL && head != NULL);
    OMXC_INVARIANT(count <= OMX_CLAP_CHAIN_MEMBERS_MAX);
    if (!chain->member_ports)
        chain_outputs(chain);
    omx_clap_chain_report_init(&report);
    omx_clap_chain_report(chain->walk, &report);
    fprintf(stderr, "chain %d:", chain->id);
    for (i = 0; i < count; i++)
        fprintf(stderr, " effect_%d", atomic_load_explicit(&chain->members[i], memory_order_relaxed)->instance);
    if (chain->member_ports)
        fprintf(stderr, " with ports of their own in client %s, walk %u\n", head->client_name, report.revision);
    else
        fprintf(stderr, " in effect_%d's client, latency %u frames, walk %u\n", head->instance, report.latency,
            report.revision);
    OMXC_POST(report.members == count);
}

/* the library's latency_changed, on the control thread: the head's ports answer with the members' new sum */
static void chain_latency_changed(void *ctx, uint32_t frames)
{
    chain_t *chain = ctx;

    atomic_store_explicit(&chain->head->latency_run, frames, memory_order_relaxed);
    jack_recompute_total_latencies(chain->head->jack_client);
}

/** `effect` into the chain's members at `position` and on the head's thread, then into the walk there, a stage of the
 * host's own (chain_stage; rack_stage for a member with ports of its own): when this returns the head's next cycle runs
 * it. The member's role reads the head's slot, which each of the head's cycles names (cycle_thread_name), so a thread the
 * head gets meanwhile is this member's too.
 * PRE: the instance is in no chain; one with ports of its own has them registered.
 * POST: 0 with the instance the chain's member at position, or the library's refusal, the members as they were. */
static int chain_insert(chain_t *chain, effect_t *effect, uint32_t position)
{
    struct omx_clap_chain_member member;
    const uint32_t count = atomic_load_explicit(&chain->count, memory_order_relaxed);
    const effect_t *head = chain->head;
    uint32_t i;
    int ret;

    // a source after the head is a layer, handed silence (chain_stage_source); the head is handed what reaches its own
    // input ports, as in a client of its own: an instrument that uses its input (an LSP sampler with nothing loaded
    // passes it) sounds the same at place=chain and at place=own (#310)
    const int layer = effect != head && chain_source(effect);

    OMXC_PRE(effect->chain == NULL && effect->rack_member == chain->member_ports);
    omx_clap_chain_member_init(&member);
    member.process = layer && effect->in_ports ? chain_stage_source : chain_stage;
    member.ctx = effect;
    member.in_channels = layer || effect->in_ports == 0u ? 0u : effect->in_ports;
    member.out_channels = effect->out_ports;
    member.latency = effect->latency_published;
    if (effect->rack_member)
    {
        // the sound goes from port to port: the walk gives this member its turn and carries nothing
        member.process = rack_stage;
        member.in_channels = member.out_channels = 1;
        member.latency = 0;
        effect->rack_arrival = chain->arrivals++;
    }
    if (position > count)
        return OMX_CLAP_CHAIN_ERR_ARG;
    if (count == OMX_CLAP_CHAIN_MEMBERS_MAX)
        return OMX_CLAP_CHAIN_ERR_FULL;
    // a member runs on its head's thread: its role reads the head's slot, so the thread the head names, now or later,
    // is its own before the walk first runs it
    if (effect != head)
        omx_clap_host_name_slot(effect->clap, &head->thread_named);
    pthread_mutex_lock(&g_chain_members);
    for (i = count; i > position; i--)
        atomic_store_explicit(&chain->members[i], atomic_load_explicit(&chain->members[i - 1], memory_order_relaxed),
                              memory_order_relaxed);
    atomic_store_explicit(&chain->members[position], effect, memory_order_relaxed);
    atomic_store_explicit(&chain->count, count + 1, memory_order_relaxed);
    pthread_mutex_unlock(&g_chain_members);
    effect->chain = chain;
    if (effect != head && !effect->rack_member)
        aux_ports_on_head(effect, head->jack_client);
    ret = omx_clap_chain_add(chain->walk, &member, position, &effect->chain_member);
    if (ret == OMX_CLAP_CHAIN_OK)
    {
        OMXC_POST(effect->chain == chain && atomic_load_explicit(&chain->members[position], memory_order_relaxed) == effect);
        return 0;
    }
    effect->chain = NULL;
    if (effect != head)
    {
        if (!effect->rack_member)
        {
            aux_ports_off_head(effect, head->jack_client);
            aux_ports_forget(effect);
        }
        omx_clap_host_name_slot(effect->clap, &effect->thread_named);
    }
    pthread_mutex_lock(&g_chain_members);
    for (i = position; i < count; i++)
        atomic_store_explicit(&chain->members[i], atomic_load_explicit(&chain->members[i + 1], memory_order_relaxed),
                              memory_order_relaxed);
    atomic_store_explicit(&chain->members[count], NULL, memory_order_relaxed);
    atomic_store_explicit(&chain->count, count, memory_order_relaxed);
    pthread_mutex_unlock(&g_chain_members);
    return ret;
}

/* the chain's members put in `order`, the head first and every member once: ONE walk the library publishes
 * (omx_clap_chain_order), so no cycle runs without one of them or in an order between the old one and this one; then
 * the members as the walk runs them. 0, or the library's refusal, nothing changed. */
static int chain_order(chain_t *chain, effect_t *const *order, uint32_t n)
{
    uint32_t ids[OMX_CLAP_CHAIN_MEMBERS_MAX], i;
    int ret;

    for (i = 0; i < n; i++)
        ids[i] = order[i]->chain_member;
    ret = omx_clap_chain_order(chain->walk, ids, n);
    if (ret != OMX_CLAP_CHAIN_OK)
        return ret;
    pthread_mutex_lock(&g_chain_members);
    for (i = 0; i < n; i++)
        atomic_store_explicit(&chain->members[i], order[i], memory_order_relaxed);
    pthread_mutex_unlock(&g_chain_members);
    return 0;
}

/** A member's own ports made on its chain's client (chain_ports): main, auxiliary and note, "<member>:<port>".
 * PRE: the client is open, no cycle runs the instance, its auxiliary ports are counted (aux_register).
 * POST: SUCCESS, or ERR_JACK_PORT_REGISTER with those made still there, for rack_ports_off. */
static int rack_ports_on(effect_t *effect)
{
    char full[CLIENT_PORT_NAME_SIZE];
    int error;

    OMXC_PRE(effect->rack_member && !effect->chain && effect->jack_client);
    if ((error = main_ports_register(effect)) != SUCCESS || (error = aux_ports_register(effect, true)) != SUCCESS
        || (error = aux_ports_register(effect, false)) != SUCCESS)
        return error;
    if (effect->clap->note_inputs && note_port_register(effect, effect->jack_client, &effect->midi_port) != 0)
        return ERR_JACK_PORT_REGISTER;
    if (effect->clap->note_outputs
        && !(effect->midi_out_port = jack_port_register(effect->jack_client, client_port_name(effect, note_port_name(effect, false), full),
                                                        JACK_DEFAULT_MIDI_TYPE, JackPortIsOutput, 0)))
        return ERR_JACK_PORT_REGISTER;
    OMXC_POST(!effect->clap->note_outputs || effect->midi_out_port);
    return SUCCESS;
}

/** A member's own ports given up by its chain's client, as many as there are.
 * PRE: no cycle runs the instance, and it is no member any more (or not yet): JACK's latency callback reads a member's.
 * POST: the instance has no port. */
static void rack_ports_off(effect_t *effect)
{
    uint32_t c;

    OMXC_PRE(effect->rack_member && !effect->chain && effect->jack_client);
    for (c = 0; c < OMX_HOSTED_STAGE_PORT_CHANNELS; c++)
    {
        if (effect->input_ports[c])
            port_leave(effect->jack_client, effect->input_ports[c]);
        if (effect->output_ports[c])
            port_leave(effect->jack_client, effect->output_ports[c]);
        effect->input_ports[c] = effect->output_ports[c] = NULL;
    }
    aux_ports_off_head(effect, effect->jack_client);
    aux_ports_forget(effect);
    if (effect->midi_port)
        port_leave(effect->jack_client, effect->midi_port);
    if (effect->midi_out_port)
        port_leave(effect->jack_client, effect->midi_out_port);
    effect->midi_port = effect->midi_out_port = NULL;
    OMXC_POST(!effect->input_ports[0] && !effect->output_ports[0] && !effect->midi_port && !effect->midi_out_port);
}

/** `effect` out of the walk, the chain closing around it (when the library's call returns no cycle runs it), and out of
 * the chain's members. Its client is still the head's: the caller gives it one or frees it.
 * PRE: effect is a member of chain.
 * POST: it is in no chain and has no port on the head's client. */
static void chain_extract(chain_t *chain, effect_t *effect)
{
    const uint32_t count = atomic_load_explicit(&chain->count, memory_order_relaxed);
    uint32_t i, k;

    OMXC_PRE(effect->chain == chain);
    omx_clap_chain_remove(chain->walk, effect->chain_member);
    if (effect != chain->head && !effect->rack_member)
    {
        aux_ports_off_head(effect, chain->head->jack_client);
        aux_ports_forget(effect);
    }
    pthread_mutex_lock(&g_chain_members);
    for (i = 0, k = 0; i < count; i++)
    {
        effect_t *member = atomic_load_explicit(&chain->members[i], memory_order_relaxed);

        if (member != effect)
            atomic_store_explicit(&chain->members[k++], member, memory_order_relaxed);
    }
    atomic_store_explicit(&chain->count, k, memory_order_relaxed);
    atomic_store_explicit(&chain->members[k], NULL, memory_order_relaxed);
    pthread_mutex_unlock(&g_chain_members);
    effect->chain = NULL;
    if (effect->rack_member)
        rack_ports_off(effect);
    OMXC_POST(!effect->chain && k == count - 1);
}

/* an instance whose own client is deactivated (its cycles stopped, member_stop), or that has none (a member moving
 * from one walk to another, chain_rehead), into `chain` at `position`: the client closed, so it is no node of the graph
 * and has no port, then it runs in the head's client, on the head's thread. SUCCESS, or, when the library refuses it
 * (effects_chain checks first what it refuses), the error with the instance in a client of its own again or, when that
 * fails too, freed. */
static int chain_join(chain_t *chain, effect_t *effect, uint32_t position)
{
    int ret;

    if (effect->jack_client)
    {
        client_stopping(effect);
        jack_client_close(effect->jack_client);
    }
    effect_client_set(effect, chain->head->jack_client);
    memset(effect->input_ports, 0, sizeof(effect->input_ports));
    memset(effect->output_ports, 0, sizeof(effect->output_ports));
    // its auxiliary ports went with its client too: chain_insert makes them again on the head's
    aux_ports_forget(effect);
    // a member's note ports went with its client: its note verbs reach it through the ring, midi_in is never read, and
    // what it sends out is dropped
    effect->midi_port = effect->midi_out_port = NULL;
    ret = chain_insert(chain, effect, position);
    if (ret == 0)
        return SUCCESS;
    fprintf(stderr, "chain %d: effect_%d cannot join it (%d)\n", chain->id, effect->instance, ret);
    effect_client_set(effect, NULL);
    return client_back(effect, NULL) == SUCCESS ? ERR_INVALID_OPERATION : ERR_JACK_CLIENT_CREATION;
}

/* the cycles of a member-to-be's own client stopped: 0, or JACK's refusal with the client as it was */
static int member_stop(effect_t *effect)
{
    int ret;

    client_stopping(effect);
    if ((ret = jack_deactivate(effect->jack_client)) != 0)
        client_started(effect);
    return ret;
}

/* a stopped client's links given up: run again (members_start) or closed as it joins */
static void links_forget(stopped_t *stopped)
{
    uint32_t k;

    for (k = 0; k < 2 * stopped->n_links; k++)
        free(stopped->links[k]);
    free(stopped->links);
    stopped->links = NULL;
    stopped->n_links = 0;
}

/* the links of `effect`'s main ports, as they are before its client stops, into `stopped`: 0, or -1 with none kept when
 * there is no memory for them */
static int links_record(effect_t *effect, stopped_t *stopped)
{
    jack_port_t *ports[2 * OMX_HOSTED_STAGE_PORT_CHANNELS];
    uint32_t n_ports = 0, p;

    stopped->effect = effect;
    stopped->links = NULL;
    stopped->n_links = 0;
    for (p = 0; p < effect->in_ports; p++)
        ports[n_ports++] = effect->input_ports[p];
    for (p = 0; p < effect->out_ports; p++)
        ports[n_ports++] = effect->output_ports[p];
    for (p = 0; p < n_ports; p++)
    {
        const char **peers = jack_port_get_all_connections(effect->jack_client, ports[p]);
        const int output = (jack_port_flags(ports[p]) & JackPortIsOutput) != 0;
        size_t i;

        for (i = 0; peers && peers[i]; i++)
        {
            char **grown = realloc(stopped->links, 2 * (stopped->n_links + 1) * sizeof(*grown));

            if (!grown)
            {
                jack_free(peers);
                links_forget(stopped);
                return -1;
            }
            stopped->links = grown;
            grown[2 * stopped->n_links] = strdup(output ? jack_port_name(ports[p]) : peers[i]);
            grown[2 * stopped->n_links + 1] = strdup(output ? peers[i] : jack_port_name(ports[p]));
            stopped->n_links++;
            if (!grown[2 * stopped->n_links - 2] || !grown[2 * stopped->n_links - 1])
            {
                jack_free(peers);
                links_forget(stopped);
                return -1;
            }
        }
        jack_free(peers);
    }
    return 0;
}

/* the clients member_stop stopped, stopped[0 .. n), run again, the last first, each with the links its ports had
 * (links_record): a client JACK will not run again, or a link it will not make again, said on stderr */
static void members_start(int id, stopped_t *stopped, uint32_t n)
{
    while (n > 0)
    {
        stopped_t *again = &stopped[--n];
        jack_client_t *client = again->effect->jack_client;
        uint32_t k;

        if (jack_activate(client) != 0)
        {
            fprintf(stderr, "chain %d: effect_%d's own client cannot be run again; its %u link(s) are lost\n", id,
                    again->effect->instance, again->n_links);
            links_forget(again);
            continue;
        }
        client_name_node(client, again->effect);
        client_started(again->effect);
        for (k = 0; k < again->n_links; k++)
        {
            const int ret = jack_connect(client, again->links[2 * k], again->links[2 * k + 1]);

            if (ret != 0 && ret != EEXIST)
                fprintf(stderr, "chain %d: effect_%d's link %s -> %s cannot be made again (%d)\n", id,
                        again->effect->instance, again->links[2 * k], again->links[2 * k + 1], ret);
        }
        links_forget(again);
    }
}

/* the clients member_stop stopped, stopped[0 .. n), kept stopped: their links given up, as the clients close when they
 * join */
static void members_keep_stopped(stopped_t *stopped, uint32_t n)
{
    while (n > 0)
        links_forget(&stopped[--n]);
}

/* the cycles stopped of every instance a chain line names after its head that is in no chain, so runs in a client of
 * its own (`chain`'s head, which a line with another head may name as a member, is chain_rehead's to stop, last), each
 * one's links recorded first. SUCCESS with them in stopped[0 .. *n_stopped), for members_start or members_keep_stopped;
 * or, when JACK will not stop one (or its links cannot be recorded), ERR_JACK_CLIENT_DEACTIVATION with the ones stopped
 * before it running again with their links */
static int members_stop(int id, const chain_t *chain, const int *instances, int n, stopped_t *stopped,
                        uint32_t *n_stopped)
{
    int i;

    *n_stopped = 0;
    for (i = 1; i < n; i++)
    {
        effect_t *effect = &g_effects[instances[i]];

        if (chain && effect->chain == chain)
            continue;
        if (links_record(effect, &stopped[*n_stopped]) != 0)
            fprintf(stderr, "chain %d: effect_%d's links cannot be recorded; its own client is not stopped\n", id,
                    effect->instance);
        else if (member_stop(effect) != 0)
        {
            fprintf(stderr, "chain %d: effect_%d's own client cannot be stopped\n", id, effect->instance);
            links_forget(&stopped[*n_stopped]);
        }
        else
        {
            (*n_stopped)++;
            continue;
        }
        members_start(id, stopped, *n_stopped);
        *n_stopped = 0;
        return ERR_JACK_CLIENT_DEACTIVATION;
    }
    return SUCCESS;
}

static void chain_reload(chain_t *chain, effect_t *const *out, const uint32_t *place, uint32_t n);

/* the members out[0 .. n) of `chain`, none of them its head, out of the walk one at a time, each into the client made
 * ready for it in own[k] and that client activated: all of them, SUCCESS; or none. When JACK will not activate one,
 * that one and every one moved before it go back into the walk at the places they left, last moved first, in the
 * head's client as before (the clients they were given closed), the clients made for the rest are closed, and the answer
 * is ERR_JACK_CLIENT_ACTIVATION: the chain's members and order as they were, no instance freed. place[k] is the place
 * out[k] left, for chain_reload. */
static int chain_unload(chain_t *chain, effect_t *const *out, own_client_t *own, uint32_t n, uint32_t *place)
{
    uint32_t count, k, i;

    for (k = 0; k < n; k++)
    {
        count = atomic_load_explicit(&chain->count, memory_order_relaxed);
        for (place[k] = 1; place[k] < count && atomic_load_explicit(&chain->members[place[k]], memory_order_relaxed) != out[k];
             place[k]++)
            ;
        chain_extract(chain, out[k]);
        effect_client_set(out[k], NULL);
        if (client_take(out[k], &own[k]) == SUCCESS)
            continue;
        fprintf(stderr, "chain %d: effect_%d's own client cannot be activated; every member goes back to its place\n",
                chain->id, out[k]->instance);
        chain_reload(chain, out, place, k + 1);
        for (i = k + 1; i < n; i++)
            client_drop(&own[i]);
        return ERR_JACK_CLIENT_ACTIVATION;
    }
    return SUCCESS;
}

/* chain_unload undone for out[0 .. n), the last moved first: each one's own client closed (client_take closed a
 * refused one already) and the member back at place[k], the place it left, in the head's client: the walk as it was */
static void chain_reload(chain_t *chain, effect_t *const *out, const uint32_t *place, uint32_t n)
{
    while (n-- > 0)
    {
        if (out[n]->jack_client)
        {
            client_stopping(out[n]);
            jack_client_close(out[n]->jack_client);
        }
        effect_client_set(out[n], chain->head->jack_client);
        memset(out[n]->input_ports, 0, sizeof(out[n]->input_ports));
        memset(out[n]->output_ports, 0, sizeof(out[n]->output_ports));
        aux_ports_forget(out[n]);
        // the place it left a moment ago, in a walk of the same width: the library takes it back
        (void)chain_insert(chain, out[n], place[n]);
    }
}

/* the clients of their own the members out[0 .. n) of `chain` go back to, made, then the members moved into them
 * (chain_unload): SUCCESS with every one in its own client, or the error with the chain as it was and no instance freed */
static int chain_clients_back(chain_t *chain, effect_t *const *out, uint32_t n)
{
    own_client_t own[OMX_CLAP_CHAIN_MEMBERS_MAX];
    uint32_t place[OMX_CLAP_CHAIN_MEMBERS_MAX], k;
    int error;

    for (k = 0; k < n; k++)
        if ((error = client_ready(out[k], &own[k])) != SUCCESS)
        {
            fprintf(stderr, "chain %d: no client of its own can be made for effect_%d (%d); nothing changed\n", chain->id,
                    out[k]->instance, error);
            while (k > 0)
                client_drop(&own[--k]);
            return error;
        }
    return chain_unload(chain, out, own, n, place);
}

/* a free slot for a chain, NULL when this host runs CHAINS_MAX already */
static chain_t *chain_slot_free(void)
{
    uint32_t i;

    for (i = 0; i < CHAINS_MAX; i++)
        if (g_chains[i].id < 0)
            return &g_chains[i];
    return NULL;
}

/** The library's chain for `head`, to run in the slot `chain`: made before anything changes, since it is the one step of
 * forming a chain that can fail. One channel for a chain whose members have ports of their own (rack_stage), and no sum
 * of latencies: each member's ports answer for it.
 * PRE: chain->member_ports says which of the two it is.
 * POST: SUCCESS with the library's chain in walk, or ERR_MEMORY_ALLOCATION said on stderr. */
static int chain_walk_make(chain_t *chain, int id, const effect_t *head, struct omx_clap_chain **walk)
{
    struct omx_clap_chain_config config;

    OMXC_PRE(head != NULL && walk != NULL);
    omx_clap_chain_config_init(&config);
    config.channels = chain->member_ports ? 1 : walk_width(head);
    config.latency_changed = chain->member_ports ? NULL : chain_latency_changed;
    config.ctx = chain;
    if (omx_clap_chain_create(&config, walk) == OMX_CLAP_CHAIN_OK)
    {
        OMXC_POST(*walk != NULL);
        return SUCCESS;
    }
    if (chain->member_ports)
        fprintf(stderr, "chain %d: the library's chain cannot be made\n", id);
    else
        fprintf(stderr, "chain %d: the library's chain cannot be made for effect_%d\n", id, head->instance);
    return ERR_MEMORY_ALLOCATION;
}

/* a chain of `head` alone in the free slot `chain`, on the library's chain chain_walk_make made for it: the head its
 * first member (an empty walk as wide as the head takes it), then run by the head's cycle, switched with the chain gate
 * closed (a cycle that finds it closed runs the head alone, the same) */
static void chain_start(chain_t *chain, int id, effect_t *head, struct omx_clap_chain *walk)
{
    chain->walk = walk;
    chain->head = head;
    chain->id = id;
    atomic_store_explicit(&chain->count, 0, memory_order_relaxed);
    (void)chain_insert(chain, head, 0);
    atomic_store_explicit(&head->chain_outputs, head->out_ports, memory_order_relaxed);
    omx_cycle_gate_close(&head->chain_gate, OMX_HOSTED_STAGE_ROLE_POLL_US);
    atomic_store_explicit(&head->chain_run, chain, memory_order_relaxed);
    omx_cycle_gate_open(&head->chain_gate);
}

/** A chain whose members have all left: its head's cycle runs it alone again (the gate closed around the switch), with its
 * own latency between its ports.
 * PRE: the head is the chain's only instance.
 * POST: the head is in no chain, and the chain's place is free. */
static void chain_end(chain_t *chain)
{
    effect_t *head = chain->head;

    OMXC_PRE(head != NULL && head->chain == chain);
    // the outputs registered for the chain's last member go first: alone, the head has its own
    head_outputs_set(head, head->out_ports);
    omx_cycle_gate_close(&head->chain_gate, OMX_HOSTED_STAGE_ROLE_POLL_US);
    atomic_store_explicit(&head->chain_run, NULL, memory_order_relaxed);
    omx_cycle_gate_open(&head->chain_gate);
    omx_clap_chain_destroy(chain->walk);
    head->chain = NULL;
    fprintf(stderr, "chain %d: ended, effect_%d alone in its client\n", chain->id, head->instance);
    pthread_mutex_lock(&g_chain_members);
    memset(chain, 0, sizeof(*chain));
    chain->id = -1;
    pthread_mutex_unlock(&g_chain_members);
    publish_latency(head, false);
    OMXC_POST(head->chain == NULL);
}

/** SIGPIPE blocked on the control thread, so that a sound server that ends does not end the host. libjack blocks it, but only
 * on the thread that opens a process's first client: where another thread may open that one, the control thread does it
 * for itself.
 * PRE: none.
 * POST: SIGPIPE is blocked on this thread, and on each it starts from here on. */
static void sigpipe_blocked(void)
{
    sigset_t pipe_signal;
    int rc;

    sigemptyset(&pipe_signal);
    sigaddset(&pipe_signal, SIGPIPE);
    rc = pthread_sigmask(SIG_BLOCK, &pipe_signal, NULL);
    OMXC_POST(rc == 0);
}

/** The thread of g_opening.
 * PRE: name is g_opening's, written, and stays as it is until the thread is joined.
 * POST: `done` is set and the loop woken. No more is checked here: the client is open under that very name or is NULL by
 * JackUseExactName, and its name is not asked for (open_as). */
static void *rack_opening(void *name)
{
    jack_status_t status;
    jack_client_t *client;

    OMXC_PRE(name == g_opening.name && g_opening.name[0]);
    client = open_as(name, JackNoStartServer | JackUseExactName, &status, NULL, 0);
    atomic_store(&g_opening.done, 1);
    omx_clap_host_wake();   // a tick it held back runs now (effects_idle)
    // omx-contract: atomic read: the control thread clears it only once it has joined this thread
    OMXC_POST(atomic_load(&g_opening.done));
    return client;
}

/** The end of the open that runs, once the server answered it.
 * PRE: one runs (g_opening.chain).
 * POST: none runs, and the client it opened is the caller's; NULL when it opened none. */
static jack_client_t *rack_opening_end(void)
{
    void *client = NULL;

    OMXC_PRE(g_opening.chain != NULL);
    pthread_join(g_opening.thread, &client);
    memset(&g_opening, 0, sizeof(g_opening));
    kept_forget();
    OMXC_POST(!g_opening.chain);
    return client;
}

/** The client of a chain with a port for each member, opened under the chain's own name for its first member, or taken
 * from the thread that opens it. The name is taken as it is or not at all: whoever links the members' ports knows them by
 * it.
 * PRE: the chain has no member.
 * POST: SUCCESS with the client open and no cycle running it (rack_start), or the error with none. */
static int rack_open(chain_t *chain)
{
    effect_t *carrier = chain->head;
    const uint32_t count = atomic_load_explicit(&chain->count, memory_order_relaxed);
    jack_status_t status;
    jack_client_t *client;

    OMXC_PRE(chain->member_ports && !carrier->jack_client && !count);
    client = g_opening.chain == chain ? rack_opening_end() : NULL;
    if (!client)    // none was opening, or it was refused: the server is asked again, now
        client = open_as(carrier->client_name, JackNoStartServer | JackUseExactName, &status, NULL, 0);
    kept_forget();
    if (!client)
    {
        fprintf(stderr, "chain %d: no client \"%s\" (jack status 0x%x)\n", chain->id, carrier->client_name, (unsigned)status);
        return ERR_JACK_CLIENT_CREATION;
    }
    effect_client_set(carrier, client);
    atomic_store_explicit(&carrier->thread_named, (pthread_t)0, memory_order_relaxed);
    jack_set_thread_init_callback(client, jack_thread_init, carrier);
    jack_set_process_callback(client, rack_process, carrier);
    jack_set_buffer_size_callback(client, buffer_size, carrier);
    jack_set_sample_rate_callback(client, sample_rate, carrier);
    jack_set_latency_callback(client, rack_latency, carrier);
    jack_set_port_connect_callback(client, rack_port_connect, carrier);
    jack_set_xrun_callback(client, xrun_cb, client);
    OMXC_POST(carrier->jack_client != NULL && !carrier->own_active);
    return SUCCESS;
}

/** The control thread about to use the host's clients: the chain's client that opens is waited for, and taken.
 * PRE: none.
 * POST: none opens. */
static void rack_opening_settle(void)
{
    if (g_opening.chain)
        rack_open(g_opening.chain);
    OMXC_POST(!g_opening.chain);
}

/** The rate the graph runs at, for an add about to open a client.
 * PRE: the control thread; no client opens beside it, unless it is a chain's, which left the rate it began with.
 * POST: the rate a client of this host knows, or 0 when none does. */
static double rate_known(void)
{
    jack_client_t *c = atomic_load_explicit(&g_carrier, memory_order_acquire);
    const double opening = g_opening.rate;
    double rate;

    OMXC_PRE(opening >= 0.0);
    if (!c)
        c = g_jack_global_client;
    if (g_opening.chain)
        rate = opening;
    else
        rate = c ? (double)jack_get_sample_rate(c) : 0.0;
    OMXC_POST(rate >= 0.0);
    return rate;
}

/** The thread of an own_open_t.
 * PRE: arg is one, and its owner leaves it alone until the thread is joined.
 * POST: its client is open, under `given`, or NULL. */
static void *own_opening(void *arg)
{
    own_open_t *open = arg;

    OMXC_PRE(open->instance >= 0);
    open->client = open_jack_client(open->instance, open->asked, open->given, sizeof(open->given));
    OMXC_POST(!open->client || open->given[0]);
    return NULL;
}

/** The client of an instance to be, opened beside its plugin: the sound server takes a cycle or two to answer, and the
 * plugin's files are read in that time. Until own_open_end the control thread uses none of the host's clients, as for a
 * chain's (g_opening).
 * PRE: no chain's client opens; client_name stays as it is until own_open_end.
 * POST: the client opens, or is open or refused where no thread could be started. */
static void own_open_begin(own_open_t *open, int instance, const char *client_name)
{
    OMXC_PRE(open != NULL && !g_opening.chain);
    memset(open, 0, sizeof(*open));
    open->instance = instance;
    open->asked = client_name;
    sigpipe_blocked();
    open->beside = pthread_create(&open->thread, NULL, own_opening, open) == 0;
    if (!open->beside)
        own_opening(open);
    OMXC_POST(open->beside || !open->client || open->given[0]);
}

/** Its end: the client is the instance's, with the name JACK gave it: a member that leaves a chain opens its client again
 * under it (client_back).
 * PRE: own_open_begin was called for this instance and this is its first end.
 * POST: SUCCESS with the instance's client set, or ERR_JACK_CLIENT_CREATION with none. */
static int own_open_end(own_open_t *open, effect_t *effect)
{
    OMXC_PRE(open->instance == effect->instance && !effect->jack_client);
    if (open->beside)
        pthread_join(open->thread, NULL);
    kept_forget();
    if (!open->client)
    {
        fprintf(stderr, "can't get jack client\n");
        return ERR_JACK_CLIENT_CREATION;
    }
    effect_client_set(effect, open->client);
    snprintf(effect->client_name, sizeof(effect->client_name), "%s", open->given);
    OMXC_POST(effect->jack_client != NULL);
    return SUCCESS;
}

/** The client of a chain with a port for each member begun ahead of the add that needs it (rack_open takes it). It may be
 * the process's first client, or become it while it opens, when the others close (sigpipe_blocked).
 * PRE: the chain has no member and no client.
 * POST: its client opens or is open; or none could, and the add tries again. */
static void rack_open_begin(chain_t *chain)
{
    effect_t *carrier = chain->head;

    OMXC_PRE(chain->member_ports && !carrier->jack_client);
    if (g_opening.chain == chain)
        return;
    rack_opening_settle();
    sigpipe_blocked();
    g_opening.rate = rate_known();
    snprintf(g_opening.name, sizeof(g_opening.name), "%s", carrier->client_name);
    if (pthread_create(&g_opening.thread, NULL, rack_opening, g_opening.name) == 0)
        g_opening.chain = chain;
    else
        rack_open(chain);
    OMXC_POST(!g_opening.chain || g_opening.chain == chain);
}

/** The client rack_open opened activated, once the first member's ports are on it: JACK answers a port asked of a client
 * it already runs only after the next cycle, one period late for every plugin added.
 * PRE: the client is open.
 * POST: SUCCESS with the client active, as it was when it was active; or ERR_JACK_CLIENT_ACTIVATION, the client still
 * open for rack_close_empty. */
static int rack_start(chain_t *chain)
{
    effect_t *carrier = chain->head;

    OMXC_PRE(chain->member_ports && carrier->jack_client);
    if (carrier->own_active)
        return SUCCESS;
    if (jack_activate(carrier->jack_client) != 0)
    {
        fprintf(stderr, "chain %d: client \"%s\" cannot be activated\n", chain->id, carrier->client_name);
        return ERR_JACK_CLIENT_ACTIVATION;
    }
    client_started(carrier);
    // jackd takes a client in at the next cycle, as it does a link: what asks it before that waits in the call
    atomic_store(&g_graph_ms, now_ms());
    OMXC_POST(carrier->own_active);
    return SUCCESS;
}

/** The client of a chain with a port for each member closed once no member is left; the declaration stays.
 * PRE: the chain is one with a port for each member.
 * POST: the client is closed when the chain has no member, as it was otherwise. */
static void rack_close_empty(chain_t *chain)
{
    effect_t *carrier = chain->head;

    OMXC_PRE(chain->member_ports);
    rack_opening_settle();
    if (atomic_load_explicit(&chain->count, memory_order_relaxed) || !carrier->jack_client)
        return;
    client_stopping(carrier);
    jack_client_close(carrier->jack_client);
    effect_client_set(carrier, NULL);
    atomic_store(&chain->moved, 0);
    atomic_store(&chain->latency_asked, 0);
    chain->moved_ms = 0;
    fprintf(stderr, "chain %d: no member left, client %s closed\n", chain->id, carrier->client_name);
    OMXC_POST(!carrier->jack_client && !carrier->own_active);
}

/** The name of a member's ports before their ':': the one the add gives, as a client of its own would take it, else
 * effect_<n>, with _<n> after it when another member has it already.
 * PRE: effect is joining chain, which has a port for each member.
 * POST: 0 with client_name the name, no other member's; -1 when both are taken. */
static int rack_member_name(const chain_t *chain, effect_t *effect, const char *client_name)
{
    const uint32_t count = atomic_load_explicit(&chain->count, memory_order_relaxed);
    const size_t limit = (size_t)jack_client_name_size() - 1;
    char base[REQUESTED_CLIENT_NAME_BUF_SIZE] = "", suffix[16];
    uint32_t i;
    int tried;

    OMXC_PRE(chain->member_ports && effect->rack_member);
    if (client_name)
        sanitize_client_name(base, sizeof(base), client_name, limit);
    if (!base[0])
        snprintf(base, sizeof(base), "effect_%d", effect->instance);
    for (tried = 0; tried < 2; tried++)
    {
        snprintf(suffix, sizeof(suffix), "_%d", effect->instance);
        if (tried && strlen(base) + strlen(suffix) > limit)
            base[limit - strlen(suffix)] = '\0';
        snprintf(effect->client_name, sizeof(effect->client_name), "%s%s", base, tried ? suffix : "");
        for (i = 0; i < count; i++)
            if (!strcmp(atomic_load_explicit(&chain->members[i], memory_order_relaxed)->client_name, effect->client_name))
                break;
        if (i == count)
        {
            OMXC_POST(effect->client_name[0]);
            return 0;
        }
    }
    fprintf(stderr, "chain %d: effect_%d: a member is named %s already\n", chain->id, effect->instance, effect->client_name);
    return -1;
}

/** The links between the members of a chain with a port for each member, as JACK has them now: feeds[i] has the bit k when
 * an output of by_arrival[i], main, auxiliary or note, is linked to a port of by_arrival[k].
 * PRE: by_arrival holds the chain's n members, its client is open.
 * POST: feeds holds n words, with no bit of a member there is not. */
static void rack_links(const chain_t *chain, effect_t *const *by_arrival, uint32_t n, uint64_t *feeds)
{
    const effect_t *carrier = chain->head;
    uint32_t i, c, k;

    OMXC_PRE(chain->member_ports && carrier->jack_client && n <= RACK_ORDER_MAX);
    for (i = 0; i < n; i++)
    {
        const effect_t *from = by_arrival[i];
        const uint32_t ports = from->out_ports + from->aux_out_count + (from->midi_out_port ? 1 : 0);

        feeds[i] = 0;
        for (c = 0; c < ports; c++)
        {
            const jack_port_t *port = c < from->out_ports ? from->output_ports[c]
                                    : c < from->out_ports + from->aux_out_count ? from->aux_out_ports[c - from->out_ports]
                                    : from->midi_out_port;
            const char **peers = jack_port_get_all_connections(carrier->jack_client, port);
            uint32_t p;

            for (p = 0; peers && peers[p]; p++)
            {
                const effect_t *member = rack_member_of(chain, peers[p]);

                for (k = 0; member && k < n; k++)
                    if (by_arrival[k] == member)
                        feeds[i] |= (uint64_t)1 << k;
            }
            jack_free(peers);
        }
        OMXC_POST(n == RACK_ORDER_MAX || !(feeds[i] >> n));
    }
}

/** The milliseconds until a chain with a port for each member has work for its tick: until the links rest, and at most
 * RACK_SETTLE_MOST_CYCLES after the first of them was seen here, however many more come. A command just answered counts as
 * a link does.
 * PRE: the caller is the control thread, the chain one with a port for each member.
 * POST: -1 when nothing moved, 0 when the tick is due. */
static int rack_due_ms(chain_t *chain)
{
    int due = -1;

    OMXC_PRE(chain->member_ports);
    if (atomic_load(&chain->moved))
    {
        const uint64_t now = now_ms();

        if (!chain->moved_ms)
            chain->moved_ms = now;
        due = 0;
        if (chain->head->jack_client)
        {
            const uint64_t end = chain->moved_ms + cycles_ms(chain->head->jack_client, RACK_SETTLE_MOST_CYCLES);

            // jackd holds who asks for the latencies for a cycle or more, and a command that comes then waits: while
            // commands follow one another, a scene being loaded, the asking waits for the last of them
            const uint64_t rest = g_command_ms + cycles_ms(chain->head->jack_client, RACK_SETTLE_CYCLES);

            due = rack_settle_ms(chain);
            if (rest > now + (uint64_t)due)
                due = (int)(rest - now);
            if (now + (uint64_t)due > end)
                due = now < end ? (int)(end - now) : 0;
        }
    }
    else
        chain->moved_ms = 0;
    OMXC_POST(due >= -1);
    return due;
}

/** The control thread's tick of a chain with a port for each member, for what moved since the last one: the members put in
 * the order their links ask for (rack_order), published as one walk and only when it is another; the latencies are
 * asked again by the caller, once for every chain (racks_tick). The links JACK tells of one by one are read once here,
 * when the last is taken or the wait has been its longest; until then what moved stays noted, and the loop wakes for it
 * (rack_due_ms).
 * PRE: the chain is one with a port for each member.
 * POST: the walk's order is that of the links read, unless the library refused it, said on stderr; or what moved is
 * still noted. 1 when the latencies are to be asked again, else 0. */
static int rack_tick(chain_t *chain)
{
    const int due = rack_due_ms(chain) == 0;
    const uint32_t moved = due ? atomic_exchange(&chain->moved, 0) : 0, n = atomic_load_explicit(&chain->count, memory_order_relaxed);
    effect_t *by_arrival[OMX_CLAP_CHAIN_MEMBERS_MAX], *order[OMX_CLAP_CHAIN_MEMBERS_MAX];
    uint64_t feeds[OMX_CLAP_CHAIN_MEMBERS_MAX];
    uint32_t place[OMX_CLAP_CHAIN_MEMBERS_MAX], i, k;
    int another = 0, ret = 0;

    OMXC_PRE(chain->member_ports);
    if (due)
        chain->moved_ms = 0;
    if (!moved || !n)
        return 0;
    for (i = 0; i < n; i++)
    {
        effect_t *member = atomic_load_explicit(&chain->members[i], memory_order_relaxed);

        for (k = i; k > 0 && by_arrival[k - 1]->rack_arrival > member->rack_arrival; k--)
            by_arrival[k] = by_arrival[k - 1];
        by_arrival[k] = member;
    }
    if (n == 1)
        return 1;   // one member has one order: its links are not asked for, a question jackd answers after a cycle or two
    rack_links(chain, by_arrival, n, feeds);
    rack_order(feeds, n, place);
    for (i = 0; i < n; i++)
    {
        order[i] = by_arrival[place[i]];
        another |= order[i] != atomic_load_explicit(&chain->members[i], memory_order_relaxed);
    }
    if (another)
    {
        if ((ret = chain_order(chain, order, n)) != 0)
            fprintf(stderr, "chain %d: the order of its links is refused (%d)\n", chain->id, ret);
        chain_say(chain);
    }
    for (i = 0; i < n; i++)
        OMXC_POST(ret != 0 || atomic_load_explicit(&chain->members[i], memory_order_relaxed) == order[i]);
    return 1;
}

/** The control thread's tick of the chains with a port for each member. JACK works out the latencies of its whole graph at
 * one request, so one is made for all the chains that moved: one each, while a session loads, held every command for a
 * cycle per chain.
 * PRE: the host has started (effects_init).
 * POST: every chain has had its tick (rack_tick); when one owed the latencies, they are asked for all. */
static void racks_tick(void)
{
    jack_client_t *client = NULL;
    int i, ticked = 0;

    OMXC_PRE(g_effects != NULL);
    for (i = 0; i < CHAINS_MAX; i++, ticked++)
        if (g_chains[i].member_ports && rack_tick(&g_chains[i]))
            client = g_chains[i].head->jack_client;
    OMXC_POST(ticked == CHAINS_MAX);
    if (!client)
        return;
    for (i = 0; i < CHAINS_MAX; i++)
        if (g_chains[i].member_ports && g_chains[i].head->jack_client)
        {
            // before the request: a latency that changes from here on is noted again
            atomic_fetch_and(&g_chains[i].moved, ~RACK_LATENCY);
            atomic_store(&g_chains[i].latency_asked, 1u << JackCaptureLatency | 1u << JackPlaybackLatency);
        }
    jack_recompute_total_latencies(client);
}

/** The chains with a port for each member at the host's end: each declaration forgotten once its members are gone.
 * PRE: no more command comes.
 * POST: no such chain without a member is left. */
static void racks_forget(void)
{
    uint32_t i;

    for (i = 0; i < CHAINS_MAX; i++)
    {
        chain_t *chain = &g_chains[i];
        effect_t *carrier = chain->head;

        if (!chain->member_ports || atomic_load_explicit(&chain->count, memory_order_relaxed))
            continue;
        rack_close_empty(chain);    // one opened for an add that never came
        OMXC_INVARIANT(!carrier->jack_client);
        omx_clap_chain_destroy(chain->walk);
        free(carrier);
        memset(chain, 0, sizeof(*chain));
        chain->id = -1;
    }
    for (i = 0; i < CHAINS_MAX; i++)
    {
        const uint32_t count = atomic_load_explicit(&g_chains[i].count, memory_order_relaxed);

        OMXC_POST(!g_chains[i].member_ports || count);
    }
}

/** A member that is not the head out of its chain and freed: `remove` of it. The last one out of a chain with a port for
 * each member takes the chain's client with it.
 * PRE: effect is in a chain and is not its head.
 * POST: the slot is empty. */
static void chain_drop(effect_t *effect)
{
    chain_t *chain = effect->chain;
    const effect_t *head = chain ? chain->head : NULL;

    OMXC_PRE(head && head != effect);
    chain_extract(chain, effect);
    effect_client_set(effect, NULL);
    instance_free(effect);
    chain_say(chain);
    if (chain->member_ports)
    {
        rack_moved(chain, RACK_LINKS | RACK_LATENCY);
        rack_close_empty(chain);
    }
    OMXC_POST(!effect->clap && !effect->chain);
}

/* a chain line whose head is not `chain`'s (effects_chain, its checks done), everything that can fail before the first
 * change: the clients of their own for the members the line leaves out and for the new head when it is a member now
 * made, the library's chain for the new head made, the instances the line names that run in clients of their own
 * stopped, the members going to clients of their own moved into them, all or none (chain_unload), and last the old
 * head's client stopped when the line names it as a member (undoing the move when JACK will not stop it, chain_reload).
 * From there nothing fails: the members the line names again move straight from the old walk to the
 * new one, the old head runs alone in its client again (chain_end), and the chain forms in the new head's client, in
 * the slot it had, at the places the line names. SUCCESS; or the error with the chain, its members, its order and every
 * instance as they were. */
static int chain_rehead(chain_t *chain, int id, effect_t *head, const int *instances, int n)
{
    effect_t *out[OMX_CLAP_CHAIN_MEMBERS_MAX], *moving[OMX_CLAP_CHAIN_MEMBERS_MAX];
    stopped_t stopped[OMX_CLAP_CHAIN_MEMBERS_MAX];
    own_client_t own[OMX_CLAP_CHAIN_MEMBERS_MAX];
    struct omx_clap_chain *walk = NULL;
    effect_t *const old_head = chain->head;
    const uint32_t count = atomic_load_explicit(&chain->count, memory_order_relaxed);
    uint32_t place[OMX_CLAP_CHAIN_MEMBERS_MAX], j, n_out = 0, n_moving = 0, n_stopped = 0;
    int i, error, named_old_head = 0;

    for (i = 1; i < n; i++)
        named_old_head |= &g_effects[instances[i]] == old_head;

    // the last first, as a chain ends: a member the line names again after its head moves straight, the new head and
    // the members it leaves out go to clients of their own
    for (j = count; j-- > 1;)
    {
        effect_t *member = atomic_load_explicit(&chain->members[j], memory_order_relaxed);

        for (i = 1; i < n && &g_effects[instances[i]] != member; i++)
            ;
        if (i < n)
            moving[n_moving++] = member;
        else
            out[n_out++] = member;
    }
    for (j = 0; j < n_out; j++)
        if ((error = client_ready(out[j], &own[j])) != SUCCESS)
        {
            fprintf(stderr, "chain %d: no client of its own can be made for effect_%d (%d); nothing changed\n", id,
                    out[j]->instance, error);
            break;
        }
    if (j < n_out || (error = chain_walk_make(chain, id, head, &walk)) != SUCCESS
        || (error = members_stop(id, chain, instances, n, stopped, &n_stopped)) != SUCCESS)
    {
        omx_clap_chain_destroy(walk);
        while (j > 0)
            client_drop(&own[--j]);
        return error;
    }
    // the old head's client, which runs the chain and carries its connections, stops last, once nothing after it can fail:
    // a client JACK stops loses its connections, so it is never stopped to be started again. The members stopped before
    // run again with the links they had (members_start)
    error = chain_unload(chain, out, own, n_out, place);
    if (error == SUCCESS && named_old_head && member_stop(old_head) != 0)
    {
        fprintf(stderr, "chain %d: effect_%d's own client cannot be stopped\n", id, old_head->instance);
        chain_reload(chain, out, place, n_out);
        error = ERR_JACK_CLIENT_DEACTIVATION;
    }
    if (error != SUCCESS)
    {
        members_start(id, stopped, n_stopped);
        omx_clap_chain_destroy(walk);
        chain_say(chain);
        return error;
    }
    members_keep_stopped(stopped, n_stopped);

    // from here nothing fails: the old walk keeps its head alone, the head's cycle runs it alone again
    for (j = 0; j < n_moving; j++)
    {
        chain_extract(chain, moving[j]);
        effect_client_set(moving[j], NULL);
    }
    chain_end(chain);
    chain_start(chain, id, head, walk);
    // the members join at their places in the line's order, each walk the line's order without the ones still to join
    for (i = 1; i < n; i++)
    {
        int ret = chain_join(chain, &g_effects[instances[i]], (uint32_t)i);

        if (ret != SUCCESS)
            error = ret;
    }
    chain_say(chain);
    return error;
}

/*
************************************************************************************************************************
*           GLOBAL FUNCTIONS
************************************************************************************************************************
*/

/* what this host differs in from the defaults: mod-host clamps and scans nothing, a plugin is live on jack_activate, an
 * instrument takes MIDI, and the plugin is told which host it is in */
static int configure_core(void)
{
    struct omx_clap_host_config config;

    omx_clap_host_config_default(&config);
    config.clamp = 0;
    config.nonfinite = 0;
    config.warmup = 0;
    config.note_inputs = 1;
    config.preset_load = 1;
    config.track_info = 1;
    config.remote_controls = 1;
    config.lane_channels = 0;   // a JACK port per main channel: any width is carried (omx_clap_host_run_ports)
    if (g_idle_hold != INT32_MIN)
        config.idle_hold_us = g_idle_hold;
    config.name = "omx-clap-host";
    config.vendor = "Pau Aliagas";
    config.url = "";
    return omx_clap_host_configure(&config);
}

/* the LV2 adapter, once: every feature it provides, the numbers above. lilv is not loaded here, only by the first LV2
 * add, so a host that never adds an LV2 plugin never maps it */
void effects_set_state_root(const char *dir)
{
    g_state_root_given = dir;
}

/* the state root: the one -s names, else $XDG_STATE_HOME/omx-clap-host (an absolute XDG_STATE_HOME only, as the base
 * directory specification says), else $HOME/.local/state/omx-clap-host; NULL when there is none */
static const char *state_root(char *buf, size_t size)
{
    const char *xdg = getenv("XDG_STATE_HOME"), *home = getenv("HOME");
    int n;

    if (g_state_root_given)
        n = snprintf(buf, size, "%s", g_state_root_given);
    else if (xdg && xdg[0] == '/')
        n = snprintf(buf, size, "%s/omx-clap-host", xdg);
    else if (home && home[0] == '/')
        n = snprintf(buf, size, "%s/.local/state/omx-clap-host", home);
    else
        return NULL;
    return n > 0 && (size_t)n < size ? buf : NULL;
}

/* an existing directory this process cannot make entries in is no root; one that does not exist yet the adapter makes */
static int state_root_usable(const char *root)
{
    struct stat st;

    if (root[0] != '/')
        return 0;
    if (stat(root, &st) != 0)
        return errno == ENOENT;
    return S_ISDIR(st.st_mode) && access(root, W_OK | X_OK) == 0;
}

static int configure_lv2_with(const char *root, char why[OMX_CLAP_LV2_WHY_MAX])
{
    omx_clap_lv2_config_t config;

    memset(&config, 0, sizeof(config));
    config.features = omx_clap_lv2_provided;
    config.worker_poll_us = OMX_HOSTED_STAGE_WORKER_POLL_US;
    config.worker_ring_bytes = OMX_HOSTED_STAGE_WORKER_RING_BYTES;
    config.atom_buffer_bytes = LV2_ATOM_BUFFER_BYTES;
    config.latency_hold_ms = OMX_HOSTED_STAGE_LATENCY_HOLD_MS;
    config.lilv_soname = NULL;
    config.state_root = root;
    if (omx_clap_lv2_configure(&config, why) != 0)
        return -1;
    // Under JACK every process() gets the buffer size and any change of it, up or down, re-activates (recorded by
    // buffer_size, applied by the tick's resize_apply, the cycles dry meanwhile), so within one activation the block
    // length is fixed: declared, and the adapter refuses a cycle of another length, counted apart from the plugin's own
    // faults (#192).
    {
        struct omx_lv2_feature_options options;

        omx_lv2_feature_options_init(&options);
        options.block.declares |= OMX_LV2_BLOCK_FIXED;
        return omx_clap_lv2_feature_options(&options, why);
    }
}

/** the data roots whoever started the host declared (lv2-as-clap-adapter spec §6.5, owner 2026-12-10): OMX_CLAP_PATH_ROOTS,
 * one root a line, `<name>=<absolute directory>` (the name up to the first '='), handed to the LV2 adapter so a state
 * stores a sample under a root as `<name>/relative/path`. A Zynthian declares its own (zynthian_portable_path.py's
 * table); plugin-hostd's workers inherit the daemon's environment. A list that does not read is said once and no root
 * is declared: every path then stays as the plugin gave it, as before.
 * PRE: none.
 * POST: the adapter holds the declared roots, at most PATH_ROOTS_MAX, or none and one line said on stderr. */
static void configure_path_roots(void)
{
    const char *env = getenv(PATH_ROOTS_ENV);
    char *copy, *line, *save = NULL, why[OMX_CLAP_LV2_WHY_MAX] = "";
    const char *names[PATH_ROOTS_MAX], *dirs[PATH_ROOTS_MAX];
    uint32_t n = 0;
    int bad = 0;

    if (!env || !*env)
        return;
    copy = strdup(env);
    if (!copy)
        return;
    for (line = strtok_r(copy, "\n", &save); line; line = strtok_r(NULL, "\n", &save))
    {
        char *eq = strchr(line, '=');

        if (!*line)
            continue;
        if (!eq || n == sizeof(names) / sizeof(names[0]))
        {
            bad = 1;
            break;
        }
        *eq = '\0';
        names[n] = line;
        dirs[n++] = eq + 1;
    }
    assert(n <= PATH_ROOTS_MAX);
    if (bad || omx_clap_lv2_path_roots(n, names, dirs, why) != 0)
        fprintf(stderr, PATH_ROOTS_ENV " does not read as lines of <name>=<absolute directory> (at most %zu): no data root "
                        "is declared, and a state keeps its paths as the plugin gives them%s%s\n",
                sizeof(names) / sizeof(names[0]), why[0] ? ": " : "", why);
    free(copy);
}

/* the adapter with a state root, so state:makePath is offered; a root that cannot be made or written leaves it
 * unoffered, said once, and a plugin that requires it is refused at add (hosting.features.missing) as before */
static void configure_lv2(void)
{
    char why[OMX_CLAP_LV2_WHY_MAX], buf[PATH_MAX];
    const char *root = state_root(buf, sizeof(buf));

    if (root && !state_root_usable(root))
    {
        fprintf(stderr, "the state root %s is not a directory this host can write: state:makePath is not offered\n", root);
        root = NULL;
    }
    if (root && state_root_enter(root) != 0)
    {
        fprintf(stderr, "the state root %s could not be made, chmod'd to 0700 or entered: state:makePath is not offered, "
                        "and the host's cwd stays its start directory\n", root);
        root = NULL;
    }
    g_lv2_ready = configure_lv2_with(root, why) == 0;
    if (!g_lv2_ready && root && strcmp(why, "lv2.configure.state-root") == 0)
    {
        fprintf(stderr, "the state root %s cannot be made (%s): state:makePath is not offered\n", root, why);
        g_lv2_ready = configure_lv2_with(NULL, why) == 0;
    }
    if (!g_lv2_ready)
        fprintf(stderr, "the LV2 adapter refused its configuration: %s; no LV2 plugin can be added\n", why);
    if (g_lv2_ready)
        configure_path_roots();
}

// JACK's xrun callback, on a thread of its own, registered on every client the host owns with that client as its
// argument: JACK tells every client of every xrun, and the carrier's alone counts. It writes nothing; effects_idle does
static int xrun_cb(void *arg)
{
    if (arg == atomic_load_explicit(&g_carrier, memory_order_acquire))
    {
        xrun_report_note(&g_xruns);
        omx_clap_host_wake();   // the xruns line is the tick's to write (xruns_feedback)
    }
    return 0;
}

/** The global client opened and made the carrier, active, with no port and no process callback, so that its frame clock
 * runs.
 * PRE: no open runs beside the line.
 * POST: SUCCESS with the global client there, or the error with none. */
static int global_open(void)
{
    OMXC_PRE(!g_opening.chain);
    if (g_jack_global_client)
        return SUCCESS;
    g_jack_global_client = jack_client_open("omx-clap-host", JackNoStartServer, NULL);
    kept_forget();
    if (!g_jack_global_client)
    {
        fprintf(stderr, "can't get jack client\n");
        return ERR_JACK_CLIENT_CREATION;
    }
    // its xrun callback is set before it is active, so that no xrun is missed between the two
    jack_set_xrun_callback(g_jack_global_client, xrun_cb, g_jack_global_client);
    if (jack_activate(g_jack_global_client) != 0)
    {
        fprintf(stderr, "can't activate jack client\n");
        jack_client_close(g_jack_global_client);
        g_jack_global_client = NULL;
        return ERR_JACK_CLIENT_ACTIVATION;
    }
    atomic_store_explicit(&g_carrier, g_jack_global_client, memory_order_release);
    g_global_retire = 0;
    OMXC_POST(g_jack_global_client != NULL);
    return SUCCESS;
}

/* the client the host's verbs ask JACK through, the carrier's; a host with none opens its global client now */
static jack_client_t *host_client(void)
{
    jack_client_t *c = atomic_load_explicit(&g_carrier, memory_order_acquire);

    if (!c && global_open() == SUCCESS)
        c = g_jack_global_client;
    return c;
}

/* an instance's own client is active: it carries the count and the clock when the global client did, or none did */
static void client_started(effect_t *effect)
{
    jack_client_t *c = atomic_load_explicit(&g_carrier, memory_order_acquire);

    effect->own_active = 1;
    if (!c || c == g_jack_global_client)
    {
        atomic_store_explicit(&g_carrier, effect->jack_client, memory_order_release);
        g_global_retire = g_jack_global_client != NULL;
    }
}

/** An instance's own client, or that of a chain with a port for each member, is about to stop or close: when it carries,
 * the role goes first to another such client that is active, else to the global client when it is open, else to none: the
 * global client is then opened by the tick GLOBAL_AFTER_MS from here, or by the first verb that needs the clock
 * (host_client), never by the remove, which would wait for the sound server to take it in.
 * PRE: the client is still open.
 * POST: the client carries nothing. */
static void client_stopping(effect_t *effect)
{
    int k;

    OMXC_PRE(effect != NULL);
    if (!effect->own_active)
        return;
    effect->own_active = 0;
    if (atomic_load_explicit(&g_carrier, memory_order_acquire) != effect->jack_client)
        return;
    LIVE_EACH_INSTANCE(k)
        if (g_effects[k].own_active && g_effects[k].jack_client != effect->jack_client)
        {
            atomic_store_explicit(&g_carrier, g_effects[k].jack_client, memory_order_release);
            return;
        }
    for (k = 0; k < CHAINS_MAX; k++)
        if (g_chains[k].member_ports && g_chains[k].head->own_active)
        {
            atomic_store_explicit(&g_carrier, g_chains[k].head->jack_client, memory_order_release);
            return;
        }
    atomic_store_explicit(&g_carrier, g_jack_global_client, memory_order_release);
    g_no_instance_since_ms = now_ms();
    OMXC_POST(atomic_load_explicit(&g_carrier, memory_order_acquire) != effect->jack_client);
}

/** The milliseconds until a host with no instance opens its global client: the one home of that deadline, which the idle
 * tick acts on and effects_next_due_ms wakes the loop for, so the two never disagree (the loop sleeps until its next
 * deadline, #377).
 * PRE: now is now_ms().
 * POST: 0 once GLOBAL_AFTER_MS have passed since the first tick, or since the last instance left; all of them before the
 * first tick. */
static int global_open_wait_ms(uint64_t now)
{
    const uint64_t since = g_no_instance_since_ms ? now - g_no_instance_since_ms : 0;
    const int wait = since >= GLOBAL_AFTER_MS ? 0 : (int)(GLOBAL_AFTER_MS - since);

    OMXC_PRE(now >= g_no_instance_since_ms);
    OMXC_POST((wait == 0) == (since >= GLOBAL_AFTER_MS) && wait <= GLOBAL_AFTER_MS);
    return wait;
}

/** The idle tick's part: the global client closed once an instance client carries, and opened for a host that has had no
 * instance for GLOBAL_AFTER_MS.
 * PRE: none.
 * POST: the first tick is known. */
static void carrier_idle(void)
{
    jack_client_t *c = atomic_load_explicit(&g_carrier, memory_order_acquire);

    if (!g_no_instance_since_ms)
        g_no_instance_since_ms = now_ms();
    if (g_global_retire && g_jack_global_client && c && c != g_jack_global_client)
    {
        jack_client_close(g_jack_global_client);
        g_jack_global_client = NULL;
        g_global_retire = 0;
    }
    else if (!c && global_open_wait_ms(now_ms()) == 0)
        global_open();
    OMXC_POST(g_no_instance_since_ms > 0);
}

// the thread pool's waits past the block (#395) since the last tick: an xrun-class event, added to the xruns count the
// feedback line carries, and said on stderr; a pool made again starts its count over. The pool is asked only when an
// instance's own count moved (the tick's walk, g_pool_late_moved), which the audio thread wakes the tick for: never on
// a tick that has no late request to say (docs/control-loop.md)
static void pool_late_note(void)
{
    struct omx_clap_thread_pool_info info;

    if (g_thread_pool == EFFECTS_THREAD_POOL_OFF || !g_pool_late_moved)
        return;
    g_pool_late_moved = 0;
    omx_clap_host_thread_pool(&info);
    if (info.late < g_pool_late_seen)
        g_pool_late_seen = 0;
    if (info.late == g_pool_late_seen)
        return;
    fprintf(stderr, "thread pool: %llu waits for a helper past the block, counted as xruns\n",
            (unsigned long long)(info.late - g_pool_late_seen));
    atomic_fetch_add_explicit(&g_xruns.count, info.late - g_pool_late_seen, memory_order_relaxed);
    g_pool_late_seen = info.late;
}

/* the tick's walk: an instance's late count moved, so the pool is asked (pool_late_note) */
static void pool_late_seen(effect_t *effect)
{
    const uint32_t late = omx_clap_host_thread_pool_late(effect->clap);

    if (late != effect->pool_late_seen)
    {
        effect->pool_late_seen = late;
        g_pool_late_moved = 1;
    }
}

/* the earlier of two deadlines in milliseconds, -1 none */
static int due_min(int a, int b)
{
    if (a < 0)
        return b;
    return b < 0 || a < b ? a : b;
}

// the xruns line, when the count changed and a second has passed since the last one (xrun_report.h)
static void xruns_feedback(void)
{
    struct timespec now;
    uint64_t count;
    char line[64];

    pool_late_note();
    clock_gettime(CLOCK_MONOTONIC, &now);
    if (!xrun_report_due(&g_xruns, (uint64_t)now.tv_sec * 1000u + (uint64_t)now.tv_nsec / 1000000u, &count))
        return;
    snprintf(line, sizeof(line), HOST_EVENT_XRUNS_FMT, (unsigned long long)count);
    socket_send_feedback(line);
}

/* The client a host kept waiting opened (wait_ready.h) and keeps, never active, with no port: the process maps and locks
 * the sound server's shared memory at its first client and lets it go at its last, 5 ms a time, so while this one is open
 * no instance's client pays that. It is in no cycle and carries nothing (g_carrier). A server that ends takes it along. */
#define KEPT_CLIENT_NAME "omx-clap-host-kept"

/** JACK's shutdown callback of the kept client, on a thread of its own.
 * PRE: arg is NULL, as waiting_ready gave it.
 * POST: g_kept_gone is set and the control thread is woken, which closes the client and clears it. */
static void kept_gone(void *arg)
{
    int before;

    OMXC_PRE(arg == NULL);
    (void)arg;
    before = atomic_exchange(&g_kept_gone, 1);
    omx_clap_host_wake();
    OMXC_POST(!before);     // a server ends once for one client
}

/** The wait is over, on the control thread, whose first client the wait's thread may have opened (sigpipe_blocked).
 * PRE: none.
 * POST: SIGPIPE is blocked on the control thread when a client is kept. */
static void waited(void)
{
    static int over;

    if (over)
        return;
    over = 1;
    wait_ready_end();
    if (g_kept_client != NULL)
        sigpipe_blocked();
    OMXC_POST(over);
}

/** The kept client closed once its server ended, so the next client meets the server that runs then.
 * PRE: none: with no client kept, or one whose server runs, it does nothing. The wait is over (waited).
 * POST: a client kept is one whose server had not ended, or a chain's client opens (rack_opening_end sees to it). */
static void kept_check(void)
{
    if (g_opening.chain)
        return;
    if (!g_kept_client || !atomic_exchange(&g_kept_gone, 0))
        return;
    jack_client_close(g_kept_client);
    g_kept_client = NULL;
    OMXC_POST(!g_kept_client);
}

/** The work of a host kept waiting, on the wait's thread: what an LV2 plugin needs first, for a host whose world is LV2,
 * and the kept client.
 * PRE: the host has started and no command came.
 * POST: none: what could not be made is made, or refused, by the first plugin. */
static void waiting_ready(void)
{
    OMXC_PRE(!g_kept_client);
    if (g_lv2_ready && getenv("LV2_PATH"))
        omx_clap_lv2_ready();
    g_kept_client = jack_client_open(KEPT_CLIENT_NAME, JackNoStartServer, NULL);
    if (!g_kept_client)
        return;
    jack_on_shutdown(g_kept_client, kept_gone, NULL);
    fprintf(stderr, "%s: a client of its own while it waits\n", jack_get_client_name(g_kept_client));
}

/** effects.h: the host's start.
 * PRE: none.
 * POST: SUCCESS with the instances' table made and no chain; else why the host cannot start. */
int effects_init(void)
{
    uint32_t i;
    const char *trace = getenv(NOTE_TRACE_ENV);

    if (trace && *trace && !(g_note_trace = fopen(trace, "a")))
        fprintf(stderr, "%s: %s not opened, no note trace\n", NOTE_TRACE_ENV, trace);

    if (!(g_effects = slot_table_make(MAX_INSTANCES, sizeof(*g_effects))))
    {
        fprintf(stderr, "no memory for the table of the instances\n");
        return ERR_MEMORY_ALLOCATION;
    }
    if (configure_core() != 0)
    {
        fprintf(stderr, "can't configure the clap core\n");
        return ERR_INSTANCE_INVALID;
    }
    for (i = 0; i < CHAINS_MAX; i++)
        g_chains[i].id = -1;
    configure_lv2();
    window_init();
    // no client yet: the first instance's carries the xrun count and the frame clock, or the global client opens when
    // the host has none (g_carrier)
    xrun_report_init(&g_xruns);
    // --ump-input=alsa: the sequencer client is the host's before any instance; a host that cannot open it does not
    // start, rather than play from midi_in what was asked of the sequencer
    if (g_ump_input == UMP_INPUT_ALSA && ump_input_start(ump_clock) != 0)
        return ERR_JACK_CLIENT_CREATION;
    wait_ready_begin(waiting_ready);
    OMXC_POST(g_effects != NULL);
    return SUCCESS;
}

/** The host's end, once no more command comes: every instance, every chain and the host's own client gone.
 * PRE: none
 * POST: SUCCESS, with no client left to carry the count and the clock. */
int effects_finish(void)
{
    waited();
    rack_opening_settle();
    effects_remove(REMOVE_ALL);
    racks_forget();
    if (g_note_trace)
        fclose(g_note_trace);
    g_note_trace = NULL;
    ump_input_stop();
    window_finish();
    atomic_store_explicit(&g_carrier, NULL, memory_order_release);
    if (g_jack_global_client)
        jack_client_close(g_jack_global_client);
    g_jack_global_client = NULL;
    if (g_kept_client)
        jack_client_close(g_kept_client);
    g_kept_client = NULL;
    OMXC_POST(!atomic_load_explicit(&g_carrier, memory_order_acquire));
    return SUCCESS;
}

/* an LV2 plugin's URI: lv2:<uri>, or the URI alone as mod-host takes it; NULL for anything else */
static const char *lv2_uri_of(const char *uri)
{
    if (!uri || strncmp(uri, URI_SCHEME, strlen(URI_SCHEME)) == 0)
        return NULL;
    if (strncmp(uri, LV2_URI_SCHEME, strlen(LV2_URI_SCHEME)) == 0)
        uri += strlen(LV2_URI_SCHEME);
    // an absolute URI: a scheme, then ':' and something after it
    if (!isalpha((unsigned char)uri[0]) || !strchr(uri, ':') || strchr(uri, ':')[1] == '\0')
        return NULL;
    return uri;
}

const char *effects_add_reason(void)
{
    return g_add_reason;
}

/* a device the core could not open is said once, after the add that found it; the plugin runs with no hold */
static void idle_hold_say_once(void)
{
    struct omx_clap_idle_hold hold;

    if (g_idle_hold_said)
        return;
    omx_clap_host_idle_hold(&hold);
    if (hold.code[0] == '\0')
        return;
    fprintf(stderr, "idle hold: %s: /dev/cpu_dma_latency cannot be opened for writing; the plugins run with no hold\n", hold.code);
    g_idle_hold_said = 1;
}

/* a word of the hold: "off", or a non-negative integer, microseconds */
static const char *idle_hold_word_of(int32_t target_us, char *buf, size_t size)
{
    if (target_us == OMX_CLAP_IDLE_HOLD_OFF)
        return "off";
    snprintf(buf, size, "%d", target_us);
    return buf;
}

/** The chain with a port for each member that is running here by its number, or NULL.
 * PRE: id is a chain's number, at least 0.
 * POST: the chain has member_ports and a head. */
static chain_t *rack_of(int id)
{
    chain_t *found = NULL;
    int k;

    OMXC_PRE(id >= 0);
    for (k = 0; k < CHAINS_MAX && !found; k++)
        if (g_chains[k].id == id && g_chains[k].head && g_chains[k].member_ports)
            found = &g_chains[k];
    OMXC_POST(!found || found == &g_chains[k - 1]);
    return found;
}

/** An add refused before it begins: the client opened ahead for it is closed, as it is when a later step refuses. The
 * chain chain_expect named stays named for the instance's next add.
 * PRE: none: an instance no slot has, or one no chain was named for, closes nothing.
 * POST: the answer is `error`, with no client open for an add of the instance. */
static int add_refused(int instance, int error)
{
    const int expect = INSTANCE_IS_VALID(instance) ? g_chain_expects[instance] : 0;
    chain_t *chain = expect ? rack_of(expect - 1) : NULL;
    const uint32_t members = chain ? atomic_load_explicit(&chain->count, memory_order_relaxed) : 0;
    const effect_t *carrier = chain ? chain->head : NULL;

    if (chain)
        rack_close_empty(chain);
    OMXC_POST(!carrier || !carrier->jack_client || members);
    return error;
}

int effects_add(const char *uri, int instance, const char *client_name)
{
    char path[PATH_MAX];
    char why[OMX_CLAP_WHY_MAX];
    char chain_why[CHAIN_WHY_MAX];
    char pin[PHD_SHA256_HEX_LEN + 1];
    const char *id, *lv2_uri;
    effect_t *effect;
    chain_t *chain = NULL;
    int error, expect, k, rack;
    own_open_t own;
    double rate;

    g_add_reason[0] = '\0';
    lv2_uri = lv2_uri_of(uri);
    if (lv2_uri)
        id = lv2_uri;
    else if (parse_uri(uri, path, sizeof(path), &id) != 0)
        return add_refused(instance, ERR_HOST_INVALID_URI);
    if (!INSTANCE_IS_VALID(instance))
        return add_refused(instance, ERR_INSTANCE_INVALID);
    if (instance_exist(instance))
        return add_refused(instance, ERR_INSTANCE_ALREADY_EXISTS);

    // a pin is for the one add that follows it, and so is a chain
    memcpy(pin, g_layout_pins[instance], sizeof(pin));
    g_layout_pins[instance][0] = '\0';
    expect = g_chain_expects[instance];
    g_chain_expects[instance] = 0;
    for (k = 0; expect && k < CHAINS_MAX && !chain; k++)
        if (g_chains[k].id == expect - 1 && g_chains[k].head)
            chain = &g_chains[k];
    if (expect && !chain)
    {
        fprintf(stderr, "effect_%d: chain %d is not running here\n", instance, expect - 1);
        return ERR_INVALID_OPERATION;
    }

    effect = &g_effects[instance];
    if (!slot_table_open(effect, sizeof(*effect)))
    {
        if (chain && chain->member_ports)
            rack_close_empty(chain);
        return ERR_MEMORY_ALLOCATION;
    }
    memset(effect, 0, sizeof(effect_t));
    effect->instance = instance;
    if (g_opening.chain != chain)
        rack_opening_settle();  // another chain's: this instance uses a client before that one is open
    // a chain whose members have ports of their own opens its client for the first of them, while the plugin opens
    rack = effect->rack_member = chain && chain->member_ports;
    if (rack)
    {
        if (!chain->head->jack_client)
            rack_open_begin(chain);
        if (rack_member_name(chain, effect, client_name) != 0)
        {
            error = ERR_INVALID_OPERATION;
            goto error;
        }
    }
    else if (chain)
    {
        // a member added into a chain runs in the head's client from the start: no client of its own is opened, and
        // the name is the one it opens under if it ever leaves (client_back)
        effect_client_set(effect, chain->head->jack_client);
        if (client_name && client_name[0])
            snprintf(effect->client_name, sizeof(effect->client_name), "%s", client_name);
        else
            snprintf(effect->client_name, sizeof(effect->client_name), "effect_%i", instance);
    }
    rate = rate_known();
    if (!chain)
        own_open_begin(&own, instance, client_name);
    error = lv2_uri ? open_lv2(lv2_uri, effect, rate) : open_clap(path, id, &effect->clap);
    // the client is taken whatever became of the plugin, so an error closes it; with no client the add says that alone
    if (!chain && (k = own_open_end(&own, effect)) != SUCCESS)
    {
        g_add_reason[0] = '\0';
        error = k;
    }
    if (error == SUCCESS && !chain && lv2_uri)
        error = lv2_at_rate(lv2_uri, effect, (double)jack_get_sample_rate(effect->jack_client));
    if (error != SUCCESS)
        goto error;
    if (!lv2_uri && !(effect->clap_path = strdup(path)))
    {
        error = ERR_MEMORY_ALLOCATION;
        goto error;
    }
    if (lv2_uri && lv2_params_build(effect) != 0)
    {
        fprintf(stderr, "%s: its parameters cannot be read\n", id);
        error = ERR_HOST_INSTANTIATION;
        goto error;
    }
    if (layout_record(effect, pin, id) != 0)
    {
        error = OMX_REPLY_HOST_PIN_LAYOUT_MISMATCH_RESP;
        goto error;
    }
    if (outputs_build(effect) != 0)
    {
        error = ERR_HOST_INSTANTIATION;
        goto error;
    }
    // the lane's width asked before the ports are registered from the description: a plugin that cannot offer it
    // keeps its declared layout (OMX_CLAP_LAYOUT_DECLARED), carried as it is
    if ((effect->clap->in_channels && effect->clap->in_channels != g_lane_channels) || effect->clap->channels != g_lane_channels)
    {
        why[0] = '\0';
        if (lane_request(effect->clap, effect->clap->in_channels != 0, why) < 0)
        {
            fprintf(stderr, "%s: %s\n", id, why);
            snprintf(g_add_reason, sizeof(g_add_reason), "%s", why);
            error = ERR_HOST_INSTANTIATION;
            goto error;
        }
    }

    if (rack)
    {
        if (!chain->head->jack_client && (error = rack_open(chain)) != SUCCESS)
            goto error;
        effect_client_set(effect, chain->head->jack_client);
    }

    effect->in_ports = effect->clap->in_channels;
    effect->out_ports = effect->clap->channels;
    effect->instrument = effect->clap->desc && effect->clap->desc->features
                         && clap_plugin_features_has(effect->clap->desc->features, CLAP_PLUGIN_FEATURE_INSTRUMENT);
    // the widths a chain's walk takes (member_fits): any change of width between members is matched, never refused
    if (chain && !rack && !member_fits(effect, chain->head, chain_why))
    {
        fprintf(stderr, "chain %d: effect_%d (%u in, %u out) %s\n", chain->id, instance, effect->in_ports, effect->out_ports,
                chain_why);
        error = ERR_INVALID_OPERATION;
        goto error;
    }
    if ((!chain && (error = main_ports_register(effect)) != SUCCESS) || (error = aux_register(effect, true, !chain)) != SUCCESS
        || (error = aux_register(effect, false, !chain)) != SUCCESS)
        goto error;
    if (aux_blocks(effect, jack_get_buffer_size(effect->jack_client)) != 0)
    {
        error = ERR_MEMORY_ALLOCATION;
        goto error;
    }

    // a member has no note port, or gets its own with its other ports (rack_ports_on): its note verbs reach it through
    // the ring, as they do a member that joined by a line
    if (effect->clap->note_inputs)
    {
        if (!chain && note_port_register(effect, effect->jack_client, &effect->midi_port) != 0)
        {
            error = ERR_JACK_PORT_REGISTER;
            goto error;
        }
        effect->note_ring_buf = malloc(NOTE_RING_BYTES);
        if (!effect->note_ring_buf || omx_msgring_init(&effect->note_ring, effect->note_ring_buf, NOTE_RING_BYTES) != 0)
        {
            error = ERR_MEMORY_ALLOCATION;
            goto error;
        }
        if (g_note_trace && (!(effect->trace_ring_buf = malloc(NOTE_TRACE_RING_BYTES)) ||
                             omx_msgring_init(&effect->trace_ring, effect->trace_ring_buf, NOTE_TRACE_RING_BYTES) != 0))
        {
            error = ERR_MEMORY_ALLOCATION;
            goto error;
        }
        // --ump-input=alsa: the notes come from a sequencer port of the instance's own, where JACK MIDI would register
        // its midi_in: an instance added into a chain has none and hears the head's packets, as it would its midi_in
        // (#300), but one with ports of its own hears what is sent to it alone. The ring is bound before the port exists, so the reader never finds a port without one; the cycle's
        // packets are kept for the layers should the instance head a chain
        if (g_ump_input == UMP_INPUT_ALSA && (!chain || rack))
        {
            void *buf = malloc(UMP_RING_BYTES);

            effect->ump_cycle = calloc(UMP_CYCLE_PACKETS, sizeof(*effect->ump_cycle));
            if (!buf || !effect->ump_cycle || omx_msgring_init(&effect->ump_ring, buf, UMP_RING_BYTES) != 0)
            {
                free(buf);
                error = ERR_MEMORY_ALLOCATION;
                goto error;
            }
            effect->ump_ring_buf = buf;
            effect->ump_port = ump_input_port_open(instance, &effect->ump_ring);
            if (effect->ump_port < 0)
            {
                fprintf(stderr, "effect_%d: the sequencer makes no port for it\n", instance);
                free(effect->ump_ring_buf);
                effect->ump_ring_buf = NULL;
                error = ERR_JACK_PORT_REGISTER;
                goto error;
            }
        }
    }

    if (effect->clap->note_outputs && !chain)
    {
        effect->midi_out_port = jack_port_register(effect->jack_client, note_port_name(effect, false), JACK_DEFAULT_MIDI_TYPE, JackPortIsOutput, 0);
        if (!effect->midi_out_port)
        {
            error = ERR_JACK_PORT_REGISTER;
            goto error;
        }
    }

    if (!chain)
        callbacks_set(effect);

    // --thread-pool on: the plugin's tasks go to the process's pool, its helpers at the JACK thread's priority (#395)
    if (g_thread_pool == EFFECTS_THREAD_POOL_ON)
    {
        const int priority = jack_client_real_time_priority(effect->jack_client);

        omx_clap_host_thread_pool_use(effect->clap, 1, priority > 0 && priority <= 99 ? priority : 0);
    }

    if (omx_clap_host_activate(effect->clap, jack_get_sample_rate(effect->jack_client), jack_get_buffer_size(effect->jack_client), why) != 0)
    {
        if (lv2_uri)
            lv2_reason(why);
        fprintf(stderr, "%s: %s\n", id, why);
        snprintf(g_add_reason, sizeof(g_add_reason), "%s", why);
        error = ERR_HOST_INSTANTIATION;
        goto error;
    }
    atomic_store_explicit(&effect->rate, (double)jack_get_sample_rate(effect->jack_client), memory_order_relaxed);
    host_transport_read(&g_transport, &effect->intent);
    omx_clap_host_set_transport(effect->clap, &effect->transport_src);
    omx_clap_host_arm(effect->clap);

    if (rack && (error = rack_ports_on(effect)) != SUCCESS)
    {
        fprintf(stderr, "chain %d: effect_%d: JACK makes not all of its ports on client %s\n", chain->id, instance,
                chain->head->client_name);
        goto error;
    }
    if (rack && (error = rack_start(chain)) != SUCCESS)
        goto error;
    if (chain)
    {
        // into the walk at its end: the head's thread runs it from the next walk the library publishes
        effect->latency_published = omx_clap_host_latency(effect->clap);
        fprintf(stderr, "effect_%i: latency %u frames\n", instance, effect->latency_published);
        if ((k = chain_insert(chain, effect, atomic_load_explicit(&chain->count, memory_order_relaxed))) != 0)
        {
            fprintf(stderr, "chain %d: effect_%d cannot join it (%d)\n", chain->id, instance, k);
            error = ERR_INVALID_OPERATION;
            goto error;
        }
        chain_say(chain);
        if (rack)
            rack_moved(chain, RACK_LATENCY);
    }
    else if (jack_activate(effect->jack_client) != 0)
    {
        fprintf(stderr, "can't activate jack_client\n");
        error = ERR_JACK_CLIENT_ACTIVATION;
        goto error;
    }
    else
    {
        client_name_node(effect->jack_client, effect);
        client_started(effect);
        publish_latency(effect, true);
    }
    idle_hold_say_once();
    if (g_show_ui)
    {
        const char *code;

        // the add stands whatever the window answers: the plugin runs, and stderr says why it shows none
        if (window_show(effect->clap, effect->clap->desc->name, &code) != 0)
            fprintf(stderr, "effect_%d: no window: %s\n", instance, code);
    }

    OMXC_POST(instance_exist(instance) && effect->clap != NULL);
    return instance;

error:
    // the head's client is not this instance's to close
    if (rack && effect->jack_client)
        rack_ports_off(effect);
    if (chain)
        effect_client_set(effect, NULL);
    instance_free(effect);
    if (rack)
        rack_close_empty(chain);
    return error;
}

/** The chain the next add of the instance joins in the head's client (effects_add). A chain with a port for each member
 * has its client begun here for its first one (rack_open_begin): the add then waits for the sound server no longer than it
 * takes beyond the plugin's own load. One that cannot be opened is tried again, and said, by the add.
 * PRE: chain is a chain's number, as chain_word takes it; any number may be given for the instance.
 * POST: SUCCESS with the add to come told of the chain, or ERR_INSTANCE_INVALID. A client opened for an add that was then
 * told of another chain is closed. */
int effects_chain_expect(int instance, int chain)
{
    chain_t *rack, *before;

    OMXC_PRE(chain >= 0 && chain < INT32_MAX);
    if (!INSTANCE_IS_VALID(instance))
        return ERR_INSTANCE_INVALID;
    rack = rack_of(chain);
    before = g_chain_expects[instance] ? rack_of(g_chain_expects[instance] - 1) : NULL;
    if (before && before != rack)
        rack_close_empty(before);
    if (rack && !rack->head->jack_client && !atomic_load_explicit(&rack->count, memory_order_relaxed))
        rack_open_begin(rack);
    g_chain_expects[instance] = chain + 1;
    OMXC_POST(g_chain_expects[instance] == chain + 1);
    return SUCCESS;
}

/** chain_ports: the chain `id` given a port for each member on one client of its own, for the adds chain_expect names.
 * PRE: client_name is not NULL.
 * POST: SUCCESS with the declaration standing until the host ends; the same one again changes nothing and leaves a client
 * that opens to its thread. One that is taken and is not the same waits for that client first; another name is taken while
 * the chain has no member. ERR_INVALID_OPERATION, said on stderr, for a name JACK would not take as it is,
 * for a chain that has members under another name and for a chain a chain line made; ERR_MEMORY_ALLOCATION. */
int effects_chain_ports(int id, const char *client_name)
{
    chain_t *chain = NULL;
    effect_t *carrier;
    const char *why = NULL;
    int k, error;

    OMXC_PRE(client_name != NULL);
    for (k = 0; k < CHAINS_MAX && !chain; k++)
        if (g_chains[k].id == id)
            chain = &g_chains[k];
    if (id < 0 || !client_name[0] || strchr(client_name, ':') || strlen(client_name) >= (size_t)jack_client_name_size()
        || strlen(client_name) >= REQUESTED_CLIENT_NAME_BUF_SIZE)
        why = "is no name for its client";
    else if (chain && !chain->member_ports)
        why = "asks for ports of a chain that runs in its head's client";
    else if (chain && strcmp(chain->head->client_name, client_name) && atomic_load_explicit(&chain->count, memory_order_relaxed))
        why = "is another name than its members' client has";
    else if (!chain && !(chain = chain_slot_free()))
        why = "finds no room for one more chain";
    if (why)
    {
        fprintf(stderr, "chain %d: chain_ports \"%s\" %s\n", id, client_name, why);
        return ERR_INVALID_OPERATION;
    }
    if (!chain->member_ports)
    {
        if (!(carrier = calloc(1, sizeof(*carrier))))
            return ERR_MEMORY_ALLOCATION;
        carrier->instance = -1;
        chain->member_ports = 1;
        if ((error = chain_walk_make(chain, id, carrier, &chain->walk)) != SUCCESS)
        {
            chain->member_ports = 0;
            free(carrier);
            return error;
        }
        chain->head = carrier;
        chain->id = id;
        atomic_store_explicit(&carrier->chain_run, chain, memory_order_relaxed);
    }
    carrier = chain->head;
    if (strcmp(carrier->client_name, client_name))
        rack_close_empty(chain);    // open under the other name for an add that has not come, or opening: waited for there
    snprintf(carrier->client_name, sizeof(carrier->client_name), "%s", client_name);
    OMXC_POST(carrier != NULL);
    return SUCCESS;
}

int effects_pin_expect(int instance, const char *layout)
{
    char scheme[32], hex[PHD_SHA256_HEX_LEN + 1];

    if (!INSTANCE_IS_VALID(instance))
        return ERR_INSTANCE_INVALID;
    if (phd_pin_layout_parse(layout, scheme, sizeof(scheme), hex) != 0)
        return ERR_INVALID_OPERATION;
    if (strcmp(scheme, PHD_PIN_LAYOUT_SCHEME) != 0)
    {
        fprintf(stderr, "instance %d: layout pin scheme %s is not %s\n", instance, scheme, PHD_PIN_LAYOUT_SCHEME);
        return OMX_REPLY_HOST_PIN_ABSENT_RESP;
    }
    memcpy(g_layout_pins[instance], hex, sizeof(hex));
    return SUCCESS;
}

int effects_remove(int effect_id)
{
    int start, end, j;

    if (effect_id == REMOVE_ALL)
    {
        start = 0;
        end = OMX_HOSTED_STAGE_MAX_PLUGIN_INSTANCES;      // the tool instances are not plugins: remove-all leaves them
    }
    else
    {
        if (!instance_exist(effect_id))
            return ERR_INSTANCE_NON_EXISTS;
        start = effect_id;
        end = start + 1;
    }

    // every chain's members go first when all go, so that no head's removal gives them a client of their own
    for (j = 0; effect_id == REMOVE_ALL && j < CHAINS_MAX; j++)
        while (g_chains[j].id >= 0 && atomic_load_explicit(&g_chains[j].count, memory_order_relaxed) > 1)
            chain_drop(atomic_load_explicit(&g_chains[j].members[1], memory_order_relaxed));

    for (j = effect_id == REMOVE_ALL ? live_next(&g_live, -1) : start; j >= 0 && j < end;
         j = effect_id == REMOVE_ALL ? live_next(&g_live, j) : j + 1)
    {
        effect_t *effect = &g_effects[j];

        if (!instance_exist(j))
            continue;
        // a member leaves the walk, the chain closing around it; a head's members each get a client of their own back
        if (client_borrowed(effect))
        {
            chain_drop(effect);
            continue;
        }
        if (effect->chain)
        {
            chain_t *chain = effect->chain;
            effect_t *out[OMX_CLAP_CHAIN_MEMBERS_MAX];
            uint32_t count = atomic_load_explicit(&chain->count, memory_order_relaxed), n_out = 0, k;
            int error;

            // the last first, as a chain ends; a client JACK will not make or activate for one keeps the chain and the
            // head as they were, and the remove answers the error
            for (k = count; k-- > 1;)
                out[n_out++] = atomic_load_explicit(&chain->members[k], memory_order_relaxed);
            if ((error = chain_clients_back(chain, out, n_out)) != SUCCESS)
            {
                chain_say(chain);
                return error;
            }
            chain_end(chain);
        }
        client_stopping(effect);
        if (jack_deactivate(effect->jack_client) != 0)
        {
            client_started(effect);
            return ERR_JACK_CLIENT_DEACTIVATION;
        }
        instance_free(effect);
    }

    return SUCCESS;
}

/** chain <chain> <instance> ...: the instances, in this order, one chain run in the first one's client (docs/chain.md).
 * A refusal changes nothing: every check, every client of its own that a member leaving the walk goes back to and a
 * new chain's library chain come before the first change, and a member named anew whose own client JACK will not stop
 * is refused with the ones stopped before it started again, with the links they had. A chain already running with the
 * same head then changes in place: the members left out leave the walk, the members kept take the line's order in ONE
 * walk (a move; a refusal of the library keeps the order it had and the line answers ERR_INVALID_OPERATION), the
 * members named anew join at their places, and the members left out run in the clients made for them; one JACK will
 * not activate stays in the walk, at its end, and the line answers the error. A line with another head is
 * chain_rehead's: all of it or none.
 * PRE: instances holds n words.
 * POST: SUCCESS with the chain's members the n the line names, or the error as above. */
int effects_chain(int id, const int *instances, int n)
{
    char why[CHAIN_WHY_MAX];
    chain_t *chain = NULL, *slot = NULL;
    struct omx_clap_chain *walk = NULL;
    effect_t *head;
    effect_t *leaving[OMX_CLAP_CHAIN_MEMBERS_MAX], *kept[OMX_CLAP_CHAIN_MEMBERS_MAX];
    stopped_t joining[OMX_CLAP_CHAIN_MEMBERS_MAX];
    own_client_t own[OMX_CLAP_CHAIN_MEMBERS_MAX];
    uint32_t count, j, n_leaving = 0, n_joining = 0, n_kept = 0;
    int i, k, error, ret;

    OMXC_PRE(n < 1 || instances != NULL);
    if (id < 0 || n < 1 || n > (int)OMX_CLAP_CHAIN_MEMBERS_MAX)
        return ERR_INVALID_OPERATION;
    for (i = 0; i < n; i++)
        if (!instance_exist(instances[i]))
        {
            fprintf(stderr, "chain %d: there is no effect_%d\n", id, instances[i]);
            return ERR_INSTANCE_NON_EXISTS;
        }
    for (k = 0; k < CHAINS_MAX && !chain; k++)
        if (g_chains[k].id == id)
            chain = &g_chains[k];
    if (chain && chain->member_ports)
    {
        fprintf(stderr, "chain %d: its members have ports of their own: their links order them, no chain line\n", id);
        return ERR_INVALID_OPERATION;
    }
    head = &g_effects[instances[0]];
    for (i = 0; i < n; i++)
    {
        const effect_t *effect = &g_effects[instances[i]];

        for (k = 0; k < i; k++)
            if (instances[k] == instances[i])
            {
                fprintf(stderr, "chain %d: effect_%d is named twice\n", id, instances[i]);
                return ERR_INVALID_OPERATION;
            }
        if (effect->chain && effect->chain != chain)
        {
            fprintf(stderr, "chain %d: effect_%d is in chain %d\n", id, instances[i], effect->chain->id);
            return ERR_INVALID_OPERATION;
        }
        // every member's main output of one channel or more, its main ports no wider than the head's walk; a member of
        // no main input is an instrument (#300); a change of width between neighbours is matched, never refused (#232)
        if (!member_fits(effect, head, why))
        {
            fprintf(stderr, "chain %d: effect_%d (%u in, %u out) %s\n", id, instances[i], effect->in_ports, effect->out_ports,
                    why);
            return ERR_INVALID_OPERATION;
        }
    }
    if (chain && chain->head != head)
        return chain_rehead(chain, id, head, instances, n);
    if (!chain && !(slot = chain_slot_free()))
    {
        fprintf(stderr, "chain %d: this host runs %u chains already\n", id, CHAINS_MAX);
        return ERR_INVALID_OPERATION;
    }

    // the clients of their own the members the line leaves out go back to, made before anything changes
    count = chain ? atomic_load_explicit(&chain->count, memory_order_relaxed) : 0;
    for (j = 1; j < count; j++)
    {
        effect_t *member = atomic_load_explicit(&chain->members[j], memory_order_relaxed);

        for (i = 1; i < n && &g_effects[instances[i]] != member; i++)
            ;
        if (i < n)
            continue;
        leaving[n_leaving] = member;
        if ((error = client_ready(member, &own[n_leaving])) != SUCCESS)
        {
            fprintf(stderr, "chain %d: no client of its own can be made for effect_%d (%d); nothing changed\n", id,
                    member->instance, error);
            while (n_leaving > 0)
                client_drop(&own[--n_leaving]);
            return error;
        }
        n_leaving++;
    }
    // a new chain's library chain, then the members the line names anew stop their own clients' cycles; a client JACK
    // will not stop and the ones stopped before it run again, and the line answers the error
    if ((!chain && (error = chain_walk_make(slot, id, head, &walk)) != SUCCESS)
        || (error = members_stop(id, chain, instances, n, joining, &n_joining)) != SUCCESS)
    {
        if (!chain)
            omx_clap_chain_destroy(walk);
        while (n_leaving > 0)
            client_drop(&own[--n_leaving]);
        return error;
    }
    members_keep_stopped(joining, n_joining);
    if (!chain)
    {
        chain = slot;
        chain_start(chain, id, head, walk);
    }

    // from here JACK refuses nothing that changes the walk. The members the line leaves out leave it first
    for (j = 0; j < n_leaving; j++)
        chain_extract(chain, leaving[j]);
    // the members it keeps take the line's order in one walk (a move): the head, then the others as the line names them.
    // A refusal of the library leaves the walk in the order it had and the line answers it
    kept[n_kept++] = head;
    for (i = 1; i < n; i++)
        if (g_effects[instances[i]].chain == chain)
            kept[n_kept++] = &g_effects[instances[i]];
    for (j = 0; j < n_kept && atomic_load_explicit(&chain->members[j], memory_order_relaxed) == kept[j]; j++)
        ;
    error = SUCCESS;
    if (j < n_kept && (ret = chain_order(chain, kept, n_kept)) != 0)
    {
        fprintf(stderr, "chain %d: the library refuses the order (%d); the walk keeps the one it had\n", id, ret);
        error = ERR_INVALID_OPERATION;
    }
    // the members named anew join at their places in the line's order: each walk is the line's order without the
    // members still to join
    for (i = 1; i < n; i++)
    {
        effect_t *effect = &g_effects[instances[i]];

        if (effect->chain == chain)
            continue;
        if ((ret = chain_join(chain, effect, (uint32_t)i)) != SUCCESS)
            error = ret;
    }
    // and the members left out run in the clients made for them; one JACK will not activate stays in the walk, at its
    // end, and the line answers the error
    for (j = 0; j < n_leaving; j++)
        if (client_take(leaving[j], &own[j]) != SUCCESS)
        {
            fprintf(stderr, "chain %d: effect_%d's own client cannot be activated; it stays in the chain\n", id,
                    leaving[j]->instance);
            effect_client_set(leaving[j], chain->head->jack_client);
            if (chain_insert(chain, leaving[j], atomic_load_explicit(&chain->count, memory_order_relaxed)) != 0)
            {
                effect_client_set(leaving[j], NULL);
                instance_free(leaving[j]);
            }
            error = ERR_JACK_CLIENT_ACTIVATION;
        }
    chain_say(chain);
    count = atomic_load_explicit(&chain->count, memory_order_relaxed);
    OMXC_POST(error != SUCCESS || count == (uint32_t)n);
    return error;
}

int effects_bypass(int effect_id, int value)
{
    if (!instance_exist(effect_id))
        return ERR_INSTANCE_NON_EXISTS;
    omx_clap_host_bypass(g_effects[effect_id].clap, value);
    return SUCCESS;
}

/* the CLAP parameter whose org.openmixer.param-contract/1 entry keeps `symbol`: 0 with `*id`, -1 for an uncontracted
 * plugin or a symbol no entry keeps. The contract is the one the open read and checked (R1: no two entries share a
 * symbol), held by the instance; the plugin is not asked. */
static int clap_param_by_symbol(const effect_t *effect, const char *symbol, clap_id *id)
{
    return effect->clap ? omx_clap_host_param_by_symbol(effect->clap, symbol, id) : -1;
}

/* the parameter a param_set, param_get or param_info names (and a curve_bind term, whose values the curve verbs read
 * through param_get): its CLAP id in decimal; for an LV2 plugin, a control port's lv2:symbol or a numeric patch
 * parameter's symbol; for a CLAP plugin, the
 * symbol its parameter contract keeps, the one a panel description serves the parameter by (omx-panel's describe,
 * servedSymbolOf); `*lv2` the LV2 control port or patch parameter it is, NULL for a CLAP plugin's parameter */
static int param_of(const effect_t *effect, const char *control_symbol, clap_id *id, const lv2_param_t **lv2)
{
    const lv2_param_t *param = NULL;

    if (parse_param_id(control_symbol, id) == 0)
        param = effect->lv2_entry ? lv2_param_by_id(effect, *id) : NULL;
    else if (effect->lv2_entry && (param = lv2_param_by_symbol(effect, control_symbol)) != NULL)
        *id = param->id;
    else if (effect->lv2_entry || clap_param_by_symbol(effect, control_symbol, id) != 0)
        return -1;
    *lv2 = param;
    return 0;
}

/** A controller sets a row: the plugin has the value, and the controllers know it.
 * PRE: effect is not NULL and holds a plugin.
 * POST: what clap_param_set answers. */
static int param_set_by_controller(effect_t *effect, clap_id id, double value)
{
    int ret;

    OMXC_PRE(effect != NULL && effect->clap != NULL);
    ret = clap_param_set(effect->clap, id, value);
    if (ret == SUCCESS)
        param_told(effect, id, value);
    OMXC_POST(ret == SUCCESS || ret == ERR_HOST_INVALID_PARAM_SYMBOL || ret == ERR_INVALID_OPERATION);
    return ret;
}

/** Sets a control of the plugin, by its symbol or its number, or the host's bypass.
 * PRE: control_symbol is not NULL.
 * POST: none: the answer is the plugin's. */
int effects_set_parameter(int effect_id, const char *control_symbol, float value)
{
    const lv2_param_t *lv2;
    clap_id id;

    OMXC_PRE(control_symbol != NULL);
    if (!instance_exist(effect_id))
        return ERR_INSTANCE_NON_EXISTS;
    if (strcmp(control_symbol, BYPASS_PORT_SYMBOL) == 0)
    {
        omx_clap_host_bypass(g_effects[effect_id].clap, value > 0.5f);
        return SUCCESS;
    }
    if (param_of(&g_effects[effect_id], control_symbol, &id, &lv2) != 0)
        return ERR_HOST_INVALID_PARAM_SYMBOL;
    if (lv2_bypass_param(lv2))
    {
        lv2_bypass_write(&g_effects[effect_id], lv2, value);
        return SUCCESS;
    }
    return param_set_by_controller(&g_effects[effect_id], id, value);
}

/** The value of a parameter, by its symbol: as it is now for an LV2 control input, else once the writes before it are taken.
 * PRE: control_symbol and value are not NULL.
 * POST: SUCCESS with `*value` written, or the refusal and `*value` as it was. */
int effects_get_parameter(int effect_id, const char *control_symbol, float *value)
{
    const lv2_param_t *lv2;
    clap_id id;
    double v;
    int ret;

    OMXC_PRE(control_symbol != NULL && value != NULL);
    if (!instance_exist(effect_id))
        return ERR_INSTANCE_NON_EXISTS;
    if (strcmp(control_symbol, BYPASS_PORT_SYMBOL) == 0)
    {
        *value = omx_clap_host_bypassed(g_effects[effect_id].clap) ? 1.0f : 0.0f;
        return SUCCESS;
    }
    if (param_of(&g_effects[effect_id], control_symbol, &id, &lv2) != 0)
        return ERR_HOST_INVALID_PARAM_SYMBOL;
    if (lv2_bypass_param(lv2))
    {
        *value = lv2_bypass_read(&g_effects[effect_id], lv2);
        return SUCCESS;
    }

    /* an LV2 control input is written by its host alone, and a property's read waits for the plugin's answer after a load
     * (the adapter's get_value): with no write of its own waiting it is read at once, whatever else waits. A CLAP plugin
     * may move one parameter with another, and an output answers for them all. */
    if (lv2 && !(lv2->flags & CLAP_PARAM_IS_READONLY) && !omx_clap_host_param_waits(g_effects[effect_id].clap, id))
        ret = omx_clap_host_param_read(g_effects[effect_id].clap, id, &v) == 0 ? SUCCESS : ERR_HOST_INVALID_PARAM_SYMBOL;
    else
        ret = clap_param_get(g_effects[effect_id].clap, id, &v);
    if (ret == SUCCESS)
        *value = (float)v;
    OMXC_POST(ret <= SUCCESS);
    return ret;
}

/* the hosting code of the last patch_set or patch_get refused, "" when the last one was not */
static char g_patch_why[OMX_CLAP_LV2_WHY_MAX];

const char *effects_patch_why(void)
{
    return g_patch_why;
}

/* is `uri` a string or path property of the plugin (a patch:writable atom:String or atom:Path)? */
static int patch_is_text(const clap_plugin_t *plugin, const char *uri)
{
    omx_clap_lv2_text_info_t info;
    uint32_t i, n = omx_clap_lv2_patch_text_count(plugin);

    for (i = 0; i < n; i++)
        if (omx_clap_lv2_patch_text_info(plugin, i, &info) && strcmp(info.uri, uri) == 0)
            return 1;
    return 0;
}

/* how long a patch_set of a text waits for the block that takes the previous write: 1 ms steps */
#define PATCH_BUSY_WAIT_MS 200

/* how long a patch_get of a text waits for the plugin's answer to its patch:Get: 1 ms steps. A running instance answers
 * in its next block, a few ms at any rate and quantum; the wait ends at the answer */
#define PATCH_GET_WAIT_MS 200

/** patch_set: one patch property of an LV2 plugin, a number through its parameter, a path or a string through the
 * plugin's own patch port (effects.h has the answers).
 * PRE: uri and value are not NULL.
 * POST: a path or a string the plugin did not take has its hosting code in g_patch_why. */
int effects_patch_set(int effect_id, const char *uri, const char *value)
{
    const struct timespec ms = { 0, 1000000L };
    const clap_plugin_t *plugin;
    unsigned waited;
    clap_id id;
    char *end;
    double v;

    OMXC_PRE(uri != NULL && value != NULL);
    g_patch_why[0] = '\0';
    if (!instance_exist(effect_id))
        return ERR_INSTANCE_NON_EXISTS;
    // a CLAP plugin has no patch property: the verb is not one it answers
    if (!g_effects[effect_id].lv2_entry)
        return ERR_INVALID_OPERATION;
    plugin = g_effects[effect_id].clap->plugin;
    // a number keeps the parameter path: the adapter's parameter above the port indices
    if (omx_clap_lv2_patch_param_id(plugin, uri, &id))
    {
        errno = 0;
        v = phd_number_read(value, &end);
        if (end == value || *end != '\0' || errno == ERANGE || v != v)
            return ERR_INVALID_OPERATION;
        return param_set_by_controller(&g_effects[effect_id], id, v);
    }
    // a path or a string goes through the plugin's own patch port. A write while the previous one still waits for its
    // block is held for that block, up to PATCH_BUSY_WAIT_MS, as a client sends its writes one after another
    for (waited = 0;; waited++)
    {
        if (omx_clap_lv2_patch_text_set(plugin, uri, value, g_patch_why) == 0)
            return SUCCESS;
        if (strcmp(g_patch_why, OMX_HOSTING_PATCH_BUSY) != 0 || waited >= PATCH_BUSY_WAIT_MS)
            break;
        nanosleep(&ms, NULL);
    }
    OMXC_POST(g_patch_why[0] != '\0');
    return strcmp(g_patch_why, OMX_HOSTING_PATCH_NOT_WRITABLE) == 0 ? ERR_HOST_INVALID_PARAM_SYMBOL : ERR_INVALID_OPERATION;
}

/** patch_get: the value of one patch property of an LV2 plugin (effects.h has the answers).
 * PRE: uri is not NULL, and buf holds size bytes.
 * POST: buf is a text of fewer than size bytes, unless size is 0. */
int effects_patch_get(int effect_id, const char *uri, char *buf, size_t size)
{
    const struct timespec ms = { 0, 1000000L };
    const clap_plugin_t *plugin;
    uint32_t before = 0;
    unsigned waited;
    clap_id id;
    double v;
    int ret;

    OMXC_PRE(uri != NULL && (buf != NULL || size == 0));
    g_patch_why[0] = '\0';
    if (size)
        buf[0] = '\0';
    if (!instance_exist(effect_id))
        return ERR_INSTANCE_NON_EXISTS;
    if (!g_effects[effect_id].lv2_entry)
        return ERR_INVALID_OPERATION;
    plugin = g_effects[effect_id].clap->plugin;
    if (omx_clap_lv2_patch_param_id(plugin, uri, &id))
    {
        ret = clap_param_get(g_effects[effect_id].clap, id, &v);
        if (ret == SUCCESS)
            (void)phd_number_print(buf, size, "%.4f", v);
        OMXC_POST(size == 0 || memchr(buf, '\0', size) != NULL);
        return ret;
    }
    if (!patch_is_text(plugin, uri))
    {
        snprintf(g_patch_why, sizeof(g_patch_why), "%s", OMX_HOSTING_PATCH_NOT_WRITABLE);
        return ERR_HOST_INVALID_PARAM_SYMBOL;
    }
    // the value the plugin holds, not the host's last write (plugin-hostd#396): asked of the plugin, which answers in
    // its next block, and waited for while the instance runs its blocks. Sfizz names a file only once it has loaded it,
    // and after a state load names the file the state restored. A plugin that does not answer within the wait is read
    // as it last reported, else as the host last wrote
    if (__atomic_load_n(&g_effects[effect_id].clap->active, __ATOMIC_ACQUIRE) && omx_clap_lv2_patch_text_ask(plugin, uri, &before))
        for (waited = 0; waited < PATCH_GET_WAIT_MS; waited++)
        {
            const uint32_t now = omx_clap_lv2_patch_text_reports(plugin, uri);

            if (now != before && !(now & 1u))
                break;
            nanosleep(&ms, NULL);
        }
    omx_clap_lv2_patch_text_get(plugin, uri, buf, (uint32_t)size);
    return SUCCESS;
}

/* the rows of the last preset_list, gone */
static void presets_forget(effect_t *effect)
{
    uint32_t i;

    for (i = 0; i < effect->presets_count; i++)
    {
        free(effect->preset_keys[i]);
        free(effect->preset_names[i]);
    }
    free(effect->preset_keys);
    free(effect->preset_names);
    effect->preset_keys = effect->preset_names = NULL;
    effect->presets_count = 0;
}

struct preset_listing
{
    const char *plugin_id;  // the instance's plugin: a preset naming other plugins only is left out
    int lv2;                // an LV2 plugin through the adapter: a PLUGIN location's key is the preset's URI, bare
    char **keys, **names;
    uint32_t n, cap;
    int failed;             // memory ran out: the listing is refused, not cut short
};

/* the largest output of omx-clap-scan --json read for a preset listing: some thousands of presets, each a line */
#define PRESET_SCAN_MAX_BYTES (32u * 1024u * 1024u)
/* how long omx-clap-scan has to list a plugin's presets: nine tenths of plugin-hostd's rpc timeout, the time a worker
 * has to answer before the daemon kills it with every instance it holds, so the refusal reaches the daemon first (the
 * scanner is killed and reaped in a few milliseconds). Surge XT 1.4 needs 3.6 to 4.1 s; three fifths, 3 s, refused it */
#define PRESET_SCAN_DEADLINE_MS (PHD_DEFAULT_RPC_TIMEOUT_MS * 9 / 10)

extern char **environ;

/* the bytes of a URI path that stand as they are; every other is written %XX, as lilv writes a file URI */
static int uri_path_char(unsigned char c)
{
    return (c >= 'A' && c <= 'Z') || (c >= 'a' && c <= 'z') || (c >= '0' && c <= '9') || (c && strchr("-._~/:@!$&'()*+,;=", c));
}

/* an LV2 preset's file: URI with its directory resolved (a link, the worker's world narrowed to links: plugin-hostd's
 * world-w<k>), so a preset has one URI wherever its bundle is reached from: the one the user's other hosts (Zynthian's
 * cache, jalv) name it by. 0 with the URI in `out`; -1, `out` the URI as it is, for a URI that is no file:///, a
 * directory that does not resolve, or one that does not fit. */
static int lv2_uri_canonical(const char *uri, char *out, size_t size)
{
    char word[PATH_MAX], path[PATH_MAX], dir[PATH_MAX], whole[2 * PATH_MAX], *slash;
    const char *p, *frag;
    size_t n;

    snprintf(out, size, "%s", uri);
    if (strncmp(uri, "file:///", 8))
        return -1;
    frag = strchr(uri + 7, '#');
    n = frag ? (size_t)(frag - (uri + 7)) : strlen(uri + 7);
    if (n >= sizeof(word))
        return -1;
    memcpy(word, uri + 7, n);
    word[n] = '\0';
    // the path, decoded by plugin-hostd-protocol's rule: an escape not followed by two hex digits, or an escaped
    // NUL, refuses rather than keeping the '%' or the NUL
    if (phd_pin_path_decode(word, path, sizeof(path)) != 0)
        return -1;
    if (!(slash = strrchr(path, '/')) || slash == path)
        return -1;
    *slash = '\0';
    if (!realpath(path, dir) || (size_t)snprintf(whole, sizeof(whole), "%s/%s", dir, slash + 1) >= sizeof(whole))
        return -1;
    n = (size_t)snprintf(out, size, "file://");
    for (p = whole; *p && n + 4 < size; p++)
        n += (size_t)snprintf(out + n, size - n, uri_path_char((unsigned char)*p) ? "%c" : "%%%02X", (unsigned char)*p);
    if (*p || (frag && n + strlen(frag) >= size))
    {
        snprintf(out, size, "%s", uri);
        return -1;
    }
    if (frag)
        snprintf(out + n, size - n, "%s", frag);
    return 0;
}

/* the world's URI of the instance's preset that `key` names, by its resolved URI: a key of preset_get, or the URI another
 * host names a preset of the same bundle by (Zynthian's cache reaches it by its real directory, the worker by a link) */
struct lv2_preset_match
{
    const char *want;           // the key, resolved
    char found[2 * PATH_MAX + 16];
};

/** One preset of the walk (omx_clap_lv2_entry_preset_uris) judged by its resolved URI.
 * PRE: `ctx` is a struct lv2_preset_match with `want` set.
 * POST: 1, which stops the walk, with the world's URI of the preset in `found`; else 0, `found` as it was. */
static int lv2_preset_match(void *ctx, const char *plugin_uri, const char *preset_uri)
{
    struct lv2_preset_match *m = ctx;
    char canonical[sizeof(m->found)];

    OMXC_PRE(m != NULL && m->want != NULL);
    (void)plugin_uri;
    if (!preset_uri)
        return 0;
    lv2_uri_canonical(preset_uri, canonical, sizeof(canonical));
    if (strcmp(canonical, m->want))
        return 0;
    snprintf(m->found, sizeof(m->found), "%s", preset_uri);
    OMXC_POST(!strncmp(m->found, preset_uri, sizeof(m->found) - 1));
    return 1;
}

/* a listing emptied, for a second try */
static void presets_forget_listing(struct preset_listing *l)
{
    uint32_t i;

    for (i = 0; i < l->n; i++)
    {
        free(l->keys[i]);
        free(l->names[i]);
    }
    l->n = 0;
    l->failed = 0;
}

/* one preset of the plugin's file into the listing, keyed as docs/presets.md says: the URI for LV2, plugin:<key> for a
 * PLUGIN location, file:<path> for a FILE location holding one preset and file:<path>#<key> for one inside a container,
 * a space and a % written %20 and %25. A key never starts with '/': an absolute path is a preset file of ours. */
static int preset_collect(void *ctx, const struct omx_clap_preset *preset)
{
    struct preset_listing *l = ctx;
    char key[2 * PATH_MAX + 16], encoded[3 * sizeof(key)];
    uint32_t i;
    int n;

    if (preset->plugin_count > 0)
    {
        for (i = 0; i < preset->plugin_count && strcmp(preset->plugin_ids[i], l->plugin_id); i++)
            ;
        if (i == preset->plugin_count)
            return 0;
    }
    if (preset->location_kind == CLAP_PRESET_DISCOVERY_LOCATION_PLUGIN)
    {
        if (!preset->load_key || !preset->load_key[0])
            return 0;
        if (l->lv2)
        {
            // an LV2 preset's file: URI as it is wherever its bundle is reached from (lv2_uri_canonical)
            lv2_uri_canonical(preset->load_key, key, sizeof(key));
            n = (int)strlen(key);
        }
        else
            n = snprintf(key, sizeof(key), HOST_PRESET_KEY_PLUGIN "%s", preset->load_key);
    }
    else
    {
        if (!preset->location || !preset->location[0])
            return 0;
        n = preset->load_key ? snprintf(key, sizeof(key), HOST_PRESET_KEY_FILE "%s#%s", preset->location, preset->load_key)
                             : snprintf(key, sizeof(key), HOST_PRESET_KEY_FILE "%s", preset->location);
    }
    if (n < 0 || (size_t)n >= sizeof(key) || preset_key_encode(key, encoded, sizeof(encoded)) != 0)
        return 0;
    if (l->n == l->cap)
    {
        const uint32_t cap = l->cap ? 2 * l->cap : 64;
        char **keys = realloc(l->keys, cap * sizeof(*keys));

        if (keys)
            l->keys = keys;
        char **names = keys ? realloc(l->names, cap * sizeof(*names)) : NULL;

        if (!keys || !names)
        {
            l->failed = 1;
            return 1;
        }
        l->names = names;
        l->cap = cap;
    }
    l->keys[l->n] = strdup(encoded);
    l->names[l->n] = strdup(preset->name ? preset->name : "");
    if (!l->keys[l->n] || !l->names[l->n])
    {
        free(l->keys[l->n]);
        free(l->names[l->n]);
        l->failed = 1;
        return 1;
    }
    l->n++;
    return 0;
}

/* the scanner shipped beside this host (omx-clap-scan in the directory of the running binary), or OMX_CLAP_SCAN */
static int scanner_path(char *out, size_t size)
{
    const char *env = getenv("OMX_CLAP_SCAN");
    char self[PATH_MAX], *slash;
    ssize_t n;

    if (env && *env)
        return (size_t)snprintf(out, size, "%s", env) < size ? 0 : -1;
    if ((n = readlink("/proc/self/exe", self, sizeof(self) - 1)) <= 0)
        return -1;
    self[n] = '\0';
    if (!(slash = strrchr(self, '/')))
        return -1;
    *slash = '\0';
    return (size_t)snprintf(out, size, "%s/omx-clap-scan", self) < size && access(out, X_OK) == 0 ? 0 : -1;
}

/* what presets_scanned found: a listing, no scanner to run (the caller may list in process), or a scanner that ran and
 * failed (it crashed, exited non-zero, outlived PRESET_SCAN_DEADLINE_MS, wrote more than PRESET_SCAN_MAX_BYTES or no JSON):
 * the listing is refused, never made in process, where the plugin's discovery would run beside the live instance */
enum { SCAN_LISTED = 0, SCAN_ABSENT = -1, SCAN_FAILED = -2 };

/* the presets of a CLAP file listed out of process: omx-clap-scan --json <file>, each of its "presets" handed to
 * preset_collect as the library's listing hands it. A plugin's preset-discovery factory runs the plugin's own code, and
 * in process it runs beside the live instance: Surge XT 1.4 rebuilds tables its processing reads, and the instance dies
 * on the audio thread (SIGSEGV, plugin-hostd#269). The scanner gets PRESET_SCAN_DEADLINE_MS, then it is killed and
 * reaped: a worker that let it run on would be killed by plugin-hostd's rpc timeout with every instance it holds. */
static int presets_scanned(const char *path, struct preset_listing *l)
{
    char scanner[PATH_MAX], *text = NULL;
    char *const argv[] = { scanner, "--json", (char *)path, NULL };
    size_t used = 0, cap = 0;
    posix_spawn_file_actions_t fa;
    struct pj doc, *files;
    int fds[2], status = 0, ret = SCAN_FAILED, overrun = 0, timed_out = 0;
    int64_t deadline;
    pid_t pid;
    ssize_t n;
    size_t f, i, k;

    if (scanner_path(scanner, sizeof(scanner)) != 0 || pipe2(fds, O_CLOEXEC) != 0)
        return SCAN_ABSENT;
    posix_spawn_file_actions_init(&fa);
    posix_spawn_file_actions_adddup2(&fa, fds[1], STDOUT_FILENO);
    posix_spawn_file_actions_addopen(&fa, STDERR_FILENO, "/dev/null", O_WRONLY, 0);
    status = posix_spawn(&pid, scanner, &fa, NULL, argv, environ);
    posix_spawn_file_actions_destroy(&fa);
    close(fds[1]);
    if (status != 0)
    {
        close(fds[0]);
        return SCAN_ABSENT;
    }
    deadline = monotonic_ms() + PRESET_SCAN_DEADLINE_MS;
    for (;;)
    {
        struct pollfd pfd = { fds[0], POLLIN, 0 };
        int64_t left = deadline - monotonic_ms();
        int r;

        if (left <= 0)
        {
            timed_out = 1;
            break;
        }
        if ((r = poll(&pfd, 1, (int)left)) < 0 && errno == EINTR)
            continue;
        if (r <= 0)
        {
            timed_out = r == 0;
            break;
        }
        if (cap - used < 65536)
        {
            char *bigger = cap < PRESET_SCAN_MAX_BYTES ? realloc(text, cap + 262144) : NULL;

            if (!bigger)
            {
                overrun = 1;
                break;
            }
            text = bigger;
            cap += 262144;
        }
        if ((n = read(fds[0], text + used, cap - used - 1)) < 0 && errno == EINTR)
            continue;
        if (n <= 0)
            break;
        used += (size_t)n;
    }
    close(fds[0]);
    if (timed_out || overrun)
        kill(pid, SIGKILL);
    while (waitpid(pid, &status, 0) < 0 && errno == EINTR)
        ;
    if (timed_out)
        fprintf(stderr, "%s: omx-clap-scan listed no presets in %d ms: killed\n", path, PRESET_SCAN_DEADLINE_MS);
    else if (overrun)
        fprintf(stderr, "%s: omx-clap-scan wrote more than %u bytes: killed\n", path, PRESET_SCAN_MAX_BYTES);
    else if (!WIFEXITED(status) || WEXITSTATUS(status) != 0)
        fprintf(stderr, "%s: omx-clap-scan failed listing the presets (%s %d)\n", path,
                WIFSIGNALED(status) ? "signal" : "exit", WIFSIGNALED(status) ? WTERMSIG(status) : WEXITSTATUS(status));
    memset(&doc, 0, sizeof(doc));
    if (timed_out || overrun || !WIFEXITED(status) || WEXITSTATUS(status) != 0)
        ;
    else if (!text || pj_parse(text, used, &doc) != 0 || !(files = pj_get(&doc, "files")) || files->type != PJ_ARRAY)
        fprintf(stderr, "%s: omx-clap-scan's listing is no JSON of files\n", path);
    else
    {
        ret = SCAN_LISTED;
        for (f = 0; f < files->n && !l->failed; f++)
        {
            struct pj *presets = pj_get(&files->kids[f], "presets");

            for (i = 0; presets && presets->type == PJ_ARRAY && i < presets->n && !l->failed; i++)
            {
                struct pj *row = &presets->kids[i], *plugins = pj_get(row, "plugins");
                const char *kind = pj_get_str(row, "location_kind");
                struct omx_clap_preset p;

                memset(&p, 0, sizeof(p));
                p.name = pj_get_str(row, "name");
                p.provider_id = pj_get_str(row, "provider");
                p.location_kind = kind && !strcmp(kind, "plugin") ? CLAP_PRESET_DISCOVERY_LOCATION_PLUGIN
                                                                  : CLAP_PRESET_DISCOVERY_LOCATION_FILE;
                p.location = pj_get_str(row, "location");
                p.load_key = pj_get_str(row, "load_key");
                p.description = "";
                for (k = 0; plugins && plugins->type == PJ_ARRAY && k < plugins->n && p.plugin_count < OMX_CLAP_PRESET_PLUGINS; k++)
                    if (plugins->kids[k].type == PJ_STRING)
                        p.plugin_ids[p.plugin_count++] = plugins->kids[k].str;
                preset_collect(l, &p);
            }
        }
    }
    pj_free(&doc);
    free(text);
    return ret;
}

/* preset_list: the plugin's own presets, read again from its file's preset-discovery factory (a CLAP plugin) or the
 * adapter's entry (an LV2 plugin, its bundle's pset:Preset); kept for preset_get until the next preset_list. 0 for a
 * plugin that offers none. */
int effects_preset_list(int effect_id)
{
    effect_t *effect;
    struct preset_listing l;

    if (!instance_exist(effect_id))
        return ERR_INSTANCE_NON_EXISTS;
    effect = &g_effects[effect_id];
    memset(&l, 0, sizeof(l));
    l.plugin_id = effect->clap->desc->id;
    l.lv2 = effect->lv2_entry != NULL;
    if (effect->lv2_entry)
        omx_clap_host_entry_presets(effect->lv2_entry, preset_collect, &l);
    else
    {
        const int scanned = effect->clap_path ? presets_scanned(effect->clap_path, &l) : SCAN_ABSENT;

        if (scanned == SCAN_FAILED)
        {
            // a scanner that ran and failed is a refusal: never the in-process run it was there to keep out
            presets_forget_listing(&l);
            free(l.keys);
            free(l.names);
            presets_forget(effect);
            return OMX_REPLY_PLUGIN_HOSTD_NO_PRESET_LIST_RESP;
        }
        if (scanned == SCAN_ABSENT)
        {
            // no scanner beside this host, or none could be started: in process, as before it
            presets_forget_listing(&l);
            omx_clap_host_presets(effect->clap->bin, preset_collect, &l);
        }
    }
    presets_forget(effect);
    effect->presets_listed = 1;
    if (l.failed)
    {
        effect->preset_keys = l.keys;
        effect->preset_names = l.names;
        effect->presets_count = l.n;
        presets_forget(effect);
        return ERR_MEMORY_ALLOCATION;
    }
    effect->preset_keys = l.keys;
    effect->preset_names = l.names;
    effect->presets_count = l.n;
    return (int)l.n;
}

/* preset_get: "resp 0 <load_key> <name>", the name the rest of the line with a byte below 0x20 a space; -902 for an
 * index the last preset_list did not give */
int effects_preset_get(int effect_id, int index, char *reply, size_t size)
{
    const effect_t *effect;
    int n;

    if (!instance_exist(effect_id))
        return ERR_INSTANCE_NON_EXISTS;
    effect = &g_effects[effect_id];
    if (index < 0 || (uint32_t)index >= effect->presets_count)
        return ERR_INVALID_OPERATION;
    n = snprintf(reply, size, HOST_FIELDS_FMT(HOST_FIELDS_PRESET_GET), effect->preset_keys[index],
                 effect->preset_names[index]);
    if (n < 0 || (size_t)n >= size)
        return ERR_INVALID_OPERATION;
    for (char *c = reply; *c; c++)
        if ((unsigned char)*c < 0x20)
            *c = ' ';
    return SUCCESS;
}

/* what a preset load of the host library answers, as the backend's preset_load does: applied, taken and not applied
 * yet when the wait ran out (plugin-hostd-protocol's PRESET_NOT_APPLIED, never 0: omx-clap#24), or refused */
static int preset_loaded(int r)
{
    if (r == 0)
        return SUCCESS;
    return r == OMX_CLAP_HOST_NOT_APPLIED ? OMX_REPLY_PLUGIN_HOSTD_PRESET_NOT_APPLIED_RESP : ERR_HOST_INVALID_PRESET_URI;
}

/** An LV2 preset is named by its URI, as mod-host takes it, a file: URI too (a preset of the user's, or the bundle's own
 * <default-preset>): the world's URI of the preset that key resolves to, else the key as it is. The presets are matched
 * by their URIs alone (omx_clap_lv2_entry_preset_uris), so the one file read is the loaded preset's. A preset that states
 * the plugin's own bypass port sets the host's bypass, as jalv and mod-host set the port, whether or not a cycle has
 * applied the preset yet.
 * PRE: `effect` is an LV2 plugin's instance; `key` is decoded.
 * POST: what preset_loaded answers: SUCCESS, PRESET_NOT_APPLIED or ERR_HOST_INVALID_PRESET_URI. */
static int preset_load_lv2(const effect_t *effect, const char *key)
{
    const lv2_param_t *own = lv2_bypass_of(effect);
    struct lv2_preset_match m;
    char want[sizeof(m.found)];
    float bypass;
    int ret;

    OMXC_PRE(effect->lv2_entry != NULL && effect->clap != NULL && key != NULL);
    omx_clap_lv2_bypass_state(effect->clap->plugin, NAN);
    ret = preset_loaded(omx_clap_host_preset_load_key(effect->clap, CLAP_PRESET_DISCOVERY_LOCATION_PLUGIN, NULL, key));
    if (ret == ERR_HOST_INVALID_PRESET_URI)
    {
        // no preset under the key as it is written: the one whose URI it spells another way, found by a walk of them all
        memset(&m, 0, sizeof(m));
        lv2_uri_canonical(key, want, sizeof(want));
        m.want = want;
        omx_clap_lv2_entry_preset_uris(effect->lv2_entry, lv2_preset_match, &m);
        if (m.found[0] && strcmp(m.found, key) != 0)
            ret = preset_loaded(omx_clap_host_preset_load_key(effect->clap, CLAP_PRESET_DISCOVERY_LOCATION_PLUGIN, NULL,
                                                              m.found));
    }
    bypass = omx_clap_lv2_bypass_stated(effect->clap->plugin);
    if (own && ret != ERR_HOST_INVALID_PRESET_URI && !isnan(bypass))
        lv2_bypass_write(effect, own, bypass);
    OMXC_POST(ret == SUCCESS || ret == OMX_REPLY_PLUGIN_HOSTD_PRESET_NOT_APPLIED_RESP || ret == ERR_HOST_INVALID_PRESET_URI);
    return ret;
}

int effects_preset_load(int effect_id, const char *location)
{
    struct omx_clap_instance *clap;
    char key[2 * PATH_MAX + 16];
    struct stat st;
    char *mark;
    int ret;

    OMXC_PRE(location != NULL);
    if (!instance_exist(effect_id))
        return ERR_INSTANCE_NON_EXISTS;
    clap = g_effects[effect_id].clap;
    if (!clap->preset_load)
        return ERR_INVALID_OPERATION;
    if (snprintf(key, sizeof(key), "%s", location) >= (int)sizeof(key))
        return ERR_HOST_INVALID_PRESET_URI;
    preset_key_decode(key);
    param_values_load(&g_effects[effect_id]);
    // a key of preset_get: an LV2 preset's URI, else plugin:<key>, file:<path> or file:<path>#<key> (a path that exists
    // whole is a file)
    if (g_effects[effect_id].lv2_entry)
        ret = preset_load_lv2(&g_effects[effect_id], key);
    else if (!strncmp(key, HOST_PRESET_KEY_PLUGIN, strlen(HOST_PRESET_KEY_PLUGIN)))
        ret = preset_loaded(omx_clap_host_preset_load_key(clap, CLAP_PRESET_DISCOVERY_LOCATION_PLUGIN, NULL,
                                                          key + strlen(HOST_PRESET_KEY_PLUGIN)));
    else if (!strncmp(key, HOST_PRESET_KEY_FILE, strlen(HOST_PRESET_KEY_FILE)))
    {
        char *path = key + strlen(HOST_PRESET_KEY_FILE);
        const char *inner = NULL;

        if (stat(path, &st) != 0 && (mark = strrchr(path, '#')) != NULL)
        {
            *mark = '\0';
            inner = mark + 1;
        }
        ret = preset_loaded(omx_clap_host_preset_load_key(clap, CLAP_PRESET_DISCOVERY_LOCATION_FILE, path, inner));
    }
    else
        ret = preset_loaded(omx_clap_host_preset_load(clap, key));
    OMXC_POST(ret == SUCCESS || ret == OMX_REPLY_PLUGIN_HOSTD_PRESET_NOT_APPLIED_RESP || ret == ERR_HOST_INVALID_PRESET_URI);
    return ret;
}

/* a preset verb's refusal: "resp -104 <code>", the code one of plugin-hostd's preset refusals (docs/presets.md) */
static int preset_refuse(char *reply, size_t size, const char *code)
{
    snprintf(reply, size, "resp %d %s", ERR_HOST_INVALID_PRESET_URI, code);
    return ERR_HOST_INVALID_PRESET_URI;
}

static int pj_set_string(struct pj *obj, const char *key, const char *text)
{
    struct pj v;

    memset(&v, 0, sizeof(v));
    return pj_string(&v, text) != 0 || pj_set(obj, key, &v) != 0 ? -1 : 0;
}

/* the instance's plugin as a preset file names it: its id, its descriptor's version, and the fingerprint of the layout
 * it had after init (omx-layout/1:<sha256>, plugin-hostd's pin), recorded at its add: a preset belongs to the binary,
 * not to the state a patch left it in */
static int preset_identity(const effect_t *effect, const char **id, const char **version, char *fingerprint, size_t size)
{
    *id = effect->clap->desc->id;
    *version = effect->clap->desc->version ? effect->clap->desc->version : "";
    if (!effect->layout[0])
        return -1;
    snprintf(fingerprint, size, "%s:%s", PHD_PIN_LAYOUT_SCHEME, effect->layout);
    return 0;
}

/* pin_layout: the layout the instance has after init, as plugin-hostd records it in a pin that has none yet
 * ("resp 0 omx-layout/1:<sha256>"); the same fingerprint pin_expect checks and a preset file carries */
int effects_pin_layout(int effect_id, char *reply, size_t size)
{
    const char *id, *version;
    char fingerprint[sizeof(PHD_PIN_LAYOUT_SCHEME) + PHD_SHA256_HEX_LEN + 2];

    if (!instance_exist(effect_id))
        return ERR_INSTANCE_NON_EXISTS;
    if (!g_effects[effect_id].clap ||
        preset_identity(&g_effects[effect_id], &id, &version, fingerprint, sizeof(fingerprint)) != 0)
        return ERR_INVALID_OPERATION;
    snprintf(reply, size, HOST_FIELDS_FMT(HOST_FIELDS_PIN_LAYOUT), fingerprint);
    return SUCCESS;
}

/* the name param_set takes for a parameter row: an LV2 control port's symbol, else the CLAP id in decimal */
static const char *preset_symbol(const effect_t *effect, clap_id id, char *buf, size_t size)
{
    const lv2_param_t *lv2 = effect->lv2_entry ? lv2_param_by_id(effect, id) : NULL;

    if (lv2)
        return lv2->symbol;
    snprintf(buf, size, "%u", id);
    return buf;
}

int effects_bundle_add(const char *bundle)
{
    char real[PATH_MAX], manifest[PATH_MAX + 16];
    int resp = ERR_INVALID_OPERATION;

    OMXC_PRE(bundle != NULL);
    if (bundle[0] == '/' && realpath(bundle, real))
    {
        snprintf(manifest, sizeof(manifest), "%s/manifest.ttl", real);
        if (access(manifest, R_OK) == 0 && omx_clap_lv2_load_data(real) == 0)
            resp = SUCCESS;
    }
    OMXC_POST(resp == ERR_INVALID_OPERATION || bundle[0] == '/');
    return resp;
}

/** preset_save of an LV2 plugin: the preset file `file` in the bundle `bundle` (LV2's own preset format, never
 * org.openmixer.preset), and the bundle added to the adapter's world, so the preset lists and loads at once.
 * PRE: the instance is an LV2 plugin's, `bundle` is absolute, `file` and `name` are not empty.
 * POST: SUCCESS and "resp 0" in `reply`; or the refusal's code and line, and no directory that was not there before. */
static int preset_save_lv2(const effect_t *effect, const char *bundle, const char *file, const char *name, char *reply,
                           size_t size)
{
    const lv2_param_t *own = lv2_bypass_of(effect);
    int made;

    OMXC_PRE(effect->lv2_entry != NULL && bundle[0] == '/' && file[0] != '\0' && name[0] != '\0');
    made = mkdir(bundle, 0777) == 0;
    if (!made && errno != EEXIST)
        return preset_refuse(reply, size, PRESET_CODE_INVALID);
    save_settle(effect->clap, (int)(effect - g_effects), monotonic_ms() + SAVE_SETTLE_MS);
    omx_clap_lv2_bypass_state(effect->clap->plugin, own ? lv2_bypass_read(effect, own) : NAN);
    if (omx_clap_lv2_preset_save(effect->clap->plugin, bundle, file, name) != 0)
    {
        if (made)
            rmdir(bundle);      // only a bundle left empty goes
        return preset_refuse(reply, size, PRESET_CODE_LOAD_REFUSED);
    }
    if (effects_bundle_add(bundle) != SUCCESS)
        return preset_refuse(reply, size, PRESET_CODE_INVALID);
    snprintf(reply, size, "resp 0");
    OMXC_POST(memchr(reply, '\0', size) != NULL);
    return SUCCESS;
}

int effects_preset_save_in(int effect_id, const char *dir, const char *file, const char *name, char *reply, size_t size)
{
    char path[PATH_MAX];
    int n, resp;

    OMXC_PRE(dir != NULL && file != NULL && name != NULL && reply != NULL && size > 0u);
    if (!instance_exist(effect_id))
        return ERR_INSTANCE_NON_EXISTS;
    n = snprintf(path, sizeof(path), "%s/%s", dir, file);
    if (dir[0] != '/' || !file[0] || strchr(file, '/') || !name[0] || n < 0 || (size_t)n >= sizeof(path))
        resp = preset_refuse(reply, size, PRESET_CODE_INVALID);
    else if (g_effects[effect_id].lv2_entry)
        resp = preset_save_lv2(&g_effects[effect_id], dir, file, name, reply, size);
    else
        resp = effects_preset_save(effect_id, path, name, reply, size);
    OMXC_POST(resp != SUCCESS || memchr(reply, '\0', size) != NULL);
    return resp;
}

/** preset_save: a CLAP instance into an org.openmixer.preset/2 file at `path` named `name`. An existing preset file at the
 * path keeps its id, createdAt and every member this host does not write; anything else at the path is refused.
 * PRE: `reply` has room for `size` bytes, at least one.
 * POST: `reply` is a text; the file is the preset on SUCCESS, else what it was. */
int effects_preset_save(int effect_id, const char *path, const char *name, char *reply, size_t size)
{
    effect_t *effect;
    struct pj doc, plugin, params, state, row, v;
    struct omx_clap_param_row *rows = NULL;
    const char *pid, *version;
    char fingerprint[96], now[32], symbol[16];
    uint8_t *body = NULL;
    size_t body_len = 0;
    char *text = NULL;
    struct stat st;
    time_t t = time(NULL);
    struct tm tm;
    int count, i, ret;

    OMXC_PRE(reply != NULL && size > 0u);
    if (!instance_exist(effect_id))
        return ERR_INSTANCE_NON_EXISTS;
    effect = &g_effects[effect_id];
    if (!path || path[0] != '/' || !name || !name[0])
        return preset_refuse(reply, size, PRESET_CODE_INVALID);
    if (effect->lv2_entry)
    {
        char bundle[PATH_MAX], file[PATH_MAX];

        count = snprintf(bundle, sizeof(bundle), "%s.lv2", path);
        if (count < 0 || (size_t)count >= sizeof(bundle))
            return preset_refuse(reply, size, PRESET_CODE_INVALID);
        snprintf(file, sizeof(file), "%s.ttl", strrchr(path, '/') + 1);
        return preset_save_lv2(effect, bundle, file, name, reply, size);
    }
    memset(&doc, 0, sizeof(doc));
    if (stat(path, &st) == 0)
    {
        const char *format;

        if (pj_read_file(path, &doc) != 0 || doc.type != PJ_OBJECT || !(format = pj_get_str(&doc, "format")) ||
            strncmp(format, PRESET_FORMAT_PREFIX, strlen(PRESET_FORMAT_PREFIX)) != 0)
        {
            pj_free(&doc);
            return preset_refuse(reply, size, PRESET_CODE_INVALID);
        }
    }
    else
        pj_object(&doc);
    if (preset_identity(effect, &pid, &version, fingerprint, sizeof(fingerprint)) != 0)
    {
        pj_free(&doc);
        return preset_refuse(reply, size, PRESET_CODE_LOAD_REFUSED);
    }
    gmtime_r(&t, &tm);
    strftime(now, sizeof(now), "%Y-%m-%dT%H:%M:%SZ", &tm);

    ret = -1;
    memset(&plugin, 0, sizeof(plugin));
    memset(&params, 0, sizeof(params));
    memset(&state, 0, sizeof(state));
    pj_object(&plugin);
    pj_array(&params);
    if (pj_set_string(&plugin, "id", pid) || pj_set_string(&plugin, "version", version) ||
        pj_set_string(&plugin, "fingerprint", fingerprint))
        goto out;
    count = omx_clap_host_param_roster(effect->clap, &rows, NULL);
    for (i = 0; i < count; i++)
    {
        double value;

        if (clap_param_get(effect->clap, rows[i].id, &value) != SUCCESS)
            continue;
        memset(&row, 0, sizeof(row));
        memset(&v, 0, sizeof(v));
        pj_object(&row);
        if (pj_set_string(&row, "symbol", preset_symbol(effect, rows[i].id, symbol, sizeof(symbol))) ||
            pj_set_string(&row, "unit", "") || pj_number(&v, value) || pj_set(&row, "value", &v) || pj_push(&params, &row))
        {
            pj_free(&row);
            goto out;
        }
    }
    if (effect->clap->state)
    {
        char *b64;

        body = malloc(OMX_HOSTED_STAGE_STATE_MAX_BYTES);
        omx_clap_host_settle(effect->clap, QUEUE_SETTLE_US);
        if (!body || omx_clap_host_state_save_context(effect->clap, CLAP_STATE_CONTEXT_FOR_PRESET, body,
                                                      OMX_HOSTED_STAGE_STATE_MAX_BYTES, &body_len) != 0)
        {
            ret = -2;
            goto out;
        }
        if (!(b64 = preset_base64_encode(body, body_len)))
            goto out;
        pj_object(&state);
        ret = pj_set_string(&state, "encoding", PRESET_ENCODING_BASE64) ||
              pj_set_string(&state, "context", PRESET_CONTEXT_PRESET) ||
              pj_set_string(&state, "bytes", b64);
        free(b64);
        if (ret)
        {
            ret = -1;
            goto out;
        }
    }
    if (!pj_get_str(&doc, "id"))
    {
        char minted[512];

        snprintf(minted, sizeof(minted), "%s@%s", pid, now);
        if (pj_set_string(&doc, "id", minted))
            goto out;
    }
    if (!pj_get_str(&doc, "createdAt") && pj_set_string(&doc, "createdAt", now))
        goto out;
    if (pj_set_string(&doc, "format", PRESET_FORMAT_STATE) || pj_set(&doc, "plugin", &plugin) ||
        pj_set_string(&doc, "name", name) || pj_set_string(&doc, "modifiedAt", now) ||
        pj_set_string(&doc, "carries", effect->clap->state ? PRESET_CARRIES_PARAMS_STATE : PRESET_CARRIES_PARAMS) ||
        pj_set(&doc, "params", &params))
        goto out;
    if (effect->clap->state)
    {
        if (pj_set(&doc, "state", &state))
            goto out;
    }
    else
    {
        // a plugin without state writes none, and a rewrite drops the body an older save left
        struct pj none;

        memset(&none, 0, sizeof(none));
        if (pj_get(&doc, "state") && pj_set(&doc, "state", &none))
            goto out;
    }
    if (!(text = pj_write(&doc, 1)))
        goto out;
    ret = file_replace(path, text, strlen(text)) == 0 ? 0 : -3;
out:
    free(rows);
    free(body);
    free(text);
    pj_free(&plugin);
    pj_free(&params);
    pj_free(&state);
    pj_free(&doc);
    if (ret == 0)
        snprintf(reply, size, "resp 0");
    else
        preset_refuse(reply, size, ret == -2 ? PRESET_CODE_LOAD_REFUSED : PRESET_CODE_INVALID);
    OMXC_POST(memchr(reply, '\0', size) != NULL);
    return ret == 0 ? SUCCESS : ERR_HOST_INVALID_PRESET_URI;
}

/** The parameter a row of a preset file names, as param_set names one: a CLAP id in decimal, the symbol of the plugin's
 * parameter contract (what a factory preset writes) or an LV2 symbol.
 * PRE: effect, row and id not NULL; the instance is open.
 * POST: 0 with `*id` a parameter of the plugin, or -1: no symbol, no number, or no parameter of this plugin. */
static int preset_row_param(const effect_t *effect, const struct pj *row, clap_id *id)
{
    const struct pj *value;
    const lv2_param_t *lv2;
    const char *symbol;
    struct omx_clap_param_row held;
    int ret;

    OMXC_PRE(effect != NULL && row != NULL && id != NULL && effect->clap != NULL);
    symbol = pj_get_str(row, "symbol");
    value = pj_get(row, "value");
    ret = symbol && value && value->type == PJ_NUMBER && param_of(effect, symbol, id, &lv2) == 0 &&
          omx_clap_host_param_row_of(effect->clap, *id, &held) == 0 ? 0 : -1;
    OMXC_POST(ret == 0 || ret == -1);
    return ret;
}

/** The rows of a preset file this plugin has no parameter for, counted, `*first` the symbol of the first of them.
 * PRE: effect, params and first not NULL; params is an array.
 * POST: the count, at most the rows of the file. */
static uint32_t preset_rows_unknown(const effect_t *effect, const struct pj *params, const char **first)
{
    uint32_t unknown = 0;
    clap_id id;

    OMXC_PRE(effect != NULL && params != NULL && first != NULL && params->type == PJ_ARRAY);
    *first = NULL;
    for (uint32_t i = 0; i < params->n; i++)
        if (preset_row_param(effect, &params->kids[i], &id) != 0 && unknown++ == 0)
            *first = pj_get_str(&params->kids[i], "symbol");
    OMXC_POST(unknown <= params->n);
    return unknown;
}

/** preset_load of a file: an org.openmixer.preset/1 or /2 file for the instance's plugin, its state body loaded first
 * and then each parameter at its exact value. A row the plugin has no parameter for is told on stderr; a file that has
 * nothing else is refused, for it would change nothing.
 * PRE: effect, path and reply not NULL, size > 0; the instance is open.
 * POST: SUCCESS with "resp 0" in `reply`, or the error with its refusal there. */
static int preset_file_load(effect_t *effect, const char *path, char *reply, size_t size)
{
    struct pj doc, *plugin, *params, *state;
    const char *format, *carries, *pid, *version;
    char fingerprint[96];
    const char *stranger = NULL;
    int v2, ret, applied;
    uint32_t i, strangers = 0;

    OMXC_PRE(effect != NULL && path != NULL && reply != NULL && size > 0 && effect->clap != NULL);
    memset(&doc, 0, sizeof(doc));
    if (pj_read_file(path, &doc) != 0 || doc.type != PJ_OBJECT || !(format = pj_get_str(&doc, "format")))
    {
        pj_free(&doc);
        return preset_refuse(reply, size, PRESET_CODE_INVALID);
    }
    v2 = !strcmp(format, PRESET_FORMAT_STATE);
    if (!v2 && strcmp(format, PRESET_FORMAT_PARAMS))
    {
        pj_free(&doc);
        return preset_refuse(reply, size, PRESET_CODE_INVALID);
    }
    plugin = pj_get(&doc, "plugin");
    carries = pj_get_str(&doc, "carries");
    params = pj_get(&doc, "params");
    state = pj_get(&doc, "state");
    ret = preset_identity(effect, &pid, &version, fingerprint, sizeof(fingerprint));
    if (!plugin || plugin->type != PJ_OBJECT || !pj_get_str(plugin, "id") || (params && params->type != PJ_ARRAY) ||
        (v2 && (!carries || !pj_get_str(plugin, "version") || !pj_get_str(plugin, "fingerprint"))))
        ret = preset_refuse(reply, size, PRESET_CODE_INVALID);
    else if (ret != 0)
        ret = preset_refuse(reply, size, PRESET_CODE_LOAD_REFUSED);
    else if (strcmp(pj_get_str(plugin, "id"), pid) ||
             (v2 && (strcmp(pj_get_str(plugin, "version"), version) || strcmp(pj_get_str(plugin, "fingerprint"), fingerprint))))
        ret = preset_refuse(reply, size, PRESET_CODE_PLUGIN_CHANGED);
    else if (state && !effect->clap->state)
        ret = preset_refuse(reply, size, PRESET_CODE_NEEDS_STATE);
    else if (params && (strangers = preset_rows_unknown(effect, params, &stranger)) > 0 && strangers == params->n && !state)
        ret = preset_refuse(reply, size, PRESET_CODE_INVALID);
    else
        ret = SUCCESS;
    if (strangers > 0)
        fprintf(stderr, "preset %s: %u of %zu parameters are not this plugin's, the first is %s\n", path, strangers, params->n, stranger ? stranger : "without a symbol");
    if (ret == SUCCESS)
        param_values_load(effect);
    if (ret == SUCCESS && state)
    {
        const char *bytes = pj_get_str(state, "bytes");
        size_t len = 0;
        uint8_t *body = bytes ? preset_base64_decode(bytes, &len) : NULL;

        if (!body)
            ret = preset_refuse(reply, size, PRESET_CODE_INVALID);
        else if ((applied = omx_clap_host_state_load_context(effect->clap, CLAP_STATE_CONTEXT_FOR_PRESET, body, len)) != 0)
            ret = preset_refuse(reply, size, applied == OMX_CLAP_HOST_NOT_APPLIED ? PRESET_CODE_NOT_APPLIED : PRESET_CODE_LOAD_REFUSED);
        free(body);
    }
    for (i = 0; ret == SUCCESS && params && i < params->n; i++)
    {
        clap_id id;

        if (preset_row_param(effect, &params->kids[i], &id) == 0)
            clap_param_set(effect->clap, id, pj_get(&params->kids[i], "value")->num);
    }
    pj_free(&doc);
    if (ret == SUCCESS)
        snprintf(reply, size, "resp 0");
    OMXC_POST((ret == SUCCESS) == (strcmp(reply, "resp 0") == 0));
    return ret;
}

/* preset_load as the socket answers it: a file path (absolute) is a preset file, anything else a key of preset_get */
int effects_preset_load_reply(int effect_id, const char *location, char *reply, size_t size)
{
    int ret;

    if (!instance_exist(effect_id))
        return ERR_INSTANCE_NON_EXISTS;
    if (location[0] == '/')
    {
        char path[PATH_MAX];

        snprintf(path, sizeof(path), "%s", location);
        preset_key_decode(path);
        return preset_file_load(&g_effects[effect_id], path, reply, size);
    }
    // a key the plugin does not offer, or a plugin with no clap.preset-load for a key. A location in mod-host's form (a
    // preset URI, not a key of preset_get) is answered as mod-host answers it, the bare resp -104, for a CLAP plugin as
    // for an LV2 one: plugin-hostd's scenario corpus holds every worker to mod-host's replies
    ret = effects_preset_load(effect_id, location);
    if (strncmp(location, HOST_PRESET_KEY_PLUGIN, strlen(HOST_PRESET_KEY_PLUGIN)) &&
        strncmp(location, HOST_PRESET_KEY_FILE, strlen(HOST_PRESET_KEY_FILE)))
        return ret;
    if (ret == ERR_HOST_INVALID_PRESET_URI || ret == ERR_INVALID_OPERATION)
        return preset_refuse(reply, size, PRESET_CODE_NOT_OFFERED);
    if (ret == OMX_REPLY_PLUGIN_HOSTD_PRESET_NOT_APPLIED_RESP)
        return preset_refuse(reply, size, PRESET_CODE_NOT_APPLIED);
    if (ret == SUCCESS)
        snprintf(reply, size, "resp 0");
    return ret;
}

/* a state body of a shown file: its bytes become their decoded size; -1 for bytes that are no base64 */
static int preset_show_body(struct pj *body)
{
    struct pj size;
    const char *bytes;
    uint8_t *data;
    size_t len = 0;

    if (!body || body->type != PJ_OBJECT || !(bytes = pj_get_str(body, "bytes")))
        return 0;
    if (!(data = preset_base64_decode(bytes, &len)))
        return -1;
    free(data);
    memset(&size, 0, sizeof(size));
    if (pj_number(&size, (double)len) != 0 || pj_set(body, "size", &size) != 0)
        return -1;
    for (size_t i = 0; i < body->n; i++)
        if (!strcmp(body->keys[i], "bytes"))
        {
            // the member goes, the others keep their order
            free(body->keys[i]);
            pj_free(&body->kids[i]);
            memmove(&body->keys[i], &body->keys[i + 1], (body->n - i - 1) * sizeof(*body->keys));
            memmove(&body->kids[i], &body->kids[i + 1], (body->n - i - 1) * sizeof(*body->kids));
            body->n--;
            break;
        }
    return 0;
}

/* "resp 0 <json>" of a tree, malloc'd into *reply */
static int preset_show_reply(const struct pj *v, char **reply)
{
    char *text = pj_write(v, 0);
    size_t n;

    if (!text)
        return ERR_MEMORY_ALLOCATION;
    n = strlen(text) + sizeof("resp 0 ");
    if ((*reply = malloc(n)) != NULL)
        snprintf(*reply, n, HOST_FIELDS_FMT(HOST_FIELDS_PRESET_SHOW), text);
    free(text);
    return *reply ? SUCCESS : ERR_MEMORY_ALLOCATION;
}

/* preset_show of a listed preset: its name, loadKey and location as the key names them (docs/presets.md). A PLUGIN
 * location (plugin:<key>, an LV2 preset's URI, a file: one too) is "plugin" with the key; a CLAP file: key is the
 * file's file:// URI, with the key inside it for a container and null for a file of one preset. */
static int preset_show_listed(const char *encoded, const char *name, int lv2, char **reply)
{
    char key[2 * PATH_MAX + 16], loc[2 * PATH_MAX + 32];
    const char *load_key = key;
    struct pj doc, v;
    struct stat st;
    int ret = ERR_MEMORY_ALLOCATION;

    snprintf(key, sizeof(key), "%s", encoded);
    preset_key_decode(key);
    snprintf(loc, sizeof(loc), "plugin");
    if (lv2)
        ;   // an LV2 preset's key is its URI, whatever its scheme
    else if (!strncmp(key, HOST_PRESET_KEY_PLUGIN, strlen(HOST_PRESET_KEY_PLUGIN)))
        load_key = key + strlen(HOST_PRESET_KEY_PLUGIN);
    else if (!strncmp(key, HOST_PRESET_KEY_FILE, strlen(HOST_PRESET_KEY_FILE)))
    {
        char *path = key + strlen(HOST_PRESET_KEY_FILE), *mark;

        load_key = NULL;
        if (stat(path, &st) != 0 && (mark = strrchr(path, '#')) != NULL)
        {
            *mark = '\0';
            load_key = mark + 1;
        }
        snprintf(loc, sizeof(loc), "file://%s", path);
    }
    pj_object(&doc);
    memset(&v, 0, sizeof(v));
    if (pj_set_string(&doc, "name", name) == 0 && (load_key ? pj_set_string(&doc, "loadKey", load_key) == 0
                                                            : pj_set(&doc, "loadKey", &v) == 0) &&
        pj_set_string(&doc, "location", loc) == 0)
        ret = preset_show_reply(&doc, reply);
    pj_free(&doc);
    return ret;
}

int effects_preset_show(int effect_id, const char *location, char **reply)
{
    effect_t *effect;
    uint32_t i;
    int pass;

    *reply = NULL;
    if (!instance_exist(effect_id))
        return ERR_INSTANCE_NON_EXISTS;
    effect = &g_effects[effect_id];
    if (location[0] == '/')
    {
        char path[PATH_MAX];
        const char *format;
        struct pj doc, *files;
        int ret;

        snprintf(path, sizeof(path), "%s", location);
        preset_key_decode(path);
        memset(&doc, 0, sizeof(doc));
        if (pj_read_file(path, &doc) != 0 || doc.type != PJ_OBJECT || !(format = pj_get_str(&doc, "format")) ||
            (strcmp(format, PRESET_FORMAT_PARAMS) && strcmp(format, PRESET_FORMAT_STATE)) ||
            preset_show_body(pj_get(&doc, "state")) != 0)
        {
            pj_free(&doc);
            return ERR_HOST_INVALID_PRESET_URI;
        }
        files = pj_get(pj_get(&doc, "state"), "files");
        for (i = 0; files && files->type == PJ_ARRAY && i < files->n; i++)
            if (preset_show_body(&files->kids[i]) != 0)
            {
                pj_free(&doc);
                return ERR_HOST_INVALID_PRESET_URI;
            }
        ret = preset_show_reply(&doc, reply);
        pj_free(&doc);
        return ret;
    }
    // a key of the last preset_list; with none made yet, the listing is made once. A listing made is not made again for
    // a key it lacks: a CLAP plugin's runs the scanner whole, and a key no listing gave is one the plugin does not offer
    for (pass = 0;; pass++)
    {
        for (i = 0; i < effect->presets_count; i++)
            if (!strcmp(effect->preset_keys[i], location))
                return preset_show_listed(effect->preset_keys[i], effect->preset_names[i], effect->lv2_entry != NULL, reply);
        if (pass > 0 || effect->presets_listed)
            break;
        if (effects_preset_list(effect_id) < 0)
            return ERR_INVALID_OPERATION;     // the listing was refused: preset_show declares no code of preset_list's
    }
    return ERR_HOST_INVALID_PRESET_URI;
}

/** Writes each live instance's state into `dir`, made when it is not there, as the plugin has it once what the host set
 * last has reached it (save_settle, SAVE_SETTLE_MS for all of them together).
 * PRE: `dir` is not NULL.
 * POST: SUCCESS with one file for each instance that has a state, or OMX_REPLY_HOST_STATE_SAVE_FAILED_RESP; no state folder
 *       is set in the adapter. */
int effects_state_save(const char *dir)
{
    char filename[PATH_MAX];
    int i, ret, error = SUCCESS;
    int64_t until;

    OMXC_PRE(dir != NULL);
    if (access(dir, F_OK) != 0 && mkdir(dir, 0755) != 0)
        return OMX_REPLY_HOST_STATE_SAVE_FAILED_RESP;

    until = monotonic_ms() + SAVE_SETTLE_MS;
    // an LV2 plugin's file under the folder is stored relative to it: the folder moved whole keeps its files
    omx_clap_lv2_state_folder_set(dir);
    LIVE_EACH_INSTANCE(i)
    {
        if ((unsigned)i >= OMX_HOSTED_STAGE_MAX_PLUGIN_INSTANCES)
            break;     // the tool instances keep no state
        state_filename(filename, sizeof(filename), dir, i);
        save_settle(g_effects[i].clap, i, until);
        ret = clap_state_save(g_effects[i].clap, filename);
        if (ret == ERR_INVALID_OPERATION)
            unlink(filename);
        else if (ret != SUCCESS)
            error = ret;
    }
    omx_clap_lv2_state_folder_set(NULL);
    OMXC_POST(error == SUCCESS || error == OMX_REPLY_HOST_STATE_SAVE_FAILED_RESP);
    return error;
}

/** Every instance that has a file in the folder loads it; what that moved is told in the next tick.
 * PRE: dir is not NULL.
 * POST: SUCCESS, or the code of the last instance that refused its file: every other one loaded its own. */
int effects_state_load(const char *dir)
{
    char filename[PATH_MAX];
    int i, ret, error = SUCCESS;

    OMXC_PRE(dir != NULL);
    // an LV2 plugin's relative path resolves against the folder it is loaded from, now and at a later restore
    omx_clap_lv2_state_folder_set(dir);
    LIVE_EACH_INSTANCE(i)
    {
        if ((unsigned)i >= OMX_HOSTED_STAGE_MAX_PLUGIN_INSTANCES)
            break;     // the tool instances keep no state
        state_filename(filename, sizeof(filename), dir, i);
        if (access(filename, F_OK) != 0)
            continue;
        param_values_load(&g_effects[i]);
        ret = clap_state_load(g_effects[i].clap, filename);
        if (ret != SUCCESS)
        {
            // state_load answers one code for every instance: stderr names the one that refused, and its file
            fprintf(stderr, "state_load: effect_%d refused %s (%d)\n", i, filename, ret);
            error = ret;
        }
    }
    omx_clap_lv2_state_folder_set(NULL);
    OMXC_POST(error == SUCCESS || error == ERR_INVALID_OPERATION || error == ERR_HOST_CANT_LOAD_STATE);
    return error;
}

#define PORT_NAME_NOW_SIZE  512

/* whether `name` is the JACK name of one of the instance's auxiliary ports, either side (port_jack_name) */
static int aux_port_named(const effect_t *effect, const char *name)
{
    int side;

    for (side = 0; side < 2; side++)
    {
        const bool is_input = side == 0;
        const uint32_t n = is_input ? effect->aux_in_n : effect->aux_out_n;
        const uint32_t *widths = is_input ? effect->aux_in_widths : effect->aux_out_widths;
        uint32_t p, k;

        for (p = 0; p < n; p++)
            for (k = 0; k < widths[p]; k++)
            {
                char port[LAYOUT_PORT_NAME_SIZE];

                port_jack_name(effect, port, is_input, p, k);
                if (!strcmp(port, name))
                    return 1;
            }
    }
    return 0;
}

/** The name a port has in the graph now: a chain member's auxiliary port is named as it is alone (effect_<n>:aux_in_1_1,
 * or effect_<n>:<symbol> for an LV2 plugin's), which is what a controller knows and a replay repeats, and it is on the
 * head's client (aux_ports_on_head); so is any port of a member with ports of its own, unless the graph has a port of
 * the name as it stands; any other name as it is.
 * PRE: name is not NULL.
 * POST: name, or the port's name in buf. */
static const char *port_now(const char *name, char *buf, size_t size)
{
    int i;

    OMXC_PRE(name != NULL);
    LIVE_EACH_INSTANCE(i)
    {
        const effect_t *effect = &g_effects[i];
        const size_t len = strlen(effect->client_name);

        if (effect->rack_member)
        {
            if (strncmp(name, effect->client_name, len) || name[len] != ':' || jack_port_by_name(effect->jack_client, name))
                continue;
            snprintf(buf, size, "%s:%s", effect->chain->head->client_name, name);
            OMXC_POST(buf[0]);
            return buf;
        }
        if (len && client_borrowed(effect) && !strncmp(name, effect->client_name, len) && name[len] == ':'
            && aux_port_named(effect, name + len + 1))
        {
            snprintf(buf, size, "%s:%s_%s", effect->chain->head->client_name, effect->client_name, name + len + 1);
            OMXC_POST(buf[0]);
            return buf;
        }
    }
    return name;
}

int effects_connect(const char *portA, const char *portB)
{
    char a[PORT_NAME_NOW_SIZE], b[PORT_NAME_NOW_SIZE];
    jack_client_t *client = host_client();
    int ret = client ? jack_connect(client, port_now(portA, a, sizeof(a)), port_now(portB, b, sizeof(b))) : -1;

    if (ret != 0 && ret != EEXIST)
        return ERR_JACK_PORT_CONNECTION;
    return SUCCESS;
}

int effects_disconnect(const char *portA, const char *portB)
{
    char a[PORT_NAME_NOW_SIZE], b[PORT_NAME_NOW_SIZE];

    jack_client_t *client = host_client();

    if (!client || jack_disconnect(client, port_now(portA, a, sizeof(a)), port_now(portB, b, sizeof(b))) != 0)
        return ERR_JACK_PORT_DISCONNECTION;
    return SUCCESS;
}

float effects_jack_cpu_load(void)
{
    jack_client_t *client = host_client();

    return client ? jack_cpu_load(client) : 0.0f;
}

/* note_drops: the stage's note counters, read relaxed as the audio thread leaves them: every note event the block had no
 * room for, of them the releases (a note off, all notes off, a pedal let go), the sysex past the block's pool, and the
 * messages no dialect of the plugin carries */
int effects_note_drops(int effect_id, char *reply, size_t size)
{
    const struct omx_clap_stage *stage;

    if (!instance_exist(effect_id))
        return ERR_INSTANCE_NON_EXISTS;
    stage = &g_effects[effect_id].clap->stage;
    snprintf(reply, size, HOST_FIELDS_FMT(HOST_FIELDS_NOTE_DROPS),
             atomic_load_explicit(&stage->notes_dropped, memory_order_relaxed),
             atomic_load_explicit(&stage->releases_dropped, memory_order_relaxed),
             atomic_load_explicit(&stage->sysex_dropped, memory_order_relaxed),
             atomic_load_explicit(&stage->notes_unmappable, memory_order_relaxed));
    return SUCCESS;
}

/** @brief note_input: where an instance that takes notes reads them, its one note input; effects.h
 * PRE: reply is not NULL and size is not 0.
 * POST: SUCCESS and in reply "resp 0 <port>": the name of its JACK port (note_port_name: midi_in, or an LV2 plugin's own
 * symbol for it), of MIDI 1.0 bytes, or of raw UMP with --ump-input=jack; with --ump-input=alsa "resp 0
 * alsa-seq:<client>:<port>", its port on the host's sequencer client, which aconnect takes as it is; "resp 0 -" for an
 * instance that takes none. ERR_INSTANCE_NON_EXISTS, and reply as it was, for no such instance. */
int effects_note_input(int effect_id, char *reply, size_t size)
{
    char seq[48];
    const effect_t *effect;

    OMXC_PRE(reply != NULL && size > 0);
    if (!instance_exist(effect_id))
        return ERR_INSTANCE_NON_EXISTS;
    effect = &g_effects[effect_id];
    if (effect->ump_ring_buf)
        snprintf(seq, sizeof(seq), UMP_SEQ_WORD_PREFIX "%d:%d", ump_input_client(), effect->ump_port);
    snprintf(reply, size, HOST_FIELDS_FMT(HOST_FIELDS_NOTE_INPUT),
             effect->ump_ring_buf ? seq : effect->note_ring_buf ? note_port_name(effect, true) : HOST_WORD_NONE);
    OMXC_POST(reply[0] != '\0');
    return SUCCESS;
}

/* the note verbs, on the control thread: `count` MIDI messages of `size` bytes each, handed to the audio thread whole
 * or not at all, which plays them at the start of its next cycle through the same omx_clap_host_note_in midi_in feeds */
int effects_note(int effect_id, const uint8_t (*messages)[3], uint32_t count)
{
    effect_t *effect;
    uint32_t i;

    if (!instance_exist(effect_id))
        return ERR_INSTANCE_NON_EXISTS;
    effect = &g_effects[effect_id];
    if (!effect->note_ring_buf)
        return OMX_REPLY_HOST_NO_NOTE_INPUT_RESP;
    if (NOTE_RING_BYTES - omx_msgring_used(&effect->note_ring) < count * omx_msgring_record_bytes(3) + omx_msgring_record_bytes(3))
        return OMX_REPLY_HOST_NOTE_QUEUE_FULL_RESP;     // the audio thread has not drained the ring: no room, nothing queued
    for (i = 0; i < count; i++)
        omx_msgring_push(&effect->note_ring, messages[i], 3);
    return SUCCESS;
}

/* the control thread: a change of the host's transport, anchored at the frame the graph is at now */
static void transport_change(int rolling, double bpm, double bpb)
{
    jack_client_t *client = host_client();
    const uint32_t now = client ? jack_frame_time(client) : 0u;
    const double rate = client ? (double)jack_get_sample_rate(client) : 48000.0;

    g_intent = host_transport_change(&g_intent, now, rate, rolling, bpm, bpb);
    host_transport_publish(&g_transport, &g_intent);
}

/** the clock of the host's transport without a verb asking for it: false while no client of this host is open.
 * PRE: now and rate are places for the two.
 * POST: true: now is the graph's frame and rate its rate, above 0. */
static bool transport_clock(uint32_t *now, double *rate)
{
    jack_client_t *c = atomic_load_explicit(&g_carrier, memory_order_acquire);

    OMXC_PRE(now != NULL && rate != NULL);
    if (!c)
        return false;
    *now = jack_frame_time(c);
    *rate = (double)jack_get_sample_rate(c);
    OMXC_POST(*rate > 0.0);
    return true;
}

/** the idle tick's part: a transport that plays for hours keeps its position (host_transport_carry).
 * PRE: none.
 * POST: none: a move is published at once. */
static void transport_idle(void)
{
    uint32_t now;
    double rate;

    if (g_intent.rolling && transport_clock(&now, &rate) && host_transport_carry(&g_intent, now, rate))
        host_transport_publish(&g_transport, &g_intent);
}

static int bpm_valid(double bpm)
{
    return bpm >= HOST_TRANSPORT_BPM_MIN && bpm <= HOST_TRANSPORT_BPM_MAX;
}

static int bpb_valid(double bpb)
{
    return bpb >= HOST_TRANSPORT_BPB_MIN && bpb <= HOST_TRANSPORT_BPB_MAX;
}

int effects_set_bpm(double bpm)
{
    if (!bpm_valid(bpm))
        return ERR_JACK_VALUE_OUT_OF_RANGE;
    transport_change(g_intent.rolling, bpm, 0.0);
    return SUCCESS;
}

int effects_set_bpb(double bpb)
{
    if (!bpb_valid(bpb))
        return ERR_JACK_VALUE_OUT_OF_RANGE;
    transport_change(g_intent.rolling, 0.0, bpb);
    return SUCCESS;
}

int effects_transport(int rolling, double bpb, double bpm)
{
    if (!bpm_valid(bpm) || !bpb_valid(bpb))
        return ERR_JACK_VALUE_OUT_OF_RANGE;
    transport_change(rolling != 0, bpm, bpb);
    return SUCCESS;
}

/* "none" is the host's own transport (or the JACK one with -t); Ableton Link and MIDI clock it has neither of */
int effects_transport_sync(const char *mode)
{
    if (!mode || !strcmp(mode, "link") || !strcmp(mode, "midi"))
        return ERR_INVALID_OPERATION;
    return SUCCESS;
}

void effects_set_ump_input(int mode)
{
    g_ump_input = mode;
}

void effects_follow_jack_transport(int on)
{
    g_follow_jack = on != 0;
}

void effects_set_lane_channels(uint32_t channels)
{
    g_lane_channels = channels == 1 ? 1 : 2;
}

int effects_idle_hold_word(const char *word, int32_t *target_us)
{
    char *end;
    long value;

    if (!word || !*word)
        return 0;
    if (strcmp(word, "off") == 0)
    {
        *target_us = OMX_CLAP_IDLE_HOLD_OFF;
        return 1;
    }
    if (!isdigit((unsigned char)word[0]))
        return 0;
    value = strtol(word, &end, 10);
    if (*end != '\0' || value < 0 || value > INT32_MAX)
        return 0;
    *target_us = (int32_t)value;
    return 1;
}

void effects_set_idle_hold(int32_t target_us)
{
    g_idle_hold = target_us;
}

int effects_idle_hold_set(const char *word)
{
    int32_t target;

    if (!effects_idle_hold_word(word, &target) || omx_clap_host_idle_hold_set(target) != 0)
        return ERR_INVALID_OPERATION;
    idle_hold_say_once();
    return SUCCESS;
}

int effects_idle_hold(char *reply, size_t size)
{
    struct omx_clap_idle_hold hold;
    char target[16], held[16], aggregate[16];

    omx_clap_host_idle_hold(&hold);
    if (hold.aggregate_us < 0)
        snprintf(aggregate, sizeof(aggregate), "%s", HOST_WORD_NONE);
    else
        snprintf(aggregate, sizeof(aggregate), "%d", hold.aggregate_us);
    snprintf(reply, size, HOST_FIELDS_FMT(HOST_FIELDS_IDLE_HOLD),
             idle_hold_word_of(hold.target_us, target, sizeof(target)),
             idle_hold_word_of(hold.held_us, held, sizeof(held)), aggregate, hold.active,
             hold.code[0] ? hold.code : HOST_WORD_NONE);
    return SUCCESS;
}

/* note_out_drops: the plugin's note output counters, read relaxed as the audio thread leaves them: the events the
 * library's ring had no room for, those with no MIDI form, and the messages midi_out had no room for */
int effects_note_out_drops(int effect_id, char *reply, size_t size)
{
    const effect_t *effect;

    if (!instance_exist(effect_id))
        return ERR_INSTANCE_NON_EXISTS;
    effect = &g_effects[effect_id];
    snprintf(reply, size, HOST_FIELDS_FMT(HOST_FIELDS_NOTE_OUT_DROPS),
             effect->clap->note_out ? atomic_load_explicit(&effect->clap->note_out->dropped, memory_order_relaxed) : 0u,
             effect->clap->note_out ? atomic_load_explicit(&effect->clap->note_out->unmapped, memory_order_relaxed) : 0u,
             atomic_load_explicit(&effect->midi_out_full, memory_order_relaxed));
    return SUCCESS;
}

// a plugin that returned with a callee-saved register changed (include/omx-clap/abi_guard.h), said once on the feedback port and on
// stderr from this thread: the audio thread only recorded it. An LV2 plugin's record is the adapter's, whose guard put
// the registers back inside the shim before the core's guard could see them
static void abi_clobber_notify(effect_t *effect)
{
    struct omx_abi_clobber c;
    char names[160] = "", line[256];
    size_t at = 0;
    unsigned bit;

    if (effect->abi_said)
        return;
    if (!omx_clap_host_abi_clobber(effect->clap, &c) && !(effect->lv2_entry && omx_clap_lv2_abi_clobber(effect->clap->plugin, &c)))
        return;
    effect->abi_said = 1;
    for (bit = 0; omx_abi_reg_name(bit); bit++)
        if (c.mask & (1u << bit))
            at += (size_t)snprintf(names + at, at < sizeof(names) ? sizeof(names) - at : 0, "%s%s", at ? "," : "",
                                   omx_abi_reg_name(bit));
    fprintf(stderr, "effect_%d: the plugin returned from %s with %s changed (block %llu): put back; it runs only in a worker "
            "of its own\n", effect->instance, c.call, names, (unsigned long long)c.block);
    snprintf(line, sizeof(line), HOST_EVENT_ABI_CLOBBER_FMT, effect->instance, c.mask, names, c.call, (unsigned long long)c.block);
    socket_send_feedback(line);
}

/** Whether more of the instance's presets are made ahead of a load.
 * PRE: effect is not NULL.
 * POST: 0 or 1; 0 for a plugin that is not LV2. */
static int presets_left(const effect_t *effect)
{
    int left;

    OMXC_PRE(effect != NULL);
    left = effect->clap && effect->lv2_entry && effect->presets_ready < PRESETS_READY_MAX;
    OMXC_POST(!left || effect->clap->plugin != NULL);
    return left;
}

/** How long the presets made ahead of a load still wait for the commands to pause.
 * PRE: none.
 * POST: the milliseconds, 0 when none came for PRESETS_READY_AFTER_MS. */
static int presets_wait_ms(void)
{
    const uint64_t rest = g_command_ms + PRESETS_READY_AFTER_MS, now = now_ms();
    const int wait = now < rest ? (int)(rest - now) : 0;

    OMXC_POST(wait >= 0 && wait <= (int)PRESETS_READY_AFTER_MS);
    return wait;
}

/** One LV2 preset made ahead of its first load, which costs that load half a millisecond: a tick makes one, so a command
 * waits for one at most, and every plugin's first comes before any plugin's second.
 * PRE: none.
 * POST: no preset is made while commands come, and none once each instance has had its PRESETS_READY_MAX. */
static void presets_idle(void)
{
    effect_t *next = NULL;
    int i;

    if (presets_wait_ms() > 0)
        return;
    LIVE_EACH_INSTANCE(i)
        if (presets_left(&g_effects[i]) && (!next || g_effects[i].presets_ready < next->presets_ready))
            next = &g_effects[i];
    if (next)
        next->presets_ready = omx_clap_lv2_preset_ready(next->clap->plugin) ? next->presets_ready + 1u : PRESETS_READY_MAX;
    OMXC_POST(!next || next->presets_ready <= PRESETS_READY_MAX);
}

/** control thread, the socket loop's idle call: the wake taken, then every instance's tick (effects.h).
 * PRE: none.
 * POST: g_idle_ticks is one more. */
void effects_idle(void)
{
    const uint32_t ticks = g_idle_ticks;
    int i;

    waited();
    // the wake that ran this tick is taken first: work made from here on wakes the loop again (docs/control-loop.md)
    omx_clap_host_wake_take();
    g_idle_ticks++;
    if (g_opening.chain && !atomic_load(&g_opening.done))
        return;     // the end of the open wakes the loop for this tick
    rack_opening_settle();
    kept_check();
    carrier_idle();
    // a member's block size its head's callback left to this thread is recorded before the member's tick reads it
    chain_members_reconcile();
    // the links of the chains whose members have ports of their own, as they are now
    racks_tick();
    // the live instances, the tool ids among them: a slot walk of all 10000 cost 2.5 % of the worker's CPU idle
    LIVE_EACH_INSTANCE(i)
    {
        effect_t *effect = &g_effects[i];

        clap_idle(effect);
        ports_relayout(effect);
        // a thread JACK named while the restart, the resize or the relayout held the role is set as soon as it is let go
        chain_members_reconcile();
        if (omx_clap_host_remote_controls_changed(effect->clap))
        {
            char line[64];

            snprintf(line, sizeof(line), HOST_EVENT_REMOTE_PAGES_CHANGED_FMT, effect->instance);
            socket_send_feedback(line);
        }
        if (omx_clap_host_latency(effect->clap) != effect->latency_published)
            publish_latency(effect, false);
        param_events_notify(effect);
        param_values_notify(effect);
        outputs_notify(effect);
        abi_clobber_notify(effect);
        pool_late_seen(effect);
    }
    xruns_feedback();
    window_idle();
    transport_idle();
    presets_idle();
    OMXC_POST(g_idle_ticks == ticks + 1u);
}

/** The deadline of one instance: its plugin's earliest timer; now for a relayout a busy gate left to retry, or writes
 * the cycles have not taken (queued_writes_tick), or the values a load just moved, or the presets still to be made ahead
 * once the commands pause; one host read period while one of
 * its outputs is monitored, or while a load may still be landing (LOAD_LOOK_MS).
 * PRE: effect is not NULL.
 * POST: the milliseconds, -1 for no deadline. */
static int instance_due_ms(const effect_t *effect)
{
    const struct omx_clap_instance *clap;
    int due;

    OMXC_PRE(effect != NULL);
    clap = effect->clap;
    due = omx_clap_host_next_due_ms(clap);
    if (!clap)
        return -1;
    if (effect->relayout_pending)
        due = due_min(due, METER_READ_INTERVAL_MS);
    if (clap->active && omx_clap_queue_pending(&clap->stage.queue) > 0)
        due = due_min(due, QUEUE_SETTLE_US / 1000);
    if (effect->load_look == LOAD_LOOK_NOW)
        return 0;
    if (presets_left(effect))
        due = due_min(due, presets_wait_ms());
    if (effect->load_look == LOAD_LOOK_AGAIN && monotonic_ms() < effect->load_until)
        due = due_min(due, METER_READ_INTERVAL_MS);
    for (uint32_t k = 0; k < effect->outputs_count; k++)
        if (effect->outputs[k].monitored)
        {
            due = due_min(due, METER_READ_INTERVAL_MS);
            break;
        }
    OMXC_POST(due >= -1);
    return due;
}

/** effects.h: a command was just answered.
 * PRE: none.
 * POST: the ticks count from now. */
void effects_command_answered(void)
{
    g_command_ms = now_ms();
    OMXC_POST(g_command_ms > 0);
}

int effects_next_due_ms(void)
{
    const jack_client_t *c = atomic_load_explicit(&g_carrier, memory_order_acquire);
    uint64_t now = now_ms();
    uint32_t frame;
    double rate;
    int64_t xrun;
    int due = -1, i;

    if (g_opening.chain)
        return -1;  // the end of the open wakes the loop, and the tick then does what is due
    // the global client's open after GLOBAL_AFTER_MS with no instance, or its retire once an instance client carries
    if (!c && !g_jack_global_client)
        due = global_open_wait_ms(now);
    else if (g_global_retire && g_jack_global_client && c && c != g_jack_global_client)
        due = 0;
    // a count the one-a-second limit holds back
    xrun = xrun_report_wait_ms(&g_xruns, now);
    if (xrun >= 0)
        due = due_min(due, xrun > INT_MAX ? INT_MAX : (int)xrun);
    LIVE_EACH_INSTANCE(i)
        due = due_min(due, instance_due_ms(&g_effects[i]));
    if (window_open())
        due = due_min(due, METER_READ_INTERVAL_MS);
    // the links of a chain whose members have ports of their own, read once the last is taken
    for (i = 0; i < CHAINS_MAX; i++)
        if (g_chains[i].member_ports)
            due = due_min(due, rack_due_ms(&g_chains[i]));
    // the anchor of a transport that plays, moved on every few hours
    if (g_intent.rolling && transport_clock(&frame, &rate))
        due = due_min(due, host_transport_carry_wait_ms(&g_intent, frame, rate));
    OMXC_POST(due >= -1);
    return due;
}

void effects_show_ui_at_add(int on)
{
    g_show_ui = on;
}

int effects_thread_pool_word(const char *word, int *mode)
{
    if (!strcmp(word, "qualified"))
        *mode = EFFECTS_THREAD_POOL_QUALIFIED;
    else if (!strcmp(word, "off"))
        *mode = EFFECTS_THREAD_POOL_OFF;
    else if (!strcmp(word, "on"))
        *mode = EFFECTS_THREAD_POOL_ON;
    else
        return 0;
    return 1;
}

void effects_set_thread_pool(int mode)
{
    g_thread_pool = mode;
}

int effects_show_ui(int effect_id, const char **code)
{
    *code = NULL;
    if (!instance_exist(effect_id))
        return ERR_INSTANCE_NON_EXISTS;
    if (window_show(g_effects[effect_id].clap, g_effects[effect_id].clap->desc->name, code) != 0)
        return ERR_EXTERNAL_UI_UNAVAILABLE;
    return SUCCESS;
}

int effects_hide_ui(int effect_id)
{
    if (!instance_exist(effect_id))
        return ERR_INSTANCE_NON_EXISTS;
    return window_hide(g_effects[effect_id].clap) == 0 ? SUCCESS : ERR_EXTERNAL_UI_UNAVAILABLE;
}

/** @brief the CLAP flag of a strip kind, in the order of HOST_TRACK_KINDS; 0 for an input channel
 * PRE: kind is a word of HOST_TRACK_KINDS, or NULL.
 * POST: 0 for NULL only.
 */
static uint64_t track_kind_flag(const char *kind)
{
    static const uint64_t flags[OMX_HOST_TRACK_KINDS_COUNT] = {
        CLAP_TRACK_INFO_IS_FOR_BUS, CLAP_TRACK_INFO_IS_FOR_RETURN_TRACK, CLAP_TRACK_INFO_IS_FOR_MASTER,
    };
    const int n = phd_track_kind(kind);

    _Static_assert(OMX_HOST_TRACK_KINDS_COUNT == 3, "a CLAP flag for each word of HOST_TRACK_KINDS");
    OMXC_PRE(n >= 0);
    OMXC_POST(!kind == (n == 0));
    return n > 0 ? flags[n - 1] : 0;
}

/* track_info: the words already checked against the grammar (phd_track_info_valid) */
int effects_track_info(int effect_id, const char *name, const char *color, const char *kind)
{
    clap_color_t rgb;
    unsigned long value;

    if (!instance_exist(effect_id))
        return ERR_INSTANCE_NON_EXISTS;
    if (strcmp(color, HOST_WORD_NONE) != 0)
    {
        value = strtoul(color + 1, NULL, 16);
        rgb.alpha = 255;
        rgb.red = (uint8_t)(value >> 16);
        rgb.green = (uint8_t)(value >> 8);
        rgb.blue = (uint8_t)value;
    }
    if (omx_clap_host_track_info_set(g_effects[effect_id].clap, name,
                                     strcmp(color, HOST_WORD_NONE) ? &rgb : NULL, track_kind_flag(kind)) != 0)
        return ERR_INVALID_OPERATION;
    return SUCCESS;
}

/* remote_pages: the plugin's page count from clap.remote-controls; without that extension the pages made of its
 * clap.params (omx_clap_host_standard_pages), never the two together; an LV2 plugin through the adapter keeps 0 */
int effects_remote_pages(int effect_id)
{
    struct omx_clap_instance *clap;

    if (!instance_exist(effect_id))
        return ERR_INSTANCE_NON_EXISTS;
    clap = g_effects[effect_id].clap;
    if (clap->remote_controls)
        return (int)OMX_ABI_CALL(OMX_ABI_GUARD_OF(clap), "remote_controls.count", clap->remote_controls->count, clap->plugin);
    return g_effects[effect_id].lv2_entry ? 0 : (int)omx_clap_host_standard_pages(clap);
}

/** @brief a name a plugin reports as the protocol's quoted word (phd_word_quoted): a byte below 0x20 a space, cut at the
 * last whole UTF-8 character within HOST_STRING_MAX bytes
 * PRE: out has room for a name of HOST_STRING_MAX bytes, every one escaped; name is not NULL.
 * POST: out is one quoted word, whole.
 */
static void quoted(char *out, size_t size, const char *name)
{
    char clean[HOST_STRING_MAX + 1];
    size_t n = 0, need;

    OMXC_PRE(out != NULL && size >= 2 * HOST_STRING_MAX + 3 && name != NULL);
    for (; name[n] && n < HOST_STRING_MAX; n++)
        clean[n] = (unsigned char)name[n] < 0x20 ? ' ' : name[n];
    if (name[n])
        while (n > 0 && ((unsigned char)name[n] & 0xc0) == 0x80)
            n--;
    clean[n] = '\0';
    need = phd_word_quoted(out, size, clean);
    OMXC_POST(need < size);
}

/* the property of `symbol` into `info`: 0, or OMX_REPLY_HOST_PROPERTY_SYMBOL_INVALID_RESP */
static int property_of(struct omx_clap_instance *clap, const char *symbol, omx_clap_property_info_t *info)
{
    const uint32_t n = omx_clap_host_property_count(clap);

    for (uint32_t i = 0; i < n; i++)
        if (omx_clap_host_property_info(clap, i, info) == 0 && strcmp(info->symbol, symbol) == 0)
            return 0;
    return OMX_REPLY_HOST_PROPERTY_SYMBOL_INVALID_RESP;
}

int effects_property_list(int effect_id)
{
    if (!instance_exist(effect_id))
        return ERR_INSTANCE_NON_EXISTS;
    return (int)omx_clap_host_property_count(g_effects[effect_id].clap);
}

/** @brief property_info: the reply of a property by its place; effects.h
 * PRE: reply is not NULL and size is not 0.
 * POST: SUCCESS with reply written, or the refusal's number.
 */
int effects_property_info(int effect_id, int index, char *reply, size_t size)
{
    omx_clap_property_info_t info;
    char name[2 * HOST_STRING_MAX + 3];
    const uint32_t rw = OMX_CLAP_PROPERTY_IS_WRITABLE | OMX_CLAP_PROPERTY_IS_READABLE;

    OMXC_PRE(reply != NULL && size > 0);
    if (!instance_exist(effect_id))
        return ERR_INSTANCE_NON_EXISTS;
    if (index < 0 || omx_clap_host_property_info(g_effects[effect_id].clap, (uint32_t)index, &info) != 0)
        return OMX_REPLY_HOST_PROPERTY_SYMBOL_INVALID_RESP;
    info.name[sizeof(info.name) - 1] = '\0';
    quoted(name, sizeof(name), info.name);
    snprintf(reply, size, HOST_FIELDS_FMT(HOST_FIELDS_PROPERTY_INFO), info.symbol,
             info.kind == OMX_CLAP_PROPERTY_PATH ? "path" : "string",
             (info.flags & rw) == rw ? "rw" : (info.flags & OMX_CLAP_PROPERTY_IS_WRITABLE) ? "w" : "r", name);
    OMXC_POST(reply[0] != '\0');
    return SUCCESS;
}

/** @brief property_get: a property's value as one quoted word, whole or refused; effects.h
 * PRE: symbol and reply are not NULL.
 * POST: SUCCESS with the whole word in reply, or the refusal's number.
 */
int effects_property_get(int effect_id, const char *symbol, char *reply, size_t size)
{
    struct omx_clap_instance *clap;
    omx_clap_property_info_t info;
    char value[OMX_CLAP_PROPERTY_VALUE_MAX];
    char word[2 * OMX_CLAP_PROPERTY_VALUE_MAX + 3];
    int32_t len;
    int rc, used;

    OMXC_PRE(symbol != NULL && reply != NULL);
    if (!instance_exist(effect_id))
        return ERR_INSTANCE_NON_EXISTS;
    clap = g_effects[effect_id].clap;
    if ((rc = property_of(clap, symbol, &info)) != 0)
        return rc;
    if (!(info.flags & OMX_CLAP_PROPERTY_IS_READABLE))
        return OMX_REPLY_HOST_PROPERTY_ACCESS_RESP;
    len = omx_clap_host_property_get(clap, info.id, value, sizeof(value));
    if (len < 0)
        return OMX_REPLY_HOST_PROPERTY_ACCESS_RESP;
    if ((size_t)len >= sizeof(value))
        return OMX_REPLY_HOST_PROPERTY_VALUE_INVALID_RESP;
    // the reply is one line of the protocol: a value whose escaped word does not fit beside "resp 0 " is answered as too
    // large
    if (sizeof("resp 0 ") - 1 + phd_word_quoted(word, sizeof(word), value) >= size)
        return OMX_REPLY_HOST_PROPERTY_VALUE_INVALID_RESP;
    used = snprintf(reply, size, HOST_FIELDS_FMT(HOST_FIELDS_PROPERTY_GET), word);
    OMXC_POST(used > 0 && (size_t)used < size);
    return SUCCESS;
}

/** @brief property_set: a value the property takes, sent to the plugin; effects.h
 * PRE: symbol and value are not NULL.
 * POST: SUCCESS only for UTF-8 that fits OMX_CLAP_PROPERTY_VALUE_MAX.
 */
int effects_property_set(int effect_id, const char *symbol, const char *value)
{
    struct omx_clap_instance *clap;
    omx_clap_property_info_t info;
    char why[OMX_CLAP_WHY_MAX];
    int rc;

    OMXC_PRE(symbol != NULL && value != NULL);
    if (!instance_exist(effect_id))
        return ERR_INSTANCE_NON_EXISTS;
    clap = g_effects[effect_id].clap;
    if ((rc = property_of(clap, symbol, &info)) != 0)
        return rc;
    if (!(info.flags & OMX_CLAP_PROPERTY_IS_WRITABLE))
        return OMX_REPLY_HOST_PROPERTY_ACCESS_RESP;
    if (strlen(value) + 1u > OMX_CLAP_PROPERTY_VALUE_MAX || !phd_utf8_valid(value) || (info.kind == OMX_CLAP_PROPERTY_PATH && value[0] != '/'))
        return OMX_REPLY_HOST_PROPERTY_VALUE_INVALID_RESP;
    // past its checks a set fails only on the instance's ring: full, answered so the line may be sent again
    if (omx_clap_host_property_set(clap, info.id, value, why) != 0)
        return OMX_REPLY_HOST_PROPERTY_QUEUE_FULL_RESP;
    OMXC_POST(strlen(value) < OMX_CLAP_PROPERTY_VALUE_MAX);
    return SUCCESS;
}

/* remote_page_get: the page's reply into `reply`; a slot is the id param_set takes, HOST_WORD_NONE for an empty one,
 * an id params does not list, and an id param_set would refuse */
int effects_remote_page_get(int effect_id, int page, char *reply, size_t size)
{
    struct omx_clap_instance *clap;
    clap_remote_controls_page_t info;
    char section[2 * HOST_STRING_MAX + 3], name[2 * HOST_STRING_MAX + 3];
    size_t used;
    int i;

    if (!instance_exist(effect_id))
        return ERR_INSTANCE_NON_EXISTS;
    clap = g_effects[effect_id].clap;
    memset(&info, 0, sizeof(info));
    if (page < 0)
        return ERR_INVALID_OPERATION;
    if (clap->remote_controls)
    {
        if ((uint32_t)page >= OMX_ABI_CALL(OMX_ABI_GUARD_OF(clap), "remote_controls.count", clap->remote_controls->count, clap->plugin) ||
            !OMX_ABI_CALL(OMX_ABI_GUARD_OF(clap), "remote_controls.get", clap->remote_controls->get, clap->plugin, (uint32_t)page, &info))
            return ERR_INVALID_OPERATION;
    }
    else if (g_effects[effect_id].lv2_entry || omx_clap_host_standard_page(clap, (uint32_t)page, &info) != 0)
        return ERR_INVALID_OPERATION;
    info.section_name[sizeof(info.section_name) - 1] = '\0';
    info.page_name[sizeof(info.page_name) - 1] = '\0';
    quoted(section, sizeof(section), info.section_name);
    quoted(name, sizeof(name), info.page_name);
    used = snprintf(reply, size, "resp 0 %u %s %s", info.page_id, section, name);
    for (i = 0; i < HOST_REMOTE_PAGE_SLOTS && used < size; i++)
    {
        const clap_id id = info.param_ids[i];

        if (id == CLAP_INVALID_ID || !omx_clap_host_param_is_row(clap, id))
            used += snprintf(reply + used, size - used, " %s", HOST_WORD_NONE);
        else
            used += snprintf(reply + used, size - used, " %u", id);
    }
    return used < size ? SUCCESS : ERR_INVALID_OPERATION;
}

/** param_info: -103 for what is not a parameter param_set takes; -511 for a parameter of a plugin whose
 * org.openmixer.param-contract/1 broke a rule (the controller falls back to qualification); else the unit, the scale
 * and the step the contract gives, the range and the default clap.params gives, and the contract's symbol. A plugin
 * with no contract at all is described by clap.params alone (omx_clap_host_param_described), never by a mixture.
 * PRE: `symbol` and `reply` are not NULL, `size` is more than 0.
 * POST: SUCCESS with the whole answer in `reply`, or the error. */
int effects_param_info(int effect_id, const char *symbol, char *reply, size_t size)
{
    struct omx_clap_param_row row;
    struct omx_clap_param_meaning m;
    char min[32], max[32], def[32], step[32];
    const lv2_param_t *lv2;
    clap_id id;
    int used, ok;

    OMXC_PRE(symbol != NULL && reply != NULL && size > 0);
    if (!instance_exist(effect_id))
        return ERR_INSTANCE_NON_EXISTS;
    if (param_of(&g_effects[effect_id], symbol, &id, &lv2) != 0 || omx_clap_host_param_row_of(g_effects[effect_id].clap, id, &row) != 0)
        return ERR_HOST_INVALID_PARAM_SYMBOL;
    if (omx_clap_host_param_described(g_effects[effect_id].clap, id, &m) < 0
        || omx_clap_param_number(m.min, min, sizeof(min)) < 0 || omx_clap_param_number(m.max, max, sizeof(max)) < 0
        || omx_clap_param_number(m.def, def, sizeof(def)) < 0 || omx_clap_param_number(m.step, step, sizeof(step)) < 0)
        return OMX_REPLY_HOST_NO_PARAM_CONTRACT_RESP;
    used = snprintf(reply, size, "resp 0 %s %s %s %s %s %s %s", omx_clap_param_unit_id(m.unit),
                    omx_clap_param_scale_name(m.scale), min, max, def, step, m.symbol);
    ok = used > 0 && (size_t)used < size;
    OMXC_POST(!ok || reply[used] == '\0');
    return ok ? SUCCESS : ERR_INVALID_OPERATION;
}

/* one registered port as audio_ports prints it (layout_port_text's record): its width the registered one, its kind,
 * layout and name the description's port at that place when it has that width, unknown and nameless when it does not
 * (a description read again after add that the instance passes dry with) */
static void audio_port_record(FILE *out, const effect_t *effect, bool is_input, uint32_t aux, uint32_t channels)
{
    static const char *const kinds[] = { "unknown", "mono", "stereo", "surround", "ambisonic" };
    static const char *const normalizations[] = { "maxn", "sn3d", "n3d", "sn2d", "n2d" };
    const struct omx_clap_instance *clap = effect->clap;
    const struct omx_clap_port *port = aux == LAYOUT_PORT_MAIN ? (is_input ? &clap->main_in : &clap->main_out)
                                     : aux < (is_input ? clap->aux_inputs : clap->aux_outputs) ? (is_input ? &clap->aux_in[aux] : &clap->aux_out[aux])
                                     : NULL;
    const char *symbols[OMX_HOSTED_STAGE_PORT_CHANNELS];
    struct layout_port_text t;
    uint32_t k;

    if (port && port->channels != channels)
        port = NULL;
    memset(&t, 0, sizeof(t));
    // the names the ports were registered under (port_jack_name): an LV2 plugin's symbols, all of a port's or none
    for (k = 0; k < channels && k < OMX_HOSTED_STAGE_PORT_CHANNELS && (symbols[k] = port_symbol(effect, is_input, aux, k)); k++)
        ;
    if (channels && k == channels)
        t.symbols = symbols;
    t.is_input = is_input;
    t.aux = aux;
    t.channels = channels;
    t.kind = port && port->kind < sizeof(kinds) / sizeof(kinds[0]) ? kinds[port->kind] : kinds[0];
    t.name = port ? port->name : "";
    t.jack = true;
    if (port && port->kind == OMX_CLAP_PORT_SURROUND)
    {
        t.map = port->map;
        t.map_n = port->channels;
    }
    else if (port && port->kind == OMX_CLAP_PORT_AMBISONIC)
    {
        t.ordering = port->ambisonic_ordering == CLAP_AMBISONIC_ORDERING_FUMA ? "fuma" : "acn";
        t.normalization = port->ambisonic_normalization < sizeof(normalizations) / sizeof(normalizations[0])
                          ? normalizations[port->ambisonic_normalization] : "sn3d";
        t.assumed = port->ambisonic_assumed != 0;     // the description's: the configuration is the host's assumption
    }
    fputc(' ', out);
    layout_port_text(out, &t, 1);
}

int effects_audio_ports(int effect_id, char **reply)
{
    const effect_t *effect;
    size_t size = 0;
    FILE *out;
    uint32_t p;
    int dry;

    if (!instance_exist(effect_id))
        return ERR_INSTANCE_NON_EXISTS;
    effect = &g_effects[effect_id];
    *reply = NULL;
    out = open_memstream(reply, &size);
    if (!out)
        return ERR_MEMORY_ALLOCATION;
    // the ports registered at add, inputs first and each side's main port first; dry while the instance is not run
    // an active instance whose auxiliary blocks are shorter than the JACK cycle passes every cycle dry too (process);
    // both are written under g_reactivate by the buffer-size callback and the relayout, and read under it here. The
    // registered ports never move after add.
    pthread_mutex_lock(&g_reactivate);
    dry = !__atomic_load_n(&effect->clap->active, __ATOMIC_ACQUIRE) || ((effect->aux_in_count || effect->aux_out_count)
                                    && effect->aux_frames < jack_get_buffer_size(effect->jack_client));
    pthread_mutex_unlock(&g_reactivate);
    fputs(dry ? "resp 0 dry" : "resp 0", out);
    if (effect->in_ports)
        audio_port_record(out, effect, true, LAYOUT_PORT_MAIN, effect->in_ports);
    for (p = 0; p < effect->aux_in_n; p++)
        audio_port_record(out, effect, true, p, effect->aux_in_widths[p]);
    if (effect->out_ports)
        audio_port_record(out, effect, false, LAYOUT_PORT_MAIN, effect->out_ports);
    for (p = 0; p < effect->aux_out_n; p++)
        audio_port_record(out, effect, false, p, effect->aux_out_widths[p]);
    if (fclose(out) != 0 || !*reply)
    {
        free(*reply);
        *reply = NULL;
        return ERR_MEMORY_ALLOCATION;
    }
    return SUCCESS;
}

/* the rate the instance runs at, for the curve verbs (effects.h) */
int effects_sample_rate(int effect_id, double *rate)
{
    if (!instance_exist(effect_id))
        return ERR_INSTANCE_NON_EXISTS;
    *rate = atomic_load_explicit(&g_effects[effect_id].rate, memory_order_relaxed);
    return SUCCESS;
}

/* monitor_output: 0 once `symbol` is monitored, its first value going out with the next idle call */
int effects_monitor_output(int effect_id, const char *symbol)
{
    effect_t *effect;
    uint32_t i;

    if (!instance_exist(effect_id))
        return ERR_INSTANCE_NON_EXISTS;
    effect = &g_effects[effect_id];
    for (i = 0; i < effect->outputs_count; i++)
    {
        output_t *output = &effect->outputs[i];

        if (strcmp(output->symbol, symbol) != 0)
            continue;
        // set again on a connection that is still open it changes nothing; set on a new one it starts again
        if (!output->monitored || !meter_conn_alive(&output->tap.owner))
        {
            output->monitored = 1;
            output->notified = 0;
            meter_tap_watch(&output->tap, g_connection);
        }
        return SUCCESS;
    }
    return ERR_HOST_INVALID_PARAM_SYMBOL;
}

/* monitor_output_off: 0 once `symbol` is no longer monitored, whoever set it; nothing reads it from then on. An output
 * that was not monitored stays so, and an unknown symbol is refused as monitor_output refuses it */
/**
 * node_label (plugin-hostd#35): the label a client gives the node, its pretty-name the labelled form from now on and
 * after each activation; "" clears it, back to the plain form. The label stays as it was when refused.
 * @param effect_id the instance
 * @param label the label, its words joined by one space, or "" for none
 * @return SUCCESS; ERR_INSTANCE_NON_EXISTS for an instance with no node; OMX_REPLY_PLUGIN_HOSTD_LABEL_INVALID_RESP for
 *         a label over PHD_NODE_LABEL_MAX bytes or not UTF-8
 * PRE: label is not NULL.
 * POST: SUCCESS with the instance's label the one given.
 */
int effects_node_label(int effect_id, const char *label)
{
    effect_t *effect;

    OMXC_PRE(label != NULL);
    if (!instance_exist(effect_id))
        return ERR_INSTANCE_NON_EXISTS;
    if (strlen(label) > PHD_NODE_LABEL_MAX || !phd_utf8_valid(label))
        return OMX_REPLY_PLUGIN_HOSTD_LABEL_INVALID_RESP;
    effect = &g_effects[effect_id];
    snprintf(effect->node_label, sizeof(effect->node_label), "%s", label);
    OMXC_POST(!strcmp(effect->node_label, label));
    if (effect->jack_client)
        client_name_node(effect->jack_client, effect);
    return SUCCESS;
}

int effects_monitor_output_off(int effect_id, const char *symbol)
{
    effect_t *effect;
    uint32_t i;

    if (!instance_exist(effect_id))
        return ERR_INSTANCE_NON_EXISTS;
    effect = &g_effects[effect_id];
    for (i = 0; i < effect->outputs_count; i++)
    {
        if (strcmp(effect->outputs[i].symbol, symbol) != 0)
            continue;
        output_stop(&effect->outputs[i]);
        return SUCCESS;
    }
    return ERR_HOST_INVALID_PARAM_SYMBOL;
}

/** effects.h: a command is about to run.
 * PRE: line is the command as it came in.
 * POST: no chain's client opens, unless the line is one that uses no client before that one is open, or chain_ports,
 * which waits itself unless it changes nothing (rack_close_empty). */
void effects_command(const char *line)
{
    static const char *const beside[] = { "add ", OMX_VERB_PIN_EXPECT " ", OMX_VERB_CHAIN_EXPECT " ", OMX_VERB_CHAIN_PORTS " " };
    size_t i;

    OMXC_PRE(line != NULL);
    for (i = 0; i < sizeof(beside) / sizeof(beside[0]); i++)
        if (!strncmp(line, beside[i], strlen(beside[i])))
            return;
    rack_opening_settle();
    OMXC_POST(!g_opening.chain);
}

/** The connection the command being run came in on: a monitor it sets ends with it (docs/meters.md).
 * PRE: none: a number that is no socket's is no connection.
 * POST: g_connection is the command's, and no kept client's server has ended. */
void effects_connection(int fd)
{
    waited();
    kept_check();
    g_connection = meter_conn_of(fd);
    OMXC_POST(g_connection.fd == fd || g_connection.fd == -1);
}

/* the values the control thread has read for monitors of the instance since it was added; -1 for no such instance. A
 * monitor that is stopped, or whose connection ended, adds none */
int64_t effects_meter_reads(int effect_id)
{
    if (!instance_exist(effect_id))
        return -1;
    return (int64_t)atomic_load_explicit(&g_effects[effect_id].meter_reads, memory_order_relaxed);
}

/* whether the plugin holds the output's meter until it is read: 1 held, 0 unheld (it gives what it publishes, and the
 * reader cannot know a burst between two reads), -1 for an instance or symbol that is none */
int effects_meter_held(int effect_id, const char *symbol)
{
    const effect_t *effect;
    uint32_t i;

    if (!instance_exist(effect_id))
        return -1;
    effect = &g_effects[effect_id];
    for (i = 0; i < effect->outputs_count; i++)
        if (strcmp(effect->outputs[i].symbol, symbol) == 0)
            return effect->outputs[i].tap.held;
    return -1;
}

/* the clear of a clip word the reader holds lit: 0 once cleared, ERR_HOST_INVALID_PARAM_SYMBOL for a symbol that is no
 * meter's clip word */
int effects_meter_clip_clear(int effect_id, const char *symbol)
{
    effect_t *effect;
    uint32_t i;

    if (!instance_exist(effect_id))
        return ERR_INSTANCE_NON_EXISTS;
    effect = &g_effects[effect_id];
    for (i = 0; i < effect->outputs_count; i++)
    {
        output_t *output = &effect->outputs[i];

        if (strcmp(output->symbol, symbol) != 0 || !output->tap.clip_word)
            continue;
        meter_tap_clip_clear(&output->tap);
        return SUCCESS;
    }
    return ERR_HOST_INVALID_PARAM_SYMBOL;
}
