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
* A table with a slot for each instance number, which takes memory only for the slots in use.
*
* The instance numbers go up to maxPluginInstances and a host runs a few of them. JACK locks a real-time client's memory
* (mlockall), which gives every page of a writable array a page of RAM, used or not. A table made here is read-only until
* a slot is opened: a locked page that cannot be written stays the kernel's one page of zeroes, so an unopened slot reads
* as zeroes and costs nothing. A write to it is a fault, never a silent write.
*
************************************************************************************************************************
*/

#ifndef SLOT_TABLE_H
#define SLOT_TABLE_H

#include <stddef.h>
#include <stdint.h>
#include <sys/mman.h>
#include <unistd.h>

#include <omx-contract/check.h>

/** A table of `slots` slots of `size` bytes, none open.
 * PRE: slots * size is more than 0 and does not overflow.
 * POST: every byte reads as 0; NULL when the system has no room for it. */
static inline void *slot_table_make(size_t slots, size_t size)
{
    void *table;

    OMXC_PRE(slots > 0 && size > 0 && slots <= SIZE_MAX / size);
    table = mmap(NULL, slots * size, PROT_READ, MAP_PRIVATE | MAP_ANONYMOUS, -1, 0);
    if (table == MAP_FAILED)
        return NULL;
    OMXC_POST(!((const unsigned char *)table)[0] && !((const unsigned char *)table)[slots * size - 1]);
    return table;
}

/** The slot at `slot` made writable, for good; its neighbours on the same pages with it.
 * PRE: slot is one of `size` bytes in a table of slot_table_make; the caller is the control thread.
 * POST: 1 with the slot's bytes as they were; 0 when the system refuses, and nothing changed. */
static inline int slot_table_open(void *slot, size_t size)
{
    const uintptr_t page = (uintptr_t)sysconf(_SC_PAGESIZE), first = (uintptr_t)slot & ~(page - 1);
    const uintptr_t end = ((uintptr_t)slot + size + page - 1) & ~(page - 1);

    int opened;

    OMXC_PRE(slot != NULL && size > 0);
    opened = mprotect((void *)first, end - first, PROT_READ | PROT_WRITE) == 0;
    OMXC_POST(first <= (uintptr_t)slot && end - size >= (uintptr_t)slot);
    return opened;
}

#endif
