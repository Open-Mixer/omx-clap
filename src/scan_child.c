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

#include "scan_child.h"

#include <errno.h>
#include <fcntl.h>
#include <poll.h>
#include <signal.h>
#include <stdlib.h>
#include <sys/prctl.h>
#include <sys/wait.h>
#include <time.h>
#include <unistd.h>

#include <omx-contract/check.h>

/* how often a child that writes nothing is asked whether it has ended */
#define ENDED_POLL_MS 20
/* the same for one that closed its pipe and is on its way out */
#define ENDED_NAP_US 100

/** Milliseconds of the monotonic clock.
 * PRE: none.
 * POST: none. */
static long long now_ms(void)
{
    struct timespec t;

    clock_gettime(CLOCK_MONOTONIC, &t);
    return (long long)t.tv_sec * 1000 + t.tv_nsec / 1000000;
}

pid_t scan_child_start(int *fd)
{
    int ends[2];
    pid_t pid, scanner = getpid();

    OMXC_PRE(fd != NULL);
    // a caller that ignores its children's end would leave nothing to wait for
    signal(SIGCHLD, SIG_DFL);
    // closed in a program the plugin starts, which would hold it open as long as it runs
    if (pipe2(ends, O_CLOEXEC) != 0)
        return -1;
    pid = fork();
    if (pid == 0)
    {
        // the scanner may be gone already, before the kernel was asked to tell
        if (prctl(PR_SET_PDEATHSIG, SIGKILL) != 0 || getppid() != scanner)
            _exit(1);
    }
    if (pid != 0)
        close(ends[1]);
    if (pid <= 0)
        close(ends[0]);
    if (pid < 0)
        return -1;
    *fd = pid == 0 ? ends[1] : ends[0];
    OMXC_POST(*fd >= 0);
    return pid;
}

/** One piece read into `end`, room made for it.
 * PRE: end != NULL, room != NULL, `*room` bytes at end->data.
 * POST: 1 with end->size grown, 0 when there is nothing more to read: the pipe's end, an error or no memory (end->data NULL). */
static int read_piece(int fd, struct scan_child_end *end, size_t *room)
{
    ssize_t n;

    OMXC_PRE(end != NULL && room != NULL && end->size <= *room);
    if (*room - end->size < 4096)
    {
        const size_t more = *room ? *room * 2 : 65536;
        char *grown = realloc(end->data, more);

        if (!grown)
        {
            free(end->data);
            end->data = NULL;
            end->size = *room = 0;
            return 0;
        }
        end->data = grown;
        *room = more;
    }
    do
        n = read(fd, end->data + end->size, *room - end->size);
    while (n < 0 && errno == EINTR);
    if (n > 0)
        end->size += (size_t)n;
    OMXC_INVARIANT(end->data != NULL || end->size == 0);
    OMXC_POST(end->size <= *room);
    return n > 0;
}

void scan_child_collect(pid_t pid, int fd, int timeout_s, struct scan_child_end *end)
{
    const long long deadline = now_ms() + (long long)timeout_s * 1000;
    size_t room = 0;
    pid_t ended;
    int open = 1;

    OMXC_PRE(pid > 0 && fd >= 0 && timeout_s > 0 && end != NULL);
    end->data = NULL;
    end->size = 0;
    end->status = 0;
    end->timed_out = 0;
    // asked before the pipe is looked at: what an ended child wrote is all there
    while ((ended = waitpid(pid, &end->status, WNOHANG)) == 0)
    {
        if (!end->timed_out && now_ms() >= deadline)
        {
            end->timed_out = 1;
            kill(pid, SIGKILL);
        }
        if (!open)
            usleep(ENDED_NAP_US);
        else if (poll(&(struct pollfd){ fd, POLLIN, 0 }, 1, ENDED_POLL_MS) > 0)
            open = read_piece(fd, end, &room);
    }
    while (open && poll(&(struct pollfd){ fd, POLLIN, 0 }, 1, 0) > 0)
        open = read_piece(fd, end, &room);
    close(fd);
    if (ended < 0)
        end->status = 1 << 8;       // nobody was reaped: that is no result
    OMXC_INVARIANT(end->data != NULL || end->size == 0);
    OMXC_POST(ended != 0);
}
