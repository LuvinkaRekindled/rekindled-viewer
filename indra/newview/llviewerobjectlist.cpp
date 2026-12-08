/**
 * @file llviewerobjectlist.cpp
 * @brief Implementation of LLViewerObjectList class.
 *
 * $LicenseInfo:firstyear=2001&license=viewerlgpl$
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

#include "llviewerprecompiledheaders.h"
#include "rkgpuzonetimer.h"
#include <chrono>

#include "llviewerobjectlist.h"
#include "llcontrolavatar.h"   // <FS> stage C5d
#include "lldrawpool.h"      // <FS> P1 step 2: the palette list of the coming frame
#include "rkavatartable.h"
#include "rkforkjoinpool.h"

#include <atomic>
#include <condition_variable>
#include <functional>
#include <memory>
#include <mutex>
#include <thread>

#include "message.h"
#include "llfasttimer.h"
#include "llrender.h"
#include "llwindow.h"       // decBusyCount()

#include "llviewercontrol.h"
#include "llface.h"
#include "llvoavatar.h"
#include "llviewerobject.h"
#include "llviewerwindow.h"
#include "llnetmap.h"
#include "llagent.h"
#include "llagentcamera.h"
#include "pipeline.h"
#include "llspatialpartition.h"
#include "lltooltip.h"
#include "llworld.h"
#include "llstring.h"
#include "llhudicon.h"
#include "llhudnametag.h"
#include "lldrawable.h"
#include "llflexibleobject.h"
#include "llviewertextureanim.h"
#include "xform.h"
#include "llsky.h"
#include "llviewercamera.h"
#include "llselectmgr.h"
#include "llresmgr.h"
#include "llsdutil.h"
#include "llviewerregion.h"
#include "llviewerstats.h"
#include "llviewerstatsrecorder.h"
#include "llvovolume.h"
#include "llvoavatarself.h"
#include "lltoolmgr.h"
#include "lltoolpie.h"
#include "llkeyboard.h"
#include "llmeshrepository.h"
#include "u64.h"
#include "llviewertexturelist.h"
// <FS> FIRE-34340-1 PBR texture override for @setcam_textures
#include "llfetchedgltfmaterial.h"
#include "lltextureentry.h"
// </FS>
#include "lldatapacker.h"
#ifdef LL_USESYSTEMLIBS
#include <zlib.h>
#else
#include "zlib-ng/zlib.h"
#endif
#include "object_flags.h"

#include "llappviewer.h"
#include "lltexturefetch.h"      // <FS> the face sweep asks whether the texture fetch is paused
#include "rkattcensus.h"
#include "llfloaterperms.h"
#include "llvocache.h"
#include "llcorehttputil.h"
#include "llstartup.h"

#include <algorithm>
#include <iterator>
#include <tuple> // <FS:Beq/> FIRE-30694 DeadObject Spamming cleanup
#include "fsassetblacklist.h"
#include "fsfloaterimport.h"
#include "fscommon.h"
#include "llfloaterreg.h"

#include "fsareasearch.h" // <FS:Cron> Added to provide the ability to update the impact costs in area search. </FS:Cron>
#include "llavataractions.h"
#include "rkitemcensus.h"
#include "rkdiag.h"        // <FS> RK_DIAG: the statistics lines are off unless RK_VK_DIAG is set

void rk_skin_setup_pending();       // <FS> lldrawpool.cpp: the skins a palette job could not set up

extern F32 gMinObjectDistance;
extern bool gAnimateTextures;

#define MAX_CONCURRENT_PHYSICS_REQUESTS 256

void dialog_refresh_all();

// Global lists of objects - should go away soon.
LLViewerObjectList gObjectList;

extern LLPipeline   gPipeline;

// Statics for object lookup tables.
U32                     LLViewerObjectList::sSimulatorMachineIndex = 1; // Not zero deliberately, to speed up index check.

LLViewerObjectList::LLViewerObjectList()
    : mNewObjectSignal() // <FS:Ansariel> FIRE-16647: Default object properties randomly aren't applied
{
    mCurLazyUpdateIndex = 0;
    mCurBin = 0;
    mNumDeadObjects = 0;
    mNumOrphans = 0;
    mNumNewObjects = 0;
    mWasPaused = false;
    mNumDeadObjectUpdates = 0;
    mNumUnknownUpdates = 0;
}

LLViewerObjectList::~LLViewerObjectList()
{
    destroy();
}

void LLViewerObjectList::destroy()
{
    killAllObjects();

    resetObjectBeacons();
    mActiveObjects.clear();
    mDeadObjects.clear();
    mMapObjects.clear();
    mUUIDObjectMap.clear();
}


void LLViewerObjectList::getUUIDFromLocal(LLUUID &id,
                                          const U32 local_id,
                                          const U32 ip,
                                          const U32 port)
{
    U64 ipport = (((U64)ip) << 32) | (U64)port;

    U32 index = mIPAndPortToIndex[ipport];

    if (!index)
    {
        index = sSimulatorMachineIndex++;
        mIPAndPortToIndex[ipport] = index;
    }

    U64 indexid = (((U64)index) << 32) | (U64)local_id;

    id = get_if_there(mIndexAndLocalIDToUUID, indexid, LLUUID::null);
}

U64 LLViewerObjectList::getIndex(const U32 local_id,
                                 const U32 ip,
                                 const U32 port)
{
    U64 ipport = (((U64)ip) << 32) | (U64)port;

    U32 index = mIPAndPortToIndex[ipport];

    if (!index)
    {
        return 0;
    }

    return (((U64)index) << 32) | (U64)local_id;
}

bool LLViewerObjectList::removeFromLocalIDTable(LLViewerObject* objectp)
{
    LL_PROFILE_ZONE_SCOPED_CATEGORY_NETWORK;

    if(objectp && objectp->mRegionIndex != 0)
    {
        U32 local_id = objectp->mLocalID;
        U64 indexid = (((U64)objectp->mRegionIndex) << 32) | (U64)local_id;

        auto iter = mIndexAndLocalIDToUUID.find(indexid);
        if (iter == mIndexAndLocalIDToUUID.end())
        {
            return false;
        }

        // Found existing entry
        if (iter->second == objectp->getID())
        {   // Full UUIDs match, so remove the entry
            mIndexAndLocalIDToUUID.erase(iter);
            objectp->mRegionIndex = 0;
            return true;
        }
        // UUIDs did not match - this would zap a valid entry, so don't erase it
        //LL_INFOS() << "Tried to erase entry where id in table ("
        //      << iter->second << ") did not match object " << object.getID() << LL_ENDL;
    }

    return false ;
}

void LLViewerObjectList::setUUIDAndLocal(const LLUUID &id,
                                          const U32 local_id,
                                          const U32 ip,
                                          const U32 port,
                                          LLViewerObject* objectp)
{
    U64 ipport = (((U64)ip) << 32) | (U64)port;

    U32 index = mIPAndPortToIndex[ipport];

    if (!index)
    {
        index = sSimulatorMachineIndex++;
        mIPAndPortToIndex[ipport] = index;
    }

    objectp->mRegionIndex = index; // should never be zero, sSimulatorMachineIndex starts from 1
    U64 indexid = (((U64)index) << 32) | (U64)local_id;

    mIndexAndLocalIDToUUID[indexid] = id;

    //LL_INFOS() << "Adding object to table, full ID " << id
    //  << ", local ID " << local_id << ", ip " << ip << ":" << port << LL_ENDL;
}

S32 gFullObjectUpdates = 0;
S32 gTerseObjectUpdates = 0;

// <FS:CR> Object Import
boost::signals2::connection LLViewerObjectList::setNewObjectCallback(new_object_callback_t cb)
{
    return mNewObjectSignal.connect(cb);
}
// </FS:CR>

void LLViewerObjectList::processUpdateCore(LLViewerObject* objectp,
                                           void** user_data,
                                           U32 i,
                                           const EObjectUpdateType update_type,
                                           LLDataPacker* dpp,
                                           bool just_created,
                                           bool from_cache)
{
    LLMessageSystem* msg = NULL;

    if(!from_cache)
    {
        msg = gMessageSystem;
    }

    // ignore returned flags
    LL_DEBUGS("ObjectUpdate") << "uuid " << objectp->mID << " calling processUpdateMessage "
                              << objectp << " just_created " << just_created << " from_cache " << from_cache << " msg " << msg << LL_ENDL;

    objectp->processUpdateMessage(msg, user_data, i, update_type, dpp);

    if (objectp->isDead())
    {
        // The update failed
        return;
    }

    updateActive(objectp);

    if (just_created)
    {
        gPipeline.addObject(objectp);
    }

    // Also sets the approx. pixel area
    objectp->setPixelAreaAndAngle(gAgent);

    // RN: this must be called after we have a drawable
    // (from gPipeline.addObject)
    // so that the drawable parent is set properly
    if(msg != NULL)
    {
    findOrphans(objectp, msg->getSenderIP(), msg->getSenderPort());
    }
    else
    {
        LLViewerRegion* regionp = objectp->getRegion();
        if(regionp != NULL)
        {
            findOrphans(objectp, regionp->getHost().getAddress(), regionp->getHost().getPort());
        }
    }

    // If we're just wandering around, don't create new objects selected.
    if (just_created
        && update_type != OUT_TERSE_IMPROVED
        && objectp->mCreateSelected)
    {
        // <FS:Techwolf Lupindo> import support
        bool import_handled = false;
        bool own_full_perm = (objectp->permYouOwner() && objectp->permModify() && objectp->permTransfer() && objectp->permCopy());
        if (own_full_perm && !mNewObjectSignal.empty())
        {
            import_handled = mNewObjectSignal(objectp).get();
            mNewObjectSignal.disconnect_all_slots();
        }
        if (!import_handled)
        {
            if (own_full_perm && (FSCommon::sObjectAddMsg > 0))
            {
                FSCommon::sObjectAddMsg--;
                FSCommon::applyDefaultBuildPreferences(objectp);
            }

            if ( LLToolMgr::getInstance()->getCurrentTool() != LLToolPie::getInstance() )
            {
                // LL_INFOS() << "DEBUG selecting " << objectp->mID << " "
                // << objectp->mLocalID << LL_ENDL;
                LLSelectMgr::getInstance()->selectObjectAndFamily(objectp);
                dialog_refresh_all();
            }
        }
        // <FS:Techwolf Lupindo>
        objectp->mCreateSelected = false;
        gViewerWindow->getWindow()->decBusyCount();
        gViewerWindow->setCursor( UI_CURSOR_ARROW );
    }
}

static LLTrace::BlockTimerStatHandle FTM_PROCESS_OBJECTS("Process Objects");

LLViewerObject* LLViewerObjectList::processObjectUpdateFromCache(LLVOCacheEntry* entry, LLViewerRegion* regionp)
{
    LL_PROFILE_ZONE_SCOPED_CATEGORY_NETWORK;

    LLDataPacker *cached_dpp = entry->getDP();

    if (!cached_dpp || gNonInteractive)
    {
        return NULL; //nothing cached.
    }

    LLViewerObject *objectp;
    U32             local_id;
    LLPCode         pcode = 0;
    LLUUID          fullid;
    LLViewerStatsRecorder& recorder = LLViewerStatsRecorder::instance();

    // Cache Hit.
    record(LLStatViewer::OBJECT_CACHE_HIT_RATE, LLUnits::Ratio::fromValue(1));

    cached_dpp->reset();
    cached_dpp->unpackUUID(fullid, "ID");
    cached_dpp->unpackU32(local_id, "LocalID");
    cached_dpp->unpackU8(pcode, "PCode");

    // <FS:Ansariel> Don't process derendered objects
    if (mDerendered.end() != mDerendered.find(fullid))
    {
        return NULL;
    }
    // </FS:Ansariel>

    // <FS:Ansariel> FIRE-20288: Option to render friends only
    if (isNonFriendDerendered(fullid, pcode))
    {
        return NULL;
    }
    // </FS:Ansariel>

    objectp = findObject(fullid);

    if (objectp)
    {
        if(!objectp->isDead() && (objectp->mLocalID != entry->getLocalID() ||
            objectp->getRegion() != regionp))
        {
            removeFromLocalIDTable(objectp);
            setUUIDAndLocal(fullid, entry->getLocalID(),
                            regionp->getHost().getAddress(),
                            regionp->getHost().getPort(),
                            objectp);

            if (objectp->mLocalID != entry->getLocalID())
            {   // Update local ID in object with the one sent from the region
                objectp->mLocalID = entry->getLocalID();
            }

            if (objectp->getRegion() != regionp)
            {   // Object changed region, so update it
                objectp->updateRegion(regionp); // for LLVOAvatar
            }
        }
        else
        {
            //should fall through if already loaded because may need to update the object.
            //return objectp; //already loaded.
        }
    }

    bool justCreated = false;
    if (!objectp)
    {

        objectp = createObjectFromCache(pcode, regionp, fullid, entry->getLocalID());

        LL_DEBUGS("ObjectUpdate") << "uuid " << fullid << " created objectp " << objectp << LL_ENDL;

        if (!objectp)
        {
            LL_INFOS() << "createObject failure for object: " << fullid << LL_ENDL;
            recorder.objectUpdateFailure();
            return NULL;
        }
        justCreated = true;
        mNumNewObjects++;
    }

    if (objectp->isDead())
    {
        LL_WARNS() << "Dead object " << objectp->mID << " in UUID map 1!" << LL_ENDL;
    }

    processUpdateCore(objectp, NULL, 0, OUT_FULL_CACHED, cached_dpp, justCreated, true);
    objectp->loadFlags(entry->getUpdateFlags()); //just in case, reload update flags from cache.

    if(entry->getHitCount() > 0)
    {
        objectp->setLastUpdateType(OUT_FULL_CACHED);
    }
    else
    {
        objectp->setLastUpdateType(OUT_FULL_COMPRESSED); //newly cached
        objectp->setLastUpdateCached(true);
    }
    LLVOAvatar::cullAvatarsByPixelArea();

    return objectp;
}

void LLViewerObjectList::processObjectUpdate(LLMessageSystem *mesgsys,
                                             void **user_data,
                                             const EObjectUpdateType update_type,
                                             bool compressed)
{
    LL_RECORD_BLOCK_TIME(FTM_PROCESS_OBJECTS);

    LLViewerObject *objectp;
    S32         num_objects;
    U32         local_id = 0;
    LLPCode     pcode = 0;
    LLUUID      fullid;
    S32         i;

    // figure out which simulator these are from and get it's index
    // Coordinates in simulators are region-local
    // Until we get region-locality working on viewer we
    // have to transform to absolute coordinates.
    num_objects = mesgsys->getNumberOfBlocksFast(_PREHASH_ObjectData);

    // I don't think this case is ever hit.  TODO* Test this.
    if (!compressed && update_type != OUT_FULL)
    {
        //LL_INFOS() << "TEST: !cached && !compressed && update_type != OUT_FULL" << LL_ENDL;
        gTerseObjectUpdates += num_objects;
        /*
        S32 size;
        if (mesgsys->getReceiveCompressedSize())
        {
            size = mesgsys->getReceiveCompressedSize();
        }
        else
        {
            size = mesgsys->getReceiveSize();
        }
        LL_INFOS() << "Received terse " << num_objects << " in " << size << " byte (" << size/num_objects << ")" << LL_ENDL;
        */
    }
    else
    {
        /*
        S32 size;
        if (mesgsys->getReceiveCompressedSize())
        {
            size = mesgsys->getReceiveCompressedSize();
        }
        else
        {
            size = mesgsys->getReceiveSize();
        }

        LL_INFOS() << "Received " << num_objects << " in " << size << " byte (" << size/num_objects << ")" << LL_ENDL;
        */
        gFullObjectUpdates += num_objects;
    }

    U64 region_handle;
    mesgsys->getU64Fast(_PREHASH_RegionData, _PREHASH_RegionHandle, region_handle);

    LLViewerRegion *regionp = LLWorld::getInstance()->getRegionFromHandle(region_handle);

    if (!regionp)
    {
        LL_WARNS() << "Object update from unknown region! " << region_handle << LL_ENDL;
        return;
    }

    U8 compressed_dpbuffer[2048];
    LLDataPackerBinaryBuffer compressed_dp(compressed_dpbuffer, 2048);
    LLViewerStatsRecorder& recorder = LLViewerStatsRecorder::instance();

    for (i = 0; i < num_objects; i++)
    {
        bool justCreated = false;
        bool update_cache = false; //update object cache if it is a full-update or terse update

        if (compressed)
        {
            compressed_dp.reset();

            S32 uncompressed_length = mesgsys->getSizeFast(_PREHASH_ObjectData, i, _PREHASH_Data);
            LL_DEBUGS("ObjectUpdate") << "got binary data from message to compressed_dpbuffer" << LL_ENDL;
            mesgsys->getBinaryDataFast(_PREHASH_ObjectData, _PREHASH_Data, compressed_dpbuffer, 0, i, 2048);
            compressed_dp.assignBuffer(compressed_dpbuffer, uncompressed_length);

            if (update_type != OUT_TERSE_IMPROVED) // OUT_FULL_COMPRESSED only?
            {
                U32 flags = 0;
                mesgsys->getU32Fast(_PREHASH_ObjectData, _PREHASH_UpdateFlags, flags, i);

                compressed_dp.unpackUUID(fullid, "ID");
                compressed_dp.unpackU32(local_id, "LocalID");
                compressed_dp.unpackU8(pcode, "PCode");

                if (pcode == 0)
                {
                    // object creation will fail, LLViewerObject::createObject()
                    LL_WARNS() << "Received object " << fullid
                        << " with 0 PCode. Local id: " << local_id
                        << " Flags: " << flags
                        << " Region: " << regionp->getName()
                        << " Region id: " << regionp->getRegionID() << LL_ENDL;
                    recorder.objectUpdateFailure();
                    continue;
                }
                else if ((flags & FLAGS_TEMPORARY_ON_REZ) == 0)
                {
                    //send to object cache
                    regionp->cacheFullUpdate(compressed_dp, flags);
                    continue;
                }
            }
            else //OUT_TERSE_IMPROVED
            {
                update_cache = true;
                compressed_dp.unpackU32(local_id, "LocalID");
                getUUIDFromLocal(fullid,
                                 local_id,
                                 gMessageSystem->getSenderIP(),
                                 gMessageSystem->getSenderPort());
                if (fullid.isNull())
                {
                    LL_DEBUGS() << "update for unknown localid " << local_id << " host " << gMessageSystem->getSender() << ":" << gMessageSystem->getSenderPort() << LL_ENDL;
                    mNumUnknownUpdates++;
                }
            }
        }
        else if (update_type != OUT_FULL) // !compressed, !OUT_FULL ==> OUT_FULL_CACHED only?
        {
            mesgsys->getU32Fast(_PREHASH_ObjectData, _PREHASH_ID, local_id, i);

            getUUIDFromLocal(fullid,
                            local_id,
                            gMessageSystem->getSenderIP(),
                            gMessageSystem->getSenderPort());
            if (fullid.isNull())
            {
                // LL_WARNS() << "update for unknown localid " << local_id << " host " << gMessageSystem->getSender() << LL_ENDL;
                mNumUnknownUpdates++;
            }
            else
            {
                LL_DEBUGS("ObjectUpdate") << "Non-full, non-compressed update, obj " << local_id << ", global ID " << fullid << " from " << mesgsys->getSender() << LL_ENDL;
            }
        }
        else // OUT_FULL only?
        {
            update_cache = true;
            mesgsys->getUUIDFast(_PREHASH_ObjectData, _PREHASH_FullID, fullid, i);
            mesgsys->getU32Fast(_PREHASH_ObjectData, _PREHASH_ID, local_id, i);
            LL_DEBUGS("ObjectUpdate") << "Full Update, obj " << local_id << ", global ID " << fullid << " from " << mesgsys->getSender() << LL_ENDL;
        }
        objectp = findObject(fullid);

        if (compressed)
        {
            LL_DEBUGS("ObjectUpdate") << "uuid " << fullid << " received compressed data from message (earlier in function)" << LL_ENDL;
        }
        LL_DEBUGS("ObjectUpdate") << "uuid " << fullid << " objectp " << objectp
                                     << " update_cache " << (S32) update_cache << " compressed " << compressed
                                     << " update_type "  << update_type << LL_ENDL;

        if(update_cache)
        {
            //update object cache if the object receives a full-update or terse update
            objectp = regionp->updateCacheEntry(local_id, objectp);
        }

        // This looks like it will break if the local_id of the object doesn't change
        // upon boundary crossing, but we check for region id matching later...
        // Reset object local id and region pointer if things have changed
        if (objectp &&
            ((objectp->mLocalID != local_id) ||
             (objectp->getRegion() != regionp)))
        {
            //if (objectp->getRegion())
            //{
            //  LL_INFOS() << "Local ID change: Removing object from table, local ID " << objectp->mLocalID
            //          << ", id from message " << local_id << ", from "
            //          << LLHost(objectp->getRegion()->getHost().getAddress(), objectp->getRegion()->getHost().getPort())
            //          << ", full id " << fullid
            //          << ", objects id " << objectp->getID()
            //          << ", regionp " << (U32) regionp << ", object region " << (U32) objectp->getRegion()
            //          << LL_ENDL;
            //}
            removeFromLocalIDTable(objectp);
            setUUIDAndLocal(fullid,
                            local_id,
                            gMessageSystem->getSenderIP(),
                            gMessageSystem->getSenderPort(),
                            objectp);

            if (objectp->mLocalID != local_id)
            {   // Update local ID in object with the one sent from the region
                objectp->mLocalID = local_id;
            }

            if (objectp->getRegion() != regionp)
            {   // Object changed region, so update it
                objectp->updateRegion(regionp); // for LLVOAvatar
            }
        }

        if (!objectp)
        {
            if (compressed)
            {
                if (update_type == OUT_TERSE_IMPROVED)
                {
                    // LL_INFOS() << "terse update for an unknown object (compressed):" << fullid << LL_ENDL;
                    recorder.objectUpdateFailure();
                    continue;
                }
            }
            else
            {
                if (update_type != OUT_FULL)
                {
                    //LL_INFOS() << "terse update for an unknown object:" << fullid << LL_ENDL;
                    recorder.objectUpdateFailure();
                    continue;
                }

                mesgsys->getU8Fast(_PREHASH_ObjectData, _PREHASH_PCode, pcode, i);

            }
#ifdef IGNORE_DEAD
            if (mDeadObjects.find(fullid) != mDeadObjects.end())
            {
                mNumDeadObjectUpdates++;
                //LL_INFOS() << "update for a dead object:" << fullid << LL_ENDL;
                recorder.objectUpdateFailure();
                continue;
            }
#endif

            if (FSAssetBlacklist::getInstance()->isBlacklisted(fullid, (pcode == LL_PCODE_LEGACY_AVATAR ? LLAssetType::AT_PERSON : LLAssetType::AT_OBJECT)))
            {
                LL_INFOS() << "Blacklisted " << (pcode == LL_PCODE_LEGACY_AVATAR ? "avatar" : "object") << " blocked." << LL_ENDL;
                continue;
            }

            // <FS:Ansariel> FIRE-20288: Option to render friends only
            if (isNonFriendDerendered(fullid, pcode))
            {
                LL_INFOS() << "Not rendering avatar " << fullid.asString() << " because it is not on the friend list" << LL_ENDL;
                continue;
            }
            // </FS:Ansariel>

            objectp = createObject(pcode, regionp, fullid, local_id, gMessageSystem->getSender());

            LL_DEBUGS("ObjectUpdate") << "creating object " << fullid << " result " << objectp << LL_ENDL;

            if (!objectp)
            {
                LL_INFOS() << "createObject failure for object: " << fullid << LL_ENDL;
                recorder.objectUpdateFailure();
                continue;
            }

            justCreated = true;
            mNumNewObjects++;
        }

        // Gah, why bother spamming the log with messages we can't do
        //  anything about?! -- TS
#if 0
        if (objectp->isDead())
        {
            LL_WARNS() << "Dead object " << objectp->mID << " in UUID map 1!" << LL_ENDL;
        }
#endif

        //bool bCached = false;
        if (compressed)
        {
            if (update_type != OUT_TERSE_IMPROVED) // OUT_FULL_COMPRESSED only?
            {
                objectp->mLocalID = local_id;
            }
            processUpdateCore(objectp, user_data, i, update_type, &compressed_dp, justCreated);

#if 0
            if (update_type != OUT_TERSE_IMPROVED) // OUT_FULL_COMPRESSED only?
            {
                U32 flags = 0;
                mesgsys->getU32Fast(_PREHASH_ObjectData, _PREHASH_UpdateFlags, flags, i);

                if(!(flags & FLAGS_TEMPORARY_ON_REZ))
                {
                    bCached = true;
                    LLViewerRegion::eCacheUpdateResult result = objectp->mRegionp->cacheFullUpdate(objectp, compressed_dp, flags);
                    recorder.cacheFullUpdate(result);
                }
            }
#endif
        }
        else
        {
            if (update_type == OUT_FULL)
            {
                objectp->mLocalID = local_id;
            }
            processUpdateCore(objectp, user_data, i, update_type, NULL, justCreated);
        }
        recorder.objectUpdateEvent(update_type);
        objectp->setLastUpdateType(update_type);
    }

    LLVOAvatar::cullAvatarsByPixelArea();
}

void LLViewerObjectList::processCompressedObjectUpdate(LLMessageSystem *mesgsys,
                                             void **user_data,
                                             const EObjectUpdateType update_type)
{
    processObjectUpdate(mesgsys, user_data, update_type, true);
}

void LLViewerObjectList::processCachedObjectUpdate(LLMessageSystem *mesgsys,
                                             void **user_data,
                                             const EObjectUpdateType update_type)
{
    //processObjectUpdate(mesgsys, user_data, update_type, true, false);

    S32 num_objects = mesgsys->getNumberOfBlocksFast(_PREHASH_ObjectData);
    gFullObjectUpdates += num_objects;

    U64 region_handle;
    mesgsys->getU64Fast(_PREHASH_RegionData, _PREHASH_RegionHandle, region_handle);
    LLViewerRegion *regionp = LLWorld::getInstance()->getRegionFromHandle(region_handle);
    if (!regionp)
    {
        LL_WARNS() << "Object update from unknown region! " << region_handle << LL_ENDL;
        return;
    }

    LLViewerStatsRecorder& recorder = LLViewerStatsRecorder::instance();

    for (S32 i = 0; i < num_objects; i++)
    {
        U32 id;
        U32 crc;
        U32 flags;
        mesgsys->getU32Fast(_PREHASH_ObjectData, _PREHASH_ID, id, i);
        mesgsys->getU32Fast(_PREHASH_ObjectData, _PREHASH_CRC, crc, i);
        mesgsys->getU32Fast(_PREHASH_ObjectData, _PREHASH_UpdateFlags, flags, i);

        LL_DEBUGS("ObjectUpdate") << "got probe for id " << id << " crc " << crc << LL_ENDL;

        // Lookup data packer and add this id to cache miss lists if necessary.
        U8 cache_miss_type = LLViewerRegion::CACHE_MISS_TYPE_NONE;
        if (regionp->probeCache(id, crc, flags, cache_miss_type))
        {   // Cache Hit
            recorder.cacheHitEvent();
        }
        else
        {   // Cache Miss
            LL_DEBUGS("ObjectUpdate") << "cache miss for id " << id << " crc " << crc << " miss type " << (S32) cache_miss_type << LL_ENDL;
            recorder.cacheMissEvent(cache_miss_type);
        }
    }

    return;
}

void LLViewerObjectList::dirtyAllObjectInventory()
{
    for (vobj_list_t::iterator iter = mObjects.begin(); iter != mObjects.end(); ++iter)
    {
        (*iter)->dirtyInventory();
    }
}

// [SL:KB] - Patch: Render-TextureToggle (Catznip-4.0)
void LLViewerObjectList::setAllObjectDefaultTextures(U32 nChannel, bool fShowDefault)
{
    LLPipeline::sRenderTextures = !fShowDefault;

    for (LLViewerObject* pObj : mObjects)
    {
        LLDrawable* pDrawable = pObj->mDrawable;
        if ( (pDrawable) && (!pDrawable->isDead()) )
        {
            for (int idxFace = 0, cntFace = pDrawable->getNumFaces(); idxFace < cntFace; idxFace++)
            {
                if (LLFace* pFace = pDrawable->getFace(idxFace))
                    pFace->setDefaultTexture(nChannel, fShowDefault);
            }

            if (LLVOVolume* pVoVolume = pDrawable->getVOVolume())
                pVoVolume->markForUpdate();
        }
    }
}
// [/SL:KB]

// <FS> FIRE-34340-1 PBR texture override for @setcam_textures
static std::map<std::pair<LLUUID, S32>, LLUUID> sOrigPBRBaseColorIDs;
static std::map<LLGLTFMaterial*, LLUUID> sOrigBaseMaterialColorIDs;

void LLViewerObjectList::setAllObjectPBRDefaultTextures(const LLUUID& override_id, bool fShowDefault)
{
    for (LLViewerObject* pObj : mObjects)
    {
        LLDrawable* pDrawable = pObj->mDrawable;
        if (!pDrawable || pDrawable->isDead())
            continue;
        if (pObj->isAttachment())
            continue;
        if (LL_PCODE_VOLUME != pObj->getPCode())
            continue;

        for (int idxFace = 0, cntFace = pDrawable->getNumFaces(); idxFace < cntFace; idxFace++)
        {
            LLFace* pFace = pDrawable->getFace(idxFace);
            if (!pFace)
                continue;

            S32 te_idx = pFace->getTEOffset();
            const LLTextureEntry* te = pObj->getTE(te_idx);
            if (!te)
                continue;

            LLGLTFMaterial* render_mat_raw = te->getGLTFRenderMaterial();
            if (!render_mat_raw)
                continue;

            if (render_mat_raw == te->getGLTFMaterial())
            {
                if (fShowDefault && override_id.notNull())
                {
                    if (sOrigBaseMaterialColorIDs.find(render_mat_raw) == sOrigBaseMaterialColorIDs.end())
                        sOrigBaseMaterialColorIDs[render_mat_raw] = render_mat_raw->mTextureId[LLGLTFMaterial::GLTF_TEXTURE_INFO_BASE_COLOR];
                    render_mat_raw->mTextureId[LLGLTFMaterial::GLTF_TEXTURE_INFO_BASE_COLOR] = override_id;
                }
                else if (!fShowDefault)
                {
                    auto it = sOrigBaseMaterialColorIDs.find(render_mat_raw);
                    if (it != sOrigBaseMaterialColorIDs.end())
                    {
                        render_mat_raw->mTextureId[LLGLTFMaterial::GLTF_TEXTURE_INFO_BASE_COLOR] = it->second;
                        sOrigBaseMaterialColorIDs.erase(it);
                    }
                }
            }
            else
            {
                LLFetchedGLTFMaterial* render_mat = dynamic_cast<LLFetchedGLTFMaterial*>(render_mat_raw);
                if (!render_mat)
                    continue;

                auto key = std::make_pair(pObj->getID(), te_idx);

                if (fShowDefault && override_id.notNull())
                {
                    auto it = sOrigPBRBaseColorIDs.find(key);
                    if (it == sOrigPBRBaseColorIDs.end())
                        sOrigPBRBaseColorIDs[key] = render_mat->mTextureId[LLGLTFMaterial::GLTF_TEXTURE_INFO_BASE_COLOR];
                    render_mat->mTextureId[LLGLTFMaterial::GLTF_TEXTURE_INFO_BASE_COLOR] = override_id;
                }
                else if (!fShowDefault)
                {
                    auto it = sOrigPBRBaseColorIDs.find(key);
                    if (it != sOrigPBRBaseColorIDs.end())
                    {
                        render_mat->mTextureId[LLGLTFMaterial::GLTF_TEXTURE_INFO_BASE_COLOR] = it->second;
                        sOrigPBRBaseColorIDs.erase(it);
                    }
                }
            }
        }

        if (LLVOVolume* pVoVolume = pDrawable->getVOVolume())
            pVoVolume->markForUpdate();
    }

    if (!fShowDefault)
    {
        sOrigPBRBaseColorIDs.clear();
        sOrigBaseMaterialColorIDs.clear();
    }
}
// </FS>

extern bool gCubeSnapshot;

void LLViewerObjectList::updateApparentAngles(LLAgent &agent)
{
    // <FS> while the view is steady (see LLViewerTextureList::sViewSteady) the lazy texture priority pass runs every other frame: the objects' turn comes round half as often
    if (LLViewerTextureList::sViewSteady && (LLFrameTimer::getFrameCount() & 1))
    {
        return;
    }
    S32 i;
    LLViewerObject *objectp;
    ItemCensus::Scope census_scope(ItemCensus::ANGLES);

    S32 num_updates, max_value;
    if (NUM_BINS - 1 == mCurBin)
    {
        // Remainder (mObjects.size() could have changed)
        num_updates = (S32) mObjects.size() - mCurLazyUpdateIndex;
        max_value = (S32) mObjects.size();
    }
    else
    {
        num_updates = ((S32) mObjects.size() / NUM_BINS) + 1;
        max_value = llmin((S32) mObjects.size(), mCurLazyUpdateIndex + num_updates);
    }

    // <FS> ownership map, objects step 2: the volumes of the slice have their faces' sizes worked out as pool jobs (updateTextureVirtualSize in its sweep form: the faces' own rows, nothing shared written), joined here,
    // and what the jobs left for the main thread (the objects that have a HUD / sculpt / light texture / rigged face, the texture animation rebuild marks) is made after the join. Everything that is not a volume is as before.
    // Not while a debug view that prints the sizes is on, the textures are switched off, the texture fetch is paused or a cube snapshot runs (those take the old path for every object).
    static std::vector<LLVOVolume*> sweep_volumes;
    static std::vector<U8> sweep_results;
    static std::vector<LLVOVolume*> main_volumes;
    sweep_volumes.clear();
    main_volumes.clear();
    static LLCachedControl<bool> texture_disable(gSavedSettings, "TextureDisable", false);
    const bool sweep_on = !texture_disable && !LLAppViewer::getTextureFetch()->mDebugPause && !gCubeSnapshot
        && !gPipeline.hasRenderDebugMask(LLPipeline::RENDER_DEBUG_TEXTURE_PRIORITY | LLPipeline::RENDER_DEBUG_TEXTURE_AREA | LLPipeline::RENDER_DEBUG_FACE_AREA | LLPipeline::RENDER_DEBUG_TEXTURE_SIZE);

    // Iterate through some of the objects and lazy update their texture priorities
    for (i = mCurLazyUpdateIndex; i < max_value; i++)
    {
        objectp = mObjects[i];
        if (ItemCensus::on())
        {
            ItemCensus::add(ItemCensus::ANGLES, 1, (objectp->mDrawable.notNull() && objectp->mDrawable->isVisible()) ? 1 : 0);
        }
        if (!objectp->isDead())
        {
            if (sweep_on && objectp->getPCode() == LL_PCODE_VOLUME)
            {
                // (setPixelAreaAndAngle of a volume returns at once: it works per face.) A visible rigged volume reads its avatar's joints: the main thread's, done while the pool works on the others
                LLVOVolume* volume = static_cast<LLVOVolume*>(objectp);
                if (volume->mDrawable.notNull() && volume->mDrawable->isState(LLDrawable::RIGGED | LLDrawable::RIGGED_CHILD) && volume->isVisible())
                {
                    main_volumes.push_back(volume);
                }
                else
                {
                    sweep_volumes.push_back(volume);
                }
                continue;
            }
            //  Update distance & gpw
            objectp->setPixelAreaAndAngle(agent); // Also sets the approx. pixel area
            objectp->updateTextures();  // Update the image levels of textures for this object.
        }
    }
    if (!sweep_volumes.empty() || !main_volumes.empty())
    {
        RK_CPU_ZONE("objects: face sizes of the slice (pool jobs + join)");
        const size_t count = sweep_volumes.size();
        sweep_results.assign(count, 0);
        RKForkJoinPool* pool = RKForkJoinPool::shared();
        constexpr size_t kChunk = 16;
        const std::function<void(size_t)> job = [](size_t c)
        {
            const size_t end = std::min(sweep_volumes.size(), (c + 1) * kChunk);
            for (size_t k = c * kChunk; k < end; ++k)
            {
                sweep_volumes[k]->updateTextureVirtualSize(false, &sweep_results[k]);
            }
        };
        const size_t chunks = (count + kChunk - 1) / kChunk;
        RKForkJoinPool::Handle handle;
        if (pool && count >= 32)
        {
            RKForkJoinPool::Label label("objects: face sizes");
            handle = pool->launch(chunks, job, true);       // (the jobs read faces and drawable flags only: none of the pipeline's queues; the main thread's share below writes them)
        }
        // the main thread's share, beside the jobs: the visible rigged volumes (their faces read the avatar's joints)
        for (LLVOVolume* volume : main_volumes)
        {
            volume->updateTextures();
        }
        if (handle.valid())
        {
            pool->join(handle);
        }
        else
        {
            for (size_t c = 0; c < chunks; ++c)
            {
                job(c);
            }
        }
        static U64 sweeps = 0, swept = 0, kept_main = 0, handed_back = 0, crossed = 0;
        ++sweeps;
        swept += count;
        kept_main += main_volumes.size();
        for (size_t k = 0; k < count; ++k)
        {
            if (sweep_results[k] & 1)
            {
                ++handed_back;
                sweep_volumes[k]->updateTextureVirtualSize();       // (the main thread's, whole)
            }
            if (sweep_results[k] & 2)
            {
                ++crossed;
                sweep_volumes[k]->markTextureAnimSizeCrossed();
            }
        }
        if (rk_diag_on() && sweeps % 600 == 0)
        {
            RK_DIAG("FaceSweep") << "object face sizes as pool jobs: " << (double)swept / sweeps << " volumes a pass, kept on the main thread (visible rigged) " << (double)kept_main / sweeps << " a pass, handed back by the jobs " << (double)handed_back / std::max<U64>(swept, 1) * 100.0
                                 << " percent, texture animation size crossings " << crossed << " in " << sweeps << " passes" << LL_ENDL;
        }
    }

    mCurLazyUpdateIndex = max_value;
    if (mCurLazyUpdateIndex == mObjects.size())
    {
        // restart
        mCurLazyUpdateIndex = 0;
        mCurBin = 0; // keep in sync with index (mObjects.size() could have changed)
    }
    else
    {
        mCurBin = (mCurBin + 1) % NUM_BINS;
    }

#if 0
    // Slam priorities for textures that we care about (hovered, selected, and focused)
    // Hovered
    // Assumes only one level deep of parenting
    LLSelectNode* nodep = LLSelectMgr::instance().getHoverNode();
    if (nodep)
    {
        objectp = nodep->getObject();
        if (objectp)
        {
            objectp->boostTexturePriority();
        }
    }

    // Focused
    objectp = gAgentCamera.getFocusObject();
    if (objectp)
    {
        objectp->boostTexturePriority();
    }
#endif

    // Selected
    struct f : public LLSelectedObjectFunctor
    {
        virtual bool apply(LLViewerObject* objectp)
        {
            if (objectp)
            {
                objectp->boostTexturePriority();
            }
            return true;
        }
    } func;
    LLSelectMgr::getInstance()->getSelection()->applyToRootObjects(&func);

    LLVOAvatar::cullAvatarsByPixelArea();
}

// <FS> Stage 0 of doc/vulkan/ATTACHMENTS-design.md (RK_VK_ATTCENSUS=1): how much of the move chain belongs to attachments
RKAttCensus::Kind RKAttCensus::kindOf(const LLDrawable* drawable)
{
    const LLViewerObject* object = drawable ? drawable->getVObj() : nullptr;
    if (!object)
    {
        return OTHER;
    }
    const LLViewerObject* root = object->getRootEdit();
    if (!(object->isAttachment() || (root && root->isAttachment())))
    {
        return OTHER;
    }
    return drawable->isState(LLDrawable::RIGGED | LLDrawable::RIGGED_CHILD) ? RIGGED : RIGID;
}

void RKAttCensus::classify(const LLViewerObject* object, const LLDrawable* drawable)
{
    ++sReason[R_SEEN];
    bool not_plain = false;
    auto flag = [&](Reason r, bool condition)
    {
        if (condition)
        {
            ++sReason[r];
            not_plain = true;
        }
    };
    auto check = [&](const LLViewerObject* o)
    {
        const LLVOVolume* vol = dynamic_cast<const LLVOVolume*>(o);
        flag(R_SELECTED, o->isSelected());
        flag(R_FLEXIBLE, o->isFlexible());
        flag(R_ANIMATED, o->isAnimatedObject());
        flag(R_LIGHT, vol && vol->getIsLight());
        flag(R_SOUND, o->isAudioSource());
        flag(R_PARTICLES, o->isParticleSource());
    };
    check(object);
    flag(R_HUD, object->isHUDAttachment());
    if (object->numChildren() > 0)
    {
        ++sReason[R_LINKSET];
        sReason[R_CHILDREN] += (U64)object->numChildren();
        for (const LLPointer<LLViewerObject>& child : object->getChildren())
        {
            if (child.notNull())
            {
                check(child.get());
            }
        }
    }
    ++sReason[not_plain ? R_NOT_PLAIN : R_PLAIN];
    (void)drawable;
}

void RKAttCensus::frame()
{
    if (!sOn)
    {
        return;
    }
    const U32 frame_now = (U32)LLFrameTimer::getFrameCount();
    if (!sFrame0)
    {
        sFrame0 = frame_now;
        sQpc0 = std::chrono::duration_cast<std::chrono::nanoseconds>(std::chrono::steady_clock::now().time_since_epoch()).count();
        sTsc0 = now();
        return;
    }
    if (frame_now - sFrame0 < 600)
    {
        return;
    }
    const double N = (double)(frame_now - sFrame0);
    const long long wall = std::chrono::duration_cast<std::chrono::nanoseconds>(std::chrono::steady_clock::now().time_since_epoch()).count();
    const U64 tsc = now();
    const double ms_per_tick = (double)(wall - sQpc0) / 1.0e6 / (double)(tsc - sTsc0);
    static const char* const names[NKIND] = { "other", "rigid attachments", "rigged attachments" };
    auto line = [&](const char* what, const Cell (&cells)[NKIND])
    {
        std::string text;
        for (int k = 0; k < NKIND; ++k)
        {
            text += llformat(" | %s %.1f calls %.3f ms", names[k], (double)cells[k].mCalls / N, (double)cells[k].mTicks * ms_per_tick / N);
        }
        LL_INFOS("AttCensus") << what << " per frame:" << text << LL_ENDL;
    };
    line("drawable updateMove (inclusive of its partition move)", sDrawableMove);
    line("bridge updateMove (inclusive)", sBridgeMove);
    line("octree partition move (inclusive)", sPartitionMove);
    {
        std::string text;
        for (int k = 0; k < NKIND; ++k)
        {
            text += llformat(" | %s: moves that left their group %.1f, moved list entries %.1f (already moved this frame %.1f, moved by the list %.1f)", names[k], (double)sPartitionLeftGroup[k] / N,
                (double)sMovedListIter[k] / N, (double)sMovedListEarly[k] / N, (double)sMovedListByUpdate[k] / N);
        }
        LL_INFOS("AttCensus") << "partition moves and the moved list per frame:" << text << LL_ENDL;
    }
    {
        const double seen = (double)std::max<U64>(sReason[R_SEEN], 1);
        LL_INFOS("AttCensus") << llformat("rigid attachments per frame in the loop: %.1f (plain %.1f, not plain %.1f = %.0f %%); reasons (an attachment can have several): selected %.1f, flexible %.1f, animated object %.1f, light %.1f, sound %.1f, particles %.1f, HUD %.1f; linksets %.1f (%.1f children); avatars without the loop %.1f wearing %.1f attachments, avatars with the loop %.1f",
            (double)sReason[R_SEEN] / N, (double)sReason[R_PLAIN] / N, (double)sReason[R_NOT_PLAIN] / N, 100.0 * (double)sReason[R_NOT_PLAIN] / seen, (double)sReason[R_SELECTED] / N, (double)sReason[R_FLEXIBLE] / N,
            (double)sReason[R_ANIMATED] / N, (double)sReason[R_LIGHT] / N, (double)sReason[R_SOUND] / N, (double)sReason[R_PARTICLES] / N, (double)sReason[R_HUD] / N, (double)sReason[R_LINKSET] / N,
            (double)sReason[R_CHILDREN] / N, (double)sAvatarsHidden / N, (double)sAttachmentsOnHidden / N, (double)sAvatarsLooped / N) << LL_ENDL;
    }
    for (int k = 0; k < NKIND; ++k)
    {
        sDrawableMove[k] = sBridgeMove[k] = sPartitionMove[k] = Cell();
        sPartitionLeftGroup[k] = sMovedListIter[k] = sMovedListEarly[k] = sMovedListByUpdate[k] = 0;
    }
    for (int r = 0; r < R_COUNT; ++r)
    {
        sReason[r] = 0;
    }
    sAvatarsHidden = sAttachmentsOnHidden = sAvatarsLooped = 0;
    sFrame0 = frame_now;
    sQpc0 = wall;
    sTsc0 = tsc;
}

namespace
{
// Runs the deferred pose blend of every avatar in the batch, in parallel when
// that is worth it, then finishes their idle updates on the calling thread.
// <FS> RK_VK_AVCLASS=1 (a census, off by default): who is in the avatar motion batch and what each kind costs. Class: 0 the own avatar, 1 visible in the main view, 2 not visible in the main view but marked visible by another view
// (a shadow cascade), 3 visible in none; +4 when only the skeleton's matrices are worked out (a hidden avatar: no pose blend). Per class a frame: avatars, the blend time (on all threads), the completion time (main thread).
struct AvClassCensus
{
    std::atomic<U64> mBlendNs[8];
    U64 mCount[8] = {}, mCompleteNs[8] = {}, mFar[8] = {}, mBatches = 0;
    AvClassCensus() { for (auto& b : mBlendNs) { b.store(0); } }
};
AvClassCensus gAvClass;

// <FS> the palette join off the main thread: the palette jobs of the batch are launched at its end and joined later, before display() advances the frame
// count (they read it) or before a request for a palette, whichever comes first. The avatars of the batch are held here until then (the caller clears its list). The touch serial is taken at the launch: a joint
// touched while the jobs run makes the request rebuild that palette, it never reads one made from a half moved skeleton.
struct PalAsync
{
    RKForkJoinPool* mPool = nullptr;
    RKForkJoinPool::Handle mHandle;
    std::vector<LLPointer<LLVOAvatar> > mBatch;
    U32 mTarget = 0;
    U32 mSerial = 0;
    U64 mLaunches = 0, mWaited = 0, mTouched = 0, mWaitNs = 0, mDead = 0;
};
PalAsync sPalAsync;
std::atomic<bool> sPalAsyncActive{ false };

// <FS> D2b (PLAN-avatars-100.md): the pose blend of the avatars of the batch is launched in chunks of kChunk while the serial idle loop goes on (each avatar joins the batch at the
// end of its own serial part, LLVOAvatar::pushMotionBatch), and joined where the batch used to be run. The blend is the pose job of an avatar that nothing else reads or writes between the end of its serial part and the
// completion (the idle loop of an avatar and of the objects after it never reads another avatar's joints: attachments return early in LLViewerObject::idleUpdate), and it does not touch the pipeline's queues
// (the batch is launched neutral, as the palette jobs are). The control avatars worn by an avatar (hostJobOwned) are placed from their host's final pose: they stay in the second phase.
struct BlendChunk
{
    std::vector<LLVOAvatar*> mAvatars;      // (raw pointers: the batch holds the references until the completions)
    std::function<void(size_t)> mFn;
};
struct BlendOverlap
{
    static constexpr size_t kChunk = 8;
    std::vector<LLVOAvatar*> mPending;      // joined the batch, not launched yet
    std::vector<LLVOAvatar*> mHeld;         // rezzed animated objects: not launched before the avatar loop is over (their jobs read their object, and the loop starts and stops their animations)
    std::vector<std::pair<RKForkJoinPool::Handle, std::shared_ptr<BlendChunk> > > mFlight;
    U64 mBatches = 0, mChunks = 0, mLaunchedEarly = 0, mFinalLaunched = 0, mInline = 0;
} sBlendOverlap;

static void blend_overlap_launch(RKForkJoinPool* pool)
{
    std::shared_ptr<BlendChunk> chunk = std::make_shared<BlendChunk>();
    chunk->mAvatars.swap(sBlendOverlap.mPending);
    BlendChunk* raw = chunk.get();
    chunk->mFn = [raw](size_t k) { raw->mAvatars[k]->runDeferredMotionBlend(); };
    RKForkJoinPool::Label label("avatar motion batch (overlapped)");
    const RKForkJoinPool::Handle handle = pool->launch(chunk->mAvatars.size(), chunk->mFn, true);
    sBlendOverlap.mFlight.push_back(std::make_pair(handle, chunk));
    ++sBlendOverlap.mChunks;
}

static void blend_overlap_pushed(LLVOAvatar* avatar)
{
    if (RKAvatarTable::wave(avatar) > 0)        // (a later wave: placed and blended after the wave before it, see run_avatar_motion_batch)
    {
        return;
    }
    // <FS> a rezzed animated object is launched with the rest after the loop: its job reads its object, and the loop starts and stops its animations (a worn one is a later wave, above). An avatar on a seat is
    // launched as it joins: the objects and the seats are done before the first avatar (LLViewerObjectList::update).
    if (avatar->isControlAvatar())
    {
        sBlendOverlap.mHeld.push_back(avatar);
        return;
    }
    sBlendOverlap.mPending.push_back(avatar);
    if (sBlendOverlap.mPending.size() >= BlendOverlap::kChunk)
    {
        sBlendOverlap.mLaunchedEarly += sBlendOverlap.mPending.size();
        blend_overlap_launch(RKForkJoinPool::shared());
    }
}

// before the idle loop: the pushes launch chunks; after it (blend_overlap_end) they do not
static bool blend_overlap_begin()
{
    sBlendOverlap.mPending.clear();
    sBlendOverlap.mHeld.clear();
    sBlendOverlap.mFlight.clear();
    if (!RKForkJoinPool::shared() || RKAttCensus::sOn)
    {
        return false;
    }
    LLVOAvatar::sMotionBatchPushed = blend_overlap_pushed;
    return true;
}
static void blend_overlap_end()
{
    LLVOAvatar::sMotionBatchPushed = nullptr;
}

// where the batch's blend was run: launches the avatars not launched yet (the rest of the batch), joins every chunk; false = nothing was launched early (the caller runs the batch as it always did)
static bool blend_overlap_finish(RKForkJoinPool* pool)
{
    if (sBlendOverlap.mFlight.empty() && sBlendOverlap.mPending.empty() && sBlendOverlap.mHeld.empty())
    {
        return false;
    }
    // (the rezzed animated objects, held until the avatar loop was over)
    sBlendOverlap.mPending.insert(sBlendOverlap.mPending.end(), sBlendOverlap.mHeld.begin(), sBlendOverlap.mHeld.end());
    sBlendOverlap.mHeld.clear();
    if (!sBlendOverlap.mPending.empty())
    {
        if (pool && sBlendOverlap.mPending.size() >= 2)
        {
            sBlendOverlap.mFinalLaunched += sBlendOverlap.mPending.size();
            blend_overlap_launch(pool);
        }
        else
        {
            for (LLVOAvatar* a : sBlendOverlap.mPending)
            {
                a->runDeferredMotionBlend();
                ++sBlendOverlap.mInline;
            }
            sBlendOverlap.mPending.clear();
        }
    }
    for (auto& flight : sBlendOverlap.mFlight)
    {
        pool->join(flight.first);
    }
    sBlendOverlap.mFlight.clear();
    static U64 batches = 0;
    ++sBlendOverlap.mBatches;
    if (++batches % 6000 == 0)
    {
        RK_DIAG("BlendOverlap") << "pose blend overlapped with the idle loop (D2b): " << (double)sBlendOverlap.mChunks / sBlendOverlap.mBatches << " chunks a batch, " << (double)sBlendOverlap.mLaunchedEarly / sBlendOverlap.mBatches
            << " avatars launched during the loop, " << (double)sBlendOverlap.mFinalLaunched / sBlendOverlap.mBatches << " after it, " << (double)sBlendOverlap.mInline / sBlendOverlap.mBatches << " inline" << LL_ENDL;
    }
    return true;
}

void run_avatar_motion_batch(std::vector<LLPointer<LLVOAvatar> >& batch)
{
    LL_PROFILE_ZONE_SCOPED_CATEGORY_AVATAR;
    LLVOAvatar::sPalJobsJoin();     // (the jobs of an earlier batch whose frame never reached display(): done before a new batch starts)
    rk_skin_setup_pending();        // <FS> the skins a job could not set up (lldrawpool.cpp)

    static const bool av_class = getenv("RK_VK_AVCLASS") != nullptr;
    static std::vector<U8> av_cls;
    if (av_class)
    {
        av_cls.resize(batch.size());
        for (size_t i = 0; i < batch.size(); ++i)
        {
            LLVOAvatar* a = batch[i].get();
            U8 c = a->isSelf() ? 0 : a->isVisible() ? 1 : (a->mDrawable.notNull() && a->mDrawable->isVisible()) ? 2 : 3;
            if (a->isMatricesOnlyDeferred()) { c += 4; }
            av_cls[i] = c;
            ++gAvClass.mCount[c];
            if (a->mDrawable.notNull() && a->mDrawable->mDistanceWRTCamera > 60.f) { ++gAvClass.mFar[c]; }
        }
    }

    RKForkJoinPool* pool = RKForkJoinPool::shared();

    constexpr size_t MIN_PARALLEL_BATCH = 4;
    const std::function<void(size_t)> blend = [&batch](size_t index)
    {
        if (av_class)
        {
            const auto t0 = std::chrono::steady_clock::now();
            batch[index]->runDeferredMotionBlend();
            gAvClass.mBlendNs[av_cls[index]].fetch_add((U64)std::chrono::duration_cast<std::chrono::nanoseconds>(std::chrono::steady_clock::now() - t0).count(), std::memory_order_relaxed);
            return;
        }
        batch[index]->runDeferredMotionBlend();
    };
    // <FS> stage C5d: an animated object worn by an avatar (LLControlAvatar::hostJobOwned) is placed from the host's FINAL pose, after the host's completion (hover, overrides and the rest that the
    // completion changes after the pose job): its placement, its pose job and its completion are the second phase, after the completions of the first.
    // (the frame order by parents: the avatars of wave 0 first, then each later wave after the one before it; the wave is the row's, made once a frame in RKAvatarTable::beginFrame)
    static std::vector<size_t> phase1;
    static std::vector<std::vector<size_t> > later_waves;      // later_waves[w - 1]: the batch indices of wave w
    phase1.clear();
    for (std::vector<size_t>& wave_items : later_waves)
    {
        wave_items.clear();
    }
    for (size_t i = 0; i < batch.size(); ++i)
    {
        const U8 wave = RKAvatarTable::wave(batch[i].get());
        if (wave == 0)
        {
            phase1.push_back(i);
        }
        else
        {
            if (later_waves.size() < wave)
            {
                later_waves.resize(wave);
            }
            later_waves[wave - 1].push_back(i);
        }
    }
    if (pool && batch.size() >= MIN_PARALLEL_BATCH)
    {
        LL_PROFILE_ZONE_NAMED_CATEGORY_AVATAR("parallel motion blend");
        {
            RK_CPU_ZONE("motion batch: blend (launch to join)");
            if (!blend_overlap_finish(pool))        // (D2b: the blends launched during the idle loop are joined here; false = none were)
            {
                const std::function<void(size_t)> blend1 = [&blend](size_t k) { blend(phase1[k]); };
                pool->runLabeled("avatar motion batch", phase1.size(), blend1);
            }
        }

        // <FS> view rework A2: the attachment loops of the avatars of the batch run as pool jobs, each with its own record of the writes to shared state; the completion loop below replays
        // them in avatar order where the loop would have run. Not while the attachment census is on (its counters are shared).
        if (!RKAttCensus::sOn)
        {
            static std::vector<LLVOAvatar*> jobs;
            jobs.clear();
            for (LLPointer<LLVOAvatar>& avatar : batch)
            {
                if (avatar->canRunAttachmentJob())
                {
                    jobs.push_back(avatar.get());
                }
            }
            static U64 runs = 0, job_total = 0, batch_total = 0;
            if (jobs.size() >= 4)
            {
                const std::function<void(size_t)> att_job = [](size_t index) { jobs[index]->runAttachmentJob(); };
                // (asked here, on this thread: getObjectCount() cleans the selection's node list)
                { S32 on = 0; LLVOAvatar* owner = nullptr; LLVOAvatar::askAttachmentSelection(on, owner); LLVOAvatar::sAttachmentSelectedAvatar = owner; LLVOAvatar::sAttachmentSelectedForJobs = on; }
                { RK_CPU_ZONE("motion batch: attachment jobs (launch to join)"); pool->runLabeled("avatar attachments", jobs.size(), att_job); }
                LLVOAvatar::sAttachmentSelectedForJobs = -1;
                job_total += jobs.size();
            }
            batch_total += batch.size();
            if (++runs % 6000 == 0)
            {
                RK_DIAG("AvLedger") << "attachment loops as pool jobs: " << (double)job_total / runs << " avatars a batch run as jobs (of " << (double)batch_total / runs << " in the batch)" << LL_ENDL;
            }
        }
    }
    else
    {
        if (!blend_overlap_finish(pool))
        {
            for (size_t i : phase1)
            {
                batch[i]->runDeferredMotionBlend();
            }
        }
    }

    // <FS> stage C5d, the frame order by parents: a later wave (an animated object worn by an avatar is one wave after its host): each is placed (main thread) from its host's final pose, which the wave before made,
    // then their pose jobs run (the pool), then their completions (below)
    auto run_wave = [&](const std::vector<size_t>& items)
    {
        if (items.empty())
        {
            return;
        }
        for (size_t i : items)
        {
            static_cast<LLControlAvatar*>(batch[i].get())->placeFromHost();
        }
        if (pool && items.size() >= 2)
        {
            RK_CPU_ZONE("motion batch: blend of animated objects worn (launch to join)");
            const std::function<void(size_t)> blend2 = [&blend, &items](size_t k) { blend(items[k]); };
            pool->runLabeled("avatar motion batch (animated objects worn)", items.size(), blend2);
        }
        else
        {
            for (size_t i : items)
            {
                batch[i]->runDeferredMotionBlend();
            }
        }
    };

    if (av_class)
    {
        for (size_t i : phase1)
        {
            const auto t0 = std::chrono::steady_clock::now();
            batch[i]->completeDeferredMotionUpdate();
            gAvClass.mCompleteNs[av_cls[i]] += (U64)std::chrono::duration_cast<std::chrono::nanoseconds>(std::chrono::steady_clock::now() - t0).count();
        }
        for (const std::vector<size_t>& items : later_waves)
        {
            run_wave(items);
            for (size_t i : items)
            {
                const auto t0 = std::chrono::steady_clock::now();
                batch[i]->completeDeferredMotionUpdate();
                gAvClass.mCompleteNs[av_cls[i]] += (U64)std::chrono::duration_cast<std::chrono::nanoseconds>(std::chrono::steady_clock::now() - t0).count();
            }
        }
        if (++gAvClass.mBatches % 600 == 0)
        {
            static const char* const names[8] = { "own avatar", "visible in the main view", "visible only in another view", "visible in no view", "own avatar (matrices only)", "main view (matrices only)", "other view (matrices only)", "no view (matrices only)" };
            const double n = (double)gAvClass.mBatches;
            std::string text;
            double blend_all = 0.0, complete_all = 0.0;
            for (int c = 0; c < 8; ++c)
            {
                const double blend = (double)gAvClass.mBlendNs[c].exchange(0) / 1.0e6 / n, complete = (double)gAvClass.mCompleteNs[c] / 1.0e6 / n;
                blend_all += blend;
                complete_all += complete;
                if (gAvClass.mCount[c])
                {
                    text += llformat(" | %s: %.1f avatars (%.1f beyond 60 m), blend %.3f ms on all threads, completion %.3f ms on the main thread", names[c], (double)gAvClass.mCount[c] / n, (double)gAvClass.mFar[c] / n, blend, complete);
                }
                gAvClass.mCount[c] = gAvClass.mCompleteNs[c] = gAvClass.mFar[c] = 0;
            }
            LL_INFOS("AvClass") << "avatar motion batch per frame over " << gAvClass.mBatches << " batches: blend " << blend_all << " ms, completion " << complete_all << " ms" << text << LL_ENDL;
            gAvClass.mBatches = 0;
        }
    }
    else
    {
        RK_CPU_ZONE("motion batch: completions (main thread)");
        for (size_t i : phase1)
        {
            batch[i]->completeDeferredMotionUpdate();
        }
        for (const std::vector<size_t>& items : later_waves)
        {
            run_wave(items);
            for (size_t i : items)
            {
                batch[i]->completeDeferredMotionUpdate();
            }
        }
    }
    // <FS> PLAN-avatars.md stage B3a (RK_VK_PALJOB): the palettes of the avatars of the batch, rebuilt for the coming frame now that the skeletons are final (the completions made their last changes)
    {
        rk_frame_palette_prepare((U32)gFrameCount + 1);      // <FS> P1 step 2: the coming frame's palette list begins (and takes its arena) before the jobs write into it
        static const bool pal_time = getenv("RK_VK_PALTIME") != nullptr;
        const auto pal_t0 = pal_time ? std::chrono::steady_clock::now() : std::chrono::steady_clock::time_point();
        bool async_launched = false;
        if (pool && batch.size() >= MIN_PARALLEL_BATCH)
        {
            RK_CPU_ZONE("motion batch: palette jobs (launch only)");
            sPalAsync.mBatch = batch;
            sPalAsync.mTarget = (U32)gFrameCount + 1;
            LLVOAvatar::sPalJobDone();      // (the touch serial of the launch)
            sPalAsync.mSerial = LLJoint::sTouchSerial;
            sPalAsync.mPool = pool;
            static const std::function<void(size_t)> pal_job = [](size_t index) { sPalAsync.mBatch[index]->buildPalettesInJob(); };
            {
                RKForkJoinPool::Label label("avatar palettes");
                sPalAsync.mHandle = pool->launch(sPalAsync.mBatch.size(), pal_job, true);      // (the palette jobs read joints, skins and their own avatar's cache: none of the pipeline's queues)
            }
            sPalAsyncActive.store(true, std::memory_order_release);
            ++sPalAsync.mLaunches;
            async_launched = true;
        }
        else
        {
            for (LLPointer<LLVOAvatar>& avatar : batch)
            {
                avatar->buildPalettesInJob();
            }
        }
        if (!async_launched)
        {
            LLVOAvatar::sPalJobDone();
            if (rk_diag_on())
            {
                static U32 census_batches = 0;
                if (++census_batches % 600 == 0)
                {
                    LLVOAvatar::skinSharingCensus(batch);
                }
            }
            if (pal_time)
            {
                LLVOAvatar::sPalJobWallNsAdd((U64)std::chrono::duration_cast<std::chrono::nanoseconds>(std::chrono::steady_clock::now() - pal_t0).count());
            }
        }
    }
}
}

// <FS> the join of the palette jobs (see PalAsync above). Main thread only; any other thread, or no jobs running, returns at once.
void LLVOAvatar::sPalJobsJoin()
{
    if (!sPalAsyncActive.load(std::memory_order_acquire) || !on_main_thread())
    {
        return;
    }
    PalAsync& a = sPalAsync;
    const auto t0 = std::chrono::steady_clock::now();
    {
        RK_CPU_ZONE("palettes: join (wait for the jobs)");
        a.mPool->join(a.mHandle);
    }
    const U64 wait_ns = (U64)std::chrono::duration_cast<std::chrono::nanoseconds>(std::chrono::steady_clock::now() - t0).count();
    sPalAsyncActive.store(false, std::memory_order_release);
    a.mWaitNs += wait_ns;
    a.mWaited += wait_ns > 20000 ? 1 : 0;                     // (more than 20 us: the jobs were not done when the main thread came to join)
    // (a joint was touched between the launch and the join: the request rebuilds such a palette. Measured 2026-11-18: all of these are the login burst, a NEW avatar's buildCharacter from process_object_update, whose
    // joints no job reads; the count stays flat after the first 600 launches)
    a.mTouched += LLJoint::sTouchSerial != a.mSerial ? 1 : 0;
    for (LLPointer<LLVOAvatar>& av : a.mBatch)
    {
        a.mDead += av.notNull() && av->isDead() ? 1 : 0;       // (an avatar that died while its palette job ran or after it)
    }
    if (rk_diag_on())
    {
        static U32 census_batches = 0;
        if (++census_batches % 600 == 0)
        {
            LLVOAvatar::skinSharingCensus(a.mBatch);
        }
        if (a.mLaunches % 600 == 0)
        {
            RK_DIAG("PalJoin") << "palette jobs joined later: " << a.mLaunches << " launches, " << a.mWaited << " joins that had to wait (" << (double)a.mWaitNs / 1.0e3 / a.mLaunches << " us a join on average), "
                               << a.mTouched << " launches with a joint touched before the join, " << a.mDead << " avatars dead at the join" << LL_ENDL;
        }
    }
    a.mBatch.clear();
}

// <FS> objects step 2 (ownership): the moving volumes are updated a linkset at a time, root first, as pool jobs. A volume's update writes its own object and marks its drawable moved, which marks the root's drawable too
// (LLPipeline::markMoved): a linkset is one job's. The marks go to the job's ledger and are made after the join, in order. Everything else keeps the main thread and is done before the jobs: a worn object's marks reach
// the wearer's drawable and its seat, which may be one of these linksets, and trees and grass ask for rebuilds directly. With less than two jobs' worth the same updates are made here.
static void update_moving_linksets(std::vector<std::pair<LLViewerObject*, LLViewerObject*> >& moving, LLAgent& agent, const F64& frame_time)     // (the linkset's root, the object)
{
    constexpr size_t kChunk = 8;
    static std::vector<size_t> chunk_end;
    static std::vector<std::vector<LLPipeline::AvOp> > chunk_ops;
    static U64 frames = 0, job_frames = 0, in_jobs = 0, here = 0;

    std::stable_sort(moving.begin(), moving.end(), [](const std::pair<LLViewerObject*, LLViewerObject*>& a, const std::pair<LLViewerObject*, LLViewerObject*>& b)
    {
        return a.first != b.first ? a.first < b.first : (a.second == a.first && b.second != b.first);
    });
    chunk_end.clear();
    for (size_t i = 0, begin = 0; i < moving.size(); ++i)
    {
        if (i + 1 == moving.size() || (moving[i + 1].first != moving[i].first && i + 1 - begin >= kChunk))
        {
            chunk_end.push_back(i + 1);
            begin = i + 1;
        }
    }

    RKForkJoinPool* pool = RKForkJoinPool::shared();
    if (pool && chunk_end.size() >= 2)
    {
        RK_CPU_ZONE("objects: moving linksets (pool jobs + join)");
        LLViewerObject::primeMotionSettings();
        if (chunk_ops.size() < chunk_end.size())
        {
            chunk_ops.resize(chunk_end.size());
        }
        const std::function<void(size_t)> job = [&](size_t c)
        {
            std::vector<LLPipeline::AvOp>* saved = LLPipeline::sAvSink;
            LLPipeline::sAvSink = &chunk_ops[c];
            for (size_t k = c ? chunk_end[c - 1] : 0; k < chunk_end[c]; ++k)
            {
                moving[k].second->idleUpdate(agent, frame_time);
            }
            LLPipeline::sAvSink = saved;
        };
        {
            RKForkJoinPool::Label label("objects: moving linksets");
            pool->join(pool->launch(chunk_end.size(), job, true));      // (the jobs read none of the pipeline's queues: their marks are in their ledgers)
        }
        for (size_t c = 0; c < chunk_end.size(); ++c)
        {
            gPipeline.applyAvOps(chunk_ops[c]);
        }
        ++job_frames;
        in_jobs += moving.size();
    }
    else
    {
        for (const std::pair<LLViewerObject*, LLViewerObject*>& item : moving)
        {
            RK_CPU_ZONE("objectlist: idleUpdate (other objects)");
            item.second->idleUpdate(agent, frame_time);
        }
        here += moving.size();
    }
    if (rk_diag_on() && ++frames % 600 == 0)
    {
        RK_DIAG("ObjJobs") << "moving linksets: " << frames << " frames, in pool jobs on " << job_frames << " of them, objects updated in jobs " << in_jobs << ", on the main thread " << here << LL_ENDL;
    }
}

void LLViewerObjectList::update(LLAgent &agent)
{
    LL_PROFILE_ZONE_SCOPED_CATEGORY_NETWORK;
    // <FS:Ansariel> Speed up debug settings
    static LLCachedControl<bool> velocityInterpolate(gSavedSettings, "VelocityInterpolate");
    static LLCachedControl<bool> pingInterpolate(gSavedSettings, "PingInterpolate");
    static LLCachedControl<F32> interpolationTime(gSavedSettings, "InterpolationTime");
    static LLCachedControl<F32> interpolationPhaseOut(gSavedSettings, "InterpolationPhaseOut");
    static LLCachedControl<F32> regionCrossingInterpolationTime(gSavedSettings, "RegionCrossingInterpolationTime");
    static LLCachedControl<bool> animateTextures(gSavedSettings, "AnimateTextures");
    static LLCachedControl<bool> freezeTime(gSavedSettings, "FreezeTime");
    // </FS:Ansariel> Speed up debug settings

    // Update globals
    // </FS:Ansariel> Speed up debug settings
    //LLViewerObject::setVelocityInterpolate( gSavedSettings.getBOOL("VelocityInterpolate") );
    //LLViewerObject::setPingInterpolate( gSavedSettings.getBOOL("PingInterpolate") );
    //
    //F32 interp_time = gSavedSettings.getF32("InterpolationTime");
    //F32 phase_out_time = gSavedSettings.getF32("InterpolationPhaseOut");
    //F32 region_interp_time = llclamp(gSavedSettings.getF32("RegionCrossingInterpolationTime"), 0.5f, 5.f);
    LLViewerObject::setVelocityInterpolate(velocityInterpolate);
    LLViewerObject::setPingInterpolate(pingInterpolate);

    F32 interp_time = (F32)interpolationTime;
    F32 phase_out_time = (F32)interpolationPhaseOut;
    F32 region_interp_time = llclamp(regionCrossingInterpolationTime(), 0.5f, 5.f);
    // </FS:Ansariel> Speed up debug settings
    if (interp_time < 0.0 ||
        phase_out_time < 0.0 ||
        phase_out_time > interp_time)
    {
        LL_WARNS() << "Invalid values for InterpolationTime or InterpolationPhaseOut, resetting to defaults" << LL_ENDL;
        interp_time = 3.0f;
        phase_out_time = 1.0f;
    }
    LLViewerObject::setPhaseOutUpdateInterpolationTime( interp_time );
    LLViewerObject::setMaxUpdateInterpolationTime( phase_out_time );
    LLViewerObject::setMaxRegionCrossingInterpolationTime(region_interp_time);

    // <FS:Ansariel> Speed up debug settings
    //gAnimateTextures = gSavedSettings.getBOOL("AnimateTextures");
    gAnimateTextures = animateTextures;
    // </FS:Ansariel> Speed up debug settings

    // update global timer
    F32 last_time = gFrameTimeSeconds;
    // <FS> Rekindled 2026-11-24: the simulation clock (llframetimer.cpp), the same one the frame timers use: the frame start with even steps under vsync, not the real time at this call
    U64 sim_time = LLFrameTimer::getSimTotalTime();
    U64Microseconds time = totalTime();              // this will become the new gFrameTime when the update is done
    if (sim_time)
    {
        time = U64Microseconds(sim_time);
    }
    // Time _can_ go backwards, for example if the user changes the system clock.
    // It doesn't cause any fatal problems (just some oddness with stats), so we shouldn't assert here.
//  llassert(time > gFrameTime);
    F64Seconds time_diff = time - gFrameTime;
    gFrameTime  = time;
    F64Seconds time_since_start = gFrameTime - gStartTime;
    gFrameTimeSeconds = time_since_start;

    gFrameIntervalSeconds = gFrameTimeSeconds - last_time;
    if (gFrameIntervalSeconds < 0.f)
    {
        gFrameIntervalSeconds = 0.f;
    }

    //clear avatar LOD change counter
    LLVOAvatar::sNumLODChangesThisFrame = 0;
    RKAttCensus::frame();
    gPipeline.sceneStateCensus();
    ItemCensus::frame();
    HitchWatch::frame();
    gPipeline.pinMainThread();
    gPipeline.cpuProbe();
    gPipeline.releaseScan();

    const F64 frame_time = LLFrameTimer::getElapsedSeconds();

    LLViewerObject *objectp = NULL;

    // Make a copy of the list in case something in idleUpdate() messes with it
    static std::vector<LLViewerObject*> idle_list;

    U32 idle_count = 0;
    mNumAvatars = 0;

    {
        for (std::vector<LLPointer<LLViewerObject> >::iterator active_iter = mActiveObjects.begin();
            active_iter != mActiveObjects.end(); active_iter++)
        {
            objectp = *active_iter;
            if (objectp)
            {
                if (idle_count >= idle_list.size())
                {
                    idle_list.push_back( objectp );
                }
                else
                {
                    idle_list[idle_count] = objectp;
                }
                ++idle_count;
                if (objectp->isAvatar())
                {
                    mNumAvatars++;
                }
            }
            else
            {   // There shouldn't be any NULL pointers in the list, but they have caused
                // crashes before.  This may be idleUpdate() messing with the list.
                LL_WARNS() << "LLViewerObjectList::update has a NULL objectp" << LL_ENDL;
            }
        }
    }

    std::vector<LLViewerObject*>::iterator idle_end = idle_list.begin()+idle_count;

    LLVOAvatar::beginFrameShared();        // <FS> ownership map step A: the facts the avatars' update reads that were statics written from the avatar loop, made once here
    LLViewerObject::takeCircuitSnapshot(); // <FS> ownership map step B: the simulator circuits the motion interpolation's phase out looks at, copied once here (any thread may then read them)
    // <FS> the batch the avatars' pool jobs are collected into: set before the rows are made, which plan the jobs (canDeferMotionUpdate asks for it)
    static std::vector<LLPointer<LLVOAvatar> > motion_batch;
    motion_batch.clear();
    LLVOAvatar::sMotionUpdateBatch = &motion_batch;
    { RK_CPU_ZONE("objectlist: avatar table (beginFrame)"); RKAvatarTable::beginFrame(idle_list, idle_count); }      // <FS> PLAN-avatars.md stage A: the avatars' mode for this frame, decided in one place (and the pool jobs' plan, step B)

    // <FS:Ansariel> Speed up debug settings
    //if (gSavedSettings.getBOOL("FreezeTime"))
    if (freezeTime)
    // </FS:Ansariel> Speed up debug settings
    {

        for (std::vector<LLViewerObject*>::iterator iter = idle_list.begin();
            iter != idle_end; iter++)
        {
            objectp = *iter;
            if (objectp->isAvatar())
            {
                objectp->idleUpdate(agent, frame_time);
            }
        }
        // <FS> freeze frame: the avatars' jobs and completions run as in any frame (their animations are paused)
        LLVOAvatar::sMotionUpdateBatch = nullptr;
        if (!motion_batch.empty())
        {
            { RK_CPU_ZONE("objectlist: avatar motion batch"); run_avatar_motion_batch(motion_batch); }
            motion_batch.clear();
        }
        LLVOAvatar::applyFrameStamps();
        RKAvatarTable::endFrame();
    }
    else
    {
        // <FS> Optionally update other avatars' animations in parallel: the
        // serial part of each avatar's update runs in this loop, the pose
        // blend is collected into the batch and run below.
        blend_overlap_begin();      // <FS> D2b: the avatars' pose blends are launched as they join the batch

        const auto idle_one = [&](LLViewerObject* object)
        {
            llassert(object->isActive());
            if (ItemCensus::on())
            {
                ItemCensus::Slot cls = ItemCensus::IDLE_AV;
                if (!object->isAvatar())
                {
                    cls = object->isAttachment() ? ItemCensus::IDLE_ATT
                        : (object->getVelocity().isExactlyZero() && object->getAcceleration().isExactlyZero() && object->getAngularVelocity().isExactlyZero()) ? ItemCensus::IDLE_STILL : ItemCensus::IDLE_MOVING;
                    if (cls == ItemCensus::IDLE_STILL)
                    {
                        ItemCensus::add(cls, object->mDrawable.notNull() ? 1 : 0);
                    }
                }
                ItemCensus::Scope census_scope(cls);
                object->idleUpdate(agent, frame_time);
            }
            else
            {
                RK_CPU_ZONE(object->isAvatar() ? "objectlist: idleUpdate (avatars)" : "objectlist: idleUpdate (other objects)");
                object->idleUpdate(agent, frame_time);
            }
        };

        // <FS> the frame order by parents, objects: everything that is not an avatar first, then each occupied seat once, then the avatars. A sitter is placed from its seat's world transform, so every write of a
        // seat is made before the first avatar's job can be launched (a seat used to be moved from inside the avatar loop, by each of its sitters).
        {
            static std::vector<std::pair<LLViewerObject*, LLViewerObject*> > moving;       // (the linkset's root, the object)
            moving.clear();
            for (std::vector<LLViewerObject*>::iterator idle_iter = idle_list.begin(); idle_iter != idle_end; idle_iter++)
            {
                LLViewerObject* object = *idle_iter;
                if (object->isAvatar())
                {
                    continue;
                }
                // (the item census times the objects one by one: they all take the main thread's way then)
                if (object->getPCode() == LL_PCODE_VOLUME && !object->isAttachment() && !ItemCensus::on())
                {
                    LLViewerObject* root = object->getRootEdit();
                    if (!root->getParent() && !root->isAttachment())
                    {
                        moving.emplace_back(root, object);
                        continue;
                    }
                }
                idle_one(object);
            }
            update_moving_linksets(moving, agent, frame_time);
        }
        {
            RK_CPU_ZONE("objectlist: seat moves");
            for (std::vector<LLViewerObject*>::iterator idle_iter = idle_list.begin(); idle_iter != idle_end; idle_iter++)
            {
                if ((*idle_iter)->isAvatar())
                {
                    static_cast<LLVOAvatar*>(*idle_iter)->moveSeat();
                }
            }
        }
        for (std::vector<LLViewerObject*>::iterator idle_iter = idle_list.begin(); idle_iter != idle_end; idle_iter++)
        {
            if ((*idle_iter)->isAvatar())
            {
                idle_one(*idle_iter);
            }
        }

        LLVOAvatar::sMotionUpdateBatch = nullptr;
        blend_overlap_end();
        if (!motion_batch.empty())
        {
            { RK_CPU_ZONE("objectlist: avatar motion batch"); run_avatar_motion_batch(motion_batch); }
            motion_batch.clear();
        }
        LLVOAvatar::applyFrameStamps(); // <FS> the face stamps of the avatars' ledgers, checked by row and made once for the frame
        RKAvatarTable::endFrame();      // <FS> PLAN-avatars.md stage A step 4: the facts of the avatars' update are final: the render side reads them from the rows
        // </FS>

        //update flexible objects
        { RK_CPU_ZONE("objectlist: flexible objects"); LLVolumeImplFlexible::updateClass(); }

        //update animated textures
        if (gAnimateTextures)
        {
            { RK_CPU_ZONE("objectlist: animated textures"); LLViewerTextureAnim::updateClass(); }
        }
    }



    { RK_CPU_ZONE("objectlist: fetchObjectCosts"); fetchObjectCosts(); }
    { RK_CPU_ZONE("objectlist: fetchPhysicsFlags"); fetchPhysicsFlags(); }

    // update max computed render cost
    { RK_CPU_ZONE("objectlist: updateRenderComplexity"); LLVOVolume::updateRenderComplexity(); }

    // compute all sorts of time-based stats
    // don't factor frames that were paused into the stats
    if (! mWasPaused)
    {
        { RK_CPU_ZONE("objectlist: frame stats"); LLViewerStats::getInstance()->updateFrameStats(time_diff); }
    }

    /*
    // Debugging code for viewing orphans, and orphaned parents
    LLUUID id;
    for (i = 0; i < mOrphanParents.size(); i++)
    {
        id = sIndexAndLocalIDToUUID[mOrphanParents[i]];
        LLViewerObject *objectp = findObject(id);
        if (objectp)
        {
            std::string id_str;
            objectp->mID.toString(id_str);
            std::string tmpstr = std::string("Par:  ") + id_str;
            addDebugBeacon(objectp->getPositionAgent(),
                            tmpstr,
                            LLColor4(1.f,0.f,0.f,1.f),
                            LLColor4(1.f,1.f,1.f,1.f));
        }
    }

    LLColor4 text_color;
    for (i = 0; i < mOrphanChildren.size(); i++)
    {
        OrphanInfo oi = mOrphanChildren[i];
        LLViewerObject *objectp = findObject(oi.mChildInfo);
        if (objectp)
        {
            std::string id_str;
            objectp->mID.toString(id_str);
            std::string tmpstr;
            if (objectp->getParent())
            {
                tmpstr = std::string("ChP:  ") + id_str;
                text_color = LLColor4(0.f, 1.f, 0.f, 1.f);
            }
            else
            {
                tmpstr = std::string("ChNoP:    ") + id_str;
                text_color = LLColor4(1.f, 0.f, 0.f, 1.f);
            }
            id = sIndexAndLocalIDToUUID[oi.mParentInfo];
            addDebugBeacon(objectp->getPositionAgent() + LLVector3(0.f, 0.f, -0.25f),
                            tmpstr,
                            LLColor4(0.25f,0.25f,0.25f,1.f),
                            text_color);
        }
        i++;
    }
    */

    sample(LLStatViewer::NUM_OBJECTS, mObjects.size());
    sample(LLStatViewer::NUM_ACTIVE_OBJECTS, idle_count);
}

void LLViewerObjectList::fetchObjectCosts()
{
    // issue http request for stale object physics costs
    if (!mStaleObjectCost.empty())
    {
        // <FS:Ansariel> FIRE-5496: Missing LI for objects outside agent's region
        //LLViewerRegion* regionp = gAgent.getRegion();

        //if (regionp)
        //{
        //  std::string url = regionp->getCapability("GetObjectCost");

        //  if (!url.empty())
        //  {
  //              LLCoros::instance().launch("LLViewerObjectList::fetchObjectCostsCoro",
  //                  boost::bind(&LLViewerObjectList::fetchObjectCostsCoro, this, url));
        //  }
        //  else
        //  {
        //      mStaleObjectCost.clear();
        //      mPendingObjectCost.clear();
        //  }
        //}

        std::map<LLViewerRegion*, uuid_set_t> regionObjectMap{};

        // Swap it for thread safety since we're going to iterate over it
        uuid_set_t staleObjectCostIds{};
        staleObjectCostIds.swap(mStaleObjectCost);

        for (const auto& staleObjectId : staleObjectCostIds)
        {
            LLViewerObject* staleObject = findObject(staleObjectId);
            if (staleObject && staleObject->getRegion())
            {
                if (regionObjectMap.find(staleObject->getRegion()) == regionObjectMap.end())
                {
                    regionObjectMap.insert(std::make_pair(staleObject->getRegion(), uuid_set_t()));
                }

                regionObjectMap[staleObject->getRegion()].insert(staleObjectId);
            }
        }

        for (auto region : regionObjectMap)
        {
            std::string url = region.first->getCapability("GetObjectCost");

            if (!url.empty())
            {
                LLCoros::instance().launch("LLViewerObjectList::fetchObjectCostsCoro",
                    boost::bind(&LLViewerObjectList::fetchObjectCostsCoro, this, url, region.second));
            }
            else
            {
                for (const auto& objectId : region.second)
                {
                    mPendingObjectCost.erase(objectId);
                }
            }
        }
        // </FS:Ansariel>
    }
}

/*static*/
void LLViewerObjectList::reportObjectCostFailure(LLSD &objectList)
{
    // TODO*: No more hard coding
    for (LLSD::array_iterator it = objectList.beginArray(); it != objectList.endArray(); ++it)
    {
        gObjectList.onObjectCostFetchFailure(it->asUUID());
    }
}


// <FS:Ansariel> FIRE-5496: Missing LI for objects outside agent's region
//void LLViewerObjectList::fetchObjectCostsCoro(std::string url)
void LLViewerObjectList::fetchObjectCostsCoro(std::string url, uuid_set_t staleObjects)
{
    LLCore::HttpRequest::policy_t httpPolicy(LLCore::HttpRequest::DEFAULT_POLICY_ID);
    LLCoreHttpUtil::HttpCoroutineAdapter::ptr_t
        httpAdapter = std::make_shared<LLCoreHttpUtil::HttpCoroutineAdapter>("fetchObjectCostsCoro", httpPolicy);
    LLCore::HttpRequest::ptr_t httpRequest = std::make_shared<LLCore::HttpRequest>();



    uuid_set_t diff;

    // <FS:Ansariel> FIRE-5496: Missing LI for objects outside agent's region
    //std::set_difference(mStaleObjectCost.begin(), mStaleObjectCost.end(),
    //    mPendingObjectCost.begin(), mPendingObjectCost.end(),
    //    std::inserter(diff, diff.begin()));

    //mStaleObjectCost.clear();
    std::set_difference(staleObjects.begin(), staleObjects.end(),
        mPendingObjectCost.begin(), mPendingObjectCost.end(),
        std::inserter(diff, diff.begin()));
    // </FS:Ansariel>

    if (diff.empty())
    {
        LL_DEBUGS() << "No outstanding object IDs to request. Pending count: " << mPendingObjectCost.size() << LL_ENDL;
        return;
    }

    LLSD idList(LLSD::emptyArray());

    for (uuid_set_t::iterator it = diff.begin(); it != diff.end(); ++it)
    {
        idList.append(*it);
    }

    mPendingObjectCost.insert(diff.begin(), diff.end());

    LLSD postData = LLSD::emptyMap();

    postData["object_ids"] = idList;

    LLSD result = httpAdapter->postAndSuspend(httpRequest, url, postData);

    LLSD httpResults = result[LLCoreHttpUtil::HttpCoroutineAdapter::HTTP_RESULTS];
    LLCore::HttpStatus status = LLCoreHttpUtil::HttpCoroutineAdapter::getStatusFromLLSD(httpResults);

    if (!status || result.has("error"))
    {
        if (result.has("error"))
        {
            LL_WARNS() << "Application level error when fetching object "
                << "cost.  Message: " << result["error"]["message"].asString()
                << ", identifier: " << result["error"]["identifier"].asString()
                << LL_ENDL;

            // TODO*: Adaptively adjust request size if the
            // service says we've requested too many and retry
        }
        reportObjectCostFailure(idList);

        return;
    }

    // Success, grab the resource cost and linked set costs
    // for an object if one was returned
    for (LLSD::array_iterator it = idList.beginArray(); it != idList.endArray(); ++it)
    {
        LLUUID objectId = it->asUUID();

        // Object could have been added to the mStaleObjectCost after request started
        mStaleObjectCost.erase(objectId);
        mPendingObjectCost.erase(objectId);

        // Check to see if the request contains data for the object
        if (result.has(it->asString()))
        {
            LLSD objectData = result[it->asString()];

            F32 linkCost = (F32)objectData["linked_set_resource_cost"].asReal();
            F32 objectCost = (F32)objectData["resource_cost"].asReal();
            F32 physicsCost = (F32)objectData["physics_cost"].asReal();
            F32 linkPhysicsCost = (F32)objectData["linked_set_physics_cost"].asReal();

            gObjectList.updateObjectCost(objectId, objectCost, linkCost, physicsCost, linkPhysicsCost);

            // <FS:Cron> area search
            // Update area search to have current information.
            FSAreaSearch* area_search_floater = LLFloaterReg::findTypedInstance<FSAreaSearch>("area_search");
            if (area_search_floater)
            {
                area_search_floater->updateObjectCosts(objectId, objectCost, linkCost, physicsCost, linkPhysicsCost);
            }
            // </FS:Cron> area search
        }
        else
        {
            // TODO*: Give user feedback about the missing data?
            gObjectList.onObjectCostFetchFailure(objectId);
        }
    }

}

void LLViewerObjectList::fetchPhysicsFlags()
{
    // issue http request for stale object physics flags
    if (!mStalePhysicsFlags.empty())
    {
        LLViewerRegion* regionp = gAgent.getRegion();

        if (regionp)
        {
            std::string url = regionp->getCapability("GetObjectPhysicsData");

            if (!url.empty())
            {
                LLCoros::instance().launch("LLViewerObjectList::fetchPhisicsFlagsCoro",
                    boost::bind(&LLViewerObjectList::fetchPhisicsFlagsCoro, this, url));
            }
            else
            {
                mStalePhysicsFlags.clear();
                mPendingPhysicsFlags.clear();
            }
        }
    }
}

/*static*/
void LLViewerObjectList::reportPhysicsFlagFailure(LLSD &objectList)
{
    // TODO*: No more hard coding
    for (LLSD::array_iterator it = objectList.beginArray(); it != objectList.endArray(); ++it)
    {
        gObjectList.onPhysicsFlagsFetchFailure(it->asUUID());
    }
}

void LLViewerObjectList::fetchPhisicsFlagsCoro(std::string url)
{
    LLCore::HttpRequest::policy_t httpPolicy(LLCore::HttpRequest::DEFAULT_POLICY_ID);
    LLCoreHttpUtil::HttpCoroutineAdapter::ptr_t
        httpAdapter = std::make_shared<LLCoreHttpUtil::HttpCoroutineAdapter>("fetchPhisicsFlagsCoro", httpPolicy);
    LLCore::HttpRequest::ptr_t httpRequest = std::make_shared<LLCore::HttpRequest>();

    LLSD idList;
    U32 objectIndex = 0;

    for (uuid_set_t::iterator it = mStalePhysicsFlags.begin(); it != mStalePhysicsFlags.end();)
    {
        // Check to see if a request for this object
        // has already been made.
        if (mPendingPhysicsFlags.find(*it) == mPendingPhysicsFlags.end())
        {
            mPendingPhysicsFlags.insert(*it);
            idList[objectIndex++] = *it;
        }

        mStalePhysicsFlags.erase(it++);

        if (objectIndex >= MAX_CONCURRENT_PHYSICS_REQUESTS)
        {
            break;
        }
    }

    if (idList.size() < 1)
    {
        LL_DEBUGS() << "No outstanding object physics flags to request." << LL_ENDL;
        return;
    }

    LLSD postData = LLSD::emptyMap();

    postData["object_ids"] = idList;

    LLSD result = httpAdapter->postAndSuspend(httpRequest, url, postData);

    LLSD httpResults = result[LLCoreHttpUtil::HttpCoroutineAdapter::HTTP_RESULTS];
    LLCore::HttpStatus status = LLCoreHttpUtil::HttpCoroutineAdapter::getStatusFromLLSD(httpResults);

    if (!status || result.has("error"))
    {
        if (result.has("error"))
        {
            LL_WARNS() << "Application level error when fetching object "
                << "physics flags.  Message: " << result["error"]["message"].asString()
                << ", identifier: " << result["error"]["identifier"].asString()
                << LL_ENDL;

            // TODO*: Adaptively adjust request size if the
            // service says we've requested too many and retry
        }
        reportPhysicsFlagFailure(idList);

        return;
    }

    // Success, grab the resource cost and linked set costs
    // for an object if one was returned
    for (LLSD::array_iterator it = idList.beginArray(); it != idList.endArray(); ++it)
    {
        LLUUID objectId = it->asUUID();

        // Check to see if the request contains data for the object
        if (result.has(it->asString()))
        {
            const LLSD& data = result[it->asString()];

            S32 shapeType = data["PhysicsShapeType"].asInteger();

            gObjectList.updatePhysicsShapeType(objectId, shapeType);

            if (data.has("Density"))
            {
                F32 density = (F32)data["Density"].asReal();
                F32 friction = (F32)data["Friction"].asReal();
                F32 restitution = (F32)data["Restitution"].asReal();
                F32 gravityMult = (F32)data["GravityMultiplier"].asReal();

                gObjectList.updatePhysicsProperties(objectId, density,
                    friction, restitution, gravityMult);
            }
        }
        else
        {
            // TODO*: Give user feedback about the missing data?
            gObjectList.onPhysicsFlagsFetchFailure(objectId);
        }
    }
}

void LLViewerObjectList::clearDebugText()
{
    for (vobj_list_t::iterator iter = mObjects.begin(); iter != mObjects.end(); ++iter)
    {
        (*iter)->restoreHudText();
    }
}


void LLViewerObjectList::cleanupReferences(LLViewerObject *objectp)
{
    LL_PROFILE_ZONE_SCOPED_CATEGORY_NETWORK;
    // <FS:Beq> FIRE-30694 DeadObject Spam - handle new_dead_object properly and closer to source
    // bool new_dead_object = true;
    if (mDeadObjects.find(objectp->mID) != mDeadObjects.end())
    {
    // <FS:Beq> FIRE-30694 DeadObject Spam
    // LL_INFOS() << "Object " << objectp->mID << " already on dead list!" << LL_ENDL;
    //  new_dead_object = false;
        LL_DEBUGS() << "Object " << objectp->mID << " already on dead list!" << LL_ENDL;
    // </FS:Beq>
    }
    // <FS:Beq> detect but still delete dupes
    // else
    {
    // <FS:Beq> FIRE-30694 DeadObject Spam
    //  mDeadObjects.insert(objectp->mID);
        mDeadObjects.insert( objectp->mID );
        mNumDeadObjects++;
        llassert( mNumDeadObjects == mDeadObjects.size() );
    // </FS:Beq>
    }

    // Cleanup any references we have to this object
    // Remove from object map so noone can look it up.

    LL_DEBUGS("ObjectUpdate") << " dereferencing id " << objectp->mID << LL_ENDL;

    mUUIDObjectMap.erase(objectp->mID);

    //if (objectp->getRegion())
    //{
    //  LL_INFOS() << "cleanupReferences removing object from table, local ID " << objectp->mLocalID << ", ip "
    //              << objectp->getRegion()->getHost().getAddress() << ":"
    //              << objectp->getRegion()->getHost().getPort() << LL_ENDL;
    //}

    removeFromLocalIDTable(objectp);

    if (objectp->onActiveList())
    {
        //LL_INFOS() << "Removing " << objectp->mID << " " << objectp->getPCodeString() << " from active list in cleanupReferences." << LL_ENDL;
        objectp->setOnActiveList(false);
        removeFromActiveList(objectp);
    }

    if (objectp->isOnMap())
    {
        removeFromMap(objectp);
    }

    // Don't clean up mObject references, these will be cleaned up more efficiently later!

    // <FS:Beq> FIRE-30694 DeadObject Spam
    // if(new_dead_object)
    // {
    //  mNumDeadObjects++;
    // }
}

bool LLViewerObjectList::killObject(LLViewerObject *objectp)
{
    LL_PROFILE_ZONE_SCOPED;
    // Don't ever kill gAgentAvatarp, just force it to the agent's region
    // unless region is NULL which is assumed to mean you are logging out.
    if ((objectp == gAgentAvatarp) && gAgent.getRegion())
    {
        objectp->setRegion(gAgent.getRegion());
        return false;
    }

    // When we're killing objects, all we do is mark them as dead.
    // We clean up the dead objects later.

    if (objectp)
    {
        // We are going to cleanup a lot of smart pointers to this object, they might be last,
        // and object being NULLed while inside it's own function won't be pretty
        // so create a pointer to make sure object will stay alive untill markDead() finishes
        LLPointer<LLViewerObject> sp(objectp);
        sp->markDead(); // does the right thing if object already dead
        return true;
    }

    return false;
}

// <FS:Beq> Animated Objects kill switch
void LLViewerObjectList::killAnimatedObjects()
{
    LLViewerObject *objectp;

    for (auto iter = mObjects.begin(); iter != mObjects.end(); ++iter)
    {
        objectp = *iter;

        if (objectp->isAnimatedObject())
        {
            killObject(objectp);
            if (LLViewerRegion::sVOCacheCullingEnabled && objectp->getRegion())
            {
                objectp->getRegion()->killCacheEntry(objectp->getLocalID());
            }
        }
    }

    cleanDeadObjects(false);
}
// </FS:Beq>

void LLViewerObjectList::killObjects(LLViewerRegion *regionp)
{
    LL_PROFILE_ZONE_SCOPED;
    LLViewerObject *objectp;


    for (vobj_list_t::iterator iter = mObjects.begin(); iter != mObjects.end(); ++iter)
    {
        objectp = *iter;

        if (objectp->mRegionp == regionp)
        {
            killObject(objectp);
        }
    }

    // Have to clean right away because the region is becoming invalid.
    cleanDeadObjects(false);
}

void LLViewerObjectList::killAllObjects()
{
    // Used only on global destruction.

    // Mass cleanup to not clear lists one item at a time
    mIndexAndLocalIDToUUID.clear();
    mActiveObjects.clear();
    mMapObjects.clear();

    LLViewerObject *objectp;
    for (vobj_list_t::iterator iter = mObjects.begin(); iter != mObjects.end(); ++iter)
    {
        objectp = *iter;
        objectp->setOnActiveList(false);
        objectp->setListIndex(-1);
        objectp->mRegionIndex = 0;
        objectp->mOnMap = false;
        killObject(objectp);
        // Object must be dead, or it's the LLVOAvatarSelf which never dies.
        llassert((objectp == gAgentAvatarp) || objectp->isDead());
    }

    gMeshRepo.unregisterAllMeshes();

    cleanDeadObjects(false);

    if(!mObjects.empty())
    {
        LL_WARNS() << "LLViewerObjectList::killAllObjects still has entries in mObjects: " << mObjects.size() << LL_ENDL;
        mObjects.clear();
    }
}

void LLViewerObjectList::cleanDeadObjects(bool use_timer)
{
    // <FS:Beq/> FIRE-30694 DeadObject Spam
    llassert( mNumDeadObjects == mDeadObjects.size() );

    if (!mNumDeadObjects)
    {
        // No dead objects, don't need to scan object list.
        return;
    }

    LL_PROFILE_ZONE_SCOPED;

    // <FS:Beq/> FIRE-30694 DeadObject Spam
    S32 num_divergent = 0;
    S32 num_removed = 0;
    LLViewerObject *objectp;

    // <FS:Ansariel> Use timer for cleaning up dead objects
    static const F64 max_time = 0.01; // Let's try 10ms per frame
    LLTimer timer;
    // </FS:Ansariel>

    vobj_list_t::reverse_iterator target = mObjects.rbegin();

    vobj_list_t::iterator iter = mObjects.begin();
    for ( ; iter != mObjects.end(); )
    {
        // Scan for all of the dead objects and put them all on the end of the list with no ref count ops
        objectp = *iter;
        if (objectp == NULL)
        { //we caught up to the dead tail
            break;
        }

        if (objectp->isDead())
        {
            // <FS:Beq> FIRE-30694 DeadObject Spam
            // mDeadObjects.erase(objectp->mID); // <FS:Ansariel> Use timer for cleaning up dead objects
            auto delete_me = mDeadObjects.find(objectp->mID);
            if( delete_me !=mDeadObjects.end() )
            {
                mDeadObjects.erase( delete_me );
            }
            else
            {
                LL_WARNS() << "Attempt to delete object " << objectp->mID << " but object not in dead list" << LL_ENDL;
                num_divergent++; // this is the number we are adrift in the count
            }

            LLPointer<LLViewerObject>::swap(*iter, *target);
            *target = NULL;
            ++target;
            num_removed++;

            // <FS:Ansariel> Use timer for cleaning up dead objects
            //if (num_removed == mNumDeadObjects || iter->isNull())
            if (num_removed == mNumDeadObjects || iter->isNull() || (use_timer && timer.getElapsedTimeF64() > max_time))
            // </FS:Ansariel>
            {
                // We've cleaned up all of the dead objects or caught up to the dead tail
                break;
            }
        }
        else
        {
            ++iter;
        }
    }

    // <FS:Ansariel> Use timer for cleaning up dead objects
    //llassert(num_removed == mNumDeadObjects);

    ////erase as a block
    //mObjects.erase(mObjects.begin()+(mObjects.size()-mNumDeadObjects), mObjects.end());

    //// We've cleaned the global object list, now let's do some paranoia testing on objects
    //// before blowing away the dead list.
    //mDeadObjects.clear();
    //mNumDeadObjects = 0;
    mObjects.erase(mObjects.begin()+(mObjects.size()-num_removed), mObjects.end());
    mNumDeadObjects -= num_removed;

    // TODO(Beq) If this still happens, we ought to realign at this point. Do a full sweep and reset.
    if ( mNumDeadObjects != mDeadObjects.size() )
    {
        LL_WARNS_ONCE() << "Num dead objects (" << mNumDeadObjects << ") != dead object list size (" << mDeadObjects.size() << "),  deadlist discrepancy (" << num_divergent << ")" << LL_ENDL;
    }
    // </FS:Ansariel>
}

void LLViewerObjectList::removeFromActiveList(LLViewerObject* objectp)
{
    S32 idx = objectp->getListIndex();
    if (idx != -1)
    {
        objectp->setListIndex(-1);

        S32 size = (S32)mActiveObjects.size();
        if (size > 0) // mActiveObjects could have been cleaned already
        {
            // Remove by moving last element to this object's position

            llassert(idx < size); // idx should be always within mActiveObjects, unless killAllObjects was called
            llassert(mActiveObjects[idx] == objectp); // object should be there

            S32 last_index = size - 1;
            if (idx < last_index)
            {
                mActiveObjects[idx] = mActiveObjects[last_index];
                mActiveObjects[idx]->setListIndex(idx);
            } // else assume it's the last element, no need to swap
            mActiveObjects.pop_back();
        }
    }
}

void LLViewerObjectList::updateActive(LLViewerObject *objectp)
{
    LL_PROFILE_ZONE_SCOPED_CATEGORY_DRAWABLE;

    if (objectp->isDead())
    {
        return; // We don't update dead objects!
    }

    bool active = objectp->isActive();
    if (active != objectp->onActiveList())
    {
        if (active)
        {
            //LL_INFOS() << "Adding " << objectp->mID << " " << objectp->getPCodeString() << " to active list." << LL_ENDL;
            S32 idx = objectp->getListIndex();
            if (idx <= -1)
            {
                mActiveObjects.push_back(objectp);
                objectp->setListIndex(static_cast<S32>(mActiveObjects.size()) - 1);
            objectp->setOnActiveList(true);
            }
            else
            {
                llassert(idx < mActiveObjects.size());
                llassert(mActiveObjects[idx] == objectp);

                if (idx >= mActiveObjects.size() ||
                    mActiveObjects[idx] != objectp)
                {
                    LL_WARNS() << "Invalid object list index detected!" << LL_ENDL;
                }
            }
        }
        else
        {
            //LL_INFOS() << "Removing " << objectp->mID << " " << objectp->getPCodeString() << " from active list." << LL_ENDL;
            removeFromActiveList(objectp);
            objectp->setOnActiveList(false);
        }
    }

    //post condition: if object is active, it must be on the active list
    llassert(!active || std::find(mActiveObjects.begin(), mActiveObjects.end(), objectp) != mActiveObjects.end());

    //post condition: if object is not active, it must not be on the active list
    llassert(active || std::find(mActiveObjects.begin(), mActiveObjects.end(), objectp) == mActiveObjects.end());
}

void LLViewerObjectList::updateObjectCost(LLViewerObject* object)
{
    if (!object->isRoot())
    { //always fetch cost for the parent when fetching cost for children
        mStaleObjectCost.insert(((LLViewerObject*)object->getParent())->getID());
    }
    mStaleObjectCost.insert(object->getID());
}

void LLViewerObjectList::updateObjectCost(const LLUUID& object_id, F32 object_cost, F32 link_cost, F32 physics_cost, F32 link_physics_cost)
{
    LLViewerObject* object = findObject(object_id);
    if (object)
    {
        object->setObjectCost(object_cost);
        object->setLinksetCost(link_cost);
        object->setPhysicsCost(physics_cost);
        object->setLinksetPhysicsCost(link_physics_cost);
    }
}

void LLViewerObjectList::onObjectCostFetchFailure(const LLUUID& object_id)
{
    //LL_WARNS() << "Failed to fetch object cost for object: " << object_id << LL_ENDL;
    mPendingObjectCost.erase(object_id);
}

void LLViewerObjectList::updatePhysicsFlags(const LLViewerObject* object)
{
    mStalePhysicsFlags.insert(object->getID());
}

void LLViewerObjectList::updatePhysicsShapeType(const LLUUID& object_id, S32 type)
{
    mPendingPhysicsFlags.erase(object_id);
    LLViewerObject* object = findObject(object_id);
    if (object)
    {
        object->setPhysicsShapeType(type);
    }
}

void LLViewerObjectList::updatePhysicsProperties(const LLUUID& object_id,
                                                F32 density,
                                                F32 friction,
                                                F32 restitution,
                                                F32 gravity_multiplier)
{
    mPendingPhysicsFlags.erase(object_id);

    LLViewerObject* object = findObject(object_id);
    if (object)
    {
        object->setPhysicsDensity(density);
        object->setPhysicsFriction(friction);
        object->setPhysicsGravity(gravity_multiplier);
        object->setPhysicsRestitution(restitution);
    }
}

void LLViewerObjectList::onPhysicsFlagsFetchFailure(const LLUUID& object_id)
{
    //LL_WARNS() << "Failed to fetch physics flags for object: " << object_id << LL_ENDL;
    mPendingPhysicsFlags.erase(object_id);
}

void LLViewerObjectList::shiftObjects(const LLVector3 &offset)
{
    LL_PROFILE_ZONE_SCOPED_CATEGORY_NETWORK;
    // This is called when we shift our origin when we cross region boundaries...
    // We need to update many object caches, I'll document this more as I dig through the code
    // cleaning things out...

    if (0 == offset.magVecSquared())
    {
        return;
    }


    LLViewerObject *objectp;
    for (vobj_list_t::iterator iter = mObjects.begin(); iter != mObjects.end(); ++iter)
    {
        objectp = *iter;
        // There could be dead objects on the object list, so don't update stuff if the object is dead.
        if (!objectp->isDead())
        {
            objectp->updatePositionCaches();

            if (objectp->mDrawable.notNull() && !objectp->mDrawable->isDead())
            {
                gPipeline.markShift(objectp->mDrawable);
            }
        }
    }

    gPipeline.shiftObjects(offset);

    LLWorld::getInstance()->shiftRegions(offset);
}

void LLViewerObjectList::repartitionObjects()
{
    for (vobj_list_t::iterator iter = mObjects.begin(); iter != mObjects.end(); ++iter)
    {
        LLViewerObject* objectp = *iter;
        if (!objectp->isDead())
        {
            LLDrawable* drawable = objectp->mDrawable;
            if (drawable && !drawable->isDead())
            {
                drawable->updateBinRadius();
                drawable->updateSpatialExtents();
                drawable->movePartition();
            }
        }
    }
}

//debug code
bool LLViewerObjectList::hasMapObjectInRegion(LLViewerRegion* regionp)
{
    for (vobj_list_t::iterator iter = mMapObjects.begin(); iter != mMapObjects.end(); ++iter)
    {
        LLViewerObject* objectp = *iter;

        if(objectp->isDead() || objectp->getRegion() == regionp)
        {
            return true ;
        }
    }

    return false ;
}

//make sure the region is cleaned up.
void LLViewerObjectList::clearAllMapObjectsInRegion(LLViewerRegion* regionp)
{
    std::set<LLViewerObject*> dead_object_list ;
    std::set<LLViewerObject*> region_object_list ;
    for (vobj_list_t::iterator iter = mMapObjects.begin(); iter != mMapObjects.end(); ++iter)
    {
        LLViewerObject* objectp = *iter;

        if(objectp->isDead())
        {
            dead_object_list.insert(objectp) ;
        }
        else if(objectp->getRegion() == regionp)
        {
            region_object_list.insert(objectp) ;
        }
    }

    if(dead_object_list.size() > 0)
    {
        LL_WARNS() << "There are " << dead_object_list.size() << " dead objects on the map!" << LL_ENDL ;

        for(std::set<LLViewerObject*>::iterator iter = dead_object_list.begin(); iter != dead_object_list.end(); ++iter)
        {
            cleanupReferences(*iter) ;
        }
    }
    if(region_object_list.size() > 0)
    {
        LL_WARNS() << "There are " << region_object_list.size() << " objects not removed from the deleted region!" << LL_ENDL ;

        for(std::set<LLViewerObject*>::iterator iter = region_object_list.begin(); iter != region_object_list.end(); ++iter)
        {
            (*iter)->markDead() ;
        }
    }
}


void LLViewerObjectList::renderObjectsForMap(LLNetMap &netmap)
{
    static const LLUIColor above_water_color = LLUIColorTable::instance().getColor( "NetMapOtherOwnAboveWater" );
    static const LLUIColor below_water_color = LLUIColorTable::instance().getColor( "NetMapOtherOwnBelowWater" );
    static const LLUIColor you_own_above_water_color =
                        LLUIColorTable::instance().getColor( "NetMapYouOwnAboveWater" );
    static const LLUIColor you_own_below_water_color =
                        LLUIColorTable::instance().getColor( "NetMapYouOwnBelowWater" );
    static const LLUIColor group_own_above_water_color =
                        LLUIColorTable::instance().getColor( "NetMapGroupOwnAboveWater" );
    static const LLUIColor group_own_below_water_color =
                        LLUIColorTable::instance().getColor( "NetMapGroupOwnBelowWater" );

// <FS:CR> FIRE-1846: Firestorm netmap enhancements
    static const LLUIColor you_own_physical_color = LLUIColorTable::instance().getColor ( "NetMapYouPhysical", LLColor4::red );
    static const LLUIColor group_own_physical_color = LLUIColorTable::instance().getColor ( "NetMapGroupPhysical", LLColor4::green );
    static const LLUIColor other_own_physical_color = LLUIColorTable::instance().getColor ( "NetMapOtherPhysical", LLColor4::green );
    static const LLUIColor scripted_object_color = LLUIColorTable::instance().getColor ( "NetMapScripted", LLColor4::orange );
    static const LLUIColor temp_on_rez_object_color = LLUIColorTable::instance().getColor ( "NetMapTempOnRez", LLColor4::orange );
    static LLCachedControl<bool> fs_netmap_physical(gSavedSettings, "FSNetMapPhysical", false);
    static LLCachedControl<bool> fs_netmap_scripted(gSavedSettings, "FSNetMapScripted", false);
    static LLCachedControl<bool> fs_netmap_temp_on_rez(gSavedSettings, "FSNetMapTempOnRez", false);
    static LLCachedControl<U32> fs_netmap_phantom_opacity(gSavedSettings, "FSNetMapPhantomOpacity", 100);
    const F32 MIN_RADIUS_FOR_ACCENTED_OBJECTS = 2.f;
// </FS:CR>
    static LLCachedControl<F32> max_radius(gSavedSettings, "MiniMapPrimMaxRadius");
    static LLCachedControl<F32> max_zdistance_from_avatar(gSavedSettings, "MiniMapPrimMaxVertDistance");

    for (vobj_list_t::iterator iter = mMapObjects.begin(); iter != mMapObjects.end(); ++iter)
    {
        LLViewerObject* objectp = *iter;

        if(objectp->isDead())//some dead objects somehow not cleaned.
        {
            continue ;
        }

        if (!objectp->getRegion() || objectp->isOrphaned() || objectp->isAttachment())
        {
            continue;
        }
        const LLVector3& scale = objectp->getScale();
        const LLVector3d pos = objectp->getPositionGlobal();
        const F64 water_height = F64( objectp->getRegion()->getWaterHeight() );

        // Skip all objects that are more than MiniMapPrimMaxVertDistance above or below the avatar
        if (max_zdistance_from_avatar > 0.0)
        {
            F64 zdistance = pos.mdV[VZ] - gAgent.getPositionGlobal().mdV[VZ];
            if (zdistance < (-max_zdistance_from_avatar) || zdistance > max_zdistance_from_avatar)
            {
                continue;
            }
        }

        F32 approx_radius = (scale.mV[VX] + scale.mV[VY]) * 0.5f * 0.5f * 1.3f;  // 1.3 is a fudge

        // Limit the size of megaprims so they don't blot out everything on the minimap.
        // Attempting to draw very large megaprims also causes client lag.
        // See DEV-17370 and DEV-29869/SNOW-79 for details.
        approx_radius = llmin(approx_radius, (F32)max_radius);

        LLColor4U color = above_water_color.get();
        if( objectp->permYouOwner() )
        {
            const F32 MIN_RADIUS_FOR_OWNED_OBJECTS = 2.f;
            if( approx_radius < MIN_RADIUS_FOR_OWNED_OBJECTS )
            {
                approx_radius = MIN_RADIUS_FOR_OWNED_OBJECTS;
            }

            if( pos.mdV[VZ] >= water_height )
            {
                if ( objectp->permGroupOwner() )
                {
                    color = group_own_above_water_color.get();
                }
                else
                {
                color = you_own_above_water_color.get();
            }
            }
            else
            {
                if ( objectp->permGroupOwner() )
                {
                    color = group_own_below_water_color.get();
                }
            else
            {
                color = you_own_below_water_color.get();
            }
        }
        }
        else
        if( pos.mdV[VZ] < water_height )
        {
            color = below_water_color.get();
        }

// <FS:CR> FIRE-1846: Firestorm netmap enhancements
        if (fs_netmap_scripted && objectp->flagScripted())
        {
            color = scripted_object_color.get();
            if( approx_radius < MIN_RADIUS_FOR_ACCENTED_OBJECTS )
            {
                approx_radius = MIN_RADIUS_FOR_ACCENTED_OBJECTS;
            }
        }

        if (fs_netmap_physical && objectp->flagUsePhysics())
        {
            if (objectp->permYouOwner())
            {
                color = you_own_physical_color.get();
            }
            else if (objectp->permGroupOwner())
            {
                color = group_own_physical_color.get();
            }
            else
            {
                color = other_own_physical_color.get();
            }
            if( approx_radius < MIN_RADIUS_FOR_ACCENTED_OBJECTS )
            {
                approx_radius = MIN_RADIUS_FOR_ACCENTED_OBJECTS;
            }
        }

        if (fs_netmap_temp_on_rez && objectp->flagTemporaryOnRez())
        {
            color = temp_on_rez_object_color.get();
            if( approx_radius < MIN_RADIUS_FOR_ACCENTED_OBJECTS )
            {
                approx_radius = MIN_RADIUS_FOR_ACCENTED_OBJECTS;
            }
        }

        if (objectp->flagPhantom())
        {
            color.setAlpha(llclampb((U32)fs_netmap_phantom_opacity));

        }
// </FS:CR>

        netmap.renderScaledPointGlobal(
            pos,
            color,
            approx_radius );
    }
}

void LLViewerObjectList::renderObjectBounds(const LLVector3 &center)
{
}

extern bool gCubeSnapshot;

void LLViewerObjectList::addDebugBeacon(const LLVector3 &pos_agent,
                                        const std::string &string,
                                        const LLColor4 &color,
                                        const LLColor4 &text_color,
                                        S32 line_width)
{
    llassert(!gCubeSnapshot);
    LLDebugBeacon beacon;
    beacon.mPositionAgent = pos_agent;
    beacon.mString = string;
    beacon.mColor = color;
    beacon.mTextColor = text_color;
    beacon.mLineWidth = line_width;

    mDebugBeacons.push_back(beacon);
}

void LLViewerObjectList::resetObjectBeacons()
{
    mDebugBeacons.clear();
}

LLViewerObject *LLViewerObjectList::createObjectViewer(const LLPCode pcode, LLViewerRegion *regionp, S32 flags)
{
    LLUUID fullid;
    fullid.generate();

    LLViewerObject *objectp = LLViewerObject::createObject(fullid, pcode, regionp, flags);
    if (!objectp)
    {
//      LL_WARNS() << "Couldn't create object of type " << LLPrimitive::pCodeToString(pcode) << LL_ENDL;
        return NULL;
    }

    mUUIDObjectMap[fullid] = objectp;

    mObjects.push_back(objectp);

    updateActive(objectp);

    return objectp;
}

LLViewerObject *LLViewerObjectList::createObjectFromCache(const LLPCode pcode, LLViewerRegion *regionp, const LLUUID &uuid, const U32 local_id)
{
    llassert_always(uuid.notNull());

    LL_DEBUGS("ObjectUpdate") << "creating " << uuid << " local_id " << local_id << LL_ENDL;

    LLViewerObject *objectp = LLViewerObject::createObject(uuid, pcode, regionp);
    if (!objectp)
    {
//      LL_WARNS() << "Couldn't create object of type " << LLPrimitive::pCodeToString(pcode) << " id:" << fullid << LL_ENDL;
        return NULL;
    }

    objectp->mLocalID = local_id;
    mUUIDObjectMap[uuid] = objectp;
    setUUIDAndLocal(uuid,
                    local_id,
                    regionp->getHost().getAddress(),
                    regionp->getHost().getPort(),
                    objectp);
    mObjects.push_back(objectp);

    updateActive(objectp);

    return objectp;
}

LLViewerObject *LLViewerObjectList::createObject(const LLPCode pcode, LLViewerRegion *regionp,
                                                 const LLUUID &uuid, const U32 local_id, const LLHost &sender)
{
    // <FS:Ansariel> Don't create derendered objects
    if (mDerendered.end() != mDerendered.find(uuid))
    {
        return NULL;
    }
    // </FS:Ansariel>

    // <FS:Ansariel> FIRE-20288: Option to render friends only
    if (isNonFriendDerendered(uuid, pcode))
    {
        return NULL;
    }
    // </FS:Ansariel>

    LLUUID fullid;
    if (uuid == LLUUID::null)
    {
        fullid.generate();
    }
    else
    {
        fullid = uuid;
    }

    LL_DEBUGS("ObjectUpdate") << "createObject creating " << fullid << LL_ENDL;

    LLViewerObject *objectp = LLViewerObject::createObject(fullid, pcode, regionp);
    if (!objectp)
    {
//      LL_WARNS() << "Couldn't create object of type " << LLPrimitive::pCodeToString(pcode) << " id:" << fullid << LL_ENDL;
        return NULL;
    }
    if(regionp)
    {
        regionp->addToCreatedList(local_id);
    }

    mUUIDObjectMap[fullid] = objectp;
    setUUIDAndLocal(fullid,
                    local_id,
                    gMessageSystem->getSenderIP(),
                    gMessageSystem->getSenderPort(),
                    objectp);

    mObjects.push_back(objectp);

    updateActive(objectp);

    return objectp;
}

LLViewerObject *LLViewerObjectList::replaceObject(const LLUUID &id, const LLPCode pcode, LLViewerRegion *regionp)
{
    LLViewerObject *old_instance = findObject(id);
    if (old_instance)
    {
        //cleanupReferences(old_instance);
        old_instance->markDead();

        return createObject(pcode, regionp, id, old_instance->getLocalID(), LLHost());
    }
    return NULL;
}

S32 LLViewerObjectList::findReferences(LLDrawable *drawablep) const
{
    LL_PROFILE_ZONE_SCOPED_CATEGORY_DRAWABLE;

    LLViewerObject *objectp;
    S32 num_refs = 0;

    for (vobj_list_t::const_iterator iter = mObjects.begin(); iter != mObjects.end(); ++iter)
    {
        objectp = *iter;
        if (objectp->mDrawable.notNull())
        {
            num_refs += objectp->mDrawable->findReferences(drawablep);
        }
    }
    return num_refs;
}

std::vector<LLUUID> LLViewerObjectList::findMeshObjectsBySculptID(LLUUID target_sculpt_id)
{
    std::vector<LLUUID> result;
    // getting IDs rather than object/vovobject pointers here because
    // of the extra safety if later calling them through findObject

    for (auto current_object : mObjects)
    {
        if ((current_object->isMesh()) &&
            (current_object->getVolume()) &&
            (current_object->getVolume()->getParams().getSculptID() == target_sculpt_id))
        {
            result.push_back(current_object->getID());
        }
    }

    return result;
}

void LLViewerObjectList::orphanize(LLViewerObject *childp, U32 parent_id, U32 ip, U32 port)
{
    LL_DEBUGS("ORPHANS") << "Orphaning object " << childp->getID() << " with parent " << parent_id << LL_ENDL;

    // We're an orphan, flag things appropriately.
    childp->mOrphaned = true;
    if (childp->mDrawable.notNull())
    {
        bool make_invisible = true;
        LLViewerObject *parentp = (LLViewerObject *)childp->getParent();
        if (parentp)
        {
            if (parentp->getRegion() != childp->getRegion())
            {
                // This is probably an object flying across a region boundary, the
                // object probably ISN'T being reparented, but just got an object
                // update out of order (child update before parent).
                make_invisible = false;
                //LL_INFOS() << "Don't make object handoffs invisible!" << LL_ENDL;
            }
        }

        if (make_invisible)
        {
            // Make sure that this object becomes invisible if it's an orphan
            childp->mDrawable->setState(LLDrawable::FORCE_INVISIBLE);
        }
    }

    // Unknown parent, add to orpaned child list
    U64 parent_info = getIndex(parent_id, ip, port);

    if (std::find(mOrphanParents.begin(), mOrphanParents.end(), parent_info) == mOrphanParents.end())
    {
        mOrphanParents.push_back(parent_info);
    }

    LLViewerObjectList::OrphanInfo oi(parent_info, childp->mID);
    if (std::find(mOrphanChildren.begin(), mOrphanChildren.end(), oi) == mOrphanChildren.end())
    {
        mOrphanChildren.push_back(oi);
        mNumOrphans++;
    }
}


void LLViewerObjectList::findOrphans(LLViewerObject* objectp, U32 ip, U32 port)
{
    LL_PROFILE_ZONE_SCOPED_CATEGORY_NETWORK;

    if (objectp->isDead())
    {
        LL_WARNS() << "Trying to find orphans for dead obj " << objectp->mID
            << ":" << objectp->getPCodeString() << LL_ENDL;
        return;
    }

    //search object cache to get orphans
    if(objectp->getRegion())
    {
        objectp->getRegion()->findOrphans(objectp->getLocalID());
    }

    // See if we are a parent of an orphan.
    // Note:  This code is fairly inefficient but it should happen very rarely.
    // It can be sped up if this is somehow a performance issue...
    if (mOrphanParents.empty())
    {
        // no known orphan parents
        return;
    }
    if (std::find(mOrphanParents.begin(), mOrphanParents.end(), getIndex(objectp->mLocalID, ip, port)) == mOrphanParents.end())
    {
        // did not find objectp in OrphanParent list
        return;
    }

    U64 parent_info = getIndex(objectp->mLocalID, ip, port);
    bool orphans_found = false;
    // Iterate through the orphan list, and set parents of matching children.

    for (std::vector<OrphanInfo>::iterator iter = mOrphanChildren.begin(); iter != mOrphanChildren.end(); )
    {
        if (iter->mParentInfo != parent_info)
        {
            ++iter;
            continue;
        }
        LLViewerObject *childp = findObject(iter->mChildInfo);
        if (childp)
        {
            if (childp == objectp)
            {
                LL_WARNS() << objectp->mID << " has self as parent, skipping!"
                    << LL_ENDL;
                ++iter;
                continue;
            }

            LL_DEBUGS("ORPHANS") << "Reunited parent " << objectp->mID
                << " with child " << childp->mID << LL_ENDL;
            LL_DEBUGS("ORPHANS") << "Glob: " << objectp->getPositionGlobal() << LL_ENDL;
            LL_DEBUGS("ORPHANS") << "Agent: " << objectp->getPositionAgent() << LL_ENDL;
#ifdef ORPHAN_SPAM
            addDebugBeacon(objectp->getPositionAgent(),"");
#endif
            gPipeline.markMoved(objectp->mDrawable);
            objectp->setChanged(LLXform::MOVED | LLXform::SILHOUETTE);

            // Flag the object as no longer orphaned
            childp->mOrphaned = false;
            if (childp->mDrawable.notNull())
            {
                // Make the drawable visible again and set the drawable parent
                childp->mDrawable->clearState(LLDrawable::FORCE_INVISIBLE);
                childp->setDrawableParent(objectp->mDrawable); // LLViewerObjectList::findOrphans()
                gPipeline.markRebuild( childp->mDrawable, LLDrawable::REBUILD_ALL);
            }

            // Make certain particles, icon and HUD aren't hidden
            childp->hideExtraDisplayItems( false );

            objectp->addChild(childp);
            orphans_found = true;
            ++iter;
        }
        else
        {
            // <FS:Beq> descope uninteresting spam we can do nothing about.
            // LL_INFOS() << "Missing orphan child, removing from list" << LL_ENDL;
            LL_DEBUGS() << "Missing orphan child, removing from list" << LL_ENDL;

            iter = mOrphanChildren.erase(iter);
        }
    }

    // Remove orphan parent and children from lists now that they've been found
    {
        std::vector<U64>::iterator iter = std::find(mOrphanParents.begin(), mOrphanParents.end(), parent_info);
        if (iter != mOrphanParents.end())
        {
            mOrphanParents.erase(iter);
        }
    }

    for (std::vector<OrphanInfo>::iterator iter = mOrphanChildren.begin(); iter != mOrphanChildren.end(); )
    {
        if (iter->mParentInfo == parent_info)
        {
            iter = mOrphanChildren.erase(iter);
            mNumOrphans--;
        }
        else
        {
            ++iter;
        }
    }

    if (orphans_found && objectp->isSelected())
    {
        LLSelectNode* nodep = LLSelectMgr::getInstance()->getSelection()->findNode(objectp);
        if (nodep && !nodep->mIndividualSelection)
        {
            // rebuild selection with orphans
            LLSelectMgr::getInstance()->deselectObjectAndFamily(objectp);
            LLSelectMgr::getInstance()->selectObjectAndFamily(objectp);
        }
    }
}

////////////////////////////////////////////////////////////////////////////

LLViewerObjectList::OrphanInfo::OrphanInfo()
    : mParentInfo(0)
{
}

LLViewerObjectList::OrphanInfo::OrphanInfo(const U64 parent_info, const LLUUID child_info)
    : mParentInfo(parent_info), mChildInfo(child_info)
{
}

bool LLViewerObjectList::OrphanInfo::operator==(const OrphanInfo &rhs) const
{
    return (mParentInfo == rhs.mParentInfo) && (mChildInfo == rhs.mChildInfo);
}

bool LLViewerObjectList::OrphanInfo::operator!=(const OrphanInfo &rhs) const
{
    return !operator==(rhs);
}


LLDebugBeacon::~LLDebugBeacon()
{
    if (mHUDObject.notNull())
    {
        mHUDObject->markDead();
    }
}

// <FS:ND> Helper function to purge the internal list of derendered objects on teleport.
void LLViewerObjectList::resetDerenderList(bool force /*= false*/)
{
    static LLCachedControl<bool> fsTempDerenderUntilTeleport(gSavedSettings, "FSTempDerenderUntilTeleport");
    if (!fsTempDerenderUntilTeleport && !force)
    {
        return;
    }

    std::map< LLUUID, bool > oDerendered;
    uuid_vec_t removed_ids;

    for (std::map< LLUUID, bool >::iterator itr = mDerendered.begin(); itr != mDerendered.end(); ++itr)
    {
        if (itr->second)
        {
            oDerendered[itr->first] = itr->second;
        }
        else
        {
            removed_ids.push_back(itr->first);
        }
    }

    mDerendered.swap( oDerendered );
    FSAssetBlacklist::instance().removeItemsFromBlacklist(removed_ids);
}

// <FS:ND> Helper function to add items from global blacklist after teleport.
void LLViewerObjectList::addDerenderedItem( LLUUID const &aId, bool aPermanent )
{
    mDerendered[ aId ] = aPermanent;
}
void LLViewerObjectList::removeDerenderedItem( LLUUID const &aId )
{
    mDerendered.erase( aId );
}
// </FS:ND>

// <FS:Ansariel> FIRE-20288: Option to render friends only
bool LLViewerObjectList::isNonFriendDerendered(const LLUUID& id, LLPCode pcode)
{
    static LLCachedControl<bool> fsRenderFriendsOnly(gSavedPerAccountSettings, "FSRenderFriendsOnly");
    return (pcode == LL_PCODE_LEGACY_AVATAR && fsRenderFriendsOnly && id != gAgentID && !LLAvatarActions::isFriend(id));
}
// </FS:Ansariel>
