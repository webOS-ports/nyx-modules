// Copyright (c) 2010-2018 LG Electronics, Inc.
// Copyright (c) 2013 Simon Busch <morphis@gravedo.de>
// Copyright (c) 2009-2013 Michael 'Mickey' Lauer <mlauer@vanille-media.de>
// Copyright (c) 2018 Herman van Hazendonk <github.com@herrie.org>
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

#include <string.h>
#include <stdlib.h>
#include <errno.h>
#include <stdio.h>
#include <unistd.h>
#include <linux/input.h>
#include <fcntl.h>
#include <glib.h>
#include <libudev.h>
#include <sys/ioctl.h>

#include <nyx/nyx_module.h>
#include <nyx/module/nyx_utils.h>
#include <nyx/module/nyx_log.h>
#include <nyx/module/nyx_device_haptics_internal.h>
#include "msgid.h"
#include "nyx_conf.h"

NYX_DECLARE_MODULE(NYX_DEVICE_HAPTICS, "Main");

#ifndef HAPTICS_VIBRATOR_GPIO_PATH
#define HAPTICS_VIBRATOR_GPIO_PATH "/dev/input/by-path/platform-vibrator-event"
#endif

/*
 * Force feedback haptics that cannot play FF_RUMBLE (Cirrus cs40l26 on the Pixel 6a,
 * and the other LRA drivers that only offer FF_PERIODIC) are driven with a sine of
 * this period (ms) and magnitude (0..0x7fff). The sine wants to sit near the
 * actuator's resonance, ~170 Hz for the cs40l26. Both can be set in nyx.conf:
 *   [module.haptics]
 *   ff_device=/dev/input/event2
 *   ff_period_ms=6
 *   ff_magnitude=24576
 */
#define HAPTICS_FF_PERIOD_MS_DEFAULT   6
#define HAPTICS_FF_MAGNITUDE_DEFAULT   0x6000

/* Durations (ms) used for the named effects requested by LunaSysMgr */
#define HAPTICS_EFFECT_TAP_DURATION            50
#define HAPTICS_EFFECT_NOTIFICATION_DURATION   300
#define HAPTICS_EFFECT_ALERT_PULSES            3
#define HAPTICS_EFFECT_ALERT_ON                500
#define HAPTICS_EFFECT_ALERT_OFF               500
#define HAPTICS_EFFECT_RINGTONE_PULSES         4
#define HAPTICS_EFFECT_RINGTONE_ON             800
#define HAPTICS_EFFECT_RINGTONE_OFF            400

typedef struct {
	/* nyx-lib casts haptics devices to nyx_haptics_device_t to service
	 * nyx_haptics_get_effect_id()/dampening factor accessors, so the
	 * parent must be the full haptics device struct, not nyx_device_t. */
	nyx_haptics_device_t _parent;
	gchar *path;                  /* path for duration */
	gchar *path_activation;       /* path for activating the vibrator */
	gchar *path_state;            /* leds class: brightness to hold while active */
	int fd_ioctl;
	struct ff_effect ff;
	guint fulltimeoutwatch;
	guint smalltimeoutwatch;      /* the pattern's next phase, on or off */
	guint don;
	guint doff;
	gboolean on;
	guint pulses;
	int32_t effect_counter;
	/* Force feedback without FF_RUMBLE: one FF_PERIODIC buzz per call, the pulses of a
	 * pattern timed here (such drivers play an effect once whatever the play count). */
	gboolean ff_periodic;
	guint ff_period_ms;
	gint ff_magnitude;
} haptics_device_t;

static void clean_timeouts(haptics_device_t *device);


static gchar* find_haptics_device_timed_output(void)
{
	struct udev *udev;
	struct udev_enumerate *enumerator;
	struct udev_list_entry *devices;
	gchar *path = NULL;
	struct udev_device *device;
	struct udev_list_entry *l;

	udev = udev_new();
	if (!udev) {
		nyx_error(MSGID_NYX_MOD_UDEV_ERR, 0, "Could not initialize udev component");
		return NULL;
	}

	enumerator = udev_enumerate_new(udev);
	udev_enumerate_add_match_subsystem(enumerator, "timed_output");
	udev_enumerate_scan_devices(enumerator);

	devices = udev_enumerate_get_list_entry(enumerator);
	if (devices != NULL) {
		for (l = devices; l != NULL; l = udev_list_entry_get_next(l)) {
			device = udev_device_new_from_syspath(udev, udev_list_entry_get_name(l));
			if (device == NULL)
				continue;

			nyx_debug("Found possible vibrator device: %s", udev_list_entry_get_name(l));
			path = g_strdup(udev_device_get_syspath(device));
			udev_device_unref(device);
			break;
		}
	}
	else {
		nyx_error(MSGID_NYX_MOD_HAPTICS_NODEVICE_ERR, 0, "Did not find any devices matching the vibrator subsystem");
	}

	udev_enumerate_unref(enumerator);
	udev_unref(udev);

	return path;
}

static gchar* find_haptics_device_leds(void)
{
	struct udev *udev;
	gchar *path = NULL;
	struct udev_device *device;

	udev = udev_new();
	if (!udev) {
		nyx_error(MSGID_NYX_MOD_UDEV_ERR, 0, "Could not initialize udev component");
		return NULL;
	}

	device = udev_device_new_from_syspath(udev, "/sys/class/leds/vibrator");
	if (!device) {
		nyx_error(MSGID_NYX_MOD_HAPTICS_NODEVICE_ERR, 0, "Did not find any devices matching the vibrator subsystem");
	}
	else {
		nyx_debug("Found possible vibrator device: %s", "/sys/class/leds/vibrator");
		path = g_strdup(udev_device_get_syspath(device));
		udev_device_unref(device);
	}
	udev_unref(udev);

	return path;
}

#define FF_BITS_LEN ((FF_MAX / 8) + 1)

static gboolean bit_is_set(const unsigned char *bits, int code)
{
	return (bits[code / 8] >> (code % 8)) & 1;
}

/*
 * Open a force-feedback input device and say how it has to be driven.
 *
 * In order: [module.haptics] ff_device= in nyx.conf, the by-path link PinePhone Pro
 * devices have, then a scan of /dev/input/event* for the first node that does
 * force feedback and is not on USB or Bluetooth (a game controller's rumble is not
 * the phone's motor). A node that plays FF_RUMBLE is driven as before; one that only
 * has FF_PERIODIC with FF_SINE gets ff_periodic. Returns the fd, or -1.
 */
static int open_ff_device(haptics_device_t *device)
{
	gchar *configured = nyx_conf_get_path("module.haptics", "ff_device");
	gchar *path = NULL;
	int fd = -1;
	unsigned char evbits[(EV_MAX / 8) + 1];
	unsigned char ffbits[FF_BITS_LEN];
	gchar *value;
	int i;

	device->ff_period_ms = HAPTICS_FF_PERIOD_MS_DEFAULT;
	device->ff_magnitude = HAPTICS_FF_MAGNITUDE_DEFAULT;

	value = nyx_conf_get_path("module.haptics", "ff_period_ms");
	if (value) {
		long v = strtol(value, NULL, 0);
		if (v > 0 && v < 1000) device->ff_period_ms = (guint) v;
		g_free(value);
	}
	value = nyx_conf_get_path("module.haptics", "ff_magnitude");
	if (value) {
		long v = strtol(value, NULL, 0);
		if (v > 0 && v <= 0x7fff) device->ff_magnitude = (gint) v;
		g_free(value);
	}

	if (configured) {
		fd = open(configured, O_RDWR | O_CLOEXEC);
		if (fd >= 0)
			path = g_strdup(configured);
		else
			nyx_error(MSGID_NYX_MOD_HAPTICS_NODEVICE_ERR, 0, "Cannot open ff_device %s: %s", configured, strerror(errno));
		g_free(configured);
	}
	if (fd < 0) {
		fd = open(HAPTICS_VIBRATOR_GPIO_PATH, O_RDWR | O_CLOEXEC);
		if (fd >= 0)
			path = g_strdup(HAPTICS_VIBRATOR_GPIO_PATH);
	}
	for (i = 0; fd < 0 && i < 64; i++) {
		struct input_id id;
		gchar *node = g_strdup_printf("/dev/input/event%d", i);
		int f = open(node, O_RDWR | O_CLOEXEC);

		if (f < 0) {
			g_free(node);
			continue;
		}
		memset(evbits, 0, sizeof(evbits));
		memset(ffbits, 0, sizeof(ffbits));
		if (ioctl(f, EVIOCGBIT(0, sizeof(evbits)), evbits) < 0 || !bit_is_set(evbits, EV_FF) ||
		    ioctl(f, EVIOCGBIT(EV_FF, sizeof(ffbits)), ffbits) < 0 ||
		    ioctl(f, EVIOCGID, &id) < 0 || id.bustype == BUS_USB || id.bustype == BUS_BLUETOOTH ||
		    !(bit_is_set(ffbits, FF_RUMBLE) || (bit_is_set(ffbits, FF_PERIODIC) && bit_is_set(ffbits, FF_SINE)))) {
			close(f);
			g_free(node);
			continue;
		}
		fd = f;
		path = node;
	}
	if (fd < 0)
		return -1;

	memset(ffbits, 0, sizeof(ffbits));
	if (ioctl(fd, EVIOCGBIT(EV_FF, sizeof(ffbits)), ffbits) < 0) {
		close(fd);
		g_free(path);
		return -1;
	}
	device->ff_periodic = !bit_is_set(ffbits, FF_RUMBLE);
	if (device->ff_periodic && !(bit_is_set(ffbits, FF_PERIODIC) && bit_is_set(ffbits, FF_SINE))) {
		nyx_error(MSGID_NYX_MOD_HAPTICS_NODEVICE_ERR, 0, "%s does force feedback but neither FF_RUMBLE nor FF_PERIODIC/FF_SINE", path);
		close(fd);
		g_free(path);
		return -1;
	}
	device->ff.id = -1;
	nyx_info(MSGID_NYX_MOD_HAPTICS_NODEVICE_ERR, 0, "haptics: force feedback on %s (%s)", path,
	         device->ff_periodic ? "FF_PERIODIC sine" : "FF_RUMBLE");
	g_free(path);
	return fd;
}

nyx_error_t nyx_module_open(nyx_instance_t instance, nyx_device_t** device)
{
	gchar *vibrator_path = NULL;
	haptics_device_t *haptics_device;

	haptics_device = g_new0(haptics_device_t, 1);

	if (G_UNLIKELY(!haptics_device))
		return NYX_ERROR_OUT_OF_MEMORY;

	nyx_module_register_method(instance, (nyx_device_t*) haptics_device,
			NYX_HAPTICS_VIBRATE_MODULE_METHOD, "haptics_vibrate");
	nyx_module_register_method(instance, (nyx_device_t*) haptics_device,
			NYX_HAPTICS_CANCEL_MODULE_METHOD, "haptics_cancel");
	nyx_module_register_method(instance, (nyx_device_t*) haptics_device,
			NYX_HAPTICS_CANCEL_ALL_MODULE_METHOD, "haptics_cancel_all");
	nyx_module_register_method(instance, (nyx_device_t*) haptics_device,
			NYX_HAPTICS_GET_EFFECT_ID_MODULE_METHOD, "haptics_get_effect_id");

	vibrator_path = find_haptics_device_timed_output();
	if (vibrator_path) {
		/* found it ! */
		haptics_device->path = g_build_filename(vibrator_path, "enable", NULL);
		haptics_device->path_activation = NULL; /* for clarity's sake */
		haptics_device->path_state = NULL;
	}
	else {
		/* try the leds class vibrator */
		vibrator_path = find_haptics_device_leds();
		
		if (vibrator_path) {
			haptics_device->path = g_build_filename(vibrator_path, "duration", NULL);
			haptics_device->path_activation = g_build_filename(vibrator_path, "activate", NULL);
			haptics_device->path_state = g_build_filename(vibrator_path, "state", NULL);
		}
		else {
			haptics_device->fd_ioctl = open_ff_device(haptics_device);
		}
	}
	if (!vibrator_path && haptics_device->fd_ioctl<=0) {
		nyx_error(MSGID_NYX_MOD_HAPTICS_NODEVICE_ERR, 0, "Could not find a vibrator device");
		g_free(haptics_device);
		return NYX_ERROR_DEVICE_UNAVAILABLE;
	}

	g_free(vibrator_path);

	*device = (nyx_device_t*) haptics_device;

	return NYX_ERROR_NONE;
}

nyx_error_t nyx_module_close(nyx_device_t* device)
{
	haptics_device_t *haptics_device = (haptics_device_t*) device;

	if (device == NULL)
		return NYX_ERROR_INVALID_HANDLE;

	/* A ringtone/alert pattern may still have timers queued; they would
	 * fire on freed memory. */
	clean_timeouts(haptics_device);

	if(haptics_device->fd_ioctl>0) {
		close(haptics_device->fd_ioctl); 
		haptics_device->fd_ioctl = 0; 
	}

	g_free(haptics_device->path);
	if(haptics_device->path_activation) g_free(haptics_device->path_activation);
	if(haptics_device->path_state) g_free(haptics_device->path_state);
	g_free(haptics_device);

	return NYX_ERROR_NONE;
}

static gboolean file_set_contents(const char *filename, const char *content, unsigned int length)
{
	int fd;

	fd = open(filename, O_WRONLY);
	if (fd < 0)
		return FALSE;

	if (write(fd, content, length) < 0) {
		close(fd);
		return FALSE;
	}

	close(fd);

	return TRUE;
}

static void ff_stop(haptics_device_t *device)
{
	if (device->fd_ioctl > 0 && device->ff.id >= 0) {
		struct input_event ff_event;
		memset(&ff_event, 0, sizeof(ff_event));
		ff_event.type = EV_FF;
		ff_event.code = device->ff.id;
		ff_event.value = 0;
		if (write(device->fd_ioctl, &ff_event, sizeof ff_event) < 0)
			nyx_debug("Failed to write EV_FF stop event: %s", strerror(errno));
		ioctl(device->fd_ioctl, EVIOCRMFF, device->ff.id);
		device->ff.id = -1;
	}
}

/* One buzz of the given length on a force feedback device that only does FF_PERIODIC. The
 * previous effect is removed first: these drivers have a handful of effect slots. */
static gboolean ff_buzz(haptics_device_t *device, int duration)
{
	struct input_event ff_event;

	ff_stop(device);
	if (duration <= 0)
		return TRUE;

	memset(&device->ff, 0, sizeof(device->ff));
	device->ff.type = FF_PERIODIC;
	device->ff.id = -1;
	device->ff.replay.length = duration;
	device->ff.replay.delay = 0;
	device->ff.u.periodic.waveform = FF_SINE;
	device->ff.u.periodic.period = device->ff_period_ms;
	device->ff.u.periodic.magnitude = device->ff_magnitude;
	if (ioctl(device->fd_ioctl, EVIOCSFF, &device->ff) < 0) {
		nyx_error(MSGID_NYX_MOD_HAPTICS_NODEVICE_ERR, 0, "EVIOCSFF failed: %s", strerror(errno));
		device->ff.id = -1;
		return FALSE;
	}

	memset(&ff_event, 0, sizeof(ff_event));
	ff_event.type = EV_FF;
	ff_event.code = device->ff.id;
	ff_event.value = 1;
	if (write(device->fd_ioctl, &ff_event, sizeof ff_event) < 0) {
		nyx_debug("Failed to write EV_FF play event: %s", strerror(errno));
		return FALSE;
	}
	return TRUE;
}

static gboolean enable_vibrator(haptics_device_t *device, int duration)
{
	gboolean ret;

	if (duration < 0)
		duration = 0;

	if (device->fd_ioctl > 0 && device->ff_periodic) {
		ret = ff_buzz(device, duration);
		device->on = (duration > 0 && ret);
		return ret;
	}

	/* On the leds-class interface a stop is a write of "0" to activate;
	 * activating with a zero duration is driver-defined and may vibrate
	 * indefinitely. */
	if (duration == 0 && device->path_activation) {
		device->on = FALSE;
		return file_set_contents(device->path_activation, "0", 1);
	}

	/* The leds class exposes the vibrator through the "transient" trigger,
	 * whose "state" is the brightness to hold *while* the pulse runs; when
	 * the timer expires the LED is restored to the opposite of it. The file
	 * defaults to 0, so activating without setting it first drives the motor
	 * off for the duration and then hard on -- for good. Nothing else can
	 * clear that either: once the timer has fired the trigger considers
	 * itself inactive, so a later write of 0 to "activate" is ignored. Write
	 * it every time rather than once at open: it is a single small write,
	 * and whatever else may have touched the node in between does not get to
	 * decide whether the phone stops buzzing. */
	if (device->path_state)
		file_set_contents(device->path_state, "1", 1);

	gchar *content = g_strdup_printf("%d", duration);
	ret = file_set_contents(device->path, content, strlen(content));

	if(TRUE==ret && device->path_activation) {
		ret = file_set_contents(device->path_activation, "1", 1);
	}

	device->on = (duration > 0);

	g_free(content);
	return ret;
}

static void clean_timeouts(haptics_device_t *device)
{
	if (device->smalltimeoutwatch > 0) {
		g_source_remove(device->smalltimeoutwatch);
		device->smalltimeoutwatch = 0;
	}

	if (device->fulltimeoutwatch > 0) {
		g_source_remove(device->fulltimeoutwatch);
		device->fulltimeoutwatch = 0;
	}
	
	if (device->fd_ioctl>0)
		ff_stop(device);

	device->pulses = 0;
	device->on = FALSE;
}

static gboolean vibrate_timeout_cb(gpointer data)
{
	haptics_device_t *device = data;

	/* This source is removed by returning FALSE; forget the id so
	 * clean_timeouts() does not remove the currently-dispatching source. */
	device->fulltimeoutwatch = 0;
	clean_timeouts(device);
	return FALSE;
}

static gboolean vibrate_oneshot(haptics_device_t *device, int milliseconds)
{
	if (milliseconds < 50)
		milliseconds = 50;

	/* A pattern is playing; treat the one-shot as merged into it rather
	 * than erroring out (tap feedback during a ringtone/alert). */
	if (device->pulses > 0)
		return TRUE;

	clean_timeouts(device);
	return enable_vibrator(device, milliseconds);
}

static gboolean toggle_timeout(gpointer data)
{
	haptics_device_t *device = data;

	nyx_debug("on = %d, pulses = %d", (guint) device->on, (guint) device->pulses);

	/* This source ends here whatever comes next. Every phase that follows
	 * is kept in smalltimeoutwatch, the pulse-on one too, so that
	 * clean_timeouts() can remove it: an untracked one fired after a
	 * cancel and started the pattern again, with nothing left to stop it. */
	device->smalltimeoutwatch = 0;

	if (device->pulses == 0)
		return FALSE;

	if (device->on == FALSE) {
		enable_vibrator(device, device->don);
		device->smalltimeoutwatch = g_timeout_add(device->don, toggle_timeout, device);
	}
	else {
		device->pulses--;
		device->on = FALSE;
		if (device->pulses > 0)
			device->smalltimeoutwatch = g_timeout_add(device->doff, toggle_timeout, device);
	}

	return FALSE;
}

static gboolean vibrate_pattern(haptics_device_t *device, int pulses, int delay_on, int delay_off)
{
	nyx_debug("%s pulses=%i delay_on=%i delay_off=%i", __PRETTY_FUNCTION__, pulses, delay_on, delay_off);

	if (device->pulses > 0 || device->fulltimeoutwatch > 0)
		return FALSE;

	if (pulses < 1 || delay_on < 50 || delay_off < 50)
		return FALSE;

	device->don = delay_on;
	device->doff = delay_off;
	device->pulses = pulses;
	/* Left set by a one-shot or by the last pulse of a finished pattern;
	 * the pattern starts with a pulse, not with a gap. */
	device->on = FALSE;

	toggle_timeout(device);

	return TRUE;
}

nyx_error_t haptics_vibrate(nyx_device_t *device, nyx_haptics_configuration_t configuration)
{
	haptics_device_t *haptics_device = (haptics_device_t*) device;
	guint pulses = 0;
	guint delay_on = 0;
	guint delay_off = 0;
	gint one_shot = 0;

	nyx_debug("%s", __PRETTY_FUNCTION__);

	switch (configuration.type) {
	case NYX_HAPTICS_EFFECT_UNDEFINED:
		/* A negative period or duration means nothing, and a negative
		 * duration would end up in the unsigned pulse count. Refused, as
		 * the hybris module refuses them. */
		if (configuration.period < 0 || configuration.duration < 0)
			return NYX_ERROR_INVALID_VALUE;
		if (configuration.period > 0) {
			pulses = configuration.duration / configuration.period;
			delay_off = configuration.period / 2;
			delay_on = configuration.period / 2;
			if (pulses < 1) {
				/* duration shorter than one period (the Phone
				 * dialpad sends period 100, duration 10): one
				 * blip of the requested duration, not an error */
				one_shot = configuration.duration;
			}
		}
		else {
			/* no period given: single vibration for the full duration */
			one_shot = configuration.duration;
		}
		break;
	case NYX_HAPTICS_EFFECT_TAPUP:
	case NYX_HAPTICS_EFFECT_TAPDOWN:
		one_shot = HAPTICS_EFFECT_TAP_DURATION;
		break;
	case NYX_HAPTICS_EFFECT_NOTIFICATION:
		one_shot = HAPTICS_EFFECT_NOTIFICATION_DURATION;
		break;
	case NYX_HAPTICS_EFFECT_ALERT:
		pulses = HAPTICS_EFFECT_ALERT_PULSES;
		delay_on = HAPTICS_EFFECT_ALERT_ON;
		delay_off = HAPTICS_EFFECT_ALERT_OFF;
		break;
	case NYX_HAPTICS_EFFECT_RINGTONE:
		pulses = HAPTICS_EFFECT_RINGTONE_PULSES;
		delay_on = HAPTICS_EFFECT_RINGTONE_ON;
		delay_off = HAPTICS_EFFECT_RINGTONE_OFF;
		break;
	default:
		break;
	}

	if (one_shot <= 0 && pulses < 1) {
		nyx_debug("No pulses!");
		return NYX_ERROR_INVALID_VALUE;
	}

	if (haptics_device->fd_ioctl>0 && !haptics_device->ff_periodic) {
		int play_count, total_ms;

		/* Clear any previous effect and timer BEFORE starting the new one.
		 * Doing this after the play (as it was) wrote the EV_FF stop event and
		 * EVIOCRMFF for the effect we had just started, microseconds later, so
		 * the motor never perceptibly moved - vibration appeared dead on
		 * FF/gpio-vibrator devices (e.g. PinePhone Pro). */
		clean_timeouts(haptics_device);

		/* Build the rumble effect. A pattern (alert/ringtone/period-based) is
		 * rendered by the effect's own repeat: replay.length is one buzz,
		 * replay.delay the gap before each, and playing with value=pulses
		 * repeats it - so the FF path pulses like the leds path instead of
		 * running one continuous buzz for the whole duration. */
		memset(&haptics_device->ff, 0, sizeof(haptics_device->ff));
		haptics_device->ff.type = FF_RUMBLE,
		haptics_device->ff.id = -1;
		if (one_shot > 0) {
			haptics_device->ff.replay.length = one_shot;
			haptics_device->ff.replay.delay = 0;
			play_count = 1;
			total_ms = one_shot;
		}
		else {
			haptics_device->ff.replay.length = delay_on;
			haptics_device->ff.replay.delay = delay_off;
			play_count = pulses;
			total_ms = pulses * (delay_on + delay_off);
		}
		haptics_device->ff.u.rumble.strong_magnitude = 0xc000;
		haptics_device->ff.u.rumble.weak_magnitude = 0;
		ioctl(haptics_device->fd_ioctl, EVIOCSFF, &(haptics_device->ff));

		/* play - value is the repeat count */
		struct input_event ff_event;
		memset(&ff_event, 0, sizeof(ff_event));
		ff_event.type = EV_FF;
		ff_event.code = haptics_device->ff.id;
		ff_event.value = play_count;

		if (write(haptics_device->fd_ioctl, &ff_event, sizeof ff_event) < 0)
			nyx_debug("Failed to write EV_FF play event: %s", strerror(errno));

		/* timeout to stop vibration - tracked so cancel/close can
		 * remove it; an untracked watch would fire after the device
		 * is freed */
		haptics_device->fulltimeoutwatch = g_timeout_add(total_ms, vibrate_timeout_cb, device);
    }
	else if (one_shot > 0) {
		if (vibrate_oneshot(haptics_device, one_shot) == FALSE)
			return NYX_ERROR_DEVICE_UNAVAILABLE;
	}
	else {
		if (vibrate_pattern(haptics_device, pulses, delay_on, delay_off) == FALSE)
			return NYX_ERROR_INVALID_VALUE;
	}

	haptics_device->effect_counter++;

	if (haptics_device->effect_counter <= 0)
		haptics_device->effect_counter = 1;

	haptics_device->_parent.haptic_effect_id = haptics_device->effect_counter;

	return NYX_ERROR_NONE;
}

/* One effect plays at a time, each new one replacing the last, so the id is
 * not looked at: whatever plays is stopped. A caller tracking several effects
 * has to cancel only the newest (luna-haptics does). */
nyx_error_t haptics_cancel(nyx_device_t *device, [[maybe_unused]] int32_t id)
{
	haptics_device_t *haptics_device = (haptics_device_t*) device;

	if (device == NULL)
		return NYX_ERROR_INVALID_HANDLE;

	clean_timeouts(haptics_device);
	enable_vibrator(haptics_device, 0);

	return NYX_ERROR_NONE;
}

nyx_error_t haptics_cancel_all(nyx_device_t *device)
{
	return haptics_cancel(device, 0);
}
