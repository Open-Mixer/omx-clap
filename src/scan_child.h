/* SPDX-License-Identifier: GPL-3.0-or-later */
/*
 * This file is part of omx-clap-host.
 *
 * omx-clap-host is free software: you can redistribute it and/or modify
 * it under the terms of the GNU General Public License as published by
 * the Free Software Foundation, either version 3 of the License, or
 * (at your option) any later version.
 *
 * omx-clap-host is distributed in the hope that it will be useful,
 * but WITHOUT ANY WARRANTY; without even the implied warranty of
 * MERCHANTABILITY or FITNESS FOR A PARTICULAR PURPOSE.  See the
 * GNU General Public License for more details.
 *
 * You should have received a copy of the GNU General Public License
 * along with omx-clap-host.  If not, see <http://www.gnu.org/licenses/>.
 *
 * Copyright (C) 2026 Pau Aliagas <linuxnow@gmail.com>
 */

/*
************************************************************************************************************************
*
* A plugin file is opened in a child of the scanner: one that crashes, hangs or ends its process takes the child with
* it, never the scanner. This is the one place that starts such a child, waits for it and ends it.
*
* The scanner alone keeps the time: an alarm() in the child is lost when the plugin blocks or takes SIGALRM. A program the
* plugin starts (a bridge, a licence helper) outlives the child and may hold the pipe: what the child wrote is read to
* its end, not to the pipe's. A scanner that is killed takes the child along: nobody else would.
*
************************************************************************************************************************
*/

#ifndef OMX_CLAP_SCAN_CHILD_H
#define OMX_CLAP_SCAN_CHILD_H

#include <stddef.h>
#include <sys/types.h>

/** What a child left behind.
 * @invariant `no-size-without-data`: `size` is 0 while `data` is NULL. */
struct scan_child_end
{
    char *data;     ///< what it wrote, `size` bytes, or NULL when there was no memory for it; the caller frees it
    size_t size;    ///< how much it wrote
    int status;     ///< its wait status
    int timed_out;  ///< it was ended for it had not ended by itself in time
};

/** Start a child for a plugin's code: fork with a pipe from it. Called from the scanner's main thread.
 * PRE: fd != NULL.
 * POST: in the scanner the child's pid, `*fd` what it writes; in the child 0, `*fd` where it writes; -1 with errno set and
 * nothing open when there is no pipe or no process. */
pid_t scan_child_start(int *fd);

/** Read what the child writes until it has ended, `timeout_s` seconds at most, then it is killed; `fd` is closed.
 * PRE: pid > 0, fd >= 0, timeout_s > 0, end != NULL.
 * POST: the child is reaped, `*end` is set. */
void scan_child_collect(pid_t pid, int fd, int timeout_s, struct scan_child_end *end);

#endif
