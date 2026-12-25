# Copyright (c) 2026 Herman van Hazendonk <github.com@herrie.org>
#
# Licensed under the Apache License, Version 2.0 (the "License");
# you may not use this file except in compliance with the License.
# You may obtain a copy of the License at
#
# http://www.apache.org/licenses/LICENSE-2.0
#
# Unless required by applicable law or agreed to in writing, software
# distributed under the License is distributed on an "AS IS" BASIS,
# WITHOUT WARRANTIES OR CONDITIONS OF ANY KIND, either express or implied.
# See the License for the specific language governing permissions and
# limitations under the License.
#
# SPDX-License-Identifier: Apache-2.0

# webos_add_test() makes no target unless tests are built.
function(add_lifecycle_test name)
	webos_add_test(test_lifecycle_${name}
			SOURCES test_${name}.c
			LIBRARIES ${NYXLIB_LDFLAGS} ${GLIB2_LDFLAGS} ${GIO_LDFLAGS} ${PMLOG_LDFLAGS} ${ARGN} -ldl -lrt -lpthread -lm)
endfunction()

include_directories(${CMAKE_SOURCE_DIR}/src/utils)

if(NYXMOD_OW_ALS)
	add_lifecycle_test(als)
endif()

if(NYXMOD_OW_BATTERY)
	add_lifecycle_test(battery ${UDEV_LDFLAGS})
endif()

if(NYXMOD_OW_CHARGER)
	add_lifecycle_test(charger ${UDEV_LDFLAGS})
endif()

if(NYXMOD_OW_DEVICEINFO)
	add_lifecycle_test(device_info ${LIBCRYPTO_LDFLAGS})
endif()

if(NYXMOD_OW_DISPLAY)
	add_lifecycle_test(display)
endif()

if(NYXMOD_OW_HAPTICS)
	add_lifecycle_test(haptics ${UDEV_LDFLAGS})
endif()

if(NYXMOD_OW_LED)
	add_lifecycle_test(led_controller ${UDEV_LDFLAGS})
endif()

if(NYXMOD_OW_LEDTORCH)
	add_lifecycle_test(led_torch ${UDEV_LDFLAGS})
endif()

if(NYXMOD_OW_MSMMTP)
	add_lifecycle_test(msm_mtp ${UDEV_LDFLAGS})
endif()

if(NYXMOD_OW_OSINFO)
	# Its source is made by configuring os_info.
	include_directories(${WEBOS_BINARY_CONFIGURED_DIR}/src/os_info)
	add_lifecycle_test(os_info)
endif()

if(NYXMOD_OW_SYSTEM)
	add_lifecycle_test(system)
	add_lifecycle_test(system_power)
endif()
