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
/* The words of the host's own verbs are plugin-hostd-protocol's: what track_info's name and node_label's label accept
 * (phd_track_info_valid, phd_utf8_valid), and the quoted words of the replies, which strarr_split reads back byte for
 * byte (phd_word_quoted). Through the host's own main.c and effects.c (this file includes both); JACK is not needed: a
 * track_info whose words are its grammar is answered for the instance that is not there, any other as refused. */

#include "../src/effects.c"
#define main host_main
#include "../src/main.c"
#undef main
#include "test_instances.h"
#include "test_util.h"

TEST_INSTANCES

/* the node of a label is not named: there is no server */
char *jack_client_get_uuid(jack_client_t *client)
{
    (void)client;
    return NULL;
}

char *jack_get_uuid_for_client_name(jack_client_t *client, const char *name)
{
    (void)client;
    (void)name;
    return NULL;
}

/* the resp of track_info for an instance that is not there */
static int track_info(const char *name)
{
    char verb[] = "track_info", id[] = "7", color[] = "-", word[64], *list[] = { verb, id, word, color, NULL };
    proto_t proto = { 0 };
    int resp = 0;

    snprintf(word, sizeof(word), "%s", name);
    proto.list = list;
    proto.list_count = 4;
    track_info_cb(&proto);
    if (!proto.response || sscanf(proto.response, "resp %d", &resp) != 1)
        resp = 1;
    free(proto.response);
    return resp;
}

/* whether `line` is `count` words, the one at `at` being `want` */
static int reads_back(const char *line, unsigned count, unsigned at, const char *want)
{
    char *copy = strdup(line), **words = strarr_split(copy);
    const int ok = words && strarr_length(words) == count && strcmp(words[at], want) == 0;

    free(words);
    free(copy);
    return ok;
}

static void names(void)
{
    static const char *const good[] = { "Bateria", "Veu \xc3\xa0\xc3\xa9\xc3\xb1", "\xc2\xa0", "a\xc2\xa0" "b", "\xe9\xbc\x93", "" };
    static const char *const bad[] = { "a\x7f", "\xc2\x80", "a\xc2\x9f" "b", "\xc2\x85", "a\tb", "\x1f", "\xc3", "\xed\xa0\x80" };
    size_t i;

    for (i = 0; i < sizeof(good) / sizeof(*good); i++)
        CHECK(track_info(good[i]) == ERR_INSTANCE_NON_EXISTS, "track_info takes the name %zu of the good ones", i);
    for (i = 0; i < sizeof(bad) / sizeof(*bad); i++)
        CHECK(track_info(bad[i]) == ERR_INVALID_OPERATION, "track_info refuses the name %zu of the bad ones", i);
}

/* a label is any UTF-8 of PHD_NODE_LABEL_MAX bytes: the grammar of a name is not a label's */
static void labels(void)
{
    static int dummy;
    effect_t *effect = &g_effects[3];

    // an instance with a client has that client's name
    snprintf(effect->client_name, sizeof(effect->client_name), "effect_3");
    effect->jack_client = (jack_client_t *)&dummy;
    CHECK(effects_node_label(3, "\xc3\x28") == OMX_REPLY_PLUGIN_HOSTD_LABEL_INVALID_RESP, "a label that is not UTF-8 is refused");
    CHECK(effects_node_label(3, "a\x7f") == SUCCESS && strcmp(effect->node_label, "a\x7f") == 0, "a label with U+007F is taken: only UTF-8 and the length are declared");
    effect->jack_client = NULL;
}

static void quoted_words(void)
{
    static const char *const text[] = { "a", "", "a b", "\\", "\"", "\\\"", "a \\", "C:\\x \"y\"\\", "\\\\\" \\" };
    char word[2 * HOST_STRING_MAX + 3], line[4 * HOST_STRING_MAX], *record;
    struct layout_port_text port = { .is_input = true, .aux = LAYOUT_PORT_MAIN, .channels = 2, .kind = "stereo" };
    char whole[HOST_STRING_MAX + 40];
    size_t i, size;
    FILE *out;

    for (i = 0; i < sizeof(text) / sizeof(*text); i++)
    {
        quoted(word, sizeof(word), text[i]);
        snprintf(line, sizeof(line), "resp 0 %s end", word);
        CHECK(reads_back(line, 4, 2, text[i]), "a plugin's name %zu is read back from its reply: %s", i, line);

        port.name = text[i];
        record = NULL;
        out = open_memstream(&record, &size);
        layout_port_text(out, &port, 0);
        fclose(out);
        CHECK(reads_back(record, 6, 5, text[i]), "a port's name %zu is read back from its line: %s", i, record);
        free(record);
    }
    /* a control character is written as a space, and a long name is cut at a whole character */
    quoted(word, sizeof(word), "a\tb");
    CHECK(strcmp(word, "\"a b\"") == 0, "a tab in a plugin's name is a space: %s", word);
    memset(whole, '\\', sizeof(whole));
    memcpy(whole + HOST_STRING_MAX - 1, "\xc3\xa9", 3);
    quoted(word, sizeof(word), whole);
    CHECK(strlen(word) == 2 * (HOST_STRING_MAX - 1) + 2 && word[strlen(word) - 1] == '"', "a name of backslashes is cut before the character that does not fit");
}

/* help writes the commands' text and answers nothing: the line has no reply to free */
static void help_has_no_reply(void)
{
    char verb[] = "help", *list[] = { verb, NULL };
    proto_t proto = { 0 };

    proto.list = list;
    proto.list_count = 1;
    help_cb(&proto);
    CHECK(proto.response == NULL, "help sets no reply");
}

int main(void)
{
    names();
    labels();
    quoted_words();
    help_has_no_reply();
    printf("%d failure(s)\n", g_failures);
    return g_failures != 0;
}
