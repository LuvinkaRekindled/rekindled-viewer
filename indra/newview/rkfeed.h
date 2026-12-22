/**
 * @file rkfeed.h
 * @brief Events about incoming messages and requests, posted on the LLEventPump named "RKFeed"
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
 *          "unknown"), owner_id. Chat of this agent and muted chat are not reported. The text is as
 *          received, without the "whispers:" or "shouts:" prefix.
 *  "teleport_offer"  id (of the notification), name (of the notification), kind ("offer": somebody offers to
 *          teleport this agent, "request": somebody asks to be teleported to this agent), from_id,
 *          from_name (empty when the name is not known yet), lure_id, text, maturity, can_accept (false:
 *          only declining is possible, accepting would change the maturity preference).
 *  "inventory_offer"  id, name, from_id (the sender's id; for an object, the id the viewer holds as
 *          sender), from_name, from_object, item_id (the inventory id of the offered item; undefined for an
 *          offer from an object, whose item arrives after the offer is accepted), item_name, item_type (the
 *          type as localized text).
 *  "request"  id, name, kind ("permission": a script asks for permissions, "dialog": a script dialog,
 *          "web_page", "url"), object_id, object_name, owner_name, title, text, url, buttons (the labels
 *          of the buttons of a script dialog), questions (for "permission": the permission bit mask).
 *          Reported for information; the operation "denyRequest" of the API "RKActions" is the only
 *          way to answer one through RKFeed's own operations.
 *  "sit"    avatar_id, avatar_name (empty when the name is not known yet), self (true: this agent),
 *          sitting (true: the avatar sat down, false: it stood up), object_id (the object it sits on or got off;
 *          undefined for a sit on the ground). Posted whenever the viewer sees the sitting state of an avatar
 *          change, also for an avatar that is already sitting when it comes into view.
 *  "object_info"  object_id, name, description, owner_id, group_id, base_mask, owner_mask, group_mask, everyone_mask,
 *          next_owner_mask (the permission masks as numbers). Posted whenever the simulator answers a properties
 *          request for an object, whoever asked (the operation "getObjectInfo" of the API "RKActions", the mouse
 *          hovering over an object, and so on). The simulator answers for the root of a linked set, so object_id
 *          is the root's id.
 * The operations "answerOffer" and "denyRequest" (API "RKActions", rkactions.h) answer the notifications
 * that "teleport_offer", "inventory_offer" and "request" events carry.
 */
#ifndef RK_RKFEED_H
#define RK_RKFEED_H

#include "llsd.h"
#include "lluuid.h"
#include "llnotifications.h"

#include <string>

class LLChat;
class LLVOAvatar;

namespace RKFeed
{
    // true when RK_LEAP is set to anything but empty or 0
    bool enabled();

    // posts the event on the pump "RKFeed" with ["type"] = type; does nothing when not enabled()
    void post(const char* type, LLSD data);

    // posts a "chat" event for a received line of nearby chat (text without any "whispers:" prefix)
    void postChat(const LLChat& chat, const std::string& text, const LLUUID& owner_id);

    // posts a "sit" event for an avatar whose sitting state just changed
    void postSit(LLVOAvatar* avatar);

    // remembers the simulator's answer to a properties request for an object and posts an "object_info" event
    void postObjectInfo(const LLUUID& object_id, const std::string& name, const std::string& description,
                        const LLUUID& owner_id, const LLUUID& group_id,
                        U32 base_mask, U32 owner_mask, U32 group_mask, U32 everyone_mask, U32 next_owner_mask);

    // the last answer remembered for an object (the fields of the "object_info" event), or an undefined LLSD
    LLSD findObjectInfo(const LLUUID& object_id);

    // starts reporting offers and requests (the notifications of the table below) and registers the API "RKActions";
    // does nothing when not enabled(). cleanup() stops both.
    void init();
    void cleanup();

    // The notifications that are reported and can be answered. "accept" / "decline" are the form button indexes that
    // answer an offer (-2: this answer does not exist); "deny" is the index that refuses a request (-1: the script
    // dialog's own "ignore", which sends nothing to the script).
    struct NotificationKind
    {
        const char* name;       // the notification's name
        const char* event;      // "teleport_offer", "inventory_offer" or "request"
        const char* kind;
        int accept;
        int decline;            // for a request: the refusing option
    };
    const NotificationKind* findKind(const std::string& notification_name);

    // answers a notification by the index of one of its form buttons (-1: no button, the script dialog's "ignore");
    // false when the notification has no such button
    bool respondOption(const LLNotificationPtr& notification, S32 option);
}

#endif // RK_RKFEED_H
