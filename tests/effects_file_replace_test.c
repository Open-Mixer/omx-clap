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

/* A state_save or a preset_save that cannot write its file leaves the one of the save before: the show's settings are not
 * lost with the disk that filled up. The disk is the process's own file size limit (RLIMIT_FSIZE). Through the host's own
 * effects.c (this file includes it), with tests/fake_state.clap: its state is FAKE_STATE_BYTES long.
 *
 *   effects_file_replace_test <fake_state.clap> <folder> */

#include <sys/resource.h>
#include <signal.h>

#include "../src/effects.c"
#include "test_instances.h"
#include "test_util.h"

TEST_INSTANCES

#define STATE_BYTES  300000
#define ROOM_BYTES   100000
#define READ_BYTES   (1 << 20)     /* a preset carries its state in base64: longer than the state */

static int g_dummy_client;

/* the bytes of the file at `path`, at most `size` of them; -1 when there is none */
static long file_bytes(const char *path, uint8_t *data, size_t size)
{
    FILE *file = fopen(path, "rb");
    long got;

    if (!file)
        return -1;
    got = (long)fread(data, 1, size, file);
    fclose(file);
    return got;
}

/* the largest file this process may write from now on */
static int file_room(rlim_t bytes)
{
    struct rlimit limit;

    if (getrlimit(RLIMIT_FSIZE, &limit) != 0)
        return -1;
    limit.rlim_cur = bytes;
    return setrlimit(RLIMIT_FSIZE, &limit);
}

int main(int argc, char **argv)
{
    static uint8_t before[READ_BYTES], after[READ_BYTES];
    char state[PATH_MAX], preset[PATH_MAX], tmp[PATH_MAX + 8], reply[256], why[OMX_CLAP_WHY_MAX];
    effect_t *effect = &g_effects[0];
    long had, has;
    int ret;

    if (argc != 3)
    {
        fprintf(stderr, "usage: %s <fake_state.clap> <folder>\n", argv[0]);
        return 2;
    }
    signal(SIGXFSZ, SIG_IGN);
    setenv("FAKE_STATE_BYTES", "300000", 1);
    snprintf(state, sizeof(state), "%s/effect_0%s", argv[2], STATE_FILE_SUFFIX);
    snprintf(preset, sizeof(preset), "%s/mine.json", argv[2]);

    effect->instance = 0;
    effect_client_set(effect, (jack_client_t *)&g_dummy_client);
    atomic_store(&effect->rate, 48000.0);
    CHECK(omx_clap_host_open(argv[1], "org.omx-clap-host.test.state", &effect->clap, why) == 0
          && omx_clap_host_activate(effect->clap, 48000.0, 64, why) == 0 && layout_record(effect, "", "state") == 0,
          "the plugin opens and activates");

    /* what the show had: both files written with room on the disk */
    CHECK(effects_state_save(argv[2]) == SUCCESS && file_bytes(state, before, sizeof(before)) == STATE_BYTES,
          "a state of %d bytes is saved", STATE_BYTES);
    CHECK(effects_preset_save(0, preset, "mine", reply, sizeof(reply)) == SUCCESS, "a preset is saved (%s)", reply);

    /* the state of another value, and no room for it */
    CHECK(effects_set_parameter(0, "0", 7.0f) == SUCCESS, "the parameter is set to 7");
    CHECK(file_room(ROOM_BYTES) == 0, "files may be %d bytes now", ROOM_BYTES);
    ret = effects_state_save(argv[2]);
    CHECK(ret == OMX_REPLY_HOST_STATE_SAVE_FAILED_RESP, "the save says it failed (%d)", ret);
    has = file_bytes(state, after, sizeof(after));
    CHECK(has == STATE_BYTES && memcmp(before, after, STATE_BYTES) == 0,
          "the state of the save before is still there, whole (%ld bytes of %d)", has, STATE_BYTES);
    snprintf(tmp, sizeof(tmp), "%s.tmp", state);
    CHECK(access(tmp, F_OK) != 0, "and nothing is left beside it");

    had = file_bytes(preset, before, sizeof(before));
    ret = effects_preset_save(0, preset, "other", reply, sizeof(reply));
    has = file_bytes(preset, after, sizeof(after));
    CHECK(ret != SUCCESS && had > 0 && has == had && memcmp(before, after, (size_t)had) == 0,
          "a preset that does not fit leaves the one before (%d, %ld bytes of %ld)", ret, has, had);
    snprintf(tmp, sizeof(tmp), "%s.tmp", preset);
    CHECK(access(tmp, F_OK) != 0, "and nothing is left beside it");

    /* room again: the new value is what a load gives back */
    CHECK(file_room(RLIM_INFINITY) == 0 && effects_state_save(argv[2]) == SUCCESS, "with room the save is taken");
    CHECK(effects_set_parameter(0, "0", 2.0f) == SUCCESS && effects_state_load(argv[2]) == SUCCESS, "and loaded again");
    {
        float value = -1.0f;

        CHECK(effects_get_parameter(0, "0", &value) == SUCCESS && value == 7.0f, "it gives the 7 back (%g)", value);
    }

    effect_client_set(effect, NULL);
    omx_clap_host_close(effect->clap);
    printf("%d failure(s)\n", g_failures);
    return g_failures != 0;
}
