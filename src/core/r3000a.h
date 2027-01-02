/***************************************************************************
 *   Copyright (C) 2022 PCSX-Redux authors                                 *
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

#include <array>
#include <atomic>
#include <cassert>
#include <chrono>
#include <cstddef>
#include <cstdint>
#include <list>
#include <map>
#include <memory>
#include <new>
#include <optional>
#include <span>
#include <string>
#include <type_traits>
#include <vector>

#include "core/kernel.h"
#include "core/psxcounters.h"
#include "core/psxemulator.h"
#include "core/psxmem.h"
#include "mips-common/util/mips.hh"
#include "support/file.h"
#include "support/hashtable.h"
#include "support/zip.h"

#if defined(__i386__) || defined(_M_IX86)
#define DYNAREC_NONE  // Hahano
#elif defined(__x86_64) || defined(_M_AMD64)
#define DYNAREC_X86_64
#elif defined(__aarch64__) || defined(_M_ARM64) || defined(__ARM_ARCH_ISA_A64)
#define DYNAREC_AA64
#elif defined(__arm__) || defined(_M_ARM)
#define DYNAREC_NONE  // Placeholder for AA32
#elif defined(__powerpc__) || defined(_M_PPC)
#define DYNAREC_NONE  // Placeholder for PPC
#elif defined(__wasm32__)
#define DYNAREC_WASM
#else
#define DYNAREC_NONE
#endif

// Disable AA64 JIT on Windows for now
#if defined(DYNAREC_AA64) && (defined(WIN32) || defined(_WIN32) || defined(__WIN32) && !defined(__CYGWIN__))
#undef DYNAREC_AA64
#define DYNAREC_NONE
#endif

namespace PCSX {

typedef union {
#if defined(__BIGENDIAN__)
    struct {
        uint8_t h3, h2, h, l;
    } b;
    struct {
        int8_t h3, h2, h, l;
    } sb;
    struct {
        uint16_t h, l;
    } w;
    struct {
        int16_t h, l;
    } sw;
#else
    struct {
        uint8_t l, h, h2, h3;
    } b;
    struct {
        uint16_t l, h;
    } w;
    struct {
        int8_t l, h, h2, h3;
    } sb;
    struct {
        int16_t l, h;
    } sw;
#endif
    uint32_t d;
    int32_t sd;
} PAIR;

using psxGPRRegs = Mips::GPRRegs;

typedef union {
    struct {
        uint32_t Index, Random, EntryLo0, BPC, Context, BDA, PIDMask, DCIC;
        uint32_t BadVAddr, BDAM, EntryHi, BPCM, Status, Cause, EPC, PRid;
        uint32_t Config, LLAddr, WatchLO, WatchHI, XContext, Reserved1, Reserved2, Reserved3;
        uint32_t Reserved4, Reserved5, ECC, CacheErr, TagLo, TagHi, ErrorEPC, Reserved6;
    } n;
    uint32_t r[32];
} psxCP0Regs;

// The SR bits that keep a written value. The rest read back as 0 whatever is written: bits 6-7, PE, TS,
// bits 23-24, RE and bits 26-27.
static constexpr uint32_t c_cop0StatusWritableMask = 0xf04fff3f;

typedef struct {
    int16_t x, y;
} SVector2D;

typedef struct {
    int16_t z, unused;
} SVector2Dz;

typedef struct {
    int16_t x, y, z, unused;
} SVector3D;

typedef struct {
    int16_t x, y, z, unused;
} LVector3D;

typedef struct {
    uint8_t r, g, b, c;
} CBGR;

typedef struct {
    int16_t m11, m12, m13, m21, m22, m23, m31, m32, m33, unused;
} SMatrix3D;

typedef union {
    struct {
        SVector3D v0, v1, v2;
        CBGR rgb;
        int32_t otz;
        int32_t ir0, ir1, ir2, ir3;
        SVector2D sxy0, sxy1, sxy2, sxyp;
        SVector2Dz sz0, sz1, sz2, sz3;
        CBGR rgb0, rgb1, rgb2;
        int32_t reserved;
        int32_t mac0, mac1, mac2, mac3;
        uint32_t irgb, orgb;
        int32_t lzcs, lzcr;
    } n;
    uint32_t r[32];
    PAIR p[32];
} psxCP2Data;

typedef union {
    struct {
        SMatrix3D rMatrix;
        int32_t trX, trY, trZ;
        SMatrix3D lMatrix;
        int32_t rbk, gbk, bbk;
        SMatrix3D cMatrix;
        int32_t rfc, gfc, bfc;
        int32_t ofx, ofy;
        int32_t h;
        int32_t dqa, dqb;
        int32_t zsf3, zsf4;
        int32_t flag;
    } n;
    uint32_t r[32];
    PAIR p[32];
} psxCP2Ctrl;

enum class Schedule : unsigned {
    SIO = 0,
    SIO1,
    CDRFIFO,
    CDRCOMMANDS,
    CDREAD,
    GPUDMA,
    MDECOUTDMA,
    SPUDMA,
    MDECINDMA,
    GPUOTCDMA,
    CDRDMA,
    LUA,
    SPUIRQ,
    SIOTX,
};

// The program counter. Reads convert to uint32_t. Outside the cpu core, writes go through
// R3000Acpu::setPC(), which also drops a branch still pending in a delay slot. raw() is for
// the core itself and for the paths that save and restore the whole cpu state.
class PCRegister {
  public:
    operator uint32_t() const { return m_value; }
    uint32_t &raw() { return m_value; }
    // Steps to the next instruction. Same caveat as raw(): no pending branch is touched.
    void increment() { m_value += 4; }

  private:
    uint32_t m_value = 0;
};
// Lets fmt, printf-style formats included, take it as the uint32_t it holds.
inline uint32_t format_as(PCRegister pc) { return pc; }
static_assert(sizeof(PCRegister) == sizeof(uint32_t));
static_assert(std::is_standard_layout_v<PCRegister>);

struct psxRegisters {
    psxGPRRegs GPR;   // General Purpose Registers
    psxCP0Regs CP0;   // COP0 Registers
    psxCP2Data CP2D;  // COP2 data registers
    psxCP2Ctrl CP2C;  // COP2 control registers
    PCRegister pc;    // Program counter
    uint32_t code;    // The current instruction
    uint64_t cycle;
    uint64_t previousCycles;
    uint32_t scheduleMask;
    std::atomic<bool> spuInterrupt;
    uint64_t scheduleTargets[32];
    uint64_t lowestTarget;
    uint64_t muldivReady;  // cycle at which hi/lo can be read without stalling
    uint64_t gteReady;     // cycle at which the GTE can be accessed without stalling
    uint8_t iCacheAddr[0x1000];
    uint8_t iCacheCode[0x1000];
    uint32_t getFutureCycle(std::chrono::nanoseconds delay) const { return cycle + durationToCycles(delay); }
    std::chrono::nanoseconds getFutureTime(uint32_t futureCycle) const {
        return std::chrono::nanoseconds(int64_t(int32_t(futureCycle - cycle)) * 1'000'000'000 /
                                        Emulator::m_psxClockSpeed);
    }
    static constexpr uint32_t durationToCycles(std::chrono::nanoseconds duration) {
        return duration.count() * Emulator::m_psxClockSpeed / 1'000'000'000;
    }
};

// pcsxffi.lua declares this struct again by hand, and reads and writes these through it.
static_assert(offsetof(psxRegisters, pc) == 520);
static_assert(offsetof(psxRegisters, code) == 524);
static_assert(offsetof(psxRegisters, cycle) == 528);
static_assert(offsetof(psxRegisters, previousCycles) == 536);
static_assert(offsetof(psxRegisters, scheduleMask) == 544);
static_assert(offsetof(psxRegisters, spuInterrupt) == 548);
static_assert(offsetof(psxRegisters, scheduleTargets) == 552);
static_assert(offsetof(psxRegisters, lowestTarget) == 808);
static_assert(offsetof(psxRegisters, muldivReady) == 816);
static_assert(offsetof(psxRegisters, gteReady) == 824);
static_assert(offsetof(psxRegisters, iCacheAddr) == 832);
static_assert(offsetof(psxRegisters, iCacheCode) == 832 + 0x1000);
static_assert(sizeof(psxRegisters) == 832 + 0x2000);

// R3000A Instruction Macros
#define _PC_ PCSX::g_emulator->m_cpu->m_regs.pc  // The next PC to be executed

#define _fOp_(code) ((code >> 26))           // The opcode part of the instruction register
#define _fFunct_(code) ((code) & 0x3F)       // The funct part of the instruction register
#define _fRd_(code) ((code >> 11) & 0x1F)    // The rd part of the instruction register
#define _fRt_(code) ((code >> 16) & 0x1F)    // The rt part of the instruction register
#define _fRs_(code) ((code >> 21) & 0x1F)    // The rs part of the instruction register
#define _fSa_(code) ((code >> 6) & 0x1F)     // The sa part of the instruction register
#define _fIm_(code) ((uint16_t)code)         // The immediate part of the instruction register
#define _fTarget_(code) (code & 0x03ffffff)  // The target part of the instruction register

#define _fImm_(code) ((int16_t)code)   // sign-extended immediate
#define _fImmU_(code) (code & 0xffff)  // zero-extended immediate
#define _fImmLU_(code) (code << 16)    // LUI

#define _Op_ _fOp_(PCSX::g_emulator->m_cpu->m_regs.code)
#define _Funct_ _fFunct_(PCSX::g_emulator->m_cpu->m_regs.code)
#define _Rd_ _fRd_(PCSX::g_emulator->m_cpu->m_regs.code)
#define _Rt_ _fRt_(PCSX::g_emulator->m_cpu->m_regs.code)
#define _Rs_ _fRs_(PCSX::g_emulator->m_cpu->m_regs.code)
#define _Sa_ _fSa_(PCSX::g_emulator->m_cpu->m_regs.code)
#define _Im_ _fIm_(PCSX::g_emulator->m_cpu->m_regs.code)
#define _Target_ _fTarget_(PCSX::g_emulator->m_cpu->m_regs.code)

#define _Imm_ _fImm_(PCSX::g_emulator->m_cpu->m_regs.code)
#define _ImmU_ _fImmU_(PCSX::g_emulator->m_cpu->m_regs.code)
#define _ImmLU_ _fImmLU_(PCSX::g_emulator->m_cpu->m_regs.code)

#define _rRs_ PCSX::g_emulator->m_cpu->m_regs.GPR.r[_Rs_]  // Rs register
#define _rRt_ PCSX::g_emulator->m_cpu->m_regs.GPR.r[_Rt_]  // Rt register
#define _rRd_ PCSX::g_emulator->m_cpu->m_regs.GPR.r[_Rd_]  // Rd register

#define _c2dRs_ PCSX::g_emulator->m_cpu->m_regs.CP2D.r[_Rs_]  // Rs cop2 data register
#define _c2dRt_ PCSX::g_emulator->m_cpu->m_regs.CP2D.r[_Rt_]  // Rt cop2 data register
#define _c2dRd_ PCSX::g_emulator->m_cpu->m_regs.CP2D.r[_Rd_]  // Rd cop2 data register

#define _rHi_ PCSX::g_emulator->m_cpu->m_regs.GPR.n.hi  // The HI register
#define _rLo_ PCSX::g_emulator->m_cpu->m_regs.GPR.n.lo  // The LO register

#define _JumpTarget_ ((_Target_ * 4) + (_PC_ & 0xf0000000))  // Calculates the target during a jump instruction
#define _BranchTarget_ ((int16_t)_Im_ * 4 + _PC_)            // Calculates the target during a branch instruction

class R3000Acpu {
  public:
    virtual ~R3000Acpu() { m_pcdrvFiles.destroyAll(); };
    R3000Acpu() {
        for (unsigned i = 0; i < 65536; i++) {
            m_availableFDs.push_back(i);
        }
    }
    virtual bool Init() { return false; }
    virtual void Execute() = 0; /* executes up to a debug break */

    enum class RunUntilResult {
        Reached,     /* pc landed on stopPC */
        OutOfCycles, /* the budget ran out first */
        Exception,   /* the guest took an exception */
        Unsupported, /* this cpu can't do it */
        Reentered,   /* called from inside another RunUntil, or from inside an instruction */
    };
    /* Runs until pc reaches stopPC, the cycle budget is spent, or an exception is taken.
       Unlike Execute(), this doesn't run branchTest(), so counters, scheduled interrupts
       and the audio-driven frame throttle are all inert for the duration - the caller gets
       the cpu on its own, with no wall clock attached. Only the interpreter implements it;
       the recompilers can't stop on an arbitrary pc, since they emit no per-instruction
       checks and linked blocks jump straight past the dispatcher. */
    virtual RunUntilResult RunUntil(uint32_t stopPC, uint64_t cycleBudget) { return RunUntilResult::Unsupported; }

    /* Runs from the current registers for at least cycleBudget cycles and hands everything back as
       the guest left it, which is what makes the same program resumable by a later slice. Unlike
       RunUntil nothing is saved or restored. The slice only ends at a clean boundary: no delay slot,
       no load in flight, and the multiplier and GTE idle, since that bookkeeping lives in the cpu
       object and a caller swapping register files between slices can't carry it along. */
    enum class RunSliceResult {
        Cycles,         /* the budget ran out */
        Stopped,        /* stopSlice() was called */
        Unsupported,    /* this cpu can't do it */
        Reentered,      /* called from inside another RunUntil or RunSlice, or an instruction */
        Unclean,        /* the guest never reached a clean boundary */
        FetchViolation, /* sandboxed, the next instruction is outside RAM; it didn't run */
    };
    /* clean is set when the slice ended at a clean boundary. It is false only after a FetchViolation
       on a branch's delay slot, where that branch is still pending in the cpu object: the program
       can only resume on this same cpu, a caller swapping register files has to restart it. */
    virtual RunSliceResult RunSlice(uint64_t cycleBudget, bool sandbox, uint64_t &spent, uint64_t &violations,
                                    bool &clean) {
        clean = true;
        return RunSliceResult::Unsupported;
    }
    // True inside RunUntil and RunSlice, which run guest code at the caller's request, not in real time.
    bool isRunningOnDemand() const { return m_inRunUntil; }
    // Asks the running RunSlice to end at its next clean boundary. A no-op outside one.
    void stopSlice() {
        if (m_inRunSlice) m_stopSlice = true;
    }

    virtual void Clear(uint32_t Addr, uint32_t Size) = 0;
    virtual void Shutdown() = 0;
    virtual void SetPGXPMode(uint32_t pgxpMode) = 0;
    virtual bool Implemented() = 0;
    // The host code a recompiler made, for the GUI dynarec disassembly widget: its parts, and how far each is from the
    // start of the buffer, since jumps go from one to another.
    struct HostCode {
        std::span<const uint8_t> code;
        uint64_t offset;
    };
    virtual std::vector<HostCode> getHostCode() { return {}; }

    // What runs the guest's code right now.
    virtual const std::string &getName() { return m_name; }

    std::map<uint32_t, std::string> m_symbols;

    std::pair<const uint32_t, std::string> *findContainingSymbol(uint32_t addr);
    static const std::pair<const uint32_t, std::string> *findContainingSymbol(
        const std::map<uint32_t, std::string> &symbols, uint32_t addr);
    std::string *getSymbolAt(uint32_t addr);

    static int psxInit();
    virtual bool isDynarec() = 0;
    // Whether this is the cpu to run with SettingDynarec set to that.
    virtual bool fitsSetting(bool dynarec) { return isDynarec() == dynarec; }
    void psxReset();
    void psxShutdown();

    enum class Exception : uint32_t {
        Interrupt = 0,
        LoadAddressError = 4,
        StoreAddressError = 5,
        InstructionBusError = 6,
        DataBusError = 7,
        Syscall = 8,
        Break = 9,
        ReservedInstruction = 10,
        CoprocessorUnusable = 11,
        ArithmeticOverflow = 12,
    };
    bool exception(Exception e, bool bd, bool cop0 = false) {
        return exception(static_cast<std::underlying_type<Exception>::type>(e) << 2, bd, cop0);
    }
    virtual bool exception(uint32_t code, bool bd, bool cop0 = false);
    void slotException(uint32_t code, uint32_t branch, uint32_t next);
    static constexpr uint32_t c_causeBD = 0x80000000;
    static constexpr uint32_t c_causeBT = 0x40000000;
    uint32_t exceptionCE(Exception e) const;
    bool targetsNextInstruction(uint32_t branch) const;
    void branchTest();
    // True while compiled code is in the middle of a block. It would write its registers and its next PC over those of
    // a reset, and go on in what the reset freed, so the reset has to wait until Execute() has returned.
    virtual bool insideCompiledBlock() const { return false; }
    // Whether the guest has its COP0 breakpoints on. Same test as in Debug::checkBP: TR and DE set, plus kernel or
    // user mode enabled.
    static constexpr bool cop0Armed(uint32_t dcic) {
        return ((dcic & 0x80800000) == 0x80800000) && (dcic & 0x60000000);
    }
    bool cop0Armed() const { return cop0Armed(m_regs.CP0.n.DCIC); }

  protected:
    // Held by what the recompilers call between two blocks and which can run a listener.
    struct BetweenBlocks {
        explicit BetweenBlocks(R3000Acpu &cpu) : flag(cpu.m_betweenBlocks), previous(flag) { flag = true; }
        ~BetweenBlocks() { flag = previous; }
        bool &flag;
        const bool previous;
    };
    bool m_betweenBlocks = false;
    // Called by the recompilers right after a guest's write to DCIC, as the last thing in the block. They don't have
    // the COP0 breakpoints, so Execute() returns, for Emulator::backendSwapReady() to see.
    static void leaveIfCop0Armed(R3000Acpu *that) {
        if (that->cop0Armed()) that->m_frameDone = true;
    }

  private:
    void branchTestEvents();

  public:
    void psxSetPGXPMode(uint32_t pgxpMode);

    void schedule(Schedule s_, uint32_t eCycle) {
        unsigned s = static_cast<unsigned>(s_);
        const uint64_t cycle = m_regs.cycle;
        uint64_t target = cycle + uint64_t(double(eCycle) * m_scheduleScales[s]);
        m_regs.scheduleMask |= (1 << s);
        m_regs.scheduleTargets[s] = target;
        int64_t lowest = m_regs.lowestTarget - cycle;
        int64_t maybeNewLowest = target - cycle;
        if (maybeNewLowest < lowest) m_regs.lowestTarget = target;
    }

    void unschedule(Schedule s_) {
        unsigned s = static_cast<unsigned>(s_);
        m_regs.scheduleMask &= ~(1 << s);
    }

    bool isScheduled(Schedule s_) {
        unsigned s = static_cast<unsigned>(s_);
        return (m_regs.scheduleMask & (1 << s)) != 0;
    }

    // How a COP0 opcode decodes. With bit 25 set only bits 0-4 count, and otherwise only the rs field. The commands
    // of the TLB, which the PS1 doesn't have, are reserved, and so are CFC0 and CTC0, and MFC0 and MTC0 for the TLB's
    // registers. What is left does nothing, and needs no SR.CU0 for it: moves with registers 16 to 31 too.
    enum class COP0Op { MFC0, MTC0, RFE, BCz, Reserved, Nothing };
    static constexpr COP0Op decodeCOP0(uint32_t code) {
        if (code & 0x02000000) {
            switch (code & 0x1f) {
                case 0x01:
                case 0x02:
                case 0x06:
                case 0x08:
                    return COP0Op::Reserved;
                case 0x10:
                    return COP0Op::RFE;
            }
            return COP0Op::Nothing;
        }
        if (isBCz(code)) return COP0Op::BCz;
        const unsigned op = (code >> 21) & 0x1f;
        if ((op == 2) || (op == 6)) return COP0Op::Reserved;
        if ((op != 0) && (op != 4)) return COP0Op::Nothing;
        const unsigned reg = (code >> 11) & 0x1f;
        if (reg >= 16) return COP0Op::Nothing;
        if ((reg <= 2) || (reg == 4) || (reg == 10)) return COP0Op::Reserved;
        return op == 0 ? COP0Op::MFC0 : COP0Op::MTC0;
    }
    // Whether a coprocessor opcode is a branch: 8 or 0Ch in the rs field.
    static constexpr bool isBCz(uint32_t code) { return ((code >> 21) & 0x1b) == 8; }
    // Whether a COP2 opcode is MFC2, CFC2, MTC2 or CTC2. Bits 0-10 are ignored, and the odd rs values do nothing.
    static constexpr bool isGTEMove(uint32_t code) { return ((code >> 21) & 0x19) == 0; }

    // GTE command execution time, indexed by the command's function field.
    // Zero for the function codes that aren't documented commands.
    static uint32_t gteLatency(uint32_t funct) {
        static constexpr uint8_t latencies[64] = {
            0,  15, 0, 0,  0,  0, 8,  0, 0, 0, 0,  0,  6,  0, 0,  0,   // 00
            8,  8,  8, 19, 13, 0, 44, 0, 0, 0, 0,  17, 11, 0, 14, 0,   // 10
            30, 0,  0, 0,  0,  0, 0,  0, 5, 8, 17, 0,  0,  5, 6,  0,   // 20
            23, 0,  0, 0,  0,  0, 0,  0, 0, 0, 0,  0,  0,  5, 5,  39,  // 30
        };
        return latencies[funct & 0x3f];
    }
    // Called when a GTE command issues, after the cycle counter was advanced
    // for it. A new command waits for the previous one to finish.
    void gteStart(uint32_t latency) {
        gteStall();
        m_regs.gteReady = m_regs.cycle + latency + m_issueCycles;
    }
    // Called by mfc2, cfc2 and swc2, which wait for a running command to
    // finish whichever register they access. mtc2, ctc2 and lwc2 don't wait.
    void gteStall() {
        if (m_regs.cycle < m_regs.gteReady) m_regs.cycle = m_regs.gteReady;
    }

    // Multiplier and divider result latency. A multiply takes 6, 9 or 13 cycles
    // depending on the magnitude of rs only; a divide always takes 36.
    static uint32_t multLatency(uint32_t rs, bool isSigned) {
        if (isSigned && (int32_t(rs) < 0)) rs = ~rs;
        if (rs < 0x800) return 6;
        if (rs < 0x100000) return 9;
        return 13;
    }
    static constexpr uint32_t c_divLatency = 36;
    // Called when a mul/div issues, after the cycle counter was advanced for it.
    // The result can be read by an instruction issuing latency cycles later.
    // A mul/div issued while the unit is busy does not wait: it replaces the
    // running operation.
    void muldivStart(uint32_t latency) { m_regs.muldivReady = m_regs.cycle + latency + m_issueCycles; }
    // Called when hi/lo is read: waits for the running operation to complete.
    void muldivStall() {
        if (m_regs.cycle < m_regs.muldivReady) m_regs.cycle = m_regs.muldivReady;
    }
    // Called by mthi/mtlo, which abort a running multiply and leave the other
    // register partially computed; the partial value is not modelled. A
    // running divide is cancelled the same way, which hasn't been measured.
    void muldivCancel() { m_regs.muldivReady = 0; }

    // Set by a guest load or store which takes a data bus error: see Memory::takeBusError
    bool m_busErrorTaken = false;
    psxRegisters m_regs;
    // Cycles charged for an instruction, and on top of it for a memory access from Memory.
    uint32_t m_issueCycles = PCSX::Emulator::BIAS;
    uint32_t m_accessCycles = 1;
    // Words the last i-cache miss fetched, and the address it missed on.
    uint32_t m_fillWords = 0;
    uint32_t m_fillPC = 0;
    float m_scheduleScales[static_cast<unsigned>(Schedule::SIOTX) + 1] = {1.0f, 1.0f, 1.0f, 1.0f, 1.0f, 1.0f, 1.0f,
                                                                          1.0f, 1.0f, 1.0f, 1.0f, 1.0f, 1.0f, 1.0f};
    bool m_shellStarted = false;
    // Set by Emulator::dispatchVSync(), consumed by hasToRun(), or by the
    // recompilers as their Execute() returns. It makes Execute()
    // RETURN once per emulated frame rather than only when the emulator is
    // paused. Frames were always rendered on this boundary - what was missing
    // is control coming back to the caller on it, which is what an
    // emscripten_set_main_loop callback has to do so the browser can run its
    // own event loop between frames.
    bool m_frameDone = false;

    virtual void Reset() {
        invalidateCache();
        m_regs.scheduleMask = 0;
        m_gtePendingCount = 0;
    }
    static constexpr uint32_t c_noFetch = 1;
    uint32_t m_faultedFetch = c_noFetch;  // address of the last fetch that raised a bus error, see fetchFaulted
    uint32_t m_codeBeforeFault = 0;       // the opcode that ran before it, whose bits 26-27 are in Cause.CE

    bool m_inISR = false;
    bool m_inRunUntil = false;
    bool m_inRunSlice = false;
    bool m_stopSlice = false;

    // Guest-registered stack bounds, set through the guest command port and
    // checked by the interpreter each time $sp changes value.
    struct StackBounds {
        uint32_t low = 0;
        uint32_t high = 0;
        // $sp as of the last check; only a change against it is checked.
        uint32_t lastSP = 0;
        bool active = false;
    };
    StackBounds m_stackBounds;
    static constexpr int c_stackBoundsExitCode = 251;
    // Low and high both zero clears the bounds. Constant time, no allocation:
    // guests issue this on every context switch.
    void setStackBounds(uint32_t low, uint32_t high) {
        m_stackBounds.low = low;
        m_stackBounds.high = high;
        m_stackBounds.lastSP = m_regs.GPR.n.sp;
        m_stackBounds.active = (low != 0) || (high != 0);
    }
    void clearStackBounds() { m_stackBounds = {}; }
    // Called with $sp already updated; pc is the instruction that moved it.
    [[gnu::cold]] void stackBoundsViolation(uint32_t pc, uint32_t sp);
    // Called on a $sp change that stayed inside the bounds, when an allocator has
    // registered its metadata through pcsx_registerHeapMetadata. Returns true and
    // stops like stackBoundsViolation when that allocator has handed out memory
    // inside the bounds.
    bool checkHeapAgainstStack(uint32_t pc);
    bool m_nextIsDelaySlot = false;
    bool m_inDelaySlot = false;
    // The next instruction is the delay slot of the branch at m_nextSlotBranchPC, taken or not.
    // Only the interpreter sets these.
    bool m_nextIsBranchSlot = false;
    uint32_t m_nextSlotBranchPC = 0;
    struct DelayedLoadInfo {
        uint32_t index = 0;
        uint32_t value = 0;
        uint32_t mask = 0;
        uint32_t pcValue = 0;
        bool active = false;
        bool pcActive = false;
        bool fromLink = false;
    };
    std::array<DelayedLoadInfo, 2> m_delayedLoadInfo;
    unsigned m_currentDelayedLoad = 0;
    // GTE register writes not yet visible to the GTE, oldest first.
    struct GTEPendingWrite {
        uint32_t value;
        uint32_t reg;
        bool ctrl;
        uint32_t countdown;
    };
    GTEPendingWrite m_gtePending[3] = {};
    uint32_t m_gtePendingCount = 0;
    // Lands a write through GTE::MTC2 / GTE::CTC2.
    void gteCommit(const GTEPendingWrite &w);
    void gteCommitOldest() {
        gteCommit(m_gtePending[0]);
        for (unsigned i = 1; i < m_gtePendingCount; i++) m_gtePending[i - 1] = m_gtePending[i];
        m_gtePendingCount--;
    }
    // Runs after each instruction.
    void gteTickWrites() {
        for (unsigned i = 0; i < m_gtePendingCount; i++) m_gtePending[i].countdown--;
        while (m_gtePendingCount && m_gtePending[0].countdown == 0) gteCommitOldest();
    }
    // Adds a write after the ones in flight.
    void gteQueueWrite(const GTEPendingWrite &w) {
        if (m_gtePendingCount == 3) gteCommitOldest();
        m_gtePending[m_gtePendingCount++] = w;
    }
    // Runs a GTE command with the writes in m_gtePending, which it empties. execute runs the
    // command itself on the registers as the command reads them.
    void gteRunCommand(uint32_t code, void (*execute)(R3000Acpu *cpu, uint32_t code));
    template <typename T = uint32_t>
    T &delayedLoadRef(unsigned reg, uint32_t mask = 0) {
        if (reg >= 32) abort();
        auto &delayedLoad = m_delayedLoadInfo[m_currentDelayedLoad];
        delayedLoad.active = true;
        delayedLoad.index = reg;
        delayedLoad.mask = mask;
        return reinterpret_cast<T &>(delayedLoad.value);
    }
    void delayedLoad(unsigned reg, uint32_t value, uint32_t mask = 0) {
        auto &ref = delayedLoadRef(reg, mask);
        ref = value;
    }
    // Moves pc from outside the instruction stream. Paused in a delay slot, the branch is
    // still pending and would take the instruction at the new pc as its delay slot, then
    // jump to its own target anyway.
    void setPC(uint32_t value) {
        m_regs.pc.raw() = value;
        m_nextIsDelaySlot = false;
        m_inDelaySlot = false;
        m_nextIsBranchSlot = false;
        for (auto &delayedLoad : m_delayedLoadInfo) {
            delayedLoad.pcActive = false;
            delayedLoad.fromLink = false;
        }
    }
    // Writes a register from outside the instruction stream. Paused right after a load, the
    // loaded value is still pending and would land over the new one on the next step.
    void setGPR(unsigned index, uint32_t value) {
        if (index >= 34) return;
        m_regs.GPR.r[index] = index == 0 ? 0 : value;
        for (auto &delayedLoad : m_delayedLoadInfo) {
            if (delayedLoad.index == index) delayedLoad.active = false;
        }
    }
    void delayedPCLoad(uint32_t value, bool fromLink) {
        auto &delayedLoad = m_delayedLoadInfo[m_currentDelayedLoad];
        delayedLoad.pcActive = true;
        delayedLoad.pcValue = value;
        delayedLoad.fromLink = fromLink;
    }
    void flushCurrentDelayedLoad() {
        auto &delayedLoad = m_delayedLoadInfo[m_currentDelayedLoad];
        if (delayedLoad.active) {
            uint32_t reg = m_regs.GPR.r[delayedLoad.index];
            reg &= delayedLoad.mask;
            reg |= delayedLoad.value;
            m_regs.GPR.r[delayedLoad.index] = reg;
            delayedLoad.active = false;
        }
    }
    // Completes the loads still on their way to a register, between two instructions.
    virtual void landDelayedLoads() {
        m_currentDelayedLoad ^= 1;
        flushCurrentDelayedLoad();
        m_currentDelayedLoad ^= 1;
        flushCurrentDelayedLoad();
    }
    // A save state holds the load in flight the way the interpreter keeps it, in m_delayedLoadInfo. Compiled code uses
    // those fields for its own values, so a recompiler moves the load there only while a state is taken, and back out
    // after one was put into it. A state the recompilers saved before they did this has leftovers there: not
    // meaningful.
    virtual void exportDelayedLoad() {}
    virtual void importDelayedLoad(bool meaningful) {}

  protected:
    R3000Acpu(const std::string &name) : m_name(name) {}
    static inline const uint32_t MASKS[7] = {0, 0xffffff, 0xffff, 0xff, 0xff000000, 0xffff0000, 0xffffff00};
    static inline const uint32_t LWL_MASK[4] = {0xffffff, 0xffff, 0xff, 0};
    static inline const uint32_t LWL_MASK_INDEX[4] = {1, 2, 3, 0};
    static inline const uint32_t LWL_SHIFT[4] = {24, 16, 8, 0};
    static inline const uint32_t LWR_MASK[4] = {0, 0xff000000, 0xffff0000, 0xffffff00};
    static inline const uint32_t LWR_MASK_INDEX[4] = {0, 4, 5, 6};
    static inline const uint32_t LWR_SHIFT[4] = {0, 8, 16, 24};
    static inline const uint32_t SWL_MASK[4] = {0xffffff00, 0xffff0000, 0xff000000, 0};
    static inline const uint32_t SWL_SHIFT[4] = {24, 16, 8, 0};
    static inline const uint32_t SWR_MASK[4] = {0, 0xff, 0xffff, 0xffffff};
    static inline const uint32_t SWR_SHIFT[4] = {0, 8, 16, 24};
    inline bool hasToRun() {
        if (!m_shellStarted) {
            uint32_t &pc = m_regs.pc.raw();
            if (pc == 0x80030000) {
                m_shellStarted = true;
                g_system->m_eventBus->signal(Events::ExecutionFlow::ShellReached{});
            }
        }
        // Consumed HERE, on the way out, rather than anywhere that runs every
        // call: hasToRun() is evaluated once per block - roughly every fifty
        // instructions and around jumps, on the interpreter and both dynarecs
        // alike - so clearing it on entry would wipe it microseconds after
        // vsync() set it and the loop would never see it.
        if (m_frameDone) {
            m_frameDone = false;
            return false;
        }
        return g_system->running();
    }
    void processA0KernelCall(uint32_t call);
    void processB0KernelCall(uint32_t call);
    void logA0KernelCall(uint32_t call);
    void logB0KernelCall(uint32_t call);
    void logC0KernelCall(uint32_t call);

  public:
    template <bool checkPC = true>
    inline void InterceptBIOS(uint32_t currentPC) {
        const uint32_t pc = currentPC & g_emulator->getRamMask();

        if constexpr (checkPC) {
            const uint32_t base = (currentPC >> 20) & 0xffc;
            if ((base != 0x000) && (base != 0x800) && (base != 0xa00)) return;
        }

        auto r = m_regs.GPR.n;

        // Intercepts write, puts, putc, and putchar.
        // The BIOS doesn't have the TTY output set up by default,
        // so this hack enables us to properly display printfs. However,
        // sometimes, games will fully redirect printf's output, so it
        // will stop calling putchar. We'd need to also intercept
        // printf, but interpreting it is awful. The hope is it'd
        // eventually call one of these 4 functions.
        const uint32_t call = r.t1 & 0xff;
        switch (pc) {
            case 0xa0:
                processA0KernelCall(call);
                break;
            case 0xb0:
                processB0KernelCall(call);
                break;
        }

        if (g_emulator->settings.get<Emulator::SettingDebugSettings>().get<Emulator::DebugSettings::KernelLog>()) {
            switch (pc) {
                case 0xa0:
                    logA0KernelCall(call);
                    break;
                case 0xb0:
                    logB0KernelCall(call);
                    break;
                case 0xc0:
                    logC0KernelCall(call);
                    break;
            }
        }
    }

    /*
Formula One 2001
- Use old CPU cache code when the RAM location is
  updated with new code (affects in-game racing)
*/

    virtual void invalidateCache() {
        memset(m_regs.iCacheAddr, 0xff, sizeof(m_regs.iCacheAddr));
        memset(m_regs.iCacheCode, 0xff, sizeof(m_regs.iCacheCode));
        memset(m_iCacheKnown, 0, sizeof(m_iCacheKnown));
    }

    // Forgets the accesses the bus timing model has under way. A snapshot doesn't hold them, so taking a
    // rewind checkpoint does this too: the run that goes on then takes the same cycles as a replay from it.
    virtual void dropTimingState() {}

    /* The i-cache is 256 lines of four words. Each line has one tag holding the physical page
       (bits 31-12) of the code it caches and a valid bit per word (bits 3-0); the tag sits in the
       first word of the line's slot in iCacheAddr, the other three are unused. A fetch hits when
       the page matches and the word is valid. A miss on another page replaces the tag and clears
       every valid bit. The refill runs from the missed word to the end of the line, or to the end
       of its two-word half when BIU_CONFIG.IBLKSZ (bit 8) is clear, and sets the valid bits of the
       words it fetched. A fill entered at word 0 with the tag matching and some words invalid is
       a full-line refill, as the nugget tests/cpu/icache suite measures; a tag-matching miss at words
       1 to 3 refills from that word on, which is the same rule and is not measured on its own. Code in
       the BIOS ROM is cached too, one word per fetch: a jump and its delay slot leave two valid words
       (rom_is_cached in the same suite, SCPH-1000, 5501 and 7001). */
    static constexpr uint32_t c_iCachePageMask = 0x1ffff000;
    uint32_t *iCacheTag(uint32_t addr) { return reinterpret_cast<uint32_t *>(m_regs.iCacheAddr) + (addr & 0xff0) / 4; }
    // Which code each line holds, for whoever compiles code that has to know, see WasmJit::known(), or 0.
    // Everything that changes a line while the guest runs sets it to 0.
    uint32_t &iCacheKnown(uint32_t addr) { return m_iCacheKnown[(addr >> 4) & 0xff]; }
    uint32_t *iCacheLine(uint32_t addr) { return reinterpret_cast<uint32_t *>(m_regs.iCacheCode) + (addr & 0xff0) / 4; }

    // The BIOS ROM through KUSEG or KSEG0. KSEG1 is not cached.
    static bool isCachedROM(uint32_t pc) { return (pc & 0x7ff80000) == 0x1fc00000; }

    inline uint32_t readICache(uint32_t pc) {
        uint32_t pcBank = pc >> 24;

        const bool rom = isCachedROM(pc);
        if (pcBank == 0x00 || pcBank == 0x80 || rom) {
            uint32_t *tagPtr = iCacheTag(pc);
            uint32_t *line = iCacheLine(pc);
            const uint32_t word = (pc >> 2) & 3;
            const uint32_t page = pc & c_iCachePageMask;
            uint32_t tag = SWAP_LE32(*tagPtr);
            if ((tag & ~0xfff) != page) {
                tag = page;
            } else if (tag & (1 << word)) {
                return SWAP_LE32(line[word]);
            }
            const uint32_t last = rom ? word : (g_emulator->m_mem->getBIU() & 0x100) ? 3 : (word | 1);
            const uint32_t base = pc & ~0xf;
            m_fillWords = last - word + 1;
            m_fillPC = pc;
            for (uint32_t w = word; w <= last; w++) {
                const uint32_t opcode = g_emulator->m_mem->read32(base + w * 4, Memory::ReadType::Instr);
                if (m_faultedFetch == pc) [[unlikely]]
                    return opcode;  // the line keeps what it has
                line[w] = SWAP_LE32(opcode);
                tag |= 1 << w;
            }
            *tagPtr = SWAP_LE32(tag);
            iCacheKnown(pc) = 0;
            return SWAP_LE32(line[word]);
        }

        // default
        return g_emulator->m_mem->read32(pc, Memory::ReadType::Instr);
    }
    // The memory map calls this for a fetch that raises a bus error, which then reads a reserved opcode. That way the
    // interpreter only has to ask when it runs one.
    void fetchFaulted(uint32_t address) {
        m_faultedFetch = address;
        m_codeBeforeFault = m_regs.code;
    }

    // The PC is not word aligned: raises the address error of its fetch.
    void misalignedFetch(bool bd) {
        const uint32_t pc = m_regs.pc;
        landDelayedLoads();
        g_system->log(LogClass::CPU, _("Jump to unaligned address 0x%08x\n"), pc);
        m_regs.CP0.n.BadVAddr = pc;
        exception(Exception::LoadAddressError, bd);
    }
    // For the recompilers, when there is nothing to compile at the PC. Raises the exception of running it, or returns
    // false if it is code after all.
    bool failedFetch();

    /* A load or store isolated by COP0 SR.IsC with BIU_CONFIG.IS1 set reaches the i-cache instead
       of memory. With BIU_CONFIG.TAG (bit 2) set it reaches the line's tag: a store of any width sets
       the tag to the store address' page and the low four bits of the data, and a load returns the
       valid bits with bit 4 set when the tag's page matches the load address' page, every other bit
       reading 0. A store through KSEG1 writes the tag too, but no KSEG0 load matches the page it
       leaves, so the tag keeps address bit 29 and no cached fetch matches it either. Without TAG an
       access of any width reaches the addressed code word and leaves the valid bits alone, a store
       writing the whole register (nugget tests/cpu/bcc-store and isc-bus have the measurements). */
    static constexpr uint32_t c_iCacheIsolatedPageMask = 0x3ffff000;
    uint32_t readICacheIsolated(uint32_t addr, bool tagMode) {
        if (!tagMode) return SWAP_LE32(iCacheLine(addr)[(addr >> 2) & 3]);
        const uint32_t tag = SWAP_LE32(*iCacheTag(addr));
        const uint32_t match = (tag & ~0xfff) == (addr & c_iCachePageMask) ? 0x10 : 0;
        return match | (tag & 0xf);
    }
    void writeICacheIsolated(uint32_t addr, uint32_t value, bool tagMode) {
        iCacheKnown(addr) = 0;
        if (tagMode) {
            *iCacheTag(addr) = SWAP_LE32((addr & c_iCacheIsolatedPageMask) | (value & 0xf));
        } else {
            iCacheLine(addr)[(addr >> 2) & 3] = SWAP_LE32(value);
        }
    }

    /* Save states from before the per-line tag kept an address per word. Word 0 of a line held the
       line's address once all four words were fetched, 0xff once DMA had dropped the line, or
       0xffffffff. Keep the filled lines and their code, drop the rest. */
    void convertLegacyICache() {
        uint32_t *tags = reinterpret_cast<uint32_t *>(m_regs.iCacheAddr);
        for (unsigned line = 0; line < 256; line++) {
            const uint32_t old = SWAP_LE32(tags[line * 4]);
            const uint32_t tag = (old & 0xf) == 0 ? (old & c_iCachePageMask) | 0xf : 0xffffffff;
            for (unsigned w = 0; w < 4; w++) tags[line * 4 + w] = SWAP_LE32(w == 0 ? tag : 0xffffffff);
        }
    }

    // A CPU store reached RAM. The i-cache ignores stores; a recompiler drops the blocks it built
    // from that word.
    virtual void ClearStore(uint32_t addr) { Clear(addr, 1); }
    // The guest set BIU_CONFIG up for cache maintenance. The recompilers do not
    // run code through the i-cache model and drop all their blocks here instead.
    virtual void biuCacheFlush() { invalidateCache(); }
    // A DMA has started that keeps the bus from the CPU for so many cycles.
    virtual void startDMA(uint32_t cycles) {}

  private:
    const std::string m_name;

    struct PCdrvFile;
    typedef Intrusive::HashTable<uint32_t, PCdrvFile> PCdrvFiles;
    struct PCdrvFile : public IO<File>, public PCdrvFiles::Node {
        PCdrvFile(const std::filesystem::path &filename) : IO<File>(new PosixFile(filename)) {}
        PCdrvFile(const std::filesystem::path &filename, FileOps::ReadWrite)
            : IO<File>(new PosixFile(filename, FileOps::READWRITE)) {}
        PCdrvFile(const std::filesystem::path &filename, FileOps::Truncate)
            : IO<File>(new PosixFile(filename, FileOps::TRUNCATE)) {}
        PCdrvFile(const std::filesystem::path &filename, FileOps::Create)
            : IO<File>(new PosixFile(filename, FileOps::CREATE)) {}
        // A TCP stream (tcp://host:port), the networking probe (probe:net), or a read-only
        // buffer the host fills (args://, about://). None is a real file: they are not saved
        // in save states. lseek fails on the first two; a buffer reads to 0 at its end.
        // A member of the archive PCdrv is in reads as a buffer does, and is saved as a file is.
        enum class Kind { File, Socket, Probe, Buffer, Member };
        PCdrvFile(IO<File> file, Kind kind) : IO<File>(std::move(file)), m_kind(kind) {}
        virtual ~PCdrvFile();
        bool isBuffer() const { return (m_kind == Kind::Buffer) || (m_kind == Kind::Member); }
        bool refusesWrite() {
            if ((m_kind == Kind::Probe) || isBuffer()) return true;
            return (m_kind == Kind::Socket) && (*this)->failed();
        }
        std::string m_relativeFilename;
        const Kind m_kind = Kind::File;
    };
    PCdrvFiles m_pcdrvFiles;
    std::list<uint16_t> m_availableFDs;
    // What the PCdrv directory is, looked at once until everything gets closed: listing an archive for each file
    // opened takes long, and every file in it is read through the same one here.
    struct PCdrvArchive {
        std::filesystem::path base;
        std::optional<ArchiveDirectory> directory;  // nothing when it isn't in an archive
    };
    std::optional<PCdrvArchive> m_pcdrvArchive;
    // nullptr when the PCdrv directory isn't in an archive.
    PCdrvFile *openPCdrvMember(const std::string &filename, bool writable);
    // PCopen and PCread on network names. Both set v0 and v1.
    void pcdrvOpenNet(const std::string &filename);
    void pcdrvReadNet(PCdrvFile &file, IO<File> &memFile);

  public:
    // Replacing the running cpu, see Emulator::applyPendingBackendSwap(). release() takes everything
    // the machine or the user put in this cpu, and adopt() hands it to a new one, after its Init().
    // A new member that has to outlive the cpu goes in here.
    struct Handoff {
        ~Handoff() { pcdrvFiles.destroyAll(); }
        psxRegisters regs = {};
        std::map<uint32_t, std::string> symbols;
        float scheduleScales[static_cast<unsigned>(Schedule::SPUIRQ) + 1] = {};
        bool shellStarted = false;
        bool frameDone = false;
        bool inISR = false;
        StackBounds stackBounds;
        std::array<DelayedLoadInfo, 2> delayedLoadInfo;
        unsigned currentDelayedLoad = 0;
        std::array<GTEPendingWrite, 3> gtePending;
        uint32_t gtePendingCount = 0;
        PCdrvFiles pcdrvFiles;
        std::list<uint16_t> availableFDs;
        std::optional<PCdrvArchive> pcdrvArchive;
    };
    std::unique_ptr<Handoff> release();
    void adopt(std::unique_ptr<Handoff> &&handoff);
    // Whether another cpu can take over at this point. Not while RunUntil() or RunSlice() is on the
    // stack. Not while the branch before the next instruction has yet to jump: the recompilers run a
    // branch and its delay slot as one.
    bool canRelease() const {
        return !m_inRunUntil && !m_nextIsDelaySlot && !m_nextIsBranchSlot && !m_delayedLoadInfo[0].pcActive &&
               !m_delayedLoadInfo[1].pcActive;
    }

    // A cpu is built in the storage of the last one deleted, so that m_regs keeps its address when
    // one replaces another: Lua scripts hold on to PCSX.getRegisters().
    static constexpr size_t c_storageSize = 64 * 1024;
    static constexpr std::align_val_t c_storageAlignment{64};
    static void *operator new(size_t size);
    static void operator delete(void *ptr);

    void closeAllPCdrvFiles() {
        m_pcdrvFiles.destroyAll();
        m_pcdrvArchive.reset();
        m_availableFDs.clear();
        for (unsigned i = 0; i < 65536; i++) {
            m_availableFDs.push_back(i);
        }
    }
    void listAllPCdrvFiles(std::function<void(uint16_t, std::filesystem::path, bool, size_t, size_t)> walker) {
        for (auto iter = m_pcdrvFiles.begin(); iter != m_pcdrvFiles.end(); iter++) {
            const bool member = iter->m_kind == PCdrvFile::Kind::Member;
            if (!member && (iter->m_kind != PCdrvFile::Kind::File)) continue;
            walker(iter->getKey(), iter->m_relativeFilename, (*iter)->writable(), (*iter)->rTell(),
                   member ? 0 : (*iter)->wTell());
        }
    }
    // A negative position means the end of the file.
    void restorePCdrvFile(const std::string &filename, uint16_t fd, bool writable, ssize_t readPosition,
                          ssize_t writePosition);

  protected:
    uint32_t m_iCacheKnown[256] = {};
};

class Cpus {
  public:
    static std::unique_ptr<R3000Acpu> Interpreted();
    static std::unique_ptr<R3000Acpu> DynaRec();

  private:
    static std::unique_ptr<R3000Acpu> getDynaRec();
    static std::unique_ptr<R3000Acpu> getInterpreted();
};

}  // namespace PCSX
