// Copyright (c) 2026 Herman van Hazendonk <github.com@herrie.org>
// SPDX-License-Identifier: Apache-2.0

/*
 * Host-side test for GPSDevice: the real GPSDevice, ParserHW, ParserNmea and
 * NMEA parser library, reading NMEA from a pseudo-terminal that stands in
 * for the modem's NMEA port, with a second one for its AT port. Only the
 * callbacks into the nyx GPS module (parser_interface.cpp) are replaced, by
 * ones that record what the location service would have received.
 *
 * Build and run: src/gps/tests/run-host-tests.sh
 */

#include <errno.h>
#include <fcntl.h>
#include <glib.h>
#include <glib/gstdio.h>
#include <poll.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <unistd.h>

#include <mutex>
#include <string>
#include <vector>

#include "../gps_device.h"
#include "../parser_hw.h"
#include "../parser_interface.h"

/* --- the module side, recorded -------------------------------------------- */

static std::mutex g_lock;
static std::vector<std::string> g_nmea;   // sentences handed to the module
static int g_locations;

void parser_nmea_cb(GpsUtcTime, const char *buff, int len)
{
    std::lock_guard<std::mutex> l(g_lock);
    g_nmea.emplace_back(buff, static_cast<size_t>(len));
}

void parser_loc_cb(GpsLocation *, void *)
{
    std::lock_guard<std::mutex> l(g_lock);
    g_locations++;
}

void parser_sv_cb(GpsSvStatus *, void *) {}
void parser_status_cb(GpsStatus *, void *) {}

static size_t nmea_count()
{
    std::lock_guard<std::mutex> l(g_lock);
    return g_nmea.size();
}

static void reset_records()
{
    std::lock_guard<std::mutex> l(g_lock);
    g_nmea.clear();
    g_locations = 0;
}

/* --- fixtures --------------------------------------------------------------- */

static int open_pty(std::string &slave)
{
    int m = posix_openpt(O_RDWR | O_NOCTTY);
    g_assert_cmpint(m, >=, 0);
    g_assert_cmpint(grantpt(m), ==, 0);
    g_assert_cmpint(unlockpt(m), ==, 0);
    slave = ptsname(m);
    return m;
}

static void write_config(const std::string &port, const std::string &control)
{
    std::string conf = "[GPSDEVICE]\nPORT=" + port + "\n";
    if (!control.empty())
        conf += "CONTROL_PORT=" + control + "\nSTART_COMMAND=AT+QGPS=1\nSTOP_COMMAND=AT+QGPSEND\n";
    g_assert_true(g_file_set_contents(GPS_CONFIG_FILE_PATH, conf.c_str(), -1, nullptr));
}

/* "$<body>*<checksum>\r\n" */
static std::string sentence(const std::string &body)
{
    unsigned char sum = 0;
    for (char c : body)
        sum ^= static_cast<unsigned char>(c);
    char tail[8];
    snprintf(tail, sizeof(tail), "*%02X\r\n", sum);
    return "$" + body + tail;
}

/* One second of an EG25 with a fix: the sentences the parser forwards
 * (GPGGA, GPRMC, GPGSA, GPGSV) between ones it does not (GN, GL, VTG). */
static std::string burst()
{
    return sentence("GPGSV,2,1,08,01,45,083,40,03,30,140,38,06,60,250,41,14,20,310,33") +
           sentence("GPGSV,2,2,08,17,15,045,30,19,70,180,42,22,10,120,28,24,35,200,36") +
           sentence("GLGSV,1,1,02,65,40,100,35,72,25,300,31") +
           sentence("GPGGA,191914.00,5222.1234,N,00454.5678,E,1,08,1.2,10.5,M,46.0,M,,") +
           sentence("GPVTG,,T,,M,0.0,N,0.0,K,A") +
           sentence("GPRMC,191914.00,A,5222.1234,N,00454.5678,E,0.0,0.0,131226,,,A") +
           sentence("GPGSA,A,3,01,03,06,14,17,19,22,24,,,,,1.9,1.2,1.5") +
           sentence("GNGSA,A,3,65,72,,,,,,,,,,,1.9,1.2,1.5");
}
static const size_t BURST_FORWARDED = 5;   // 2 GPGSV, GPGGA, GPRMC, GPGSA

static void write_all(int fd, const std::string &s)
{
    g_assert_cmpint(write(fd, s.data(), s.size()), ==, static_cast<ssize_t>(s.size()));
}

/* Run the main loop (the GPSDevice watch) until `want` sentences have come
 * through the thread pool, or two seconds pass. */
static void pump_until(size_t want)
{
    gint64 end = g_get_monotonic_time() + 2 * G_USEC_PER_SEC;
    while (nmea_count() < want && g_get_monotonic_time() < end) {
        while (g_main_context_iteration(nullptr, FALSE))
            ;
        g_usleep(5000);
    }
    // Anything still on its way would show up as an extra sentence.
    for (int i = 0; i < 20; i++) {
        while (g_main_context_iteration(nullptr, FALSE))
            ;
        g_usleep(5000);
    }
}

struct Session
{
    int nmea_master = -1;
    std::string nmea_slave;

    explicit Session(const std::string &control = "")
    {
        nmea_master = open_pty(nmea_slave);
        write_config(nmea_slave, control);
        reset_records();
        g_assert_true(ParserHW::getInstance()->init());
        // startParsing() returns false even when it starts; the pool is what counts.
        ParserHW::getInstance()->startParsing();
        g_assert_nonnull(ParserHW::getInstance()->getThreadPoolObj());
    }
    ~Session()
    {
        ParserHW::getInstance()->stopParsing();
        ParserHW::getInstance()->deinit();
        close(nmea_master);
    }
};

/* --- tests ------------------------------------------------------------------- */

/* A whole second's burst arrives in one read: every sentence goes through,
 * not only the first. */
static void test_burst_in_one_read()
{
    Session s;
    write_all(s.nmea_master, burst());
    pump_until(BURST_FORWARDED);
    g_assert_cmpuint(nmea_count(), ==, BURST_FORWARDED);
    std::lock_guard<std::mutex> l(g_lock);
    g_assert_cmpint(g_locations, >=, 1);   // GPRMC reports a location
}

/* Bursts split at arbitrary places, sentences cut in two across reads. */
static void test_split_across_reads()
{
    Session s;
    std::string data = burst() + burst() + burst();
    for (size_t i = 0; i < data.size(); i += 7) {
        write_all(s.nmea_master, data.substr(i, 7));
        while (g_main_context_iteration(nullptr, FALSE))
            ;
        g_usleep(1000);
    }
    pump_until(3 * BURST_FORWARDED);
    g_assert_cmpuint(nmea_count(), ==, 3 * BURST_FORWARDED);
}

/* A sentence without a checksum does not take the rest of the read with it. */
static void test_sentence_without_checksum()
{
    Session s;
    write_all(s.nmea_master, "$GPGSA,A,1,,,,,,,,,,,,,,,\r\n" + burst());
    pump_until(1 + BURST_FORWARDED);
    g_assert_cmpuint(nmea_count(), ==, 1 + BURST_FORWARDED);
}

/* A run of bytes with no line end is dropped, and NMEA after it still works. */
static void test_garbage_without_line_end()
{
    Session s;
    write_all(s.nmea_master, std::string(MAX_PENDING_SIZE + 100, 'x'));
    pump_until(1);
    g_assert_cmpuint(nmea_count(), ==, 0);
    write_all(s.nmea_master, "\n" + burst());
    pump_until(BURST_FORWARDED);
    g_assert_cmpuint(nmea_count(), ==, BURST_FORWARDED);
}

/* A stop removes the watch: bytes that arrive after it go nowhere, and a
 * new session reads again. */
static void test_restart()
{
    {
        Session s;
        write_all(s.nmea_master, burst());
        pump_until(BURST_FORWARDED);
        g_assert_cmpuint(nmea_count(), ==, BURST_FORWARDED);
    }
    Session s2;
    write_all(s2.nmea_master, burst());
    pump_until(BURST_FORWARDED);
    g_assert_cmpuint(nmea_count(), ==, BURST_FORWARDED);
}

/* Start and stop commands go to the control port. */
static gpointer modem_answer(gpointer data)
{
    int m = GPOINTER_TO_INT(data);
    std::string *got = new std::string;
    gint64 end = g_get_monotonic_time() + 3 * G_USEC_PER_SEC;
    while (got->find('\r') == std::string::npos && g_get_monotonic_time() < end) {
        struct pollfd p = { m, POLLIN, 0 };
        if (poll(&p, 1, 50) <= 0)
            continue;
        char buf[64];
        ssize_t n = read(m, buf, sizeof(buf));
        if (n > 0)
            got->append(buf, static_cast<size_t>(n));
    }
    if (write(m, "\r\nOK\r\n", 6) != 6)
        g_error("fake modem: write failed");
    return got;
}

static void test_control_commands()
{
    std::string ctl_slave;
    int ctl = open_pty(ctl_slave);

    GThread *t = g_thread_new("modem", modem_answer, GINT_TO_POINTER(ctl));
    Session *s = new Session(ctl_slave);
    std::string *start = static_cast<std::string *>(g_thread_join(t));
    g_assert_cmpstr(start->c_str(), ==, "AT+QGPS=1\r");
    delete start;

    t = g_thread_new("modem", modem_answer, GINT_TO_POINTER(ctl));
    delete s;
    std::string *stop = static_cast<std::string *>(g_thread_join(t));
    g_assert_cmpstr(stop->c_str(), ==, "AT+QGPSEND\r");
    delete stop;
    close(ctl);
}

int main(int argc, char **argv)
{
    g_test_init(&argc, &argv, nullptr);
    g_test_add_func("/gps/device/burst_in_one_read", test_burst_in_one_read);
    g_test_add_func("/gps/device/split_across_reads", test_split_across_reads);
    g_test_add_func("/gps/device/sentence_without_checksum", test_sentence_without_checksum);
    g_test_add_func("/gps/device/garbage_without_line_end", test_garbage_without_line_end);
    g_test_add_func("/gps/device/restart", test_restart);
    g_test_add_func("/gps/device/control_commands", test_control_commands);
    int r = g_test_run();
    g_unlink(GPS_CONFIG_FILE_PATH);
    return r;
}
