#!/usr/bin/env python3
# SPDX-License-Identifier: GPL-3.0-or-later
# Copyright (C) 2026 Pau Aliagas <linuxnow@gmail.com>
#
# A chain whose members have ports of their own on one client (chain_ports, docs/chain.md), over a private server: two
# hosts from the same cycles of one input (tests/jack_identity),
#
#   rack   the instances of chain 7, all on the client "rack", linked port to port as a program links clients
#   solo   the same plugins, one client each, linked the same way
#
# Every sound arm compares the two bit for bit: a member that ran before the one that feeds it would play the block
# before, and is told by it. comp (tests/fake_compressor.clap) and gain (tests/fault-14.clap) do not commute, pass
# (tests/fake.clap) reports 64 frames of latency.
#
#   member_ports_e2e.py            JACK_SERVER=pipewire (the default) or jackd: which server's libjack the host loads
#   MEMBER_PORTS_STRESS=<rounds>   the links, the members and the buffer size changed over and over, and nothing measured
#
# OMX_CLAP_HOST: the binary (default ./omx-clap-host). Exit 0 only when every arm held; one line an arm.

import ctypes
import os
import re
import shutil
import signal
import socket
import subprocess
import sys
import tempfile
import threading
import time
from pathlib import Path

sys.dont_write_bytecode = True
if os.environ.get("PROTOCOL_DIR"):
    sys.path.insert(0, os.path.join(os.environ["PROTOCOL_DIR"], "clients", "python"))
import plugin_hostd_client  # noqa: E402  plugin-hostd-protocol's python3-plugin-hostd-client

HERE = Path(__file__).resolve().parent
HOST = Path(os.environ.get("OMX_CLAP_HOST", HERE.parent / "omx-clap-host")).resolve()
SERVER = os.environ.get("JACK_SERVER", "pipewire")
STRESS = int(os.environ.get("MEMBER_PORTS_STRESS", "0"))
FRAMES = 24000
RESTLESS_FRAMES = 2048  # two cycles, a rest to the host, are 85 ms: longer than a loaded machine often holds a client up
REFUSED, NO_CLIENT = "resp -902", "resp -201"
COMP = f"clap:{HERE}/fake_compressor.clap#org.omx-clap-host.test.compressor"
PASS = f"clap:{HERE}/fake.clap#org.omx-clap-host.test.passthrough"
GAIN = f"clap:{HERE}/fault-14.clap#org.openmixer.fault.14"
CONFIGS = f"clap:{HERE}/fake.clap#org.omx-clap-host.test.configs"
SIDE = f"clap:{HERE}/fake.clap#org.omx-clap-host.test.sidechain"
FIXTURE = "lv2:urn:openmixer:test:host-fixture"
SYNTH = f"clap:{HERE}/fake_synth.clap#org.omx-clap-host.test.synth-midi"

failures = 0


def step(held, what):
    """Print one arm's line. Requires a truth value; ensures a failed arm is counted."""
    global failures
    print(("ok   " if held else "FAIL ") + what, flush=True)
    failures += not held


def run(*words, seconds=20):
    """A tool's exit code and output. Ensures it ends: a tool past its time answers 124."""
    try:
        done = subprocess.run(words, capture_output=True, text=True, timeout=seconds, check=False)
        return done.returncode, done.stdout
    except subprocess.TimeoutExpired:
        return 124, ""


def until(cond, seconds=5.0):
    """Whether cond() holds within the time, asked every 50 ms."""
    end = time.monotonic() + seconds
    while not cond():
        if time.monotonic() > end:
            return False
        time.sleep(0.05)
    return True


class Host:
    """One omx-clap-host with its log and its socket."""

    def __init__(self, name, port, home, **env):
        """Start it, `env` over this one's. Ensures it said ready; raises SystemExit otherwise."""
        self.name, self.path = name, home / f"{name}.log"
        # jackd's libjack, loaded here by a test, blocks it in this process, and a host started then would inherit that
        signal.pthread_sigmask(signal.SIG_UNBLOCK, {signal.SIGPIPE})
        with open(self.path, "wb") as log:
            self.proc = subprocess.Popen([HOST, "-n", "-p", str(port)], stdout=log, stderr=log, env={**os.environ, **env})
        if not until(lambda: "ready!" in self.log() or self.proc.poll() is not None, 20) or self.proc.poll() is not None:
            print(self.log())
            raise SystemExit(f"FAIL the {name} host did not start")
        self.client = plugin_hostd_client.Client(socket.create_connection(("127.0.0.1", port)), 30)

    def log(self):
        """What the host has said so far."""
        return self.path.read_text(errors="replace")

    def say(self, line):
        """One line's reply, empty when none came in 30 s."""
        try:
            reply, _ = self.client.try_send(line, 30)
        except OSError:
            reply = None
        return reply or ""

    def expect(self, line, want):
        """One line sent, its reply held to `want`."""
        got = self.say(line)
        step(got == want, f"{self.name}: {line.replace(str(HERE) + '/', '')} -> {got}" + ("" if got == want else f", not {want}"))

    def chain(self, chain=7):
        """The members of the chain's last read-back, in the walk's order."""
        said = re.findall(rf"^chain {chain}: ((?:effect_\d+ )*)with ports of their own in client (\S+), walk (\d+)$", self.log(), re.M)
        return [int(m) for m in re.findall(r"effect_(\d+)", said[-1][0])] if said else []

    def order(self, *want):
        """Whether the chain comes to run in this order within 5 s, said as an arm."""
        until(lambda: self.chain() == list(want))
        step(self.chain() == list(want), f"the walk's order is {self.chain()}, wanted {list(want)}")


def ports():
    """Every port of the graph."""
    return run("jack_lsp")[1].split("\n")


def port(member, name):
    """A port's name in the graph: of effect_<n> alone below 20 and on the rack's client, else on its own."""
    return ("rack:" if member < 20 else "") + f"effect_{member}:{name}"


class Links:
    """The links an arm made, both hosts' alike, taken away at its end."""

    def __init__(self):
        self.made = []

    def one(self, a, b):
        """Link two ports. Ensures a failed link is a failed arm."""
        rc = run("jack_connect", a, b)[0]
        if rc:
            step(False, f"link {a} -> {b}")
        self.made.append((a, b))

    def stereo(self, a, b):
        """Two members linked, both channels."""
        for ch in ("1", "2"):
            self.one(port(a, "out_" + ch), port(b, "in_" + ch))

    def series(self, *members):
        """Each member linked to the next."""
        for a, b in zip(members, members[1:]):
            self.stereo(a, b)

    def drop(self):
        """Take every link away."""
        for a, b in self.made:
            run("jack_disconnect", a, b)
        self.made = []


JACK_NO_START_SERVER = 0x01  # jack_options_t JackNoStartServer: a client that finds no server is an error, never a server of its own


class Stranger:
    """A client of the graph that is no host of ours, linking and unlinking through libjack in one process so that its links
    follow one another as fast as a client makes them (jack_connect starts a process for each).
    PRE: the server the tests use is up. POST: close() has taken the client away."""

    def __init__(self):
        self.lib = ctypes.CDLL("libjack.so.0")
        self.lib.jack_client_open.restype = ctypes.c_void_p
        self.lib.jack_client_open.argtypes = [ctypes.c_char_p, ctypes.c_int, ctypes.c_void_p]
        self.lib.jack_connect.argtypes = self.lib.jack_disconnect.argtypes = [ctypes.c_void_p, ctypes.c_char_p, ctypes.c_char_p]
        self.lib.jack_client_close.argtypes = [ctypes.c_void_p]  # undeclared, ctypes cuts the pointer to an int
        self.client = self.lib.jack_client_open(b"stranger", JACK_NO_START_SERVER, None)
        assert self.client, "the stranger found no server"

    def say(self, verb, a, b):
        """One link made or taken away; the host's answer for it, resp 0 when it went through."""
        call = self.lib.jack_connect if verb == "connect" else self.lib.jack_disconnect
        return "resp 0" if call(self.client, a.encode(), b.encode()) in (0, 17) else "resp -1"  # 17: EEXIST, a link that is already there

    def close(self):
        self.lib.jack_client_close(self.client)


def latency(name, way="capture"):
    """The range a port answers, as another client reads it."""
    return run(HERE / "jack_latency_probe", name, way)[1].strip()


class Figures:
    """A client that states a latency of its own, as it is given: port latency-figures:out to the capture side, :in to
    the playback side."""

    def __init__(self, least, most):
        """PRE: two 32-bit numbers, in any order. POST: its ports are there, or a failed arm says so."""
        assert 0 <= least < 2 ** 32 and 0 <= most < 2 ** 32
        self.proc = subprocess.Popen([HERE / "jack_latency_probe", "publish", str(least), str(most)],
                                     stdin=subprocess.PIPE, stdout=subprocess.PIPE, text=True)
        if self.proc.stdout.readline() != "ready\n":
            step(False, f"a client that states the latency {least} to {most}")
        assert self.proc.stdin

    def close(self):
        """PRE: open. POST: the client has ended."""
        assert self.proc.returncode is None
        try:
            self.proc.communicate(timeout=10)
        except subprocess.TimeoutExpired:
            self.proc.kill()
            self.proc.wait()
        assert self.proc.returncode is not None


def play(home, arm, heads, lasts, latencies=True):
    """The source into every head of the two sides and the last ones recorded, the rack's against the solo's.

    heads and lasts are lists of (rack member, solo member). Ensures an arm for each sound compared and one for the
    latency; returns the rack's recording.
    """
    names = [f"{side}{i}{ch}" for i in range(len(lasts)) for side in "rs" for ch in "12"]
    files = [home / f"{arm}.{n}" for n in names]
    feeder = subprocess.Popen([HERE / "jack_identity", str(FRAMES), "4", home / f"{arm}.source", *files],
                              stdin=subprocess.PIPE, stdout=subprocess.PIPE, text=True)
    links = Links()
    line = feeder.stdout.readline()
    while line and not line.startswith("ready"):
        line = feeder.stdout.readline()
    for pair in heads:
        for member in pair:
            for ch in ("1", "2"):
                links.one("identity-src:out", port(member, "in_" + ch))
    for i, pair in enumerate(lasts):
        for j, member in enumerate(pair):
            for c, ch in enumerate(("1", "2")):
                links.one(port(member, "out_" + ch), "identity-rec:" + "abcdef"[4 * i + 2 * j + c])
    if latencies:
        for ways, pairs, name in (("capture", lasts, "out_1"), ("playback", heads, "in_1")):
            for rack, solo in pairs:
                until(lambda: latency(port(rack, name), ways) == latency(port(solo, name), ways) != "")
                a, b = latency(port(rack, name), ways), latency(port(solo, name), ways)
                step(a == b != "", f"{arm}: the {ways} latency of effect_{rack}'s {name} is {a}, alone {b}")
    time.sleep(0.4)
    try:
        said = feeder.communicate("go\n", timeout=60)[0]
    except subprocess.TimeoutExpired:
        feeder.kill()
        said = ""
    links.drop()
    heard = not re.search(r" peak_[a-f]=0( |$)", said, re.M) and "done" in said
    for i in range(len(lasts)):
        for ch in "12":
            rack, solo = (home / f"{arm}.{side}{i}{ch}" for side in "rs")
            same = heard and rack.read_bytes() == solo.read_bytes() and rack.stat().st_size == 4 * FRAMES
            step(same, f"{arm}: output {ch} of effect_{lasts[i][0]} is bit for bit the one of the plugins one client each" + ("" if same else f" ({said.strip()})"))
    return (home / f"{arm}.r01").read_bytes()


def test_word(rack, solo):
    """The word, its refusals and the client's life."""
    caps = run(HOST, "--capabilities")[1].split()
    step("member_ports" in caps, "--capabilities declares member_ports")
    for line in ("chain_ports 7 member a:b", "chain_ports 7 alone rack", "chain_ports x member rack", "chain_ports -1 member rack",
                 "chain_ports 7 member " + "n" * 300):
        rack.expect(line, REFUSED)
    rack.expect("chain_ports 7 member other", "resp 0")
    rack.expect("chain_ports 7 member rack", "resp 0")
    rack.expect("chain_ports 7 member rack", "resp 0")
    step(not any(p.startswith(("rack:", "other:")) for p in ports()), "a declaration opens no client")
    # a name another client has: the add answers it, and the next one, once the name is free, joins
    solo.expect(f"add {PASS} 90 rack", "resp 90")
    rack.expect("chain_expect 10 7", "resp 0")
    rack.expect(f"add {COMP} 10", NO_CLIENT)
    solo.expect("remove 90", "resp 0")
    # the client is opened by the line that names the first member, before its add; an add that never comes leaves none
    def closed(name):
        return rack.log().count(f"chain 7: no member left, client {name} closed")
    before = closed("rack")
    rack.expect("chain_expect 10 7", "resp 0")
    rack.expect("chain_ports 7 member other", "resp 0")
    step(until(lambda: closed("rack") == before + 1), "the first member's chain_expect opens the client, and another name closes it")
    rack.expect("chain_expect 10 7", "resp 0")
    rack.expect("chain_expect 10 6", "resp 0")
    step(until(lambda: closed("other") == 1), "an add told of another chain leaves no client open")
    rack.expect("chain_ports 7 member rack", "resp 0")
    # a first member that is no plugin leaves no client behind
    rack.expect("chain_expect 10 7", "resp 0")
    step(rack.say(f"add clap:{HERE}/none.clap#none 10").startswith("resp -"), "a plugin that is not there is refused")
    step(not any(p.startswith("rack:") for p in ports()) and "chain 7: no member left, client rack closed" in rack.log(), "and the client opened for it is closed")
    for n, plugin in ((10, COMP), (11, PASS), (12, GAIN)):
        rack.expect(f"chain_expect {n} 7", "resp 0")
        rack.expect(f"add {plugin} {n}", f"resp {n}")
        # the ports are there when the add answers
        step({port(n, p) for p in ("in_1", "in_2", "out_1", "out_2")} <= set(ports()), f"effect_{n} has its ports on the client rack")
    step(not any(p.startswith("effect_1") for p in ports()), "no member has a client of its own")
    rack.order(10, 11, 12)
    rack.expect("chain_ports 7 member other", REFUSED)
    rack.expect("chain 7 10 11", REFUSED)
    rack.expect("chain 8 10 11", REFUSED)
    rack.expect(f"add {PASS} 80", "resp 80")
    rack.expect(f"add {PASS} 81", "resp 81")
    rack.expect("chain 9 80 81", "resp 0")
    rack.expect("chain_ports 9 member nine", REFUSED)
    rack.expect("remove 81", "resp 0")
    rack.expect("remove 80", "resp 0")


def test_sound(rack, solo, home):
    """The order is that of the links, whatever changes them."""
    links = Links()
    for n, plugin in ((20, COMP), (21, PASS), (22, GAIN), (23, GAIN)):
        solo.expect(f"add {plugin} {n}", f"resp {n}")
    # by the host's own verb, the names as they are alone; by their name in the graph
    for ch in "12":
        rack.expect(f"connect effect_10:out_{ch} effect_11:in_{ch}", "resp 0")
        rack.expect(f"connect rack:effect_11:out_{ch} rack:effect_12:in_{ch}", "resp 0")
    links.series(20, 21, 22)
    first = play(home, "in-the-order-added", [(10, 20)], [(12, 22)])
    for ch in "12":
        rack.expect(f"disconnect effect_10:out_{ch} effect_11:in_{ch}", "resp 0")
        rack.expect(f"disconnect effect_11:out_{ch} effect_12:in_{ch}", "resp 0")
    links.drop()

    links.series(12, 11, 10)
    links.series(22, 21, 20)
    rack.order(12, 11, 10)
    other = play(home, "against-the-order-added", [(12, 22)], [(10, 20)])
    step(first != other, "the two orders are two sounds")
    links.drop()

    # one more, linked in the middle of a line that runs
    rack.expect("chain_expect 13 7", "resp 0")
    rack.expect(f"add {GAIN} 13", "resp 13")
    links.series(12, 13, 10, 11)
    links.series(22, 23, 20, 21)
    rack.order(12, 13, 10, 11)
    play(home, "one-more-in-the-middle", [(12, 22)], [(11, 21)])
    links.drop()

    # two side by side into one, whose input JACK sums; the walk's order between the two is the one they arrived in
    links.stereo(13, 11)
    links.stereo(10, 11)
    links.stereo(23, 21)
    links.stereo(20, 21)
    rack.order(10, 12, 13, 11)
    play(home, "side-by-side", [(10, 20), (13, 23)], [(11, 21)])
    links.drop()

    # the first to arrive goes: the client stays, the others play on
    rack.expect("remove 10", "resp 0")
    step(not any(p.startswith("rack:effect_10:") for p in ports()), "a removed member leaves no port")
    links.series(13, 11, 12)
    links.series(23, 21, 22)
    rack.order(13, 11, 12)
    play(home, "without-the-first", [(13, 23)], [(12, 22)])

    # a loop is linked and taken away: the host plays on, and the order is the links' again
    loop = Links()
    loop.stereo(12, 13)
    time.sleep(0.5)
    step(sorted(rack.chain()) == [11, 12, 13] and rack.say("param_get 12 0").startswith("resp 0"), f"a loop: every member runs, {rack.chain()}")
    ring_latencies(rack)
    loop.drop()
    play(home, "after-the-loop", [(13, 23)], [(12, 22)])

    # pass asks for a restart and reports another latency: the same chain in the same order, the new figure told
    for host, member in ((rack, 11), (solo, 21)):
        host.expect(f"param_set {member} 0 128", "resp 0")
    until(lambda: latency(port(12, "out_1")) == "128 128")
    step(latency(port(12, "out_1")) == "128 128", f"a member restarted with 128 frames of latency: the last one's is {latency(port(12, 'out_1'))}")
    rack.order(13, 11, 12)
    play(home, "after-a-restart", [(13, 23)], [(12, 22)])
    links.drop()
    for host, member in ((rack, 11), (solo, 21)):
        host.expect(f"param_set {member} 0 64", "resp 0")


def ring_latencies(rack):
    """A ring 13 -> 11 -> 12 -> 13 fed from outside by 100 frames, heard outside 100 later: each member counts its
    givers that run before it in the cycle, so the figures are the same however often the graph asks for them.
    PRE: the ring is linked, 11 (64 frames of latency) added first. POST: one arm for the figures."""
    figures, links, seen = Figures(100, 100), Links(), []
    assert rack.chain()
    for ch in "12":
        links.one("latency-figures:out", port(13, "in_" + ch))
        links.one(port(12, "out_" + ch), "latency-figures:in")
    asked = lambda: tuple(latency(port(n, name), way) for n, name, way in
                          ((11, "out_1", "capture"), (13, "out_1", "capture"), (11, "in_1", "playback"), (12, "in_1", "playback")))
    want = ("64 64", "64 100", "64 164", "0 100")
    until(lambda: asked() == want)
    for _ in range(5):
        seen.append(asked())
        again = Links()
        again.one("latency-figures:out", port(20, "in_1"))
        time.sleep(0.15)
        again.drop()
        time.sleep(0.15)
    step(seen == [want] * 5, f"a ring fed from outside: its latencies stay {want}" + ("" if seen == [want] * 5 else f", not {seen}"))
    links.drop()
    figures.close()


def test_figures(rack, solo):
    """Another client states a latency that cannot be: its ends turned round, or no room above it. Both hosts live and
    answer with a range in order.
    PRE: both hosts run. POST: an arm for each host, direction and range."""
    assert rack.proc.poll() is None and solo.proc.poll() is None
    for host, member in ((rack, 11), (solo, 21)):
        host.expect(f"param_set {member} 0 64", "resp 0")
    until(lambda: rack.say("param_get 11 0") and latency(port(11, "out_1")) == "64 64")
    for least, most in ((300, 100), (2 ** 32 - 10, 2 ** 32 - 10)):
        figures, links = Figures(least, most), Links()
        for host, member in ((rack, 11), (solo, 21)):
            for ch in "12":
                links.one("latency-figures:out", port(member, "in_" + ch))
                links.one(port(member, "out_" + ch), "latency-figures:in")
            time.sleep(0.3)
            for name, way in (("out_1", "capture"), ("in_1", "playback")):
                got = [int(w) for w in latency(port(member, name), way).split()]
                held = host.proc.poll() is None and len(got) == 2 and 64 <= got[0] <= got[1]
                # jackd hands the figures on as they were stated; PipeWire may put them in order or drop them first
                if SERVER == "jackd":
                    held = held and got == [min(v + 64, 2 ** 32 - 1) for v in sorted((least, most))]
                step(held, f"{host.name}: {least} to {most} stated by another client, the {way} latency behind it is {got}")
        links.drop()
        figures.close()


def test_layout(rack, solo, home):
    """A member whose ports change while it runs: a rescan that keeps them, then one that leaves other main ports, which
    passes dry. The chain keeps its members and their order, and sounds as the plugins one client each.
    PRE: 11, 12, 13 are in the chain, 21, 22, 23 alone. POST: an arm for each change."""
    links = Links()
    for host, first in ((rack, 10), (solo, 20)):
        if host is rack:
            rack.expect("chain_expect 14 7", "resp 0")
        host.expect(f"add {CONFIGS} {first + 4}", f"resp {first + 4}")
    here = [p for p in ports() if p.startswith(port(14, ""))]
    assert here
    ins, outs = ([p.rsplit(":", 1)[1] for p in here if f":{way}_" in p] for way in ("in", "out"))
    for giver, taker, after in ((12, 14, 11), (22, 24, 21)):
        for i, ch in enumerate("12"):
            links.one(port(giver, "out_" + ch), port(taker, ins[i % len(ins)]))
            links.one(port(taker, outs[i % len(outs)]), port(after, "in_" + ch))
    links.stereo(13, 12)
    links.stereo(23, 22)
    rack.order(13, 12, 14, 11)
    wet = play(home, "before-a-layout", [(13, 23)], [(11, 21)])
    for value, arm in ((1, "after-a-rescan"), (102, "after-another-layout")):
        for host, member in ((rack, 14), (solo, 24)):
            host.expect(f"param_set {member} 0 {value}", "resp 0")
        if value == 102:
            for host in (rack, solo):
                step(until(lambda: "passes dry" in host.log()), f"{host.name}: the change of main ports is said")
        time.sleep(0.5)
        rack.order(13, 12, 14, 11)
        step([p for p in ports() if p.startswith(port(14, ""))] == here, f"{arm}: the member keeps its ports {ins + outs}")
        sound = play(home, arm, [(13, 23)], [(11, 21)])
        step((sound == wet) == (value == 1), f"{arm}: " + ("the sound is the one before" if value == 1 else "it passes dry"))
    links.drop()
    rack.expect("remove 14", "resp 0")
    solo.expect("remove 24", "resp 0")


def test_restless(rack, solo):
    """Links of other clients that never rest: this chain's own link is read all the same, and its latencies told.
    A loaded machine may hold the other links up for longer than the host waits for a rest (rack_settle_ms), and in that
    rest it needs no other guard: such a try says nothing and is made again, three at most. jackd's links always rest.
    PRE: 10, 11 and 12 are in the chain and not linked. POST: an arm for the order and one for the latency."""
    first, links = rack.chain(), Links()
    assert {10, 11, 12} <= set(first)
    for n in (90, 91):
        solo.expect(f"add {GAIN} {n}", f"resp {n}")
    resize(RESTLESS_FRAMES)
    time.sleep(1)

    def attempt():
        """PRE: the chain is in its first order. POST: it is again; (order read, latency told, longest rest in s, words)."""
        stop, turns = threading.Event(), []

        def churn():
            """PRE: none. POST: the link is as it was."""
            while not stop.is_set():
                turns.append(time.monotonic())
                assert solo.say("connect effect_90:out_1 effect_91:in_1") and solo.say("disconnect effect_90:out_1 effect_91:in_1")

        other = threading.Thread(target=churn)
        other.start()
        time.sleep(0.3)
        since = time.monotonic()
        for a, b in ((12, 11), (11, 10)):
            links.stereo(a, b)
        ordered = until(lambda: rack.chain()[:3] == [12, 11, 10], 3)
        told = until(lambda: latency(port(10, "out_1")) == "64 64", 3)
        took, churned, now = time.monotonic() - since, other.is_alive(), len(turns)
        longest = max((b - a for a, b in zip(turns, turns[1:])), default=0)
        stop.set()
        other.join()
        what = f"while other links change {now} times, {1000 * longest:.0f} ms apart at most"
        read = f"{what}: the order of the links made is read, {rack.chain()}"
        links.drop()
        through = f"{what}: the latency comes through too, {1000 * took:.0f} ms after the first link"
        return ordered and churned, told and churned, longest, read, through

    for left in (2, 1, 0):
        ordered, told, longest, read, through = attempt()
        if SERVER == "jackd" or longest < 2 * RESTLESS_FRAMES / 48000 or not left:
            break
        rack.order(*first)
    step(ordered, read)
    step(told, through)
    resize(256)
    for n in (90, 91):
        solo.expect(f"remove {n}", "resp 0")
    rack.order(*first)


def test_burst(rack):
    """Links made one after another are read once: a pair linked against the arrival order and taken away, over and over,
    by this host's own commands (the rack waits for the commands to rest) and by another client, which only the wait for
    the graph to settle (rack_settle_ms) holds back.
    The host may read them in a pause of two cycles between two lines, and twice at most for each such pause;
    and it waits 20 cycles at most for the last of them."""
    said = lambda: len(re.findall(r"^chain 7: (?:effect_\d+ )+with ports", rack.log(), re.M))
    first = rack.chain()
    stranger = Stranger()
    bursts = ((lambda verb: rack.say(f"{verb} effect_12:out_1 effect_11:in_1"), "this host's commands"),
              (lambda verb: stranger.say(verb, port(12, "out_1"), port(11, "in_1")), "another client's links"))
    try:
        for by, who in bursts:
            before = said()
            start = last = time.monotonic()
            pauses = 0
            for _ in range(200):
                for verb in ("connect", "disconnect"):
                    if by(verb) != "resp 0":
                        step(False, f"{verb} in a burst of {who}")
                    pauses += time.monotonic() - last > 2 * 256 / 48000
                    last = time.monotonic()
            took = (time.monotonic() - start) * 1000
            time.sleep(0.2)
            most = 2 * (pauses + 1) + took // (20 * 256 / 48)
            step(said() - before <= most, f"400 of {who} one after another in {took:.0f} ms, {pauses} pauses: the order was made {said() - before} times")
    finally:
        stranger.close()
    rack.expect("connect effect_12:out_1 effect_11:in_1", "resp 0")
    until(lambda: rack.chain().index(12) < rack.chain().index(11))
    step(rack.chain().index(12) < rack.chain().index(11), f"the last link of a burst is read, {rack.chain()} after {first}")
    rack.expect("disconnect effect_12:out_1 effect_11:in_1", "resp 0")
    rack.order(*first)


def test_side(rack, solo, home):
    """An auxiliary input fed from inside orders its giver first."""
    links = Links()
    rack.expect("chain_expect 14 7", "resp 0")
    rack.expect(f"add {SIDE} 14", "resp 14")
    rack.expect("chain_expect 15 7", "resp 0")
    rack.expect(f"add {GAIN} 15", "resp 15")
    solo.expect(f"add {SIDE} 24", "resp 24")
    solo.expect(f"add {GAIN} 25", "resp 25")
    for giver, taker in ((15, 14), (25, 24)):
        links.one(port(giver, "out_1"), port(taker, "aux_in_1_1"))
    until(lambda: rack.chain().index(15) < rack.chain().index(14))
    step(rack.chain().index(15) < rack.chain().index(14), f"the side chain's giver runs first: {rack.chain()}")
    play(home, "side-chain", [(14, 24), (15, 25)], [(14, 24)], latencies=False)
    links.drop()
    for host, members in ((rack, (14, 15)), (solo, (24, 25))):
        for n in members:
            host.expect(f"remove {n}", "resp 0")


def test_ahead(rack, server_proc):
    """The client of a chain opens beside the control line, not in it: the line answers while the server does not."""
    def closed():
        return rack.log().count("chain 8: no member left, client second closed")
    rack.expect("chain_ports 8 member second", "resp 0")
    time.sleep(0.5)     # the last links are read, nothing else asks the server
    server_proc.send_signal(signal.SIGSTOP)
    try:
        begun = time.monotonic()
        answer = rack.say("chain_expect 20 8")
        took = time.monotonic() - begun
    finally:
        cont = threading.Timer(1.0, server_proc.send_signal, (signal.SIGCONT,))
        cont.start()
    step(answer == "resp 0" and took < 0.5, f"chain_expect answers while the client's open waits for the server: {answer}, {took * 1000:.0f} ms")
    rack.expect(f"add {PASS} 20", "resp 20")
    cont.join()
    step("second:effect_20:in_1" in ports(), "the add takes the client that was opening")
    test_said_again(rack, server_proc)
    rack.expect("remove 20", "resp 0")
    step(closed() == 1, "and it is closed after its last member")
    rack.expect("chain_expect 20 8", "resp 0")
    rack.expect("chain_expect 20 7", "resp 0")
    step(closed() == 2 and not any(p.startswith("second:") for p in ports()), "one that was opening for an add that never came is closed")


def test_said_again(rack, server_proc):
    """chain_ports while a chain's client opens: the declaration that stands is answered at once, any other waits for the
    client, and the add takes the client the one before it left alone.
    PRE: the host has a client the server answers; no other line runs. Ensures no chain but the caller's has a client."""
    for line, waits in (("chain_ports 18 member again", False), ("chain_ports 18 member changed", True), ("chain_ports 19 member more", True)):
        rack.expect("chain_ports 18 member again", "resp 0")
        time.sleep(0.5)
        server_proc.send_signal(signal.SIGSTOP)
        cont = threading.Timer(1.0, server_proc.send_signal, (signal.SIGCONT,))
        cont.start()
        rack.expect("chain_expect 28 18", "resp 0")
        begun = time.monotonic()
        answer = rack.say(line)
        took = time.monotonic() - begun
        step(answer == "resp 0" and (took > 0.5) == waits,
             f"{line} {'waits for' if waits else 'does not wait for'} the client that opens: {answer}, {took * 1000:.0f} ms")
        rack.expect(f"add {PASS} 28", "resp 28")
        cont.join()
        name = "changed" if "changed" in line else "again"
        step(f"{name}:effect_28:in_1" in ports(), f"and the add after {line} has its ports on {name}")
        rack.expect("remove 28", "resp 0")


def test_refused(rack):
    """An add refused before it begins closes the client its chain_expect opened, as one refused later does."""
    rack.expect("chain_ports 9 member third", "resp 0")
    for n, (member, uri, why) in enumerate(((20, "clap:nowhere", "a word that is no plugin"), (11, PASS, "a number that is taken"))):
        rack.expect(f"chain_expect {member} 9", "resp 0")
        answer = rack.say(f"add {uri} {member}")
        step(answer.startswith("resp -"), f"{why} is refused: {answer}")
        step(rack.log().count("chain 9: no member left, client third closed") == n + 1 and not any(p.startswith("third:") for p in ports()),
             f"and leaves no client open: {why}")


def test_notes(rack):
    """Each instrument hears its own note port and no other's."""
    for n in (16, 17):
        rack.expect(f"chain_expect {n} 7", "resp 0")
        rack.expect(f"add {SYNTH} {n}", f"resp {n}")
    here = [p for p in ports() if p.startswith("rack:effect_1")]
    note = [p for p in here if p.startswith("rack:effect_16:") and "midi" in p]
    step(len(note) == 1, f"an instrument has one note port of its own: {note}")
    if not note:
        return
    for listen, heard in ((16, True), (17, False)):
        rc, said = run(HERE / "jack_synth_probe", note[0], port(listen, "out_1"))
        level = [float(w) for w in said.split()[:3]] or [0, 0, 0]
        step(rc == 0 and level[0] < 1e-6 and (level[1] > 1e-3) == heard, f"a note into effect_16: effect_{listen} plays {level[1]}")
    for n in (16, 17):
        rack.expect(f"remove {n}", "resp 0")


def test_names(rack, solo):
    """A member's own name, as the add gives it, and the last member's end."""
    for n, want in ((18, "rack:reverb:in_1"), (19, "rack:reverb_19:in_1")):
        rack.expect(f"chain_expect {n} 7", "resp 0")
        rack.expect(f"add {PASS} {n} reverb", f"resp {n}")
        step(want in ports(), f"effect_{n}, added under the name reverb, has the port {want}")
    for n in (18, 19, 11, 12, 13):
        rack.expect(f"remove {n}", "resp 0")
    step(not any(p.startswith("rack:") for p in ports()), "the last member gone, its ports are gone")
    solo.expect(f"add {PASS} 90 rack", "resp 90")
    step("rack:in_1" in ports(), "the last member gone, the client is gone: another host gets its name")
    solo.expect("remove 90", "resp 0")
    rack.expect("chain_expect 10 7", "resp 0")
    rack.expect(f"add {COMP} 10", "resp 10")
    step("rack:effect_10:in_1" in ports(), "and is there again for the next one")
    rack.expect("remove -1", "resp 0")


def resize(frames):
    """The server's buffer size, changed as a user changes it."""
    if SERVER == "jackd":
        run("jack_bufsize", str(frames))
    else:
        run("pw-metadata", "-n", "settings", "0", "clock.force-quantum", str(frames))


def test_leave(rack, home, rounds=20):
    """Linked members leave while the buffer size changes, over and over: every port is seen again by itself each time.
    On PipeWire no port is gone before its links are: the server would log the error, and may leave the client's node
    suspended for it, its ports seen by no other client."""
    links = Links()
    rack.expect("chain_ports 7 member rack", "resp 0")
    names = {n: (COMP, PASS, GAIN, PASS)[n - 10] for n in range(10, 14)}
    def add(n):
        rack.say(f"chain_expect {n} 7")
        return rack.say(f"add {names[n]} {n}") == f"resp {n}"
    refusals = lambda: (home / "server.log").read_bytes().count(b"client_node_resource_error")
    before, left = refusals(), []
    made = [add(n) for n in names]
    unseen = longest = 0
    for turn in range(rounds):
        order = [10, 11, 12, 13] if turn % 2 else [13, 11, 12, 10]
        links.series(*order)
        resize(128 if turn % 2 else 512)
        since = time.monotonic()
        rack.say("remove 12")
        left.append(1000 * (time.monotonic() - since))
        made.append(add(12))
        if not made[-1]:
            step(False, f"round {turn}: the add of 12")
            break
        since = time.monotonic()
        if until(lambda: {port(n, "in_1") for n in order} <= set(ports()), 3):
            longest = max(longest, time.monotonic() - since)
        else:
            unseen += 1
            resize(256)  # a change starts the node again, so that each round counts for itself
            time.sleep(0.5)
        links.drop()
    errors = refusals() - before
    step(all(made) and rack.proc.poll() is None and sorted(rack.chain()) == [10, 11, 12, 13],
         f"{rounds} rounds: every member there, {rack.chain()}")
    step(not unseen and not errors, f"{rounds} rounds of linked ports leaving while the buffer size changes: "
         f"{unseen} left unseen, {errors} errors of the server for a port gone before its links, seen after {1000 * longest:.0f} ms at most; "
         f"a removal {sorted(left)[len(left) // 2]:.1f} ms, {max(left):.1f} at most")
    resize(256)
    rack.expect("remove -1", "resp 0")


def test_scene(home):
    """What a scene's load asks of JACK. A chain's client runs from its first member's ports on, so that none of them is
    asked of a client the server already runs, which answers a cycle late. The latencies are asked for once, after the last
    of the scene's commands and for all its chains, and not while they come: JACK holds the one who asks."""
    told = home / "asked.log"
    host = Host("scene", 5605, home, LD_PRELOAD=str(HERE / "jack_xrun_shim.so"), JACK_XRUN_SHIM_LOG=str(told))
    asked = lambda: [line.split() for line in told.read_text().splitlines()]
    try:
        for chain in (1, 2, 3):
            host.expect(f"chain_ports {chain} member scene-{chain}", "resp 0")
        told.write_text("")
        for n in range(6):
            chain = 1 + n % 3
            if host.say(f"chain_expect {n} {chain}") != "resp 0" or host.say(f"add {PASS} {n}") != f"resp {n}":
                step(False, f"scene: member {n} added to chain {chain}")
        for n in range(3):
            host.say(f"connect effect_{n}:out_1 effect_{n + 3}:in_1")
        during = asked()
        starts = [i for i, (what, _) in enumerate(during) if what == "activate"]
        early = [i for i in starts if ["port", during[i][1]] not in during[:i]]
        step(len(starts) == 3 and not early, f"scene: 3 chains' clients start with their first member's ports on them, {len(early)} before")
        held = sum(what == "latencies" for what, _ in during)
        until(lambda: sum(what == "latencies" for what, _ in asked()) > held)
        time.sleep(0.5)
        total = sum(what == "latencies" for what, _ in asked())
        step(held <= 1 and total - held == 1, f"scene: the latencies asked for {held} times while 15 commands came, {total - held} after them")
    finally:
        host.say("quit")
        try:
            host.proc.wait(20)
        except subprocess.TimeoutExpired:
            host.proc.kill()


def ended(proc):
    """The server gone with no word to its clients, and the time a host takes to hear of it."""
    proc.kill()
    proc.wait()
    time.sleep(0.5)


def lives(host, what):
    """Whether the host still answers, said as an arm: a server that ends takes no host along."""
    answer = host.say("cpu_load")
    step(host.proc.poll() is None and answer.startswith("resp 0"), f"{what}: {answer or 'no answer'}, {host.proc.poll()}")


def blocks(host, number):
    """Whether the host's main thread, which runs the commands, blocks the signal."""
    mask = re.search(r"SigBlk:\s*(\w+)", Path(f"/proc/{host.proc.pid}/status").read_text()).group(1)
    return bool(int(mask, 16) >> (number - 1) & 1)


def test_server_ends(home, proc):
    """The server ends at each point of a chain's client's opening beside the control line: before it, in it, after it.
    PRE: no other host uses the server. Ensures the one that runs at the end is returned."""
    # a host that waits 200 ms for its first command opens a client of its own, and that blocks the signal too
    for _ in range(10):
        first = Host("first", 5605, home)
        first.expect("chain_ports 3 member first", "resp 0")
        before = blocks(first, signal.SIGPIPE)
        first.expect("chain_expect 20 3", "resp 0")
        after = blocks(first, signal.SIGPIPE)
        if not before:
            break
        stop(first)
    step(not before and after, "SIGPIPE is blocked on the control thread while the chain's client opens")
    first.expect(f"add {PASS} 20", "resp 20")
    step("a client of its own while it waits" not in first.log(), "the chain's client is the host's first")
    ended(proc)
    first.say("connect system:capture_1 first:none")
    lives(first, "a server that ended does not end the host whose first client the chain's was")
    stop(first)
    proc = server(home)
    old = Host("old", 5607, home, LV2_PATH=str(HERE.parent / "build" / "lv2"))
    old.expect("chain_ports 3 member old", "resp 0")
    old.expect(f"add {PASS} 21", "resp 21")
    ended(proc)
    proc = server(home)
    proc.send_signal(signal.SIGSTOP)
    cont = threading.Timer(1.0, proc.send_signal, (signal.SIGCONT,))
    cont.start()
    old.expect("chain_expect 20 3", "resp 0")
    old.expect(f"add {FIXTURE} 20", "resp 20")
    cont.join()
    lives(old, "nor one whose clients of the ended server are there while the chain's opens in the next")
    ended(proc)
    proc = server(home)
    proc.send_signal(signal.SIGSTOP)
    cont = threading.Timer(1.0, proc.send_signal, (signal.SIGCONT,))
    cont.start()
    old.expect("chain_ports 4 member older", "resp 0")
    old.expect("chain_expect 22 4", "resp 0")
    answer = old.say("connect system:capture_1 old:none")
    step(answer.startswith("resp -") and not cont.is_alive(), f"a command that uses a client waits for the one that opens: {answer}")
    cont.join()
    lives(old, "nor one asked for a link then")
    stop(old)
    kept = Host("kept", 5609, home)
    step(until(lambda: "a client of its own while it waits" in kept.log()), "a host kept waiting has a client")
    kept.expect("chain_ports 3 member kept", "resp 0")
    kill = threading.Timer(0.2, proc.kill)
    kill.start()
    kept.expect("chain_expect 20 3", "resp 0")
    kill.join()
    proc.wait()
    time.sleep(1.0)
    proc = server(home)
    # the client opened in the ended server: PipeWire's libjack refuses to activate it, and the next add opens another
    if kept.say(f"add {PASS} 20") != "resp 20":
        kept.expect("chain_expect 20 3", "resp 0")
        kept.expect(f"add {PASS} 20", "resp 20")
    lives(kept, "nor one whose kept client's server ended while the chain's client opened")
    stop(kept)
    return proc


def stop(host):
    """The host ended, by quit or by force."""
    if host.proc.poll() is None:
        host.say("quit")
    try:
        host.proc.wait(10)
    except subprocess.TimeoutExpired:
        host.proc.kill()


def server(home):
    """A private server of the kind asked. Ensures it answers; raises SystemExit with its log otherwise."""
    log = open(home / "server.log", "wb")
    if SERVER == "jackd":
        os.environ["JACK_DEFAULT_SERVER"] = f"member-ports-{os.getpid()}"
        proc = subprocess.Popen(["jackd", "-r", "-S", "-d", "dummy", "-r", "48000", "-p", "256"], stdout=log, stderr=log)
    else:
        os.environ.update(XDG_RUNTIME_DIR=str(home), PIPEWIRE_RUNTIME_DIR=str(home))
        os.environ.pop("DBUS_SESSION_BUS_ADDRESS", None)
        proc = subprocess.Popen(["pipewire"], stdout=log, stderr=log)
        until(lambda: (home / "pipewire-0").exists())
    if not until(lambda: run("jack_lsp", seconds=5)[0] == 0, 15):
        proc.kill()
        print((home / "server.log").read_text(errors="replace"))
        raise SystemExit(f"FAIL no private {SERVER}")
    return proc


def main():
    """The arms on the server asked. Exit 0 when every one held."""
    lib = re.search(r"libjack\.so\.0 => (\S+)", run("ldd", HOST)[1])
    lib = os.path.realpath(lib.group(1)) if lib else "none"
    pipewire = b"libpipewire" in Path(lib).read_bytes() if lib != "none" else False
    if pipewire != (SERVER == "pipewire"):
        print(f"NOT RUN: the host loads {lib}, which is not {SERVER}'s")
        return 2
    if "MEMBER_PORTS_INSIDE" not in os.environ:
        os.environ["MEMBER_PORTS_INSIDE"] = "1"
        os.execvp("unshare", ["unshare", "--user", "--map-root-user", "--net", "--mount", sys.executable, "-I", __file__])
    run("ip", "link", "set", "lo", "up")
    if SERVER == "jackd":    # its servers share one registry in /dev/shm: a run beside this one would disturb it
        code, said = run("mount", "-t", "tmpfs", "tmpfs", "/dev/shm")
        if code:
            raise SystemExit(f"FAIL no /dev/shm of its own: {said}")
    home = Path(tempfile.mkdtemp(prefix="omx-member-ports."))
    procs = []
    try:
        procs.append(server(home))
        os.environ["FAKE_LOG"] = str(home / "fake.log")
        step(True, f"a private {SERVER}")
        rack = Host("rack", 5601, home)
        procs.append(rack.proc)
        if STRESS:
            test_leave(rack, home, STRESS)
        else:
            solo = Host("solo", 5603, home)
            procs.append(solo.proc)
            test_word(rack, solo)
            test_burst(rack)
            test_restless(rack, solo)
            test_sound(rack, solo, home)
            test_figures(rack, solo)
            test_layout(rack, solo, home)
            test_side(rack, solo, home)
            test_ahead(rack, procs[0])
            test_refused(rack)
            test_notes(rack)
            test_names(rack, solo)
            test_leave(rack, home)
            test_scene(home)
            ran = (home / "fake.log").read_text().splitlines()
            name = "org.omx-clap-host.test.passthrough process"
            step(name in ran and name + " off the audio role" not in ran, f"pass ran on the audio role: {ran.count(name + ' off the audio role')} instances off it")
        rack.say("quit")
        try:
            rack.proc.wait(20)
        except subprocess.TimeoutExpired:
            pass
        step(rack.proc.poll() == 0, f"the host ends by quit, {rack.proc.poll()}")
        if not STRESS:
            stop(solo)
            procs[0] = test_server_ends(home, procs[0])
        broken = [line for line in rack.log().splitlines() if re.search(r"contract|precondition|postcondition|Assert", line)]
        step(not broken, "the host said nothing of a broken contract" + "".join(broken[:3]))
        if failures and not STRESS:
            print(rack.log()[-6000:])
    finally:
        for proc in reversed(procs):
            if proc.poll() is None:
                proc.send_signal(signal.SIGTERM)
                try:
                    proc.wait(5)
                except subprocess.TimeoutExpired:
                    proc.kill()
        shutil.rmtree(home, ignore_errors=True)
    print(f"member_ports_e2e ({SERVER}): " + ("PASS" if not failures else f"{failures} failed"))
    return failures != 0


if __name__ == "__main__":
    sys.exit(main())
