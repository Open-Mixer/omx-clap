/* SPDX-License-Identifier: GPL-3.0-or-later */
/* Copyright (C) 2026 Pau Aliagas <linuxnow@gmail.com> */
/*
 * omx-fault.lv2 (lv2_fault.c): the in-process fault trap's positive control (#319, include/omx-clap/fault_trap.h). A -20 dB stereo
 * pad whose run() faults on demand: its `fault` control port names the fault its next run() makes.
 */
#ifndef LV2_FAULT_H
#define LV2_FAULT_H

#define LV2_FAULT_URI           "urn:openmixer:test:fault"
#define LV2_FAULT_GAIN          0.1f    /* -20 dB, the pad's gain while it does not fault */

/* the `fault` port's values: what run() does */
#define LV2_FAULT_NONE          0       /* the pad */
#define LV2_FAULT_OVERRUN       1       /* writes on past the end of its right output until the store faults: inside the
                                         * host's bounce, the guard page after it; the trap CONTAINS it */
#define LV2_FAULT_WILD          2       /* one store into a page that is no host buffer (a PROT_NONE page of its own,
                                         * standing for the host's heap); the trap must NOT contain it */
#define LV2_FAULT_DIVIDE        3       /* an integer division by zero, SIGFPE (aarch64 does not trap one: raised there);
                                         * the trap CONTAINS it */

#endif
