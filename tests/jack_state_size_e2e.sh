#!/usr/bin/env bash
# SPDX-License-Identifier: GPL-3.0-or-later
# Copyright (C) 2026 Pau Aliagas <linuxnow@gmail.com>
#
# A large plugin state through omx-clap-host's state_save and state_load, end to end, in a PipeWire of its own: the
# script re-runs itself in a private user, net, pid and mount namespace, starts pipewire on a private runtime dir and
# drives the host over its socket. tests/fake_state.clap writes a state FAKE_STATE_BYTES long and refuses a load that
# does not give every byte of it back: a state of OPNplug's size (its LV2 state is 1.2 MB of Turtle) and one of the
# largest the contract declares (OMX_HOSTED_STAGE_STATE_MAX_BYTES) save, their file that long, and load; one byte more
# than that largest is refused, never written short. Nothing here touches the PipeWire of the session that runs it.
#
# OMX_CLAP_HOST:    the binary (default ./omx-clap-host)
# JACK_E2E_PORT:    the socket port (default 5596)

set -u

here=$(cd "$(dirname "$0")" && pwd)
. "$here/lib/protocol_client.sh"
root=$(dirname "$here")
host=${OMX_CLAP_HOST:-$root/omx-clap-host}
port=${JACK_E2E_PORT:-5596}
fake=$here/fake_state.clap
largest=$(sed -n 's/^#define OMX_HOSTED_STAGE_STATE_MAX_BYTES \([0-9]*\)u.*/\1/p' "$root/include/omx-clap/hosted_stage_limits.h")

if [ -z "${JACK_E2E_INSIDE:-}" ]; then
    for f in "$host" "$fake"; do
        [ -e "$f" ] || { echo "missing $f" >&2; exit 2; }
    done
    [ -n "$largest" ] || { echo "no OMX_HOSTED_STAGE_STATE_MAX_BYTES in include/omx-clap/hosted_stage_limits.h" >&2; exit 2; }
    JACK_E2E_INSIDE=1 OMX_CLAP_HOST=$host JACK_E2E_PORT=$port \
        exec unshare --user --map-root-user --net --pid --fork --mount-proc "$0" "$@"
fi

failures=0
step() {
    if [ "$1" -eq 0 ]; then
        echo "ok   $2"
    else
        echo "FAIL $2"
        failures=$((failures + 1))
        tail -5 "$runtime/host.log" 2>/dev/null | sed 's/^/     host: /'
    fi
}

runtime=$(mktemp -d /tmp/omx-clap-host-state.XXXXXX)
export XDG_RUNTIME_DIR=$runtime PIPEWIRE_RUNTIME_DIR=$runtime PULSE_RUNTIME_PATH=$runtime/pulse
unset DBUS_SESSION_BUS_ADDRESS
pids=()
cleanup() {
    exec 3>&- 2>/dev/null
    for p in "${pids[@]}"; do kill "$p" 2>/dev/null; done
    # everything left in the namespace, only ever from pid 1 of it: anywhere else -1 is every process the user may signal
    if [ "$$" = 1 ]; then kill -TERM -- -1 2>/dev/null; fi
    wait 2>/dev/null
    rm -rf "${runtime:?}"
}
trap cleanup EXIT
rc=1
if [ "$$" = 1 ]; then rc=0; fi
step "$rc" "pid 1 of a private pid namespace"

ip link set lo up

pipewire >"$runtime/pw.log" 2>&1 &
pids+=($!)
for _ in $(seq 50); do [ -S "$runtime/pipewire-0" ] && break; sleep 0.1; done
[ -S "$runtime/pipewire-0" ] || { echo "pipewire did not come up" >&2; cat "$runtime/pw.log" >&2; exit 2; }
step 0 "private pipewire on $runtime"

# one_size <bytes> <want>: a host whose plugin's state is that long; state_save answers <want>, and when it is resp 0
# the file holds every byte and state_load gives the plugin all of it back
one_size() {
    local bytes=$1 want=$2 reply size dir=$runtime/state-$1
    FAKE_STATE_BYTES=$bytes "$host" -n -p "$port" >"$runtime/host.log" 2>&1 &
    host_pid=$!
    pids+=("$host_pid")
    protocol_wait_ready "$runtime/host.log"
    step $? "$bytes bytes: omx-clap-host ready"
    exec 3<>"/dev/tcp/127.0.0.1/$port"
    reply=$(send "add clap:$fake#org.omx-clap-host.test.state 0")
    [ "$reply" = "resp 0" ]; step $? "$bytes bytes: the state plugin added: $reply"
    reply=$(send "state_save $dir")
    if [ "$want" = "resp 0" ]; then
        [ "$reply" = "resp 0" ]; step $? "$bytes bytes: state_save answers $reply"
        size=$(stat -c %s "$dir/effect_0.clapstate" 2>/dev/null)
        [ "${size:-0}" = "$bytes" ]; step $? "$bytes bytes: the saved file holds all of it (${size:-none})"
        reply=$(send "state_load $dir")
        # a missing file is no state to load and answers resp 0 too: the load counts only over a file of all of it
        [ "${size:-0}" = "$bytes" ] && [ "$reply" = "resp 0" ]; step $? "$bytes bytes: state_load gives the plugin every byte back: $reply"
    else
        [ "$reply" != "resp 0" ]; step $? "$bytes bytes: past the declared largest, state_save refuses: $reply"
    fi
    send "remove 0" >/dev/null
    exec 3>&-
    kill "$host_pid" 2>/dev/null
    wait "$host_pid" 2>/dev/null
}

one_size 1233706 "resp 0"
one_size "$largest" "resp 0"
one_size $((largest + 1)) "refused"

echo "$failures failure(s)"
[ "$failures" -eq 0 ]
