/**
 * @file rkdiag.h
 * @brief One switch for the periodic statistic lines, counters and bug-hunt checks of the Vulkan work.
 *
 * <FS> Rekindled 2026-11-16: a default run logged about 86 lines a second (1.3 MB a minute) of statistics written for the work of the last weeks, and hashed every block compressed texture for a bug hunt that is over.
 * They are off unless RK_VK_DIAG is set in the environment, to something other than 0, (the lap harness sets it, the launchers do not). Features the viewer needs do not use this: only reports and checks.
 */
#ifndef RK_RKDIAG_H
#define RK_RKDIAG_H

#include <cstdlib>
#include <string>

inline bool rk_diag_on()
{
    // (set to anything but 0: RK_VK_DIAG=0 used to turn the statistics ON)
    static const bool on = []() { const char* e = std::getenv("RK_VK_DIAG"); return e && e[0] && !(e[0] == '0' && e[1] == '\0'); }();
    return on;
}

// RK_DIAG("Tag") << ... << LL_ENDL;  is LL_INFOS("Tag") when RK_VK_DIAG is set; otherwise nothing is formatted and nothing is evaluated (a hash in the stream expression is not computed)
#define RK_DIAG(...) if (!rk_diag_on()) {} else LL_INFOS(__VA_ARGS__)

// <FS> the live switch files of development (rt-debug.txt and the files beside it). They are read only when RK_VK_RT_DEBUG_FILE names one: there is no default path, so a stray file on a user's machine changes
// nothing and nothing is polled (release sweep 2026-12-05, 1.1; the lap scripts and the developer launchers set the variable)
inline const std::string& rk_debug_file()
{
    static const std::string path = []() { const char* e = std::getenv("RK_VK_RT_DEBUG_FILE"); return std::string(e ? e : ""); }();
    return path;
}

// a file of that name in the same folder (rr-debug.txt, nr-debug.txt, vk-debug.txt); empty when there is no switch file
inline std::string rk_debug_side_file(const char* name)
{
    const std::string& file = rk_debug_file();
    if (file.empty())
    {
        return std::string();
    }
    const size_t cut = file.find_last_of("/\\");
    return (cut == std::string::npos ? std::string() : file.substr(0, cut + 1)) + name;
}

// <FS> where crash evidence is written: the viewer's logs folder with its trailing separator, set once at start-up (llappviewer.cpp). Plain characters in static memory, so that the handler of a dying process can
// read them. Empty before that: nothing is written
inline wchar_t gRkCrashFolder[600] = {};

#endif // RK_RKDIAG_H
