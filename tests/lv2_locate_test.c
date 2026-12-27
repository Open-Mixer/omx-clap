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

/* Which bundles on an LV2 path the host opens for a URI (src/lv2_locate.c): the manifest's text against each way a URI
 * is spelled in it, then a walk over a path of temporary directories, its order, its stop and its "~/", then which
 * manifests a second look reads again, counted as the kernel sees them opened (inotify). */

#include <stdint.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <sys/inotify.h>
#include <sys/resource.h>
#include <sys/stat.h>
#include <sys/syscall.h>
#include <time.h>
#include <unistd.h>

#include "lv2_locate.h"
#include "test_util.h"

#define URI "urn:example:plugins#gain"

/* the allocator: malloc of exactly `g_fail_size` bytes fails once, armed by the test right before the one call whose
 * allocation it means to fail, so no allocation a libc call of its own makes can be mistaken for it */
static size_t g_fail_size;
static int g_failed;
extern void *__libc_malloc(size_t);
void *malloc(size_t n)
{
    if (g_fail_size && n == g_fail_size)
    {
        g_fail_size = 0;
        g_failed++;
        return NULL;
    }
    return __libc_malloc(n);
}

/* the reader's copies of a path through the allocator above: the libc's own need not ask it */
char *strdup(const char *text)
{
    const size_t size = strlen(text) + 1;
    char *copy = malloc(size);

    return copy ? memcpy(copy, text, size) : NULL;
}

/* the clock the reader judges a file's age by, set by the test (0: the time it is), so no test waits for a file to grow
 * old or races one that must be new */
static time_t g_now_s;
int clock_gettime(clockid_t id, struct timespec *t)
{
    const long ret = syscall(SYS_clock_gettime, id, t);

    if (ret == 0 && id == CLOCK_REALTIME_COARSE && g_now_s)
        t->tv_sec = g_now_s;
    return (int)ret;
}

/* each way a manifest names the URI or does not: asked of the text here, of a bundle that is kept in kept_names() */
static const struct { const char *text; int want; const char *what; } g_names[] =
{
    { "<" URI "> a lv2:Plugin .", 1, "the URI whole" },
    { "@prefix ex: <urn:example:plugins#> .\nex:gain a lv2:Plugin .", 1, "a prefixed name of a declared prefix" },
    { "PREFIX ex: <urn:example:plugins#>\nex:gain a lv2:Plugin .", 1, "a SPARQL PREFIX" },
    { "@prefix : <urn:example:plugins#> .\n:gain a lv2:Plugin .", 1, "the empty prefix" },
    { "@prefix ex: <urn:example:plugins#> .\nex:gain2 a lv2:Plugin .", 0, "a longer local name is another plugin" },
    { "@prefix ex: <urn:example:plugins#> .\nxex:gain a lv2:Plugin .", 0, "a longer prefix is another prefix" },
    { "@prefix ex: <urn:example:other#> .\nex:gain a lv2:Plugin .", 0, "the local name under another namespace" },
    { "<urn:example:plugins#gain2> a lv2:Plugin .", 0, "a URI the given one is a prefix of" },
    { "@prefix ex: <urn:example:plugins#> .\nex:gain.", 1, "a prefixed name that ends its statement" },
    { "@base <urn:example:plugins> .\n<#gain> a lv2:Plugin .", 0, "a relative IRI against @base: not read" },
    { "", 0, "an empty manifest" },
};
#define NAMES (sizeof(g_names) / sizeof(g_names[0]))

static void names(void)
{
    size_t i;

    for (i = 0; i < NAMES; i++)
        CHECK(lv2_locate_manifest_names(g_names[i].text, URI) == g_names[i].want, "manifest: %s -> %d", g_names[i].what, g_names[i].want);
    CHECK(lv2_locate_manifest_names("<urn:a:b>", "") == 0, "manifest: an empty URI is named by nothing");
}

/* A manifest that declares the URI's namespace again and again: each declaration read the whole text for its name, so
 * one of the largest size read (4 MiB) cost its size squared, a stall of every lookup on its path. The work is counted
 * in readings of the whole text, never timed: a reader that reads once per declaration reads this one n times. */
static void many_prefixes(void)
{
    static const char line[] = "@prefix a: <urn:example:plugins#> .\n";
    const size_t len = sizeof(line) - 1, n = 1024;
    char *text = malloc(n * len + 1);
    size_t i, readings = 0, compared = 0;
    int got;

    if (!text)
    {
        CHECK(0, "manifest: memory for a manifest of %zu declarations", n);
        return;
    }
    for (i = 0; i < n; i++)
        memcpy(text + i * len, line, len);
    text[n * len] = '\0';
    got = lv2_locate_manifest_readings(text, URI, &readings, &compared);
    CHECK(got == 1 && readings <= LV2_LOCATE_PREFIXES_MAX,
          "manifest: %zu declarations of the URI's namespace and no name: a candidate, read %zu times (at most %d)", n,
          readings, LV2_LOCATE_PREFIXES_MAX);
    text[LV2_LOCATE_PREFIXES_MAX * len] = '\0';
    readings = compared = 0;
    got = lv2_locate_manifest_readings(text, URI, &readings, &compared);
    CHECK(got == 0 && readings == LV2_LOCATE_PREFIXES_MAX,
          "manifest: %d declarations of the URI's namespace and no name: read whole for each (%zu times), not a candidate",
          LV2_LOCATE_PREFIXES_MAX, readings);
    free(text);
}

/* `n` copies of `s` at text + *len, and the NUL after them; nothing when the memory for the text was not had */
static void put(char *text, size_t *len, const char *s, size_t n)
{
    const size_t k = strlen(s);

    if (!text)
        return;
    for (; n > 0; n--, *len += k)
        memcpy(text + *len, s, k);
    text[*len] = '\0';
}

/* One lookup of `uri` in `text`, which it frees: no candidate, read `want` times, and at most twice the text's length
 * compared, and some when `some`. The work is counted in the bytes compared, never timed. */
static void counted(const char *what, char *text, const char *uri, size_t want, int some)
{
    size_t readings = 0, compared = 0, len;

    if (!text)
    {
        CHECK(0, "manifest: memory for %s", what);
        return;
    }
    len = strlen(text);
    CHECK(lv2_locate_manifest_readings(text, uri, &readings, &compared) == 0 && readings == want
              && (!some || compared > 0) && compared <= 2 * len,
          "manifest: %s: read %zu times, %zu bytes compared of %zu", what, readings, compared, len);
    free(text);
}

/* A manifest that declares a long prefix for the URI's namespace, then its letters again and the local name after each
 * of many ':': one reading compared up to the whole prefix against the text at each of them, so the reading cost the
 * prefix's length for each. */
static void long_prefix(void)
{
    static const char decl[] = ": <urn:example:plugins#> .\n", name[] = ":gain";
    const size_t p = 4096, n = 1024;
    char *text = malloc(sizeof("@prefix ") + sizeof(decl) + 2 * p + n * (sizeof(name) - 1));
    size_t len = 0;

    put(text, &len, "@prefix ", 1);
    put(text, &len, "a", p);
    put(text, &len, decl, 1);
    put(text, &len, "a", p - 1);
    put(text, &len, name, n);
    counted("a long prefix and prefixed names that are not it", text, URI, 1, 1);
}

/* A URI whose local name repeats `unit`, and a manifest of it after the declaration of its namespace, then the name
 * once under another prefix: the local name was looked for again one byte after each place it was found, so one reading
 * compared the local name's length at each. Each ":a:a..." found is turned down, and so is each after it in the run;
 * each ":::..." is a name. */
static void repeated_local(const char *unit)
{
    enum { LOCAL = 64, N = 16384 };
    static const char ns[] = "urn:example:plugins#", decl[] = "@prefix ex: <urn:example:plugins#> .\n";
    static const char other[] = "\nzx:";
    const size_t k = strlen(unit);
    char uri[sizeof(ns) + LOCAL], what[64], *text = malloc(sizeof(decl) + N + sizeof(other) + LOCAL);
    size_t ulen = sizeof(ns) - 1, len = 0;

    memcpy(uri, ns, ulen);
    put(uri, &ulen, unit, LOCAL / k);
    put(text, &len, decl, 1);
    put(text, &len, unit, N / k);
    put(text, &len, other, 1);
    put(text, &len, unit, LOCAL / k);
    snprintf(what, sizeof(what), "a local name of \"%s\" again and again, and a run of it", unit);
    counted(what, text, uri, 1, 1);
}

/* The URI's namespace declared LV2_LOCATE_PREFIXES_MAX times, then ':' to the end: no ':' is followed by the local
 * name, so there is no name to compare, and the reader before compared none. A reader that compares at every ':' of
 * each reading compares the text's length once per declaration. */
static void colon_run(void)
{
    static const char line[] = "@prefix p: <urn:example:plugins#> .\n";
    const size_t n = 65536;
    char *text = malloc(LV2_LOCATE_PREFIXES_MAX * (sizeof(line) - 1) + n + 1);
    size_t len = 0;

    put(text, &len, line, LV2_LOCATE_PREFIXES_MAX);
    put(text, &len, ":", n);
    counted("the URI's namespace declared as often as a manifest is read for, then ':' alone", text, URI,
            LV2_LOCATE_PREFIXES_MAX, 0);
}

/* A URI whose local name is long, "a:" again and again and then "b", and a manifest that declares its namespace and
 * holds the name once, not after a ':': the work is linear in the local name too. A reader that compares the local
 * name with itself at each of its ':' compares about a quarter of its length squared. */
static void long_local(void)
{
    enum { LOCAL = 65536 };
    static const char ns[] = "urn:example:plugins#", decl[] = "@prefix ex: <urn:example:plugins#> .\n ";
    static char uri[sizeof(ns) + LOCAL];
    char *text = malloc(sizeof(decl) + LOCAL);
    size_t ulen = sizeof(ns) - 1, len = 0;

    memcpy(uri, ns, ulen);
    put(uri, &ulen, "a:", LOCAL / 2 - 1);
    put(uri, &ulen, "ab", 1);
    put(text, &len, decl, 1);
    put(text, &len, uri + sizeof(ns) - 1, 1);
    counted("a long local name that repeats \"a:\", held once", text, uri, 1, 1);
}

static void bundle(const char *dir, const char *name, const char *manifest)
{
    char path[4096];
    FILE *f;

    snprintf(path, sizeof(path), "%s/%s", dir, name);
    mkdir(path, 0755);
    if (!manifest)
        return;
    snprintf(path, sizeof(path), "%s/%s/manifest.ttl", dir, name);
    f = fopen(path, "w");
    fputs(manifest, f);
    fclose(f);
}

struct seen
{
    char list[2048];
    int stop_at;
    int calls;
};

static int collect(const char *found, void *ctx)
{
    struct seen *s = ctx;
    const char *base = strrchr(found, '/');

    s->calls++;
    strncat(s->list, base ? base + 1 : found, sizeof(s->list) - strlen(s->list) - 2);
    strcat(s->list, " ");
    return s->calls == s->stop_at ? 7 : 0;
}

/* one look at the path and one question about it, as a scan asks */
static int located(const char *path, const char *uri, struct seen *s)
{
    const int ret = lv2_locate_look(path);

    return ret == 0 ? lv2_locate(uri, collect, s) : ret;
}

static void walk(void)
{
    char root[] = "/tmp/lv2-locate-test.XXXXXX";
    char one[600], two[600], home[600], path[2048], file[700];
    struct seen s;
    FILE *f;
    int ret;

    if (!mkdtemp(root))
    {
        CHECK(0, "walk: a temporary directory");
        return;
    }
    snprintf(one, sizeof(one), "%s/one", root);
    snprintf(two, sizeof(two), "%s/two", root);
    snprintf(home, sizeof(home), "%s/home", root);
    mkdir(one, 0755);
    mkdir(two, 0755);
    mkdir(home, 0755);
    snprintf(path, sizeof(path), "%s/.lv2", home);
    mkdir(path, 0755);
    bundle(one, "c.lv2", "<" URI "> a lv2:Plugin .");
    bundle(one, "a.lv2", "<urn:example:plugins#other> a lv2:Plugin .");
    bundle(one, "b.lv2", "@prefix ex: <urn:example:plugins#> .\nex:gain a lv2:Plugin .");
    bundle(one, "empty.lv2", NULL);
    bundle(one, ".hidden.lv2", "<" URI "> a lv2:Plugin .");
    snprintf(file, sizeof(file), "%s/plain-file", one);
    f = fopen(file, "w");
    fputs("<" URI ">", f);
    fclose(f);
    bundle(two, "d.lv2", "<" URI "> a lv2:Plugin .");
    bundle(path, "e.lv2", "<" URI "> a lv2:Plugin .");

    memset(&s, 0, sizeof(s));
    snprintf(path, sizeof(path), "%s:%s/:relative/dir", one, two);
    ret = located(path, URI, &s);
    CHECK(ret == 0 && strcmp(s.list, "b.lv2 c.lv2 d.lv2 ") == 0,
          "walk: the candidates in path and name order, none hidden, empty or plain, a relative directory skipped (%s)", s.list);

    memset(&s, 0, sizeof(s));
    s.stop_at = 2;
    ret = located(path, URI, &s);
    CHECK(ret == 7 && strcmp(s.list, "b.lv2 c.lv2 ") == 0, "walk: a callback that takes a bundle ends the walk, its return returned (%d, %s)", ret, s.list);

    memset(&s, 0, sizeof(s));
    setenv("HOME", home, 1);
    snprintf(path, sizeof(path), "~/.lv2:%s", two);
    ret = located(path, URI, &s);
    CHECK(ret == 0 && strcmp(s.list, "e.lv2 d.lv2 ") == 0, "walk: ~/ is the home directory (%s)", s.list);

    memset(&s, 0, sizeof(s));
    setenv("LV2_PATH", two, 1);
    ret = located(NULL, URI, &s);
    CHECK(ret == 0 && strcmp(s.list, "d.lv2 ") == 0, "walk: no path given is LV2_PATH (%s)", s.list);

    /* no path, no LV2_PATH: the declared default list (plugin-hostd-protocol's domain search-paths) starts at ~/.lv2; the
     * test's HOME holds e.lv2 there and the machine's own system folders hold no such plugin (CSD-02) */
    memset(&s, 0, sizeof(s));
    unsetenv("LV2_PATH");
    ret = located(NULL, URI, &s);
    CHECK(ret == 0 && strstr(s.list, "e.lv2 ") != NULL, "walk: no path, no LV2_PATH is the declared default list, ~/.lv2 in it (%s)", s.list);

    memset(&s, 0, sizeof(s));
    ret = located(path, "urn:example:plugins#none", &s);
    CHECK(ret == 0 && s.calls == 0, "walk: a URI no manifest names reaches no callback");

    snprintf(path, sizeof(path), "rm -rf '%s'", root);
    if (system(path) != 0)
        fprintf(stderr, "could not remove %s\n", root);
}

/* lv2_locate_manifest_names's one allocation (src/lv2_locate.c's "whole") failing, as when memory is out, is a read
 * failure, not the answer that the manifest does not name the URI: before the fix, it returned 0, the same it gives
 * a manifest that truly does not name the URI, which turned an out-of-memory into a wrong negative answer. */
static void alloc_fail_names(void)
{
    const size_t uri_len = strlen(URI);
    int got;

    g_failed = 0;
    g_fail_size = uri_len + 3;
    got = lv2_locate_manifest_names("<" URI "> a lv2:Plugin .", URI);
    CHECK(g_failed == 1, "alloc fail: the allocation armed for was the one that failed");
    CHECK(got == LV2_LOCATE_READ_FAILED,
          "alloc fail: the manifest's allocation failing answers LV2_LOCATE_READ_FAILED, not 0 or 1 (got %d)", got);
    g_fail_size = 0;
}

/* The same allocation failing inside a walk (src/lv2_locate.c's ask): the walk must answer LV2_LOCATE_READ_FAILED
 * too, and never call back with the bundle whose manifest could not be read, which would be the answer that it does
 * not hold the URI. */
static void alloc_fail_walk(void)
{
    char root[] = "/tmp/lv2-locate-alloc-fail.XXXXXX";
    struct seen s;
    int ret;

    if (!mkdtemp(root))
    {
        CHECK(0, "alloc fail: a temporary directory");
        return;
    }
    bundle(root, "a.lv2", "<" URI "> a lv2:Plugin .");

    memset(&s, 0, sizeof(s));
    g_failed = 0;
    g_fail_size = strlen(URI) + 3;
    ret = located(root, URI, &s);
    CHECK(g_failed == 1, "alloc fail: walk: the allocation armed for was the one that failed");
    CHECK(ret == LV2_LOCATE_READ_FAILED && s.calls == 0,
          "alloc fail: walk: a manifest's allocation failing answers LV2_LOCATE_READ_FAILED and calls back for no "
          "bundle, not the answer that none holds the URI (got %d, %d calls)", ret, s.calls);
    g_fail_size = 0;

    {
        char cmd[64];

        snprintf(cmd, sizeof(cmd), "rm -rf '%s'", root);
        if (system(cmd) != 0)
            fprintf(stderr, "could not remove %s\n", root);
    }
}

/* the bundles of the tests below: each is a directory of `store`, watched, and a link of `path` to it */
struct shelf
{
    char root[40], store[64], path[80];
    int watch;
};

#define PLUGIN(name)  "<urn:example:plugins#" name "> a lv2:Plugin ; lv2:binary <p.so> ."
#define PRESET(name)  "<urn:example:presets#" name "> a pset:Preset ; lv2:appliesTo <" URI "> ."

/* PRE: none. POST: 0 with two empty directories, or -1 */
static int shelf_make(struct shelf *shelf)
{
    strcpy(shelf->root, "/tmp/lv2-locate-kept.XXXXXX");
    shelf->watch = inotify_init1(IN_NONBLOCK | IN_CLOEXEC);
    if (shelf->watch < 0 || !mkdtemp(shelf->root))
        return -1;
    snprintf(shelf->store, sizeof(shelf->store), "%s/store", shelf->root);
    snprintf(shelf->path, sizeof(shelf->path), "%s/a-folder-on-the-LV2-path", shelf->root);
    return mkdir(shelf->store, 0755) != 0 || mkdir(shelf->path, 0755) != 0 ? -1 : 0;
}

/* the time the reader sees, an hour from now: every file of the test has settled */
static void later(void)
{
    g_now_s = time(NULL) + 3600;
}

/* a bundle in the store, its files watched, not on the path yet */
static void shelf_store(struct shelf *shelf, const char *name, const char *manifest)
{
    char dir[160];

    bundle(shelf->store, name, manifest);
    snprintf(dir, sizeof(dir), "%s/%s", shelf->store, name);
    CHECK(inotify_add_watch(shelf->watch, dir, IN_OPEN) >= 0, "kept: %s is in the store", name);
}

/* a bundle installed: in the store and on the path */
static void shelf_put(struct shelf *shelf, const char *name, const char *manifest)
{
    char dir[160], at[160];

    shelf_store(shelf, name, manifest);
    snprintf(dir, sizeof(dir), "%s/%s", shelf->store, name);
    snprintf(at, sizeof(at), "%s/%s", shelf->path, name);
    CHECK(symlink(dir, at) == 0, "kept: %s is on the path", name);
}

/* the bundles of the path taken off it and `names` put on it, as plugin-hostd remakes the folder of a shared worker */
static void shelf_relink(struct shelf *shelf, const char *const *names)
{
    char dir[160], at[160], cmd[120];

    snprintf(cmd, sizeof(cmd), "rm -f '%s'/*", shelf->path);
    CHECK(system(cmd) == 0, "kept: the folder on the path is emptied");
    for (; *names; names++)
    {
        snprintf(dir, sizeof(dir), "%s/%s", shelf->store, *names);
        snprintf(at, sizeof(at), "%s/%s", shelf->path, *names);
        CHECK(symlink(dir, at) == 0, "kept: %s is on the path", *names);
    }
}

/* the manifests opened since the last call */
static int shelf_opened(struct shelf *shelf)
{
    char buf[16384] __attribute__((aligned(__alignof__(struct inotify_event))));
    ssize_t got;
    int n = 0;

    while ((got = read(shelf->watch, buf, sizeof(buf))) > 0)
    {
        const char *at;

        for (at = buf; at < buf + got; at += sizeof(struct inotify_event) + ((const struct inotify_event *)(const void *)at)->len)
        {
            const struct inotify_event *e = (const struct inotify_event *)(const void *)at;

            n += e->len && strcmp(e->name, "manifest.ttl") == 0;
        }
    }
    return n;
}

static void shelf_drop(struct shelf *shelf)
{
    char cmd[80];

    snprintf(cmd, sizeof(cmd), "rm -rf '%s'", shelf->root);
    if (system(cmd) != 0)
        fprintf(stderr, "could not remove %s\n", shelf->root);
    close(shelf->watch);
}

/* a look and a question, against the bundles that answer it and the manifests it had to open */
static void asked(struct shelf *shelf, const char *uri, const char *want, int opens, const char *what)
{
    struct seen s;
    int ret, n;

    memset(&s, 0, sizeof(s));
    shelf_opened(shelf);        // a link or a rewrite of the test's own
    ret = located(shelf->path, uri, &s);
    n = shelf_opened(shelf);
    CHECK(ret == 0 && strcmp(s.list, want) == 0 && n == opens,
          "kept: %s: \"%s\", manifests opened %d (got %d, \"%s\", %d)", what, want, opens, ret, s.list, n);
}

/* `name` written again with a text of the same length, until its time tells the two apart */
static void rewritten(struct shelf *shelf, const char *name, const char *manifest)
{
    char file[200];
    struct stat before, after;
    int tries = 0;

    snprintf(file, sizeof(file), "%s/%s/manifest.ttl", shelf->store, name);
    memset(&before, 0, sizeof(before));
    memset(&after, 0, sizeof(after));
    CHECK(stat(file, &before) == 0, "kept: %s has a manifest", name);
    do
    {
        usleep(1000);
        bundle(shelf->store, name, manifest);
        CHECK(stat(file, &after) == 0 && after.st_size == before.st_size, "kept: %s is written again, no byte longer", name);
    }
    while (after.st_ctim.tv_sec == before.st_ctim.tv_sec && after.st_ctim.tv_nsec == before.st_ctim.tv_nsec && ++tries < 1000);
}

/* A host adds plugin after plugin from one path: what a manifest said is not read again while its file is the same, and
 * whatever changed on the path is found at the next look, with no restart. */
static void kept(void)
{
    static const char *const three[] = { "a.lv2", "b.lv2", "c.lv2", NULL };
    static const char *const four[] = { "a.lv2", "b.lv2", "c.lv2", "d.lv2", NULL };
    static const char *const five[] = { "a.lv2", "b.lv2", "c.lv2", "d.lv2", "e.lv2", NULL };
    const char *const gain = PLUGIN("gain"), *const echo = PLUGIN("echo");
    struct shelf shelf;
    struct seen s;
    int ret, n;

    if (shelf_make(&shelf) != 0)
    {
        CHECK(0, "kept: a temporary directory");
        return;
    }
    later();
    shelf_put(&shelf, "a.lv2", echo);
    shelf_put(&shelf, "b.lv2", gain);
    shelf_put(&shelf, "c.lv2", PRESET("loud"));
    asked(&shelf, URI, "b.lv2 c.lv2 ", 3, "the first question reads each manifest once");
    memset(&s, 0, sizeof(s));
    ret = lv2_locate_data(URI, collect, &s);
    n = shelf_opened(&shelf);
    CHECK(ret == 0 && strcmp(s.list, "c.lv2 ") == 0 && n == 0,
          "kept: the bundles with data of the plugin are told from the same reading (got %d, \"%s\", %d opened)", ret, s.list, n);
    asked(&shelf, URI, "b.lv2 c.lv2 ", 0, "the second look opens none");
    asked(&shelf, "urn:example:plugins#echo", "a.lv2 ", 0, "nor does a question for another plugin");
    asked(&shelf, "urn:example:plugins#none", "", 0, "nor one for a plugin no bundle holds");

    shelf_store(&shelf, "d.lv2", PRESET("soft"));
    shelf_store(&shelf, "e.lv2", gain);
    shelf_put(&shelf, "f.lv2", PLUGIN("late"));
    asked(&shelf, "urn:example:plugins#late", "f.lv2 ", 1, "a bundle installed since is found, and it alone is read");
    rewritten(&shelf, "b.lv2", echo);
    asked(&shelf, URI, "c.lv2 ", 1, "a manifest changed in place to one of the same length is read again");
    asked(&shelf, "urn:example:plugins#echo", "a.lv2 b.lv2 ", 0, "and says what it holds now");
    rewritten(&shelf, "b.lv2", gain);

    shelf_relink(&shelf, three);
    asked(&shelf, "urn:example:plugins#late", "", 1, "a bundle taken off the path is gone");
    // the links removed and made again with one more, twice, with no pause: the folder itself may not tell the two apart
    shelf_relink(&shelf, four);
    asked(&shelf, URI, "b.lv2 c.lv2 d.lv2 ", 1, "every link made again and one more: only the new one's manifest is read");
    shelf_relink(&shelf, five);
    asked(&shelf, URI, "b.lv2 c.lv2 d.lv2 e.lv2 ", 1, "and at once again: the newest is found");
    shelf_relink(&shelf, five);
    asked(&shelf, URI, "b.lv2 c.lv2 d.lv2 e.lv2 ", 0, "the same links made again cost no reading");
    shelf_drop(&shelf);
    g_now_s = 0;
}

/* A file written just now may change once more with its size and its time the same: it is read again until it has settled. */
static void kept_fresh(void)
{
    struct shelf shelf;
    struct stat st;
    char file[200];

    memset(&st, 0, sizeof(st));
    if (shelf_make(&shelf) != 0)
    {
        CHECK(0, "kept: a temporary directory");
        return;
    }
    shelf_put(&shelf, "a.lv2", PLUGIN("gain"));
    snprintf(file, sizeof(file), "%s/a.lv2/manifest.ttl", shelf.store);
    CHECK(stat(file, &st) == 0, "kept: the time it was written");
    g_now_s = st.st_ctim.tv_sec + 1;
    asked(&shelf, URI, "a.lv2 ", 1, "a file written just now is read");
    asked(&shelf, URI, "a.lv2 ", 1, "and at the next look again");
    g_now_s = st.st_ctim.tv_sec + 60;
    asked(&shelf, URI, "a.lv2 ", 1, "once more when it has settled");
    asked(&shelf, URI, "a.lv2 ", 0, "and then it is kept");
    rewritten(&shelf, "a.lv2", PLUGIN("gain"));
    g_now_s = st.st_ctim.tv_sec - 3600;
    asked(&shelf, URI, "a.lv2 ", 1, "with the clock set back the file is of a time to come");
    asked(&shelf, URI, "a.lv2 ", 0, "which a later change does not have: it is kept");
    shelf_drop(&shelf);
    g_now_s = 0;
}

/* A manifest that is kept answers as its text does (g_names), at the first look and at the second. */
static void kept_names(void)
{
    struct shelf shelf;
    char name[32], want[256] = "";
    int opens = 0;
    size_t i;

    if (shelf_make(&shelf) != 0)
    {
        CHECK(0, "kept: a temporary directory");
        return;
    }
    later();
    for (i = 0; i < NAMES; i++)
    {
        snprintf(name, sizeof(name), "n%02u.lv2", (unsigned)i);
        shelf_put(&shelf, name, g_names[i].text);
        opens += g_names[i].text[0] != '\0';
        if (g_names[i].want)
        {
            strcat(want, name);
            strcat(want, " ");
        }
    }
    asked(&shelf, URI, want, opens, "each spelling of the URI, a bundle each");
    asked(&shelf, URI, want, 0, "each spelling again, from what was kept");
    shelf_drop(&shelf);
    g_now_s = 0;
}

/* What could not be read is not kept as an answer: it is read at the next question or look. */
static void kept_failures(void)
{
    const char *const gain = PLUGIN("gain");
    struct rlimit files, none;
    struct shelf shelf;
    struct seen s;
    char at[160];
    int ret;

    if (shelf_make(&shelf) != 0 || getrlimit(RLIMIT_NOFILE, &files) != 0)
    {
        CHECK(0, "kept: a temporary directory");
        return;
    }
    later();
    shelf_put(&shelf, "a.lv2", gain);

    memset(&s, 0, sizeof(s));
    CHECK(lv2_locate_look(shelf.path) == 0, "kept: a look");
    none = files;
    none.rlim_cur = 0;
    CHECK(setrlimit(RLIMIT_NOFILE, &none) == 0, "kept: no file can be opened");
    ret = lv2_locate(URI, collect, &s);
    CHECK(setrlimit(RLIMIT_NOFILE, &files) == 0, "kept: files can be opened again");
    CHECK(ret == 0 && s.calls == 0, "kept: a manifest that cannot be opened names nothing (got %d, %d calls)", ret, s.calls);
    asked(&shelf, URI, "a.lv2 ", 1, "it is tried again at the next look");

    shelf_put(&shelf, "b.lv2", gain);
    memset(&s, 0, sizeof(s));
    CHECK(lv2_locate_look(shelf.path) == 0, "kept: a look with one bundle more");
    g_failed = 0;
    g_fail_size = strlen(gain) + 1;
    ret = lv2_locate(URI, collect, &s);
    CHECK(g_failed == 1 && ret == LV2_LOCATE_READ_FAILED && strcmp(s.list, "a.lv2 ") == 0,
          "kept: no memory for a manifest ends the question as a read failure (got %d, \"%s\")", ret, s.list);
    memset(&s, 0, sizeof(s));
    ret = lv2_locate(URI, collect, &s);
    CHECK(ret == 0 && strcmp(s.list, "a.lv2 b.lv2 ") == 0, "kept: and the next question reads it (got %d, \"%s\")", ret, s.list);

    snprintf(at, sizeof(at), "%s/b.lv2", shelf.path);
    CHECK(unlink(at) == 0, "kept: a bundle leaves the path");
    g_failed = 0;
    g_fail_size = strlen(at) + 1;
    ret = lv2_locate_look(shelf.path);
    CHECK(g_failed == 1 && ret == LV2_LOCATE_READ_FAILED, "kept: no memory for a look is a read failure (got %d)", ret);
    memset(&s, 0, sizeof(s));
    ret = lv2_locate(URI, collect, &s);
    CHECK(ret == 0 && strcmp(s.list, "a.lv2 b.lv2 ") == 0, "kept: and the look before still answers (got %d, \"%s\")", ret, s.list);
    asked(&shelf, URI, "a.lv2 ", 0, "the next look sees the path as it is");
    g_fail_size = 0;
    shelf_drop(&shelf);
    g_now_s = 0;
}

int main(void)
{
    names();
    many_prefixes();
    long_prefix();
    repeated_local(":a");
    repeated_local(":");
    colon_run();
    long_local();
    walk();
    alloc_fail_names();
    alloc_fail_walk();
    kept();
    kept_fresh();
    kept_names();
    kept_failures();
    if (g_failures)
    {
        printf("lv2 locate test FAILED (%d)\n", g_failures);
        return 1;
    }
    printf("lv2 locate test ok\n");
    return 0;
}
