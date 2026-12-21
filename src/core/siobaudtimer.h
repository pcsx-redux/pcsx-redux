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

namespace PCSX {

// The baud timer of a serial port, as STAT bits 11-31 show it. It counts down by one every CPU
// cycle, and is loaded when BAUD is written and again each time it runs out. Two loads add up to
// BAUD * MODE's factor on SIO0, and to BAUD alone on SIO1, where the factor does not show here.
// When that sum is odd, the first of the two loads lasts one cycle more, spent at 0.
class SIOBaudTimer {
  public:
    // BAUD was written.
    void load(uint64_t cycle) {
        m_start = cycle;
        m_remaining = 0;
    }
    // The next load changes, but the count in progress goes on from value.
    void carryOn(uint64_t cycle, uint32_t value) {
        m_start = cycle;
        m_remaining = value;
    }
    // sum: the two loads together. emptyWraps: with nothing to load, SIO1 goes on through all 21
    // bits, and SIO0 stays at 0.
    uint32_t value(uint64_t cycle, uint32_t sum, bool emptyWraps) const {
        uint64_t elapsed = cycle - m_start;
        if (elapsed < m_remaining) return m_remaining - uint32_t(elapsed);
        elapsed -= m_remaining;
        if (sum == 0) return emptyWraps ? uint32_t(0 - elapsed) & c_mask : 0;
        const uint32_t phase = elapsed % sum;
        const uint32_t half = sum / 2;
        return phase < sum - half ? half - phase : sum - phase;
    }

    uint64_t m_start = 0;
    uint32_t m_remaining = 0;

  private:
    static constexpr uint32_t c_mask = 0x1fffff;
};

}  // namespace PCSX
