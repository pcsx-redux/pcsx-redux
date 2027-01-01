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

// The interpreter's class, for psxinterpreter.cc and for the CPU of the browser build, which is one that runs
// compiled code wherever it can: see DynaRec_wasm. The macros are for these two only.

#include "core/bus-timing.h"
#include "core/callprofiler.h"
#include "core/callstacks.h"
#include "core/cputrace.h"
#include "core/debug.h"
#include "core/gte.h"
#include "core/psxemulator.h"
#include "core/r3000a.h"

#undef _PC_
#undef _Op_
#undef _Funct_
#undef _Rd_
#undef _Rt_
#undef _Rs_
#undef _Sa_
#undef _Im_
#undef _Target_
#undef _Imm_
#undef _Target_
#undef _ImmU_
#undef _ImmLU_
#undef _rRs_
#undef _rRt_
#undef _rRd_
#undef _c2dRs_
#undef _c2dRt_
#undef _c2dRd_
#undef _rHi_
#undef _rLo_
#undef _JumpTarget_
#undef _BranchTarget_

#define _PC_ m_regs.pc  // The next PC to be executed

#define _Op_ _fOp_(code)
#define _Funct_ _fFunct_(code)
#define _Rd_ _fRd_(code)
#define _Rt_ _fRt_(code)
#define _Rs_ _fRs_(code)
#define _Sa_ _fSa_(code)
#define _Im_ _fIm_(code)
#define _Target_ _fTarget_(code)

#define _Imm_ _fImm_(code)
#define _ImmU_ _fImmU_(code)
#define _ImmLU_ _fImmLU_(code)

#define _rRs_ m_regs.GPR.r[_Rs_]  // Rs register
#define _rRt_ m_regs.GPR.r[_Rt_]  // Rt register
#define _rRd_ m_regs.GPR.r[_Rd_]  // Rd register

#define _c2dRs_ m_regs.CP2D.r[_Rs_]  // Rs cop2 data register
#define _c2dRt_ m_regs.CP2D.r[_Rt_]  // Rt cop2 data register
#define _c2dRd_ m_regs.CP2D.r[_Rd_]  // Rd cop2 data register

#define _rHi_ m_regs.GPR.n.hi  // The HI register
#define _rLo_ m_regs.GPR.n.lo  // The LO register

#define _JumpTarget_ ((_Target_ * 4) + (_PC_ & 0xf0000000))  // Calculates the target during a jump instruction
// A relative branch adds its offset to the PC register. In the delay slot of a taken branch, the PC
// register already holds the first branch's target, so that is the base, for the link address too.
#define _BranchTarget_ ((int16_t)_Im_ * 4 + branchBase())

class InterpretedCPU : public PCSX::R3000Acpu {
  public:
    InterpretedCPU() : R3000Acpu("Interpreted") {}

  protected:
    // An exception taken in a branch delay slot cancels the pending branch. While the delay slot
    // executes, that branch sits in the other delayed load slot.
    // A BREAK that PCdrv handles takes no exception, so the branch stays pending.
    // Cause.BD and EPC follow the branch whose slot this is, taken or not, and that branch is not
    // always the previous word: a branch in a taken branch's slot owns the target as its slot.
    bool exception(uint32_t code, bool bd, bool cop0 = false) override {
        bd = bd || m_inBranchSlot;
        bool taken = R3000Acpu::exception(code, bd, cop0);
        if (taken) m_exceptionsInBlock++;
        if (taken && bd) {
            auto& branch = m_delayedLoadInfo[m_currentDelayedLoad ^ 1];
            m_regs.CP0.n.Cause = (m_regs.CP0.n.Cause & ~c_causeBT) | (branch.pcActive ? c_causeBT : 0);
            branch.pcActive = false;
            m_regs.CP0.n.EPC = m_slotBranchPC;
        }
        return taken;
    }
    // Set by every branch and jump as it executes, taken or not; m_inBranchSlot covers exactly the
    // next instruction, m_slotBranchPC is the address of that branch.
    void markBranch() {
        m_nextIsBranchSlot = true;
        m_nextSlotBranchPC = m_regs.pc - 4;
    }
    bool m_inBranchSlot = false;
    uint32_t m_slotBranchPC = 0;
    // How many exceptions there were since the last taken branch. A handler that raises one itself starts over
    // without reaching a branch, so the second one ends the block.
    uint32_t m_exceptionsInBlock = 0;
    // What is left to do once the current instruction completes. One variable, so that the common case is one test.
    // A software interrupt raised in a branch slot is taken once the slot completes, at the next instruction in
    // execution order, with BD clear. A COP0 breakpoint which paused stops the block.
    static constexpr uint8_t c_testSWInt = 1;
    static constexpr uint8_t c_stopBlock = 2;
    uint8_t m_afterInstruction = 0;
    bool exception(Exception e, bool bd, bool cop0 = false) {
        return exception(static_cast<std::underlying_type<Exception>::type>(e) << 2, bd, cop0);
    }

    virtual bool Implemented() final { return true; }
    virtual bool Init() override;
    virtual void Reset() override;
    virtual void Execute() override;
    // Same arming test Debug::checkBP applies: TR and DE set, plus kernel or user mode enabled.
    bool cop0Armed() const {
        const uint32_t dcic = m_regs.CP0.n.DCIC;
        return ((dcic & 0x80800000) == 0x80800000) && (dcic & 0x60000000);
    }
    virtual RunUntilResult RunUntil(uint32_t stopPC, uint64_t cycleBudget) override;
    virtual RunSliceResult RunSlice(uint64_t cycleBudget, bool sandbox, uint64_t& spent, uint64_t& violations,
                                    bool& clean) override;
    /* Set while execBlock is inside an instruction's handler, which is where a Lua handler run by a
       guest access gets called from: a PCSX.execSlots function or a Lua read or write handler. A
       guest run started from there would execute instructions in the middle of this one, so
       RunUntil and RunSlice refuse it. Cleared on the way out even when a handler throws. */
    bool m_inInstruction = false;
    // Follows SettingBusTiming, block by block.
    bool m_busTimingOn = false;
    PCSX::BusTiming m_busTiming;
    void setBusTiming(bool on) {
        m_busTimingOn = on;
        dropTimingState();
        m_issueCycles = on ? 1 : PCSX::Emulator::BIAS;
        m_accessCycles = on ? 0 : 1;
    }
    void startDMA(uint32_t cycles) final {
        if (m_busTimingOn) m_busTiming.startDMA(cycles);
    }
    // Whether the setting is for this CPU. It isn't for a recompiler that interprets some of the code.
    virtual bool takesBusTiming() { return true; }
    void followBusTiming() {
        const bool on = PCSX::g_emulator->settings.get<PCSX::Emulator::SettingBusTiming>().value && takesBusTiming();
        if (on != m_busTimingOn) [[unlikely]]
            setBusTiming(on);
    }
    struct InstructionScope {
        bool& flag;
        explicit InstructionScope(bool& f) : flag(f) { flag = true; }
        ~InstructionScope() { flag = false; }
    };
    // Nothing the guest started is still pending in the cpu object: see RunSlice.
    bool sliceIsClean() const {
        if (m_nextIsDelaySlot || m_inDelaySlot || m_nextIsBranchSlot) return false;
        for (const auto& delayedLoad : m_delayedLoadInfo) {
            if (delayedLoad.active || delayedLoad.pcActive) return false;
        }
        return true;
    }
    virtual void Clear(uint32_t Addr, uint32_t Size) override;
    // The interpreter fetches through the i-cache model, so a store leaves the cached copy alone
    // and a flush routine's own isolated tag stores invalidate the lines.
    virtual void ClearStore(uint32_t addr) override {}
    virtual void biuCacheFlush() override {}
    // A reset or a loaded save state: nothing the timing model remembers is still under way.
    virtual void invalidateCache() override {
        R3000Acpu::invalidateCache();
        dropTimingState();
    }
    virtual void dropTimingState() override {
        m_busTiming.reset();
        m_fillWords = 0;
    }
    virtual void Shutdown() override;
    virtual void SetPGXPMode(uint32_t pgxpMode) override;
    virtual bool isDynarec() override { return false; }
    void maybeCancelDelayedLoad(uint32_t index) {
        unsigned other = m_currentDelayedLoad ^ 1;
        if (m_delayedLoadInfo[other].index == index) m_delayedLoadInfo[other].active = false;
    }
    // LWL and LWR in the delay slot of a load to the same register merge with the value still in
    // flight, and that value never reaches the register on its own: until the merged result lands,
    // the next instruction reads the register as it was before both loads.
    void mergeUnalignedLoad(uint32_t index, uint32_t mask, uint32_t value) {
        auto& pending = m_delayedLoadInfo[m_currentDelayedLoad ^ 1];
        if (pending.active && pending.index == index) {
            const uint32_t base = (m_regs.GPR.r[index] & pending.mask) | pending.value;
            pending.active = false;
            delayedLoadRef(index) = (base & mask) | value;
            return;
        }
        delayedLoadRef(index, mask) = value;
    }

    void psxTestSWInts();

    // JR and JALR take any address. The error is that of the fetch, once the jump and its slot are done. If
    // the slot had a branch too, the fetch is for that one's slot.
    bool checkJumpTarget() {
        if (!(m_regs.pc & 3)) [[likely]]
            return false;
        m_slotBranchPC = m_nextSlotBranchPC;
        const bool inSlot = m_nextIsBranchSlot;
        m_nextIsBranchSlot = false;
        m_nextIsDelaySlot = false;
        m_inBranchSlot = inSlot;
        misalignedFetch(inSlot);
        m_inBranchSlot = false;
        return true;
    }

    typedef void (InterpretedCPU::*intFunc_t)(uint32_t code);
    typedef const intFunc_t cIntFunc_t;

    cIntFunc_t* s_pPsxBSC = NULL;
    cIntFunc_t* s_pPsxSPC = NULL;
    cIntFunc_t* s_pPsxREG = NULL;
    cIntFunc_t* s_pPsxCP0 = NULL;
    cIntFunc_t* s_pPsxCP2 = NULL;
    cIntFunc_t* s_pPsxCP2BSC = NULL;

    // Returns whether it stopped where a block ends: after the delay slot of a taken branch, or at the second
    // exception without one in between. A bare one has neither the profiler nor stack bounds nor PGXP, and stops when
    // one of the first two is switched on.
    template <bool debug, bool trace, bool detached = false, bool bare = false>
    bool execBlock();
    // Runs one block, or one instruction with the debugger on, with everything that is switched on.
    void runBlock();
    void doBranch(uint32_t target, bool fromLink);
    uint32_t branchBase();

    void MTC0(int reg, uint32_t val);

    /* Arithmetic with immediate operand */
    void psxADDI(uint32_t code);
    void psxADDIU(uint32_t code);
    void psxANDI(uint32_t code);
    void psxORI(uint32_t code);
    void psxXORI(uint32_t code);
    void psxSLTI(uint32_t code);
    void psxSLTIU(uint32_t code);

    /* Register arithmetic */
    void psxADD(uint32_t code);
    void psxADDU(uint32_t code);
    void psxSUB(uint32_t code);
    void psxSUBU(uint32_t code);
    void psxAND(uint32_t code);
    void psxOR(uint32_t code);
    void psxXOR(uint32_t code);
    void psxNOR(uint32_t code);
    void psxSLT(uint32_t code);
    void psxSLTU(uint32_t code);

    /* Register mult/div & Register trap logic */
    void psxDIV(uint32_t code);
    void psxDIVU(uint32_t code);
    void psxMULT(uint32_t code);
    void psxMULTU(uint32_t code);

    /* Register branch logic */
    void psxBGEZ(uint32_t code);
    void psxBGEZAL(uint32_t code);
    void psxBGTZ(uint32_t code);
    void psxBLEZ(uint32_t code);
    void psxBLTZ(uint32_t code);
    void psxBLTZAL(uint32_t code);

    /* Shift arithmetic with constant shift */
    void psxSLL(uint32_t code);
    void psxSRA(uint32_t code);
    void psxSRL(uint32_t code);

    /* Shift arithmetic with variant register shift */
    void psxSLLV(uint32_t code);
    void psxSRAV(uint32_t code);
    void psxSRLV(uint32_t code);

    /* Load higher 16 bits of the first word in GPR with imm */
    void psxLUI(uint32_t code);

    /* Move from HI/LO to GPR */
    void psxMFHI(uint32_t code);
    void psxMFLO(uint32_t code);

    /* Move to GPR to HI/LO & Register jump */
    void psxMTHI(uint32_t code);
    void psxMTLO(uint32_t code);

    /* Special purpose instructions */
    void psxBREAK(uint32_t code);
    void psxSYSCALL(uint32_t code);
    void psxRFE(uint32_t code);

    /* Register branch logic */
    void psxBEQ(uint32_t code);
    void psxBNE(uint32_t code);

    /* Jump to target */
    void psxJ(uint32_t code);
    void psxJAL(uint32_t code);

    /* Register jump */
    void psxJR(uint32_t code);
    void psxJALR(uint32_t code);

    /* Load and store for GPR */
    void psxLB(uint32_t code);
    void psxLBU(uint32_t code);
    void psxLH(uint32_t code);
    void psxLHU(uint32_t code);
    void psxLW(uint32_t code);

    void psxLWL(uint32_t code);
    void psxLWR(uint32_t code);
    void psxSB(uint32_t code);
    void psxSH(uint32_t code);
    void psxSW(uint32_t code);
    void psxSWL(uint32_t code);
    void psxSWR(uint32_t code);

    /* Moves between GPR and COPx */
    void psxMFC0(uint32_t code);
    void psxMTC0(uint32_t code);
    void checkCop0Breakpoints(uint32_t code, uint32_t value);
    void psxMFC2(uint32_t code);
    void psxCFC2(uint32_t code);

    /* Misc */
    void psxNULL(uint32_t code);
    void psxUserFetchError(uint32_t code);
    bool userAddressError(uint32_t addr, Exception e);
    // After every load or store: raises DBE if the access took a data bus error. EPC is the instruction after the
    // access, as on silicon, and nothing is loaded or stored.
    bool busError() {
        if (!m_busErrorTaken) [[likely]]
            return false;
        m_busErrorTaken = false;
        PCSX::g_system->log(PCSX::LogClass::CPU, _("Data bus error from 0x%08x\n"), m_regs.pc - 4);
        exception(Exception::DataBusError, m_inDelaySlot);
        return true;
    }
    void psxSPECIAL(uint32_t code);
    void psxREGIMM(uint32_t code);
    void psxCOP0(uint32_t code);
    void psxCOP1(uint32_t code);
    void psxCOP2(uint32_t code);
    void psxCOP3(uint32_t code);
    void psxLSCz(uint32_t code);
    bool copUsable(unsigned z);
    void psxBCz(uint32_t code, unsigned z);
    // The GTE has no command by this number. It is no reserved opcode: on silicon, the end of some other command
    // runs, which isn't emulated.
    void gteNone(uint32_t code) {}
    void gteCommand(uint32_t code);

    /* GTE wrappers */
#define GTE_WRAPPER(n) \
    void gte##n(uint32_t code) { PCSX::g_emulator->m_gte->n(code); }
    GTE_WRAPPER(AVSZ3);
    GTE_WRAPPER(AVSZ4);
    GTE_WRAPPER(CC);
    GTE_WRAPPER(CDP);
    GTE_WRAPPER(DCPL);
    GTE_WRAPPER(DPCS);
    GTE_WRAPPER(DPCT);
    GTE_WRAPPER(GPF);
    GTE_WRAPPER(GPL);
    GTE_WRAPPER(INTPL);
    GTE_WRAPPER(MVMVA);
    GTE_WRAPPER(NCCS);
    GTE_WRAPPER(NCCT);
    GTE_WRAPPER(NCDS);
    GTE_WRAPPER(NCDT);
    GTE_WRAPPER(NCLIP);
    GTE_WRAPPER(NCS);
    GTE_WRAPPER(NCT);
    GTE_WRAPPER(OP);
    GTE_WRAPPER(RTPS);
    GTE_WRAPPER(RTPT);
    GTE_WRAPPER(SQR);
#undef GTE_WRAPPER
    void gteSWC2(uint32_t code) {
        if (!copUsable(2)) return;
        if (userAddressError(m_regs.GPR.r[_Rs_] + _Imm_, Exception::StoreAddressError)) return;
        gteDrainIfStalling();
        gteStall();
        // An unaligned store faults in GTE::SWC2 before it reads the register.
        if (((m_regs.GPR.r[_Rs_] + _Imm_) & 3) == 0) gteCheckStaleRead("SWC2", false, _Rt_);
        PCSX::g_emulator->m_gte->SWC2(code);
        busError();
    }

    // A write to a GTE register (MTC2, CTC2, LWC2) only becomes visible to the third instruction
    // after it: a GTE command, MFC2, CFC2 or SWC2 issued by either of the next two instructions
    // still sees the old value. The write is queued with the value taken at issue and committed
    // through GTE::MTC2 / GTE::CTC2 once two more instructions have run.
    void gteQueueWrite(bool ctrl, unsigned reg, uint32_t value) {
        if (m_gtePendingCount == 3) gteCommitOldest();
        m_gtePending[m_gtePendingCount++] = {value, reg, ctrl, 3};
    }
    // An access that waits for a running GTE command gives queued writes time to complete.
    void gteDrainIfStalling() {
        if (m_regs.cycle < m_regs.gteReady) {
            while (m_gtePendingCount) gteCommitOldest();
        }
    }
    // Debug aid for the GTEStaleReads setting: a read of a register that a queued write would
    // change returns the old value, as it does on the console. Compares what the read returns
    // now against what it would return with the queued writes landed, then puts the registers
    // back, since a move from the GTE can rewrite the register it reads.
    void gteCheckStaleRead(const char* insn, bool ctrl, unsigned reg) {
        if (!m_gtePendingCount) return;
        auto& debugSettings = PCSX::g_emulator->settings.get<PCSX::Emulator::SettingDebugSettings>();
        if (!debugSettings.get<PCSX::Emulator::DebugSettings::GTEStaleReads>()) return;
        auto& gte = *PCSX::g_emulator->m_gte;
        const PCSX::psxCP2Data data = m_regs.CP2D;
        const PCSX::psxCP2Ctrl ctrlRegs = m_regs.CP2C;
        const uint32_t stale = ctrl ? m_regs.CP2C.r[reg] : gte.MFC2(static_cast<int>(reg));
        m_regs.CP2D = data;
        for (unsigned i = 0; i < m_gtePendingCount; i++) gteCommit(m_gtePending[i]);
        const uint32_t landed = ctrl ? m_regs.CP2C.r[reg] : gte.MFC2(static_cast<int>(reg));
        m_regs.CP2D = data;
        m_regs.CP2C = ctrlRegs;
        if (stale == landed) return;
        PCSX::g_system->log(PCSX::LogClass::GTE,
                            _("%s at 0x%08x reads GTE %s register %u as 0x%08x, before a write making it 0x%08x "
                              "has landed\n"),
                            insn, m_regs.pc - 4, ctrl ? "control" : "data", reg, stale, landed);
        // A guest call run through RunUntil reports its own outcome; stopping the whole
        // emulator from inside it is what RunUntil parks the first-chance mask to avoid.
        if (!m_inRunUntil && debugSettings.get<PCSX::Emulator::DebugSettings::Debug>()) PCSX::g_system->pause();
    }
    void gteMTC2(uint32_t code) { gteQueueWrite(false, _Rd_, m_regs.GPR.r[_Rt_]); }
    void gteCTC2(uint32_t code) { gteQueueWrite(true, _Rd_, m_regs.GPR.r[_Rt_]); }
    void gteLWC2(uint32_t code) {
        if (!copUsable(2)) return;
        uint32_t addr = m_regs.GPR.r[_Rs_] + _Imm_;
        if (userAddressError(addr, Exception::LoadAddressError)) return;
        if (addr & 3) {
            PCSX::g_emulator->m_gte->LWC2(code);
            return;
        }
        const uint32_t value = PCSX::g_emulator->m_mem->read32(addr, PCSX::Memory::ReadType::Guest);
        if (busError()) return;
        gteQueueWrite(false, _Rt_, value);
    }

    static const intFunc_t s_psxBSC[64];
    static const intFunc_t s_psxSPC[64];
    static const intFunc_t s_psxREG[32];
    static const intFunc_t s_psxCP0[3];
    static const intFunc_t s_psxCP2[64];
    static const intFunc_t s_psxCP2BSC[32];

    void pgxpPsxNULL(uint32_t code);
    void pgxpPsxADDI(uint32_t code);
    void pgxpPsxADDIU(uint32_t code);
    void pgxpPsxANDI(uint32_t code);
    void pgxpPsxORI(uint32_t code);
    void pgxpPsxXORI(uint32_t code);
    void pgxpPsxSLTI(uint32_t code);
    void pgxpPsxSLTIU(uint32_t code);
    void pgxpPsxLUI(uint32_t code);
    void pgxpPsxADD(uint32_t code);
    void pgxpPsxADDU(uint32_t code);
    void pgxpPsxSUB(uint32_t code);
    void pgxpPsxSUBU(uint32_t code);
    void pgxpPsxAND(uint32_t code);
    void pgxpPsxOR(uint32_t code);
    void pgxpPsxXOR(uint32_t code);
    void pgxpPsxNOR(uint32_t code);
    void pgxpPsxSLT(uint32_t code);
    void pgxpPsxSLTU(uint32_t code);
    void pgxpPsxMULT(uint32_t code);
    void pgxpPsxMULTU(uint32_t code);
    void pgxpPsxDIV(uint32_t code);
    void pgxpPsxDIVU(uint32_t code);
    void pgxpPsxSB(uint32_t code);
    void pgxpPsxSH(uint32_t code);
    void pgxpPsxSW(uint32_t code);
    void pgxpPsxSWL(uint32_t code);
    void pgxpPsxSWR(uint32_t code);
    void pgxpPsxLWL(uint32_t code);
    void pgxpPsxLW(uint32_t code);
    void pgxpPsxLWR(uint32_t code);
    void pgxpPsxLH(uint32_t code);
    void pgxpPsxLHU(uint32_t code);
    void pgxpPsxLB(uint32_t code);
    void pgxpPsxLBU(uint32_t code);
    void pgxpPsxSLL(uint32_t code);
    void pgxpPsxSRL(uint32_t code);
    void pgxpPsxSRA(uint32_t code);
    void pgxpPsxSLLV(uint32_t code);
    void pgxpPsxSRLV(uint32_t code);
    void pgxpPsxSRAV(uint32_t code);
    void pgxpPsxMFHI(uint32_t code);
    void pgxpPsxMTHI(uint32_t code);
    void pgxpPsxMFLO(uint32_t code);
    void pgxpPsxMTLO(uint32_t code);
    void pgxpPsxMFC2(uint32_t code);
    void pgxpPsxCFC2(uint32_t code);
    void pgxpPsxMTC2(uint32_t code);
    void pgxpPsxCTC2(uint32_t code);
    void pgxpPsxLWC2(uint32_t code);
    void pgxpPsxSWC2(uint32_t code);
    void pgxpPsxMFC0(uint32_t code);
    void pgxpPsxMTC0(uint32_t code);
    void pgxpPsxRFE(uint32_t code);

    static const intFunc_t s_pgxpPsxBSC[64];
    static const intFunc_t s_pgxpPsxSPC[64];
    static const intFunc_t s_pgxpPsxCP0[3];
    static const intFunc_t s_pgxpPsxCP2BSC[32];
    static const intFunc_t s_pgxpPsxBSCMem[64];
};

inline uint32_t InterpretedCPU::branchBase() {
    auto& pending = m_delayedLoadInfo[m_currentDelayedLoad ^ 1];
    return pending.pcActive ? pending.pcValue : m_regs.pc;
}

inline void InterpretedCPU::doBranch(uint32_t target, bool fromLink) {
    m_nextIsDelaySlot = true;
    markBranch();
    delayedPCLoad(target, fromLink);
}

// interpreter execution
template <bool debug, bool trace, bool detached, bool bare>
inline bool InterpretedCPU::execBlock() {
    bool blockEnded = false;
    bool stopBlock = false;
    if constexpr (!bare) followBusTiming();
    do {
        if (m_nextIsDelaySlot) {
            m_inDelaySlot = true;
            m_nextIsDelaySlot = false;
        }
        m_inBranchSlot = m_nextIsBranchSlot;
        m_slotBranchPC = m_nextSlotBranchPC;
        m_nextIsBranchSlot = false;
        const uint32_t pc = m_regs.pc;
        const bool userFetchError = (pc & 0x80000000) && (m_regs.CP0.n.Status & 2);
        uint32_t code = userFetchError ? 0 : readICache(pc);

        if (!userFetchError) m_regs.code = code;

        if constexpr (trace) {
            PCSX::g_emulator->m_cpuTrace->capture(pc, code);
        }
        if constexpr (!bare) {
            if (PCSX::g_emulator->m_profiler->m_running) [[unlikely]] {
                PCSX::g_emulator->m_profiler->countInstruction(pc);
            }
        }

        m_regs.pc.increment();
        if (!bare && m_busTimingOn) [[unlikely]] {
            m_regs.cycle = m_busTiming.step(m_regs.cycle, pc, code, m_regs.GPR.r, m_fillPC == pc ? m_fillWords : 0,
                                            m_regs.gteReady,
                                            (m_regs.CP0.n.Status & 0x10000) ? PCSX::g_emulator->m_mem.get() : nullptr);
            m_fillWords = 0;
        } else {
            m_regs.cycle += PCSX::Emulator::BIAS;
            if ((m_regs.pc & 0xffc00000) == 0xbfc00000) m_regs.cycle += PCSX::Emulator::BIAS * 10;
        }

        cIntFunc_t func =
            userFetchError ? &InterpretedCPU::psxUserFetchError : (bare ? s_psxBSC : s_pPsxBSC)[code >> 26];
        {
            InstructionScope inInstruction(m_inInstruction);
            (*this.*func)(code);
        }

        m_currentDelayedLoad ^= 1;
        flushCurrentDelayedLoad();
        // Checked here rather than in the instructions that write $sp so that
        // every write is covered, delayed loads included. Exception handlers
        // run on their own stacks, so nothing is checked until the rfe.
        if (!bare && m_stackBounds.active && !m_inISR) [[unlikely]] {
            const uint32_t sp = m_regs.GPR.n.sp;
            if (sp != m_stackBounds.lastSP) {
                m_stackBounds.lastSP = sp;
                if ((sp < m_stackBounds.low) || (sp > m_stackBounds.high)) {
                    stackBoundsViolation(pc, sp);
                    stopBlock = true;
                } else if (PCSX::g_emulator->m_mem->m_psyqoHeapMetadata != 0) {
                    stopBlock = checkHeapAgainstStack(pc);
                }
            }
        }
        if (m_gtePendingCount) gteTickWrites();
        auto& delayedLoad = m_delayedLoadInfo[m_currentDelayedLoad];
        bool fromLink = false;
        if (delayedLoad.pcActive) {
            m_regs.pc.raw() = delayedLoad.pcValue;
            fromLink = delayedLoad.fromLink;
            delayedLoad.pcActive = false;
            delayedLoad.fromLink = false;
        }
        m_inBranchSlot = false;
        if (m_afterInstruction) [[unlikely]] {
            const uint8_t todo = m_afterInstruction;
            m_afterInstruction = 0;
            if (todo & c_testSWInt) psxTestSWInts();
            if (todo & c_stopBlock) stopBlock = true;
        }
        if (m_inDelaySlot || (m_exceptionsInBlock > 1)) {
            m_inDelaySlot = false;
            m_exceptionsInBlock = 0;
            blockEnded = true;
            /* A detached block runs the cpu with nothing else attached to it: no counters,
               no scheduled interrupts, and in particular no Counters::update() -> SPU
               waitForGoal(), which is a real-time sleep. RunUntil() wants the cpu alone. */
            if constexpr (!detached) branchTest();
            // After the interrupts: one taken here comes back to this address, and the error or the
            // call is seen then. A detached bare block leaves all three to its caller.
            if constexpr (!(detached && bare)) {
                if (checkJumpTarget()) fromLink = false;
                InterceptBIOS<true>(m_regs.pc);
            }
        }
        if constexpr (debug) {
            uint32_t newPC = m_regs.pc;
            // A user-mode fetch above 80000000h faults before it reads anything.
            const bool newFetchFaults = (newPC & 0x80000000) && (m_regs.CP0.n.Status & 2);
            uint32_t newCode = newFetchFaults ? 0 : readICache(newPC);
            PCSX::g_emulator->m_debug->process(pc, newPC, code, newCode, fromLink);
        }
        /* A detached block returns per instruction, like a debug one. Block granularity
           looks tempting here and is wrong: this loop only ends on a retired delay slot, so
           straight-line code with no branches never yields. Guest code that runs off into
           blank RAM executes nops until it happens to meet a branch, which measured at
           262113 instructions in one call - long past any cycle budget, and long past the
           exception that sent it there. */
        if constexpr (debug || detached) break;
        // Stop on the offending instruction, as a breakpoint would: the paused cpu then sits right
        // after it, and nothing further in the block can report again.
        if (stopBlock) [[unlikely]]
            break;
        // A load or a store can reach a script or a command that switches on what a bare block leaves out.
        if constexpr (bare) {
            if ((code >> 30) == 2 && (m_stackBounds.active || PCSX::g_emulator->m_profiler->m_running)) break;
        }
    } while (!blockEnded && !cop0Armed());
    return blockEnded;
}
