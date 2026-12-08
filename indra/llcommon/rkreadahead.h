/**
 * @file rkreadahead.h
 * @brief Files read on a background thread before they are needed (doc/vulkan/PLAN-file-loading-off-main.md, section 5).
 *
 * Ask for a file when its name is known, wait (without blocking) until ready(), then open it as an RKReadAheadFile where it was opened as an llifstream: the content comes from
 * memory. A file that was not asked for, or is not read yet, is opened from the disk as before. A write through the disk queue drops what was read of that file.
 */
#ifndef RK_RKREADAHEAD_H
#define RK_RKREADAHEAD_H

#include <istream>
#include <sstream>
#include <string>

#include "linden_common.h"
#include "llfile.h"

namespace RKReadAhead
{
    // starts the read on the General pool, after what is queued for writing. binary: the bytes; else as a text file reads
    LL_COMMON_API void request(const std::string& path, bool binary = false);

    // everything asked for has been read
    LL_COMMON_API bool ready();

    // what was read: false if the file was not asked for or is not read yet; found: the file was there. take() forgets it, peek() keeps it
    LL_COMMON_API bool take(const std::string& path, std::string& content, bool& found);
    LL_COMMON_API bool peek(const std::string& path, std::string& content, bool& found);

    // whether the file is there: what the read found, else a look at the disk
    LL_COMMON_API bool exists(const std::string& path);

    // the file is being written: what was read of it is old
    LL_COMMON_API void forget(const std::string& path);

    // Files that do not change while the viewer runs (the installed layout files): what is read of them is kept in memory
    LL_COMMON_API void keepUnder(const std::string& folder);             // only files below it are kept
    LL_COMMON_API void keep(const std::string& path, std::string content);
    LL_COMMON_API bool kept(const std::string& path, std::string& content);
    LL_COMMON_API void dropKept();                                       // (a developer is editing them)
}

// in place of an llifstream that reads a whole file
class RKReadAheadFile : public std::istream
{
public:
    RKReadAheadFile() : std::istream(nullptr) {}
    explicit RKReadAheadFile(const std::string& path, std::ios_base::openmode mode = std::ios_base::in) : std::istream(nullptr) { open(path, mode); }

    void open(const std::string& path, std::ios_base::openmode mode = std::ios_base::in)
    {
        std::string content;
        bool found = false;
        if (RKReadAhead::take(path, content, found))
        {
            mOpen = found;
            if (found)
            {
                mMemory.str(std::move(content));
                rdbuf(&mMemory);
            }
        }
        else
        {
            mFile.open(path.c_str(), mode);
            mOpen = mFile.is_open();
            if (mOpen)
            {
                rdbuf(mFile.rdbuf());
            }
        }
        if (!mOpen)
        {
            setstate(std::ios_base::failbit);
        }
    }

    bool is_open() const { return mOpen; }

    void close()
    {
        if (mFile.is_open())
        {
            mFile.close();
        }
        mOpen = false;
    }

private:
    std::stringbuf mMemory;
    llifstream mFile;
    bool mOpen = false;
};

#endif // RK_RKREADAHEAD_H
