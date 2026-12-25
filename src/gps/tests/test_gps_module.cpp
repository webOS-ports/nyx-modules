// Copyright (c) 2026 Herman van Hazendonk <github.com@herrie.org>
// SPDX-License-Identifier: Apache-2.0

/*
 * Host-side lifecycle test for the GPS module as a whole, from gps.c down to
 * the NMEA parser library, with a pseudo-terminal for the modem's NMEA port:
 * open, start, take fixes, close without stopping, and open again.
 *
 * Build and run: src/gps/tests/run-host-tests.sh
 */

#include <fcntl.h>
#include <glib.h>
#include <glib/gstdio.h>
#include <stdlib.h>
#include <string.h>
#include <unistd.h>

#include <atomic>

/* Not all of its headers say that they are C. */
extern "C" {
#include <nyx/nyx_module.h>
#include <nyx/module/nyx_log.h>

PmLogContext getNyxContext(void) { return NULL; }

nyx_error_t nyx_module_open(nyx_instance_t instance, nyx_device_t **device);
nyx_error_t nyx_module_close(nyx_device_t *device);
nyx_error_t init(nyx_device_handle_t handle, nyx_gps_callbacks_t *gps_cbs,
                 nyx_gps_xtra_callbacks_t *xtra_cbs, nyx_agps_callbacks_t *agps_cbs,
                 nyx_gps_ni_callbacks_t *gps_ni_cbs, nyx_agps_ril_callbacks_t *agps_ril_cbs,
                 nyx_gps_geofence_callbacks_t *geofence_cbs);
nyx_error_t start(nyx_device_handle_t handle);
nyx_error_t stop(nyx_device_handle_t handle);

nyx_error_t nyx_module_register_method(nyx_instance_t, nyx_device_t *, module_method_t,
                                       const char *) { return NYX_ERROR_NONE; }
nyx_error_t nyx_module_set_name(nyx_instance_t, nyx_device_t *, const char *)
{ return NYX_ERROR_NONE; }
nyx_error_t nyx_module_set_description(nyx_instance_t, nyx_device_t *, const char *)
{ return NYX_ERROR_NONE; }
}

/* The client's: freed once it has closed the device. */
struct Client {
    nyx_gps_callbacks_t callbacks;
    std::atomic<int> sentences;
    std::atomic<int> locations;
};

static void on_nmea(int64_t, const char *, int, void *user)
{
    static_cast<Client *>(user)->sentences++;
}

static void on_location(nyx_gps_location_t *location, void *user)
{
    g_assert_nonnull(location);
    static_cast<Client *>(user)->locations++;
}

static Client *new_client()
{
    Client *client = new Client();

    memset(&client->callbacks, 0, sizeof(client->callbacks));
    client->callbacks.nmea_cb = on_nmea;
    client->callbacks.location_cb = on_location;
    client->callbacks.user_data = client;
    client->sentences = 0;
    client->locations = 0;
    return client;
}

static int port;

static void fix()
{
    static const char gga[] =
        "$GPGGA,123519,4807.038,N,01131.000,E,1,08,0.9,545.4,M,46.9,M,,*47\r\n";

    g_assert_cmpint(write(port, gga, sizeof(gga) - 1), ==, sizeof(gga) - 1);
}

static void run(int ms)
{
    const gint64 end = g_get_monotonic_time() + ms * 1000;

    do {
        while (g_main_context_iteration(NULL, FALSE))
            ;
        g_usleep(1000);
    } while (g_get_monotonic_time() < end);
}

/* Parsing starts on a thread; until then sentences are dropped. */
static bool take_fix(const Client *client)
{
    for (int n = 0; n < 100; n++) {
        fix();
        run(20);

        if (client->locations > 0 && client->sentences > 0)
            return true;
    }

    return false;
}

static int entries(const char *path)
{
    GDir *dir = g_dir_open(path, 0, NULL);
    int count = 0;

    g_assert_nonnull(dir);

    while (g_dir_read_name(dir))
        count++;

    g_dir_close(dir);
    return count;
}

static void session(bool stop_first)
{
    nyx_device_t *device = NULL;
    Client *client = new_client();

    g_assert_cmpint(nyx_module_open(NULL, &device), ==, NYX_ERROR_NONE);
    g_assert_nonnull(device);
    g_assert_cmpint(init(device, &client->callbacks, NULL, NULL, NULL, NULL, NULL), ==,
                    NYX_ERROR_NONE);
    g_assert_cmpint(start(device), ==, NYX_ERROR_NONE);
    g_assert_true(take_fix(client));

    if (stop_first)
        g_assert_cmpint(stop(device), ==, NYX_ERROR_NONE);

    /* Sentences on their way while it closes, and after. */
    fix();
    g_assert_cmpint(nyx_module_close(device), ==, NYX_ERROR_NONE);
    delete client;
    fix();
    run(50);
}

static void sessions(bool stop_first)
{
    /* The parser's singletons and their thread stay until it is unloaded. */
    session(true);

    const int fds = entries("/proc/self/fd");
    const int threads = entries("/proc/self/task");

    for (int n = 0; n < 3; n++) {
        session(stop_first);
        g_assert_cmpint(entries("/proc/self/fd"), ==, fds);
        g_assert_cmpint(entries("/proc/self/task"), ==, threads);
    }
}

static void test_stop_and_close() { sessions(true); }
static void test_close_without_stop() { sessions(false); }

/* Opened and closed by a client that never got to init(). */
static void test_never_started()
{
    nyx_device_t *device = NULL;

    g_assert_cmpint(nyx_module_open(NULL, &device), ==, NYX_ERROR_NONE);
    g_assert_cmpint(nyx_module_close(device), ==, NYX_ERROR_NONE);
}

int main(int argc, char **argv)
{
    g_test_init(&argc, &argv, NULL);

    port = posix_openpt(O_RDWR | O_NOCTTY | O_CLOEXEC);
    g_assert_cmpint(port, >=, 0);
    g_assert_cmpint(grantpt(port), ==, 0);
    g_assert_cmpint(unlockpt(port), ==, 0);
    gchar *conf = g_strdup_printf("[GPSDEVICE]\nPORT=%s\n", ptsname(port));
    g_assert_true(g_file_set_contents(GPS_CONFIG_FILE_PATH, conf, -1, NULL));
    g_free(conf);

    g_test_add_func("/gps/module/never-started", test_never_started);
    g_test_add_func("/gps/module/stop-and-close", test_stop_and_close);
    g_test_add_func("/gps/module/close-without-stop", test_close_without_stop);

    const int result = g_test_run();
    g_unlink(GPS_CONFIG_FILE_PATH);
    close(port);
    return result;
}
