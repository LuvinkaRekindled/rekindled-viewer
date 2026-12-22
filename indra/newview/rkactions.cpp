/**
 * @file rkactions.cpp
 * @brief LEAP operations for the events of the pump "RKFeed": answering offers and requests, looking up who sits
 */

#include "llviewerprecompiledheaders.h"

#include "rkactions.h"

#include "rkfeed.h"

#include "llagentdata.h"
#include "llnotifications.h"
#include "llviewerobject.h"
#include "llviewerobjectlist.h"
#include "llvoavatar.h"
#include "llsdutil.h"
#include "stringize.h"

RKActions::RKActions() :
    LLEventAPI("RKActions",
               "Operations for the events of the event pump \"RKFeed\": answering offers and requests, looking up who sits")
{
    add("answerOffer",
        "Answer the teleport offer or inventory offer with notification id [\"id\"] (from an \"RKFeed\" event):\n"
        "[\"answer\"] is \"accept\" or \"decline\". An offer that would change the maturity preference can only be declined.",
        &RKActions::answerOffer,
        LLSDMap("id", LLSD())("answer", LLSD()));
    add("denyRequest",
        "Refuse the request with notification id [\"id\"] (a \"request\" event): a script permission, a script dialog\n"
        "(it is ignored), a web page or an URL. Nothing is granted.",
        &RKActions::denyRequest,
        LLSDMap("id", LLSD()));
    add("getSitInfo",
        "Whether the avatar [\"avatar_id\"] (default: this agent) sits, and on what: [\"sitting\"], [\"object_id\"] (undefined for a sit on\n"
        "the ground), [\"ground_sit\"], [\"self\"]. The avatar must be in view.",
        &RKActions::getSitInfo);
}

namespace
{
// the active notification [\"id\"] of a request, in the table with the wanted event type, or null (the error is set)
LLNotificationPtr findActive(const LLSD& request, const char* event, const RKFeed::NotificationKind*& kind, LLEventAPI::Response& response)
{
    LLUUID id = request["id"].asUUID();
    LLNotificationPtr notification = id.notNull() ? LLNotifications::instance().find(id) : LLNotificationPtr();
    if (!notification)
    {
        response.error(STRINGIZE(request["op"].asString() << ": no notification with that id"));
        return LLNotificationPtr();
    }
    kind = RKFeed::findKind(notification->getName());
    const bool is_request = kind && std::string(kind->event) == "request";
    if (!kind || (std::string(event) == "request") != is_request)
    {
        response.error(STRINGIZE(request["op"].asString() << ": the notification \"" << notification->getName() << "\" is not one this operation answers"));
        return LLNotificationPtr();
    }
    if (!notification->isActive())
    {
        response.error(STRINGIZE(request["op"].asString() << ": the notification was already answered or has expired"));
        return LLNotificationPtr();
    }
    return notification;
}
}

void RKActions::answerOffer(const LLSD& request)
{
    Response response(LLSD(), request);
    const RKFeed::NotificationKind* kind = nullptr;
    LLNotificationPtr notification = findActive(request, "offer", kind, response);
    if (!notification)
    {
        return;
    }

    const std::string answer = request["answer"].asString();
    int option;
    if (answer == "accept")
    {
        option = kind->accept;
        if (option < 0)
        {
            return response.error("answerOffer: this offer can only be declined");
        }
    }
    else if (answer == "decline")
    {
        option = kind->decline;
    }
    else
    {
        return response.error("answerOffer: [\"answer\"] must be \"accept\" or \"decline\"");
    }
    if (!RKFeed::respondOption(notification, option))
    {
        return response.error("answerOffer: the notification has no such button");
    }
    response["answered"] = answer;
    response["name"] = notification->getName();
}

void RKActions::denyRequest(const LLSD& request)
{
    Response response(LLSD(), request);
    const RKFeed::NotificationKind* kind = nullptr;
    LLNotificationPtr notification = findActive(request, "request", kind, response);
    if (!notification)
    {
        return;
    }
    if (!RKFeed::respondOption(notification, kind->decline))
    {
        return response.error("denyRequest: the notification has no such button");
    }
    response["denied"] = true;
    response["name"] = notification->getName();
}

void RKActions::getSitInfo(const LLSD& request)
{
    Response response(LLSD(), request);
    const LLUUID id = request.has("avatar_id") ? request["avatar_id"].asUUID() : gAgentID;
    LLViewerObject* object = id.notNull() ? gObjectList.findObject(id) : nullptr;
    if (!object || !object->isAvatar())
    {
        return response.error("getSitInfo: that avatar is not in view");
    }
    LLVOAvatar* avatar = static_cast<LLVOAvatar*>(object);
    LLViewerObject* seat = static_cast<LLViewerObject*>(avatar->getParent());
    response["avatar_id"] = id;
    response["self"] = avatar->isSelf();
    response["sitting"] = avatar->isSitting();
    response["object_id"] = seat ? LLSD(seat->getID()) : LLSD();
    response["ground_sit"] = avatar->isSitting() && !seat;
}
