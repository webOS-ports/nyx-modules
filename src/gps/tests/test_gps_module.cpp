// Copyright (c) 2026 Herman van Hazendonk <github.com@herrie.org>
// SPDX-License-Identifier: Apache-2.0

/*
 * Host-side lifecycle test for the GPS module as a whole, from gps.c down to
 * the NMEA parser library, with a pseudo-terminal for the modem's NMEA port:
 * open, start, take fixes, close without stopping, and open again; and what
 * gps.c itself does with what the parser and the client hand it.
 *
 * Build and run: src/gps/tests/run-host-tests.sh
 */

#include <dlfcn.h>
#include <fcntl.h>
#include <glib.h>
#include <glib/gstdio.h>
#include <stdlib.h>
#include <string.h>
#include <unistd.h>

#include <atomic>
#include <vector>

#include "../parser_interface.h"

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
nyx_error_t cleanup(nyx_device_handle_t handle);
nyx_error_t enable_mock(nyx_device_handle_t handle, int32_t enable);
nyx_error_t set_mock_latency(nyx_device_handle_t handle, int32_t latency);
nyx_error_t providers_query(nyx_device_handle_t handle, nyx_gps_providers_query_t query,
                            const char **dest);

/* What the module gives the parser to call. */
extern GpsCallbacks sGpsCallbacks;

static std::vector<const char *> methods;
static size_t methods_accepted = G_MAXSIZE;

nyx_error_t nyx_module_register_method(nyx_instance_t, nyx_device_t *, module_method_t,
                                       const char *name)
{
    if (methods.size() >= methods_accepted)
        return NYX_ERROR_OUT_OF_MEMORY;

    methods.push_back(name);
    return NYX_ERROR_NONE;
}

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
    std::atomic<int> sv_reports;
    std::atomic<int> satellites;
    std::atomic<int> first_prn;
    std::atomic<int> first_snr;
    std::atomic<int> begun;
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

static void on_satellites(nyx_gps_sv_status_t *status, void *user)
{
    Client *client = static_cast<Client *>(user);

    client->satellites = status->num_svs;
    client->first_prn = status->sv_list[0].prn;
    client->first_snr = static_cast<int>(status->sv_list[0].snr);
    client->sv_reports++;
}

static void on_status(nyx_gps_status_t *status, void *user)
{
    if (status->status == NYX_GPS_STATUS_SESSION_BEGIN)
        static_cast<Client *>(user)->begun++;
}

static Client *new_client()
{
    Client *client = new Client();

    memset(&client->callbacks, 0, sizeof(client->callbacks));
    client->callbacks.nmea_cb = on_nmea;
    client->callbacks.location_cb = on_location;
    client->callbacks.sv_status_cb = on_satellites;
    client->callbacks.status_cb = on_status;
    client->callbacks.user_data = client;
    client->begun = 0;
    client->sentences = 0;
    client->locations = 0;
    client->sv_reports = 0;
    client->satellites = -1;
    client->first_prn = 0;
    client->first_snr = 0;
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

/* ---------------------------------------------------------- satellites -- */

static void send(const char *body)
{
    unsigned sum = 0;

    for (const char *c = body; *c; c++)
        sum ^= static_cast<unsigned char>(*c);

    gchar *text = g_strdup_printf("$%s*%02X\r\n", body, sum);
    const ssize_t size = static_cast<ssize_t>(strlen(text));

    g_assert_cmpint(write(port, text, size), ==, size);
    g_free(text);
}

static void expect_satellites(const Client *client, const char *body, int count)
{
    const int before = client->sv_reports;

    send(body);

    for (int n = 0; n < 200 && client->sv_reports == before; n++)
        run(10);

    g_assert_cmpint(client->sv_reports, ==, before + 1);
    g_assert_cmpint(client->satellites, ==, count);
}

/* The receiver says how many there are; the list has room for 32. */
static void test_satellites()
{
    nyx_device_t *device = NULL;
    Client *client = new_client();

    g_assert_cmpint(nyx_module_open(NULL, &device), ==, NYX_ERROR_NONE);
    g_assert_cmpint(init(device, &client->callbacks, NULL, NULL, NULL, NULL, NULL), ==,
                    NYX_ERROR_NONE);
    g_assert_cmpint(start(device), ==, NYX_ERROR_NONE);
    g_assert_true(take_fix(client));

    expect_satellites(client, "GPGSV,1,1,02,07,79,048,42,02,51,062,43", 2);
    g_assert_cmpint(client->first_prn, ==, 7);
    g_assert_cmpint(client->first_snr, ==, 42);
    expect_satellites(client, "GPGSV,1,1,32,07,79,048,42", 32);
    expect_satellites(client, "GPGSV,1,1,33,07,79,048,42", 32);
    expect_satellites(client, "GPGSV,1,1,99999,07,79,048,42", 32);
    expect_satellites(client, "GPGSV,1,1,-3,07,79,048,42", 0);

    g_assert_cmpint(nyx_module_close(device), ==, NYX_ERROR_NONE);
    delete client;
}

/* -------------------------------------------------------- gps.c itself -- */

struct Relayed {
    uint32_t capabilities;
    int acquired;
    int released;
    int utc_requests;
    int nmea;
    gchar *sentence;
};

static void on_capabilities(uint32_t capabilities, void *user)
{ static_cast<Relayed *>(user)->capabilities = capabilities; }
static void on_acquire(void *user) { static_cast<Relayed *>(user)->acquired++; }
static void on_release(void *user) { static_cast<Relayed *>(user)->released++; }
static void on_utc_request(void *user) { static_cast<Relayed *>(user)->utc_requests++; }

static void on_sentence(int64_t, const char *nmea, int length, void *user)
{
    Relayed *relayed = static_cast<Relayed *>(user);

    g_assert_cmpint(strlen(nmea), ==, length);
    g_free(relayed->sentence);
    relayed->sentence = g_strdup(nmea);
    relayed->nmea++;
}

static void on_thread(void *data) { static_cast<std::atomic<int> *>(data)->store(1); }

static void call_all()
{
    GpsLocation location;
    GpsStatus status;
    GpsSvStatus satellites;

    memset(&location, 0, sizeof(location));
    memset(&status, 0, sizeof(status));
    memset(&satellites, 0, sizeof(satellites));
    sGpsCallbacks.location_cb(&location);
    sGpsCallbacks.status_cb(&status);
    sGpsCallbacks.sv_status_cb(&satellites);
    sGpsCallbacks.nmea_cb(1, "$GPGGA", 6);
    sGpsCallbacks.set_capabilities_cb(5);
    sGpsCallbacks.acquire_wakelock_cb();
    sGpsCallbacks.release_wakelock_cb();
    sGpsCallbacks.request_utc_time_cb();
}

static void test_relays()
{
    nyx_device_t *device = NULL;
    nyx_gps_callbacks_t callbacks;
    Relayed relayed = {};
    std::atomic<int> ran(0);

    /* To a client that is not there, and to one that wants none of it. */
    call_all();
    memset(&callbacks, 0, sizeof(callbacks));
    callbacks.user_data = &relayed;
    g_assert_cmpint(nyx_module_open(NULL, &device), ==, NYX_ERROR_NONE);
    g_assert_cmpint(init(device, &callbacks, NULL, NULL, NULL, NULL, NULL), ==, NYX_ERROR_NONE);
    call_all();

    callbacks.set_capabilities_cb = on_capabilities;
    callbacks.acquire_wakelock_cb = on_acquire;
    callbacks.release_wakelock_cb = on_release;
    callbacks.request_utc_time_cb = on_utc_request;
    callbacks.nmea_cb = on_sentence;
    call_all();
    g_assert_cmpint(relayed.capabilities, ==, 5);
    g_assert_cmpint(relayed.acquired, ==, 1);
    g_assert_cmpint(relayed.released, ==, 1);
    g_assert_cmpint(relayed.utc_requests, ==, 1);

    /* Sentences of any length after one another, out of a buffer it keeps. */
    sGpsCallbacks.nmea_cb(1, "$GPGGA,123519,4807.038", 22);
    g_assert_cmpstr(relayed.sentence, ==, "$GPGGA,123519,4807.038");
    sGpsCallbacks.nmea_cb(1, "$GP", 3);
    g_assert_cmpstr(relayed.sentence, ==, "$GP");
    sGpsCallbacks.nmea_cb(1, "$GPGSV,1,1,02", 13);
    g_assert_cmpstr(relayed.sentence, ==, "$GPGSV,1,1,02");
    g_assert_cmpint(relayed.nmea, ==, 4);
    sGpsCallbacks.nmea_cb(1, NULL, 3);
    sGpsCallbacks.nmea_cb(1, "$GP", -1);
    g_assert_cmpint(relayed.nmea, ==, 4);

    pthread_join(sGpsCallbacks.create_thread_cb("test", on_thread, &ran), NULL);
    g_assert_cmpint(ran, ==, 1);

    g_assert_cmpint(cleanup(device), ==, NYX_ERROR_NONE);
    g_assert_cmpint(nyx_module_close(device), ==, NYX_ERROR_NONE);
    g_free(relayed.sentence);
}

static void expect_provider(nyx_device_t *device, const char *name, const char *status)
{
    const char *found = NULL;

    g_assert_cmpint(providers_query(device, NYX_GPS_PROVIDER_NAME, &found), ==, NYX_ERROR_NONE);
    g_assert_cmpstr(found, ==, name);
    g_assert_cmpint(providers_query(device, NYX_GPS_PROVIDER_STATUS, &found), ==,
                    NYX_ERROR_NONE);
    g_assert_cmpstr(found, ==, status);
    g_assert_cmpint(providers_query(device, static_cast<nyx_gps_providers_query_t>(9), &found),
                    ==, NYX_ERROR_NONE);
    g_assert_cmpstr(found, ==, "");
}

static void test_mock_settings()
{
    nyx_device_t *device = NULL;
    GKeyFile *conf = g_key_file_new();

    g_assert_cmpint(nyx_module_open(NULL, &device), ==, NYX_ERROR_NONE);
    expect_provider(device, "NA", "NA");
    g_assert_cmpint(enable_mock(device, 1), ==, NYX_ERROR_NONE);
    expect_provider(device, "Mock", "Enabled");
    /* Each keeps what the other set. */
    g_assert_cmpint(set_mock_latency(device, 6), ==, NYX_ERROR_NONE);
    g_assert_cmpint(enable_mock(device, 0), ==, NYX_ERROR_NONE);
    expect_provider(device, "NA", "NA");
    g_assert_true(g_key_file_load_from_file(conf, GPS_MOCK_CONF_PATH, G_KEY_FILE_NONE, NULL));
    g_assert_cmpint(g_key_file_get_integer(conf, "GPSMOCK", "LATENCY", NULL), ==, 6);
    g_assert_false(g_key_file_get_boolean(conf, "GPSMOCK", "MOCK", NULL));
    g_key_file_free(conf);
    g_unlink(GPS_MOCK_CONF_PATH);
    g_assert_cmpint(nyx_module_close(device), ==, NYX_ERROR_NONE);
}

/* ----------------------------------------------- playing back a file -- */

#define RECORDING GPS_MOCK_NMEA_DIR "/gps.nmea"

static const char gga_line[] =
    "$GPGGA,123519,4807.038,N,01131.000,E,1,08,0.9,545.4,M,46.9,M,,*47\r\n";

static void append(const char *path, const char *text)
{
    FILE *file = fopen(path, "a");

    g_assert_nonnull(file);
    g_assert_cmpint(fputs(text, file), >=, 0);
    g_assert_cmpint(fclose(file), ==, 0);
}

static void record(int lines)
{
    GString *text = g_string_new(NULL);

    for (int n = 0; n < lines; n++)
        g_string_append(text, gga_line);

    /* Not g_file_set_contents(), which puts another file in its place. */
    FILE *file = fopen(RECORDING, "w");
    g_assert_nonnull(file);
    g_assert_cmpint(fwrite(text->str, 1, text->len, file), ==, text->len);
    g_assert_cmpint(fclose(file), ==, 0);
    g_string_free(text, TRUE);
}

/* How many directories are watched. */
static int watches()
{
    GDir *dir = g_dir_open("/proc/self/fd", 0, NULL);
    const char *name;
    int count = 0;

    g_assert_nonnull(dir);

    while ((name = g_dir_read_name(dir))) {
        gchar *path = g_build_filename("/proc/self/fd", name, NULL);
        gchar *target = g_file_read_link(path, NULL);

        count += g_strcmp0(target, "anon_inode:inotify") == 0;
        g_free(target);
        g_free(path);
    }

    g_dir_close(dir);
    return count;
}

static void expect_sentences(const Client *client, int count)
{
    for (int n = 0; n < 300 && client->sentences < count; n++)
        run(10);

    /* And no more than that. */
    run(50);
    g_assert_cmpint(client->sentences, ==, count);
}

static nyx_device_t *open_mock(Client *client, int latency)
{
    nyx_device_t *device = NULL;

    g_assert_cmpint(nyx_module_open(NULL, &device), ==, NYX_ERROR_NONE);
    g_assert_cmpint(enable_mock(device, 1), ==, NYX_ERROR_NONE);
    g_assert_cmpint(set_mock_latency(device, latency), ==, NYX_ERROR_NONE);
    g_assert_cmpint(init(device, &client->callbacks, NULL, NULL, NULL, NULL, NULL), ==,
                    NYX_ERROR_NONE);
    return device;
}

static void test_playback()
{
    Client *client = new_client();
    nyx_device_t *device = open_mock(client, 1);

    /* More than is read at a time, with sentences across the parts. */
    record(40);
    g_assert_cmpint(start(device), ==, NYX_ERROR_NONE);
    expect_sentences(client, 40);
    g_assert_cmpint(client->locations, ==, 40);

    /* What is added later is played too, each time, and once. */
    append(RECORDING, gga_line);
    expect_sentences(client, 41);
    append(RECORDING, "$GPGSV,1,1,02,07,79,048,42,02,51,062,43*7D\r\n"
                      "$GPGSA,A,3,04,05,,09,12,,,24,,,,,2.5,1.3,2.1*39\r\n"
                      "$GPRMC,123519,A,4807.038,N,01131.000,E,022.4,084.4,230394,003.1,W*6A\r\n");
    expect_sentences(client, 44);
    g_assert_cmpint(client->satellites, ==, 2);
    g_assert_cmpint(client->locations, ==, 42);

    const int begun = client->begun;
    append(GPS_MOCK_NMEA_DIR "/other", gga_line);
    append(GPS_MOCK_NMEA_DIR "/gps.nmea.old", gga_line);
    expect_sentences(client, 44);
    g_assert_cmpint(client->begun, ==, begun);
    g_assert_cmpint(watches(), ==, 1);

    /* Recorded anew: from its start. */
    record(3);
    expect_sentences(client, 47);

    /* Once stopped, not any more; and when started again, from the start. */
    g_assert_cmpint(stop(device), ==, NYX_ERROR_NONE);
    g_assert_cmpint(watches(), ==, 0);
    append(RECORDING, gga_line);
    expect_sentences(client, 47);
    g_assert_cmpint(start(device), ==, NYX_ERROR_NONE);
    expect_sentences(client, 51);

    /* Turned off, and the file gone. */
    g_assert_cmpint(enable_mock(device, 0), ==, NYX_ERROR_NONE);
    append(RECORDING, gga_line);
    expect_sentences(client, 51);
    g_assert_cmpint(enable_mock(device, 1), ==, NYX_ERROR_NONE);
    g_assert_cmpint(stop(device), ==, NYX_ERROR_NONE);
    g_unlink(RECORDING);
    start(device);
    expect_sentences(client, 51);

    g_assert_cmpint(nyx_module_close(device), ==, NYX_ERROR_NONE);
    delete client;
    g_unlink(GPS_MOCK_CONF_PATH);
}

/*
 * Closed at any moment, the file watched or being played, stopped first or not:
 * nothing is left of it, and a change to the file does not wake it up.
 */
static void test_playback_closed()
{
    int fds = 0;
    int threads = 0;

    record(200);

    for (int n = 0; n < 12; n++) {
        Client *client = new_client();
        /* The first time to see what the singletons keep; then slowly, too. */
        nyx_device_t *device = open_mock(client, n % 3 == 1 ? 60 : 1);

        g_assert_cmpint(start(device), ==, NYX_ERROR_NONE);

        if (n % 3 != 2)
            run(n * 3);

        const gint64 before = g_get_monotonic_time();

        if (n % 2)
            g_assert_cmpint(stop(device), ==, NYX_ERROR_NONE);

        g_assert_cmpint(nyx_module_close(device), ==, NYX_ERROR_NONE);
        /* It does not sit out the time between two sentences. */
        g_assert_cmpint(g_get_monotonic_time() - before, <, 5 * G_USEC_PER_SEC);
        delete client;
        g_assert_cmpint(watches(), ==, 0);

        append(RECORDING, gga_line);
        run(20);

        if (n) {
            g_assert_cmpint(entries("/proc/self/fd"), ==, fds);
            g_assert_cmpint(entries("/proc/self/task"), ==, threads);
        } else {
            fds = entries("/proc/self/fd");
            threads = entries("/proc/self/task");
        }
    }

    g_unlink(GPS_MOCK_CONF_PATH);
    g_unlink(RECORDING);
}

/* The time between two sentences: half of what is asked for, in seconds. */
static void test_playback_pace()
{
    static const int latencies[] = {2, 0, -5};

    for (int latency : latencies) {
        Client *client = new_client();
        nyx_device_t *device = open_mock(client, latency);
        const gint64 before = g_get_monotonic_time();

        record(2);
        g_assert_cmpint(start(device), ==, NYX_ERROR_NONE);
        expect_sentences(client, 2);
        g_assert_cmpint(g_get_monotonic_time() - before, >=, 2 * G_USEC_PER_SEC);
        g_assert_cmpint(nyx_module_close(device), ==, NYX_ERROR_NONE);
        delete client;
    }

    g_unlink(GPS_MOCK_CONF_PATH);
    g_unlink(RECORDING);
}

static void test_wrong_handle()
{
    nyx_device_t *device = NULL;
    nyx_device_t other;
    nyx_gps_callbacks_t callbacks;
    const char *found = NULL;

    memset(&other, 0, sizeof(other));
    memset(&callbacks, 0, sizeof(callbacks));

    /* Before it is opened, and then with something else than the device. */
    for (int n = 0; n < 2; n++) {
        const nyx_error_t error = n ? NYX_ERROR_INVALID_HANDLE : NYX_ERROR_DEVICE_NOT_EXIST;

        g_assert_cmpint(init(&other, &callbacks, NULL, NULL, NULL, NULL, NULL), ==, error);
        g_assert_cmpint(start(&other), ==, error);
        g_assert_cmpint(stop(&other), ==, error);
        g_assert_cmpint(cleanup(&other), ==, error);
        g_assert_cmpint(enable_mock(&other, 1), ==, error);
        g_assert_cmpint(set_mock_latency(&other, 1), ==, error);
        g_assert_cmpint(providers_query(&other, NYX_GPS_PROVIDER_NAME, &found), ==, error);
        g_assert_cmpint(nyx_module_close(NULL), ==, NYX_ERROR_INVALID_VALUE);

        if (!n)
            g_assert_cmpint(nyx_module_open(NULL, &device), ==, NYX_ERROR_NONE);
    }

    g_assert_cmpint(init(device, NULL, NULL, NULL, NULL, NULL, NULL), ==,
                    NYX_ERROR_INVALID_HANDLE);
    g_assert_cmpint(nyx_module_open(NULL, NULL), ==, NYX_ERROR_INVALID_VALUE);
    g_assert_cmpint(nyx_module_close(device), ==, NYX_ERROR_NONE);
}

/* nyx-lib looks the methods up by name once they are called. */
static void test_methods()
{
    nyx_device_t *device = NULL;

    methods.clear();
    g_assert_cmpint(nyx_module_open(NULL, &device), ==, NYX_ERROR_NONE);
    g_assert_cmpint(methods.size(), >, 20);

    for (const char *name : methods) {
        if (!dlsym(RTLD_DEFAULT, name))
            g_error("no method %s", name);
    }

    g_assert_cmpint(nyx_module_close(device), ==, NYX_ERROR_NONE);

    /* One it does not take: nothing is left open. */
    device = NULL;
    methods.clear();
    methods_accepted = 3;
    g_assert_cmpint(nyx_module_open(NULL, &device), ==, NYX_ERROR_OUT_OF_MEMORY);
    g_assert_null(device);
    methods_accepted = G_MAXSIZE;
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

    g_test_add_func("/gps/module/satellites", test_satellites);
    g_test_add_func("/gps/module/relays", test_relays);
    g_test_add_func("/gps/module/mock-settings", test_mock_settings);
    g_test_add_func("/gps/module/playback", test_playback);
    g_test_add_func("/gps/module/playback-closed", test_playback_closed);
    g_test_add_func("/gps/module/playback-pace", test_playback_pace);
    g_test_add_func("/gps/module/wrong-handle", test_wrong_handle);
    g_test_add_func("/gps/module/methods", test_methods);

    const int result = g_test_run();
    g_unlink(GPS_CONFIG_FILE_PATH);
    close(port);
    return result;
}
