/* @@@LICENSE
 * *
 * * Copyright (c) 2020 LG Electronics, Inc.
 * *
 * * Licensed under the Apache License, Version 2.0 (the "License");
 * * you may not use this file except in compliance with the License.
 * * You may obtain a copy of the License at
 * *
 * * http://www.apache.org/licenses/LICENSE-2.0
 * *
 * * Unless required by applicable law or agreed to in writing, software
 * * distributed under the License is distributed on an "AS IS" BASIS,
 * * WITHOUT WARRANTIES OR CONDITIONS OF ANY KIND, either express or implied.
 * * See the License for the specific language governing permissions and
 * * limitations under the License.
 * * SPDX-License-Identifier: Apache-2.0
 * *
 * * Author(s)    : Ashish Patel
 * * Email ID.    : ashish23.patel@lge.com
 * * LICENSE@@@ */

/*
 * *******************************************************************/

#include <algorithm>

#include <nyx/module/nyx_log.h>
#include "gps_device.h"
#include "gps_storage.h"
#include "modem_control.h"

GPSDevice::GPSDevice()
    : mFd(INVALID_FD)
    , mGpsDevAvail(false)
    , mKeyfile(nullptr)
    , mReadChannel(nullptr)
    , mIoWatchId(0)
{
}

GPSDevice::~GPSDevice()
{
    if (mReadChannel)
    {
        g_io_channel_shutdown(mReadChannel, true, NULL);
        g_io_channel_unref(mReadChannel);
        mReadChannel = NULL;
    }
    if (mFd != INVALID_FD)
    {
        close(mFd);
    }
    if (mKeyfile)
    {
        g_key_file_free(mKeyfile);
        mKeyfile = nullptr;
    }
    mData.clear();
}

GPSDevice *GPSDevice::getInstance()
{
    static GPSDevice GPSDeviceObj;
    return &GPSDeviceObj;
}

bool GPSDevice::isGpsDevAvail()
{
    return mGpsDevAvail;
}

/*
 * Hand every complete line in mData to the parser, one line per call, and keep
 * an incomplete last line for the next read. A read returns whatever the
 * port has, so one chunk usually holds several sentences (the EG25 sends a
 * burst of ten or more each second) and may end in the middle of one.
 * One line per call because CNMEAParserPacket::ProcessNMEABuffer() returns
 * after a sentence that has no checksum and drops the rest of its buffer.
 */
void GPSDevice::handleGpsData()
{
    size_t start = 0;
    size_t end;

    while ((end = mData.find('\n', start)) != std::string::npos)
    {
        const size_t len = end + 1 - start;
        const CNMEAParserData::ERROR_E nErr = CNMEAParser::ProcessNMEABuffer(&mData[start], len);
        if (nErr != CNMEAParserData::ERROR_OK)
            nyx_error("GPS_DEVICE", 0, "ProcessNMEABuffer failed, error: %d \n", nErr);
        start = end + 1;
    }
    mData.erase(0, start);

    // A port that sends no line ends is not sending NMEA; do not grow for ever.
    if (mData.size() > MAX_PENDING_SIZE)
    {
        nyx_error("GPS_DEVICE", 0, "dropping %zu bytes without a line end", mData.size());
        mData.clear();
    }
}

gboolean GPSDevice::readGpsData(GIOChannel *io, GIOCondition condition)
{
    (void)condition;
    char msg[MAX_BUFFER_SIZE];
    GError *err = NULL;
    gsize len = 0;
    const GIOStatus status = g_io_channel_read_chars(io, msg, sizeof(msg), &len, &err);

    if (status == G_IO_STATUS_NORMAL)
    {
        mData.append(msg, len);
        handleGpsData();
        return TRUE;
    }
    // The port is non-blocking: a wakeup with nothing to read is not an error,
    // and returning FALSE here would remove the watch and end all NMEA.
    if (status == G_IO_STATUS_AGAIN)
        return TRUE;

    nyx_error("GPS_DEVICE", 0, "%s: read failed (%s), no more NMEA until the next start",
              mPort.c_str(), err ? err->message : "end of file");
    g_clear_error(&err);
    mIoWatchId = 0;
    return FALSE;
}

gboolean GPSDevice::ioCallback(GIOChannel *io, GIOCondition condition, gpointer user_data)
{

    GPSDevice *ptr = (GPSDevice *)user_data;
    return ptr->readGpsData(io, condition);
}

bool GPSDevice::openPort()
{

    struct termios tty;
    memset(&tty, 0, sizeof(termios));
    bool openPort = false;

    if ((mFd = open(mPort.c_str(), O_RDONLY | O_NOCTTY | O_NONBLOCK)) != -1)
    {
        tty.c_iflag = 0;
        tty.c_cflag |= CLOCAL | CREAD;
        tcflush(mFd, TCIOFLUSH);
        tcsetattr(mFd, TCSANOW, &tty);
        tcflush(mFd, TCIOFLUSH);
        tcflush(mFd, TCIOFLUSH);
        cfsetospeed(&tty, B4800);
        cfsetispeed(&tty, B4800);
        cfmakeraw(&tty);
        tcsetattr(mFd, TCSANOW, &tty);
        openPort = true;
        nyx_info("GPS_DEVICE", 0, "%s Port Open Success", mPort.c_str());
    }
    else
    {
        nyx_error("GPS_DEVICE", 0, "%s Port Open failed", mPort.c_str());
    }
    return openPort;
}

void GPSDevice::setReadChannel()
{
    if (mFd == INVALID_FD)
    {
        nyx_error("GPS_DEVICE", 0, "Invalid fd[%d]", mFd);
        return;
    }

    if (mReadChannel == NULL)
    {
        mReadChannel = g_io_channel_unix_new(mFd);
        g_io_channel_set_close_on_unref(mReadChannel, TRUE);
        g_io_channel_set_encoding(mReadChannel, NULL, NULL);
        g_io_channel_set_buffered(mReadChannel, FALSE);
    }

    if (mReadChannel && !mIoWatchId)
    {
        GIOCondition watchCond = static_cast<GIOCondition>(G_IO_IN | G_IO_PRI);
        mIoWatchId = g_io_add_watch_full(mReadChannel, G_PRIORITY_HIGH, watchCond, ioCallback, this, NULL);
    }

    nyx_info("GPS_DEVICE", 0, "setReadChannel Success");
}

void GPSDevice::gpsDeviceDestroyed()
{
    nyx_info("GPS_DEVICE", 0, "gpsDeviceDestroyed called");
}

void GPSDevice::configGPSDevicePort()
{

    if (loadGPSConfig(GPS_CONFIG_FILE))
    {
        mPort = getValue("PORT");
        mControlPort = getValue("CONTROL_PORT", true);
        mStartCommand = getValue("START_COMMAND", true);
        mStopCommand = getValue("STOP_COMMAND", true);
    }
    else
    {
        mPort = DEVICE_DEFAULT_PORT;
        mControlPort.clear();
        mStartCommand.clear();
        mStopCommand.clear();
    }
}

/*
 * A failed command is logged and otherwise ignored: the NMEA port is read
 * either way, and a modem whose engine already runs answers a start with an
 * error (the EG25 with +CME ERROR: 504, "session is ongoing") while
 * delivering NMEA as before.
 */
void GPSDevice::sendControlCommand(const std::string &command, const char *what)
{
    if (mControlPort.empty() || command.empty())
        return;

    std::string reply;
    const ModemReply r = modem_send_command(mControlPort, command, CONTROL_TIMEOUT_MS, reply);
    std::replace(reply.begin(), reply.end(), '\n', '|');
    if (r == ModemReply::Ok)
        nyx_info("GPS_DEVICE", 0, "%s: %s on %s: OK", what, command.c_str(), mControlPort.c_str());
    else
        nyx_error("GPS_DEVICE", 0, "%s: %s on %s: %s [%s]", what, command.c_str(),
                  mControlPort.c_str(), modem_reply_name(r), reply.c_str());
}

bool GPSDevice::init()
{
    nyx_info("GPS_DEVICE", 0, "%s", __FUNCTION__);

    configGPSDevicePort();

    if (!mGpsDevAvail && openPort())
    {
        setReadChannel();
        mGpsDevAvail = true;
        sendControlCommand(mStartCommand, "start GNSS engine");
    }

    return mGpsDevAvail;
}

bool GPSDevice::deinit()
{
    nyx_info("GPS_DEVICE", 0, "%s", __FUNCTION__);
    if (mGpsDevAvail)
        sendControlCommand(mStopCommand, "stop GNSS engine");
    if (mIoWatchId)
    {
        g_source_remove(mIoWatchId);
        mIoWatchId = 0;
    }
    if (mReadChannel)
    {
        g_io_channel_shutdown(mReadChannel, true, NULL);
        g_io_channel_unref(mReadChannel);
        mReadChannel = nullptr;
    }
    if (mFd != INVALID_FD)
    {
        close(mFd);
        mFd = INVALID_FD;
    }

    mData.clear();
    mGpsDevAvail = false;
    return true;
}

bool GPSDevice::loadGPSConfig(const std::string &fileName)
{

    if (mKeyfile)
        g_key_file_free(mKeyfile);
    mKeyfile = load_conf_file(fileName.c_str());
    if (mKeyfile)
    {
        nyx_info("MSGID_GPS_CONFIG", 0, "GPS conf file:%s loading success\n", fileName.c_str());
        return true;
    }
    nyx_error("MSGID_GPS_CONFIG", 0, "GPS conf file:%s load failed\n", fileName.c_str());
    return false;


}

std::string GPSDevice::getValue(const std::string &key, bool optional)
{

    std::string data;
    if (mKeyfile)
    {
        gchar *value = g_key_file_get_string(mKeyfile, GPS_DEVICE_INFO, key.c_str(), NULL);
        if (!value)
        {
            if (!optional)
                nyx_error("MSGID_GPS_CONFIG", 0, "key:%s not present\n", key.c_str());
            return data;
        }
        data = value;
        g_free(value);
    }
    else
    {
        nyx_error("MSGID_GPS_CONFIG", 0, "GPS conf file not present\n");
    }

    return data;
}
