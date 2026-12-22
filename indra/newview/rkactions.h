/**
 * @file rkactions.h
 * @brief LEAP operations for the events of the pump "RKFeed": answering offers and requests, looking up who sits
 *
 * The API "RKActions" exists only when the environment variable RK_LEAP is set.
 *  answerOffer {id, answer}  "id" is the id of a "teleport_offer" or "inventory_offer" event, "answer" is "accept" or "decline".
 *                            An offer that would change the maturity preference can only be declined.
 *  denyRequest {id}          "id" is the id of a "request" event; the request is refused (a script dialog is ignored).
 *  getSitInfo {avatar_id}    whether an avatar in view sits, and on what: sitting, object_id (undefined for a sit on the
 *                            ground), ground_sit, self. Without "avatar_id" this agent is meant.
 *  getObjectInfo {object_id, refresh}  what the viewer knows about an object in view (not an avatar): known, and when known the
 *                            fields of the "object_info" event of "RKFeed" (name, description, owner_id, ...). The simulator
 *                            answers for the root of a linked set: for a part of a set the answer is the root's, and root_id is
 *                            its id (the object_id of the "object_info" event). When nothing is known yet, or "refresh" is
 *                            true, one properties request goes to the simulator (at most one per set in two seconds) and its
 *                            answer arrives as an "object_info" event; "requested" says whether a request was sent.
 *  say {text}                say the text in public chat on channel 0, as a line typed into the nearby chat box is said. The text is
 *                            sent as it is (no channel number, gesture or command is read from it).
 *  im {to, text}             send an instant message to the avatar "to" the way the instant message window does (the conversation
 *                            is opened or brought forward). The avatar's name must be known to the viewer, otherwise the call is
 *                            refused and a later call works. Refused when a restriction in force forbids it.
 *                            "say" and "im" take at most 1000 bytes of text and at most one call per second each.
 *  moveToConfiguredFolder {item_id}  move an inventory item into the one folder named by the setting RKLeapMoveFolder (the exact name of a
 *                            plain folder directly under My Inventory, existing exactly once). The destination is never a
 *                            parameter. Refused when the setting is empty or names no such folder, when the item is not one of this
 *                            agent's items, is a link, or is in the Current Outfit or My Outfits folders. An item that is already in
 *                            the folder is reported (already_there) and left alone.
 *  listOutfits               the outfit folders directly under My Outfits: outfits, an array of maps with name and id.
 *  getCurrentOutfit          the outfit the viewer records for this agent: name and outfit_id (undefined when none is recorded),
 *                            dirty (true: it was changed since it was put on).
 *  wearOutfit {name}         put on the outfit named "name", replacing the current outfit, the way "Wear" on an outfit folder does.
 *                            Only an outfit folder directly under My Outfits, found by its exact name and existing exactly once,
 *                            is accepted; nothing else can be put on through this API. It answers at once (requested); the change
 *                            takes a while and getCurrentOutfit shows when it is recorded. An outfit that is already worn and
 *                            unchanged is left alone (already_worn). At most one change per 10 seconds.
 * No operation of this API grants a script permission or answers anything but the notifications of rkfeed.h's table.
 */
#ifndef RK_RKACTIONS_H
#define RK_RKACTIONS_H

#include "lleventapi.h"

class RKActions : public LLEventAPI
{
public:
    RKActions();

private:
    void answerOffer(const LLSD& request);
    void denyRequest(const LLSD& request);
    void getSitInfo(const LLSD& request);
    void getObjectInfo(const LLSD& request);
    void say(const LLSD& request);
    void im(const LLSD& request);
    void moveToConfiguredFolder(const LLSD& request);
    void listOutfits(const LLSD& request);
    void getCurrentOutfit(const LLSD& request);
    void wearOutfit(const LLSD& request);
};

#endif // RK_RKACTIONS_H
