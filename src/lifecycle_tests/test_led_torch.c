// Copyright (c) 2026 Herman van Hazendonk <github.com@herrie.org>
// SPDX-License-Identifier: Apache-2.0

/* The torch module, for each of its backends.
 * Build and run: src/lifecycle_tests/run-host-tests.sh */

#include "lifecycle.h"

static int fake_flashlight_ioctl(int fd, unsigned long request, void *argument)
{
	(void) fd;
	(void) request;
	(void) argument;
	return 0;
}

#define TORCH_IOCTL fake_flashlight_ioctl
#include "../led_torch/led_torch.c"

static void lights(const char *path, const char *full)
{
	lc_usage_t before = lc_usage();
	int n;

	for (n = 0; n < 3; n++) {
		nyx_device_t *device = NULL;
		int32_t level = -1;

		g_assert_cmpint(nyx_module_open(NULL, &device), ==, NYX_ERROR_NONE);
		g_assert_nonnull(device);
		g_assert_cmpint(led_set_brightness(device, 100), ==, NYX_ERROR_NONE);

		if (path)
			lc_expect_file(path, full);

		g_assert_cmpint(led_get_brightness(device, &level), ==, NYX_ERROR_NONE);
		g_assert_cmpint(level, ==, 100);

		if (n % 2)
			g_assert_cmpint(led_set_brightness(device, 0), ==, NYX_ERROR_NONE);

		g_assert_cmpint(nyx_module_close(device), ==, NYX_ERROR_NONE);
		lc_expect_nothing_left(before);
	}
}

static void test_led_class(void)
{
	lc_setup();
	lc_file("/sys/class/leds/led:torch_0/brightness", "0");
	lc_file("/sys/class/leds/led:torch_0/max_brightness", "200");
	lc_file("/sys/class/leds/led:switch/brightness", "0");
	lights("/sys/class/leds/led:torch_0/brightness", "200");
	/* Closed while lit, as a service that is stopped does. */
	lc_expect_file("/sys/class/leds/led:switch/brightness", "0");
	lc_expect_file("/sys/class/leds/led:torch_0/brightness", "0");
	lc_teardown();
}

/* A plain LED class torch: no switch, and a max_brightness it has to read. */
static void test_led_class_plain(void)
{
	nyx_device_t *device = NULL;
	int32_t level = -1;

	lc_setup();
	lc_file("/sys/class/leds/white:torch/brightness", "7");
	lc_file("/sys/class/leds/white:torch/max_brightness", "20");

	/* What something else turned on, closing leaves alone. */
	g_assert_cmpint(nyx_module_open(NULL, &device), ==, NYX_ERROR_NONE);
	g_assert_cmpint(nyx_module_close(device), ==, NYX_ERROR_NONE);
	lc_expect_file("/sys/class/leds/white:torch/brightness", "7");

	g_assert_cmpint(nyx_module_open(NULL, &device), ==, NYX_ERROR_NONE);
	g_assert_cmpint(led_set_brightness(device, 101), ==, NYX_ERROR_INVALID_VALUE);
	g_assert_cmpint(led_set_brightness(device, -1), ==, NYX_ERROR_INVALID_VALUE);
	g_assert_cmpint(led_set_brightness(device, 50), ==, NYX_ERROR_NONE);
	lc_expect_file("/sys/class/leds/white:torch/brightness", "10");
	g_assert_cmpint(led_get_brightness(device, &level), ==, NYX_ERROR_NONE);
	g_assert_cmpint(level, ==, 50);
	/* The least there is, but not off. */
	g_assert_cmpint(led_set_brightness(device, 1), ==, NYX_ERROR_NONE);
	lc_expect_file("/sys/class/leds/white:torch/brightness", "1");
	g_assert_cmpint(nyx_module_close(device), ==, NYX_ERROR_NONE);
	lc_expect_file("/sys/class/leds/white:torch/brightness", "0");

	/* Switched off already, it is not ours any more. */
	g_assert_cmpint(nyx_module_open(NULL, &device), ==, NYX_ERROR_NONE);
	g_assert_cmpint(led_set_brightness(device, 100), ==, NYX_ERROR_NONE);
	g_assert_cmpint(led_set_brightness(device, 0), ==, NYX_ERROR_NONE);
	lc_file("/sys/class/leds/white:torch/brightness", "3");
	g_assert_cmpint(nyx_module_close(device), ==, NYX_ERROR_NONE);
	lc_expect_file("/sys/class/leds/white:torch/brightness", "3");
	lc_teardown();
}

static void test_switch_file(void)
{
	lc_setup();
	lc_file("/sys/class/camera/flash/rear_flash", "0");
	lights("/sys/class/camera/flash/rear_flash", "1");
	lc_expect_file("/sys/class/camera/flash/rear_flash", "0");
	lc_teardown();
}

static void test_mediatek(void)
{
	lc_setup();
	lc_file("/dev/flashlight", "");
	lights(NULL, NULL);
	lc_teardown();
}

static void test_no_torch(void)
{
	nyx_device_t *device = NULL;
	lc_usage_t before;

	lc_setup();
	before = lc_usage();
	g_assert_cmpint(nyx_module_open(NULL, &device), !=, NYX_ERROR_NONE);
	g_assert_null(device);
	lc_expect_nothing_left(before);
	lc_teardown();
}

int main(int argc, char **argv)
{
	lc_init(&argc, &argv);
	g_test_add_func("/lifecycle/led-torch/led-class", test_led_class);
	g_test_add_func("/lifecycle/led-torch/led-class-plain", test_led_class_plain);
	g_test_add_func("/lifecycle/led-torch/switch-file", test_switch_file);
	g_test_add_func("/lifecycle/led-torch/mediatek", test_mediatek);
	g_test_add_func("/lifecycle/led-torch/no-torch", test_no_torch);
	return g_test_run();
}
