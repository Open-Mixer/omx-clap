#!/usr/bin/env python3
# SPDX-License-Identifier: GPL-3.0-or-later
# Copyright (C) 2026 Pau Aliagas <linuxnow@gmail.com>
"""tools/check-ownership.py: what this package declares, held to ownership/owned.txt and to every other owner's domains.

omx-contract's ownership gate (its tools/check-ownership.mjs) holds omx-contract's own data; this is the same gate for
the definitions omx-clap installs (W8): an owner's data comes from its owner, once. Each is a finding,
named:
  - an item of contract.d/ (every domain document, its components.schemas) or of data/ (each top-level item beside
    $schema and render) that ownership/owned.txt does not list: a new vocabulary is listed where its owner keeps it;
  - a name ownership/owned.txt lists that the tree no longer declares;
  - a domain document whose info.x-owner is not omx-clap;
  - an item another owner's installed domain declares too (the contract directories of OMX_CONTRACT_PATH, else
    /usr/share/omx-contract/contract.d; omx-clap's own installed copies are not another owner): one home per name.

  check-ownership.py [--root <tree>]       exit 1 naming each finding
  check-ownership.py --update              rewrite ownership/owned.txt from the tree (the diff is the review)
  check-ownership.py --self-test           an unlisted item, a stale name, another owner and a twin each red
"""
import json
import os
import shutil
import sys
import tempfile

HERE = os.path.dirname(os.path.dirname(os.path.abspath(__file__)))
OWNER = "omx-clap"
LIST = os.path.join("ownership", "owned.txt")
HEADER = "# every item omx-clap declares, one name a line (tools/check-ownership.py; --update rewrites it)\n"


def documents(root):
    """The domain documents of the tree: (relative path, parsed) for each contract.d JSON with components.

    PRE: root is a directory.
    POST: a sorted list."""
    assert os.path.isdir(root), "PRE: root is a directory"
    out = []
    for base, _dirs, files in os.walk(os.path.join(root, "contract.d")):
        for f in files:
            if f.endswith(".json"):
                p = os.path.join(base, f)
                d = json.load(open(p, encoding="utf-8"))
                if isinstance(d, dict) and "components" in d:
                    out.append((os.path.relpath(p, root), d))
    out.sort(key=lambda x: x[0])
    assert all(rel.startswith("contract.d") for rel, _ in out), "POST: documents of contract.d only"
    return out


def declared(root):
    """Every item name of the tree, to the file that declares it.

    PRE: root is a directory.
    POST: a dict name -> relative file."""
    assert os.path.isdir(root), "PRE: root is a directory"
    out = {}
    for rel, d in documents(root):
        for name in d["components"].get("schemas", {}):
            out.setdefault(name, rel)
    data = os.path.join(root, "data")
    for f in sorted(os.listdir(data)) if os.path.isdir(data) else []:
        if f.endswith(".json"):
            d = json.load(open(os.path.join(data, f), encoding="utf-8"))
            for name in d if isinstance(d, dict) else []:
                if name not in ("$schema", "render") and not name.startswith("x-"):
                    out.setdefault(name, os.path.join("data", f))
    assert all(isinstance(k, str) for k in out), "POST: names to files"
    return out


def others(env):
    """The item names other owners' installed domains declare, to their file.

    PRE: env is a mapping of environment variables.
    POST: a dict name -> path (omx-clap's own installed documents left out; an unreadable file is skipped)."""
    assert hasattr(env, "get"), "PRE: env is a mapping"
    dirs = [d for d in (env.get("OMX_CONTRACT_PATH") or "").split(":") if d] or ["/usr/share/omx-contract/contract.d"]
    out = {}
    for top in dirs:
        for base, _dirs, files in os.walk(top):
            for f in files:
                if not f.endswith(".json"):
                    continue
                p = os.path.join(base, f)
                try:
                    d = json.load(open(p, encoding="utf-8"))
                except (OSError, ValueError):
                    continue
                if not isinstance(d, dict) or "components" not in d or d.get("info", {}).get("x-owner") == OWNER:
                    continue
                for name in d["components"].get("schemas", {}):
                    out.setdefault(name, p)
    assert all(isinstance(k, str) for k in out), "POST: names to paths"
    return out


def listed(root, problems):
    """The names ownership/owned.txt lists; a repeat is a finding.

    PRE: problems is a list.
    POST: a set."""
    assert isinstance(problems, list), "PRE: problems is a list"
    path = os.path.join(root, LIST)
    if not os.path.isfile(path):
        problems.append("%s is missing: run tools/check-ownership.py --update" % LIST)
        return set()
    seen = set()
    for raw in open(path, encoding="utf-8"):
        line = raw.strip()
        if not line or line.startswith("#"):
            continue
        if line in seen:
            problems.append("%s: %s is listed twice" % (LIST, line))
        seen.add(line)
    assert isinstance(seen, set), "POST: a set of names"
    return seen


def findings(root, env):
    """Every finding of the tree at `root`.

    PRE: root is a directory, env a mapping.
    POST: a list of sentences, [] when clean."""
    assert os.path.isdir(root) and hasattr(env, "get"), "PRE: root is a directory, env a mapping"
    problems = []
    decl = declared(root)
    owned = listed(root, problems)
    for name, rel in sorted(decl.items()):
        if name not in owned:
            problems.append("%s (%s) is not on %s: list it there, the one place omx-clap keeps what it owns" % (name, rel, LIST))
    for name in sorted(owned - set(decl)):
        problems.append("%s lists %s, which the tree no longer declares" % (LIST, name))
    for rel, d in documents(root):
        if d.get("info", {}).get("x-owner") != OWNER:
            problems.append("%s: info.x-owner is %r, not %s" % (rel, d.get("info", {}).get("x-owner"), OWNER))
    theirs = others(env)
    for name, rel in sorted(decl.items()):
        if name in theirs:
            problems.append("%s (%s) is declared by another owner too, in %s: one home per name" % (name, rel, theirs[name]))
    assert all(isinstance(p, str) for p in problems), "POST: a list of sentences"
    return problems


def self_test():
    """Each rule planted in a copy of the tree, and red.

    PRE: the tree is clean against an empty set of other owners.
    POST: 0 when every arm is red and the copy green before them, 1 otherwise; the scratch copy removed."""
    assert os.path.isdir(os.path.join(HERE, "contract.d")), "PRE: the tree holds contract.d"
    with tempfile.TemporaryDirectory() as t:
        copy = os.path.join(t, "tree")
        for part in ("contract.d", "data", "ownership"):
            shutil.copytree(os.path.join(HERE, part), os.path.join(copy, part))
        empty = {"OMX_CONTRACT_PATH": os.path.join(t, "none")}
        if findings(copy, empty):
            print("self-test FAIL: the copy is not clean: %s" % findings(copy, empty))
            return 1
        doc = os.path.join(copy, "contract.d", "omx-clap", "omx-clap.json")
        text = open(doc).read()
        arms = []
        d = json.loads(text)
        d["components"]["schemas"]["OMX_CLAP_PLANTED"] = {"description": "planted", "x-since": "0.2.0", "x-kind": "sheet", "x-value": {"a": 1}}
        open(doc, "w").write(json.dumps(d))
        arms.append(("an unlisted item", findings(copy, empty)))
        open(doc, "w").write(text)
        lst = os.path.join(copy, LIST)
        names = open(lst).read()
        open(lst, "a").write("OMX_CLAP_GONE\n")
        arms.append(("a stale name", findings(copy, empty)))
        open(lst, "w").write(names)
        d = json.loads(text)
        d["info"]["x-owner"] = "omx-contract"
        open(doc, "w").write(json.dumps(d))
        arms.append(("another owner", findings(copy, empty)))
        open(doc, "w").write(text)
        twin = os.path.join(t, "installed", "other")
        os.makedirs(twin)
        json.dump({"info": {"x-owner": "plugin-qualification"}, "components": {"schemas": {"OMX_CLAP_HOST_EXTENSIONS": {}}}}, open(os.path.join(twin, "other.json"), "w"))
        arms.append(("a twin in another owner's domain", findings(copy, {"OMX_CONTRACT_PATH": os.path.join(t, "installed")})))
        for what, got in arms:
            if not got:
                print("self-test FAIL: %s stayed green" % what)
                return 1
        if findings(copy, empty):
            print("self-test FAIL: the copy is not clean again once the arms are undone")
            return 1
    print("self-test ok: an unlisted item, a stale name, another owner and a twin are each red")
    assert not os.path.exists(t), "POST: the scratch copy is gone"
    return 0


def main(argv):
    """Check, update or self-test.

    PRE: argv is the command line without the program name.
    POST: 0 clean or written, 1 a finding, 2 usage."""
    assert isinstance(argv, list), "PRE: argv is a list"
    if argv[:1] == ["--self-test"]:
        return self_test()
    if argv[:1] == ["--update"]:
        open(os.path.join(HERE, LIST), "w").write(HEADER + "".join("%s\n" % n for n in sorted(declared(HERE))))
        return 0
    root = HERE
    if argv[:1] == ["--root"] and len(argv) == 2:
        root = argv[1]
    elif argv:
        print(__doc__)
        return 2
    problems = findings(root, os.environ)
    for p in problems:
        print("check-ownership: " + p)
    if not problems:
        print("check-ownership: %d items, each listed and declared once, by omx-clap" % len(declared(root)))
    status = 1 if problems else 0
    assert status in (0, 1), "POST: 0 clean or 1 a finding"
    return status


if __name__ == "__main__":
    sys.exit(main(sys.argv[1:]))
