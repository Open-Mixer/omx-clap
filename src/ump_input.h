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
************************************************************************************************************************
*
* The MIDI 2.0 input of omx-clap-host (plugin-hostd#363): where an instance's notes come from when the host is started
* with --ump-input (or $OMX_CLAP_UMP_INPUT). One source per instance, never two, so a device is never played twice:
*  - alsa: the instance takes its notes from an ALSA sequencer port of its own, `effect_<N>` on the host's sequencer
*    client, which is in UMP MIDI 2.0 mode (alsa-lib 1.2.10, kernel 6.5 or later). Its JACK midi_in is not made. A
*    reader thread (not the audio thread) takes each event, dates it in JACK's clock (jack_get_time, less the time since
*    the sequencer stamped it) and hands it to the audio thread through a lock-free ring; the audio thread turns the time
*    into a frame from its cycle's times (ump_input_frame_of, jack_get_cycle_times), places it in its cycle
*    (ump_input_place) and reads it through the one note layer (omx_clap_host_ump_in).
*  - jack: midi_in is made with the type UMP_JACK_PORT_TYPE, which PipeWire's JACK offers and jack2 does not: an add
*    on a server that refuses the type fails. Each event of the port is a UMP, read through the same layer.
*  - off (the default): midi_in carries MIDI 1.0 bytes, as before.
* midi_in is the note port's usual name: an LV2 plugin's has its own symbol (note_port_name in effects.c).
* note_input answers which: alsa-seq:<client>:<port>, or the JACK port's name.
*
************************************************************************************************************************
*/

#ifndef UMP_INPUT_H
#define UMP_INPUT_H

#include <stdint.h>
#include <stddef.h>
#include <string.h>

#include <omx-clap/msgring.h>

#define UMP_INPUT_OFF           0
#define UMP_INPUT_ALSA          1
#define UMP_INPUT_JACK          2

/** the environment variable that sets the mode when --ump-input does not: how plugin-hostd's workers are given it */
#define UMP_INPUT_ENV           "OMX_CLAP_UMP_INPUT"
/** PipeWire's JACK port type of raw UMP, 32-bit words in the machine's order */
#define UMP_JACK_PORT_TYPE      "32 bit raw UMP"
/** note_input's word for an instance read from the sequencer: alsa-seq:<client>:<port> */
#define UMP_SEQ_WORD_PREFIX     "alsa-seq:"
/** the bytes of an instance's ring from the sequencer: 8192 / 24 = 341 packets of two words between two cycles */
#define UMP_RING_BYTES          8192u
/** the most words of one packet */
#define UMP_WORDS_MAX           4u
/** the packets a chain's head keeps of one cycle for the instruments its walk runs after it (a layer, #300); past that a
 * packet reaches the head alone and counts in each layer's note_drops as a dropped note */
#define UMP_CYCLE_PACKETS       256u

/** One packet of a cycle, kept at the frame it played at: what a chain's head hands its layers. */
struct ump_cycle_packet
{
    uint32_t frame;
    uint32_t count;
    uint32_t words[UMP_WORDS_MAX];
};

/** One packet in the ring: when it arrived, in JACK's clock (jack_get_time, microseconds), then its words (as many as
 * the record's size says). */
struct ump_input_record
{
    uint64_t usecs;
    uint32_t words[UMP_WORDS_MAX];
};

/**
 * RT: the JACK frame of time `usecs` (JACK's clock), from the cycle's times as jack_get_cycle_times gives them: its
 * first frame `cycle_frames` at `cycle_usecs`, the next cycle due at `next_usecs`, `nframes` frames between. A time
 * before or after the cycle is extrapolated at the same rate. With no span (next_usecs not after cycle_usecs) every
 * time is the cycle's first frame.
 */
static inline uint32_t ump_input_frame_of(uint64_t usecs, uint32_t cycle_frames, uint64_t cycle_usecs, uint64_t next_usecs,
                                          uint32_t nframes)
{
    const double span = (double)(int64_t)(next_usecs - cycle_usecs);
    const double off = (double)(int64_t)(usecs - cycle_usecs);
    double frames;

    if (span <= 0)
        return cycle_frames;
    frames = off * (double)nframes / span;
    return cycle_frames + (uint32_t)(int32_t)(frames < 0 ? frames - 0.5 : frames + 0.5);
}

/** "off", "alsa" or "jack" as its mode: 1, or 0 for another word */
static inline int ump_input_word(const char *word, int *mode)
{
    if (!strcmp(word, "off"))
        *mode = UMP_INPUT_OFF;
    else if (!strcmp(word, "alsa"))
        *mode = UMP_INPUT_ALSA;
    else if (!strcmp(word, "jack"))
        *mode = UMP_INPUT_JACK;
    else
        return 0;
    return 1;
}

/**
 * RT: the frame of a cycle of `nframes` starting at JACK frame `cycle_start` (jack_last_frame_time) that a packet which
 * arrived at JACK frame `frame` plays at: the previous cycle's span is laid on this one, so every packet is late by one
 * period and the spacing between packets is kept to the frame. A packet older than that span plays at frame 0; one that
 * arrived in this cycle or later is not yet due: -1, it waits in the ring for the next cycle. Frame times wrap at 2^32
 * and are compared as their difference.
 */
static inline int64_t ump_input_place(uint32_t frame, uint32_t cycle_start, uint32_t nframes)
{
    const int32_t offset = (int32_t)(frame - (cycle_start - nframes));

    if (offset >= (int32_t)nframes)
        return -1;
    return offset < 0 ? 0 : offset;
}

/**
 * RT: hand every packet of `ring` due in this cycle to `in`, in order and at its frame (ump_input_place), never before
 * the frame of the packet before it; one not yet due and the ones after it stay. `in` is called as
 * in(ctx, frame, words, count). No allocation, no lock, no call out but `in`. Returns the packets handed.
 */
static inline uint32_t ump_input_drain(struct omx_msgring *ring, uint32_t cycle_frames, uint64_t cycle_usecs, uint64_t next_usecs,
                                       uint32_t nframes,
                                       void (*in)(void *ctx, uint32_t frame, const uint32_t *words, size_t count), void *ctx)
{
    const void *m;
    uint32_t size, handed = 0, last = 0;

    while ((m = omx_msgring_peek(ring, &size)) != NULL)
    {
        struct ump_input_record r;
        int64_t at;

        if (size < sizeof(uint64_t) + sizeof(uint32_t) || size > sizeof(r))
        {
            omx_msgring_pop(ring);      // no record of ours: never left to block the ring
            continue;
        }
        memcpy(&r, m, size);
        at = ump_input_place(ump_input_frame_of(r.usecs, cycle_frames, cycle_usecs, next_usecs, nframes), cycle_frames, nframes);
        if (at < 0)
            break;
        if ((uint32_t)at < last)
            at = last;
        last = (uint32_t)at;
        in(ctx, (uint32_t)at, r.words, (size - sizeof(uint64_t)) / sizeof(uint32_t));
        omx_msgring_pop(ring);
        handed++;
    }
    return handed;
}

/* the sequencer side (ump_input.c), on the control thread: the client and its reader thread, one port per instance */

/** whether this build reads the ALSA sequencer (alsa-lib found at build time) */
int ump_input_alsa_built(void);
/** JACK's clock in microseconds (jack_get_time), read by the reader thread: it needs no client, so the reader never
 * touches one the control thread may be closing. */
typedef uint64_t (*ump_input_clock_fn)(void);
/** Open the host's sequencer client in UMP MIDI 2.0 mode, its timestamping queue and its reader thread, which dates
 * each packet with `clock`. 0, or -1 with the reason on stderr. */
int ump_input_start(ump_input_clock_fn clock);
/** Close the client: every port, the queue and the thread. */
void ump_input_stop(void);
/** A port of the client for instance `instance`, named effect_<instance>, whose packets go into `ring` (the reader
 * thread is its only producer). The port number, or -1. */
int ump_input_port_open(int instance, struct omx_msgring *ring);
/** Delete port `port`; once it returns the reader thread no longer touches its ring. */
void ump_input_port_close(int port);
/** The client's number, -1 with none. */
int ump_input_client(void);
/** Packets the ring of port `port` had no room for. */
uint32_t ump_input_port_dropped(int port);

#endif
