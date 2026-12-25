#!/usr/bin/env bash
# SPDX-License-Identifier: GPL-3.0-or-later
# Copyright (C) 2026 Pau Aliagas <linuxnow@gmail.com>
#
# The sabotage of the resource hints' guards (#323): each arm copies the sources
# into build/sabotage-hints-<arm>, breaks one guard there with one sed, builds the
# test that holds it in that copy and runs it. The arm holds when the test goes
# red on the check that names the guard; an arm whose test stays green, goes red
# on something else, or whose sed changed nothing fails the run. The LV2 face's
# arms run the hints section of lv2_clap_test alone (LV2_CLAP_TEST_ONLY=hints).
# Before the arms a control copy breaks nothing: both tests must be green, the
# section with at least one check made, or no arm runs. Nothing outside
# build/sabotage-hints-* is touched.
#
# HINTS_SABOTAGE_JOBS: make's parallel jobs in each copy (default 4)

set -u

root=$(cd "$(dirname "$0")/.." && pwd)
jobs=${HINTS_SABOTAGE_JOBS:-4}
failures=0

# copy_tree <directory>: the sources alone in a directory of their own.
# PRE: the directory is under build/sabotage-hints-. POST: it holds the sources and nothing the worktree built, so
# everything is built again from what an arm breaks there
copy_tree() {
    case $1 in "$root"/build/sabotage-hints-?*) ;; *) echo "FAIL copy_tree: $1 is not under build/sabotage-hints-"; exit 2 ;; esac
    rm -rf "$1"
    mkdir -p "$1"
    cp -r "$root/src" "$root/lv2" "$root/include" "$root/tests" "$root/data" "$root/Makefile" "$root/VERSION" "$1/"
    make -s -C "$1" clean >/dev/null 2>&1
    if [ ! -f "$1/tests/resource_hints_test.c" ] || [ -e "$1/tests/resource_hints_test" ]; then
        echo "FAIL copy_tree: $1 is not a clean copy of the sources"
        exit 2
    fi
}

# the two tests that hold the guards, each run in a copy: the host's own, and the hints section of the LV2 adapter's
hints_test() {
    make -j"$jobs" tests/resource_hints_test tests/fake_ext.clap && ./tests/resource_hints_test "$PWD/tests/fake_ext.clap"
}
lv2_hints_test() {
    LV2_CLAP_TEST_ONLY=hints make -j"$jobs" test-lv2-clap
}

# control: nothing broken, both tests green and the LV2 section with at least one check made. Without it a section that ran
# nothing, or a test red already, would pass for a caught break. POST: the run goes on only when it is
control() {
    local dir=$root/build/sabotage-hints-control log checks
    log=$dir.log
    copy_tree "$dir"
    if ! (cd "$dir" && export LD_LIBRARY_PATH=$dir && hints_test && lv2_hints_test) >"$log" 2>&1; then
        echo "FAIL control: red with nothing broken (log $log)"
        tail -5 "$log" | sed 's/^/     /'
        exit 1
    fi
    checks=$(grep -c -E '^ok   hints: ' "$log")
    if [ "$checks" -eq 0 ]; then
        echo "FAIL control: the hints section made no check (log $log)"
        exit 1
    fi
    echo "ok   control: green with nothing broken ($checks checks of the hints section)"
}

# arm <name> <file> <sed expression> <the FAIL line's text> <command run in the copy...>.
# PRE: control passed. POST: one verdict line, "ok" only when the command went red on that text; else failures is one more
arm() {
    local name=$1 file=$2 expr=$3 fail=$4 dir log
    shift 4
    dir=$root/build/sabotage-hints-$name
    log=$dir.log
    copy_tree "$dir"
    sed -i -e "$expr" "$dir/$file"
    if cmp -s "$root/$file" "$dir/$file"; then
        echo "FAIL $name: the sed left $file as it was"
        failures=$((failures + 1))
        return
    fi
    # the copy's libomx-clap and nothing else, never the worktree's that make exports
    if (cd "$dir" && LD_LIBRARY_PATH=$dir "$@") >"$log" 2>&1; then
        echo "FAIL $name: survived, the test stays green with $file broken (log $log)"
        failures=$((failures + 1))
    elif ! grep -q -E "^FAIL .*$fail" "$log"; then
        echo "FAIL $name: red, but not on \"$fail\" (log $log)"
        tail -5 "$log" | sed 's/^/     /'
        failures=$((failures + 1))
    else
        echo "ok   $name: red as expected: $(grep -m 1 -E "^FAIL .*$fail" "$log")"
    fi
}

control

# 1. a declared flag is read as its byte: compared with 9 rather than 1, a flag of 2 passes as declared
arm flag-byte src/clap_host.c 's/flag_byte(&h->streams_from_disk) > 1u/flag_byte(\&h->streams_from_disk) > 9u/' \
    'a flag of 2' hints_test

# 2. a bit RESOURCE_HINTS has no hint for refuses the declaration
arm unknown-bit src/clap_host.c 's/    if (d & ~RESOURCE_HINTS_ALL)/    if (0)/' 'a bit past the seventh' hints_test

# 3. an unknown hint's member is never read: the plugin's struct copied whole, its garbage reaches the reader
arm unknown-member src/clap_host.c 's/^    out->declared = d;$/    *out = *h;/' "an unknown hint's member is 0" hints_test

# 4. the LV2 face: a flag the TTL states as an integer is refused, wrong-unit; with the boolean test gone it reads as a figure
arm lv2-flag lv2/core/lv2_world.c 's/        if (!L.lilv_node_is_bool(v))$/        if (0)/' \
    'wrong-unit offers no draft, refused with hosting.resource-hints.wrong-unit' lv2_hints_test

# 5. the read before any instance asks the entry's factory: without it the file states nothing until a plugin is created
arm factory-free src/clap_host.c 's/^    rc = resource_hints_from_factory(bin, NULL, id, rate, &h, &w);$/    rc = -2; memset(\&h, 0, sizeof(h));/' \
    'before any instance, the factory states the two' hints_test

# 6. at create the factory answers first: read from the instance alone, a plugin whose entry states them reads none
arm factory-first src/clap_host.c 's/^    if (resource_hints_from_factory(in->bin, /    if (0 \&\& resource_hints_from_factory(in->bin, /' \
    'at create the factory answers' hints_test

# 7. the LV2 adapter's entry offers the factory: without it the TTL's hints wait for an instance
arm lv2-factory lv2/clap/lv2_clap.c 's/^        return &g_slots\[index\]\.hints;$/        return NULL;/' \
    "the bundle's factory states the two before any instance" lv2_hints_test

if [ "$failures" -eq 0 ]; then
    echo "resource hints sabotage ok"
    exit 0
fi
echo "resource hints sabotage FAILED ($failures)"
exit 1
