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
 * lv2_home_reader.c: omx-home-reader.lv2, a test fixture and never a shipped plugin (omx-clap#357, #358).
 *
 *   urn:openmixer:test:home-reader    out = in. At instantiate it reads HOME as OB-Xf and Surge XT do to find their user
 *                                     directory, and aborts when HOME is unset or empty: what OB-Xf's uncaught
 *                                     std::runtime_error comes to across the LV2 C ABI (std::terminate, then abort).
 *                                     With a HOME, it appends "HOME=<value>" to the file OMX_HOME_READER_FILE names, so
 *                                     a test reads back the directory the plugin was handed.
 */

#include <stdint.h>
#include <stdio.h>
#include <stdlib.h>

#include <lv2/core/lv2.h>

struct reader
{
    const float *in;
    float *out;
};

static LV2_Handle instantiate(const LV2_Descriptor *d, double rate, const char *path, const LV2_Feature *const *f)
{
    const char *home = getenv("HOME"), *file = getenv("OMX_HOME_READER_FILE");
    struct reader *p;

    (void)d, (void)rate, (void)path, (void)f;
    if (!home || !*home)
    {
        fputs("home-reader: The environment variable HOME is unset or empty\n", stderr);
        abort();
    }
    if (file && *file)
    {
        FILE *out = fopen(file, "a");

        if (!out)
            return NULL;
        fprintf(out, "HOME=%s\n", home);
        fclose(out);
    }
    p = calloc(1, sizeof(*p));
    return p;
}

static void connect_port(LV2_Handle h, uint32_t port, void *data)
{
    struct reader *p = h;

    if (port == 0)
        p->in = data;
    else if (port == 1)
        p->out = data;
}

static void run(LV2_Handle h, uint32_t n)
{
    struct reader *p = h;

    for (uint32_t i = 0; i < n; i++)
        p->out[i] = p->in[i];
}

static void cleanup(LV2_Handle h)
{
    free(h);
}

static const LV2_Descriptor descriptor = {
    "urn:openmixer:test:home-reader", instantiate, connect_port, NULL, run, NULL, cleanup, NULL
};

LV2_SYMBOL_EXPORT const LV2_Descriptor *lv2_descriptor(uint32_t index)
{
    return index == 0 ? &descriptor : NULL;
}
