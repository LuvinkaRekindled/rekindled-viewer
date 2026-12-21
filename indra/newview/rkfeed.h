/**
 * @file rkfeed.h
 * @brief Events about incoming messages, posted on the LLEventPump named "RKFeed"
 *
 * A LEAP program receives them by listening to the pump "RKFeed" (the LEAP operation "listen"
 * with "source" set to "RKFeed"). Every event is a map with a "type" key; the other keys depend
 * on the type. Nothing is posted unless the environment variable RK_LEAP is set (the same switch
 * that allows LEAP programs to start).
 *
 * Event types:
 *  "im"    session_id, from_id, from_name, text, session_type ("p2p", "group", "adhoc" or "none"),
 *          is_announcement. Messages from this agent and system lines are not reported.
 *  "chat"  from_id, from_name, text, chat_type ("whisper", "normal", "shout", "ooc", "debug", "region",
 *          "owner", "direct", "other"), source_type ("system", "agent", "object", "teleport", "region",
 *          "unknown"), owner_id.
 *          Chat of this agent and muted chat are not reported. The text is as received, without
 *          the "whispers:" or "shouts:" prefix.
 */
#ifndef RK_RKFEED_H
#define RK_RKFEED_H

#include "llsd.h"
#include "lluuid.h"

#include <string>

class LLChat;

namespace RKFeed
{
    // true when RK_LEAP is set to anything but empty or 0
    bool enabled();

    // posts the event on the pump "RKFeed" with ["type"] = type; does nothing when not enabled()
    void post(const char* type, LLSD data);

    // posts a "chat" event for a received line of nearby chat (text without any "whispers:" prefix)
    void postChat(const LLChat& chat, const std::string& text, const LLUUID& owner_id);
}

#endif // RK_RKFEED_H
