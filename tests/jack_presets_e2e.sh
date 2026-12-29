#!/usr/bin/env bash
# SPDX-License-Identifier: GPL-3.0-or-later
# Copyright (C) 2026 Pau Aliagas <linuxnow@gmail.com>
#
# what a load moved is told on the feedback port, each value once, and nothing that it left alone.
#
# preset_list (its discovery run by omx-clap-scan, out of the host's process), preset_get, preset_load and preset_show over the host's socket (docs/presets.md), in a PipeWire of its own: the script
# re-runs itself in a private user, net, pid and mount namespace, starts pipewire on a private runtime dir and the host
# with tests/fake_synth.clap, whose preset-discovery factory lists two presets of a PLUGIN location for synth-poly (one
# also naming a plugin of another format), one for the file's plain synth only that synth-poly's list leaves out
# (FAKE_SYNTH_PRESET_OTHER), and the .fspreset files of FAKE_SYNTH_PRESET_DIR (one file of one
# preset, one container of two). Each listed key loads, and the plugin is handed the location and key it named.
#
# OMX_CLAP_HOST:   the binary (default ./omx-clap-host)
# PRESETS_PORT:    the socket port (default 5575)
# FIXTURES:        the directory of fake_synth.clap (default tests/)
# LV2_BUNDLES:     the directory holding omx-host-fixture.lv2, omx-path-fixture.lv2 and omx-property-fixture.lv2, built (default build/lv2)
# OMX_REPLY_HOST_NO_PARAM_CONTRACT_RESP: the resp of reply.host.no-param-contract, plugin-hostd-protocol's domain host,
#                  read from its <plugin-hostd-protocol/vocabulary.h> by make test-jack-presets

set -u
: "${OMX_REPLY_HOST_NO_PARAM_CONTRACT_RESP:?}"

here=$(cd "$(dirname "$0")" && pwd)
root=$(dirname "$here")
host=${OMX_CLAP_HOST:-$root/omx-clap-host}
port=${PRESETS_PORT:-5575}
fixtures=${FIXTURES:-$here}
bundles=${LV2_BUNDLES:-$root/build/lv2}

if [ -z "${PRESETS_INSIDE:-}" ]; then
    for f in "$host" "$fixtures/fake_synth.clap" "$fixtures/fake_mover.clap" "$fixtures/fake_ext.clap" \
             "$bundles/omx-host-fixture.lv2/omx-host-fixture.so" "$bundles/omx-path-fixture.lv2/omx-path-fixture.so" \
             "$bundles/omx-property-fixture.lv2/omx-property-fixture.so" \
             "$bundles/omx-patch-fixture.lv2/omx-patch-fixture.so"; do
        [ -e "$f" ] || { echo "missing $f" >&2; exit 2; }
    done
    PRESETS_INSIDE=1 OMX_CLAP_HOST=$host PRESETS_PORT=$port LV2_BUNDLES=$bundles \
        exec unshare --user --map-root-user --net --pid --fork --mount-proc "$0" "$@"
fi

runtime=$(mktemp -d /tmp/omx-clap-host-presets.XXXXXX)
export XDG_RUNTIME_DIR=$runtime PIPEWIRE_RUNTIME_DIR=$runtime PULSE_RUNTIME_PATH=$runtime/pulse
unset DBUS_SESSION_BUS_ADDRESS
cleanup() {
    kill -TERM -- -1 2>/dev/null
    wait 2>/dev/null
    rm -rf "${runtime:?}"
}
trap cleanup EXIT

ip link set lo up 2>/dev/null

mkdir -p "$runtime/user presets"
printf 'File One\n' >"$runtime/user presets/one.fspreset"
printf '#container\nBox A=a\nBox B=b\n' >"$runtime/user presets/box.fspreset"
export FAKE_SYNTH_PRESET_DIR="$runtime/user presets" FAKE_SYNTH_PRESET_LOG=$runtime/loads.txt FAKE_SYNTH_PRESET_OTHER=1
export FAKE_SYNTH_PRESET_PIDS=$runtime/listing-pids.txt
# the scanner the host runs for a CLAP listing: a stand-in that runs the real one, or by $runtime/scan-mode is slow (it
# outlives the host's deadline), crashes, or writes no JSON
cat >"$runtime/scan-standin.sh" <<SH
#!/bin/sh
case "\$(cat "$runtime/scan-mode" 2>/dev/null)" in
slow) exec sleep 30 ;;
surge) sleep 4.1; exec "$root/omx-clap-scan" "\$@" ;;
crash) kill -SEGV \$\$ ;;
junk) echo 'not json' ;;
*) exec "$root/omx-clap-scan" "\$@" ;;
esac
SH
chmod +x "$runtime/scan-standin.sh"
export OMX_CLAP_SCAN=$runtime/scan-standin.sh
export FAKE_MOVER_AT=1000000000

pipewire >"$runtime/pw.log" 2>&1 &
pwpid=$!
for _ in $(seq 50); do [ -S "$runtime/pipewire-0" ] && break; sleep 0.1; done
[ -S "$runtime/pipewire-0" ] || { echo "pipewire did not come up" >&2; cat "$runtime/pw.log" >&2; exit 2; }

# the LV2 path reaches the fixture's bundle through a link, as plugin-hostd's world narrowed to the plugin does, and holds
# a user's preset of the fixture in a bundle of its own, reached through a linked directory: its file: URI lists by the
# real directory, the one other hosts name it by, and loads by either
mkdir -p "$runtime/world" "$runtime/user/my-fixture.lv2"
ln -s "$bundles/omx-host-fixture.lv2" "$runtime/world/omx-host-fixture.lv2"
ln -s "$bundles/omx-path-fixture.lv2" "$runtime/world/omx-path-fixture.lv2"
ln -s "$bundles/omx-property-fixture.lv2" "$runtime/world/omx-property-fixture.lv2"
# the patch fixture with 2600 more writable properties, as a plugin of a whole hardware synth declares (OsTIrus: 2616)
cp -r "$bundles/omx-patch-fixture.lv2" "$runtime/world/omx-many-fixture.lv2"
python3 - "$runtime/world/omx-many-fixture.lv2/omx-patch-fixture.ttl" <<'PY'
import sys
fx = 'urn:openmixer:test:patch-fixture'
names = ['%s#zz_%04d' % (fx, i) for i in range(2600)]
with open(sys.argv[1], 'a') as out:
    out.write(''.join('<%s> a lv2:Parameter ; rdfs:range atom:Float ; rdfs:label "Z" ; lv2:minimum 0.0 ; lv2:maximum 1.0 ;'
                      ' lv2:default 0.0 .\n' % n for n in names))
    out.write('<%s> patch:writable %s .\n' % (fx, ' , '.join('<%s>' % n for n in names)))
PY
ln -s "$runtime/user" "$runtime/user-link"
cat >"$runtime/user/my-fixture.lv2/manifest.ttl" <<'TTL'
@prefix lv2:  <http://lv2plug.in/ns/lv2core#> .
@prefix pset: <http://lv2plug.in/ns/ext/presets#> .
@prefix rdfs: <http://www.w3.org/2000/01/rdf-schema#> .
<Mine.ttl> a pset:Preset ; lv2:appliesTo <urn:openmixer:test:host-fixture> ; rdfs:seeAlso <Mine.ttl> .
TTL
cat >"$runtime/user/my-fixture.lv2/Mine.ttl" <<'TTL'
@prefix lv2:   <http://lv2plug.in/ns/lv2core#> .
@prefix pset:  <http://lv2plug.in/ns/ext/presets#> .
@prefix rdfs:  <http://www.w3.org/2000/01/rdf-schema#> .
@prefix state: <http://lv2plug.in/ns/ext/state#> .
@prefix xsd:   <http://www.w3.org/2001/XMLSchema#> .
<> a pset:Preset ; lv2:appliesTo <urn:openmixer:test:host-fixture> ; rdfs:label "mine" ;
    lv2:port [ lv2:symbol "gain_db" ; pset:value -12 ] ;
    state:state [ <urn:openmixer:test:host-fixture#offset_db> "-6.0"^^xsd:float ] .
TTL

LV2_PATH=$runtime/world:$runtime/user-link "$host" -n -p "$port" -f $((port + 3)) >"$runtime/host.log" 2>&1 &
pid=$!
for _ in $(seq 100); do grep -q 'ready!' "$runtime/host.log" && break; sleep 0.1; done
grep -q 'ready!' "$runtime/host.log" || { echo "omx-clap-host did not come up" >&2; cat "$runtime/host.log" >&2; exit 2; }

python3 -I - "$port" "$fixtures/fake_synth.clap" "$runtime" "$fixtures/fake_mover.clap" "$fixtures/fake_ext.clap" "$pid" "$pwpid" <<'PY'
import base64, json, os, signal, socket, sys, time
port, synth, runtime, mover, ext, host_pid = int(sys.argv[1]), sys.argv[2], sys.argv[3], sys.argv[4], sys.argv[5], sys.argv[6]
pwpid = int(sys.argv[7])
s = socket.create_connection(('127.0.0.1', port), timeout=20)
def ask(line):
    s.sendall(line.encode() + b'\0')
    buf = b''
    while not buf.endswith(b'\0'):
        chunk = s.recv(65536)
        if not chunk:
            raise SystemExit('FAIL the host closed the socket after: ' + line)
        buf += chunk
    return buf.rstrip(b'\0').decode()
failed = 0
class Told:
    """the values the host tells its controllers on its feedback port"""
    def __init__(self, port):
        self.s = socket.create_connection(('127.0.0.1', port), timeout=20)
        self.buf = b''
    def lines(self, n, want=None):
        """the param_set lines of instance n since the last call: read until `want` came (10 s at most, no wait without
        one), and on until the port was quiet for 0.3 s"""
        got, end = [], time.monotonic() + 10
        while True:
            self.s.settimeout(0.3)
            try:
                chunk = self.s.recv(65536)
            except socket.timeout:
                if want is None or want in got or time.monotonic() > end:
                    return got
                continue
            if not chunk:
                return got + ['the port closed']
            *whole, self.buf = (self.buf + chunk).split(b'\0')
            got += [l.decode() for l in whole if l.startswith(b'param_set %d ' % n)]
told = Told(port + 3)
def save(n, path, label):
    """preset_save in this host's older order: <instance> <dir> <file name> <label>, each word quoted"""
    return ask('preset_save %d "%s" "%s" "%s"' % (n, os.path.dirname(path), os.path.basename(path), label))


def check(ok, what):
    global failed
    print(('ok   ' if ok else 'FAIL ') + what)
    failed += not ok
def loads():
    try:
        return open(runtime + '/loads.txt').read().splitlines()
    except OSError:
        return []

check(ask('add clap:%s#org.omx-clap-host.test.synth-poly 1' % synth) == 'resp 1', 'the synth is added')
d = runtime + '/user%20presets/'
want = [('plugin:init', 'Init'), ('plugin:bright', 'Bright "pad"'),
        ('file:' + d + 'box.fspreset#a', 'Box A'), ('file:' + d + 'box.fspreset#b', 'Box B'),
        ('file:' + d + 'one.fspreset', 'File One')]
count = ask('preset_list 1')
check(count == 'resp %d' % len(want), 'preset_list counts the presets for synth-poly and leaves out the one for the plain synth (%s)' % count)
try:
    pids = open(runtime + '/listing-pids.txt').read().split()
except OSError:
    pids = []
check(pids and host_pid not in pids, "the plugin's preset discovery ran in a process of its own, never beside the instance in the host's (%s, host %s)"
      % (pids, host_pid))
# a scanner that fails is a refusal (-515 NO_PRESET_LIST), inside the host's deadline, and never a listing in process
import time
for mode, what in (('slow', 'outlives the deadline'), ('crash', 'crashes'), ('junk', 'writes no JSON')):
    open(runtime + '/scan-mode', 'w').write(mode)
    t = time.time()
    r = ask('preset_list 1')
    took = time.time() - t
    try:
        pids = open(runtime + '/listing-pids.txt').read().split()
    except OSError:
        pids = []
    check(r == 'resp -515' and took < 4.9 and host_pid not in pids,
          'a scanner that %s: the listing is refused in %.1f s, under the rpc timeout, and not made in process (%s, %s)'
          % (what, took, r, pids))
# a plugin whose discovery takes 4.1 s (Surge XT 1.4: 3.6 to 4.1 s) is listed, inside plugin-hostd's 5 s rpc timeout
open(runtime + '/scan-mode', 'w').write('surge')
t = time.time()
r = ask('preset_list 1')
took = time.time() - t
check(r == count and 4.0 < took < 4.9, 'a scanner that needs 4.1 s still lists, in %.1f s, under the rpc timeout (%s, want %s)' % (took, r, count))
open(runtime + '/scan-mode', 'w').write('real')
check(ask('preset_list 1') == count, 'the real scanner lists again: %s' % count)
# preset_show of a key the listing lacks reads the listing made; it does not run the scanner again
open(runtime + '/scan-mode', 'w').write('slow')
t = time.time()
r = ask('preset_show 1 plugin:nowhere')
check(r == 'resp -523' and time.time() - t < 1, 'preset_show of a key the listing lacks answers -523 without a second scan (%s, %.1f s)'
      % (r, time.time() - t))
open(runtime + '/scan-mode', 'w').write('real')
got = [ask('preset_get 1 %d' % i) for i in range(len(want))]
check(got == ['resp 0 %s %s' % kn for kn in want], 'preset_get gives each key, a space written %%20, and its name: %s' % got)
check(not any(k.split(' ')[2].startswith('/') for k in got), 'no key is an absolute path, which plugin-hostd reads as a preset file')
check(ask('preset_get 1 %d' % len(want)) == 'resp -902', 'an index past the list answers -902')
check(ask('preset_get 1 x') == 'resp -902', 'an index that is no number answers -902')
check(ask('preset_list 9') == 'resp -3', 'an instance that does not exist answers -3')
path = runtime + '/user presets/'
for (key, name), record in zip(want, ['1|-|init', '1|-|bright', '0|%sbox.fspreset|a' % path, '0|%sbox.fspreset|b' % path,
                                      '0|%sone.fspreset|-' % path]):
    before = len(loads())
    r = ask('preset_load 1 ' + key)
    check(r == 'resp 0' and loads()[before:] == [record], 'preset_load %s hands the plugin %s (%s, %s)' % (key, record, r, loads()[before:]))
check(ask('preset_load 1 plugin:missing') != 'resp 0', 'a key the plugin refuses is not answered resp 0')
# preset_show of a listed preset: its name, the key inside its location, and the location
def shown(line):
    r = ask(line)
    try:
        return json.loads(r[len('resp 0 '):]) if r.startswith('resp 0 ') else r
    except ValueError:
        return r
check(shown('preset_show 1 plugin:bright') == {'name': 'Bright "pad"', 'loadKey': 'bright', 'location': 'plugin'},
      'preset_show of a PLUGIN key names it, its key and the plugin as its location: %s' % shown('preset_show 1 plugin:bright'))
r = shown('preset_show 1 file:' + d + 'box.fspreset#b')
check(r == {'name': 'Box B', 'loadKey': 'b', 'location': 'file://' + path + 'box.fspreset'},
      'preset_show of a preset inside a container: its key inside it and the file, the space decoded: %s' % r)
r = shown('preset_show 1 file:' + d + 'one.fspreset')
check(r == {'name': 'File One', 'loadKey': None, 'location': 'file://' + path + 'one.fspreset'},
      'preset_show of a file of one preset: no key inside it: %s' % r)
check(ask('preset_show 1 plugin:missing') == 'resp -523', 'preset_show of a key the plugin does not list answers -523 PRESET_NOT_OFFERED')
check(ask('preset_show 9 plugin:init') == 'resp -3', 'preset_show of an instance that does not exist answers -3')
# a file: key, a space in its path written %20 (#401; an absolute path with no file: is a preset file of ours), and a file: key the plugin reports through on_error while answering true
before = len(loads())
r = ask('preset_load 1 file:' + (runtime + '/user presets/one.fspreset').replace(' ', '%20'))
check(r == 'resp 0' and loads()[before:] == ['0|%sone.fspreset|-' % path], 'a file: key with %%20 is decoded and loads (%s, %s)' % (r, loads()[before:]))
r = ask('preset_load 1 file:' + (runtime + '/user presets/none.fspreset').replace(' ', '%20'))
check(r != 'resp 0', 'a file: key the plugin reports through on_error is not answered resp 0 (%s)' % r)

lv2 = 'urn:openmixer:test:host-fixture'
own = os.path.realpath(runtime + '/world/omx-host-fixture.lv2')
check(ask('bundle_add ' + own) == 'resp 0', "bundle_add takes a plugin's own bundle before the plugin is added, reached by a link in the world")
check(ask('add %s 2' % lv2) == 'resp 2', 'the LV2 fixture is added through the adapter')
check(ask('preset_list 2') == 'resp 3', "preset_list counts the bundle's two presets for the fixture, not the CV twin's, and the user's one")
rows = [ask('preset_get 2 %d' % i) for i in range(3)]
mine = 'file://' + runtime + '/user/my-fixture.lv2/Mine.ttl'
check(sorted(rows) == sorted(['resp 0 %s-preset:loud loud' % lv2, 'resp 0 %s-preset:quiet quiet' % lv2, 'resp 0 %s mine' % mine]),
      "preset_get gives each LV2 preset's URI as its key and its label, a file: URI by its real directory: %s" % rows)
check(ask('param_get 2 gain_db').split()[-1] in ('-20.0000', '-20.000000', '-20'), 'gain at its default before: %s' % ask('param_get 2 gain_db'))
check(ask('preset_load 2 ' + mine) == 'resp 0', "the user's preset loads by the URI its real directory gives")
r = ask('param_get 2 gain_db')
check(r.split()[-1] in ('-12.0000', '-12.000000', '-12'), 'and its pset:value -12, an integer literal (an atom:Int), sets the gain: %s' % r)
check(ask('preset_load 2 file://' + runtime + '/user-link/my-fixture.lv2/Mine.ttl') == 'resp 0', 'and by the one the link gives')
check(ask('preset_load 2 file://' + runtime + '/user/my-fixture.lv2/None.ttl') == 'resp -104 PRESET_NOT_OFFERED',
      'a file: URI of no preset of the plugin is refused')
check(ask('preset_load 2 %s-preset:quiet' % lv2) == 'resp 0', 'a listed LV2 key loads')
r = shown('preset_show 2 %s-preset:quiet' % lv2)
check(r == {'name': 'quiet', 'loadKey': '%s-preset:quiet' % lv2, 'location': 'plugin'}, 'preset_show of an LV2 preset names it by its label and URI: %s' % r)
r = shown('preset_show 2 ' + mine)
check(r == {'name': 'mine', 'loadKey': mine, 'location': 'plugin'}, "preset_show of the user's LV2 preset: its URI is its key: %s" % r)
check(ask('preset_load 2 %s-preset:none' % lv2) != 'resp 0', 'an LV2 key the bundle does not hold is refused')

# a preset bundle written after the host started: unknown until bundle_add names it, and then it lists and loads
def bundle(name, label, gain):
    """a user's preset bundle of the fixture, as an LV2 host writes one: its directory and its preset's URI"""
    where = '%s/late/%s.lv2' % (runtime, name)
    os.makedirs(where)
    prefixes = ('@prefix lv2: <http://lv2plug.in/ns/lv2core#> .\n@prefix pset: <http://lv2plug.in/ns/ext/presets#> .\n'
                '@prefix rdfs: <http://www.w3.org/2000/01/rdf-schema#> .\n')
    applies = 'a pset:Preset ; lv2:appliesTo <%s>' % lv2
    open(where + '/manifest.ttl', 'w').write('%s<p.ttl> %s ; rdfs:seeAlso <p.ttl> .\n' % (prefixes, applies))
    open(where + '/p.ttl', 'w').write('%s<> %s ; rdfs:label "%s" ; lv2:port [ lv2:symbol "gain_db" ; pset:value %s ] .\n'
                                      % (prefixes, applies, label, gain))
    return where, 'file://%s/p.ttl' % where
gain = lambda: float(ask('param_get 2 gain_db').split()[-1])
def listed(n):
    return [ask('preset_get %d %d' % (n, i)) for i in range(int(ask('preset_list %d' % n).split()[1]))]
where, late = bundle('late', 'late', '-9.0')
check(ask('preset_load 2 ' + late) == 'resp -104 PRESET_NOT_OFFERED', 'a bundle written after the start is not known yet')
r = ask('bundle_add ' + where)
check(r == 'resp 0', 'bundle_add takes a bundle (%s)' % r)
check('resp 0 %s late' % late in listed(2), 'its preset is listed: %s' % listed(2))
r = ask('preset_load 2 ' + late)
check(r == 'resp 0' and abs(gain() + 9) < 1e-4, 'and loads: %s, gain %s' % (r, gain()))
check(ask('bundle_add ' + where) == 'resp 0' and len(listed(2)) == 4, 'the same bundle added again is listed once: %s' % listed(2))
check(ask('bundle_add ' + runtime + '/user/my-fixture.lv2') == 'resp 0' and len(listed(2)) == 4,
      'nor is one the LV2 path reached through a link, added by its own name: %s' % listed(2))
for bad in ('relative.lv2', runtime + '/none.lv2', runtime + '/user'):
    check(ask('bundle_add ' + bad) == 'resp -902', 'bundle_add of what is no bundle is refused: ' + bad)

# preset_save of an LV2 plugin is a standard preset bundle, <dir>/<file name>.lv2, never a file of ours
home = runtime + '/user presets'
check(ask('param_set 2 gain_db -15') == 'resp 0', 'gain set to -15')
r = save(2, home + '/warm', 'Warm Pad')
check(r == 'resp 0', 'preset_save of the LV2 plugin (%s)' % r)
check(not os.path.exists(home + '/warm'), 'it writes no org.openmixer.preset: %s' % os.listdir(home))
wrote = sorted(os.listdir(home + '/warm.lv2')) if os.path.isdir(home + '/warm.lv2') else None
check(wrote == ['manifest.ttl', 'warm.ttl'], 'the bundle warm.lv2 holds its manifest and its preset: %s' % wrote)
row = [r.split(' ', 3) for r in listed(2) if r.endswith(' Warm Pad')]
check(len(row) == 1 and row[0][2].endswith('/warm.lv2/warm.ttl'), 'the saved preset is listed at once, by its label: %s' % row)
warm = row[0][2] if row else 'none'
check(ask('param_set 2 gain_db -3') == 'resp 0' and abs(gain() + 3) < 1e-4, 'gain moved to -3')
r = ask('preset_load 2 ' + warm)
check(r == 'resp 0' and abs(gain() + 15) < 1e-4, 'and loads back without a restart: %s, gain %s' % (r, gain()))
check(ask('param_set 2 gain_db -18') == 'resp 0' and save(2, home + '/warm', 'Warmer') == 'resp 0', 'a save over the bundle')
check(ask('preset_load 2 %s-preset:quiet' % lv2) == 'resp 0', 'another preset loaded')
r = ask('preset_load 2 ' + warm)
check(r == 'resp 0' and abs(gain() + 18) < 1e-4, 'the preset is the later save: %s, gain %s' % (r, gain()))
names = [r.split(' ', 3)[3] for r in listed(2) if warm in r]
check(names == ['Warmer'], 'listed once, by its new label: %s' % names)
open(home + '/taken.lv2', 'w').write('a file')
check(save(2, home + '/taken', 'X').startswith('resp -104 '), 'a bundle whose name a file has is refused')
check(open(home + '/taken.lv2').read() == 'a file', 'and the file is untouched')
# the plugin's own bundle named again now that it is open, by the name the world's link hides
check(ask('bundle_add ' + own) == 'resp 0' and len(listed(2)) == 5, "a plugin's bundle added again changes nothing: %s" % listed(2))
r = ask('add %s 7' % lv2)
check(r == 'resp 7' and ask('remove 7') == 'resp 0', 'and the plugin is still added: %s' % r)

# mod-host's order, <instance> <label> <dir> <file name>: the directory is the bundle, the file has the name that was given
mod = runtime + '/mod-ui.lv2'
check(ask('param_set 2 gain_db -21') == 'resp 0', 'gain set to -21')
r = ask('preset_save 2 "Mod Pad" "%s" pad.ttl' % mod)
check(r == 'resp 0' and sorted(os.listdir(mod)) == ['manifest.ttl', 'pad.ttl'], "preset_save in mod-host's order (%s)" % r)
row = [r.split(' ', 3) for r in listed(2) if r.endswith(' Mod Pad')]
check(len(row) == 1 and row[0][2] == 'file://%s/pad.ttl' % mod, 'listed under the uri mod-ui loads: %s' % row)
check(ask('param_set 2 gain_db -3') == 'resp 0' and ask('preset_load 2 ' + (row[0][2] if row else 'none')) == 'resp 0'
      and abs(gain() + 21) < 1e-4, 'and loads back: gain %s' % gain())
for bad in ('Pad relative pad.ttl', 'Pad "%s" sub/pad.ttl' % mod, '"" "%s" pad.ttl' % mod):
    check(ask('preset_save 2 ' + bad).startswith('resp -'), 'refused: preset_save 2 ' + bad)
check(sorted(os.listdir(mod)) == ['manifest.ttl', 'pad.ttl'], 'and the bundle is untouched')

# the plugin's own bypass port is a control of the preset as jalv and mod-host have it: both its values, and a preset that
# does not state it leaves it as it is
enabled = lambda: float(ask('param_get 2 enabled').split()[-1])
for value in (0, 1):
    name = 'enabled-%d' % value
    check(ask('param_set 2 enabled %d' % value) == 'resp 0' and save(2, home + '/' + name, name) == 'resp 0', 'saved: ' + name)
    check(ask('param_set 2 enabled %d' % (1 - value)) == 'resp 0' and enabled() == 1 - value, 'then set to the other value')
    row = [r.split(' ', 3) for r in listed(2) if r.endswith(' ' + name)]
    r = ask('preset_load 2 ' + (row[0][2] if row else 'none'))
    check(r == 'resp 0' and enabled() == value, 'the preset brings back enabled %d: %s, %s' % (value, r, enabled()))
    r = ask('preset_load 2 %s-preset:quiet' % lv2)
    check(r == 'resp 0' and enabled() == value, 'a preset that does not state it leaves it at %d: %s, %s' % (value, r, enabled()))
    # no cycle runs while the sound server is stopped; an LV2 plugin takes the preset all the same, as in mod-host
    check(ask('param_set 2 enabled %d' % (1 - value)) == 'resp 0' and enabled() == 1 - value, 'set to the other value again')
    os.kill(pwpid, signal.SIGSTOP)
    try:
        r = ask('preset_load 2 ' + (row[0][2] if row else 'none'))
    finally:
        os.kill(pwpid, signal.SIGCONT)
    check(r == 'resp 0' and enabled() == value, 'and so does a load while no cycle runs: %s, %s' % (r, enabled()))
check(ask('param_set 2 enabled 1') == 'resp 0', 'enabled again')

# every parameter of a plugin that has thousands is one: the last is set and read
last = 'urn:openmixer:test:patch-fixture#zz_2599'
r = ask('add urn:openmixer:test:patch-fixture 8')
check(r == 'resp 8', 'a plugin of 2600 parameters more is added: %s' % r)
r = (ask('patch_set 8 %s 0.5' % last), ask('patch_get 8 %s' % last))
check(r[0] == 'resp 0' and r[1].startswith('resp 0') and '0.5' in r[1], 'its last parameter is set and read: %s, %s' % r)
check(ask('remove 8') == 'resp 0', 'and it goes')

# a plugin whose state is a file (makePath): the bundle holds the file and names it relative to itself, so it can be moved
paths = 'urn:openmixer:test:path-fixture'
check(ask('add %s 7' % paths) == 'resp 7' and ask('param_set 7 level 2.5') == 'resp 0', 'a plugin with a file in its state')
r = save(7, home + '/take', 'Take')
held = {os.path.relpath(os.path.join(at, n), home + '/take.lv2'): open(os.path.join(at, n)).read()
        for at, _, names in os.walk(home + '/take.lv2') for n in names}
files = {n: text for n, text in held.items() if not n.endswith('.ttl')}
check(r == 'resp 0' and list(files.values()) == ['2.5\n'], 'its preset bundle holds the file (%s): %s' % (r, files))
turtle = ''.join(text for n, text in held.items() if n.endswith('.ttl'))
check(files and all('<%s>' % n in turtle for n in files) and runtime not in turtle, 'named relative to the bundle: %s' % turtle)
key = [row.split(' ', 3)[2] for row in listed(7) if row.endswith(' Take')]
check(ask('param_set 7 level 1') == 'resp 0' and key and ask('preset_load 7 ' + key[0]) == 'resp 0'
      and float(ask('param_get 7 level').split()[-1]) == 2.5, 'and it loads back: %s' % key)
# this plugin's own bundle named again now that the add opened it, by the name the world's link hides
check(ask('bundle_add ' + os.path.realpath(runtime + '/world/omx-path-fixture.lv2')) == 'resp 0', "a plugin's open bundle is taken")
r = ask('add %s 8' % paths)
check(r == 'resp 8' and ask('remove 8') == 'resp 0', 'and the plugin is still added: %s' % r)
# and a file that cannot be kept in the bundle refuses the save: a preset never names a file it does not hold
os.makedirs(home + '/lost.lv2')
open(home + '/lost.lv2/takes', 'w').write('in the way')
check(save(7, home + '/lost', 'Lost').startswith('resp -104 '), 'a save whose file cannot be copied is refused')
check(ask('remove 7') == 'resp 0', 'removed')

# a file named by a path property, on a plugin whose patch port declares no rsz:minimumSize (eg-params' way): it is set,
# named by its whole path in the preset (the user's own file, never copied), and comes back on load
nosize, gainfile = 'urn:openmixer:test:property-fixture#nosize', 'urn:openmixer:test:property-fixture#gainfile'
first, second = runtime + '/first.txt', runtime + '/second.txt'
open(first, 'w').write('-12\n')
open(second, 'w').write('-6\n')
names = lambda: ask('patch_get 7 ' + gainfile)
check(ask('add %s 7' % nosize) == 'resp 7', 'a plugin with a path property and no rsz:minimumSize')
r = ask('patch_set 7 %s %s' % (gainfile, first))
check(r == 'resp 0' and names() == 'resp 0 ' + first, 'its path is set (%s) and the plugin names it: %s' % (r, names()))
r = save(7, home + '/sample', 'Sample')
turtle = ''.join(open(home + '/sample.lv2/' + n).read() for n in sorted(os.listdir(home + '/sample.lv2'))) if r == 'resp 0' else ''
check('<file://%s>' % first in turtle, 'its preset names the file (%s): %s' % (r, turtle))
key = [row.split(' ', 3)[2] for row in listed(7) if row.endswith(' Sample')]
check(ask('patch_set 7 %s %s' % (gainfile, second)) == 'resp 0' and names() == 'resp 0 ' + second, 'another file set: %s' % names())
r = ask('preset_load 7 ' + key[0]) if key else 'not listed'
check(r == 'resp 0' and names() == 'resp 0 ' + first, 'the preset brings the first back (%s): %s' % (r, names()))
check(ask('remove 7') == 'resp 0', 'removed')

# a preset or a state saved right after a file was chosen holds that file, though the plugin's worker still reads it
# (omx-clap#99: Sfizz's state named its default instrument, and the kit was gone after the load)
check(ask('add %s 7' % nosize.replace('#nosize', '#asked')) == 'resp 7', 'a plugin that names a file once its worker has read it')
wrong = []
for n in range(10):
    chosen = second if n % 2 else first
    ask('patch_set 7 %s %s' % (gainfile, chosen))
    r = save(7, '%s/quick%d' % (home, n), 'Quick') if n < 5 else ask('state_save "%s/quick%d"' % (home, n))
    folder = '%s/quick%d%s' % (home, n, '.lv2' if n < 5 else '')
    text = ''.join(open(os.path.join(folder, f)).read() for f in sorted(os.listdir(folder))) if r == 'resp 0' else ''
    if '<file://%s>' % chosen not in text:
        wrong.append((n, r))
check(wrong == [], 'five presets and five states saved right after a file was chosen name it (not so: %s)' % wrong)
check(ask('remove 7') == 'resp 0', 'removed')

# a preset 0.43.0 and earlier saved for an LV2 plugin as an org.openmixer.preset file still loads by its path
fingerprint = ask('pin_layout 2').split(' ', 2)[2]
turtle = ('@prefix lv2: <http://lv2plug.in/ns/lv2core#> .\n@prefix pset: <http://lv2plug.in/ns/ext/presets#> .\n'
          '<%s> a pset:Preset ; lv2:appliesTo <%s> ; lv2:port [ lv2:symbol "gain_db" ; pset:value -7.5 ] .\n' % (lv2, lv2))
old = {'format': 'org.openmixer.preset/2', 'id': lv2 + '@2026-12-01T00:00:00Z', 'name': 'Old',
       'createdAt': '2026-12-01T00:00:00Z', 'modifiedAt': '2026-12-01T00:00:00Z',
       'plugin': {'id': lv2, 'version': '', 'fingerprint': fingerprint}, 'carries': 'params+state',
       'params': [{'symbol': 'gain_db', 'unit': '', 'value': -7.5}],
       'state': {'encoding': 'base64', 'context': 'lv2', 'bytes': base64.b64encode(turtle.encode()).decode()}}
open(home + '/old', 'w').write(json.dumps(old))
r = ask('preset_load 2 ' + (home + '/old').replace(' ', '%20'))
check(r == 'resp 0' and abs(gain() + 7.5) < 1e-4, 'an LV2 preset saved in the earlier JSON form still loads: %s, gain %s' % (r, gain()))
got = told.lines(2, 'param_set 2 gain_db -7.500000')
check(got[-1:] == ['param_set 2 gain_db -7.500000'], 'the gain that load moved is told on the feedback port: %s' % got)
ask('param_set 2 gain_db 3')
r = ask('preset_load 2 ' + mine)
got = told.lines(2, 'param_set 2 gain_db -12.000000')
check(r == 'resp 0' and got.count('param_set 2 gain_db -12.000000') == 1, "so is an LV2 preset's: %s, %s" % (r, got))
os.mkdir(runtime + '/snapshot')
check(ask('state_save %s/snapshot' % runtime) == 'resp 0', 'a state of every instance is saved')
ask('param_set 2 gain_db 5')
check(told.lines(2) == [], 'a value the controller sets is not told back to it')
r = ask('state_load %s/snapshot' % runtime)
got = told.lines(2, 'param_set 2 gain_db -12.000000')
check(r == 'resp 0' and got == ['param_set 2 gain_db -12.000000'], 'a state_load tells the value it moved, once, and no other: %s, %s' % (r, got))
r = ask('state_load %s/snapshot' % runtime)
got = told.lines(2)
check(r == 'resp 0' and got == [], 'the same state again moves nothing and tells nothing: %s, %s' % (r, got))

# a preset file of ours: fake_mover, parameters and no state
check(ask('add clap:%s#org.omx-clap-host.test.mover 3' % mover) == 'resp 3', 'the mover is added')
saved = runtime + '/user presets/my pad.json'
check(ask('param_set 3 0 0.3125') == 'resp 0', 'level set to 0.3125')
r = save(3, saved, 'My Pad')
check(r == 'resp 0', "preset_save in mod-host's form writes <dir>/<file name>, labelled, a directory with a space quoted (%s)" % r)
check(ask('preset_save 3 "%s" My Pad' % saved) not in ('resp 0',), "the form that took a file and the rest of the line as its name is mod-host's no longer: it is not taken")
try:
    doc = json.load(open(saved))
except (OSError, ValueError) as e:
    doc = {}
    check(False, 'the saved file reads as JSON (%s)' % e)
rows = {p['symbol']: p['value'] for p in doc.get('params', [])}
check(doc.get('format') == 'org.openmixer.preset/2' and doc.get('name') == 'My Pad' and doc.get('carries') == 'params'
      and 'state' not in doc, 'the file is /2, named, carries params and no state: %s' % {k: doc.get(k) for k in ('format', 'name', 'carries')})
plugin = doc.get('plugin', {})
check(plugin.get('id') == 'org.omx-clap-host.test.mover' and plugin.get('version') is not None
      and str(plugin.get('fingerprint', '')).startswith('omx-layout/1:'), 'its plugin is the mover with a version and a layout fingerprint: %s' % plugin)
# pin_layout (plugin-hostd asks it after an add whose pin has no layout yet) answers the fingerprint the file carries
check(ask('pin_layout 3') == 'resp 0 ' + str(plugin.get('fingerprint')), 'pin_layout 3 answers the layout the preset file names: %s' % ask('pin_layout 3'))
check(ask('pin_layout 9') == 'resp -3', 'pin_layout of an instance that does not exist answers -3')
check(rows.get('0') == 0.3125 and '3' in rows, 'level is written as 0.3125 exactly, trim beside it: %s' % rows)
check(ask('param_set 3 0 0.875') == 'resp 0', 'level moved to 0.875')
told.lines(3)
r = ask('preset_load 3 "%s"' % saved)
check(r == 'resp 0' and ask('param_get 3 0').split()[-1] in ('0.3125', '0.312500'), 'preset_load of the file puts level back at 0.3125 (%s, %s)' % (r, ask('param_get 3 0')))
got = told.lines(3, 'param_set 3 0 0.312500')
check(got == ['param_set 3 0 0.312500'], 'and level is told, once, trim that the file left alone is not: %s' % got)
doc['bank'] = 'Mine'
json.dump(doc, open(saved, 'w'))
first_id = doc.get('id')
check(save(3, saved, 'My Pad 2') == 'resp 0', 'a save over the file')
again = json.load(open(saved))
check(again.get('id') == first_id and again.get('bank') == 'Mine' and again.get('createdAt') == doc.get('createdAt')
      and again.get('name') == 'My Pad 2', 'a rewrite keeps the id, createdAt and a member this host does not write, and takes the new name')
def refused(edit, code, what):
    bad = runtime + '/bad.json'
    d = json.load(open(saved))
    edit(d)
    json.dump(d, open(bad, 'w'))
    r = ask('preset_load 3 %s' % bad)
    check(r == 'resp -104 ' + code, '%s answers %s (%s)' % (what, code, r))
refused(lambda d: d['plugin'].__setitem__('version', '9.9.9'), 'PRESET_PLUGIN_CHANGED', 'another plugin version')
refused(lambda d: d['plugin'].__setitem__('fingerprint', 'omx-layout/1:' + '0' * 64), 'PRESET_PLUGIN_CHANGED', 'another layout')
refused(lambda d: d.__setitem__('state', {'encoding': 'base64', 'context': 'preset', 'bytes': 'AAEC'}), 'PRESET_NEEDS_STATE',
        'a state body for a plugin with no state')
refused(lambda d: d.__setitem__('format', 'org.openmixer.preset/9'), 'PRESET_INVALID', 'an unknown format version')
open(runtime + '/junk.json', 'w').write('not json')
check(ask('preset_load 3 %s/junk.json' % runtime) == 'resp -104 PRESET_INVALID', 'a file that is not JSON answers PRESET_INVALID')
check(save(3, runtime + '/junk.json', 'X') == 'resp -104 PRESET_INVALID', 'a save over a file that is not a preset is refused')
check(ask('preset_save 3 "Mod Pad" "%s" mod.json' % runtime) == 'resp 0'
      and json.load(open(runtime + '/mod.json'))['name'] == 'Mod Pad', "a CLAP plugin's preset in mod-host's order")
check(ask('preset_save 3 relative junk.json X') == 'resp -104 PRESET_INVALID', 'a relative directory is refused')
check(ask('preset_save 3 %s sub/x.json X' % runtime) == 'resp -104 PRESET_INVALID', 'a file name holding a / is refused')
check(ask('preset_load 3 plugin:none') == 'resp -104 PRESET_NOT_OFFERED', 'a key the plugin does not offer answers PRESET_NOT_OFFERED')
r = ask('preset_load 3 urn:no:such:preset')
check(r == 'resp -902', "a location in mod-host's form is answered as mod-host answers it, with no code word: a CLAP plugin with no clap.preset-load the bare -902 (%s)" % r)

# fake_ext: a state body, saved in the preset context
check(ask('add clap:%s#org.omx-clap-host.test.ext 4' % ext) == 'resp 4', 'fake_ext is added')
withstate = runtime + '/ext.json'
check(save(4, withstate, 'Ext') == 'resp 0', 'preset_save of a plugin with state')
d = json.load(open(withstate))
st = d.get('state', {})
check(d.get('carries') == 'params+state' and st.get('context') == 'preset' and base64.b64decode(st.get('bytes', '')) == b'preset',
      'it carries params+state, its body the plugin saved for the preset context: %s' % st)
check(ask('preset_load 4 %s' % withstate) == 'resp 0', 'the state file loads back')
r = shown('preset_show 4 %s' % withstate)
want = dict(d, state={k: v for k, v in st.items() if k != 'bytes'})
want['state']['size'] = len(base64.b64decode(st.get('bytes', '')))
check(r == want, "preset_show of a file is its document, the state body's bytes as their decoded size: %s" % r)
r = shown('preset_show 3 "%s"' % saved)
check(r == json.load(open(saved)), 'preset_show of a params file is the file as it is: %s' % r)
check(ask('preset_show 3 %s/junk.json' % runtime) == 'resp -524', 'preset_show of a file that is not JSON answers -524 PRESET_INVALID')
sys.exit(1 if failed else 0)
PY
status=$?
kill -0 "$pid" 2>/dev/null || { echo "FAIL omx-clap-host is gone:"; tail -5 "$runtime/host.log"; status=1; }

# a preset the instance saved loads back after the plugin renamed a parameter of its own (plugin-hostd#27): a host of
# its own, whose fake_mover moves level on its 200th process() (some seconds in) and then renames it to "gain" (params.rescan INFO), as a
# plugin whose names follow its patch does (FAKE_MOVER_CONTRACT=follow: its contract follows the rename, so the host
# no longer holds one for level and param_info says so); the preset and pin_layout name the plugin as it was after
# init, not the names it has now
FAKE_MOVER=info FAKE_MOVER_AT=200 FAKE_MOVER_CONTRACT=follow LV2_PATH=$runtime/world "$host" -n -p $((port + 1)) >"$runtime/host-rename.log" 2>&1 &
rpid=$!
for _ in $(seq 100); do grep -q 'ready!' "$runtime/host-rename.log" && break; sleep 0.1; done
grep -q 'ready!' "$runtime/host-rename.log" || { echo "omx-clap-host did not come up" >&2; cat "$runtime/host-rename.log" >&2; exit 2; }
python3 -I - $((port + 1)) "$fixtures/fake_mover.clap" "$runtime" "$OMX_REPLY_HOST_NO_PARAM_CONTRACT_RESP" <<'PY'
import json, os, socket, sys, time
port, mover, runtime = int(sys.argv[1]), sys.argv[2], sys.argv[3]
no_contract = 'resp %d' % int(sys.argv[4])
s = socket.create_connection(('127.0.0.1', port), timeout=20)
def ask(line):
    s.sendall(line.encode() + b'\0')
    buf = b''
    while not buf.endswith(b'\0'):
        chunk = s.recv(65536)
        if not chunk:
            raise SystemExit('FAIL the host closed the socket after: ' + line)
        buf += chunk
    return buf.rstrip(b'\0').decode()
failed = 0
def save(n, path, label):
    """preset_save in this host's older order: <instance> <dir> <file name> <label>, each word quoted"""
    return ask('preset_save %d "%s" "%s" "%s"' % (n, os.path.dirname(path), os.path.basename(path), label))


def check(ok, what):
    global failed
    print(('ok   ' if ok else 'FAIL ') + what)
    failed += not ok
def until(cond, ceiling=10.0):
    end = time.monotonic() + ceiling
    while not cond():
        if time.monotonic() > end:
            return False
        time.sleep(0.05)
    return True
check(ask('add clap:%s#org.omx-clap-host.test.mover 1' % mover) == 'resp 1', 'the renaming mover is added')
saved = runtime + '/renamed.json'
check(ask('param_set 1 0 0.3125') == 'resp 0', 'level set to 0.3125')
before = ask('pin_layout 1')
check(save(1, saved, 'Before') == 'resp 0', 'its preset is saved before it renames level')
level = lambda: float(ask('param_get 1 0').split()[-1])
check(until(lambda: abs(level() - 0.75) < 1e-6, 20), 'the mover moves level to 0.75 itself')
check(until(lambda: ask('param_info 1 0') == no_contract), 'and renames it: its contract followed, param_info answers %s (%s)' % (no_contract, ask('param_info 1 0')))
check(ask('pin_layout 1') == before, 'pin_layout still names the layout it had after init (%s, was %s)' % (ask('pin_layout 1'), before))
r = ask('preset_load 1 %s' % saved)
check(r == 'resp 0', 'the preset it saved loads back into the same instance after the rename (%s)' % r)
check(until(lambda: abs(level() - 0.3125) < 1e-6), 'and level is back at 0.3125 (%s)' % ask('param_get 1 0'))
sys.exit(1 if failed else 0)
PY
[ $? -eq 0 ] || status=1
kill -0 "$rpid" 2>/dev/null || { echo "FAIL the renaming omx-clap-host is gone:"; tail -5 "$runtime/host-rename.log"; status=1; }

# a preset a plugin applies on its audio thread is applied when preset_load answers (omx-clap#24): a host of its
# own, whose fake_mover offers preset-load (FAKE_MOVER_PRESET=1), says loaded() at once and takes the key's trim only in
# its next process(), as Surge XT does; the reply comes after that process(), so trim read at once is the preset's
FAKE_MOVER_PRESET=1 FAKE_MOVER_AT=1000000000 LV2_PATH=$runtime/world "$host" -n -p $((port + 2)) -f $((port + 4)) >"$runtime/host-applied.log" 2>&1 &
apid=$!
for _ in $(seq 100); do grep -q 'ready!' "$runtime/host-applied.log" && break; sleep 0.1; done
grep -q 'ready!' "$runtime/host-applied.log" || { echo "omx-clap-host did not come up" >&2; cat "$runtime/host-applied.log" >&2; exit 2; }
python3 -I - $((port + 2)) "$fixtures/fake_mover.clap" "$pwpid" "$root/data/hosting.json" <<'PY'
import json, os, signal, socket, sys, time
port, mover, pwpid = int(sys.argv[1]), sys.argv[2], int(sys.argv[3])
wait_us = json.load(open(sys.argv[4]))['HOSTED_STAGE_LIMITS']['value']['presetAppliedWaitUs']
s = socket.create_connection(('127.0.0.1', port), timeout=20)
def ask(line):
    s.sendall(line.encode() + b'\0')
    buf = b''
    while not buf.endswith(b'\0'):
        chunk = s.recv(65536)
        if not chunk:
            raise SystemExit('FAIL the host closed the socket after: ' + line)
        buf += chunk
    return buf.rstrip(b'\0').decode()
failed = 0
class Told:
    """the values the host tells its controllers on its feedback port"""
    def __init__(self, port):
        self.s = socket.create_connection(('127.0.0.1', port), timeout=20)
        self.buf = b''
    def lines(self, n, want=None):
        """the param_set lines of instance n since the last call: read until `want` came (10 s at most, no wait without
        one), and on until the port was quiet for 0.3 s"""
        got, end = [], time.monotonic() + 10
        while True:
            self.s.settimeout(0.3)
            try:
                chunk = self.s.recv(65536)
            except socket.timeout:
                if want is None or want in got or time.monotonic() > end:
                    return got
                continue
            if not chunk:
                return got + ['the port closed']
            *whole, self.buf = (self.buf + chunk).split(b'\0')
            got += [l.decode() for l in whole if l.startswith(b'param_set %d ' % n)]
told = Told(port + 2)
def save(n, path, label):
    """preset_save in this host's older order: <instance> <dir> <file name> <label>, each word quoted"""
    return ask('preset_save %d "%s" "%s" "%s"' % (n, os.path.dirname(path), os.path.basename(path), label))


def check(ok, what):
    global failed
    print(('ok   ' if ok else 'FAIL ') + what)
    failed += not ok
trim = lambda: float(ask('param_get 1 3').split()[-1])
check(ask('add clap:%s#org.omx-clap-host.test.mover 1' % mover) == 'resp 1', 'the mover that applies its presets in process() is added')
check(ask('param_set 1 3 0.1') == 'resp 0', 'trim set to 0.1')
end = time.monotonic() + 10
while abs(trim() - 0.1) > 1e-6 and time.monotonic() < end:
    time.sleep(0.05)
check(abs(trim() - 0.1) < 1e-6, 'and trim reads 0.1')
for key in ('0.625', '0.25'):
    r = ask('preset_load 1 plugin:' + key)
    got = trim()
    check(r == 'resp 0' and abs(got - float(key)) < 1e-6, 'preset_load plugin:%s answers when it is applied: trim read at once is %s (%s, %s)' % (key, key, r, got))
    got = told.lines(1, 'param_set 1 3 %.6f' % float(key))
    check(got == ['param_set 1 3 %.6f' % float(key)], 'and the feedback port tells it, once: %s' % got)
check(ask('preset_load 1 plugin:loud') != 'resp 0', 'a key the plugin refuses is not answered resp 0')
# with the graph stopped no cycle runs the plugin: the load waits presetAppliedWaitUs and answers that the preset is not
# applied yet, never resp 0; the graph running again, the plugin takes it at its next block
os.kill(pwpid, signal.SIGSTOP)
try:
    t0 = time.monotonic()
    r = ask('preset_load 1 plugin:0.5')
    took = time.monotonic() - t0
finally:
    os.kill(pwpid, signal.SIGCONT)
check(r == 'resp -104 PRESET_NOT_APPLIED', 'a preset the plugin cannot run to apply answers PRESET_NOT_APPLIED (%s)' % r)
check(took >= wait_us / 1e6, 'after the declared wait of %d us (%.3f s)' % (wait_us, took))
end = time.monotonic() + 10
while abs(trim() - 0.5) > 1e-6 and time.monotonic() < end:
    time.sleep(0.05)
check(abs(trim() - 0.5) < 1e-6, 'and the graph running again, the plugin applies it (%s)' % trim())
got = told.lines(1, 'param_set 1 3 0.500000')
check(got == ['param_set 1 3 0.500000'], 'and it is told then, once: %s' % got)
sys.exit(1 if failed else 0)
PY
[ $? -eq 0 ] || status=1
kill -0 "$apid" 2>/dev/null || { echo "FAIL the omx-clap-host of the applied presets is gone:"; tail -5 "$runtime/host-applied.log"; status=1; }
exit $status
