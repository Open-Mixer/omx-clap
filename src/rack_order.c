/* SPDX-License-Identifier: GPL-3.0-or-later */
/*
 * This file is part of omx-clap-host.
 *
 * Copyright (C) 2026 Pau Aliagas <linuxnow@gmail.com>
 */

#include <omx-contract/check.h>

#include "rack_order.h"

/**
 * Close the links over the members not placed yet: before[i] becomes every member i hangs on, straight or through others.
 *
 * PRE: n is at most RACK_ORDER_MAX, before holds n words of straight links
 * POST: before[i] has the bit of every member with a path to i; a member of a loop has its own bit
 */
static void close_links(uint64_t *before, uint32_t n)
{
    uint32_t i, k;

    OMXC_PRE(before && n <= RACK_ORDER_MAX);
    for (k = 0; k < n; k++)
        for (i = 0; i < n; i++)
            if (before[i] >> k & 1)
                before[i] |= before[k];
    for (k = 0; k < n; k++)
        for (i = 0; i < n; i++)
            OMXC_POST(!(before[i] >> k & 1) || !(before[k] & ~before[i]));
}

/**
 * The member to place next: the first of those whose every unplaced giver also hangs on them.
 *
 * PRE: left is not 0 and has no bit above n; before is closed over the members of left
 * POST: a member of left. There always is one: the loops, taken as one each, have no loop between them
 */
static uint32_t next_member(const uint64_t *before, uint32_t n, uint64_t left)
{
    uint32_t i, k, found = n;

    OMXC_PRE(left);
    for (i = 0; i < n && found == n; i++)
    {
        int ready = 1;

        if (!(left >> i & 1))
            continue;
        for (k = 0; k < n && ready; k++)
            if (k != i && before[i] >> k & 1 && !(before[k] >> i & 1))
                ready = 0;
        if (ready)
            found = i;
    }
    OMXC_POST(found < n);
    return found;
}

/**
 * The order the members run in. They are given in the order they arrived: member 0 came first.
 *
 * PRE: n is at most RACK_ORDER_MAX; feeds[i] has the bit k when a port of member i is linked to a port of member k;
 *      order has room for n
 * POST: order holds every place 0..n-1 once. A member comes after each one that feeds it, except inside a loop, where
 *       the first to arrive starts and its own givers may follow it. A member's link to itself orders nothing. Members
 *       no link orders come in the order they arrived
 */
void rack_order(const uint64_t *feeds, uint32_t n, uint32_t *order)
{
    uint64_t left = n == RACK_ORDER_MAX ? UINT64_MAX : ((uint64_t)1 << n) - 1;
    uint32_t placed;

    OMXC_PRE(n <= RACK_ORDER_MAX && (!n || (feeds && order)));
    for (placed = 0; placed < n; placed++)
    {
        uint64_t before[RACK_ORDER_MAX] = { 0 };
        uint32_t i, k;

        for (i = 0; i < n; i++)
            for (k = 0; k < n; k++)
                if (i != k && left >> i & 1 && left >> k & 1 && feeds[i] >> k & 1)
                    before[k] |= (uint64_t)1 << i;
        close_links(before, n);
        order[placed] = next_member(before, n, left);
        left &= ~((uint64_t)1 << order[placed]);
    }
    OMXC_POST(!left);
}
