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
************************************************************************************************************************
*/


/*
************************************************************************************************************************
*           INCLUDE FILES
************************************************************************************************************************
*/

#include <assert.h>
#include <ctype.h>
#include <limits.h>
#include <getopt.h>
#include <signal.h>
#include <stdatomic.h>
#include <stdint.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <unistd.h>

#include <omx-contract/check.h>
#include <plugin-hostd-protocol/mod_host.h>
#include <plugin-hostd-protocol/dispatch.h>
#include <plugin-hostd-protocol/numbers.h>
#include <plugin-hostd-protocol/socket.h>
#include <plugin-hostd-protocol/commands.h>
// hello, request tags and error words are the protocol library's from 0.3.0: protocol_add_hello() registers them
#ifndef PROTOCOL_HELLO
#error "plugin-hostd-protocol's hello (protocol_add_hello) not found: install plugin-hostd-protocol-devel"
#endif
// curve_bind and curve_points are the protocol library's from 0.5.0: host_dispatch_register_curve() answers them
#ifndef HOST_DISPATCH_HAS_CURVE
#error "plugin-hostd-protocol's curve verbs (host_dispatch_register_curve) not found: install plugin-hostd-protocol-devel"
#endif
#include "effects.h"
#include "meter_reader.h"
#include "host_verbs.h"
// plugin-hostd's verbs this host answers (preset_list, preset_get, pin_layout, chain): their words and formats are the
// protocol library's declaration
#include <plugin-hostd-protocol/host_verbs.h>
#include <plugin-hostd-protocol/vocabulary.h>
#include <plugin-hostd-protocol/surface.h>
#include <plugin-hostd-protocol/utils.h>
#include <omx-clap/chain.h>
#include "home_env.h"
#include "quiet_death.h"
#include "ump_input.h"


/*
************************************************************************************************************************
*           LOCAL DEFINES
************************************************************************************************************************
*/

#define PID_FILE        "/tmp/omx-clap-host.pid"
/* the one version of the tree, from the file VERSION through the Makefile */
#ifndef OMX_CLAP_VERSION
#error "build with make: the version is passed in OMX_CLAP_VERSION from the file VERSION"
#endif
#define VERSION         OMX_CLAP_VERSION
/* the interval the control loop ticks at only when its wake cannot be made: the rate a host reads a plugin's held meter
 * at, omx-dsp's declared hostReadHz, not a number of ours (docs/control-loop.md) */
#define IDLE_INTERVAL_MS METER_READ_INTERVAL_MS


/*
************************************************************************************************************************
*           LOCAL GLOBAL VARIABLES
************************************************************************************************************************
*/

/* SIGTERM, SIGINT and SIGHUP run term_signal on whichever thread the kernel picks, PipeWire's loop threads among them,
 * and two signals can run it on two threads at once: running is atomic, and the socket is finished once, by the first
 * of the signal and quit to get there (finish) */
static atomic_int running;
static atomic_flag finished = ATOMIC_FLAG_INIT;
static volatile int quitting;

static const host_backend_t g_clap_backend = {
    effects_add,
    effects_remove,
    effects_bypass,
    effects_set_parameter,
    effects_get_parameter,
    effects_preset_load,
    effects_state_save,
    effects_state_load,
    effects_connect,
    effects_disconnect,
};

/* the curve verbs (plugin-hostd-protocol, doc/protocol.md, Curves): the library keeps each display's binding, reads its
 * values through g_clap_backend's param_get and draws them with omx_curve_points at the rate the instance runs at */
static const host_curve_t g_clap_curve = {
    .sample_rate = effects_sample_rate,
};

static const char HELP_MSG[] =
    "add clap:<path>#<plugin_id> <instance_number> [client_name]\n"
    "add lv2:<uri> <instance_number> [client_name]\n"
    "remove <instance_number>\n"
    "bypass <instance_number> <bypass_value>\n"
    "param_set <instance_number> <param_id> <param_value>\n"
    "param_get <instance_number> <param_id>\n"
    "patch_set <instance_number> <property_uri> <value>\n"
    "patch_get <instance_number> <property_uri>\n"
    "monitor_output <instance_number> <output_symbol>\n"
    OMX_VERB_PIN_EXPECT " <instance_number> <scheme>:<sha256>\n"
    OMX_VERB_CHAIN_EXPECT " <instance_number> <chain>\n"
    OMX_VERB_CHAIN_PORTS " <chain> " HOST_CHAIN_PORTS_MEMBER " <client_name>\n"
    OMX_VERB_TRACK_INFO " <instance_number> <name> <#RRGGBB|" HOST_WORD_NONE "> [bus|return|master]\n"
    OMX_VERB_REMOTE_PAGES " <instance_number>\n"
    OMX_VERB_REMOTE_PAGE_GET " <instance_number> <page>\n"
    OMX_VERB_PARAM_INFO " <instance_number> <param_id>\n"
    OMX_VERB_CHAIN " <chain> <instance_number> [<instance_number> ...]\n"
    OMX_VERB_AUDIO_PORTS " <instance_number>\n"
    "show_external_ui <instance_number>\n"
    OMX_VERB_HIDE_EXTERNAL_UI " <instance_number>\n"
    "preset_load <instance_number> <preset_file>\n"
    "state_save <dir>\n"
    "state_load <dir>\n"
    "connect <origin_port> <destination_port>\n"
    "disconnect <origin_port> <destination_port>\n"
    "cpu_load\n"
    OMX_VERB_IDLE_HOLD " [off|<microseconds>]\n"
    OMX_VERB_NOTE_DROPS " <instance_number>\n"
    OMX_VERB_NOTE_OUT_DROPS " <instance_number>\n"
    "set_bpm <beats_per_minute>\n"
    "set_bpb <beats_per_bar>\n"
    "transport <rolling> <beats_per_bar> <beats_per_minute>\n"
    "transport_sync <mode>\n"
    "help\n"
    "quit\n";


/*
************************************************************************************************************************
*           LOCAL FUNCTIONS
************************************************************************************************************************
*/

/* add, as mod-host answers it, with the hosting.* code of a refusal after the error code: "resp -102 <code>", and what
 * the code names after it ("resp -102 hosting.features.missing <uri> ...") */
static void add_cb(proto_t *proto)
{
    char reply[32 + EFFECTS_ADD_REASON_MAX], joined[PATH_MAX + 256];
    unsigned next;
    /* the uri whole: a bare clap: uri whose path holds a space is joined again, as the protocol reads it */
    const char *uri = phd_add_uri(proto->list, proto->list_count, joined, sizeof(joined), &next);
    const char *client_name = proto->list_count > next + 1 ? proto->list[next + 1] : NULL;
    int resp = proto->list_count > next ? effects_add(uri, atoi(proto->list[next]), client_name) : ERR_INVALID_OPERATION;

    if (resp < 0 && effects_add_reason()[0])
    {
        snprintf(reply, sizeof(reply), "resp %i %s", resp, effects_add_reason());
        protocol_response(reply, proto);
    }
    else
        protocol_response_int(resp, proto);
}

/** @brief cpu_load: the sound server's load, in percent
 * PRE: proto holds the words of the line.
 * POST: the line is answered.
 */
static void cpu_load_cb(proto_t *proto)
{
    char buffer[128];

    OMXC_PRE(proto != NULL && proto->list != NULL);
    (void)phd_number_print(buffer, sizeof(buffer), "resp 0 %.04f", effects_jack_cpu_load());
    protocol_response(buffer, proto);
    OMXC_POST(proto->response != NULL);
}

/* idle_hold: the CPU idle hold as it stands (#296); idle_hold <off|microseconds>: the target changed at once */
static void idle_hold_cb(proto_t *proto)
{
    char buffer[128];

    if (proto->list_count == 2)
    {
        protocol_response_int(effects_idle_hold_set(proto->list[1]), proto);
        return;
    }
    if (proto->list_count > 2)
    {
        protocol_response_int(ERR_INVALID_OPERATION, proto);
        return;
    }
    effects_idle_hold(buffer, sizeof(buffer));
    protocol_response(buffer, proto);
}

/** @brief set_bpm <beats per minute>
 * PRE: proto holds the words of the line.
 * POST: the line is answered.
 */
static void set_bpm_cb(proto_t *proto)
{
    OMXC_PRE(proto != NULL && proto->list != NULL && proto->list[1] != NULL);
    protocol_response_int(effects_set_bpm(phd_number_read(proto->list[1], NULL)), proto);
    OMXC_POST(proto->response != NULL);
}

/** @brief set_bpb <beats per bar>
 * PRE: proto holds the words of the line.
 * POST: the line is answered.
 */
static void set_bpb_cb(proto_t *proto)
{
    OMXC_PRE(proto != NULL && proto->list != NULL && proto->list[1] != NULL);
    protocol_response_int(effects_set_bpb(phd_number_read(proto->list[1], NULL)), proto);
    OMXC_POST(proto->response != NULL);
}

/** @brief transport <rolling> <beats per bar> <beats per minute>
 * PRE: proto holds the words of the line.
 * POST: the line is answered.
 */
static void transport_cb(proto_t *proto)
{
    char *const *word = NULL;

    OMXC_PRE(proto != NULL && proto->list != NULL && proto->list_count > 3);
    word = proto->list;
    protocol_response_int(effects_transport(atoi(word[1]), phd_number_read(word[2], NULL), phd_number_read(word[3], NULL)), proto);
    OMXC_POST(proto->response != NULL);
}

static void transport_sync_cb(proto_t *proto)
{
    protocol_response_int(effects_transport_sync(proto->list[1]), proto);
}

/* the instance word of a verb: a decimal number, else `refusal` (the code the verb declares: -902 for remote_pages and
 * hide_external_ui, the missing instance for audio_ports, note_drops and note_out_drops). atoi read "x" and "" as 0 and
 * answered for instance 0; a number outside the table is still the instance's own refusal. 1 with *id set, else 0 with
 * the refusal sent */
static int instance_word(proto_t *proto, int *id, int refusal)
{
    const char *word = proto->list[1], *digits = word + (word[0] == '-');
    char *end;
    long value;

    if (!isdigit((unsigned char)digits[0]) || (value = strtol(word, &end, 10), *end != '\0'))
    {
        protocol_response_int(refusal, proto);
        return 0;
    }
    *id = value < INT_MIN || value > INT_MAX ? -1 : (int)value;
    return 1;
}

static void note_out_drops_cb(proto_t *proto)
{
    char reply[128];
    int id, resp;

    if (!instance_word(proto, &id, ERR_INSTANCE_NON_EXISTS))
        return;
    resp = effects_note_out_drops(id, reply, sizeof(reply));

    if (resp == SUCCESS)
        protocol_response(reply, proto);
    else
        protocol_response_int(resp, proto);
}

static void note_drops_cb(proto_t *proto)
{
    char reply[128];
    int id, resp;

    if (!instance_word(proto, &id, ERR_INSTANCE_NON_EXISTS))
        return;
    resp = effects_note_drops(id, reply, sizeof(reply));

    if (resp == SUCCESS)
        protocol_response(reply, proto);
    else
        protocol_response_int(resp, proto);
}

static void note_input_cb(proto_t *proto)
{
    char reply[64];
    int resp = host_note_valid(proto->list, (int)proto->list_count) ? effects_note_input(atoi(proto->list[1]), reply, sizeof(reply))
                                                                  : ERR_INVALID_OPERATION;

    if (resp == SUCCESS)
        protocol_response(reply, proto);
    else
        protocol_response_int(resp, proto);
}

/* note_on, note_off and all_notes_off as plugin-hostd-protocol's domain plugin-hostd-protocol declares them: each word in its range, else -902 */
static void note_cb(proto_t *proto)
{
    uint8_t messages[16][3];
    uint32_t count = 0, c;

    if (!host_note_valid(proto->list, (int)proto->list_count))
    {
        protocol_response_int(ERR_INVALID_OPERATION, proto);
        return;
    }
    if (!strcmp(proto->list[0], OMX_VERB_ALL_NOTES_OFF))
    {
        for (c = 0; c < 16; c++)
        {
            messages[count][0] = (uint8_t)(0xb0 | c);
            messages[count][1] = 123;
            messages[count++][2] = 0;
        }
    }
    else
    {
        messages[0][0] = (uint8_t)((strcmp(proto->list[0], OMX_VERB_NOTE_ON) ? 0x80 : 0x90) | atoi(proto->list[2]));
        messages[0][1] = (uint8_t)atoi(proto->list[3]);
        messages[0][2] = (uint8_t)atoi(proto->list[4]);
        count = 1;
    }
    protocol_response_int(effects_note(atoi(proto->list[1]), (const uint8_t (*)[3])messages, count), proto);
}

static void pin_expect_cb(proto_t *proto)
{
    protocol_response_int(effects_pin_expect(atoi(proto->list[1]), proto->list[2]), proto);
}

/* patch_set <N> <property_uri> <value> and patch_get <N> <property_uri> of an LV2 plugin: a refusal with its hosting code
 * when there is one; patch_get answers "resp 0 <value>", the value the plugin last reported, a path whole whatever spaces
 * it holds (the protocol reads a double-quoted word as one) */
static void patch_reply(int resp, const char *value, proto_t *proto)
{
    static char reply[OMX_PATCH_VALUE_MAX + 32];

    if (resp < 0 && effects_patch_why()[0])
        snprintf(reply, sizeof(reply), "resp %i %s", resp, effects_patch_why());
    else if (resp == 0 && value && value[0])
        snprintf(reply, sizeof(reply), "resp 0 %s", value);
    else
    {
        protocol_response_int(resp, proto);
        return;
    }
    protocol_response(reply, proto);
}

static void patch_set_cb(proto_t *proto)
{
    patch_reply(proto->list_count == 4 ? effects_patch_set(atoi(proto->list[1]), proto->list[2], proto->list[3]) : ERR_INVALID_OPERATION,
                NULL, proto);
}

static void patch_get_cb(proto_t *proto)
{
    static char value[OMX_PATCH_VALUE_MAX + 1];

    patch_reply(proto->list_count == 3 ? effects_patch_get(atoi(proto->list[1]), proto->list[2], value, sizeof(value)) : ERR_INVALID_OPERATION,
                value, proto);
}

/** @brief track_info <instance> <name> <colour> [<kind>]: the words are held to the protocol's grammar, then set
 * PRE: proto holds the words of the line.
 * POST: the line is answered.
 */
static void track_info_cb(proto_t *proto)
{
    int resp = ERR_INVALID_OPERATION;

    OMXC_PRE(proto != NULL && proto->list != NULL);
    if (phd_track_info_valid(proto->list, (int)proto->list_count))
        resp = effects_track_info(atoi(proto->list[1]), proto->list[2], proto->list[3],
                                  proto->list_count > 4 ? proto->list[4] : NULL);
    protocol_response_int(resp, proto);
    OMXC_POST(proto->response != NULL);
}

/* node_label <instance> [<label word> ...]: the words joined by one space are the label, none clears it; a label that
 * does not fit PHD_NODE_LABEL_MAX is refused here, before it is joined whole, and an instance that is no number is an
 * invalid operation (plugin-hostd#35) */
static void node_label_cb(proto_t *proto)
{
    char label[PHD_NODE_LABEL_MAX + 2];
    size_t used = 0;
    unsigned i;
    int resp = SUCCESS;

    label[0] = '\0';
    if (!isdigit((unsigned char)proto->list[1][0]) || strspn(proto->list[1], "0123456789") != strlen(proto->list[1]))
        resp = ERR_INVALID_OPERATION;
    for (i = 2; i < proto->list_count && resp == SUCCESS; i++)
    {
        size_t n = strlen(proto->list[i]);

        if (used + (i > 2) + n > PHD_NODE_LABEL_MAX)
            resp = OMX_REPLY_PLUGIN_HOSTD_LABEL_INVALID_RESP;
        else
            used += (size_t)snprintf(label + used, sizeof(label) - used, "%s%s", i > 2 ? " " : "", proto->list[i]);
    }
    if (resp == SUCCESS)
        resp = effects_node_label(atoi(proto->list[1]), label);
    protocol_response_int(resp, proto);
}

/* a word of the chain line: a non-negative decimal number below `limit` */
static int chain_word(const char *word, long limit, int *out)
{
    char *end;
    long value;

    if (!isdigit((unsigned char)word[0]))
        return 0;
    value = strtol(word, &end, 10);
    if (*end != '\0' || value >= limit)
        return 0;
    *out = (int)value;
    return 1;
}

/* chain_expect <instance> <chain>: the chain the next add of the instance joins. A word that is no number is refused
 * as chain's are; a number outside the instance table is the instance's refusal */
static void chain_expect_cb(proto_t *proto)
{
    char *end;
    long instance = strtol(proto->list[1], &end, 10);
    int chain, resp = ERR_INVALID_OPERATION;

    if (proto->list_count == 3 && proto->list[1][0] && *end == '\0' && chain_word(proto->list[2], INT32_MAX, &chain))
        resp = effects_chain_expect(instance < INT_MIN || instance > INT_MAX ? -1 : (int)instance, chain);
    protocol_response_int(resp, proto);
}

/** chain_ports <chain> member <client name>: the adds chain_expect puts in the chain get ports of their own on one client of
 * that name (docs/chain.md).
 * PRE: proto is the command's line.
 * POST: one reply: 0, or ERR_INVALID_OPERATION for a word that is not of the grammar and effects_chain_ports' refusals. */
static void chain_ports_cb(proto_t *proto)
{
    int id, resp = ERR_INVALID_OPERATION;

    OMXC_PRE(proto != NULL);
    if (proto->list_count == 4 && chain_word(proto->list[1], INT32_MAX, &id) && !strcmp(proto->list[2], HOST_CHAIN_PORTS_MEMBER))
        resp = effects_chain_ports(id, proto->list[3]);
    OMXC_POST(resp <= SUCCESS);
    protocol_response_int(resp, proto);
}

/* chain <chain> <instance> [<instance> ...], as plugin-hostd sends it to a worker that runs chains in one client: each
 * word a number, else -902 */
static void chain_cb(proto_t *proto)
{
    int instances[OMX_CLAP_CHAIN_MEMBERS_MAX], id, n = 0, resp = ERR_INVALID_OPERATION;
    uint32_t i;

    if (proto->list_count >= 3 && proto->list_count - 2 <= OMX_CLAP_CHAIN_MEMBERS_MAX
        && chain_word(proto->list[1], INT32_MAX, &id))
    {
        for (i = 2; i < proto->list_count && chain_word(proto->list[i], MAX_INSTANCES, &instances[n]); i++)
            n++;
        if (i == proto->list_count)
            resp = effects_chain(id, instances, n);
    }
    protocol_response_int(resp, proto);
}

static void remote_pages_cb(proto_t *proto)
{
    int id;

    if (instance_word(proto, &id, ERR_INVALID_OPERATION))
        protocol_response_int(effects_remote_pages(id), proto);
}

static void remote_page_get_cb(proto_t *proto)
{
    char reply[SOCKET_MSG_BUFFER_SIZE];
    char *end;
    long page = strtol(proto->list[2], &end, 10);
    int resp = ERR_INVALID_OPERATION;

    if (*end == '\0' && end != proto->list[2] && page >= 0 && page <= INT32_MAX)
        resp = effects_remote_page_get(atoi(proto->list[1]), (int)page, reply, sizeof(reply));
    if (resp == SUCCESS)
        protocol_response(reply, proto);
    else
        protocol_response_int(resp, proto);
}

static void property_list_cb(proto_t *proto)
{
    int id;

    if (instance_word(proto, &id, ERR_INVALID_OPERATION))
        protocol_response_int(effects_property_list(id), proto);
}

static void property_info_cb(proto_t *proto)
{
    char reply[SOCKET_MSG_BUFFER_SIZE];
    char *end;
    long index = strtol(proto->list[2], &end, 10);
    int id, resp = ERR_INVALID_OPERATION;

    if (!instance_word(proto, &id, ERR_INVALID_OPERATION))
        return;
    if (*end == '\0' && end != proto->list[2] && index >= 0 && index <= INT32_MAX)
        resp = effects_property_info(id, (int)index, reply, sizeof(reply));
    if (resp == SUCCESS)
        protocol_response(reply, proto);
    else
        protocol_response_int(resp, proto);
}

static void property_get_cb(proto_t *proto)
{
    char reply[PHD_LINE_MAX];
    int id, resp;

    if (!instance_word(proto, &id, ERR_INVALID_OPERATION))
        return;
    resp = effects_property_get(id, proto->list[2], reply, sizeof(reply));
    if (resp == SUCCESS)
        protocol_response(reply, proto);
    else
        protocol_response_int(resp, proto);
}

static void property_set_cb(proto_t *proto)
{
    int id;

    if (instance_word(proto, &id, ERR_INVALID_OPERATION))
        protocol_response_int(effects_property_set(id, proto->list[2], proto->list[3]), proto);
}

static void pin_layout_cb(proto_t *proto)
{
    char reply[SOCKET_MSG_BUFFER_SIZE];
    int resp = effects_pin_layout(atoi(proto->list[1]), reply, sizeof(reply));

    if (resp == SUCCESS)
        protocol_response(reply, proto);
    else
        protocol_response_int(resp, proto);
}

static void preset_list_cb(proto_t *proto)
{
    protocol_response_int(effects_preset_list(atoi(proto->list[1])), proto);
}

static void preset_get_cb(proto_t *proto)
{
    char reply[SOCKET_MSG_BUFFER_SIZE];
    char *end;
    long index = strtol(proto->list[2], &end, 10);
    int resp = ERR_INVALID_OPERATION;

    if (*end == '\0' && end != proto->list[2] && index >= 0 && index <= INT32_MAX)
        resp = effects_preset_get(atoi(proto->list[1]), (int)index, reply, sizeof(reply));
    if (resp == SUCCESS)
        protocol_response(reply, proto);
    else
        protocol_response_int(resp, proto);
}

/* preset_load <N> <file | key> and preset_save: a refusal answers "resp -104 <code>" */
static void preset_load_cb(proto_t *proto)
{
    char reply[SOCKET_MSG_BUFFER_SIZE];
    int resp;

    reply[0] = '\0';
    resp = effects_preset_load_reply(atoi(proto->list[1]), proto->list[2], reply, sizeof(reply));
    if (reply[0])
        protocol_response(reply, proto);
    else
        protocol_response_int(resp, proto);
}

/* preset_show <N> <key | file>: "resp 0 <json>", or one of the codes the domain plugin-hostd-protocol declares for it:
 * PRESET_INVALID for a file that is no preset file, PRESET_NOT_OFFERED for a key the plugin does not list */
static void preset_show_cb(proto_t *proto)
{
    char *reply = NULL;
    const char *location = proto->list[2];
    int resp = effects_preset_show(atoi(proto->list[1]), location, &reply);

    if (resp == SUCCESS)
        protocol_response(reply, proto);
    else if (resp == ERR_HOST_INVALID_PRESET_URI)
        protocol_response_int(location[0] == '/' ? OMX_REPLY_PLUGIN_HOSTD_PRESET_INVALID_RESP
                                                 : OMX_REPLY_PLUGIN_HOSTD_PRESET_NOT_OFFERED_RESP, proto);
    else
        protocol_response_int(resp, proto);
    free(reply);
}

/** preset_save, in two orders of its three words. mod-host's, <N> <label> <dir> <file name>, writes that file in that
 * directory, for an LV2 plugin the bundle itself. This host's older one, <N> <dir> <file name> <label>, writes the bundle
 * <dir>/<file name>.lv2 of an LV2 plugin and the file <dir>/<file name> of a CLAP one. An absolute third word tells the
 * first: it is a directory, and never a file name.
 * PRE: `proto` is the running callback's, with four words after the verb.
 * POST: one response is set; a file name that is empty or holds a / and a relative directory are PRESET_INVALID. */
static void preset_save_cb(proto_t *proto)
{
    char reply[SOCKET_MSG_BUFFER_SIZE], path[PATH_MAX];
    const char *dir = proto->list[2], *file = proto->list[3];
    int resp, n = -1;

    OMXC_PRE(proto->list_count == 5);
    if (file[0] == '/')
        resp = effects_preset_save_in(atoi(proto->list[1]), file, proto->list[4], dir, reply, sizeof(reply));
    else
    {
        if (file[0] && !strchr(file, '/'))
            n = snprintf(path, sizeof(path), "%s/%s", dir, file);
        resp = effects_preset_save(atoi(proto->list[1]), n > 0 && (size_t)n < sizeof(path) ? path : NULL, proto->list[4],
                                   reply, sizeof(reply));
    }
    if (resp == SUCCESS || resp == ERR_HOST_INVALID_PRESET_URI)
        protocol_response(reply, proto);
    else
        protocol_response_int(resp, proto);
    OMXC_POST(proto->response != NULL);
}

/** bundle_add <bundle>, mod-host's form.
 * PRE: `proto` is the running callback's.
 * POST: one response is set, effects_bundle_add's. */
static void bundle_add_cb(proto_t *proto)
{
    OMXC_PRE(proto != NULL && proto->list != NULL);
    protocol_response_int(effects_bundle_add(proto->list[1]), proto);
    OMXC_POST(proto->response != NULL);
}

static void param_info_cb(proto_t *proto)
{
    char reply[SOCKET_MSG_BUFFER_SIZE];
    const int resp = effects_param_info(atoi(proto->list[1]), proto->list[2], reply, sizeof(reply));

    if (resp == SUCCESS)
        protocol_response(reply, proto);
    else
        protocol_response_int(resp, proto);
}

/* the description of an instance's audio ports, a line per port with the JACK ports that carry it */
static void audio_ports_cb(proto_t *proto)
{
    char *reply = NULL;
    int id, resp;

    if (!instance_word(proto, &id, ERR_INSTANCE_NON_EXISTS))
        return;
    resp = effects_audio_ports(id, &reply);

    if (resp == SUCCESS)
        protocol_response(reply, proto);
    else
        protocol_response_int(resp, proto);
    free(reply);
}

/* show_external_ui, as mod-host answers it, with the hosting.window.* code after -404 when no window is shown:
 * "resp -404 <code>" */
static void show_external_ui_cb(proto_t *proto)
{
    char reply[128];
    const char *code;
    const int resp = effects_show_ui(atoi(proto->list[1]), &code);

    if (resp == ERR_EXTERNAL_UI_UNAVAILABLE && code)
    {
        snprintf(reply, sizeof(reply), "resp %i %s", resp, code);
        protocol_response(reply, proto);
    }
    else
        protocol_response_int(resp, proto);
}

static void hide_external_ui_cb(proto_t *proto)
{
    int id;

    if (instance_word(proto, &id, ERR_INVALID_OPERATION))
        protocol_response_int(effects_hide_ui(id), proto);
}

/** @brief help: the commands' text on the host's own stdout; the line gets no reply.
 * PRE: `proto` is the running callback's.
 * POST: no response is set. */
static void help_cb(proto_t *proto)
{
    OMXC_PRE(proto != NULL);
    proto->response = NULL;
    printf("%s", HELP_MSG);
    fflush(stdout);
    OMXC_POST(proto->response == NULL);
}

/* the reply goes out after this returns; the loop ends on the idle call that follows it */
static void quit_cb(proto_t *proto)
{
    protocol_response("resp 0", proto);
    quitting = 1;
}

/* A host told to end leaves within this many seconds, whatever its plugins do. A plugin that does not return from a
 * call would keep the process, its JACK clients and their sound for good when no supervisor is left to kill it. More than
 * the 2 s a supervisor waits between its SIGTERM and its SIGKILL */
#define END_LIMIT_S 10

/** END_LIMIT_S after the host was told to end (SIGALRM): it leaves without the plugin that holds it.
 * PRE: none
 * POST: none, it does not return. */
static void end_late(int sig)
{
    static const char said[] = "omx-clap-host: a plugin did not return and the time to end is over: ended without it\n";

    (void)sig;
    (void)!write(STDERR_FILENO, said, sizeof(said) - 1);
    _exit(EXIT_FAILURE);
}

/** The loop ends and the socket is finished, once; from then on the host has END_LIMIT_S to leave.
 * PRE: none
 * POST: none: a signal runs it on any thread */
static void finish(void)
{
    atomic_store(&running, 0);
    if (!atomic_flag_test_and_set(&finished))
    {
        alarm(END_LIMIT_S);
        socket_finish();
    }
}

static void idle_cb(void)
{
    effects_idle();
    if (quitting)
        finish();
}

static void term_signal(int sig)
{
    finish();

    return; (void)sig;
}

/* preset_show in its instance form, preset_show <N> <load_key | file> (docs/presets.md), the one the domain plugin-hostd-protocol
 * declares of this host (preset_show_cb): mod-host's preset_show <uri> has one word and is not answered here */
#define PRESET_SHOW_INSTANCE "preset_show %i %s"

/** Each command, with the connection it came in on: a monitor it sets ends with that connection.
 * PRE: msg is the command as the socket read it.
 * POST: none (its answer is sent). */
static void receive_cb(msg_t *msg)
{
    OMXC_PRE(msg != NULL);
    effects_command(msg->data);
    effects_connection(msg->sender_id);
    protocol_parse(msg);
    effects_command_answered();
}

/** The host made ready to serve: its commands registered, the effects started, the control socket open and its wake joined.
 * PRE: none (a port that cannot be opened is refused).
 * POST: 0 with the socket served by socket_run and woken by the library's wake, or by a tick when that cannot be made;
 * or -1 when the effects or the socket cannot start. */
static int host_init(int socket_port, int feedback_port)
{
    int wake;

    // hello: a client names its protocol version and the extensions it asks for; one that never sends it is answered as before
    protocol_add_hello();
    // the first command registered under a verb is the one that answers it: this add, not the dispatch's
    protocol_add_command(EFFECT_ADD, add_cb);
    // preset_load and preset_save as docs/presets.md has them, before the dispatch's and the unsupported list's
    protocol_add_command(EFFECT_PRESET_LOAD, preset_load_cb);
    protocol_add_command(EFFECT_PRESET_SAVE, preset_save_cb);
    protocol_add_command(PRESET_SHOW_INSTANCE, preset_show_cb);
    protocol_add_command(BUNDLE_ADD, bundle_add_cb);
    host_dispatch_register(&g_clap_backend);
    host_dispatch_register_curve(&g_clap_curve);
    host_dispatch_register_monitor_output(effects_monitor_output);
#ifdef HOST_DISPATCH_HAS_MONITOR_OUTPUT_OFF
    host_dispatch_register_monitor_output_off(effects_monitor_output_off);
#endif
    protocol_add_command(OMX_VERB_PIN_EXPECT_FMT, pin_expect_cb);
    protocol_add_command(OMX_VERB_CHAIN_EXPECT_FMT, chain_expect_cb);
    protocol_add_command(OMX_VERB_TRACK_INFO_FMT, track_info_cb);
    protocol_add_command(OMX_VERB_NODE_LABEL_FMT, node_label_cb);
    // ahead of the unsupported list, which answers them -902 for a host that has no patch property
    protocol_add_command(EFFECT_PATCH_SET, patch_set_cb);
    protocol_add_command(EFFECT_PATCH_GET, patch_get_cb);
    protocol_add_command(OMX_VERB_REMOTE_PAGES_FMT, remote_pages_cb);
    protocol_add_command(OMX_VERB_REMOTE_PAGE_GET_FMT, remote_page_get_cb);
    protocol_add_command(OMX_VERB_PROPERTY_LIST_FMT, property_list_cb);
    protocol_add_command(OMX_VERB_PROPERTY_INFO_FMT, property_info_cb);
    protocol_add_command(OMX_VERB_PROPERTY_GET_FMT, property_get_cb);
    protocol_add_command(OMX_VERB_PROPERTY_SET_FMT, property_set_cb);
    protocol_add_command(OMX_VERB_PARAM_INFO_FMT, param_info_cb);
    protocol_add_command(OMX_VERB_PIN_LAYOUT_FMT, pin_layout_cb);
    protocol_add_command(OMX_VERB_PRESET_LIST_FMT, preset_list_cb);
    protocol_add_command(OMX_VERB_PRESET_GET_FMT, preset_get_cb);
    protocol_add_command(OMX_VERB_CHAIN_FMT, chain_cb);
    protocol_add_command(OMX_VERB_CHAIN_PORTS_FMT, chain_ports_cb);
    protocol_add_command(OMX_VERB_AUDIO_PORTS_FMT, audio_ports_cb);
    protocol_add_command(SHOW_EXTERNAL_UI, show_external_ui_cb);
    protocol_add_command(OMX_VERB_HIDE_EXTERNAL_UI_FMT, hide_external_ui_cb);
    protocol_add_command(EFFECT_SET_BPM, set_bpm_cb);
    protocol_add_command(EFFECT_SET_BPB, set_bpb_cb);
    protocol_add_command(TRANSPORT, transport_cb);
    protocol_add_command(TRANSPORT_SYNC, transport_sync_cb);
    // mod-host's verbs this host does not answer, -902 each: the protocol library's list, registered after every verb
    // this host answers, so its entries under those are never reached; and preset_show's instance form beside them
    protocol_add_command(PRESET_SHOW_INSTANCE, host_dispatch_unsupported_cb);
    host_dispatch_register_unsupported();
    protocol_add_command(CPU_LOAD, cpu_load_cb);
    protocol_add_command(OMX_VERB_IDLE_HOLD_FMT, idle_hold_cb);
    protocol_add_command(OMX_VERB_NOTE_DROPS_FMT, note_drops_cb);
    protocol_add_command(OMX_VERB_NOTE_INPUT_FMT, note_input_cb);
    protocol_add_command(OMX_VERB_NOTE_ON_FMT, note_cb);
    protocol_add_command(OMX_VERB_NOTE_OFF_FMT, note_cb);
    protocol_add_command(OMX_VERB_ALL_NOTES_OFF_FMT, note_cb);
    protocol_add_command(OMX_VERB_NOTE_OUT_DROPS_FMT, note_out_drops_cb);
    protocol_add_command(HELP, help_cb);
    protocol_add_command(QUIT, quit_cb);

    if (effects_init() != SUCCESS)
        return -1;

    if (socket_start(socket_port, feedback_port, SOCKET_MSG_BUFFER_SIZE) < 0)
        return -1;

    socket_set_receive_cb(receive_cb);
    socket_set_idle_cb(idle_cb);
    // woken by work, never by a clock (docs/control-loop.md): the library's wake, made before the first instance so every
    // descriptor a plugin registers joins it, and the host's deadlines. Without it, the interval of old
    wake = omx_clap_host_wake_fd();
    if (wake >= 0)
        socket_set_wake(wake, effects_next_due_ms);
    else
    {
        fprintf(stderr, "the control loop's wake cannot be made: it ticks every %d ms\n", IDLE_INTERVAL_MS);
        socket_set_idle_interval(IDLE_INTERVAL_MS);
    }
    OMXC_POST(wake < 0 || omx_clap_host_wake_fd() == wake);
    return 0;
}


/*
************************************************************************************************************************
*           MAIN FUNCTION
************************************************************************************************************************
*/

/** The host: the options read, HOME given from passwd when the environment holds none (home_env.h), then the control
 * socket served until a terminate, an interrupt, a hangup or quit.
 * PRE: `argv` holds `argc` arguments, argv[0] the program (asserted).
 * POST: 0 with the loop ended and every instance and JACK client gone; an option refused, a HOME passwd cannot give or
 *       a host that cannot start exits EXIT_FAILURE before the loop, and one whose plugin does not return END_LIMIT_S
 *       after it was told to end; --help, --version and --capabilities exit 0. */
int main(int argc, char **argv)
{
    static struct option long_options[] = {
        {"nofork", no_argument, 0, 'n'},
        {"verbose", no_argument, 0, 'v'},
        {"socket-port", required_argument, 0, 'p'},
        {"feedback-port", required_argument, 0, 'f'},
        {"state-root", required_argument, 0, 's'},
        {"follow-jack-transport", no_argument, 0, 't'},
        {"channels", required_argument, 0, 'c'},
        {"idle-hold", required_argument, 0, 'i'},
        {"show-ui", no_argument, 0, 'S'},
        {"thread-pool", required_argument, 0, 'T'},
        {"ump-input", required_argument, 0, 'U'},
        {"version", no_argument, 0, 'V'},
        {"capabilities", no_argument, 0, 'C'},
        {"help", no_argument, 0, 'h'},
        {0, 0, 0, 0}
    };

    int opt, opt_index = 0;
    int nofork = 0, verbose = 0;
    int socket_port = SOCKET_DEFAULT_PORT, feedback_port = 0;
    struct sigaction sig;

    assert(argc >= 1 && argv && argv[0]);
    /* no plugin is loaded before this: with no display, Qt is given one that needs none, so a Qt-linked plugin
     * (synthv1) does not abort as it is instantiated; a platform the user set is kept */
    phd_headless_qt();
    /* the MIDI 2.0 input's mode: the environment's (how plugin-hostd's workers get it), which --ump-input overrides */
    {
        const char *env = getenv(UMP_INPUT_ENV);
        int mode;

        if (env && *env)
        {
            if (!ump_input_word(env, &mode))
            {
                fprintf(stderr, UMP_INPUT_ENV "=%s: the UMP input is off, alsa or jack\n", env);
                exit(EXIT_FAILURE);
            }
            effects_set_ump_input(mode);
        }
    }
    while ((opt = getopt_long(argc, argv, "nvp:f:s:tc:i:SVh", long_options, &opt_index)) != -1)
    {
        switch (opt)
        {
            case 'n':
                nofork = 1;
                break;

            case 'v':
                verbose = 1;
                nofork = 1;
                break;

            case 'p':
                socket_port = atoi(optarg);
                break;

            case 'f':
                feedback_port = atoi(optarg);
                break;

            case 's':
                effects_set_state_root(optarg);
                break;

            case 't':
                effects_follow_jack_transport(1);
                break;

            case 'c':
                if (strcmp(optarg, "1") != 0 && strcmp(optarg, "2") != 0)
                {
                    fprintf(stderr, "-c %s: the lane is 1 or 2 channels\n", optarg);
                    exit(EXIT_FAILURE);
                }
                effects_set_lane_channels((uint32_t)atoi(optarg));
                break;

            case 'i':
            {
                int32_t target;

                if (!effects_idle_hold_word(optarg, &target))
                {
                    fprintf(stderr, "-i %s: the idle hold is off, or a latency in microseconds (0 for no idle state)\n", optarg);
                    exit(EXIT_FAILURE);
                }
                effects_set_idle_hold(target);
                break;
            }

            case 'S':
                effects_show_ui_at_add(1);
                break;

            case 'T':
            {
                int mode;

                if (!effects_thread_pool_word(optarg, &mode))
                {
                    fprintf(stderr, "--thread-pool=%s: the thread pool is qualified, off or on\n", optarg);
                    exit(EXIT_FAILURE);
                }
                effects_set_thread_pool(mode);
                break;
            }

            case 'U':
            {
                int mode;

                if (!ump_input_word(optarg, &mode))
                {
                    fprintf(stderr, "--ump-input=%s: the UMP input is off, alsa or jack\n", optarg);
                    exit(EXIT_FAILURE);
                }
                effects_set_ump_input(mode);
                break;
            }

            case 'V':
                printf("%s version: %s\n", argv[0], VERSION);
                exit(EXIT_SUCCESS);
                break;

            case 'C':
                /* what a planner may ask of this host, one word a line, read instead of a version:
                 * chain_expect     a member joins a chain with no JACK client of its own (add ... chain_expect)
                 * mono_in_stereo   a member of 1 channel in and out runs inside a stereo chain, its input the
                 *                  mean of both channels and its output given to both (docs/chain.md)
                 * mixed_width      members of any widths share a chain: each width change between neighbours is
                 *                  matched (a mono output to both channels, a stereo output folded into a mono input,
                 *                  (L+R)/2), and the chain's output is as wide as its last member's (docs/chain.md)
                 * chain_members=N  a chain holds at most N members, OMX_CLAP_CHAIN_MEMBERS_MAX; the next one is
                 *                  refused, so a planner opens another chain there (plugin-hostd#390)
                 * member_ports     a chain may give each member JACK ports of its own on one client, the links between
                 *                  them its order (chain_ports, docs/chain.md) */
                printf("chain_expect\nmono_in_stereo\nmixed_width\nchain_members=%u\nmember_ports\n", (unsigned)OMX_CLAP_CHAIN_MEMBERS_MAX);
                exit(EXIT_SUCCESS);
                break;

            case '?':
                /* getopt said which option it did not know: an error, never a host started on the rest */
                fprintf(stderr, "Try '%s --help'.\n", argv[0]);
                exit(EXIT_FAILURE);

            case 'h':
                printf(
                    "Usage: %s [-vhtS] [-p <port>] [-f <port>] [-s <dir>] [-c <channels>] [-i <off|us>]\n"
                    "       [--thread-pool=<qualified|off|on>] [--ump-input=<off|alsa|jack>]\n"
                    "  -v, --verbose                  verbose messages\n"
                    "  -p, --socket-port=<port>       socket port definition\n"
                    "  -f, --feedback-port=<port>     feedback port definition\n"
                    "  -s, --state-root=<dir>         where LV2 plugins make their state files\n"
                    "                                 (default $XDG_STATE_HOME/omx-clap-host)\n"
                    "  -t, --follow-jack-transport    hand every plugin the JACK transport\n"
                    "  -c, --channels=<channels>      the lane's width, 1 or 2 (default 2): asked of a plugin\n"
                    "                                 that offers layouts\n"
                    "  -i, --idle-hold=<off|us>       what /dev/cpu_dma_latency is held at while a plugin is\n"
                    "                                 active: microseconds (default 10, C1 only; 0 no idle\n"
                    "                                 state) or off; the idle_hold command changes it later\n"
                    "  -S, --show-ui                  show each plugin's own window at its add,\n"
                    "                                 over Wayland first, then X11; show_external_ui and\n"
                    "                                 hide_external_ui do it later\n"
                    "      --thread-pool=<mode>       which plugins run their clap.thread-pool tasks on helper\n"
                    "                                 threads, one per core of the affinity mask but one:\n"
                    "                                 qualified (default: those whose qualification grants\n"
                    "                                 it; none is granted on this command line yet, so all\n"
                    "                                 run serial), on (every plugin that asks) or off\n"
                    "      --ump-input=<mode>         where each instance's notes come from, one place only:\n"
                    "                                 off (default: midi_in, MIDI 1.0), alsa (a port of its\n"
                    "                                 own on the host's ALSA sequencer client in UMP MIDI 2.0\n"
                    "                                 mode; no midi_in is made) or jack (midi_in of PipeWire's\n"
                    "                                 raw UMP type); note_input answers which; the default is\n"
                    "                                 $" UMP_INPUT_ENV "\n"
                    "  -n, --nofork                   run in nonforking mode\n"
                    "  -V, --version                  print program version and exit\n"
                    "      --capabilities             print what a planner may ask of this host, one word a\n"
                    "                                 line (chain_expect, mono_in_stereo, mixed_width,\n"
                    "                                 chain_members=<the most members of a chain>,\n"
                    "                                 member_ports), and exit\n"
                    "  -h, --help                     print this help and exit\n"
                    "A crash ends the host without a core dump; " QUIET_DEATH_KEEP_CORES_ENV "=1 keeps it.\n"
                    "$" PATH_ROOTS_ENV ": the data roots an LV2 state names a file by, one <name>=<directory> a line;\n"
                    "a file under one is saved as <name>/<path>, and found again under the root as it is at the load.\n",
                argv[0]);
                exit(EXIT_SUCCESS);
        }
    }

    /* before any plugin is loaded, and before the fork so a refusal reaches whoever started the host: a HOME unset or
     * empty is set from the user's passwd entry (one line says so), for every plugin alike (home_env.h, #357) */
    if (home_env_fill(stderr) == HOME_ENV_REFUSED)
        exit(EXIT_FAILURE);

    if (! nofork)
    {
        int pid = fork();
        if (pid != 0)
        {
            FILE *fd;

            printf("Forking... child PID: %d\n", pid);

            fd = fopen(PID_FILE, "w");
            if (fd == NULL)
            {
                fprintf(stderr, "can't open PID File\n");
            }
            else
            {
                fprintf(fd, "%d\n", pid);
                fclose(fd);
            }
            exit(EXIT_SUCCESS);
        }
    }

    // a plugin that crashes takes the host down at once, not after its core dump (quiet_death.h)
    quiet_death_install();

    if (host_init(socket_port, feedback_port) != 0)
        exit(EXIT_FAILURE);

    // before the handlers, so a signal that comes first ends the loop before it starts
    atomic_store(&running, 1);
    memset(&sig, 0, sizeof(sig));
    sig.sa_handler = term_signal;
    sig.sa_flags   = SA_RESTART;
    sigemptyset(&sig.sa_mask);
    sigaction(SIGTERM, &sig, NULL);
    sigaction(SIGINT, &sig, NULL);
    // a hangup ends the host as a terminate does: the default action would kill it with its JACK clients still open
    sigaction(SIGHUP, &sig, NULL);
    sig.sa_handler = end_late;
    sigaction(SIGALRM, &sig, NULL);

    protocol_verbose(verbose);

    printf("omx-clap-host ready!\n");
    fflush(stdout);

    while (atomic_load(&running)) socket_run(0);

    finish();
    effects_finish();
    protocol_remove_commands();

    // omx-contract: atomic read: finish writes only 0, on any thread; the one 1 is this thread's, before the loop above
    assert(!atomic_load(&running));
    return 0;
}
