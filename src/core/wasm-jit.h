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

#include <memory>
#include <vector>

namespace PCSX {

struct psxRegisters;

/* Runs the interpreter's hot code as WebAssembly in the browser build.

   The interpreter stays in charge. A fragment is a straight run of guest instructions compiled to
   one wasm function, and it does to the machine exactly what the interpreter would have done over
   the same instructions: registers, memory, cycle counter, load delays, i-cache checks. It may
   stop before any instruction, leaving the state the interpreter has at that point, and that is
   what it does for everything it has no code for. So a missing opcode costs speed, never
   accuracy.

   A fragment holds no assumption about guest memory. It goes through the i-cache as the
   interpreter does, line by line, and stops where a line isn't what it was compiled from. So there
   is nothing to invalidate when code changes. */
class WasmJit {
  public:
    // Where the emulated machine lives in linear memory. Fragments address it directly.
    struct Layout {
        uint32_t gpr, pc, code, cycle, muldivReady;
        uint32_t iCacheAddr, iCacheCode;
        uint32_t readLUT, writeLUT, scratchpad;  // The LUTs and the scratchpad themselves
        uint32_t bios;
        uint32_t delayedLoads, delayedLoadSize, currentDelayedLoad;
        uint32_t loadIndex, loadValue, loadMask, loadPCValue, loadBranchPC, loadActive, loadPCActive, loadFromLink;
        uint32_t nextIsDelaySlot, nextIsBranchSlot, nextSlotBranchPC;
        uint32_t slowValue;
        // Function pointers. The first two leave the machine between two instructions when the fragment
        // has to end there, which is what a Result other than NotRun says.
        uint32_t slowRead;     // (address, bytes): the value goes to slowValue
        uint32_t slowWrite;    // (address, bytes, value)
        uint32_t setSP;        // (old, new)
        uint32_t offsetSP;     // (old, offset)
        uint32_t storeRA;      // (address, ra)
        uint32_t loadRA;       // (address)
        uint32_t potentialRA;  // (ra, sp, target)
        uint32_t multLatency;  // (rs, signed) -> cycles
        uint32_t refill;       // (pc): the i-cache line, if the word at pc isn't in it
    };
    // What a fragment did.
    enum class Result : int32_t {
        NotRun = 0,     // Nothing: its code isn't what the i-cache holds
        Stopped = 1,    // Ran, and stopped between two instructions of a block
        BlockEnd = 2,   // Ran up to and including the delay slot of a taken branch
        CantStart = 3,  // Nothing: its first instruction is one for the interpreter this time
    };
    using Fragment = int32_t (*)();
    // What is known of the code at one pc.
    struct Entry {
        Fragment fragment = nullptr;
        uint32_t digest = 0;  // Of the code it was compiled from, or the instruction it has no code for
        uint16_t count = 0;   // Runs of the interpreter so far
        uint8_t state = 0;    // see c_*
        uint8_t tries = 0;    // How often it was compiled and then found to be other code
        uint8_t words = 0;    // How much code the digest covers
        uint8_t misses = 0;   // In a row
    };
    static constexpr uint8_t c_cold = 0, c_queued = 1, c_ready = 2, c_unsupported = 3;
    static constexpr uint32_t c_pageEntries = 0x4000;
    static constexpr uint16_t c_hot = 50;
    static constexpr uint32_t c_maxMisses = 200;

    // How many there can be at a time.
    static constexpr uint32_t c_maxFragments = 1 << 16;

    // Whether this build can run fragments.
    static bool available();
    explicit WasmJit(const Layout& layout);

    // Null if nothing ran in that 64 kB page yet.
    Entry* entry(uint32_t pc) {
        auto& page = m_pages[pc >> 16];
        return page ? &page[(pc & 0xffff) >> 2] : nullptr;
    }
    // Counts a run of the interpreter from pc, and queues pc for compilation once it is hot. code is
    // the guest code at pc.
    void touch(uint32_t pc, const uint32_t* code);
    // The fragment may have found other code than its own, code being what memory holds there.
    void missed(Entry& entry, const uint32_t* code);
    // Called between runs of the CPU. Hands what was queued to the browser, which compiles it off the
    // main thread.
    void tick();
    // The browser is done with a batch: its functions are in the table, or it could not compile it.
    void installed(uint32_t batch, bool worked);
    // For tests: how many blocks fragments ran to their end.
    static inline uint32_t s_blocksRun = 0;
    // For tests: notes a digest of the emulated machine if the page asked for it.
    static void recordState(const psxRegisters& regs);

  private:
    static uint32_t digest(const uint32_t* code, uint32_t words);
    struct Queued {
        uint32_t pc;
        std::vector<uint8_t> body;
    };
    void instantiate(uint32_t batch, const std::vector<uint8_t>& module, const std::vector<uint32_t>& slots,
                     const uint32_t* helpers, uint32_t helperCount);
    // Makes room in the table for that many more functions, and returns the first place.
    static uint32_t growTable(uint32_t count);
    // Lets code at an entry be counted from the start again, needing more runs each time.
    static void retry(Entry& entry);

    const Layout m_layout;
    std::vector<std::unique_ptr<Entry[]>> m_pages;
    std::vector<Queued> m_queue;
    struct Batch {
        std::vector<uint32_t> pcs;
        std::vector<uint32_t> slots;  // The place of each in the table
    };
    std::vector<Batch> m_batches;
    std::vector<uint32_t> m_freeSlots;
    uint32_t m_compiled = 0;  // Fragments there are, or that are being made
    unsigned m_ticks = 0;
};

}  // namespace PCSX
