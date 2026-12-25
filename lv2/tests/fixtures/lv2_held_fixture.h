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

/* What lv2_held_fixture.c exports for a test to read and to hold: one instance at a time writes it. */

#ifndef LV2_HELD_FIXTURE_H
#define LV2_HELD_FIXTURE_H

#include <stdatomic.h>

#define LV2_HELD_FIXTURE_URI "urn:openmixer:test:held-fixture"

/* the port indices, and so the clap_ids of the parameters; the property's comes after the ports. #through has no
 * output */
enum { LV2_HELD_MIDI_IN, LV2_HELD_NOTIFY, LV2_HELD_GAIN, LV2_HELD_OUT, LV2_HELD_PORTS, LV2_HELD_LEVEL = LV2_HELD_PORTS };

struct lv2_held_fixture
{
    _Atomic unsigned activations, deactivations, restores, runs, connects;      // the calls, since the instance was made
    _Atomic unsigned answers;           // the levels the worker answered with
    _Atomic unsigned beside;            // the calls found inside restore(), or restore() found inside one of them
    _Atomic int restoring;              // 1 while restore() runs
    _Atomic int hold;                   // the test's: restore() does not return while it is 1
    _Atomic int hold_run;               // the test's: run() does not return while it is 1
};

#endif
