#!/usr/bin/env python3
# SPDX-License-Identifier: GPL-3.0-or-later
# Copyright (C) 2026 Pau Aliagas <linuxnow@gmail.com>
#
# plugin-hostd builds on this repository, so this repository neither builds nor tests on plugin-hostd. What a pin needs
# is plugin-db's, and the protocol and its client are plugin-hostd-protocol's. The tests behind plugin-hostd's daemon are
# plugin-hostd's, run there against the installed host (a fetch of its tree here made the n20 wave's build order a
# cycle, omx-clap#277). This holds:
#   the spec's BuildRequires and debian/control's Build-Depends name no plugin-hostd package,
#   the Makefile asks pkg-config nothing of plugin-hostd and adds no plugin-hostd checkout's headers to a build,
#   no source includes a header only plugin-hostd installs,
#   no file under .github fetches plugin-hostd's tree or installs a plugin-hostd package,
#   no test or bench script or Makefile line reads plugin-hostd's tests lib or runs its daemon (PLUGIN_HOSTD).
#
#   no_hostd_build_dep.py <tree>       0 when the tree is clean
#   no_hostd_build_dep.py --self-test  every kind of return, planted in a scratch tree, must be found
import glob
import os
import re
import shutil
import sys
import tempfile

# a plugin-hostd package, never plugin-hostd-protocol's
PACKAGE = r"(?<![\w.-])plugin-hostd(?:-devel|-dev|-contract|-tests)?(?![\w.-])"
# what plugin-hostd itself installs; plugin-hostd-protocol/surface.h and the headers beside it are plugin-hostd-protocol's
OWN_HEADERS = r'#\s*include\s*[<"]plugin-hostd/(?:pin|plugin_hostd_vocabulary)\.h[>"]'


def uncommented(text):
    return [line for line in text.splitlines() if not line.lstrip().startswith("#")]


def spec_returns(path):
    found = []
    with open(path, encoding="utf-8") as f:
        for line in f:
            m = re.match(r"\s*BuildRequires:\s*(.*)", line)
            if m and re.search(PACKAGE, re.sub(r"pkgconfig\((.*?)\)", r"\1", m.group(1))):
                found.append(line.strip())
    return found


def control_returns(path):
    with open(path, encoding="utf-8") as f:
        source = f.read().split("\n\n")[0]
    found = []
    for m in re.finditer(r"^Build-Depends[\w-]*:(.*(?:\n[ \t].*)*)", source, re.M):
        found += [d.strip() for d in m.group(1).split(",") if re.search(PACKAGE, d)]
    return found


def makefile_returns(path):
    with open(path, encoding="utf-8") as f:
        lines = uncommented(f.read())
    found = []
    for line in lines:
        if re.search(r"PKG_CONFIG\)[^)]*" + PACKAGE, line) or re.search(r"pkg-config[^)|;]*" + PACKAGE, line):
            found.append(line.strip())
        if re.search(r"-I\s*\$\(PLUGIN_HOSTD_DIR\)", line):
            found.append(line.strip())
    return found


def source_returns(root):
    found = []
    for pattern in ("src/**/*.[ch]", "lv2/**/*.[ch]", "tests/**/*.[ch]", "fuzz/**/*.[ch]"):
        for path in glob.glob(os.path.join(root, pattern), recursive=True):
            with open(path, encoding="utf-8", errors="replace") as f:
                for n, line in enumerate(f, 1):
                    if re.search(OWN_HEADERS, line):
                        found.append("%s:%d: %s" % (os.path.relpath(path, root), n, line.strip()))
    return found


# a fetch of Open-Mixer/plugin-hostd's tree (never plugin-hostd-protocol's or plugin-hostd-full's), or an install of a
# plugin-hostd package
FETCH = r"github\.com[/:]Open-Mixer/plugin-hostd(?![\w-])|PLUGIN_HOSTD_(?:BRANCH|REF)\b"
INSTALL = r"\b(?:dnf|apt-get|apt|yum)\b[^\n#]*\binstall\b[^\n#]*" + PACKAGE
# plugin-hostd's tests lib, read by a test, a bench or the Makefile; its daemon, run by a test or the Makefile (a bench
# on a desk may compare the installed plugin-hostd with the other hosts, as it does mod-host and jalv: a measurement of a
# peer, never a test of this tree, and no CI job runs it)
TESTS_LIB = r"PLUGIN_HOSTD_TESTS_LIB|plugin-hostd/tests/lib|PLUGIN_HOSTD_DIR"
DAEMON = r"\bPLUGIN_HOSTD\b(?!_)"
# the guards that name those patterns to find them
GUARDS = ("tests/protocol_client_check.sh",)


def github_returns(root):
    found = []
    for path in sorted(glob.glob(os.path.join(root, ".github", "**", "*"), recursive=True)):
        if not os.path.isfile(path):
            continue
        with open(path, encoding="utf-8", errors="replace") as f:
            for n, line in enumerate(f, 1):
                code = "" if line.lstrip().startswith("#") else line
                if re.search(FETCH, code) or re.search(INSTALL, code):
                    found.append("%s:%d: %s" % (os.path.relpath(path, root), n, line.strip()))
    return found


def script_returns(root):
    found = []
    paths = glob.glob(os.path.join(root, "tests", "**", "*.sh"), recursive=True)
    paths += glob.glob(os.path.join(root, "bench", "**", "*.sh"), recursive=True)
    paths.append(os.path.join(root, "Makefile"))
    for path in sorted(paths):
        rel = os.path.relpath(path, root)
        if not os.path.isfile(path) or rel in GUARDS:
            continue
        with open(path, encoding="utf-8", errors="replace") as f:
            for n, line in enumerate(f, 1):
                if line.lstrip().startswith("#"):
                    continue
                if re.search(TESTS_LIB, line) or (not rel.startswith("bench/") and re.search(DAEMON, line)):
                    found.append("%s:%d: %s" % (rel, n, line.strip()))
    return found


def check(root):
    found = []
    for spec in glob.glob(os.path.join(root, "packaging", "*.spec")):
        found += spec_returns(spec)
    found += control_returns(os.path.join(root, "debian", "control"))
    found += makefile_returns(os.path.join(root, "Makefile"))
    found += source_returns(root)
    found += github_returns(root)
    found += script_returns(root)
    return found


def self_test():
    here = os.path.dirname(os.path.dirname(os.path.abspath(__file__)))
    arms = [
        ("packaging/omx-clap.spec", "BuildRequires: gcc\n", "BuildRequires: gcc\nBuildRequires: pkgconfig(plugin-hostd) >= 0.5.0\n",
         "a pkgconfig BuildRequires"),
        ("packaging/omx-clap.spec", "BuildRequires: gcc\n", "BuildRequires: gcc\nBuildRequires: plugin-hostd-devel\n",
         "a package BuildRequires"),
        ("debian/control", "Build-Depends: debhelper-compat (= 13), ", "Build-Depends: debhelper-compat (= 13), plugin-hostd-dev (>= 0.5.0~), ",
         "a Build-Depends"),
        ("Makefile", "PIN_CFLAGS = $(shell $(PKG_CONFIG) --cflags plugin-db)\n",
         "PIN_CFLAGS = $(shell $(PKG_CONFIG) --cflags plugin-hostd)\n", "the Makefile asking pkg-config"),
        ("Makefile", "PIN_CFLAGS = $(shell $(PKG_CONFIG) --cflags plugin-db)\n",
         "PIN_CFLAGS = -I$(PLUGIN_HOSTD_DIR)/include\n", "a plugin-hostd checkout's headers"),
        ("src/layout_pin.h", "#include <plugin-db/pin.h>\n", "#include <plugin-hostd/pin.h>\n", "an include of its pin.h"),
        (".github/workflows/ci.yml", "jobs:\n", "jobs:\n  x:\n    steps:\n      - run: git -C /tmp/h fetch https://github.com/Open-Mixer/plugin-hostd refs/heads/devel\n",
         "a fetch of plugin-hostd's tree under .github"),
        (".github/workflows/ci.yml", "jobs:\n", "jobs:\n  x:\n    steps:\n      - run: dnf install -y plugin-hostd-tests\n",
         "an install of a plugin-hostd package under .github"),
        ("tests/jack_e2e.sh", '. "$here/lib/protocol_client.sh"\n',
         '. "${PLUGIN_HOSTD_TESTS_LIB:-$here/../../plugin-hostd/tests/lib}/protocol.sh"\n', "a test reading plugin-hostd's tests lib"),
        ("Makefile", "test-chain-host-sabotage:\n\t./tests/chain_host_sabotage.sh\n",
         "test-chain-host-sabotage:\n\tPLUGIN_HOSTD=$(PLUGIN_HOSTD) ./tests/chain_host_sabotage.sh\n", "the Makefile running plugin-hostd's daemon"),
    ]
    failed = 0
    if check(here):
        print("FAIL the control: this tree already holds a build dependency on plugin-hostd", check(here))
        failed = 1
    for rel, before, after, what in arms:
        with tempfile.TemporaryDirectory() as tmp:
            for d in ("packaging", "debian", "src", ".github/workflows", "tests"):
                os.makedirs(os.path.join(tmp, d))
            for f in ("packaging/omx-clap.spec", "debian/control", "Makefile", "src/layout_pin.h", ".github/workflows/ci.yml",
                      "tests/jack_e2e.sh"):
                shutil.copy(os.path.join(here, f), os.path.join(tmp, f))
            path = os.path.join(tmp, rel)
            with open(path, encoding="utf-8") as f:
                text = f.read()
            if before not in text:
                print("FAIL %s: the arm no longer applies" % what)
                failed = 1
                continue
            with open(path, "w", encoding="utf-8") as f:
                f.write(text.replace(before, after, 1))
            if check(tmp):
                print("ok   %s is found" % what)
            else:
                print("FAIL %s is not found" % what)
                failed = 1
    # the protocol's package and headers are not plugin-hostd's: a check that names them too would be a check nobody can pass
    with tempfile.TemporaryDirectory() as tmp:
        spec = os.path.join(tmp, "s.spec")
        with open(spec, "w", encoding="utf-8") as f:
            f.write("BuildRequires: plugin-hostd-protocol-devel >= 0.2.0\n")
        if spec_returns(spec):
            print("FAIL plugin-hostd-protocol is taken for plugin-hostd")
            failed = 1
    return failed


def main():
    if sys.argv[1:] == ["--self-test"]:
        sys.exit(self_test())
    if len(sys.argv) != 2:
        sys.exit(__doc__ or "usage: no_hostd_build_dep.py <tree> | --self-test")
    found = check(sys.argv[1])
    for line in found:
        print("FAIL a build dependency on plugin-hostd: " + line)
    if found:
        sys.exit(1)
    print("ok   nothing is built or tested on plugin-hostd: the pin is plugin-db's, the client plugin-hostd-protocol's")


if __name__ == "__main__":
    main()
