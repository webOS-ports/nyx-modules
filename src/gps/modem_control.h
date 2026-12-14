// Copyright (c) 2026 Herman van Hazendonk <github.com@herrie.org>
// SPDX-License-Identifier: Apache-2.0

/*
 * One AT command exchange with a modem's control port.
 *
 * A GPS whose NMEA comes out of a cellular modem (the Quectel EG25 on the
 * PinePhone and PinePhone Pro) only produces it while the modem's GNSS engine
 * runs, and nothing else switches that on: on other distributions
 * ModemManager does it when location is asked for, LuneOS uses oFono, which
 * does not. GPSDevice sends the configured start and stop commands through
 * this, see gpsConfig.conf.
 */

#ifndef MODEM_CONTROL_H_
#define MODEM_CONTROL_H_

#include <string>

enum class ModemReply
{
    Ok,        // final "OK"
    Error,     // final "ERROR", "+CME ERROR: n" or "+CMS ERROR: n"
    Timeout,   // no final result within the timeout
    IoError,   // the port could not be opened, set up or written
};

/*
 * Open `port`, send `command` followed by a carriage return, and read until
 * the modem's final result code or `timeout_ms` passes. Lines the modem sends
 * before that (the command's echo, intermediate results, unsolicited ones)
 * are collected in `reply`, which then holds everything received, line by
 * line, without the line endings. The port is closed again before returning,
 * so it is free for others between exchanges.
 */
ModemReply modem_send_command(const std::string &port, const std::string &command,
                              int timeout_ms, std::string &reply);

const char *modem_reply_name(ModemReply r);

#endif /* MODEM_CONTROL_H_ */
