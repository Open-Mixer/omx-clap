# SPDX-License-Identifier: GPL-3.0-or-later
# Copyright (C) 2026 Pau Aliagas <linuxnow@gmail.com>
#
# The line protocol from a shell, for this tree's tests and benches, spoken through the protocol's own client:
# plugin-hostd-protocol's python3-plugin-hostd-client (plugin_hostd_client.Client), or the clients/python of the
# PROTOCOL_DIR checkout a build against one exports. Nothing here frames a command: the client writes the line and its
# NUL and reads the reply up to its NUL. This tree sources no file of plugin-hostd's (a lower layer tests against
# nothing above it: omx-clap#277, the n20 build-order cycle); the readiness wait is host_ready_wait.sh's.
#
#   protocol_send FD SECONDS LINE           the reply to LINE on the open descriptor FD, on stdout (empty on a timeout)
#   protocol_expect FD SECONDS LINE WANTED  0 when the reply is WANTED, 1 and a line on stderr when it is not
#   protocol_wait_ready LOG [TRIES]         0 when LOG says the host is ready within TRIES tenths of a second (50)
#   send LINE                               protocol_send on PROTOCOL_FD (3) for PROTOCOL_TIMEOUT (5) seconds
#
# A script that talks to one socket opens it on a descriptor (exec 3<>/dev/tcp/127.0.0.1/$port), sets PROTOCOL_FD and
# PROTOCOL_TIMEOUT if it differs from the defaults, and calls send; one that talks to several calls protocol_send.

. "$(dirname "${BASH_SOURCE[0]}")/../host_ready_wait.sh"

protocol_send() {
    python3 -I -c '
import os, socket, sys
sys.dont_write_bytecode = True  # a plugin-hostd-protocol checkout is read, never written: no __pycache__ in it
if os.environ.get("PROTOCOL_DIR"):  # a build against a plugin-hostd-protocol checkout (the Makefile exports it)
    sys.path.insert(0, os.path.join(os.environ["PROTOCOL_DIR"], "clients", "python"))
import plugin_hostd_client  # noqa: E402  plugin-hostd-protocol s python3-plugin-hostd-client
fd, seconds, line = int(sys.argv[1]), float(sys.argv[2]), sys.argv[3]
# a duplicate of the shell s descriptor: closing it at exit leaves the shell s connection open for the next line
sock = socket.socket(fileno=os.dup(fd))
reply, _ = plugin_hostd_client.Client(sock, seconds).try_send(line, seconds)
print(reply if reply is not None else "")
' "$1" "$2" "$3"
}

protocol_expect() {
    local reply
    reply=$(protocol_send "$1" "$2" "$3")
    [ "$reply" = "$4" ] && return 0
    printf 'protocol_expect: %s -> %s, wanted %s\n' "$3" "$reply" "$4" >&2
    return 1
}

protocol_wait_ready() {
    host_ready_wait "$1" "${2:-50}"
}

send() {
    protocol_send "${PROTOCOL_FD:-3}" "${PROTOCOL_TIMEOUT:-5}" "$1"
}
