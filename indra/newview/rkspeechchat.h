/**
 * @file rkspeechchat.h
 * @brief Reads new chat lines to people who use a screen reader.
 *
 * $LicenseInfo:firstyear=2026&license=viewerlgpl$
 * Copyright (C) 2026, Rekindled Viewer Project
 *
 * This library is free software; you can redistribute it and/or
 * modify it under the terms of the GNU Lesser General Public
 * License as published by the Free Software Foundation;
 * version 2.1 of the License only.
 *
 * This library is distributed in the hope that it will be useful,
 * but WITHOUT ANY WARRANTY; without even the implied warranty of
 * MERCHANTABILITY or FITNESS FOR A PARTICULAR PURPOSE.  See the GNU
 * Lesser General Public License for more details.
 * $/LicenseInfo$
 */

#ifndef RK_RKSPEECHCHAT_H
#define RK_RKSPEECHCHAT_H

#include <string>

#include "llnotificationptr.h"

class LLChat;

namespace RKSpeechChat
{
    // A line that was just added to nearby chat or to an IM window. Speaks "Name: text" (queued behind what is
    // being said), unless it is your own, from a saved log, or muted. Does nothing when speech is off.
    void sayChat(const LLChat& chat);

    // A notification that was just shown as a toast or a dialog: what it says, and its buttons. One that asks for
    // an answer (it has buttons) interrupts what is being said; a plain tip waits its turn.
    void sayNotification(LLNotificationPtr notification);

    // The key actions. readBack says the newest line that was spoken (chat, IM or notice), and each press within a few
    // seconds goes one line further back. sayWhereAmI says the region, parcel, position and the way you face.
    // sayNearby names the people close by with their distance and direction, nearest first.
    void readBack();
    void sayWhereAmI();
    void sayNearby();

    // Pie menus without a mouse. stepTarget moves to the next (or previous) person close by, nearest first, and says
    // their name, distance and direction; past the last it starts again. openTargetMenu opens the right-click menu of
    // the person it stopped on, as a click on their name tag would, or your own when there is nobody (or they left).
    void stepTarget(bool forward);
    void openTargetMenu();

    // Lets spoken text say who or where a Second Life link is, as the viewer shows it, instead of "link".
    void installLinkResolver();

    // The words of a chat line as they should be heard: links and web addresses become "link".
    std::string plainChatText(const std::string& text);
}

#endif // RK_RKSPEECHCHAT_H
