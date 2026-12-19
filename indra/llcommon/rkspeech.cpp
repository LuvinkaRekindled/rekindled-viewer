/**
 * @file rkspeech.cpp
 * @brief Speech for people who use a screen reader.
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

#include "linden_common.h"

#include "rkspeech.h"

#include <chrono>
#include <condition_variable>
#include <deque>
#include <memory>
#include <mutex>
#include <thread>

#if LL_WINDOWS
#include <windows.h>
#include <sapi.h>
#include <tlhelp32.h>
#else
#include <dirent.h>
#include <dlfcn.h>
#include <stdio.h>
#include <string.h>
#endif

namespace
{
    typedef std::chrono::steady_clock Clock;

    struct Utterance
    {
        std::string text;
        bool interrupt;
    };

    // One way of speaking. Only the worker thread touches these.
    class Backend
    {
    public:
        virtual ~Backend() {}
        virtual const char* name() const = 0;
        virtual bool speak(const std::string& utf8, bool interrupt) = 0;   // false: it has gone away
        virtual bool stillThere() { return true; }
        virtual bool isFallback() const { return false; }                  // the system voice, used when the real reader cannot be driven
        virtual void setRate(S32 /*rate, -10 slowest to 10 fastest*/) {}   // only the viewer's own voices have a speed of their own; a screen reader keeps its own
    };

    // Plain text only: no control characters, no newlines, not too long.
    std::string cleanText(const std::string& in)
    {
        std::string out;
        out.reserve(in.size());
        for (unsigned char c : in)
        {
            out.push_back(c < 0x20 ? ' ' : (char)c);
        }
        if (out.size() > 1200)
        {
            out.resize(1200);
        }
        return out;
    }

#if LL_WINDOWS
    std::wstring toWide(const std::string& utf8)
    {
        if (utf8.empty())
        {
            return std::wstring();
        }
        int n = MultiByteToWideChar(CP_UTF8, 0, utf8.data(), (int)utf8.size(), nullptr, 0);
        std::wstring w(n > 0 ? n : 0, L'\0');
        if (n > 0)
        {
            MultiByteToWideChar(CP_UTF8, 0, utf8.data(), (int)utf8.size(), &w[0], n);
        }
        return w;
    }

    // NVDA: its controller client library sits next to the viewer; it is loaded once and only used when NVDA runs.
    typedef unsigned long (__stdcall *nvda_speak_fn)(const wchar_t*);
    typedef unsigned long (__stdcall *nvda_void_fn)();

    struct NvdaLib
    {
        bool tried = false;
        HMODULE dll = nullptr;
        nvda_speak_fn speakText = nullptr;
        nvda_void_fn cancelSpeech = nullptr;
        nvda_void_fn testIfRunning = nullptr;
    };

    NvdaLib& nvdaLib()
    {
        static NvdaLib lib;
        if (!lib.tried)
        {
            lib.tried = true;
            wchar_t path[MAX_PATH] = {};
            DWORD n = GetModuleFileNameW(nullptr, path, MAX_PATH);
            if (n > 0 && n < MAX_PATH)
            {
                std::wstring dir(path, n);
                size_t slash = dir.find_last_of(L"\\/");
                dir.resize(slash == std::wstring::npos ? 0 : slash + 1);
                const wchar_t* names[] = { L"nvdaControllerClient64.dll", L"nvdaControllerClient.dll" };
                for (const wchar_t* name : names)
                {
                    lib.dll = LoadLibraryW((dir + name).c_str());
                    if (lib.dll)
                    {
                        break;
                    }
                }
            }
            if (lib.dll)
            {
                lib.speakText = (nvda_speak_fn)GetProcAddress(lib.dll, "nvdaController_speakText");
                lib.cancelSpeech = (nvda_void_fn)GetProcAddress(lib.dll, "nvdaController_cancelSpeech");
                lib.testIfRunning = (nvda_void_fn)GetProcAddress(lib.dll, "nvdaController_testIfRunning");
                if (!lib.speakText || !lib.cancelSpeech || !lib.testIfRunning)
                {
                    FreeLibrary(lib.dll);
                    lib.dll = nullptr;
                }
            }
            LL_INFOS("RKSpeech") << "NVDA controller library: " << (lib.dll ? "found" : "not found") << LL_ENDL;
        }
        return lib;
    }

    class NvdaBackend : public Backend
    {
    public:
        static bool available()
        {
            NvdaLib& lib = nvdaLib();
            return lib.dll && lib.testIfRunning() == 0;
        }
        const char* name() const override { return "NVDA"; }
        bool stillThere() override { return available(); }
        bool speak(const std::string& utf8, bool interrupt) override
        {
            NvdaLib& lib = nvdaLib();
            if (interrupt)
            {
                lib.cancelSpeech();
            }
            std::wstring w = toWide(utf8);
            return lib.speakText(w.c_str()) == 0;
        }
    };

    // The voice that comes with Windows (SAPI), for "always" and for a reader that cannot be driven.
    class SapiBackend : public Backend
    {
    public:
        static std::unique_ptr<Backend> create()
        {
            ISpVoice* voice = nullptr;
            HRESULT hr = CoCreateInstance(__uuidof(SpVoice), nullptr, CLSCTX_ALL, __uuidof(ISpVoice), (void**)&voice);
            if (FAILED(hr) || !voice)
            {
                return nullptr;
            }
            return std::unique_ptr<Backend>(new SapiBackend(voice));
        }
        ~SapiBackend() override
        {
            mVoice->WaitUntilDone(1500);    // let what is being said finish, such as "speech off"
            mVoice->Release();
        }
        const char* name() const override { return "Windows voice"; }
        bool isFallback() const override { return true; }
        bool speak(const std::string& utf8, bool interrupt) override
        {
            std::wstring w = toWide(utf8);
            DWORD flags = SPF_ASYNC | SPF_IS_NOT_XML | (interrupt ? SPF_PURGEBEFORESPEAK : 0);
            return SUCCEEDED(mVoice->Speak(w.c_str(), flags, nullptr));
        }
        void setRate(S32 rate) override { mVoice->SetRate((long)rate); }       // SAPI: -10 to 10
    private:
        explicit SapiBackend(ISpVoice* voice) : mVoice(voice) {}
        ISpVoice* mVoice;
    };

    bool screenReaderFlag()
    {
        BOOL on = FALSE;
        return SystemParametersInfoW(SPI_GETSCREENREADER, 0, &on, 0) && on;
    }

    // Narrator sets no flag and has no speak call, so it is found by its process
    bool narratorRunning()
    {
        HANDLE snapshot = CreateToolhelp32Snapshot(TH32CS_SNAPPROCESS, 0);
        if (snapshot == INVALID_HANDLE_VALUE)
        {
            return false;
        }
        PROCESSENTRY32W entry = {};
        entry.dwSize = sizeof(entry);
        bool found = false;
        if (Process32FirstW(snapshot, &entry))
        {
            do
            {
                if (_wcsicmp(entry.szExeFile, L"Narrator.exe") == 0)
                {
                    found = true;
                    break;
                }
            } while (Process32NextW(snapshot, &entry));
        }
        CloseHandle(snapshot);
        return found;
    }

    std::unique_ptr<Backend> chooseBackend(S32 mode, bool& reader_seen)
    {
        reader_seen = false;
        if (NvdaBackend::available())
        {
            reader_seen = true;
            return std::unique_ptr<Backend>(new NvdaBackend());
        }
        const bool flag = screenReaderFlag();
        reader_seen = flag;
        if (mode == RKSpeech::MODE_ALWAYS || (mode == RKSpeech::MODE_AUTO && flag))
        {
            return SapiBackend::create();
        }
        return nullptr;
    }
#else
    // speech-dispatcher: the client library is loaded when needed.
    class SpeechdBackend : public Backend
    {
    public:
        static std::unique_ptr<Backend> create(bool fallback)
        {
            void* lib = dlopen("libspeechd.so.2", RTLD_NOW);
            if (!lib)
            {
                return nullptr;
            }
            std::unique_ptr<SpeechdBackend> b(new SpeechdBackend(lib));
            b->mFallback = fallback;
            b->mOpen = (open_fn)dlsym(lib, "spd_open");
            b->mSay = (say_fn)dlsym(lib, "spd_say");
            b->mCancel = (cancel_fn)dlsym(lib, "spd_cancel");
            b->mSetRate = (set_rate_fn)dlsym(lib, "spd_set_voice_rate");        // optional: without it the voice keeps its own speed
            b->mClose = (close_fn)dlsym(lib, "spd_close");
            if (!b->mOpen || !b->mSay || !b->mCancel || !b->mClose)
            {
                return nullptr;
            }
            b->mConn = b->mOpen("Rekindled", "main", nullptr, 0 /* SPD_MODE_SINGLE */);
            if (!b->mConn)
            {
                return nullptr;
            }
            return std::unique_ptr<Backend>(b.release());
        }
        ~SpeechdBackend() override
        {
            if (mConn && mClose)
            {
                mClose(mConn);
            }
            if (mLib)
            {
                dlclose(mLib);
            }
        }
        const char* name() const override { return "speech-dispatcher"; }
        bool isFallback() const override { return mFallback; }      // no screen reader is running: the viewer's own voice
        bool speak(const std::string& utf8, bool interrupt) override
        {
            if (interrupt)
            {
                mCancel(mConn);
            }
            return mSay(mConn, 2 /* SPD_MESSAGE */, utf8.c_str()) >= 0;
        }
        void setRate(S32 rate) override
        {
            if (mSetRate)
            {
                mSetRate(mConn, rate * 10);     // speech-dispatcher: -100 to 100
            }
        }
    private:
        typedef int (*set_rate_fn)(void*, int);
        typedef void* (*open_fn)(const char*, const char*, const char*, int);
        typedef int (*say_fn)(void*, int, const char*);
        typedef int (*cancel_fn)(void*);
        typedef void (*close_fn)(void*);
        explicit SpeechdBackend(void* lib) : mLib(lib) {}
        void* mLib;
        bool mFallback = false;
        void* mConn = nullptr;
        open_fn mOpen = nullptr;
        say_fn mSay = nullptr;
        cancel_fn mCancel = nullptr;
        set_rate_fn mSetRate = nullptr;
        close_fn mClose = nullptr;
    };

    // Orca is a python program: its process name is "orca"
    bool orcaRunning()
    {
        DIR* proc = opendir("/proc");
        if (!proc)
        {
            return false;
        }
        bool found = false;
        while (struct dirent* e = readdir(proc))
        {
            if (e->d_name[0] < '0' || e->d_name[0] > '9')
            {
                continue;
            }
            const std::string path = std::string("/proc/") + e->d_name + "/comm";
            if (FILE* f = fopen(path.c_str(), "r"))
            {
                char comm[32] = {};
                if (fgets(comm, sizeof(comm), f) && strncmp(comm, "orca", 4) == 0)
                {
                    found = true;
                }
                fclose(f);
                if (found)
                {
                    break;
                }
            }
        }
        closedir(proc);
        return found;
    }

    std::unique_ptr<Backend> chooseBackend(S32 mode, bool& reader_seen)
    {
        reader_seen = orcaRunning();
        if (mode == RKSpeech::MODE_ALWAYS || reader_seen)
        {
            return SpeechdBackend::create(!reader_seen);
        }
        return nullptr;
    }
#endif
}

struct RKSpeech::Impl
{
    explicit Impl(RKSpeech* owner) : mOwner(owner) {}

    RKSpeech* mOwner;
    std::mutex mMutex;
    std::condition_variable mCv;
    std::deque<Utterance> mQueue;
    std::thread mThread;
    bool mQuit = false;
    bool mStarted = false;
    U64 mProbeRequested = 0;
    U64 mProbeDone = 0;
    Clock::time_point mProtectUntil;                 // an interrupt does not cut off speech before this
    std::atomic<S32> mMode{MODE_OFF};

    // worker thread only
    std::unique_ptr<Backend> mBackend;
    S32 mAppliedRate = 99;      // the speed last given to the backend (99: none yet, so the next utterance sets it)
    std::string mLastReport;
    U64 mSpoken = 0;
    bool mLoggedUnreachable = false;

    void start()
    {
        if (!mStarted)
        {
            mStarted = true;
            mThread = std::thread([this] { run(); });
        }
    }

    void report(const char* what)
    {
        if (mLastReport != what)
        {
            mLastReport = what;
            LL_INFOS("RKSpeech") << "speech: " << what << LL_ENDL;
        }
    }

    // Looks at what is installed and running, and keeps or changes the backend.
    void probe()
    {
        const S32 mode = mMode.load();
        if (mode == MODE_OFF)
        {
            mBackend.reset();
            mOwner->mActive.store(false);
            report("off");
            return;
        }
        if (mBackend && mBackend->stillThere() && !mBackend->isFallback())
        {
            mOwner->mEchoNeeded.store(false);   // a real reader that is still there echoes typing itself
            return;
        }
        bool reader_seen = false;
        std::unique_ptr<Backend> found = chooseBackend(mode, reader_seen);
        if (found && mBackend && mBackend->isFallback() && found->isFallback())
        {
            // the system voice is already in use: keep it (replacing it would wait for what it is saying)
        }
        else if (found)
        {
            mBackend = std::move(found);
            mAppliedRate = 99;
        }
        else if (mBackend && !mBackend->stillThere())
        {
            mBackend.reset();
        }
        mOwner->mActive.store(mBackend != nullptr);
        {
            // typing is echoed by the viewer only when its own voice is speaking and no screen reader is
            bool echo = mBackend && mBackend->isFallback();
#if LL_WINDOWS
            echo = echo && !narratorRunning();
#endif
            mOwner->mEchoNeeded.store(echo);
        }
        if (mBackend)
        {
            std::string what = std::string("using ") + mBackend->name() + (mBackend->isFallback() && reader_seen ? " (a screen reader is running but cannot be driven)" : "");
            report(what.c_str());
        }
        else
        {
            report(reader_seen ? "a screen reader is running but nothing could be reached" : "waiting for a screen reader");
        }
    }

    void deliver(const Utterance& u)
    {
        if (!mBackend)
        {
            return;
        }
        bool cut = false;
        {
            std::lock_guard<std::mutex> lock(mMutex);
            cut = u.interrupt && Clock::now() >= mProtectUntil;
        }
        const S32 rate = mOwner->mRate.load(std::memory_order_relaxed);
        if (rate != mAppliedRate)
        {
            mBackend->setRate(rate);
            mAppliedRate = rate;
        }
        if (mBackend->speak(u.text, cut))
        {
            ++mSpoken;
        }
        else
        {
            mBackend.reset();
            mOwner->mActive.store(false);
            report("lost the reader");
        }
    }

    void run()
    {
#if LL_WINDOWS
        CoInitializeEx(nullptr, COINIT_MULTITHREADED);
#endif
        std::unique_lock<std::mutex> lock(mMutex);
        while (!mQuit)
        {
            // look again now and then: a screen reader can be started or closed while the viewer runs
            const std::chrono::seconds look_again(mOwner->mActive.load() ? 5 : 10);
            const bool signalled = mCv.wait_for(lock, look_again, [this] { return mQuit || !mQueue.empty() || mProbeRequested != mProbeDone; });
            if (mQuit)
            {
                break;
            }
            // what is waiting is said first, so "speech off" is heard before the reader is let go
            while (!mQueue.empty() && !mQuit)
            {
                Utterance u = std::move(mQueue.front());
                mQueue.pop_front();
                lock.unlock();
                deliver(u);
                lock.lock();
            }
            if (!signalled || mProbeRequested != mProbeDone)
            {
                const U64 requested = mProbeRequested;
                lock.unlock();
                probe();
                lock.lock();
                mProbeDone = requested;
                mCv.notify_all();
            }
        }
        lock.unlock();
        mBackend.reset();
        LL_INFOS("RKSpeech") << "speech: stopped after " << mSpoken << " utterances" << LL_ENDL;
#if LL_WINDOWS
        CoUninitialize();
#endif
    }
};

RKSpeech& RKSpeech::instance()
{
    static RKSpeech* sInstance = new RKSpeech();     // never destroyed: shutdown() stops the thread
    return *sInstance;
}

RKSpeech::RKSpeech()
    : mImpl(new Impl(this))
    , mActive(false)
    , mEchoMode(1)
    , mEchoNeeded(false)
    , mOnlyFor(0)
    , mRate(0)
{
}

void RKSpeech::setMode(S32 mode)
{
    mode = std::max((S32)MODE_OFF, std::min(mode, (S32)MODE_ALWAYS));
    if (mode == mImpl->mMode.load() && mImpl->mStarted)
    {
        return;
    }
    mImpl->mMode.store(mode);
    if (mode == MODE_OFF && !mImpl->mStarted)
    {
        return;     // nothing was ever started
    }
    std::unique_lock<std::mutex> lock(mImpl->mMutex);
    mImpl->start();
    const U64 wanted = ++mImpl->mProbeRequested;
    mImpl->mCv.notify_all();
    if (mode != MODE_OFF)
    {
        // turning off does not wait: the thread first finishes saying what is queued
        mImpl->mCv.wait_for(lock, std::chrono::seconds(2), [this, wanted] { return mImpl->mProbeDone >= wanted || mImpl->mQuit; });
    }
}

void RKSpeech::speak(const std::string& utf8, bool interrupt)
{
    if (!isActive())
    {
        return;
    }
    std::string text = cleanText(utf8);
    if (text.find_first_not_of(' ') == std::string::npos)
    {
        return;
    }
    {
        std::lock_guard<std::mutex> lock(mImpl->mMutex);
        if (mImpl->mQuit)
        {
            return;
        }
        if (interrupt)
        {
            mImpl->mQueue.clear();
        }
        else if (mImpl->mQueue.size() >= 60)
        {
            mImpl->mQueue.pop_front();
        }
        mImpl->mQueue.push_back({ text, interrupt });
    }
    mImpl->mCv.notify_all();
}

void RKSpeech::stop()
{
    if (!isActive())
    {
        return;
    }
    {
        std::lock_guard<std::mutex> lock(mImpl->mMutex);
        if (mImpl->mQuit)
        {
            return;
        }
        mImpl->mQueue.clear();
        mImpl->mProtectUntil = Clock::time_point();
        mImpl->mQueue.push_back({ " ", true });     // an empty sentence that cuts off what is being said
    }
    mImpl->mCv.notify_all();
}

void RKSpeech::announce()
{
    if (!isActive())
    {
        return;
    }
    {
        std::lock_guard<std::mutex> lock(mImpl->mMutex);
        mImpl->mProtectUntil = Clock::now() + std::chrono::seconds(3);
    }
    speak("Rekindled, speech is on", false);
}

void RKSpeech::shutdown()
{
    {
        std::lock_guard<std::mutex> lock(mImpl->mMutex);
        mImpl->mQuit = true;
    }
    mImpl->mCv.notify_all();
    if (mImpl->mThread.joinable())
    {
        mImpl->mThread.join();
    }
    mActive.store(false);
}
