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
// When that sum is odd, the first of the two loads lasts one cycle more, spent at 0. Whether it
// does is settled as that load runs out, by the MODE in force then.
class SIOBaudTimer {
  public:
    // BAUD was written.
    void load(uint64_t cycle) {
        m_start = cycle;
        m_remaining = 0;
        m_firstRunning = 0;
    }
    // The next load changes, but the count in progress goes on until it runs out, and the two
    // loads go on taking turns.
    void carryOn(uint64_t cycle, uint32_t sum, bool emptyWraps) {
        const Count count = at(cycle, sum, emptyWraps);
        m_start = cycle;
        m_remaining = count.value;
        m_firstRunning = count.first;
    }
    // sum: the two loads together. emptyWraps: with nothing to load, SIO1 goes on through all 21
    // bits, and SIO0 stays at 0.
    uint32_t value(uint64_t cycle, uint32_t sum, bool emptyWraps) const { return at(cycle, sum, emptyWraps).value; }

    // How many cycles are left until the second of the two loads runs out, for SIO0.
    uint32_t untilBothEnd(uint64_t cycle, uint32_t sum) const {
        if (sum == 0) return 1;
        const Count count = at(cycle, sum, false);
        return count.value + (count.first ? sum / 2 : 0);
    }

    uint64_t m_start = 0;
    // What the count carried on had left at m_start, and whether it was the first of its two loads.
    uint32_t m_remaining = 0;
    uint32_t m_firstRunning = 0;

  private:
    struct Count {
        uint32_t value;
        uint32_t first;
    };
    Count at(uint64_t cycle, uint32_t sum, bool emptyWraps) const {
        // The cycle counter goes back when a guest call made from Lua returns: hold until it catches up.
        uint64_t elapsed = cycle > m_start ? cycle - m_start : 0;
        if (elapsed < m_remaining) return {m_remaining - uint32_t(elapsed), m_firstRunning};
        elapsed -= m_remaining;
        if (sum == 0) return {emptyWraps ? uint32_t(0 - elapsed) & c_mask : 0, 0};
        const uint32_t half = sum / 2;
        if (m_firstRunning) {
            const uint32_t extra = sum & 1;
            if (elapsed < extra) return {0, 1};
            // The second load comes next.
            elapsed += half;
        }
        const uint32_t phase = elapsed % sum;
        if (phase < sum - half) return {half - phase, 1};
        return {sum - phase, 0};
    }

    static constexpr uint32_t c_mask = 0x1fffff;
};

}  // namespace PCSX
