/***************************************************************************
 *   Copyright (C) 2019 PCSX-Redux authors                                 *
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

#include <cstdint>
#include <string>

#include "support/settings.h"

namespace PCSX {
struct psxRegisters;
class GUI;

namespace Widgets {

class Registers {
  public:
    typedef Setting<bool, TYPESTRING("ShowFixed")> ShowFixed;
    typedef Settings<ShowFixed> ViewSettings;

    Registers(bool& show, ViewSettings& view) : m_show(show), m_view(view) {}
    void draw(GUI* gui, psxRegisters* registers, const char* title);

    bool& m_show;

  private:
    // index is the register's place in psxRegisters::GPR, or -1 for the pc.
    void contextMenu(const char* name, uint32_t reg, uint32_t radix, int index = -1);
    void breakpointItem(const char* label, unsigned index, bool write, bool available);
    void updateRegisterValue(PCSX::psxRegisters* registers, const std::string& val, int reg, int radix);
    void drawPending(PCSX::psxRegisters* registers);
    template <size_t Fract = 12>
    static float fixedToFloat(int32_t value) {
        return static_cast<float>(value) / static_cast<float>(1 << Fract);
    }

    ViewSettings& m_view;
    bool& m_showFixed = m_view.get<ShowFixed>().value;
};

}  // namespace Widgets
}  // namespace PCSX
