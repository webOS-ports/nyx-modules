// Copyright (c) 2026 Herman van Hazendonk <github.com@herrie.org>
// SPDX-License-Identifier: Apache-2.0

/*
 * Host-side tests for the touchpanel module's wake gesture (touchpanel_wake.c):
 * what it takes from nyx.conf, what it writes to the driver's switch, and
 * which input events it takes for the gesture.
 *
 * The switch is a file in a temporary directory and nyx.conf a fixture next to
 * it, so nothing here needs a touchscreen.
 *
 * Build and run: src/touchpanel/tests/run-host-tests.sh
 */

#include <glib.h>
#include <glib/gstdio.h>
#include <linux/input.h>
#include <stdint.h>
#include <string.h>
#include <unistd.h>

#include <nyx/nyx_module.h>

/* nyx_conf.h reads whatever this names; a call, so each test has its own. */
static const char *conf_file(void);
#define NYX_CONF_FILE conf_file()

#include "../touchpanel_wake.c"

static gchar *dir;
static gchar *conf;
static gchar *node;

static const char *conf_file(void)
{
	return conf;
}

static void write_file(const gchar *path, const gchar *contents)
{
	GError *error = NULL;

	g_file_set_contents(path, contents, -1, &error);
	g_assert_no_error(error);
}

static gchar *read_file(const gchar *path)
{
	GError *error = NULL;
	gchar *contents = NULL;

	g_file_get_contents(path, &contents, NULL, &error);
	g_assert_no_error(error);
	return contents;
}

static void setup(void)
{
	GError *error = NULL;

	dir = g_dir_make_tmp("touchpanel-wake-test-XXXXXX", &error);
	g_assert_no_error(error);
	conf = g_build_filename(dir, "nyx.conf", NULL);
	node = g_build_filename(dir, "enable_dt2w", NULL);
}

static void teardown(void)
{
	g_unlink(conf);
	g_unlink(node);
	g_rmdir(dir);
	g_free(conf);
	g_free(node);
	g_free(dir);
}

/* A nyx.conf whose touchpanel group has the switch and the given extra lines. */
static void write_conf(const gchar *extra)
{
	gchar *text = g_strdup_printf("[module.touchpanel]\npath=\n"
	                              "wake_gesture_path=%s\n%s", node, extra);

	write_file(conf, text);
	g_free(text);
}

/* The tissot's: the switch and nothing else, so every default applies. */
static void test_defaults(void)
{
	tp_wake_t wake;

	setup();
	write_conf("");
	write_file(node, "x");

	tp_wake_load(&wake);
	g_assert_true(tp_wake_supported(&wake));
	g_assert_cmpstr(wake.path, ==, node);
	g_assert_cmpstr(wake.on, ==, "1");
	g_assert_cmpstr(wake.off, ==, "0");
	g_assert_cmpint(wake.key, ==, KEY_WAKEUP);
	g_assert_false(wake.armed);

	tp_wake_free(&wake);
	teardown();
}

static void test_configured_values(void)
{
	tp_wake_t wake;

	setup();
	write_conf("wake_gesture_on=on\nwake_gesture_off=off\nwake_gesture_key=116\n");

	tp_wake_load(&wake);
	g_assert_cmpstr(wake.on, ==, "on");
	g_assert_cmpstr(wake.off, ==, "off");
	g_assert_cmpint(wake.key, ==, KEY_POWER);

	tp_wake_free(&wake);
	teardown();
}

/* No switch named, or no nyx.conf at all: the device has no wake gesture. */
static void test_not_configured(void)
{
	tp_wake_t wake;

	setup();

	tp_wake_load(&wake);
	g_assert_false(tp_wake_supported(&wake));
	g_assert_cmpint(tp_wake_arm(&wake, true), ==, NYX_ERROR_NOT_IMPLEMENTED);
	g_assert_false(tp_wake_is_gesture(&wake, EV_KEY, KEY_WAKEUP, 1));
	tp_wake_free(&wake);

	write_file(conf, "[module.touchpanel]\npath=/dev/input/event1\nwake_gesture_path=\n");
	tp_wake_load(&wake);
	g_assert_false(tp_wake_supported(&wake));
	g_assert_cmpint(tp_wake_arm(&wake, true), ==, NYX_ERROR_NOT_IMPLEMENTED);
	tp_wake_free(&wake);

	teardown();
}

static void test_arm_writes_the_switch(void)
{
	tp_wake_t wake;
	gchar *written;

	setup();
	write_conf("wake_gesture_on=11\nwake_gesture_off=0\n");
	write_file(node, "stale value");

	tp_wake_load(&wake);

	g_assert_cmpint(tp_wake_arm(&wake, true), ==, NYX_ERROR_NONE);
	g_assert_true(wake.armed);
	written = read_file(node);
	/* The node is a real file here, so what a store would have been handed is
	 * its first bytes; a sysfs node keeps nothing of the old value. */
	g_assert_true(g_str_has_prefix(written, "11"));
	g_free(written);

	g_assert_cmpint(tp_wake_arm(&wake, false), ==, NYX_ERROR_NONE);
	g_assert_false(wake.armed);
	written = read_file(node);
	g_assert_true(g_str_has_prefix(written, "0"));
	g_free(written);

	tp_wake_free(&wake);
	teardown();
}

/* Written again each time it is asked for: the driver may have lost it. */
static void test_arm_writes_every_time(void)
{
	tp_wake_t wake;
	gchar *written;

	setup();
	write_conf("");
	write_file(node, "0");

	tp_wake_load(&wake);
	g_assert_cmpint(tp_wake_arm(&wake, true), ==, NYX_ERROR_NONE);

	write_file(node, "0");
	g_assert_cmpint(tp_wake_arm(&wake, true), ==, NYX_ERROR_NONE);
	written = read_file(node);
	g_assert_cmpstr(written, ==, "1");
	g_free(written);

	tp_wake_free(&wake);
	teardown();
}

/* A switch that is not there: an error, and the gesture not taken as armed. */
static void test_arm_fails_without_the_node(void)
{
	tp_wake_t wake;

	setup();
	write_conf("");

	tp_wake_load(&wake);
	g_assert_true(tp_wake_supported(&wake));
	g_assert_cmpint(tp_wake_arm(&wake, true), ==, NYX_ERROR_GENERIC);
	g_assert_false(wake.armed);
	g_assert_false(tp_wake_is_gesture(&wake, EV_KEY, KEY_WAKEUP, 1));

	tp_wake_free(&wake);
	teardown();
}

static void test_gesture_events(void)
{
	tp_wake_t wake;

	setup();
	write_conf("");
	write_file(node, "0");
	tp_wake_load(&wake);

	/* Not before it is armed. */
	g_assert_false(tp_wake_is_gesture(&wake, EV_KEY, KEY_WAKEUP, 1));

	g_assert_cmpint(tp_wake_arm(&wake, true), ==, NYX_ERROR_NONE);
	g_assert_true(tp_wake_is_gesture(&wake, EV_KEY, KEY_WAKEUP, 1));
	/* The release and an auto-repeat are not a second gesture. */
	g_assert_false(tp_wake_is_gesture(&wake, EV_KEY, KEY_WAKEUP, 0));
	g_assert_false(tp_wake_is_gesture(&wake, EV_KEY, KEY_WAKEUP, 2));
	/* A touch, the panel's other keys, and the same number in another type. */
	g_assert_false(tp_wake_is_gesture(&wake, EV_KEY, BTN_TOUCH, 1));
	g_assert_false(tp_wake_is_gesture(&wake, EV_KEY, KEY_POWER, 1));
	g_assert_false(tp_wake_is_gesture(&wake, EV_KEY, KEY_HOMEPAGE, 1));
	g_assert_false(tp_wake_is_gesture(&wake, EV_ABS, KEY_WAKEUP, 1));
	g_assert_false(tp_wake_is_gesture(&wake, EV_SYN, SYN_REPORT, 0));

	/* And not after it is disarmed. */
	g_assert_cmpint(tp_wake_arm(&wake, false), ==, NYX_ERROR_NONE);
	g_assert_false(tp_wake_is_gesture(&wake, EV_KEY, KEY_WAKEUP, 1));

	tp_wake_free(&wake);
	teardown();
}

/* A driver that reports the gesture as KEY_POWER (ILITEK). */
static void test_gesture_with_configured_key(void)
{
	tp_wake_t wake;

	setup();
	write_conf("wake_gesture_key=116\n");
	write_file(node, "0");
	tp_wake_load(&wake);
	g_assert_cmpint(tp_wake_arm(&wake, true), ==, NYX_ERROR_NONE);

	g_assert_true(tp_wake_is_gesture(&wake, EV_KEY, KEY_POWER, 1));
	g_assert_false(tp_wake_is_gesture(&wake, EV_KEY, KEY_WAKEUP, 1));

	tp_wake_free(&wake);
	teardown();
}

static void test_parse_key(void)
{
	g_assert_cmpint(tp_wake_parse_key(NULL), ==, KEY_WAKEUP);
	g_assert_cmpint(tp_wake_parse_key(""), ==, KEY_WAKEUP);
	g_assert_cmpint(tp_wake_parse_key("143"), ==, KEY_WAKEUP);
	g_assert_cmpint(tp_wake_parse_key("116"), ==, KEY_POWER);
	g_assert_cmpint(tp_wake_parse_key("767"), ==, KEY_MAX);

	/* Not a key code: the default, never a key the user can press. */
	g_assert_cmpint(tp_wake_parse_key("0"), ==, KEY_WAKEUP);
	g_assert_cmpint(tp_wake_parse_key("-1"), ==, KEY_WAKEUP);
	g_assert_cmpint(tp_wake_parse_key("768"), ==, KEY_WAKEUP);
	g_assert_cmpint(tp_wake_parse_key("KEY_POWER"), ==, KEY_WAKEUP);
	g_assert_cmpint(tp_wake_parse_key("116 "), ==, KEY_WAKEUP);
	g_assert_cmpint(tp_wake_parse_key("0x74"), ==, KEY_WAKEUP);
	g_assert_cmpint(tp_wake_parse_key("99999999999999999999"), ==, KEY_WAKEUP);
}

int main(int argc, char **argv)
{
	g_test_init(&argc, &argv, NULL);

	g_test_add_func("/touchpanel/wake/defaults", test_defaults);
	g_test_add_func("/touchpanel/wake/configured-values", test_configured_values);
	g_test_add_func("/touchpanel/wake/not-configured", test_not_configured);
	g_test_add_func("/touchpanel/wake/arm-writes-the-switch", test_arm_writes_the_switch);
	g_test_add_func("/touchpanel/wake/arm-writes-every-time", test_arm_writes_every_time);
	g_test_add_func("/touchpanel/wake/arm-fails-without-the-node", test_arm_fails_without_the_node);
	g_test_add_func("/touchpanel/wake/gesture-events", test_gesture_events);
	g_test_add_func("/touchpanel/wake/gesture-with-configured-key", test_gesture_with_configured_key);
	g_test_add_func("/touchpanel/wake/parse-key", test_parse_key);

	return g_test_run();
}
