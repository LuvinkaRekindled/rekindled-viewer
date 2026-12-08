/**
 * @file rkdiskqueue.cpp
 * @brief See rkdiskqueue.h
 */
#include "linden_common.h"

#include "rkdiskqueue.h"
#include "llfile.h"
#include "rkreadahead.h"

#include <atomic>
#include <chrono>
#include <condition_variable>
#include <cstdlib>
#include <deque>
#include <mutex>
#include <thread>

namespace
{
    struct Queue
    {
        std::mutex mMutex;                      // the list
        std::condition_variable mWake;
        std::deque<std::function<void()> > mJobs;
        std::recursive_timed_mutex mRun;        // held while a job is taken and run: whoever holds it keeps the order (the writer, or a thread draining)
        std::thread::id mWriter;
        std::atomic<bool> mDirect{ false };
        std::atomic<unsigned long long> mRan{ 0 }, mLongestWaitUs{ 0 };
    };

    // runs the next queued job; the caller holds mRun
    bool run_next(Queue& q)
    {
        std::function<void()> job;
        {
            std::lock_guard<std::mutex> lock(q.mMutex);
            if (q.mJobs.empty())
            {
                return false;
            }
            job.swap(q.mJobs.front());
            q.mJobs.pop_front();
        }
        try
        {
            job();
        }
        catch (...)
        {
            // a write that threw is lost; the writer goes on
        }
        ++q.mRan;
        return true;
    }

    void writer(Queue* q)
    {
        for (;;)
        {
            {
                std::unique_lock<std::mutex> lock(q->mMutex);
                q->mWake.wait(lock, [q]() { return !q->mJobs.empty(); });
            }
            std::lock_guard<std::recursive_timed_mutex> run(q->mRun);
            run_next(*q);
        }
    }

    std::atomic<Queue*> sMade{ nullptr };       // set once the queue exists: the crash path must not be what creates it

    Queue& queue()
    {
        // never destroyed: the log is written until the very end
        static Queue* instance = []()
        {
            Queue* q = new Queue;
            std::thread thread(writer, q);
            q->mWriter = thread.get_id();
            thread.detach();
            std::atexit([]() { RKDiskQueue::goDirect(); });     // an exit that skips the viewer's own shutdown still writes everything
            sMade = q;
            return q;
        }();
        return *instance;
    }

    // runs what is queued on this thread, after the job the writer is in has finished; gives up if that does not happen in time
    void run_here(Queue& q, std::chrono::milliseconds patience)
    {
        if (std::this_thread::get_id() == q.mWriter)
        {
            return;
        }
        std::unique_lock<std::recursive_timed_mutex> run(q.mRun, std::defer_lock);
        if (!run.try_lock_for(patience))
        {
            return;
        }
        while (run_next(q))
        {
        }
    }
}

void RKDiskQueue::post(std::function<void()> job)
{
    Queue& q = queue();
    if (q.mDirect)
    {
        std::lock_guard<std::recursive_timed_mutex> run(q.mRun);
        while (run_next(q))
        {
        }
        job();
        return;
    }
    {
        std::lock_guard<std::mutex> lock(q.mMutex);
        q.mJobs.push_back(std::move(job));
    }
    q.mWake.notify_one();
}

void RKDiskQueue::append(const std::string& path, std::string text)
{
    RKReadAhead::forget(path);
    post([path, text = std::move(text)]()
    {
        llofstream file(path.c_str(), std::ios_base::app);
        if (!file.is_open())
        {
            LL_WARNS("DiskQueue") << "could not open " << path << LL_ENDL;
            return;
        }
        file << text;
    });
}

void RKDiskQueue::replace(const std::string& path, std::string text, bool text_mode)
{
    RKReadAhead::forget(path);
    post([path, text_mode, text = std::move(text)]()
    {
        const std::string copy = path + ".new";
        LLFILE* fp = LLFile::fopen(copy, text_mode ? "w" : "wb");
        if (!fp)
        {
            LL_WARNS("DiskQueue") << "could not open " << copy << LL_ENDL;
            return;
        }
        const bool written = text.empty() || fwrite(text.data(), 1, text.size(), fp) == text.size();
        const bool closed = fclose(fp) == 0;
        if (!written || !closed || LLFile::rename(copy, path) != 0)
        {
            LL_WARNS("DiskQueue") << "could not replace " << path << LL_ENDL;
            LLFile::remove(copy);
        }
    });
}

void RKDiskQueue::drain()
{
    Queue& q = queue();
    const auto t0 = std::chrono::steady_clock::now();
    run_here(q, std::chrono::milliseconds(5000));
    const unsigned long long us = (unsigned long long)std::chrono::duration_cast<std::chrono::microseconds>(std::chrono::steady_clock::now() - t0).count();
    if (us > q.mLongestWaitUs)
    {
        q.mLongestWaitUs = us;
    }
}

void RKDiskQueue::crashDrain()
{
    Queue* made = sMade;
    if (!made)
    {
        return;
    }
    Queue& q = *made;
    // (a thread that failed inside post() holds the list's mutex: leave it alone)
    if (!q.mMutex.try_lock())
    {
        return;
    }
    q.mMutex.unlock();
    run_here(q, std::chrono::milliseconds(500));
}

void RKDiskQueue::goDirect()
{
    Queue& q = queue();
    q.mDirect = true;
    run_here(q, std::chrono::milliseconds(2000));
}

std::string RKDiskQueue::stats()
{
    Queue& q = queue();
    return std::to_string(q.mRan.load()) + " jobs run, longest drain wait " + std::to_string(q.mLongestWaitUs.load()) + " us";
}
