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

#define IMGUI_DEFINE_MATH_OPERATORS
#include "gui/widgets/zoomable-image.h"

#include <cmath>

#include "core/system.h"
#include "imgui.h"
#include "imgui_internal.h"

void PCSX::Widgets::ZoomableImage::zoom(float factor, ImVec2 centerUV) {
    ImVec2 dimensions = m_cornerBR - m_cornerTL;
    ImVec2 newDimensions = dimensions * factor;
    ImVec2 dimensionsDiff = newDimensions - dimensions;
    m_cornerTL -= dimensionsDiff * centerUV;
    m_cornerBR = m_cornerTL + newDimensions;
}

void PCSX::Widgets::ZoomableImage::resetView() {
    m_cornerTL = {0.0f, 0.0f};
    m_cornerBR = defaultViewSize() * m_DPI;
}

void PCSX::Widgets::ZoomableImage::moveTo(ImVec2 pos) {
    ImVec2 dimensions = m_cornerBR - m_cornerTL;
    m_cornerTL = pos;
    m_cornerBR = m_cornerTL + dimensions;
}

void PCSX::Widgets::ZoomableImage::handlePanZoom(const ImGuiIO &io, ImVec2 dimensions) {
    if (io.MouseWheel != 0.0f) {
        static const float increment = 1.2f;
        // Exponential in the wheel delta, so fractional deltas from high-resolution
        // wheels and touchpads (SDL3 on Wayland, axis_value120) zoom proportionally.
        const float step = std::pow(increment, io.MouseWheel);
        zoom(step, m_mouseUV);
    } else if (io.MouseDown[2] || (io.MouseDown[0] && io.MouseDown[1])) {
        m_cornerTL.x += io.MouseDelta.x;
        m_cornerTL.y += io.MouseDelta.y;
        m_cornerBR = m_cornerTL + dimensions;
    }
}

ImVec2 PCSX::Widgets::ZoomableImage::imageAreaSize() const {
    const ImGuiStyle &style = ImGui::GetStyle();
    // The image is an ImageButton, which adds FramePadding around it.
    ImVec2 reserved = style.FramePadding * 2.0f;
    reserved.x += style.ScrollbarSize;
    reserved.y += style.ScrollbarSize + style.ItemSpacing.y + ImGui::GetFrameHeight();
    return ImMax(ImGui::GetContentRegionAvail() - reserved, ImVec2(1.0f, 1.0f));
}

void PCSX::Widgets::ZoomableImage::drawViewControls() {
    static constexpr float c_zoomStep = 1.2f;
    const ImGuiStyle &style = ImGui::GetStyle();
    const ImVec2 itemMin = ImGui::GetItemRectMin();
    const ImVec2 itemMax = ImGui::GetItemRectMax();
    const float scrollbarSize = style.ScrollbarSize;
    const ImVec2 dimensions = m_cornerBR - m_cornerTL;

    // The scrolled content is the image itself and the visible span is m_resolution.
    // A view panned past an edge pins the grab to that end until the grab is moved.
    auto scrollbar = [&](const char *label, ImGuiAxis axis, const ImRect &bb) {
        const ImS64 visible = ImMax(ImS64(m_resolution[axis]), ImS64(1));
        const ImS64 contents = ImMax(ImS64(dimensions[axis]), visible);
        ImS64 scroll = ImClamp(ImS64(-m_cornerTL[axis]), ImS64(0), contents - visible);
        const ImS64 before = scroll;
        ImGui::ScrollbarEx(bb, ImGui::GetID(label), axis, &scroll, visible, contents);
        if (scroll != before) {
            m_cornerTL[axis] = -float(scroll);
            m_cornerBR[axis] = m_cornerTL[axis] + dimensions[axis];
        }
    };
    scrollbar("##vscroll", ImGuiAxis_Y, ImRect(itemMax.x, itemMin.y, itemMax.x + scrollbarSize, itemMax.y));
    scrollbar("##hscroll", ImGuiAxis_X, ImRect(itemMin.x, itemMax.y, itemMax.x, itemMax.y + scrollbarSize));

    ImGui::SetCursorScreenPos(ImVec2(itemMin.x, itemMax.y + scrollbarSize + style.ItemSpacing.y));
    // Buttons zoom around the centre of the view; the readout is relative to Reset view.
    const ImVec2 centerUV = (m_resolution * 0.5f - m_cornerTL) / dimensions;
    if (ImGui::Button("-")) zoom(1.0f / c_zoomStep, centerUV);
    if (ImGui::IsItemHovered()) ImGui::SetTooltip("%s", _("Zoom out"));
    ImGui::SameLine();
    if (ImGui::Button("+")) zoom(c_zoomStep, centerUV);
    if (ImGui::IsItemHovered()) ImGui::SetTooltip("%s", _("Zoom in"));
    ImGui::SameLine();
    ImGui::AlignTextToFramePadding();
    ImGui::Text("%.0f%%", 100.0f * dimensions.x / (defaultViewSize().x * m_DPI));
    ImGui::SameLine();
    if (ImGui::Button(_("Reset view"))) resetView();
}
