/***************************************************************************
 *   Copyright (C) 2019 PCSX-Redux authors                                 *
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

#include "core/debug.h"

#include <bit>
#include <iomanip>
#include <sstream>

#include "core/callstacks.h"
#include "core/disr3000a.h"
#include "core/gpu.h"
#include "core/psxemulator.h"
#include "core/psxmem.h"
#include "core/r3000a.h"
#include "core/ramlogger.h"
#include "supportpsx/memory.h"

enum {
    MAP_EXEC = 1,
    MAP_R8 = 2,
    MAP_R16 = 4,
    MAP_R32 = 8,
    MAP_W8 = 16,
    MAP_W16 = 32,
    MAP_W32 = 64,
    MAP_EXEC_JAL = 128,
};

PCSX::Debug::Debug() : m_listener(g_system->m_eventBus) {
    m_listener.listen<PCSX::Events::ExecutionFlow::Reset>([this](auto&) {
        m_checkKernel = false;
        clearMaps();
        releaseGPUChains();
    });
    m_listener.listen<PCSX::Events::ExecutionFlow::SaveStateLoaded>([this](auto&) { releaseGPUChains(); });
}

uint32_t PCSX::Debug::normalizeAddress(uint32_t address) {
    PSXAddress addr(address);
    const bool ramExpansion = PCSX::g_emulator->settings.get<PCSX::Emulator::Setting8MB>();
    if (!ramExpansion && (addr.type == PSXAddress::Type::RAM)) {
        addr.physical &= ~0x00600000;
    }
    return addr.toVirtual().value_or(0xffffffff);
}

bool PCSX::Debug::isInKernel(uint32_t address, bool biosIsKernel) {
    PSXAddress addr(address);
    if (addr.type == PSXAddress::Type::MSAN) return false;
    const bool ramExpansion = PCSX::g_emulator->settings.get<PCSX::Emulator::Setting8MB>();
    if (addr.type == PSXAddress::Type::ROM) return biosIsKernel;
    if (addr.type != PSXAddress::Type::RAM) return false;
    if (!ramExpansion) addr.physical &= ~0x00600000;
    return addr.physical < 0x10000;
}

void PCSX::Debug::markMap(uint32_t address, int mask) {
    PSXAddress addr(normalizeAddress(address));

    switch (addr.type) {
        case PSXAddress::Type::RAM:
            if (addr.physical < sizeof(m_mainMemoryMap)) {
                m_mainMemoryMap[addr.physical] |= mask;
            }
            break;
        case PSXAddress::Type::ScratchPad:
            if (addr.physical < sizeof(m_scratchPadMap)) {
                m_scratchPadMap[addr.physical] |= mask;
            }
            break;
        case PSXAddress::Type::ROM:
            if (addr.physical < sizeof(m_biosMemoryMap)) {
                m_biosMemoryMap[addr.physical] |= mask;
            }
            break;
    }
}

bool PCSX::Debug::isMapMarked(uint32_t address, int mask) {
    PSXAddress addr(normalizeAddress(address));

    switch (addr.type) {
        case PSXAddress::Type::RAM:
            if (addr.physical < sizeof(m_mainMemoryMap)) {
                return m_mainMemoryMap[addr.physical] & mask;
            }
            break;
        case PSXAddress::Type::ScratchPad:
            if (addr.physical < sizeof(m_scratchPadMap)) {
                return m_scratchPadMap[addr.physical] & mask;
            }
            break;
        case PSXAddress::Type::ROM:
            if (addr.physical < sizeof(m_biosMemoryMap)) {
                return m_biosMemoryMap[addr.physical] & mask;
            }
            break;
    }
    return false;
}

void PCSX::Debug::process(uint32_t oldPC, uint32_t newPC, uint32_t oldCode, uint32_t newCode, bool linked) {
    if (m_replay) [[unlikely]] {
        replayBoundary(oldPC, newPC, oldCode, newCode);
        return;
    }
    const auto& regs = g_emulator->m_cpu->m_regs;
    const uint32_t basic = newCode >> 26;
    const bool isAnyLoadOrStore = (basic >= 0x20) && (basic < 0x3b);
    const bool isJAL = basic == 3;
    const bool isJR = (basic == 0) && ((newCode & 0x3f) == 8);
    const bool isJALR = (basic == 0) && ((newCode & 0x3f) == 9);
    const bool isLB = basic == 0x20;
    const bool isLH = basic == 0x21;
    const bool isLWL = basic == 0x22;
    const bool isLW = basic == 0x23;
    const bool isLBU = basic == 0x24;
    const bool isLHU = basic == 0x25;
    const bool isLWR = basic == 0x26;
    const bool isSB = basic == 0x28;
    const bool isSH = basic == 0x29;
    const bool isSWL = basic == 0x2a;
    const bool isSW = basic == 0x2b;
    const bool isSWR = basic == 0x2e;
    const bool isLWC2 = basic == 0x32;
    const bool isSWC2 = basic == 0x3a;
    const bool isLoad = isLB || isLBU || isLH || isLHU || isLW || isLWL || isLWR || isLWC2;
    const bool isStore = isSB || isSH || isSW || isSWL || isSWR || isSWC2;
    const bool wasInKernel = isInKernel(oldPC);
    const bool isInKernelNow = isInKernel(newPC);
    const uint32_t target = (newCode & 0x03ffffff) * 4 + (newPC & 0xf0000000);
    const bool isTargetInKernel = isInKernel(target);
    const uint32_t rd = (newCode >> 11) & 0x1f;
    uint32_t offset = regs.GPR.r[(newCode >> 21) & 0x1f] + int16_t(newCode);
    const bool offsetIsInKernel = isInKernel(offset, false);
    const bool isJRToRA = isJR && (rd == 31);
    const uint32_t oldPCBase = normalizeAddress(oldPC) & ~0xe0000000;
    const uint32_t newPCBase = normalizeAddress(newPC) & ~0xe0000000;
    const uint32_t targetBase = normalizeAddress(target) & ~0xe0000000;

    if (s_gprBreakpoints) [[unlikely]]
        checkGprWrites(oldPC, newPC, oldCode);
    checkBP(newPC, BreakpointType::Exec, 4);
    // A COP0 breakpoint may have just moved the pc to its vector.
    if (s_gprBreakpoints && (regs.pc == newPC)) [[unlikely]]
        checkGprMask(gprsReadBy(newCode), BreakpointType::GprRead, newPC);
    if (m_breakmp_e && !isMapMarked(newPC, MAP_EXEC)) {
        triggerBP(nullptr, newPC, 4, _("Execution map"));
    }
    if (m_mapping_e) {
        markMap(newPC, MAP_EXEC);
        if (isJAL) markMap(target, MAP_EXEC_JAL);
        if (isJALR) markMap(regs.GPR.r[rd], MAP_EXEC_JAL);
    }

    // RAM logger: record execution
    auto* ramLogger = g_emulator->m_ramLogger.get();
    const bool ramLoggerEnabled = ramLogger->isEnabled();
    const uint32_t cycle = static_cast<uint32_t>(regs.cycle);
    if (ramLoggerEnabled) {
        PSXAddress pcAddr(normalizeAddress(newPC));
        if (pcAddr.type == PSXAddress::Type::RAM) {
            ramLogger->recordAccess(pcAddr.physical, 4, RAMLogger::AccessType::Execute, cycle);
        }
    }

    // Are we jumping from a non-kernel address to a kernel address which:
    // - is not a jr to $ra (aka a return from a callback)
    // - is not a jump to 0xa0 / 0xb0 / 0xc0 (aka the syscall gates)
    // - is not going to the break or exception handler
    if ((isJR || isJALR) && !wasInKernel && isTargetInKernel && !isJRToRA && (targetBase != 0x40) &&
        (targetBase != 0x80) && (targetBase != 0xa0) && (targetBase != 0xb0) && (targetBase != 0xc0)) {
        if (m_checkKernel) {
            g_system->printf(_("Kernel checker: Jump from 0x%08x to 0x%08x\n"), oldPC, targetBase);
            g_system->pause();
        }
    }

    if (isAnyLoadOrStore) {
        if (isLWL || isLWR || isSWR || isSWL) offset &= ~3;
        if (isLB || isLBU) {
            checkBP(offset, BreakpointType::Read, 1);
            if (m_breakmp_r8 && !isMapMarked(offset, MAP_R8)) {
                triggerBP(nullptr, offset, 1, _("Read 8 map"));
            }
            if (m_mapping_r8) markMap(offset, MAP_R8);
        }
        if (isLH || isLHU) {
            checkBP(offset, BreakpointType::Read, 2);
            if (m_breakmp_r16 && !isMapMarked(offset, MAP_R16)) {
                triggerBP(nullptr, offset, 2, _("Read 16 map"));
            }
            if (m_mapping_r16) markMap(offset, MAP_R16);
        }
        if (isLW || isLWR || isLWL || isLWC2) {
            checkBP(offset, BreakpointType::Read, 4);
            if (m_breakmp_r32 && !isMapMarked(offset, MAP_R32)) {
                triggerBP(nullptr, offset, 4, _("Read 32 map"));
            }
            if (m_mapping_r32) markMap(offset, MAP_R32);
        }
        if (isSB) {
            checkBP(offset, BreakpointType::Write, 1);
            if (m_breakmp_w8 && !isMapMarked(offset, MAP_W8)) {
                triggerBP(nullptr, offset, 1, _("Write 8 map"));
            }
            if (m_mapping_w8) markMap(offset, MAP_W8);
        }
        if (isSH) {
            checkBP(offset, BreakpointType::Write, 2);
            if (m_breakmp_w16 && !isMapMarked(offset, MAP_W16)) {
                triggerBP(nullptr, offset, 2, _("Write 16 map"));
            }
            if (m_mapping_w16) markMap(offset, MAP_W16);
        }
        if (isSW || isSWR || isSWL || isSWC2) {
            checkBP(offset, BreakpointType::Write, 4);
            if (m_breakmp_w32 && !isMapMarked(offset, MAP_W32)) {
                triggerBP(nullptr, offset, 4, _("Write 32 map"));
            }
            if (m_mapping_w32) markMap(offset, MAP_W32);
        }
        // RAM logger: record loads and stores
        if (ramLoggerEnabled) {
            PSXAddress loadStoreAddr(normalizeAddress(offset));
            if (loadStoreAddr.type == PSXAddress::Type::RAM) {
                if (isLoad) {
                    unsigned width = (isLB || isLBU) ? 1 : (isLH || isLHU) ? 2 : 4;
                    ramLogger->recordAccess(loadStoreAddr.physical, width, RAMLogger::AccessType::Read, cycle);
                }
                if (isStore) {
                    unsigned width = isSB ? 1 : isSH ? 2 : 4;
                    ramLogger->recordAccess(loadStoreAddr.physical, width, RAMLogger::AccessType::Write, cycle);
                }
            }
        }
        // Are we accessing a kernel address from a non-kernel address, while not in IRQ?
        if (!g_emulator->m_cpu->m_inISR && offsetIsInKernel && !wasInKernel) {
            if (m_checkKernel) {
                if (isLoad) {
                    g_system->printf(_("Kernel checker: Reading %08x from %08x\n"), offset, oldPC);
                    g_system->pause();
                } else {
                    g_system->printf(_("Kernel checker: Writing to %08x from %08x\n"), offset, oldPC);
                    g_system->pause();
                }
                g_system->pause();
            }
        }
    }

    if (m_step == STEP_NONE) return;
    bool skipStepOverAndOut = false;
    if (!m_wasInISR && g_emulator->m_cpu->m_inISR) {
        uint32_t cause = (regs.CP0.n.Cause >> 2) & 0x1f;
        if (cause == 0) return;
        skipStepOverAndOut = true;
    }

    switch (m_step) {
        case STEP_IN: {
            triggerBP(nullptr, newPC, 4, _("Step in"));
        } break;
        case STEP_OVER: {
            if (!m_stepperHasBreakpoint && !skipStepOverAndOut) {
                if (linked) {
                    uint32_t sp = regs.GPR.n.sp;
                    m_stepperHasBreakpoint = true;
                    addBreakpoint(
                        oldPC + 4, BreakpointType::Exec, 4, _("Step Over"),
                        [sp, this](const Breakpoint* bp, uint32_t address, unsigned width, const char* cause) {
                            if (sp != g_emulator->m_cpu->m_regs.GPR.n.sp) return true;
                            g_system->pause();
                            m_stepperHasBreakpoint = false;
                            return false;
                        });
                } else {
                    triggerBP(nullptr, newPC, 4, _("Step over"));
                }
            }
        } break;
        case STEP_OUT: {
            if (!m_stepperHasBreakpoint && !skipStepOverAndOut) {
                triggerBP(nullptr, newPC, 4, _("Step out (no callstack)"));
            }
            break;
        }
    }
}

bool PCSX::Debug::startReplay(uint64_t stopAt) {
    m_replay.emplace();
    m_replay->stopAt = stopAt;
    // A COP0 break scheduled before the restore belongs to the timeline that was thrown away.
    m_scheduledCop0.reset();
    auto& cpu = g_emulator->m_cpu;
    const uint32_t pc = cpu->m_regs.pc;
    // The snapshot is taken after a delay slot, before process() sees it, so the last instruction is
    // still to be looked at. Its address isn't saved: the kernel filter goes by the pc it led to.
    replayBoundary(pc, pc, cpu->m_regs.code, cpu->readICache(pc));
    return !m_replay->reached.has_value();
}

void PCSX::Debug::replayCheckAccess(uint32_t code) {
    const auto& regs = g_emulator->m_cpu->m_regs;
    const uint32_t basic = code >> 26;
    unsigned width = 0;
    BreakpointType type = BreakpointType::Read;
    switch (basic) {
        case 0x20:  // lb
        case 0x24:  // lbu
            width = 1;
            break;
        case 0x21:  // lh
        case 0x25:  // lhu
            width = 2;
            break;
        case 0x22:  // lwl
        case 0x23:  // lw
        case 0x26:  // lwr
        case 0x32:  // lwc2
            width = 4;
            break;
        case 0x28:  // sb
            width = 1;
            type = BreakpointType::Write;
            break;
        case 0x29:  // sh
            width = 2;
            type = BreakpointType::Write;
            break;
        case 0x2a:  // swl
        case 0x2b:  // sw
        case 0x2e:  // swr
        case 0x3a:  // swc2
            width = 4;
            type = BreakpointType::Write;
            break;
    }
    if (width) {
        uint32_t offset = regs.GPR.r[(code >> 21) & 0x1f] + int16_t(code);
        if ((basic == 0x22) || (basic == 0x26) || (basic == 0x2a) || (basic == 0x2e)) offset &= ~3;
        checkBP(offset, type, width);
    }
}

void PCSX::Debug::replayBoundary(uint32_t oldPC, uint32_t pc, uint32_t oldCode, uint32_t code) {
    const auto& regs = g_emulator->m_cpu->m_regs;
    // Same breakpoint checks as process(), minus the maps, the loggers, the kernel checker
    // and the stepping, none of which the guest can see.
    if (s_gprBreakpoints) checkGprWrites(oldPC, pc, oldCode);
    checkBP(pc, BreakpointType::Exec, 4);
    if (s_gprBreakpoints && (regs.pc == pc)) checkGprMask(gprsReadBy(code), BreakpointType::GprRead, pc);
    replayCheckAccess(code);

    // A breakpoint on the boundary the replay stops at is not a hit before it. startReplay()
    // runs this with the emulation stopped, and has nothing to pause.
    const uint64_t cycle = regs.cycle;
    if (cycle >= m_replay->stopAt) {
        m_replay->reached = cycle;
        m_replay->hitPending = false;
        if (g_system->running()) g_system->pause();
        return;
    }
    // A hit from DMA, which checks breakpoints outside of process(), lands on the next boundary.
    if (m_replay->hitPending) m_replay->lastHit = cycle;
    m_replay->hitPending = false;
    m_replay->lastBoundary = cycle;
}

void PCSX::Debug::startStepping() {
    if (PCSX::g_system->running()) return;
    m_wasInISR = g_emulator->m_cpu->m_inISR;
    g_system->resume();
}

bool PCSX::Debug::triggerBP(Breakpoint* bp, uint32_t address, unsigned width, const char* cause) {
    uint32_t pc = g_emulator->m_cpu->m_regs.pc;
    bool keepBP = true;
    std::string name;
    m_lastBP = nullptr;
    if (bp) {
        name = bp->name();
        keepBP = bp->trigger(address, width, cause);
        if (keepBP && !bp->m_dead) m_lastBP = bp;
    } else {
        g_system->pause();
    }
    if (g_system->running()) return keepBP;
    m_step = STEP_NONE;
    g_system->printf(_("Breakpoint triggered: PC=0x%08x - Cause: %s %s\n"), pc, name, cause);
    g_system->m_eventBus->signal(Events::GUI::JumpToPC{pc});
    return keepBP;
}

void PCSX::Debug::logDMAAccess(uint32_t address, uint32_t len, bool isWrite) {
    auto* ramLogger = g_emulator->m_ramLogger.get();
    if (!ramLogger->isEnabled()) return;
    PSXAddress addr(normalizeAddress(address));
    if (addr.type != PSXAddress::Type::RAM) return;
    uint32_t cycle = static_cast<uint32_t>(g_emulator->m_cpu->m_regs.cycle);
    auto type = isWrite ? RAMLogger::AccessType::Write : RAMLogger::AccessType::Read;
    ramLogger->recordAccess(addr.physical, len, type, cycle);
}

void PCSX::Debug::checkDMARange(unsigned c, uint32_t address, uint32_t len, bool isWrite) {
    std::string cause = fmt::format("DMA channel {} {}", c, isWrite ? "write" : "read");
    checkBP(address, isWrite ? BreakpointType::Write : BreakpointType::Read, len, cause.c_str());
    logDMAAccess(address, len, isWrite);
}

// Past the end of RAM a DMA goes on into the mirror, that is from address 0, up to the end of the 8MB
// window where it stops. So a range that crosses the end of RAM is checked as two: the part up to it,
// and the rest from address 0, capped at the size of RAM. The second part keeps the segment bits of the
// original address. MSAN addresses are linear.
void PCSX::Debug::checkDMA(unsigned c, uint32_t address, uint64_t len, bool isWrite) {
    const uint32_t ramSize = g_emulator->m_mem->ramSize();
    const uint32_t physical = address & 0x1fffffff;
    const uint32_t offset = physical & (ramSize - 1);
    const bool msan = g_emulator->m_mem->msanInitialized() && Memory::inMsanRange(address);
    if (msan || (physical >= Memory::c_dmaWindow)) {
        checkDMARange(c, address, std::min<uint64_t>(len, UINT32_MAX), isWrite);
        return;
    }
    len = std::min<uint64_t>(len, Memory::c_dmaWindow - physical);
    const uint32_t first = std::min<uint64_t>(len, ramSize - offset);
    const uint32_t segment = address - physical;
    checkDMARange(c, segment + offset, first, isWrite);
    if (len > first) checkDMARange(c, segment, std::min<uint64_t>(len - first, ramSize), isWrite);
}

void PCSX::Debug::noteReplayHit(uint32_t normalizedAddress, BreakpointType type, uint32_t width) {
    // Invokers can pause, print, or run Lua, so a replay only notes that one would have run.
    auto end = m_breakpoints.end();
    for (auto it = m_breakpoints.find(normalizedAddress, normalizedAddress + width - 1); it != end; it++) {
        if ((it->type() == type) && it->m_enabled) {
            m_replay->hitPending = true;
            return;
        }
    }
}

void PCSX::Debug::checkBP(uint32_t address, BreakpointType type, uint32_t width, const char* cause) {
    auto& cpu = g_emulator->m_cpu;
    auto& regs = cpu->m_regs;

    if (m_scheduledCop0.has_value()) {
        regs.pc.raw() = std::get<uint32_t>(m_scheduledCop0.value());
        cpu->exception(R3000Acpu::Exception::Break, std::get<bool>(m_scheduledCop0.value()), true);
        m_scheduledCop0.reset();
    } else if (((regs.CP0.n.DCIC & 0x80800000) == 0x80800000) &&
               (regs.CP0.n.DCIC & ((address & 0x80000000) ? 0x20000000 : 0x40000000))) {
        // KD gates accesses to kseg addresses and UD to kuseg ones. Measured with the CPU in
        // kernel mode: a kuseg write breaks on UD alone, a kseg0 write only with KD set.
        if (type == BreakpointType::Exec && ((regs.CP0.n.DCIC & 0x01000000) == 0x01000000)) {
            if (((regs.CP0.n.BPC ^ address) & regs.CP0.n.BPCM) == 0) {
                m_scheduledCop0.emplace(regs.pc, cpu->m_inDelaySlot);
            }
        } else if ((type == BreakpointType::Read) && ((regs.CP0.n.DCIC & 0x06000000) == 0x06000000)) {
            if (((regs.CP0.n.BDA ^ address) & regs.CP0.n.BDAM) == 0) {
                m_scheduledCop0.emplace(regs.pc, cpu->m_inDelaySlot);
            }
        } else if ((type == BreakpointType::Write) && ((regs.CP0.n.DCIC & 0x0a000000) == 0x0a000000)) {
            if (((regs.CP0.n.BDA ^ address) & regs.CP0.n.BDAM) == 0) {
                m_scheduledCop0.emplace(regs.pc, cpu->m_inDelaySlot);
            }
        }
    }

    auto end = m_breakpoints.end();
    uint32_t normalizedAddress = normalizeAddress(address & ~0xe0000000);

    // An isolated store goes to the i-cache and leaves the list in RAM alone. A DMA, which has a cause, doesn't.
    const bool hitsChain = (type == BreakpointType::Write) && !m_chainNodes.empty() &&
                           (*cause || !g_emulator->m_mem->isolatedStore(address));

    if (m_replay) {
        noteReplayHit(normalizedAddress, type, width);
        // A store that runs again takes its node out again, without a second report.
        if (hitsChain) removeChainNodes(address, width);
        return;
    }

    BreakpointTemporaryListType torun;
    for (auto it = m_breakpoints.find(normalizedAddress, normalizedAddress + width - 1); it != end; it++) {
        if (it->type() != type) continue;
        auto bp = &*it;
        torun.push_back(bp);
    }

    triggerBPs(torun, address, width, cause);

    if (hitsChain) checkChainNodes(address, width, cause);
}

void PCSX::Debug::triggerBPs(BreakpointTemporaryListType& torun, uint32_t address, unsigned width, const char* cause) {
    while (!torun.empty()) {
        auto it = torun.begin();
        auto bp = &*it;
        torun.erase(it);
        bp->m_running++;
        const bool keepBP = triggerBP(bp, address, width, cause);
        bp->m_running--;
        if (!keepBP || bp->m_dead) removeBreakpoint(bp);
    }
}

bool PCSX::Debug::protectsGPUChains() const {
    const auto& settings = g_emulator->settings.get<Emulator::SettingDebugSettings>();
    return settings.get<Emulator::DebugSettings::Debug>() && settings.get<Emulator::DebugSettings::ProtectGPUChains>();
}

std::optional<uint32_t> PCSX::Debug::chainKey(uint32_t address) {
    if (g_emulator->m_mem->msanInitialized() && Memory::inMsanRange(address)) return address;
    const uint32_t physical = address & 0x1fffffff;
    if (physical >= Memory::c_dmaWindow) return std::nullopt;
    return physical & (g_emulator->m_mem->ramSize() - 1);
}

void PCSX::Debug::protectChainNode(uint32_t address, uint32_t words) {
    const auto low = chainKey(address);
    if (!low) return;
    const uint32_t high = *low + words * 4 + 3;
    // The store that started the DMA. The program counter is already on the next instruction.
    const uint32_t sender = g_emulator->m_cpu->m_regs.pc - 4;
    auto insert = [&](uint32_t low, uint32_t high) {
        // A list sent again before the flip.
        for (auto it = m_chainNodes.find(low, low); it != m_chainNodes.end(); it++) {
            if ((it->getLow() != low) || (it->getHigh() != high)) continue;
            it->header = address;
            it->sender = sender;
            return;
        }
        auto* node = new ChainNode();
        node->header = address;
        node->sender = sender;
        m_chainNodes.insert(low, high, node);
    };
    const uint32_t ramSize = g_emulator->m_mem->ramSize();
    // A node across the end of RAM goes on at its start.
    if ((*low < ramSize) && (high >= ramSize)) {
        insert(*low, ramSize - 1);
        insert(0, high - ramSize);
    } else {
        insert(*low, high);
    }
}

std::optional<PCSX::Debug::ChainNodeInfo> PCSX::Debug::removeChainNodes(uint32_t address, uint32_t width) {
    const auto low = chainKey(address);
    if (!low || (width == 0)) return std::nullopt;
    const uint32_t high = *low + width - 1;
    std::optional<ChainNodeInfo> first;
    for (auto it = m_chainNodes.find(*low, high); it != m_chainNodes.end(); it = m_chainNodes.find(*low, high)) {
        const ChainNodeInfo node = *it;
        if (!first) first = node;
        delete &*it;
        // The other part of a node across the end of RAM.
        for (const uint32_t end : {0u, g_emulator->m_mem->ramSize() - 1}) {
            for (auto part = m_chainNodes.find(end, end); part != m_chainNodes.end(); part++) {
                if (part->header != node.header) continue;
                delete &*part;
                break;
            }
        }
    }
    return first;
}

void PCSX::Debug::checkChainNodes(uint32_t address, uint32_t width, const char* cause) {
    if (!protectsGPUChains()) {
        releaseGPUChains();
        return;
    }
    // Each node reports once: what overwrites one goes on with its next words.
    const auto node = removeChainNodes(address, width);
    if (!node) return;
    const auto message = fmt::format(f_("Write to a GPU linked list before the flip: {:08x}, in the node at {:08x}, "
                                        "sent from {:08x}{}{}"),
                                     address, node->header, node->sender, *cause ? ", " : "", cause);
    triggerBP(nullptr, address, width, message.c_str());
}

void PCSX::Debug::removeBreakpoint(const Breakpoint* bp_) {
    auto bp = const_cast<Breakpoint*>(bp_);
    if (m_lastBP == bp) m_lastBP = nullptr;
    if (!bp->m_running) {
        delete bp;
        return;
    }
    // Out of every list, so nothing finds, triggers or removes it again.
    bp->m_dead = true;
    bp->BreakpointTreeType::Node::unlink();
    bp->BreakpointUserListType::Node::unlink();
    bp->BreakpointTemporaryListType::Node::unlink();
}

const char* PCSX::Debug::cop0RegisterName(unsigned reg) {
    static const char* const names[32] = {
        "r0",   "r1",  "r2",    "BPC", "r4",   "BDA", "JUMPDEST", "DCIC", "BADVADDR", "BDAM", "r10",
        "BPCM", "SR",  "CAUSE", "EPC", "PRID", "r16", "r17",      "r18",  "r19",      "r20",  "r21",
        "r22",  "r23", "r24",   "r25", "r26",  "r27", "r28",      "r29",  "r30",      "r31",
    };
    return names[reg & 31];
}

void PCSX::Debug::cop0BreakpointAdded() {
    // Blocks compiled before this breakpoint have no check on their COP0 moves.
    auto& cpu = g_emulator->m_cpu;
    if (cpu && cpu->isDynarec()) cpu->biuCacheFlush();
}

bool PCSX::Debug::hasCop0Breakpoint(unsigned reg, bool write) {
    if (!s_cop0Breakpoints) return false;
    const auto type = write ? BreakpointType::Cop0Write : BreakpointType::Cop0Read;
    auto end = m_breakpoints.end();
    for (auto it = m_breakpoints.find(reg, reg); it != end; it++) {
        if (it->type() == type) return true;
    }
    return false;
}

void PCSX::Debug::checkCop0(uint32_t code, uint32_t pc, uint32_t value) {
    const bool write = ((code >> 21) & 0x1f) == 4;
    const unsigned reg = (code >> 11) & 0x1f;
    const auto type = write ? BreakpointType::Cop0Write : BreakpointType::Cop0Read;
    runRegisterBPs(reg, type, pc, [&]() {
        return write ? fmt::format("mtc0 {} (r{}) = {:08x} at {:08x}", cop0RegisterName(reg), reg, value, pc)
                     : fmt::format("mfc0 {} (r{}) at {:08x}", cop0RegisterName(reg), reg, pc);
    });
}

void PCSX::Debug::runRegisterBPs(unsigned reg, BreakpointType type, uint32_t pc,
                                 const std::function<std::string()>& cause) {
    const bool inKernel = isInKernel(pc);

    BreakpointTemporaryListType torun;
    auto end = m_breakpoints.end();
    for (auto it = m_breakpoints.find(reg, reg); it != end; it++) {
        if (it->type() != type) continue;
        if (it->m_skipKernel && inKernel) continue;
        if (m_replay) {
            if (it->m_enabled) m_replay->hitPending = true;
            continue;
        }
        torun.push_back(&*it);
    }
    if (torun.empty()) return;

    triggerBPs(torun, reg, 1, cause().c_str());
}

const char* PCSX::Debug::gprName(unsigned reg) {
    if (reg == 32) return "lo";
    if (reg == 33) return "hi";
    return Disasm::s_disRNameGPR[reg & 31];
}

static constexpr uint64_t c_lo = uint64_t(1) << 32;
static constexpr uint64_t c_hi = uint64_t(1) << 33;
static constexpr uint64_t c_allButZero = ~uint64_t(1);

uint64_t PCSX::Debug::gprsReadBy(uint32_t code) {
    const uint64_t rs = uint64_t(1) << ((code >> 21) & 0x1f);
    const uint64_t rt = uint64_t(1) << ((code >> 16) & 0x1f);
    const unsigned cop = (code >> 21) & 0x1f;
    uint64_t mask = 0;
    switch (code >> 26) {
        case 0x00:
            switch (code & 0x3f) {
                case 0x00:  // sll
                case 0x02:  // srl
                case 0x03:  // sra
                    mask = rt;
                    break;
                case 0x08:  // jr
                case 0x09:  // jalr
                case 0x11:  // mthi
                case 0x13:  // mtlo
                    mask = rs;
                    break;
                case 0x10:  // mfhi
                    mask = c_hi;
                    break;
                case 0x12:  // mflo
                    mask = c_lo;
                    break;
                case 0x04:  // sllv
                case 0x06:  // srlv
                case 0x07:  // srav
                case 0x18:  // mult
                case 0x19:  // multu
                case 0x1a:  // div
                case 0x1b:  // divu
                case 0x20:  // add
                case 0x21:  // addu
                case 0x22:  // sub
                case 0x23:  // subu
                case 0x24:  // and
                case 0x25:  // or
                case 0x26:  // xor
                case 0x27:  // nor
                case 0x2a:  // slt
                case 0x2b:  // sltu
                    mask = rs | rt;
                    break;
            }
            break;
        case 0x01:  // bltz, bgez, bltzal, bgezal
        case 0x08:  // addi
        case 0x09:  // addiu
        case 0x0a:  // slti
        case 0x0b:  // sltiu
        case 0x0c:  // andi
        case 0x0d:  // ori
        case 0x0e:  // xori
        case 0x20:  // lb
        case 0x21:  // lh
        case 0x23:  // lw
        case 0x24:  // lbu
        case 0x25:  // lhu
        case 0x32:  // lwc2
        case 0x3a:  // swc2
            mask = rs;
            break;
        case 0x04:  // beq
        case 0x05:  // bne
        case 0x06:  // blez, which compares with rt too
        case 0x07:  // bgtz, likewise
        case 0x22:  // lwl, which keeps a part of rt
        case 0x26:  // lwr, likewise
        case 0x28:  // sb
        case 0x29:  // sh
        case 0x2a:  // swl
        case 0x2b:  // sw
        case 0x2e:  // swr
            mask = rs | rt;
            break;
        case 0x10:  // mtc0
            if (R3000Acpu::decodeCOP0(code) == R3000Acpu::COP0Op::MTC0) mask = rt;
            break;
        case 0x12:  // mtc2, ctc2
            if ((cop == 4) || (cop == 6)) mask = rt;
            break;
    }
    return mask & c_allButZero;
}

uint64_t PCSX::Debug::gprsWrittenBy(uint32_t code) {
    const uint64_t rt = uint64_t(1) << ((code >> 16) & 0x1f);
    const uint64_t rd = uint64_t(1) << ((code >> 11) & 0x1f);
    const uint64_t ra = uint64_t(1) << 31;
    const unsigned cop = (code >> 21) & 0x1f;
    uint64_t mask = 0;
    switch (code >> 26) {
        case 0x00:
            switch (code & 0x3f) {
                case 0x11:  // mthi
                    mask = c_hi;
                    break;
                case 0x13:  // mtlo
                    mask = c_lo;
                    break;
                case 0x18:  // mult
                case 0x19:  // multu
                case 0x1a:  // div
                case 0x1b:  // divu
                    mask = c_lo | c_hi;
                    break;
                case 0x00:  // sll
                case 0x02:  // srl
                case 0x03:  // sra
                case 0x04:  // sllv
                case 0x06:  // srlv
                case 0x07:  // srav
                case 0x09:  // jalr
                case 0x10:  // mfhi
                case 0x12:  // mflo
                case 0x20:  // add
                case 0x21:  // addu
                case 0x22:  // sub
                case 0x23:  // subu
                case 0x24:  // and
                case 0x25:  // or
                case 0x26:  // xor
                case 0x27:  // nor
                case 0x2a:  // slt
                case 0x2b:  // sltu
                    mask = rd;
                    break;
            }
            break;
        case 0x01:  // bltzal and bgezal link even when they don't branch
            if (((code >> 17) & 0x0f) == 8) mask = ra;
            break;
        case 0x03:  // jal
            mask = ra;
            break;
        case 0x08:  // addi
        case 0x09:  // addiu
        case 0x0a:  // slti
        case 0x0b:  // sltiu
        case 0x0c:  // andi
        case 0x0d:  // ori
        case 0x0e:  // xori
        case 0x0f:  // lui
        case 0x20:  // lb
        case 0x21:  // lh
        case 0x22:  // lwl
        case 0x23:  // lw
        case 0x24:  // lbu
        case 0x25:  // lhu
        case 0x26:  // lwr
            mask = rt;
            break;
        case 0x10:  // mfc0
            if (R3000Acpu::decodeCOP0(code) == R3000Acpu::COP0Op::MFC0) mask = rt;
            break;
        case 0x12:  // mfc2, cfc2
            if ((cop == 0) || (cop == 2)) mask = rt;
            break;
    }
    return mask & c_allButZero;
}

uint32_t PCSX::Debug::gprWritten(unsigned reg) {
    const auto& cpu = g_emulator->m_cpu;
    uint32_t value = cpu->m_regs.GPR.r[reg];
    for (const auto& pending : cpu->m_delayedLoadInfo) {
        if (pending.active && (pending.index == reg)) value = (value & pending.mask) | pending.value;
    }
    return value;
}

uint32_t PCSX::Debug::gprAboutToBeRead(unsigned reg) {
    const auto& cpu = g_emulator->m_cpu;
    // Every instruction reads the register as it was before a load still in flight, except lwl and lwr,
    // which merge into what that load brings in.
    const uint32_t code = cpu->readICache(cpu->m_regs.pc);
    const uint32_t basic = code >> 26;
    const bool merges = ((basic == 0x22) || (basic == 0x26)) && (((code >> 16) & 0x1f) == reg);
    return merges ? gprWritten(reg) : cpu->m_regs.GPR.r[reg];
}

void PCSX::Debug::checkGprMask(uint64_t mask, BreakpointType type, uint32_t pc) {
    const bool write = type == BreakpointType::GprWrite;
    for (; mask; mask &= mask - 1) {
        const unsigned reg = std::countr_zero(mask);
        runRegisterBPs(reg, type, pc, [&]() {
            return fmt::format("{} {} = {:08x} at {:08x}", write ? "write" : "read", gprName(reg),
                               write ? gprWritten(reg) : gprAboutToBeRead(reg), pc);
        });
    }
}

void PCSX::Debug::checkGprWrites(uint32_t oldPC, uint32_t newPC, uint32_t oldCode) {
    const auto& cp0 = g_emulator->m_cpu->m_regs.CP0.n;
    // An instruction that raised an exception wrote nothing. With an exception code of 0, the exception
    // is an interrupt, taken once the instruction had completed. jalr sets its link register before
    // its target faults. The EPC of a data bus error is the instruction after the access.
    const uint32_t vector = newPC & 0x1fffffff;
    const bool isJALR = ((oldCode >> 26) == 0) && ((oldCode & 0x3f) == 0x09);
    const unsigned exception = (cp0.Cause >> 2) & 0x1f;
    const bool busError = (exception == 7) && (cp0.EPC == oldPC + 4);
    const bool faulted = ((vector == 0x80) || (vector == 0x1fc00180)) && (exception != 0) &&
                         ((cp0.EPC == oldPC) || (cp0.EPC == oldPC - 4) || busError) && !isJALR;
    if (!faulted) checkGprMask(gprsWrittenBy(oldCode), BreakpointType::GprWrite, oldPC);
}

std::string PCSX::Debug::generateFlowIDC() {
    std::stringstream ss;
    ss << "#include <idc.idc>\r\n\r\n";
    ss << "static main(void) {\r\n";
    for (uint32_t i = 0; i < 0x00200000; i++) {
        if (isMapMarked(i, MAP_EXEC_JAL)) {
            ss << "\tMakeFunction(0X8" << std::hex << std::setw(7) << std::setfill('0') << i << ", BADADDR);\r\n ";
        }
    }
    ss << "}\r\n";
    return ss.str();
}

std::string PCSX::Debug::generateMarkIDC() {
    std::stringstream ss;
    ss << "#include <idc.idc>\r\n\r\n";
    ss << "static main(void) {\r\n";
    for (uint32_t i = 0; i < 0x00200000; i++) {
        if (isMapMarked(i, MAP_EXEC)) {
            ss << "\tMakeCode(0X8" << std::hex << std::setw(7) << std::setfill('0') << i << ");\r\n";
        }
    }
    ss << "}\r\n";
    return ss.str();
}

std::string PCSX::Debug::Breakpoint::name() const {
    if (isRegister(m_type)) {
        return fmt::format("{}{}::{}::{} ({})", isCop0(m_type) ? "cop0 " : "",
                           isCop0(m_type) ? cop0RegisterName(address()) : gprName(address()),
                           s_breakpoint_type_names[unsigned(m_type)](), width(), m_source);
    }
    return fmt::format("{:08x}::{}::{} ({})", address() | base(), s_breakpoint_type_names[unsigned(m_type)](), width(),
                       m_source);
}

void PCSX::Debug::stepOut() {
    m_step = STEP_OUT;
    startStepping();
    if (!g_emulator->m_callStacks->hasCurrent()) return;
    auto& callstack = g_emulator->m_callStacks->getCurrent();
    if ((callstack.calls.size() == 0) && (callstack.ra == 0)) return;

    uint32_t fp = 0;
    uint32_t ra = 0;

    if (callstack.ra != 0) {
        fp = callstack.fp;
        ra = callstack.ra;
    } else {
        auto call = callstack.calls.end();
        call--;
        fp = call->fp;
        ra = call->ra;
    }

    if (ra == 0) return;
    if (fp == 0) return;

    addBreakpoint(ra, BreakpointType::Exec, 4, _("Step Out"),
                  [fp, this](const Breakpoint* bp, uint32_t address, unsigned width, const char* cause) {
                      if (g_emulator->m_cpu->m_regs.GPR.n.sp != fp) return true;
                      g_system->pause();
                      m_stepperHasBreakpoint = false;
                      return false;
                  });
    m_stepperHasBreakpoint = true;
}

void PCSX::Debug::updatedPC(uint32_t pc) {
    IO<File> memFile = g_emulator->m_mem->getMemoryAsFile();
    uint32_t code = memFile->readAt<uint32_t>(pc);
    // Nothing ran at the old pc: 0 is a nop.
    process(pc, pc, 0, code, false);
}
