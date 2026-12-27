#!/usr/bin/env bash
# SPDX-License-Identifier: GPL-3.0-or-later
# Copyright (C) 2026 Pau Aliagas <linuxnow@gmail.com>
#
# The sabotage of the control loop's wake (docs/control-loop.md, tests/control_wake_e2e.sh): each arm breaks one piece
# with one sed in a copy of the built tree, build/sabotage-control-wake-<arm>, rebuilds the host there and runs the e2e
# in that copy. An arm holds when the e2e goes red on the step that names the piece; one that stays green, goes red on
# something else, whose sed changed nothing or whose copy does not build fails the run. A control copy with nothing
# broken must stay green, so a red arm is red on its break. Nothing outside build/*control-wake* is touched.
#
#   push        the audio thread's wake on a parameter event (param_out_push) gone: "moved" red
#   monitored   a monitored output's deadline gone: "monitored" red
#   interval    the loop given the 50 Hz interval of old, its wake unused: "idle" red
#   take        the tick no longer takes its wake: the descriptor stays readable and the loop spins, "idle" red
#
# CONTROL_WAKE_ARMS: the arms to run, by name (default every one, and the control)

set -u

root=$(cd "$(dirname "$0")/.." && pwd)
failures=0
port=5600
mkdir -p "$root/build"
(cd "$root" && make -j"$(nproc 2>/dev/null || echo 2)" omx-clap-host tests/fake.clap tests/fake_compressor.clap tests/fake_mover.clap) \
    >"$root/build/control-wake-sabotage.base.log" 2>&1 \
    || { echo "FAIL control wake sabotage: the tree does not build (log $root/build/control-wake-sabotage.base.log)"; exit 1; }

picked() { [ -z "${CONTROL_WAKE_ARMS:-}" ] || [[ " $CONTROL_WAKE_ARMS " == *" $1 "* ]]; }

# arm <name> <file> <sed expression> <the FAIL line's text>; an empty file is the control, which must stay green
arm() {
    local name=$1 file=$2 expr=$3 fail=$4 dir log rc
    picked "$name" || return 0
    dir=$root/build/sabotage-control-wake-$name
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
    port=$((port + 4))
    timeout --kill-after=10 300 env -C "$dir" LD_LIBRARY_PATH="$dir" OMX_CLAP_HOST="$dir/omx-clap-host" JACK_E2E_PORT=$port \
        WAKE_IDLE_S=3 ./tests/control_wake_e2e.sh >"$log" 2>&1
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
arm push src/clap_host.c '/^    \/\/ every push wakes: one load while a wake waits/{n;s/omx_clap_host_wake();/(void)0;/}' "moved:"
# the monitored output's deadline is the line before the loop's break; the break stays, the deadline goes
arm monitored src/effects.c '/^            due = due_min(due, METER_READ_INTERVAL_MS);$/{N;s/^ *due = due_min(due, METER_READ_INTERVAL_MS);\n\( *break;\)$/\1/}' "monitored:"
arm interval src/main.c 's/    if (wake >= 0)$/    if (0)/' "idle:"
arm take src/effects.c 's/^    omx_clap_host_wake_take();$/    (void)0;/' "idle:"

[ "$failures" -eq 0 ]
