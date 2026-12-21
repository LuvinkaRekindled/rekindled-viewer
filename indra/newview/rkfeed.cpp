/**
 * @file rkfeed.cpp
 * @brief Events about incoming messages, posted on the LLEventPump named "RKFeed"
 */

#include "llviewerprecompiledheaders.h"

#include "rkfeed.h"

#include "llagentdata.h"
#include "llchat.h"
#include "llevents.h"

#include <cstdlib>
#include <cstring>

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

}
