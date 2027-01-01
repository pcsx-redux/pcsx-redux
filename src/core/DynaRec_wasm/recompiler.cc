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
#include <bit>

#include "core/DynaRec_wasm/jit.h"
#include "core/psxinterpreter.h"
#include "core/sio.h"
#include "tracy/Tracy.hpp"

namespace {

using PCSX::WasmJit;

/* The CPU of the browser build. Hot code runs as WebAssembly, in fragments that WasmJit makes, and everything
   else runs in the interpreter this one is built on: code that isn't hot, or that the browser is still
   compiling, and the instructions fragments have no code for. While something is switched on that fragments leave
   out, the debugger for one, it is that interpreter and nothing else. */
class DynaRecCPU final : public InterpretedCPU {
  public:
    const std::string& getName() override {
        static const std::string c_name = "Dynarec (WebAssembly)";
        return m_compiledRuns && m_jit->works() ? c_name : InterpretedCPU::getName();
    }

  private:
    // isDynarec() stays false. It is asked by the debugger, the profiler and others that need an interpreter, and
    // there is one here.
    // It follows the setting by itself, see usable(). And it has to stay: the browser may be compiling for it.
    bool fitsSetting(bool dynarec) override { return true; }
    // Fragments charge the flat costs, so what is interpreted between them does too.
    bool takesBusTiming() override { return !PCSX::g_emulator->settings.get<PCSX::Emulator::SettingDynarec>().value; }
    void Execute() override;

    std::unique_ptr<WasmJit> m_jit;
    uint32_t m_value = 0;
    // The clock at which something is due between two blocks, or 0 if it takes more than the clock to tell.
    uint64_t m_due = 0;
    // The same from the current clock, for the fragments.
    int32_t m_limit = 0;
    void updateLimit();
    // Nothing but fragments ran since that was last worked out, so only the clock and the SPU's thread can have made
    // something due. A fragment that writes to a device clears it.
    bool m_clean = false;
    bool onlyClockCounts() const {
        return m_clean && m_regs.cycle < m_due && !m_regs.spuInterrupt.load(std::memory_order_relaxed);
    }
    // Fragments are what runs, or would if there were some.
    bool m_compiledRuns = false;
    // Memory holds other code than the fragment that ran was compiled from.
    bool m_codeChanged = false;
    void createJit();
    bool usable() const;
    bool atPlainInstruction() const;
    bool nothingDue() const;
    void refill(uint32_t pc);
    void execBlocks();
    void interpretBlock() { execBlock<false, false, false, true>(); }
    void finishInstruction();
    // What fragments call.
    static void leaveLoading(uint32_t reg, uint32_t value);
    static uint32_t leave(uint32_t exit, uint32_t spent, uint32_t load0, uint32_t load1, uint32_t taken,
                          uint32_t target, uint32_t lastCode);
    static uint32_t gteInstruction(uint32_t code, uint32_t value, uint32_t cycles, uint32_t ticks);
    static void gteTicks(uint32_t ticks);
    static uint32_t checkLine(uint32_t exit);
    static int32_t slowRead(uint32_t address, uint32_t width);
    static int32_t slowWrite(uint32_t address, uint32_t width, uint32_t value);
};

void DynaRecCPU::Execute() {
    ZoneScoped;
    if (!m_jit) createJit();
    // Between two runs anything can write to the i-cache, a save state for one.
    memset(m_iCacheKnown, 0, sizeof(m_iCacheKnown));
    m_jit->tick();
    WasmJit::recordState(m_regs);
    const auto& debugSettings = PCSX::g_emulator->settings.get<PCSX::Emulator::SettingDebugSettings>();
    auto& callStacks = *PCSX::g_emulator->m_callStacks;
    while (hasToRun()) {
        const bool debug = debugSettings.get<PCSX::Emulator::DebugSettings::Debug>();
        const bool trace = debugSettings.get<PCSX::Emulator::DebugSettings::Trace>();
        // The interpreter follows every call and every move of $sp, compiled code doesn't. Knowing only some of them
        // is no use, so where fragments run the interpreter leaves it out too.
        const bool track = debug || trace || !m_jit->works() || !usable() || callStacks.pathTracking();
        if (!track || !callStacks.tracking()) callStacks.setTracking(track);
        m_compiledRuns = !debug && !trace && !cop0Armed();
        if (m_compiledRuns) {
            execBlocks();
        } else {
            runBlock();
        }
    }
}

void DynaRecCPU::createJit() {
    auto& mem = *PCSX::g_emulator->m_mem;
    const auto at = [](const auto* p) { return uint32_t(reinterpret_cast<uintptr_t>(p)); };
    const auto function = [](auto* f) { return uint32_t(reinterpret_cast<uintptr_t>(f)); };
    WasmJit::Layout l;
    l.gpr = at(&m_regs.GPR.r[0]);
    l.pc = at(&m_regs.pc);
    l.code = at(&m_regs.code);
    l.cycle = at(&m_regs.cycle);
    l.muldivReady = at(&m_regs.muldivReady);
    l.iCacheKnown = at(&m_iCacheKnown[0]);
    l.readLUT = at(mem.m_readLUT);
    l.writeLUT = at(mem.m_writeLUT);
    l.scratchpad = at(mem.m_hard);
    l.bios = at(mem.m_bios);
    l.slowValue = at(&m_value);
    l.limit = at(&m_limit);
    l.slowRead = function(&slowRead);
    l.slowWrite = function(&slowWrite);
    l.multLatency = function(+[](uint32_t rs, uint32_t isSigned) { return multLatency(rs, isSigned); });
    l.checkLine = function(&checkLine);
    l.leaveLoading = function(&leaveLoading);
    l.leave = function(&leave);
    l.gte = function(&gteInstruction);
    l.gteTicks = function(&gteTicks);
    m_jit = std::make_unique<WasmJit>(l);
}

// What follows the instruction in execBlock, for one a fragment ran through slowRead or slowWrite.
void DynaRecCPU::finishInstruction() {
    m_currentDelayedLoad ^= 1;
    flushCurrentDelayedLoad();
    if (m_gtePendingCount) gteTickWrites();
}

void DynaRecCPU::gteTicks(uint32_t ticks) {
    auto& cpu = *static_cast<DynaRecCPU*>(PCSX::g_emulator->m_cpu.get());
    while (ticks-- && cpu.m_gtePendingCount) cpu.gteTickWrites();
}

// A GTE instruction in a fragment, as execBlock runs it. value is what goes into the register for one that
// writes one, and what one that reads one gets goes to m_value. cycles is how far the clock is ahead of
// m_regs.cycle, and so is the answer, unless it is ~0, when it is for the interpreter to do. ticks counts the
// instructions in front of this one that weren't told to anybody.
uint32_t DynaRecCPU::gteInstruction(uint32_t code, uint32_t value, uint32_t cycles, uint32_t ticks) {
    auto& cpu = *static_cast<DynaRecCPU*>(PCSX::g_emulator->m_cpu.get());
    if ((cpu.m_regs.CP0.n.Status & 0x40000000) == 0) return ~0u;
    const auto& debugSettings = PCSX::g_emulator->settings.get<PCSX::Emulator::SettingDebugSettings>();
    if (debugSettings.get<PCSX::Emulator::DebugSettings::GTEStaleReads>()) return ~0u;
    gteTicks(ticks);
    auto& gte = *PCSX::g_emulator->m_gte;
    const uint64_t start = cpu.m_regs.cycle;
    cpu.m_regs.cycle += int32_t(cycles);
    // Which the GTE looks at too.
    cpu.m_regs.code = code;
    const uint32_t op = code >> 26;
    if (op == 0x32) {
        cpu.gteQueueWrite(false, _Rt_, value);
    } else if (op == 0x3a) {
        cpu.gteDrainIfStalling();
        cpu.gteStall();
        cpu.m_value = gte.MFC2(static_cast<int>(_Rt_));
    } else if (code & 0x02000000) {
        cpu.gteCommand(code);
    } else if (_Rs_ >= 4) {
        cpu.gteQueueWrite(_Rs_ == 6, _Rd_, value);
    } else {
        cpu.gteDrainIfStalling();
        cpu.gteStall();
        if (_Rt_) cpu.m_value = _Rs_ == 0 ? gte.MFC2(code) : gte.CFC2(code);
    }
    if (cpu.m_gtePendingCount) cpu.gteTickWrites();
    cycles = cpu.m_regs.cycle - start;
    cpu.m_regs.cycle = start;
    return cycles;
}

// What the last instruction before the end of a fragment left for the next one.
void DynaRecCPU::leaveLoading(uint32_t reg, uint32_t value) {
    auto& cpu = *static_cast<DynaRecCPU*>(PCSX::g_emulator->m_cpu.get());
    auto& load = cpu.m_delayedLoadInfo[cpu.m_currentDelayedLoad ^ 1];
    load.index = reg;
    load.value = value;
    load.mask = 0;
    load.active = true;
}

// A fragment stops, with its registers written back.
uint32_t DynaRecCPU::leave(uint32_t number, uint32_t spent, uint32_t load0, uint32_t load1, uint32_t taken,
                           uint32_t target, uint32_t lastCode) {
    auto& cpu = *static_cast<DynaRecCPU*>(PCSX::g_emulator->m_cpu.get());
    const auto& exit = cpu.m_jit->exit(number);
    cpu.m_regs.cycle += int32_t(spent) + int32_t(exit.cycles);
    cpu.m_regs.code = exit.lastCode ? lastCode : exit.code;
    if (exit.loading) leaveLoading(exit.loading, exit.secondLoad ? load1 : load0);
    gteTicks(exit.owed);
    if (!exit.targetLocal) target = exit.target;
    const bool stops = exit.result == uint32_t(WasmJit::Result::Stopped);
    cpu.m_regs.pc.raw() = stops ? exit.pc : target;
    if (!exit.slot) return exit.result;
    cpu.m_nextIsBranchSlot = true;
    cpu.m_nextSlotBranchPC = exit.pc - 4;
    if (exit.conditional && !taken) return exit.result;
    cpu.m_nextIsDelaySlot = true;
    auto& branch = cpu.m_delayedLoadInfo[cpu.m_currentDelayedLoad ^ 1];
    branch.pcValue = target;
    branch.pcActive = true;
    branch.fromLink = exit.links;
    return exit.result;
}

// The accesses fragments have no fast path for. NotRun is for a read that went
// well, with its value in m_value. After any other answer the machine is between two instructions
// and the fragment ends there.
int32_t DynaRecCPU::slowRead(uint32_t address, uint32_t width) {
    auto& cpu = *static_cast<DynaRecCPU*>(PCSX::g_emulator->m_cpu.get());
    auto& mem = *PCSX::g_emulator->m_mem;
    // Anything but a device may be answered by a script, which can change what runs next. Take the
    // instruction back and leave it to the interpreter.
    const uint32_t page = address >> 16;
    if ((page != 0x1f80 && page != 0x9f80 && page != 0xbf80) || mem.decodesBusError(address)) {
        cpu.m_regs.cycle -= PCSX::Emulator::BIAS;
        if ((cpu.m_regs.pc & 0xffc00000) == 0xbfc00000) cpu.m_regs.cycle -= PCSX::Emulator::BIAS * 10;
        cpu.m_regs.pc.raw() -= 4;
        return int32_t(WasmJit::Result::CantStart);
    }
    InstructionScope inInstruction(cpu.m_inInstruction);
    cpu.m_value = width == 1   ? mem.read8(address, true)
                  : width == 2 ? mem.read16(address, true)
                               : mem.read32(address, PCSX::Memory::ReadType::Guest);
    if (!cpu.busError()) {
        // The fragment has it, and goes on.
        cpu.m_delayedLoadInfo[cpu.m_currentDelayedLoad ^ 1].active = false;
        cpu.updateLimit();
        return int32_t(WasmJit::Result::NotRun);
    }
    cpu.m_clean = false;
    cpu.finishInstruction();
    return int32_t(WasmJit::Result::Stopped);
}

int32_t DynaRecCPU::slowWrite(uint32_t address, uint32_t width, uint32_t value) {
    auto& cpu = *static_cast<DynaRecCPU*>(PCSX::g_emulator->m_cpu.get());
    auto& mem = *PCSX::g_emulator->m_mem;
    cpu.m_clean = false;
    {
        InstructionScope inInstruction(cpu.m_inInstruction);
        if (width == 1) {
            mem.write8(address, value, true);
        } else if (width == 2) {
            mem.write16(address, value, true);
        } else {
            mem.write32(address, value, true);
        }
        cpu.busError();
    }
    cpu.finishInstruction();
    return int32_t(WasmJit::Result::Stopped);
}

// What fragments leave out: they run no profiler, no PGXP, no stack bounds and no msan, they take every load
// from ROM to be inside its window, and no load to fill the scratchpad as a data cache.
bool DynaRecCPU::usable() const {
    // The setting picks the CPU at the start. After that, this makes switching it off work at once.
    if (!PCSX::g_emulator->settings.get<PCSX::Emulator::SettingDynarec>()) return false;
    const auto& mem = *PCSX::g_emulator->m_mem;
    const uint32_t romWindow = mem.readHardwareRegister<0x1010>();
    const bool wholeRom = romWindow == 0 || (((romWindow >> 16) & 0x1f) >= 19 && !mem.romBusChanged());
    return !PCSX::g_emulator->m_profiler->m_running && !m_stackBounds.active && (s_pPsxBSC == s_psxBSC) &&
           !mem.msanInitialized() && wholeRom && !PCSX::Memory::biuDataCacheFills(mem.getBIU()) && !cop0Armed();
}

// No load, branch or GTE write left in flight, kernel mode, and memory rather than the i-cache behind
// the loads and stores.
bool DynaRecCPU::atPlainInstruction() const {
    if (m_nextIsDelaySlot | m_nextIsBranchSlot | (m_afterInstruction != 0)) return false;
    if (m_gtePendingCount) return false;
    const auto& loads = m_delayedLoadInfo;
    if (loads[0].active | loads[1].active | loads[0].pcActive | loads[1].pcActive) return false;
    return (m_regs.CP0.n.Status & 0x10002) == 0;
}

// Whether branchTest() and the check between two blocks would do nothing at all here.
bool DynaRecCPU::nothingDue() const {
    const auto& emulator = *PCSX::g_emulator;
    const uint64_t cycle = m_regs.cycle;
    if (cycle >= emulator.m_counters->m_psxNextCounter) return false;
    if (m_regs.scheduleMask && (m_regs.lowestTarget <= cycle)) return false;
    if (emulator.hasWorkForBranchTest() || m_frameDone || !PCSX::g_system->running()) return false;
    if (m_regs.spuInterrupt.load(std::memory_order_relaxed)) return false;
    auto& mem = *emulator.m_mem;
    if ((mem.readHardwareRegister<PCSX::Memory::ISTAT>() & mem.readHardwareRegister<PCSX::Memory::IMASK>()) &&
        ((m_regs.CP0.n.Status & 0x401) == 0x401)) {
        return false;
    }
    if (!m_shellStarted && (m_regs.pc == 0x80030000)) return false;
    // A script called by a device access can turn these on.
    const auto& debugSettings = emulator.settings.get<PCSX::Emulator::SettingDebugSettings>();
    if (debugSettings.get<PCSX::Emulator::DebugSettings::Debug>()) return false;
    if (debugSettings.get<PCSX::Emulator::DebugSettings::Trace>()) return false;
    return !emulator.m_sio->getPocketstation(0) && !emulator.m_sio->getPocketstation(1);
}

void DynaRecCPU::updateLimit() {
    m_due = 0;
    if (usable() && nothingDue()) {
        m_due = PCSX::g_emulator->m_counters->m_psxNextCounter;
        if (m_regs.scheduleMask) m_due = std::min(m_due, m_regs.lowestTarget);
    }
    m_limit = m_due ? std::min<uint64_t>(m_due - m_regs.cycle, 0x3fffffff) : 0;
    m_clean = m_due != 0;
}

// readICache for the start of a line, which most fetches that miss are.
void DynaRecCPU::refill(uint32_t pc) {
    auto& mem = *PCSX::g_emulator->m_mem;
    const uint32_t* code = mem.getPointer<uint32_t>(pc);
    uint32_t* tag = iCacheTag(pc);
    const uint32_t page = pc & c_iCachePageMask;
    if ((pc & 0xf) || !(mem.getBIU() & 0x100) || !code || ((*tag & ~0xfff) == page && (*tag & 1))) {
        readICache(pc);
        return;
    }
    memcpy(iCacheLine(pc), code, 16);
    *tag = page | 0xf;
    iCacheKnown(pc) = 0;
}

// Does what fetching the words at an exit, all in one line, does to the i-cache, and tells whether they are the
// ones the fragment was compiled from.
uint32_t DynaRecCPU::checkLine(uint32_t exit) {
    auto& cpu = *static_cast<DynaRecCPU*>(PCSX::g_emulator->m_cpu.get());
    const auto& at = cpu.m_jit->exit(exit);
    const uint32_t pc = at.pc, number = at.line, words = at.words;
    const uint32_t word = (pc >> 2) & 3;
    // Nearly always the line holds other code, and memory has the right one.
    if (!(pc & 0xf)) {
        uint32_t* const tagNow = cpu.iCacheTag(pc);
        auto& mem = *PCSX::g_emulator->m_mem;
        const uint32_t page = pc & c_iCachePageMask;
        const uint64_t* const code = mem.getPointer<uint64_t>(pc);
        if ((*tagNow & ~0xfff) != page && (mem.getBIU() & 0x100) && code) {
            const uint64_t* const expected = cpu.m_jit->lineWords(number);
            const uint64_t a = code[0], b = code[1];
            if (a == expected[0] && b == expected[1]) {
                uint64_t* const line = reinterpret_cast<uint64_t*>(cpu.iCacheLine(pc));
                line[0] = a;
                line[1] = b;
                *tagNow = page | 0xf;
                cpu.iCacheKnown(pc) = WasmJit::known(number, 0);
                return 1;
            }
        }
    }
    const uint32_t mask = ((1 << words) - 1) << word;
    const uint32_t tag = (pc & c_iCachePageMask) | mask;
    const uint32_t* const tagNow = cpu.iCacheTag(pc);
    if ((*tagNow & (~0xfff | mask)) != tag) {
        cpu.refill(pc);
        if ((*tagNow & (~0xfff | mask)) != tag) return 0;
    }
    const uint32_t* const code = cpu.iCacheLine(pc);
    const uint32_t* const expected = cpu.m_jit->lineCode(number);
    uint32_t same = 0;
    for (uint32_t i = 0; i < 4; i++) same |= (code[i] == expected[i]) << i;
    if ((same & mask) != mask) {
        const uint32_t* const memory = PCSX::g_emulator->m_mem->getPointer<uint32_t>(pc & ~0xf);
        for (uint32_t i = 0; memory && i < 4; i++) {
            if (((mask >> i) & 1) && memory[i] != expected[i]) cpu.m_codeChanged = true;
        }
        return 0;
    }
    const uint32_t valid = *tagNow & 0xf;
    if ((same & valid) == valid && (valid | (valid - 1)) == 0xf) {
        cpu.iCacheKnown(pc) = WasmJit::known(number, std::countr_zero(valid));
    }
    return 1;
}

// Runs like execBlock, through fragments wherever there are some, and on to the next block for as
// long as nothing is due in between.
void DynaRecCPU::execBlocks() {
    using Jit = WasmJit;
    followBusTiming();
    m_clean = false;
    // An instruction can turn on what fragments leave out.
    while (m_clean || usable()) {
        const uint32_t pc = m_regs.pc;
        if (atPlainInstruction()) {
            const uint32_t bank = pc >> 24;
            // The ROM only where it isn't cached: fragments leave the i-cache alone there.
            const bool canHoldCode = bank == 0x00 || bank == 0x80 || (pc & 0xfff80000) == 0xbfc00000;
            const uint32_t* code = canHoldCode ? PCSX::g_emulator->m_mem->getPointer<uint32_t>(pc) : nullptr;
            if (!code) {
                interpretBlock();
                return;
            }
            auto* entry = m_jit->entry(pc);
            if (entry && entry->state == Jit::c_ready) {
                if (onlyClockCounts()) {
                    m_limit = std::min<uint64_t>(m_due - m_regs.cycle, 0x3fffffff);
                } else {
                    updateLimit();
                }
                m_codeChanged = false;
                uint32_t start = pc;
                Jit::Result result;
                while (true) {
                    result = static_cast<Jit::Result>(entry->fragment());
                    if (result != Jit::Result::BlockEnd) break;
                    entry->misses = 0;
                    Jit::s_blocksRun++;
                    // On to the next one, as long as only the clock can make something due.
                    if (!onlyClockCounts()) break;
                    if (!Jit::plainTarget(m_regs.pc)) break;
                    auto* next = m_jit->entry(m_regs.pc);
                    if (!next || next->state != Jit::c_ready) break;
                    entry = next;
                    start = m_regs.pc;
                    m_limit = std::min<uint64_t>(m_due - m_regs.cycle, 0x3fffffff);
                }
                switch (result) {
                    case Jit::Result::BlockEndLoading:
                        entry->misses = 0;
                        Jit::s_blocksRun++;
                        [[fallthrough]];
                    case Jit::Result::BlockEnd:
                        m_exceptionsInBlock = 0;
                        if (!Jit::plainTarget(m_regs.pc)) m_clean = false;
                        if (onlyClockCounts() || nothingDue()) {
                            if (!Jit::plainTarget(m_regs.pc)) InterceptBIOS<true>(m_regs.pc);
                            continue;
                        }
                        branchTest();
                        InterceptBIOS<true>(m_regs.pc);
                        return;
                    case Jit::Result::Stopped:
                        // Early on, that can be because the code there isn't what it was.
                        if (m_regs.pc - start < entry->words * 4u) {
                            m_jit->missed(*entry, PCSX::g_emulator->m_mem->getPointer<uint32_t>(start));
                        } else if (m_codeChanged) {
                            m_jit->changed(*entry);
                        } else {
                            entry->misses = 0;
                        }
                        // A store in an exception handler that raises one itself: it would run again for ever.
                        if (m_exceptionsInBlock > 1) {
                            m_exceptionsInBlock = 0;
                            branchTest();
                            return;
                        }
                        continue;
                    case Jit::Result::NotRun:
                        m_jit->missed(*entry, PCSX::g_emulator->m_mem->getPointer<uint32_t>(start));
                        interpretBlock();
                        return;
                    case Jit::Result::CantStart:
                        break;
                }
            } else if (!entry || entry->state != Jit::c_unsupported || entry->digest != *code) {
                m_jit->touch(pc, code);
                if (!Jit::s_atOnce) {
                    interpretBlock();
                    return;
                }
                if (m_jit->entry(pc)->state == Jit::c_ready) continue;
            }
            if (Jit::s_atOnce) Jit::s_interpreted[(*code >> 26) ? *code >> 26 : 64 + (*code & 0x3f)]++;
        }
        m_clean = false;
        if (execBlock<false, false, true, true>()) {
            branchTest();
            checkJumpTarget();
            InterceptBIOS<true>(m_regs.pc);
            return;
        }
        // A COP0 breakpoint stops in the middle of a block.
        if (!PCSX::g_system->running()) return;
    }
    m_compiledRuns = false;
    if (!cop0Armed()) execBlock<false, false>();
}

}  // namespace

static_assert(sizeof(DynaRecCPU) <= PCSX::R3000Acpu::c_storageSize);
std::unique_ptr<PCSX::R3000Acpu> PCSX::Cpus::getDynaRec() { return std::unique_ptr<PCSX::R3000Acpu>(new DynaRecCPU()); }

#endif  // DYNAREC_WASM
