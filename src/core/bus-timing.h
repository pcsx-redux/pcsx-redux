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

#include <algorithm>
#include <cstdint>

#include "core/psxmem.h"

namespace PCSX {

/* What each instruction costs with SettingBusTiming on, in place of a flat cost. Every instruction
   issues in one cycle, and the rest is waiting: for an instruction fetch, for the value of an earlier
   load, for room in the store queue, or for main RAM. The numbers are fitted to
   nugget tests/cpu/bus-timing, which times each case on hardware. What the BIOS ROM, the SPU and the
   CD-ROM controller take comes from their delay registers, at 1F801010h to 1F801020h. */
class BusTiming {
  public:
    void reset() { *this = BusTiming(); }

    /* Runs before the instruction at pc executes, with the registers it will read. fillWords is how
       many words the i-cache fetched for it, 0 on a hit, and gteReady when the GTE is done with its
       last command. isolated is whether SR.IsC is set; an access it sends into the i-cache stays off the
       bus. Returns the cycle the instruction ends at. */
    uint64_t step(uint64_t cycle, uint32_t pc, uint32_t code, const uint32_t* gpr, uint32_t fillWords,
                  uint64_t gteReady, const Memory& memory, bool isolated) {
        // The clock goes back when a save state is loaded.
        if (cycle < m_now) reset();
        m_now = cycle;
        settleLoad();
        fetch(pc, fillWords, memory);
        settleLoad();
        const uint32_t op = code >> 26;
        const uint32_t rs = (code >> 21) & 31;
        const uint32_t rt = (code >> 16) & 31;
        uint32_t address = gpr[rs] + int16_t(code);
        if (op < 0x20) {
            if (m_load.pending && (loadIsLate() ? names(code, m_load.reg) : writes(code, m_load.reg)))
                waitForLoad(true);
        } else if ((c_memoryOps >> (op - 0x20)) & 1) {
            const bool cop2 = op >= 0x30;
            if (isolated) [[unlikely]] {
                if ((op & 8) ? memory.isolatedStore(address) : memory.isolatedLoad(address)) address = c_offTheBus;
            }
            if (loadIsLate() && ((m_load.reg == rs) || (!cop2 && (m_load.reg == rt)))) waitForLoad(true);
            if ((op & 8) == 0) {
                // A load to $zero discards its value, so no later instruction waits on it.
                load(address, c_widths[op & 7], (cop2 || rt == 0) ? 32 : rt, cop2, memory);
            } else {
                // SWC2 waits for the GTE before it stores. The last cycle is left to its handler, which
                // has GTE writes to land if it sees a wait.
                if (op == 0x3a && gteReady > 2) waitUntil(gteReady - 2);
                store(address, c_widths[op & 7], memory);
            }
        }
        m_now++;
        m_count++;
        return m_now;
    }

    /* A DMA that the last store started has the bus for so many cycles. Code in the i-cache runs on until it needs the
       bus: for a fetch, the value of a load, or a store that doesn't fit the queue. */
    void startDMA(uint32_t cycles) {
        m_dmaLast = std::max(m_now, m_queue[newest()].done) + cycles;
        m_ramFree = std::max(m_ramFree, m_dmaLast);
    }

  private:
    enum class Region { Scratchpad, RAM, ROM, IO, CDROM, SPU };
    static constexpr uint8_t c_widths[8] = {1, 2, 4, 4, 1, 2, 4, 4};
    // Opcodes 20h to 3Fh that reach memory: LB to LWR, SB to SWL, SWR, LWC2 and SWC2.
    static constexpr uint32_t c_memoryOps = 0x04044f7f;
    // The scratchpad, which has no wait of its own.
    static constexpr uint32_t c_offTheBus = 0x1f800000;
    static constexpr unsigned c_queueDepth = 5;  // four entries, and the store on the bus

    static Region region(uint32_t address) {
        const uint32_t physical = address & 0x1fffffff;
        if (physical < 0x00800000) return Region::RAM;
        if (physical >= 0x1fc00000 && physical < 0x1fc80000) return Region::ROM;
        if ((physical & 0x1ffffc00) == 0x1f800000) return Region::Scratchpad;
        if ((physical & 0x1ffffffc) == 0x1f801800) return Region::CDROM;
        if ((physical & 0x1ffffc00) == 0x1f801c00) return Region::SPU;
        return Region::IO;
    }

    // Devices behind the slow bus, which the delay registers time.
    static bool isExternal(Region where) {
        return (where == Region::ROM) || (where == Region::CDROM) || (where == Region::SPU);
    }

    struct DeviceAccess {
        uint32_t cycles;    // from chip select to the end of the last strobe
        uint32_t recovery;  // the recovery time alone, at least one cycle
        uint32_t after;     // from the last strobe until this device's next access can start
    };

    /* One access of an external device, made of as many transactions as its bus width asks for. The
       device's own register has the length of the strobe, and bits 8 to 11 switch in the four values of
       COM_DELAY: recovery, hold (stores), float (loads) and pre-strobe. nugget tests/bus/load-timings
       changes each of them and times loads and stores. */
    static DeviceAccess deviceAccess(Region where, uint32_t width, bool isStore, const Memory& memory) {
        const uint32_t delay = where == Region::ROM   ? memory.readHardwareRegister<0x1010>()
                               : where == Region::SPU ? memory.readHardwareRegister<0x1014>()
                                                      : memory.readHardwareRegister<0x1018>();
        const uint32_t common = memory.readHardwareRegister<0x1020>();
        const uint32_t recovery = (delay & 0x100) ? common & 15 : 0;
        const uint32_t release =
            isStore ? ((delay & 0x200) ? (common >> 4) & 15 : 0) : ((delay & 0x400) ? (common >> 8) & 15 : 0);
        const uint32_t preStrobe = (delay & 0x800) ? (common >> 12) & 15 : 0;
        const uint32_t setup = 1 + preStrobe;
        const uint32_t length = ((isStore ? delay : delay >> 4) & 15) + 1;
        // The pre-strobe comes out of the strobe, which keeps one cycle.
        const uint32_t strobe = length > preStrobe ? length - preStrobe : 1;
        const uint32_t transactions = ((delay & 0x1000) && (width > 1)) ? width / 2 : width;
        // A recovery on its own takes the place of one setup cycle.
        const uint32_t gap = release + recovery + setup - ((recovery && !release) ? 1 : 0);
        const uint32_t deselected = std::max(recovery, 1U);
        return {setup + transactions * strobe + (transactions - 1) * gap, deselected, release + deselected};
    }

    /* Cycles from a load's issue until an instruction reading its register can issue. */
    static uint32_t loadLatency(Region where) { return where == Region::RAM ? 9 : 7; }

    /* Cycles a store holds the CPU's own bus, when the bus is idle and right behind another store. */
    static uint32_t storeTime(Region where, bool behind) { return behind ? 2 : where == Region::RAM ? 6 : 3; }

    // Whether an instruction that isn't a load or a store writes a register.
    static bool writes(uint32_t code, uint32_t reg) {
        const uint32_t op = code >> 26;
        const uint32_t rt = (code >> 16) & 31;
        if (op == 0) return ((code >> 11) & 31) == reg;
        if (op == 1) return ((rt & 0x1e) == 0x10) && (reg == 31);
        if (op < 8) return (op == 3) && (reg == 31);
        if (op >= 0x10) return ((code & 0x03800000) == 0) && (rt == reg);
        return rt == reg;
    }

    // Whether an instruction that isn't a load or a store reads or writes a register.
    static bool names(uint32_t code, uint32_t reg) {
        const uint32_t op = code >> 26;
        const bool rs = ((code >> 21) & 31) == reg;
        const bool rt = ((code >> 16) & 31) == reg;
        if (writes(code, reg)) return true;
        if (op == 0) return rs || rt;
        if (op == 1) return rs;
        if (op < 4) return false;
        // The moves of the coprocessors. In their commands and branches rt is something else.
        if (op >= 0x10) return ((code & 0x03000000) == 0) && rt;
        return rs || rt;
    }

    void waitUntil(uint64_t cycle) { m_now = std::max(m_now, cycle); }

    // The instruction in the load's delay slot reads the old value and doesn't wait, unless it writes the register.
    bool loadIsLate() const { return m_load.pending && (m_count - m_load.count > 1); }

    // A load that lands while other instructions run takes two cycles from them.
    void settleLoad() {
        if (!m_load.pending || (m_now < m_load.issued + m_load.latency - 2)) return;
        m_now += 2;
        m_load.pending = false;
    }

    /* Waits for the load in flight, for its value or only for the load unit. Waiting from one or two
       instructions after the load is shorter: the pipeline is already stopped when the data lands. */
    void waitForLoad(bool value) {
        if (!m_load.pending) return;
        const uint64_t distance = m_count - m_load.count;
        uint64_t ready = m_load.issued + m_load.latency - (value ? 0 : 1);
        if (distance == 1) {
            ready -= 2;
        } else if ((distance == 2) && value) {
            ready -= 1;
        }
        waitUntil(ready);
        m_load.pending = false;
    }

    void fetch(uint32_t pc, uint32_t fillWords, const Memory& memory) {
        const uint32_t segment = pc >> 29;
        // Through KUSEG and KSEG0, ROM words stay in the i-cache too. A miss fetches one.
        const bool rom = region(pc) == Region::ROM;
        if (segment == 5 || (rom && fillWords)) {
            if (m_load.pending) {
                waitUntil(m_load.issued + m_load.latency - (m_load.usesRAM ? 2 : 3));
                m_load.pending = false;
            }
            waitUntil(m_storesDone);
            if (rom) {
                const DeviceAccess access = deviceAccess(Region::ROM, 4, false, memory);
                waitUntil(m_ramFree);
                if (m_device == Region::ROM) waitUntil(m_deviceFree);
                m_device = Region::ROM;
                m_deviceFree = m_now + access.cycles + access.after;
                m_now += access.cycles + 2;
            } else {
                waitUntil(ramReady(m_now));
                m_now += 5;
                m_ramFree = m_now;
            }
            m_row = c_noRow;
            return;
        }
        if (fillWords == 0) {
            // The word may still be on its way, in the line being filled.
            // KUSEG and KSEG0 share the lines.
            const uint32_t word = pc & 0x1fffffff;
            if ((word & ~15) == (m_fillWord & ~15) && word > m_fillWord) {
                const uint64_t arrives = m_fillFirst + (word - m_fillWord) / 4;
                if (arrives <= m_fillLast) waitUntil(arrives);
            }
            return;
        }
        if (m_load.pending) {
            if (m_count - m_load.count <= 2) {
                waitForLoad(false);
                m_now++;
            } else if (!m_load.usesRAM) {
                waitUntil(m_load.issued + 4);
            }
        }
        // Code that left the last line early waits for the rest of it to come in.
        if (m_now <= m_fillLast) m_now = m_fillLast + 2;
        waitUntil(m_storesDone);
        waitUntil(ramReady(m_now));
        m_now += 5;
        // A load that lands while the CPU waits for the fetch takes nothing more from it.
        if (m_load.pending && (m_now >= m_load.issued + m_load.latency - 2)) m_load.pending = false;
        m_fillWord = pc & 0x1fffffff;
        m_fillFirst = m_now;
        m_fillLast = m_ramFree = m_now + fillWords - 1;
        m_row = c_noRow;
    }

    void load(uint32_t address, uint32_t width, uint32_t reg, bool blocking, const Memory& memory) {
        const Region where = region(address);
        waitForLoad(reg < 32 && m_load.reg == reg);
        if (where == Region::Scratchpad) return;
        const bool usesRAM = (where == Region::RAM) || (where == Region::ROM);
        const unsigned passed = queueLoad(address, where);
        waitUntil(m_loadStart);
        uint64_t start = m_now;
        const bool behindDMA = m_now < m_dmaLast;
        if (behindDMA) start = m_dmaLast;
        uint32_t latency = loadLatency(where);
        if (isExternal(where)) {
            const DeviceAccess access = deviceAccess(where, width, false, memory);
            latency = access.cycles + 6;
            if (where == m_device) start = std::max(start, m_deviceFree);
            if (where == Region::ROM) start = std::max(start, m_ramFree);
            m_device = where;
            m_deviceFree = start + access.cycles + access.after;
        }
        if (where == Region::RAM) start = ramReady(start);
        // Behind stores the load holds the CPU until it starts. Behind a line fill or a DMA it doesn't.
        if (!behindDMA && (!usesRAM || (m_now > m_fillLast))) m_now = start;
        m_load = {start, m_count, latency, reg, usesRAM, true};
        if (usesRAM) {
            m_ramFree = start + m_load.latency - 4;
            m_row = c_noRow;
            delayStores(passed, m_ramFree);
        }
        if (blocking) {
            waitUntil(start + m_load.latency - 3);
            m_load.pending = false;
        }
    }

    /* Works out when the stores in the queue let a load start. A load through KSEG1 waits for all of
       them. A cached one, of RAM or of a register on the CPU's own bus, waits for the store on the bus
       and for stores to the same 64 bytes, and goes ahead of the rest. Returns how many it passes. */
    unsigned queueLoad(uint32_t address, Region where) {
        m_loadStart = m_now;
        const bool external = isExternal(where);
        const bool waitsForAll = external || ((address >> 29) == 5);
        unsigned passed = 0;
        for (unsigned i = 0; i < c_queueDepth; i++) {
            const Store& store = m_queue[(m_next + i) % c_queueDepth];
            if (store.done <= m_now && store.busTo <= m_now) continue;
            const bool blocks = waitsForAll || store.behind || (store.busFrom < m_now + (store.external ? 0 : 3)) ||
                                ((store.address ^ address) & 0x1fffffc0) == 0;
            passed++;
            if (!blocks) continue;
            passed = 0;
            uint64_t until = store.busTo;
            if (external && store.external) {
                // A load from another device doesn't wait for the recovery.
                until = where == region(store.address) ? store.done : store.done + 1 - store.recovery;
            } else if (store.ram && where != Region::RAM && where != Region::ROM) {
                until -= std::min<uint64_t>(until, 3);
            }
            m_loadStart = std::max(m_loadStart, until);
        }
        return passed;
    }

    // The last count stores can only start once the RAM or ROM load that passed them is off the bus.
    void delayStores(unsigned count, uint64_t until) {
        for (unsigned i = c_queueDepth - count; i < c_queueDepth; i++) {
            Store& store = m_queue[(m_next + i) % c_queueDepth];
            if (store.busFrom >= until) break;
            const uint64_t delay = until - store.busFrom;
            store.busFrom += delay;
            store.busTo += delay;
            store.done += delay;
            if (store.ram) m_storesDone = std::max(m_storesDone, store.done);
            const bool nextIsExternal = m_queue[(m_next + i + 1) % c_queueDepth].external;
            until = nextIsExternal ? store.done - std::min<uint64_t>(store.done, store.recovery + 1) : store.done;
        }
    }

    void store(uint32_t address, uint32_t width, const Memory& memory) {
        const Region where = region(address);
        waitForLoad(false);
        if (where == Region::Scratchpad) return;
        // The oldest store makes room.
        waitUntil(m_queue[m_next].done);
        // There is no store on the bus during a DMA, so only the four entries of the queue are left.
        if (m_now < m_dmaLast) waitUntil(m_queue[(m_next + 1) % c_queueDepth].done);
        const uint32_t row = (address & 0x1fffffff) >> 10;
        const uint64_t previous = m_queue[newest()].done;
        const bool external = isExternal(where);
        uint64_t start = std::max({m_now, previous, m_dmaLast});
        if (where == Region::RAM) start = ramReady(start);
        const bool behind = (previous > m_now) && ((where != Region::RAM) || (m_queue[newest()].ram && (row == m_row)));
        uint64_t done = start + storeTime(where, behind);
        uint64_t leaves = done;
        uint32_t recovery = 1;
        if (external) {
            const DeviceAccess access = deviceAccess(where, width, true, memory);
            // It leaves the CPU's bus before the device is done with it, and the next one can follow. That is when the
            // device is done with the store before it, except for the recovery.
            const uint32_t before = m_queue[newest()].recovery;
            leaves = std::max(m_now + 2 + before, start + 3) - before;
            if (where == m_device) start = std::max(start, m_deviceFree);
            done = start + access.cycles + access.after;
            recovery = access.recovery;
        }
        Store& entry = m_queue[m_next];
        entry = {
            address, start, leaves, done, recovery, external, where == Region::RAM, behind && where == Region::RAM};
        if (external) {
            entry.busFrom = previous > m_now ? entry.busTo - std::min<uint64_t>(entry.busTo, 4) : m_now;
        }
        m_next = (m_next + 1) % c_queueDepth;
        if (where == Region::RAM) {
            m_storesDone = done;
            m_row = row;
        }
    }

    /* The first cycle from which main RAM can start an access. A refresh is due every 256 cycles, waits
       for the access under way, and holds RAM for 5. Idle RAM refreshes without anybody waiting. */
    uint64_t ramReady(uint64_t from) {
        from = std::max(from, m_ramFree);
        const uint64_t refresh = from & ~(c_refreshPeriod - 1);
        if (refresh <= m_lastRefresh) return from;
        m_lastRefresh = refresh;
        m_row = c_noRow;
        uint64_t busy = std::max(m_ramFree, refresh);
        if (m_storesDone <= from) busy = std::max(busy, m_storesDone);
        const uint64_t ready = busy + c_refreshTime;
        // A store asks about a time to come, and a load may still use RAM before that.
        if (refresh <= m_now) m_ramFree = ready;
        return std::max(from, ready);
    }

    unsigned newest() const { return (m_next + c_queueDepth - 1) % c_queueDepth; }

    struct Store {
        uint32_t address = 0;
        uint64_t busFrom = 0;  // when it holds the CPU's bus
        uint64_t busTo = 0;
        uint64_t done = 0;      // when its place in the queue is free
        uint32_t recovery = 1;  // what the device takes at the end of it
        bool external = false;
        bool ram = false;
        bool behind = false;  // in one burst with the store before it
    };
    struct Load {
        uint64_t issued = 0;
        uint64_t count = 0;  // the instruction that issued it
        uint32_t latency = 0;
        uint32_t reg = 0;
        bool usesRAM = false;
        bool pending = false;
    };
    static constexpr uint32_t c_noRow = 0xffffffff;
    static constexpr uint64_t c_refreshPeriod = 256;  // RAM_SIZE bits 4-5 clear, as the BIOS leaves them
    static constexpr uint64_t c_refreshTime = 5;

    uint64_t m_now = 0;
    uint64_t m_count = 0;  // instructions so far
    Load m_load;
    Store m_queue[c_queueDepth];
    uint64_t m_loadStart = 0;
    uint64_t m_storesDone = 0;
    unsigned m_next = 0;
    uint64_t m_ramFree = 0;
    uint64_t m_dmaLast = 0;         // a DMA has the bus until then
    Region m_device = Region::ROM;  // the last external device a load or a fetch used, and when it can be used again
    uint64_t m_deviceFree = 0;
    uint64_t m_lastRefresh = 0;
    uint32_t m_row = c_noRow;  // the RAM row of the last store, while nothing else used RAM
    uint32_t m_fillWord = 1;   // the first word of the last line fill, and when it and the last one came in
    uint64_t m_fillFirst = 0;
    uint64_t m_fillLast = 0;
};

}  // namespace PCSX
