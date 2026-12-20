#!/bin/bash
# SPDX-License-Identifier: GPL-3.0-or-later
# Copyright (C) 2026 Pau Aliagas <linuxnow@gmail.com>
#
# protocol_declarations.sh DEST [VERSION [RELEASE]] — the declarations of the plugin-hostd-protocol build the headers come
# from, for make test-host-verbs: a staged build names its commit in its release (.git[<time>.]<sha>), which may be a
# pull request's head and on no branch: its full sha from the forge's API (a fetch takes no short one), fetched alone
# into DEST; a release is its tag v<VERSION>, fetched into DEST. VERSION and RELEASE default to the installed
# plugin-hostd-protocol-devel's.
#
# The one place the protocol's repository is named: PROTOCOL_GIT (default the forge development happens on, read
# anonymously). The public mirror lags the forge by design, so a tag the forge holds may not be there yet.
#
# Prints DEST when the declarations are there, or nothing when DEVEL_PR=true and neither a commit nor a tag names them
# (a devel build on staging, #234: the declarations are then the installed plugin-hostd-protocol-contract's). Exit 1 with
# an ::error:: line otherwise; never an empty answer outside DEVEL_PR.
#
# PRE:  git, curl and python3 on PATH; DEST is absent or an empty directory.
# POST: exit 0 and DEST (or nothing, as above) on stdout; exit 1 with ::error:: on stderr; exit 64 usage.

set -euo pipefail

PROTOCOL_GIT=${PROTOCOL_GIT:-https://git.0cs.lan/Open-Mixer-dev/plugin-hostd-protocol.git}

dest=${1:-}
[ -n "$dest" ] || { echo "usage: $0 DEST [VERSION [RELEASE]]" >&2; exit 64; }
version=${2:-$(rpm -q --qf '%{VERSION}' plugin-hostd-protocol-devel)}
release=${3:-$(rpm -q --qf '%{RELEASE}' plugin-hostd-protocol-devel)}
commit=$(printf '%s\n' "$release" | sed -n 's/.*\.git\([0-9]*\.\)\{0,1\}\([0-9a-f]\{7,40\}\)\..*/\2/p')

# the forge's API for the same repository: https://<host>/<owner>/<repo>[.git] -> https://<host>/api/v1/repos/<owner>/<repo>
api=$(printf '%s\n' "${PROTOCOL_GIT%.git}" | sed 's#^\(https\{0,1\}://[^/]*\)/\(.*\)$#\1/api/v1/repos/\2#')

git init -q "$dest"
if [ -n "$commit" ]; then
    full=$(curl -fsS "$api/git/commits/$commit" | python3 -I -c 'import json, sys; print(json.load(sys.stdin).get("sha", ""))' || true)
    [ ${#full} = 40 ] || { echo "::error::plugin-hostd-protocol has no commit $commit at $PROTOCOL_GIT" >&2; exit 1; }
    git -C "$dest" fetch -q --depth 1 "$PROTOCOL_GIT" "$full"
    git -C "$dest" checkout -q FETCH_HEAD
elif git -C "$dest" fetch -q --depth 1 "$PROTOCOL_GIT" "refs/tags/v$version" 2>/dev/null; then
    git -C "$dest" checkout -q FETCH_HEAD
elif [ "${DEVEL_PR:-}" = true ]; then
    exit 0
else
    echo "::error::plugin-hostd-protocol $version has no tag v$version at $PROTOCOL_GIT and names no commit" >&2
    exit 1
fi
echo "plugin-hostd-protocol's declarations: $version at $(git -C "$dest" rev-parse --short HEAD) ($PROTOCOL_GIT)" >&2
echo "$dest"
