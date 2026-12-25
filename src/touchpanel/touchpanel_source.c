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

#include <dirent.h>
#include <errno.h>
#include <fcntl.h>
#include <poll.h>
#include <stdlib.h>
#include <string.h>
#include <unistd.h>
#include <sys/epoll.h>
#include <sys/inotify.h>

#include <nyx/module/nyx_log.h>

#include "touchpanel_source.h"
#include "msgid.h"

/* Overridable so a host-side test can point at fixtures instead. */
#ifndef TP_INPUT_DIR
#define TP_INPUT_DIR "/dev/input"
#endif

#ifndef TP_SYS_INPUT_DIR
#define TP_SYS_INPUT_DIR "/sys/class/input"
#endif

static bool poll_add(const tp_source_t *source, int fd)
{
	struct epoll_event event;

	memset(&event, 0, sizeof(event));
	event.events = EPOLLIN;
	event.data.fd = fd;

	return epoll_ctl(source->poll_fd, EPOLL_CTL_ADD, fd, &event) == 0;
}

static bool watch_dir(const tp_source_t *source, const gchar *dir)
{
	/* IN_ATTRIB because udev sets the permissions after the node exists,
	 * IN_MOVED_TO because it renames its symlinks into place. Watching a
	 * directory that is watched already changes nothing. */
	return inotify_add_watch(source->watch_fd, dir,
	                         IN_CREATE | IN_ATTRIB | IN_MOVED_TO) >= 0;
}

/* Again before every attempt: the path's directory (by-path, say) may itself
 * not have existed the last time. */
static void watch_dirs(const tp_source_t *source)
{
	gchar *dir;

	if (source->watch_fd < 0)
	{
		return;
	}

	(void) watch_dir(source, TP_INPUT_DIR);

	dir = g_path_get_dirname(source->path);
	(void) watch_dir(source, dir);
	g_free(dir);
}

bool tp_source_init(tp_source_t *source, gchar *path, gchar *name)
{
	source->path = path;
	source->name = name;
	source->fd = -1;
	source->watch_fd = -1;
	source->poll_fd = epoll_create1(EPOLL_CLOEXEC);

	if (source->poll_fd < 0)
	{
		nyx_error(MSGID_NYX_MOD_TP_WATCH_ERR, 0,
		          "Could not create the touchpanel's event source (%s)",
		          strerror(errno));
		tp_source_free(source);
		return false;
	}

	source->watch_fd = inotify_init1(IN_NONBLOCK | IN_CLOEXEC);

	/* Without the watch a touchscreen that is there already still works. */
	if (source->watch_fd < 0 || !watch_dir(source, TP_INPUT_DIR) ||
	        !poll_add(source, source->watch_fd))
	{
		nyx_warn(MSGID_NYX_MOD_TP_WATCH_ERR, 0,
		         "Could not watch %s (%s), a touchpanel that appears later "
		         "will not be noticed", TP_INPUT_DIR, strerror(errno));

		if (source->watch_fd >= 0)
		{
			close(source->watch_fd);
			source->watch_fd = -1;
		}
	}

	return true;
}

void tp_source_free(tp_source_t *source)
{
	tp_source_close(source);

	if (source->watch_fd >= 0)
	{
		close(source->watch_fd);
		source->watch_fd = -1;
	}

	if (source->poll_fd >= 0)
	{
		close(source->poll_fd);
		source->poll_fd = -1;
	}

	g_free(source->path);
	source->path = NULL;
	g_free(source->name);
	source->name = NULL;
}

/* Does the kernel call this node (event1) that? From sysfs, so that looking for
 * the touchscreen does not open every other input device. */
static bool node_has_name(const gchar *node, const gchar *name)
{
	gchar *file = g_build_filename(TP_SYS_INPUT_DIR, node, "device", "name", NULL);
	gchar *contents = NULL;
	bool match = false;

	if (g_file_get_contents(file, &contents, NULL, NULL))
	{
		match = strcmp(g_strchomp(contents), name) == 0;
		g_free(contents);
	}

	g_free(file);
	return match;
}

static bool path_has_name(const gchar *path, const gchar *name)
{
	char *real = realpath(path, NULL);
	gchar *node;
	bool match;

	if (NULL == real)
	{
		return false;
	}

	node = g_path_get_basename(real);
	match = node_has_name(node, name);
	g_free(node);
	free(real);
	return match;
}

static int is_event_node(const struct dirent *entry)
{
	return strncmp(entry->d_name, "event", strlen("event")) == 0;
}

/* The first node with this name, or NULL. */
static gchar *find_by_name(const gchar *name)
{
	struct dirent **entries = NULL;
	gchar *path = NULL;
	int count = scandir(TP_INPUT_DIR, &entries, is_event_node, alphasort);
	int n;

	for (n = 0; n < count; n++)
	{
		if (NULL == path && node_has_name(entries[n]->d_name, name))
		{
			path = g_build_filename(TP_INPUT_DIR, entries[n]->d_name, NULL);
		}

		free(entries[n]);
	}

	free(entries);
	return path;
}

bool tp_source_open(tp_source_t *source)
{
	gchar *found = NULL;
	const gchar *path = source->path;

	tp_source_close(source);

	/* Before looking, so that nothing can appear in between unnoticed. */
	watch_dirs(source);

	if (source->name && !path_has_name(source->path, source->name))
	{
		found = find_by_name(source->name);

		if (found)
		{
			path = found;
		}
	}

	source->fd = open(path, O_RDWR | O_NONBLOCK | O_CLOEXEC);

	if (source->fd >= 0 && !poll_add(source, source->fd))
	{
		nyx_error(MSGID_NYX_MOD_TP_WATCH_ERR, 0,
		          "Could not poll the touchpanel %s (%s)", path, strerror(errno));
		close(source->fd);
		source->fd = -1;
	}

	g_free(found);
	return source->fd >= 0;
}

void tp_source_close(tp_source_t *source)
{
	if (source->fd >= 0)
	{
		/* Closing takes it out of the epoll set only if no other descriptor
		 * refers to the same open file, so say it. */
		(void) epoll_ctl(source->poll_fd, EPOLL_CTL_DEL, source->fd, NULL);
		close(source->fd);
		source->fd = -1;
	}
}

bool tp_source_can_wait(const tp_source_t *source)
{
	return source->watch_fd >= 0;
}

bool tp_source_changed(tp_source_t *source)
{
	char buffer[4096]
	__attribute__((aligned(__alignof__(struct inotify_event))));
	bool changed = false;

	if (source->watch_fd < 0)
	{
		return false;
	}

	/* What changed does not matter, only that it is worth another look. */
	while (read(source->watch_fd, buffer, sizeof(buffer)) > 0)
	{
		changed = true;
	}

	return changed;
}

bool tp_source_is_gone(const tp_source_t *source)
{
	struct pollfd pfd;

	pfd.fd = source->fd;
	pfd.events = POLLIN;
	pfd.revents = 0;

	return source->fd >= 0 && poll(&pfd, 1, 0) > 0 &&
	       (pfd.revents & (POLLERR | POLLHUP | POLLNVAL)) != 0;
}
