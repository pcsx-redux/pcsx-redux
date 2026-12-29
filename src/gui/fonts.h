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

#include <map>
#include <set>

#include "core/system.h"
#include "imgui.h"

namespace PCSX {

// The proportional and monospaced fonts, each loaded once per display scale seen so far.
class Fonts {
  public:
    // Makes the fonts for this display scale the current ones, and ImGui's default.
    void setScale(float scale);
    void requestReload() { m_needsReload = true; }
    // Call this between two ImGui frames. The sizes are for a scale of 1.
    void reloadIfNeeded(int mainSize, int monoSize);
    ImFont* getMain() { return findClosest(m_mainFonts); }
    ImFont* getMono() { return findClosest(m_monoFonts); }
    bool hasJapanese() const { return m_hasJapanese; }

  private:
    ImFont* load(const PCSX::u8string& name, int size, ImGuiIO& io, bool combine);
    ImFont* findClosest(const std::map<float, ImFont*>& fonts);

    std::map<float, ImFont*> m_mainFonts;
    std::map<float, ImFont*> m_monoFonts;
    std::set<float> m_allScales;
    bool m_hasJapanese = false;
    float m_currentScale = 1.0f;
    bool m_needsReload = true;
};

}  // namespace PCSX
