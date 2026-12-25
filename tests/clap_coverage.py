#!/usr/bin/env python3
# SPDX-License-Identifier: GPL-3.0-or-later
# Copyright (C) 2026 Pau Aliagas <linuxnow@gmail.com>
"""CLAP coverage: for every CLAP plugin installed, whether this tree's omx-clap-host hosts it, and which
extensions it asked for that the host did not offer.

    clap_coverage.py scan     [--dirs <dir>,<dir>...] --out <dir> [--omx-clap-scan <path>]
    clap_coverage.py host     --out <dir> [--omx-clap-host <path>] [--batch 20] [--timeout 10] [--sandbox]
    clap_coverage.py classify --out <dir> [--clap-include /usr/include/clap]
    clap_coverage.py --self-test

scan     runs omx-clap-scan --json on each .clap file of the directories, one process per file, and writes
         plugins.tsv: one row per plugin (file, id, name, vendor, features, audio ports and channels, note ports,
         params, latency, instrument). A file that gave no plugin is one row with an empty id and scan = the
         scanner's code (timeout, crash:<signal>, dlopen, entry, unreadable, bundle, no-result) or no-plugin.
host     adds each plugin of plugins.tsv on omx-clap-host (`add clap:<file>#<id> <n>`, then `remove <n>`), a
         fresh host per --batch plugins and after any crash or hang, --timeout seconds per reply, and writes
         host.tsv: the answer per plugin (hosted, refused with its hosting code, crash or hang, at add or at
         remove). Between a hosted add and its remove it waits for the host's log to go quiet, and takes from it
         the lines "<plugin id>: extension not offered: <extension id>" into missing.tsv (file, id, extension).
         The host says those for a hosted plugin only: a refused plugin's instance ends before the host's tick.
         A "<N> unoffered ids unsaid" line is the host's count, not the plugin's: it goes to unsaid.tsv (batch,
         count) and into coverage.md's header, never onto a plugin's row.
         Resumable: a plugin already in host.tsv is not added again (remove the out dir for a fresh run).
         --sandbox runs the hosts in a private user, net, pid and mount namespace, with a tmpfs over the user's
         runtime dir and a PipeWire of its own with a null sink, under nice 10: nothing of the desk's graph is
         reachable. Without it the host runs as is, against whatever JACK server the environment names.
classify writes coverage.tsv (id, file, answer, code, missing extensions) and coverage.md: hosted N of M,
         the refusals by code with three example ids, the crashes and hangs by file, and per extension id
         declared in the installed CLAP headers the count of plugins that asked for it and whether the host
         offers it (include/omx-clap/host_extensions.h, and the ones omx-clap-host's configuration turns on in
         src/effects.c, named by their header constants).

The desk run is `make clap-coverage` (desk only, never in CI: the plugins are the desk's); its outputs land
in build/clap-coverage/. --self-test runs scan parsing, the host loop against a fake host (hosted, refused,
crash, hang) and classify on fake data, then breaks each rule on purpose (CLAP_COVERAGE_SABOTAGE) and
requires the self-test to go red. Exit 0 only when every check held and every sabotage was seen red.
"""
import argparse
import collections
import json
import os
import re
import shutil
import socket
import subprocess
import sys
import tempfile
import time

sys.path.insert(0, os.path.dirname(os.path.abspath(__file__)))  # -I leaves the script's directory off
import parity_harness as harness  # noqa: E402
from parity_harness import append_tsv, status_of, write_tsv  # noqa: E402

HERE = os.path.dirname(os.path.abspath(__file__))
ROOT = os.path.dirname(HERE)
SABOTAGE = os.environ.get('CLAP_COVERAGE_SABOTAGE', '')

PLUGIN_COLS = ['file', 'id', 'name', 'vendor', 'features', 'audio_in', 'audio_out', 'note_in', 'note_out', 'params',
               'latency', 'instrument', 'scan']
HOST_COLS = ['file', 'id', 'answer', 'code', 'reply', 'seconds', 'batch']
UNSAID_COLS = ['batch', 'count']
# a host whose socket closed is given this long to end before it is called a hang: an abort's handler can take a while
CLOSED_GRACE_S = 3.0
MISSING_COLS = ['file', 'id', 'extension']
COVERAGE_COLS = ['id', 'file', 'answer', 'code', 'missing']

# the configuration fields host_get_extension offers an extension for, each under CLAP_EXT_<FIELD> and its _COMPAT draft
CONFIGURED_FIELDS = ('preset_load', 'track_info', 'remote_controls')
UNOFFERED = re.compile(r'^(.+?): extension not offered: (\S+)\s*$')
UNSAID = re.compile(r': (\d+) unoffered ids unsaid\b')


def read_tsv(path):
    """the rows of a TSV a run may not have written yet: none when it is missing"""
    return harness.read_tsv(path, missing_ok=True)


# ---------------------------------------------------------------- scan


def ports_of(ports):
    """'<ports>/<channels>' of one side: 1/2 is one port of two channels"""
    return f"{len(ports)}/{sum(p.get('channels', 0) for p in ports)}"


def rows_of_scan(path, doc):
    """plugins.tsv rows of one file's omx-clap-scan --json document"""
    rows = []
    for f in doc.get('files', []):
        if 'error' in f:
            rows.append(dict(file=f.get('path', path), scan=f.get('code') or 'no-code', name=f['error']))
            continue
        for p in f.get('plugins', []):
            ap = p.get('audio_ports', {})
            np = p.get('note_ports', {})
            features = p.get('features', [])
            rows.append(dict(file=f.get('path', path), id=p.get('id', ''), name=p.get('name', ''), vendor=p.get('vendor', ''),
                             features=','.join(features), audio_in=ports_of(ap.get('inputs', [])),
                             audio_out=ports_of(ap.get('outputs', [])), note_in=np.get('inputs', 0), note_out=np.get('outputs', 0),
                             params=len(p.get('params', [])), latency=p.get('latency', ''),
                             instrument='yes' if 'instrument' in features else 'no', scan='ok'))
    if not rows and SABOTAGE != 'scan-fail-blind':
        rows.append(dict(file=path, scan='no-plugin', name='no plugin listed'))
    return rows


def scan_file(scanner, path, timeout, cwd=None):
    try:
        p = subprocess.run([scanner, '--json', path], stdout=subprocess.PIPE, stderr=subprocess.DEVNULL, timeout=timeout, cwd=cwd)
    except subprocess.TimeoutExpired:
        return [dict(file=path, scan='timeout', name=f'no answer in {timeout} s')]
    if p.returncode < 0:
        return [dict(file=path, scan=f'crash:{-p.returncode}', name=f'the scanner itself died of signal {-p.returncode}')]
    try:
        doc = json.loads(p.stdout.decode(errors='replace'))
    except ValueError:
        return [dict(file=path, scan='no-result', name=f'exit {p.returncode}, no JSON')]
    rows = rows_of_scan(path, doc)
    if SABOTAGE == 'scan-fail-blind':
        rows = [r for r in rows if r.get('scan') == 'ok']
    return rows


def clap_files(dirs):
    files = []
    for d in dirs:
        if not os.path.isdir(d):
            continue
        for name in sorted(os.listdir(d)):
            path = os.path.join(d, name)
            if name.endswith('.clap') and (os.path.isfile(path) or os.path.isdir(path)):
                files.append(path)
    return files


def cmd_scan(a):
    os.makedirs(a.out, exist_ok=True)
    rows = []
    files = clap_files([d for d in (a.dirs or ','.join(declared_clap_dirs())).split(',') if d])
    # a plugin that writes a file where it runs writes it here, not in the tree
    cwd = os.path.join(a.out, 'cwd')
    os.makedirs(cwd, exist_ok=True)
    scanner = os.path.abspath(a.omx_clap_scan)
    for n, path in enumerate(files, 1):
        rows += scan_file(scanner, os.path.abspath(path), a.timeout, cwd)
        if n % 25 == 0:
            print(f'scan: {n} of {len(files)} files', flush=True)
    write_tsv(os.path.join(a.out, 'plugins.tsv'), PLUGIN_COLS, rows)
    ok = sum(r.get('scan') == 'ok' for r in rows)
    print(f'scan: {len(files)} files, {ok} plugins, {len(rows) - ok} files failed -> {a.out}/plugins.tsv')
    return 0


# ---------------------------------------------------------------- host


def parse_reply(reply):
    """(answer, code) of an add's reply: 'resp <n>' is hosted, 'resp <negative> [<hosting code>]' is refused"""
    parts = (reply or '').split()
    if len(parts) < 2 or parts[0] != 'resp':
        return 'error', reply or ''
    try:
        n = int(parts[1])
    except ValueError:
        return 'error', reply
    if n >= 0:
        return 'hosted', ''
    if SABOTAGE == 'refusal-blind':
        return 'refused', ''
    return 'refused', parts[2] if len(parts) > 2 else f'resp {n}'


def unsaid_of(text):
    """the host's count of unoffered ids it could not keep, summed over the window"""
    return sum(int(m.group(1)) for m in UNSAID.finditer(text))


def unoffered_of(text, plugin_id):
    """the extension ids the host's log says the plugin asked for and was not offered, in order, each once"""
    seen = []
    for line in text.splitlines():
        m = UNOFFERED.match(line)
        if m and (m.group(1) == plugin_id or SABOTAGE == 'attribution-blind') and (m.group(2) not in seen or SABOTAGE == 'dedupe-blind'):
            seen.append(m.group(2))
    return seen


class Host(harness.Host):
    """omx-clap-host on `port`, its feed port on port + 1 (drained after every reply), one timeout for every send."""

    def __init__(self, argv, port, env, logpath, timeout, cwd=None):
        super().__init__(argv + ['-n', '-p', str(port), '-f', str(port + 1)], port, env, logpath, cwd)
        self.timeout = timeout
        if not self.connect():
            self.kill()
            raise SystemExit(f'host: {argv[0]} did not start (log {logpath})')
        try:
            self.f = socket.create_connection(('127.0.0.1', port + 1), timeout=1)
            self.f.setblocking(False)
        except OSError:
            self.f = None

    def drain(self):
        if self.f:
            try:
                while self.f.recv(65536):
                    pass
            except OSError:
                pass

    def send(self, line):
        """(reply, None), or (None, 'closed' | 'timeout' | 'oserror <why>')"""
        reply, err = super().send(line, self.timeout)
        if not err:
            self.drain()
        return reply, err

    def settle(self, quiet=0.25, most=2.0):
        """wait until the log has not grown for `quiet` seconds, at most `most`: the host says one unoffered id per tick"""
        start = last_change = time.time()
        size = self.log_size()
        while time.time() - start < most:
            time.sleep(0.05)
            now = self.log_size()
            if now != size:
                size, last_change = now, time.time()
            elif time.time() - last_change >= quiet:
                break

    def dead(self, wait=0.0):
        """the exit status, or None while it runs; a host whose socket closed is given `wait` seconds to end"""
        try:
            return self.p.wait(wait) if wait and SABOTAGE != 'slow-death-blind' else self.p.poll()
        except subprocess.TimeoutExpired:
            return None

    def close_sockets(self):
        try:
            self.f and self.f.close()
        except OSError:
            pass

    def kill(self):
        super().kill()
        time.sleep(0.2)


def host_loop(a, env):
    plugins = [r for r in read_tsv(os.path.join(a.out, 'plugins.tsv')) if r.get('scan') == 'ok' and r.get('id')]
    hostp, missp, unsaidp = os.path.join(a.out, 'host.tsv'), os.path.join(a.out, 'missing.tsv'), os.path.join(a.out, 'unsaid.tsv')
    done = {(r['file'], r['id']) for r in read_tsv(hostp)} if SABOTAGE != 'resume-blind' else set()
    todo = [r for r in plugins if (r['file'], r['id']) not in done]
    logdir, cwd = os.path.join(a.out, 'logs'), os.path.join(a.out, 'cwd')
    os.makedirs(logdir, exist_ok=True)
    os.makedirs(cwd, exist_ok=True)
    batch0 = len({r['batch'] for r in read_tsv(hostp)})
    h, n, batchno = None, 0, batch0
    for count, r in enumerate(todo, 1):
        if h is None or (n >= a.batch and SABOTAGE != 'batch-blind'):
            if h:
                h.kill()
            batchno += 1
            n = 0
            h = Host([a.omx_clap_host], a.port, env, os.path.join(logdir, f'b{batchno:03d}.log'), a.timeout, cwd)
        row = dict(file=r['file'], id=r['id'], batch=f'b{batchno:03d}')
        offset = h.log_size()
        t0 = time.time()
        reply, err = h.send(f"add clap:{r['file']}#{r['id']} {n}")
        row['seconds'] = f'{time.time() - t0:.2f}'
        if err:
            rc = h.dead(CLOSED_GRACE_S if err != 'timeout' else 0.0)
            hang = rc is None and SABOTAGE != 'hang-blind'
            row.update(answer='hang' if hang else 'crash', code=f"at add: {err if rc is None else status_of(rc)}")
            append_tsv(hostp, HOST_COLS, row)
            if SABOTAGE != 'reset-blind':
                h.kill()
                h = None
            continue
        row['reply'] = reply
        row['answer'], row['code'] = parse_reply(reply)
        if row['answer'] == 'hosted':
            h.settle()
            said = h.log_since(offset)
            unsaid = unsaid_of(said)
            if unsaid:
                append_tsv(unsaidp, UNSAID_COLS, dict(batch=row['batch'], count=unsaid))
            for ext in unoffered_of(said, r['id']):
                append_tsv(missp, MISSING_COLS, dict(file=r['file'], id=r['id'], extension=ext))
            _, err = h.send(f'remove {n}')
            rc = h.dead(CLOSED_GRACE_S if err and err != 'timeout' else 0.05)
            if (err or rc is not None) and SABOTAGE != 'crash-blind':
                row.update(answer='crash' if rc is not None else 'hang',
                           code=f"at remove: {status_of(rc) if rc is not None else err}")
                append_tsv(hostp, HOST_COLS, row)
                h.kill()
                h = None
                continue
        n += 1
        append_tsv(hostp, HOST_COLS, row)
        if count % 20 == 0:
            print(f'host: {count} of {len(todo)} plugins', flush=True)
    if h:
        h.kill()
    print(f'host: {len(todo)} plugins added -> {hostp}')
    return 0


PIPEWIRE_CONF = ('context.objects = [\n  { factory = adapter\n    args = { factory.name = support.null-audio-sink\n'
                 '             node.name = clap-coverage-null media.class = Audio/Sink\n'
                 '             audio.position = [ FL FR ] } }\n]\n')


def inside_host(a):
    base = harness.private_runtime('host --sandbox', 'CLAP_COVERAGE_OUTER_RUNTIME', 'clap-coverage', '256m',
                                   'runtime.', a.out)
    rt = tempfile.mkdtemp(prefix='pw.', dir=base)
    pw, env = harness.start_pipewire(rt, 'clap-coverage.conf', PIPEWIRE_CONF, 'host')
    env['LD_LIBRARY_PATH'] = '/usr/lib64/pipewire-0.3/jack'
    try:
        return host_loop(a, env)
    finally:
        pw.kill()


def cmd_host(a):
    if not os.path.exists(a.omx_clap_host):
        raise SystemExit(f'host: missing {a.omx_clap_host}')
    a.omx_clap_host = os.path.abspath(a.omx_clap_host)
    if not a.sandbox:
        return host_loop(a, dict(os.environ))
    if os.environ.get('CLAP_COVERAGE_INSIDE') == '1':
        return inside_host(a)
    try:
        os.nice(10)
    except OSError:
        pass
    return harness.reenter_namespace(__file__, sys.argv[1:], 'CLAP_COVERAGE_INSIDE', 'CLAP_COVERAGE_OUTER_RUNTIME', ['-I'])


# ---------------------------------------------------------------- classify


def header_extensions(include):
    """every extension id the installed CLAP headers declare, as {id: name}"""
    found = {}
    pat = re.compile(r'\b(CLAP_EXT_[A-Z0-9_]+)\s*\[\]\s*=\s*"([^"]+)"')
    for d, _, files in os.walk(include):
        for name in files:
            if name.endswith('.h'):
                with open(os.path.join(d, name), errors='replace') as f:
                    for m in pat.finditer(f.read()):
                        found[m.group(2)] = m.group(1)
    return found


def configured_fields(effects=os.path.join(ROOT, 'src', 'effects.c')):
    """the configuration fields omx-clap-host turns on, read from its configure_core"""
    with open(effects) as f:
        text = f.read()
    m = re.search(r'static int configure_core\(void\)\s*\{(.*?)\n\}', text, re.S)
    on = set(re.findall(r'config\.([a-z_]+)\s*=\s*1\s*;', m.group(1))) if m else set()
    return [f for f in CONFIGURED_FIELDS if f in on]


def offered_extensions(extensions, fields=None, header=os.path.join(ROOT, 'include', 'omx-clap', 'host_extensions.h')):
    """the ids host_get_extension offers: the declared list, and for each configured field the ids the headers give
    CLAP_EXT_<FIELD> and CLAP_EXT_<FIELD>_COMPAT"""
    with open(header) as f:
        text = f.read()
    m = re.search(r'CLAP_HOST_EXTENSIONS_INIT\s*\{(.*?)\}', text, re.S)
    declared = re.findall(r'"([^"]+)"', m.group(1)) if m else []
    if SABOTAGE == 'offered-blind':
        return set()
    by_name = {name: ext for ext, name in extensions.items()}
    fields = configured_fields() if fields is None else fields
    configured = {by_name[n] for f in fields for n in (f'CLAP_EXT_{f.upper()}', f'CLAP_EXT_{f.upper()}_COMPAT') if n in by_name}
    # the surround and ambisonic draft ids are answered as the final ids whatever the configuration (host_get_extension)
    always = {by_name[n] for n in ('CLAP_EXT_SURROUND_COMPAT', 'CLAP_EXT_AMBISONIC_COMPAT') if n in by_name}
    return set(declared) | configured | always


def classify(plugins, host, missing, extensions, offered, unsaid=()):
    """coverage rows and the summary's numbers, a pure function of the tables"""
    answers = {(r['file'], r['id']): r for r in host}
    asked = collections.defaultdict(list)
    for r in missing:
        asked[(r['file'], r['id'])].append(r['extension'])
    rows, failed_files = [], []
    for p in plugins:
        if p.get('scan') != 'ok':
            failed_files.append(p)
            continue
        h = answers.get((p['file'], p['id']), {})
        exts = asked.get((p['file'], p['id']), []) if SABOTAGE == 'dedupe-blind' else sorted(set(asked.get((p['file'], p['id']), [])))
        rows.append(dict(id=p['id'], file=p['file'], answer=h.get('answer', 'not-run'), code=h.get('code', ''),
                         missing=','.join(exts)))
    hosted = [r for r in rows if r['answer'] == 'hosted' or (SABOTAGE == 'crash-blind' and r['answer'] == 'crash')]
    refusals = collections.defaultdict(list)
    for r in rows:
        if r['answer'] == 'refused':
            refusals[r['code']].append(r['id'])
    broken = collections.defaultdict(list)
    for r in rows:
        if r['answer'] in ('crash', 'hang') and not (SABOTAGE == 'crash-blind' and r['answer'] == 'crash'):
            broken[r['file']].append(f"{r['id']} ({r['answer']} {r['code']})")
    per_ext = collections.Counter()
    for r in rows:
        for e in r['missing'].split(',') if r['missing'] else []:
            per_ext[e] += 1
    ext_rows = []
    for e in sorted(set(extensions) | set(per_ext)):
        ext_rows.append(dict(extension=e, name=extensions.get(e, '(not in the headers)'), asked=per_ext.get(e, 0),
                             offered='yes' if e in offered else 'no'))
    return dict(rows=rows, total=len(rows), hosted=len(hosted), refusals=refusals, broken=broken, failed_files=failed_files,
                not_run=sum(r['answer'] == 'not-run' for r in rows), errors=sum(r['answer'] == 'error' for r in rows),
                unsaid=sum(int(u.get('count') or 0) for u in unsaid),
                extensions=ext_rows)


def render(c):
    out = ['# CLAP coverage', '',
           f"Hosted {c['hosted']} of {c['total']} plugins scanned"
           f"; {sum(len(v) for v in c['refusals'].values())} refused, {sum(len(v) for v in c['broken'].values())} crashed or hung"
           f", {c['errors']} answered no reply grammar, {c['not_run']} not run. "
           f"{len(c['failed_files'])} files failed to scan.", '',
           'Missing extensions are measured for hosted plugins only: a refused plugin ends before the host says them.'
           + (f" The host could not keep {c['unsaid']} unoffered ids (table full or busy)." if c['unsaid'] else ''), '',
           '## Refusals by code', '', '| code | plugins | examples |', '|---|---|---|']
    for code, ids in sorted(c['refusals'].items(), key=lambda kv: (-len(kv[1]), kv[0])):
        out.append(f"| {code} | {len(ids)} | {', '.join(ids[:3])} |")
    out += ['', '## Crashes and hangs by file', '', '| file | plugins |', '|---|---|']
    for f, items in sorted(c['broken'].items()):
        out.append(f"| {f} | {'; '.join(items)} |")
    out += ['', '## Files that failed to scan', '', '| file | scan | why |', '|---|---|---|']
    for p in c['failed_files']:
        out.append(f"| {p['file']} | {p.get('scan', '')} | {p.get('name', '')} |")
    out += ['', '## Extensions', '',
            'Plugins asked: the hosted plugins whose host log says the extension was asked for and not offered.', '',
            '| extension | header name | offered | plugins asked |', '|---|---|---|---|']
    for e in sorted(c['extensions'], key=lambda e: (-e['asked'], e['extension'])):
        out.append(f"| {e['extension']} | {e['name']} | {e['offered']} | {e['asked']} |")
    return '\n'.join(out) + '\n'


def cmd_classify(a):
    plugins = read_tsv(os.path.join(a.out, 'plugins.tsv'))
    host = read_tsv(os.path.join(a.out, 'host.tsv'))
    missing = read_tsv(os.path.join(a.out, 'missing.tsv'))
    extensions = header_extensions(a.clap_include)
    c = classify(plugins, host, missing, extensions, offered_extensions(extensions), read_tsv(os.path.join(a.out, 'unsaid.tsv')))
    write_tsv(os.path.join(a.out, 'coverage.tsv'), COVERAGE_COLS, c['rows'])
    with open(os.path.join(a.out, 'coverage.md'), 'w') as f:
        f.write(render(c))
    print(f"classify: hosted {c['hosted']} of {c['total']} -> {a.out}/coverage.md, coverage.tsv")
    return 0


# ---------------------------------------------------------------- self-test

FAKE_HOST = r'''
import os, signal, socket, sys, time
port = int(sys.argv[sys.argv.index('-p') + 1])
fb = socket.socket(); fb.setsockopt(socket.SOL_SOCKET, socket.SO_REUSEADDR, 1); fb.bind(('127.0.0.1', port + 1)); fb.listen(1)
s = socket.socket(); s.setsockopt(socket.SOL_SOCKET, socket.SO_REUSEADDR, 1); s.bind(('127.0.0.1', port)); s.listen(1)
c, _ = s.accept()
buf = b''
while True:
    d = c.recv(4096)
    if not d:
        break
    buf += d
    while b'\0' in buf:
        line, buf = buf.split(b'\0', 1)
        w = line.decode().split()
        if w[0] == 'add':
            pid = w[1].split('#', 1)[1]
            if 'crash' in pid:
                os.kill(os.getpid(), signal.SIGSEGV)
            if 'hang' in pid:
                time.sleep(60)
            if 'slowdeath' in pid:
                c.close(); time.sleep(1.0); os.kill(os.getpid(), signal.SIGABRT)
            if 'refuse' in pid:
                c.sendall(b'resp -102 hosting.clap.note-input\0')
                continue
            if 'bare' in pid:
                c.sendall(b'resp -101\0')
                continue
            for e in ('clap.gui', 'clap.gui', 'clap.render'):
                sys.stderr.write(f'{pid}: extension not offered: {e}\n'); sys.stderr.flush()
            sys.stderr.write(f'other.plugin: extension not offered: clap.undo/4\n'); sys.stderr.flush()
            if pid.endswith('ok1'):
                sys.stderr.write(f'{pid}: 3 unoffered ids unsaid, table full or busy\n'); sys.stderr.flush()
            c.sendall(f'resp {w[2]}\0'.encode())
        elif w[0] == 'remove':
            if os.environ.get('FAKE_DIE_ON_REMOVE') == w[1]:
                os.kill(os.getpid(), signal.SIGSEGV)
            c.sendall(b'resp 0\0')
'''


def free_port():
    """a port the fake host can listen on whose next port, its feed, is free too: each offer is held with the port after
    it until both are known free, since another test running beside this one (make -j4) may hold the second"""
    while True:
        s = socket.socket()
        s.bind(('127.0.0.1', 0))
        p = s.getsockname()[1]
        feed = socket.socket()
        try:
            if p < 65000:
                feed.bind(('127.0.0.1', p + 1))
                return p
        except OSError:
            pass
        finally:
            feed.close()
            s.close()


def self_test():
    fails, oks = [], 0

    def t(name, cond):
        nonlocal oks
        if cond:
            oks += 1
            print(f'ok   {name}')
        else:
            fails.append(name)
            print(f'FAIL {name}')

    os.makedirs(os.path.join(ROOT, 'build'), exist_ok=True)
    work = tempfile.mkdtemp(prefix='clap-coverage-self.', dir=os.path.join(ROOT, 'build'))
    try:
        # scan: one file of two plugins, a crashed file, a timed-out file, a file that lists nothing
        doc = {'files': [{'path': '/x/a.clap', 'plugins': [
            {'id': 'a.fx', 'name': 'A fx', 'vendor': 'v', 'features': ['audio-effect', 'stereo'],
             'audio_ports': {'inputs': [{'channels': 2}], 'outputs': [{'channels': 2}, {'channels': 1}]},
             'note_ports': {'inputs': 0, 'outputs': 0}, 'params': [{}, {}, {}]},
            {'id': 'a.synth', 'name': 'A synth', 'vendor': 'v', 'features': ['instrument'],
             'audio_ports': {'inputs': [], 'outputs': [{'channels': 2}]}, 'note_ports': {'inputs': 1, 'outputs': 0}, 'params': []}]}]}
        rows = rows_of_scan('/x/a.clap', doc)
        t('scan: one row per plugin, ports as ports/channels, the instrument named',
          len(rows) == 2 and rows[0]['audio_in'] == '1/2' and rows[0]['audio_out'] == '2/3' and rows[0]['params'] == 3
          and rows[1]['instrument'] == 'yes' and rows[0]['instrument'] == 'no' and rows[1]['note_in'] == 1)
        crashed = rows_of_scan('/x/b.clap', {'files': [{'path': '/x/b.clap', 'code': 'crash:11', 'error': 'timed out, says the text'}]})
        timed = rows_of_scan('/x/c.clap', {'files': [{'path': '/x/c.clap', 'code': 'timeout', 'error': 'crashed, says the text'}]})
        loader = rows_of_scan('/x/e.clap', {'files': [{'path': '/x/e.clap', 'code': 'dlopen', 'error': "can't open"}]})
        empty = rows_of_scan('/x/d.clap', {'files': [{'path': '/x/d.clap', 'plugins': []}]})
        t('scan: a crashed file is a row, its scan the code crash:11, whatever the text says',
          len(crashed) == 1 and crashed[0]['scan'] == 'crash:11' and not crashed[0].get('id'))
        t('scan: a timed-out file is a row, scan=timeout by its code', len(timed) == 1 and timed[0]['scan'] == 'timeout')
        t('scan: a file the loader refused is a row, scan=dlopen', len(loader) == 1 and loader[0]['scan'] == 'dlopen')
        t('scan: a file that lists no plugin is a row, scan=no-plugin', len(empty) == 1 and empty[0]['scan'] == 'no-plugin')

        # replies and the log
        t('reply: resp <n> is hosted', parse_reply('resp 3') == ('hosted', ''))
        t('reply: a refusal keeps its hosting code', parse_reply('resp -102 hosting.clap.note-input') == ('refused', 'hosting.clap.note-input'))
        t('reply: a bare refusal keeps its number', parse_reply('resp -101') == ('refused', 'resp -101'))
        log = ('a.fx: extension not offered: clap.gui\nnoise\na.fx: extension not offered: clap.gui\n'
               'b.fx: extension not offered: clap.undo/4\na.fx: extension not offered: clap.render\n')
        t('log: the plugin\'s unoffered ids, each once, in order', unoffered_of(log, 'a.fx') == ['clap.gui', 'clap.render'])
        t('log: another plugin\'s lines are not this one\'s', 'clap.undo/4' not in unoffered_of(log, 'a.fx'))

        # the host loop against a fake host: hosted, refused with a code, refused bare, a crash, a hang
        out = os.path.join(work, 'out')
        os.makedirs(out)
        fake = os.path.join(work, 'fake-host')
        with open(fake, 'w') as f:
            f.write(f'#!{sys.executable} -I\n' + FAKE_HOST)
        os.chmod(fake, 0o755)
        plist = [dict(file='/x/a.clap', id=i, scan='ok') for i in
                 ('p.ok1', 'p.refuse', 'p.crash', 'p.ok2', 'p.bare', 'p.hang', 'p.ok3', 'p.slowdeath')]
        plist.append(dict(file='/x/b.clap', scan='crash:11', name='crashed with signal 11'))
        write_tsv(os.path.join(out, 'plugins.tsv'), PLUGIN_COLS, plist)
        a = argparse.Namespace(out=out, omx_clap_host=fake, batch=2, timeout=1.5, port=free_port(), sandbox=False)
        host_loop(a, dict(os.environ))
        host = read_tsv(os.path.join(out, 'host.tsv'))
        by = {r['id']: r for r in host}
        t('host: every scanned plugin answered, the failed file not added', set(by) == {p['id'] for p in plist if p.get('id')})
        t('host: hosted', by.get('p.ok1', {}).get('answer') == 'hosted' and by.get('p.ok3', {}).get('answer') == 'hosted')
        t('host: refused with its code', by.get('p.refuse', {}).get('code') == 'hosting.clap.note-input')
        t('host: a crash at add', by.get('p.crash', {}).get('answer') == 'crash' and 'signal 11' in by['p.crash'].get('code', ''))
        t('host: a hang at add', by.get('p.hang', {}).get('answer') == 'hang')
        t('host: a host that closes its socket and dies after is a crash, not a hang',
          by.get('p.slowdeath', {}).get('answer') == 'crash' and 'signal 6' in by['p.slowdeath'].get('code', ''))
        t('host: a fresh host per batch of 2', by.get('p.ok1', {}).get('batch') == by.get('p.refuse', {}).get('batch')
          and by.get('p.ok2', {}).get('batch') == by.get('p.bare', {}).get('batch') and len({r['batch'] for r in host}) == 5)
        t('host: a fresh host after a crash: the next plugin is hosted', by.get('p.ok2', {}).get('answer') == 'hosted'
          and by['p.ok2'].get('batch') != by.get('p.crash', {}).get('batch'))
        unsaid = read_tsv(os.path.join(out, 'unsaid.tsv'))
        t('host: the host\'s unsaid count kept for the run, never on a plugin\'s row',
          [u['count'] for u in unsaid] == ['3'] and not any('unsaid' in r for r in host))
        missing = read_tsv(os.path.join(out, 'missing.tsv'))
        t('host: the unoffered ids of a hosted plugin, each once',
          sorted(r['extension'] for r in missing if r['id'] == 'p.ok1') == ['clap.gui', 'clap.render'])
        t('host: another plugin\'s log lines not counted', not any(r['extension'] == 'clap.undo/4' for r in missing))
        host_loop(a, dict(os.environ))
        t('host: resumable, nothing added twice', len(read_tsv(os.path.join(out, 'host.tsv'))) == len(host))

        # a crash at remove: the answer is the crash, not hosted
        out2 = os.path.join(work, 'out2')
        os.makedirs(out2)
        write_tsv(os.path.join(out2, 'plugins.tsv'), PLUGIN_COLS, [dict(file='/x/a.clap', id='p.ok', scan='ok')])
        host_loop(argparse.Namespace(out=out2, omx_clap_host=fake, batch=20, timeout=1.5, port=free_port(), sandbox=False),
                  dict(os.environ, FAKE_DIE_ON_REMOVE='0'))
        r2 = read_tsv(os.path.join(out2, 'host.tsv'))
        t('host: a crash at remove is a crash', len(r2) == 1 and r2[0]['answer'] == 'crash' and r2[0]['code'].startswith('at remove'))

        # the shared namespace helper refuses a process that is not pid 1 of a private namespace, before it mounts anything
        try:
            harness.private_runtime('self-test', 'CLAP_COVERAGE_NO_SUCH_VAR', 'clap-coverage', '1m', 'runtime.', work)
            refused = False
        except SystemExit as e:
            refused = 'not pid 1' in str(e)
        except Exception:  # it went on to mount: the guard is gone
            refused = False
        t('namespace: a process that is not pid 1 is refused', refused)

        # classify
        exts = {'clap.gui': 'CLAP_EXT_GUI', 'clap.render': 'CLAP_EXT_RENDER', 'clap.log': 'CLAP_EXT_LOG',
                'clap.preset-load/2': 'CLAP_EXT_PRESET_LOAD', 'clap.preset-load.draft/2': 'CLAP_EXT_PRESET_LOAD_COMPAT',
                'clap.track-info/1': 'CLAP_EXT_TRACK_INFO'}
        t('configuration: omx-clap-host turns on preset_load, track_info and remote_controls',
          configured_fields() == ['preset_load', 'track_info', 'remote_controls'])
        offered = offered_extensions(exts)
        t('offered: the declared list and the configured ones, named by their header constants',
          {'clap.log', 'clap.params', 'clap.tail', 'clap.preset-load/2', 'clap.preset-load.draft/2', 'clap.track-info/1'} <= offered
          and 'clap.gui' not in offered)
        t('offered: a field the configuration leaves off is not offered',
          'clap.preset-load/2' not in offered_extensions(exts, fields=['track_info']) and 'clap.track-info/1' in offered_extensions(exts, fields=['track_info']))
        c = classify(read_tsv(os.path.join(out, 'plugins.tsv')), host, missing, exts, offered, unsaid)
        t('classify: hosted 3 of 8, the failed file apart', c['hosted'] == 3 and c['total'] == 8 and len(c['failed_files']) == 1)
        t('classify: refusals by code', dict((k, len(v)) for k, v in c['refusals'].items()) == {'hosting.clap.note-input': 1, 'resp -101': 1})
        t('classify: crashes and hangs by file', len(c['broken'].get('/x/a.clap', [])) == 3)
        e = {r['extension']: r for r in c['extensions']}
        t('classify: per extension, the plugins that asked (each plugin once)', e['clap.gui']['asked'] == 3 and e['clap.render']['asked'] == 3)
        t('classify: offered or not', e['clap.log']['offered'] == 'yes' and e['clap.gui']['offered'] == 'no')
        md = render(c)
        t('report: hosted N of M', md.startswith('# CLAP coverage\n\nHosted 3 of 8 plugins scanned'))
        t('report: the refusal row with its examples', '| hosting.clap.note-input | 1 | p.refuse |' in md)
        t('report: the extension row', '| clap.gui | CLAP_EXT_GUI | no | 3 |' in md)
        t('report: an offered extension shows its count too', '| clap.log | CLAP_EXT_LOG | yes | 0 |' in md)
        t('report: the failed file by its code', '| /x/b.clap | crash:11 | crashed with signal 11 |' in md)
        t('report: the scope of the missing extensions and the unsaid count',
          'Missing extensions are measured for hosted plugins only' in md and 'could not keep 3 unoffered ids' in md)
        t('headers: the installed CLAP headers\' ids read as strings',
          not os.path.isdir('/usr/include/clap') or header_extensions('/usr/include/clap').get('clap.gui') == 'CLAP_EXT_GUI')
    finally:
        shutil.rmtree(work, ignore_errors=True)

    print(f"self-test: {oks} ok, {len(fails)} failed" + (f" ({SABOTAGE})" if SABOTAGE else ''))
    return 0 if not fails else 1


def sabotage_verdict(returncode, stdout):
    """(red, text) of one sabotaged self-test run: red when it ends non-zero naming a FAIL; a run that ends non-zero with
    no FAIL line died before its checks (a port held, a traceback) and is broken, named by its last line, never green"""
    failed = [l[5:] for l in stdout.splitlines() if l.startswith('FAIL ')]
    if returncode != 0 and failed:
        return True, f'red, {len(failed)} checks failed ({failed[0]})'
    if returncode != 0:
        last = next((l for l in reversed(stdout.splitlines()) if l.strip()), 'no output')
        return False, f'broken, the run died with no FAIL line: {last}'
    return False, 'stayed green'


def self_test_with_sabotage():
    rc = self_test()
    if SABOTAGE:
        return rc
    red = 0
    sabotages = ['scan-fail-blind', 'refusal-blind', 'attribution-blind', 'dedupe-blind', 'crash-blind', 'offered-blind', 'slow-death-blind',
                 'hang-blind', 'batch-blind', 'reset-blind', 'resume-blind']
    for s in sabotages:
        p = subprocess.run([sys.executable, '-I', os.path.abspath(__file__), '--self-test'],
                           env=dict(os.environ, CLAP_COVERAGE_SABOTAGE=s), stdout=subprocess.PIPE, stderr=subprocess.STDOUT, text=True)
        ok, text = sabotage_verdict(p.returncode, p.stdout)
        red += bool(ok)
        print(f"{'ok  ' if ok else 'FAIL'} sabotage {s}: {text}")
    print(f'sabotage: {red} of {len(sabotages)} red')
    return 0 if rc == 0 and red == len(sabotages) else 1


# ---------------------------------------------------------------- the declared list


def declared_clap_dirs(env=None):
    """The CLAP folders plugin-hostd-protocol declares (domain search-paths, SEARCH_PATHS_CLAP), in their order, ~ the
    caller's home: the default of `scan --dirs` (W6).

    PRE: env is None or a mapping; the domain is in the first OMX_CONTRACT_PATH directory that holds it, or installed.
    POST: a non-empty list of folders, or SystemExit naming the file."""
    assert env is None or hasattr(env, 'get'), 'PRE: env is a mapping'
    env = os.environ if env is None else env
    dirs = [d for d in (env.get('OMX_CONTRACT_PATH') or '').split(':') if d] + ['/usr/share/omx-contract/contract.d']
    rel = os.path.join('search-paths', 'search-paths.json')
    place = next((os.path.join(d, rel) for d in dirs if os.path.isfile(os.path.join(d, rel))), os.path.join(dirs[-1], rel))
    try:
        found = json.load(open(place))['components']['schemas']['SEARCH_PATHS_CLAP']['x-value']['clap']
    except (OSError, ValueError, KeyError, TypeError) as e:
        sys.exit('clap_coverage: no declared CLAP list at %s (%s): install plugin-hostd-protocol-contract or pass --dirs' % (place, e))
    return [os.path.expanduser(f) for f in found]


# ---------------------------------------------------------------- main


def main():
    if '--self-test' in sys.argv[1:]:
        return self_test_with_sabotage()
    ap = argparse.ArgumentParser(description=__doc__.split('\n\n')[0])
    sub = ap.add_subparsers(dest='cmd', required=True)
    p = sub.add_parser('scan')
    # unset: the declared CLAP list (plugin-hostd-protocol's domain search-paths), never a list of this file's own
    p.add_argument('--dirs', default=None)
    p.add_argument('--out', required=True)
    p.add_argument('--omx-clap-scan', default=os.path.join(ROOT, 'omx-clap-scan'))
    p.add_argument('--timeout', type=float, default=30)
    p = sub.add_parser('host')
    p.add_argument('--out', required=True)
    p.add_argument('--omx-clap-host', default=os.path.join(ROOT, 'omx-clap-host'))
    p.add_argument('--batch', type=int, default=20)
    p.add_argument('--timeout', type=float, default=10)
    p.add_argument('--port', type=int, default=5594)
    p.add_argument('--sandbox', action='store_true')
    p = sub.add_parser('classify')
    p.add_argument('--out', required=True)
    p.add_argument('--clap-include', default='/usr/include/clap')
    a = ap.parse_args()
    a.out = os.path.abspath(a.out)
    return {'scan': cmd_scan, 'host': cmd_host, 'classify': cmd_classify}[a.cmd](a)


if __name__ == '__main__':
    sys.exit(main())
