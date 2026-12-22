/**
 * @file rkactions.cpp
 * @brief LEAP operations for the events of the pump "RKFeed": answering offers and requests, looking up who sits
 */

#include "llviewerprecompiledheaders.h"

#include "rkactions.h"

#include "rkfeed.h"

#include "llagentdata.h"
#include "llnotifications.h"
#include "llselectmgr.h"
#include "llviewerobject.h"
#include "llviewerobjectlist.h"
#include "llvoavatar.h"
#include "llsdutil.h"
#include "stringize.h"

#include <map>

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
    add("getObjectInfo",
        "What the viewer knows about the object [\"object_id\"] (it must be in view and not an avatar): [\"known\"], and when known the\n"
        "fields of an \"object_info\" event. The simulator answers for the root of a linked set, so for a part of a set the answer is\n"
        "the root's, and [\"root_id\"] is its id (the id of the \"object_info\" event). Without a remembered answer, or with [\"refresh\"]\n"
        "true, one properties request is sent to the simulator and its answer arrives as an \"object_info\" event.\n"
        "[\"requested\"] says whether a request was sent.",
        &RKActions::getObjectInfo);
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

void RKActions::getObjectInfo(const LLSD& request)
{
    Response response(LLSD(), request);
    const LLUUID id = request["object_id"].asUUID();
    LLViewerObject* object = id.notNull() ? gObjectList.findObject(id) : nullptr;
    if (!object || object->isAvatar() || !object->getRegion())
    {
        return response.error("getObjectInfo: that object is not in view");
    }

    // the simulator answers for the root of a linked set (the viewer's own requests are all for roots)
    LLViewerObject* root = object->getRootEdit();
    if (!root || !root->getRegion())
    {
        return response.error("getObjectInfo: that object is not in view");
    }
    const LLUUID root_id = root->getID();

    // a set is asked about once in two seconds at most
    static std::map<LLUUID, F64> sAskedAt;
    const LLSD known = RKFeed::findObjectInfo(root_id);
    const bool wanted = known.isUndefined() || request["refresh"].asBoolean();
    const F64 now = LLTimer::getTotalSeconds();
    auto asked = sAskedAt.find(root_id);
    bool requested = false;
    if (wanted && (asked == sAskedAt.end() || now - asked->second > 2.0))
    {
        if (sAskedAt.size() > 512)
        {
            sAskedAt.clear();
        }
        sAskedAt[root_id] = now;
        LLSelectMgr::getInstance()->requestObjectPropertiesFamily(root);
        requested = true;
    }

    response["object_id"] = id;
    response["root_id"] = root_id;
    response["known"] = known.isDefined();
    response["requested"] = requested;
    if (known.isDefined())
    {
        for (LLSD::map_const_iterator it = known.beginMap(); it != known.endMap(); ++it)
        {
            response[it->first] = it->second;
        }
    }
}
