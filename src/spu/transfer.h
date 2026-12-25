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

#include <algorithm>

namespace PCSX {

namespace SPU {

// The timing of one transfer between the SPU's FIFO and sound RAM, by hand or by DMA. The SPU spends
// the first 576 cycles of a sample on the 24 voices, 24 cycles each, and moves one halfword along with
// each; it moves none in the 192 cycles after them. A DMA block is asked for when the FIFO is empty
// (write) or full (read). Measured on SCPH-1001, SCPH-5501 and SCPH-7001.
struct Transfer {
    static constexpr uint32_t kFifoSize = 32;  // halfwords
    static constexpr uint64_t kSampleCycles = 768;
    static constexpr uint64_t kSlotCycles = 24;
    static constexpr uint64_t kSlots = 24;
    static constexpr uint32_t kAddressMask = 0x7ffff;

    enum class Kind : uint32_t { None, Manual, Write, Read };

    Kind kind = Kind::None;
    uint64_t start = 0;   // CPU cycle
    uint32_t count = 0;   // halfwords, in all
    uint32_t block = 0;   // halfwords per DMA block, 0 when they are all in the FIFO at the start
    uint32_t refill = 0;  // cycles from asking for a block until it is through the CPU's bus
    uint32_t end = 0;     // sound RAM address after the last halfword
    uint64_t landed = 0;  // landing(count): a DMA has hundreds of blocks, and SPUSTAT is polled
    uint64_t since = 0;   // busy from here on: `start`, or before it when the transfer waits for another

    // Slots are counted from cycle 0: the first one that starts at `cycle` or later, and how many are over.
    static uint64_t slotAt(uint64_t cycle) {
        const uint64_t slot = std::min((cycle % kSampleCycles + kSlotCycles - 1) / kSlotCycles, kSlots);
        return cycle / kSampleCycles * kSlots + slot;
    }
    static uint64_t slotsPassed(uint64_t cycle) {
        return cycle / kSampleCycles * kSlots + std::min(cycle % kSampleCycles / kSlotCycles, kSlots);
    }
    // The cycle at which n halfwords that are ready at `cycle` have moved.
    static uint64_t afterSlots(uint64_t cycle, uint32_t n) {
        if (n == 0) return cycle;
        const uint64_t last = slotAt(cycle) + n - 1;
        return (last / kSlots) * kSampleCycles + (last % kSlots + 1) * kSlotCycles;
    }
    // The cycle at which the first n halfwords have moved.
    uint64_t landing(uint32_t n) const {
        if (block == 0) return afterSlots(start, n);
        uint64_t cycle = start;
        while (n) {
            const uint32_t part = std::min(n, block);
            cycle = afterSlots(cycle + refill, part);
            n -= part;
        }
        return cycle;
    }
    // How many have moved by `cycle`.
    uint32_t moved(uint64_t cycle) const {
        uint64_t from = start;
        uint32_t done = 0;
        while (done < count) {
            const uint32_t part = block ? std::min(count - done, block) : count;
            from += refill;
            const uint64_t first = slotAt(from), passed = slotsPassed(cycle);
            const uint32_t n = static_cast<uint32_t>(std::min<uint64_t>(passed > first ? passed - first : 0, part));
            done += n;
            if (n < part) break;
            from = afterSlots(from, part);
        }
        return done;
    }
    // The address the SPU is at. IRQ9 compares it whether anything moves or not.
    uint32_t address(uint64_t cycle) const { return (end - left(cycle) * 2) & kAddressMask; }
    uint32_t left(uint64_t cycle) const { return landed <= cycle ? 0 : count - moved(cycle); }
    bool busy(uint64_t cycle) const { return kind != Kind::None && since < cycle && landed > cycle; }
};

}  // namespace SPU

}  // namespace PCSX
