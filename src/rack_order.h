/* SPDX-License-Identifier: GPL-3.0-or-later */
/*
 * This file is part of omx-clap-host.
 *
 * Copyright (C) 2026 Pau Aliagas <linuxnow@gmail.com>
 */

/*
 * rack_order: the order a chain with a port for each member runs in, from the links between its members.
 *
 * A member runs after every member it reads. JACK hands a block over inside one client only when the reader asks for its
 * buffer after the writer has written it, so the order is the sound: a reader placed first would play the block before.
 * Members no link orders keep the order they arrived in, so the answer never depends on the order that was before.
 *
 * In a loop someone has to read the block before. It is the member of the loop that arrived first; what follows a loop
 * runs after all of it.
 *
 * Pure: no JACK, no table, no memory of its own.
 */

#ifndef RACK_ORDER_H
#define RACK_ORDER_H

#include <stdint.h>

/* a member is one bit of a 64 bit word */
#define RACK_ORDER_MAX 64

void rack_order(const uint64_t *feeds, uint32_t n, uint32_t *order);

#endif
