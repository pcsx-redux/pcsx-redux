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

#include "core/wasm-jit.h"

#include <algorithm>
#include <initializer_list>
#include <optional>
#include <string>

namespace {

enum Op : uint8_t {
    Block = 0x02,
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
    GtU = 0x4b,
    LeS = 0x4c,
    GeS = 0x4e,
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
constexpr uint8_t c_void = 0x40, c_i32 = 0x7f;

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
enum Import : uint32_t {
    SlowRead,
    SlowWrite,
    SetSP,
    OffsetSP,
    StoreRA,
    LoadRA,
    PotentialRA,
    MultLatency,
    Refill,
    ImportCount
};
// Their types: number of i32 parameters, and whether they return an i32.
constexpr struct {
    uint8_t params;
    bool result;
} c_imports[ImportCount] = {{2, true},  {3, true},  {2, false}, {2, false}, {2, false},
                            {1, false}, {3, false}, {2, true},  {1, false}};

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
    // What the exit has to know, see Compiler::exitHere.
    ExitCount,
    ExitCycles,
    ExitLoad,
    ExitSlot,
    ExitPC,
    ExitBlock,
    LocalCount
};

using PCSX::WasmJit;

// Compiles one fragment. Throughout, "instruction i" is the i-th of the fragment, counting from 0.
class Compiler {
  public:
    Compiler(const WasmJit::Layout& layout, uint32_t pc, const uint32_t* code) : m(layout), m_start(pc), m_code(code) {
        const uint32_t* gpr = reinterpret_cast<const uint32_t*>(uintptr_t(m.gpr));
        for (unsigned i = 0; i < 32; i++) m_hint[i] = gpr[i];
    }

    // How much code has to be there for the fragment to start.
    uint32_t words() const { return m_words; }
    // False if the first instruction can't be compiled.
    bool run(std::vector<uint8_t>& out) {
        constexpr unsigned c_maxInstructions = 64;
        // A 64 kB page is the most that is known to be contiguous.
        const unsigned room = (0x10000 - (m_start & 0xffff)) / 4;
        const unsigned limit = std::min(c_maxInstructions, room > 2 ? room - 2 : 0);
        const unsigned first = segmentLength(limit);
        m_words = first;
        if (first == 0) return false;
        findRegisters(limit);

        Bytes check, text;
        m_segmentEnd = first;
        checkCode(true);
        m_started = true;
        check = std::move(g);
        g = {};
        for (uint32_t r = 1; r < 34; r++) {
            if (!m_used[r]) continue;
            load(Load32, gprAddress(r));
            local(LocalSet, r);
        }
        bool ended = false;
        while (!ended && m_count < limit) {
            // A segment is what runs without branching away: up to a branch and its delay slot.
            const unsigned segment = segmentLength(limit);
            if (segment == 0) break;
            m_segmentEnd = m_count + segment;
            for (bool start = true; !ended && m_count < m_segmentEnd; start = false) {
                if (m_count) checkCode(start);
                const uint32_t code = m_code[m_count];
                if (isBranch(code)) {
                    ended = branch(code);
                } else {
                    instruction(code);
                }
            }
        }
        if (!ended) exitHere();
        text = std::move(g);
        g = {};
        leave();

        Bytes body;
        body.leb(1);
        body.leb(LocalCount);
        body.u8(c_i32);
        body.append(check.data);
        body.u8(Block);
        body.u8(c_void);
        body.append(text.data);
        body.u8(End);
        body.append(g.data);
        body.u8(End);
        out = std::move(body.data);
        return true;
    }

  private:
    const WasmJit::Layout& m;
    const uint32_t m_start;
    const uint32_t* const m_code;
    Bytes g;
    unsigned m_count = 0;  // Instructions that ran before the current point
    bool m_used[34] = {}, m_dirty[34] = {};
    uint32_t m_words = 0;
    unsigned m_depth = 0;  // Ifs around the current point
    unsigned m_segmentEnd = 0;
    bool m_started = false;    // Past the check of the first segment
    bool m_slotExits = false;  // Some exit is between a branch and its delay slot
    // What each register holds as far as the values at compile time tell, to guess what a load or
    // store is for. Nothing relies on it being right.
    std::optional<uint32_t> m_hint[34];
    uint32_t m_cycles = 0;  // Spent since the fragment started, and not in m_regs.cycle yet
    // The load the previous instruction did, which lands once the current one is done.
    struct Pending {
        uint32_t reg;
        uint32_t local;
    };
    std::optional<Pending> m_previous, m_new;
    // Set while compiling the delay slot of a branch.
    struct Slot {
        uint32_t branchPC;
        bool conditional;
        bool fromLink;
        std::optional<uint32_t> target;  // Otherwise in the Target local
    };
    std::optional<Slot> m_slot;

    static uint32_t rs(uint32_t c) { return (c >> 21) & 31; }
    static uint32_t rt(uint32_t c) { return (c >> 16) & 31; }
    static uint32_t rd(uint32_t c) { return (c >> 11) & 31; }
    static uint32_t sa(uint32_t c) { return (c >> 6) & 31; }
    static int32_t imm(uint32_t c) { return int16_t(c); }
    uint32_t pcOf(unsigned i) const { return m_start + i * 4; }
    uint32_t currentPC() const { return pcOf(m_count); }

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
            case 0x23:
            case 0x24:
            case 0x25:
            case 0x28:
            case 0x29:
            case 0x2b:
                return true;
        }
        return false;
    }

    unsigned segmentLength(unsigned limit) const { return segmentLength(limit, m_count); }
    unsigned segmentLength(unsigned limit, unsigned from) const {
        for (unsigned i = from; i < limit; i++) {
            const uint32_t code = m_code[i];
            if (!canRun(code)) return i - from;
            if (!isBranch(code)) continue;
            const uint32_t slot = m_code[i + 1];
            return !canRun(slot) || isBranch(slot) ? i - from : i + 2 - from;
        }
        return limit - from;
    }

    // Emission.
    void op(std::initializer_list<uint8_t> ops) {
        for (auto o : ops) {
            g.u8(o);
            if (o == If) m_depth++;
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

    // Registers live in locals. All the fragment uses are read on the way in and all it changes are
    // written on the way out.
    void findRegisters(unsigned limit) {
        for (unsigned i = 0; i < limit;) {
            const unsigned length = segmentLength(limit, i);
            for (unsigned k = i; k < i + length; k++) {
                const uint32_t c = m_code[k];
                const uint32_t o = c >> 26;
                m_used[rs(c)] = m_used[rt(c)] = true;
                if (o == 0) m_used[rd(c)] = true;
                if (o == 0 && (c & 0x3f) >= 0x10 && (c & 0x3f) <= 0x1b) m_used[Lo] = m_used[Hi] = true;
                if (o == 3) m_used[31] = m_used[29] = true;
                if (o == 0 && (c & 0x3f) == 9) m_used[29] = true;
            }
            if (length == 0) break;
            i += length;
        }
        m_used[0] = false;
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
        m_dirty[r] = true;
        m_hint[r] = std::nullopt;
    }
    void writeBack() {
        for (uint32_t r = 1; r < 34; r++) {
            if (!m_dirty[r]) continue;
            c32(0);
            local(LocalGet, r);
            mem(Store32, gprAddress(r));
        }
    }
    void addCycles(int64_t n) {
        if (!n) return;
        c32(0);
        load(Load64, m.cycle);
        c64(n);
        op({Add64});
        mem(Store64, m.cycle);
    }
    // The interpreter swaps its two load slots after every instruction.
    void flipLoadSlot() {
        c32(0);
        load(Load32, m.currentDelayedLoad);
        c32(1);
        op({Xor});
        mem(Store32, m.currentDelayedLoad);
    }
    // Leaves the address of the slot the last instruction used.
    void lastLoadSlot() {
        load(Load32, m.currentDelayedLoad);
        c32(1);
        op({Xor});
        c32(m.delayedLoadSize);
        op({Mul});
    }
    // Leaves the load to register ExitLoad in the slot the last instruction used.
    template <typename Value>
    void storePendingLoad(Value value) {
        lastLoadSlot();
        local(LocalTee, Base);
        local(LocalGet, ExitLoad);
        mem(Store32, m.delayedLoads + m.loadIndex);
        local(LocalGet, Base);
        value();
        mem(Store32, m.delayedLoads + m.loadValue);
        local(LocalGet, Base);
        c32(0);
        mem(Store32, m.delayedLoads + m.loadMask);
        local(LocalGet, Base);
        c32(1);
        mem(Store8, m.delayedLoads + m.loadActive);
    }
    void returns(WasmJit::Result r) {
        c32(uint32_t(r));
        op({Return});
    }

    // Leaves the fragment between instructions m_count - 1 and m_count. There are many places to do
    // it from, two for a load, so each only says where it is and jumps to the one copy of the code
    // that makes the machine whole.
    void setLocal(Local l, uint32_t value) {
        c32(value);
        local(LocalSet, l);
    }
    void exitHere() {
        if (m_count == 0) {
            returns(m_started ? WasmJit::Result::CantStart : WasmJit::Result::NotRun);
            return;
        }
        setLocal(ExitCount, m_count);
        setLocal(ExitCycles, m_cycles);
        if (m_previous) setLocal(ExitLoad, m_previous->reg);
        if (m_slot) {
            m_slotExits = true;
            setLocal(ExitSlot, m_slot->fromLink ? 3 : 1);
            if (m_slot->target) setLocal(Target, *m_slot->target);
            if (!m_slot->conditional) setLocal(Taken, 1);
        }
        op({Br});
        g.leb(m_depth);
    }
    // After the delay slot of a branch that is taken.
    void exitBlock(const Slot& slot) {
        if (slot.target) {
            setLocal(ExitPC, *slot.target);
        } else {
            local(LocalGet, Target);
            local(LocalSet, ExitPC);
        }
        setLocal(ExitBlock, 1);
        exitHere();
    }
    void leave() {
        writeBack();
        c32(0);
        load(Load64, m.cycle);
        local(LocalGet, ExitCycles);
        op({ExtendU, Add64});
        mem(Store64, m.cycle);
        // Base: the address of the next instruction. Its predecessor is the last one that ran, and
        // the check at the start of its segment says where to find a copy of it.
        local(LocalGet, ExitCount);
        c32(2);
        op({Shl});
        c32(m_start);
        op({Add});
        local(LocalSet, Base);
        const uint32_t bank = m_start >> 24;
        const bool cached = bank == 0x00 || bank == 0x80;
        c32(0);
        local(LocalGet, Base);
        c32(4);
        op({Sub});
        c32(cached ? 0xffc : 0x7fffc);
        op({And});
        mem(Load32, cached ? m.iCacheCode : m.bios);
        mem(Store32, m.code);
        c32(0);
        local(LocalGet, ExitPC);
        local(LocalGet, Base);
        local(LocalGet, ExitBlock);
        op({Select});
        mem(Store32, m.pc);
        // The interpreter swaps its two load slots after every instruction.
        c32(0);
        load(Load32, m.currentDelayedLoad);
        local(LocalGet, ExitCount);
        c32(1);
        op({And, Xor});
        mem(Store32, m.currentDelayedLoad);
        local(LocalGet, ExitLoad);
        op({If, c_void});
        storePendingLoad([&]() {
            // The load was instruction ExitCount - 1.
            local(LocalGet, Load0);
            local(LocalGet, Load1);
            local(LocalGet, ExitCount);
            c32(1);
            op({And, Select});
        });
        op({End});
        if (m_slotExits) {
            local(LocalGet, ExitSlot);
            op({If, c_void});
            storeConst(Store8, m.nextIsBranchSlot, 1);
            c32(0);
            branchAddress();
            mem(Store32, m.nextSlotBranchPC);
            local(LocalGet, Taken);
            op({If, c_void});
            storeConst(Store8, m.nextIsDelaySlot, 1);
            lastLoadSlot();
            local(LocalTee, Base);
            local(LocalGet, Target);
            mem(Store32, m.delayedLoads + m.loadPCValue);
            local(LocalGet, Base);
            c32(1);
            mem(Store8, m.delayedLoads + m.loadPCActive);
            local(LocalGet, Base);
            local(LocalGet, ExitSlot);
            c32(1);
            op({ShrU});
            mem(Store8, m.delayedLoads + m.loadFromLink);
            op({End, End});
        }
        c32(uint32_t(WasmJit::Result::Stopped));
        local(LocalGet, ExitBlock);
        op({Add});
    }
    // The branch whose delay slot the exit is in front of.
    void branchAddress() {
        local(LocalGet, ExitCount);
        c32(2);
        op({Shl});
        c32(m_start - 4);
        op({Add});
    }
    // Consumes a condition: when it holds, the interpreter takes over from the current instruction.
    void leaveIf() {
        op({If, c_void});
        exitHere();
        op({End});
    }

    // In front of each instruction, or of each segment if start is set. The interpreter reads through
    // the i-cache, and what it finds there is what it runs, whatever memory holds. So where a line
    // begins the fragment does what the fetch would, a refill if it misses, and then compares what the
    // line holds with its own code. Code in ROM isn't cached, and is compared a segment at a time.
    void checkCode(bool start) {
        const uint32_t pc = currentPC();
        const uint32_t bank = m_start >> 24;
        if (bank != 0x00 && bank != 0x80) {
            if (start) compare(m.bios + (pc & 0x7ffff), m_count, m_segmentEnd - m_count);
            return;
        }
        if (!start && (pc & 0xf)) return;
        const unsigned word = (pc >> 2) & 3;
        const unsigned words = std::min(4 - word, m_segmentEnd - m_count);
        const uint32_t mask = ((1 << words) - 1) << word;
        const auto missing = [&]() {
            load(Load32, m.iCacheAddr + (pc & 0xff0));
            c32(~0xfff | mask);
            op({And});
            c32((pc & 0x1ffff000) | mask);
            op({Ne});
        };
        missing();
        op({If, c_void});
        c32(pc);
        call(Refill);
        missing();
        leaveIf();
        op({End});
        compare(m.iCacheCode + (pc & 0xffc), m_count, words);
    }
    void compare(uint32_t address, unsigned first, unsigned words) {
        unsigned i = 0;
        while (i < words) {
            if (i + 1 < words && !((address + i * 4) & 7)) {
                load(Load64, address + i * 4);
                c64(int64_t(m_code[first + i] | (uint64_t(m_code[first + i + 1]) << 32)));
                op({Ne64});
                i += 2;
            } else {
                load(Load32, address + i * 4);
                c32(m_code[first + i]);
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
        }
        m_previous = m_new;
        m_new = std::nullopt;
        m_count++;
    }
    // Writing a register cancels a load to it that hasn't landed.
    void cancelLoad(uint32_t r) {
        if (m_previous && m_previous->reg == r) m_previous = std::nullopt;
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
        if (op_ >= 0x20) {
            memory(c);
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
        if (dest == 29) stackPointer(c);
        set(dest);
    }
    // Tells the call stack tracker about a new $sp, which is on the wasm stack and stays there.
    void stackPointer(uint32_t c) {
        const uint32_t op_ = c >> 26, funct = c & 0x3f;
        local(LocalSet, Value);
        syncPC();
        get(29);
        bool offset = false;
        if (op_ == 8 || op_ == 9) offset = rs(c) == 29;
        if (op_ == 0 && (funct == 0x20 || funct == 0x21)) offset = rs(c) == 29 || rt(c) == 29;
        if (op_ == 0 && (funct == 0x22 || funct == 0x23)) offset = rs(c) == 29;
        local(LocalGet, Value);
        if (offset) {
            get(29);
            op({Sub});
        }
        call(offset ? OffsetSP : SetSP);
        local(LocalGet, Value);
    }

    void multiplier(uint32_t c) {
        const uint32_t funct = c & 0x3f;
        fetch();
        const auto start = [&](bool divide, bool isSigned) {
            c32(0);
            load(Load64, m.cycle);
            c64(m_cycles + 2 + (divide ? 36 : 0));
            op({Add64});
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
            load(Load64, m.cycle);
            c64(m_cycles);
            op({Add64});
            load(Load64, m.muldivReady);
            op({LtU64, If, c_void});
            c32(0);
            load(Load64, m.muldivReady);
            c64(m_cycles);
            op({Sub64});
            mem(Store64, m.cycle);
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
                m_dirty[Lo] = m_dirty[Hi] = true;
                break;
            }
        }
        finish();
    }
    static constexpr uint8_t Drop = 0x1a;

    void memory(uint32_t c) {
        const uint32_t op_ = c >> 26;
        const bool store = op_ >= 0x28;
        const uint32_t width = (op_ & 3) == 0 ? 1 : (op_ & 3) == 1 ? 2 : 4;
        const bool device = !m_slot && likelyDevice(c);
        get(rs(c));
        c32(imm(c));
        op({Add});
        local(LocalSet, Addr);
        if (width > 1) {
            local(LocalGet, Addr);
            c32(width - 1);
            op({And});
            leaveIf();
        }
        // Where the page of the address is in memory, if it is plain memory at all.
        local(LocalGet, Addr);
        c32(16);
        op({ShrU});
        c32(2);
        op({Shl});
        mem(Load32, store ? m.writeLUT : m.readLUT);
        local(LocalTee, Base);
        if (!device) {
            // Not worth the code: the interpreter does it. In a delay slot that is the only way, as an
            // exception there needs its state.
            op({Eqz, If, c_void});
            scratchpad();
            op({Eqz});
            leaveIf();
            op({End});
        }
        const auto access = [&](uint32_t base) {
            if (store) {
                get(rt(c));
                mem(width == 1 ? Store8 : width == 2 ? Store16 : Store32, base);
            } else {
                static constexpr Op loads[] = {Load8S, Load16S, Load32, Load32, Load8U, Load16U};
                mem(loads[op_ & 7], base);
            }
        };
        if (!device) local(LocalGet, Base);
        if (store && width == 4 && rt(c) == 31 && rs(c) == 29) {
            syncPC();
            local(LocalGet, Addr);
            get(31);
            call(StoreRA);
        }
        fetch();
        m_cycles++;
        op({If, store ? c_void : c_i32});
        local(LocalGet, Base);
        local(LocalGet, Addr);
        c32(0xffff);
        op({And, Add});
        access(0);
        op({Else});
        scratchpad();
        op({If, store ? c_void : c_i32});
        local(LocalGet, Addr);
        c32(0x3ff);
        op({And});
        access(m.scratchpad);
        op({Else});
        if (device) {
            slowAccess(c, store, width);
        } else if (!store) {
            c32(0);
        }
        op({End, End});
        if (!store) {
            const uint32_t to = m_count & 1 ? Load1 : Load0;
            local(LocalSet, to);
            if (rt(c)) {
                cancelLoad(rt(c));
                // Only for LW, as in the interpreter.
                if (rt(c) == 29 && width == 4) {
                    syncPC();
                    get(29);
                    local(LocalGet, to);
                    call(SetSP);
                } else if (rt(c) == 31 && rs(c) == 29 && width == 4) {
                    syncPC();
                    local(LocalGet, Addr);
                    call(LoadRA);
                }
                m_new = Pending{rt(c), to};
            }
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
        addCycles(m_cycles - 1);
        storeConst(Store32, m.code, c);
        syncPC();
        if (m_count & 1) flipLoadSlot();
        if (m_previous) {
            c32(m_previous->reg);
            local(LocalSet, ExitLoad);
            storePendingLoad([&]() { local(LocalGet, m_previous->local); });
        }
        local(LocalGet, Addr);
        c32(width);
        if (store) get(rt(c));
        call(store ? SlowWrite : SlowRead);
        // The interpreter's side of the call left the machine between two instructions, unless this
        // was a read that went well. A write can start a DMA over this very code, or run a script, so
        // it always ends the fragment.
        if (store) {
            op({Drop});
            returns(WasmJit::Result::Stopped);
            return;
        }
        local(LocalTee, Value);
        op({If, c_void});
        local(LocalGet, Value);
        op({Return, End});
        if (m_previous) {
            lastLoadSlot();
            c32(0);
            mem(Store8, m.delayedLoads + m.loadActive);
            setLocal(ExitLoad, 0);
        }
        if (m_count & 1) flipLoadSlot();
        addCycles(-int64_t(m_cycles));
        load((c >> 26) == 0x20 ? Load8S : (c >> 26) == 0x21 ? Load16S : Load32, m.slowValue);
    }

    // Compiles a branch and its delay slot. True if nothing runs past them.
    bool branch(uint32_t c) {
        const uint32_t op_ = c >> 26, funct = c & 0x3f;
        const uint32_t pc = currentPC();
        Slot slot{.branchPC = pc, .conditional = false, .fromLink = false, .target = std::nullopt};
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
                slot.target = ((c & 0x03ffffff) << 2) + (next & 0xf0000000);
                if (op_ == 3) {
                    slot.fromLink = true;
                    linkRegister = 31;
                }
            } else {
                slot.target = next + imm(c) * 4;
                // beq $zero, $zero is how an unconditional branch is written.
                slot.conditional = !(op_ == 4 && rs(c) == rt(c));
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
            if (*linkRegister == 31) {
                syncPC();
                c32(link);
                get(29);
                if (slot.target) {
                    c32(*slot.target);
                } else {
                    local(LocalGet, Target);
                }
                call(PotentialRA);
            }
        }
        finish();
        m_slot = slot;
        checkCode(false);
        instruction(m_code[m_count]);
        m_slot = std::nullopt;
        if (slot.conditional) {
            local(LocalGet, Taken);
            op({If, c_void});
        }
        exitBlock(slot);
        if (slot.conditional) op({End});
        return !slot.conditional;
    }
};

}  // namespace

PCSX::WasmJit::WasmJit(const Layout& layout) : m_layout(layout), m_pages(0x10000) {}

void PCSX::WasmJit::touch(uint32_t pc, const uint32_t* code) {
    auto& page = m_pages[pc >> 16];
    if (!page) page = std::make_unique<Entry[]>(c_pageEntries);
    auto& e = page[(pc & 0xffff) >> 2];
    if (e.state == c_unsupported && *code != e.digest) retry(e);
    if (e.state != c_cold || m_compiled >= c_maxFragments) return;
    // Code that keeps being replaced has to run longer to be worth it.
    if (++e.count < std::min(c_hot << (2 * e.tries), 0xffff)) return;
    std::vector<uint8_t> body;
    Compiler compiler(m_layout, pc, code);
    if (!compiler.run(body)) {
        e.state = c_unsupported;
        e.digest = *code;
        return;
    }
    e.state = c_queued;
    e.words = compiler.words();
    e.digest = digest(code, e.words);
    m_compiled++;
    m_queue.push_back({pc, std::move(body)});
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
    constexpr size_t c_batch = 64;
    constexpr unsigned c_ticks = 8;
    if (m_queue.empty() || (++m_ticks < c_ticks && m_queue.size() < c_batch)) return;
    m_ticks = 0;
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
    module.section(10, bodies);
    m_queue.erase(m_queue.begin(), m_queue.begin() + count);
    const uint32_t helpers[ImportCount] = {m_layout.slowRead,    m_layout.slowWrite,   m_layout.setSP,
                                           m_layout.offsetSP,    m_layout.storeRA,     m_layout.loadRA,
                                           m_layout.potentialRA, m_layout.multLatency, m_layout.refill};
    m_batches.push_back(std::move(batch));
    instantiate(m_batches.size() - 1, module.data, m_batches.back().slots, helpers, ImportCount);
}

void PCSX::WasmJit::installed(uint32_t number, bool worked) {
    auto& batch = m_batches[number];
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
