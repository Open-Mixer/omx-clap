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
* The grammar of the verbs omx-clap-host answers, declared by plugin-hostd-protocol's domain plugin-hostd-protocol (its shared
* and clap-host verbs), over that package's renders: a verb's word and format are the OMX_VERB_ macros of
* <plugin-hostd-protocol/host_verbs.h>, a strip kind and a feedback event the words of its domain host in
* <plugin-hostd-protocol/vocabulary.h>. What
* the declaration states in prose of a string word, a colour and a strip kind is checked by phd_track_info_valid of
* <plugin-hostd-protocol/surface.h>; a note's ranges are checked here, and the refusal numbers the
* host answers past mod-host's are named here, each the resp of the HOST_REPLY_CODES code its name spells
* (tests/host-verbs-check.sh holds them to the declaration).
*
************************************************************************************************************************
*/

#ifndef HOST_VERBS_H
#define HOST_VERBS_H


/*
************************************************************************************************************************
*           INCLUDE FILES
************************************************************************************************************************
*/

#include <string.h>
#include <clap/string-sizes.h>
#include <clap/ext/remote-controls.h>

#include <plugin-hostd-protocol/host_verbs.h>
#include <plugin-hostd-protocol/vocabulary.h>


/*
************************************************************************************************************************
*           DEFINES
************************************************************************************************************************
*/

/* the third word of chain_ports, the one form there is: each member of the chain has ports of its own */
#define HOST_CHAIN_PORTS_MEMBER     "member"
/* the word for what is not there: no colour in track_info, an empty slot of remote_page_get, no note input */
#define HOST_WORD_NONE          "-"
/* the load keys preset_get gives besides an LV2 preset's URI: a preset of a PLUGIN location, and of a FILE location
 * (file:<path>, or file:<path>#<key> inside a container); docs/presets.md */
#define HOST_PRESET_KEY_PLUGIN  "plugin:"
#define HOST_PRESET_KEY_FILE    "file:"
/* the longest string word, in bytes: a CLAP name without its terminator */
#define HOST_STRING_MAX         (CLAP_NAME_SIZE - 1)
/* a note's words: MIDI's ranges */
#define HOST_NOTE_CHANNEL_MAX   15
#define HOST_NOTE_KEY_MAX       127
#define HOST_NOTE_VELOCITY_MAX  127
/* the feedback line of a plugin that changed its pages, with the instance number */
#define HOST_EVENT_REMOTE_PAGES_CHANGED_FMT OMX_HOST_EVENTS_REMOTE_PAGES_CHANGED " %d"
/* the feedback line of the worker's xrun count since its start: no instance number, the count is the worker's */
#define HOST_EVENT_XRUNS_FMT OMX_HOST_EVENTS_XRUNS " %llu"
/* the feedback line of a plugin that returned with a callee-saved register changed, once per instance: the instance, the
 * mask (OMX_ABI_* bits), the registers' names joined by commas, the plugin function and the block (include/omx-clap/abi_guard.h) */
#define HOST_EVENT_ABI_CLOBBER_FMT OMX_HOST_EVENTS_ABI_CLOBBER " %d %#x %s %s %llu"

/* the fields of a reply as its builder writes them, typed where the reply is: OMX_CLAP_REPLIES of
 * contract.d/omx-clap/omx-clap.json (idle_hold), or plugin-hostd-protocol's table, its reply_forms (every other verb
 * registered here whose reply has fields): HOST_FIELDS_<VERB>(X) is a row X(name, conversion) per field, the declared
 * name in the declared order,
 * and HOST_FIELDS_FMT(HOST_FIELDS_<VERB>) the reply's format, resp 0 and one conversion per field
 * (tests/host-replies-check.py holds the names and conversions to the declaration) */
#define HOST_FIELDS_FMT_ONE(name, conversion) " " conversion
#define HOST_FIELDS_FMT(fields) "resp 0" fields(HOST_FIELDS_FMT_ONE)
#define HOST_FIELDS_NOTE_INPUT(X) X(port, "%s")
#define HOST_FIELDS_IDLE_HOLD(X) X(target, "%s") X(held, "%s") X(aggregate, "%s") X(active, "%u") X(code, "%s")
#define HOST_FIELDS_NOTE_DROPS(X) X(notes, "%u") X(releases, "%u") X(sysex, "%u") X(unmappable, "%u")
#define HOST_FIELDS_NOTE_OUT_DROPS(X) X(dropped, "%u") X(unmapped, "%u") X(midi_out_full, "%u")
#define HOST_FIELDS_PROPERTY_INFO(X) X(symbol, "%s") X(kind, "%s") X(access, "%s") X(name, "%s")
#define HOST_FIELDS_PROPERTY_GET(X) X(value, "%s")
#define HOST_FIELDS_PIN_LAYOUT(X) X(layout, "%s")
#define HOST_FIELDS_PRESET_GET(X) X(load_key, "%s") X(name, "%s")
#define HOST_FIELDS_PRESET_SHOW(X) X(json, "%s")


/*
************************************************************************************************************************
*           INLINE FUNCTIONS
************************************************************************************************************************
*/

/* whether word is a whole number from lo to hi, in decimal with no sign but a leading '-' ('-0' is not a number: zero
 * has one spelling) */
static inline int host_number_in(const char *word, int lo, int hi)
{
    long v = 0;
    int n = word[0] == '-' ? 1 : 0;

    if (!word[n])
        return 0;
    for (; word[n]; n++)
    {
        if (word[n] < '0' || word[n] > '9' || v > 100000)
            return 0;
        v = v * 10 + (word[n] - '0');
    }
    if (word[0] == '-')
    {
        if (v == 0)
            return 0;
        v = -v;
    }
    return v >= lo && v <= hi;
}

/* whether the words of a note verb's line, the verb first, are its grammar; 0 for a line of another verb */
static inline int host_note_valid(char *const *word, int count)
{
    int on = !strcmp(word[0], OMX_VERB_NOTE_ON);

    if (count < 2 || !host_number_in(word[1], 0, 1 << 20))
        return 0;
    if (on || !strcmp(word[0], OMX_VERB_NOTE_OFF))
        return count == 5 && host_number_in(word[2], 0, HOST_NOTE_CHANNEL_MAX) && host_number_in(word[3], 0, HOST_NOTE_KEY_MAX) &&
               host_number_in(word[4], on ? 1 : 0, HOST_NOTE_VELOCITY_MAX);
    if (!strcmp(word[0], OMX_VERB_ALL_NOTES_OFF) || !strcmp(word[0], OMX_VERB_NOTE_INPUT))
        return count == 2;
    return 0;
}


/*
************************************************************************************************************************
*           END HEADER
************************************************************************************************************************
*/

#endif
