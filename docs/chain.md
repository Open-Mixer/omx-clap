<!-- SPDX-License-Identifier: GPL-3.0-or-later -->
<!-- Copyright (C) 2026 Pau Aliagas <linuxnow@gmail.com> -->
# The chain object of libomx-clap

`omx-clap/chain.h` installs beside `omx-clap/host.h` under `include/omx-clap/`: an ordered list of stages that one audio
cycle runs in order, each stage's output the next one's input, in the caller's own thread. It is the mechanics measured in
[One JACK client for a chain](https://www.openmixer.org/technical-notes/one-jack-client-for-a-chain) moved into the library, so omx-clap-host (below), an
engine's in-process path and plugin-hostd run one implementation.

The chain is generic. It names no trim, fader, strip or bus: a profile that puts stages in a fixed order is its
caller's. What a chain is for, as measured: one JACK client and 22 to 40 percent less memory per plugin. It is not
a general latency win, and nothing here claims one.

## Members

A member is one of two kinds, given in `struct omx_clap_chain_member`:

- an instance the library hosts (`struct omx_clap_instance`, opened, activated and published by the caller), run by
  `omx_clap_host_run_ports`, its latency `omx_clap_host_latency`;
- a stage of the caller's own: a `process(ctx, inputs, outputs, frames)` function, and the latency the caller states.

Every member carries:

- its channel layout: its main input width from 0 to the chain's `channels` and its output width from 1 to it, fixed at
  create (an output of 0 or a width past `channels` is refused `OMX_CLAP_CHAIN_ERR_WIDTH`). A member of no input is a
  source, an instrument: see Sources below. A member's widths need not be its neighbours': see Widths below.
- a bypass flag. A bypassed member is not in the cycle's walk at all: no call, no copy, and no latency. The member
  before it hands its output straight to the member after it. A bypassed member whose widths are not the walk's where
  it stands stays in the walk as its width change alone (Widths).
- its reported latency in frames.

### Widths

A chain joins members of different widths, and a width change between neighbours is never a refusal
(on a guitar board the x42 tuner is mono and the effects after it stereo). The output of one
member is one signal, and the rule gives that signal the width of the input it goes to:

- mono to stereo (or wider): the mono output feeds every channel of the next input;
- stereo (or wider) to mono: the channels are folded into the mono input as their mean, (L+R)/2 for a stereo signal
  and 1/n of the sum for one of n channels. What every channel carries alike, a sound panned to the centre, reaches the
  mono plugin at its own level; a sound in one channel of a stereo signal alone reaches it 6.02 dB lower; a fold never
  exceeds the largest channel it was made of. JACK alone does otherwise: the same plugins in clients of their own, both
  outputs of the stereo one linked to the one input of the mono one, meet there at unity, L+R, twice the chain's level;
- any other pair of widths: channel by channel, an output with no input of its number silent;
- the chain's own input is as wide as its first member's input and its output as wide as its last member's output.
  `omx_clap_chain_process_ports(chain, inputs, n_in, outputs, n_out, frames)` takes ports of any width from 1 to
  `channels` and matches them to those ends by the same rule; `omx_clap_chain_process` is that call with both widths
  `channels`.

A bypassed member keeps its ports, as a bypassed plugin routed alone does: one of 1 in and 2 out gives its input to
both channels, one of 2 in and 1 out folds them. A bypassed member as wide as the walk on both sides is no step at all.
So a bypass, a removal and an insertion never leave two neighbours that do not meet: every pair is matched in the
cycle, with no allocation (the match block is allocated at create beside the two blocks between members).

### Sources

A member of no main input is a source: an instrument, a synth followed by its effects being the most common Zynthian
chain. Its output is summed with what reaches
it, at the wider of the two widths. These are two signals, not the channels of one, so the sum is a plain one and
neither is lowered: at a chain's head nothing reaches it and the
walk starts at its output; after another source it is a layer, both heard (Sfizz and Pianoteq in one chain); a mono
source after a stereo walk is given to both channels, never sums the walk into mono. The members after it are matched
to that width as every width change is. A chain headed by a source has no input: its caller has no input port,
`omx_clap_chain_process_ports(chain, NULL, 0, outputs, n_out, frames)` runs it, and a caller's input handed anyway is
not heard. Bypassed, a source passes what reaches it, silence at the head.

At most `OMX_CLAP_CHAIN_MEMBERS_MAX` (64) members, the prototype's `CHAIN_MAX`; one more is refused
`OMX_CLAP_CHAIN_ERR_FULL`. omx-clap-host says this number as `chain_members=64` in its `--capabilities`, so a planner
(plugin-hostd) reads it from the host it runs and opens another chain where one is full, never a copy of it. A member
is named by the id `omx_clap_chain_add` returns, a number never reused by that chain.

## Latency

The chain's latency is the SUM of its non-bypassed members' latencies, as the prototype's head reported its members'
sum between its ports. It is computed again at every change that can move it (an add, a removal, a bypass, a member's
latency stated again by `omx_clap_chain_member_latency_set`, the instance members' read again by
`omx_clap_chain_refresh`), and `latency_changed(ctx, frames)` from the configuration is called, on the control thread,
each time the sum differs from the last one reported. `omx_clap_chain_report` reads it at any time, with a revision
that counts the published changes.

## The cycle

`omx_clap_chain_process(chain, inputs, outputs, frames)`, in the audio thread, one thread at a time per chain:

- the first non-bypassed member reads `inputs`, the last writes `outputs`, and between them each member writes a block
  the chain allocated at create and reads the block before it. What reaches a member of another width is matched to
  it in a third block first (Widths), and a last member whose output is not as wide as `outputs` writes a block that is
  matched onto them. Two blocks alternate, so no member is handed its input as
  its output; each is `channels` channels of `OMX_CLAP_CHAIN_FRAMES_MAX` (8192) frames, every channel 64-byte aligned as
  a JACK port buffer is (`OMX_CLAP_CHAIN_ALIGN`), the prototype's `CHAIN_FRAMES_MAX` and `CHAIN_ALIGN`.
- a chain of one non-bypassed member hands it `inputs` and `outputs` themselves: it runs exactly as it would alone.
- an instance member's plugin reads the buffer the member before it wrote and writes the member's own, with no copy
  between them (`omx_clap_host_run_direct`): its main input and output are pointed at those buffers for the block. A
  member run alone (`omx_clap_host_run_ports`) copies its input onto its output, into its bounce and back, three copies
  of every channel a block; a chain member makes one on a steady block, its output into its bounce, which a block the
  control thread holds or stops it for (a parameter flush, a state load, a restart, an unpublish) fades from. The guards are the member's own, as
  alone and value for value: a steady bypass, a block past its bounce or an unusable block (a process error, a
  non-finite sample) puts its input on its output, and a change of body (the first block, a recovery, a bypass) has the
  plugin read a copy of its input in its bounce and write its bounce for the block, and crossfades onto the output from
  there: a plugin that writes its input buffer leaves the dry that fade, and an unusable block on it, read as it was,
  and does not write the chain's input on such a block. A steady block hands the plugin its input itself, with no copy:
  a plugin that writes its input and then fails a steady block passes what it left there. A member run alone is held to
  the same: its two-leg body hands the plugin the bounce's input legs and, on a change of body, takes the dry it fades
  with from the lane again after process(), which the plugin never sees, and its wide body falls back on the caller's
  input, not on the wide input blocks the plugin was handed; a steady block reads no dry and copies nothing more. A plugin is never handed one buffer
  as both its input and its output, whatever its `in_place_pair` says (the adapter declares none for any LV2 plugin, so
  `lv2:inPlaceBroken` needs nothing more): the input is the dry block the guards fall back on, and the two blocks of
  the walk already make every member's output distinct from its input at no cost. A member whose main port is wider
  than two channels, or a call whose input and output are the same buffer (a chain of one member over one buffer),
  runs the member as alone.
- the chain clamps once, at its output, where every instance member alone clamps its own: a member run by the direct
  body whose guards both clamp and scan for non-finite output leaves its clamp at `OMX_HOSTED_STAGE_CLAMP_DBFS` to the chain,
  and when one of them delivered its plugin's output in the cycle the chain clamps `outputs` after the walk and counts
  what moved in the `clamped_samples` of the last such member. Such a member's output past the ceiling reaches the next
  member whole. Its scan for non-finite output stays its own, the one check a block between members keeps: a block
  with a NaN or an infinity in it is discarded where it was made and that member's input passed on, so no member after
  it, a reverb's or a delay's state least, is handed one. A member that clamps and does not scan (the guards
  `omx_clap_host_config` sets with `nonfinite` 0 and `clamp` 1) keeps its own clamp, as alone: it holds a NaN at the
  ceiling and an infinity at the ceiling of its sign before the next member is handed the block. A member that does
  neither, as a host that turns both guards off runs every member, passes its plugin's NaN or infinity to the next
  member as it came: with both guards off nothing between members makes a block finite.
- a chain with no non-bypassed member copies `inputs` to `outputs` (nothing when they are the same buffers).
- nothing in the cycle allocates, locks, waits or prints. It raises a flag of its own and reads the published plan of
  the walk (the members in order) with one load, and lowers the flag when it is done.

A cycle longer than `OMX_CLAP_CHAIN_FRAMES_MAX` frames PASSES: `inputs` are copied to `outputs` dry, no member is run,
and the call answers `OMX_CLAP_CHAIN_PASSED` instead of `OMX_CLAP_CHAIN_OK`, for the caller to count. The prototype
passes the same cycle dry through its members; the library has no head that owns ports, so its whole chain passes.

## Changes while the cycles run

Every change is a control-thread call (`omx_clap_chain_add`, `_remove`, `_order`, `_bypass`, `_member_latency_set`,
`_refresh`), serialised by a lock the cycle never takes. A change that moves the walk builds the next plan in the
spare of two, publishes it with one store, and waits, polling, while the cycle's flag is up. The cycle's flag and load
and the change's store and poll are sequentially consistent, so either the cycle loads the new plan or the change sees
its flag and waits for it to leave: when the call returns, no cycle reads the old plan, and the next cycle runs the new
one.

`omx_clap_chain_remove(chain, id)` takes a member OUT: a member the caller removes, or one that crashed (the quarantine
itself is plugin-hostd's, S3). The chain closes around it: the member before it hands its output to the member after
it, and the cycle after the call returns is bit-identical with a chain built without that member. Once it returns the
chain never touches the member again, so the caller may close the instance or free the stage. An instance member is
stopped or restarted by the caller only after it is bypassed or removed: the chain does not gate a member's
deactivate.

`omx_clap_chain_order(chain, ids, n)` puts the members in a new order: `ids` names every member once, the first
first. The new order is ONE published walk, so a move never passes through a walk without the member: a removal and
an add at the new place publish two, and the cycles between them run without it (`t_move_gap` counts them: with
cycles of 16 frames spinning on a thread of their own, a third of the cycles of 2000 such moves ran without the moved
member, and none of 2000 moves by one order). A list that is not every member once is refused, `OMX_CLAP_CHAIN_ERR_ARG`
or `OMX_CLAP_CHAIN_ERR_NO_MEMBER`, and publishes nothing. The function is in the version node `OMX_CLAP_CORE_0.21`.

## ABI

Every structure a consumer allocates (`struct omx_clap_chain_config`, `struct omx_clap_chain_member`,
`struct omx_clap_chain_report`, `struct omx_clap_chain_member_info`) carries `abi` (`OMX_CLAP_CHAIN_ABI` of the header
the caller compiled against) and `size` (its `sizeof` as the caller compiled it) as its first two fields. The library
reads and writes such a structure only when its `abi` is the library's own and its `size` is exactly the size this header gives the structure; anything else is refused `OMX_CLAP_CHAIN_ERR_ABI`, nothing read and nothing written (never a silent read of a grown structure, never a write past the caller's own). The chain itself is opaque, allocated
and freed by the library. The functions are in the version node `OMX_CLAP_CORE_0.16`.

## Proof

`tests/clap_chain_test.c` (`make test-chain`, in `make test-fake`), over the fake plugins of this tree
(`tests/fake.clap`, `tests/fake_compressor.clap`) and stages of its own, asserting values:

- a chain's output equals the same members run one after another in series, each into a buffer of its own, bit for
  bit, over blocks of several sizes, and a chain of one member equals that member alone;
- each instance's plugin reads the buffer the member before it wrote and writes its own, never its input
  (`t_no_copy`, the plugin's process wrapped to record the buffers it is handed); `lv2/tests/lv2_clap_test.c` holds the
  same for the LV2 adapter's instances in mono and stereo chains mixed with a stage of its own, and a NaN block, its
  recovery and a member's bypass inside a chain equal the members in series bit for bit, and `t_held_fades` holds a
  member for a cycle and then stops it mid-signal: each block that leaves the plugin fades, the chain equal to the
  members in series bit for bit; and `t_input_written` has the first member's plugin write its own input and fail its
  first block: the fallback and the fade in after it read the input as it was, the chain's input is not written on
  either, and the chain equals the members in series whose plugin leaves its input alone, bit for bit, as do the same
  members in series whose plugin writes its input (the two-leg body); `tests/clap_stage_test.c` (`t_input_written`)
  holds the two-leg body's fade in and a bypass's fade out, and the wide body's fallback on a process error, to the
  input as it was;
- one clamp per chain: +40 dB then -20 dB of 0.5 reaches the output as 5, not as the ceiling's 1.58, nothing counted;
  +40 dB twice is held at the ceiling at the output, its 64 samples a block counted on the last member and none on the
  first; two NaN blocks from a member mid-chain never reach the stateful low-pass after it; and with the clamp on and
  the scan off, a NaN block and an infinite one from that member reach the low-pass held at the ceiling, its state
  finite (`t_chain_lv2_clamp`);
- the latency is the members' sum, and is re-reported when a member's latency changes;
- a bypassed member adds nothing: the output and the latency equal a chain built without it;
- a removed member: the next cycle equals a chain built without it, bit for bit;
- a new order: one walk, the next cycle equals the members in series in that order, bit for bit; a list that is not
  every member once is refused and publishes nothing; a move by one order leaves no cycle without the member, where a
  removal and an add leave a counted gap;
- a cycle longer than the blocks passes dry and says so;
- members of different widths (`t_mixed_widths`), on a 1 kHz tone of 0.5 left and 0.25 right, each level exact: a
  mono member (x 0.5) then a stereo one gives 0.1875 on both outputs; a stereo member then a mono one gives (0.5 + 0.25) / 2 = 0.375; the fake stereo-mono plugin then the mono-stereo one gives +0.75 and -0.75; through
  `omx_clap_chain_process_ports`, one input to two outputs gives the tone at 1.0 on both, and two inputs to one output
  0.375; a bypassed 1 in 2 out gives its input to both, a bypassed 2 in 1 out the mean of its two, neither running its gain;
- the fold law (`t_fold`), on a tone of 1.0 into a mono member: alike on both channels of two 0 dB, on one of them
  -6.02 dB, opposite on both silence, alike on four channels 0 dB, on one of four -12.04 dB, each exact; and two mono
  sources of 0.5 that meet there 1.0, a plain sum;
- a source heads a chain (`t_source_head`), on the same tone: a mono source at 0.5 then a stereo member (x 0.5) gives
  0.25 on both outputs through `omx_clap_chain_process_ports(chain, NULL, 0, ...)`, and the same with a chain input of
  0.125 handed anyway, which is not heard; bypassed, silence, the source not called; two sources (0.5, 0.25) layered
  before the x 0.5 member give 0.375, and each alone, the other bypassed, 0.25 and 0.125; a mono source after a stereo
  one keeps the walk stereo (0.375 on both, not 0.5 of an L+R); a source after an effect over one buffer list gives
  0.5 of the tone + 0.0625; a stereo source into a mono member gives its own level, 0.25; an empty chain of no input gives
  silence. `make test-chain-sabotage` puts back the refusal of a source and of a cycle of no input, drops the sum,
  sums at the source's own width, and lets the caller's input into a source head, each red on its check;
- every structure of the wrong `abi` or `size` is refused with `OMX_CLAP_CHAIN_ERR_ABI`, and nothing is written to it;
- the cycles on a thread of their own while the control thread bypasses, adds and removes members hundreds of times:
  every block is one whole walk, never part of the old one and part of the new.

The cycle's code (`pass_dry`, `omx_clap_chain_process`) is omx-dsp-rt-gate's to judge (`make test-rt-gate`).
`make test-chain-sabotage` (`tests/chain_sabotage.sh`, in CI) breaks each guard in a copy of the tree and
sees the test red on the check that names it: a bypassed member left in the walk, a bypassed member's latency counted,
the sum replaced by the last member's, a change never told, a removal that does not publish the walk again, the long
cycle's bound one frame short, its dry copy dropped, one block for every member instead of two in turn, the ABI
refusal waved through, a new order never published, a new order published after a walk without a member, and a change that does not wait for the cycle reading the old plan, which `make
test-chain-tsan` (the test under ThreadSanitizer, in CI) reports as a race in `publish`.

## omx-clap-host runs the chain line

plugin-hostd declares a chain with its `chain` verb (since plugin-hostd 0.7.0) and gives the chain one
worker. A worker that runs chains in one client, omx-clap-host for the `clap` and `lv2-clap` rows, is sent the same
line with the members it holds, in order: after the adds of its replay and before the state, the verb ledger and the
connections, and again without a member after that member's `remove`. omx-clap-host answers it:

    chain <chain> <instance> [<instance> ...]       resp 0

`<chain>` is plugin-hostd's number of the chain; the members are instances an `add` made in this host, in order.

### One client, one node

The members run in ONE JACK client: the client of the first member the line names, the chain's head. The head's main
input ports are the chain's input and its main output ports the chain's output; its note ports and auxiliary ports
stay its own. When the last member's main output is wider than the head's (a mono head, a stereo member last), the
head's client registers the outputs past its own under the names a head that wide would have (`out_2`), before any
cycle writes them, and unregisters them when the last member is narrower again or the chain ends: the chain's node
has the last member's width. A last member narrower than the head's output is given to every one of the head's
outputs. `--capabilities` names this `mixed_width`. Every other member closes its own client, so it has no port and is no node of the graph: a chain of N
plugins is one node, beside the host's own client (`omx-clap-host`, the frame clock, no port). A member's note ports
go with its client too, and a line does not refuse for them (a third-party LV2 effect such as Calf's declares an atom
port that supports MIDI, so it has a note input): the note verbs still reach the member through its ring, its note output
is dropped, and it gets its note ports again in a client of its own when it leaves. A member's auxiliary ports,
a side chain among them, move to the head's client as `<head client>:<member client>_aux_in_<p>_<k>` and
`_aux_out_<p>_<k>`, and the `connect` and `disconnect` verbs also take the name it has alone (`<member client>:aux_in_<p>_<k>`), which is what a replay
repeats: an unconnected side chain reads silence as it does alone, and a connected one is the member's own, bit for bit.
They go back to a client of its own when it leaves, and a link does not move with them: `plugin-hostd` replays its connections,
another controller connects again. The head keeps its own. A controller connects a chain by its head's
ports.

The head's process callback runs the library's chain (`omx_clap_chain_process`). Each member, the head too, is a stage
of the host's own (`omx_clap_chain_member.process`), not an instance member: the stage runs the instance inside its own
cycle gate exactly as a client of its own runs it (its note ring, its transport block, its gain adjustment, a restart
or a relayout shutting the cycles out), so a member's output in the chain is, bit for bit, its output in a client of
its own. Every member's audio thread is the head's; its block size follows the head's buffer-size callback.

### Ports for each member

    chain_ports <chain> member <client>             resp 0

After this line the plugins `chain_expect` puts in that chain have ports of their own on one JACK client of that name:
`<client>:<member>:<port>`, the member named as its own client would be (`effect_10`, or the name its `add` gives) and the
port as it is there (`in_1`, `midi_in`, `aux_in_1_1`). The `chain_expect` of the first member begins to open the client and
answers at once; the `add` loads its plugin meanwhile and takes the client when it has it. A command other than `add`,
`pin_expect` and `chain_expect` waits until that client is open. The client is closed after the last member; one opened for
an `add` that is refused, or that a later `chain_expect` puts in another chain, is closed again.
A controller connects and disconnects each member as it does a client of its own; a link between two members may also be named
without the client (`connect effect_10:out_1 effect_11:in_1`).

- The links between the members give the order they run in: a giver runs before its taker, a side chain and a note link
  as well as a main one. Members no link orders run as they were added. In a ring of links the one added first runs
  first and hears the cycle before.
- Links made one after another are read once, two cycles after the last, and 20 cycles after the first at the latest,
  since the links of every client count: until then the order is the one before, and a member that runs before its
  giver hears the cycle before.
- JACK carries the sound: each member asks for its input buffers after its givers have written, so a series, a fan, a
  sum and a side chain each sound, bit for bit, as the same plugins one client each.
- Each member's ports report the latency of what is linked to them, member by member, and its own. In a ring of links a
  member counts only the givers that run before it, so the figures stay the same however often the graph asks. What
  another client states is taken with its two ends in order, and a sum stops at the largest number JACK can state.
- An instrument has a note port of its own and hears nothing of the others'.
- A member that leaves gives its links up first, then its ports, when the server is PipeWire. PipeWire 1.6.12 otherwise logs
  an error for a port gone before its links, and the next change of the buffer size may leave the whole client suspended,
  its ports seen by no other JACK client. Under `jackd` the links go with the port.
- `chain <chain> <instance> ...` is refused for such a chain: its order is the links'. `chain_ports` is refused, `resp -902`,
  for a chain that runs in its head's client, for a name JACK does not give as asked, for another name while the chain
  has members, and for a third word that is not `member`.

A chain no `chain_ports` line names is the chain described above, unchanged. `--capabilities` names this `member_ports`.

`make test-member-ports` (`tests/member_ports_e2e.py`) checks each of these on a private server, `JACK_SERVER=pipewire` or
`jackd`, against a second host with one client for each plugin; `make test-rack-order` checks the order alone, with no server;
`make test-member-ports-tsan` changes links, members and the buffer size for 40 rounds under ThreadSanitizer; the `ports-` arms
of `make test-chain-host-sabotage` break each guard and see the test red on the line that names it.

### Per plugin

Bypass, parameters and every instance verb still name one member by its own number, and reach the instance as they do
in a client of its own. Bypass is the plugin's own (`bypass`, `:bypass`), not the chain's bypass flag: a bypassed
member keeps the latency it reports, as it does alone. Each member states its own latency to the chain
(`omx_clap_chain_member_latency_set`) whenever the instance publishes a new one, and the head's ports report the
chain's sum between them.

### What a line may name

Every member is an instance this host holds, named once and in no other chain of this host, with a main output of one
channel or more and, unless it is the head, a main input of one channel or more, none wider than the head's walk: the
library's chain at least stereo and as wide as the head's main ports. The members' widths need not meet: a mono head
takes stereo members, a stereo head a mono one, and every width change between them is matched (Widths). A member of
no main input is an instrument (Sources), and so is a plugin that declares the CLAP feature `instrument` and has a
note input, whatever audio input it also declares: Pianoteq's LV2 has one and plays nothing from it, and an LV2 plugin's
`lv2:InstrumentPlugin` class is that feature. After the head the library is handed such a member as a source (no
input) and the host hands its declared input silence, as Zynthian links no audio into a synth: it is a layer, its output
summed with what reaches it. At the head the chain's node is its client, with its note input, its outputs and its input
ports, and it hears what is linked to those ports as it does in a client of its own: an LSP sampler with nothing
loaded passes its input, and a placement never changes what a plugin hears. Every instrument of
the chain hears the chain's notes, its head's MIDI input, as Zynthian feeds a chain's MIDI to each of its synths; with
`--ump-input=alsa` that is the packets the head read from its sequencer port, at the frames it read them, and a member
leaves its own sequencer port unread while it is one; an instrument also hears its own note verbs. A refusal names its reason on stderr: `chain <n>: effect_<m> (<i> in, <o>
out) has no main output`, or `is wider than effect_<h>'s walk (<w>)`, the same for an add `chain_expect` names.
Anything else answers `resp -902` with the reason on
stderr, or `resp -3` for an instance this host does not hold, and changes nothing: the members run one client each.
plugin-hostd then ends the chain and runs each member in a worker of its own, and answers its own `chain` with `resp -501`.
The protocol has no code of its own for these refusals; the reason is the
stderr line. A line of one member is a chain of one: the head in its own client, run through the chain.

### The declaration, and the refusal behind plugin-hostd

the domain plugin-hostd-protocol declares `chain` of omx-clap-host as `required`, and this host implements it:
a line of two or more members answers `resp 0`. `make test-host-verbs` installs that domain (`PROTOCOL_DIR`) beside
this one and drives that line, so a host that refuses it, or a build without that package, goes red. A `resp -902`
the daemon logs (`refused chain <n> ...`) is one of the refusals above, whose reason this host writes to its own
stderr just before; the daemon's stderr alone does not name it. `state_load` answers one code for the whole directory;
the host's stderr names the instance and file that refused (`state_load: effect_<n> refused <file> (<code>)`).
A plugin may answer false to a state load while it processes, as most of omx-plugins do, so the core takes a running
instance out of processing for the load: its cycles pass the lane through for those blocks, with the plugin active and
its tails kept, and the next cycle runs it again.

### Changes while it runs

Every change is the library's acknowledged step (`omx_clap_chain_add`, `omx_clap_chain_remove`,
`omx_clap_chain_order`): when the call returns, no cycle runs the walk before it. No surviving member is restarted,
activated again or built again.

- A line for a chain already running whose head is the same: a member it leaves out leaves the walk first, one walk
  each, then runs in a client of its own (its ports registered again, its client activated); each of those walks runs
  the old order without the members gone so far, an order the line never named. Then the members it keeps take its
  order in ONE walk (`omx_clap_chain_order`); a member it names anew closes its client and is added at its place, one
  walk each, in the line's order. A pure move is that one walk, so it never runs a cycle without the moved member nor
  in an order between the old and the new; a line that also leaves members out runs the old order without them for a
  cycle or more before the move, and a line that adds k members publishes k walks after the order, each the line's
  order without the members still to join, so for a cycle or more each the chain runs without them: the order-bank
  flip (every change of a line in one acknowledged walk) is not what a line that removes or adds members does. A
  refusal of the order by the library (none of the host's lines is one, its checks come first) leaves the walk in
  the order it had and the line answers `resp -902`.
- A line with another head: the members it leaves out, and the new head when it is a member now, get clients of their
  own; the members it names again move straight from the old walk to the new one; the old head runs alone in its
  client again, or, when the line names it as a member, joins; the chain forms again in the new head's client.
- An `add` that `chain_expect <instance> <chain>` named just before it joins that chain at its end, in the head's
  client, one walk: no client of its own is opened, registered or activated, so the graph never sees a node for it.
  plugin-hostd sends it for each member after a chain's first, and the line that follows, the
  chain's order with the new member, changes no walk. An add into a chain this host does not run, or of a plugin with
  no main input or output or one wider than the head's walk, answers `resp -902` and leaves nothing of the plugin; an expectation is spent by the
  add it was sent for. On a 24-thread build machine, 24 plugins added into one chain took 887 ms with an add and a line each (the client each
  add opened and the line closed), against 470 ms for mod-host's 24 clients.
- `remove` of a member that is not the head takes it out of the walk, the chain closing around it, then frees it.
  `remove` of the head gives every other member a client of its own and frees the head with its client; plugin-hostd's
  next line forms the chain again.

A refusal changes nothing: every check, every client of its own that a member leaving the walk goes back to, and a new
chain's library chain are made before the first change. A JACK failure part way frees no instance plugin-hostd still
counts: a client JACK cannot make for a member leaving refuses the line with nothing changed; a member named anew whose
own client JACK will not stop refuses it the same, the ones stopped before it started again; a member whose client JACK
will not activate stays in the walk, at its end, and the line answers the error. A line with another head is all or
none: every client of its own is made, every member named anew stopped and every member leaving moved into its client
(the last first) before anything else changes, and the old head, when the line names it as a member, is stopped last,
since a client JACK stops loses its connections. When JACK will not stop one or activate one, every member moved goes
back to its place in the old walk, the clients stopped run again, and the line answers the error (`resp -203`, `resp
-202`) with the chain, its order and every instance as they were. A `remove` of the head is the same: when JACK will not
make or activate a member's client of its own, the members are back in the walk and the remove answers the error.

After every change stderr says the chain as it stands: `chain <chain>: effect_<a> effect_<b> ... in effect_<a>'s
client, latency <n> frames, walk <w>`, `<w>` the walks the library has published for it (`omx_clap_chain_report`'s
revision), so a change's walks are the difference of two read-backs. The protocol has no read-back verb;
plugin-hostd's `chain_formed` event and `worker_list` are the read-back of a chain.

### A crash

A member that crashes takes the host process down, as any plugin of a shared worker does. The rest is plugin-hostd's:
the culprit is quarantined into a worker of its own (`instance_quarantined`), the chain's worker is respawned with the
others in their order, and the replay's `chain` line forms them again in one client (`chain_formed`). plugin-hostd
records a connection against the instance whose client the port names, so a chain's connections are its head's: a
quarantined member that is not the head takes none of them, and the chain rejoins connected.

### Proof

- `make test-chain-host` (`tests/chain_host_e2e.sh`, in a PipeWire of its own, the fake plugins of this tree): three
  instances are three nodes, the line makes them one (`pw-dump`), its output equals the same instances one client each
  linked in series bit for bit and differs from them in another order; the latency is the sum; a bypass and a parameter
  still reach one member, the head's and a member's bypass both; a member's removal, a member left out, added and
  moved (in one walk, the read-back's walk one more), and a new head each give the output of the chain built that way,
  bit for bit; every refusal changes nothing; a member's auxiliary ports are on the head's client, a connect by the name
  it has alone reaches them, and they leave with it (`make test-jack-fake`: the side chain and the auxiliary output carry their levels in a chain).
  Members of different widths (phase 10): the mono-in stereo-out plugin
  joins a chain by `chain_expect`; the LV2 fixture's mono gain (1 in, 1 out, -26 dB) at the head of the stereo pass
  is one node with `out` (its lv2:symbol) and `out_2`, both outputs bit for bit the two instances in series with the mono output
  linked to both inputs, and to each other; the pass at the head of the mono gain is bit for bit half the series
  with both outputs linked into the one input, which JACK sums; the levels against the source are the gain, 0.050119,
  in both chains, and twice it, 0.100237 (+6.02 dB), in that series. `make test-chain-host-sabotage` puts the old rule back (one width end to end),
  narrows a mono head's walk to one channel, and drops the outputs past the head's own, each red on its check; `make
  test-chain-sabotage` drops the copy of a mono output to the second channel and the second channel from a fold,
  folds at unity, folds every width at a half, and halves two sources that meet, each red on the level it breaks.
- `make test-chain-instrument` (`tests/chain_instrument_e2e.sh`, in a PipeWire of its own, in CI beside
  `test-chain-host`): `tests/fake_synth.clap`'s stereo synth heads `tests/fault-14.clap` (x 0.1) by `chain 7 10 11`, one
  node with `midi_in`, `out_1`, `out_2` and no input; a note at velocity 100 from `tests/jack_synth_probe` reads 0.5567
  RMS (-5.09 dBFS) from the synth alone and 0.05567 (-25.09 dBFS) on both outputs of the chain, silence before and
  after; the mono synth heading the stereo gain registers `out_2` and reads 0.05567 on both; the stereo synth, the mono
  synth and the gain in one chain (a layer) read 0.11133 (-19.07 dBFS), each synth alone, the other bypassed, 0.05567,
  the second fed only by the head's `midi_in`; an instrument `chain_expect` adds after the gain reads 0.61237. With
  the gain never run the note would read 0.5567. `synth-in`, an instrument that
  declares a main input and adds it to its output: layered after the synth 0.11133 (handed the walk it would read
  0.16700), at the head of the gain 0.05567. `make test-chain-host-sabotage` refuses an instrument again, keeps the
  head's notes from the members, and hands `synth-in` the walk, each red on its step.
- `bench/chain-instruments-pi.sh`, on a Zynthian Pi 5 (aarch64, a private jackd, dummy, 48 kHz / 256): sfizz (the
  Salamander grand) and Pianoteq 9's LV2 (which declares `audio_in_1`) in one chain, `chain 9 1 2`, one note at velocity
  100 into sfizz's MIDI input: sfizz alone -28.71 dBFS RMS in a client of its own and -28.71 in the chain (Pianoteq
  bypassed); Pianoteq alone -27.49 and -27.50 (sfizz bypassed, fed sfizz's MIDI input); both -24.30. Before Pianoteq
  was a source by its class, the pair read -inf: it was fed neither notes nor silence.
- `make test-chain-host-tsan` (`tests/chain_host_tsan.sh`): the host and the core under ThreadSanitizer, 40 rounds of
  joins, a move, a member freed and added again, another head and the first one back, while the quantum changes all
  along (each change the head's buffer-size callback walking the members, each new client's thread-init callback
  naming its thread): no data race anywhere, nothing suppressed (every other report is PipeWire's `double lock` in
  `loop_locked`). No JACK thread writes an audio role. The thread-init callback names its thread with one atomic store
  into its instance's slot, `thread_named`, which the core's thread check reads with no lock (ABI 18,
  `omx_clap_host_name_slot`: the thread a slot holds is on the audio role from that store, whatever the role's
  `audio_thread` and `audio_role_held` say). The client's own instance reads its own slot; a member reads its head's
  (`chain_insert`), so a thread the head names later is the members' too. The callback takes no lock and never
  waits: under PipeWire it runs inside the client's first cycle, and that cycle runs the plugin on the audio role,
  whatever the control thread holds meanwhile. The role's own fields are the control thread's alone (the restart,
  resize and relayout give back what they saved, the core's bypass and parameter delivery take it and release it), and
  the slot is none of them, so nothing they give back covers a named thread. Round three's lock (the thread-init
  callback trying `g_chain_members` and, when the control thread held it, its client passing dry until the control
  thread applied the name) let a client lose its first cycles: two clients whose first cycles start together collide on
  the lock, and `make test-parity-lv2` read the host fixture's two instances 0.33 apart at 96 kHz on 7 runs of 20,
  every one of them with dry cycles logged (1 to 188), none on the 13 identical runs; 0 of 20 since. A head's
  buffer-size callback still tries `g_chain_members` to walk its members (a size it cannot record then waits for
  `chain_members_reconcile`). The process callback takes no lock.
- plugin-hostd's `tests/clap-host/hostd_chain_e2e.sh` (plugin-hostd as the daemon and the installed host its CLAP
  worker, run in plugin-hostd's CI, the layer above this one): the daemon's chain of three is one node; the middle member, `tests/fault-14.clap`, crashes the worker on a parameter
  write; it is quarantined into a worker of its own and the other two rejoin in order, one node, their output bit for
  bit the two run one client each in that order; every recorder heard the source, so no identity is one of silence.
- `make test-chain-identity` (`tests/chain_identity.sh`): the chain declared by the line against the same plugins one
  client each.
- `make test-chain-host-sabotage` (`tests/chain_host_sabotage.sh`) breaks each guard of the host's chain in a copy of
  the tree and sees the test red on the check that names it: among them an allocation in a function the cycle calls
  and one in the core's `omx_clap_chain_process`, a member's auxiliary ports not made on the head's client, the verbs not finding them by the name they have alone, or their leaving not done, a move's order never
  published, a member's bypass that reaches the head alone, `g_chain_members` gone from every site and from the
  members' walk alone (each ThreadSanitizer's red), the thread-init callback's store into the slot gone and a joining
  member left on its own slot (each red on pass, `tests/fake.clap`, saying it ran off the audio role). Four sites no
  stress turns red: `chain_order`, `chain_extract` and `chain_insert` write only atomics, so a missing lock there is no
  data race ThreadSanitizer sees (the lock keeps a walk from seeing the members half shifted; `chain_insert` was red
  while it also wrote the joining member's role, green twice, 0 races, since that role reads its head's slot); and
  `chain_end`, red while JACK's walk read `chain_run` before a lock it waited on, green twice (0 races, 40 rounds each)
  since the walk reads it under the lock it only tries (the lock keeps a walk that loaded `chain_run` just before
  `chain_end` cleared it from reading the slot `chain_end` then clears, a window of a few loads). Its drills make one
  JACK call (or the library's order) fail for one instance (a leaving member's client not made, a member named anew not stopped,
  a leaving member's client not activated, the order refused; with another head a member named anew not stopped, a
  member left out not activated, the old head not stopped) and stay green: the line answers its code, no instance is
  freed, and the output is the chain the read-back names, bit for bit. Two of them stop a member named anew that is
  linked in a client of its own before the failure (a second member named anew not stopped; with another head a member
  left out not activated): the member runs again with its links, which `jack_deactivate` drops and the rollback makes
  again. One hold keeps the test green: every add holds `g_chain_members` across its client's `jack_activate` until that
  client's thread-init callback has returned, so a callback that waits on the lock fails the add.
- `make test-parity-lv2` (`tests/lv2_parity_fixture.sh`) runs the host fixture at 96 kHz `LV2_PARITY_REPEATS` times (10
  by default), a fresh pair of hosts each time, and wants it IDENTICAL to mod-host every time: a client cycle that
  passes dry where it should have run the plugin shows only on the runs where JACK's threads collide.

### What a member costs

`bench/chain-cost.sh`: N instances of `tests/fault-0.clap` (a -20 dB pad) in one omx-clap-host, one client each
against one chain, a PipeWire of its own at 48000 Hz, quantum 128, forced; three repetitions. An Intel Core Ultra 9
285K, Linux 7.2.11, PipeWire 1.6.10, a rootless container:
SCHED_OTHER, no CPU idle hold. The medians of the three:

| N | nodes own / chain | BUSY own, us (sum) | BUSY chain, us | host CPU own, % | host CPU chain, % | RSS own, KiB | RSS chain, KiB |
|---|---|---|---|---|---|---|---|
| 1 | 1 / 1 | 2.5 | 3.6 | 2.33 | 2.00 | 7000 | 7216 |
| 2 | 2 / 1 | 6.5 | 3.3 | 3.55 | 1.78 | 7904 | 7776 |
| 4 | 4 / 1 | 9.8 | 4.5 | 5.33 | 2.22 | 9420 | 9084 |
| 8 | 8 / 1 | 12.4 | 8.0 | 8.11 | 1.89 | 13400 | 11688 |
| 16 | 16 / 1 | 20.6 | 7.9 | 8.77 | 2.00 | 23052 | 18960 |

- A member of a chain adds about 0.3 us to its node's BUSY at quantum 128 ((7.9 - 3.6) / 15), against about 1.2 us
  of callback time per client of its own ((20.6 - 2.5) / 15). BUSY is pw-top's, noisy here: one repetition of the
  chain at N=16 read 35.7 us.
- The host's CPU stays near 2 % of a core whatever the chain's length; one client each it rises with the clients, to
  a median of 8.1 % at N=8 and 8.8 % at N=16 (single repetitions 3.3 to 13.1 %).
- A member costs about 780 KiB of RSS ((18960 - 7216) / 15), a client of its own about 1070 KiB.
- Not measured here: the wake-up of each node and the cycle's end, which need RT scheduling and a held idle state.
