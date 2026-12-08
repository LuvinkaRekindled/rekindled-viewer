/**
 * @file rkfilestamp.h
 * @brief Whether a watched file is there and when it was written, looked up on a background thread (doc/vulkan/PLAN-file-loading-off-main.md, section 7).
 */
#ifndef RK_RKFILESTAMP_H
#define RK_RKFILESTAMP_H

#include <memory>
#include <mutex>
#include <string>

#include "linden_common.h"
#include "llfile.h"
#include "workqueue.h"

class RKFileStamp
{
public:
    // For a caller that asks every so often: true when the look that the call before started has answered (exists, written: the file's write time). Each call starts the next
    // look unless one is still under way
    bool poll(const std::string& path, bool& exists, time_t& written)
    {
        bool answered = false;
        bool start = false;
        {
            std::lock_guard<std::mutex> lock(mState->mMutex);
            if (mState->mAnswered)
            {
                answered = true;
                exists = mState->mExists;
                written = mState->mWritten;
                mState->mAnswered = false;
            }
            if (!mState->mLooking)
            {
                mState->mLooking = true;
                start = true;
            }
        }
        if (start)
        {
            std::shared_ptr<State> state = mState;       // (the look may outlive the watcher)
            auto look = [state, path]()
            {
                llstat data;
                const bool there = LLFile::stat(path, &data) == 0;
                std::lock_guard<std::mutex> lock(state->mMutex);
                state->mLooking = false;
                state->mAnswered = true;
                state->mExists = there;
                state->mWritten = there ? data.st_mtime : 0;
            };
            LL::WorkQueue::ptr_t queue = LL::WorkQueue::getInstance("General");
            if (!queue || !queue->post(look))
            {
                look();     // no pool: answered at the next call
            }
        }
        return answered;
    }

private:
    struct State
    {
        std::mutex mMutex;
        bool mLooking = false;
        bool mAnswered = false;
        bool mExists = false;
        time_t mWritten = 0;
    };
    std::shared_ptr<State> mState = std::make_shared<State>();
};

#endif // RK_RKFILESTAMP_H
