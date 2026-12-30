#!/usr/bin/env bash
# SPDX-License-Identifier: GPL-3.0-or-later
# Copyright (C) 2026 Pau Aliagas <linuxnow@gmail.com>
#
# The sabotage of the host's chain guards (#104, docs/chain.md): each arm breaks one guard of src/effects.c, src/main.c
# or src/clap_chain.c with one sed in a copy of the built tree, build/sabotage-chain-host-<arm>, rebuilds there only
# what the broken source reaches, and runs make test-chain-host in that copy. The arm holds when the test goes red on the check that names the guard;
# an arm whose test stays green, goes red on something else, whose sed changed nothing, whose copy does not build, or
# whose test is stopped twice at its bound fails the run. Each test runs in a PipeWire and a network of its own, so the
# arms run side by side. Two controls run with them and must stay green: a copy with nothing broken (the copy and its
# rebuild are sound, so a red arm is red on its break) and tests/chain_host_stall.sh (a host that stops answering ends
# its run, so no arm waits out its bound on a dead host). Nothing outside build/*-chain-host-* is touched.
#
# CHAIN_SABOTAGE_PARALLEL: the arms run at once (default: the processors, at least 2); CHAIN_SABOTAGE_JOBS: make's
# parallel jobs in each copy's rebuild (default 2); CHAIN_SABOTAGE_ARMS: the arms, drills and controls to run, by name, space-separated (default every one);
# CHAIN_SABOTAGE_ARM_SECONDS: how long one arm's test may run before it is stopped (default 300; an arm runs in about
# two minutes): a stopped arm is tried once more, and a second stop fails it as hung

set -u

root=$(cd "$(dirname "$0")/.." && pwd)
jobs=${CHAIN_SABOTAGE_JOBS:-2}
limit=${CHAIN_SABOTAGE_ARM_SECONDS:-300}
parallel=${CHAIN_SABOTAGE_PARALLEL:-$(nproc 2>/dev/null || echo 2)}
[ "$parallel" -ge 2 ] 2>/dev/null || parallel=2
verdicts=$root/build/chain-host-sabotage.verdicts
started=$(date +%s)

# bounded <log> <red> <command...>: the command with its output in <log>, ended as soon as a line matches <red> (an
# arm is judged by that line alone, and a broken host may take minutes over the lines after it; "" for none), stopped
# after $limit seconds and run once more if it was; its status, 124 when both runs were stopped
bounded() {
    local log=$1 red=$2 rc pid
    shift 2
    for _ in 1 2; do
        timeout --kill-after=10 "$limit" "$@" >"$log" 2>&1 &
        pid=$!
        while [ -n "$red" ] && kill -0 "$pid" 2>/dev/null; do
            if grep -q -E "$red" "$log"; then
                kill "$pid" 2>/dev/null
                wait "$pid"
                return 1
            fi
            sleep 0.5
        done
        wait "$pid"
        rc=$?
        [ "$rc" -eq 124 ] || [ "$rc" -eq 137 ] || return "$rc"
        echo "     stopped after ${limit}s: $log"
    done
    return 124
}

# an arm or drill CHAIN_SABOTAGE_ARMS names, or every one when it names none
picked() { [ -z "${CHAIN_SABOTAGE_ARMS:-}" ] || [[ " $CHAIN_SABOTAGE_ARMS " == *" $1 "* ]]; }

# the tools the tests run beside the host: one missing turns every arm that needs it red on no check of its own
for tool in jack_lsp unshare ip; do
    command -v "$tool" >/dev/null 2>&1 || { echo "FAIL chain host sabotage: $tool is not installed, which every arm that runs a private server needs"; exit 1; }
done

# the tree every copy starts from, built once: the host, its libraries and every program and plugin the tests run
(cd "$root" && make -j"$(nproc 2>/dev/null || echo 2)" omx-clap-host tests/jack_identity tests/jack_latency_probe tests/jack_synth_probe tests/fake.clap \
    tests/fake_synth.clap tests/fake_compressor.clap tests/fault-14.clap tests/fake_state.clap tests/fault-0.clap) >"$root/build/chain-host-sabotage.base.log" 2>&1 \
    || { echo "FAIL chain host sabotage: the tree does not build (log $root/build/chain-host-sabotage.base.log)"; exit 1; }
rm -rf "$verdicts"
mkdir -p "$verdicts"

# copy <dir> <file> <sed expression>: the built tree into <dir> with its times kept, so make rebuilds there only what
# the sed reaches; 1 when the sed changed nothing (said)
copy() {
    local dir=$1 file=$2 expr=$3
    rm -rf "$dir"
    mkdir -p "$dir/build"
    tar -C "$root" --exclude=./.git --exclude=./build -cf - . | tar -C "$dir" -xf -
    cp -p "$root/build/x11-choice" "$dir/build/" 2>/dev/null
    sed -i -e "$expr" "$dir/$file"
    if cmp -s "$root/$file" "$dir/$file"; then
        echo "FAIL $name: the sed left $file as it was"
        return 1
    fi
}

# rebuilt <dir> <log> <targets...>: the copy's rebuild; a copy that does not build is never counted as caught
rebuilt() {
    local dir=$1 log=$2
    shift 2
    (cd "$dir" && make -j"$jobs" "$@") >"$log" 2>&1 && return 0
    echo "FAIL $name: the broken copy does not build, which proves nothing (log $log)"
    grep -m 3 -E 'error' "$log" | sed 's/^/     /'
    return 1
}

# run <name> <function> <args...>: the function in the background, its verdict in $verdicts, at most $parallel at once
order=0
run() {
    local name=$1
    shift
    picked "$name" || return 0
    while [ "$(jobs -rp | wc -l)" -ge "$parallel" ]; do wait -n; done
    order=$((order + 1))
    ( name=$name; "$@" ) >"$verdicts/$(printf '%03d' "$order").$name" 2>&1 &
}

# arm <name> <file> <sed expression> <the FAIL line's text> [<make target>: test-chain-host]
arm() { run "$1" arm_body "$@"; }
arm_body() {
    local file=$2 expr=$3 fail=$4 target=${5:-test-chain-host} dir log rc
    dir=$root/build/sabotage-chain-host-$name
    log=$dir.log
    copy "$dir" "$file" "$expr" || return
    rebuilt "$dir" "$log.build" omx-clap-host || return
    bounded "$log" "^FAIL .*$fail" env -C "$dir" LD_LIBRARY_PATH="$dir" make "$target"
    rc=$?
    if [ "$rc" -eq 0 ]; then
        echo "FAIL $name: survived, the test stays green with $file broken (log $log)"
    elif [ "$rc" -eq 124 ]; then
        echo "FAIL $name: hung twice, stopped after ${limit}s each (log $log)"
        tail -5 "$log" | sed 's/^/     /'
    elif ! grep -q -E "^FAIL .*$fail" "$log"; then
        echo "FAIL $name: red, but not on \"$fail\" (log $log; status $rc)"
        grep -E "^FAIL" "$log" | head -5 | sed 's/^/     /'
        # a run that ended with no FAIL line of its own (a test that did not start, a crash) names its last lines
        grep -q -E "^FAIL" "$log" || tail -8 "$log" | sed 's/^/     | /'
    else
        echo "ok   $name: red as expected: $(grep -m 1 -E "^FAIL .*$fail" "$log")"
    fi
}

# drill <name> <file> <sed expression> <fault>: one JACK call made to fail for one instance in a copy of the sources,
# and tests/chain_host_e2e.sh's drill CHAIN_HOST_FAULT=<fault> run on it, which must stay GREEN: a line JACK fails part
# way answers the error, frees no instance and runs the chain its read-back names, a refused one changes nothing
drill() { run "$1" drill_body "$@"; }
drill_body() {
    local file=$2 expr=$3 fault=$4 dir log
    dir=$root/build/drill-chain-host-$name
    log=$dir.log
    copy "$dir" "$file" "$expr" || return
    rebuilt "$dir" "$log.build" omx-clap-host || return
    if bounded "$log" "" env -C "$dir" LD_LIBRARY_PATH="$dir" CHAIN_HOST_FAULT="$fault" ./tests/chain_host_e2e.sh \
        && grep -q -E "^ok   .*answers the error" "$log"; then
        echo "ok   drill $name: $(grep -m 1 -E "^ok   .*answers the error" "$log" | sed 's/^ok   //'), every instance kept"
    else
        echo "FAIL drill $name: a line JACK fails part way is not answered as it should be (log $log)"
        grep -E "^FAIL" "$log" | head -5 | sed 's/^/     /'
    fi
}

# keep <name> <file> <sed expression> <a line the log must show>: a hold put in a copy of the sources, and make
# test-chain-host run on it, which must stay GREEN and show that line
keep() { run "$1" keep_body "$@"; }
keep_body() {
    local file=$2 expr=$3 ok=$4 target=${5:-test-chain-host} dir log
    dir=$root/build/keep-chain-host-$name
    log=$dir.log
    copy "$dir" "$file" "$expr" || return
    rebuilt "$dir" "$log.build" omx-clap-host || return
    if bounded "$log" "" env -C "$dir" LD_LIBRARY_PATH="$dir" make "$target" && grep -q -E "$ok" "$log"; then
        echo "ok   keep $name: green with the hold: $(grep -m 1 -E "$ok" "$log")"
    else
        echo "FAIL keep $name: red with the hold (log $log)"
        grep -E "^FAIL" "$log" | head -5 | sed 's/^/     /'
    fi
}

# the controls: a copy with nothing broken but a comment, built and run as every arm is, green; and a host that stops
# answering, whose run ends on its own and names the line
keep control src/effects.c '1s|^|/* a copy built and run as every arm is, nothing broken */\n|' '^chain host: 0 failed$'
stall_body() {
    if bounded "$root/build/stall-chain-host.log" "" env -C "$root" ./tests/chain_host_stall.sh; then
        echo "ok   stall: $(grep -m 1 '^ok   a chain host that stops answering' "$root/build/stall-chain-host.log" | sed 's/^ok   //')"
    else
        echo "FAIL stall: a chain host that stops answering does not end its run as it should (log $root/build/stall-chain-host.log)"
        grep -E "^FAIL" "$root/build/stall-chain-host.log" | head -5 | sed 's/^/     /'
    fi
}
run stall stall_body

# 1. a member that joins closes its client, so the chain is one node: left open
# an instrument heads a chain (#300): a member of no main input refused again, as it was
arm instrument-head src/effects.c '/^static int member_fits/,/^}/s/^    else if (effect->in_ports > width/    else if (effect->in_ports == 0u)\n        snprintf(why, CHAIN_WHY_MAX, "has no main input");\n&/' \
    'chain 7 10 11 -> resp -902' test-chain-instrument

# an instrument after the head hears the chain's notes, the head's midi_in: never fed them
arm instrument-notes src/effects.c 's/(effect->midi_port || (t_chain_notes \&\& effect->clap->note_inputs \&\& chain_source(effect)))/(effect->midi_port)/' \
    'the second synth alone .the head bypassed., fed the head.s notes: velocity 100' test-chain-instrument

# an instrument that declares an audio input is handed silence there: handed the walk instead
arm instrument-silence src/effects.c '/^static void chain_stage_source/,/^}/s/chain_stage(ctx, g_silence_ports, outputs, frames);/chain_stage(ctx, inputs, outputs, frames);/' \
    'synth . synth-in .an instrument with an input. -> gain x 0.1: velocity 100' test-chain-instrument

# the head of a chain hears its own input ports, as alone (#310): the head taken as a layer, handed silence
arm instrument-head-input src/effects.c 's/const int layer = effect != head \&\& chain_source(effect);/const int layer = chain_source(effect);/' \
    'synth-in heading a chain of one .place=chain.: the input heard before any note' test-chain-instrument

arm one-node src/effects.c '/^static int chain_join/,/^}/s/^        jack_client_close(effect->jack_client);$/        (void)0;/' \
    'chain 7 10 11 12: one node'

# 2. the head's cycle runs the chain: the head alone instead
arm chain-run src/effects.c 's/(chain = atomic_load_explicit(&effect->chain_run, memory_order_relaxed)))/(chain = NULL))/' \
    'p1 left: the chain against the series'

# 3. the head's ports report the members' sum: the head's own latency instead
arm latency-sum src/effects.c '/^static void chain_latency_changed/,/^}/s/^    atomic_store_explicit(&chain->head->latency_run, frames, memory_order_relaxed);$/    (void)frames;/' \
    'p1: the latency to the last output'

# 4. a member the line leaves out leaves the walk: kept in it
arm left-out src/effects.c '/^int effects_chain/,/^}/s/^        if (i < n)$/        if (1)/' \
    'chain 7 10 12: two nodes'

# 5. a member that leaves gets a client of its own back: the client made for it never taken
arm client-back src/effects.c 's/^        if (client_take(leaving\[j\], \&own\[j\]) != SUCCESS)$/        if (0)/' \
    '(chain 7 10 12: two nodes|pass has its ports again)'

# 6. the head's removal gives the other members a client of their own first: its client closed under them
arm head-remove src/effects.c 's/^        if (effect->chain)$/        if (0)/' \
    'remove 12: pass alone in its own client'

# 7. members of different widths share a chain (#232): the old rule, one width end to end, put back
arm width src/effects.c '/^static int member_fits/,/^}/s/^    else if (effect->in_ports > width || effect->out_ports > width)$/    else if (effect->in_ports != head->out_ports || effect->out_ports != head->out_ports)/' \
    'chain: chain 10 18 19 -> '

# 7b. and the library's walk is at least stereo: a mono head's walk only as wide as the head, the stereo member refused
# by the library when it would join
arm walk-width src/effects.c '/^static uint32_t walk_width/,/^}/s/^    uint32_t width = 2u;$/    uint32_t width = 1u;/' \
    'chain 10 18 19, mono head and stereo member, forms'

# 7c. a mono head's node has the outputs its stereo last member writes: none registered past the head's own
arm outputs-wide src/effects.c '/^static void chain_outputs/,/^}/s/^    head_outputs_set(chain->head, last->out_ports);$/    (void)last;/' \
    'the mono head.s node has out and out_2'

# 8. a member with a note port is no refusal (#400): the refusal of the first version taken back
arm note-port src/effects.c 's/^        \/\/ every member.s main output of one channel or more, its main ports no wider than the head.s walk; a member of$/        if (i > 0 \&\& (effect->midi_port || effect->midi_out_port))\n            return ERR_INVALID_OPERATION;\n&/' \
    'chain: chain 9 15 13 -> '

# 8b. and the member gets its note port again in a client of its own: the client made ready for it registers none
arm note-port-back src/effects.c 's/\&\& note_port_register(effect, own->client, \&own->midi_in) != 0)/\&\& 0)/' \
    '13 has its note port again'

# 9. a member of another chain: taken into this one as well
arm other-chain src/effects.c 's/if (effect->chain \&\& effect->chain != chain)/if (0)/' \
    'chain 8 15 10 -> '

# 12. a member's auxiliary ports are on the head's client, under the name it has alone too, and leave with it
arm aux-port src/effects.c 's/^        aux_ports_on_head(effect, head->jack_client);$/        ;/' \
    'the side chain of member 16 is'
arm aux-connect src/effects.c "/^        if (len \&\& client_borrowed(effect) /{N;s/.*/        if (0)/}" \
    'connect effect_10:out_1 effect_16:aux_in_1_1'
arm aux-leave src/effects.c '/^static void chain_extract/,/^}/s/^        aux_ports_off_head(effect, chain->head->jack_client);$/        ;/' \
    'and the head.s client no longer holds it'

# 13. a move takes the line's order: the kept members' order never published, the walk left in the old one
arm move src/effects.c 's/^    if (j < n_kept \&\& (ret = chain_order(chain, kept, n_kept)) != 0)$/    if (0)/' \
    'p5b left: comp moved after gain'

# 14. a member's own bypass reaches it in the chain: a bypass that reaches a chain's head alone
arm member-bypass src/effects.c 's/^    omx_clap_host_bypass(g_effects\[effect_id\]\.clap, value);$/    if (!g_effects[effect_id].chain || g_effects[effect_id].chain->head == \&g_effects[effect_id])\n        omx_clap_host_bypass(g_effects[effect_id].clap, value);/' \
    'p2b left: gain, a member, bypassed in both'

# 15. the members' walk on JACK's thread and every change of the members are ordered by g_chain_members. The probe, in
# a copy only: a change that holds the lock (chain_extract, step 7's remove of a member) names a block size for its head
# as the buffer-size callback does, from its own thread, which is a try of a held mutex; the walk must leave that size
# to the control thread (resize_named kept). With the lock gone the walk runs under the change and the size is consumed:
# the host logs a FAIL line and the e2e's last step names it. No timing: the try and the hold are on one thread, so
# the arm turns red on every run, where ThreadSanitizer saw the race only when the stress happened to meet it.
lock_probe='/^static void chain_extract(chain_t \*chain, effect_t \*effect)$/i\
static void lock_probe(chain_t *chain)\
{\
    effect_t *head = atomic_load_explicit(&chain->members[0], memory_order_relaxed);\
\
    if (!head || !head->jack_client || atomic_load_explicit(&head->chain_run, memory_order_relaxed) != chain)\
        return;\
    chain_followers_each(head, jack_get_buffer_size(head->jack_client));\
    if (!atomic_load_explicit(&head->resize_named, memory_order_acquire))\
        fprintf(stderr, "%s%c", "FAIL a block size named while a change held g_chain_members was walked under it", 10);\
}\

/^static void chain_extract(/,/^}/s/^    \(pthread_mutex_lock(&g_chain_members);\|(void)0;\)$/&\n    lock_probe(chain);/'

# the probe alone, the lock kept: green, so the arms below are red on the lock and not on the probe
keep lock-probe src/effects.c "$lock_probe" '^ok   the hosts logged no FAIL line'

# the lock gone at every site
arm lock src/effects.c 's/^\( *\)pthread_mutex_\(un\)\{0,1\}lock(\&g_chain_members);$/\1(void)0;/;s/pthread_mutex_trylock(\&g_chain_members) == 0/1/'"
$lock_probe" 'walked under it'

# 15a. the same, one site: the walk on JACK's thread (chain_followers_each) takes the try as had, every other site kept
lock_site() {
    arm "lock-$1" src/effects.c "/^static [a-z_ ]*\\<$1(/,/^}/{s/^\\( *\\)pthread_mutex_\\(un\\)\\{0,1\\}lock(\\&g_chain_members);\$/\\1(void)0;/;s/pthread_mutex_trylock(\\&g_chain_members) == 0/1/}
$lock_probe" 'walked under it'
}
for site in chain_followers_each; do lock_site "$site"; done

# 15b. that size is applied once the change has let the lock go: after the tick's reconcile no head still holds one,
# looked for in the same copy. The bit of its slot not set, the reconcile never looks at it
applied_probe=$lock_probe'
/^void effects_idle(void)/,/^}/s/^    racks_tick();$/    LIVE_EACH_INSTANCE(i)\n        if (atomic_load(\&g_effects[i].resize_named) \&\& !atomic_load(\&g_named_pending))\n            fprintf(stderr, "%s%c", "FAIL a block size named under a change was left", 10);\n&/'
keep applied-probe src/effects.c "$applied_probe" '^ok   the hosts logged no FAIL line'
arm named-slot src/effects.c "/^static void chain_followers_each/,/^}/s/^        atomic_fetch_or(&g_named_slots.*\$/        (void)0;/
$applied_probe" 'a block size named under a change was left'

# 16. a client's thread on its instance's audio role from its first cycle, named with no lock: the cycle's store into
# the slot gone (cycle_thread_name, which names the thread that runs the cycle, never the thread-init callback's, #8),
# so the plugin runs off the role in its own client (pass says so)
arm slot src/effects.c '/^static inline void cycle_thread_name(effect_t \*effect)$/,/^}$/s/^        atomic_store_explicit(&effect->thread_named, self, memory_order_release);$/        (void)0;/' \
    'pass ran on the audio role from its first cycle'

# 16b. and a member on its head's thread: a joining member's role left on its own slot, not its head's, so the head's
# cycle runs it off the role
arm member-slot src/effects.c '/^static int chain_insert(/,/^}$/s/^        omx_clap_host_name_slot(effect->clap, &head->thread_named);$/        (void)0;/' \
    'pass ran on the audio role from its first cycle'

# 17. JACK's thread never waits on g_chain_members: every add holds it from before its client's jack_activate until that
# client's thread-init callback has returned, polling with a sleep, as a resize holds its lock across its poll
# and the plugin's activate. A callback that waits on the lock never returns while it is held, so the add gives
# up after 10 s and answers -202 (the bound only ends a red run; a callback that does not wait returns at once, so the
# outcome does not hang on timing); every add answering, and the whole test green, is the callback returning with the
# lock held
keep role-hold src/effects.c '/^static void jack_thread_init(void \*arg)$/,/^}$/s/^}$/    atomic_store(\&g_role_hold_returns, 1);\n}/;s/^static void jack_thread_init(void \*arg)$/static _Atomic int g_role_hold_returns;\n\n&/;/^int effects_add(/,/^}$/s/^    if (jack_activate(effect->jack_client) != 0)$/    int held_polls = 0;\n\n    pthread_mutex_lock(\&g_chain_members);\n    atomic_store(\&g_role_hold_returns, 0);\n    if (jack_activate(effect->jack_client) == 0)\n        while (!atomic_load(\&g_role_hold_returns) \&\& held_polls++ < 10000)\n            usleep(1000);\n    pthread_mutex_unlock(\&g_chain_members);\n    if (!atomic_load(\&g_role_hold_returns))\n        fprintf(stderr, "role hold: the thread-init callback did not return with the lock held\\n");\n    if (!atomic_load(\&g_role_hold_returns))/' \
    '^chain host: 0 failed$'

# 18. a chain whose members have ports of their own (chain_ports, tests/member_ports_e2e.py)
ports() { arm "ports-$1" src/effects.c "$2" "$3" test-member-ports; }
# the order is that of the links: the members left in the order they arrived
ports order 's/^    rack_order(feeds, n, place);$/&\n    for (i = 0; i < n; i++)\n        place[i] = i;/' "the walk.s order is"
# and the walk itself takes it, not only the read-back: the library never told
ports walk '/^static int chain_order/,/^}/s/^    ret = omx_clap_chain_order(chain->walk, ids, n);$/    ret = chain->member_ports ? 0 : omx_clap_chain_order(chain->walk, ids, n);/' \
    'against-the-order-added: output 1'
# a side chain is a link as any other: the auxiliary outputs read, but only links to a main input counted
ports side '/^static void rack_links/,/^}/s/^                for (k = 0; member \&\& k < n; k++)$/                for (k = strstr(peers[p], "aux_in") ? n : 0; member \&\& k < n; k++)/' "the side chain.s giver runs first"
# JACK's figure for a port fed from inside is the one before the call: taken as it is
ports latency '/^static void rack_port_range/,/^}/s/^    if (inside)$/    if (inside \&\& !range)/' 'latency of effect_'
# nor is a member's figure read back within the call, PipeWire takes it after it: the members after it told nothing
ports latency-pass 's/^    effect->rack_range\[mode\] = total;$/    (void)0;/' 'latency of effect_'
# the client's name is taken as it is or not at all: JACK let to give another
ports exact 's/JackNoStartServer | JackUseExactName, \&status, NULL, 0/JackNoStartServer, \&status, NULL, 0/' 'fake_compressor.*10 -> resp 10, not resp -201'
# the client opened ahead of the first add: left to the add, and left open when the add is told of another chain
ports ahead '/^int effects_chain_expect/,/^}/s/^        rack_open_begin(rack);$/        (void)0;/' "the first member.s chain_expect opens the client"
ports ahead-left '/^int effects_chain_expect/,/^}/s/^        rack_close_empty(before);$/        (void)0;/' 'an add told of another chain leaves no client open'
# and opened in the line itself, which then waits for the sound server; or the one that was opening left to nobody
ports ahead-beside '/^static void rack_open_begin/,/^}/s/^    if (pthread_create(.*$/    if (0)/' "chain_expect answers while the client.s open waits"
# (jackd's libjack frees the clients of a server that ended and writes to its socket; PipeWire's does neither, so its
# server cannot show the guards of the rate and the kept client)
# a server that ends while the host has no client but the one that opened there: SIGPIPE left as it is on this thread
ports ended-pipe '/^static void rack_open_begin/,/^}/s/^    sigpipe_blocked();$/    (void)0;/' "SIGPIPE is blocked on the control thread"
# the clients of an ended server while the chain's opens, which frees them: asked for the rate, used by a command
[ "${JACK_SERVER:-pipewire}" != jackd ] || ports ended-rate '/^static double rate_known(/,/^}/s/^    if (g_opening.chain)$/    if (0)/' "nor one whose clients of the ended server"
ports ended-command '/^void effects_command(/,/^}/{s/^    rack_opening_settle();$/    (void)0;/;s/^    OMXC_POST.*$//}' "a command that uses a client waits for the one that opens"
# chain_ports said again: made to wait as any other line is, and one that changes the declaration made to pass as well
ports again-waits '/^void effects_command(/,/^}/s/, OMX_VERB_CHAIN_PORTS " " };$/ };/' "chain_ports 18 member again does not wait for the client that opens"
ports changed-passes '/^static void rack_close_empty(/,/^}/s/^    rack_opening_settle();$/    (void)0;/' "chain_ports 18 member changed waits for the client that opens"
# a kept client whose server ends as the open begins (held 1 s here) is freed by it: closed again after it. The hold alone
# is green
KEPT_HELD='/^static void \*rack_opening(/,/^}/s/^    client = open_as/    if (g_kept_client) usleep(1000000);\n&/'
[ "${JACK_SERVER:-pipewire}" != jackd ] || keep ended-kept-held src/effects.c "$KEPT_HELD" 'member_ports_e2e.*: PASS' test-member-ports
[ "${JACK_SERVER:-pipewire}" != jackd ] || ports ended-kept "$KEPT_HELD"';/^static void kept_forget/,/^}/s/^    const int gone = .*$/    const int gone = 0;/' "nor one whose kept client"
# an add refused before it begins closes the client opened for it
ports refused-early '/^static int add_refused(/,/^}/{s/^    if (chain)$/    if (0)/;s/^    OMXC_POST.*$//}' "and leaves no client open: a word that is no plugin"
ports ahead-taken '/^static int rack_open(/,/^}/s/^    client = g_opening.chain == chain ? rack_opening_end() : NULL;$/    client = NULL;/' 'rack: .* -> , not resp'
# two members of one name: the second given it too
ports name '/^static int rack_member_name/,/^}/s/^        if (i == count)$/        if (i <= count)/' '19 reverb -> '
# links made one after another are read once, after the last: read at each
ports settle '/^static int rack_settle_ms/,/^}/s/^    return wait;$/    return 0;/' 'the order was made'
# and the loop wakes for the last of them: no deadline
ports settle-due '/^int effects_next_due_ms/,/^}/s/^            due = due_min(due, rack_due_ms(&g_chains\[i\]));$/            (void)0;/' "(the last link of a burst is read|the walk.s order is)"
# a graph whose other links never rest holds them up for so long and no longer: no end to the wait
# (jackd rebuilds its graph at each link, 0.1 s here, so its links do rest between two: PipeWire shows these two guards)
[ "${JACK_SERVER:-pipewire}" = jackd ] || ports settle-most '/^static int rack_due_ms/,/^}/s/^            if (now + (uint64_t)due > end)$/            if (0)/' 'apart at most: the order of the links made is read'
# nor its latencies: JACK's thread waits on though the tick asks
[ "${JACK_SERVER:-pipewire}" = jackd ] || ports settle-asked '/^static void racks_tick/,/^}/s/^            atomic_store(&g_chains\[i\].latency_asked, .*$/            (void)0;/' 'apart at most: the latency comes through too'
# in a ring a giver that runs later counts for nothing: its figure of the pass before counted
ports ring '/^static void rack_port_range/,/^}/s/^        if (member \&\& member->rack_done)$/        if (member)/' 'a ring fed from outside'
# another client's figures are put in order, and added to no further than they go
ports figures-order '/^static void range_widen/,/^}/s/each\.min < each\.max ? each\.min : each\.max, high = each\.min < each\.max ? each\.max : each\.min;/each.min, high = each.max;/' '300 to 100 stated by another client'
# (jackd hands such a figure on; PipeWire drops one past half the range, so its server cannot show this guard)
[ "${JACK_SERVER:-pipewire}" != jackd ] || ports figures-room '/^static jack_latency_range_t range_behind/,/^}/s/^    total.min = total.min < room ? total.min + own : UINT32_MAX;$/    total.min += own;/' '4294967286 to 4294967286 stated by another client'
# a member's ports go with it
ports gone '/^static void chain_extract/,/^}/s/^        rack_ports_off(effect);$/        (void)0;/' 'a removed member leaves no port'
# its links before it: the port alone, and PipeWire's server logs the error (jackd has no such fault)
ports leave '/^static void port_leave/,/^}/s/^    if (jack_is_pipewire() \&\& jack_port_connected(port) > 0)$/    if (0)/' '[1-9][0-9]* errors of the server for a port gone'
# and the client with the last one
ports close '/^static void chain_drop/,/^}/s/^        rack_close_empty(chain);$/        (void)0;/' 'the last member gone, the client is gone'
# no chain line on such a chain: its members would be taken for a head's
ports line '/^int effects_chain(/,/^}/s/^    if (chain \&\& chain->member_ports)$/    if (0)/' 'chain 7 10 11 -> '
# the connect verb takes a member's port by the name it has alone
ports connect '/^static const char \*port_now/,/^}/s/^        if (effect->rack_member)$/        if (0)/' 'connect effect_10:out_1 effect_11:in_1'
# a member runs on its chain's thread as its own audio role
ports role '/^static int chain_insert(/,/^}$/s/^        omx_clap_host_name_slot(effect->clap, &head->thread_named);$/        (void)0;/' 'pass ran on the audio role'

# the drills: a line JACK (or the library) fails part way. Each must stay green: refused with nothing changed, or
# answered with every instance kept and the chain its read-back names
drill client src/effects.c '/^static jack_client_t \*open_jack_client/,/^}/s/^    size_t name_limit;$/&\n    static int opened[MAX_INSTANCES];\n\n    if (instance == 11 \&\& opened[instance]++)\n        return NULL;/' client
drill stop src/effects.c '/^static int member_stop/,/^}/s/^    if ((ret = jack_deactivate(effect->jack_client)) != 0)$/    if ((ret = effect->instance == 13 ? -1 : jack_deactivate(effect->jack_client)) != 0)/' stop
drill activate src/effects.c '/^static int client_take/,/^}/s/^    if (jack_activate(effect->jack_client) != 0)$/    if (effect->instance == 11 || jack_activate(effect->jack_client) != 0)/' activate
# the library refuses a move's order: the line answers it, the walk in the order it had
drill order src/effects.c '/^static int chain_order/,/^}/s/^    ret = omx_clap_chain_order(chain->walk, ids, n);$/    ret = n ? OMX_CLAP_CHAIN_ERR_ARG : omx_clap_chain_order(chain->walk, ids, n);/' order
# another head: a member named anew not stopped; a member left out not activated after the new head's client was; the
# old head, named as a member, not stopped once the others are in their clients
drill rehead-stop src/effects.c '/^static int member_stop/,/^}/s/^    if ((ret = jack_deactivate(effect->jack_client)) != 0)$/    if ((ret = effect->instance == 13 ? -1 : jack_deactivate(effect->jack_client)) != 0)/' rehead-stop
drill rehead-activate src/effects.c '/^static int client_take/,/^}/s/^    if (jack_activate(effect->jack_client) != 0)$/    if (effect->instance == 11 || jack_activate(effect->jack_client) != 0)/' rehead-activate
drill rehead-head-stop src/effects.c '/^static int member_stop/,/^}/s/^    if ((ret = jack_deactivate(effect->jack_client)) != 0)$/    if ((ret = effect->instance == 10 ? -1 : jack_deactivate(effect->jack_client)) != 0)/' rehead-head-stop
# a member named anew, linked in its own client and stopped, then a later step fails: it runs again with its links; a
# second member named anew not stopped, and, another head, a member left out not activated
drill stop-links src/effects.c '/^static int member_stop/,/^}/s/^    if ((ret = jack_deactivate(effect->jack_client)) != 0)$/    if ((ret = effect->instance == 14 ? -1 : jack_deactivate(effect->jack_client)) != 0)/' stop-links
drill rehead-activate-links src/effects.c '/^static int client_take/,/^}/s/^    if (jack_activate(effect->jack_client) != 0)$/    if (effect->instance == 11 || jack_activate(effect->jack_client) != 0)/' rehead-activate-links

# (behind the daemon the chain is one node because this host answers the line: plugin-hostd's
# tests/clap-host/hostd_chain_e2e.sh holds that against the installed host, from the layer above this one)

wait
cat "$verdicts"/*
failures=$(cat "$verdicts"/* | grep -c '^FAIL')
if [ "$failures" -ne 0 ]; then
    echo "FAIL chain host sabotage: $failures arm(s) did not hold ($(($(date +%s) - started))s, $parallel at once)"
    exit 1
fi
echo "ok   chain host sabotage: every guard seen red, both controls green ($(ls "$verdicts" | wc -l) runs in $(($(date +%s) - started))s, $parallel at once)"
