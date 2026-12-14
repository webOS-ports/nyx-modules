// Copyright (c) 2026 Herman van Hazendonk <github.com@herrie.org>
// SPDX-License-Identifier: Apache-2.0

/*
 * Host-side test for modem_control.cpp. A pseudo-terminal stands in for the
 * modem: modem_send_command() opens its slave side the way it opens
 * /dev/EG25.MODEM, and a thread on the master side reads the command and
 * answers with a scripted reply.
 *
 * Build and run: src/gps/tests/run-host-tests.sh
 */

#include <errno.h>
#include <fcntl.h>
#include <glib.h>
#include <poll.h>
#include <stdlib.h>
#include <string.h>
#include <unistd.h>

#include <string>
#include <vector>

#include "../modem_control.h"

namespace {

struct FakeModem
{
    int master = -1;
    std::string slave;
    std::vector<std::string> chunks;   // written one at a time, 20 ms apart
    bool answer = true;                // false: read the command, say nothing
    std::string received;              // what the modem got, up to and with \r
    std::string leftover;              // what reached the modem after that
    GThread *thread = nullptr;
};

gpointer modem_thread(gpointer data)
{
    FakeModem *m = static_cast<FakeModem *>(data);
    gint64 end = g_get_monotonic_time() + 3 * G_USEC_PER_SEC;
    while (m->received.find('\r') == std::string::npos && g_get_monotonic_time() < end) {
        struct pollfd p = { m->master, POLLIN, 0 };
        if (poll(&p, 1, 50) <= 0)
            continue;
        char buf[64];
        ssize_t n = read(m->master, buf, sizeof(buf));
        if (n > 0)
            m->received.append(buf, static_cast<size_t>(n));
    }
    if (!m->answer)
        return nullptr;
    for (const std::string &c : m->chunks) {
        g_usleep(20000);
        if (write(m->master, c.data(), c.size()) != static_cast<ssize_t>(c.size()))
            g_error("fake modem: write failed: %s", g_strerror(errno));
    }
    return nullptr;
}

void modem_open(FakeModem &m)
{
    m.master = posix_openpt(O_RDWR | O_NOCTTY);
    g_assert_cmpint(m.master, >=, 0);
    g_assert_cmpint(grantpt(m.master), ==, 0);
    g_assert_cmpint(unlockpt(m.master), ==, 0);
    m.slave = ptsname(m.master);
}

void modem_start(FakeModem &m)
{
    m.thread = g_thread_new("fake-modem", modem_thread, &m);
}

void modem_close(FakeModem &m)
{
    if (m.thread)
        g_thread_join(m.thread);
    // A port left in cooked mode echoes the modem's own reply back to it.
    struct pollfd p = { m.master, POLLIN, 0 };
    while (poll(&p, 1, 100) > 0 && (p.revents & POLLIN)) {
        char buf[64];
        ssize_t n = read(m.master, buf, sizeof(buf));
        if (n <= 0)
            break;
        m.leftover.append(buf, static_cast<size_t>(n));
    }
    close(m.master);
}

ModemReply run(FakeModem &m, const char *command, int timeout_ms, std::string &reply)
{
    modem_start(m);
    ModemReply r = modem_send_command(m.slave, command, timeout_ms, reply);
    modem_close(m);
    return r;
}

/* The EG25's answer to a start, echo included. */
void test_ok_with_echo()
{
    FakeModem m;
    modem_open(m);
    m.chunks = { "AT+QGPS=1\r\r\nOK\r\n" };
    std::string reply;
    g_assert_cmpint(static_cast<int>(run(m, "AT+QGPS=1", 2000, reply)), ==, static_cast<int>(ModemReply::Ok));
    g_assert_cmpstr(m.received.c_str(), ==, "AT+QGPS=1\r");
    g_assert_cmpstr(m.leftover.c_str(), ==, "");
    g_assert_cmpstr(reply.c_str(), ==, "AT+QGPS=1\nOK");
}

/* A start while the engine runs: "session is ongoing". */
void test_cme_error()
{
    FakeModem m;
    modem_open(m);
    m.chunks = { "\r\n+CME ERROR: 504\r\n" };
    std::string reply;
    g_assert_cmpint(static_cast<int>(run(m, "AT+QGPS=1", 2000, reply)), ==, static_cast<int>(ModemReply::Error));
    g_assert_cmpstr(reply.c_str(), ==, "+CME ERROR: 504");
}

void test_plain_error()
{
    FakeModem m;
    modem_open(m);
    m.chunks = { "\r\nERROR\r\n" };
    std::string reply;
    g_assert_cmpint(static_cast<int>(run(m, "AT+QGPSEND", 2000, reply)), ==, static_cast<int>(ModemReply::Error));
}

/* Intermediate and unsolicited lines come before the final result and are
 * kept; a line that only begins like a result code is not one. */
void test_intermediate_lines()
{
    FakeModem m;
    modem_open(m);
    m.chunks = { "\r\n+QGPS: 1\r\n", "\r\nOKAY\r\n+QIND: \"csq\",20,99\r\n", "\r\nOK\r\n" };
    std::string reply;
    g_assert_cmpint(static_cast<int>(run(m, "AT+QGPS?", 2000, reply)), ==, static_cast<int>(ModemReply::Ok));
    g_assert_cmpstr(reply.c_str(), ==, "+QGPS: 1\nOKAY\n+QIND: \"csq\",20,99\nOK");
}

/* A reply that arrives a byte at a time. */
void test_split_reply()
{
    FakeModem m;
    modem_open(m);
    for (char c : std::string("\r\n+CME ERROR: 505\r\n"))
        m.chunks.push_back(std::string(1, c));
    std::string reply;
    g_assert_cmpint(static_cast<int>(run(m, "AT+QGPSEND", 3000, reply)), ==, static_cast<int>(ModemReply::Error));
    g_assert_cmpstr(reply.c_str(), ==, "+CME ERROR: 505");
}

/* Nothing comes back: the call gives up at its timeout, not long after. */
void test_timeout()
{
    FakeModem m;
    modem_open(m);
    m.answer = false;
    std::string reply;
    gint64 start = g_get_monotonic_time();
    g_assert_cmpint(static_cast<int>(run(m, "AT+QGPS=1", 300, reply)), ==, static_cast<int>(ModemReply::Timeout));
    gint64 took = (g_get_monotonic_time() - start) / 1000;
    g_assert_cmpint(took, >=, 250);
    g_assert_cmpint(took, <, 1500);
    g_assert_cmpstr(reply.c_str(), ==, "");
}

/* An "OK" left over from an earlier exchange is not taken as the answer. */
void test_stale_input_dropped()
{
    FakeModem m;
    modem_open(m);
    // Open the slave once so the pending bytes have a tty to wait in.
    int keep = open(m.slave.c_str(), O_RDWR | O_NOCTTY);
    g_assert_cmpint(keep, >=, 0);
    g_assert_cmpint(write(m.master, "\r\nOK\r\n", 6), ==, 6);
    g_usleep(50000);
    m.chunks = { "\r\nERROR\r\n" };
    std::string reply;
    ModemReply r = run(m, "AT+QGPS=1", 2000, reply);
    close(keep);
    g_assert_cmpint(static_cast<int>(r), ==, static_cast<int>(ModemReply::Error));
    g_assert_cmpstr(reply.c_str(), ==, "ERROR");
}

void test_missing_port()
{
    std::string reply = "stale";
    g_assert_cmpint(static_cast<int>(modem_send_command("/nonexistent/EG25.MODEM", "AT", 500, reply)), ==,
                    static_cast<int>(ModemReply::IoError));
    g_assert_cmpstr(reply.c_str(), ==, "");
}

/* The modem goes away mid-exchange (USB reset): an error, not a wait for the
 * whole timeout. */
void test_hangup()
{
    FakeModem m;
    modem_open(m);
    // Nobody reads the command; the pty buffers it. The master closes while
    // modem_send_command waits for the answer.
    GThread *closer = g_thread_new("closer", [](gpointer d) -> gpointer {
        g_usleep(100000);
        close(static_cast<FakeModem *>(d)->master);
        return nullptr;
    }, &m);
    std::string reply;
    gint64 start = g_get_monotonic_time();
    ModemReply r = modem_send_command(m.slave, "AT+QGPS=1", 2000, reply);
    gint64 took = (g_get_monotonic_time() - start) / 1000;
    g_thread_join(closer);
    g_assert_cmpint(static_cast<int>(r), ==, static_cast<int>(ModemReply::IoError));
    g_assert_cmpint(took, <, 1500);
}

} // namespace

int main(int argc, char **argv)
{
    g_test_init(&argc, &argv, nullptr);
    g_test_add_func("/gps/modem_control/ok_with_echo", test_ok_with_echo);
    g_test_add_func("/gps/modem_control/cme_error", test_cme_error);
    g_test_add_func("/gps/modem_control/plain_error", test_plain_error);
    g_test_add_func("/gps/modem_control/intermediate_lines", test_intermediate_lines);
    g_test_add_func("/gps/modem_control/split_reply", test_split_reply);
    g_test_add_func("/gps/modem_control/timeout", test_timeout);
    g_test_add_func("/gps/modem_control/stale_input_dropped", test_stale_input_dropped);
    g_test_add_func("/gps/modem_control/missing_port", test_missing_port);
    g_test_add_func("/gps/modem_control/hangup", test_hangup);
    return g_test_run();
}
