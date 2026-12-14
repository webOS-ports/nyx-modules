// Copyright (c) 2026 Herman van Hazendonk <github.com@herrie.org>
// SPDX-License-Identifier: Apache-2.0

#include "modem_control.h"

#include <errno.h>
#include <fcntl.h>
#include <poll.h>
#include <termios.h>
#include <time.h>
#include <unistd.h>

namespace {

long long now_ms()
{
    struct timespec ts;
    clock_gettime(CLOCK_MONOTONIC, &ts);
    return static_cast<long long>(ts.tv_sec) * 1000 + ts.tv_nsec / 1000000;
}

bool starts_with(const std::string &s, const char *prefix)
{
    return s.compare(0, std::char_traits<char>::length(prefix), prefix) == 0;
}

// The final result codes of an AT command in verbose mode (ATV1, the default).
bool final_result(const std::string &line, ModemReply &r)
{
    if (line == "OK") {
        r = ModemReply::Ok;
        return true;
    }
    if (line == "ERROR" || starts_with(line, "+CME ERROR:") || starts_with(line, "+CMS ERROR:")) {
        r = ModemReply::Error;
        return true;
    }
    return false;
}

// Wait until fd is ready for `events` or the deadline passes; 1 ready, 0 timed
// out, -1 error or hangup.
int wait_for(int fd, short events, long long deadline)
{
    for (;;) {
        const long long left = deadline - now_ms();
        if (left <= 0)
            return 0;
        struct pollfd p = { fd, events, 0 };
        const int n = poll(&p, 1, static_cast<int>(left));
        if (n < 0 && errno == EINTR)
            continue;
        if (n <= 0)
            return n;
        if (p.revents & events)
            return 1;
        return -1;   // POLLERR, POLLHUP or POLLNVAL without the event
    }
}

bool write_all(int fd, const std::string &data, long long deadline)
{
    size_t done = 0;
    while (done < data.size()) {
        ssize_t n = write(fd, data.data() + done, data.size() - done);
        if (n > 0) {
            done += static_cast<size_t>(n);
            continue;
        }
        if (n < 0 && errno == EINTR)
            continue;
        if (n < 0 && (errno == EAGAIN || errno == EWOULDBLOCK) && wait_for(fd, POLLOUT, deadline) == 1)
            continue;
        return false;
    }
    return true;
}

} // namespace

const char *modem_reply_name(ModemReply r)
{
    switch (r) {
    case ModemReply::Ok:      return "OK";
    case ModemReply::Error:   return "error";
    case ModemReply::Timeout: return "no answer";
    case ModemReply::IoError: return "port error";
    }
    return "?";
}

ModemReply modem_send_command(const std::string &port, const std::string &command,
                              int timeout_ms, std::string &reply)
{
    reply.clear();
    const long long deadline = now_ms() + (timeout_ms > 0 ? timeout_ms : 0);

    const int fd = open(port.c_str(), O_RDWR | O_NOCTTY | O_NONBLOCK | O_CLOEXEC);
    if (fd < 0)
        return ModemReply::IoError;

    // Raw mode, so the reply is neither echoed back by the tty layer nor has
    // its line endings rewritten. A port that is not a tty is used as it is.
    struct termios tty;
    if (tcgetattr(fd, &tty) == 0) {
        cfmakeraw(&tty);
        tty.c_cflag |= CLOCAL | CREAD;
        if (tcsetattr(fd, TCSANOW, &tty) != 0) {
            close(fd);
            return ModemReply::IoError;
        }
        // Whatever an earlier exchange left unread is not our answer.
        tcflush(fd, TCIFLUSH);
    }

    if (!write_all(fd, command + "\r", deadline)) {
        close(fd);
        return ModemReply::IoError;
    }

    ModemReply result = ModemReply::Timeout;
    std::string line;
    bool done = false;
    while (!done) {
        const int w = wait_for(fd, POLLIN, deadline);
        if (w == 0)
            break;
        if (w < 0) {
            result = ModemReply::IoError;
            break;
        }
        char buf[256];
        const ssize_t n = read(fd, buf, sizeof(buf));
        if (n < 0 && (errno == EINTR || errno == EAGAIN || errno == EWOULDBLOCK))
            continue;
        if (n <= 0) {
            result = ModemReply::IoError;
            break;
        }
        for (ssize_t i = 0; i < n && !done; i++) {
            const char c = buf[i];
            if (c != '\r' && c != '\n') {
                line += c;
                continue;
            }
            if (line.empty())
                continue;
            if (!reply.empty())
                reply += '\n';
            reply += line;
            done = final_result(line, result);
            line.clear();
        }
    }

    close(fd);
    return result;
}
