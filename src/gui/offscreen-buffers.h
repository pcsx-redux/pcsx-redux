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

#include <GL/gl3w.h>
#include <stdint.h>

#include "imgui.h"

namespace PCSX {

// What the emulated GPU's picture is drawn into, before the Output window shows it: two textures
// that trade places each frame, sharing one framebuffer and one depth buffer.
class OffscreenBuffers {
  public:
    // Needs the GUI's OpenGL context, like everything else here.
    void init();
    // Leaves the contents undefined.
    void resize(const ImVec2& size);
    // Uploads the same picture to both textures. It has the size last given to resize().
    void fill(const uint32_t* pixels);
    // Makes the framebuffer the one being drawn into.
    void bind();
    void swap() { m_current ^= 1; }
    // Clears the texture getTexture() returned until now, to draw the next frame into, and swaps.
    void flip();
    // The texture to show.
    GLuint getTexture() const { return m_textures[m_current]; }

  private:
    GLuint m_frameBuffer = 0;
    GLuint m_textures[2] = {0, 0};
    GLuint m_depthBuffer = 0;
    int m_current = 0;
    ImVec2 m_size;
};

}  // namespace PCSX
