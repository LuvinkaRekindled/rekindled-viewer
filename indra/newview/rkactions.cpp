/**
 * @file rkactions.cpp
 * @brief LEAP operations that answer the offers and requests reported by the pump "RKFeed"
 */

#include "llviewerprecompiledheaders.h"

#include "rkactions.h"

#include "rkfeed.h"

#include "llnotifications.h"
#include "llsdutil.h"
#include "stringize.h"

RKActions::RKActions() :
    LLEventAPI("RKActions",
               "Operations that answer the offers and requests reported by the event pump \"RKFeed\"")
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
