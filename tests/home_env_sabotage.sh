#!/usr/bin/env bash
# SPDX-License-Identifier: GPL-3.0-or-later
# Copyright (C) 2026 Pau Aliagas <linuxnow@gmail.com>
#
# The sabotage of the host's HOME fallback (src/home_env.h, tests/home_env_e2e.sh, #357): each arm breaks one piece with
# one sed in a copy of the tree, build/sabotage-home-env-<arm>, rebuilds the host there and runs the e2e against that
# host. An arm holds when the e2e goes red on the step that names the piece; one that stays green, goes red on something
# else, whose sed changed nothing or whose copy does not build fails the run. A control copy with nothing broken must
# stay green, so a red arm is red on its break. Nothing outside build/*home-env* is touched.
#
#   no-fill     main never calls home_env_fill: the reader aborts the host at the add, "unset: add" red
#   no-setenv   the fill logs the passwd home but never sets it: its POST assert stops the host, "unset: ... ready" red
#   no-setenv-past-post   the same with that assert gone: the add aborts the host, "unset: add" red
#   no-refusal  a refused fill is ignored and the host starts: "no home: the host exits 1" red
#
# HOME_ENV_ARMS: the arms to run, by name (default every one, and the control)

set -u

root=$(cd "$(dirname "$0")/.." && pwd)
failures=0
port=5620
mkdir -p "$root/build"
(cd "$root" && make -j2 omx-clap-host build/lv2-home/omx-home-reader.lv2/omx-home-reader.so) \
    >"$root/build/home-env-sabotage.base.log" 2>&1 \
    || { echo "FAIL home env sabotage: the tree does not build (log $root/build/home-env-sabotage.base.log)"; exit 1; }

picked() { [ -z "${HOME_ENV_ARMS:-}" ] || [[ " $HOME_ENV_ARMS " == *" $1 "* ]]; }

# arm <name> <file> <sed expression> <the FAIL line's text>; an empty file is the control, which must stay green
arm() {
    local name=$1 file=$2 expr=$3 fail=$4 dir log rc
    picked "$name" || return 0
    dir=$root/build/sabotage-home-env-$name
    log=$dir.log
    rm -rf "$dir"
    mkdir -p "$dir"
    tar -C "$root" --exclude=./.git --exclude=./build -cf - . | tar -C "$dir" -xf -
    if [ -n "$file" ]; then
        sed -i -e "$expr" "$dir/$file"
        if cmp -s "$root/$file" "$dir/$file"; then
            echo "FAIL $name: the sed left $file as it was"
            failures=$((failures + 1))
            return
        fi
    fi
    if ! (cd "$dir" && make -j2 omx-clap-host) >"$log.build" 2>&1; then
        echo "FAIL $name: the broken copy does not build, which proves nothing (log $log.build)"
        failures=$((failures + 1))
        return
    fi
    port=$((port + 2))
    timeout --kill-after=10 300 env LD_LIBRARY_PATH="$dir" OMX_CLAP_HOST="$dir/omx-clap-host" HOME_E2E_PORT=$port \
        HOME_E2E_FIXTURES="$root/build/lv2-home" "$root/tests/home_env_e2e.sh" >"$log" 2>&1
    rc=$?
    if [ -z "$file" ]; then
        if [ "$rc" -eq 0 ]; then
            echo "ok   $name: the copy with nothing broken stays green"
        else
            echo "FAIL $name: the copy with nothing broken is red (log $log)"
            grep -E "^FAIL" "$log" | head -5 | sed 's/^/     /'
            failures=$((failures + 1))
        fi
    elif [ "$rc" -eq 0 ]; then
        echo "FAIL $name: survived, the e2e stays green with $file broken (log $log)"
        failures=$((failures + 1))
    elif ! grep -q -E "^FAIL $fail" "$log"; then
        echo "FAIL $name: red, but not on \"$fail\" (log $log)"
        grep -E "^FAIL" "$log" | head -5 | sed 's/^/     /'
        failures=$((failures + 1))
    else
        echo "ok   $name: red as expected: $(grep -m 1 -E "^FAIL $fail" "$log")"
    fi
}

arm control "" "" ""
arm no-fill src/main.c 's/^    if (home_env_fill(stderr) == HOME_ENV_REFUSED)$/    if (0)/' "unset: add"
arm no-setenv src/home_env.h 's/^            if (setenv("HOME", found->pw_dir, 1) == 0)$/            if (1)/' "unset: omx-clap-host ready"
arm no-setenv-past-post src/home_env.h \
    's/^            if (setenv("HOME", found->pw_dir, 1) == 0)$/            if (1)/; /^    assert(result != HOME_ENV_SET ||/d' "unset: add"
arm no-refusal src/main.c '/^    if (home_env_fill(stderr) == HOME_ENV_REFUSED)$/{n;s/exit(EXIT_FAILURE);/(void)0;/}' "no home: the host exits 1"

[ "$failures" -eq 0 ]
