/**
 * @file rkreadahead.cpp
 * @brief Files read on a background thread before they are needed.
 */
#include "linden_common.h"

#include "rkreadahead.h"
#include "rkdiskqueue.h"
#include "workqueue.h"

#include <iterator>
#include <map>
#include <mutex>

namespace
{
    struct Entry
    {
        U32 mSerial = 0;        // a read that was asked for before the entry was dropped is not stored
        bool mDone = false;
        bool mFound = false;
        std::string mContent;
    };

    std::mutex sMutex;
    std::map<std::string, Entry> sEntries;
    std::string sKeptFolder;
    std::map<std::string, std::string> sKept;

    // one form for a path, however it was put together
    std::string kept_key(const std::string& path)
    {
        std::string key;
        key.reserve(path.size());
        for (char c : path)
        {
            if (c == '\\')
            {
                c = '/';
            }
            if (c == '/' && !key.empty() && key.back() == '/')
            {
                continue;
            }
#if LL_WINDOWS
            if (c >= 'A' && c <= 'Z')
            {
                c = c - 'A' + 'a';
            }
#endif
            key.push_back(c);
        }
        return key;
    }
    U32 sSerial = 0;
    S32 sPending = 0;

    bool read_file(const std::string& path, bool binary, std::string& content)
    {
        llifstream file(path.c_str(), binary ? (std::ios_base::in | std::ios_base::binary) : std::ios_base::in);
        if (!file.is_open())
        {
            return false;
        }
        content.assign(std::istreambuf_iterator<char>(file), std::istreambuf_iterator<char>());
        return true;
    }
}

void RKReadAhead::request(const std::string& path, bool binary)
{
    LL::WorkQueue::ptr_t queue = LL::WorkQueue::getInstance("General");
    if (path.empty() || !queue)
    {
        return;
    }
    U32 serial = 0;
    {
        std::lock_guard<std::mutex> lock(sMutex);
        Entry& entry = sEntries[path];
        entry = Entry();
        serial = entry.mSerial = ++sSerial;
        ++sPending;
    }
    const bool posted = queue->post([path, binary, serial]()
    {
        RKDiskQueue::drain(path);
        std::string content;
        const bool found = read_file(path, binary, content);
        std::lock_guard<std::mutex> lock(sMutex);
        --sPending;
        auto it = sEntries.find(path);
        if (it != sEntries.end() && it->second.mSerial == serial)
        {
            it->second.mDone = true;
            it->second.mFound = found;
            it->second.mContent = std::move(content);
        }
    });
    if (!posted)
    {
        std::lock_guard<std::mutex> lock(sMutex);
        --sPending;
        sEntries.erase(path);
    }
}

bool RKReadAhead::ready()
{
    std::lock_guard<std::mutex> lock(sMutex);
    return sPending == 0;
}

bool RKReadAhead::take(const std::string& path, std::string& content, bool& found)
{
    std::lock_guard<std::mutex> lock(sMutex);
    auto it = sEntries.find(path);
    if (it == sEntries.end())
    {
        return false;
    }
    const bool done = it->second.mDone;
    if (done)
    {
        found = it->second.mFound;
        content = std::move(it->second.mContent);
    }
    sEntries.erase(it);     // (not read yet: the caller reads it now, and the late result is not wanted)
    return done;
}

bool RKReadAhead::peek(const std::string& path, std::string& content, bool& found)
{
    std::lock_guard<std::mutex> lock(sMutex);
    auto it = sEntries.find(path);
    if (it == sEntries.end() || !it->second.mDone)
    {
        return false;
    }
    found = it->second.mFound;
    content = it->second.mContent;
    return true;
}

bool RKReadAhead::exists(const std::string& path)
{
    {
        std::lock_guard<std::mutex> lock(sMutex);
        auto it = sEntries.find(path);
        if (it != sEntries.end() && it->second.mDone)
        {
            return it->second.mFound;
        }
    }
    return LLFile::isfile(path);
}

void RKReadAhead::forget(const std::string& path)
{
    std::lock_guard<std::mutex> lock(sMutex);
    sEntries.erase(path);
}

void RKReadAhead::keepUnder(const std::string& folder)
{
    std::lock_guard<std::mutex> lock(sMutex);
    sKeptFolder = kept_key(folder);
    sKept.clear();
}

void RKReadAhead::keep(const std::string& path, std::string content)
{
    const std::string key = kept_key(path);
    std::lock_guard<std::mutex> lock(sMutex);
    if (!sKeptFolder.empty() && key.compare(0, sKeptFolder.size(), sKeptFolder) == 0)
    {
        sKept[key] = std::move(content);
    }
}

bool RKReadAhead::kept(const std::string& path, std::string& content)
{
    const std::string key = kept_key(path);
    std::lock_guard<std::mutex> lock(sMutex);
    auto it = sKept.find(key);
    if (it == sKept.end())
    {
        return false;
    }
    content = it->second;
    return true;
}

void RKReadAhead::dropKept()
{
    std::lock_guard<std::mutex> lock(sMutex);
    sKept.clear();
}
