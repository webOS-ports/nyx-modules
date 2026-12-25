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
/* These many of this request fail, from the next one on. */
static unsigned long rtc_broken_request;
static int rtc_broken_count;

static int fake_rtc_ioctl(int fd, unsigned long request, void *argument)
{
	(void) fd;

	if (rtc_broken_count > 0 && request == rtc_broken_request) {
		rtc_broken_count--;
		errno = ENOTTY;
		return -1;
	}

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

/* What the wakeup timer was last set to, zero when it was disarmed. Asking the
 * timer does not do: one that can wake the device, which takes root, goes on
 * reporting the time that was left when it was disarmed. */
static time_t timer_set_to;

static int watched_settime(int fd, int flags, const struct itimerspec *value,
                           struct itimerspec *old)
{
	const int result = timerfd_settime(fd, flags, value, old);

	if (result == 0)
		timer_set_to = value->it_value.tv_sec;

	return result;
}

#define timerfd_settime(fd, flags, value, old) watched_settime(fd, flags, value, old)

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
	/* It is set already. */
	g_assert_cmpint(system_set_alarm(device, when, on_alarm, NULL), ==, NYX_ERROR_NONE);
	g_assert_cmpint(rtc_alarms_set, ==, set + 1);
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

static void broken(unsigned long request, int count)
{
	rtc_broken_request = request;
	rtc_broken_count = count;
}

static void test_queries(void)
{
	time_t when = time(NULL) + 7000, found = 0;
	int node;

	lc_setup();
	/* Some devices have only this one. */
	node = lc_node("/dev/rtc0");
	open_module();
	g_assert_cmpint(rtc_getfd(), ==, -1);
	g_assert_cmpint(system_query_rtc_time(device, &found), ==, NYX_ERROR_NONE);
	g_assert_cmpint(ABS(found - time(NULL)), <=, 2);
	g_assert_cmpint(rtc_getfd(), >=, 0);

	g_assert_cmpint(system_set_alarm(device, when, NULL, NULL), ==, NYX_ERROR_NONE);
	g_assert_cmpint(system_query_next_alarm(device, &found), ==, NYX_ERROR_NONE);
	g_assert_cmpint(found, ==, when);

	/* Too soon to be sure that it would still be ahead: a little later. */
	g_assert_cmpint(system_set_alarm(device, 5, NULL, NULL), ==, NYX_ERROR_NONE);
	g_assert_cmpint(system_query_next_alarm(device, &found), ==, NYX_ERROR_NONE);
	g_assert_cmpint(ABS(found - time(NULL) - 2), <=, 2);

	broken(RTC_RD_TIME, 1);
	g_assert_cmpint(system_query_rtc_time(device, &found), ==, NYX_ERROR_INVALID_OPERATION);
	broken(RTC_WKALM_RD, 1);
	g_assert_cmpint(system_query_next_alarm(device, &found), ==, NYX_ERROR_INVALID_OPERATION);

	g_assert_cmpint(system_set_alarm(NULL, when, NULL, NULL), ==, NYX_ERROR_INVALID_HANDLE);
	g_assert_cmpint(system_query_next_alarm(NULL, &found), ==, NYX_ERROR_INVALID_HANDLE);
	g_assert_cmpint(system_query_rtc_time(NULL, &found), ==, NYX_ERROR_INVALID_HANDLE);
	g_assert_cmpint(nyx_module_close(device), ==, NYX_ERROR_NONE);
	close(node);
	lc_teardown();
}

/* An alarm that could not be set is not set: asking again has to try again. */
static void test_alarm_refused(void)
{
	time_t when = time(NULL) + 8000;
	int node, set;

	lc_setup();
	node = lc_node("/dev/rtc");
	open_module();
	broken(RTC_WKALM_SET, 1);
	g_assert_cmpint(system_set_alarm(device, when, NULL, NULL), ==, NYX_ERROR_INVALID_OPERATION);
	set = rtc_alarms_set;
	g_assert_cmpint(system_set_alarm(device, when, NULL, NULL), ==, NYX_ERROR_NONE);
	g_assert_cmpint(rtc_alarms_set, ==, set + 1);
	g_assert_true(rtc_alarm.enabled);
	g_assert_cmpint(nyx_module_close(device), ==, NYX_ERROR_NONE);
	close(node);
	lc_teardown();
}

/* The wakeup timer goes with the alarm, also when the RTC keeps its own. */
static void test_clear_refused(void)
{
	int node, failures;

	lc_setup();
	node = lc_node("/dev/rtc");
	open_module();

	/* Once: it is tried again with a time that is valid. Twice: it stays. */
	for (failures = 1; failures <= 2; failures++) {
		g_assert_cmpint(system_set_alarm(device, time(NULL) + 9000 + failures, NULL, NULL), ==,
		                NYX_ERROR_NONE);
		g_assert_cmpint(timer_set_to, >, 0);
		broken(RTC_WKALM_SET, failures);
		g_assert_cmpint(system_set_alarm(device, 0, NULL, NULL), ==, NYX_ERROR_NONE);
		g_assert_cmpint(rtc_alarm.enabled, ==, failures == 2);
		g_assert_cmpint(timer_set_to, ==, 0);
	}

	g_assert_cmpint(nyx_module_close(device), ==, NYX_ERROR_NONE);
	close(node);
	lc_teardown();
}

static void test_no_rtc(void)
{
	time_t found;

	lc_setup();
	open_module();
	g_assert_cmpint(system_set_alarm(device, time(NULL) + 100, NULL, NULL), ==,
	                NYX_ERROR_INVALID_OPERATION);
	g_assert_cmpint(system_query_next_alarm(device, &found), ==, NYX_ERROR_INVALID_OPERATION);
	g_assert_cmpint(system_query_rtc_time(device, &found), ==, NYX_ERROR_INVALID_OPERATION);
	g_assert_cmpint(nyx_module_close(device), ==, NYX_ERROR_NONE);
	g_assert_cmpint(nyx_module_open(NULL, NULL), ==, NYX_ERROR_INVALID_VALUE);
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
	g_test_add_func("/lifecycle/system/queries", test_queries);
	g_test_add_func("/lifecycle/system/alarm-refused", test_alarm_refused);
	g_test_add_func("/lifecycle/system/clear-refused", test_clear_refused);
	g_test_add_func("/lifecycle/system/no-rtc", test_no_rtc);
	return g_test_run();
}
