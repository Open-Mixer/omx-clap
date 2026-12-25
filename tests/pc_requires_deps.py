#!/usr/bin/env python3
# SPDX-License-Identifier: GPL-3.0-or-later
# Copyright (C) 2026 Pau Aliagas <linuxnow@gmail.com>
#
# A pkg-config file lists modules in Requires and Requires.private; a program that builds against the package
# runs `pkg-config --cflags --libs`, which resolves BOTH lists, so each module must be on the machine when the
# development package alone is installed. libomx-clap-dev named libcrypto in omx-clap.pc and did not depend on
# libssl-dev: green while plugin-hostd-dev dragged it in, red the day omx-plugins dropped that (omx-plugins#285).
# So, for each *.pc.in the packaging ships:
#   deb  the package whose debian/<pkg>.install ships the .pc depends on the package that provides each module;
#   rpm  the subpackage whose %files holds the .pc requires the provider of each module.
# A module this table does not know is a failure too: add it with its two providers.
#
#   pc_requires_deps.py <tree>       0 when both packagings hold
#   pc_requires_deps.py --self-test  each provider removed in a scratch copy is found
import glob
import os
import re
import shutil
import sys
import tempfile

sys.path.insert(0, os.path.dirname(os.path.abspath(__file__)))
import dev_so_runtime_dep as base  # noqa: E402

# module -> (deb package, rpm requirement as the spec writes it, bare of any isa or version)
PROVIDERS = {
    "clap": ("clap-headers", "clap-devel"),
    "omx-dsp": ("libomxdsp-dev", "omx-dsp-devel"),
    "omx-contract": ("libomx-contract-dev", "omx-contract-devel"),
    "plugin-hostd-protocol": ("libplugin-hostd-protocol-dev", "plugin-hostd-protocol-devel"),
    "libcrypto": ("libssl-dev", "pkgconfig(libcrypto)"),
    "omx-clap": ("libomx-clap-dev", "omx-clap-devel"),
}


def modules(pc_in):
    """The module names of Requires and Requires.private, no version, in file order."""
    out = []
    for line in open(pc_in):
        m = re.match(r"^Requires(?:\.private)?:\s*(.*)$", line)
        if m:
            out += [t for t in re.split(r"[\s,]+", m.group(1).split("#", 1)[0]) if re.match(r"^[A-Za-z]", t)]
    return out


def shipped(root):
    """[(pc name, pc.in path)] of the .pc.in files at the top of the tree."""
    return [(os.path.basename(p)[:-len(".pc.in")], p) for p in sorted(glob.glob(os.path.join(root, "*.pc.in")))]


def deb_problems(root):
    paras = base.control_paragraphs(root)
    out = []
    for pc, path in shipped(root):
        owners = [p for p in paras
                  if os.path.exists(os.path.join(root, "debian", p + ".install"))
                  and re.search(r"(?:^|/)%s\.pc\s*$" % re.escape(pc), open(os.path.join(root, "debian", p + ".install")).read(), re.M)]
        if not owners:
            out.append(f"deb: no package's .install ships {pc}.pc")
        for owner in owners:
            for mod in modules(path):
                if mod not in PROVIDERS:
                    out.append(f"{pc}.pc.in names module {mod}, which tests/pc_requires_deps.py does not map to a package")
                elif not re.search(r"(?:^|[\s,])%s(?:[\s,(]|$)" % re.escape(PROVIDERS[mod][0]), paras[owner]):
                    out.append(f"deb: {owner} ships {pc}.pc, which requires {mod}, but does not depend on {PROVIDERS[mod][0]}")
    return out


def rpm_problems(root):
    spec_path = glob.glob(os.path.join(root, "packaging", "*.spec"))[0]
    text = open(spec_path).read()
    pkgs = base.spec_sections(text, re.search(r"^Name:\s*(\S+)", text, re.M).group(1))
    out = []
    for pc, path in shipped(root):
        owners = [p for p, (_, files) in pkgs.items() if any(re.search(r"(?:^|/)%s\.pc$" % re.escape(pc), f) for f in files)]
        if not owners:
            out.append(f"rpm: no subpackage's %files holds {pc}.pc")
        for owner in owners:
            reqs = [re.sub(r"%\{\?_isa\}.*$", "", r).split()[0] for r in pkgs[owner][0] if r.split()]
            for mod in modules(path):
                if mod in PROVIDERS and PROVIDERS[mod][1] not in reqs:
                    out.append(f"rpm: {owner} holds {pc}.pc, which requires {mod}, but does not require {PROVIDERS[mod][1]}")
    return out


def problems(root):
    return deb_problems(root) + rpm_problems(root)


def self_test(root):
    ok = True
    with tempfile.TemporaryDirectory() as t:
        for sub in ("debian", "packaging"):
            shutil.copytree(os.path.join(root, sub), os.path.join(t, sub))
        for f in glob.glob(os.path.join(root, "*.pc.in")):
            shutil.copy(f, t)
        if problems(t):
            print("FAIL self-test: the unmodified tree is not clean:", problems(t))
            return False
        control = os.path.join(t, "debian", "control")
        ctext = open(control).read()
        spec = glob.glob(os.path.join(t, "packaging", "*.spec"))[0]
        stext = open(spec).read()
        # each provider removed from the package that ships a .pc naming its module, one at a time
        for pc, path in shipped(t):
            for mod in modules(path):
                deb_pkg, rpm_req = PROVIDERS[mod]
                if deb_pkg == "libomx-clap-dev" and pc == "omx-clap":
                    continue
                # deb: delete the provider's token from every Depends line holding it
                cut = re.sub(r"(Depends:[^\n]*?)\b%s\b,?[ \t]*" % re.escape(deb_pkg), r"\1", ctext)
                open(control, "w").write(cut)
                if not any(f"requires {mod}, but does not depend on {deb_pkg}" in p and p.startswith("deb: ") for p in deb_problems(t)):
                    print(f"FAIL self-test: deb provider {deb_pkg} removed ({pc}.pc, {mod}) is not found")
                    ok = False
                open(control, "w").write(ctext)
                cut = re.sub(r"^Requires: %s(%%\{\?_isa\})?.*\n" % re.escape(rpm_req), "", stext, flags=re.M)
                open(spec, "w").write(cut)
                if not any(f"requires {mod}, but does not require {rpm_req}" in p for p in rpm_problems(t)):
                    print(f"FAIL self-test: rpm provider {rpm_req} removed ({pc}.pc, {mod}) is not found")
                    ok = False
                open(spec, "w").write(stext)
        # a module the table does not know is named
        pcs = shipped(t)[0][1]
        with open(pcs, "a") as f:
            f.write("Requires.private: unmapped-module\n")
        if not any("unmapped-module" in p for p in deb_problems(t)):
            print("FAIL self-test: an unmapped module is not named")
            ok = False
    print("ok   self-test: each provider removed is found" if ok else "self-test FAILED")
    return ok


def main():
    if sys.argv[1:] == ["--self-test"]:
        return 0 if self_test(os.path.dirname(os.path.dirname(os.path.abspath(__file__)))) else 1
    found = problems(sys.argv[1] if len(sys.argv) > 1 else ".")
    for p in found:
        print("FAIL", p)
    if not found:
        print("ok   every module a shipped .pc requires is a dependency of the development package that ships it (deb and rpm)")
    return 1 if found else 0


if __name__ == "__main__":
    sys.exit(main())
