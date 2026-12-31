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

#include "core/r3000a.h"

#ifdef DYNAREC_WASM

#include <string.h>

#include <algorithm>
#include <array>
#include <initializer_list>
#include <optional>
#include <string>

#include "core/DynaRec_wasm/jit.h"

namespace {

enum Op : uint8_t {
    Unreachable = 0x00,
    Block = 0x02,
    Loop = 0x03,
    If = 0x04,
    Else = 0x05,
    End = 0x0b,
    Br = 0x0c,
    Return = 0x0f,
    Call = 0x10,
    Select = 0x1b,
    LocalGet = 0x20,
    LocalSet = 0x21,
    LocalTee = 0x22,
    Load32 = 0x28,
    Load64 = 0x29,
    Load8S = 0x2c,
    Load8U = 0x2d,
    Load16S = 0x2e,
    Load16U = 0x2f,
    Store32 = 0x36,
    Store64 = 0x37,
    Store8 = 0x3a,
    Store16 = 0x3b,
    Const32 = 0x41,
    Const64 = 0x42,
    Eqz = 0x45,
    Eq = 0x46,
    Ne = 0x47,
    LtS = 0x48,
    LtU = 0x49,
    GtS = 0x4a,
    LeS = 0x4c,
    GeS = 0x4e,
    GeU = 0x4f,
    Eqz64 = 0x50,
    Ne64 = 0x52,
    LtU64 = 0x54,
    Add = 0x6a,
    Sub = 0x6b,
    Mul = 0x6c,
    DivS = 0x6d,
    DivU = 0x6e,
    RemS = 0x6f,
    RemU = 0x70,
    And = 0x71,
    Or = 0x72,
    Xor = 0x73,
    Shl = 0x74,
    ShrS = 0x75,
    ShrU = 0x76,
    Add64 = 0x7c,
    Sub64 = 0x7d,
    Mul64 = 0x7e,
    ShrU64 = 0x88,
    Wrap = 0xa7,
    ExtendS = 0xac,
    ExtendU = 0xad,
};
constexpr uint8_t c_void = 0x40, c_i32 = 0x7f, c_i64 = 0x7e;

struct Bytes {
    std::vector<uint8_t> data;
    void u8(uint8_t b) { data.push_back(b); }
    void leb(uint64_t v) {
        do {
            uint8_t b = v & 0x7f;
            v >>= 7;
            if (v) b |= 0x80;
            data.push_back(b);
        } while (v);
    }
    void sleb(int64_t v) {
        while (true) {
            uint8_t b = v & 0x7f;
            v >>= 7;
            const bool done = (v == 0 && !(b & 0x40)) || (v == -1 && (b & 0x40));
            data.push_back(done ? b : b | 0x80);
            if (done) return;
        }
    }
    void append(const std::vector<uint8_t>& o) { data.insert(data.end(), o.begin(), o.end()); }
    void section(uint8_t id, const Bytes& body) {
        u8(id);
        leb(body.data.size());
        append(body.data);
    }
    void name(const std::string& s) {
        leb(s.size());
        for (char c : s) u8(c);
    }
};

// The imported functions, in the order of the module's import section.
enum Import : uint32_t { SlowRead, SlowWrite, MultLatency, CheckLine, LeaveLoading, Gte, GteTicks, Leave, ImportCount };
// Their types: number of i32 parameters, and whether they return an i32.
constexpr struct {
    uint8_t params;
    bool result;
} c_imports[ImportCount] = {{2, true}, {3, true}, {2, true}, {1, true}, {2, false}, {4, true}, {1, false}, {7, true}};

// Locals. The first 34 hold guest registers, $zero's going unused.
enum Local : uint32_t {
    Lo = 32,
    Hi = 33,
    Addr = 34,
    Base,
    Value,
    Taken,
    Target,
    Load0,
    Load1,
    Spent,     // Cycles that aren't in m_regs.cycle yet, up to the current block
    Limit,     // The value of Spent that ends the fragment at the end of a block
    LastCode,  // The instruction before the current block, where there can be several
    LoadsAt,   // See Run
    StoresAt,
    ExitAt,  // The number of a WasmJit::Exit
    LocalCount
};

using PCSX::WasmJit;

/* Compiles one fragment: the blocks that can be reached from the first one along branches and calls
   whose target is known, as far as they have run before and there is room. Going from one to the next
   takes a look at the clock, and loops stay inside.

   A block is what the interpreter runs without a jump, up to a branch and its delay slot. Throughout,
   "instruction i" is the i-th of a block, counting from 0. */
class Compiler {
  public:
    struct Block {
        uint32_t pc;
        uint32_t context;  // Which call it is in
        uint32_t pending;  // The register a load is on its way to when it starts, or 0
        std::vector<uint32_t> code;
        bool branches = false;  // Ends with a branch and its delay slot
        // The blocks that follow, or -1 for the exit.
        int taken = -1, next = -1;

        // The flow graph.
        int order = -1;      // In reverse postorder
        int dominator = -1;  // The closest block that every path to this one goes through
        bool reached = false;
        bool merges = false;  // Reached from more than one place, not counting its own loop
        bool loops = false;   // Reached from a block it dominates

        // Emission.
        unsigned label = 0, loopLabel = 0, exitLabel = 0;
        // Guest registers, a bit each: all that may have changed since the fragment started, before the block and
        // by its end, and what the fragment reads from memory here.
        uint64_t before = 0, written = 0, loaded = 0;
        std::optional<std::array<std::optional<uint32_t>, 34>> hint;
        std::optional<uint32_t> lastCode;  // The instruction before it, unless there can be several
    };

    Compiler(const WasmJit::Layout& layout, WasmJit& jit, uint32_t pc) : m(layout), m_jit(jit), m_start(pc) {}

    // How much code has to be there for the fragment to start.
    uint32_t words() const { return m_blocks.empty() ? 0 : m_blocks[0].code.size(); }
    const std::vector<Block>& blocks() const { return m_blocks; }
    // False if the first instruction can't be compiled.
    bool run(std::vector<uint8_t>& out) {
        findBlocks();
        if (m_blocks.empty()) return false;
        keepLoops();
        findFlow();
        findRegisters();

        const uint32_t* gpr = reinterpret_cast<const uint32_t*>(uintptr_t(m.gpr));
        m_blocks[0].hint.emplace();
        for (unsigned i = 0; i < 32; i++) (*m_blocks[0].hint)[i] = gpr[i];
        g.leb(1);
        g.leb(LocalCount);
        g.u8(c_i32);
        checkCode(true);
        m_started = true;
        load(Load32, m.limit);
        local(LocalSet, Limit);
        tree(0);
        // Everything returns, but that can be inside a loop.
        g.u8(Unreachable);
        g.u8(End);
        out = std::move(g.data);
        return true;
    }
    // The ifs that nearly always go one way: where each is in the function, and whether that is into the if.
    // Compilers move what is rare out of the way of the rest.
    const std::vector<std::pair<uint32_t, bool>>& hints() const { return m_hints; }

  private:
    // The most a fragment can hold, how much of that can be code that isn't on the way around a loop, and the
    // longest block, the number of them, and how deep it follows calls. Every place code is entered at gets its
    // own copy of what follows, so without a loop that is worth it a fragment had better be short: a slow
    // processor spends its time fetching code that doesn't fit its caches, and when a game loads a new level, the
    // browser takes seconds to compile it all.
    static constexpr unsigned c_maxInstructions = 80, c_maxStraight = 16, c_maxBlock = 64, c_maxBlocks = 48,
                              c_maxDepth = 4;

    const WasmJit::Layout& m;
    WasmJit& m_jit;
    const uint32_t m_start;
    std::vector<Block> m_blocks;
    // A call that is followed: the context of the caller, and where it returns to.
    struct Context {
        uint32_t caller;
        uint32_t returnsTo;
        unsigned depth;
    };
    std::vector<Context> m_contexts{{0, 0, 0}};
    unsigned m_instructions = 0;
    Bytes g;
    int m_index = 0;         // The current block
    unsigned m_count = 0;    // Instructions of it that ran before the current point
    uint64_t m_written = 0;  // See Block::written, at the current point
    std::vector<std::pair<uint32_t, bool>> m_hints;
    unsigned m_depth = 0;    // Blocks, loops and ifs around the current point
    bool m_started = false;  // Past the check of the first block
    // What each register holds as far as the values at compile time tell, to guess what a load or
    // store is for. Nothing relies on it being right.
    std::array<std::optional<uint32_t>, 34> m_hint;
    uint32_t m_cycles = 0;  // Spent in this block, and not in Spent yet
    // The load the previous instruction did, which lands once the current one is done.
    struct Pending {
        uint32_t reg;
        uint32_t local;
        std::optional<uint32_t> hint;
    };
    std::optional<Pending> m_previous, m_new;
    // Writes to GTE registers land once two more instructions ran. The helpers keep the queue, and are told
    // late how many went by.
    struct GteWrites {
        bool queued = false;   // There can be some
        unsigned age = 0;      // Instructions since the last one, itself included
        unsigned owed = 0;     // Those of them the helpers don't know of
        bool counted = false;  // The current instruction isn't one
    } m_gte;
    // Set while compiling the delay slot of a branch.
    struct Slot {
        bool conditional;
        bool fromLink;
        std::optional<uint32_t> target;  // Otherwise in the Target local
    };
    std::optional<Slot> m_slot;
    // Loads, or stores, that are next to each other in memory, as those of a stack frame or a structure are. They
    // go off the same register, which stays as it is up to the last one. The first looks the page up for all, and
    // leaves where the lowest one is in LoadsAt or StoresAt.
    struct Run {
        uint32_t base;
        int32_t lowest;
        unsigned last;  // The last instruction of it
    };
    std::optional<Run> m_runs[2];

    static uint32_t rs(uint32_t c) { return (c >> 21) & 31; }
    static uint32_t rt(uint32_t c) { return (c >> 16) & 31; }
    static uint32_t rd(uint32_t c) { return (c >> 11) & 31; }
    static uint32_t sa(uint32_t c) { return (c >> 6) & 31; }
    static int32_t imm(uint32_t c) { return int16_t(c); }
    const Block& block() const { return m_blocks[m_index]; }
    uint32_t currentPC() const { return block().pc + m_count * 4; }
    // What memory holds there now, if it is plain memory.
    const uint32_t* memoryAt(uint32_t address) const {
        const uint32_t page = reinterpret_cast<const uint32_t*>(uintptr_t(m.readLUT))[address >> 16];
        return page ? reinterpret_cast<const uint32_t*>(uintptr_t(page + (address & 0xfffc))) : nullptr;
    }

    static bool isBranch(uint32_t c) {
        const uint32_t op = c >> 26;
        return op == 0 ? (c & 0x3e) == 0x08 : (op >= 1 && op <= 7);
    }
    static bool canRun(uint32_t c) {
        const uint32_t op = c >> 26;
        switch (op) {
            case 0:
                switch (c & 0x3f) {
                    case 0x00:
                    case 0x02:
                    case 0x03:
                    case 0x04:
                    case 0x06:
                    case 0x07:
                    case 0x08:
                    case 0x09:
                    case 0x10:
                    case 0x11:
                    case 0x12:
                    case 0x13:
                    case 0x18:
                    case 0x19:
                    case 0x1a:
                    case 0x1b:
                    case 0x20:
                    case 0x21:
                    case 0x22:
                    case 0x23:
                    case 0x24:
                    case 0x25:
                    case 0x26:
                    case 0x27:
                    case 0x2a:
                    case 0x2b:
                        return true;
                }
                return false;
            case 1:
                // BLTZ and BGEZ; the interpreter decodes the other values of rt.
                return rt(c) == 0 || rt(c) == 1;
            case 6:
            case 7:
                // BLEZ and BGTZ; with another register in rt, the interpreter compares with it.
                return rt(c) == 0;
            case 2:
            case 3:
            case 4:
            case 5:
            case 8:
            case 9:
            case 10:
            case 11:
            case 12:
            case 13:
            case 14:
            case 15:
            case 0x20:
            case 0x21:
            case 0x22:
            case 0x23:
            case 0x24:
            case 0x25:
            case 0x26:
            case 0x28:
            case 0x29:
            case 0x2a:
            case 0x2b:
            case 0x2e:
            case 0x32:
            case 0x3a:
                return true;
            case 0x12:
                // The commands there are, and MFC2, CFC2, MTC2 and CTC2.
                return (c & 0x02000000) ? PCSX::R3000Acpu::gteLatency(c & 0x3f) != 0
                                        : (c & 0x3f) == 0 && (rs(c) & ~6) == 0;
        }
        return false;
    }

    static bool isLoad(uint32_t c) {
        // MFC2 and CFC2 have the delay of a load too.
        return ((c >> 26) >= 0x20 && (c >> 26) < 0x28) || ((c >> 26) == 0x12 && (rs(c) & ~2) == 0);
    }
    // MTC2, CTC2 and LWC2.
    static bool writesGte(uint32_t c) {
        return (c >> 26) == 0x32 || ((c >> 26) == 0x12 && !(c & 0x02000000) && rs(c) >= 4);
    }
    // The register an instruction writes that canRun() has, not counting $lo and $hi, or 0.
    static uint32_t destination(uint32_t c) {
        const uint32_t op = c >> 26, funct = c & 0x3f;
        if (op == 0) return funct == 0x08 || (funct >= 0x18 && funct <= 0x1b) ? 0 : rd(c);
        if (op == 3) return 31;
        if (op == 0x12) return isLoad(c) ? rt(c) : 0;
        return op < 8 || op >= 0x28 ? 0 : rt(c);
    }

    // The region.
    int addBlock(uint32_t pc, uint32_t context, uint32_t pending) {
        // The first one isn't jumped back to: what comes before its instructions is the fragment's start.
        for (size_t i = 1; i < m_blocks.size(); i++) {
            const auto& b = m_blocks[i];
            if (b.pc == pc && b.context == context && b.pending == pending) return i;
        }
        if (m_blocks.size() >= c_maxBlocks || m_instructions >= c_maxInstructions) return -1;
        Block b{.pc = pc, .context = context, .pending = pending};
        unsigned limit = std::min(c_maxBlock, c_maxInstructions - m_instructions);
        // Whoever looks after the fragment takes the code it starts with to be in one piece.
        if (m_blocks.empty()) limit = std::min(limit, (0x10000 - (pc & 0xffff)) / 4);
        while (b.code.size() < limit) {
            const uint32_t at = pc + b.code.size() * 4;
            const uint32_t* code = memoryAt(at);
            if (!code || !canRun(*code)) break;
            if (isBranch(*code)) {
                const uint32_t* slot = memoryAt(at + 4);
                if (!slot || b.code.size() + 2 > limit || !canRun(*slot) || isBranch(*slot)) break;
                b.code.push_back(*code);
                b.code.push_back(*slot);
                b.branches = true;
                break;
            }
            b.code.push_back(*code);
        }
        if (b.code.empty()) return -1;
        m_instructions += b.code.size();
        m_blocks.push_back(std::move(b));
        return m_blocks.size() - 1;
    }
    int addTarget(uint32_t pc, uint32_t context, uint32_t pending) {
        if ((pc >> 24) != (m_start >> 24)) return -1;
        if (!WasmJit::plainTarget(pc)) return -1;
        // Only what ran before. The rest is likely to be the way out of something unusual.
        const auto* entry = m_jit.entry(pc);
        if (!WasmJit::s_atOnce && (!entry || !entry->seen)) return -1;
        return addBlock(pc, context, pending);
    }
    void findBlocks() {
        addBlock(m_start, 0, 0);
        for (size_t i = 0; i < m_blocks.size(); i++) {
            if (!m_blocks[i].branches) continue;
            const Block& b = m_blocks[i];
            const uint32_t c = b.code[b.code.size() - 2], slot = b.code.back(), context = b.context;
            const uint32_t after = b.pc + b.code.size() * 4;
            const uint32_t pending = isLoad(slot) ? rt(slot) : 0;
            const uint32_t op = c >> 26;
            // A write to a GTE register is only over two instructions later, which the way out leaves to the
            // interpreter.
            if (writesGte(slot)) continue;
            int taken = -1, next = -1;
            if (op == 0) {
                // A return from a call that was followed. Where it goes is checked.
                if ((c & 0x3f) == 8 && rs(c) == 31 && context) {
                    taken = addTarget(m_contexts[context].returnsTo, m_contexts[context].caller, pending);
                }
            } else if (op == 3) {
                const unsigned depth = m_contexts[context].depth + 1;
                if (depth <= c_maxDepth) {
                    m_contexts.push_back({context, after, depth});
                    taken = addTarget(jumpTarget(c, after), m_contexts.size() - 1, pending);
                    if (taken < 0) m_contexts.pop_back();
                }
            } else if (op == 2) {
                taken = addTarget(jumpTarget(c, after), context, pending);
            } else {
                taken = addTarget(after - 4 + imm(c) * 4, context, pending);
                if (isConditional(c)) next = addBlock(after, context, pending);
            }
            m_blocks[i].taken = taken;
            m_blocks[i].next = next;
        }
    }
    // Drops what doesn't lead to a loop, but for the first few instructions.
    void keepLoops() {
        static_assert(c_maxBlocks <= 64);
        const size_t count = m_blocks.size();
        std::vector<uint64_t> reach(count);
        for (size_t i = 0; i < count; i++) {
            for (int to : {m_blocks[i].taken, m_blocks[i].next}) {
                if (to >= 0) reach[i] |= uint64_t(1) << to;
            }
        }
        for (size_t via = 0; via < count; via++) {
            for (size_t i = 0; i < count; i++) {
                if ((reach[i] >> via) & 1) reach[i] |= reach[via];
            }
        }
        uint64_t loops = 0, keep = 1;
        for (size_t i = 0; i < count; i++) loops |= reach[i] & (uint64_t(1) << i);
        unsigned straight = 0;
        for (size_t i = 0; i < count; i++) {
            if ((reach[i] | (uint64_t(1) << i)) & loops) {
                keep |= uint64_t(1) << i;
            } else if (straight < c_maxStraight) {
                straight += m_blocks[i].code.size();
                if (straight <= c_maxStraight) keep |= uint64_t(1) << i;
            }
        }
        for (auto& b : m_blocks) {
            for (int* to : {&b.taken, &b.next}) {
                if (*to >= 0 && !((keep >> *to) & 1)) *to = -1;
            }
        }
    }
    static uint32_t jumpTarget(uint32_t c, uint32_t after) {
        return ((c & 0x03ffffff) << 2) + ((after - 4) & 0xf0000000);
    }
    // beq $zero, $zero is how an unconditional branch is written.
    static bool isConditional(uint32_t c) {
        const uint32_t op = c >> 26;
        return op != 0 && op != 2 && op != 3 && !(op == 4 && rs(c) == rt(c));
    }

    // Orders the blocks and finds what WebAssembly's structured jumps need to know. A jump into the middle
    // of a loop has no such form: it becomes an exit.
    void findFlow() {
        std::vector<int> ordered;
        const auto number = [&](auto& self, int i) -> void {
            auto& b = m_blocks[i];
            b.order = 0;
            // The one visited last comes right after.
            for (int to : {b.taken, b.next}) {
                if (to >= 0 && m_blocks[to].order < 0) self(self, to);
            }
            ordered.push_back(i);
        };
        const auto dominates = [&](int a, int i) {
            while (m_blocks[i].order > m_blocks[a].order) i = m_blocks[i].dominator;
            return i == a;
        };
        bool again = true;
        while (again) {
            again = false;
            ordered.clear();
            for (auto& b : m_blocks) {
                b.order = b.dominator = -1;
                b.reached = b.merges = b.loops = false;
            }
            number(number, 0);
            std::reverse(ordered.begin(), ordered.end());
            for (size_t i = 0; i < ordered.size(); i++) m_blocks[ordered[i]].order = i;
            m_blocks[0].dominator = 0;
            bool changed = true;
            while (changed) {
                changed = false;
                for (int from : ordered) {
                    if (m_blocks[from].dominator < 0) continue;
                    for (int to : {m_blocks[from].taken, m_blocks[from].next}) {
                        if (to <= 0) continue;
                        int d = m_blocks[to].dominator, other = from;
                        if (d >= 0) {
                            while (d != other) {
                                while (m_blocks[d].order > m_blocks[other].order) d = m_blocks[d].dominator;
                                while (m_blocks[other].order > m_blocks[d].order) other = m_blocks[other].dominator;
                            }
                        }
                        if (m_blocks[to].dominator == other) continue;
                        m_blocks[to].dominator = other;
                        changed = true;
                    }
                }
            }
            for (int from : ordered) {
                for (int* to : {&m_blocks[from].taken, &m_blocks[from].next}) {
                    if (*to < 0 || m_blocks[*to].order > m_blocks[from].order) continue;
                    if (!dominates(*to, from)) {
                        *to = -1;
                        again = true;
                    }
                }
            }
        }
        for (size_t from = 0; from < m_blocks.size(); from++) {
            if (m_blocks[from].order < 0) continue;
            for (int to : {m_blocks[from].taken, m_blocks[from].next}) {
                if (to < 0) continue;
                auto& b = m_blocks[to];
                if (b.order <= m_blocks[from].order) {
                    b.loops = true;
                } else {
                    b.merges = b.reached;
                    b.reached = true;
                }
            }
        }
    }
    // A block and all it dominates. Those that are reached from several places come after a wasm block
    // that everything in front of them is in, so that leaving that one gets there.
    void tree(int index) {
        std::vector<int> after;
        for (size_t i = 1; i < m_blocks.size(); i++) {
            const auto& b = m_blocks[i];
            if (b.order >= 0 && b.dominator == index && b.merges) after.push_back(i);
        }
        std::sort(after.begin(), after.end(), [&](int a, int b) { return m_blocks[a].order > m_blocks[b].order; });
        const bool loops = m_blocks[index].loops;
        if (loops) {
            op({Loop, c_void});
            m_blocks[index].loopLabel = m_depth;
        }
        for (int i : after) {
            op({Op::Block, c_void});
            m_blocks[i].label = m_depth;
        }
        op({Op::Block, c_void});
        m_blocks[index].exitLabel = m_depth;
        compileBlock(index);
        op({End});
        exits(m_blocks[index]);
        while (!after.empty()) {
            op({End});
            tree(after.back());
            after.pop_back();
        }
        if (loops) op({End});
    }
    // From the end of the current block to the start of another.
    void jump(int to) {
        auto& b = m_blocks[to];
        tickGte();
        if (m_previous && m_previous->local != Load1) {
            local(LocalGet, m_previous->local);
            local(LocalSet, Load1);
        }
        if (!b.hint) b.hint = m_hint;
        const uint32_t last = block().code[m_count - 1];
        const bool back = b.order <= block().order;
        if (!back && !b.merges && !b.loops) {
            b.lastCode = last;
        } else {
            setLocal(LastCode, last);
        }
        if (back || b.merges) {
            branchOut(back ? b.loopLabel : b.label);
        } else {
            tree(to);
        }
    }
    void branchOut(unsigned label) {
        op({Br});
        g.leb(m_depth - label);
    }
    void compileBlock(int index) {
        m_index = index;
        m_count = 0;
        m_cycles = 0;
        m_hint = *block().hint;
        m_written = block().before;
        m_new = std::nullopt;
        m_previous = std::nullopt;
        m_gte = {};
        m_runs[0] = m_runs[1] = std::nullopt;
        if (block().pending) m_previous = Pending{block().pending, Load1, std::nullopt};
        for (uint32_t r = 1; r < 34; r++) {
            if (!((block().loaded >> r) & 1)) continue;
            load(Load32, gprAddress(r));
            local(LocalSet, r);
        }
        while (m_count < block().code.size()) {
            if (m_count || index) checkCode(m_count == 0);
            const uint32_t code = block().code[m_count];
            if (isBranch(code)) {
                branch(code);
                return;
            }
            instruction(code);
        }
        exitHere();
    }

    // Emission.
    void op(std::initializer_list<uint8_t> ops) {
        for (auto o : ops) {
            g.u8(o);
            if (o == If || o == Op::Block || o == Loop) m_depth++;
            if (o == End) m_depth--;
        }
    }
    void c32(uint32_t v) {
        g.u8(Const32);
        g.sleb(int32_t(v));
    }
    void c64(int64_t v) {
        g.u8(Const64);
        g.sleb(v);
    }
    void mem(Op o, uint32_t offset) {
        static constexpr auto align = [](Op o) {
            switch (o) {
                case Load64:
                case Store64:
                    return 3;
                case Load32:
                case Store32:
                    return 2;
                case Load16S:
                case Load16U:
                case Store16:
                    return 1;
                default:
                    return 0;
            }
        };
        g.u8(o);
        g.leb(align(o));
        g.leb(offset);
    }
    void local(Op o, uint32_t index) {
        g.u8(o);
        g.leb(index);
    }
    void call(Import f) {
        g.u8(Call);
        g.leb(f);
    }
    void load(Op o, uint32_t address) {
        c32(0);
        mem(o, address);
    }
    void storeConst(Op o, uint32_t address, uint32_t value) {
        c32(0);
        c32(value);
        mem(o, address);
    }
    uint32_t gprAddress(uint32_t r) const { return m.gpr + r * 4; }

    // Registers live in locals. Each is read from memory in the last block that all that use it are behind,
    // but not in a loop, and written on the way out if it may have changed.
    void findRegisters() {
        std::vector<int> ordered;
        for (size_t i = 0; i < m_blocks.size(); i++) {
            if (m_blocks[i].order >= 0) ordered.push_back(i);
        }
        std::sort(ordered.begin(), ordered.end(), [&](int a, int b) { return m_blocks[a].order < m_blocks[b].order; });
        const auto bit = [](uint32_t r) { return r ? uint64_t(1) << r : 0; };
        std::vector<uint64_t> used(m_blocks.size());
        for (int i : ordered) {
            auto& b = m_blocks[i];
            for (const uint32_t c : b.code) {
                const uint32_t o = c >> 26, funct = c & 0x3f;
                used[i] |= bit(rs(c)) | bit(rt(c));
                b.written |= bit(destination(c));
                if (o == 0 && funct >= 0x10 && funct <= 0x1b) {
                    used[i] |= bit(Lo) | bit(Hi);
                    if (funct == 0x11 || funct >= 0x18) b.written |= bit(Hi);
                    if (funct == 0x13 || funct >= 0x18) b.written |= bit(Lo);
                }
            }
            if (b.pending) b.written |= bit(b.pending);
        }
        for (bool changed = true; changed;) {
            changed = false;
            for (int i : ordered) {
                for (int to : {m_blocks[i].taken, m_blocks[i].next}) {
                    if (to < 0 || !(m_blocks[i].written & ~m_blocks[to].before)) continue;
                    m_blocks[to].before |= m_blocks[i].written;
                    m_blocks[to].written |= m_blocks[i].written;
                    changed = true;
                }
            }
        }
        for (int i : ordered) used[i] |= m_blocks[i].written;
        // For each loop, the blocks in it: those that get back to its start without passing it.
        std::vector<std::vector<bool>> loops;
        std::vector<int> starts;
        for (int start : ordered) {
            if (!m_blocks[start].loops) continue;
            std::vector<bool> in(m_blocks.size());
            in[start] = true;
            for (bool changed = true; changed;) {
                changed = false;
                for (int i : ordered) {
                    if (in[i] || m_blocks[i].order < m_blocks[start].order) continue;
                    for (int to : {m_blocks[i].taken, m_blocks[i].next}) {
                        if (to < 0 || !in[to]) continue;
                        in[i] = changed = true;
                    }
                }
            }
            loops.push_back(std::move(in));
            starts.push_back(start);
        }
        for (uint32_t r = 1; r < 34; r++) {
            int at = -1;
            for (int i : ordered) {
                if (!(used[i] & bit(r))) continue;
                if (at < 0) at = i;
                for (int other = i; at != other;) {
                    while (m_blocks[at].order > m_blocks[other].order) at = m_blocks[at].dominator;
                    while (m_blocks[other].order > m_blocks[at].order) other = m_blocks[other].dominator;
                }
            }
            if (at < 0) continue;
            for (size_t i = 0; i < loops.size();) {
                if (loops[i][at]) {
                    at = m_blocks[starts[i]].dominator;
                    i = 0;
                } else {
                    i++;
                }
            }
            m_blocks[at].loaded |= bit(r);
        }
    }
    void get(uint32_t r) {
        if (r == 0) {
            c32(0);
        } else {
            local(LocalGet, r);
        }
    }
    // Pops the value.
    void set(uint32_t r) {
        local(LocalSet, r);
        m_written |= uint64_t(1) << r;
        m_hint[r] = std::nullopt;
    }
    void writeBack() {
        for (uint32_t r = 1; r < 34; r++) {
            if (!((m_written >> r) & 1)) continue;
            c32(0);
            local(LocalGet, r);
            mem(Store32, gprAddress(r));
        }
    }
    // Leaves the clock at the start of the block, plus n.
    void clock(int64_t n) {
        load(Load64, m.cycle);
        local(LocalGet, Spent);
        op({ExtendS, Add64});
        if (!n) return;
        c64(n);
        op({Add64});
    }
    void returns(WasmJit::Result r) {
        c32(uint32_t(r));
        op({Return});
    }

    void setLocal(Local l, uint32_t value) {
        c32(value);
        local(LocalSet, l);
    }
    // Nothing of the fragment ran yet.
    bool atStart() const { return m_count == 0 && m_index == 0; }
    // Leaves the fragment between instructions m_count - 1 and m_count.
    void exitHere() {
        if (atStart()) {
            returns(m_started ? WasmJit::Result::CantStart : WasmJit::Result::NotRun);
            return;
        }
        exitState();
        storeConst(Store32, m.pc, currentPC());
        returns(WasmJit::Result::Stopped);
    }
    // After the delay slot of a branch that is taken.
    void exitBlock(const Slot& slot) {
        exitState();
        c32(0);
        target(slot);
        mem(Store32, m.pc);
        returns(m_previous || gteWritesLeft() ? WasmJit::Result::BlockEndLoading : WasmJit::Result::BlockEnd);
    }
    void target(const Slot& slot) {
        if (slot.target) {
            c32(*slot.target);
        } else {
            local(LocalGet, Target);
        }
    }
    // Does what exitHere() does, or exitBlock() if there is a slot, for what is rare. All of those in a block share
    // the code, see exits().
    void rareExit(const Slot* after) {
        if (atStart()) {
            exitHere();
            return;
        }
        setLocal(ExitAt, m_jit.addExit(rareExitHere(after)));
        branchOut(block().exitLabel);
    }
    WasmJit::Exit rareExitHere(const Slot* after) const {
        using Result = WasmJit::Result;
        const Result result = !after                          ? Result::Stopped
                              : m_previous || gteWritesLeft() ? Result::BlockEndLoading
                                                              : Result::BlockEnd;
        const Slot* slot = after ? after : m_slot ? &*m_slot : nullptr;
        WasmJit::Exit e{};
        e.pc = currentPC();
        e.code = m_count ? block().code[m_count - 1] : block().lastCode.value_or(0);
        e.lastCode = !m_count && !block().lastCode;
        e.target = slot ? slot->target.value_or(0) : 0;
        e.targetLocal = slot && !slot->target;
        e.cycles = m_cycles;
        e.result = uint8_t(result);
        e.owed = m_gte.queued ? std::min(m_gte.owed, 3u) : 0;
        if (m_previous) {
            e.loading = m_previous->reg;
            e.secondLoad = m_previous->local == Load1;
        }
        e.slot = !after && slot;
        e.conditional = slot && slot->conditional;
        e.links = slot && slot->fromLink;
        return e;
    }
    // Behind a block, where its rare exits get to. All registers that may have changed by the end of it are written
    // back: those that haven't changed yet are in their locals too.
    void exits(const Block& b) {
        m_written = b.written;
        writeBack();
        for (uint32_t l : {ExitAt, Spent, Load0, Load1, Taken, Target, LastCode}) local(LocalGet, l);
        call(Leave);
        op({Return});
    }
    // Makes the machine whole, but for pc.
    void exitState() {
        writeBack();
        c32(0);
        clock(m_cycles);
        mem(Store64, m.cycle);
        c32(0);
        if (m_count) {
            c32(block().code[m_count - 1]);
        } else if (block().lastCode) {
            c32(*block().lastCode);
        } else {
            local(LocalGet, LastCode);
        }
        mem(Store32, m.code);
        leaveLoading();
        if (m_gte.queued && m_gte.owed) tellGte();
    }
    void leaveLoading() {
        if (!m_previous) return;
        c32(m_previous->reg);
        local(LocalGet, m_previous->local);
        call(LeaveLoading);
    }
    void ifHint(bool likely) { m_hints.push_back({g.data.size(), likely}); }
    // Consumes a condition: when it holds, the interpreter takes over from the current instruction.
    void leaveIf() {
        ifHint(false);
        op({If, c_void});
        rareExit(nullptr);
        op({End});
    }

    // In front of each instruction, start being set for the first of a block. The interpreter reads through
    // the i-cache, and what it finds there is what it runs, whatever memory holds. So where a line
    // begins the fragment asks for the line it was compiled from. Mostly that is known to be there, and
    // otherwise the helper does what the fetch would, a refill if it misses, and compares. Code in ROM
    // isn't cached, and is compared a block at a time.
    void checkCode(bool start) {
        const uint32_t pc = currentPC();
        const uint32_t bank = m_start >> 24;
        const unsigned left = block().code.size() - m_count;
        if (bank != 0x00 && bank != 0x80) {
            if (start) compare(m.bios + (pc & 0x7ffff), m_count, left);
            return;
        }
        if (!start && (pc & 0xf)) return;
        const uint32_t line = m_jit.lineNumber(pc, memoryAt(pc & ~0xf));
        const uint32_t word = (pc >> 2) & 3;
        if (word) {
            // Any of the words up to this one will do as the first that is valid.
            c32(WasmJit::known(line, word));
            load(Load32, m.iCacheKnown + ((pc >> 4) & 0xff) * 4);
            op({Sub});
            c32(word + 1);
            op({GeU});
        } else {
            load(Load32, m.iCacheKnown + ((pc >> 4) & 0xff) * 4);
            c32(WasmJit::known(line, 0));
            op({Ne});
        }
        ifHint(false);
        op({If, c_void});
        auto exit = rareExitHere(nullptr);
        exit.line = line;
        exit.words = std::min(4 - word, left);
        c32(m_jit.addExit(exit));
        local(LocalTee, ExitAt);
        call(CheckLine);
        op({Eqz});
        ifHint(false);
        op({If, c_void});
        if (atStart()) {
            exitHere();
        } else {
            branchOut(block().exitLabel);
        }
        op({End});
        op({End});
    }
    void compare(uint32_t address, unsigned first, unsigned words) {
        const auto& code = block().code;
        unsigned i = 0;
        while (i < words) {
            if (i + 1 < words && !((address + i * 4) & 7)) {
                load(Load64, address + i * 4);
                c64(int64_t(code[first + i] | (uint64_t(code[first + i + 1]) << 32)));
                op({Ne64});
                i += 2;
            } else {
                load(Load32, address + i * 4);
                c32(code[first + i]);
                op({Ne});
                i++;
            }
            leaveIf();
        }
    }

    // Accounts for fetching the current instruction, before it does anything.
    void fetch() {
        constexpr uint32_t c_bias = 2;
        m_cycles += c_bias;
        if (((currentPC() + 4) & 0xffc00000) == 0xbfc00000) m_cycles += c_bias * 10;
    }
    // The current instruction is done: the load before it lands.
    void finish() {
        if (m_previous) {
            local(LocalGet, m_previous->local);
            set(m_previous->reg);
            m_hint[m_previous->reg] = m_previous->hint;
        }
        m_previous = m_new;
        m_new = std::nullopt;
        m_count++;
        if (!m_gte.queued) return;
        m_gte.age++;
        if (!m_gte.counted) m_gte.owed++;
        m_gte.counted = false;
        if (m_gte.age >= 3 && !m_gte.owed) m_gte.queued = false;
    }
    // Writing a register cancels a load to it that hasn't landed.
    void cancelLoad(uint32_t r) {
        if (m_previous && m_previous->reg == r) m_previous = std::nullopt;
    }
    // Whether some are still on their way after the current point.
    bool gteWritesLeft() const { return m_gte.queued && m_gte.age < 3; }
    void tellGte() {
        c32(std::min(m_gte.owed, 3u));
        call(GteTicks);
    }
    void tickGte() {
        if (!m_gte.queued || !m_gte.owed) return;
        tellGte();
        m_gte.owed = 0;
        m_gte.queued = m_gte.age < 3;
    }
    void syncPC() { storeConst(Store32, m.pc, currentPC() + 4); }

    void compute(uint32_t c) {
        const uint32_t op_ = c >> 26;
        const auto regs = [&](Op o) {
            get(rs(c));
            get(rt(c));
            op({o});
        };
        const auto immediate = [&](Op o, uint32_t value) {
            get(rs(c));
            c32(value);
            op({o});
        };
        if (op_ == 0) {
            switch (c & 0x3f) {
                case 0x00:
                    get(rt(c));
                    c32(sa(c));
                    op({Shl});
                    break;
                case 0x02:
                    get(rt(c));
                    c32(sa(c));
                    op({ShrU});
                    break;
                case 0x03:
                    get(rt(c));
                    c32(sa(c));
                    op({ShrS});
                    break;
                // WebAssembly shifts take the count modulo 32 too.
                case 0x04:
                    get(rt(c));
                    get(rs(c));
                    op({Shl});
                    break;
                case 0x06:
                    get(rt(c));
                    get(rs(c));
                    op({ShrU});
                    break;
                case 0x07:
                    get(rt(c));
                    get(rs(c));
                    op({ShrS});
                    break;
                case 0x20:
                case 0x21:
                    regs(Add);
                    break;
                case 0x22:
                case 0x23:
                    regs(Sub);
                    break;
                case 0x24:
                    regs(And);
                    break;
                case 0x25:
                    regs(Or);
                    break;
                case 0x26:
                    regs(Xor);
                    break;
                case 0x27:
                    regs(Or);
                    c32(~0u);
                    op({Xor});
                    break;
                case 0x2a:
                    regs(LtS);
                    break;
                case 0x2b:
                    regs(LtU);
                    break;
            }
        } else {
            switch (op_) {
                case 8:
                case 9:
                    immediate(Add, imm(c));
                    break;
                case 10:
                    immediate(LtS, imm(c));
                    break;
                case 11:
                    immediate(LtU, imm(c));
                    break;
                case 12:
                    immediate(And, c & 0xffff);
                    break;
                case 13:
                    immediate(Or, c & 0xffff);
                    break;
                case 14:
                    immediate(Xor, c & 0xffff);
                    break;
                case 15:
                    c32(c << 16);
                    break;
            }
        }
    }
    // The signed overflow of the add or subtract in Value.
    void leaveOnOverflow(uint32_t c) {
        const bool subtract = (c >> 26) == 0 && (c & 0x3f) == 0x22;
        get(rs(c));
        local(LocalGet, Value);
        op({Xor});
        if ((c >> 26) == 8) {
            c32(imm(c));
        } else {
            get(rt(c));
        }
        if (subtract) {
            get(rs(c));
        } else {
            local(LocalGet, Value);
        }
        op({Xor, And});
        c32(0);
        op({LtS});
        leaveIf();
    }

    void instruction(uint32_t c) {
        const uint32_t op_ = c >> 26, funct = c & 0x3f;
        if (op_ == 0x12 || op_ >= 0x30) {
            gte(c);
            return;
        }
        if (op_ >= 0x20) {
            if ((op_ & 3) == 2) {
                unaligned(c);
            } else {
                memory(c);
            }
            return;
        }
        if (op_ == 0 && funct >= 0x10 && funct <= 0x1b) {
            multiplier(c);
            return;
        }
        const uint32_t dest = op_ == 0 ? rd(c) : rt(c);
        const bool traps = op_ == 8 || (op_ == 0 && (funct == 0x20 || funct == 0x22));
        if (traps) {
            compute(c);
            local(LocalSet, Value);
            leaveOnOverflow(c);
            fetch();
            if (dest) {
                local(LocalGet, Value);
                write(c, dest);
            }
        } else {
            fetch();
            if (dest) {
                compute(c);
                const auto known = guess(c);
                write(c, dest);
                m_hint[dest] = known;
            }
        }
        finish();
    }
    std::optional<uint32_t> guess(uint32_t c) const {
        const auto a = m_hint[rs(c)], b = m_hint[rt(c)];
        switch (c >> 26) {
            case 15:
                return c << 16;
            case 9:
                if (a) return *a + imm(c);
                break;
            case 13:
                if (a) return *a | (c & 0xffff);
                break;
            case 0:
                if ((c & 0x3f) == 0x21 && a && b) return *a + *b;
                break;
        }
        return std::nullopt;
    }
    // Pops the value.
    void write(uint32_t c, uint32_t dest) {
        cancelLoad(dest);
        set(dest);
    }
    void multiplier(uint32_t c) {
        const uint32_t funct = c & 0x3f;
        fetch();
        const auto start = [&](bool divide, bool isSigned) {
            c32(0);
            clock(m_cycles + 2 + (divide ? 36 : 0));
            if (!divide) {
                get(rs(c));
                c32(isSigned);
                call(MultLatency);
                op({ExtendU, Add64});
            }
            mem(Store64, m.muldivReady);
        };
        const auto stall = [&]() {
            // if (cycle < muldivReady) cycle = muldivReady;
            clock(m_cycles);
            load(Load64, m.muldivReady);
            op({LtU64, If, c_void});
            load(Load64, m.muldivReady);
            load(Load64, m.cycle);
            op({Sub64, Wrap});
            c32(m_cycles);
            op({Sub});
            local(LocalSet, Spent);
            op({End});
        };
        const auto cancel = [&]() {
            c32(0);
            c64(0);
            mem(Store64, m.muldivReady);
        };
        switch (funct) {
            case 0x10:
            case 0x12:
                stall();
                if (rd(c)) {
                    get(funct == 0x10 ? uint32_t(Hi) : uint32_t(Lo));
                    write(c, rd(c));
                }
                break;
            case 0x11:
            case 0x13:
                cancel();
                get(rs(c));
                set(funct == 0x11 ? uint32_t(Hi) : uint32_t(Lo));
                break;
            case 0x18:
            case 0x19: {
                const bool isSigned = funct == 0x18;
                start(false, isSigned);
                // The low half doesn't depend on the signs.
                const auto product = [&]() {
                    get(rs(c));
                    op({isSigned ? ExtendS : ExtendU});
                    get(rt(c));
                    op({isSigned ? ExtendS : ExtendU, Mul64});
                };
                product();
                c64(32);
                op({ShrU64, Wrap});
                get(rs(c));
                get(rt(c));
                op({Mul});
                set(Lo);
                set(Hi);
                break;
            }
            case 0x1a:
            case 0x1b: {
                const bool isSigned = funct == 0x1a;
                start(true, isSigned);
                m_written |= (uint64_t(1) << Lo) | (uint64_t(1) << Hi);
                get(rt(c));
                op({Eqz, If, c_void});
                get(rs(c));
                local(LocalSet, Hi);
                if (isSigned) {
                    c32(1);
                    c32(~0u);
                    get(rs(c));
                    c32(31);
                    op({ShrU, Select});
                } else {
                    c32(~0u);
                }
                local(LocalSet, Lo);
                op({Else});
                if (isSigned) {
                    get(rs(c));
                    c32(0x80000000);
                    op({Eq});
                    get(rt(c));
                    c32(~0u);
                    op({Eq, And, If, c_void});
                    c32(0x80000000);
                    local(LocalSet, Lo);
                    c32(0);
                    local(LocalSet, Hi);
                    op({Else});
                }
                get(rs(c));
                get(rt(c));
                op({isSigned ? DivS : DivU});
                local(LocalSet, Lo);
                get(rs(c));
                get(rt(c));
                op({isSigned ? RemS : RemU});
                local(LocalSet, Hi);
                if (isSigned) op({End});
                op({End});
                break;
            }
        }
        finish();
    }
    static constexpr uint8_t Drop = 0x1a;

    static uint32_t accessWidth(uint32_t c) {
        const uint32_t size = (c >> 26) & 3;
        return size == 0 ? 1 : size == 1 ? 2 : 4;
    }
    static bool isPlainAccess(uint32_t c) {
        const uint32_t o = c >> 26;
        return o >= 0x20 && o < 0x2c && (o & 3) != 2;
    }
    // Looks for a run that starts with the current instruction, and does its lookup if there is one.
    void startRun(uint32_t c) {
        const bool store = (c >> 26) >= 0x28;
        const uint32_t base = rs(c);
        // A load into the register is about to land.
        if (m_previous && m_previous->reg == base) return;
        const auto& code = block().code;
        const unsigned end = code.size() - (block().branches ? 2 : 0);
        int32_t lowest = imm(c), highest = lowest + accessWidth(c);
        uint32_t widest = 1;
        unsigned last = m_count;
        for (unsigned i = m_count; i < end; i++) {
            if (isPlainAccess(code[i])) {
                // Those may run a script.
                if (likelyDevice(code[i])) break;
                if ((code[i] >> 26 >= 0x28) == store && rs(code[i]) == base) {
                    const uint32_t width = accessWidth(code[i]);
                    const int32_t from = std::min(lowest, imm(code[i]));
                    const int32_t to = std::max<int32_t>(highest, imm(code[i]) + width);
                    const uint32_t wide = std::max(widest, width);
                    // All are where they should be if the lowest one is, seen as the widest one.
                    if (((imm(code[i]) - from) | (lowest - from)) & (wide - 1) || to - from > 0x100) break;
                    lowest = from;
                    highest = to;
                    widest = wide;
                    last = i;
                }
            }
            if (base && destination(code[i]) == base) break;
        }
        if (last == m_count) return;
        m_runs[store] = Run{base, lowest, last};
        lookup(base, lowest, highest - lowest, widest, store, store ? StoresAt : LoadsAt);
    }
    // Leaves where so many bytes from an address on are in a local. The interpreter goes on if they aren't in plain
    // memory, or not aligned.
    void lookup(uint32_t base, int32_t offset, uint32_t bytes, uint32_t alignment, bool store, Local to) {
        get(base);
        c32(offset);
        op({Add});
        local(LocalTee, Addr);
        c32(0xffff);
        op({And});
        local(LocalGet, Addr);
        c32(16);
        op({ShrU});
        c32(2);
        op({Shl});
        mem(Load32, store ? m.writeLUT : m.readLUT);
        local(LocalTee, Value);
        op({Add});
        local(LocalSet, to);
        const auto badly = [&](uint32_t size) {
            if (alignment > 1) {
                local(LocalGet, Addr);
                c32(alignment - 1);
                op({And, Or});
            }
            if (bytes > alignment) {
                local(LocalGet, Addr);
                c32(size - 1);
                op({And});
                c32(size - bytes);
                op({GtS, Or});
            }
        };
        local(LocalGet, Value);
        op({Eqz});
        badly(0x10000);
        ifHint(false);
        op({If, c_void});
        scratchpad();
        op({Eqz});
        badly(0x400);
        leaveIf();
        local(LocalGet, Addr);
        c32(0x3ff);
        op({And});
        c32(m.scratchpad);
        op({Add});
        local(LocalSet, to);
        op({End});
    }
    void memory(uint32_t c) {
        const uint32_t op_ = c >> 26;
        const bool store = op_ >= 0x28;
        const uint32_t width = accessWidth(c);
        // In a delay slot the interpreter has to do those, as an exception there needs its state.
        const bool device = !m_slot && likelyDevice(c);
        if (device) tickGte();
        const uint8_t type = store ? c_void : c_i32;
        const auto access = [&](uint32_t base) {
            if (store) {
                get(rt(c));
                mem(width == 1 ? Store8 : width == 2 ? Store16 : Store32, base);
            } else {
                static constexpr Op loads[] = {Load8S, Load16S, Load32, Load32, Load8U, Load16U};
                mem(loads[op_ & 7], base);
            }
        };
        if (!device) {
            auto& run = m_runs[store];
            if (run && m_count > run->last) run = std::nullopt;
            if (!run) startRun(c);
            if (run && run->base == rs(c)) {
                local(LocalGet, store ? StoresAt : LoadsAt);
                access(imm(c) - run->lowest);
            } else {
                lookup(rs(c), imm(c), width, width, store, Base);
                local(LocalGet, Base);
                access(0);
            }
            done(c, store, width);
            return;
        }
        m_runs[0] = m_runs[1] = std::nullopt;
        get(rs(c));
        c32(imm(c));
        op({Add});
        local(LocalSet, Addr);
        // Where the page of the address is in memory, if it is plain memory at all.
        local(LocalGet, Addr);
        c32(16);
        op({ShrU});
        c32(2);
        op({Shl});
        mem(Load32, store ? m.writeLUT : m.readLUT);
        local(LocalSet, Base);
        const uint32_t before = m_cycles;
        local(LocalGet, Base);
        c32(0);
        op({Ne});
        if (width > 1) {
            local(LocalGet, Addr);
            c32(width - 1);
            op({And, Eqz, And});
        }
        ifHint(false);
        op({If, type});
        local(LocalGet, Base);
        local(LocalGet, Addr);
        c32(0xffff);
        op({And, Add});
        access(0);
        op({Else});
        if (width > 1) {
            local(LocalGet, Addr);
            c32(width - 1);
            op({And});
            leaveIf();
        }
        scratchpad();
        op({If, type});
        local(LocalGet, Addr);
        c32(0x3ff);
        op({And});
        access(m.scratchpad);
        op({Else});
        fetch();
        m_cycles++;
        slowAccess(c, store, width);
        m_cycles = before;
        op({End, End});
        done(c, store, width);
    }
    // After a load or a store, with what was loaded on the stack.
    void done(uint32_t c, bool store, uint32_t width) {
        fetch();
        m_cycles++;
        if (!store) {
            const uint32_t to = m_count & 1 ? Load1 : Load0;
            local(LocalSet, to);
            if (rt(c)) {
                cancelLoad(rt(c));
                std::optional<uint32_t> value;
                const auto base = m_hint[rs(c)];
                if (width == 4 && base && ((*base + imm(c)) & 0x1fffffff) < 0x00800000) {
                    if (const auto* p = memoryAt(*base + imm(c))) value = *p;
                }
                m_new = Pending{rt(c), to, value};
            }
        }
        finish();
    }
    // Leaves where the word at the address of a load or store is in Base, and the address in Addr. The
    // interpreter does it where that isn't plain memory, or not a multiple of four if aligned is set.
    void plainWord(uint32_t c, bool store, bool aligned) {
        get(rs(c));
        c32(imm(c));
        op({Add});
        local(LocalTee, Addr);
        c32(16);
        op({ShrU});
        c32(2);
        op({Shl});
        mem(Load32, store ? m.writeLUT : m.readLUT);
        local(LocalTee, Base);
        op({Eqz});
        scratchpad();
        op({Eqz, And});
        if (aligned) {
            local(LocalGet, Addr);
            c32(3);
            op({And, Or});
        }
        leaveIf();
        local(LocalGet, Base);
        local(LocalGet, Addr);
        c32(0xfffc);
        op({And, Add});
        local(LocalGet, Addr);
        c32(0x3fc);
        op({And});
        c32(m.scratchpad);
        op({Add});
        local(LocalGet, Base);
        op({Select});
        local(LocalSet, Base);
    }
    // LWL, LWR, SWL and SWR.
    void unaligned(uint32_t c) {
        const uint32_t op_ = c >> 26;
        const bool store = op_ >= 0x28, left = (op_ & 4) == 0;
        plainWord(c, store, false);
        // How far the byte is into its word, in bits.
        local(LocalGet, Addr);
        c32(3);
        op({And});
        c32(3);
        op({Shl});
        local(LocalSet, Value);
        // The bits the instruction leaves alone.
        const auto kept = [&]() {
            c32(store ? (left ? 0xffffff00 : ~0u) : (left ? 0x00ffffff : ~0u));
            local(LocalGet, Value);
            op({store ? Shl : ShrU});
            if (!left) {
                c32(~0u);
                op({Xor});
            }
        };
        const auto shift = [&](Op o) {
            if (left) {
                c32(24);
                local(LocalGet, Value);
                op({Sub, o});
            } else {
                local(LocalGet, Value);
                op({o});
            }
        };
        fetch();
        if (store) {
            local(LocalGet, Base);
            get(rt(c));
            shift(left ? ShrU : Shl);
            local(LocalGet, Base);
            mem(Load32, 0);
            kept();
            op({And, Or});
            mem(Store32, 0);
            m_cycles += 2;
        } else {
            m_cycles++;
            if (rt(c)) {
                const uint32_t to = m_count & 1 ? Load1 : Load0;
                local(LocalGet, Base);
                mem(Load32, 0);
                shift(left ? Shl : ShrU);
                // The two of a pair add up: the second sees what the first is about to load.
                if (m_previous && m_previous->reg == rt(c)) {
                    local(LocalGet, m_previous->local);
                } else {
                    get(rt(c));
                }
                kept();
                op({And, Or});
                local(LocalSet, to);
                cancelLoad(rt(c));
                m_new = Pending{rt(c), to, std::nullopt};
            }
        }
        finish();
    }
    // Everything of coprocessor 2, LWC2 and SWC2 included.
    void gte(uint32_t c) {
        const uint32_t op_ = c >> 26;
        const bool load_ = op_ == 0x32, store = op_ == 0x3a;
        const bool command = op_ == 0x12 && (c & 0x02000000);
        const bool write = writesGte(c);
        const bool read = op_ == 0x12 && !command && !write;
        if (load_ || store) plainWord(c, store, true);
        const uint32_t before = m_cycles;
        fetch();
        const uint32_t after = m_cycles;
        c32(c);
        if (load_) {
            local(LocalGet, Base);
            mem(Load32, 0);
        } else if (write) {
            get(rt(c));
        } else {
            c32(0);
        }
        local(LocalGet, Spent);
        c32(after);
        op({Add});
        c32(m_gte.queued ? std::min(m_gte.owed, 3u) : 0);
        call(Gte);
        local(LocalTee, Value);
        c32(~0u);
        op({Eq});
        m_cycles = before;
        leaveIf();
        m_cycles = after;
        local(LocalGet, Value);
        c32(after);
        op({Sub});
        local(LocalSet, Spent);
        if (store) {
            local(LocalGet, Base);
            load(Load32, m.slowValue);
            mem(Store32, 0);
        }
        if (load_ || store) m_cycles++;
        if (read && rt(c)) {
            const uint32_t to = m_count & 1 ? Load1 : Load0;
            load(Load32, m.slowValue);
            local(LocalSet, to);
            cancelLoad(rt(c));
            m_new = Pending{rt(c), to, std::nullopt};
        }
        m_gte.owed = 0;
        m_gte.counted = true;
        if (write) {
            m_gte.queued = true;
            m_gte.age = 0;
        }
        finish();
    }
    bool likelyDevice(uint32_t c) const {
        const auto base = m_hint[rs(c)];
        if (!base) return false;
        const uint32_t physical = (*base + imm(c)) & 0x1fffffff;
        return physical >= 0x1f801000 && physical < 0x1f803000;
    }
    // Whether the address is in the scratchpad, as seen from the two segments that have it.
    void scratchpad() {
        local(LocalGet, Addr);
        c32(0x7ffffc00);
        op({And});
        c32(0x1f800000);
        op({Eq});
    }
    // Hardware registers, expansion regions, and everything with a side effect. The machine is made
    // whole first, since a device, or a script watching one, may look at any of it.
    void slowAccess(uint32_t c, bool store, uint32_t width) {
        // The access adds its own cycle.
        writeBack();
        c32(0);
        clock(int64_t(m_cycles) - 1);
        mem(Store64, m.cycle);
        storeConst(Store32, m.code, c);
        syncPC();
        leaveLoading();
        local(LocalGet, Addr);
        c32(width);
        if (store) get(rt(c));
        call(store ? SlowWrite : SlowRead);
        // The interpreter's side of the call left the machine between two instructions, unless this
        // was a read that went well. A write can make something due, or run a script, so it always
        // ends the fragment.
        if (store) {
            op({Drop});
            returns(WasmJit::Result::Stopped);
            return;
        }
        local(LocalTee, Value);
        op({If, c_void});
        local(LocalGet, Value);
        op({Return, End});
        // The clock is up to date now, and when to look at what is due may have changed.
        setLocal(Spent, -m_cycles);
        load(Load32, m.limit);
        local(LocalSet, Limit);
        load((c >> 26) == 0x20 ? Load8S : (c >> 26) == 0x21 ? Load16S : Load32, m.slowValue);
    }

    // Compiles a branch, its delay slot, and the ways on.
    void branch(uint32_t c) {
        const uint32_t op_ = c >> 26, funct = c & 0x3f;
        const uint32_t pc = currentPC();
        Slot slot{.conditional = false, .fromLink = false, .target = std::nullopt};
        const uint32_t link = pc + 8;
        std::optional<uint32_t> linkRegister;
        if (op_ == 0) {
            get(rs(c));
            local(LocalTee, Target);
            c32(3);
            op({And});
            leaveIf();
            if (funct == 9) {
                slot.fromLink = true;
                if (rd(c)) linkRegister = rd(c);
            }
            fetch();
        } else {
            fetch();
            const uint32_t next = pc + 4;
            if (op_ == 2 || op_ == 3) {
                slot.target = jumpTarget(c, pc + 8);
                if (op_ == 3) {
                    slot.fromLink = true;
                    linkRegister = 31;
                }
            } else {
                slot.target = next + imm(c) * 4;
                slot.conditional = isConditional(c);
                get(rs(c));
                switch (op_) {
                    case 1:
                        c32(0);
                        op({rt(c) == 0 ? LtS : GeS});
                        break;
                    case 4:
                        get(rt(c));
                        op({Eq});
                        break;
                    case 5:
                        get(rt(c));
                        op({Ne});
                        break;
                    case 6:
                        c32(0);
                        op({LeS});
                        break;
                    case 7:
                        c32(0);
                        op({GtS});
                        break;
                }
                local(LocalSet, Taken);
            }
        }
        if (linkRegister) {
            cancelLoad(*linkRegister);
            c32(link);
            set(*linkRegister);
        }
        finish();
        m_slot = slot;
        checkCode(false);
        instruction(block().code[m_count]);
        m_slot = std::nullopt;
        // Other blocks get compiled on the way.
        const auto cycles = m_cycles;
        const auto hint = m_hint;
        const auto previous = m_previous;
        const int index = m_index;
        const unsigned count = m_count;
        const uint64_t written = m_written;
        const auto gte = m_gte;
        if (slot.conditional) {
            local(LocalGet, Taken);
            op({If, c_void});
        }
        followTaken(slot);
        if (!slot.conditional) return;
        op({End});
        m_cycles = cycles;
        m_hint = hint;
        m_previous = previous;
        m_index = index;
        m_count = count;
        m_written = written;
        m_gte = gte;
        if (block().next < 0) {
            exitHere();
            return;
        }
        spend();
        jump(block().next);
    }
    void spend() {
        if (!m_cycles) return;
        local(LocalGet, Spent);
        c32(m_cycles);
        op({Add});
        local(LocalSet, Spent);
        m_cycles = 0;
    }
    // Between two blocks the interpreter looks at what is due. Here only the clock can make something due:
    // all else that could takes a device access, which has its own way of ending things. The exception is
    // the interrupt that the SPU's thread raises whenever it gets there. That one waits for the exit.
    void followTaken(const Slot& slot) {
        const int to = block().taken;
        if (to < 0) {
            exitBlock(slot);
            return;
        }
        if (!slot.target) {
            local(LocalGet, Target);
            c32(m_blocks[to].pc);
            op({Ne});
            ifHint(false);
            op({If, c_void});
            rareExit(&slot);
            op({End});
        }
        spend();
        local(LocalGet, Spent);
        local(LocalGet, Limit);
        op({GeS});
        ifHint(false);
        op({If, c_void});
        rareExit(&slot);
        op({End});
        jump(to);
    }
};

}  // namespace

PCSX::WasmJit::WasmJit(const Layout& layout) : m_layout(layout), m_pages(0x10000) {}

uint32_t PCSX::WasmJit::lineNumber(uint32_t pc, const uint32_t* code) {
    auto& last = m_lineNumbers[pc & 0x1ffffff0];
    for (uint32_t number = last; number; number = m_lines[number].before) {
        if (!memcmp(m_lines[number].code, code, 16)) return number;
    }
    auto& line = m_lines.emplace_back();
    line.before = last;
    memcpy(line.code, code, 16);
    last = m_lines.size() - 1;
    return last;
}

void PCSX::WasmJit::touch(uint32_t pc, const uint32_t* code) {
    auto& page = m_pages[pc >> 16];
    if (!page) page = std::make_unique<Entry[]>(c_pageEntries);
    auto& e = page[(pc & 0xffff) >> 2];
    e.seen = true;
    if (e.state == c_unsupported && *code != e.digest) retry(e);
    if (e.state != c_cold || m_compiled >= c_maxFragments) return;
    // Code that keeps being replaced has to run longer to be worth it.
    if (++e.count < std::min(c_hot << (2 * e.tries), 0xffff) && !s_atOnce) return;
    std::vector<uint8_t> body;
    Compiler compiler(m_layout, *this, pc);
    if (!compiler.run(body)) {
        e.state = c_unsupported;
        e.digest = *code;
        return;
    }
    e.state = c_queued;
    e.words = compiler.words();
    e.digest = digest(code, e.words);
    m_compiled++;
    m_queue.push_back({pc, std::move(body), compiler.hints()});
    // The blocks in it don't need a fragment that starts with them, unless they keep being entered from
    // elsewhere.
    for (const auto& b : compiler.blocks()) {
        if (b.order < 0) continue;
        auto* inside = entry(b.pc);
        if (!inside || inside->state != c_cold) continue;
        inside->count = 0;
        inside->tries = std::max<uint8_t>(inside->tries, 3);
    }
    if (s_atOnce) {
        while (!m_queue.empty()) compileQueue();
    }
}

uint32_t PCSX::WasmJit::digest(const uint32_t* code, uint32_t words) {
    uint32_t h = 0x811c9dc5;
    for (uint32_t i = 0; i < words; i++) h = (h ^ code[i]) * 0x01000193;
    return h;
}

void PCSX::WasmJit::missed(Entry& e, const uint32_t* code) {
    if (++e.misses < c_maxMisses) return;
    e.misses = 0;
    // It may be the same code as ever, losing its i-cache lines to other code before each run.
    if (code && digest(code, e.words) == e.digest) return;
    drop(e);
}

void PCSX::WasmJit::changed(Entry& e) {
    // Code that never stays the same for long is better left as it is: the fragment is good up to there.
    if (e.tries >= 3 || ++e.misses < c_maxMisses) return;
    e.misses = 0;
    drop(e);
}

void PCSX::WasmJit::drop(Entry& e) {
    m_freeSlots.push_back(uint32_t(reinterpret_cast<uintptr_t>(e.fragment)));
    m_compiled--;
    retry(e);
}

void PCSX::WasmJit::retry(Entry& e) {
    e.state = c_cold;
    e.fragment = nullptr;
    e.count = 0;
    e.tries = std::min(e.tries + 1, 6);
}

void PCSX::WasmJit::tick() {
    // A module costs the browser more than the few fragments a frame may bring, so let them add up.
    constexpr unsigned c_ticks = 8;
    if (m_queue.empty() || (++m_ticks < c_ticks && m_queue.size() < c_batch)) return;
    m_ticks = 0;
    compileQueue();
}

void PCSX::WasmJit::compileQueue() {
    Bytes module;
    for (uint8_t b : {0x00, 0x61, 0x73, 0x6d, 0x01, 0x00, 0x00, 0x00}) module.u8(b);
    const size_t count = std::min(m_queue.size(), c_batch);
    // One type per import, then the fragments' own.
    Bytes types;
    types.leb(ImportCount + 1);
    for (const auto& i : c_imports) {
        types.u8(0x60);
        types.leb(i.params);
        for (unsigned p = 0; p < i.params; p++) types.u8(c_i32);
        types.leb(i.result ? 1 : 0);
        if (i.result) types.u8(c_i32);
    }
    types.u8(0x60);
    types.leb(0);
    types.leb(1);
    types.u8(c_i32);
    module.section(1, types);
    Bytes imports;
    imports.leb(ImportCount + 1);
    for (unsigned i = 0; i < ImportCount; i++) {
        imports.name("h");
        imports.name(std::to_string(i));
        imports.u8(0);
        imports.leb(i);
    }
    imports.name("m");
    imports.name("m");
    imports.u8(2);
    imports.u8(3);  // Shared, with a maximum
    imports.leb(1);
    imports.leb(65536);
    module.section(2, imports);
    Bytes functions, exports, bodies;
    functions.leb(count);
    exports.leb(count);
    bodies.leb(count);
    Batch batch;
    if (m_freeSlots.size() < count) {
        const uint32_t missing = count - m_freeSlots.size();
        const uint32_t first = growTable(missing);
        for (uint32_t i = 0; i < missing; i++) m_freeSlots.push_back(first + i);
    }
    for (size_t i = 0; i < count; i++) {
        functions.leb(ImportCount);
        exports.name(std::to_string(i));
        exports.u8(0);
        exports.leb(ImportCount + i);
        bodies.leb(m_queue[i].body.size());
        bodies.append(m_queue[i].body);
        batch.pcs.push_back(m_queue[i].pc);
        batch.slots.push_back(m_freeSlots.back());
        m_freeSlots.pop_back();
    }
    module.section(3, functions);
    module.section(7, exports);
    Bytes hints;
    hints.name("metadata.code.branch_hint");
    hints.leb(count);
    for (size_t i = 0; i < count; i++) {
        hints.leb(ImportCount + i);
        hints.leb(m_queue[i].hints.size());
        for (const auto& [offset, likely] : m_queue[i].hints) {
            hints.leb(offset);
            hints.leb(1);
            hints.u8(likely);
        }
    }
    module.section(0, hints);
    module.section(10, bodies);
    m_queue.erase(m_queue.begin(), m_queue.begin() + count);
    const uint32_t helpers[ImportCount] = {m_layout.slowRead,  m_layout.slowWrite,    m_layout.multLatency,
                                           m_layout.checkLine, m_layout.leaveLoading, m_layout.gte,
                                           m_layout.gteTicks,  m_layout.leave};
    m_batches.push_back(std::move(batch));
    instantiate(m_batches.size() - 1, module.data, m_batches.back().slots, helpers, ImportCount);
}

void PCSX::WasmJit::installed(uint32_t number, bool worked) {
    auto& batch = m_batches[number];
    if (worked) m_works = true;
    for (size_t i = 0; i < batch.pcs.size(); i++) {
        auto& e = *entry(batch.pcs[i]);
        if (worked) {
            e.fragment = reinterpret_cast<Fragment>(uintptr_t(batch.slots[i]));
            e.state = c_ready;
        } else {
            m_freeSlots.push_back(batch.slots[i]);
            m_compiled--;
            retry(e);
        }
    }
    batch = {};
}

#endif  // DYNAREC_WASM
