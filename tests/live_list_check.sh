#!/usr/bin/env bash
# SPDX-License-Identifier: GPL-3.0-or-later
# Copyright (C) 2026 Pau Aliagas <linuxnow@gmail.com>
#
# The host walks the live instances, not the table: effects_idle, the state, remove-all, port-name and carrier walks go
# through LIVE_EACH_INSTANCE, and a slot's client is set in one place (effect_client_set) so the list cannot drift from
# the slots. The idle tick reaches the tool ids because the list holds them.
#
#   live_list_check.sh <src/effects.c>
set -eu
src=${1:?usage: live_list_check.sh <src/effects.c>}
fail=0

hdr=$(dirname "$src")/effects.h; [ -f "$hdr" ] || hdr=src/effects.h
limits=$(dirname "$hdr")/hosted_stage_limits.h; [ -f "$limits" ] || limits=include/omx-clap/hosted_stage_limits.h
grep -q '^#define OMX_HOSTED_STAGE_MAX_PLUGIN_INSTANCES *9990u\?\( \|$\)' "$limits" \
    && grep -q '^#define OMX_HOSTED_STAGE_MAX_TOOL_INSTANCES *10u\?\( \|$\)' "$limits" ||
    { echo "FAIL the instance counts of $limits are not those tests/live_list_test.c uses (9990 plugins, 10 tools)"; fail=1; }
grep -q 'MAX_INSTANCES.*OMX_HOSTED_STAGE_MAX_PLUGIN_INSTANCES.*OMX_HOSTED_STAGE_MAX_TOOL_INSTANCES' "$hdr" ||
    { echo "FAIL $hdr does not derive MAX_INSTANCES from hosted_stage_limits.h's declared fields"; fail=1; }

idle=$(sed -n '/^void effects_idle(void)/,/^}/p' "$src")
printf '%s\n' "$idle" | grep -q 'LIVE_EACH_INSTANCE(' || { echo "FAIL effects_idle does not walk the live list"; fail=1; }
printf '%s\n' "$idle" | grep -q 'MAX_\(PLUGIN_\)\?INSTANCES' && { echo "FAIL effects_idle walks the slot table"; fail=1; }

# the table is walked in two places only: the named-size reconcile (event driven, not per tick) and nowhere else
walks=$(grep -c 'for (.*< MAX_\(PLUGIN_\)\?INSTANCES' "$src" || true)
[ "$walks" -le 1 ] || { echo "FAIL $walks walks of the slot table in $src, at most the one reconcile"; grep -n 'for (.*< MAX_\(PLUGIN_\)\?INSTANCES' "$src"; fail=1; }

# the client of a slot is assigned in effect_client_set alone
assigns=$(grep -c -E '(->|\.)jack_client = ' "$src" || true)
[ "$assigns" -eq 1 ] || { echo "FAIL $assigns direct assignments of jack_client, want the one in effect_client_set"; grep -n -E '(->|\.)jack_client = ' "$src"; fail=1; }

[ "$fail" -eq 0 ] && echo "ok   the host walks the live instances, tool ids included, and sets a client in one place"
exit "$fail"
