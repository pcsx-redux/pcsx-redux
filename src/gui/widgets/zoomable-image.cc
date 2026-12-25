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

#include <algorithm>
#include <cmath>

#include "imgui.h"
#include "imgui_internal.h"

void PCSX::Widgets::ZoomableImage::zoom(float factor, ImVec2 centerUV) {
    // Between a sixteenth and 256 times the size of the default view. Without limits
    // the size can get to 0 or infinity, and then no zoom step leads back.
    static constexpr float c_smallest = 1.0f / 16.0f;
    static constexpr float c_largest = 256.0f;
    ImVec2 dimensions = m_cornerBR - m_cornerTL;
    const float current = dimensions.x / (defaultViewSize().x * m_DPI);
    if (!std::isfinite(centerUV.x) || !std::isfinite(centerUV.y) || !(current > 0.0f) || !std::isfinite(current)) {
        ZoomableImage::resetView();
        return;
    }
    // The view can be past a limit already, after focusOn(). Then it only zooms back.
    factor = std::clamp(factor, std::min(c_smallest / current, 1.0f), std::max(c_largest / current, 1.0f));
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

bool PCSX::Widgets::ZoomableImage::drawImage(const char *id, ImTextureID texture, ImVec2 texTL, ImVec2 texBR) {
    ImGui::PushStyleVar(ImGuiStyleVar_WindowPadding, ImVec2(0.0f, 0.0f));
    ImGui::ImageButton(id, texture, m_resolution, texTL, texBR);
    ImGui::PopStyleVar();
    m_hovered = ImGui::IsItemHovered(ImGuiHoveredFlags_None);

    const auto &io = ImGui::GetIO();
    const bool wasDragging = m_dragging;
    m_dragging = ImGui::IsItemActive() && ImGui::IsMouseDragging(ImGuiMouseButton_Left);
    if (m_dragging) {
        ImGui::SetMouseCursor(ImGuiMouseCursor_ResizeAll);
        // A drag starts after a few pixels: the first step catches up with them.
        moveTo(m_cornerTL + (wasDragging ? io.MouseDelta : ImGui::GetMouseDragDelta(ImGuiMouseButton_Left)));
    }
    return m_hovered && ImGui::IsItemDeactivated() && ImGui::IsMouseReleased(ImGuiMouseButton_Left) &&
           io.MouseDragMaxDistanceSqr[ImGuiMouseButton_Left] < io.MouseDragThreshold * io.MouseDragThreshold;
}

void PCSX::Widgets::ZoomableImage::handlePanZoom(const ImGuiIO &io, ImVec2 dimensions) {
    if (io.MouseWheel != 0.0f) {
        static const float increment = 1.2f;
        // Exponential in the wheel delta, so fractional deltas from high-resolution
        // wheels and touchpads (SDL3 on Wayland, axis_value120) zoom proportionally.
        const float step = std::pow(increment, io.MouseWheel);
        zoom(step, m_mouseUV);
    } else if (!m_dragging && (io.MouseDown[2] || (io.MouseDown[0] && io.MouseDown[1]))) {
        m_cornerTL.x += io.MouseDelta.x;
        m_cornerTL.y += io.MouseDelta.y;
        m_cornerBR = m_cornerTL + dimensions;
    }
}
