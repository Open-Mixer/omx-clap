/* SPDX-License-Identifier: GPL-3.0-or-later */
/* Copyright (C) 2026 Pau Aliagas <linuxnow@gmail.com> */

/* The control loop's wake, the library's and internal (docs/control-loop.md): the part the core's own units call. The
 * exported part (omx_clap_host_wake_fd, omx_clap_host_wake, omx_clap_host_wake_take) is in omx-clap/host.h. */

#ifndef CONTROL_WAKE_H
#define CONTROL_WAKE_H

#include <stdint.h>

/* control thread: a plugin's posix-fd registration mirrored in the control loop's set, op EPOLL_CTL_ADD, _MOD or _DEL
 * with the plugin's CLAP_POSIX_FD_* flags. Nothing while the wake is not armed: the tick polls the descriptors as before.
 * @pre fd is the plugin's, registered (ADD, MOD) or being unregistered (DEL) */
void control_wake_fd(int op, int fd, uint32_t flags);

#endif
