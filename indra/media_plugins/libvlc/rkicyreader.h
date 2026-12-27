/**
 * @file rkicyreader.h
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

#ifndef RK_ICYREADER_H
#define RK_ICYREADER_H

#include <atomic>
#include <condition_variable>
#include <cstddef>
#include <cstdint>
#include <deque>
#include <mutex>
#include <string>
#include <thread>
#include <utility>

// A radio station sends the name of the song inside its stream, and only to a player that asks for it. LibVLC asks over http and never over https, so for https this class makes the
// one connection itself: it asks for the titles, takes them out, and hands the audio to LibVLC through libvlc_media_new_callbacks. A server that sends no titles is left to LibVLC.
class RKIcyReader
{
public:
    RKIcyReader(const std::string& url, const std::string& ca_file);
    ~RKIcyReader();

    // Connects. True when the server answered and sends titles; false for anything else, with nothing left running.
    bool start();
    // Ends the connection and wakes a read() that waits.
    void stop();
    bool isStreaming();
    // Waits for audio. Returns the number of bytes written to dest, 0 when the stream has ended.
    std::ptrdiff_t read(unsigned char* dest, size_t len);
    // True when the audio handed out has reached a new title.
    bool takeTitle(std::string& title);

private:
    enum class State { CONNECTING, STREAMING, ENDED };

    void run();
    static size_t onHeader(char* data, size_t size, size_t count, void* self);
    static size_t onBody(char* data, size_t size, size_t count, void* self);
    bool header(const std::string& line);
    bool body(const char* data, size_t len);
    bool pushAudio(const char* data, size_t len);
    void parseBlock();

    const std::string mURL;
    const std::string mCAFile;

    std::thread mThread;
    std::atomic<bool> mStop{ false };

    // shared between the connection's thread and the callers, under mMutex
    std::mutex mMutex;
    std::condition_variable mChanged;
    State mState{ State::ENDED };
    std::deque<std::string> mChunks;
    size_t mFrontUsed{ 0 };
    size_t mBuffered{ 0 };
    std::deque<std::pair<std::uint64_t, std::string>> mTitles;  // the audio position a title starts at, and the title
    std::uint64_t mWritten{ 0 };
    std::uint64_t mHandedOut{ 0 };

    // the connection's thread only
    int mStatus{ 0 };
    size_t mMetaInt{ 0 };
    size_t mAudioLeft{ 0 };
    int mBlockLeft{ -1 };               // bytes of the title block still to come, -1 when the next byte is its length
    std::string mBlock;
};

#endif // RK_ICYREADER_H
