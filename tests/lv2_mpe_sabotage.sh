#!/usr/bin/env bash
# SPDX-License-Identifier: GPL-3.0-or-later
# Copyright (C) 2026 Pau Aliagas <linuxnow@gmail.com>
#
# The sabotage of the LV2 MPE declaration (docs/note-dialects.md, #354): each arm copies the sources into
# build/sabotage-mpe-<arm>, breaks one link there with one sed, builds lv2_clap_test in that copy and runs its mpe
# section (LV2_CLAP_TEST_ONLY=mpe, every rate). The arm holds when the test goes red on the check that names the link (a
# FAIL line, or the POST assert that names it); an arm whose test stays green, goes red on something else, or whose sed
# changed nothing fails the run. Before the arms a control copy breaks nothing: its section must be green with at least
# one check made, or no arm runs. Nothing outside build/sabotage-mpe-* is touched.
#
# MPE_SABOTAGE_JOBS: make's parallel jobs in each copy (default 4)

set -u

root=$(cd "$(dirname "$0")/.." && pwd)
jobs=${MPE_SABOTAGE_JOBS:-4}
failures=0

# copy_tree <directory>: the sources alone in a directory of their own.
# PRE: the directory is under build/sabotage-mpe-. POST: it holds the sources and nothing the worktree built, so
# everything is built again from what an arm breaks there
copy_tree() {
    case $1 in "$root"/build/sabotage-mpe-?*) ;; *) echo "FAIL copy_tree: $1 is not under build/sabotage-mpe-"; exit 2 ;; esac
    rm -rf "$1"
    mkdir -p "$1"
    cp -r "$root/src" "$root/lv2" "$root/include" "$root/tests" "$root/data" "$root/Makefile" "$root/VERSION" "$1/"
    make -s -C "$1" clean >/dev/null 2>&1
    if [ ! -f "$1/lv2/tests/lv2_clap_test.c" ] || [ -e "$1/lv2/tests/lv2_clap_test" ]; then
        echo "FAIL copy_tree: $1 is not a clean copy of the sources"
        exit 2
    fi
}

# mpe_section <directory>: that copy's mpe section, built and run, on the copy's libomx-clap and no other.
# PRE: the directory is a copy_tree's
mpe_section() {
    (cd "$1" && LV2_CLAP_TEST_ONLY=mpe LD_LIBRARY_PATH=$1 make -j"$jobs" test-lv2-clap)
}

# control: nothing broken, the section green with at least one check made. Without it a section that ran nothing, or was
# red already, would pass for a caught break in every arm. POST: the run goes on only when it is
control() {
    local dir=$root/build/sabotage-mpe-control log checks
    log=$dir.log
    copy_tree "$dir"
    if ! mpe_section "$dir" >"$log" 2>&1; then
        echo "FAIL control: the mpe section is red with nothing broken (log $log)"
        tail -5 "$log" | sed 's/^/     /'
        exit 1
    fi
    checks=$(grep -c -E '^ok   mpe ' "$log")
    if [ "$checks" -eq 0 ]; then
        echo "FAIL control: the mpe section made no check (log $log)"
        exit 1
    fi
    echo "ok   control: green with nothing broken ($checks mpe checks)"
}

# arm <name> <file> <sed expression> <the red line, an extended regex matched from the line's start>.
# PRE: control passed. POST: one verdict line, "ok" only when the section went red on that line; else failures is one more
arm() {
    local name=$1 file=$2 expr=$3 fail=$4 dir log
    dir=$root/build/sabotage-mpe-$name
    log=$dir.log
    copy_tree "$dir"
    sed -i -e "$expr" "$dir/$file"
    if cmp -s "$root/$file" "$dir/$file"; then
        echo "FAIL $name: the sed left $file as it was"
        failures=$((failures + 1))
        return
    fi
    if mpe_section "$dir" >"$log" 2>&1; then
        echo "FAIL $name: survived, the test stays green with $file broken (log $log)"
        failures=$((failures + 1))
    elif ! grep -q -E "^$fail" "$log"; then
        echo "FAIL $name: red, but not on \"$fail\" (log $log)"
        tail -5 "$log" | sed 's/^/     /'
        failures=$((failures + 1))
    else
        echo "ok   $name: red as expected: $(grep -m 1 -E "^$fail" "$log")"
    fi
}

control

# 1. the term is never read: the input that declares it stays MIDI and CLAP
arm no-read lv2/core/lv2_world.c 's/^    p->midi_in_mpe = midi_in_reads_mpe(p, pl);$/    p->midi_in_mpe = 0;/' \
    'FAIL .*midi-echo#mpe: the note input.s dialects 0x3 preferring 0x2 \(want 0x7 preferring 0x4\)'

# the face's own POST check (note_ports_get) removed, for the arms that must reach the test's check past it
nopost='/^    assert((info->supported_dialects \& info->preferred_dialect) != 0$/,/^           \&\& (info->preferred_dialect == CLAP_NOTE_DIALECT_MIDI_MPE) == (is_input \&\& l->midi_in_mpe));$/d'

# 2. the face ignores what was read: its POST check stops it; past that check, the test's
arm face-ignores lv2/clap/lv2_clap.c 's/^    if (is_input \&\& l->midi_in_mpe)$/    if (is_input \&\& l->midi_in_mpe \&\& 0)/' \
    'lv2_clap_test: lv2/clap/lv2_clap.c:[0-9]+: note_ports_get: Assertion .*preferred_dialect == CLAP_NOTE_DIALECT_MIDI_MPE'
arm face-ignores-past-post lv2/clap/lv2_clap.c "s/^    if (is_input \\&\\& l->midi_in_mpe)\$/    if (is_input \\&\\& l->midi_in_mpe \\&\\& 0)/; $nopost" \
    'FAIL .*midi-echo#mpe: the note input.s dialects 0x3 preferring 0x2 \(want 0x7 preferring 0x4\)'

# 3. the term read on the MIDI output instead of the input the notes reach
arm wrong-port lv2/core/lv2_world.c 's/(uint32_t)p->midi_in_port);$/(uint32_t)(p->midi_out_port >= 0 ? p->midi_out_port : p->midi_in_port));/' \
    'FAIL .*midi-echo#mpe-out: the note input.s dialects 0x7 preferring 0x4 \(want 0x3 preferring 0x2\)'

# 4. declared but not preferred: the host would still fold the zone (read_note_input takes the preferred dialect); the
#    face's POST check stops it, and past that check the test's
arm not-preferred lv2/clap/lv2_clap.c 's/^        info->preferred_dialect = CLAP_NOTE_DIALECT_MIDI_MPE;$/        info->preferred_dialect = CLAP_NOTE_DIALECT_MIDI;/' \
    'lv2_clap_test: lv2/clap/lv2_clap.c:[0-9]+: note_ports_get: Assertion .*preferred_dialect == CLAP_NOTE_DIALECT_MIDI_MPE'
arm not-preferred-past-post lv2/clap/lv2_clap.c "s/^        info->preferred_dialect = CLAP_NOTE_DIALECT_MIDI_MPE;\$/        info->preferred_dialect = CLAP_NOTE_DIALECT_MIDI;/; $nopost" \
    'FAIL .*midi-echo#mpe: the note input.s dialects 0x7 preferring 0x2 \(want 0x7 preferring 0x4\)'

if [ "$failures" -eq 0 ]; then
    echo "lv2 mpe sabotage ok"
    exit 0
fi
echo "lv2 mpe sabotage FAILED ($failures)"
exit 1
