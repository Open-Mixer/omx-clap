<!-- SPDX-License-Identifier: GPL-3.0-or-later -->
<!-- Copyright (C) 2026 Pau Aliagas <linuxnow@gmail.com> -->
Building omx-clap-host
======================

make [PROTOCOL_DIR=<plugin-hostd-protocol checkout>] [CLAP_CFLAGS=-I<clap headers>] [JACK_DIR=<jack install tree>]

The protocol is plugin-hostd-protocol's `libplugin-hostd-protocol.so.0`, linked
as a shared library, with its headers and the declaration of plugin-hostd's
verbs (`plugin-hostd-protocol/verbs.h`): from `pkg-config
plugin-hostd-protocol` when it is installed (the plugin-hostd-protocol-devel
package), otherwise from `PROTOCOL_DIR` (default `../plugin-hostd-protocol`), a
checkout where the library is built if missing and whose path becomes the
binary's rpath. The layout pin's
serialisation is plugin-db's header `plugin-db/pin.h`: from `pkg-config
plugin-db` (the plugin-db-devel package). The verbs the host answers past mod-host's are this
tree's own, declared in `contract.d/omx-clap/omx-clap.json` (below). The CLAP
headers come from `pkg-config --cflags clap` (Fedora `clap-devel`) or `CLAP_CFLAGS`.
JACK's headers and library come from `pkg-config jack` (the
pipewire-jack-audio-connection-kit-devel package) or, when that is absent,
from `JACK_DIR/include` and `JACK_DIR/lib`, the latter also becoming the
binary's rpath; `JACK_DIR` defaults to `../jack-dev`. A plugin's own window
(`show_external_ui`, `-S`) over Wayland (#329) needs no library in the host:
the plugin opens its own connection to the compositor, so every build has it.
Over X11 it needs xcb, found by `pkg-config xcb` (Fedora `libxcb-devel`, Debian
`libxcb1-dev`); without it, or with `X11=0`, the host builds all the same and
shows Wayland windows alone. `make test-jack-window-wl` checks such a build too,
`build/nox11/omx-clap-host`, the one `X11=0` makes. The MIDI 2.0 input from
the ALSA sequencer (`--ump-input=alsa`, plugin-hostd#363) needs alsa-lib 1.2.10
or later, found by `pkg-config alsa` (Fedora `alsa-lib-devel`, Debian
`libasound2-dev`); without it, or with `ALSA=0`, the host builds all the same
and refuses `--ump-input=alsa` at start. `ALSA_CFLAGS` and `ALSA_LIBS` on the
command line point the build at headers and a library pkg-config does not know.

    make test CLAP_TEST_PLUGIN=<some>.clap

builds `libomx-clap.so.1`, checks its exports and the libraries it needs
(`tests/exports.sh`), links `tests/core_link_test.c` to the installed library
and runs it with the defaults, and runs the lifecycle test against a plugin without jack, and against
`tests/fake.clap`, a plugin built for the test that carries the port
layouts the host refuses and a passthrough with a latency, and against
`tests/fake_synth.clap`, a synth whose notes are exact to the sample.

    make test-socket

runs `tests/socket_e2e.sh`: the host in a private namespace and PipeWire, its
command socket against `tests/socket_conformance.py` (a command of exactly
the 1024-byte receive buffer, several commands in one write, one command over
many writes, clients that leave mid-command, the size limit and a random
chunking fuzz). What it checks is the protocol library the host links, which
must carry mod-audio/mod-host#113 (the OpenMixer build of it does); CI runs it.

    make install-tests DESTDIR=<root> PREFIX=/usr

puts the fixtures a program that drives the worker tests itself against
(`fake.clap`, `fake_compressor.clap`, `fault-14.clap`, `jack_meter_source`
and `jack_identity`; for the MIDI 2.0 input, `fake_event_log.clap`,
`jack_ump_probe`, `ump_log_check.py` and, in a build with alsa-lib,
`ump_seq_send`) in
`<PREFIX>/libexec/omx-clap-host/tests`; the omx-clap-host-tests package carries them.

    make install-fixtures DESTDIR=<root> PREFIX=/usr

puts the sources of the fault fixtures and of the worker-gain LV2 bundle, with
`fixtures.mk` that builds them, in `<PREFIX>/share/omx-clap/fixtures`;
`omx-clap.pc` names it (`pkg-config --variable=fixturesdir omx-clap`)
and omx-clap-devel carries it. A consumer's tests build them into a
directory of their own:
`make -f <fixturesdir>/fixtures.mk FIXTURES_OUT=<dir> fixtures lv2-worker-gain`
(`make test-fixtures-install` checks it from a scratch prefix).

    make test-jack CLAP_TEST_PLUGIN=<omx-delay>.clap

runs `tests/jack_e2e.sh`: the host over jack inside a PipeWire of its own
(a private user, net and pid namespace, its own runtime dir, torn down on
exit), every command over the socket and the graph read back after each
one. The PipeWire of the session that runs it is never touched.

`test-jack`, `test-identity` and `test-scan` load omx-delay, a plugin of
omx-plugins, which this repository's CI does not install: they run on a desk
only and are the rows of `tests/desk_only.tsv` (the Makefile's `DESK_ONLY`),
each with its reason and the narrowest piece of it CI runs:
`make test-jack-fake-arms` (`tests/jack_e2e.sh` with `CLAP_TEST_PLUGIN=-`,
every step but the omx-delay arm), `make test-identity-lv2` (the same script
on this tree's fixture bundle) and `make test-scan-fake` (the scanner on every
input but omx-delay). `make test-ci-runs-test-list` fails on a desk-only
target with no row, no reason, or a piece no CI step runs.

    make test-jack-synth

runs `tests/jack_synth_e2e.sh` in the same kind of namespace: the host with
`tests/fake_synth.clap`, MIDI played into `effect_<N>:midi_in` by
`tests/jack_synth_probe`, the level that comes out of `out_<k>` measured
before the note, at two velocities and after the note off, and the layouts
the host refuses.

    make test-ump-input test-ump-sabotage

run the MIDI 2.0 input's closed-form tests (plugin-hostd#363):
`tests/ump_input_test` (a packet's place in its JACK cycle, JACK's time to a
frame, the ring drained into the note layer: a per-note bend on its note id at
its frame) and every guard of `t_ump` in `tests/clap_stage_test.c` broken in a
copy of `include/omx-clap/stage.h` and seen red.

    make test-jack-ump-pw

runs `tests/jack_ump_pw_e2e.sh`: the host with `OMX_CLAP_UMP_INPUT=jack` in a
PipeWire of its own, three instances of `tests/fake_event_log.clap` (the CLAP,
MIDI and MIDI 2.0 dialects), and `tests/jack_ump_probe` writing nine MIDI 2.0
packets into their `midi_in` ports of PipeWire's raw UMP type; what each plugin
was handed is read back value for value and frame for frame
(`tests/ump_log_check.py`).

    make test-jack-ump-alsa [JACK2_LIBDIR=<dir>]

runs `tests/jack_ump_alsa_e2e.sh`, on a desk (`tests/desk_only.tsv`): jackd
with the dummy driver, the host with `OMX_CLAP_UMP_INPUT=alsa`, the same three
loggers read from their ports on the host's sequencer client, and
`tests/ump_seq_send`, a virtual UMP MIDI 2.0 device, scheduling the same nine
packets on a queue of its own; each event's frame is checked against the time
the device played it at. It needs `/dev/snd/seq` on a kernel that takes UMP
clients (6.5 or later) and jackd; `JACK2_LIBDIR` names a directory of links to
jack2's `libjack.so.0` and `libjackserver.so.0` alone, where the default ones are
PipeWire's.

    make test-jack-transport

runs `tests/jack_transport_e2e.sh` in the same kind of namespace: the host
with `tests/fake_transport.clap`, a probe that keeps the transport it is
handed as read-only parameters; `set_bpm`, `set_bpb`, `transport` and
`transport_sync` and what the probe reads after each, then the host with
`-t` while `tests/jack_transport_ctl` locates, starts and stops the JACK
transport.

    make test-jack-notes-out

runs `tests/jack_notes_out_e2e.sh` in the same kind of namespace: one note
played into `effect_<N>:midi_in` of the fake arpeggiators of
`tests/fake_synth.clap` and of the LV2 `omx-midi-echo` fixture by
`tests/jack_notes_out_probe`, and every message read off
`effect_<N>:midi_out` at its frame, in the same cycle.

    make test-jack-meters

runs `tests/jack_meters_e2e.sh` in the same kind of namespace: the host with
`tests/fake_compressor.clap` fed a constant input by `tests/jack_meter_source`,
`monitor_output` on every symbol its meters derive and on some they don't,
the `output_set` lines of the feedback socket against the values the input
makes, the standard gain adjustment alone and bypassed, and the plugin whose
meters clash refused.

    make test-xrun-report test-xrun-report-sabotage

runs `tests/xrun_report_test.c`, the values of when the `xruns <count>` line is
due (a first xrun at once, a second's wait, the lines folded, the count of four
threads whole), and each of three guards broken on purpose and seen red;

    make test-jack-xruns

runs `tests/jack_xruns_e2e.sh` in the same kind of namespace, with the host
under `tests/jack_xrun_shim.so`, which calls the xrun callback the host
registered (PipeWire's libjack calls it only when the driver reports an xrun,
and a private daemon with no sound card never does): the callback registered
before its client is active, no line without an xrun, `xruns 1` at once, two
lines a second or more apart carrying the count so far; `make
test-jack-xruns-sabotage` breaks each guard of `src/effects.c` in a copy and
requires the check that names it to go red;

    make test-jack-kept

runs `tests/jack_kept_e2e.sh` in the same kind of namespace: a host nobody
connects to opens one inactive client, keeps it until it ends, and closes it
when its server ends, so that the first plugin runs in the next server;
`JACK_KEPT_SERVER=jackd` runs it against a jackd with the dummy driver. Its
guards are broken by `make test-jack-xruns-sabotage` too;

    make test-jack-info

runs `tests/jack_info_e2e.sh` in the same kind of namespace: `track_info`
read back byte for byte by the fake plugin through `clap.track-info`, the
names and colours that are refused, both remote pages of the fake with the
slots `param_set` would refuse written `-`, `remote_pages_changed` on the
feedback socket when the fake calls the host's `changed`, `param_info` (`-511`
with no parameter contract; with `FAKE_CONTRACT=good` the contract's unit,
scale, range, default, step and symbol; with `FAKE_CONTRACT=fingerprint`
`-511` and the broken rule in the host's log), and every call of the plugin
on the thread that ran `init`.

    make test-jack-window

runs `tests/jack_window_e2e.sh` in the same kind of namespace, with an Xvfb
of its own on a private `/tmp`: `tests/fake_gui.clap`, a plugin whose window
opens its own connection to the display and lives on a timer and that
connection's descriptor, is shown embedded in the host's window titled with its
name, its timer and descriptor served on the host's tick, its `request_resize`
resizing the host's window and the host's window resized (xdotool) becoming its
`set_size`; a new `Xft.dpi` resource on the screen (xprop) becoming its
`set_scale` 2.0 once, while its window exists (#229); hidden and shown again
without a second `create`; removed while
open, after which the host holds no connection to the display; shown floating
by `-S`; and refused `hosting.window.no-display` with `DISPLAY` unset or naming
no server, the plugin never asked to create a window and its audio still
running. A plugin with no `clap.gui` is refused `hosting.window.unsupported`.
Needs Xvfb, xdotool, xprop and ss besides PipeWire.

    make test-jack-window-wl

runs `tests/jack_window_wl_e2e.sh` the same way with a headless weston
(`--backend=headless-backend.so`) beside the Xvfb: `tests/fake_gui_wl.clap`,
the same fixture built with a Wayland window too (an xdg-shell toplevel on a
connection of its own), is shown over Wayland when both displays are named,
never asked for an X11 window; weston configures and draws its toplevel and its
scene graph (`weston-debug scene-graph`) holds it, titled with the plugin's
name, until it is hidden; the host holds no connection of its own to either
display. With `FAKE_GUI_NO_WAYLAND=1` the same plugin is embedded over X11;
with neither display, or none that answers, the show is refused
`hosting.window.no-display` and no window is created. Needs wayland-client and
wayland-protocols (Fedora `wayland-devel`, `wayland-protocols-devel`) to build
the fixture, and weston besides the X11 test's tools.

    make test-jack-params

runs `tests/jack_params_e2e.sh` in the same kind of namespace: the mover
(`tests/fake_mover.clap`) takes hold of its level on its eighth block, moves
it to 0.75 and lets it go, and the feedback socket carries `param_gesture
begin`, `param_set 0.75` and `param_gesture end` in that order, once; a value
the controller sets is not echoed. With `FAKE_MOVER_FLOOD=300`, more values
than the ring holds between two ticks, the last line of each parameter is
what the plugin holds; with `FAKE_MOVER_HELD=1` as well the flood comes while
level is held, the ring has no room for the gesture's end, and the feedback
still closes the gesture, once. `make test-fake` drives the same plugin through the
library: the events in order, a modulation the plugin hears with its set
value unchanged, the host's gestures around a write, the plugin's text,
`params.rescan` of the info and of everything, `params.clear`, and the ring's
drops counted.

    make test-jack-pin

runs `tests/jack_pin_e2e.sh` in the same kind of namespace: `pin_expect` with
the layout pin `tests/clap_layout_pin` computes for `tests/fake.clap`, the
plugin that matches loaded, activated and processing, the same binary started
with another parameter default (`FAKE_LAYOUT_DEFAULT`) refused with no
activate and no process in its `FAKE_LOG`, a pin for another instance leaving
this one alone, and a scheme the host does not know refused.

The same behind plugin-hostd (`require_pins 1`, this host its CLAP worker,
`pin_set` with the true layout and with another, an unpinned plugin and a
wrong binary digest) is plugin-hostd's test, `tests/clap-host/hostd_pin_e2e.sh`
there, run against the installed omx-clap-host and the `clap_layout_pin`
omx-clap-host-tests installs: plugin-hostd is the layer above this one, and
nothing of it is built, sourced or run here (`make test-no-hostd-build-dep`).
The end-to-end tests speak the line protocol through `tests/lib/protocol_client.sh`,
the protocol's own client (python3-plugin-hostd-client) from a shell.

    make test-identity MOD_HOST=<mod-host> CLAP_TEST_PLUGIN=<omx-delay>.clap [LV2_DIR=<dir with omx-delay.lv2>]

runs `tests/clap_lv2_identity.sh` in the same kind of namespace: the LV2
twin of omx-delay through mod-host and the CLAP twin through this host,
the same parameters on both, one deterministic input fed to both from
the same cycles by `tests/jack_identity`, the outputs compared bit for
bit with `cmp`; then both bypassed, compared again and the CLAP side
compared to its input. It prints the sample counts and, on a difference,
the first differing sample.

    make test-scan CLAP_TEST_PLUGIN=<omx-delay>.clap

runs `tests/clap_scan_test`: `omx-clap-scan` against `tests/fake.clap`, a
`tests/crash.clap` whose entry point aborts, a file that is no library, a
directory walk, a bundle directory holding one object under another name and
one holding two, and a path that can't be read.

    make clap-coverage

runs `tests/clap_coverage.py` on the machine's own CLAP plugins, `/usr/lib64/clap` and
`/usr/lib/clap`: `omx-clap-scan` lists each file's plugins, then each plugin is added on this
tree's `omx-clap-host` in a private namespace with a PipeWire of its own and a null sink, a fresh
host per 20 plugins and after any crash or hang, 10 s per reply. Under `build/clap-coverage/` it
writes `plugins.tsv` (one row per plugin, or per file whose scan failed), `host.tsv` (hosted, the
refusal's hosting code, or a crash or hang), `missing.tsv` (the extensions a hosted plugin asked
for that the host did not offer, from the host's `extension not offered: <id>` log lines),
`coverage.tsv` and `coverage.md` (hosted N of M, refusals by code, crashes and hangs by file, and
per extension of the installed CLAP headers how many plugins asked for it). Missing extensions are
measured for hosted plugins only: a refused plugin ends before the host says them. It is not part of CI.
`make test-clap-coverage-self`, part of `make test` and of CI, runs its rules against a fake host
and breaks each once, seen red.


The core library
----------------

The CLAP hosting core, everything that runs a plugin except the jack plumbing and
the mod-host verbs, is a shared library of its own, `libomx-clap.so.1`, so that
a program that hosts CLAP plugins in its own process runs the same core. omx-clap-host
and omx-clap-scan link it; a program that hosts plugins in its own process links the same file.

    make install-lib [PREFIX=/usr LIBDIR=/usr/lib64]

installs the library, `omx-clap.pc`, the headers under
`include/omx-clap/` and the export list. `pkg-config --cflags --libs
omx-clap` builds a program against it; `tests/core_link_test.c` is one, linked
to the `.so` alone. The library names no jack, no socket and no protocol library.

- `hosted_stage.h`, `omx-clap/stage.h`: the RT body, inline, so the caller's own RT thread
  runs it without a call through the library. The layout of `struct omx_hosted_stage`,
  `struct omx_clap_stage` and `struct omx_clap_instance` is therefore part of the ABI.
- `omx-clap/host.h`: the control thread's side, the exported functions, `omx_clap_host_*`.
- `omx-clap/host_limits.h`: the codes of the idle and window dimensions, rendered from
  the hosting domain, `contract.d/hosting/hosting.json`, and committed here; never
  edited by hand. The refusal codes are this tree's, declared in that domain (their
  one home) and rendered as `omx-clap/vocabulary.h` (committed, installed beside it,
  never edited by hand): `omx-clap/host.h` names the core's as `CLAP_HOST_CODE_*`.
- `hosted_stage_limits.h`: every number the core reads, as `OMX_HOSTED_STAGE_<FIELD>`,
  the LV2 worker's two included; rendered from `data/hosting.json` and committed here,
  never edited by hand.
- `omx-clap/ext.h`: the openmixer vendor extension a plugin serves through `get_extension`,
  `org.openmixer.declaration/1`, `org.openmixer.param-contract/1` and
  `org.openmixer.panel-description/1`, as exact C structures. Header only: the library exports nothing
  for it. A plugin's meters are CLAP's own `clap.meters/1` ([docs/meters.md](docs/meters.md)).
- `omx-clap/meters.h`: `clap.meters/1`, the CLAP meters extension, for an SDK that does not ship it yet.
  A plugin includes this installed copy instead of carrying its own.
- `omx-clap/raw.h`: the raw open a probe, a qualifier or an oracle runs, header only.
  `omx_clap_raw_open` dlopens a `.clap`, checks its `clap_entry`'s CLAP version, inits it and
  takes the plugin factory; `omx_clap_raw_create` creates and inits a plugin against
  `OMX_CLAP_RAW_NULL_HOST(name)`, a host that offers no extension and ignores every request;
  `omx_clap_raw_close` deinits and dlcloses. None of the hosted path's protections apply, on
  purpose: a program that judges a plugin sees what the plugin does alone. `make test-raw`
  runs it against the fake effect.
- `omx-clap/midi.h`: the MIDI form of CLAP's note events, header only and safe on the audio
  thread: `omx_clap_midi_size` is a message's length from its status byte, `omx_clap_note_midi`
  the MIDI message of a CLAP note on, note off or choke. The host's note output and the LV2
  adapter's MIDI input both convert with it.
- `omx-clap/chain.h`: the chain, `omx_clap_chain_*`, an ordered list of stages (hosted instances
  or the caller's own) that one call runs in order on the audio thread, with bypass, the summed
  latency and removal; every structure a consumer allocates carries its ABI and size first
  ([docs/chain.md](docs/chain.md)).

The audio role is what the plugin's `clap.thread-check` reads: `is_audio_thread`
answers true on the thread that holds it and false on every other, and a
`[main-thread]` host call from it is counted a violation. `omx_clap_host_publish(in, rt)`
and `omx_clap_host_set_audio_thread(in, thread)` name one thread. A caller whose walk
runs on a driver and N workers names them all with a predicate:

    int is_audio(void *ctx, pthread_t self);
    omx_clap_host_publish_role(in, driver, is_audio, ctx);
    omx_clap_host_set_audio_role(in, driver, is_audio, ctx);   /* the same on a running instance */

`is_audio_thread` then answers true on `driver`, and on any thread for which
`is_audio(ctx, self)` returns nonzero; false otherwise. The predicate runs on the
plugin's calling thread, the RT one included: it must not block, allocate or lock, and
`ctx` must stay valid until the instance is unpublished. `omx_clap_host_unpublish`
clears it; `omx_clap_host_publish` and `omx_clap_host_set_audio_thread` clear it too, so a
caller of the one-thread calls sees exactly what it saw before. While the control thread
takes the role (`omx_clap_host_take_role`), no cycle runs, and the predicate is left as
it is for the role's release. The library knows nothing of the caller's threads beyond
the predicate.

What a host differs in is a configuration, set once per process with
`omx_clap_host_configure()` and otherwise the defaults:

| setting | defaults | omx-clap-host |
|---|---|---|
| clamp at +24 dBFS | on | off |
| non-finite scan and strike | on | off |
| warm-up before publish, restart after | on | off |
| note inputs and instruments | refused | admitted |
| `clap.preset-load` host extension | not offered | offered |
| `clap.track-info` and `clap.remote-controls` host extensions | not offered | offered |
| widest main port activation admits (`lane_channels`; 0 any) | 2 | 2 |
| host name, vendor, url | omx-clap, Pau Aliagas | omx-clap-host, Pau Aliagas |

The packages are `omx-clap` and `omx-clap-devel` (RPM), `libomx-clap1`
and `libomx-clap-dev` (deb), built from the same tag as omx-clap-host, which
depends on the library. Both require `omx-clap-contract` (RPM noarch, deb
`Architecture: all`) at their own version: the files `make install` puts into
omx-contract's contract directory, which a program reads at run time.

The version rule: a field is only ever appended to a structure and a function only
added, and that is a new minor (`0.1.0` to `0.2.0`, the soname unchanged); a field or a
function removed, moved or changed is a new soname major (`libomx-clap.so.1`, a new
package name).

The message ring
----------------

`omx-clap/msgring.h`, installed with the library's headers, is the variable-length
single-producer single-consumer ring between a plugin's RT thread and a non-RT
thread of its host: a 4-byte size, then the payload, contiguous; a full ring refuses
a record and never waits. Header only, so it changes nothing in the ABI. `make
test-msgring` runs its closed-form test, and `make test-fake` includes it. The LV2
adapter's worker uses the same ring.

`make test-transport` runs `tests/transport_seqlock_test.c`: a writer thread
publishes the transport record every cycle and three reader threads read a
whole record per cycle, 1,000,000 cycles each, under the allocation witness.
No reader sees fields of two publishes, and no position goes backwards except
at a published loop wrap. `make test-fake` includes it. `make test-transport-tsan`
runs it under ThreadSanitizer (CI does). `make test-transport-sabotage` takes
the sequence re-check out of the read and expects torn records.

`make test-chain` runs `tests/clap_chain_test.c`, the chain by value over the fake plugins
and stages of its own: its output equals its members in series bit for bit, the latency is
their sum and re-reported, a bypassed or removed member equals a chain built without it, a
new order is one walk (a move by one order leaves no cycle without the member, where a
removal and an add leave a counted gap), a cycle longer than 8192 frames passes dry, a
structure of another ABI or size is refused.
`make test-fake` includes it. `make test-chain-tsan` runs it under ThreadSanitizer and `make
test-chain-sabotage` breaks each guard in a copy of the tree and expects it red (CI runs both).

`make test-param-contract` checks the parameter contract's arithmetic against
answers computed elsewhere: SHA-256 against FIPS 180-4's examples, the
canonical fingerprint against the contract's worked vector and the fake
plugin's (node's SHA-256 of the same lines), and the shortest decimals against
node's `String(n)`. `make test-fake` includes it, and `tests/clap_host_test`
opens the fake plugin with each `FAKE_CONTRACT` arm: whole, at version 2 with
one rename step, and broken by R1, R2, R4 or R5, each named; and the mover with
`FAKE_MOVER_CONTRACT`, whose `params.rescan` keeps the contract (`keep`) or
changes a symbol (`follow`, refused under R3).

`make test-panel-abi` pins `org.openmixer.panel-description/1` as
`omx-clap/ext.h` declares it: the id, and the size and member offsets of each
structure, stated once in `tests/panel_abi_test.c`. omx-clap owns that
layout; omx-plugins holds its `omx_panel_description.h` to this tree's
installed header (its `make panel-abi`). Nothing here needs an omx-plugins
package: `make test-no-upward-deps` fails on an include, a pkg-config ask or a
devel package of it in the build, tests, CI or packaging.

The readers of bytes from disk (the preset file, its state body and the
`manifest.ttl` `lv2_locate` scans) have libFuzzer harnesses in `fuzz/`, built
with clang under AddressSanitizer and UndefinedBehaviorSanitizer: `make fuzz`,
`make fuzz-run FUZZ_TIME=60`, `make fuzz-sabotage` (each property's mutant found
by its own check), `make fuzz-records` (each check's own `mutant:` record makes
it abort on its seed), `make fuzz-coverage` (held to `fuzz/coverage-floor.txt`)
and `make fuzz-static`. `fuzz/README.md` has the harnesses, their properties,
their records and their seeds; `.github/workflows/fuzz.yml` runs them all.

The hosting limits are declared in `data/hosting.json` and the hosting codes in
the hosting domain, `contract.d/hosting/hosting.json` (each item's `x-file` the data
path the render rebuilds it into); every hosting code the
sources write is an `OMX_HOSTING_*` macro of `include/omx-clap/vocabulary.h`, their
render (`render --package omx-clap`), and
`make test-codes` (in `make test` and `make test-fake`, `tests/hosting-codes-check.sh`)
fails on a `"hosting.` literal in `src/` or `lv2/` and on an `OMX_HOSTING_*`
name that header lacks; its `--self-test` breaks the sources each way and
requires each to fail. `make install` puts them into omx-contract's contract
directory, `$(pkg-config --variable=contractdir omx-contract)/3/omx-clap/`, and
the hosting domain at `<contractdir>/hosting/hosting.json`,
with a `MANIFEST.json` naming this version, using the install script
omx-contract-devel 3.3.0 ships (or `OMX_CONTRACT_DIR=<checkout>`'s); the
packages ship them in `omx-clap-contract`.

Every domain under `contract.d/` has a version of its own, like a protocol's
(owner ruling 2026-11-25): its `info.version` starts at 0.1.0 and rises only
when that domain's own words or items change, never with `VERSION`, and an
item's `x-since` is the domain version that first carried it.
`make test-fields` runs `tests/domain-x-since-check.py` over every domain: an
`info.version` or an `x-since` that is not a version and an `x-since` above
`info.version` are refused, and its `--self-test` plants each in every domain.

The verbs omx-clap-host answers past mod-host's are plugin-hostd-protocol's
(ruling R5): `PLUGIN_HOSTD_PROTOCOL_SHARED_VERBS` and
`PLUGIN_HOSTD_PROTOCOL_CLAP_HOST_VERBS`, `verbs` items of its domain
`plugin-hostd-protocol`, installed by plugin-hostd-protocol-contract: the ones it
shares with plugin-hostd (`track_info`, `remote_pages`, `remote_page_get`,
`param_info`, `pin_expect`, `chain_expect`, `note_input`, `note_on`, `note_off`,
`all_notes_off`) and its own (`audio_ports`, `hide_external_ui`, `idle_hold`,
`note_drops`, `note_out_drops`), each with its format, its reply, the refusal
codes it answers (`HOST_REPLY_CODES` of its domain `host`) and what each host
owes it. Their render, `<plugin-hostd-protocol/verbs.h>`,
names a verb `OMX_VERB_<VERB>` and `OMX_VERB_<VERB>_FMT`, its refusals' numbers
`OMX_VERB_<VERB>_CODES_INIT`, and `plugin_hostd_protocol_host_verbs()` is the
table of what each host owes each verb;
another host renders the same macros from the installed contract directory
(`omx-contract render --target c --installed`, `omx-contract/host_verbs.h`).
`src/host_verbs.h` holds the grammar over it.
`make test-codes` runs `tests/host-verbs-check.sh`, which fails on a verb's word
or format typed in `src/` or `lv2/` and on a `HOST_REPLY_*` number that is not
the declared one, with its `--self-test`. `make test-host-verbs` installs the
package into `build/verbs-contract`, with plugin-hostd-protocol's domain
`plugin-hostd` of the checkout at `PROTOCOL_DIR` beside it (or reads
`OMX_CONTRACT_PATH`), every domain read through omx-contract's reader, and
drives the host: each verb declared `required` answers a well-formed line with the
declared reply and each malformed one with the declared code, an `unsupported`
one answers `-902`, and the verbs the host registers are the declared ones.
`make test-host-verbs-sabotage` changes a format and what the host owes a verb
in a copy of the declarations, deletes a handler and registers an undeclared
verb in a copy of the sources, and requires each to go red.
`make test-host-verbs-domains` holds where that check reads the protocol's
verbs (`tests/host_verbs_domains.py`, no socket).
The two rendered headers install with the other core headers under
`include/omx-clap/`, and the TypeScript modules under
`share/omx-clap/ts/`, which `pkg-config --variable=tsdir omx-clap`
names: a TypeScript build copies `omx-clap-hosting.js` (the stage's numbers),
`omx-clap-hosting-codes.js` (the idle and window codes) and their `.d.ts`
from there, or points a path at them; no npm package is published.
`make test-contract OMX_CONTRACT_DIR=<omx-contract checkout>` installs them into
a directory of its own beside omx-contract's own files, reads them back through
omx-contract's reader and renders the package's own files with
`omx-contract render --package omx-clap --with-domain <dir>/hosting` (and the
other domains this tree owns), framed by the `render` word of `data/hosting.json`
and the hosting domain's `x-render` (header, guard, project, banner, prefixes, the
omitted fields, the level rule): `include/omx-clap/host_limits.h`, `include/omx-clap/hosted_stage_limits.h`
and the TypeScript modules `ts/omx-clap-hosting.js` and `ts/omx-clap-hosting-codes.js`
with their `.d.ts` must be that render, byte for byte. Beside that, `tests/hosting-values-check.mjs` takes the
values of `HOSTED_STAGE_LIMITS` as the reader parsed them (`render --target json`) and holds every
define of the two headers to its value, and its `--self-test` changes, drops and adds a define for every value and
requires each to fail. It needs node and the checkout's `npm ci`.

The LV2 adapter
---------------

    make libomx-clap-lv2.a

builds `libomx-clap-lv2.a`, the library that presents one LV2 plugin as one CLAP
plugin, from `lv2/`. It needs the LV2 headers and lilv's (`lv2-devel` and
`lilv-devel` on Fedora, `lv2-dev` and `liblilv-dev` on Debian), found through
`pkg-config lv2 lilv-0` or `LV2_CFLAGS`. lilv is never linked: the adapter dlopens
`liblilv-0.so.0` when the first bundle is opened, so a program that never opens one
never needs it.

`lv2/core` is the LV2 host, with no CLAP in it: the bundle and its ports, the
refusals, the features the plugin is given, the worker thread and the LV2 half of a
block. `lv2/clap` is the shim that makes it a CLAP plugin; its header,
`include/omx-clap/lv2.h`, and the feature provider's, `include/omx-clap/lv2_features.h`,
are the whole public surface:

    omx_clap_lv2_configure(&cfg, why);           /* once per process: the features to provide, the numbers */
    omx_clap_lv2_feature_options(&opts, why);    /* any time: which of them to offer, strictness, block, log */
    entry = omx_clap_lv2_entry("/usr/lib64/lv2/some.lv2", why);
    /* entry->init, entry->get_factory(CLAP_PLUGIN_FACTORY_ID), factory->create_plugin(..., "<LV2 URI>") */
    omx_clap_lv2_entry_release(entry);

A plugin the adapter cannot run is refused by `create_plugin`, which writes the
reason (the verdict's code, such as `hosting.topology.too-many-ports`) to the host's
`clap.log`.

The feature options are one struct, `omx_lv2_feature_options`, which
`omx_lv2_feature_options_init` fills with the adapter's own behaviour: every
configured feature offered, a plugin requiring one that is not offered refused, the
activation's block lengths declared bounded, and a log that writes nothing. A host
that instantiates LV2 plugins itself (a test host, a qualifier) builds the same
feature array with `omx_lv2_features_build`, checks a plugin's required features with
`omx_lv2_features_admit` and opens its binary with `omx_lv2_open`, all without CLAP.

`make install` installs the archive, `omx-clap/lv2.h`,
`omx-clap/lv2_features.h` and `omx-clap-lv2.pc`; the packages are
`omx-clap-lv2-devel` (RPM) and `libomx-clap-lv2-dev` (deb).

    make test-lv2

builds the fixture bundles into `build/lv2/` and runs the adapter's tests:
`lv2/tests/lv2_run_test` (the LV2 half of a block against fake plugins),
`lv2/tests/lv2_host_test` (bundles, ports, refusals, features and the worker),
`lv2/tests/lv2_features_test` (each feature option as a probe plugin sees it, no lilv),
`lv2/tests/lv2_clap_test` (the CLAP face, and libomx-clap's body around it),
`lv2/tests/lv2_link_test` (a program built against the installed files through
pkg-config alone) and, when `lv2_validate` is installed, the fixture bundles against
the LV2 specifications. `make lv2-cost` prints what the adapter costs per `process()`
call at 96 and 192 kHz, quantum 128. What each test proves is listed in
[docs/lv2-compatibility.md](docs/lv2-compatibility.md).

The version
-----------

The file `VERSION` holds the one version of the whole tree: the programs, `libomx-clap`
(its file is `libomx-clap.so.<major>.<minor>.<patch>`) and `libomx-clap-lv2`, with the
`.pc` files and the manual pages. The Makefile reads it and hands it to the compiler, so no
source file spells it. A release is: put the
version in `VERSION`, the spec's `Version` and a new top entry of `debian/changelog`, run `make render-domain` and commit `contract.d/hosting/hosting.json` (it carries `VERSION`; see the README's release steps), and tag `v<version>`. `make version-check` and the version job in CI refuse a tree
whose files disagree. `CHANGELOG.md` holds the lines for the next release, one with each change; the release moves them into `debian/changelog` and the spec.

The contract ratchet: `make contract-ratchet` runs omx-contract's installed `omx-contract-ratchet` (its `docs/contract-ratchet.md`) against the merge base with devel; every function a change touches, in C, JavaScript and Python and internal ones too, needs a doc comment or docstring with `PRE:` and `POST:` lines and both checked (in C `OMXC_PRE` and `OMXC_POST` from `<omx-contract/check.h>`; `OMXC_RT_PRE` and `OMXC_RT_POST` on the audio thread, compiled out under `NDEBUG`), and every touched struct that keeps state an `@invariant` line that a function checks. Old code gets its contract when it is next touched.
