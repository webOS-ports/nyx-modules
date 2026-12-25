// Copyright (c) 2026 Herman van Hazendonk <github.com@herrie.org>
// SPDX-License-Identifier: Apache-2.0

/* The LED controller module, on sysfs lights and on a lights HAL.
 * Build and run: src/lifecycle_tests/run-host-tests.sh */

#include "lifecycle.h"

#include <libudev.h>

/* The backlight class, as udev lists it. */
struct udev_list_entry { const char *path; const char *type; struct udev_list_entry *next; };
static struct udev_list_entry *backlights;
static int udev_objects;

static void *fake_new(void *object)
{
	udev_objects++;
	return object;
}

static struct udev_list_entry *fake_backlight(const char *path)
{
	struct udev_list_entry *l;

	for (l = backlights; l && strcmp(l->path, path) != 0; l = l->next)
		;

	/* One without a type is gone by the time it is looked at. */
	return l && l->type ? fake_new(l) : NULL;
}

#define udev_new() ((struct udev *) fake_new(&udev_objects))
#define udev_unref(u) ((void) (u), udev_objects--)
#define udev_enumerate_new(u) ((void) (u), (struct udev_enumerate *) fake_new(&udev_objects))
#define udev_enumerate_unref(e) ((void) (e), udev_objects--)
#define udev_enumerate_add_match_subsystem(e, s) g_assert_cmpstr(s, ==, "backlight")
#define udev_enumerate_scan_devices(e) ((void) (e))
#define udev_enumerate_get_list_entry(e) ((void) (e), backlights)
#define udev_list_entry_get_next(l) ((l)->next)
#define udev_list_entry_get_name(l) ((l)->path)
#define udev_device_new_from_syspath(u, p) ((struct udev_device *) fake_backlight(p))
#define udev_device_unref(d) ((void) (d), udev_objects--)
#define udev_device_get_sysattr_value(d, a) (((struct udev_list_entry *) (d))->type)
#define udev_device_get_syspath(d) (((struct udev_list_entry *) (d))->path)

/* It calls the lights HAL through a member of this name. */
#undef open
#include "../led_controller/led_controller.c"

/* The effect's configuration, which nyx-lib keeps. */
#define PARAM_MISSING G_MININT32
static int32_t params[NYX_LED_CONTROLLER_CORE_EFFECT_COLOUR_BLUE + 1];

nyx_error_t nyx_led_controller_core_configuration_get_param(
    nyx_led_controller_core_configuration_handle_t handle,
    nyx_led_controller_parameter_type_t param, int32_t *value_out_ptr)
{
	(void) handle;
	g_assert_cmpint(param, <, G_N_ELEMENTS(params));

	if (params[param] == PARAM_MISSING)
		return NYX_ERROR_NOT_FOUND;

	*value_out_ptr = params[param];
	return NYX_ERROR_NONE;
}

static void test_open_close(void)
{
	lc_usage_t before;
	int n;

	lc_setup();
	lc_file("/sys/class/leds/red/brightness", "0");
	lc_file("/sys/class/leds/red/max_brightness", "255");
	lc_file("/sys/class/leds/red/trigger", "[none] timer\n");
	lc_file("/sys/class/leds/lcd-backlight/brightness", "10");
	lc_file("/sys/class/leds/lcd-backlight/max_brightness", "255");
	/* The first look for the lights HAL keeps what it loaded. */
	(void) lights_hal_load();
	before = lc_usage();

	for (n = 0; n < 3; n++) {
		nyx_device_t *device = NULL;

		g_assert_cmpint(nyx_module_open(NULL, &device), ==, NYX_ERROR_NONE);
		g_assert_nonnull(device);
		g_assert_true(core_set(255, 0, 0, 500, 500));
		lc_expect_file("/sys/class/leds/red/brightness", "255");
		g_assert_cmpint(nyx_module_close(device), ==, NYX_ERROR_NONE);
		lc_expect_nothing_left(before);
	}

	lc_teardown();
}

static void test_no_lights(void)
{
	nyx_device_t *device = NULL;
	lc_usage_t before;

	lc_setup();
	(void) lights_hal_load();
	before = lc_usage();
	g_assert_cmpint(nyx_module_open(NULL, &device), !=, NYX_ERROR_NONE);
	g_assert_null(device);
	lc_expect_nothing_left(before);
	lc_teardown();
}

/* ------------------------------------------------------------- effects -- */

static nyx_device_t *device;
static int answers;
static nyx_callback_status_t last_status;

static void on_done(nyx_device_handle_t handle, nyx_callback_status_t status, void *context)
{
	g_assert_true(handle == device);
	g_assert_true(context == &answers);
	last_status = status;
	answers++;
}

static void expect_backlight(int lcd, int keypad, nyx_callback_status_t status)
{
	nyx_led_controller_effect_t effect;
	int before = answers;

	memset(&effect, 0, sizeof(effect));
	effect.required.led = NYX_LED_CONTROLLER_BACKLIGHT_LEDS;
	effect.required.effect = NYX_LED_CONTROLLER_EFFECT_LED_SET;
	effect.backlight.brightness_lcd = lcd;
	effect.backlight.brightness_keypad = keypad;
	effect.backlight.callback = on_done;
	effect.backlight.callback_context = &answers;
	g_assert_cmpint(led_controller_execute_effect(device, effect), ==, NYX_ERROR_NONE);
	g_assert_cmpint(answers, ==, before + 1);
	g_assert_cmpint(last_status, ==, status);
}

static nyx_error_t notify(nyx_led_controller_effect_type_t type, int brightness, int r, int g,
                          int b)
{
	nyx_led_controller_effect_t effect;

	memset(&effect, 0, sizeof(effect));
	effect.required.led = NYX_LED_CONTROLLER_CENTER_LED;
	effect.required.effect = type;
	effect.core_configuration = (nyx_led_controller_core_configuration_handle_t) &params;
	params[NYX_LED_CONTROLLER_CORE_EFFECT_BRIGHTNESS] = brightness;
	params[NYX_LED_CONTROLLER_CORE_EFFECT_COLOUR_RED] = r;
	params[NYX_LED_CONTROLLER_CORE_EFFECT_COLOUR_GREEN] = g;
	params[NYX_LED_CONTROLLER_CORE_EFFECT_COLOUR_BLUE] = b;
	return led_controller_execute_effect(device, effect);
}

#define SET NYX_LED_CONTROLLER_EFFECT_LED_SET
#define PULSATE NYX_LED_CONTROLLER_EFFECT_LED_PULSATE
#define UNSET NYX_LED_CONTROLLER_CORE_COLOUR_UNSET

static void light(const char *name, const char *max)
{
	gchar *path = g_strdup_printf("/sys/class/leds/%s/brightness", name);

	lc_file(path, "0");
	g_free(path);
	path = g_strdup_printf("/sys/class/leds/%s/max_brightness", name);
	lc_file(path, max);
	g_free(path);
}

static void expect_light(const char *name, const char *value)
{
	gchar *path = g_strdup_printf("/sys/class/leds/%s/brightness", name);

	lc_expect_file(path, value);
	g_free(path);
}

static void open_module(void)
{
	device = NULL;
	g_assert_cmpint(nyx_module_open(NULL, &device), ==, NYX_ERROR_NONE);
	g_assert_nonnull(device);
}

static void close_module(void)
{
	g_assert_cmpint(nyx_module_close(device), ==, NYX_ERROR_NONE);
	g_assert_cmpint(udev_objects, ==, 0);
}

static void test_backlight_effect(void)
{
	nyx_led_controller_effect_t effect;

	lc_setup();
	light("lcd-backlight", "4095");
	light("keyboard-backlight", "200");
	light("core_navi_left", "10");
	light("core_navi_right", "10");
	open_module();

	expect_backlight(100, 50, NYX_CALLBACK_STATUS_DONE);
	expect_light("lcd-backlight", "4095");
	expect_light("keyboard-backlight", "100");
	expect_light("core_navi_left", "5");
	expect_light("core_navi_right", "5");

	/* Below zero is off for the display, and leaves the keys alone. */
	expect_backlight(-1, -1, NYX_CALLBACK_STATUS_DONE);
	expect_light("lcd-backlight", "0");
	expect_light("keyboard-backlight", "100");
	expect_light("core_navi_left", "5");
	expect_backlight(1000, 0, NYX_CALLBACK_STATUS_DONE);
	expect_light("lcd-backlight", "4095");
	expect_light("keyboard-backlight", "0");
	expect_light("core_navi_right", "0");

	/* Another effect does nothing, but is answered. */
	memset(&effect, 0, sizeof(effect));
	effect.required.led = NYX_LED_CONTROLLER_BACKLIGHT_LEDS;
	effect.required.effect = PULSATE;
	g_assert_cmpint(led_controller_execute_effect(device, effect), ==, NYX_ERROR_NONE);
	expect_light("lcd-backlight", "4095");

	/* Nodes that are gone. */
	lc_remove(lc_path("/sys/class/leds/core_navi_left"));
	expect_backlight(50, 50, NYX_CALLBACK_STATUS_FAILED);
	expect_light("core_navi_right", "5");
	lc_remove(lc_path("/sys/class/leds/lcd-backlight"));
	expect_backlight(50, 100, NYX_CALLBACK_STATUS_FAILED);
	expect_light("keyboard-backlight", "100");
	close_module();
	lc_teardown();
}

static void test_notification_effect(void)
{
	nyx_led_controller_effect_t effect;

	lc_setup();
	light("red", "255");
	light("green:status", "100");
	light("blue:indicator", "255");
	lc_file("/sys/class/leds/red/trigger", "[none] timer\n");
	lc_file("/sys/class/leds/red/delay_on", "");
	lc_file("/sys/class/leds/red/delay_off", "");
	open_module();

	/* No colour is grey; one is scaled by the brightness. */
	g_assert_cmpint(notify(SET, 255, UNSET, UNSET, UNSET), ==, NYX_ERROR_NONE);
	expect_light("red", "255");
	expect_light("green:status", "100");
	expect_light("blue:indicator", "255");
	g_assert_cmpint(notify(SET, 128, 255, UNSET, 100), ==, NYX_ERROR_NONE);
	expect_light("red", "128");
	expect_light("green:status", "0");
	expect_light("blue:indicator", "50");
	/* More than there is, and less. */
	g_assert_cmpint(notify(SET, 2550, 255, -7, UNSET), ==, NYX_ERROR_NONE);
	expect_light("red", "255");
	expect_light("green:status", "0");

	params[NYX_LED_CONTROLLER_CORE_EFFECT_FADE_IN] = 300;
	params[NYX_LED_CONTROLLER_CORE_EFFECT_FADE_OUT] = 700;
	g_assert_cmpint(notify(PULSATE, 255, 255, PARAM_MISSING, 0), ==, NYX_ERROR_NONE);
	lc_expect_file("/sys/class/leds/red/trigger", "timer");
	lc_expect_file("/sys/class/leds/red/delay_on", "300");
	lc_expect_file("/sys/class/leds/red/delay_off", "700");
	expect_light("red", "255");

	/* An effect that lacks something is refused. */
	g_assert_cmpint(notify(SET, PARAM_MISSING, 0, 0, 0), ==, NYX_ERROR_NOT_FOUND);
	g_assert_cmpint(notify(PULSATE, PARAM_MISSING, 0, 0, 0), ==, NYX_ERROR_NOT_FOUND);
	params[NYX_LED_CONTROLLER_CORE_EFFECT_FADE_OUT] = PARAM_MISSING;
	g_assert_cmpint(notify(PULSATE, 1, 0, 0, 0), ==, NYX_ERROR_NOT_FOUND);
	params[NYX_LED_CONTROLLER_CORE_EFFECT_FADE_IN] = PARAM_MISSING;
	g_assert_cmpint(notify(PULSATE, 1, 0, 0, 0), ==, NYX_ERROR_NOT_FOUND);
	expect_light("red", "255");
	g_assert_cmpint(notify((nyx_led_controller_effect_type_t) 99, 0, 0, 0, 0), ==,
	                NYX_ERROR_NONE);
	expect_light("red", "255");

	memset(&effect, 0, sizeof(effect));
	effect.required.led = NYX_LED_CONTROLLER_CENTER_LED;
	g_assert_cmpint(led_controller_execute_effect(device, effect), ==, NYX_ERROR_INVALID_VALUE);
	g_assert_cmpint(led_controller_execute_effect(NULL, effect), ==, NYX_ERROR_INVALID_HANDLE);
	effect.required.led = (nyx_led_controller_led_t) 0;
	g_assert_cmpint(led_controller_execute_effect(device, effect), ==,
	                NYX_ERROR_DEVICE_UNAVAILABLE);

	/* The channel's node is gone. */
	params[NYX_LED_CONTROLLER_CORE_EFFECT_FADE_IN] = 1;
	params[NYX_LED_CONTROLLER_CORE_EFFECT_FADE_OUT] = 1;
	lc_remove(lc_path("/sys/class/leds/red"));
	g_assert_cmpint(notify(SET, 255, 255, 0, 0), ==, NYX_ERROR_INVALID_OPERATION);
	g_assert_cmpint(notify(PULSATE, 255, 255, 0, 0), ==, NYX_ERROR_INVALID_OPERATION);
	close_module();
	lc_teardown();
}

static void test_get_state(void)
{
	nyx_led_controller_state_t state;

	lc_setup();
	light("lcd-backlight", "255");
	open_module();
	/* Looking whether it can be written to empties a plain file. */
	light("lcd-backlight", "255");
	g_assert_cmpint(led_controller_get_state(device, NYX_LED_CONTROLLER_BACKLIGHT_LEDS, NULL),
	                ==, NYX_ERROR_INVALID_VALUE);
	g_assert_cmpint(led_controller_get_state(device, NYX_LED_CONTROLLER_BACKLIGHT_LEDS, &state),
	                ==, NYX_ERROR_NONE);
	g_assert_cmpint(state, ==, NYX_LED_CONTROLLER_STATE_OFF);
	lc_file("/sys/class/leds/lcd-backlight/brightness", "3\n");
	g_assert_cmpint(led_controller_get_state(device, NYX_LED_CONTROLLER_BACKLIGHT_LEDS, &state),
	                ==, NYX_ERROR_NONE);
	g_assert_cmpint(state, ==, NYX_LED_CONTROLLER_STATE_ON);

	/* No notification light, and nothing to show one on. */
	g_assert_cmpint(led_controller_get_state(device, NYX_LED_CONTROLLER_CENTER_LED, &state), ==,
	                NYX_ERROR_DEVICE_UNAVAILABLE);
	g_assert_cmpint(notify(SET, 255, 255, 0, 0), ==, NYX_ERROR_DEVICE_UNAVAILABLE);
	lc_file("/sys/class/leds/lcd-backlight/brightness", "?\n");
	g_assert_cmpint(led_controller_get_state(device, NYX_LED_CONTROLLER_BACKLIGHT_LEDS, &state),
	                ==, NYX_ERROR_DEVICE_UNAVAILABLE);
	close_module();

	light("green", "255");
	open_module();
	g_assert_cmpint(led_controller_get_state(device, NYX_LED_CONTROLLER_CENTER_LED, &state), ==,
	                NYX_ERROR_NONE);
	g_assert_cmpint(state, ==, NYX_LED_CONTROLLER_STATE_OFF);
	g_assert_cmpint(notify(SET, 255, 0, 255, 0), ==, NYX_ERROR_NONE);
	g_assert_cmpint(led_controller_get_state(device, NYX_LED_CONTROLLER_CENTER_LED, &state), ==,
	                NYX_ERROR_NONE);
	g_assert_cmpint(state, ==, NYX_LED_CONTROLLER_STATE_ON);
	close_module();
	lc_teardown();
}

/* A mainline panel. The kernel documents "firmware" as the one to prefer. */
static void test_backlight_class(void)
{
	struct udev_list_entry raw = { "/sys/class/backlight/pwm", "raw", NULL };
	struct udev_list_entry platform = { "/sys/class/backlight/wled", "platform", &raw };
	struct udev_list_entry gone = { "/sys/class/backlight/gone", NULL, &platform };

	lc_setup();
	lc_file("/sys/class/backlight/pwm/brightness", "0");
	lc_file("/sys/class/backlight/pwm/max_brightness", "10");
	lc_file("/sys/class/backlight/wled/brightness", "0");
	lc_file("/sys/class/backlight/wled/max_brightness", "1000");
	backlights = &gone;
	open_module();
	expect_backlight(30, 0, NYX_CALLBACK_STATUS_DONE);
	lc_expect_file("/sys/class/backlight/wled/brightness", "300");
	lc_expect_file("/sys/class/backlight/pwm/brightness", "0");
	close_module();

	backlights = &raw;
	open_module();
	expect_backlight(30, 0, NYX_CALLBACK_STATUS_DONE);
	lc_expect_file("/sys/class/backlight/pwm/brightness", "3");
	close_module();

	/* Listed, but nothing to write to. */
	lc_remove(lc_path("/sys/class/backlight/pwm"));
	g_assert_cmpint(nyx_module_open(NULL, &device), ==, NYX_ERROR_DEVICE_UNAVAILABLE);
	g_assert_cmpint(udev_objects, ==, 0);
	backlights = NULL;
	lc_teardown();
}

/* ------------------------------------------------------ the lights HAL -- */

typedef struct {
	struct light_device_t device;   /* first: the module sees only this */
	struct light_state_t state;
	int sets;
	bool open;
	bool refuses;
} hal_light_t;

static hal_light_t hal_backlight, hal_keyboard, hal_notifications;

static int hal_set_light(struct light_device_t *dev, struct light_state_t const *state)
{
	hal_light_t *light = (hal_light_t *) dev;

	g_assert_true(light->open);

	if (light->refuses)
		return -EIO;

	light->state = *state;
	light->sets++;
	return 0;
}

static int hal_close(struct hw_device_t *dev)
{
	hal_light_t *light = (hal_light_t *) dev;

	g_assert_true(light->open);
	light->open = false;
	return 0;
}

static const char *hal_without;

static int hal_open(const struct hw_module_t *module, const char *id, struct hw_device_t **dev)
{
	hal_light_t *light = strcmp(id, LIGHT_ID_BACKLIGHT) == 0 ? &hal_backlight :
	                     strcmp(id, LIGHT_ID_KEYBOARD) == 0 ? &hal_keyboard : &hal_notifications;

	(void) module;

	if (g_strcmp0(id, hal_without) == 0)
		return -EINVAL;

	g_assert_false(light->open);
	memset(light, 0, sizeof(*light));
	light->open = true;
	light->device.set_light = hal_set_light;
	/* Plenty of HALs leave this out. */
	light->device.common.close = light == &hal_keyboard ? NULL : hal_close;
	*dev = &light->device.common;
	return 0;
}

static void test_hal(void)
{
	static struct hw_module_methods_t methods = { .open = hal_open };
	static struct hw_module_t module = { .methods = &methods };
	nyx_led_controller_state_t state;

	lc_setup();
	(void) lights_hal_load();
	lights_module = &module;
	open_module();

	/* The HAL has 255 for full brightness, the display manager 100. */
	expect_backlight(100, 50, NYX_CALLBACK_STATUS_DONE);
	g_assert_cmphex(hal_backlight.state.color, ==, 0xffffffff);
	g_assert_cmphex(hal_keyboard.state.color, ==, 0xff808080);
	g_assert_cmpint(hal_backlight.state.flashMode, ==, LIGHT_FLASH_NONE);
	expect_backlight(1, -1, NYX_CALLBACK_STATUS_DONE);
	g_assert_cmphex(hal_backlight.state.color, ==, 0xff030303);
	g_assert_cmpint(hal_keyboard.sets, ==, 1);
	expect_backlight(-1, 0, NYX_CALLBACK_STATUS_DONE);
	g_assert_cmphex(hal_backlight.state.color, ==, 0xff000000);
	g_assert_cmphex(hal_keyboard.state.color, ==, 0xff000000);

	g_assert_cmpint(notify(SET, 255, 255, 128, 0), ==, NYX_ERROR_NONE);
	g_assert_cmphex(hal_notifications.state.color, ==, 0xffff8000);
	params[NYX_LED_CONTROLLER_CORE_EFFECT_FADE_IN] = 300;
	params[NYX_LED_CONTROLLER_CORE_EFFECT_FADE_OUT] = 700;
	g_assert_cmpint(notify(PULSATE, 255, 0, 0, 255), ==, NYX_ERROR_NONE);
	g_assert_cmphex(hal_notifications.state.color, ==, 0xff0000ff);
	g_assert_cmpint(hal_notifications.state.flashMode, ==, LIGHT_FLASH_TIMED);
	g_assert_cmpint(hal_notifications.state.flashOnMS, ==, 300);
	g_assert_cmpint(hal_notifications.state.flashOffMS, ==, 700);

	/* It cannot be asked what it shows. */
	g_assert_cmpint(led_controller_get_state(device, NYX_LED_CONTROLLER_BACKLIGHT_LEDS, &state),
	                ==, NYX_ERROR_DEVICE_UNAVAILABLE);

	hal_keyboard.refuses = true;
	expect_backlight(100, 100, NYX_CALLBACK_STATUS_FAILED);
	hal_backlight.refuses = true;
	expect_backlight(100, 100, NYX_CALLBACK_STATUS_FAILED);
	hal_notifications.refuses = true;
	g_assert_cmpint(notify(SET, 255, 255, 0, 0), ==, NYX_ERROR_INVALID_OPERATION);
	close_module();
	g_assert_false(hal_backlight.open);
	g_assert_false(hal_notifications.open);
	hal_keyboard.open = false;

	/* The kernel has the light that the HAL lacks. */
	hal_without = LIGHT_ID_BACKLIGHT;
	light("lcd-backlight", "1000");
	open_module();
	expect_backlight(50, 100, NYX_CALLBACK_STATUS_DONE);
	expect_light("lcd-backlight", "500");
	g_assert_cmphex(hal_keyboard.state.color, ==, 0xffffffff);
	close_module();
	hal_keyboard.open = false;
	hal_without = NULL;
	lights_module = NULL;
	lc_teardown();
}

int main(int argc, char **argv)
{
	lc_init(&argc, &argv);
	g_test_add_func("/lifecycle/led-controller/open-close", test_open_close);
	g_test_add_func("/lifecycle/led-controller/no-lights", test_no_lights);
	g_test_add_func("/lifecycle/led-controller/backlight-effect", test_backlight_effect);
	g_test_add_func("/lifecycle/led-controller/notification-effect", test_notification_effect);
	g_test_add_func("/lifecycle/led-controller/get-state", test_get_state);
	g_test_add_func("/lifecycle/led-controller/backlight-class", test_backlight_class);
	g_test_add_func("/lifecycle/led-controller/hal", test_hal);
	return g_test_run();
}
