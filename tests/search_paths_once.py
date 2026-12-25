#!/usr/bin/env python3
# SPDX-License-Identifier: GPL-3.0-or-later
# Copyright (C) 2026 Pau Aliagas <linuxnow@gmail.com>
"""tests/search_paths_once.py: omx-clap keeps no list of the default plugin search paths (CSD-02, W6).

The lists are plugin-hostd-protocol's, declared once in its domain search-paths and written to
plugin-hostd-protocol/search_paths.h; src/scan.c reads PHD_DEFAULT_CLAP_PATH. The ratchet is the protocol's own,
installed (pkg-config --variable=searchpathsratchet plugin-hostd-protocol, or SEARCH_PATHS_RATCHET): this file was a
second copy of it, walking six directories and leaving the ~ folders out, so the scan's usage line "~/.clap,
/usr/lib/clap" and the Makefile's coverage list passed it. It runs over the whole tree, with the
skips below, each named for its reason, and holds that the scan includes the header.

  search_paths_once.py [<tree>]        exit 1, naming the file
  search_paths_once.py --self-test     the ratchet's own self-test, then a list planted in a copy of src/scan.c is red

Skipped: prose and changelogs (*.md, docs/, debian/changelog, packaging/omx-clap.spec); tests/ (fixtures name folders,
a test plants one); bench/ (the bench's plugin table names the files it measured on a desk, and the Pi chain script
sets Zynthian's own LV2_PATH).
"""
import os
import shutil
import subprocess
import sys
import tempfile

HERE = os.path.dirname(os.path.dirname(os.path.abspath(__file__)))
SKIP = ("/docs/", ".md", "/debian/changelog", "/packaging/omx-clap.spec", "/tests/", "/bench/")


def ratchet():
    """The installed ratchet's path.

    PRE: none.
    POST: an existing file, or SystemExit naming what to install."""
    path = os.environ.get("SEARCH_PATHS_RATCHET") or subprocess.run(
        ["pkg-config", "--variable=searchpathsratchet", "plugin-hostd-protocol"], capture_output=True, text=True).stdout.strip()
    if not path or not os.path.isfile(path):
        sys.exit("FAIL search_paths_once: no search-paths ratchet (%r): install a plugin-hostd-protocol-devel that ships it "
                 "(pc variable searchpathsratchet) or set SEARCH_PATHS_RATCHET" % path)
    return path


def run(tool, tree):
    """The ratchet over `tree` with this tree's skips.

    PRE: tool is the ratchet, tree a directory.
    POST: the completed process."""
    assert os.path.isdir(tree), "PRE: tree is a directory"
    args = [a for s in SKIP for a in ("--skip", s)]
    return subprocess.run([sys.executable, tool] + args + [tree], capture_output=True, text=True)


def self_test(tool):
    """The ratchet's own self-test, then the old usage line planted in a copy of src/scan.c is red.

    PRE: tool is the ratchet.
    POST: 0 when both hold, 1 otherwise."""
    assert os.path.isfile(tool), "PRE: tool is a file"
    own = subprocess.run([sys.executable, tool, "--self-test"], capture_output=True, text=True)
    if own.returncode != 0:
        print("FAIL search_paths_once self-test: the ratchet's own: " + own.stdout + own.stderr)
        return 1
    with tempfile.TemporaryDirectory() as t:
        os.makedirs(os.path.join(t, "src"))
        scan = open(os.path.join(HERE, "src", "scan.c"), encoding="utf-8").read()
        open(os.path.join(t, "src", "scan.c"), "w").write(scan)
        if run(tool, t).returncode != 0:
            print("FAIL search_paths_once self-test: the copy of src/scan.c as it is is red")
            return 1
        planted = scan.replace("SEARCH_PATHS_CLAP)\\n", "SEARCH_PATHS_CLAP: ~/.clap, /usr/lib/clap)\\n", 1)
        if planted == scan:
            print("FAIL search_paths_once self-test: the usage line to plant in is gone from src/scan.c")
            return 1
        open(os.path.join(t, "src", "scan.c"), "w").write(planted)
        r = run(tool, t)
        if r.returncode != 1 or "scan.c writes a clap search path again" not in r.stdout:
            print("FAIL search_paths_once self-test: the old usage line planted in a copy of src/scan.c was not found: " + r.stdout)
            return 1
        shutil.rmtree(os.path.join(t, "src"))
    print("ok   search_paths_once self-test: the ratchet's own, and the old usage line planted in scan.c red")
    return 0


def main(argv):
    """Run the check or its self-test.

    PRE: argv is the command line without the program name.
    POST: 0 green, 1 red (each finding on stdout)."""
    assert isinstance(argv, list), "PRE: argv is a list"
    tool = ratchet()
    if argv[:1] == ["--self-test"]:
        return self_test(tool)
    tree = argv[0] if argv else HERE
    r = run(tool, tree)
    bad = [line for line in r.stdout.splitlines() if "again" in line]
    if r.returncode != 0 and not bad:
        bad.append("the ratchet failed: " + r.stdout + r.stderr)
    if "plugin-hostd-protocol/search_paths.h" not in open(os.path.join(tree, "src", "scan.c"), encoding="utf-8").read():
        bad.append("src/scan.c does not include plugin-hostd-protocol/search_paths.h")
    for b in bad:
        print("FAIL search_paths_once: " + b)
    if not bad:
        print("ok   search_paths_once: no second search list in %s, the scan reads search_paths.h" % tree)
    return 1 if bad else 0


if __name__ == "__main__":
    sys.exit(main(sys.argv[1:]))
