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
* Every plugin the host instantiates finds a HOME.
*
* A host started with no HOME (a systemd unit with no User=, a system service) hands its plugins none, and a plugin that
* looks up its user directory fails in its own way: OB-Xf throws across instantiate and the host aborts
* (omx-clap#357), Surge XT loads and renders silence (omx-clap#358). So before any plugin is loaded, a HOME that is unset
* or empty is set from the passwd entry of the running user, the usual libc fallback, and one line says so. It is the
* same for every plugin: no plugin is named here. When passwd gives no home either, the host refuses to start, naming
* HOME, rather than load plugins that may abort it.
*
************************************************************************************************************************
*/

#ifndef HOME_ENV_H
#define HOME_ENV_H

#include <assert.h>
#include <errno.h>
#include <pwd.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <unistd.h>

/** The longest passwd record the lookup grows its buffer to before it gives up. */
#define HOME_ENV_PW_BUF_MAX (1024u * 1024u)

/** What home_env_fill did. */
enum home_env_result
{
    HOME_ENV_KEPT = 0,      ///< HOME was set and not empty: left as it is
    HOME_ENV_SET = 1,       ///< HOME was unset or empty: set from the running user's passwd entry
    HOME_ENV_REFUSED = -1   ///< HOME was unset or empty and passwd gives no home: nothing was set
};

/** @brief gives the process a HOME from the passwd entry of its user when the environment holds none
 *
 * A HOME set and not empty is kept. Otherwise getpwuid_r(getuid()) is read and its pw_dir, when it is not empty, is set
 * as HOME with one line on `log` naming the directory and the uid. When there is no entry, the entry has no home or the
 * lookup fails, one line on `log` names HOME, the uid and the cause, and nothing is set. Not thread-safe: it writes the
 * environment with setenv, so it runs before any thread and any plugin.
 *
 * PRE: `log` is not NULL (asserted).
 * POST: HOME_ENV_KEPT with HOME unchanged; HOME_ENV_SET with HOME the passwd entry's non-empty pw_dir and one line on
 *       `log`; HOME_ENV_REFUSED with HOME unchanged and one line on `log`.
 */
static inline enum home_env_result home_env_fill(FILE *log)
{
    const char *home = getenv("HOME");
    const char *was = home ? (*home ? "set" : "empty") : "unset";
    struct passwd pw, *found = NULL;
    uid_t uid = getuid();
    long hint = sysconf(_SC_GETPW_R_SIZE_MAX);
    size_t size = hint > 0 ? (size_t)hint : 4096u;
    enum home_env_result result = HOME_ENV_REFUSED;
    char *buf = NULL;
    int err = 0;

    assert(log);
    if (home && *home)
        result = HOME_ENV_KEPT;
    else
    {
        for (;;)
        {
            char *grown = realloc(buf, size);

            if (!grown)
            {
                err = ENOMEM;
                break;
            }
            buf = grown;
            err = getpwuid_r(uid, &pw, buf, size, &found);
            if (err != ERANGE || size >= HOME_ENV_PW_BUF_MAX)
                break;
            size *= 2;
        }
        if (err == 0 && found && found->pw_dir && *found->pw_dir)
        {
            if (setenv("HOME", found->pw_dir, 1) == 0)
            {
                fprintf(log, "HOME is %s: set to %s, the home of uid %u in passwd\n", was, found->pw_dir, (unsigned)uid);
                result = HOME_ENV_SET;
            }
            else
                err = errno;
        }
        if (result != HOME_ENV_SET)
        {
            if (err)
                fprintf(log, "HOME is %s and the passwd entry of uid %u cannot be read (%s): set HOME to start the host\n",
                        was, (unsigned)uid, strerror(err));
            else if (!found)
                fprintf(log, "HOME is %s and uid %u has no passwd entry: set HOME to start the host\n", was, (unsigned)uid);
            else
                fprintf(log, "HOME is %s and the passwd entry of uid %u has no home directory: set HOME to start the host\n",
                        was, (unsigned)uid);
        }
    }
    // POST: kept and refused leave HOME as it was; set leaves the passwd entry's home
    assert(result != HOME_ENV_KEPT || getenv("HOME") == home);
    assert(result != HOME_ENV_REFUSED || getenv("HOME") == home);
    assert(result != HOME_ENV_SET || (getenv("HOME") && strcmp(getenv("HOME"), found->pw_dir) == 0));
    free(buf);
    return result;
}

#endif
