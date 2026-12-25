// Copyright (c) 2026 Herman van Hazendonk <github.com@herrie.org>
// SPDX-License-Identifier: Apache-2.0

/* The OS info module.
 * Build and run: src/lifecycle_tests/run-host-tests.sh */

#include "lifecycle.h"

/* "uname -r" has an answer here; of the others, the device knows none. */
#define popen(command, mode) popen(strstr(command, "uname") ? "echo 6.1.0" : "true", mode)
#include "os_info.c"

static void test_open_close(void)
{
	lc_usage_t before;
	int n;

	lc_setup();
	before = lc_usage();

	for (n = 0; n < 3; n++) {
		nyx_device_t *device = NULL;
		const char *text = NULL;
		int twice;

		g_assert_cmpint(nyx_module_open(NULL, &device), ==, NYX_ERROR_NONE);
		g_assert_nonnull(device);

		for (twice = 0; twice < 2; twice++) {
			g_assert_cmpint(os_info_query(device, NYX_OS_INFO_CORE_OS_KERNEL_VERSION, &text), ==,
			                NYX_ERROR_NONE);
			g_assert_cmpstr(text, ==, "6.1.0");
			/* What failed once fails again, and is not made up. */
			g_assert_cmpint(os_info_query(device, NYX_OS_INFO_CORE_OS_RELEASE, &text), !=,
			                NYX_ERROR_NONE);
		}

		g_assert_cmpint(nyx_module_close(device), ==, NYX_ERROR_NONE);
		lc_expect_nothing_left(before);
	}

	lc_teardown();
}

int main(int argc, char **argv)
{
	lc_init(&argc, &argv);
	g_test_add_func("/lifecycle/os-info/open-close", test_open_close);
	return g_test_run();
}
