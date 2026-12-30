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

/* A host nobody has connected to yet makes ready what its first plugin needs whatever the plugin is. A supervisor keeps
 * such a host in wait so that the first plugin of a scene does not wait for a process to start. The work runs once, on a
 * thread of its own, when WAIT_READY_AFTER_MS have passed: a host started for a plugin that is there already is
 * connected to sooner, and does none of it. */

#ifndef WAIT_READY_H
#define WAIT_READY_H

#define WAIT_READY_AFTER_MS 200

/** The wait begins.
 * PRE: work is not NULL and no wait has begun.
 * POST: work runs once after WAIT_READY_AFTER_MS, unless wait_ready_end comes first; never when no thread can be made. */
void wait_ready_begin(void (*work)(void));

/** The wait is over: somebody connected, or the host ends. The thread that began it calls this before it touches
 * anything the work touches.
 * PRE: none.
 * POST: the work is done or never runs; its thread is gone. A second call does nothing. */
void wait_ready_end(void);

#endif /* WAIT_READY_H */
