/**
 * @file filesystem.h
 * @brief Simulate local file system operations.
 * @Note The initial implementation does actually use standard C++
 *       file operations but eventually, there will be another
 *       layer that caches and manages file meta data too.
 *
 * $LicenseInfo:firstyear=2002&license=viewerlgpl$
 * Second Life Viewer Source Code
 * Copyright (C) 2010, Linden Research, Inc.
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
 *
 * You should have received a copy of the GNU Lesser General Public
 * License along with this library; if not, write to the Free Software
 * Foundation, Inc., 51 Franklin Street, Fifth Floor, Boston, MA  02110-1301  USA
 *
 * Linden Research, Inc., 945 Battery Street, San Francisco, CA  94111  USA
 * $/LicenseInfo$
 */

#ifndef LL_FILESYSTEM_H
#define LL_FILESYSTEM_H

#include <vector>

#include "lluuid.h"
#include "llassettype.h"
#include "lldiskcache.h"

class LLFileSystem
{
    public:
        LLFileSystem(const LLUUID& file_id, const LLAssetType::EType file_type, S32 mode = LLFileSystem::READ);
        ~LLFileSystem() = default;

        bool read(U8* buffer, S32 bytes);
        S32  getLastBytesRead() const;
        bool eof() const;

        bool write(const U8* buffer, S32 bytes);
        bool seek(S32 offset, S32 origin = -1);
        S32  tell() const;

        S32 getSize() const;
        S32 getMaxSize() const;
        bool rename(const LLUUID& new_id, const LLAssetType::EType new_type);
        bool remove() const;

        /**
         * Update the "last write time" of a file to "now". This must be called whenever a
         * file in the cache is read (not written) so that the last time the file was
         * accessed is up to date (This is used in the mechanism for purging the cache)
         */
        void updateFileAccessTime(const std::string& file_path);

        static bool getExists(const LLUUID& file_id, const LLAssetType::EType file_type);
        static bool removeFile(const LLUUID& file_id, const LLAssetType::EType file_type, int suppress_error = 0);
        static bool renameFile(const LLUUID& old_file_id, const LLAssetType::EType old_file_type,
                               const LLUUID& new_file_id, const LLAssetType::EType new_file_type);
        static S32 getFileSize(const LLUUID& file_id, const LLAssetType::EType file_type);

        // <FS> timing of the cache's file work and of the handling of asset requests (the CPU zones set the hook; without it nothing happens). The hook begins a span with open == nullptr and
        // ends it with what that call returned
        enum ETimed
        {
            TIMED_REQUEST,          // an asset request or its answer being handled, with everything it calls
            TIMED_FILE_IN_REQUEST,  // a cache file looked for or read inside such a span
            TIMED_FILE_ELSEWHERE,   // the same outside one
            TIMED_SOUND             // the main thread applying a background answer about a sound
        };
        static void* (*sTimeHook)(ETimed what, void* open);

        struct Timed
        {
            explicit Timed(ETimed what)
                : mWhat(what), mOpen(nullptr)
            {
                if (!sTimeHook)
                {
                    return;
                }
                if (mWhat == TIMED_REQUEST)
                {
                    if (sRequestDepth++ == 0)       // (a request made while one is handled is part of it)
                    {
                        mOpen = sTimeHook(TIMED_REQUEST, nullptr);
                    }
                    mCounted = true;
                }
                else if (mWhat == TIMED_SOUND)
                {
                    mOpen = sTimeHook(TIMED_SOUND, nullptr);
                }
                else
                {
                    mOpen = sTimeHook(sRequestDepth > 0 ? TIMED_FILE_IN_REQUEST : TIMED_FILE_ELSEWHERE, nullptr);
                }
            }
            ~Timed()
            {
                if (mOpen)
                {
                    sTimeHook(mWhat, mOpen);
                }
                if (mCounted)
                {
                    --sRequestDepth;
                }
            }
            ETimed mWhat;
            void* mOpen;
            bool mCounted = false;
        };
        static thread_local S32 sRequestDepth;

        // <FS> bytes of one cache file that are in memory already (an asset's answer). While one of these lives, this thread's LLFileSystem answers about that file and reads it from the bytes,
        // with no file operation. The bytes are not owned. A write, rename or removal of the file ends it
        struct Staged
        {
            Staged(const LLUUID& id, LLAssetType::EType type, const U8* data, S32 size);
            ~Staged();
            Staged(const Staged&) = delete;
            Staged& operator=(const Staged&) = delete;
            LLUUID mID;
            LLAssetType::EType mType;
            const U8* mData;
            S32 mSize;
            bool mValid;
        };

        // the whole cache file, for a background thread: marks it as used, removes an empty leftover. False: not cached
        static bool readWhole(const LLUUID& id, LLAssetType::EType type, std::vector<U8>& data);

    public:
        static const S32 READ;
        static const S32 WRITE;
        static const S32 READ_WRITE;
        static const S32 APPEND;

    protected:
        LLAssetType::EType mFileType;
        LLUUID  mFileID;
        S32     mPosition;
        S32     mMode;
        S32     mBytesRead;
};

#endif  // LL_FILESYSTEM_H
