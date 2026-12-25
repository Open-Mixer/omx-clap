/* SPDX-License-Identifier: GPL-3.0-or-later */
/* Copyright (C) 2026 Pau Aliagas <linuxnow@gmail.com> */

/* The control loop's wake (docs/control-loop.md), src/control_wake.c alone: whatever the order of a wake and a take, the
 * wake after it wakes the loop, and a loop with nothing to do sleeps.
 *
 * A wake has two steps, a take has two: E the flag raised and the semaphore posted (omx_clap_host_wake), W the write of
 * the waker thread; C the flag cleared, R the descriptor read empty (omx_clap_host_wake_take). E comes before W and C
 * before R, so there are six orders, and this program makes each of them by hand: the linker gives it the unit's read()
 * and write() (--wrap), the first read runs the steps that belong between C and R, and the waker's write waits for W. */

#include <pthread.h>
#include <semaphore.h>
#include <stdint.h>
#include <string.h>
#include <sys/epoll.h>
#include <unistd.h>

#include <omx-clap/host.h>
#include "test_util.h"

#define WAIT_MS 5000    /* for a wake that must come: only a lost one waits it out */

ssize_t __real_read(int fd, void *buf, size_t n);
ssize_t __real_write(int fd, const void *buf, size_t n);
ssize_t __wrap_read(int fd, void *buf, size_t n);
ssize_t __wrap_write(int fd, const void *buf, size_t n);

static pthread_t g_loop;            /* the control thread: this program's main */
static sem_t g_go, g_written;       /* the waker may write; it has */
static const char *g_within = "";   /* the steps between C and R of the take under way */

static void steps(const char *s)
{
    for (; *s != '\0'; s++)
    {
        if (*s == 'E')
            omx_clap_host_wake();
        else
        {
            sem_post(&g_go);
            sem_wait(&g_written);
        }
    }
}

ssize_t __wrap_read(int fd, void *buf, size_t n)
{
    const char *within = g_within;

    g_within = "";
    steps(within);
    return __real_read(fd, buf, n);
}

ssize_t __wrap_write(int fd, const void *buf, size_t n)
{
    const int waker = !pthread_equal(pthread_self(), g_loop);
    ssize_t r;

    if (waker)
        sem_wait(&g_go);
    r = __real_write(fd, buf, n);
    if (waker)
        sem_post(&g_written);
    return r;
}

static int readable(int fd, int ms)
{
    struct epoll_event ev;

    return epoll_wait(fd, &ev, 1, ms) == 1;
}

/* the loop until it sleeps: how many times it ran, 9 for one that does not come to rest */
static int runs_until_asleep(int fd)
{
    int runs = 0;

    for (; runs < 9 && readable(fd, 0); runs++)
        omx_clap_host_wake_take();
    return runs;
}

/* `order` with its C and R as one take, then what must hold after it; 0 when the wake is lost, and the next order would
 * start from a broken state */
static int order_holds(int fd, const char *order)
{
    const size_t clear = strcspn(order, "C"), empty = strcspn(order, "R");
    char before[8] = "", within[8] = "";
    int runs, woken;

    memcpy(before, order, clear);
    memcpy(within, order + clear + 1, empty - clear - 1);
    steps(before);
    g_within = within;
    omx_clap_host_wake_take();
    steps(order + empty + 1);
    if (strcmp(order, "CREW") == 0)
        CHECK(readable(fd, 0), "%s: a wake after the take wakes the loop", order);
    runs = runs_until_asleep(fd);
    CHECK(runs <= 1, "%s: the loop runs once more at most, then it sleeps (%d)", order, runs);
    omx_clap_host_wake();
    sem_post(&g_go);
    woken = readable(fd, WAIT_MS);
    CHECK(woken, "%s: the next wake wakes the loop", order);
    if (!woken)
        return 0;
    sem_wait(&g_written);
    CHECK(runs_until_asleep(fd) == 1, "%s: and one run takes it", order);
    return 1;
}

int main(void)
{
    static const char *const orders[] = { "EWCR", "ECWR", "ECRW", "CEWR", "CERW", "CREW" };
    size_t i;
    int fd;

    g_loop = pthread_self();
    sem_init(&g_go, 0, 0);
    sem_init(&g_written, 0, 0);
    omx_clap_host_wake();
    CHECK(omx_clap_host_wake_posts() == 0u, "a wake before the descriptor is made posts nothing");
    fd = omx_clap_host_wake_fd();
    CHECK(fd >= 0 && !readable(fd, 0), "the descriptor is made and has nothing to say");
    for (i = 0; fd >= 0 && i < sizeof(orders) / sizeof(orders[0]); i++)
        if (!order_holds(fd, orders[i]))
            break;
    printf("%s\n", g_failures ? "FAILED" : "all passed");
    return g_failures != 0;
}
