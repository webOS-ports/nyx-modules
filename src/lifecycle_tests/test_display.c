// Copyright (c) 2026 Herman van Hazendonk <github.com@herrie.org>
// SPDX-License-Identifier: Apache-2.0

/* The display module.
 * Build and run: src/lifecycle_tests/run-host-tests.sh */

#include "lifecycle.h"

#include <linux/fb.h>

static struct fb_var_screeninfo panel;

static int fake_fb_ioctl(int fd, unsigned long request, void *argument)
{
	(void) fd;
	g_assert_cmpuint(request, ==, FBIOGET_VSCREENINFO);
	memcpy(argument, &panel, sizeof(panel));
	return 0;
}

#define ioctl(fd, request, argument) fake_fb_ioctl(fd, request, argument)
#include "../display/display.c"

static void test_open_close(void)
{
	lc_usage_t before;
	int n;

	lc_setup();
	lc_file("/dev/fb0", "");
	before = lc_usage();
	panel.xres = 1080;
	panel.yres = 1920;
	panel.width = 68;
	panel.height = 121;

	for (n = 0; n < 3; n++) {
		nyx_device_t *device = NULL;

		g_assert_cmpint(nyx_module_open(NULL, &device), ==, NYX_ERROR_NONE);
		g_assert_cmpint(((nyx_display_device_t *) device)->display_metrics.horizontal_pixels, ==,
		                1080);
		g_assert_cmpint(nyx_module_close(device), ==, NYX_ERROR_NONE);
		lc_expect_nothing_left(before);
	}

	lc_teardown();
}

/* A framebuffer that does not know its size. nyx-lib does not close a device
 * whose open failed, so nothing may be handed out or kept. */
static void test_failed_open(void)
{
	nyx_device_t *device = NULL;
	lc_usage_t before;

	lc_setup();
	before = lc_usage();
	g_assert_cmpint(nyx_module_open(NULL, &device), !=, NYX_ERROR_NONE);
	g_assert_null(device);

	lc_file("/dev/fb0", "");
	memset(&panel, 0, sizeof(panel));
	g_assert_cmpint(nyx_module_open(NULL, &device), !=, NYX_ERROR_NONE);
	g_assert_null(device);
	lc_expect_nothing_left(before);
	lc_teardown();
}

int main(int argc, char **argv)
{
	lc_init(&argc, &argv);
	g_test_add_func("/lifecycle/display/open-close", test_open_close);
	g_test_add_func("/lifecycle/display/failed-open", test_failed_open);
	return g_test_run();
}
