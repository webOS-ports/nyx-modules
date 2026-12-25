// Copyright (c) 2026 Herman van Hazendonk <github.com@herrie.org>
// SPDX-License-Identifier: Apache-2.0

/* The light sensor module, for each kind of sensor it drives.
 * Build and run: src/lifecycle_tests/run-host-tests.sh */

#include "lifecycle.h"

#define ALS_INPUT_DEVICE "/dev/als-"
#include "../als/als.c"

static nyx_device_t *device;

static int event_source(void)
{
	int fd = -1;

	g_assert_cmpint(als_get_event_source(device, &fd), ==, NYX_ERROR_NONE);
	return fd;
}

static int next_lux(int timeout)
{
	struct pollfd pfd = { event_source(), POLLIN, 0 };
	nyx_event_t *event = NULL;
	int lux;

	if (poll(&pfd, 1, timeout) <= 0)
		return -1;

	g_assert_cmpint(als_get_event(device, &event), ==, NYX_ERROR_NONE);

	if (!event)
		return -1;

	lux = ((nyx_event_sensor_als_t *) event)->item.intensity_in_lux;
	als_release_event(device, event);
	return lux;
}

/* Sampled on a timer; closed with the timer running. */
static void sampled(int expected, const char *enable)
{
	lc_usage_t before = lc_usage();
	int n;

	for (n = 0; n < 3; n++) {
		device = NULL;
		g_assert_cmpint(nyx_module_open(NULL, &device), ==, NYX_ERROR_NONE);
		/* Off until asked for. */
		g_assert_cmpint(next_lux(0), ==, -1);
		g_assert_cmpint(als_set_report_rate(device, NYX_REPORT_RATE_HIGHEST), ==, NYX_ERROR_NONE);
		g_assert_cmpint(als_set_operating_mode(device, NYX_OPERATING_MODE_ON), ==, NYX_ERROR_NONE);

		if (enable)
			lc_expect_file(enable, "1");

		g_assert_cmpint(next_lux(2000), ==, expected);

		if (n == 1) {
			g_assert_cmpint(als_set_operating_mode(device, NYX_OPERATING_MODE_OFF), ==,
			                NYX_ERROR_NONE);

			if (enable)
				lc_expect_file(enable, "0");
		}

		g_assert_cmpint(nyx_module_close(device), ==, NYX_ERROR_NONE);
		lc_expect_nothing_left(before);
	}
}

static void test_iio(void)
{
	lc_setup();
	lc_file("/sys/bus/iio/devices/iio:device1/in_illuminance_raw", "50\n");
	lc_file("/sys/bus/iio/devices/iio:device1/in_illuminance_scale", "2.0\n");
	sampled(100, NULL);
	lc_teardown();
}

static void test_i2c_lux(void)
{
	lc_setup();
	lc_file("/sys/bus/i2c/devices/1-0044/lux", "321\n");
	sampled(321, NULL);
	lc_teardown();
}

static void test_samsung(void)
{
	lc_setup();
	lc_file("/sys/class/sensors/light_sensor/raw_data", "1,1000,3,4\n");
	lc_file("/sys/class/input/input3/name", "light_sensor\n");
	lc_file("/sys/class/input/input3/enable", "0");
	sampled(220, "/sys/class/input/input3/enable");
	lc_teardown();
}

static void report(int node, uint16_t type, uint16_t code, int value)
{
	struct input_event event;

	memset(&event, 0, sizeof(event));
	event.type = type;
	event.code = code;
	event.value = value;
	g_assert_cmpint(write(node, &event, sizeof(event)), ==, sizeof(event));
}

static void test_evdev(void)
{
	lc_usage_t before;
	int node, n;

	lc_setup();
	node = lc_node("/dev/als-");
	before = lc_usage();

	for (n = 0; n < 3; n++) {
		nyx_event_t *event = NULL;

		device = NULL;
		g_assert_cmpint(nyx_module_open(NULL, &device), ==, NYX_ERROR_NONE);
		report(node, EV_ABS, ABS_MISC, 0);
		report(node, EV_SYN, SYN_REPORT, 0);
		g_assert_cmpint(next_lux(1000), ==, 4);
		/* The SYN brings nothing, twice over. */
		g_assert_cmpint(als_get_event(device, &event), ==, NYX_ERROR_NONE);
		g_assert_null(event);
		g_assert_cmpint(als_get_event(device, &event), ==, NYX_ERROR_NONE);
		g_assert_null(event);
		g_assert_cmpint(nyx_module_close(device), ==, NYX_ERROR_NONE);
		lc_expect_nothing_left(before);
	}

	close(node);
	lc_teardown();
}

static void test_no_sensor(void)
{
	lc_usage_t before;

	lc_setup();
	before = lc_usage();
	device = NULL;
	g_assert_cmpint(nyx_module_open(NULL, &device), !=, NYX_ERROR_NONE);
	lc_expect_nothing_left(before);
	lc_teardown();
}

int main(int argc, char **argv)
{
	lc_init(&argc, &argv);
	g_test_add_func("/lifecycle/als/iio", test_iio);
	g_test_add_func("/lifecycle/als/i2c-lux", test_i2c_lux);
	g_test_add_func("/lifecycle/als/samsung", test_samsung);
	g_test_add_func("/lifecycle/als/evdev", test_evdev);
	g_test_add_func("/lifecycle/als/no-sensor", test_no_sensor);
	return g_test_run();
}
