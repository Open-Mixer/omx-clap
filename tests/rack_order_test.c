/* SPDX-License-Identifier: GPL-3.0-or-later */
/*
 * This file is part of omx-clap-host.
 *
 * Copyright (C) 2026 Pau Aliagas <linuxnow@gmail.com>
 */

/*
 * rack_order_test: the order a chain with a port for each member runs in (src/rack_order.h). Named cases first, then a
 * long run of drawn link sets, each answer held to the contract by a second reading of it that shares no code.
 */

#include <stdio.h>
#include <stdlib.h>
#include <string.h>

#include "rack_order.h"

static int failures;

#define CHECK(cond, ...)                                                                                              \
    do {                                                                                                              \
        if (!(cond)) {                                                                                                \
            printf("FAIL " __VA_ARGS__);                                                                              \
            printf("\n");                                                                                             \
            failures++;                                                                                               \
        }                                                                                                             \
    } while (0)

/* links "ab bc": a feeds b, b feeds c; arrived "bac": b came first; the answer as letters */
static const char *order_of(const char *links, const char *arrived)
{
    static char out[RACK_ORDER_MAX + 1];
    uint64_t feeds[26] = { 0 };
    uint32_t order[26], n = (uint32_t)strlen(arrived), i;

    for (; *links; links += links[2] ? 3 : 2)
        feeds[strchr(arrived, links[0]) - arrived] |= (uint64_t)1 << (strchr(arrived, links[1]) - arrived);
    rack_order(feeds, n, order);
    for (i = 0; i < n; i++)
        out[i] = arrived[order[i]];
    out[n] = 0;
    return out;
}

static void expect(const char *arm, const char *links, const char *arrived, const char *want)
{
    const char *got = order_of(links, arrived);

    CHECK(!strcmp(got, want), "%s: links '%s', arrived %s: %s, not %s", arm, links, arrived, got, want);
}

static void test_named(void)
{
    expect("no-link", "", "cab", "cab");
    expect("links-order", "cb ba", "abc", "cba");
    expect("two-paths", "ab cd", "cadb", "cadb");
    expect("diamond", "ab ac bd cd", "dcba", "acbd");
    expect("self-link", "aa ab", "ba", "ab");
    expect("loop-first-arrived", "ab bc ca", "bca", "bca");
    expect("after-the-loop", "ab ba bc", "cab", "abc");
    expect("after-a-longer-loop", "ab bc ca cd", "dabc", "abcd");
    expect("before-the-loop", "ca ab ba", "abc", "cab");
}

/* whether a path of links leads from one member to another, by walking them */
static int reaches(const uint64_t *feeds, uint32_t n, uint32_t from, uint32_t to)
{
    uint64_t seen = 0, front = feeds[from];
    uint32_t i;

    while (front & ~seen)
    {
        uint64_t next = 0;

        seen |= front;
        for (i = 0; i < n; i++)
            if (front >> i & 1)
                next |= feeds[i];
        front = next;
    }
    return (int)(seen >> to & 1);
}

static void test_drawn(void)
{
    int round;

    srand(20261226);
    for (round = 0; round < 3000 && !failures; round++)
    {
        uint32_t n = round % 50 ? 1 + (uint32_t)rand() % 9 : RACK_ORDER_MAX, order[RACK_ORDER_MAX], place[RACK_ORDER_MAX];
        uint64_t feeds[RACK_ORDER_MAX] = { 0 }, seen = 0;
        uint32_t i, k, links = (uint32_t)rand() % (2 * n);

        for (i = 0; i < links; i++)
            feeds[(uint32_t)rand() % n] |= (uint64_t)1 << ((uint32_t)rand() % n);
        rack_order(feeds, n, order);
        for (i = 0; i < n; i++)
        {
            CHECK(order[i] < n && !(seen >> order[i] & 1), "drawn %d: place %u is not a member of its own", round, i);
            if (order[i] >= n)
                return;
            seen |= (uint64_t)1 << order[i];
            place[order[i]] = i;
        }
        for (i = 0; i < n; i++)
            for (k = 0; k < n; k++)
                if (i != k && feeds[i] >> k & 1 && !reaches(feeds, n, k, i))
                    CHECK(place[i] < place[k], "drawn %d: %u feeds %u and runs after it", round, i, k);
    }
}

int main(void)
{
    test_named();
    test_drawn();
    if (!failures)
        printf("rack_order_test: PASS\n");
    return failures != 0;
}
