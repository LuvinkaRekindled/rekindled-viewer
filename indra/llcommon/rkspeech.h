/**
 * @file rkspeech.h
 * @brief Speech for people who use a screen reader.
 *
 * The viewer draws its own interface, so a screen reader cannot see it. This sends text to the reader (NVDA on
 * Windows, speech-dispatcher on Linux) or, when asked to, to the system voice, from a thread of its own, so a
 * slow reader never holds up drawing. No reader library is linked: each is loaded when needed and the
 * backend is simply not used when it is missing.
 *
 * Nothing spoken is ever written to the log, only which backend is in use and how many utterances.
 *
 * $LicenseInfo:firstyear=2026&license=viewerlgpl$
 * Copyright (C) 2026, Rekindled Viewer Project
 *
 * This library is free software; you can redistribute it and/or
 * modify it under the terms of the GNU Lesser General Public
 * License as published by the Free Software Foundation;
 * version 2.1 of the License only.
 *
 * This library is distributed in the hope that it will be useful,
 * but WITHOUT ANY WARRANTY; without even the implied warranty of
 * MERCHANTABILITY or FITNESS FOR A PARTICULAR PURPOSE.  See the GNU
 * Lesser General Public License for more details.
 * $/LicenseInfo$
 */

#ifndef RK_RKSPEECH_H
#define RK_RKSPEECH_H

#include "stdtypes.h"

#include <algorithm>
#include <atomic>
#include <string>

class RKSpeech
{
public:
    enum EMode
    {
        MODE_OFF = 0,       // never speak
        MODE_AUTO = 1,      // speak when a screen reader is found
        MODE_ALWAYS = 2     // speak even without one (system voice)
    };

    static RKSpeech& instance();

    // Main thread, at start-up and when the setting changes. Waits a moment for the first look at what is installed.
    void setMode(S32 mode);

    // True when text is being sent to something that speaks. Cheap enough to ask on every focus change.
    bool isActive() const { return mActive.load(std::memory_order_relaxed); }

    // Echo of what is typed: 0 never, 1 automatic, 2 always. Automatic echoes only when the viewer is speaking with the
    // system voice and no screen reader (which echoes typing by itself) is running.
    void setEchoMode(S32 mode) { mEchoMode.store(std::max((S32)0, std::min(mode, (S32)2))); }
    bool echoTyping() const
    {
        const S32 mode = mEchoMode.load(std::memory_order_relaxed);
        return isActive() && (mode == 2 || (mode == 1 && mEchoNeeded.load(std::memory_order_relaxed)));
    }

    // "Only read for": which kinds of speech are wanted, as the bits ONLY_CHAT, ONLY_NOTIFICATIONS and ONLY_WORLD. No bit
    // set means everything is read; with a bit set only those kinds are (see RKSpeechUI::say for the kinds that always are).
    enum OnlyFor : U32
    {
        ONLY_CHAT = 1,
        ONLY_NOTIFICATIONS = 2,
        ONLY_WORLD = 4
    };
    void setOnlyFor(U32 mask) { mOnlyFor.store(mask & 7u); }
    U32 onlyFor() const { return mOnlyFor.load(std::memory_order_relaxed); }

    // How fast the viewer's own voices speak, -10 (slowest) to 10 (fastest), 0 their normal speed. It applies to the Windows voice and to
    // speech-dispatcher; a screen reader that is driven (NVDA) keeps its own speed. Takes effect from the next thing said.
    void setRate(S32 rate) { mRate.store(std::max((S32)-10, std::min(rate, (S32)10))); }
    S32 rate() const { return mRate.load(std::memory_order_relaxed); }

    // interrupt: drop what is still waiting and cut off what is being said (unless it is the start-up greeting).
    void speak(const std::string& utf8, bool interrupt);

    // Stops talking at once and drops everything waiting, including the start-up greeting.
    void stop();

    // Says that speech is on. The greeting is not cut off for the next few seconds.
    void announce();

    // Stops the thread. Call once when the viewer quits.
    void shutdown();

private:
    RKSpeech();
    RKSpeech(const RKSpeech&) = delete;
    RKSpeech& operator=(const RKSpeech&) = delete;

    struct Impl;
    Impl* mImpl;
    std::atomic<bool> mActive;
    std::atomic<S32> mEchoMode;
    std::atomic<bool> mEchoNeeded;
    std::atomic<U32> mOnlyFor;
    std::atomic<S32> mRate;

    friend struct Impl;
};

#endif // RK_RKSPEECH_H
