// Copyright (c) 2026 Herman van Hazendonk <github.com@herrie.org>
// SPDX-License-Identifier: Apache-2.0

/*
 * Host-side tests for the keys module as a whole (keys_common.c with
 * device/keys.c), driven the way luna-displaymanager does: open it, poll its
 * event source, and drain the events when that is readable. That includes its
 * notifier thread, key devices that come and go, and closing it and opening it
 * again in the same process.
 *
 * A key device is a pseudo terminal: a link to its slave is the event node,
 * what is written to the master is what the kernel would report, and closing
 * the master hangs the node up like an unregistered device.
 *
 * Build and run: src/keys/tests/run-host-tests.sh
 */

#ifndef _GNU_SOURCE
#define _GNU_SOURCE     /* posix_openpt() and friends */
#endif

#include <fcntl.h>
#include <poll.h>
#include <stdlib.h>
#include <string.h>
#include <termios.h>
#include <time.h>
#include <unistd.h>
#include <glib.h>
#include <glib/gstdio.h>
#include <linux/input.h>

static gchar *conf;
#define NYX_CONF_FILE conf

#include "../keys_common.c"
#include "../device/keys.c"

nyx_error_t nyx_module_register_method(nyx_instance_t instance, nyx_device_t *device,
                                       module_method_t method, const char *symbol)
{
	(void) instance;
	(void) device;
	(void) method;
	(void) symbol;
	return NYX_ERROR_NONE;
}

static gchar *top;
static nyx_device_t *device;
static int event_fd;

typedef struct {
	int master;
	gchar *link;
} keypad_t;

static gchar *node_path(const gchar *node)
{
	return g_build_filename(top, node, NULL);
}

static keypad_t plug(const gchar *node)
{
	keypad_t pad;
	struct termios tio;
	const char *slave;
	int fd;

	pad.master = posix_openpt(O_RDWR | O_NOCTTY);
	g_assert_cmpint(pad.master, >=, 0);
	g_assert_cmpint(grantpt(pad.master), ==, 0);
	g_assert_cmpint(unlockpt(pad.master), ==, 0);
	slave = ptsname(pad.master);
	g_assert_nonnull(slave);

	fd = open(slave, O_RDWR | O_NOCTTY);
	g_assert_cmpint(fd, >=, 0);
	g_assert_cmpint(tcgetattr(fd, &tio), ==, 0);
	cfmakeraw(&tio);
	g_assert_cmpint(tcsetattr(fd, TCSANOW, &tio), ==, 0);
	close(fd);

	pad.link = node_path(node);
	g_assert_cmpint(symlink(slave, pad.link), ==, 0);
	return pad;
}

static void unplug(keypad_t *pad)
{
	g_assert_cmpint(g_unlink(pad->link), ==, 0);
	close(pad->master);
	g_free(pad->link);
}

static void report(const keypad_t *pad, uint16_t type, uint16_t code, int32_t value)
{
	struct input_event event;

	memset(&event, 0, sizeof(event));
	event.type = type;
	event.code = code;
	event.value = value;
	g_assert_cmpint(write(pad->master, &event, sizeof(event)), ==, sizeof(event));
}

static void key(const keypad_t *pad, uint16_t code, int32_t value)
{
	report(pad, EV_KEY, code, value);
	report(pad, EV_SYN, SYN_REPORT, 0);
}

static bool readable(int timeout)
{
	struct pollfd pfd = { event_fd, POLLIN, 0 };

	return poll(&pfd, 1, timeout) > 0;
}

typedef struct {
	int events;
	int power_down;
	int power_up;
	int volume_up;
	int repeats;
} seen_t;

/* Drain until nothing has come for a while. Bounded, so an event source that
 * never becomes quiet is a failure and not a hang. */
static seen_t drain(void)
{
	seen_t seen = { 0, 0, 0, 0, 0 };
	int rounds = 0;

	while (readable(150)) {
		nyx_event_t *event = NULL;

		g_assert_cmpint(++rounds, <, 200);

		while (keys_get_event(device, &event) == NYX_ERROR_NONE && event) {
			nyx_event_keys_t *k = (nyx_event_keys_t *) event;

			seen.events++;

			if (k->key_type == NYX_KEY_TYPE_CUSTOM && k->key == NYX_KEYS_CUSTOM_KEY_POWER_ON) {
				if (k->key_is_press)
					seen.power_down++;
				else
					seen.power_up++;
			}

			if (k->key_type == NYX_KEY_TYPE_CUSTOM && k->key == NYX_KEYS_CUSTOM_KEY_VOL_UP)
				seen.volume_up++;

			if (k->key_is_auto_repeat)
				seen.repeats++;

			keys_release_event(device, event);
			event = NULL;
		}
	}

	return seen;
}

/* Until the notifier thread has opened a node that appeared. */
static bool wait_until_open(int slot)
{
	int n;

	for (n = 0; n < 300; n++) {
		int missing;

		g_usleep(10000);
		pthread_mutex_lock(&fd_mutex);
		missing = keypad_event_fd[slot] < 0;
		pthread_mutex_unlock(&fd_mutex);

		if (!missing)
			return true;
	}

	return false;
}

static void open_module(void)
{
	g_assert_cmpint(nyx_module_open(NULL, &device), ==, NYX_ERROR_NONE);
	g_assert_cmpint(keys_get_event_source(device, &event_fd), ==, NYX_ERROR_NONE);
}

static void close_module(void)
{
	g_assert_cmpint(nyx_module_close(device), ==, NYX_ERROR_NONE);
	device = NULL;
}

static void setup(const gchar *first, const gchar *second)
{
	gchar *a, *b, *text;

	top = g_dir_make_tmp("keys-module-test-XXXXXX", NULL);
	g_assert_nonnull(top);
	conf = node_path("nyx.conf");
	a = node_path(first);
	b = second ? node_path(second) : g_strdup("");
	/* Separator terminated, as luneos-device-config writes it. */
	text = g_strdup_printf("[module.keys]\npaths=%s;%s%s\n", a, b, second ? ";" : "");
	g_assert_true(g_file_set_contents(conf, text, -1, NULL));
	g_free(text);
	g_free(b);
	g_free(a);
}

static void teardown(void)
{
	g_unlink(conf);
	g_assert_cmpint(g_rmdir(top), ==, 0);
	g_free(conf);
	g_free(top);
}

static int count_entries(const gchar *path)
{
	GDir *dir = g_dir_open(path, 0, NULL);
	int count = 0;

	g_assert_nonnull(dir);

	while (g_dir_read_name(dir))
		count++;

	g_dir_close(dir);
	return count;
}

/* ---------------------------------------------------------------- tests --- */

static void test_press_and_release(void)
{
	keypad_t pad;
	seen_t seen;

	setup("event0", NULL);
	pad = plug("event0");
	open_module();

	key(&pad, KEY_POWER, 1);
	key(&pad, KEY_POWER, 0);
	key(&pad, KEY_VOLUMEUP, 1);
	key(&pad, KEY_VOLUMEUP, 2);
	key(&pad, KEY_VOLUMEUP, 0);
	seen = drain();
	g_assert_cmpint(seen.events, ==, 5);
	g_assert_cmpint(seen.power_down, ==, 1);
	g_assert_cmpint(seen.power_up, ==, 1);
	g_assert_cmpint(seen.volume_up, ==, 3);
	g_assert_cmpint(seen.repeats, ==, 1);

	close_module();
	unplug(&pad);
	teardown();
}

/* The power press must not be lost to another node's events: they come
 * together on resume. */
static void test_two_nodes_at_once(void)
{
	keypad_t power, volume;
	seen_t seen;
	int n;

	setup("event0", "event1");
	power = plug("event0");
	volume = plug("event1");
	open_module();

	for (n = 0; n < 20; n++) {
		key(&power, KEY_POWER, 1);
		key(&volume, KEY_VOLUMEUP, 1);
	}

	seen = drain();
	g_assert_cmpint(seen.power_down, ==, 20);
	g_assert_cmpint(seen.volume_up, ==, 20);

	close_module();
	unplug(&volume);
	unplug(&power);
	teardown();
}

/* More than one read of the module takes. */
static void test_burst(void)
{
	keypad_t pad;
	int n;

	setup("event0", NULL);
	pad = plug("event0");
	open_module();

	for (n = 0; n < 80; n++)
		key(&pad, KEY_VOLUMEUP, 1);

	g_assert_cmpint(drain().volume_up, ==, 80);

	close_module();
	unplug(&pad);
	teardown();
}

static void test_late_node(void)
{
	keypad_t power, late;
	seen_t seen;

	setup("event0", "event1");
	power = plug("event0");
	open_module();

	key(&power, KEY_POWER, 1);
	g_assert_cmpint(drain().power_down, ==, 1);

	late = plug("event1");
	g_assert_true(wait_until_open(1));
	key(&late, KEY_VOLUMEUP, 1);
	key(&power, KEY_POWER, 0);
	seen = drain();
	g_assert_cmpint(seen.volume_up, ==, 1);
	g_assert_cmpint(seen.power_up, ==, 1);

	close_module();
	unplug(&late);
	unplug(&power);
	teardown();
}

/* A keyboard that re-enumerates, while the power key keeps working. */
static void test_gone_and_back(void)
{
	keypad_t power, pad;
	struct timespec before, after;
	double used;
	int n;

	setup("event0", "event1");
	power = plug("event0");
	pad = plug("event1");
	open_module();

	for (n = 0; n < 5; n++) {
		key(&pad, KEY_VOLUMEUP, 1);
		unplug(&pad);
		key(&power, KEY_POWER, 1);
		g_assert_cmpint(drain().power_down, ==, 1);

		/* And without a thread spinning on the dead node. */
		clock_gettime(CLOCK_PROCESS_CPUTIME_ID, &before);
		g_usleep(200000);
		clock_gettime(CLOCK_PROCESS_CPUTIME_ID, &after);
		used = (double)(after.tv_sec - before.tv_sec) +
		       (double)(after.tv_nsec - before.tv_nsec) / 1e9;
		g_assert_cmpfloat(used, <, 0.1);

		pad = plug("event1");
		g_assert_true(wait_until_open(1));
		key(&pad, KEY_VOLUMEUP, 1);
		g_assert_cmpint(drain().volume_up, ==, 1);
	}

	close_module();
	unplug(&pad);
	unplug(&power);
	teardown();
}

/* Closing gives everything back, and the module works when opened again. */
static void test_close_and_reopen(void)
{
	keypad_t power, volume;
	seen_t seen;
	int n, fds, threads;

	setup("event0", "event1");
	power = plug("event0");
	volume = plug("event1");
	fds = count_entries("/proc/self/fd");
	threads = count_entries("/proc/self/task");

	for (n = 0; n < 4; n++) {
		open_module();
		key(&power, KEY_POWER, 1);
		key(&volume, KEY_VOLUMEUP, 1);
		seen = drain();
		g_assert_cmpint(seen.power_down, ==, 1);
		g_assert_cmpint(seen.volume_up, ==, 1);
		close_module();

		/* nyx unloads the module now: a thread left running would execute
		 * code that is no longer there. */
		g_assert_cmpint(count_entries("/proc/self/task"), ==, threads);
		g_assert_cmpint(count_entries("/proc/self/fd"), ==, fds);
	}

	unplug(&volume);
	unplug(&power);
	teardown();
}

/* Closed with a key held and its press signalled but not read, which is when
 * the notifier thread waits for the reader. */
static void test_close_with_event_pending(void)
{
	keypad_t pad;
	int threads;

	setup("event0", NULL);
	pad = plug("event0");
	threads = count_entries("/proc/self/task");

	open_module();
	key(&pad, KEY_POWER, 1);
	g_assert_true(readable(2000));
	close_module();
	g_assert_cmpint(count_entries("/proc/self/task"), ==, threads);

	/* The press is still in the device, and arrives once. */
	open_module();
	g_assert_cmpint(drain().power_down, ==, 1);
	key(&pad, KEY_POWER, 0);
	g_assert_cmpint(drain().power_up, ==, 1);
	close_module();

	unplug(&pad);
	teardown();
}

/* Closed halfway through the events of one read. */
static void test_close_between_events(void)
{
	keypad_t pad;
	seen_t seen;
	nyx_event_t *event = NULL;

	setup("event0", NULL);
	pad = plug("event0");
	open_module();

	key(&pad, KEY_POWER, 1);
	key(&pad, KEY_POWER, 0);
	g_assert_true(readable(2000));
	g_assert_cmpint(keys_get_event(device, &event), ==, NYX_ERROR_NONE);
	g_assert_nonnull(event);
	keys_release_event(device, event);
	close_module();

	/* Nothing of the old session turns up in the new one. */
	open_module();
	(void) drain();
	key(&pad, KEY_VOLUMEUP, 1);
	seen = drain();
	g_assert_cmpint(seen.volume_up, ==, 1);
	g_assert_cmpint(seen.events, ==, 1);
	close_module();

	unplug(&pad);
	teardown();
}

static void test_nothing_configured(void)
{
	nyx_device_t *unused = NULL;

	setup("event0", NULL);
	g_assert_true(g_file_set_contents(conf, "[module.keys]\npaths=\n", -1, NULL));
	g_assert_cmpint(nyx_module_open(NULL, &unused), ==, NYX_ERROR_NOT_FOUND);
	g_assert_null(unused);
	teardown();
}

static void *no_op(void *data)
{
	return data;
}

int main(int argc, char **argv)
{
	pthread_t thread;

	/* TSan starts a thread of its own with the first one; have it counted. */
	g_assert_cmpint(pthread_create(&thread, NULL, no_op, NULL), ==, 0);
	pthread_join(thread, NULL);

	g_test_init(&argc, &argv, NULL);

	g_test_add_func("/keys/module/press-and-release", test_press_and_release);
	g_test_add_func("/keys/module/two-nodes-at-once", test_two_nodes_at_once);
	g_test_add_func("/keys/module/burst", test_burst);
	g_test_add_func("/keys/module/late-node", test_late_node);
	g_test_add_func("/keys/module/gone-and-back", test_gone_and_back);
	g_test_add_func("/keys/module/close-and-reopen", test_close_and_reopen);
	g_test_add_func("/keys/module/close-with-event-pending", test_close_with_event_pending);
	g_test_add_func("/keys/module/close-between-events", test_close_between_events);
	g_test_add_func("/keys/module/nothing-configured", test_nothing_configured);

	return g_test_run();
}
