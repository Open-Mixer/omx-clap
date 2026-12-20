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

/* The thread pool, the library's and internal (#395, docs/thread-pool.md): one pool of helper threads for the whole
 * process, made by the first activate of an instance granted it and ended by the last deactivate, the instances'
 * clap.thread-pool requests handed to it. */

#ifndef THREAD_POOL_H
#define THREAD_POOL_H

#include <stddef.h>
#include <stdint.h>

struct omx_clap_instance;
struct omx_clap_thread_pool_info;

/* control thread: one more instance holding the pool, made when it is the first. 1 held; 0 serial, with `line` the log
 * line that says why ("thread pool: serial: ...") */
int thread_pool_acquire(int32_t priority, char *line, size_t size);

/* control thread: one instance fewer; the last ends the pool, its helpers joined */
void thread_pool_release(void);

/* control thread: the helpers set to the scheduling the audio thread that makes the requests runs at (SCHED_FIFO and its
 * priority, or the normal class), when they are not: the priority a host was told at the grant is its guess, the audio
 * thread's own is the fact (pipewire-jack answers jack_client_real_time_priority with garbage before its thread runs).
 * 1 when it changed them or was refused, with `line` the log line saying which; 0 otherwise */
int thread_pool_follow(char *line, size_t size);

/** the audio thread of an instance holding the pool, inside its request_exec: tasks 0 to num - 1 of `in`, run by the
 * helpers and the calling thread, all ended when it returns 0; *late is 1 when the wait for the helpers ran past
 * `budget_ns`. -1: not run (another request holds the pool, or num is 1 or above the hand-out word's 65535), the caller
 * runs them serial. The first request from a thread records it as the one the helpers follow and wakes the control
 * loop (omx_clap_host_wake), whose tick sets the helpers to that thread's scheduling (thread_pool_follow): the loop is
 * woken by work, never by a clock, so without the wake the helpers kept the priority guessed at the grant.
 * PRE: none (a NULL `in` or `late` is refused: -1, nothing run, so the audio thread reaches no failure report).
 * POST: -1 with none run by the pool (and *late untouched when `late` is NULL); else *late is set and 0 with every task
 * ended; a thread asking for the first time is the one thread_pool_follow reads, and the control loop has been woken
 * once for it. */
int thread_pool_run(struct omx_clap_instance *in, uint32_t num, uint64_t budget_ns, int *late);

/* whether the calling thread is a helper running a task of `in` (the audio role of the instance, for that task) */
int thread_pool_on_helper(const struct omx_clap_instance *in);

/* whether the calling thread is a helper of the pool */
int thread_pool_is_helper(void);

/* the pool as it stands */
void thread_pool_info(struct omx_clap_thread_pool_info *out);

#endif /* THREAD_POOL_H */
