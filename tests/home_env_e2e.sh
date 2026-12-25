#!/usr/bin/env bash
# SPDX-License-Identifier: GPL-3.0-or-later
# Copyright (C) 2026 Pau Aliagas <linuxnow@gmail.com>
#
# omx-clap-host started with no HOME (omx-clap#357, #358: a systemd unit with no User= gives it none, and OB-Xf aborted
# the host while Surge XT played silence). The host sets HOME from the passwd entry of its user before any plugin is
# loaded, logs one line saying so, and refuses to start, naming HOME, when passwd gives no home either.
#
# The script re-runs itself in a private user, net, pid and mount namespace with its own /proc, starts pipewire on a
# private runtime dir, and bind-mounts a passwd of its own over /etc/passwd, so the home passwd gives uid 0 is one the
# test chose. The plugin is omx-home-reader.lv2 (lv2_home_reader.c): it aborts at instantiate when HOME is unset or
# empty, as OB-Xf's uncaught throw does, and writes the HOME it was handed to OMX_HOME_READER_FILE.
#
#   1 the control: HOME set is kept; no fallback line, and the plugin reads that HOME
#   2 HOME unset: the host logs the fallback, `add` answers, the host is alive, the plugin reads passwd's home
#   3 HOME empty: the same
#   4 passwd's entry has no home: the host exits 1 (no signal, no abort) naming HOME, before it is ready
#
# OMX_CLAP_HOST: the binary (default ./omx-clap-host); HOME_E2E_FIXTURES: the directory holding omx-home-reader.lv2
# (default build/lv2-home); HOME_E2E_PORT: the socket port (default 5581)

set -u

here=$(cd "$(dirname "$0")" && pwd)
. "$here/lib/protocol_client.sh"
root=$(dirname "$here")
host=${OMX_CLAP_HOST:-$root/omx-clap-host}
fixtures=${HOME_E2E_FIXTURES:-$root/build/lv2-home}
port=${HOME_E2E_PORT:-5581}

if [ -z "${HOME_E2E_INSIDE:-}" ]; then
    for f in "$host" "$fixtures/omx-home-reader.lv2/omx-home-reader.so"; do
        [ -e "$f" ] || { echo "missing $f" >&2; exit 2; }
    done
    HOME_E2E_INSIDE=1 OMX_CLAP_HOST=$host HOME_E2E_FIXTURES=$fixtures HOME_E2E_PORT=$port \
        exec unshare --user --map-root-user --net --pid --fork --mount-proc "$0" "$@"
fi

failures=0
step() {
    if [ "$1" -eq 0 ]; then
        echo "ok   $2"
    else
        echo "FAIL $2"
        failures=$((failures + 1))
        tail -5 "$runtime"/host-*.log 2>/dev/null | sed 's/^/     host: /'
    fi
}

runtime=$(mktemp -d /tmp/omx-clap-home-e2e.XXXXXX)
export XDG_RUNTIME_DIR=$runtime PIPEWIRE_RUNTIME_DIR=$runtime PULSE_RUNTIME_PATH=$runtime/pulse
unset DBUS_SESSION_BUS_ADDRESS
pids=()
cleanup() {
    exec 3>&- 2>/dev/null
    for p in "${pids[@]}"; do kill "$p" 2>/dev/null; done
    kill -TERM -- -1 2>/dev/null
    wait 2>/dev/null
    umount /etc/passwd 2>/dev/null
    rm -rf "${runtime:?}"
}
trap cleanup EXIT
[ "$$" = 1 ]; step $? "pid 1 of a private pid namespace"
[ "$(id -u)" = 0 ]; step $? "uid 0 in the namespace (the uid whose passwd entry is read)"

ip link set lo up

pipewire >"$runtime/pw.log" 2>&1 &
pids+=($!)
for _ in $(seq 50); do [ -S "$runtime/pipewire-0" ] && break; sleep 0.1; done
[ -S "$runtime/pipewire-0" ] || { echo "pipewire did not come up" >&2; cat "$runtime/pw.log" >&2; exit 2; }
step 0 "private pipewire on $runtime"

# passwd_home <dir>: uid 0's passwd entry, seen by this namespace alone, with <dir> its home (empty: no home)
passwd_home() {
    umount /etc/passwd 2>/dev/null
    printf 'root:x:0:0:root:%s:/bin/sh\n' "$1" >"$runtime/passwd"
    mount --bind "$runtime/passwd" /etc/passwd
}
passwd_home "$runtime/passwd-home"
mkdir -p "$runtime/passwd-home" "$runtime/set-home"
[ "$(getent passwd 0 | cut -d: -f6)" = "$runtime/passwd-home" ]; step $? "passwd gives uid 0 the home $runtime/passwd-home"

# run_case <name> <env args...>: a host under `env <args>`, one add of the reader, then what it read and logged
reader=$runtime/reader.txt
run_case() {
    local name=$1 log=$runtime/host-$1.log reply pid
    shift
    : >"$reader"
    env "$@" OMX_HOME_READER_FILE="$reader" LV2_PATH="$fixtures" "$host" -n -p "$port" >"$log" 2>&1 &
    pid=$!
    pids+=("$pid")
    protocol_wait_ready "$log"; step $? "$name: omx-clap-host ready"
    exec 3<>"/dev/tcp/127.0.0.1/$port"
    reply=$(PROTOCOL_TIMEOUT=10 send "add lv2:urn:openmixer:test:home-reader 0")
    [ "$reply" = "resp 0" ]; step $? "$name: add lv2:urn:openmixer:test:home-reader 0 -> '$reply' (want resp 0)"
    kill -0 "$pid" 2>/dev/null; step $? "$name: the host is alive after the add"
    exec 3>&-
    kill "$pid" 2>/dev/null; wait "$pid" 2>/dev/null
}

# 1 the control
run_case set HOME="$runtime/set-home"
[ "$(cat "$reader")" = "HOME=$runtime/set-home" ]; step $? "set: the plugin read the HOME it was given ($(cat "$reader"))"
! grep -q '^HOME is' "$runtime/host-set.log"; step $? "set: no fallback line"

# 2 unset
run_case unset -u HOME
[ "$(cat "$reader")" = "HOME=$runtime/passwd-home" ]; step $? "unset: the plugin read passwd's home ($(cat "$reader"))"
[ "$(grep -c "^HOME is unset: set to $runtime/passwd-home, the home of uid 0 in passwd\$" "$runtime/host-unset.log")" = 1 ]
step $? "unset: one line says HOME was set from passwd"

# 3 empty
run_case empty HOME=
[ "$(cat "$reader")" = "HOME=$runtime/passwd-home" ]; step $? "empty: the plugin read passwd's home ($(cat "$reader"))"
[ "$(grep -c "^HOME is empty: set to $runtime/passwd-home, the home of uid 0 in passwd\$" "$runtime/host-empty.log")" = 1 ]
step $? "empty: one line says HOME was set from passwd"

# 4 passwd gives no home: the host refuses by name, it does not crash
passwd_home ""
[ -z "$(getent passwd 0 | cut -d: -f6)" ]; step $? "passwd gives uid 0 no home"
log=$runtime/host-nohome.log
env -u HOME LV2_PATH="$fixtures" timeout 10 "$host" -n -p "$port" >"$log" 2>&1
rc=$?
[ "$rc" = 1 ]; step $? "no home: the host exits 1, no signal, no timeout (rc $rc)"
grep -q "^HOME is unset and the passwd entry of uid 0 has no home directory: set HOME to start the host\$" "$log"
step $? "no home: the refusal names HOME ($(head -1 "$log"))"
! grep -q 'ready' "$log"; step $? "no home: refused before the host was ready"

if [ "$failures" -eq 0 ]; then
    echo "PASS home_env_e2e"
    exit 0
fi
echo "FAIL home_env_e2e: $failures step(s)"
exit 1
