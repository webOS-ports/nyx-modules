// Copyright (c) 2026 Herman van Hazendonk <github.com@herrie.org>
// SPDX-License-Identifier: Apache-2.0

/* The mass storage mode (MTP) module.
 * Build and run: src/lifecycle_tests/run-host-tests.sh */

#include "lifecycle.h"
#include "fake_udev.h"

#include "../msm_mtp/msm.c"

static nyx_device_t *device;

/* The client's own memory, which it frees once it has closed the device. */
static void on_change(nyx_device_handle_t handle, nyx_callback_status_t status, void *context)
{
	g_assert_true(handle == device);
	g_assert_cmpint(status, ==, NYX_CALLBACK_STATUS_DONE);
	(*(int *) context)++;
}

static void test_open_close(void)
{
	lc_usage_t before;
	int n;

	lc_setup();
	lc_file("/sys/class/udc/a600000.dwc3/state", "configured\n");
	before = lc_usage();

	for (n = 0; n < 4; n++) {
		nyx_mass_storage_mode_state_t state = 0;
		int *changes = g_new0(int, 1);

		device = NULL;
		g_assert_cmpint(nyx_module_open(NULL, &device), ==, NYX_ERROR_NONE);
		g_assert_nonnull(device);

		/* Nobody listens yet, and nobody of the last time does either. */
		fake_udev_event();
		lc_run(20);

		g_assert_cmpint(mtp_register_change_callback(device, on_change, changes), ==,
		                NYX_ERROR_NONE);
		fake_udev_event();
		lc_run(20);
		g_assert_cmpint(*changes, ==, 1);

		g_assert_cmpint(mtp_get_state(device, &state), ==, NYX_ERROR_NONE);
		g_assert_true(state & NYX_MASS_STORAGE_MODE_HOST_CONNECTED);

		if (n % 2)
			fake_udev_event();

		g_assert_cmpint(nyx_module_close(device), ==, NYX_ERROR_NONE);
		g_free(changes);
		g_assert_cmpint(fake_udev_open, ==, 0);
		lc_expect_nothing_left(before);
		lc_run(20);
	}

	lc_teardown();
}

/* nyx-lib takes "no error" without a device for a failure, and unloads. */
static void test_second_open(void)
{
	nyx_device_t *second = NULL;

	lc_setup();
	device = NULL;
	g_assert_cmpint(nyx_module_open(NULL, &device), ==, NYX_ERROR_NONE);
	g_assert_cmpint(nyx_module_open(NULL, &second), ==, NYX_ERROR_TOO_MANY_OPENS);
	g_assert_null(second);
	g_assert_cmpint(nyx_module_close(device), ==, NYX_ERROR_NONE);
	lc_teardown();
}

int main(int argc, char **argv)
{
	lc_init(&argc, &argv);
	g_test_add_func("/lifecycle/msm-mtp/open-close", test_open_close);
	g_test_add_func("/lifecycle/msm-mtp/second-open", test_second_open);
	return g_test_run();
}
