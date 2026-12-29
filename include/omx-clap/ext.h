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
 * @brief The OpenMixer CLAP extension: declaration. */

/*
************************************************************************************************************************
*
* The openmixer vendor extension of a CLAP plugin, served by get_extension like any CLAP extension: a plugin that
* offers it stays a valid CLAP plugin for a host that never asks. It is an exact C structure. What CLAP covers is read
* through CLAP: a plugin's meters are clap.meters/1 (docs/meters.md) and the gain adjustment of a dynamics plugin is
* clap.gain-adjustment-metering/0.
*
* Header only: nothing here is exported by libomx-clap, which declares it for the plugins and hosts that use it.
*
************************************************************************************************************************
*/

#ifndef OMX_CLAP_EXT_H
#define OMX_CLAP_EXT_H


/*
************************************************************************************************************************
*           INCLUDE FILES
************************************************************************************************************************
*/

#include <stdbool.h>
#include <stdint.h>

#include <clap/plugin.h>
#include <clap/string-sizes.h>
#include <omx-clap/param_scales.h>
#include <omx-clap/param_units.h>
#include <omx-panel/codes.h>

#ifdef __cplusplus
extern "C" {
#endif


/*
************************************************************************************************************************
*           org.openmixer.declaration/1
************************************************************************************************************************
*/

/** The declaration extension id. */
static const char OMX_CLAP_EXT_DECLARATION[] = "org.openmixer.declaration/1";

/** The org.openmixer.declaration/1 extension a plugin offers. */
typedef struct omx_clap_plugin_declaration
{
    /** [thread-safe] The expression of the openmixer core the parameters were generated from. */
    const char *(CLAP_ABI *source)(const clap_plugin_t *plugin);

    /** [thread-safe] Lowercase hex SHA-256 of the resolved parameter list (symbol, unit, min, max, default, flags, in id
     * order): a host compares it with the one it runs and refuses a plugin whose parameters are stale. */
    const char *(CLAP_ABI *digest)(const clap_plugin_t *plugin);
} omx_clap_plugin_declaration_t;


/*
************************************************************************************************************************
*           org.openmixer.param-contract/1
************************************************************************************************************************
*/

/*
 * What a plugin says about each parameter beyond clap_param_info: a symbol stable across versions, the unit of its plain
 * value, how the value maps to a control's travel and the quantum the plugin resolves, then the contract's version. omx-plugins' faces serve it from their include/omx_param_contract.h, whose structures have this
 * layout under other names, so a face may include both.
 *
 * The canonical serialisation, whose lowercase hex SHA-256 is the fingerprint: UTF-8, an LF after every line; the
 * extension id on the first line, then one line per parameter by ascending id, TAB-separated:
 *   id symbol unit scale min max default step flags
 * id in decimal; unit and scale by name; min, max and default as get_info gives them and step as the contract does, each
 * the shortest decimal that reads back to the same double, in ECMAScript's Number.prototype.toString form, -0 written 0;
 * flags in lowercase hex, no prefix, of get_info's flags & (IS_STEPPED | IS_PERIODIC | IS_READONLY | IS_BYPASS |
 * IS_ENUM). The name and the module are display text, not serialised. The plugin's own bypass is a parameter like any
 * other: symbol bypass, unit none, scale stepped.
 *
 * A host trusts a contract whole or not at all: every id clap.params lists has exactly one entry and no two entries share
 * a symbol (R1); symbols, units, scales, bounds and steps are well formed (R2); the contract is the same after
 * params.rescan (R3); the fingerprint the host computes is the one stated (R4); the migration steps are well formed
 * (R5). libomx-clap's omx_clap_host_param_contract says which rule a plugin broke.
 */

/** The param-contract extension id. */
static const char OMX_CLAP_EXT_PARAM_CONTRACT[] = "org.openmixer.param-contract/1";

/** A contract symbol: [A-Za-z_][A-Za-z0-9_]*, at most 63 bytes and the NUL. */
#define OMX_CLAP_PARAM_CONTRACT_SYMBOL_SIZE 64

/** The units, X(code, name): 1..24 are LV2's units one to one, named by their local name in units.ttl; 0x100 on is the
 * vendor block, append only. The name is the word the canonical serialisation and plugin-hostd's param_info write. The
 * table is OMX_PARAM_UNITS ("omx-clap/param_units.h", the render of the OMX_PARAM_CONTRACT_UNITS
 * sheet, the codes unsigned); this header names it and spells no row of its own. */
#define OMX_CLAP_PARAM_UNITS(X) OMX_PARAM_UNITS(X)

/** The scales, X(code, name): linear (the value is linear in position), log (geometric in position, both bounds
 * positive), stepped (the whole numbers from min to max, CLAP_PARAM_IS_STEPPED, step 1). The table is
 * OMX_CLAP_PARAM_SCALES("omx-clap/param_scales.h", the render of the omx-clap-scale domain): the code is this extension's, the
 * name a standard scale id of omx-contract's PARAM_SCALES, and this header spells no row of its own. */

/** One parameter's contract, as the plugin's get fills it. */
typedef struct omx_clap_param_contract_entry
{
    clap_id param_id;  ///< the params id this entry describes
    char symbol[OMX_CLAP_PARAM_CONTRACT_SYMBOL_SIZE];  ///< stable across versions; survives id and name changes
    uint32_t unit;  ///< an OMX_CLAP_PARAM_UNITS code
    uint32_t scale;  ///< an OMX_CLAP_PARAM_SCALES code
    double step;  ///< the plain-unit quantum the plugin resolves: 0 continuous, 1 for a stepped scale
} omx_clap_param_contract_entry_t;

/** The org.openmixer.param-contract/1 extension a plugin offers. */
typedef struct omx_clap_plugin_param_contract_ext
{
    /** [thread-safe] The contract version: 1 at first publication, + 1 per contract change. */
    uint32_t (CLAP_ABI *version)(const clap_plugin_t *plugin);

    /** [thread-safe] Lowercase hex SHA-256 of the canonical serialisation, 64 characters and the NUL. */
    const char *(CLAP_ABI *fingerprint)(const clap_plugin_t *plugin);

    /** [main-thread] Fills `*entry` for a parameter id clap.params lists; false for an id it does not know. */
    bool (CLAP_ABI *get)(const clap_plugin_t *plugin, clap_id param_id, omx_clap_param_contract_entry_t *entry);
} omx_clap_plugin_param_contract_ext_t;


/*
************************************************************************************************************************
*           org.openmixer.panel-description/1
************************************************************************************************************************
*/

/*
 * The panel a plugin publishes: its family, its sections in order, each control's parameter, section, widget, label and
 * visibility rule, the roles its parameters play in the family, the displays drawn over a section and the per-placement
 * defaults. Units, travels, scales and enumeration labels are the parameters' own and are not restated. omx-clap
 * owns this layout: tests/panel_abi_test.c pins the size and every member's offset of the structures below, and
 * omx-plugins holds its include/omx_panel_description.h, which its faces serve it from, to this installed header (its
 * make panel-abi), so a face may include both. Nothing here reads omx-plugins. The fingerprint is the lowercase hex
 * SHA-256 of the canonical serialisation omx-plugins' tools/panel-description.mjs writes.
 *
 * The host walks five tables, each by count and get, in their published order.
 */

/** The panel-description extension id. */
static const char OMX_CLAP_EXT_PANEL_DESCRIPTION[] = "org.openmixer.panel-description/1";

/** A key (a section key, a label key, a role): [a-z][a-z0-9_]*(\.[a-z0-9_]+)*, at most 63 bytes and the NUL. */
#define OMX_CLAP_PANEL_DESCRIPTION_KEY_SIZE 64
/** A fallback label, CLAP_NAME_SIZE. */
#define OMX_CLAP_PANEL_DESCRIPTION_NAME_SIZE CLAP_NAME_SIZE
/**
 * The most entries a host reads from one table. omx-plugins' layout holds a panel to 64 sections and 256 controls, and
 * the roles, displays and placement defaults follow the controls; 4096 leaves every table room past that and keeps the
 * rows a host reserves for the count the plugin answers within 1.5 MiB at the largest structure, the section's 384 bytes. A host
 * refuses a table whose count is past it and reads none of its entries.
 */
#define OMX_CLAP_PANEL_DESCRIPTION_MAX_ENTRIES 4096u

/*
 * The codes. The tables are this extension's own and declared here, X(code, name, enumerator). The words of the
 * families, widgets, display sources and placements are omx-panel's: its panel domain, rendered as omx-panel/codes.h
 * (omx-panel-contract), and the four lists below are its X-macros, X(code, WORD): the code the panel domain gives the
 * word and the word as the header spells it, upper case, which is also the enumerator after the prefixes OMX_CLAP_FAMILY_,
 * OMX_CLAP_WIDGET_, OMX_CLAP_DISPLAY_FROM_ and OMX_CLAP_PLACEMENT_. The word as a plugin and the scan write it is the same
 * word in lower case ("gain_adjustment"). This header spells none of them.
 */
/** The tables, in the order a host walks them. */
#define OMX_CLAP_PANEL_TABLES(X) \
    X(0, "sections", SECTIONS) X(1, "controls", CONTROLS) X(2, "roles", ROLES) X(3, "displays", DISPLAYS) \
    X(4, "placement_defaults", PLACEMENT_DEFAULTS)

/** The families: which house view can draw the plugin and which roles it may bind. Append only: omx-panel's PANEL_FAMILIES. */
#define OMX_CLAP_PANEL_FAMILIES(X) OMX_PANEL_FAMILIES(X)

/** The widgets: auto leaves the widget to the host, from the parameter. omx-panel's PANEL_WIDGETS. */
#define OMX_CLAP_PANEL_WIDGETS(X) OMX_PANEL_WIDGETS(X)

/** Where a display's data comes from. omx-panel's PANEL_DISPLAY_SOURCES. */
#define OMX_CLAP_PANEL_DISPLAY_SOURCES(X) OMX_PANEL_DISPLAY_SOURCES(X)

/** Where an instance sits: the clap.track-info/1 flags read as one value. omx-panel's PANEL_PLACEMENTS. */
#define OMX_CLAP_PANEL_PLACEMENTS(X) OMX_PANEL_PLACEMENTS(X)

/** A section, in the order the panel draws them. */
typedef struct omx_clap_panel_description_section
{
    char key[OMX_CLAP_PANEL_DESCRIPTION_KEY_SIZE];  ///< the section's key
    char label_key[OMX_CLAP_PANEL_DESCRIPTION_KEY_SIZE];  ///< the key its label is translated by
    char label[OMX_CLAP_PANEL_DESCRIPTION_NAME_SIZE];  ///< the fallback text, not fingerprinted
} omx_clap_panel_description_section_t;

/** A control: one parameter drawn in one section. */
typedef struct omx_clap_panel_description_control
{
    clap_id param_id;  ///< the params id it draws
    uint32_t section;  ///< an index into the sections
    uint32_t widget;  ///< an OMX_CLAP_PANEL_WIDGETS code
    char label_key[OMX_CLAP_PANEL_DESCRIPTION_KEY_SIZE];  ///< the key its label is translated by
    char label[OMX_CLAP_PANEL_DESCRIPTION_NAME_SIZE];  ///< the fallback text
    clap_id visible_param_id;  ///< the parameter its visibility follows, CLAP_INVALID_ID when always visible
    uint64_t visible_mask;  ///< bit v set: shown while visible_param_id's value is v
} omx_clap_panel_description_control_t;

/** A role a parameter plays in the family. */
typedef struct omx_clap_panel_description_role
{
    char role[OMX_CLAP_PANEL_DESCRIPTION_KEY_SIZE];  ///< the role's name
    uint32_t index;  ///< 0 unless the role repeats (an EQ band)
    clap_id param_id;  ///< the parameter that plays it
} omx_clap_panel_description_role_t;

/** A display drawn over a section. */
typedef struct omx_clap_panel_description_display
{
    uint32_t kind;  ///< a display kind code; omx-panel owns the words and their codes (its `panel` domain), this tree carries the number
    uint32_t section;  ///< an index into the sections
    uint32_t source;  ///< an OMX_CLAP_PANEL_DISPLAY_SOURCES code
    uint32_t meter_ids[2];  ///< the clap.meters/1 ids it reads, CLAP_INVALID_ID for none
    uint32_t curve_index;  ///< the clap.mini-curve-display/3 curve it reads
    clap_id floor_param_id;  ///< the parameter that sets its floor, CLAP_INVALID_ID for none
    double floor_db;  ///< its floor when no parameter sets it
    char label_key[OMX_CLAP_PANEL_DESCRIPTION_KEY_SIZE];  ///< the key its label is translated by
    char label[OMX_CLAP_PANEL_DESCRIPTION_NAME_SIZE];  ///< the fallback text
} omx_clap_panel_description_display_t;

/** A parameter's come-up value in a placement other than insert. */
typedef struct omx_clap_panel_description_default
{
    uint32_t placement;  ///< an OMX_CLAP_PANEL_PLACEMENTS code, never insert
    clap_id param_id;  ///< the parameter
    double value;  ///< its plain value, in the parameter's unit
} omx_clap_panel_description_default_t;

/** The org.openmixer.panel-description/1 extension a plugin offers. */
typedef struct omx_clap_plugin_panel_description_ext
{
    /** [thread-safe] Lowercase hex SHA-256 of the canonical serialisation, 64 characters and the NUL. */
    const char *(CLAP_ABI *fingerprint)(const clap_plugin_t *plugin);

    /** [main-thread] An OMX_CLAP_PANEL_FAMILIES code. */
    uint32_t (CLAP_ABI *family)(const clap_plugin_t *plugin);

    /** [main-thread] The entries of one table (an OMX_CLAP_PANEL_TABLES code); 0 for an unknown table. */
    uint32_t (CLAP_ABI *count)(const clap_plugin_t *plugin, uint32_t table);

    /** [main-thread] Fills `*out`, the structure of that table, for index < count; false past the end or for an unknown
     * table. */
    bool (CLAP_ABI *get)(const clap_plugin_t *plugin, uint32_t table, uint32_t index, void *out);
} omx_clap_plugin_panel_description_ext_t;


/*
************************************************************************************************************************
*           org.openmixer.control-layout.draft/1
************************************************************************************************************************
*/

/*
 * The cut-down shape OpenMixer would propose to CLAP as clap.control-layout/1: a plugin's sections, which parameter is
 * drawn in which section with which widget and when it is shown, and which display is drawn over which section, read by
 * reference from clap.meters/1, clap.mini-curve-display/3 or clap.gain-adjustment-metering. No family, no roles, no
 * per-placement defaults, no label keys and no fingerprint: those stay in org.openmixer.panel-description/1. No
 * geometry, pixels or style. Range, default, value text and units stay in clap.params.
 *
 * The host reads it on the main thread after init, three tables each by count and get, in index order. A table counted
 * past OMX_CLAP_CONTROL_LAYOUT_MAX_ENTRIES is ignored whole; an entry the plugin's get refuses, or that breaks a rule
 * below, is left out and the rest is drawn:
 *  - a section's id is unique;
 *  - a control's param_id is listed by clap.params, its section_id names a section, and its visible_if_param_id is
 *    CLAP_INVALID_ID or a stepped parameter of clap.params;
 *  - a display's section_id names a section, its source is one below, and what it reads is offered: each meter id not
 *    CLAP_INVALID_ID is declared by clap.meters/1 (ids[0] always set), a curve's ids[0] is a curve the plugin draws
 *    through clap.mini-curve-display/3 (below its curve count; ids[1] unused), a gain adjustment's plugin answers
 *    clap.gain-adjustment-metering.
 * A widget code the host does not know is AUTO. tests/panel_abi_test.c pins the layout; omx-clap-scan reads it and names
 * every entry it leaves out with its reason (tests/clap_scan_test.c:layout_checks).
 */

/** The control-layout extension id: a vendor draft until CLAP has its own. */
static const char OMX_CLAP_EXT_CONTROL_LAYOUT[] = "org.openmixer.control-layout.draft/1";

/** The most entries a host reads from one table; past it the table is ignored whole. */
#define OMX_CLAP_CONTROL_LAYOUT_MAX_ENTRIES 4096u

/** The widgets: the panel description's codes, omx-panel's PANEL_WIDGETS, AUTO 0 to SELECTOR 4. */
#define OMX_CLAP_CONTROL_LAYOUT_WIDGETS(X) OMX_PANEL_WIDGETS(X)

/** Where a display reads from: the extension's own codes, X(code, WORD). */
#define OMX_CLAP_CONTROL_LAYOUT_DISPLAY_SOURCES(X) X(0, METER) X(1, CURVE) X(2, GAIN_ADJUSTMENT)

/** One X(code, WORD) of the display sources as its enumerator, OMX_CLAP_LAYOUT_DISPLAY_<WORD>. */
#define OMX_CLAP_CONTROL_LAYOUT_SOURCE_ENUM(code, word) OMX_CLAP_LAYOUT_DISPLAY_##word = code,
/** A display's source: METER reads clap.meters/1 ids, CURVE a clap.mini-curve-display/3 curve index,
 * GAIN_ADJUSTMENT clap.gain-adjustment-metering. */
enum omx_clap_control_layout_display_source
{
    OMX_CLAP_CONTROL_LAYOUT_DISPLAY_SOURCES(OMX_CLAP_CONTROL_LAYOUT_SOURCE_ENUM)
};
#undef OMX_CLAP_CONTROL_LAYOUT_SOURCE_ENUM

/** A section, drawn in index order. */
typedef struct omx_clap_control_layout_section
{
    clap_id id;  ///< unique within the plugin's sections
    char name[CLAP_NAME_SIZE];  ///< the section's name
} omx_clap_control_layout_section_t;

/** A control: one parameter drawn in one section, in index order within it. */
typedef struct omx_clap_control_layout_control
{
    clap_id param_id;  ///< a parameter listed by clap.params
    clap_id section_id;  ///< a section's id
    uint32_t widget;  ///< an OMX_CLAP_CONTROL_LAYOUT_WIDGETS code; an unknown one means AUTO
    char label[CLAP_NAME_SIZE];  ///< a short label; empty means the parameter's clap_param_info.name
    clap_id visible_if_param_id;  ///< CLAP_INVALID_ID: always shown; else a stepped parameter
    uint64_t visible_mask;  ///< shown while visible_if_param_id's value rounds to v and bit v is set
} omx_clap_control_layout_control_t;

/** A display drawn over a section. */
typedef struct omx_clap_control_layout_display
{
    clap_id section_id;  ///< a section's id
    uint32_t source;  ///< an omx_clap_control_layout_display_source
    clap_id ids[2];  ///< meter ids, or {curve index, CLAP_INVALID_ID}; CLAP_INVALID_ID when unused
    char label[CLAP_NAME_SIZE];  ///< the display's label
} omx_clap_control_layout_display_t;

/** The org.openmixer.control-layout.draft/1 extension a plugin offers. Every function is [main-thread]. */
typedef struct omx_clap_plugin_control_layout
{
    /** [main-thread] The sections' count. */
    uint32_t (CLAP_ABI *section_count)(const clap_plugin_t *plugin);
    /** [main-thread] The controls' count. */
    uint32_t (CLAP_ABI *control_count)(const clap_plugin_t *plugin);
    /** [main-thread] The displays' count. */
    uint32_t (CLAP_ABI *display_count)(const clap_plugin_t *plugin);
    /** [main-thread] Fills the section at index; false when the index is out of range. */
    bool (CLAP_ABI *get_section)(const clap_plugin_t *plugin, uint32_t index, omx_clap_control_layout_section_t *out);
    /** [main-thread] Fills the control at index; false when the index is out of range. */
    bool (CLAP_ABI *get_control)(const clap_plugin_t *plugin, uint32_t index, omx_clap_control_layout_control_t *out);
    /** [main-thread] Fills the display at index; false when the index is out of range. */
    bool (CLAP_ABI *get_display)(const clap_plugin_t *plugin, uint32_t index, omx_clap_control_layout_display_t *out);
} omx_clap_plugin_control_layout_t;


/*
************************************************************************************************************************
*           org.openmixer.properties/1
************************************************************************************************************************
*/

/*
 * CLAP has no text parameter: a plugin's string and path values (LV2's patch:writable patch:Parameter of range
 * atom:String or atom:Path) are properties instead, one per such parameter, readable too when it is also listed
 * patch:readable. The symbol is the property's lv2:symbol, else the text after the last '#' (else the last '/') of its
 * URI, every character outside [A-Za-z0-9_] written '_', a leading digit prefixed '_': the same grammar as a param
 * contract's symbol, and unique across both. A plugin's values are carried on its own patch port: the set event below
 * forges a patch:Set there (a later step; this one only declares the extension and reads the values main-thread side).
 */

/** The parameter contract's symbol grammar, shared with a property's. */
#define OMX_CLAP_PARAM_SYMBOL_SIZE OMX_CLAP_PARAM_CONTRACT_SYMBOL_SIZE

/** The properties extension id. */
static const char OMX_CLAP_EXT_PROPERTIES[] = "org.openmixer.properties/1";

/** The clap.event-registry space of an omx_clap_event_property_t: queried at init; a host with no registry or that
 * answers false for it offers no properties. */
static const char OMX_CLAP_EVENT_SPACE_PROPERTIES[] = "org.openmixer.properties";

/** The longest value's bytes, the terminating NUL included. */
#define OMX_CLAP_PROPERTY_VALUE_MAX 4096

/** A property's value type. */
enum omx_clap_property_kind
{
    OMX_CLAP_PROPERTY_PATH = 0,     ///< atom:Path
    OMX_CLAP_PROPERTY_STRING = 1,   ///< atom:String
};

/** A property's flags, set independently (a property may be both). */
enum omx_clap_property_flags
{
    OMX_CLAP_PROPERTY_IS_WRITABLE = 1u << 0,
    OMX_CLAP_PROPERTY_IS_READABLE = 1u << 1,
};

/** One property, as get_info fills it. */
typedef struct omx_clap_property_info
{
    clap_id id;                              ///< stable for the plugin's version; never a params id
    char symbol[OMX_CLAP_PARAM_SYMBOL_SIZE];  ///< the parameter contract's grammar; unique across params and properties
    char name[CLAP_NAME_SIZE];               ///< display text (LV2 rdfs:label)
    uint32_t kind;                           ///< an omx_clap_property_kind
    uint32_t flags;                          ///< omx_clap_property_flags
} omx_clap_property_info_t;

/** The org.openmixer.properties/1 extension a plugin offers. */
typedef struct omx_clap_plugin_properties
{
    /** [main-thread] The property count. */
    uint32_t (CLAP_ABI *count)(const clap_plugin_t *plugin);

    /** [main-thread] Fills `*info` for index < count; false past the end. */
    bool (CLAP_ABI *get_info)(const clap_plugin_t *plugin, uint32_t index, omx_clap_property_info_t *info);

    /** [main-thread] Copies the value into value[capacity], NUL-terminated; returns its length without the NUL; -1 for
     * an unknown or unreadable id; a value that does not fit writes nothing and returns its length; an unset value is
     * "" (0). */
    int32_t (CLAP_ABI *get_value)(const clap_plugin_t *plugin, clap_id id, char *value, uint32_t capacity);
} omx_clap_plugin_properties_t;

/** The one event org.openmixer.properties/1 carries on its clap.event-registry space: a property write, host to
 * plugin. */
enum
{
    OMX_CLAP_EVENT_PROPERTY_SET = 0,
};

/** A property write: forged into the plugin's patch port as a patch:Set (a later step). */
typedef struct omx_clap_event_property
{
    clap_event_header_t header;  ///< space_id the registry's answer for OMX_CLAP_EVENT_SPACE_PROPERTIES, type OMX_CLAP_EVENT_PROPERTY_SET
    clap_id property_id;         ///< an omx_clap_property_info_t id
    uint32_t size;      ///< bytes at `value`, the terminating NUL included; 1..OMX_CLAP_PROPERTY_VALUE_MAX
    const char *value;  ///< UTF-8, NUL-terminated
} omx_clap_event_property_t;


/*
************************************************************************************************************************
*           org.openmixer.live-load/1
************************************************************************************************************************
*/

/** The live load extension id: the plugin takes clap.state's load and clap.preset-load's from_location beside its own
 * process(), and holds out by itself the blocks its load cannot share. The host then does not stop it for a load, so no
 * block passes dry and the load costs no sound period; a value read after the load is the load's. get_extension answers
 * a non-NULL pointer with nothing behind it to call. */
static const char OMX_CLAP_EXT_LIVE_LOAD[] = "org.openmixer.live-load/1";


#ifdef __cplusplus
}
#endif


/*
************************************************************************************************************************
*           END HEADER
************************************************************************************************************************
*/

#endif
