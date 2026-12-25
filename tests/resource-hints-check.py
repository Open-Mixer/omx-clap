#!/usr/bin/env python3
# SPDX-License-Identifier: GPL-3.0-or-later
# Copyright (C) 2026 Pau Aliagas <linuxnow@gmail.com>
#
# resource-hints-check.py — the resource hints as omx-clap-scan --json writes them, held to plugin-hostd-protocol's
# RESOURCE_HINTS (its domain resource): every hint by its word, in the domain's order, with the domain's x-figure-unit, and
# tests/fake_ext.clap's declaration of two read back with the five others null, never 0. The LV2 face's namespace
# (LV2_CORE_RESOURCE_HINTS_NS, lv2/core/lv2_core.h) is the domain's x-extension.lv2 namespace, and each hint's property,
# its word in lower camel case, is a property the protocol's omx-resource-hints.ttl declares with that word as label.
#
#   resource-hints-check.py [--self-test] <omx-clap-scan> <fake_ext.clap> <resource.json> <omx-resource-hints.ttl>
#
# --self-test runs the check once clean and once per sabotage of the domain as read (a unit changed, the words
# reversed, a word renamed, the LV2 namespace moved) and of the dump (an unknown hint written 0); each must be named.
# Exit 0 held; 1 a difference; 2 usage.
import copy, json, os, re, subprocess, sys

USAGE = "resource-hints-check.py [--self-test] <omx-clap-scan> <fake_ext.clap> <resource.json> <omx-resource-hints.ttl>"

AT_REST, THREADS = 3145728, 2
ARMS = ('unit', 'order', 'word', 'unknown-zero', 'namespace')

def camel(word):
    """A hint's word in lower camel case, footprint-at-rest as footprintAtRest.

    PRE: word is not empty.
    POST: the same letters with no hyphen.
    """
    assert word, 'camel: an empty word'
    head, *rest = word.split('-')
    name = head + ''.join(w[:1].upper() + w[1:] for w in rest)
    assert name.lower() == word.replace('-', '').lower(), f'camel: {name} is not {word}'
    return name

def read_hints(domain):
    """RESOURCE_HINTS of plugin-hostd-protocol's domain resource, as this check reads it.

    PRE: domain is the domain's document, holding components.schemas.RESOURCE_HINTS.
    POST: `lv2` has the prefix and the namespace, and `words` one or more {word, unit} in the domain's order.
    """
    item = domain.get('components', {}).get('schemas', {}).get('RESOURCE_HINTS')
    assert item is not None, 'the domain resource declares no RESOURCE_HINTS'
    hints = {'lv2': dict(item['x-extension']['lv2']),
             'words': [{'word': k['const'], 'unit': k['x-figure-unit']} for k in item['oneOf']]}
    assert {'prefix', 'namespace'} <= hints['lv2'].keys(), 'RESOURCE_HINTS names no LV2 prefix or namespace'
    assert hints['words'], 'RESOURCE_HINTS holds no word'
    return hints

def check_lv2(hints, ns, ttl):
    """The differences of the LV2 face: the namespace, and one labelled property of the Turtle per hint.

    PRE: hints is read_hints's, with a word; ttl is the Turtle's text, not empty.
    POST: every difference is a sentence, and a namespace that is not the domain's is among them.
    """
    assert hints['words'], 'check_lv2: no hint to hold'
    assert ttl, 'check_lv2: an empty Turtle'
    bad = []
    moved = ns != hints['lv2']['namespace']
    if moved:
        bad.append(f"LV2_CORE_RESOURCE_HINTS_NS is {ns}, RESOURCE_HINTS says {hints['lv2']['namespace']}")
    prefix = hints['lv2']['prefix']
    if f'@prefix {prefix}: <{ns}> .' not in ttl:
        bad.append(f'the Turtle does not bind {prefix}: to {ns}')
    for w in hints['words']:
        if not re.search(rf'^{prefix}:{camel(w["word"])}\n(?:    .*\n)*?    rdfs:label "{re.escape(w["word"])}"', ttl, re.M):
            bad.append(f'{prefix}:{camel(w["word"])} is no property of the Turtle labelled {w["word"]}')
    assert all(isinstance(b, str) and b for b in bad), 'check_lv2: a difference that is no sentence'
    assert bad or not moved, 'check_lv2: a moved namespace unnamed'
    return bad

def check(hints, plugin):
    """The differences between a plugin's scanned resource_hints and RESOURCE_HINTS, with fake_ext's two figures.

    PRE: hints is read_hints's, with a word; plugin is one plugin of omx-clap-scan --json.
    POST: every difference is a sentence; none only when the dump's hints are the domain's words in its order.
    """
    assert hints['words'], 'check: no hint to hold'
    assert isinstance(plugin, dict), 'check: no plugin of the dump'
    bad = []
    rh = plugin.get('resource_hints')
    if rh is None:
        return ['fake_ext writes no resource_hints']
    keys = [k for k in rh if k not in ('declared', 'refused')]
    words = [w['word'] for w in hints['words']]
    if keys != words:
        bad.append(f'the hints are {keys}, RESOURCE_HINTS says {words}')
    for w in hints['words']:
        got = rh.get(w['word'], {}).get('unit')
        if got != w['unit']:
            bad.append(f"{w['word']}: unit {got}, RESOURCE_HINTS says {w['unit']}")
    want = {'footprint-at-rest': AT_REST, 'threads-spawned': THREADS}
    for word in words:
        fig = rh.get(word, {}).get('figure', 'absent')
        if fig != want.get(word):
            bad.append(f'{word}: figure {fig}, fake_ext declares {want.get(word)}')
    if rh.get('declared') != 0b1001 or 'refused' in rh:
        bad.append(f"declared {rh.get('declared')}, refused {rh.get('refused')}: fake_ext declares bits 0 and 3")
    assert all(isinstance(b, str) and b for b in bad), 'check: a difference that is no sentence'
    assert bad or keys == words, 'check: hints out of order unnamed'
    return bad

def sabotage(hints, plugin, arm):
    """Copies of the domain and the dump with the one difference the arm names.

    PRE: arm is one of ARMS; hints is read_hints's.
    POST: a pair of copies, one of them not what was handed in; the originals are untouched.
    """
    assert arm in ARMS, f'sabotage: no arm {arm}'
    assert hints['words'], 'sabotage: no hint to change'
    before = json.dumps([hints, plugin])
    h, p = copy.deepcopy(hints), copy.deepcopy(plugin)
    word = {w['word']: w for w in h['words']}
    if arm == 'unit':
        word['threads-spawned']['unit'] = 'ms'
    elif arm == 'order':
        h['words'].reverse()
    elif arm == 'word':
        word['shared-load']['word'] = 'shared-memory'
    elif arm == 'unknown-zero':
        p['resource_hints']['activate-time']['figure'] = 0
    else:
        h['lv2']['namespace'] = 'https://www.openmixer.org/ns/resource#'
    assert json.dumps([h, p]) != before, f'sabotage {arm}: nothing changed'
    assert json.dumps([hints, plugin]) == before, f'sabotage {arm}: the original changed'
    return h, p

def main(argv):
    """The check, or with --self-test the clean run and its sabotage arms.

    PRE: argv is the command line without the program's name, strings alone.
    POST: 0 held or every sabotage caught, 1 a difference or a survivor, 2 usage.
    """
    assert all(isinstance(a, str) for a in argv), 'main: an argument that is no string'
    self_test = argv[:1] == ['--self-test']
    args = argv[1:] if self_test else argv
    if len(args) != 4:
        sys.stderr.write(USAGE + '\n')
        return 2
    scan, fake, domain, turtle = args
    with open(domain) as f:
        hints = read_hints(json.load(f))
    with open(turtle) as f:
        ttl = f.read()
    with open(os.path.join(os.path.dirname(os.path.abspath(__file__)), '..', 'lv2', 'core', 'lv2_core.h')) as f:
        m = re.search(r'^#define LV2_CORE_RESOURCE_HINTS_NS\s+"([^"]+)"', f.read(), re.M)
    ns = m.group(1) if m else None
    out = subprocess.run([scan, '--json', fake], check=True, capture_output=True, text=True).stdout
    plugin = json.loads(out)['files'][0]['plugins'][0]
    lines = [f'FAIL {b}' for b in check(hints, plugin) + check_lv2(hints, ns, ttl)]
    if self_test and not lines:
        for arm in ARMS:
            h, p = sabotage(hints, plugin, arm)
            got = check(h, p) + check_lv2(h, ns, ttl)
            lines.append(f'ok   sabotage {arm}: {got[0]}' if got else f'FAIL sabotage {arm}: survived')
    for line in lines:
        print(line)
    status = 1 if any(line.startswith('FAIL') for line in lines) else 0
    if status == 0:
        print('resource-hints-check: self test: every sabotage caught' if self_test else
              f"resource-hints-check: {len(hints['words'])} hints by plugin-hostd-protocol's words and units, fake_ext's two "
              f"read back, the LV2 properties in {ns}")
    assert status in (0, 1), f'main: exit status {status}'
    assert not self_test or status or len(lines) == len(ARMS), 'main: a sabotage arm that did not run'
    return status

sys.exit(main(sys.argv[1:]))
