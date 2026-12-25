# Copyright (c) 2026 Herman van Hazendonk <github.com@herrie.org>
#
# SPDX-License-Identifier: Apache-2.0

webos_add_test(test_touchpanel_wake
		SOURCES test_touchpanel_wake.c
		LIBRARIES ${NYXLIB_LDFLAGS} ${GLIB2_LDFLAGS} ${PMLOG_LDFLAGS} -lrt -lpthread)

webos_add_test(test_touchpanel_hotplug
		SOURCES test_touchpanel_hotplug.c
		LIBRARIES ${NYXLIB_LDFLAGS} ${GLIB2_LDFLAGS} ${PMLOG_LDFLAGS} ${MTDEV_LDFLAGS} -lrt -lpthread -lm)
