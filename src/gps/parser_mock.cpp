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
 * *
 * * LICENSE@@@ */

/*
 * *******************************************************************/

#include <cstring>
#include <sys/stat.h>
#include <sys/time.h>
#include <thread>
#include <time.h>

#include <nyx/module/nyx_log.h>
#include "parser_thread_pool.h"
#include "gps_storage.h"
#include "parser_inotify.h"
#include "parser_interface.h"

const std::string nmea_file_path = GPS_MOCK_NMEA_DIR;
const std::string nmea_file_name = "gps.nmea";
const std::string nmea_complete_path = nmea_file_path + "/" + nmea_file_name;

ParserMock::ParserMock()
    : mSeekOffset(0)
    , mParserThreadPoolObj(nullptr)
    , mStopParser(false)
    , mParserRequested(false)
    , mParserInotifyObj(new ParserInotify(nmea_file_path, this))
{
}

ParserMock::~ParserMock()
{
    delete mParserInotifyObj;
    delete mParserThreadPoolObj.exchange(nullptr);
}

ParserMock *ParserMock::getInstance()
{
    static ParserMock parserMockObj;
    return &parserMockObj;
}

bool ParserMock::init()
{

    if(!isSourcePresent())
      return false;

    mStopParser = false;
    mParserRequested = true;

    return true;
}

// Ends the session: once this returns nothing of it runs any more. Parsing
// runs on another thread, and looks at mStopParser to let go of the session.
bool ParserMock::deinit()
{
    mStopParser = true;

    {
        std::lock_guard<std::mutex> lock(mSession);

        mParserRequested = false;
        mParserInotifyObj->stopWatch();
        delete mParserThreadPoolObj.exchange(nullptr);
        mSeekOffset = 0;
        Reset();
        ResetData();
    }

    SetGpsStatus(NYX_GPS_STATUS_SESSION_END);
    return true;
}

bool ParserMock::isMockEnabled()
{
    //check mock enabled or not
    GKeyFile *keyfile = load_conf_file(mock_conf_path_name);
    if (!keyfile)
    {
        nyx_error("MSGID_NMEA_PARSER_MOCK", 0, "mock config file loading failed");
        return false;
    }

    bool value = g_key_file_get_boolean(keyfile, GPS_MOCK_INFO, "MOCK", NULL);
    if (!value)
    {
        g_key_file_free(keyfile);
        return false;
    }

    g_key_file_free(keyfile);
    return true;
}

bool ParserMock::isSourcePresent()
{
    FILE *fp = fopen(nmea_complete_path.c_str(), "r");
    if (fp == nullptr)
    {
        nyx_error("MSGID_NMEA_PARSER_MOCK", 0, "Fun: %s, Line: %d Could not open file: %s \n", __FUNCTION__, __LINE__, nmea_complete_path.c_str());
        return false;
    }
    fclose(fp);
    fp = nullptr;
    return true;
}

bool ParserMock::createThreadPool()
{
    if (!mParserThreadPoolObj)
    {
        int latency, interval;
        latency = getMockLatency();
        interval = latency/2;

        mParserThreadPoolObj = new ParserThreadPool(1, interval);

        if(!mParserThreadPoolObj)
        {
          return false;
        }
        nyx_info("MSGID_NMEA_PARSER_MOCK", 0, "Created Mock ThreadPool with interval: %d \n", interval);
    }
    return true;
}

int ParserMock::getMockLatency()
{
    int latency;

    GKeyFile *keyfile = load_conf_file(mock_conf_path_name);
    if (!keyfile)
    {
        nyx_error("MSGID_NMEA_PARSER_MOCK", 0, "mock config file loading failed");
        return DEFAULT_LATENCY;
    }

    latency = g_key_file_get_integer(keyfile, GPS_MOCK_INFO, "LATENCY", NULL);

    if (latency <= 0)
    {
        nyx_info("MSGID_NMEA_PARSER_MOCK", 0, "config file latency not available so default latency:%d\n", DEFAULT_LATENCY);
        latency = DEFAULT_LATENCY;
    }

    g_key_file_free(keyfile);
    return latency;
}

bool ParserMock::startParsing()
{
    nyx_info("MSGID_NMEA_PARSER_MOCK", 0, "Fun: %s, Line: %d \n", __FUNCTION__, __LINE__);

    if (!isMockEnabled())
    {
        nyx_info("MSGID_NMEA_PARSER_MOCK", 0, "Mock is disabled\n");
        return false;
    }

    // Already stopped again, or the file is gone.
    if (!mParserRequested || !isSourcePresent())
        return false;

    SetGpsStatus(NYX_GPS_STATUS_SESSION_BEGIN);

    std::lock_guard<std::mutex> lock(mSession);

    if (!mParserRequested)
        return false;

    createThreadPool();

    // From before it is read, so that nothing written meanwhile is missed.
    mParserInotifyObj->startWatch();

    return playFile();
}

// Plays what was added to the file since the last time.
bool ParserMock::playFile()
{
    FILE *fp = fopen(nmea_complete_path.c_str(), "re");
    if (fp == nullptr)
    {
        nyx_error("MSGID_NMEA_PARSER_MOCK", 0, "Fun: %s, Line: %d Could not open file: %s \n", __FUNCTION__, __LINE__, nmea_complete_path.c_str());
        return false;
    }

    // Shorter than what was played: it was written anew.
    struct stat info;
    if (fstat(fileno(fp), &info) == 0 && info.st_size < mSeekOffset)
    {
        mSeekOffset = 0;
        Reset();
    }

    if (fseeko(fp, mSeekOffset, SEEK_SET) != 0)
    {
        fclose(fp);
        return false;
    }

    char pBuff[512];
    size_t nBytesRead = sizeof(pBuff);
    while (!mStopParser && nBytesRead == sizeof(pBuff))
    {
        nBytesRead = fread(pBuff, 1, sizeof(pBuff), fp);
        CNMEAParser::ProcessNMEABuffer(pBuff, nBytesRead);
        mSeekOffset += static_cast<off_t>(nBytesRead);
    }

    fclose(fp);
    return true;
}

// deinit(), which comes first, has already done all there is to do.
bool ParserMock::stopParsing()
{
    return true;
}

void ParserMock::parserWatchCb(const char *ident)
{
    if (ident && nmea_file_name == ident)
        startParsing();
}
