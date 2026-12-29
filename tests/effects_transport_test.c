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

/* A transport that plays wakes the control loop when its anchor is to be moved on (host_transport_carry), and the tick
 * moves it and publishes it for the audio threads. Through the host's own effects.c (this file includes it); the graph's
 * frame counter is this test's own. */

#include <jack/jack.h>

static jack_nframes_t g_test_frame;
#define jack_frame_time(client)      ((void)(client), g_test_frame)
#define jack_get_sample_rate(client) ((void)(client), (jack_nframes_t)48000u)

#include "../src/effects.c"
#include "test_instances.h"
#include "test_util.h"

TEST_INSTANCES

#define HOURS(h) ((jack_nframes_t)((uint64_t)((h) * 3600.0 * 48000.0)))

int main(void)
{
    static int dummy_client;
    struct host_transport_intent seen = { 0 };
    double beats, seconds;
    int idle_due, due;

    setvbuf(stdout, NULL, _IOLBF, 0);
    atomic_store(&g_carrier, (jack_client_t *)&dummy_client);
    idle_due = effects_next_due_ms();
    CHECK(idle_due == -1, "a host with nothing to do waits for no deadline (%d)", idle_due);
    CHECK(effects_set_bpm(120.0) == SUCCESS && effects_next_due_ms() == -1, "nor does one whose transport stands");
    CHECK(effects_transport(1, 4.0, 120.0) == SUCCESS, "the transport plays");
    due = effects_next_due_ms();
    CHECK(due > 3600 * 1000, "one that plays has a deadline, hours away (%d ms)", due);

    g_test_frame = HOURS(7);
    CHECK(effects_next_due_ms() == 0, "after 7 hours the anchor is due");
    effects_idle();
    due = effects_next_due_ms();
    CHECK(due > 3600 * 1000, "the tick moved it: the next is hours away again (%d ms)", due);
    CHECK(host_transport_read(&g_transport, &seen) == 1, "the audio threads read the transport");
    host_transport_at(&seen, HOURS(13), 48000.0, &beats, &seconds);
    CHECK(beats == 13.0 * 7200.0, "after 13 hours they are on beat %.3f of %.0f", beats, 13.0 * 7200.0);
    return report("effects transport test ok");
}
