/**
 * @file rkactions.cpp
 * @brief LEAP operations for the events of the pump "RKFeed": answering offers and requests, looking up who sits
 */

#include "llviewerprecompiledheaders.h"

#include "rkactions.h"

#include "rkfeed.h"

#include "fsfloaterim.h"
#include "fsnearbychathub.h"
#include "llagentdata.h"
#include "llappearancemgr.h"
#include "llavatarname.h"
#include "llavatarnamecache.h"
#include "llfoldertype.h"
#include "llimview.h"
#include "llinventorymodel.h"
#include "llnotifications.h"
#include "llselectmgr.h"
#include "llviewercontrol.h"
#include "llviewerinventory.h"
#include "llvoavatarself.h"
#include "rlvactions.h"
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
    add("say",
        "Say [\"text\"] in public chat on channel 0 (the way a line typed into the nearby chat box is said, the chat animation\n"
        "setting included). The text is sent as it is: no channel number, gesture or command is read from it. At most 1000 bytes,\n"
        "at most one call per second.",
        &RKActions::say,
        LLSDMap("text", LLSD()));
    add("im",
        "Send the instant message [\"text\"] to the avatar [\"to\"] the way the instant message window does: the conversation is opened\n"
        "(or brought forward) and the message is sent in it. The name of the avatar must be known to the viewer; if it is not yet, the\n"
        "call is refused and a later call works. Refused when a restriction in force forbids it. At most 1000 bytes, at most one call\n"
        "per second.",
        &RKActions::im,
        LLSDMap("to", LLSD())("text", LLSD()));
    add("moveToConfiguredFolder",
        "Move the inventory item [\"item_id\"] into the one folder named by the setting RKLeapMoveFolder (the name of a plain folder directly\n"
        "under My Inventory; it must exist exactly once). The destination is never a parameter. Refused when the setting is empty or does not\n"
        "name such a folder, when the item is not one of this agent's items, is a link, or is in the Current Outfit or My Outfits folders.\n"
        "An item that is already in the folder is reported ([\"already_there\"]) and not touched.",
        &RKActions::moveToConfiguredFolder,
        LLSDMap("item_id", LLSD()));
    add("listOutfits",
        "The outfit folders directly under My Outfits: [\"outfits\"], an array of maps with [\"name\"] and [\"id\"].",
        &RKActions::listOutfits);
    add("getCurrentOutfit",
        "The outfit this agent wears as the viewer records it: [\"name\"] and [\"outfit_id\"] (undefined when no outfit is recorded),\n"
        "[\"dirty\"] (true: it was changed since it was put on).",
        &RKActions::getCurrentOutfit);
    add("wearOutfit",
        "Put on the outfit named [\"name\"], replacing the current outfit, the way \"Wear\" on an outfit folder does. Only an outfit folder\n"
        "directly under My Outfits, found by its exact name, existing exactly once, is accepted; nothing else can be put on through\n"
        "this API. Answers at once ([\"requested\"]); the change takes a while, and getCurrentOutfit shows when it is recorded. An outfit\n"
        "that is already worn and unchanged is left alone ([\"already_worn\"]). At most one change per 10 seconds.",
        &RKActions::wearOutfit,
        LLSDMap("name", LLSD()));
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

const size_t kMaxTextBytes = 1000;
const F64 kMinSecondsBetween = 1.0;

// the text of a request, trimmed; false (the error is set) when it is empty or longer than kMaxTextBytes
bool textOf(const LLSD& request, std::string& text, LLEventAPI::Response& response)
{
    text = utf8str_trim(request["text"].asString());
    if (text.empty())
    {
        response.error(STRINGIZE(request["op"].asString() << ": [\"text\"] is empty"));
        return false;
    }
    if (text.length() > kMaxTextBytes)
    {
        response.error(STRINGIZE(request["op"].asString() << ": [\"text\"] is longer than " << kMaxTextBytes << " bytes"));
        return false;
    }
    return true;
}

// true (the error is set) when the last call of this kind was less than a second ago
bool tooSoon(F64 last_at, const LLSD& request, LLEventAPI::Response& response)
{
    if (LLTimer::getTotalSeconds() - last_at < kMinSecondsBetween)
    {
        response.error(STRINGIZE(request["op"].asString() << ": too soon, at most one call per second"));
        return true;
    }
    return false;
}

const F64 kMinSecondsBetweenOutfits = 10.0;

// the outfit folders directly under My Outfits: name and id
std::vector<std::pair<std::string, LLUUID>> outfitFolders()
{
    std::vector<std::pair<std::string, LLUUID>> outfits;
    const LLUUID my_outfits = gInventory.findCategoryUUIDForType(LLFolderType::FT_MY_OUTFITS);
    if (my_outfits.isNull())
    {
        return outfits;
    }
    LLInventoryModel::cat_array_t* categories = nullptr;
    LLInventoryModel::item_array_t* items = nullptr;
    gInventory.getDirectDescendentsOf(my_outfits, categories, items);
    if (categories)
    {
        for (const auto& category : *categories)
        {
            if (category->getPreferredType() == LLFolderType::FT_OUTFIT)
            {
                outfits.emplace_back(category->getName(), category->getUUID());
            }
        }
    }
    return outfits;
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

void RKActions::say(const LLSD& request)
{
    Response response(LLSD(), request);
    std::string text;
    static F64 sLastAt = -1000.0;
    if (!textOf(request, text, response) || tooSoon(sLastAt, request, response))
    {
        return;
    }
    // the overload that takes the channel: nothing in the text is read as a channel number
    const LLWString wtext = utf8str_to_wstring(text);
    FSNearbyChat::sendChatFromViewer(wtext, wtext, CHAT_TYPE_NORMAL, gSavedSettings.getBOOL("PlayChatAnim"), 0);
    sLastAt = LLTimer::getTotalSeconds();
    response["said"] = true;
}

void RKActions::im(const LLSD& request)
{
    Response response(LLSD(), request);
    const LLUUID to = request["to"].asUUID();
    if (to.isNull() || to == gAgentID)
    {
        return response.error("im: [\"to\"] must be the id of another avatar");
    }
    std::string text;
    static F64 sLastAt = -1000.0;
    if (!textOf(request, text, response) || tooSoon(sLastAt, request, response))
    {
        return;
    }
    if (!RlvActions::canStartIM(to) || !RlvActions::canSendIM(to))
    {
        return response.error("im: a restriction in force does not allow an instant message to that avatar");
    }
    LLAvatarName av_name;
    if (!LLAvatarNameCache::get(to, &av_name))
    {
        return response.error("im: the name of that avatar is not known yet, try again in a moment");
    }
    const LLUUID session_id = gIMMgr->addSession(av_name.getDisplayName(), IM_NOTHING_SPECIAL, to);
    if (session_id.isNull())
    {
        return response.error("im: the conversation could not be opened");
    }
    FSFloaterIM::show(session_id);
    LLIMModel::sendMessage(text, session_id, to, IM_NOTHING_SPECIAL);
    sLastAt = LLTimer::getTotalSeconds();
    response["sent"] = true;
    response["session_id"] = session_id;
}

void RKActions::moveToConfiguredFolder(const LLSD& request)
{
    Response response(LLSD(), request);
    const std::string folder_name = gSavedSettings.getString("RKLeapMoveFolder");
    if (folder_name.empty())
    {
        return response.error("moveToConfiguredFolder: the setting RKLeapMoveFolder is empty");
    }

    // the folder: a plain folder directly under My Inventory, found by its exact name, exactly once
    LLInventoryModel::cat_array_t* categories = nullptr;
    LLInventoryModel::item_array_t* items = nullptr;
    gInventory.getDirectDescendentsOf(gInventory.getRootFolderID(), categories, items);
    LLUUID folder_id;
    LLFolderType::EType folder_type = LLFolderType::FT_NONE;
    int found = 0;
    if (categories)
    {
        for (const auto& category : *categories)
        {
            if (category->getName() == folder_name)
            {
                ++found;
                folder_id = category->getUUID();
                folder_type = category->getPreferredType();
            }
        }
    }
    if (found != 1)
    {
        return response.error(STRINGIZE("moveToConfiguredFolder: " << found << " folders named \"" << folder_name
                                        << "\" directly under My Inventory (exactly one is needed)"));
    }
    if (folder_type != LLFolderType::FT_NONE)
    {
        return response.error("moveToConfiguredFolder: the configured folder is a system folder, a plain folder is needed");
    }

    const LLUUID item_id = request["item_id"].asUUID();
    LLViewerInventoryItem* item = item_id.notNull() ? gInventory.getItem(item_id) : nullptr;
    if (!item)
    {
        return response.error("moveToConfiguredFolder: no inventory item with that id (an item that has just arrived may need a moment)");
    }
    const LLUUID current_outfit = gInventory.findCategoryUUIDForType(LLFolderType::FT_CURRENT_OUTFIT);
    const LLUUID my_outfits = gInventory.findCategoryUUIDForType(LLFolderType::FT_MY_OUTFITS);
    if (item->getPermissions().getOwner() != gAgentID)
    {
        return response.error("moveToConfiguredFolder: that is not an item of this agent");
    }
    if (item->getIsLinkType())
    {
        return response.error("moveToConfiguredFolder: a link is not moved");
    }
    if ((current_outfit.notNull() && gInventory.isObjectDescendentOf(item_id, current_outfit)) ||
        (my_outfits.notNull() && gInventory.isObjectDescendentOf(item_id, my_outfits)))
    {
        return response.error("moveToConfiguredFolder: an item in the Current Outfit or My Outfits folders is not moved");
    }

    response["item_id"] = item_id;
    response["name"] = item->getName();
    response["folder_id"] = folder_id;
    if (item->getParentUUID() == folder_id)
    {
        response["moved"] = false;
        response["already_there"] = true;
        return;
    }
    gInventory.changeItemParent(item, folder_id, false);
    LLViewerInventoryItem* after = gInventory.getItem(item_id);
    if (!after || after->getParentUUID() != folder_id)
    {
        return response.error("moveToConfiguredFolder: the viewer did not move the item (a locked folder?)");
    }
    response["moved"] = true;
    response["already_there"] = false;
}

void RKActions::listOutfits(const LLSD& request)
{
    Response response(LLSD(), request);
    LLSD outfits = LLSD::emptyArray();
    for (const auto& outfit : outfitFolders())
    {
        outfits.append(LLSDMap("name", outfit.first)("id", outfit.second));
    }
    response["outfits"] = outfits;
}

void RKActions::getCurrentOutfit(const LLSD& request)
{
    Response response(LLSD(), request);
    std::string name;
    if (LLAppearanceMgr::instance().getBaseOutfitName(name))
    {
        response["name"] = name;
        response["outfit_id"] = LLAppearanceMgr::instance().getBaseOutfitUUID();
    }
    response["dirty"] = LLAppearanceMgr::instance().isOutfitDirty();
}

void RKActions::wearOutfit(const LLSD& request)
{
    Response response(LLSD(), request);
    const std::string name = request["name"].asString();
    if (name.empty())
    {
        return response.error("wearOutfit: [\"name\"] is empty");
    }
    if (!isAgentAvatarValid())
    {
        return response.error("wearOutfit: the avatar is not ready");
    }

    // only an outfit folder directly under My Outfits, by its exact name, exactly once
    LLUUID outfit_id;
    int found = 0;
    for (const auto& outfit : outfitFolders())
    {
        if (outfit.first == name)
        {
            ++found;
            outfit_id = outfit.second;
        }
    }
    if (found != 1)
    {
        return response.error(STRINGIZE("wearOutfit: " << found << " outfit folders named \"" << name
                                        << "\" directly under My Outfits (exactly one is needed)"));
    }

    response["name"] = name;
    response["outfit_id"] = outfit_id;
    std::string worn_name;
    LLAppearanceMgr& appearance = LLAppearanceMgr::instance();
    if (appearance.getBaseOutfitName(worn_name) && appearance.getBaseOutfitUUID() == outfit_id && !appearance.isOutfitDirty())
    {
        response["requested"] = false;
        response["already_worn"] = true;
        return;
    }

    static F64 sLastAt = -1000.0;
    if (LLTimer::getTotalSeconds() - sLastAt < kMinSecondsBetweenOutfits)
    {
        return response.error("wearOutfit: too soon, at most one change per 10 seconds");
    }
    sLastAt = LLTimer::getTotalSeconds();
    appearance.replaceCurrentOutfit(outfit_id);
    response["requested"] = true;
    response["already_worn"] = false;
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
