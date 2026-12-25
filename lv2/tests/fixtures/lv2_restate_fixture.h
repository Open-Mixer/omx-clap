/* SPDX-License-Identifier: GPL-3.0-or-later */
/* Copyright (C) 2026 Pau Aliagas <linuxnow@gmail.com> */
/*
 * lv2_restate_fixture.h - what the restate fixture's run() read on its control ports, for the test that dlopens it. A
 * test fixture, never a shipped plugin.
 */
#ifndef LV2_RESTATE_FIXTURE_H
#define LV2_RESTATE_FIXTURE_H

#define LV2_RESTATE_FIXTURE_URI "urn:openmixer:test:restate-fixture"

enum
{
    LV2_RESTATE_IN,
    LV2_RESTATE_OUT,
    LV2_RESTATE_GAIN,       /* 0 to 1, default 0.8: the gain of the sound */
    LV2_RESTATE_SWITCH,     /* lv2:toggled, default 0 */
    LV2_RESTATE_STEPS,      /* lv2:integer, -4 to 4, default 4 */
    LV2_RESTATE_PORTS
};

/* the last run() of any instance, one at a time */
struct lv2_restate_fixture
{
    unsigned runs;                          /* runs of one frame or more */
    float port[LV2_RESTATE_PORTS];          /* each control port as that run read it */
    unsigned taken[LV2_RESTATE_PORTS];      /* the runs that took the port's value, because it had moved */
};

#endif
