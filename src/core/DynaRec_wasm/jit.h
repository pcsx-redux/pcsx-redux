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

#include <deque>
#include <memory>
#include <unordered_map>
#include <utility>
#include <vector>

namespace PCSX {

struct psxRegisters;

/* Runs the interpreter's hot code as WebAssembly in the browser build.

   The interpreter stays in charge. A fragment is some blocks of guest code that lead to each other,
   compiled to one wasm function, and it does to the machine exactly what the interpreter would have
   done over the same instructions: registers, memory, cycle counter, load delays, i-cache checks. It may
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
        uint32_t iCacheKnown;
        uint32_t readLUT, writeLUT, scratchpad;  // The LUTs and the scratchpad themselves
        uint32_t bios;
        uint32_t slowValue;
        // How many cycles there are until something is due between two blocks, from the clock as it is
        // when a fragment starts and when slowRead returns. 0 if something may be due already.
        uint32_t limit;
        // Function pointers. The first two leave the machine between two instructions when the fragment
        // has to end there, which is what a Result other than NotRun says.
        uint32_t slowRead;      // (address, bytes): the value goes to slowValue
        uint32_t slowWrite;     // (address, bytes, value)
        uint32_t multLatency;   // (rs, signed) -> cycles
        uint32_t leaveLoading;  // (register, value): a load by the last instruction, for the way out
        uint32_t gte;           // (code, value, cycles, ticks): a GTE instruction, see DynaRecCPU::gteInstruction()
        uint32_t gteTicks;      // (ticks): that many more instructions ran
        uint32_t checkLine;     // (exit) -> whether the code there is in the i-cache, once fetched
        uint32_t leave;         // (exit, spent, load0, load1, taken, target, last code) -> Result: see Exit
    };
    // What a fragment did.
    enum class Result : int32_t {
        NotRun = 0,           // Nothing: its code isn't what the i-cache holds
        Stopped = 1,          // Ran, and stopped between two instructions of a block
        BlockEnd = 2,         // Ran up to and including the delay slot of a taken branch
        CantStart = 3,        // Nothing: its first instruction is one for the interpreter this time
        BlockEndLoading = 4,  // The same as BlockEnd, with a load on its way to a register
    };
    using Fragment = int32_t (*)();
    // A rare way out of a fragment. Each memory access and each line of code has one or two, and with all that
    // leaving takes they would be most of the code. So the fragment only writes its registers back, and tells which
    // one it is. What else makes the machine whole is here, or in the locals of the fragment that a flag stands for.
    struct Exit {
        uint32_t pc;
        uint32_t code;    // The last instruction, unless lastCode
        uint32_t target;  // Where the branch goes, in and behind its delay slot, unless targetLocal
        uint32_t line;    // For checkLine: the number of the line of code at pc,
        uint8_t words;    // and how many words of it
        uint8_t loading;  // The register a load is on its way to, or 0
        uint16_t cycles;  // Those that aren't in the clock or in spent yet
        uint8_t result : 3;
        uint8_t owed : 2;  // Instructions the queue of GTE writes doesn't know of
        bool secondLoad : 1, lastCode : 1, targetLocal : 1;
        bool slot : 1, conditional : 1, links : 1;  // In front of a delay slot, and what its branch is
    };
    uint32_t addExit(const Exit& exit) {
        m_exits.push_back(exit);
        return m_exits.size() - 1;
    }
    const Exit& exit(uint32_t number) const { return m_exits[number]; }
    // What is known of the code at one pc.
    struct Entry {
        Fragment fragment = nullptr;
        uint32_t digest = 0;  // Of the code it was compiled from, or the instruction it has no code for
        uint16_t count = 0;   // Runs of the interpreter so far
        uint8_t state = 0;    // see c_*
        uint8_t tries = 0;    // How often it was compiled and then found to be other code
        uint8_t words = 0;    // How much code the digest covers
        uint8_t misses = 0;   // In a row
        bool seen = false;    // The interpreter came by
    };
    static constexpr uint8_t c_cold = 0, c_queued = 1, c_ready = 2, c_unsupported = 3;
    static constexpr uint32_t c_pageEntries = 0x4000;
    static constexpr uint16_t c_hot = 50;
    static constexpr uint32_t c_maxMisses = 200;

    // How many there can be at a time.
    static constexpr uint32_t c_maxFragments = 1 << 16;
    // The most of them in one module.
    static constexpr size_t c_batch = 64;

    explicit WasmJit(const Layout& layout);
    // Whether the browser took any so far. It may not allow it.
    bool works() const { return m_works; }

    // Whether nothing but time and interrupts matters between a block and one that starts there: not a BIOS
    // call, and not the start of the shell.
    static bool plainTarget(uint32_t pc) { return (pc & 0x1fffff) > 0xc0 && pc != 0x80030000; }
    // Null if nothing ran in that 64 kB page yet.
    Entry* entry(uint32_t pc) {
        auto& page = m_pages[pc >> 16];
        return page ? &page[(pc & 0xffff) >> 2] : nullptr;
    }
    // A number for the 16 bytes of code around pc, the same one for as long as they stay the same.
    uint32_t lineNumber(uint32_t pc, const uint32_t* code);
    // What R3000Acpu::iCacheKnown() holds for a line that has these words from the given one on. That one is what a
    // miss brings in, up to the end of the line.
    static uint32_t known(uint32_t number, uint32_t firstWord) { return (number << 2) | firstWord; }
    const uint32_t* lineCode(uint32_t number) const { return m_lines[number].code; }
    const uint64_t* lineWords(uint32_t number) const { return reinterpret_cast<const uint64_t*>(m_lines[number].code); }
    // Counts a run of the interpreter from pc, and queues pc for compilation once it is hot. code is
    // the guest code at pc.
    void touch(uint32_t pc, const uint32_t* code);
    // The fragment may have found other code than its own, code being what memory holds there.
    void missed(Entry& entry, const uint32_t* code);
    // Memory holds other code than the fragment's own, somewhere in it.
    void changed(Entry& entry);
    // Called between runs of the CPU. Hands what was queued to the browser, which compiles it off the
    // main thread.
    void tick();
    // The browser is done with a batch: its functions are in the table, or it could not compile it.
    void installed(uint32_t batch, bool worked);
    // For tests: how many blocks fragments ran to their end.
    static inline uint32_t s_blocksRun = 0;
    // For tests: everything is compiled before it runs for the first time, and what the interpreter still has to
    // do is counted, by the instruction's op field, or 64 plus its funct field if that is 0.
    static inline bool s_atOnce = false;
    static inline uint32_t s_interpreted[128] = {};
    // For tests: notes a digest of the emulated machine if the page asked for it.
    static void recordState(const psxRegisters& regs);

  private:
    // The lines of code that fragments were compiled from, 0 being none.
    struct Line {
        alignas(8) uint32_t code[4];
        uint32_t before = 0;  // Another one that was at the same address
    };
    std::deque<Exit> m_exits;  // They stay when their fragment is dropped
    std::vector<Line> m_lines{1};
    std::unordered_map<uint32_t, uint32_t> m_lineNumbers;  // The last for each address
    static uint32_t digest(const uint32_t* code, uint32_t words);
    struct Queued {
        uint32_t pc;
        std::vector<uint8_t> body;
        std::vector<std::pair<uint32_t, bool>> hints;
    };
    void instantiate(uint32_t batch, const std::vector<uint8_t>& module, const std::vector<uint32_t>& slots,
                     const uint32_t* helpers, uint32_t helperCount);
    // Makes room in the table for that many more functions, and returns the first place.
    static uint32_t growTable(uint32_t count);
    // Lets code at an entry be counted from the start again, needing more runs each time.
    void compileQueue();
    void drop(Entry& entry);
    static void retry(Entry& entry);

    const Layout m_layout;
    bool m_works = false;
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
