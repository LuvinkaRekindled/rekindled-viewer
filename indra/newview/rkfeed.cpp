/**
 * @file rkfeed.cpp
 * @brief Events about incoming messages and requests, posted on the LLEventPump named "RKFeed"
 */

#include "llviewerprecompiledheaders.h"

#include "rkfeed.h"

#include "rkactions.h"

#include "llagentdata.h"
#include "llavatarname.h"
#include "llavatarnamecache.h"
#include "llchat.h"
#include "llevents.h"
#include "llviewerobject.h"
#include "llvoavatar.h"

#include <cstdlib>
#include <cstring>
#include <map>
#include <memory>

namespace RKFeed
{

bool enabled()
{
    static const bool sEnabled = []()
    {
        const char* const env = getenv("RK_LEAP");
        return env && *env && strcmp(env, "0") != 0;
    }();
    return sEnabled;
}

void post(const char* type, LLSD data)
{
    if (!enabled())
    {
        return;
    }
    data["type"] = type;
    LLEventPumps::instance().obtain("RKFeed").post(data);
}

void postChat(const LLChat& chat, const std::string& text, const LLUUID& owner_id)
{
    if (!enabled() || chat.mMuted || chat.mFromID == gAgentID)
    {
        return;
    }

    const char* chat_type = "other";
    switch (chat.mChatType)
    {
    case CHAT_TYPE_WHISPER:   chat_type = "whisper"; break;
    case CHAT_TYPE_NORMAL:    chat_type = "normal"; break;
    case CHAT_TYPE_SHOUT:     chat_type = "shout"; break;
    case CHAT_TYPE_OOC:       chat_type = "ooc"; break;
    case CHAT_TYPE_DEBUG_MSG: chat_type = "debug"; break;
    case CHAT_TYPE_REGION:    chat_type = "region"; break;
    case CHAT_TYPE_OWNER:     chat_type = "owner"; break;
    case CHAT_TYPE_DIRECT:    chat_type = "direct"; break;
    default: break;
    }

    const char* source_type = "unknown";
    switch (chat.mSourceType)
    {
    case CHAT_SOURCE_SYSTEM:   source_type = "system"; break;
    case CHAT_SOURCE_AGENT:    source_type = "agent"; break;
    case CHAT_SOURCE_OBJECT:   source_type = "object"; break;
    case CHAT_SOURCE_TELEPORT: source_type = "teleport"; break;
    case CHAT_SOURCE_REGION:   source_type = "region"; break;
    default: break;
    }

    LLSD event;
    event["from_id"] = chat.mFromID;
    event["from_name"] = chat.mFromName;
    event["text"] = text;
    event["chat_type"] = chat_type;
    event["source_type"] = source_type;
    event["owner_id"] = owner_id;
    post("chat", event);
}

void postSit(LLVOAvatar* avatar)
{
    if (!enabled() || !avatar)
    {
        return;
    }
    LLSD event;
    event["avatar_id"] = avatar->getID();
    LLAvatarName av_name;
    event["avatar_name"] = LLAvatarNameCache::get(avatar->getID(), &av_name) ? av_name.getCompleteName() : std::string();
    event["self"] = avatar->isSelf();
    event["sitting"] = avatar->isSitting();
    // the object the avatar sits on: its parent (still set when it gets off)
    LLViewerObject* seat = static_cast<LLViewerObject*>(avatar->getParent());
    event["object_id"] = seat ? LLSD(seat->getID()) : LLSD();
    post("sit", event);
}

namespace
{
// the last answer for each object; names are cheap to ask for again, so it starts over when it gets big
std::map<LLUUID, LLSD> sObjectInfo;
}

void postObjectInfo(const LLUUID& object_id, const std::string& name, const std::string& description,
                    const LLUUID& owner_id, const LLUUID& group_id,
                    U32 base_mask, U32 owner_mask, U32 group_mask, U32 everyone_mask, U32 next_owner_mask)
{
    if (!enabled())
    {
        return;
    }
    LLSD event;
    event["object_id"] = object_id;
    event["name"] = name;
    event["description"] = description;
    event["owner_id"] = owner_id;
    event["group_id"] = group_id;
    event["base_mask"] = (S32)base_mask;
    event["owner_mask"] = (S32)owner_mask;
    event["group_mask"] = (S32)group_mask;
    event["everyone_mask"] = (S32)everyone_mask;
    event["next_owner_mask"] = (S32)next_owner_mask;
    if (sObjectInfo.size() > 512)
    {
        sObjectInfo.clear();
    }
    sObjectInfo[object_id] = event;
    post("object_info", event);
}

LLSD findObjectInfo(const LLUUID& object_id)
{
    auto found = sObjectInfo.find(object_id);
    return found != sObjectInfo.end() ? found->second : LLSD();
}

namespace
{

// accept / decline (request: refusing option); -2 = no such answer
const NotificationKind kKinds[] =
{
    { "TeleportOffered",                        "teleport_offer",  "offer",      0,  1 },
    { "TeleportOffered_SLUrl",                  "teleport_offer",  "offer",      0,  1 },
    { "TeleportOffered_MaturityExceeded",       "teleport_offer",  "offer",     -2,  1 },
    { "TeleportOffered_MaturityExceeded_SLUrl", "teleport_offer",  "offer",     -2,  1 },
    { "TeleportRequest",                        "teleport_offer",  "request",    0,  1 },
    { "UserGiveItem",                           "inventory_offer", "offer",      0,  1 },
    { "UserGiveItemLegacy",                     "inventory_offer", "offer",      0,  1 },
    { "ObjectGiveItem",                         "inventory_offer", "offer",      0,  1 },
    { "OwnObjectGiveItem",                      "inventory_offer", "offer",      0,  1 },
    { "ScriptQuestion",                         "request",         "permission", -2, 1 },
    { "ScriptQuestionCaution",                  "request",         "permission", -2, 1 },
    { "ScriptQuestionExperience",               "request",         "permission", -2, 1 },
    { "ScriptDialog",                           "request",         "dialog",     -2, -1 },
    { "ScriptDialogGroup",                      "request",         "dialog",     -2, -1 },
    { "LoadWebPage",                            "request",         "web_page",   -2, 1 },
    { "GotoURL",                                "request",         "url",        -2, 0 },
};

std::string avatar_name(const LLUUID& id)
{
    LLAvatarName av_name;
    return id.notNull() && LLAvatarNameCache::get(id, &av_name) ? av_name.getCompleteName() : std::string();
}

void post_notification(const LLNotificationPtr& notification)
{
    const NotificationKind* kind = findKind(notification->getName());
    if (!kind)
    {
        return;
    }
    const LLSD& payload = notification->getPayload();
    const LLSD& subst = notification->getSubstitutions();
    const std::string event_type = kind->event;

    LLSD event;
    event["id"] = notification->getID();
    event["name"] = notification->getName();
    event["kind"] = kind->kind;

    if (event_type == "teleport_offer")
    {
        const LLUUID from_id = payload["from_id"].asUUID();
        event["from_id"] = from_id;
        event["from_name"] = avatar_name(from_id);
        event["lure_id"] = payload["lure_id"];
        event["text"] = subst["MESSAGE"];
        event["maturity"] = subst["MATURITY_STR"];
        event["can_accept"] = kind->accept >= 0;
    }
    else if (event_type == "inventory_offer")
    {
        // The sender's id and name, the item's name and its type (localized text) come from the notification's
        // substitutions; the payload's object_id is the item's inventory id only for an offer from an agent (for an object
        // the viewer makes up an id from the item's name, which must not be reported as an item id).
        const bool from_object = std::string(notification->getName()).rfind("UserGiveItem", 0) != 0;
        event["from_id"] = payload["from_id"];
        event["from_name"] = subst["NAME"];
        event["from_object"] = from_object;
        event["item_id"] = from_object ? LLSD() : payload["object_id"];
        event["item_name"] = subst["[OBJECTNAME]"];
        event["item_type"] = subst["OBJECTTYPE"];
    }
    else
    {
        event["object_id"] = payload.has("task_id") ? payload["task_id"] : payload["object_id"];
        event["object_name"] = payload.has("object_name") ? payload["object_name"] : subst["OBJECTNAME"];
        event["owner_name"] = payload.has("owner_name") ? payload["owner_name"] : subst["NAME"];
        event["title"] = subst["TITLE"];
        event["text"] = subst.has("QUESTIONS") ? subst["QUESTIONS"] : subst["MESSAGE"];
        event["url"] = subst["URL"];
        if (payload.has("questions"))
        {
            event["questions"] = payload["questions"];
        }
        if (std::string(kind->kind) == "dialog")
        {
            LLSD buttons = LLSD::emptyArray();
            LLNotificationFormPtr form = notification->getForm();
            for (S32 i = 0; form && i < form->getNumElements(); ++i)
            {
                LLSD element = form->getElement(i);
                if (element["type"].asString() == "button" && element["index"].asInteger() >= 0)
                {
                    buttons.append(element["text"]);
                }
            }
            event["buttons"] = buttons;
        }
    }
    post(event_type.c_str(), event);
}

bool on_notification_changed(const LLSD& change)
{
    if (change["sigtype"].asString() == "add")
    {
        LLNotificationPtr notification = LLNotifications::instance().find(change["id"].asUUID());
        if (notification)
        {
            post_notification(notification);
        }
    }
    return false;   // never stop the other listeners
}

boost::signals2::connection sNotificationConnection;
std::unique_ptr<RKActions> sActions;

}

const NotificationKind* findKind(const std::string& notification_name)
{
    for (const NotificationKind& kind : kKinds)
    {
        if (notification_name == kind.name)
        {
            return &kind;
        }
    }
    return nullptr;
}

bool respondOption(const LLNotificationPtr& notification, S32 option)
{
    LLSD response = notification->getResponseTemplate();
    if (option >= 0)
    {
        bool found = false;
        LLNotificationFormPtr form = notification->getForm();
        for (S32 i = 0; form && i < form->getNumElements(); ++i)
        {
            LLSD element = form->getElement(i);
            if (element["type"].asString() == "button" && element["index"].asInteger() == option)
            {
                response[element["name"].asString()] = true;
                found = true;
                break;
            }
        }
        if (!found)
        {
            return false;
        }
    }
    notification->respond(response);
    return true;
}

void init()
{
    if (!enabled() || sActions)
    {
        return;
    }
    sActions = std::make_unique<RKActions>();
    LLNotificationChannelPtr channel = LLNotifications::instance().getChannel("Visible");
    if (channel)
    {
        sNotificationConnection = channel->connectChanged(&on_notification_changed);
    }
}

void cleanup()
{
    sNotificationConnection.disconnect();
    sActions.reset();
}

}
