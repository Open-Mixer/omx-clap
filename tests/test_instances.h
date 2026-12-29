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

#ifndef TEST_INSTANCES_H
#define TEST_INSTANCES_H

#include <stdlib.h>
#include <unistd.h>

/* a program that includes effects.c and opens no host (effects_init) has its instances' table from here, every slot open */
#define TEST_INSTANCES \
    __attribute__((constructor)) static void test_instances(void) \
    { \
        if (!(g_effects = calloc(MAX_INSTANCES, sizeof(*g_effects)))) \
            _exit(2); \
    }

#endif
