// Copyright (c) 2026 Herman van Hazendonk <github.com@herrie.org>
// SPDX-License-Identifier: Apache-2.0

/* The vibrator module, on a force feedback device.
 * Build and run: src/lifecycle_tests/run-host-tests.sh */

#include "lifecycle.h"

static bool can_rumble;
static int effects;

static int fake_ff_ioctl(int fd, unsigned long request, void *argument)
{
	(void) fd;

	if (request == EVIOCSFF) {
		((struct ff_effect *) argument)->id = 1;
		effects++;
		return 0;
	}

	if (request == EVIOCRMFF) {
		effects--;
		return 0;
	}

	if (_IOC_NR(request) == _IOC_NR(EVIOCGBIT(EV_FF, 0))) {
		unsigned char *bits = argument;

		memset(bits, 0, _IOC_SIZE(request));

		if (can_rumble)
			bits[FF_RUMBLE / 8] |= 1 << (FF_RUMBLE % 8);

		bits[FF_PERIODIC / 8] |= 1 << (FF_PERIODIC % 8);
		bits[FF_SINE / 8] |= 1 << (FF_SINE % 8);
		return 0;
	}

	return -1;
}

#define ioctl(fd, request, argument) \
	fake_ff_ioctl(fd, request, (void *) (uintptr_t) (argument))
#include "../haptics_timedoutput/haptics.c"

/* The last thing the motor was told: 1 to play, 0 to stop, -1 nothing. */
static int last_played(int node)
{
	struct input_event event;
	int value = -1;

	while (read(node, &event, sizeof(event)) == sizeof(event))
		value = event.value > 0;

	return value;
}

static void vibrates(void)
{
	lc_usage_t before;
	int node, n;

	lc_setup();
	lc_file("/etc/nyx.conf", "[module.haptics]\nff_device=/dev/input/event7\n");
	node = lc_node("/dev/input/event7");
	effects = 0;
	before = lc_usage();

	for (n = 0; n < 4; n++) {
		nyx_haptics_configuration_t tap, ring;
		nyx_device_t *device = NULL;

		memset(&tap, 0, sizeof(tap));
		tap.type = NYX_HAPTICS_EFFECT_TAPDOWN;
		memset(&ring, 0, sizeof(ring));
		ring.type = NYX_HAPTICS_EFFECT_RINGTONE;

		g_assert_cmpint(nyx_module_open(NULL, &device), ==, NYX_ERROR_NONE);
		g_assert_cmpint(haptics_vibrate(device, tap), ==, NYX_ERROR_NONE);
		g_assert_cmpint(last_played(node), ==, 1);
		lc_run(80);

		/* Closed while it rings, in a pulse and at once. */
		g_assert_cmpint(haptics_vibrate(device, ring), ==, NYX_ERROR_NONE);
		lc_run(n % 2 ? 50 : 0);
		g_assert_cmpint(nyx_module_close(device), ==, NYX_ERROR_NONE);
		g_assert_cmpint(last_played(node), ==, 0);
		g_assert_cmpint(effects, ==, 0);
		lc_expect_nothing_left(before);
	}

	close(node);
	lc_teardown();
}

static void test_rumble(void)
{
	can_rumble = true;
	vibrates();
}

static void test_periodic(void)
{
	can_rumble = false;
	vibrates();
}

static void test_no_vibrator(void)
{
	nyx_device_t *device = NULL;
	lc_usage_t before;

	lc_setup();
	before = lc_usage();
	g_assert_cmpint(nyx_module_open(NULL, &device), !=, NYX_ERROR_NONE);
	g_assert_null(device);
	lc_expect_nothing_left(before);
	lc_teardown();
}

int main(int argc, char **argv)
{
	lc_init(&argc, &argv);
	g_test_add_func("/lifecycle/haptics/rumble", test_rumble);
	g_test_add_func("/lifecycle/haptics/periodic", test_periodic);
	g_test_add_func("/lifecycle/haptics/no-vibrator", test_no_vibrator);
	return g_test_run();
}
