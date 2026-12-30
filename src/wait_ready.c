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

#include <pthread.h>
#include <time.h>

#include <omx-contract/check.h>

#include "wait_ready.h"

static struct
{
    void (*work)(void);
    pthread_t thread;
    pthread_mutex_t lock;
    pthread_cond_t ended;
    int begun;      // the beginning thread's: there is a thread to join
    int over;       // under lock
} g_wait = {.lock = PTHREAD_MUTEX_INITIALIZER};

/** The thread: it sleeps until the wait is over or long enough.
 * PRE: g_wait.work is set.
 * POST: the work ran, or the wait was over first. */
static void *wait_main(void *arg)
{
    struct timespec until;
    int over, late = 0;

    OMXC_PRE(g_wait.work != NULL);
    clock_gettime(CLOCK_MONOTONIC, &until);
    until.tv_nsec += WAIT_READY_AFTER_MS % 1000 * 1000000L;
    until.tv_sec += WAIT_READY_AFTER_MS / 1000 + until.tv_nsec / 1000000000L;
    until.tv_nsec %= 1000000000L;
    pthread_mutex_lock(&g_wait.lock);
    while (!g_wait.over && !late)
        late = pthread_cond_timedwait(&g_wait.ended, &g_wait.lock, &until) != 0;
    over = g_wait.over;
    pthread_mutex_unlock(&g_wait.lock);
    if (!over)
        g_wait.work();
    OMXC_POST(over || late);
    return arg;
}

/* wait_ready.h */
void wait_ready_begin(void (*work)(void))
{
    pthread_condattr_t clock;

    OMXC_PRE(work != NULL && !g_wait.work);
    g_wait.work = work;
    pthread_condattr_init(&clock);
    pthread_condattr_setclock(&clock, CLOCK_MONOTONIC);
    pthread_cond_init(&g_wait.ended, &clock);
    pthread_condattr_destroy(&clock);
    // the thread keeps the host's signal mask: libjack saves the mask of the thread that opens a process's first client,
    // and gives it to the thread that closes the last one. The host's handlers run on any thread
    g_wait.begun = pthread_create(&g_wait.thread, NULL, wait_main, NULL) == 0;
    OMXC_POST(g_wait.work == work);
}

/* wait_ready.h */
void wait_ready_end(void)
{
    if (!g_wait.begun)
        return;
    g_wait.begun = 0;
    pthread_mutex_lock(&g_wait.lock);
    g_wait.over = 1;
    pthread_cond_signal(&g_wait.ended);
    pthread_mutex_unlock(&g_wait.lock);
    pthread_join(g_wait.thread, NULL);
    OMXC_POST(!g_wait.begun);
}
