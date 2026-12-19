/**
 * @file rkcachefile.h
 * @brief A name of its own for a cache file that is written next to its final name and then moved over it.
 *
 * Two viewers can run at once and share the cache folder. A fixed ".tmp" name let two writers of the same file truncate each other's half written copy, and
 * "delete the old file, then rename" left a moment with no file at all. A writer now makes its own temporary file (process id and a counter in the name) and
 * LLFile::rename puts it over the final name in one step (it replaces an existing file on every platform), so a reader sees the old file or the new one, whole.
 */

#ifndef RK_RKCACHEFILE_H
#define RK_RKCACHEFILE_H

#include "llapp.h"

#include <atomic>
#include <string>

inline std::string rk_cache_tmp_name(const std::string& path)
{
    static std::atomic<unsigned int> counter{ 0 };
    return path + "." + std::to_string(LLApp::getPid()) + "." + std::to_string(counter.fetch_add(1, std::memory_order_relaxed)) + ".tmp";
}

#endif // RK_RKCACHEFILE_H
