#!/usr/bin/env bash
# SPDX-License-Identifier: GPL-3.0-or-later
# Copyright (C) 2026 Pau Aliagas <linuxnow@gmail.com>
#
# The audio role over jack2's libjack, end to end, in a PipeWire of its own: the script re-runs itself in a private user,
# net, pid and mount namespace, starts pipewire on a private runtime dir and runs the host under
# tests/jack_thread_init_shim.so, which calls each client's thread-init callback once more from a thread that is not
# its process thread, after the client has run cycles, as jack2 calls it on the client's notification thread. The
# plugin (tests/fake.clap's passthrough) asks the host's thread-check in every process() and says once when it ran off
# the audio role: the host must name the thread that runs the cycle, whichever thread JACK called thread-init on last.
# A plugin built on clap-helpers with its misbehaviour handler set to terminate (Odin2) ends the host there. Nothing
# here touches the PipeWire of the session that runs it.
#
# OMX_CLAP_HOST:    the binary (default ./omx-clap-host)
# JACK_E2E_PORT:    the socket port (default 5594)

set -u

here=$(cd "$(dirname "$0")" && pwd)
. "$here/lib/protocol_client.sh"
root=$(dirname "$here")
host=${OMX_CLAP_HOST:-$root/omx-clap-host}
port=${JACK_E2E_PORT:-5594}
shim=$here/jack_thread_init_shim.so
fake=$here/fake.clap

if [ -z "${JACK_E2E_INSIDE:-}" ]; then
    for f in "$host" "$shim" "$fake"; do
        [ -e "$f" ] || { echo "missing $f" >&2; exit 2; }
    done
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

runtime=$(mktemp -d /tmp/omx-clap-host-role.XXXXXX)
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

shimlog=$runtime/shim.log
: >"$shimlog"
LD_PRELOAD=$shim JACK_THREAD_INIT_SHIM_LOG=$shimlog FAKE_LOG=$runtime/fake.log "$host" -n -p "$port" \
    >"$runtime/host.log" 2>&1 &
host_pid=$!
pids+=("$host_pid")
protocol_wait_ready "$runtime/host.log"
step $? "omx-clap-host ready"
exec 3<>"/dev/tcp/127.0.0.1/$port"
reply=$(send "add clap:$fake#org.omx-clap-host.test.passthrough 1")
[ "$reply" = "resp 1" ]; step $? "the passthrough added: $reply"
for _ in $(seq 50); do grep -q '^stray ' "$shimlog" && break; sleep 0.1; done
grep -q '^stray ' "$shimlog"; step $? "its client's thread-init callback was called again on a thread of the shim's"
# cycles after the stray call: the plugin's thread-check is asked in each
sleep 0.5
ran=$(grep -c -x -F "org.omx-clap-host.test.passthrough process" "$runtime/fake.log" 2>/dev/null)
off=$(grep -c -x -F "org.omx-clap-host.test.passthrough process off the audio role" "$runtime/fake.log" 2>/dev/null)
[ "${ran:-0}" -gt 0 ]; step $? "the passthrough ran (${ran:-0})"
[ "${off:-0}" = 0 ]; step $? "and process() stayed on the audio role after a thread-init on another thread (${off:-0} off it)"
kill -0 "$host_pid" 2>/dev/null; step $? "the host is still up"
exec 3>&-

echo "$failures failure(s)"
[ "$failures" -eq 0 ]
