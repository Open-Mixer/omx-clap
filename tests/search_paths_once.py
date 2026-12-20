#!/usr/bin/env python3
# SPDX-License-Identifier: GPL-3.0-or-later
# Copyright (C) 2026 Pau Aliagas <linuxnow@gmail.com>
"""tests/search_paths_once.py: omx-clap-core keeps no list of the default plugin search paths (CSD-02).

The lists are plugin-hostd-protocol's, declared once in its domain search-paths and written to plugin-hostd-protocol/search_paths.h;
src/scan.c reads PHD_DEFAULT_CLAP_PATH. This holds that no source, document or man page of this tree holds two folders of
a list (a list written again, whatever its spelling), that the scan includes the header, and that the ratchet can fail:
--self-test plants a list in a copy of the tree and expects red, then green once removed.

  search_paths_once.py <protocol include dir> [<tree>]   exit 1, naming the file
  search_paths_once.py --self-test <protocol include dir>
"""
import os
import re
import shutil
import sys
import tempfile

HERE = os.path.dirname(os.path.dirname(os.path.abspath(__file__)))
WALK = ("src", "lv2", "docs", "doc", "tools", "include")
EXT = (".c", ".h", ".md", ".1", ".py", ".sh", ".mjs", ".js", ".ts")


def declared(include):
    text = open(os.path.join(include, "plugin-hostd-protocol", "search_paths.h")).read()
    out = {}
    for kind in ("LV2", "CLAP"):
        m = re.search(r"#define PHD_DEFAULT_%s_PATH((?:\s*\\?\s*\"[^\"]*\")+)" % kind, text)
        if not m:
            sys.exit("search_paths_once: %s declares no PHD_DEFAULT_%s_PATH" % (include, kind))
        out[kind] = [f for f in "".join(re.findall(r'"([^"]*)"', m.group(1))).split(":") if not f.startswith("~")]
    return out


def second_lists(tree, lists):
    bad = []
    for top in WALK:
        for root, _dirs, files in os.walk(os.path.join(tree, top)):
            for name in files:
                if not name.endswith(EXT):
                    continue
                path = os.path.join(root, name)
                try:
                    text = open(path, encoding="utf-8").read()
                except (OSError, UnicodeDecodeError):
                    continue
                for kind, folders in lists.items():
                    if len([f for f in folders if f in text]) >= 2:
                        bad.append("%s writes a %s search list" % (os.path.relpath(path, tree), kind))
    return bad


def main(argv):
    self_test = argv and argv[0] == "--self-test"
    args = argv[1:] if self_test else argv
    if not args:
        sys.exit(__doc__)
    lists = declared(args[0])
    tree = args[1] if len(args) > 1 else HERE
    if self_test:
        with tempfile.TemporaryDirectory() as t:
            copy = os.path.join(t, "tree")
            os.makedirs(os.path.join(copy, "src"))
            if second_lists(copy, lists):
                print("FAIL self-test: an empty tree is red")
                return 1
            open(os.path.join(copy, "src", "planted.c"), "w").write('static const char *d[] = { "%s", "%s" };\n' % tuple(lists["CLAP"][:2]))
            if not second_lists(copy, lists):
                print("FAIL self-test: a planted second list was not found")
                return 1
            os.remove(os.path.join(copy, "src", "planted.c"))
            if second_lists(copy, lists):
                print("FAIL self-test: green again once the list is removed")
                return 1
        print("ok   search_paths_once self-test: planted list red, removed green")
        return 0
    bad = second_lists(tree, lists)
    if "plugin-hostd-protocol/search_paths.h" not in open(os.path.join(tree, "src", "scan.c")).read():
        bad.append("src/scan.c does not include plugin-hostd-protocol/search_paths.h")
    for b in bad:
        print("FAIL search_paths_once: " + b)
    if not bad:
        print("ok   search_paths_once: no second list in this tree")
    return 1 if bad else 0


if __name__ == "__main__":
    sys.exit(main(sys.argv[1:]))
