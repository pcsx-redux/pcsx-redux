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

#include <stdint.h>

#include <string_view>

namespace PCSX {

// Commands 50h to 56h, sent in order with the right strings, make the drive read discs without a license
// string. All of them answer an error whether they work or not. 57h locks the drive again, and so does a
// command out of order or a wrong string. Measured on an SCPH-7001: Init (0Ah) and GetID leave the unlock
// alone, and it doesn't feed the SCEx counters of Test 05h.
class CDRomUnlock {
  public:
    static constexpr bool handles(uint8_t command) { return (command >= 0x50) && (command <= 0x57); }
    void command(uint8_t command, std::string_view parameters, std::string_view region) {
        const std::string_view expected[7] = {"", "Licensed by", "Sony", "Computer", "Entertainment", region, ""};
        const unsigned step = command - 0x50;
        const bool matches = (step == m_step) && (step < 7) && (parameters == expected[step]);
        const bool starts = (step == 0) && parameters.empty();
        reset();
        // The first command starts the sequence over, wherever it was.
        if (!matches && !starts) return;
        if (step == 6) {
            m_unlocked = true;
        } else {
            m_step = step + 1;
        }
    }
    void reset() {
        m_step = 0;
        m_unlocked = false;
    }

    // to save
    uint8_t m_step = 0;
    bool m_unlocked = false;
};

}  // namespace PCSX
