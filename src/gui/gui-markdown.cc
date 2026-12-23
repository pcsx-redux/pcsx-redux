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

#include "gui/gui.h"
#include "imgui.h"

unsigned PCSX::GUI::MarkDown::m_id = 0;

PCSX::GUI::MarkDown::MarkDown(GUI* gui) : m_gui(gui) {}

PCSX::GUI::MarkDown::MarkDown(GUI* gui, std::map<std::string_view, std::function<void()>>&& customURLs)
    : m_customURLs(std::move(customURLs)), m_gui(gui) {}

int PCSX::GUI::MarkDown::print(const std::string_view text) {
    const char* ptr = text.data();
    const char* end = ptr + text.size();
    return imgui_md::print(ptr, end);
}

void PCSX::GUI::MarkDown::open_url() const {
    if (m_href.starts_with("http")) {
        openUrl(m_href);
        return;
    }
    auto i = m_customURLs.find(m_href);
    if (i != m_customURLs.end()) i->second();
}

bool PCSX::GUI::MarkDown::get_image(image_info& nfo) const { return false; }

void PCSX::GUI::MarkDown::BLOCK_CODE(const MD_BLOCK_CODE_DETAIL* d, bool e) {
    imgui_md::BLOCK_CODE(d, e);
    if (e) {
        ImGui::PushStyleVar(ImGuiStyleVar_ChildBorderSize, 5.0f);
        auto color = ImGui::GetStyleColorVec4(ImGuiCol_CheckMark);
        ImGui::PushStyleColor(ImGuiCol_Text, color);
        ImGui::PushID(m_id++);
        ImGui::BeginChild("pre", ImVec2(-FLT_MIN, 0.0f), ImGuiChildFlags_Borders | ImGuiChildFlags_AutoResizeY);
        m_gui->useMonoFont();
    } else {
        ImGui::PopFont();
        ImGui::EndChild();
        ImGui::PopID();
        ImGui::PopStyleColor();
        ImGui::PopStyleVar();
    }
}

void PCSX::GUI::MarkDown::SPAN_CODE(bool e) {
    imgui_md::SPAN_CODE(e);
    if (e) {
        auto color = ImGui::GetStyleColorVec4(ImGuiCol_CheckMark);
        ImGui::PushStyleColor(ImGuiCol_Text, color);
        m_gui->useMonoFont();
    } else {
        ImGui::PopFont();
        ImGui::PopStyleColor();
    }
}
