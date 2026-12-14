/* SPDX-License-Identifier: GPL-3.0-or-later */
/* Copyright (C) 2026 Pau Aliagas <linuxnow@gmail.com> */
/*
 * The audio thread's half of the MIDI 2.0 input (src/ump_input.h, plugin-hostd#363), closed form, no audio server:
 *  1. ump_input_place: a packet of the previous cycle's span lands on the same frame of this one, an older one on frame
 *     0, one of this cycle or later waits; across the 2^32 wrap of JACK's frame time too.
 *  2. ump_input_frame_of: JACK's microseconds to a frame from the cycle's times, before, inside and after the cycle.
 *  3. ump_input_drain into the one note layer: packets pushed as the sequencer's reader pushes them reach the plugin's
 *     event list at their frames, in order, a per-note pitch bend as TUNING of the right note id; one not yet due stays
 *     in the ring for the next cycle; a packet that would go back in time is held at the frame before it; nothing is
 *     allocated.
 */
#include <clap/clap.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>

#include <omx-dsp/definitions.h>
#include <omx-clap/stage.h>
#include "ump_input.h"

static volatile int in_rt = 0, rt_allocs = 0;
void *__real_malloc(size_t);
void *__real_calloc(size_t, size_t);
void *__real_realloc(void *, size_t);
void __real_free(void *);
void *__wrap_malloc(size_t n) { rt_allocs += in_rt; return __real_malloc(n); }
void *__wrap_calloc(size_t a, size_t b) { rt_allocs += in_rt; return __real_calloc(a, b); }
void *__wrap_realloc(void *p, size_t n) { rt_allocs += in_rt; return __real_realloc(p, n); }
void __wrap_free(void *p) { rt_allocs += in_rt; __real_free(p); }

static int failures = 0;
#define CHECK(cond, ...)                                   \
  do {                                                     \
    if (!(cond)) {                                         \
      failures++;                                          \
      fprintf(stderr, "FAIL %s:%d: ", __FILE__, __LINE__); \
      fprintf(stderr, __VA_ARGS__);                        \
      fprintf(stderr, "\n");                               \
    }                                                      \
  } while (0)

#define UMP4(st, ch, idx, lo) (0x40000000u | (uint32_t)(st) << 20 | (uint32_t)(ch) << 16 | (uint32_t)(idx) << 8 | (uint32_t)(lo))

static struct omx_clap_stage NS;
static struct omx_clap_note_ids NI;
static struct omx_clap_mpe_zones MZ;
static union omx_clap_note notes[OMX_HOSTED_STAGE_NOTES_PER_BLOCK];
static uint8_t sysex[OMX_CLAP_SYSEX_PER_BLOCK][OMX_CLAP_SYSEX_MAX_BYTES];

static void stage_up(void) {
  memset(&NS, 0, sizeof NS);
  memset(&NI, 0, sizeof NI);
  memset(&MZ, 0, sizeof MZ);
  NS.note_inputs = 1;
  NS.note_dialect = NS.note_dialects = CLAP_NOTE_DIALECT_CLAP;
  NS.bend_semitones = OMX_CLAP_BEND_SEMITONES_DEFAULT;
  NS.out_events.ctx = &NS;
  NS.out_events.try_push = omx_clap_out_push;
  NS.notes = notes;
  NS.sysex_bytes = sysex;
  omx_clap_note_ids_bind(&NI, &NS, 1000);
}

static void into_stage(void *ctx, uint32_t frame, const uint32_t *words, size_t count) {
  (void)ctx;
  omx_clap_ump_in_ids(&NS, &NI, &MZ, frame, words, count);
}

/* a packet as the reader pushes it: its time, then its words */
static void push(struct omx_msgring *r, uint64_t usecs, uint32_t w0, uint32_t w1) {
  struct ump_input_record rec = {usecs, {w0, w1, 0, 0}};
  const uint32_t count = omx_clap_ump_words(w0);
  CHECK(omx_msgring_push(r, &rec, (uint32_t)(sizeof(uint64_t) + sizeof(uint32_t) * count)) == 0, "the ring takes a packet");
}

int main(void) {
  /* 1. placement */
  CHECK(ump_input_place(1000 - 256, 1000, 256) == 0 && ump_input_place(999, 1000, 256) == 255 && ump_input_place(900, 1000, 256) == 156,
        "the previous cycle's span lands on this one frame for frame (%lld)", (long long)ump_input_place(900, 1000, 256));
  CHECK(ump_input_place(1000, 1000, 256) == -1 && ump_input_place(1300, 1000, 256) == -1, "a packet of this cycle or later waits");
  CHECK(ump_input_place(100, 1000, 256) == 0, "a packet older than the span plays at frame 0");
  CHECK(ump_input_place(0xffffff00u, 10, 256) == 0 && ump_input_place(5, 10, 256) == 251 && ump_input_place(0xfffffffbu, 10, 256) == 241,
        "across the wrap of JACK's frame time (%lld, %lld)", (long long)ump_input_place(5, 10, 256),
        (long long)ump_input_place(0xfffffffbu, 10, 256));

  /* 2. microseconds to frames: 480 frames over 10 000 us */
  CHECK(ump_input_frame_of(1000000, 48000, 1000000, 1010000, 480) == 48000 &&
            ump_input_frame_of(1002500, 48000, 1000000, 1010000, 480) == 48120 &&
            ump_input_frame_of(995000, 48000, 1000000, 1010000, 480) == 47760 &&
            ump_input_frame_of(1015000, 48000, 1000000, 1010000, 480) == 48720,
        "a time inside, before and after the cycle is its frame at the cycle's rate (%u)", ump_input_frame_of(995000, 48000, 1000000, 1010000, 480));
  CHECK(ump_input_frame_of(5, 7, 100, 100, 480) == 7, "no span: the cycle's first frame");

  /* 3. the drain: cycle 2 is frames 48480..48959 at 1 010 000 .. 1 020 000 us; packets of cycle 1's span play in it */
  {
    static uint8_t buf[UMP_RING_BYTES];
    struct omx_msgring ring;
    int32_t a, b;
    uint32_t n;

    CHECK(omx_msgring_init(&ring, buf, sizeof buf) == 0, "ring");
    stage_up();
    push(&ring, 1000000 + 1000, UMP4(0x9, 0, 60, 0), 0xffff0000u);   // frame 48048: note on, key 60
    push(&ring, 1000000 + 2000, UMP4(0x9, 0, 64, 0), 0x80000000u);   // frame 48096: note on, key 64
    push(&ring, 1000000 + 5000, UMP4(0x6, 0, 64, 0), 0xc0000000u);   // frame 48240: per-note bend +24 on key 64
    push(&ring, 1000000 + 4000, UMP4(0x6, 0, 60, 0), 0x40000000u);   // frame 48192, pushed after the one at 48240
    push(&ring, 1010000 + 500, UMP4(0xa, 0, 64, 0), 0xffffffffu);    // frame 48504: of cycle 2 itself, due in cycle 3
    in_rt = 1;
    n = ump_input_drain(&ring, 48480, 1010000, 1020000, 480, into_stage, NULL);
    in_rt = 0;
    a = NS.notes[0].note.note_id, b = NS.notes[1].note.note_id;
    CHECK(n == 4 && NS.n_notes == 4, "four packets of the previous span are due, the fifth waits (%u handed, %u events)", n, NS.n_notes);
    CHECK(NS.notes[0].header.type == CLAP_EVENT_NOTE_ON && NS.notes[0].header.time == 48 && NS.notes[0].note.velocity == 1.0 &&
              NS.notes[1].header.type == CLAP_EVENT_NOTE_ON && NS.notes[1].header.time == 96 && NS.notes[1].note.velocity == 0x8000 / 65535.0,
          "the note ons at frames 48 and 96, their 16-bit velocities whole (%u, %u)", NS.notes[0].header.time, NS.notes[1].header.time);
    CHECK(NS.notes[2].header.type == CLAP_EVENT_NOTE_EXPRESSION && NS.notes[2].expr.expression_id == CLAP_NOTE_EXPRESSION_TUNING &&
              NS.notes[2].expr.note_id == b && b != a && NS.notes[2].expr.key == 64 && NS.notes[2].expr.value == 24.0 &&
              NS.notes[2].header.time == 240,
          "the per-note bend reaches note id %d (key 64) at frame 240 as TUNING +24 (id %d, frame %u, %g)", b, NS.notes[2].expr.note_id,
          NS.notes[2].header.time, NS.notes[2].expr.value);
    CHECK(NS.notes[3].expr.note_id == a && NS.notes[3].expr.value == -24.0 && NS.notes[3].header.time == 240,
          "a packet that would go back in time (frame 192 after 240) is held at 240, on its own note id %d (%u)", a, NS.notes[3].header.time);
    CHECK(rt_allocs == 0, "the drain allocated nothing (%d)", rt_allocs);
    /* cycle 3: the waiting packet plays at its frame of cycle 2's span */
    NS.n_notes = 0;
    n = ump_input_drain(&ring, 48960, 1020000, 1030000, 480, into_stage, NULL);
    CHECK(n == 1 && NS.n_notes == 1 && NS.notes[0].header.time == 24 && NS.notes[0].expr.expression_id == CLAP_NOTE_EXPRESSION_PRESSURE &&
              NS.notes[0].expr.note_id == b && NS.notes[0].expr.value == 1.0,
          "the packet that waited plays in the next cycle at frame 24, PRESSURE of id %d (%u)", b, NS.notes[0].header.time);
    CHECK(omx_msgring_used(&ring) == 0, "the ring is empty");
  }

  printf("ump_input: %d failure(s)\n", failures);
  return failures ? 1 : 0;
}
