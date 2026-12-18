/**
 * @file rkspeechchat.cpp
 * @brief Reads new chat lines to people who use a screen reader.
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

#include "llviewerprecompiledheaders.h"

#include "rkspeechchat.h"

#include "llagent.h"
#include "llavatarname.h"
#include "llavatarnamecache.h"
#include "llchat.h"
#include "llnotifications.h"
#include "llparcel.h"
#include "lltoolpie.h"
#include "lltrans.h"
#include "llurlmatch.h"
#include "llurlregistry.h"
#include "llviewercontrol.h"
#include "llviewerparcelmgr.h"
#include "llviewerregion.h"
#include "llvoavatarself.h"
#include "llworld.h"
#include "rkspeech.h"
#include "rkspeechui.h"
#include "rlvactions.h"

#include <algorithm>
#include <chrono>
#include <cmath>
#include <deque>
#include <vector>

namespace
{
    // The last lines that were spoken, for the "read it again" key
    std::deque<std::string> sHistory;

    void remember(const std::string& line)
    {
        sHistory.push_back(line);
        if (sHistory.size() > 40)
        {
            sHistory.pop_front();
        }
    }

    // 8 compass points for a direction in degrees clockwise from north
    std::string compassName(F32 degrees)
    {
        static const char* names[] = { "north", "north east", "east", "south east", "south", "south west", "west", "north west" };
        while (degrees < 0.f)
        {
            degrees += 360.f;
        }
        return names[((S32)std::floor(degrees / 45.f + 0.5f)) % 8];
    }

    F32 headingDegrees(F32 east, F32 north)
    {
        return std::atan2(east, north) * 180.f / F_PI;
    }
}

void RKSpeechChat::installLinkResolver()
{
    RKSpeechUI::setLinkResolver([](const std::string& url) -> std::string
    {
        LLUrlMatch match;
        if (!LLUrlRegistry::instance().findUrl(url, match) || match.getStart() != 0)
        {
            return std::string();
        }
        std::string label = match.getLabel();
        LLStringUtil::trim(label);
        // a name that is still being fetched shows as "Loading...", which is not worth saying
        if (label.empty() || label == LLTrans::getString("LoadingData"))
        {
            return std::string();
        }
        return label;
    });
}

void RKSpeechChat::sayNotification(LLNotificationPtr notification)
{
    if (!notification || !RKSpeech::instance().isActive())
    {
        return;
    }
    std::string message = RKSpeechUI::plainText(notification->getMessage());
    LLStringUtil::trim(message);
    if (message.empty())
    {
        return;
    }
    if (message.size() > 800)
    {
        message = utf8str_truncate(message, 800) + ", and more";
    }

    // the buttons, in the order they are shown
    std::string buttons;
    S32 button_count = 0;
    if (LLNotificationFormPtr form = notification->getForm())
    {
        for (S32 i = 0; i < form->getNumElements(); ++i)
        {
            const LLSD element = form->getElement(i);
            if (element["type"].asString() == "button")
            {
                std::string label = element["text"].asString();
                LLStringUtil::trim(label);
                if (!label.empty())
                {
                    buttons += (button_count++ ? ", " : "") + label;
                }
            }
        }
    }

    std::string line;
    const std::string type = notification->getType();
    if (type == "alert" || type == "alertmodal")
    {
        line = "Alert. ";
    }
    line += message;
    if (button_count > 0)
    {
        line += ". Buttons: " + buttons;
    }
    remember(line);
    RKSpeechUI::notification(line, button_count > 0);
}

std::string RKSpeechChat::plainChatText(const std::string& text)
{
    return RKSpeechUI::plainText(text);
}

void RKSpeechChat::sayChat(const LLChat& chat)
{
    if (!RKSpeech::instance().isActive())
    {
        return;
    }
    if (chat.mMuted
        || chat.mFromID == gAgent.getID()                                       // your own words
        || chat.mChatStyle == CHAT_STYLE_HISTORY                                // lines read back from a saved log
        || chat.mChatStyle == CHAT_STYLE_SERVER_HISTORY
        || chat.mChatStyle == CHAT_STYLE_TELEPORT_SEP
        || chat.mSourceType == CHAT_SOURCE_TELEPORT)
    {
        return;
    }

    std::string name = chat.mFromName;
    // With @shownames on, names are hidden: speak only what was already filtered, and never the name
    if (RlvActions::isRlvEnabled() && !RlvActions::canShowName(RlvActions::SNC_DEFAULT))
    {
        if (!chat.mRlvNamesFiltered)
        {
            return;
        }
        name.clear();
    }

    std::string text = chat.mText;
    bool emote = false;
    if (text.compare(0, 4, "/me ") == 0)
    {
        text.erase(0, 4);
        emote = true;
    }
    else if (text.compare(0, 4, "/me'") == 0)
    {
        text.erase(0, 3);
        emote = true;
    }
    text = plainChatText(text);
    if (text.find_first_not_of(" \t\r\n") == std::string::npos)
    {
        return;
    }

    std::string line;
    if (name.empty())
    {
        line = text;
    }
    else
    {
        line = name + (emote ? " " : ": ") + text;
    }
    remember(line);
    RKSpeechUI::say(line, false);
}

void RKSpeechChat::readBack()
{
    static S32 sBack = 0;
    static std::chrono::steady_clock::time_point sLast;
    const auto now = std::chrono::steady_clock::now();
    if (now - sLast > std::chrono::seconds(6))
    {
        sBack = 0;      // a new start: the newest line first
    }
    sLast = now;

    const S32 count = (S32)sHistory.size();
    if (count == 0)
    {
        RKSpeechUI::say("nothing to read yet", true);
    }
    else if (sBack >= count)
    {
        RKSpeechUI::say("that is the oldest line", true);
    }
    else
    {
        RKSpeechUI::say(sHistory[count - 1 - sBack], true);
        ++sBack;
    }
}

void RKSpeechChat::sayWhereAmI()
{
    LLViewerRegion* region = gAgent.getRegion();
    if (!region || !isAgentAvatarValid())
    {
        RKSpeechUI::say("not in a region yet", true);
        return;
    }
    if (RlvActions::isRlvEnabled() && !RlvActions::canShowLocation())
    {
        RKSpeechUI::say("location hidden", true);
        return;
    }

    std::vector<std::string> parts;
    parts.push_back(region->getName());
    if (LLParcel* parcel = LLViewerParcelMgr::getInstance()->getAgentParcel())
    {
        if (!parcel->getName().empty())
        {
            parts.push_back("parcel " + parcel->getName());
        }
    }
    const LLVector3 pos = region->getPosRegionFromGlobal(gAgent.getPositionGlobal());
    parts.push_back(llformat("at %d, %d, altitude %d", (S32)pos.mV[VX], (S32)pos.mV[VY], (S32)pos.mV[VZ]));
    const LLVector3 at = gAgent.getFrameAgent().getAtAxis();
    parts.push_back("facing " + compassName(headingDegrees(at.mV[VX], at.mV[VY])));
    if (gAgent.getFlying())
    {
        parts.push_back("flying");
    }
    if (gAgentAvatarp->isSitting())
    {
        parts.push_back("sitting");
    }

    std::string text;
    for (const std::string& part : parts)
    {
        text += (text.empty() ? "" : ", ") + part;
    }
    RKSpeechUI::say(text, true);
}

namespace
{
    struct NearbyPerson
    {
        LLUUID id;
        F32 distance;
        std::string name;
        std::string direction;
    };

    // The people close by, nearest first (not yourself); the same list for "who is nearby" and for stepping through them
    std::vector<NearbyPerson> nearbyPeople(F32& range)
    {
        range = std::max(gSavedSettings.getF32("NearMeRange"), 1.f);
        uuid_vec_t ids;
        std::vector<LLVector3d> positions;
        const LLVector3d here = gAgent.getPositionGlobal();
        LLWorld::getInstance()->getAvatars(&ids, &positions, here, range);

        const bool hide_names = RlvActions::isRlvEnabled() && !RlvActions::canShowName(RlvActions::SNC_DEFAULT);
        std::vector<NearbyPerson> entries;
        for (size_t i = 0; i < ids.size() && i < positions.size(); ++i)
        {
            if (ids[i] == gAgent.getID())
            {
                continue;
            }
            const LLVector3d delta = positions[i] - here;
            NearbyPerson entry;
            entry.id = ids[i];
            entry.distance = (F32)delta.length();
            entry.name = "someone";
            if (!hide_names)
            {
                LLAvatarName av_name;
                if (LLAvatarNameCache::get(ids[i], &av_name))
                {
                    entry.name = av_name.getDisplayName();
                }
            }
            entry.direction = compassName(headingDegrees((F32)delta.mdV[VX], (F32)delta.mdV[VY]));
            entries.push_back(entry);
        }
        std::sort(entries.begin(), entries.end(), [](const NearbyPerson& a, const NearbyPerson& b) { return a.distance < b.distance; });
        return entries;
    }

    LLUUID sTarget;     // the person the target keys last stopped on; nobody = yourself
}

void RKSpeechChat::sayNearby()
{
    F32 range = 0.f;
    const std::vector<NearbyPerson> entries = nearbyPeople(range);

    if (entries.empty())
    {
        RKSpeechUI::say(llformat("nobody within %d meters", (S32)range), true);
        return;
    }
    std::string text = (entries.size() == 1) ? "1 person" : llformat("%d people", (S32)entries.size());
    text += llformat(" within %d meters: ", (S32)range);
    const size_t shown = std::min<size_t>(entries.size(), 8);
    for (size_t i = 0; i < shown; ++i)
    {
        text += (i ? "; " : "") + entries[i].name + llformat(", %d meters ", (S32)entries[i].distance) + entries[i].direction;
    }
    if (entries.size() > shown)
    {
        text += llformat("; and %d more", (S32)(entries.size() - shown));
    }
    RKSpeechUI::say(text, true);
}

void RKSpeechChat::stepTarget(bool forward)
{
    F32 range = 0.f;
    const std::vector<NearbyPerson> entries = nearbyPeople(range);
    if (entries.empty())
    {
        sTarget.setNull();
        RKSpeechUI::say(llformat("nobody within %d meters", (S32)range), true);
        return;
    }
    const S32 count = (S32)entries.size();
    S32 current = -1;
    for (S32 i = 0; i < count; ++i)
    {
        if (entries[i].id == sTarget)
        {
            current = i;
            break;
        }
    }
    // from nobody (or someone who left): forward starts at the nearest, back at the farthest
    S32 next = (current < 0) ? (forward ? 0 : count - 1) : (current + (forward ? 1 : count - 1)) % count;
    sTarget = entries[next].id;
    const NearbyPerson& person = entries[next];
    RKSpeechUI::say(person.name + llformat(", %d meters ", (S32)person.distance) + person.direction + llformat(", %d of %d", next + 1, count), true);
}

void RKSpeechChat::openTargetMenu()
{
    // the person the target keys stopped on, if they are still close by; otherwise yourself
    LLUUID id = gAgent.getID();
    std::string who = "yourself";
    if (sTarget.notNull())
    {
        F32 range = 0.f;
        for (const NearbyPerson& person : nearbyPeople(range))
        {
            if (person.id == sTarget)
            {
                id = person.id;
                who = person.name;
                break;
            }
        }
        if (id == gAgent.getID())
        {
            sTarget.setNull();
        }
    }
    if (LLToolPie::getInstance()->openMenuForAvatar(id))
    {
        RKSpeechUI::say("for " + who, false);       // after the menu's own "pie menu"
    }
}
