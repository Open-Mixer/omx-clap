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

#ifndef OMX_CLAP_HOST_LIMITS_H
#define OMX_CLAP_HOST_LIMITS_H
/*
 * GENERATED: DO NOT EDIT BY HAND.
 * Rendered from HOSTING_IDLE_CODES and HOSTING_WINDOW_CODES of contract.d/hosting/hosting.json, the hosting domain, where
 * this tree declares the codes of the dimensions it owns. The stage's numbers are hosted_stage_limits.h's, spelled once. The
 * rendered file is kept in this repository so the library builds on its own; the codes are changed where they are declared
 * and the file is re-rendered, never edited here. Every other refusal code is declared in the same domain and rendered as
 * omx_clap_vocabulary.h (clap_host.h's CLAP_HOST_CODE_*).
 */

/** @file
 * @brief The codes of the idle and window dimensions. */

#include <stddef.h>

/** the idle dimension, what the library answers about its hold of /dev/cpu_dma_latency (#296), and the window dimension, why omx-clap-host shows no plugin window (#180) */
#define CLAP_HOST_CODE_IDLE_HOLD_REFUSED "hosting.idle.hold-refused" ///< the device could not be opened for writing (no permission, or no such device): the host runs with no hold
/** The source sentence (English) of CLAP_HOST_CODE_IDLE_HOLD_REFUSED. */
#define CLAP_HOST_CODE_IDLE_HOLD_REFUSED_TEXT_EN "The CPU idle-latency device could not be opened for writing, so the host runs with no hold on it. Grant write access to /dev/cpu_dma_latency, or accept that idle states are not held."
#define CLAP_HOST_CODE_WINDOW_NO_DISPLAY "hosting.window.no-display" ///< no display to show it on: none is named, or its server refused the connection; the plugin runs on
/** The source sentence (English) of CLAP_HOST_CODE_WINDOW_NO_DISPLAY. */
#define CLAP_HOST_CODE_WINDOW_NO_DISPLAY_TEXT_EN "There is no display to show the window on: none was named, or its server refused the connection. The plugin keeps running without a window."
#define CLAP_HOST_CODE_WINDOW_UNSUPPORTED "hosting.window.unsupported" ///< the plugin has no clap.gui, or its clap.gui offers no window API the host shows, embedded or floating
/** The source sentence (English) of CLAP_HOST_CODE_WINDOW_UNSUPPORTED. */
#define CLAP_HOST_CODE_WINDOW_UNSUPPORTED_TEXT_EN "This plugin has no window, or none in a form this host can show, embedded or floating. Run it without a window."
#define CLAP_HOST_CODE_WINDOW_REFUSED "hosting.window.refused" ///< the plugin's clap.gui answered false when asked to create, embed or show its window
/** The source sentence (English) of CLAP_HOST_CODE_WINDOW_REFUSED. */
#define CLAP_HOST_CODE_WINDOW_REFUSED_TEXT_EN "The plugin refused to create, embed or show its own window when asked. Run it without a window."

#endif /* OMX_CLAP_HOST_LIMITS_H */
