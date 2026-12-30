# SPDX-License-Identifier: GPL-3.0-or-later
# Copyright (C) 2026 Pau Aliagas <linuxnow@gmail.com>
Name: omx-clap
Version:        0.47.0
Release: %{?omx_build}%{!?omx_build:1}%{?dist}
License: GPL-3.0-or-later
Summary: The engine that runs CLAP plugins, as a library
URL: https://github.com/Open-Mixer/omx-clap

Source0: %{url}/archive/v%{version}/%{name}-%{version}.tar.gz

BuildRequires: gcc
BuildRequires: make
BuildRequires: pkgconfig
# the protocol library: 0.28.0 is the first with the verb chain_ports (OMX_VERB_CHAIN_PORTS_FMT), without which omx-clap-host does
# not compile; so no build, and no minimum written from one, is below it
# No version is typed on a requirement (owner ruling 2026-11-24): the release step writes the minimum versions, each the one this tree
# was checked with (owner, 2026-12-22), and rpm generates the soname dependencies. = %%{version} is this build's own packages.
BuildRequires: plugin-hostd-protocol-devel
# the verbs omx-clap-host answers, the host words (reply codes, track kinds, events) and the hosts a verb names are
# plugin-hostd-protocol's domains since ruling R5: make test-fake reads them from its installed contract directory
# (tests/host-verbs-check.sh, tests/host-replies-check.py, tests/host-reply-codes-check.py), the sources their renders
BuildRequires: plugin-hostd-protocol-contract
# plugin-db's pin.h: the layout fingerprint pin_expect names, one implementation
BuildRequires: plugin-db-devel
# the CLAP headers, by name: no floor, since no channel served the 1.2.10 one (Fedora 45 has 1.2.7)
BuildRequires: clap-devel
BuildRequires: pkgconfig(libcrypto)
BuildRequires: omx-dsp-devel
# make install ships the core's call graphs (make install-rt-gate-graphs) for a plugin's omx-dsp-rt-gate run to join
BuildRequires: omx-dsp-rt-gate
# omx-clap/ext.h's panel words (families, widgets, display sources, placements) are omx-panel's: its domain's codes header,
# omx-panel/codes.h, which omx-panel-contract installs (data only; omx-panel does not build against this package)
BuildRequires: omx-panel-contract
# make install puts data/ into omx-contract's contract directory with omx-contract's install script, and the sources
# the codes under contract.d; preset_file.c and scan.c include omx_json_write.h
BuildRequires: omx-contract-devel
# the C loader of the contract's domains: omx-clap-scan reads the scan domain's scopes through it at start-up (with the
# installer's domain mode and the %%{omx_contract_dir} macro this spec names the domain by)
BuildRequires: libomx-contract-domain-devel
BuildRequires: lv2-devel
BuildRequires: lilv-devel
# make test-fake reads the sources for hand-typed hosting codes with perl (tests/hosting-codes-check.sh) and for
# hand-typed verbs with python (tests/host-verbs-check.sh)
BuildRequires: perl-interpreter
BuildRequires: python3
BuildRequires: pipewire-jack-audio-connection-kit-devel
# a plugin's own window (show_external_ui, -S) over X11; the package then requires the libxcb it links
BuildRequires: pkgconfig(xcb)
# --ump-input=alsa: the MIDI 2.0 input from the ALSA sequencer in UMP mode (plugin-hostd#363), alsa-lib 1.2.10 or later (every channel's)
BuildRequires: pkgconfig(alsa)
BuildRequires: systemd-rpm-macros

# the main package: the library every other package of omx-clap and every program that hosts CLAP plugins on it runs on
# the name this package had before 0.34.0 (packaging/renamed.txt)
Obsoletes: omx-clap-core < 0.34.0
# the upgrade path from omx-clap-libs (omx-contract docs/naming.md, rule 6): it goes in the next release
Obsoletes: omx-clap-libs < %{version}-%{release}
Provides: omx-clap-libs = %{version}-%{release}
Requires: omx-clap-contract = %{version}-%{release}

%description
The library that loads and runs CLAP plugins: it checks a plugin before using
it, activates and warms it up, keeps its parameters and saved state, and runs
its audio on the thread of the program that hosts it. It knows nothing about
JACK or sockets, so a program of your own can host CLAP plugins on it as well.
Its documentation is on openmixer.org.

%package -n omx-clap-host
Summary: Use CLAP and LV2 plugins on a JACK or PipeWire rig, driven like mod-host
Requires: %{name}%{?_isa} = %{version}-%{release}
Requires: plugin-hostd-protocol%{?_isa}
# omx-clap-scan reads the scan domain at start-up through the loader, and refuses (status 78) on an install without it: the loader, and
# the data package that holds the domain (noarch data, so this package's own requirement of it is no cycle)
Requires: libomx-contract-domain
Requires: omx-clap-contract = %{version}-%{release}
# an LV2 plugin is a lilv instance, mapped by the adapter linked into the host, which loads lilv on the first LV2 add
Recommends: lilv-libs

%description -n omx-clap-host
omx-clap-host hosts CLAP and LV2 plugins in a live JACK or PipeWire rig. Each
plugin runs as a JACK client with its own ports, and an instrument gets a MIDI
input as well. Anything that already controls mod-host can control it over the
same socket with the same commands. An LV2 plugin, added by its URI, runs
natively: a real LV2 instance loaded through lilv, with no emulation and no
wrapper process. The LV2 adapter linked into the host maps the host interface,
presenting the plugin's ports and controls as CLAP ports and parameters. It
comes with omx-clap-scan, which lists what is in a CLAP bundle and survives a
plugin that crashes while loading.
Its documentation is on openmixer.org.

%package -n omx-clap-host-tests
Summary: Fixtures to test a program that drives omx-clap-host
Requires: omx-clap-host%{?_isa} = %{version}-%{release}

%description -n omx-clap-host-tests
Plugins and a signal source for testing a program that runs omx-clap-host as
its CLAP worker: a plugin that reads the track information the host passes
it, a compressor that reports meters, a gain that aborts on a write of 0.9 or
more, a -20 dB pad, a plugin that keeps a state, a JACK client that plays a
constant level, and one that plays a noise into up to six effects and records
each of them from the same cycles. They are installed in %{_libexecdir}/omx-clap-host/tests, away from the
directories CLAP hosts scan, and are of no use to anyone else.
socket_conformance.py, beside them, checks how any server of the mod-host
socket protocol splits what it receives into commands, and clap_layout_pin
prints the layout pin of a plugin as pin_set carries it.
Its documentation is on openmixer.org.

%package -n omx-clap-devel
Summary: Build a program that hosts CLAP plugins on omx-clap
License: GPL-3.0-or-later
# the name this package had before 0.34.0 (packaging/renamed.txt)
Obsoletes: omx-clap-core-devel < 0.34.0
Requires: %{name}%{?_isa} = %{version}-%{release}
Requires: clap-devel
# hosted_stage.h includes omx-dsp's headers
Requires: omx-dsp-devel
# plugin-hostd-protocol/resource_hints.h, which omx-clap/host.h includes
Requires: plugin-hostd-protocol-devel
# omx-dsp's headers include omx-contract's, and omx-clap.pc names it
Requires: omx-contract-devel
# omx-panel/codes.h, which omx-clap/ext.h includes
Requires: omx-panel-contract
Requires: omx-clap-contract = %{version}-%{release}
# omx-clap.pc lists libcrypto in Requires.private: pkg-config resolves it for every program that builds on this package
Requires: pkgconfig(libcrypto)
Requires: pkgconfig

%description -n omx-clap-devel
What you need to write a program that hosts CLAP plugins on omx-clap: the
headers, the pkg-config file, and the list of functions the library promises
to keep, with the baseline each release is checked against.
Its documentation is on openmixer.org.

%package -n omx-clap-contract
Summary: omx-clap's definitions in omx-contract's contract directory
License: GPL-3.0-or-later
# the name this package had before 0.34.0 (packaging/renamed.txt)
Obsoletes: omx-clap-core-contract < 0.34.0
BuildArch: noarch
# the contract directory, its schema and its reader's own package
Requires: omx-contract-data
# the verbs whose replies OMX_CLAP_REPLIES types, and the host words, are plugin-hostd-protocol's domains (ruling R5)
Requires: plugin-hostd-protocol-contract
%description -n omx-clap-contract
omx-clap's definitions as files in omx-contract's contract directory,
for any program that reads them at run time: the hosting limits and refusal
codes, the typed replies of the verbs omx-clap-host answers, and the CLAP
and LV2 format tables (omx-clap/clap, omx-clap/lv2: how each field
omx-clap-scan --fields writes becomes a descriptor word), which a host's
describe reads forwards and a plugin generator backwards, and the schema of
the org.openmixer.preset file (omx-clap/preset). The verbs
themselves, the host's reply codes and events and the hosts a verb names
are plugin-hostd-protocol's, in plugin-hostd-protocol-contract.
Its documentation is on openmixer.org.

%package -n omx-clap-lv2-devel
Summary: The LV2 adapter of omx-clap-host, as a static library to link
License: GPL-3.0-or-later
Requires: omx-clap-devel%{?_isa} = %{version}-%{release}
Requires: clap-devel
# the parameter contract's fingerprint is libcrypto's SHA-256: a program that links the static adapter links it too
Requires: pkgconfig(libcrypto)
Requires: pkgconfig

%description -n omx-clap-lv2-devel
libomx-clap-lv2 is the LV2 adapter omx-clap-host links in, for a program of
your own that hosts plugins on omx-clap: it loads an LV2 plugin through
lilv as a real LV2 instance and maps the host interface, presenting the
plugin's ports and controls as CLAP ports and parameters, with its latency,
its own background worker and its default settings. It is a static library
with its header and pkg-config file, linked at build time, and it loads lilv
when the first LV2 bundle is opened, so a program that never opens one never
needs lilv. LV2 at run time is omx-clap-host with lilv-libs, which
plugin-hostd also runs as the worker of an LV2 plugin.
Its documentation is on openmixer.org.

%prep
%autosetup

sed -i 's,LDFLAGS += -s,LDFLAGS +=,g' Makefile

%build

%set_build_flags

# the programs find the library where the package puts it, not in the build tree
%make_build RPATH=

%install

%make_install PREFIX=%{_prefix} LIBDIR=%{_libdir} LV2DIR=%{_libdir}/lv2 UDEVDIR=%{_udevrulesdir}

%check

make test-package

%files -n omx-clap-host
%license COPYING
%doc README.md
%{_bindir}/omx-clap-host
%{_bindir}/omx-clap-scan
%{_datadir}/omx-clap-host/omx-clap-scan.schema.json
%{_mandir}/man1/omx-clap-host.1*
%{_mandir}/man1/omx-clap-scan.1*
%{_udevrulesdir}/60-omx-clap-host.rules
%{_libdir}/lv2/omx-lv2-supplements-*.lv2/

%files -n omx-clap-host-tests
%license COPYING
%doc README.md
%{_libexecdir}/omx-clap-host/tests/

%files
%license COPYING
%doc README.md
%{_libdir}/libomx-clap.so.1
%{_libdir}/libomx-clap.so.%{version}
%{_datadir}/omx-clap/ts/

%files -n omx-clap-devel
%license COPYING
%doc README.md
%{_libdir}/libomx-clap.so
%{_libdir}/pkgconfig/omx-clap.pc
%dir %{_includedir}/omx-clap
%{_includedir}/omx-clap/host.h
%{_includedir}/omx-clap/host_extensions.h
%{_includedir}/omx-clap/msgring.h
%{_includedir}/omx-clap/stage.h
%{_includedir}/omx-clap/hosted_stage.h
%{_includedir}/omx-clap/host_limits.h
%{_includedir}/omx-clap/vocabulary.h
%{_includedir}/omx-clap/hosted_stage_limits.h
%{_includedir}/omx-clap/ext.h
%{_includedir}/omx-clap/param_units.h
%{_includedir}/omx-clap/param_unit_ids.h
%{_includedir}/omx-clap/param_scales.h
%{_includedir}/omx-clap/meters.h
%{_includedir}/omx-clap/raw.h
%{_includedir}/omx-clap/midi.h
%{_includedir}/omx-clap/chain.h
%{_includedir}/omx-clap/abi_guard.h
%{_includedir}/omx-clap/fault_trap.h
%{_datadir}/omx-clap/omx-clap.map
%{_datadir}/omx-clap/rt-gate/
%{_datadir}/omx-clap/fixtures/

%files -n omx-clap-contract
%license COPYING
%doc README.md
%{omx_contract_dir}/scan/
%{omx_contract_dir}/hosting/
%{omx_contract_dir}/omx-param-contract/
%{omx_contract_dir}/omx-clap-scale/
%{omx_contract_dir}/clap/
# the package omx-clap and its domain, and the nested domains omx-clap/clap and omx-clap/lv2 (the format tables) and
# omx-clap/preset (the org.openmixer.preset file's schema)
%{omx_contract_dir}/omx-clap/
%dir %{_datadir}/omx-clap
%dir %{_datadir}/omx-clap/catalogs

%files -n omx-clap-lv2-devel
%license COPYING
%doc README.md
%{_libdir}/libomx-clap-lv2.a
%{_libdir}/pkgconfig/omx-clap-lv2.pc
%{_includedir}/omx-clap/lv2.h
%{_includedir}/omx-clap/lv2_features.h

# BEGIN langpacks: generated by langpacks.py, do not edit
%package -n omx-clap-host-langpack-ca
Summary: The ca catalog of omx-clap-host's codes
BuildArch: noarch
Requires: omx-clap-contract = %{version}-%{release}
Supplements: (omx-clap-contract and langpacks-ca)

%description -n omx-clap-host-langpack-ca
The sentences of omx-clap-host's codes in the language ca, read by every
surface that shows them on a host in that locale; without it a surface shows
the English source sentence.

%files -n omx-clap-host-langpack-ca
%{_datadir}/omx-clap/catalogs/ca.json

%package -n omx-clap-host-langpack-es
Summary: The es catalog of omx-clap-host's codes
BuildArch: noarch
Requires: omx-clap-contract = %{version}-%{release}
Supplements: (omx-clap-contract and langpacks-es)

%description -n omx-clap-host-langpack-es
The sentences of omx-clap-host's codes in the language es, read by every
surface that shows them on a host in that locale; without it a surface shows
the English source sentence.

%files -n omx-clap-host-langpack-es
%{_datadir}/omx-clap/catalogs/es.json

%package -n omx-clap-host-langpack-fr
Summary: The fr catalog of omx-clap-host's codes
BuildArch: noarch
Requires: omx-clap-contract = %{version}-%{release}
Supplements: (omx-clap-contract and langpacks-fr)

%description -n omx-clap-host-langpack-fr
The sentences of omx-clap-host's codes in the language fr, read by every
surface that shows them on a host in that locale; without it a surface shows
the English source sentence.

%files -n omx-clap-host-langpack-fr
%{_datadir}/omx-clap/catalogs/fr.json

%package -n omx-clap-host-langpack-de
Summary: The de catalog of omx-clap-host's codes
BuildArch: noarch
Requires: omx-clap-contract = %{version}-%{release}
Supplements: (omx-clap-contract and langpacks-de)

%description -n omx-clap-host-langpack-de
The sentences of omx-clap-host's codes in the language de, read by every
surface that shows them on a host in that locale; without it a surface shows
the English source sentence.

%files -n omx-clap-host-langpack-de
%{_datadir}/omx-clap/catalogs/de.json

%package -n omx-clap-host-langpack-it
Summary: The it catalog of omx-clap-host's codes
BuildArch: noarch
Requires: omx-clap-contract = %{version}-%{release}
Supplements: (omx-clap-contract and langpacks-it)

%description -n omx-clap-host-langpack-it
The sentences of omx-clap-host's codes in the language it, read by every
surface that shows them on a host in that locale; without it a surface shows
the English source sentence.

%files -n omx-clap-host-langpack-it
%{_datadir}/omx-clap/catalogs/it.json

%package -n omx-clap-host-langpack-pt
Summary: The pt catalog of omx-clap-host's codes
BuildArch: noarch
Requires: omx-clap-contract = %{version}-%{release}
Supplements: (omx-clap-contract and langpacks-pt)

%description -n omx-clap-host-langpack-pt
The sentences of omx-clap-host's codes in the language pt, read by every
surface that shows them on a host in that locale; without it a surface shows
the English source sentence.

%files -n omx-clap-host-langpack-pt
%{_datadir}/omx-clap/catalogs/pt.json
# END langpacks

%changelog
* Wed Dec 30 2026 Pau Aliagas <linuxnow@gmail.com> - 0.47.0-1
- An LV2 preset loaded again is applied at once: the state made of it is
  kept, 1 MiB of text together at most, and used while its files are
  unchanged on the disk; a preset named by its exact URI is found without a
  walk of all presets.
- The first load of an LV2 preset is as quick as the next: up to 32 presets
  of each plugin are made ahead of a load, one at a time, while no command
  comes.
- A plugin with hundreds of properties, an LSP Multi-Sampler, loads faster:
  each property is read once at load, the data bundle that lists its sample
  files holds that plugin's only (omx-lv2-supplements-<plugin>.lv2 in the
  place of one bundle for all eight), and a chain of one member no longer
  asks jackd for its links to find its order.
- A host nobody has connected to yet, the one a supervisor keeps for the
  next plugin, reads LV2's world and opens an inactive JACK client (`omx-
  clap-host-kept`) after 200 ms, so its first plugin starts sooner.
- `chain_expect` for the first member of a chain with a port for each member
  (`chain_ports`) begins to open the chain's client and answers at once: the
  `add` loads its plugin while the sound server answers.
- A plugin with a JACK client of its own is added and removed faster: its
  client is opened while the plugin loads, its uuid is asked of the client
  itself, and a client nothing is linked to yet does not have the latency of
  the whole graph computed again when its own is 0. The last plugin removed
  no longer waits for a client of the host's own: that client opens 200 ms
  after, when no plugin came, and a host counts no xrun in between.

* Mon Dec 28 2026 Pau Aliagas <linuxnow@gmail.com> - 0.46.0-1
- An LV2 plugin loads a preset while it plays, with no dry block; a CLAP
  plugin that can do the same says so with the extension org.openmixer.live-
  load/1.
- A session, a snapshot and a ZS3 load faster: the control thread no longer
  waits for a block after each parameter written, and a parameter is read at
  once when no write of its own waits.
- The tables of the plugins and of their windows take memory only for the
  slots in use, about 21 MB less for each host under JACK.
- An LV2 plugin of some thousand ports starts at once: a URI is found by its
  hash.
- A plugin's first 16384 parameters are served, 2048 before, and a parameter
  is found by its id at once.
- An LV2 control input marked notOnGUI is set and read by its symbol,
  preset_save takes mod-host's order of words too, and a preset of an LV2
  plugin saves and sets its own bypass port.
- New in the library: omx_clap_host_param_waits.

* Mon Dec 28 2026 Pau Aliagas <linuxnow@gmail.com> - 0.45.2-1
- An LV2 preset whose file is gone, or holds nothing, is refused, and the
  plugin keeps its values. Before, the preset was reported as loaded.
- An LV2 preset's file is read once, and again only when it changed: loading
  the same preset a second time no longer reads the disk.
- An LV2 plugin that is removed frees the table of its ports.

* Sun Dec 27 2026 Pau Aliagas <linuxnow@gmail.com> - 0.45.1-1
- The tests of the package pass on arm64 with branch protection: two assembly
  stubs of the test plugin lacked their landing pad. No installed program
  changes.

* Sat Dec 26 2026 Pau Aliagas <linuxnow@gmail.com> - 0.45.0-1
- omx-clap-host runs a chain whose members have ports of their own on one JACK
  client: chain_ports <chain> member <client>. The links between the members
  give the order. Every other chain is as it was.
- preset_load of a preset file by its path takes a parameter by the symbol of
  the plugin's contract, as param_set does: a plugin's own factory preset was
  answered resp 0 and changed nothing. A row the plugin has no parameter for
  is told on stderr, and a file with nothing else is refused (#122).
- A bypassed plugin gets the values and properties set on it at once: they
  waited for a block that never came, after 256 values every write was
  refused, and the plugin came back with old values (#119).
- A value written into a full queue waits for room, 50 ms at most, where it
  was refused (#120).
- A value read right after param_set is the new one: the wait ended before the
  block that took the value had run (#91).
- The dry sound of a bypassed plugin stays delayed by its latency while the
  host holds or stops the plugin (#121).
- A state_save that cannot write its file leaves the state of the save before;
  the state and the CLAP preset are written by one function (#127).
- A stop that no cycle answered in time is taken back: the plugin plays on
  when the sound comes back (#128).
- The scanner keeps the time of the plugin it reads itself: a plugin that
  takes no alarm is ended in time, and a helper process a plugin leaves behind
  is not waited for.
- The thread pool's helpers follow the audio thread under PipeWire too (#126).
- An LV2 plugin's file inside its own bundle is named by the bundle's real
  path in a state and a preset, so a saved preset finds its file again (#76).
- A floating window its plugin reports as destroyed is destroyed by the host,
  and a display that ends takes its windows with it: the next show makes a new
  window (#134).
- omx-clap-host leaves within 10 s of a SIGTERM, SIGINT, SIGHUP or quit when a
  plugin does not return from a call (#135).
- A transport that plays for more than 12 hours without a command keeps its
  song position (#136).
- A small number a plugin writes to the LV2 log with 15 to 17 digits is
  printed right (#139).
- A state or a preset saved right after a file was chosen for an LV2 plugin
  holds that file, not the one before (#99).
- A value that a state, a preset or the plugin's own window moved is told on
  the feedback port, once, and a flood of values no longer holds the control
  loop (#142).
- An LV2 plugin starts where its author put it: a frequency in Hz beside a
  range in parts of the sample rate is that frequency, and a control without a
  default starts at 0 inside its range (#150).
- A note of an instrument that takes CLAP notes begins with the bend, pressure
  and timbre its channel sent before it, as an MPE controller does (#149).
- An LV2 add reads the manifest of each bundle on LV2_PATH once, and again
  only when the file changed, which halves the time of an add on a machine
  with many bundles (#154).

* Thu Dec 24 2026 Pau Aliagas <linuxnow@gmail.com> - 0.44.1-1
- LV2: a plugin whose properties are all numbers gets every value that
  changed in one block, and all of them again after a change of the sample
  rate; it got one. param_get after a preset or a state load answers the
  loaded value (#113).
- A preset or a state load is newer than every property set before it: a
  file or a number still waiting for its block no longer replaces what the
  load brought (#114).
- The host and the scanner write and read every number with a point,
  whatever language a plugin gives the process. With a decimal comma
  param_set set 0 without a word, preset_save wrote a file no JSON reader
  takes, and one plugin made the whole list of omx-clap-scan unreadable
  (#115).
- Three checks of the host and the chain measure the time they judge; they
  failed on a slow or busy machine (#111).

* Wed Dec 23 2026 Pau Aliagas <linuxnow@gmail.com> - 0.44.0-1
- The MIDI ports of an LV2 plugin have the plugin's own names, its
  lv2:symbol, as under jalv and mod-host: effect_2:control where it was
  effect_2:midi_in. note_input answers the name. A connection saved by the
  old name has to be made again. The ports of a CLAP plugin are not changed.
- bundle_add <bundle>: the presets of an LV2 bundle written after the host
  started are listed and load.
- preset_save of an LV2 plugin writes a standard preset bundle that any LV2
  host reads. Files saved in the old form still load.
- preset_load of an LV2 plugin reads one preset file, the one it loads,
  where it read the file of every preset of the bundle.
- A state or a preset loaded into an LV2 plugin that runs no longer ends a
  note that sounds, and a parameter value sent after it reaches the plugin
  even when it equals the value the host holds.
- A path or text property of an LV2 plugin takes a value of up to 4095
  bytes, also where its patch port declares a smaller size or none.
- A stereo signal enters a mono plugin inside a chain as (L+R)/2, no longer
  as L+R: 6.02 dB lower. A saved chain with such a step sounds lower from
  there on; a gain of 6 dB after it gives the old level.
- The dry signal of a mono output, with the plugin bypassed too, is (L+R)/2,
  no longer the left input alone.
- A bounded wait of the host (unpublish, settle, take_role, a stop, a state
  to apply) reads the clock: with a timeout of 1 s it ends after 1 s, where
  it took up to 8 s.
- Adding one LV2 plugin of a bundle reads that plugin's description and no
  other's: 47 files for one Calf plugin, about 0.1 s on a Raspberry Pi. New
  in lv2.h: omx_clap_lv2_entry_of_plugin(bundle, uri, why).
- A stop asked right after the start is no longer lost: the plugin
  stops, where it could run on.
- What a plugin reports from its audio thread no longer waits for the
  next command: the control loop could miss a wake that came while it
  took the one before, and every later one with it.

* Wed Dec 23 2026 Pau Aliagas <linuxnow@gmail.com> - 0.43.1-1
- The contracts of the preset file and of the scan's fields are checked.
- make contract-ratchet is one run over the whole tree (omx-contract
  0.32.0).

* Tue Dec 22 2026 Pau Aliagas <linuxnow@gmail.com> - 0.43.0-1
- omx-clap/host.h and the LV2 adapter include plugin-hostd-
  protocol/resource_hints.h, where the resource hints live now, and omx-
  clap.pc names plugin-hostd-protocol: a consumer that builds with these
  headers needs its devel package.
- An LV2 plugin can say it reads MPE: lv2:portProperty
  <https://www.openmixer.org/ns/midi#mpe> on its MIDI input (docs/note-
  dialects.md, PROPOSED; LV2 has no term of its own). The note port then
  offers and prefers CLAP_NOTE_DIALECT_MIDI_MPE, so omx-clap-host sends an
  MPE zone raw instead of folding it onto the master channel (#354).
- track_info refuses a name with U+007F or a control character from U+0080
  to U+009F (resp -902), as the declaration says: the grammar and the quoted
  words of the replies are plugin-hostd-protocol's now
  (phd_track_info_valid, phd_utf8_valid, phd_word_quoted), which a build
  needs from 0.25.0.

* Mon Dec 21 2026 Pau Aliagas <linuxnow@gmail.com> - 0.42.3-1
- An LV2 plugin's numeric patch parameters are named and described (OB-Xf,
  Surge XT: every control a patch:Parameter): a property with no lv2:symbol
  is named as lilv names it (lilv_world_get_symbol, as jalv and Zynthian
  do), param_set, param_get and param_info take that symbol, and
  omx-clap-scan --fields writes each one as the control the adapter
  presents, its scale points as <value> <label>. On a Pi, OB-Xf under
  plugin-hostd: 102 controllers and the UI Synths widget's 93 symbols bound
  (0 before).

* Sun Dec 20 2026 Pau Aliagas <linuxnow@gmail.com> - 0.42.2-1
- The release builds the RPMs under the source package's own name, omx-clap:
  0.42.1 built every package and could not stage them. No change to the
  libraries, the host or the contract.

* Sat Dec 19 2026 Pau Aliagas <linuxnow@gmail.com> - 0.42.1-1
- The tree's own checks agree with what it builds and ships: the host verbs
  test reads plugin-hostd-protocol/host_verbs.h, the sabotage copies carry
  include/, the seed corpus and the file lists are current. No change to the
  libraries, the host or the contract.

* Thu Dec 17 2026 Pau Aliagas <linuxnow@gmail.com> - 0.42.0-1
- The CLAP and LV2 format tables move here from plugin-hostd-contract (owner
  ruling 2026-12-17): omx-clap-contract installs the nested domains omx-
  clap/clap and omx-clap/lv2 (items OMX_CLAP_CLAP_MAP, OMX_CLAP_LV2_MAP),
  rows unchanged; plugin-hostd's describe and omx-plugins' generators read
  them here.
- make test-fields holds every field a scan dump writes to a row of these
  tables on every run, with a sabotage arm.
- The schema of the org.openmixer.preset file moves here from plugin-hostd-
  contract too (owner ruling 2026-12-18): the nested domain omx-clap/preset,
  its sheet OMX_CLAP_PRESET_SCHEMA, held to tests/fixtures/presets by make
  check-preset-schema; /usr/share/plugin-hostd/preset.schema.json is gone.

* Mon Dec 14 2026 Pau Aliagas <linuxnow@gmail.com> - 0.41.0-1
- The naming standard (omx-contract docs/naming.md), an incompatible change:
  the source package is omx-clap, and its main package omx-clap is the
  library (libomx-clap.so.1 and the hosting TypeScript modules), which
  obsoletes omx-clap-libs; omx-clap-host stays the tool's package and
  requires it. The core's and the LV2 adapter's headers install into one
  directory, include/omx-clap/, named without the words omx-clap says and
  guarded by their paths (<omx-clap/host.h>, <omx-clap/lv2.h>, ...); the
  fault trap's header installs beside them. The protocol's headers are
  included by their standard paths (<plugin-hostd-protocol/dispatch.h>, ...)
  and the loader is libomx-contract-domain; omx-contract's headers are read
  under <omx-contract/> (omx-contract 0.29.0).

* Thu Dec 10 2026 Pau Aliagas <linuxnow@gmail.com> - 0.40.0-1
- omx-clap-scan and the LV2 locate keep no default search list: both read
  plugin-hostd-protocol's declared one (its domain search-paths, through
  search_paths.h), so a plugin in a multiarch LV2 folder or /usr/local/lib/clap is
  found by the host's own default search as plugin-hostd finds it (CSD-02).
- A sampler loads its sample every time (#351): the input buffers a run
  scheduled work from are held until the worker has serviced its requests,
  so drumkv1 and samplv1 no longer read a path a later block wrote over
  (about one load in ten stayed silent).
- An LV2 control port with lv2:sampleRate reaches the plugin in Hz: its
  range and default are the declared ones times the rate the plugin is
  created at, which omx-clap-host says through omx_clap_lv2_rate_set (swh
  bandpass_a_iir's centre ran at 0.11 Hz instead of 5403.6 Hz).
- A refusal hosting.features.missing names the features it is missing, in
  the clap.log line, omx_clap_lv2_last_refusal_detail and omx-clap-host's
  add reply; the code is unchanged.
- bufsz:powerOf2BlockLength is handed under a fixed block whose length is a
  power of two, so the MOD pitch shifters and cabsim-IR-loader are admitted
  and run where they were refused.
- A state_save that fails answers its own code, -110
  reply.host.state-save-failed, where it answered the load's -105.
- A sample in a data directory is portable with its data root
  (OMX_CLAP_PATH_ROOTS, omx_clap_lv2_path_roots): a saved state stores it as
  <name>/<path>, and a load resolves it under the root as it is then.

* Thu Dec 10 2026 Pau Aliagas <linuxnow@gmail.com> - 0.39.1-1
- omx-clap-devel requires pkgconfig(libcrypto) and libomx-clap-dev depends on
  libssl-dev: omx-clap.pc lists libcrypto in Requires.private (#347).
  tests/pc_requires_deps.py checks every module a shipped .pc requires.

* Wed Dec 09 2026 Pau Aliagas <linuxnow@gmail.com> - 0.39.0-1
- Wave devel-wave-2026-12-07-n36, one train: Open-Mixer/omx-clap-core #262
  #325
- An LV2 plugin's numeric patch parameters carry their pg:group as the CLAP
  parameter's module and are listed in Zynthian's generic order; a data
  bundle beside a plugin gives the order its TTL lacks (#326).
- omx-clap-host installs omx-lv2-supplements.lv2, which lists the sample
  files of LSP Sampler x1 and Multi-Sampler as patch:writable paths, so they
  load through patch_set (plugin-hostd#417).
- A state is portable with its folder: state_save <dir> stores an LV2
  plugin's file under <dir> relative to it, and state_load resolves it
  against the folder it loads from (omx_clap_lv2_state_folder_set).
- MPE: omx-clap-host's note trace (OMX_CLAP_NOTE_TRACE, #322), and a zone
  reaches a MIDI plugin that declares no MPE merged onto the zone's master
  channel (omx_clap_mpe_merge).
- The in-process stage's fault trap (#319): a SIGSEGV or SIGBUS inside an
  instance's own guard pages, or a SIGFPE, faults that stage for good and it
  carries dry; any other fault still ends the process
  (omx_fault_trap_install; omx-fault.lv2 ships as a test fixture).
- patch_get of a file or text property answers the value the plugin holds,
  asked of it by patch:Get for up to 200 ms; Sfizz's answer is read
  (plugin-hostd#396).
- An instrument heading a chain hears what reaches its declared audio input,
  as in a client of its own; only a layered instrument is handed silence
  (#310).
- MIDI 2.0 input (plugin-hostd#363): omx_clap_ump_in_ids and
  omx_clap_host_ump_in read a Universal MIDI Packet through the same note
  ids and MPE zones as MIDI 1.0, each plugin in its own dialect, and
  omx-clap-host reads it with --ump-input.

* Thu Dec 03 2026 Pau Aliagas <linuxnow@gmail.com> - 0.38.2-1
- The LV2 worker thread sleeps until a request is scheduled, no 1 ms poll
  (plugin-hostd#377).
- omx-clap-host --capabilities says chain_members=64, the most members of a
  chain (plugin-hostd#390).
- An instrument may head a chain, and two may share one as a layer (#300).

* Wed Dec 02 2026 Pau Aliagas <linuxnow@gmail.com> - 0.38.1-1
- ci: the field-dump checks read omx-contract at its v0.25.0 tag; the
  pre-rename v3.20.0 tag is gone from omx-contract. No code change.

* Tue Dec 01 2026 Pau Aliagas <linuxnow@gmail.com> - 0.38.0-1
- An instance keeps its parameter contract at the symbols' own length
  (#285): 64 B of symbol per parameter becomes rows and packed symbols;
  omx_clap_host_param_by_symbol is new (OMX_CLAP_CORE_0.38). openmixer's
  default strip as one linked CLAP: 78 184 -> 67 384 B of heap per lane.
- A modulation or a gesture is a record of its own kind (#287): the 512 tags
  (8 KB) an instance kept are gone; the same strip 67 384 -> 59 192 B of
  heap per lane at 48, 96 and 192 kHz.
- The hosted stage's output clamp only reads a leg already inside its
  ceiling (#283); the bypass dry-path delay copies blocks (#279).
- A minor of 0.M.m: an export is added, consumers rebuild against these
  headers; libomx-clap stays libomx-clap.so.1.

* Mon Nov 30 2026 Pau Aliagas <linuxnow@gmail.com> - 0.37.0-1
- Each CLAP instance holds what its plugin declares (#277, ABI 23): the
  auxiliary ports of each side, their channels, the note input's storage and
  ids, the note output's ring and the meters are sized from the plugin's
  description, never to the 64x64 limits. A 2-in/2-out instance with no note
  port: 293 776 -> 45 552 B of heap. Consumers rebuild against the ABI 23
  headers.
- Nothing of plugin-hostd is fetched, built or run here any more: the
  end-to-end tests speak the line protocol through
  tests/lib/protocol_client.sh, the hostd pin and chain tests moved to
  plugin-hostd, and make test-no-hostd-build-dep refuses each piece back.

* Sat Nov 28 2026 Pau Aliagas <linuxnow@gmail.com> - 0.36.1-1
- param_of: a CLAP parameter is named by the symbol its parameter contract
  keeps, as well as by its id
- ci: a job reading the wave's devel channel reads its base wave too
- docs: Debian is trixie only

* Fri Nov 27 2026 Pau Aliagas <linuxnow@gmail.com> - 0.36.0-1
- omx-clap-scan reads clap.mini-curve-display/3; a panel display naming a
  curve the plugin does not draw is refused (#244).
- org.openmixer.control-layout.draft/1, the cut-down shape of clap.control-
  layout/1, declared and read by omx-clap-scan under the host's rules
  (#249).
- The window tests hold that a floating window's plugin is never asked
  set_transient (#247).
- docs/panel-description.md: how any host reads org.openmixer.panel-
  description/1 (#252).
- Resource hints before any instance: the entry's org.openmixer.resource-
  hints-factory.draft/0 read by plugin id, and the LV2 adapter's entry
  offers it (#254).
- make test-transport-sabotage keeps its expected FAIL line in a log, so a
  green make test prints none (#228).

* Thu Nov 26 2026 Pau Aliagas <linuxnow@gmail.com> - 0.35.1-1
- Devel wave 2026-11-26: omx-clap-host gives an embedded window's plugin its
  scale again (clap.gui set_scale) when the screen's Xft.dpi changes (#229),
  and request_show before a window is held by a test (#230); a chain joins
  mono and stereo members, a width change between them matched, never
  refused (#232, omx_clap_chain_process_ports); the CLAP headers are named
  without a floor no channel meets; CI builds a pull request into devel, and
  a dispatch off main, on plugin-hostd's devel and the staging channel (#234).
- The vocabulary pass: omx-clap 0.35.1 (#221) and V23d (#223) merged into
  the wave; every domain stays at the package version.
- The replies of note_input, idle_hold, note_drops and note_out_drops are
  typed and named (#49): idle_hold by OMX_CLAP_REPLIES, the other three by
  plugin-hostd-protocol's table, their one home; tests/host-replies-check.py
  holds both.
- No hand-kept version floor (owner ruling 2026-11-24): packaging/deps.txt
  is gone, every dependency is named without a version and what a package
  needs at run time is generated; make test-no-floors refuses a floor coming
  back.
- The hosting codes have one home, the domain hosting shipped in
  omx-clap-contract, each code with its doc and English text; omx-contract's
  reader refuses a second copy (#156).
- OMX_PARAM_CONTRACT_UNIT_IDS maps dbPerOct to dBPerOct and dbPerS to
  dBPerS, omx-contract's renamed ids; param_info answers the standard id
  through omx_clap_param_unit_id.
- The real-time gate is omx-dsp's omx-rt-gate, run in CI, and the -devel
  package ships the core's call graphs; it found the LV2 log's vsnprintf, an
  allocating URID lookup and a system call for the thread id on the audio
  path, all gone.

* Tue Nov 24 2026 Pau Aliagas <linuxnow@gmail.com> - 0.35.0-1
- Chain 3: the host verbs check reads plugin-hostd-protocol's words from the
  domain plugin-hostd-protocol (V16) and the verb hosts are HOSTING_VERB_HOSTS
  (V29); the param-contract unit code sheet is the domain omx-param-contract,
  its renders are omx_param_units.h and omx_param_unit_ids.h, mapped onto
  omx-contract's PARAM_UNITS_CLAP_ENCODED (V23d, omx-contract 3.22.0).
- Ruling R5: the domain host, HOSTING_VERB_HOSTS and the verbs omx-clap-host
  answers are plugin-hostd-protocol's domains host, hosting-verb and
  plugin-hostd-protocol; this package no longer installs them, and its build
  and tests read them from plugin-hostd-protocol-contract and its headers.

* Tue Nov 24 2026 Pau Aliagas <linuxnow@gmail.com> - 0.34.1-1
- The packages 0.34.0 renamed obsolete their old names: omx-clap-libs
  obsoletes omx-clap-core, omx-clap-devel omx-clap-core-devel and
  omx-clap-contract omx-clap-core-contract, each below 0.34.0, so a host
  holding 0.33.x upgrades in one dnf transaction; 0.34.0 refused it on the
  files both names own (contract.d/scan, /usr/include/omx-clap-host). The
  deb packages Break and Replace theirs the same way. The renames are
  declared in packaging/renamed.txt, and no_backcompat holds the spec and
  debian/control to it (#186).

* Sun Nov 22 2026 Pau Aliagas <linuxnow@gmail.com> - 0.34.0-1
- Sorting pass: the panel words (V1), the host reply codes and track kinds (V15), the CLAP
  scale codes mapped to PARAM_SCALES (V21), the unit code sheet and omx_param_units.h (V23d),
  the rates (V25) and the CLAP terms (V27a, V27b) now owned here.

* Thu Nov 19 2026 Pau Aliagas <linuxnow@gmail.com> - 0.33.1-1
- The scan domain's x-since on SCAN_DOCUMENTS and SCAN_FIELD_SCOPES is the
  domain version that carried them, 1.0.0, not the omx-contract release 3.7.0;
  a check holds an x-since to a version of its own domain and never above its
  info.version (#139).
- The fuzz workflow checks the repository out before dnf builddep reads the
  spec (#142).
- The sources use the ERR_HOST_* names of plugin-hostd-protocol, whose first
  release is 0.6.0, so the floor is plugin-hostd-protocol >= 0.6.0 (was
  0.5.9). Floors only: no ceilings, no Conflicts, Breaks, Replaces or
  Obsoletes, no epoch (#144).
- clap-core no longer depends upward on omx-panel: OMX_CLAP_PANEL_DISPLAY_KINDS
  and the check that installed omx-panel are dropped; the display kind table is
  omx-panel's, the struct field stays a number (an ABI code) and omx-clap-scan
  prints it as a number (#145).
- ci: the deb, rpm and fuzz cells come from check-matrix and run on the runner
  it names, deb cells on arm64 (the channel's trixie development debs are arm64
  only), and Fedora 44 is out, Fedora 45 alone (#147).
- ci: the commit identity check of public-sources is on (#150).

* Thu Nov 19 2026 Pau Aliagas <linuxnow@gmail.com> - 0.33.0-1
- Floors only, no ceilings on our own packages, no epochs: omx-dsp >= 0.33.0
  (was 0.32.0 and below 0.33), omx-contract >= 3.20.0 (was 3.18.0 and below 4),
  omx-contract-data >= 3.20.0, plugin-hostd-protocol >= 0.5.9 and plugin-db
  >= 0.4.2 as before, clap-devel >= 1.2.10. New: libomx-domain >= 3.20.0 (build
  and run time), for the scan domain; omx-clap-host requires
  omx-clap-contract at its own version. The installed omx-clap.pc
  names the omx-contract and omx-dsp floors, no ceiling. The floors are
  declared once, in packaging/deps.txt (#114).
- Dropped between our packages: the Conflicts omx-clap-devel < version,
  and the Breaks and Replaces of the deb packages (#108); the channel prunes
  the old packages.
- ABI: the OMX_CLAP_CORE_0.15 symbol version node of libomx-clap is
  removed (#108), so this release is a minor, 0.33.0. The backward-compatibility
  machinery is removed: the older-ABI range, the ABI baseline gate and the
  staged dependencies (#108).
- The scan domain (contract.d/scan, moved from omx-contract): omx-clap-scan
  --fields reads its scopes from the domain through libomx-domain and refuses
  by name, exit 78, when it is absent, invalid or too old (#126).
- org.openmixer.properties/1, a plugin's file and text properties: the host
  offers omx_clap_host_property_count, _info, _get and _set (version node
  OMX_CLAP_CORE_0.33); the LV2 adapter forges it into the plugin's patch:Set
  and patch:Get (#15).
- The panel family utility, code 12 (append only), as omx-contract 3.19.0 has
  it (#130), and the display kind time_response (#118).
- The panel description layout and its codes are declared here and read nothing
  of omx-plugins; a parameter id past every table is 0xffffffff, checked at run
  time (#119, #121).
- host: omx-clap-host closes its JACK clients on SIGHUP as on SIGTERM and
  SIGINT (#125); a plugin that needs a host feature it was not offered is
  refused by name, never a crash (#116).
- ci and tests: no job sizes itself from the host's nproc (#90), no bookworm
  package cells (#99), every test target runs in a CI step (#112), and the xrun
  report sabotage forces the interleaving that loses a note (#120).
- debian: libomx-clap-dev depends on libomx-clap1 (#97).

* Fri Nov 13 2026 Pau Aliagas <linuxnow@gmail.com> - 0.32.5-1
- Built against omx-contract >= 3.18.0 and below 4, plugin-db >= 0.4.2 and
  below 0.5, and plugin-hostd-protocol >= 0.5.9 and below 0.6: every dependency
  at its newest version, served or released before it in the same pass, with
  its ceiling (D30). The installed
  omx-clap.pc names the same omx-contract floor.
- The organisation's name: FreeMixer becomes Open-Mixer and OpenMixer (#69).
- ci: an ordinary run builds against the channel, not the staging channel; the
  seed corpus check runs on every pull request, with the rtSafetyOwnThreads
  block (#70).
- 0.32.4 was never released (D29); this carries its changes.

* Fri Nov 13 2026 Pau Aliagas <linuxnow@gmail.com> - 0.32.4-1
- hosting: hosting.rt-safety.own-threads, the code a qualifier writes for a
  plugin that starts threads of its own: conditional and still groupable
  (D20, #61).
- lv2: activate is serialised against a block without a lock on the audio
  thread; since 0.32.1 every LV2 block took activate_lock there (#63).
- ci: the jobs install and check the floors the packaging states; test-fake
  runs test-identity-align (#59).

* Fri Nov 13 2026 Pau Aliagas <linuxnow@gmail.com> - 0.32.3-1
- The rpm spec's CLAP floor is 1.2.10, the Debian control's: the two packagings
  state one floor for the same headers (#50).
- fuzz: the seed corpus follows the test fixtures again, so make
  fuzz-corpus-check passes (#55).
- tests: the identity feeder's recorder counts from the cycle the source started
  in, not one cycle early (#56, #58).
- A build takes plugin-db >= 0.4.1 and below 0.5 and plugin-hostd-protocol >=
  0.5.7 and below 0.6, the newest the channel serves.

* Fri Nov 13 2026 Pau Aliagas <linuxnow@gmail.com> - 0.32.2-1
- node_label <instance> [<label word> ...] (plugin-hostd#35): a client's label
  joins the hosted node's pretty-name in JACK metadata, <label>: <plugin name>
  (<instance>), at once and after each activation; no words clears it; a label
  over 64 bytes or not UTF-8 is refused -545 and the label stays. Built against
  plugin-hostd-protocol >= 0.5.6, which declares it.
- A build takes plugin-db >= 0.4.0 and below 0.5: the release the channel
  serves, which both builds are built and tested against.
- The Debian libomx-clap-dev depends on clap-headers >= 1.2.10 and below
  2, so pkg-config omx-clap resolves on a clean trixie or bookworm system
  (#52); the devel package here already required clap-devel.
- No change to the packages: the tree ignores the LV2 build of the hosted cost
  bench (#51), and the host-verbs check in CI fetches the commit of the staged
  protocol build it installs (#53).

* Thu Nov 12 2026 Pau Aliagas <linuxnow@gmail.com> - 0.32.1-1
- Every number the host answers has its code in HOST_REPLY_CODES, with its
  English sentence and its Catalan: -2 (the instance number already taken),
  -101, -102, -104, -105, the audio server's -201 to -207 and -404 (#34);
  tests/host-reply-codes-check.py holds every number the sources answer to a
  code.
- preset_save takes mod-host's own form, <instance> <dir> <file name> <label>,
  the form plugin-hostd-protocol's table declares, and writes <dir>/<file name>
  (plugin-hostd#38).
- Language packs: omx-clap-host-langpack-<lang> (rpm) and
  omx-clap-host-l10n-<lang> (deb), one per language omx-contract lists (ca, es,
  fr, de, it, pt), each owning /usr/share/omx-clap/catalogs/<lang>.json;
  omx-clap-contract keeps the directory, and the Catalan deb takes over its
  catalog (#30). Catalan is a person's, the other languages are made by
  omx-contract translate.
- A package build runs the plain test tier (test-package); the sanitizer tiers
  run in CI (#32). make test-host-verbs runs as any user.
- Built against omx-contract >= 3.16.0 and plugin-hostd-protocol >= 0.5.5.

* Thu Nov 12 2026 Pau Aliagas <linuxnow@gmail.com> - 0.32.0-1
- A bypassed plugin's dry path is delayed by the latency the plugin publishes,
  so a bypass does not move the lane against the latency the rest of the chain
  compensates for; the crossfades read the same delayed input, on a lane and in
  a chain alike, and a sleeping plugin's skipped blocks count as silence.
- The instance ABI is 21: struct omx_clap_bypass_delay added at the tail of
  struct omx_clap_instance; no field moves, libomx-clap.so.1 stays.
- A preset load answers once the plugin has applied the preset (it has run once
  since), or PRESET_NOT_APPLIED (-544) when the host's wait for that,
  presetAppliedWaitUs, runs out (#24).
- A preset's identity is the plugin's layout recorded at add, so a plugin that
  renames its parameters later still loads the presets saved under that layout.
- Each instance's own client carries the JACK metadata plugin-hostd-protocol
  declares (node_metadata): the pretty name '<plugin name> (<instance>)' and the
  instance key a graph client matches it on; its name stays effect_<instance>
  (plugin-hostd#33).
- The LV2 adapter answers org.openmixer.properties/1, read only; a bundle
  directory with a space and a preset's file URI are decoded by
  plugin-hostd-protocol's phd_pin_path_decode.
- The LV2 adapter classifies CV, side-chain and atom ports by their shape, gives
  an instrument the inputs a CLAP instrument has, and serialises activate
  against the first run.
- The meter test and the state walks compare unsigned with unsigned, and CI
  builds the meter test and its sabotage.
- Built against plugin-hostd-protocol >= 0.5.5 and < 0.6.

* Wed Nov 11 2026 Pau Aliagas <linuxnow@gmail.com> - 0.31.2-1
- omx-clap-scan states what a plugin exports through clap.meters/1 and
  org.openmixer.param-contract/1: each meter, the contract's version and
  fingerprint (or the rule it is not trusted by) and each parameter's contract
  entry, in the text, --json and --fields
- tests/published-comp-scan.py holds omx-plugins' published omx-comp to its
  meters and contract by value (omx-plugins 0.19.3)
- the state root is made at 0700 (a looser one is brought to it), a dead
  instance's lv2-<pid>-<n> directories and .saved copies are pruned at the next
  start, and the process's cwd moves into the root
- MAX_PLUGIN_INSTANCES and MAX_TOOL_INSTANCES are read from the rendered
  contract header, not restated
- omx-clap-scan frees every path its walk and its argument list built before
  it exits
- tests: the LV2 adapter's restart bookkeeping against a cycle thread under
  ThreadSanitizer
- built against plugin-hostd-protocol >= 0.5.2 and < 0.6, plugin-db >= 0.3.1
  and < 0.4, omx-dsp >= 0.32.0 and < 0.33, omx-contract >= 3.12.0 and < 4

* Mon Nov 09 2026 Pau Aliagas <linuxnow@gmail.com> - 0.31.1-1
- the instance data races: active and latency_published are atomic (#531)
- every code's Catalan moves to catalogs/ca.json, the source sentence stays in
  data (#532)
- remote_pages, audio_ports, hide_external_ui, note_drops and note_out_drops
  refuse an instance word that is no number (#533)
- the ThreadSanitizer test program is a build product, no longer tracked (#534)
- built against plugin-hostd-protocol >= 0.5.2 and < 0.6, plugin-db >= 0.3.1
  and < 0.4, omx-dsp >= 0.32.0 and < 0.33, omx-contract >= 3.12.0 and < 4

* Sun Nov 08 2026 Pau Aliagas <linuxnow@gmail.com> - 0.31.0-1
- Held meters: a plugin that holds its block value until the host reads it is
  read at omx-dsp's host read rate, with a level meter's clip word;
  monitor_output_off ends a monitor, and a monitor ends with its connection
- curve_bind and curve_points answered through plugin-hostd-protocol's hook,
  at the rate the instance runs at
- every code omx-clap owns carries its sentence in English and Catalan
- built against omx-dsp >= 0.32.0 and < 0.33, plugin-hostd-protocol >= 0.5.0
  and < 0.6, plugin-db >= 0.3.0 and < 0.4, omx-contract >= 3.11.0

* Sat Nov 07 2026 Pau Aliagas <linuxnow@gmail.com> - 0.30.6-1
- The LV2 adapter no longer drops the worker's queue at deactivate and reset: after
  the worker thread is joined, every queued request goes through work(), every
  response through work_response and end_run is called once, on the control thread,
  before the plugin's deactivate (worker.h: what returned SUCCESS is delivered)
* Sat Nov 07 2026 Pau Aliagas <linuxnow@gmail.com> - 0.30.5-1
- data/verbs.json declares hide_external_ui as optional of plugin-hostd (and
  mod-host as not offering it): the daemon relays show_external_ui and
  hide_external_ui to the worker, and its verb check found the second declared
  for omx-clap-host alone; the host itself is unchanged
* Sat Nov 07 2026 Pau Aliagas <linuxnow@gmail.com> - 0.30.4-1
- patch_set and patch_get reach an LV2 plugin's patch:writable properties: a
  number as the parameter above the port indices, a path or a string through
  the plugin's patch port (omx_clap_lv2_patch_text_*); patch_get answers the
  value the plugin last reported. A path with spaces arrives double-quoted.
  They answered -902, so samplv1's sample file could not be set over the
  socket, by this host or through plugin-hostd
- The LV2 adapter gives the parameter of a numeric patch property by its URI
  (omx_clap_lv2_patch_param_id)
* Fri Nov 06 2026 Pau Aliagas <linuxnow@gmail.com> - 0.30.2-1
- With no display (neither DISPLAY nor WAYLAND_DISPLAY), Qt is given the
  offscreen platform before a plugin loads, unless the user set
  QT_QPA_PLATFORM: synthv1 and other Qt-linked LV2 plugins aborted with
  SIGABRT as they were instantiated
- add reads a bare clap: uri whose path holds a space with the protocol's
  phd_add_uri(), not a copy of its own
- plugin-hostd-protocol floor 0.4.1, ceiling below 0.5
* Fri Nov 06 2026 Pau Aliagas <linuxnow@gmail.com> - 0.30.1-1
- omx-dsp is taken at 0.31: >= 0.31.0 and < 0.32, so the channel's omx-dsp 0.31.0
  resolves beside this release; nothing else changes

* Fri Nov 06 2026 Pau Aliagas <linuxnow@gmail.com> - 0.30.0-1
- omx-clap-scan --json has a schema (schema/omx-clap-scan.schema.json, installed with
  the host) and a test that the JSON holds the data the text lists; docs/scan.md
  describes the output
- debian: omx-clap-contract depends on omx-contract-data with a floor and a ceiling,
  as the rpm does
- Floors and ceilings: plugin-hostd-protocol >= 0.4.0 and < 0.5, plugin-db >= 0.2.0 and < 0.3
* Wed Nov 04 2026 Pau Aliagas <linuxnow@gmail.com> - 0.29.0-1
- omx-clap-host speaks the protocol through libplugin-hostd-protocol; plugin-hostd's
  verbs and the mod-host verbs it refuses are that library's declaration and list
- The parameter contract's fingerprint is libcrypto's SHA-256: the packages build
  against OpenSSL
- omx_clap_host_open_timed() takes a NULL id again, the factory's first
  descriptor (#485)
- The hosted stage's numbers are spelled once, OMX_HOSTED_STAGE_*
- omx-clap-host answers hello (plugin-hostd-protocol 0.3.0): a session can be granted
  request tags, error words and event sequence numbers
- add: a clap: uri whose path holds a space is one uri; it answered -101
- preset_list: the scanner may take nine tenths of the rpc timeout, 4.5 s; Surge XT 1.4 needs up to 4.1 s and was refused at 3 s
- The thread pool's helpers run at the scheduling of the audio thread, not at the priority the JACK client answered at add: on a busy machine
  the helpers did next to nothing and the audio thread rendered the whole block
- The unit code table and the JSON string writer are omx-contract 3.9.0's, and the pin
  is plugin-db's: nothing is built from plugin-hostd any more
- lv2: the adapter's control writes and MIDI-out sink are direct calls on the audio path
- Floors and ceilings: omx-contract >= 3.9.0 and < 4, omx-dsp >= 0.30.0 and < 0.31,
  plugin-hostd-protocol >= 0.4.0 and < 0.5, plugin-db >= 0.2.0 and < 0.3
- Tests: the socket conformance check waits for the first answer and its dropping
  stand-in is deterministic (#483, #488); the xruns sabotage no longer reads the
  wall clock (#489); the LV2 parity harness against mod-host stays as a test, without
  its list of known faults; no copy of omx-contract's units table or JSON writer or of
  the protocol's tables is allowed in the tree
- The shared FreeMixer/.github checks replace the local copies (#477)
- The packages install their licence and a short README and no other markdown

* Wed Nov 04 2026 Pau Aliagas <linuxnow@gmail.com> - 0.28.0-1
- preset_show answers what a load would apply, on one line of JSON: a listed preset's
  name, key and location, or a preset file's document; a key the plugin does not list
  answers -523 and a file that is no preset file -524 (#480, plugin-hostd#269).
- A CLAP plugin's presets are listed by omx-clap-scan --json in a process of its own, so
  a plugin whose discovery disturbs a live instance no longer takes it down: Surge XT 1.4
  died on preset_list (#480).
- An LV2 plugin lists and loads the presets of every bundle on the LV2 path that names it
  and holds no binary (the user's, the ones Zynthian ships); a preset with a file: URI
  loads by either path, and integer, long, double and bool values apply (#480).
- preset_list and preset_get are found again in a build against plugin-hostd-protocol
  0.2.0, and a build that finds no verbs header fails instead of dropping them (#480).
- Tests: the chain end-to-end run ends at once when the host can answer nothing more, and
  the sabotage arms run side by side (#476).

* Tue Nov 03 2026 Pau Aliagas <linuxnow@gmail.com> - 0.27.0-1
- A chain runs in place: each member's plugin reads the block the member before it wrote,
  with one clamp at the chain's output, a quiet block hands the plugin one shared empty
  event list, and the LV2 adapter runs audio ports on the host's buffers instead of copying
  (#464, #465, #466, #469). On a Raspberry Pi 5 a 24-member chain costs 56 ns/sample instead
  of 165 for CLAP, 71 instead of 197 for LV2, and an 8-member chain of real work 48 instead
  of 67 ns/frame with the same output.
- A block is read for silence only for a plugin that can sleep on it, and in vector runs: a
  chain fed silence costs no more than one fed a tone (x86, 24 members: 5090 against 10854
  ns/block) (#472).
- The control tick walks only the live instances, tool ids included (#459).
- Every plugin call outside process goes through the instance's register guard (#461); an
  abandoned timed open, the stream bound and the list of binaries are checked (#462);
  take_role waits out the cycle under way and the log slot is claimed whole (#463).
- A non-finite parameter value is refused, and the sample-rate callback is honoured (#458,
  #460).
- Tests: the plugin-hostd end-to-end steps keep their directories in the run's tree and run
  against plugin-hostd v0.15.9; preset_show's instance form is exercised; the xruns test
  sees a global client opened at the first tick (#467, #468, #470, #471).

* Mon Nov 02 2026 Pau Aliagas <linuxnow@gmail.com> - 0.26.4-1
- A plugin that changed only the floating-point control registers is no longer moved to
  a worker of its own: libraries built with -ffast-math (Calf, the DPF and Zam plugins)
  set flush-to-zero when they are loaded; the guard still writes it back and counts it,
  but only a changed integer, vector or frame register isolates a plugin (#455).

* Mon Nov 02 2026 Pau Aliagas <linuxnow@gmail.com> - 0.26.3-1
- A hosted plugin's output clamp no longer calls the maths library for every sample:
  an empty plugin's hosting cost falls from 5.3 to 1.9 ns per sample on x86 (96 kHz,
  block 1024). Finite samples are unchanged, bit for bit (#453).

* Sun Nov 01 2026 Pau Aliagas <linuxnow@gmail.com> - 0.26.2-1
- Every call into a plugin goes through a guard that saves the registers the
  calling convention says a function must keep (x19-x28, d8-d15 and FPCR on
  aarch64; rbx, rbp, r12-r15, the MXCSR and x87 control words and the direction
  flag on x86-64), compares them on return and puts them back. A plugin that
  changed one is recorded once per instance, from the audio thread with no lock
  and no log, and the worker says abi_clobber with the registers, the call and
  the block, so a supervisor runs that plugin alone. The LV2 adapter guards its
  calls the same way, lilv's state save and restore included (#449).
- abi_guard.h ships in the -devel and lv2-devel packages.

* Sun Nov 01 2026 Pau Aliagas <linuxnow@gmail.com> - 0.26.1-1
- One JACK client per worker: the members of a worker share its client instead of
  opening one each, which saves a client's start (about 24 ms on a Raspberry Pi 5)
  and its shared memory per plugin (#446).
- A mono member runs inside a stereo chain: its input is the sum of both
  channels and its output goes to both, as Zynthian wires a mono plugin between
  stereo ones. The run stays one worker instead of three (#361).
- --capabilities prints what a planner may ask of the host, one word a line:
  chain_expect and mono_in_stereo. A planner reads it instead of the version.
- An option the host does not know is now an error. Before, it was ignored and
  the host started on the rest.

* Sat Oct 31 2026 Pau Aliagas <linuxnow@gmail.com> - 0.26.0-1
- chain_expect <instance> <chain>: the next add of the instance joins that chain
  at its end, in the head's client, with no JACK client of its own. plugin-hostd
  sends it for each member after a chain's first, so a chain added one plugin at
  a time no longer opens a client per member and closes it again
  (plugin-hostd#348). An add that cannot join answers -902 and leaves nothing.

* Sat Oct 31 2026 Pau Aliagas <linuxnow@gmail.com> - 0.25.4-1
- A state or a preset loads with the plugin out of processing. Most omx plugins
  refuse a load while they process, so a parameter went back to its default when
  a chain formed or a worker restarted, and a preset load was refused (#438).
- A chain's member keeps its auxiliary ports, on the head's client, so a plugin
  with a side chain such as omx-keyed-gate runs in a chain (plugin-hostd#342).

* Sat Oct 31 2026 Pau Aliagas <linuxnow@gmail.com> - 0.25.3-1
- Requires mod-host-protocol 0.10.6.f14a230-11.3 or newer: the host's ports
  listen on 127.0.0.1 and are not reached from another machine
  (plugin-hostd#333).

* Sat Oct 31 2026 Pau Aliagas <linuxnow@gmail.com> - 0.25.2-1
- The LV2 adapter sends a patch parameter only once the host has written it
  or the plugin has reported it, not every lv2:default on a new instance's
  first block. Surge XT's TTL says 0 for all 775 of them, and its LV2 gave
  digital silence; it now reads as under jalv (#433).
- A state or preset restored into a new LV2 instance is not overwritten by
  those values (#433).

* Fri Oct 30 2026 Pau Aliagas <linuxnow@gmail.com> - 0.25.1-1
- The hosting codes of the memory dimension, hosting.memory.*, for a
  qualifier to read a plugin's measured memory against a host's budget
  (plugin-qualify#114).
- The preset reader refuses a number JSON does not allow, 1. and 1.e3
  (#338).
- plugin-hostd is floored at 0.5.0, and the note-queue-full test reads its
  code from the header (#167).

* Fri Oct 30 2026 Pau Aliagas <linuxnow@gmail.com> - 0.25.0-1
- omx-clap-host describes a plugin from our extensions first, then from the
  standard CLAP params: a plugin without our extensions gets its parameters,
  their meaning and remote pages from clap.params. The library adds
  omx_clap_host_param_described, omx_clap_host_standard_pages and
  omx_clap_host_standard_page (#391).
- A chain line forms with a member that has a note port; the chain lock is
  held to its rule by a sabotage arm that fails on every run (#400).
- The host verbs check reads plugin-hostd's own declarations, from the
  release it builds against (0.15.1), and drives chain with two members (#361).

* Fri Oct 30 2026 Pau Aliagas <linuxnow@gmail.com> - 0.24.3-1
- preset_load answers an error when the plugin did not load the preset (its
  on_error, or a false from the load), and a key's path may hold a space
  written %%20 (#401).
- omx-clap-host answers pin_layout: the layout an instance has after init,
  which plugin-hostd 0.15 records in a pin that has none yet (#383).

* Thu Oct 29 2026 Pau Aliagas <linuxnow@gmail.com> - 0.24.2-1
- preset_load of an unknown location in mod-host's form (a preset URI, not a
  key of preset_get) answers the bare code again, as mod-host does, for a CLAP
  plugin as for an LV2 one (#413, #383).

* Thu Oct 29 2026 Pau Aliagas <linuxnow@gmail.com> - 0.24.1-1
- omx-clap-host answers preset_list and preset_get: the plugin's own presets,
  from its file's preset-discovery factory for a CLAP plugin and from the
  bundle's pset:Preset through the adapter for an LV2 plugin, keyed as
  docs/presets.md says (file:, plugin:, an LV2 preset's URI). Before, neither
  verb was registered and the protocol answered "not found", so a plugin-hostd
  chain showed no presets in Zynthian (#383, plugin-hostd#269).
- preset_save writes the instance into an org.openmixer.preset/2 file
  (parameters at their exact values, the state for the preset context), and
  preset_load reads one back, refusing a file for another plugin, version or
  layout with plugin-hostd's codes; an LV2 preset URI the bundle does not hold
  is answered as mod-host answers it (#383).

* Thu Oct 29 2026 Pau Aliagas <linuxnow@gmail.com> - 0.24.0-1
- The CLAP host has a thread pool: pinned real-time helper threads run the
  tasks a plugin hands to the host, granted per plugin from its
  qualification; omx-clap-host takes --thread-pool=qualified|off|on. ABI 19,
  a new version node OMX_CLAP_CORE_0.24 with omx_clap_host_thread_pool_use,
  omx_clap_host_thread_pool and omx_clap_host_thread_pool_late; the soname
  stays libomx-clap.so.1 (#395).
- fuzz_preset no_overread compares its readings only when none ran out of
  memory (#396).
- A manifest reader that runs out of memory answers its own code (#340);
  pj_write writes a lax number as a strict JSON one (#347).

* Wed Oct 28 2026 Pau Aliagas <linuxnow@gmail.com> - 0.23.2-1
- The shared verbs that plugin-hostd answers declare -901 (data/verbs.json
  and the generated header) (Sami Jawhar, #363).
- lv2_locate reads a prefixed name in work linear in the manifest; the fuzz
  corpus and the sabotage arms follow (Sami Jawhar, #370).
- preset_base64_decode refuses a third '=' as soon as it reads it (Sami
  Jawhar, #358).

* Tue Oct 27 2026 Pau Aliagas <linuxnow@gmail.com> - 0.23.0-1
- The parameter contract no longer carries migration steps: the
  org.openmixer.param-contract/1 extension is version, fingerprint and get, and
  the host's R5 rule is gone. The two removed members were the last of the
  extension's table, so a plugin that still fills them is read as before.
  libomx-clap's soname stays .so.1.
- omx-clap-scan --json writes a "labels" list on each enum parameter (the
  plugin's own text for every whole value of the range) and a "remote_controls"
  list on each plugin (page id, section, name and the eight parameter slots of
  every remote-control page).
- omx-clap-host writes xruns <count> on its feedback port, the count of xruns
  since it started, so a client of the worker can tell when the rig
  dropped a cycle.

* Tue Oct 27 2026 Pau Aliagas <linuxnow@gmail.com> - 0.23.0-1
- The parameter contract no longer carries migration steps: the
  org.openmixer.param-contract/1 extension is version, fingerprint and get,
  and the host's R5 rule is gone. The soname stays libomx-clap.so.1.

* Mon Oct 26 2026 Pau Aliagas <linuxnow@gmail.com> - 0.22.1-1
- remote_pages declares -902 beside -3: a line missing its instance is
  answered with -902 by plugin-hostd, and the shared declaration names every
  code either host answers.

* Mon Oct 26 2026 Pau Aliagas <linuxnow@gmail.com> - 0.22.0-1
- The verbs omx-clap-host shares with plugin-hostd (track_info,
  remote_pages, remote_page_get, param_info, pin_expect, note_input,
  note_on, note_off, all_notes_off) and the ones it adds for itself
  (audio_ports, hide_external_ui, idle_hold, note_drops, note_out_drops)
  are declared once in data/verbs.json, with their formats, replies,
  refusal codes and what each host owes them, and the host names them by
  their render, omx_clap_host_verbs.h. The build no longer reads
  plugin-hostd's protocol.h.
- New package omx-clap-contract (noarch): omx-clap's files in
  omx-contract's contract directory, the hosting limits and codes and now
  the verbs, move there from omx-clap-devel. omx-clap and
  omx-clap-devel require it at their version.
- Built with omx-contract 3.3.0.

* Mon Oct 26 2026 Pau Aliagas <linuxnow@gmail.com> - 0.21.0-1
- omx-clap-host runs plugin-hostd's chain line in one JACK client: chain
  <chain> <instance> ... makes the instances, in order, one chain in the
  first one's client through the library's chain, one node of the graph,
  each member running as it does in a client of its own (bypass, parameters
  and latency per plugin, the latency summed between the head's ports). A
  line for a running chain changes it in place, a member left out getting a
  client of its own back, a move in one walk; remove of a member closes the
  chain around it. A member with a note or an auxiliary port is refused. A
  line with another head and a remove of the head are all or none: a JACK
  failure part way leaves the chain and every instance as they were, a member
  stopped on the way running again with its links. A client's thread-init
  callback names its thread in one atomic store, takes no lock and writes no
  audio role, so it never races the resize tick and a client's first cycle
  runs the plugin on the audio role, never passing dry.
  OMX_CLAP_HOST_CHAIN, the Stage 0 prototype, is gone. make test-chain-host,
  make test-chain-host-tsan, make test-hostd-chain (the crash drill behind
  plugin-hostd 0.7.0) and make test-chain-host-sabotage prove it (#104).
- libomx-clap: omx_clap_chain_order puts a chain's members in a new
  order as one published walk, so a move never runs a cycle without the
  moved member (OMX_CLAP_CORE_0.21, one function added) (#104).
- libomx-clap: omx_clap_host_name_slot names a carrier's thread on the
  audio role with no lock: the thread the carrier stores in its slot holds the
  role from that store, and no role the control thread gives back covers it
  (ABI 18, the instance's audio_slot appended; OMX_CLAP_CORE_0.21) (#104).
- The fuzz harnesses hold the readers to limits of their own: the preset
  grammar's depth of 32 and the manifest rule's 16 declarations, a compact
  write whose allocation fails giving no text and a rewritten member holding
  the value its rewrite set; the library does not change (#345).
- The descriptions say what the host is: it hosts CLAP and LV2, an LV2 plugin
  running natively as a lilv instance, the adapter the mapping of its ports
  and controls to CLAP ports and parameters; omx-clap-lv2-devel says it is the
  static library linked at build time, and where LV2 runs (#352).

* Sun Oct 25 2026 Pau Aliagas <linuxnow@gmail.com> - 0.20.1-1
- The fuzz harnesses read each input by its own grammar, never by the
  reader they test: the preset file's JSON, the state body's base64 and
  lv2_locate.h's naming rule, so a reader and writer that share a mistake,
  or a reader that refuses everything, is found. Every check of fuzz/
  records the one-line bug it catches and the seed that shows it, and make
  fuzz-records proves each alone (42 records and the 12 patches of
  fuzz/sabotage/); the library does not change (#345).

* Sun Oct 25 2026 Pau Aliagas <linuxnow@gmail.com> - 0.20.0-1
- omx-clap-scan prints the panel a plugin publishes through
  org.openmixer.panel-description/1: --json carries it as "panel" (family,
  fingerprint, sections, controls, roles, displays, placementDefaults), null
  when the plugin serves none, and --fields as the scopes panel, section:<i>,
  control:<i>, role:<i>, display:<i> and placement_default:<i>. Nothing is
  filled in: an empty table is empty. omx_clap_ext.h states the extension's
  structures, held to omx-plugins' omx_panel_description.h by make
  test-panel-abi; no export changes (#337).

* Sun Oct 25 2026 Pau Aliagas <linuxnow@gmail.com> - 0.19.1-1
- lv2_locate reads a manifest in work linear in its size: each declaration
  of a namespace the plugin URI starts with read the whole text again, so a
  4 MiB manifest repeating one took 10.7 s per lookup. Past
  LV2_LOCATE_PREFIXES_MAX (16) such declarations the bundle is a candidate
  the caller opens to know; tests/lv2_locate_test.c counts the readings
  (16 for 1024 declarations). libFuzzer harnesses for the preset file, its
  state body and the manifest (fuzz/, make fuzz, fuzz-run, fuzz-sabotage,
  fuzz-coverage, fuzz-static), run in CI on every push and pull request
  (#326).

* Sat Oct 24 2026 Pau Aliagas <linuxnow@gmail.com> - 0.19.0-1
- show_external_ui tries a Wayland window first: on a session whose
  WAYLAND_DISPLAY names a compositor that answers, a plugin that offers a
  Wayland window opens its own floating toplevel there (create("wayland",
  true), show); X11 embedded, then X11 floating, follow for a plugin with no
  Wayland window and for X11 sessions. hide_external_ui and remove work the
  same on it. The host links no Wayland library and keeps no Wayland
  connection, so a build without xcb (X11=0) shows Wayland windows too, and
  hosting.window.not-built, which nothing answers any more, is gone from the
  window codes; no export changes. A plugin that offers X11 embedded but
  has no set_parent is shown floating when it offers that, where it was
  hosting.window.unsupported (#329).

* Sat Oct 24 2026 Pau Aliagas <linuxnow@gmail.com> - 0.18.0-1
- omx-clap-host shows a plugin's own window, over clap.gui and X11, on
  request: show_external_ui <N> as mod-host takes it, hide_external_ui <N>,
  and -S (--show-ui) for every plugin at its add. The plugin's window is set
  into a window of the host's titled with the plugin's name, or floats on its
  own when that is all it offers; its timers and descriptors run on the host's
  tick. With no display, or a plugin with no X11 window, the command answers
  resp -404 and a code (hosting.window.no-display, unsupported, refused,
  not-built) and the audio runs on. libxcb is linked when found at build time.
  omx_clap_host_offer_gui, in the version node OMX_CLAP_CORE_0.18, hands a
  plugin the caller's clap.gui; the library draws nothing (#180).
* Sat Oct 24 2026 Pau Aliagas <linuxnow@gmail.com> - 0.17.0-1
- omx_clap_host_resource_hints reads the resource hints a plugin declares about
  itself (org.openmixer.resource-hints.draft/0, omx-contract 3.1.0's
  RESOURCE_HINTS), asked once at create: whole or refused by code
  (hosting.resource-hints.unknown-hint, wrong-unit, out-of-range), a hint whose
  bit is clear unknown, never zero. omx_clap_resource_hint_word, _unit and
  _figure give each hint in the contract's words and units. The LV2 adapter
  reads the same hints from the TTL's omxres properties and offers them through
  the draft; omx_clap_lv2_resource_hints_why names a refusal. omx-clap-scan
  --json writes them. ABI 17; the calls are in the version node
  OMX_CLAP_CORE_0.17. omx-contract 3.1.0 or newer (#323).
* Thu Oct 22 2026 Pau Aliagas <linuxnow@gmail.com> - 0.16.0-1
- clap_chain.h, a new header of libomx-clap: the chain, an ordered list of
  stages one audio cycle runs in order, each an instance the library hosts or a
  stage of the caller's own, each with a bypass flag (a bypassed member is not
  run, copied or counted), its latency and its channel layout; the chain reports
  the sum of its non-bypassed members' latencies and tells every change of it.
  omx_clap_chain_remove takes a member out and the next cycle equals a chain built
  without it. The cycle allocates, locks and waits for nothing; a cycle longer
  than OMX_CLAP_CHAIN_FRAMES_MAX (8192) passes dry and says so. Every structure a
  consumer allocates carries its ABI and size first and a mismatch is refused,
  OMX_CLAP_CHAIN_ERR_ABI. The functions are in the version node
  OMX_CLAP_CORE_0.16 (docs/chain.md, #311).
* Thu Oct 22 2026 Pau Aliagas <linuxnow@gmail.com> - 0.15.0-1
- omx_clap_host_config_default_sized(config, caller_size) bounds the defaults' stamp to caller_size,
  never to the library's own current sizeof: a consumer whose struct is smaller, because it was built
  against an older header and not rebuilt since, is filled only that far and never overrun past its own
  allocation. caller_size too short to carry even `version` is refused whole, not a byte moved.
  omx_clap_host_config_default, unchanged, still stamps its own current size and cannot make this
  promise; prefer the sized call. The call is in the version node OMX_CLAP_CORE_0.15 (#301).
- The hosting codes' TypeScript modules (omx-clap-hosting.js,
  omx-clap-vocabulary.js and their .d.ts) move from omx-clap-devel
  to omx-clap, at the same path, so a program that only reads them at
  run time, such as plugin-qualify, needs no development package.
  pkg-config --variable=tsdir omx-clap still names that path.
* Tue Oct 20 2026 Pau Aliagas <linuxnow@gmail.com> - 0.14.0-1
- libomx-clap holds /dev/cpu_dma_latency while a hosted plugin is active,
  at 10 us by default (C1 only), 0 for no idle state, or off: one descriptor
  per process, opened at the first activate and closed at the last, so a
  crash restores the machine's default. A device that cannot be opened is
  reported by code, hosting.idle.hold-refused, declared in this tree's
  data/hosting.json, and the host runs on. omx-clap-host takes --idle-hold
  and an idle_hold command; its packages ship a udev rule giving the audio
  group the device. The calls are in the version node OMX_CLAP_CORE_0.14.
  The library ABI is 16.
- The hosting codes are this tree's: omx-contract's 16 data/hosting files
  moved here byte for byte, installed under contract.d/3/omx-clap/hosting/
  and rendered as omx_clap_vocabulary.h and the omx-clap-vocabulary
  TypeScript module, the OMX_HOSTING_ names unchanged. The six retired codes
  are removed (72 codes are left) and featuresMissingAtLoad is featuresMissing.
  omx-clap-scan --fields clap:<path>#<id> | lv2:<uri> writes one plugin's
  field dump for plugin-hostd's format tables, an LV2 plugin read from the
  adapter's lilv world with its binary never opened. omx-contract 3.0.0 or
  newer.
* Tue Oct 20 2026 Pau Aliagas <linuxnow@gmail.com> - 0.13.0-1
- Every audio port a plugin declares is described, main and auxiliary, up to
  64 a side and 64 channels a port, with the refusal codes of omx-contract for
  what the bus cannot carry; the main pair may differ in width and the carrier
  runs any width (run_ports); an LV2 plugin's main and auxiliary ports are
  told apart by the port-group rules; surround and ambisonic ports are read
  through the CLAP extensions, a rescan reported and never a restart;
  request_layout asks a plugin for the carrier's layout; omx-clap-host binds a
  JACK port per auxiliary channel. The calls, with bind_aux_input in its per-
  channel-buffer shape and bind_aux_output, are in the version node
  OMX_CLAP_CORE_0.13.
- The LV2 adapter reads an ev:EventPort MIDI port as it reads the atom MIDI
  port, hosts a control-only plugin or a MIDI sink as a pass-through tool, and
  counts a CV port against the auxiliary limit of 64 a side and nothing else:
  the cap of 8 is gone and hosting.features.cv-ports is no longer raised.
- A CLAP plugin is admitted by what its ports declare, as the LV2 adapter
  decides; the descriptor's feature list refuses nothing and hosting.clap.not-
  audio-effect is no longer raised.
- tests/clap_coverage.py measures which installed CLAP plugins the host hosts
  and which extensions they ask for and are not offered; docs/clap-
  compatibility.md names every CLAP id the host offers or reads and the test
  behind it.
- The library ABI is 14. omx-contract 2.19.0 or newer.
* Tue Oct 20 2026 Pau Aliagas <linuxnow@gmail.com> - 0.12.0-1
- The host offers a plugin clap.note-ports, clap.note-name and
  clap.voice-info: supported_dialects answers CLAP, MIDI, MIDI MPE and
  MIDI 2.0; a rescan of every note port while active asks for a restart,
  and the next activate reads the note input again; note names read through
  omx_clap_host_note_name_count and omx_clap_host_note_name; a voice count
  the plugin says changed is asked again by the tick. A note port that
  speaks MIDI 2.0 gets every channel message as its MIDI 2.0 channel voice
  message, CLAP_EVENT_MIDI2, scaled by the UMP specification's rule.
  omx-clap-scan lists a plugin's note names and its voice info.
- The host is a fuller CLAP host: timer-support, posix-fd-support (called
  by the tick), thread-pool (every task runs before request_exec returns,
  and a request made from inside exec is refused), tail, render
  (omx_clap_host_set_render), state-context (omx_clap_host_state_save_context
  and _load_context) and port activation. A plugin that answers SLEEP, or
  that is silent for its tail, is not processed until a transport change, a
  note, a sysex, a parameter event or its own request wakes it; a sleep
  never takes a sounding voice. A plugin file's presets are listed through
  its preset-discovery factory (omx_clap_host_presets), and an LV2
  adapter's entry lists the bundle's pset:Preset.
- The LV2 adapter admits more of the specification, each with the test that
  runs it: bufsz:fixedBlockLength where the host declares
  OMX_LV2_BLOCK_FIXED (a smaller JACK block re-activates the plugin, under a
  lock that serialises the lilv world); lv2:inPlaceBroken as a required
  feature; one atom port that carries MIDI and patch; a second and later
  MIDI input or output (a later input is fed empty); a MIDI tool with no
  audio port (passed through); a generator with no input of any kind, as a
  source; state:mapPath and freePath, state:threadSafeRestore,
  options:interface, units, log and stepped scale points, trigger ports
  reset after a block, a worker woken when it has work, the transport at
  every block, and param_info read from the plugin's TTL. The refusal
  hosting.topology.no-audio-input is no longer raised: a plugin with no
  input is admitted as a source, and one with only control ports keeps
  hosting.topology.no-audio-output.
- An LV2 plugin is hosted as mod-host hosts it, checked plugin by plugin
  against mod-host by the parity runner: a plugin that reports its latency
  only after its first run is no longer reset by the restart that follows (the
  LV2 instance stays active unless the rate, the block lengths or a pending
  state load need a full activate; the core's warm-up still resets it);
  control output ports start at their default, else their minimum, as mod-host
  starts them (an equalizer that reads its own output port was 18 dB loud);
  and a default state is restored only for a plugin that has a real
  state:state (an empty state wiped a synth's modulation matrix).
- tests/lv2_parity.py compares every LV2 plugin that mod-host and this
  adapter both host, from the same cycles of one input, and classifies each
  (identical, within tolerance, differs, nondeterministic, silent, crash).
  It is a test, not a part of the packages.
- The calls are in the version node OMX_CLAP_CORE_0.12. The library ABI
  is 11.
* Mon Oct 19 2026 Pau Aliagas <linuxnow@gmail.com> - 0.11.0-1
- An instrument's clap.voice-info is read at activate and answered through
  omx_clap_host_voice_info, in the version node OMX_CLAP_CORE_0.11. The
  library ABI is 8.
- A note input holds a lower and an upper MPE zone together; a master
  channel's expressions reach only the notes of its own zone, and a note that
  starts later begins with its master's last values. omx_clap_host_set_mpe
  sets one zone (members 0 ends it; OFF ends both). The library ABI is 9.
- The LV2 adapter frees the side-chain names of a plugin it refuses to open.
- The reference says what the code does: the message types each note dialect
  passes, and that there is no plugin window. A test compares those lines with
  clap_stage.h.
- The hosting headers are tested value by value against what omx-contract
  reads, and OMX_CLAP_PARAM_SCALES against omx-contract's PARAM_SCALES.
- The oracle tests take their rates from OMX_ORACLE_FULL_RATES_*, so the
  package requires omx-contract 2.16.0 or newer.
- Steadier tests: the transport over jack reads beats and seconds in one
  process(), and the LV2 worker test holds the worker inside work(). The stage
  bench builds and runs in CI.
* Sat Oct 17 2026 Pau Aliagas <linuxnow@gmail.com> - 0.10.0-1
- A CLAP note input takes note ids, an MPE zone and note end; a note port that
  prefers MIDI_MPE gets raw MIDI. The library ABI is 6.
- A plugin's note output reaches effect_<N>:midi_out, through a lock-free ring
  the audio role reads, and omx_clap_midi.h installs the MIDI form of a CLAP
  note. The library ABI is 7.
- omx-clap-host hands every plugin a transport: set_bpm, set_bpb, transport
  and -t, the beat and bar worked out from the frames played, never by adding
  increments.
- A plugin's own parameter events, modulation, gestures, rescan and text reach
  the host, and omx-clap-host answers param_info and reports param_set and
  param_gesture on the feedback socket.
- omx-clap-host takes a state root, so state:makePath is offered to plugins.
- The LV2 adapter hosts an atom control input that takes no MIDI.
- The LV2 worker's ring is the declared 16384 bytes, where the host handed it
  4096.
- The hosting limits and refusal codes are declared in data/hosting.json, and
  the headers clap_host_limits.h and hosted_stage_limits.h and a TypeScript
  module are rendered from it. They install into omx-contract's contract
  directory.
- The package requires omx-contract 2.15.0 or newer, which owns that
  directory.
* Fri Oct 16 2026 Pau Aliagas <linuxnow@gmail.com> - 0.9.0-1
- omx-clap-host runs LV2 plugins: `add lv2:<uri>` finds the bundle on
  LV2_PATH and loads it through the LV2 adapter, and a refusal answers with
  its code.
- The LV2 adapter tells a host the code of its last refusal and the LV2
  symbol of a parameter.
- LV2 CV ports work, each one a mono CLAP audio port, up to 8 each way.
- LV2 atom messages work at every rate; a reported text that fills its slot
  with no terminator is dropped instead of overrunning it. Patch parameter
  ids come in a different order than in earlier versions.
- A plugin's makePath requests stay in a directory of its own under the
  configured state root; a path that would leave it, a symbolic link or a
  request on the audio thread is refused with a code.
- A crash ends omx-clap-host at once, without writing a core dump;
  OMX_CLAP_HOST_CORE_DUMPS=1 keeps the dump for debugging a plugin.
- A burst of notes can no longer swallow the note-off that ends them: the
  last half of each block's note room is kept for note-offs and
  all-notes-off, and omx-clap-host reports what it dropped with
  note_drops <N>.

* Thu Oct 15 2026 Pau Aliagas <linuxnow@gmail.com> - 0.8.0-1
- A new header, omx_clap_raw.h, opens a CLAP plugin the raw way (dlopen,
  clap_entry, factory, a null host) for programs that do not use the core.
- The LV2 adapter takes the feature options a host applies, and installs
  omx_lv2_features.h, the one provider of the features an LV2 plugin asks for.
- The omx-dsp dependency is a floor (0.18.0) with no upper bound.

* Thu Oct 15 2026 Pau Aliagas <linuxnow@gmail.com> - 0.7.0-1
- The host's whole transport (position, bar, time signature, loop) reaches the
  plugins, and the LV2 adapter forges it as time:Position.
- A plugin with auxiliary inputs (side chains) can have them: they are fed
  silence until the host binds a pair, and LV2 port groups become CLAP inputs.
- A program hosting in process reads a plugin's clap.meters/1 through the
  library: omx_clap_host_meter_count, _info and _values.
- LV2 MIDI ports carry MIDI through clap.note-ports.
- The new library functions are in the OMX_CLAP_CORE_0.7 version node.

* Wed Oct 14 2026 Pau Aliagas <linuxnow@gmail.com> - 0.6.0-1
- LV2 numeric patch properties appear as CLAP parameters, and a value the plugin
  emits on its own is kept.
- The headers install clap_meters.h with the other core headers.
- A new package, omx-clap-host-tests, carries the worker's test fixtures for a
  program that tests itself against the worker.

* Wed Oct 14 2026 Pau Aliagas <linuxnow@gmail.com> - 0.5.0-1
- LV2 plugins keep their state: the adapter saves and restores it through
  clap.state and loads a preset through clap.preset-load. A state longer than
  1 MiB is refused on load.
- A plugin activated with blocks larger than the ones it then runs at is
  warmed up at the activated size.
- An LV2 plugin whose worker thread cannot start again after a reset stays
  unusable until it is activated again, instead of running without its worker.

* Mon Oct 12 2026 Pau Aliagas <linuxnow@gmail.com> - 0.4.2-1
- clap_host_limits.h carries CLAP_HOST_LATENCY_HOLD_MS, the hold before a hosted
  stage's new latency takes effect.

* Mon Oct 12 2026 Pau Aliagas <linuxnow@gmail.com> - 0.4.1-1
- A plugin is now prepared for playing at the block size your host runs it at.
  Before, the short warm-up after a plugin was activated used blocks of at
  most 128 frames, so a plugin that counts in frames, such as a decimator, a
  smoother or a sample-and-hold, started playing in a slightly different state
  than it would on a host running its own block size. The warm-up now uses the
  size the host activated for, and those plugins sound the same from the first
  block.

* Thu Oct 08 2026 Pau Aliagas <linuxnow@gmail.com> - 0.4.0-1
- New development package, omx-clap-lv2-devel (libomx-clap-lv2-dev on Debian):
  a library that lets a CLAP host run LV2 plugins. An LV2 plugin with one or
  two audio channels in and out is presented as a CLAP plugin, with its
  controls as parameters, its reported latency, its default settings and its
  background worker.
- A plugin the library cannot run yet (MIDI or other event ports, CV ports,
  other channel layouts, a feature it does not provide) is refused when it is
  created, with a reason the host can log.
- The CLAP host, its scanner, libomx-clap and the LV2 library now share
  one version, 0.4.0, so the packages you install together always match. The
  core library itself is unchanged from 0.3.1: same interface, same soname,
  libomx-clap.so.0.

* Thu Oct 08 2026 Pau Aliagas <linuxnow@gmail.com> - 0.3.1-1
- A plugin may have at most 2048 parameters. One that reports more is served
  its first 2048, and the host's log says so once, when the plugin is opened;
  the library no longer sizes its tables or its scans from whatever count the
  plugin gives. Its layout cannot be pinned.
- A plugin whose parameter table cannot be allocated is refused when it is
  opened, instead of being opened with the table missing.
- A parameter name the plugin did not terminate is read no further than its
  own buffer.

* Wed Oct 07 2026 Pau Aliagas <linuxnow@gmail.com> - 0.3.0-1
- A plugin whose parameter list has a hole is refused whole, never served
  short; the whole list comes in one call.
- A host can give an instance its tempo: the plugin reads it from the
  transport of every block.
- The list of host extensions has a header of its own,
  `clap_host_extensions.h`.
- The qualifier's fault plugins come with the tests (`make fixtures`).
- A plugin re-engaged after a bypass is reset on the control thread, never in
  the audio path.
- The worker message ring an in-process plugin shares with its worker thread
  ships as `omx_msgring.h`.
- The library's ABI number is 2: a program built against the 0.2 headers keeps
  working, and one built against these is refused by an older library.

* Sat Oct 03 2026 Pau Aliagas <linuxnow@gmail.com> - 0.2.0-1
- The library names the threads that carry audio with a test the host
  supplies, so every worker of a split processing chain counts as an audio
  thread.

* Thu Oct 01 2026 Pau Aliagas <linuxnow@gmail.com> - 0.1.1-1
- Plugin meters are reported the way mod-host reports its output meters.
- Before a plugin is activated, the host checks the layout that plugin-hostd
  expects.
- Answers the new plugin information commands: track_info, remote_pages,
  remote_page_get and param_info.
- Built against plugin-hostd 0.1.2.

* Tue Sep 29 2026 Pau Aliagas <linuxnow@gmail.com> - 0.1.0-1
- First package: the CLAP host, and the library it is built on with its
  development files.
