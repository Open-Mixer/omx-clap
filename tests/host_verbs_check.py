#!/usr/bin/env python3
# SPDX-License-Identifier: GPL-3.0-or-later
# Copyright (C) 2026 Pau Aliagas <linuxnow@gmail.com>
"""
The verbs omx-clap-host owes, read from the installed declarations, against the host's socket and its registration
table (plugin-hostd-protocol's domain plugin-hostd-protocol, whose items OWN_ITEMS hold the verbs this host answers by its own
handlers since ruling R5; docs/verbs.md).

    host_verbs_check.py --port <n> --contract-path <dir>[:<dir>...] --registration <main.c> --header <verbs header>
                        --fake <fake.clap> --synth <fake_synth.clap> --layout-scheme <scheme>

The declarations are every verbs item of every package installed under <dir>/ (a directory holding a MANIFEST.json; the first directory of the list that
holds a package wins, as OMX_CONTRACT_PATH reads), each file the package's MANIFEST.json lists, and every verbs item of
every domain installed under <dir>/<domain>/<domain>.json (the domain plugin-hostd-protocol among them),
rebuilt by omx-contract's own reader (OMX_CONTRACT_CLIDIR, else omx-contract.pc's clidir); a code reference resolved to
the codes item that declares it. A verb whose implementedBy names omx-clap-host is driven on the socket
with a line built for its declared format from this file's EXAMPLES:

  required     a well-formed line is answered with the declared reply's shape, and each malformed line with the resp of
               the code EXAMPLES names, which must be one the verb declares;
  optional     a well-formed line is answered with the declared shape or with the verb's invalidOperation code;
  unsupported  a well-formed line is answered with the verb's invalidOperation code (-902).

And the reverse: every protocol_add_command of the registration table names its line by an OMX_VERB_<VERB>_FMT of the
header (plugin-hostd-protocol's), by a mod-host macro, or by the word of a verb another package declares (or AWAITING
names until a package declares it); the verbs of OWN_ITEMS this table registers equal the verbs of OWN_ITEMS. A
registered verb with no declaration, a declared one with no handler, a verb whose answer is not its declaration's, and
a declared verb with no example are each a failure. Exit 0 held; 1 a failure; 2 usage or no declaration.
"""
import argparse
import json
import os
import re
import socket
import subprocess
import sys
import tempfile

sys.dont_write_bytecode = True  # a plugin-hostd-protocol checkout is read, never written: no __pycache__ in it
if os.environ.get('PROTOCOL_DIR'):  # a build against a plugin-hostd-protocol checkout (the Makefile exports it)
    sys.path.insert(0, os.path.join(os.environ['PROTOCOL_DIR'], 'clients', 'python'))
import plugin_hostd_client  # noqa: E402  plugin-hostd-protocol's python3-plugin-hostd-client

HOST = 'omx-clap-host'
# the verbs this host answers by its own handlers: the items of plugin-hostd-protocol's domain that ruling R5 moved there,
# word for word, from omx-clap's domain; every other verb that names this host is another package's (or another item's)
OWNER = 'plugin-hostd-protocol'
OWN_ITEMS = ('PLUGIN_HOSTD_PROTOCOL_SHARED_VERBS', 'PLUGIN_HOSTD_PROTOCOL_CLAP_HOST_VERBS')
# a verb this host answers whose declaration belongs to another package's lane, and the package (FreeMixer/plugin-hostd#131);
# once any installed package declares it, the socket checks it as declared
# (preset_save is registered in mod-host's four-word form, <N> <dir> <file name> <label>, plugin-hostd#38)
AWAITING = {'preset_list': 'plugin-hostd-protocol', 'preset_get': 'plugin-hostd-protocol', 'preset_save': 'plugin-hostd-protocol', 'preset_show': 'plugin-hostd-protocol'}

# per verb: the words after the verb of a well-formed line, and malformed lines with the code each must answer.
# {fx} is the passthrough instance (no note input, two remote pages, a parameter contract), {synth} the synth.
EXAMPLES = {
    'track_info': (['{fx}', 'Strip', '#FF8000', 'bus'],
                   [(['{fx}', 'a', 'FF8000'], 'invalidOperation'), (['{fx}', 'a', '-', 'aux'], 'invalidOperation'),
                    (['9', 'a', '-'], 'instanceNonExists')]),
    'remote_pages': (['{fx}'], [(['x'], 'invalidOperation'), (['9'], 'instanceNonExists')]),
    'remote_page_get': (['{fx}', '0'], [(['{fx}', '99'], 'invalidOperation'), (['9', '0'], 'instanceNonExists')]),
    'param_info': (['{fx}', '0'], [(['{fx}', '99'], 'paramSymbolInvalid'), (['9', '0'], 'instanceNonExists')]),
    # org.openmixer.properties/1 (#15): {fx}'s properties are file (a path), label (text), token (written only) and
    # readonly (read only); a value is a quoted-escaped word
    'property_list': (['{fx}'], [(['x'], 'invalidOperation'), (['9'], 'instanceNonExists')]),
    'property_info': (['{fx}', '0'], [(['{fx}', '99'], 'propertySymbolInvalid'), (['9', '0'], 'instanceNonExists')]),
    'property_get': (['{fx}', 'label'], [(['{fx}', 'nope'], 'propertySymbolInvalid'), (['{fx}', 'token'], 'propertyAccess'),
                                         (['9', 'label'], 'instanceNonExists')]),
    'property_set': (['{fx}', 'label', '"a \\"b\\" \\\\ c"'],
                     [(['{fx}', 'nope', '"x"'], 'propertySymbolInvalid'), (['{fx}', 'readonly', '"x"'], 'propertyAccess'),
                      (['{fx}', 'file', '"relative/path"'], 'propertyValueInvalid'), (['9', 'label', '"x"'], 'instanceNonExists')]),
    'pin_expect': (['7', '{pin}'], [(['7', '{scheme}:zz'], 'invalidOperation'), (['7', 'omx-layout/0:' + '0' * 64], 'pinAbsent'),
                                    (['-1', '{pin}'], 'instanceInvalid')]),
    'chain_expect': (['7', '7'], [(['7', 'x'], 'invalidOperation'), (['-1', '7'], 'instanceInvalid')]),
    'chain_ports': (['8', 'member', 'verbs-rack'], [(['8', 'own', 'verbs-rack'], 'invalidOperation'), (['8', 'member', 'a:b'], 'invalidOperation')]),
    'note_input': (['{synth}'], [(['x'], 'invalidOperation'), (['9'], 'instanceNonExists')]),
    'note_on': (['{synth}', '0', '60', '100'], [(['{fx}', '0', '60', '100'], 'noNoteInput'),
                                                (['{synth}', '16', '60', '100'], 'invalidOperation'),
                                                (['9', '0', '60', '100'], 'instanceNonExists')]),
    'note_off': (['{synth}', '0', '60', '0'], [(['{fx}', '0', '60', '0'], 'noNoteInput'),
                                               (['{synth}', '0', '60', '128'], 'invalidOperation'),
                                               (['9', '0', '60', '0'], 'instanceNonExists')]),
    'all_notes_off': (['{synth}'], [(['{fx}'], 'noNoteInput'), (['9'], 'instanceNonExists')]),
    'audio_ports': (['{fx}'], [(['x'], 'instanceNonExists'), (['9'], 'instanceNonExists')]),
    'hide_external_ui': (['{fx}'], [(['x'], 'invalidOperation'), (['9'], 'instanceNonExists')]),
    'idle_hold': ([], [(['a', 'b'], 'invalidOperation')]),
    'note_drops': (['{synth}'], [(['x'], 'instanceNonExists'), (['9'], 'instanceNonExists')]),
    'note_out_drops': (['{synth}'], [(['x'], 'instanceNonExists'), (['9'], 'instanceNonExists')]),
    # the verbs of plugin-hostd-protocol's package that name this host, checked once that package is installed beside this one
    'chain': (['1', '{fx}', '{fx2}'], [(['x', '{fx}'], 'invalidOperation'), (['1', '{fx}', '{fx}'], 'invalidOperation')]),
    'preset_list': (['{fx}'], []),
    'preset_get': (['{fx}', '0'], []),
    'preset_show': (['{fx}', '{preset}'], [(['{fx}', 'plugin:none'], 'presetNotOffered'), (['{fx}', '{missing}'], 'presetInvalid'),
                                         (['9', '{preset}'], 'instanceNonExists')]),
    'pin_layout': (['{fx}'], []),
    # the protocol's own verbs (plugin-hostd-protocol 0.3.0): hello is answered by the library once the host registers it,
    # the bulk verbs by the dispatch over the host's backend
    'hello': (['1', 'tags'], []),
    'param_get_many': (['{fx}', '0'], []),
    'param_set_many': (['{fx}', '0', '0.5'], []),
    # the curve verbs (plugin-hostd-protocol 0.5.0), answered by the library over the backend and the host's rate: a
    # transfer curve bound to the passthrough's parameter 0, then drawn
    # (a term's unit is a standard id, plugin-hostd-protocol's curve_bind: :dB is taken, the lower-case :db is refused)
    'curve_bind': (['{fx}', '0', 'transfer_curve', 'dynamics', 'threshold=0:dB', 'ratio=0:ratio'],
                   [(['{fx}', '0', 'transfer_curve', 'dynamics', 'threshold=0:db', 'ratio=0:ratio'], 'curveUnitRefused')]),
    'curve_points': (['{fx}', '0', '9'], []),
    # monitor_output_off (plugin-hostd-protocol 0.5.0): an output this connection never monitored is refused by its code
    'monitor_output_off': (['{fx}', 'out'], [(['x', 'out'], 'invalidOperation')]),
    # node_label (plugin-hostd-protocol 0.5.6, plugin-hostd#35): a label of two words; an instance that is no number
    'node_label': (['{fx}', 'Strip', '1'], [(['x', 'Strip'], 'invalidOperation')]),
}

# a verb a package declares of this host that the host answers in an open change, with that change: the check names it
# and skips it, and fails the day the host answers it, so the entry goes with the change that lands it
PENDING = {}

failures = 0


def step(ok, what):
    global failures
    print(('ok   ' if ok else 'FAIL ') + what)
    if not ok:
        failures += 1


def packages(path):
    """Every package of the contract path: {package: directory}, the first directory that holds one winning."""
    found = {}
    for top in [d for d in path.split(':') if d]:
        base = top
        if not os.path.isdir(base):
            continue
        for pkg in sorted(os.listdir(base)):
            if pkg not in found and os.path.isfile(os.path.join(base, pkg, 'MANIFEST.json')):
                found[pkg] = os.path.join(base, pkg)
    return found


# the data form of a domain's items, rebuilt by omx-contract's own reader (domainDataFiles of the command's lib/domain.mjs,
# the rebuild render --with-domain runs): the file of each x-file, as a package's own data file would be
REBUILD = """
import { readFileSync } from 'node:fs';
const [clidir, name, path] = process.argv.slice(1);
const { domainDataFiles } = await import('file://' + clidir + '/lib/domain.mjs');
process.stdout.write(JSON.stringify(domainDataFiles(name, JSON.parse(readFileSync(path, 'utf8')))));
"""


def clidir():
    """the omx-contract command's own files: OMX_CONTRACT_CLIDIR (a checkout), else what omx-contract.pc names, else the
    packaged /usr/lib/omx-contract"""
    if os.environ.get('OMX_CONTRACT_CLIDIR'):
        return os.environ['OMX_CONTRACT_CLIDIR']
    p = subprocess.run(['pkg-config', '--variable=clidir', 'omx-contract'], capture_output=True, text=True)
    return p.stdout.strip() if p.returncode == 0 and p.stdout.strip() else '/usr/lib/omx-contract'


def rebuild(name, path):
    """the data files omx-contract's reader rebuilds from the domain <name> at <path>: {x-file: text}; the reader's
    refusal is raised with its words"""
    r = subprocess.run(['node', '--input-type=module', '-e', REBUILD, clidir(), name, path], capture_output=True, text=True)
    if r.returncode != 0:
        raise RuntimeError("omx-contract's reader refuses the domain %s at %s: %s" % (name, path, r.stderr.strip()[-300:]))
    return json.loads(r.stdout)


def domains(path):
    """Every installed domain of the contract path: {domain: document}, the first directory that holds one winning."""
    found = {}
    for top in [d for d in path.split(':') if d]:
        if not os.path.isdir(top):
            continue
        for dom in sorted(os.listdir(top)):
            doc = os.path.join(top, dom, dom + '.json')
            if dom not in found and os.path.isfile(doc):
                found[dom] = doc
    return found


def domain_items(path):
    """The items of every installed domain of the contract path, in their data form as omx-contract's reader rebuilds
    them: {name: (owner, item)}, the owner the document's x-owner."""
    out = {}
    for dom, doc in domains(path).items():
        with open(doc) as f:
            owner = json.load(f)['info']['x-owner']
        for text in rebuild(dom, doc).values():
            for name, item in json.loads(text).items():
                if isinstance(item, dict) and 'kind' in item:
                    out[name] = (owner, item)
    return out


PROTOCOL = 'plugin-hostd-protocol'
PROTOCOL_DOMAIN = 'plugin-hostd-protocol'


def protocol_installed(path):
    """plugin-hostd-protocol's words are installed: the domain plugin-hostd-protocol, named after the package that owns it
    (its info.x-owner); the package installs no owner manifest beside it, since omx-contract's reader reads a domain as
    the package of its name"""
    doc = domains(path).get(PROTOCOL_DOMAIN)
    if doc is None:
        return False
    with open(doc) as f:
        return json.load(f)['info'].get('x-owner') == PROTOCOL


class Refused(Exception):
    """A declaration the check will not read, named by its file."""


def declarations(path):
    """The verbs of every installed package that name this host, each {verb, format, reply, level, codes, package}.

    plugin-hostd-protocol's words are the domain plugin-hostd-protocol's only: an item in a data file of its package (a stale
    plugin-hostd-protocol/verbs.json listed by an owner manifest, the home before 0.8.0) is refused by name, never read beside the domain.
    """
    items, verbs = {}, []
    for pkg, d in packages(path).items():
        with open(os.path.join(d, 'MANIFEST.json')) as f:
            files = json.load(f)['files']
        for rel in sorted(files):
            with open(os.path.join(d, rel)) as f:
                doc = json.load(f)
            for name, item in doc.items():
                if not (isinstance(item, dict) and 'kind' in item):
                    continue
                if pkg == PROTOCOL:
                    raise Refused('%s declares %s: the words of %s are its domain %s, and a data file of the package '
                                  'is a stale copy of them (%s/%s)' % (os.path.join(d, rel), name, PROTOCOL,
                                                                         PROTOCOL_DOMAIN, PROTOCOL, rel))
                items[name] = (pkg, item)
    items.update(domain_items(path))
    for name, (pkg, item) in items.items():
        if item['kind'] != 'verbs':
            continue
        for v in item['verbs'].values():
            if HOST not in v['implementedBy']:
                continue
            codes = {}
            for c in v.get('codes', []):
                ref_item, ref_code = c['ref'].split('.', 1)
                codes[ref_code] = items[ref_item][1]['codes'][ref_code]['resp']
            verbs.append({'verb': v['verb'], 'format': v['format'], 'reply': v['reply'],
                          'level': v['implementedBy'][HOST], 'codes': codes, 'package': pkg, 'item': name})
    return verbs


def words(line):
    """A reply's words, a double-quoted word with its escapes one word."""
    return re.findall(r'"(?:\\.|[^"\\])*"|\S+', line)


def shape(reply, template):
    """Whether reply has the shape of a declared reply: literal words, <x> one word, [x] an optional literal, ... the rest."""
    got, want = words(reply), template.split()
    if want[:1] != ['resp'] or got[:1] != ['resp']:
        return False
    i = 1
    for w in want[1:]:
        if w == '...':
            return True
        if w == '<count>':
            if i >= len(got) or not re.fullmatch(r'\d+', got[i]):
                return False
            i += 1
        elif w.startswith('<'):
            if i >= len(got):
                return False
            i += 1
        elif w.startswith('['):
            if i < len(got) and got[i] == w[1:-1]:
                i += 1
        else:
            if i >= len(got) or got[i] != w:
                return False
            i += 1
    return i == len(got)


def fitted(fmt, args):
    """The example's words as many as the declared format takes: a word past them dropped unless it ends in ..., a
    missing one 0, so the line the host is sent is the declared one."""
    spec = fmt.split()[1:]
    rest = bool(spec) and spec[-1] == '...'
    if rest:
        spec = spec[:-1]
    out = args[:len(spec)] + ['0'] * (len(spec) - len(args))
    return out + (args[len(spec):] if rest else [])


class Host:
    def __init__(self, port):
        self.s = socket.create_connection(('127.0.0.1', port), timeout=10)
        self.client = plugin_hostd_client.Client(self.s)

    def send(self, line):
        return self.client.send(line)


def registrations(main_c, header):
    """The registration table: [(kind, word, text)], kind 'declared' (an OMX_VERB_*_FMT), 'mod-host' or 'typed'."""
    with open(header) as f:
        macros = dict(re.findall(r'^#define (OMX_VERB_[A-Z0-9_]+) "([^"]*)"', f.read(), re.M))
    with open(main_c) as f:
        text = re.sub(r'/\*.*?\*/|//[^\n]*', '', f.read(), flags=re.S)
    local = dict(re.findall(r'^\s*#define ([A-Z_][A-Z0-9_]*)\s+"([^"]*)"', text, re.M))
    args = re.findall(r'protocol_add_command\(\s*([^,]+?),', text)
    m = re.search(r'commands\[\]\s*=\s*\{(.*?)\}', text, re.S)
    if '*command' in args and m:
        args.remove('*command')
        args += [a.strip() for a in m.group(1).split(',') if a.strip() and a.strip() != 'NULL']
    out = []
    for a in args:
        if re.fullmatch(r'OMX_VERB_[A-Z0-9_]+_FMT', a):
            fmt = macros.get(a)
            # a macro the header does not define: another package's declaration, as its own header spells it
            # (OMX_VERB_<VERB>_FMT for the verb <verb>), held below to that package declaring the verb
            out.append(('declared', fmt.split()[0], a) if fmt else ('elsewhere', a[len('OMX_VERB_'):-len('_FMT')].lower(), a))
            continue
        parts = re.findall(r'"([^"]*)"|([A-Za-z_][A-Za-z0-9_]*)', a)
        if len(parts) == 1 and parts[0][1] and parts[0][1] not in local:
            out.append(('mod-host', parts[0][1], a))
            continue
        line = ''.join(lit if lit else local.get(ident, ident) for lit, ident in parts)
        out.append(('typed', line.split()[0] if line.split() else a, a))
    return out


def main():
    ap = argparse.ArgumentParser()
    for a in ('--port', '--contract-path', '--registration', '--header', '--fake', '--synth', '--layout-scheme'):
        ap.add_argument(a, required=True)
    ap.add_argument('--spaced-fake', help='a copy of the fake plugin under a directory whose name holds spaces')
    o = ap.parse_args()

    try:
        verbs = declarations(o.contract_path)
    except Refused as e:
        print('FAIL %s' % e)
        return 1
    mine = {v['verb'] for v in verbs if v['package'] == OWNER and v['item'] in OWN_ITEMS}
    # a package the host's registrations lean on must be installed, else its verbs are never driven (#361); since ruling
    # R5 it also declares this host's own verbs
    step(protocol_installed(o.contract_path), "plugin-hostd-protocol's package is installed under %s: its domain %s declares chain of %s"
         % (o.contract_path, PROTOCOL_DOMAIN, HOST))
    if not mine:
        print('host_verbs_check: no verb of %s (%s) for %s under %s' % (OWNER, ', '.join(OWN_ITEMS), HOST, o.contract_path),
              file=sys.stderr)
        return 2
    print('host_verbs_check: %d verbs name %s, %d of them its own (%s), from %s'
          % (len(verbs), HOST, len(mine), ', '.join(OWN_ITEMS), o.contract_path))

    # the reverse: what the host registers is what is declared for it
    table = registrations(o.registration, o.header)
    declared_elsewhere = {v['verb'] for v in verbs if v['verb'] not in mine}
    registered = set()
    for kind, word, text in table:
        # the header is plugin-hostd-protocol's and defines every verb of its domain: a macro of a verb that is not one of
        # OWN_ITEMS is another item's declaration, held as one of another package's
        if kind == 'declared' and word not in mine:
            kind = 'elsewhere'
        if kind == 'declared':
            registered.add(word)
            step(word in mine, 'registered %s is a verb %s declares for %s' % (text, OWNER, HOST))
        elif kind == 'typed':
            ok = word not in mine and (word in declared_elsewhere or word in AWAITING)
            whose = 'another package\'s' if word in declared_elsewhere else '%s\'s, not installed yet' % AWAITING.get(word)
            step(ok, 'registered %s: %s' % (text, 'its declaration is ' + whose if ok
                                             else 'a verb with no declaration, or a declared one typed by hand'))
        elif kind == 'elsewhere':
            ok = word not in mine and (word in declared_elsewhere or word in AWAITING)
            whose = ('another package declares %s' % word if word in declared_elsewhere
                     else '%s declares %s, not installed here' % (AWAITING.get(word), word))
            step(ok, 'registered %s, which the header does not define: %s' % (text, whose if ok else 'no package declares %s' % word))
    step(registered == mine, 'the declared verbs the host registers are the ones %s declares: missing %s, extra %s'
         % (OWNER, sorted(mine - registered) or 'none', sorted(registered - mine) or 'none'))

    host = Host(int(o.port))
    fx, synth, fx2 = '0', '1', '2'
    for line, want in (('add clap:%s#org.omx-clap-host.test.passthrough %s' % (o.fake, fx), 'resp ' + fx),
                       ('add clap:%s#org.omx-clap-host.test.synth %s' % (o.synth, synth), 'resp ' + synth),
                       ('add clap:%s#org.omx-clap-host.test.passthrough %s' % (o.fake, fx2), 'resp ' + fx2)):
        got = host.send(line)
        step(got == want, '%s -> %s' % (line, got))
    if o.spaced_fake:
        # a plugin path with spaces in it is one uri: the protocol splits the line at every space (clap uri with a space, answered -101)
        for line, want in (('add clap:%s#org.omx-clap-host.test.passthrough 3' % o.spaced_fake, 'resp 3'),
                           ('add clap:%s#org.omx-clap-host.test.passthrough 4 a client name' % o.spaced_fake, 'resp 4'),
                           ('add "clap:%s#org.omx-clap-host.test.passthrough" 5' % o.spaced_fake, 'resp 5'),
                           ('remove 3', 'resp 0'), ('remove 4', 'resp 0'), ('remove 5', 'resp 0')):
            got = host.send(line)
            step(got == want, '%s -> %s' % (line, got))
    # a preset file of the passthrough's, params only, for preset_show's file form
    preset = os.path.join(tempfile.mkdtemp(prefix='host-verbs-'), 'preset.json')
    with open(preset, 'w') as f:
        json.dump({'format': 'org.openmixer.preset/1', 'plugin': {'id': 'org.omx-clap-host.test.passthrough'},
                   'id': 'p', 'name': 'P', 'params': [{'symbol': '0', 'unit': 'none', 'value': 0.5}]}, f)
    subst = {'fx': fx, 'fx2': fx2, 'synth': synth, 'scheme': o.layout_scheme, 'pin': o.layout_scheme + ':' + '0' * 64,
             'preset': preset, 'missing': os.path.join(os.path.dirname(preset), 'missing.json')}

    for v in verbs:
        name, level, codes = v['verb'], v['level'], v['codes']
        if name not in EXAMPLES:
            step(False, '%s is declared for %s (%s) and this test has no example of it' % (name, HOST, level))
            continue
        good, bad = EXAMPLES[name]
        line = ' '.join([name] + fitted(v['format'], [a.format(**subst) for a in good]))
        got = host.send(line)
        if name in PENDING:
            step(not shape(got, v['reply']), '%s -> %s: pending %s (answers nothing declared yet; the entry goes when it does)'
                 % (line, got, PENDING[name]))
            continue
        refused = 'invalidOperation' in codes and got == 'resp %d' % codes['invalidOperation']
        if level == 'required':
            step(shape(got, v['reply']), '%s (required) -> %s: the shape of "%s"' % (line, got, v['reply']))
        elif level == 'optional':
            step(shape(got, v['reply']) or refused, '%s (optional) -> %s: "%s" or the refusal' % (line, got, v['reply']))
        else:
            step(refused, '%s (unsupported) -> %s: refused with invalidOperation %s' % (line, got, codes.get('invalidOperation')))
        # the refusals of a required verb, and of an optional one this host answers (its example took the declared shape)
        if level != 'required' and not (level == 'optional' and shape(got, v['reply'])):
            continue
        for words_, code in bad:
            line = ' '.join([name] + [a.format(**subst) for a in words_])
            if code not in codes:
                step(False, '%s: the example answers %s, a code the verb does not declare (%s)' % (line, code, sorted(codes)))
                continue
            got = host.send(line)
            step(got == 'resp %d' % codes[code], '%s -> %s: %s, resp %d' % (line, got, code, codes[code]))

    # the chain the loop formed, its members' state saved and loaded back (plugin-hostd's checkpoint does the same)
    with tempfile.TemporaryDirectory() as tmp:
        for verb in ('state_save', 'state_load'):
            got = host.send('%s %s' % (verb, tmp))
            step(got == 'resp 0', '%s %s after the chain -> %s' % (verb, tmp, got))

    print('host_verbs_check: %s' % ('held' if failures == 0 else '%d failures' % failures))
    return 1 if failures else 0


if __name__ == '__main__':
    sys.exit(main())
