// Copyright (c) 2026 Herman van Hazendonk <github.com@herrie.org>
// SPDX-License-Identifier: Apache-2.0

/* The system module: its alarms, on the RTC and on the wakeup timer.
 * Build and run: src/lifecycle_tests/run-host-tests.sh */

#include "lifecycle.h"

#include <linux/rtc.h>
#include <sys/timerfd.h>

/* The RTC: a clock that is right, and the alarm last set. */
static struct rtc_wkalrm rtc_alarm;
static int rtc_alarms_set;

static int fake_rtc_ioctl(int fd, unsigned long request, void *argument)
{
	(void) fd;

	if (request == RTC_RD_TIME) {
		time_t now = time(NULL);
		struct tm tm;

		gmtime_r(&now, &tm);
		memset(argument, 0, sizeof(struct rtc_time));
		memcpy(argument, &tm, 6 * sizeof(int));
		return 0;
	}

	if (request == RTC_WKALM_RD) {
		memcpy(argument, &rtc_alarm, sizeof(rtc_alarm));
		return 0;
	}

	g_assert_cmpuint(request, ==, RTC_WKALM_SET);
	memcpy(&rtc_alarm, argument, sizeof(rtc_alarm));
	rtc_alarms_set++;
	return 0;
}

#define ioctl(fd, request, argument) fake_rtc_ioctl(fd, request, argument)

#include "../system/alarm.c"
#include "../system/rtc.c"
#include "../system/system.c"

static nyx_device_t *device;
static int fired;

static void on_alarm(nyx_device_handle_t handle, nyx_callback_status_t status, void *context)
{
	(void) context;
	g_assert_true(handle == device);
	g_assert_cmpint(status, ==, NYX_CALLBACK_STATUS_DONE);
	fired++;
}

static void rtc_fires(int node)
{
	unsigned long data = RTC_AF | RTC_IRQF | (1UL << 8);

	g_assert_cmpint(write(node, &data, sizeof(data)), ==, sizeof(data));
	lc_run(20);
}

static void open_module(void)
{
	device = NULL;
	g_assert_cmpint(nyx_module_open(NULL, &device), ==, NYX_ERROR_NONE);
	g_assert_nonnull(device);
}

/* An alarm set after a reopen has to arrive like the first one did. */
static void test_alarm(void)
{
	lc_usage_t before;
	int node, n;

	lc_setup();
	node = lc_node("/dev/rtc");
	before = lc_usage();

	for (n = 0; n < 4; n++) {
		open_module();
		fired = 0;
		g_assert_cmpint(system_set_alarm(device, time(NULL) + 1000 + n, on_alarm, NULL), ==,
		                NYX_ERROR_NONE);
		rtc_fires(node);
		g_assert_cmpint(fired, ==, 1);

		/* Every other time closed with an alarm waiting. */
		if (n % 2)
			g_assert_cmpint(system_set_alarm(device, time(NULL) + 2000, on_alarm, NULL), ==,
			                NYX_ERROR_NONE);

		g_assert_cmpint(nyx_module_close(device), ==, NYX_ERROR_NONE);
		lc_expect_nothing_left(before);
		lc_run(20);
	}

	close(node);
	lc_teardown();
}

/* The same time again is a new alarm once the first was cleared or the module
 * was closed. */
static void test_same_time_again(void)
{
	time_t when = time(NULL) + 5000;
	int node, set;

	lc_setup();
	node = lc_node("/dev/rtc");
	open_module();
	g_assert_cmpint(system_set_alarm(device, when, on_alarm, NULL), ==, NYX_ERROR_NONE);
	g_assert_cmpint(system_set_alarm(device, 0, NULL, NULL), ==, NYX_ERROR_NONE);
	g_assert_false(rtc_alarm.enabled);

	set = rtc_alarms_set;
	g_assert_cmpint(system_set_alarm(device, when, on_alarm, NULL), ==, NYX_ERROR_NONE);
	g_assert_cmpint(rtc_alarms_set, ==, set + 1);
	g_assert_true(rtc_alarm.enabled);
	g_assert_cmpint(nyx_module_close(device), ==, NYX_ERROR_NONE);

	open_module();
	set = rtc_alarms_set;
	g_assert_cmpint(system_set_alarm(device, when, on_alarm, NULL), ==, NYX_ERROR_NONE);
	g_assert_cmpint(rtc_alarms_set, ==, set + 1);
	g_assert_cmpint(nyx_module_close(device), ==, NYX_ERROR_NONE);

	close(node);
	lc_teardown();
}

/* An alarm without a callback only has to wake the device. Setting one drops
 * the earlier callback, and must leave the wakeup timer armed. */
static void test_alarm_without_callback(void)
{
	struct itimerspec left;
	int node;

	lc_setup();
	node = lc_node("/dev/rtc");
	open_module();
	fired = 0;
	g_assert_cmpint(system_set_alarm(device, time(NULL) + 3000, on_alarm, NULL), ==,
	                NYX_ERROR_NONE);
	g_assert_cmpint(system_set_alarm(device, time(NULL) + 4000, NULL, NULL), ==, NYX_ERROR_NONE);

	g_assert_cmpint(alarm_fd, >=, 0);
	g_assert_cmpint(timerfd_gettime(alarm_fd, &left), ==, 0);
	g_assert_cmpint(left.it_value.tv_sec, >, 3000);

	rtc_fires(node);
	g_assert_cmpint(fired, ==, 0);

	/* And with one again, it is told. */
	g_assert_cmpint(system_set_alarm(device, time(NULL) + 6000, on_alarm, NULL), ==,
	                NYX_ERROR_NONE);
	lc_run(20);
	rtc_fires(node);
	g_assert_cmpint(fired, >=, 1);

	g_assert_cmpint(nyx_module_close(device), ==, NYX_ERROR_NONE);
	close(node);
	lc_teardown();
}

static void test_second_open(void)
{
	nyx_device_t *second = NULL;

	lc_setup();
	open_module();
	g_assert_cmpint(nyx_module_open(NULL, &second), ==, NYX_ERROR_TOO_MANY_OPENS);
	g_assert_null(second);
	g_assert_cmpint(nyx_module_close(device), ==, NYX_ERROR_NONE);
	lc_teardown();
}

int main(int argc, char **argv)
{
	lc_init(&argc, &argv);
	g_test_add_func("/lifecycle/system/alarm", test_alarm);
	g_test_add_func("/lifecycle/system/same-time-again", test_same_time_again);
	g_test_add_func("/lifecycle/system/alarm-without-callback", test_alarm_without_callback);
	g_test_add_func("/lifecycle/system/second-open", test_second_open);
	return g_test_run();
}
