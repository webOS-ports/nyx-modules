// Copyright (c) 2026 Herman van Hazendonk <github.com@herrie.org>
// SPDX-License-Identifier: Apache-2.0

/* The charger module: chargerlib.c and charger.c together.
 * Build and run: src/lifecycle_tests/run-host-tests.sh */

#include "lifecycle.h"
#include "fake_udev.h"

#include "../charger/charger.c"
#include "../charger/chargerlib.c"
#include "../utils/utils.c"

static nyx_device_t *device;

/* The client's own memory, which it frees once it has closed the device. */
static void on_change(nyx_device_handle_t handle, nyx_callback_status_t status, void *context)
{
	g_assert_true(handle == device);
	g_assert_cmpint(status, ==, NYX_CALLBACK_STATUS_DONE);
	(*(int *) context)++;
}

static void online(const char *value)
{
	lc_file("/sys/class/power_supply/usb/online", value);
	fake_udev_event();
}

static void test_open_close(void)
{
	lc_usage_t before;
	int n;

	lc_setup();
	lc_file("/sys/class/power_supply/battery/type", "Battery\n");
	lc_file("/sys/class/power_supply/battery/present", "1\n");
	lc_file("/sys/class/power_supply/battery/capacity", "50\n");
	lc_file("/sys/class/power_supply/battery/status", "Discharging\n");
	lc_file("/sys/class/power_supply/usb/type", "USB\n");
	lc_file("/sys/class/power_supply/usb/online", "0\n");
	lc_file("/etc/nyx.conf", "[module.charger]\nsettle_ms=20\nresettle_ms=40\n");
	before = lc_usage();

	for (n = 0; n < 4; n++) {
		nyx_charger_status_t status;
		int *changes = g_new0(int, 1);

		lc_file("/sys/class/power_supply/usb/online", "0\n");
		device = NULL;
		g_assert_cmpint(nyx_module_open(NULL, &device), ==, NYX_ERROR_NONE);
		g_assert_nonnull(device);

		/* Nobody listens yet, and nobody of the last time does either. */
		online("1\n");
		lc_run(150);

		g_assert_cmpint(charger_register_charger_status_callback(device, on_change, changes),
		                ==, NYX_ERROR_NONE);
		g_assert_cmpint(charger_register_state_change_callback(device, on_change, changes),
		                ==, NYX_ERROR_NONE);
		online("0\n");
		lc_run(150);
		g_assert_cmpint(*changes, >, 0);

		online("1\n");
		lc_run(150);
		memset(&status, 0, sizeof(status));
		g_assert_cmpint(charger_query_charger_status(device, &status), ==, NYX_ERROR_NONE);
		g_assert_true(status.is_charging);

		/* Every other time while it still waits to look again. */
		if (n % 2) {
			online("0\n");
			lc_run(5);
		}

		g_assert_cmpint(nyx_module_close(device), ==, NYX_ERROR_NONE);
		g_free(changes);
		g_assert_cmpint(fake_udev_open, ==, 0);
		lc_expect_nothing_left(before);
		lc_run(100);
	}

	lc_teardown();
}

static void test_second_open(void)
{
	nyx_device_t *second = NULL;

	lc_setup();
	device = NULL;
	g_assert_cmpint(nyx_module_open(NULL, &device), ==, NYX_ERROR_NONE);
	g_assert_cmpint(nyx_module_open(NULL, &second), ==, NYX_ERROR_TOO_MANY_OPENS);
	g_assert_null(second);
	g_assert_cmpint(nyx_module_close(device), ==, NYX_ERROR_NONE);
	g_assert_cmpint(fake_udev_open, ==, 0);
	lc_teardown();
}

int main(int argc, char **argv)
{
	lc_init(&argc, &argv);
	g_test_add_func("/lifecycle/charger/open-close", test_open_close);
	g_test_add_func("/lifecycle/charger/second-open", test_second_open);
	return g_test_run();
}
