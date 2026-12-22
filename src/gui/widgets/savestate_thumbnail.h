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

#include <filesystem>

#include "GL/gl3w.h"
#include "imgui.h"

namespace PCSX {

namespace Widgets {

class SaveStateThumbnail {
  public:
    // Call right after the item standing for a save state: while it is hovered, shows the state's picture.
    void tooltip(const std::filesystem::path& path);

  private:
    void load(const std::filesystem::path& path);

    std::filesystem::path m_path;
    std::filesystem::file_time_type m_time;
    GLuint m_texture = 0;
    ImVec2 m_size = {0, 0};
};

}  // namespace Widgets

}  // namespace PCSX
