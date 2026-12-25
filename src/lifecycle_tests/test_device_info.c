// Copyright (c) 2026 Herman van Hazendonk <github.com@herrie.org>
// SPDX-License-Identifier: Apache-2.0

/* The device info module.
 * Build and run: src/lifecycle_tests/run-host-tests.sh */

#include "lifecycle.h"

/* The commands it runs belong to the device; here they print nothing. */
#define popen(command, mode) popen("true", mode)
#undef WEBOS_INSTALL_EXECSTATEDIR
#define WEBOS_INSTALL_EXECSTATEDIR "/run"
#include "../device_info/device_info_generic.c"
#include "../device_info/wifi_hwaddr.c"

static void test_open_close(void)
{
	char nduid[64] = "";
	lc_usage_t before;
	int n;

	lc_setup();
	lc_file("/etc/buildinfo", "# build\nMACHINE = pioneer\n");
	lc_file("/etc/machine-id", "0123456789abcdef\n");
	lc_file("/run/keep", "");
	before = lc_usage();

	for (n = 0; n < 3; n++) {
		nyx_device_t *device = NULL;
		const char *text = NULL;
		int type, twice;

		g_assert_cmpint(nyx_module_open(NULL, &device), ==, NYX_ERROR_NONE);
		g_assert_nonnull(device);
		g_assert_cmpint(device_info_query(device, NYX_DEVICE_INFO_DEVICE_NAME, &text), ==,
		                NYX_ERROR_NONE);
		g_assert_cmpstr(text, ==, "pioneer");

		/* Made up the first time, and the same one from then on. */
		g_assert_cmpint(device_info_query(device, NYX_DEVICE_INFO_NDUID, &text), ==,
		                NYX_ERROR_NONE);
		g_assert_cmpint(strlen(text), ==, 40);

		if (n > 0)
			g_assert_cmpstr(text, ==, nduid);

		g_strlcpy(nduid, text, sizeof(nduid));

		for (twice = 0; twice < 2; twice++) {
			g_assert_cmpint(device_info_query(device, NYX_DEVICE_INFO_DEVICE_ID, &text), ==,
			                NYX_ERROR_NONE);
			g_assert_cmpstr(text, ==, "0123456789abcdef");

			for (type = 0; type < 32; type++) {
				(void) device_info_query(device, (nyx_device_info_type_t) type, &text);
				g_assert_nonnull(text);
			}
		}

		g_assert_cmpint(nyx_module_close(device), ==, NYX_ERROR_NONE);
		lc_expect_nothing_left(before);
	}

	lc_teardown();
}

int main(int argc, char **argv)
{
	lc_init(&argc, &argv);
	g_test_add_func("/lifecycle/device-info/open-close", test_open_close);
	return g_test_run();
}
