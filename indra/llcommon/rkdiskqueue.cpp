/**
 * @file rkdiskqueue.cpp
 * @brief See rkdiskqueue.h
 */
#include "linden_common.h"

#include "rkdiskqueue.h"
#include "llfile.h"
#include "rkcachefile.h"
#include "rkreadahead.h"

#include <atomic>
#include <chrono>
#include <condition_variable>
#include <cstdlib>
#include <deque>
#include <mutex>
#include <thread>
#include <unordered_map>

namespace
{
    struct Queue
    {
        std::mutex mMutex;                      // the list
        std::condition_variable mWake;
        std::deque<std::pair<std::function<void()>, std::string> > mJobs;      // the job, and the file it writes (empty: none counted)
        std::unordered_map<std::string, unsigned> mFiles;       // the jobs queued or running of each file (mMutex)
        std::atomic<unsigned long long> mFileSkipped{ 0 }, mFileWaited{ 0 };       // drain(path) calls that returned at once, and that ran the queue
        std::recursive_timed_mutex mRun;        // held while a job is taken and run: whoever holds it keeps the order (the writer, or a thread draining)
        std::thread::id mWriter;
        std::atomic<bool> mDirect{ false };
        std::atomic<unsigned long long> mRan{ 0 }, mLongestWaitUs{ 0 };
    };

    // runs the next queued job; the caller holds mRun
    bool run_next(Queue& q)
    {
        std::function<void()> job;
        std::string file;
        {
            std::lock_guard<std::mutex> lock(q.mMutex);
            if (q.mJobs.empty())
            {
                return false;
            }
            job.swap(q.mJobs.front().first);
            file.swap(q.mJobs.front().second);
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
        if (!file.empty())
        {
            std::lock_guard<std::mutex> lock(q.mMutex);
            auto it = q.mFiles.find(file);
            if (it != q.mFiles.end() && --it->second == 0)
            {
                q.mFiles.erase(it);
            }
        }
        return true;
    }

    // a file's name for the count: one separator, no doubles, no case (two files taken for one only makes a reader wait)
    std::string file_key(const std::string& path)
    {
        std::string key;
        key.reserve(path.size());
        for (char c : path)
        {
            c = c == '\\' ? '/' : (c >= 'A' && c <= 'Z') ? (char)(c - 'A' + 'a') : c;
            if (c != '/' || key.empty() || key.back() != '/')
            {
                key.push_back(c);
            }
        }
        return key;
    }

    bool has_jobs(Queue& q, const std::string& file)
    {
        std::lock_guard<std::mutex> lock(q.mMutex);
        return q.mFiles.find(file) != q.mFiles.end();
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

    // puts a finished copy in a file's place. Windows refuses the rename while anything has the file open (a reader of ours, a virus scanner): a few tries, then the
    // text is written into the file itself; if that fails too the copy is left beside it
    void swap_in(const std::string& copy, const std::string& path)
    {
        for (int tries = 0; tries < 5; ++tries)
        {
            if (LLFile::rename(copy, path) == 0)
            {
                return;
            }
            std::this_thread::sleep_for(std::chrono::milliseconds(20));
        }
        if (LLFile::copy(copy, path))
        {
            LL_WARNS("DiskQueue") << "could not rename onto " << path << ", wrote into it instead" << LL_ENDL;
            LLFile::remove(copy);
            return;
        }
        LL_WARNS("DiskQueue") << "could not replace " << path << ", the new text is in " << copy << LL_ENDL;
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

    // runs what is queued on this thread, after the job the writer is in has finished; gives up if that does not happen in time. file: only until that file has no job left
    void run_here(Queue& q, std::chrono::milliseconds patience, const std::string* file = nullptr)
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
        while ((!file || has_jobs(q, *file)) && run_next(q))
        {
        }
    }

    // queues a job; file: the one it writes, counted until it has run (empty: none). In direct mode the job runs here and is not counted
    void post_for(std::string file, std::function<void()> job)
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
            if (!file.empty())
            {
                ++q.mFiles[file];
            }
            q.mJobs.emplace_back(std::move(job), std::move(file));
        }
        q.mWake.notify_one();
    }
}

void RKDiskQueue::post(std::function<void()> job)
{
    post_for(std::string(), std::move(job));
}

void RKDiskQueue::append(const std::string& path, std::string text)
{
    RKReadAhead::forget(path);
    post_for(file_key(path), [path, text = std::move(text)]()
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
    post_for(file_key(path), [path, text_mode, text = std::move(text)]()
    {
        // 2026-12-19: a name of its own (rk_cache_tmp_name): two viewers can save the same file (settings.xml) at the same moment, and a fixed ".new" had both write into one copy
        const std::string copy = rk_cache_tmp_name(path);
        LLFILE* fp = LLFile::fopen(copy, text_mode ? "w" : "wb");
        if (!fp)
        {
            LL_WARNS("DiskQueue") << "could not open " << copy << LL_ENDL;
            return;
        }
        const bool written = text.empty() || fwrite(text.data(), 1, text.size(), fp) == text.size();
        const bool closed = fclose(fp) == 0;
        if (!written || !closed)
        {
            LL_WARNS("DiskQueue") << "could not write " << copy << LL_ENDL;
            LLFile::remove(copy);
            return;
        }
        swap_in(copy, path);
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

void RKDiskQueue::drain(const std::string& path)
{
    Queue& q = queue();
    const std::string file = file_key(path);
    if (!has_jobs(q, file))
    {
        ++q.mFileSkipped;
        return;
    }
    ++q.mFileWaited;
    const auto t0 = std::chrono::steady_clock::now();
    run_here(q, std::chrono::milliseconds(5000), &file);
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
    return std::to_string(q.mRan.load()) + " jobs run, longest drain wait " + std::to_string(q.mLongestWaitUs.load()) + " us, one-file drains " + std::to_string(q.mFileSkipped.load())
        + " returned at once and " + std::to_string(q.mFileWaited.load()) + " ran the queue";
}
