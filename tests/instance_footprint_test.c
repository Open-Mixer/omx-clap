/* SPDX-License-Identifier: GPL-3.0-or-later */
/* Copyright (C) 2026 Pau Aliagas <linuxnow@gmail.com> */
/*
 * instance_footprint_test.c: an instance holds what its plugin declares (omx-clap#277). The heap an instance takes
 * is measured, not its struct's size guessed: the test defines the whole malloc family, so every allocation the core
 * and the plugin make lands here, and counts the bytes live (malloc_usable_size) and the calls inside the RT.
 *
 *   ./tests/instance_footprint_test <fake.clap>
 *
 *  1. A STEREO EFFECT WITH NO AUXILIARY PORT AND NO NOTE PORT holds no auxiliary or note capacity: open, activate and
 *     publish together stay under FOOTPRINT_PLAIN_MAX bytes of heap, its plugin's own state included and the property
 *     ring it declares (the passthrough fake presents org.openmixer.properties/1) left out. Before #277 every instance held 64 auxiliary
 *     ports of 64 channels a side and a note input's ids and block storage, ~270 KB, whatever it declared.
 *  2. ONE STEREO AUXILIARY OUTPUT costs a port's worth more, under FOOTPRINT_PER_PORT_MAX bytes: the storage follows the
 *     declaration, port by port.
 *  3. A NOTE INPUT costs its storage, and only a plugin that declares one pays it: at least the note ids, at most the
 *     ids and a block's notes and sysex.
 *  4. THE LIMITS STILL HOLD: a plugin declaring 64 auxiliary inputs and 64 outputs of 64 channels opens and activates,
 *     and holds at least the 2 x 64 x 64 channel slots it declared.
 *  5. THE RT ALLOCATES NOTHING: no malloc, calloc, realloc or free inside omx_clap_host_run, on any of them.
 *
 * make test-footprint runs it, then builds the core with OMX_CLAP_SABOTAGE_FIXED_CAPACITY (every instance sized to the
 * limits again, as before #277) and requires the same test to fail.
 */

#include <malloc.h>
#include <pthread.h>
#include <stdint.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>

#include <omx-clap/host.h>

/* the ceilings, in bytes of live heap. The plain one is the measured 2-in/2-out instance (22 112 B, the parameter queue
 * 6 144 B, the read-back shadows) and the fake's own state (16 680 B), 45 584 B, with a margin; the 64x64 auxiliary and
 * note capacity it replaced was 240 112 B of every instance, 269 856 B of struct alone */
#define FOOTPRINT_PLAIN_MAX     49152u
#define FOOTPRINT_PER_PORT_MAX  2048u
/* a declared note input's ids and what each of its channels last sent */
#define NOTE_IDS_BYTES          (sizeof(struct omx_clap_note_ids) + OMX_CLAP_CHANNELS * sizeof(struct omx_clap_channel_kept))
/* a block's notes and the bytes of its sysex slots, what a declared note input holds beside its ids */
#define NOTE_STORE_BYTES        (OMX_HOSTED_STAGE_NOTES_PER_BLOCK * sizeof(union omx_clap_note) + OMX_CLAP_SYSEX_PER_BLOCK * OMX_CLAP_SYSEX_MAX_BYTES)
#define BLOCK                   128u
#define BLOCKS                  64u

static int failures = 0;

#define CHECK(cond, ...)                                   \
  do {                                                     \
    if (cond) {                                            \
      printf("ok   ");                                     \
    } else {                                               \
      printf("FAIL %s:%d: ", __FILE__, __LINE__);          \
      failures++;                                          \
    }                                                      \
    printf(__VA_ARGS__);                                   \
    printf("\n");                                          \
  } while (0)

/* ---- the malloc family, defined here: the library's calls and the plugin's bind to these ---- */
extern void *__libc_malloc(size_t);
extern void *__libc_calloc(size_t, size_t);
extern void *__libc_realloc(void *, size_t);
extern void __libc_free(void *);
extern void *__libc_memalign(size_t, size_t);

static volatile long long g_live = 0;
static volatile int g_in_rt = 0, g_rt_calls = 0;

static void *took(void *p)
{
    if (p)
        __atomic_add_fetch(&g_live, (long long)malloc_usable_size(p), __ATOMIC_RELAXED);
    return p;
}

void *malloc(size_t n) { g_rt_calls += g_in_rt; return took(__libc_malloc(n)); }
void *calloc(size_t a, size_t b) { g_rt_calls += g_in_rt; return took(__libc_calloc(a, b)); }
void free(void *p)
{
    g_rt_calls += g_in_rt;
    if (p)
        __atomic_sub_fetch(&g_live, (long long)malloc_usable_size(p), __ATOMIC_RELAXED);
    __libc_free(p);
}
void *realloc(void *p, size_t n)
{
    g_rt_calls += g_in_rt;
    if (p)
        __atomic_sub_fetch(&g_live, (long long)malloc_usable_size(p), __ATOMIC_RELAXED);
    return took(__libc_realloc(p, n));
}
void *memalign(size_t a, size_t n) { g_rt_calls += g_in_rt; return took(__libc_memalign(a, n)); }
void *aligned_alloc(size_t a, size_t n) { return memalign(a, n); }
int posix_memalign(void **out, size_t a, size_t n)
{
    void *p = memalign(a, n);

    if (!p)
        return 12;
    *out = p;
    return 0;
}

static const char *g_path;

/* what an instance's plugin declared besides its ports, taken out of the measure: the property ring of a plugin that
 * presents org.openmixer.properties/1 (the passthrough fake does), its own declaration and not port capacity */
static long long declared_besides(const struct omx_clap_instance *in)
{
    return in->n_properties ? (long long)OMX_CLAP_HOST_PROPERTY_RING_BYTES : 0;
}

/* the live heap one more instance of `id` takes, open to published, after BLOCKS blocks; the binary is already loaded
 * by the caller's first instance, so its own load is not counted. -1 when it does not open or activate. */
static long long footprint(const char *id, struct omx_clap_instance **keep)
{
    char why[OMX_CLAP_WHY_MAX] = "";
    struct omx_clap_instance *in = NULL;
    float l[BLOCK], r[BLOCK];
    const long long before = g_live;

    if (omx_clap_host_open(g_path, id, &in, why) != 0 || omx_clap_host_activate(in, 48000.0, BLOCK, why) != 0)
    {
        printf("     %s: %s\n", id, why);
        if (in)
            omx_clap_host_close(in);
        return -1;
    }
    omx_clap_host_publish(in, pthread_self());
    for (uint32_t b = 0; b < BLOCKS; b++)
    {
        for (uint32_t i = 0; i < BLOCK; i++)
            l[i] = r[i] = (float)((b * BLOCK + i) % 97u) / 97.0f - 0.5f;
        g_in_rt = 1;
        omx_clap_host_run(in, l, r, BLOCK);
        g_in_rt = 0;
    }
    *keep = in;
    return g_live - before - declared_besides(in);
}

static void done(struct omx_clap_instance *in)
{
    if (!in)
        return;
    omx_clap_host_unpublish(in, 10, 1000);
    omx_clap_host_close(in);
}

int main(int argc, char **argv)
{
    static const char *PLAIN = "org.omx-clap-host.test.passthrough", *AUXOUT = "org.omx-clap-host.test.auxout",
                      *NOTES = "org.omx-clap-host.test.notes", *AUX_MAX = "org.omx-clap-host.test.aux-max";
    struct omx_clap_instance *loaded = NULL, *plain = NULL, *aux = NULL, *notes = NULL, *max = NULL;
    struct omx_clap_host_config config;
    long long a, b, c, d;

    if (argc < 2)
    {
        fprintf(stderr, "usage: %s <fake.clap>\n", argv[0]);
        return 2;
    }
    g_path = argv[1];
    omx_clap_host_config_default(&config);
    config.note_inputs = 1;     // the configuration admits a note input: only a plugin that declares one may take it
    if (omx_clap_host_configure(&config) != 0)
    {
        fprintf(stderr, "configure refused\n");
        return 2;
    }

    // the binary's load and the library's first use, paid by an instance not measured
    CHECK(footprint(PLAIN, &loaded) > 0, "the fake loads and its first instance runs");

    a = footprint(PLAIN, &plain);
    CHECK(a > 0 && a <= (long long)FOOTPRINT_PLAIN_MAX,
          "1. a stereo effect with no auxiliary and no note port holds %lld B of heap, at most %u: no 64x64 auxiliary or note capacity",
          a, FOOTPRINT_PLAIN_MAX);

    b = footprint(AUXOUT, &aux);
    CHECK(b > 0 && a > 0 && b - a <= (long long)FOOTPRINT_PER_PORT_MAX,
          "2. one stereo auxiliary output adds %lld B, at most %u: its storage follows the declared port", b - a, FOOTPRINT_PER_PORT_MAX);

    c = footprint(NOTES, &notes);
    CHECK(c > 0 && a > 0 && c - a >= (long long)NOTE_IDS_BYTES && c - a <= (long long)(NOTE_IDS_BYTES + NOTE_STORE_BYTES + FOOTPRINT_PER_PORT_MAX),
          "3. a declared note input adds %lld B: its ids and what its channels last sent (%zu) and a block's notes and sysex (%zu), held only where it is declared",
          c - a, (size_t)NOTE_IDS_BYTES, (size_t)NOTE_STORE_BYTES);

    d = footprint(AUX_MAX, &max);
    CHECK(d > 0 && d >= (long long)(2u * OMX_HOSTED_STAGE_AUX_OUTPUTS * OMX_HOSTED_STAGE_PORT_CHANNELS * sizeof(float *)),
          "4. 64 auxiliary ports of 64 channels a side still open and run, holding what they declare (%lld B)", d);

    CHECK(g_rt_calls == 0, "5. no allocation or free inside omx_clap_host_run, on any of them (%d)", g_rt_calls);

    printf("footprint: plain %lld B, +aux out %lld B, +note input %lld B, 64x64 aux %lld B (instance struct %zu B, stage %zu B)\n", a,
           b - a, c - a, d, sizeof(struct omx_clap_instance), sizeof(struct omx_clap_stage));
    done(max);
    done(notes);
    done(aux);
    done(plain);
    done(loaded);
    if (failures)
    {
        fprintf(stderr, "instance_footprint: %d failure(s)\n", failures);
        return 1;
    }
    printf("instance_footprint: all passed\n");
    return 0;
}
