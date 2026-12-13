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

#include <errno.h>
#include <fcntl.h>
#include <string.h>
#include <unistd.h>
#include <linux/input.h>

#include <nyx/module/nyx_log.h>

#include "touchpanel_wake.h"
#include "msgid.h"
#include "nyx_conf.h"

#define TP_WAKE_CONF_GROUP  "module.touchpanel"

int tp_wake_parse_key(const char *value)
{
	gchar *end = NULL;
	gint64 key;

	if (NULL == value || '\0' == *value)
	{
		return KEY_WAKEUP;
	}

	errno = 0;
	key = g_ascii_strtoll(value, &end, 10);

	/* 0 is KEY_RESERVED and never a gesture; KEY_MAX bounds what evdev can
	 * deliver. */
	if (errno != 0 || end == value || *end != '\0' || key <= 0 || key > KEY_MAX)
	{
		nyx_warn(MSGID_NYX_MOD_TP_WAKE_CONF_ERR, 0,
		         "wake_gesture_key \"%s\" is not a key code, using KEY_WAKEUP",
		         value);
		return KEY_WAKEUP;
	}

	return (int) key;
}

void tp_wake_load(tp_wake_t *wake)
{
	gchar *key;

	memset(wake, 0, sizeof(*wake));
	wake->key = KEY_WAKEUP;

	wake->path = nyx_conf_get_path(TP_WAKE_CONF_GROUP, "wake_gesture_path");

	if (NULL == wake->path)
	{
		return;
	}

	wake->on = nyx_conf_get_path(TP_WAKE_CONF_GROUP, "wake_gesture_on");
	wake->off = nyx_conf_get_path(TP_WAKE_CONF_GROUP, "wake_gesture_off");

	if (NULL == wake->on)
	{
		wake->on = g_strdup("1");
	}

	if (NULL == wake->off)
	{
		wake->off = g_strdup("0");
	}

	key = nyx_conf_get_path(TP_WAKE_CONF_GROUP, "wake_gesture_key");
	wake->key = tp_wake_parse_key(key);
	g_free(key);
}

void tp_wake_free(tp_wake_t *wake)
{
	g_free(wake->path);
	g_free(wake->on);
	g_free(wake->off);
	memset(wake, 0, sizeof(*wake));
}

bool tp_wake_supported(const tp_wake_t *wake)
{
	return NULL != wake->path;
}

nyx_error_t tp_wake_arm(tp_wake_t *wake, bool arm)
{
	const char *value;
	size_t length;
	ssize_t written;
	int fd, saved;

	if (!tp_wake_supported(wake))
	{
		return NYX_ERROR_NOT_IMPLEMENTED;
	}

	value = arm ? wake->on : wake->off;
	length = strlen(value);

	fd = open(wake->path, O_WRONLY | O_CLOEXEC);

	if (fd < 0)
	{
		nyx_error(MSGID_NYX_MOD_TP_WAKE_WRITE_ERR, 0,
		          "Could not open the wake gesture switch %s (%s)",
		          wake->path, strerror(errno));
		return NYX_ERROR_GENERIC;
	}

	/* One write: a sysfs or proc store takes the value from a single call. */
	do
	{
		written = write(fd, value, length);
	}
	while (written < 0 && EINTR == errno);

	saved = errno;
	close(fd);

	if (written < 0 || (size_t) written != length)
	{
		nyx_error(MSGID_NYX_MOD_TP_WAKE_WRITE_ERR, 0,
		          "Could not write \"%s\" to the wake gesture switch %s (%s)",
		          value, wake->path,
		          written < 0 ? strerror(saved) : "short write");
		return NYX_ERROR_GENERIC;
	}

	wake->armed = arm;
	return NYX_ERROR_NONE;
}

bool tp_wake_is_gesture(const tp_wake_t *wake, uint16_t type, uint16_t code,
                        int32_t value)
{
	/* The press only: the release that follows it is the same gesture. */
	return wake->armed && EV_KEY == type && wake->key == (int) code &&
	       1 == value;
}
