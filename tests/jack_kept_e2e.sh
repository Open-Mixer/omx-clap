#!/bin/bash
# SPDX-License-Identifier: GPL-3.0-or-later
# Copyright (C) 2026 Pau Aliagas <linuxnow@gmail.com>
#
# The JACK client a host kept waiting opens before its first plugin (src/effects.c, g_kept_client), end to end, in a
# PipeWire of its own as tests/jack_xruns_e2e.sh is, or in a jackd with the dummy driver when JACK_KEPT_SERVER=jackd.
# Held: a host connected to at once opens none; one that waits opens one, never active; the server ends and another
# starts while the host still waits, and the first plugin runs in the new one; the client closes when the host is told
# to end. tests/jack_xrun_shim.so writes what is activated and closed.
#
# OMX_CLAP_HOST: the binary (default ./omx-clap-host); JACK_E2E_PORT: the socket port (default 5596)

set -u

here=$(cd "$(dirname "$0")" && pwd)
. "$here/lib/protocol_client.sh"
root=$(dirname "$here")
host=${OMX_CLAP_HOST:-$root/omx-clap-host}
port=${JACK_E2E_PORT:-5596}
shim=$here/jack_xrun_shim.so
server=${JACK_KEPT_SERVER:-pipewire}

if [ -z "${JACK_E2E_INSIDE:-}" ]; then
    for f in "$host" "$shim" "$here/fake.clap"; do
        [ -e "$f" ] || { echo "missing $f" >&2; exit 2; }
    done
    JACK_E2E_INSIDE=1 OMX_CLAP_HOST=$host exec unshare --user --map-root-user --net --pid --fork --mount-proc "$0" "$@"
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

runtime=$(mktemp -d /tmp/omx-clap-host-e2e.XXXXXX)
export XDG_RUNTIME_DIR=$runtime PIPEWIRE_RUNTIME_DIR=$runtime PULSE_RUNTIME_PATH=$runtime/pulse
export JACK_DEFAULT_SERVER=kept$$
unset DBUS_SESSION_BUS_ADDRESS
cleanup() {
    exec 3>&- 2>/dev/null
    kill -TERM -- -1 2>/dev/null
    wait 2>/dev/null
    rm -rf "${runtime:?}"
}
trap cleanup EXIT
[ "$$" = 1 ]; step $? "pid 1 of a private pid namespace"
ip link set lo up
mkfifo "$runtime/fifo"
exec 5<>"$runtime/fifo"

server_start() {
    if [ "$server" = jackd ]; then
        jackd -r -d dummy -r 48000 -p 256 >"$runtime/server.log" 2>&1 &
    else
        rm -f "$runtime"/pipewire-0*
        pipewire >"$runtime/server.log" 2>&1 &
    fi
    server_pid=$!
    for _ in $(seq 100); do jack_lsp >/dev/null 2>&1 && return 0; sleep 0.1; done
    return 1
}
server_stop() {
    kill -TERM "$server_pid"
    wait "$server_pid" 2>/dev/null
}
# host_start: a host in the background, ready, its shim's log empty
host_start() {
    : >"$runtime/host.log"
    : >"$runtime/shim.log"
    LD_PRELOAD=$shim JACK_XRUN_SHIM_FIFO=$runtime/fifo JACK_XRUN_SHIM_LOG=$runtime/shim.log \
        "$host" -n -p "$port" >"$runtime/host.log" 2>&1 &
    host_pid=$!
    for _ in $(seq 500); do grep -q "ready!" "$runtime/host.log" && return 0; sleep 0.01; done
    return 1
}
host_stop() {
    exec 3>&- 2>/dev/null
    kill -TERM "$host_pid"
    (sleep 5; kill -KILL "$host_pid") 2>/dev/null &
    wait "$host_pid" 2>/dev/null
    [ $? -ne 137 ]; step $? "the host ends when it is told to"
}
kept() { grep -c "a client of its own while it waits" "$runtime/host.log"; }
closed() { grep -c "^close " "$runtime/shim.log"; }
pass="clap:$here/fake.clap#org.omx-clap-host.test.passthrough"

server_start; step $? "a private $server"

host_start && exec 3<>"/dev/tcp/127.0.0.1/$port"
[ "$(protocol_send 3 10 "add $pass 1")" = "resp 1" ]; step $? "a host connected to at once runs its plugin"
sleep 0.6
[ "$(kept)" -eq 0 ]; step $? "and opens no client but the plugin's"
host_stop

host_start
for _ in $(seq 50); do [ "$(kept)" -ne 0 ] && break; sleep 0.1; done
[ "$(kept)" -eq 1 ]; step $? "a host kept waiting opens a client"
sleep 0.3
[ "$(grep -c '^activate ' "$runtime/shim.log")" -eq 0 ]; step $? "and never activates it"
host_stop
[ "$(closed)" -eq 1 ]; step $? "it closes when the host ends: $(closed)"

host_start
for _ in $(seq 50); do [ "$(kept)" -ne 0 ] && break; sleep 0.1; done
server_stop
server_start; step $? "the server ended while the host waits, and another started"
exec 3<>"/dev/tcp/127.0.0.1/$port"
[ "$(protocol_send 3 10 "add $pass 1")" = "resp 1" ]; step $? "the first plugin is added"
# PipeWire's libjack tells no inactive client that its server ended; that one is closed when the host ends
[ "$server" != jackd ] || { [ "$(closed)" -eq 1 ]; step $? "the client of the server that ended is closed: $(closed)"; }
jack_lsp 2>/dev/null | grep -q '^effect_1:'; step $? "and the plugin runs in the new server"
host_stop

echo "$failures failed"
[ "$failures" -eq 0 ]
