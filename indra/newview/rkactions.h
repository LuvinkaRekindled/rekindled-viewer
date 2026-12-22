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
};

#endif // RK_RKACTIONS_H
