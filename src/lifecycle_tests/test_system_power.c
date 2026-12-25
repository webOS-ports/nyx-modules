// Copyright (c) 2026 Herman van Hazendonk <github.com@herrie.org>
// SPDX-License-Identifier: Apache-2.0

/*
 * The system module: suspend, resume, shutdown and reboot.
 *
 * Nothing here can reach the machine the test runs on: /sys is a temporary
 * directory, commands are only written down, and logind is a stand-in on a bus
 * of the test's own.
 *
 * Build and run: src/lifecycle_tests/run-host-tests.sh
 */

#include "lifecycle.h"

#include <gio/gio.h>

/* What the module ran, and wrote, each followed by a semicolon. */
static GString *commands;
static int command_result;
static GString *written;
/* Writing this fails, as the kernel does when a wakeup came in between. */
static const char *refused;

static int fake_system(const char *command)
{
	g_string_append_printf(commands, "%s;", command);
	return command_result;
}

static ssize_t fake_write(int fd, const void *data, size_t size)
{
	g_string_append_printf(written, "%.*s;", (int) size, (const char *) data);

	if (refused && strlen(refused) == size && memcmp(refused, data, size) == 0) {
		errno = EBUSY;
		return -1;
	}

	return write(fd, data, size);
}

static const char *bus_address;

static GDBusConnection *fake_bus(GError **error)
{
	if (!bus_address) {
		g_set_error(error, G_IO_ERROR, G_IO_ERROR_NOT_CONNECTED, "no bus");
		return NULL;
	}

	return g_dbus_connection_new_for_address_sync(bus_address,
	        G_DBUS_CONNECTION_FLAGS_AUTHENTICATION_CLIENT |
	        G_DBUS_CONNECTION_FLAGS_MESSAGE_BUS_CONNECTION, NULL, NULL, error);
}

#define system(command) fake_system(command)
#define write(fd, data, size) fake_write(fd, data, size)
#define g_bus_get_sync(type, cancellable, error) fake_bus(error)
/* Not the 20 seconds that logind gets. */
#define g_timeout_source_new(ms) g_timeout_source_new(MIN((ms), 300))

#include "../system/alarm.c"
#include "../system/rtc.c"
#include "../system/system.c"

#undef write

static nyx_device_t *device;

static void setup(const char *conf)
{
	lc_setup();
	commands = g_string_new(NULL);
	written = g_string_new(NULL);
	command_result = 0;
	refused = NULL;
	lc_file("/sys/power/wakeup_count", "42\n");
	lc_file("/sys/power/state", "");

	if (conf) {
		gchar *text = g_strdup_printf("[module.system]\nsuspend_backend=%s\n", conf);

		lc_file("/etc/nyx.conf", text);
		g_free(text);
	}

	device = NULL;
	g_assert_cmpint(nyx_module_open(NULL, &device), ==, NYX_ERROR_NONE);
}

static void teardown(void)
{
	g_assert_cmpint(nyx_module_close(device), ==, NYX_ERROR_NONE);
	g_string_free(commands, TRUE);
	g_string_free(written, TRUE);
	lc_teardown();
}

static void expect_suspend(bool slept, const char *writes)
{
	bool success = !slept;

	g_string_truncate(written, 0);
	g_assert_cmpint(system_suspend(device, &success), ==, NYX_ERROR_NONE);
	g_assert_cmpint(success, ==, slept);
	g_assert_cmpstr(written->str, ==, writes);
}

/* ------------------------------------------------------------- the kernel -- */

static void test_suspend(void)
{
	lc_usage_t before;
	bool success = false;

	setup("kernel");
	before = lc_usage();
	expect_suspend(true, "42;mem;");
	lc_expect_file("/sys/power/state", "mem");
	g_assert_cmpint(system_suspend_async(device, &success), ==, NYX_ERROR_NONE);
	g_assert_true(success);
	/* Who wants no answer gets none. */
	g_assert_cmpint(system_suspend(device, NULL), ==, NYX_ERROR_NONE);
	g_assert_cmpint(system_suspend(NULL, &success), ==, NYX_ERROR_INVALID_HANDLE);
	lc_expect_nothing_left(before);
	teardown();
}

/* A wakeup that comes in between: not asleep, and nothing forced. */
static void test_suspend_raced(void)
{
	setup("kernel");
	refused = "42";
	expect_suspend(false, "42;");
	refused = "mem";
	expect_suspend(false, "42;mem;");
	refused = NULL;
	expect_suspend(true, "42;mem;");
	teardown();
}

static void test_suspend_no_count(void)
{
	setup("kernel");
	/* Unreadable is a reason not to, missing is an old kernel. */
	lc_file("/sys/power/wakeup_count", "\n");
	expect_suspend(false, "");
	g_assert_cmpint(remove(lc_path("/sys/power/wakeup_count")), ==, 0);
	g_assert_cmpint(mkdir("/sys/power/wakeup_count", 0755), ==, 0);
	expect_suspend(false, "");
	g_assert_cmpint(remove(lc_path("/sys/power/wakeup_count")), ==, 0);
	expect_suspend(true, "mem;");
	teardown();
}

/* While a wakeup source is active, reading the count waits. */
static void test_suspend_kept_awake(void)
{
	lc_usage_t before;
	gint64 start;
	int node;

	setup("kernel");
	g_assert_cmpint(remove(lc_path("/sys/power/wakeup_count")), ==, 0);
	node = lc_node("/sys/power/wakeup_count");
	lc_file("/sys/class/wakeup/wakeup7/name", "usb\n");
	lc_file("/sys/class/wakeup/wakeup7/active_time_ms", "1200\n");
	before = lc_usage();

	start = g_get_monotonic_time();
	expect_suspend(false, "");
	g_assert_cmpint(g_get_monotonic_time() - start, >=, (WAKEUP_COUNT_WAIT_MS - 5) * 1000);
	/* The thread that was reading is gone, and so is its descriptor. */
	lc_expect_nothing_left(before);

	/* The source went quiet. */
	g_assert_cmpint(write(node, "7\n", 2), ==, 2);
	expect_suspend(true, "7;mem;");
	lc_expect_nothing_left(before);
	close(node);
	teardown();
}

static void test_resume(void)
{
	bool success = false;

	setup(NULL);
	g_assert_cmpint(system_resume(NULL, &success), ==, NYX_ERROR_INVALID_HANDLE);
	g_assert_cmpint(system_resume(device, &success), ==, NYX_ERROR_NONE);
	g_assert_true(success);
	g_assert_cmpstr(written->str, ==, "");

	/* Something armed it: the device could not stay awake. */
	lc_file("/sys/power/autosleep", "");
	g_assert_cmpint(system_resume(device, NULL), ==, NYX_ERROR_NONE);
	lc_expect_file("/sys/power/autosleep", "off");
	refused = "off";
	success = false;
	g_assert_cmpint(system_resume(device, &success), ==, NYX_ERROR_NONE);
	g_assert_true(success);
	teardown();
}

static void test_shutdown_reboot(void)
{
	static const struct {
		nyx_error_t (*call)(nyx_device_handle_t, nyx_system_shutdown_type_t, const char *);
		nyx_system_shutdown_type_t type;
		const char *command;
	} cases[] = {
		{ system_shutdown, NYX_SYSTEM_NORMAL_SHUTDOWN, "shutdown -h now;" },
		{ system_shutdown, NYX_SYSTEM_TEST_SHUTDOWN, "shutdown -h now;" },
		{ system_shutdown, NYX_SYSTEM_EMERG_SHUTDOWN, "halt -f;" },
		{ system_reboot, NYX_SYSTEM_NORMAL_SHUTDOWN, "reboot;" },
		{ system_reboot, NYX_SYSTEM_TEST_SHUTDOWN, "reboot;" },
		{ system_reboot, NYX_SYSTEM_EMERG_SHUTDOWN, "reboot -f;" },
	};
	size_t i;

	setup(NULL);

	for (i = 0; i < G_N_ELEMENTS(cases); i++) {
		g_string_truncate(commands, 0);
		g_assert_cmpint(cases[i].call(NULL, cases[i].type, "test"), ==,
		                NYX_ERROR_INVALID_HANDLE);
		g_assert_cmpstr(commands->str, ==, "");
		command_result = 0;
		g_assert_cmpint(cases[i].call(device, cases[i].type, "test"), ==, NYX_ERROR_NONE);
		g_assert_cmpstr(commands->str, ==, cases[i].command);
		command_result = 256;
		g_assert_cmpint(cases[i].call(device, cases[i].type, "test"), ==, NYX_ERROR_GENERIC);
	}

	g_string_truncate(commands, 0);
	g_assert_cmpint(system_erase_partition(device, NYX_SYSTEM_ERASE_ALL), ==,
	                NYX_ERROR_NOT_IMPLEMENTED);
	g_assert_cmpstr(commands->str, ==, "");
	teardown();
}

/* ------------------------------------------------------- what woke it up -- */

static void test_wakeup_sources(void)
{
	char text[256];

	setup(NULL);
	active_wakeup_sources(text, sizeof(text));
	g_assert_cmpstr(text, ==, "");

	/* debugfs: the name can be empty, and only the sixth column counts. */
	lc_file("/sys/kernel/debug/wakeup_sources",
	        "name\t\tactive_count\tevent_count\twakeup_count\texpire_count\tactive_since\n"
	        "usb                             \t9\t9\t0\t0\t120\t4\n"
	        "                                \t46\t46\t0\t0\t7\t4\n"
	        "quiet                           \t3\t3\t0\t0\t0\t4\n"
	        "no tabs here\n"
	        "bms                             \t3\t3\t0\t0\t1\t4\n");
	active_wakeup_sources(text, sizeof(text));
	g_assert_cmpstr(text, ==, "usb,(unnamed),bms");

	/* No room for all of it. */
	active_wakeup_sources(text, 6);
	g_assert_cmpstr(text, ==, "usb,(");

	/* The class of newer kernels goes first. */
	lc_file("/sys/class/wakeup/wakeup0/name", "alarmtimer\n");
	lc_file("/sys/class/wakeup/wakeup0/active_time_ms", "0\n");
	lc_file("/sys/class/wakeup/wakeup1/name", "112\n");
	lc_file("/sys/class/wakeup/wakeup1/active_time_ms", "5\n");
	active_wakeup_sources(text, sizeof(text));
	g_assert_cmpstr(text, ==, "112");
	teardown();
}

static void test_describe_wake(void)
{
	char text[320];

	setup(NULL);
	describe_wake(text, sizeof(text));
	g_assert_cmpstr(text, ==, "");

	lc_file("/sys/power/pm_wakeup_irq", "12\n");
	describe_wake(text, sizeof(text));
	g_assert_cmpstr(text, ==, "wake irq 12 (?)");

	/* 112 also has "12" in it. */
	lc_file("/proc/interrupts",
	        "           CPU0       CPU1\n"
	        "112:          1          0  pmic_arb  27 Edge      vrd-change\n"
	        " 12:          8          0     GICv3  27 Level     arch_timer\n");
	lc_file("/sys/class/wakeup/wakeup1/name", "112\n");
	lc_file("/sys/class/wakeup/wakeup1/active_time_ms", "5\n");
	describe_wake(text, sizeof(text));
	g_assert_cmpstr(text, ==, "wake irq 12 (arch_timer); active: 112 (vrd-change)");

	g_assert_cmpint(remove(lc_path("/sys/power/pm_wakeup_irq")), ==, 0);
	lc_file("/sys/class/wakeup/wakeup1/name", "bms\n");
	describe_wake(text, sizeof(text));
	g_assert_cmpstr(text, ==, "active: bms");

	name_numeric_source("99", text, sizeof(text));
	g_assert_cmpstr(text, ==, "99");
	teardown();
}

/* ---------------------------------------------------------------- logind -- */

enum { NOBODY, DELAYS, BLOCKS };
enum { SLEEPS, KERNEL_ABORTS, NEVER_ENTERS, DENIED, IN_PROGRESS, BROKEN };

static gint inhibitor;          /* who holds one */
static gint answer;             /* what Suspend() does */
static gint suspends;           /* how often it was asked */
static gchar *stats_path;

static GTestDBus *test_bus;
static GThread *logind_thread;
static GMainLoop *logind_loop;
static gint logind_ready;

static void sleep_signal(GDBusConnection *bus, gboolean start)
{
	g_assert_true(g_dbus_connection_emit_signal(bus, NULL, LOGIND_PATH, LOGIND_IFACE,
	              "PrepareForSleep", g_variant_new("(b)", start), NULL));
}

static void logind_call(GDBusConnection *bus, const gchar *sender, const gchar *path,
                        const gchar *iface, const gchar *method, GVariant *parameters,
                        GDBusMethodInvocation *call, gpointer data)
{
	(void) sender;
	(void) path;
	(void) iface;
	(void) parameters;
	(void) data;

	if (strcmp(method, "ListInhibitors") == 0) {
		GVariantBuilder list;

		g_variant_builder_init(&list, G_VARIANT_TYPE("a(ssssuu)"));
		g_variant_builder_add(&list, "(ssssuu)", "shutdown", "updater", "busy", "delay", 0, 1);

		if (g_atomic_int_get(&inhibitor) != NOBODY)
			g_variant_builder_add(&list, "(ssssuu)", "idle:sleep", "eg25-manager", "modem",
			                      g_atomic_int_get(&inhibitor) == DELAYS ? "delay" : "block", 0, 2);

		g_dbus_method_invocation_return_value(call, g_variant_new("(a(ssssuu))", &list));
		return;
	}

	g_atomic_int_inc(&suspends);

	switch (g_atomic_int_get(&answer)) {
	case DENIED:
		g_dbus_method_invocation_return_dbus_error(call,
		        "org.freedesktop.DBus.Error.AccessDenied", "active block inhibitor");
		return;
	case IN_PROGRESS:
		g_dbus_method_invocation_return_dbus_error(call,
		        "org.freedesktop.login1.OperationInProgress", "already sleeping");
		return;
	case BROKEN:
		g_dbus_method_invocation_return_dbus_error(call,
		        "org.freedesktop.login1.SleepVerbNotSupported", "no sleep");
		return;
	case NEVER_ENTERS:
		g_dbus_method_invocation_return_value(call, NULL);
		return;
	case SLEEPS:
		g_assert_true(g_file_set_contents(stats_path, "4\n", -1, NULL));
		break;
	default:
		break;
	}

	g_dbus_method_invocation_return_value(call, NULL);
	/* The end of an earlier sleep is not the end of this one. */
	sleep_signal(bus, FALSE);
	sleep_signal(bus, TRUE);
	sleep_signal(bus, FALSE);
}

static void *logind_main(void *data)
{
	static const char xml[] =
	    "<node><interface name='" LOGIND_IFACE "'>"
	    "<method name='ListInhibitors'><arg type='a(ssssuu)' direction='out'/></method>"
	    "<method name='Suspend'><arg type='b' direction='in'/></method>"
	    "<signal name='PrepareForSleep'><arg type='b'/></signal>"
	    "</interface></node>";
	static const GDBusInterfaceVTable vtable = { .method_call = logind_call };
	GMainContext *context = g_main_context_new();
	GDBusNodeInfo *node = g_dbus_node_info_new_for_xml(xml, NULL);
	GDBusConnection *bus;
	GVariant *reply;
	guint id;

	(void) data;
	g_main_context_push_thread_default(context);
	bus = fake_bus(NULL);
	g_assert_nonnull(bus);
	id = g_dbus_connection_register_object(bus, LOGIND_PATH, node->interfaces[0], &vtable, NULL,
	                                       NULL, NULL);
	g_assert_cmpuint(id, >, 0);
	reply = g_dbus_connection_call_sync(bus, "org.freedesktop.DBus", "/org/freedesktop/DBus",
	                                    "org.freedesktop.DBus", "RequestName",
	                                    g_variant_new("(su)", LOGIND_NAME, 0), NULL,
	                                    G_DBUS_CALL_FLAGS_NONE, 5000, NULL, NULL);
	g_assert_nonnull(reply);
	g_variant_unref(reply);
	logind_loop = g_main_loop_new(context, FALSE);
	g_atomic_int_set(&logind_ready, 1);
	g_main_loop_run(logind_loop);

	g_dbus_connection_unregister_object(bus, id);
	g_dbus_connection_close_sync(bus, NULL, NULL);
	g_object_unref(bus);
	g_dbus_node_info_unref(node);
	g_main_loop_unref(logind_loop);
	g_main_context_pop_thread_default(context);
	g_main_context_unref(context);
	return NULL;
}

static bool logind_setup(const char *conf)
{
	gchar *daemon = g_find_program_in_path("dbus-daemon");

	if (!daemon) {
		g_test_skip("no dbus-daemon");
		return false;
	}

	g_free(daemon);
	setup(conf);
	lc_file("/sys/power/suspend_stats/success", "3\n");
	stats_path = g_strdup(lc_path("/sys/power/suspend_stats/success"));
	test_bus = g_test_dbus_new(G_TEST_DBUS_NONE);
	g_test_dbus_up(test_bus);
	bus_address = g_test_dbus_get_bus_address(test_bus);
	g_atomic_int_set(&logind_ready, 0);
	g_atomic_int_set(&suspends, 0);
	g_atomic_int_set(&inhibitor, NOBODY);
	g_atomic_int_set(&answer, SLEEPS);
	logind_thread = g_thread_new("logind", logind_main, NULL);

	while (!g_atomic_int_get(&logind_ready))
		g_usleep(1000);

	return true;
}

static gboolean logind_quit(gpointer data)
{
	(void) data;
	g_main_loop_quit(logind_loop);
	return G_SOURCE_REMOVE;
}

static void logind_teardown(void)
{
	GSource *quit = g_idle_source_new();

	g_source_set_callback(quit, logind_quit, NULL, NULL);
	g_source_attach(quit, g_main_loop_get_context(logind_loop));
	g_source_unref(quit);
	g_thread_join(logind_thread);
	bus_address = NULL;
	g_test_dbus_down(test_bus);
	g_object_unref(test_bus);
	g_free(stats_path);
	teardown();
}

static void expect_logind(int does, bool slept, const char *writes)
{
	int before = g_atomic_int_get(&suspends);

	lc_file("/sys/power/suspend_stats/success", "3\n");
	g_atomic_int_set(&answer, does);
	expect_suspend(slept, writes);
	g_assert_cmpint(g_atomic_int_get(&suspends), ==, before + 1);
}

/* "auto" goes through logind only when somebody listens there. */
static void test_logind_auto(void)
{
	if (!logind_setup(NULL))
		return;

	expect_suspend(true, "42;mem;");
	g_atomic_int_set(&inhibitor, BLOCKS);
	expect_suspend(true, "42;mem;");
	g_assert_cmpint(g_atomic_int_get(&suspends), ==, 0);

	g_atomic_int_set(&inhibitor, DELAYS);
	expect_logind(SLEEPS, true, "42;");

	/* Halium prepares its own side. */
	lc_file("/var/lib/lxc/android/config", "");
	expect_suspend(true, "42;mem;");
	g_assert_cmpint(g_atomic_int_get(&suspends), ==, 1);
	logind_teardown();
}

static void test_logind_answers(void)
{
	if (!logind_setup("logind"))
		return;

	expect_logind(SLEEPS, true, "42;");
	expect_logind(KERNEL_ABORTS, false, "42;");
	expect_logind(NEVER_ENTERS, false, "42;");
	/* Told not to: going around it could leave the modem unprepared. */
	expect_logind(DENIED, false, "42;");
	expect_logind(IN_PROGRESS, false, "42;");
	/* Not able to: the kernel can still be asked. */
	expect_logind(BROKEN, true, "42;mem;");

	/* The count of older kernels, and none at all. */
	g_assert_cmpint(remove(lc_path("/sys/power/suspend_stats/success")), ==, 0);
	g_assert_cmpint(read_suspend_success_count(), ==, -1);
	lc_file("/sys/kernel/debug/suspend_stats", "success: 17\nfail: 2\n");
	g_assert_cmpint(read_suspend_success_count(), ==, 17);
	logind_teardown();
}

/* Nothing of logind's to talk to, or a setting nobody knows. */
static void test_no_logind(void)
{
	setup("logind");
	expect_suspend(true, "42;mem;");
	teardown();
	setup("sideways");
	expect_suspend(true, "42;mem;");
	teardown();
	setup("auto");
	expect_suspend(true, "42;mem;");
	teardown();
}

int main(int argc, char **argv)
{
	lc_init(&argc, &argv);
	g_test_add_func("/lifecycle/system-power/suspend", test_suspend);
	g_test_add_func("/lifecycle/system-power/suspend-raced", test_suspend_raced);
	g_test_add_func("/lifecycle/system-power/suspend-no-count", test_suspend_no_count);
	g_test_add_func("/lifecycle/system-power/suspend-kept-awake", test_suspend_kept_awake);
	g_test_add_func("/lifecycle/system-power/resume", test_resume);
	g_test_add_func("/lifecycle/system-power/shutdown-reboot", test_shutdown_reboot);
	g_test_add_func("/lifecycle/system-power/wakeup-sources", test_wakeup_sources);
	g_test_add_func("/lifecycle/system-power/describe-wake", test_describe_wake);
	g_test_add_func("/lifecycle/system-power/no-logind", test_no_logind);
	g_test_add_func("/lifecycle/system-power/logind-auto", test_logind_auto);
	g_test_add_func("/lifecycle/system-power/logind-answers", test_logind_answers);
	return g_test_run();
}
