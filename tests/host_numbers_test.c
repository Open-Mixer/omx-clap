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
/* host_numbers_test: the numbers the host reads and writes keep their decimal point when a plugin gives the whole process
 * a language that writes a comma, setlocale(LC_ALL, ""), as one does that makes a Qt or a GTK application. The host's own
 * main() runs here in a child, asked over its command port and heard on its feedback port, twice: with the ordinary
 * language in its environment, then with the comma language of <dir>/language. The language reaches the process through
 * the plugin of instance 1 alone, after instance 0 was opened and before instance 2 was. Each line has one answer, the
 * same in both runs, and the numbers of the files the host writes are the same byte for byte. There is no sound server: the
 * word test_add opens a plugin, and a thread of the test runs the cycles.
 *
 * usage: host_numbers_test <fake_mover.clap> <LV2 directory> <dir>; exit 2 with NOT RUN when the plugin's setlocale()
 * brought no comma */

#include <arpa/inet.h>
#include <signal.h>
#include <stdarg.h>
#include <sys/prctl.h>
#include <sys/socket.h>
#include <sys/stat.h>
#include <sys/wait.h>

#include "../src/effects.c"
#define main host_main
#include "../src/main.c"
#undef main
#include "test_util.h"

#define MOVER    "org.omx-clap-host.test.mover"
#define CURVE    "org.omx-clap-host.test.curve"
#define CURVE_FILE "/fake_curve.clap"                   /* beside the mover; its parameter contract holds numbers of two digits */
#define HELD     "urn:openmixer:test:held-fixture"      /* it answers the host that asks what a property holds */
#define LEVEL    HELD "#level"
#define RATE     48000.0
#define FRAMES   64u
#define PLUGINS  5
#define NEVER    "2000000000"   // the cycle at which a mover moves its own parameter, far past the test's end
#define ANSWER_S 20             // an answer that takes longer ends the test
#define LINE_MAX_BYTES 4096

/* ------------------------------------------------------------------ the host's side: no sound server, the test's words */

static int g_client;            // stands for a client: nothing of it is read

char *jack_get_uuid_for_client_name(jack_client_t *client, const char *name)
{
    (void)client;
    (void)name;
    return NULL;
}

float jack_cpu_load(jack_client_t *client)
{
    (void)client;
    return 12.5f;
}

jack_nframes_t jack_get_sample_rate(jack_client_t *client)
{
    (void)client;
    return (jack_nframes_t)RATE;
}

jack_nframes_t jack_frame_time(const jack_client_t *client)
{
    (void)client;
    return 0;
}

int jack_recompute_total_latencies(jack_client_t *client)
{
    (void)client;
    return 0;
}

static struct omx_clap_instance *_Atomic g_running[PLUGINS];
static pthread_t g_cycles;

/* the sound server's thread: a cycle of every plugin each millisecond */
static void *cycles(void *arg)
{
    float l[FRAMES] = { 0 }, r[FRAMES] = { 0 };
    int i;

    (void)arg;
    for (;; usleep(1000))
        for (i = 0; i < PLUGINS; i++)
        {
            struct omx_clap_instance *in = atomic_load(&g_running[i]);

            if (in)
                omx_clap_host_run(in, l, r, FRAMES);
        }
    return NULL;
}

/* test_add <instance> <file.clap|LV2 URI> <1: it gives the process its language, and moves its own level at its 8th cycle>:
 * opened, active, in the host's list and in the cycles */
static void test_add_cb(proto_t *proto)
{
    const int id = atoi(proto->list[1]), lv2 = strstr(proto->list[2], ".clap") == NULL;
    effect_t *effect = &g_effects[id];
    char why[OMX_CLAP_WHY_MAX] = "";
    int ok;

    if (!slot_table_open(effect, sizeof(*effect)))      // as an add opens it: a free slot of the host has no memory
    {
        protocol_response_int(ERR_MEMORY_ALLOCATION, proto);
        return;
    }
    effect->instance = id;
    atomic_store(&effect->rate, RATE);
    setenv("FAKE_SETLOCALE", proto->list[3], 1);
    setenv("FAKE_MOVER_AT", strcmp(proto->list[3], "1") == 0 ? "8" : NEVER, 1);
    if (lv2)
        ok = open_lv2(proto->list[2], effect, 48000.0) == SUCCESS && lv2_params_build(effect) == 0;
    else
        ok = omx_clap_host_open(proto->list[2], strstr(proto->list[2], CURVE_FILE) ? CURVE : MOVER, &effect->clap, why) == 0;
    ok = ok && layout_record(effect, "", proto->list[2]) == 0 && omx_clap_host_activate(effect->clap, RATE, FRAMES, why) == 0 &&
         outputs_build(effect) == 0;
    if (ok)
    {
        effect->latency_published = omx_clap_host_latency(effect->clap);
        effect_client_set(effect, (jack_client_t *)&g_client);
        omx_clap_host_publish(effect->clap, g_cycles);
        atomic_store(&g_running[id], effect->clap);
    }
    else
        fprintf(stderr, "%s: %s\n", proto->list[2], why);
    protocol_response_int(ok ? 0 : -1, proto);
}

/* test_notes <instance>: a note and an expression the audio thread left for the trace file, which the host's next tick writes */
static void test_notes_cb(proto_t *proto)
{
    effect_t *effect = &g_effects[atoi(proto->list[1])];
    struct note_trace_rec r = { 64, CLAP_EVENT_NOTE_ON, 0, 60, 7, 0, 0.5, { 0, 0, 0, 0 } };
    void *ring = malloc(NOTE_TRACE_RING_BYTES);
    int ok = ring && omx_msgring_init(&effect->trace_ring, ring, NOTE_TRACE_RING_BYTES) == 0;

    ok = ok && omx_msgring_push(&effect->trace_ring, &r, sizeof(r)) == 0;
    r.type = CLAP_EVENT_NOTE_EXPRESSION;
    r.value = 0.25;
    ok = ok && omx_msgring_push(&effect->trace_ring, &r, sizeof(r)) == 0;
    if (ok)
        effect->trace_ring_buf = ring;
    protocol_response_int(ok ? 0 : -1, proto);
}

/* test_transport: what the next cycle would be told, in thousandths */
static void test_transport_cb(proto_t *proto)
{
    char line[96];

    snprintf(line, sizeof(line), "resp 0 %d %ld %ld", (int)atomic_load(&g_intent.rolling),
             lround(atomic_load(&g_intent.bpb) * 1000.0),
             lround(atomic_load(&g_intent.bpm) * 1000.0));
    protocol_response(line, proto);
}

/* test_text <instance> <symbol> <text>: the value the plugin reads from the text, in thousandths, and its text of it */
static void test_text_cb(proto_t *proto)
{
    effect_t *effect = &g_effects[atoi(proto->list[1])];
    char line[256], text[96] = "";
    double value = -1.0;
    clap_id id = CLAP_INVALID_ID;
    uint32_t i;

    for (i = 0; i < effect->lv2_params_count; i++)
        if (strcmp(effect->lv2_params[i].symbol, proto->list[2]) == 0)
            id = effect->lv2_params[i].id;
    if (id == CLAP_INVALID_ID || omx_clap_host_param_parse(effect->clap, id, proto->list[3], &value) != 0 ||
        omx_clap_host_param_text(effect->clap, id, value, text, sizeof(text)) != 0)
        snprintf(line, sizeof(line), "resp -1");
    else
        snprintf(line, sizeof(line), "resp 0 %ld %s", lround(value * 1000.0), text);
    protocol_response(line, proto);
}

/* test_sign: the process's decimal sign */
static void test_sign_cb(proto_t *proto)
{
    char line[32];

    snprintf(line, sizeof(line), "resp 0 %s", localeconv()->decimal_point);
    protocol_response(line, proto);
}

/* test_end: the host ends here: its plugins have no sound server to leave */
static void test_end_cb(proto_t *proto)
{
    (void)proto;
    _exit(0);
}

/* the child: the environment of a worker, the test's words, then the host */
static _Noreturn void host_run(const char *lv2, const char *dir, const char *run, int port)
{
    char number[2][16], path[3][PATH_MAX], *argv[] = { "omx-clap-host", "-n", "-p", number[0], "-f", number[1], "-s", path[0], NULL };

    prctl(PR_SET_PDEATHSIG, SIGKILL);
    snprintf(number[0], sizeof(number[0]), "%d", port);
    snprintf(number[1], sizeof(number[1]), "%d", port + 1);
    snprintf(path[0], sizeof(path[0]), "%s/%s/state", dir, run);
    snprintf(path[1], sizeof(path[1]), "%s/%s/trace", dir, run);
    snprintf(path[2], sizeof(path[2]), "%s/%s/log", dir, run);
    setenv("OMX_CLAP_NOTE_TRACE", path[1], 1);
    setenv("FAKE_LOG", path[2], 1);
    setenv("FAKE_MOVER_CONTRACT", "keep", 1);
    setenv("LV2_PATH", lv2, 1);
    snprintf(path[1], sizeof(path[1]), "%s/language", dir);
    if (strcmp(run, "comma") == 0)
        setenv("LOCPATH", path[1], 1);
    setenv("LC_ALL", strcmp(run, "comma") == 0 ? "comma" : "C", 1);

    atomic_store(&g_carrier, (jack_client_t *)&g_client);
    if (pthread_create(&g_cycles, NULL, cycles, NULL) != 0)
        _exit(1);
    protocol_add_command("test_add %i %s %i", test_add_cb);
    protocol_add_command("test_notes %i", test_notes_cb);
    protocol_add_command("test_transport", test_transport_cb);
    protocol_add_command("test_text %i %s %s", test_text_cb);
    protocol_add_command("test_sign", test_sign_cb);
    protocol_add_command("test_end", test_end_cb);
    _exit(host_main(8, argv));
}

/* ------------------------------------------------------------------------------- the side that asks, in the "C" language */

struct host
{
    const char *run;            // "plain" or "comma": the folder of its files under dir
    const char *dir;
    pid_t pid;
    int command, feedback;
    char heard[1 << 16];        // the feedback lines so far, one a line
    size_t heard_len;
};

/* a connection to a port of the host, which may still be on its way up; -1 when it ended or nothing answers */
static int dial(pid_t pid, int port)
{
    const struct sockaddr_in to = { .sin_family = AF_INET, .sin_port = htons((uint16_t)port), .sin_addr.s_addr = htonl(INADDR_LOOPBACK) };
    const struct timeval limit = { ANSWER_S, 0 };
    int tries, fd;

    for (tries = 0; tries < ANSWER_S * 100 && waitpid(pid, NULL, WNOHANG) == 0; tries++)
    {
        fd = socket(AF_INET, SOCK_STREAM, 0);
        if (fd >= 0 && connect(fd, (const struct sockaddr *)&to, sizeof(to)) == 0 &&
            setsockopt(fd, SOL_SOCKET, SO_RCVTIMEO, &limit, sizeof(limit)) == 0)
            return fd;
        close(fd);
        usleep(10000);
    }
    return -1;
}

/* two ports beside each other nobody listens on, the first of them; -1 when there are none */
static int free_ports(void)
{
    int port, fd[2], one = 1, k, ok;

    for (port = 20000 + (int)getpid() % 20000; port < 60000; port += 2)
    {
        for (k = 0, ok = 1; k < 2; k++)
        {
            const struct sockaddr_in at = { .sin_family = AF_INET, .sin_port = htons((uint16_t)(port + k)), .sin_addr.s_addr = htonl(INADDR_ANY) };

            fd[k] = socket(AF_INET, SOCK_STREAM, 0);
            setsockopt(fd[k], SOL_SOCKET, SO_REUSEADDR, &one, sizeof(one));
            ok = bind(fd[k], (const struct sockaddr *)&at, sizeof(at)) == 0 && ok;
        }
        close(fd[0]);
        close(fd[1]);
        if (ok)
            return port;
    }
    return -1;
}

/* the answer to one line, its closing NUL read; "" when none comes in ANSWER_S seconds */
static void ask(const struct host *h, const char *line, char *answer, size_t size)
{
    size_t got = 0;
    ssize_t n = 1;

    if (send(h->command, line, strlen(line) + 1, MSG_NOSIGNAL) == (ssize_t)strlen(line) + 1)
        while (got + 1 < size && (n = recv(h->command, answer + got, 1, 0)) == 1 && answer[got] != '\0')
            got++;
    answer[n == 1 ? got : 0] = '\0';
}

/* the line a format makes is answered with `want` */
__attribute__((format(printf, 3, 4))) static void says(const struct host *h, const char *want, const char *fmt, ...)
{
    char line[LINE_MAX_BYTES], answer[LINE_MAX_BYTES];
    va_list ap;

    va_start(ap, fmt);
    vsnprintf(line, sizeof(line), fmt, ap);
    va_end(ap);
    ask(h, line, answer, sizeof(answer));
    CHECK(strcmp(answer, want) == 0, "%s language: %s: the answer is '%s', not '%s'", h->run, line, answer, want);
}

/* a feedback line `want` comes: read until it, or ANSWER_S seconds long */
static void hears(struct host *h, const char *want)
{
    ssize_t n;

    while (!strstr(h->heard, want) && h->heard_len + 1 < sizeof(h->heard) &&
           (n = recv(h->feedback, h->heard + h->heard_len, sizeof(h->heard) - 1 - h->heard_len, 0)) > 0)
    {
        for (; n > 0; n--, h->heard_len++)
            if (h->heard[h->heard_len] == '\0')
                h->heard[h->heard_len] = '\n';
    }
    CHECK(strstr(h->heard, want) != NULL, "%s language: the feedback line '%s' comes; heard:\n%s", h->run, want, h->heard);
}

/* a file of the run, or "": whole, or what follows `from` in it */
static char *file_of(const char *dir, const char *run, const char *name, const char *from)
{
    char path[PATH_MAX], *text = calloc(1, 1 << 16), *at;
    FILE *f;

    snprintf(path, sizeof(path), "%s/%s/%s", dir, run, name);
    f = fopen(path, "r");
    if (f)
    {
        (void)!fread(text, 1, (1 << 16) - 1, f);
        fclose(f);
    }
    at = strstr(text, from);
    memmove(text, at ? at : "", strlen(at ? at : "") + 1);
    return text;
}

/* a line with `want` comes into a file of the run within ANSWER_S seconds: the host's tick writes it */
static void writes(const struct host *h, const char *name, const char *want)
{
    char *text = file_of(h->dir, h->run, name, "");
    int tries;

    for (tries = 0; tries < ANSWER_S * 100 && !strstr(text, want); tries++)
    {
        usleep(10000);
        free(text);
        text = file_of(h->dir, h->run, name, "");
    }
    CHECK(strstr(text, want) != NULL, "%s language: '%s' is in the file %s; it holds:\n%s", h->run, want, name, text);
    free(text);
}

/* one run of the host: 0, or 2 when the plugin's setlocale() brought no comma */
static int numbers(struct host *h, const char *mover)
{
    const int comma = strcmp(h->run, "comma") == 0;
    char answer[LINE_MAX_BYTES];
    int id;

    says(h, "resp 0", "test_add 0 %s 0", mover);
    says(h, "resp 0", "test_add 1 %s 1", mover);
    ask(h, "test_sign", answer, sizeof(answer));
    if (comma && strcmp(answer, "resp 0 .") == 0)
    {
        fprintf(stderr, "NOT RUN: setlocale() with LC_ALL=comma and LOCPATH=%s/language leaves the point\n", h->dir);
        return 2;
    }
    CHECK(strcmp(answer, comma ? "resp 0 ," : "resp 0 .") == 0, "%s language: the process's decimal sign is '%s'", h->run, answer);
    says(h, "resp 0", "test_add 2 %s 0", mover);
    says(h, "resp 0", "test_add 3 %s 0", HELD);

    // a plugin opened before the language came, and one opened after it
    for (id = 0; id <= 2; id += 2)
    {
        says(h, "resp 0", "param_set %d trim 0.5", id);
        says(h, "resp 0 0.5000", "param_get %d trim", id);
        says(h, "resp 0", "param_set_many %d trim 0.75 level 0.125", id);
        says(h, "resp 0 0.7500 0.1250", "param_get_many %d trim level", id);
        says(h, "resp 0 none linear 0 1 0.5 0 level", "param_info %d level", id);
    }
    // a plugin whose parameter contract the host sums up again as it opens it: only a sum that is the plugin's own is
    // trusted, and without it no parameter has a symbol
    says(h, "resp 0", "test_add 4 %.*s%s 0", (int)(strrchr(mover, '/') - mover), mover, CURVE_FILE);
    says(h, "resp 0 dB linear -12 24 0 0 makeup", "param_info 4 makeup");
    says(h, "resp 0", "param_set 4 ratio 2.5");
    says(h, "resp 0 2.5000", "param_get 4 ratio");

    // the plugin that gave the language moves its own parameter; a comma typed in its window is still its own to read
    hears(h, "param_set 1 0 0.750000\n");
    writes(h, "log", comma ? "typed 0,5: 0.5\n" : "typed 0,5: 0.0\n");

    says(h, "resp 0", "test_notes 0");
    writes(h, "trace", "0 64 on id 7 ch 0 key 60 vel 0.500000\n0 64 expr volume id 7 ch 0 key 60 value 0.250000\n");

    says(h, "resp 0", "patch_set 3 %s 0.25", LEVEL);
    says(h, "resp 0 0.2500", "patch_get 3 %s", LEVEL);
    says(h, "resp 0", "param_set 3 level 0.125");
    says(h, "resp 0 0.1250", "param_get 3 level");
    says(h, "resp 0 625 0.625", "test_text 3 level 0.625");

    says(h, "resp 0", "set_bpm 92.5");
    says(h, "resp 0", "set_bpb 3.5");
    says(h, "resp 0 0 3500 92500", "test_transport");
    says(h, "resp 0", "transport 1 2.5 87.25");
    says(h, "resp 0 1 2500 87250", "test_transport");
    says(h, "resp 0 12.5000", "cpu_load");

    // files: each written, the value changed, the file read again
    says(h, "resp 0", "preset_save 2 %s/%s preset.json Half", h->dir, h->run);
    says(h, "resp 0", "param_set 2 trim 0.875");
    says(h, "resp 0", "preset_load 2 %s/%s/preset.json", h->dir, h->run);
    says(h, "resp 0 0.7500", "param_get 2 trim");
    says(h, "resp 0", "preset_save 3 %s/%s low Low", h->dir, h->run);
    says(h, "resp 0", "state_save %s/%s/snap", h->dir, h->run);
    says(h, "resp 0", "param_set 3 level 0.875");
    says(h, "resp 0 0.8750", "param_get 3 level");
    says(h, "resp 0", "preset_load 3 file://%s/%s/low.lv2/low.ttl", h->dir, h->run);
    says(h, "resp 0 0.1250", "param_get 3 level");
    says(h, "resp 0", "param_set 3 level 0.875");
    says(h, "resp 0 0.8750", "param_get 3 level");
    says(h, "resp 0", "state_load %s/%s/snap", h->dir, h->run);
    says(h, "resp 0 0.1250", "param_get 3 level");
    return 0;
}

/* the host started, asked and ended: what numbers() returns, or 1 when it does not come up */
static int one_run(const char *mover, const char *lv2, const char *dir, const char *run)
{
    struct host *h = calloc(1, sizeof(*h));
    const int port = free_ports();
    char path[PATH_MAX];
    int result = 1;

    snprintf(path, sizeof(path), "%s/%s", dir, run);
    mkdir(path, 0755);
    h->run = run;
    h->dir = dir;
    fflush(stdout);
    h->pid = fork();
    if (h->pid == 0)
        host_run(lv2, dir, run, port);
    h->command = dial(h->pid, port);
    h->feedback = h->command < 0 ? -1 : dial(h->pid, port + 1);
    if (h->feedback >= 0)
        result = numbers(h, mover);
    else
        CHECK(0, "%s language: the host is up on port %d", run, port);
    send(h->command, "test_end", sizeof("test_end"), MSG_NOSIGNAL);
    kill(h->pid, SIGKILL);
    waitpid(h->pid, NULL, 0);
    close(h->command);
    close(h->feedback);
    free(h);
    return result;
}

int main(int argc, char **argv)
{
    // the files the host wrote, and the text its numbers begin at: a preset file names its own hour before them
    static const char *const files[][2] = {
        { "trace", "" }, { "preset.json", "\"params\"" }, { "low.lv2/low.ttl", "" }, { "snap/effect_3.clapstate", "" }
    };
    int result;
    size_t i;

    if (argc != 4)
    {
        fprintf(stderr, "usage: %s <fake_mover.clap> <LV2 directory> <dir>\n", argv[0]);
        return 2;
    }
    result = one_run(argv[1], argv[2], argv[3], "plain");
    if (result == 0)
        result = one_run(argv[1], argv[2], argv[3], "comma");
    if (result == 2)
        return 2;
    for (i = 0; i < sizeof(files) / sizeof(*files); i++)
    {
        char *plain = file_of(argv[3], "plain", files[i][0], files[i][1]), *comma = file_of(argv[3], "comma", files[i][0], files[i][1]);

        CHECK(plain[0] != '\0' && strcmp(plain, comma) == 0, "the file %s is the same in both languages; the ordinary one:\n%s\nthe comma one:\n%s",
              files[i][0], plain, comma);
        free(plain);
        free(comma);
    }
    return report("ok: the host's numbers have their point in both languages");
}
