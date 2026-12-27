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

#include <ctype.h>
#include <dirent.h>
#include <errno.h>
#include <limits.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <strings.h>
#include <sys/stat.h>
#include <time.h>

#include <omx-contract/check.h>
#include <plugin-hostd-protocol/search_paths.h>

#include "lv2_locate.h"

// a manifest longer than this is not read: a manifest lists plugins, it does not describe them
#define MANIFEST_MAX_BYTES      (4u * 1024u * 1024u)

// how far a file's last change must lie from the moment it is read for its text to be kept: a file system tells the time
// of a change in steps, the longest two seconds (FAT), and a second change inside a step leaves the file's time as it was
#define SETTLED_S               2

/* one "@prefix name: <ns>" or "PREFIX name: <ns>" of a manifest, in its text */
struct declaration
{
    const char *name, *ns;
    size_t name_len, ns_len;
};

enum manifest_state
{
    MANIFEST_UNREAD,            // on the path, and not asked for a URI yet
    MANIFEST_NONE,              // not to be had: gone since the look, or not ours to open
    MANIFEST_READ,              // read, for the questions about this look
    MANIFEST_KEPT               // read, and kept for as long as the file stays the one that was read
};

/** A manifest and which file it was read from: its device, its number there, its size and the time of its last change.
 * @invariant `text-of-a-read`: a manifest has a text when it was read or is kept, and none otherwise */
struct manifest
{
    dev_t dev;
    ino_t ino;
    off_t size;
    struct timespec changed;
    enum manifest_state state;
    char *text;                 // the whole file, NUL-ended
    struct declaration *declared;
    size_t n_declared;
    int data;                   // the word "binary" is nowhere in the text
    size_t users;               // the bundles, of one look or of two while the next is taken, that have this file
};

/* A bundle on the path */
struct place
{
    char *bundle;
    struct manifest *manifest;
};

/** What one look at the path found: each bundle that has a manifest to read, in the order of the path.
 * @invariant `places-in-room`: there is room for every place */
struct look
{
    struct place *of;
    size_t n, room;
    int asking;                 // a question is under way: its places stay
};

/* The last look. A host adds a plugin many times and its path changes once a month: each manifest that is kept is read
 * once, and a look at the path costs its folders' names and each file's times. */
static struct look g_look;

/* a character a prefixed name may continue with: what keeps "p:gain" from matching inside "p:gain2" or "xp:gain" */
static int name_char(char c)
{
    return isalnum((unsigned char)c) || c == '_' || c == '-' || c == ':' || c == '%' || c == '\\' || (unsigned char)c >= 0x80;
}

/* `local` as a prefixed name may spell it unescaped: letters, digits, '_', '-', '.' (not last) and ':' */
static int plain_local(const char *local)
{
    size_t i, n = strlen(local);

    if (n == 0 || local[n - 1] == '.')
        return 0;
    for (i = 0; i < n; i++)
        if (!isalnum((unsigned char)local[i]) && local[i] != '_' && local[i] != '-' && local[i] != '.' && local[i] != ':')
            return 0;
    return 1;
}

/* whether `text`, which holds a declaration, holds the prefixed name `prefix`:`local` as a whole token, adding to
 * *compared the bytes of each local name it finds, of each prefix it compares and of each repeat it reads */
static int has_prefixed(const char *text, const char *prefix, size_t prefix_len, const char *local, size_t *compared)
{
    const size_t local_len = strlen(local);
    const char *at = strstr(text + 1, local), *end = text, *next, *p, *start;
    size_t n = 0;

    while (at)
    {
        if (at[-1] != ':')
        {
            n += local_len;
            next = strstr(at + 1, local);
            // the next local name overlaps this one and is not taken either: the text repeats with their distance as
            // period, so every local name in the repeat follows what the next one follows, not a ':', and one that
            // crosses its end has a byte of the repeat, a name character or '.', before its prefix
            if (next && next - at < (ptrdiff_t)local_len && next[-1] != ':')
            {
                for (p = next + local_len; *p == p[at - next]; p++)
                    ;
                n += (size_t)(p - next);
                next = strstr(p, local);
            }
            at = next;
            continue;
        }
        n += 1 + local_len;
        // a name whose prefix starts before `end` has the last name's ':' in its prefix, which holds none, or one of
        // its bytes, a name character or '.', before it
        if (at - end > (ptrdiff_t)prefix_len)
        {
            start = at - 1 - prefix_len;
            n += prefix_len;
            if (strncmp(start, prefix, prefix_len) == 0 && !(start > text && (name_char(start[-1]) || start[-1] == '.'))
                && !name_char(at[local_len]))
                break;
        }
        end = at += local_len;
        at = strstr(at, local);
    }
    *compared += n;
    return at != NULL;
}

/** The next declaration of a namespace in `text`: "@prefix p: <ns>" (Turtle) or "PREFIX p: <ns>" (SPARQL).
 * PRE: `*at` is in `text`, at its start or where the last declaration left it.
 * POST: 1 with the declaration in `d` and `*at` after its namespace, or 0 when there is none after `*at`. */
static int next_declaration(const char *text, const char **at, struct declaration *d)
{
    const char *p, *s;

    OMXC_PRE(*at >= text);
    for (s = *at; *s; s++)
    {
        if (*s == '@' && strncmp(s + 1, "prefix", 6) == 0)
            p = s + 7;
        else if (strncasecmp(s, "PREFIX", 6) == 0 && (s == text || isspace((unsigned char)s[-1])))
            p = s + 6;
        else
            continue;
        if (!isspace((unsigned char)*p))
            continue;
        while (isspace((unsigned char)*p))
            p++;
        d->name = p;
        while (*p && *p != ':' && !isspace((unsigned char)*p))
            p++;
        if (*p != ':')
            continue;
        d->name_len = (size_t)(p - d->name);
        p++;
        while (isspace((unsigned char)*p))
            p++;
        if (*p != '<')
            continue;
        d->ns = p + 1;
        p = strchr(d->ns, '>');
        if (!p)
            break;
        d->ns_len = (size_t)(p - d->ns);
        *at = p + 1;
        OMXC_POST(d->ns + d->ns_len < *at);
        return 1;
    }
    return 0;
}

/** What a manifest's text says of `uri` by one of its declarations, the `*seen`th of a namespace the URI starts with.
 * PRE: `d` is a declaration of `text`.
 * POST: 1 when the manifest is a candidate: it holds the URI's name under this declaration, or it has made more than
 * LV2_LOCATE_PREFIXES_MAX such declarations and is one unread; else 0. */
static int declares(const char *text, const struct declaration *d, const char *uri, size_t uri_len, size_t *seen,
                    size_t *compared)
{
    OMXC_PRE(d->name > text && d->ns > d->name);
    if (d->ns_len >= uri_len || strncmp(uri, d->ns, d->ns_len) != 0 || !plain_local(uri + d->ns_len))
        return 0;
    // each such declaration reads the whole text for its name: past the most a manifest is read for, it is a candidate
    // unread, so no manifest costs more than LV2_LOCATE_PREFIXES_MAX readings of it
    if (*seen == LV2_LOCATE_PREFIXES_MAX)
        return 1;
    ++*seen;
    OMXC_POST(*seen <= LV2_LOCATE_PREFIXES_MAX);
    return has_prefixed(text, d->name, d->name_len, uri + d->ns_len, compared);
}

/** The URI as a manifest writes it whole, "<uri>", to be freed.
 * PRE: `uri_len` is the URI's length.
 * POST: a text that ends with the '>', or NULL when there is no memory for it. */
static char *whole_name(const char *uri, size_t uri_len)
{
    char *whole;

    OMXC_PRE(uri[uri_len] == '\0');
    whole = malloc(uri_len + 3);
    if (whole)
        snprintf(whole, uri_len + 3, "<%s>", uri);
    OMXC_POST(!whole || whole[uri_len + 1] == '>');
    return whole;
}

int lv2_locate_manifest_names(const char *text, const char *uri)
{
    size_t readings = 0, compared = 0;

    return lv2_locate_manifest_readings(text, uri, &readings, &compared);
}

/** PRE: `text` and `uri` are NUL-ended.
 * POST: 1, 0 or LV2_LOCATE_READ_FAILED; at most LV2_LOCATE_PREFIXES_MAX added to `*readings`. */
int lv2_locate_manifest_readings(const char *text, const char *uri, size_t *readings, size_t *compared)
{
    const size_t uri_len = strlen(uri);
    const char *at = text;
    struct declaration d;
    size_t seen = 0;
    char *whole;
    int found;

    OMXC_PRE(text && readings && compared);
    if (uri_len == 0)
        return 0;
    whole = whole_name(uri, uri_len);
    if (!whole)
        return LV2_LOCATE_READ_FAILED;
    found = strstr(text, whole) != NULL;
    free(whole);
    while (!found && next_declaration(text, &at, &d))
        found = declares(text, &d, uri, uri_len, &seen, compared);
    *readings += seen;
    OMXC_POST(seen <= LV2_LOCATE_PREFIXES_MAX);
    return found;
}

/** A manifest as every function here leaves it.
 * PRE: none.
 * POST: none. */
static void manifest_check(const struct manifest *m)
{
    OMXC_INVARIANT((m->text != NULL) == (m->state == MANIFEST_READ || m->state == MANIFEST_KEPT));
}

/** Whether a manifest is what `st` describes: a file that is read, neither empty nor larger than a manifest is.
 * PRE: none.
 * POST: none. */
static int is_manifest(const struct stat *st)
{
    return S_ISREG(st->st_mode) && st->st_size > 0 && (unsigned long long)st->st_size <= MANIFEST_MAX_BYTES;
}

/** Whether `m` is the file `st` describes, unchanged since `m` was read.
 * PRE: none.
 * POST: 1 only for a manifest that is kept. */
static int same_file(const struct manifest *m, const struct stat *st)
{
    const int same = m->state == MANIFEST_KEPT && m->ino == st->st_ino && m->dev == st->st_dev && m->size == st->st_size
                     && m->changed.tv_sec == st->st_ctim.tv_sec && m->changed.tv_nsec == st->st_ctim.tv_nsec;

    OMXC_POST(!same || m->text);
    return same;
}

/** Every declaration of the manifest's text, listed once for all the questions to come.
 * PRE: `m` has a text and no list.
 * POST: 0 with the list in `m`, or -1 when there is no memory for it. */
static int list_declarations(struct manifest *m)
{
    const char *at = m->text;
    struct declaration d, *grown;
    size_t room = 0;

    OMXC_PRE(m->text && !m->declared && m->n_declared == 0);
    while (next_declaration(m->text, &at, &d))
    {
        if (m->n_declared == room)
        {
            room = room ? 2 * room : 8;
            grown = realloc(m->declared, room * sizeof(*grown));
            if (!grown)
                return -1;
            m->declared = grown;
        }
        m->declared[m->n_declared++] = d;
    }
    OMXC_POST(m->n_declared <= room);
    return 0;
}

/** What `m` has read, given back.
 * PRE: none.
 * POST: `m` is unread. */
static void manifest_clear(struct manifest *m)
{
    free(m->text);
    free(m->declared);
    m->text = NULL;
    m->declared = NULL;
    m->n_declared = 0;
    m->state = MANIFEST_UNREAD;
    OMXC_POST(!m->text);
    manifest_check(m);
}

/** Reads the manifest of `bundle`. It is kept when the file was read whole and did not change just now: a change that
 * comes later then shows in the file's size or time.
 * PRE: `m` is unread.
 * POST: 0 with `m` read or, for a file that cannot be opened, with none; LV2_LOCATE_READ_FAILED with `m` unread as before
 * when there is no memory for it. */
static int manifest_read(const char *bundle, struct manifest *m)
{
    char file[PATH_MAX];
    struct timespec now;
    struct stat st;
    long long age;
    size_t got = 0;
    FILE *f;

    OMXC_PRE(m->state == MANIFEST_UNREAD);
    // the time first: a change between it and the reading is one that came just now
    clock_gettime(CLOCK_REALTIME_COARSE, &now);
    f = (size_t)snprintf(file, sizeof(file), "%s/manifest.ttl", bundle) < sizeof(file) ? fopen(file, "re") : NULL;
    if (!f || fstat(fileno(f), &st) != 0 || !is_manifest(&st))
    {
        if (f)
            fclose(f);
        m->state = MANIFEST_NONE;
        return 0;
    }
    m->text = malloc((size_t)st.st_size + 1);
    if (m->text)
    {
        got = fread(m->text, 1, (size_t)st.st_size, f);
        m->text[got] = '\0';
    }
    fclose(f);
    if (!m->text || list_declarations(m) != 0)
    {
        manifest_clear(m);
        return LV2_LOCATE_READ_FAILED;
    }
    // a data bundle names the plugin and holds no binary of any plugin. The word is looked for in the text, not read as
    // lv2:binary: this unit reads manifests with no lilv and no world (lv2_locate.h), and is linked into omx-clap-scan's
    // field dump too. The word anywhere (a comment, a URI) only keeps a bundle out, so a data bundle may be missed,
    // never a plugin's bundle with its code loaded as data
    m->data = !strstr(m->text, "binary");
    m->dev = st.st_dev;
    m->ino = st.st_ino;
    m->size = st.st_size;
    m->changed = st.st_ctim;
    age = (long long)now.tv_sec - (long long)st.st_ctim.tv_sec;
    m->state = got == (size_t)st.st_size && (age > SETTLED_S || age < -SETTLED_S) ? MANIFEST_KEPT : MANIFEST_READ;
    OMXC_POST(m->text);
    manifest_check(m);
    return 0;
}

/** A look given back, with each manifest no other look has.
 * PRE: nobody asks about it.
 * POST: `look` is empty. */
static void look_release(struct look *look)
{
    size_t i;

    OMXC_PRE(!look->asking);
    for (i = 0; i < look->n; i++)
    {
        struct manifest *m = look->of[i].manifest;

        free(look->of[i].bundle);
        if (--m->users > 0)
            continue;
        manifest_clear(m);
        free(m);
    }
    free(look->of);
    memset(look, 0, sizeof(*look));
    OMXC_POST(look->n == 0);
}

/** One bundle more, with the manifest `st` describes: the one the last look has when the file is still that one. The
 * last look is searched from `*next` on, where the same path has it, and then from its start.
 * PRE: `*next` is a place of the last look, or its end.
 * POST: 0 with the bundle in `look`, or LV2_LOCATE_READ_FAILED when there is no memory for it. */
static int look_add(struct look *look, const char *bundle, const struct stat *st, size_t *next)
{
    struct manifest *m = NULL;
    struct place *grown;
    char *name;
    size_t i, k;

    OMXC_PRE(*next <= g_look.n);
    for (i = 0; i < g_look.n && !m; i++)
    {
        k = (*next + i) % g_look.n;
        if (same_file(g_look.of[k].manifest, st))
        {
            m = g_look.of[k].manifest;
            *next = k + 1;
        }
    }
    if (look->n == look->room)
    {
        const size_t room = look->room ? 2 * look->room : 256;

        grown = realloc(look->of, room * sizeof(*grown));
        if (!grown)
            return LV2_LOCATE_READ_FAILED;
        look->of = grown;
        look->room = room;
    }
    OMXC_INVARIANT(look->n < look->room);
    name = strdup(bundle);
    if (name && !m)
        m = calloc(1, sizeof(*m));
    if (!name || !m)
    {
        free(name);
        return LV2_LOCATE_READ_FAILED;
    }
    m->users++;
    look->of[look->n].bundle = name;
    look->of[look->n].manifest = m;
    look->n++;
    OMXC_POST(look->n <= look->room);
    return 0;
}

/** One directory of the path: each bundle in it that has a manifest, in name order. The files are looked at, not opened.
 * PRE: `dir` is absolute.
 * POST: 0 with the bundles in `look`, or LV2_LOCATE_READ_FAILED when memory ran out before the last. */
static int look_dir(struct look *look, const char *dir, size_t *next)
{
    static const char manifest[] = "/manifest.ttl";
    struct dirent **names = NULL;
    int n, i, ret = 0;

    OMXC_PRE(dir[0] == '/');
    n = scandir(dir, &names, NULL, alphasort);
    if (n < 0 && errno == ENOMEM)
        ret = LV2_LOCATE_READ_FAILED;
    for (i = 0; i < n; i++)
    {
        char file[PATH_MAX];
        struct stat st;
        const int len = snprintf(file, sizeof(file), "%s/%s%s", dir, names[i]->d_name, manifest);

        if (ret == 0 && names[i]->d_name[0] != '.' && (size_t)len < sizeof(file) && stat(file, &st) == 0 && is_manifest(&st))
        {
            file[(size_t)len - (sizeof(manifest) - 1)] = '\0';
            ret = look_add(look, file, &st, next);
        }
        free(names[i]);
    }
    free(names);
    OMXC_POST(ret == 0 || ret == LV2_LOCATE_READ_FAILED);
    return ret;
}

/** PRE: no question about the last look is under way (a callback does not look again).
 * POST: 0 with the path's bundles as the last look, or LV2_LOCATE_READ_FAILED with the one before untouched. */
int lv2_locate_look(const char *path)
{
    const char *home = getenv("HOME");
    char *copy, *save = NULL, *dir;
    struct look look;
    size_t next = 0;
    int ret = 0;

    OMXC_PRE(!g_look.asking);
    memset(&look, 0, sizeof(look));
    if (!path)
        path = getenv("LV2_PATH");
    if (!path || !*path)
        path = PHD_DEFAULT_LV2_PATH;   /* the declared list (domain search-paths), never one of our own (CSD-02) */
    copy = strdup(path);
    if (!copy)
        return LV2_LOCATE_READ_FAILED;
    for (dir = strtok_r(copy, ":", &save); dir && ret == 0; dir = strtok_r(NULL, ":", &save))
    {
        char expanded[PATH_MAX];
        size_t n;

        if (dir[0] == '~' && (dir[1] == '/' || dir[1] == '\0'))
        {
            if (!home || (size_t)snprintf(expanded, sizeof(expanded), "%s%s", home, dir + 1) >= sizeof(expanded))
                continue;
        }
        else if ((size_t)snprintf(expanded, sizeof(expanded), "%s", dir) >= sizeof(expanded))
            continue;
        n = strlen(expanded);
        while (n > 1 && expanded[n - 1] == '/')
            expanded[--n] = '\0';
        if (expanded[0] != '/')
            continue;       // a relative directory would depend on where the host was started
        ret = look_dir(&look, expanded, &next);
    }
    free(copy);
    if (ret == 0)
    {
        look_release(&g_look);
        g_look = look;
    }
    else
        look_release(&look);
    OMXC_POST(ret == 0 || ret == LV2_LOCATE_READ_FAILED);
    return ret;
}

/** The bundles of the last look whose manifest may hold `uri`, or its data bundles alone, each to `fn`. A manifest is read
 * when the first question reaches it.
 * PRE: no other question is under way.
 * POST: 0, the positive value `fn` ended the walk with, or LV2_LOCATE_READ_FAILED. */
static int ask(const char *uri, int data_only, lv2_locate_fn fn, void *ctx)
{
    const size_t uri_len = strlen(uri);
    char *whole;
    size_t i, k;
    int ret = 0;

    OMXC_PRE(!g_look.asking);
    if (uri_len == 0)
        return 0;
    whole = whole_name(uri, uri_len);
    if (!whole)
        return LV2_LOCATE_READ_FAILED;
    g_look.asking = 1;
    for (i = 0; i < g_look.n && ret == 0; i++)
    {
        struct manifest *m = g_look.of[i].manifest;
        size_t seen = 0, compared = 0;
        int names_it;

        if (m->state == MANIFEST_UNREAD)
            ret = manifest_read(g_look.of[i].bundle, m);
        if (ret != 0 || !m->text || (data_only && !m->data))
            continue;
        names_it = strstr(m->text, whole) != NULL;
        for (k = 0; k < m->n_declared && !names_it; k++)
            names_it = declares(m->text, &m->declared[k], uri, uri_len, &seen, &compared);
        if (names_it)
            ret = fn(g_look.of[i].bundle, ctx);
    }
    g_look.asking = 0;
    free(whole);
    OMXC_POST(ret >= 0 || ret == LV2_LOCATE_READ_FAILED);
    return ret;
}

/** PRE: none.
 * POST: none: what ask() gives. */
int lv2_locate(const char *uri, lv2_locate_fn fn, void *ctx)
{
    return ask(uri, 0, fn, ctx);
}

/** PRE: none.
 * POST: none: what ask() gives. */
int lv2_locate_data(const char *uri, lv2_locate_fn fn, void *ctx)
{
    return ask(uri, 1, fn, ctx);
}
