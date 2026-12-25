// Copyright (c) 2026 Herman van Hazendonk <github.com@herrie.org>
// SPDX-License-Identifier: Apache-2.0

/*
 * Host-side tests for a touchscreen that is not there when the touchpanel
 * module is opened, or not all the time.
 *
 * The whole module is compiled in and driven the way luna-displaymanager does:
 * open it once, poll its event source, and drain the events when that is
 * readable. The input directory and /sys/class/input are fixtures. A
 * touchscreen is a pseudo terminal: a link to its slave is the event node, what
 * is written to the master is what the kernel would report, and closing the
 * master hangs the node up like an unregistered device. The evdev ioctls are
 * answered by the ioctl() below.
 *
 * Build and run: src/touchpanel/tests/run-host-tests.sh
 */

#ifndef _GNU_SOURCE
#define _GNU_SOURCE     /* posix_openpt() and friends */
#endif

#include <fcntl.h>
#include <poll.h>
#include <stdarg.h>
#include <stdint.h>
#include <stdlib.h>
#include <string.h>
#include <termios.h>
#include <unistd.h>
#include <glib.h>
#include <glib/gstdio.h>
#include <linux/input.h>
#include <sys/ioctl.h>
#include <sys/syscall.h>

static gchar *conf;
static gchar *input_dir;
static gchar *sys_dir;

#define NYX_CONF_FILE conf
#define TP_INPUT_DIR input_dir
#define TP_SYS_INPUT_DIR sys_dir

#include "../touchpanel_source.c"
#include "../touchpanel_wake.c"
#include "../touchpanel_gestures.c"
#include "../touchpanel_common.c"
/* Last: it leaves a #pragma pack(4) behind for whatever comes after it. */
#include "../touchpanel.c"

nyx_error_t nyx_module_register_method(nyx_instance_t instance, nyx_device_t *device,
                                       module_method_t method, const char *symbol)
{
	(void) instance;
	(void) device;
	(void) method;
	(void) symbol;
	return NYX_ERROR_NONE;
}

/* Is the panel being tested a multitouch one? */
static bool multitouch;
/* Does the next node that is opened refuse the evdev ioctls? */
static bool not_evdev;

int ioctl(int fd, unsigned long request, ...)
{
	va_list args;
	void *arg;

	va_start(args, request);
	arg = va_arg(args, void *);
	va_end(args);

	if (_IOC_TYPE(request) == 'E')
	{
		unsigned int nr = _IOC_NR(request);

		if (not_evdev)
		{
			errno = EINVAL;
			return -1;
		}

		memset(arg, 0, _IOC_SIZE(request));

		if (nr == _IOC_NR(EVIOCGBIT(EV_ABS, 0)) && multitouch)
		{
			unsigned long *bits = arg;
			const int axes[] = { ABS_MT_SLOT, ABS_MT_POSITION_X,
			                     ABS_MT_POSITION_Y, ABS_MT_TRACKING_ID
			                   };
			size_t n;

			for (n = 0; n < G_N_ELEMENTS(axes); n++)
			{
				bits[axes[n] / TP_BITS_PER_LONG] |= 1UL << (axes[n] % TP_BITS_PER_LONG);
			}
		}
		else if (nr >= _IOC_NR(EVIOCGABS(0)) && nr < _IOC_NR(EVIOCGABS(0)) + ABS_CNT)
		{
			struct input_absinfo *abs = arg;

			abs->maximum = nr == _IOC_NR(EVIOCGABS(ABS_MT_SLOT)) ? 9 : 1000;
		}

		return 0;
	}

	return (int) syscall(SYS_ioctl, fd, request, arg);
}

/* ------------------------------------------------------------- fixtures --- */

static gchar *top;
static nyx_device_t *device;
static int event_fd;

typedef struct
{
	int master;
	gchar *link;        /* <input_dir>/eventN */
	gchar *sys_node;    /* <sys_dir>/eventN */
	gchar *sys_pty;     /* the same for the slave the link resolves to */
} panel_t;

static void sys_name(const gchar *node_dir, const gchar *name)
{
	gchar *dir = g_build_filename(node_dir, "device", NULL);
	gchar *file = g_build_filename(dir, "name", NULL);
	gchar *line = g_strdup_printf("%s\n", name);

	g_assert_cmpint(g_mkdir_with_parents(dir, 0755), ==, 0);
	g_assert_true(g_file_set_contents(file, line, -1, NULL));
	g_free(line);
	g_free(file);
	g_free(dir);
}

static void remove_tree(const gchar *path)
{
	GDir *dir;
	const gchar *entry;

	if (!g_file_test(path, G_FILE_TEST_IS_SYMLINK) &&
	        (dir = g_dir_open(path, 0, NULL)) != NULL)
	{
		while ((entry = g_dir_read_name(dir)) != NULL)
		{
			gchar *child = g_build_filename(path, entry, NULL);

			remove_tree(child);
			g_free(child);
		}

		g_dir_close(dir);
	}

	(void) g_remove(path);
}

/* Register an input device: sysfs first, then the node, like the kernel. */
static panel_t plug_at(const gchar *link, const gchar *node, const gchar *name)
{
	panel_t panel;
	struct termios tio;
	gchar *base;
	const char *slave;
	int fd;

	panel.master = posix_openpt(O_RDWR | O_NOCTTY);
	g_assert_cmpint(panel.master, >=, 0);
	g_assert_cmpint(grantpt(panel.master), ==, 0);
	g_assert_cmpint(unlockpt(panel.master), ==, 0);
	slave = ptsname(panel.master);
	g_assert_nonnull(slave);

	fd = open(slave, O_RDWR | O_NOCTTY);
	g_assert_cmpint(fd, >=, 0);
	g_assert_cmpint(tcgetattr(fd, &tio), ==, 0);
	cfmakeraw(&tio);
	g_assert_cmpint(tcsetattr(fd, TCSANOW, &tio), ==, 0);
	close(fd);

	base = g_path_get_basename(slave);
	panel.sys_node = g_build_filename(sys_dir, node, NULL);
	panel.sys_pty = g_build_filename(sys_dir, base, NULL);
	g_free(base);
	sys_name(panel.sys_node, name);
	sys_name(panel.sys_pty, name);

	panel.link = g_strdup(link);
	g_assert_cmpint(symlink(slave, link), ==, 0);
	return panel;
}

static panel_t plug(const gchar *node, const gchar *name)
{
	gchar *link = g_build_filename(input_dir, node, NULL);
	panel_t panel = plug_at(link, node, name);

	g_free(link);
	return panel;
}

static void unplug(panel_t *panel)
{
	g_assert_cmpint(g_unlink(panel->link), ==, 0);
	remove_tree(panel->sys_node);
	remove_tree(panel->sys_pty);
	close(panel->master);
	g_free(panel->link);
	g_free(panel->sys_node);
	g_free(panel->sys_pty);
}

static void report(const panel_t *panel, uint16_t type, uint16_t code, int32_t value)
{
	struct input_event event;

	memset(&event, 0, sizeof(event));
	event.type = type;
	event.code = code;
	event.value = value;
	g_assert_cmpint(write(panel->master, &event, sizeof(event)), ==, sizeof(event));
}

static void tap(const panel_t *panel)
{
	report(panel, EV_ABS, ABS_X, 100);
	report(panel, EV_ABS, ABS_Y, 200);
	report(panel, EV_KEY, BTN_TOUCH, 1);
	report(panel, EV_SYN, SYN_REPORT, 0);
	report(panel, EV_KEY, BTN_TOUCH, 0);
	report(panel, EV_SYN, SYN_REPORT, 0);
}

static void set_conf(const gchar *path, const gchar *name)
{
	gchar *text = g_strdup_printf("[module.touchpanel]\npath=%s\nname=%s\n", path, name);

	g_assert_true(g_file_set_contents(conf, text, -1, NULL));
	g_free(text);
}

static bool readable(void)
{
	struct pollfd pfd = { event_fd, POLLIN, 0 };

	return poll(&pfd, 1, 50) > 0;
}

/* What luna-displaymanager does with the event source: how many of the events
 * it got were touches. Bounded, so an event source that never becomes quiet is
 * a failure and not a hang. */
static int touches(void)
{
	int seen = 0, rounds = 0;

	while (readable())
	{
		nyx_event_t *event = NULL;

		g_assert_cmpint(++rounds, <, 100);

		while (touchpanel_get_event(device, &event) == NYX_ERROR_NONE && event)
		{
			if (((nyx_event_touchpanel_t *) event)->item_count > 0)
			{
				seen++;
			}

			touchpanel_release_event(device, event);
			event = NULL;
		}
	}

	return seen;
}

static void open_module(void)
{
	g_assert_cmpint(nyx_module_open(NULL, &device), ==, NYX_ERROR_NONE);
	g_assert_cmpint(touchpanel_get_event_source(device, &event_fd), ==, NYX_ERROR_NONE);
	g_assert_cmpint(event_fd, >, 0);
}

static void close_module(void)
{
	g_assert_cmpint(nyx_module_close(device), ==, NYX_ERROR_NONE);
	device = NULL;
}

static void setup(void)
{
	top = g_dir_make_tmp("touchpanel-hotplug-test-XXXXXX", NULL);
	g_assert_nonnull(top);
	conf = g_build_filename(top, "nyx.conf", NULL);
	input_dir = g_build_filename(top, "input", NULL);
	sys_dir = g_build_filename(top, "sys", NULL);
	g_assert_cmpint(g_mkdir(input_dir, 0755), ==, 0);
	g_assert_cmpint(g_mkdir(sys_dir, 0755), ==, 0);
	multitouch = false;
	not_evdev = false;
}

static void teardown(void)
{
	remove_tree(top);
	g_free(top);
	g_free(conf);
	g_free(input_dir);
	g_free(sys_dir);
}

static gchar *node_path(const gchar *node)
{
	return g_build_filename(input_dir, node, NULL);
}

/* ---------------------------------------------------------------- tests --- */

/* Every device that worked before: there from the start, given by its path. */
static void test_present_by_path(void)
{
	gchar *path;
	panel_t panel;

	setup();
	path = node_path("event1");
	set_conf(path, "");
	panel = plug("event1", "ft5435_ts");

	open_module();
	g_assert_cmpint(touches(), ==, 0);
	tap(&panel);
	g_assert_cmpint(touches(), >, 0);
	close_module();

	unplug(&panel);
	g_free(path);
	teardown();
}

/* The Xperia XA2: no node, so no path in nyx.conf either, only the name. */
static void test_late_by_name(void)
{
	panel_t keys, panel;
	int before;

	setup();
	set_conf("", "synaptics_dsx");
	keys = plug("event0", "qpnp_pon");

	open_module();
	before = event_fd;
	g_assert_cmpint(touches(), ==, 0);
	g_assert_cmpint(touchpanel_source.fd, ==, -1);
	/* Not taken for the touchscreen, and nothing to wake up for. */
	tap(&keys);
	g_assert_false(readable());

	panel = plug("event6", "synaptics_dsx");
	g_assert_true(readable());
	g_assert_cmpint(touches(), ==, 0);
	tap(&panel);
	g_assert_cmpint(touches(), >, 0);

	/* The caller asked for the event source once. */
	g_assert_cmpint(touchpanel_get_event_source(device, &event_fd), ==, NYX_ERROR_NONE);
	g_assert_cmpint(event_fd, ==, before);
	close_module();

	unplug(&panel);
	unplug(&keys);
	teardown();
}

static void test_late_by_path(void)
{
	gchar *path;
	panel_t panel;

	setup();
	path = node_path("event3");
	set_conf(path, "");

	open_module();
	panel = plug("event3", "whatever");
	g_assert_cmpint(touches(), ==, 0);
	tap(&panel);
	g_assert_cmpint(touches(), >, 0);
	close_module();

	unplug(&panel);
	g_free(path);
	teardown();
}

/* A by-path link, whose directory does not exist yet either. */
static void test_late_directory(void)
{
	gchar *dir, *path;
	panel_t panel;

	setup();
	dir = node_path("by-path");
	path = g_build_filename(dir, "platform-i2c-event", NULL);
	set_conf(path, "");

	open_module();
	g_assert_cmpint(g_mkdir(dir, 0755), ==, 0);
	g_assert_cmpint(touches(), ==, 0);
	panel = plug_at(path, "event3", "whatever");
	g_assert_cmpint(touches(), ==, 0);
	tap(&panel);
	g_assert_cmpint(touches(), >, 0);
	close_module();

	unplug(&panel);
	g_free(path);
	g_free(dir);
	teardown();
}

/* Unregistered in the middle of a touch, and back under another number. */
static void test_gone_and_back(void)
{
	panel_t panel;
	int n;

	setup();
	set_conf("", "synaptics_dsx");
	panel = plug("event6", "synaptics_dsx");
	open_module();

	for (n = 0; n < 3; n++)
	{
		report(&panel, EV_KEY, BTN_TOUCH, 1);
		report(&panel, EV_SYN, SYN_REPORT, 0);
		g_assert_cmpint(touches(), >, 0);

		unplug(&panel);
		/* Notices, and then is quiet: touches() fails if it stays readable. */
		g_assert_cmpint(touches(), ==, 0);
		g_assert_cmpint(touchpanel_source.fd, ==, -1);

		panel = plug(n % 2 ? "event6" : "event7", "synaptics_dsx");
		g_assert_cmpint(touches(), ==, 0);
		tap(&panel);
		g_assert_cmpint(touches(), >, 0);
	}

	close_module();
	unplug(&panel);
	teardown();
}

/* The number in nyx.conf is another device's by now: the name wins. */
static void test_name_over_path(void)
{
	gchar *path;
	panel_t other, panel;

	setup();
	path = node_path("event1");
	set_conf(path, "synaptics_dsx");
	other = plug("event1", "gpio-keys");
	panel = plug("event2", "synaptics_dsx");

	open_module();
	tap(&other);
	g_assert_cmpint(touches(), ==, 0);
	tap(&panel);
	g_assert_cmpint(touches(), >, 0);
	close_module();

	unplug(&panel);
	unplug(&other);
	g_free(path);
	teardown();
}

/* Two nodes of that name: the one luneos-device-config chose. */
static void test_path_among_equal_names(void)
{
	gchar *path;
	panel_t first, second;

	setup();
	path = node_path("event2");
	set_conf(path, "goodix");
	first = plug("event1", "goodix");
	second = plug("event2", "goodix");

	open_module();
	tap(&first);
	g_assert_cmpint(touches(), ==, 0);
	tap(&second);
	g_assert_cmpint(touches(), >, 0);
	close_module();

	unplug(&second);
	unplug(&first);
	g_free(path);
	teardown();
}

/* A second-source panel with another name: the derived path is still right. */
static void test_path_when_name_is_unknown(void)
{
	gchar *path;
	panel_t panel;

	setup();
	path = node_path("event1");
	set_conf(path, "synaptics_dsx");
	panel = plug("event1", "himax-touchscreen");

	open_module();
	tap(&panel);
	g_assert_cmpint(touches(), >, 0);
	close_module();

	unplug(&panel);
	g_free(path);
	teardown();
}

/* A node that is there but cannot be used is waited past, not a failure. */
static void test_unusable_node(void)
{
	panel_t panel;

	setup();
	set_conf("", "synaptics_dsx");
	panel = plug("event6", "synaptics_dsx");
	not_evdev = true;

	open_module();
	g_assert_cmpint(touches(), ==, 0);
	g_assert_cmpint(touchpanel_source.fd, ==, -1);

	unplug(&panel);
	not_evdev = false;
	panel = plug("event6", "synaptics_dsx");
	g_assert_cmpint(touches(), ==, 0);
	tap(&panel);
	g_assert_cmpint(touches(), >, 0);
	close_module();

	unplug(&panel);
	teardown();
}

/* Nothing there and nothing to watch: that is still an error. */
static void test_no_input_directory(void)
{
	nyx_device_t *unused = NULL;

	setup();
	set_conf("", "synaptics_dsx");
	g_assert_cmpint(g_rmdir(input_dir), ==, 0);

	g_assert_cmpint(nyx_module_open(NULL, &unused), ==, NYX_ERROR_GENERIC);
	free(unused);
	teardown();
}

#ifndef TP_TEST_NO_MTDEV
static void finger(const panel_t *panel, int slot, int id)
{
	report(panel, EV_ABS, ABS_MT_SLOT, slot);
	report(panel, EV_ABS, ABS_MT_TRACKING_ID, id);

	if (id >= 0)
	{
		report(panel, EV_ABS, ABS_MT_POSITION_X, 100);
		report(panel, EV_ABS, ABS_MT_POSITION_Y, 200);
	}

	report(panel, EV_SYN, SYN_REPORT, 0);
}

/* The same through mtdev, which is how phone panels are read. */
static void test_multitouch(void)
{
	panel_t panel;

	setup();
	multitouch = true;
	set_conf("", "synaptics_dsx");
	open_module();

	panel = plug("event6", "synaptics_dsx");
	g_assert_cmpint(touches(), ==, 0);
	g_assert_nonnull(ts_mtdev);
	finger(&panel, 1, 7);
	g_assert_cmpint(touches(), >, 0);

	unplug(&panel);
	g_assert_cmpint(touches(), ==, 0);
	g_assert_null(ts_mtdev);

	panel = plug("event6", "synaptics_dsx");
	g_assert_cmpint(touches(), ==, 0);
	finger(&panel, 0, 8);
	g_assert_cmpint(touches(), >, 0);
	finger(&panel, 0, -1);
	g_assert_cmpint(touches(), >, 0);
	close_module();

	unplug(&panel);
	teardown();
}
#endif

int main(int argc, char **argv)
{
	g_test_init(&argc, &argv, NULL);

	g_test_add_func("/touchpanel/hotplug/present-by-path", test_present_by_path);
	g_test_add_func("/touchpanel/hotplug/late-by-name", test_late_by_name);
	g_test_add_func("/touchpanel/hotplug/late-by-path", test_late_by_path);
	g_test_add_func("/touchpanel/hotplug/late-directory", test_late_directory);
	g_test_add_func("/touchpanel/hotplug/gone-and-back", test_gone_and_back);
	g_test_add_func("/touchpanel/hotplug/name-over-path", test_name_over_path);
	g_test_add_func("/touchpanel/hotplug/path-among-equal-names", test_path_among_equal_names);
	g_test_add_func("/touchpanel/hotplug/path-when-name-is-unknown", test_path_when_name_is_unknown);
	g_test_add_func("/touchpanel/hotplug/unusable-node", test_unusable_node);
	g_test_add_func("/touchpanel/hotplug/no-input-directory", test_no_input_directory);
#ifndef TP_TEST_NO_MTDEV
	g_test_add_func("/touchpanel/hotplug/multitouch", test_multitouch);
#endif

	return g_test_run();
}
