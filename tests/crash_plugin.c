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

/* A .clap whose entry point takes the process down, for the scanner's test. The crash is deliberate and
 * leaves no core dump and no coredumpctl entry: the process is made non-dumpable first. OMX_CRASH_MODE picks
 * another way down: "hang" never returns from the entry, "exit0" ends the process with status 0 in it, "deaf" says
 * DEAF_WORD on stderr, takes no SIGALRM and ends the process with status 3 after HOLD_S, "helper" leaves a process behind
 * that keeps every open file for HOLD_S, and refuses to load. */

#include <signal.h>
#include <stdlib.h>
#include <string.h>
#include <sys/prctl.h>
#include <unistd.h>
#include <clap/clap.h>
#include "crash_plugin.h"

static bool entry_init(const char *path)
{
    const char *mode = getenv("OMX_CRASH_MODE");

    (void)path;
    prctl(PR_SET_DUMPABLE, 0);
    if (mode && strcmp(mode, "hang") == 0)
        for (;;)
            pause();
    if (mode && strcmp(mode, "exit0") == 0)
        exit(0);
    if (mode && strcmp(mode, "deaf") == 0)
    {
        signal(SIGALRM, SIG_IGN);
        if (write(STDERR_FILENO, DEAF_WORD, sizeof(DEAF_WORD) - 1) < 0)
            _exit(4);
        sleep(HOLD_S);
        _exit(3);
    }
    if (mode && strcmp(mode, "helper") == 0)
    {
        if (fork() == 0)
        {
            sleep(HOLD_S);
            _exit(0);
        }
        return false;
    }
    abort();
}

static void entry_deinit(void)
{
}

static const void *entry_get_factory(const char *factory_id)
{
    (void)factory_id;
    return NULL;
}

CLAP_EXPORT const clap_plugin_entry_t clap_entry = {
    CLAP_VERSION_INIT, entry_init, entry_deinit, entry_get_factory
};
