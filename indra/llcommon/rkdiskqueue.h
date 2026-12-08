/**
 * @file rkdiskqueue.h
 * @brief One writer thread for disk work the calling thread should not wait for (doc/vulkan/PLAN-file-loading-off-main.md, "W").
 *
 * Jobs run one at a time in the order they were posted, so writes to one file stay in order. A job gets finished bytes, never live data of another thread.
 */
#ifndef RK_RKDISKQUEUE_H
#define RK_RKDISKQUEUE_H

#include <functional>
#include <sstream>
#include <string>

#include "linden_common.h"

namespace RKDiskQueue
{
    // any thread; the job runs on the writer thread (on the caller after goDirect)
    LL_COMMON_API void post(std::function<void()> job);

    // adds text to the end of a file (text mode)
    LL_COMMON_API void append(const std::string& path, std::string text);

    // writes a copy and swaps it in: the file is the new text or what it was. text_mode: line ends as the platform's text files have them
    LL_COMMON_API void replace(const std::string& path, std::string text, bool text_mode = false);

    // returns when everything posted before the call has run: for a reader of a file that was written through the queue, and before a file is closed
    LL_COMMON_API void drain();

    // from a failing thread: writes out what is queued if that can be done without hanging
    LL_COMMON_API void crashDrain();

    // from now on post() runs the job on the calling thread (a fatal error, the end of the program)
    LL_COMMON_API void goDirect();

    // jobs run and the longest a drain waited, for the diagnostic line
    LL_COMMON_API std::string stats();
}

// a text file written whole through the queue, in place of an llofstream: fill it as a stream; it is swapped in when closed or destroyed.
// A failure to write is logged by the queue; is_open() only says that there is a path. Whoever reads such a file calls RKDiskQueue::drain() first
class RKQueuedFile : public std::ostringstream
{
public:
    RKQueuedFile() {}
    explicit RKQueuedFile(const std::string& path) : mPath(path) {}
    ~RKQueuedFile() { close(); }
    void open(const std::string& path) { mPath = path; }
    bool is_open() const { return !mPath.empty(); }
    void close()
    {
        if (!mPath.empty())
        {
            RKDiskQueue::replace(mPath, str(), true);
            mPath.clear();
        }
    }
private:
    std::string mPath;
};

#endif // RK_RKDISKQUEUE_H
