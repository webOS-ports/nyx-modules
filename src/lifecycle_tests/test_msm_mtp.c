// Copyright (c) 2026 Herman van Hazendonk <github.com@herrie.org>
// SPDX-License-Identifier: Apache-2.0

/* The mass storage mode (MTP) module.
 * Build and run: src/lifecycle_tests/run-host-tests.sh */

#include "lifecycle.h"
#include "fake_udev.h"

/* The commands it runs; none reaches the machine the test is on. */
static bool umtprd_runs;
static int systemctl_result;
static GString *systemctl;

static int fake_system(const char *command)
{
	if (g_str_has_prefix(command, "pidof umtprd "))
		return umtprd_runs ? 0 : 256;

	g_assert_true(g_str_has_prefix(command, "systemctl "));
	g_string_append_printf(systemctl, "%s;", command);
	return systemctl_result;
}

#define system(command) fake_system(command)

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

/* A device to ask for its state, and to switch. */
static void mode_setup(void)
{
	lc_setup();
	umtprd_runs = false;
	systemctl_result = 0;
	systemctl = g_string_new(NULL);
	device = NULL;
	g_assert_cmpint(nyx_module_open(NULL, &device), ==, NYX_ERROR_NONE);
}

static void mode_teardown(void)
{
	g_assert_cmpint(nyx_module_close(device), ==, NYX_ERROR_NONE);
	g_string_free(systemctl, TRUE);
	lc_teardown();
}

static void have_umtprd(void)
{
	lc_file("/usr/bin/umtprd", "");
	g_assert_cmpint(chmod("/usr/bin/umtprd", 0755), ==, 0);
}

static void expect_state(int state)
{
	nyx_mass_storage_mode_state_t found = 0;

	g_assert_cmpint(mtp_get_state(device, &found), ==, NYX_ERROR_NONE);
	/* The internal partition is always mounted. */
	g_assert_cmpint(found, ==, state | NYX_MASS_STORAGE_MODE_PARTITION_MOUNTED);
}

static void expect_mode(nyx_mass_storage_mode_action_t action, nyx_error_t error,
                        nyx_mass_storage_mode_return_code_t code, const char *commands)
{
	nyx_mass_storage_mode_return_code_t found = (nyx_mass_storage_mode_return_code_t) -1;

	g_string_truncate(systemctl, 0);
	g_assert_cmpint(mtp_set_mode(device, action, &found), ==, error);
	g_assert_cmpint(found, ==, code);
	g_assert_cmpstr(systemctl->str, ==, commands);
}

#define AVAILABLE NYX_MASS_STORAGE_MODE_DRIVER_AVAILABLE
#define CONNECTED NYX_MASS_STORAGE_MODE_HOST_CONNECTED
#define MODE_ON NYX_MASS_STORAGE_MODE_MODE_ON
#define START "systemctl start umtprd --no-block;"
#define STOP "systemctl stop umtprd --no-block;"

static void test_state_udc(void)
{
	mode_setup();
	expect_state(0);

	/* A controller, but no MTP server to run on it. */
	lc_file("/sys/class/udc/a600000.dwc3/state", "not attached\n");
	expect_state(0);
	have_umtprd();
	expect_state(AVAILABLE);
	lc_file("/sys/class/udc/a600000.dwc3/state", "configured\n");
	expect_state(AVAILABLE | CONNECTED);
	lc_file("/sys/class/udc/a600000.dwc3/state", "suspended\n");
	umtprd_runs = true;
	expect_state(AVAILABLE | CONNECTED | MODE_ON);
	mode_teardown();
}

static void test_state_android_usb(void)
{
	mode_setup();
	have_umtprd();
	lc_file("/sys/class/android_usb/android0/enable", "0\n");
	expect_state(0);
	lc_file("/sys/class/android_usb/android0/enable", "1\n");
	expect_state(0);

	/* In use, but without MTP in the kernel, and then with it. */
	lc_file("/sys/class/android_usb/android0/functions", "rndis,adb\n");
	lc_file("/sys/class/android_usb/android0/state", "DISCONNECTED\n");
	expect_state(0);
	lc_file("/dev/mtp_usb", "");
	expect_state(AVAILABLE);
	lc_file("/sys/class/android_usb/android0/functions", "mtp,adb\n");
	lc_file("/sys/class/android_usb/android0/state", "CONNECTED\n");
	expect_state(AVAILABLE | CONNECTED);
	lc_file("/sys/class/android_usb/android0/state", "CONFIGURED\n");
	expect_state(AVAILABLE | CONNECTED);

	/* Left over on a device whose gadget is in configfs. */
	lc_file("/sys/class/android_usb/android0/functions", "\n");
	expect_state(0);
	lc_file("/sys/class/udc/a600000.dwc3/state", "configured\n");
	expect_state(AVAILABLE | CONNECTED);
	mode_teardown();
}

static void test_enable(void)
{
	mode_setup();
	expect_mode(NYX_MASS_STORAGE_MODE_ENABLE, NYX_ERROR_INVALID_OPERATION,
	            NYX_MASS_STORAGE_MODE_DRIVER_UNAVAILABLE, "");
	have_umtprd();
	lc_file("/sys/class/udc/a600000.dwc3/state", "not attached\n");
	expect_mode(NYX_MASS_STORAGE_MODE_ENABLE, NYX_ERROR_INVALID_OPERATION,
	            NYX_MASS_STORAGE_MODE_HOST_NOT_CONNECTED, "");
	lc_file("/sys/class/udc/a600000.dwc3/state", "configured\n");
	expect_mode(NYX_MASS_STORAGE_MODE_ENABLE, NYX_ERROR_NONE, NYX_MASS_STORAGE_MODE_SUCCESS,
	            START);
	systemctl_result = 256;
	expect_mode(NYX_MASS_STORAGE_MODE_ENABLE, NYX_ERROR_INVALID_OPERATION,
	            NYX_MASS_STORAGE_MODE_MOUNT_FAILURE, START);
	umtprd_runs = true;
	expect_mode(NYX_MASS_STORAGE_MODE_ENABLE, NYX_ERROR_NONE, NYX_MASS_STORAGE_MODE_SUCCESS, "");
	mode_teardown();
}

static void test_disable(void)
{
	mode_setup();
	/* Nothing to stop. */
	expect_mode(NYX_MASS_STORAGE_MODE_DISABLE, NYX_ERROR_NONE, NYX_MASS_STORAGE_MODE_SUCCESS, "");
	umtprd_runs = true;
	expect_mode(NYX_MASS_STORAGE_MODE_DISABLE, NYX_ERROR_NONE, NYX_MASS_STORAGE_MODE_SUCCESS,
	            STOP);
	expect_mode(NYX_MASS_STORAGE_MODE_DISABLE_AFTER_FSCK, NYX_ERROR_NONE,
	            NYX_MASS_STORAGE_MODE_SUCCESS, STOP);
	/* Reported as done all the same: storaged has nothing else to try. */
	systemctl_result = 256;
	expect_mode(NYX_MASS_STORAGE_MODE_DISABLE, NYX_ERROR_NONE, NYX_MASS_STORAGE_MODE_SUCCESS,
	            STOP);

	/* The cable is not out: MTP is being set up. */
	lc_file("/run/luneos-mtp/reconfiguring", "");
	expect_mode(NYX_MASS_STORAGE_MODE_DISABLE, NYX_ERROR_NONE, NYX_MASS_STORAGE_MODE_SUCCESS, "");
	mode_teardown();
}

static void test_wrong_arguments(void)
{
	nyx_mass_storage_mode_return_code_t code;
	nyx_mass_storage_mode_state_t state;

	mode_setup();
	g_assert_cmpint(mtp_set_mode(NULL, NYX_MASS_STORAGE_MODE_ENABLE, &code), ==,
	                NYX_ERROR_INVALID_HANDLE);
	g_assert_cmpint(mtp_set_mode(device, NYX_MASS_STORAGE_MODE_ENABLE, NULL), ==,
	                NYX_ERROR_INVALID_VALUE);
	g_assert_cmpint(mtp_set_mode(device, (nyx_mass_storage_mode_action_t) 99, &code), ==,
	                NYX_ERROR_INVALID_VALUE);
	g_assert_cmpint(mtp_get_state(NULL, &state), ==, NYX_ERROR_INVALID_HANDLE);
	g_assert_cmpint(mtp_get_state(device, NULL), ==, NYX_ERROR_INVALID_VALUE);
	g_assert_cmpint(mtp_register_change_callback(NULL, on_change, NULL), ==,
	                NYX_ERROR_INVALID_HANDLE);
	g_assert_cmpint(mtp_register_change_callback(device, NULL, NULL), ==,
	                NYX_ERROR_INVALID_VALUE);
	mode_teardown();
}

/* A monitor whose socket goes bad is replaced, and the new one is heard. */
static void test_monitor_reopened(void)
{
	lc_usage_t before;
	int changes = 0;
	int n;

	lc_setup();
	before = lc_usage();
	g_assert_cmpint(nyx_module_open(NULL, &device), ==, NYX_ERROR_NONE);
	g_assert_cmpint(mtp_register_change_callback(device, on_change, &changes), ==,
	                NYX_ERROR_NONE);
	fake_udev_hangup();
	lc_run(20);
	fake_udev_event();
	lc_run(20);
	g_assert_cmpint(changes, ==, 1);

	/* A few messages that were not for us are normal. */
	for (n = 0; n < 5; n++)
		fake_udev_filtered();

	lc_run(20);
	fake_udev_event();
	lc_run(20);
	g_assert_cmpint(changes, ==, 2);

	{
		struct udev_monitor *first = mon;
		int fd = fake_udev_write_fd;

		for (n = 0; n < MTP_MAX_EMPTY_READS - 1; n++)
			fake_udev_filtered();

		lc_run(20);
		g_assert_true(mon == first);
		g_assert_cmpint(fake_udev_write_fd, ==, fd);
		g_assert_cmpint(empty_reads, ==, MTP_MAX_EMPTY_READS - 1);
		fake_udev_filtered();
		lc_run(20);
		g_assert_cmpint(empty_reads, ==, 0);
	}

	fake_udev_event();
	lc_run(20);
	g_assert_cmpint(changes, ==, 3);
	g_assert_cmpint(nyx_module_close(device), ==, NYX_ERROR_NONE);
	g_assert_cmpint(fake_udev_open, ==, 0);
	lc_expect_nothing_left(before);
	lc_teardown();
}

/* Without udev there are no change events; the state can still be asked. */
static void test_no_monitor(void)
{
	lc_usage_t before;
	int broken;

	lc_setup();
	before = lc_usage();

	for (broken = NO_UDEV; broken <= NO_DESCRIPTOR; broken++) {
		fake_udev_broken = broken;
		g_assert_cmpint(nyx_module_open(NULL, &device), ==, NYX_ERROR_NONE);
		expect_state(0);
		g_assert_cmpint(nyx_module_close(device), ==, NYX_ERROR_NONE);
		g_assert_cmpint(fake_udev_open, ==, 0);
		lc_expect_nothing_left(before);
	}

	fake_udev_broken = UDEV_WORKS;
	lc_teardown();
}

int main(int argc, char **argv)
{
	lc_init(&argc, &argv);
	g_test_add_func("/lifecycle/msm-mtp/open-close", test_open_close);
	g_test_add_func("/lifecycle/msm-mtp/second-open", test_second_open);
	g_test_add_func("/lifecycle/msm-mtp/state-udc", test_state_udc);
	g_test_add_func("/lifecycle/msm-mtp/state-android-usb", test_state_android_usb);
	g_test_add_func("/lifecycle/msm-mtp/enable", test_enable);
	g_test_add_func("/lifecycle/msm-mtp/disable", test_disable);
	g_test_add_func("/lifecycle/msm-mtp/wrong-arguments", test_wrong_arguments);
	g_test_add_func("/lifecycle/msm-mtp/monitor-reopened", test_monitor_reopened);
	g_test_add_func("/lifecycle/msm-mtp/no-monitor", test_no_monitor);
	return g_test_run();
}
