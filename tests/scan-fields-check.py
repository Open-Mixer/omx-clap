#!/usr/bin/env python3
# SPDX-License-Identifier: GPL-3.0-or-later
# Copyright (C) 2026 Pau Aliagas <linuxnow@gmail.com>
#
# scan-fields-check.py — omx-clap-scan --fields held to the vocabulary it spells (plugin-hostd docs/formats.md, "The
# field dump"): the names `--fields --list` writes are the TERMs of this tree's clap domain and of plugin-db's lv2 domain, and the dumps of this tree's fixtures are
# records a table can read.
#
#   scan-fields-check.py <omx-clap-scan> <lv2 domain document> <fake.clap> <fake_synth.clap> <lv2 fixtures dir> <tables dir>
#
# <lv2 domain document> is plugin-db's contract.d/lv2/lv2.json (or <contractdir>/lv2/lv2.json installed): the LV2 TERMs; the CLAP terms are
# contract.d/clap/clap.json's. The list holds
# every CLAP extension, plugin feature and port type TERM by its id and value, and nothing else; every LV2 property
# TERM as <prefix>:<name> (lv2:port and lv2:index aside: the scopes are those), with rdf:type, rdfs:comment,
# rdfs:seeAlso, rdfs:range, doap:name, doap:license and doap:maintainer, and nothing else. Each dump starts with the version line,
# every record is <scope> TAB <field> TAB <value> with a scope of the format, a CLAP dump names its clap_entry and an
# LV2 dump its rdfs:seeAlso; the content fixture's dump names the range of each parameter it writes or reads
# (rdfs:range, `<parameter> <range>`), its file-taking one atom:Path; the LV2 one is made with the bundle's binary absent. <tables dir> is this tree's
# contract.d/omx-clap, the format tables' domains omx-clap/clap and omx-clap/lv2 (<f>/<f>.json, the map item
# OMX_CLAP_<F>_MAP, one row per source field, its const the field): every field a dump writes has a row of its table.
# --self-test is not offered: each check is a set equality whose failure names the difference.
# Exit 0 held; 1 a difference; 2 usage.
import glob, json, os, re, subprocess, sys

if len(sys.argv) != 7:
    sys.stderr.write(open(__file__).read().split('\n')[7][2:] + '\n')
    sys.exit(2)
scan, formats, fake, synth, lv2dir = sys.argv[1:6]
tables = sys.argv[6]
bad = []

# the CLAP terms are this tree's own, the items of the clap domain (contract.d/clap/clap.json, each word one term as
# its x-term)
CLAP_DOMAIN = os.environ.get('OMX_CLAP_DOMAIN_DOC') or os.path.join(os.path.dirname(os.path.dirname(os.path.abspath(__file__))), 'contract.d', 'clap', 'clap.json')


def terms(fmt):
    if fmt == 'clap':
        for item in json.load(open(CLAP_DOMAIN))['components']['schemas'].values():
            if item.get('x-kind') == 'terms':
                yield from (w['x-term'] for w in item['oneOf'])
        return
    # the LV2 terms are plugin-db's, the terms items of its lv2 domain: <formats dir> is that document
    for item in json.load(open(formats))['components']['schemas'].values():
        if item.get('x-kind') == 'terms':
            yield from (w['x-term'] for w in item['oneOf'])

listed = [l.split('\t') for l in subprocess.run([scan, '--fields', '--list'], check=True, capture_output=True, text=True).stdout.splitlines()]
if listed[0] != ['# omx-clap-scan --fields 1']:
    bad.append(f'--list starts {listed[0]}')
for kind, term in (('extension', 'extension'), ('feature', 'plugin-feature'), ('port-type', 'port-type')):
    have = {(r[2], r[3]) for r in listed[1:] if r[:2] == ['clap', kind]}
    want = {(t['id'], t['value']) for t in terms('clap') if t['kind'] == term}
    for d in sorted(want - have): bad.append(f'the list lacks the CLAP {kind} {d[0]} ({d[1]})')
    for d in sorted(have - want): bad.append(f'the list has the CLAP {kind} {d[0]} ({d[1]}), no TERM')
prefixes = {r[2]: r[3] for r in listed[1:] if r[:2] == ['lv2', 'prefix']}
def curie(uri):
    for p, ns in prefixes.items():
        if uri.startswith(ns) and re.fullmatch(r'[^#/]+', uri[len(ns):]): return f'{p}:{uri[len(ns):]}'
    bad.append(f'no prefix covers the LV2 property {uri}')
have = {r[2] for r in listed[1:] if r[:2] == ['lv2', 'field']}
want = {curie(t['uri']) for t in terms('lv2') if t['kind'] == 'property'} - {'lv2:port', 'lv2:index'}
want |= {'rdf:type', 'rdfs:comment', 'rdfs:seeAlso', 'rdfs:range', 'doap:name', 'doap:license', 'doap:maintainer'}
for d in sorted(want - have): bad.append(f'the list lacks the LV2 field {d}')
for d in sorted(have - want): bad.append(f'the list has the LV2 field {d}, which no TERM or table row names')

def ids(path):
    out = subprocess.run([scan, '--json', path], check=True, capture_output=True, text=True).stdout
    return [p['id'] for p in json.loads(out)['files'][0]['plugins']]

def dump(target, env=None):
    r = subprocess.run([scan, '--fields', target], capture_output=True, text=True, env=env)
    if r.returncode != 0:
        bad.append(f'--fields {target} exits {r.returncode}: {r.stderr.strip()}')
        return []
    lines = r.stdout.splitlines()
    if not lines or lines[0] != '# omx-clap-scan --fields 1':
        bad.append(f'--fields {target}: no version line')
    recs = [l.split('\t') for l in lines[1:]]
    scope = r'plugin|param:\d+|(audio|note)_(in|out):\d+' if target.startswith('clap:') else r'plugin|port:\d+'
    for rec in recs:
        if len(rec) != 3 or not re.fullmatch(scope, rec[0]) or not rec[1] or not rec[2]:
            bad.append(f'--fields {target}: the record {rec} is no <scope> TAB <field> TAB <value>')
    return recs

dumps = []
for path in (fake, synth):
    for i in ids(path):
        recs = dump(f'clap:{path}#{i}')
        if ['plugin', 'clap_entry', os.path.basename(path)] not in recs: bad.append(f'clap:{path}#{i}: no clap_entry record')
        dumps.append(('clap', recs))
manifests = sorted(glob.glob(os.path.join(lv2dir, '*.lv2', 'manifest.ttl')))
uris = [(m, u) for m in manifests for u in re.findall(r'^<([^>]+)>\s*\n\s*a lv2:Plugin', open(m).read(), re.M)]
if not uris: bad.append(f'no LV2 plugin under {lv2dir}')
env = dict(os.environ, LV2_PATH=os.path.abspath(lv2dir))
for m, u in uris:
    if glob.glob(os.path.join(os.path.dirname(m), '*.so')): continue   # the dump is proven where no binary is
    recs = dump(f'lv2:{u}', env)
    if not any(r[:2] == ['plugin', 'rdfs:seeAlso'] and r[2].startswith(os.path.basename(os.path.dirname(m)) + '/') for r in recs):
        bad.append(f'lv2:{u}: no rdfs:seeAlso record in its bundle')
    dumps.append(('lv2', recs))
CONTENT = 'urn:openmixer:test:content-fixture'
if any(u == CONTENT for _, u in uris):
    have = {tuple(r[2].split(' ')) for r in dump(f'lv2:{CONTENT}', env) if r[:2] == ['plugin', 'rdfs:range']}
    want = {('urn:openmixer:test:content-fixture#sample', 'atom:Path'), ('urn:openmixer:test:content-fixture#gain', 'atom:Float'),
            ('urn:openmixer:test:content-fixture#level', 'atom:Float')}
    for d in sorted(want - have): bad.append(f'lv2:{CONTENT}: no rdfs:range record {d[0]} {d[1]}')
    for d in sorted(have - want): bad.append(f'lv2:{CONTENT}: the rdfs:range record {" ".join(d)} it does not state')
else:
    bad.append(f'no {CONTENT} under {lv2dir}')
# a numeric patch parameter is dumped as the control the adapter presents it as: under the port number of its CLAP id
# (the port count plus its place among the properties in their URIs' order), named by the symbol lilv derives from its
# URN, typed a control port, with its range, lv2:integer for an atom:Int and its scale points as a port's ("<value> <label>",
# describe refuses a bare label); the patch fixture's URN twin, OB-Xf's shape
urn = dump('lv2:urn:openmixer:test:patch-fixture#urn', env)
for want_rec in (['port:4', 'lv2:symbol', 'zz_omx_patch_fixture_Cutoff'], ['port:4', 'rdf:type', 'lv2:ControlPort'],
                 ['port:4', 'rdf:type', 'lv2:InputPort'], ['port:4', 'rdf:type', 'lv2:Parameter'], ['port:4', 'lv2:name', 'Cutoff'],
                 ['port:4', 'lv2:minimum', '0'], ['port:4', 'lv2:maximum', '1'], ['port:4', 'lv2:default', '0.5'],
                 ['port:5', 'lv2:symbol', 'zz_omx_patch_fixture_Voices'], ['port:5', 'lv2:portProperty', 'lv2:integer'],
                 ['port:5', 'lv2:default', '4'], ['port:5', 'lv2:scalePoint', '1 Mono'], ['port:5', 'lv2:scalePoint', '8 Eight']):
    if want_rec not in urn: bad.append(f'lv2:urn:openmixer:test:patch-fixture#urn: no record {want_rec}')
# what is no target, and a plugin that is not there: the exit status, a reason on stderr and nothing on stdout
for target, code in (('fake.clap', 2), ('clap:' + fake, 2), (f'clap:{fake}#no.such.id', 1), ('lv2:urn:openmixer:test:no-such-plugin', 1)):
    r = subprocess.run([scan, '--fields', target], capture_output=True, text=True, env=env)
    if r.returncode != code or r.stdout or not r.stderr.strip():
        bad.append(f'--fields {target}: exits {r.returncode}, not {code}, with {len(r.stdout)} characters on stdout and {len(r.stderr)} on stderr')
for fmt in ('clap', 'lv2'):
    doc = json.load(open(os.path.join(tables, fmt, f'{fmt}.json')))
    rows = {r['const'] for r in doc['components']['schemas'][f'OMX_CLAP_{fmt.upper()}_MAP']['oneOf']}
    for f in sorted({r[1] for k, recs in dumps if k == fmt for r in recs} - set(rows)):
        bad.append(f'the {fmt} table has no row for the dump\'s field {f}')
for b in bad: print(f'scan-fields-check: {b}', file=sys.stderr)
if bad: sys.exit(1)
print(f'scan-fields-check: the list is the TERMs ({len(listed) - 1} names); {len(dumps)} dumps ({sum(len(r) for _, r in dumps)} records) read, every field a row of the tables')
