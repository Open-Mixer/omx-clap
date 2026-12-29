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

/* The table of instance slots (src/slot_table.h) in a process whose memory is locked, as JACK locks a real-time
 * client's: an unopened slot reads as zeroes, takes no memory and cannot be written; an opened one keeps what is written
 * and leaves its neighbours as they were. */

#include <errno.h>
#include <stdio.h>
#include <string.h>
#include <sys/resource.h>
#include <sys/wait.h>
#include <signal.h>

#include "../src/slot_table.h"

#define SLOTS 1024
#define SLOT_BYTES 40000u

static int failures = 0;

#define CHECK(cond, ...)                                                                                              \
    do {                                                                                                              \
        printf((cond) ? "ok   " : "FAIL ");                                                                           \
        printf(__VA_ARGS__);                                                                                          \
        printf("\n");                                                                                                 \
        failures += !(cond);                                                                                          \
    } while (0)

/* the memory this process holds, in KiB; -1 when it cannot be read */
static long resident_kib(void)
{
    FILE *f = fopen("/proc/self/statm", "r");
    long total, resident = -1;

    if (f && fscanf(f, "%ld %ld", &total, &resident) != 2)
        resident = -1;
    if (f)
        fclose(f);
    return resident < 0 ? -1 : resident * (sysconf(_SC_PAGESIZE) / 1024);
}

int main(void)
{
    unsigned char *table;
    long before, made, used;
    size_t i, sum = 0;
    int locked, status = 0;
    pid_t child;

    locked = mlockall(MCL_CURRENT | MCL_FUTURE) == 0;
    CHECK(locked || errno == EPERM || errno == ENOMEM, "the memory is %s", locked ? "locked" : "not locked: no right to");
    before = resident_kib();
    table = slot_table_make(SLOTS, SLOT_BYTES);
    CHECK(table != NULL, "a table of %d slots of %u bytes", SLOTS, SLOT_BYTES);
    if (!table)
        return 1;
    for (i = 0; i < (size_t)SLOTS * SLOT_BYTES; i += 64)
        sum += table[i];
    made = resident_kib() - before;
    CHECK(sum == 0 && before > 0 && made < 1024, "read from end to end it is all zeroes and takes %ld KiB of %u", made,
          (unsigned)(SLOTS * (size_t)SLOT_BYTES / 1024));

    CHECK(slot_table_open(table + 3 * SLOT_BYTES, SLOT_BYTES), "slot 3 is opened");
    memset(table + 3 * SLOT_BYTES, 0xa5, SLOT_BYTES);
    CHECK(slot_table_open(table + 4 * SLOT_BYTES, SLOT_BYTES), "slot 4 is opened, on a page slot 3 has a part of");
    CHECK(table[4 * SLOT_BYTES - 1] == 0xa5 && table[4 * SLOT_BYTES] == 0 && table[3 * SLOT_BYTES - 1] == 0,
          "slot 3 keeps what was written and its neighbours are zeroes");
    CHECK(slot_table_open(table + (SLOTS - 1) * (size_t)SLOT_BYTES, SLOT_BYTES), "the last slot is opened");
    memset(table + (SLOTS - 1) * (size_t)SLOT_BYTES, 1, SLOT_BYTES);
    used = resident_kib() - before;
    CHECK(used < 1024, "three slots in use take %ld KiB", used);

    fflush(stdout);
    if ((child = fork()) == 0)
    {
        const struct rlimit none = { 0, 0 };

        setrlimit(RLIMIT_CORE, &none);
        table[100 * (size_t)SLOT_BYTES] = 1;
        _exit(0);
    }
    waitpid(child, &status, 0);
    CHECK(WIFSIGNALED(status) && WTERMSIG(status) == SIGSEGV, "a write to a slot never opened is a fault");
    printf("%s\n", failures ? "slot table: FAILED" : "slot table: ok");
    return failures != 0;
}
