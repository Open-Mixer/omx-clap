/* SPDX-License-Identifier: GPL-3.0-or-later */
/* Copyright (C) 2026 Pau Aliagas <linuxnow@gmail.com> */
/*
 * lv2_fault_trap_test: the in-process stage's fault trap (include/omx-clap/fault_trap.h, omx-clap#319) against omx-fault.lv2,
 * a -20 dB stereo pad whose run() faults on demand, hosted as the console hosts an in-process LV2: the adapter's CLAP
 * entry, a libomx-clap instance, its stage run on this thread (omx_clap_host_run).
 *
 *   lv2_fault_trap_test <build/lv2>
 *
 * Two instances, A and B, each fed a 1 kHz sine at -6.02 dBFS on both legs; both read -20.00 dB of their input (the
 * injection proven before anything else is believed). Then A's `fault` port is written and every arm runs in a CHILD
 * of its own, so a trap that does not contain reads as a child killed by its signal, never as a dead suite:
 *
 *   overrun   A writes past its right output into the guard page after its bounce: CONTAINED. The child lives; A is
 *             faulted (OMX_HOSTED_FAULT_TRAPPED, SIGSEGV at an address inside A's own bounce mapping), its lane carries
 *             the input bit for bit from the faulting block on, B keeps -20.00 dB for every block after it, and
 *             closing A calls nothing of its plugin.
 *   divide    A divides by zero (SIGFPE): CONTAINED, the same reading.
 *   wild      A stores into a page that is no host buffer: NOT contained, the child dies by SIGSEGV.
 *   host      the host itself faults outside any plugin call, the trap installed: NOT contained, SIGSEGV.
 *
 * Built with -DOMX_NO_TRAP (make test-fault-trap-sabotage), the library installs nothing and the contained arms die by
 * their signal: this test goes red.
 */
#include <math.h>
#include <signal.h>
#include <stdint.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <sys/wait.h>
#include <unistd.h>

#include <omx-clap/host.h>
#include <omx-clap/fault_trap.h>
#include <omx-clap/lv2.h>
#include "lv2_fault.h"

#define RATE            48000.0
#define MAXB            256u
#define BLOCK           128u
#define PRE_BLOCKS      64u     /* clean blocks before the write: the baseline */
#define POST_BLOCKS     400u    /* blocks after it: the host keeps running these */
#define SETTLE          8u      /* blocks a level is not read in after a change (the stage's one-block crossfade) */
#define TONE_HZ         1000.0
#define TONE_AMP        0.5f    /* -6.02 dBFS peak */

static char g_bundle[4096];
static int g_fail;

#define CHECK(cond, ...)                                                                                                   \
    do                                                                                                                     \
    {                                                                                                                      \
        if (cond)                                                                                                          \
            printf("ok   ");                                                                                               \
        else                                                                                                               \
        {                                                                                                                  \
            printf("FAIL ");                                                                                               \
            g_fail = 1;                                                                                                    \
        }                                                                                                                  \
        printf(__VA_ARGS__);                                                                                               \
        printf("\n");                                                                                                      \
    } while (0)

/* one lane: the sine it is fed, and the output energy summed over a window against the input's */
struct lane
{
    struct omx_clap_instance *in;
    double phase;
    double out_e, in_e;     /* summed squares over the window */
    uint32_t exact;         /* blocks whose output equals their input bit for bit */
};

static void tone(struct lane *ln, float *l, float *r, uint32_t n)
{
    for (uint32_t i = 0; i < n; i++)
    {
        l[i] = r[i] = TONE_AMP * (float)sin(ln->phase);
        ln->phase += 2.0 * M_PI * TONE_HZ / RATE;
    }
}

/* one block of a lane through its instance; `measure` adds it to the window */
static void block(struct lane *ln, int measure)
{
    float l[BLOCK], r[BLOCK], dl[BLOCK], dr[BLOCK];

    tone(ln, l, r, BLOCK);
    memcpy(dl, l, sizeof(l));
    memcpy(dr, r, sizeof(r));
    omx_clap_host_run(ln->in, l, r, BLOCK);
    if (!measure)
        return;
    for (uint32_t i = 0; i < BLOCK; i++)
    {
        ln->out_e += (double)l[i] * l[i] + (double)r[i] * r[i];
        ln->in_e += (double)dl[i] * dl[i] + (double)dr[i] * dr[i];
    }
    ln->exact += memcmp(l, dl, sizeof(l)) == 0 && memcmp(r, dr, sizeof(r)) == 0;
}

/* the window's level against its input, in dB; the window starts again */
static double window_db(struct lane *ln)
{
    const double db = ln->in_e > 0.0 && ln->out_e > 0.0 ? 10.0 * log10(ln->out_e / ln->in_e) : -999.0;

    ln->out_e = ln->in_e = 0.0;
    ln->exact = 0;
    return db;
}

static struct omx_clap_instance *open_pad(const clap_plugin_entry_t *entry, const char *name)
{
    char why[OMX_CLAP_WHY_MAX] = "";
    struct omx_clap_instance *in = NULL;

    if (!entry || omx_clap_host_open_entry(entry, LV2_FAULT_URI, &in, why) != 0)
    {
        printf("FAIL %s: omx-fault.lv2 does not open (%s)\n", name, why);
        return NULL;
    }
    if (omx_clap_host_activate(in, RATE, MAXB, why) != 0)
    {
        printf("FAIL %s: omx-fault.lv2 does not activate (%s)\n", name, why);
        omx_clap_host_close(in);
        return NULL;
    }
    omx_clap_host_publish(in, pthread_self());
    return in;
}

/* the `fault` port's parameter id: the roster row named Fault */
static int fault_param(struct omx_clap_instance *in, clap_id *id)
{
    struct omx_clap_param_row *rows = NULL;
    const char *why = NULL;
    const int n = omx_clap_host_param_roster(in, &rows, &why);
    int found = -1;

    for (int i = 0; i < n; i++)
        if (strcmp(rows[i].name, "Fault") == 0)
        {
            *id = rows[i].id;
            found = 0;
        }
    free(rows);
    return found;
}

/*
 * One arm, in this process (a child): A and B opened, the baseline read, A's fault written, POST_BLOCKS run on both.
 * Returns 0 when every check held; a fault the trap does not contain never returns.
 */
static int arm(int mode, int expect_signo)
{
    char why[OMX_CLAP_LV2_WHY_MAX] = "";
    const clap_plugin_entry_t *entry;
    struct lane a = {0}, b = {0};
    struct omx_fault_trap_info info = {0};
    clap_id id = 0;
    uint32_t b_runs;
    double a_db, b_db;

    CHECK(omx_fault_trap_install() == 0, "mode %d: the trap installs", mode);
    CHECK(omx_fault_trap_thread_arm() == 0, "mode %d: this thread, the audio thread, has its signal stack", mode);
    entry = omx_clap_lv2_entry(g_bundle, why);
    a.in = open_pad(entry, "A");
    b.in = open_pad(entry, "B");
    if (!a.in || !b.in || fault_param(a.in, &id) != 0)
    {
        printf("FAIL mode %d: the two pads and A's Fault parameter\n", mode);
        return 1;
    }
    // the baseline: both pads at -20 dB of their input, the injection proven before the fault is believed
    for (uint32_t k = 0; k < PRE_BLOCKS; k++)
    {
        block(&a, k >= SETTLE);
        block(&b, k >= SETTLE);
    }
    a_db = window_db(&a);
    b_db = window_db(&b);
    CHECK(fabs(a_db + 20.0) < 0.01 && fabs(b_db + 20.0) < 0.01, "mode %d: before the fault A reads %.2f dB, B %.2f dB of their input",
          mode, a_db, b_db);
    CHECK(omx_clap_host_param_write(a.in, id, (double)mode) == 0, "mode %d: A's Fault written", mode);
    b_runs = atomic_load(&b.in->stage.h.runs);
    // the write lands in the next block: run() faults there. A is read from that block on (its lane must be its input
    // on every one of them, the faulting block too), B after the settle
    for (uint32_t k = 0; k < POST_BLOCKS; k++)
    {
        block(&a, 1);
        block(&b, k >= SETTLE);
    }
    {
        const uint32_t exact = a.exact;

        a_db = window_db(&a);
        b_db = window_db(&b);
        CHECK(exact == POST_BLOCKS && a_db == 0.0, "mode %d: from the faulting block on A's lane carries its input, %u of %u blocks bit for bit (%.2f dB)",
              mode, exact, POST_BLOCKS, a_db);
    }
    CHECK(fabs(b_db + 20.0) < 0.01, "mode %d: after the fault B still reads %.2f dB of its input", mode, b_db);
    CHECK(atomic_load(&b.in->stage.h.runs) - b_runs == POST_BLOCKS, "mode %d: B ran every one of the %u blocks after it (%u)", mode,
          POST_BLOCKS, atomic_load(&b.in->stage.h.runs) - b_runs);
    CHECK(atomic_load(&a.in->stage.h.fault) == OMX_HOSTED_FAULT_TRAPPED && atomic_load(&b.in->stage.h.fault) == OMX_HOSTED_FAULT_NONE,
          "mode %d: A is faulted TRAPPED (%u), B is not (%u)", mode, atomic_load(&a.in->stage.h.fault), atomic_load(&b.in->stage.h.fault));
    CHECK(omx_clap_host_trapped(a.in, &info) == 1 && info.signo == expect_signo, "mode %d: A's trap names signal %d (%d), code %s", mode,
          expect_signo, info.signo, omx_clap_host_fault_code(a.in) ? omx_clap_host_fault_code(a.in) : "(none)");
    CHECK(omx_clap_host_fault_code(a.in) && strcmp(omx_clap_host_fault_code(a.in), CLAP_HOST_CODE_CRASHED_LIVE) == 0 && omx_clap_host_fault_code(b.in) == NULL,
          "mode %d: A answers %s, B nothing", mode, CLAP_HOST_CODE_CRASHED_LIVE);
    if (expect_signo == SIGSEGV)
        CHECK(info.addr >= (uintptr_t)a.in->bounce_map && info.addr < (uintptr_t)a.in->bounce_map + a.in->bounce_map_len,
              "mode %d: the fault address 0x%lx lies in A's own bounce mapping [0x%lx, 0x%lx)", mode, (unsigned long)info.addr,
              (unsigned long)(uintptr_t)a.in->bounce_map, (unsigned long)((uintptr_t)a.in->bounce_map + a.in->bounce_map_len));
    CHECK(omx_clap_host_trapped(b.in, &info) == 0, "mode %d: B was never trapped", mode);
    // closing A makes no call into its plugin, which may hold anything now; B closes as any instance does
    omx_clap_host_close(a.in);
    omx_clap_host_close(b.in);
    omx_clap_lv2_entry_release(entry);
    printf("     mode %d: the host ran %u blocks of each lane after the fault\n", mode, POST_BLOCKS);
    return g_fail;
}

/* the host's own fault, outside any plugin call, with the trap installed: never contained */
static int host_fault(void)
{
    volatile int *volatile nowhere = NULL;

    if (omx_fault_trap_install() != 0 || omx_fault_trap_thread_arm() != 0)
        return 1;
    *nowhere = 1;
    return 0;
}

/* an arm (or the host's own fault) in a child; its wait status */
static int in_child(int mode, int expect_signo, int host)
{
    int status = 0;
    pid_t pid;

    fflush(stdout);
    pid = fork();
    if (pid == 0)
        _exit(host ? host_fault() : arm(mode, expect_signo));
    waitpid(pid, &status, 0);
    return status;
}

int main(int argc, char **argv)
{
    omx_clap_lv2_config_t config = {omx_clap_lv2_provided, 1000u, 4096u, 1000u, 100u, NULL, NULL};
    char why[OMX_CLAP_LV2_WHY_MAX] = "";
    int st;

    setvbuf(stdout, NULL, _IOLBF, 0);
    if (argc < 2 || !realpath(argv[1], g_bundle) || strlen(g_bundle) + 16 > sizeof(g_bundle))
    {
        printf("FAIL usage: lv2_fault_trap_test <build/lv2>\n");
        return 1;
    }
    strcat(g_bundle, "/omx-fault.lv2/");
    CHECK(omx_clap_lv2_configure(&config, why) == 0, "the adapter configures (%s)", why);
    st = in_child(LV2_FAULT_OVERRUN, SIGSEGV, 0);
    CHECK(WIFEXITED(st) && WEXITSTATUS(st) == 0, "overrun: CONTAINED, the child exits 0 (%s %d)", WIFSIGNALED(st) ? "killed by signal" : "exit",
          WIFSIGNALED(st) ? WTERMSIG(st) : WEXITSTATUS(st));
    st = in_child(LV2_FAULT_DIVIDE, SIGFPE, 0);
    CHECK(WIFEXITED(st) && WEXITSTATUS(st) == 0, "divide: CONTAINED, the child exits 0 (%s %d)", WIFSIGNALED(st) ? "killed by signal" : "exit",
          WIFSIGNALED(st) ? WTERMSIG(st) : WEXITSTATUS(st));
    st = in_child(LV2_FAULT_WILD, SIGSEGV, 0);
    CHECK(WIFSIGNALED(st) && WTERMSIG(st) == SIGSEGV, "wild: NOT contained, the child dies by SIGSEGV (%s %d)",
          WIFSIGNALED(st) ? "killed by signal" : "exit", WIFSIGNALED(st) ? WTERMSIG(st) : WEXITSTATUS(st));
    st = in_child(0, 0, 1);
    CHECK(WIFSIGNALED(st) && WTERMSIG(st) == SIGSEGV, "host: a fault outside any plugin call is NOT contained, SIGSEGV (%s %d)",
          WIFSIGNALED(st) ? "killed by signal" : "exit", WIFSIGNALED(st) ? WTERMSIG(st) : WEXITSTATUS(st));
    printf(g_fail ? "lv2_fault_trap_test: FAILED\n" : "lv2_fault_trap_test: all held\n");
    return g_fail;
}
