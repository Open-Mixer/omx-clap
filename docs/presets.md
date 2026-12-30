<!-- SPDX-License-Identifier: GPL-3.0-or-later -->
<!-- Copyright (C) 2026 Pau Aliagas <linuxnow@gmail.com> -->
Presets in the worker
=====================

What omx-clap-host does with presets, for CLAP plugins and for LV2 plugins through the adapter: list a plugin's own
presets, load one, save the instance into a preset file and load that file again. The design is plugin-hostd's
(presets in the host); this page is the worker's side of it. The host never
decides a path or a name: both arrive as arguments. Where files live, user banks, rename and delete are the consumer's.

Verbs
-----

    preset_list <N>                    resp <count>
    preset_get <N> <index>             resp 0 <load_key> <name>
    preset_load <N> <load_key | file>  resp 0
    preset_save <N> <dir> <file> <label>  resp 0
    preset_show <N> <load_key | file>  resp 0 <json>
    bundle_add <bundle>                resp 0

- `preset_list` counts the plugin's own presets: a CLAP plugin's through its file's `clap.preset-discovery-factory`
  (every provider, every location, as `omx_clap_host_presets` reads them), read by `omx-clap-scan --json <file>` in a
  process of its own: the discovery runs the plugin's own code, and beside a live instance it can break it (Surge XT
  1.4 rebuilds tables its processing reads, and the instance died on the audio thread). Without the scanner beside the
  host (or `OMX_CLAP_SCAN`) it is read in process. An LV2 plugin's are listed through the adapter's entry, which lists
  every `pset:Preset` that applies to it by lilv: its bundle's, and those of every bundle on the LV2 path that names
  the plugin and holds no binary (the user's presets, a distribution's), loaded into the adapter's world at the add. An
  LV2 preset's `file:` URI is given with its directory resolved, so a preset has one key whether its bundle is reached
  through a link (plugin-hostd's narrowed world) or not, and `preset_load` takes either form. Only presets that name
  the instance's plugin count. A plugin that offers none answers `resp 0`.
- `preset_get` answers one of them, 0 to count - 1, in the listing's order: the key `preset_load` and `preset_show`
  take, and its name (the rest of the line). The key is the preset's URI for LV2, `file:<path>` for a CLAP `FILE`
  location holding one preset, `file:<path>#<key>` for one inside a container, `plugin:<key>` for a `PLUGIN` location;
  a space and a `%` in it are written `%20` and `%25`. No key starts with `/`: an absolute path is a preset file of
  ours, which plugin-hostd reads before it reaches the worker. -902 for an index that is not one. The rows are those
  of the last `preset_list`; `preset_list` reads the plugin's presets again.
- `preset_load` takes a key of `preset_get` (loaded through `clap.preset-load`), an LV2 preset's URI, or the path of a
  preset file below. A file's parameters are written as their exact values (a double, never through a float) and its
  state body is loaded with `clap.state-context` (`preset` context) or `clap.state`.
  A load is answered `resp 0` only when the plugin's `from_location` answered true and the plugin reported no error
  through the host's `clap.preset-load` `on_error` during the call (Surge XT answers true for a file it cannot open and
  reports it there); either failure answers `-104`. A `%20` or `%25` in a bare path is decoded as in a key.
- `preset_save` takes mod-host's own four words (`EFFECT_PRESET_SAVE`, the form plugin-hostd-protocol's table declares):
  the absolute directory `<dir>`, the name `<file>` and the display name `<label>`, each one word, quoted when it holds
  a space. A relative directory and a file name that is empty or holds a `/` are refused.
  - A CLAP plugin's preset is the file `<dir>/<file>` below. An existing preset file at that path keeps its `id`,
    `createdAt` and every field this host does not write; anything else at that path is refused.
  - An LV2 plugin's preset is a standard preset bundle, `<dir>/<file>.lv2`, written by lilv: `manifest.ttl` and
    `<file>.ttl`, a `pset:Preset` any LV2 host reads. A file the plugin made in its own directory (`state:makePath`) is
    copied into the bundle and named relative to it, so the bundle can be moved; any other path is named whole. A save
    whose file cannot be copied is refused. The bundle joins the adapter's world at once: `preset_list` counts it and
    `preset_load` takes its URI without a restart. A save over it replaces the preset.
- `bundle_add` takes the absolute path of an LV2 bundle written since the host started, by another host or by hand: the
  presets it holds are listed and load from then on. A bundle held already, by whatever name, is `resp 0` and changes
  nothing; a path that is no bundle answers `resp -902`. `bundle_remove` is not offered.
- `preset_show` answers what a load would apply, on one line of JSON: for a file, the document with each state body's
  `bytes` replaced by its decoded `size`; for a listed preset, its `name`, `loadKey` and `location`.

  For a listed preset `loadKey` is the key inside its location and `location` names where it lives: `plugin` for a
  `PLUGIN` location (a `plugin:<key>` key, or an LV2 preset's URI), `file://<path>` for a file, `loadKey` then the key
  inside a container or null for a file of one preset. A key the last `preset_list` does not hold is looked for in a
  listing read again; one the plugin does not list answers -523 (`PRESET_NOT_OFFERED`), and a file that is no preset
  file -524 (`PRESET_INVALID`): the codes the domain plugin-hostd-protocol declares for `preset_show`, not `preset_load`'s
  `resp -104 <code>`.

An LV2 preset's file stays parsed after its load, so the same preset, or another one in that file, loads without reading
it again. Every load compares the file's device, inode, size and times of last write and last change (to the nanosecond)
with those it was read at, and a file that differs is read again. The files kept are 16 MiB together at most
(`OMX_HOSTED_STAGE_STATE_MAX_BYTES`, the largest state a load takes), the one used longest ago let go first; a larger
file is read at each load. The state made of a preset is kept too, as text and parsed, 1 MiB of text together at
most, so a preset loaded again is applied at once: nothing is read, made or parsed while its files are as they were.
`preset_list` lets go of all of them and reads every file as it is then.

An LV2 plugin's first load of a preset costs no more than the next one: after its `add` the host makes up to 32 of its
presets ahead, one a tick of the control loop, once no command came for 20 ms. A preset whose files are larger than
256 KiB together is left to its first load, and none is made ahead once the presets made hold 512 KiB of text.

An LV2 preset with nothing to apply is refused with the same `-104`, and the plugin keeps its values: its file is gone,
cannot be read, or states no port value and no property of the preset, also when an earlier load read it. A preset of a
plugin with no input control may hold nothing: it loads while its file can be read.

After a load the host reports every parameter whose value the load moved as mod-host's `param_set <N> <symbol> <value>`
feedback line, the same line a value the plugin moves by itself gives (plugin-hostd relays it as the parameter-feedback
event). The plugin's own output events go out first, then each value that is not the one the controllers know, once: in
the tick after the reply, and again while the plugin runs its next blocks, for one that takes a load on its audio thread.
A plugin that asks for its values to be read again (`params.rescan` with `CLAP_PARAM_RESCAN_VALUES`, all it says of a
program picked in its own window) is read and told the same way.

The file
--------

The console's `org.openmixer.preset` format, extended additively: a CLAP plugin's. `org.openmixer.preset/1` is params-only and stays
valid; a file with a state body is `org.openmixer.preset/2`. Any other version is refused, never guessed. Its JSON Schema
is this tree's domain `omx-clap/preset` (`contract.d/omx-clap/preset/preset.json`, the sheet `OMX_CLAP_PRESET_SCHEMA`
whose `x-value` is the schema), installed by omx-clap-contract at `<contractdir>/omx-clap/preset/preset.json`; a host and
a plugin's factory presets are checked against it there (owner ruling 2026-12-18: it was plugin-hostd's
`/usr/share/plugin-hostd/preset.schema.json`). `make check-preset-schema` holds it to `tests/fixtures/presets`.

    {
      "format": "org.openmixer.preset/2",
      "plugin": { "id": "<plugin id>", "version": "<descriptor version>", "fingerprint": "omx-layout/1:<sha256>" },
      "id": "<stable id>", "name": "<display name>",
      "createdAt": "2026-10-22T21:00:00Z", "modifiedAt": "2026-10-22T21:00:00Z",
      "carries": "params+state",
      "params": [ { "symbol": "<symbol>", "unit": "none", "value": 0.25 } ],
      "state": { "encoding": "base64", "context": "preset", "bytes": "<base64>" }
    }

- `plugin.id` is the CLAP id, or the LV2 plugin's URI. `plugin.version` is the descriptor's version (for LV2 the
  adapter's `<lv2:minorVersion>.<lv2:microVersion>`). `plugin.fingerprint` is the plugin's parameter layout digest,
  the `omx-layout/1` digest of a plugin's pin (`plugin-db/pin.h`): every parameter `clap.params` gives, its id,
  name, range, default and flags, as the instance had them after `init()`, recorded at its `add`. A preset belongs to
  the plugin's binary, not to the state a patch left it in: a plugin whose parameter names follow its patch (Surge XT)
  keeps its fingerprint across patches. A file whose id, version or fingerprint differs from the instance's is refused
  with `PRESET_PLUGIN_CHANGED` and nothing of it is applied.
- `id` is minted by the consumer; a save that finds none writes one (the plugin id and the save's time).
- `carries` is `params` when the plugin has only declared parameters (no `clap.state`), otherwise `params+state`: the
  values and the state body are both read. A `/1` file, or a `/2` that carries `params`, has no `state`.
- `params`: every parameter row, `symbol` a name `param_set` takes: an LV2 control port's symbol, a CLAP id in decimal
  (what `preset_save` writes) or the symbol of the plugin's parameter contract (what a factory preset writes). A row the
  plugin has no parameter for is passed over and told on the host's stderr; a file that holds nothing else is
  `PRESET_INVALID`. `value` the plain value printed with 17 significant digits, so it reads back to the same double.
- `state.context` is `preset`. `lv2` is read and no longer written: omx-clap-host 0.43.0 and earlier saved an LV2
  plugin's preset in this form, the body its state as Turtle, and `preset_load` still takes such a file by its path.
- Optional fields `alias` (12 characters at most), `bank`, `tags` and `description` are written by the consumer and
  kept on rewrite; so is any field this host does not know.

Refusals
--------

A refused preset verb answers `resp -104 <code>`, the code one of plugin-hostd's preset refusals:

| Code | When |
|---|---|
| `PRESET_NOT_OFFERED` | the key names no preset of the plugin, or an LV2 preset whose file gives nothing to apply, or the plugin offers no `clap.preset-load` for a key of `preset_get` |
| `PRESET_INVALID` | the file cannot be read or written, is not JSON, lacks a field, or has a state body that is not base64 |
| `PRESET_NEEDS_STATE` | the file carries state and the plugin has no `clap.state` to take it |
| `PRESET_PLUGIN_CHANGED` | the file's plugin id, version or fingerprint is not the instance's; an unknown format version also answers it with `PRESET_INVALID` |
| `LOAD_REFUSED` | the plugin refused the load (or the save) of its state or preset |
| `PRESET_NOT_APPLIED` | the plugin took the preset (or a preset file's state) and had not run once since when the wait for that ran out (`presetAppliedWaitUs` of `data/hosting.json`): its values may still be the previous ones. An instance that was processing is answered only once its plugin has run since the load, so a value read after `resp 0` is the preset's. An LV2 plugin, and a CLAP plugin that offers `org.openmixer.live-load/1`, takes the load while it runs: its values are the preset's at once, and it never has this answer |

An unknown instance answers mod-host's `-1`.

Tests
-----

`make test-jack-presets` (`tests/jack_presets_e2e.sh`): through the host over its socket in a private PipeWire, a
CLAP plugin with state and parameters (`tests/fake_mover.clap`) and real plugins of the worker image when present:
save then load into a fresh instance reproduces every parameter value exactly, compared as values; a changed version
and a changed fingerprint refuse; a params-only plugin writes `carries` `params`; a plugin that ships factory presets
lists a nonzero count, and a listed one loads. Each of these checks has a sabotage arm. For an LV2 plugin (the host fixture, and the path fixture whose state is a
file): a save writes the bundle alone, lists at once, loads back and is replaced by the next save; the bundle holds the
file; a bundle written after the start loads once `bundle_add` names it; a preset file of the earlier form still loads.
