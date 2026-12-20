#!/usr/bin/env python3
# SPDX-License-Identifier: GPL-3.0-or-later
# Copyright (C) 2026 Pau Aliagas <linuxnow@gmail.com>
#
# The org.openmixer.preset file (docs/presets.md) against its schema, the item OMX_CLAP_PRESET_SCHEMA of the domain
# omx-clap/preset (contract.d/omx-clap/preset/preset.json, its x-value; owner ruling 2026-12-18, Open-Mixer/omx-plugins#15:
# it was plugin-hostd's protocol/preset.schema.json, and its test came with it): the files of tests/fixtures/presets hold,
# and each broken copy of them is refused: an unknown format version, a fingerprint of a scheme this version does not
# know, a /2 without its plugin's version or fingerprint, a carries the body does not agree with, an alias longer than
# 12, a /1 with a state body. The domain is owned by omx-clap (info.x-owner) and the item is a sheet whose x-file is
# preset.schema.json, or the read is refused by name.
#
#   python3 tests/preset_format.py [--self-test] [<domain document>]   default: this tree's contract.d/omx-clap/preset/preset.json
# --self-test then loosens the schema three ways (a format version, a fingerprint scheme, a params+state body) and
# requires each loosened run to be red.
import copy, json, os, sys

try:
    import jsonschema
except ImportError:
    sys.exit("check-preset-schema needs python3-jsonschema (dnf install python3-jsonschema, apt install python3-jsonschema)")

ROOT = os.path.dirname(os.path.dirname(os.path.abspath(__file__)))
ARGS = [a for a in sys.argv[1:] if a != "--self-test"]
DOC = os.path.abspath(ARGS[0]) if ARGS else os.path.join(ROOT, "contract.d", "omx-clap", "preset", "preset.json")
FIXTURES = os.path.join(ROOT, "tests", "fixtures", "presets")
ITEM = "OMX_CLAP_PRESET_SCHEMA"

with open(DOC) as f:
    doc = json.load(f)
if doc.get("$id") != "https://openmixer.org/contract/omx-clap/preset" or doc.get("info", {}).get("x-owner") != "omx-clap":
    sys.exit("preset_format: %s is not omx-clap's domain omx-clap/preset ($id, info.x-owner)" % DOC)
item = doc.get("components", {}).get("schemas", {}).get(ITEM)
if not item or item.get("x-kind") != "sheet" or item.get("x-file") != "preset.schema.json" or not isinstance(item.get("x-value"), dict):
    sys.exit("preset_format: %s holds no %s sheet of preset.schema.json" % (DOC, ITEM))
schema = item["x-value"]
jsonschema.Draft202012Validator.check_schema(schema)
validator = jsonschema.Draft202012Validator(schema)
good = {}
for name in sorted(os.listdir(FIXTURES)):
    with open(os.path.join(FIXTURES, name)) as f:
        good[name] = json.load(f)


def broken(name, change):
    doc = copy.deepcopy(good[name])
    change(doc)
    return doc


def drop(key):
    return lambda d: d.pop(key)


REFUSED = [
    ("an unknown format version", "v2-params.json", lambda d: d.update(format="org.openmixer.preset/3")),
    ("no format at all", "v1-params.json", drop("format")),
    ("a fingerprint of an unknown scheme", "v2-params.json",
     lambda d: d["plugin"].update(fingerprint="omx-layout/9:" + "0" * 64)),
    ("a fingerprint that is no sha256", "v2-params.json", lambda d: d["plugin"].update(fingerprint="omx-layout/1:abc")),
    ("a /2 without the plugin's fingerprint", "v2-params.json", lambda d: d["plugin"].pop("fingerprint")),
    ("a /2 without the plugin's version", "v2-params.json", lambda d: d["plugin"].pop("version")),
    ("a /2 without carries", "v2-params.json", drop("carries")),
    ("params+state with the state body dropped", "v2-state.json", drop("state")),
    ("carries params with a state body", "v2-state.json", lambda d: d.update(carries="params")),
    ("carries params with no params", "v2-params.json", drop("params")),
    ("a /1 with a state body", "v1-params.json", lambda d: d.update(state=good["v2-state.json"]["state"])),
    ("an alias of 13 characters", "v2-params.json", lambda d: d.update(alias="A" * 13)),
    ("a value that is a string", "v2-params.json", lambda d: d["params"][0].update(value="-3.25")),
    ("a state of another encoding", "v2-state.json", lambda d: d["state"].update(encoding="hex")),
    ("a state file with a path in its name", "v2-state.json", lambda d: d["state"]["files"][0].update(name="../x")),
    ("a time that is not UTC", "v2-params.json", lambda d: d.update(createdAt="2026-10-22T21:00:00+02:00")),
]

def run(validator, quiet=False):
    """The fixtures held and every broken copy refused under validator; the number of failures.
    PRE: validator is a Draft202012Validator.
    POST: 0 when every fixture holds and every REFUSED case is refused; else the count, each printed unless quiet."""
    assert validator is not None
    failed = 0
    for name, doc in good.items():
        errors = list(validator.iter_errors(doc))
        if errors:
            failed += 1
            quiet or print("FAIL %s is refused: %s" % (name, errors[0].message))
        else:
            quiet or print("ok   %s holds" % name)
    for what, name, change in REFUSED:
        if validator.is_valid(broken(name, change)):
            failed += 1
            quiet or print("FAIL %s is taken" % what)
        else:
            quiet or print("ok   %s is refused" % what)
    if failed < 0:
        raise AssertionError("a negative count")
    return failed


# --self-test: each arm loosens the schema where one REFUSED case lives, and the run must turn red
def loosen_format(sc):
    sc["properties"]["format"] = {"type": "string"}


def loosen_fingerprint(sc):
    sc["$defs"]["fingerprint"]["pattern"] = "^[^:]+:[0-9a-f]{64}$"


def loosen_state(sc):
    for rule in sc["allOf"]:
        if rule.get("then", {}).get("required") == ["params", "state"]:
            rule["then"]["required"] = ["params"]
            return
    raise KeyError("no params+state rule")


ARMS = [("the schema takes a format version it does not know", loosen_format),
        ("the schema takes a fingerprint of any scheme", loosen_fingerprint),
        ("the schema takes params+state with no state body", loosen_state)]

failed = run(validator)
if "--self-test" in sys.argv[1:] or os.environ.get("PRESET_SELF_TEST"):
    for what, loosen in ARMS:
        sc = copy.deepcopy(schema)
        loosen(sc)
        if sc == schema:
            failed += 1
            print("FAIL sabotage %s: the arm changed nothing" % what)
        elif run(jsonschema.Draft202012Validator(sc), quiet=True) == 0:
            failed += 1
            print("FAIL sabotage %s: the run stayed green" % what)
        else:
            print("ok   sabotage %s: red" % what)
sys.exit(1 if failed else 0)
