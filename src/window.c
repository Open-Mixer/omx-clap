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
 * window.c: a plugin's own window over clap.gui, Wayland or X11 (window.h). The APIs a show tries are a table, in its
 * order: Wayland floating, X11 embedded, X11 floating (#329). CLAP gives Wayland no parent handle, so a Wayland window
 * is always the plugin's own toplevel and the host holds no Wayland connection: it only checks that the compositor
 * WAYLAND_DISPLAY names answers. X11 is one xcb connection, opened by the first show and closed with the last X window;
 * one top-level window per plugin that embeds, titled with the plugin's name, which the plugin's window is set into
 * (set_parent); none for a plugin that only floats, which opens its own. The X events are read on the idle tick: a
 * resize of the host's window is the plugin's set_size, its close button (WM_DELETE_WINDOW) hides the plugin, a new
 * RESOURCE_MANAGER on the root (another Xft.dpi) is an embedding plugin's set_scale again (#229). The
 * plugin's timers and descriptors, which a plugin's window lives on, are the library's tick (clap.timer-support,
 * clap.posix-fd-support).
 * Wayland needs no library of the host's, so it is always built; only the X11 entries and the xcb they speak are behind
 * OMX_CLAP_HOST_X11, which a build without xcb (or X11=0) leaves undefined: its shows try Wayland alone.
 */

#include <stdatomic.h>
#include <stdint.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <unistd.h>
#include <sys/socket.h>
#include <sys/un.h>
#include <clap/ext/gui.h>
#ifdef OMX_CLAP_HOST_X11
#include <xcb/xcb.h>
#endif

#include <omx-contract/check.h>
#include <plugin-hostd-protocol/numbers.h>

#include <omx-clap/host_limits.h>
#include "effects.h"
#include "window.h"
#include "slot_table.h"

/* the size of a window whose plugin names none */
#define WINDOW_DEFAULT_WIDTH    400u
#define WINDOW_DEFAULT_HEIGHT   300u

/* what a plugin asked of the host from any thread, for the tick to answer */
#define WINDOW_REQ_RESIZE       (1u << 0)
#define WINDOW_REQ_HINTS        (1u << 1)
#define WINDOW_REQ_SHOW         (1u << 2)
#define WINDOW_REQ_HIDE         (1u << 3)
#define WINDOW_REQ_CLOSED       (1u << 4)
#define WINDOW_REQ_DESTROYED    (1u << 5)

struct window;

/* a window API a show may take: the display it needs, found and let go */
struct window_api
{
    const char *name;               ///< CLAP_WINDOW_API_*
    int floating;                   ///< the plugin opens its own window; the host makes none
    int (*connect)(void);           ///< 0 when the display this API shows on answers, -1 when there is none
    void (*release)(void);          ///< the display let go once no window of this API is left
    int (*lost)(void);              ///< 1 when its connection ended by itself; NULL: the host has none
    uint32_t *open;                 ///< the windows of this API made and not yet destroyed
    double (*scale)(const struct window *w);    ///< the scale of the output w is on (2.0 is 200 %), NULL when unknown
};

struct window
{
    struct omx_clap_instance *_Atomic in;   ///< the plugin whose window this is, NULL for a free slot
    const clap_plugin_gui_t *gui;
    const struct window_api *api;   ///< the API the window was made with
    int floating;                   ///< the plugin opens its own window; the host made none
    int created;                    ///< gui->create answered true, and no destroy since
    int visible;
    int resizable;                  ///< what gui->can_resize last answered
    uint32_t xid;                   ///< the host's window, 0 for a floating plugin
    uint32_t width, height;         ///< the size the host's window has, as the host last set it or the plugin agreed to
    double scale;                   ///< the scale the plugin was last given (set_scale), 0 before any
    _Atomic uint32_t requests;      ///< WINDOW_REQ_*
    _Atomic uint64_t request_size;  ///< the last request_resize: width << 32 | height
};

/* a slot per plugin instance, never freed: a plugin's thread that calls the host reads a slot that stays */
static struct window *g_windows; // slot_table.h: a slot is open from its first window on
static _Atomic uint32_t g_high;     // the slots ever claimed: the calls look no further
static int g_scale_moved;           // a display said since the last tick that the scale of an output may have changed

/* a display's word that the scale of an output may have changed, or that a window may be on another output now: the
 * next tick reads the scale of every embedded window again (window_scale). Only X11 says it, so a build without xcb
 * has no caller */
static __attribute__((unused)) void scale_moved(void)
{
    g_scale_moved = 1;
}

static struct window *window_of(const struct omx_clap_instance *in)
{
    const uint32_t high = atomic_load_explicit(&g_high, memory_order_acquire);

    if (!in)
        return NULL;
    for (uint32_t i = 0; i < high; i++)
        if (atomic_load_explicit(&g_windows[i].in, memory_order_acquire) == in)
            return &g_windows[i];
    return NULL;
}

/* the plugin's call to the host's clap.gui: host_data is the instance (omx_clap_host_offer_gui) */
static struct window *window_of_host(const clap_host_t *host)
{
    return host ? window_of((const struct omx_clap_instance *)host->host_data) : NULL;
}

static void request(struct window *w, uint32_t bits)
{
    atomic_fetch_or_explicit(&w->requests, bits, memory_order_release);
    omx_clap_host_wake();       // the plugin's gui request, from any thread: the tick serves it (window_idle)
}

static void host_resize_hints_changed(const clap_host_t *host)
{
    struct window *w = window_of_host(host);

    if (w)
        request(w, WINDOW_REQ_HINTS);
}

static bool host_request_resize(const clap_host_t *host, uint32_t width, uint32_t height)
{
    struct window *w = window_of_host(host);

    if (!w || w->floating || width == 0 || height == 0)
        return false;
    atomic_store_explicit(&w->request_size, (uint64_t)width << 32 | height, memory_order_relaxed);
    request(w, WINDOW_REQ_RESIZE);
    return true;
}

static bool host_request_show(const clap_host_t *host)
{
    struct window *w = window_of_host(host);

    if (!w)
        return false;
    request(w, WINDOW_REQ_SHOW);
    return true;
}

static bool host_request_hide(const clap_host_t *host)
{
    struct window *w = window_of_host(host);

    if (!w)
        return false;
    request(w, WINDOW_REQ_HIDE);
    return true;
}

static void host_closed(const clap_host_t *host, bool was_destroyed)
{
    struct window *w = window_of_host(host);

    if (w)
        request(w, WINDOW_REQ_CLOSED | (was_destroyed ? WINDOW_REQ_DESTROYED : 0u));
}

static const clap_host_gui_t g_host_gui = {
    host_resize_hints_changed, host_request_resize, host_request_show, host_request_hide, host_closed
};

static uint32_t g_wl_open;          // the Wayland windows made and not yet destroyed

/* the compositor WAYLAND_DISPLAY names answers a connection: -1 when it is unset or nothing listens. The host speaks no
 * Wayland itself, the plugin opens a connection of its own, so this one is closed at once */
static int wl_connect(void)
{
    const char *display = getenv("WAYLAND_DISPLAY"), *dir = getenv("XDG_RUNTIME_DIR");
    struct sockaddr_un addr = { .sun_family = AF_UNIX };
    int fd, n, answered;

    if (!display || !display[0])
        return -1;
    if (display[0] == '/')
        n = snprintf(addr.sun_path, sizeof(addr.sun_path), "%s", display);
    else if (dir && dir[0])
        n = snprintf(addr.sun_path, sizeof(addr.sun_path), "%s/%s", dir, display);
    else
        return -1;
    if (n < 0 || (size_t)n >= sizeof(addr.sun_path))
        return -1;
    fd = socket(AF_UNIX, SOCK_STREAM | SOCK_CLOEXEC, 0);
    if (fd < 0)
        return -1;
    answered = connect(fd, (const struct sockaddr *)&addr, sizeof(addr)) == 0;
    close(fd);
    return answered ? 0 : -1;
}

/* nothing to let go: the host keeps no Wayland connection */
static void wl_release(void)
{
}

#ifdef OMX_CLAP_HOST_X11
static xcb_connection_t *g_x;
static xcb_screen_t *g_screen;
static xcb_atom_t g_wm_protocols, g_wm_delete, g_net_wm_name, g_utf8_string;
static uint32_t g_open;             // the X windows made and not yet destroyed: the connection closes at 0

static xcb_atom_t atom(const char *name)
{
    xcb_intern_atom_reply_t *r = xcb_intern_atom_reply(g_x, xcb_intern_atom(g_x, 0, (uint16_t)strlen(name), name), NULL);
    xcb_atom_t a = r ? r->atom : XCB_ATOM_NONE;

    free(r);
    return a;
}

/** The connection to the display DISPLAY names, opened once.
 * PRE: none
 * POST: 0 with the connection and its screen, or -1 with none when DISPLAY is unset or the server refuses. */
static int x_connect(void)
{
    const char *display = getenv("DISPLAY");
    xcb_screen_iterator_t it;
    int screen = 0;

    if (g_x)
        return 0;
    if (!display || !display[0])
        return -1;
    g_x = xcb_connect(NULL, &screen);
    if (xcb_connection_has_error(g_x))
    {
        xcb_disconnect(g_x);
        g_x = NULL;
        return -1;
    }
    for (it = xcb_setup_roots_iterator(xcb_get_setup(g_x)); it.rem && screen > 0; screen--)
        xcb_screen_next(&it);
    g_screen = it.data;
    g_wm_protocols = atom("WM_PROTOCOLS");
    g_wm_delete = atom("WM_DELETE_WINDOW");
    g_net_wm_name = atom("_NET_WM_NAME");
    g_utf8_string = atom("UTF8_STRING");
    // the root's property changes: a new RESOURCE_MANAGER may name another Xft.dpi, the scale (x_scale)
    xcb_change_window_attributes(g_x, g_screen->root, XCB_CW_EVENT_MASK, (const uint32_t[]){ XCB_EVENT_MASK_PROPERTY_CHANGE });
    OMXC_POST(g_x != NULL && g_screen != NULL);
    return 0;
}

/* the connection closed once no window is left */
static void x_release(void)
{
    if (g_x && g_open == 0)
    {
        xcb_disconnect(g_x);
        g_x = NULL;
        g_screen = NULL;
    }
}

/** The X server's end of the connection is gone (it ended, or it was started again); nothing serves the windows on it.
 * PRE: none
 * POST: none */
static int x_lost(void)
{
    return g_x && xcb_connection_has_error(g_x);
}

/* WM_NORMAL_HINTS: a window the plugin cannot resize has its size as both its least and its most */
static void x_size_hints(const struct window *w)
{
    uint32_t hints[18] = { 0 };

    if (!w->resizable)
    {
        hints[0] = 16u | 32u;       // PMinSize | PMaxSize
        hints[5] = hints[7] = w->width;
        hints[6] = hints[8] = w->height;
    }
    xcb_change_property(g_x, XCB_PROP_MODE_REPLACE, w->xid, XCB_ATOM_WM_NORMAL_HINTS, XCB_ATOM_WM_SIZE_HINTS, 32, 18, hints);
}

static void x_resize(const struct window *w)
{
    const uint32_t size[2] = { w->width, w->height };

    xcb_configure_window(g_x, w->xid, XCB_CONFIG_WINDOW_WIDTH | XCB_CONFIG_WINDOW_HEIGHT, size);
}

/* the host's window of the plugin's size, titled, its close button asking (WM_DELETE_WINDOW), not yet mapped */
static uint32_t x_window_make(const struct window *w, const char *title)
{
    static const char wm_class[] = "omx-clap-host\0omx-clap-host";
    const uint32_t values[2] = { g_screen->black_pixel, XCB_EVENT_MASK_STRUCTURE_NOTIFY };
    const uint32_t xid = xcb_generate_id(g_x);

    xcb_create_window(g_x, XCB_COPY_FROM_PARENT, xid, g_screen->root, 0, 0, (uint16_t)w->width, (uint16_t)w->height, 0,
                      XCB_WINDOW_CLASS_INPUT_OUTPUT, g_screen->root_visual, XCB_CW_BACK_PIXEL | XCB_CW_EVENT_MASK, values);
    xcb_change_property(g_x, XCB_PROP_MODE_REPLACE, xid, XCB_ATOM_WM_NAME, XCB_ATOM_STRING, 8, (uint32_t)strlen(title), title);
    xcb_change_property(g_x, XCB_PROP_MODE_REPLACE, xid, g_net_wm_name, g_utf8_string, 8, (uint32_t)strlen(title), title);
    xcb_change_property(g_x, XCB_PROP_MODE_REPLACE, xid, XCB_ATOM_WM_CLASS, XCB_ATOM_STRING, 8, sizeof(wm_class), wm_class);
    xcb_change_property(g_x, XCB_PROP_MODE_REPLACE, xid, g_wm_protocols, XCB_ATOM_ATOM, 32, 1, &g_wm_delete);
    return xid;
}

/* the host's window of an embedding plugin, mapped, unmapped or destroyed with the plugin's; nothing for a floating one */
static void x_map(const struct window *w)
{
    if (w->xid)
        xcb_map_window(g_x, w->xid);
}

static void x_unmap(const struct window *w)
{
    if (w->xid)
        xcb_unmap_window(g_x, w->xid);
}

static void x_destroy(const struct window *w)
{
    if (w->xid)
        xcb_destroy_window(g_x, w->xid);
}

static void x_flush(void)
{
    if (g_x)
        xcb_flush(g_x);
}

/** The scale the X resources give the screen: Xft.dpi in the root's RESOURCE_MANAGER, 96 dpi a scale of 1.0, as the
 * toolkits read it. X11 gives every output of a screen that one scale, so a window moved to another output keeps it
 * and only a new RESOURCE_MANAGER changes it (x_events); 1.0 when no resource names a dpi.
 * PRE: the display is open.
 * POST: a scale above 0. */
static double x_scale(const struct window *w)
{
    xcb_get_property_reply_t *r;
    double scale = 1.0;

    (void)w;
    OMXC_PRE(g_x != NULL && g_screen != NULL);
    r = xcb_get_property_reply(g_x, xcb_get_property(g_x, 0, g_screen->root, XCB_ATOM_RESOURCE_MANAGER, XCB_ATOM_STRING, 0, 16384), NULL);
    if (!r)
        return scale;
    for (const char *s = xcb_get_property_value(r), *end = s + xcb_get_property_value_length(r); s < end;)
    {
        const char *nl = memchr(s, '\n', (size_t)(end - s)), *eol = nl ? nl : end;
        char value[32];
        double asked;

        if (eol - s > 8 && !memcmp(s, "Xft.dpi:", 8) && (size_t)(eol - s - 8) < sizeof(value))
        {
            memcpy(value, s + 8, (size_t)(eol - s - 8));
            value[eol - s - 8] = '\0';
            asked = phd_number_read(value, NULL) / 96.0;
            if (asked > 0.0)
                scale = asked;
        }
        s = eol + 1;
    }
    free(r);
    OMXC_POST(scale > 0.0);
    return scale;
}

/* the host's window after the plugin's requests: its size hints read again, the size the plugin asked */
static void x_requested(struct window *w, uint32_t req)
{
    if (!w->xid)
        return;
    if (req & WINDOW_REQ_HINTS)
        x_size_hints(w);
    if (req & WINDOW_REQ_RESIZE)
    {
        const uint64_t size = atomic_load_explicit(&w->request_size, memory_order_relaxed);

        w->width = (uint32_t)(size >> 32);
        w->height = (uint32_t)size;
        if (!w->resizable)
            x_size_hints(w);
        x_resize(w);
    }
}
#else
/* built without xcb: no window of the host's is ever made, and there is no X connection to serve */
static void x_map(const struct window *w) { (void)w; }
static void x_unmap(const struct window *w) { (void)w; }
static void x_destroy(const struct window *w) { (void)w; }
static void x_flush(void) { }
static void x_requested(struct window *w, uint32_t req) { (void)w; (void)req; }
#endif

/* the APIs a show tries, first to last: the first the plugin offers whose display answers is taken. Wayland first, on
 * the decision of 2026-10-24 (#329): a Wayland session shows a Wayland window, and X11 (through Xwayland there)
 * only for a plugin with none. A plugin that offers X11 embedded but has no set_parent falls to X11 floating when it
 * offers that. Built without xcb, Wayland is the one entry */
static const struct window_api g_apis[] = {
    { CLAP_WINDOW_API_WAYLAND, 1, wl_connect, wl_release, NULL, &g_wl_open, NULL },
#ifdef OMX_CLAP_HOST_X11
    { CLAP_WINDOW_API_X11, 0, x_connect, x_release, x_lost, &g_open, x_scale },
    { CLAP_WINDOW_API_X11, 1, x_connect, x_release, x_lost, &g_open, NULL },
#endif
};

/** The plugin's gui and the host's window destroyed, the display let go with its last window, and the slot free for the
 * next show. The plugin's destroy is called also for a window the plugin itself, its user or the display took away: CLAP
 * asks it as the host's answer to closed(was_destroyed), and a plugin whose gui was not destroyed may refuse a second
 * create.
 * PRE: the plugin's gui was created and not destroyed since, and it is counted open.
 * POST: the slot is free, its gui no longer created. */
static void window_drop(struct window *w)
{
    struct omx_clap_instance *in = atomic_load_explicit(&w->in, memory_order_relaxed);

    OMXC_PRE(in != NULL && w->created && *w->api->open > 0);
    omx_abi_g(OMX_ABI_GUARD_OF(in), "gui.destroy", (const void *)w->gui->destroy, OMX_ABI_A(in->plugin), 0, 0, 0, 0, 0);
    x_destroy(w);
    x_flush();
    atomic_store_explicit(&w->in, NULL, memory_order_release);
    w->created = 0;
    w->visible = 0;
    w->xid = 0;
    (*w->api->open)--;
    w->api->release();
    in = atomic_load_explicit(&w->in, memory_order_relaxed);
    OMXC_POST(in == NULL && !w->created);
}

/** The windows of a display whose connection has ended are dropped: they are gone from every screen, and the connection
 * is opened again only once the last of them is let go. The plugins run on; their next show makes a new window.
 * PRE: none
 * POST: no window is left on a display that is lost. */
static void windows_lost(void)
{
    const uint32_t high = atomic_load_explicit(&g_high, memory_order_relaxed);
    uint32_t gone = 0, left = 0;

    for (uint32_t i = 0; i < high; i++)
        if (atomic_load_explicit(&g_windows[i].in, memory_order_relaxed) && g_windows[i].created && g_windows[i].api->lost
            && g_windows[i].api->lost())
        {
            window_drop(&g_windows[i]);
            gone++;
        }
    if (gone)
        fprintf(stderr, "window: the connection to the display is lost, %u windows with it; the plugins run on\n", gone);
    for (uint32_t i = 0; i < high; i++)
        left += g_windows[i].created && g_windows[i].api->lost && g_windows[i].api->lost();
    OMXC_POST(left == 0);
}

/* the plugin's clap.gui call that answered false, on stderr: the reply carries only hosting.window.refused */
static void refused_say(const struct omx_clap_instance *in, const char *call)
{
    fprintf(stderr, "%s: clap.gui %s answered false; no window\n", in->desc->id, call);
}

/* the plugin given the scale of the output its window is on (set_scale), when it is not the scale it was last given:
 * at the create, before the size is asked, and on the tick after a display said the scale may have changed (#229).
 * An embedded window only: CLAP calls set_scale for no floating one (free-audio/clap#396, #408). A false answer is the
 * plugin's choice to read the scale from the system itself, and the scale is not given again until it changes */
static void window_scale(struct window *w, struct omx_abi_guard *g)
{
    struct omx_clap_instance *in = atomic_load_explicit(&w->in, memory_order_relaxed);
    double scale;

    if (w->floating || !w->api->scale || !w->gui->set_scale)
        return;
    scale = w->api->scale(w);
    if (!(scale > 0.0) || scale == w->scale)
        return;
    w->scale = scale;
    // the scale is a double: it reaches the plugin in its first floating-point register (omx_abi_gd)
    (void)omx_abi_gd(g, "gui.set_scale", (const void *)w->gui->set_scale, OMX_ABI_A(in->plugin), 0, 0, 0, scale);
}

static int window_unhide(struct window *w, const char **code)
{
    struct omx_clap_instance *in = atomic_load_explicit(&w->in, memory_order_relaxed);

    if (w->visible)
        return 0;
    x_map(w);
    if (!OMX_ABI_CALL(OMX_ABI_GUARD_OF(in), "gui.show", w->gui->show, in->plugin))
    {
        refused_say(in, "show");
        x_unmap(w);
        x_flush();
        *code = CLAP_HOST_CODE_WINDOW_REFUSED;
        return -1;
    }
    w->visible = 1;
    x_flush();
    return 0;
}

static void window_conceal(struct window *w)
{
    struct omx_clap_instance *in = atomic_load_explicit(&w->in, memory_order_relaxed);

    if (!w->visible)
        return;
    OMX_ABI_VCALL(OMX_ABI_GUARD_OF(in), "gui.hide", w->gui->hide, in->plugin);
    x_unmap(w);
    x_flush();
    w->visible = 0;
}

/** A free slot claimed for `in`.
 * PRE: in, gui and api are not NULL.
 * POST: a slot that is in's, its window not made; NULL when every slot is a window already, or it cannot be opened. */
static struct window *window_claim(struct omx_clap_instance *in, const clap_plugin_gui_t *gui, const struct window_api *api)
{
    uint32_t high = atomic_load_explicit(&g_high, memory_order_relaxed), i;
    struct window *w = NULL;

    OMXC_PRE(in != NULL && gui != NULL && api != NULL);
    for (i = 0; i < high && !w; i++)
        if (!atomic_load_explicit(&g_windows[i].in, memory_order_relaxed))
            w = &g_windows[i];
    if (!w && g_windows && high < OMX_HOSTED_STAGE_MAX_PLUGIN_INSTANCES)
        w = &g_windows[high];
    if (!w || !slot_table_open(w, sizeof(*w)))
        return NULL;
    w->gui = gui;
    w->api = api;
    w->floating = api->floating;
    w->created = w->visible = w->resizable = 0;
    w->xid = 0;
    w->scale = 0.0;
    w->width = WINDOW_DEFAULT_WIDTH;
    w->height = WINDOW_DEFAULT_HEIGHT;
    atomic_store_explicit(&w->requests, 0u, memory_order_relaxed);
    atomic_store_explicit(&w->in, in, memory_order_release);
    if (w == &g_windows[high])
        atomic_store_explicit(&g_high, high + 1, memory_order_release);
    OMXC_POST(w->gui == gui && w->api == api && !w->created);
    return w;
}

/* the first API of g_apis the plugin offers and whose display answers; NULL with *code unsupported when it offers
 * none, no-display when it offers one but no display of any it offers answers */
static const struct window_api *window_api_pick(const clap_plugin_t *plugin, const clap_plugin_gui_t *gui, const char **code)
{
    int offered = 0;

    for (size_t i = 0; i < sizeof(g_apis) / sizeof(g_apis[0]); i++)
    {
        const struct window_api *api = &g_apis[i];

        if (!OMX_ABI_CALL(NULL, "gui.is_api_supported", gui->is_api_supported, plugin, api->name, api->floating) || (!api->floating && !gui->set_parent))
            continue;
        offered = 1;
        if (api->connect() == 0)
            return api;
    }
    *code = offered ? CLAP_HOST_CODE_WINDOW_NO_DISPLAY : CLAP_HOST_CODE_WINDOW_UNSUPPORTED;
    return NULL;
}

#ifdef OMX_CLAP_HOST_X11
/** An embedding plugin's window after its create: the scale, the size, the host's window made and set as its parent.
 * PRE: the plugin's gui was created and counted open, and the display is connected.
 * POST: 0 with the host's window made, or -1 with *code set, the gui destroyed and the slot free. */
static int x_embed(struct window *w, struct omx_clap_instance *in, const char *title, const char **code)
{
    const clap_plugin_t *plugin = in->plugin;
    const clap_plugin_gui_t *gui = w->gui;
    clap_window_t parent;
    uint32_t width = 0, height = 0;

    OMXC_PRE(w->created && g_x != NULL);
    window_scale(w, NULL);
    w->resizable = gui->can_resize && OMX_ABI_CALL(NULL, "gui.can_resize", gui->can_resize, plugin);
    if (gui->get_size && OMX_ABI_CALL(NULL, "gui.get_size", gui->get_size, plugin, &width, &height) && width > 0 && height > 0)
    {
        w->width = width;
        w->height = height;
    }
    w->xid = x_window_make(w, title);
    x_size_hints(w);
    // the window exists on the server before the plugin names it as its parent over a connection of its own
    free(xcb_get_input_focus_reply(g_x, xcb_get_input_focus(g_x), NULL));
    parent.api = CLAP_WINDOW_API_X11;
    parent.x11 = w->xid;
    if (!OMX_ABI_CALL(NULL, "gui.set_parent", gui->set_parent, plugin, &parent))
    {
        refused_say(in, "set_parent");
        window_drop(w);
        *code = CLAP_HOST_CODE_WINDOW_REFUSED;
        return -1;
    }
    OMXC_POST(w->xid != 0);
    return 0;
}
#endif

/** A plugin's own window, as clap.gui orders it: create, the scale, the size, the parent (or the title of a floating
 * one), show.
 * PRE: `in` has no window whose gui is created.
 * POST: 0 with the window shown, or -1 with *code the reason and no window of `in` left. */
static int window_make(struct omx_clap_instance *in, const char *title, const char **code)
{
    const clap_plugin_t *plugin = in->plugin;
    const clap_plugin_gui_t *gui = OMX_ABI_CALL(NULL, "get_extension", plugin->get_extension, plugin, CLAP_EXT_GUI);
    const struct window_api *api;
    struct window *w = window_of(in);

    OMXC_PRE(!w || !w->created);
    if (!gui || !gui->is_api_supported || !gui->create || !gui->destroy || !gui->show || !gui->hide)
    {
        *code = CLAP_HOST_CODE_WINDOW_UNSUPPORTED;
        return -1;
    }
    if (!(api = window_api_pick(plugin, gui, code)))
        return -1;
    w = window_claim(in, gui, api);
    if (!w || !OMX_ABI_CALL(NULL, "gui.create", gui->create, plugin, api->name, api->floating))
    {
        if (w)
        {
            atomic_store_explicit(&w->in, NULL, memory_order_release);
            refused_say(in, "create");
        }
        api->release();
        *code = CLAP_HOST_CODE_WINDOW_REFUSED;
        return -1;
    }
    w->created = 1;
    (*api->open)++;
    if (api->floating)
    {
        if (gui->suggest_title)
            OMX_ABI_VCALL(NULL, "gui.suggest_title", gui->suggest_title, plugin, title);
    }
#ifdef OMX_CLAP_HOST_X11
    else if (x_embed(w, in, title, code) != 0)
        return -1;
#endif
    if (window_unhide(w, code) != 0)
    {
        window_drop(w);
        return -1;
    }
    OMXC_POST(w->created && w->visible);
    return 0;
}

#ifdef OMX_CLAP_HOST_X11
/* the host's window resized by its user (or its window manager): the plugin is asked to take the size, as near as it
 * can, or the window goes back to the plugin's own size */
static void window_configured(struct window *w, uint32_t width, uint32_t height)
{
    struct omx_clap_instance *in = atomic_load_explicit(&w->in, memory_order_relaxed);
    uint32_t cw = width, ch = height;

    if (!w->created || (width == w->width && height == w->height))
        return;
    if (w->resizable && w->gui->set_size)
    {
        if (w->gui->adjust_size)
            OMX_ABI_VCALL(OMX_ABI_GUARD_OF(in), "gui.adjust_size", w->gui->adjust_size, in->plugin, &cw, &ch);
        if (cw > 0 && ch > 0 && OMX_ABI_CALL(OMX_ABI_GUARD_OF(in), "gui.set_size", w->gui->set_size, in->plugin, cw, ch))
        {
            w->width = cw;
            w->height = ch;
        }
    }
    if (w->width != width || w->height != height)
        x_resize(w);
}

static struct window *window_of_xid(uint32_t xid)
{
    const uint32_t high = atomic_load_explicit(&g_high, memory_order_relaxed);

    for (uint32_t i = 0; i < high; i++)
        if (atomic_load_explicit(&g_windows[i].in, memory_order_relaxed) && g_windows[i].xid == xid)
            return &g_windows[i];
    return NULL;
}

/** The X events since the last tick, when a connection is open.
 * PRE: none
 * POST: none */
static void x_events(void)
{
    xcb_generic_event_t *e;

    if (!g_x)
        return;
    while ((e = xcb_poll_for_event(g_x)))
    {
        const uint8_t type = e->response_type & 0x7f;

        if (type == XCB_CONFIGURE_NOTIFY)
        {
            const xcb_configure_notify_event_t *c = (const xcb_configure_notify_event_t *)e;
            struct window *w = window_of_xid(c->window);

            if (w && c->window == c->event)
                window_configured(w, c->width, c->height);
        }
        else if (type == XCB_CLIENT_MESSAGE)
        {
            const xcb_client_message_event_t *m = (const xcb_client_message_event_t *)e;
            struct window *w = window_of_xid(m->window);

            if (w && m->type == g_wm_protocols && m->data.data32[0] == g_wm_delete)
                window_conceal(w);
        }
        else if (type == XCB_PROPERTY_NOTIFY)
        {
            const xcb_property_notify_event_t *p = (const xcb_property_notify_event_t *)e;

            if (p->window == g_screen->root && p->atom == XCB_ATOM_RESOURCE_MANAGER)
                scale_moved();
        }
        free(e);
    }
}

static int x_connected(void)
{
    return g_x != NULL;
}
#else
static void x_events(void) { }
static int x_connected(void) { return 0; }
#endif

/** What the plugin of this window asked since the last tick.
 * PRE: the slot is claimed.
 * POST: none */
static void window_requests(struct window *w)
{
    const uint32_t req = atomic_exchange_explicit(&w->requests, 0u, memory_order_acquire);
    struct omx_clap_instance *in = atomic_load_explicit(&w->in, memory_order_relaxed);
    const char *code;

    OMXC_PRE(in != NULL);
    if (!req || !w->created)
        return;
    if (req & (WINDOW_REQ_CLOSED | WINDOW_REQ_DESTROYED))
    {
        // a floating window its user closed: hidden, or destroyed when the plugin says its window is (was_destroyed)
        if (req & WINDOW_REQ_DESTROYED)
        {
            window_drop(w);
            return;
        }
        x_unmap(w);
        w->visible = 0;
    }
    if (req & WINDOW_REQ_HINTS)
        w->resizable = w->gui->can_resize && OMX_ABI_CALL(OMX_ABI_GUARD_OF(in), "gui.can_resize", w->gui->can_resize, in->plugin);
    x_requested(w, req);
    if (req & WINDOW_REQ_SHOW)
        (void)window_unhide(w, &code);
    if (req & WINDOW_REQ_HIDE)
        window_conceal(w);
}

/** window.h: the host's clap.gui offered to every plugin opened from now on.
 * PRE: none.
 * POST: none (without memory for the table no window opens, said on stderr). */
void window_init(void)
{
    if (!g_windows && !(g_windows = slot_table_make(OMX_HOSTED_STAGE_MAX_PLUGIN_INSTANCES, sizeof(*g_windows))))
        fprintf(stderr, "no memory for the table of the windows, no plugin's window opens\n");
    omx_clap_host_offer_gui(&g_host_gui);
}

/** window.h: the plugin's window shown, made on the first show and again after the display it was on ended.
 * PRE: `in` is a plugin and `code` takes the reason.
 * POST: none */
int window_show(struct omx_clap_instance *in, const char *title, const char **code)
{
    struct window *w;

    OMXC_PRE(in != NULL && code != NULL);
    windows_lost();     // a window on a display that ended since the last tick is no window: a new one is made
    w = window_of(in);
    if (w && w->created)
        return window_unhide(w, code);
    return window_make(in, title, code);
}

int window_hide(struct omx_clap_instance *in)
{
    struct window *w = window_of(in);

    if (w && w->created)
        window_conceal(w);
    return 0;
}

/** window.h: the plugin's window destroyed, before the plugin is; nothing when it has none.
 * PRE: none
 * POST: `in` has no window whose gui is created. */
void window_close(struct omx_clap_instance *in)
{
    struct window *w = window_of(in);

    if (w && w->created)
        window_drop(w);
    w = window_of(in);
    OMXC_POST(!w || !w->created);
}

int window_open(void)
{
    return x_connected() || g_wl_open;
}

/** window.h: the idle tick of the windows.
 * PRE: none
 * POST: none */
void window_idle(void)
{
    const uint32_t high = atomic_load_explicit(&g_high, memory_order_relaxed);

    // a Wayland window's requests (show, hide, closed) are served with no X connection open
    if (!x_connected() && !g_wl_open)
        return;
    x_events();
    windows_lost();
    for (uint32_t i = 0; i < high; i++)
        if (atomic_load_explicit(&g_windows[i].in, memory_order_relaxed))
            window_requests(&g_windows[i]);
    // a display said the scale may have changed: every embedded window's plugin given its output's scale, if it changed
    if (g_scale_moved)
    {
        g_scale_moved = 0;
        for (uint32_t i = 0; i < high; i++)
        {
            struct omx_clap_instance *in = atomic_load_explicit(&g_windows[i].in, memory_order_relaxed);

            if (in && g_windows[i].created)
                window_scale(&g_windows[i], OMX_ABI_GUARD_OF(in));
        }
    }
    x_flush();
}

/** window.h: every window closed and the X connection with them.
 * PRE: none
 * POST: no window is open. */
void window_finish(void)
{
    const uint32_t high = atomic_load_explicit(&g_high, memory_order_relaxed);
    uint32_t left = 0;

    for (uint32_t i = 0; i < high; i++)
        if (atomic_load_explicit(&g_windows[i].in, memory_order_relaxed) && g_windows[i].created)
            window_drop(&g_windows[i]);
    for (uint32_t i = 0; i < high; i++)
        left += g_windows[i].created;
    OMXC_POST(left == 0);
}
