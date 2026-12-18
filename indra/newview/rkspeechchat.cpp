/**
 * @file rkspeechchat.cpp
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

#include "llviewerprecompiledheaders.h"

#include "rkspeechchat.h"

#include "llagent.h"
#include "llchat.h"
#include "llnotifications.h"
#include "lltrans.h"
#include "llurlmatch.h"
#include "llurlregistry.h"
#include "rkspeech.h"
#include "rkspeechui.h"
#include "rlvactions.h"

void RKSpeechChat::installLinkResolver()
{
    RKSpeechUI::setLinkResolver([](const std::string& url) -> std::string
    {
        LLUrlMatch match;
        if (!LLUrlRegistry::instance().findUrl(url, match) || match.getStart() != 0)
        {
            return std::string();
        }
        std::string label = match.getLabel();
        LLStringUtil::trim(label);
        // a name that is still being fetched shows as "Loading...", which is not worth saying
        if (label.empty() || label == LLTrans::getString("LoadingData"))
        {
            return std::string();
        }
        return label;
    });
}

void RKSpeechChat::sayNotification(LLNotificationPtr notification)
{
    if (!notification || !RKSpeech::instance().isActive())
    {
        return;
    }
    std::string message = RKSpeechUI::plainText(notification->getMessage());
    LLStringUtil::trim(message);
    if (message.empty())
    {
        return;
    }
    if (message.size() > 800)
    {
        message = utf8str_truncate(message, 800) + ", and more";
    }

    // the buttons, in the order they are shown
    std::string buttons;
    S32 button_count = 0;
    if (LLNotificationFormPtr form = notification->getForm())
    {
        for (S32 i = 0; i < form->getNumElements(); ++i)
        {
            const LLSD element = form->getElement(i);
            if (element["type"].asString() == "button")
            {
                std::string label = element["text"].asString();
                LLStringUtil::trim(label);
                if (!label.empty())
                {
                    buttons += (button_count++ ? ", " : "") + label;
                }
            }
        }
    }

    std::string line;
    const std::string type = notification->getType();
    if (type == "alert" || type == "alertmodal")
    {
        line = "Alert. ";
    }
    line += message;
    if (button_count > 0)
    {
        line += ". Buttons: " + buttons;
    }
    RKSpeechUI::notification(line, button_count > 0);
}

std::string RKSpeechChat::plainChatText(const std::string& text)
{
    return RKSpeechUI::plainText(text);
}

void RKSpeechChat::sayChat(const LLChat& chat)
{
    if (!RKSpeech::instance().isActive())
    {
        return;
    }
    if (chat.mMuted
        || chat.mFromID == gAgent.getID()                                       // your own words
        || chat.mChatStyle == CHAT_STYLE_HISTORY                                // lines read back from a saved log
        || chat.mChatStyle == CHAT_STYLE_SERVER_HISTORY
        || chat.mChatStyle == CHAT_STYLE_TELEPORT_SEP
        || chat.mSourceType == CHAT_SOURCE_TELEPORT)
    {
        return;
    }

    std::string name = chat.mFromName;
    // With @shownames on, names are hidden: speak only what was already filtered, and never the name
    if (RlvActions::isRlvEnabled() && !RlvActions::canShowName(RlvActions::SNC_DEFAULT))
    {
        if (!chat.mRlvNamesFiltered)
        {
            return;
        }
        name.clear();
    }

    std::string text = chat.mText;
    bool emote = false;
    if (text.compare(0, 4, "/me ") == 0)
    {
        text.erase(0, 4);
        emote = true;
    }
    else if (text.compare(0, 4, "/me'") == 0)
    {
        text.erase(0, 3);
        emote = true;
    }
    text = plainChatText(text);
    if (text.find_first_not_of(" \t\r\n") == std::string::npos)
    {
        return;
    }

    std::string line;
    if (name.empty())
    {
        line = text;
    }
    else
    {
        line = name + (emote ? " " : ": ") + text;
    }
    RKSpeechUI::say(line, false);
}
