/* SPDX-License-Identifier: GPL-3.0-or-later */
/* Copyright (C) 2026 Pau Aliagas <linuxnow@gmail.com> */
/*
 * src/wait_ready.c: the work of a host kept waiting. It never runs when somebody comes before WAIT_READY_AFTER_MS, runs
 * once and on another thread after that, and wait_ready_end returns only when it is done. A wait begins once a process,
 * so each case is a child.
 */
#include <pthread.h>
#include <stdatomic.h>
#include <stdio.h>
#include <sys/wait.h>
#include <time.h>
#include <unistd.h>

#include "wait_ready.h"

#define CHECK(cond, ...)                                                                                              \
    do {                                                                                                              \
        if (!(cond)) {                                                                                                \
            printf("FAIL " __VA_ARGS__);                                                                              \
            printf("\n");                                                                                             \
            failures++;                                                                                               \
        }                                                                                                             \
    } while (0)

static int failures;
static _Atomic int begun, done;
static _Atomic long begun_ms;
static pthread_t control;
static _Atomic int elsewhere;

static long now_ms(void)
{
    struct timespec t;

    clock_gettime(CLOCK_MONOTONIC, &t);
    return t.tv_sec * 1000 + t.tv_nsec / 1000000;
}

static void rest(long ms)
{
    struct timespec t = {ms / 1000, ms % 1000 * 1000000L};

    nanosleep(&t, NULL);
}

static void work(void)
{
    atomic_store(&begun_ms, now_ms());
    atomic_store(&elsewhere, !pthread_equal(pthread_self(), control));
    atomic_fetch_add(&begun, 1);
    rest(100);
    atomic_fetch_add(&done, 1);
}

static void somebody_came_first(void)
{
    const long t = now_ms();

    wait_ready_begin(work);
    wait_ready_end();
    CHECK(now_ms() - t < WAIT_READY_AFTER_MS, "a command that comes first does not wait");
    rest(2 * WAIT_READY_AFTER_MS);
    CHECK(!begun, "the work never runs once somebody came");
}

static void nobody_came(void)
{
    const long t = now_ms();
    int i;

    wait_ready_begin(work);
    for (i = 0; i < 500 && !begun; i++)
        rest(10);
    CHECK(begun == 1, "the work runs when nobody comes");
    CHECK(begun_ms - t >= WAIT_READY_AFTER_MS, "not before WAIT_READY_AFTER_MS: %ld ms", begun_ms - t);
    CHECK(elsewhere, "on a thread of its own");
    wait_ready_end();
    CHECK(done == 1, "wait_ready_end returns once the work is done");
    wait_ready_end();
    CHECK(begun == 1 && done == 1, "a second end does nothing");
}

static void ended_with_no_wait(void)
{
    wait_ready_end();
    CHECK(!begun, "an end with no wait does nothing");
}

int main(void)
{
    void (*const cases[])(void) = {somebody_came_first, nobody_came, ended_with_no_wait};
    unsigned i;
    int status, bad = 0;

    control = pthread_self();
    for (i = 0; i < sizeof(cases) / sizeof(cases[0]); i++)
    {
        const pid_t pid = fork();

        if (!pid)
        {
            alarm(20);
            control = pthread_self();
            cases[i]();
            fflush(stdout);
            _exit(failures != 0);
        }
        if (pid < 0 || waitpid(pid, &status, 0) != pid || status)
            bad++;
    }
    if (bad)
        printf("FAIL %d cases\n", bad);
    else
        printf("ok   wait_ready: the work of a host kept waiting\n");
    return bad != 0;
}
