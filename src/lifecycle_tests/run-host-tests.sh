#!/bin/sh
# Build and run the lifecycle tests on the build host against a checkout of
# nyx-lib's public headers (NYX_LIB_INCLUDE, default ../nyx-lib/include/public).
#
# Each opens a module, uses it, closes it, also in the middle of something, and
# opens it again in the same process: what a daemon that is restarted never
# does, and one that reopens a device does. Run them with
# CFLAGS="-g -fsanitize=address,undefined" to have leaks reported as well.
#
# The keys and touchpanel modules have theirs in their own tests directory, and
# so has gps. TESTS selects some of them.
set -e
here=$(cd "$(dirname "$0")" && pwd)
top=$(cd "$here/../.." && pwd)
nyxinc=${NYX_LIB_INCLUDE:-$top/../nyx-lib/include/public}
build=${BUILD_DIR:-/tmp}
mkdir -p "$build/nyxgen/nyx/common" "$build/gen"
sed -e 's/@NYX_API_VERSION_MAJOR@/7/' -e 's/@NYX_API_VERSION_MINOR@/0/' \
    "$nyxinc/nyx/common/nyx_version.h.in" > "$build/nyxgen/nyx/common/nyx_version.h"
sed -e 's|@WEBOS_INSTALL_WEBOS_SYSCONFDIR@|/etc/palm|' \
    "$top/src/os_info/os_info.c.in" > "$build/gen/os_info.c"

status=0
for t in ${TESTS:-als battery charger device_info display haptics led_controller led_torch msm_mtp os_info system system_power}; do
    out=$build/test_lifecycle_$t
    # shellcheck disable=SC2046,SC2086  # pkg-config output and CFLAGS are flag lists
    ${CC:-cc} -std=gnu99 -Wall -Wextra -Wno-unused-parameter -Wno-unused-function \
        ${CFLAGS:-} \
        -I"$top/src/system/tests/stubs" -I"$build/nyxgen" -I"$build/gen" -I"$nyxinc" \
        -I"$top/include/internal" -I"$top/src/utils" \
        $(pkg-config --cflags gio-2.0 libudev libcrypto) \
        "$here/test_$t.c" $(pkg-config --libs gio-2.0 libudev libcrypto) \
        -ldl -lm -lpthread -o "$out"
    echo "== $t"
    ${RUNNER:-} "$out" "$@" || status=$?
done
exit $status
