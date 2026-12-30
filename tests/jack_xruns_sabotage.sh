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
    if (cd "$dir" && make -j"$jobs" omx-clap-host && LD_LIBRARY_PATH=$dir make $suite) >"$log" 2>&1; then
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

suite=test-jack-xruns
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
arm global-before-the-last-stops "after the last instance's closed" \
    's|^    g_no_instance_since_ms = now_ms();$|    global_open();|'
arm no-global-after-the-last "the host left with no instance opens its global client" \
    's|^    else if (!c \&\& global_open_wait_ms(now_ms()) == 0)|    else if (!c \&\& !g_xruns.count \&\& global_open_wait_ms(now_ms()) == 0)|'
arm recompute-for-every-add "asked over for neither" \
    's/    if (!unlinked || before || effect->latency_published)/    if (1)/'
arm no-recompute-for-a-latency "asked over for it" \
    's/    if (!unlinked || before || effect->latency_published)/    if (!unlinked)/'
arm uuid-by-name "asked the server for its client's uuid by name" \
    's/    text = jack_client_get_uuid ? /    text = 0 ? /'
arm global-at-start "no global client opened" \
    's|since >= GLOBAL_AFTER_MS|1|'
arm global-counted-from-the-start "no global client opened" \
    's|^    xrun_report_init(&g_xruns);|&\n    g_no_instance_since_ms = now_ms();|'
arm plugin-after-its-client "the plugin is made before the client's open ends" \
    's|^    open->beside = pthread_create(&open->thread, NULL, own_opening, open) == 0;|    open->beside = false;|'
arm refused-client-as-the-plugin "an add whose client the server refuses says that" \
    's|^        error = k;$|        error = error != SUCCESS ? error : ERR_HOST_INSTANTIATION;|'

# the rate of the first plugin of a host, whose client opens beside it (tests/jack_lv2_e2e.sh): a global
# client open by then would tell the rate, so it stays away
suite=test-jack-lv2
arm first-plugin-at-48000 "param_info 0 center" \
    's|^    if (rate == g_lv2_rate)$|    if (1)|' \
    's|^#define GLOBAL_AFTER_MS 200$|#define GLOBAL_AFTER_MS 60000|'

# the client a host kept waiting opens (tests/jack_kept_e2e.sh)
suite=test-jack-kept
arm kept-not-closed "it closes when the host ends" \
    's|    if (g_kept_client)$|    if (0)|'
arm kept-active "and never activates it" \
    's|    jack_on_shutdown(g_kept_client, kept_gone, NULL);|&\n    jack_activate(g_kept_client);|'
# only a jackd tells an inactive client that its server ended, and only its libjack hands on the opening thread's mask
if command -v jackd >/dev/null && [ -n "${JACK_KEPT_SERVER:-}" ]; then
    arm kept-after-its-server "the client of the server that ended is closed" \
        's|    if (!g_kept_client \|\| !atomic_exchange(&g_kept_gone, 0))|    if (1)|'
    arm kept-mask "the host ends when it is told to" \
        's|^    OMXC_PRE(!g_kept_client);|&\n    { sigset_t all; sigfillset(\&all); pthread_sigmask(SIG_SETMASK, \&all, NULL); }|'
fi

echo "$failures failed"
[ "$failures" -eq 0 ]
