// Copyright (c) 2026 Herman van Hazendonk <github.com@herrie.org>
//
// Licensed under the Apache License, Version 2.0 (the "License");
// you may not use this file except in compliance with the License.
// You may obtain a copy of the License at
//
// http://www.apache.org/licenses/LICENSE-2.0
//
// Unless required by applicable law or agreed to in writing, software
// distributed under the License is distributed on an "AS IS" BASIS,
// WITHOUT WARRANTIES OR CONDITIONS OF ANY KIND, either express or implied.
// See the License for the specific language governing permissions and
// limitations under the License.
//
// SPDX-License-Identifier: Apache-2.0

/*
 * Where the touch events come from: finding the touchscreen's input node, now
 * or when it turns up later.
 *
 * Some touch controllers are powered together with the panel, so their input
 * device is only registered once the compositor has switched the panel on - on
 * the Xperia XA2 (synaptics_dsx) about two seconds after luneos-device-config
 * has written nyx.conf. There is no node to open when this module is, and no
 * node number to put in nyx.conf either. So the touchscreen can also be given
 * by the name the kernel has for it, and a missing one is waited for:
 *
 *   [module.touchpanel]
 *   path=/dev/input/event1
 *   name=synaptics_dsx
 *
 * The caller watches one descriptor, poll_fd, from the start. It is an epoll
 * set of an inotify watch on the input directory and, while there is one, the
 * touchscreen itself, so it stays the same when the touchscreen comes or goes.
 */

#ifndef __TOUCHPANEL_SOURCE_H
#define __TOUCHPANEL_SOURCE_H

#include <stdbool.h>
#include <glib.h>

typedef struct
{
	gchar *path;    /* the node to open */
	gchar *name;    /* the kernel's name for the touchscreen, or NULL */
	int poll_fd;    /* what the caller polls; readable: something to do */
	int watch_fd;   /* inotify, on the directories the node can appear in */
	int fd;         /* the touchscreen, -1 while there is none */
} tp_source_t;

/* Takes path and name over, also on failure; path may not be NULL. */
bool tp_source_init(tp_source_t *source, gchar *path, gchar *name);
void tp_source_free(tp_source_t *source);

/*
 * Open the touchscreen if it is there. False if it is not, or if it cannot be
 * opened: try again when tp_source_changed() says so.
 *
 * With a name, a node that has it is preferred: the one at path if it matches,
 * else the first that does. Without a name, or with no node of that name, it
 * is whatever is at path.
 */
bool tp_source_open(tp_source_t *source);
void tp_source_close(tp_source_t *source);

/* Can a touchscreen that is not there now be noticed when it appears? */
bool tp_source_can_wait(const tp_source_t *source);

/* Did the input directory change since the last call? */
bool tp_source_changed(tp_source_t *source);

/* Is the open touchscreen's device gone? */
bool tp_source_is_gone(const tp_source_t *source);

#endif
