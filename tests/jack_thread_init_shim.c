// SPDX-License-Identifier: GPL-3.0-or-later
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

/* A test double for what jack2's libjack does and PipeWire's does not: jack2 calls a client's thread-init callback on
 * every thread of the client that runs callbacks, its notification thread too, not on the process thread alone, and in
 * no fixed order (Odin2's CLAP build, whose clap-helpers terminate on a host that names the wrong audio thread, died on
 * jackd in five of five adds). Preloaded under the host, the shim lets the real libjack do everything and, once a
 * client is active, calls the thread-init callback the host registered for it once more, on a thread of its own and
 * after JACK_THREAD_INIT_SHIM_DELAY_MS (default 300), so the process thread has run cycles by then. It writes to
 * JACK_THREAD_INIT_SHIM_LOG a line for each call it made:
 *   stray <client> */

#include <dlfcn.h>
#include <pthread.h>
#include <stdio.h>
#include <stdlib.h>
#include <unistd.h>
#include <jack/jack.h>

static pthread_mutex_t g_lock = PTHREAD_MUTEX_INITIALIZER;

#define CLIENTS_MAX 256
static struct init
{
    jack_client_t *client;
    JackThreadInitCallback function;
    void *arg;
} g_inits[CLIENTS_MAX];
static int g_ninits;

static struct init *find(jack_client_t *client)
{
    int k;

    for (k = 0; k < g_ninits; k++)
        if (g_inits[k].client == client)
            return &g_inits[k];
    return NULL;
}

static void *stray_thread(void *data)
{
    const char *delay = getenv("JACK_THREAD_INIT_SHIM_DELAY_MS"), *path = getenv("JACK_THREAD_INIT_SHIM_LOG");
    jack_client_t *client = data;
    struct init *c;
    FILE *f;

    usleep((useconds_t)(delay ? atoi(delay) : 300) * 1000u);
    pthread_mutex_lock(&g_lock);
    if ((c = find(client)) && c->function)
    {
        c->function(c->arg);
        if (path && (f = fopen(path, "a")))
        {
            fprintf(f, "stray %p\n", (void *)client);
            fclose(f);
        }
    }
    pthread_mutex_unlock(&g_lock);
    return NULL;
}

__attribute__((visibility("default"))) int jack_set_thread_init_callback(jack_client_t *client,
                                                                         JackThreadInitCallback function, void *arg)
{
    int (*real)(jack_client_t *, JackThreadInitCallback, void *) = dlsym(RTLD_NEXT, "jack_set_thread_init_callback");
    struct init *c;

    pthread_mutex_lock(&g_lock);
    if (!(c = find(client)) && g_ninits < CLIENTS_MAX)
    {
        c = &g_inits[g_ninits++];
        c->client = client;
    }
    if (c)
    {
        c->function = function;
        c->arg = arg;
    }
    pthread_mutex_unlock(&g_lock);
    return real(client, function, arg);
}

__attribute__((visibility("default"))) int jack_activate(jack_client_t *client)
{
    int (*real)(jack_client_t *) = dlsym(RTLD_NEXT, "jack_activate");
    int ret = real(client);
    pthread_t thread;

    if (ret == 0 && pthread_create(&thread, NULL, stray_thread, client) == 0)
        pthread_detach(thread);
    return ret;
}

__attribute__((visibility("default"))) int jack_client_close(jack_client_t *client)
{
    int (*real)(jack_client_t *) = dlsym(RTLD_NEXT, "jack_client_close");
    struct init *c;

    pthread_mutex_lock(&g_lock);
    if ((c = find(client)))
        *c = g_inits[--g_ninits];
    pthread_mutex_unlock(&g_lock);
    return real(client);
}
