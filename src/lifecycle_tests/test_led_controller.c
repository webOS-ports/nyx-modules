// Copyright (c) 2026 Herman van Hazendonk <github.com@herrie.org>
// SPDX-License-Identifier: Apache-2.0

/* The LED controller module, on sysfs lights.
 * Build and run: src/lifecycle_tests/run-host-tests.sh */

#include "lifecycle.h"

/* It calls the lights HAL through a member of this name. */
#undef open
#include "../led_controller/led_controller.c"

nyx_error_t nyx_led_controller_core_configuration_get_param(
    nyx_led_controller_core_configuration_handle_t handle,
    nyx_led_controller_parameter_type_t param, int32_t *value_out_ptr)
{
	(void) handle;
	(void) param;
	*value_out_ptr = 0;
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

int main(int argc, char **argv)
{
	lc_init(&argc, &argv);
	g_test_add_func("/lifecycle/led-controller/open-close", test_open_close);
	g_test_add_func("/lifecycle/led-controller/no-lights", test_no_lights);
	return g_test_run();
}
