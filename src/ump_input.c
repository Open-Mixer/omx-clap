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
 * The ALSA sequencer half of the MIDI 2.0 input (ump_input.h). Nothing here runs on the audio thread: the reader thread
 * is the one producer of each instance's ring, and the control thread opens and closes ports under the same lock the
 * reader holds while it pushes, so a ring is never written after its port is closed.
 */

#include <errno.h>
#include <poll.h>
#include <pthread.h>
#include <stdio.h>
#include <stdlib.h>
#include <unistd.h>

#include "ump_input.h"
#include <omx-clap/stage.h>

#ifdef OMX_CLAP_HOST_ALSA

#include <alsa/asoundlib.h>

#if SND_LIB_VERSION < SND_LIB_VER(1, 2, 10)
#error "the UMP sequencer needs alsa-lib 1.2.10 or later"
#endif

/** the sequencer's ports the table holds: every port number there is */
#define UMP_PORTS_MAX           256
/* a sequencer port number is an unsigned char: every one indexes the table */
_Static_assert(UMP_PORTS_MAX > (1u << (8 * sizeof(((snd_seq_addr_t *)0)->port))) - 1u, "a port the table cannot hold");

static snd_seq_t *g_seq;
static int g_queue = -1;
static int g_stop[2] = { -1, -1 };
static pthread_t g_reader;
static int g_reader_up;
static ump_input_clock_fn g_clock;
static pthread_mutex_t g_lock = PTHREAD_MUTEX_INITIALIZER;
static struct
{
    struct omx_msgring *ring;
    uint32_t dropped;
} g_ports[UMP_PORTS_MAX];

int ump_input_alsa_built(void)
{
    return 1;
}

/* the queue's real time now, in nanoseconds; 0 when it cannot be read */
static int64_t queue_now_ns(void)
{
    snd_seq_queue_status_t *status;
    const snd_seq_real_time_t *t;

    snd_seq_queue_status_alloca(&status);
    if (snd_seq_get_queue_status(g_seq, g_queue, status) < 0)
        return 0;
    t = snd_seq_queue_status_get_real_time(status);
    return (int64_t)t->tv_sec * 1000000000 + t->tv_nsec;
}

/* when, in JACK's clock, a packet the queue stamped at `stamp_ns` arrived: JACK's time now, less the time since */
static uint64_t usecs_of(int64_t stamp_ns, int stamped)
{
    const uint64_t now = g_clock();
    int64_t age;

    if (!stamped)
        return now;
    age = (queue_now_ns() - stamp_ns) / 1000;
    return age > 0 ? now - (uint64_t)age : now;
}

static void take(const snd_seq_ump_event_t *ev)
{
    struct ump_input_record r;
    uint32_t count;
    const int stamped = (ev->flags & SND_SEQ_TIME_STAMP_MASK) == SND_SEQ_TIME_STAMP_REAL;

    if (!snd_seq_ev_is_ump(ev))
        return;                     // a sequencer notice (a subscription, a port of another client): not a note
    count = omx_clap_ump_words(ev->ump[0]);
    r.usecs = usecs_of(stamped ? (int64_t)ev->time.time.tv_sec * 1000000000 + ev->time.time.tv_nsec : 0, stamped);
    memcpy(r.words, ev->ump, sizeof(uint32_t) * count);
    pthread_mutex_lock(&g_lock);
    if (g_ports[ev->dest.port].ring &&
        omx_msgring_push(g_ports[ev->dest.port].ring, &r, (uint32_t)(sizeof(uint64_t) + sizeof(uint32_t) * count)) != 0)
        g_ports[ev->dest.port].dropped++;
    pthread_mutex_unlock(&g_lock);
}

static void *reader(void *arg)
{
    struct pollfd fds[8];
    int n;

    (void)arg;
    n = snd_seq_poll_descriptors(g_seq, fds, 7, POLLIN);
    fds[n].fd = g_stop[0];
    fds[n].events = POLLIN;
    for (;;)
    {
        snd_seq_ump_event_t *ev;
        int rc;

        if (poll(fds, (nfds_t)n + 1, -1) < 0 && errno != EINTR)
            break;
        if (fds[n].revents)
            break;
        while ((rc = snd_seq_ump_event_input(g_seq, &ev)) >= 0 || rc == -ENOSPC)
            if (rc >= 0)
                take(ev);       // -ENOSPC: the kernel's input pool overran and dropped events; the next is read
    }
    return NULL;
}

int ump_input_start(ump_input_clock_fn clock)
{
    if (g_seq)
        return 0;
    if (snd_seq_open(&g_seq, "default", SND_SEQ_OPEN_DUPLEX, SND_SEQ_NONBLOCK) < 0)
    {
        fprintf(stderr, "--ump-input=alsa: no ALSA sequencer (/dev/snd/seq)\n");
        g_seq = NULL;
        return -1;
    }
    if (snd_seq_set_client_midi_version(g_seq, SND_SEQ_CLIENT_UMP_MIDI_2_0) < 0)
    {
        fprintf(stderr, "--ump-input=alsa: the sequencer refuses a UMP client (a kernel before 6.5, or one without "
                        "CONFIG_SND_SEQ_UMP)\n");
        goto fail;
    }
    snd_seq_set_client_name(g_seq, "omx-clap-host");
    if ((g_queue = snd_seq_alloc_named_queue(g_seq, "omx-clap-host ump")) < 0 || snd_seq_start_queue(g_seq, g_queue, NULL) < 0
        || snd_seq_drain_output(g_seq) < 0)
    {
        fprintf(stderr, "--ump-input=alsa: no sequencer queue to stamp the packets\n");
        goto fail;
    }
    if (pipe(g_stop) != 0)
        goto fail;
    g_clock = clock;
    if (pthread_create(&g_reader, NULL, reader, NULL) != 0)
        goto fail;
    g_reader_up = 1;
    return 0;
fail:
    ump_input_stop();
    return -1;
}

void ump_input_stop(void)
{
    if (g_reader_up)
    {
        if (write(g_stop[1], "q", 1) != 1)
            pthread_cancel(g_reader);
        pthread_join(g_reader, NULL);
        g_reader_up = 0;
    }
    for (int i = 0; i < 2; i++)
        if (g_stop[i] >= 0)
        {
            close(g_stop[i]);
            g_stop[i] = -1;
        }
    if (g_seq)
    {
        if (g_queue >= 0)
            snd_seq_free_queue(g_seq, g_queue);
        snd_seq_close(g_seq);
    }
    g_seq = NULL;
    g_queue = -1;
    memset(g_ports, 0, sizeof(g_ports));
}

int ump_input_port_open(int instance, struct omx_msgring *ring)
{
    snd_seq_port_info_t *info;
    char name[32];
    int port;

    if (!g_seq)
        return -1;
    snprintf(name, sizeof(name), "effect_%d", instance);
    snd_seq_port_info_alloca(&info);
    snd_seq_port_info_set_name(info, name);
    snd_seq_port_info_set_capability(info, SND_SEQ_PORT_CAP_WRITE | SND_SEQ_PORT_CAP_SUBS_WRITE);
    snd_seq_port_info_set_type(info, SND_SEQ_PORT_TYPE_MIDI_GENERIC | SND_SEQ_PORT_TYPE_APPLICATION);
    snd_seq_port_info_set_timestamping(info, 1);
    snd_seq_port_info_set_timestamp_real(info, 1);
    snd_seq_port_info_set_timestamp_queue(info, g_queue);
    if (snd_seq_create_port(g_seq, info) < 0)
        return -1;
    port = snd_seq_port_info_get_port(info);
    if (port < 0 || port >= UMP_PORTS_MAX)
    {
        snd_seq_delete_port(g_seq, port);
        return -1;
    }
    pthread_mutex_lock(&g_lock);
    g_ports[port].ring = ring;
    g_ports[port].dropped = 0;
    pthread_mutex_unlock(&g_lock);
    return port;
}

void ump_input_port_close(int port)
{
    if (!g_seq || port < 0 || port >= UMP_PORTS_MAX)
        return;
    snd_seq_delete_port(g_seq, port);
    pthread_mutex_lock(&g_lock);
    g_ports[port].ring = NULL;
    pthread_mutex_unlock(&g_lock);
}

int ump_input_client(void)
{
    return g_seq ? snd_seq_client_id(g_seq) : -1;
}

uint32_t ump_input_port_dropped(int port)
{
    uint32_t n;

    if (port < 0 || port >= UMP_PORTS_MAX)
        return 0;
    pthread_mutex_lock(&g_lock);
    n = g_ports[port].dropped;
    pthread_mutex_unlock(&g_lock);
    return n;
}

#else /* no alsa-lib at build time: --ump-input=alsa is refused at start */

int ump_input_alsa_built(void)
{
    return 0;
}

int ump_input_start(ump_input_clock_fn clock)
{
    (void)clock;
    fprintf(stderr, "--ump-input=alsa: this omx-clap-host was built without alsa-lib (ALSA=0, or no alsa.pc)\n");
    return -1;
}

void ump_input_stop(void)
{
}

int ump_input_port_open(int instance, struct omx_msgring *ring)
{
    (void)instance;
    (void)ring;
    return -1;
}

void ump_input_port_close(int port)
{
    (void)port;
}

int ump_input_client(void)
{
    return -1;
}

uint32_t ump_input_port_dropped(int port)
{
    (void)port;
    return 0;
}

#endif
