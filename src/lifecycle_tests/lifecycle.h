// Copyright (c) 2026 Herman van Hazendonk <github.com@herrie.org>
// SPDX-License-Identifier: Apache-2.0

/*
 * What the lifecycle tests share. Each test includes this first and then the
 * module's own source, and drives it as nyx-lib does: open, use, close, and
 * open again in the same process.
 *
 * The module's file accesses under /sys, /dev, /etc and /run, and to a few
 * files elsewhere, are redirected
 * into a temporary directory (lc_root), so a test sets up the device it wants
 * there and the sources need no hooks for it.
 */
#ifndef LIFECYCLE_H
#define LIFECYCLE_H

#ifndef _GNU_SOURCE
#define _GNU_SOURCE
#endif

#include <ctype.h>
#include <errno.h>
#include <fcntl.h>
#include <poll.h>
#include <pthread.h>
#include <stdarg.h>
#include <stdbool.h>
#include <stdint.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <sys/ioctl.h>
#include <sys/stat.h>
#include <sys/types.h>
#include <time.h>
#include <unistd.h>
#include <glib.h>
#include <glib/gstdio.h>
#include <linux/input.h>

#include <nyx/nyx_module.h>
#include <nyx/module/nyx_utils.h>
#include <nyx/module/nyx_log.h>

static gchar *lc_root;

/* A path of the device, as the path of its stand-in. Good until the 8th call
 * after this one. */
static const char *lc_path(const char *path)
{
	static const char *const dirs[] = { "/sys/", "/dev/", "/etc/", "/run/",
	                                    "/proc/interrupts", "/var/lib/lxc/", "/usr/bin/umtprd" };
	static char buf[8][512];
	static int next;
	size_t i;

	if (!path || !lc_root || strcmp(path, "/dev/urandom") == 0)
		return path;

	for (i = 0; i < G_N_ELEMENTS(dirs); i++) {
		if (strncmp(path, dirs[i], strlen(dirs[i])) == 0) {
			next = (next + 1) % 8;
			g_assert_cmpint(snprintf(buf[next], sizeof(buf[next]), "%s%s", lc_root, path),
			                <, sizeof(buf[next]));
			return buf[next];
		}
	}

	return path;
}

static inline int lc_open(const char *path, int flags, ...)
{
	mode_t mode = 0;

	if (flags & O_CREAT) {
		va_list ap;

		va_start(ap, flags);
		mode = va_arg(ap, mode_t);
		va_end(ap);
	}

	return open(lc_path(path), flags, mode);
}

/* What nyx-lib provides to a module. */
PmLogContext getNyxContext(void);
PmLogContext getNyxContext(void) { return NULL; }

nyx_error_t nyx_module_register_method(nyx_instance_t instance, nyx_device_t *device,
                                       module_method_t method, const char *symbol)
{
	(void) instance;
	(void) device;
	(void) method;
	(void) symbol;
	return NYX_ERROR_NONE;
}

int32_t nyx_utils_read_value(char *path)
{
	gchar *text = NULL;
	int32_t value = -1;

	if (path && g_file_get_contents(lc_path(path), &text, NULL, NULL))
		value = (int32_t) strtol(text, NULL, 10);

	g_free(text);
	return value;
}

int32_t nyx_utils_read(char *path, char *buf, size_t size)
{
	int fd = open(lc_path(path), O_RDONLY | O_CLOEXEC);
	int32_t got = -1;

	if (fd >= 0) {
		got = (int32_t) read(fd, buf, size);
		close(fd);
	}

	return got;
}

void nyx_utils_write(char *path, char *buf, size_t size)
{
	int fd = open(lc_path(path), O_WRONLY | O_CLOEXEC);

	if (fd >= 0) {
		if (write(fd, buf, size) < 0)
			g_test_message("write to %s: %s", path, strerror(errno));

		close(fd);
	}
}

/* ------------------------------------------------------------- the device -- */

static inline void lc_file(const char *path, const char *text)
{
	const char *real = lc_path(path);
	gchar *dir = g_path_get_dirname(real);

	g_assert_cmpint(g_mkdir_with_parents(dir, 0755), ==, 0);
	g_assert_true(g_file_set_contents(real, text, -1, NULL));
	g_free(dir);
}

static inline void lc_expect_file(const char *path, const char *text)
{
	gchar *found = NULL;

	g_assert_true(g_file_get_contents(lc_path(path), &found, NULL, NULL));
	g_assert_cmpstr(g_strstrip(found), ==, text);
	g_free(found);
}

/* A character device: a FIFO, of which this returns the test's end. */
static inline int lc_node(const char *path)
{
	const char *real = lc_path(path);
	gchar *dir = g_path_get_dirname(real);
	int fd;

	g_assert_cmpint(g_mkdir_with_parents(dir, 0755), ==, 0);
	g_free(dir);
	g_assert_cmpint(mkfifo(real, 0600), ==, 0);
	fd = open(real, O_RDWR | O_NONBLOCK | O_CLOEXEC);
	g_assert_cmpint(fd, >=, 0);
	return fd;
}

static inline void lc_remove(const char *path)
{
	GDir *dir = g_file_test(path, G_FILE_TEST_IS_SYMLINK) ? NULL : g_dir_open(path, 0, NULL);

	if (dir) {
		const gchar *name;

		while ((name = g_dir_read_name(dir))) {
			gchar *child = g_build_filename(path, name, NULL);

			lc_remove(child);
			g_free(child);
		}

		g_dir_close(dir);
	}

	g_assert_cmpint(remove(path), ==, 0);
}

static inline void lc_setup(void)
{
	lc_root = g_dir_make_tmp("nyx-lifecycle-XXXXXX", NULL);
	g_assert_nonnull(lc_root);

	/* The logger opens its socket at the first message and keeps it. */
	nyx_error("LIFECYCLE", 0, "%s starts", lc_root);
}

static inline void lc_teardown(void)
{
	lc_remove(lc_root);
	g_free(lc_root);
	lc_root = NULL;
}

/* ----------------------------------------------------- what may be left -- */

typedef struct {
	int fds;
	int threads;
} lc_usage_t;

static inline int lc_entries(const char *path)
{
	GDir *dir = g_dir_open(path, 0, NULL);
	int count = 0;

	g_assert_nonnull(dir);

	while (g_dir_read_name(dir))
		count++;

	g_dir_close(dir);
	return count;
}

/* A thread that has been joined is still listed for a moment. */
static inline int lc_threads(void)
{
	int fewest = G_MAXINT;
	int n;

	for (n = 0; n < 10; n++) {
		fewest = MIN(fewest, lc_entries("/proc/self/task"));
		g_usleep(1000);
	}

	return fewest;
}

static inline lc_usage_t lc_usage(void)
{
	lc_usage_t usage;

	usage.fds = lc_entries("/proc/self/fd");
	usage.threads = lc_threads();
	return usage;
}

/* Run the main loop for a while, as the module's client would. */
static inline void lc_run(int ms)
{
	gint64 end = g_get_monotonic_time() + ms * 1000;

	do {
		while (g_main_context_iteration(NULL, FALSE))
			;
		g_usleep(1000);
	} while (g_get_monotonic_time() < end);
}

/*
 * After a close: no descriptor or thread left, and nothing in the main loop.
 * nyx-lib unloads the module, so a source left there would call code that is
 * gone.
 */
static inline void lc_expect_nothing_left(lc_usage_t before)
{
	lc_usage_t now = lc_usage();
	GMainContext *context = g_main_context_default();
	GPollFD polls[16];
	gint priority, timeout = -1, count;

	g_assert_cmpint(now.fds, ==, before.fds);
	g_assert_cmpint(now.threads, ==, before.threads);

	g_assert_true(g_main_context_acquire(context));
	g_main_context_prepare(context, &priority);
	count = g_main_context_query(context, G_MAXINT, &timeout, polls, G_N_ELEMENTS(polls));
	g_main_context_release(context);
	/* One is the context's own wakeup descriptor. */
	g_assert_cmpint(count, ==, 1);
	g_assert_cmpint(timeout, ==, -1);
}

/* So that what glib and TSan set up once is there before the first count. */
static inline void *lc_no_op(void *data) { return data; }

static inline void lc_init(int *argc, char ***argv)
{
	pthread_t thread;

	g_test_init(argc, argv, NULL);
	/* The modules log warnings for what a test leaves out on purpose. */
	g_log_set_always_fatal(G_LOG_LEVEL_ERROR | G_LOG_FLAG_FATAL);
	g_assert_cmpint(pthread_create(&thread, NULL, lc_no_op, NULL), ==, 0);
	pthread_join(thread, NULL);
	lc_run(1);
}

/* ------------------------------------- the module's calls, redirected -- */

#define open(...) lc_open(__VA_ARGS__)
#define fopen(p, m) fopen(lc_path(p), m)
#define access(p, m) access(lc_path(p), m)
#define mkdir(p, m) mkdir(lc_path(p), m)
#define chmod(p, m) chmod(lc_path(p), m)
#define g_dir_open(p, f, e) g_dir_open(lc_path(p), f, e)
#define g_file_test(p, t) g_file_test(lc_path(p), t)
#define g_file_get_contents(p, c, l, e) g_file_get_contents(lc_path(p), c, l, e)
#define g_key_file_load_from_file(k, p, f, e) g_key_file_load_from_file(k, lc_path(p), f, e)

#endif
