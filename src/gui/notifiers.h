/***************************************************************************
 *   Copyright (C) 2026 PCSX-Redux authors                                 *
 *                                                                         *
 *   This program is free software; you can redistribute it and/or modify  *
 *   it under the terms of the GNU General Public License as published by  *
 *   the Free Software Foundation; either version 2 of the License, or     *
 *   (at your option) any later version.                                   *
 *                                                                         *
 *   This program is distributed in the hope that it will be useful,       *
 *   but WITHOUT ANY WARRANTY; without even the implied warranty of        *
 *   MERCHANTABILITY or FITNESS FOR A PARTICULAR PURPOSE.  See the         *
 *   GNU General Public License for more details.                          *
 *                                                                         *
 *   You should have received a copy of the GNU General Public License     *
 *   along with this program; if not, write to the                         *
 *   Free Software Foundation, Inc.,                                       *
 *   51 Franklin Street, Fifth Floor, Boston, MA 02110-1301 USA.           *
 ***************************************************************************/

#pragma once

#include <deque>
#include <functional>
#include <string>

#include "core/system.h"
#include "imgui.h"

namespace PCSX {

// A modal popup holding one message, which the user has to dismiss.
class Notifier {
  public:
    Notifier(std::function<const char *()> title) : m_title(title) {}
    void notify(const std::string &message) {
        m_message = message;
        m_toOpen = true;
    }
    bool draw() {
        if (m_toOpen) {
            ImGui::OpenPopup(m_title());
            m_toOpen = false;
        }
        bool done = false;
        if (ImGui::BeginPopupModal(m_title(), nullptr, ImGuiWindowFlags_AlwaysAutoResize)) {
            ImGui::TextUnformatted(m_message.c_str());
            if (ImGui::Button(_("Ok"), ImVec2(120, 0))) {
                ImGui::CloseCurrentPopup();
                done = true;
            }
            ImGui::EndPopup();
        }
        return done;
    }

  private:
    const std::function<const char *()> m_title;
    bool m_toOpen = false;
    std::string m_message;
};

// Short-lived messages drawn at the bottom of the main viewport, which fade out on their own and never
// take focus. Use them for anything the user doesn't have to act on, failures included: a state that
// couldn't be saved is an Error notice. The kind only picks the colour of the bar on the left. If the
// user has to do something about it, use a Notifier instead.
enum class NoticeKind { Info, Warning, Error };
class PassiveNotifier {
  public:
    void notify(const std::string &message, NoticeKind kind) { m_pending.push_back({message, kind, 0.0}); }
    void draw();

  private:
    struct Notice {
        std::string message;
        NoticeKind kind;
        double shownAt;
    };
    std::deque<Notice> m_pending;
    std::deque<Notice> m_shown;
};

}  // namespace PCSX
