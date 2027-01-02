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

#include "gui/widgets/savestate_thumbnail.h"

#include "core/sstate-api.h"
#include "support/file.h"

void PCSX::Widgets::SaveStateThumbnail::tooltip(const std::filesystem::path& path) {
    if (!ImGui::IsItemHovered()) return;
    std::error_code ec;
    auto time = std::filesystem::last_write_time(path, ec);
    if (ec) return;
    // One state is hovered at a time, so only the last one is kept.
    if ((path != m_path) || (time != m_time)) {
        m_path = path;
        m_time = time;
        load(path);
    }
    if (m_size.x == 0) return;
    if (ImGui::BeginTooltip()) {
        const float scale = ImGui::GetFontSize() / 8.0f;
        ImGui::Image(ImTextureRef(m_texture), ImVec2(m_size.x * scale, m_size.y * scale));
        ImGui::EndTooltip();
    }
}

void PCSX::Widgets::SaveStateThumbnail::load(const std::filesystem::path& path) {
    m_size = {0, 0};
    auto picture = SaveStates::readThumbnail(new PosixFile(path));
    if (!picture) return;
    if (!m_texture) glGenTextures(1, &m_texture);
    glBindTexture(GL_TEXTURE_2D, m_texture);
    glTexParameteri(GL_TEXTURE_2D, GL_TEXTURE_MIN_FILTER, GL_LINEAR);
    glTexParameteri(GL_TEXTURE_2D, GL_TEXTURE_MAG_FILTER, GL_LINEAR);
    std::string rgba;
    rgba.reserve(picture->rgb.size() / 3 * 4);
    for (size_t i = 0; i < picture->rgb.size(); i += 3) {
        rgba.append(picture->rgb, i, 3);
        rgba += '\xff';
    }
    glTexImage2D(GL_TEXTURE_2D, 0, GL_RGBA, picture->width, picture->height, 0, GL_RGBA, GL_UNSIGNED_BYTE, rgba.data());
    m_size = ImVec2(picture->width, picture->height);
}
