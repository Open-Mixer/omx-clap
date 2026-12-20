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

/* The core as a program outside this tree sees it: compiled against the installed headers, linked to libomx-clap.so
 * alone and configured as nothing but the defaults. It shows what the isolated host's configuration turns off:
 * the clamp, the scan for non-finite output with its strike, the warm-up and the restart after it, and the refusal of a
 * note input and of an instrument. Argument 1 is tests/fake.clap, argument 2 tests/fake_synth.clap. */

/* the version the library must report, from the file VERSION: make passes it, a consumer compiling this file passes the same */
#ifndef OMX_EXPECT_VERSION_NUM
#error "compile with -DOMX_EXPECT_VERSION_NUM=<major * 10000 + minor * 100 + patch>"
#endif
#include <pthread.h>
#include <stdlib.h>
#include <sys/stat.h>
#include <unistd.h>

#include <omx-clap/host.h>

#include "test_util.h"

static int open_ok(const char *path, const char *id, struct omx_clap_instance **instance, char why[OMX_CLAP_WHY_MAX])
{
    return omx_clap_host_open(path, id, instance, why) == 0 && *instance != NULL;
}

static void check_refused(const char *path, const char *id, const char *code)
{
    struct omx_clap_instance *instance = NULL;
    char why[OMX_CLAP_WHY_MAX];
    int ret = omx_clap_host_open(path, id, &instance, why);

    CHECK(ret == -1 && instance == NULL && strcmp(why, code) == 0, "%s is refused with %s (%s)", id, code, why);
    if (instance)
        omx_clap_host_close(instance);
}

int main(int argc, char **argv)
{
    int i;
    struct omx_clap_instance *instance = NULL;
    struct omx_clap_host_config config;
    float in_l[BLOCK], in_r[BLOCK], out_l[BLOCK], out_r[BLOCK];
    const float *inputs[2] = { in_l, in_r };
    float *outputs[2] = { out_l, out_r };
    char why[OMX_CLAP_WHY_MAX];
    double value;
    uint32_t b;

    if (argc < 4)
    {
        fprintf(stderr, "usage: core_link_test <fake.clap> <fake_synth.clap> <fault-1.clap>\n");
        return 2;
    }
    if (argc < 3)
    {
        fprintf(stderr, "usage: %s <fake.clap> <fake_synth.clap>\n", argv[0]);
        return 2;
    }
    // the fixtures by their absolute paths, however they were given: the bundle arm links to them from a directory under
    // /tmp, where a relative target dangles (the clean-root consumer gives relative ones, #288)
    for (i = 1; i < argc; i++)
    {
        char *abs = realpath(argv[i], NULL);

        if (!abs)
        {
            fprintf(stderr, "%s: %s does not resolve\n", argv[0], argv[i]);
            return 2;
        }
        argv[i] = abs;
    }

    CHECK(omx_clap_core_version() == OMX_EXPECT_VERSION_NUM, "the library says the version of the tree (%u, expected %u)", omx_clap_core_version(), (unsigned)OMX_EXPECT_VERSION_NUM);
    omx_clap_host_config_default(&config);
    CHECK(config.clamp && config.nonfinite && config.warmup && !config.note_inputs && !config.preset_load && config.lane_channels == 2,
          "the defaults: clamp, scan and warm-up on, note inputs refused, no preset-load, a lane of two channels");
    CHECK(config.abi == OMX_CLAP_CORE_ABI && config.size == sizeof(config), "and they say which ABI and how large they are (%u, %u)", config.abi, config.size);
    config.abi++;
    CHECK(omx_clap_host_configure(&config) == -1, "a configuration made for another ABI is refused");
    config.abi--;
    config.size = 4;
    CHECK(omx_clap_host_configure(&config) == -1, "and one too short to name a host");

    // the defaults refuse what the isolated host admits, and only by what the ports say (#257): an instrument is
    // refused for its note input, never for its feature list
    check_refused(argv[1], FAKE_NOTES, CLAP_HOST_CODE_NOTE_INPUT);
    check_refused(argv[2], SYNTH, CLAP_HOST_CODE_NOTE_INPUT);
    CHECK(omx_clap_host_binaries_open() == 0, "nothing stays loaded after the refusals (%u open)", omx_clap_host_binaries_open());
    // a plugin whose feature list names no audio-effect (fault mode 1: features "instrument", a 2x2 pad) is admitted
    // by its ports: a stereo main pair, no note port
    CHECK(open_ok(argv[3], NULL, &instance, why), "open %s: features name no audio-effect, the ports are a 2x2 effect, admitted (%s)", argv[3], why);
    if (instance)
    {
        CHECK(instance->main_in.channels == 2 && instance->main_out.channels == 2 && instance->aux_inputs == 0,
              "its main pair is stereo each way (%u in, %u out)", instance->main_in.channels, instance->main_out.channels);
        omx_clap_host_close(instance);
        instance = NULL;
    }
    CHECK(omx_clap_host_binaries_open() == 0, "nothing stays loaded after it is closed (%u open)", omx_clap_host_binaries_open());
    omx_clap_host_config_default(&config);
    CHECK(omx_clap_host_configure(&config) == -1, "and the process cannot be configured once a binary was opened");

    CHECK(open_ok(argv[1], FAKE_SIDECHAIN, &instance, why), "open %s: a side chain is admitted", FAKE_SIDECHAIN);
    if (instance)
    {
        CHECK(instance->aux_inputs == 1, "one auxiliary input (%u)", instance->aux_inputs);
        omx_clap_host_close(instance);
        instance = NULL;
    }

    // a bundle directory (#259): opened by the directory, the host finds its one shared object whatever its name
    {
        char dir[] = "/tmp/core_link_bundle_XXXXXX", bundle[64], object[96], two[96];

        CHECK(mkdtemp(dir) != NULL, "a scratch directory");
        snprintf(bundle, sizeof(bundle), "%s/odd.clap", dir);
        snprintf(object, sizeof(object), "%s/libodd_name.so", bundle);
        CHECK(mkdir(bundle, 0755) == 0 && symlink(argv[1], object) == 0, "odd.clap/libodd_name.so links to the fake plugin");
        CHECK(open_ok(bundle, FAKE_SIDECHAIN, &instance, why), "open %s by its directory: admitted (%s)", bundle, why);
        if (instance)
        {
            omx_clap_host_close(instance);
            instance = NULL;
        }
        // the reader's own contract: what it counts, what it prefers, what it refuses
        {
            char found[96], reason[128], clap_a[96], clap_b[96], empty[64], missing[64];
            struct omx_clap_instance *by_file = NULL;

            CHECK(omx_clap_host_bundle_object(bundle, found, sizeof(found), reason, sizeof(reason)) == 1 && strcmp(found, object) == 0,
                  "one .so: count 1 and the object is %s (%s)", object, found);
            CHECK(omx_clap_host_bundle_object(bundle, found, 8, reason, sizeof(reason)) == 0 && strstr(reason, "does not fit") != NULL,
                  "a buffer the path does not fit: 0, and the reason says so (%s)", reason);
            CHECK(open_ok(bundle, FAKE_SIDECHAIN, &instance, why) && open_ok(object, FAKE_SIDECHAIN, &by_file, why) && omx_clap_host_binaries_open() == 1,
                  "opened by the directory and by the object at once: one binary loaded (%u)", omx_clap_host_binaries_open());
            if (instance) omx_clap_host_close(instance);
            if (by_file) omx_clap_host_close(by_file);
            instance = NULL;
            snprintf(clap_a, sizeof(clap_a), "%s/a.clap", bundle);
            CHECK(symlink(argv[1], clap_a) == 0 && omx_clap_host_bundle_object(bundle, found, sizeof(found), reason, sizeof(reason)) == 1 && strcmp(found, clap_a) == 0,
                  "a .clap file beside the .so is preferred: count 1, %s (%s)", clap_a, found);
            snprintf(clap_b, sizeof(clap_b), "%s/b.clap", bundle);
            CHECK(symlink(argv[1], clap_b) == 0 && omx_clap_host_bundle_object(bundle, found, sizeof(found), reason, sizeof(reason)) == 2
                      && strcmp(reason, "2 .clap files, one expected") == 0,
                  "two .clap files: count 2, the reason names them (%s)", reason);
            unlink(clap_b);
            unlink(clap_a);
            snprintf(empty, sizeof(empty), "%s/empty.clap", dir);
            CHECK(mkdir(empty, 0755) == 0 && omx_clap_host_bundle_object(empty, found, sizeof(found), reason, sizeof(reason)) == 0 && strncmp(reason, "no shared object", 16) == 0,
                  "an empty bundle: 0, no shared object (%s)", reason);
            rmdir(empty);
            snprintf(missing, sizeof(missing), "%s/none.clap", dir);
            CHECK(omx_clap_host_bundle_object(missing, found, sizeof(found), reason, sizeof(reason)) == 0 && strncmp(reason, "can't read", 10) == 0,
                  "a directory that cannot be read: 0, can't read (%s)", reason);
        }
        snprintf(two, sizeof(two), "%s/libtwo.so", bundle);
        CHECK(symlink(argv[1], two) == 0 && omx_clap_host_bundle_object(bundle, object, 0, why, sizeof(why)) == 2 && !open_ok(bundle, FAKE_SIDECHAIN, &instance, why)
                  && strcmp(why, CLAP_HOST_CODE_HEADLESS_FAILED) == 0,
              "a bundle with two objects counts 2 and is refused %s (%s)", CLAP_HOST_CODE_HEADLESS_FAILED, why);
        CHECK(omx_clap_host_binaries_open() == 0, "and nothing stays loaded (%u open)", omx_clap_host_binaries_open());
        unlink(two);
        unlink(object);
        rmdir(bundle);
        rmdir(dir);
    }

    CHECK(open_ok(argv[1], FAKE_WIDE, &instance, why), "open %s: its six channels are described", FAKE_WIDE);
    if (instance)
    {
        CHECK(omx_clap_host_activate(instance, SAMPLE_RATE, BLOCK, why) == -1 && strcmp(why, CLAP_HOST_CODE_WIDER_THAN_STRIP) == 0,
              "and the default lane of two refuses them at activation (%s)", why);
        omx_clap_host_close(instance);
        instance = NULL;
    }

    CHECK(open_ok(argv[1], FAKE_PASSTHROUGH, &instance, why), "open %s", FAKE_PASSTHROUGH);
    if (!instance)
        return report("core link test ok");
    CHECK(strcmp(instance->host.name, "omx-clap") == 0, "the plugin is told it is in %s", instance->host.name);
    CHECK(omx_clap_host_activate(instance, SAMPLE_RATE, BLOCK, why) == 0, "activate");
    CHECK(omx_clap_host_param_read(instance, FAKE_PARAM_ACTIVATIONS, &value) == 0 && value == 2.0, "the warm-up restarted the plugin: activated %g times", value);
    CHECK(omx_clap_host_param_read(instance, FAKE_PARAM_PROCESS_CALLS, &value) == 0 && value == OMX_HOSTED_STAGE_WARMUP_BLOCKS, "the warm-up ran %g blocks", value);
    CHECK(atomic_load(&instance->stage.h.runs) == 0 && atomic_load(&instance->stage.steady_time) == 0, "and left the live counters and the clock alone");
    CHECK(omx_clap_host_param_read(instance, FAKE_PARAM_HOST_PRESET, &value) == 0 && value == 0.0, "the preset-load host extension is not offered");
    omx_clap_host_publish(instance, pthread_self());

    // +40 dBFS is clamped to +24 dBFS and counted
    fill_tone(in_l, BLOCK, 0, 100.0f);
    memcpy(in_r, in_l, sizeof(in_l));
    for (b = 0; b < 3; b++)
        omx_clap_run_io(&instance->stage, inputs, outputs, BLOCK);
    CHECK(max_abs(out_l, BLOCK) <= omx_db_to_lin(OMX_HOSTED_STAGE_CLAMP_DBFS) * 1.0000001f && max_abs(out_l, BLOCK) > 15.0f && atomic_load(&instance->stage.h.clamped_samples) > 0,
          "the clamp: +40 dBFS leaves at %g (%u samples moved)", (double)max_abs(out_l, BLOCK), atomic_load(&instance->stage.h.clamped_samples));

    // a non-finite block is discarded (the lane passes dry) and, at the strike count, the stage is out for good
    fill_tone(in_l, BLOCK, 0, 0.5f);
    memcpy(in_r, in_l, sizeof(in_l));
    omx_clap_run_io(&instance->stage, inputs, outputs, BLOCK);
    in_l[3] = NAN;
    for (b = 0; b < OMX_HOSTED_STAGE_NON_FINITE_STRIKES; b++)
    {
        omx_clap_run_io(&instance->stage, inputs, outputs, BLOCK);
        CHECK(all_finite(out_l, BLOCK) == 0 || isnan(in_l[3]), "block %u of the non-finite input reaches the lane as it came (dry)", b);
    }
    CHECK(atomic_load(&instance->stage.h.nonfinite_blocks) == OMX_HOSTED_STAGE_NON_FINITE_STRIKES && atomic_load(&instance->stage.h.fault) == OMX_HOSTED_FAULT_NONFINITE,
          "the scan: %u strikes and the stage is faulted for good", atomic_load(&instance->stage.h.nonfinite_blocks));
    CHECK(atomic_load(&instance->thread_violations) == 0, "no thread violation");

    omx_clap_host_close(instance);
    CHECK(omx_clap_host_binaries_open() == 0, "closed");
    return report("core link test ok");
}
