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
************************************************************************************************************************
*
* The layout of a CLAP plugin as plugin-db's pin.h reads it: every parameter params.count() and get_info() give,
* hidden, read-only and bypass included, filled into pin.h's records. The bytes and the digest are pin.h's; nothing
* here serialises. Called on the main thread of an instance that is initialised and not yet activated.
*
* Beside it, the JACK name of each audio channel of that plugin: what omx-clap-host registers, and what omx-clap-scan
* and the audio_ports verb print, so a controller connects by the names the description gives.
*
************************************************************************************************************************
*/

#ifndef LAYOUT_PIN_H
#define LAYOUT_PIN_H


/*
************************************************************************************************************************
*           INCLUDE FILES
************************************************************************************************************************
*/

#include <stdbool.h>
#include <stdint.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <clap/clap.h>
#include <omx-contract/check.h>
#include <plugin-db/pin.h>
#include <plugin-hostd-protocol/utils.h>

#include <omx-clap/abi_guard.h>
#include <omx-clap/host_limits.h>
#include <omx-clap/hosted_stage_limits.h>


/*
************************************************************************************************************************
*           INLINE FUNCTIONS
************************************************************************************************************************
*/

/* the auxiliary index that names a side's main port */
#define LAYOUT_PORT_MAIN        UINT32_MAX
/* a JACK port name of layout_port_name with its terminator: aux_out_ and two 32-bit numbers */
#define LAYOUT_PORT_NAME_SIZE   32

/* the JACK name of channel `k` (0-based) of a port: the main input's in_<k+1> and the main output's out_<k+1> (`aux`
 * LAYOUT_PORT_MAIN), auxiliary port `aux`'s (0-based, in the plugin's order of that side's non-main ports)
 * aux_in_<aux+1>_<k+1> and aux_out_<aux+1>_<k+1> */
static inline void layout_port_name(char buf[LAYOUT_PORT_NAME_SIZE], bool is_input, uint32_t aux, uint32_t k)
{
    if (aux == LAYOUT_PORT_MAIN)
        snprintf(buf, LAYOUT_PORT_NAME_SIZE, "%s_%u", is_input ? "in" : "out", k + 1);
    else
        snprintf(buf, LAYOUT_PORT_NAME_SIZE, "%s_%u_%u", is_input ? "aux_in" : "aux_out", aux + 1, k + 1);
}

/* the JACK name of channel `k` of a port: `symbol` when the plugin's format names the port behind it (an LV2 plugin's
 * lv2:symbol, which is what mod-host names it; at most LAYOUT_PORT_NAME_SIZE - 1 bytes of it), layout_port_name's
 * when it is NULL */
static inline void layout_port_jack_name(char buf[LAYOUT_PORT_NAME_SIZE], const char *symbol, bool is_input, uint32_t aux, uint32_t k)
{
    if (symbol)
        snprintf(buf, LAYOUT_PORT_NAME_SIZE, "%s", symbol);
    else
        layout_port_name(buf, is_input, aux, k);
}

/* a port as the scan's text and the audio_ports verb print it, field by field */
struct layout_port_text
{
    bool is_input;
    uint32_t aux;               /* its place among the side's auxiliary ports, 0-based; LAYOUT_PORT_MAIN for the main port */
    uint32_t channels;
    const char *kind;           /* "mono", "stereo", "surround", "ambisonic" or "unknown" */
    const uint8_t *map;         /* a surround port's CLAP surround ids, map_n of them; NULL for none */
    uint32_t map_n;
    const char *ordering;       /* an ambisonic port's ordering and normalisation; NULL for none */
    const char *normalization;
    bool assumed;               /* the ambisonic configuration is the host's assumption (ACN, SN3D), not the plugin's */
    const char *name;
    bool jack;                  /* its JACK ports printed after it: the host registers them */
    const char *const *symbols; /* each channel's symbol, `channels` of them, for layout_port_jack_name; NULL for none */
};

/** @brief a name as the protocol's quoted word (phd_word_quoted), a byte below 0x20 or 0x7f printed as a space; NULL is ""
 * PRE: out is a stream.
 * POST: one whole quoted word is printed: the empty one when memory runs out.
 */
static inline void layout_port_quoted(FILE *out, const char *name)
{
    char *clean = strdup(name ? name : ""), *word = NULL, *p;
    size_t size, need;

    OMXC_PRE(out != NULL);
    if (clean)
    {
        for (p = clean; *p; p++)
            if ((unsigned char)*p < 0x20 || *p == 0x7f)
                *p = ' ';
        size = phd_word_quoted(NULL, 0, clean) + 1;
        word = malloc(size);
        if (word)
        {
            need = phd_word_quoted(word, size, clean);
            OMXC_POST(need + 1 == size);
        }
    }
    fputs(word ? word : "\"\"", out);
    free(word);
    free(clean);
}

/*
 * One port's description. `record` 0: the scan's text, `in  main 2 channels stereo "in 0" in_1 in_2`, a surround
 * port's ` map <ids>` or an ambisonic port's ` <ordering> <normalization>[ assumed]` after the kind. `record` 1: the
 * audio_ports field, no space in it but inside the name, `side:role:index:channels:kind[:layout][:assumed]:"name":jacks`,
 * the layout a surround port's ids or an ambisonic port's ordering and normalisation joined by '+', the JACK names
 * (layout_port_jack_name) joined by ',' (empty when none are registered).
 */
static inline void layout_port_text(FILE *out, const struct layout_port_text *t, int record)
{
    const bool main = t->aux == LAYOUT_PORT_MAIN;
    char jack[LAYOUT_PORT_NAME_SIZE];
    uint32_t k;

    if (record)
        fprintf(out, "%s:%s:%u:%u:%s", t->is_input ? "in" : "out", main ? "main" : "aux", main ? 1 : t->aux + 1, t->channels, t->kind);
    else
        fprintf(out, "%s %s %u channels %s", t->is_input ? "in " : "out", main ? "main" : "aux", t->channels, t->kind);
    if (t->map)
    {
        fputs(record ? ":" : " map", out);
        for (k = 0; k < t->map_n; k++)
            fprintf(out, record ? (k ? "+%u" : "%u") : " %u", t->map[k]);
    }
    else if (t->ordering)
        fprintf(out, record ? ":%s+%s" : " %s %s", t->ordering, t->normalization);
    if (t->ordering && t->assumed)
        fputs(record ? ":assumed" : " assumed", out);
    fputc(record ? ':' : ' ', out);
    layout_port_quoted(out, t->name);
    if (record)
        fputc(':', out);
    for (k = 0; t->jack && k < t->channels; k++)
    {
        layout_port_jack_name(jack, t->symbols ? t->symbols[k] : NULL, t->is_input, t->aux, k);
        fprintf(out, record ? (k ? ",%s" : "%s") : " %s", jack);
    }
}

typedef void (*layout_pin_sink_t)(void *ctx, const char *data, size_t size);

/* the layout of the plugin into sink as omx-layout/1 bytes, or into its digest with sink NULL, each call of the plugin
 * through its guard `g` (NULL: guarded, not recorded); 0, or -1 when a
 * parameter cannot be read, memory runs out or the plugin reports more than OMX_HOSTED_STAGE_PARAM_COUNT_MAX parameters (a pin
 * names the whole layout, so a capped one would be a different plugin's). A plugin without the params extension has no
 * parameter. */
static inline int layout_pin_write(struct omx_abi_guard *g, const clap_plugin_t *plugin, const clap_plugin_params_t *params,
                                   layout_pin_sink_t sink, void *ctx, char hex[PHD_SHA256_HEX_LEN + 1])
{
    const uint32_t count = params ? OMX_ABI_CALL(g, "params.count", params->count, plugin) : 0;
    clap_param_info_t *infos = NULL;
    phd_layout_clap_param_t *records = NULL;
    uint32_t i;
    int ret = -1;

    if (count > OMX_HOSTED_STAGE_PARAM_COUNT_MAX)
        return -1;
    infos = calloc(count ? count : 1, sizeof(*infos));
    records = calloc(count ? count : 1, sizeof(*records));
    if (!infos || !records)
        goto out;
    for (i = 0; i < count; i++)
    {
        if (!OMX_ABI_CALL(g, "params.get_info", params->get_info, plugin, i, &infos[i]))
            goto out;
        infos[i].name[sizeof(infos[i].name) - 1] = '\0';
        records[i].id = infos[i].id;
        records[i].name = infos[i].name;
        records[i].min = infos[i].min_value;
        records[i].max = infos[i].max_value;
        records[i].def = infos[i].default_value;
        records[i].flags = infos[i].flags;
    }
    ret = sink ? phd_layout_clap_write(records, count, sink, ctx) : phd_layout_clap_digest(records, count, hex);
out:
    free(records);
    free(infos);
    return ret;
}


/*
************************************************************************************************************************
*           END HEADER
************************************************************************************************************************
*/

#endif
