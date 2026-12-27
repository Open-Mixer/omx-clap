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


/* Play an MPE phrase into an instrument over jack and print the pitches it came out at (#322, the engine
 * instrument hosting spec's stage 2 proof: two held notes on member channels bent apart measure two pitches moving
 * independently):
 *   jack_mpe_probe [-n | -b] <midi_in port> <audio out port>...
 * A client with one midi output and one audio input per audio port given, linked to the ports named. At the rate the
 * server runs, sample-accurately:
 *   0.20 s  the MPE configuration message for a lower zone of 15 members (RPN 6 = 15 on channel 1, then RPN null);
 *           left out with -n, a stream with no zone
 *   0.30 s  KEY_A (A3, 220 Hz) on member channel 2 and KEY_B (F4, 349.23 Hz) on member channel 3, velocity 100
 *   1.70 s  channel 2 bends down BEND_STEPS (one semitone at MPE's 48-semitone member range), channel 3 up as far;
 *           with -b at 0.25 s instead, before the notes: each note begins at the bend its channel sent before it
 *   3.10 s  controller 74 on channel 2 and channel pressure on channel 3, both 100
 *   3.20 s  both note offs
 * The audio of the linked ports is summed and kept from 0 to 3.30 s; the pitch of each note is the strongest DFT bin
 * (Hann window, 0.05 Hz steps) within 8 % of where the key sounds unbent, over [0.60, 1.60) s before the bends and
 * [2.00, 3.00) s after. One line:
 *   <rate> <a_before> <b_before> <a_after> <b_after> <rms>
 * in Hz, the RMS of [0.60, 1.60) s last. The keys are 7 semitones apart and the bends one semitone: no note's
 * harmonic lies within 8 % of the other's fundamental at either time (220 x 2 = 440, 207.65 x 2 = 415.3). */

#include <math.h>
#include <stdatomic.h>
#include <stdint.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <unistd.h>
#include <jack/jack.h>
#include <jack/midiport.h>

#define MAX_AUDIO_PORTS 4
#define KEY_A           57          // A3, channel 2
#define KEY_B           65          // F4, channel 3
#define BEND_STEPS      171         // 8192 / 48 rounded: one semitone at the member range MPE defaults to
#define END_SECONDS     3.30
#define SEARCH          0.08        // a pitch is looked for within 8 % of its unbent frequency
#define STEP_HZ         0.05

struct msg
{
    double at;                      // seconds from the first cycle after the links are made
    unsigned char b[3];
    unsigned char size;
};

static const struct msg g_mcm[] = {
    { 0.20, { 0xb0, 101, 0 }, 3 },  { 0.20, { 0xb0, 100, 6 }, 3 }, { 0.20, { 0xb0, 6, 15 }, 3 },
    { 0.20, { 0xb0, 101, 127 }, 3 }, { 0.20, { 0xb0, 100, 127 }, 3 },
};
static const struct msg g_bends[] = {
    { 1.70, { 0xe1, (8192 - BEND_STEPS) & 0x7f, (8192 - BEND_STEPS) >> 7 }, 3 },
    { 1.70, { 0xe2, (8192 + BEND_STEPS) & 0x7f, (8192 + BEND_STEPS) >> 7 }, 3 },
};
static const struct msg g_bends_before[] = {
    { 0.25, { 0xe1, (8192 - BEND_STEPS) & 0x7f, (8192 - BEND_STEPS) >> 7 }, 3 },
    { 0.25, { 0xe2, (8192 + BEND_STEPS) & 0x7f, (8192 + BEND_STEPS) >> 7 }, 3 },
};
static const struct msg g_phrase[] = {
    { 0.30, { 0x91, KEY_A, 100 }, 3 },
    { 0.30, { 0x92, KEY_B, 100 }, 3 },
    { 3.10, { 0xb1, 74, 100 }, 3 },
    { 3.10, { 0xd2, 100, 0 }, 2 },
    { 3.20, { 0x81, KEY_A, 0 }, 3 },
    { 3.20, { 0x82, KEY_B, 0 }, 3 },
};

static jack_client_t *g_client;
static jack_port_t *g_midi_out;
static jack_port_t *g_audio_in[MAX_AUDIO_PORTS];
static int g_audio_count;
static int g_zone = 1;
static int g_bend_before;            // -b: the bends come before the notes
static double g_rate;
static float *g_rec;                // END_SECONDS of the summed input
static uint64_t g_rec_len;
static uint64_t g_frame;            // owner: the process thread
static _Atomic int g_linked;        // every link is made: the phrase's clock may start
static _Atomic int g_done;

/* every message whose frame falls in [start, start + nframes), at its offset */
static void send_due(void *midi, const struct msg *m, size_t n, uint64_t start, jack_nframes_t nframes)
{
    for (size_t i = 0; i < n; i++)
    {
        const uint64_t at = (uint64_t)llround(m[i].at * g_rate);
        unsigned char *data;

        if (at < start || at >= start + nframes)
            continue;
        if ((data = jack_midi_event_reserve(midi, (jack_nframes_t)(at - start), m[i].size)) != NULL)
            memcpy(data, m[i].b, m[i].size);
        else
            fprintf(stderr, "jack_mpe_probe: no room for a message at %.2f s\n", m[i].at);
    }
}

static int process(jack_nframes_t nframes, void *arg)
{
    void *midi = jack_port_get_buffer(g_midi_out, nframes);
    jack_nframes_t i;

    (void)arg;
    jack_midi_clear_buffer(midi);
    if (!atomic_load(&g_linked))
        return 0;
    if (g_zone)
        send_due(midi, g_mcm, sizeof(g_mcm) / sizeof(g_mcm[0]), g_frame, nframes);
    send_due(midi, g_bend_before ? g_bends_before : g_bends, sizeof(g_bends) / sizeof(g_bends[0]), g_frame, nframes);
    send_due(midi, g_phrase, sizeof(g_phrase) / sizeof(g_phrase[0]), g_frame, nframes);
    for (i = 0; i < nframes && g_frame + i < g_rec_len; i++)
    {
        float v = 0.0f;

        for (int p = 0; p < g_audio_count; p++)
            v += ((const float *)jack_port_get_buffer(g_audio_in[p], nframes))[i];
        g_rec[g_frame + i] = v;
    }
    g_frame += nframes;
    if (g_frame >= g_rec_len)
        atomic_store(&g_done, 1);
    return 0;
}

/* the strongest frequency within SEARCH of `f0` over [t0, t1) s, Hann-windowed */
static double pitch(double f0, double t0, double t1)
{
    const uint64_t a = (uint64_t)(t0 * g_rate), n = (uint64_t)((t1 - t0) * g_rate);
    double best = 0.0, best_f = 0.0;

    for (double f = f0 * (1.0 - SEARCH); f <= f0 * (1.0 + SEARCH); f += STEP_HZ)
    {
        const double w = 2.0 * M_PI * f / g_rate;
        double re = 0.0, im = 0.0;

        for (uint64_t k = 0; k < n; k++)
        {
            const double h = 0.5 - 0.5 * cos(2.0 * M_PI * (double)k / (double)(n - 1));
            const double v = h * g_rec[a + k];

            re += v * cos(w * (double)k);
            im -= v * sin(w * (double)k);
        }
        if (re * re + im * im > best)
            best = re * re + im * im, best_f = f;
    }
    return best_f;
}

static double rms(double t0, double t1)
{
    const uint64_t a = (uint64_t)(t0 * g_rate), b = (uint64_t)(t1 * g_rate);
    double sum = 0.0;

    for (uint64_t k = a; k < b; k++)
        sum += (double)g_rec[k] * g_rec[k];
    return sqrt(sum / (double)(b - a));
}

int main(int argc, char **argv)
{
    int first = 1;
    char name[32];

    if (argc > 1 && !strcmp(argv[1], "-n"))
        g_zone = 0, first = 2;
    else if (argc > 1 && !strcmp(argv[1], "-b"))
        g_bend_before = 1, first = 2;
    if (argc - first < 2 || argc - first - 1 > MAX_AUDIO_PORTS)
    {
        fprintf(stderr, "usage: jack_mpe_probe [-n | -b] <midi_in port> <audio out port>...\n");
        return 2;
    }
    if (!(g_client = jack_client_open("mpe_probe", JackNoStartServer, NULL)))
    {
        fprintf(stderr, "jack_mpe_probe: no jack server\n");
        return 1;
    }
    g_rate = jack_get_sample_rate(g_client);
    g_rec_len = (uint64_t)(END_SECONDS * g_rate);
    if (!(g_rec = calloc(g_rec_len, sizeof(float))))
        return 1;
    g_midi_out = jack_port_register(g_client, "midi_out", JACK_DEFAULT_MIDI_TYPE, JackPortIsOutput, 0);
    g_audio_count = argc - first - 1;
    for (int p = 0; p < g_audio_count; p++)
    {
        snprintf(name, sizeof(name), "in_%d", p + 1);
        g_audio_in[p] = jack_port_register(g_client, name, JACK_DEFAULT_AUDIO_TYPE, JackPortIsInput, 0);
    }
    jack_set_process_callback(g_client, process, NULL);
    if (jack_activate(g_client))
        return 1;
    // the clock starts once every link is made, however long that takes: the first cycle after it is frame 0
    if (jack_connect(g_client, jack_port_name(g_midi_out), argv[first]))
        fprintf(stderr, "jack_mpe_probe: cannot link to %s\n", argv[first]);
    for (int p = 0; p < g_audio_count; p++)
        if (jack_connect(g_client, argv[first + 1 + p], jack_port_name(g_audio_in[p])))
            fprintf(stderr, "jack_mpe_probe: cannot link %s\n", argv[first + 1 + p]);
    atomic_store(&g_linked, 1);
    while (!atomic_load(&g_done))
        usleep(10000);
    jack_deactivate(g_client);
    printf("%.0f %.2f %.2f %.2f %.2f %.6f\n", g_rate, pitch(220.0, 0.60, 1.60), pitch(349.2282, 0.60, 1.60),
           pitch(220.0, 2.00, 3.00), pitch(349.2282, 2.00, 3.00), rms(0.60, 1.60));
    jack_client_close(g_client);
    free(g_rec);
    return 0;
}
