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
 * NYX_DEVICE_LED "Torch" - the camera flash LED run as a steady torch.
 *
 * Opened as nyx_device_open(NYX_DEVICE_LED, "Torch", &handle), which nyx
 * resolves to nyxLedTorch.module. Brightness is a percentage, per nyx_led.h.
 *
 * Two sysfs shapes are handled, because our devices split evenly between them:
 *
 *   plain LED class    write <node>/brightness and the torch lights.
 *                      What a LEDS_CLASS_FLASH device presents: its
 *                      `brightness` *is* the torch current, while
 *                      flash_brightness/flash_strobe drive the momentary flash
 *                      we deliberately do not touch.
 *
 *   current + switch   qcom's qpnp-flash-v2, as on sargo and tissot. Writing
 *                      led:torch_0/brightness only arms a current; nothing
 *                      lights until the switch node goes to 1. Note the
 *                      ordering below - arm before enable, disable before
 *                      disarm - because a switch left on with zero current is
 *                      a confusing state to leave the hardware in.
 *
 *                      See derive_switch_path() for how that node is found and
 *                      why getting it wrong is silent rather than loud.
 *
 * Paths come from /etc/nyx.conf where luneos-device-config wrote them, and are
 * otherwise derived. Nothing here is compiled in per machine: that is the whole
 * point of the nyx.conf mechanism.
 *
 * MediaTek is the third shape, and does not look like the other two at all:
 * CONFIG_MTK_FLASHLIGHT (mindphone) exposes /dev/flashlight with ioctls and
 * nothing useful in /sys/class/leds. It is probed first, because a device that
 * has it has no LED-class torch node to find.
 *
 * Samsung is the fourth: its flash drivers (rt5033 on the Galaxy A3 (2015),
 * and sm5701, sm5705 and others in the same vendor trees) offer the torch only
 * as /sys/class/camera/flash/rear_flash, a write-only file that takes "1" for
 * on and "0" for off, with no LED-class node at all. It is the last resort,
 * after the LED class: a torch_path in nyx.conf that names a plain file rather
 * than an LED directory is driven the same way, for a driver that puts the
 * same switch somewhere else.
 */

#include <errno.h>
#include <fcntl.h>
#include <stdbool.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <sys/ioctl.h>
#include <unistd.h>

#include <glib.h>

#include <nyx/nyx_module.h>
#include <nyx/module/nyx_log.h>

#include "msgid.h"
#include "nyx_conf.h"

NYX_DECLARE_MODULE(NYX_DEVICE_LED, "Torch");

/* Overridable so the module can be exercised against a fake sysfs tree. */
#ifndef LEDS_CLASS_DIR
#define LEDS_CLASS_DIR "/sys/class/leds"
#endif

#ifndef MTK_FLASHLIGHT_DEV
#define MTK_FLASHLIGHT_DEV "/dev/flashlight"
#endif

#ifndef SAMSUNG_REAR_FLASH
#define SAMSUNG_REAR_FLASH "/sys/class/camera/flash/rear_flash"
#endif

/*
 * MediaTek's flashlight ABI, from drivers/misc/mediatek/flashlight/flashlight.h.
 * There is no uapi export of it, so it is restated here and has to match the
 * kernel exactly.
 *
 * The _IOR on commands that plainly write is the kernel's own quirk, not a
 * transcription error: the direction bits are part of the command number, so
 * "correcting" them would simply produce an ioctl the driver does not answer to.
 */
#define MTK_FLASHLIGHT_MAGIC 'S'

/* The core's channel ids run 1..FLASHLIGHT_CT_MAX (3); the torch is on 1. */
#define MTK_CT_TORCH 1
#define MTK_CT_MAX   3

/* Overridable so a host-side test can record the calls instead. */
#ifndef TORCH_IOCTL
#define TORCH_IOCTL ioctl
#endif

struct mtk_flashlight_user_arg
{
	int type_id;
	int ct_id;
	int arg;
};

#define MTK_IOC_X_SET_DRIVER       _IOWR(MTK_FLASHLIGHT_MAGIC, 30, int)
#define MTK_IOC_SET_TIME_OUT_MS    _IOR(MTK_FLASHLIGHT_MAGIC, 100, int)
#define MTK_IOC_SET_DUTY           _IOR(MTK_FLASHLIGHT_MAGIC, 110, int)
#define MTK_IOC_SET_ONOFF          _IOR(MTK_FLASHLIGHT_MAGIC, 115, int)
#define MTK_IOC_GET_PROTOCOL_VER   _IOR(MTK_FLASHLIGHT_MAGIC, 190, int)

/*
 * Duty is capped at the torch end of the driver's range on purpose.
 *
 * flashlights_led_gpio.c picks its pin state from the duty: <= 2 drives the
 * torch pin, above that the flash pin. The flash current is meant for a strobe
 * of a few milliseconds, and this module's whole job is to hold the light on
 * indefinitely, so exposing the upper range would let a caller cook the LED by
 * asking for 100%. Percentages therefore map onto 0..MTK_TORCH_DUTY_MAX only.
 */
#define MTK_TORCH_DUTY_MAX 2

typedef enum
{
	TORCH_BACKEND_NONE = 0,
	TORCH_BACKEND_MTK,
	TORCH_BACKEND_SYSFS,
	TORCH_BACKEND_SWITCH_FILE,
} torch_backend_t;

static torch_backend_t backend = TORCH_BACKEND_NONE;
static int mtk_fd = -1;
static int mtk_brightness = 0;

static gchar *torch_brightness_path = NULL;
static gchar *torch_max_brightness_path = NULL;
static gchar *torch_switch_path = NULL;
static int torch_max_brightness = 255;

/* TORCH_BACKEND_SYSFS: lit, or tried to be, from here and not yet switched off. */
static bool torch_lit = false;

/* TORCH_BACKEND_SWITCH_FILE: the file, and what was last written to it. */
static gchar *torch_switch_file = NULL;
static int switch_file_brightness = 0;

static bool file_read_int(const gchar *path, int *value_out)
{
	gchar *contents = NULL;
	gsize len = 0;
	gchar *end = NULL;
	long parsed;

	if (!path || !g_file_get_contents(path, &contents, &len, NULL))
	{
		return false;
	}

	parsed = strtol(contents, &end, 10);

	if (end == contents)
	{
		g_free(contents);
		return false;
	}

	g_free(contents);

	if (value_out)
	{
		*value_out = (int)parsed;
	}

	return true;
}

static bool file_write_int(const gchar *path, int value)
{
	FILE *fp;

	if (!path)
	{
		return false;
	}

	fp = fopen(path, "w");

	if (!fp)
	{
		nyx_error(MSGID_NYX_MOD_LED_OPENFILE_ERR, 0, "could not open %s for writing: %s",
		          path, strerror(errno));
		return false;
	}

	fprintf(fp, "%d", value);

	/*
	 * fclose() is where a sysfs store() actually reports failure - the write is
	 * buffered until then - so an unchecked close would hide, for example, the
	 * EACCES from a node whose permissions no udev rule has relaxed.
	 */
	if (fclose(fp) != 0)
	{
		nyx_error(MSGID_NYX_MOD_LED_OPENFILE_ERR, 0, "writing %d to %s failed: %s",
		          value, path, strerror(errno));
		return false;
	}

	return true;
}

static bool mtk_ioctl_ct(int ct_id, unsigned long cmd, int arg)
{
	struct mtk_flashlight_user_arg fl_arg;

	/*
	 * 1, not 0. The ioctl interface takes *ids*, which flashlight-core validates
	 * as 1-based and converts with "return type_id - 1" to the 0-based *indices*
	 * its device table is keyed on - so id 1 is the first device, and id 0 is
	 * rejected outright, before the lookup even happens.
	 *
	 * Confusingly the sysfs strobe attribute takes the indices directly, which is
	 * why "0 0 0 1 500" is right there and wrong here. Passing 0 here costs an
	 * EINVAL that looks exactly like "no flashlight driver registered".
	 */
	fl_arg.type_id = 1;
	fl_arg.ct_id = ct_id;
	fl_arg.arg = arg;

	return TORCH_IOCTL(mtk_fd, cmd, &fl_arg) >= 0;
}

static bool mtk_ioctl_quiet(unsigned long cmd, int arg)
{
	return mtk_ioctl_ct(MTK_CT_TORCH, cmd, arg);
}

static bool mtk_ioctl(unsigned long cmd, int arg, const char *what)
{
	if (!mtk_ioctl_quiet(cmd, arg))
	{
		nyx_error(MSGID_NYX_MOD_LED_OPENFILE_ERR, 0, "%s failed on %s: %s", what,
		          MTK_FLASHLIGHT_DEV, strerror(errno));
		return false;
	}

	return true;
}

/*
 * Issue a command the driver underneath may simply not implement.
 *
 * flashlight-core dispatches most commands straight to whichever driver
 * registered, and the thinner ones answer only FLASH_IOC_SET_ONOFF: the Q25's
 * flashlight-gpio-v4l2.c has a single case in its handler and returns -ENOTTY
 * for everything else, while its SET_DUTY never even reaches it, failing inside
 * fl_set_level(). Nothing is lost on such a device. SET_ONOFF there drives the
 * mode and enable pins itself, at the driver's own fixed torch current, so the
 * light still comes on and stays on - which is the whole contract of this
 * module. Treating these as fatal instead cost the Q25 its torch entirely: the
 * probe succeeded, this call did not, and SET_ONOFF was never reached.
 *
 * Warn once rather than per call, since a torch app toggling in a loop would
 * otherwise fill the log with a line that says nothing new after the first.
 */
static void mtk_ioctl_optional(unsigned long cmd, int arg, const char *what,
                               bool *warned)
{
	if (mtk_ioctl_quiet(cmd, arg) || *warned)
	{
		return;
	}

	*warned = true;
	nyx_info(MSGID_NYX_MOD_LED_NODEVICE_ERR, 0,
	         "%s not supported by this flashlight driver (%s); carrying on without it",
	         what, strerror(errno));
}

/*
 * Switch the torch channel, then give every other channel "off".
 *
 * A dual-channel MediaTek driver acts on pairs, not on one channel.
 * flashlights-mt6370.c (the Titan Pocket) is the case in hand: SET_ONOFF on a
 * channel only records it, mt6370_operate() drives the LEDs once *both* have a
 * state - from both pending values - and then resets both to "none". The
 * camera HAL always sets the two together and never notices. One channel on
 * its own returns 0 and does nothing, and is worse than nothing: it stays
 * pending, so the next caller's first channel completes a stale pair. Driving
 * channel 1 alone, as this module used to, the torch never lit, and an "off"
 * left half a pair behind that made the following "on" switch it off instead.
 *
 * So every switch, on or off, is a whole pair, ours first. Ours carries the
 * value we want; if half a pair was left pending on another channel, ours
 * completes it with the right value for ours and that other channel is off
 * either way. The rest then completes a fresh pair, or, if ours already did,
 * leaves a pending "off" that the next switch's first call completes again.
 *
 * The core rejects a channel the driver does not have before any driver code
 * runs, so a single-channel driver loses nothing; it costs a kernel log line,
 * though, so the count is learned once and not asked again.
 */
static int mtk_channels = 0;   /* 0 until learned */

static bool mtk_switch(int on, const char *what)
{
	if (!mtk_ioctl(MTK_IOC_SET_ONOFF, on, what))
	{
		return false;
	}

	for (int ct = MTK_CT_TORCH + 1; ct <= MTK_CT_MAX; ct++)
	{
		if (mtk_channels && ct > mtk_channels)
		{
			break;
		}

		if (!mtk_ioctl_ct(ct, MTK_IOC_SET_ONOFF, 0))
		{
			/* Numbered from 1 without gaps: the first refusal is the end. */
			mtk_channels = ct - 1;
			break;
		}
	}

	if (!mtk_channels)
	{
		mtk_channels = MTK_CT_MAX;
	}

	return true;
}

static bool mtk_set(int brightness)
{
	/*
	 * Per driver, not per call: whether these two are implemented is a property
	 * of the flashlight driver bound at boot and cannot change under us.
	 */
	static bool warned_timeout = false;
	static bool warned_duty = false;
	int duty;

	if (brightness == 0)
	{
		if (!mtk_switch(0, "SET_ONOFF(0)"))
		{
			return false;
		}

		/* Releasing the driver is what actually drops the regulator. */
		mtk_ioctl(MTK_IOC_X_SET_DRIVER, 0, "X_SET_DRIVER(0)");
		mtk_brightness = 0;
		return true;
	}

	/* Round up, so any non-zero percentage lights something. */
	duty = (brightness * MTK_TORCH_DUTY_MAX + 99) / 100;

	if (duty > MTK_TORCH_DUTY_MAX)
	{
		duty = MTK_TORCH_DUTY_MAX;
	}

	if (!mtk_ioctl(MTK_IOC_X_SET_DRIVER, 1, "X_SET_DRIVER(1)"))
	{
		return false;
	}

	/*
	 * Zero timeout before anything else. A driver that implements this arms an
	 * hrtimer from it and switches the light off when it expires; a torch that
	 * turns itself off after whatever the last caller left here is not a torch.
	 * One that does not implement it has no such timer to disarm.
	 */
	mtk_ioctl_optional(MTK_IOC_SET_TIME_OUT_MS, 0, "SET_TIME_OUT_TIME_MS(0)",
	                   &warned_timeout);
	mtk_ioctl_optional(MTK_IOC_SET_DUTY, duty, "SET_DUTY", &warned_duty);

	if (!mtk_switch(1, "SET_ONOFF(1)"))
	{
		mtk_ioctl(MTK_IOC_X_SET_DRIVER, 0, "X_SET_DRIVER(0)");
		return false;
	}

	mtk_brightness = brightness;
	return true;
}

/*
 * Pick a torch node out of /sys/class/leds.
 *
 * Preferring "torch" over "flash" matters: on a device exposing both, the flash
 * node is the momentary strobe and driving it as a torch either does nothing or
 * fires a single burst. Sorting first makes the choice deterministic where a
 * device has several, rather than dependent on readdir order.
 */
static gchar *find_torch_node(void)
{
	GDir *dir = g_dir_open(LEDS_CLASS_DIR, 0, NULL);
	const gchar *name;
	GSList *torches = NULL, *flashes = NULL, *l;
	gchar *chosen = NULL;

	if (!dir)
	{
		return NULL;
	}

	while ((name = g_dir_read_name(dir)) != NULL)
	{
		if (g_strstr_len(name, -1, "torch"))
		{
			torches = g_slist_insert_sorted(torches, g_strdup(name), (GCompareFunc)g_strcmp0);
		}
		else if (g_strstr_len(name, -1, "flash"))
		{
			flashes = g_slist_insert_sorted(flashes, g_strdup(name), (GCompareFunc)g_strcmp0);
		}
	}

	g_dir_close(dir);

	l = torches ? torches : flashes;

	if (l)
	{
		chosen = g_build_filename(LEDS_CLASS_DIR, (const gchar *)l->data, NULL);
	}

	g_slist_free_full(torches, g_free);
	g_slist_free_full(flashes, g_free);

	return chosen;
}

/*
 * qpnp-flash-v2 gates its torch behind a separate enable node: writing
 * led:torch_0/brightness only arms a current, and nothing lights until the
 * switch node goes to 1.
 *
 * The switch is named after the torch it gates, so it can be derived rather than
 * spent as another per-device config key. Two spellings exist in the wild and
 * both have to be tried: sargo carries the index across (led:torch_0 ->
 * led:switch_0), while tissot exposes led:torch_0 and led:torch_1 gated by a
 * single un-indexed led:switch.
 *
 * Guessing wrong here fails silently rather than loudly, which is why it is
 * worth the second attempt: arming the current succeeds on its own, so the write
 * returns success and the module reports the torch on, while the light never
 * comes on because nothing ever opened the gate.
 */
static gchar *switch_path_if_present(const gchar *switch_name)
{
	gchar *dir = g_build_filename(LEDS_CLASS_DIR, switch_name, NULL);
	gchar *path = NULL;

	if (g_file_test(dir, G_FILE_TEST_IS_DIR))
	{
		path = g_build_filename(dir, "brightness", NULL);
	}

	g_free(dir);
	return path;
}

static gchar *derive_switch_path(const gchar *torch_dir)
{
	gchar *base = g_path_get_basename(torch_dir);
	gchar *switch_name, *path;

	if (!g_strstr_len(base, -1, "torch"))
	{
		g_free(base);
		return NULL;
	}

	{
		gchar **parts = g_strsplit(base, "torch", 2);
		switch_name = g_strjoinv("switch", parts);
		g_strfreev(parts);
	}

	path = switch_path_if_present(switch_name);

	if (NULL == path)
	{
		/*
		 * led:switch_0 -> led:switch. Only a trailing all-digit index is
		 * dropped, so a name that merely ends in an underscore is left alone.
		 */
		gchar *sep = g_strrstr(switch_name, "_");

		if (sep && sep[1] != '\0')
		{
			gchar *c;

			for (c = sep + 1; *c; c++)
			{
				if (!g_ascii_isdigit(*c))
				{
					break;
				}
			}

			if ('\0' == *c)
			{
				*sep = '\0';
				path = switch_path_if_present(switch_name);
			}
		}
	}

	g_free(switch_name);
	g_free(base);
	return path;
}

static bool sysfs_set(int brightness)
{
	/* Round rather than truncate, so 1% is not silently the same as off. */
	int value = (brightness * torch_max_brightness + 50) / 100;

	if (brightness == 0)
	{
		/* Cut the output before disarming, never the other way round. */
		if (torch_switch_path && !file_write_int(torch_switch_path, 0))
		{
			return false;
		}

		if (!file_write_int(torch_brightness_path, 0))
		{
			return false;
		}

		torch_lit = false;
		return true;
	}

	if (value == 0)
	{
		value = 1;
	}

	torch_lit = true;

	return file_write_int(torch_brightness_path, value) &&
	       (!torch_switch_path || file_write_int(torch_switch_path, 1));
}

nyx_error_t nyx_module_open(nyx_instance_t i, nyx_device_t **d)
{
	nyx_device_t *dev;
	gchar *torch_dir = NULL;

	/*
	 * MediaTek first: a board with /dev/flashlight keeps its torch entirely
	 * behind that interface and has no LED-class node for the sysfs path to
	 * find, so probing the other way round would just fail slower.
	 *
	 * Opening it is not enough to conclude there is a torch. flashlight-core
	 * creates the node at module init whether or not any sub-driver went on to
	 * register, so on a board where the flashlight driver did not probe, the
	 * node exists and every ioctl answers -EINVAL. Ask it something harmless
	 * and see: the core looks the device up before it even inspects the
	 * command, so GET_PROTOCOL_VERSION fails exactly when nothing registered,
	 * and touches no hardware when it succeeds.
	 */
	mtk_fd = open(MTK_FLASHLIGHT_DEV, O_RDWR);

	if (mtk_fd >= 0 && !mtk_ioctl(MTK_IOC_GET_PROTOCOL_VER, 0, "GET_PROTOCOL_VERSION"))
	{
		nyx_info(MSGID_NYX_MOD_LED_NODEVICE_ERR, 0,
		         "%s exists but no flashlight driver registered behind it; "
		         "falling through to the LED class", MTK_FLASHLIGHT_DEV);
		close(mtk_fd);
		mtk_fd = -1;
	}

	if (mtk_fd >= 0)
	{
		dev = (nyx_device_t *)calloc(1, sizeof(nyx_device_t));

		if (NULL == dev)
		{
			close(mtk_fd);
			mtk_fd = -1;
			return NYX_ERROR_OUT_OF_MEMORY;
		}

		backend = TORCH_BACKEND_MTK;
		nyx_info(MSGID_NYX_MOD_LED_NODEVICE_ERR, 0, "torch: %s (MediaTek, duty 0-%d)",
		         MTK_FLASHLIGHT_DEV, MTK_TORCH_DUTY_MAX);

		nyx_module_register_method(i, dev, NYX_LED_SET_BRIGHTNESS_MODULE_METHOD,
		                           "led_set_brightness");
		nyx_module_register_method(i, dev, NYX_LED_GET_BRIGHTNESS_MODULE_METHOD,
		                           "led_get_brightness");
		*d = dev;
		return NYX_ERROR_NONE;
	}

	torch_dir = nyx_conf_get_path("module.led", "torch_path");

	if (!torch_dir)
	{
		torch_dir = find_torch_node();
	}

	/*
	 * An on/off switch file rather than an LED directory: configured as one,
	 * or Samsung's rear_flash where the LED class has nothing.
	 */
	if (torch_dir && !g_file_test(torch_dir, G_FILE_TEST_IS_DIR) &&
	        g_file_test(torch_dir, G_FILE_TEST_EXISTS))
	{
		torch_switch_file = torch_dir;
		torch_dir = NULL;
	}
	else if (!torch_dir && access(SAMSUNG_REAR_FLASH, W_OK) == 0)
	{
		torch_switch_file = g_strdup(SAMSUNG_REAR_FLASH);
	}

	if (torch_switch_file)
	{
		dev = (nyx_device_t *)calloc(1, sizeof(nyx_device_t));

		if (NULL == dev)
		{
			g_free(torch_switch_file);
			torch_switch_file = NULL;
			return NYX_ERROR_OUT_OF_MEMORY;
		}

		backend = TORCH_BACKEND_SWITCH_FILE;
		nyx_info(MSGID_NYX_MOD_LED_NODEVICE_ERR, 0, "torch: %s (on/off switch)",
		         torch_switch_file);

		nyx_module_register_method(i, dev, NYX_LED_SET_BRIGHTNESS_MODULE_METHOD,
		                           "led_set_brightness");
		nyx_module_register_method(i, dev, NYX_LED_GET_BRIGHTNESS_MODULE_METHOD,
		                           "led_get_brightness");
		*d = dev;
		return NYX_ERROR_NONE;
	}

	if (!torch_dir)
	{
		nyx_error(MSGID_NYX_MOD_LED_NODEVICE_ERR, 0,
		          "no torch LED found under %s, no %s and none configured in [module.led] torch_path",
		          LEDS_CLASS_DIR, SAMSUNG_REAR_FLASH);
		return NYX_ERROR_DEVICE_UNAVAILABLE;
	}

	dev = (nyx_device_t *)calloc(1, sizeof(nyx_device_t));

	if (NULL == dev)
	{
		g_free(torch_dir);
		return NYX_ERROR_OUT_OF_MEMORY;
	}

	torch_brightness_path = g_build_filename(torch_dir, "brightness", NULL);
	torch_max_brightness_path = g_build_filename(torch_dir, "max_brightness", NULL);

	torch_switch_path = nyx_conf_get_path("module.led", "torch_switch_path");

	if (!torch_switch_path)
	{
		torch_switch_path = derive_switch_path(torch_dir);
	}

	if (!file_read_int(torch_max_brightness_path, &torch_max_brightness) ||
	        torch_max_brightness <= 0)
	{
		torch_max_brightness = 255;
	}

	backend = TORCH_BACKEND_SYSFS;
	nyx_info(MSGID_NYX_MOD_LED_NODEVICE_ERR, 0,
	         "torch: %s (max %d)%s%s", torch_brightness_path, torch_max_brightness,
	         torch_switch_path ? ", switch " : "",
	         torch_switch_path ? torch_switch_path : "");

	g_free(torch_dir);

	nyx_module_register_method(i, dev, NYX_LED_SET_BRIGHTNESS_MODULE_METHOD,
	                           "led_set_brightness");
	nyx_module_register_method(i, dev, NYX_LED_GET_BRIGHTNESS_MODULE_METHOD,
	                           "led_get_brightness");

	*d = dev;
	return NYX_ERROR_NONE;
}

nyx_error_t nyx_module_close(nyx_device_t *d)
{
	if (mtk_fd >= 0)
	{
		/* Same reasoning as the hybris backend: never leave it burning. */
		if (mtk_brightness > 0)
		{
			mtk_set(0);
		}

		close(mtk_fd);
		mtk_fd = -1;
	}

	if (torch_switch_file)
	{
		if (switch_file_brightness > 0)
		{
			file_write_int(torch_switch_file, 0);
		}

		g_free(torch_switch_file);
		torch_switch_file = NULL;
		switch_file_brightness = 0;
	}

	/* A light that something else turned on is not ours to switch off. */
	if (backend == TORCH_BACKEND_SYSFS && torch_lit)
	{
		sysfs_set(0);
	}

	torch_lit = false;
	backend = TORCH_BACKEND_NONE;

	g_free(torch_brightness_path);
	torch_brightness_path = NULL;
	g_free(torch_max_brightness_path);
	torch_max_brightness_path = NULL;
	g_free(torch_switch_path);
	torch_switch_path = NULL;

	free(d);
	return NYX_ERROR_NONE;
}

nyx_error_t led_set_brightness(nyx_device_handle_t handle, int32_t brightness)
{
	if (NULL == handle)
	{
		return NYX_ERROR_INVALID_HANDLE;
	}

	if (brightness < 0 || brightness > 100)
	{
		return NYX_ERROR_INVALID_VALUE;
	}

	if (backend == TORCH_BACKEND_MTK)
	{
		return mtk_set(brightness) ? NYX_ERROR_NONE : NYX_ERROR_INVALID_OPERATION;
	}

	if (backend == TORCH_BACKEND_SWITCH_FILE)
	{
		/* On or off: the switch has no brightness of its own. */
		if (!file_write_int(torch_switch_file, brightness > 0 ? 1 : 0))
		{
			return NYX_ERROR_INVALID_OPERATION;
		}

		switch_file_brightness = brightness > 0 ? 100 : 0;
		return NYX_ERROR_NONE;
	}

	return sysfs_set(brightness) ? NYX_ERROR_NONE : NYX_ERROR_INVALID_OPERATION;
}

nyx_error_t led_get_brightness(nyx_device_handle_t handle,
                               int32_t *brightness_out_ptr)
{
	int value = 0, enabled = 1;

	if (NULL == handle)
	{
		return NYX_ERROR_INVALID_HANDLE;
	}

	if (NULL == brightness_out_ptr)
	{
		return NYX_ERROR_INVALID_VALUE;
	}

	if (backend == TORCH_BACKEND_MTK)
	{
		/*
		 * The ioctl interface is write-only - there is no GET_ONOFF - so this
		 * reports what we last set, as the hybris backend does for the same
		 * reason.
		 */
		*brightness_out_ptr = mtk_brightness;
		return NYX_ERROR_NONE;
	}

	if (backend == TORCH_BACKEND_SWITCH_FILE)
	{
		/* rear_flash cannot be read back either: report what was last set. */
		*brightness_out_ptr = switch_file_brightness;
		return NYX_ERROR_NONE;
	}

	if (!file_read_int(torch_brightness_path, &value))
	{
		return NYX_ERROR_DEVICE_UNAVAILABLE;
	}

	/*
	 * An armed current with the switch off is not light, so report it as off
	 * rather than as whatever was left in the brightness node.
	 */
	if (torch_switch_path && file_read_int(torch_switch_path, &enabled) && enabled == 0)
	{
		value = 0;
	}

	*brightness_out_ptr = (value * 100 + torch_max_brightness / 2) /
	                      torch_max_brightness;
	return NYX_ERROR_NONE;
}
