<!-- SPDX-License-Identifier: GPL-3.0-or-later -->
<!-- Copyright (C) 2026 Pau Aliagas <linuxnow@gmail.com> -->
Note dialects of an LV2 plugin: the MPE declaration
===================================================

Status: PROPOSED (2026-12-21, Open-Mixer/omx-clap#354), the term the owner's 2026-12-21 ruling asks for: MPE for an
LV2 synth is declared IN THE PLUGIN'S TTL, a TTL patch carried in packaging and posted upstream, and omx-clap reads
that term generically. A per-URI data file of plugin facts in omx-clap is not built, and no name list is kept (the
hosting rule for instruments: a plugin's descriptor declares MPE, a host never keeps a list of names). The term below
is the one choice this note makes; the code reads it from this note's first commit on, and a ruling that picks another
URI changes one string.

What a CLAP plugin says and an LV2 plugin cannot
------------------------------------------------

A CLAP plugin's note port lists the dialects it reads (`clap_note_port_info.supported_dialects`) and the one it
prefers. `CLAP_NOTE_DIALECT_MIDI_MPE` says: this port reads MIDI Polyphonic Expression itself (the MIDI Association's
RP-053: a zone's member channels, one note each, its bend, pressure and CC 74 per note). omx-clap-host then sends
such a port every channel message raw; a port that prefers MIDI and does not declare MPE gets the MIDI 1.0 downgrade
of a zone instead, every member folded onto the zone's master channel (`omx_clap_mpe_merge`, doc/reference.md "MPE").

The LV2 adapter's note port offered MIDI and CLAP only, because LV2 has no way to say MPE. So every LV2 instrument
heard the downgrade, the three that read MPE themselves (Surge XT, OB-Xf, Vitalium) included: their per-note bend
arrived channel-wide.

What exists (read 2026-12-21)
-----------------------------

| Where | MPE term? |
|---|---|
| LV2 1.18.10 (the last release, the desk's `lv2` package: every ontology in `/usr/lib64/lv2`) | none: `midi:` has `MidiEvent`, the message classes, `midi:channel`; no zone, no MPE |
| lv2/lv2 `main` (gitlab.com, 3c57dae of 2026-04-07) | none; no issue or merge request mentions MPE (GitLab search; GitHub's lv2/lv2 issues: 0) |
| JUCE's LV2 client (`juce_audio_plugin_client_LV2`, the generator of Surge XT's and OB-Xf's `dsp.ttl`) | writes nothing. JUCE declares `AudioProcessor::supportsMPE()` in every other format it writes: AU (`kAudioUnitProperty_SupportsMPE`), AUv3 (`supportsMPE`), VST2 (`canDo "MPE"`); LV2 is the one it cannot |
| DPF (`DISTRHO_PLUGIN_WANT_MIDI_AS_MPE`) | the CLAP export declares `CLAP_NOTE_DIALECT_MIDI_MPE`; the LV2 export writes nothing |
| Carla, Ardour, mod-host, lilv | no term read or written |
| Zynthian (zynthian-ui `zynthian_chain.init_MPE`) | a name list: `"JV/Surge XT", "JV/OB-Xf", "JV/TAL U-No-LX-V2", "PT"` get an MPE configuration message; no TTL term |
| The three plugins' shipped TTLs (on the Zynthian Pi, read-only) | none: Surge XT 1.3.4 and OB-Xf (nightly 2026-11-17 e03452f) `dsp.ttl`, Vitalium 20210315 `vitalium.ttl` |

No established URI exists, so one is chosen, in a namespace we own.

The term
--------

    @prefix omxmidi: <https://www.openmixer.org/ns/midi#> .

    omxmidi:mpe
        a lv2:PortProperty ;
        rdfs:label "MPE" ;
        rdfs:comment "This MIDI input reads MIDI Polyphonic Expression (MIDI Association RP-053) itself: a host sends it each member channel as it is, never folded onto the zone's master channel." .

A plugin declares it on its MIDI input port, beside the event types the port supports:

    lv2:port [
        a lv2:InputPort , atom:AtomPort ;
        atom:bufferType atom:Sequence ;
        atom:supports midi:MidiEvent ;
        lv2:portProperty omxmidi:mpe ;
        ...
    ] .

- The namespace's owner is OpenMixer (`openmixer.org`), as `https://www.openmixer.org/ns/resource-hints#` already is.
  Its home page at the URI is published with the www site; until then the URI is a name, which is all an LV2 host
  needs of it.
- A host that does not know the property ignores it: LV2 core says of `lv2:portProperty` that it "may be ignored
  without catastrophic effects" (`lv2core.meta.ttl`, 1.18.10). A patched TTL is safe in every other host.
- omx-clap reads it on the one MIDI input the adapter feeds (an atom MIDI port, an `ev:EventPort` or an
  `llext:MidiPort`, whichever is the note path's). The note port then lists `CLAP_NOTE_DIALECT_MIDI_MPE` beside MIDI
  and CLAP, and prefers it: the host sends every channel message raw, as it does a CLAP plugin that prefers MPE. A
  property on any other port says nothing: only the port the notes reach can read them.
- What the adapter writes into the LV2 buffer does not change: a CLAP MIDI event was already written as its bytes.
  Only what the host sends changes.

Alternatives considered
-----------------------

| Alternative | Why not |
|---|---|
| A per-URI facts file in omx-clap (`{uri: {noteDialects: [midiMpe]}}`) | ruled out (owner 2026-12-21): a fact about a plugin belongs in the plugin's metadata, read the same way for every plugin |
| The supplement bundles (`lv2/supplements`, `omx-lv2-supplements-<plugin>.lv2`) | the same per-plugin list in another file; the ruling puts the line in the plugin's own TTL, where its upstream can take it |
| A name list (Zynthian's `init_MPE`) | ruled out by the same hosting rule: a list is stale the day a plugin learns MPE, and names no plugin it has not heard of |
| `lv2:optionalFeature` / `lv2:requiredFeature` of the plugin | a feature is something the host passes at instantiate (`LV2_Feature`); MPE is how the port reads MIDI, not a thing the host hands over. A required feature would also refuse the plugin in every host that does not know it |
| `atom:supports omxmidi:MpeEvent` | `atom:supports` names event types; an MPE message is a `midi:MidiEvent` like any other, and a host matching `midi:MidiEvent` would be unchanged |
| A plugin class (`a omxmidi:MpeInstrument`) | CLAP declares dialects per note port, and so does this; a class says nothing about which port |
| A term in `http://lv2plug.in/ns/ext/midi#` | that namespace is LV2's: no one but LV2 may mint a name in it. If LV2 adopts an MPE term, the adapter reads it beside ours, and the TTL patches follow |
| The term declared in a contract, as RESOURCE_HINTS is | the dialect is CLAP's own constant, not a contract word: the term maps one CLAP value and lives with the adapter that reads it. The URI is unchanged if a later ruling moves the declaration |

Where the patches go
--------------------

The three plugins' TTL patches (one line on the MIDI input port, the prefix beside the others) are carried in their
packaging and posted upstream, each by its own lane after this term is settled. For Surge XT and OB-Xf, generated by
JUCE's LV2 client, the upstream form is generic too: the client writes the property when `supportsMPE()` is true, as
its AU and VST2 clients already declare it.

Tests
-----

`lv2_clap_test` mpe: a fixture plugin of the MIDI echo bundle (`#mpe`) declares `omxmidi:mpe` on its MIDI input; its
note port lists MIDI, MIDI MPE and CLAP and prefers MIDI MPE, the plain echo still MIDI and CLAP preferring MIDI, and
the property on the MIDI output alone (`#mpe-out`) declares nothing. `tests/jack_mpe_e2e.sh` rows 7 to 9 play a lower
zone of 15 into the three through omx-clap-host under jackd: `#mpe` hears each member on its own channel, the other two
the zone folded onto channel 1. `make test-lv2-mpe-sabotage` breaks each link in a copy of the sources (the read, the
face, the port read, the preference) and holds the test, or the face's POST check, red on each.
