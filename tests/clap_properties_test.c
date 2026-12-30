/* SPDX-License-Identifier: GPL-3.0-or-later */
/* Copyright (C) 2026 Pau Aliagas <linuxnow@gmail.com> */
/*
 * clap_properties_test.c: org.openmixer.properties/1 end to end through this host and the LV2 adapter (lv2-as-clap-adapter
 * spec §10.3, omx-clap#15), on omx-property-fixture.lv2: its atom:Path `gainfile` names a file holding a gain in dB,
 * its atom:String `label` is free text.
 *
 *   count    the host answers the properties' event space, so the plugin presents both, with their kinds and flags
 *   level    the path set to a file holding -12 moves the output by -12.00 dB against the unset level (the level moved:
 *            the positive control), and get reads the path back
 *   text     the label round-trips byte for byte, multi-byte UTF-8 included
 *   state    a state saved and loaded into a fresh instance keeps the path and the level
 *   portable a state saved into a folder that holds the file names it relative to that folder; the folder moved whole,
 *            a fresh instance loaded from the new place plays at -12.00 dB and reads the file at its new place
 *            (lv2-as-clap-adapter spec §6.5, owner 2026-12-04)
 *   rooted   a state saved into a folder elsewhere names a file under a declared data root by the root's token,
 *            <files:User>/Samples/gain.txt, never the root's directory; the root moved (another image, another
 *            device) and declared again, a fresh instance loaded from the state plays at -12.00 dB and reads the file
 *            under the moved root; a root inside another wins, and a file under no root stays absolute (spec §6.5,
 *            owner 2026-12-10)
 *   asked    the #asked twin, Sfizz's way (plugin-hostd#396): it echoes no set, holds a path only once it read the file,
 *            and answers a patch:Get with an object of its own type on an output that lists more than patch:Message.
 *            Its value is what the plugin answers: "" right after the set while the file is unread (never the host's
 *            write), the path once the level moved, and the path a restored state holds in a fresh instance
 *   byref    the #byref twin, drumkv1's way (omx-clap#351): its worker request points into the patch input the run
 *            read, and work() reads through it two blocks later, while the host writes a label into every block's
 *            input. BYREF_ROUNDS loads on one instance, a -12 dB and a -6 dB file in turn: every one plays at its
 *            level. A host that writes a later block's input over the bytes a run scheduled work from loads a
 *            clobbered path, and the level stays where it was or falls to 0 dB
 *   nosize   the #nosize twin, eg-params' way: no rsz:minimumSize, so the host alone sizes the buffer: a path and a label of
 *            4095 bytes each are taken and reach the plugin whole, the file it names is kept by the state, and one byte
 *            more is refused
 *   saved    a state saved right after a file was set, the cycles running on a thread of their own: SAVED_ROUNDS times two
 *            files in turn, on the first plugin and on the asked twin, whose state names a file only once its worker's
 *            answer is back: every state names the file just set. And a host whose cycles stand still is not held up
 *   notes    the #nosize-midi twin, its patch input the MIDI input too: a path of 4095 bytes arrives in a block that
 *            carries NOTES notes
 *
 * Usage: clap_properties_test <build/lv2 directory>     (PROPERTIES_TEST_DATA=<bundle>: a data bundle loaded first)
 */
#include <limits.h>
#include <math.h>
#include <pthread.h>
#include <stdatomic.h>
#include <glob.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <time.h>
#include <unistd.h>
#include <sys/stat.h>

#include <omx-clap/host.h>
#include <omx-clap/hosted_stage_limits.h>
#include <omx-clap/lv2.h>

#define BLOCK 64u
#define RATE 48000.0
#define FIXTURE_URI "urn:openmixer:test:property-fixture"
#define ASKED_URI FIXTURE_URI "#asked"
#define GAINFILE_URI FIXTURE_URI "#gainfile"
#define LABEL_URI FIXTURE_URI "#label"
#define BYREF_URI FIXTURE_URI "#byref"
#define BYREF_ROUNDS 50u
#define BYREF_BUSY_BLOCKS 8u    // the blocks after the set that each carry a label write
#define NOSIZE_URI FIXTURE_URI "#nosize"
#define NOSIZE_MIDI_URI FIXTURE_URI "#nosize-midi"
#define LONGEST 4095u           // the longest text a property takes: LV2_CORE_TEXT_MAX less its NUL
#define NOTES 40u               // the notes beside a text in one block of the shared port
#define WAIT_BLOCKS 4000u
#define SAVED_ROUNDS 20u
#define SAVED_WAIT_US 5000000u  // what a save may wait for a plugin to have its file: far above what this one needs

static int g_failures;
#define CHECK(cond, ...)                                                                                                    \
    do                                                                                                                      \
    {                                                                                                                       \
        if (cond)                                                                                                           \
        {                                                                                                                   \
            printf("ok   " __VA_ARGS__);                                                                                    \
            printf("\n");                                                                                                   \
        }                                                                                                                   \
        else                                                                                                                \
        {                                                                                                                   \
            printf("FAIL " __VA_ARGS__);                                                                                    \
            printf("\n");                                                                                                   \
            g_failures++;                                                                                                   \
        }                                                                                                                   \
    } while (0)

static float g_l[BLOCK], g_r[BLOCK];

/* one block of a constant 0.5 in, and the output's level: the first sample's magnitude (the gain is constant in a block) */
static float block(struct omx_clap_instance *in)
{
    for (uint32_t i = 0; i < BLOCK; i++)
        g_l[i] = g_r[i] = 0.5f;
    omx_clap_host_run(in, g_l, g_r, BLOCK);
    omx_clap_host_tick(in);
    return fabsf(g_l[BLOCK - 1]);
}

/* the instance stopped the way a host's audio thread stops it: the stop asked, one cycle runs and answers it, the
 * unpublish returns at once, and the instance is closed. (Unpublished with no cycle running, every stop waited its whole
 * timeout: 15 stops a run, and the sabotage target runs this test once per arm.) */
static void stop_one(struct omx_clap_instance *in)
{
    omx_clap_request_stop(&in->stage);
    block(in);
    CHECK(omx_clap_host_unpublish(in, 10, 1000000) == 0, "the stop is answered by the cycle, the unpublish returns at once");
    omx_clap_host_close(in);
}

/* blocks until the level differs from `from` by more than `by`, or WAIT_BLOCKS ran: the level then */
static float level_after(struct omx_clap_instance *in, float from, float by)
{
    float l = block(in);

    for (uint32_t n = 0; n < WAIT_BLOCKS && fabsf(l - from) <= by; n++)
    {
        usleep(250);
        l = block(in);
    }
    return l;
}

/* blocks until the level holds for 16 blocks (a fade-in or a worker's reply passed), or WAIT_BLOCKS ran: the level then */
static float level_steady(struct omx_clap_instance *in)
{
    float l = block(in), was = -1.0f;
    uint32_t held = 0;

    for (uint32_t n = 0; n < WAIT_BLOCKS && held < 16u; n++)
    {
        usleep(250);
        was = l;
        l = block(in);
        held = l == was ? held + 1u : 0u;
    }
    return l;
}

/* blocks until get answers `want` for `id`, or WAIT_BLOCKS ran: 1 when it did */
static int reads_back(struct omx_clap_instance *in, clap_id id, const char *want)
{
    char got[OMX_CLAP_PROPERTY_VALUE_MAX];

    for (uint32_t n = 0; n < WAIT_BLOCKS; n++)
    {
        const int32_t len = omx_clap_host_property_get(in, id, got, sizeof(got));

        if (len == (int32_t)strlen(want) && strcmp(got, want) == 0)
            return 1;
        usleep(250);
        (void)block(in);
    }
    return 0;
}

static int find(struct omx_clap_instance *in, const char *symbol, omx_clap_property_info_t *info)
{
    const uint32_t n = omx_clap_host_property_count(in);

    for (uint32_t i = 0; i < n; i++)
        if (omx_clap_host_property_info(in, i, info) == 0 && strcmp(info->symbol, symbol) == 0)
            return 1;
    return 0;
}

/* opened, its state loaded when one is given (the adapter applies a held state at its plugin's activate, as a fresh
 * instance's restore), then activated: no cycle may run it yet */
static struct omx_clap_instance *open_idle(const clap_plugin_entry_t *entry, const char *uri, const void *state, size_t len)
{
    char why[OMX_CLAP_WHY_MAX] = "";
    struct omx_clap_instance *in = NULL;

    CHECK(omx_clap_host_open_entry(entry, uri, &in, why) == 0 && in, "%s opens through the adapter (%s)", uri, why);
    if (!in)
        return NULL;
    if (state)
    {
        const int loaded = omx_clap_host_state_load(in, state, len);

        CHECK(loaded == 0, "a fresh instance loads the state (%d)", loaded);
    }
    CHECK(omx_clap_host_activate(in, RATE, BLOCK, why) == 0, "it activates (%s)", why);
    return in;
}

/* open_idle, and its cycles started on this thread */
static struct omx_clap_instance *open_uri(const clap_plugin_entry_t *entry, const char *uri, const void *state, size_t len)
{
    struct omx_clap_instance *in = open_idle(entry, uri, state, len);

    if (in)
        omx_clap_host_publish(in, pthread_self());
    return in;
}

/* cycles on a thread of their own, as an audio server runs them: one a millisecond from go 1 until go 2 */
struct cycles
{
    struct omx_clap_instance *in;
    atomic_int go;
};

static void *cycles_run(void *arg)
{
    struct cycles *c = arg;
    float l[BLOCK] = { 0 }, r[BLOCK] = { 0 };
    int go;

    while ((go = atomic_load(&c->go)) != 2)
    {
        if (go)
            omx_clap_host_run(c->in, l, r, BLOCK);
        usleep(1000);
    }
    return NULL;
}

/* saved: `first` and `second` set in turn on `uri`, a state saved at once after each: every one names the file just set */
static void saved_at_once(const clap_plugin_entry_t *entry, const char *uri, const char *what, const char *first, const char *second)
{
    static unsigned char state[65536];
    char why[OMX_CLAP_LV2_WHY_MAX] = "";
    struct cycles c = { open_idle(entry, uri, NULL, 0), 0 };
    struct timespec t0, t1;
    uint32_t round, settled = 0, named = 0;
    pthread_t thread;
    size_t len;
    int ret;

    if (!c.in)
        return;
    if (pthread_create(&thread, NULL, cycles_run, &c) != 0)
    {
        CHECK(0, "saved: %s: no thread for its cycles", what);
        return;
    }
    omx_clap_host_publish(c.in, thread);
    atomic_store(&c.go, 1);
    for (round = 0; round < SAVED_ROUNDS; round++)
    {
        const char *file = round & 1u ? second : first;

        if (omx_clap_lv2_patch_text_set(c.in->plugin, GAINFILE_URI, file, why) != 0)
            continue;
        settled += omx_clap_lv2_settle(c.in->plugin, SAVED_WAIT_US) == 0;
        len = 0;
        if (omx_clap_host_state_save(c.in, state, sizeof(state) - 1u, &len) != 0)
            continue;
        state[len] = '\0';
        named += strstr((const char *)state, file) != NULL;
    }
    CHECK(settled == SAVED_ROUNDS, "saved: %s: the plugin has each file in time (%u of %u, %s)", what, settled, SAVED_ROUNDS, why);
    CHECK(named == SAVED_ROUNDS, "saved: %s: a state saved right after a file was set names it (%u of %u)", what, named, SAVED_ROUNDS);
    omx_clap_request_stop(&c.in->stage);
    CHECK(omx_clap_host_unpublish(c.in, 10, 1000000) == 0, "saved: %s: it stops", what);
    atomic_store(&c.go, 2);
    pthread_join(thread, NULL);
    // no cycle runs any more: the file stays on its way, and the save goes on without it long before its time is over
    CHECK(omx_clap_lv2_patch_text_set(c.in->plugin, GAINFILE_URI, first, why) == 0, "saved: %s: a file no block takes (%s)", what, why);
    clock_gettime(CLOCK_MONOTONIC, &t0);
    ret = omx_clap_lv2_settle(c.in->plugin, SAVED_WAIT_US);
    clock_gettime(CLOCK_MONOTONIC, &t1);
    CHECK(ret == -1 && t1.tv_sec - t0.tv_sec < 3, "saved: %s: with no cycle it is told so (%d) and not held up", what, ret);
    omx_clap_host_close(c.in);
}

/* a load is newer than every text set before it: the state's label stays, over a set the plugin was not yet given and at a
 * new rate, whose handle is told what the host set since */
static void loaded_over(struct omx_clap_instance *in, clap_id id, const void *state, size_t len, const char *label)
{
    char why[OMX_CLAP_WHY_MAX] = "";

    CHECK(omx_clap_host_property_set(in, id, "one", why) == 0 && reads_back(in, id, "one"), "loaded over: another label is set (%s)", why);
    omx_clap_request_stop(&in->stage);
    CHECK(omx_clap_host_property_set(in, id, "two", why) == 0, "loaded over: and a third one no block takes (%s)", why);
    (void)block(in);
    CHECK(omx_clap_host_state_load(in, state, len) == 0, "loaded over: the state loads");
    omx_clap_arm(&in->stage);
    (void)level_steady(in);
    CHECK(reads_back(in, id, label), "loaded over: the label is the state's, not the one that waited");
    omx_clap_request_stop(&in->stage);
    (void)block(in);
    CHECK(omx_clap_host_unpublish(in, 10, 1000000) == 0, "loaded over: it stops");
    omx_clap_host_deactivate(in);
    CHECK(omx_clap_host_activate(in, 2.0 * RATE, BLOCK, why) == 0, "loaded over: it activates at twice the rate (%s)", why);
    omx_clap_host_publish(in, pthread_self());
    (void)level_steady(in);
    CHECK(reads_back(in, id, label), "loaded over: the label is still the state's");
}

static struct omx_clap_instance *open_one(const clap_plugin_entry_t *entry, const void *state, size_t len)
{
    return open_uri(entry, FIXTURE_URI, state, len);
}

/* the asked twin's gainfile as the plugin holds it: asked (a patch:Get naming it), blocks run until its report count
 * moved (or WAIT_BLOCKS), then read; 1 when it reads `want` */
static int asked_reads(struct omx_clap_instance *in, const char *want, char *got, uint32_t size)
{
    uint32_t before = 0, n;

    got[0] = '\0';
    if (!omx_clap_lv2_patch_text_ask(in->plugin, GAINFILE_URI, &before))
        return 0;
    for (n = 0; n < WAIT_BLOCKS; n++)
    {
        const uint32_t now = omx_clap_lv2_patch_text_reports(in->plugin, GAINFILE_URI);

        if (now != before && !(now & 1u))
            break;
        usleep(250);
        (void)block(in);
    }
    omx_clap_lv2_patch_text_get(in->plugin, GAINFILE_URI, got, size);
    return strcmp(got, want) == 0;
}

/* `file` spelled in LONGEST bytes, the '/' before its name repeated: the same file to the plugin that opens it.
 * PRE: `file` is absolute and shorter than LONGEST; `out` holds LONGEST + 1 bytes. */
static void path_longest(const char *file, char *out)
{
    const char *name = strrchr(file, '/');
    const size_t head = (size_t)(name - file), tail = strlen(name);

    memset(out, '/', LONGEST);
    memcpy(out, file, head);
    memcpy(out + LONGEST - tail, name, tail + 1u);
}

/* nosize and notes: the longest path and label a plugin that declares no rsz:minimumSize takes, `file` holding -12 dB */
static void longest_texts(const clap_plugin_entry_t *entry, const char *uri, const char *what, const char *file, uint32_t notes)
{
    static char longest[LONGEST + 1u], label[LONGEST + 1u], over[LONGEST + 2u];
    static unsigned char state[65536];
    char why[OMX_CLAP_LV2_WHY_MAX] = "";
    struct omx_clap_instance *a = open_uri(entry, uri, NULL, 0), *b;
    omx_clap_lv2_text_info_t info;
    omx_clap_property_info_t path, text;
    size_t state_len = 0;
    float unset, set;
    uint32_t i;

    if (!a)
        return;
    path_longest(file, longest);
    memset(label, 'L', LONGEST);
    memset(over, 'o', LONGEST + 1u);
    for (i = 0; i < omx_clap_lv2_patch_text_count(a->plugin); i++)
        CHECK(omx_clap_lv2_patch_text_info(a->plugin, i, &info) && info.max_bytes == LONGEST, "%s: %s takes %u bytes (%u)", what,
              info.uri, LONGEST, info.max_bytes);
    CHECK(find(a, "gainfile", &path) && find(a, "label", &text), "%s: both properties are presented", what);
    CHECK(a->note_inputs == (notes ? 1u : 0u), "%s: %u note input(s)", what, a->note_inputs);
    unset = level_steady(a);
    CHECK(omx_clap_lv2_patch_text_set(a->plugin, GAINFILE_URI, longest, why) == 0, "%s: a path of %zu bytes is taken (%s)", what,
          strlen(longest), why);
    for (i = 0; i < notes; i++)
    {
        const uint8_t on[3] = { 0x90, (uint8_t)(36u + i), 100 };

        omx_clap_host_note_in(a, 0, on, sizeof(on));
    }
    (void)block(a);
    CHECK(omx_clap_lv2_patch_text_set(a->plugin, GAINFILE_URI, longest, why) == 0, "%s: that block took the path beside its %u notes (%s)",
          what, notes, why);
    (void)level_after(a, unset, 1e-6f);
    set = level_steady(a);
    CHECK(fabs(20.0 * log10((double)set / (double)unset) + 12.0) < 0.01, "%s: the plugin opens the file it names, -12.00 dB (%.3f)", what,
          20.0 * log10((double)set / (double)unset));
    CHECK(reads_back(a, path.id, longest), "%s: and the plugin says the same %u bytes back", what, LONGEST);
    CHECK(omx_clap_host_state_save(a, state, sizeof(state), &state_len) == 0 && state_len > 0, "%s: the state saves (%zu bytes)", what,
          state_len);
    CHECK(omx_clap_lv2_patch_text_set(a->plugin, LABEL_URI, label, why) == 0, "%s: a label of %u bytes is taken (%s)", what, LONGEST, why);
    CHECK(reads_back(a, text.id, label), "%s: and the plugin says it back", what);
    CHECK(omx_clap_lv2_patch_text_set(a->plugin, LABEL_URI, over, why) == -1 && !strcmp(why, "hosting.patch.too-large"),
          "%s: one byte more is refused (%s)", what, why);
    stop_one(a);
    if (!(b = open_uri(entry, uri, state, state_len)))
        return;
    set = level_steady(b);
    CHECK(fabs(20.0 * log10((double)set / 0.5) + 12.0) < 0.01, "%s: a fresh instance plays the state at -12.00 dB (%.3f)", what,
          20.0 * log10((double)set / 0.5));
    stop_one(b);
}

int main(int argc, char **argv)
{
    char why[OMX_CLAP_WHY_MAX] = "", lv2_why[OMX_CLAP_LV2_WHY_MAX] = "";
    char bundle[PATH_MAX], dir[] = "/var/tmp/clap-properties.XXXXXX", root[PATH_MAX], file[PATH_MAX];
    static const char label[] = "Sala gran \xc3\xa0 la llum \xe2\x9c\x93";   // multi-byte UTF-8
    struct omx_clap_host_config host;
    omx_clap_lv2_config_t config = { omx_clap_lv2_provided, 1000u, OMX_HOSTED_STAGE_WORKER_RING_BYTES, 0u, 1u, NULL, NULL };
    const clap_plugin_entry_t *entry;
    struct omx_clap_instance *a, *b;
    omx_clap_property_info_t path, text;
    unsigned char state[65536];
    size_t state_len = 0;
    float unset, set, restored;
    FILE *f;

    if (argc < 2)
    {
        fprintf(stderr, "usage: %s <build/lv2 directory>\n", argv[0]);
        return 2;
    }
    if (!mkdtemp(dir))
        return 2;
    snprintf(root, sizeof(root), "%s/state", dir);
    config.state_root = root;
    snprintf(file, sizeof(file), "%s/gain.txt", dir);
    f = fopen(file, "w");
    if (!f)
        return 2;
    fprintf(f, "-12\n");
    fclose(f);
    omx_clap_host_config_default(&host);
    host.note_inputs = 1;   // the #nosize-midi twin takes notes
    if (omx_clap_host_configure(&host) != 0)
        return 1;
    if (omx_clap_lv2_configure(&config, lv2_why) != 0)
    {
        fprintf(stderr, "configure: %s\n", lv2_why);
        return 1;
    }
    snprintf(bundle, sizeof(bundle), "%s/omx-property-fixture.lv2", argv[1]);
    entry = omx_clap_lv2_entry(bundle, lv2_why);
    CHECK(entry != NULL, "the fixture bundle's entry opens (%s)", lv2_why);
    // PROPERTIES_TEST_DATA: the directory of the data bundles that declare the properties for a fixture copy whose TTL
    // lists none (make test-supplements, plugin-hostd#417), loaded as omx-clap-host loads a plugin's data bundles: before
    // it opens
    if (getenv("PROPERTIES_TEST_DATA"))
    {
        char pattern[1200];
        glob_t found;
        size_t k;

        snprintf(pattern, sizeof(pattern), "%s/*.lv2", getenv("PROPERTIES_TEST_DATA"));
        CHECK(glob(pattern, 0, NULL, &found) == 0 && found.gl_pathc > 0, "%s has data bundles", pattern);
        for (k = 0; k < found.gl_pathc; k++)
            CHECK(omx_clap_lv2_load_data(found.gl_pathv[k]) == 0, "the data bundle %s loads", found.gl_pathv[k]);
        globfree(&found);
    }
    if (!entry || !(a = open_one(entry, NULL, 0)))
        return 1;

    /* count: the host answers the event space, so both properties are presented */
    CHECK(omx_clap_host_property_count(a) == 2, "the plugin presents its two properties (%u)", omx_clap_host_property_count(a));
    CHECK(find(a, "gainfile", &path) && path.kind == OMX_CLAP_PROPERTY_PATH &&
              path.flags == (OMX_CLAP_PROPERTY_IS_WRITABLE | OMX_CLAP_PROPERTY_IS_READABLE),
          "gainfile: a path, writable and readable");
    CHECK(find(a, "label", &text) && text.kind == OMX_CLAP_PROPERTY_STRING &&
              text.flags == (OMX_CLAP_PROPERTY_IS_WRITABLE | OMX_CLAP_PROPERTY_IS_READABLE),
          "label: a string, writable and readable");

    /* level: the file's -12 dB reaches the audio through the path */
    unset = level_after(a, 0.0f, 0.0f);
    CHECK(fabsf(unset - 0.5f) < 1e-6f, "unset, the fixture passes its input (%g)", (double)unset);
    CHECK(omx_clap_host_property_set(a, path.id, file, why) == 0, "the path is set (%s)", why);
    (void)level_after(a, unset, 1e-6f);
    set = level_steady(a);
    CHECK(fabsf(set - unset) > 1e-3f, "positive control: the level moved (%g -> %g)", (double)unset, (double)set);
    CHECK(fabs(20.0 * log10((double)set / (double)unset) + 12.0) < 0.01, "the path to a file holding -12 moves the output by -12.00 dB (%.3f)",
          20.0 * log10((double)set / (double)unset));
    CHECK(reads_back(a, path.id, file), "get reads the path back");

    /* text: byte for byte */
    CHECK(omx_clap_host_property_set(a, text.id, label, why) == 0, "the label is set (%s)", why);
    CHECK(reads_back(a, text.id, label), "the label round-trips byte for byte, multi-byte UTF-8 included");

    /* state: a fresh instance keeps both */
    CHECK(omx_clap_host_state_save(a, state, sizeof(state), &state_len) == 0 && state_len > 0, "the state saves (%zu bytes)", state_len);
    if (getenv("PROPERTIES_TEST_DUMP"))
        fwrite(state, 1, state_len, stderr);
    stop_one(a);
    if (!(b = open_one(entry, state, state_len)))
        return 1;
    restored = level_steady(b);
    CHECK(fabs(20.0 * log10((double)restored / 0.5) + 12.0) < 0.01, "the fresh instance plays at -12.00 dB (%.3f)",
          20.0 * log10((double)restored / 0.5));
    CHECK(find(b, "gainfile", &path) && reads_back(b, path.id, file), "and reads the path back");
    CHECK(find(b, "label", &text) && reads_back(b, text.id, label), "and the label");
    loaded_over(b, text.id, state, state_len, label);
    stop_one(b);

    /* portable: the file inside the state's folder is stored relative, and the folder moves */
    {
        char folder1[PATH_MAX / 2], folder2[PATH_MAX / 2], samples[PATH_MAX], inner[PATH_MAX + 16], moved[PATH_MAX];

        snprintf(folder1, sizeof(folder1), "%.*s/snap1", PATH_MAX / 4, dir);
        snprintf(folder2, sizeof(folder2), "%.*s/snap2", PATH_MAX / 4, dir);
        snprintf(samples, sizeof(samples), "%s/samples", folder1);
        snprintf(inner, sizeof(inner), "%s/gain.txt", samples);
        snprintf(moved, sizeof(moved), "%s/samples/gain.txt", folder2);
        if (mkdir(folder1, 0700) != 0 || mkdir(samples, 0700) != 0 || !(f = fopen(inner, "w")))
            return 2;
        fprintf(f, "-12\n");
        fclose(f);
        if (!(a = open_one(entry, NULL, 0)))
            return 1;
        unset = level_steady(a);
        CHECK(find(a, "gainfile", &path) && omx_clap_host_property_set(a, path.id, inner, why) == 0, "portable: the path is set (%s)", why);
        (void)level_after(a, unset, 1e-6f);
        set = level_steady(a);
        CHECK(fabs(20.0 * log10((double)set / (double)unset) + 12.0) < 0.01, "portable: -12.00 dB (%.3f)",
              20.0 * log10((double)set / (double)unset));
        omx_clap_lv2_state_folder_set(folder1);
        CHECK(omx_clap_host_state_save(a, state, sizeof(state) - 1u, &state_len) == 0 && state_len > 0,
              "portable: the state saves into its folder");
        omx_clap_lv2_state_folder_set(NULL);
        state[state_len] = '\0';
        CHECK(!strstr((const char *)state, folder1) && strstr((const char *)state, "\"samples/gain.txt\""),
              "portable: the state names the file relative to its folder, never %s", folder1);
        if (getenv("PROPERTIES_TEST_DUMP"))
            fwrite(state, 1, state_len, stderr);
        stop_one(a);
        CHECK(rename(folder1, folder2) == 0, "portable: the folder moves whole to %s", folder2);
        // the load names the folder it reads from; the restore runs at the activate after it, the folder named no more
        omx_clap_lv2_state_folder_set(folder2);
        {
            char lwhy[OMX_CLAP_WHY_MAX] = "";

            b = NULL;
            CHECK(omx_clap_host_open_entry(entry, FIXTURE_URI, &b, lwhy) == 0 && b, "portable: a fresh instance opens (%s)", lwhy);
            if (!b)
                return 1;
            CHECK(omx_clap_host_state_load(b, state, state_len) == 0, "portable: it loads the state from the moved folder");
            omx_clap_lv2_state_folder_set(NULL);
            CHECK(omx_clap_host_activate(b, RATE, BLOCK, lwhy) == 0, "portable: it activates (%s)", lwhy);
            omx_clap_host_publish(b, pthread_self());
        }
        restored = level_steady(b);
        CHECK(fabs(20.0 * log10((double)restored / 0.5) + 12.0) < 0.01, "portable: the moved state plays at -12.00 dB (%.3f)",
              20.0 * log10((double)restored / 0.5));
        CHECK(find(b, "gainfile", &path) && reads_back(b, path.id, moved), "portable: and reads the file at its new place");
        stop_one(b);
    }

    /* rooted: a file under a declared data root is stored as the root's token, and the root moves */
    {
        char user1[PATH_MAX / 4], user2[PATH_MAX / 4], deep[PATH_MAX / 2], snap[PATH_MAX / 2], inner[PATH_MAX], moved[PATH_MAX];
        const char *names[2] = { "files:User", "data:User" };
        const char *dirs[2];

        snprintf(user1, sizeof(user1), "%.*s/image-a", PATH_MAX / 8, dir);
        snprintf(user2, sizeof(user2), "%.*s/image-b", PATH_MAX / 8, dir);
        snprintf(deep, sizeof(deep), "%s/files", user1);
        snprintf(inner, sizeof(inner), "%s/Samples", deep);
        snprintf(snap, sizeof(snap), "%.*s/snapshot", PATH_MAX / 8, dir);
        if (mkdir(user1, 0700) != 0 || mkdir(deep, 0700) != 0 || mkdir(inner, 0700) != 0 || mkdir(snap, 0700) != 0)
            return 2;
        snprintf(inner, sizeof(inner), "%s/Samples/gain.txt", deep);
        snprintf(moved, sizeof(moved), "%s/files/Samples/gain.txt", user2);
        if (!(f = fopen(inner, "w")))
            return 2;
        fprintf(f, "-12\n");
        fclose(f);
        // the User root's files folder, and a root around it (the device's whole data tree): the deeper one names it
        dirs[0] = deep;
        dirs[1] = user1;
        CHECK(omx_clap_lv2_path_roots(2, names, dirs, lv2_why) == 0, "rooted: the data roots are declared (%s)", lv2_why);
        {
            const char *bad_names[1] = { "files<User>" };
            const char *bad_dirs[1] = { "relative/dir" };

            CHECK(omx_clap_lv2_path_roots(1, bad_names, dirs, lv2_why) == -1 && !strcmp(lv2_why, "lv2.path-roots.invalid") &&
                      omx_clap_lv2_path_roots(1, names, bad_dirs, lv2_why) == -1,
                  "rooted: a name with '<' or '>' and a relative directory are refused, the roots unchanged (%s)", lv2_why);
        }
        if (!(a = open_one(entry, NULL, 0)))
            return 1;
        unset = level_steady(a);
        CHECK(find(a, "gainfile", &path) && omx_clap_host_property_set(a, path.id, inner, why) == 0, "rooted: the path is set (%s)", why);
        (void)level_after(a, unset, 1e-6f);
        set = level_steady(a);
        CHECK(fabs(20.0 * log10((double)set / (double)unset) + 12.0) < 0.01, "rooted: -12.00 dB (%.3f)",
              20.0 * log10((double)set / (double)unset));
        omx_clap_lv2_state_folder_set(snap);
        CHECK(omx_clap_host_state_save(a, state, sizeof(state) - 1u, &state_len) == 0 && state_len > 0,
              "rooted: the state saves into a folder outside the root");
        omx_clap_lv2_state_folder_set(NULL);
        state[state_len] = '\0';
        CHECK(!strstr((const char *)state, user1) && strstr((const char *)state, "\"<files:User>/Samples/gain.txt\""),
              "rooted: the state names the file by its root's token, never %s", user1);
        if (getenv("PROPERTIES_TEST_DUMP"))
            fwrite(state, 1, state_len, stderr);
        // a file under no root keeps its absolute path
        CHECK(omx_clap_host_property_set(a, path.id, file, why) == 0, "rooted: a file under no root is set (%s)", why);
        CHECK(reads_back(a, path.id, file), "rooted: and read back");
        {
            unsigned char other[65536];
            size_t other_len = 0;

            omx_clap_lv2_state_folder_set(snap);
            CHECK(omx_clap_host_state_save(a, other, sizeof(other) - 1u, &other_len) == 0 && other_len > 0,
                  "rooted: the state with a file under no root saves");
            omx_clap_lv2_state_folder_set(NULL);
            other[other_len] = '\0';
            CHECK(strstr((const char *)other, file) != NULL && !strstr((const char *)other, "<files:User>"),
                  "rooted: a file under no root stays absolute, %s", file);
        }
        stop_one(a);
        // the device's data tree moves, and the host that loads declares the roots where they are now
        CHECK(rename(user1, user2) == 0, "rooted: the data root moves to %s", user2);
        snprintf(deep, sizeof(deep), "%s/files", user2);
        dirs[0] = deep;
        dirs[1] = user2;
        lv2_why[0] = '\0';
        CHECK(omx_clap_lv2_path_roots(2, names, dirs, lv2_why) == 0, "rooted: the moved roots are declared (%s)", lv2_why);
        omx_clap_lv2_state_folder_set(snap);
        {
            char lwhy[OMX_CLAP_WHY_MAX] = "";

            b = NULL;
            CHECK(omx_clap_host_open_entry(entry, FIXTURE_URI, &b, lwhy) == 0 && b, "rooted: a fresh instance opens (%s)", lwhy);
            if (!b)
                return 1;
            CHECK(omx_clap_host_state_load(b, state, state_len) == 0, "rooted: it loads the state");
            omx_clap_lv2_state_folder_set(NULL);
            CHECK(omx_clap_host_activate(b, RATE, BLOCK, lwhy) == 0, "rooted: it activates (%s)", lwhy);
            omx_clap_host_publish(b, pthread_self());
        }
        restored = level_steady(b);
        CHECK(fabs(20.0 * log10((double)restored / 0.5) + 12.0) < 0.01, "rooted: the state plays at -12.00 dB under the moved root (%.3f)",
              20.0 * log10((double)restored / 0.5));
        CHECK(find(b, "gainfile", &path) && reads_back(b, path.id, moved), "rooted: and reads the file under the moved root");
        stop_one(b);
        CHECK(omx_clap_lv2_path_roots(0, NULL, NULL, lv2_why) == 0, "rooted: the roots are cleared");
    }

    /* linked: a host may run in a world of links made for one run, as a worker of plugin-hostd does; a file the plugin names
     * inside such a bundle is stored by the bundle's own path, so the state and the preset outlive the world */
    {
        char world[PATH_MAX / 4], own[PATH_MAX / 4], link[PATH_MAX / 2], inner[PATH_MAX], through[PATH_MAX], preset[PATH_MAX], line[4096];
        char resolved[PATH_MAX], snap[PATH_MAX / 4];
        int named = 0, in_world = 0;

        CHECK(realpath(dir, resolved) != NULL, "linked: the test's folder resolves");
        snprintf(own, sizeof(own), "%.*s/kit.lv2", PATH_MAX / 8, resolved);
        snprintf(world, sizeof(world), "%.*s/world-w1", PATH_MAX / 8, resolved);
        snprintf(link, sizeof(link), "%s/kit.lv2", world);
        snprintf(snap, sizeof(snap), "%.*s/linked", PATH_MAX / 8, resolved);
        if (mkdir(snap, 0700) != 0 || mkdir(own, 0700) != 0 || mkdir(world, 0700) != 0 || symlink(own, link) != 0)
            return 2;
        snprintf(inner, sizeof(inner), "%s/manifest.ttl", own);
        if (!(f = fopen(inner, "w")) || fclose(f) != 0)
            return 2;
        snprintf(inner, sizeof(inner), "%s/gain.txt", own);
        snprintf(through, sizeof(through), "%s/gain.txt", link);
        if (!(f = fopen(inner, "w")))
            return 2;
        fprintf(f, "-12\n");
        fclose(f);
        if (!(a = open_one(entry, NULL, 0)))
            return 1;
        unset = level_steady(a);
        CHECK(find(a, "gainfile", &path) && omx_clap_host_property_set(a, path.id, through, why) == 0, "linked: the path is set (%s)", why);
        (void)level_after(a, unset, 1e-6f);
        // with no folder named, then into a folder: the latter is the one loaded below
        for (named = 0; named < 2; named++)
        {
            omx_clap_lv2_state_folder_set(named ? snap : NULL);
            CHECK(omx_clap_host_state_save(a, state, sizeof(state) - 1u, &state_len) == 0 && state_len > 0, "linked: the state saves");
            omx_clap_lv2_state_folder_set(NULL);
            state[state_len] = '\0';
            CHECK(!strstr((const char *)state, "world-w1") && strstr((const char *)state, "kit.lv2/gain.txt"),
                  "linked: a state saved %s names the file by its bundle's own path", named ? "into a folder" : "with no folder");
        }
        snprintf(preset, sizeof(preset), "%.*s/mine.preset.lv2", PATH_MAX / 8, resolved);
        CHECK(omx_clap_lv2_preset_save(a->plugin, preset, "mine.ttl", "Mine") == 0, "linked: a preset saves");
        snprintf(preset, sizeof(preset), "%.*s/mine.preset.lv2/mine.ttl", PATH_MAX / 8, resolved);
        f = fopen(preset, "r");
        for (named = 0; f && fgets(line, sizeof(line), f);)
        {
            named += strstr(line, inner) != NULL;
            in_world += strstr(line, "world-w1") != NULL;
        }
        CHECK(f && named && !in_world, "linked: the preset names the file by its bundle's own path (%d) and never by the world (%d)", named,
              in_world);
        if (f)
            fclose(f);
        stop_one(a);
        CHECK(unlink(link) == 0 && rmdir(world) == 0, "linked: the world is gone");
        omx_clap_lv2_state_folder_set(snap);
        {
            char lwhy[OMX_CLAP_WHY_MAX] = "";

            b = NULL;
            CHECK(omx_clap_host_open_entry(entry, FIXTURE_URI, &b, lwhy) == 0 && b, "linked: a fresh instance opens (%s)", lwhy);
            if (!b)
                return 1;
            CHECK(omx_clap_host_state_load(b, state, state_len) == 0, "linked: it loads the state");
            omx_clap_lv2_state_folder_set(NULL);
            CHECK(omx_clap_host_activate(b, RATE, BLOCK, lwhy) == 0, "linked: it activates (%s)", lwhy);
            omx_clap_host_publish(b, pthread_self());
        }
        restored = level_steady(b);
        CHECK(fabs(20.0 * log10((double)restored / 0.5) + 12.0) < 0.01, "linked: the state plays at -12.00 dB without the world (%.3f)",
              20.0 * log10((double)restored / 0.5));
        stop_one(b);
    }

    /* asked: the value is the plugin's, asked of it, never the host's last write */
    if (!(a = open_uri(entry, ASKED_URI, NULL, 0)))
        return 1;
    unset = level_steady(a);
    CHECK(omx_clap_lv2_patch_text_reports(a->plugin, GAINFILE_URI) > 0,
          "asked: the plugin answered the activate's patch:Get on an output that lists more than patch:Message (%u reports)",
          omx_clap_lv2_patch_text_reports(a->plugin, GAINFILE_URI));
    CHECK(omx_clap_lv2_patch_text_set(a->plugin, GAINFILE_URI, file, lv2_why) == 0, "asked: the path is set (%s)", lv2_why);
    {
        char got[PATH_MAX];

        omx_clap_lv2_patch_text_get(a->plugin, GAINFILE_URI, got, sizeof(got));
        CHECK(strcmp(got, file) != 0, "asked: before the plugin read the file its value is not the host's write (\"%s\")", got);
        (void)level_after(a, unset, 1e-6f);
        set = level_steady(a);
        CHECK(fabs(20.0 * log10((double)set / (double)unset) + 12.0) < 0.01, "asked: the file read, -12.00 dB (%.3f)",
              20.0 * log10((double)set / (double)unset));
        CHECK(asked_reads(a, file, got, sizeof(got)), "asked: once read, the plugin answers the path (\"%s\")", got);
        CHECK(omx_clap_host_state_save(a, state, sizeof(state), &state_len) == 0 && state_len > 0, "asked: the state saves");
        stop_one(a);
        if (!(b = open_uri(entry, ASKED_URI, state, state_len)))
            return 1;
        restored = level_steady(b);
        CHECK(fabs(20.0 * log10((double)restored / 0.5) + 12.0) < 0.01, "asked: the fresh instance plays at -12.00 dB (%.3f)",
              20.0 * log10((double)restored / 0.5));
        CHECK(asked_reads(b, file, got, sizeof(got)), "asked: and answers the path its restored state holds (\"%s\")", got);
        stop_one(b);
    }
    /* byref: a request that points into the input keeps its bytes until work() has read them, every time */
    {
        static char busy[600];
        char other[PATH_MAX];
        uint32_t round, loaded = 0, clobbered = 0;

        snprintf(other, sizeof(other), "%s/gain-6.txt", dir);
        saved_at_once(entry, FIXTURE_URI, "a file run() takes", file, other);
        saved_at_once(entry, ASKED_URI, "a file the worker reads", file, other);
        f = fopen(other, "w");
        if (!f)
            return 2;
        fprintf(f, "-6\n");
        fclose(f);
        memset(busy, 'X', sizeof(busy) - 1u);
        if (!(a = open_uri(entry, BYREF_URI, NULL, 0)))
            return 1;
        unset = level_steady(a);
        // one instance, the two files in turn: each set is one load the worker reads through a pointer into the input
        for (round = 0; round < BYREF_ROUNDS; round++)
        {
            const double want = round & 1u ? -6.0 : -12.0;
            uint32_t k;
            float now;

            if (omx_clap_lv2_patch_text_set(a->plugin, GAINFILE_URI, round & 1u ? other : file, lv2_why) != 0)
            {
                CHECK(0, "byref %u: the path is set (%s)", round, lv2_why);
                break;
            }
            // the set's block, then blocks whose inputs each carry a label, as notes follow a sample load on drumkv1
            for (k = 0; k < BYREF_BUSY_BLOCKS; k++)
            {
                (void)block(a);
                busy[k % (sizeof(busy) - 1u)] = (char)('A' + (char)(round % 26u));
                (void)omx_clap_lv2_patch_text_set(a->plugin, LABEL_URI, busy, lv2_why);
            }
            now = level_steady(a);
            if (fabs(20.0 * log10((double)now / (double)unset) - want) < 0.01)
                loaded++;
            else
                clobbered++;
        }
        stop_one(a);
        CHECK(loaded == BYREF_ROUNDS, "byref: %u of %u loads, -12 and -6 dB files in turn, play at their level (%u read a clobbered path)",
              loaded, BYREF_ROUNDS, clobbered);
    }
    longest_texts(entry, NOSIZE_URI, "nosize", file, 0);
    longest_texts(entry, NOSIZE_MIDI_URI, "notes", file, NOTES);
    omx_clap_lv2_entry_release(entry);
    printf("clap properties test: %s\n", g_failures ? "FAILED" : "ok");
    return g_failures ? 1 : 0;
}
