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

/** @file
 * @brief Reading a plugin's org.openmixer.param-contract/1: the rules a host checks, the canonical fingerprint. */

/*
************************************************************************************************************************
*
* Internal to the library, never installed: clap_host.c reads a plugin's contract with it at the open, and
* tests/param_contract_test.c checks it on its own. Everything runs on the main thread, at the open; nothing here is
* reached from the audio thread.
*
* A plugin whose contract breaks one rule is uncontracted as a whole, never partly trusted, and the reason names the
* rule (omx-clap/ext.h states the extension, the canonical serialisation and the rules):
*   R1  every id clap.params lists has exactly one entry, the plugin's bypass included; no two entries share a symbol
*   R2  a symbol matches the grammar; the unit and the scale are known codes; a log scale has positive bounds; a stepped
*       scale has CLAP_PARAM_IS_STEPPED and step 1; a step is 0 or positive and finite; the bounds are finite
*   R4  the fingerprint the host computes from get_info and get is the one the plugin states
* R3 (the contract is the same after params.rescan) is the rescan's to check: pc_read again, then pc_same against what the
* open held.
*
************************************************************************************************************************
*/

#ifndef OMX_PARAM_CONTRACT_INTERNAL_H
#define OMX_PARAM_CONTRACT_INTERNAL_H


/*
************************************************************************************************************************
*           INCLUDE FILES
************************************************************************************************************************
*/

#include <math.h>
#include <stdint.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>

#include <clap/clap.h>
#include <openssl/evp.h>

#include <omx-contract/check.h>
#include <plugin-hostd-protocol/numbers.h>

#include <omx-clap/ext.h>
#include <omx-clap/param_unit_ids.h>
#include <omx-clap/abi_guard.h>


/*
************************************************************************************************************************
*           SHA-256 (OpenSSL's libcrypto)
************************************************************************************************************************
*/

/* the digest of one stream, OpenSSL's: begin it, feed it, and take it as 64 lowercase hex characters and the NUL */
struct pc_sha256
{
    EVP_MD_CTX *ctx;
    int ok;
};

static void pc_sha256_init(struct pc_sha256 *s)
{
    s->ctx = EVP_MD_CTX_new();
    s->ok = s->ctx && EVP_DigestInit_ex(s->ctx, EVP_sha256(), NULL) == 1;
}

static void pc_sha256_update(struct pc_sha256 *s, const void *data, size_t size)
{
    s->ok = s->ok && EVP_DigestUpdate(s->ctx, data, size) == 1;
}

/* 0 and `hex` holds the digest; -1 when libcrypto failed (no context, or a step refused) */
static int pc_sha256_hex(struct pc_sha256 *s, char hex[65])
{
    unsigned char md[EVP_MAX_MD_SIZE];
    unsigned int n = 0, i;

    s->ok = s->ok && EVP_DigestFinal_ex(s->ctx, md, &n) == 1 && n == 32;
    EVP_MD_CTX_free(s->ctx);
    s->ctx = NULL;
    if (!s->ok)
        return -1;
    for (i = 0; i < 32; i++)
        snprintf(hex + 2 * i, 3, "%02x", md[i]);
    return 0;
}


/*
************************************************************************************************************************
*           NUMBERS AND NAMES
************************************************************************************************************************
*/

/** `value` as the shortest decimal that reads back to the same double, in ECMAScript's Number.prototype.toString form
 * (what the canonical serialisation writes, and node's String(n)), -0 written 0.
 * PRE: out holds size bytes.
 * POST: the length written, out a text of that length; -1 for a value that is not finite or does not fit. */
static int pc_number(double value, char *out, size_t size)
{
    char e[40], digits[20], text[48];
    int precision, k = 0, n, i, used = 0;
    const char *p;

    OMXC_PRE(out != NULL || size == 0);
    if (!isfinite(value) || size == 0)
        return -1;
    if (value == 0)
        return snprintf(out, size, "0") < (int)size ? 1 : -1;
    for (precision = 1; precision <= 17; precision++)
    {
        (void)phd_number_print(e, sizeof(e), "%.*e", precision - 1, value);
        if (phd_number_read(e, NULL) == value)
            break;
    }
    // e is [-]d[.ddd]e(+|-)xx: its k digits, trailing zeros dropped, are d1d2...dk and the value is 0.d1d2...dk x 10^n
    for (p = e[0] == '-' ? e + 1 : e; *p && *p != 'e'; p++)
        if (*p != '.')
            digits[k++] = *p;
    while (k > 1 && digits[k - 1] == '0')
        k--;
    n = atoi(p + 1) + 1;

    if (value < 0)
        text[used++] = '-';
    if (k <= n && n <= 21)
    {
        // the digits and n - k zeros
        for (i = 0; i < n; i++)
            text[used++] = i < k ? digits[i] : '0';
    }
    else if (0 < n && n <= 21)
    {
        // the point after the n-th digit
        for (i = 0; i < k; i++)
        {
            if (i == n)
                text[used++] = '.';
            text[used++] = digits[i];
        }
    }
    else if (-6 < n && n <= 0)
    {
        // 0. then -n zeros then the digits
        text[used++] = '0';
        text[used++] = '.';
        for (i = 0; i < -n; i++)
            text[used++] = '0';
        for (i = 0; i < k; i++)
            text[used++] = digits[i];
    }
    else
    {
        // d[.ddd]e+x or e-x
        text[used++] = digits[0];
        if (k > 1)
        {
            text[used++] = '.';
            for (i = 1; i < k; i++)
                text[used++] = digits[i];
        }
        used += snprintf(text + used, sizeof(text) - used, "e%c%d", n - 1 < 0 ? '-' : '+', abs(n - 1));
    }
    text[used] = '\0';
    if ((size_t)used >= size)
        return -1;
    memcpy(out, text, (size_t)used + 1);
    OMXC_POST(used > 0 && out[used] == '\0');
    return used;
}

static const char *pc_unit_name(uint32_t unit)
{
#define PC_UNIT_CASE(code, name) case code: return name;
    switch (unit)
    {
        OMX_CLAP_PARAM_UNITS(PC_UNIT_CASE)
        default: return NULL;
    }
#undef PC_UNIT_CASE
}

/* the standard unit id of a unit code (OMX_PARAM_UNIT_IDS), NULL for a code the table does not hold */
static const char *pc_unit_id(uint32_t unit)
{
#define PC_UNIT_ID_CASE(code, token, id) case code: return id;
    switch (unit)
    {
        OMX_PARAM_UNIT_IDS(PC_UNIT_ID_CASE)
        default: return NULL;
    }
#undef PC_UNIT_ID_CASE
}

static const char *pc_scale_name(uint32_t scale)
{
#define PC_SCALE_CASE(code, name) case code: return name;
    switch (scale)
    {
        OMX_CLAP_PARAM_SCALES(PC_SCALE_CASE)
        default: return NULL;
    }
#undef PC_SCALE_CASE
}

/* [A-Za-z_][A-Za-z0-9_]*, terminated inside its buffer */
static int pc_symbol_ok(const char symbol[OMX_CLAP_PARAM_CONTRACT_SYMBOL_SIZE])
{
    size_t i;

    if (!memchr(symbol, '\0', OMX_CLAP_PARAM_CONTRACT_SYMBOL_SIZE))
        return 0;
    if (!((symbol[0] >= 'A' && symbol[0] <= 'Z') || (symbol[0] >= 'a' && symbol[0] <= 'z') || symbol[0] == '_'))
        return 0;
    for (i = 1; symbol[i]; i++)
        if (!((symbol[i] >= 'A' && symbol[i] <= 'Z') || (symbol[i] >= 'a' && symbol[i] <= 'z')
              || (symbol[i] >= '0' && symbol[i] <= '9') || symbol[i] == '_'))
            return 0;
    return 1;
}


/*
************************************************************************************************************************
*           THE CONTRACT
************************************************************************************************************************
*/

/* the contract of one instance as the open read it: rows by clap.params index, the version, or why there is none.
 * The rows are one allocation: the count of them, then the fingerprint the host computed (64 hex digits and a NUL),
 * what a rescan's contract is held to (R3), then every symbol and its NUL, each row naming its own by offset. A symbol
 * takes its length, not the 64 bytes an entry reserves: 193 rows of omx-strip are 7.3 KB, not 17 KB. */
#define PC_FINGERPRINT_SIZE 65

/* one parameter's contract as the instance keeps it: the entry the plugin gave, its symbol in the block's pool */
struct omx_clap_contract_row
{
    clap_id param_id;  // the params id
    uint32_t unit;  // an OMX_CLAP_PARAM_UNITS code
    uint32_t scale;  // an OMX_CLAP_PARAM_SCALES code
    uint32_t symbol_at;  // the symbol's offset in the pool after the fingerprint
    double step;  // the plain-unit quantum
};

struct pc_contract
{
    struct omx_clap_contract_row *entry;  // count of them, by the params index, the fingerprint, the symbols; NULL when uncontracted
    uint32_t count;
    uint32_t version;
    char why[128];  // "" when contracted; "absent" with no extension; else the rule and what broke it
};

struct pc_param
{
    clap_param_info_t info;
    omx_clap_param_contract_entry_t entry;
};

static int pc_by_id(const void *a, const void *b)
{
    const clap_id x = ((const struct pc_param *)a)->info.id, y = ((const struct pc_param *)b)->info.id;

    return x < y ? -1 : x > y;
}

static void pc_append(char *buffer, size_t size, size_t *used, const char *text, size_t most)
{
    while (*text && most-- > 0 && *used + 1 < size)
        buffer[(*used)++] = *text++;
    buffer[*used] = '\0';
}

/* the reason: the rule, what broke it and the symbol it broke on, cut to the buffer */
static int pc_refuse(struct pc_contract *c, const char *rule, const char *what, const char *symbol)
{
    size_t used = 0;

    pc_append(c->why, sizeof(c->why), &used, rule, SIZE_MAX);
    if (*what)
    {
        pc_append(c->why, sizeof(c->why), &used, " ", 1);
        pc_append(c->why, sizeof(c->why), &used, what, SIZE_MAX);
    }
    if (symbol)
    {
        pc_append(c->why, sizeof(c->why), &used, " ", 1);
        pc_append(c->why, sizeof(c->why), &used, symbol, OMX_CLAP_PARAM_CONTRACT_SYMBOL_SIZE - 1);
    }
    return -1;
}

/* the line of one parameter in the canonical serialisation; -1 for a number that has no form */
static int pc_line(const struct pc_param *p, char *line, size_t size)
{
    char min[32], max[32], def[32], step[32];

    if (pc_number(p->info.min_value, min, sizeof(min)) < 0 || pc_number(p->info.max_value, max, sizeof(max)) < 0
        || pc_number(p->info.default_value, def, sizeof(def)) < 0 || pc_number(p->entry.step, step, sizeof(step)) < 0)
        return -1;
    return snprintf(line, size, "%u\t%s\t%s\t%s\t%s\t%s\t%s\t%s\t%x\n", p->info.id, p->entry.symbol,
                    pc_unit_name(p->entry.unit), pc_scale_name(p->entry.scale), min, max, def, step,
                    p->info.flags & (CLAP_PARAM_IS_STEPPED | CLAP_PARAM_IS_PERIODIC | CLAP_PARAM_IS_READONLY
                                     | CLAP_PARAM_IS_BYPASS | CLAP_PARAM_IS_ENUM));
}

/* the fingerprint of `n` parameters sorted by id: the extension id line, then one line each */
static int pc_fingerprint(const struct pc_param *p, uint32_t n, char hex[65])
{
    struct pc_sha256 s;
    char line[512];
    uint32_t i;

    pc_sha256_init(&s);
    pc_sha256_update(&s, OMX_CLAP_EXT_PARAM_CONTRACT, strlen(OMX_CLAP_EXT_PARAM_CONTRACT));
    pc_sha256_update(&s, "\n", 1);
    for (i = 0; i < n; i++)
    {
        const int len = pc_line(&p[i], line, sizeof(line));

        if (len < 0 || (size_t)len >= sizeof(line))
        {
            EVP_MD_CTX_free(s.ctx);
            return -1;
        }
        pc_sha256_update(&s, line, (size_t)len);
    }
    return pc_sha256_hex(&s, hex);
}

/* Read and check the contract of `plugin`, whose clap.params is `params` and lists `count` parameters, each call of the
 * plugin through its guard `g` (NULL: guarded, not recorded): 0 and `c` holds the entries by params index; -1 and
 * `c->why` says why it is uncontracted (`c->entry` NULL). */
static int pc_read(struct pc_contract *c, struct omx_abi_guard *g, const clap_plugin_t *plugin, const clap_plugin_params_t *params,
                   uint32_t count)
{
    const omx_clap_plugin_param_contract_ext_t *ext = plugin->get_extension
        ? OMX_ABI_CALL(g, "get_extension", plugin->get_extension, plugin, OMX_CLAP_EXT_PARAM_CONTRACT) : NULL;
    struct pc_param *p = NULL;
    const char *stated;
    char hex[65];
    uint32_t i;
    int ret = -1;

    memset(c, 0, sizeof(*c));
    if (!ext)
        return pc_refuse(c, "absent", "", NULL);
    if (!ext->version || !ext->fingerprint || !ext->get || !params || count == 0)
        return pc_refuse(c, "R1", "the extension or clap.params is incomplete", NULL);
    c->version = OMX_ABI_CALL(g, "contract.version", ext->version, plugin);
    if (c->version < 1)
        return pc_refuse(c, "R5", "version 0", NULL);
    p = calloc(count, sizeof(*p));
    if (!p)
        return pc_refuse(c, "R1", "no memory for the entries", NULL);
    for (i = 0; i < count; i++)
    {
        struct pc_param *q = &p[i];

        if (!OMX_ABI_CALL(g, "params.get_info", params->get_info, plugin, i, &q->info))
        {
            pc_refuse(c, "R1", "a parameter clap.params counts has no info", NULL);
            goto out;
        }
        if (!OMX_ABI_CALL(g, "contract.get", ext->get, plugin, q->info.id, &q->entry) || q->entry.param_id != q->info.id)
        {
            char what[64];

            snprintf(what, sizeof(what), "no entry for parameter %u", q->info.id);
            pc_refuse(c, "R1", what, NULL);
            goto out;
        }
        if (!pc_symbol_ok(q->entry.symbol))
        {
            pc_refuse(c, "R2", "a symbol breaks the grammar:", memchr(q->entry.symbol, '\0', sizeof(q->entry.symbol)) ? q->entry.symbol : NULL);
            goto out;
        }
        if (!pc_unit_name(q->entry.unit) || !pc_scale_name(q->entry.scale))
        {
            pc_refuse(c, "R2", "an unknown unit or scale:", q->entry.symbol);
            goto out;
        }
        if (!isfinite(q->info.min_value) || !isfinite(q->info.max_value) || !isfinite(q->info.default_value)
            || !isfinite(q->entry.step) || q->entry.step < 0)
        {
            pc_refuse(c, "R2", "a bound or a step that is not finite, or a negative step:", q->entry.symbol);
            goto out;
        }
        if (q->entry.scale == 1 && !(q->info.min_value > 0 && q->info.max_value > 0))
        {
            pc_refuse(c, "R2", "a log scale over a travel that is not positive:", q->entry.symbol);
            goto out;
        }
        if (q->entry.scale == 2 && (!(q->info.flags & CLAP_PARAM_IS_STEPPED) || q->entry.step != 1))
        {
            pc_refuse(c, "R2", "a stepped scale without CLAP_PARAM_IS_STEPPED and step 1:", q->entry.symbol);
            goto out;
        }
    }
    qsort(p, count, sizeof(*p), pc_by_id);
    for (i = 1; i < count; i++)
        if (p[i].info.id == p[i - 1].info.id)
        {
            pc_refuse(c, "R1", "two parameters share an id", NULL);
            goto out;
        }
    for (i = 0; i < count; i++)
    {
        uint32_t j;

        for (j = i + 1; j < count; j++)
            if (!strcmp(p[i].entry.symbol, p[j].entry.symbol))
            {
                pc_refuse(c, "R1", "two entries share the symbol", p[i].entry.symbol);
                goto out;
            }
    }
    stated = OMX_ABI_CALL(g, "contract.fingerprint", ext->fingerprint, plugin);
    if (pc_fingerprint(p, count, hex) != 0 || !stated || strncmp(stated, hex, sizeof(hex)) != 0)
    {
        snprintf(c->why, sizeof(c->why), "R4 the fingerprint is %s", hex);
        goto out;
    }
    {
        size_t pool = 0;

        for (i = 0; i < count; i++)
            pool += strlen(p[i].entry.symbol) + 1;  // R2 held each to the grammar, its NUL inside the 64 bytes
        c->entry = calloc(1, count * sizeof(*c->entry) + PC_FINGERPRINT_SIZE + pool);
    }
    if (!c->entry)
    {
        pc_refuse(c, "R1", "no memory for the entries", NULL);
        goto out;
    }
    // back in the params index order, which is how the instance asks
    size_t used = 0;
    for (i = 0; i < count; i++)
    {
        clap_param_info_t info;
        uint32_t j;

        // a parameter with no info this time is refused as it is in the first pass: its id would be uninitialised
        if (!OMX_ABI_CALL(g, "params.get_info", params->get_info, plugin, i, &info))
        {
            free(c->entry);
            c->entry = NULL;
            pc_refuse(c, "R1", "a parameter clap.params counts has no info", NULL);
            goto out;
        }
        for (j = 0; j < count; j++)
            if (p[j].info.id == info.id)
            {
                const omx_clap_param_contract_entry_t *e = &p[j].entry;
                const size_t len = strlen(e->symbol) + 1;

                c->entry[i] = (struct omx_clap_contract_row){ e->param_id, e->unit, e->scale, (uint32_t)used, e->step };
                memcpy((char *)(c->entry + count) + PC_FINGERPRINT_SIZE + used, e->symbol, len);
                used += len;
            }
    }
    memcpy(c->entry + count, hex, PC_FINGERPRINT_SIZE);
    c->count = count;
    c->why[0] = '\0';
    ret = 0;
out:
    free(p);
    return ret;
}

/* the fingerprint the host computed when `entry` (`count` of them, from pc_read) was read */
static const char *pc_fingerprint_of(const struct omx_clap_contract_row *entry, uint32_t count)
{
    return (const char *)(entry + count);
}

/* R3: whether `now`, a contract read after params.rescan, is the one `entry` (`count` of them, at `version`) held: the
 * same version and the same fingerprint, which serialises every id, symbol, unit, scale, bound, step and flag. The name
 * and the module are display text, free to change. */
static int pc_same(const struct pc_contract *now, const struct omx_clap_contract_row *entry, uint32_t count, uint32_t version)
{
    return now->entry && entry && now->version == version && now->count == count
           && strcmp(pc_fingerprint_of(now->entry, now->count), pc_fingerprint_of(entry, count)) == 0;
}

/* the id of the entry that keeps `symbol` into `*id`: 0, or -1 for an uncontracted instance or a symbol no entry keeps */
static int pc_by_symbol(const struct pc_contract *c, const char *symbol, clap_id *id)
{
    uint32_t i;

    for (i = 0; c->entry && i < c->count; i++)
        if (strcmp(pc_fingerprint_of(c->entry, c->count) + PC_FINGERPRINT_SIZE + c->entry[i].symbol_at, symbol) == 0)
        {
            *id = c->entry[i].param_id;
            return 0;
        }
    return -1;
}

/* the entry of `id` into `*out`, the plugin's as it gave it: 0, or -1 for an uncontracted instance or an id the
 * contract does not hold */
static int pc_entry(const struct pc_contract *c, clap_id id, omx_clap_param_contract_entry_t *out)
{
    uint32_t i;

    for (i = 0; c->entry && i < c->count; i++)
        if (c->entry[i].param_id == id)
        {
            const struct omx_clap_contract_row *r = &c->entry[i];

            memset(out, 0, sizeof(*out));
            out->param_id = r->param_id;
            snprintf(out->symbol, sizeof(out->symbol), "%s", pc_fingerprint_of(c->entry, c->count) + PC_FINGERPRINT_SIZE + r->symbol_at);
            out->unit = r->unit;
            out->scale = r->scale;
            out->step = r->step;
            return 0;
        }
    return -1;
}


/*
************************************************************************************************************************
*           END HEADER
************************************************************************************************************************
*/

#endif
