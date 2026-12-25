// Copyright (c) 2026 Herman van Hazendonk <github.com@herrie.org>
// SPDX-License-Identifier: Apache-2.0

/* The battery module: batterylib.c and battery.c together.
 * Build and run: src/lifecycle_tests/run-host-tests.sh */

#include "lifecycle.h"
#include "fake_udev.h"

#include "../battery/battery.c"
#include "../battery/batterylib.c"
#include "../utils/utils.c"

static nyx_device_t *device;

/* The client's own memory, which it frees once it has closed the device. */
static void on_change(nyx_device_handle_t handle, nyx_callback_status_t status, void *context)
{
	g_assert_true(handle == device);
	g_assert_cmpint(status, ==, NYX_CALLBACK_STATUS_DONE);
	(*(int *) context)++;
}

static void capacity(const char *percent)
{
	lc_file("/sys/class/power_supply/battery/capacity", percent);
	fake_udev_event();
	lc_run(20);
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
	lc_file("/etc/nyx.conf", "[module.battery]\nsysfs_path=/sys/class/power_supply/battery\n");
	before = lc_usage();

	for (n = 0; n < 4; n++) {
		nyx_battery_status_t status;
		int *changes = g_new0(int, 1);

		lc_file("/sys/class/power_supply/battery/capacity", "50\n");
		device = NULL;
		g_assert_cmpint(nyx_module_open(NULL, &device), ==, NYX_ERROR_NONE);
		g_assert_nonnull(device);

		/* Nobody listens yet, and nobody of the last time does either. */
		capacity("49\n");
		g_assert_cmpint(battery_register_battery_status_callback(device, on_change, changes),
		                ==, NYX_ERROR_NONE);
		capacity("48\n");
		g_assert_cmpint(*changes, ==, 1);

		memset(&status, 0, sizeof(status));
		g_assert_cmpint(battery_query_battery_status(device, &status), ==, NYX_ERROR_NONE);
		g_assert_true(status.present);
		g_assert_cmpint(status.percentage, ==, 48);

		/* Every other time with an event not yet read. */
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

static void supply(const char *name, const char *percent)
{
	gchar *path = g_strdup_printf("/sys/class/power_supply/%s/type", name);

	lc_file(path, "Battery\n");
	g_free(path);
	path = g_strdup_printf("/sys/class/power_supply/%s/present", name);
	lc_file(path, "1\n");
	g_free(path);
	path = g_strdup_printf("/sys/class/power_supply/%s/capacity", name);
	lc_file(path, percent);
	g_free(path);
}

static void expect_battery(int index, const char *name, const char *role)
{
	g_assert_cmpstr(battery_name(index), ==, name);
	g_assert_cmpstr(battery_role(index), ==, role);
}

/* The device's own, then the configured ones, then what else there is. */
static void test_several(void)
{
	int changes = 0;

	lc_setup();
	supply("bms", "70\n");
	supply("keys", "20\n");
	supply("cover", "30\n");
	lc_file("/etc/nyx.conf", "[module.battery]\nsysfs_path=/sys/class/power_supply/bms\n"
	        "extra_sysfs_paths= ; keyboard : /sys/class/power_supply/keys ;"
	        "/sys/class/power_supply/bms;/sys/class/power_supply/absent\n");
	device = NULL;
	g_assert_cmpint(nyx_module_open(NULL, &device), ==, NYX_ERROR_NONE);
	g_assert_cmpint(battery_count(), ==, 4);
	expect_battery(0, "bms", "main");
	expect_battery(1, "keys", "keyboard");
	expect_battery(2, "absent", "aux");
	expect_battery(3, "cover", "aux");
	g_assert_false(battery_is_present(2));
	expect_battery(4, "", "");
	expect_battery(-1, "", "");

	/* One is taken off: the list is made again. */
	g_assert_cmpint(battery_register_battery_status_callback(device, on_change, &changes), ==,
	                NYX_ERROR_NONE);
	lc_remove(lc_path("/sys/class/power_supply/cover"));
	fake_udev_action = "remove";
	fake_udev_event();
	lc_run(20);
	g_assert_cmpint(changes, ==, 1);
	g_assert_cmpint(battery_count(), ==, 3);
	supply("cover", "31\n");
	fake_udev_action = "add";
	fake_udev_event();
	lc_run(20);
	g_assert_cmpint(changes, ==, 2);
	g_assert_cmpint(battery_count(), ==, 4);

	/* Nothing changed. */
	fake_udev_action = "change";
	fake_udev_event();
	lc_run(20);
	g_assert_cmpint(changes, ==, 2);
	g_assert_cmpint(nyx_module_close(device), ==, NYX_ERROR_NONE);
	g_assert_cmpint(battery_count(), ==, 0);
	lc_teardown();
}

static void test_too_many(void)
{
	GString *conf = g_string_new("[module.battery]\nextra_sysfs_paths=");
	int n;

	lc_setup();

	for (n = 0; n < MAX_BATTERIES + 3; n++)
		g_string_append_printf(conf, "/sys/class/power_supply/b%d;", n);

	g_string_append(conf, "\n");
	lc_file("/etc/nyx.conf", conf->str);
	g_string_free(conf, TRUE);
	g_assert_cmpint(nyx_module_open(NULL, &device), ==, NYX_ERROR_NONE);
	g_assert_cmpint(battery_count(), ==, MAX_BATTERIES);
	g_assert_cmpint(nyx_module_close(device), ==, NYX_ERROR_NONE);
	lc_teardown();
}

/* A monitor whose socket goes bad is replaced, and the new one is heard. */
static void test_monitor_reopened(void)
{
	lc_usage_t before;
	int changes = 0;
	int n;

	lc_setup();
	supply("battery", "50\n");
	before = lc_usage();
	g_assert_cmpint(nyx_module_open(NULL, &device), ==, NYX_ERROR_NONE);
	g_assert_cmpint(battery_register_battery_status_callback(device, on_change, &changes), ==,
	                NYX_ERROR_NONE);
	fake_udev_hangup();
	lc_run(20);
	capacity("49\n");
	g_assert_cmpint(changes, ==, 1);

	for (n = 0; n < BATTERY_MAX_EMPTY_READS - 1; n++)
		fake_udev_filtered();

	lc_run(20);
	g_assert_cmpint(changes, ==, 1);
	g_assert_cmpint(empty_reads, ==, BATTERY_MAX_EMPTY_READS - 1);
	/* Now it asks for a look at what may have been missed. */
	fake_udev_filtered();
	lc_run(20);
	g_assert_cmpint(empty_reads, ==, 0);
	g_assert_cmpint(changes, ==, 2);
	capacity("48\n");
	g_assert_cmpint(changes, ==, 3);
	g_assert_cmpint(nyx_module_close(device), ==, NYX_ERROR_NONE);
	g_assert_cmpint(fake_udev_open, ==, 0);
	lc_expect_nothing_left(before);
	lc_teardown();
}

/* nyx-lib does not close a device whose open failed. */
static void test_no_monitor(void)
{
	lc_usage_t before;
	int broken;

	lc_setup();
	supply("battery", "50\n");
	before = lc_usage();

	for (broken = NO_UDEV; broken <= NO_DESCRIPTOR; broken++) {
		fake_udev_broken = broken;
		device = NULL;
		g_assert_cmpint(nyx_module_open(NULL, &device), !=, NYX_ERROR_NONE);
		g_assert_null(device);
		g_assert_cmpint(fake_udev_open, ==, 0);
		lc_expect_nothing_left(before);
	}

	fake_udev_broken = UDEV_WORKS;
	g_assert_cmpint(nyx_module_open(NULL, &device), ==, NYX_ERROR_NONE);
	g_assert_cmpint(nyx_module_close(device), ==, NYX_ERROR_NONE);
	lc_teardown();
}

int main(int argc, char **argv)
{
	lc_init(&argc, &argv);
	g_test_add_func("/lifecycle/battery/open-close", test_open_close);
	g_test_add_func("/lifecycle/battery/second-open", test_second_open);
	g_test_add_func("/lifecycle/battery/several", test_several);
	g_test_add_func("/lifecycle/battery/too-many", test_too_many);
	g_test_add_func("/lifecycle/battery/monitor-reopened", test_monitor_reopened);
	g_test_add_func("/lifecycle/battery/no-monitor", test_no_monitor);
	return g_test_run();
}
