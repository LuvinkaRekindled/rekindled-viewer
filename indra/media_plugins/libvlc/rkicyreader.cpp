/**
 * @file rkicyreader.cpp
 * @brief Reads an https radio stream together with its song titles, for the VLC media plugin
 *
 * $LicenseInfo:firstyear=2026&license=viewerlgpl$
 * Rekindled Viewer Source Code
 *
 * This library is free software; you can redistribute it and/or
 * modify it under the terms of the GNU Lesser General Public
 * License as published by the Free Software Foundation;
 * version 2.1 of the License only.
 * $/LicenseInfo$
 */

#include "linden_common.h"

#include "rkicyreader.h"

#include <curl/curl.h>

#include <algorithm>
#include <chrono>
#include <cstdlib>
#include <cstring>

namespace
{
    constexpr size_t MAX_BUFFERED = 1024 * 1024;   // audio downloaded ahead of the player; the connection waits when it is full
    // How long a station has to answer before LibVLC is left to open it. Some take 8 seconds now and then; the viewer declares a plugin locked up after 15
    constexpr int ANSWER_SECONDS = 12;

    // Titles come in whatever the station's software writes: UTF-8, or else one byte per letter (Latin-1)
    bool isUtf8(const std::string& text)
    {
        size_t i = 0;
        while (i < text.size())
        {
            const unsigned char c = (unsigned char)text[i];
            const int more = c < 0x80 ? 0 : (c & 0xE0) == 0xC0 ? 1 : (c & 0xF0) == 0xE0 ? 2 : (c & 0xF8) == 0xF0 ? 3 : -1;
            if (more < 0 || i + more >= text.size())
            {
                return false;
            }
            for (int k = 1; k <= more; ++k)
            {
                if (((unsigned char)text[i + k] & 0xC0) != 0x80)
                {
                    return false;
                }
            }
            i += 1 + more;
        }
        return true;
    }

    std::string latin1ToUtf8(const std::string& text)
    {
        std::string result;
        for (const char ch : text)
        {
            const unsigned char c = (unsigned char)ch;
            if (c < 0x80)
            {
                result += ch;
            }
            else
            {
                result += (char)(0xC0 | (c >> 6));
                result += (char)(0x80 | (c & 0x3F));
            }
        }
        return result;
    }

    // curl calls this about once a second even while nothing arrives: the way out of a quiet connection
    int stopAsked(void* stop, curl_off_t, curl_off_t, curl_off_t, curl_off_t)
    {
        return static_cast<std::atomic<bool>*>(stop)->load() ? 1 : 0;
    }
}

RKIcyReader::RKIcyReader(const std::string& url, const std::string& ca_file)
:   mURL(url),
    mCAFile(ca_file)
{
}

RKIcyReader::~RKIcyReader()
{
    stop();
}

bool RKIcyReader::start()
{
    stop();

    {
        std::lock_guard<std::mutex> lock(mMutex);
        mState = State::CONNECTING;
        mChunks.clear();
        mTitles.clear();
        mFrontUsed = mBuffered = 0;
        mWritten = mHandedOut = 0;
    }
    mStatus = 0;
    mMetaInt = mAudioLeft = 0;
    mBlockLeft = -1;
    mBlock.clear();
    mStop = false;
    mThread = std::thread(&RKIcyReader::run, this);

    bool streaming = false;
    {
        std::unique_lock<std::mutex> lock(mMutex);
        mChanged.wait_for(lock, std::chrono::seconds(ANSWER_SECONDS), [this] { return mState != State::CONNECTING; });
        streaming = mState == State::STREAMING;
    }
    if (!streaming)
    {
        stop();
    }
    return streaming;
}

void RKIcyReader::stop()
{
    {
        std::lock_guard<std::mutex> lock(mMutex);
        mStop = true;
    }
    mChanged.notify_all();
    if (mThread.joinable())
    {
        mThread.join();
    }
}

bool RKIcyReader::isStreaming()
{
    std::lock_guard<std::mutex> lock(mMutex);
    return mState == State::STREAMING && !mStop;
}

void RKIcyReader::run()
{
    if (CURL* curl = curl_easy_init())
    {
        curl_slist* headers = curl_slist_append(nullptr, "Icy-MetaData: 1");
        curl_slist* aliases = curl_slist_append(nullptr, "ICY 200 OK");     // old station software answers with this
        curl_easy_setopt(curl, CURLOPT_URL, mURL.c_str());
        curl_easy_setopt(curl, CURLOPT_USERAGENT, "LibVLC/3.0.21");
        curl_easy_setopt(curl, CURLOPT_HTTPHEADER, headers);
        curl_easy_setopt(curl, CURLOPT_HTTP200ALIASES, aliases);
        curl_easy_setopt(curl, CURLOPT_FOLLOWLOCATION, 1L);
        curl_easy_setopt(curl, CURLOPT_MAXREDIRS, 5L);
        curl_easy_setopt(curl, CURLOPT_CAINFO, mCAFile.c_str());            // the server's certificate is checked against the viewer's own list
        curl_easy_setopt(curl, CURLOPT_SSL_VERIFYPEER, 1L);
        curl_easy_setopt(curl, CURLOPT_SSL_VERIFYHOST, 2L);
        curl_easy_setopt(curl, CURLOPT_CONNECTTIMEOUT, 5L);
        curl_easy_setopt(curl, CURLOPT_NOSIGNAL, 1L);
        curl_easy_setopt(curl, CURLOPT_HEADERFUNCTION, &RKIcyReader::onHeader);
        curl_easy_setopt(curl, CURLOPT_HEADERDATA, this);
        curl_easy_setopt(curl, CURLOPT_WRITEFUNCTION, &RKIcyReader::onBody);
        curl_easy_setopt(curl, CURLOPT_WRITEDATA, this);
        curl_easy_setopt(curl, CURLOPT_XFERINFOFUNCTION, &stopAsked);
        curl_easy_setopt(curl, CURLOPT_XFERINFODATA, &mStop);
        curl_easy_setopt(curl, CURLOPT_NOPROGRESS, 0L);
        curl_easy_perform(curl);
        curl_easy_cleanup(curl);
        curl_slist_free_all(headers);
        curl_slist_free_all(aliases);
    }

    {
        std::lock_guard<std::mutex> lock(mMutex);
        mState = State::ENDED;
    }
    mChanged.notify_all();
}

// static
size_t RKIcyReader::onHeader(char* data, size_t size, size_t count, void* self)
{
    const size_t len = size * count;
    return static_cast<RKIcyReader*>(self)->header(std::string(data, len)) ? len : 0;
}

// static
size_t RKIcyReader::onBody(char* data, size_t size, size_t count, void* self)
{
    const size_t len = size * count;
    return static_cast<RKIcyReader*>(self)->body(data, len) ? len : 0;
}

// One header line. False ends the connection.
bool RKIcyReader::header(const std::string& line)
{
    if (line.compare(0, 5, "HTTP/") == 0 || line.compare(0, 4, "ICY ") == 0)
    {
        // a new answer (the first, or the one behind a redirect)
        const size_t space = line.find(' ');
        mStatus = space == std::string::npos ? 0 : atoi(line.c_str() + space + 1);
        mMetaInt = 0;
    }
    else if (line == "\r\n" || line == "\n")
    {
        if (mStatus < 200 || (mStatus >= 300 && mStatus < 400))
        {
            return true;    // another answer follows
        }
        if (mStatus != 200 || mMetaInt == 0)
        {
            return false;   // no titles here: LibVLC opens the address itself
        }
        mAudioLeft = mMetaInt;
        {
            std::lock_guard<std::mutex> lock(mMutex);
            mState = State::STREAMING;
        }
        mChanged.notify_all();
    }
    else
    {
        static const char name[] = "icy-metaint:";
        constexpr size_t name_len = sizeof(name) - 1;
        if (line.size() > name_len)
        {
            std::string start = line.substr(0, name_len);
            std::transform(start.begin(), start.end(), start.begin(), [](char c) { return (char)tolower((unsigned char)c); });
            if (start == name)
            {
                const long value = atol(line.c_str() + name_len);
                mMetaInt = value > 0 ? (size_t)value : 0;
            }
        }
    }
    return true;
}

// The stream is metaint bytes of audio, one byte giving the length of the title block in sixteens, the block, and again
bool RKIcyReader::body(const char* data, size_t len)
{
    while (len > 0)
    {
        if (mAudioLeft > 0)
        {
            const size_t n = (std::min)(len, mAudioLeft);
            if (!pushAudio(data, n))
            {
                return false;
            }
            data += n;
            len -= n;
            mAudioLeft -= n;
        }
        else if (mBlockLeft < 0)
        {
            mBlockLeft = (int)(unsigned char)*data * 16;
            mBlock.clear();
            ++data;
            --len;
            if (mBlockLeft == 0)
            {
                mBlockLeft = -1;
                mAudioLeft = mMetaInt;
            }
        }
        else
        {
            const size_t n = (std::min)(len, (size_t)mBlockLeft);
            mBlock.append(data, n);
            data += n;
            len -= n;
            mBlockLeft -= (int)n;
            if (mBlockLeft == 0)
            {
                parseBlock();
                mBlockLeft = -1;
                mAudioLeft = mMetaInt;
            }
        }
    }
    return true;
}

bool RKIcyReader::pushAudio(const char* data, size_t len)
{
    {
        std::unique_lock<std::mutex> lock(mMutex);
        mChanged.wait(lock, [this] { return mStop || mBuffered < MAX_BUFFERED; });
        if (mStop)
        {
            return false;
        }
        mChunks.emplace_back(data, len);
        mBuffered += len;
        mWritten += len;
    }
    mChanged.notify_all();
    return true;
}

// "StreamTitle='Artist - Song';StreamUrl='...';", padded with zeros
void RKIcyReader::parseBlock()
{
    static const char key[] = "StreamTitle='";
    const std::string block(mBlock.c_str());        // up to the padding
    const size_t at = block.find(key);
    if (at == std::string::npos)
    {
        return;
    }
    const size_t first = at + sizeof(key) - 1;
    size_t last = block.find("';", first);          // a title may hold an apostrophe of its own
    if (last == std::string::npos)
    {
        last = block.rfind('\'');
    }
    if (last == std::string::npos || last < first)
    {
        return;
    }
    std::string title = block.substr(first, last - first);
    if (!isUtf8(title))
    {
        title = latin1ToUtf8(title);
    }
    std::lock_guard<std::mutex> lock(mMutex);
    mTitles.emplace_back(mWritten, title);
}

std::ptrdiff_t RKIcyReader::read(unsigned char* dest, size_t len)
{
    size_t done = 0;
    {
        std::unique_lock<std::mutex> lock(mMutex);
        mChanged.wait(lock, [this] { return mStop || mBuffered > 0 || mState == State::ENDED; });
        if (mStop)
        {
            return 0;
        }
        while (done < len && !mChunks.empty())
        {
            const std::string& chunk = mChunks.front();
            const size_t n = (std::min)(len - done, chunk.size() - mFrontUsed);
            memcpy(dest + done, chunk.data() + mFrontUsed, n);
            done += n;
            mFrontUsed += n;
            if (mFrontUsed == chunk.size())
            {
                mChunks.pop_front();
                mFrontUsed = 0;
            }
        }
        mBuffered -= done;
        mHandedOut += done;
    }
    mChanged.notify_all();
    return (std::ptrdiff_t)done;
}

bool RKIcyReader::takeTitle(std::string& title)
{
    std::lock_guard<std::mutex> lock(mMutex);
    bool found = false;
    while (!mTitles.empty() && mTitles.front().first <= mHandedOut)
    {
        title = mTitles.front().second;
        mTitles.pop_front();
        found = true;
    }
    return found;
}
