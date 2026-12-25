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

#include <glib-2.0/glib.h>
#include <sys/inotify.h>
#include <string>
#include <unistd.h>
#include <stdlib.h>

#include <nyx/module/nyx_log.h>

#include "parser_mock.h"

#ifndef _PARSER_INOTIFY_H_
#define _PARSER_INOTIFY_H_

class ParserInotify
{
public:
    ParserInotify(std::string dirPath, ParserMock *obj);
    ~ParserInotify();

    bool startWatch();
    void stopWatch();

private:
    std::string mDirPath;
    int mWatchDescriptor;
    int mFileDescriptor;
    GIOChannel *mChannel;
    uint mWatch;

    ParserMock *mParserMockObj;

    static gboolean watch_cb(GIOChannel *source, GIOCondition condition, gpointer data);
};

ParserInotify::ParserInotify(std::string dirPath, ParserMock* obj)
    : mDirPath(dirPath)
    , mWatchDescriptor(-1)
    , mFileDescriptor(-1)
    , mChannel(nullptr)
    , mWatch(0)
    , mParserMockObj(obj) {
}

ParserInotify::~ParserInotify() {
    stopWatch();
}

gboolean ParserInotify::watch_cb(GIOChannel *source, GIOCondition condition, gpointer data) {
    if (condition & (G_IO_NVAL | G_IO_ERR | G_IO_HUP))
        return FALSE;

    ParserInotify* parserInotifyObj = static_cast<ParserInotify*>(data);

    alignas(struct inotify_event) char buf [sizeof(struct inotify_event) + NAME_MAX + 1];
    gsize bytes_read;

    GIOStatus status = g_io_channel_read_chars(source, buf, sizeof(buf), &bytes_read, NULL);
    if (status != G_IO_STATUS_NORMAL)
        return FALSE;

    guint currentLen = 0;
    while (currentLen < bytes_read) {
        struct inotify_event* event = (struct inotify_event*) &buf[currentLen];
        char* fileName = nullptr;

        if (event->len)
            fileName = event->name;

        currentLen += sizeof(struct inotify_event) + event->len;

        if ((event->mask & IN_MODIFY) && fileName) {
            parserInotifyObj->mParserMockObj->parserWatchCb(fileName);
        }
    }

    return TRUE;
}

// Does nothing when it is watching already.
bool ParserInotify::startWatch() {
    if (mChannel)
        return true;

    mFileDescriptor = inotify_init1(IN_CLOEXEC | IN_NONBLOCK);

    if (mFileDescriptor < 0)
        return false;

    mWatchDescriptor = inotify_add_watch(mFileDescriptor, mDirPath.c_str(), IN_MODIFY);

    if (mWatchDescriptor < 0) {
        close(mFileDescriptor);
        mFileDescriptor = -1;
        return false;
    }

    mChannel = g_io_channel_unix_new(mFileDescriptor);

    // The channel owns the descriptor from here on.
    g_io_channel_set_close_on_unref(mChannel, TRUE);
    g_io_channel_set_encoding(mChannel, NULL, NULL);
    g_io_channel_set_buffered(mChannel, FALSE);

    mWatch = g_io_add_watch(mChannel, (GIOCondition)(G_IO_IN | G_IO_HUP | G_IO_NVAL | G_IO_ERR), watch_cb, this);

    return true;
}

void ParserInotify::stopWatch() {
    if (!mChannel)
        return;

    g_source_remove(mWatch);
    mWatch = 0;

    // Closes the descriptor, and with it the watch on the directory.
    g_io_channel_shutdown(mChannel, FALSE, NULL);
    g_io_channel_unref(mChannel);
    mChannel = nullptr;
    mWatchDescriptor = -1;
    mFileDescriptor = -1;
}

#endif //end _PARSER_INOTIFY_H_
