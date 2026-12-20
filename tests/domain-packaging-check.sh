#!/bin/sh
# SPDX-License-Identifier: GPL-3.0-or-later
# Copyright (C) 2026 Pau Aliagas <linuxnow@gmail.com>
# The scan domain's install and requirements (omx-contract docs/consumer-move.md, step 6), read from the tree, no build:
#   - make install-contract installs the domain by the installer's domain mode, `install-contract-dir.sh --domain contract.d/scan
#     <contractdir> omx-clap`, naming omx-clap, the package its info.x-owner names (omx-contract #88), and writes no `install`
#     line of its own for it;
#   - the data package omx-clap-contract lists it: the rpm as %{omx_contract_dir}/scan/, the deb as
#     usr/share/omx-contract/contract.d/scan, and neither package lists the domain anywhere else;
#   - the reader, omx-clap-host (it ships omx-clap-scan), requires the loader (libomx-contract-domain, libomx-contract-domain0) and the data package, and
#     the source builds with the loader's headers (libomx-contract-domain-devel, libomx-contract-domain-dev), by name: no version floor (owner ruling 2026-11-24).
# usage: tests/domain-packaging-check.sh
set -eu
fail() { echo "domain-packaging-check: $1" >&2; exit 1; }
spec=packaging/omx-clap.spec
# the installer, in make install-contract
grep -Eq '(install-contract-dir\.sh|\$\(INSTALL_CONTRACT_DIR\)) +--domain +contract\.d/scan +[^ ]+ +(\$\(CORE\)|omx-clap)$' Makefile || fail "Makefile: install-contract does not call the installer's --domain mode for contract.d/scan as omx-clap"
! grep -En '^[[:space:]]*install .*contract\.d/scan' Makefile || fail "Makefile: a hand-written install line for contract.d/scan (the installer's domain mode installs it)"
# the data package lists it
contract_files=$(awk '/^%files -n omx-clap-contract/{f=1;next} /^%files|^%package|^%changelog/{f=0} f' "$spec")
printf '%s\n' "$contract_files" | grep -qx '%{omx_contract_dir}/scan/' || fail "$spec: omx-clap-contract does not list %{omx_contract_dir}/scan/"
grep -qx 'usr/share/omx-contract/contract.d/scan' debian/omx-clap-contract.install || fail "debian/omx-clap-contract.install does not list usr/share/omx-contract/contract.d/scan"
# the code sheet's domains, omx-param-contract, omx-clap-scale, clap, omx-clap and hosting, the same way
for dom in omx-param-contract omx-clap-scale clap omx-clap hosting; do
grep -Eq "(install-contract-dir\\.sh|\\\$\\(INSTALL_CONTRACT_DIR\\)) +--domain +contract\\.d/$dom +[^ ]+ +(\\\$\\(CORE\\)|omx-clap)\$" Makefile || fail "Makefile: install-contract does not call the installer's --domain mode for contract.d/$dom as omx-clap"
! grep -En "^[[:space:]]*install .*contract\\.d/$dom" Makefile || fail "Makefile: a hand-written install line for contract.d/$dom"
printf '%s\n' "$contract_files" | grep -qx "%{omx_contract_dir}/$dom/" || fail "$spec: omx-clap-contract does not list %{omx_contract_dir}/$dom/"
grep -qx "usr/share/omx-contract/contract.d/$dom" debian/omx-clap-contract.install || fail "debian/omx-clap-contract.install does not list usr/share/omx-contract/contract.d/$dom"
done
# plugin-hostd-protocol's domains (host and hosting-verb, ruling R5) are installed and listed by plugin-hostd-protocol-contract
# alone: none here
for dom in host hosting-verb plugin-hostd-protocol; do
! grep -En -- "--domain +contract\\.d/$dom( |\$)" Makefile || fail "Makefile: installs plugin-hostd-protocol's domain $dom"
! printf '%s\n' "$contract_files" | grep -q "/$dom/" || fail "$spec: omx-clap-contract lists plugin-hostd-protocol's domain $dom"
! grep -q "contract.d/$dom\$" debian/omx-clap-contract.install || fail "debian/omx-clap-contract.install lists plugin-hostd-protocol's domain $dom"
done
# the reader requires the loader and the data package, by name (no floor: tests/no_floors_check.py)
grep -qx 'BuildRequires: libomx-contract-domain-devel' "$spec" || fail "$spec: no BuildRequires: libomx-contract-domain-devel"
host=$(awk '/^%package -n omx-clap-host$/{f=1;next} /^%description -n omx-clap-host$/{exit} f' "$spec")
printf '%s\n' "$host" | grep -qx 'Requires: libomx-contract-domain' || fail "$spec: omx-clap-host does not require libomx-contract-domain"
printf '%s\n' "$host" | grep -qx 'Requires: omx-clap-contract = %{version}-%{release}' || fail "$spec: omx-clap-host does not require omx-clap-contract at its own version"
grep -Eq '^Build-Depends:.*[ ,]libomx-contract-domain-dev(,|$)' debian/control || fail "debian/control: no Build-Depends libomx-contract-domain-dev"
awk '/^Package: omx-clap-host$/{f=1;next} /^Package:/{f=0} f' debian/control | grep -Eq '^Depends:.*(^|[ ,])libomx-contract-domain0(,|$)' || fail "debian/control: omx-clap-host does not depend on libomx-contract-domain0"
awk '/^Package: omx-clap-host$/{f=1;next} /^Package:/{f=0} f' debian/control | grep -Eq '^Depends:.*omx-clap-contract \(= \$\{source:Version\}\)' || fail "debian/control: omx-clap-host does not depend on omx-clap-contract at its own version"
echo "domain-packaging-check: ok"
