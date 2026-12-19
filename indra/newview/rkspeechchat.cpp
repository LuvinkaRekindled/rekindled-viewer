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
#include "llfocusmgr.h"
#include "fsfloaterim.h"
#include "fsfloaternearbychat.h"
#include "llnotifications.h"
#include "llparcel.h"
#include "lleventtimer.h"
#include "llselectmgr.h"
#include "lltoolpie.h"
#include "lltrans.h"
#include "llviewerobject.h"
#include "llviewerobjectlist.h"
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
#include <map>
#include <chrono>
#include <cmath>
#include <deque>
#include <vector>

namespace
{
    // The last lines that were spoken, for the "read it again" key: what each one is (a chat line or a notice) and which
    // conversation it came from (the session of an IM or group chat; null for nearby chat and for notices)
    struct HistoryEntry
    {
        std::string line;
        bool notice;
        LLUUID session;
    };
    std::deque<HistoryEntry> sHistory;

    void remember(const std::string& line, bool notice, const LLUUID& session)
    {
        sHistory.push_back({ line, notice, session });
        if (sHistory.size() > 80)
        {
            sHistory.pop_front();
        }
    }

    // The conversation that has the keyboard focus: an IM or group tab (its session), or nearby chat (null session), or neither
    enum class Focused { None, Nearby, Session };
    Focused focusedConversation(LLUUID& session)
    {
        session.setNull();
        LLView* view = dynamic_cast<LLView*>(gFocusMgr.getKeyboardFocus());
        if (!view)
        {
            return Focused::None;
        }
        if (FSFloaterIM* im = view->getParentByType<FSFloaterIM>())
        {
            session = im->getKey().asUUID();
            return session.notNull() ? Focused::Session : Focused::None;
        }
        if (view->getParentByType<FSFloaterNearbyChat>())
        {
            return Focused::Nearby;
        }
        return Focused::None;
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
    if (notification->getName() == "ServerVersionChanged")
    {
        return;     // "The region you have entered is running a different simulator version ...": two long version strings after every crossing, not worth hearing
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
    remember(line, true, LLUUID::null);
    RKSpeechUI::notification(line, button_count > 0);
}

std::string RKSpeechChat::plainChatText(const std::string& text)
{
    return RKSpeechUI::plainText(text);
}

void RKSpeechChat::sayChat(const LLChat& chat, const LLUUID& session)
{
    if (!RKSpeech::instance().isActive())
    {
        return;
    }
    if (chat.mMuted
        || chat.mFromID == gAgent.getID()                                       // your own words
        || chat.mChatStyle == CHAT_STYLE_HISTORY                                // lines read back from a saved log
        || chat.mChatStyle == CHAT_STYLE_SERVER_HISTORY)
    {
        return;
    }
    // the same simulator version notice, when it reaches nearby chat as a system line (English text; the notification itself is filtered by name)
    if (chat.mText.find("running a different simulator version") != std::string::npos)
    {
        return;
    }

    // The arrival line nearby chat shows after a teleport as "You are now at <place>": the place is in the name field and the
    // text is empty, so it is made into that sentence here (the chat window builds it from the same string)
    if (chat.mChatStyle == CHAT_STYLE_TELEPORT_SEP || chat.mSourceType == CHAT_SOURCE_TELEPORT)
    {
        std::string place = chat.mFromName;
        LLStringUtil::trim(place);
        if (place.empty() || (RlvActions::isRlvEnabled() && !RlvActions::canShowLocation()))
        {
            return;
        }
        std::string preamble = LLTrans::getString("teleport_preamble_compact_chat");
        LLStringUtil::trim(preamble);
        const std::string arrival = preamble + " " + plainChatText(place);
        remember(arrival, false, session);
        RKSpeechUI::say(arrival, false, RKSpeechUI::Kind::Chat);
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
    remember(line, false, session);
    RKSpeechUI::say(line, false, RKSpeechUI::Kind::Chat);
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

    // Which lines are walked: "Only read for" decides the kinds (nothing checked: all of them), and a conversation that has the
    // keyboard focus (an IM or group tab, or nearby chat) narrows it to that conversation's lines. With no conversation focused
    // (the world, a menu) it is the newest chat and notice lines, as before.
    const U32 only_for = RKSpeech::instance().onlyFor();
    const bool want_chat = only_for == 0 || (only_for & RKSpeech::ONLY_CHAT) != 0;
    const bool want_notices = only_for == 0 || (only_for & RKSpeech::ONLY_NOTIFICATIONS) != 0;
    LLUUID session;
    const Focused focused = want_chat ? focusedConversation(session) : Focused::None;
    std::vector<const HistoryEntry*> lines;     // newest first
    for (auto it = sHistory.rbegin(); it != sHistory.rend(); ++it)
    {
        const bool keep = it->notice
            ? (want_notices && focused == Focused::None)
            : (want_chat && (focused == Focused::None || (focused == Focused::Nearby ? it->session.isNull() : it->session == session)));
        if (keep)
        {
            lines.push_back(&*it);
        }
    }

    const S32 count = (S32)lines.size();
    if (count == 0)
    {
        RKSpeechUI::say(focused == Focused::None ? "nothing to read yet" : "nothing yet in this conversation", true, RKSpeechUI::Kind::Always);
    }
    else if (sBack >= count)
    {
        RKSpeechUI::say("that is the oldest line", true, RKSpeechUI::Kind::Always);
    }
    else
    {
        RKSpeechUI::say(lines[sBack]->line, true, RKSpeechUI::Kind::Always);
        ++sBack;
    }
}

void RKSpeechChat::sayWhereAmI()
{
    LLViewerRegion* region = gAgent.getRegion();
    if (!region || !isAgentAvatarValid())
    {
        RKSpeechUI::say("not in a region yet", true, RKSpeechUI::Kind::Always);
        return;
    }
    if (RlvActions::isRlvEnabled() && !RlvActions::canShowLocation())
    {
        RKSpeechUI::say("location hidden", true, RKSpeechUI::Kind::Always);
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
    RKSpeechUI::say(text, true, RKSpeechUI::Kind::Always);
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

    LLUUID sTarget;     // the person or object the target keys last stopped on; nobody = yourself
    bool sTargetIsObject = false;       // sTarget is an object (stepObject), not a person

    struct NearbyThing
    {
        LLUUID id;
        F32 distance;
        LLVector3 center;               // the middle of the whole object, in agent coordinates
        std::string action;
        std::string direction;
    };

    // the middle of a whole linkset: the box around the boxes of all its prims
    LLVector3 linksetCenter(LLViewerObject* root)
    {
        LLVector3 lo(F32_MAX, F32_MAX, F32_MAX);
        LLVector3 hi(-F32_MAX, -F32_MAX, -F32_MAX);
        auto add = [&](LLViewerObject* prim)
        {
            const LLBBox box = prim->getBoundingBoxAgent();
            const LLVector3 a = box.getMinLocal();
            const LLVector3 b = box.getMaxLocal();
            for (int i = 0; i < 8; ++i)
            {
                const LLVector3 corner = box.localToAgent(LLVector3((i & 1) ? b.mV[VX] : a.mV[VX], (i & 2) ? b.mV[VY] : a.mV[VY], (i & 4) ? b.mV[VZ] : a.mV[VZ]));
                for (int k = 0; k < 3; ++k)
                {
                    lo.mV[k] = std::min(lo.mV[k], corner.mV[k]);
                    hi.mV[k] = std::max(hi.mV[k], corner.mV[k]);
                }
            }
        };
        add(root);
        for (const LLPointer<LLViewerObject>& child : root->getChildren())
        {
            if (child.notNull() && !child->isDead() && !child->isAvatar())
            {
                add(child.get());
            }
        }
        return (lo + hi) * 0.5f;
    }

    // what a click on the object does, or nothing when it does nothing: decorations are left out of the stepping
    const char* objectAction(LLViewerObject* root)
    {
        switch (root->getClickAction())
        {
        case CLICK_ACTION_SIT: return "sit";
        case CLICK_ACTION_BUY: return "buy";
        case CLICK_ACTION_PAY: return "pay";
        case CLICK_ACTION_OPEN: return "open";
        case CLICK_ACTION_PLAY: return "play";
        case CLICK_ACTION_OPEN_MEDIA: return "media";
        case CLICK_ACTION_ZOOM: return "zoom";
        default: break;
        }
        if (root->flagHandleTouch())
        {
            return "touch";
        }
        if (root->flagTakesMoney())
        {
            return "pay";       // takes money (a tip jar, a vendor) without a pay click action
        }
        for (const LLPointer<LLViewerObject>& child : root->getChildren())
        {
            if (child.notNull() && child->flagHandleTouch())
            {
                return "touch";
            }
            if (child.notNull() && child->flagTakesMoney())
            {
                return "pay";
            }
        }
        return nullptr;
    }

    // the objects close by that do something when clicked (not attachments, not avatars), nearest first
    std::vector<NearbyThing> nearbyThings(F32& range)
    {
        range = std::max(gSavedSettings.getF32("NearMeRange"), 1.f);
        const LLVector3 here = gAgent.getPositionAgent();
        std::vector<NearbyThing> things;
        for (S32 i = 0; i < gObjectList.getNumObjects(); ++i)
        {
            LLViewerObject* object = gObjectList.getObject(i);
            if (!object || object->isDead() || object->getParent() || object->isAvatar() || object->getPCode() != LL_PCODE_VOLUME)
            {
                continue;
            }
            const char* action = objectAction(object);
            if (!action)
            {
                continue;
            }
            const LLVector3 center = linksetCenter(object);
            const LLVector3 delta = center - here;
            if (delta.magVec() > range)
            {
                continue;
            }
            NearbyThing thing;
            thing.id = object->getID();
            thing.distance = delta.magVec();
            thing.center = center;
            thing.action = action;
            thing.direction = compassName(headingDegrees(delta.mV[VX], delta.mV[VY]));
            things.push_back(thing);
        }
        std::sort(things.begin(), things.end(), [](const NearbyThing& a, const NearbyThing& b) { return a.distance < b.distance; });
        return things;
    }

    // The names of the objects the simulator has told (its answer to a properties request reaches rememberObjectName from the selection code, whatever the mouse hovers)
    std::map<LLUUID, std::string> sObjectNames;

    // The name of an object is not known to the viewer until the simulator answers a request: say it when it arrives (if the target is still that object)
    void waitForObjectName(const LLUUID& id, int tries)
    {
        LLEventTimer::run_after(0.2f, [id, tries]()
        {
            if (id != sTarget)
            {
                return;
            }
            auto found = sObjectNames.find(id);
            if (found != sObjectNames.end())
            {
                if (!found->second.empty())
                {
                    RKSpeechUI::say(found->second, false, RKSpeechUI::Kind::World);
                }
                return;
            }
            if (tries < 15)
            {
                waitForObjectName(id, tries + 1);
            }
        });
    }
}

void RKSpeechChat::rememberObjectName(const LLUUID& id, const std::string& name)
{
    if (sObjectNames.size() > 512)
    {
        sObjectNames.clear();       // names are cheap to ask for again
    }
    sObjectNames[id] = name;
}

void RKSpeechChat::sayNearby()
{
    F32 range = 0.f;
    const std::vector<NearbyPerson> entries = nearbyPeople(range);

    if (entries.empty())
    {
        RKSpeechUI::say(llformat("nobody within %d meters", (S32)range), true, RKSpeechUI::Kind::Always);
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
    RKSpeechUI::say(text, true, RKSpeechUI::Kind::Always);
}

void RKSpeechChat::stepTarget(bool forward)
{
    F32 range = 0.f;
    const std::vector<NearbyPerson> entries = nearbyPeople(range);
    if (entries.empty())
    {
        sTarget.setNull();
        RKSpeechUI::say(llformat("nobody within %d meters", (S32)range), true, RKSpeechUI::Kind::World);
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
    sTargetIsObject = false;
    const NearbyPerson& person = entries[next];
    RKSpeechUI::say(person.name + llformat(", %d meters ", (S32)person.distance) + person.direction + llformat(", %d of %d", next + 1, count), true, RKSpeechUI::Kind::World);
}

void RKSpeechChat::stepObject(bool forward)
{
    F32 range = 0.f;
    const std::vector<NearbyThing> things = nearbyThings(range);
    if (things.empty())
    {
        sTarget.setNull();
        sTargetIsObject = false;
        RKSpeechUI::say(llformat("nothing to use within %d meters", (S32)range), true, RKSpeechUI::Kind::World);
        return;
    }
    const S32 count = (S32)things.size();
    S32 current = -1;
    if (sTargetIsObject)
    {
        for (S32 i = 0; i < count; ++i)
        {
            if (things[i].id == sTarget)
            {
                current = i;
                break;
            }
        }
    }
    // from nothing (or an object that is gone): forward starts at the nearest, back at the farthest
    const S32 next = (current < 0) ? (forward ? 0 : count - 1) : (current + (forward ? 1 : count - 1)) % count;
    const NearbyThing& thing = things[next];
    sTarget = thing.id;
    sTargetIsObject = true;
    RKSpeechUI::say(llformat("%d meters ", (S32)thing.distance) + thing.direction + ", " + thing.action + llformat(", %d of %d", next + 1, count), true, RKSpeechUI::Kind::World);
    if (LLViewerObject* object = gObjectList.findObject(sTarget))
    {
        if (sObjectNames.find(sTarget) == sObjectNames.end())
        {
            LLSelectMgr::getInstance()->requestObjectPropertiesFamily(object);      // asks the simulator for the name; rememberObjectName gets the answer
        }
        waitForObjectName(sTarget, 0);      // says it when it is known (at once when it already is)
    }
}

void RKSpeechChat::openTargetMenu()
{
    // an object the object keys stopped on, if it is still close by (it opens at the middle of the whole object)
    if (sTargetIsObject && sTarget.notNull())
    {
        F32 object_range = 0.f;
        for (const NearbyThing& thing : nearbyThings(object_range))
        {
            if (thing.id != sTarget)
            {
                continue;
            }
            std::string name = "object";
            auto known = sObjectNames.find(sTarget);
            if (known != sObjectNames.end() && !known->second.empty())
            {
                name = known->second;
            }
            if (LLToolPie::getInstance()->openMenuForObject(sTarget, thing.center))
            {
                RKSpeechUI::say("for " + name, false, RKSpeechUI::Kind::World);
            }
            return;
        }
        sTarget.setNull();          // it is gone or out of range: yourself below
        sTargetIsObject = false;
    }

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
        RKSpeechUI::say("for " + who, false, RKSpeechUI::Kind::World);       // after the menu's own "pie menu"
    }
}
