/* SPDX-License-Identifier: GPL-3.0-or-later */
/* Copyright (C) 2026 Pau Aliagas <linuxnow@gmail.com> */

/* The control loop's wake (docs/control-loop.md, plugin-hostd#377): the host's control thread is woken by work, never by
 * a clock. Whoever makes work for it, the audio thread included, calls omx_clap_host_wake(): one flag exchanged from 0
 * to 1, and on that step alone one sem_post (omx-dsp-rt-gate's class `wake`: an atomic increment, a futex wake only when the
 * waker sleeps). A semaphore cannot join a poll, so a waker thread blocks in sem_wait and writes an eventfd, and blocks
 * again: it runs only when there is work. The eventfd and the descriptors plugins register (posix-fd-support) are one
 * epoll set, the one descriptor the control loop waits on (omx_clap_host_wake_fd). */

/* this unit defines omx_clap_host_wake: abi_guard.h names it strongly here (OMX_ABI_GUARD_WAKE) */
#define OMX_CLAP_WAKE_UNIT

#include <errno.h>
#include <pthread.h>
#include <semaphore.h>
#include <signal.h>
#include <stdatomic.h>
#include <stdint.h>
#include <sys/epoll.h>
#include <sys/eventfd.h>
#include <unistd.h>

#include <omx-contract/check.h>
#include <omx-clap/host.h>
#include "control_wake.h"

static sem_t g_sem;
static int g_eventfd = -1;
static int g_epollfd = -1;
static _Atomic uint32_t g_armed;        /* 1 once the set, the semaphore and the waker exist: wakes are posted from then */
static _Atomic uint32_t g_pending;      /* 1 from a wake's post until the control thread takes it */
static _Atomic uint64_t g_posts;        /* the posts made, one per wake the control thread was given */
static pthread_once_t g_once = PTHREAD_ONCE_INIT;

/* the waker: each post becomes one write of the eventfd, which makes the epoll set readable. It never runs real-time */
static void *waker(void *arg)
{
    const uint64_t one = 1;

    (void)arg;
    for (;;)
    {
        if (sem_wait(&g_sem) != 0)
        {
            if (errno == EINTR)
                continue;
            return NULL;
        }
        // the eventfd's counter cannot overflow at one write per post: a failed write leaves it readable already
        if (write(g_eventfd, &one, sizeof(one)) < 0 && errno != EAGAIN)
            return NULL;
    }
}

/* once per process: the eventfd, the epoll set holding it, the semaphore and the waker, every signal blocked in it so a
 * signal reaches the thread that handles it. Any failure leaves the wake unarmed and every descriptor closed */
static void wake_open(void)
{
    struct epoll_event ev = { .events = EPOLLIN, .data.fd = -1 };
    pthread_attr_t attr;
    pthread_t thread;
    sigset_t all, old;
    int made;

    g_eventfd = eventfd(0, EFD_NONBLOCK | EFD_CLOEXEC);
    g_epollfd = epoll_create1(EPOLL_CLOEXEC);
    if (g_eventfd < 0 || g_epollfd < 0 || epoll_ctl(g_epollfd, EPOLL_CTL_ADD, g_eventfd, &ev) != 0 ||
        sem_init(&g_sem, 0, 0) != 0)
        goto fail;
    sigfillset(&all);
    pthread_sigmask(SIG_SETMASK, &all, &old);
    pthread_attr_init(&attr);
    pthread_attr_setdetachstate(&attr, PTHREAD_CREATE_DETACHED);
    made = pthread_create(&thread, &attr, waker, NULL) == 0;
    pthread_attr_destroy(&attr);
    pthread_sigmask(SIG_SETMASK, &old, NULL);
    if (!made)
    {
        sem_destroy(&g_sem);
        goto fail;
    }
    pthread_setname_np(thread, "omx-wake");
    atomic_store_explicit(&g_armed, 1u, memory_order_release);
    return;
fail:
    if (g_epollfd >= 0)
        close(g_epollfd);
    if (g_eventfd >= 0)
        close(g_eventfd);
    g_epollfd = g_eventfd = -1;
}

int omx_clap_host_wake_fd(void)
{
    pthread_once(&g_once, wake_open);
    return atomic_load_explicit(&g_armed, memory_order_acquire) ? g_epollfd : -1;
}

void omx_clap_host_wake(void)
{
    // the flag read first: a wake while one is pending costs a load, never a write to a shared line
    if (!atomic_load_explicit(&g_armed, memory_order_acquire) || atomic_load_explicit(&g_pending, memory_order_relaxed))
        return;
    if (atomic_exchange_explicit(&g_pending, 1u, memory_order_acq_rel) == 0u)
    {
        atomic_fetch_add_explicit(&g_posts, 1u, memory_order_relaxed);
        sem_post(&g_sem);
    }
}

/** The pending wake taken: the flag cleared, then the eventfd read empty. Cleared first, so that a wake made from here on
 * posts again. The write of a wake that falls between the two steps is read away here while its flag stays up, and every
 * later wake would then return at once: the flag is looked at once more, and a wake found there gets its write back. At
 * worst the loop runs once more with nothing to do.
 * PRE: none (nothing happens before omx_clap_host_wake_fd armed the wake).
 * POST: a flag that is up has a write the control thread has not read, made here or still to come from the waker. */
void omx_clap_host_wake_take(void)
{
    const uint64_t one = 1;
    uint64_t n;

    if (!atomic_load_explicit(&g_armed, memory_order_acquire))
        return;
    atomic_store_explicit(&g_pending, 0u, memory_order_seq_cst);
    while (read(g_eventfd, &n, sizeof(n)) == (ssize_t)sizeof(n))
        ;
    if (atomic_load_explicit(&g_pending, memory_order_acquire))
    {
        const ssize_t w = write(g_eventfd, &one, sizeof(one));

        OMXC_POST(w == (ssize_t)sizeof(one) || errno == EAGAIN);
    }
}

uint64_t omx_clap_host_wake_posts(void)
{
    return atomic_load_explicit(&g_posts, memory_order_relaxed);
}

/* the epoll events of a plugin's posix-fd flags; errors and hang-ups are always reported */
static uint32_t fd_events(uint32_t flags)
{
    return ((flags & CLAP_POSIX_FD_READ) ? EPOLLIN : 0u) | ((flags & CLAP_POSIX_FD_WRITE) ? EPOLLOUT : 0u);
}

void control_wake_fd(int op, int fd, uint32_t flags)
{
    struct epoll_event ev = { .events = fd_events(flags), .data.fd = fd };

    if (fd < 0 || !atomic_load_explicit(&g_armed, memory_order_acquire))
        return;
    // a descriptor the plugin closed before it unregistered it has left the set already: EBADF and ENOENT say so
    (void)epoll_ctl(g_epollfd, op, fd, op == EPOLL_CTL_DEL ? NULL : &ev);
}
