#!/usr/bin/env bash
# SPDX-License-Identifier: GPL-3.0-or-later
# Copyright (C) 2026 Pau Aliagas <linuxnow@gmail.com>
#
# The sabotage of the host's xruns line (#371): each arm copies the sources into build/sabotage-xruns-<arm>, breaks one
# guard of src/effects.c there with one sed, builds and runs make test-jack-xruns in that copy. The arm holds when the
# test goes red on the check that names the guard; an arm whose test stays green, goes red on something else, or whose
# sed changed nothing fails the run. Nothing outside build/sabotage-xruns-* is touched.
#
# XRUNS_SABOTAGE_JOBS: make's parallel jobs in each copy (default 4)

set -u

root=$(cd "$(dirname "$0")/.." && pwd)
jobs=${XRUNS_SABOTAGE_JOBS:-4}
failures=0

# arm <name> <sed expression>... <the FAIL line's text>: the last word is the check the arm must red
arm() {
    local name=$1 fail=$2 dir log
    shift 2
    dir=$root/build/sabotage-xruns-$name
    log=$dir.log
    rm -rf "$dir"
    mkdir -p "$dir"
    cp -r "$root/src" "$root/lv2" "$root/include" "$root/tests" "$root/data" "$root/Makefile" "$root/VERSION" "$dir/"
    make -s -C "$dir" clean >/dev/null 2>&1
    local e
    for e in "$@"; do sed -i -e "$e" "$dir/src/effects.c"; done
    if cmp -s "$root/src/effects.c" "$dir/src/effects.c"; then
        echo "FAIL $name: the sed left src/effects.c as it was"
        failures=$((failures + 1))
        return
    fi
    if (cd "$dir" && make -j"$jobs" omx-clap-host && LD_LIBRARY_PATH=$dir make test-jack-xruns) >"$log" 2>&1; then
        echo "FAIL $name: survived, the test stays green with src/effects.c broken (log $log)"
        failures=$((failures + 1))
    elif ! grep -q -E "^FAIL .*$fail" "$log"; then
        echo "FAIL $name: red, but not on \"$fail\" (log $log)"
        grep -E "^FAIL" "$log" | head -5 | sed 's/^/     /'
        failures=$((failures + 1))
    else
        echo "ok   $name: red as expected: $(grep -m 1 -E "^FAIL .*$fail" "$log")"
    fi
}

arm no-callback "the host registered one xrun callback" \
    's|    jack_set_xrun_callback(g_jack_global_client, xrun_cb, g_jack_global_client);|    (void)xrun_cb;|'
arm after-activate "on a client that was not yet active" \
    's|    jack_set_xrun_callback(g_jack_global_client, xrun_cb, g_jack_global_client);|    (void)0;|' \
    's/    if (jack_activate(g_jack_global_client) != 0)/    if (jack_activate(g_jack_global_client) != 0 || jack_set_xrun_callback(g_jack_global_client, xrun_cb, g_jack_global_client))/'
arm callback-counts-nothing "the first xrun is written at once" \
    's|        xrun_report_note(&g_xruns);|        (void)0;|'
# a clock whose sub-second part counts microseconds as milliseconds runs a thousand times fast, so the second between
# lines is over in about a millisecond and the lines that must wait are written: red on one of the two checks of the second,
# whichever the run reaches first, wherever it falls in the wall clock's second
arm clock-in-microseconds "(three more inside the second wait|the two lines are [0-9]+ ms apart)" \
    's|(uint64_t)now.tv_nsec / 1000000u|(uint64_t)now.tv_nsec / 1000u|'
arm no-tick "the first xrun is written at once" \
    's|^    xruns_feedback();|    (void)xruns_feedback;|'
arm every-client-counts "counted twice, not four times" \
    's|    if (arg == atomic_load_explicit(&g_carrier, memory_order_acquire))|    if (arg)|'
arm role-not-moved "the role moved to 2 with no xrun lost" \
    's|^    effect->own_active = 0;$|    effect->own_active = 0; return;|'
arm global-never-retired "the global client closes" \
    's|    if (g_global_retire \&\& g_jack_global_client \&\& c \&\& c != g_jack_global_client)|    if (0)|'
arm no-global-for-the-last "the host always had an active client" \
    's|    else if (global_open() != SUCCESS)|    else if (1)|'
arm global-at-start "no global client opened" \
    's|now - g_started_ms >= GLOBAL_AFTER_MS|1|'

echo "$failures failed"
[ "$failures" -eq 0 ]
