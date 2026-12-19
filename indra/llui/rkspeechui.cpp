/**
 * @file rkspeechui.cpp
 * @brief Says what the interface is doing, for people who use a screen reader.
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

#include "linden_common.h"

#include "rkspeechui.h"

#include "rkspeech.h"

#include "llaccordionctrltab.h"
#include "llbutton.h"
#include "llcheckboxctrl.h"
#include "llcombobox.h"
#include "llf32uictrl.h"
#include "llfloater.h"
#include "llflatlistview.h"
#include "llfocusmgr.h"
#include "llpanel.h"
#include "llfolderview.h"
#include "llfolderviewitem.h"
#include "llfolderviewmodel.h"
#include "lllineeditor.h"
#include "llmenugl.h"
#include "llradiogroup.h"
#include "llscrolllistctrl.h"
#include "llscrolllistitem.h"
#include "llsearcheditor.h"
#include "llslider.h"
#include "llsliderctrl.h"
#include "llspinctrl.h"
#include "lltabcontainer.h"
#include "lltextbox.h"
#include "lltexteditor.h"
#include "lluictrl.h"

#include <chrono>
#include <vector>

namespace
{
    std::string trimmed(std::string s)
    {
        LLStringUtil::trim(s);
        while (!s.empty() && (s.back() == ':' || s.back() == ' '))
        {
            s.pop_back();
        }
        return s;
    }

    std::string numberText(F32 value)
    {
        std::string s = llformat("%.2f", value);
        if (s.find('.') != std::string::npos)
        {
            while (!s.empty() && s.back() == '0')
            {
                s.pop_back();
            }
            if (!s.empty() && s.back() == '.')
            {
                s.pop_back();
            }
        }
        return s;
    }

    std::string join(const std::vector<std::string>& parts)
    {
        std::string out;
        for (const std::string& p : parts)
        {
            if (p.empty())
            {
                continue;
            }
            if (!out.empty())
            {
                out += ", ";
            }
            out += p;
        }
        return out;
    }

    // What the form calls this control: the text box next to it (to the left, or above), else its tooltip.
    std::string labelFor(LLView* v)
    {
        // A slider or spinner with a label of its own holds that label as a text box inside it (the other text box in it shows the value): that
        // is its name, not a text box that happens to sit above it in the form
        if (dynamic_cast<LLSliderCtrl*>(v) || dynamic_cast<LLSpinCtrl*>(v))
        {
            for (LLView* child : *v->getChildList())
            {
                LLTextBox* inner = dynamic_cast<LLTextBox*>(child);
                if (!inner)
                {
                    continue;
                }
                const std::string own = trimmed(inner->getText());
                char* parsed_end = nullptr;
                std::strtod(own.c_str(), &parsed_end);
                const bool is_number = !own.empty() && parsed_end && *parsed_end == '\0';
                if (!own.empty() && !is_number)
                {
                    return own;
                }
            }
        }
        if (LLView* parent = v->getParent())
        {
            const LLRect r = v->getRect();
            std::string best;
            S32 best_score = S32_MAX;
            for (LLView* sibling : *parent->getChildList())
            {
                LLTextBox* box = dynamic_cast<LLTextBox*>(sibling);
                if (!box || box == v || !box->getVisible())
                {
                    continue;
                }
                const std::string text = trimmed(box->getText());
                if (text.empty() || text.size() > 60)
                {
                    continue;
                }
                const LLRect b = box->getRect();
                const bool rows_overlap = b.mBottom < r.mTop && b.mTop > r.mBottom;
                const bool columns_overlap = b.mLeft < r.mRight && b.mRight > r.mLeft;
                S32 score = S32_MAX;
                if (rows_overlap && b.mRight <= r.mLeft + 4)
                {
                    score = r.mLeft - b.mRight;                 // to the left, on the same row
                }
                else if (columns_overlap && b.mBottom >= r.mTop - 4)
                {
                    score = (b.mBottom - r.mTop) + 500;         // above it
                }
                if (score < best_score)
                {
                    best_score = score;
                    best = text;
                }
            }
            if (!best.empty())
            {
                return best;
            }
        }
        return trimmed(v->getToolTip());
    }

    // The words of a list row: its text cells, the first as it is and the others with their column heading
    // ("Distance 171"). Icons are left out: their value is only the name of a picture.
    std::string rowText(LLScrollListCtrl* list, LLScrollListItem* item)
    {
        std::vector<std::string> cells;
        for (S32 i = 0; i < item->getNumColumns() && cells.size() < 4; ++i)
        {
            LLScrollListCell* cell = item->getColumn(i);
            if (!cell || dynamic_cast<LLScrollListIcon*>(cell))
            {
                continue;
            }
            std::string text = trimmed(cell->getValue().asString());
            if (text.empty())
            {
                continue;
            }
            if (!cells.empty())
            {
                LLScrollListColumn* column = list->getColumn(i);
                const std::string heading = column ? trimmed(column->mLabel.getString()) : std::string();
                if (!heading.empty())
                {
                    text = heading + " " + text;
                }
            }
            cells.push_back(text);
        }
        return join(cells);
    }

    std::string selectedRowText(LLScrollListCtrl* list)
    {
        LLScrollListItem* item = list->getFirstSelected();
        if (!item)
        {
            return "nothing selected";
        }
        std::string text = rowText(list, item);
        const S32 index = list->getItemIndex(item);
        if (index >= 0)
        {
            text += ", " + llformat("%d of %d", index + 1, list->getItemCount());
        }
        return text;
    }

    std::string folderItemText(LLFolderViewItem* item)
    {
        std::vector<std::string> parts;
        parts.push_back(trimmed(wstring_to_utf8str(item->getLabel())));
        // what kind of thing it is: the inventory says (notecard, texture, outfit folder ...), else a folder is a folder
        const bool is_folder = dynamic_cast<LLFolderViewFolder*>(item) != nullptr;
        if (RKSpeechDescribable* describable = dynamic_cast<RKSpeechDescribable*>(item->getViewModelItem()))
        {
            parts.push_back(describable->speechDescription());
        }
        else if (is_folder)
        {
            parts.push_back("folder");
        }
        if (is_folder)
        {
            parts.push_back(item->isOpen() ? "expanded" : "collapsed");
        }
        return join(parts);
    }

    // The text boxes of a list row, in order, for rows that cannot describe themselves
    void collectTexts(LLView* view, std::vector<std::string>& out, int depth = 0)
    {
        if (!view || depth > 4 || out.size() >= 4 || !view->getVisible())
        {
            return;
        }
        if (LLTextBox* box = dynamic_cast<LLTextBox*>(view))
        {
            const std::string text = trimmed(box->getText());
            if (!text.empty())
            {
                out.push_back(text);
            }
            return;
        }
        for (LLView* child : *view->getChildList())
        {
            collectTexts(child, out, depth + 1);
        }
    }

    std::string listItemText(LLView* item)
    {
        if (RKSpeechDescribable* describable = dynamic_cast<RKSpeechDescribable*>(item))
        {
            return describable->speechDescription();
        }
        std::vector<std::string> texts;
        collectTexts(item, texts);
        return join(texts);
    }

    // "3 of 20", counting the rows that are showing
    std::string listItemPosition(LLFlatListView* list, LLPanel* item)
    {
        std::vector<LLPanel*> items;
        list->getItems(items);
        S32 shown = 0;
        S32 index = 0;
        for (LLPanel* row : items)
        {
            if (!row->getVisible())
            {
                continue;
            }
            ++shown;
            if (row == item)
            {
                index = shown;
            }
        }
        return index > 0 ? llformat("%d of %d", index, shown) : std::string();
    }

    std::string radioGroupValue(LLView* group)
    {
        for (LLView* child : *group->getChildList())
        {
            if (LLCheckBoxCtrl* radio = dynamic_cast<LLCheckBoxCtrl*>(child))
            {
                if (radio->getValue().asBoolean())
                {
                    return trimmed(radio->getLabel());
                }
            }
        }
        return std::string();
    }

    // A part of a bigger control stands for the whole control: the text box of a combo box or spinner, the
    // slider of a slider control, and the button inside every check box and radio button
    LLView* wholeControl(LLView* v)
    {
        if (v && (dynamic_cast<LLLineEditor*>(v) || dynamic_cast<LLSlider*>(v) || dynamic_cast<LLButton*>(v)))
        {
            LLView* p = v->getParent();
            if (p && (dynamic_cast<LLComboBox*>(p) || dynamic_cast<LLSpinCtrl*>(p) || dynamic_cast<LLSearchEditor*>(p) ||
                      dynamic_cast<LLSliderCtrl*>(p) || dynamic_cast<LLCheckBoxCtrl*>(p)))
            {
                return p;
            }
        }
        return v;
    }

    // The words for one view: what it is called, what kind of control it is, what it holds.
    std::string describeView(LLView* v)
    {
        if (!v)
        {
            return std::string();
        }
        v = wholeControl(v);
        // a view that knows how to say what it is (an outfit in the gallery, a list row ...)
        if (RKSpeechDescribable* describable = dynamic_cast<RKSpeechDescribable*>(v))
        {
            return describable->speechDescription();
        }

        std::vector<std::string> parts;
        if (LLFloater* floater = dynamic_cast<LLFloater*>(v))
        {
            const std::string title = trimmed(floater->getTitle());
            if (title.empty())
            {
                return std::string();   // a window with no title has nothing to say
            }
            parts.push_back(title);
            parts.push_back("window");
        }
        else if (LLButton* button = dynamic_cast<LLButton*>(v))
        {
            std::string label = trimmed(button->getLabelUnselected());
            if (label.empty())
            {
                label = labelFor(button);
            }
            parts.push_back(label.empty() ? trimmed(button->getName()) : label);
            parts.push_back(dynamic_cast<LLTabContainer*>(v->getParent()) ? "tab" : "button");
        }
        else if (LLCheckBoxCtrl* check = dynamic_cast<LLCheckBoxCtrl*>(v))
        {
            const bool radio = dynamic_cast<LLRadioGroup*>(v->getParent()) != nullptr;
            const bool on = check->getValue().asBoolean();
            std::string label = trimmed(check->getLabel());
            parts.push_back(label.empty() ? labelFor(check) : label);
            parts.push_back(radio ? "radio button" : "check box");
            parts.push_back(radio ? (on ? "selected" : "not selected") : (on ? "checked" : "not checked"));
        }
        else if (dynamic_cast<LLRadioGroup*>(v))
        {
            parts.push_back(labelFor(v));
            parts.push_back("radio group");
            parts.push_back(radioGroupValue(v));
        }
        else if (LLComboBox* combo = dynamic_cast<LLComboBox*>(v))
        {
            parts.push_back(labelFor(combo));
            parts.push_back("combo box");
            parts.push_back(trimmed(combo->getSimple()));
        }
        else if (LLSearchEditor* search = dynamic_cast<LLSearchEditor*>(v))
        {
            std::string label = trimmed(search->getLabel());
            if (label.empty())
            {
                label = labelFor(search);
            }
            parts.push_back(label);
            parts.push_back("search edit");
            const std::string text = search->getValue().asString();
            parts.push_back(text.empty() ? "empty" : text);
        }
        else if (LLLineEditor* line = dynamic_cast<LLLineEditor*>(v))
        {
            std::string label = trimmed(line->getLabel());
            if (label.empty())
            {
                label = labelFor(line);
            }
            parts.push_back(label);
            if (line->getDrawAsterixes())
            {
                parts.push_back("password edit");     // what is typed is never spoken
            }
            else
            {
                parts.push_back("edit");
                const std::string text = line->getText();
                parts.push_back(text.empty() ? "empty" : text);
            }
        }
        else if (LLTextEditor* editor = dynamic_cast<LLTextEditor*>(v))
        {
            // read-only ones are how the profile and similar windows show their fields: the words are the point
            parts.push_back(labelFor(v));
            parts.push_back(editor->getReadOnly() ? "text" : "text area");
            std::string text = trimmed(editor->getText());
            if (text.empty())
            {
                parts.push_back("empty");
            }
            else
            {
                if (text.size() > 600)
                {
                    text = utf8str_truncate(text, 600) + ", and more";
                }
                parts.push_back(text);
            }
        }
        else if (LLSliderCtrl* slider = dynamic_cast<LLSliderCtrl*>(v))
        {
            parts.push_back(labelFor(slider));
            parts.push_back("slider");
            parts.push_back(numberText(slider->getValueF32()));
        }
        else if (LLSpinCtrl* spin = dynamic_cast<LLSpinCtrl*>(v))
        {
            parts.push_back(labelFor(spin));
            parts.push_back("spin box");
            parts.push_back(numberText(spin->getValueF32()));
        }
        else if (LLScrollListCtrl* list = dynamic_cast<LLScrollListCtrl*>(v))
        {
            parts.push_back(labelFor(list));
            parts.push_back(llformat("list, %d items", list->getItemCount()));
            parts.push_back(selectedRowText(list));
        }
        else if (LLAccordionCtrlTab* section = dynamic_cast<LLAccordionCtrlTab*>(v))
        {
            // a collapsible section; in the outfit list each outfit is one, with its name as the title
            parts.push_back(trimmed(section->getTitle()));
            parts.push_back("section");
            parts.push_back(section->isExpanded() ? "expanded" : "collapsed");
        }
        else if (LLFlatListView* flat = dynamic_cast<LLFlatListView*>(v))
        {
            std::vector<LLPanel*> selected;
            flat->getSelectedItems(selected);
            parts.push_back(labelFor(flat));
            parts.push_back(llformat("list, %d items", (S32)flat->size()));
            parts.push_back(selected.empty() ? std::string("nothing selected") : listItemText(selected.back()));
        }
        else if (LLFolderView* tree = dynamic_cast<LLFolderView*>(v))
        {
            parts.push_back(labelFor(tree));
            parts.push_back("tree");
            if (LLFolderViewItem* item = tree->getCurSelectedItem())
            {
                parts.push_back(folderItemText(item));
            }
        }
        else
        {
            return std::string();   // panels and the like say nothing
        }

        if (!v->getEnabled())
        {
            parts.push_back("unavailable");
        }
        return join(parts);
    }

    // The window a view is in, for saying its title when focus goes to another window.
    LLFloater* windowOf(LLView* v)
    {
        if (LLFloater* floater = dynamic_cast<LLFloater*>(v))
        {
            return floater;
        }
        return v->getParentByType<LLFloater>();
    }
}

namespace
{
    // When the last focus change was spoken: a click focuses a control and changes it a moment later
    std::chrono::steady_clock::time_point sLastFocusSpoken;
    // When a tab was last announced: focus then moves into the new tab and must not cut the announcement off
    std::chrono::steady_clock::time_point sLastTabSpoken;
    // Turns a Second Life link into the name or place it shows (set by the viewer, which knows the name cache)
    std::function<std::string(const std::string&)> sLinkResolver;
}

namespace RKSpeechUI
{
    void say(const std::string& text, bool interrupt, Kind kind)
    {
        if (text.empty())
        {
            return;
        }
        // "Only read for": with something named, only those kinds are read (Typing and Always are never held back)
        const U32 only_for = RKSpeech::instance().onlyFor();
        if (only_for != 0 && kind != Kind::Typing && kind != Kind::Always)
        {
            const U32 bit = (kind == Kind::Chat) ? RKSpeech::ONLY_CHAT : (kind == Kind::Notification) ? RKSpeech::ONLY_NOTIFICATIONS : (kind == Kind::World) ? RKSpeech::ONLY_WORLD
                : (kind == Kind::Selection) ? (RKSpeech::ONLY_CHAT | RKSpeech::ONLY_NOTIFICATIONS) : 0u;
            if (!(only_for & bit))
            {
                return;
            }
        }
        static std::string last_text;
        static std::chrono::steady_clock::time_point last_time;
        const auto now = std::chrono::steady_clock::now();
        if (text == last_text && now - last_time < std::chrono::milliseconds(250))
        {
            return;
        }
        last_text = text;
        last_time = now;
        RKSpeech::instance().speak(text, interrupt);
    }

    void focusChanged(LLView* view)
    {
        if (!view || !RKSpeech::instance().isActive())
        {
            return;
        }
        std::string text = describeView(view);
        if (text.empty())
        {
            return;
        }
        static LLHandle<LLView> last_window;
        if (LLFloater* window = windowOf(view))
        {
            if (last_window.get() != window)
            {
                last_window = window->getHandle();
                if (window != view)
                {
                    const std::string title = trimmed(window->getTitle());
                    if (!title.empty())
                    {
                        text = title + ", window. " + text;
                    }
                }
            }
        }
        else
        {
            last_window = LLHandle<LLView>();
        }
        const auto now = std::chrono::steady_clock::now();
        sLastFocusSpoken = now;
        const bool tab_just_said = now - sLastTabSpoken < std::chrono::milliseconds(1500);
        say(text, !tab_just_said);
    }

    void tabSelected(const std::string& text)
    {
        sLastTabSpoken = std::chrono::steady_clock::now();
        say(text, true);
    }

    void notification(const std::string& text, bool important)
    {
        if (important)
        {
            sLastTabSpoken = std::chrono::steady_clock::now();     // the button that takes focus must not cut it off
        }
        say(text, important, Kind::Notification);
    }

    void committed(LLUICtrl* ctrl)
    {
        if (!ctrl || !RKSpeech::instance().isActive() || !gFocusMgr.childHasKeyboardFocus(ctrl))
        {
            return;
        }
        std::string text;
        if (LLCheckBoxCtrl* check = dynamic_cast<LLCheckBoxCtrl*>(ctrl))
        {
            const bool radio = dynamic_cast<LLRadioGroup*>(ctrl->getParent()) != nullptr;
            const bool on = check->getValue().asBoolean();
            text = radio ? (on ? "selected" : "not selected") : (on ? "checked" : "not checked");
        }
        else if (dynamic_cast<LLRadioGroup*>(ctrl))
        {
            text = radioGroupValue(ctrl);
        }
        else if (LLComboBox* combo = dynamic_cast<LLComboBox*>(ctrl))
        {
            text = trimmed(combo->getSimple());
        }
        else if (LLSliderCtrl* slider = dynamic_cast<LLSliderCtrl*>(ctrl))
        {
            text = numberText(slider->getValueF32());
        }
        else if (LLSpinCtrl* spin = dynamic_cast<LLSpinCtrl*>(ctrl))
        {
            text = numberText(spin->getValueF32());
        }
        // A click focuses the control and then changes it: the focus message would be cut off by "selected" and
        // would also show the old state. Right after a focus message, say the whole control again with its new state.
        if (!text.empty() && std::chrono::steady_clock::now() - sLastFocusSpoken < std::chrono::milliseconds(1500))
        {
            const std::string whole = describeView(ctrl);
            if (!whole.empty())
            {
                text = whole;
            }
        }
        say(text, true);
    }

    void menuItemHighlighted(LLMenuItemGL* item)
    {
        if (!item || !RKSpeech::instance().isActive())
        {
            return;
        }
        if (dynamic_cast<LLMenuItemSeparatorGL*>(item))
        {
            return;
        }
        std::vector<std::string> parts;
        parts.push_back(trimmed(item->getLabel()));
        if (dynamic_cast<LLMenuItemBranchGL*>(item))
        {
            parts.push_back("menu");
        }
        else if (dynamic_cast<LLMenuItemCheckGL*>(item))
        {
            parts.push_back(item->getValue().asBoolean() ? "checked" : "not checked");
        }
        if (!item->getEnabled())
        {
            parts.push_back("unavailable");
        }
        say(join(parts), true);
    }

    void listSelected(LLScrollListCtrl* list)
    {
        if (!list || !RKSpeech::instance().isActive())
        {
            return;
        }
        // The drop-down list of a combo box is a child of the combo box and never has the keyboard focus itself (the combo box keeps it while the
        // arrow keys move through the list), so a list whose combo box has the focus counts as focused
        bool focused = gFocusMgr.childHasKeyboardFocus(list);
        if (!focused)
        {
            if (LLComboBox* combo = dynamic_cast<LLComboBox*>(list->getParent()))
            {
                focused = gFocusMgr.childHasKeyboardFocus(combo);
            }
        }
        if (!focused)
        {
            return;
        }
        // Some lists rebuild themselves every second and select the same row again: speak only when the selected row
        // is a different one (by its value, or by its first text when it has none), never for the same row twice.
        static LLHandle<LLView> sLastList;
        static std::string sLastRow;
        LLScrollListItem* item = list->getFirstSelected();
        std::string key;
        if (item)
        {
            key = item->getValue().asString();
            if (key.empty())
            {
                LLScrollListCell* first = item->getNumColumns() > 0 ? item->getColumn(0) : nullptr;
                key = first ? first->getValue().asString() : std::string();
            }
        }
        if (sLastList.get() == list && sLastRow == key && !key.empty())
        {
            return;
        }
        sLastList = list->getHandle();
        sLastRow = key;
        say(selectedRowText(list), true);
    }

    void setLinkResolver(std::function<std::string(const std::string& url)> resolver)
    {
        sLinkResolver = std::move(resolver);
    }

    std::string plainText(const std::string& text)
    {
        auto starts_with = [&text](size_t pos, const char* prefix) { return text.compare(pos, strlen(prefix), prefix) == 0; };
        auto is_space = [](char c) { return c == ' ' || c == '\t' || c == '\n' || c == '\r'; };
        std::string out;
        out.reserve(text.size());
        size_t i = 0;
        while (i < text.size())
        {
            // [secondlife:///app/... Name] is a link with a name: say the name
            if (text[i] == '[' && (starts_with(i + 1, "secondlife:/") || starts_with(i + 1, "http://") || starts_with(i + 1, "https://")))
            {
                const size_t close = text.find(']', i);
                const size_t space = text.find(' ', i);
                if (close != std::string::npos)
                {
                    if (space != std::string::npos && space < close)
                    {
                        out += text.substr(space + 1, close - space - 1);
                    }
                    else
                    {
                        out += "link";
                    }
                    i = close + 1;
                    continue;
                }
            }
            // a bare link or web address is a long string of nothing: say who or where it is when that is known, else "link"
            if (starts_with(i, "secondlife:/") || starts_with(i, "http://") || starts_with(i, "https://"))
            {
                const size_t begin = i;
                while (i < text.size() && !is_space(text[i]))
                {
                    ++i;
                }
                std::string url = text.substr(begin, i - begin);
                std::string tail;   // the full stop or comma after a link is not part of it
                while (!url.empty() && strchr(".,;:!?)", url.back()))
                {
                    tail.insert(tail.begin(), url.back());
                    url.pop_back();
                }
                std::string name;
                // places have two forms: secondlife:// and the web form of a map link (the teleport message uses it); other web addresses stay "link"
                const bool place_link = url.compare(0, 12, "secondlife:/") == 0
                    || url.compare(0, 26, "http://maps.secondlife.com") == 0 || url.compare(0, 27, "https://maps.secondlife.com") == 0
                    || url.compare(0, 16, "http://slurl.com") == 0 || url.compare(0, 17, "https://slurl.com") == 0;
                if (sLinkResolver && place_link)
                {
                    name = sLinkResolver(url);
                }
                out += name.empty() ? std::string("link") : name;
                out += tail;
                continue;
            }
            out.push_back(text[i]);
            ++i;
        }
        return out;
    }

    // The up and down arrow keys move the cursor of a multi-line text field to another line, which is known only once the key has been handled:
    // keyPressed marks the field, and the next selectionTick (a frame later) says the line the cursor is on
    static LLHandle<LLView> sLinePending;

    void selectionTick()
    {
        static LLHandle<LLView> sWatched;
        static S32 sStart = 0;
        static S32 sEnd = 0;
        static std::chrono::steady_clock::time_point sChanged;
        static bool sSpoken = false;

        if (LLView* pending = sLinePending.get())
        {
            sLinePending = LLHandle<LLView>();
            LLTextEditor* editor = dynamic_cast<LLTextEditor*>(pending);
            if (editor && gFocusMgr.getKeyboardFocus() == static_cast<LLFocusableElement*>(editor) && RKSpeech::instance().echoTyping())
            {
                const LLWString text = editor->getWText();
                const size_t cursor = std::min((size_t)std::max(editor->getCursorPos(), 0), text.size());
                size_t begin = cursor == 0 ? std::string::npos : text.rfind(L'\n', cursor - 1);
                begin = (begin == std::string::npos) ? 0 : begin + 1;
                size_t end = text.find(L'\n', cursor);
                end = (end == std::string::npos) ? text.size() : end;
                std::string line = wstring_to_utf8str(text.substr(begin, end > begin ? end - begin : 0));
                LLStringUtil::trim(line);
                if (line.size() > 300)
                {
                    line = utf8str_truncate(line, 300) + ", and more";
                }
                say(line.empty() ? "blank line" : line, true, Kind::Typing);
            }
        }

        LLView* view = dynamic_cast<LLView*>(gFocusMgr.getKeyboardFocus());
        S32 start = 0, end = 0;
        bool selected = false;
        if (LLLineEditor* line = dynamic_cast<LLLineEditor*>(view))
        {
            selected = !line->getDrawAsterixes() && line->getSelectionRange(start, end);    // a password is never read
        }
        else if (LLTextBase* text = dynamic_cast<LLTextBase*>(view))
        {
            selected = text->getSelectionRange(start, end);
        }

        const auto now = std::chrono::steady_clock::now();
        if (!selected)
        {
            sWatched = LLHandle<LLView>();
            sSpoken = false;
            return;
        }
        if (view != sWatched.get() || start != sStart || end != sEnd)
        {
            sWatched = view->getHandle();
            sStart = start;
            sEnd = end;
            sChanged = now;
            sSpoken = false;
            return;
        }
        if (sSpoken || now - sChanged < std::chrono::milliseconds(500))
        {
            return;
        }
        sSpoken = true;
        // A field that selects its own text when it gets focus has just been read in full by the focus message
        if (sChanged >= sLastFocusSpoken && sChanged - sLastFocusSpoken < std::chrono::milliseconds(1000))
        {
            return;
        }
        LLWString selection;
        if (LLLineEditor* line = dynamic_cast<LLLineEditor*>(view))
        {
            selection = line->getSelectedWText();
        }
        else if (LLTextBase* text = dynamic_cast<LLTextBase*>(view))
        {
            selection = text->getSelectedWText();
        }
        std::string words = trimmed(plainText(wstring_to_utf8str(selection)));
        if (words.empty())
        {
            return;
        }
        if (words.size() > 600)
        {
            words = utf8str_truncate(words, 600) + ", and more";
        }
        say("selected, " + words, true, Kind::Selection);
    }

    namespace
    {
        // The focused field, when it is one that is typed into and is not a password field
        bool typingField(LLView*& view)
        {
            view = dynamic_cast<LLView*>(gFocusMgr.getKeyboardFocus());
            if (LLLineEditor* line = dynamic_cast<LLLineEditor*>(view))
            {
                return !line->getDrawAsterixes();
            }
            if (LLTextEditor* editor = dynamic_cast<LLTextEditor*>(view))
            {
                return !editor->getReadOnly();
            }
            return false;
        }

        // How a character is said: letters and digits as they are, the rest by name
        std::string characterName(llwchar c)
        {
            switch (c)
            {
            case ' ': return "space";
            case '.': return "dot";
            case ',': return "comma";
            case '?': return "question mark";
            case '!': return "exclamation mark";
            case ':': return "colon";
            case ';': return "semicolon";
            case '\'': return "apostrophe";
            case '"': return "quote";
            case '-': return "dash";
            case '_': return "underscore";
            case '(': return "open parenthesis";
            case ')': return "close parenthesis";
            case '/': return "slash";
            case '\\': return "backslash";
            case '@': return "at";
            case '#': return "hash";
            case '*': return "star";
            case '+': return "plus";
            case '=': return "equals";
            case '<': return "less than";
            case '>': return "greater than";
            case '&': return "and";
            case '%': return "percent";
            case '$': return "dollar";
            case '~': return "tilde";
            case '\t': return "tab";
            default: return wstring_to_utf8str(LLWString(1, c));
            }
        }

        std::string sWord;      // the letters of the word being typed
        LLHandle<LLView> sWordField;

        void startWordIn(LLView* view)
        {
            if (sWordField.get() != view)
            {
                sWord.clear();
                sWordField = view ? view->getHandle() : LLHandle<LLView>();
            }
        }

        // the text and cursor of the focused field
        bool fieldText(LLView* view, LLWString& text, S32& cursor, bool& has_selection)
        {
            if (LLLineEditor* line = dynamic_cast<LLLineEditor*>(view))
            {
                text = line->getWText();
                cursor = line->getCursor();
                has_selection = line->hasSelection();
                return true;
            }
            if (LLTextEditor* editor = dynamic_cast<LLTextEditor*>(view))
            {
                text = editor->getWText();
                cursor = editor->getCursorPos();
                S32 a, b;
                has_selection = static_cast<LLTextBase*>(editor)->getSelectionRange(a, b);  // LLTextEditor has a different one of the same name
                return true;
            }
            return false;
        }
    }

    void typedChar(unsigned int character)
    {
        RKSpeech& speech = RKSpeech::instance();
        LLView* view = nullptr;
        if (!speech.echoTyping() || character < 0x20 || character == 0x7f || !typingField(view))
        {
            return;
        }
        startWordIn(view);
        const llwchar c = (llwchar)character;
        const bool letter_or_digit = LLStringOps::isAlnum(c) || c == '\'';
        if (letter_or_digit)
        {
            sWord += wstring_to_utf8str(LLWString(1, c));
            say(characterName(c), true, Kind::Typing);
            return;
        }
        // a space or a mark ends the word: the character, then the word
        say(characterName(c), true, Kind::Typing);
        if (!sWord.empty())
        {
            say(sWord, false, Kind::Typing);
            sWord.clear();
        }
    }

    void keyPressed(int key, unsigned int mask)
    {
        RKSpeech& speech = RKSpeech::instance();
        LLView* view = nullptr;
        if (!speech.echoTyping() || !typingField(view))
        {
            return;
        }
        if (key == KEY_RETURN || key == KEY_ESCAPE)
        {
            sWord.clear();
            return;
        }
        if (mask == MASK_NONE && (key == KEY_UP || key == KEY_DOWN) && dynamic_cast<LLTextEditor*>(view))
        {
            sWord.clear();
            sLinePending = view->getHandle();       // the line the cursor moves to is said by the next selectionTick
            return;
        }
        if (mask != MASK_NONE || (key != KEY_BACKSPACE && key != KEY_DELETE && key != KEY_LEFT && key != KEY_RIGHT))
        {
            return;
        }
        LLWString text;
        S32 cursor = 0;
        bool has_selection = false;
        if (!fieldText(view, text, cursor, has_selection) || has_selection)
        {
            return;
        }
        const S32 length = (S32)text.length();
        S32 index = -1;
        if (key == KEY_BACKSPACE || key == KEY_LEFT)
        {
            index = cursor - 1;
        }
        else
        {
            index = cursor;     // Delete removes, Right passes, the character at the cursor
        }
        if (index < 0 || index >= length)
        {
            return;
        }
        if (key == KEY_BACKSPACE)
        {
            startWordIn(view);
            if (!sWord.empty())
            {
                sWord.erase(sWord.size() - 1);      // ASCII letters; the word is only read back when it ends
            }
        }
        else
        {
            sWord.clear();      // moving about starts a new word
        }
        say(characterName(text[index]), true, Kind::Typing);
    }

    void flatListSelected(LLFlatListView* list, LLPanel* item)
    {
        if (!list || !item || !RKSpeech::instance().isActive() || !gFocusMgr.childHasKeyboardFocus(list))
        {
            return;
        }
        // the same row selected again by a refresh is not news
        static LLHandle<LLView> sLastRow;
        if (sLastRow.get() == item)
        {
            return;
        }
        sLastRow = item->getHandle();
        std::vector<std::string> parts;
        parts.push_back(listItemText(item));
        parts.push_back(listItemPosition(list, item));
        say(join(parts), true);
    }

    void hoverTick(const std::vector<LLView*>& under_mouse)
    {
        static LLHandle<LLView> sCandidate;
        static std::chrono::steady_clock::time_point sSince;
        static bool sSpoken = false;

        // An open drop-down (a combo box with its choices showing) covers the controls below it: the mouse is over one of its choices, never over
        // the control hidden under it. The open list has the keyboard focus; its highlighted row follows the mouse. Said after the mouse has
        // moved and rested on a row (the keys move the highlight too, and say their own row).
        if (LLScrollListCtrl* open_list = dynamic_cast<LLScrollListCtrl*>(gFocusMgr.getKeyboardFocus()))
        {
            if (open_list->getVisible() && dynamic_cast<LLComboBox*>(open_list->getParent()))
            {
                static LLHandle<LLView> sOpenList;
                static S32 sMouseX0 = 0;
                static S32 sMouseY0 = 0;
                static S32 sRow = -2;
                static std::chrono::steady_clock::time_point sRowSince;
                static bool sRowSpoken = true;
                S32 mouse_x = 0;
                S32 mouse_y = 0;
                LLUI::getInstance()->getMousePositionScreen(&mouse_x, &mouse_y);
                const auto row_now = std::chrono::steady_clock::now();
                if (sOpenList.get() != open_list)
                {
                    sOpenList = open_list->getHandle();
                    sMouseX0 = mouse_x;
                    sMouseY0 = mouse_y;
                    sRow = -2;
                    sRowSpoken = true;
                }
                const bool moved = mouse_x != sMouseX0 || mouse_y != sMouseY0;
                const S32 row = moved ? open_list->getHighlightedItemInx() : -1;
                if (row != sRow)
                {
                    sRow = row;
                    sRowSince = row_now;
                    sRowSpoken = row < 0;
                }
                else if (!sRowSpoken && row_now - sRowSince > std::chrono::milliseconds(500))
                {
                    sRowSpoken = true;
                    if (LLScrollListItem* item = open_list->getItemByIndex(row))
                    {
                        say(rowText(open_list, item) + ", " + llformat("%d of %d", row + 1, open_list->getItemCount()), true);
                    }
                }
                return;
            }
        }

        // the deepest control or list row under the mouse; failing that, a plain text label (such as the explanation at the top of a tab)
        LLView* best = nullptr;
        int best_depth = -1;
        LLTextBox* best_text = nullptr;
        for (LLView* v : under_mouse)
        {
            const bool row = dynamic_cast<RKSpeechDescribable*>(v) != nullptr;
            if (!row && !dynamic_cast<LLButton*>(v) && !dynamic_cast<LLCheckBoxCtrl*>(v) && !dynamic_cast<LLRadioGroup*>(v) &&
                !dynamic_cast<LLComboBox*>(v) && !dynamic_cast<LLSearchEditor*>(v) && !dynamic_cast<LLLineEditor*>(v) &&
                !dynamic_cast<LLSliderCtrl*>(v) && !dynamic_cast<LLSpinCtrl*>(v) && !dynamic_cast<LLAccordionCtrlTab*>(v))
            {
                // a text label counts only when it is not a part of a control, a row or a list (those say their own text), and only
                // when no control is found
                LLTextBox* label = dynamic_cast<LLTextBox*>(v);
                if (label && label->getVisible() && !trimmed(label->getText()).empty())
                {
                    bool part = false;
                    for (LLView* p = label->getParent(); p && !part; p = p->getParent())
                    {
                        part = dynamic_cast<RKSpeechDescribable*>(p) || dynamic_cast<LLButton*>(p) || dynamic_cast<LLCheckBoxCtrl*>(p) ||
                            dynamic_cast<LLRadioGroup*>(p) || dynamic_cast<LLComboBox*>(p) || dynamic_cast<LLSearchEditor*>(p) ||
                            dynamic_cast<LLLineEditor*>(p) || dynamic_cast<LLSliderCtrl*>(p) || dynamic_cast<LLSpinCtrl*>(p) ||
                            dynamic_cast<LLScrollListCtrl*>(p) || dynamic_cast<LLFlatListView*>(p) || dynamic_cast<LLFolderView*>(p);
                        // (not a tab container or an accordion tab: their pages hold all the labels of a floater, and the tab buttons are buttons already)
                    }
                    if (!part)
                    {
                        best_text = label;
                    }
                }
                continue;
            }
            LLView* whole = wholeControl(v);
            int depth = 0;
            for (LLView* p = whole; p; p = p->getParent())
            {
                ++depth;
            }
            if (depth > best_depth)
            {
                best = whole;
                best_depth = depth;
            }
        }

        if (!best && best_text)
        {
            best = best_text;
        }

        const auto now = std::chrono::steady_clock::now();
        if (best != sCandidate.get())
        {
            sCandidate = best ? best->getHandle() : LLHandle<LLView>();
            sSince = now;
            sSpoken = false;
            return;
        }
        if (best && !sSpoken && now - sSince > std::chrono::milliseconds(600))
        {
            sSpoken = true;
            std::string text;
            if (dynamic_cast<RKSpeechDescribable*>(best))
            {
                text = listItemText(best);
            }
            else if (LLTextBox* label = dynamic_cast<LLTextBox*>(best))
            {
                text = trimmed(label->getText());
                if (text.size() > 800)
                {
                    text = utf8str_truncate(text, 800) + ", and more";
                }
            }
            else
            {
                text = describeView(best);
            }
            say(text, true);
        }
    }

    namespace
    {
        // Keyboard focus is in the tree, or on the panel that holds it (an inventory panel takes the focus for its tree)
        bool focusInOrAround(LLView* view)
        {
            LLView* focus = dynamic_cast<LLView*>(gFocusMgr.getKeyboardFocus());
            if (!focus)
            {
                return false;
            }
            if (focus == view || focus->hasAncestor(view))
            {
                return true;
            }
            LLView* parent = view->getParent();
            for (int level = 0; parent && level < 2; ++level, parent = parent->getParent())
            {
                if (parent == focus)
                {
                    return true;
                }
            }
            return false;
        }
    }

    void folderSelected(LLFolderView* root, LLFolderViewItem* item)
    {
        if (!root || !item || !RKSpeech::instance().isActive() || !focusInOrAround(root))
        {
            return;
        }
        static LLHandle<LLView> sLastItem;     // the same item selected again by a refresh is not news
        if (sLastItem.get() == item)
        {
            return;
        }
        sLastItem = item->getHandle();
        say(folderItemText(item), true);
    }

    void folderOpened(LLFolderViewFolder* folder)
    {
        if (!folder || !RKSpeech::instance().isActive())
        {
            return;
        }
        LLFolderView* root = folder->getRoot();
        if (!root || !focusInOrAround(root))
        {
            return;
        }
        say(folder->isOpen() ? "expanded" : "collapsed", true);
    }
}
