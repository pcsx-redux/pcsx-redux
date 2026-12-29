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

#include "gui/notifiers.h"

#include <algorithm>
#include <utility>

void PCSX::PassiveNotifier::draw() {
    constexpr double c_duration = 3.0;
    constexpr double c_fadeTime = 0.5;
    constexpr size_t c_maxShown = 4;

    const double now = ImGui::GetTime();
    while (!m_shown.empty() && (now - m_shown.front().shownAt) >= c_duration) m_shown.pop_front();
    while (!m_pending.empty() && (m_shown.size() < c_maxShown)) {
        m_shown.push_back(std::move(m_pending.front()));
        m_shown.back().shownAt = now;
        m_pending.pop_front();
    }
    if (m_shown.empty()) return;

    // The foreground draw list sits above every window, including the full window render, and isn't a window
    // itself, so it can't grab focus or inputs.
    const ImGuiViewport* viewport = ImGui::GetMainViewport();
    ImDrawList* drawList = ImGui::GetForegroundDrawList(const_cast<ImGuiViewport*>(viewport));
    const ImGuiStyle& style = ImGui::GetStyle();
    ImFont* font = ImGui::GetFont();
    const float fontSize = ImGui::GetFontSize();
    const float wrapWidth = viewport->WorkSize.x * 0.8f;
    const ImVec2 padding = style.WindowPadding;
    const ImVec4 bgColor = style.Colors[ImGuiCol_PopupBg];
    const ImVec4 textColor = style.Colors[ImGuiCol_Text];
    // Indexed by NoticeKind: Info, Warning, Error.
    static const ImVec4 c_barColors[] = {
        ImVec4(0.26f, 0.59f, 0.98f, 1.0f),
        ImVec4(0.95f, 0.70f, 0.15f, 1.0f),
        ImVec4(0.90f, 0.25f, 0.25f, 1.0f),
    };
    const float barWidth = std::max(4.0f, fontSize * 0.25f);

    // Newest at the bottom, older ones stacked above it.
    float bottom = viewport->WorkPos.y + viewport->WorkSize.y - padding.y * 2.0f;
    for (auto it = m_shown.rbegin(); it != m_shown.rend(); it++) {
        const double remaining = c_duration - (now - it->shownAt);
        const float alpha = remaining < c_fadeTime ? float(remaining / c_fadeTime) : 1.0f;
        const char* text = it->message.c_str();
        const ImVec2 textSize = font->CalcTextSizeA(fontSize, FLT_MAX, wrapWidth, text);
        const ImVec2 boxSize = ImVec2(barWidth + textSize.x + padding.x * 2.0f, textSize.y + padding.y * 2.0f);
        const ImVec2 boxMin =
            ImVec2(viewport->WorkPos.x + (viewport->WorkSize.x - boxSize.x) / 2.0f, bottom - boxSize.y);
        const ImVec2 boxMax = ImVec2(boxMin.x + boxSize.x, bottom);
        drawList->AddRectFilled(
            boxMin, boxMax, ImGui::ColorConvertFloat4ToU32(ImVec4(bgColor.x, bgColor.y, bgColor.z, bgColor.w * alpha)),
            style.WindowRounding);
        const ImVec4 barColor = c_barColors[static_cast<size_t>(it->kind)];
        drawList->AddRectFilled(boxMin, ImVec2(boxMin.x + barWidth, boxMax.y),
                                ImGui::ColorConvertFloat4ToU32(ImVec4(barColor.x, barColor.y, barColor.z, alpha)),
                                style.WindowRounding, ImDrawFlags_RoundCornersLeft);
        drawList->AddText(
            font, fontSize, ImVec2(boxMin.x + barWidth + padding.x, boxMin.y + padding.y),
            ImGui::ColorConvertFloat4ToU32(ImVec4(textColor.x, textColor.y, textColor.z, textColor.w * alpha)), text,
            nullptr, wrapWidth);
        bottom = boxMin.y - style.ItemSpacing.y;
    }
}
