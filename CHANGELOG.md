<!-- SPDX-License-Identifier: GPL-3.0-or-later -->
<!-- Copyright (C) 2026 Pau Aliagas <linuxnow@gmail.com> -->
# Unreleased

Lines for the next release; the release moves them into debian/changelog and the spec.

- A sampler loads its sample every time (#351): drumkv1 and samplv1 send their worker the address of the path inside
  the patch:Set run() was handed, and the adapter wrote the next block's inputs over it, so a load whose work() ran
  after a later block's notes read a clobbered path and stayed silent (drumkv1, about one load in ten in the Zynthian
  container). The input buffers a run scheduled work from are now held until the worker has serviced that run's
  requests; the next blocks are written into one of three spare sets, the ports connected there. With all three held
  the oldest is written over and counted, `lv2_counters.inputs_overwritten`, never waited for. `make test-properties`
  arm byref: 50 loads through a pointer into the input, under a label written into every following block, each at its
  level (0 of 50 before).
- An LV2 control port with `lv2:sampleRate` reaches the plugin in Hz: its bounds and default are fractions of the rate,
  which the adapter passed on as they are. swh bandpass_a_iir's centre (0.0001 .. 0.45, default 0.112575) ran at
  0.11 Hz instead of 5403.6 Hz at 48 kHz, near silence (-58 dBFS at defaults) and unstable after a state round trip
  (-44 to -64 dBFS). The CLAP parameter is the port value; its range and default are the declared ones times the rate
  the plugin is created at: the graph's, which omx-clap-host now says through `omx_clap_lv2_rate_set`, else 48 kHz. An
  activate at another rate scales them again and calls `params.rescan(ALL)`; a value still at the default follows the
  rate, any other stays the frequency it is, held inside the range. About 16 bundles of the Zynthian
  image declare it (blop, Harmless, Helm, Larynx, Modulay, Shiroverb, the swh filters). `lv2_clap_test` srate: run()
  reads 5403.6 Hz at 48 kHz and 10807.2 Hz at 96 kHz (0.1126 before), 1000 Hz through state, a preset and get_value.
- A refusal `hosting.features.missing` names the features: the adapter's clap.log line, a new
  `omx_clap_lv2_last_refusal_detail` and omx-clap-host's add reply carry each required feature's URI the adapter does
  not offer, after the code (`resp -102 hosting.features.missing http://lv2plug.in/ns/ext/buf-size#fixedBlockLength
  http://lv2plug.in/ns/ext/buf-size#powerOf2BlockLength` for the MOD pitch shifters, 2Voices, Capo, Drop, Harmonizer,
  Harmonizer2, HarmonizerCS, SuperCapo, SuperWhammy; cabsim-IR-loader requires powerOf2BlockLength). The code itself is
  unchanged, a contract code matched whole. `lv2_host_test` and `lv2_clap_test` refusals: a twin requiring both reads
  both, in URI order; before, the code alone.
- `bufsz:powerOf2BlockLength` is handed under a fixed block at an activation whose length is a power of two: omx-clap-host
  declares the fixed block (every cycle the JACK buffer size, a change of it an activation again), so at a buffer size of
  a power of two the MOD pitch shifters (mod-devel 2Voices, Capo, Drop, Harmonizer, Harmonizer2, HarmonizerCS,
  SuperCapo, SuperWhammy, which require it with `fixedBlockLength`) and cabsim-IR-loader are admitted and run; before,
  each was refused `hosting.features.missing`. At a size that is no power of two it is not handed and such a plugin is
  refused at that activation; a running instance whose new length changes what holds is instantiated again rather than
  told the length through `options:interface`, so no plugin keeps a promise the host no longer keeps. `lv2_host_test`
  pow2 under fixed, `lv2_features_test` block.
- A `state_save` that fails answers its own code, `-110` `reply.host.state-save-failed` (plugin-hostd-protocol), where it
  answered the load's `-105` `reply.host.state-load-failed`: a folder that cannot be made, a state the plugin would not
  give, a file that could not be written. A client told a save failed no longer reads that a state would not load.
  `effects_meter_test` (the host's own effects.c), `jack_e2e` state_save into a folder under a file.
- A sample in a data directory is portable with its data root (lv2-as-clap-adapter spec §6.5, owner 2026-12-10): the
  host declares its data roots once, `OMX_CLAP_PATH_ROOTS` for omx-clap-host (one `<name>=<directory>` a line, what a
  Zynthian derives from zynthian_portable_path.py's table; plugin-hostd's workers inherit it), `omx_clap_lv2_path_roots`
  for a host of the library. A state saved into a folder stores a file under a root as `<name>/<path>` (the deepest
  root, the state's folder first), and a load resolves it under the root as it is then; an absolute path an old state
  holds loads as before. samplv1 through plugin-hostd stored `file:///.../my-data/files/Samples/tone 440.wav`, lost
  when the data root moved. `make test-properties` arm rooted: the state names "<files:User>/Samples/gain.txt", the
  moved root plays at -12.00 dB and reads the file under it, a file under no root stays absolute; two sabotage arms (no
  root found at the save, no token resolved at the restore) red. A CLAP plugin's state is its own bytes: its paths stay
  as the plugin wrote them.
- An LV2 plugin's numeric patch parameters carry their pg:group as the CLAP parameter's module and are listed in
  Zynthian's generic order (#326): display priority plus a million times the group's, highest first, ties in URI
  order. The ids stay the URIs' order. No plugin is known by name: a plugin whose TTL lacks an order is given one by a
  data bundle beside it (a manifest naming the plugin, no plugin of its own). Pianoteq 9's order, Zynthian's
  pt_ctrl_map, is such a bundle, zynthian-pianoteq-layout.lv2 in zynthian-sys; the tests carry a copy and a
  Pianoteq-shaped plugin (Volume, Condition, Dynamics, Post Effect Gain first on Main). Checked on Pianoteq 9's trial
  with the bundle: 215 parameters, the same four first, Condition set and read back, the sound moving 2.91 dB
  (`OMX_TEST_PIANOTEQ_LV2`, `lv2_clap_test`).
- The LSP samplers take their sample files through `patch_set` (plugin-hostd#417): omx-clap-host now installs
  `omx-lv2-supplements.lv2`, a data bundle on the LV2 path that lists the sample files of LSP Sampler x1 and
  Multi-Sampler as their `patch:writable` `atom:Path` parameters, which lsp-plugins' TTL omits (its generator lists a
  path port only at the top of a plugin's ports, the samples sit in port sets). The adapter reads it as the plugin's
  data bundle; jalv and Zynthian's engines read it too, and show a file controller per sample (8 for Sampler x1, 0
  before). Rendered by `tools/lv2-supplements.py` from `lv2/supplements/supplements.json`. On the Zynthian Pi, LSP Sampler
  x1 Stereo's `sf_0`: `resp -103 hosting.patch.not-writable` and silence before; `resp 0`, the note at -15.7 dBFS and
  the same after a restart (correlation 1.0000), own and chain. `make test-supplements`: the property fixture with no
  property in its TTL presents none (red), with its rendered supplement both, -12.00 dB through its file.
- A state is portable with its folder (lv2-as-clap-adapter spec §6.5, owner 2026-12-04): `state_save <dir>` stores an
  LV2 plugin's file under `<dir>` relative to it, and `state_load <dir>` resolves a relative path against the folder it
  loads from, at the restore an activate brings later too. The folder moved whole restores the same files; any other
  path stays absolute. `omx_clap_lv2_state_folder_set` names the folder. Sfizz through plugin-hostd stored
  `file:///.../snap1/...tone.sfz` and, the folder moved, played -inf dBFS after the load. `make test-properties` arm
  portable: the state names "samples/gain.txt", the moved folder plays at -12.00 dB and reads the file at its new place;
  two sabotage arms (no folder map at the save, none at the restore) red.
- omx-clap-host's note trace (#322): with `OMX_CLAP_NOTE_TRACE` naming a file, every event a plugin with a note
  input is handed is written there, one line each (omx-clap-host(1), ENVIRONMENT), so a proof reads which note id an
  expression reached. `make test-jack-mpe` (a private JACK2 on the dummy driver, desk only): an MPE lower zone, A3 on
  channel 2 and F4 on channel 3 bent one semitone apart; at 48, 96 and 192 kHz synth-poly reads TUNING -1.001953 and
  +1.001953 on the two note ids, BRIGHTNESS and PRESSURE 0.787402 on theirs; Surge XT 1.3.4 the same expressions and
  220.00 -> 207.65 Hz, 349.24 -> 370.04 Hz; synth-midi and Pianoteq 9 (LV2) the merged channel; synth-mpe the zone raw.
- An MPE zone reaches a MIDI-dialect plugin that declares no MPE as MIDI 1.0's downgrade, one merged channel (openmixer
  engine instrument hosting §5.4, D14): a member channel's notes, bend, pressure and controllers arrive on the zone's
  master channel (`omx_clap_mpe_merge`), where they arrived each on its own channel, which a one-channel plugin never
  heard. A port that declares MIDI MPE still gets every message raw. `t_mpe_midi_downgrade` (red before, eight checks);
  sabotage: the MIDI_MPE guard dropped reds "MIDI with MIDI_MPE declared".
- The in-process stage's fault trap (#319), what a host that runs plugins on its own audio thread needs before a
  third-party plugin (an LV2 through the adapter as much as a CLAP) runs there. `omx_fault_trap_install` (once per
  process) puts SIGSEGV, SIGBUS and SIGFPE handlers in (SA_SIGINFO, SA_ONSTACK, SA_NODEFER), each chaining to the one it replaced; `omx_fault_trap_thread_arm` gives the audio
  thread its signal stack. An instance's process call then runs inside a guarded region: a SIGSEGV or SIGBUS at an
  address inside that instance's own bounce mapping (its guard pages), or a SIGFPE, returns into the host
  (siglongjmp), the stage is faulted `OMX_HOSTED_FAULT_TRAPPED` for good and carries dry from that block on, and stop,
  deactivate, restart, activate and close never call the plugin again (close leaks it). Any other fault, and any fault
  outside a guarded call, goes to the previous handler or the default action: the process dies. The handler allocates
  nothing and takes no lock. `omx_clap_host_trapped` reads the signal and address, `omx_clap_host_fault_code` the
  existing word (`hosting.stability.crashed-live-on-this-rig`; the non-finite and process-error faults answer theirs).
  `omx-fault.lv2`, a -20 dB stereo pad whose run() faults on demand (its `fault` port: guard overrun, wild store,
  divide by zero), ships as test-fixture sources with the devel package (`make -f fixtures.mk lv2-fault`).
  `make test-fault-trap`, every arm in a child at 48 kHz / 128: overrun and divide CONTAINED, the faulting pad's lane
  its input bit for bit in 400 of 400 blocks after the fault, the other pad -20.00 dB of its input before and after,
  400 of 400 blocks run; the overrun's address in the faulting pad's own mapping (its upper guard page); a wild store
  and the host's own NULL store NOT contained (SIGSEGV). `make test-fault-trap-sabotage`: built -DOMX_NO_TRAP the
  overrun and divide children die by signals 11 and 8; the region test dropped, the wild store is swallowed. Red both.

- `patch_get` of a file or text property answers the value the plugin holds, not the host's last write
  (plugin-hostd#396): omx-clap-host asks the plugin (a `patch:Get` naming the property, `omx_clap_lv2_patch_text_ask`)
  and waits for its answer, up to 200 ms. The adapter reads Sfizz's answer at last: its `automate` output lists
  `patch:Message` and `sfizz:OSCBlob` and was taken for a notify port and never read, and its answer is a `sfizz:Notify`
  object, read now for a text property. Sfizz through plugin-hostd: right after `patch_set` the answer is the file it
  still plays (its default instrument), 120 ms later the new file once loaded; after `state_load` the restored file, where
  `resp 0` with no path came back before. `make test-properties` arm asked (a twin of the fixture that behaves as Sfizz),
  and three sabotage arms in `make test-properties-sabotage`.
- An instrument heading a chain hears what reaches its declared audio input, as it does in a client of its own (#310):
  the LSP Sampler and Multi-Sampler family read -12.0 dBFS at place=own and silence at place=chain on the Zynthian Pi,
  their input handed silence since #300. Only an instrument after the head (a layer) is handed silence now.
  `make test-chain-instrument` arm 7: synth-in fed 0.75 reads 0.750000 RMS own, 0.000000 heading a chain before,
  0.750000 after; heading the gain 0.075000; sabotage arm instrument-head-input red.
- An LV2 instance's worker thread sleeps until a request is scheduled (plugin-hostd#377): it waited on its semaphore
  with a 1 ms timeout (workerPollUs) and woke about a thousand times a second to find its ring empty, 2.5 times per
  48 kHz / 128 block for each LV2 plugin with a worker (sfizz, Guitarix, NAM, AIDA-X). Every push posts the semaphore,
  so it now waits on the post alone; an instance whose semaphore could not be made still polls. lv2/tests/lv2_run_test's
  `worker sleeps` arm: 0 wake-ups in 200 ms idle (188 with the timed wait put back), and a request after the sleep is
  worked at once.
- `omx-clap-host --capabilities` says how many members a chain holds, `chain_members=64` (OMX_CLAP_CHAIN_MEMBERS_MAX),
  so plugin-hostd opens a next chain where one is full instead of having the 65th member refused (plugin-hostd#390).
- An instrument may head a chain (#300), and two may share one (a layer): a synth followed by its effects runs in one
  client. The library takes a member of no main input, its output summed with what reaches it at the wider width, and a
  cycle of no input port; omx-clap-host feeds the head's midi_in to every instrument of the chain and hands an
  instrument's declared audio input silence. An LV2 plugin of class lv2:InstrumentPlugin now has the CLAP feature
  instrument (it had audio-effect), as the scan reports it.
  `make test-chain-instrument`: synth -> x 0.1 reads 0.05567 RMS (-25.09 dBFS), two synths layered 0.11133; the line
  answered -902 before.
- MIDI 2.0 into the one note translation layer (plugin-hostd#363): `omx_clap_ump_in_ids` / `omx_clap_host_ump_in`
  read a Universal MIDI Packet through the same note ids and MPE zones as MIDI 1.0. Message type 2 is read as its MIDI
  1.0 bytes; message type 4 by the plugin's dialect: CLAP gets notes with their 16-bit velocity whole, per-note pitch
  bend as TUNING, poly pressure as PRESSURE and per-note controllers #1, #7, #10, #11 and #74 as VIBRATO, VOLUME, PAN,
  EXPRESSION and BRIGHTNESS on the note's id, channel bend and pressure at 32 bits (per note in an MPE zone); MIDI2
  gets the packet unchanged; MIDI and MIDI_MPE get the standard downgrade (`omx_clap_midi1_from_midi2`), what has no
  MIDI 1.0 form counted unmappable. tests/clap_stage_test t_ump, closed form at 6 rates, no RT allocation;
  `make test-ump-sabotage` reds it six ways (note id lost, velocity cut to 7 bits, 32-bit controller cut, downgrade
  sending velocity 0, per-note bend off its frame, message type 2 misread).
- omx-clap-host reads MIDI 2.0 (plugin-hostd#363): `--ump-input=<off|alsa|jack>`, its default `$OMX_CLAP_UMP_INPUT`
  (how a worker plugin-hostd starts gets it). `alsa`: one ALSA sequencer client in UMP MIDI 2.0 mode, a port
  `effect_<N>` per instance and no `midi_in`; a reader thread dates each packet in JACK's clock and a lock-free ring
  hands it to the audio thread, which places it on its frame one period late (`src/ump_input.h`). `jack`: `midi_in` of
  PipeWire's `32 bit raw UMP` type. `note_input` answers `alsa-seq:<client>:<port>` or `midi_in`: one place only.
  Built with alsa-lib >= 1.2.10 when pkg-config finds it (`ALSA=0` drops it). tests/ump_input_test (closed form);
  `make test-jack-ump-pw` (PipeWire, frames exact) and `make test-jack-ump-alsa` (desk: jackd dummy, a virtual UMP
  device, frames within 1 of the schedule at 48 kHz): per-note bend +24 on its note id 480 frames after the note on,
  velocity 0xabcd and 32-bit values uncut, the MIDI dialect downgraded, MIDI 2.0 word for word.
  In a chain (#300) a member hears its head's packets at the head's frames, and its own port is left unread while it is
  one, as with JACK MIDI it hears the head's midi_in: `make test-jack-ump-alsa`'s chain arm, the sequence played into a
  MIDI 2.0 head's port and its CLAP layer's, the layer logs every packet once at its frame; red with the layer fed
  nothing (an empty log) and red with the layer reading its own port too (every event twice).
- A modulation or a gesture is a record of its own kind (#287): the CLAP event type rides in the record's padding (0 a
  plain value) and the stage's event sink builds that event with the plugin's cookie, where the instance kept 512 tags
  (8 KB) to rewrite a value event when the plugin read it. `omx_clap_param_push_kind` and `omx_hosted_queue_push_typed`
  are the typed pushes; `struct omx_clap_param_tag` is gone and `struct omx_clap_param_in` keeps the stage's list only.
  tests/clap_stage_test: a typed record becomes its kind with its cookie, a plain write in the same slot a lap later is
  a value (red with the type left in the slot); tests/clap_host_test's modulation and gesture arms go red with every
  record a value. openmixer's default strip as one linked CLAP: 67 384 -> 59 192 B of heap per lane at 48, 96 and
  192 kHz.
- An instance keeps its parameter contract at the symbols' own length (#285): rows of id, unit, scale, step and the
  symbol's offset, the symbols packed after the fingerprint, where it kept a 64-byte symbol field per parameter.
  omx_clap_host_param_meaning answers the same entry, byte for byte (tests/clap_host_test's contract arms; with every
  offset 0 they go red). openmixer's default strip as one linked CLAP (193 parameters): 78 184 -> 67 384 B of heap
  per lane at 48, 96 and 192 kHz. `struct omx_clap_instance.contract` is now `struct omx_clap_contract_row *`, the
  library's own; `omx_clap_host_param_by_symbol` (new, OMX_CLAP_CORE_0.38) is how a host finds a parameter by its
  contract symbol, as mod-host's effects.c now does.
- The output clamp only reads a leg already inside its ceiling (#283): one integer pass over the bits (|x| <= c
  exactly when the magnitude's bits are at most c's; a NaN's and an infinity's are above), which -O2 vectorizes, and
  the clamp's own pass only when a sample is past it. Bit-identical: tests/hosted_clamp_test adds legs inside the
  ceiling (left as they were) and one sample past it or one NaN at every position of legs of 1 to 131 frames (clamped,
  the rest untouched); with the scan answering "inside" always it goes red. tests/hosted_cost_bench, stereo:
  0.931 -> 0.711 ns per sample (the clamp's share 0.366 -> 0.144). openmixer's default strip as one linked CLAP,
  callgrind at 48 kHz / 128: 109 242 -> 108 354 Ir per lane-block.
- The bypass dry-path delay copies blocks, not samples (#279): the ring holds a block of slack beyond the delay
  (frames + 1 + max_block), so a block is written whole and read whole, two copies per channel, where it was one sample
  and one modulo at a time on every block of every latent instance, bypassed or not. Bit-identical: the stage and host
  tests' alignment arms hold, and go red with the read moved one frame. openmixer's default strip (native stages + the
  11 included FX bypassed), callgrind at 48 kHz / 128: 121 597 -> 107 836 Ir per lane-block (-11 %), +3 KB of ring per
  lane. A block longer than the slack runs in pieces no longer than the delay. `omx_clap_bypass_delay_set_slack`,
  `omx_clap_bypass_delay_floats_slack`; `omx_clap_bypass_delay_set` is the no-slack form.
- An instance holds what its plugin declares (#277, ABI 23): the auxiliary ports of each side, their channels, the note
  input's block storage and ids, the note output's ring and the meter declarations are sized from the plugin's own
  description, at open, never to the limits (64 auxiliary ports of 64 channels a side, a note input every plugin may
  have). The limits still refuse a plugin past them; they size nothing. Each side's auxiliary ports are one block. A
  2-in/2-out instance with no note port takes 45 552 B of heap with its plugin's own state, against 293 776 B before
  (struct omx_clap_instance 269 856 -> 22 088 B, struct omx_clap_stage 86 176 -> 6 112 B, held under 8 KiB by a static
  assert). openmixer's linked keyed-gate + eq8 + comp lane: 859 912 -> 117 612 B of heap, 33 -> 37 allocations (one
  block per side-chained plugin's input and one for its meters); 96 lanes 82.6 -> 11.3 MB of heap, 45.6 -> 12.5 MB RSS. A stage of its own binds the storage it
  uses: `omx_clap_stage_aux_store`, `omx_clap_aux_in_store`, `omx_clap_stage_note_store`; a note with no store is
  counted dropped. `make test-footprint` (in test-stage) measures the heap through a malloc family the test defines and
  fails the core built with OMX_CLAP_SABOTAGE_FIXED_CAPACITY; omx_clap_host_run still allocates nothing.

- CI: a pull request into devel, and a dispatch off main, builds against the staging channel in every job and the
  release dry run, the condition plugin-hostd's own ci.yml uses; the staging-provenance guard allows a staged package
  under it alone (#234).
- Nothing of plugin-hostd is fetched, built, sourced or run here any more, the layer above this one (#277: the fetch of
  its tree made the n20 wave's build order a cycle with plugin-hostd#358). The end-to-end tests speak the line protocol
  through tests/lib/protocol_client.sh, the protocol's own python3-plugin-hostd-client from a shell, never
  plugin-hostd-tests' lib/protocol.sh; the pin and chain tests behind plugin-hostd's daemon (hostd_pin_e2e.sh,
  hostd_chain_e2e.sh) moved to plugin-hostd, run there against the installed host, and omx-clap-host-tests installs the
  fixtures they load (fake_state.clap, fault-0.clap, clap_layout_pin). .github/plugin-hostd.sh, PLUGIN_HOSTD_BRANCH,
  PLUGIN_HOSTD_DIR, PLUGIN_HOSTD_TESTS_LIB, PLUGIN_HOSTD_VERBS_DIR, the hostd arm of the chain sabotage and the plugin-hostd
  RPM and DEB builds of the package jobs are gone; make test-no-hostd-build-dep refuses each of them back.
- omx-clap-scan reads a plugin's `clap.mini-curve-display/3`: the curve count and each curve's axis names, in `--json` (`curves`) and `--fields`, a count past 4096 refused whole; a panel display of source curve whose `curve_index` names no curve the plugin draws carries `curve: {refused: "no-such-curve", count}` (#244).
- `org.openmixer.control-layout.draft/1`, the cut-down shape OpenMixer would propose to CLAP as `clap.control-layout/1`
  (sections, controls, displays; no family, roles, placement defaults, label keys or fingerprint), is declared in
  `src/omx_clap_ext.h` and pinned by `make test-panel-abi`. omx-clap-scan reads it against what the plugin offers
  (`clap.params`, `clap.meters/1`, `clap.mini-curve-display/3`, `clap.gain-adjustment-metering`), keeps what a host may
  draw and names every entry it leaves out with its reason (`controlLayout` in `--json`, a count line in the listing);
  `tests/clap_scan_test.c:layout_checks` holds one entry per rule (#249).
- The window tests hold that a floating window's plugin is never asked clap.gui `set_transient`: `tests/fake_gui.c` logs the call, and `make test-jack-window` (X11 floating) and `make test-jack-window-wl` (Wayland, and the build with no X11) require none (#247).
- docs/panel-description.md: how any host reads `org.openmixer.panel-description/1` (when, the five tables, the 4096 limit, the reader's rules, visibility, display sources, what never to assume, the fallback), linked from the README and the extension's row (#252).
- The resource hints are read before any instance (#254): `omx_clap_host_file_resource_hints` and
  `omx_clap_host_entry_resource_hints` ask the entry's factory `org.openmixer.resource-hints-factory.draft/0`
  (omx-contract#268) by plugin id and never call `create_plugin`; at create the factory answers first and the instance's
  `org.openmixer.resource-hints.draft/0` only where the entry offers no factory, as omx-plugins' faces still do. The LV2
  adapter's entry offers the factory per bundle from the TTL's `omxres:` properties. Both are judged by the same codes.
  tests/resource_hints_test.c counts the fixture's create_plugin calls; test-resource-hints-sabotage gains three arms.
- `make test-transport-sabotage` sends the sabotaged run's output to `build/transport-sabotage/log`, requires its
  torn-record FAIL line there and prints an `ok   sabotage caught` line, so a green `make test` prints no FAIL line (#228).
- The vocabulary pass: omx-clap 0.35.1 (#221) and V23d on devel (#223) merged into the wave, nothing of the 0.35 line
  dropped. Every domain stays at the package version, 0.M.m until 1.0 (owner 2026-11-25), so #221's return to 1.0.0
  and 2.18.0 is not taken. <omx-clap-host/omx_clap_host_verbs.h> left with the verbs (R5).
- What omx-clap-host shares with plugin-hostd-protocol is that package's (ruling R5, plugin-hostd-protocol#67): the domain
  host (HOST_REPLY_CODES, HOST_TRACK_KINDS, HOST_EVENTS, with their catalogs), HOSTING_VERB_HOSTS (now its domain
  hosting-verb) and the verbs this host answers (now PLUGIN_HOSTD_PROTOCOL_SHARED_VERBS and
  PLUGIN_HOSTD_PROTOCOL_CLAP_HOST_VERBS of its domain plugin-hostd-protocol) leave this tree word for word:
  contract.d/host, data/hosting/verb-hosts.json, the two verbs items of the omx-clap domain, the reply.host.* entries of
  catalogs/ and the render src/omx_clap_host_verbs.h are gone, and omx_clap_vocabulary.h and omx-clap-vocabulary.{js,d.ts}
  no longer carry the host words or the verb hosts. The omx-clap domain keeps OMX_CLAP_REPLIES and OMX_CLAP_REPLY_TYPES and
  states no x-requires. The sources include <plugin-hostd/plugin_hostd_protocol_host_verbs.h> and
  <plugin-hostd/plugin_hostd_protocol_vocabulary.h>, every macro as it was; the tests read the verbs and the host words
  from plugin-hostd-protocol's installed contract (PROTOCOL_DOMAINS: a checkout's contract.d, or omx-contract's contract
  directory), which the build requires by name (plugin-hostd-protocol-contract), as omx-clap-contract does. make
  host-verbs-contract reads both packages' contract directories as one, so a word declared by both is refused
  (contract.item.duplicate), and tests/no_protocol_copy.py refuses a verbs item, a rendered verb table or an item of the
  domains host and hosting-verb coming back. No alias, no second read.
- The replies of note_input, note_drops and note_out_drops are plugin-hostd-protocol's: its table's reply_forms types them,
  their one home, so OMX_CLAP_REPLIES drops them and types idle_hold alone. tests/host-replies-check.py holds
  HOST_FIELDS_NOTE_INPUT, HOST_FIELDS_NOTE_DROPS and HOST_FIELDS_NOTE_OUT_DROPS to the table's names and types, and
  refuses one of them typed here again (a reply with two homes).
- No hand-kept version floor (owner ruling 2026-11-24): packaging/deps.txt is gone, the
  spec, debian/control and omx-clap.pc name every dependency without a version; what a package needs at run time is
  generated (sonames, ${shlibs:Depends}, = its own version). The data files state no `requires` (their only entry was the
  omx-contract-schema floor) and the omx-clap domain's info.x-requires is the list of names ["host"]. omx-clap-scan opens
  the scan domain with no floor (omx_domain_open without a version, omx-contract's wave). tests/build-floors.sh and the
  schema floor of code-text-check are gone; tests/no_floors_check.py (make test-no-floors) refuses a floor coming back.
- The hosting codes have one home, the domain hosting (contract.d/hosting/hosting.json, shipped in omx-clap-contract at
  <contractdir>/hosting/): the 19 HOSTING_*_CODES items left data/ (data/hosting.json keeps HOSTED_STAGE_LIMITS,
  data/hosting/ keeps HOSTING_VERB_HOSTS), and omx-contract's reader refuses a second copy (contract.item.duplicate). Each
  code carries its doc (the 54 that had none were written) and its English text, each item its impl links as x-source
  (omx-contract#215). clap_host_limits.h and omx_clap_vocabulary.h render from it through --with-domain; the idle and
  window codes' TypeScript module is the new omx-clap-hosting-codes.{js,d.ts}, and omx-clap-hosting.{js,d.ts} carries
  HOSTED_STAGE_LIMITS alone. tools/render-domain.py and make render-domain are gone: the domain is edited by hand, and
  make check-domain holds it to the newest release that carries it (omx-contract domain check). A reader of the codes
  from omx-clap's data (plugin-hostd's tests/verbs_declared.py) reads the domain instead (#156).
- OMX_PARAM_CONTRACT_UNIT_IDS maps dbPerOct to dBPerOct and dbPerS to dBPerS, omx-contract's renamed PARAM_UNITS ids
  (a unit id is camelCase, "/" reads "Per"; omx-contract#198, ruling 2026-11-23), no alias. param_info answers the
  standard id through the new omx_clap_param_unit_id (plugin-hostd#215 D1).
- The parameter contract's unit codes are omx-clap's: the domain omx-param-contract (shipped in omx-clap-contract)
  holds OMX_PARAM_CONTRACT_UNITS, the 29 codes omx-contract released plus 260 dbPerOct, 261 dbPerS, 262 dbtp, 263 lu,
  and OMX_PARAM_CONTRACT_UNIT_IDS, each token's standard unit id (the PARAM_UNITS const: dB, Hz, deg, dB-oct). They
  render <omx-clap-host/omx_param_units.h> (guard OMX_CLAP_PARAM_UNITS_H, the defines and rows of omx-contract's header)
  and <omx-clap-host/omx_param_unit_ids.h> (OMX_PARAM_UNIT_IDS(X), X(code, token, id)); omx_clap_ext.h includes the
  first instead of <omxcontract/omx_param_units.h>. Floors: omx-contract 3.22.0 (the chain-3 release: PARAM_UNITS_CLAP_ENCODED, and its own copy of the sheet and header gone).
- The replies of note_input, idle_hold, note_drops and note_out_drops are typed and named (#49): OMX_CLAP_REPLIES of
  the omx-clap domain gives each as resp 0 and name:type per field, plugin-hostd-protocol's reply form, each type an
  arg_type of the protocol's table or one of OMX_CLAP_REPLY_TYPES (hold, microseconds); both items are read at run time
  and render nowhere. Each builder writes its reply with HOST_FIELDS_FMT(HOST_FIELDS_<VERB>) of src/host_verbs.h, the
  declared fields by name, and tests/host-replies-check.py holds the two together and to each verb's x-reply. The
  replies of param_info, remote_pages and remote_page_get are plugin-hostd-protocol's to type (host-dispatch.h writes
  them), and so is property_list's beside property_info and property_get; audio_ports' follows.
- The real-time gate is omx-dsp's omx-rt-gate (spec 7.13): make test-rt-gate judges the core's and the LV2 adapter's
  units from the host roots they derive (eight audio fields, and respond handed to work() as the worker root), each
  declared root required among them; test-rt-gate-control and test-rt-gate-sabotage hold the gate's own arms; all three
  run in CI with make test's plain group. tests/rt_reach.py and the Makefile's four grep scans are gone. make install
  ships the core's call graphs in the -devel package ($(datadir)/omx-clap/rt-gate/graphs) for a plugin's run to join.
  Audio-path fixes the gate found: the LV2 log formats with its own printf (never
  vsnprintf), the URID lookup never allocates, the thread pool reads its thread id without a system call and no helper
  claims on the requesting thread's CPU.
- omx-clap-host gives an embedded window's plugin its scale again (clap.gui `set_scale`) while the window exists, when the screen's `Xft.dpi` resource changes; never a floating window's (#229). `request_show` before the plugin has a window answers false, now held by `tests/window_test.c` (#230).
- A chain joins members of different widths (#232, zynthian-sys#42): a mono member feeds both channels of a stereo
  one, a stereo member is summed L+R into a mono one, as JACK links ports of two widths, and a width change between
  neighbours is never refused; a mono head takes stereo members, and its node carries the last member's outputs
  (`out_2`). `omx_clap_chain_process_ports` (version node OMX_CLAP_CORE_0.34) runs a chain between ports of the widths
  its ends have; `--capabilities` adds `mixed_width` (docs/chain.md, Widths).
