#!/usr/bin/env bash
# SPDX-License-Identifier: GPL-3.0-or-later
# Copyright (C) 2026 Pau Aliagas <linuxnow@gmail.com>
#
# The chain's members under ThreadSanitizer (#104, make test-chain-host-tsan): tests/chain_host_e2e.sh's stress
# (CHAIN_HOST_STRESS rounds, the quantum changed all along, each change the head's buffer-size callback walking its
# members on JACK's thread while the control thread joins, moves, frees, adds and lets go of members and gives the
# chain another head, whose new client's thread-init callback names its thread for the members) on the host and the
# core built under ThreadSanitizer. g_chain_members orders every walk against every change and is the audio role's one
# lock, so no data race is reported whose accesses run in src/effects.c. Reports that are not this host's (PipeWire's
# own loop, whose recursive mutex reads as a double lock and whose queues it does not see ordered) are counted and left
# aside; nothing is suppressed.
#
# With `ports` one more kind is left aside, and counted by itself: one access is PipeWire's own mapping of the buffer
# (pw_memblock_map) with no frame of src/effects.c, which the library makes and then hands to the audio thread that
# reads it, and which it is not built to tell. A map this host called for is its own access and is reported.
#
# With `ports` the stress is tests/member_ports_e2e.py's instead: a chain whose members have ports of their own on one
# client (make test-member-ports-tsan), where JACK's threads also tell of the links and ask for the latencies.
#
#   chain_host_tsan.sh <the host built under ThreadSanitizer> <report directory> [ports]
#
# Exit 0 no race in src/effects.c; 1 one or more, the first ones printed.

set -u

here=$(cd "$(dirname "$0")" && pwd)
host=${1:?usage: chain_host_tsan.sh <host> <report dir> [ports]}
dir=${2:?usage: chain_host_tsan.sh <host> <report dir> [ports]}
stress=chain_host_e2e.sh
[ "${3:-}" != ports ] || stress=member_ports_e2e.py

mkdir -p "$dir"
rm -f "$dir"/report.*
TSAN_OPTIONS="halt_on_error=0 exitcode=0 log_path=$dir/report" OMX_CLAP_HOST=$host \
    CHAIN_HOST_STRESS=${CHAIN_HOST_STRESS:-40} MEMBER_PORTS_STRESS=${MEMBER_PORTS_STRESS:-40} "$here/$stress"
e2e=$?

# each data race report, its two accesses' stacks alone (up to the location, mutex and thread sections): one of
# src/effects.c's when a frame there is in them. With `ports`, one whose other access is PipeWire's own map is a line
# "MAPPED" instead (above)
ours=$(cat "$dir"/report.* 2>/dev/null | awk -v ports="${3:-}" '
    /^WARNING: ThreadSanitizer: data race/ { in_race = 1; access = 1; text = $0 "\n"; mine[1] = mine[2] = map[1] = map[2] = 0; next }
    in_race && /^  (Location|Mutex|Thread) / { access = 0 }
    in_race && access && /^  Previous / { access = 2 }
    in_race && access { text = text $0 "\n"; if ($0 ~ /src\/effects\.c:/) mine[access] = 1; if ($0 ~ / pw_memblock_map /) map[access] = 1 }
    in_race && /^SUMMARY: ThreadSanitizer/ {
        in_race = 0
        if (!mine[1] && !mine[2]) next
        if (ports == "ports" && ((map[1] && !mine[1]) || (map[2] && !mine[2]))) print "MAPPED"
        else printf "%s%s\n----\n", text, $0 }')
mapped=$(printf '%s\n' "$ours" | grep -c '^MAPPED$')
ours=$(printf '%s\n' "$ours" | grep -v '^MAPPED$')
races=$(cat "$dir"/report.* 2>/dev/null | grep -c '^SUMMARY: ThreadSanitizer: data race')
other=$(cat "$dir"/report.* 2>/dev/null | grep '^SUMMARY: ThreadSanitizer' | grep -v -c 'data race')
found=$(printf '%s' "$ours" | grep -c '^SUMMARY: ThreadSanitizer')

if [ "$found" -ne 0 ]; then
    printf '%s\n' "$ours" | head -60
    echo "FAIL ThreadSanitizer reports $found data race(s) in src/effects.c: $(printf '%s\n' "$ours" | grep -m 1 '^SUMMARY' | sed 's/^SUMMARY: ThreadSanitizer: //')"
    exit 1
fi
if [ "$e2e" -ne 0 ]; then
    echo "FAIL the stress itself failed under ThreadSanitizer"
    exit 1
fi
[ "${3:-}" != ports ] || echo "     $mapped data race(s) with PipeWire's own map of a buffer left aside"
echo "ok   ThreadSanitizer reports no data race in src/effects.c ($((races - mapped)) data race(s) and $other other report(s) outside it left aside)"
