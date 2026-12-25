#!/usr/bin/env python3
# SPDX-License-Identifier: GPL-3.0-or-later
# Copyright (C) 2026 Pau Aliagas <linuxnow@gmail.com>
#
# CHANGELOG.md's "# Unreleased" section holds what the NEXT release brings; the release moves its lines into
# debian/changelog and the spec's %changelog. A line whose commit a release tag already contains is a line that
# release shipped and its notes left out: 0.40.0 .. 0.42.2 were tagged over 43 such lines (#351's sampler load,
# lv2:sampleRate in Hz, hosting.features.missing naming the features ...), and the published notes omitted them.
# Refused, line by line, each named with the commit that wrote it and the tag that contains it. A line is the
# commit git blame gives it; a line not committed yet is no release's.
#
# The tag is the newest v<version> tag reachable from HEAD, or --tag <ref>: a release passes the commit it is about
# to tag, so Unreleased must be empty there. No tag to read (a shallow clone without tags) or a --tag that does not
# resolve is refused by name, never a pass.
#
#   unreleased_check.py [--tag REF] [TREE]   0 no shipped line, 1 a shipped line found, 2 cannot check (named)
#   unreleased_check.py --self-test          a scratch repository: each arm red or green as it must be
import os
import re
import shutil
import subprocess
import sys
import tempfile

HEADING = "# Unreleased"
ZERO = "0" * 40


def git(tree, *args, check=True):
    r = subprocess.run(["git", "-C", tree, *args], capture_output=True, text=True)
    if check and r.returncode != 0:
        raise RuntimeError("git %s: %s" % (" ".join(args), r.stderr.strip()))
    return r


def unreleased_lines(path):
    """(line number, text) of every non-blank line under the Unreleased heading, the intro sentence aside"""
    lines = open(path, encoding="utf-8").read().split("\n")
    if HEADING not in lines:
        return None
    out = []
    for n, text in enumerate(lines[lines.index(HEADING) + 1:], lines.index(HEADING) + 2):
        if text.startswith("# "):
            break
        if text.strip() and not text.startswith("Lines for the next release"):
            out.append((n, text))
    return out


def check(tree, tag=None):
    """(code, messages)"""
    path = os.path.join(tree, "CHANGELOG.md")
    if not os.path.exists(path):
        return 2, ["UNCHECKED CHANGELOG.md: no such file in %s" % tree]
    lines = unreleased_lines(path)
    if lines is None:
        return 2, ["UNCHECKED CHANGELOG.md: no '%s' heading" % HEADING]
    if tag is None:
        r = git(tree, "describe", "--tags", "--abbrev=0", "--match", "v[0-9]*", "HEAD", check=False)
        if r.returncode != 0 or not r.stdout.strip():
            return 2, ["UNCHECKED no v<version> tag reachable from HEAD (a shallow clone? fetch the tags, or pass --tag)"]
        tag = r.stdout.strip()
    r = git(tree, "rev-parse", "-q", "--verify", tag + "^{commit}", check=False)
    if r.returncode != 0 or not r.stdout.strip():
        return 2, ["UNCHECKED --tag %s does not resolve to a commit" % tag]
    tagged = r.stdout.strip()
    if not lines:
        return 0, ["ok   CHANGELOG.md: Unreleased holds no line %s already contains" % tag]
    blame = git(tree, "blame", "--porcelain", "--", "CHANGELOG.md").stdout.split("\n")
    by_line = {}
    for row in blame:
        m = re.match(r"^([0-9a-f]{40}) \d+ (\d+)", row)
        if m:
            by_line[int(m.group(2))] = m.group(1)
    shipped = []
    for n, text in lines:
        commit = by_line.get(n, ZERO)
        if commit == ZERO:
            continue
        if git(tree, "merge-base", "--is-ancestor", commit, tagged, check=False).returncode == 0:  # SHIPPED-TEST
            shipped.append("FAIL CHANGELOG.md:%d: written by %s, which %s already contains: %s" % (
                n, commit[:8], tag, text.strip()[:100]))
    if shipped:
        return 1, shipped + ["FAIL %d Unreleased line(s) shipped in %s: move each into that release's debian/changelog "
                             "and spec %%changelog entry" % (len(shipped), tag)]
    return 0, ["ok   CHANGELOG.md: %d Unreleased line(s), none in %s" % (len(lines), tag)]


def self_test():
    d = tempfile.mkdtemp(prefix="unreleased-check-")
    fails = []

    def arm(name, want, tag=None):
        code, msgs = check(d, tag)
        ok = code == want
        print("%s %s: exit %d, want %d%s" % ("ok  " if ok else "FAIL", name, code, want,
                                             "" if ok else " (" + "; ".join(msgs) + ")"))
        if not ok:
            fails.append(name)

    def commit(text, msg):
        with open(os.path.join(d, "CHANGELOG.md"), "w", encoding="utf-8") as f:
            f.write(text)
        git(d, "add", "CHANGELOG.md")
        git(d, "-c", "user.name=t", "-c", "user.email=t@t", "-c", "commit.gpgsign=false",
            "commit", "-q", "--no-verify", "-m", msg)

    head = HEADING + "\n\nLines for the next release; the release moves them.\n"
    try:
        git(d, "init", "-q")
        commit(head + "\n- one, before the tag\n  its second line\n", "one")
        arm("no tag reachable is UNCHECKED", 2)
        arm("an unresolvable --tag is UNCHECKED", 2, tag="v9.9.9")
        arm("the release commit itself (--tag HEAD) with a line in Unreleased", 1, tag="HEAD")
        git(d, "-c", "tag.gpgSign=false", "tag", "v0.1.0")
        arm("a line the newest tag contains", 1)
        commit(head + "\n- two, after the tag\n", "two: one moved, two added")
        arm("a line written after the newest tag", 0)
        with open(os.path.join(d, "CHANGELOG.md"), "a", encoding="utf-8") as f:
            f.write("- three, not committed yet\n")
        arm("a line not committed yet", 0)
        commit(head + "\n- two, after the tag\n- one, before the tag\n  its second line\n", "one back")
        arm("a line written again after the tag is the later commit's", 0)
        commit(head, "emptied")
        git(d, "-c", "tag.gpgSign=false", "tag", "v0.2.0")
        arm("an empty Unreleased at the tag", 0)
        commit("# Changes\n", "no heading")
        arm("no Unreleased heading is UNCHECKED", 2)
    finally:
        shutil.rmtree(d)
    if fails:
        print("FAIL unreleased_check self-test: %d arm(s) red" % len(fails))
        return 1
    print("ok   unreleased_check self-test: every arm as it must be")
    return 0


def main(argv):
    if argv[1:] == ["--self-test"]:
        return self_test()
    tag, rest = None, argv[1:]
    if rest[:1] == ["--tag"]:
        if len(rest) < 2:
            print("usage: unreleased_check.py [--tag REF] [TREE] | --self-test", file=sys.stderr)
            return 2
        tag, rest = rest[1], rest[2:]
    code, msgs = check(rest[0] if rest else ".", tag)
    print("\n".join(msgs))
    return code


if __name__ == "__main__":
    sys.exit(main(sys.argv))
