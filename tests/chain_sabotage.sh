#!/usr/bin/env bash
# SPDX-License-Identifier: GPL-3.0-or-later
# Copyright (C) 2026 Pau Aliagas <linuxnow@gmail.com>
#
# The sabotage of the chain's guards (#311, docs/chain.md): each arm copies the
# sources into build/sabotage-chain-<arm>, breaks one guard of src/clap_chain.c
# there with one sed, builds tests/clap_chain_test in that copy and runs it (or
# tests/clap_chain_tsan, under ThreadSanitizer, for the guard only a race shows).
# The arm holds when the test goes red on the check that names the guard; an arm
# whose test stays green, goes red on something else, or whose sed changed
# nothing fails the run. Nothing outside build/sabotage-chain-* is touched.
#
# CHAIN_SABOTAGE_JOBS: make's parallel jobs in each copy (default 4)

set -u

root=$(cd "$(dirname "$0")/.." && pwd)
jobs=${CHAIN_SABOTAGE_JOBS:-4}
failures=0
file=src/clap_chain.c

# arm <name> <sed expression> <the FAIL line's text> [<test>: clap_chain_test, or clap_chain_tsan whose red is
# ThreadSanitizer's SUMMARY line]
arm() {
    local name=$1 expr=$2 fail=$3 test=${4:-clap_chain_test} dir log
    dir=$root/build/sabotage-chain-$name
    log=$dir.log
    rm -rf "$dir"
    mkdir -p "$dir"
    cp -r "$root/src" "$root/lv2" "$root/include" "$root/tests" "$root/data" "$root/Makefile" "$root/VERSION" "$dir/"
    # what the worktree built is not the copy's: everything is built again from the sabotaged sources
    make -s -C "$dir" clean >/dev/null 2>&1
    sed -i -e "$expr" "$dir/$file"
    if cmp -s "$root/$file" "$dir/$file"; then
        echo "FAIL $name: the sed left $file as it was"
        failures=$((failures + 1))
        return
    fi
    # the copy's libomx-clap and nothing else: make exports LD_LIBRARY_PATH as the worktree, whose library is the
    # one not broken and wins over a test's RUNPATH
    if (cd "$dir" && make -j"$jobs" "tests/$test" tests/fake.clap tests/fake_compressor.clap \
            && TSAN_OPTIONS=halt_on_error=1 LD_LIBRARY_PATH=$dir "./tests/$test" "$dir/tests/fake.clap" "$dir/tests/fake_compressor.clap") >"$log" 2>&1; then
        echo "FAIL $name: survived, the test stays green with $file broken (log $log)"
        failures=$((failures + 1))
    elif ! grep -q -E "^(FAIL|SUMMARY: ThreadSanitizer:) .*$fail" "$log"; then
        echo "FAIL $name: red, but not on \"$fail\" (log $log)"
        tail -5 "$log" | sed 's/^/     /'
        failures=$((failures + 1))
    else
        echo "ok   $name: red as expected: $(grep -m 1 -E "^(FAIL|SUMMARY: ThreadSanitizer:) .*$fail" "$log")"
    fi
}

# 1. a bypassed member is not in the walk: built into the plan anyway, it is called and its output reaches the chain's
arm bypass-walk '/^static void publish/,/^}/s/const int runs = !slot->bypass;/const int runs = 1;/' \
    'the bypassed members are never called'

# 2. a bypassed member adds no latency: counted anyway
arm bypass-latency '/^static uint32_t latency_sum/,/^}/s/if (!chain->slot\[i\]\.bypass)$/if (1)/' \
    'and add no latency'

# 3. the latency is the members' sum: the last member's alone
arm latency-sum 's/sum += chain->slot\[i\]\.latency;/sum = chain->slot[i].latency;/' \
    'the chain.s latency is the sum'

# 4. a change of the latency is told: never
arm latency-told '/^static int latency_update/,/^}/s/return chain->latency_changed != NULL;/return 0;/' \
    'told'

# 5. a removal closes the chain around the member: the walk is not published again, the removed member still runs
arm remove-close '/^int omx_clap_chain_remove/,/^}/s/^    publish(chain);$/    (void)0;/' \
    'the chain built without it, bit for bit'

# 6. a cycle as long as the blocks runs, a longer one passes: the bound one frame short
arm long-bound 's/if (frames > OMX_CLAP_CHAIN_FRAMES_MAX)/if (frames >= OMX_CLAP_CHAIN_FRAMES_MAX)/' \
    'the blocks. length, runs the members'

# 7. a longer cycle passes dry: its input never reaches its output
arm long-dry '/if (frames > OMX_CLAP_CHAIN_FRAMES_MAX)/,/return OMX_CLAP_CHAIN_PASSED;/s/^        pass_dry(inputs, n_in, outputs, n_out, frames);$/        (void)0;/' \
    'its input is its output, dry'

# 8. the two blocks alternate: one block for every member, each in place on the block before it
arm blocks-alternate 's/chain->block\[s & 1u\]/chain->block[0]/' \
    'no member is handed its input as its output'

# 9. a structure of another ABI or size is refused: read and written as if it were this header's
arm abi-refusal 's/return abi == OMX_CLAP_CHAIN_ABI/return 1 || abi == OMX_CLAP_CHAIN_ABI/' \
    'of another ABI'

# 10. a change waits for the cycle that may still read the old plan before the next change builds into it: without the
# wait, the control thread writes the plan a cycle reads, a race ThreadSanitizer names in publish
arm publish-wait '/^static void publish/,/^}/{/while (atomic_load(&chain->in_cycle) != 0u)/d; /usleep(OMX_HOSTED_STAGE_UNPUBLISH_POLL_US);/d}' \
    'data race .* in publish' clap_chain_tsan

# 11. a new order is published: never, the cycles run the old one
arm order-publish '/^int omx_clap_chain_order/,/^}/s/^    publish(chain);$/    (void)0;/' \
    'the chain is the members in series in that order'

# 12. a new order is one walk: the walk without the last member published first, as a removal and an add would
arm order-one-walk '/^int omx_clap_chain_order/,/^}/s/^    memcpy(chain->slot, slot, n \* sizeof(slot\[0\]));$/    chain->count--;\n    publish(chain);\n    chain->count++;\n&/' \
    'a move by one order: [1-9][0-9]* of'

# 13. a mono output feeds every channel of a wider input: the copy to the channels after the first dropped
arm mono-to-stereo '/^static void match_width/,/^}/s/^        for (c = 0; c < m; c++)$/        for (c = 0; c < 1u; c++)/' \
    'mono -> stereo reaches both outputs'

# 14. a stereo output is folded into a mono input: the channels after the first dropped from the fold
arm stereo-to-mono '/^static void match_width/,/^}/s/^        for (k = 1; k < n; k++)$/        for (k = 1; k < 1u; k++)/' \
    'stereo -> mono is the fold'

# 15. a member of no channel in heads a chain (#300, an instrument): the old refusal of a source back
arm source-head '/^int omx_clap_chain_add/,/^}/s/^    if (slot.in_channels > chain->channels/    if (slot.in_channels == 0 || slot.in_channels > chain->channels/' \
    'a member of no channel in .an instrument. heads the chain'

# 16. a cycle of no input port runs: the old refusal of n_in 0 back
arm source-no-input '/^int omx_clap_chain_process_ports/,/^}/s/|| n_in > chain->channels/|| n_in == 0 || n_in > chain->channels/' \
    'a cycle of no input port runs'

# 17. a source's output is summed with what reaches it: the sum dropped, a second instrument replaces the first
arm source-sum '/^static void run_source/,/^}/s/to\[c\]\[i\] += chain->match\[c\]\[i\];/(void)0;/' \
    'two instruments layered'

# 18. a mono source after a stereo walk keeps it stereo: summed at the source's own width, the stereo walk is folded into mono
arm source-wider '/^static void publish/,/^}/s/width > slot->out_channels ? width : slot->out_channels;/0 ? width : slot->out_channels;/' \
    'a mono layer after a stereo one keeps the walk stereo'

# 19. a chain headed by a source hears no input of its caller's: matched into it as any first member's
arm source-no-caller-input 's/width = plan->in_channels ? n_in : 0;/width = n_in;/' \
    'the chain.s input is not heard ahead of a source head'

# 20. a fold is the mean of the channels: summed at unity, a sound alike on both gains 6.02 dB. The arm breaks the gain
# and, with it, the contract that restates it (match_width's POST, which a debug build would trip before the test
# speaks), so the test is what catches the wrong level
arm fold-unity '/^static float fold_gain/,/^}/s|gain = 1.0f / (float)n;|gain = 1.0f;|; /^static void match_width/,/^}/s|OMXC_RT_POST(fabsf(gain \* (float)n - 1.0f) < 1e-6f);|OMXC_RT_POST(1);|' \
    'a tone alike on both channels of two keeps its level: 6.02 dB'

# 21. the mean is of as many channels as there are: the half of a stereo signal for any width (the same contract broken)
arm fold-half-always '/^static float fold_gain/,/^}/s|gain = 1.0f / (float)n;|gain = 0.5f;|; /^static void match_width/,/^}/s|OMXC_RT_POST(fabsf(gain \* (float)n - 1.0f) < 1e-6f);|OMXC_RT_POST(1);|' \
    'a tone alike on four channels keeps its level: 6.02 dB'

# 22. two signals that meet at one input are a plain sum: folded as the channels of one, each is halved
arm source-plain-sum '/^static void run_source/,/^}/s/to\[c\]\[i\] += chain->match\[c\]\[i\];/to[c][i] = 0.5f * (to[c][i] + chain->match[c][i]);/' \
    'two mono sources that meet are a plain sum'

if [ "$failures" -ne 0 ]; then
    echo "FAIL chain sabotage: $failures arm(s) did not hold"
    exit 1
fi
echo "ok   chain sabotage: every guard seen red"
