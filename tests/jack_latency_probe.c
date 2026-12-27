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

/* Print the latency range another client published on one of its ports,
 * as a graph reads it: jack_latency_probe <port> capture|playback
 *
 * Or be a client that publishes a range as it is given, in no order and of any size:
 * jack_latency_probe publish <min> <max> has the ports latency-figures:out (capture) and :in (playback),
 * says "ready" once they are there, and stays until its input ends */

#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <omx-contract/check.h>
#include <jack/jack.h>

static jack_port_t *g_ports[2];             /* by jack_latency_callback_mode_t */
static jack_latency_range_t g_figures;

/** JACK's thread: the figures on the port of the direction asked.
 * PRE: both ports are registered.
 * POST: none */
static void publish_latency(jack_latency_callback_mode_t mode, void *arg)
{
    (void)arg;
    OMXC_PRE(g_ports[0] && g_ports[1]);
    jack_port_set_latency_range(g_ports[mode], mode, &g_figures);
}

/** The audio thread: silence. jackd waits a cycle out for a linked client that has no process callback.
 * PRE: both ports are registered.
 * POST: 0 */
static int publish_silence(jack_nframes_t frames, void *arg)
{
    (void)arg;
    OMXC_RT_PRE(g_ports[JackCaptureLatency]);
    memset(jack_port_get_buffer(g_ports[JackCaptureLatency], frames), 0, frames * sizeof(jack_default_audio_sample_t));
    return 0;
}

/** The client that publishes a range, until its input ends.
 * PRE: min and max are decimal numbers.
 * POST: 0 when it ran, 2 when no client could. */
static int publish(const char *min, const char *max)
{
    jack_client_t *client;

    OMXC_PRE(min && max);
    g_figures.min = (jack_nframes_t)strtoul(min, NULL, 10);
    g_figures.max = (jack_nframes_t)strtoul(max, NULL, 10);
    client = jack_client_open("latency-figures", JackNoStartServer, NULL);
    if (!client)
        return 2;
    g_ports[JackCaptureLatency] = jack_port_register(client, "out", JACK_DEFAULT_AUDIO_TYPE, JackPortIsOutput, 0);
    g_ports[JackPlaybackLatency] = jack_port_register(client, "in", JACK_DEFAULT_AUDIO_TYPE, JackPortIsInput, 0);
    if (!g_ports[0] || !g_ports[1] || jack_set_process_callback(client, publish_silence, NULL)
        || jack_set_latency_callback(client, publish_latency, NULL) || jack_activate(client))
    {
        jack_client_close(client);
        return 2;
    }
    /* PipeWire asks a client only once what reaches its ports has changed */
    jack_recompute_total_latencies(client);
    puts("ready");
    fflush(stdout);
    while (getchar() != EOF)
        ;
    jack_client_close(client);
    return 0;
}

/** PRE: argv holds argc words.
 * POST: 0 with the range printed or published; 1 for no such port, 2 for no client or other words. */
int main(int argc, char **argv)
{
    jack_client_t *client;
    jack_port_t *port;
    jack_latency_range_t range;
    jack_latency_callback_mode_t mode;

    OMXC_PRE(argc >= 1);
    if (argc == 4 && !strcmp(argv[1], "publish"))
        return publish(argv[2], argv[3]);
    if (argc != 3 || (strcmp(argv[2], "capture") && strcmp(argv[2], "playback")))
    {
        fprintf(stderr, "usage: %s <port> capture|playback, or publish <min> <max>\n", argv[0]);
        return 2;
    }
    mode = strcmp(argv[2], "capture") == 0 ? JackCaptureLatency : JackPlaybackLatency;

    client = jack_client_open("jack_latency_probe", JackNoStartServer, NULL);
    if (!client)
    {
        fprintf(stderr, "can't get jack client\n");
        return 2;
    }
    port = jack_port_by_name(client, argv[1]);
    if (!port)
    {
        fprintf(stderr, "no port %s\n", argv[1]);
        jack_client_close(client);
        return 1;
    }
    jack_port_get_latency_range(port, mode, &range);
    printf("%u %u\n", range.min, range.max);
    jack_client_close(client);
    return 0;
}
