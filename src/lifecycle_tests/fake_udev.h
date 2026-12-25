// Copyright (c) 2026 Herman van Hazendonk <github.com@herrie.org>
// SPDX-License-Identifier: Apache-2.0

/*
 * A udev monitor a test can feed: fake_udev_event() makes the module's monitor
 * report a device. Counts what is open, so a monitor that is leaked shows, and
 * is really freed, so that one released twice does too.
 */
#ifndef FAKE_UDEV_H
#define FAKE_UDEV_H

#include <libudev.h>

struct udev { int refs; };
struct udev_monitor { int fd; };
struct udev_device { int unused; };

static int fake_udev_open;
static int fake_udev_write_fd = -1;

static struct udev *fake_udev_new(void)
{
	struct udev *u = g_new0(struct udev, 1);

	u->refs = 1;
	fake_udev_open++;
	return u;
}

static struct udev *fake_udev_unref(struct udev *u)
{
	g_assert_cmpint(--u->refs, ==, 0);
	g_free(u);
	fake_udev_open--;
	return NULL;
}

static struct udev_monitor *fake_monitor_new(struct udev *u, const char *name)
{
	struct udev_monitor *m = g_new0(struct udev_monitor, 1);
	int fds[2];

	(void) name;
	g_assert_cmpint(u->refs, ==, 1);
	g_assert_cmpint(pipe2(fds, O_CLOEXEC | O_NONBLOCK), ==, 0);
	m->fd = fds[0];
	g_assert_cmpint(fake_udev_write_fd, ==, -1);
	fake_udev_write_fd = fds[1];
	fake_udev_open++;
	return m;
}

static struct udev_monitor *fake_monitor_unref(struct udev_monitor *m)
{
	/* The monitor owns its descriptor: nobody else may have closed it. */
	g_assert_cmpint(close(m->fd), ==, 0);
	close(fake_udev_write_fd);
	fake_udev_write_fd = -1;
	g_free(m);
	fake_udev_open--;
	return NULL;
}

static int fake_monitor_ok(struct udev_monitor *m)
{
	return m ? 0 : -1;
}

static struct udev_device *fake_monitor_receive(struct udev_monitor *m)
{
	char byte;

	return read(m->fd, &byte, 1) == 1 ? g_new0(struct udev_device, 1) : NULL;
}

static struct udev_device *fake_device_unref(struct udev_device *d)
{
	g_free(d);
	return NULL;
}

static inline void fake_udev_event(void)
{
	g_assert_cmpint(write(fake_udev_write_fd, "e", 1), ==, 1);
}

#define udev_new() fake_udev_new()
#define udev_unref(u) fake_udev_unref(u)
#define udev_monitor_new_from_netlink(u, n) fake_monitor_new(u, n)
#define udev_monitor_unref(m) fake_monitor_unref(m)
#define udev_monitor_filter_add_match_subsystem_devtype(m, s, t) fake_monitor_ok(m)
#define udev_monitor_enable_receiving(m) fake_monitor_ok(m)
#define udev_monitor_get_fd(m) ((m)->fd)
#define udev_monitor_receive_device(m) fake_monitor_receive(m)
#define udev_device_unref(d) fake_device_unref(d)
#define udev_device_get_action(d) ((void) (d), "change")
#define udev_device_get_sysname(d) ((void) (d), "supply")

#endif
