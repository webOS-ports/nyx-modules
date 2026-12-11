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
 * The panel's own wake gesture: double tap to wake.
 *
 * Many touch controllers keep listening in a low-power mode while the display
 * is off and detect a double tap themselves. The kernel driver has a switch
 * for it - a sysfs or proc node - and reports the gesture as a key from the
 * touchscreen's own input device: KEY_WAKEUP on most (FocalTech ft5435,
 * Synaptics DSX), KEY_POWER on some (ILITEK).
 *
 * Which node, what to write to it and which key are the device's business, so
 * they come from /etc/nyx.conf:
 *
 *   [module.touchpanel]
 *   wake_gesture_path=/proc/touchpanel/enable_dt2w
 *   wake_gesture_on=1        (default 1)
 *   wake_gesture_off=0       (default 0)
 *   wake_gesture_key=143     (default 143, KEY_WAKEUP)
 *
 * Without wake_gesture_path the device has no wake gesture and nothing here
 * does anything.
 */

#ifndef __TOUCHPANEL_WAKE_H
#define __TOUCHPANEL_WAKE_H

#include <stdbool.h>
#include <stdint.h>
#include <glib.h>

#include <nyx/nyx_module.h>

typedef struct
{
	gchar *path;    /* the driver's switch; NULL: no wake gesture here */
	gchar *on;      /* written to it to arm the gesture */
	gchar *off;     /* written to it to disarm the gesture */
	int key;        /* the EV_KEY code the driver reports the gesture with */
	bool armed;     /* the last value written was "on" */
} tp_wake_t;

/* Take the settings above from nyx.conf. */
void tp_wake_load(tp_wake_t *wake);
void tp_wake_free(tp_wake_t *wake);

/* The key code in a wake_gesture_key value, or KEY_WAKEUP if it is not one. */
int tp_wake_parse_key(const char *value);

bool tp_wake_supported(const tp_wake_t *wake);

/*
 * Arm or disarm the gesture in the driver. NYX_ERROR_NOT_IMPLEMENTED without a
 * configured switch, NYX_ERROR_GENERIC if it could not be written. The write
 * is made every time, whatever was written before: a driver may forget the
 * setting over a suspend or a firmware reload.
 */
nyx_error_t tp_wake_arm(tp_wake_t *wake, bool arm);

/* Is this input event the driver reporting the gesture? Only while armed. */
bool tp_wake_is_gesture(const tp_wake_t *wake, uint16_t type, uint16_t code,
                        int32_t value);

#endif
