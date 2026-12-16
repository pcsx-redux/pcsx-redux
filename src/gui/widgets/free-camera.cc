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

#include "gui/widgets/free-camera.h"

#include "core/gte.h"
#include "core/psxemulator.h"
#include "core/system.h"
#include "imgui.h"

void PCSX::Widgets::FreeCamera::draw() {
    if (!ImGui::Begin(_("Free Camera"), &m_show)) {
        ImGui::End();
        return;
    }
    auto& cam = g_emulator->m_gte->m_freeCamera;
    ImGui::TextWrapped("%s",
                       _("Applies an extra camera transform to every RTPS and RTPT. The game still culls and sorts "
                         "from its own camera, so large moves can make objects pop or draw out of order."));
    ImGui::Checkbox(_("Enabled"), &cam.enabled);
    ImGui::SameLine();
    if (ImGui::Button(_("Reset"))) {
        bool enabled = cam.enabled;
        bool clearFrame = cam.clearFrame;
        cam = {};
        cam.enabled = enabled;
        cam.clearFrame = clearFrame;
    }
    ImGui::SliderAngle(_("Yaw"), &cam.yaw, -180.0f, 180.0f);
    ImGui::SliderAngle(_("Pitch"), &cam.pitch, -90.0f, 90.0f);
    ImGui::SliderAngle(_("Roll"), &cam.roll, -180.0f, 180.0f);
    ImGui::DragFloat(_("Offset X"), &cam.x, 1.0f);
    ImGui::DragFloat(_("Offset Y"), &cam.y, 1.0f);
    ImGui::DragFloat(_("Offset Z"), &cam.z, 1.0f);
    ImGui::DragFloat(_("Orbit depth"), &cam.pivot, 1.0f);
    ImGui::Checkbox(_("Clear the frame before drawing"), &cam.clearFrame);
    ImGui::ColorEdit3(_("Clear color"), cam.clearColor);
    ImGui::End();
}
