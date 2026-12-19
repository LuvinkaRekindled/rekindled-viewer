/**
 * @file rkspeechui.h
 * @brief Says what the interface is doing, for people who use a screen reader.
 *
 * The hooks in the controls call these; each one does nothing unless speech is on (RKSpeech::isActive).
 * See indra/llcommon/rkspeech.h for how text reaches the reader.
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

#ifndef RK_RKSPEECHUI_H
#define RK_RKSPEECHUI_H

#include <functional>
#include <string>
#include <vector>

class LLView;
class LLPanel;
class LLFlatListView;
class LLUICtrl;
class LLMenuItemGL;
class LLScrollListCtrl;
class LLFolderView;
class LLFolderViewItem;
class LLFolderViewFolder;

// A list row (or any view) that knows how to say what it shows, such as a friend with their name and status.
class RKSpeechDescribable
{
public:
    virtual ~RKSpeechDescribable() {}
    virtual std::string speechDescription() const = 0;
};

namespace RKSpeechUI
{
    // What a line of speech is about. "Only read for" (RKSpeech::onlyFor) lets through only the kinds it names: Chat, Notification
    // and World. Interface (focus, menus, lists, tabs, hover ...) is read only when nothing is named. Typing (the typing echo,
    // which has its own setting) and Always (the keys that ask for something: read last chat, where am I, who is nearby) are never held back.
    // Selection (the selected text read back after you select) is read when nothing is named or when Chat or Notification is.
    enum class Kind { Interface, Chat, Notification, World, Typing, Always, Selection };

    // Speaks text; the same text twice within a quarter of a second is dropped.
    void say(const std::string& text, bool interrupt = true, Kind kind = Kind::Interface);

    // Typing echo, for when the viewer's own voice is speaking (see RKSpeech::echoTyping). A printable character was
    // typed into the focused text field: it is said, and the word it finishes is said after a space. Never in a
    // password field or a read-only one.
    void typedChar(unsigned int character);

    // A key is about to be handled by the focused text field: Backspace and Delete say the character they remove,
    // Left and Right the character they pass, Enter and Escape end the word.
    void keyPressed(int key, unsigned int mask);

    // Words for hearing: links and web addresses become "link", a link with a name becomes the name.
    // A Second Life link is turned into the person or place it stands for by the resolver below, when there is one.
    std::string plainText(const std::string& text);
    void setLinkResolver(std::function<std::string(const std::string& url)> resolver);

    // Called every frame. When the text selected in the focused text field has stayed the same for half a second
    // (a mouse drag or Shift with the arrows has stopped), says it. Never reads a password field.
    void selectionTick();

    // Keyboard focus moved to this view: its name, kind and value, and the window title when the window changed.
    void focusChanged(LLView* view);

    // A notification or dialog appeared. A question that waits for an answer (important) cuts off what is being
    // said; the focus message that follows when its button takes focus waits its turn, like after a tab.
    void notification(const std::string& text, bool important);

    // A tab was selected. The focus message that follows a moment later (focus goes into the new tab) waits its turn.
    void tabSelected(const std::string& text);

    // A control with keyboard focus was changed: check box, radio buttons, combo box, slider, spinner.
    void committed(LLUICtrl* ctrl);

    // A menu item became the highlighted one.
    void menuItemHighlighted(LLMenuItemGL* item);

    // A row of a list was selected, when the list has keyboard focus.
    void listSelected(LLScrollListCtrl* list);

    // A row of a list of panels (friends, groups, ...) was selected, when the list has keyboard focus.
    void flatListSelected(LLFlatListView* list, LLPanel* item);

    // Called every frame with the views under the mouse. After the mouse rests on a control or list row for a
    // moment, says what it is (the way a screen reader tracks the mouse). Stays quiet over the 3D world.
    void hoverTick(const std::vector<LLView*>& under_mouse);

    // An inventory style tree: an item was selected / a folder opened or closed, when the tree has keyboard focus.
    void folderSelected(LLFolderView* root, LLFolderViewItem* item);
    void folderOpened(LLFolderViewFolder* folder);
}

#endif // RK_RKSPEECHUI_H
